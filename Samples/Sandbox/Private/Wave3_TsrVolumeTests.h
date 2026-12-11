/// @file
/// @brief ACCEPTANCE SUITE for Task W3.1 -- TSR's advanced features (shading rejection + reprojection
///        field + low-resolution reconstruction), the explicit PostProcessVolume spatial blender and the
///        Local Exposure / Motion Blur / Diaphragm DOF lens kernels.
///
/// Contract of this header (identical to `Wave1B_TaaTests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave3TsrVolumeTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`: nothing is stubbed).
///   3. The oracles are INDEPENDENT where it matters: the reconstruction is graded against an analytic
///      linear-ramp/cubic property, the volume blend against hand-computed lerps, the motion-blur kernel
///      against the "a symmetric unit-sum kernel reproduces a linear gradient" theorem, and the DOF
///      against the thin-lens far limit in closed form.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the ABI / default contract of the appended W3.1 surface (frozen 192 B block, 176 B TAA block,
///      the new 224 B TSR block, the appended ordinals, the opt-in lens defaults, no `Kind` anywhere);
///   B. TSR shading rejection: the formula, the flicker term, the thin-geometry protection, the bounds;
///   C. TSR reprojection field: the noise denoise, the majority vote that removes a lone outlier;
///   D. TSR reconstruction: the texel-centre identity, the linear-ramp exactness, bilinear at sharpness 0;
///   E. PostProcessVolume: priority order, distance falloff, OverrideMask, determinism, the cross-DLL face;
///   F. local exposure: the identity at the pivots, the shadow lift / highlight tame, the bilateral range
///      rejection, the contrast compression and the gain bounds;
///   G. motion blur: symmetry, unit-sum weights, linear reproduction, the pixel clamp, the sample clamp;
///   H. diaphragm DOF: the focus zero, the sign, the monotonicity, the aperture / focal scaling, the far
///      limit, the clamp and the hyperfocal distance;
///   I. GPU: the lens composition GLSL (the three kernels in one consumer kernel) is acquired through
///      `IShaderProgramLibrary` and its pipeline is accepted by the device;
///   J. GPU: the low-resolution -> target reconstruction is EXACTLY the CPU reference (0.5 render scale);
///   K. GPU: a static scene converges and stops moving (bit-stable history on a real device);
///   L. GPU: the shading rejection really drops a flickering history, and the thin-geometry protection
///      really keeps it (three parameterisations of the SAME fixture);
///   M. GPU: the reprojection field's majority vote discards a lone broken velocity texel;
///   N. 0 Vulkan Validation errors / warnings for the whole device lifetime.
#pragma once

#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <PostProcess/IPostProcess.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
// M1: the anonymous shader-program library -- `AcquireGlslStage` is the ONE Runtime entry point that still
// accepts GLSL text, and it reads the platform off the device this suite creates. `Render.Interfaces`
// re-exports `ShaderProgram.Interfaces`, so this is an include path the Sandbox already owns and
// `ShaderProgram.dll` is installed anonymously, never linked.
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxWave3Tsr
{

using Maho::EAntiAliasingType;
using Maho::EPostProcessOverrideType;
using Maho::ERHIFormat;
using Maho::ERHISamplerType;
using Maho::ERHITextureState;
using Maho::ERHITextureUsage;
using Maho::FDepthOfFieldParams;
using Maho::FLocalExposureParams;
using Maho::FMotionBlurKernel;
using Maho::FMotionBlurParams;
using Maho::FPostProcessConfig;
using Maho::FPostProcessFrameDesc;
using Maho::FPostProcessParams;
using Maho::FPostProcessStats;
using Maho::FPostProcessVolumeBlendResult;
using Maho::FPostProcessVolumeDesc;
using Maho::FTsrAdvancedParams;
using Maho::FTsrGpuParams;
using Maho::FTsrShadingRejection;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;
using Maho::IPostProcessService;
using Maho::IRHI;
using Maho::IRHICommandList;
using Maho::IRenderService;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The harness primitives
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The GPU scene extent (`64x64`: enough for an edge / a disocclusion band, cheap enough to loop).
inline constexpr std::uint32_t KW3TsrExtent = 64u;

/// @brief The 50% internal extent TSR reconstructs FROM (`32x32` -> `64x64`).
inline constexpr std::uint32_t KW3TsrInternalExtent = 32u;

/// @brief The tiny extent the CPU reconstruction tests use (`8x8` texels, texel centres at `(i+0.5)/8`).
inline constexpr std::uint32_t KW3TsrLowExtent = 8u;

[[nodiscard]] inline bool W3TsrNear(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW3TsrRng
{
	std::uint32_t State = 0x6D2B79F5u;

	[[nodiscard]] std::uint32_t NextU32() noexcept
	{
		State = (State * 1664525u) + 1013904223u;
		return State;
	}

	[[nodiscard]] float NextFloat(float Min, float Max) noexcept
	{
		const std::uint32_t Bits = NextU32() >> 8u;
		const float         Unit = static_cast<float>(Bits) / 16777216.0f;
		return Min + ((Max - Min) * Unit);
	}
};

/// @brief IEEE-754 binary32 -> binary16 (round to nearest, ties away from zero).
///
/// Written here on purpose (like the W1B.3 suite's own codec): the fixtures are `R16G16B16A16_SFloat`, and a
/// shared helper with the engine would let one conversion bug hide in both halves of a comparison.
[[nodiscard]] inline std::uint16_t W3TsrEncodeHalf(float Value) noexcept
{
	const std::uint32_t Bits     = std::bit_cast<std::uint32_t>(Value);
	const std::uint32_t Sign     = (Bits >> 16) & 0x8000u;
	const std::uint32_t RawExp   = (Bits >> 23) & 0xFFu;
	std::uint32_t       Mantissa = Bits & 0x007FFFFFu;

	if (RawExp == 0xFFu)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u | ((Mantissa != 0u) ? 0x0200u : 0u));
	}
	std::int32_t Exponent = static_cast<std::int32_t>(RawExp) - 127 + 15;
	if (Exponent >= 31)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}
	if (Exponent <= 0)
	{
		if (Exponent < -10)
		{
			return static_cast<std::uint16_t>(Sign);
		}
		Mantissa |= 0x00800000u;
		const std::uint32_t Shift     = static_cast<std::uint32_t>(14 - Exponent);
		std::uint32_t       Half      = Mantissa >> Shift;
		const std::uint32_t Remainder = Mantissa & ((1u << Shift) - 1u);
		if (Remainder >= (1u << (Shift - 1u)))
		{
			++Half;
		}
		return static_cast<std::uint16_t>(Sign | Half);
	}
	Mantissa += 0x00001000u;
	if ((Mantissa & 0x00800000u) != 0u)
	{
		Mantissa = 0u;
		++Exponent;
		if (Exponent >= 31)
		{
			return static_cast<std::uint16_t>(Sign | 0x7C00u);
		}
	}
	return static_cast<std::uint16_t>(Sign | (static_cast<std::uint32_t>(Exponent) << 10)
		| (Mantissa >> 13));
}

/// @brief IEEE-754 binary16 -> binary32 (exact; subnormals included).
[[nodiscard]] inline float W3TsrDecodeHalf(std::uint16_t Bits) noexcept
{
	const std::uint32_t Sign     = ((Bits & 0x8000u) != 0u) ? 0x80000000u : 0u;
	const std::uint32_t Exponent = (static_cast<std::uint32_t>(Bits) >> 10) & 0x1Fu;
	const std::uint32_t Mantissa = Bits & 0x3FFu;

	if (Exponent == 0u)
	{
		if (Mantissa == 0u)
		{
			return std::bit_cast<float>(Sign);
		}
		const float Value = static_cast<float>(Mantissa) * 5.96046448e-8f; // 2^-24
		return (Sign != 0u) ? -Value : Value;
	}
	if (Exponent == 31u)
	{
		if (Mantissa != 0u)
		{
			return std::numeric_limits<float>::quiet_NaN();
		}
		return (Sign != 0u) ? -std::numeric_limits<float>::infinity()
							: std::numeric_limits<float>::infinity();
	}
	return std::bit_cast<float>(Sign | ((Exponent + 112u) << 23) | (Mantissa << 13));
}

/// @brief The Reverse-Z depth a plane at view depth `ViewZ` (NEGATIVE, in front of the camera) produces.
[[nodiscard]] inline float W3TsrProjectedDepth(const Maho::FMat4& Projection, float ViewZ) noexcept
{
	const float ClipZ = (Projection.At(2, 2) * ViewZ) + Projection.At(3, 2);
	const float ClipW = (Projection.At(2, 3) * ViewZ) + Projection.At(3, 3);
	return (std::fabs(ClipW) < 1.0e-8f) ? 0.0f : (ClipZ / ClipW);
}

/// @brief The camera the GPU tests use: 90 degrees vertical FOV, 1:1 extent, Reverse-Z, 0.1 .. 1000 m.
[[nodiscard]] inline Maho::FMat4 W3TsrTestProjection() noexcept
{
	return Maho::FMat4::Perspective(Maho::KPi * 0.5f, 1.0f, 0.1f, 1000.0f);
}

/// @brief The view-projection of a camera at `EyeX` looking down `-Z`.
[[nodiscard]] inline Maho::FMat4 W3TsrViewProj(float EyeX) noexcept
{
	const Maho::FMat4 View = Maho::FMat4::LookAt(FVec3{ EyeX, 0.0f, 0.0f }, FVec3{ EyeX, 0.0f, -1.0f },
		FVec3{ 0.0f, 1.0f, 0.0f });
	return W3TsrTestProjection() * View;
}

// ── The CPU-side fixture builders (RGBA16F / R32F / RG16F) ──────────────────────────────────────────

/// @brief Fills an `Extent x Extent` RGBA16F buffer from a per-pixel `FVec3` function.
template <typename TFunction>
inline void W3TsrFillRgba16(std::vector<std::uint16_t>& OutRgba, std::uint32_t Extent, TFunction&& Sample)
{
	OutRgba.clear();
	OutRgba.reserve(static_cast<std::size_t>(Extent) * Extent * 4u);
	for (std::uint32_t Y = 0; Y < Extent; ++Y)
	{
		for (std::uint32_t X = 0; X < Extent; ++X)
		{
			const FVec3 Color = Sample(X, Y);
			OutRgba.push_back(W3TsrEncodeHalf(Color.X));
			OutRgba.push_back(W3TsrEncodeHalf(Color.Y));
			OutRgba.push_back(W3TsrEncodeHalf(Color.Z));
			OutRgba.push_back(W3TsrEncodeHalf(1.0f));
		}
	}
}

/// @brief Fills an `Extent x Extent` RGBA16F buffer with one uniform linear colour.
inline void W3TsrFillUniform(std::vector<std::uint16_t>& OutRgba, std::uint32_t Extent,
	const FVec3& Color)
{
	W3TsrFillRgba16(OutRgba, Extent, [&Color](std::uint32_t, std::uint32_t) { return Color; });
}

/// @brief Fills an `Extent x Extent` RGBA16F buffer with a 0.25 / 0.75 checkerboard (either phase).
///
/// Both values are EXACTLY representable in binary16 and one full stop apart, so a half-float round trip
/// cannot be the reason an assertion drifts, and `(0.75 - 0.25) / 0.75 = 0.667` is a comfortably
/// "thin geometry" local contrast for the protection window to act on.
inline void W3TsrFillChecker(std::vector<std::uint16_t>& OutRgba, std::uint32_t Extent,
	bool bInverted)
{
	W3TsrFillRgba16(OutRgba, Extent,
		[bInverted](std::uint32_t X, std::uint32_t Y)
		{
			const bool bOdd = (((X + Y) & 1u) != 0u);
			const float Value = (bOdd != bInverted) ? 0.75f : 0.25f;
			return FVec3{ Value, Value, Value };
		});
}

/// @brief Fills an `Extent x Extent` R32_SFloat depth plane with one uniform Reverse-Z value.
inline void W3TsrFillDepth(std::vector<float>& OutDepth, std::uint32_t Extent, float DepthValue)
{
	OutDepth.assign(static_cast<std::size_t>(Extent) * Extent, DepthValue);
}

// ── The volume-blend oracle helpers ────────────────────────────────────────────────────────────────

/// @brief `true` when every field of two parameter blocks is bit-identical.
///
/// Deliberately field-by-field instead of `memcmp`: `FPostProcessParams` interleaves `bool`s with `float`s,
/// so its padding bytes are not part of its value and comparing them would grade the compiler.
[[nodiscard]] inline bool W3TsrSameParams(const FPostProcessParams& A, const FPostProcessParams& B) noexcept
{
	const auto Same = [](float X, float Y) noexcept { return X == Y; };
	const auto SameV = [&Same](const FVec3& X, const FVec3& Y) noexcept
	{
		return Same(X.X, Y.X) && Same(X.Y, Y.Y) && Same(X.Z, Y.Z);
	};
	bool bSame = A.bEnableBloom == B.bEnableBloom && Same(A.BloomThreshold, B.BloomThreshold)
		&& Same(A.BloomKnee, B.BloomKnee) && Same(A.BloomIntensity, B.BloomIntensity)
		&& Same(A.BloomRadius, B.BloomRadius) && A.bAutoExposure == B.bAutoExposure
		&& Same(A.KeyValue, B.KeyValue) && Same(A.LowPercent, B.LowPercent)
		&& Same(A.HighPercent, B.HighPercent) && Same(A.MinLogLuminance, B.MinLogLuminance)
		&& Same(A.MaxLogLuminance, B.MaxLogLuminance) && Same(A.AdaptSpeedUp, B.AdaptSpeedUp)
		&& Same(A.AdaptSpeedDown, B.AdaptSpeedDown) && Same(A.ManualEV100, B.ManualEV100)
		&& Same(A.ExposureCompensation, B.ExposureCompensation)
		&& A.ToneMapper == B.ToneMapper && Same(A.WhitePoint, B.WhitePoint)
		&& Same(A.Contrast, B.Contrast) && Same(A.Saturation, B.Saturation)
		&& Same(A.WhiteBalanceKelvin, B.WhiteBalanceKelvin)
		&& Same(A.WhiteBalanceTint, B.WhiteBalanceTint) && SameV(A.Lift, B.Lift)
		&& SameV(A.Gamma, B.Gamma) && SameV(A.Gain, B.Gain)
		&& Same(A.VignetteIntensity, B.VignetteIntensity) && Same(A.VignetteStart, B.VignetteStart)
		&& Same(A.DitherStrength, B.DitherStrength) && A.bEnableFxaa == B.bEnableFxaa
		&& Same(A.FxaaSubpixel, B.FxaaSubpixel) && Same(A.FxaaEdgeThreshold, B.FxaaEdgeThreshold)
		&& Same(A.FxaaEdgeThresholdMin, B.FxaaEdgeThresholdMin)
		&& A.AntiAliasingType == B.AntiAliasingType && A.Taa.bEnabled == B.Taa.bEnabled
		&& Same(A.Taa.HistoryWeightMin, B.Taa.HistoryWeightMin)
		&& Same(A.Taa.HistoryWeightMax, B.Taa.HistoryWeightMax)
		&& Same(A.Taa.VarianceGamma, B.Taa.VarianceGamma)
		&& Same(A.Taa.VelocityRejectionScale, B.Taa.VelocityRejectionScale)
		&& Same(A.Taa.DisocclusionDepthThreshold, B.Taa.DisocclusionDepthThreshold)
		&& A.Taa.bResetHistory == B.Taa.bResetHistory && A.Tsr.bEnabled == B.Tsr.bEnabled
		&& Same(A.Tsr.RenderScale, B.Tsr.RenderScale)
		&& Same(A.Tsr.UpsampleSharpness, B.Tsr.UpsampleSharpness)
		&& A.Tsr.bEnableShadingRejection == B.Tsr.bEnableShadingRejection
		&& Same(A.Tsr.FlickerLuminanceThreshold, B.Tsr.FlickerLuminanceThreshold)
		&& Same(A.Tsr.ThinGeometryContrastLow, B.Tsr.ThinGeometryContrastLow)
		&& Same(A.Tsr.ThinGeometryContrastHigh, B.Tsr.ThinGeometryContrastHigh)
		&& Same(A.Tsr.AntiFlickerStrength, B.Tsr.AntiFlickerStrength)
		&& A.Tsr.bSmoothReprojectionField == B.Tsr.bSmoothReprojectionField
		&& Same(A.Tsr.ReprojectionSmoothingStrength, B.Tsr.ReprojectionSmoothingStrength)
		&& Same(A.Tsr.ReprojectionOutlierPixels, B.Tsr.ReprojectionOutlierPixels)
		&& A.LocalExposure.bEnabled == B.LocalExposure.bEnabled
		&& Same(A.LocalExposure.DetailCompression, B.LocalExposure.DetailCompression)
		&& Same(A.LocalExposure.HighlightTame, B.LocalExposure.HighlightTame)
		&& Same(A.LocalExposure.ShadowLift, B.LocalExposure.ShadowLift)
		&& Same(A.LocalExposure.HighlightPivotLog2, B.LocalExposure.HighlightPivotLog2)
		&& Same(A.LocalExposure.ShadowPivotLog2, B.LocalExposure.ShadowPivotLog2)
		&& Same(A.LocalExposure.SpatialSigmaPixels, B.LocalExposure.SpatialSigmaPixels)
		&& Same(A.LocalExposure.LuminanceSigma, B.LocalExposure.LuminanceSigma)
		&& Same(A.LocalExposure.MinGain, B.LocalExposure.MinGain)
		&& Same(A.LocalExposure.MaxGain, B.LocalExposure.MaxGain)
		&& A.MotionBlur.bEnabled == B.MotionBlur.bEnabled
		&& Same(A.MotionBlur.ShutterFraction, B.MotionBlur.ShutterFraction)
		&& Same(A.MotionBlur.MaxBlurPixels, B.MotionBlur.MaxBlurPixels)
		&& A.MotionBlur.SampleCount == B.MotionBlur.SampleCount
		&& A.DepthOfField.bEnabled == B.DepthOfField.bEnabled
		&& Same(A.DepthOfField.FocalLengthMm, B.DepthOfField.FocalLengthMm)
		&& Same(A.DepthOfField.FStop, B.DepthOfField.FStop)
		&& Same(A.DepthOfField.FocusDistanceMeters, B.DepthOfField.FocusDistanceMeters)
		&& Same(A.DepthOfField.SensorHeightMm, B.DepthOfField.SensorHeightMm)
		&& Same(A.DepthOfField.MaxCoCPixels, B.DepthOfField.MaxCoCPixels)
		&& Same(A.DepthOfField.AcceptableCoCPixels, B.DepthOfField.AcceptableCoCPixels);
	for (std::uint32_t Mip = 0; Mip < Maho::KBloomMipCount; ++Mip)
	{
		bSame = bSame && Same(A.BloomMipWeights[Mip], B.BloomMipWeights[Mip]);
	}
	return bSame;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The appended-contract audit (no device)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW3TsrContract()
{
	// A.1 -- the pre-existing FIELDS of the post-process block and the W1B.3 176-byte block are untouched, and
	// the new TSR block is its own 224-byte std140 block with the documented row offsets.
	//
	// W2B.4d appended the TWO UE film-curve rows AFTER `Misc` (bytes 192 / 208): the block is now 224 B, and
	// the `offsetof(Misc) == 176` check below is what proves nothing that already existed moved.
	static_assert(sizeof(Maho::FPostProcessGpuParams) == 224,
		"W3.1 must NOT move a field of the post-process block (W2B.4d only APPENDED the two film rows)");
	static_assert(offsetof(Maho::FPostProcessGpuParams, Misc) == 176,
		"W2B.4d: the bloom / exposure row keeps its byte-176 offset");
	static_assert(sizeof(Maho::FTaaGpuParams) == 176, "the W1B.3 TAA block stays 176 bytes");
	static_assert(sizeof(FTsrGpuParams) == 224, "the TSR block is two mat4 + six vec4 rows");
	static_assert(offsetof(FTsrGpuParams, Jitter) == 128, "the first vec4 row follows the two matrices");
	static_assert(offsetof(FTsrGpuParams, Shading) == 160, "the shading row sits at byte 160");
	static_assert(offsetof(FTsrGpuParams, Misc) == 208, "the last row ends the block at 224 bytes");
	static_assert(alignof(FTsrGpuParams) == 4, "the block is a plain std140 aggregate");

	Expect(sizeof(FTsrGpuParams) == 224u,
		"W3.1: FTsrGpuParams is 224 bytes (2 mat4 + 6 vec4: a valid std140 block on its OWN binding)");
	Expect(sizeof(Maho::FPostProcessGpuParams) == 224u && sizeof(Maho::FTaaGpuParams) == 176u
			&& offsetof(Maho::FPostProcessGpuParams, Misc) == 176u,
		"W3.1: HARD: no PRE-EXISTING field of the post-process block moved and the W1B.3 176-byte TAA block "
		"is untouched (W2B.4d appended the two film rows after `Misc`)");

	// A.2 -- the appended AA ordinals (`Tsr == 3`, nothing renumbered).
	Expect(static_cast<std::uint32_t>(EAntiAliasingType::None) == 0u
			&& static_cast<std::uint32_t>(EAntiAliasingType::Fxaa) == 1u
			&& static_cast<std::uint32_t>(EAntiAliasingType::Taa) == 2u
			&& static_cast<std::uint32_t>(EAntiAliasingType::Tsr) == 3u,
		"W3.1: EAntiAliasingType is {None=0, Fxaa=1, Taa=2, Tsr=3} (appended, no renumbering)");

	// A.3 -- the override mask is a set of DISTINCT single bits, and `All` covers every group.
	{
		const std::array<EPostProcessOverrideType, 10> Groups{ EPostProcessOverrideType::Bloom,
			EPostProcessOverrideType::Exposure, EPostProcessOverrideType::ToneCurve,
			EPostProcessOverrideType::ColorGrading, EPostProcessOverrideType::Vignette,
			EPostProcessOverrideType::AntiAliasing, EPostProcessOverrideType::Tsr,
			EPostProcessOverrideType::LocalExposure, EPostProcessOverrideType::MotionBlur,
			EPostProcessOverrideType::DepthOfField };
		std::uint32_t Union = 0u;
		bool          bDistinct = true;
		for (const EPostProcessOverrideType Group : Groups)
		{
			const std::uint32_t Bit = Maho::ToMask(Group);
			bDistinct = bDistinct && (Bit != 0u) && ((Bit & (Bit - 1u)) == 0u) && ((Union & Bit) == 0u);
			Union |= Bit;
			bDistinct = bDistinct && Maho::HasOverride(Maho::ToMask(EPostProcessOverrideType::All), Group);
		}
		Expect(bDistinct,
			"W3.1: HARD: the ten override groups are DISTINCT single bits and `All` names every one of them");
		Expect(Union == Maho::ToMask(EPostProcessOverrideType::All),
			"W3.1: the union of the ten groups is exactly `All` (no bit is silently orphaned)");
		Expect((Maho::ToMask(EPostProcessOverrideType::Bloom)
				   | EPostProcessOverrideType::Exposure)
				== Maho::ToMask(EPostProcessOverrideType::Bloom)
					+ Maho::ToMask(EPostProcessOverrideType::Exposure),
			"W3.1: `ToMask(A) | B` composes two groups into one mask");
	}

	// A.4 -- the defaults: the AA mode is still `Fxaa` (a caller that never touches the new fields gets the
	// pre-W3.1 image), and the four appended blocks default to their documented values.
	{
		const FPostProcessParams Defaults;
		Expect(Defaults.AntiAliasingType == EAntiAliasingType::Fxaa,
			"W3.1: HARD: the default AA mode is still `Fxaa`, i.e. adding TSR did not change any existing "
			"image");
		Expect(Defaults.Tsr.bEnabled && W3TsrNear(Defaults.Tsr.RenderScale, 1.0, 1.0e-6)
				&& W3TsrNear(Defaults.Tsr.UpsampleSharpness, 0.75, 1.0e-6),
			"W3.1: HARD: the TSR defaults are enabled / 100% render scale / 0.75 sharpness (a 100% scale is "
			"the exact identity, so enabling Tsr alone cannot soften an image)");
		Expect(Defaults.Tsr.bEnableShadingRejection
				&& W3TsrNear(Defaults.Tsr.FlickerLuminanceThreshold, 0.15, 1.0e-6)
				&& W3TsrNear(Defaults.Tsr.ThinGeometryContrastLow, 0.25, 1.0e-6)
				&& W3TsrNear(Defaults.Tsr.ThinGeometryContrastHigh, 0.60, 1.0e-6)
				&& W3TsrNear(Defaults.Tsr.AntiFlickerStrength, 1.0, 1.0e-6),
			"W3.1: HARD: the shading-rejection defaults are the plan's (0.15 / 0.25 / 0.60 / 1.0)");
		Expect(Defaults.Tsr.bSmoothReprojectionField
				&& W3TsrNear(Defaults.Tsr.ReprojectionSmoothingStrength, 0.5, 1.0e-6)
				&& W3TsrNear(Defaults.Tsr.ReprojectionOutlierPixels, 4.0, 1.0e-6),
			"W3.1: HARD: the reprojection-field defaults are the plan's (0.5 / 4.0 px)");
		Expect(!Defaults.LocalExposure.bEnabled && !Defaults.MotionBlur.bEnabled
				&& !Defaults.DepthOfField.bEnabled,
			"W3.1: HARD: the three lens kernels default to DISABLED (opt in: a caller that never asks pays "
			"nothing, and the pre-W3.1 chain is unchanged)");
		Expect(W3TsrNear(Defaults.LocalExposure.DetailCompression, 0.5, 1.0e-6)
				&& W3TsrNear(Defaults.LocalExposure.SpatialSigmaPixels, 5.0, 1.0e-6)
				&& W3TsrNear(Defaults.LocalExposure.MinGain, 0.25, 1.0e-6)
				&& W3TsrNear(Defaults.LocalExposure.MaxGain, 4.0, 1.0e-6),
			"W3.1: the local-exposure defaults are the documented reference (0.5 compression, 5 px sigma, "
			"0.25 .. 4.0 gain)");
		Expect(W3TsrNear(Defaults.MotionBlur.ShutterFraction, 0.5, 1.0e-6)
				&& W3TsrNear(Defaults.MotionBlur.MaxBlurPixels, 32.0, 1.0e-6)
				&& Defaults.MotionBlur.SampleCount == 8u,
			"W3.1: the motion-blur defaults are a 180-degree shutter / 32 px cap / 8 taps");
		Expect(W3TsrNear(Defaults.DepthOfField.FocalLengthMm, 50.0, 1.0e-6)
				&& W3TsrNear(Defaults.DepthOfField.FStop, 1.8, 1.0e-6)
				&& W3TsrNear(Defaults.DepthOfField.FocusDistanceMeters, 5.0, 1.0e-6)
				&& W3TsrNear(Defaults.DepthOfField.SensorHeightMm, 24.0, 1.0e-6),
			"W3.1: the DOF defaults are a real 50 mm f/1.8 lens on a 24 mm sensor, focused at 5 m");
	}

	// A.5 -- the frame descriptor's appended TSR fields all default to "not provided".
	{
		const FPostProcessFrameDesc Defaults;
		Expect(!Defaults.TsrInternalColor.IsValid() && Defaults.TsrInternalWidth == 0u
				&& Defaults.TsrInternalHeight == 0u,
			"W3.1: a default frame carries no low-res internal image (byte-compatible with a pre-W3.1 "
			"caller)");
	}

	// A.6 -- the half-float codec the fixtures use is exact where the fixtures need it.
	Expect(W3TsrDecodeHalf(W3TsrEncodeHalf(0.25f)) == 0.25f
			&& W3TsrDecodeHalf(W3TsrEncodeHalf(0.75f)) == 0.75f
			&& W3TsrDecodeHalf(W3TsrEncodeHalf(0.375f)) == 0.375f
			&& W3TsrDecodeHalf(W3TsrEncodeHalf(1.0f)) == 1.0f,
		"W3.1: the fixture codec is EXACT at 0.25 / 0.375 / 0.75 / 1.0 (so a comparison is never graded "
		"against a quantization error)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. TSR shading rejection (flicker detection + thin-geometry contrast protection)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW3TsrShadingRejection(const IPostProcessService& Post)
{
	const FTsrAdvancedParams Defaults;
	const FVec3             Current{ 0.75f, 0.75f, 0.75f };
	const FVec3             History{ 0.25f, 0.25f, 0.25f };

	// A FLAT neighbourhood (nine copies of the current colour): a 0.5 relative delta is a pure shading
	// flicker, so the rejection must be the documented formula value.
	const std::array<FVec3, 9> Flat{ Current, Current, Current, Current, Current, Current, Current,
		Current, Current };
	{
		const FTsrShadingRejection Result = Post.EvaluateTsrShadingRejectionCpu(Current, History,
			std::span<const FVec3>(Flat.data(), Flat.size()), Defaults);
		// `delta = |0.75 - 0.25| / 0.75 = 0.6667`, `raw = (0.6667 - 0.15) / 0.85 = 0.6078`.
		std::printf("[W3.1] rejection(flat): delta=%.4f contrast=%.4f protection=%.4f rejection=%.4f\n",
			static_cast<double>(Result.RelativeDelta), static_cast<double>(Result.LocalContrast),
			static_cast<double>(Result.ThinGeometryProtection), static_cast<double>(Result.Rejection));
		Expect(W3TsrNear(Result.RelativeDelta, 2.0 / 3.0, 1.0e-5),
			"W3.1: the flicker term is |Lcurrent - Lhistory| / max(Lcurrent, Lhistory) (0.6667 here)");
		Expect(W3TsrNear(Result.LocalContrast, 0.0, 1.0e-6)
				&& W3TsrNear(Result.ThinGeometryProtection, 0.0, 1.0e-6),
			"W3.1: a FLAT neighbourhood has zero local contrast, so nothing is protected");
		Expect(W3TsrNear(Result.Rejection, 0.607843137, 1.0e-4),
			"W3.1: HARD: on a flat surface the rejection is (delta - threshold) / (1 - threshold) = 0.6078 "
			"-- the history weight is multiplied by 0.392");
		Expect(W3TsrNear(Result.HistoryScale(), 1.0 - Result.Rejection, 1.0e-7),
			"W3.1: HistoryScale() is exactly 1 - Rejection");
	}

	// A THIN-GEOMETRY neighbourhood (the 0.25 / 0.75 checkerboard): the SAME delta, but the local contrast
	// is 0.667, which the default protection window (0.25 .. 0.60) maps to a full 1.0 -- so the rejection
	// must be EXACTLY zero, which is what keeps a railing / a hair card from flickering.
	{
		std::array<FVec3, 9> Thin{};
		for (std::uint32_t Index = 0; Index < 9u; ++Index)
		{
			const float Value = ((Index & 1u) == 0u) ? 0.25f : 0.75f;
			Thin[Index]       = FVec3{ Value, Value, Value };
		}
		const FTsrShadingRejection Result = Post.EvaluateTsrShadingRejectionCpu(Current, History,
			std::span<const FVec3>(Thin.data(), Thin.size()), Defaults);
		std::printf("[W3.1] rejection(thin): contrast=%.4f protection=%.4f rejection=%.4f\n",
			static_cast<double>(Result.LocalContrast),
			static_cast<double>(Result.ThinGeometryProtection),
			static_cast<double>(Result.Rejection));
		Expect(W3TsrNear(Result.LocalContrast, 2.0 / 3.0, 1.0e-5),
			"W3.1: the thin-geometry signature is (Lmax - Lmin) / Lmax = 0.667 for the checkerboard");
		Expect(W3TsrNear(Result.ThinGeometryProtection, 1.0, 1.0e-6),
			"W3.1: a 0.667 local contrast saturates the default protection window");
		Expect(Result.Rejection == 0.0f,
			"W3.1: HARD: the thin-geometry protection damps the rejection to EXACTLY 0 -- the whole point "
			"of the second term (without it the railing would lose its history and shimmer)");

		// Move the window ABOVE the fixture's contrast: the protection collapses and the SAME fixture now
		// rejects, which isolates the protection as the thing that zeroed it (not the delta).
		FTsrAdvancedParams Raised = Defaults;
		Raised.ThinGeometryContrastLow  = 0.70f;
		Raised.ThinGeometryContrastHigh = 0.90f;
		const FTsrShadingRejection RaisedResult = Post.EvaluateTsrShadingRejectionCpu(Current, History,
			std::span<const FVec3>(Thin.data(), Thin.size()), Raised);
		std::printf("[W3.1] rejection(thin, raised window): protection=%.4f rejection=%.4f\n",
			static_cast<double>(RaisedResult.ThinGeometryProtection),
			static_cast<double>(RaisedResult.Rejection));
		Expect(RaisedResult.ThinGeometryProtection == 0.0f,
			"W3.1: a window hinged above the fixture's contrast protects nothing (the protection really is "
			"a threshold on the LOCAL CONTRAST, not on the delta)");
		Expect(W3TsrNear(RaisedResult.Rejection, 0.607843137, 1.0e-4),
			"W3.1: HARD: with the protection out of the way the SAME fixture rejects 0.6078, i.e. the "
			"identical formula value the flat case produced");
	}

	// The threshold is a real floor: a delta below it rejects nothing, and an identical history is a
	// perfect no-op (a static surface must accumulate).
	{
		const FVec3 Near{ 0.52f, 0.52f, 0.52f };
		const std::array<FVec3, 9> NearFlat{ Near, Near, Near, Near, Near, Near, Near, Near, Near };
		const FTsrShadingRejection BelowThreshold = Post.EvaluateTsrShadingRejectionCpu(Near,
			FVec3{ 0.50f, 0.50f, 0.50f }, std::span<const FVec3>(NearFlat.data(), NearFlat.size()),
			Defaults);
		Expect(BelowThreshold.Rejection == 0.0f && BelowThreshold.RelativeDelta < 0.15f,
			"W3.1: a relative delta below FlickerLuminanceThreshold (0.15) rejects nothing");

		const FTsrShadingRejection Identical = Post.EvaluateTsrShadingRejectionCpu(Current, Current,
			std::span<const FVec3>(Flat.data(), Flat.size()), Defaults);
		Expect(Identical.RelativeDelta == 0.0f && Identical.Rejection == 0.0f,
			"W3.1: HARD: an unchanged shading is a perfect no-op (RelativeDelta == 0, Rejection == 0)");
	}

	// The switch and the strength are both real controls.
	{
		FTsrAdvancedParams Disabled = Defaults;
		Disabled.bEnableShadingRejection = false;
		const FTsrShadingRejection Off = Post.EvaluateTsrShadingRejectionCpu(Current, History,
			std::span<const FVec3>(Flat.data(), Flat.size()), Disabled);
		Expect(Off.Rejection == 0.0f && Off.HistoryScale() == 1.0f,
			"W3.1: bEnableShadingRejection == false is the pre-W3.1 behaviour (rejection 0, history kept)");

		FTsrAdvancedParams Half = Defaults;
		Half.AntiFlickerStrength = 0.5f;
		const FTsrShadingRejection Scaled = Post.EvaluateTsrShadingRejectionCpu(Current, History,
			std::span<const FVec3>(Flat.data(), Flat.size()), Half);
		Expect(W3TsrNear(Scaled.Rejection, 0.607843137 * 0.5, 1.0e-5),
			"W3.1: AntiFlickerStrength scales the rejection linearly (0.5 -> 0.3039)");
	}

	// The rejection is monotone in the delta and bounded in [0, 1] over a sweep of colours/neighbourhoods.
	// The samples are SORTED BY THE DELTA the service itself reports before the monotonicity walk: "a smaller
	// history delta never rejects more than a larger one" is a statement about the FUNCTION, so the sweep
	// has to be monotone in its own argument (a random ordering would only prove that the draws differ).
	{
		FW3TsrRng                                              Rng;
		std::array<std::pair<float, float>, 64>                Sweep{};
		bool                                                   bBounded = true;
		for (int Sample = 0; Sample < 64; ++Sample)
		{
			const float HistoryValue = Rng.NextFloat(0.0f, 1.0f);
			const FVec3 HistoryColor{ HistoryValue, HistoryValue, HistoryValue };
			const FTsrShadingRejection Result = Post.EvaluateTsrShadingRejectionCpu(Current, HistoryColor,
				std::span<const FVec3>(Flat.data(), Flat.size()), Defaults);
			bBounded = bBounded && (Result.Rejection >= 0.0f) && (Result.Rejection <= 1.0f)
				&& std::isfinite(Result.Rejection);
			Sweep[static_cast<std::size_t>(Sample)] = { Result.RelativeDelta, Result.Rejection };
		}
		std::sort(Sweep.begin(), Sweep.end(),
			[](const std::pair<float, float>& Lhs, const std::pair<float, float>& Rhs)
			{ return Lhs.first < Rhs.first; });
		bool  bMonotone = true;
		float Previous  = -1.0f;
		for (const std::pair<float, float>& Point : Sweep)
		{
			bMonotone = bMonotone && (Point.second >= Previous - 1.0e-6f);
			Previous  = Point.second;
		}
		Expect(bBounded, "W3.1: the rejection stays inside [0, 1] and finite over 64 history colours");
		Expect(bMonotone,
			"W3.1: the rejection is MONOTONE in the shading delta (a smaller history delta never rejects "
			"more than a larger one)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The reprojection field (noise denoise + the majority vote)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW3TsrReprojectionField(const IPostProcessService& Post)
{
	const FVec2 Scale{ static_cast<float>(KW3TsrExtent), static_cast<float>(KW3TsrExtent) };
	const FVec2 Center{ 0.125f, 0.0f };

	// C.1 -- a field that agrees with the centre is left alone (the vote is 8 >= 5 and the average is the
	// centre), for every strength.
	{
		std::array<FVec2, 8> Agree{};
		for (FVec2& Neighbour : Agree)
		{
			Neighbour = Center;
		}
		bool bExact = true;
		for (float Strength = 0.0f; Strength <= 1.0f; Strength += 0.25f)
		{
			const FVec2 Smoothed = Post.SmoothReprojectionFieldCpu(Center,
				std::span<const FVec2>(Agree.data(), Agree.size()), Scale, 4.0f, Strength);
			bExact = bExact && Smoothed.X == Center.X && Smoothed.Y == Center.Y;
		}
		Expect(bExact,
			"W3.1: a field that already agrees with the centre comes through bit-identically (the filter is "
			"not a blur on a coherent field)");
	}

	// C.2 -- THE MAJORITY VOTE. A lone broken texel (24 px of motion) surrounded by a still field must LOSE:
	// fewer than five neighbours agree, so the field replaces the centre outright -- strength-independent.
	{
		const FVec2 Spike{ 24.0f / static_cast<float>(KW3TsrExtent), 0.0f };
		std::array<FVec2, 8> Still{};
		for (FVec2& Neighbour : Still)
		{
			Neighbour = FVec2{ 0.0f, 0.0f };
		}
		bool bReplaced = true;
		for (float Strength = 0.0f; Strength <= 1.0f; Strength += 0.5f)
		{
			const FVec2 Smoothed = Post.SmoothReprojectionFieldCpu(Spike,
				std::span<const FVec2>(Still.data(), Still.size()), Scale, 4.0f, Strength);
			bReplaced = bReplaced && W3TsrNear(Smoothed.X, 0.0, 0.0) && W3TsrNear(Smoothed.Y, 0.0, 0.0);
		}
		std::printf("[W3.1] reprojection field: a 24 px lone spike is replaced by the still field\n");
		Expect(bReplaced,
			"W3.1: HARD: a 24 px spike with eight still neighbours is DISCARDED (0 of 8 agree, so the "
			"centre is the outlier and the field wins) -- this is what stops one broken velocity texel from "
			"streaking a pixel");
	}

	// C.3 -- a coherently noisy field is DENOISED by `Strength`, and the closed form is exact.
	{
		std::array<FVec2, 8> Noisy{};
		for (FVec2& Neighbour : Noisy)
		{
			Neighbour = FVec2{ Center.X + (0.5f / static_cast<float>(KW3TsrExtent)), Center.Y };
		}
		// `coherent = (centre + 8 * 0.5 * (centre + d)) / 5 = centre + 0.8 d`, so the result is
		// `centre + 0.8 * d * strength`.
		const float ExpectedHalf = 0.8f * 0.5f * 0.5f;
		const FVec2 Half = Post.SmoothReprojectionFieldCpu(Center,
			std::span<const FVec2>(Noisy.data(), Noisy.size()), Scale, 4.0f, 0.5f);
		const float MeasuredHalf = (Half.X - Center.X) * static_cast<float>(KW3TsrExtent);
		std::printf("[W3.1] reprojection field: coherent half-pixel noise at strength 0.5 -> %.5f px "
					"(closed form %.5f)\n",
			static_cast<double>(MeasuredHalf), static_cast<double>(ExpectedHalf));
		Expect(W3TsrNear(MeasuredHalf, ExpectedHalf, 1.0e-4),
			"W3.1: HARD: a coherent field is denoised by exactly `0.8 * d * strength` (the 1.0-centre / "
			"0.5-neighbour weights and the blend are both correct)");
		const FVec2 Full = Post.SmoothReprojectionFieldCpu(Center,
			std::span<const FVec2>(Noisy.data(), Noisy.size()), Scale, 4.0f, 1.0f);
		Expect(W3TsrNear((Full.X - Center.X) * static_cast<float>(KW3TsrExtent), 0.4, 1.0e-4),
			"W3.1: at strength 1 the result is the coherent average (0.8 * 0.5 = 0.4 px here)");
	}

	// C.4 -- one far neighbour among seven coherent ones is discarded, and the centre stays trusted.
	{
		std::array<FVec2, 8> Mixed{};
		for (FVec2& Neighbour : Mixed)
		{
			Neighbour = Center;
		}
		Mixed[3] = FVec2{ Center.X + (40.0f / static_cast<float>(KW3TsrExtent)), Center.Y };
		const FVec2 Smoothed = Post.SmoothReprojectionFieldCpu(Center,
			std::span<const FVec2>(Mixed.data(), Mixed.size()), Scale, 4.0f, 1.0f);
		Expect(W3TsrNear(Smoothed.X, Center.X, 1.0e-6) && W3TsrNear(Smoothed.Y, Center.Y, 1.0e-6),
			"W3.1: HARD: one 40 px outlier among seven coherent neighbours is discarded, so the average is "
			"still the centre (an object boundary keeps its own motion)");
	}

	// C.5 -- an empty field is a no-op and the function is a pure function of its arguments.
	{
		const FVec2 Empty = Post.SmoothReprojectionFieldCpu(Center, std::span<const FVec2>(), Scale, 4.0f,
			1.0f);
		Expect(Empty.X == Center.X && Empty.Y == Center.Y,
			"W3.1: an empty neighbourhood returns the centre untouched (no division by zero)");

		std::array<FVec2, 8> Agree{};
		for (FVec2& Neighbour : Agree)
		{
			Neighbour = FVec2{ Center.X + 0.001f, Center.Y - 0.002f };
		}
		const FVec2 First = Post.SmoothReprojectionFieldCpu(Center,
			std::span<const FVec2>(Agree.data(), Agree.size()), Scale, 4.0f, 0.5f);
		const FVec2 Second = Post.SmoothReprojectionFieldCpu(Center,
			std::span<const FVec2>(Agree.data(), Agree.size()), Scale, 4.0f, 0.5f);
		Expect(First.X == Second.X && First.Y == Second.Y,
			"W3.1: the field smoothing is a PURE function (two calls are bit-identical)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The low-resolution -> target-resolution reconstruction
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `8x8` low-resolution pattern the reconstruction tests use (every value exact in binary16).
inline void W3TsrMakeLowResolutionPattern(std::vector<FVec3>& OutImage, std::uint32_t Extent)
{
	OutImage.clear();
	OutImage.reserve(static_cast<std::size_t>(Extent) * Extent);
	for (std::uint32_t Y = 0; Y < Extent; ++Y)
	{
		for (std::uint32_t X = 0; X < Extent; ++X)
		{
			const float Value = static_cast<float>(((X * 3u) + (Y * 5u)) % 7u) / 8.0f;
			OutImage.push_back(FVec3{ Value, Value * 0.5f, 1.0f - Value });
		}
	}
}

inline void TestW3TsrReconstruction(const IPostProcessService& Post)
{
	std::vector<FVec3> Low;
	W3TsrMakeLowResolutionPattern(Low, KW3TsrLowExtent);
	const std::span<const FVec3> LowSpan(Low.data(), Low.size());

	// D.1 -- the TEXEL-CENTRE IDENTITY: at `Uv == (i + 0.5) / N` the 5-tap Catmull-Rom collapses onto the
	// texel itself (W0 == W3 == 0 and W1 == 1), which is what makes a 100% render scale free.
	{
		float Worst = 0.0f;
		for (std::uint32_t Y = 0; Y < KW3TsrLowExtent; ++Y)
		{
			for (std::uint32_t X = 0; X < KW3TsrLowExtent; ++X)
			{
				const float ExtentF = static_cast<float>(KW3TsrLowExtent);
				const FVec2 Uv{ (static_cast<float>(X) + 0.5f) / ExtentF,
					(static_cast<float>(Y) + 0.5f) / ExtentF };
				const FVec3 Reconstructed = Post.ReconstructTsrUpsampleCpu(LowSpan, KW3TsrLowExtent,
					KW3TsrLowExtent, Uv, 0.75f);
				const FVec3& Expected = Low[(static_cast<std::size_t>(Y) * KW3TsrLowExtent) + X];
				Worst = (std::max)(Worst, (std::max)((std::max)(std::fabs(Reconstructed.X - Expected.X),
													 std::fabs(Reconstructed.Y - Expected.Y)),
					std::fabs(Reconstructed.Z - Expected.Z)));
			}
		}
		std::printf("[W3.1] reconstruction texel-centre identity: worst error %.3e\n",
			static_cast<double>(Worst));
		Expect(Worst < 1.0e-6f,
			"W3.1: HARD: at a texel centre the reconstruction is the IDENTITY within 1e-6 (a 100% render "
			"scale cannot soften an image)");
	}

	// D.2 -- a uniform image reconstructs to the same value EVERYWHERE (the weights sum to 1 per axis).
	{
		std::vector<FVec3> Uniform(static_cast<std::size_t>(KW3TsrLowExtent) * KW3TsrLowExtent,
			FVec3{ 0.375f, 0.375f, 0.375f });
		const std::span<const FVec3> UniformSpan(Uniform.data(), Uniform.size());
		FW3TsrRng                   Rng;
		float                       Worst = 0.0f;
		for (int Sample = 0; Sample < 128; ++Sample)
		{
			const FVec2 Uv{ Rng.NextFloat(0.0f, 1.0f), Rng.NextFloat(0.0f, 1.0f) };
			const FVec3 Reconstructed = Post.ReconstructTsrUpsampleCpu(UniformSpan, KW3TsrLowExtent,
				KW3TsrLowExtent, Uv, 1.0f);
			Worst = (std::max)(Worst, std::fabs(Reconstructed.X - 0.375f));
		}
		Expect(Worst < 1.0e-6f,
			"W3.1: HARD: a uniform image reconstructs to its own value at EVERY UV (the kernel is a "
			"partition of unity, so it cannot brighten or darken an image)");
	}

	// D.3 -- the CUBIC reproduces a LINEAR ramp exactly in the interior (a property a bilinear upsample
	// shares, and a box filter does not): the reconstruction is a genuine interpolating kernel.
	{
		constexpr std::uint32_t KRampExtent = 16u;
		std::vector<FVec3>      Ramp;
		Ramp.reserve(static_cast<std::size_t>(KRampExtent) * KRampExtent);
		for (std::uint32_t Y = 0; Y < KRampExtent; ++Y)
		{
			for (std::uint32_t X = 0; X < KRampExtent; ++X)
			{
				const float Value = (static_cast<float>(X) + 0.5f) / static_cast<float>(KRampExtent);
				Ramp.push_back(FVec3{ Value, Value, Value });
			}
		}
		const std::span<const FVec3> RampSpan(Ramp.data(), Ramp.size());
		float                       Worst = 0.0f;
		for (std::uint32_t Step = 0; Step <= 32u; ++Step)
		{
			const float U = 0.25f + (0.5f * (static_cast<float>(Step) / 32.0f));
			const FVec3 Reconstructed = Post.ReconstructTsrUpsampleCpu(RampSpan, KRampExtent,
				KRampExtent, FVec2{ U, 0.5f }, 1.0f);
			Worst = (std::max)(Worst, std::fabs(Reconstructed.X - U));
		}
		std::printf("[W3.1] reconstruction linear-ramp exactness: worst error %.3e\n",
			static_cast<double>(Worst));
		Expect(Worst < 5.0e-3f,
			"W3.1: HARD: full sharpness reproduces a LINEAR ramp to 5e-3 in the interior (the Catmull-Rom "
			"weights carry the first two moments, so the reconstruction is a real cubic interpolation)");
	}

	// D.4 -- sharpness 0 is a PLAIN BILINEAR fetch, computed here independently from the texels involved.
	{
		constexpr std::uint32_t KGridExtent = 16u;
		std::vector<FVec3>      Grid;
		Grid.reserve(static_cast<std::size_t>(KGridExtent) * KGridExtent);
		for (std::uint32_t Y = 0; Y < KGridExtent; ++Y)
		{
			for (std::uint32_t X = 0; X < KGridExtent; ++X)
			{
				Grid.push_back(FVec3{ static_cast<float>(X) / static_cast<float>(KGridExtent),
					static_cast<float>(Y) / static_cast<float>(KGridExtent), 0.5f });
			}
		}
		const float U = 0.3125f; // `U * 16 - 0.5 = 4.5`: between texels 4 and 5
		const float V = 0.4375f; // `V * 16 - 0.5 = 6.5`: between texels 6 and 7
		const FVec3 Reconstructed = Post.ReconstructTsrUpsampleCpu(std::span<const FVec3>(Grid.data(),
																	   Grid.size()),
			KGridExtent, KGridExtent, FVec2{ U, V }, 0.0f);
		const float ExpectedX = ((4.0f / 16.0f) + (5.0f / 16.0f)) * 0.5f;
		const float ExpectedY = ((6.0f / 16.0f) + (7.0f / 16.0f)) * 0.5f;
		std::printf("[W3.1] reconstruction sharpness 0: (%.5f, %.5f) expected (%.5f, %.5f)\n",
			static_cast<double>(Reconstructed.X), static_cast<double>(Reconstructed.Y),
			static_cast<double>(ExpectedX), static_cast<double>(ExpectedY));
		Expect(W3TsrNear(Reconstructed.X, ExpectedX, 1.0e-6)
				&& W3TsrNear(Reconstructed.Y, ExpectedY, 1.0e-6),
			"W3.1: HARD: UpsampleSharpness == 0 is exactly a bilinear fetch (U = 0.3125 lands between "
			"texels 4 and 5, V = 0.4375 between 6 and 7)");
	}

	// D.5 -- a degenerate input is refused instead of reading out of bounds, and the result is a pure
	// function of the arguments.
	{
		const FVec3 Empty = Post.ReconstructTsrUpsampleCpu(std::span<const FVec3>(), 0u, 0u,
			FVec2{ 0.5f, 0.5f }, 0.75f);
		Expect(Empty.X == 0.0f && Empty.Y == 0.0f && Empty.Z == 0.0f,
			"W3.1: an empty / zero-extent image answers a zero colour (no out-of-bounds read)");
		const FVec3 First = Post.ReconstructTsrUpsampleCpu(LowSpan, KW3TsrLowExtent, KW3TsrLowExtent,
			FVec2{ 0.31f, 0.72f }, 0.75f);
		const FVec3 Second = Post.ReconstructTsrUpsampleCpu(LowSpan, KW3TsrLowExtent, KW3TsrLowExtent,
			FVec2{ 0.31f, 0.72f }, 0.75f);
		Expect(First.X == Second.X && First.Y == Second.Y && First.Z == Second.Z,
			"W3.1: the reconstruction is a PURE function (two calls are bit-identical)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The PostProcessVolume spatial blend
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The "outdoor" base look the volume tests blend from.
[[nodiscard]] inline FPostProcessParams W3TsrOutdoorBase()
{
	FPostProcessParams Base;
	Base.BloomThreshold             = 1.0f;
	Base.BloomIntensity             = 0.05f;
	Base.Saturation                 = 1.0f;
	Base.Contrast                   = 1.0f;
	Base.WhiteBalanceKelvin         = 6500.0f;
	Base.ManualEV100                = 0.0f;
	Base.VignetteIntensity          = 0.0f;
	Base.WhitePoint                 = 4.0f;
	Base.LocalExposure.bEnabled     = false;
	return Base;
}

/// @brief The "interior" volume: warm, two stops darker, vignetted, saturation pulled down.
[[nodiscard]] inline FPostProcessVolumeDesc W3TsrInteriorVolume()
{
	FPostProcessVolumeDesc Volume;
	Volume.BoundsMin    = FVec3{ -20.0f, -20.0f, -20.0f };
	Volume.BoundsMax    = FVec3{ 20.0f, 20.0f, 20.0f };
	Volume.BlendRadius  = 10.0f;
	Volume.Priority     = 1;
	Volume.Weight       = 1.0f;
	Volume.OverrideMask = Maho::ToMask(EPostProcessOverrideType::ColorGrading)
		| EPostProcessOverrideType::Exposure | EPostProcessOverrideType::Vignette;
	Volume.Overrides.WhiteBalanceKelvin = 3200.0f;
	Volume.Overrides.Saturation         = 0.8f;
	Volume.Overrides.ManualEV100        = -2.0f;
	Volume.Overrides.VignetteIntensity  = 0.4f;
	// A field the volume must NOT touch, because its group is not in the mask.
	Volume.Overrides.BloomIntensity = 0.9f;
	return Volume;
}

inline void TestW3TsrVolumes(const IPostProcessService& Post)
{
	const FPostProcessParams      Base      = W3TsrOutdoorBase();
	const FPostProcessVolumeDesc  Interior  = W3TsrInteriorVolume();
	const std::array<FPostProcessVolumeDesc, 1> Volumes{ Interior };
	const std::span<const FPostProcessVolumeDesc> VolumeSpan(Volumes.data(), Volumes.size());

	// E.1 -- inside the AABB with weight 1 and a group mask: the masked fields are EXACTLY the volume's,
	// and a masked-out field is untouched (which is the whole point of an OverrideMask).
	{
		const FPostProcessVolumeBlendResult Inside = Maho::EvaluatePostProcessVolumes(FVec3{ 0.0f, 0.0f, 0.0f },
			VolumeSpan, Base);
		Expect(Inside.AppliedVolumes == 1u && Inside.TotalWeight == 1.0f
				&& Inside.NearestDistance == 0.0f,
			"W3.1: a volume containing the camera applies with weight 1 at distance 0");
		Expect(Inside.Params.WhiteBalanceKelvin == 3200.0f && Inside.Params.Saturation == 0.8f
				&& Inside.Params.ManualEV100 == -2.0f && Inside.Params.VignetteIntensity == 0.4f,
			"W3.1: HARD: inside the volume the three MASKED groups are exactly the volume's values");
		Expect(Inside.Params.BloomIntensity == Base.BloomIntensity
				&& Inside.Params.BloomThreshold == Base.BloomThreshold,
			"W3.1: HARD: the Bloom group is NOT in the mask, so it is untouched (a volume cannot leak a "
			"parameter group it does not own)");
		Expect(Inside.EffectiveMask == Interior.OverrideMask,
			"W3.1: EffectiveMask reports the applied volume's own mask");
	}

	// E.2 -- far outside: nothing applies and the base block comes through bit-identically.
	{
		const FPostProcessVolumeBlendResult Outside = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 200.0f }, VolumeSpan, Base);
		Expect(Outside.AppliedVolumes == 0u && Outside.TotalWeight == 0.0f
				&& Outside.EffectiveMask == 0u,
			"W3.1: a camera 180 m outside a 10 m blend radius applies NO volume");
		Expect(W3TsrSameParams(Outside.Params, Base),
			"W3.1: HARD: with no volume applying, the base block comes through field-for-field identical");
	}

	// E.3 -- the LINEAR distance falloff: 5 m outside a 10 m radius is exactly half the volume.
	{
		const FPostProcessVolumeBlendResult Half = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 25.0f }, VolumeSpan, Base);
		const float ExpectedKelvin = Base.WhiteBalanceKelvin
			+ ((Interior.Overrides.WhiteBalanceKelvin - Base.WhiteBalanceKelvin) * 0.5f);
		std::printf("[W3.1] volume falloff: 5 m outside a 10 m radius -> weight %.4f, kelvin %.1f "
					"(expected %.1f)\n",
			static_cast<double>(Half.TotalWeight), static_cast<double>(Half.Params.WhiteBalanceKelvin),
			static_cast<double>(ExpectedKelvin));
		Expect(W3TsrNear(Half.TotalWeight, 0.5, 1.0e-6),
			"W3.1: HARD: the distance weight is 1 - distance / BlendRadius (5 of 10 m -> 0.5)");
		Expect(W3TsrNear(Half.Params.WhiteBalanceKelvin, ExpectedKelvin, 1.0e-3),
			"W3.1: HARD: a half weight LERPs the value halfway (6500 -> 4850 K), not a step");
		Expect(W3TsrNear(Half.NearestDistance, 5.0, 1.0e-4),
			"W3.1: NearestDistance reports the real AABB distance (5 m here)");

		const FPostProcessVolumeBlendResult AtRadius = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 30.0f }, VolumeSpan, Base);
		Expect(AtRadius.AppliedVolumes == 0u && W3TsrSameParams(AtRadius.Params, Base),
			"W3.1: exactly at BlendRadius the weight is 0, so the volume is dropped entirely");

		// `BlendRadius == 0` is a HARD switch (what a cave mouth / a doorway wants).
		FPostProcessVolumeDesc Hard         = Interior;
		Hard.BlendRadius                    = 0.0f;
		const std::array<FPostProcessVolumeDesc, 1> HardVolumes{ Hard };
		const FPostProcessVolumeBlendResult HardInside = Maho::EvaluatePostProcessVolumes(
			FVec3{ 19.0f, 0.0f, 0.0f }, std::span<const FPostProcessVolumeDesc>(HardVolumes.data(),
				HardVolumes.size()), Base);
		const FPostProcessVolumeBlendResult HardOutside = Maho::EvaluatePostProcessVolumes(
			FVec3{ 20.5f, 0.0f, 0.0f }, std::span<const FPostProcessVolumeDesc>(HardVolumes.data(),
				HardVolumes.size()), Base);
		Expect(HardInside.AppliedVolumes == 1u && HardInside.TotalWeight == 1.0f,
			"W3.1: BlendRadius == 0 keeps the volume a hard switch INSIDE the box");
		Expect(HardOutside.AppliedVolumes == 0u,
			"W3.1: BlendRadius == 0 makes the volume a hard switch OUTSIDE the box (no falloff)");
	}

	// E.4 -- PRIORITY: the higher priority wins and the array order cannot change the answer.
	{
		FPostProcessVolumeDesc Low  = Interior;
		Low.Priority                = 0;
		Low.OverrideMask            = Maho::ToMask(EPostProcessOverrideType::ToneCurve);
		Low.Overrides.WhitePoint    = 4.0f;
		FPostProcessVolumeDesc High = Interior;
		High.Priority               = 5;
		High.OverrideMask           = Maho::ToMask(EPostProcessOverrideType::ToneCurve);
		High.Overrides.WhitePoint   = 8.0f;

		const std::array<FPostProcessVolumeDesc, 2> Ascending{ Low, High };
		const std::array<FPostProcessVolumeDesc, 2> Descending{ High, Low };
		const FPostProcessVolumeBlendResult First = Maho::EvaluatePostProcessVolumes(FVec3{ 0.0f, 0.0f, 0.0f },
			std::span<const FPostProcessVolumeDesc>(Ascending.data(), Ascending.size()), Base);
		const FPostProcessVolumeBlendResult Second = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 0.0f },
			std::span<const FPostProcessVolumeDesc>(Descending.data(), Descending.size()), Base);
		std::printf("[W3.1] volume priority: white point %.3f (array order A) / %.3f (array order B)\n",
			static_cast<double>(First.Params.WhitePoint), static_cast<double>(Second.Params.WhitePoint));
		Expect(First.Params.WhitePoint == 8.0f && Second.Params.WhitePoint == 8.0f,
			"W3.1: HARD: the higher priority wins in BOTH array orders (ascending-priority evaluation, not "
			"document order)");
		Expect(W3TsrSameParams(First.Params, Second.Params) && First.TotalWeight == Second.TotalWeight,
			"W3.1: HARD: the two array orders produce a field-for-field identical block");
		Expect(First.AppliedVolumes == 2u,
			"W3.1: both volumes are counted as applied (the second paints over the first)");
	}

	// E.5 -- the SEQUENTIAL blend arithmetic, and the documented STABILITY on equal priorities.
	{
		FPostProcessVolumeDesc First = Interior;
		First.Priority               = 0;
		First.Weight                 = 0.5f;
		First.OverrideMask           = Maho::ToMask(EPostProcessOverrideType::ToneCurve);
		First.Overrides.WhitePoint   = 6.0f;
		FPostProcessVolumeDesc Second = Interior;
		Second.Priority               = 1;
		Second.Weight                 = 0.5f;
		Second.OverrideMask           = Maho::ToMask(EPostProcessOverrideType::ToneCurve);
		Second.Overrides.WhitePoint   = 10.0f;
		const std::array<FPostProcessVolumeDesc, 2> Volumes2{ First, Second };
		const FPostProcessVolumeBlendResult Result = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 0.0f },
			std::span<const FPostProcessVolumeDesc>(Volumes2.data(), Volumes2.size()), Base);
		// `4 -> lerp(4, 6, 0.5) = 5 -> lerp(5, 10, 0.5) = 7.5`.
		std::printf("[W3.1] volume sequential blend: white point %.3f (expected 7.5), total weight %.3f\n",
			static_cast<double>(Result.Params.WhitePoint), static_cast<double>(Result.TotalWeight));
		Expect(W3TsrNear(Result.Params.WhitePoint, 7.5, 1.0e-6),
			"W3.1: HARD: the blend is a SEQUENTIAL lerp in ascending priority (4 -> 5 -> 7.5)");
		Expect(W3TsrNear(Result.TotalWeight, 0.75, 1.0e-6),
			"W3.1: TotalWeight accumulates as `w1 + (1 - w1) * w2` (0.75 here)");

		// Equal priorities: array order decides, and it is STABLE (not an `<algorithm>` detail).
		First.Priority  = 0;
		Second.Priority = 0;
		const std::array<FPostProcessVolumeDesc, 2> TieAB{ First, Second };
		const std::array<FPostProcessVolumeDesc, 2> TieBA{ Second, First };
		const FPostProcessVolumeBlendResult TieFirst = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 0.0f },
			std::span<const FPostProcessVolumeDesc>(TieAB.data(), TieAB.size()), Base);
		const FPostProcessVolumeBlendResult TieSecond = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 0.0f },
			std::span<const FPostProcessVolumeDesc>(TieBA.data(), TieBA.size()), Base);
		// `A then B`: 4 -> 5 -> 7.5. `B then A`: 4 -> 7 -> 6.5.
		Expect(W3TsrNear(TieFirst.Params.WhitePoint, 7.5, 1.0e-6)
				&& W3TsrNear(TieSecond.Params.WhitePoint, 6.5, 1.0e-6),
			"W3.1: HARD: on EQUAL priorities the blend follows ARRAY order (stable: A,B -> 7.5 and B,A -> "
			"6.5), which is what makes the evaluator deterministic across compilers");
	}

	// E.6 -- weight 0 and `bEnabled == false` are both skipped, and the 64-volume cap is honoured.
	{
		FPostProcessVolumeDesc ZeroWeight = Interior;
		ZeroWeight.Weight                 = 0.0f;
		FPostProcessVolumeDesc Disabled   = Interior;
		Disabled.bEnabled                 = false;
		const std::array<FPostProcessVolumeDesc, 2> Skipped{ ZeroWeight, Disabled };
		const FPostProcessVolumeBlendResult Result = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 0.0f },
			std::span<const FPostProcessVolumeDesc>(Skipped.data(), Skipped.size()), Base);
		Expect(Result.AppliedVolumes == 0u && W3TsrSameParams(Result.Params, Base),
			"W3.1: a zero-weight volume and a disabled volume are both skipped");

		std::vector<FPostProcessVolumeDesc> Many;
		Many.reserve(Maho::KPostProcessMaxVolumes + 6u);
		for (std::uint32_t Index = 0; Index < Maho::KPostProcessMaxVolumes + 6u; ++Index)
		{
			FPostProcessVolumeDesc Volume = Interior;
			Volume.Priority               = static_cast<std::int32_t>(Index);
			Volume.Weight                 = 1.0f;
			Many.push_back(Volume);
		}
		const FPostProcessVolumeBlendResult Capped = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 0.0f }, std::span<const FPostProcessVolumeDesc>(Many.data(), Many.size()),
			Base);
		Expect(Capped.AppliedVolumes == Maho::KPostProcessMaxVolumes,
			"W3.1: the evaluator considers at most KPostProcessMaxVolumes (64) candidates (a documented "
			"cap, not a crash)");
	}

	// E.7 -- CONTINUITY: walking the camera through the door moves the look smoothly, monotonically, and
	// with no jump (the "outdoor cold / indoor warm" transition the plan asks for).
	//
	// The step bound is derived from the walk itself, not picked: the blend spans |6500 - 3200| = 3300 K
	// over a `BlendRadius` of 10 m, and the walk advances 40 m / 200 steps = 0.2 m per step, so the
	// STEEPEST a perfectly continuous (linear) falloff can be is 3300 * 0.2 / 10 = 66 K per step. A hard
	// switch at the doorway would move the whole 3300 K in one step, i.e. 50x the bound below.
	{
		const float KelvinSpan   = std::fabs(Interior.Overrides.WhiteBalanceKelvin
			- Base.WhiteBalanceKelvin);
		const float WalkPerStep  = 40.0f / 200.0f;
		const float AnalyticStep = KelvinSpan * WalkPerStep / (std::max)(Interior.BlendRadius, 1.0e-3f);
		const float StepBudget   = AnalyticStep * 1.5f;
		float       Previous     = Base.WhiteBalanceKelvin;
		bool        bMonotone    = true;
		bool        bContinuous  = true;
		float       WorstStep    = 0.0f;
		for (std::uint32_t Step = 0; Step <= 200u; ++Step)
		{
			const float Z = 40.0f - (40.0f * (static_cast<float>(Step) / 200.0f));
			const FPostProcessVolumeBlendResult Sample = Maho::EvaluatePostProcessVolumes(FVec3{ 0.0f, 0.0f, Z },
				VolumeSpan, Base);
			bMonotone   = bMonotone && (Sample.Params.WhiteBalanceKelvin <= Previous + 1.0e-4f);
			const float Delta = std::fabs(Sample.Params.WhiteBalanceKelvin - Previous);
			WorstStep   = (std::max)(WorstStep, Delta);
			bContinuous = bContinuous && (Delta <= StepBudget);
			Previous    = Sample.Params.WhiteBalanceKelvin;
		}
		std::printf("[W3.1] volume walk: worst step %.2f K per 0.2 m (analytic slope %.2f K, budget %.2f K)\n",
			static_cast<double>(WorstStep), static_cast<double>(AnalyticStep),
			static_cast<double>(StepBudget));
		Expect(bMonotone,
			"W3.1: HARD: walking from 40 m outside to the middle of the room cools the white balance "
			"MONOTONICALLY (6500 K -> 3200 K)");
		Expect(bContinuous,
			"W3.1: HARD: no step exceeds 1.5x the analytic falloff slope, i.e. the blend is continuous "
			"across the whole walk (no visible pop at the doorway)");
	}

	// E.8 -- the CROSS-DLL face: the service's `EvaluatePostProcessVolumesCpu` is the same function.
	{
		const FPostProcessVolumeBlendResult Inline = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, 0.0f, 25.0f }, VolumeSpan, Base);
		const FPostProcessVolumeBlendResult Across = Post.EvaluatePostProcessVolumesCpu(
			FVec3{ 0.0f, 0.0f, 25.0f }, VolumeSpan, Base);
		Expect(W3TsrSameParams(Inline.Params, Across.Params)
				&& Inline.AppliedVolumes == Across.AppliedVolumes
				&& Inline.TotalWeight == Across.TotalWeight,
			"W3.1: HARD: the header-inline evaluator and the DLL's virtual answer identically");
	}

	// E.9 -- the four scenarios the plan names are ONE evaluator: outdoor / indoor / underwater / cave.
	{
		FPostProcessVolumeDesc Water = Interior;
		Water.BoundsMin              = FVec3{ -400.0f, -30.0f, -400.0f };
		Water.BoundsMax              = FVec3{ 400.0f, -10.0f, 400.0f };
		Water.BlendRadius            = 2.0f;
		Water.Priority               = 2;
		Water.OverrideMask           = Maho::ToMask(EPostProcessOverrideType::ColorGrading);
		Water.Overrides.Saturation   = 0.35f;
		Water.Overrides.WhiteBalanceKelvin = 9000.0f;
		const std::array<FPostProcessVolumeDesc, 1> WaterOnly{ Water };
		const FPostProcessVolumeBlendResult Underwater = Maho::EvaluatePostProcessVolumes(
			FVec3{ 0.0f, -20.0f, 0.0f },
			std::span<const FPostProcessVolumeDesc>(WaterOnly.data(), WaterOnly.size()), Base);
		// `Base + (Override - Base) * 1` is not bit-identical to `Override` in float (1.0f + (0.35f - 1.0f)
		// rounds to 0.35000002f), so the full-weight case is graded to 1e-6 rather than with `==`.
		Expect(Underwater.AppliedVolumes == 1u
				&& W3TsrNear(Underwater.Params.Saturation, 0.35, 1.0e-6)
				&& Underwater.Params.WhiteBalanceKelvin == 9000.0f,
			"W3.1: a 400x400 m underwater slab is the same evaluator (blue-green, desaturated)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// F. Local exposure (bilateral contrast compression)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds a 3x3 neighbourhood of `Colour` with the real pixel distances of a 3x3 window.
inline void W3TsrMakeNeighbourhood(const FVec3& Colour, std::array<FVec3, 9>& OutColours,
	std::array<float, 9>& OutDistances)
{
	for (std::uint32_t Index = 0; Index < 9u; ++Index)
	{
		OutColours[Index]   = Colour;
		const int OffsetX   = static_cast<int>(Index % 3u) - 1;
		const int OffsetY   = static_cast<int>(Index / 3u) - 1;
		OutDistances[Index] = std::sqrt(static_cast<float>((OffsetX * OffsetX) + (OffsetY * OffsetY)));
	}
}

inline void TestW3TsrLocalExposure(const IPostProcessService& Post)
{
	const FLocalExposureParams Defaults;
	std::array<FVec3, 9>       Colours{};
	std::array<float, 9>       Distances{};

	// F.1 -- THE IDENTITY AT THE PIVOTS: a uniform 0.18 grey has no local detail, sits between the two
	// pivots, so every term of the log gain is zero and the gain is EXACTLY 1.
	{
		W3TsrMakeNeighbourhood(FVec3{ 0.18f, 0.18f, 0.18f }, Colours, Distances);
		const float Gain = Post.ComputeLocalExposureGainCpu(FVec3{ 0.18f, 0.18f, 0.18f },
			std::span<const FVec3>(Colours.data(), Colours.size()),
			std::span<const float>(Distances.data(), Distances.size()), Defaults);
		std::printf("[W3.1] local exposure: uniform 0.18 grey -> gain %.6f\n", static_cast<double>(Gain));
		Expect(W3TsrNear(Gain, 1.0, 1.0e-6),
			"W3.1: HARD: a uniform middle grey between the pivots gets gain EXACTLY 1 (the kernel is the "
			"identity on a flat, correctly exposed image)");
	}

	// F.2 -- the shadow lift and the highlight tame, on uniform patches (so only the region term acts).
	{
		W3TsrMakeNeighbourhood(FVec3{ 0.01f, 0.01f, 0.01f }, Colours, Distances);
		const float DarkGain = Post.ComputeLocalExposureGainCpu(FVec3{ 0.01f, 0.01f, 0.01f },
			std::span<const FVec3>(Colours.data(), Colours.size()),
			std::span<const float>(Distances.data(), Distances.size()), Defaults);
		W3TsrMakeNeighbourhood(FVec3{ 20.0f, 20.0f, 20.0f }, Colours, Distances);
		const float BrightGain = Post.ComputeLocalExposureGainCpu(FVec3{ 20.0f, 20.0f, 20.0f },
			std::span<const FVec3>(Colours.data(), Colours.size()),
			std::span<const float>(Distances.data(), Distances.size()), Defaults);
		std::printf("[W3.1] local exposure: 0.01 nits -> gain %.4f, 20 nits -> gain %.4f\n",
			static_cast<double>(DarkGain), static_cast<double>(BrightGain));
		Expect(DarkGain > 1.5f,
			"W3.1: HARD: a dark region (0.01 nits, 2.6 stops below the shadow pivot) is LIFTED (gain > 1.5) "
			"-- the shadow detail survives");
		Expect(BrightGain < 0.5f,
			"W3.1: HARD: a bright region (20 nits) is TAMED (gain < 0.5) -- the highlight stops clipping");
		Expect(BrightGain >= Defaults.MinGain - 1.0e-6f && DarkGain <= Defaults.MaxGain + 1.0e-6f,
			"W3.1: both gains stay inside the documented [MinGain, MaxGain] bounds");
	}

	// F.3 -- the local CONTRAST COMPRESSION: a 2-stop bright/dark checkerboard is squeezed toward its
	// neighbourhood average, so the ratio between the two pixels SHRINKS.
	{
		const FVec3 Dark{ 0.02f, 0.02f, 0.02f };
		const FVec3 Bright{ 2.0f, 2.0f, 2.0f };
		std::array<FVec3, 9> Mixed{};
		std::array<float, 9> MixedDistances{};
		for (std::uint32_t Index = 0; Index < 9u; ++Index)
		{
			Mixed[Index] = ((Index & 1u) == 0u) ? Bright : Dark;
			const int OffsetX   = static_cast<int>(Index % 3u) - 1;
			const int OffsetY   = static_cast<int>(Index / 3u) - 1;
			MixedDistances[Index] = std::sqrt(static_cast<float>((OffsetX * OffsetX) + (OffsetY * OffsetY)));
		}
		const FVec3 DarkGraded   = Post.ApplyLocalExposureCpu(Dark,
			std::span<const FVec3>(Mixed.data(), Mixed.size()),
			std::span<const float>(MixedDistances.data(), MixedDistances.size()), Defaults);
		const FVec3 BrightGraded = Post.ApplyLocalExposureCpu(Bright,
			std::span<const FVec3>(Mixed.data(), Mixed.size()),
			std::span<const float>(MixedDistances.data(), MixedDistances.size()), Defaults);
		const float RatioBefore = Bright.X / Dark.X;
		const float RatioAfter  = BrightGraded.X / DarkGraded.X;
		std::printf("[W3.1] local exposure contrast: ratio %.3f -> %.3f (dark %.4f, bright %.4f)\n",
			static_cast<double>(RatioBefore), static_cast<double>(RatioAfter),
			static_cast<double>(DarkGraded.X), static_cast<double>(BrightGraded.X));
		Expect(RatioAfter < RatioBefore * 0.9f,
			"W3.1: HARD: the local contrast really COMPRESSES (a 100:1 patch pair becomes less than 90:1)");
		Expect(DarkGraded.X > Dark.X && BrightGraded.X < Bright.X,
			"W3.1: the dark side is lifted AND the bright side is pulled down (both halves of the "
			"compression act)");
	}

	// F.4 -- the BILATERAL range term: a single bright neighbour must not move the gain when the range
	// sigma is tight, and must move it when the sigma is wide.
	//
	// `DetailCompression` is ZEROED for this pair on purpose: with it active, the local-contrast term and the
	// region term of the same neighbour have opposite signs and almost cancel (a genuinely interesting
	// property of the formula, but not the one under test here), which would hide the range gaussian.
	{
		const FVec3 Dark{ 0.02f, 0.02f, 0.02f };
		std::array<FVec3, 9> Neighbours{};
		std::array<float, 9> NeighbourDistances{};
		W3TsrMakeNeighbourhood(Dark, Neighbours, NeighbourDistances);
		Neighbours[5]         = FVec3{ 5.0f, 5.0f, 5.0f }; // one very bright neighbour, 1 px away
		NeighbourDistances[5] = 1.0f;

		FLocalExposureParams RegionOnly = Defaults;
		RegionOnly.DetailCompression     = 0.0f;

		W3TsrMakeNeighbourhood(Dark, Colours, Distances);
		const float UniformGain = Post.ComputeLocalExposureGainCpu(Dark,
			std::span<const FVec3>(Colours.data(), Colours.size()),
			std::span<const float>(Distances.data(), Distances.size()), RegionOnly);

		FLocalExposureParams Tight = RegionOnly;
		Tight.LuminanceSigma        = 0.25f;
		const float TightGain = Post.ComputeLocalExposureGainCpu(Dark,
			std::span<const FVec3>(Neighbours.data(), Neighbours.size()),
			std::span<const float>(NeighbourDistances.data(), NeighbourDistances.size()), Tight);

		FLocalExposureParams Wide = RegionOnly;
		Wide.LuminanceSigma        = 16.0f;
		const float WideGain = Post.ComputeLocalExposureGainCpu(Dark,
			std::span<const FVec3>(Neighbours.data(), Neighbours.size()),
			std::span<const float>(NeighbourDistances.data(), NeighbourDistances.size()), Wide);

		std::printf("[W3.1] local exposure bilateral: uniform %.4f, tight sigma %.4f, wide sigma %.4f\n",
			static_cast<double>(UniformGain), static_cast<double>(TightGain),
			static_cast<double>(WideGain));
		Expect(W3TsrNear(TightGain, UniformGain, 1.0e-3),
			"W3.1: HARD: with a tight range sigma a 5.0-nit neighbour is INVISIBLE to a 0.02-nit pixel -- the "
			"bilateral term is what keeps a lit window from flattening the alley beside it");
		Expect(std::fabs(WideGain - TightGain) > 0.05f,
			"W3.1: HARD: widening the range sigma makes the same neighbour matter, so the gain moves by more "
			"than 0.05 (the range gaussian is a real control)");
	}

	// F.5 -- the gain is bounded for every input, and the kernel is a pure function.
	{
		FW3TsrRng Rng;
		bool      bBounded = true;
		for (int Sample = 0; Sample < 128; ++Sample)
		{
			const FVec3 Center{ Rng.NextFloat(0.0f, 100.0f), Rng.NextFloat(0.0f, 100.0f),
				Rng.NextFloat(0.0f, 100.0f) };
			std::array<FVec3, 9> Neighbours{};
			std::array<float, 9> NeighbourDistances{};
			for (std::uint32_t Index = 0; Index < 9u; ++Index)
			{
				Neighbours[Index] = FVec3{ Rng.NextFloat(0.0f, 100.0f), Rng.NextFloat(0.0f, 100.0f),
					Rng.NextFloat(0.0f, 100.0f) };
				NeighbourDistances[Index] = Rng.NextFloat(0.0f, 3.0f);
			}
			const float Gain = Post.ComputeLocalExposureGainCpu(Center,
				std::span<const FVec3>(Neighbours.data(), Neighbours.size()),
				std::span<const float>(NeighbourDistances.data(), NeighbourDistances.size()), Defaults);
			bBounded = bBounded && (Gain >= Defaults.MinGain - 1.0e-6f)
				&& (Gain <= Defaults.MaxGain + 1.0e-6f) && std::isfinite(Gain);
		}
		Expect(bBounded,
			"W3.1: the gain stays inside [MinGain, MaxGain] and finite over 128 random neighbourhoods");

		W3TsrMakeNeighbourhood(FVec3{ 0.4f, 0.3f, 0.2f }, Colours, Distances);
		const float First = Post.ComputeLocalExposureGainCpu(FVec3{ 0.4f, 0.3f, 0.2f },
			std::span<const FVec3>(Colours.data(), Colours.size()),
			std::span<const float>(Distances.data(), Distances.size()), Defaults);
		const float Second = Post.ComputeLocalExposureGainCpu(FVec3{ 0.4f, 0.3f, 0.2f },
			std::span<const FVec3>(Colours.data(), Colours.size()),
			std::span<const float>(Distances.data(), Distances.size()), Defaults);
		Expect(First == Second, "W3.1: the local-exposure gain is a PURE function (two calls are equal)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G. Motion blur (the velocity-reconstruction kernel)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW3TsrMotionBlur(const IPostProcessService& Post)
{
	const FMotionBlurParams Defaults;

	// G.1 -- a static pixel is exactly one centred tap (so a caller can skip the whole loop).
	{
		const FMotionBlurKernel Kernel = Post.ComputeMotionBlurKernelCpu(FVec2{ 0.0f, 0.0f }, KW3TsrExtent,
			KW3TsrExtent, Defaults);
		Expect(Kernel.bStatic && Kernel.SampleCount == 1u && Kernel.Weights[0] == 1.0f
				&& Kernel.OffsetsUv[0].X == 0.0f && Kernel.BlurLengthPixels == 0.0f,
			"W3.1: HARD: a still pixel produces ONE centred tap of weight 1 (bStatic, 0 px of blur)");
	}

	// G.2 -- symmetry + unit sum: the offsets are symmetric about the centre and the weights sum to 1, so the
	// kernel cannot shift or re-expose the image.
	const FVec2 Velocity{ 8.0f / static_cast<float>(KW3TsrExtent), 0.0f };
	const FMotionBlurKernel Kernel = Post.ComputeMotionBlurKernelCpu(Velocity, KW3TsrExtent, KW3TsrExtent,
		Defaults);
	{
		float WeightSum   = 0.0f;
		FVec2 OffsetMoment{ 0.0f, 0.0f };
		bool  bIncreasing = true;
		for (std::uint32_t Tap = 0; Tap < Kernel.SampleCount; ++Tap)
		{
			WeightSum += Kernel.Weights[Tap];
			OffsetMoment += Kernel.OffsetsUv[Tap] * Kernel.Weights[Tap];
			if (Tap > 0u)
			{
				bIncreasing = bIncreasing && (Kernel.OffsetsUv[Tap].X > Kernel.OffsetsUv[Tap - 1u].X);
			}
		}
		std::printf("[W3.1] motion blur: %u taps, weight sum %.6f, offset moment (%.3e, %.3e), %.3f px\n",
			Kernel.SampleCount, static_cast<double>(WeightSum), static_cast<double>(OffsetMoment.X),
			static_cast<double>(OffsetMoment.Y), static_cast<double>(Kernel.BlurLengthPixels));
		Expect(Kernel.SampleCount == Defaults.SampleCount && Defaults.SampleCount == 8u,
			"W3.1: the kernel honours the requested sample count (8 taps by default)");
		Expect(W3TsrNear(WeightSum, 1.0, 1.0e-6),
			"W3.1: HARD: the tent weights sum to EXACTLY 1 (the kernel is energy preserving)");
		Expect(W3TsrNear(OffsetMoment.X, 0.0, 1.0e-7) && W3TsrNear(OffsetMoment.Y, 0.0, 1.0e-7),
			"W3.1: HARD: the taps are SYMMETRIC about the pixel centre (the weighted offset moment is 0), "
			"which is what makes the kernel reproduce a linear gradient exactly");
		Expect(bIncreasing, "W3.1: the taps march monotonically along the motion direction");
		Expect(!Kernel.bStatic && Kernel.DirectionUv.X > 0.0f,
			"W3.1: a moving pixel is not static and its direction follows the velocity's sign");
		// `8 px * shutter 0.5 = 4 px`, and the outermost tap is at `(7.5 / 8) * 4 = 3.75 px`.
		Expect(W3TsrNear(Kernel.BlurLengthPixels, 4.0, 1.0e-4),
			"W3.1: HARD: 8 px of motion at a 180-degree shutter is exactly 4 px of blur");
	}

	// G.3 -- THE LINEAR-GRADIENT THEOREM: `sum(w_i * f(c + o_i)) == f(c)` for any linear `f`, because the
	// weights sum to 1 and the first offset moment is 0. This is the property that proves the kernel is
	// centred and normalised (a shifted or under-summed kernel fails it immediately).
	{
		const auto Gradient = [](float U) noexcept { return 10.0f + (100.0f * U * 64.0f); };
		const float Center = 0.5f;
		float       Blurred = 0.0f;
		for (std::uint32_t Tap = 0; Tap < Kernel.SampleCount; ++Tap)
		{
			Blurred += Gradient(Center + Kernel.OffsetsUv[Tap].X) * Kernel.Weights[Tap];
		}
		std::printf("[W3.1] motion blur linear reproduction: %.5f vs centre %.5f\n",
			static_cast<double>(Blurred), static_cast<double>(Gradient(Center)));
		Expect(W3TsrNear(Blurred, Gradient(Center), 1.0e-3),
			"W3.1: HARD: the kernel reproduces a LINEAR gradient exactly (it is centred and normalized, so "
			"it blurs an edge without dimming a wall)");
	}

	// G.4 -- the pixel clamp and the sample-count / shutter controls.
	{
		FMotionBlurParams Clamped = Defaults;
		Clamped.MaxBlurPixels     = 6.0f;
		const FMotionBlurKernel Long = Post.ComputeMotionBlurKernelCpu(
			FVec2{ 200.0f / static_cast<float>(KW3TsrExtent), 0.0f }, KW3TsrExtent, KW3TsrExtent, Clamped);
		Expect(W3TsrNear(Long.BlurLengthPixels, 6.0, 1.0e-4),
			"W3.1: HARD: a 200 px motion is clamped to MaxBlurPixels (6 px here) -- a fast pan cannot smear "
			"the whole frame");

		FMotionBlurParams OneTap = Defaults;
		OneTap.SampleCount       = 0u;
		const FMotionBlurKernel Single = Post.ComputeMotionBlurKernelCpu(Velocity, KW3TsrExtent,
			KW3TsrExtent, OneTap);
		Expect(Single.SampleCount == 1u && Single.Weights[0] == 1.0f && Single.OffsetsUv[0].X == 0.0f,
			"W3.1: SampleCount == 0 is clamped to 1 tap, which is the identity (no division by zero)");

		FMotionBlurParams ManyTaps = Defaults;
		ManyTaps.SampleCount       = 999u;
		const FMotionBlurKernel Capped = Post.ComputeMotionBlurKernelCpu(Velocity, KW3TsrExtent, KW3TsrExtent,
			ManyTaps);
		Expect(Capped.SampleCount == Maho::KPostProcessMotionBlurMaxSamples,
			"W3.1: SampleCount is capped at KPostProcessMotionBlurMaxSamples");

		FMotionBlurParams ClosedShutter = Defaults;
		ClosedShutter.ShutterFraction   = 0.0f;
		const FMotionBlurKernel Frozen = Post.ComputeMotionBlurKernelCpu(Velocity, KW3TsrExtent,
			KW3TsrExtent, ClosedShutter);
		Expect(Frozen.BlurLengthPixels == 0.0f
				&& Frozen.OffsetsUv[0].X == 0.0f
				&& Frozen.OffsetsUv[Frozen.SampleCount - 1u].X == 0.0f,
			"W3.1: a closed shutter (ShutterFraction 0) puts every tap on the pixel itself");
	}

	// G.5 -- the kernel is a pure function.
	{
		const FMotionBlurKernel First  = Post.ComputeMotionBlurKernelCpu(Velocity, KW3TsrExtent, KW3TsrExtent,
			Defaults);
		const FMotionBlurKernel Second = Post.ComputeMotionBlurKernelCpu(Velocity, KW3TsrExtent, KW3TsrExtent,
			Defaults);
		bool bSame = First.SampleCount == Second.SampleCount
			&& First.BlurLengthPixels == Second.BlurLengthPixels && First.bStatic == Second.bStatic
			&& First.DirectionUv.X == Second.DirectionUv.X;
		for (std::uint32_t Tap = 0; Tap < First.SampleCount; ++Tap)
		{
			bSame = bSame && First.Weights[Tap] == Second.Weights[Tap]
				&& First.OffsetsUv[Tap].X == Second.OffsetsUv[Tap].X;
		}
		Expect(bSame, "W3.1: the motion-blur kernel is a PURE function (two calls are bit-identical)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// H. Diaphragm DOF (the physical circle of confusion)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW3TsrDepthOfField(const IPostProcessService& Post)
{
	const FDepthOfFieldParams Defaults;
	constexpr std::uint32_t   KHeight = 1080u;

	// H.1 -- the focus plane is EXACTLY sharp, and the sign tells the renderer which side of it a pixel is on.
	{
		const float AtFocus = Post.ComputeCircleOfConfusionPixelsCpu(Defaults.FocusDistanceMeters, Defaults,
			KHeight);
		const float Near    = Post.ComputeCircleOfConfusionPixelsCpu(2.0f, Defaults, KHeight);
		const float Far     = Post.ComputeCircleOfConfusionPixelsCpu(20.0f, Defaults, KHeight);
		std::printf("[W3.1] CoC: focus %.6f px, near 2 m %.4f px, far 20 m %.4f px\n",
			static_cast<double>(AtFocus), static_cast<double>(Near), static_cast<double>(Far));
		Expect(AtFocus == 0.0f,
			"W3.1: HARD: a pixel exactly at the focus distance has a CoC of EXACTLY 0 (the thin lens "
			"formula, not an artist curve)");
		Expect(Near > 0.0f && Far < 0.0f,
			"W3.1: HARD: the CoC is SIGNED (positive in front of the focus plane, negative behind it)");
		Expect(Near > 1.0f && std::fabs(Far) > 1.0f,
			"W3.1: at 50 mm f/1.8 focused at 5 m, both 2 m and 20 m are more than a pixel out of focus");
	}

	// H.2 -- monotone on both sides of the focus plane, and the far side approaches the closed-form limit
	// `f^2 / (N (S1 - f))` converted to pixels as the distance goes to infinity.
	//
	// "Away from the focus plane" is the direction of the sweep on each side: the NEAR walk starts just in
	// front of the focus plane and steps closer to the camera (|CoC| grows), the FAR walk starts just behind
	// it and steps away (|CoC| grows towards the asymptote).
	{
		bool  bMonotone = true;
		float Previous  = 0.0f;
		for (float Distance = Defaults.FocusDistanceMeters - 0.25f; Distance >= 1.0f; Distance -= 0.25f)
		{
			const float CoC = Post.ComputeCircleOfConfusionPixelsCpu(Distance, Defaults, KHeight);
			bMonotone = bMonotone && (CoC >= Previous - 1.0e-6f);
			Previous  = CoC;
		}
		float FarPrevious = 0.0f;
		for (float Distance = Defaults.FocusDistanceMeters + 1.0f; Distance < 200.0f; Distance += 1.0f)
		{
			const float CoC = -Post.ComputeCircleOfConfusionPixelsCpu(Distance, Defaults, KHeight);
			bMonotone = bMonotone && (CoC >= FarPrevious - 1.0e-6f);
			FarPrevious = CoC;
		}
		Expect(bMonotone,
			"W3.1: HARD: the CoC grows monotonically as a pixel moves away from the focus plane on BOTH "
			"sides (the defocus is a continuous function of depth)");

		const float Focal  = Defaults.FocalLengthMm;
		const float Limit  = ((Focal * Focal) / Defaults.FStop)
			/ (Defaults.FocusDistanceMeters * 1000.0f - Focal) / Defaults.SensorHeightMm
			* static_cast<float>(KHeight);
		const float AtInfinity = -Post.ComputeCircleOfConfusionPixelsCpu(1.0e7f, Defaults, KHeight);
		std::printf("[W3.1] CoC far limit: %.5f px measured, %.5f px closed form\n",
			static_cast<double>(AtInfinity), static_cast<double>(Limit));
		Expect(W3TsrNear(AtInfinity, Limit, Limit * 0.01f),
			"W3.1: HARD: the far-field CoC converges to the analytic `f^2 / (N (S1 - f))` limit within 1%");
	}

	// H.3 -- the aperture and the focal length are PHYSICAL controls: stopping down halves the CoC, and a
	// longer lens defocuses faster.
	{
		FDepthOfFieldParams Wide   = Defaults;
		Wide.FStop                 = 1.4f;
		FDepthOfFieldParams Stopped = Defaults;
		Stopped.FStop              = 2.8f;
		const float WideCoC    = Post.ComputeCircleOfConfusionPixelsCpu(20.0f, Wide, KHeight);
		const float StoppedCoC = Post.ComputeCircleOfConfusionPixelsCpu(20.0f, Stopped, KHeight);
		std::printf("[W3.1] CoC aperture: f/1.4 %.4f px, f/2.8 %.4f px (ratio %.4f)\n",
			static_cast<double>(WideCoC), static_cast<double>(StoppedCoC),
			static_cast<double>(WideCoC / StoppedCoC));
		Expect(W3TsrNear(WideCoC / StoppedCoC, 2.0, 1.0e-4),
			"W3.1: HARD: f/1.4 defocuses EXACTLY twice as much as f/2.8 (the CoC is inversely proportional "
			"to the f-number)");

		FDepthOfFieldParams Long = Defaults;
		Long.FocalLengthMm       = 100.0f;
		// The CoC is SIGNED (negative behind the focus plane), so the aperture comparison is on MAGNITUDES.
		const float LongCoC = std::fabs(Post.ComputeCircleOfConfusionPixelsCpu(20.0f, Long, KHeight));
		const float BaseCoC = std::fabs(Post.ComputeCircleOfConfusionPixelsCpu(20.0f, Defaults, KHeight));
		std::printf("[W3.1] CoC focal: 100 mm %.4f px vs 50 mm %.4f px (ratio %.4f)\n",
			static_cast<double>(LongCoC), static_cast<double>(BaseCoC),
			static_cast<double>(LongCoC / BaseCoC));
		Expect(LongCoC > BaseCoC * 1.5f,
			"W3.1: HARD: a 100 mm lens defocuses far more than a 50 mm one at the same distance and stop");

		const float High = std::fabs(Post.ComputeCircleOfConfusionPixelsCpu(20.0f, Defaults, KHeight * 2u));
		Expect(W3TsrNear(High / BaseCoC, 2.0, 1.0e-4),
			"W3.1: a 2160-pixel-tall render has exactly twice the CoC in PIXELS (the sensor-space radius is "
			"resolution independent)");
	}

	// H.4 -- the clamp, and the hyperfocal distance: focusing AT it keeps infinity inside one acceptable CoC.
	{
		// The physical far-field CoC at infinity for 50 mm f/1.8 focused at 5 m is ~12.6 px, so the CLAMP is
		// graded with a `MaxCoCPixels` below that -- otherwise the clamp is simply never reached and the
		// assertion would grade nothing.
		FDepthOfFieldParams Tighter = Defaults;
		Tighter.MaxCoCPixels        = 8.0f;
		const float Clamped = Post.ComputeCircleOfConfusionPixelsCpu(1.0e8f, Tighter, KHeight);
		Expect(W3TsrNear(-Clamped, 8.0, 1.0e-4),
			"W3.1: HARD: the CoC is clamped to MaxCoCPixels (a 8 px cap stops a 10 km mountain from eating "
			"the frame)");
		Expect(std::fabs(Post.ComputeCircleOfConfusionPixelsCpu(1.0e8f, Defaults, KHeight))
				< Defaults.MaxCoCPixels,
			"W3.1: with the default 24 px cap the 50 mm f/1.8 far field (~12.6 px) is NOT clamped, i.e. the "
			"cap is a safety net and not the shape of the DOF");

		const float Hyperfocal = Post.ComputeHyperfocalDistanceMetersCpu(Defaults, KHeight);
		FDepthOfFieldParams Hyper = Defaults;
		Hyper.FocusDistanceMeters = Hyperfocal;
		const float AtInfinity = -Post.ComputeCircleOfConfusionPixelsCpu(1.0e8f, Hyper, KHeight);
		std::printf("[W3.1] hyperfocal: %.3f m, CoC at infinity from there %.4f px (budget %.4f)\n",
			static_cast<double>(Hyperfocal), static_cast<double>(AtInfinity),
			static_cast<double>(Defaults.AcceptableCoCPixels));
		Expect(Hyperfocal > 1.0f && Hyperfocal < 1000.0f,
			"W3.1: the hyperfocal distance is a sane number of metres (50 mm f/1.8 on 24 mm: ~31 m)");
		Expect(AtInfinity <= Defaults.AcceptableCoCPixels + 0.05f,
			"W3.1: HARD: focusing at the hyperfocal distance keeps INFINITY inside the acceptable CoC (that "
			"is the definition of the hyperfocal distance)");
	}

	// H.5 -- a degenerate depth is clamped instead of producing a NaN, and the formula is pure.
	{
		const float Zero = Post.ComputeCircleOfConfusionPixelsCpu(0.0f, Defaults, KHeight);
		Expect(std::isfinite(Zero), "W3.1: a zero view depth answers a finite CoC (no division by zero)");
		const float First  = Post.ComputeCircleOfConfusionPixelsCpu(7.3f, Defaults, KHeight);
		const float Second = Post.ComputeCircleOfConfusionPixelsCpu(7.3f, Defaults, KHeight);
		Expect(First == Second, "W3.1: the CoC formula is a PURE function (two calls are equal)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// I..M. The real GPU closed loop
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Packs a vector of `FVec3` into an RGBA16F texel stream (alpha = 1).
inline void W3TsrPackRgba16(const std::vector<FVec3>& Image, std::vector<std::uint16_t>& OutRgba)
{
	OutRgba.clear();
	OutRgba.reserve(Image.size() * 4u);
	for (const FVec3& Colour : Image)
	{
		OutRgba.push_back(W3TsrEncodeHalf(Colour.X));
		OutRgba.push_back(W3TsrEncodeHalf(Colour.Y));
		OutRgba.push_back(W3TsrEncodeHalf(Colour.Z));
		OutRgba.push_back(W3TsrEncodeHalf(1.0f));
	}
}

/// @brief The Vulkan harness: the scene / internal / depth / velocity fixtures, the LDR sink and the
///        TSR-history readback.
struct FW3TsrGpuHarness
{
	IRHI*                   RHI  = nullptr;
	IPostProcessService*    Post = nullptr;
	Maho::FRHITextureHandle SceneColor{};   ///< 64x64 RGBA16F (the caller's HDR scene)
	Maho::FRHITextureHandle InternalColor{};     ///< 32x32 RGBA16F (the 50% low-res internal image)
	Maho::FRHITextureHandle InternalFull{}; ///< 64x64 RGBA16F (a 100% render-scale internal image)
	Maho::FRHITextureHandle Depth{};        ///< 64x64 R32_SFloat (Reverse-Z)
	Maho::FRHITextureHandle Velocity{};     ///< 64x64 R16G16_SFloat (the optional motion vectors)
	Maho::FRHITextureHandle Ldr{};          ///< 64x64 RGBA8 (the chain's output sink)
	Maho::FRHIBufferHandle  Readback{};
	ERHITextureState        LdrState = ERHITextureState::Undefined;
	bool                    bOk      = false;

	[[nodiscard]] bool Create(IRHI& InRhi, IPostProcessService& InPost);
	void               Destroy();
	[[nodiscard]] bool Submit(const std::function<void(IRHICommandList&)>& Record);
	bool               UploadScene(const std::vector<std::uint16_t>& Rgba);
	bool               UploadInternal(const std::vector<std::uint16_t>& Rgba, bool bFullResolution);
	bool               UploadDepth(const std::vector<float>& DepthPixels);
	bool               UploadVelocity(const std::vector<std::uint16_t>& Rgba);
	bool               RunFrame(const FPostProcessFrameDesc& Desc);
	bool               ReadTsr(std::vector<float>& OutRgb);
	[[nodiscard]] float Sample(const std::vector<float>& Rgb, std::uint32_t X, std::uint32_t Y) const;
};

inline bool FW3TsrGpuHarness::Create(IRHI& InRhi, IPostProcessService& InPost)
{
	RHI  = &InRhi;
	Post = &InPost;

	const auto MakeColor = [this](std::uint32_t Extent, const char* Name)
	{
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = Extent;
		Desc.Height    = Extent;
		Desc.MipLevels = 1;
		Desc.Format    = ERHIFormat::R16G16B16A16_SFloat;
		Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		Desc.DebugName = Name;
		return RHI->CreateTexture(Desc);
	};

	SceneColor    = MakeColor(KW3TsrExtent, "W3Tsr.SceneColor");
	InternalColor       = MakeColor(KW3TsrInternalExtent, "W3Tsr_Internal");
	InternalFull  = MakeColor(KW3TsrExtent, "W3Tsr.InternalFull");

	Maho::FRHITextureDesc DepthDesc{};
	DepthDesc.Width     = KW3TsrExtent;
	DepthDesc.Height    = KW3TsrExtent;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format    = ERHIFormat::R32_SFloat;
	DepthDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	DepthDesc.DebugName = "W3Tsr.SceneDepth";
	Depth               = RHI->CreateTexture(DepthDesc);

	Maho::FRHITextureDesc VelocityDesc{};
	VelocityDesc.Width     = KW3TsrExtent;
	VelocityDesc.Height    = KW3TsrExtent;
	VelocityDesc.MipLevels = 1;
	VelocityDesc.Format    = ERHIFormat::R16G16_SFloat;
	VelocityDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	VelocityDesc.DebugName = "W3Tsr.Velocity";
	Velocity               = RHI->CreateTexture(VelocityDesc);

	Maho::FRHITextureDesc LdrDesc{};
	LdrDesc.Width     = KW3TsrExtent;
	LdrDesc.Height    = KW3TsrExtent;
	LdrDesc.MipLevels = 1;
	LdrDesc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	LdrDesc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	LdrDesc.DebugName = "W3Tsr.Ldr";
	Ldr               = RHI->CreateTexture(LdrDesc);

	Maho::FRHIBufferDesc ReadbackDesc{};
	ReadbackDesc.SizeBytes = static_cast<std::uint64_t>(KW3TsrExtent) * KW3TsrExtent * 4u
		* sizeof(std::uint16_t);
	ReadbackDesc.Usage     = Maho::ERHIBufferUsage::TransferDst;
	ReadbackDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	ReadbackDesc.DebugName = "W3Tsr.TsrReadback";
	Readback               = RHI->CreateBuffer(ReadbackDesc);

	bOk = SceneColor.IsValid() && InternalColor.IsValid() && InternalFull.IsValid() && Depth.IsValid()
		&& Velocity.IsValid() && Ldr.IsValid() && Readback.IsValid();
	return bOk;
}

inline void FW3TsrGpuHarness::Destroy()
{
	if (RHI != nullptr)
	{
		const std::array<Maho::FRHITextureHandle, 6> Textures{ SceneColor, InternalColor, InternalFull, Depth,
			Velocity, Ldr };
		for (const Maho::FRHITextureHandle Texture : Textures)
		{
			if (Texture.IsValid())
			{
				RHI->DestroyTexture(Texture);
			}
		}
		if (Readback.IsValid())
		{
			RHI->DestroyBuffer(Readback);
		}
	}
	SceneColor   = {};
	InternalColor      = {};
	InternalFull = {};
	Depth        = {};
	Velocity     = {};
	Ldr          = {};
	Readback     = {};
	RHI          = nullptr;
	Post         = nullptr;
	bOk          = false;
}

inline bool FW3TsrGpuHarness::Submit(const std::function<void(IRHICommandList&)>& Record)
{
	if (RHI == nullptr)
	{
		return false;
	}
	RHI->BeginFrameSlot(0);
	IRHICommandList* const List = RHI->AcquireCommandList(0, 0);
	if (List == nullptr)
	{
		return false;
	}
	List->Begin();
	Record(*List);
	List->End();
	const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
	const bool bSubmitted = RHI->SubmitFrameAndPresent(0,
		std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
	RHI->WaitIdle();
	return bSubmitted;
}

inline bool FW3TsrGpuHarness::UploadScene(const std::vector<std::uint16_t>& Rgba)
{
	if (!bOk || Rgba.size() != static_cast<std::size_t>(KW3TsrExtent) * KW3TsrExtent * 4u)
	{
		return false;
	}
	return RHI->UploadTexture(SceneColor,
		std::as_bytes(std::span<const std::uint16_t>(Rgba.data(), Rgba.size())));
}

inline bool FW3TsrGpuHarness::UploadInternal(const std::vector<std::uint16_t>& Rgba,
	bool bFullResolution)
{
	const std::size_t Extent = bFullResolution ? KW3TsrExtent : KW3TsrInternalExtent;
	if (!bOk || Rgba.size() != Extent * Extent * 4u)
	{
		return false;
	}
	return RHI->UploadTexture(bFullResolution ? InternalFull : InternalColor,
		std::as_bytes(std::span<const std::uint16_t>(Rgba.data(), Rgba.size())));
}

inline bool FW3TsrGpuHarness::UploadDepth(const std::vector<float>& DepthPixels)
{
	if (!bOk || DepthPixels.size() != static_cast<std::size_t>(KW3TsrExtent) * KW3TsrExtent)
	{
		return false;
	}
	return RHI->UploadTexture(Depth,
		std::as_bytes(std::span<const float>(DepthPixels.data(), DepthPixels.size())));
}

inline bool FW3TsrGpuHarness::UploadVelocity(const std::vector<std::uint16_t>& Rgba)
{
	if (!bOk || Rgba.size() != static_cast<std::size_t>(KW3TsrExtent) * KW3TsrExtent * 2u)
	{
		return false;
	}
	return RHI->UploadTexture(Velocity,
		std::as_bytes(std::span<const std::uint16_t>(Rgba.data(), Rgba.size())));
}

inline bool FW3TsrGpuHarness::RunFrame(const FPostProcessFrameDesc& Desc)
{
	if (!bOk || Post == nullptr)
	{
		return false;
	}
	bool       bRecorded  = false;
	const bool bSubmitted = Submit(
		[&](IRHICommandList& Commands)
		{
			Commands.TransitionTexture(Ldr, LdrState, ERHITextureState::ColorAttachment);
			bRecorded = Post->RecordPostProcess(*RHI, Commands, Desc);
			Commands.TransitionTexture(Ldr, ERHITextureState::ColorAttachment,
				ERHITextureState::TransferSrc);
		});
	LdrState = ERHITextureState::TransferSrc;
	return bSubmitted && bRecorded;
}

inline bool FW3TsrGpuHarness::ReadTsr(std::vector<float>& OutRgb)
{
	OutRgb.clear();
	const Maho::FRHITextureHandle Tsr = Post->GetTsrColorTexture();
	if (!Tsr.IsValid())
	{
		return false;
	}
	// `ReadbackTexture` only accepts the four RGBA8 spellings, so the exact `R16G16B16A16_SFloat` bytes come
	// back through `CopyTextureToBuffer` + `ReadbackBuffer`. The two transitions bracket the copy and restore
	// the `ShaderRead` the module's own state cursor holds, so a readback never perturbs the next frame.
	const bool bSubmitted = Submit(
		[&](IRHICommandList& Commands)
		{
			Commands.TransitionTexture(Tsr, ERHITextureState::ShaderRead, ERHITextureState::TransferSrc);
			Maho::FRHITextureCopyRegion Region{};
			Region.Extent = Maho::FRHIExtent3D{ KW3TsrExtent, KW3TsrExtent, 1 };
			Commands.CopyTextureToBuffer(Tsr, Readback, Region, 0u);
			Commands.TransitionTexture(Tsr, ERHITextureState::TransferSrc, ERHITextureState::ShaderRead);
		});
	if (!bSubmitted)
	{
		return false;
	}

	const std::size_t ByteCount = static_cast<std::size_t>(KW3TsrExtent) * KW3TsrExtent * 4u
		* sizeof(std::uint16_t);
	std::vector<std::byte> Bytes(ByteCount);
	if (!RHI->ReadbackBuffer(Readback, std::span<std::byte>(Bytes.data(), Bytes.size())))
	{
		return false;
	}
	OutRgb.resize(static_cast<std::size_t>(KW3TsrExtent) * KW3TsrExtent * 3u);
	const auto* Halves = reinterpret_cast<const std::uint16_t*>(Bytes.data());
	for (std::size_t Pixel = 0; Pixel < static_cast<std::size_t>(KW3TsrExtent) * KW3TsrExtent; ++Pixel)
	{
		OutRgb[(Pixel * 3u) + 0u] = W3TsrDecodeHalf(Halves[(Pixel * 4u) + 0u]);
		OutRgb[(Pixel * 3u) + 1u] = W3TsrDecodeHalf(Halves[(Pixel * 4u) + 1u]);
		OutRgb[(Pixel * 3u) + 2u] = W3TsrDecodeHalf(Halves[(Pixel * 4u) + 2u]);
	}
	return true;
}

inline float FW3TsrGpuHarness::Sample(const std::vector<float>& Rgb, std::uint32_t X,
	std::uint32_t Y) const
{
	const std::size_t Index = ((static_cast<std::size_t>(Y) * KW3TsrExtent) + X) * 3u;
	return (Index + 2u < Rgb.size()) ? Rgb[Index] : -1.0f;
}

/// @brief Builds the per-frame descriptor the GPU tests use: TSR on, FXAA / Bloom / dither all off.
[[nodiscard]] inline FPostProcessFrameDesc W3TsrMakeFrame(const FW3TsrGpuHarness& Harness,
	const Maho::FMat4& CurrInvViewProj, const Maho::FMat4& PrevViewProj, bool bReset,
	Maho::FRHITextureHandle InternalColor, std::uint32_t InternalExtent, bool bUseVelocity)
{
	FPostProcessFrameDesc Desc;
	Desc.SceneColor       = Harness.SceneColor;
	Desc.LdrColor         = Harness.Ldr;
	Desc.LdrFormat        = ERHIFormat::R8G8B8A8_UNorm;
	Desc.Width            = KW3TsrExtent;
	Desc.Height           = KW3TsrExtent;
	Desc.DeltaTimeSeconds = 1.0f / 60.0f;
	Desc.bResetExposure   = true;
	Desc.DepthTexture     = Harness.Depth;
	Desc.VelocityTexture  = bUseVelocity ? Harness.Velocity : Maho::FRHITextureHandle{};
	Desc.CurrInvViewProj  = CurrInvViewProj;
	Desc.PrevViewProj     = PrevViewProj;
	Desc.bResetTaaHistory = bReset;
	Desc.TsrInternalColor = InternalColor;
	Desc.TsrInternalWidth  = InternalColor.IsValid() ? InternalExtent : 0u;
	Desc.TsrInternalHeight = InternalColor.IsValid() ? InternalExtent : 0u;
	return Desc;
}

// ── I. The lens composition GLSL compiles on the real bridge ───────────────────────────────────────

/// @brief A CONSUMER kernel: the three lens snippets composed exactly the way a game pass would, with its
///        own three sampled binds and its own storage image at `binding = 20`.
///
/// It is a named constant (not a string inside the test) so the same text can be handed to an offline GLSL
/// validator, and so a probe and the acceptance suite can never disagree about what was compiled.
#include "Shaders/KW3TsrLensProbeBody.glsl.h"

/// @brief The complete source the GPU test compiles (the three public snippets + the consumer body).
///
/// Assembly goes through `Maho::BuildPostProcessGlsl`, i.e. the ONE canonical consumer path, and NEVER
/// through hand concatenation. Hand assembly is what this test shipped before and it cannot work:
///   * the builder already emits `#version 450`, which must be the FIRST line of a stage, so a caller that
///     prepends its own gets `'#version' : must occur first in shader`;
///   * the builder already emits `KPostProcessMathGlsl`, so a caller that prepends it gets
///     `'PostProcessLuminance' : function already has a body`;
///   * the builder already emits `KPostProcessGlsl` (which holds the ONLY `//@MAHO_UBO_BLOCK@` in this
///     composition) and splices it with `KPostProcessGlslBlocks` -- the `PostProcessBlock as uPost`
///     declaration. A caller that ALSO concatenates `KPostProcessGlsl` into `Body` therefore leaves a
///     SECOND, un-spliced marker, and `PostProcessDetail::SpliceUboBlocks` ends on
///     `MAHO_CHECKF(Source.find(marker) == npos...)` (IPostProcess.h:193) -- a `ReportFatal`: the process
///     dies with a stack trace instead of the test reporting a failure.
///
/// `Body` is therefore only what the builder does NOT emit: the binding-free lens snippet plus this probe's
/// `main()`. Both carry zero markers, so the assembled text has exactly the one marker the one-argument
/// overload's `KPostProcessGlslBlocks` list matches.
///
/// This mirrors `Maho::PostProcessShaders::BuildLensSource()` (the plugin's own lens consumer, whose body
/// declares a second block, `LensBlock` at `binding 1`, and so passes a two-entry list) MINUS that block:
/// this probe reads `uPost` alone, so `KPostProcessGlslBlocks` is the whole list.
[[nodiscard]] inline std::string W3TsrBuildLensProbeSource()
{
	std::string Body = Maho::KPostProcessLensGlsl;
	Body += KW3TsrLensProbeBody;
	return Maho::BuildPostProcessGlsl(Body);
}

inline void TestW3TsrGpuLensGlsl(IRenderService& Render)
{
	// Acquiring it through `IShaderProgramLibrary` is what proves the shipped GLSL is valid -- a snippet
	// that never compiles is not "optional GPU support", it is dead text.
	const std::string Source = W3TsrBuildLensProbeSource();

	// The builder's postcondition, asserted on the ACTUAL text rather than assumed: every generated block
	// has been spliced, so what is compiled below is a complete source and not a half-assembled one. (A
	// leftover marker means the declaration `uPost` is missing from the text that was graded.)
	Expect(Maho::PostProcessDetail::CountUboBlockMarkers(Source) == 0u,
		"W3.1: HARD: the assembled lens source carries ZERO leftover '//@MAHO_UBO_BLOCK@' markers, i.e. the "
		"one `PostProcessBlock as uPost` declaration was really spliced into it");

	std::vector<std::uint32_t> Spirv;
	// The ONE compile surface a Runtime consumer names: `ShaderProgram.dll` is installed by the batch above
	// and resolved anonymously, so this probe never reaches a compiler type nor `Render`'s internals.
	Maho::IShaderProgramLibrary* ShaderLib = Maho::GetShaderProgramLibrary();
	Expect(ShaderLib != nullptr,
		"W3.1: IShaderProgramLibrary resolved anonymously (ShaderProgram.dll installed)");
	const bool bCompiled = ShaderLib != nullptr
		&& ShaderLib->AcquireGlslStage(Source, Maho::EShaderStageType::Compute, "W3.TsrLensProbe",
			Spirv);
	std::printf("[W3.1] lens GLSL: compiled=%d, %zu SPIR-V words\n", bCompiled ? 1 : 0, Spirv.size());
	Expect(bCompiled && !Spirv.empty(),
		"W3.1: HARD: the THREE lens kernels (bilateral local exposure / motion blur / diaphragm DOF) "
		"acquire through `IShaderProgramLibrary::AcquireGlslStage` as one consumer kernel");
	if (!bCompiled || Spirv.empty())
	{
		return;
	}

	// ── The Set 0 shape, read off the GLSL this kernel actually declares ──────────────────────────────
	//
	// `FRHIComputePipelineDesc`'s four counts are the descriptor-set layout `GetSetLayout` builds: each
	// count fills its group from that group's base binding upwards, and a count that does not cover a
	// binding the SPIR-V declares is a pipeline-layout/shader incompatibility, not a valid PSO. So the
	// numbers below are derived from the assembled source, declaration by declaration:
	//   * `binding 0`            -- `PostProcessBlock as uPost` (std140), spliced by the builder at
	//                               `KPostProcessGlsl`'s marker. It is the ONLY uniform this probe reads,
	//                               and `KPostProcessUniformBindingCount` is that block's `binding + 1`.
	//   * `bindings 4, 5, 6`     -- `uLensScene` / `uLensDepth` / `uLensVelocity`, declared
	//                               `layout(binding = 4|5|6) uniform sampler2D` in `KW3TsrLensProbeBody`;
	//                               those are Set 0 sampled slots `0, 1, 2` (`KMaxUniformBindings + i`),
	//                               so three of them are in use.
	//   * `binding 20`           -- `uLensDestination`, `layout(binding = 20, rgba16f) uniform image2D`,
	//                               i.e. Set 0 storage-image slot `0` (`KStorageImageBindingBase + 0`).
	//   * NO storage-buffer binding and NO push constants exist in that text, so both stay 0.
	// The two `static_assert`s pin the slot arithmetic the two `binding = ...` literals above rely on, so a
	// renumbering of the Set 0 convention breaks THIS build instead of producing a mismatched PSO.
	static_assert(Maho::KMaxUniformBindings == 4u,
		"the probe's `binding = 4/5/6` sampled declarations mean Set 0 slots 0/1/2 only while the uniform "
		"group is four slots wide (`KMaxUniformBindings + i`)");
	static_assert(Maho::KStorageImageBindingBase == 20u,
		"the probe's `binding = 20` storage image means Set 0 slot 0 only while that group starts at 20");

	Maho::FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv               = Spirv;
	Desc.PushConstantBytes          = 0u;                              // nothing pushes into that kernel
	Desc.UniformBindingCount        = Maho::KPostProcessUniformBindingCount; // `uPost`, binding 0 only
	Desc.SampledTextureBindingCount = 3u;                              // bindings 4 / 5 / 6
	Desc.StorageBufferBindingCount  = 0u;                              // no SSBO in the probe
	Desc.StorageImageBindingCount   = 1u;                              // `uLensDestination`, binding 20
	// The kernel reads no Set 1 Bindless table, so its pipeline layout must NOT declare one: a layout that
	// carried a set the shader never binds is a validation error at dispatch time.
	Desc.bUseBindlessSet1           = false;
	Desc.DebugName                  = "Wave3Tsr.LensProbe";

	const std::size_t CachedBefore = Render.GetCachedComputePipelineCount();
	const Maho::FRHIComputePipelineHandle Pipeline = Render.GetOrCreateComputePipeline(Desc);
	const std::size_t CachedAfter = Render.GetCachedComputePipelineCount();
	Expect(Pipeline.IsValid(),
		"W3.1: HARD: the device accepts that kernel's Set 0 layout (1 uniform / 3 sampled / 1 storage "
		"image), i.e. the lens path is realisable, not merely syntactically valid");
	// A valid handle is only a PSO if the renderer's own compute cache admitted it: `GetOrCreateComputePipeline`
	// keys on the SPIR-V plus those four counts, so an unchanged count would mean it handed back a state it
	// had already cached -- i.e. nothing about THIS kernel was accepted by the device.
	Expect(CachedAfter > CachedBefore,
		"W3.1: HARD: the renderer's compute-PSO cache gained exactly this kernel's state, so the device "
		"really built a VkComputePipeline for it (a cache hit would have verified nothing)");
}

// ── J. The low-resolution -> target reconstruction, graded against the CPU reference ────────────────

inline void TestW3TsrGpuUpsample(FW3TsrGpuHarness& Harness)
{
	const float DepthValue = W3TsrProjectedDepth(W3TsrTestProjection(), -8.0f);

	FPostProcessParams Params = Harness.Post->GetParams();
	Params.Tsr.RenderScale      = 0.5f;
	Params.Tsr.UpsampleSharpness = 0.75f;
	Harness.Post->SetParams(Params);

	std::vector<FVec3> LowImage;
	W3TsrMakeLowResolutionPattern(LowImage, KW3TsrInternalExtent);
	std::vector<std::uint16_t> LowRgba;
	W3TsrPackRgba16(LowImage, LowRgba);

	std::vector<std::uint16_t> Scene;
	W3TsrFillUniform(Scene, KW3TsrExtent, FVec3{ 0.5f, 0.5f, 0.5f });
	std::vector<float> Depth;
	W3TsrFillDepth(Depth, KW3TsrExtent, DepthValue);

	const FPostProcessStats Before = Harness.Post->GetStats();
	bool bOk = Harness.UploadScene(Scene) && Harness.UploadDepth(Depth)
		&& Harness.UploadInternal(LowRgba, false);

	const Maho::FMat4 ViewProj = W3TsrViewProj(0.0f);
	const Maho::FMat4 Inv      = Maho::PostProcessInvertMatrix(ViewProj);
	bOk = Harness.RunFrame(W3TsrMakeFrame(Harness, Inv, ViewProj, true, Harness.InternalColor,
			  KW3TsrInternalExtent, false))
		&& bOk;

	std::vector<float> Resolved;
	bOk = Harness.ReadTsr(Resolved) && bOk;
	const FPostProcessStats After = Harness.Post->GetStats();

	Expect(bOk, "W3.1: HARD: the 32x32 -> 64x64 TSR reconstruction frame ran on the real device");
	Expect(After.TsrPasses == Before.TsrPasses + 1u
			&& After.TsrHistoryResets == Before.TsrHistoryResets + 1u
			&& After.TsrReconstructionPasses == Before.TsrReconstructionPasses + 1u,
		"W3.1: HARD: the stats count the resolve, the reset AND the low-resolution reconstruction "
		"(TsrPasses / TsrHistoryResets / TsrReconstructionPasses all advanced by one)");
	Expect(Harness.Post->GetTsrInternalWidth() == KW3TsrInternalExtent
			&& Harness.Post->GetTsrInternalHeight() == KW3TsrInternalExtent,
		"W3.1: HARD: GetTsrInternalWidth/Height report the 32x32 extent a 0.5 render scale implies (the host "
		"can allocate its internal targets from the service alone)");

	if (!bOk || Resolved.size() != static_cast<std::size_t>(KW3TsrExtent) * KW3TsrExtent * 3u)
	{
		return;
	}

	// THE ORACLE: the same reconstruction, evaluated by the CPU reference at every target UV. A reset frame
	// publishes the reconstruction verbatim, so this is a DIRECT comparison of the two halves.
	const std::span<const FVec3> LowSpan(LowImage.data(), LowImage.size());
	const float                  ExtentF = static_cast<float>(KW3TsrExtent);
	float                        Worst   = 0.0f;
	float                        WorstX  = 0.0f;
	float                        WorstY  = 0.0f;
	bool                         bFinite = true;
	for (std::uint32_t Y = 0; Y < KW3TsrExtent; ++Y)
	{
		for (std::uint32_t X = 0; X < KW3TsrExtent; ++X)
		{
			const FVec2 Uv{ (static_cast<float>(X) + 0.5f) / ExtentF,
				(static_cast<float>(Y) + 0.5f) / ExtentF };
			const FVec3 Expected = Harness.Post->ReconstructTsrUpsampleCpu(LowSpan, KW3TsrInternalExtent,
				KW3TsrInternalExtent, Uv, 0.75f);
			const float Measured = Harness.Sample(Resolved, X, Y);
			const float Error    = std::fabs(Measured - Expected.X);
			if (Error > Worst)
			{
				Worst  = Error;
				WorstX = static_cast<float>(X);
				WorstY = static_cast<float>(Y);
			}
			bFinite = bFinite && std::isfinite(Measured);
		}
	}
	std::printf("[W3.1] GPU reconstruction: worst |gpu - cpu| = %.5f at (%.0f, %.0f) over 4096 pixels\n",
		static_cast<double>(Worst), static_cast<double>(WorstX), static_cast<double>(WorstY));
	Expect(bFinite, "W3.1: HARD: every reconstructed texel is finite (no NaN / Inf out of the kernel)");
	Expect(Worst < 4.0e-3f,
		"W3.1: HARD: the GPU reconstruction matches the CPU reference to 4e-3 on EVERY texel -- the two "
		"halves run the same 3x3 bilinear Catmull-Rom, so a divergence here would mean one of them drifted "
		"(the budget covers the fixture's binary16 storage and the sampler's bilinear weights)");

	// The reconstruction is genuinely INTERPOLATING and not a nearest-neighbour blit: a target pixel that
	// sits between two different internal texels lands strictly between their values.
	{
		const float Center = Harness.Sample(Resolved, 32u, 32u);
		const float Left   = Harness.Sample(Resolved, 30u, 32u);
		const float Right  = Harness.Sample(Resolved, 34u, 32u);
		bool        bBetween = false;
		for (std::uint32_t X = 2u; X + 2u < KW3TsrExtent; ++X)
		{
			const float A = Harness.Sample(Resolved, X - 1u, 32u);
			const float B = Harness.Sample(Resolved, X, 32u);
			const float C = Harness.Sample(Resolved, X + 1u, 32u);
			bBetween = bBetween || ((B > A && B < C) || (B < A && B > C));
		}
		std::printf("[W3.1] GPU reconstruction: (30,%u)=%.4f, (32,%u)=%.4f, (34,%u)=%.4f\n", 32u,
			static_cast<double>(Left), 32u, static_cast<double>(Center), 32u,
			static_cast<double>(Right));
		Expect(bBetween,
			"W3.1: HARD: along a scanline the reconstructed values are a STRICT interpolation (a nearest-"
			"neighbour blit would be piecewise constant and never land between two neighbours)");
	}
}

// ── K. Static convergence ───────────────────────────────────────────────────────────────────────────

inline void TestW3TsrGpuConvergence(FW3TsrGpuHarness& Harness)
{
	// A 100% render scale with no internal image: the resolve must be the identity + the temporal average,
	// so a uniform scene converges on itself and STOPS MOVING (the "no swimming" property).
	FPostProcessParams Params = Harness.Post->GetParams();
	Params.Tsr.RenderScale = 1.0f;
	Harness.Post->SetParams(Params);

	const float DepthValue = W3TsrProjectedDepth(W3TsrTestProjection(), -8.0f);
	std::vector<std::uint16_t> Scene;
	W3TsrFillUniform(Scene, KW3TsrExtent, FVec3{ 0.5f, 0.5f, 0.5f });
	std::vector<float> Depth;
	W3TsrFillDepth(Depth, KW3TsrExtent, DepthValue);
	bool bOk = Harness.UploadScene(Scene) && Harness.UploadDepth(Depth);

	const Maho::FMat4 ViewProj = W3TsrViewProj(0.0f);
	const Maho::FMat4 Inv      = Maho::PostProcessInvertMatrix(ViewProj);
	const FPostProcessStats Before = Harness.Post->GetStats();

	std::vector<float> Previous;
	float              WorstDrift   = 0.0f;
	bool               bConverged   = true;
	bool               bAllFramesOk = true;
	bool               bAllFinite   = true;
	for (std::uint32_t Frame = 0; Frame < 8u; ++Frame)
	{
		bOk = Harness.RunFrame(W3TsrMakeFrame(Harness, Inv, ViewProj, Frame == 0u,
				  Maho::FRHITextureHandle{}, 0u, false))
			&& bOk;
		bAllFramesOk = bOk;

		std::vector<float> Resolved;
		if (!Harness.ReadTsr(Resolved))
		{
			bAllFramesOk = false;
			continue;
		}
		for (const float Value : Resolved)
		{
			bAllFinite = bAllFinite && std::isfinite(Value);
			WorstDrift = (std::max)(WorstDrift, std::fabs(Value - 0.5f));
		}
		if (Frame >= 4u && !Previous.empty())
		{
			for (std::size_t Index = 0; Index < Resolved.size(); ++Index)
			{
				bConverged = bConverged && (Resolved[Index] == Previous[Index]);
			}
		}
		Previous = Resolved;
	}

	const FPostProcessStats After = Harness.Post->GetStats();
	std::printf("[W3.1] TSR convergence: worst |value - 0.5| = %.6f, tsr passes +%llu, resets +%llu\n",
		static_cast<double>(WorstDrift),
		static_cast<unsigned long long>(After.TsrPasses - Before.TsrPasses),
		static_cast<unsigned long long>(After.TsrHistoryResets - Before.TsrHistoryResets));

	Expect(bAllFramesOk, "W3.1: HARD: all 8 TSR frames were recorded and submitted on the real device");
	Expect(bAllFinite, "W3.1: HARD: every resolved texel is finite on every frame");
	Expect(After.TsrPasses == Before.TsrPasses + 8u,
		"W3.1: HARD: the TSR resolve ran exactly once per frame (the stat advanced by 8)");
	Expect(After.TsrHistoryResets == Before.TsrHistoryResets + 1u,
		"W3.1: HARD: exactly ONE frame reset the history (the first), so the other 7 accumulated");
	Expect(WorstDrift < 1.0e-3f,
		"W3.1: HARD: a uniform 0.5 scene resolves to 0.5 on every frame (the reconstruction + resolve is "
		"energy preserving)");
	Expect(bConverged,
		"W3.1: HARD: frames 5..8 are BIT-identical to their predecessor -- the history has converged and the "
		"resolve no longer moves the image");
}

// ── L. The shading rejection on the real device ────────────────────────────────────────────────────

/// @brief The flicker fixture's pixel of interest (`(32 + 32)` is even, so phase A is 0.25 and B is 0.75).
inline constexpr std::uint32_t KW3TsrFlickerX = 32u;
inline constexpr std::uint32_t KW3TsrFlickerY = 32u;

/// @brief Converges the TSR history on the phase-A checkerboard, then resolves ONE phase-B frame.
///
/// Returns the resolved value at the pixel of interest. `ThinLow` / `ThinHigh` parameterise the
/// thin-geometry window, so the SAME fixture can be graded with the protection off (a raised window), with
/// the rejection disabled, and with the shipped defaults.
[[nodiscard]] inline bool W3TsrRunFlicker(FW3TsrGpuHarness& Harness, bool bRejectionEnabled,
	float ThinLow, float ThinHigh, float& OutValue)
{
	OutValue = -1.0f;

	FPostProcessParams Params = Harness.Post->GetParams();
	Params.Tsr.RenderScale              = 1.0f;
	Params.Tsr.bEnableShadingRejection  = bRejectionEnabled;
	Params.Tsr.ThinGeometryContrastLow  = ThinLow;
	Params.Tsr.ThinGeometryContrastHigh = ThinHigh;
	Params.Tsr.AntiFlickerStrength      = 1.0f;
	Harness.Post->SetParams(Params);

	const float DepthValue = W3TsrProjectedDepth(W3TsrTestProjection(), -8.0f);
	std::vector<std::uint16_t> PhaseA;
	W3TsrFillChecker(PhaseA, KW3TsrExtent, false);
	std::vector<std::uint16_t> PhaseB;
	W3TsrFillChecker(PhaseB, KW3TsrExtent, true);
	std::vector<float> Depth;
	W3TsrFillDepth(Depth, KW3TsrExtent, DepthValue);

	bool bOk = Harness.UploadDepth(Depth) && Harness.UploadScene(PhaseA)
		&& Harness.UploadInternal(PhaseA, true);

	const Maho::FMat4 ViewProj = W3TsrViewProj(0.0f);
	const Maho::FMat4 Inv      = Maho::PostProcessInvertMatrix(ViewProj);
	for (std::uint32_t Frame = 0; Frame < 6u; ++Frame)
	{
		bOk = Harness.RunFrame(W3TsrMakeFrame(Harness, Inv, ViewProj, Frame == 0u, Harness.InternalFull,
				  KW3TsrExtent, false))
			&& bOk;
	}

	// THE FLICKER: the same geometry, the same camera, the opposite shading phase. A depth-only temporal
	// filter cannot see this (the depth is identical), so the shading rejection is the ONLY thing that can
	// drop the history here.
	bOk = Harness.UploadScene(PhaseB) && Harness.UploadInternal(PhaseB, true) && bOk;
	bOk = Harness.RunFrame(W3TsrMakeFrame(Harness, Inv, ViewProj, false, Harness.InternalFull,
			  KW3TsrExtent, false))
		&& bOk;

	std::vector<float> Resolved;
	bOk      = Harness.ReadTsr(Resolved) && bOk;
	OutValue = Harness.Sample(Resolved, KW3TsrFlickerX, KW3TsrFlickerY);
	return bOk;
}

inline void TestW3TsrGpuShadingRejection(FW3TsrGpuHarness& Harness)
{
	float Control  = -1.0f; // rejection DISABLED: the history wins, the old phase dominates
	float Rejected = -1.0f; // rejection ENABLED with the protection window raised: the current frame wins
	float Protected = -1.0f; // rejection ENABLED with the shipped window: the thin fixture is protected

	const bool bControl  = W3TsrRunFlicker(Harness, false, 0.25f, 0.60f, Control);
	const bool bRejected = W3TsrRunFlicker(Harness, true, 0.70f, 0.90f, Rejected);
	const bool bProtected = W3TsrRunFlicker(Harness, true, 0.25f, 0.60f, Protected);

	std::printf("[W3.1] shading rejection: control(off)=%.4f, rejected=%.4f, protected=%.4f "
				"(current 0.75, history 0.25)\n",
		static_cast<double>(Control), static_cast<double>(Rejected),
		static_cast<double>(Protected));

	Expect(bControl && bRejected && bProtected,
		"W3.1: HARD: all three flicker runs completed on the real device (7 frames each)");
	Expect(std::fabs(Control - 0.25f) < 0.15f,
		"W3.1: HARD: with the rejection OFF the converged history dominates, so the flipped phase still "
		"resolves near the OLD value -- this is the ghost the depth test cannot see");
	Expect(std::fabs(Rejected - 0.75f) < 0.30f,
		"W3.1: HARD: with the rejection ON (and the protection out of the way) the SAME frame resolves near "
		"the CURRENT value -- the flicker is rejected");
	Expect((std::fabs(Control - 0.25f) - std::fabs(Rejected - 0.25f)) < -0.20f,
		"W3.1: HARD: the rejection moves that pixel more than 0.20 closer to the current frame (a real "
		"history-weight collapse, not a rounding difference)");
	Expect(std::fabs(Protected - Control) < 0.05f,
		"W3.1: HARD: with the SHIPPED window the 0.667-contrast fixture is fully protected, so it resolves "
		"exactly like the rejection-disabled run -- the thin geometry keeps its history and its "
		"anti-aliasing");
}

// ── M. The reprojection field's majority vote on the real device ───────────────────────────────────

/// @brief Converges on phase A, then resolves ONE phase-B frame with a velocity buffer whose 3x3
///        neighbourhood is still EXCEPT the pixel of interest (which claims 24 px of motion).
[[nodiscard]] inline bool W3TsrRunVelocityOutlier(FW3TsrGpuHarness& Harness, bool bSmoothField,
	float& OutValue)
{
	OutValue = -1.0f;

	FPostProcessParams Params = Harness.Post->GetParams();
	Params.Tsr.RenderScale               = 1.0f;
	Params.Tsr.bEnableShadingRejection   = false; // isolate the field smoothing
	Params.Tsr.bSmoothReprojectionField  = bSmoothField;
	Params.Tsr.ReprojectionSmoothingStrength = 0.5f;
	Params.Tsr.ReprojectionOutlierPixels     = 4.0f;
	Harness.Post->SetParams(Params);

	const float DepthValue = W3TsrProjectedDepth(W3TsrTestProjection(), -8.0f);
	std::vector<std::uint16_t> PhaseA;
	W3TsrFillChecker(PhaseA, KW3TsrExtent, false);
	std::vector<std::uint16_t> PhaseB;
	W3TsrFillChecker(PhaseB, KW3TsrExtent, true);
	std::vector<float> Depth;
	W3TsrFillDepth(Depth, KW3TsrExtent, DepthValue);

	bool bOk = Harness.UploadDepth(Depth) && Harness.UploadScene(PhaseA)
		&& Harness.UploadInternal(PhaseA, true);

	const Maho::FMat4 ViewProj = W3TsrViewProj(0.0f);
	const Maho::FMat4 Inv      = Maho::PostProcessInvertMatrix(ViewProj);
	for (std::uint32_t Frame = 0; Frame < 6u; ++Frame)
	{
		bOk = Harness.RunFrame(W3TsrMakeFrame(Harness, Inv, ViewProj, Frame == 0u, Harness.InternalFull,
				  KW3TsrExtent, false))
			&& bOk;
	}

	// The velocity buffer: a still field EVERYWHERE except the pixel of interest, which claims 24 px of
	// horizontal motion (0.375 UV). Eight of the nine texels of its own 3x3 window still say "no motion".
	std::vector<std::uint16_t> Velocity;
	Velocity.assign(static_cast<std::size_t>(KW3TsrExtent) * KW3TsrExtent * 2u, W3TsrEncodeHalf(0.0f));
	const std::size_t CenterIndex = ((static_cast<std::size_t>(KW3TsrFlickerY) * KW3TsrExtent)
									 + KW3TsrFlickerX)
		* 2u;
	Velocity[CenterIndex] = W3TsrEncodeHalf(24.0f / static_cast<float>(KW3TsrExtent));
	bOk = Harness.UploadVelocity(Velocity) && bOk;

	bOk = Harness.UploadScene(PhaseB) && Harness.UploadInternal(PhaseB, true) && bOk;
	bOk = Harness.RunFrame(W3TsrMakeFrame(Harness, Inv, ViewProj, false, Harness.InternalFull,
			  KW3TsrExtent, true))
		&& bOk;

	std::vector<float> Resolved;
	bOk      = Harness.ReadTsr(Resolved) && bOk;
	OutValue = Harness.Sample(Resolved, KW3TsrFlickerX, KW3TsrFlickerY);
	return bOk;
}

inline void TestW3TsrGpuReprojectionField(FW3TsrGpuHarness& Harness)
{
	float Raw     = -1.0f; // the field smoothing OFF: the lone spike is consumed, the history drops
	float Smoothed = -1.0f; // the field smoothing ON: the majority vote discards the spike

	const bool bRaw      = W3TsrRunVelocityOutlier(Harness, false, Raw);
	const bool bSmoothed = W3TsrRunVelocityOutlier(Harness, true, Smoothed);

	std::printf("[W3.1] reprojection field: smoothing off=%.4f, on=%.4f (current 0.75, history 0.25)\n",
		static_cast<double>(Raw), static_cast<double>(Smoothed));

	Expect(bRaw && bSmoothed, "W3.1: HARD: both velocity-outlier runs completed on the real device");
	Expect(std::fabs(Raw - 0.75f) < 0.30f,
		"W3.1: HARD: with the smoothing OFF the lone 24 px spike collapses the history weight, so the "
		"current frame dominates (the streak the plan asks us to fix)");
	Expect(std::fabs(Smoothed - 0.25f) < 0.15f,
		"W3.1: HARD: with the smoothing ON the majority vote discards that spike, the reprojection stays "
		"static and the history is KEPT (the pixel resolves near its old value)");
	Expect(std::fabs(Raw - Smoothed) > 0.20f,
		"W3.1: HARD: the two runs differ by more than 0.20 at the spike, i.e. the field smoothing really "
		"changed the resolve -- and only at that one texel");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The suite entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The GPU half: installs `Platform` / `RHI` / `Render` / `PostProcess`, creates a REAL headless
///        Vulkan device and runs the TSR closed loop on it.
inline void RunWave3TsrVolumeGpuSuite()
{
	std::printf("[W3.1] GPU half: booting a headless Vulkan device\n");
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// The batch names every RUNTIME dependency the device stack declares (`Config -> Paths`,
	// `Log -> Paths + Config`, `RHI -> Platform + Config + Log`, `Render -> RHI + Platform + Log`), because
	// `InstallBatch` refuses a batch whose dependency is neither installed nor part of it.
	const std::array<std::string_view, 9> Batch{ "Paths", "Config", "Log", "Platform", "RHI", "Render",
		"ShaderProgram", "ShaderProgramCompiler",
		"PostProcess" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("RHI") && Modules.IsInstalled("Render")
			&& Modules.IsInstalled("PostProcess"),
		"W3.1: Paths + Config + Log + Platform + RHI + Render + PostProcess installed as one batch");
	if (!Modules.IsInstalled("RHI") || !Modules.IsInstalled("Render")
		|| !Modules.IsInstalled("PostProcess"))
	{
		Modules.UninstallAll();
		return;
	}

	Maho::IPlatform* const     Platform = Maho::GetPlatform();
	IRHI* const                RHI      = Maho::GetRHI();
	IRenderService* const      Render   = Maho::GetRenderService();
	IPostProcessService* const Post     = Maho::GetPostProcess();
	Expect(Platform != nullptr && RHI != nullptr && Render != nullptr && Post != nullptr,
		"W3.1: Platform / RHI / RenderService / PostProcess resolved across the DLL boundaries");
	if (Platform == nullptr || RHI == nullptr || Render == nullptr || Post == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// A HEADLESS window: no OS window, no swapchain, no present -- exactly the `--headless` matrix.
	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W3.1 TSR GPU probe";
	WindowDesc.Width     = 128;
	WindowDesc.Height    = 128;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc), "W3.1: the headless platform window was created");

	Maho::FWorkerPool Pool(2);
	const std::size_t FramesInFlight = 2;
	Expect(RHI->InitializeForPlatform(FramesInFlight, Pool.GetParallelSlotCount()),
		"W3.1: IRHI::InitializeForPlatform created a real headless Vulkan device");
	Expect(RHI->IsInitialized() && RHI->IsHeadless(),
		"W3.1: the device reports initialized and HEADLESS");
	Expect(Render->Initialize(Pool, FramesInFlight),
		"W3.1: IRenderService initialized (the compute PSO cache is live)");

	const std::uint64_t ValidationBefore = RHI->GetValidationErrorCount();
	const std::uint64_t WarningsBefore   = RHI->GetValidationWarningCount();

	// The chain: TSR on, every other stage neutralised. The suite grades the TSR history buffer directly (an
	// exact `R16G16B16A16_SFloat` readback), so the tone curve / Bloom / dither / FXAA are all switched OFF
	// and `DitherStrength == 0` keeps a +/-1 LSB noise out of the numbers.
	FPostProcessConfig Config;
	Config.InitialWidth                = KW3TsrExtent;
	Config.InitialHeight               = KW3TsrExtent;
	Config.Params.bEnableBloom         = false;
	Config.Params.bAutoExposure        = false;
	Config.Params.ManualEV100          = 0.0f;
	Config.Params.ExposureCompensation = 1.0f;
	Config.Params.ToneMapper           = Maho::EToneMapperType::ReinhardExtended;
	Config.Params.WhitePoint           = 4.0f;
	Config.Params.Contrast             = 1.0f;
	Config.Params.Saturation           = 1.0f;
	Config.Params.WhiteBalanceKelvin   = 6500.0f;
	Config.Params.WhiteBalanceTint     = 0.0f;
	Config.Params.VignetteIntensity    = 0.0f;
	Config.Params.DitherStrength       = 0.0f;
	Config.Params.bEnableFxaa          = false;
	Config.Params.AntiAliasingType     = EAntiAliasingType::Tsr;
	Config.Params.Tsr                  = FTsrAdvancedParams{};
	Config.Params.Taa                  = Maho::FTaaParams{};

	Expect(Post->Initialize(Config),
		"W3.1: HARD: PostProcess::Initialize created the Bloom pyramid, the histogram, the TAA pair AND the "
		"two R16G16B16A16_SFloat TSR history targets (which also means the TSR kernel COMPILED)");
	Expect(Post->IsInitialized(), "W3.1: the post-process service reports initialized");
	Expect(!Post->GetTsrColorTexture().IsValid(),
		"W3.1: HARD: the TSR history pair is NOT allocated before the first Tsr frame (a project that never "
		"enables the mode pays nothing for it -- two full-resolution RGBA16 targets are 133 MB at 4K)");

	TestW3TsrGpuLensGlsl(*Render);

	FW3TsrGpuHarness Harness;
	Expect(Harness.Create(*RHI, *Post),
		"W3.1: the GPU fixture textures / buffers were created (scene, internal x2, depth, velocity, LDR, "
		"readback)");

	if (Harness.bOk)
	{
		TestW3TsrGpuUpsample(Harness);
		TestW3TsrGpuConvergence(Harness);
		TestW3TsrGpuShadingRejection(Harness);
		TestW3TsrGpuReprojectionField(Harness);
	}

	Harness.Destroy();
	Post->Shutdown();
	Render->Shutdown();
	RHI->WaitIdle();

	// ── N. Zero validation errors / warnings for the whole device lifetime ─────────────────────────
	const std::uint64_t Errors   = RHI->GetValidationErrorCount() - ValidationBefore;
	const std::uint64_t Warnings = RHI->GetValidationWarningCount() - WarningsBefore;
	std::printf("[W3.1] Vulkan validation: %llu errors, %llu warnings over the whole TSR closed loop\n",
		static_cast<unsigned long long>(Errors), static_cast<unsigned long long>(Warnings));
	Expect(Errors == 0u,
		"W3.1: HARD: 0 Vulkan Validation ERRORS across the whole multi-frame TSR closed loop");
	Expect(Warnings == 0u,
		"W3.1: HARD: 0 Vulkan Validation WARNINGS across the whole multi-frame TSR closed loop");

	RHI->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetPostProcess() == nullptr,
		"W3.1: every service was withdrawn on uninstall (no dangling pointer across the next suite)");
}

/// @brief The suite entry point the host calls once.
inline void RunWave3TsrVolumeTests()
{
	std::printf("[W3.1] TSR / volume / lens suite starting (previous checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);

	// ── Part 1: the CPU reference half, with NO device at all ───────────────────────────────────────
	TestW3TsrContract();

	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);
		const std::array<std::string_view, 1> Batch{ "PostProcess" };
		Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("PostProcess"),
			"W3.1: PostProcess.dll installed STANDALONE (the whole W3.1 reference needs no device)");
		IPostProcessService* const Post = Maho::GetPostProcess();
		Expect(Post != nullptr,
			"W3.1: GetPostProcess() resolved the appended W3.1 virtuals across the DLL boundary");
		if (Post != nullptr)
		{
			Expect(!Post->IsInitialized(),
				"W3.1: with no device the service reports uninitialized (a cook process can still grade "
				"the whole TSR / volume / lens math)");
			TestW3TsrShadingRejection(*Post);
			TestW3TsrReprojectionField(*Post);
			TestW3TsrReconstruction(*Post);
			TestW3TsrVolumes(*Post);
			TestW3TsrLocalExposure(*Post);
			TestW3TsrMotionBlur(*Post);
			TestW3TsrDepthOfField(*Post);
			Expect(!Post->GetTsrColorTexture().IsValid(),
				"W3.1: no TSR history texture exists before the GPU half ran");
		}
		Modules.UninstallAll();
		Expect(Maho::GetPostProcess() == nullptr,
			"W3.1: UninstallAll unloaded PostProcess.dll and withdrew the service");
	}

	std::printf("[W3.1] CPU reference half done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 2: the real headless Vulkan device ─────────────────────────────────────────────────────
	RunWave3TsrVolumeGpuSuite();

	std::printf("[W3.1] TSR / volume / lens suite finished (checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave3Tsr
