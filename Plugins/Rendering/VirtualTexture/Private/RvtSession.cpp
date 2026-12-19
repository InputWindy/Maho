#include "RvtSession.h"

#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <span>
#include <string>
#include <utility>

namespace Maho::VirtualTextureDetail
{

// The generated `.block` bindings must name the storage-buffer band slots the session binds
// (BakePage: 0..2, SampleAndFeedback: 0..3). This is the same "generated binding == RHI band"
// contract the GeometryGpu / GpuScene / PostProcess plugins pin, so a `.block` edit cannot silently
// desync the shader declaration from the `BindStorageBuffer` calls below.
static_assert(KRvtHeightmapBinding == KStorageBufferBindingBase + 0
	&& KRvtWeightmapBinding == KStorageBufferBindingBase + 1
	&& KRvtLayerParamsBinding == KStorageBufferBindingBase + 2,
	"VirtualTexture.BakePage storage buffers must occupy slots 0..2 of the storage-buffer band");
static_assert(KRvtPageTableBinding == KStorageBufferBindingBase + 0
	&& KRvtQueriesBinding == KStorageBufferBindingBase + 1
	&& KRvtOutputsBinding == KStorageBufferBindingBase + 2
	&& KRvtFeedbackBinding == KStorageBufferBindingBase + 3,
	"VirtualTexture.SampleAndFeedback storage buffers must occupy slots 0..3 of the storage-buffer band");
static_assert(KRvtFeedbackBlockBytes == sizeof(std::uint32_t),
	"RvtFeedback.block must have a one-word fixed header before Requests[]");

// ── Live-session registry ─────────────────────────────────────────────────────────────────────

void FRvtSessionRegistry::Add(FRvtSession* Session)
{
	std::lock_guard<std::mutex> Lock(Mutex);
	Sessions.push_back(Session);
}

void FRvtSessionRegistry::Remove(FRvtSession* Session)
{
	std::lock_guard<std::mutex> Lock(Mutex);
	Sessions.erase(std::remove(Sessions.begin(), Sessions.end(), Session), Sessions.end());
}

void FRvtSessionRegistry::ShutdownAll()
{
	std::vector<FRvtSession*> Copy;
	{
		std::lock_guard<std::mutex> Lock(Mutex);
		Copy = Sessions;
	}
	for (FRvtSession* Session : Copy)
	{
		if (Session != nullptr) Session->Shutdown();
	}
}

// ── Utility helpers ──────────────────────────────────────────────────────────────────────────

namespace
{

[[nodiscard]] bool IsPowerOfTwo(std::uint32_t Value) noexcept
{
	return Value != 0u && (Value & (Value - 1u)) == 0u;
}

[[nodiscard]] bool SetError(std::string* OutError, std::string_view Message)
{
	if (OutError != nullptr) *OutError = std::string(Message);
	return false;
}

} // namespace

// ── Lifetime ─────────────────────────────────────────────────────────────────────────────────

FRvtSession::FRvtSession(std::shared_ptr<FRvtSessionRegistry> InRegistry)
	: Registry(std::move(InRegistry))
{
	if (Registry) Registry->Add(this);
}

FRvtSession::~FRvtSession()
{
	Shutdown();
	if (Registry) Registry->Remove(this);
}

void FRvtSession::ReleaseGpuResources()
{
	const bool bCanDestroy = RhiDevice != nullptr && RhiDevice->IsInitialized();
	if (bCanDestroy)
	{
		if (BakePipeline.IsValid()) RhiDevice->DestroyComputePipeline(BakePipeline);
		if (SamplePipeline.IsValid()) RhiDevice->DestroyComputePipeline(SamplePipeline);
		for (FRHITextureHandle& Texture : Atlas)
			if (Texture.IsValid()) RhiDevice->DestroyTexture(Texture);
		for (FRHIBufferHandle* Buffer : { &PageTableBuffer, &PageTableStaging, &BakeParamsBuffer,
			&SampleParamsBuffer, &HeightmapBuffer, &WeightmapBuffer, &LayerParamsBuffer, &QueryBuffer,
			&OutputBuffer, &FeedbackBuffer })
		{
			if (Buffer->IsValid()) RhiDevice->DestroyBuffer(*Buffer);
		}
	}
	BakePipeline = {};
	SamplePipeline = {};
	for (FRHITextureHandle& Texture : Atlas) Texture = {};
	PageTableBuffer = {};
	PageTableStaging = {};
	BakeParamsBuffer = {};
	SampleParamsBuffer = {};
	HeightmapBuffer = {};
	WeightmapBuffer = {};
	LayerParamsBuffer = {};
	QueryBuffer = {};
	OutputBuffer = {};
	FeedbackBuffer = {};
	AtlasState = ERHITextureState::Undefined;
}

void FRvtSession::Shutdown()
{
	ReleaseGpuResources();
	Pool.Reset();
	PageTable.clear();
	PendingBakes.clear();
	PendingKeys.clear();
	bInitialized = false;
	bSplatReady = false;
	bPageTableDirty = false;
	RhiDevice = nullptr;
	HeightmapWidth = 0;
	HeightmapHeight = 0;
	LayerCount = 0;
	SampleCount = 0;
}

FRHITextureHandle FRvtSession::GetAtlasTexture(std::uint32_t Layer) const
{
	if (Layer >= 3u) return {};
	return Atlas[Layer];
}

// ── CPU page table helpers ───────────────────────────────────────────────────────────────────

std::uint64_t FRvtSession::PageKey(std::uint32_t Level, std::uint32_t PageX,
	std::uint32_t PageY) const noexcept
{
	return (static_cast<std::uint64_t>(Level) << 48)
		| (static_cast<std::uint64_t>(PageY & 0xFFFFFFu) << 24)
		| static_cast<std::uint64_t>(PageX & 0xFFFFFFu);
}

std::uint32_t FRvtSession::PageTableIndex(std::uint32_t Level, std::uint32_t PageX,
	std::uint32_t PageY) const noexcept
{
	return PageTable[Level] + PageY * RvtLevelPagesX(Config, Level) + PageX;
}

void FRvtSession::SetPageTableEntry(std::uint32_t Level, std::uint32_t PageX, std::uint32_t PageY,
	std::uint32_t Packed)
{
	if (Level >= MipCount || PageX >= RvtLevelPagesX(Config, Level)
		|| PageY >= RvtLevelPagesY(Config, Level))
	{
		return;
	}
	const std::uint32_t Index = PageTableIndex(Level, PageX, PageY);
	if (Index >= PageTable.size()) return;
	if (PageTable[Index] != Packed)
	{
		PageTable[Index] = Packed;
		bPageTableDirty = true;
	}
}

void FRvtSession::RebuildCpuPageTable()
{
	PageTable.assign(static_cast<std::size_t>(RvtPageTableWordCount(Config)), 0u);
	std::uint32_t Offset = KRvtPageTableHeaderWords;
	for (std::uint32_t Level = 0; Level < MipCount; ++Level)
	{
		PageTable[Level] = Offset;
		Offset += RvtLevelPagesX(Config, Level) * RvtLevelPagesY(Config, Level);
	}
}

// ── Initialize ───────────────────────────────────────────────────────────────────────────────

bool FRvtSession::Initialize(IRHI& Rhi, IShaderProgramLibrary& Shaders, const FRvtConfig& InConfig,
	const FRvtVolumeDesc& InVolume, std::string* OutError)
{
	if (bInitialized)
	{
		return SetError(OutError, "VirtualTexture session is already initialized");
	}
	if (!IsPowerOfTwo(InConfig.VirtualPagesX) || !IsPowerOfTwo(InConfig.VirtualPagesY)
		|| InConfig.VirtualPagesX > 256u || InConfig.VirtualPagesY > 256u)
	{
		return SetError(OutError, "RVT virtual pages must be a power of two in [1, 256]");
	}
	if (InConfig.TileSize == 0u || InConfig.TileSize > 1024u)
	{
		return SetError(OutError, "RVT TileSize must be in [1, 1024]");
	}
	if (InConfig.BorderSize == 0u || InConfig.BorderSize > 64u)
	{
		return SetError(OutError, "RVT BorderSize must be in [1, 64]");
	}
	if (InConfig.PhysicalPoolPages < 2u || InConfig.PhysicalPoolPages > 65536u)
	{
		return SetError(OutError, "RVT PhysicalPoolPages must be in [2, 65536] (slot 0 is the sentinel)");
	}
	if (InConfig.FeedbackCapacity == 0u || InConfig.SampleCapacity == 0u)
	{
		return SetError(OutError, "RVT FeedbackCapacity and SampleCapacity must be positive");
	}
	if (InConfig.SpaceId > 15u)
	{
		return SetError(OutError, "RVT SpaceId must fit in the 4-bit feedback field");
	}
	if (!InVolume.IsValid())
	{
		return SetError(OutError, "RVT volume description is invalid");
	}
	if (!Rhi.IsInitialized())
	{
		return SetError(OutError, "RVT session requires an initialized RHI device");
	}

	// Derived layout checks before anything is allocated.
	const std::uint32_t AtlasPagesX = RvtAtlasPagesX(InConfig);
	const std::uint32_t AtlasPagesY = RvtAtlasPagesY(InConfig);
	if (AtlasPagesX > 256u || AtlasPagesY > 256u)
	{
		return SetError(OutError, "RVT physical atlas exceeds the 8-bit page coordinate fields");
	}
	const std::uint32_t PageSize = RvtPageSize(InConfig);
	const std::uint64_t AtlasWidth = static_cast<std::uint64_t>(AtlasPagesX) * PageSize;
	const std::uint64_t AtlasHeight = static_cast<std::uint64_t>(AtlasPagesY) * PageSize;
	const FRHICapabilities& Caps = Rhi.GetCapabilities();
	if (AtlasWidth > Caps.MaxTextureDimension2D || AtlasHeight > Caps.MaxTextureDimension2D)
	{
		return SetError(OutError, "RVT physical atlas exceeds the device MaxTextureDimension2D");
	}
	const std::uint32_t RootLevel = RvtMipCount(InConfig) - 1u;
	const std::uint64_t RootPages = static_cast<std::uint64_t>(RvtLevelPagesX(InConfig, RootLevel))
		* static_cast<std::uint64_t>(RvtLevelPagesY(InConfig, RootLevel));
	if (RootPages > static_cast<std::uint64_t>(InConfig.PhysicalPoolPages - 1u))
	{
		return SetError(OutError, "RVT physical pool cannot pin every root page");
	}

	// A failed earlier Initialize may have left pool / queue state behind.
	Pool.Reset();
	PageTable.clear();
	PendingBakes.clear();
	PendingKeys.clear();

	Config = InConfig;
	Volume = InVolume;
	Stats = FRvtStats{};
	MipCount = RvtMipCount(Config);
	FramesInFlight = static_cast<std::uint32_t>((std::max)(std::size_t{ 1 },
		Rhi.GetFramesInFlight()));
	LastEpoch = UINT64_MAX;
	FrameBakeCursor = 0;
	FrameSampleCursor = 0;

	if (!Pool.Initialize(Config))
	{
		return SetError(OutError, "RVT page pool initialization failed");
	}
	RebuildCpuPageTable();

	// Pin the coarsest mip page(s). They are the last-resort fallback and are never evicted
	// (UE TexturePagePool.cpp:334-338).
	for (std::uint32_t Y = 0; Y < RvtLevelPagesY(Config, RootLevel); ++Y)
	{
		for (std::uint32_t X = 0; X < RvtLevelPagesX(Config, RootLevel); ++X)
		{
			FRvtPagePool::FEviction Eviction;
			const std::uint32_t Slot = Pool.PinRootPage(RootLevel, X, Y, 0, Eviction);
			if (Slot == 0u || Eviction.bEvicted)
			{
				Pool.Reset();
				PageTable.clear();
				PendingBakes.clear();
				PendingKeys.clear();
				return SetError(OutError, "RVT root page pinning failed");
			}
			QueueBake(Slot, RootLevel, X, Y, 0);
		}
	}

	RhiDevice = &Rhi;

	// ── GPU resources ────────────────────────────────────────────────────────────────────────
	const std::size_t PageTableBytes = PageTable.size() * sizeof(std::uint32_t);
	const std::size_t BakeParamBytes = static_cast<std::size_t>(FramesInFlight)
		* KRvtBakeParamsPerFrame * KRvtParamSlotStride;
	const std::size_t SampleParamBytes = static_cast<std::size_t>(FramesInFlight)
		* KRvtSampleParamsPerFrame * KRvtParamSlotStride;
	const std::size_t QueryBytes = static_cast<std::size_t>(Config.SampleCapacity)
		* sizeof(FRvtGpuSampleQuery);
	const std::size_t OutputBytes = static_cast<std::size_t>(Config.SampleCapacity)
		* sizeof(FRvtGpuSampleOutput);
	const std::size_t FeedbackBytes = (static_cast<std::size_t>(Config.FeedbackCapacity) + 1u)
		* sizeof(std::uint32_t);

	const auto CreateBuffer = [&](std::size_t Bytes, ERHIBufferUsage Usage, ERHIMemoryUsage Memory,
		const char* Name) -> FRHIBufferHandle
	{
		return Rhi.CreateBuffer(FRHIBufferDesc{ static_cast<std::uint64_t>(Bytes), Usage, Memory, Name });
	};
	PageTableBuffer = CreateBuffer(PageTableBytes, ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst,
		ERHIMemoryUsage::GpuOnly, "VirtualTexture.PageTable");
	PageTableStaging = CreateBuffer(PageTableBytes, ERHIBufferUsage::TransferSrc,
		ERHIMemoryUsage::CpuToGpu, "VirtualTexture.PageTableUpload");
	BakeParamsBuffer = CreateBuffer(BakeParamBytes, ERHIBufferUsage::Uniform,
		ERHIMemoryUsage::CpuToGpu, "VirtualTexture.BakeParams");
	SampleParamsBuffer = CreateBuffer(SampleParamBytes, ERHIBufferUsage::Uniform,
		ERHIMemoryUsage::CpuToGpu, "VirtualTexture.SampleParams");
	QueryBuffer = CreateBuffer(QueryBytes, ERHIBufferUsage::Storage, ERHIMemoryUsage::CpuToGpu,
		"VirtualTexture.Queries");
	OutputBuffer = CreateBuffer(OutputBytes, ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc,
		ERHIMemoryUsage::GpuOnly, "VirtualTexture.SampleOutputs");
	FeedbackBuffer = CreateBuffer(FeedbackBytes, ERHIBufferUsage::Storage
			| ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc,
		ERHIMemoryUsage::GpuOnly, "VirtualTexture.Feedback");

	const auto CreateAtlas = [&](ERHIFormat Format, const char* Name) -> FRHITextureHandle
	{
		FRHITextureDesc Desc{};
		Desc.Width = static_cast<std::uint32_t>(AtlasWidth);
		Desc.Height = static_cast<std::uint32_t>(AtlasHeight);
		Desc.MipLevels = 1;
		Desc.Format = Format;
		Desc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::Storage
			| ERHITextureUsage::TransferSrc;
		Desc.DebugName = Name;
		return Rhi.CreateTexture(Desc);
	};
	Atlas[0] = CreateAtlas(ERHIFormat::R8G8B8A8_UNorm, "VirtualTexture.Atlas0_BaseColorRoughness");
	Atlas[1] = CreateAtlas(ERHIFormat::R8G8B8A8_UNorm, "VirtualTexture.Atlas1_NormalSpecularCoverage");
	// ERHIFormat has no R16_UNorm. R32_UInt is a mandatory storage-image format and carries the exact
	// 16-bit quantised world height; the sample shader bilinearly filters it with texelFetch.
	Atlas[2] = CreateAtlas(ERHIFormat::R32_UInt, "VirtualTexture.Atlas2_WorldHeight16");

	const bool bBuffersValid = PageTableBuffer.IsValid() && PageTableStaging.IsValid()
		&& BakeParamsBuffer.IsValid() && SampleParamsBuffer.IsValid() && QueryBuffer.IsValid()
		&& OutputBuffer.IsValid() && FeedbackBuffer.IsValid();
	const bool bTexturesValid = Atlas[0].IsValid() && Atlas[1].IsValid() && Atlas[2].IsValid();
	if (!bBuffersValid || !bTexturesValid)
	{
		ReleaseGpuResources();
		RhiDevice = nullptr;
		Pool.Reset();
		PageTable.clear();
		PendingBakes.clear();
		PendingKeys.clear();
		return SetError(OutError, "RVT GPU resource creation failed");
	}

	const auto CreatePipeline = [&](const char* ProgramId, const char* DebugName,
		std::uint32_t SampledCount, std::uint32_t UniformCount,
		std::uint32_t StorageBufferCount, std::uint32_t StorageImageCount)
		-> FRHIComputePipelineHandle
	{
		std::vector<std::uint32_t> Spirv;
		std::string Diagnostic;
		if (!Shaders.AcquireProgramForDevice(FProgramId::FromLiteral(ProgramId),
				EShaderStageType::Compute, {}, Spirv, nullptr, &Diagnostic) || Spirv.empty())
		{
			MAHO_LOG_ERROR("VirtualTexture", "the {} kernel could not be acquired: {}", DebugName,
				Diagnostic);
			return {};
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv = Spirv;
		Desc.PushConstantBytes = 0;
		Desc.UniformBindingCount = UniformCount;
		Desc.SampledTextureBindingCount = SampledCount;
		Desc.StorageBufferBindingCount = StorageBufferCount;
		Desc.StorageImageBindingCount = StorageImageCount;
		Desc.DebugName = DebugName;
		return Rhi.CreateComputePipeline(Desc);
	};
	BakePipeline = CreatePipeline(KRvtBakePageProgramId, "VirtualTexture.BakePage", 0u, 1u, 3u, 3u);
	SamplePipeline = CreatePipeline(KRvtSampleFeedbackProgramId, "VirtualTexture.SampleAndFeedback",
		3u, 1u, 4u, 0u);
	if (!BakePipeline.IsValid() || !SamplePipeline.IsValid())
	{
		ReleaseGpuResources();
		RhiDevice = nullptr;
		Pool.Reset();
		PageTable.clear();
		PendingBakes.clear();
		PendingKeys.clear();
		return SetError(OutError, "RVT compute pipeline creation failed");
	}

	// One blocking upload at Initialize only: the page-table header offsets and zero (invalid)
	// entries must exist before the first sample even if the caller forgets an early Flush.
	if (!Rhi.UploadBuffer(PageTableBuffer,
			std::as_bytes(std::span<const std::uint32_t>(PageTable.data(), PageTable.size()))))
	{
		ReleaseGpuResources();
		RhiDevice = nullptr;
		Pool.Reset();
		PageTable.clear();
		PendingBakes.clear();
		PendingKeys.clear();
		return SetError(OutError, "RVT initial page-table upload failed");
	}
	bPageTableDirty = false;
	AtlasState = ERHITextureState::Undefined;
	RhiDevice = &Rhi;
	bInitialized = true;

	MAHO_LOG_INFO("VirtualTexture",
		"session initialized: {}x{} virtual pages, tile {} border {}, pool {} slots, {} mip levels",
		Config.VirtualPagesX, Config.VirtualPagesY, Config.TileSize, Config.BorderSize,
		Config.PhysicalPoolPages, MipCount);
	return true;
}

// ── Splat source upload ──────────────────────────────────────────────────────────────────────

bool FRvtSession::SetSplatSource(const FRvtSplatInput& Input, std::string* OutError)
{
	if (!bInitialized || RhiDevice == nullptr)
	{
		return SetError(OutError, "VirtualTexture session is not initialized");
	}
	if (Input.LayerCount == 0u || Input.LayerCount > KRvtMaxLayers)
	{
		return SetError(OutError, "RVT LayerCount must be in [1, 16]");
	}
	if (Input.HeightmapWidth < 2u || Input.HeightmapHeight < 2u)
	{
		return SetError(OutError, "RVT heightmap must be at least 2x2");
	}
	const std::uint64_t TexelCount = static_cast<std::uint64_t>(Input.HeightmapWidth)
		* static_cast<std::uint64_t>(Input.HeightmapHeight);
	if (Input.Heightmap.size() != TexelCount)
	{
		return SetError(OutError, "RVT heightmap size does not match HeightmapWidth * HeightmapHeight");
	}
	if (Input.Weightmaps.size() != TexelCount * Input.LayerCount)
	{
		return SetError(OutError, "RVT weightmap size does not match LayerCount * width * height");
	}

	float Quad = Input.QuadSize;
	if (!(Quad > 0.0f) || !std::isfinite(Quad))
	{
		Quad = Volume.SizeXZ.X / static_cast<float>(Input.HeightmapWidth - 1u);
	}
	if (!(Quad > 0.0f) || !std::isfinite(Quad))
	{
		return SetError(OutError, "RVT QuadSize is invalid");
	}

	std::vector<std::uint32_t> HeightWords(static_cast<std::size_t>((TexelCount + 1u) / 2u), 0u);
	for (std::size_t I = 0; I < Input.Heightmap.size(); ++I)
	{
		const std::uint32_t Value = static_cast<std::uint32_t>(Input.Heightmap[I]);
		if ((I & 1u) != 0u) HeightWords[I >> 1u] |= Value << 16u;
		else HeightWords[I >> 1u] |= Value;
	}
	std::vector<std::uint32_t> WeightWords(
		static_cast<std::size_t>((TexelCount * Input.LayerCount + 3u) / 4u), 0u);
	for (std::size_t I = 0; I < Input.Weightmaps.size(); ++I)
	{
		WeightWords[I >> 2u] |= static_cast<std::uint32_t>(Input.Weightmaps[I]) << ((I & 3u) * 8u);
	}
	std::array<FRvtGpuLayerParam, KRvtMaxLayers> Params{};
	for (std::uint32_t I = 0; I < KRvtMaxLayers; ++I)
	{
		Params[I].BaseColor = Input.Layers[I].BaseColor;
		Params[I].Roughness = Input.Layers[I].Roughness;
		Params[I].Specular = Input.Layers[I].Specular;
		Params[I].HeightBias = Input.Layers[I].HeightBias;
		Params[I].NormalStrength = Input.Layers[I].NormalStrength;
		Params[I].TilingScale = Input.Layers[I].TilingScale;
	}

	const auto CreateBuffer = [&](std::size_t Bytes, const char* Name) -> FRHIBufferHandle
	{
		return RhiDevice->CreateBuffer(FRHIBufferDesc{ static_cast<std::uint64_t>(Bytes),
			ERHIBufferUsage::Storage, ERHIMemoryUsage::CpuToGpu, Name });
	};
	const std::size_t HeightBytes = HeightWords.size() * sizeof(std::uint32_t);
	const std::size_t WeightBytes = WeightWords.size() * sizeof(std::uint32_t);
	const std::size_t LayerBytes = Params.size() * sizeof(FRvtGpuLayerParam);
	FRHIBufferHandle NewHeightmap = CreateBuffer(HeightBytes, "VirtualTexture.Heightmap");
	FRHIBufferHandle NewWeightmap = CreateBuffer(WeightBytes, "VirtualTexture.Weightmaps");
	FRHIBufferHandle NewLayers = CreateBuffer(LayerBytes, "VirtualTexture.LayerParams");
	const auto DestroyNew = [&]()
	{
		if (NewHeightmap.IsValid()) RhiDevice->DestroyBuffer(NewHeightmap);
		if (NewWeightmap.IsValid()) RhiDevice->DestroyBuffer(NewWeightmap);
		if (NewLayers.IsValid()) RhiDevice->DestroyBuffer(NewLayers);
	};
	if (!NewHeightmap.IsValid() || !NewWeightmap.IsValid() || !NewLayers.IsValid())
	{
		DestroyNew();
		return SetError(OutError, "RVT splat source buffer creation failed");
	}
	const bool bUploaded = RhiDevice->UploadBuffer(NewHeightmap,
			std::as_bytes(std::span<const std::uint32_t>(HeightWords.data(), HeightWords.size())))
		&& RhiDevice->UploadBuffer(NewWeightmap,
			std::as_bytes(std::span<const std::uint32_t>(WeightWords.data(), WeightWords.size())))
		&& RhiDevice->UploadBuffer(NewLayers,
			std::as_bytes(std::span<const FRvtGpuLayerParam>(Params.data(), Params.size())));
	if (!bUploaded)
	{
		DestroyNew();
		return SetError(OutError, "RVT splat source upload failed");
	}

	if (HeightmapBuffer.IsValid()) RhiDevice->DestroyBuffer(HeightmapBuffer);
	if (WeightmapBuffer.IsValid()) RhiDevice->DestroyBuffer(WeightmapBuffer);
	if (LayerParamsBuffer.IsValid()) RhiDevice->DestroyBuffer(LayerParamsBuffer);
	HeightmapBuffer = NewHeightmap;
	WeightmapBuffer = NewWeightmap;
	LayerParamsBuffer = NewLayers;
	HeightmapWidth = Input.HeightmapWidth;
	HeightmapHeight = Input.HeightmapHeight;
	LayerCount = Input.LayerCount;
	QuadSize = Quad;

	// The splat source is the authority for every physical page's content, so replacing it
	// invalidates every CPU-cached page mapping. Rebuild an empty page table, restore the pinned
	// root page(s) and queue them again; the next FlushPageTableUpload publishes the invalidation.
	if (!Pool.Initialize(Config))
	{
		bSplatReady = false;
		return SetError(OutError, "RVT page pool reset after splat source change failed");
	}
	RebuildCpuPageTable();
	PendingBakes.clear();
	PendingKeys.clear();
	const std::uint32_t RootLevel = MipCount - 1u;
	for (std::uint32_t Y = 0; Y < RvtLevelPagesY(Config, RootLevel); ++Y)
	{
		for (std::uint32_t X = 0; X < RvtLevelPagesX(Config, RootLevel); ++X)
		{
			FRvtPagePool::FEviction Eviction;
			const std::uint32_t Slot = Pool.PinRootPage(RootLevel, X, Y, 0, Eviction);
			if (Slot == 0u || Eviction.bEvicted)
			{
				bSplatReady = false;
				return SetError(OutError, "RVT root page pinning after splat source change failed");
			}
			QueueBake(Slot, RootLevel, X, Y, 0);
		}
	}
	bPageTableDirty = true;
	bSplatReady = true;
	return true;
}

// ── Bake recording ───────────────────────────────────────────────────────────────────────────

void FRvtSession::QueueBake(std::uint32_t Slot, std::uint32_t Level, std::uint32_t PageX,
	std::uint32_t PageY, std::uint64_t Frame)
{
	const std::uint64_t Key = PageKey(Level, PageX, PageY);
	if (!PendingKeys.insert(Key).second) return;
	PendingBakes.push_back(FPendingBake{ Slot, Level, PageX, PageY, Frame });
}

void FRvtSession::FillBakeBlock(const FPendingBake& Pending, FRvtBakeParamBlock& Block) const
{
	const std::uint32_t PagesX = RvtLevelPagesX(Config, Pending.Level);
	const std::uint32_t PagesY = RvtLevelPagesY(Config, Pending.Level);
	const std::uint32_t PageSize = RvtPageSize(Config);
	const float UvMinX = static_cast<float>(Pending.PageX) / static_cast<float>(PagesX);
	const float UvMinY = static_cast<float>(Pending.PageY) / static_cast<float>(PagesY);
	const float UvSizeX = 1.0f / static_cast<float>(PagesX);
	const float UvSizeY = 1.0f / static_cast<float>(PagesY);
	const float BorderExpandX = UvSizeX * static_cast<float>(Config.BorderSize)
		/ static_cast<float>(Config.TileSize);
	const float BorderExpandY = UvSizeY * static_cast<float>(Config.BorderSize)
		/ static_cast<float>(Config.TileSize);

	Block.TargetOffset = FVec4(static_cast<float>(RvtAtlasPageX(Config, Pending.Slot)) * PageSize,
		static_cast<float>(RvtAtlasPageY(Config, Pending.Slot)) * PageSize,
		static_cast<float>(PageSize), static_cast<float>(Config.TileSize));
	Block.VirtualUv = FVec4(UvMinX, UvMinY, UvSizeX, UvSizeY);
	Block.Border = FVec4(BorderExpandX, BorderExpandY, static_cast<float>(Config.BorderSize), 0.0f);
	Block.Heightmap = FVec4(static_cast<float>(HeightmapWidth), static_cast<float>(HeightmapHeight),
		static_cast<float>(LayerCount), 0.0f);
	Block.VolumeHeight = FVec4(Volume.MinY, Volume.HeightRange(), Volume.SizeXZ.X, Volume.SizeXZ.Y);
	Block.AxisX = FVec4(Volume.AxisX.X, Volume.AxisX.Y, Volume.AxisX.Z, QuadSize);
	Block.AxisZ = FVec4(Volume.AxisZ.X, Volume.AxisZ.Y, Volume.AxisZ.Z, 0.0f);
}

std::uint32_t FRvtSession::RecordBakePendingPages(IRHICommandList& Cmd,
	std::uint32_t MaxPagesPerFrame)
{
	if (!bInitialized || RhiDevice == nullptr || !bSplatReady || !BakePipeline.IsValid())
	{
		return 0u;
	}
	if (PendingBakes.empty() || MaxPagesPerFrame == 0u) return 0u;

	EnsureFrameCursor();
	if (FrameBakeCursor >= KRvtBakeParamsPerFrame) return 0u;
	const std::uint32_t Available = KRvtBakeParamsPerFrame - FrameBakeCursor;
	const std::uint32_t Limit = (std::min)({ MaxPagesPerFrame,
		static_cast<std::uint32_t>((std::min)(PendingBakes.size(),
			static_cast<std::size_t>(Available))), Available });
	if (Limit == 0u) return 0u;

	EnsureAtlasState(Cmd, ERHITextureState::StorageWrite);
	Cmd.BindComputePipeline(BakePipeline);
	Cmd.BindStorageBuffer(0, HeightmapBuffer);
	Cmd.BindStorageBuffer(1, WeightmapBuffer);
	Cmd.BindStorageBuffer(2, LayerParamsBuffer);
	Cmd.BindStorageTexture(0, Atlas[0]);
	Cmd.BindStorageTexture(1, Atlas[1]);
	Cmd.BindStorageTexture(2, Atlas[2]);

	const std::uint32_t Groups = (RvtPageSize(Config) + 7u) / 8u;
	std::uint32_t Count = 0;
	for (; Count < Limit; ++Count)
	{
		const FPendingBake Pending = PendingBakes.front();
		FRvtBakeParamBlock Block{};
		FillBakeBlock(Pending, Block);
		const std::uint64_t FrameSlot = LastEpoch % static_cast<std::uint64_t>(FramesInFlight);
		const std::uint32_t ParamSlot = static_cast<std::uint32_t>(FrameSlot) * KRvtBakeParamsPerFrame
			+ FrameBakeCursor;
		const std::uint64_t ParamOffset = static_cast<std::uint64_t>(ParamSlot) * KRvtParamSlotStride;
		if (!RhiDevice->UploadBuffer(BakeParamsBuffer,
				std::as_bytes(std::span<const FRvtBakeParamBlock>(&Block, 1)), ParamOffset))
		{
			break;
		}
		Cmd.BindUniformBuffer(0, BakeParamsBuffer, ParamOffset, KRvtBakeBlockBytes);
		Cmd.Dispatch(Groups, Groups, 1u);

		Pool.MarkResident(Pending.Slot, Pending.Frame);
		const std::uint32_t Packed = PackPageTableEntry(Pending.Level,
			RvtAtlasPageX(Config, Pending.Slot), RvtAtlasPageY(Config, Pending.Slot));
		SetPageTableEntry(Pending.Level, Pending.PageX, Pending.PageY, Packed);
		++Stats.TotalBakes;
		PendingKeys.erase(PageKey(Pending.Level, Pending.PageX, Pending.PageY));
		PendingBakes.pop_front();
		++FrameBakeCursor;
	}

	// The atlas must be readable by the sample pass; the caller records the sample after this call.
	EnsureAtlasState(Cmd, ERHITextureState::ShaderRead);
	return Count;
}

// ── Sample / feedback ────────────────────────────────────────────────────────────────────────

void FRvtSession::FillSampleBlock(FRvtSampleParamBlock& Block) const
{
	FVec2 Snap{ 0.0f, 0.0f };
	if (Volume.bSnapHalfTexel)
	{
		const FVec2 Virtual = RvtVirtualTextureSizePixels(Config);
		Snap.X = -0.5f / (std::max)(Virtual.X, 1.0f);
		Snap.Y = -0.5f / (std::max)(Virtual.Y, 1.0f);
	}
	const FVec2 AtlasPixels = RvtAtlasPixelSize(Config);
	Block.VolumeOrigin = FVec4(Volume.Origin.X, Volume.Origin.Y, Volume.Origin.Z, 0.0f);
	Block.VolumeAxisX = FVec4(Volume.AxisX.X, Volume.AxisX.Y, Volume.AxisX.Z, Volume.SizeXZ.X);
	Block.VolumeAxisZ = FVec4(Volume.AxisZ.X, Volume.AxisZ.Y, Volume.AxisZ.Z, Volume.SizeXZ.Y);
	Block.VolumeHeight = FVec4(Volume.MinY, Volume.HeightRange(), 0.0f, 0.0f);
	Block.VolumeSnap = FVec4(Snap.X, Snap.Y, 0.0f, 0.0f);
	Block.PageTableInfo = FVec4(static_cast<float>(Config.VirtualPagesX),
		static_cast<float>(Config.VirtualPagesY), static_cast<float>(MipCount), 0.0f);
	Block.AtlasInfo = FVec4(static_cast<float>(RvtPageSize(Config)),
		static_cast<float>(Config.TileSize), static_cast<float>(Config.BorderSize), 0.0f);
	Block.AtlasSize = FVec4(AtlasPixels.X, AtlasPixels.Y, 0.0f, 0.0f);
	Block.FallbackColor = FVec4(Config.FallbackBaseColor.X, Config.FallbackBaseColor.Y,
		Config.FallbackBaseColor.Z, 0.0f);
	Block.FallbackParams = FVec4(Config.FallbackRoughness, Config.FallbackSpecular,
		Config.FallbackWorldY, 0.0f);
	Block.FeedbackInfo = FVec4(static_cast<float>(Config.FeedbackCapacity),
		static_cast<float>(Config.SpaceId), Config.bEnableRvt ? 1.0f : 0.0f,
		Config.bEnableRvtBlend ? 1.0f : 0.0f);
	Block.BlendInfo = FVec4(Config.BlendWidth, Config.BlendContrast,
		static_cast<float>(SampleCount), 0.0f);
}

void FRvtSession::EnsureFrameCursor()
{
	if (RhiDevice == nullptr) return;
	const std::uint64_t Epoch = RhiDevice->GetCurrentFrameEpoch();
	if (Epoch != LastEpoch)
	{
		LastEpoch = Epoch;
		FrameBakeCursor = 0;
		FrameSampleCursor = 0;
	}
}

void FRvtSession::EnsureAtlasState(IRHICommandList& Cmd, ERHITextureState NewState)
{
	if (AtlasState == NewState) return;
	for (FRHITextureHandle& Texture : Atlas)
	{
		if (Texture.IsValid()) Cmd.TransitionTexture(Texture, AtlasState, NewState);
	}
	AtlasState = NewState;
}

bool FRvtSession::SetSampleQueries(std::span<const FRvtGpuSampleQuery> Queries,
	std::string* OutError)
{
	if (!bInitialized || RhiDevice == nullptr || !QueryBuffer.IsValid())
	{
		return SetError(OutError, "VirtualTexture session is not initialized");
	}
	if (Queries.size() > Config.SampleCapacity)
	{
		return SetError(OutError, "RVT sample query count exceeds SampleCapacity");
	}
	if (Queries.empty())
	{
		SampleCount = 0;
		return true;
	}
	if (!RhiDevice->UploadBuffer(QueryBuffer, std::as_bytes(Queries)))
	{
		return SetError(OutError, "RVT sample query upload failed");
	}
	SampleCount = static_cast<std::uint32_t>(Queries.size());
	return true;
}

bool FRvtSession::RecordSampleAndFeedback(IRHICommandList& Cmd, std::uint32_t InSampleCount)
{
	if (!bInitialized || RhiDevice == nullptr || !SamplePipeline.IsValid())
	{
		return false;
	}
	const std::uint32_t Count = InSampleCount == 0u ? SampleCount : InSampleCount;
	if (Count > SampleCount || Count > Config.SampleCapacity)
	{
		return false;
	}
	if (Count == 0u) return true;

	EnsureFrameCursor();
	if (FrameSampleCursor >= KRvtSampleParamsPerFrame) return false;
	const std::uint64_t FrameSlot = LastEpoch % static_cast<std::uint64_t>(FramesInFlight);
	const std::uint32_t ParamSlot = static_cast<std::uint32_t>(FrameSlot) * KRvtSampleParamsPerFrame
		+ FrameSampleCursor;
	const std::uint64_t ParamOffset = static_cast<std::uint64_t>(ParamSlot) * KRvtParamSlotStride;

	FRvtSampleParamBlock Block{};
	FillSampleBlock(Block);
	Block.BlendInfo.Z = static_cast<float>(Count);
	if (!RhiDevice->UploadBuffer(SampleParamsBuffer,
			std::as_bytes(std::span<const FRvtSampleParamBlock>(&Block, 1)), ParamOffset))
	{
		return false;
	}

	EnsureAtlasState(Cmd, ERHITextureState::ShaderRead);

	// Reset the feedback counter inside the submission (never a blocking readback): FillBuffer is a
	// transfer command, so the buffer makes a round trip TransferDst -> StorageReadWrite around it.
	Cmd.BufferBarrier(FeedbackBuffer, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::TransferDst);
	Cmd.FillBuffer(FeedbackBuffer, 0, sizeof(std::uint32_t), 0u);
	Cmd.BufferBarrier(FeedbackBuffer, ERHIBufferState::TransferDst,
		ERHIBufferState::StorageReadWrite);

	Cmd.BindComputePipeline(SamplePipeline);
	Cmd.BindUniformBuffer(0, SampleParamsBuffer, ParamOffset, KRvtSampleBlockBytes);
	Cmd.BindSampledTexture(0, Atlas[0], ERHISamplerType::LinearClamp);
	Cmd.BindSampledTexture(1, Atlas[1], ERHISamplerType::LinearClamp);
	Cmd.BindSampledTexture(2, Atlas[2], ERHISamplerType::NearestClamp);
	// The page table may have arrived through the blocking Initialize upload or through
	// FlushPageTableUpload's transfer copy; one transfer->compute dependency covers both.
	Cmd.BufferBarrier(PageTableBuffer, ERHIBufferState::TransferDst,
		ERHIBufferState::StorageReadWrite);
	Cmd.BindStorageBuffer(0, PageTableBuffer);
	Cmd.BindStorageBuffer(1, QueryBuffer);
	Cmd.BindStorageBuffer(2, OutputBuffer);
	Cmd.BindStorageBuffer(3, FeedbackBuffer);
	Cmd.Dispatch((Count + 63u) / 64u, 1u, 1u);

	++FrameSampleCursor;
	return true;
}

// ── Feedback consumption ─────────────────────────────────────────────────────────────────────

void FRvtSession::MapNearestCoarse(std::uint32_t Level, std::uint32_t PageX, std::uint32_t PageY)
{
	std::uint32_t ResidentLevel = 0;
	std::uint32_t ResidentX = 0;
	std::uint32_t ResidentY = 0;
	std::uint32_t ResidentSlot = 0;
	if (Pool.FindNearestResidentPage(PageX, PageY, Level, ResidentLevel, ResidentX, ResidentY,
			ResidentSlot))
	{
		(void)ResidentX;
		(void)ResidentY;
		SetPageTableEntry(Level, PageX, PageY, PackPageTableEntry(ResidentLevel,
			RvtAtlasPageX(Config, ResidentSlot), RvtAtlasPageY(Config, ResidentSlot)));
		++Stats.CoarseFallbacks;
		return;
	}
	SetPageTableEntry(Level, PageX, PageY, 0u);
	++Stats.FallbackMisses;
}

void FRvtSession::RemapEvictedSlot(const FRvtPagePool::FEviction& Eviction)
{
	const std::uint32_t EvictedPageX = RvtAtlasPageX(Config, Eviction.Slot);
	const std::uint32_t EvictedPageY = RvtAtlasPageY(Config, Eviction.Slot);
	for (std::uint32_t Level = 0; Level < MipCount; ++Level)
	{
		const std::uint32_t Width = RvtLevelPagesX(Config, Level);
		const std::uint32_t Height = RvtLevelPagesY(Config, Level);
		for (std::uint32_t Y = 0; Y < Height; ++Y)
		{
			for (std::uint32_t X = 0; X < Width; ++X)
			{
				const std::uint32_t Index = PageTableIndex(Level, X, Y);
				const std::uint32_t Entry = PageTable[Index];
				if ((Entry >> 4u) == 0u) continue;
				if (((Entry >> 4u) & 0xFFu) == EvictedPageX
					&& ((Entry >> 12u) & 0xFFu) == EvictedPageY)
				{
					MapNearestCoarse(Level, X, Y);
				}
			}
		}
	}
}

void FRvtSession::ConsumeFeedbackRequests(std::span<const std::uint32_t> PackedRequests,
	std::uint64_t FrameIndex)
{
	if (!bInitialized) return;

	std::vector<std::uint32_t> Sorted;
	Sorted.reserve(PackedRequests.size());
	for (std::uint32_t Packed : PackedRequests)
	{
		const FRvtFeedbackRequest Request = UnpackFeedbackRequest(Packed);
		if (Request.SpaceId != (Config.SpaceId & 0xFu)) continue;
		std::int32_t Level = Request.Level;
		if (Level < 0) Level = 0;
		if (static_cast<std::uint32_t>(Level) >= MipCount) continue;
		if (Request.PageX >= RvtLevelPagesX(Config, static_cast<std::uint32_t>(Level))
			|| Request.PageY >= RvtLevelPagesY(Config, static_cast<std::uint32_t>(Level))) continue;
		Sorted.push_back(PackFeedbackRequest(Request.PageX, Request.PageY,
			static_cast<std::uint32_t>(Level), Config.SpaceId));
	}
	std::sort(Sorted.begin(), Sorted.end());
	Sorted.erase(std::unique(Sorted.begin(), Sorted.end()), Sorted.end());

	for (std::uint32_t Packed : Sorted)
	{
		const FRvtFeedbackRequest Request = UnpackFeedbackRequest(Packed);
		const std::uint32_t Level = Request.Level < 0 ? 0u
			: static_cast<std::uint32_t>(Request.Level);
		const std::uint32_t PageX = Request.PageX;
		const std::uint32_t PageY = Request.PageY;

		const std::uint32_t ResidentSlot = Pool.FindResident(Level, PageX, PageY);
		if (ResidentSlot != 0u)
		{
			++Stats.CacheHits;
			Pool.Touch(ResidentSlot, FrameIndex);
			SetPageTableEntry(Level, PageX, PageY, PackPageTableEntry(Level,
				RvtAtlasPageX(Config, ResidentSlot), RvtAtlasPageY(Config, ResidentSlot)));
			continue;
		}

		++Stats.CacheMisses;
		const std::uint64_t Key = PageKey(Level, PageX, PageY);
		if (!PendingKeys.contains(Key))
		{
			FRvtPagePool::FEviction Eviction;
			const std::uint32_t Slot = Pool.Allocate(Level, PageX, PageY, FrameIndex, Eviction);
			if (Slot != 0u)
			{
				if (Eviction.bEvicted)
				{
					++Stats.Evictions;
					RemapEvictedSlot(Eviction);
				}
				QueueBake(Slot, Level, PageX, PageY, FrameIndex);
			}
		}
		MapNearestCoarse(Level, PageX, PageY);
	}
}

// ── Page-table upload ────────────────────────────────────────────────────────────────────────

bool FRvtSession::FlushPageTableUpload(IRHICommandList& Cmd)
{
	if (!bInitialized || RhiDevice == nullptr || !PageTableBuffer.IsValid()
		|| !PageTableStaging.IsValid())
	{
		return false;
	}
	if (!bPageTableDirty) return true;

	const std::size_t Bytes = PageTable.size() * sizeof(std::uint32_t);
	if (!RhiDevice->UploadBuffer(PageTableStaging,
			std::as_bytes(std::span<const std::uint32_t>(PageTable.data(), PageTable.size()))))
	{
		return false;
	}
	Cmd.BufferBarrier(PageTableBuffer, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::TransferDst);
	Cmd.CopyBuffer(PageTableStaging, PageTableBuffer, Bytes, 0, 0);
	Cmd.BufferBarrier(PageTableBuffer, ERHIBufferState::TransferDst,
		ERHIBufferState::StorageReadWrite);
	bPageTableDirty = false;
	return true;
}

// ── Stats ───────────────────────────────────────────────────────────────────────────────────

FRvtStats FRvtSession::GetStats() const
{
	FRvtStats Out = Stats;
	Out.ResidentPages = Pool.ResidentCount();
	Out.PinnedPages = Pool.PinnedCount();
	return Out;
}

} // namespace Maho::VirtualTextureDetail
