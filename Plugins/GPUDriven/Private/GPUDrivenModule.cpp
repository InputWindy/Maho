/// @file
/// @brief `GPUDriven.dll` — module lifecycle, the SoA mega geometry pool, the GPU scene and the
///        `Scene3D` draw feature.
///
/// This file is **stage 2a** of the Step 2 plan (`docs/GPU_DRIVEN_STEP2_PLAN.md`): the plugin, the public
/// ABI, the real GPU pool buffers and the per-slot instance buffers are in place and installable, and
/// the `Scene3D` feature is registered with the renderer. The cull compute pass and the MDI draw land in
/// stage 2b (`SetupPassesForFrame` currently records nothing), which is why `GetGpuVisibleCount` still
/// answers `false`: there is no count buffer to read back yet.
///
/// Why the pool is four SEPARATE buffers instead of one interleaved vertex struct: the renderer's whole
/// vertex pipeline is SoA (`VertexFactory.h`), so a position-only consumer pays 12 B per vertex instead
/// of 32, and a mesh append is a `push_back` into four vectors with no repacking at upload time.
#include "GPUDrivenInternal.h"

#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <span>
#include <vector>

namespace Maho::GPUDriven
{

namespace
{

/// @brief Bytes reserved on the first pool growth (a few hundred props without a second re-upload).
constexpr std::size_t KInitialVertexCapacity = 8192;
constexpr std::size_t KInitialIndexCapacity  = 24576;

/// @brief Rounds a required size up to the next power-of-two-ish capacity (amortized appends).
[[nodiscard]] std::size_t GrowCapacity(std::size_t Current, std::size_t Required) noexcept
{
	std::size_t Capacity = (Current == 0) ? KInitialVertexCapacity : Current;
	while (Capacity < Required)
	{
		Capacity *= 2;
	}
	return Capacity;
}

/// @brief Object-space bound of a position stream (centre + enclosing sphere radius).
void ComputeBounds(std::span<const FVec3> Positions, FVec3& OutCenter, float& OutRadius) noexcept
{
	OutCenter = FVec3{};
	OutRadius = 0.0f;
	if (Positions.empty())
	{
		return;
	}
	FVec3 Minimum = Positions[0];
	FVec3 Maximum = Positions[0];
	for (const FVec3& Position : Positions)
	{
		Minimum = FVec3{ (std::min)(Minimum.X, Position.X), (std::min)(Minimum.Y, Position.Y),
			(std::min)(Minimum.Z, Position.Z) };
		Maximum = FVec3{ (std::max)(Maximum.X, Position.X), (std::max)(Maximum.Y, Position.Y),
			(std::max)(Maximum.Z, Position.Z) };
	}
	OutCenter = (Minimum + Maximum) * 0.5f;
	OutRadius = (Maximum - OutCenter).Length();
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The Scene3D feature adapter
// ══════════════════════════════════════════════════════════════════════════════════════════════

FGPUDrivenDrawFeature::FGPUDrivenDrawFeature(FGPUDrivenModule& InOwner)
	: Owner(InOwner)
{
}

bool FGPUDrivenDrawFeature::InitializeResources(IRenderService& Render, IRHI& RHI)
{
	return Owner.EnsureGpuResources(Render, RHI);
}

void FGPUDrivenDrawFeature::ReleaseResources(IRHI& RHI)
{
	// Nothing is owned by the feature itself: the pool, the instance buffers and the pipelines belong to
	// the module, which releases them in its own `Shutdown` (the renderer unregisters features BEFORE it
	// tears its caches down, so destroying handles here would free what the module still reports).
	(void)RHI;
}

void FGPUDrivenDrawFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	Owner.SetupPassesForFrame(RDG, Adv);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════

FGPUDrivenModule::FGPUDrivenModule()
	: Feature(*this)
{
	InstanceTable.reserve(KGPUDrivenMaxInstances / 4u);
	Ranges.reserve(64);
}

FGPUDrivenModule::~FGPUDrivenModule() = default;

bool FGPUDrivenModule::Startup(FModuleContext& Context)
{
	IRenderService* const RenderService = GetRenderService();
	if (RenderService == nullptr)
	{
		MAHO_LOG_ERROR("GPUDriven", "the IRenderService is absent (Render must be installed first)");
		return false;
	}
	IRHI* const Rhi = GetRHI();
	if (Rhi == nullptr)
	{
		MAHO_LOG_ERROR("GPUDriven", "the IRHI is absent (RHI must be installed first)");
		return false;
	}

	Render = RenderService;
	RHI    = Rhi;

	if (!RenderService->RegisterFeature(&Feature))
	{
		MAHO_LOG_ERROR("GPUDriven", "RegisterFeature('{}') was rejected", Feature.GetName());
		return false;
	}

	if (!Context.Services.Register<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this)))
	{
		MAHO_LOG_ERROR("GPUDriven", "the IGPUDrivenService slot was already taken");
		(void)RenderService->UnregisterFeature(&Feature);
		return false;
	}

	MAHO_LOG_INFO("GPUDriven", "installed: Scene3D draw feature + IGPUDrivenService (features={})",
		RenderService->GetFeatureCount());
	return true;
}

void FGPUDrivenModule::Shutdown(FModuleContext& Context)
{
	(void)Context.Services.Unregister<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this));

	if (IRenderService* const RenderService = GetRenderService())
	{
		(void)RenderService->UnregisterFeature(&Feature);
	}
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	MAHO_LOG_INFO("GPUDriven", "shut down");
}

bool FGPUDrivenModule::Initialize(std::uint32_t InMaxInstances, std::uint32_t InMaxMeshRanges)
{
	if (bResourcesReady)
	{
		return true;
	}
	if (RHI == nullptr || Render == nullptr)
	{
		MAHO_LOG_ERROR("GPUDriven", "Initialize before the module was installed");
		return false;
	}
	if (!Render->IsInitialized())
	{
		MAHO_LOG_ERROR("GPUDriven", "Initialize before IRenderService::Initialize");
		return false;
	}

	const std::uint32_t ClampedInstances = (std::max)(1u, (std::min)(
		InMaxInstances, static_cast<std::uint32_t>(KGPUDrivenMaxInstances)));
	const std::uint32_t ClampedRanges = (std::max)(1u, (std::min)(
		InMaxMeshRanges, static_cast<std::uint32_t>(KGPUDrivenMaxMeshRanges)));

	// The bounds must be set BEFORE the per-slot buffers are created: the buffer size comes from
	// `MaxInstances`, so creating first would allocate the documented maximum instead of what was asked.
	MaxInstances  = ClampedInstances;
	MaxMeshRanges = ClampedRanges;

	if (!EnsureGpuResources(*Render, *RHI))
	{
		return false;
	}

	InstanceTable.reserve(MaxInstances);
	Ranges.reserve(MaxMeshRanges);

	bResourcesReady = true;
	MAHO_LOG_INFO("GPUDriven",
		"initialized: maxInstances={} maxMeshRanges={} slots={} indirect={}", MaxInstances,
		MaxMeshRanges, SlotCount, bIndirectSupported);
	return true;
}

void FGPUDrivenModule::Shutdown()
{
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	MaxInstances    = 0;
	MaxMeshRanges   = 0;
	SlotCount       = 0;
	bResourcesReady = false;
	MAHO_LOG_INFO("GPUDriven", "released every pool / instance buffer");
}

bool FGPUDrivenModule::IsInitialized() const noexcept
{
	return bResourcesReady;
}

bool FGPUDrivenModule::IsIndirectSupported() const noexcept
{
	return bIndirectSupported;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// GPU resources
// ══════════════════════════════════════════════════════════════════════════════════════════════

bool FGPUDrivenModule::EnsureGpuResources(IRenderService& InRender, IRHI& InRHI)
{
	Render = &InRender;
	RHI    = &InRHI;

	bIndirectSupported = InRHI.GetCapabilities().bMultiDrawIndirect;

	// One instance buffer per ring slot: a slot's buffer is written while a previous frame that used the
	// SAME slot has already been fenced (the renderer's admission task).
	const std::size_t FramesInFlight = (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight());
	SlotCount = (std::min)(FramesInFlight, KMaxSlots);
	return CreateSlotBuffers(SlotCount);
}

bool FGPUDrivenModule::CreateSlotBuffers(std::size_t InSlotCount)
{
	if (RHI == nullptr)
	{
		return false;
	}
	if (MaxInstances == 0)
	{
		// `Initialize` normally sets the bound first; a renderer that initializes the feature before the
		// owner calls `Initialize` gets the documented maximum instead of a zero-byte buffer.
		MaxInstances = static_cast<std::uint32_t>(KGPUDrivenMaxInstances);
	}

	for (std::size_t Slot = 0; Slot < InSlotCount && Slot < KMaxSlots; ++Slot)
	{
		if (InstanceBuffers[Slot].IsValid())
		{
			continue;
		}
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(KInstanceBytes) * MaxInstances;
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "GPUDriven.Instances";
		InstanceBuffers[Slot] = RHI->CreateBuffer(Desc);
		if (!InstanceBuffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "instance buffer creation failed (slot={})", Slot);
			ReleaseSlotBuffers();
			return false;
		}
	}
	return true;
}

void FGPUDrivenModule::ReleaseSlotBuffers()
{
	for (FRHIBufferHandle& Buffer : InstanceBuffers)
	{
		if (Buffer.IsValid() && RHI != nullptr)
		{
			RHI->DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
}

void FGPUDrivenModule::ReleaseGpuResources(IRHI& InRHI)
{
	for (FRHIBufferHandle* Buffer : { &PositionBuffer, &NormalBuffer, &UVBuffer, &IndexBuffer })
	{
		if (Buffer->IsValid())
		{
			InRHI.DestroyBuffer(*Buffer);
		}
		*Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : InstanceBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}

	PoolPositions.clear();
	PoolNormals.clear();
	PoolUV0.clear();
	PoolIndices.clear();
	Ranges.clear();
	InstanceTable.clear();
	VertexCapacity = 0;
	IndexCapacity  = 0;
	SlotCount      = 0;
	bResourcesReady = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The mega geometry pool
// ══════════════════════════════════════════════════════════════════════════════════════════════

bool FGPUDrivenModule::EnsurePoolCapacity(std::size_t RequiredVertices, std::size_t RequiredIndices)
{
	if (RHI == nullptr)
	{
		return false;
	}

	const bool bGrowVertices = RequiredVertices > VertexCapacity;
	const bool bGrowIndices  = RequiredIndices > IndexCapacity;
	if (!bGrowVertices && !bGrowIndices)
	{
		return true;
	}

	const std::size_t NewVertexCapacity = GrowCapacity(VertexCapacity, RequiredVertices);
	const std::size_t NewIndexCapacity  = GrowCapacity(IndexCapacity, RequiredIndices);

	// Create the NEW buffers first and only then destroy the old ones: a failure leaves the pool exactly
	// as it was instead of destroying geometry the caller already registered.
	FRHIBufferHandle NewPosition{};
	FRHIBufferHandle NewNormal{};
	FRHIBufferHandle NewUV{};
	FRHIBufferHandle NewIndex{};

	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewVertexCapacity) * sizeof(FVec3);
		Desc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = "GPUDriven.PoolPosition";
		NewPosition = RHI->CreateBuffer(Desc);
		Desc.DebugName = "GPUDriven.PoolNormal";
		NewNormal = RHI->CreateBuffer(Desc);
	}
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewVertexCapacity) * sizeof(FVec2);
		Desc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = "GPUDriven.PoolUV0";
		NewUV = RHI->CreateBuffer(Desc);
	}
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewIndexCapacity) * sizeof(std::uint32_t);
		Desc.Usage     = ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = "GPUDriven.PoolIndex";
		NewIndex = RHI->CreateBuffer(Desc);
	}

	if (!NewPosition.IsValid() || !NewNormal.IsValid() || !NewUV.IsValid() || !NewIndex.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "pool growth failed: {} vertices / {} indices", NewVertexCapacity,
			NewIndexCapacity);
		for (FRHIBufferHandle* Buffer : { &NewPosition, &NewNormal, &NewUV, &NewIndex })
		{
			if (Buffer->IsValid())
			{
				RHI->DestroyBuffer(*Buffer);
			}
		}
		return false;
	}

	for (FRHIBufferHandle* Buffer : { &PositionBuffer, &NormalBuffer, &UVBuffer, &IndexBuffer })
	{
		if (Buffer->IsValid())
		{
			RHI->DestroyBuffer(*Buffer);
		}
	}
	PositionBuffer = NewPosition;
	NormalBuffer   = NewNormal;
	UVBuffer       = NewUV;
	IndexBuffer    = NewIndex;
	VertexCapacity = NewVertexCapacity;
	IndexCapacity  = NewIndexCapacity;
	return true;
}

bool FGPUDrivenModule::UploadPool()
{
	if (RHI == nullptr)
	{
		return false;
	}
	if (PoolPositions.empty() || PoolIndices.empty())
	{
		return true;
	}

	// A BLOCKING one-shot upload (staging + fence), which is why `RegisterMesh` documents "call at a frame
	// boundary": this path runs at level load, never per frame.
	const auto Upload = [this](FRHIBufferHandle Buffer, const auto& Array) -> bool
	{
		if (!Buffer.IsValid() || Array.empty())
		{
			return true;
		}
		return RHI->UploadBuffer(Buffer, std::as_bytes(std::span<const std::decay_t<decltype(Array[0])>>(
									 Array.data(), Array.size())));
	};

	if (!Upload(PositionBuffer, PoolPositions) || !Upload(NormalBuffer, PoolNormals)
		|| !Upload(UVBuffer, PoolUV0) || !Upload(IndexBuffer, PoolIndices))
	{
		MAHO_LOG_ERROR("GPUDriven", "pool upload failed ({} vertices / {} indices)",
			PoolPositions.size(), PoolIndices.size());
		return false;
	}
	return true;
}

std::uint32_t FGPUDrivenModule::RegisterMesh(const FGPUDrivenMeshDesc& Desc)
{
	if (!bResourcesReady)
	{
		MAHO_LOG_ERROR("GPUDriven", "RegisterMesh before Initialize");
		return KGPUDrivenInvalidMeshId;
	}
	if (Desc.Positions.empty() || Desc.Indices.empty() || (Desc.Indices.size() % 3u) != 0u
		|| Desc.Normals.size() != Desc.Positions.size() || Desc.UV0.size() != Desc.Positions.size())
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterMesh rejected a degenerate descriptor ('{}')",
			Desc.DebugName);
		return KGPUDrivenInvalidMeshId;
	}
	if (Ranges.size() >= MaxMeshRanges)
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterMesh rejected '{}': the range table is full ({})",
			Desc.DebugName, MaxMeshRanges);
		return KGPUDrivenInvalidMeshId;
	}

	// Every index is relative to the mesh's own vertex 0; the appender rejects a hostile one instead of
	// letting it read another mesh's vertices.
	for (const std::uint32_t Index : Desc.Indices)
	{
		if (static_cast<std::size_t>(Index) >= Desc.Positions.size())
		{
			MAHO_LOG_WARN("GPUDriven", "RegisterMesh rejected '{}': index {} is out of range",
				Desc.DebugName, Index);
			return KGPUDrivenInvalidMeshId;
		}
	}

	const std::size_t VertexBase = PoolPositions.size();
	const std::size_t FirstIndex = PoolIndices.size();
	if (!EnsurePoolCapacity(VertexBase + Desc.Positions.size(), FirstIndex + Desc.Indices.size()))
	{
		return KGPUDrivenInvalidMeshId;
	}

	PoolPositions.insert(PoolPositions.end(), Desc.Positions.begin(), Desc.Positions.end());
	PoolNormals.insert(PoolNormals.end(), Desc.Normals.begin(), Desc.Normals.end());
	PoolUV0.insert(PoolUV0.end(), Desc.UV0.begin(), Desc.UV0.end());
	PoolIndices.insert(PoolIndices.end(), Desc.Indices.begin(), Desc.Indices.end());

	FGPUDrivenMeshRangeGpu Range{};
	Range.FirstIndex = static_cast<std::uint32_t>(FirstIndex);
	Range.IndexCount = static_cast<std::uint32_t>(Desc.Indices.size());
	Range.VertexBase = static_cast<std::uint32_t>(VertexBase);
	Range.UserData   = static_cast<std::uint32_t>(Ranges.size());
	ComputeBounds(Desc.Positions, Range.BoundsCenter, Range.BoundsRadius);

	if (!UploadPool())
	{
		// Roll the append back so a caller never sees a range whose bytes never reached the GPU.
		PoolPositions.resize(VertexBase);
		PoolNormals.resize(VertexBase);
		PoolUV0.resize(VertexBase);
		PoolIndices.resize(FirstIndex);
		return KGPUDrivenInvalidMeshId;
	}

	Ranges.push_back(Range);
	LastStats.MeshRanges = static_cast<std::uint32_t>(Ranges.size());
	return Range.UserData;
}

void FGPUDrivenModule::ClearMeshes()
{
	Ranges.clear();
	PoolPositions.clear();
	PoolNormals.clear();
	PoolUV0.clear();
	PoolIndices.clear();
	LastStats.MeshRanges = 0;
	// The GPU buffers are intentionally KEPT: a level reload re-fills the same capacity with no
	// allocation, and the stale bytes are unreachable because no range addresses them anymore.
}

std::size_t FGPUDrivenModule::GetMeshRangeCount() const noexcept
{
	return Ranges.size();
}

std::size_t FGPUDrivenModule::GetPoolVertexCount() const noexcept
{
	return PoolPositions.size();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The GPU scene
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FGPUDrivenModule::SetInstances(std::span<const FGPUDrivenInstanceDesc> InInstances)
{
	InstanceTable.clear();
	if (!bResourcesReady || InInstances.empty())
	{
		LastStats.Instances = 0;
		return;
	}

	const std::size_t Count = (std::min)(InInstances.size(), static_cast<std::size_t>(MaxInstances));
	InstanceTable.reserve(Count);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FGPUDrivenInstanceDesc& Source = InInstances[Index];
		FGPUDrivenInstanceGpu Target{};
		Target.Model    = Source.Model;
		Target.Tint     = Source.Tint;
		Target.Bounds   = FVec4{ Source.BoundsCenter.X, Source.BoundsCenter.Y, Source.BoundsCenter.Z,
			  Source.BoundsRadius };
		Target.MeshRange = (Source.MeshId < Ranges.size()) ? Source.MeshId : KGPUDrivenInvalidMeshId;
		Target.UserData  = Source.UserData;
		InstanceTable.push_back(Target);
	}
	LastStats.Instances = static_cast<std::uint32_t>(InstanceTable.size());
}

std::size_t FGPUDrivenModule::GetInstanceCount() const noexcept
{
	return InstanceTable.size();
}

void FGPUDrivenModule::SetView(const FGPUDrivenViewDesc& InView)
{
	View = InView;
}

void FGPUDrivenModule::SetRenderTargets(std::string_view ColorTargetNameIn,
	std::string_view DepthTargetNameIn)
{
	ColorTargetName.assign(ColorTargetNameIn);
	DepthTargetName.assign(DepthTargetNameIn);
}

bool FGPUDrivenModule::HasWork() const noexcept
{
	return !Ranges.empty() && !InstanceTable.empty() && !ColorTargetName.empty()
		&& !DepthTargetName.empty();
}

FGPUDrivenFrameStats FGPUDrivenModule::GetLastFrameStats() const noexcept
{
	return LastStats;
}

bool FGPUDrivenModule::GetGpuVisibleCount(std::uint32_t& OutVisible)
{
	// Stage 2a: the cull pass does not exist yet, so there is no device-side counter to read back.
	// Stage 2b adds the count buffer and turns this into a real verification hook.
	OutVisible = 0;
	return false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Frame hook
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FGPUDrivenModule::SetupPassesForFrame(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	(void)RDG;
	(void)Adv;
	++FrameCounter;
	LastStats.MeshRanges = static_cast<std::uint32_t>(Ranges.size());
	LastStats.Instances  = static_cast<std::uint32_t>(InstanceTable.size());

	if (!bResourcesReady || !HasWork())
	{
		return;
	}

	// Stage 2b records here: `GPUDriven.Upload` -> `GPUDriven.Cull` -> `GPUDriven.Draw`, with the
	// instance SSBO imported per slot and the indirect command / count buffers imported as external.
	LastStats.DrawCalls = 0;
	LastStats.Visible   = 0;
}

} // namespace Maho::GPUDriven

/// The three plugins this DLL cannot come up without. Every one is resolved through `GetService<T>()`,
/// never through a `.lib`, so this list is a START ORDER requirement and not a link dependency.
static constexpr const char* KGPUDrivenDependencies[] = { "Render", "RHI", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::GPUDriven::FGPUDrivenModule, "GPUDriven", KGPUDrivenDependencies)
