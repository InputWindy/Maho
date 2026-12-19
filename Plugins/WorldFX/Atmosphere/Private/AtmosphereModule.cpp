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
///     the explicit path cannot drift -- the property every consumer of either path relies on.
///   - **The sky is baked only when it must be.** `SetParams` marks the LUTs dirty; a `BuildFrame` with
///     an unchanged sun records nothing. A static-sun frame therefore costs zero dispatches.
///   - **Nothing on this path ever blocks.** The uniform rings are `CpuToGpu` (a `memcpy`), every texture
///     is written by a compute dispatch and consumed by a barrier, and the one blocking upload in the
///     whole module is the 1x1 white fallback created at `Initialize`.
///   - **Zero leaked GPU handles.** Every texture and buffer is created in `Initialize` and destroyed in
///     `ReleaseGpuResources` (idempotent, callable from either the feature's teardown or `Shutdown`). The
///     pipelines come out of the RENDERER's PSO cache, so they are cleared here and released there.
#include <Render/FrameUpload.h>
#include "AtmosphereMath.h"
// Kept included although no builder is called any more: this header owns the ten `FShaderProgramDesc`s and
// the BUILD-time gates that pin the shader BYTES the offline packer bakes (the marker counts, the single
// `#version` per program, the block-count per stage, the sky-radiance/ground-bounce ordering). Dropping the
// include would silence every one of those `static_assert`s without anyone noticing; the kernels themselves
// are acquired as precompiled SPIR-V by id below.
#include "AtmosphereShaders.h"
#include "AtmosphereIbl.h"

#include <Atmosphere/IAtmosphere.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>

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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The program ids -- this plugin's half of the offline shader contract
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Every kernel this plugin dispatches is a PRECOMPILED SPIR-V module in `ShaderLibrary.bin`, baked offline
// by `cmake/MahoOfflineShaderPack.py`; this translation unit holds no GLSL text and contains no `#version`
// line at all. The literal inside each `FromLiteral` is EXACTLY the id that packer files the module under
// (the `"Atmosphere.*"` entries of its `build_program_list`), so this table IS the contract between the two:
// an id that drifts is refused at acquisition -- with a diagnostic naming the stage -- instead of silently
// fetching a different kernel.
//
// Eleven ids, eleven stages: three LUT bakers, the Camera Aerial Perspective volume bake, four Froxel
// passes, the fullscreen sky pair and the fog composite.
// `AcquireProgramForDevice` derives the SPIR-V target from the installed device, so this one table serves
// both the Vulkan 1.1 (Mobile) and the Vulkan 1.2 (Desktop / HighEnd) section of the library.

/// @brief `Atmosphere.Transmittance`: the `TransmittanceLUT` baker (compute).
constexpr Maho::FProgramId KTransmittanceProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.Transmittance");

/// @brief `Atmosphere.MultiScattering`: Hillaire's isotropic multiple-scattering estimate (compute).
constexpr Maho::FProgramId KMultiScatteringProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.MultiScattering");

/// @brief `Atmosphere.SkyView`: the view-dependent sky radiance LUT, ground bounce included (compute).
constexpr Maho::FProgramId KSkyViewProgram = Maho::FProgramId::FromLiteral("Atmosphere.SkyView");

/// @brief `Atmosphere.FroxelScatter`: height fog + phase + CSM + local lights, one invocation per voxel.
constexpr Maho::FProgramId KFroxelScatterProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.FroxelScatter");

/// @brief `Atmosphere.FroxelTemporal`: the reproject + 3x3 min/max clamp + blend history resolve.
constexpr Maho::FProgramId KFroxelTemporalProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.FroxelTemporal");

/// @brief `Atmosphere.FroxelSpatial`: the 3x3x1 spatial filter that removes the slice banding.
constexpr Maho::FProgramId KFroxelSpatialProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.FroxelSpatial");

/// @brief `Atmosphere.FroxelIntegrate`: the analytic Beer-Lambert sweep down each `(x, y)` column.
constexpr Maho::FProgramId KFroxelIntegrateProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.FroxelIntegrate");

/// @brief `Atmosphere.SkyPass.Vertex`: the fullscreen triangle every sky / fog draw reuses.
constexpr Maho::FProgramId KSkyPassVertexProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.SkyPass.Vertex");

/// @brief `Atmosphere.SkyPass.Fragment`: the `SkyViewLUT` fetch for this pixel's view ray.
constexpr Maho::FProgramId KSkyPassFragmentProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.SkyPass.Fragment");

/// @brief `Atmosphere.ApplyFog.Fragment`: the Reverse-Z depth read + the fog composite.
constexpr Maho::FProgramId KApplyFogFragmentProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.ApplyFog.Fragment");

/// @brief `Atmosphere.AerialPerspective`: the per-view Camera Aerial Perspective 3D volume bake.
constexpr Maho::FProgramId KAerialPerspectiveProgram =
	Maho::FProgramId::FromLiteral("Atmosphere.AerialPerspective");

/// @brief How many `CpuToGpu` uniform slots each parameter ring owns.
///
/// A ring (not one buffer) because a frame in flight still reads the bytes it was handed: the GPU sees the
/// block at submit time, so a shallow ring would let the next frame's `memcpy` rewrite a block the
/// previous frame is still consuming.
constexpr std::size_t KAtmosphereParamSlots = 8;

/// @brief The byte size of one LUT uniform block, GENERATED from
///        `Private/Shaders/Blocks/AtmosphereLut.block`.
///
/// The ring slot is EXACTLY the block -- no hand-written rounding, no magic `128`. The same number is
/// what the generated GLSL declaration's `layout(offset = N)` members add up to, and what
/// `sizeof(FAtmosphereLutUniforms)` is pinned to by the `static_assert` next to the struct, so a grown
/// block moves the slot size with it instead of running the staging area over its end.
constexpr std::uint64_t KLutBlockBytes = Maho::AtmosphereDetail::KAtmosLutBlockBytes;

/// @brief The byte size of one frame uniform block, GENERATED from
///        `Private/Shaders/Blocks/AtmosphereFrame.block`.
constexpr std::uint64_t KFrameBlockBytes = Maho::AtmosphereDetail::KAtmosFrameBlockBytes;

/// @brief The byte size of one Wave 2B.2 volume-parameter block, GENERATED from
///        `Private/Shaders/Blocks/AtmosphereVolume.block`.
constexpr std::uint64_t KVolumeBlockBytes = Maho::AtmosphereDetail::KAtmosVolumeBlockBytes;

/// @brief The byte size of the local light SSBO (`KAtmosphereMaxLocalLights * 64`).
constexpr std::uint64_t KLocalLightBytes =
	static_cast<std::uint64_t>(Maho::KAtmosphereMaxLocalLights) * 64u;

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

// Value state only. Allocation, descriptors, and the owner of GPU objects
// outlive any individual submission, including a rejected resize.
struct FAtmosphereSubmission
{
	Maho::FAtmosphereStats     Stats{};
	bool                    bLutDirty         = true;
	/// @brief Which history half holds the NEWEST resolved frame (`0` or `1`).
	std::uint32_t FroxelHistoryIndex = 0;
	/// @brief `false` until the first temporal resolve has written a half (so frame 0 always resets).
	bool bFroxelHistoryValid = false;
	/// @brief `true` when the LAST recorded volume adopted the current frame instead of blending history.
	bool bLastHistoryReset = false;
	/// @brief `true` when the LAST `ResolveTemporalState` decided the temporal resolve runs.
	bool bTemporalThisFrame = false;
	/// @brief Honest layout tracking for the textures the CALLER's command list transitions.
	bool bTransmittanceShaderRead   = false;
	bool bMultiScatteringShaderRead = false;
	bool bSkyViewShaderRead         = false;
	bool bFroxelScatterShaderRead   = false;
	bool bFroxelIntegratedShaderRead = false;
	bool bFroxelFilteredShaderRead  = false;
	bool bFroxelHistoryShaderRead[2] = { false, false };
	/// @brief Wave 1D: the AP volume's layout state and whether a valid volume exists for the last view.
	bool bAerialPerspectiveShaderRead = false;
	bool bAerialPerspectiveReady = false;
	Maho::FMat4 AerialPerspectiveViewProj{};
	/// @brief The view-projection of the last volume this module rendered (the reprojection fallback).
	Maho::FMat4 LastViewProj{};
	bool        bHaveLastViewProj = false;
};

/// @brief The anonymous `Atmosphere` module: `IModule` lifecycle plus the whole service.
class FAtmosphereModule final
	: public Maho::IModule
	, public Maho::IAtmosphereService
	, private FAtmosphereSubmission
{
public:
	FAtmosphereModule();
	~FAtmosphereModule() override;

	void TrackFrame(Maho::IRDGBuilder& Graph, std::size_t Slot) override;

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
	[[nodiscard]] bool RenderAerialPerspectiveVolume(const Maho::FAtmosphereFrameDesc& Frame,
		Maho::IRHI& Rhi, Maho::IRHICommandList& List) override;
	[[nodiscard]] Maho::FAerialPerspectiveMapping ComputeAerialPerspectiveMappingCpu(
		float DistanceMeters, const Maho::FAerialPerspectiveConfig& ApConfig) const override;

	// ── Wave 2A: the real-time sky IBL (delegates to `AtmosphereDetail::FAtmosphereIbl`) ──────
	[[nodiscard]] bool UpdateSkyIbl(Maho::IRHI& Rhi, Maho::IRHICommandList& List) override;
	[[nodiscard]] Maho::FRHIBufferHandle GetSkyIrradianceShBuffer() const noexcept override
	{
		return SkyIbl.GetIrradianceShBuffer();
	}
	[[nodiscard]] Maho::FRHITextureHandle GetSpecularPrefilterCubemap() const noexcept override
	{
		return SkyIbl.GetPrefilterCubemap();
	}
	[[nodiscard]] Maho::FRHITextureHandle GetBrdfLut() const noexcept override
	{
		return SkyIbl.GetBrdfLut();
	}
	[[nodiscard]] std::uint32_t GetSpecularPrefilterMipCount() const noexcept override
	{
		return SkyIbl.GetPrefilterMipCount();
	}
	[[nodiscard]] Maho::FAtmosphereIblStats GetIblStats() const noexcept override
	{
		return SkyIbl.GetStats();
	}

	[[nodiscard]] bool BuildGpuFrame(const Maho::FAtmosphereFrameDesc& Desc,
		Maho::FAtmosphereGpuFrame& OutFrame) const override;

	/// @brief The camera / sun / cascade state the frame-graph path uses (the host sets it per frame).
	void SetFrameDesc(const Maho::FAtmosphereFrameDesc& Frame) override
	{
		CurrentFrame = Frame;
		// SNAPSHOT the light span: the frame-graph path records its passes AFTER this call returns, so a
		// span into the caller's (by then dead) array would be a dangling read on the upload.
		CurrentFrameLightCount = SnapshotLocalLights(Frame.LocalLights);
		CurrentFrame.LocalLights = std::span<const Maho::FAtmosphereLocalLightDesc>(
			CurrentFrameLights.data(), CurrentFrameLightCount);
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
	[[nodiscard]] Maho::FRHITextureHandle GetAerialPerspectiveLut() const noexcept override
	{
		return AerialPerspectiveLut;
	}
	[[nodiscard]] Maho::FAtmosphereStats GetStats() const noexcept override
	{
		return Stats;
	}
	[[nodiscard]] Maho::FAtmosphereConfig GetConfig() const noexcept override
	{
		return Config;
	}

	// ── Wave 2B.2: the volumetric-fog three-piece ─────────────────────────────────────────────
	[[nodiscard]] Maho::FFroxelReprojection ComputeFroxelReprojectionCpu(
		const Maho::FAtmosphereFrameDesc& Frame, const Maho::FFroxelFogConfig& InConfig,
		std::uint32_t VoxelX, std::uint32_t VoxelY, std::uint32_t VoxelZ) const override
	{
		return Maho::AtmosphereDetail::ComputeFroxelReprojection(Frame, InConfig,
			ResolvePrevViewProj(Frame), VoxelX, VoxelY, VoxelZ);
	}

	[[nodiscard]] float ComputeLocalLightAttenuationCpu(
		const Maho::FAtmosphereLocalLightDesc& Light, Maho::FVec3 WorldPosition) const override
	{
		return Maho::AtmosphereDetail::LocalLightWindow(WorldPosition - Light.Position, Light.Radius);
	}

	[[nodiscard]] Maho::FAtmosphereLocalLightSample EvaluateLocalLightCpu(
		const Maho::FAtmosphereLocalLightDesc& Light, Maho::FVec3 WorldPosition,
		Maho::FVec3 EyeWorld, float AnisotropyG) const override
	{
		return Maho::AtmosphereDetail::EvaluateLocalLight(Light, WorldPosition, EyeWorld, AnisotropyG);
	}

	[[nodiscard]] float ComputeHaltonZJitterCpu(std::uint32_t FrameIndex) const override
	{
		return Maho::AtmosphereHaltonZJitterCpu(FrameIndex);
	}

	[[nodiscard]] Maho::FRHITextureHandle GetFroxelHistory() const noexcept override
	{
		return FroxelHistory[FroxelHistoryIndex];
	}
	[[nodiscard]] Maho::FRHITextureHandle GetFroxelFiltered() const noexcept override
	{
		return FroxelFiltered;
	}
	[[nodiscard]] std::uint32_t GetFroxelHistoryIndex() const noexcept override
	{
		return FroxelHistoryIndex;
	}
	[[nodiscard]] bool WasFroxelHistoryReset() const noexcept override
	{
		return bLastHistoryReset;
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
		Maho::FRHIBufferHandle VolumeBlock, Maho::FRHITextureHandle SampledShadow,
		Maho::FRHIBufferHandle LocalLightBuffer);
	void RecordFroxelTemporalDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHIBufferHandle VolumeBlock, Maho::FRHITextureHandle SampledCurrent,
		Maho::FRHITextureHandle SampledHistory, Maho::FRHITextureHandle Target);
	void RecordFroxelSpatialDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHIBufferHandle VolumeBlock, Maho::FRHITextureHandle SampledSource);
	void RecordFroxelIntegrateDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHITextureHandle SampledScatter);
	void RecordAerialPerspectiveDispatch(Maho::IRHICommandList& List, Maho::FRHIBufferHandle FrameBlock,
		Maho::FRHIBufferHandle LutBlock);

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

	/// @brief The descriptor of the Camera Aerial Perspective volume (`R16G16B16A16_SFloat`, 3D).
	[[nodiscard]] Maho::FRHITextureDesc MakeAerialPerspectiveDesc(const char* DebugName) const noexcept;

	/// @brief The descriptor of the CSM shadow atlas a frame may supply (`2x2` tiles, `R8_UNorm`).
	[[nodiscard]] Maho::FRHITextureDesc MakeShadowAtlasDesc() const noexcept;

	/// @brief Fills `OutUniforms` from the current physical parameters.
	void FillLutUniforms(Maho::FAtmosphereLutUniforms& OutUniforms) const noexcept;

	/// @brief Uploads `Block` into the LUT ring and returns the slot it landed in.
	[[nodiscard]] Maho::FRHIBufferHandle AcquireLutBlock();
	[[nodiscard]] Maho::FRHIBufferHandle AcquireFrameBlock();

	/// @brief Lazily creates the fullscreen graphics pipeline for `(Color, Depth, sky-or-fog program)`.
	///
	/// `bSkyShader` selects the FRAGMENT PROGRAM ID (`Atmosphere.SkyPass.Fragment` or
	/// `Atmosphere.ApplyFog.Fragment`); the vertex stage is always `Atmosphere.SkyPass.Vertex`. The two are
	/// acquired from `ShaderLibrary.bin`, so a variant is a descriptor difference, never spliced GLSL.
	[[nodiscard]] Maho::FRHIPipelineHandle EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline> Cache, Maho::ERHIFormat ColorFormat, Maho::ERHIFormat DepthFormat,
		bool bSkyShader, const char* DebugName);

	/// @brief Uploads `Frame`'s uniform block and returns the buffer it lives in.
	///
	/// `bCompositeSkyOnFarDepth` / `bApplyAerialPerspective` are the `FAtmosphereFogPassDesc` flags; the
	/// defaults are the public `BuildGpuFrame` contract (no sky composite, AP applied when ready).
	[[nodiscard]] Maho::FRHIBufferHandle UploadFrameBlock(const Maho::FAtmosphereFrameDesc& Frame,
		bool bCompositeSkyOnFarDepth = false, bool bApplyAerialPerspective = true);

	/// @brief The exact `BuildGpuFrame` frame block for a fog pass (the two appended pass flags packed in).
	[[nodiscard]] bool BuildGpuFrameForPass(const Maho::FAtmosphereFrameDesc& Desc,
		bool bCompositeSkyOnFarDepth, bool bApplyAerialPerspective,
		Maho::FAtmosphereGpuFrame& OutFrame) const;

	// ── Wave 2B.2 helpers ─────────────────────────────────────────────────────────────────────

	/// @brief The previous view-projection the reprojection uses: the frame's own when it supplied one,
	///        otherwise the matrix the module recorded on the last volume it rendered.
	[[nodiscard]] Maho::FMat4 ResolvePrevViewProj(const Maho::FAtmosphereFrameDesc& Frame) const noexcept;

	/// @brief `true` when this frame really runs the temporal resolve (enabled, volume live, history
	///        available). Also answers "must this frame RESET" through `bLastHistoryReset`.
	[[nodiscard]] bool ResolveTemporalState(const Maho::FAtmosphereFrameDesc& Frame) noexcept;

	/// @brief Copies up to `KAtmosphereMaxLocalLights` descriptors into `CurrentFrameLights`, returns the
	///        count actually kept (the excess is dropped, never wrapped).
	[[nodiscard]] std::uint32_t SnapshotLocalLights(
		std::span<const Maho::FAtmosphereLocalLightDesc> Lights) noexcept;

	/// @brief Uploads this frame's volume block (`FAtmosphereVolumeGpuParams`) into its ring slot.
	[[nodiscard]] Maho::FRHIBufferHandle UploadVolumeBlock(
		const Maho::FAtmosphereFrameDesc& Frame, std::uint32_t LocalLightCount);

	/// @brief Packs `Lights` into the next SSBO ring slot and returns it (`OutCount` = the kept count).
	[[nodiscard]] Maho::FRHIBufferHandle AcquireLocalLightBuffer(
		std::span<const Maho::FAtmosphereLocalLightDesc> Lights, std::uint32_t& OutCount);

	/// @brief The `1x1` white shadow fallback (so the scatter pipeline always has a real descriptor).
	[[nodiscard]] bool EnsureShadowFallback(Maho::IRHI& Rhi);

	/// @brief The `1x1x1` neutral (`0,0,0,1`) 3D fallback bound when the Froxel / AP volume is disabled.
	///
	/// Both ApplyFog 3D descriptors must always be bound (an unwritten descriptor the shader statically
	/// reads is a Validation error, not a "no fog" path); the neutral texel composites as
	/// `rgb = 0, a = 1`, i.e. exactly the identity.
	[[nodiscard]] bool EnsureVolumeFallback(Maho::IRHI& Rhi);

	/// @brief `true` when the AP volume was rendered for THIS view-projection and `bEnable` is set.
	[[nodiscard]] bool IsAerialPerspectiveReadyFor(const Maho::FMat4& ViewProj) const noexcept;

	/// @brief Records the sky pass for the frame-graph path (assumes the caller owns the scope).
	void RecordSkyDraw(Maho::IRHICommandList& List, Maho::FRHIPipelineHandle Pipeline,
		Maho::FRHIBufferHandle Block, std::uint32_t Width, std::uint32_t Height);

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	Maho::IRHI*          RHI    = nullptr;
	Maho::IRenderService* Render = nullptr;
	Maho::FAtmosphereConfig Config{};
	bool bTrackingFrame = false;
	std::size_t AdmittedSlot = 0;
	bool bInitialized = false;
	bool                    bFrameRegistered  = false;
	bool                    bFogRegistered    = false;
	bool                    bFrameValid       = false;

	Maho::FAtmosphereParams Params{};
	Maho::FHeightFogParams  Fog{};

	Maho::FRHITextureHandle TransmittanceLut{};
	Maho::FRHITextureHandle MultiScatteringLut{};
	Maho::FRHITextureHandle SkyViewLut{};
	Maho::FRHITextureHandle FroxelScatter{};
	Maho::FRHITextureHandle FroxelIntegrated{};
	Maho::FRHITextureHandle ShadowFallback{};
	/// @brief Wave 1D: the per-view Camera Aerial Perspective 3D volume.
	Maho::FRHITextureHandle AerialPerspectiveLut{};
	/// @brief Wave 1D: the `1x1x1` neutral 3D fallback (`rgb = 0, a = 1`) for disabled volumes.
	Maho::FRHITextureHandle VolumeFallback{};

	// ── Wave 2B.2 volumes: the filtered scatter and the two ping-pong history halves ──────────
	Maho::FRHITextureHandle FroxelFiltered{};
	Maho::FRHITextureHandle FroxelHistory[2]{};

	std::vector<Maho::FRHIBufferHandle> LutBlocks;
	std::vector<Maho::FRHIBufferHandle> FrameBlocks;
	/// @brief The Wave 2B.2 volume-parameter ring (`FAtmosphereVolumeGpuParams` at `binding = 1`).
	std::vector<Maho::FRHIBufferHandle> VolumeBlocks;
	/// @brief The Wave 2B.2 local light SSBO ring (`binding = 12`).
	std::vector<Maho::FRHIBufferHandle> LocalLightBuffers;
	std::size_t                         LutCursor        = 0;
	std::size_t                         FrameCursor      = 0;
	std::size_t                         VolumeCursor     = 0;
	std::size_t                         LocalLightCursor = 0;

	Maho::FRHIComputePipelineHandle TransmittancePipeline{};
	Maho::FRHIComputePipelineHandle MultiScatteringPipeline{};
	Maho::FRHIComputePipelineHandle SkyViewPipeline{};
	Maho::FRHIComputePipelineHandle FroxelScatterPipeline{};
	Maho::FRHIComputePipelineHandle FroxelTemporalPipeline{};
	Maho::FRHIComputePipelineHandle FroxelSpatialPipeline{};
	Maho::FRHIComputePipelineHandle FroxelIntegratePipeline{};
	Maho::FRHIComputePipelineHandle AerialPerspectivePipeline{};

	/// @brief Wave 2A: the real-time sky IBL's GPU resources + update chain. It owns everything the
	///        IBL creates; default-off means it owns NOTHING.
	Maho::AtmosphereDetail::FAtmosphereIbl SkyIbl;

	std::array<FFullscreenPipeline, KAtmospherePipelineVariants> SkyVariants{};
	std::array<FFullscreenPipeline, KAtmospherePipelineVariants> FogVariants{};



	/// @brief The light descriptors the frame-graph path holds (a snapshot, never a caller pointer).
	std::array<Maho::FAtmosphereLocalLightDesc, Maho::KAtmosphereMaxLocalLights> CurrentFrameLights{};
	std::uint32_t CurrentFrameLightCount = 0;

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

Maho::FAerialPerspectiveMapping FAtmosphereModule::ComputeAerialPerspectiveMappingCpu(
	float DistanceMeters, const Maho::FAerialPerspectiveConfig& ApConfig) const
{
	return Maho::AtmosphereDetail::ComputeAerialPerspectiveMapping(DistanceMeters, ApConfig);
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

	Config.AerialPerspective.GridWidth  = (std::max)(4u, (std::min)(InConfig.AerialPerspective.GridWidth, 64u));
	Config.AerialPerspective.GridHeight = (std::max)(4u, (std::min)(InConfig.AerialPerspective.GridHeight, 64u));
	Config.AerialPerspective.GridDepth  = (std::max)(4u, (std::min)(InConfig.AerialPerspective.GridDepth, 64u));
	Config.AerialPerspective.StartDepthKm = (std::max)(InConfig.AerialPerspective.StartDepthKm, 0.0f);
	Config.AerialPerspective.DepthSliceLengthKm =
		(std::max)(InConfig.AerialPerspective.DepthSliceLengthKm, 0.001f);

	// The real-time sky IBL: the cubemap is a power of two in `32..256` (the mip chain is `N >> m`),
	// the LUT extents follow the class's own bounds and the intensity is non-negative.
	Config.Ibl.SpecularCubeSize = Maho::AtmosphereDetail::NormalizeIblCubeSize(
		InConfig.Ibl.SpecularCubeSize);
	Config.Ibl.BrdfLutWidth = (std::max)(8u, (std::min)(InConfig.Ibl.BrdfLutWidth, 512u));
	Config.Ibl.BrdfLutHeight = (std::max)(8u, (std::min)(InConfig.Ibl.BrdfLutHeight, 512u));
	Config.Ibl.Intensity = (std::max)(InConfig.Ibl.Intensity, 0.0f);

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
		| Maho::ERHITextureUsage::TransferDst | Maho::ERHITextureUsage::TransferSrc;
	Desc.Dimension = Maho::ERHITextureDimension::Texture2D;
	Desc.DebugName = DebugName;
	return Desc;
}

Maho::FRHITextureDesc FAtmosphereModule::MakeFroxelDesc(const char* DebugName) const noexcept
{
	Maho::FRHITextureDesc Desc = MakeLutDesc(Config.Froxel.GridWidth, Config.Froxel.GridHeight, DebugName);
	Desc.Depth     = Config.Froxel.GridDepth;
	Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
	// `TransferSrc` is appended for the readback path: a test (or a GPU profiler) pulls one 3D sub-block
	// back through `CopyTextureToBuffer`, and a texture without the usage bit is refused by the RHI.
	Desc.Usage = Desc.Usage | Maho::ERHITextureUsage::TransferSrc;
	return Desc;
}

Maho::FRHITextureDesc FAtmosphereModule::MakeAerialPerspectiveDesc(const char* DebugName) const noexcept
{
	Maho::FRHITextureDesc Desc = MakeLutDesc(Config.AerialPerspective.GridWidth,
		Config.AerialPerspective.GridHeight, DebugName);
	Desc.Depth     = Config.AerialPerspective.GridDepth;
	Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
	// `MakeLutDesc` already carries `TransferSrc` (the readback path) and `TransferDst` (the CSM/init
	// upload path); the 3D volume is written by a compute image store, so `Storage` + `Sampled` are the
	// two that matter here: `TransferSrc` stays for the tests / profilers.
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
	// ── Wave 2A: the real-time sky IBL. DEFAULT-OFF: when `Config.Ibl.bEnable` is false this branch
	//    is never entered, so the IBL creates NO texture, NO buffer and NO pipeline.
	if (Config.Ibl.bEnable && !SkyIbl.IsInitialized())
	{
		if (!SkyIbl.Initialize(*RHI, *Render, Config.Ibl))
		{
			MAHO_LOG_ERROR("Atmosphere", "the real-time sky IBL initialization failed");
			return false;
		}
	}
	if (Config.AerialPerspective.bEnable && !AerialPerspectiveLut.IsValid())
	{
		AerialPerspectiveLut = RHI->CreateTexture(
			MakeAerialPerspectiveDesc("Atmosphere.AerialPerspectiveLUT"));
		if (!AerialPerspectiveLut.IsValid())
		{
			MAHO_LOG_ERROR("Atmosphere", "the Camera Aerial Perspective volume creation failed");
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
		// ── Wave 2B.2: the filtered volume and the two ping-pong history halves ──────────────────
		if (!FroxelFiltered.IsValid())
		{
			FroxelFiltered = RHI->CreateTexture(MakeFroxelDesc("Atmosphere.FroxelFiltered"));
			if (!FroxelFiltered.IsValid())
			{
				MAHO_LOG_ERROR("Atmosphere", "the Froxel filtered volume creation failed");
				return false;
			}
		}
		for (std::uint32_t Half = 0; Half < 2u; ++Half)
		{
			if (!FroxelHistory[Half].IsValid())
			{
				FroxelHistory[Half] = RHI->CreateTexture(MakeFroxelDesc(
					(Half == 0u) ? "Atmosphere.FroxelHistory0" : "Atmosphere.FroxelHistory1"));
				if (!FroxelHistory[Half].IsValid())
				{
					MAHO_LOG_ERROR("Atmosphere", "the Froxel history volume {} creation failed", Half);
					return false;
				}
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
	if (Config.Froxel.bEnable && VolumeBlocks.empty())
	{
		for (std::size_t Slot = 0; Slot < KAtmosphereParamSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KVolumeBlockBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "Atmosphere.VolumeBlock";
			VolumeBlocks.push_back(RHI->CreateBuffer(Desc));
			if (!VolumeBlocks.back().IsValid())
			{
				MAHO_LOG_ERROR("Atmosphere", "volume uniform slot {} creation failed", Slot);
				return false;
			}
		}
	}
	if (Config.Froxel.bEnable && LocalLightBuffers.empty())
	{
		for (std::size_t Slot = 0; Slot < KAtmosphereParamSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KLocalLightBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "Atmosphere.LocalLights";
			LocalLightBuffers.push_back(RHI->CreateBuffer(Desc));
			if (!LocalLightBuffers.back().IsValid())
			{
				MAHO_LOG_ERROR("Atmosphere", "local light SSBO slot {} creation failed", Slot);
				return false;
			}
		}
	}

	// ── The compute kernels (precompiled programs from `ShaderLibrary.bin`, acquired BY ID) ─────────
	//
	// `UniformCount` is 2 for every Wave 2B.2 kernel (the frozen `FAtmosphereGpuFrame` at `binding = 0`
	// plus the volume block at `binding = 1`); `StorageBufferCount` is 1 only for the scatter kernel,
	// which reads the local light SSBO at `binding = 12`.
	//
	// The `DebugName` is the PIPELINE's name and is deliberately separate from the program id: they read
	// differently on purpose (`Atmosphere.TransmittanceLUT` is the bake pass, `Atmosphere.Transmittance` is
	// the module), so a log line says which of the two failed.
	Maho::IShaderProgramLibrary* ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("Atmosphere",
			"the LUT / Froxel kernels cannot be acquired: no IShaderProgramLibrary is installed");
		return false;
	}
	const auto Compile = [this, ShaderLib](const Maho::FProgramId& ProgramId, const char* DebugName,
								std::uint32_t SampledCount, std::uint32_t StorageImageCount,
								std::uint32_t UniformCount, std::uint32_t StorageBufferCount)
		-> Maho::FRHIComputePipelineHandle
	{
		std::vector<std::uint32_t> Spirv;
		std::string                Diagnostic;
		if (!ShaderLib->AcquireProgramForDevice(ProgramId, Maho::EShaderStageType::Compute, {}, Spirv,
				nullptr, &Diagnostic)
			|| Spirv.empty())
		{
			MAHO_LOG_ERROR("Atmosphere",
				"the {} kernel could not be acquired from `ShaderLibrary.bin`: {}", DebugName,
				Diagnostic);
			return {};
		}
		Maho::FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv               = Spirv;
		Desc.PushConstantBytes          = 0;
		Desc.UniformBindingCount        = UniformCount;
		Desc.SampledTextureBindingCount = SampledCount;
		Desc.StorageBufferBindingCount  = StorageBufferCount;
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
		TransmittancePipeline = Compile(KTransmittanceProgram, "Atmosphere.TransmittanceLUT", 0u, 1u, 1u,
			0u);
		if (!TransmittancePipeline.IsValid())
		{
			return false;
		}
	}
	if (!MultiScatteringPipeline.IsValid())
	{
		MultiScatteringPipeline = Compile(KMultiScatteringProgram, "Atmosphere.MultiScatteringLUT", 1u,
			1u, 1u, 0u);
		if (!MultiScatteringPipeline.IsValid())
		{
			return false;
		}
	}
	if (!SkyViewPipeline.IsValid())
	{
		SkyViewPipeline = Compile(KSkyViewProgram, "Atmosphere.SkyViewLUT", 2u, 1u, 1u, 0u);
		if (!SkyViewPipeline.IsValid())
		{
			return false;
		}
	}
	if (Config.AerialPerspective.bEnable && !AerialPerspectivePipeline.IsValid())
	{
		// 2 sampled LUTs (transmittance + multi-scattering) + 1 storage image (the AP volume) +
		// 2 uniforms (the frozen frame block at 0, the LUT block at 1).
		AerialPerspectivePipeline = Compile(KAerialPerspectiveProgram, "Atmosphere.AerialPerspectiveLUT",
			2u, 1u, 2u, 0u);
		if (!AerialPerspectivePipeline.IsValid())
		{
			return false;
		}
	}
	if (Config.Froxel.bEnable)
	{
		if (!FroxelScatterPipeline.IsValid())
		{
			// 1 sampled texture (the CSM atlas) + 1 storage buffer (the local light SSBO) + 2 uniforms.
			FroxelScatterPipeline = Compile(KFroxelScatterProgram, "Atmosphere.FroxelScatter", 1u, 1u, 2u,
				1u);
			if (!FroxelScatterPipeline.IsValid())
			{
				return false;
			}
		}
		if (!FroxelTemporalPipeline.IsValid())
		{
			// 2 sampled volumes (this frame's scatter, last frame's history) + 2 uniforms.
			FroxelTemporalPipeline = Compile(KFroxelTemporalProgram, "Atmosphere.FroxelTemporal", 2u, 1u,
				2u, 0u);
			if (!FroxelTemporalPipeline.IsValid())
			{
				return false;
			}
		}
		if (!FroxelSpatialPipeline.IsValid())
		{
			// 1 sampled volume (the resolved scatter) + 2 uniforms.
			FroxelSpatialPipeline = Compile(KFroxelSpatialProgram, "Atmosphere.FroxelSpatial", 1u, 1u, 2u,
				0u);
			if (!FroxelSpatialPipeline.IsValid())
			{
				return false;
			}
		}
		if (!FroxelIntegratePipeline.IsValid())
		{
			FroxelIntegratePipeline = Compile(KFroxelIntegrateProgram, "Atmosphere.FroxelIntegrated", 1u,
				1u, 1u, 0u);
			if (!FroxelIntegratePipeline.IsValid())
			{
				return false;
			}
		}
	}

	if (!EnsureVolumeFallback(*RHI))
	{
		return false;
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

bool FAtmosphereModule::EnsureVolumeFallback(Maho::IRHI& Rhi)
{
	if (VolumeFallback.IsValid())
	{
		return true;
	}
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = 1;
	Desc.Height    = 1;
	Desc.Depth     = 1;
	Desc.MipLevels = 1;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
	Desc.DebugName = "Atmosphere.VolumeFallback";
	VolumeFallback = Rhi.CreateTexture(Desc);
	if (!VolumeFallback.IsValid())
	{
		MAHO_LOG_ERROR("Atmosphere", "the 1x1x1 neutral volume fallback creation failed");
		return false;
	}
	// ONE blocking upload, at Initialize only: the neutral texel `(0, 0, 0, 1)` composites as
	// `SceneColor * 1 + 0` (the identity), so a disabled Froxel / AP volume costs nothing and the
	// descriptors the ApplyFog pipeline binds are never null or stale-layout.
	const std::array<std::byte, 8> Neutral{
		std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 },
		std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x3C } };
	if (!Rhi.UploadTexture(VolumeFallback,
			std::span<const std::byte>(Neutral.data(), Neutral.size()), {},
			Maho::ERHITextureState::ShaderRead))
	{
		MAHO_LOG_ERROR("Atmosphere", "the 1x1x1 neutral volume fallback upload failed");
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
	VolumeCursor = 0;
	LocalLightCursor = 0;
	bTransmittanceShaderRead   = false;
	bMultiScatteringShaderRead = false;
	bSkyViewShaderRead         = false;
	bFroxelScatterShaderRead   = false;
	bFroxelIntegratedShaderRead = false;
	bFroxelFilteredShaderRead  = false;
	bFroxelHistoryShaderRead[0] = false;
	bFroxelHistoryShaderRead[1] = false;
	bAerialPerspectiveShaderRead = false;
	bAerialPerspectiveReady = false;
	AerialPerspectiveViewProj = Maho::FMat4{};
	FroxelHistoryIndex = 0;
	bFroxelHistoryValid = false;
	bLastHistoryReset = false;
	bHaveLastViewProj = false;
	LastViewProj = Maho::FMat4{};
	CurrentFrameLightCount = 0;
	bTemporalThisFrame = false;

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
	// Wave 2A: the IBL owns its own cubemaps / LUT / SSBO / staging buffer; this is its ONLY teardown
	// (idempotent, and it also clears its pipeline handles from the renderer's PSO cache).
	SkyIbl.Shutdown(Rhi);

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
	if (FroxelFiltered.IsValid())
	{
		Rhi.DestroyTexture(FroxelFiltered);
	}
	FroxelFiltered = {};
	for (Maho::FRHITextureHandle& History : FroxelHistory)
	{
		if (History.IsValid())
		{
			Rhi.DestroyTexture(History);
		}
		History = {};
	}
	if (ShadowFallback.IsValid())
	{
		Rhi.DestroyTexture(ShadowFallback);
	}
	ShadowFallback = {};
	if (AerialPerspectiveLut.IsValid())
	{
		Rhi.DestroyTexture(AerialPerspectiveLut);
	}
	AerialPerspectiveLut = {};
	if (VolumeFallback.IsValid())
	{
		Rhi.DestroyTexture(VolumeFallback);
	}
	VolumeFallback = {};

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
	for (Maho::FRHIBufferHandle& Block : VolumeBlocks)
	{
		if (Block.IsValid())
		{
			Rhi.DestroyBuffer(Block);
		}
		Block = {};
	}
	VolumeBlocks.clear();
	for (Maho::FRHIBufferHandle& Lights : LocalLightBuffers)
	{
		if (Lights.IsValid())
		{
			Rhi.DestroyBuffer(Lights);
		}
		Lights = {};
	}
	LocalLightBuffers.clear();

	// The compute / graphics pipelines came out of the RENDERER's PSO cache
	// (`GetOrCreate*Pipeline`), so they are NOT destroyed here: the renderer owns them and releases them in
	// its own shutdown. Clearing the handles keeps this module from binding a stale one.
	TransmittancePipeline    = {};
	MultiScatteringPipeline  = {};
	SkyViewPipeline          = {};
	FroxelScatterPipeline    = {};
	FroxelTemporalPipeline   = {};
	FroxelSpatialPipeline    = {};
	FroxelIntegratePipeline  = {};
	AerialPerspectivePipeline = {};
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
	VolumeCursor = 0;
	LocalLightCursor = 0;
	bTransmittanceShaderRead    = false;
	bMultiScatteringShaderRead  = false;
	bSkyViewShaderRead          = false;
	bFroxelScatterShaderRead    = false;
	bFroxelIntegratedShaderRead = false;
	bFroxelFilteredShaderRead   = false;
	bFroxelHistoryShaderRead[0] = false;
	bFroxelHistoryShaderRead[1] = false;
	bAerialPerspectiveShaderRead = false;
	bAerialPerspectiveReady = false;
	AerialPerspectiveViewProj = Maho::FMat4{};
	FroxelHistoryIndex = 0;
	bFroxelHistoryValid = false;
	bLastHistoryReset = false;
	bHaveLastViewProj = false;
	LastViewProj = Maho::FMat4{};
	CurrentFrameLightCount = 0;
	bTemporalThisFrame = false;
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
	OutUniforms.OzoneAbsorption = Maho::FVec4{ Params.OzoneAbsorption,
		(std::max)(Config.AerialPerspective.StartDepthKm, 0.0f) };
	OutUniforms.SunDirection    = Maho::FVec4{ Sun, (std::max)(Params.SunAngularRadiusRad, 0.0f) };
	// `w` is the ground albedo the multi-scattering kernel bounces, reduced to Rec.709 luminance because the
	// channel is one scalar (see `AtmosphereGroundAlbedoLuminance`). It used to be a written-in `0.2` while
	// `Params.GroundAlbedo` was `(void)`-discarded, i.e. the block carried a number no caller could influence.
	OutUniforms.Geometry        = Maho::FVec4{ (std::max)(Params.PlanetRadiusKm, 1.0f),
		(std::max)(Params.AtmosphereRadiusKm, Params.PlanetRadiusKm + 1.0f),
		(std::max)(Params.CameraAltitudeKm, 0.0f),
		Maho::AtmosphereGroundAlbedoLuminance(Params.GroundAlbedo) };
	OutUniforms.SunIlluminance   = Maho::FVec4{ Params.SunIlluminance, 1.0f };
	OutUniforms.MultiScattering  = Maho::FVec4{
		static_cast<float>(Maho::KAtmosphereMultiScatteringDirections),
		static_cast<float>(Maho::KAtmosphereMultiScatteringDirections), 32.0f,
		(std::max)(Config.AerialPerspective.DepthSliceLengthKm, 0.001f) };
}

Maho::FRHIBufferHandle FAtmosphereModule::AcquireLutBlock()
{
	if (LutBlocks.empty() || !RHI)
	{
		return {};
	}
	const Maho::FRHIBufferHandle Block = bTrackingFrame
		? Maho::AcquireFrameUpload(*RHI, LutBlocks, KAtmosphereParamSlots, AdmittedSlot, LutCursor,
			{ KLutBlockBytes, Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst,
				Maho::ERHIMemoryUsage::CpuToGpu, "Atmosphere.Lut" })
		: LutBlocks[LutCursor % KAtmosphereParamSlots];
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
	if (FrameBlocks.empty() || !bFrameValid || !RHI)
	{
		return {};
	}
	const Maho::FRHIBufferHandle Block = bTrackingFrame
		? Maho::AcquireFrameUpload(*RHI, FrameBlocks, KAtmosphereParamSlots, AdmittedSlot, FrameCursor,
			{ KFrameBlockBytes, Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst,
				Maho::ERHIMemoryUsage::CpuToGpu, "Atmosphere.Frame" })
		: FrameBlocks[FrameCursor % KAtmosphereParamSlots];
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

Maho::FRHIBufferHandle FAtmosphereModule::UploadFrameBlock(const Maho::FAtmosphereFrameDesc& FrameDesc,
	bool bCompositeSkyOnFarDepth, bool bApplyAerialPerspective)
{
	if (FrameBlocks.empty() || RHI == nullptr)
	{
		return {};
	}
	const Maho::FRHIBufferHandle Block = bTrackingFrame
		? Maho::AcquireFrameUpload(*RHI, FrameBlocks, KAtmosphereParamSlots, AdmittedSlot, FrameCursor,
			{ KFrameBlockBytes, Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst,
				Maho::ERHIMemoryUsage::CpuToGpu, "Atmosphere.Frame" })
		: FrameBlocks[FrameCursor % KAtmosphereParamSlots];
	++FrameCursor;
	if (!Block.IsValid())
	{
		return {};
	}
	Maho::FAtmosphereGpuFrame Frame{};
	if (!BuildGpuFrameForPass(FrameDesc, bCompositeSkyOnFarDepth, bApplyAerialPerspective, Frame))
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 2B.2 -- the volume block, the local light SSBO and the temporal state machine
// ══════════════════════════════════════════════════════════════════════════════════════════════════

Maho::FMat4 FAtmosphereModule::ResolvePrevViewProj(const Maho::FAtmosphereFrameDesc& InFrame) const noexcept
{
	// A host rendering several views off one module passes the previous view explicitly. Otherwise the
	// matrix the module recorded on the last volume it rendered is the correct answer for the
	// single-view case, and it costs the host nothing.
	bool bIdentity = true;
	for (int Index = 0; Index < 16; ++Index)
	{
		const float Expected = ((Index % 5) == 0) ? 1.0f : 0.0f;
		if (InFrame.PrevViewProj.M[Index] != Expected)
		{
			bIdentity = false;
			break;
		}
	}
	if (!bIdentity)
	{
		return InFrame.PrevViewProj;
	}
	return bHaveLastViewProj ? LastViewProj : InFrame.ViewProj;
}

bool FAtmosphereModule::ResolveTemporalState(const Maho::FAtmosphereFrameDesc& InFrame) noexcept
{
	bTemporalThisFrame = Config.Froxel.bEnable && InFrame.bEnableTemporalReprojection
		&& FroxelHistory[0].IsValid() && FroxelHistory[1].IsValid();
	// ADOPT-THE-CURRENT-FRAME conditions: the very first temporal frame (nothing has been written yet), an
	// explicit reset (a camera cut / a level load), or a zero weight (which IS "no history", but still
	// exercises the resolve pass so the weight stays testable).
	bLastHistoryReset = !bTemporalThisFrame || InFrame.bResetVolumetricFogHistory || !bFroxelHistoryValid
		|| !(InFrame.TemporalBlendWeight > 0.0f);
	return bTemporalThisFrame;
}

std::uint32_t FAtmosphereModule::SnapshotLocalLights(
	std::span<const Maho::FAtmosphereLocalLightDesc> Lights) noexcept
{
	const std::size_t Kept = (std::min)(Lights.size(),
		static_cast<std::size_t>(Maho::KAtmosphereMaxLocalLights));
	for (std::size_t Index = 0; Index < Kept; ++Index)
	{
		CurrentFrameLights[Index] = Lights[Index];
	}
	return static_cast<std::uint32_t>(Kept);
}

Maho::FRHIBufferHandle FAtmosphereModule::UploadVolumeBlock(
	const Maho::FAtmosphereFrameDesc& InFrame, std::uint32_t LocalLightCount)
{
	if (VolumeBlocks.empty() || RHI == nullptr)
	{
		return {};
	}
	const Maho::FRHIBufferHandle Block = bTrackingFrame
		? Maho::AcquireFrameUpload(*RHI, VolumeBlocks, KAtmosphereParamSlots, AdmittedSlot, VolumeCursor,
			{ KVolumeBlockBytes, Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst,
				Maho::ERHIMemoryUsage::CpuToGpu, "Atmosphere.Volume" })
		: VolumeBlocks[VolumeCursor % KAtmosphereParamSlots];
	++VolumeCursor;
	if (!Block.IsValid())
	{
		return {};
	}

	Maho::FAtmosphereVolumeGpuParams Volume{};
	Volume.PrevViewProj = ResolvePrevViewProj(InFrame);
	Volume.TemporalParams = Maho::FVec4{ (std::max)(0.0f, (std::min)(InFrame.TemporalBlendWeight, 0.98f)),
		bTemporalThisFrame ? 1.0f : 0.0f, bLastHistoryReset ? 1.0f : 0.0f,
		static_cast<float>(InFrame.FrameIndex) };
	Volume.LocalLightParams = Maho::FVec4{
		static_cast<float>((std::min)(LocalLightCount, Maho::KAtmosphereMaxLocalLights)),
		(std::max)(-0.99f, (std::min)(InFrame.MieAnisotropyG, 0.99f)),
		Maho::AtmosphereHaltonZJitterCpu(InFrame.FrameIndex), bLastHistoryReset ? 1.0f : 0.0f };
	Volume.FroxelVolume = Maho::FVec4{ static_cast<float>(Config.Froxel.GridWidth),
		static_cast<float>(Config.Froxel.GridHeight), static_cast<float>(Config.Froxel.GridDepth),
		(std::max)(0.0f, (std::min)(InFrame.SpatialFilterStrength, 1.0f)) };

	if (!RHI->UploadBuffer(Block, std::as_bytes(std::span<const Maho::FAtmosphereVolumeGpuParams>(
			&Volume, 1))))
	{
		MAHO_LOG_ERROR("Atmosphere", "the volume uniform block upload failed");
		return {};
	}
	return Block;
}

Maho::FRHIBufferHandle FAtmosphereModule::AcquireLocalLightBuffer(
	std::span<const Maho::FAtmosphereLocalLightDesc> Lights, std::uint32_t& OutCount)
{
	OutCount = 0;
	if (LocalLightBuffers.empty() || RHI == nullptr)
	{
		return {};
	}
	const Maho::FRHIBufferHandle Buffer = bTrackingFrame
		? Maho::AcquireFrameUpload(*RHI, LocalLightBuffers, KAtmosphereParamSlots, AdmittedSlot, LocalLightCursor,
			{ KLocalLightBytes, Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst,
				Maho::ERHIMemoryUsage::CpuToGpu, "Atmosphere.LocalLight" })
		: LocalLightBuffers[LocalLightCursor % KAtmosphereParamSlots];
	++LocalLightCursor;
	if (!Buffer.IsValid())
	{
		return {};
	}

	// The WHOLE blob is uploaded every frame, the zeroed tail included: the kernel indexes the SSBO
	// directly with a count, so a stale tail would be a light that was removed yesterday still glowing.
	std::array<Maho::FAtmosphereLocalLightGpu, Maho::KAtmosphereMaxLocalLights> Packed{};
	const std::size_t Kept = (std::min)(Lights.size(),
		static_cast<std::size_t>(Maho::KAtmosphereMaxLocalLights));
	for (std::size_t Index = 0; Index < Kept; ++Index)
	{
		Packed[Index] = Maho::AtmosphereDetail::PackLocalLight(Lights[Index]);
	}
	if (!RHI->UploadBuffer(Buffer, std::as_bytes(std::span<const Maho::FAtmosphereLocalLightGpu>(
			Packed.data(), Packed.size()))))
	{
		MAHO_LOG_ERROR("Atmosphere", "the local light SSBO upload failed");
		return {};
	}
	OutCount = static_cast<std::uint32_t>(Kept);
	Stats.LocalLightInjections += static_cast<std::uint64_t>(Kept);
	return Buffer;
}

bool FAtmosphereModule::IsAerialPerspectiveReadyFor(const Maho::FMat4& ViewProj) const noexcept
{
	if (!bAerialPerspectiveReady || !Config.AerialPerspective.bEnable || !AerialPerspectiveLut.IsValid()
		|| !bAerialPerspectiveShaderRead)
	{
		return false;
	}
	for (int Index = 0; Index < 16; ++Index)
	{
		if (ViewProj.M[Index] != AerialPerspectiveViewProj.M[Index])
		{
			return false;
		}
	}
	return true;
}

bool FAtmosphereModule::BuildGpuFrame(const Maho::FAtmosphereFrameDesc& Desc,
	Maho::FAtmosphereGpuFrame& OutFrame) const
{
	return BuildGpuFrameForPass(Desc, false, true, OutFrame);
}

bool FAtmosphereModule::BuildGpuFrameForPass(const Maho::FAtmosphereFrameDesc& Desc,
	bool bCompositeSkyOnFarDepth, bool bApplyAerialPerspective,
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
	const bool bAerialPerspectiveActive = bApplyAerialPerspective
		&& IsAerialPerspectiveReadyFor(Desc.ViewProj);

	OutFrame = Maho::FAtmosphereGpuFrame{};
	OutFrame.ViewProj       = Desc.ViewProj;
	// `.w` carries the fog pass's sky-composite switch (0 = legacy "sky pixels keep SceneColor");
	// no shader ever read `CameraPosition.w` before (they all use `.xyz`).
	OutFrame.CameraPosition = Maho::FVec4{ Desc.CameraPosition, bCompositeSkyOnFarDepth ? 1.0f : 0.0f };
	OutFrame.CameraRight    = Maho::FVec4{ Desc.CameraRight, (std::max)(Desc.TanHalfFovX, 1.0e-4f) };
	OutFrame.CameraUp       = Maho::FVec4{ Desc.CameraUp, (std::max)(Desc.TanHalfFovY, 1.0e-4f) };
	// `.w` carries the Camera Aerial Perspective start depth (km); `.w` used to be 0.0 and no shader
	// read it except as part of `AtmosphereViewRay` (which uses `.xyz`).
	OutFrame.CameraForward  = Maho::FVec4{ Desc.CameraForward,
		(std::max)(Config.AerialPerspective.StartDepthKm, 0.0f) };
	OutFrame.SunDirection   = Maho::FVec4{ Sun, (std::max)(Params.SunAngularRadiusRad, 0.0f) };
	OutFrame.SunIlluminance = Maho::FVec4{ Desc.SunIlluminance, 1.0f };
	OutFrame.HeightFog      = Maho::FVec4{ (std::max)(FogParams.BaseDensity, 0.0f),
		(std::max)(FogParams.HeightFalloff, 0.0f), FogParams.ReferenceHeight,
		(std::max)(0.0f, (std::min)(FogParams.MaxOpacity, 1.0f)) };
	OutFrame.HeightFogColor = Maho::FVec4{ FogParams.InscatteringColor,
		(std::max)(FogParams.StartDistance, 0.0f) };
	OutFrame.DirectionalColor = Maho::FVec4{ FogParams.DirectionalInscatteringColor,
		(std::max)(FogParams.DirectionalInscatteringExponent, 1.0f) };
	// The Froxel volume is *usable* only once a render wrote it: `FroxelParams.w` tells the fog pass
	// whether to take the volume path, and a texture that was never written must not be sampled.
	const bool bFroxelActive = Config.Froxel.bEnable && FroxelIntegrated.IsValid()
		&& bFroxelIntegratedShaderRead;
	OutFrame.FroxelParams = Maho::FVec4{ Config.Froxel.NearMeters, Config.Froxel.FarMeters,
		(std::max)(-0.99f, (std::min)(Desc.MieAnisotropyG, 0.99f)), bFroxelActive ? 1.0f : 0.0f };
	// `.w` carries the Camera Aerial Perspective depth resolution (0 = do not sample the AP volume).
	OutFrame.FroxelGrid = Maho::FVec4{ static_cast<float>(Config.Froxel.GridWidth),
		static_cast<float>(Config.Froxel.GridHeight), static_cast<float>(Config.Froxel.GridDepth),
		bAerialPerspectiveActive ? static_cast<float>(Config.AerialPerspective.GridDepth) : 0.0f };
	OutFrame.CsmParams   = Maho::FVec4{ static_cast<float>(Desc.CascadeCount), 2.0f,
		static_cast<float>(Config.Csm.ShadowMapResolution), Config.Csm.FadeFraction };
	// `.w` carries the Camera Aerial Perspective depth slice length (km); `.w` used to be 0.0.
	OutFrame.DepthParams = Maho::FVec4{ NearZ, FarZ, NearZ / FarZ,
		(std::max)(Config.AerialPerspective.DepthSliceLengthKm, 0.001f) };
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
	List.BindUniformBuffer(Maho::KAtmosphereLutUniformBinding, Block);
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
	List.BindUniformBuffer(Maho::KAtmosphereLutUniformBinding, Block);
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
	List.BindUniformBuffer(Maho::KAtmosphereLutUniformBinding, Block);
	List.BindSampledTexture(0, SampledTransmittance, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, SampledMultiScattering, Maho::ERHISamplerType::LinearClamp);
	List.BindStorageTexture(0, SkyViewLut);
	const std::uint32_t GroupsX = (Config.SkyViewWidth + 7u) / 8u;
	const std::uint32_t GroupsY = (Config.SkyViewHeight + 7u) / 8u;
	List.Dispatch(GroupsX, GroupsY, 1);
}

void FAtmosphereModule::RecordFroxelScatterDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Block, Maho::FRHIBufferHandle VolumeBlock,
	Maho::FRHITextureHandle SampledShadow, Maho::FRHIBufferHandle LocalLightBuffer)
{
	if (!FroxelScatterPipeline.IsValid() || !Block.IsValid() || !VolumeBlock.IsValid()
		|| !FroxelScatter.IsValid())
	{
		return;
	}
	List.BindComputePipeline(FroxelScatterPipeline);
	List.BindUniformBuffer(Maho::KAtmosphereFrameUniformBinding, Block);
	List.BindUniformBuffer(Maho::KAtmosphereVolumeUniformBinding, VolumeBlock);
	List.BindSampledTexture(0, SampledShadow, Maho::ERHISamplerType::NearestClamp);
	// The light table is ALWAYS bound, even for a frame with zero lights: the descriptor-set layout the
	// pipeline declares has the slot, and an unwritten SSBO descriptor the shader statically indexes is a
	// validation error, not a "no lights" fallback.
	List.BindStorageBuffer(0, LocalLightBuffer);
	List.BindStorageTexture(0, FroxelScatter);
	const std::uint32_t GroupsX = (Config.Froxel.GridWidth + 3u) / 4u;
	const std::uint32_t GroupsY = (Config.Froxel.GridHeight + 3u) / 4u;
	const std::uint32_t GroupsZ = (Config.Froxel.GridDepth + 3u) / 4u;
	List.Dispatch(GroupsX, GroupsY, GroupsZ);
}

void FAtmosphereModule::RecordFroxelTemporalDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Block, Maho::FRHIBufferHandle VolumeBlock,
	Maho::FRHITextureHandle SampledCurrent, Maho::FRHITextureHandle SampledHistory,
	Maho::FRHITextureHandle Target)
{
	if (!FroxelTemporalPipeline.IsValid() || !Block.IsValid() || !VolumeBlock.IsValid()
		|| !Target.IsValid() || !SampledCurrent.IsValid() || !SampledHistory.IsValid())
	{
		return;
	}
	List.BindComputePipeline(FroxelTemporalPipeline);
	List.BindUniformBuffer(Maho::KAtmosphereFrameUniformBinding, Block);
	List.BindUniformBuffer(Maho::KAtmosphereVolumeUniformBinding, VolumeBlock);
	List.BindSampledTexture(0, SampledCurrent, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(1, SampledHistory, Maho::ERHISamplerType::LinearClamp);
	List.BindStorageTexture(0, Target);
	const std::uint32_t GroupsX = (Config.Froxel.GridWidth + 3u) / 4u;
	const std::uint32_t GroupsY = (Config.Froxel.GridHeight + 3u) / 4u;
	const std::uint32_t GroupsZ = (Config.Froxel.GridDepth + 3u) / 4u;
	List.Dispatch(GroupsX, GroupsY, GroupsZ);
}

void FAtmosphereModule::RecordFroxelSpatialDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Block, Maho::FRHIBufferHandle VolumeBlock,
	Maho::FRHITextureHandle SampledSource)
{
	if (!FroxelSpatialPipeline.IsValid() || !Block.IsValid() || !VolumeBlock.IsValid()
		|| !FroxelFiltered.IsValid() || !SampledSource.IsValid())
	{
		return;
	}
	List.BindComputePipeline(FroxelSpatialPipeline);
	List.BindUniformBuffer(Maho::KAtmosphereFrameUniformBinding, Block);
	List.BindUniformBuffer(Maho::KAtmosphereVolumeUniformBinding, VolumeBlock);
	List.BindSampledTexture(0, SampledSource, Maho::ERHISamplerType::NearestClamp);
	List.BindStorageTexture(0, FroxelFiltered);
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
	List.BindUniformBuffer(Maho::KAtmosphereFrameUniformBinding, Block);
	List.BindSampledTexture(0, SampledScatter, Maho::ERHISamplerType::NearestClamp);
	List.BindStorageTexture(0, FroxelIntegrated);
	const std::uint32_t GroupsX = (Config.Froxel.GridWidth + 7u) / 8u;
	const std::uint32_t GroupsY = (Config.Froxel.GridHeight + 7u) / 8u;
	List.Dispatch(GroupsX, GroupsY, 1);
}

void FAtmosphereModule::RecordAerialPerspectiveDispatch(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle FrameBlock, Maho::FRHIBufferHandle LutBlock)
{
	if (!AerialPerspectivePipeline.IsValid() || !FrameBlock.IsValid() || !LutBlock.IsValid()
		|| !AerialPerspectiveLut.IsValid() || !TransmittanceLut.IsValid()
		|| !MultiScatteringLut.IsValid())
	{
		return;
	}
	List.BindComputePipeline(AerialPerspectivePipeline);
	List.BindUniformBuffer(Maho::KAtmosphereFrameUniformBinding, FrameBlock);
	List.BindUniformBuffer(Maho::KAtmosphereAerialLutBinding, LutBlock);
	List.BindSampledTexture(0, TransmittanceLut, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, MultiScatteringLut, Maho::ERHISamplerType::LinearClamp);
	List.BindStorageTexture(0, AerialPerspectiveLut);
	const std::uint32_t GroupsX = (Config.AerialPerspective.GridWidth + 3u) / 4u;
	const std::uint32_t GroupsY = (Config.AerialPerspective.GridHeight + 3u) / 4u;
	const std::uint32_t GroupsZ = (Config.AerialPerspective.GridDepth + 3u) / 4u;
	List.Dispatch(GroupsX, GroupsY, GroupsZ);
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

bool FAtmosphereModule::UpdateSkyIbl(Maho::IRHI& Rhi, Maho::IRHICommandList& List)
{
	// DEFAULT-OFF: no IBL config => no GPU work, no resource, no pipeline. This is the zero-cost
	// contract every pre-Wave-2A caller relies on.
	if (!Config.Ibl.bEnable)
	{
		return true;
	}
	if (!bInitialized || !SkyIbl.IsInitialized() || !SkyViewLut.IsValid())
	{
		return false;
	}
	// The capture samples `SkyViewLut` through the `sampler2D` binding, so it must be in ShaderRead --
	// `UpdatePrecomputedLuts` leaves it there; a caller that skipped it is refused rather than
	// sampling an unwritten LUT.
	if (!bSkyViewShaderRead)
	{
		return false;
	}
	return SkyIbl.Update(Rhi, List, SkyViewLut);
}

bool FAtmosphereModule::RenderAerialPerspectiveVolume(const Maho::FAtmosphereFrameDesc& FrameDesc,
	Maho::IRHI& Rhi, Maho::IRHICommandList& List)
{
	(void)Rhi;
	if (!bInitialized || !Config.AerialPerspective.bEnable || !AerialPerspectiveLut.IsValid()
		|| !AerialPerspectivePipeline.IsValid() || !TransmittanceLut.IsValid()
		|| !MultiScatteringLut.IsValid())
	{
		return false;
	}
	// The bake samples both LUTs: they must already be in `ShaderRead` (`UpdatePrecomputedLuts` first).
	if (!bTransmittanceShaderRead || !bMultiScatteringShaderRead)
	{
		return false;
	}
	const Maho::FRHIBufferHandle FrameBlock = UploadFrameBlock(FrameDesc);
	if (!FrameBlock.IsValid())
	{
		return false;
	}
	const Maho::FRHIBufferHandle LutBlock = AcquireLutBlock();
	if (!LutBlock.IsValid())
	{
		return false;
	}

	const Maho::ERHITextureState OldState = bAerialPerspectiveShaderRead
		? Maho::ERHITextureState::ShaderRead
		: Maho::ERHITextureState::Undefined;
	List.TransitionTexture(AerialPerspectiveLut, OldState, Maho::ERHITextureState::StorageWrite);
	RecordAerialPerspectiveDispatch(List, FrameBlock, LutBlock);
	List.TransitionTexture(AerialPerspectiveLut, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bAerialPerspectiveShaderRead = true;
	bAerialPerspectiveReady = true;
	AerialPerspectiveViewProj = FrameDesc.ViewProj;
	++Stats.AerialPerspectiveUpdates;
	return true;
}

bool FAtmosphereModule::RenderFroxelVolume(const Maho::FAtmosphereFrameDesc& FrameDesc, Maho::IRHI& Rhi,
	Maho::IRHICommandList& List)
{
	(void)Rhi;
	if (!bInitialized || !Config.Froxel.bEnable || !FroxelScatter.IsValid()
		|| !FroxelIntegrated.IsValid() || !FroxelFiltered.IsValid())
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

	// ── The Wave 2B.2 state machine: lights -> volume block -> the temporal decision ─────────────────
	std::uint32_t LightCount = 0;
	const Maho::FRHIBufferHandle LightBuffer = AcquireLocalLightBuffer(FrameDesc.LocalLights, LightCount);
	if (!LightBuffer.IsValid())
	{
		return false;
	}
	const bool bTemporal = ResolveTemporalState(FrameDesc);
	const Maho::FRHIBufferHandle VolumeBlock = UploadVolumeBlock(FrameDesc, LightCount);
	if (!VolumeBlock.IsValid())
	{
		return false;
	}

	// The PREVIOUS view-projection is latched at the END of the record, so the reprojection of the NEXT
	// frame maps onto THIS frame's grid -- which is the only thing a reprojection may mean.

	// ── 1) Scatter: the sun, the CSM and every local light, into the raw voxel volume ───────────────
	const Maho::ERHITextureState ScatterOld = bFroxelScatterShaderRead
		? Maho::ERHITextureState::ShaderRead
		: Maho::ERHITextureState::Undefined;
	List.TransitionTexture(FroxelScatter, ScatterOld, Maho::ERHITextureState::StorageWrite);
	RecordFroxelScatterDispatch(List, Block, VolumeBlock, Shadow, LightBuffer);
	List.TransitionTexture(FroxelScatter, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bFroxelScatterShaderRead = true;

	// ── 2) Temporal resolve (optional): reproject the history, clamp it, blend it ──────────────────
	Maho::FRHITextureHandle Resolved = FroxelScatter;
	if (bTemporal)
	{
		const std::uint32_t ReadIndex  = FroxelHistoryIndex;
		const std::uint32_t WriteIndex = 1u - ReadIndex;

		// The history being READ is transitioned to `ShaderRead` even on a reset frame: the shader branches
		// on the uniform, but a descriptor bound in a layout the validation layer cannot prove is a warning
		// waiting to happen, and the transition is free.
		List.TransitionTexture(FroxelHistory[ReadIndex],
			bFroxelHistoryShaderRead[ReadIndex] ? Maho::ERHITextureState::ShaderRead
												: Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::ShaderRead);
		bFroxelHistoryShaderRead[ReadIndex] = true;

		List.TransitionTexture(FroxelHistory[WriteIndex],
			bFroxelHistoryShaderRead[WriteIndex] ? Maho::ERHITextureState::ShaderRead
												 : Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::StorageWrite);
		RecordFroxelTemporalDispatch(List, Block, VolumeBlock, FroxelScatter,
			FroxelHistory[ReadIndex], FroxelHistory[WriteIndex]);
		List.TransitionTexture(FroxelHistory[WriteIndex], Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		bFroxelHistoryShaderRead[WriteIndex] = true;

		FroxelHistoryIndex  = WriteIndex;
		bFroxelHistoryValid = true;
		Resolved            = FroxelHistory[WriteIndex];
		++Stats.FroxelTemporalResolves;
		if (bLastHistoryReset)
		{
			++Stats.FroxelHistoryResets;
		}
	}

	// ── 3) 3D spatial filter: the 3x3x1 neighbourhood, BEFORE the integration ───────────────────────
	List.TransitionTexture(FroxelFiltered,
		bFroxelFilteredShaderRead ? Maho::ERHITextureState::ShaderRead
								  : Maho::ERHITextureState::Undefined,
		Maho::ERHITextureState::StorageWrite);
	RecordFroxelSpatialDispatch(List, Block, VolumeBlock, Resolved);
	List.TransitionTexture(FroxelFiltered, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bFroxelFilteredShaderRead = true;
	++Stats.FroxelSpatialFilters;

	// ── 4) Integrate: the filtered volume, Beer-Lambert, one column per invocation ──────────────────
	const Maho::ERHITextureState IntegratedOld = bFroxelIntegratedShaderRead
		? Maho::ERHITextureState::ShaderRead
		: Maho::ERHITextureState::Undefined;
	List.TransitionTexture(FroxelIntegrated, IntegratedOld, Maho::ERHITextureState::StorageWrite);
	RecordFroxelIntegrateDispatch(List, Block, FroxelFiltered);
	List.TransitionTexture(FroxelIntegrated, Maho::ERHITextureState::StorageWrite,
		Maho::ERHITextureState::ShaderRead);
	bFroxelIntegratedShaderRead = true;

	// Latch this frame's view-projection for the NEXT frame's reprojection (only when the module owns the
	// previous matrix: an explicit `PrevViewProj` from the host always wins, and the latch still tracks the
	// current matrix so switching back to the implicit path stays correct).
	LastViewProj      = FrameDesc.ViewProj;
	bHaveLastViewProj = true;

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
	Maho::IShaderProgramLibrary* ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("Atmosphere",
			"the {} fullscreen stages cannot be acquired: no IShaderProgramLibrary is installed",
			DebugName);
		return {};
	}

	// The two stages are the SAME precompiled programs for every variant: the sky and the fog composite
	// share `Atmosphere.SkyPass.Vertex`, and differ only in which fragment module they fetch. Acquiring by
	// id (instead of assembling text) is what makes the pipeline below a pure descriptor of the device.
	const bool              bHasDepth = DepthFormat != Maho::ERHIFormat::Unknown;
	const Maho::FProgramId& FragmentProgram =
		bSkyShader ? KSkyPassFragmentProgram : KApplyFogFragmentProgram;
	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	std::string                VertexDiagnostic;
	std::string                FragmentDiagnostic;
	const bool bVertex = ShaderLib->AcquireProgramForDevice(KSkyPassVertexProgram,
		Maho::EShaderStageType::Vertex, {}, VertexSpirv, nullptr, &VertexDiagnostic);
	const bool bFragment = ShaderLib->AcquireProgramForDevice(FragmentProgram,
		Maho::EShaderStageType::Fragment, {}, FragmentSpirv, nullptr, &FragmentDiagnostic);
	if (!bVertex || !bFragment || VertexSpirv.empty() || FragmentSpirv.empty())
	{
		MAHO_LOG_ERROR("Atmosphere",
			"the {} fullscreen stages could not be acquired from `ShaderLibrary.bin`: {} {}", DebugName,
			VertexDiagnostic, FragmentDiagnostic);
		return {};
	}

	Maho::FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv     = VertexSpirv;
	Desc.FragmentSpirv   = FragmentSpirv;
	Desc.ColorFormat     = ColorFormat;
	Desc.DepthFormat     = bHasDepth ? DepthFormat : Maho::ERHIFormat::Unknown;
	Desc.PushConstantBytes      = 0;
	Desc.UniformBindingCount    = 1;
	// SkyPass: 1 sampler (SkyViewLut). ApplyFog: 5 samplers (SceneColor, Depth, FroxelIntegrated or its
	// fallback, AerialPerspectiveLut or its fallback, SkyViewLut).
	Desc.SampledTextureBindingCount = bSkyShader ? 1u : 5u;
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
	List.BindUniformBuffer(Maho::KAtmosphereFrameUniformBinding, Block);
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
		|| !Desc.ColorTarget.IsValid() || !SkyViewLut.IsValid() || !VolumeFallback.IsValid()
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
	const Maho::FRHIBufferHandle Block = UploadFrameBlock(Desc.Frame, Desc.bCompositeSkyOnFarDepth,
		Desc.bApplyAerialPerspective);
	if (!Block.IsValid())
	{
		return false;
	}
	// Both 3D samplers are ALWAYS bound: a disabled / not-yet-baked volume binds the 1x1x1 neutral
	// fallback (`rgb = 0, a = 1`), which composites as the identity. An unwritten descriptor the shader
	// statically reads would be a Validation error, not a "no fog" path.
	const Maho::FRHITextureHandle FroxelTexture =
		(Config.Froxel.bEnable && FroxelIntegrated.IsValid() && bFroxelIntegratedShaderRead)
		? FroxelIntegrated
		: VolumeFallback;
	const Maho::FRHITextureHandle AerialPerspectiveTexture =
		(Config.AerialPerspective.bEnable && AerialPerspectiveLut.IsValid() && bAerialPerspectiveShaderRead)
		? AerialPerspectiveLut
		: VolumeFallback;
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
	List.BindUniformBuffer(Maho::KAtmosphereFrameUniformBinding, Block);
	List.BindSampledTexture(0, Desc.SceneColor, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, Desc.DepthTexture, Maho::ERHISamplerType::NearestClamp);
	List.BindSampledTexture(2, FroxelTexture, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(3, AerialPerspectiveTexture, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(4, SkyViewLut, Maho::ERHISamplerType::LinearClamp);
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

void FAtmosphereModule::TrackFrame(Maho::IRDGBuilder& Graph, std::size_t Slot)
{
	if (bTrackingFrame) return;
	// The IBL owns its own layout-tracking flags, so it takes part in the same frame transaction
	// as the LUT / Froxel flags in `FAtmosphereSubmission`: a rejected graph must restore both.
	const auto IblTracking = SkyIbl.SnapshotTracking();
	Graph.OnFrameSubmitted([this, Saved = static_cast<FAtmosphereSubmission&>(*this), IblTracking]
		(const Maho::FRHIFrameReceipt& Receipt) mutable
	{
		bTrackingFrame = false;
		if (!Receipt.Epoch)
		{
			static_cast<FAtmosphereSubmission&>(*this) = Saved;
			SkyIbl.RestoreTracking(IblTracking);
		}
	});
	AdmittedSlot = Slot;
	LutCursor = FrameCursor = VolumeCursor = LocalLightCursor = 0;
	bTrackingFrame = true;
}

void FAtmosphereModule::SetupFramePasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	if (!bInitialized)
	{
		return;
	}
	(void)Adv;
	TrackFrame(RDG, Adv.Slot);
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

	// ── 2) The Froxel volume: scatter -> [temporal] -> spatial filter -> integrate ──────────────────
	if (Config.Froxel.bEnable && bFrameValid && FroxelScatter.IsValid() && FroxelIntegrated.IsValid()
		&& FroxelFiltered.IsValid())
	{
		const Maho::FRHIBufferHandle Block = AcquireFrameBlock();
		const Maho::FRHITextureHandle Shadow = CurrentFrame.ShadowMap.IsValid() ? CurrentFrame.ShadowMap
																			   : ShadowFallback;
		const Maho::FRHITextureHandle Scatter = FroxelScatter;
		const Maho::FRHITextureHandle Integrated = FroxelIntegrated;
		const Maho::FRHITextureHandle Filtered = FroxelFiltered;

		std::uint32_t LightCount = 0;
		const Maho::FRHIBufferHandle LightBuffer = AcquireLocalLightBuffer(CurrentFrame.LocalLights,
			LightCount);
		const bool bTemporal = ResolveTemporalState(CurrentFrame);
		const Maho::FRHIBufferHandle VolumeBlock = UploadVolumeBlock(CurrentFrame, LightCount);

		const std::uint32_t ReadIndex  = FroxelHistoryIndex;
		const std::uint32_t WriteIndex = 1u - ReadIndex;
		const Maho::FRHITextureHandle HistoryRead  = FroxelHistory[ReadIndex];
		const Maho::FRHITextureHandle HistoryWrite = FroxelHistory[WriteIndex];

		if (Block.IsValid() && Shadow.IsValid() && LightBuffer.IsValid() && VolumeBlock.IsValid())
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
			const Maho::FRDGTextureHandle FilteredGraph = RDG.ImportExternalTexture(
				"Atmosphere.FroxelFiltered", Filtered, MakeFroxelDesc("Atmosphere.FroxelFiltered"),
				bFroxelFilteredShaderRead ? Maho::ERHITextureState::ShaderRead
										  : Maho::ERHITextureState::Undefined);
			const Maho::FRDGTextureHandle ShadowGraph = RDG.ImportExternalTexture(
				"Atmosphere.ShadowAtlas", Shadow, MakeShadowAtlasDesc(), Maho::ERHITextureState::ShaderRead);
			Maho::FRHIBufferDesc BlockDesc{};
			BlockDesc.SizeBytes = KFrameBlockBytes;
			BlockDesc.Usage  = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			BlockDesc.Memory = Maho::ERHIMemoryUsage::CpuToGpu;
			const Maho::FRDGBufferHandle BlockGraph = RDG.ImportExternalBuffer("Atmosphere.FrameBlock",
				Block, BlockDesc, Maho::ERHIBufferState::UniformRead);

			Maho::FRHIBufferDesc VolumeDesc{};
			VolumeDesc.SizeBytes = KVolumeBlockBytes;
			VolumeDesc.Usage  = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			VolumeDesc.Memory = Maho::ERHIMemoryUsage::CpuToGpu;
			const Maho::FRDGBufferHandle VolumeGraph = RDG.ImportExternalBuffer("Atmosphere.VolumeBlock",
				VolumeBlock, VolumeDesc, Maho::ERHIBufferState::UniformRead);

			Maho::FRHIBufferDesc LightDesc{};
			LightDesc.SizeBytes = KLocalLightBytes;
			LightDesc.Usage  = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
			LightDesc.Memory = Maho::ERHIMemoryUsage::CpuToGpu;
			const Maho::FRDGBufferHandle LightGraph = RDG.ImportExternalBuffer("Atmosphere.LocalLights",
				LightBuffer, LightDesc, Maho::ERHIBufferState::ShaderRead);

			const Maho::FRDGTextureHandle HistoryReadGraph = bTemporal
				? RDG.ImportExternalTexture("Atmosphere.FroxelHistoryRead", HistoryRead,
					MakeFroxelDesc("Atmosphere.FroxelHistoryRead"),
					bFroxelHistoryShaderRead[ReadIndex] ? Maho::ERHITextureState::ShaderRead
														: Maho::ERHITextureState::Undefined)
				: Maho::FRDGTextureHandle{};
			const Maho::FRDGTextureHandle HistoryWriteGraph = bTemporal
				? RDG.ImportExternalTexture("Atmosphere.FroxelHistoryWrite", HistoryWrite,
					MakeFroxelDesc("Atmosphere.FroxelHistoryWrite"),
					bFroxelHistoryShaderRead[WriteIndex] ? Maho::ERHITextureState::ShaderRead
														 : Maho::ERHITextureState::Undefined)
				: Maho::FRDGTextureHandle{};

			const bool bChainValid = ScatterGraph.IsValid() && IntegratedGraph.IsValid()
				&& FilteredGraph.IsValid() && BlockGraph.IsValid() && VolumeGraph.IsValid()
				&& LightGraph.IsValid() && (!bTemporal
					|| (HistoryReadGraph.IsValid() && HistoryWriteGraph.IsValid()));
			if (bChainValid)
			{
				// 2a) Scatter: the sun, the CSM and the local light SSBO.
				(void)RDG.AddPass("Atmosphere.FroxelScatter",
					[ScatterGraph, BlockGraph, VolumeGraph, LightGraph, Block, VolumeBlock, LightBuffer,
						Shadow, this](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
					{
						Pass.ReadBuffer(BlockGraph, Maho::ERHIBufferState::UniformRead);
						Pass.ReadBuffer(VolumeGraph, Maho::ERHIBufferState::UniformRead);
						Pass.ReadBuffer(LightGraph, Maho::ERHIBufferState::ShaderRead);
						Pass.WriteTexture(ScatterGraph, Maho::ERHITextureState::StorageWrite);
						return [Block, VolumeBlock, LightBuffer, Shadow, this](
								   const Maho::FRDGPassContext& Context)
						{
							RecordFroxelScatterDispatch(Context.CommandList, Block, VolumeBlock, Shadow,
								LightBuffer);
						};
					});

				// 2b) Temporal resolve (only when the frame asks for it). The TARGET is captured
				//     explicitly: the ping-pong index flips at RECORD time, but these bodies run at
				//     EXECUTE time, long after that flip.
				if (bTemporal)
				{
					(void)RDG.AddPass("Atmosphere.FroxelTemporal",
						[ScatterGraph, HistoryReadGraph, HistoryWriteGraph, BlockGraph, VolumeGraph, Block,
							VolumeBlock, Scatter, HistoryRead, HistoryWrite, this](
							Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
						{
							Pass.ReadTexture(ScatterGraph, Maho::ERHITextureState::ShaderRead);
							Pass.ReadTexture(HistoryReadGraph, Maho::ERHITextureState::ShaderRead);
							Pass.ReadBuffer(BlockGraph, Maho::ERHIBufferState::UniformRead);
							Pass.ReadBuffer(VolumeGraph, Maho::ERHIBufferState::UniformRead);
							Pass.WriteTexture(HistoryWriteGraph, Maho::ERHITextureState::StorageWrite);
							return [Block, VolumeBlock, Scatter, HistoryRead, HistoryWrite, this](
									   const Maho::FRDGPassContext& Context)
							{
								RecordFroxelTemporalDispatch(Context.CommandList, Block, VolumeBlock,
									Scatter, HistoryRead, HistoryWrite);
							};
						});
				}

				// 2c) The 3x3x1 spatial filter over whichever volume the temporal stage resolved.
				const Maho::FRDGTextureHandle ResolvedGraph = bTemporal ? HistoryWriteGraph : ScatterGraph;
				const Maho::FRHITextureHandle  ResolvedTexture = bTemporal ? HistoryWrite : Scatter;
				(void)RDG.AddPass("Atmosphere.FroxelSpatial",
					[ResolvedGraph, FilteredGraph, BlockGraph, VolumeGraph, Block, VolumeBlock,
						ResolvedTexture, this](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
					{
						Pass.ReadTexture(ResolvedGraph, Maho::ERHITextureState::ShaderRead);
						Pass.ReadBuffer(BlockGraph, Maho::ERHIBufferState::UniformRead);
						Pass.ReadBuffer(VolumeGraph, Maho::ERHIBufferState::UniformRead);
						Pass.WriteTexture(FilteredGraph, Maho::ERHITextureState::StorageWrite);
						return [Block, VolumeBlock, ResolvedTexture, this](
								   const Maho::FRDGPassContext& Context)
						{
							RecordFroxelSpatialDispatch(Context.CommandList, Block, VolumeBlock,
								ResolvedTexture);
						};
					});

				// 2d) Integrate the FILTERED volume (Beer-Lambert, one column per invocation).
				(void)RDG.AddPass("Atmosphere.FroxelIntegrated",
					[FilteredGraph, IntegratedGraph, BlockGraph, Block, Filtered, this](
						Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
					{
						Pass.ReadTexture(FilteredGraph, Maho::ERHITextureState::ShaderRead);
						Pass.ReadBuffer(BlockGraph, Maho::ERHIBufferState::UniformRead);
						Pass.WriteTexture(IntegratedGraph, Maho::ERHITextureState::StorageWrite);
						return [Block, Filtered, this](const Maho::FRDGPassContext& Context)
						{
							RecordFroxelIntegrateDispatch(Context.CommandList, Block, Filtered);
						};
					});

				// 2e) Publish: every volume is left in `ShaderRead` for the next frame's import.
				(void)RDG.AddPass("Atmosphere.FroxelPublish",
					[ScatterGraph, FilteredGraph, IntegratedGraph, HistoryWriteGraph, bTemporal](
						Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
					{
						Pass.WriteTexture(ScatterGraph, Maho::ERHITextureState::ShaderRead);
						Pass.WriteTexture(FilteredGraph, Maho::ERHITextureState::ShaderRead);
						Pass.WriteTexture(IntegratedGraph, Maho::ERHITextureState::ShaderRead);
						if (bTemporal)
						{
							Pass.WriteTexture(HistoryWriteGraph, Maho::ERHITextureState::ShaderRead);
						}
						return [](const Maho::FRDGPassContext&) {};
					});

				bFroxelScatterShaderRead    = true;
				bFroxelIntegratedShaderRead = true;
				bFroxelFilteredShaderRead   = true;
				if (bTemporal)
				{
					bFroxelHistoryShaderRead[ReadIndex] = true;
					bFroxelHistoryShaderRead[WriteIndex] = true;
					FroxelHistoryIndex  = WriteIndex;
					bFroxelHistoryValid = true;
					++Stats.FroxelTemporalResolves;
					if (bLastHistoryReset)
					{
						++Stats.FroxelHistoryResets;
					}
				}
				++Stats.FroxelSpatialFilters;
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
	if (!bInitialized || !bFrameValid || !SkyViewLut.IsValid() || !VolumeFallback.IsValid())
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
	const Maho::FRHIBufferHandle Block = UploadFrameBlock(Desc.Frame, Desc.bCompositeSkyOnFarDepth,
		Desc.bApplyAerialPerspective);
	const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline>(FogVariants), Desc.ColorFormat, Maho::ERHIFormat::Unknown, false,
		"Atmosphere.ApplyFog");
	if (!Block.IsValid() || !Pipeline.IsValid())
	{
		return;
	}

	const Maho::FRHITextureHandle Integrated =
		(Config.Froxel.bEnable && FroxelIntegrated.IsValid() && bFroxelIntegratedShaderRead)
		? FroxelIntegrated
		: VolumeFallback;
	const Maho::FRHITextureHandle AerialPerspective =
		(Config.AerialPerspective.bEnable && AerialPerspectiveLut.IsValid() && bAerialPerspectiveShaderRead)
		? AerialPerspectiveLut
		: VolumeFallback;
	(void)RDG.AddPass("Atmosphere.ApplyFog",
		[SourceGraph, ColorGraph, DepthGraph, Block, Pipeline, Extent, Integrated, AerialPerspective,
			this](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			Pass.ReadTexture(SourceGraph, Maho::ERHITextureState::ShaderRead);
			Pass.ReadTexture(DepthGraph, Maho::ERHITextureState::ShaderRead);
			Pass.WriteTexture(ColorGraph, Maho::ERHITextureState::ColorAttachment);
			return [SourceGraph, DepthGraph, ColorGraph, Block, Pipeline, Extent, Integrated,
					   AerialPerspective, this](const Maho::FRDGPassContext& Context)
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
				Context.CommandList.BindUniformBuffer(Maho::KAtmosphereFrameUniformBinding, Block);
				Context.CommandList.BindSampledTexture(0, Source,
					Maho::ERHISamplerType::LinearClamp);
				Context.CommandList.BindSampledTexture(1, Depth, Maho::ERHISamplerType::NearestClamp);
				Context.CommandList.BindSampledTexture(2, Integrated,
					Maho::ERHISamplerType::LinearClamp);
				Context.CommandList.BindSampledTexture(3, AerialPerspective,
					Maho::ERHISamplerType::LinearClamp);
				Context.CommandList.BindSampledTexture(4, SkyViewLut,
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
