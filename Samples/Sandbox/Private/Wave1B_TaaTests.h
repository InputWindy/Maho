/// @file
/// @brief ACCEPTANCE SUITE for Task W1B.3 -- temporal anti-aliasing (TAA): the deterministic Halton(2, 3)
///        jitter, the YCoCg 3x3 variance clip, the depth reprojection, the disocclusion rejection and the
///        real GPU resolve inside `PostProcess`'s HDR chain.
///
/// Contract of this header (identical to `Wave1A_TerrainCollisionTests.h`, i.e. the reason it is INCLUDED
/// and not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave1BTaaTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`: nothing is stubbed).
///   3. The oracles are INDEPENDENT: the sub-pixel coverage the AA test grades against is the analytic box
///      filter of a step edge, the reprojection test grades against a hand-derived 8-pixel shift, and the
///      HALF-FLOAT codec below is written here rather than borrowed, so a bug in one half cannot be
///      cancelled by the same bug in the other.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the ABI / default contract of the appended TAA surface (100% additive, no `Kind`, GPU blocks pinned);
///   B. Halton(2, 3): determinism, periodicity, sub-pixel range, uniformity, 8 vs 16 phases;
///   C. the projection-jitter injection moves a projected point by EXACTLY the requested pixel offset;
///   D. YCoCg round trip < 1e-5 and the 3x3 variance clip's four defining properties;
///   E. the static depth reprojection (identity, a known camera pan, and the jitter cancellation);
///   F. the speed-weighted history weight (`WeightClampingPixelSpeed`) and the disocclusion collapse;
///   G. GPU: 16-frame static convergence + bit-stable history (a real headless Vulkan device);
///   H. GPU: the jittered sub-pixel integration really anti-aliases a step edge (analytic coverage);
///   I. GPU: the depth reprojection lands the history on the right surface under a camera pan;
///   J. GPU: a burst colour change leaves no ghost beyond 2 frames, and a reset is effective immediately;
///   K. GPU: the depth disocclusion rejects a newly revealed band (and the control run does not);
///   L. GPU: a supplied velocity buffer is consumed instead of the static reprojection;
///   M. 0 Vulkan Validation errors / warnings for the whole device lifetime.
#pragma once

#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <PostProcess/IPostProcess.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>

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
#include <string_view>
#include <vector>

namespace MahoSandboxWave1B
{

using Maho::EAntiAliasingType;
using Maho::ERHIFormat;
using Maho::ERHITextureState;
using Maho::ERHITextureUsage;
using Maho::ERHISamplerType;
using Maho::FMat4;
using Maho::FPostProcessConfig;
using Maho::FPostProcessFrameDesc;
using Maho::FPostProcessParams;
using Maho::FPostProcessStats;
using Maho::FTaaGpuParams;
using Maho::FTaaParams;
using Maho::FTaaReprojection;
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

/// @brief The GPU scene extent (`64x64`: large enough for edges / a disocclusion band, small enough that a
///        60-frame closed loop costs microseconds).
inline constexpr std::uint32_t KW1B3Extent = 64u;

/// @brief The jitter phase count the AA test uses (`16` = every 1/16 of a pixel, exactly).
inline constexpr std::uint32_t KW1B3Phases = 16u;

[[nodiscard]] inline bool W1B3Near(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW1B3Rng
{
	std::uint32_t State = 0x9E3779B9u;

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
/// Written here on purpose: the scene / history textures are `R16G16B16A16_SFloat`, so the test has to
/// produce half floats, and a shared helper with the engine would let one conversion bug hide in both
/// halves of the comparison.
[[nodiscard]] inline std::uint16_t W1B3EncodeHalf(float Value) noexcept
{
	const std::uint32_t Bits    = std::bit_cast<std::uint32_t>(Value);
	const std::uint32_t Sign    = (Bits >> 16) & 0x8000u;
	const std::uint32_t RawExp  = (Bits >> 23) & 0xFFu;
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
		const std::uint32_t Shift    = static_cast<std::uint32_t>(14 - Exponent);
		std::uint32_t       Half     = Mantissa >> Shift;
		const std::uint32_t Remainder = Mantissa & ((1u << Shift) - 1u);
		const std::uint32_t Halfway   = 1u << (Shift - 1u);
		if (Remainder >= Halfway)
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
[[nodiscard]] inline float W1B3DecodeHalf(std::uint16_t Bits) noexcept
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
	const std::uint32_t FloatBits = Sign | ((Exponent + 112u) << 23) | (Mantissa << 13);
	return std::bit_cast<float>(FloatBits);
}

/// @brief The Reverse-Z depth a plane at view depth `ViewZ` (NEGATIVE, in front of the camera) produces.
[[nodiscard]] inline float W1B3ProjectedDepth(const FMat4& Projection, float ViewZ) noexcept
{
	const float ClipZ = (Projection.At(2, 2) * ViewZ) + Projection.At(3, 2);
	const float ClipW = (Projection.At(2, 3) * ViewZ) + Projection.At(3, 3);
	return (std::fabs(ClipW) < 1.0e-8f) ? 0.0f : (ClipZ / ClipW);
}

/// @brief The camera the GPU tests use: 90 degrees vertical FOV, 1:1 extent, Reverse-Z, 0.1 .. 1000 m.
[[nodiscard]] inline FMat4 W1B3TestProjection() noexcept
{
	return FMat4::Perspective(Maho::KPi * 0.5f, 1.0f, 0.1f, 1000.0f);
}

/// @brief The view-projection of a camera at `EyeX` looking down `-Z`.
[[nodiscard]] inline FMat4 W1B3ViewProj(float EyeX) noexcept
{
	const FMat4 View = FMat4::LookAt(FVec3{ EyeX, 0.0f, 0.0f }, FVec3{ EyeX, 0.0f, -1.0f },
		FVec3{ 0.0f, 1.0f, 0.0f });
	return W1B3TestProjection() * View;
}

// ── The CPU-side test patterns ──────────────────────────────────────────────────────────────────────

/// @brief Fills a `64x64` RGBA16F scene with one uniform linear colour.
inline void W1B3FillUniform(std::vector<std::uint16_t>& OutRgba, const FVec3& Color)
{
	OutRgba.clear();
	OutRgba.reserve(static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 4u);
	for (std::uint32_t Index = 0; Index < KW1B3Extent * KW1B3Extent; ++Index)
	{
		OutRgba.push_back(W1B3EncodeHalf(Color.X));
		OutRgba.push_back(W1B3EncodeHalf(Color.Y));
		OutRgba.push_back(W1B3EncodeHalf(Color.Z));
		OutRgba.push_back(W1B3EncodeHalf(1.0f));
	}
}

/// @brief Fills a `64x64` RGBA16F scene from a per-pixel greyscale function.
template <typename TFunction>
inline void W1B3FillFromFunction(std::vector<std::uint16_t>& OutRgba, TFunction&& Sample)
{
	OutRgba.clear();
	OutRgba.reserve(static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 4u);
	for (std::uint32_t Y = 0; Y < KW1B3Extent; ++Y)
	{
		for (std::uint32_t X = 0; X < KW1B3Extent; ++X)
		{
			const float Value = Sample(X, Y);
			OutRgba.push_back(W1B3EncodeHalf(Value));
			OutRgba.push_back(W1B3EncodeHalf(Value));
			OutRgba.push_back(W1B3EncodeHalf(Value));
			OutRgba.push_back(W1B3EncodeHalf(1.0f));
		}
	}
}

/// @brief Fills a `64x64` depth plane with one uniform Reverse-Z value.
inline void W1B3FillDepth(std::vector<float>& OutDepth, float DepthValue)
{
	OutDepth.assign(static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent, DepthValue);
}

/// @brief The analytic box-filter coverage of a vertical step edge at `EdgeX` (in pixels).
[[nodiscard]] inline float W1B3StepCoverage(float PixelX, float EdgeX) noexcept
{
	// Pixel `p` covers `[p, p + 1)`; the LEFT side of the edge is white (1.0).
	const float Left = static_cast<float>(PixelX);
	return (std::max)(0.0f, (std::min)(EdgeX - Left, 1.0f));
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The appended-contract audit (no device)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW1BTaaContract()
{
	// A.1 -- the FROZEN ABI is untouched: the two blocks three regression suites pin by `static_assert`
	// must keep their exact sizes, and the new TAA block must be its own 176-byte std140 block.
	//
	// W2B.4d appended the TWO UE film-curve rows AFTER `Misc` (bytes 192 / 208), so the block is 224 B and
	// every pre-existing field kept its offset -- which is what this assertion is really about. The
	// `offsetof(Misc) == 176` check below pins the half that matters: nothing that already existed moved.
	static_assert(sizeof(Maho::FPostProcessGpuParams) == 224,
		"W1B.3 must NOT move a field of the post-process block (W2B.4d only APPENDED the two film rows)");
	static_assert(offsetof(Maho::FPostProcessGpuParams, Misc) == 176,
		"W2B.4d: the bloom / exposure row keeps its byte-176 offset");
	static_assert(sizeof(Maho::FPostProcessExposureState) == 16, "the exposure buffer stays one vec4 row");
	static_assert(sizeof(FTaaGpuParams) == 176, "the TAA block is two mat4 + three vec4 rows");
	static_assert(offsetof(FTaaGpuParams, Jitter) == 128, "the first vec4 row follows the two matrices");
	static_assert(offsetof(FTaaGpuParams, Misc) == 160, "the last row ends the block at 176 bytes");
	static_assert(alignof(FTaaGpuParams) == 4, "the block is a plain std140 aggregate (16-byte multiple)");

	Expect(sizeof(FTaaGpuParams) == 176u,
		"W1B.3: FTaaGpuParams is 176 bytes (2 mat4 + 3 vec4: a valid std140 block, a SEPARATE binding)");
	Expect(sizeof(Maho::FPostProcessGpuParams) == 224u && offsetof(Maho::FPostProcessGpuParams, Misc) == 176u,
		"W1B.3: HARD: no PRE-EXISTING field of the post-process block moved (W2B.4d appended the two film "
		"rows after `Misc`, so the block is 224 B and `Misc` stays at byte 176)");

	// A.2 -- `EAntiAliasingType` ordinals (appended, so an old serialized value keeps its meaning).
	Expect(static_cast<std::uint32_t>(EAntiAliasingType::None) == 0u
			&& static_cast<std::uint32_t>(EAntiAliasingType::Fxaa) == 1u
			&& static_cast<std::uint32_t>(EAntiAliasingType::Taa) == 2u,
		"W1B.3: EAntiAliasingType is {None=0, Fxaa=1, Taa=2} (appended ordinals, no renumbering)");

	// A.3 -- the default PARAMS are the historical behaviour AND the documented TAA defaults.
	{
		const FPostProcessParams Defaults;
		Expect(Defaults.AntiAliasingType == EAntiAliasingType::Fxaa,
			"W1B.3: HARD: the default AA mode is Fxaa, i.e. a caller that never touches the field gets the "
			"pre-W1B.3 image");
		Expect(Defaults.Taa.bEnabled && !Defaults.Taa.bResetHistory,
			"W1B.3: the TAA sub-struct defaults to enabled and not-reset");
		Expect(W1B3Near(Defaults.Taa.HistoryWeightMin, 0.04, 1.0e-6)
				&& W1B3Near(Defaults.Taa.HistoryWeightMax, 0.95, 1.0e-6)
				&& W1B3Near(Defaults.Taa.VarianceGamma, 1.25, 1.0e-6)
				&& W1B3Near(Defaults.Taa.VelocityRejectionScale, 1.0, 1.0e-6)
				&& W1B3Near(Defaults.Taa.DisocclusionDepthThreshold, 0.02, 1.0e-6),
			"W1B.3: HARD: the five FTaaParams defaults are the plan's (0.04 / 0.95 / 1.25 / 1.0 / 0.02)");
	}

	// A.4 -- the frame descriptor's appended fields all default to "not provided", which is what makes an
	// old caller byte-compatible: no depth, no velocity, identity matrices, zero jitter, no reset.
	{
		const FPostProcessFrameDesc Defaults;
		Expect(!Defaults.DepthTexture.IsValid() && !Defaults.VelocityTexture.IsValid()
				&& !Defaults.bResetTaaHistory,
			"W1B.3: a default FPostProcessFrameDesc carries no TAA input at all (an old caller is "
			"byte-compatible)");
		Expect(W1B3Near(Defaults.JitterPixels.X, 0.0, 0.0) && W1B3Near(Defaults.PrevJitterPixels.Y, 0.0, 0.0),
			"W1B.3: the appended jitter fields default to exactly zero");
		bool bIdentity = true;
		for (int Index = 0; Index < 16; ++Index)
		{
			const float Expected = (Index % 5 == 0) ? 1.0f : 0.0f;
			bIdentity = bIdentity && (Defaults.CurrInvViewProj.M[Index] == Expected)
				&& (Defaults.PrevViewProj.M[Index] == Expected);
		}
		Expect(bIdentity, "W1B.3: both appended matrices default to the identity");
	}

	// A.5 -- the half-float codec the fixture uses round-trips a million-representable value exactly.
	Expect(W1B3DecodeHalf(W1B3EncodeHalf(0.5f)) == 0.5f
			&& W1B3DecodeHalf(W1B3EncodeHalf(0.25f)) == 0.25f
			&& W1B3Near(W1B3DecodeHalf(W1B3EncodeHalf(0.1f)), 0.1, 3.0e-4)
			&& W1B3DecodeHalf(W1B3EncodeHalf(1.0f)) == 1.0f,
		"W1B.3: the test's binary32 <-> binary16 codec is exact where it must be (0.5 / 0.25 / 1.0) and "
		"within 3e-4 at 0.1");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B..F. The CPU reference math (no device)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW1BTaaHalton()
{
	// B.1 -- determinism: the same (frame, phases, extent) twice is bit-identical, and the range is the
	// half-open sub-pixel interval `(-0.5, +0.5)`.
	bool  bInRange      = true;
	bool  bDeterministic = true;
	for (std::uint32_t Frame = 0; Frame < 64u; ++Frame)
	{
		const FVec2 First  = Maho::PostProcessHaltonJitter(Frame, 8u, 1920u, 1080u);
		const FVec2 Second = Maho::PostProcessHaltonJitter(Frame, 8u, 1920u, 1080u);
		bDeterministic = bDeterministic && First.X == Second.X && First.Y == Second.Y;
		bInRange = bInRange && (First.X > -0.5f) && (First.X < 0.5f) && (First.Y > -0.5f)
			&& (First.Y < 0.5f);
	}
	Expect(bDeterministic,
		"W1B.3: Halton(2, 3) is a PURE function of (frame, phases, extent) -- two calls are bit-identical "
		"(the determinism red line starts here)");
	Expect(bInRange, "W1B.3: every jitter component is inside the sub-pixel interval (-0.5, +0.5)");

	// B.2 -- periodicity: an 8-phase loop repeats exactly every 8 frames (a TAA accumulator needs that to
	// converge; white-noise jitter never does).
	{
		bool bPeriodic = true;
		for (std::uint32_t Frame = 0; Frame < 24u; ++Frame)
		{
			const FVec2 A = Maho::PostProcessHaltonJitter(Frame, 8u, 640u, 480u);
			const FVec2 B = Maho::PostProcessHaltonJitter(Frame + 8u, 8u, 640u, 480u);
			bPeriodic = bPeriodic && A.X == B.X && A.Y == B.Y;
		}
		Expect(bPeriodic, "W1B.3: the 8-phase sequence is PERIODIC with period 8 (frame f == frame f + 8)");
	}

	// B.3 -- all 8 / all 16 phases are DISTINCT positions, and the 16-phase set is strictly finer (its
	// closest pair is nearer than the 8-phase set's). A duplicated phase would silently halve the AA.
	{
		const auto MinimumPairDistance = [](std::uint32_t Phases)
		{
			float Best = 1.0e9f;
			for (std::uint32_t A = 0; A < Phases; ++A)
			{
				for (std::uint32_t B = A + 1u; B < Phases; ++B)
				{
					const FVec2 PA = Maho::PostProcessHaltonJitter(A, Phases, 100u, 100u);
					const FVec2 PB = Maho::PostProcessHaltonJitter(B, Phases, 100u, 100u);
					Best = (std::min)(Best, ((PA - PB)).Length());
				}
			}
			return Best;
		};
		const float Eight = MinimumPairDistance(8u);
		const float Sixteen = MinimumPairDistance(16u);
		std::printf("[W1B.3] halton phase spacing: 8-phase=%.4f px, 16-phase=%.4f px\n",
			static_cast<double>(Eight), static_cast<double>(Sixteen));
		Expect(Eight > 0.05f, "W1B.3: HARD: the 8 phases are all DISTINCT (closest pair > 0.05 px)");
		Expect(Sixteen > 0.02f, "W1B.3: HARD: the 16 phases are all DISTINCT (closest pair > 0.02 px)");
		Expect(Sixteen < Eight, "W1B.3: the 16-phase set is strictly FINER than the 8-phase set");
	}

	// B.4 -- uniformity: the mean of a full phase set is the pixel centre (a biased generator would shift
	// the whole image instead of only its sub-pixel sampling).
	{
		const auto Mean = [](std::uint32_t Phases)
		{
			FVec2 Sum{ 0.0f, 0.0f };
			for (std::uint32_t Frame = 0; Frame < Phases; ++Frame)
			{
				Sum += Maho::PostProcessHaltonJitter(Frame, Phases, 1920u, 1080u);
			}
			return Sum / static_cast<float>(Phases);
		};
		const FVec2 Mean8  = Mean(8u);
		const FVec2 Mean16 = Mean(16u);
		std::printf("[W1B.3] halton mean: 8=(%.5f, %.5f) 16=(%.5f, %.5f)\n",
			static_cast<double>(Mean8.X), static_cast<double>(Mean8.Y),
			static_cast<double>(Mean16.X), static_cast<double>(Mean16.Y));
		Expect(std::fabs(Mean8.X) < 0.15f && std::fabs(Mean8.Y) < 0.15f,
			"W1B.3: the 8-phase mean is within 0.15 px of the pixel centre on both axes");
		Expect(std::fabs(Mean16.X) < 0.15f && std::fabs(Mean16.Y) < 0.15f,
			"W1B.3: the 16-phase mean is within 0.15 px of the pixel centre on both axes");
	}

	// B.5 -- a zero extent is refused instead of dividing by zero, and 0 phases falls back to the default.
	{
		const FVec2 Degenerate = Maho::PostProcessHaltonJitter(3u, 8u, 0u, 0u);
		Expect(Degenerate.X == 0.0f && Degenerate.Y == 0.0f,
			"W1B.3: a zero extent yields a zero jitter (no division by zero)");
		const FVec2 Fallback = Maho::PostProcessHaltonJitter(3u, 0u, 640u, 480u);
		const FVec2 Explicit = Maho::PostProcessHaltonJitter(3u, Maho::KPostProcessDefaultJitterPhases,
			640u, 480u);
		Expect(Fallback.X == Explicit.X && Fallback.Y == Explicit.Y,
			"W1B.3: SampleCount == 0 falls back to the documented 8-phase default");
	}
}

inline void TestW1BTaaProjectionJitter()
{
	const FMat4 Projection = W1B3TestProjection();
	// A point on the camera axis at 5 m: its NDC is (0, 0), so the jitter's effect is the whole signal.
	const FVec4 World{ 0.0f, 0.0f, -5.0f, 1.0f };
	const FVec4 Clip = Projection * World;
	Expect(W1B3Near(Clip.X / Clip.W, 0.0, 1.0e-6) && W1B3Near(Clip.Y / Clip.W, 0.0, 1.0e-6),
		"W1B.3: the fixture point projects to the exact NDC centre (the jitter test's baseline)");

	const std::uint32_t Width  = 1920u;
	const std::uint32_t Height = 1080u;
	const FVec2         Jitter{ 0.37f, -0.21f };
	const FMat4 Jittered = Maho::PostProcessApplyProjectionJitter(Projection, Jitter, Width, Height);
	const FVec4 ClipJittered = Jittered * World;
	const float NdcX = ClipJittered.X / ClipJittered.W;
	const float NdcY = ClipJittered.Y / ClipJittered.W;
	// NDC -> pixels: `pixel = (ndc + 1) * 0.5 * extent`, so an NDC delta of `2 * jitter / extent` is
	// exactly `jitter` pixels.
	const float PixelShiftX = (NdcX * 0.5f) * static_cast<float>(Width);
	const float PixelShiftY = (NdcY * 0.5f) * static_cast<float>(Height);
	std::printf("[W1B.3] jitter injection: requested (%.3f, %.3f) px, measured (%.5f, %.5f) px\n",
		static_cast<double>(Jitter.X), static_cast<double>(Jitter.Y), static_cast<double>(PixelShiftX),
		static_cast<double>(PixelShiftY));
	Expect(W1B3Near(PixelShiftX, Jitter.X, 1.0e-3) && W1B3Near(PixelShiftY, Jitter.Y, 1.0e-3),
		"W1B.3: HARD: PostProcessApplyProjectionJitter moves the projected point by EXACTLY the requested "
		"pixel offset (the sign and the 2/extent factor are both correct)");

	// A zero extent must leave the matrix untouched (a null viewport cannot be jittered).
	const FMat4 Unjittered = Maho::PostProcessApplyProjectionJitter(Projection, Jitter, 0u, 0u);
	bool        bUnchanged = true;
	for (int Index = 0; Index < 16; ++Index)
	{
		bUnchanged = bUnchanged && Unjittered.M[Index] == Projection.M[Index];
	}
	Expect(bUnchanged, "W1B.3: a zero extent leaves the projection matrix bit-identical");
}

inline void TestW1BTaaColourMath(const IPostProcessService& Post)
{
	// D.1 -- YCoCg round trip over 512 deterministic colours, including saturated and near-black ones.
	{
		FW1B3Rng Rng;
		float    WorstError = 0.0f;
		for (int Sample = 0; Sample < 512; ++Sample)
		{
			const FVec3 Rgb{ Rng.NextFloat(0.0f, 4.0f), Rng.NextFloat(0.0f, 4.0f),
				Rng.NextFloat(0.0f, 4.0f) };
			const FVec3 RoundTrip = Post.YCoCgToRgbCpu(Post.RgbToYCoCgCpu(Rgb));
			const float Error = (std::max)((std::max)(std::fabs(RoundTrip.X - Rgb.X),
				std::fabs(RoundTrip.Y - Rgb.Y)), std::fabs(RoundTrip.Z - Rgb.Z));
			WorstError = (std::max)(WorstError, Error);
		}
		std::printf("[W1B.3] YCoCg round-trip worst error: %.3e\n", static_cast<double>(WorstError));
		Expect(WorstError < 1.0e-5f,
			"W1B.3: HARD: the YCoCg round trip is within 1e-5 over 512 colours (the clip's statistics are "
			"computed in a reversible space)");
	}

	// D.2 -- the transform's defining property: Y is the luma (a neutral grey has zero chroma).
	{
		const FVec3 Grey = Post.RgbToYCoCgCpu(FVec3{ 0.4f, 0.4f, 0.4f });
		Expect(W1B3Near(Grey.X, 0.4, 1.0e-6) && W1B3Near(Grey.Y, 0.0, 1.0e-6)
				&& W1B3Near(Grey.Z, 0.0, 1.0e-6),
			"W1B.3: a neutral grey maps to (Y = value, Co = 0, Cg = 0) -- YCoCg really is a luma/chroma "
			"split");
		const FVec3 Red = Post.RgbToYCoCgCpu(FVec3{ 1.0f, 0.0f, 0.0f });
		Expect(Red.Y > 0.4f && Red.Z < -0.1f,
			"W1B.3: a pure red carries a strong positive Co and a negative Cg (the chroma axes are the "
			"ones the variance clip tightens)");
	}

	// D.3 -- the variance clip's four defining properties, on explicit 3x3 neighbourhoods.
	{
		// (a) A UNIFORM neighbourhood clips any history onto that value: this is the property that makes a
		// burst colour change converge immediately instead of ghosting.
		const std::array<FVec3, 9> Uniform{ FVec3{ 0.5f, 0.5f, 0.5f }, FVec3{ 0.5f, 0.5f, 0.5f },
			FVec3{ 0.5f, 0.5f, 0.5f }, FVec3{ 0.5f, 0.5f, 0.5f }, FVec3{ 0.5f, 0.5f, 0.5f },
			FVec3{ 0.5f, 0.5f, 0.5f }, FVec3{ 0.5f, 0.5f, 0.5f }, FVec3{ 0.5f, 0.5f, 0.5f },
			FVec3{ 0.5f, 0.5f, 0.5f } };
		const FVec3 ClippedOld = Post.VarianceClipCpu(FVec3{ 0.1f, 0.1f, 0.1f },
			std::span<const FVec3>(Uniform.data(), Uniform.size()), 1.25f);
		const FVec3 ClippedNew = Post.VarianceClipCpu(FVec3{ 0.9f, 0.9f, 0.9f },
			std::span<const FVec3>(Uniform.data(), Uniform.size()), 1.25f);
		Expect(W1B3Near(ClippedOld.X, 0.5, 1.0e-5) && W1B3Near(ClippedNew.X, 0.5, 1.0e-5),
			"W1B.3: HARD: a UNIFORM 3x3 neighbourhood clamps the history onto its own value (the burst-"
			"change convergence property)");

		// (b) A history INSIDE the neighbourhood is left alone (the clip must not blur a converging pixel).
		const std::array<FVec3, 9> Ramp{ FVec3{ 0.40f, 0.40f, 0.40f }, FVec3{ 0.45f, 0.45f, 0.45f },
			FVec3{ 0.50f, 0.50f, 0.50f }, FVec3{ 0.40f, 0.40f, 0.40f }, FVec3{ 0.45f, 0.45f, 0.45f },
			FVec3{ 0.50f, 0.50f, 0.50f }, FVec3{ 0.40f, 0.40f, 0.40f }, FVec3{ 0.45f, 0.45f, 0.45f },
			FVec3{ 0.50f, 0.50f, 0.50f } };
		const FVec3 Kept = Post.VarianceClipCpu(FVec3{ 0.45f, 0.45f, 0.45f },
			std::span<const FVec3>(Ramp.data(), Ramp.size()), 1.25f);
		Expect(W1B3Near(Kept.X, 0.45, 1.0e-5),
			"W1B.3: a history INSIDE the box passes through unchanged (the clip is not a blur)");

		// (c) One bright OUTLIER must not widen the box enough to keep a wildly different history: that is
		// what the `mean +/- gamma * sigma` term buys over the raw min/max AABB.
		std::array<FVec3, 9> Outlier = Ramp;
		Outlier[4]                   = FVec3{ 4.0f, 4.0f, 4.0f };
		const FVec3 Rejected = Post.VarianceClipCpu(FVec3{ 3.0f, 3.0f, 3.0f },
			std::span<const FVec3>(Outlier.data(), Outlier.size()), 1.25f);
		std::printf("[W1B.3] variance clip: outlier neighbourhood keeps history at %.4f (raw AABB would "
					"keep 3.0)\n",
			static_cast<double>(Rejected.X));
		Expect(Rejected.X < 2.5f,
			"W1B.3: HARD: a single 4.0 outlier does NOT widen the box enough to keep a 3.0 history (the "
			"sigma box clips it to ~2.24, where the raw AABB would keep the full 3.0)");

		// (d) An EMPTY neighbourhood is a no-op instead of a crash / a zero.
		const FVec3 Empty = Post.VarianceClipCpu(FVec3{ 0.7f, 0.7f, 0.7f }, std::span<const FVec3>(),
			1.25f);
		Expect(W1B3Near(Empty.X, 0.7, 1.0e-6),
			"W1B.3: an empty neighbourhood returns the history untouched (no division by zero)");

		// (e) A NEGATIVE gamma degenerates to the AABB (a clamp, never an inverted box).
		const FVec3 Degenerate = Post.VarianceClipCpu(FVec3{ 0.45f, 0.45f, 0.45f },
			std::span<const FVec3>(Ramp.data(), Ramp.size()), -1.0f);
		Expect(Degenerate.X >= 0.40f && Degenerate.X <= 0.50f,
			"W1B.3: a negative VarianceGamma degenerates to the min/max AABB (never an inverted box)");
	}
}

inline void TestW1BTaaReprojection(const IPostProcessService& Post)
{
	const std::uint32_t Width  = KW1B3Extent;
	const std::uint32_t Height = KW1B3Extent;
	const FMat4         PrevViewProj = W1B3ViewProj(0.0f);
	const FMat4         CurrViewProj = W1B3ViewProj(2.0f);
	const FMat4         CurrInv      = Maho::PostProcessInvertMatrix(CurrViewProj);
	const float         Depth        = W1B3ProjectedDepth(W1B3TestProjection(), -8.0f);
	Expect(Depth > 0.0f && Depth < 1.0f,
		"W1B.3: the fixture's Reverse-Z depth at 8 m is inside (0, 1)");

	// E.1 -- the inverse matrix really is the inverse (Math ships no inverse, PostProcess owns one).
	{
		const FMat4 Product = CurrViewProj * CurrInv;
		float       Worst   = 0.0f;
		for (int Col = 0; Col < 4; ++Col)
		{
			for (int Row = 0; Row < 4; ++Row)
			{
				const float Expected = (Col == Row) ? 1.0f : 0.0f;
				Worst = (std::max)(Worst, std::fabs(Product.At(Col, Row) - Expected));
			}
		}
		std::printf("[W1B.3] inverse view-proj residual: %.3e\n", static_cast<double>(Worst));
		Expect(Worst < 1.0e-4f,
			"W1B.3: HARD: PostProcessInvertMatrix(viewProj) * viewProj is the identity within 1e-4 (a "
			"Reverse-Z matrix inverts without a precision loss)");
	}

	// E.2 -- a STATIC camera reprojects onto itself (velocity 0, history uv == uv).
	{
		const FVec2         Uv{ 0.5f, 0.5f };
		const FTaaReprojection Static = Post.ComputeStaticReprojectionCpu(CurrInv, CurrViewProj, Depth, Uv,
			FVec2{ 0.0f, 0.0f }, FVec2{ 0.0f, 0.0f }, Width, Height);
		Expect(Static.bValid, "W1B.3: the static reprojection of a valid depth is valid");
		Expect(W1B3Near(Static.HistoryUv.X, Uv.X, 1.0e-5) && W1B3Near(Static.HistoryUv.Y, Uv.Y, 1.0e-5),
			"W1B.3: HARD: a static camera leaves the pixel exactly where it is (zero screen velocity)");
		Expect(W1B3Near(Static.ViewDepth, 8.0, 1.0e-2),
			"W1B.3: the reconstructed view depth is the fixture's 8 m");
	}

	// E.3 -- a camera that moved +2 m in X with a plane at 8 m shifts the content by EXACTLY 8 px
	// (`32 * Focal * 2 / 8`): the velocity sign and magnitude are both graded, which is the classic bug.
	{
		const float ExpectedPixels = 8.0f;
		FW1B3Rng    Rng;
		float       Worst = 0.0f;
		for (int Sample = 0; Sample < 32; ++Sample)
		{
			const FVec2 Uv{ Rng.NextFloat(0.15f, 0.85f), Rng.NextFloat(0.15f, 0.85f) };
			const FTaaReprojection Moved = Post.ComputeStaticReprojectionCpu(CurrInv, PrevViewProj, Depth,
				Uv, FVec2{ 0.0f, 0.0f }, FVec2{ 0.0f, 0.0f }, Width, Height);
			if (!Moved.bValid)
			{
				Worst = 1.0e9f;
				break;
			}
			const float VelocityPixels = Moved.VelocityUv.X * static_cast<float>(Width);
			Worst = (std::max)(Worst, std::fabs(VelocityPixels - ExpectedPixels));
		}
		std::printf("[W1B.3] camera pan +2 m at 8 m: worst velocity error %.4f px (expected %.1f px)\n",
			static_cast<double>(Worst), static_cast<double>(ExpectedPixels));
		Expect(Worst < 0.05f,
			"W1B.3: HARD: a +2 m camera pan at 8 m produces exactly +8 px of screen velocity (the sign and "
			"the magnitude of the depth reprojection are correct)");
	}

	// E.4 -- the JITTER CANCELLATION: when the current and the previous phase are the same, the velocity
	// is still zero on a static camera (the un-jitter + re-jitter pair must be an exact inverse).
	{
		const FVec2         Uv{ 0.5f, 0.5f };
		const FVec2         Jitter{ 0.37f, -0.21f };
		const FTaaReprojection Jittered = Post.ComputeStaticReprojectionCpu(CurrInv, CurrViewProj, Depth, Uv,
			Jitter, Jitter, Width, Height);
		const float VelocityPixels = Jittered.VelocityUv.Length() * static_cast<float>(Width);
		std::printf("[W1B.3] jitter cancellation residual: %.6f px\n",
			static_cast<double>(VelocityPixels));
		Expect(VelocityPixels < 0.02f,
			"W1B.3: HARD: identical current / previous jitter leaves ZERO velocity (the reconstruction "
			"removes the jitter and re-applies it exactly)");
	}

	// E.5 -- a degenerate depth is refused instead of producing a NaN velocity.
	{
		const FTaaReprojection Degenerate = Post.ComputeStaticReprojectionCpu(CurrInv, PrevViewProj, 0.0f,
			FVec2{ 0.5f, 0.5f }, FVec2{ 0.0f, 0.0f }, FVec2{ 0.0f, 0.0f }, Width, Height);
		Expect(!Degenerate.bValid, "W1B.3: a zero (far-plane) depth answers an INVALID reprojection");
	}
}

inline void TestW1BTaaHistoryWeight(const IPostProcessService& Post)
{
	const FTaaParams Params; // the documented defaults

	// F.1 -- a static pixel keeps the ceiling, a very fast one collapses toward the floor.
	const float Static   = Post.ComputeHistoryWeightCpu(0.0f, false, Params);
	const float Slow     = Post.ComputeHistoryWeightCpu(1.0f, false, Params);
	const float Fast     = Post.ComputeHistoryWeightCpu(32.0f, false, Params);
	const float Disocc   = Post.ComputeHistoryWeightCpu(0.0f, true, Params);
	std::printf("[W1B.3] history weight: static=%.4f slow=%.4f fast=%.4f disoccluded=%.4f\n",
		static_cast<double>(Static), static_cast<double>(Slow), static_cast<double>(Fast),
		static_cast<double>(Disocc));
	Expect(W1B3Near(Static, 0.95, 1.0e-6),
		"W1B.3: HARD: a static pixel takes HistoryWeightMax (0.95, a 20-frame window)");
	Expect(Slow < Static && Fast < Slow && Fast < 0.25f,
		"W1B.3: HARD: the history weight DECREASES monotonically with pixel speed (the UE "
		"WeightClampingPixelSpeed mechanism: 32 px of motion leaves ~0.22)");
	Expect(W1B3Near(Disocc, 0.04, 1.0e-6),
		"W1B.3: HARD: a disoccluded pixel collapses to HistoryWeightMin (0.04) no matter how slow it is");

	// F.2 -- the weight is bounded for every input, including a negative speed and a huge one.
	{
		bool bBounded = true;
		for (float Speed = -10.0f; Speed <= 200.0f; Speed += 0.5f)
		{
			const float Weight = Post.ComputeHistoryWeightCpu(Speed, false, Params);
			bBounded = bBounded && (Weight >= Params.HistoryWeightMin - 1.0e-6f)
				&& (Weight <= Params.HistoryWeightMax + 1.0e-6f) && std::isfinite(Weight);
		}
		Expect(bBounded,
			"W1B.3: the history weight stays inside [min, max] and finite for every speed in "
			"[-10, 200] px");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G..M. The real GPU closed loop
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The Vulkan harness: the scene / depth fixture textures, the LDR sink and the history readback.
struct FW1B3GpuHarness
{
	IRHI*                      RHI  = nullptr;
	IPostProcessService*       Post = nullptr;
	Maho::FRHITextureHandle    SceneColor{};
	Maho::FRHITextureHandle    Depth{};
	Maho::FRHITextureHandle    Ldr{};
	Maho::FRHIBufferHandle     Readback{};
	ERHITextureState           LdrState = ERHITextureState::Undefined;
	std::uint64_t              FrameNumber = 1;
	bool                       bOk = false;

	[[nodiscard]] bool Create(IRHI& InRhi, IPostProcessService& InPost);
	void Destroy();
	bool UploadScene(const std::vector<std::uint16_t>& Rgba, const std::vector<float>& DepthPixels);
	bool RunFrame(const FPostProcessFrameDesc& Desc);
	bool ReadTaa(std::vector<float>& OutRgb);
	[[nodiscard]] bool Submit(const std::function<void(IRHICommandList&)>& Record);
	[[nodiscard]] float Sample(const std::vector<float>& Rgb, std::uint32_t X, std::uint32_t Y) const;
};

inline bool FW1B3GpuHarness::Create(IRHI& InRhi, IPostProcessService& InPost)
{
	RHI  = &InRhi;
	Post = &InPost;

	Maho::FRHITextureDesc SceneDesc{};
	SceneDesc.Width     = KW1B3Extent;
	SceneDesc.Height    = KW1B3Extent;
	SceneDesc.MipLevels = 1;
	SceneDesc.Format    = ERHIFormat::R16G16B16A16_SFloat;
	SceneDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	SceneDesc.DebugName = "W1B3.SceneColor";
	SceneColor          = RHI->CreateTexture(SceneDesc);

	Maho::FRHITextureDesc DepthDesc{};
	DepthDesc.Width     = KW1B3Extent;
	DepthDesc.Height    = KW1B3Extent;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format    = ERHIFormat::R32_SFloat;
	DepthDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	DepthDesc.DebugName = "W1B3.SceneDepth";
	Depth               = RHI->CreateTexture(DepthDesc);

	Maho::FRHITextureDesc LdrDesc{};
	LdrDesc.Width     = KW1B3Extent;
	LdrDesc.Height    = KW1B3Extent;
	LdrDesc.MipLevels = 1;
	LdrDesc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	LdrDesc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	LdrDesc.DebugName = "W1B3.Ldr";
	Ldr               = RHI->CreateTexture(LdrDesc);


	Maho::FRHIBufferDesc ReadbackDesc{};
	ReadbackDesc.SizeBytes = static_cast<std::uint64_t>(KW1B3Extent) * KW1B3Extent * 4u
		* sizeof(std::uint16_t);
	ReadbackDesc.Usage     = Maho::ERHIBufferUsage::TransferDst;
	ReadbackDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	ReadbackDesc.DebugName = "W1B3.HistoryReadback";
	Readback               = RHI->CreateBuffer(ReadbackDesc);

	bOk = SceneColor.IsValid() && Depth.IsValid() && Ldr.IsValid()
		&& Readback.IsValid();
	return bOk;
}

inline void FW1B3GpuHarness::Destroy()
{
	if (RHI != nullptr)
	{
		if (SceneColor.IsValid())
		{
			RHI->DestroyTexture(SceneColor);
		}
		if (Depth.IsValid())
		{
			RHI->DestroyTexture(Depth);
		}
		if (Ldr.IsValid())
		{
			RHI->DestroyTexture(Ldr);
		}

		if (Readback.IsValid())
		{
			RHI->DestroyBuffer(Readback);
		}
	}
	SceneColor = {};
	Depth      = {};
	Ldr        = {};
	Readback   = {};
	RHI        = nullptr;
	Post       = nullptr;
	bOk        = false;
}

inline bool FW1B3GpuHarness::Submit(const std::function<void(IRHICommandList&)>& Record)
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

inline bool FW1B3GpuHarness::UploadScene(const std::vector<std::uint16_t>& Rgba,
	const std::vector<float>& DepthPixels)
{
	if (!bOk || Rgba.size() != static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 4u
		|| DepthPixels.size() != static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent)
	{
		return false;
	}
	// A BLOCKING one-shot upload on both fixtures (a frame boundary by contract): it leaves each texture in
	// `ShaderRead` with its own internal barrier chain, so the fixture's layout can never be the reason a
	// validation error appears later in the same frame. This suite grades the TAA pass, not the streaming
	// upload path (which `P4.3` already grades), and a frame-boundary upload keeps the test deterministic.
	if (!RHI->UploadTexture(SceneColor, std::as_bytes(std::span<const std::uint16_t>(Rgba.data(),
			Rgba.size()))))
	{
		return false;
	}
	return RHI->UploadTexture(Depth,
		std::as_bytes(std::span<const float>(DepthPixels.data(), DepthPixels.size())));
}

inline bool FW1B3GpuHarness::RunFrame(const FPostProcessFrameDesc& Desc)
{
	if (!bOk || Post == nullptr)
	{
		return false;
	}
	bool bRecorded = false;
	const bool bSubmitted = Submit(
		[&](IRHICommandList& Commands)
		{
			Commands.TransitionTexture(Ldr, LdrState, ERHITextureState::ColorAttachment);
			bRecorded = Post->RecordPostProcess(*RHI, Commands, Desc);
			Commands.TransitionTexture(Ldr, ERHITextureState::ColorAttachment,
				ERHITextureState::TransferSrc);
		});
	LdrState = ERHITextureState::TransferSrc;
	++FrameNumber;
	return bSubmitted && bRecorded;
}

inline bool FW1B3GpuHarness::ReadTaa(std::vector<float>& OutRgb)
{
	OutRgb.clear();
	const Maho::FRHITextureHandle Taa = Post->GetTaaColorTexture();
	if (!Taa.IsValid())
	{
		return false;
	}
	// The TAA history is `R16G16B16A16_SFloat`, which `ReadbackTexture` refuses (it only accepts the four
	// RGBA8 spellings), so the exact bytes come back through `CopyTextureToBuffer` + `ReadbackBuffer`.
	// The two transitions bracket the copy and restore the `ShaderRead` the module's own state cursor
	// holds, so a readback never perturbs the next frame.
	const bool bSubmitted = Submit(
		[&](IRHICommandList& Commands)
		{
			Commands.TransitionTexture(Taa, ERHITextureState::ShaderRead, ERHITextureState::TransferSrc);
			Maho::FRHITextureCopyRegion Region{};
			Region.Extent = Maho::FRHIExtent3D{ KW1B3Extent, KW1B3Extent, 1 };
			Commands.CopyTextureToBuffer(Taa, Readback, Region, 0u);
			Commands.TransitionTexture(Taa, ERHITextureState::TransferSrc, ERHITextureState::ShaderRead);
		});
	if (!bSubmitted)
	{
		return false;
	}

	const std::size_t ByteCount = static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 4u
		* sizeof(std::uint16_t);
	std::vector<std::byte> Bytes(ByteCount);
	if (!RHI->ReadbackBuffer(Readback, std::span<std::byte>(Bytes.data(), Bytes.size())))
	{
		return false;
	}
	OutRgb.resize(static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u);
	auto* const Halves = reinterpret_cast<const std::uint16_t*>(Bytes.data());
	for (std::size_t Pixel = 0; Pixel < static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent; ++Pixel)
	{
		OutRgb[(Pixel * 3u) + 0u] = W1B3DecodeHalf(Halves[(Pixel * 4u) + 0u]);
		OutRgb[(Pixel * 3u) + 1u] = W1B3DecodeHalf(Halves[(Pixel * 4u) + 1u]);
		OutRgb[(Pixel * 3u) + 2u] = W1B3DecodeHalf(Halves[(Pixel * 4u) + 2u]);
	}
	return OutRgb.size() == static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u;
}

inline float FW1B3GpuHarness::Sample(const std::vector<float>& Rgb, std::uint32_t X,
	std::uint32_t Y) const
{
	const std::size_t Index = ((static_cast<std::size_t>(Y) * KW1B3Extent) + X) * 3u;
	return (Index + 2u < Rgb.size()) ? Rgb[Index] : -1.0f;
}

/// @brief Builds the per-frame descriptor the GPU tests use: TAA on, no FXAA / bloom / dither.
[[nodiscard]] inline FPostProcessFrameDesc W1B3MakeFrame(const FW1B3GpuHarness& Harness,
	const FMat4& CurrInvViewProj, const FMat4& PrevViewProj, const FVec2& Jitter,
	const FVec2& PrevJitter, bool bReset, Maho::FRHITextureHandle Velocity)
{
	FPostProcessFrameDesc Desc;
	Desc.SceneColor       = Harness.SceneColor;
	Desc.LdrColor         = Harness.Ldr;
	Desc.LdrFormat        = ERHIFormat::R8G8B8A8_UNorm;
	Desc.Width            = KW1B3Extent;
	Desc.Height           = KW1B3Extent;
	Desc.DeltaTimeSeconds = 1.0f / 60.0f;
	Desc.bResetExposure   = true;
	Desc.DepthTexture     = Harness.Depth;
	Desc.VelocityTexture  = Velocity;
	Desc.CurrInvViewProj  = CurrInvViewProj;
	Desc.PrevViewProj     = PrevViewProj;
	Desc.JitterPixels     = Jitter;
	Desc.PrevJitterPixels = PrevJitter;
	Desc.bResetTaaHistory = bReset;
	return Desc;
}

/// @brief Runs `Frames` identical frames that all converge the history onto `Color` and returns the last
///        resolved image (the shared precondition of the disocclusion and velocity tests).
[[nodiscard]] inline bool W1B3Converge(FW1B3GpuHarness& Harness, const FVec3& Color, float DepthValue,
	const FVec2& Jitter, std::uint32_t Frames, std::vector<float>& OutRgb)
{
	std::vector<std::uint16_t> Rgba;
	W1B3FillUniform(Rgba, Color);
	std::vector<float> DepthPixels;
	W1B3FillDepth(DepthPixels, DepthValue);
	if (!Harness.UploadScene(Rgba, DepthPixels))
	{
		return false;
	}
	const FMat4 ViewProj = W1B3ViewProj(0.0f);
	const FMat4 Inv      = Maho::PostProcessInvertMatrix(ViewProj);
	for (std::uint32_t Frame = 0; Frame < Frames; ++Frame)
	{
		const FPostProcessFrameDesc Desc = W1B3MakeFrame(Harness, Inv, ViewProj, Jitter, Jitter,
			Frame == 0u, Maho::FRHITextureHandle{});
		if (!Harness.RunFrame(Desc))
		{
			return false;
		}
	}
	return Harness.ReadTaa(OutRgb);
}

// ── G. Static convergence ───────────────────────────────────────────────────────────────────────────

inline void TestW1BTaaGpuConvergence(FW1B3GpuHarness& Harness)
{
	const FPostProcessStats Before = Harness.Post->GetStats();
	std::vector<std::uint16_t> Rgba;
	W1B3FillUniform(Rgba, FVec3{ 0.5f, 0.5f, 0.5f });
	std::vector<float> DepthPixels;
	W1B3FillDepth(DepthPixels, W1B3ProjectedDepth(W1B3TestProjection(), -8.0f));
	Expect(Harness.UploadScene(Rgba, DepthPixels), "W1B.3: the convergence fixture uploaded");

	const FMat4 ViewProj = W1B3ViewProj(0.0f);
	const FMat4 Inv      = Maho::PostProcessInvertMatrix(ViewProj);

	std::vector<float> First;
	std::vector<float> Previous;
	float              WorstDrift   = 0.0f;
	bool               bAllFramesOk = true;
	bool               bAllValid    = true;
	bool               bConverged   = true;

	for (std::uint32_t Frame = 0; Frame < 8u; ++Frame)
	{
		const FPostProcessFrameDesc Desc = W1B3MakeFrame(Harness, Inv, ViewProj, FVec2{ 0.0f, 0.0f },
			FVec2{ 0.0f, 0.0f }, Frame == 0u, Maho::FRHITextureHandle{});
		bAllFramesOk = Harness.RunFrame(Desc) && bAllFramesOk;

		std::vector<float> Resolved;
		const bool         bRead = Harness.ReadTaa(Resolved);
		bAllValid = bAllValid && bRead
			&& (Resolved.size() == static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u);
		if (!bRead || Resolved.size() != static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u)
		{
			continue;
		}
		for (const float Value : Resolved)
		{
			bAllValid = bAllValid && std::isfinite(Value);
		}
		if (Frame == 0u)
		{
			First = Resolved;
		}
		if (Frame >= 4u && !Previous.empty())
		{
			for (std::size_t Index = 0; Index < Resolved.size(); ++Index)
			{
				bConverged = bConverged && (Resolved[Index] == Previous[Index]);
			}
		}
		for (const float Value : Resolved)
		{
			WorstDrift = (std::max)(WorstDrift, std::fabs(Value - 0.5f));
		}
		Previous = Resolved;
	}

	const FPostProcessStats After = Harness.Post->GetStats();
	std::printf("[W1B.3] convergence: worst |value - 0.5| = %.6f, taa passes +%llu, resets +%llu\n",
		static_cast<double>(WorstDrift),
		static_cast<unsigned long long>(After.TaaPasses - Before.TaaPasses),
		static_cast<unsigned long long>(After.TaaHistoryResets - Before.TaaHistoryResets));

	Expect(bAllFramesOk, "W1B.3: HARD: all 8 TAA frames were recorded and submitted on the real device");
	Expect(bAllValid,
		"W1B.3: HARD: every resolved pixel is finite on every frame (no NaN / Inf from the history)");
	Expect(After.TaaPasses == Before.TaaPasses + 8u,
		"W1B.3: HARD: the TAA resolve really ran once per frame (the stats counter advanced by exactly 8)");
	Expect(After.TaaHistoryResets == Before.TaaHistoryResets + 1u,
		"W1B.3: HARD: exactly ONE frame reset the history (the first), so the other 7 accumulated");
	Expect(WorstDrift < 1.0e-3f,
		"W1B.3: HARD: a uniform 0.5 scene resolves to 0.5 on every frame (the resolve is energy preserving)");
	Expect(bConverged,
		"W1B.3: HARD: frames 5..8 are BIT-identical to their predecessor -- the static image has converged "
		"and the jitter phases no longer move it (no drift, no swimming)");
	Expect(First.size() == static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u,
		"W1B.3: the first resolved image was read back at 64x64");
}

// ── H. The jittered sub-pixel integration really anti-aliases ──────────────────────────────────────

inline void TestW1BTaaGpuAntiAliasing(FW1B3GpuHarness& Harness)
{
	// A vertical step edge at x = 32.5. Each frame's scene is the SAMPLE the "renderer" would produce at
	// that frame's jitter phase, so the accumulated history is a true 16x supersample of the edge -- which
	// is exactly what TAA is for. The analytic box-filter coverage of pixel 32 is 0.5.
	constexpr float KEdgeX = 32.5f;
	const float     Depth  = W1B3ProjectedDepth(W1B3TestProjection(), -8.0f);
	const FMat4     ViewProj = W1B3ViewProj(0.0f);
	const FMat4     Inv      = Maho::PostProcessInvertMatrix(ViewProj);

	float  SingleFrameValue = -1.0f;
	float  FinalValue       = -1.0f;
	bool   bAllFramesOk     = true;

	// SIXTEEN cycles of the phase set, not one: the history weight is 0.95, so the exponential average still
	// carries `0.95^15 = 46%` of the reset frame after a single 16-frame cycle -- the estimate is NOT
	// converged yet, and asserting on it would grade the lag instead of the anti-aliasing. After 96 frames
	// the residual is `0.95^95 = 0.8%`, which is what makes the analytic-coverage assertion meaningful.
	constexpr std::uint32_t KCycles = 6u;
	constexpr std::uint32_t KFrames = KW1B3Phases * KCycles;
	for (std::uint32_t Frame = 0; Frame < KFrames; ++Frame)
	{
		const FVec2 Jitter = Maho::PostProcessHaltonJitter(Frame % KW1B3Phases, KW1B3Phases, KW1B3Extent,
			KW1B3Extent);
		std::vector<std::uint16_t> Rgba;
		W1B3FillFromFunction(Rgba,
			[&Jitter](std::uint32_t X, std::uint32_t Y)
			{
				(void)Y;
				// The sample position of pixel X is `X + 0.5 + Jitter.X`; the left of the edge is white.
				return ((static_cast<float>(X) + 0.5f + Jitter.X) < KEdgeX) ? 1.0f : 0.0f;
			});
		std::vector<float> DepthPixels;
		W1B3FillDepth(DepthPixels, Depth);
		if (!Harness.UploadScene(Rgba, DepthPixels))
		{
			bAllFramesOk = false;
			continue;
		}
		// The jitter is baked into the fixture, so the descriptor tells the pass "no jitter": the history
		// lookup is then exactly the same pixel and the accumulation is the pure supersample.
		const FPostProcessFrameDesc Desc = W1B3MakeFrame(Harness, Inv, ViewProj, FVec2{ 0.0f, 0.0f },
			FVec2{ 0.0f, 0.0f }, Frame == 0u, Maho::FRHITextureHandle{});
		bAllFramesOk = Harness.RunFrame(Desc) && bAllFramesOk;

		std::vector<float> Resolved;
		if (!Harness.ReadTaa(Resolved)
			|| Resolved.size() != static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u)
		{
			bAllFramesOk = false;
			continue;
		}
		const float EdgePixel = Harness.Sample(Resolved, 32u, 32u);
		if (Frame == 0u)
		{
			SingleFrameValue = EdgePixel;
		}
		FinalValue = EdgePixel;
	}

	// The three pixels the edge touches: 31 is fully white, 32 is half covered, 33 is fully black.
	std::vector<float> Final;
	const bool         bRead = Harness.ReadTaa(Final);
	float              WorstEdgePixels = 0.0f;
	if (bRead && Final.size() == static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u)
	{
		for (std::uint32_t X = 30u; X <= 34u; ++X)
		{
			const float Expected = W1B3StepCoverage(static_cast<float>(X), KEdgeX);
			WorstEdgePixels = (std::max)(WorstEdgePixels,
				std::fabs(Harness.Sample(Final, X, 32u) - Expected));
		}
	}

	std::printf("[W1B.3] AA: single-frame edge=%.4f, 16-phase edge=%.4f (analytic 0.5), "
				"worst edge error=%.4f\n",
		static_cast<double>(SingleFrameValue), static_cast<double>(FinalValue),
		static_cast<double>(WorstEdgePixels));

	Expect(bAllFramesOk, "W1B.3: HARD: all 96 jittered frames ran on the real device");
	Expect(W1B3Near(SingleFrameValue, 0.0, 1.0e-6) || W1B3Near(SingleFrameValue, 1.0, 1.0e-6),
		"W1B.3: a SINGLE jittered frame lands the edge pixel on 0 or 1 (it is a point sample of a hard "
		"edge)");
	Expect(std::fabs(SingleFrameValue - 0.5f) > 0.4f,
		"W1B.3: HARD: that single frame is off the analytic coverage by more than 0.4 -- i.e. the "
		"anti-aliasing is genuinely MISSING without the temporal integration");
	Expect(W1B3Near(FinalValue, 0.5, 0.03),
		"W1B.3: HARD: the converged TAA resolve lands the same pixel on 0.5 (the analytic box-filter "
		"coverage) within 0.03, which is the whole point of the jitter + history");
	Expect(bRead && WorstEdgePixels < 0.03f,
		"W1B.3: HARD: the five pixels straddling the edge all match their analytic coverage within 0.03 "
		"(31 -> 1.0, 32 -> 0.5, 33 -> 0.0)");
}

// ── I. The depth reprojection under a camera pan ───────────────────────────────────────────────────

inline void TestW1BTaaGpuReprojection(FW1B3GpuHarness& Harness)
{
	// A CONTINUOUS pan: the camera moves +2 m in X per frame across a plane at 8 m, which shifts the image
	// by exactly 8 px per frame (`32 * Focal * 2 / 8`). Each frame's PREVIOUS matrix is the previous frame's
	// camera, so the fixture is a consistent moving-camera sequence -- and the reprojection must therefore
	// land the history on the SAME world point on every frame, which is the property under test.
	constexpr std::uint32_t KShiftPerFrame = 8u;
	constexpr std::uint32_t KPanFrames     = 3u;
	const float             Depth          = W1B3ProjectedDepth(W1B3TestProjection(), -8.0f);

	std::vector<float> DepthPixels;
	W1B3FillDepth(DepthPixels, Depth);

	// Frame 0 (the history): the ramp at the STARTING camera, reset so the history is exactly that image.
	std::vector<std::uint16_t> Ramp;
	W1B3FillFromFunction(Ramp, [](std::uint32_t X, std::uint32_t Y)
		{
			(void)Y;
			return static_cast<float>(X) / static_cast<float>(KW1B3Extent);
		});
	const FMat4 StartViewProj = W1B3ViewProj(0.0f);
	bool        bOk           = Harness.UploadScene(Ramp, DepthPixels);
	bOk = Harness.RunFrame(W1B3MakeFrame(Harness, Maho::PostProcessInvertMatrix(StartViewProj),
			  StartViewProj, FVec2{ 0.0f, 0.0f }, FVec2{ 0.0f, 0.0f }, true,
			  Maho::FRHITextureHandle{}))
		&& bOk;

	float WorstError = 0.0f;
	bool  bAnyRead   = false;
	for (std::uint32_t Frame = 1; Frame <= KPanFrames; ++Frame)
	{
		const float         EyeX          = 2.0f * static_cast<float>(Frame);
		const std::uint32_t Shift         = KShiftPerFrame * Frame;
		const FMat4         PrevViewProj  = W1B3ViewProj(EyeX - 2.0f);
		const FMat4         CurrViewProj  = W1B3ViewProj(EyeX);
		const FMat4         CurrInv       = Maho::PostProcessInvertMatrix(CurrViewProj);

		// The SAME world ramp seen from the moved camera: the image is the ramp shifted left by `Shift` px.
		std::vector<std::uint16_t> Shifted;
		W1B3FillFromFunction(Shifted, [Shift](std::uint32_t X, std::uint32_t Y)
			{
				(void)Y;
				const std::uint32_t Source = (std::min)(X + Shift, KW1B3Extent - 1u);
				return static_cast<float>(Source) / static_cast<float>(KW1B3Extent);
			});
		bOk = Harness.UploadScene(Shifted, DepthPixels) && bOk;
		bOk = Harness.RunFrame(W1B3MakeFrame(Harness, CurrInv, PrevViewProj, FVec2{ 0.0f, 0.0f },
				 FVec2{ 0.0f, 0.0f }, false, Maho::FRHITextureHandle{}))
			&& bOk;

		std::vector<float> Resolved;
		if (!Harness.ReadTaa(Resolved)
			|| Resolved.size() != static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u)
		{
			continue;
		}
		bAnyRead = true;
		for (std::uint32_t X = 8u; X + Shift < KW1B3Extent; ++X)
		{
			const float Expected = static_cast<float>(X + Shift) / static_cast<float>(KW1B3Extent);
			WorstError = (std::max)(WorstError, std::fabs(Harness.Sample(Resolved, X, 32u) - Expected));
		}
	}

	std::printf("[W1B.3] reprojection: worst |resolved - expected| = %.5f over a 3-frame continuous pan\n",
		static_cast<double>(WorstError));
	Expect(bOk, "W1B.3: HARD: the pan fixture ran 4 frames on the real device");
	Expect(bAnyRead, "W1B.3: the resolved image was read back after every pan frame");
	Expect(WorstError < 5.0e-3f,
		"W1B.3: HARD: across a continuous +8 px/frame pan the resolved image equals the CURRENT frame's "
		"content within 5e-3 -- the depth reprojection lands the history on the same surface point on every "
		"frame (a sign flip would show up as a 0.15 error here)");
}

// ── J. A burst colour change and the reset ─────────────────────────────────────────────────────────

inline void TestW1BTaaGpuGhostAndReset(FW1B3GpuHarness& Harness)
{
	const float  Depth   = W1B3ProjectedDepth(W1B3TestProjection(), -8.0f);
	const FMat4  ViewProj = W1B3ViewProj(0.0f);
	const FMat4  Inv      = Maho::PostProcessInvertMatrix(ViewProj);
	std::vector<float> DepthPixels;
	W1B3FillDepth(DepthPixels, Depth);

	const auto Block = [](std::uint32_t X, std::uint32_t Y, bool bPresent)
	{
		const bool bInside = (X >= 24u && X < 40u && Y >= 24u && Y < 40u);
		return (bInside && bPresent) ? 0.8f : 0.2f;
	};

	// Frames 0..7 with the block present: the interior converges on 0.8.
	std::vector<std::uint16_t> WithBlock;
	W1B3FillFromFunction(WithBlock, [&Block](std::uint32_t X, std::uint32_t Y)
		{
			return Block(X, Y, true);
		});
	bool bOk = Harness.UploadScene(WithBlock, DepthPixels);
	for (std::uint32_t Frame = 0; Frame < 8u; ++Frame)
	{
		bOk = Harness.RunFrame(W1B3MakeFrame(Harness, Inv, ViewProj, FVec2{ 0.0f, 0.0f },
				 FVec2{ 0.0f, 0.0f }, Frame == 0u, Maho::FRHITextureHandle{}))
			&& bOk;
	}
	std::vector<float> Present;
	bOk = Harness.ReadTaa(Present) && bOk;
	const float InteriorBefore = Harness.Sample(Present, 32u, 32u);
	Expect(bOk && W1B3Near(InteriorBefore, 0.8, 0.02),
		"W1B.3: the 0.8 block interior converged to 0.8 before the burst change");

	// Frames 8..10 with the block GONE: the interior is now background, which the 3x3 variance clip turns
	// into an immediate switch (the local neighbourhood is entirely the new value).
	std::vector<std::uint16_t> NoBlock;
	W1B3FillFromFunction(NoBlock, [&Block](std::uint32_t X, std::uint32_t Y)
		{
			return Block(X, Y, false);
		});
	bOk = Harness.UploadScene(NoBlock, DepthPixels) && bOk;

	float WorstGhost = 0.0f;
	bool  bAnyRead   = false;
	for (std::uint32_t Frame = 0; Frame < 3u; ++Frame)
	{
		bOk = Harness.RunFrame(W1B3MakeFrame(Harness, Inv, ViewProj, FVec2{ 0.0f, 0.0f },
				 FVec2{ 0.0f, 0.0f }, false, Maho::FRHITextureHandle{}))
			&& bOk;
		std::vector<float> Resolved;
		if (!Harness.ReadTaa(Resolved)
			|| Resolved.size() != static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u)
		{
			continue;
		}
		bAnyRead = true;
		// The block INTERIOR (>= 2 px inside the boundary, where the 3x3 box is entirely new content).
		for (std::uint32_t Y = 26u; Y < 38u; ++Y)
		{
			for (std::uint32_t X = 26u; X < 38u; ++X)
			{
				WorstGhost = (std::max)(WorstGhost, std::fabs(Harness.Sample(Resolved, X, Y) - 0.2f));
			}
		}
	}
	std::printf("[W1B.3] ghost after the block was removed: worst interior error = %.4f\n",
		static_cast<double>(WorstGhost));
	Expect(bOk && bAnyRead, "W1B.3: the burst-change frames ran and were read back");
	Expect(WorstGhost < 0.02f,
		"W1B.3: HARD: the block's interior is the NEW colour on the very first frame after the change "
		"(< 0.02 error) -- i.e. at most 1 frame of ghost, well inside the 2-frame budget");

	// The RESET: a frame that carries `bResetTaaHistory` must publish the CURRENT frame verbatim, even
	// though the history holds something completely different.
	const FPostProcessStats BeforeReset = Harness.Post->GetStats();
	std::vector<std::uint16_t> ResetScene;
	W1B3FillUniform(ResetScene, FVec3{ 0.62f, 0.62f, 0.62f });
	bOk = Harness.UploadScene(ResetScene, DepthPixels) && bOk;
	bOk = Harness.RunFrame(W1B3MakeFrame(Harness, Inv, ViewProj, FVec2{ 0.0f, 0.0f },
			 FVec2{ 0.0f, 0.0f }, true, Maho::FRHITextureHandle{}))
		&& bOk;
	std::vector<float> Reset;
	bOk = Harness.ReadTaa(Reset) && bOk;
	const FPostProcessStats AfterReset = Harness.Post->GetStats();
	float WorstReset = 0.0f;
	for (std::uint32_t Y = 0; Y < KW1B3Extent; ++Y)
	{
		for (std::uint32_t X = 0; X < KW1B3Extent; ++X)
		{
			WorstReset = (std::max)(WorstReset, std::fabs(Harness.Sample(Reset, X, Y) - 0.62f));
		}
	}
	std::printf("[W1B.3] reset frame: worst |resolved - 0.62| = %.6f, resets +%llu\n",
		static_cast<double>(WorstReset),
		static_cast<unsigned long long>(AfterReset.TaaHistoryResets - BeforeReset.TaaHistoryResets));
	Expect(bOk, "W1B.3: the reset frame ran");
	Expect(AfterReset.TaaHistoryResets == BeforeReset.TaaHistoryResets + 1u,
		"W1B.3: HARD: the reset frame is COUNTED (TaaHistoryResets advanced by exactly one)");
	Expect(WorstReset < 1.0e-3f,
		"W1B.3: HARD: bResetTaaHistory publishes the CURRENT frame verbatim on that exact frame (no blend "
		"with the 0.2 history it replaced)");
}

// ── K. The depth disocclusion rejection ────────────────────────────────────────────────────────────

inline void TestW1BTaaGpuDisocclusion(FW1B3GpuHarness& Harness)
{
	const float NearDepth = W1B3ProjectedDepth(W1B3TestProjection(), -8.0f);
	const float FarDepth  = W1B3ProjectedDepth(W1B3TestProjection(), -24.0f);
	const FMat4 PrevViewProj = W1B3ViewProj(0.0f);
	const FMat4 CurrViewProj = W1B3ViewProj(2.0f);
	const FMat4 CurrInv      = Maho::PostProcessInvertMatrix(CurrViewProj);
	Expect(NearDepth > FarDepth,
		"W1B.3: the fixture's 8 m surface is NEARER than its 24 m one in Reverse-Z");

	// A checkerboard: its 3x3 neighbourhood spans [0, 1], so the variance clip keeps the 0.5 history and
	// the ONLY thing that can remove it is the disocclusion rejection. That is what isolates the test.
	std::vector<std::uint16_t> Checker;
	W1B3FillFromFunction(Checker, [](std::uint32_t X, std::uint32_t Y)
		{
			return (((X + Y) & 1u) == 0u) ? 1.0f : 0.0f;
		});

	/// @brief One closed loop: converge the history on 0.5, then switch to the checkerboard while the
	///        camera pans (so the reprojection is real), and count the pixels that dropped their history.
	const auto Run = [&](bool bWithDiscontinuity, std::uint32_t& OutRejected, float& OutNearPixel)
	{
		std::vector<float> DepthPixels;
		DepthPixels.assign(static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent, FarDepth);
		if (bWithDiscontinuity)
		{
			for (std::uint32_t Y = 0; Y < KW1B3Extent; ++Y)
			{
				for (std::uint32_t X = 0; X < 32u; ++X)
				{
					DepthPixels[(static_cast<std::size_t>(Y) * KW1B3Extent) + X] = NearDepth;
				}
			}
		}
		bool       bOk = true;
		std::vector<std::uint16_t> Flat;
		W1B3FillUniform(Flat, FVec3{ 0.5f, 0.5f, 0.5f });
		bOk = Harness.UploadScene(Flat, DepthPixels);
		for (std::uint32_t Frame = 0; Frame < 5u; ++Frame)
		{
			bOk = Harness.RunFrame(W1B3MakeFrame(Harness, CurrInv, CurrViewProj, FVec2{ 0.0f, 0.0f },
					 FVec2{ 0.0f, 0.0f }, Frame == 0u, Maho::FRHITextureHandle{}))
				&& bOk;
		}
		bOk = Harness.UploadScene(Checker, DepthPixels) && bOk;
		bOk = Harness.RunFrame(W1B3MakeFrame(Harness, CurrInv, PrevViewProj, FVec2{ 0.0f, 0.0f },
				 FVec2{ 0.0f, 0.0f }, false, Maho::FRHITextureHandle{}))
			&& bOk;

		std::vector<float> Resolved;
		bOk = Harness.ReadTaa(Resolved) && bOk;
		OutRejected = 0u;
		OutNearPixel = Harness.Sample(Resolved, 31u, 32u);
		if (!bOk || Resolved.size() != static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 3u)
		{
			return false;
		}
		for (std::uint32_t X = 8u; X < 56u; ++X)
		{
			const float Current  = (((X + 32u) & 1u) == 0u) ? 1.0f : 0.0f;
			const float ResolvedValue = Harness.Sample(Resolved, X, 32u);
			if (std::fabs(ResolvedValue - Current) < 0.10f)
			{
				++OutRejected;
			}
		}
		return true;
	};

	std::uint32_t ControlRejected = 0u;
	std::uint32_t SplitRejected   = 0u;
	float         ControlNear     = -1.0f;
	float         SplitNear       = -1.0f;
	const bool    bControl = Run(false, ControlRejected, ControlNear);
	const bool    bSplit   = Run(true, SplitRejected, SplitNear);

	std::printf("[W1B.3] disocclusion: control rejected=%u (near px=%.4f), split rejected=%u (near px="
				"%.4f)\n",
		ControlRejected, static_cast<double>(ControlNear), SplitRejected,
		static_cast<double>(SplitNear));

	Expect(bControl && bSplit, "W1B.3: HARD: both disocclusion runs completed on the real device");
	Expect(ControlRejected <= 2u,
		"W1B.3: HARD: on a SMOOTH depth the pan keeps the 0.5 history everywhere (at most 2 of the 48 "
		"scanline pixels drop it) -- the rejection is not firing on ordinary motion");
	Expect(SplitRejected >= 4u,
		"W1B.3: HARD: with the 8 m / 24 m discontinuity the newly revealed band drops the history (at least "
		"4 scanline pixels switch to the current frame) -- the depth test really rejects");
	Expect(std::fabs(ControlNear - SplitNear) > 0.10f,
		"W1B.3: HARD: pixel (31, 32) resolves differently in the two runs (the depth discontinuity is what "
		"changed its history weight)");
}

// ── L. A supplied velocity buffer is consumed ─────────────────────────────────────────────────────

inline void TestW1BTaaGpuVelocityBuffer(FW1B3GpuHarness& Harness)
{
	const float Depth    = W1B3ProjectedDepth(W1B3TestProjection(), -8.0f);
	const FMat4 ViewProj = W1B3ViewProj(0.0f);
	const FMat4 Inv      = Maho::PostProcessInvertMatrix(ViewProj);

	// A `R16G16_SFloat` velocity buffer that claims a 24-pixel motion while the camera is perfectly still:
	// if the pass consumes it (instead of the zero static reprojection) the history weight collapses and
	// the checkerboard's current frame dominates.
	Maho::FRHITextureDesc VelocityDesc{};
	VelocityDesc.Width     = KW1B3Extent;
	VelocityDesc.Height    = KW1B3Extent;
	VelocityDesc.MipLevels = 1;
	VelocityDesc.Format    = ERHIFormat::R16G16_SFloat;
	VelocityDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	VelocityDesc.DebugName = "W1B3.Velocity";
	const Maho::FRHITextureHandle VelocityTexture = Harness.RHI->CreateTexture(VelocityDesc);
	Expect(VelocityTexture.IsValid(), "W1B.3: the R16G16_SFloat velocity fixture was created");

	std::vector<std::uint16_t> Velocity;
	Velocity.reserve(static_cast<std::size_t>(KW1B3Extent) * KW1B3Extent * 2u);
	const std::uint16_t HalfMotion = W1B3EncodeHalf(24.0f / static_cast<float>(KW1B3Extent));
	for (std::uint32_t Index = 0; Index < KW1B3Extent * KW1B3Extent; ++Index)
	{
		Velocity.push_back(HalfMotion);
		Velocity.push_back(W1B3EncodeHalf(0.0f));
	}
	bool bUploaded = Harness.RHI->UploadTexture(VelocityTexture,
		std::as_bytes(std::span<const std::uint16_t>(Velocity.data(), Velocity.size())));

	std::vector<float> DepthPixels;
	W1B3FillDepth(DepthPixels, Depth);

	// Run A: no velocity buffer (the static reprojection says "zero motion", so the history is kept).
	std::vector<float> KeptHistory;
	const bool bWithout = W1B3Converge(Harness, FVec3{ 0.5f, 0.5f, 0.5f }, Depth, FVec2{ 0.0f, 0.0f },
		4u, KeptHistory);
	std::vector<std::uint16_t> Checker;
	W1B3FillFromFunction(Checker, [](std::uint32_t X, std::uint32_t Y)
		{
			return (((X + Y) & 1u) == 0u) ? 1.0f : 0.0f;
		});
	bool bOk = bWithout && Harness.UploadScene(Checker, DepthPixels);
	bOk = Harness.RunFrame(W1B3MakeFrame(Harness, Inv, ViewProj, FVec2{ 0.0f, 0.0f },
			 FVec2{ 0.0f, 0.0f }, false, Maho::FRHITextureHandle{}))
		&& bOk;
	std::vector<float> Without;
	bOk = Harness.ReadTaa(Without) && bOk;
	const float WithoutError = std::fabs(Harness.Sample(Without, 20u, 32u) - 0.5f);

	// Run B: the SAME sequence, but the moving velocity buffer is published. `bResetTaaHistory` restarts
	// the history so the two runs are independent.
	std::vector<float> Seeded;
	const bool bSeed = W1B3Converge(Harness, FVec3{ 0.5f, 0.5f, 0.5f }, Depth, FVec2{ 0.0f, 0.0f }, 4u,
		Seeded);
	bOk = bSeed && bUploaded && Harness.UploadScene(Checker, DepthPixels) && bOk;
	bOk = Harness.RunFrame(W1B3MakeFrame(Harness, Inv, ViewProj, FVec2{ 0.0f, 0.0f },
			 FVec2{ 0.0f, 0.0f }, false, VelocityTexture))
		&& bOk;
	std::vector<float> With;
	bOk = Harness.ReadTaa(With) && bOk;
	const float Current  = (((20u + 32u) & 1u) == 0u) ? 1.0f : 0.0f;
	const float WithError = std::fabs(Harness.Sample(With, 20u, 32u) - Current);
	// How far each run sits from the CURRENT frame: the whole point of the velocity buffer is that the
	// second run follows the current frame far more closely than the first, which keeps the 0.5 history.
	const float WithoutDistanceToCurrent = std::fabs(Harness.Sample(Without, 20u, 32u) - Current);

	std::printf("[W1B.3] velocity buffer: no-velocity |resolved - 0.5| = %.4f (|resolved - current| = "
				"%.4f), with-velocity |resolved - current| = %.4f (current %.1f)\n",
		static_cast<double>(WithoutError), static_cast<double>(WithoutDistanceToCurrent),
		static_cast<double>(WithError), static_cast<double>(Current));

	Expect(bOk, "W1B.3: HARD: both velocity-buffer runs completed on the real device");
	Expect(WithoutError < 0.10f,
		"W1B.3: HARD: without a velocity buffer a static camera keeps the 0.5 history (the static "
		"reprojection says zero motion)");
	Expect(WithError < 0.20f,
		"W1B.3: HARD: a published 24-pixel velocity collapses the history weight (0.27) so the CURRENT "
		"frame dominates -- the dynamic velocity buffer really takes priority over the static reprojection");
	Expect(WithoutDistanceToCurrent > 0.40f && (WithoutDistanceToCurrent - WithError) > 0.25f,
		"W1B.3: HARD: the two runs resolve that pixel very differently (the history dominates one and the "
		"current frame the other), which is only possible if the velocity buffer was consumed");

	Harness.RHI->DestroyTexture(VelocityTexture);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The suite entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The GPU half: installs `Platform` / `RHI` / `Render` / `PostProcess`, creates a REAL headless
///        Vulkan device and runs the whole TAA closed loop on it.
inline void RunWave1BTaaGpuSuite()
{
	std::printf("[W1B.3] GPU half: booting a headless Vulkan device\n");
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
		"W1B.3: Paths + Config + Log + Platform + RHI + Render + PostProcess installed as one batch");
	if (!Modules.IsInstalled("RHI") || !Modules.IsInstalled("Render") || !Modules.IsInstalled("PostProcess"))
	{
		Modules.UninstallAll();
		return;
	}

	Maho::IPlatform* const Platform = Maho::GetPlatform();
	IRHI* const            RHI      = Maho::GetRHI();
	IRenderService* const  Render   = Maho::GetRenderService();
	IPostProcessService* const Post = Maho::GetPostProcess();
	Expect(Platform != nullptr && RHI != nullptr && Render != nullptr && Post != nullptr,
		"W1B.3: Platform / RHI / RenderService / PostProcess resolved across the DLL boundaries");
	if (Platform == nullptr || RHI == nullptr || Render == nullptr || Post == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// A HEADLESS window: no OS window, no swapchain, no present -- exactly the `--headless` matrix.
	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W1B.3 TAA GPU probe";
	WindowDesc.Width     = 128;
	WindowDesc.Height    = 128;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc), "W1B.3: the headless platform window was created");

	Maho::FWorkerPool Pool(2);
	const std::size_t FramesInFlight = 2;
	Expect(RHI->InitializeForPlatform(FramesInFlight, Pool.GetParallelSlotCount()),
		"W1B.3: IRHI::InitializeForPlatform created a real headless Vulkan device");
	Expect(RHI->IsInitialized() && RHI->IsHeadless(),
		"W1B.3: the device reports initialized and HEADLESS");
	Expect(Render->Initialize(Pool, FramesInFlight),
		"W1B.3: IRenderService initialized (the GLSL -> SPIR-V bridge is live)");

	const std::uint64_t ValidationBefore = RHI->GetValidationErrorCount();
	const std::uint64_t WarningsBefore   = RHI->GetValidationWarningCount();

	// ── The post-process chain: TAA on, every other stage neutralised ─────────────────────────────
	//
	// The test grades the TAA history buffer directly (an exact `R16G16B16A16_SFloat` readback), so the
	// tone curve / bloom / dither / FXAA are all switched OFF: what is measured is the resolve, not the
	// grade, and `DitherStrength == 0` keeps a +/-1 LSB noise out of the numbers.
	FPostProcessConfig Config;
	Config.InitialWidth              = KW1B3Extent;
	Config.InitialHeight             = KW1B3Extent;
	Config.Params.bEnableBloom       = false;
	Config.Params.bAutoExposure      = false;
	Config.Params.ManualEV100        = 0.0f;
	Config.Params.ExposureCompensation = 1.0f;
	Config.Params.ToneMapper         = Maho::EToneMapperType::ReinhardExtended;
	Config.Params.WhitePoint         = 4.0f;
	Config.Params.Contrast           = 1.0f;
	Config.Params.Saturation         = 1.0f;
	Config.Params.WhiteBalanceKelvin = 6500.0f;
	Config.Params.WhiteBalanceTint   = 0.0f;
	Config.Params.VignetteIntensity  = 0.0f;
	Config.Params.DitherStrength     = 0.0f;
	Config.Params.bEnableFxaa        = false;
	Config.Params.AntiAliasingType   = EAntiAliasingType::Taa;
	Config.Params.Taa                = FTaaParams{};

	Expect(Post->Initialize(Config),
		"W1B.3: HARD: PostProcess::Initialize created the Bloom pyramid, the histogram AND the two "
		"R16G16B16A16_SFloat TAA history targets (which also means the TAA kernel COMPILED)");
	Expect(Post->IsInitialized(), "W1B.3: the post-process service reports initialized");

	FW1B3GpuHarness Harness;
	Expect(Harness.Create(*RHI, *Post),
		"W1B.3: the GPU fixture textures / buffers were created (scene, depth, LDR, readback)");

	if (Harness.bOk)
	{
		TestW1BTaaGpuConvergence(Harness);
		TestW1BTaaGpuAntiAliasing(Harness);
		TestW1BTaaGpuReprojection(Harness);
		TestW1BTaaGpuGhostAndReset(Harness);
		TestW1BTaaGpuDisocclusion(Harness);
		TestW1BTaaGpuVelocityBuffer(Harness);
	}

	Harness.Destroy();
	Post->Shutdown();
	Render->Shutdown();
	RHI->WaitIdle();

	// ── M. Zero validation errors / warnings for the whole device lifetime ────────────────────────
	const std::uint64_t Errors   = RHI->GetValidationErrorCount() - ValidationBefore;
	const std::uint64_t Warnings = RHI->GetValidationWarningCount() - WarningsBefore;
	std::printf("[W1B.3] Vulkan validation: %llu errors, %llu warnings over the whole TAA closed loop\n",
		static_cast<unsigned long long>(Errors), static_cast<unsigned long long>(Warnings));
	Expect(Errors == 0u,
		"W1B.3: HARD: 0 Vulkan Validation ERRORS across the whole multi-frame TAA closed loop");
	Expect(Warnings == 0u,
		"W1B.3: HARD: 0 Vulkan Validation WARNINGS across the whole multi-frame TAA closed loop");

	RHI->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetPostProcess() == nullptr,
		"W1B.3: every service was withdrawn on uninstall (no dangling pointer across the next suite)");
}

/// @brief The suite entry point the host calls once.
inline void RunWave1BTaaTests()
{
	std::printf("[W1B.3] TAA suite starting (previous checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 1: the CPU reference half, with NO device at all ─────────────────────────────────────
	TestW1BTaaContract();
	TestW1BTaaHalton();
	TestW1BTaaProjectionJitter();

	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);
		const std::array<std::string_view, 1> Batch{ "PostProcess" };
		Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("PostProcess"),
			"W1B.3: PostProcess.dll installed STANDALONE (the whole TAA CPU reference needs no device)");
		IPostProcessService* const Post = Maho::GetPostProcess();
		Expect(Post != nullptr,
			"W1B.3: GetPostProcess() resolved the appended TAA contract across the DLL boundary");
		if (Post != nullptr)
		{
			Expect(!Post->IsInitialized(),
				"W1B.3: with no device the service reports uninitialized (a cook process can still grade "
				"the whole TAA math)");
			TestW1BTaaColourMath(*Post);
			TestW1BTaaReprojection(*Post);
			TestW1BTaaHistoryWeight(*Post);
			Expect(!Post->GetTaaColorTexture().IsValid(),
				"W1B.3: no TAA history texture exists before the GPU half ran");
		}
		Modules.UninstallAll();
		Expect(Maho::GetPostProcess() == nullptr,
			"W1B.3: UninstallAll unloaded PostProcess.dll and withdrew the service");
	}

	std::printf("[W1B.3] CPU reference half done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 2: the real headless Vulkan device ───────────────────────────────────────────────────
	RunWave1BTaaGpuSuite();

	std::printf("[W1B.3] TAA suite finished (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave1B

