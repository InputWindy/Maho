/// @file
/// @brief Anonymous `Atmosphere.dll`: the Bruneton / Hillaire multiple-scattering sky LUTs, the analytic
///        exponential height fog, the native `Texture3D` Froxel volume fog and the 4-cascade texel-snapped
///        PSSM sun CSM.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** `ComputeTransmittanceCpu`, `ComputeHeightFogCpu`,
///     `EvaluateHenyeyGreensteinCpu`, `ComputeFroxelSliceDistanceCpu` and `ComputeCsmCascades` are pure
///     value math, so a cook / server / headless process installs this DLL and grades the whole lighting
///     rig with no `IRHI` at all.
///   - **The GPU half is explicit recording, not a hidden frame hook.** `UpdatePrecomputedLuts` and
///     `RenderFroxelVolume` record into the CALLER's command list. The `Setup`-stage feature
///     (`Atmosphere.Frame`) is a thin adapter over the SAME record functions, so the frame-graph path and
///     the explicit path cannot drift -- which is exactly the `SurfaceCache.Relight` contract.
///   - **The sky is baked only when it must be.** `SetParams` marks the LUTs dirty; a `BuildFrame` with
///     an unchanged sun records nothing. A static-sun frame therefore costs zero dispatches.
///   - **Nothing on this path ever blocks.** The uniform rings are `CpuToGpu` (a `memcpy`), every texture
///     is written by a compute dispatch and consumed by a barrier, and the one blocking upload in the
///     whole module is the 1x1 white fallback created at `Initialize`.
///   - **Zero leaked GPU handles.** Every texture and buffer is created in `Initialize` and destroyed in
///     `ReleaseGpuResources` (idempotent, callable from either the feature's teardown or `Shutdown`). The
///     pipelines come out of the RENDERER's PSO cache, so they are cleared here and released there.
#include "AtmosphereMath.h"
#include "AtmosphereShaders.h"

#include <Atmosphere/IAtmosphere.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace
{

/// @brief How many `CpuToGpu` uniform slots each parameter ring owns.
///
/// A ring (not one buffer) because a frame in flight still reads the bytes it was handed: the GPU sees the
/// block at submit time, so a shallow ring would let the next frame's `memcpy` rewrite a block the
/// previous frame is still consuming.
constexpr std::size_t KAtmosphereParamSlots = 8;

/// @brief The byte size of one LUT uniform block, rounded to a comfortable UBO alignment.
constexpr std::uint64_t KLutBlockBytes = 128u;

/// @brief The byte size of one frame uniform block.
constexpr std::uint64_t KFrameBlockBytes = 640u;

/// @brief How many distinct colour / depth format pairs the lazy graphics pipelines cache.
constexpr std::size_t KAtmospherePipelineVariants = 4;

/// @brief One lazily created fullscreen graphics pipeline keyed by its attachment formats.
struct FFullscreenPipeline
{
	Maho::ERHIFormat         ColorFormat = Maho::ERHIFormat::Unknown;
	Maho::ERHIFormat         DepthFormat = Maho::ERHIFormat::Unknown;
	Maho::FRHIPipelineHandle Pipeline{};
};

class FAtmosphereModule;

/// @brief The `Setup`-stage adapter: the LUT bake, the Froxel volume and the sky draw.
///
/// `Setup` is load-bearing rather than cosmetic: it runs before every `Scene3D` feature, so the LUTs this
/// frame re-baked and the sky this frame drew are already there when a geometry pass samples them.
class FAtmosphereFrameFeature final : public Maho::IRenderFeature
{
public:
	explicit FAtmosphereFrameFeature(FAtmosphereModule& InOwner) noexcept;

	[[nodiscard]] std::string_view GetName() const noexcept override { return "Atmosphere.Frame"; }

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::Setup;
	}

	bool InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI) override;
	void ReleaseResources(Maho::IRHI& RHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FAtmosphereModule& Owner;
};

/// @brief The `PostProcess`-stage adapter: `Atmosphere.ApplyFog` over the shaded scene.
class FAtmosphereFogFeature final : public Maho::IRenderFeature
{
public:
	explicit FAtmosphereFogFeature(FAtmosphereModule& InOwner) noexcept;

	[[nodiscard]] std::string_view GetName() const noexcept override { return "Atmosphere.PostFog"; }

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::PostProcess;
	}

	bool InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI) override;
	void ReleaseResources(Maho::IRHI& RHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FAtmosphereModule& Owner;
};

/// @brief The anonymous `Atmosphere` module: `IModule` lifecycle plus the whole service.
class FAtmosphereModule final
	: public Maho::IModule
	, public Maho::IAtmosphereService
{
public:
	FAtmosphereModule();
	~FAtmosphereModule() override;

	FAtmosphereModule(const FAtmosphereModule&)            = delete;
	FAtmosphereModule& operator=(const FAtmosphereModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── The CPU reference half ────────────────────────────────────────────────────────────────
	[[nodiscard]] Maho::FVec3 ComputeTransmittanceCpu(const Maho::FAtmosphereParams& Params,
		float AltitudeKm, float CosZenith) const override;
	[[nodiscard]] float EvaluateHenyeyGreensteinCpu(float CosTheta, float G) const override;
	[[nodiscard]] Maho::FHeightFogSample ComputeHeightFogCpu(const Maho::FHeightFogParams& Fog,
		Maho::FVec3 Eye, Maho::FVec3 WorldPos) const override;
	[[nodiscard]] float ComputeFroxelSliceDistanceCpu(const Maho::FFroxelFogConfig& Config,
		float Slice) const override;
	[[nodiscard]] bool ComputeCsmCascades(const Maho::FMat4& CameraView, float FovYRadians,
		float Aspect, float NearZ, float FarZ, Maho::FVec3 SunDirection, const Maho::FCsmConfig& Config,
		std::span<Maho::FCsmCascadeData> OutCascades) const override;

	// ── The GPU half ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool Initialize(const Maho::FAtmosphereConfig& InConfig) override;
	void               Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	void SetParams(const Maho::FAtmosphereParams& InParams) override
	{
		Params    = InParams;
		bLutDirty = true;
	}
	[[nodiscard]] Maho::FAtmosphereParams GetParams() const noexcept override
	{
		return Params;
	}

	void SetHeightFogParams(const Maho::FHeightFogParams& InFog) override
	{
		Fog = InFog;
	}
	[[nodiscard]] Maho::FHeightFogParams GetHeightFogParams() const noexcept override
	{
		return Fog;
	}

	[[nodiscard]] bool UpdatePrecomputedLuts(Maho::IRHI& Rhi, Maho::IRHICommandList& List) override;
	[[nodiscard]] bool RenderFroxelVolume(const Maho::FAtmosphereFrameDesc& Frame, Maho::IRHI& Rhi,
		Maho::IRHICommandList& List) override;

	[[nodiscard]] Maho::FAtmospherePassState GetSkyPassState() const noexcept override
	{
		return SkyPassState;
	}

	[[nodiscard]] bool RecordSkyPass(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
		const Maho::FAtmosphereSkyPassDesc& Desc) override;
	[[nodiscard]] bool RecordApplyFog(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
		const Maho::FAtmosphereFogPassDesc& Desc) override;
	[[nodiscard]] bool BuildGpuFrame(const Maho::FAtmosphereFrameDesc& Desc,
		Maho::FAtmosphereGpuFrame& OutFrame) const override;

	/// @brief The camera / sun / cascade state the frame-graph path uses (the host sets it per frame).
	void SetFrameDesc(const Maho::FAtmosphereFrameDesc& Frame) override
	{
		CurrentFrame = Frame;
		bFrameValid  = true;
	}

	[[nodiscard]] Maho::FRHITextureHandle GetTransmittanceLut() const noexcept override
	{
		return TransmittanceLut;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetMultiScatteringLut() const noexcept override
	{
		return MultiScatteringLut;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetSkyViewLut() const noexcept override
	{
		return SkyViewLut;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetFroxelScatterExtinction() const noexcept override
	{
		return FroxelScatter;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetFroxelIntegrated() const noexcept override
	{
		return FroxelIntegrated;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetShadowFallback() const noexcept override
	{
		return ShadowFallback;
	}
	[[nodiscard]] Maho::FAtmosphereStats GetStats() const noexcept override
	{
		return Stats;
	}
	[[nodiscard]] Maho::FAtmosphereConfig GetConfig() const noexcept override
	{
		return Config;
	}

	/// @brief The SAME teardown the features perform; idempotent and safe at any time.
	void ReleaseGpuResources(Maho::IRHI& Rhi);

	/// @brief Records the three LUT bakers into one command list (the feature's pass bodies).
	void RecordTransmittanceDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block);
	void RecordMultiScatteringDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHITextureHandle SampledTransmittance);
	void RecordSkyViewDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHITextureHandle SampledTransmittance, Maho::FRHITextureHandle SampledMultiScattering);
	void RecordFroxelScatterDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHITextureHandle SampledShadow);
	void RecordFroxelIntegrateDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHITextureHandle SampledScatter);

	/// @brief The feature's `Setup` contribution (`Atmosphere.Precompute` + `Atmosphere.SkyPass`).
	void SetupFramePasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv);

	/// @brief The `PostProcess` feature's contribution (`Atmosphere.ApplyFog`).
	void SetupFogPass(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv);

private:
	/// @brief Clamps `Config` into every documented hardware / format bound.
	void NormalizeConfig(const Maho::FAtmosphereConfig& InConfig);

	/// @brief Re-probes `GetRHI()` / `GetRenderService()` and registers the features when one appears.
	void RebindOptionalServices();

	/// @brief Creates (or re-creates) every texture, uniform ring and compute pipeline.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief The descriptor of one LUT texture.
	[[nodiscard]] Maho::FRHITextureDesc MakeLutDesc(std::uint32_t Width, std::uint32_t Height,
		const char* DebugName) const noexcept;

	/// @brief The descriptor of one Froxel volume.
	[[nodiscard]] Maho::FRHITextureDesc MakeFroxelDesc(const char* DebugName) const noexcept;

	/// @brief The descriptor of the CSM shadow atlas a frame may supply (`2x2` tiles, `R8_UNorm`).
	[[nodiscard]] Maho::FRHITextureDesc MakeShadowAtlasDesc() const noexcept;

	/// @brief Fills `OutUniforms` from the current physical parameters.
	void FillLutUniforms(Maho::FAtmosphereLutUniforms& OutUniforms) const noexcept;

	/// @brief Uploads `Block` into the LUT ring and returns the slot it landed in.
	[[nodiscard]] Maho::FRHIBufferHandle AcquireLutBlock();
	[[nodiscard]] Maho::FRHIBufferHandle AcquireFrameBlock();

	/// @brief Lazily creates the fullscreen graphics pipeline for `(Color, Depth, FragmentBody)`.
	[[nodiscard]] Maho::FRHIPipelineHandle EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline> Cache, Maho::ERHIFormat ColorFormat, Maho::ERHIFormat DepthFormat,
		bool bSkyShader, const char* DebugName);

	/// @brief Uploads `Frame`'s uniform block and returns the buffer it lives in.
	[[nodiscard]] Maho::FRHIBufferHandle UploadFrameBlock(const Maho::FAtmosphereFrameDesc& Frame);

	/// @brief The `1x1` white shadow fallback (so the scatter pipeline always has a real descriptor).
	[[nodiscard]] bool EnsureShadowFallback(Maho::IRHI& Rhi);

	/// @brief Records the sky pass for the frame-graph path (assumes the caller owns the scope).
	void RecordSkyDraw(Maho::IRHICommandList& List, Maho::FRHIPipelineHandle Pipeline,
		Maho::FRHIBufferHandle Block, std::uint32_t Width, std::uint32_t Height);

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	Maho::IRHI*          RHI    = nullptr;
	Maho::IRenderService* Render = nullptr;
	Maho::FAtmosphereConfig Config{};
	bool                    bInitialized      = false;
	bool                    bFrameRegistered  = false;
	bool                    bFogRegistered    = false;
	bool                    bLutDirty         = true;
	bool                    bFrameValid       = false;

	Maho::FAtmosphereParams Params{};
	Maho::FHeightFogParams  Fog{};

	Maho::FRHITextureHandle TransmittanceLut{};
	Maho::FRHITextureHandle MultiScatteringLut{};
	Maho::FRHITextureHandle SkyViewLut{};
	Maho::FRHITextureHandle FroxelScatter{};
	Maho::FRHITextureHandle FroxelIntegrated{};
	Maho::FRHITextureHandle ShadowFallback{};

	std::vector<Maho::FRHIBufferHandle> LutBlocks;
	std::vector<Maho::FRHIBufferHandle> FrameBlocks;
	std::size_t                         LutCursor   = 0;
	std::size_t                         FrameCursor = 0;

	Maho::FRHIComputePipelineHandle TransmittancePipeline{};
	Maho::FRHIComputePipelineHandle MultiScatteringPipeline{};
	Maho::FRHIComputePipelineHandle SkyViewPipeline{};
	Maho::FRHIComputePipelineHandle FroxelScatterPipeline{};
	Maho::FRHIComputePipelineHandle FroxelIntegratePipeline{};

	std::array<FFullscreenPipeline, KAtmospherePipelineVariants> SkyVariants{};
	std::array<FFullscreenPipeline, KAtmospherePipelineVariants> FogVariants{};

	/// @brief Honest layout tracking for the textures the CALLER's command list transitions.
	bool bTransmittanceShaderRead   = false;
	bool bMultiScatteringShaderRead = false;
	bool bSkyViewShaderRead         = false;
	bool bFroxelScatterShaderRead   = false;
	bool bFroxelIntegratedShaderRead = false;

	Maho::FAtmosphereStats     Stats{};
	Maho::FAtmospherePassState SkyPassState{};
	Maho::FAtmosphereFrameDesc CurrentFrame{};

	FAtmosphereFrameFeature FrameFeature;
	FAtmosphereFogFeature   FogFeature;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The feature adapters
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FAtmosphereFrameFeature::FAtmosphereFrameFeature(FAtmosphereModule& InOwner) noexcept
	: Owner(InOwner)
{
}

bool FAtmosphereFrameFeature::InitializeResources(Maho::IRenderService& Render, Maho::IRHI& Rhi)
{
	// The module owns every GPU object and creates them in `Initialize` (the host decides the grid and
	// the LUT extents), so the feature itself has nothing to allocate here.
	(void)Render;
	(void)Rhi;
	return true;
}

void FAtmosphereFrameFeature::ReleaseResources(Maho::IRHI& Rhi)
{
	// Idempotent: the renderer calls this BEFORE the device goes away, which is the only window in which
	// the LUTs and the Froxel volume can be destroyed without leaking a GPU handle.
	Owner.ReleaseGpuResources(Rhi);
}

void FAtmosphereFrameFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	Owner.SetupFramePasses(RDG, Adv);
}

FAtmosphereFogFeature::FAtmosphereFogFeature(FAtmosphereModule& InOwner) noexcept
	: Owner(InOwner)
{
}

bool FAtmosphereFogFeature::InitializeResources(Maho::IRenderService& Render, Maho::IRHI& Rhi)
{
	(void)Render;
	(void)Rhi;
	return true;
}

void FAtmosphereFogFeature::ReleaseResources(Maho::IRHI& Rhi)
{
	(void)Rhi; // the frame feature owns the release; both are idempotent
}

void FAtmosphereFogFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	Owner.SetupFogPass(RDG, Adv);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FAtmosphereModule::FAtmosphereModule()
	: FrameFeature(*this)
	, FogFeature(*this)
{
	LutBlocks.reserve(KAtmosphereParamSlots);
	FrameBlocks.reserve(KAtmosphereParamSlots);
	Params = Maho::FAtmosphereParams{};
	Fog    = Maho::FHeightFogParams{};
}

FAtmosphereModule::~FAtmosphereModule() = default;

bool FAtmosphereModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetAtmosphere() != nullptr)
	{
		MAHO_LOG_ERROR("Atmosphere", "an IAtmosphereService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a cook process installs this DLL and grades the whole CPU
	// reference surface (transmittance, fog, cascades) with no GPU at all.
	RebindOptionalServices();

	if (!Context.Services.Register<Maho::IAtmosphereService>(
			static_cast<Maho::IAtmosphereService*>(this)))
	{
		MAHO_LOG_ERROR("Atmosphere", "the IAtmosphereService slot was rejected by the service registry");
		return false;
	}

	MAHO_LOG_INFO("Atmosphere",
		"installed (Bruneton/Hillaire sky: Transmittance {:.0f}x{:.0f} + MultiScattering {:.0f}x{:.0f} + "
		"SkyView {:.0f}x{:.0f}; analytic height fog; 3D Froxel volume; 4-cascade texel-snapped CSM); "
		"features {}",
		static_cast<double>(Config.TransmittanceWidth), static_cast<double>(Config.TransmittanceHeight),
		static_cast<double>(Config.MultiScatteringWidth), static_cast<double>(Config.MultiScatteringHeight),
		static_cast<double>(Config.SkyViewWidth), static_cast<double>(Config.SkyViewHeight),
		(bFrameRegistered && bFogRegistered) ? "registered (Setup + PostProcess)" : "not registered (no renderer installed)");
	return true;
}

void FAtmosphereModule::RebindOptionalServices()
{
	if (RHI == nullptr)
	{
		RHI = Maho::GetRHI();
	}
	if (Render == nullptr)
	{
		Render = Maho::GetRenderService();
	}
	if (Render != nullptr)
	{
		if (!bFrameRegistered)
		{
			bFrameRegistered = Render->RegisterFeature(&FrameFeature);
			if (!bFrameRegistered)
			{
				MAHO_LOG_ERROR("Atmosphere", "RegisterFeature('{}') was rejected", FrameFeature.GetName());
			}
		}
		if (!bFogRegistered)
		{
			bFogRegistered = Render->RegisterFeature(&FogFeature);
			if (!bFogRegistered)
			{
				MAHO_LOG_ERROR("Atmosphere", "RegisterFeature('{}') was rejected", FogFeature.GetName());
			}
		}
	}
}

void FAtmosphereModule::Shutdown(Maho::FModuleContext& Context)
{
	// ORDER: the GPU objects, then the hosted feature registrations, then the service slot itself.
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}

	if (Maho::IRenderService* RenderService = Maho::GetRenderService())
	{
		if (bFrameRegistered)
		{
			(void)RenderService->UnregisterFeature(&FrameFeature);
		}
		if (bFogRegistered)
		{
			(void)RenderService->UnregisterFeature(&FogFeature);
		}
	}
	bFrameRegistered = false;
	bFogRegistered   = false;

	(void)Context.Services.Unregister<Maho::IAtmosphereService>(
		static_cast<Maho::IAtmosphereService*>(this));
	MAHO_LOG_INFO("Atmosphere", "shut down (every LUT, volume and uniform ring released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU reference half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

Maho::FVec3 FAtmosphereModule::ComputeTransmittanceCpu(const Maho::FAtmosphereParams& InParams,
	float AltitudeKm, float CosZenith) const
{
	return Maho::AtmosphereDetail::ComputeTransmittance(InParams, AltitudeKm, CosZenith);
}

float FAtmosphereModule::EvaluateHenyeyGreensteinCpu(float CosTheta, float G) const
{
	return Maho::AtmosphereDetail::HenyeyGreenstein(CosTheta, G);
}

Maho::FHeightFogSample FAtmosphereModule::ComputeHeightFogCpu(const Maho::FHeightFogParams& InFog,
	Maho::FVec3 Eye, Maho::FVec3 WorldPos) const
{
	return Maho::AtmosphereDetail::ComputeHeightFog(InFog, Eye, WorldPos);
}

float FAtmosphereModule::ComputeFroxelSliceDistanceCpu(const Maho::FFroxelFogConfig& InConfig,
	float Slice) const
{
	return Maho::AtmosphereDetail::FroxelSliceDistance(InConfig, Slice);
}

bool FAtmosphereModule::ComputeCsmCascades(const Maho::FMat4& CameraView, float FovYRadians,
	float Aspect, float NearZ, float FarZ, Maho::FVec3 SunDirection, const Maho::FCsmConfig& InConfig,
	std::span<Maho::FCsmCascadeData> OutCascades) const
{
	return Maho::AtmosphereDetail::ComputeCsmCascades(CameraView, FovYRadians, Aspect, NearZ, FarZ,
		SunDirection, InConfig, OutCascades);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FAtmosphereModule::NormalizeConfig(const Maho::FAtmosphereConfig& InConfig)
{
	Config = InConfig;
	Config.TransmittanceWidth  = (std::max)(64u, (std::min)(InConfig.TransmittanceWidth, 1024u));
	Config.TransmittanceHeight = (std::max)(16u, (std::min)(InConfig.TransmittanceHeight, 256u));
	Config.MultiScatteringWidth  = (std::max)(8u, (std::min)(InConfig.MultiScatteringWidth, 128u));
	Config.MultiScatteringHeight = (std::max)(8u, (std::min)(InConfig.MultiScatteringHeight, 128u));
	Config.SkyViewWidth  = (std::max)(32u, (std::min)(InConfig.SkyViewWidth, 1024u));
	Config.SkyViewHeight = (std::max)(16u, (std::min)(InConfig.SkyViewHeight, 512u));

	Config.Froxel.GridWidth  = (std::max)(8u, (std::min)(InConfig.Froxel.GridWidth, 256u));
	Config.Froxel.GridHeight = (std::max)(8u, (std::min)(InConfig.Froxel.GridHeight, 256u));
	Config.Froxel.GridDepth  = (std::max)(8u, (std::min)(InConfig.Froxel.GridDepth, 256u));
	Config.Froxel.NearMeters = (InConfig.Froxel.NearMeters > 1.0e-3f)
		? (std::min)(InConfig.Froxel.NearMeters, 100.0f)
		: 0.5f;
	Config.Froxel.FarMeters = (InConfig.Froxel.FarMeters > Config.Froxel.NearMeters * 1.01f)
		? (std::min)(InConfig.Froxel.FarMeters, 100000.0f)
		: (Config.Froxel.NearMeters * 1000.0f);

	Config.Csm.CascadeCount = (std::max)(1u, (std::min)(InConfig.Csm.CascadeCount, Maho::KCsmMaxCascades));
	Config.Csm.ShadowMapResolution = (std::max)(64u, (std::min)(InConfig.Csm.ShadowMapResolution, 4096u));
	Config.Csm.SplitLambda = (std::max)(0.0f, (std::min)(InConfig.Csm.SplitLambda, 1.0f));
	Config.Csm.MaxShadowDistance = (std::max)(1.0f, (std::min)(InConfig.Csm.MaxShadowDistance, 100000.0f));
	Config.Csm.FadeFraction = (std::max)(0.0f, (std::min)(InConfig.Csm.FadeFraction, 0.5f));

	Params = InConfig.Params;
	Fog    = InConfig.Fog;
}

Maho::FRHITextureDesc FAtmosphereModule::MakeLutDesc(std::uint32_t Width, std::uint32_t Height,
	const char* DebugName) const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Width;
	Desc.Height    = Height;
	Desc.MipLevels = 1;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst;
	Desc.Dimension = Maho::ERHITextureDimension::Texture2D;
	Desc.DebugName = DebugName;
	return Desc;
}

Maho::FRHITextureDesc FAtmosphereModule::MakeFroxelDesc(const char* DebugName) const noexcept
{
	Maho::FRHITextureDesc Desc = MakeLutDesc(Config.Froxel.GridWidth, Config.Froxel.GridHeight, DebugName);
	Desc.Depth     = Config.Froxel.GridDepth;
	Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
	return Desc;
}

Maho::FRHITextureDesc FAtmosphereModule::MakeShadowAtlasDesc() const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.Csm.ShadowMapResolution * 2u; // a 2x2 tile atlas
	Desc.Height    = Config.Csm.ShadowMapResolution * 2u;
	Desc.MipLevels = 1;
	Desc.Format    = Maho::ERHIFormat::R8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::DepthStencilAttachment;
	Desc.DebugName = "Atmosphere.ShadowAtlas";
	return Desc;
}

bool FAtmosphereModule::EnsureGpuResources()
{
	if (RHI == nullptr || Render == nullptr)
	{
		return false;
	}

	if (!TransmittanceLut.IsValid())
	{
		TransmittanceLut = RHI->CreateTexture(MakeLutDesc(Config.TransmittanceWidth,
			Config.TransmittanceHeight, "Atmosphere.TransmittanceLUT"));
		if (!TransmittanceLut.IsValid())
		{
			MAHO_LOG_ERROR("Atmosphere", "the transmittance LUT creation failed");
			return false;
		}
	}
	if (!MultiScatteringLut.IsValid())
	{
		MultiScatteringLut = RHI->CreateTexture(MakeLutDesc(Config.MultiScatteringWidth,
			Config.MultiScatteringHeight, "Atmosphere.MultiScatteringLUT"));
		if (!MultiScatteringLut.IsValid())
		{
			MAHO_LOG_ERROR("Atmosphere", "the multi-scattering LUT creation failed");
			return false;
		}
	}
	if (!SkyViewLut.IsValid())
	{
		SkyViewLut = RHI->CreateTexture(MakeLutDesc(Config.SkyViewWidth, Config.SkyViewHeight,
			"Atmosphere.SkyViewLUT"));
		if (!SkyViewLut.IsValid())
		{
			MAHO_LOG_ERROR("Atmosphere", "the sky-view LUT creation failed");
			return false;
		}
	}
	if (Config.Froxel.bEnable)
	{
		if (!FroxelScatter.IsValid())
		{
			FroxelScatter = RHI->CreateTexture(MakeFroxelDesc("Atmosphere.FroxelScatterExtinction"));
			if (!FroxelScatter.IsValid())
			{
				MAHO_LOG_ERROR("Atmosphere", "the Froxel scatter volume creation failed");
				return false;
			}
		}
		if (!FroxelIntegrated.IsValid())
		{
			FroxelIntegrated = RHI->CreateTexture(MakeFroxelDesc("Atmosphere.FroxelIntegrated"));
			if (!FroxelIntegrated.IsValid())
			{
				MAHO_LOG_ERROR("Atmosphere", "the Froxel integrated volume creation failed");
				return false;
			}
		}
	}

	if (LutBlocks.empty())
	{
		for (std::size_t Slot = 0; Slot < KAtmosphereParamSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KLutBlockBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "Atmosphere.LutBlock";
			LutBlocks.push_back(RHI->CreateBuffer(Desc));
			if (!LutBlocks.back().IsValid())
			{
				MAHO_LOG_ERROR("Atmosphere", "LUT uniform slot {} creation failed", Slot);
				return false;
			}
		}
	}
	if (FrameBlocks.empty())
	{
		for (std::size_t Slot = 0; Slot < KAtmosphereParamSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KFrameBlockBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "Atmosphere.FrameBlock";
			FrameBlocks.push_back(RHI->CreateBuffer(Desc));
			if (!FrameBlocks.back().IsValid())
			{
				MAHO_LOG_ERROR("Atmosphere", "frame uniform slot {} creation failed", Slot);
				return false;
			}
		}
	}

	// ── The five compute kernels (the plugin's OWN GLSL through the renderer's bridge) ─────────────
	const auto Compile = [this](const std::string& Source, const char* DebugName,
								std::uint32_t SampledCount, std::uint32_t StorageImageCount)
		-> Maho::FRHIComputePipelineHandle
	{
		std::vector<std::uint32_t> Spirv;
		if (!Render->CompileGlslStageToSpirv(Source, Maho::EShaderStageType::Compute, Spirv)
			|| Spirv.empty())
		{
			MAHO_LOG_ERROR("Atmosphere", "the {} kernel failed to compile", DebugName);
			return {};
		}
		Maho::FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv               = Spirv;
		Desc.PushConstantBytes          = 0;
		Desc.UniformBindingCount        = 1;
		Desc.SampledTextureBindingCount = SampledCount;
		Desc.StorageImageBindingCount   = StorageImageCount;
		Desc.DebugName                  = DebugName;
		const Maho::FRHIComputePipelineHandle Pipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!Pipeline.IsValid())
		{
			MAHO_LOG_ERROR("Atmosphere", "the {} pipeline creation failed", DebugName);
		}
		return Pipeline;
	};

	if (!TransmittancePipeline.IsValid())
	{
		TransmittancePipeline = Compile(Maho::AtmosphereShaders::BuildTransmittanceSource(),
			"Atmosphere.TransmittanceLUT", 0u, 1u);
		if (!TransmittancePipeline.IsValid())
		{
			return false;
		}
	}
	if (!MultiScatteringPipeline.IsValid())
	{
		MultiScatteringPipeline = Compile(Maho::AtmosphereShaders::BuildMultiScatteringSource(),
			"Atmosphere.MultiScatteringLUT", 1u, 1u);
		if (!MultiScatteringPipeline.IsValid())
		{
			return false;
		}
	}
	if (!SkyViewPipeline.IsValid())
	{
		SkyViewPipeline = Compile(Maho::AtmosphereShaders::BuildSkyViewSource(),
			"Atmosphere.SkyViewLUT", 2u, 1u);
		if (!SkyViewPipeline.IsValid())
		{
			return false;
		}
	}
	if (Config.Froxel.bEnable)
	{
		if (!FroxelScatterPipeline.IsValid())
		{
			FroxelScatterPipeline = Compile(Maho::AtmosphereShaders::BuildFroxelScatterSource(),
				"Atmosphere.FroxelScatter", 1u, 1u);
			if (!FroxelScatterPipeline.IsValid())
			{
				return false;
			}
		}
		if (!FroxelIntegratePipeline.IsValid())
		{
			FroxelIntegratePipeline = Compile(Maho::AtmosphereShaders::BuildFroxelIntegrateSource(),
				"Atmosphere.FroxelIntegrated", 1u, 1u);
			if (!FroxelIntegratePipeline.IsValid())
			{
				return false;
			}
		}
	}

	if (Config.Froxel.bEnable && !EnsureShadowFallback(*RHI))
	{
		return false;
	}

	return true;
}

bool FAtmosphereModule::EnsureShadowFallback(Maho::IRHI& Rhi)
{
	if (ShadowFallback.IsValid())
	{
		return true;
	}
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = 1;
	Desc.Height    = 1;
	Desc.MipLevels = 1;
	Desc.Format    = Maho::ERHIFormat::R8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "Atmosphere.ShadowFallback";
	ShadowFallback = Rhi.CreateTexture(Desc);
	if (!ShadowFallback.IsValid())
	{
		MAHO_LOG_ERROR("Atmosphere", "the 1x1 shadow fallback creation failed");
		return false;
	}
	// ONE blocking upload, at Initialize only: the fallback means "fully lit", so every Froxel column is
	// in the sun and the descriptor the scatter pipeline binds is never a null image.
	const std::byte       White{ static_cast<std::byte>(0xFF) };
	const std::span<const std::byte> Pixel(&White, 1);
	if (!Rhi.UploadTexture(ShadowFallback, Pixel, {}, Maho::ERHITextureState::ShaderRead))
	{
		MAHO_LOG_ERROR("Atmosphere", "the 1x1 shadow fallback upload failed");
		return false;
	}
	return true;
}

bool FAtmosphereModule::Initialize(const Maho::FAtmosphereConfig& InConfig)
{
	if (bInitialized)
	{
		return true;
	}
	// The host creates its DEVICE after the module batch is installed, so this is where an `IRHI` /
	// `IRenderService` that appeared in the meantime is picked up.
	RebindOptionalServices();
	if (RHI == nullptr || Render == nullptr)
	{
		MAHO_LOG_ERROR("Atmosphere",
			"Initialize needs an IRHI and an IRenderService (the CPU reference needs neither)");
		return false;
	}

	NormalizeConfig(InConfig);
	bLutDirty = true;
	bFrameValid = false;
	Stats = Maho::FAtmosphereStats{};
	LutCursor   = 0;
	FrameCursor = 0;
	bTransmittanceShaderRead   = false;
	bMultiScatteringShaderRead = false;
	bSkyViewShaderRead         = false;
	bFroxelScatterShaderRead   = false;
	bFroxelIntegratedShaderRead = false;

	if (!EnsureGpuResources())
	{
		ReleaseGpuResources(*RHI);
		return false;
	}

	// The Reverse-Z contract this plugin's sky pass obeys, reported rather than promised.
	SkyPassState.bHasSkyPass    = true;
	SkyPassState.bDepthTest     = true;
	SkyPassState.bDepthWrite    = false;
	SkyPassState.DepthCompareOp = Maho::ERHICompareOp::GreaterOrEqual;
	SkyPassState.SkyClipZ       = 0.0f;
	SkyPassState.DepthState     = Maho::ERHITextureState::DepthStencilAttachment;

	Stats.FroxelVoxelCount = Config.Froxel.GridWidth * Config.Froxel.GridHeight * Config.Froxel.GridDepth;
	Stats.FroxelSliceCount = Config.Froxel.GridDepth;
	bInitialized = true;

	MAHO_LOG_INFO("Atmosphere",
		"GPU initialized: Transmittance {}x{}, MultiScattering {}x{} ({} directions), SkyView {}x{}, "
		"Froxel {}x{}x{} ({} voxels), {} cascade(s) at {}",
		Config.TransmittanceWidth, Config.TransmittanceHeight, Config.MultiScatteringWidth,
		Config.MultiScatteringHeight, Maho::KAtmosphereMultiScatteringDirections, Config.SkyViewWidth,
		Config.SkyViewHeight, Config.Froxel.GridWidth, Config.Froxel.GridHeight, Config.Froxel.GridDepth,
		Stats.FroxelVoxelCount, Config.Csm.CascadeCount, Config.Csm.ShadowMapResolution);
	return true;
}

void FAtmosphereModule::Shutdown()
{
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	bInitialized = false;
}

bool FAtmosphereModule::IsInitialized() const noexcept
{
	return bInitialized;
}

void FAtmosphereModule::ReleaseGpuResources(Maho::IRHI& Rhi)
{
	// IDEMPOTENT: every handle is checked, destroyed once and cleared, so the features' `ReleaseResources`
	// and this module's `Shutdown` can both call it in either order.
	if (TransmittanceLut.IsValid())
	{
		Rhi.DestroyTexture(TransmittanceLut);
	}
	TransmittanceLut = {};
	if (MultiScatteringLut.IsValid())
	{
		Rhi.DestroyTexture(MultiScatteringLut);
	}
	MultiScatteringLut = {};
	if (SkyViewLut.IsValid())
	{
		Rhi.DestroyTexture(SkyViewLut);
	}
	SkyViewLut = {};
	if (FroxelScatter.IsValid())
	{
		Rhi.DestroyTexture(FroxelScatter);
	}
	FroxelScatter = {};
	if (FroxelIntegrated.IsValid())
	{
		Rhi.DestroyTexture(FroxelIntegrated);
	}
	FroxelIntegrated = {};
	if (ShadowFallback.IsValid())
	{
		Rhi.DestroyTexture(ShadowFallback);
	}
	ShadowFallback = {};

	for (Maho::FRHIBufferHandle& Block : LutBlocks)
	{
		if (Block.IsValid())
		{
			Rhi.DestroyBuffer(Block);
		}
		Block = {};
	}
	LutBlocks.clear();
	for (Maho::FRHIBufferHandle& Block : FrameBlocks)
	{
		if (Block.IsValid())
		{
			Rhi.DestroyBuffer(Block);
		}
		Block = {};
	}
	FrameBlocks.clear();

	// The compute / graphics pipelines came out of the RENDERER's PSO cache
	// (`GetOrCreate*Pipeline`), so they are NOT destroyed here: the renderer owns them and releases them in
	// its own shutdown. Clearing the handles keeps this module from binding a stale one.
	TransmittancePipeline    = {};
	MultiScatteringPipeline  = {};
	SkyViewPipeline          = {};
	FroxelScatterPipeline    = {};
	FroxelIntegratePipeline  = {};
	for (FFullscreenPipeline& Variant : SkyVariants)
	{
		Variant = FFullscreenPipeline{};
	}
	for (FFullscreenPipeline& Variant : FogVariants)
	{
		Variant = FFullscreenPipeline{};
	}

	Stats = Maho::FAtmosphereStats{};
	SkyPassState = Maho::FAtmospherePassState{};
	LutCursor    = 0;
	FrameCursor  = 0;
	bTransmittanceShaderRead    = false;
	bMultiScatteringShaderRead  = false;
	bSkyViewShaderRead          = false;
	bFroxelScatterShaderRead    = false;
	bFroxelIntegratedShaderRead = false;
	bLutDirty    = true;
	bFrameValid  = false;
	bInitialized = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Uniform blocks
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FAtmosphereModule::FillLutUniforms(Maho::FAtmosphereLutUniforms& OutUniforms) const noexcept
{
	Maho::FVec3 Sun = Params.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 0.5f))
	{
		Sun = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	}
	OutUniforms.RayleighScattering = Maho::FVec4{ Params.RayleighScattering, (std::max)(
		Params.RayleighScaleHeightKm, 0.05f) };
	OutUniforms.Mie = Maho::FVec4{ (std::max)(Params.MieScattering, 0.0f),
		(std::max)(Params.MieExtinction, (std::max)(Params.MieScattering, 0.0f)),
		(std::max)(-0.99f, (std::min)(Params.MieAnisotropyG, 0.99f)),
		(std::max)(Params.MieScaleHeightKm, 0.05f) };
	OutUniforms.OzoneAbsorption = Maho::FVec4{ Params.OzoneAbsorption, 0.0f };
	OutUniforms.SunDirection    = Maho::FVec4{ Sun, (std::max)(Params.SunAngularRadiusRad, 0.0f) };
	OutUniforms.Geometry        = Maho::FVec4{ (std::max)(Params.PlanetRadiusKm, 1.0f),
		(std::max)(Params.AtmosphereRadiusKm, Params.PlanetRadiusKm + 1.0f),
		(std::max)(Params.CameraAltitudeKm, 0.0f), 0.2f };
	OutUniforms.SunIlluminance   = Maho::FVec4{ Params.SunIlluminance, 1.0f };
	OutUniforms.MultiScattering  = Maho::FVec4{
		static_cast<float>(Maho::KAtmosphereMultiScatteringDirections),
		static_cast<float>(Maho::KAtmosphereMultiScatteringDirections), 32.0f, 0.0f };
	(void)Params.GroundAlbedo;
}

Maho::FRHIBufferHandle FAtmosphereModule::AcquireLutBlock()
{
	if (LutBlocks.empty())
	{
		return {};
	}
	const Maho::FRHIBufferHandle Block = LutBlocks[LutCursor % LutBlocks.size()];
	++LutCursor;
	if (!Block.IsValid() || RHI == nullptr)
	{
		return {};
	}
	Maho::FAtmosphereLutUniforms Uniforms{};
	FillLutUniforms(Uniforms);
	if (!RHI->UploadBuffer(Block, std::as_bytes(std::span<const Maho::FAtmosphereLutUniforms>(
			&Uniforms, 1))))
	{
		MAHO_LOG_ERROR("Atmosphere", "the LUT uniform block upload failed");
		return {};
	}
	return Block;
}

Maho::FRHIBufferHandle FAtmosphereModule::AcquireFrameBlock()
{
	if (FrameBlocks.empty() || !bFrameValid)
	{
		return {};
	}
	const Maho::FRHIBufferHandle Block = FrameBlocks[FrameCursor % FrameBlocks.size()];
	++FrameCursor;
	if (!Block.IsValid() || RHI == nullptr)
	{
		return {};
	}
	Maho::FAtmosphereGpuFrame Frame{};
	if (!BuildGpuFrame(CurrentFrame, Frame))
	{
		return {};
	}
	if (!RHI->UploadBuffer(Block, std::as_bytes(std::span<const Maho::FAtmosphereGpuFrame>(&Frame, 1))))
	{
		MAHO_LOG_ERROR("Atmosphere", "the frame uniform block upload failed");
		return {};
	}
	return Block;
}

Maho::FRHIBufferHandle FAtmosphereModule::UploadFrameBlock(const Maho::FAtmosphereFrameDesc& FrameDesc)
{
	if (FrameBlocks.empty() || RHI == nullptr)
	{
		return {};
	}
	const Maho::FRHIBufferHandle Block = FrameBlocks[FrameCursor % FrameBlocks.size()];
	++FrameCursor;
	if (!Block.IsValid())
	{
		return {};
	}
	Maho::FAtmosphereGpuFrame Frame{};
	if (!BuildGpuFrame(FrameDesc, Frame))
	{
		return {};
	}
	if (!RHI->UploadBuffer(Block, std::as_bytes(std::span<const Maho::FAtmosphereGpuFrame>(&Frame, 1))))
	{
		MAHO_LOG_ERROR("Atmosphere", "the frame uniform block upload failed");
		return {};
	}
	return Block;
}

bool FAtmosphereModule::BuildGpuFrame(const Maho::FAtmosphereFrameDesc& Desc,
	Maho::FAtmosphereGpuFrame& OutFrame) const
{
	Maho::FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 0.5f))
	{
		Sun = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	}
	const float NearZ = (Desc.NearZ > 1.0e-4f) ? Desc.NearZ : 0.1f;
	const float FarZ  = (Desc.FarZ > NearZ + 1.0e-3f) ? Desc.FarZ : (NearZ + 1000.0f);
	const std::uint32_t Width  = (Desc.ViewportWidth  > 0u) ? Desc.ViewportWidth  : 1920u;
	const std::uint32_t Height = (Desc.ViewportHeight > 0u) ? Desc.ViewportHeight : 1080u;

	Maho::FHeightFogParams FogParams = Desc.Fog;
	FogParams.SunDirection = Sun;

	OutFrame = Maho::FAtmosphereGpuFrame{};
	OutFrame.ViewProj       = Desc.ViewProj;
	OutFrame.CameraPosition = Maho::FVec4{ Desc.CameraPosition, 1.0f };
	OutFrame.CameraRight    = Maho::FVec4{ Desc.CameraRight, (std::max)(Desc.TanHalfFovX, 1.0e-4f) };
	OutFrame.CameraUp       = Maho::FVec4{ Desc.CameraUp, (std::max)(Desc.TanHalfFovY, 1.0e-4f) };
	OutFrame.CameraForward  = Maho::FVec4{ Desc.CameraForward, 0.0f };
	OutFrame.SunDirection   = Maho::FVec4{ Sun, (std::max)(Params.SunAngularRadiusRad, 0.0f) };
	OutFrame.SunIlluminance = Maho::FVec4{ Desc.SunIlluminance, 1.0f };
	OutFrame.HeightFog      = Maho::FVec4{ (std::max)(FogParams.BaseDensity, 0.0f),
		(std::max)(FogParams.HeightFalloff, 0.0f), FogParams.ReferenceHeight,
		(std::max)(0.0f, (std::min)(FogParams.MaxOpacity, 1.0f)) };
	OutFrame.HeightFogColor = Maho::FVec4{ FogParams.InscatteringColor,
		(std::max)(FogParams.StartDistance, 0.0f) };
	OutFrame.DirectionalColor = Maho::FVec4{ FogParams.DirectionalInscatteringColor,
		(std::max)(FogParams.DirectionalInscatteringExponent, 1.0f) };
	OutFrame.FroxelParams = Maho::FVec4{ Config.Froxel.NearMeters, Config.Froxel.FarMeters,
		(std::max)(-0.99f, (std::min)(Desc.MieAnisotropyG, 0.99f)),
		(Config.Froxel.bEnable && FroxelIntegrated.IsValid()) ? 1.0f : 0.0f };
	OutFrame.FroxelGrid = Maho::FVec4{ static_cast<float>(Config.Froxel.GridWidth),
		static_cast<float>(Config.Froxel.GridHeight), static_cast<float>(Config.Froxel.GridDepth), 0.0f };
	OutFrame.CsmParams   = Maho::FVec4{ static_cast<float>(Desc.CascadeCount), 2.0f,
		static_cast<float>(Config.Csm.ShadowMapResolution), Config.Csm.FadeFraction };
	OutFrame.DepthParams = Maho::FVec4{ NearZ, FarZ, NearZ / FarZ, 0.0f };
	OutFrame.Viewport    = Maho::FVec4{ static_cast<float>(Width), static_cast<float>(Height),
		1.0f / static_cast<float>(Width), 1.0f / static_cast<float>(Height) };

	for (std::uint32_t Index = 0; Index < Maho::KCsmMaxCascades; ++Index)
	{
		OutFrame.CsmSplits[Index]   = Desc.Cascades[Index].SplitNearFar;
		OutFrame.CsmViewProj[Index] = Desc.Cascades[Index].LightViewProj;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The dispatches (bind + dispatch only: the caller owns the barriers)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FAtmosphereModule::RecordTransmittanceDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Block)
{
	if (!TransmittancePipeline.IsValid() || !Block.IsValid() || !TransmittanceLut.IsValid())
	{
		return;
	}
	List.BindComputePipeline(TransmittancePipeline);
	List.BindUniformBuffer(0, Block);
	List.BindStorageTexture(0, TransmittanceLut);
	const std::uint32_t GroupsX = (Config.TransmittanceWidth + 7u) / 8u;
	const std::uint32_t GroupsY = (Config.TransmittanceHeight + 7u) / 8u;
	List.Dispatch(GroupsX, GroupsY, 1);
}

void FAtmosphereModule::RecordMultiScatteringDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Block, Maho::FRHITextureHandle SampledTransmittance)
{
	if (!MultiScatteringPipeline.IsValid() || !Block.IsValid() || !MultiScatteringLut.IsValid())
	{
		return;
	}
	List.BindComputePipeline(MultiScatteringPipeline);
	List.BindUniformBuffer(0, Block);
	List.BindSampledTexture(0, SampledTransmittance, Maho::ERHISamplerType::LinearClamp);
	List.BindStorageTexture(0, MultiScatteringLut);
	const std::uint32_t GroupsX = (Config.MultiScatteringWidth + 7u) / 8u;
	const std::uint32_t GroupsY = (Config.MultiScatteringHeight + 7u) / 8u;
	List.Dispatch(GroupsX, GroupsY, 1);
}

void FAtmosphereModule::RecordSkyViewDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Block, Maho::FRHITextureHandle SampledTransmittance,
	Maho::FRHITextureHandle SampledMultiScattering)
{
	if (!SkyViewPipeline.IsValid() || !Block.IsValid() || !SkyViewLut.IsValid())
	{
		return;
	}
	List.BindComputePipeline(SkyViewPipeline);
	List.BindUniformBuffer(0, Block);
	List.BindSampledTexture(0, SampledTransmittance, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, SampledMultiScattering, Maho::ERHISamplerType::LinearClamp);
	List.BindStorageTexture(0, SkyViewLut);
	const std::uint32_t GroupsX = (Config.SkyViewWidth + 7u) / 8u;
	const std::uint32_t GroupsY = (Config.SkyViewHeight + 7u) / 8u;
	List.Dispatch(GroupsX, GroupsY, 1);
}

void FAtmosphereModule::RecordFroxelScatterDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Block, Maho::FRHITextureHandle SampledShadow)
{
	if (!FroxelScatterPipeline.IsValid() || !Block.IsValid() || !FroxelScatter.IsValid())
	{
		return;
	}
	List.BindComputePipeline(FroxelScatterPipeline);
	List.BindUniformBuffer(0, Block);
	List.BindSampledTexture(0, SampledShadow, Maho::ERHISamplerType::NearestClamp);
	List.BindStorageTexture(0, FroxelScatter);
	const std::uint32_t GroupsX = (Config.Froxel.GridWidth + 3u) / 4u;
	const std::uint32_t GroupsY = (Config.Froxel.GridHeight + 3u) / 4u;
	const std::uint32_t GroupsZ = (Config.Froxel.GridDepth + 3u) / 4u;
	List.Dispatch(GroupsX, GroupsY, GroupsZ);
}

void FAtmosphereModule::RecordFroxelIntegrateDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Block, Maho::FRHITextureHandle SampledScatter)
{
	if (!FroxelIntegratePipeline.IsValid() || !Block.IsValid() || !FroxelIntegrated.IsValid())
	{
		return;
	}
	List.BindComputePipeline(FroxelIntegratePipeline);
	List.BindUniformBuffer(0, Block);
	List.BindSampledTexture(0, SampledScatter, Maho::ERHISamplerType::NearestClamp);
	List.BindStorageTexture(0, FroxelIntegrated);
	const std::uint32_t GroupsX = (Config.Froxel.GridWidth + 7u) / 8u;
	const std::uint32_t GroupsY = (Config.Froxel.GridHeight + 7u) / 8u;
	List.Dispatch(GroupsX, GroupsY, 1);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The explicit (caller-owned) recording paths
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FAtmosphereModule::UpdatePrecomputedLuts(Maho::IRHI& Rhi, Maho::IRHICommandList& List)
{
	(void)Rhi;
	if (!bInitialized || !TransmittanceLut.IsValid() || !MultiScatteringLut.IsValid()
		|| !SkyViewLut.IsValid())
	{
		return false;
	}
	const Maho::FRHIBufferHandle Block = AcquireLutBlock();
	if (!Block.IsValid())
	{
		return false;
	}

	// ── 1) TransmittanceLUT: read -> write -> read ────────────────────────────────────────────────
	const Maho::ERHITextureState TransmittanceOld = bTransmittanceShaderRead
		? Maho::ERHITextureState::ShaderRead
		: Maho::ERHITextureState::Undefined;
	List.TransitionTexture(TransmittanceLut, TransmittanceOld, Maho::ERHITextureState::StorageWrite);
	RecordTransmittanceDispatch(List, Block);
	List.TransitionTexture(TransmittanceLut, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bTransmittanceShaderRead = true;
	++Stats.TransmittanceUpdates;
	++Stats.LutUpdateBatches;

	// ── 2) MultiScatteringLUT: reads the transmittance LUT ───────────────────────────────────────
	const Maho::ERHITextureState MultiOld = bMultiScatteringShaderRead
		? Maho::ERHITextureState::ShaderRead
		: Maho::ERHITextureState::Undefined;
	List.TransitionTexture(MultiScatteringLut, MultiOld, Maho::ERHITextureState::StorageWrite);
	RecordMultiScatteringDispatch(List, Block, TransmittanceLut);
	List.TransitionTexture(MultiScatteringLut, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bMultiScatteringShaderRead = true;
	++Stats.MultiScatteringUpdates;

	// ── 3) SkyViewLUT: reads both ────────────────────────────────────────────────────────────────
	const Maho::ERHITextureState SkyOld = bSkyViewShaderRead ? Maho::ERHITextureState::ShaderRead
															 : Maho::ERHITextureState::Undefined;
	List.TransitionTexture(SkyViewLut, SkyOld, Maho::ERHITextureState::StorageWrite);
	RecordSkyViewDispatch(List, Block, TransmittanceLut, MultiScatteringLut);
	List.TransitionTexture(SkyViewLut, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bSkyViewShaderRead = true;
	++Stats.SkyViewUpdates;

	bLutDirty = false;
	return true;
}

bool FAtmosphereModule::RenderFroxelVolume(const Maho::FAtmosphereFrameDesc& FrameDesc, Maho::IRHI& Rhi,
	Maho::IRHICommandList& List)
{
	(void)Rhi;
	if (!bInitialized || !Config.Froxel.bEnable || !FroxelScatter.IsValid()
		|| !FroxelIntegrated.IsValid())
	{
		return false;
	}
	const Maho::FRHIBufferHandle Block = UploadFrameBlock(FrameDesc);
	if (!Block.IsValid())
	{
		return false;
	}
	const Maho::FRHITextureHandle Shadow = FrameDesc.ShadowMap.IsValid() ? FrameDesc.ShadowMap
																		: ShadowFallback;
	if (!Shadow.IsValid())
	{
		return false;
	}

	const Maho::ERHITextureState ScatterOld = bFroxelScatterShaderRead
		? Maho::ERHITextureState::ShaderRead
		: Maho::ERHITextureState::Undefined;
	List.TransitionTexture(FroxelScatter, ScatterOld, Maho::ERHITextureState::StorageWrite);
	RecordFroxelScatterDispatch(List, Block, Shadow);
	List.TransitionTexture(FroxelScatter, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bFroxelScatterShaderRead = true;

	const Maho::ERHITextureState IntegratedOld = bFroxelIntegratedShaderRead
		? Maho::ERHITextureState::ShaderRead
		: Maho::ERHITextureState::Undefined;
	List.TransitionTexture(FroxelIntegrated, IntegratedOld, Maho::ERHITextureState::StorageWrite);
	RecordFroxelIntegrateDispatch(List, Block, FroxelScatter);
	List.TransitionTexture(FroxelIntegrated, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bFroxelIntegratedShaderRead = true;

	++Stats.FroxelUpdates;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The fullscreen graphics passes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

Maho::FRHIPipelineHandle FAtmosphereModule::EnsureFullscreenPipeline(
	std::span<FFullscreenPipeline> Cache, Maho::ERHIFormat ColorFormat, Maho::ERHIFormat DepthFormat,
	bool bSkyShader, const char* DebugName)
{
	for (const FFullscreenPipeline& Variant : Cache)
	{
		if (Variant.Pipeline.IsValid() && Variant.ColorFormat == ColorFormat
			&& Variant.DepthFormat == DepthFormat)
		{
			return Variant.Pipeline;
		}
	}
	FFullscreenPipeline* Slot = nullptr;
	for (FFullscreenPipeline& Variant : Cache)
	{
		if (!Variant.Pipeline.IsValid())
		{
			Slot = &Variant;
			break;
		}
	}
	if (Slot == nullptr || Render == nullptr)
	{
		return {};
	}

	const bool bHasDepth = DepthFormat != Maho::ERHIFormat::Unknown;
	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	const bool bVertex = Render->CompileGlslStageToSpirv(
		Maho::AtmosphereShaders::BuildSkyPassVertexSource(), Maho::EShaderStageType::Vertex, VertexSpirv);
	const bool bFragment = Render->CompileGlslStageToSpirv(
		bSkyShader ? Maho::AtmosphereShaders::BuildSkyPassFragmentSource()
				   : Maho::AtmosphereShaders::BuildApplyFogFragmentSource(),
		Maho::EShaderStageType::Fragment, FragmentSpirv);
	if (!bVertex || !bFragment || VertexSpirv.empty() || FragmentSpirv.empty())
	{
		MAHO_LOG_ERROR("Atmosphere", "the {} fullscreen stages failed to compile", DebugName);
		return {};
	}

	Maho::FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv     = VertexSpirv;
	Desc.FragmentSpirv   = FragmentSpirv;
	Desc.ColorFormat     = ColorFormat;
	Desc.DepthFormat     = bHasDepth ? DepthFormat : Maho::ERHIFormat::Unknown;
	Desc.PushConstantBytes      = 0;
	Desc.UniformBindingCount    = 1;
	Desc.SampledTextureBindingCount = bSkyShader ? 1u : 3u;
	Desc.bDepthTest      = bHasDepth;
	Desc.bDepthWrite     = false;
	// The Reverse-Z contract: near == 1.0, far == 0.0, so a fragment is kept when it is NEARER OR EQUAL.
	Desc.DepthCompareOp  = Maho::ERHICompareOp::GreaterOrEqual;
	Desc.CullMode        = Maho::ERHICullMode::None;
	Desc.DebugName       = DebugName;

	const Maho::FRHIPipelineHandle Pipeline = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_ERROR("Atmosphere", "the {} pipeline creation failed", DebugName);
		return {};
	}
	Slot->ColorFormat = ColorFormat;
	Slot->DepthFormat = DepthFormat;
	Slot->Pipeline    = Pipeline;
	return Pipeline;
}

void FAtmosphereModule::RecordSkyDraw(Maho::IRHICommandList& List, Maho::FRHIPipelineHandle Pipeline,
	Maho::FRHIBufferHandle Block, std::uint32_t Width, std::uint32_t Height)
{
	List.BindPipeline(Pipeline);
	List.BindUniformBuffer(0, Block);
	List.BindSampledTexture(0, SkyViewLut, Maho::ERHISamplerType::LinearClamp);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
	List.SetScissor(0, 0, Width, Height);
	List.Draw(3);
}

bool FAtmosphereModule::RecordSkyPass(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
	const Maho::FAtmosphereSkyPassDesc& Desc)
{
	if (!bInitialized || !Desc.ColorTarget.IsValid() || !Desc.DepthTarget.IsValid()
		|| !SkyViewLut.IsValid())
	{
		return false;
	}
	const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline>(SkyVariants), Desc.ColorFormat, Maho::ERHIFormat::D32_SFloat, true,
		"Atmosphere.SkyPass");
	if (!Pipeline.IsValid())
	{
		return false;
	}
	const Maho::FRHIBufferHandle Block = UploadFrameBlock(Desc.Frame);
	if (!Block.IsValid())
	{
		return false;
	}

	std::uint32_t Width  = Desc.Frame.ViewportWidth;
	std::uint32_t Height = Desc.Frame.ViewportHeight;
	if (Width == 0u || Height == 0u)
	{
		Width  = 1920u;
		Height = 1080u;
	}
	(void)Rhi;

	Maho::FRHIRenderingColorAttachment Color{};
	Color.Texture  = Desc.ColorTarget;
	Color.LoadOp   = Maho::ERHILoadOp::Load;
	Color.StoreOp  = Maho::ERHIStoreOp::Store;

	Maho::FRHIRenderingDepthAttachment Depth{};
	Depth.Texture    = Desc.DepthTarget;
	Depth.LoadOp     = Maho::ERHILoadOp::Load;
	Depth.StoreOp    = Maho::ERHIStoreOp::Store;
	Depth.ClearDepth = 0.0f; // Reverse-Z: 0.0 is the FAR plane, i.e. the clear value of the sky

	Maho::FRHIRenderingInfo Info{};
	Info.RenderArea       = Maho::FRHIExtent2D{ Width, Height };
	Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>(&Color, 1);
	Info.DepthAttachment  = &Depth;
	List.BeginRendering(Info);

	RecordSkyDraw(List, Pipeline, Block, Width, Height);
	List.EndRendering();
	++Stats.SkyPasses;
	return true;
}

bool FAtmosphereModule::RecordApplyFog(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
	const Maho::FAtmosphereFogPassDesc& Desc)
{
	if (!bInitialized || !Desc.SceneColor.IsValid() || !Desc.DepthTexture.IsValid()
		|| !Desc.ColorTarget.IsValid() || !FroxelIntegrated.IsValid()
		|| Desc.SceneColor == Desc.ColorTarget)
	{
		return false;
	}
	const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline>(FogVariants), Desc.ColorFormat, Maho::ERHIFormat::Unknown, false,
		"Atmosphere.ApplyFog");
	if (!Pipeline.IsValid())
	{
		return false;
	}
	const Maho::FRHIBufferHandle Block = UploadFrameBlock(Desc.Frame);
	if (!Block.IsValid())
	{
		return false;
	}
	std::uint32_t Width  = Desc.Frame.ViewportWidth;
	std::uint32_t Height = Desc.Frame.ViewportHeight;
	if (Width == 0u || Height == 0u)
	{
		Width  = 1920u;
		Height = 1080u;
	}
	(void)Rhi;

	Maho::FRHIRenderingColorAttachment Color{};
	Color.Texture  = Desc.ColorTarget;
	Color.LoadOp   = Maho::ERHILoadOp::Load;
	Color.StoreOp  = Maho::ERHIStoreOp::Store;

	Maho::FRHIRenderingInfo Info{};
	Info.RenderArea = Maho::FRHIExtent2D{ Width, Height };
	Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>(&Color, 1);
	List.BeginRendering(Info);

	List.BindPipeline(Pipeline);
	List.BindUniformBuffer(0, Block);
	List.BindSampledTexture(0, Desc.SceneColor, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, Desc.DepthTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(2, FroxelIntegrated, Maho::ERHISamplerType::LinearClamp);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
	List.SetScissor(0, 0, Width, Height);
	List.Draw(3);
	List.EndRendering();
	++Stats.FogPasses;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame-graph path (the features' contribution)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FAtmosphereModule::SetupFramePasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	if (!bInitialized)
	{
		return;
	}
	(void)Adv;
	++Stats.FeatureFrames;

	// ── 1) The LUT bake: three chained compute passes, recorded only when something changed ────────
	if (bLutDirty && TransmittanceLut.IsValid() && MultiScatteringLut.IsValid() && SkyViewLut.IsValid())
	{
		const Maho::FRHIBufferHandle Block = AcquireLutBlock();
		if (Block.IsValid())
		{
			const Maho::FRHITextureHandle Transmittance = TransmittanceLut;
			const Maho::FRHITextureHandle MultiScattering = MultiScatteringLut;
			const Maho::FRHITextureHandle SkyView = SkyViewLut;

			const Maho::FRDGTextureHandle TransmittanceGraph = RDG.ImportExternalTexture(
				"Atmosphere.TransmittanceLUT", Transmittance,
				MakeLutDesc(Config.TransmittanceWidth, Config.TransmittanceHeight, "Atmosphere.TransmittanceLUT"),
				bTransmittanceShaderRead ? Maho::ERHITextureState::ShaderRead
										 : Maho::ERHITextureState::Undefined);
			const Maho::FRDGTextureHandle MultiGraph = RDG.ImportExternalTexture(
				"Atmosphere.MultiScatteringLUT", MultiScattering,
				MakeLutDesc(Config.MultiScatteringWidth, Config.MultiScatteringHeight,
					"Atmosphere.MultiScatteringLUT"),
				bMultiScatteringShaderRead ? Maho::ERHITextureState::ShaderRead
										   : Maho::ERHITextureState::Undefined);
			const Maho::FRDGTextureHandle SkyGraph = RDG.ImportExternalTexture(
				"Atmosphere.SkyViewLUT", SkyView,
				MakeLutDesc(Config.SkyViewWidth, Config.SkyViewHeight, "Atmosphere.SkyViewLUT"),
				bSkyViewShaderRead ? Maho::ERHITextureState::ShaderRead
								   : Maho::ERHITextureState::Undefined);

			if (TransmittanceGraph.IsValid() && MultiGraph.IsValid() && SkyGraph.IsValid())
			{
				Maho::FRHIBufferDesc BlockDesc{};
				BlockDesc.SizeBytes = KLutBlockBytes;
				BlockDesc.Usage = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
				BlockDesc.Memory = Maho::ERHIMemoryUsage::CpuToGpu;
				const Maho::FRDGBufferHandle BlockGraph = RDG.ImportExternalBuffer(
					"Atmosphere.LutBlock", Block, BlockDesc, Maho::ERHIBufferState::UniformRead);

				(void)RDG.AddPass("Atmosphere.TransmittanceLUT",
					[TransmittanceGraph, BlockGraph, Block, this](Maho::IRDGPassBuilder& Pass)
						-> Maho::FRDGExecuteFn
					{
						Pass.ReadBuffer(BlockGraph, Maho::ERHIBufferState::UniformRead);
						Pass.WriteTexture(TransmittanceGraph, Maho::ERHITextureState::StorageWrite);
						return [Block, this](const Maho::FRDGPassContext& Context)
						{
							RecordTransmittanceDispatch(Context.CommandList, Block);
						};
					});
				(void)RDG.AddPass("Atmosphere.MultiScatteringLUT",
					[TransmittanceGraph, MultiGraph, BlockGraph, Block, Transmittance, this](
						Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
					{
						Pass.ReadTexture(TransmittanceGraph, Maho::ERHITextureState::ShaderRead);
						Pass.ReadBuffer(BlockGraph, Maho::ERHIBufferState::UniformRead);
						Pass.WriteTexture(MultiGraph, Maho::ERHITextureState::StorageWrite);
						return [Block, Transmittance, this](const Maho::FRDGPassContext& Context)
						{
							RecordMultiScatteringDispatch(Context.CommandList, Block, Transmittance);
						};
					});
				(void)RDG.AddPass("Atmosphere.SkyViewLUT",
					[TransmittanceGraph, MultiGraph, SkyGraph, BlockGraph, Block, Transmittance,
						MultiScattering, this](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
					{
						Pass.ReadTexture(TransmittanceGraph, Maho::ERHITextureState::ShaderRead);
						Pass.ReadTexture(MultiGraph, Maho::ERHITextureState::ShaderRead);
						Pass.ReadBuffer(BlockGraph, Maho::ERHIBufferState::UniformRead);
						Pass.WriteTexture(SkyGraph, Maho::ERHITextureState::StorageWrite);
						return [Block, Transmittance, MultiScattering, this](
								   const Maho::FRDGPassContext& Context)
						{
							RecordSkyViewDispatch(Context.CommandList, Block, Transmittance,
								MultiScattering);
						};
					});
				// ── Publish: leave the three LUTs in `ShaderRead` so the NEXT frame's import is telling the
				//    truth. The pass records no commands; it exists for its barrier and its write claim,
				//    which is what orders every consumer pass after the bake.
				(void)RDG.AddPass("Atmosphere.LutPublish",
					[TransmittanceGraph, MultiGraph, SkyGraph](Maho::IRDGPassBuilder& Pass)
						-> Maho::FRDGExecuteFn
					{
						Pass.WriteTexture(TransmittanceGraph, Maho::ERHITextureState::ShaderRead);
						Pass.WriteTexture(MultiGraph, Maho::ERHITextureState::ShaderRead);
						Pass.WriteTexture(SkyGraph, Maho::ERHITextureState::ShaderRead);
						return [](const Maho::FRDGPassContext&) {};
					});
				bTransmittanceShaderRead   = true;
				bMultiScatteringShaderRead = true;
				bSkyViewShaderRead         = true;
				++Stats.TransmittanceUpdates;
				++Stats.MultiScatteringUpdates;
				++Stats.SkyViewUpdates;
				++Stats.LutUpdateBatches;
				bLutDirty = false;
			}
		}
	}

	// ── 2) The Froxel volume: scatter -> integrate, for the frame state the host published ─────────
	if (Config.Froxel.bEnable && bFrameValid && FroxelScatter.IsValid() && FroxelIntegrated.IsValid())
	{
		const Maho::FRHIBufferHandle Block = AcquireFrameBlock();
		const Maho::FRHITextureHandle Shadow = CurrentFrame.ShadowMap.IsValid() ? CurrentFrame.ShadowMap
																			   : ShadowFallback;
		const Maho::FRHITextureHandle Scatter = FroxelScatter;
		const Maho::FRHITextureHandle Integrated = FroxelIntegrated;
		if (Block.IsValid() && Shadow.IsValid())
		{
			const Maho::FRDGTextureHandle ScatterGraph = RDG.ImportExternalTexture(
				"Atmosphere.FroxelScatterExtinction", Scatter,
				MakeFroxelDesc("Atmosphere.FroxelScatterExtinction"),
				bFroxelScatterShaderRead ? Maho::ERHITextureState::ShaderRead
										 : Maho::ERHITextureState::Undefined);
			const Maho::FRDGTextureHandle IntegratedGraph = RDG.ImportExternalTexture(
				"Atmosphere.FroxelIntegrated", Integrated,
				MakeFroxelDesc("Atmosphere.FroxelIntegrated"),
				bFroxelIntegratedShaderRead ? Maho::ERHITextureState::ShaderRead
											: Maho::ERHITextureState::Undefined);
			const Maho::FRDGTextureHandle ShadowGraph = RDG.ImportExternalTexture(
				"Atmosphere.ShadowAtlas", Shadow, MakeShadowAtlasDesc(), Maho::ERHITextureState::ShaderRead);
			Maho::FRHIBufferDesc BlockDesc{};
			BlockDesc.SizeBytes = KFrameBlockBytes;
			BlockDesc.Usage  = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			BlockDesc.Memory = Maho::ERHIMemoryUsage::CpuToGpu;
			const Maho::FRDGBufferHandle BlockGraph = RDG.ImportExternalBuffer("Atmosphere.FrameBlock",
				Block, BlockDesc, Maho::ERHIBufferState::UniformRead);

			if (ScatterGraph.IsValid() && IntegratedGraph.IsValid() && BlockGraph.IsValid())
			{
				(void)RDG.AddPass("Atmosphere.FroxelScatter",
					[ScatterGraph, BlockGraph, Block, Shadow, this](Maho::IRDGPassBuilder& Pass)
						-> Maho::FRDGExecuteFn
					{
						Pass.ReadBuffer(BlockGraph, Maho::ERHIBufferState::UniformRead);
						Pass.WriteTexture(ScatterGraph, Maho::ERHITextureState::StorageWrite);
						return [Block, Shadow, this](const Maho::FRDGPassContext& Context)
						{
							RecordFroxelScatterDispatch(Context.CommandList, Block, Shadow);
						};
					});
				(void)RDG.AddPass("Atmosphere.FroxelIntegrated",
					[ScatterGraph, IntegratedGraph, BlockGraph, Block, Scatter, this](
						Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
					{
						Pass.ReadTexture(ScatterGraph, Maho::ERHITextureState::ShaderRead);
						Pass.ReadBuffer(BlockGraph, Maho::ERHIBufferState::UniformRead);
						Pass.WriteTexture(IntegratedGraph, Maho::ERHITextureState::StorageWrite);
						return [Block, Scatter, this](const Maho::FRDGPassContext& Context)
						{
							RecordFroxelIntegrateDispatch(Context.CommandList, Block, Scatter);
						};
					});
				(void)RDG.AddPass("Atmosphere.FroxelPublish",
					[ScatterGraph, IntegratedGraph](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
					{
						Pass.WriteTexture(ScatterGraph, Maho::ERHITextureState::ShaderRead);
						Pass.WriteTexture(IntegratedGraph, Maho::ERHITextureState::ShaderRead);
						return [](const Maho::FRDGPassContext&) {};
					});
				bFroxelScatterShaderRead    = true;
				bFroxelIntegratedShaderRead = true;
				++Stats.FroxelUpdates;
			}
		}
	}

	// ── 3) `Atmosphere.SkyPass`, when the host published the target pair in its own config ─────────
	if (Config.SkyColorTargetName != nullptr && Config.SkyDepthTargetName != nullptr && bFrameValid
		&& SkyViewLut.IsValid())
	{
		const Maho::FRDGTextureHandle ColorGraph = RDG.ImportRenderTarget(Config.SkyColorTargetName);
		const Maho::FRDGTextureHandle DepthGraph = RDG.ImportRenderTarget(Config.SkyDepthTargetName);
		if (ColorGraph.IsValid() && DepthGraph.IsValid())
		{
			Maho::FAtmosphereSkyPassDesc Desc{};
			Desc.Frame        = CurrentFrame;
			Desc.ColorFormat  = RDG.GetTextureFormat(ColorGraph);
			const Maho::FRHIExtent2D Extent = RDG.GetTextureExtent(ColorGraph);
			Desc.Frame.ViewportWidth  = Extent.Width;
			Desc.Frame.ViewportHeight = Extent.Height;
			const Maho::FRHIBufferHandle Block = UploadFrameBlock(Desc.Frame);
			const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
				std::span<FFullscreenPipeline>(SkyVariants), Desc.ColorFormat,
				Maho::ERHIFormat::D32_SFloat, true, "Atmosphere.SkyPass");
			if (Block.IsValid() && Pipeline.IsValid())
			{
				(void)RDG.AddPass("Atmosphere.SkyPass",
					[ColorGraph, DepthGraph, Block, Pipeline, Extent, this](Maho::IRDGPassBuilder& Pass)
						-> Maho::FRDGExecuteFn
					{
						Pass.WriteTexture(ColorGraph, Maho::ERHITextureState::ColorAttachment);
						Pass.WriteTexture(DepthGraph, Maho::ERHITextureState::DepthStencilAttachment);
						return [ColorGraph, DepthGraph, Block, Pipeline, Extent,
								   this](const Maho::FRDGPassContext& Context)
						{
							const Maho::FRHITextureHandle Color = Context.GetRHITexture(ColorGraph);
							const Maho::FRHITextureHandle Depth = Context.GetRHITexture(DepthGraph);
							if (!Color.IsValid() || !Depth.IsValid())
							{
								return;
							}
							Maho::FRHIRenderingColorAttachment ColorAttachment{};
							ColorAttachment.Texture  = Color;
							ColorAttachment.LoadOp   = Maho::ERHILoadOp::Load;
							ColorAttachment.StoreOp  = Maho::ERHIStoreOp::Store;
							Maho::FRHIRenderingDepthAttachment DepthAttachment{};
							DepthAttachment.Texture    = Depth;
							DepthAttachment.LoadOp     = Maho::ERHILoadOp::Load;
							DepthAttachment.StoreOp    = Maho::ERHIStoreOp::Store;
							DepthAttachment.ClearDepth = 0.0f; // Reverse-Z far plane
							Maho::FRHIRenderingInfo Info{};
							Info.RenderArea       = Extent;
							Info.ColorAttachments =
								std::span<const Maho::FRHIRenderingColorAttachment>(&ColorAttachment, 1);
							Info.DepthAttachment  = &DepthAttachment;
							Context.CommandList.BeginRendering(Info);
							RecordSkyDraw(Context.CommandList, Pipeline, Block, Extent.Width,
								Extent.Height);
							Context.CommandList.EndRendering();
						};
					});
				++Stats.SkyPasses;
			}
		}
	}
}

void FAtmosphereModule::SetupFogPass(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	if (!bInitialized || !bFrameValid || !FroxelIntegrated.IsValid())
	{
		return;
	}
	(void)Adv;
	// `Atmosphere.ApplyFog` runs in the PostProcess stage: the scene is shaded by then, the depth buffer
	// is the Reverse-Z one every geometry pass wrote, and the target pair is the host's own.
	if (Config.FogSourceTargetName == nullptr || Config.FogColorTargetName == nullptr)
	{
		return;
	}
	const Maho::FRDGTextureHandle SourceGraph = RDG.ImportRenderTarget(Config.FogSourceTargetName);
	const Maho::FRDGTextureHandle ColorGraph  = RDG.ImportRenderTarget(Config.FogColorTargetName);
	const Maho::FRDGTextureHandle DepthGraph  = Config.SkyDepthTargetName != nullptr
		? RDG.ImportRenderTarget(Config.SkyDepthTargetName)
		: Maho::FRDGTextureHandle{};
	if (!SourceGraph.IsValid() || !ColorGraph.IsValid() || !DepthGraph.IsValid())
	{
		return;
	}

	Maho::FAtmosphereFogPassDesc Desc{};
	Desc.Frame       = CurrentFrame;
	Desc.ColorFormat = RDG.GetTextureFormat(ColorGraph);
	const Maho::FRHIExtent2D Extent = RDG.GetTextureExtent(ColorGraph);
	Desc.Frame.ViewportWidth  = Extent.Width;
	Desc.Frame.ViewportHeight = Extent.Height;
	const Maho::FRHIBufferHandle Block = UploadFrameBlock(Desc.Frame);
	const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline>(FogVariants), Desc.ColorFormat, Maho::ERHIFormat::Unknown, false,
		"Atmosphere.ApplyFog");
	if (!Block.IsValid() || !Pipeline.IsValid())
	{
		return;
	}

	const Maho::FRHITextureHandle Integrated = FroxelIntegrated;
	(void)RDG.AddPass("Atmosphere.ApplyFog",
		[SourceGraph, ColorGraph, DepthGraph, Block, Pipeline, Extent, Integrated, this](
			Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			Pass.ReadTexture(SourceGraph, Maho::ERHITextureState::ShaderRead);
			Pass.ReadTexture(DepthGraph, Maho::ERHITextureState::ShaderRead);
			Pass.WriteTexture(ColorGraph, Maho::ERHITextureState::ColorAttachment);
			return [SourceGraph, DepthGraph, ColorGraph, Block, Pipeline, Extent, Integrated,
					   this](const Maho::FRDGPassContext& Context)
			{
				const Maho::FRHITextureHandle Source = Context.GetRHITexture(SourceGraph);
				const Maho::FRHITextureHandle Depth  = Context.GetRHITexture(DepthGraph);
				const Maho::FRHITextureHandle Color  = Context.GetRHITexture(ColorGraph);
				if (!Source.IsValid() || !Depth.IsValid() || !Color.IsValid())
				{
					return;
				}
				Maho::FRHIRenderingColorAttachment Attachment{};
				Attachment.Texture  = Color;
				Attachment.LoadOp   = Maho::ERHILoadOp::Load;
				Attachment.StoreOp  = Maho::ERHIStoreOp::Store;
				Maho::FRHIRenderingInfo Info{};
				Info.RenderArea       = Extent;
				Info.ColorAttachments =
					std::span<const Maho::FRHIRenderingColorAttachment>(&Attachment, 1);
				Context.CommandList.BeginRendering(Info);
				Context.CommandList.BindPipeline(Pipeline);
				Context.CommandList.BindUniformBuffer(0, Block);
				Context.CommandList.BindSampledTexture(0, Source,
					Maho::ERHISamplerType::LinearClamp);
				Context.CommandList.BindSampledTexture(1, Depth, Maho::ERHISamplerType::NearestClamp);
				Context.CommandList.BindSampledTexture(2, Integrated,
					Maho::ERHISamplerType::LinearClamp);
				Context.CommandList.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				Context.CommandList.SetScissor(0, 0, Extent.Width, Extent.Height);
				Context.CommandList.Draw(3);
				Context.CommandList.EndRendering();
			};
		});
	++Stats.FogPasses;
}

} // namespace

// No runtime dependency: the CPU reference is pure value math and every GPU object is created only when
// the host calls `Initialize`, so nothing here needs `RHI` / `Render` to be installed.
static constexpr const char* KAtmosphereDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FAtmosphereModule, "Atmosphere", KAtmosphereDependencies)
