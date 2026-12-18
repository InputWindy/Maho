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

} // namespace Maho::PostProcessDetail
