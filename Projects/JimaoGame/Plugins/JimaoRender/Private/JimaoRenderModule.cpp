/// @file
/// @brief `FJimaoRenderModule`: lifetime, GPU resources, the mesh / material registries, the per-frame
///        staging build and the `Jimao.SetupPass` + `Jimao.EnvBakePass` bodies.
///
/// This translation unit owns everything that is NOT a draw pass; the six `Scene3D` passes live in
/// `JimaoRenderPasses3D.cpp` and the `PostProcess` / `UI` passes in `JimaoRenderPostPasses.cpp`.

#include "JimaoRenderModule.h"
#include "JimaoRenderShaders.h"

#include <Core/Base/TypeToken.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::JimaoRender
{

namespace
{

/// @brief A right-handed orthographic projection onto Vulkan NDC (`z in [0,1]`, `Y` flipped).
[[nodiscard]] FMat4 MakeOrtho(float Left, float Right, float Bottom, float Top, float NearZ, float FarZ)
{
	FMat4 Result{};
	Result.At(0, 0) = 2.0f / (Right - Left);
	Result.At(1, 1) = -2.0f / (Top - Bottom);
	Result.At(2, 2) = 1.0f / (NearZ - FarZ);
	Result.At(3, 0) = -(Right + Left) / (Right - Left);
	Result.At(3, 1) = (Top + Bottom) / (Top - Bottom);
	Result.At(3, 2) = NearZ / (NearZ - FarZ);
	Result.At(3, 3) = 1.0f;
	return Result;
}

/// @brief Concatenates a list of prelude strings plus the stage body into one GLSL source.
[[nodiscard]] std::string AssembleShader(std::span<const std::string_view> Parts)
{
	std::string Result;
	std::size_t Total = 0;
	for (const std::string_view Part : Parts)
	{
		Total += Part.size() + 1;
	}
	Result.reserve(Total);
	for (const std::string_view Part : Parts)
	{
		Result.append(Part.data(), Part.size());
		Result.push_back('\n');
	}
	return Result;
}

/// @brief How many glyph cells the 5x7 font atlas holds (space + A-Z + 0-9 + 14 symbols).
inline constexpr std::uint32_t KGlyphCount = 51;

/// @brief The quad/sign 5x7 font: each glyph is 7 rows of 5 bits, packed as a 35-character string.
///
/// The atlas this builds is a 128x128 RGBA8 image with a 16x16 cell per glyph (8 columns x 8 rows of
/// cells), glyphs drawn as 5x7 blocks scaled 2x inside the cell with a 1-texel margin. `Text` primitives
/// address one cell each, so the HUD shader needs no font logic at all.
inline constexpr const char* KGlyphBits[KGlyphCount] = {
	"00000000000000000000000000000000000", // space
	"01110100011000111111100011000110001", // A
	"11110100011000111110100011000111110", // B
	"01110100011000010000100001000101110", // C
	"11110100011000110001100011000111110", // D
	"11111100001000011110100001000011111", // E
	"11111100001000011110100001000010000", // F
	"01110100011000010111100011000101111", // G
	"10001100011000111111100011000110001", // H
	"01110001000010000100001000010001110", // I
	"00111000100001000010000101001001100", // J
	"10001100101010011000101001001010001", // K
	"10000100001000010000100001000011111", // L
	"10001110111010110101100011000110001", // M
	"10001110011010110011100011000110001", // N
	"01110100011000110001100011000101110", // O
	"11110100011000111110100001000010000", // P
	"01110100011000110001101011001001101", // Q
	"11110100011000111110101001001010001", // R
	"01111100001000001110000010000111110", // S
	"11111001000010000100001000010000100", // T
	"10001100011000110001100011000101110", // U
	"10001100011000110001100010101000100", // V
	"10001100011000110101101011101110001", // W
	"10001100010101000100010101000110001", // X
	"10001100010101000100001000010000100", // Y
	"11111000010001000100010001000011111", // Z
	"01110100011000110001100011000101110", // 0
	"00100011000010000100001000010001110", // 1
	"01110100010000100010001000100011111", // 2
	"11111000100010000010000110010101110", // 3
	"00010001100101010010111110001000010", // 4
	"11111100001111000001000011000101110", // 5
	"00110010001000011110100011000101110", // 6
	"11111000010001000100010000100001000", // 7
	"01110100011000101110100011000101110", // 8
	"01110100011000101111000010001001100", // 9
	"00000000000110001100000000011000110", // .
	"00000011000000000000000001100011000", // :
	"00000000000000011111000000000000000", // -
	"00001000100010001000100001000010000", // /
	"11001110100001000100010000101110011", // %
	"00000001000010011111001000010000000", // +
	"00000101010111011111111010101010000", // *
	"00100001000010001110000100001000010", // !
	"01110100010000100100001000000000100", // ?
	"00110010000100001000010000100000110", // (
	"01100001000010000100001000010000110", // )
	"00100001000010000100001000100000100", // <
	"00100000100001000010000100001000100", // >
	"00000000000000000000001100011000000", // ,
};

/// @brief Maps an ASCII code to a glyph index (`' '` for anything unsupported).
[[nodiscard]] std::uint32_t GlyphIndexFor(char Code) noexcept
{
	if (Code >= 'a' && Code <= 'z')
	{
		Code = static_cast<char>(Code - 'a' + 'A');
	}
	if (Code >= 'A' && Code <= 'Z')
	{
		return 1u + static_cast<std::uint32_t>(Code - 'A');
	}
	if (Code >= '0' && Code <= '9')
	{
		return 27u + static_cast<std::uint32_t>(Code - '0');
	}
	switch (Code)
	{
	case '.': return 37u;
	case ':': return 38u;
	case '-': return 39u;
	case '/': return 40u;
	case '%': return 41u;
	case '+': return 42u;
	case '*': return 43u;
	case '!': return 44u;
	case '?': return 45u;
	case '(': return 46u;
	case ')': return 47u;
	case '<': return 48u;
	case '>': return 49u;
	case ',': return 50u;
	default:  return 0u;
	}
}

/// @brief Fills the 128x128 RGBA8 font atlas the HUD samples.
[[nodiscard]] std::vector<std::byte> BuildFontAtlas()
{
	constexpr std::uint32_t KDims = 128;
	constexpr std::uint32_t KCell = 16;
	constexpr std::uint32_t KCols = 8;
	std::vector<std::byte> Pixels(static_cast<std::size_t>(KDims) * KDims * 4u, std::byte{ 0 });
	for (std::uint32_t Glyph = 0; Glyph < KGlyphCount; ++Glyph)
	{
		const std::uint32_t CellX = (Glyph % KCols) * KCell;
		const std::uint32_t CellY = (Glyph / KCols) * KCell;
		const char* Bits = KGlyphBits[Glyph];
		for (std::uint32_t Row = 0; Row < 7u; ++Row)
		{
			for (std::uint32_t Col = 0; Col < 5u; ++Col)
			{
				const char Bit = Bits[Row * 5u + Col];
				if (Bit != '1')
				{
					continue;
				}
				// Scale the 5x7 glyph by 2 and centre it in the 16x16 cell.
				for (std::uint32_t sy = 0; sy < 2u; ++sy)
				{
					for (std::uint32_t sx = 0; sx < 2u; ++sx)
					{
						const std::uint32_t x = CellX + 2u + Col * 2u + sx;
						const std::uint32_t y = CellY + Row * 2u + sy;
						const std::size_t   Index = (static_cast<std::size_t>(y) * KDims + x) * 4u;
						Pixels[Index + 0] = std::byte{ 0xFF };
						Pixels[Index + 1] = std::byte{ 0xFF };
						Pixels[Index + 2] = std::byte{ 0xFF };
						Pixels[Index + 3] = std::byte{ 0xFF };
					}
				}
			}
		}

		// GUARD COLUMN / ROW: copy the last ink column and row one texel outward, into the cells' own
		// empty margin. The HUD samples an 11x15 box (10x14 ink + one guard texel), so a point-sampled
		// quad that loses its final rasterised row/column lands on this copy instead of on empty
		// padding -- which is exactly what used to erase the bottom bar of an `E` (reading as `F`) and
		// the leg of an `R` (reading as `P`).
		for (std::uint32_t Row = 0; Row < 14u; ++Row)
		{
			const std::size_t From = (static_cast<std::size_t>(CellY + Row) * KDims + (CellX + 11u)) * 4u;
			const std::size_t To   = (static_cast<std::size_t>(CellY + Row) * KDims + (CellX + 12u)) * 4u;
			for (std::size_t Byte = 0; Byte < 4u; ++Byte)
			{
				Pixels[To + Byte] = Pixels[From + Byte];
			}
		}
		for (std::uint32_t Column = 0; Column < 11u; ++Column)
		{
			const std::size_t From = (static_cast<std::size_t>(CellY + 13u) * KDims + (CellX + 2u + Column)) * 4u;
			const std::size_t To   = (static_cast<std::size_t>(CellY + 14u) * KDims + (CellX + 2u + Column)) * 4u;
			for (std::size_t Byte = 0; Byte < 4u; ++Byte)
			{
				Pixels[To + Byte] = Pixels[From + Byte];
			}
		}
	}
	return Pixels;
}

/// @brief The 1x1 RGBA8 texel of a neutral ground fallback (`R` height, `G` wetness, ...).
struct FGroundDefaults
{
	static constexpr std::uint8_t Mask[4]     = { 168, 128, 0, 128 }; // 0.66 height ~ dry, 0.5 wet
	static constexpr std::uint8_t Marks[4]    = { 0, 0, 0, 0 };
	static constexpr std::uint8_t Detail[4]   = { 128, 128, 128, 128 };
	static constexpr std::uint8_t DetailN[4]  = { 128, 128, 255, 128 };
};

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Stage adapter
// ══════════════════════════════════════════════════════════════════════════════════════════════

FJimaoStageFeature::FJimaoStageFeature(FJimaoRenderModule& InOwner, ERenderFeatureStage InStage,
	std::string_view InName)
	: Owner(InOwner)
	, Stage(InStage)
	, Name(InName)
{
}

bool FJimaoStageFeature::InitializeResources(IRenderService& Render, IRHI& RHI)
{
	return Owner.EnsureGpuResources(Render, RHI);
}

void FJimaoStageFeature::ReleaseResources(IRHI& RHI)
{
	Owner.ReleaseGpuResources(RHI);
}

void FJimaoStageFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	Owner.SetupPassesForStage(RDG, Adv, Stage);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════

FJimaoRenderModule::FJimaoRenderModule() = default;

FJimaoRenderModule::~FJimaoRenderModule() = default;

bool FJimaoRenderModule::Startup(FModuleContext& Context)
{
	IRenderService* const RenderService = GetRenderService();
	if (RenderService == nullptr)
	{
		MAHO_LOG_ERROR("JimaoRender", "the IRenderService is absent (Render must be installed first)");
		return false;
	}

	IRHI* const Rhi = GetRHI();
	if (Rhi == nullptr)
	{
		MAHO_LOG_ERROR("JimaoRender", "the IRHI is absent (RHI must be installed first)");
		return false;
	}

	Render = RenderService;
	RHI    = Rhi;
	Geom   = GetPCGGeomService();
	Material = GetPCGMaterialService();
	Tex2D  = GetPCGTex2DService();

	// Four adapters, one per render stage: `GetStage()` is a single value, and 《几猫》 needs all four
	// so the renderer's own per-stage walk (never the module install order) orders the frame.
	StageFeatures[0] = std::make_unique<FJimaoStageFeature>(*this, ERenderFeatureStage::Setup,
		"JimaoRender.Setup");
	StageFeatures[1] = std::make_unique<FJimaoStageFeature>(*this, ERenderFeatureStage::Scene3D,
		"JimaoRender.Scene3D");
	StageFeatures[2] = std::make_unique<FJimaoStageFeature>(*this, ERenderFeatureStage::PostProcess,
		"JimaoRender.PostProcess");
	StageFeatures[3] = std::make_unique<FJimaoStageFeature>(*this, ERenderFeatureStage::UI,
		"JimaoRender.UI");

	for (const std::unique_ptr<FJimaoStageFeature>& Feature : StageFeatures)
	{
		if (!RenderService->RegisterFeature(Feature.get()))
		{
			MAHO_LOG_ERROR("JimaoRender", "RegisterFeature('{}') was rejected", Feature->GetName());
			return false;
		}
	}
	bFeaturesRegistered = true;

	// The plugin's OWN vertex factory: 《几猫》 must not depend on `RenderKit.dll`.
	if (!RenderService->RegisterVertexFactory(&VertexFactory))
	{
		MAHO_LOG_ERROR("JimaoRender", "RegisterVertexFactory was rejected");
		return false;
	}

	// The public service every game layer (`JimaoWorld` in S3.2, `Jimao3A.exe` in S3.3) resolves
	// ANONYMOUSLY through `Maho::GetService<IJimaoRenderService>()`: no header, no `.lib`, no symbol.
	if (!Context.Services.Register<IJimaoRenderService>(static_cast<IJimaoRenderService*>(this)))
	{
		MAHO_LOG_ERROR("JimaoRender", "the IJimaoRenderService slot was already taken");
		return false;
	}

	MAHO_LOG_INFO("JimaoRender", "installed: 4 stage features + the Jimao vertex factory (features={})",
		RenderService->GetFeatureCount());
	return true;
}

void FJimaoRenderModule::Shutdown(FModuleContext& Context)
{
	(void)Context.Services.Unregister<IJimaoRenderService>(static_cast<IJimaoRenderService*>(this));

	if (IRenderService* const RenderService = GetRenderService())
	{
		(void)RenderService->UnregisterVertexFactory(&VertexFactory);
		if (bFeaturesRegistered)
		{
			for (const std::unique_ptr<FJimaoStageFeature>& Feature : StageFeatures)
			{
				if (Feature != nullptr)
				{
					(void)RenderService->UnregisterFeature(Feature.get());
				}
			}
			bFeaturesRegistered = false;
		}
	}
	else if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}

	MAHO_LOG_INFO("JimaoRender", "shut down");
}

bool FJimaoRenderModule::IsInitialized() const noexcept
{
	return bResourcesReady;
}

bool FJimaoRenderModule::Initialize(std::uint32_t InShadowMapSize, std::uint32_t InMaterialBakeRes)
{
	ShadowMapSize   = (std::max)(std::uint32_t{ 512 }, (std::min)(InShadowMapSize, std::uint32_t{ 4096 }));
	MaterialBakeRes = (std::max)(std::uint32_t{ 128 }, (std::min)(InMaterialBakeRes, std::uint32_t{ 2048 }));

	if (RHI == nullptr || Render == nullptr)
	{
		MAHO_LOG_ERROR("JimaoRender", "Initialize before the module was installed");
		return false;
	}
	if (!Render->IsInitialized())
	{
		MAHO_LOG_ERROR("JimaoRender", "Initialize before IRenderService::Initialize");
		return false;
	}
	if (Material == nullptr || !Material->IsInitialized())
	{
		MAHO_LOG_ERROR("JimaoRender", "Initialize before IPCGMaterialService::Initialize");
		return false;
	}
	return EnsureGpuResources(*Render, *RHI);
}

void FJimaoRenderModule::Shutdown()
{
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// GPU resources
// ══════════════════════════════════════════════════════════════════════════════════════════════

bool FJimaoRenderModule::EnsureGpuResources(IRenderService& InRender, IRHI& InRHI)
{
	if (bResourcesReady)
	{
		return true;
	}

	Render = &InRender;
	RHI    = &InRHI;
	if (Geom == nullptr)
	{
		Geom = GetPCGGeomService();
	}
	if (Material == nullptr)
	{
		Material = GetPCGMaterialService();
	}
	if (Tex2D == nullptr)
	{
		Tex2D = GetPCGTex2DService();
	}

	const std::size_t FramesInFlight = Render->GetFramesInFlight();
	SlotCount = (std::max)(std::size_t{ 1 }, (std::min)(FramesInFlight, KMaxSlots));

	if (!CreatePerSlotBuffers(SlotCount))
	{
		return false;
	}
	if (!CreateFallbackTextures())
	{
		return false;
	}
	if (!CreateQuadMesh())
	{
		MAHO_LOG_INFO("JimaoRender", "quad mesh deferred until the first frame");
		return false;
	}
	if (!CreatePipelines())
	{
		return false;
	}
	if (!CreateComputePipelines())
	{
		return false;
	}

	// Material 0 is the neutral fallback: a draw that names an unknown material still renders.
	if (Materials.empty())
	{
		FMaterialEntry Fallback{};
		Fallback.Albedo     = WhiteTexture;
		Fallback.Orm        = WhiteTexture;
		Fallback.Normal     = WhiteTexture;
		Fallback.Gpu.BaseColor = FVec4{ 0.52f, 0.52f, 0.55f, 1.0f };
		Fallback.Gpu.Emissive  = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
		Fallback.Gpu.Params0   = FVec4{ 0.6f, 0.0f, 1.0f, 1.0f };
		Fallback.Gpu.Params1   = FVec4{ 1.0f, 0.38f, 0.5f, FMaterialFlags::Untextured };
		Materials.push_back(Fallback);
	}

	bResourcesReady = true;
	MAHO_LOG_INFO("JimaoRender",
		"resources ready: {} pipelines, {} ring slots, shadow {}px, materials={}", Pipelines.size(),
		SlotCount, ShadowMapSize, Materials.size());
	return true;
}

void FJimaoRenderModule::ReleaseGpuResources(IRHI& InRHI)
{
	for (FRHIBufferHandle& Buffer : SceneUniformBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : SkinBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : MaterialBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : ParticleBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : HudBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}

	const std::array<FRHITextureHandle*, 5> OwnedTextures{ &WhiteTexture, &NoiseTexture, &FontAtlas,
		&EnvTexture, &GroundMask };
	for (FRHITextureHandle* Texture : OwnedTextures)
	{
		if (Texture->IsValid())
		{
			InRHI.DestroyTexture(*Texture);
		}
		*Texture = {};
	}
	const std::array<FRHITextureHandle*, 3> GroundTextures{ &GroundMarks, &GroundDetail, &GroundDetailN };
	for (FRHITextureHandle* Texture : GroundTextures)
	{
		if (Texture->IsValid())
		{
			InRHI.DestroyTexture(*Texture);
		}
		*Texture = {};
	}
	for (FRHITextureHandle& Texture : SignTextures)
	{
		if (Texture.IsValid())
		{
			InRHI.DestroyTexture(Texture);
		}
	}
	SignTextures.clear();

	// The pipelines belong to the renderer's PSO cache; the COMPUTE pipeline is plugin-owned.
	if (EnvBakePipeline.IsValid())
	{
		InRHI.DestroyComputePipeline(EnvBakePipeline);
	}
	EnvBakePipeline = {};

	for (FRHIPipelineHandle& Pipeline : Pipelines)
	{
		Pipeline = {};
	}
	for (std::vector<std::uint32_t>& Words : Spirv)
	{
		Words.clear();
	}

	// Meshes owned by the plugin are released explicitly so the pool does not leak across a hot reload.
	if (QuadMeshId != KInvalidMeshId && Render != nullptr)
	{
		(void)Render->DestroyMeshGeometry(QuadMeshId);
	}
	QuadMeshId = KInvalidMeshId;
	for (const FMeshEntry& Entry : Meshes)
	{
		if (Render != nullptr && Entry.MeshId != KInvalidMeshId)
		{
			(void)Render->DestroyMeshGeometry(Entry.MeshId);
		}
	}
	Meshes.clear();
	Materials.clear();
	PendingBakePresets.clear();

	SlotCount          = 0;
	bResourcesReady    = false;
	bEnvBakeDone       = false;
	bInFrameLoop       = false;
	LastFramePassCount = 0;
}

bool FJimaoRenderModule::CreatePerSlotBuffers(std::size_t InSlotCount)
{
	struct FBufferSpec
	{
		std::uint64_t     Size;
		ERHIBufferUsage   Usage;
		std::string_view  Name;
		std::array<FRHIBufferHandle, KMaxSlots>* Target;
	};

	const std::array<FBufferSpec, 5> Specs{ {
		{ KSceneUniformBytes, ERHIBufferUsage::Uniform,
			"JimaoRender.SceneUniform", &SceneUniformBuffers },
		{ static_cast<std::uint64_t>(KMaxSkinMatrixSlots) * KMaterialBytes, ERHIBufferUsage::Storage,
			"JimaoRender.SkinMatrices", &SkinBuffers },
		{ static_cast<std::uint64_t>(KMaxMaterialSlots) * KMaterialBytes, ERHIBufferUsage::Storage,
			"JimaoRender.Materials", &MaterialBuffers },
		{ static_cast<std::uint64_t>(KMaxParticleSlots) * KParticleBytes, ERHIBufferUsage::Storage,
			"JimaoRender.Particles", &ParticleBuffers },
		{ static_cast<std::uint64_t>(KMaxHudSlots) * KHudInstanceBytes, ERHIBufferUsage::Storage,
			"JimaoRender.HudInstances", &HudBuffers },
	} };

	for (const FBufferSpec& Spec : Specs)
	{
		for (std::size_t Slot = 0; Slot < InSlotCount; ++Slot)
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = Spec.Size;
			Desc.Usage     = Spec.Usage;
			// Persistently mapped: the setup pass body writes it with no staging copy and no lock, and
			// the ring slot's fence was already waited by the admission task this frame depends on.
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = Spec.Name;
			(*Spec.Target)[Slot] = RHI->CreateBuffer(Desc);
			if (!(*Spec.Target)[Slot].IsValid())
			{
				MAHO_LOG_ERROR("JimaoRender", "buffer '{}' creation failed (slot={})", Spec.Name, Slot);
				return false;
			}
		}
	}
	return true;
}

bool FJimaoRenderModule::UploadRgba8(const FPCGImage2D& Image, ERHISamplerType Sampler, bool bGenerateMips,
	FRHITextureHandle& OutTexture)
{
	(void)Sampler;
	if (!Image.IsValid())
	{
		return false;
	}

	std::uint32_t MipLevels = 1;
	if (bGenerateMips)
	{
		std::uint32_t Edge = (std::max)(Image.Width, Image.Height);
		while (Edge > 1)
		{
			Edge >>= 1;
			++MipLevels;
		}
	}

	FRHITextureDesc Desc{};
	Desc.Width     = Image.Width;
	Desc.Height    = Image.Height;
	Desc.MipLevels = MipLevels;
	Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst
		| (bGenerateMips ? ERHITextureUsage::TransferSrc : ERHITextureUsage::None);
	Desc.DebugName = "JimaoRender.Uploaded";

	const FRHITextureHandle Texture = RHI->CreateTexture(Desc);
	if (!Texture.IsValid())
	{
		MAHO_LOG_ERROR("JimaoRender", "texture creation failed ({}x{})", Image.Width, Image.Height);
		return false;
	}
	if (!RHI->UploadTexture(Texture, std::span<const std::byte>(Image.Rgba8.data(), Image.Rgba8.size())))
	{
		MAHO_LOG_ERROR("JimaoRender", "texture upload failed ({}x{})", Image.Width, Image.Height);
		RHI->DestroyTexture(Texture);
		return false;
	}
	if (bGenerateMips && MipLevels > 1)
	{
		(void)RHI->GenerateTextureMipmaps(Texture);
	}
	OutTexture = Texture;
	return true;
}

bool FJimaoRenderModule::CreateFallbackTextures()
{
	// 1x1 white: every slot a pipeline declares is bound with SOMETHING, so a missing texture can never
	// leave an unbound descriptor behind a draw.
	{
		FRHITextureDesc Desc{};
		Desc.Width     = 1;
		Desc.Height    = 1;
		Desc.MipLevels = 1;
		Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
		Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		Desc.DebugName = "JimaoRender.White";
		WhiteTexture   = RHI->CreateTexture(Desc);
		const std::byte Texel[4] = { std::byte{ 0xFF }, std::byte{ 0xFF }, std::byte{ 0xFF },
			std::byte{ 0xFF } };
		if (!WhiteTexture.IsValid() || !RHI->UploadTexture(WhiteTexture, std::span<const std::byte>(Texel, 4)))
		{
			MAHO_LOG_ERROR("JimaoRender", "1x1 white fallback creation failed");
			return false;
		}
	}

	// The 256x256 white-noise tile the sky's `n2` value noise samples (PCGTex2D generates it).
	{
		FPCGImage2D NoiseImage;
		if (Tex2D != nullptr)
		{
			NoiseImage = Tex2D->GenerateWhiteNoise256();
		}
		if (!NoiseImage.IsValid())
		{
			NoiseImage = FPCGImage2D{};
			NoiseImage.Width  = 4;
			NoiseImage.Height = 4;
			NoiseImage.Rgba8.assign(4u * 4u * 4u, std::byte{ 0x80 });
		}
		// No mip chain on purpose: `n2` samples exact cell corners, and a mip would blur the lattice.
		if (!UploadRgba8(NoiseImage, ERHISamplerType::LinearRepeat, false, NoiseTexture))
		{
			return false;
		}
	}

	// The 5x7 vector-font atlas (generated here, so the HUD needs no external font).
	{
		std::vector<std::byte> Atlas = BuildFontAtlas();
		FPCGImage2D Image{};
		Image.Width  = 128;
		Image.Height = 128;
		Image.Rgba8  = std::move(Atlas);
		if (!UploadRgba8(Image, ERHISamplerType::LinearClamp, false, FontAtlas))
		{
			return false;
		}
	}

	// The equirectangular sky IBL probe: written by `Jimao.EnvBakePass`, sampled by every PBR pass.
	{
		FRHITextureDesc Desc{};
		Desc.Width     = 256;
		Desc.Height    = 128;
		Desc.MipLevels = 1;
		Desc.Format    = ERHIFormat::R16G16B16A16_SFloat;
		Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::Storage
			| ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst;
		Desc.DebugName = "JimaoRender.SkyEnv";
		EnvTexture     = RHI->CreateTexture(Desc);
		if (!EnvTexture.IsValid())
		{
			MAHO_LOG_ERROR("JimaoRender", "sky IBL probe creation failed");
			return false;
		}
	}

	// Neutral 1x1 ground fallbacks (replaced by `ConfigureGroundTextures`).
	{
		const auto MakeOneByOne = [this](const std::uint8_t* Rgba, FRHITextureHandle& Out) -> bool
		{
			FRHITextureDesc Desc{};
			Desc.Width     = 1;
			Desc.Height    = 1;
			Desc.MipLevels = 1;
			Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
			Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
			Desc.DebugName = "JimaoRender.GroundDefault";
			Out            = RHI->CreateTexture(Desc);
			const std::byte Texel[4] = { static_cast<std::byte>(Rgba[0]), static_cast<std::byte>(Rgba[1]),
				static_cast<std::byte>(Rgba[2]), static_cast<std::byte>(Rgba[3]) };
			return Out.IsValid()
				&& RHI->UploadTexture(Out, std::span<const std::byte>(Texel, 4));
		};
		if (!MakeOneByOne(FGroundDefaults::Mask, GroundMask)
			|| !MakeOneByOne(FGroundDefaults::Marks, GroundMarks)
			|| !MakeOneByOne(FGroundDefaults::Detail, GroundDetail)
			|| !MakeOneByOne(FGroundDefaults::DetailN, GroundDetailN))
		{
			MAHO_LOG_ERROR("JimaoRender", "ground fallback textures failed");
			return false;
		}
	}
	return true;
}

bool FJimaoRenderModule::CreateQuadMesh()
{
	if (QuadMeshId != KInvalidMeshId)
	{
		return true;
	}

	// A unit quad in the XY plane facing +Z: the holosight lens and the muzzle-flash card both use it,
	// and it doubles as the canonical SEVEN-attribute geometry every pipeline layout is derived from.
	FPCGMeshData Quad;
	Quad.Positions = { FVec3{ -0.5f, -0.5f, 0.0f }, FVec3{ 0.5f, -0.5f, 0.0f },
		FVec3{ 0.5f, 0.5f, 0.0f }, FVec3{ -0.5f, 0.5f, 0.0f } };
	Quad.Normals   = { FVec3{ 0.0f, 0.0f, 1.0f }, FVec3{ 0.0f, 0.0f, 1.0f }, FVec3{ 0.0f, 0.0f, 1.0f },
		FVec3{ 0.0f, 0.0f, 1.0f } };
	Quad.UV0       = { FVec2{ 0.0f, 0.0f }, FVec2{ 1.0f, 0.0f }, FVec2{ 1.0f, 1.0f },
		FVec2{ 0.0f, 1.0f } };
	Quad.Tangents  = { FVec4{ 1.0f, 0.0f, 0.0f, 1.0f }, FVec4{ 1.0f, 0.0f, 0.0f, 1.0f },
		FVec4{ 1.0f, 0.0f, 0.0f, 1.0f }, FVec4{ 1.0f, 0.0f, 0.0f, 1.0f } };
	Quad.Colors    = { FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f },
		FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f } };
	Quad.Indices   = { 0u, 1u, 2u, 0u, 2u, 3u };

	QuadMeshId = UploadPCGMesh(Quad, "JimaoRender.Quad");
	if (QuadMeshId == KInvalidMeshId)
	{
		MAHO_LOG_ERROR("JimaoRender", "quad mesh upload failed");
		return false;
	}

	// The harbour apron and the sea plane are the plugin's OWN carrier geometry: the game layer only
	// says "it is raining and the ground is at y = 0", never "here is a 220 m grid".
	const auto BuildGrid = [](float HalfExtent, std::uint32_t Segments, float Height,
		bool bFaceUp) -> FPCGMeshData
	{
		FPCGMeshData Grid;
		const std::uint32_t Side = Segments + 1u;
		const float         Step = (2.0f * HalfExtent) / static_cast<float>(Segments);
		Grid.Positions.reserve(static_cast<std::size_t>(Side) * Side);
		Grid.Normals.reserve(static_cast<std::size_t>(Side) * Side);
		Grid.UV0.reserve(static_cast<std::size_t>(Side) * Side);
		Grid.Tangents.reserve(static_cast<std::size_t>(Side) * Side);
		Grid.Colors.reserve(static_cast<std::size_t>(Side) * Side);
		for (std::uint32_t Row = 0; Row < Side; ++Row)
		{
			for (std::uint32_t Column = 0; Column < Side; ++Column)
			{
				const float X = -HalfExtent + Step * static_cast<float>(Column);
				const float Z = -HalfExtent + Step * static_cast<float>(Row);
				Grid.Positions.push_back(FVec3{ X, Height, Z });
				Grid.Normals.push_back(FVec3{ 0.0f, bFaceUp ? 1.0f : -1.0f, 0.0f });
				Grid.UV0.push_back(FVec2{ static_cast<float>(Column) / static_cast<float>(Segments),
					static_cast<float>(Row) / static_cast<float>(Segments) });
				Grid.Tangents.push_back(FVec4{ 1.0f, 0.0f, 0.0f, 1.0f });
				Grid.Colors.push_back(FVec4{ 1.0f, 1.0f, 1.0f, 1.0f });
			}
		}
		Grid.Indices.reserve(static_cast<std::size_t>(Segments) * Segments * 6u);
		for (std::uint32_t Row = 0; Row < Segments; ++Row)
		{
			for (std::uint32_t Column = 0; Column < Segments; ++Column)
			{
				const std::uint32_t V00 = Row * Side + Column;
				const std::uint32_t V10 = V00 + 1u;
				const std::uint32_t V01 = V00 + Side;
				const std::uint32_t V11 = V01 + 1u;
				// The grid lies in the XZ plane with `+Y` up, and `V10` steps `+X` while `V01` steps
				// `+Z`. Cross(stepX, stepZ) = `(0, -1, 0)`, so the (v00, v10, v11) order faces DOWN --
				// it is the underside. The UP face (the one a walker stands on, and the one the authored
				// normal points along) is `(v00, v01, v11)` / `(v00, v11, v10)`: their cross product is
				// `(0, +1, 0)`. That is the same outward-CCW convention PCGGeom and the built-in meshes
				// use, so the pipeline's `FrontFace = Clockwise` (which compensates the Y-flipped NDC)
				// keeps the apron visible from above with plain back-face culling.
				Grid.Indices.push_back(V00);
				Grid.Indices.push_back(V01);
				Grid.Indices.push_back(V11);
				Grid.Indices.push_back(V00);
				Grid.Indices.push_back(V11);
				Grid.Indices.push_back(V10);
			}
		}
		return Grid;
	};

	GroundMeshId = UploadPCGMesh(BuildGrid(110.0f, 32u, 0.0f, true), "JimaoRender.Ground");
	SeaMeshId    = UploadPCGMesh(BuildGrid(400.0f, 64u, -1.2f, true), "JimaoRender.Sea");
	if (GroundMeshId == KInvalidMeshId || SeaMeshId == KInvalidMeshId)
	{
		MAHO_LOG_ERROR("JimaoRender", "ground / sea carrier mesh upload failed");
		return false;
	}
	return true;
}

bool FJimaoRenderModule::CreatePipelines()
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}

	const FMeshGeometry Canonical = Render->GetMeshGeometry(QuadMeshId);
	if (!Canonical.IsValid())
	{
		return false;
	}

	// The pipeline vertex input is DERIVED from the factory + a real geometry, never written by hand: a
	// mesh uploaded through `UploadPCGMesh` always carries all seven streams, so one layout serves the
	// static draws, the skinned draws, the ground, the sea and the view model alike.
	FVertexInputLayout SceneLayout;
	if (!VertexFactory.BuildInputLayout(Canonical, EVertexFactoryPassType::Default, SceneLayout))
	{
		MAHO_LOG_ERROR("JimaoRender", "the Jimao vertex factory produced no Default layout");
		return false;
	}

	// ── shader compilation ───────────────────────────────────────────────────────────────
	const auto Compile = [this](const std::vector<std::string_view>& Parts, EShaderStageType Stage,
		EPipelineType Slot) -> bool
	{
		const std::string Source = AssembleShader(std::span<const std::string_view>(Parts));
		if (!Render->CompileGlslStageToSpirv(Source, Stage, Spirv[static_cast<std::size_t>(Slot)]))
		{
			MAHO_LOG_ERROR("JimaoRender", "shader compilation failed for pipeline {}",
				static_cast<int>(Slot));
			return false;
		}
		return true;
	};

	const auto Assembled = [](std::initializer_list<std::string_view> Parts)
	{
		std::vector<std::string_view> Out;
		Out.push_back(KGlslVersion);
		for (const std::string_view Part : Parts)
		{
			Out.push_back(Part);
		}
		return Out;
	};

	// The scene vertex stage is shared by six pipelines, so it is compiled once into `Spirv[Shadow]`
	// and every other scene pipeline reuses those words.
	{
		const std::vector<std::string_view> Parts = Assembled(
			{ KSceneBlockGlsl, KSkinBlockGlsl, KScenePushGlsl, KSceneVertex });
		if (!Compile(Parts, EShaderStageType::Vertex, EPipelineType::Shadow))
		{
			return false;
		}
	}
	const std::vector<std::uint32_t>& SceneVertexSpirv = Spirv[static_cast<std::size_t>(EPipelineType::Shadow)];

	// The depth-only sun pass gets its own vertex stage: same skinning, LIGHT projection.
	{
		const std::vector<std::string_view> Parts = Assembled(
			{ KSceneBlockGlsl, KSkinBlockGlsl, KScenePushGlsl, KShadowVertex });
		if (!Compile(Parts, EShaderStageType::Vertex, EPipelineType::ShadowVertex))
		{
			return false;
		}
	}
	const std::vector<std::uint32_t>& ShadowVertexSpirv =
		Spirv[static_cast<std::size_t>(EPipelineType::ShadowVertex)];

	const std::vector<std::uint32_t> EnvlessFragment = [&]()
	{
		// The scene fragment needs the material table, the sky palette is unused here.
		const std::vector<std::string_view> Parts = Assembled({ KSceneBlockGlsl, KMaterialBlockGlsl,
			KCommonGlsl, KEquirectGlsl, KPcssGlsl, KPbrGlsl, KWetGlsl, KScenePushGlsl, KSceneFragment });
		(void)Compile(Parts, EShaderStageType::Fragment, EPipelineType::Opaque);
		return Spirv[static_cast<std::size_t>(EPipelineType::Opaque)];
	}();
	if (EnvlessFragment.empty())
	{
		return false;
	}

	const auto CompileFragment = [&](std::initializer_list<std::string_view> Extra, EPipelineType Slot) -> bool
	{
		const std::vector<std::string_view> Parts = Assembled(Extra);
		return Compile(Parts, EShaderStageType::Fragment, Slot);
	};

	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KEquirectGlsl, KPcssGlsl, KPbrGlsl, KWetGlsl,
			KMaterialBlockGlsl, KScenePushGlsl, KGroundFragment }, EPipelineType::Ground))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KEquirectGlsl, KSkyGlsl, KPbrGlsl,
			KScenePushGlsl, KSeaFragment }, EPipelineType::Sea))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KSkyGlsl, KSkyFragment }, EPipelineType::Sky))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KVfxFragment }, EPipelineType::VfxAlpha))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KScenePushGlsl, KHolosightFragment },
			EPipelineType::Holosight))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KScenePushGlsl, KMuzzleFlashFragment },
			EPipelineType::MuzzleFlash))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KEquirectGlsl, KPcssGlsl, KVolumeGlsl,
			KSsaoVolumeFragment }, EPipelineType::SsaoVolume))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KPostPushGlsl, KBloomDownFragment },
			EPipelineType::BloomDown))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KPostPushGlsl, KBloomUpFragment },
			EPipelineType::BloomUp))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KPostPushGlsl, KToneMapGlsl,
			KToneMapFragment }, EPipelineType::ToneMap))
	{
		return false;
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KPostPushGlsl, KFxaaFragment },
			EPipelineType::Fxaa))
	{
		return false;
	}

	// The VFX fragment is one source for all three blend states; the fullscreen vertex stage is shared
	// by the sky / SSAO / bloom / tonemap / FXAA pipelines.
	std::vector<std::uint32_t> VfxVertexSpirv;
	{
		const std::vector<std::string_view> Parts = Assembled({ KSceneBlockGlsl, KCommonGlsl,
			KParticleBlockGlsl, KBatchPushGlsl, KVfxVertex });
		if (!Render->CompileGlslStageToSpirv(AssembleShader(std::span<const std::string_view>(Parts)),
				EShaderStageType::Vertex, VfxVertexSpirv))
		{
			return false;
		}
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KScenePushGlsl, KVfxFragment },
			EPipelineType::VfxAlpha))
	{
		return false;
	}
	Spirv[static_cast<std::size_t>(EPipelineType::VfxAdditive)] =
		Spirv[static_cast<std::size_t>(EPipelineType::VfxAlpha)];
	Spirv[static_cast<std::size_t>(EPipelineType::VfxDecal)] =
		Spirv[static_cast<std::size_t>(EPipelineType::VfxAlpha)];

	std::vector<std::uint32_t> SceneVertexWords = SceneVertexSpirv;
	std::vector<std::uint32_t> FullscreenVertexSpirv;
	{
		const std::vector<std::string_view> Parts = Assembled({ KFullscreenVertex });
		if (!Render->CompileGlslStageToSpirv(AssembleShader(std::span<const std::string_view>(Parts)),
				EShaderStageType::Vertex, FullscreenVertexSpirv))
		{
			return false;
		}
	}

	std::vector<std::uint32_t> HudVertexSpirv;
	{
		const std::vector<std::string_view> Parts = Assembled(
			{ KSceneBlockGlsl, KHudBlockGlsl, KHudVertex });
		if (!Render->CompileGlslStageToSpirv(AssembleShader(std::span<const std::string_view>(Parts)),
				EShaderStageType::Vertex, HudVertexSpirv))
		{
			return false;
		}
	}
	if (!CompileFragment({ KSceneBlockGlsl, KCommonGlsl, KHudFragment }, EPipelineType::Hud))
	{
		return false;
	}

	// ── pipeline objects ─────────────────────────────────────────────────────────────────
	const auto MakeScenePipeline = [&](EPipelineType Slot, const std::vector<std::uint32_t>& Fragment,
		ERHIFormat Color, ERHIFormat Depth, std::uint32_t SampledCount, ERHIBlendModeType Blend,
		bool bDepthWrite, ERHICompareOp Compare, ERHICullMode Cull, bool bDepthBias,
		std::string_view Name) -> bool
	{
		FRHIGraphicsPipelineDesc Desc{};
		Desc.VertexSpirv                = std::span<const std::uint32_t>(SceneVertexWords);
		Desc.FragmentSpirv              = std::span<const std::uint32_t>(Fragment);
		Desc.VertexBindings             = SceneLayout.Bindings;
		Desc.VertexAttributes           = SceneLayout.Attributes;
		Desc.ColorFormat                = Color;
		Desc.DepthFormat                = Depth;
		Desc.PushConstantBytes          = KScenePushConstantBytes;
		Desc.UniformBindingCount        = 1;
		Desc.SampledTextureBindingCount = SampledCount;
		Desc.StorageBufferBindingCount  = KSceneStorageBufferCount;
		Desc.BlendMode                  = Blend;
		Desc.bDepthTest                 = Depth != ERHIFormat::Unknown;
		Desc.bDepthWrite                = bDepthWrite;
		Desc.DepthCompareOp             = Compare;
		Desc.CullMode                   = Cull;
		Desc.FrontFace                  = ERHIFrontFace::CounterClockwise;
		Desc.bDepthBias                 = bDepthBias;
		Desc.DepthBiasConstant          = bDepthBias ? -0.0009f : 0.0f;
		Desc.DepthBiasSlope             = bDepthBias ? -1.2f : 0.0f;
		Desc.DebugName                  = Name;
		Pipelines[static_cast<std::size_t>(Slot)] = Render->GetOrCreateGraphicsPipeline(Desc);
		if (!Pipelines[static_cast<std::size_t>(Slot)].IsValid())
		{
			MAHO_LOG_ERROR("JimaoRender", "pipeline '{}' creation failed", Name);
			return false;
		}
		return true;
	};

	constexpr ERHIFormat KHdr = ERHIFormat::R16G16B16A16_SFloat;
	constexpr ERHIFormat KDepth = ERHIFormat::D32_SFloat;

	// The shadow map is DEPTH-ONLY: no colour format, no fragment stage at all. Its projection is a
	// STANDARD `MakeOrtho` (`z in [0,1]`), so it keeps `Less`; the main camera pipelines below use
	// Reverse-Z (`Greater` / `GreaterOrEqual`).
	{
		FRHIGraphicsPipelineDesc Desc{};
		Desc.VertexSpirv               = std::span<const std::uint32_t>(ShadowVertexSpirv);
		Desc.VertexBindings            = SceneLayout.Bindings;
		Desc.VertexAttributes          = SceneLayout.Attributes;
		Desc.ColorFormat               = ERHIFormat::Unknown;
		Desc.DepthFormat               = KDepth;
		Desc.PushConstantBytes         = KScenePushConstantBytes;
		Desc.UniformBindingCount       = 1;
		Desc.StorageBufferBindingCount = KSceneStorageBufferCount;
		Desc.bDepthTest                = true;
		Desc.bDepthWrite               = true;
		// STANDARD-depth orthographic sun pass: `MakeOrtho` maps the light's near plane to 0 and its far
		// plane to 1, so it keeps the standard `Less` compare and the 1.0 clear.
		Desc.DepthCompareOp            = ERHICompareOp::Less;
		Desc.CullMode                  = ERHICullMode::Back;
		Desc.FrontFace                 = ERHIFrontFace::CounterClockwise;
		Desc.bDepthBias                = true;
		Desc.DepthBiasConstant         = 1.2f;
		Desc.DepthBiasSlope            = 2.0f;
		Desc.DebugName                 = "Jimao.SceneShadow";
		Pipelines[static_cast<std::size_t>(EPipelineType::Shadow)] =
			Render->GetOrCreateGraphicsPipeline(Desc);
		if (!Pipelines[static_cast<std::size_t>(EPipelineType::Shadow)].IsValid())
		{
			return false;
		}
	}

	// TWO-SIDED OPAQUE, on purpose.
	//
	// Every procedural mesh in this project is wound outward (the upload path audits each one: the
	// geometric normal of a triangle agrees with its authored vertex normals, and it logs a warning
	// when it does not). What that does NOT cover is the CAMERA standing INSIDE a closed shell: the
	// transit shed, a container used as cover, the ship hold. From in there every wall is back-facing,
	// so back-face culling makes the room disappear and the player sees straight through the building
	// -- which reads exactly like "the world is inside-out". Drawing the opaque pass two-sided keeps
	// those interiors solid, and because the shading normals are still the authored outward ones the
	// result stays stable instead of flickering.
	if (!MakeScenePipeline(EPipelineType::Opaque, EnvlessFragment, KHdr, KDepth, 5,
			ERHIBlendModeType::Opaque, true, ERHICompareOp::Greater, ERHICullMode::Back, false,
			"Jimao.SceneOpaque"))
	{
		return false;
	}
	// The apron and the sea are single planes whose winding is genuinely UPWARD (see `BuildGrid`), so
	// they can stay back-face culled: nobody can ever stand under the ground or the sea.
	if (!MakeScenePipeline(EPipelineType::Ground, Spirv[static_cast<std::size_t>(EPipelineType::Ground)],
			KHdr, KDepth, 6, ERHIBlendModeType::Opaque, true, ERHICompareOp::Greater, ERHICullMode::Back,
			false, "Jimao.Ground"))
	{
		return false;
	}
	if (!MakeScenePipeline(EPipelineType::Sea, Spirv[static_cast<std::size_t>(EPipelineType::Sea)], KHdr,
			KDepth, 3, ERHIBlendModeType::Opaque, true, ERHICompareOp::Greater, ERHICullMode::Back, false,
			"Jimao.Sea"))
	{
		return false;
	}
	// The view model reuses the opaque pipeline verbatim: its "independent depth range" is a VIEWPORT
	// property (Reverse-Z minDepth 0.95 / maxDepth 1.0) plus a depth clear, never a different shader.
	Pipelines[static_cast<std::size_t>(EPipelineType::ViewModel)] =
		Pipelines[static_cast<std::size_t>(EPipelineType::Opaque)];

	// The sky is a full-screen triangle with no vertex buffer, depth-tested against the world.
	{
		FRHIGraphicsPipelineDesc Desc{};
		Desc.VertexSpirv                = std::span<const std::uint32_t>(FullscreenVertexSpirv);
		Desc.FragmentSpirv              = std::span<const std::uint32_t>(
			Spirv[static_cast<std::size_t>(EPipelineType::Sky)]);
		Desc.ColorFormat                = KHdr;
		Desc.DepthFormat                = KDepth;
		Desc.UniformBindingCount        = 1;
		Desc.SampledTextureBindingCount = 1;
		Desc.bDepthTest                 = true;
		Desc.bDepthWrite                = false;
		// The sky writes z == 0.0 (the FAR plane in Reverse-Z), so `GreaterOrEqual` against the cleared
		// 0.0 keeps it where nothing was drawn and culls it behind real geometry.
		Desc.DepthCompareOp             = ERHICompareOp::GreaterOrEqual;
		Desc.CullMode                   = ERHICullMode::None;
		Desc.DebugName                  = "Jimao.Sky";
		Pipelines[static_cast<std::size_t>(EPipelineType::Sky)] =
			Render->GetOrCreateGraphicsPipeline(Desc);
		if (!Pipelines[static_cast<std::size_t>(EPipelineType::Sky)].IsValid())
		{
			return false;
		}
	}

	// The particle pipelines generate their own six vertices and bind NO vertex buffer at all.
	const auto MakeBatchPipeline = [&](EPipelineType Slot, const std::vector<std::uint32_t>& Vertex,
		const std::vector<std::uint32_t>& Fragment, ERHIFormat Color, std::uint32_t Uniform,
		std::uint32_t Sampled, std::uint32_t Storage, std::uint32_t Push, ERHIBlendModeType Blend,
		bool bDepthBias, std::string_view Name) -> bool
	{
		FRHIGraphicsPipelineDesc Desc{};
		Desc.VertexSpirv                = std::span<const std::uint32_t>(Vertex);
		Desc.FragmentSpirv              = std::span<const std::uint32_t>(Fragment);
		Desc.ColorFormat                = Color;
		Desc.DepthFormat                = ERHIFormat::Unknown;
		Desc.PushConstantBytes          = Push;
		Desc.UniformBindingCount        = Uniform;
		Desc.SampledTextureBindingCount = Sampled;
		Desc.StorageBufferBindingCount  = Storage;
		Desc.BlendMode                  = Blend;
		Desc.bDepthTest                 = false;
		Desc.bDepthWrite                = false;
		Desc.CullMode                   = ERHICullMode::None;
		Desc.FrontFace                  = ERHIFrontFace::Clockwise;
		Desc.bDepthBias                 = bDepthBias;
		Desc.DebugName                  = Name;
		Pipelines[static_cast<std::size_t>(Slot)] = Render->GetOrCreateGraphicsPipeline(Desc);
		if (!Pipelines[static_cast<std::size_t>(Slot)].IsValid())
		{
			MAHO_LOG_ERROR("JimaoRender", "pipeline '{}' creation failed", Name);
			return false;
		}
		return true;
	};

	const std::vector<std::uint32_t>& VfxFrag =
		Spirv[static_cast<std::size_t>(EPipelineType::VfxAlpha)];
	if (!MakeBatchPipeline(EPipelineType::VfxAlpha, VfxVertexSpirv, VfxFrag, KHdr, 1, 1,
			KSceneStorageBufferCount, KBatchPushConstantBytes, ERHIBlendModeType::PremultipliedAlpha,
			false, "Jimao.VfxAlpha"))
	{
		return false;
	}
	if (!MakeBatchPipeline(EPipelineType::VfxAdditive, VfxVertexSpirv, VfxFrag, KHdr, 1, 1,
			KSceneStorageBufferCount, KBatchPushConstantBytes, ERHIBlendModeType::Additive, false,
			"Jimao.VfxAdditive"))
	{
		return false;
	}
	if (!MakeBatchPipeline(EPipelineType::VfxDecal, VfxVertexSpirv, VfxFrag, KHdr, 1, 1,
			KSceneStorageBufferCount, KBatchPushConstantBytes, ERHIBlendModeType::AlphaBlend, true,
			"Jimao.VfxDecal"))
	{
		return false;
	}

	// Holosight / muzzle flash are world-space cards drawn with the scene vertex contract.
	if (!MakeScenePipeline(EPipelineType::Holosight,
			Spirv[static_cast<std::size_t>(EPipelineType::Holosight)], KHdr, KDepth, 1,
			ERHIBlendModeType::PremultipliedAlpha, false, ERHICompareOp::GreaterOrEqual,
			ERHICullMode::None, false, "Jimao.Holosight"))
	{
		return false;
	}
	if (!MakeScenePipeline(EPipelineType::MuzzleFlash,
			Spirv[static_cast<std::size_t>(EPipelineType::MuzzleFlash)], KHdr, KDepth, 1,
			ERHIBlendModeType::Additive, false, ERHICompareOp::GreaterOrEqual, ERHICullMode::None, false,
			"Jimao.MuzzleFlash"))
	{
		return false;
	}

	// Post-processing: every one of these is a full-screen triangle over a colour-only target.
	if (!MakeBatchPipeline(EPipelineType::SsaoVolume, FullscreenVertexSpirv,
			Spirv[static_cast<std::size_t>(EPipelineType::SsaoVolume)], KHdr, 1, 3,
			KSceneStorageBufferCount, KPostPushConstantBytes, ERHIBlendModeType::Opaque, false,
			"Jimao.SsaoVolume"))
	{
		return false;
	}
	if (!MakeBatchPipeline(EPipelineType::BloomDown, FullscreenVertexSpirv,
			Spirv[static_cast<std::size_t>(EPipelineType::BloomDown)], KHdr, 1, 1, 0,
			KPostPushConstantBytes, ERHIBlendModeType::Opaque, false, "Jimao.BloomDown"))
	{
		return false;
	}
	if (!MakeBatchPipeline(EPipelineType::BloomUp, FullscreenVertexSpirv,
			Spirv[static_cast<std::size_t>(EPipelineType::BloomUp)], KHdr, 1, 1, 0,
			KPostPushConstantBytes, ERHIBlendModeType::Additive, false, "Jimao.BloomUp"))
	{
		return false;
	}
	if (!MakeBatchPipeline(EPipelineType::ToneMap, FullscreenVertexSpirv,
			Spirv[static_cast<std::size_t>(EPipelineType::ToneMap)], ERHIFormat::R8G8B8A8_SRGB, 1, 3, 0,
			KPostPushConstantBytes, ERHIBlendModeType::Opaque, false, "Jimao.ToneMap"))
	{
		return false;
	}
	if (!MakeBatchPipeline(EPipelineType::Fxaa, FullscreenVertexSpirv,
			Spirv[static_cast<std::size_t>(EPipelineType::Fxaa)], ERHIFormat::R8G8B8A8_SRGB, 1, 1, 0,
			KPostPushConstantBytes, ERHIBlendModeType::Opaque, false, "Jimao.Fxaa"))
	{
		return false;
	}
	if (!MakeBatchPipeline(EPipelineType::Hud, HudVertexSpirv,
			Spirv[static_cast<std::size_t>(EPipelineType::Hud)], ERHIFormat::R8G8B8A8_SRGB, 1, 1,
			KSceneStorageBufferCount, KBatchPushConstantBytes, ERHIBlendModeType::AlphaBlend, false,
			"Jimao.Hud"))
	{
		return false;
	}

	MAHO_LOG_INFO("JimaoRender", "{} graphics pipelines created", Pipelines.size());
	return true;
}

bool FJimaoRenderModule::CreateComputePipelines()
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}

	std::vector<std::string_view> Parts{ KGlslVersion, KSceneBlockGlsl, KCommonGlsl, KEquirectGlsl,
		KSkyGlsl, KEnvBakeCompute };
	const std::string Source = AssembleShader(std::span<const std::string_view>(Parts));

	std::vector<std::uint32_t> SpirvWords;
	if (!Render->CompileGlslStageToSpirv(Source, EShaderStageType::Compute, SpirvWords))
	{
		MAHO_LOG_ERROR("JimaoRender", "the sky IBL bake compute shader failed to compile");
		return false;
	}

	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv              = std::span<const std::uint32_t>(SpirvWords);
	Desc.UniformBindingCount       = 1;
	Desc.SampledTextureBindingCount = 1;
	Desc.StorageImageBindingCount  = 1;
	Desc.DebugName                 = "Jimao.EnvBake";
	EnvBakePipeline                = Render->GetOrCreateComputePipeline(Desc);
	if (!EnvBakePipeline.IsValid())
	{
		MAHO_LOG_ERROR("JimaoRender", "the sky IBL bake pipeline creation failed");
		return false;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Mesh / material registry
// ══════════════════════════════════════════════════════════════════════════════════════════════

std::uint32_t FJimaoRenderModule::UploadPCGMesh(const FPCGMeshData& Mesh, std::string_view DebugName)
{
	if (Render == nullptr || !Mesh.IsValid())
	{
		return KInvalidMeshId;
	}

	FPCGMeshData Working = Mesh;

	// WINDING AUDIT (one line per uploaded mesh): a triangle's GEOMETRIC normal must agree with the
	// AUTHORED vertex normals. A negative mean means the index order winds the face backwards, so a
	// back-face-culling pipeline draws that mesh inside-out -- which is invisible in a still frame of
	// one object and obvious the moment the player walks around it.
	{
		double      Agreement = 0.0;
		std::size_t Samples   = 0;
		for (std::size_t Triangle = 0; Triangle + 2 < Mesh.Indices.size(); Triangle += 3)
		{
			const FVec3& P0 = Mesh.Positions[Mesh.Indices[Triangle]];
			const FVec3& P1 = Mesh.Positions[Mesh.Indices[Triangle + 1]];
			const FVec3& P2 = Mesh.Positions[Mesh.Indices[Triangle + 2]];
			const FVec3  FaceNormal = (P1 - P0).Cross(P2 - P0);
			const float  Length     = FaceNormal.Length();
			if (!(Length > 1.0e-8f))
			{
				continue;
			}
			const FVec3 Authored = Mesh.Normals[Mesh.Indices[Triangle]]
				+ Mesh.Normals[Mesh.Indices[Triangle + 1]] + Mesh.Normals[Mesh.Indices[Triangle + 2]];
			Agreement += static_cast<double>(FaceNormal.Dot(Authored) / Length);
			++Samples;
		}
		if (Samples > 0)
		{
			const double Mean = Agreement / static_cast<double>(Samples);
			if (Mean < 0.0)
			{
				MAHO_LOG_WARN("JimaoRender",
					"WINDING INVERTED: '{}' mean={:.3f} over {} triangles -- inside-out", DebugName, Mean,
					Samples);
			}
		}
	}
	if (Working.Tangents.size() != Working.Positions.size())
	{
		// A missing tangent frame is regenerated from the UV gradient (Mikk-style), which is what keeps
		// the seven-attribute contract true for every caller instead of failing the upload.
		if (Geom != nullptr)
		{
			Geom->ComputeNormalsAndTangents(Working, false);
		}
		if (Working.Tangents.size() != Working.Positions.size())
		{
			Working.Tangents.assign(Working.Positions.size(), FVec4{ 1.0f, 0.0f, 0.0f, 1.0f });
		}
	}
	if (!Working.HasColors())
	{
		Working.Colors.assign(Working.Positions.size(), FVec4{ 1.0f, 1.0f, 1.0f, 1.0f });
	}
	const bool bSkinned = Working.HasSkinning();
	if (!bSkinned)
	{
		// A neutral bone stream: index 0, weight 1. The vertex stage multiplies by the identity matrix
		// that `SubmitFrameScene` keeps at skin slot 0, so a static mesh needs no second pipeline.
		Working.BoneIndices.assign(Working.Positions.size(), 0u);
		Working.BoneWeights.assign(Working.Positions.size(), FVec4{ 1.0f, 0.0f, 0.0f, 0.0f });
	}

	const std::uint32_t VertexCount = static_cast<std::uint32_t>(Working.Positions.size());

	// Seven SoA streams -> seven RHI vertex buffers, bound at locations 0 / 1 / 2 / 3 / 5 / 6 / 7.
	std::array<FVertexStreamUploadDesc, 7> Streams{};
	Streams[0].Data   = std::as_bytes(std::span<const FVec3>(Working.Positions));
	Streams[0].Stride = 12;
	Streams[1].Data   = std::as_bytes(std::span<const FVec3>(Working.Normals));
	Streams[1].Stride = 12;
	Streams[2].Data   = std::as_bytes(std::span<const FVec2>(Working.UV0));
	Streams[2].Stride = 8;
	Streams[3].Data   = std::as_bytes(std::span<const FVec4>(Working.Tangents));
	Streams[3].Stride = 16;
	Streams[4].Data   = std::as_bytes(std::span<const FVec4>(Working.Colors));
	Streams[4].Stride = 16;
	Streams[5].Data   = std::as_bytes(std::span<const std::uint32_t>(Working.BoneIndices));
	Streams[5].Stride = 4;
	Streams[6].Data   = std::as_bytes(std::span<const FVec4>(Working.BoneWeights));
	Streams[6].Stride = 16;

	const std::array<FVertexStreamElement, 7> Elements{ {
		{ EVertexAttributeType::Position, 0, ERHIVertexFormat::Float3, 0 },
		{ EVertexAttributeType::Normal, 1, ERHIVertexFormat::Float3, 0 },
		{ EVertexAttributeType::UV0, 2, ERHIVertexFormat::Float2, 0 },
		{ EVertexAttributeType::Tangent, 3, ERHIVertexFormat::Float4, 0 },
		{ EVertexAttributeType::Color, 4, ERHIVertexFormat::Float4, 0 },
		{ EVertexAttributeType::BoneIndices, 5, ERHIVertexFormat::UInt32, 0 },
		{ EVertexAttributeType::BoneWeights, 6, ERHIVertexFormat::Float4, 0 },
	} };

	FMeshGeometryUploadDesc Desc{};
	Desc.Streams     = std::span<const FVertexStreamUploadDesc>(Streams);
	Desc.Elements    = std::span<const FVertexStreamElement>(Elements);
	Desc.Indices     = std::span<const std::uint32_t>(Working.Indices);
	Desc.VertexCount = VertexCount;
	Desc.DebugName   = DebugName;

	const std::uint32_t MeshId = Render->UploadMeshGeometry(Desc);
	if (MeshId == KInvalidMeshId)
	{
		MAHO_LOG_ERROR("JimaoRender", "mesh upload failed ('{}')", DebugName);
		return KInvalidMeshId;
	}
	Meshes.push_back(FMeshEntry{ MeshId, bSkinned });
	return MeshId;
}

bool FJimaoRenderModule::DestroyPCGMesh(std::uint32_t MeshId)
{
	if (Render == nullptr || MeshId == KInvalidMeshId)
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Meshes.size(); ++Index)
	{
		if (Meshes[Index].MeshId == MeshId)
		{
			Meshes.erase(Meshes.begin() + static_cast<std::ptrdiff_t>(Index));
			break;
		}
	}
	return Render->DestroyMeshGeometry(MeshId);
}

std::uint32_t FJimaoRenderModule::RegisterMaterialPreset(std::string_view PCGPresetName, float UvScaleX,
	float UvScaleY, bool bTriplanar, bool bInterior)
{
	if (Material == nullptr || Render == nullptr || !bResourcesReady)
	{
		return 0;
	}

	FPCGMaterialPreset Preset{};
	if (!Material->GetPreset(PCGPresetName, Preset))
	{
		MAHO_LOG_ERROR("JimaoRender", "unknown PCGMaterial preset '{}'", PCGPresetName);
		return 0;
	}

	FPCGMaterialSet Set{};
	bool              bBaked = false;
	if (!bInFrameLoop)
	{
		// Outside the frame loop `BakePresetImmediate` may take ring slot 0 for one submission, which is
		// exactly what registration (before frame 1) wants.
		bBaked = Material->BakePresetImmediate(PCGPresetName, &Set);
	}
	else
	{
		// NEVER steal ring slot 0 from a running frame: queue it and let PCGMaterial's own Setup-stage
		// feature bake inside the frame graph.
		(void)Material->RequestBakePreset(PCGPresetName);
	}

	FMaterialEntry Entry{};
	Entry.PresetName = std::string(PCGPresetName);
	Entry.Albedo     = bBaked && Set.Albedo.IsValid() ? Set.Albedo : WhiteTexture;
	Entry.Orm        = bBaked && Set.Orm.IsValid() ? Set.Orm : WhiteTexture;
	Entry.Normal     = bBaked && Set.Normal.IsValid() ? Set.Normal : WhiteTexture;
	Entry.bBakeResolved = bBaked;
	if (!bBaked)
	{
		PendingBakePresets.push_back(Entry.PresetName);
	}

	// The preset's own LINEAR base colour is applied as the albedo tint: a baked procedural set is a
	// neutral surface, so the preset's BaseColor is what turns paint into paint_red on screen.
	Entry.Gpu.BaseColor = FVec4{ Preset.BaseColor.X, Preset.BaseColor.Y, Preset.BaseColor.Z, 1.0f };
	Entry.Gpu.Emissive  = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	Entry.Gpu.Params0   = FVec4{ Preset.RoughnessScale, Preset.MetalnessScale, Preset.NormalScale,
		UvScaleX };
	float Flags = 0.0f;
	if (bTriplanar)
	{
		Flags += FMaterialFlags::Triplanar;
	}
	if (bInterior)
	{
		Flags += FMaterialFlags::Interior;
	}
	if (Preset.bDoubleSided)
	{
		Flags += FMaterialFlags::DoubleSide;
	}
	Entry.Gpu.Params1 = FVec4{ UvScaleY, Preset.WetParams.Z, Preset.WetParams.W, Flags };

	Materials.push_back(Entry);
	return static_cast<std::uint32_t>(Materials.size() - 1u);
}

std::uint32_t FJimaoRenderModule::RegisterEmissiveMaterial(const FVec3& EmissiveRgb, float Intensity)
{
	if (!bResourcesReady)
	{
		return 0;
	}
	FMaterialEntry Entry{};
	Entry.Albedo = WhiteTexture;
	Entry.Orm    = WhiteTexture;
	Entry.Normal = WhiteTexture;
	Entry.Gpu.BaseColor = FVec4{ EmissiveRgb.X, EmissiveRgb.Y, EmissiveRgb.Z, 1.0f };
	Entry.Gpu.Emissive  = FVec4{ EmissiveRgb.X, EmissiveRgb.Y, EmissiveRgb.Z, Intensity };
	Entry.Gpu.Params0   = FVec4{ 0.35f, 0.0f, 1.0f, 1.0f };
	Entry.Gpu.Params1   = FVec4{ 1.0f, 0.0f, 0.0f, FMaterialFlags::Untextured };
	Materials.push_back(Entry);
	return static_cast<std::uint32_t>(Materials.size() - 1u);
}

std::uint32_t FJimaoRenderModule::RegisterSignMaterial(const FPCGImage2D& Image, float Roughness,
	bool bDoubleSided)
{
	if (!bResourcesReady || !Image.IsValid())
	{
		return 0;
	}

	// The sign generators emit LINEAR bytes; the whole albedo path decodes `pow(rgb, 2.2)`, so the
	// upload pre-encodes them on the CPU and every material keeps ONE decoding rule.
	FPCGImage2D Encoded = Image;
	for (std::size_t Index = 0; Index + 3 < Encoded.Rgba8.size(); Index += 4)
	{
		for (std::size_t Channel = 0; Channel < 3; ++Channel)
		{
			const float Linear = static_cast<float>(std::to_integer<unsigned int>(Encoded.Rgba8[Index + Channel]))
				/ 255.0f;
			const float Gamma  = std::pow(Linear, 1.0f / 2.2f);
			Encoded.Rgba8[Index + Channel] =
				static_cast<std::byte>(static_cast<unsigned int>(Gamma * 255.0f + 0.5f));
		}
	}

	FRHITextureHandle Albedo{};
	if (!UploadRgba8(Encoded, ERHISamplerType::LinearClampAniso, true, Albedo))
	{
		return 0;
	}

	// A per-material 1x1 ORM and flat normal: the sign needs no procedural detail maps.
	FRHITextureHandle Orm{};
	FRHITextureHandle Normal{};
	{
		FPCGImage2D OrmImage{};
		OrmImage.Width  = 1;
		OrmImage.Height = 1;
		OrmImage.Rgba8.assign(4, std::byte{ 0 });
		OrmImage.Rgba8[0] = std::byte{ 0xFF };
		OrmImage.Rgba8[1] = static_cast<std::byte>(
			static_cast<unsigned int>(std::clamp(Roughness, 0.04f, 1.0f) * 255.0f + 0.5f));
		OrmImage.Rgba8[2] = std::byte{ 0x00 };
		OrmImage.Rgba8[3] = std::byte{ 0xFF };
		if (!UploadRgba8(OrmImage, ERHISamplerType::NearestClamp, false, Orm))
		{
			return 0;
		}
		FPCGImage2D NormalImage{};
		NormalImage.Width  = 1;
		NormalImage.Height = 1;
		NormalImage.Rgba8.assign(4, std::byte{ 0 });
		NormalImage.Rgba8[0] = std::byte{ 0x80 };
		NormalImage.Rgba8[1] = std::byte{ 0x80 };
		NormalImage.Rgba8[2] = std::byte{ 0xFF };
		NormalImage.Rgba8[3] = std::byte{ 0xFF };
		if (!UploadRgba8(NormalImage, ERHISamplerType::NearestClamp, false, Normal))
		{
			return 0;
		}
	}

	FMaterialEntry Entry{};
	Entry.Albedo = Albedo;
	Entry.Orm    = Orm;
	Entry.Normal = Normal;
	Entry.Gpu.BaseColor = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	Entry.Gpu.Emissive  = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	Entry.Gpu.Params0   = FVec4{ 1.0f, 0.0f, 1.0f, 1.0f };
	Entry.Gpu.Params1   = FVec4{ 1.0f, 0.38f, 0.5f,
		FMaterialFlags::Sign + (bDoubleSided ? FMaterialFlags::DoubleSide : 0.0f) };
	Materials.push_back(Entry);
	SignTextures.push_back(Albedo);
	return static_cast<std::uint32_t>(Materials.size() - 1u);
}

bool FJimaoRenderModule::PrebakeRegisteredMaterials()
{
	if (Material == nullptr)
	{
		return false;
	}
	bool bAllResolved = true;
	for (FMaterialEntry& Entry : Materials)
	{
		if (Entry.bBakeResolved || Entry.PresetName.empty())
		{
			continue;
		}
		FPCGMaterialSet Set{};
		if (!Material->BakePresetImmediate(Entry.PresetName, &Set))
		{
			bAllResolved = false;
			continue;
		}
		Entry.Albedo        = Set.Albedo;
		Entry.Orm           = Set.Orm;
		Entry.Normal        = Set.Normal;
		Entry.bBakeResolved = true;
	}
	PendingBakePresets.clear();
	return bAllResolved;
}

bool FJimaoRenderModule::ConfigureGroundTextures(const FPCGImage2D& Mask, const FPCGImage2D& Marks,
	const FPCGGroundDetailPair& DetailPair)
{
	if (!bResourcesReady || RHI == nullptr)
	{
		return false;
	}

	const auto Replace = [this](const FPCGImage2D& Image, FRHITextureHandle& Target) -> bool
	{
		FRHITextureHandle Uploaded{};
		if (!UploadRgba8(Image, ERHISamplerType::LinearRepeatAniso, true, Uploaded))
		{
			return false;
		}
		if (Target.IsValid())
		{
			RHI->DestroyTexture(Target);
		}
		Target = Uploaded;
		return true;
	};

	bool bOk = true;
	if (Mask.IsValid())
	{
		bOk = Replace(Mask, GroundMask) && bOk;
	}
	if (Marks.IsValid())
	{
		bOk = Replace(Marks, GroundMarks) && bOk;
	}
	if (DetailPair.Detail.IsValid())
	{
		bOk = Replace(DetailPair.Detail, GroundDetail) && bOk;
	}
	if (DetailPair.Normal.IsValid())
	{
		bOk = Replace(DetailPair.Normal, GroundDetailN) && bOk;
	}
	return bOk;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Frame staging
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::SubmitFrameScene(const FJimaoFrameScene& InScene)
{
	Scene      = InScene;
	bHasScene  = true;
}

void FJimaoRenderModule::ComputeShadowMatrix()
{
	FVec3 SunDir = Scene.SunDir;
	if (!(SunDir.LengthSq() > 1e-6f))
	{
		SunDir = FVec3{ -0.68f, 0.145f, -0.718f };
	}
	SunDir = SunDir.Normalized();

	// A fixed 90 m box around the harbour plaza: 2048 texels over 90 m == 4.4 cm per texel, and the
	// PCSS penumbra below is expressed in metres against exactly this extent.
	const FVec3 Centre{ 0.0f, 3.0f, -8.0f };
	const FVec3 Eye = Centre + SunDir * 180.0f;
	const FMat4 LightView = FMat4::LookAt(Eye, Centre, FVec3{ 0.0f, 1.0f, 0.0f });
	const FMat4 LightProj = MakeOrtho(-45.0f, 45.0f, -45.0f, 45.0f, 1.0f, 400.0f);
	FrameUniform.ShadowMatrix = LightProj * LightView;
	FrameUniform.ShadowParams = FVec4{ 1.0f / static_cast<float>(ShadowMapSize), 400.0f,
		static_cast<float>(ShadowMapSize), 1.0f };
}

void FJimaoRenderModule::BuildFrameStaging()
{
	FrameUniform = FSceneUniform{};

	const FVec3 SunDir = (Scene.SunDir.LengthSq() > 1e-6f) ? Scene.SunDir.Normalized()
														   : FVec3{ -0.68f, 0.145f, -0.718f };
	FrameUniform.View       = Scene.ViewMatrix;
	FrameUniform.CameraPos  = FVec4{ Scene.CameraPos, 1.0f };
	FrameUniform.CameraForward = FVec4{ Scene.CameraForward, std::tan(0.5f * Scene.FovYRadians) };
	const float Aspect = (LastExtent.Height > 0)
		? static_cast<float>(LastExtent.Width) / static_cast<float>(LastExtent.Height)
		: 16.0f / 9.0f;
	FrameUniform.CameraRight = FVec4{ Scene.CameraRight, Aspect };
	FrameUniform.CameraUp    = FVec4{ Scene.CameraUp, Scene.NearZ };
	FrameUniform.SunDir      = FVec4{ SunDir, Scene.FarZ };
	FrameUniform.SunColor    = FVec4{ Scene.SunColor, Scene.LightningFlash };
	FrameUniform.Weather     = FVec4{ Scene.TimeSeconds, std::clamp(Scene.RainLevel, 0.0f, 1.0f),
		std::clamp(Scene.Wetness, 0.0f, 1.0f), Scene.MuzzleFlashIntensity };
	FrameUniform.ScreenParams = FVec4{ static_cast<float>(LastExtent.Width),
		static_cast<float>(LastExtent.Height),
		LastExtent.Width > 0 ? 1.0f / static_cast<float>(LastExtent.Width) : 0.0f,
		LastExtent.Height > 0 ? 1.0f / static_cast<float>(LastExtent.Height) : 0.0f };
	FrameUniform.PostParams = FVec4{ Scene.Exposure, Scene.DamageVignette, Scene.LowHealth,
		Scene.ScreenFade };
	FrameUniform.MuzzlePos = FVec4{ Scene.MuzzleWorldPos, Scene.MuzzleFlashSeed };
	FrameUniform.MiscParams = FVec4{ static_cast<float>((std::min)(Scene.InteriorBoxCount,
									 static_cast<std::uint32_t>(KJimaoMaxInteriorBoxes))),
		Scene.AdsFactor, static_cast<float>(FrameCounter), -1.2f };
	// The ground/mark rects match the `PCGTex2D` generator defaults the test bakes with.
	FrameUniform.GroundParams = FVec4{ -44.0f, -40.0f, 1.0f / 80.0f, 0.385f };
	FrameUniform.MarkParams   = FVec4{ -40.0f, -30.0f, 1.0f / 70.0f, 1.0f / 60.0f };
	for (std::size_t Index = 0; Index < KJimaoMaxInteriorBoxes; ++Index)
	{
		FrameUniform.InteriorMin[Index] = FVec4{ Scene.InteriorBoxMin[Index], 0.0f };
		FrameUniform.InteriorMax[Index] = FVec4{ Scene.InteriorBoxMax[Index], 0.0f };
	}
	ComputeShadowMatrix();

	// The view-projection uses the LIVE target aspect, never a game-side copy.
	FrameUniform.ViewProj = FMat4::Perspective(Scene.FovYRadians, Aspect, Scene.NearZ, Scene.FarZ)
		* Scene.ViewMatrix;

	// Skin matrices: slot 0 is always the identity so a STATIC mesh's neutral bone stream is a no-op.
	FrameSkinMatrices.clear();
	FrameSkinMatrices.reserve(Scene.SkinMatrices.size() + 1u);
	FrameSkinMatrices.push_back(FMat4::Identity());
	for (const FMat4& Matrix : Scene.SkinMatrices)
	{
		if (FrameSkinMatrices.size() >= KJimaoMaxSkinMatrices)
		{
			break;
		}
		FrameSkinMatrices.push_back(Matrix);
	}

	FrameMaterials.clear();
	FrameMaterials.reserve(Materials.size());
	for (const FMaterialEntry& Entry : Materials)
	{
		FrameMaterials.push_back(Entry.Gpu);
	}
	if (FrameMaterials.empty())
	{
		FrameMaterials.push_back(FMaterialGpu{ FVec4{ 0.5f, 0.5f, 0.5f, 1.0f }, FVec4{ 0.0f, 0.0f, 0.0f, 0.0f },
			FVec4{ 0.6f, 0.0f, 1.0f, 1.0f }, FVec4{ 1.0f, 0.0f, 0.0f, FMaterialFlags::Untextured } });
	}

	BuildParticleStaging();
	BuildHudInstances();
}

void FJimaoRenderModule::BuildParticleStaging()
{
	FrameParticles.clear();
	FrameParticles.reserve(Scene.Particles.size());

	// Three contiguous ranges so the weather pass issues exactly three draws (alpha / additive /
	// decal) with the matching blend pipeline -- no per-particle branch on the CPU side.
	const std::size_t FirstAdditive = Scene.Particles.size();
	std::size_t       AlphaCount    = 0;
	std::size_t       AdditiveCount = 0;

	std::vector<FParticleGpu> Alpha;
	std::vector<FParticleGpu> Additive;
	std::vector<FParticleGpu> Decals;
	Alpha.reserve(Scene.Particles.size());
	Additive.reserve(Scene.Particles.size());
	Decals.reserve(Scene.Particles.size());

	for (const FJimaoParticle& Particle : Scene.Particles)
	{
		FParticleGpu Gpu{};
		Gpu.PosSize  = FVec4{ Particle.Pos, (std::max)(Particle.Size, 0.001f) };
		Gpu.AxisRoll = FVec4{ Particle.AxisOrNormal, Particle.RollRad };
		Gpu.ColorHdr = Particle.ColorHdr;
		Gpu.Params   = FVec4{ Particle.AtlasFrame, static_cast<float>(Particle.Type), Particle.Age01,
			Particle.Extra };

		switch (Particle.Type)
		{
		case EJimaoParticleType::AdditiveSpark:
		case EJimaoParticleType::TracerBeam:    Additive.push_back(Gpu); break;
		case EJimaoParticleType::Decal:         Decals.push_back(Gpu); break;
		default:                                Alpha.push_back(Gpu); break;
		}
	}
	(void)FirstAdditive;

	AlphaCount    = Alpha.size();
	AdditiveCount = Additive.size();
	ParticleRanges = { 0u, static_cast<std::uint32_t>(AlphaCount),
		static_cast<std::uint32_t>(AlphaCount), static_cast<std::uint32_t>(AdditiveCount) };
	DecalRange = { static_cast<std::uint32_t>(AlphaCount + AdditiveCount),
		static_cast<std::uint32_t>(Decals.size()) };

	const auto Append = [this](std::vector<FParticleGpu>& Source)
	{
		for (const FParticleGpu& Particle : Source)
		{
			if (FrameParticles.size() >= KJimaoMaxParticles)
			{
				return;
			}
			FrameParticles.push_back(Particle);
		}
	};
	Append(Alpha);
	Append(Additive);
	Append(Decals);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The HUD's VECTOR stroke font
// ══════════════════════════════════════════════════════════════════════════════════════════════
//
// Every glyph is a set of line segments and circular arcs in an em box of 6 x 7 units (baseline at
// y = 0, cap height 7). At emission time each arc is tessellated with a segment count derived from
// its ON-SCREEN radius, so the curves stay smooth at any scale -- that is what a bitmap glyph can
// never do, and what turned the old 5x7 raster into the blocky text this replaced.
//
// The stroke is drawn as an anti-aliased thick line per segment (the HUD's existing `Line`
// primitive), with every segment extended by half the stroke width so the joints close up.

namespace
{

/// @brief Pixels per em unit at `Scale` 1: cap height (7 em) ends up 12.6 px, advance 12 px.
inline constexpr float KHudFontUnitPerScale = 12.0f / 6.6f;

/// @brief Stroke width in em units (a segment is this thick on screen).
inline constexpr float KHudFontStrokeEm = 1.45f;

/// @brief Horizontal condensation: the em box is 6 units wide but the advance is 6.6, so the glyphs
/// draw at 86% width to leave a real side bearing. Without it wide letters (M, W, R) touch their
/// neighbours and a line reads as one continuous smear.
inline constexpr float KHudFontWidthScale = 0.86f;

/// @brief One segment sink: em-space line, already in screen pixels.
template <typename FSegments>
void EmitHudGlyph(char Code, float Unit, FSegments&& Segment)
{
	// `Line` / `Arc` speak em units; `Segment` receives PIXELS.
	const auto Line = [&](float X0, float Y0, float X1, float Y1)
	{
		Segment(X0 * Unit * KHudFontWidthScale, Y0 * Unit, X1 * Unit * KHudFontWidthScale, Y1 * Unit);
	};
	const auto Arc = [&](float Cx, float Cy, float R, float A0Deg, float A1Deg)
	{
		const float A0 = A0Deg * 3.14159265f / 180.0f;
		const float A1 = A1Deg * 3.14159265f / 180.0f;
		// Screen-space tessellation: one segment per ~4 px of arc length, clamped.
		const float ArcPixels = std::fabs(A1 - A0) * R * Unit;
		const int   Steps = (std::max)(2, (std::min)(48, static_cast<int>(std::ceil(ArcPixels / 4.0f))));
		float PrevX = Cx + std::cos(A0) * R;
		float PrevY = Cy + std::sin(A0) * R;
		for (int Step = 1; Step <= Steps; ++Step)
		{
			const float T = A0 + (A1 - A0) * (static_cast<float>(Step) / static_cast<float>(Steps));
			const float X = Cx + std::cos(T) * R;
			const float Y = Cy + std::sin(T) * R;
			Segment(PrevX * Unit, PrevY * Unit, X * Unit, Y * Unit);
			PrevX = X;
			PrevY = Y;
		}
	};
	const auto Circle = [&](float Cx, float Cy, float R) { Arc(Cx, Cy, R, 0.0f, 360.0f); };

	switch (Code)
	{
	case 'A': Line(0.0f, 0.0f, 3.0f, 7.0f); Line(3.0f, 7.0f, 6.0f, 0.0f); Line(1.05f, 2.4f, 4.95f, 2.4f); break;
	case 'B':
		Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 7.0f, 3.1f, 7.0f);
		Arc(3.1f, 5.25f, 1.75f, 90.0f, -90.0f); Line(0.0f, 3.5f, 3.1f, 3.5f);
		Arc(3.1f, 1.75f, 1.75f, 90.0f, -90.0f); Line(0.0f, 0.0f, 3.1f, 0.0f);
		break;
	case 'C': Arc(3.0f, 3.5f, 2.95f, 48.0f, 312.0f); break;
	case 'D':
		Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 7.0f, 2.2f, 7.0f);
		Arc(2.2f, 3.5f, 3.5f, 90.0f, -90.0f); Line(0.0f, 0.0f, 2.2f, 0.0f);
		break;
	case 'E': Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 7.0f, 4.5f, 7.0f); Line(0.0f, 3.55f, 3.8f, 3.55f); Line(0.0f, 0.0f, 4.5f, 0.0f); break;
	case 'F': Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 7.0f, 4.5f, 7.0f); Line(0.0f, 3.7f, 3.6f, 3.7f); break;
	case 'G': Arc(3.0f, 3.5f, 2.95f, 48.0f, 312.0f); Line(5.95f, 3.5f, 3.1f, 3.5f); break;
	case 'H': Line(0.0f, 0.0f, 0.0f, 7.0f); Line(6.0f, 0.0f, 6.0f, 7.0f); Line(0.0f, 3.5f, 6.0f, 3.5f); break;
	case 'I': Line(1.10f, 7.0f, 3.10f, 7.0f); Line(1.10f, 0.0f, 3.10f, 0.0f); Line(2.10f, 7.0f, 2.10f, 0.0f); break;
	case 'J': Line(4.6f, 7.0f, 4.6f, 1.9f); Arc(2.3f, 1.9f, 2.3f, 0.0f, -180.0f); break;
	case 'K': Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 3.3f, 5.2f, 7.0f); Line(0.0f, 3.3f, 5.4f, 0.0f); break;
	case 'L': Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 0.0f, 4.4f, 0.0f); break;
	case 'M': Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 7.0f, 3.0f, 2.2f); Line(3.0f, 2.2f, 6.0f, 7.0f); Line(6.0f, 7.0f, 6.0f, 0.0f); break;
	case 'N': Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 7.0f, 6.0f, 0.0f); Line(6.0f, 0.0f, 6.0f, 7.0f); break;
	case 'O': Circle(3.0f, 3.5f, 2.95f); break;
	case 'P': Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 7.0f, 3.3f, 7.0f); Arc(3.3f, 5.25f, 1.75f, 90.0f, -90.0f); Line(0.0f, 3.5f, 3.3f, 3.5f); break;
	case 'Q': Circle(3.0f, 3.5f, 2.95f); Line(3.7f, 1.5f, 5.9f, 0.1f); break;
	case 'R':
		Line(0.0f, 0.0f, 0.0f, 7.0f); Line(0.0f, 7.0f, 3.3f, 7.0f);
		Arc(3.3f, 5.25f, 1.75f, 90.0f, -90.0f); Line(0.0f, 3.5f, 3.3f, 3.5f); Line(3.0f, 3.5f, 5.8f, 0.0f);
		break;
	case 'S':
		// Angular by design: the two-bowl arc version kept collapsing into a stack of bars at small
		// sizes, and an S that reads as an equals sign is worse than an S that is not perfectly round.
		Line(5.25f, 5.55f, 3.85f, 6.9f); Line(3.85f, 6.9f, 1.55f, 6.9f); Line(1.55f, 6.9f, 0.85f, 5.55f);
		Line(0.85f, 5.55f, 3.60f, 3.60f); Line(3.60f, 3.60f, 5.25f, 1.60f); Line(5.25f, 1.60f, 4.25f, 0.15f);
		Line(4.25f, 0.15f, 1.55f, 0.15f); Line(1.55f, 0.15f, 0.60f, 1.25f);
		break;
	case 'T': Line(0.0f, 7.0f, 6.0f, 7.0f); Line(3.0f, 7.0f, 3.0f, 0.0f); break;
	case 'U': Line(0.0f, 7.0f, 0.0f, 2.2f); Arc(3.0f, 2.2f, 3.0f, 180.0f, 360.0f); Line(6.0f, 7.0f, 6.0f, 2.2f); break;
	case 'V': Line(0.0f, 7.0f, 3.0f, 0.0f); Line(3.0f, 0.0f, 6.0f, 7.0f); break;
	case 'W': Line(0.0f, 7.0f, 1.6f, 0.0f); Line(1.6f, 0.0f, 3.0f, 4.8f); Line(3.0f, 4.8f, 4.4f, 0.0f); Line(4.4f, 0.0f, 6.0f, 7.0f); break;
	case 'X': Line(0.0f, 7.0f, 6.0f, 0.0f); Line(6.0f, 7.0f, 0.0f, 0.0f); break;
	case 'Y': Line(0.0f, 7.0f, 3.0f, 3.4f); Line(6.0f, 7.0f, 3.0f, 3.4f); Line(3.0f, 3.4f, 3.0f, 0.0f); break;
	case 'Z': Line(0.0f, 7.0f, 6.0f, 7.0f); Line(6.0f, 7.0f, 0.0f, 0.0f); Line(0.0f, 0.0f, 6.0f, 0.0f); break;

	case '0': Circle(3.0f, 3.5f, 2.95f); Line(4.1f, 5.2f, 1.9f, 1.8f); break;
	case '1': Line(1.0f, 5.4f, 3.0f, 7.0f); Line(3.0f, 7.0f, 3.0f, 0.0f); Line(1.0f, 0.0f, 5.0f, 0.0f); break;
	case '2':
		Line(0.75f, 5.75f, 2.05f, 6.90f); Line(2.05f, 6.90f, 4.05f, 6.90f); Line(4.05f, 6.90f, 5.25f, 5.55f);
		Line(5.25f, 5.55f, 5.25f, 4.35f); Line(5.25f, 4.35f, 0.45f, 0.60f); Line(0.45f, 0.60f, 0.45f, 0.10f);
		Line(0.45f, 0.10f, 5.70f, 0.10f);
		break;
	case '3':
		Line(0.75f, 5.85f, 2.05f, 6.90f); Line(2.05f, 6.90f, 4.15f, 6.90f); Line(4.15f, 6.90f, 5.25f, 5.70f);
		Line(5.25f, 5.70f, 5.25f, 4.20f); Line(5.25f, 4.20f, 3.90f, 3.55f); Line(3.90f, 3.55f, 5.35f, 2.85f);
		Line(5.35f, 2.85f, 5.35f, 1.10f); Line(5.35f, 1.10f, 4.15f, 0.10f); Line(4.15f, 0.10f, 1.95f, 0.10f);
		Line(1.95f, 0.10f, 0.65f, 1.20f); Line(3.90f, 3.55f, 1.70f, 3.55f);
		break;
	case '4': Line(4.3f, 0.0f, 4.3f, 7.0f); Line(4.3f, 7.0f, 0.2f, 2.3f); Line(0.2f, 2.3f, 5.7f, 2.3f); break;
	case '5':
		Line(5.25f, 6.90f, 1.35f, 6.90f); Line(1.35f, 6.90f, 1.05f, 4.05f); Line(1.05f, 4.05f, 3.80f, 4.05f);
		Line(3.80f, 4.05f, 5.30f, 2.85f); Line(5.30f, 2.85f, 5.30f, 1.05f); Line(5.30f, 1.05f, 4.05f, 0.10f);
		Line(4.05f, 0.10f, 1.55f, 0.10f); Line(1.55f, 0.10f, 0.60f, 1.10f);
		break;
	case '6':
		Line(5.30f, 6.60f, 3.20f, 6.90f); Line(3.20f, 6.90f, 1.45f, 6.20f); Line(1.45f, 6.20f, 0.60f, 4.20f);
		Line(0.60f, 4.20f, 0.60f, 1.60f); Line(0.60f, 1.60f, 1.70f, 0.10f); Line(1.70f, 0.10f, 4.15f, 0.10f);
		Line(4.15f, 0.10f, 5.30f, 1.55f); Line(5.30f, 1.55f, 5.30f, 2.75f); Line(5.30f, 2.75f, 4.15f, 3.95f);
		Line(4.15f, 3.95f, 0.75f, 3.95f);
		break;
	case '7': Line(0.2f, 7.0f, 5.8f, 7.0f); Line(5.8f, 7.0f, 2.4f, 0.0f); break;
	case '8': Circle(3.0f, 5.2f, 1.8f); Circle(3.0f, 1.9f, 1.95f); break;
	case '9':
		Line(5.30f, 2.60f, 5.30f, 5.30f); Line(5.30f, 5.30f, 4.15f, 6.90f); Line(4.15f, 6.90f, 1.75f, 6.90f);
		Line(1.75f, 6.90f, 0.65f, 5.45f); Line(0.65f, 5.45f, 0.65f, 4.20f); Line(0.65f, 4.20f, 1.80f, 3.00f);
		Line(1.80f, 3.00f, 5.35f, 3.00f); Line(5.30f, 2.60f, 4.15f, 0.10f); Line(4.15f, 0.10f, 1.65f, 0.10f);
		Line(1.65f, 0.10f, 0.60f, 1.15f);
		break;

	case '.': Line(0.15f, 0.0f, 0.75f, 0.0f); Line(0.75f, 0.0f, 0.75f, 0.6f); Line(0.75f, 0.6f, 0.15f, 0.6f); Line(0.15f, 0.6f, 0.15f, 0.0f); break;
	case ',': Line(0.5f, 0.7f, 0.5f, 0.0f); Line(0.5f, 0.0f, 0.0f, -1.0f); break;
	case ':': Line(0.3f, 1.6f, 0.85f, 1.6f); Line(0.3f, 0.0f, 0.85f, 0.0f); break;
	case ';': Line(0.3f, 1.6f, 0.85f, 1.6f); Line(0.5f, 0.6f, 0.5f, 0.0f); Line(0.5f, 0.0f, 0.0f, -1.0f); break;
	case '-': Line(0.7f, 3.4f, 4.3f, 3.4f); break;
	case '_': Line(0.0f, -0.6f, 5.4f, -0.6f); break;
	case '/': Line(5.6f, 7.2f, 0.3f, -0.6f); break;
	case '%': Circle(1.7f, 5.4f, 1.35f); Circle(4.3f, 1.6f, 1.35f); Line(5.3f, 7.0f, 0.6f, 0.0f); break;
	case '+': Line(0.6f, 3.4f, 5.0f, 3.4f); Line(2.8f, 1.2f, 2.8f, 5.6f); break;
	case '*': Line(1.0f, 5.9f, 4.6f, 3.2f); Line(4.6f, 5.9f, 1.0f, 3.2f); Line(2.8f, 6.5f, 2.8f, 2.6f); break;
	case '!': Line(0.55f, 7.0f, 0.55f, 2.0f); Line(0.55f, 0.7f, 0.55f, 0.1f); break;
	case '?': Arc(2.6f, 5.2f, 1.9f, 200.0f, -40.0f); Line(2.6f, 4.3f, 2.6f, 2.2f); Line(2.6f, 0.7f, 2.6f, 0.1f); break;
	case '(': Arc(3.4f, 3.5f, 3.4f, 125.0f, 235.0f); break;
	case ')': Arc(0.8f, 3.5f, 3.4f, 55.0f, -55.0f); break;
	case '<': Line(4.8f, 6.4f, 0.8f, 3.5f); Line(0.8f, 3.5f, 4.8f, 0.6f); break;
	case '>': Line(0.4f, 6.4f, 4.4f, 3.5f); Line(4.4f, 3.5f, 0.4f, 0.6f); break;
	case '=': Line(0.7f, 4.4f, 4.7f, 4.4f); Line(0.7f, 2.4f, 4.7f, 2.4f); break;
	case '\'': Line(0.4f, 7.0f, 0.4f, 5.2f); break;
	case '"': Line(0.3f, 7.0f, 0.3f, 5.2f); Line(1.1f, 7.0f, 1.1f, 5.2f); break;
	case '[': Line(2.0f, 7.0f, 0.8f, 7.0f); Line(0.8f, 7.0f, 0.8f, 0.0f); Line(0.8f, 0.0f, 2.0f, 0.0f); break;
	case ']': Line(0.4f, 7.0f, 1.6f, 7.0f); Line(1.6f, 7.0f, 1.6f, 0.0f); Line(1.6f, 0.0f, 0.4f, 0.0f); break;
	default: break; // space and anything unsupported
	}
}

} // namespace
void FJimaoRenderModule::BuildHudInstances()
{
	FrameHudInstances.clear();
	FrameHudInstances.reserve(Scene.HudPrimitives.size() * 4u);

	const auto Push = [this](const FHudInstanceGpu& Instance)
	{
		if (FrameHudInstances.size() >= KMaxHudSlots)
		{
			return false;
		}
		FrameHudInstances.push_back(Instance);
		return true;
	};

	for (const FJimaoHudPrimitive& Primitive : Scene.HudPrimitives)
	{
		FHudInstanceGpu Instance{};
		Instance.Color = Primitive.Color;
		switch (Primitive.Type)
		{
		case EJimaoHudPrimitiveType::FilledRect:
		{
			Instance.Rect    = Primitive.RectOrEndpoints;
			Instance.Params1 = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
			Instance.Params2 = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
			(void)Push(Instance);
			break;
		}
		case EJimaoHudPrimitiveType::Line:
		{
			const FVec4& Ends = Primitive.RectOrEndpoints;
			const float  Dx   = Ends.Z - Ends.X;
			const float  Dy   = Ends.W - Ends.Y;
			const float  Len  = std::sqrt(Dx * Dx + Dy * Dy);
			if (!(Len > 0.001f))
			{
				break;
			}
			const float Half = 0.5f * (std::max)(Primitive.Thickness, 0.75f);
			Instance.Rect    = FVec4{ 0.5f * (Ends.X + Ends.Z), 0.5f * (Ends.Y + Ends.W), 0.5f * Len, Half };
			Instance.Params0 = FVec4{ Primitive.Thickness, 0.0f, 0.0f, 1.0f };
			Instance.Params1 = FVec4{ 1.0f, Dx / Len, Dy / Len, 0.0f };
			Instance.Params2 = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
			(void)Push(Instance);
			break;
		}
		case EJimaoHudPrimitiveType::RingArc:
		{
			const FVec4& Desc = Primitive.RectOrEndpoints;
			const float  Radius    = (std::max)(Desc.Z, 0.5f);
			const float  Thickness = (std::max)(Primitive.Thickness, 0.75f);
			Instance.Rect    = FVec4{ Desc.X, Desc.Y, Radius, Thickness };
			Instance.Params0 = FVec4{ Thickness, Primitive.StartAngleRad, Primitive.EndAngleRad, 1.0f };
			Instance.Params1 = FVec4{ 2.0f, Desc.X, Desc.Y, 0.0f };
			Instance.Params2 = FVec4{ Radius, 0.0f, 0.0f, 0.0f };
			(void)Push(Instance);
			break;
		}
		case EJimaoHudPrimitiveType::Text:
		{
			const FVec4& Origin   = Primitive.RectOrEndpoints;
			const float  Scale    = (std::max)(Primitive.Scale, 0.4f);
			const float  Tracking = Origin.W > 0.0f ? Origin.W : 1.0f;

			// VECTOR TEXT: every glyph is stroked from the em-space definition in `EmitHudGlyph`,
			// tessellated against the SCREEN radius, so a headline at 5x and a caption at 0.9x are the
			// same letter shape. There is no atlas, no texel grid and therefore no way for a glyph to
			// lose a stroke, which is what the old 5x7 raster kept doing.
			const float Unit    = KHudFontUnitPerScale * Scale * Tracking; // pixels per em unit
			// MINIMUM STROKE WIDTH. The glyph weight scales with the text, but a small window shrinks a
			// stroke to ~1 px, and a 1 px ribbon blurred by the anti-aliasing ramp reads as broken
			// letters -- the panel looked "torn" at 587x386 while being fine at 1280x720. Clamping to
			// 2 px keeps the shapes legible at every window size.
			const float Stroke  = (std::max)(2.0f, KHudFontStrokeEm * Unit);
			const float Advance = 6.6f * Unit;                             // == 12 * Scale * Tracking
			const float Half    = Stroke * 0.5f;

			// Whole-pixel pen and baseline: half a pixel of subpixel offset is the difference between a
			// clean stem and a grey smear at these sizes.
			float       PenX      = std::round(Origin.X);
			const float BaselineY = std::round(Origin.Y + 7.0f * Unit);

			int Emitted = 0;
			for (const char Code : Primitive.Text)
			{
				if (Code == ' ')
				{
					PenX += Advance;
					continue;
				}
				EmitHudGlyph(Code, Unit, [&](float X0, float Y0, float X1, float Y1)
				{
					const float Px0 = PenX + X0;
					const float Py0 = BaselineY - Y0;
					const float Px1 = PenX + X1;
					const float Py1 = BaselineY - Y1;
					float Dx = Px1 - Px0;
					float Dy = Py1 - Py0;
					const float Length = std::sqrt(Dx * Dx + Dy * Dy);
					if (!(Length > 1.0e-4f))
					{
						return;
					}
					Dx /= Length;
					Dy /= Length;
					// Extend by half a stroke at both ends so consecutive segments share a solid joint
					// instead of leaving a notch at every vertex.
					const float MidX = (Px0 + Px1) * 0.5f;
					const float MidY = (Py0 + Py1) * 0.5f;
					FHudInstanceGpu Instance{};
					Instance.Rect    = FVec4{ MidX, MidY, Length * 0.5f + Half, Half };
					Instance.Color   = Primitive.Color;
					Instance.Params0 = FVec4{ Stroke, 0.0f, 0.0f, 1.0f };
					Instance.Params1 = FVec4{ 1.0f, Dx, Dy, 0.0f };
					Instance.Params2 = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
					if (Push(Instance))
					{
						++Emitted;
					}
				});
				PenX += Advance;
			}
			(void)Emitted;
			break;
		}
		}
	}
	LastHudInstanceCount = FrameHudInstances.size();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Stage dispatch
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::SetupPassesForStage(IRDGBuilder& RDG, const FFrameAdvance& Adv,
	ERenderFeatureStage InStage)
{
	if (!bResourcesReady && !EnsureGpuResources(*Render, *RHI))
	{
		return;
	}
	if (!bFeaturesRegistered || RHI == nullptr || Render == nullptr)
	{
		return;
	}

	switch (InStage)
	{
	case ERenderFeatureStage::Setup:
	{
		FrameCounter = static_cast<std::uint32_t>(Adv.Frame);
		if (!PrepareFrame(RDG, Adv))
		{
			return;
		}
		FTaskHandle SetupTask{};
		AddSetupPass(RDG, SetupTask);
		if (!bEnvBakeDone)
		{
			AddEnvBakePass(RDG, SetupTask);
		}
		// From the first frame on, material bakes must go through PCGMaterial's own Setup feature.
		bInFrameLoop = true;
		break;
	}
	case ERenderFeatureStage::Scene3D:
	{
		if (!bFrameReady)
		{
			return;
		}
		const FTaskHandle SetupTask = LastSetupTask;
		AddShadowPass(RDG, SetupTask);
		AddOpaquePass(RDG, SetupTask);
		AddSkyPass(RDG, SetupTask);
		AddVfxPass(RDG, SetupTask);
		AddViewModelPass(RDG, SetupTask);
		break;
	}
	case ERenderFeatureStage::PostProcess:
	{
		if (!bFrameReady)
		{
			return;
		}
		const FTaskHandle SetupTask = LastSetupTask;
		AddSsaoVolumePass(RDG, SetupTask);
		AddBloomPasses(RDG, SetupTask);
		AddToneMapPass(RDG, SetupTask);
		// The FINAL LDR image is what the present blit and `CaptureLdrFrameToRgba8` both read.
		RDG.SetPresentSource(FrameLdrHandle);
		break;
	}
	case ERenderFeatureStage::UI:
	{
		if (!bFrameReady)
		{
			return;
		}
		AddHudPass(RDG, LastSetupTask);
		break;
	}
	}
}

bool FJimaoRenderModule::CaptureLdrFrameToRgba8(std::size_t Slot, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutRgba8.clear();

	if (RHI == nullptr || Render == nullptr || !bResourcesReady)
	{
		return false;
	}
	const FRHITextureHandle Texture = Render->GetRenderTargetTexture(KJimaoRTLdrOut, Slot);
	if (!Texture.IsValid())
	{
		return false;
	}
	// The RDG leaves the present source in `TransferSrc` every frame, which is exactly the layout
	// `ReadbackTexture` restores afterwards -- so a capture never perturbs the graph's own tracking.
	return RHI->ReadbackTexture(Texture, OutWidth, OutHeight, OutRgba8,
		ERHITextureState::TransferSrc);
}

bool FJimaoRenderModule::PrepareFrame(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	(void)Adv;

	FRHIExtent2D Extent = RDG.GetSwapchainExtent();
	if (Extent.Width == 0 || Extent.Height == 0)
	{
		Extent = (LastExtent.Width > 0) ? LastExtent : FRHIExtent2D{ 960, 540 };
	}
	LastExtent = Extent;
	LastFramePassCount = 0;
	bFrameReady        = false;
	BuildFrameStaging();

	// ── the four named persistent targets ────────────────────────────────────────────────
	{
		FRHITextureDesc Desc{};
		Desc.Width     = Extent.Width;
		Desc.Height    = Extent.Height;
		Desc.MipLevels = 1;
		Desc.Format    = ERHIFormat::R16G16B16A16_SFloat;
		Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled;
		Desc.DebugName = KJimaoRTHdrColor;
		if (!Render->CreateOrResizeRenderTarget(KJimaoRTHdrColor, Desc))
		{
			return false;
		}

		Desc.Format    = ERHIFormat::D32_SFloat;
		Desc.Usage     = ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Sampled;
		Desc.DebugName = KJimaoRTDepth;
		if (!Render->CreateOrResizeRenderTarget(KJimaoRTDepth, Desc))
		{
			return false;
		}

		Desc.Width     = ShadowMapSize;
		Desc.Height    = ShadowMapSize;
		Desc.DebugName = KJimaoRTShadow;
		if (!Render->CreateOrResizeRenderTarget(KJimaoRTShadow, Desc))
		{
			return false;
		}

		Desc.Width     = Extent.Width;
		Desc.Height    = Extent.Height;
		// AN sRGB TARGET, not `UNorm`.
		//
		// The tone mapper writes LINEAR colour (`jiSaturate3(mapped)`), and the present blit converts
		// the target into the swapchain's `B8G8R8A8_SRGB` format -- so on a `UNorm` target the value
		// spends its whole life in 8-bit LINEAR: the dark half of a night scene is crushed into a
		// handful of codes and then gamma-lifted on present, which reads as a flat, milky, blue-washed
		// picture. Storing into `R8G8B8A8_SRGB` lets the HARDWARE do linear -> sRGB on write (the
		// precision lands where the eye needs it), makes the present blit an exact SRGB -> SRGB copy,
		// and makes a read-back capture byte-identical to what the player sees.
		Desc.Format    = ERHIFormat::R8G8B8A8_SRGB;
		Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
			| ERHITextureUsage::TransferSrc;
		Desc.DebugName = KJimaoRTLdrOut;
		if (!Render->CreateOrResizeRenderTarget(KJimaoRTLdrOut, Desc))
		{
			return false;
		}
	}

	FrameHdrHandle     = RDG.ImportRenderTarget(KJimaoRTHdrColor);
	FrameDepthHandle   = RDG.ImportRenderTarget(KJimaoRTDepth);
	FrameShadowHandle  = RDG.ImportRenderTarget(KJimaoRTShadow);
	FrameLdrHandle     = RDG.ImportRenderTarget(KJimaoRTLdrOut);

	// The sky probe is plugin-owned, so it is imported as an EXTERNAL texture (the RDG still derives
	// every barrier for it, exactly like for a named target).
	FRHITextureDesc EnvDesc{};
	EnvDesc.Width     = 256;
	EnvDesc.Height    = 128;
	EnvDesc.MipLevels = 1;
	EnvDesc.Format    = ERHIFormat::R16G16B16A16_SFloat;
	EnvDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::Storage
		| ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst;
	FrameEnvHandle = RDG.ImportExternalTexture("JimaoSkyProbe", EnvTexture, EnvDesc,
		bEnvBakeDone ? ERHITextureState::ShaderRead : ERHITextureState::Undefined);

	bFrameReady = FrameHdrHandle.IsValid() && FrameDepthHandle.IsValid() && FrameShadowHandle.IsValid()
		&& FrameLdrHandle.IsValid() && FrameEnvHandle.IsValid();
	return bFrameReady;
}

} // namespace Maho::JimaoRender

/// The four plugins this DLL cannot come up without. `Render`/`RHI` are the mechanism it builds on,
/// the three PCG plugins are the content factories it asks for meshes / materials / textures. Every one
/// of them is resolved through `GetService<T>()`, never through a `.lib`, so this list is a START ORDER
/// requirement and not a link dependency.
static constexpr const char* KJimaoRenderDependencies[] = { "Render", "RHI", "PCGGeom", "PCGMaterial",
	"PCGTex2D", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::JimaoRender::FJimaoRenderModule, "JimaoRender", KJimaoRenderDependencies)
