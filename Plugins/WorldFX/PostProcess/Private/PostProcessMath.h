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
///
/// Gap #3: the AUTOMATIC path is bounded by the same EV100 window the MANUAL path already uses
/// (`MinEV100 .. MaxEV100`, `exposure = 2^-EV100`), so "automatic" can never ask for an exposure an eye
/// could not reach. The window is applied to the TARGET (after the percentile-weighted luminance),
/// because that is where the scene's own average stops being meaningful: a nearly black frame averages
/// to a luminance of ~0 and `KeyValue / 0` is the one value in the chain with no natural bound.
[[nodiscard]] inline float ExposureFromHistogram(std::span<const std::uint32_t> Bins,
	const FPostProcessParams& Params) noexcept
{
	const float Compensation = (std::max)(Params.ExposureCompensation, 0.0f);
	const auto  ClampExposure = [](float Value) noexcept
	{
		// `NaN` fails both comparisons, so a corrupt bin set would otherwise pass straight through.
		if (!(Value > 0.0f))
		{
			return KPostProcessMinExposure;
		}
		return (std::max)(KPostProcessMinExposure, (std::min)(Value, KPostProcessMaxExposure));
	};
	// `2^-EV100`: the manual path's own definition, applied as the automatic path's brackets.
	const float MinEV = (std::min)(Params.MinEV100, Params.MaxEV100);
	const float MaxEV = (std::max)(Params.MinEV100, Params.MaxEV100);
	const float ExposureCeiling = ClampExposure(std::exp2(-MinEV));
	const float ExposureFloor   = ClampExposure(std::exp2(-MaxEV));
	const auto  ClampEvWindow   = [ExposureFloor, ExposureCeiling](float Value) noexcept
	{
		return (std::max)(ExposureFloor, (std::min)(Value, ExposureCeiling));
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
	return ClampEvWindow((std::max)(Params.KeyValue, 1.0e-6f) / Luma * Compensation);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The TAA CPU reference (W1B.3): YCoCg, the 3x3 variance clip, the history weight and the reprojection
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the SAME formulas `PostProcessShaders::KTaaMathGlsl` runs, evaluated in `float` in the same
// order, so a diffusion between the two halves is a test failure and not a tuning difference.

/// @brief `Rgb -> YCoCg` (the reversible lifting transform; `Y` is luma, `Co` / `Cg` are chroma).
[[nodiscard]] inline FVec3 RgbToYCoCg(const FVec3& Rgb) noexcept
{
	return FVec3{ (0.25f * Rgb.X) + (0.5f * Rgb.Y) + (0.25f * Rgb.Z),
		(0.5f * Rgb.X) - (0.5f * Rgb.Z),
		(-0.25f * Rgb.X) + (0.5f * Rgb.Y) - (0.25f * Rgb.Z) };
}

/// @brief `YCoCg -> Rgb` (the exact inverse; the result is clamped to non-negative).
[[nodiscard]] inline FVec3 YCoCgToRgb(const FVec3& YCoCg) noexcept
{
	const float T = YCoCg.X - YCoCg.Z;
	return FVec3{ (std::max)(T + YCoCg.Y, 0.0f), (std::max)(YCoCg.X + YCoCg.Z, 0.0f),
		(std::max)(T - YCoCg.Y, 0.0f) };
}

/// @brief The YCoCg luma of the reversible Karis compression (`TaaKarisLuma` in `KTaaMathGlsl`).
[[nodiscard]] inline float TaaKarisLuma(const FVec3& Color) noexcept
{
	return PostProcessTaaKarisLuma(Color);
}

/// @brief `TaaTonemapKaris`: the reversible `C / (1 + max(Y, 0))` compression.
///
/// The TAA kernel converts the 3x3 current neighbourhood, the current texel and the history tap into
/// this domain BEFORE the YCoCg variance statistics and the history blend, and decodes the result with
/// `TaaUntonemapKaris`. The CPU mirror is exposed so a test can grade the exact reversibility the GPU
/// path relies on (a constant colour must survive the round trip bit-for-bit, and a bright outlier must
/// be bounded rather than allowed to dominate the average).
[[nodiscard]] inline FVec3 TaaTonemapKaris(const FVec3& LinearRgb) noexcept
{
	return PostProcessTaaTonemapKaris(LinearRgb);
}

/// @brief `TaaUntonemapKaris`: the exact inverse of `TaaTonemapKaris`.
[[nodiscard]] inline FVec3 TaaUntonemapKaris(const FVec3& Mapped) noexcept
{
	return PostProcessTaaUntonemapKaris(Mapped);
}

/// @brief The Karis per-sample brightness weight `1 / (1 + max(Y, 0))` (`TaaHdrWeight`).
[[nodiscard]] inline float TaaHdrWeight(const FVec3& Color) noexcept
{
	return PostProcessTaaHdrWeight(Color);
}

/// @brief The 3x3 YCoCg variance clip (Salvi 2011 / UE `ClipHistoryToCurrentFrame`).
///
/// The box is the INTERSECTION of the neighbourhood's own min/max AABB and
/// `mean +/- VarianceGamma * sigma`. Both terms matter:
///   - the AABB alone is defeated by a single bright neighbour (a 4.0 firefly next to a 0.1 wall widens
///     the box to `[0.1, 4.0]`, so nothing is clipped and the history smears);
///   - the sigma box alone is defeated by a bimodal neighbourhood (a step edge has a huge sigma, so a
///     legitimate history sample would be clamped toward the mean and the edge would soften);
///   - together, the AABB stops the clamp from inventing colours the neighbourhood does not contain and
///     the sigma term stops a single outlier from widening it.
[[nodiscard]] inline FVec3 VarianceClip(const FVec3& HistoryColor,
	std::span<const FVec3> CurrentNeighborhood, float VarianceGamma) noexcept
{
	if (CurrentNeighborhood.empty())
	{
		return HistoryColor;
	}
	FVec3 Minimum{ 3.4e38f, 3.4e38f, 3.4e38f };
	FVec3 Maximum{ -3.4e38f, -3.4e38f, -3.4e38f };
	FVec3 Sum{ 0.0f, 0.0f, 0.0f };
	FVec3 SumSquares{ 0.0f, 0.0f, 0.0f };
	const auto Accumulate = [&](float X, float Y, float Z) noexcept
	{
		const FVec3 Sample = RgbToYCoCg(FVec3{ X, Y, Z });
		Minimum = FVec3{ (std::min)(Minimum.X, Sample.X), (std::min)(Minimum.Y, Sample.Y),
			(std::min)(Minimum.Z, Sample.Z) };
		Maximum = FVec3{ (std::max)(Maximum.X, Sample.X), (std::max)(Maximum.Y, Sample.Y),
			(std::max)(Maximum.Z, Sample.Z) };
		Sum = FVec3{ Sum.X + Sample.X, Sum.Y + Sample.Y, Sum.Z + Sample.Z };
		SumSquares = FVec3{ SumSquares.X + (Sample.X * Sample.X), SumSquares.Y + (Sample.Y * Sample.Y),
			SumSquares.Z + (Sample.Z * Sample.Z) };
	};
	for (const FVec3& Sample : CurrentNeighborhood)
	{
		Accumulate(Sample.X, Sample.Y, Sample.Z);
	}
	const float Count = static_cast<float>(CurrentNeighborhood.size());
	const FVec3 Mean{ Sum.X / Count, Sum.Y / Count, Sum.Z / Count };
	// `max(var, 0)` guards the cancellation of `E[x^2] - E[x]^2` on a constant neighbourhood.
	const auto Sigma = [Count](float SquareSum, float MeanValue) noexcept
	{
		return std::sqrt((std::max)((SquareSum / Count) - (MeanValue * MeanValue), 0.0f));
	};
	const FVec3 Deviation{ Sigma(SumSquares.X, Mean.X), Sigma(SumSquares.Y, Mean.Y),
		Sigma(SumSquares.Z, Mean.Z) };
	const float Gamma = (std::max)(VarianceGamma, 0.0f);
	const FVec3 BoxMin{ (std::max)(Minimum.X, Mean.X - (Gamma * Deviation.X)),
		(std::max)(Minimum.Y, Mean.Y - (Gamma * Deviation.Y)),
		(std::max)(Minimum.Z, Mean.Z - (Gamma * Deviation.Z)) };
	const FVec3 BoxMax{ (std::min)(Maximum.X, Mean.X + (Gamma * Deviation.X)),
		(std::min)(Maximum.Y, Mean.Y + (Gamma * Deviation.Y)),
		(std::min)(Maximum.Z, Mean.Z + (Gamma * Deviation.Z)) };

	const FVec3 History = RgbToYCoCg(HistoryColor);
	const FVec3 Clipped{ (std::max)(BoxMin.X, (std::min)(History.X, BoxMax.X)),
		(std::max)(BoxMin.Y, (std::min)(History.Y, BoxMax.Y)),
		(std::max)(BoxMin.Z, (std::min)(History.Z, BoxMax.Z)) };
	return YCoCgToRgb(Clipped);
}

/// @brief The history weight of one pixel (the `WeightClampingPixelSpeed` mechanism + the disocclusion).
[[nodiscard]] inline float HistoryWeight(float VelocityPixels, bool bDisoccluded,
	const FTaaParams& TaaParams) noexcept
{
	const float Minimum = (std::max)(0.0f, (std::min)(TaaParams.HistoryWeightMin, 1.0f));
	const float Maximum = (std::max)(Minimum, (std::min)(TaaParams.HistoryWeightMax, 1.0f));
	if (bDisoccluded)
	{
		return Minimum;
	}
	const float Speed = (std::max)(VelocityPixels, 0.0f) * (std::max)(TaaParams.VelocityRejectionScale, 0.0f);
	// `1 / (1 + Speed / 8)`: 8 px of motion halves the history, 32 px takes it to a fifth. 8 is the
	// reference tuning every "pixel speed" clamp in UE's TAA uses as its unit.
	const float Attenuation = 1.0f / (1.0f + (Speed * 0.125f));
	return Minimum + ((Maximum - Minimum) * Attenuation);
}

/// @brief The disocclusion test: the RELATIVE view-depth difference between a pixel and its reprojection.
[[nodiscard]] inline bool IsDisoccluded(float ViewDepth, float ReprojectedViewDepth,
	float DepthThreshold) noexcept
{
	const float Reference = (std::max)(ViewDepth, 1.0e-4f);
	return (std::fabs(ReprojectedViewDepth - ViewDepth) / Reference) > (std::max)(DepthThreshold, 0.0f);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The W3.1 CPU reference: TSR (reconstruction / shading rejection / reprojection field) and the lens
// kernels (bilateral local exposure / motion blur / diaphragm DOF)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the SAME expressions `KPostProcessTsrGlsl` / `KPostProcessLensGlsl` (and therefore the TSR
// compute kernel) run, evaluated in `float` in the same order with the same guards, so a diffusion between
// the CPU half and the GPU half is a test failure instead of a tuning difference.

/// @brief GLSL's `smoothstep` with the same span guard (`Edge1 - Edge0` is clamped away from zero).
[[nodiscard]] inline float SmoothStep(float Edge0, float Edge1, float X) noexcept
{
	const float Span = (std::max)(Edge1 - Edge0, 1.0e-4f);
	float       T    = (X - Edge0) / Span;
	T = (std::max)(0.0f, (std::min)(T, 1.0f));
	return T * T * (3.0f - (2.0f * T));
}

/// @brief The YCoCg luma (`0.25 R + 0.5 G + 0.25 B`) the TSR neighbourhood statistics measure.
///
/// It is deliberately NOT the Rec.709 luminance: the variance clip already works in YCoCg, so the
/// thin-geometry contrast is measured in the same space, and the CPU mirror has to use the same one.
[[nodiscard]] inline float YCoCgLuma(const FVec3& Color) noexcept
{
	return (0.25f * Color.X) + (0.5f * Color.Y) + (0.25f * Color.Z);
}

/// @brief The thin-geometry signature: the neighbourhood's luma range relative to its own maximum.
[[nodiscard]] inline float TsrLocalContrastFromRange(float MinLuma, float MaxLuma) noexcept
{
	const float Span = (MaxLuma - MinLuma) / (std::max)(std::fabs(MaxLuma), 1.0e-5f);
	return (std::max)(0.0f, (std::min)(Span, 1.0f));
}

/// @brief The shading-rejection test (flicker detection + thin-geometry contrast protection).
///
/// `PostProcessTsrShadingRejection`'s exact mirror: the delta is measured on the Rec.709 luminance (the
/// shading signal) and the contrast on the YCoCg luma (the geometry signature), which is what lets the two
/// be independent -- a saturated RED patch and a GREY patch of the same luma behave identically for the
/// flicker test but differently for the thin-geometry test.
[[nodiscard]] inline FTsrShadingRejection TsrShadingRejection(const FVec3& CurrentColor,
	const FVec3& HistoryColor, std::span<const FVec3> LowResolutionNeighbourhood,
	const FTsrAdvancedParams& TsrParams) noexcept
{
	FTsrShadingRejection Result;
	const float CurrentLuma = Luminance(CurrentColor);
	const float HistoryLuma = Luminance(HistoryColor);
	const float Scale       = (std::max)((std::max)(CurrentLuma, HistoryLuma), 1.0e-5f);
	Result.RelativeDelta    = std::fabs(CurrentLuma - HistoryLuma) / Scale;

	float MinLuma = 3.4e38f;
	float MaxLuma = -3.4e38f;
	if (!LowResolutionNeighbourhood.empty())
	{
		for (const FVec3& Sample : LowResolutionNeighbourhood)
		{
			const float SampleLuma = YCoCgLuma(Sample);
			MinLuma = (std::min)(MinLuma, SampleLuma);
			MaxLuma = (std::max)(MaxLuma, SampleLuma);
		}
	}
	else
	{
		// An empty neighbourhood is the CENTRE pixel alone: a flat 0-contrast patch, which is what makes a
		// caller that only has one texel get the full rejection instead of a division by zero.
		MinLuma = YCoCgLuma(CurrentColor);
		MaxLuma = MinLuma;
	}
	Result.LocalContrast = TsrLocalContrastFromRange(MinLuma, MaxLuma);

	const float Threshold = (std::max)(0.0f, (std::min)(TsrParams.FlickerLuminanceThreshold, 0.999f));
	const float Raw = (std::max)(0.0f,
		(std::min)((Result.RelativeDelta - Threshold) / (std::max)(1.0f - Threshold, 1.0e-4f), 1.0f));
	const float Low  = (std::max)(0.0f, (std::min)(TsrParams.ThinGeometryContrastLow, 1.0f));
	const float High = (std::max)((std::max)(0.0f, (std::min)(TsrParams.ThinGeometryContrastHigh, 1.0f)),
		Low + 1.0e-4f);
	Result.ThinGeometryProtection = SmoothStep(Low, High, Result.LocalContrast);
	const float Strength = (std::max)(0.0f, (std::min)(TsrParams.AntiFlickerStrength, 1.0f));
	Result.Rejection     = (std::max)(0.0f,
		(std::min)(Raw * (1.0f - Result.ThinGeometryProtection) * Strength, 1.0f));
	if (!TsrParams.bEnableShadingRejection)
	{
		Result.Rejection = 0.0f;
	}
	return Result;
}

/// @brief The outlier-filtered 3x3 average of a velocity field (`PostProcessTsrSmoothVelocity`'s mirror).
///
/// The MAJORITY VOTE is the mechanism: with at least five of the eight neighbours agreeing with the centre
/// (within `OutlierPixels`) the centre is trusted and the field only denoises it by `Strength`; with fewer
/// the CENTRE is the outlier -- one broken velocity texel cannot outvote the field -- and the coherent
/// neighbour average replaces it outright.
/// @param NeighbourVelocities The EIGHT neighbours, in the order the shader fetches them (a corner repeats
///                            a clamped texel, so the caller must reproduce that duplication).
[[nodiscard]] inline FVec2 SmoothReprojectionField(const FVec2& CenterVelocity,
	std::span<const FVec2> NeighbourVelocities, const FVec2& PixelScale, float OutlierPixels,
	float Strength) noexcept
{
	const float ScaleX = (std::max)(PixelScale.X, 1.0f);
	const float ScaleY = (std::max)(PixelScale.Y, 1.0f);

	FVec2 CoherentSum{ CenterVelocity.X, CenterVelocity.Y };
	float CoherentWeight = 1.0f;
	std::uint32_t CoherentCount = 0;
	FVec2 FieldSum{ 0.0f, 0.0f };
	std::uint32_t FieldCount = 0;
	for (const FVec2& Neighbour : NeighbourVelocities)
	{
		const FVec2 Delta{ (Neighbour.X - CenterVelocity.X) * ScaleX,
			(Neighbour.Y - CenterVelocity.Y) * ScaleY };
		FieldSum += Neighbour;
		++FieldCount;
		if (Delta.Length() > OutlierPixels)
		{
			continue;
		}
		CoherentSum += Neighbour * 0.5f;
		CoherentWeight += 0.5f;
		++CoherentCount;
	}
	if (FieldCount == 0u)
	{
		return CenterVelocity;
	}
	if (CoherentCount >= 5u)
	{
		const FVec2 Coherent{ CoherentSum.X / (std::max)(CoherentWeight, 1.0e-5f),
			CoherentSum.Y / (std::max)(CoherentWeight, 1.0e-5f) };
		const float Blend = (std::max)(0.0f, (std::min)(Strength, 1.0f));
		return FVec2{ CenterVelocity.X + ((Coherent.X - CenterVelocity.X) * Blend),
			CenterVelocity.Y + ((Coherent.Y - CenterVelocity.Y) * Blend) };
	}
	const float Count = static_cast<float>(FieldCount);
	return FVec2{ FieldSum.X / Count, FieldSum.Y / Count };
}

/// @brief One bilinear fetch with clamp-to-edge addressing, emulating the Vulkan `LinearClamp` sampler.
///
/// The position is `Uv * Size - 0.5` in TEXEL-INDEX space and is clamped into `[0, Size - 1]` (which is
/// what the clamp addressing mode does), then the two neighbouring texels are mixed by the fractional
/// part. This is the function that makes the CPU reconstruction comparable with a GPU readback.
[[nodiscard]] inline FVec3 SampleBilinearClamp(std::span<const FVec3> Image, std::uint32_t Width,
	std::uint32_t Height, float U, float V) noexcept
{
	if (Image.empty() || Width == 0u || Height == 0u)
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const float W = static_cast<float>(Width);
	const float H = static_cast<float>(Height);
	float       X = (U * W) - 0.5f;
	float       Y = (V * H) - 0.5f;
	X = (std::max)(0.0f, (std::min)(X, W - 1.0f));
	Y = (std::max)(0.0f, (std::min)(Y, H - 1.0f));

	const std::uint32_t X0 = static_cast<std::uint32_t>(X);
	const std::uint32_t Y0 = static_cast<std::uint32_t>(Y);
	const std::uint32_t X1 = (std::min)(X0 + 1u, Width - 1u);
	const std::uint32_t Y1 = (std::min)(Y0 + 1u, Height - 1u);
	const float         FX = X - static_cast<float>(X0);
	const float         FY = Y - static_cast<float>(Y0);

	const auto At = [&Image, Width](std::uint32_t Column, std::uint32_t Row) noexcept
	{
		return Image[(static_cast<std::size_t>(Row) * Width) + Column];
	};
	const FVec3 TopLeft     = At(X0, Y0);
	const FVec3 TopRight    = At(X1, Y0);
	const FVec3 BottomLeft  = At(X0, Y1);
	const FVec3 BottomRight = At(X1, Y1);
	const auto  Mix = [](float A, float B, float T) noexcept { return A + ((B - A) * T); };
	const FVec3 Top{ Mix(TopLeft.X, TopRight.X, FX), Mix(TopLeft.Y, TopRight.Y, FX),
		Mix(TopLeft.Z, TopRight.Z, FX) };
	const FVec3 Bottom{ Mix(BottomLeft.X, BottomRight.X, FX), Mix(BottomLeft.Y, BottomRight.Y, FX),
		Mix(BottomLeft.Z, BottomRight.Z, FX) };
	return FVec3{ Mix(Top.X, Bottom.X, FY), Mix(Top.Y, Bottom.Y, FY), Mix(Top.Z, Bottom.Z, FY) };
}

/// @brief The low-resolution -> target-resolution reconstruction (`PostProcessTsrReconstruct`'s mirror).
///
/// The separable Catmull-Rom cubic as 3x3 BILINEAR taps: along each axis the four cubic taps collapse into
/// the two outer texels (weights `W0` / `W3`) and the weighted middle pair (weight `W1 + W2`), which is a
/// PARTITION OF UNITY that also carries the first moment -- so a uniform image stays uniform and a linear
/// ramp is reproduced exactly. (The popular 5-tap corner fold sums to ~0.984 at `F == 0.5` and darkens what
/// it reconstructs; the acceptance suite grades this property directly.)
[[nodiscard]] inline FVec3 TsrReconstructUpsample(std::span<const FVec3> LowResolutionColor,
	std::uint32_t LowWidth, std::uint32_t LowHeight, const FVec2& TargetUv, float Sharpness) noexcept
{
	if (LowResolutionColor.empty() || LowWidth == 0u || LowHeight == 0u)
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const float W = static_cast<float>(LowWidth);
	const float H = static_cast<float>(LowHeight);

	const float SampleX = TargetUv.X * W;
	const float SampleY = TargetUv.Y * H;
	const float Texel1X = std::floor(SampleX - 0.5f) + 0.5f;
	const float Texel1Y = std::floor(SampleY - 0.5f) + 0.5f;
	const float FracX   = SampleX - Texel1X;
	const float FracY   = SampleY - Texel1Y;

	const auto Weight0 = [](float F) noexcept { return F * (-0.5f + (F * (1.0f - (0.5f * F)))); };
	const auto Weight1 = [](float F) noexcept { return 1.0f + ((F * F) * (-2.5f + (1.5f * F))); };
	const auto Weight2 = [](float F) noexcept { return F * (0.5f + (F * (2.0f - (1.5f * F)))); };
	const auto Weight3 = [](float F) noexcept { return F * F * (-0.5f + (0.5f * F)); };

	const float W0X = Weight0(FracX);
	const float W1X = Weight1(FracX);
	const float W2X = Weight2(FracX);
	const float W3X = Weight3(FracX);
	const float W0Y = Weight0(FracY);
	const float W1Y = Weight1(FracY);
	const float W2Y = Weight2(FracY);
	const float W3Y = Weight3(FracY);
	const float W12X = (std::max)(W1X + W2X, 1.0e-5f);
	const float W12Y = (std::max)(W1Y + W2Y, 1.0e-5f);

	const float PositionX[3] = { (Texel1X - 1.0f) / W, (Texel1X + (W2X / W12X)) / W,
		(Texel1X + 2.0f) / W };
	const float PositionY[3] = { (Texel1Y - 1.0f) / H, (Texel1Y + (W2Y / W12Y)) / H,
		(Texel1Y + 2.0f) / H };
	const float WeightX[3] = { W0X, W12X, W3X };
	const float WeightY[3] = { W0Y, W12Y, W3Y };

	float CubicX = 0.0f;
	float CubicY = 0.0f;
	float CubicZ = 0.0f;
	for (std::uint32_t Row = 0; Row < 3u; ++Row)
	{
		for (std::uint32_t Column = 0; Column < 3u; ++Column)
		{
			const FVec3 Tap = SampleBilinearClamp(LowResolutionColor, LowWidth, LowHeight,
				PositionX[Column], PositionY[Row]);
			const float TapWeight = WeightX[Column] * WeightY[Row];
			CubicX += Tap.X * TapWeight;
			CubicY += Tap.Y * TapWeight;
			CubicZ += Tap.Z * TapWeight;
		}
	}
	// NOTE: `Cubic` is deliberately NOT clamped to zero here. The shader
	// (`PostProcessTsrReconstruct` in `KPostProcessTsrGlsl`) clamps ONCE, after the sharpness mix, and a
	// pre-mix clamp is a different (non-linear) kernel: at a tap where the cubic undershoots (the negative
	// lobes of Catmull-Rom at a dark neighbour) it changes the answer by up to 1/64, which is exactly the
	// divergence the acceptance suite's GPU/CPU comparison caught. One clamp, in one place.
	const FVec3 Cubic{ CubicX, CubicY, CubicZ };

	const FVec3 Bilinear = SampleBilinearClamp(LowResolutionColor, LowWidth, LowHeight, TargetUv.X,
		TargetUv.Y);
	const float Blend = (std::max)(0.0f, (std::min)(Sharpness, 1.0f));
	return FVec3{ (std::max)(Bilinear.X + ((Cubic.X - Bilinear.X) * Blend), 0.0f),
		(std::max)(Bilinear.Y + ((Cubic.Y - Bilinear.Y) * Blend), 0.0f),
		(std::max)(Bilinear.Z + ((Cubic.Z - Bilinear.Z) * Blend), 0.0f) };
}

/// @brief `log2` of the Rec.709 luminance (`-19.9` for black, the same floor the shader's `1e-6` gives).
[[nodiscard]] inline float Log2Luminance(const FVec3& Color) noexcept
{
	const float Luma = (std::max)(Luminance(FVec3{ (std::max)(Color.X, 0.0f),
										 (std::max)(Color.Y, 0.0f), (std::max)(Color.Z, 0.0f) }),
		1.0e-6f);
	return std::log2(Luma);
}

/// @brief The bilateral local-exposure gain (`PostProcessLocalExposureGain`'s mirror).
[[nodiscard]] inline float LocalExposureGain(const FVec3& CenterColor,
	std::span<const FVec3> Neighbourhood, std::span<const float> NeighbourDistancePixels,
	const FLocalExposureParams& LocalExposureParams) noexcept
{
	const float Spatial = (std::max)(LocalExposureParams.SpatialSigmaPixels, 1.0e-3f);
	const float Range   = (std::max)(LocalExposureParams.LuminanceSigma, 1.0e-3f);
	const float CenterLog = Log2Luminance(CenterColor);

	float Sum    = 0.0f;
	float Weight = 0.0f;
	const std::size_t Count = (std::min)(Neighbourhood.size(), NeighbourDistancePixels.size());
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const float NeighbourLog = Log2Luminance(Neighbourhood[Index]);
		const float Delta        = NeighbourLog - CenterLog;
		const float Distance     = NeighbourDistancePixels[Index];
		const float Tap          = std::exp(-((Distance * Distance) / (2.0f * Spatial * Spatial)))
			* std::exp(-((Delta * Delta) / (2.0f * Range * Range)));
		Sum += NeighbourLog * Tap;
		Weight += Tap;
	}
	const float Average = (Weight > 0.0f) ? (Sum / Weight) : CenterLog;

	const float Detail    = CenterLog - Average;
	const float Highlight = (std::max)(Average - LocalExposureParams.HighlightPivotLog2, 0.0f);
	const float Shadow    = (std::max)(LocalExposureParams.ShadowPivotLog2 - Average, 0.0f);
	const float LogGain   = (-LocalExposureParams.DetailCompression * Detail)
		- (LocalExposureParams.HighlightTame * Highlight) + (LocalExposureParams.ShadowLift * Shadow);
	const float Low  = (std::max)(LocalExposureParams.MinGain, 1.0e-4f);
	const float High = (std::max)(LocalExposureParams.MaxGain, Low);
	const float Gain = std::exp2(LogGain);
	return (std::max)(Low, (std::min)(Gain, High));
}

/// @brief The local-exposure-graded colour (`PostProcessLensGlsl`'s `Color * gain`).
[[nodiscard]] inline FVec3 ApplyLocalExposure(const FVec3& HdrColor, std::span<const FVec3> Neighbourhood,
	std::span<const float> NeighbourDistancePixels, const FLocalExposureParams& LocalExposureParams) noexcept
{
	const float Gain = LocalExposureGain(HdrColor, Neighbourhood, NeighbourDistancePixels,
		LocalExposureParams);
	return FVec3{ (std::max)(HdrColor.X * Gain, 0.0f), (std::max)(HdrColor.Y * Gain, 0.0f),
		(std::max)(HdrColor.Z * Gain, 0.0f) };
}

/// @brief The motion-blur reconstruction kernel (`PostProcessMotionBlurOffset` / `...Weight`'s mirror).
[[nodiscard]] inline FMotionBlurKernel MotionBlurKernel(const FVec2& VelocityUv, std::uint32_t Width,
	std::uint32_t Height, const FMotionBlurParams& MotionBlurParams) noexcept
{
	FMotionBlurKernel Kernel;
	const float       SizeX = static_cast<float>((std::max)(Width, 1u));
	const float       SizeY = static_cast<float>((std::max)(Height, 1u));
	const FVec2       PixelVelocity{ VelocityUv.X * SizeX, VelocityUv.Y * SizeY };
	const float       PixelLength = PixelVelocity.Length();
	if (!(PixelLength > 1.0e-6f))
	{
		// A static pixel is exactly one centred tap with weight 1: the caller can then skip the loop.
		Kernel.OffsetsUv[0] = FVec2{ 0.0f, 0.0f };
		Kernel.Weights[0]   = 1.0f;
		Kernel.SampleCount  = 1;
		Kernel.BlurLengthPixels = 0.0f;
		Kernel.DirectionUv      = FVec2{ 0.0f, 0.0f };
		Kernel.bStatic          = true;
		return Kernel;
	}

	const float Shutter = (std::max)(0.0f, (std::min)(MotionBlurParams.ShutterFraction, 4.0f));
	// The cap applies to the FINISHED blur length (`length * shutter`), not to the raw velocity: clamping the
	// velocity first would make a 180-degree shutter silently halve `MaxBlurPixels`.
	const float RawLength = PixelLength * Shutter;
	const float Scale = (RawLength > 1.0e-6f)
		? (std::min)(1.0f, (std::max)(MotionBlurParams.MaxBlurPixels, 0.0f) / RawLength)
		: 0.0f;
	const FVec2 Direction{ VelocityUv.X * Shutter * Scale, VelocityUv.Y * Shutter * Scale };

	const std::uint32_t Samples = (std::max)(1u, (std::min)(MotionBlurParams.SampleCount,
		KPostProcessMotionBlurMaxSamples));
	const float         Count   = static_cast<float>(Samples);

	// The tent reconstruction filter, normalized over the kernel: the positions are symmetric about zero
	// and the weights sum to exactly 1, so a LINEAR gradient is reproduced exactly.
	float Total = 0.0f;
	for (std::uint32_t Tap = 0; Tap < Samples; ++Tap)
	{
		const float T = ((static_cast<float>(Tap) + 0.5f) / Count) - 0.5f;
		Total += (std::max)(1.0f - std::fabs(2.0f * T), 0.0f);
	}
	const float InverseTotal = 1.0f / (std::max)(Total, 1.0e-5f);

	for (std::uint32_t Tap = 0; Tap < Samples; ++Tap)
	{
		const float T = ((static_cast<float>(Tap) + 0.5f) / Count) - 0.5f;
		Kernel.OffsetsUv[Tap] = FVec2{ Direction.X * T, Direction.Y * T };
		Kernel.Weights[Tap]   = (std::max)(1.0f - std::fabs(2.0f * T), 0.0f) * InverseTotal;
	}
	Kernel.SampleCount      = Samples;
	Kernel.BlurLengthPixels = FVec2{ Direction.X * SizeX, Direction.Y * SizeY }.Length();
	Kernel.DirectionUv      = Direction;
	Kernel.bStatic          = false;
	return Kernel;
}

/// @brief The SIGNED circle of confusion of a view depth (`PostProcessCircleOfConfusion`'s mirror).
[[nodiscard]] inline float CircleOfConfusionPixels(float ViewDepthMeters,
	const FDepthOfFieldParams& DepthOfFieldParams, std::uint32_t ResolutionHeight) noexcept
{
	const float Focal  = (std::max)(DepthOfFieldParams.FocalLengthMm, 1.0e-3f);
	const float FStop  = (std::max)(DepthOfFieldParams.FStop, 1.0e-3f);
	const float Focus  = (std::max)(DepthOfFieldParams.FocusDistanceMeters, 1.0e-3f) * 1000.0f;
	const float Depth  = (std::max)(ViewDepthMeters, 1.0e-4f) * 1000.0f;
	const float CoCMm  = ((Focal * Focal) / FStop) * std::fabs(Depth - Focus)
		/ (Depth * (std::max)(Focus - Focal, 1.0e-3f));
	const float Height = static_cast<float>((std::max)(ResolutionHeight, 1u));
	float       Pixels = CoCMm / (std::max)(DepthOfFieldParams.SensorHeightMm, 1.0e-3f) * Height;
	Pixels             = (std::min)(Pixels, (std::max)(DepthOfFieldParams.MaxCoCPixels, 0.0f));
	return (Depth < Focus) ? Pixels : -Pixels;
}

/// @brief The hyperfocal distance in metres (`f^2 / (N * c) + f`, `c` in millimetres on the sensor).
[[nodiscard]] inline float HyperfocalDistanceMeters(const FDepthOfFieldParams& DepthOfFieldParams,
	std::uint32_t ResolutionHeight) noexcept
{
	const float Focal  = (std::max)(DepthOfFieldParams.FocalLengthMm, 1.0e-3f);
	const float FStop  = (std::max)(DepthOfFieldParams.FStop, 1.0e-3f);
	const float Height = static_cast<float>((std::max)(ResolutionHeight, 1u));
	const float LimitMm = ((std::max)(DepthOfFieldParams.AcceptableCoCPixels, 1.0e-3f) / Height)
		* (std::max)(DepthOfFieldParams.SensorHeightMm, 1.0e-3f);
	return (((Focal * Focal) / (FStop * (std::max)(LimitMm, 1.0e-6f))) + Focal) * 0.001f;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2C: the UE 5.6 post-processing CPU mirrors (physical Bloom, exact histogram exposure, ACES LUT)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Every function here is the CPU half of a GLSL function in `KPostProcessMathGlsl.glsl`, so a
// device-less test can grade the exact arithmetic the GPU runs. The sources (all UE 5.6, relative):
//   `Engine/Shaders/Private/PostProcessHistogramCommon.ush:128-219`
//   `Engine/Shaders/Private/TonemapCommon.ush:105-310,529-610`
//   `Engine/Shaders/Private/ACES/ACESCommon.ush:17-299`
//   `Engine/Shaders/Private/GammaCorrectionCommon.ush:80-110`
//   `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessEyeAdaptation.cpp:489-517`

/// @brief The ACES AP1 luma weights (`AP1_RGB2Y`).
inline constexpr float KPostProcessAp1Luma[3] = { 0.2722287168f, 0.6740817658f, 0.0536895174f };

/// @brief `sRGB_2_AP1 = XYZ_2_AP1 * D65_2_D60_CAT * sRGB_2_XYZ` (row-major, `M * v`).
inline constexpr float KPostProcessSrgbToAp1[3][3] = {
	{ 0.6130974024f, 0.3395231461f, 0.0473794514f },
	{ 0.0701937225f, 0.9163538791f, 0.0134523986f },
	{ 0.0206155929f, 0.1095697729f, 0.8698146341f } };

/// @brief `AP1_2_sRGB = XYZ_2_sRGB * D60_2_D65_CAT * AP1_2_XYZ` (row-major, `M * v`).
inline constexpr float KPostProcessAp1ToSrgb[3][3] = {
	{ 1.7050509926f, -0.6217921205f, -0.0832588722f },
	{ -0.1302564175f, 1.1408047365f, -0.0105483190f },
	{ -0.0240033568f, -0.1289689761f, 1.1529723328f } };

/// @brief `AP0_2_AP1` (`ACESCommon.ush`).
inline constexpr float KPostProcessAp0ToAp1[3][3] = {
	{ 1.4514393161f, -0.2365107469f, -0.2149285693f },
	{ -0.0765537734f, 1.1762296998f, -0.0996759264f },
	{ 0.0083161484f, -0.0060324498f, 0.9977163014f } };

/// @brief `AP1_2_AP0` (`ACESCommon.ush`).
inline constexpr float KPostProcessAp1ToAp0[3][3] = {
	{ 0.6954522414f, 0.1406786965f, 0.1638690622f },
	{ 0.0447945634f, 0.8596711185f, 0.0955343182f },
	{ -0.0055258826f, 0.0040252103f, 1.0015006723f } };

/// @brief `XYZ_2_AP1` (`ACESCommon.ush`).
inline constexpr float KPostProcessXyzToAp1[3][3] = {
	{ 1.6410233797f, -0.3248032942f, -0.2364246952f },
	{ -0.6636628587f, 1.6153315917f, 0.0167563477f },
	{ 0.0117218943f, -0.0082844420f, 0.9883948585f } };

/// @brief `sRGB_2_XYZ` (`ACESCommon.ush`).
inline constexpr float KPostProcessSrgbToXyz[3][3] = {
	{ 0.4123907993f, 0.3575843394f, 0.1804807884f },
	{ 0.2126390059f, 0.7151686788f, 0.0721923154f },
	{ 0.0193308187f, 0.1191947798f, 0.9505321522f } };

/// @brief `XYZ_2_sRGB` (`ACESCommon.ush`).
inline constexpr float KPostProcessXyzToSrgb[3][3] = {
	{ 3.2409699419f, -1.5373831776f, -0.4986107603f },
	{ -0.9692436363f, 1.8759675015f, 0.0415550574f },
	{ 0.0556300797f, -0.2039769589f, 1.0569715142f } };

/// @brief `D65_2_D60_CAT` (Bradford) from `ACESCommon.ush`.
inline constexpr float KPostProcessD65ToD60[3][3] = {
	{ 1.0130349146f, 0.0061052578f, -0.0149709436f },
	{ 0.0076982301f, 0.9981633521f, -0.0050320385f },
	{ -0.0028413174f, 0.0046851567f, 0.9245061375f } };

/// @brief `D60_2_D65_CAT` (Bradford) from `ACESCommon.ush`.
inline constexpr float KPostProcessD60ToD65[3][3] = {
	{ 0.9872240087f, -0.0061132286f, 0.0159532883f },
	{ -0.0075983718f, 1.0018614847f, 0.0053300358f },
	{ 0.0030725771f, -0.0050959615f, 1.0816806031f } };

/// @brief `LogToLin(L) = exp2((L - 444/1023) * 14) * 0.18` (UE `GammaCorrectionCommon.ush:80-95`).
[[nodiscard]] inline FVec3 LogToLin(const FVec3& LogColor) noexcept
{
	const auto Channel = [](float Value) noexcept
	{
		return std::exp2((Value - (444.0f / 1023.0f)) * 14.0f) * 0.18f;
	};
	return FVec3{ Channel(LogColor.X), Channel(LogColor.Y), Channel(LogColor.Z) };
}

/// @brief `LinToLog(x) = saturate(log2(x) / 14 - log2(0.18) / 14 + 444/1023)`.
[[nodiscard]] inline FVec3 LinToLog(const FVec3& LinearColor) noexcept
{
	const auto Channel = [](float Value) noexcept
	{
		const float Encoded = (std::log2((std::max)(Value, 1.0e-20f)) / 14.0f)
			- (std::log2(0.18f) / 14.0f) + (444.0f / 1023.0f);
		return (std::max)(0.0f, (std::min)(Encoded, 1.0f));
	};
	return FVec3{ Channel(LinearColor.X), Channel(LinearColor.Y), Channel(LinearColor.Z) };
}

// ── The ACES RRT helpers (`ACESCommon.ush:146-299`) ──────────────────────────────────────────────

[[nodiscard]] inline float AcesRgbToSaturation(const FVec3& Rgb) noexcept
{
	const float MinRgb = (std::min)((std::min)(Rgb.X, Rgb.Y), Rgb.Z);
	const float MaxRgb = (std::max)((std::max)(Rgb.X, Rgb.Y), Rgb.Z);
	return ((std::max)(MaxRgb, 1.0e-10f) - (std::max)(MinRgb, 1.0e-10f))
		/ (std::max)(MaxRgb, 1.0e-2f);
}

[[nodiscard]] inline float AcesRgbToYc(const FVec3& Rgb, float RadiusWeight = 1.75f) noexcept
{
	const float Chroma = std::sqrt((std::max)(0.0f,
		Rgb.Z * (Rgb.Z - Rgb.Y) + Rgb.Y * (Rgb.Y - Rgb.X) + Rgb.X * (Rgb.X - Rgb.Z)));
	return (Rgb.Z + Rgb.Y + Rgb.X + RadiusWeight * Chroma) / 3.0f;
}

[[nodiscard]] inline float AcesSigmoidShaper(float X) noexcept
{
	const float T = (std::max)(1.0f - std::fabs(0.5f * X), 0.0f);
	const float Sign = (X > 0.0f) ? 1.0f : ((X < 0.0f) ? -1.0f : 0.0f);
	return 0.5f * (1.0f + Sign * (1.0f - T * T));
}

[[nodiscard]] inline float AcesGlowForward(float YcIn, float GlowGainIn, float GlowMid) noexcept
{
	if (YcIn <= (2.0f / 3.0f) * GlowMid)
	{
		return GlowGainIn;
	}
	if (YcIn >= 2.0f * GlowMid)
	{
		return 0.0f;
	}
	return GlowGainIn * ((GlowMid / (std::max)(YcIn, 1.0e-8f)) - 0.5f);
}

[[nodiscard]] inline float AcesRgbToHue(const FVec3& Rgb) noexcept
{
	float Hue = 0.0f;
	if (!(Rgb.X == Rgb.Y && Rgb.Y == Rgb.Z))
	{
		const float KDegree = 180.0f / 3.14159265358979323846f;
		Hue = KDegree * std::atan2(1.7320508075688772f * (Rgb.Y - Rgb.Z),
			2.0f * Rgb.X - Rgb.Y - Rgb.Z);
	}
	if (Hue < 0.0f)
	{
		Hue += 360.0f;
	}
	return (std::max)(0.0f, (std::min)(Hue, 360.0f));
}

[[nodiscard]] inline float AcesCenterHue(float Hue, float CenterHue) noexcept
{
	float Centered = Hue - CenterHue;
	if (Centered < -180.0f)
	{
		Centered += 360.0f;
	}
	else if (Centered > 180.0f)
	{
		Centered -= 360.0f;
	}
	return Centered;
}

/// @brief UE 5.6 `FilmToneMap` in AP1 (`TonemapCommon.ush:105-220`), with the AP0 glow/red modifiers.
///
/// The five film segments are the SAME arithmetic the legacy `PostProcessFilmCurve` wraps; what this
/// version adds is the part the legacy wrapper never had: the input is ALREADY AP1 (no sRGB conversion),
/// the RRT glow/red modifiers run in AP0 before the pre-desaturation, and the output stays AP1. The LUT
/// bake calls this once per texel and then converts to the display gamut / device encoding itself.
[[nodiscard]] inline FVec3 FilmToneMapAP1(const FVec3& LinearColor, float FilmSlope, float FilmToe,
	float FilmShoulder, float FilmBlackClip, float FilmWhiteClip) noexcept
{
	const float Slope = (std::max)(FilmSlope, 1.0e-3f);
	const float Toe = (std::max)(0.0f, (std::min)(FilmToe, 1.0f));
	const float Shoulder = (std::max)(0.0f, (std::min)(FilmShoulder, 1.0f));
	const float BlackClip = (std::max)(0.0f, (std::min)(FilmBlackClip, 1.0f));
	const float WhiteClip = (std::max)(0.0f, (std::min)(FilmWhiteClip, 1.0f));

	// AP1 -> AP0, glow, red modifier, back to AP1 (UE `TonemapCommon.ush:153-199`).
	FVec3 ColorAP0 = Multiply3x3(KPostProcessAp1ToAp0, LinearColor);
	const float Saturation = AcesRgbToSaturation(ColorAP0);
	const float YcIn = AcesRgbToYc(ColorAP0, 1.75f);
	const float Shaper = AcesSigmoidShaper((Saturation - 0.4f) / 0.2f);
	const float AddedGlow = 1.0f + AcesGlowForward(YcIn, 0.05f * Shaper, 0.08f);
	ColorAP0 = ColorAP0 * AddedGlow;

	{
		const float Hue = AcesRgbToHue(ColorAP0);
		const float Centered = AcesCenterHue(Hue, 0.0f);
		const float Inner = (std::max)(0.0f, (std::min)(1.0f - std::fabs(2.0f * Centered / 135.0f), 1.0f));
		const float HueWeight = Inner * Inner * (3.0f - 2.0f * Inner) * Inner * Inner * (3.0f - 2.0f * Inner);
		ColorAP0.X += HueWeight * Saturation * (0.03f - ColorAP0.X) * (1.0f - 0.82f);
	}

	FVec3 Working = Multiply3x3(KPostProcessAp0ToAp1, ColorAP0);
	Working = FVec3{ (std::max)(Working.X, 0.0f), (std::max)(Working.Y, 0.0f),
		(std::max)(Working.Z, 0.0f) };
	{
		const float Luma = Working.X * KPostProcessAp1Luma[0] + Working.Y * KPostProcessAp1Luma[1]
			+ Working.Z * KPostProcessAp1Luma[2];
		Working = FVec3{ Luma + (Working.X - Luma) * 0.96f, Luma + (Working.Y - Luma) * 0.96f,
			Luma + (Working.Z - Luma) * 0.96f };
	}

	const float ToeScale = (std::max)(1.0f + BlackClip - Toe, 1.0e-4f);
	const float ShoulderScale = (std::max)(1.0f + WhiteClip - Shoulder, 1.0e-4f);
	const float InMatch = 0.18f;
	const float OutMatch = 0.18f;
	float ToeMatch = 0.0f;
	if (Toe > 0.8f)
	{
		ToeMatch = (1.0f - Toe - OutMatch) / Slope + std::log10(InMatch);
	}
	else
	{
		const float Bt = (OutMatch + BlackClip) / ToeScale - 1.0f;
		const float Ratio = (1.0f + Bt) / (std::max)(1.0f - Bt, 1.0e-6f);
		ToeMatch = std::log10(InMatch)
			- 0.5f * std::log((std::max)(Ratio, 1.0e-6f)) * (ToeScale / Slope);
	}
	const float StraightMatch = (1.0f - Toe) / Slope - ToeMatch;
	const float ShoulderMatch = Shoulder / Slope - StraightMatch;

	const auto Channel = [=](float Value) noexcept
	{
		const float LogColor = std::log10((std::max)(Value, 1.0e-8f));
		const float Straight = Slope * (LogColor + StraightMatch);
		const float ToeColor = -BlackClip + (2.0f * ToeScale)
			/ (1.0f + std::exp((-2.0f * Slope / ToeScale) * (LogColor - ToeMatch)));
		const float ShoulderColor = (1.0f + WhiteClip) - (2.0f * ShoulderScale)
			/ (1.0f + std::exp((2.0f * Slope / ShoulderScale) * (LogColor - ShoulderMatch)));
		const float ToeSelected = (LogColor < ToeMatch) ? ToeColor : Straight;
		const float ShoulderSelected = (LogColor > ShoulderMatch) ? ShoulderColor : Straight;
		const float RawT = (LogColor - ToeMatch) / (ShoulderMatch - ToeMatch);
		float T = (std::max)(0.0f, (std::min)(RawT, 1.0f));
		T = (ShoulderMatch < ToeMatch) ? (1.0f - T) : T;
		T = (3.0f - 2.0f * T) * T * T;
		return ToeSelected + (ShoulderSelected - ToeSelected) * T;
	};
	FVec3 Tone = FVec3{ Channel(Working.X), Channel(Working.Y), Channel(Working.Z) };
	{
		const float Luma = Tone.X * KPostProcessAp1Luma[0] + Tone.Y * KPostProcessAp1Luma[1]
			+ Tone.Z * KPostProcessAp1Luma[2];
		Tone = FVec3{ Luma + (Tone.X - Luma) * 0.93f, Luma + (Tone.Y - Luma) * 0.93f,
			Luma + (Tone.Z - Luma) * 0.93f };
	}
	return FVec3{ (std::max)(Tone.X, 0.0f), (std::max)(Tone.Y, 0.0f), (std::max)(Tone.Z, 0.0f) };
}

/// @overload -- the film segments read from `Params` (same clamps the GPU block applies).
[[nodiscard]] inline FVec3 FilmToneMapAP1(const FVec3& LinearColor,
	const FPostProcessParams& Params) noexcept
{
	return FilmToneMapAP1(LinearColor, Params.FilmSlope, Params.FilmToe, Params.FilmShoulder,
		Params.FilmBlackClip, Params.FilmWhiteClip);
}

/// @brief The energy-conserving Bloom composite: `Scene * (1 - f) + Bloom * f`, `f` clamped to `[0,1]`.
[[nodiscard]] inline FVec3 PhysicalBloomBlend(const FVec3& Scene, const FVec3& Bloom,
	float Fraction) noexcept
{
	const float F = (std::max)(0.0f, (std::min)(Fraction, 1.0f));
	return FVec3{ Scene.X * (1.0f - F) + Bloom.X * F, Scene.Y * (1.0f - F) + Bloom.Y * F,
		Scene.Z * (1.0f - F) + Bloom.Z * F };
}

/// @brief UE 5.6 `ExponentialUpM/DownM` (`PostProcessEyeAdaptation.cpp:489-505`).
///
/// `StartTime = StartDistance / max(Speed, 0.001)`, `M = (1/60) / ((1 - exp2(-(1/60) * Speed)) * StartTime)`.
/// A zero speed has `1 - exp2(0) == 0`; the reference would divide by zero, so this returns `1` for the
/// degenerate case (the exponential branch already has `Factor == 0` there, so M is never observable).
[[nodiscard]] inline float UeEyeAdaptationM(float Speed, float StartDistance) noexcept
{
	const float FrameTimeEps = 1.0f / 60.0f;
	const float SafeSpeed = (std::max)(Speed, 0.0f);
	const float StartTime = (std::max)(StartDistance, 0.0f) / (std::max)(SafeSpeed, 0.001f);
	const float Factor = 1.0f - std::exp2(-FrameTimeEps * SafeSpeed);
	const float Denom = Factor * StartTime;
	if (!(Denom > 1.0e-8f))
	{
		return 1.0f;
	}
	const float M = FrameTimeEps / Denom;
	return std::isfinite(M) ? M : 1.0f;
}

/// @brief The two adjacent histogram buckets and their fractional weights (UE `Histogram.usf:155-181`).
struct FUeHistogramContribution
{
	std::uint32_t Bucket0 = 0;
	std::uint32_t Bucket1 = 0;
	float Weight0 = 0.0f;
	float Weight1 = 0.0f;
};

/// @brief The two-bucket fractional histogram distribution of one luminance.
[[nodiscard]] inline FUeHistogramContribution UeHistogramWeights(float LuminanceValue, float MinLog,
	float MaxLog, std::uint32_t BinCount, float BlackBucketInfluence) noexcept
{
	FUeHistogramContribution Result;
	if (BinCount == 0u)
	{
		return Result;
	}
	const float Span = (std::max)(MaxLog - MinLog, 1.0e-4f);
	float Position = 0.0f;
	if (LuminanceValue > 0.0f && std::isfinite(LuminanceValue))
	{
		Position = (std::max)(0.0f, (std::min)((std::log2(LuminanceValue) - MinLog) / Span, 1.0f));
	}
	const float F = Position * static_cast<float>(BinCount - 1u);
	Result.Bucket0 = (std::min)(static_cast<std::uint32_t>((std::max)(F, 0.0f)), BinCount - 1u);
	Result.Bucket1 = (std::min)(Result.Bucket0 + 1u, BinCount - 1u);
	Result.Weight1 = F - static_cast<float>(Result.Bucket0);
	Result.Weight0 = 1.0f - Result.Weight1;
	if (Result.Bucket0 == 0u)
	{
		Result.Weight0 *= (std::max)(0.0f, (std::min)(BlackBucketInfluence, 1.0f));
	}
	return Result;
}

/// @brief The fixed-point weight the GPU histogram atomically adds (`round(weight * 256)`).
[[nodiscard]] inline std::uint32_t UeHistogramFixedWeight(float Weight) noexcept
{
	const float Clamped = (std::max)(0.0f, (std::min)(Weight, 1.0f));
	return static_cast<std::uint32_t>(std::lround(Clamped * 256.0f));
}

/// @brief UE 5.6 pixel-percentile `log2` luminance (`PostProcessHistogramCommon.ush:128-156`).
///
/// The weights are `uint` histogram accumulators. The window `[LowPercent, HighPercent]` is a fraction
/// of the TOTAL weight and is clipped bin by bin: the low end removes `min(v, MinFraction)` from each
/// bin and carries the remainder, the high end does the same. The bucket representative is `i/(N-1)`,
/// NOT `(i+0.5)/N` -- that exact point is what keeps the exposure on UE's curve.
[[nodiscard]] inline bool UeHistogramAverageLogLuminance(std::span<const std::uint32_t> Bins,
	float MinLog, float MaxLog, float LowPercent, float HighPercent, float& OutAverageLogLuminance) noexcept
{
	OutAverageLogLuminance = 0.0f;
	if (Bins.empty())
	{
		return false;
	}
	double Total = 0.0;
	for (const std::uint32_t Value : Bins)
	{
		Total += static_cast<double>(Value);
	}
	if (!(Total > 0.0))
	{
		return false;
	}
	const float ClampedLow = (std::max)(0.0f, (std::min)(LowPercent, 1.0f));
	const float ClampedHigh = (std::max)(0.0f, (std::min)(HighPercent, 1.0f));
	double MinFraction = static_cast<double>(ClampedLow) * Total;
	double MaxFraction = static_cast<double>(ClampedHigh) * Total;
	double SumLog = 0.0;
	double SumWeight = 0.0;
	const std::uint32_t Count = static_cast<std::uint32_t>(Bins.size());
	const float Span = (std::max)(MaxLog - MinLog, 1.0e-4f);
	for (std::uint32_t Index = 0u; Index < Count; ++Index)
	{
		double Value = static_cast<double>(Bins[Index]);
		const double LowSub = (std::min)(Value, MinFraction);
		Value -= LowSub;
		MinFraction -= LowSub;
		MaxFraction -= LowSub;
		Value = (std::min)(Value, MaxFraction);
		MaxFraction -= Value;
		const float Position = static_cast<float>(Index) / static_cast<float>((std::max)(Count - 1u, 1u));
		const double LogLum = static_cast<double>(MinLog) + static_cast<double>(Position)
			* static_cast<double>(Span);
		SumLog += LogLum * Value;
		SumWeight += Value;
	}
	if (!(SumWeight > 0.0))
	{
		return false;
	}
	OutAverageLogLuminance = static_cast<float>(SumLog / (std::max)(1.0e-4, SumWeight));
	return true;
}

/// @overload -- reads the histogram window and percentiles from `Params`.
[[nodiscard]] inline bool UeHistogramAverageLogLuminance(std::span<const std::uint32_t> Bins,
	const FPostProcessParams& Params, float& OutAverageLogLuminance) noexcept
{
	return UeHistogramAverageLogLuminance(Bins, Params.MinLogLuminance, Params.MaxLogLuminance,
		Params.LowPercent, Params.HighPercent, OutAverageLogLuminance);
}

/// @brief UE 5.6 asymmetric eye adaptation (`PostProcessHistogramCommon.ush:176-219`).
///
/// `|LogDiff| > StartDistance` uses the LINEAR branch (the eye has not reached the transition point, so
/// exposure moves `dt * Speed` stops, no overshoot); otherwise the EXPONENTIAL branch uses the 2-based
/// factor `1 - exp2(-dt * Speed)` multiplied by the CPU-solved derivative modifier `M`. `ForceTarget`
/// snaps (camera cut / manual / invalid window) -- it is the same condition as the old `Timing.y`.
[[nodiscard]] inline float UeComputeEyeAdaptation(float OldExposure, float TargetExposure,
	float DeltaTimeSeconds, float SpeedUp, float SpeedDown, float StartDistance, float MUp, float MDown,
	bool bForceTarget) noexcept
{
	const float OldLog = std::log2((std::max)(OldExposure, 1.0e-6f));
	const float TargetLog = std::log2((std::max)(TargetExposure, 1.0e-6f));
	const float LogDiff = TargetLog - OldLog;
	const float Speed = (LogDiff > 0.0f) ? (std::max)(SpeedUp, 0.0f) : (std::max)(SpeedDown, 0.0f);
	const float M = (LogDiff > 0.0f) ? MUp : MDown;
	const float Delta = (std::max)(DeltaTimeSeconds, 0.0f);

	const float ExpFactor = 1.0f - std::exp2(-Delta * Speed);
	const float ExpLog = OldLog + LogDiff * ExpFactor * M;
	const float Offset = Delta * Speed;
	const float LinLog = (OldLog < TargetLog) ? (std::min)(TargetLog, OldLog + Offset)
		: (std::max)(TargetLog, OldLog - Offset);
	const float AdaptedLog = (std::fabs(LogDiff) > StartDistance) ? LinLog : ExpLog;
	const float Adapted = std::exp2(AdaptedLog);
	return bForceTarget ? TargetExposure : Adapted;
}

/// @overload -- the MUp/MDown modifiers are solved from `Params` exactly as the GPU block upload does.
[[nodiscard]] inline float UeComputeEyeAdaptation(float OldExposure, float TargetExposure,
	float DeltaTimeSeconds, const FPostProcessParams& Params, bool bForceTarget) noexcept
{
	const float StartDistance = (std::max)(Params.EyeAdaptationStartDistance, 0.0f);
	return UeComputeEyeAdaptation(OldExposure, TargetExposure, DeltaTimeSeconds, Params.AdaptSpeedUp,
		Params.AdaptSpeedDown, StartDistance, UeEyeAdaptationM(Params.AdaptSpeedUp, StartDistance),
		UeEyeAdaptationM(Params.AdaptSpeedDown, StartDistance), bForceTarget);
}

} // namespace Maho::PostProcessDetail
