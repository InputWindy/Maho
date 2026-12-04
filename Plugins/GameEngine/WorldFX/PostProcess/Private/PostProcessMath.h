/// @file
/// @brief The CPU half of the post-processing mechanism: the deterministic reference implementation of
///        every formula the GPU half runs (the three tone curves, the Bloom soft knee, the log-luminance
///        histogram binning / percentile reduction, the white balance and the sRGB encode).
///
/// Why a CPU mirror at all:
///   - A shader can only be graded against something. These functions are that something: `MahoSandbox`
///     installs `PostProcess.dll` with NO device and asserts the curve properties (AgX and ACES strictly
///     monotone over `[0, 100]` HDR and inside `[0, 1)`, AgX desaturating a `{50, 0, 0}` instead of
///     clipping it, the soft knee continuous at both boundaries, the histogram percentile reduction
///     ignoring a handful of 10,000-nit outliers), while `MahoRHIDemo` asserts the GPU chain reproduces
///     the same TRENDS on real pixels.
///   - A cook / server process has no `IRHI`. The whole colour pipeline can be authored, validated and
///     exported headlessly.
///
/// Nothing here allocates and nothing throws: every function is `noexcept` value plumbing.
#pragma once

#include <PostProcess/IPostProcess.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

namespace Maho::PostProcessDetail
{

/// @brief Rec.709 relative luminance (the exact weights the GLSL `PostProcessLuminance` uses).
[[nodiscard]] constexpr float Luminance(const FVec3& Color) noexcept
{
	return 0.2126f * Color.X + 0.7152f * Color.Y + 0.0722f * Color.Z;
}

// ── The AgX inset / outset matrices (row-major, applied as `M * v`) ──────────────────────────────
//
// These are the canonical Troy Sobotka matrices. Their rows all sum to 1, so a neutral grey passes
// through untouched; everything else is what produces AgX's signature smooth highlight desaturation.
inline constexpr float KAgxInset[3][3] = {
	{ 0.856627153315983f, 0.0951212405381588f, 0.0482516061458583f },
	{ 0.137318972929847f, 0.761241990602591f, 0.101439036467562f },
	{ 0.11189821299995f, 0.0767994186031903f, 0.811302368396859f } };
inline constexpr float KAgxOutset[3][3] = {
	{ 1.1271005818144368f, -0.11060664309660323f, -0.016493938717834573f },
	{ -0.1413297634984383f, 1.157823702216272f, -0.016493938717834257f },
	{ -0.14132976349843826f, -0.11060664309660294f, 1.2519364065950405f } };

// ── The ACES input / output matrices (row-major, applied as `M * v`) ─────────────────────────────
inline constexpr float KAcesInput[3][3] = {
	{ 0.59719f, 0.35458f, 0.04823f },
	{ 0.07600f, 0.90834f, 0.01566f },
	{ 0.02840f, 0.13383f, 0.83777f } };
inline constexpr float KAcesOutput[3][3] = {
	{ 1.60475f, -0.53108f, -0.07367f },
	{ -0.10208f, 1.10813f, -0.00605f },
	{ -0.00327f, -0.07276f, 1.07602f } };

/// @brief `log2` window of the AgX encoding (`20` stops, `0.18` nits lands on `0.4763`).
inline constexpr float KAgxMinLog2 = -12.0f;
inline constexpr float KAgxMaxLog2 = 8.0f;

/// @brief `M * v` for a row-major 3x3.
[[nodiscard]] inline FVec3 Multiply3x3(const float (&Matrix)[3][3], const FVec3& V) noexcept
{
	return FVec3{
		Matrix[0][0] * V.X + Matrix[0][1] * V.Y + Matrix[0][2] * V.Z,
		Matrix[1][0] * V.X + Matrix[1][1] * V.Y + Matrix[1][2] * V.Z,
		Matrix[2][0] * V.X + Matrix[2][1] * V.Y + Matrix[2][2] * V.Z };
}

/// @brief The degree-6 AgX base-contrast polynomial (`c0 == 0`), the exact coefficients of the shader.
///
/// The coefficients are the power-basis expansion of six non-decreasing Bernstein control points,
/// which makes the polynomial monotone on `[0, 1]` by construction. `MahoSandbox` re-proves that by
/// sampling: every consecutive pair of the 4097 samples over the HDR range must increase.
[[nodiscard]] inline float AgxContrast(float X) noexcept
{
	const float X2 = X * X;
	const float X3 = X2 * X;
	const float X4 = X3 * X;
	const float X5 = X4 * X;
	const float X6 = X5 * X;
	return 0.02484375f * X + 0.632244873f * X2 - 1.768798828f * X3 + 3.488784586f * X4
		+ 0.4590235031f * X5 - 1.836097884f * X6;
}

/// @brief The monotone highlight shoulder (`Y` below `K`, an asymptote-to-1 knee above it).
///
/// `f(K) == K`, `f'(K) == 1` and `f(inf) -> 1`, so the tone curve keeps its monotonicity and its image
/// stays inside `[0, 1)` -- which a hard `clamp` would break at the very top.
[[nodiscard]] inline float HighlightShoulder(float Y) noexcept
{
	constexpr float K = 0.95f;
	if (Y <= K)
	{
		return Y;
	}
	const float Denom = (std::max)(Y - K + (1.0f - K), 1.0e-4f);
	return 1.0f - ((1.0f - K) * (1.0f - K)) / Denom;
}

/// @brief The AgX transform of one linear HDR colour (display-linear, inside `[0, 1)`).
[[nodiscard]] inline FVec3 EvaluateAgx(const FVec3& LinearColor) noexcept
{
	const FVec3 NonNegative{ (std::max)(LinearColor.X, 0.0f), (std::max)(LinearColor.Y, 0.0f),
		(std::max)(LinearColor.Z, 0.0f) };
	FVec3       Insets = Multiply3x3(KAgxInset, NonNegative);
	const float Encode = 1.0f / (KAgxMaxLog2 - KAgxMinLog2);
	const auto  EncodeChannel = [Encode](float Value) noexcept
	{
		const float LogValue = std::log2((std::max)(Value, 1.0e-10f));
		return (std::max)(0.0f, (std::min)((LogValue - KAgxMinLog2) * Encode, 1.0f));
	};
	Insets = FVec3{ AgxContrast(EncodeChannel(Insets.X)), AgxContrast(EncodeChannel(Insets.Y)),
		AgxContrast(EncodeChannel(Insets.Z)) };
	const FVec3 Outset = Multiply3x3(KAgxOutset, Insets);
	return FVec3{ HighlightShoulder((std::max)(Outset.X, 0.0f)),
		HighlightShoulder((std::max)(Outset.Y, 0.0f)),
		HighlightShoulder((std::max)(Outset.Z, 0.0f)) };
}

/// @brief The ACES-fitted (Hill RRT + ODT fit) transform of one linear HDR colour.
[[nodiscard]] inline FVec3 EvaluateAces(const FVec3& LinearColor) noexcept
{
	const FVec3 NonNegative{ (std::max)(LinearColor.X, 0.0f), (std::max)(LinearColor.Y, 0.0f),
		(std::max)(LinearColor.Z, 0.0f) };
	const FVec3 In = Multiply3x3(KAcesInput, NonNegative);
	const auto  Rrt = [](float Value) noexcept
	{
		const float A = Value * (Value + 0.0245786f) - 0.000090537f;
		const float B = Value * (0.983729f * Value + 0.4329510f) + 0.238081f;
		return A / (std::max)(B, 1.0e-6f);
	};
	const FVec3 Fit{ Rrt(In.X), Rrt(In.Y), Rrt(In.Z) };
	const FVec3 Out = Multiply3x3(KAcesOutput, Fit);
	return FVec3{ HighlightShoulder((std::max)(Out.X, 0.0f)),
		HighlightShoulder((std::max)(Out.Y, 0.0f)),
		HighlightShoulder((std::max)(Out.Z, 0.0f)) };
}

/// @brief The extended-Reinhard transform of one linear HDR colour.
[[nodiscard]] inline FVec3 EvaluateReinhard(const FVec3& LinearColor, float WhitePoint) noexcept
{
	const float W2 = (std::max)(WhitePoint * WhitePoint, 1.0e-4f);
	const auto  Reinhard = [W2](float Value) noexcept
	{
		const float NonNegative = (std::max)(Value, 0.0f);
		return NonNegative * (1.0f + NonNegative / W2) / (1.0f + NonNegative);
	};
	return FVec3{ HighlightShoulder(Reinhard(LinearColor.X)),
		HighlightShoulder(Reinhard(LinearColor.Y)),
		HighlightShoulder(Reinhard(LinearColor.Z)) };
}

/// @brief The COD:AW soft-knee Bloom window of one HDR colour (the curve, not the Karis average).
///
/// `Knee == 0` degenerates to the hard `max(Color - Threshold, 0)` cut; every `Knee > 0` extends the
/// transition down to `Threshold - Knee` with a quadratic that matches the first derivative at both
/// ends, so the prefiltered field is `C1` continuous everywhere.
[[nodiscard]] inline FVec3 BloomSoftKnee(const FVec3& HdrColor, float Threshold, float Knee) noexcept
{
	const float Luma = (std::max)(Luminance(HdrColor), 1.0e-6f);
	const float K    = (std::max)(Knee, 0.0f);
	float       Soft = (std::max)(0.0f, (std::min)(Luma - Threshold + K, 2.0f * K));
	Soft = Soft * Soft / (4.0f * (std::max)(K, 1.0e-6f));
	const float Contribution = (std::max)(Soft, Luma - Threshold) / Luma;
	return FVec3{ (std::max)(HdrColor.X * Contribution, 0.0f),
		(std::max)(HdrColor.Y * Contribution, 0.0f),
		(std::max)(HdrColor.Z * Contribution, 0.0f) };
}

/// @brief `log2(luminance)` -> a histogram bin, or `KInvalidBin` when the value is not luminable.
[[nodiscard]] inline std::uint32_t LogLuminanceBin(float LuminanceValue, float MinLog,
	float MaxLog, std::uint32_t BinCount) noexcept
{
	if (!(LuminanceValue > 0.0f) || !std::isfinite(LuminanceValue) || BinCount == 0u)
	{
		return IPostProcessService::KInvalidBin;
	}
	const float Span = (std::max)(MaxLog - MinLog, 1.0e-4f);
	const float Bin  = (std::log2(LuminanceValue) - MinLog) / Span * static_cast<float>(BinCount);
	const int   Index = static_cast<int>(Bin);
	if (Index < 0)
	{
		return 0u;
	}
	if (Index >= static_cast<int>(BinCount))
	{
		return BinCount - 1u;
	}
	return static_cast<std::uint32_t>(Index);
}

/// @brief The centre `log2` luminance of a histogram bin (the value the reduction averages).
[[nodiscard]] inline float BinCenterLogLuminance(std::uint32_t Bin, float MinLog, float MaxLog,
	std::uint32_t BinCount) noexcept
{
	const float Span = (std::max)(MaxLog - MinLog, 1.0e-4f);
	return MinLog + (static_cast<float>(Bin) + 0.5f) * Span / static_cast<float>((std::max)(BinCount, 1u));
}

/// @brief The percentile-clipped average `log2` luminance of a histogram.
///
/// The percentile weights are PIXELS, not bins: the `[LowPercent, HighPercent]` window is applied to the
/// cumulative pixel count and a boundary bin contributes only the fraction of its pixels inside the
/// window. That is what makes a 40-pixel 10,000-nit sun irrelevant to a 2-megapixel night average
/// instead of pulling it up by a whole stop.
[[nodiscard]] inline bool AverageLogLuminance(std::span<const std::uint32_t> Bins, float MinLog,
	float MaxLog, float LowPercent, float HighPercent, float& OutAverageLogLuminance) noexcept
{
	OutAverageLogLuminance = 0.0f;
	if (Bins.empty())
	{
		return false;
	}
	double Total = 0.0;
	for (const std::uint32_t Count : Bins)
	{
		Total += static_cast<double>(Count);
	}
	if (!(Total > 0.0))
	{
		return false;
	}
	const double Low  = static_cast<double>((std::max)(0.0f, (std::min)(LowPercent, 1.0f))) * Total;
	const double High = static_cast<double>((std::max)(0.0f, (std::min)(HighPercent, 1.0f))) * Total;
	if (!(High > Low))
	{
		return false;
	}

	double WeightedSum = 0.0;
	double Weight      = 0.0;
	double Cursor      = 0.0;
	const std::uint32_t Count = static_cast<std::uint32_t>(Bins.size());
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const double BinCount = static_cast<double>(Bins[Index]);
		const double Begin    = Cursor;
		Cursor += BinCount;
		if (BinCount <= 0.0)
		{
			continue;
		}
		// The overlap of this bin's pixel span with the accepted window.
		const double Overlap = (std::min)(Cursor, High) - (std::max)(Begin, Low);
		if (Overlap > 0.0)
		{
			const double Centre = static_cast<double>(BinCenterLogLuminance(Index, MinLog, MaxLog, Count));
			WeightedSum += Centre * Overlap;
			Weight += Overlap;
		}
	}
	if (!(Weight > 0.0))
	{
		return false;
	}
	OutAverageLogLuminance = static_cast<float>(WeightedSum / Weight);
	return true;
}

/// @brief The white-balance channel multipliers for a `(Kelvin, tint)` pair.
///
/// The kelvin curve is the standard Tanner Helland black-body approximation, NORMALIZED so `6500 K`
/// maps to exactly `(1, 1, 1)` and so the luminance of the multiplier triple is exactly `1`: warming a
/// shot therefore tints it without changing its exposure, which is the property a colourist expects.
[[nodiscard]] inline FVec3 WhiteBalance(float Kelvin, float Tint) noexcept
{
	const auto Raw = [](float Temperature) noexcept
	{
		const float T = (std::max)(1000.0f, (std::min)(Temperature, 40000.0f)) / 100.0f;
		float       Red   = 0.0f;
		float       Green = 0.0f;
		float       Blue  = 0.0f;
		if (T <= 66.0f)
		{
			Red   = 255.0f;
			Green = 99.4708025861f * std::log(T) - 161.1195681661f;
			Blue  = (T <= 19.0f) ? 0.0f
								 : 138.5177312231f * std::log(T - 10.0f) - 305.0447927307f;
		}
		else
		{
			Red   = 329.698727446f * std::pow(T - 60.0f, -0.1332047592f);
			Green = 288.1221695283f * std::pow(T - 60.0f, -0.0755148492f);
			Blue  = 255.0f;
		}
		return FVec3{ (std::max)(0.0f, (std::min)(Red / 255.0f, 1.0f)),
			(std::max)(0.0f, (std::min)(Green / 255.0f, 1.0f)),
			(std::max)(0.0f, (std::min)(Blue / 255.0f, 1.0f)) };
	};

	const FVec3 Reference = Raw(6500.0f);
	const FVec3 Target    = Raw(Kelvin);
	FVec3       Scale{ Target.X / (std::max)(Reference.X, 1.0e-4f),
		Target.Y / (std::max)(Reference.Y, 1.0e-4f),
		Target.Z / (std::max)(Reference.Z, 1.0e-4f) };

	// Tint: > 0 pushes magenta, < 0 pushes green.
	const float ClampedTint = (std::max)(-1.0f, (std::min)(Tint, 1.0f));
	Scale.X *= 1.0f + 0.10f * ClampedTint;
	Scale.Z *= 1.0f + 0.10f * ClampedTint;
	Scale.Y *= 1.0f - 0.20f * ClampedTint;

	// Luminance-preserving normalization (`(1,1,1)` in, `(1,1,1)` luminance out).
	const float Luma = (std::max)(Luminance(Scale), 1.0e-4f);
	return FVec3{ Scale.X / Luma, Scale.Y / Luma, Scale.Z / Luma };
}

/// @brief sRGB OETF for one display-linear channel (the exact piecewise curve the shader runs).
[[nodiscard]] inline float LinearToSrgb(float Value) noexcept
{
	const float Clamped = (std::max)(0.0f, (std::min)(Value, 1.0f));
	if (Clamped <= 0.0031308f)
	{
		return Clamped * 12.92f;
	}
	return 1.055f * std::pow(Clamped, 1.0f / 2.4f) - 0.055f;
}

/// @brief The exposure the histogram implies for `Params` (the TARGET, before adaptation).
[[nodiscard]] inline float ExposureFromHistogram(std::span<const std::uint32_t> Bins,
	const FPostProcessParams& Params) noexcept
{
	const float Compensation = (std::max)(Params.ExposureCompensation, 0.0f);
	const auto  ClampExposure = [](float Value) noexcept
	{
		return (std::max)(KPostProcessMinExposure, (std::min)(Value, KPostProcessMaxExposure));
	};
	if (!Params.bAutoExposure)
	{
		return ClampExposure(std::exp2(-Params.ManualEV100) * Compensation);
	}
	float AverageLog = 0.0f;
	if (!AverageLogLuminance(Bins, Params.MinLogLuminance, Params.MaxLogLuminance, Params.LowPercent,
			Params.HighPercent, AverageLog))
	{
		return ClampExposure(1.0f);
	}
	const float Luma = (std::max)(std::exp2(AverageLog), 1.0e-6f);
	return ClampExposure((std::max)(Params.KeyValue, 1.0e-6f) / Luma * Compensation);
}

} // namespace Maho::PostProcessDetail
