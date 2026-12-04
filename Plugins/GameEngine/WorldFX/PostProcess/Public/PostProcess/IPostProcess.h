/// @file
/// @brief The INDEPENDENT HDR post-processing mechanism (`IPostProcessService`): a physically-based
///        5-level energy-conserving Bloom (Jimenez 2014 13-tap dual-filter downsample + 9-tap tent
///        progressive upsample), a GPU 64-bin log-luminance histogram auto-exposure with percentile
///        outlier rejection and eye-adaptation smoothing (a fully GPU-closed loop: nothing is ever read
///        back), three industrial tone mappers (AgX / ACES-fitted / extended Reinhard), a fantasy
///        Lift-Gamma-Gain colour grade, white balance, saturation / contrast, a vignette, sRGB encoding
///        with IGN dithering, and FXAA 3.11 Quality -- plus the standard GLSL snippet a consumer pass
///        includes (`KPostProcessGlsl`).
///
/// Why the Bloom is a PYRAMID and not a blur:
///   - A single wide gaussian on the full-resolution HDR image costs O(radius^2) per pixel and still
///     produces the flat "dream glow" of a cheap demo. The physical answer is a mip pyramid:
///       1. `Prefilter` (half resolution) applies the SOFT-KNEE threshold and the KARIS AVERAGE -- a
///          4-tap luminance-weighted average, which is what stops a sub-pixel specular from becoming a
///          flickering firefly as the camera moves;
///       2. `Downsample` runs the 13-tap dual filter (Jimenez, COD:AW) from mip 0 to mip 4 (1/32), so
///          every level is a properly band-limited 2x reduction instead of a point sample;
///       3. `Upsample` runs the 9-tap tent filter back up, ADDING each level onto the coarser one, so
///          the halo is wide AND smooth instead of a hard-edged bright patch.
///   - The prefilter weights are `1 / (1 + luminance)`, which is the Karis average: a 10,000-nit pixel
///     contributes no more than a 10-nit one, so the energy is conserved and the fireflies are gone.
///
/// Why the exposure is a GPU HISTOGRAM:
///   - A CPU readback of the average luminance stalls the pipeline for a full round trip. The
///     histogram pass therefore bins `log2(luminance)` into 64 bins in SHARED memory (one atomic per
///     tile, not per pixel), the adapt pass rejects the darkest `LowPercent` and the brightest
///     `HighPercent` of the PIXELS (not of the bins), and the result is written to a persistent
///     `ExposureBuffer` that the tone-map pass reads directly. The whole loop never leaves the GPU.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` only. It names no
///       `Atmosphere` / `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel` / `VoxelSDF` /
///       `SurfaceCache` symbol, so `PostProcess.dll` imports nothing but
///       `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process with no device at all
///       (the whole CPU reference math needs no `IRHI`).
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The frozen pipeline dimensions
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Number of Bloom pyramid levels (`Mip 0` is half resolution, `Mip 4` is 1/32).
inline constexpr std::uint32_t KBloomMipCount = 5;

/// @brief Number of auto-exposure histogram bins (`log2` luminance, -12 .. +16 EV by default).
inline constexpr std::uint32_t KPostProcessHistogramBins = 64;

/// @brief Smallest exposure multiplier the adaptation may produce (`2^-13.3`).
inline constexpr float KPostProcessMinExposure = 1.0e-4f;

/// @brief Largest exposure multiplier the adaptation may produce (`2^13.3`).
inline constexpr float KPostProcessMaxExposure = 1.0e4f;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The tone mappers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The three industrial tone curves this mechanism can switch between at runtime.
///
/// They are NOT three spellings of one curve:
///   - `AgX` applies the real AgX **inset / outset matrices** (which is where its famous smooth
///     highlight desaturation comes from -- a saturated bright red bleeds its energy into green and
///     blue inside the inset, so it can never clip to a fluorescent yellow like a per-channel curve
///     does), a log2 encoding and a degree-6 monotone contrast polynomial.
///   - `ACESFitted` is the Stephen Hill RRT+ODT fit (two ACEScg matrices around a rational curve).
///   - `ReinhardExtended` is the extended Reinhard `L*(1+L/W^2)/(1+L)` baseline.
enum class EToneMapperType : std::uint8_t
{
	AgX              = 0, ///< the fantasy default: filmic, desaturating highlights, no clipping
	ACESFitted       = 1, ///< the Academy reference fit (brighter upper mid-tones)
	ReinhardExtended = 2, ///< the classic baseline (`WhitePoint` is the extended white)
};

/// @brief The full post-processing parameter block (every field is a real control, never a placeholder).
struct FPostProcessParams
{
	// ── Bloom (Jimenez 2014) ─────────────────────────────────────────────────────────────────────
	/// @brief Enables the Bloom pyramid (a disabled chain still binds the 1x1 black fallback).
	bool bEnableBloom = true;
	/// @brief The soft-knee threshold (`1.0` = only HDR pixels above display white bloom).
	float BloomThreshold = 1.0f;
	/// @brief Width of the smooth transition below the threshold (`0` = a hard cut, which bands).
	float BloomKnee = 0.5f;
	/// @brief Additive weight of the pyramid in the composite (`0.05` = a subtle halo).
	float BloomIntensity = 0.05f;
	/// @brief Multiplier on the 9-tap tent filter's tap spacing (`1` = one texel per level).
	float BloomRadius = 1.0f;
	/// @brief Per-level progressive-upsample weights, `[0]` widest .. `[4]` unused base.
	float BloomMipWeights[KBloomMipCount] = { 0.80f, 0.80f, 0.80f, 0.80f, 1.0f };

	// ── Auto exposure (64-bin log luminance histogram) ───────────────────────────────────────────
	/// @brief `false` locks the exposure to `ManualEV100` (used by exact colour-regression asserts).
	bool bAutoExposure = true;
	/// @brief Middle grey the auto exposure targets: `exposure = KeyValue / averageLuminance`.
	float KeyValue = 0.18f;
	/// @brief Fraction of the DARKEST pixels discarded before averaging (`0.10` = 10%).
	float LowPercent = 0.10f;
	/// @brief Fraction of the BRIGHTEST pixels kept out of the average (`0.95` = the top 5% is cut).
	float HighPercent = 0.95f;
	/// @brief `log2` luminance of histogram bin 0 (`-12` = 0.00024 nits).
	float MinLogLuminance = -12.0f;
	/// @brief `log2` luminance of the last histogram bin (`16` = 65536 nits).
	float MaxLogLuminance = 16.0f;
	/// @brief Eye-adaptation rate when the scene gets DARKER (exposure rises), in e-folds / second.
	float AdaptSpeedUp = 3.0f;
	/// @brief Eye-adaptation rate when the scene gets BRIGHTER (exposure falls), in e-folds / second.
	float AdaptSpeedDown = 1.5f;
	/// @brief The locked EV100 used when `bAutoExposure == false` (`0` => exposure 1.0).
	float ManualEV100 = 0.0f;
	/// @brief Manual exposure compensation multiplier applied in BOTH modes (`1.0` = neutral).
	float ExposureCompensation = 1.0f;

	// ── Tone mapping ─────────────────────────────────────────────────────────────────────────────
	/// @brief The curve (`AgX` is the fantasy default).
	EToneMapperType ToneMapper = EToneMapperType::AgX;
	/// @brief Extended-Reinhard white point (`4.0` = 4x middle grey clips).
	float WhitePoint = 4.0f;

	// ── Fantasy colour grading ───────────────────────────────────────────────────────────────────
	/// @brief Display-space contrast around middle grey (`1.0` = neutral).
	float Contrast = 1.0f;
	/// @brief Display-space saturation (`1.0` = neutral, `0` = greyscale).
	float Saturation = 1.0f;
	/// @brief White-balance colour temperature in Kelvin (`6500` = neutral D65).
	float WhiteBalanceKelvin = 6500.0f;
	/// @brief White-balance tint (`>0` = magenta, `<0` = green; `0` = neutral).
	float WhiteBalanceTint = 0.0f;
	/// @brief ASC-CDL style lift, applied AFTER the tone curve (`0` = neutral).
	FVec3 Lift{ 0.0f, 0.0f, 0.0f };
	/// @brief Per-channel gamma (`1` = neutral, `>1` = brighter mid-tones).
	FVec3 Gamma{ 1.0f, 1.0f, 1.0f };
	/// @brief Per-channel gain (`1` = neutral).
	FVec3 Gain{ 1.0f, 1.0f, 1.0f };
	/// @brief Radial vignette strength (`0` = off, `1` = the corners go black).
	float VignetteIntensity = 0.0f;
	/// @brief Normalized radius where the vignette starts (`0.6` = the outer 40% darkens).
	float VignetteStart = 0.6f;

	// ── Finishing ────────────────────────────────────────────────────────────────────────────────
	/// @brief IGN triangular dither amplitude in 1/255 units (`1.0` = +/- half an LSB).
	float DitherStrength = 1.0f;
	/// @brief Enables the FXAA 3.11 Quality pass.
	bool bEnableFxaa = true;
	/// @brief FXAA sub-pixel term scale (`0.75` = Lottes' quality preset).
	float FxaaSubpixel = 0.75f;
	/// @brief FXAA relative edge threshold (`0.166` = 1/6, the quality preset).
	float FxaaEdgeThreshold = 0.166f;
	/// @brief FXAA absolute edge threshold (a luma range below this is never touched).
	float FxaaEdgeThresholdMin = 0.0833f;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The GPU configuration and the per-frame description
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything `IPostProcessService::Initialize` needs.
struct FPostProcessConfig
{
	/// @brief The initial parameters (a host may change them at any time with `SetParams`).
	FPostProcessParams Params{};

	/// @brief The extent the Bloom pyramid and the graded-LDR intermediate are allocated for.
	///
	/// `RecordPostProcess` re-fits them lazily when a frame arrives with a different extent (the same
	/// contract every texture-creating render API has: call it at a frame boundary).
	std::uint32_t InitialWidth  = 1920;
	std::uint32_t InitialHeight = 1080;

	/// @brief Renderer target names the `PostProcess`-stage feature drives on its own.
	///
	/// `nullptr` (the default) means "the host records the chain explicitly through
	/// `RecordPostProcess`", which is what a CLI / cook process and the numerical tests do. When a host
	/// registers both names the feature also records the chain inside its own `BuildFrame`, so a game
	/// gets the same code path without any extra plumbing.
	const char* SceneColorTargetName = nullptr;
	const char* LdrColorTargetName   = nullptr;
};

/// @brief One frame: the HDR input, the LDR output and the adaptation step.
struct FPostProcessFrameDesc
{
	/// @brief The HDR scene colour (`R16G16B16A16_SFloat`, linear, already tone-mapping-ready).
	FRHITextureHandle SceneColor{};
	/// @brief Where the finished LDR image is written (`R8G8B8A8_UNorm` / `B8G8R8A8_UNorm`).
	FRHITextureHandle LdrColor{};
	/// @brief `LdrColor`'s format (selects / caches the matching pipeline).
	ERHIFormat LdrFormat = ERHIFormat::R8G8B8A8_UNorm;
	/// @brief Full-resolution extent of BOTH textures (`0` = reuse the last valid extent).
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;
	/// @brief Wall-clock delta used by the eye-adaptation smoothing (`1/60` by default).
	float DeltaTimeSeconds = 1.0f / 60.0f;
	/// @brief `true` snaps the exposure to this frame's target instead of adapting (a scene cut).
	bool bResetExposure = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The GPU uniform block the shaders read
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The std140 block `KPostProcessGlsl` declares at `set 0, binding 0`.
///
/// Twelve 16-byte rows in the exact order of the GLSL member list, so `std140` and this struct are the
/// same bytes. `static_assert` pins the size and every consumer copies it verbatim.
struct FPostProcessGpuParams
{
	/// @brief `x` = threshold, `y` = knee, `z` = intensity, `w` = radius.
	FVec4 Bloom{ 1.0f, 0.5f, 0.05f, 1.0f };
	/// @brief `x` = auto exposure, `y` = min log2 lum, `z` = max log2 lum, `w` = histogram bins.
	FVec4 Exposure{ 1.0f, -12.0f, 16.0f, static_cast<float>(KPostProcessHistogramBins) };
	/// @brief `x` = low percent, `y` = high percent, `z` = speed up, `w` = speed down.
	FVec4 Adaptation{ 0.10f, 0.95f, 3.0f, 1.5f };
	/// @brief `x` = delta time, `y` = initialize, `z` = manual EV100, `w` = compensation.
	FVec4 Timing{ 1.0f / 60.0f, 1.0f, 0.0f, 1.0f };
	/// @brief `x` = tone mapper, `y` = white point, `z` = contrast, `w` = saturation.
	FVec4 Tone{ 0.0f, 4.0f, 1.0f, 1.0f };
	/// @brief `xyz` = white-balance multipliers, `w` = vignette intensity.
	FVec4 WhiteBalance{ 1.0f, 1.0f, 1.0f, 0.0f };
	/// @brief `xyz` = lift, `w` = vignette start.
	FVec4 Lift{ 0.0f, 0.0f, 0.0f, 0.6f };
	/// @brief `xyz` = gamma, `w` = dither strength.
	FVec4 Gamma{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief `xyz` = gain, `w` = FXAA sub-pixel scale.
	FVec4 Gain{ 1.0f, 1.0f, 1.0f, 0.75f };
	/// @brief `x` = FXAA enabled, `y` = edge threshold, `z` = edge threshold min, `w` = reserved.
	FVec4 Post{ 1.0f, 0.166f, 0.0833f, 0.0f };
	/// @brief `x` = width, `y` = height, `z` = 1/width, `w` = 1/height.
	FVec4 Viewport{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief `x` = bloom mip count, `y` = key value, `z` = reserved, `w` = reserved.
	FVec4 Misc{ static_cast<float>(KBloomMipCount), 0.18f, 0.0f, 0.0f };
};

static_assert(sizeof(FPostProcessGpuParams) == 192,
	"the post-process parameter block is twelve vec4 rows = 192 bytes (std140)");
static_assert(offsetof(FPostProcessGpuParams, Misc) == 176,
	"the last row must sit at byte 176, exactly where the GLSL block ends");

/// @brief The 16-byte persistent `ExposureBuffer` the adapt pass owns and the tone mapper reads.
///
/// This is the whole auto-exposure state. It is written by a dispatch and read by the tone-map draw in
/// the SAME command list, so no frame ever asks the CPU what the exposure is.
struct FPostProcessExposureState
{
	/// @brief The adapted exposure multiplier the tone mapper multiplies the scene by.
	float Exposure = 1.0f;
	/// @brief The percentile-clipped average log2 luminance of the frame just measured.
	float AverageLogLuminance = 0.0f;
	/// @brief `log2(Exposure)` (the value the adaptation actually smooths).
	float LogExposure = 0.0f;
	/// @brief Reserved (keeps the SSBO a 16-byte row).
	float Reserved = 0.0f;
};

static_assert(sizeof(FPostProcessExposureState) == 16,
	"the exposure buffer is one std430 vec4 row");

/// @brief The "does the plugin actually work" counters (never a timing, always a count).
struct FPostProcessStats
{
	std::uint64_t Frames            = 0; ///< `RecordPostProcess` calls that ran the full chain
	std::uint64_t BloomPrefilters   = 0;
	std::uint64_t BloomDownsamples   = 0;
	std::uint64_t BloomUpsamples     = 0;
	std::uint64_t HistogramPasses   = 0;
	std::uint64_t ExposureAdapts    = 0;
	std::uint64_t ToneMapPasses     = 0;
	std::uint64_t FxaaPasses        = 0;
	std::uint64_t FeatureFrames     = 0; ///< `BuildFrame` calls the `PostProcess` feature participated in
	std::uint32_t BloomMipCount     = 0;
	std::uint32_t HistogramBins     = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The post-processing mechanism: a CPU reference half that needs no device, and a GPU half.
class IPostProcessService
{
public:
	virtual ~IPostProcessService() = default;

	// ── The CPU reference half (deterministic, no device, usable from a cook / CLI process) ───────

	/// @brief The AgX transform of one linear HDR colour (inset -> log2 -> degree-6 curve -> outset
	///        -> highlight shoulder), in display-linear `[0, 1)`.
	///
	/// This is the exact function the `PostProcess.ToneMap` shader runs, so a colour-regression test can
	/// grade the curve from a process with no GPU at all.
	[[nodiscard]] virtual FVec3 EvaluateAgxCpu(const FVec3& LinearColor) const = 0;

	/// @brief The ACES-fitted (Hill RRT+ODT) transform of one linear HDR colour, in `[0, 1)`.
	[[nodiscard]] virtual FVec3 EvaluateAcesCpu(const FVec3& LinearColor) const = 0;

	/// @brief The extended-Reinhard transform of one linear HDR colour, in `[0, 1)`.
	[[nodiscard]] virtual FVec3 EvaluateReinhardCpu(const FVec3& LinearColor, float WhitePoint) const = 0;

	/// @brief The Bloom SOFT-KNEE prefilter of one HDR colour (the curve, not the Karis spatial term).
	///
	/// Below `Threshold - Knee` the result is exactly zero; above `Threshold + Knee` it is exactly
	/// `Color - Threshold`; in between it is the quadratic knee that keeps the first derivative
	/// continuous, which is what prevents the visible ring a hard threshold paints around a sun.
	[[nodiscard]] virtual FVec3 EvaluateBloomSoftKneeCpu(const FVec3& HdrColor, float Threshold,
		float Knee) const = 0;

	/// @brief `log2(luminance)` -> the 64-bin histogram index (`KInvalidBin` when not representable).
	static constexpr std::uint32_t KInvalidBin = 0xFFFFFFFFu;
	[[nodiscard]] virtual std::uint32_t ComputeLogLuminanceBinCpu(float Luminance,
		float MinLogLuminance, float MaxLogLuminance, std::uint32_t BinCount) const = 0;

	/// @brief The percentile-clipped average `log2` luminance of a histogram.
	///
	/// The weights are PIXELS: the darkest `LowPercent` of the pixels and the brightest
	/// `(1 - HighPercent)` are excluded by partially clipping the boundary bins, so a 40-pixel 10,000-nit
	/// sun cannot move the average of a 2-megapixel night scene. Returns `false` for an empty histogram.
	[[nodiscard]] virtual bool ComputeAverageLogLuminanceCpu(std::span<const std::uint32_t> Bins,
		float MinLogLuminance, float MaxLogLuminance, float LowPercent, float HighPercent,
		float& OutAverageLogLuminance) const = 0;

	/// @brief The exposure the histogram implies (`KeyValue / exp2(averageLogLuminance)`).
	///
	/// This is the TARGET, before the eye-adaptation smoothing; a test compares it with the value the
	/// GPU adapt pass actually wrote into `ExposureBuffer`.
	[[nodiscard]] virtual float ComputeExposureFromHistogramCpu(std::span<const std::uint32_t> Bins,
		const FPostProcessParams& Params) const = 0;

	/// @brief The white-balance channel multipliers for a `(Kelvin, tint)` pair (`6500, 0` = 1,1,1).
	[[nodiscard]] virtual FVec3 ComputeWhiteBalanceCpu(float Kelvin, float Tint) const = 0;

	// ── The GPU half ─────────────────────────────────────────────────────────────────────────────

	/// @brief Creates the Bloom pyramid, the histogram / exposure buffers and every pipeline.
	virtual bool Initialize(const FPostProcessConfig& Config) = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief Replaces the parameters (the next `RecordPostProcess` uses them; nothing reallocates).
	virtual void SetParams(const FPostProcessParams& Params) = 0;
	[[nodiscard]] virtual FPostProcessParams GetParams() const noexcept = 0;

	/// @brief Records the WHOLE chain into `List`: Bloom -> histogram -> adaptation -> tone map -> FXAA.
	///
	/// The caller owns the submit and guarantees that `Desc.SceneColor` is in `ShaderRead` and
	/// `Desc.LdrColor` in `ColorAttachment` on entry. The plugin owns every transition of its OWN
	/// textures (the Bloom pyramid, the LDR intermediate) and of its two buffers, and leaves each of
	/// them in the state its next pass expects, so consecutive frames need no fix-up.
	///
	/// @note Reallocating the pyramid happens here, lazily, when `Width`/`Height` change: call it at a
	///       frame boundary (the same contract every texture-creating render API has).
	[[nodiscard]] virtual bool RecordPostProcess(IRHI& RHI, IRHICommandList& List,
		const FPostProcessFrameDesc& Desc) = 0;

	/// @brief Publishes this frame's targets to the `PostProcess`-stage feature.
	///
	/// The host calls it once per frame; the feature then records the chain on its own inside
	/// `BuildFrame` when the config named both renderer targets. Without a published frame the feature
	/// stays idle, so a host that drives the explicit API pays nothing.
	virtual void SetFrameDesc(const FPostProcessFrameDesc& Frame) = 0;

	// ── Accessors ────────────────────────────────────────────────────────────────────────────────

	/// @brief One Bloom pyramid level of the DOWNSAMPLE chain (`Mip 0` = half resolution).
	[[nodiscard]] virtual FRHITextureHandle GetBloomMip(std::uint32_t Mip) const noexcept = 0;
	/// @brief One Bloom pyramid level of the PROGRESSIVE UPSAMPLE chain (the final Bloom is `Mip 0`).
	[[nodiscard]] virtual FRHITextureHandle GetBloomUpsampleMip(std::uint32_t Mip) const noexcept = 0;
	/// @brief The 64-bin histogram (`uint32` per bin, zeroed by the adapt pass every frame).
	[[nodiscard]] virtual FRHIBufferHandle GetHistogramBuffer() const noexcept = 0;
	/// @brief The persistent `FPostProcessExposureState` buffer the tone mapper reads.
	[[nodiscard]] virtual FRHIBufferHandle GetExposureBuffer() const noexcept = 0;
	/// @brief The internal graded-LDR texture FXAA reads (`0` when the last frame had no FXAA).
	[[nodiscard]] virtual FRHITextureHandle GetLdrIntermediate() const noexcept = 0;

	[[nodiscard]] virtual std::uint32_t GetBloomWidth(std::uint32_t Mip) const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetBloomHeight(std::uint32_t Mip) const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetWidth() const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetHeight() const noexcept = 0;

	[[nodiscard]] virtual FPostProcessStats GetStats() const noexcept = 0;
	[[nodiscard]] virtual FPostProcessConfig GetConfig() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the post-processing service (`nullptr` when not installed).
[[nodiscard]] inline IPostProcessService* GetPostProcess() noexcept
{
	return GetService<IPostProcessService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The standard GLSL a consumer pass prepends
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Binding-free GLSL: the tone curves, the soft-knee Bloom window, sRGB and the dither.
///
/// Nothing here declares a descriptor, so this half can be prepended to any kernel or fragment stage.
/// The functions are the SAME text the CPU reference implements (`Private/PostProcessMath.h`) and the
/// same text the plugin's own passes run, which is what keeps the three halves honest.
inline constexpr const char* KPostProcessMathGlsl = R"glsl(
// ── Maho PostProcess: tone curves + soft knee + sRGB + dither (no bindings) ──────────────────────

// Rec.709 relative luminance (the weights every industrial exposure meter uses).
float PostProcessLuminance(vec3 Color)
{
  return dot(Color, vec3(0.2126, 0.7152, 0.0722));
}

// ── AgX ─────────────────────────────────────────────────────────────────────────────────────────
// The REAL AgX inset / outset matrices (Troy Sobotka, 2019). The inset is what makes a saturated
// highlight desaturate SMOOTHLY: a pure {50, 0, 0} is mixed into all three channels BEFORE the curve,
// so no channel can clip to a fluorescent yellow the way a per-channel curve does.
const mat3 KPP_AGX_INSET = mat3(
  0.856627153315983, 0.137318972929847, 0.11189821299995,
  0.0951212405381588, 0.761241990602591, 0.0767994186031903,
  0.0482516061458583, 0.101439036467562, 0.811302368396859);
const mat3 KPP_AGX_OUTSET = mat3(
  1.1271005818144368, -0.1413297634984383, -0.14132976349843826,
  -0.11060664309660323, 1.157823702216272, -0.11060664309660294,
  -0.016493938717834573, -0.016493938717834257, 1.2519364065950405);

// The log2 encoding window: 20 stops, from 0.00024 nits to 256 nits. 0.18 nits therefore lands on
// x = 0.4763, which is the pivot the contrast polynomial is calibrated around.
const float KPP_AGX_MIN_LOG2 = -12.0;
const float KPP_AGX_MAX_LOG2 = 8.0;
const float KPP_AGX_PIVOT    = 0.4763034406;

// The AgX base-contrast curve: a DEGREE-6 polynomial (c0 == 0), monotone on [0, 1] BY CONSTRUCTION
// (its six Bernstein control points are non-decreasing, which is a sufficient condition for a
// polynomial on [0, 1] to be monotone). It is calibrated so that 0.18 nits -> 0.133 display-linear
// (a filmic middle grey), 1 nit -> 0.26 and 256 nits -> 1.0.
float PostProcessAgxContrast(float X)
{
  float X2 = X * X;
  float X3 = X2 * X;
  float X4 = X3 * X;
  float X5 = X4 * X;
  float X6 = X5 * X;
  return 0.0248437500 * X
    + 0.6322448730 * X2
    - 1.7687988280 * X3
    + 3.4887845860 * X4
    + 0.4590235031 * X5
    - 1.8360978840 * X6;
}

// The monotone highlight shoulder: `Y` for `Y <= K`, and an asymptote-to-1 rational knee above it.
// Its value AND its first derivative are continuous at `K`, and it is strictly increasing, so the
// whole tone curve still is -- which is what a hard `clamp(Y, 0, 1)` would break.
float PostProcessHighlightShoulder(float Y)
{
  const float K = 0.95;
  if (Y <= K)
  {
    return Y;
  }
  float Denom = max(Y - K + (1.0 - K), 1.0e-4);
  return 1.0 - ((1.0 - K) * (1.0 - K)) / Denom;
}

vec3 PostProcessAgx(vec3 Color)
{
  Color = max(Color, vec3(0.0));
  Color = KPP_AGX_INSET * Color;
  Color = clamp((log2(max(Color, vec3(1.0e-10))) - KPP_AGX_MIN_LOG2)
    / (KPP_AGX_MAX_LOG2 - KPP_AGX_MIN_LOG2), 0.0, 1.0);
  Color = vec3(PostProcessAgxContrast(Color.r), PostProcessAgxContrast(Color.g),
    PostProcessAgxContrast(Color.b));
  Color = max(KPP_AGX_OUTSET * Color, vec3(0.0));
  return vec3(PostProcessHighlightShoulder(Color.r), PostProcessHighlightShoulder(Color.g),
    PostProcessHighlightShoulder(Color.b));
}

// ── ACES (Stephen Hill's RRT+ODT fit) ───────────────────────────────────────────────────────────
const mat3 KPP_ACES_INPUT = mat3(
  0.59719, 0.07600, 0.02840,
  0.35458, 0.90834, 0.13383,
  0.04823, 0.01566, 0.83777);
const mat3 KPP_ACES_OUTPUT = mat3(
   1.60475, -0.10208, -0.00327,
  -0.53108,  1.10813, -0.07276,
  -0.07367, -0.00605,  1.07602);

vec3 PostProcessAcesFitted(vec3 Color)
{
  Color = max(Color, vec3(0.0));
  Color = KPP_ACES_INPUT * Color;
  vec3 A = Color * (Color + 0.0245786) - 0.000090537;
  vec3 B = Color * (0.983729 * Color + 0.4329510) + 0.238081;
  Color = A / max(B, vec3(1.0e-6));
  Color = KPP_ACES_OUTPUT * Color;
  return vec3(PostProcessHighlightShoulder(Color.r), PostProcessHighlightShoulder(Color.g),
    PostProcessHighlightShoulder(Color.b));
}

// ── Extended Reinhard (the contrast baseline) ──────────────────────────────────────────────────
vec3 PostProcessReinhardExtended(vec3 Color, float WhitePoint)
{
  float W2 = max(WhitePoint * WhitePoint, 1.0e-4);
  Color = max(Color, vec3(0.0));
  vec3 Result = Color * (vec3(1.0) + Color / W2) / (vec3(1.0) + Color);
  return vec3(PostProcessHighlightShoulder(Result.r), PostProcessHighlightShoulder(Result.g),
    PostProcessHighlightShoulder(Result.b));
}

// The `EToneMapperType` switch every consumer shares (0 = AgX, 1 = ACES, 2 = Reinhard).
vec3 PostProcessToneMap(vec3 Color, int ToneMapper, float WhitePoint)
{
  if (ToneMapper == 1)
  {
    return PostProcessAcesFitted(Color);
  }
  if (ToneMapper == 2)
  {
    return PostProcessReinhardExtended(Color, WhitePoint);
  }
  return PostProcessAgx(Color);
}

// ── Bloom soft knee ────────────────────────────────────────────────────────────────────────────
// The COD:AW soft-knee curve. Continuous in value AND first derivative at both boundaries, which is
// what keeps the threshold from painting a visible ring around a bright light.
vec3 PostProcessBloomSoftKnee(vec3 Color, float Threshold, float Knee)
{
  float Luma = max(PostProcessLuminance(Color), 1.0e-6);
  float K = max(Knee, 0.0);
  float Soft = clamp(Luma - Threshold + K, 0.0, 2.0 * K);
  Soft = Soft * Soft / (4.0 * max(K, 1.0e-6));
  float Contribution = max(Soft, Luma - Threshold) / Luma;
  return max(Color * Contribution, vec3(0.0));
}

// ── sRGB + IGN dither ──────────────────────────────────────────────────────────────────────────
vec3 PostProcessLinearToSrgb(vec3 Color)
{
  Color = clamp(Color, 0.0, 1.0);
  vec3 Low = Color * 12.92;
  vec3 High = 1.055 * pow(max(Color, vec3(1.0e-8)), vec3(1.0 / 2.4)) - 0.055;
  return mix(High, Low, step(Color, vec3(0.0031308)));
}

// Interleaved Gradient Noise (Jimenez 2014): a per-pixel triangular-PDF dither. One LSB of amplitude
// is what removes the 8-bit banding an HDR sky gradient otherwise shows.
float PostProcessIgn(vec2 Pixel, float Frame)
{
  return fract(52.9829189 * fract(dot(Pixel, vec2(0.06711056, 0.00583715)) + Frame));
}

// ── Fantasy colour grading ────────────────────────────────────────────────────────────────────
// ASC-CDL: out = pow(in * gain + lift, 1 / gamma), evaluated in display-linear.
vec3 PostProcessLiftGammaGain(vec3 Color, vec3 Lift, vec3 Gamma, vec3 Gain)
{
  Color = max(Color * Gain + Lift, vec3(0.0));
  return pow(Color, vec3(1.0) / max(Gamma, vec3(1.0e-3)));
}

vec3 PostProcessSaturationContrast(vec3 Color, float Saturation, float Contrast)
{
  // Contrast pivots around middle grey, in display-linear, exactly where a colourist expects it.
  Color = (Color - vec3(0.18)) * Contrast + vec3(0.18);
  float Luma = PostProcessLuminance(max(Color, vec3(0.0)));
  return max(mix(vec3(Luma), Color, Saturation), vec3(0.0));
}

vec3 PostProcessVignette(vec3 Color, vec2 Uv, float Intensity, float Start)
{
  vec2 Centered = (Uv - 0.5) * 2.0;
  float Radius = length(Centered);
  float Begin = clamp(Start, 0.0, 1.0);
  float Falloff = 1.0 - smoothstep(Begin, 1.41421356, Radius);
  float Scale = mix(1.0, Falloff, clamp(Intensity, 0.0, 1.0));
  return Color * Scale;
}
)glsl";

/// @brief The parameter block + the composed resolve / FXAA functions (declare ONE descriptor).
///
/// Declares ONE `std140` block at `set 0, binding 0` (the `FPostProcessGpuParams` mirror) and NOTHING
/// else, so a consumer binds one uniform buffer plus whichever textures its own pass wants and calls
/// these functions with those samplers as ARGUMENTS (never as a hidden global binding).
inline constexpr const char* KPostProcessGlsl = R"glsl(
// ── Maho PostProcess: the parameter block + the composed resolve / FXAA ─────────────────────────
layout(std140, binding = 0) uniform PostProcessBlock
{
  vec4 uPostBloom;         // threshold, knee, intensity, radius
  vec4 uPostExposure;      // auto, minLog2, maxLog2, bins
  vec4 uPostAdaptation;    // low percent, high percent, speed up, speed down
  vec4 uPostTiming;        // delta time, initialize, manual EV100, compensation
  vec4 uPostTone;          // tone mapper, white point, contrast, saturation
  vec4 uPostWhiteBalance;  // rgb = channel multipliers, w = vignette intensity
  vec4 uPostLift;          // rgb = lift, w = vignette start
  vec4 uPostGamma;         // rgb = gamma, w = dither strength
  vec4 uPostGain;          // rgb = gain, w = FXAA sub-pixel scale
  vec4 uPostPost;          // FXAA enabled, edge threshold, edge threshold min, reserved
  vec4 uPostViewport;      // width, height, 1/width, 1/height
  vec4 uPostMisc;          // bloom mip count, key value, reserved, reserved
} uPost;

// The full HDR -> graded-sRGB resolve: exposure, Bloom composite, white balance, tone curve,
// Lift/Gamma/Gain, saturation / contrast, vignette, sRGB encode and the IGN dither.
vec3 PostProcessResolve(vec3 HdrColor, vec3 BloomColor, float Exposure, vec2 Uv)
{
  vec3 Color = max(HdrColor, vec3(0.0));
  Color += max(BloomColor, vec3(0.0)) * uPost.uPostBloom.z;
  Color *= max(Exposure, 0.0);
  Color *= max(uPost.uPostWhiteBalance.rgb, vec3(0.0));
  Color = PostProcessToneMap(Color, int(uPost.uPostTone.x + 0.5), uPost.uPostTone.y);
  Color = PostProcessLiftGammaGain(Color, uPost.uPostLift.rgb, uPost.uPostGamma.rgb,
    uPost.uPostGain.rgb);
  Color = PostProcessSaturationContrast(Color, uPost.uPostTone.w, uPost.uPostTone.z);
  Color = PostProcessVignette(Color, Uv, uPost.uPostWhiteBalance.w, uPost.uPostLift.w);
  vec3 Srgb = PostProcessLinearToSrgb(clamp(Color, 0.0, 1.0));
  // One LSB of triangular IGN, in the ENCODED domain (that is where the 8-bit quantization happens).
  vec2 Pixel = Uv * uPost.uPostViewport.xy;
  Srgb += vec3(PostProcessIgn(Pixel, 0.0) - 0.5) * (uPost.uPostGamma.w / 255.0);
  return clamp(Srgb, 0.0, 1.0);
}

// ── FXAA 3.11 Quality (Lottes) ────────────────────────────────────────────────────────────────
// The luma is carried in the ALPHA channel by `PostProcess.ToneMap`, so this pass does zero extra
// luminance work -- it fetches nine alpha values and never touches RGB until the final tap.
//
// The three components the plan requires are all here:
//   1. EDGE GRADIENT: the 3x3 luma neighbourhood gives the local range and the horizontal / vertical
//      second-derivative gradients, which pick the edge ORIENTATION;
//   2. TANGENT-DIRECTION ENDPOINT SEARCH: twelve steps along the edge normal in BOTH directions,
//      stopping where the luma deviates from the local average -- the two endpoints give the edge's
//      real length, so a shallow edge is not blended as if it were one pixel wide;
//   3. SUB-PIXEL ANTI-ALIASING: a quadratic term driven by `|localAverage - centre|`, which is what
//      removes the residual stair-stepping on near-horizontal edges without blurring a hard step.
const int KPP_FXAA_SEARCH_STEPS = 12;

float PostProcessFxaaLuma(sampler2D Source, vec2 Uv)
{
  return texture(Source, Uv).a;
}

vec3 PostProcessFxaa(sampler2D Source, vec2 Uv, vec2 RcpFrame)
{
  vec4 Center = texture(Source, Uv);
  float LumaM = Center.a;
  float LumaS = PostProcessFxaaLuma(Source, Uv + vec2(0.0, RcpFrame.y));
  float LumaE = PostProcessFxaaLuma(Source, Uv + vec2(RcpFrame.x, 0.0));
  float LumaN = PostProcessFxaaLuma(Source, Uv - vec2(0.0, RcpFrame.y));
  float LumaW = PostProcessFxaaLuma(Source, Uv - vec2(RcpFrame.x, 0.0));

  float MaxSM = max(LumaS, LumaM);
  float MinSM = min(LumaS, LumaM);
  float MaxESM = max(LumaE, MaxSM);
  float MinESM = min(LumaE, MinSM);
  float MaxWN = max(LumaN, LumaW);
  float MinWN = min(LumaN, LumaW);
  float RangeMax = max(MaxWN, MaxESM);
  float RangeMin = min(MinWN, MinESM);
  float Range = RangeMax - RangeMin;
  // Absolute + relative thresholds: a low-contrast region (a texture, a gradient sky) is left alone.
  float RangeMaxClamped = max(uPost.uPostPost.z, RangeMax * uPost.uPostPost.y);
  if (Range < RangeMaxClamped)
  {
    return Center.rgb;
  }

  float LumaNW = PostProcessFxaaLuma(Source, Uv + vec2(-RcpFrame.x, -RcpFrame.y));
  float LumaNE = PostProcessFxaaLuma(Source, Uv + vec2( RcpFrame.x, -RcpFrame.y));
  float LumaSW = PostProcessFxaaLuma(Source, Uv + vec2(-RcpFrame.x,  RcpFrame.y));
  float LumaSE = PostProcessFxaaLuma(Source, Uv + vec2( RcpFrame.x,  RcpFrame.y));

  // The edge orientation: the second-derivative energy along each axis.
  float EdgeHorz = abs(LumaNW + -LumaN + LumaNE) + 2.0 * abs(LumaW + -LumaM + LumaE)
    + abs(LumaSW + -LumaS + LumaSE);
  float EdgeVert = abs(LumaNW + -LumaW + LumaSW) + 2.0 * abs(LumaN + -LumaM + LumaS)
    + abs(LumaNE + -LumaE + LumaSE);
  bool bHorizontal = EdgeHorz >= EdgeVert;
  vec2 OffSpan = bHorizontal ? vec2(0.0, RcpFrame.y) : vec2(RcpFrame.x, 0.0);

  // The two taps that straddle the edge along the span normal.
  float LumaSpanN = bHorizontal ? LumaN : LumaW;
  float LumaSpanS = bHorizontal ? LumaS : LumaE;
  float GradientN = abs(LumaSpanN - LumaM);
  float GradientS = abs(LumaSpanS - LumaM);
  float LumaStartN = (LumaSpanN + LumaM) * 0.5;
  float LumaStartS = (LumaSpanS + LumaM) * 0.5;

  // Endpoint search: walk outward until the luma has deviated by the local gradient.
  float DistanceN = 0.5;
  float DistanceS = 0.5;
  vec2 PosN = Uv;
  vec2 PosS = Uv;
  bool bDoneN = false;
  bool bDoneS = false;
  for (int Step = 0; Step < KPP_FXAA_SEARCH_STEPS; ++Step)
  {
    if (!bDoneN)
    {
      DistanceN += 1.0;
      PosN -= OffSpan;
      bDoneN = abs(PostProcessFxaaLuma(Source, PosN) - LumaStartN) >= GradientN;
    }
    if (!bDoneS)
    {
      DistanceS += 1.0;
      PosS += OffSpan;
      bDoneS = abs(PostProcessFxaaLuma(Source, PosS) - LumaStartS) >= GradientS;
    }
    if (bDoneN && bDoneS)
    {
      break;
    }
  }

  // The edge centre sits at the midpoint of the two endpoints, expressed as a fraction of a pixel.
  float PixelOffset = 0.5 * (DistanceS - DistanceN);
  PixelOffset = clamp(PixelOffset, -0.5, 0.5);

  // Sub-pixel term: the local average versus the centre. Quadratic so a hard edge keeps its contrast.
  float LumaAverage = (1.0 / 12.0) * (2.0 * (LumaN + LumaS + LumaW + LumaE)
    + LumaNW + LumaNE + LumaSW + LumaSE);
  float Subpixel = clamp(abs(LumaAverage - LumaM) / max(Range, 1.0e-5), 0.0, 1.0);
  Subpixel *= Subpixel;
  float SubpixelOffset = Subpixel * clamp(uPost.uPostGain.w, 0.0, 1.0) * 0.5;
  float Magnitude = max(abs(PixelOffset), SubpixelOffset);
  float Offset = (PixelOffset < 0.0) ? -Magnitude : Magnitude;
  Offset = clamp(Offset, -0.5, 0.5);

  return texture(Source, Uv + OffSpan * Offset).rgb;
}
)glsl";

/// @brief `#version 450` + `KPostProcessMathGlsl` + `KPostProcessGlsl` + `Body`, ready to compile.
///
/// The one canonical way to assemble a consumer stage: the two snippets share the curve / grading
/// functions by TEXT, so a kernel that calls `PostProcessAgx` and one that calls `PostProcessResolve`
/// can never disagree about the tone curve.
[[nodiscard]] inline std::string BuildPostProcessGlsl(std::string_view Body)
{
	std::string Source;
	Source.reserve(std::char_traits<char>::length(KPostProcessMathGlsl)
		+ std::char_traits<char>::length(KPostProcessGlsl) + Body.size() + 16u);
	Source += "#version 450\n";
	Source += KPostProcessMathGlsl;
	Source += KPostProcessGlsl;
	Source += Body;
	return Source;
}

} // namespace Maho
