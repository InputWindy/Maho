/// @file
/// @brief ACCEPTANCE SUITE for Task W2B.2 -- the volumetric-fog THREE-PIECE in
///        `Plugins/WorldFX/Atmosphere`: temporal reprojection (dual `80x45x64` ping-pong
///        history + `PrevViewProj` reprojection + 3x3 neighbourhood clamp + Halton Z jitter), local
///        point / spot light injection (up to 64 lights through the `binding = 12` SSBO, inverse-square
///        window + HG phase) and the 3x3x1 spatial filter that runs before the Beer-Lambert integration.
///
/// Contract of this header (identical to `Wave2A_VsmTests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2BVolumetricFogTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`: nothing is stubbed).
///   3. The oracles are INDEPENDENT: the half-float codec below is written here rather than borrowed,
///      the reprojection is graded against a hand-written `(uv, slice)` reconstruction, the inverse-square
///      law is graded against the analytic `1/d^2` ratio, the HG phase against its spherical integral, and
///      the noise metric is a total-variation walk this header owns.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the appended ABI: the frozen 608-byte `FAtmosphereGpuFrame` did NOT grow, the new 112-byte volume
///      block and the 64-byte light element are std140 / std430 clean, and every new frame field defaults
///      to "the pre-Wave-2B.2 behaviour";
///   B. the Halton(2) Z jitter: determinism, the half-open `(-0.5, +0.5)` range, the exact 64-frame
///      stratification (64 distinct phases on the analytic grid, worst gap 1/64 of a slice) and its
///      near-zero mean, plus the service / free-function agreement;
///   C. the Froxel reprojection: a static camera maps every voxel onto itself EXACTLY (uv to 1e-5, slice
///      coordinate to 1e-3 against the forward-axis oracle), a 9 m pan reprojects the light's voxel onto
///      the column that saw it BEFORE the pan, and a behind-the-camera / off-screen view answers INVALID;
///   D. the local light: the closed-form window `(1-(d/R)^4)^2/d^2` at 157 radii, the exact zero at
///      `d == R`, the `1/d^2` quarter law, the cone mask's three zones (linear in the COSINE), the HG
///      spherical integral, and the linearity in intensity / projection weight;
///   E. the deterministic CPU chain: `EvaluateLocalLightCpu` peaks at the light's own voxel and falls off
///      monotonically outwards, and the SSBO packing puts `cos(outer)` / `cos(inner)` in the right rows;
///   F. GPU, on a REAL headless Vulkan device: the multi-frame Froxel chain runs, a 3 m point light is
///      >3x the no-light baseline at its own voxel (measured 13x), the five slabs around it are lit
///      EXACTLY where the CPU oracle says they are, its peak column matches the oracle within 2 texels, a
///      column 15 m away is untouched to 0.000%, and 70 lights are clamped to 64 without an error;
///   G. GPU: the temporal resolve -- the 3x3 clamp refuses a bright history (0.1% of the light survives the
///      frame AFTER it is switched off), the blend weight keeps `1 - w` of a newly added light (measured
///      0.1060 against the 0.10 a 0.9 weight predicts), and a reset adopts the current frame verbatim;
///   H. GPU: the reprojection under a 9 m camera pan keeps materially MORE of the light than the SAME pan
///      with a current-frame `PrevViewProj` (the identity lookup a missing reprojection degrades to) and
///      leaves NO ghost at the old column -- a measured control, not an assumed one;
///   I. GPU: the Halton Z jitter really moves the per-voxel depth sample (the raw scatter differs between
///      two frame phases) without changing the total energy;
///   J. GPU: the 3x3x1 spatial filter spreads the peak into its neighbours, lowers the total variation and
///      is an exact identity at `SpatialFilterStrength == 0`;
///   K. 0 Vulkan Validation errors / warnings for the whole device lifetime.
///
/// Every GPU metric is measured against a NO-LIGHT BASELINE volume rendered at the same camera, because a
/// Froxel column sum is roughly half height-fog + sun: a raw ratio would grade the medium, not the light.
#pragma once

#include <Atmosphere/IAtmosphere.h>
#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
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

namespace MahoSandboxWave2B
{

using Maho::ERHIFormat;
using Maho::ERHITextureState;
using Maho::ERHITextureUsage;
using Maho::FAtmosphereConfig;
using Maho::FAtmosphereFrameDesc;
using Maho::FAtmosphereGpuFrame;
using Maho::FAtmosphereLocalLightDesc;
using Maho::FAtmosphereLocalLightGpu;
using Maho::FAtmosphereLocalLightSample;
using Maho::FAtmosphereStats;
using Maho::FAtmosphereVolumeGpuParams;
using Maho::FFroxelFogConfig;
using Maho::FFroxelReprojection;
using Maho::FMat4;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;
using Maho::IAtmosphereService;
using Maho::IRHI;
using Maho::IRHICommandList;
using Maho::IRenderService;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The harness primitives (independent of the plugin under test)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The Froxel grid every GPU test uses: the SHIPPING `80 x 45 x 64`, not a toy grid.
inline constexpr std::uint32_t KW2B2GridWidth  = Maho::KAtmosphereFroxelWidth;
inline constexpr std::uint32_t KW2B2GridHeight = Maho::KAtmosphereFroxelHeight;
inline constexpr std::uint32_t KW2B2GridDepth  = Maho::KAtmosphereFroxelDepth;

/// @brief The vertical field of view the fixture camera uses (`60` degrees).
inline constexpr float KW2B2FovYRad = 1.0471975512f;

[[nodiscard]] inline bool W2B2Near(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW2B2Rng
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
/// Written here on purpose: every Froxel volume is `R16G16B16A16_SFloat`, so a readback is half floats and
/// a shared codec with the engine would let one conversion bug hide in both halves of a comparison.
[[nodiscard]] inline std::uint16_t W2B2EncodeHalf(float Value) noexcept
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
[[nodiscard]] inline float W2B2DecodeHalf(std::uint16_t Bits) noexcept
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

/// @brief Rec.709 luminance of a linear RGB triple (the only scalar a volume metric needs).
[[nodiscard]] inline float W2B2Luminance(const FVec4& Value) noexcept
{
	return (0.2126f * Value.X) + (0.7152f * Value.Y) + (0.0722f * Value.Z);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The fixture camera and frame builder (shared by the CPU and GPU halves)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A camera 2 m above the ground, looking down -Z, that the fixture slides along +X.
///
/// The 2 m altitude is load bearing: it makes a horizontal view ray cut the exponential height fog at a
/// non-zero height, so the Halton Z jitter (which moves the sample along the ray) really changes the
/// density a voxel sees. A camera at y = 0 on a perfectly horizontal axis would hide that.
struct FW2B2Camera
{
	float  EyeX = 0.0f;
	FVec3  Eye{ 0.0f, 2.0f, 0.0f };
	FVec3  Right{ 1.0f, 0.0f, 0.0f };
	FVec3  Up{ 0.0f, 1.0f, 0.0f };
	FVec3  Forward{ 0.0f, 0.0f, -1.0f };
	float  TanHalfFovX = 1.0f;
	float  TanHalfFovY = 1.0f;
	FMat4  ViewProj{};

	void Build(float InEyeX) noexcept
	{
		EyeX     = InEyeX;
		Eye      = FVec3{ InEyeX, 2.0f, 0.0f };
		Forward  = FVec3{ 0.0f, 0.0f, -1.0f };
		Right    = FVec3{ 1.0f, 0.0f, 0.0f };
		Up       = FVec3{ 0.0f, 1.0f, 0.0f };
		TanHalfFovY = std::tan(0.5f * KW2B2FovYRad);
		TanHalfFovX = TanHalfFovY * (static_cast<float>(KW2B2GridWidth)
			/ static_cast<float>(KW2B2GridHeight));
		const FMat4 Projection = FMat4::Perspective(KW2B2FovYRad,
			static_cast<float>(KW2B2GridWidth) / static_cast<float>(KW2B2GridHeight), 0.5f, 2000.0f);
		const FMat4 View = FMat4::LookAt(Eye, Eye + Forward, Up);
		ViewProj = Projection * View;
	}
};

/// @brief The solid volume a readback lands in, with the four metrics the assertions use.
struct FW2B2Volume
{
	std::uint32_t            Width  = 0;
	std::uint32_t            Height = 0;
	std::uint32_t            Depth  = 0;
	std::vector<Maho::FVec4> Voxels;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return Width > 0u && Height > 0u && Depth > 0u
			&& Voxels.size() == static_cast<std::size_t>(Width) * Height * Depth;
	}

	[[nodiscard]] std::size_t Index(std::uint32_t X, std::uint32_t Y, std::uint32_t Z) const noexcept
	{
		return ((static_cast<std::size_t>(Z) * Height) + Y) * Width + X;
	}

	[[nodiscard]] const Maho::FVec4& At(std::uint32_t X, std::uint32_t Y, std::uint32_t Z) const noexcept
	{
		static const Maho::FVec4 Empty{};
		if (!IsValid() || X >= Width || Y >= Height || Z >= Depth)
		{
			return Empty;
		}
		return Voxels[Index(X, Y, Z)];
	}

	[[nodiscard]] float LuminanceAt(std::uint32_t X, std::uint32_t Y, std::uint32_t Z) const noexcept
	{
		return W2B2Luminance(At(X, Y, Z));
	}

	/// @brief The summed luminance of column `(X, Y)` over every depth slice.
	[[nodiscard]] float ColumnSum(std::uint32_t X, std::uint32_t Y) const noexcept
	{
		float Sum = 0.0f;
		for (std::uint32_t Z = 0; Z < Depth; ++Z)
		{
			Sum += LuminanceAt(X, Y, Z);
		}
		return Sum;
	}

	/// @brief The brightest voxel of column `(X, Y)` (and its index in `OutZ`).
	[[nodiscard]] float ColumnMax(std::uint32_t X, std::uint32_t Y, std::uint32_t& OutZ) const noexcept
	{
		float         Best = -1.0f;
		OutZ = 0u;
		for (std::uint32_t Z = 0; Z < Depth; ++Z)
		{
			const float Value = LuminanceAt(X, Y, Z);
			if (Value > Best)
			{
				Best = Value;
				OutZ = Z;
			}
		}
		return Best;
	}

	/// @brief The brightest column of the whole volume (the light's screen position, measured).
	[[nodiscard]] float PeakColumn(std::uint32_t& OutX, std::uint32_t& OutY,
		std::uint32_t& OutZ) const noexcept
	{
		float Best = -1.0f;
		OutX = 0u;
		OutY = 0u;
		OutZ = 0u;
		for (std::uint32_t Y = 0; Y < Height; ++Y)
		{
			for (std::uint32_t X = 0; X < Width; ++X)
			{
				std::uint32_t Z = 0u;
				const float   Value = ColumnMax(X, Y, Z);
				if (Value > Best)
				{
					Best = Value;
					OutX = X;
					OutY = Y;
					OutZ = Z;
				}
			}
		}
		return Best;
	}

	/// @brief Total variation over one depth slab: the "how noisy is this volume" number.
	///
	/// `sum |v - mean(4 x/y neighbours)|` over the interior. A 3x3x1 mean MUST lower it; that is the
	/// spatial filter's entire purpose, stated as one number.
	[[nodiscard]] float TotalVariation(std::uint32_t FirstZ, std::uint32_t LastZ) const noexcept
	{
		double Sum = 0.0;
		if (!IsValid() || Width < 3u || Height < 3u)
		{
			return 0.0f;
		}
		for (std::uint32_t Z = FirstZ; Z < (std::min)(LastZ, Depth); ++Z)
		{
			for (std::uint32_t Y = 1u; Y + 1u < Height; ++Y)
			{
				for (std::uint32_t X = 1u; X + 1u < Width; ++X)
				{
					const float Centre = LuminanceAt(X, Y, Z);
					const float Mean = 0.25f * (LuminanceAt(X - 1u, Y, Z) + LuminanceAt(X + 1u, Y, Z)
						+ LuminanceAt(X, Y - 1u, Z) + LuminanceAt(X, Y + 1u, Z));
					Sum += static_cast<double>(std::fabs(Centre - Mean));
				}
			}
		}
		return static_cast<float>(Sum);
	}
};

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The appended-contract audit (no device)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2B2Contract()
{
	// A.1 -- the FROZEN blocks did NOT grow. `FAtmosphereGpuFrame` is a 608-byte ABI every pre-existing
	// consumer copies verbatim (the sandbox pins it), and `FAtmosphereLutUniforms` is seven vec4 rows. The
	// three-piece therefore lives in its OWN block, which is what the two new sizes below pin.
	static_assert(sizeof(Maho::FAtmosphereGpuFrame) == 608,
		"W2B.2 must NOT grow the frozen 608-byte atmosphere frame block");
	static_assert(sizeof(Maho::FAtmosphereLutUniforms) == 112, "the LUT block stays seven vec4 rows");
	static_assert(sizeof(FAtmosphereVolumeGpuParams) == 112,
		"the volume block is mat4 + three vec4 rows");
	static_assert(offsetof(FAtmosphereVolumeGpuParams, TemporalParams) == 64,
		"the temporal row follows the 64-byte matrix exactly as the GLSL block declares it");
	static_assert(sizeof(FAtmosphereLocalLightGpu) == 64,
		"one light is four vec4 rows, i.e. the std430 array stride the SSBO declares");
	static_assert(offsetof(FAtmosphereLocalLightGpu, ConeParams) == 48,
		"the cone row is the fourth 16-byte row");

	Expect(sizeof(FAtmosphereGpuFrame) == 608u,
		"W2B.2: HARD: the frozen 608-byte `FAtmosphereGpuFrame` did NOT grow (every pre-existing consumer "
		"still copies the same block)");
	Expect(sizeof(FAtmosphereVolumeGpuParams) == 112u,
		"W2B.2: the new volume block is 112 bytes (mat4 + 3 vec4: std140 clean, its own binding)");
	Expect(sizeof(FAtmosphereLocalLightGpu) == 64u,
		"W2B.2: one local light is 64 bytes (four vec4 rows)");

	// A.2 -- the light table's capacity is the SSBO's, and it is 64.
	Expect(Maho::KAtmosphereMaxLocalLights == 64u,
		"W2B.2: KAtmosphereMaxLocalLights is 64 (the 64 * 64 == 4096 byte SSBO at `binding = 12`)");

	// A.3 -- a default frame descriptor is EXACTLY the pre-Wave-2B.2 behaviour: no history, no lights,
	// no filter override. This is what makes the addition 100% additive.
	{
		const FAtmosphereFrameDesc Defaults;
		Expect(W2B2Near(Defaults.TemporalBlendWeight, 0.9, 1.0e-6),
			"W2B.2: HARD: the default TemporalBlendWeight is 0.9 (a ~10-frame window)");
		Expect(!Defaults.bEnableTemporalReprojection && !Defaults.bResetVolumetricFogHistory,
			"W2B.2: a default frame runs NO temporal resolve and NO reset (an old caller keeps its volume)");
		Expect(Defaults.FrameIndex == 0u, "W2B.2: the default FrameIndex is 0");
		Expect(W2B2Near(Defaults.SpatialFilterStrength, 1.0, 1.0e-6),
			"W2B.2: the spatial filter defaults to its full 3x3x1 mean");
		Expect(Defaults.LocalLights.empty(),
			"W2B.2: a default frame supplies NO local lights (the span is empty, never a dangling one)");
		bool bIdentity = true;
		for (int Index = 0; Index < 16; ++Index)
		{
			const float Expected = ((Index % 5) == 0) ? 1.0f : 0.0f;
			bIdentity = bIdentity && (Defaults.PrevViewProj.M[Index] == Expected);
		}
		Expect(bIdentity,
			"W2B.2: the appended PrevViewProj defaults to the identity, i.e. \"use the module's own last "
			"frame\", which is what a single-view renderer wants");
	}

	// A.4 -- the light descriptor's defaults are the documented ones.
	{
		const FAtmosphereLocalLightDesc Light;
		Expect(W2B2Near(Light.Radius, 10.0, 1.0e-6) && W2B2Near(Light.Intensity, 1.0, 1.0e-6)
				&& W2B2Near(Light.ProjectionWeight, 1.0, 1.0e-6) && !Light.bSpotLight,
			"W2B.2: a default local light is a 10 m omnidirectional point light at unit intensity");
		Expect(Light.InnerConeAngleRad < Light.OuterConeAngleRad,
			"W2B.2: the default inner cone is inside the outer one (a spot is never inverted)");
	}

	// A.5 -- the half-float codec the readback fixtures use round-trips where it must be exact.
	Expect(W2B2DecodeHalf(W2B2EncodeHalf(0.5f)) == 0.5f
			&& W2B2DecodeHalf(W2B2EncodeHalf(0.25f)) == 0.25f
			&& W2B2DecodeHalf(W2B2EncodeHalf(1.0f)) == 1.0f
			&& W2B2Near(W2B2DecodeHalf(W2B2EncodeHalf(0.1f)), 0.1, 3.0e-4),
		"W2B.2: the test's binary32 <-> binary16 codec is exact at 0.5 / 0.25 / 1.0 and within 3e-4 at 0.1");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B..E. The CPU reference half (no device)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW2B2HaltonZJitter(const IAtmosphereService& Atmo)
{
	// B.1 -- determinism + the half-open range `(-0.5, +0.5)`.
	bool  bDeterministic = true;
	bool  bInRange       = true;
	for (std::uint32_t Frame = 0; Frame < 4096u; ++Frame)
	{
		const float First  = Atmo.ComputeHaltonZJitterCpu(Frame);
		const float Second = Maho::AtmosphereHaltonZJitterCpu(Frame);
		bDeterministic = bDeterministic && First == Second;
		bInRange = bInRange && (First > -0.5f) && (First < 0.5f);
	}
	Expect(bDeterministic,
		"W2B.2: HARD: the service's Halton Z jitter and the public free function are BIT-identical over "
		"4096 frames (there is exactly one implementation)");
	Expect(bInRange,
		"W2B.2: HARD: every jitter is inside the half-open interval (-0.5, +0.5) slice units (it can never "
		"leave its own voxel)");

	// B.2 -- the exact 64-frame stratification. The radical inverse of `1..64` in base 2 (shifted by the
	// `+1` the GLSL applies) is `1/128` plus EVERY even multiple of `1/128` up to `126/128`: 64 distinct
	// sub-slice positions in 64 frames, so the worst gap is `1/64` of a slice. That is the property the
	// temporal accumulation needs and white noise would lack.
	{
		std::array<float, 64> Samples{};
		for (std::uint32_t Frame = 0; Frame < 64u; ++Frame)
		{
			Samples[Frame] = Atmo.ComputeHaltonZJitterCpu(Frame);
		}
		std::array<float, 64> Sorted = Samples;
		std::sort(Sorted.begin(), Sorted.end());
		float WorstGrid  = 0.0f;
		float Mean       = 0.0f;
		float MinValue   = 1.0f;
		float MaxValue   = -1.0f;
		float WorstGap   = 0.0f;
		std::uint32_t Distinct = 1u;
		for (std::uint32_t Index = 0; Index < 64u; ++Index)
		{
			// The set is `{1/128} U {2k/128 : k = 1..63}`: the odd index 64 (`1000000b`) lands on `1/128`
			// and every other frame fills an even slot, so the grid is the 128ths with the even slots dense.
			const float Expected = (((Index == 0u) ? 1.0f : (2.0f * static_cast<float>(Index))) / 128.0f)
				- 0.5f;
			WorstGrid = (std::max)(WorstGrid, std::fabs(Sorted[Index] - Expected));
			Mean += Samples[Index];
			MinValue = (std::min)(MinValue, Samples[Index]);
			MaxValue = (std::max)(MaxValue, Samples[Index]);
			if (Index > 0u)
			{
				WorstGap = (std::max)(WorstGap, Sorted[Index] - Sorted[Index - 1u]);
				if (Sorted[Index] != Sorted[Index - 1u])
				{
					++Distinct;
				}
			}
		}
		Mean /= 64.0f;
		std::printf("[W2B.2] halton-z: 64-frame grid error %.6f, mean %.5f, range [%.4f, %.4f], %u "
					"distinct positions, worst gap %.5f\n",
			static_cast<double>(WorstGrid), static_cast<double>(Mean), static_cast<double>(MinValue),
			static_cast<double>(MaxValue), Distinct, static_cast<double>(WorstGap));
		Expect(WorstGrid < 1.0e-5f,
			"W2B.2: HARD: the 64 values a 64-frame window produces sit EXACTLY on the analytic Halton grid "
			"(`1/128` plus every even 128th) -- a perfect one-dimensional stratification");
		Expect(Distinct == 64u,
			"W2B.2: HARD: all 64 sub-slice positions in a 64-frame window are DISTINCT (a duplicated phase "
			"would silently halve the temporal stratification)");
		Expect(WorstGap < 0.02f,
			"W2B.2: HARD: the largest gap between consecutive phases is under 1/64 of a slice (the sequence "
			"is low-discrepancy, not merely random)");
		Expect(std::fabs(Mean) < 0.02f,
			"W2B.2: the 64-frame mean jitter is within 0.02 slices of zero (the sequence is unbiased, so the "
			"accumulated volume cannot drift)");
	}

	// B.3 -- consecutive frames differ: a constant would make the jitter decorative.
	{
		bool bMoves = true;
		for (std::uint32_t Frame = 0; Frame + 1u < 64u; ++Frame)
		{
			bMoves = bMoves && (Atmo.ComputeHaltonZJitterCpu(Frame)
				!= Atmo.ComputeHaltonZJitterCpu(Frame + 1u));
		}
		Expect(bMoves, "W2B.2: HARD: every consecutive pair of frames samples a DIFFERENT sub-slice position");
		Expect(Atmo.ComputeHaltonZJitterCpu(0u) == 0.0f,
			"W2B.2: HARD: frame 0 jitters by EXACTLY zero, i.e. it samples the slice MIDPOINT -- so the very "
			"first frame of a sequence is the un-jittered reference the accumulation starts from");
		Expect(Atmo.ComputeHaltonZJitterCpu(1u) == -0.25f,
			"W2B.2: frame 1 samples the quarter point (the radical inverse of 2 in base 2 is 1/4)");
	}
}

inline void TestW2B2Reprojection(const IAtmosphereService& Atmo)
{
	FW2B2Camera      Camera;
	FFroxelFogConfig Config;
	FAtmosphereFrameDesc Frame;

	Camera.Build(0.0f);
	Frame.ViewProj       = Camera.ViewProj;
	Frame.CameraPosition = Camera.Eye;
	Frame.CameraRight    = Camera.Right;
	Frame.CameraUp       = Camera.Up;
	Frame.CameraForward  = Camera.Forward;
	Frame.TanHalfFovX    = Camera.TanHalfFovX;
	Frame.TanHalfFovY    = Camera.TanHalfFovY;
	Frame.NearZ          = 0.5f;
	Frame.FarZ           = 2000.0f;
	Frame.SunDirection   = FVec3{ 0.0f, 1.0f, 0.0f };
	Frame.PrevViewProj   = Camera.ViewProj;
	Frame.MieAnisotropyG = 0.8f;

	// C.1 -- a STATIC camera maps every voxel onto ITSELF, exactly. The uv is `(i + 0.5) / Size` on both
	// axes, and the slice coordinate is the one the voxel's FORWARD-AXIS distance implies (a perspective
	// projection makes `clip.w` the along-forward distance, so an off-axis voxel is legitimately nearer in
	// `z` than its ray length). Both halves are graded against closed-form oracles.
	{
		float WorstUv       = 0.0f;
		float WorstSlice    = 0.0f;
		float WorstAxisSlice = 0.0f;
		bool  bAllValid     = true;
		const float Ratio = Config.FarMeters / Config.NearMeters;
		for (std::uint32_t Z = 0; Z < KW2B2GridDepth; Z += 7u)
		{
			for (std::uint32_t Y = 0; Y < KW2B2GridHeight; Y += 4u)
			{
				for (std::uint32_t X = 0; X < KW2B2GridWidth; X += 5u)
				{
					const FFroxelReprojection Result = Atmo.ComputeFroxelReprojectionCpu(Frame, Config, X, Y,
						Z);
					bAllValid = bAllValid && Result.bValid;
					const float ExpectedUv = (static_cast<float>(X) + 0.5f)
						/ static_cast<float>(KW2B2GridWidth);
					const float ExpectedV  = (static_cast<float>(Y) + 0.5f)
						/ static_cast<float>(KW2B2GridHeight);
					WorstUv = (std::max)(WorstUv, std::fabs(Result.HistoryUv.X - ExpectedUv));
					WorstUv = (std::max)(WorstUv, std::fabs(Result.HistoryUv.Y - ExpectedV));

					// Oracle: the along-forward distance of the voxel's world position, run through the
					// published exponential slice mapping by hand.
					const float Forward = (Result.WorldPosition - Camera.Eye).Dot(Camera.Forward);
					const float ExpectedSlice = std::log((std::max)(Forward, Config.NearMeters)
						/ Config.NearMeters) / std::log(Ratio)
						* static_cast<float>(KW2B2GridDepth);
					WorstSlice = (std::max)(WorstSlice, std::fabs(Result.HistorySliceCoordinate
						- ExpectedSlice));

					// On the optical axis (the centre column) the ray IS the forward axis, so the slice is
					// the geometric one: `z + 0.5`.
					if (X == KW2B2GridWidth / 2u && Y == KW2B2GridHeight / 2u)
					{
						WorstAxisSlice = (std::max)(WorstAxisSlice, std::fabs(
							Result.HistorySliceCoordinate - (static_cast<float>(Z) + 0.5f)));
					}
				}
			}
		}
		std::printf("[W2B.2] reprojection (static): worst uv error %.3e, worst slice error %.4f, "
					"axis slice error %.4f\n",
			static_cast<double>(WorstUv), static_cast<double>(WorstSlice),
			static_cast<double>(WorstAxisSlice));
		Expect(bAllValid, "W2B.2: every in-frustum voxel reprojects VALID at a static camera");
		Expect(WorstUv < 1.0e-5f,
			"W2B.2: HARD: a static camera reprojects each voxel onto its own texel centre within 1e-5 (the "
			"ndc <-> uv conversion and its sign are correct)");
		Expect(WorstSlice < 1.0e-3f,
			"W2B.2: HARD: the history slice coordinate equals the one the forward-axis distance implies "
			"(the `w == along-forward distance` identity and the exponential mapping both hold)");
		Expect(WorstAxisSlice < 0.05f,
			"W2B.2: HARD: on the optical axis the slice coordinate is `z + 0.5` within 0.05 slices, i.e. the "
			"history samples the very slab the voxel belongs to");
	}

	// C.2 -- a +X camera pan: the voxel that NOW sees a world point must reproject onto the column that saw
	// the SAME point before the pan. That is the entire contract of a reprojection, and it is graded against
	// the CPU's own light-peak search rather than a hand-counted texel.
	{
		FW2B2Camera Moved;
		Moved.Build(9.0f);

		FAtmosphereLocalLightDesc Light;
		Light.Position  = FVec3{ 0.0f, 0.0f, -20.0f };
		Light.Radius    = 3.0f;
		Light.Color     = FVec3{ 60.0f, 40.0f, 15.0f };
		Light.Intensity = 1.0f;

		FAtmosphereFrameDesc PanFrame = Frame;
		PanFrame.ViewProj       = Moved.ViewProj;
		PanFrame.CameraPosition = Moved.Eye;
		PanFrame.CameraRight    = Moved.Right;
		PanFrame.CameraUp       = Moved.Up;
		PanFrame.CameraForward  = Moved.Forward;
		PanFrame.TanHalfFovX    = Moved.TanHalfFovX;
		PanFrame.TanHalfFovY    = Moved.TanHalfFovY;
		PanFrame.PrevViewProj   = Camera.ViewProj; // the PREVIOUS camera

		std::uint32_t OldX = 0u;
		std::uint32_t OldY = 0u;
		std::uint32_t OldZ = 0u;
		std::uint32_t NewX = 0u;
		std::uint32_t NewY = 0u;
		std::uint32_t NewZ = 0u;
		float OldPeak = -1.0f;
		float NewPeak = -1.0f;
		for (std::uint32_t Z = 0; Z < KW2B2GridDepth; ++Z)
		{
			for (std::uint32_t Y = 0; Y < KW2B2GridHeight; ++Y)
			{
				for (std::uint32_t X = 0; X < KW2B2GridWidth; ++X)
				{
					const FFroxelReprojection Before = Atmo.ComputeFroxelReprojectionCpu(Frame, Config, X, Y,
						Z);
					const float OldValue = W2B2Luminance(FVec4{ Atmo.EvaluateLocalLightCpu(Light,
						Before.WorldPosition, Frame.CameraPosition, 0.8f).Inscattering, 1.0f });
					if (OldValue > OldPeak)
					{
						OldPeak = OldValue;
						OldX = X;
						OldY = Y;
						OldZ = Z;
					}
					const FFroxelReprojection After = Atmo.ComputeFroxelReprojectionCpu(PanFrame, Config, X, Y,
						Z);
					const float NewValue = W2B2Luminance(FVec4{ Atmo.EvaluateLocalLightCpu(Light,
						After.WorldPosition, PanFrame.CameraPosition, 0.8f).Inscattering, 1.0f });
					if (NewValue > NewPeak)
					{
						NewPeak = NewValue;
						NewX = X;
						NewY = Y;
						NewZ = Z;
					}
				}
			}
		}
		const FFroxelReprojection Reprojected = Atmo.ComputeFroxelReprojectionCpu(PanFrame, Config, NewX,
			NewY, NewZ);
		const float PrevColumn = Reprojected.HistoryUv.X * static_cast<float>(KW2B2GridWidth) - 0.5f;
		std::printf("[W2B.2] reprojection (9 m pan): the light's column moves %u -> %u; reprojecting the "
					"new peak lands on column %.2f (slice %.2f, valid %d)\n",
			OldX, NewX, static_cast<double>(PrevColumn),
			static_cast<double>(Reprojected.HistorySliceCoordinate), Reprojected.bValid ? 1 : 0);
		Expect(Reprojected.bValid, "W2B.2: the panned reprojection of the light's own voxel is valid");
		Expect(static_cast<int>(OldX) - static_cast<int>(NewX) >= 10
				|| static_cast<int>(NewX) - static_cast<int>(OldX) >= 10,
			"W2B.2: HARD: a 9 m pan moves the light's column by at least 10 texels (the fixture really "
			"exercises the reprojection instead of a sub-texel wobble)");
		Expect(std::fabs(PrevColumn - static_cast<float>(OldX)) < 3.0f,
			"W2B.2: HARD: reprojecting the voxel that now sees the light lands on the column that saw it "
			"BEFORE the pan (within 3 texels) -- the reprojection really follows the world point");
		Expect(std::fabs(Reprojected.HistorySliceCoordinate - static_cast<float>(NewZ)) < 3.0f,
			"W2B.2: the reprojected slice agrees with the light's slab (a 9 m lateral pan barely changes the "
			"view distance, so the history stays on the same slab)");

		// The world position the CPU reports must be the RAY the grid index implies, not a guess: rebuild it
		// independently and compare. This is the identity the whole reprojection rests on.
		const float NdcX = (2.0f * (static_cast<float>(NewX) + 0.5f)
			/ static_cast<float>(KW2B2GridWidth)) - 1.0f;
		const float NdcY = (2.0f * (static_cast<float>(NewY) + 0.5f)
			/ static_cast<float>(KW2B2GridHeight)) - 1.0f;
		const FVec3 Ray = (Moved.Forward + Moved.Right * (NdcX * Moved.TanHalfFovX)
			- Moved.Up * (NdcY * Moved.TanHalfFovY)).Normalized();
		const FVec3 Oracle = Moved.Eye + Ray * Reprojected.ViewDepth;
		std::printf("[W2B.2] reprojection oracle: |world - oracle| = %.3e\n",
			static_cast<double>((Reprojected.WorldPosition - Oracle).Length()));
		Expect((Reprojected.WorldPosition - Oracle).Length() < 1.0e-3f,
			"W2B.2: HARD: the reported world position equals the independently rebuilt view ray times the "
			"view depth (the voxel -> world mapping is not a re-derivation that could drift)");
	}

	// C.3 -- a reprojection that looks BEHIND the camera is INVALID (adopting the current frame is the only
	// safe answer; sampling a clamped border is how a camera cut ghosts).
	{
		const FW2B2Camera Reversed = []()
		{
			FW2B2Camera Result;
			Result.Build(0.0f);
			const FMat4 Projection = FMat4::Perspective(KW2B2FovYRad,
				static_cast<float>(KW2B2GridWidth) / static_cast<float>(KW2B2GridHeight), 0.5f, 2000.0f);
			const FMat4 View = FMat4::LookAt(Result.Eye, Result.Eye + FVec3{ 0.0f, 0.0f, 1.0f },
				Result.Up);
			Result.ViewProj = Projection * View;
			return Result;
		}();
		FAtmosphereFrameDesc Cut = Frame;
		Cut.PrevViewProj = Reversed.ViewProj;
		const FFroxelReprojection Behind = Atmo.ComputeFroxelReprojectionCpu(Cut, Config, 40u, 22u, 28u);
		Expect(!Behind.bValid,
			"W2B.2: HARD: a previous view that faces the OTHER way answers INVALID (a 180 degree camera cut "
			"adopts the current frame instead of sampling nonsense)");
	}

	// C.4 -- a reprojection that leaves the previous image is INVALID.
	{
		FW2B2Camera Far;
		Far.Build(400.0f);
		FAtmosphereFrameDesc Away = Frame;
		Away.PrevViewProj = Far.ViewProj;
		const FFroxelReprojection OffScreen = Atmo.ComputeFroxelReprojectionCpu(Away, Config, 40u, 22u, 28u);
		Expect(!OffScreen.bValid,
			"W2B.2: HARD: a 400 m pan pushes the voxel off the previous image, which answers INVALID (the "
			"uv bound is enforced, not clamped)");
	}

	// C.5 -- out-of-range voxel indices are CLAMPED, never read out of bounds.
	{
		const FFroxelReprojection High = Atmo.ComputeFroxelReprojectionCpu(Frame, Config, 1000u, 1000u,
			1000u);
		const FFroxelReprojection Edge = Atmo.ComputeFroxelReprojectionCpu(Frame, Config,
			KW2B2GridWidth - 1u, KW2B2GridHeight - 1u, KW2B2GridDepth - 1u);
		Expect(W2B2Near(High.HistoryUv.X, Edge.HistoryUv.X, 1.0e-6)
				&& W2B2Near(High.HistorySliceCoordinate, Edge.HistorySliceCoordinate, 1.0e-6),
			"W2B.2: an out-of-range voxel index clamps onto the last voxel (no out-of-bounds ray, no NaN)");
	}
}

inline void TestW2B2LocalLightMath(const IAtmosphereService& Atmo)
{
	FAtmosphereLocalLightDesc Light;
	Light.Position   = FVec3{ 0.0f, 0.0f, 0.0f };
	Light.Radius     = 8.0f;
	Light.Color      = FVec3{ 60.0f, 40.0f, 15.0f };
	Light.Intensity  = 2.0f;
	Light.bSpotLight = false;

	// D.1 -- the exact zero at `d == R` and beyond: the influence radius is a real bound, not a soft tail.
	Expect(Atmo.ComputeLocalLightAttenuationCpu(Light, FVec3{ 0.0f, 0.0f, 8.0f }) == 0.0f,
		"W2B.2: HARD: the window is EXACTLY zero at `d == Radius` (a light leaving its radius cannot pop)");
	Expect(Atmo.ComputeLocalLightAttenuationCpu(Light, FVec3{ 0.0f, 0.0f, 80.0f }) == 0.0f,
		"W2B.2: HARD: outside the influence radius the window is exactly zero (64 lights stay finite-range)");
	Expect(Atmo.ComputeLocalLightAttenuationCpu(Light, FVec3{ 0.0f, 0.0f, 0.01f }) > 0.0f,
		"W2B.2: at the light's own position the window is finite and positive (no 0/0)");

	// D.2 -- the INVERSE-SQUARE law, and the closed-form window as an independent oracle.
	//
	// `Window(d) = (1 - (d/R)^4)^2 / d^2` is graded against the expression written out HERE (not borrowed
	// from the plugin), over the whole radius; the `1/d^2` claim is then read off the low-`d` pair, where
	// the window's own factor `(1 - (d/R)^4)^2` is within 2e-3 of 1.
	{
		const auto Oracle = [](double Distance, double Radius)
		{
			const double Normalized = (Distance * Distance) / (Radius * Radius);
			const double Window = (std::max)(1.0 - (Normalized * Normalized), 0.0);
			return (Window * Window) / (std::max)(Distance * Distance, 1.0e-4);
		};
		// The error is normalised by the value at half the radius, NOT per sample: the window falls to
		// `~1e-13` at `d == R`, where a per-sample relative error is meaningless (a float rounding of the
		// distance would report 100% error on a value that is zero by construction).
		const double Scale = Oracle(0.5 * 8.0, 8.0);
		double WorstWindow = 0.0;
		double WorstAt     = 0.0;
		for (double Distance = 0.05; Distance < 7.9; Distance += 0.05)
		{
			// The CPU takes a float distance, so the oracle is fed the SAME rounded value: the comparison
			// then isolates the formula from the argument's rounding.
			const float  DistanceF = static_cast<float>(Distance);
			const float  Measured = Atmo.ComputeLocalLightAttenuationCpu(Light,
				FVec3{ 0.0f, 0.0f, DistanceF });
			const double Expected = Oracle(static_cast<double>(DistanceF), 8.0);
			// A RELATIVE-or-absolute hybrid: relative where the value is meaningful, floored at the
			// half-radius scale where it is not.
			const double Error = std::fabs(static_cast<double>(Measured) - Expected)
				/ (std::max)(std::fabs(Expected), Scale);
			if (Error > WorstWindow)
			{
				WorstWindow = Error;
				WorstAt = static_cast<double>(DistanceF);
			}
		}
		const float Near1 = Atmo.ComputeLocalLightAttenuationCpu(Light, FVec3{ 0.0f, 0.0f, 0.05f * 8.0f });
		const float Near2 = Atmo.ComputeLocalLightAttenuationCpu(Light, FVec3{ 0.0f, 0.0f, 0.10f * 8.0f });
		const float Ratio = (Near1 > 0.0f) ? (Near2 / Near1) : 0.0f;
		std::printf("[W2B.2] inverse-square: W(0.1R)/W(0.05R) = %.6f, worst closed-form error %.3e (at "
					"d = %.3f)\n",
			static_cast<double>(Ratio), WorstWindow, WorstAt);
		Expect(WorstWindow < 1.0e-5,
			"W2B.2: HARD: the window equals the closed form `(1-(d/R)^4)^2 / d^2` at 157 radii within 1e-5 "
			"(the influence window and the inverse square are ONE expression, not two approximations)");
		Expect(W2B2Near(Ratio, 0.25, 0.01),
			"W2B.2: HARD: doubling the distance quarters the attenuation (the falloff really is 1/d^2)");
	}

	// D.3 -- monotone decreasing over the whole radius.
	{
		bool  bMonotone = true;
		float Previous  = std::numeric_limits<float>::max();
		for (float Distance = 0.02f; Distance < 8.0f; Distance += 0.02f)
		{
			const float Value = Atmo.ComputeLocalLightAttenuationCpu(Light, FVec3{ 0.0f, 0.0f, Distance });
			bMonotone = bMonotone && (Value <= Previous) && std::isfinite(Value);
			Previous = Value;
		}
		Expect(bMonotone, "W2B.2: HARD: the window decreases monotonically and stays finite over 0 < d < R");
	}

	// D.4 -- the cone mask's three zones, on a spot aimed down -Z from the origin. The mask is LINEAR IN
	// COSINE (that is what makes a spot edge soft in the right way), so the 0.5 probe is placed at the
	// cosine midpoint, not at the angular one.
	{
		FAtmosphereLocalLightDesc Spot = Light;
		Spot.bSpotLight         = true;
		Spot.Radius             = 100.0f;
		Spot.Direction          = FVec3{ 0.0f, 0.0f, -1.0f };
		Spot.InnerConeAngleRad  = 0.2f;
		Spot.OuterConeAngleRad  = 0.5f;
		Spot.ProjectionWeight   = 1.0f;

		const float CosInner = std::cos(Spot.InnerConeAngleRad);
		const float CosOuter = std::cos(Spot.OuterConeAngleRad);
		const float CosMid   = 0.5f * (CosInner + CosOuter);
		// A point 20 m down the cone axis whose direction from the light has cos = CosMid.
		const float Transverse = 20.0f * std::tan(std::acos(CosMid));

		const FAtmosphereLocalLightSample Inside = Atmo.EvaluateLocalLightCpu(Spot,
			FVec3{ 0.0f, 0.0f, -20.0f }, FVec3{ 0.0f, 0.0f, 10.0f }, 0.0f);
		const FAtmosphereLocalLightSample Edge = Atmo.EvaluateLocalLightCpu(Spot,
			FVec3{ Transverse, 0.0f, -20.0f }, FVec3{ 0.0f, 0.0f, 10.0f }, 0.0f);
		const FAtmosphereLocalLightSample Outside = Atmo.EvaluateLocalLightCpu(Spot,
			FVec3{ 20.0f * std::tan(0.8f), 0.0f, -20.0f }, FVec3{ 0.0f, 0.0f, 10.0f }, 0.0f);

		std::printf("[W2B.2] cone: inside=%.4f edge(cos mid)=%.4f outside=%.4f\n",
			static_cast<double>(Inside.Cone), static_cast<double>(Edge.Cone),
			static_cast<double>(Outside.Cone));
		Expect(Inside.Cone > 0.999f,
			"W2B.2: HARD: inside the inner half angle the cone mask is exactly 1 (the spot is at full "
			"strength on its axis)");
		Expect(W2B2Near(Edge.Cone, 0.5, 0.02),
			"W2B.2: HARD: at the COSINE midpoint of the two half angles the mask is 0.5 (the falloff is linear "
			"in the cosine, which is what makes a spot edge soft)");
		Expect(Outside.Cone == 0.0f && Outside.Inscattering.LengthSq() == 0.0f,
			"W2B.2: HARD: outside the outer half angle the spot contributes EXACTLY zero");
	}

	// D.5 -- the phase's argument convention: `dot(view-ray, towards-light)`, the SAME one the sun term
	// uses. A light in front of the camera must therefore give the FORWARD lobe (g > 0) a large value.
	{
		FAtmosphereLocalLightDesc Ahead = Light;
		Ahead.Position  = FVec3{ 0.0f, 0.0f, -30.0f };
		Ahead.Radius    = 60.0f;
		Ahead.Intensity = 1.0f;
		const FVec3 Eye{ 0.0f, 0.0f, 0.0f };
		const FVec3 Sample{ 0.0f, 0.0f, -20.0f }; // between the camera and the light
		const FAtmosphereLocalLightSample SampleAhead = Atmo.EvaluateLocalLightCpu(Ahead, Sample, Eye, 0.8f);
		const FAtmosphereLocalLightSample SampleBehind = Atmo.EvaluateLocalLightCpu(Ahead, Sample, Eye, -0.8f);
		// The view ray and the direction towards the light are nearly the SAME direction here, so
		// `CosTheta ~ +1` and the forward lobe must beat the backward one by orders of magnitude.
		std::printf("[W2B.2] phase: cos=%.4f, g=+0.8 -> %.5f, g=-0.8 -> %.5f\n",
			static_cast<double>(SampleAhead.CosTheta), static_cast<double>(SampleAhead.Phase),
			static_cast<double>(SampleBehind.Phase));
		Expect(SampleAhead.CosTheta > 0.99f,
			"W2B.2: HARD: a light directly ahead of the camera yields `dot(view-ray, towards-light) ~ +1` "
			"(the convention matches the sun term, so the Mie lobe points the same way)");
		Expect(SampleAhead.Phase > SampleBehind.Phase * 10.0f,
			"W2B.2: HARD: with a forward-scattering `g` the ahead light is far brighter than it would be with "
			"a mirror-image phase (the HG argument's SIGN is load bearing)");

		// The HG phase is a distribution: `integral over the sphere == 1` for any g in (-1, 1). The
		// quadrature is written out here (`dcos = 2/N`, azimuth gives 2*pi) rather than borrowed.
		for (const float G : { 0.0f, 0.5f, 0.8f })
		{
			double Integral = 0.0;
			constexpr int KDirections = 8192;
			const double  DeltaCos = 2.0 / static_cast<double>(KDirections);
			for (int Index = 0; Index < KDirections; ++Index)
			{
				const double CosTheta = -1.0 + (2.0 * (static_cast<double>(Index) + 0.5)
					/ static_cast<double>(KDirections));
				Integral += static_cast<double>(Atmo.EvaluateHenyeyGreensteinCpu(
					static_cast<float>(CosTheta), G)) * DeltaCos;
			}
			Integral *= 2.0 * 3.14159265358979323846; // the azimuth integral
			std::printf("[W2B.2] HG integral (g=%.2f) = %.6f\n", static_cast<double>(G), Integral);
			Expect(W2B2Near(Integral, 1.0, 0.01),
				"W2B.2: HARD: the Henyey-Greenstein phase integrates to 1 over the sphere (it is a "
				"distribution, not an arbitrary glow)");
		}
	}

	// D.6 -- linearity in intensity / projection weight, and the per-channel colour ratio.
	{
		const FVec3 Eye{ 0.0f, 0.0f, 10.0f };
		const FVec3 Sample{ 0.0f, 0.0f, 0.0f };
		FAtmosphereLocalLightDesc Base = Light;
		Base.Position  = FVec3{ 0.0f, 0.0f, -2.0f };
		Base.Radius    = 20.0f;
		Base.Intensity = 1.0f;
		const FAtmosphereLocalLightSample One = Atmo.EvaluateLocalLightCpu(Base, Sample, Eye, 0.4f);
		FAtmosphereLocalLightDesc Doubled = Base;
		Doubled.Intensity = 2.0f;
		const FAtmosphereLocalLightSample Two = Atmo.EvaluateLocalLightCpu(Doubled, Sample, Eye, 0.4f);
		FAtmosphereLocalLightDesc Weighted = Base;
		Weighted.ProjectionWeight = 0.25f;
		const FAtmosphereLocalLightSample Quarter = Atmo.EvaluateLocalLightCpu(Weighted, Sample, Eye, 0.4f);

		Expect(One.Inscattering.LengthSq() > 0.0f && One.bInside,
			"W2B.2: a sample inside the radius receives a non-zero, inside-the-cone contribution");
		Expect(W2B2Near(Two.Inscattering.X, 2.0 * One.Inscattering.X, 1.0e-4 * (1.0 + Two.Inscattering.X)),
			"W2B.2: HARD: doubling the intensity doubles the in-scatter (the light is a linear source)");
		Expect(W2B2Near(Quarter.Inscattering.Y, 0.25 * One.Inscattering.Y,
				1.0e-4 * (1.0 + Quarter.Inscattering.Y)),
			"W2B.2: HARD: the projection weight scales the in-scatter linearly (a culled / shadowed light can "
			"fade instead of popping)");
		Expect(W2B2Near(One.Inscattering.X / One.Inscattering.Z, 60.0 / 15.0, 1.0e-3),
			"W2B.2: the per-channel colour ratio survives the whole evaluation (r : b stays 60 : 15)");
	}

	// D.7 -- a sample OUTSIDE the radius carries no phase and no in-scatter.
	{
		FAtmosphereLocalLightDesc Small = Light;
		Small.Position = FVec3{ 0.0f, 0.0f, -20.0f };
		Small.Radius   = 3.0f; // the sample below sits 20 m away, i.e. far outside
		const FAtmosphereLocalLightSample Far = Atmo.EvaluateLocalLightCpu(Small, FVec3{ 0.0f, 0.0f, 0.0f },
			FVec3{ 0.0f, 10.0f, 0.0f }, 0.8f);
		Expect(Far.Inscattering.LengthSq() == 0.0f && !Far.bInside && Far.Attenuation == 0.0f,
			"W2B.2: outside the influence radius the sample is exactly zero and reports not-inside");
	}
}

inline void TestW2B2CpuChain(const IAtmosphereService& Atmo)
{
	FW2B2Camera      Camera;
	FFroxelFogConfig Config;
	FAtmosphereFrameDesc Frame;
	Camera.Build(0.0f);

	Frame.ViewProj       = Camera.ViewProj;
	Frame.CameraPosition = Camera.Eye;
	Frame.CameraRight    = Camera.Right;
	Frame.CameraUp       = Camera.Up;
	Frame.CameraForward  = Camera.Forward;
	Frame.TanHalfFovX    = Camera.TanHalfFovX;
	Frame.TanHalfFovY    = Camera.TanHalfFovY;
	Frame.SunDirection   = FVec3{ 0.0f, 1.0f, 0.0f };
	Frame.MieAnisotropyG = 0.8f;

	// E.1 -- the packed SSBO element really carries `cos(inner)` / `cos(outer)` / the spot flag / the weight
	// in the rows the GLSL names. A permutation here would compile, run and light the fog from nowhere.
	{
		FAtmosphereLocalLightDesc Spot;
		Spot.Position         = FVec3{ 1.0f, 2.0f, 3.0f };
		Spot.Radius           = 7.5f;
		Spot.Color            = FVec3{ 1.0f, 0.5f, 0.25f };
		Spot.Intensity        = 3.0f;
		Spot.Direction        = FVec3{ 0.0f, 1.0f, 0.0f };
		Spot.InnerConeAngleRad = 0.3f;
		Spot.OuterConeAngleRad = 0.6f;
		Spot.bSpotLight        = true;
		Spot.ProjectionWeight  = 0.4f;

		const FAtmosphereLocalLightGpu Packed = Maho::AtmospherePackLocalLight(Spot);
		Expect(Packed.PositionRadius.X == 1.0f && Packed.PositionRadius.Y == 2.0f
				&& Packed.PositionRadius.Z == 3.0f && Packed.PositionRadius.W == 7.5f,
			"W2B.2: the packed position row carries `xyz = position, w = radius`");
		Expect(Packed.ColorIntensity.X == 1.0f && Packed.ColorIntensity.W == 3.0f,
			"W2B.2: the packed colour row carries `rgb = colour, w = intensity`");
		Expect(W2B2Near(Packed.DirectionCosOuter.W, std::cos(0.6), 1.0e-6)
				&& W2B2Near(Packed.DirectionCosOuter.Y, 1.0, 1.0e-6),
			"W2B.2: HARD: the direction row carries the axis and `w = cos(outer)` (the outer cone is the "
			"hard cut-off, so it lives on the direction row next to the axis it is measured from)");
		Expect(W2B2Near(Packed.ConeParams.X, std::cos(0.3), 1.0e-6) && Packed.ConeParams.Y == 1.0f
				&& W2B2Near(Packed.ConeParams.Z, 0.4, 1.0e-6),
			"W2B.2: HARD: the cone row carries `x = cos(inner)`, `y = spot flag`, `z = projection weight`");
	}

	// E.2 -- the deterministic CPU chain: the light's own voxel is the peak, and the in-scatter falls off
	// monotonically as the voxel walks away from it. This is the CPU oracle the GPU assertions reuse.
	{
		FAtmosphereLocalLightDesc Light;
		Light.Position  = FVec3{ 0.0f, 0.0f, -20.0f };
		Light.Radius    = 3.0f;
		Light.Color     = FVec3{ 60.0f, 40.0f, 15.0f };
		Light.Intensity = 1.0f;

		float         PeakValue = -1.0f;
		std::uint32_t PeakX = 0u;
		std::uint32_t PeakY = 0u;
		std::uint32_t PeakZ = 0u;
		for (std::uint32_t Z = 0; Z < KW2B2GridDepth; ++Z)
		{
			for (std::uint32_t Y = 0; Y < KW2B2GridHeight; ++Y)
			{
				for (std::uint32_t X = 0; X < KW2B2GridWidth; ++X)
				{
					const FFroxelReprojection Reprojection = Atmo.ComputeFroxelReprojectionCpu(Frame, Config,
						X, Y, Z);
					const FAtmosphereLocalLightSample Sample = Atmo.EvaluateLocalLightCpu(Light,
						Reprojection.WorldPosition, Frame.CameraPosition, Frame.MieAnisotropyG);
					const float Value = W2B2Luminance(FVec4{ Sample.Inscattering, 1.0f });
					if (Value > PeakValue)
					{
						PeakValue = Value;
						PeakX = X;
						PeakY = Y;
						PeakZ = Z;
					}
				}
			}
		}
		std::printf("[W2B.2] cpu light peak: voxel (%u,%u,%u) lum %.4f\n", PeakX, PeakY, PeakZ,
			static_cast<double>(PeakValue));
		Expect(PeakValue > 0.0f, "W2B.2: the CPU chain finds a non-zero in-scatter for a lit voxel");
		Expect(PeakX >= 36u && PeakX <= 44u,
			"W2B.2: HARD: the peak column is the screen centre (the light is on the camera axis), within "
			"4 voxels");
		Expect(PeakZ >= 24u && PeakZ <= 33u,
			"W2B.2: HARD: the peak slice is the one whose exponential slab straddles 20 m");

		// Walking +X away from the peak along the same row must fall off (the window and the inverse square
		// both decrease).
		bool  bFalls = true;
		float Previous = std::numeric_limits<float>::max();
		for (std::uint32_t Offset = 0; Offset < 12u; ++Offset)
		{
			const std::uint32_t X = PeakX + Offset;
			if (X >= KW2B2GridWidth)
			{
				break;
			}
			const FFroxelReprojection Reprojection = Atmo.ComputeFroxelReprojectionCpu(Frame, Config, X, PeakY,
				PeakZ);
			const FAtmosphereLocalLightSample Sample = Atmo.EvaluateLocalLightCpu(Light,
				Reprojection.WorldPosition, Frame.CameraPosition, Frame.MieAnisotropyG);
			const float Value = W2B2Luminance(FVec4{ Sample.Inscattering, 1.0f });
			bFalls = bFalls && (Value <= Previous + 1.0e-6f);
			Previous = Value;
		}
		Expect(bFalls, "W2B.2: HARD: walking away from the light falls off monotonically voxel by voxel");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// F..K. The real GPU closed loop
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The headless Vulkan harness: one device, one `IAtmosphereService`, serial submissions.
struct FW2B2GpuHarness
{
	IRHI*                Rhi  = nullptr;
	IAtmosphereService*  Atmo = nullptr;
	FFroxelFogConfig     Config{};

	[[nodiscard]] bool Create(IRHI& InRhi, IAtmosphereService& InAtmo, const FAtmosphereConfig& InConfig);
	void               Destroy();
	[[nodiscard]] bool Submit(const std::function<void(IRHICommandList&)>& Record);
	[[nodiscard]] bool RenderVolume(const FAtmosphereFrameDesc& Frame);
	[[nodiscard]] bool ReadVolume(Maho::FRHITextureHandle Volume, FW2B2Volume& OutVolume);
};

inline bool FW2B2GpuHarness::Create(IRHI& InRhi, IAtmosphereService& InAtmo,
	const FAtmosphereConfig& InConfig)
{
	Rhi  = &InRhi;
	Atmo = &InAtmo;
	Config = InConfig.Froxel;
	if (!Atmo->Initialize(InConfig))
	{
		return false;
	}
	return Atmo->IsInitialized() && Atmo->GetFroxelFiltered().IsValid()
		&& Atmo->GetFroxelHistory().IsValid() && Atmo->GetFroxelScatterExtinction().IsValid()
		&& Atmo->GetFroxelIntegrated().IsValid();
}

inline void FW2B2GpuHarness::Destroy()
{
	if (Atmo != nullptr)
	{
		Atmo->Shutdown();
	}
	Atmo = nullptr;
	Rhi  = nullptr;
}

inline bool FW2B2GpuHarness::Submit(const std::function<void(IRHICommandList&)>& Record)
{
	if (Rhi == nullptr)
	{
		return false;
	}
	Rhi->BeginFrameSlot(0);
	IRHICommandList* const List = Rhi->AcquireCommandList(0, 0);
	if (List == nullptr)
	{
		return false;
	}
	List->Begin();
	Record(*List);
	List->End();
	const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
	const bool bSubmitted = Rhi->SubmitFrameAndPresent(0,
		std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
	Rhi->WaitIdle();
	return bSubmitted;
}

inline bool FW2B2GpuHarness::RenderVolume(const FAtmosphereFrameDesc& Frame)
{
	if (Atmo == nullptr || Rhi == nullptr)
	{
		return false;
	}
	bool bRecorded = false;
	const bool bSubmitted = Submit(
		[&](IRHICommandList& List)
		{
			bRecorded = Atmo->RenderFroxelVolume(Frame, *Rhi, List);
		});
	return bSubmitted && bRecorded;
}

inline bool FW2B2GpuHarness::ReadVolume(Maho::FRHITextureHandle Volume, FW2B2Volume& OutVolume)
{
	OutVolume = FW2B2Volume{};
	if (Rhi == nullptr || !Volume.IsValid())
	{
		return false;
	}
	Maho::FRHIBufferDesc BufferDesc{};
	BufferDesc.SizeBytes = static_cast<std::uint64_t>(KW2B2GridWidth) * KW2B2GridHeight * KW2B2GridDepth
		* 8u;
	BufferDesc.Usage     = Maho::ERHIBufferUsage::TransferDst;
	BufferDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	BufferDesc.DebugName = "W2B.2.VolumeReadback";
	const Maho::FRHIBufferHandle Buffer = Rhi->CreateBuffer(BufferDesc);
	if (!Buffer.IsValid())
	{
		return false;
	}

	// The module always leaves a volume in `ShaderRead`, so the readback brackets its copy with that exact
	// pair: the state tracking the module keeps therefore stays honest across the readback.
	const bool bSubmitted = Submit(
		[&](IRHICommandList& List)
		{
			List.TransitionTexture(Volume, ERHITextureState::ShaderRead, ERHITextureState::TransferSrc);
			Maho::FRHITextureCopyRegion Region{};
			Region.Extent = Maho::FRHIExtent3D{ KW2B2GridWidth, KW2B2GridHeight, KW2B2GridDepth };
			List.CopyTextureToBuffer(Volume, Buffer, Region, 0u);
			List.TransitionTexture(Volume, ERHITextureState::TransferSrc, ERHITextureState::ShaderRead);
		});
	bool bOk = false;
	if (bSubmitted)
	{
		std::vector<std::byte> Bytes(static_cast<std::size_t>(BufferDesc.SizeBytes));
		if (Rhi->ReadbackBuffer(Buffer, std::span<std::byte>(Bytes.data(), Bytes.size())))
		{
			const auto* Halves = reinterpret_cast<const std::uint16_t*>(Bytes.data());
			OutVolume.Width  = KW2B2GridWidth;
			OutVolume.Height = KW2B2GridHeight;
			OutVolume.Depth  = KW2B2GridDepth;
			OutVolume.Voxels.resize(static_cast<std::size_t>(KW2B2GridWidth) * KW2B2GridHeight
				* KW2B2GridDepth);
			for (std::size_t Index = 0; Index < OutVolume.Voxels.size(); ++Index)
			{
				OutVolume.Voxels[Index] = FVec4{ W2B2DecodeHalf(Halves[(Index * 4u) + 0u]),
					W2B2DecodeHalf(Halves[(Index * 4u) + 1u]),
					W2B2DecodeHalf(Halves[(Index * 4u) + 2u]),
					W2B2DecodeHalf(Halves[(Index * 4u) + 3u]) };
			}
			bOk = true;
		}
	}
	Rhi->DestroyBuffer(Buffer);
	return bOk;
}

/// @brief Builds the per-frame descriptor the GPU tests use.
[[nodiscard]] inline FAtmosphereFrameDesc W2B2MakeFrame(const FW2B2Camera& Camera, float EyeX,
	std::uint32_t FrameIndex, bool bTemporal, bool bReset, float BlendWeight, float FilterStrength,
	std::span<const FAtmosphereLocalLightDesc> Lights, const FMat4* PrevViewProj = nullptr)
{
	// The camera argument is the fixture's reference pose; `EyeX` re-derives it so a pan is one number.
	FW2B2Camera Built = Camera;
	Built.Build(EyeX);

	FAtmosphereFrameDesc Frame;
	Frame.ViewProj       = Built.ViewProj;
	Frame.CameraPosition = Built.Eye;
	Frame.CameraRight    = Built.Right;
	Frame.CameraUp       = Built.Up;
	Frame.CameraForward  = Built.Forward;
	Frame.TanHalfFovX    = Built.TanHalfFovX;
	Frame.TanHalfFovY    = Built.TanHalfFovY;
	Frame.NearZ          = 0.5f;
	Frame.FarZ           = 2000.0f;
	Frame.SunDirection   = FVec3{ 0.0f, 1.0f, 0.0f };
	Frame.SunIlluminance = FVec3{ 18.0f, 15.5f, 12.5f };
	Frame.MieAnisotropyG = 0.8f;
	Frame.CascadeCount   = 0u; // unshadowed: the volume's only spatial structure is the light and the medium
	Frame.Fog            = Maho::FHeightFogParams{};
	Frame.Fog.BaseDensity     = 0.02f;
	// UNIFORM fog (`HeightFalloff == 0`), and that is deliberate rather than lazy: the Froxel frustum reaches
	// 2 km, so with a vertical gradient the bottom rows of the grid sit a kilometre BELOW the camera, where
	// `rho0 * exp(-k*(y - yref))` legitimately evaluates to `e^90` and saturates the half-float volume. That
	// is a property of an unbounded exponential medium in an unbounded frustum, not of the three-piece, and
	// a flat medium keeps every metric below a statement about the temporal / light / filter maths.
	Frame.Fog.HeightFalloff   = 0.0f;
	Frame.Fog.ReferenceHeight = 0.0f;
	Frame.Fog.StartDistance   = 0.0f;

	Frame.PrevViewProj = PrevViewProj != nullptr ? *PrevViewProj : Built.ViewProj;
	Frame.TemporalBlendWeight        = BlendWeight;
	Frame.bEnableTemporalReprojection = bTemporal;
	Frame.bResetVolumetricFogHistory = bReset;
	Frame.FrameIndex                 = FrameIndex;
	Frame.SpatialFilterStrength      = FilterStrength;
	Frame.LocalLights                = Lights;
	return Frame;
}

/// @brief The fixture's local light: a 3 m point light 20 m down the camera axis, 2 m below it.
[[nodiscard]] inline FAtmosphereLocalLightDesc W2B2MakeLight(float X)
{
	FAtmosphereLocalLightDesc Light;
	Light.Position         = FVec3{ X, 0.0f, -20.0f };
	Light.Radius           = 3.0f;
	Light.Color            = FVec3{ 60.0f, 40.0f, 15.0f };
	Light.Intensity        = 1.0f;
	Light.ProjectionWeight = 1.0f;
	Light.bSpotLight       = false;
	return Light;
}

// ── F. Local light injection on the real device ────────────────────────────────────────────────────

/// @brief Renders ONE no-light frame at `EyeX` and reads the filtered volume back.
///
/// That volume is the MEDIUM's own contribution (height fog + sun + phase), and every light-contrast
/// metric below is measured AGAINST it: a column sum is ~50% medium, so a raw ratio would grade the fog
/// instead of the light. The frame runs with the temporal resolve OFF and `FrameIndex == 0`, so the
/// baseline is exactly what the sun lays down at that camera.
[[nodiscard]] inline bool W2B2RenderBaseline(FW2B2GpuHarness& Harness, float EyeX, FW2B2Volume& Out)
{
	FW2B2Camera Camera;
	Camera.Build(EyeX);
	const FAtmosphereFrameDesc Frame = W2B2MakeFrame(Camera, EyeX, 0u, false, false, 0.9f, 1.0f,
		std::span<const FAtmosphereLocalLightDesc>());
	return Harness.RenderVolume(Frame) && Harness.ReadVolume(Harness.Atmo->GetFroxelFiltered(), Out);
}

inline void TestW2B2GpuLocalLight(FW2B2GpuHarness& Harness)
{
	const std::array<FAtmosphereLocalLightDesc, 1> Lights{ W2B2MakeLight(0.0f) };
	const FW2B2Camera Camera = []
	{
		FW2B2Camera Built;
		Built.Build(0.0f);
		return Built;
	}();

	// F.1 -- the BASELINE (no lights at all). FrameIndex is held at 0 across the comparison so the Halton Z
	// jitter is IDENTICAL in both runs: the only difference between the two volumes is the light.
	const FAtmosphereFrameDesc BaseFrame = W2B2MakeFrame(Camera, 0.0f, 0u, false, false, 0.9f, 1.0f,
		std::span<const FAtmosphereLocalLightDesc>());
	Expect(Harness.RenderVolume(BaseFrame), "W2B.2: the no-light baseline volume was recorded");
	FW2B2Volume Baseline;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelFiltered(), Baseline),
		"W2B.2: the baseline filtered volume was read back");

	const FAtmosphereFrameDesc LitFrame = W2B2MakeFrame(Camera, 0.0f, 0u, false, false, 0.9f, 1.0f,
		std::span<const FAtmosphereLocalLightDesc>(Lights.data(), Lights.size()));
	Expect(Harness.RenderVolume(LitFrame), "W2B.2: the lit volume was recorded");
	FW2B2Volume Lit;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelFiltered(), Lit),
		"W2B.2: the lit filtered volume was read back");

	std::uint32_t PeakX = 0u;
	std::uint32_t PeakY = 0u;
	std::uint32_t PeakZ = 0u;
	const float   LitPeak = Lit.PeakColumn(PeakX, PeakY, PeakZ);
	std::uint32_t BaseZ = 0u;
	const float   BasePeak = Baseline.ColumnMax(PeakX, PeakY, BaseZ);
	const float   BaseColumn = Baseline.ColumnSum(PeakX, PeakY);
	const float   LitColumn  = Lit.ColumnSum(PeakX, PeakY);
	std::printf("[W2B.2] local light: peak column (%u,%u) slice %u, peak voxel %.5f vs baseline %.5f "
				"(x%.2f); column sum %.5f vs %.5f\n",
		PeakX, PeakY, PeakZ, static_cast<double>(LitPeak), static_cast<double>(BasePeak),
		static_cast<double>((BasePeak > 0.0f) ? (LitPeak / BasePeak) : 0.0f),
		static_cast<double>(LitColumn), static_cast<double>(BaseColumn));
	Expect(BasePeak > 0.0f,
		"W2B.2: the baseline volume is not empty (the sun term alone lights the fog, so the ratio below "
		"means something)");
	// The comparison above is at the LIGHT'S OWN VOXEL, not over the whole column: a 3 m light only reaches
	// the two or three slices whose slabs straddle it, so a column sum would dilute a 13x local gain into a
	// 1.4x one and grade the baseline medium instead of the injection.
	//
	// The slice PROFILE around it is then graded against the CPU oracle slab by slab: the shader and the
	// reference must agree about WHICH slabs the light reaches (a one-slice readback shift, a wrong
	// `Radius`, or a window that peaks on the wrong slab all break exactly that).
	{
		std::uint32_t CpuPeakZ = 0u;
		float         CpuPeakValue = -1.0f;
		std::array<float, 5> CpuProfile{};
		for (std::uint32_t Index = 0; Index < 5u; ++Index)
		{
			const std::uint32_t Z = ((PeakZ > 2u) ? (PeakZ - 2u) : 0u) + Index;
			const FFroxelReprojection Shell = Harness.Atmo->ComputeFroxelReprojectionCpu(LitFrame,
				Harness.Config, PeakX, PeakY, Z);
			const FAtmosphereLocalLightSample CpuLight = Harness.Atmo->EvaluateLocalLightCpu(Lights[0],
				Shell.WorldPosition, LitFrame.CameraPosition, LitFrame.MieAnisotropyG);
			CpuProfile[Index] = W2B2Luminance(FVec4{ CpuLight.Inscattering, 1.0f });
			std::printf("[W2B.2]   slice %2u: gpu %.5f (baseline %.5f), cpu local lum %.5f, view depth %.2f\n",
				Z, static_cast<double>(Lit.LuminanceAt(PeakX, PeakY, Z)),
				static_cast<double>(Baseline.LuminanceAt(PeakX, PeakY, Z)),
				static_cast<double>(CpuProfile[Index]), static_cast<double>(Shell.ViewDepth));
		}
		for (std::uint32_t Index = 0; Index < 5u; ++Index)
		{
			CpuPeakValue = (std::max)(CpuPeakValue, CpuProfile[Index]);
		}
		CpuPeakZ = 0u;
		bool bSlabsAgree = true;
		for (std::uint32_t Index = 0; Index < 5u; ++Index)
		{
			const std::uint32_t Z = ((PeakZ > 2u) ? (PeakZ - 2u) : 0u) + Index;
			const bool bCpuLit = CpuProfile[Index] > 0.01f * CpuPeakValue;
			const bool bGpuLit = Lit.LuminanceAt(PeakX, PeakY, Z)
				> 1.5f * Baseline.LuminanceAt(PeakX, PeakY, Z);
			bSlabsAgree = bSlabsAgree && (bCpuLit == bGpuLit);
			if (Index > 0u && CpuProfile[Index] > CpuProfile[CpuPeakZ])
			{
				CpuPeakZ = Index;
			}
		}
		Expect(bSlabsAgree,
			"W2B.2: HARD: the five slabs around the light are LIT or DARK in the GPU volume exactly where the "
			"CPU oracle says they are -- the shader and the reference agree about which slabs the light "
			"reaches (a one-slice shift or a wrong radius breaks this)");
		// The light sits ON a slab boundary, so the two slabs either side of it are nearly equal BY PHYSICS:
		// as the sample gets closer to the light the inverse square grows while the phase collapses (the
		// light ends up beside the sample, not in front of it). A peak within one slab of the window centre
		// is therefore the correct answer, and demanding an exact match would grade a coin flip.
		Expect(CpuPeakZ >= 1u && CpuPeakZ <= 3u,
			"W2B.2: the CPU profile peaks within one slab of the window centre (the two slabs straddling the "
			"light are within ~12% of each other by construction)");
	}

	Expect(LitPeak > 3.0f * BasePeak,
		"W2B.2: HARD: at the light's own Froxel a 3 m point light is more than 3x brighter than the no-light "
		"baseline -- the `binding = 12` SSBO injection really reaches the voxel");

	// F.2 -- a column FAR from the light is untouched: the influence radius is a real bound.
	{
		const std::uint32_t FarX = (PeakX > 30u) ? (PeakX - 30u) : (PeakX + 30u);
		const float FarBase = Baseline.ColumnSum(FarX, PeakY);
		const float FarLit  = Lit.ColumnSum(FarX, PeakY);
		const float Error   = (FarBase > 0.0f) ? std::fabs(FarLit - FarBase) / FarBase : 0.0f;
		std::printf("[W2B.2] local light: far column %u is %.5f lit vs %.5f unlit (%.3f%% off)\n", FarX,
			static_cast<double>(FarLit), static_cast<double>(FarBase),
			static_cast<double>(100.0f * Error));
		Expect(Error < 0.02f,
			"W2B.2: HARD: a column 30 texels away (about 15 m) is bit-comparable to the baseline -- the "
			"influence radius bounds the light, it does not tint the whole volume");
	}

	// F.3 -- the GPU's brightest column is where the CPU reference says the light is. This ties the shader
	// to the deterministic oracle instead of to a hand-tuned screenshot.
	{
		float         CpuPeak = -1.0f;
		std::uint32_t CpuX = 0u;
		std::uint32_t CpuY = 0u;
		std::uint32_t CpuZ = 0u;
		for (std::uint32_t Z = 0; Z < KW2B2GridDepth; ++Z)
		{
			for (std::uint32_t Y = 0; Y < KW2B2GridHeight; ++Y)
			{
				for (std::uint32_t X = 0; X < KW2B2GridWidth; ++X)
				{
					const FFroxelReprojection Reprojection = Harness.Atmo->ComputeFroxelReprojectionCpu(
						LitFrame, Harness.Config, X, Y, Z);
					const FAtmosphereLocalLightSample Sample = Harness.Atmo->EvaluateLocalLightCpu(
						Lights[0], Reprojection.WorldPosition, LitFrame.CameraPosition,
						LitFrame.MieAnisotropyG);
					const float Value = W2B2Luminance(FVec4{ Sample.Inscattering, 1.0f });
					if (Value > CpuPeak)
					{
						CpuPeak = Value;
						CpuX = X;
						CpuY = Y;
						CpuZ = Z;
					}
				}
			}
		}
		const int DeltaX = static_cast<int>(PeakX) - static_cast<int>(CpuX);
		const int DeltaY = static_cast<int>(PeakY) - static_cast<int>(CpuY);
		std::printf("[W2B.2] local light: GPU peak (%u,%u,%u), CPU oracle (%u,%u,%u), delta (%d,%d)\n",
			PeakX, PeakY, PeakZ, CpuX, CpuY, CpuZ, DeltaX, DeltaY);
		Expect(std::abs(DeltaX) <= 2 && std::abs(DeltaY) <= 2,
			"W2B.2: HARD: the GPU's brightest column agrees with the CPU local-light oracle within 2 texels "
			"(the shader and the reference implement the same window / cone / phase)");
	}

	// F.4 -- the INTEGRATED volume (which is what a fragment samples) carries the light too.
	{
		FW2B2Volume Integrated;
		Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelIntegrated(), Integrated),
			"W2B.2: the integrated volume was read back");
		const float IntegratedColumn = Integrated.ColumnSum(PeakX, PeakY);
		std::printf("[W2B.2] local light: integrated column sum %.5f\n",
			static_cast<double>(IntegratedColumn));
		Expect(IntegratedColumn > 0.0f,
			"W2B.2: HARD: the Beer-Lambert integration of the lit volume is non-zero (the light reaches the "
			"final fog colour a surface samples)");
	}

	// F.5 -- 70 lights are clamped to the 64-entry table, and the frame still runs with no validation
	// error: the excess must be DROPPED, not wrapped onto a used slot or read out of bounds.
	{
		const FAtmosphereStats Before = Harness.Atmo->GetStats();
		std::vector<FAtmosphereLocalLightDesc> Many;
		Many.reserve(70u);
		for (std::uint32_t Index = 0; Index < 70u; ++Index)
		{
			FAtmosphereLocalLightDesc One = W2B2MakeLight(-12.0f + (0.35f * static_cast<float>(Index)));
			One.Radius = 1.0f;
			Many.push_back(One);
		}
		const FAtmosphereFrameDesc ManyFrame = W2B2MakeFrame(Camera, 0.0f, 0u, false, false, 0.9f, 1.0f,
			std::span<const FAtmosphereLocalLightDesc>(Many.data(), Many.size()));
		Expect(Harness.RenderVolume(ManyFrame),
			"W2B.2: HARD: a 70-light frame is recorded without refusing the batch");
		FW2B2Volume ManyVolume;
		const bool bRead = Harness.ReadVolume(Harness.Atmo->GetFroxelFiltered(), ManyVolume);
		const FAtmosphereStats After = Harness.Atmo->GetStats();
		const std::uint64_t Injected = After.LocalLightInjections - Before.LocalLightInjections;
		std::printf("[W2B.2] 70 lights: %llu injected (the table holds %u), read back %s\n",
			static_cast<unsigned long long>(Injected), Maho::KAtmosphereMaxLocalLights,
			bRead ? "yes" : "no");
		Expect(bRead && ManyVolume.IsValid(), "W2B.2: the clamped-light volume was read back");
		Expect(Injected == 64u,
			"W2B.2: HARD: exactly 64 lights are uploaded (the excess is DROPPED, never wrapped or read past "
			"the end of the SSBO)");
	}
}

// ── G. Temporal resolve: the clamp, the weight and the reset ───────────────────────────────────────

inline void TestW2B2GpuTemporal(FW2B2GpuHarness& Harness)
{
	const FW2B2Camera Camera = []
	{
		FW2B2Camera Built;
		Built.Build(0.0f);
		return Built;
	}();
	const std::array<FAtmosphereLocalLightDesc, 2> Lights{ W2B2MakeLight(0.0f), W2B2MakeLight(12.0f) };
	const std::span<const FAtmosphereLocalLightDesc> NoLights{};
	const std::span<const FAtmosphereLocalLightDesc> LightA{ Lights.data(), 1u };
	const std::span<const FAtmosphereLocalLightDesc> LightAB{ Lights.data(), 2u };

	// G.0 -- the MEDIUM's own column, measured once. Every "did the light survive?" question below is a
	// question about the LIGHT, so the height fog + sun term is subtracted rather than mistaken for it.
	FW2B2Volume Baseline;
	Expect(W2B2RenderBaseline(Harness, 0.0f, Baseline),
		"W2B.2: the temporal fixture's no-light baseline was recorded and read back");

	// G.1 -- frame 0 (light A, reset): the history adopts the current frame.
	const FAtmosphereStats Before = Harness.Atmo->GetStats();
	const FAtmosphereFrameDesc Frame0 = W2B2MakeFrame(Camera, 0.0f, 0u, true, true, 0.9f, 1.0f, LightA);
	Expect(Harness.RenderVolume(Frame0), "W2B.2: the temporal frame 0 (light A, reset) was recorded");
	Expect(Harness.Atmo->WasFroxelHistoryReset(),
		"W2B.2: HARD: the reset frame reports `WasFroxelHistoryReset()` (the module knows it adopted the "
		"current frame)");
	FW2B2Volume History0;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelHistory(), History0),
		"W2B.2: the resolved history 0 was read back");
	std::uint32_t ColAx = 0u;
	std::uint32_t ColAy = 0u;
	std::uint32_t ColAz = 0u;
	(void)History0.PeakColumn(ColAx, ColAy, ColAz);
	const float BaseAtA  = Baseline.ColumnSum(ColAx, ColAy);
	const float LitAtA   = History0.ColumnSum(ColAx, ColAy);
	const float LightAtA = LitAtA - BaseAtA;
	// The precondition is graded at the light's OWN VOXEL (a column sum is ~90% medium), which is where a
	// 3 m point light is 13x the baseline.
	Expect(History0.LuminanceAt(ColAx, ColAy, ColAz) > 3.0f * Baseline.LuminanceAt(ColAx, ColAy, ColAz),
		"W2B.2: HARD: the reset history really carries the light at its own voxel (more than 3x the medium "
		"there) -- the temporal chain starts from a real signal");

	// G.2 -- frame 1 (NO light, no reset): the current frame is dark everywhere, so the 3x3 clamp bounds the
	// reprojected bright history back to the medium. A temporal resolve WITHOUT a clamp would smear the
	// torch across the volume for ~10 frames; that is the artefact this asserts against.
	const FAtmosphereFrameDesc Frame1 = W2B2MakeFrame(Camera, 0.0f, 0u, true, false, 0.9f, 1.0f, NoLights);
	Expect(Harness.RenderVolume(Frame1), "W2B.2: the temporal frame 1 (light off) was recorded");
	Expect(!Harness.Atmo->WasFroxelHistoryReset(),
		"W2B.2: a frame without the reset flag does NOT report a reset");
	FW2B2Volume History1;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelHistory(), History1),
		"W2B.2: the resolved history 1 was read back");
	const float GhostAtA  = History1.ColumnSum(ColAx, ColAy) - BaseAtA;
	const float GhostFrac = (LightAtA > 0.0f) ? std::fabs(GhostAtA) / LightAtA : 1.0f;
	std::printf("[W2B.2] temporal ghost: column %u holds %.6f of light (was %.6f) after ONE frame -> "
				"%.1f%% of it survived\n",
		ColAx, static_cast<double>(GhostAtA), static_cast<double>(LightAtA),
		static_cast<double>(100.0f * GhostFrac));
	Expect(GhostFrac < 0.15f,
		"W2B.2: HARD: switching the light off clears its contribution on the VERY NEXT frame (< 15% of it "
		"survives) -- the 3x3 min/max clamp refuses a bright history instead of smearing it");

	// G.3 -- the WEIGHT is measurably 0.9. Frame 3 adds light B while light A stays: at B's column the
	// current frame is bright (B) and the history holds only the medium (B did not exist in frame 2), so
	//   H = (1 - w) * current + w * clampedHistory,
	// i.e. the resolved volume keeps `1 - w` of the NEW light. The reset control (frame 4, same content)
	// keeps ALL of it, so the ratio between the two is `1 - w` and nothing else.
	const FAtmosphereFrameDesc Frame2 = W2B2MakeFrame(Camera, 0.0f, 0u, true, true, 0.9f, 1.0f, LightA);
	Expect(Harness.RenderVolume(Frame2), "W2B.2: the temporal frame 2 (re-seed light A) was recorded");
	const FAtmosphereFrameDesc Frame3 = W2B2MakeFrame(Camera, 0.0f, 0u, true, false, 0.9f, 1.0f, LightAB);
	Expect(Harness.RenderVolume(Frame3), "W2B.2: the temporal frame 3 (A + B, blended) was recorded");
	FW2B2Volume Blend;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelHistory(), Blend),
		"W2B.2: the blended history was read back");

	// The control: the SAME content, but the history is adopted verbatim.
	const FAtmosphereFrameDesc Frame4 = W2B2MakeFrame(Camera, 0.0f, 0u, true, true, 0.9f, 1.0f, LightAB);
	Expect(Harness.RenderVolume(Frame4), "W2B.2: the temporal frame 4 (A + B, reset control) was recorded");
	FW2B2Volume Adopted;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelHistory(), Adopted),
		"W2B.2: the adopted history was read back");

	// Light B lives in the RIGHT half of the image (its world x is +12 m), so the search is restricted there
	// and light A cannot win it.
	float         BestRight = -1.0f;
	std::uint32_t RightX = KW2B2GridWidth - 1u;
	std::uint32_t RightY = KW2B2GridHeight / 2u;
	for (std::uint32_t Y = 0; Y < KW2B2GridHeight; ++Y)
	{
		for (std::uint32_t X = KW2B2GridWidth / 2u; X < KW2B2GridWidth; ++X)
		{
			const float Value = Adopted.ColumnSum(X, Y);
			if (Value > BestRight)
			{
				BestRight = Value;
				RightX = X;
				RightY = Y;
			}
		}
	}
	const float BaseAtB      = Baseline.ColumnSum(RightX, RightY);
	const float AdoptedExtra = Adopted.ColumnSum(RightX, RightY) - BaseAtB;
	const float BlendedExtra = Blend.ColumnSum(RightX, RightY) - BaseAtB;
	const float WeightRatio  = (AdoptedExtra > 0.0f) ? (BlendedExtra / AdoptedExtra) : -1.0f;
	std::printf("[W2B.2] temporal weight: light B column (%u,%u) new-light contribution %.6f blended vs "
				"%.6f adopted -> %.4f (a 0.9 weight predicts ~%.2f)\n",
		RightX, RightY, static_cast<double>(BlendedExtra), static_cast<double>(AdoptedExtra),
		static_cast<double>(WeightRatio), 1.0 - 0.9);
	Expect(AdoptedExtra > 3.0f * BaseAtB,
		"W2B.2: HARD: light B really lights its own column in the control run (the reference is a real "
		"signal, not the medium)");
	Expect(WeightRatio > 0.02f && WeightRatio < 0.45f,
		"W2B.2: HARD: on the frame a new light appears only `1 - TemporalBlendWeight` (~10%) of it reaches the "
		"resolved volume -- measured against the reset control, so the blend really uses 0.9 (a weight of 0.5 "
		"would land near 0.5, and 0 near 1.0)");

	// G.4 -- the stats moved for exactly the right reasons.
	const FAtmosphereStats After = Harness.Atmo->GetStats();
	const std::uint64_t Resolves = After.FroxelTemporalResolves - Before.FroxelTemporalResolves;
	const std::uint64_t Resets   = After.FroxelHistoryResets - Before.FroxelHistoryResets;
	std::printf("[W2B.2] temporal stats: %llu resolves, %llu resets over 5 frames\n",
		static_cast<unsigned long long>(Resolves), static_cast<unsigned long long>(Resets));
	Expect(Resolves == 5u,
		"W2B.2: HARD: the temporal resolve ran once per frame (5 recorded frames, 5 dispatches)");
	Expect(Resets == 3u,
		"W2B.2: HARD: exactly the three frames that carried `bResetVolumetricFogHistory` counted as resets "
		"(the other two really blended)");
}

// ── H. Reprojection under a camera pan ─────────────────────────────────────────────────────────────

/// @brief The summed luminance of a `(2*Radius+1)^2` patch of columns (every depth slice).
///
/// A patch rather than a single column, and that is a measurement decision: the inverse-square field the
/// light deposits is nearly singular at its own centre, so ONE voxel's value depends on where the grid
/// happens to sample it. Summing a patch makes the metric a FLUX.
[[nodiscard]] inline float W2B2RegionSum(const FW2B2Volume& Volume, std::uint32_t CentreX,
	std::uint32_t CentreY, std::uint32_t Radius) noexcept
{
	float Sum = 0.0f;
	const std::uint32_t X0 = (CentreX > Radius) ? (CentreX - Radius) : 0u;
	const std::uint32_t Y0 = (CentreY > Radius) ? (CentreY - Radius) : 0u;
	const std::uint32_t X1 = (std::min)(CentreX + Radius, Volume.Width - 1u);
	const std::uint32_t Y1 = (std::min)(CentreY + Radius, Volume.Height - 1u);
	for (std::uint32_t Y = Y0; Y <= Y1; ++Y)
	{
		for (std::uint32_t X = X0; X <= X1; ++X)
		{
			Sum += Volume.ColumnSum(X, Y);
		}
	}
	return Sum;
}

inline void TestW2B2GpuReprojection(FW2B2GpuHarness& Harness)
{
	const std::array<FAtmosphereLocalLightDesc, 1> Lights{ W2B2MakeLight(0.0f) };
	const std::span<const FAtmosphereLocalLightDesc> Lit{ Lights.data(), Lights.size() };

	FW2B2Camera Start;
	Start.Build(0.0f);
	FW2B2Camera Panned;
	Panned.Build(9.0f);

	// F0 -- the history is seeded at camera 0, where the light sits at the centre of the image.
	const FAtmosphereFrameDesc Seed = W2B2MakeFrame(Start, 0.0f, 0u, true, true, 0.9f, 1.0f, Lit);
	Expect(Harness.RenderVolume(Seed), "W2B.2: the pan fixture's seed frame (camera 0, reset) was recorded");
	FW2B2Volume SeedHistory;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelHistory(), SeedHistory),
		"W2B.2: the seed history was read back");
	std::uint32_t OldX = 0u;
	std::uint32_t OldY = 0u;
	std::uint32_t OldZ = 0u;
	(void)SeedHistory.PeakColumn(OldX, OldY, OldZ);

	// F1 -- the camera pans 9 m and `PrevViewProj` names camera 0: the REPROJECTED run.
	const FAtmosphereFrameDesc Reprojected = W2B2MakeFrame(Panned, 9.0f, 0u, true, false, 0.9f, 1.0f, Lit,
		&Start.ViewProj);
	Expect(Harness.RenderVolume(Reprojected), "W2B.2: the reprojected pan frame was recorded");
	FW2B2Volume ReprojectedHistory;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelHistory(), ReprojectedHistory),
		"W2B.2: the reprojected history was read back");

	// F2 -- re-seed at camera 0 so the control starts from the SAME history.
	const FAtmosphereFrameDesc Reseed = W2B2MakeFrame(Start, 0.0f, 0u, true, true, 0.9f, 1.0f, Lit);
	Expect(Harness.RenderVolume(Reseed), "W2B.2: the pan fixture's control seed was recorded");

	// F3 -- the SAME pan, but `PrevViewProj` is the CURRENT camera: the identity-uv lookup a
	// missing/ignored reprojection degrades to. This is the control, and it is measured, not assumed.
	const FAtmosphereFrameDesc Identity = W2B2MakeFrame(Panned, 9.0f, 0u, true, false, 0.9f, 1.0f, Lit,
		&Panned.ViewProj);
	Expect(Harness.RenderVolume(Identity), "W2B.2: the identity-reprojection control frame was recorded");
	FW2B2Volume IdentityHistory;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelHistory(), IdentityHistory),
		"W2B.2: the identity-reprojection history was read back");

	// F4 -- the current frame at the panned camera, adopted verbatim: the truth to compare against.
	const FAtmosphereFrameDesc Truth = W2B2MakeFrame(Panned, 9.0f, 0u, true, true, 0.9f, 1.0f, Lit);
	Expect(Harness.RenderVolume(Truth), "W2B.2: the pan truth frame was recorded");
	FW2B2Volume TruthHistory;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelHistory(), TruthHistory),
		"W2B.2: the pan truth history was read back");

	// The medium at the panned camera, which every light-contrast number is measured against.
	FW2B2Volume Baseline;
	Expect(W2B2RenderBaseline(Harness, 9.0f, Baseline),
		"W2B.2: the pan fixture's no-light baseline was recorded and read back");
	// The baseline at the SEED camera too (the old column lives there).
	FW2B2Volume SeedBaseline;
	Expect(W2B2RenderBaseline(Harness, 0.0f, SeedBaseline),
		"W2B.2: the seed-camera baseline was recorded and read back");

	std::uint32_t NewX = 0u;
	std::uint32_t NewY = 0u;
	std::uint32_t NewZ = 0u;
	(void)TruthHistory.PeakColumn(NewX, NewY, NewZ);
	const int Shift = static_cast<int>(OldX) - static_cast<int>(NewX);

	// The metric is the LIGHT'S FLUX over a patch of columns, measured against the medium at the same camera.
	//
	// Why a flux and not one voxel: the field a point light deposits is dominated by the voxel nearest its
	// centre, so a single voxel's value depends on where the grid happens to sample the inverse-square spike
	// (two grids 9 m apart legitimately differ by several times there). Why a patch and not the whole
	// volume: the identity lookup preserves the TOTAL flux (it just puts it in the wrong place), so only a
	// localised patch can tell the two apart.
	constexpr std::uint32_t KPatch = 4u;
	const float TruthFlux = W2B2RegionSum(TruthHistory, NewX, NewY, KPatch)
		- W2B2RegionSum(Baseline, NewX, NewY, KPatch);
	const float KeptFlux = W2B2RegionSum(ReprojectedHistory, NewX, NewY, KPatch)
		- W2B2RegionSum(Baseline, NewX, NewY, KPatch);
	const float IdentityFlux = W2B2RegionSum(IdentityHistory, NewX, NewY, KPatch)
		- W2B2RegionSum(Baseline, NewX, NewY, KPatch);
	const float GhostFlux = W2B2RegionSum(ReprojectedHistory, OldX, OldY, KPatch)
		- W2B2RegionSum(SeedBaseline, OldX, OldY, KPatch);
	const float KeptRatio     = (TruthFlux > 0.0f) ? (KeptFlux / TruthFlux) : -1.0f;
	const float IdentityRatio = (TruthFlux > 0.0f) ? (IdentityFlux / TruthFlux) : -1.0f;
	const float GhostRatio    = (TruthFlux > 0.0f) ? (std::fabs)(GhostFlux / TruthFlux) : -1.0f;
	std::printf("[W2B.2] reprojection: light moves from column %u to %u (%d texels). Light flux kept "
				"%.4f (reprojected, %.6f) vs %.4f (identity control, %.6f) of %.6f; old-patch ghost %.4f\n",
		OldX, NewX, Shift, static_cast<double>(KeptRatio), static_cast<double>(KeptFlux),
		static_cast<double>(IdentityRatio), static_cast<double>(IdentityFlux),
		static_cast<double>(TruthFlux), static_cast<double>(GhostRatio));
	Expect(std::abs(Shift) >= 10,
		"W2B.2: HARD: a 9 m pan moves the light by at least 10 texels (the fixture really exercises the "
		"reprojection instead of a sub-texel wobble)");
	Expect(TruthFlux > 0.0f, "W2B.2: HARD: the light really lights its new patch in the truth frame");
	Expect(KeptRatio > 0.35f,
		"W2B.2: HARD: after the pan the light's NEW patch still holds a substantial fraction of its own flux, "
		"so the temporal chain did not throw the light away");
	Expect(KeptRatio > 1.4f * IdentityRatio,
		"W2B.2: HARD: the reprojected run recovers materially MORE of the light than the SAME pan with a "
		"current-frame `PrevViewProj` (the identity lookup a missing reprojection degrades to) -- so "
		"`PrevViewProj` is really consumed instead of ignored");
	Expect(GhostRatio < 0.20f,
		"W2B.2: HARD: the light's OLD patch carries almost none of it (the reprojection followed the world "
		"point instead of leaving a screen-space ghost)");
	Expect(OldX != NewX,
		"W2B.2: the light's screen column really changed (the comparison is not degenerate)");
	(void)NewZ;
}

// ── I. The Halton Z jitter reaches the kernel ─────────────────────────────────────────────────────

inline void TestW2B2GpuJitter(FW2B2GpuHarness& Harness)
{
	const std::array<FAtmosphereLocalLightDesc, 1> Lights{ W2B2MakeLight(0.0f) };
	const std::span<const FAtmosphereLocalLightDesc> Lit{ Lights.data(), Lights.size() };
	const FW2B2Camera Camera = []
	{
		FW2B2Camera Built;
		Built.Build(0.0f);
		return Built;
	}();

	const FAtmosphereFrameDesc Phase0 = W2B2MakeFrame(Camera, 0.0f, 0u, false, false, 0.9f, 1.0f, Lit);
	const FAtmosphereFrameDesc Phase1 = W2B2MakeFrame(Camera, 0.0f, 1u, false, false, 0.9f, 1.0f, Lit);
	Expect(Harness.RenderVolume(Phase0), "W2B.2: the jitter fixture's phase-0 frame was recorded");
	FW2B2Volume Scatter0;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelScatterExtinction(), Scatter0),
		"W2B.2: the phase-0 raw scatter was read back");
	Expect(Harness.RenderVolume(Phase1), "W2B.2: the jitter fixture's phase-1 frame was recorded");
	FW2B2Volume Scatter1;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelScatterExtinction(), Scatter1),
		"W2B.2: the phase-1 raw scatter was read back");

	FW2B2Volume Integrated0;
	FW2B2Volume Integrated1;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelIntegrated(), Integrated1),
		"W2B.2: the phase-1 integrated volume was read back");
	Expect(Harness.RenderVolume(Phase0), "W2B.2: the phase-0 frame was re-recorded for the energy check");
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelIntegrated(), Integrated0),
		"W2B.2: the phase-0 integrated volume was read back");

	double Difference = 0.0;
	double Sum0 = 0.0;
	double Sum1 = 0.0;
	double Energy0 = 0.0;
	double Energy1 = 0.0;
	for (std::size_t Index = 0; Index < Scatter0.Voxels.size(); ++Index)
	{
		Difference += std::fabs(static_cast<double>(W2B2Luminance(Scatter0.Voxels[Index]))
			- static_cast<double>(W2B2Luminance(Scatter1.Voxels[Index])));
		Sum0 += static_cast<double>(W2B2Luminance(Scatter0.Voxels[Index]));
		Sum1 += static_cast<double>(W2B2Luminance(Scatter1.Voxels[Index]));
		Energy0 += static_cast<double>(W2B2Luminance(Integrated0.Voxels[Index]));
		Energy1 += static_cast<double>(W2B2Luminance(Integrated1.Voxels[Index]));
	}
	const double RelativeEnergy = (Energy0 > 0.0) ? std::fabs((Energy1 - Energy0) / Energy0) : 1.0;
	std::printf("[W2B.2] halton-z on the GPU: scatter L1 difference %.4f over a total of %.4f, integrated "
				"energy drift %.3f%%\n",
		Difference, Sum0, 100.0 * RelativeEnergy);
	Expect(Sum0 > 0.0 && Difference > 1.0e-4 * Sum0,
		"W2B.2: HARD: two different `FrameIndex` values produce two measurably different scatter volumes -- "
		"the Halton Z jitter really moves the per-voxel depth sample inside its slice");
	Expect(RelativeEnergy < 0.05,
		"W2B.2: HARD: the jitter is a STRATIFICATION, not a brightness change: the integrated energy moves by "
		"less than 5% between two phases");
}

// ── J. The 3x3x1 spatial filter ────────────────────────────────────────────────────────────────────

inline void TestW2B2GpuSpatialFilter(FW2B2GpuHarness& Harness)
{
	const std::array<FAtmosphereLocalLightDesc, 1> Lights{ W2B2MakeLight(0.0f) };
	const std::span<const FAtmosphereLocalLightDesc> Lit{ Lights.data(), Lights.size() };
	const FW2B2Camera Camera = []
	{
		FW2B2Camera Built;
		Built.Build(0.0f);
		return Built;
	}();

	// J.1 -- the filter is ON: the raw scatter and the filtered volume of the SAME frame.
	const FAtmosphereFrameDesc Filtered = W2B2MakeFrame(Camera, 0.0f, 0u, false, false, 0.9f, 1.0f, Lit);
	Expect(Harness.RenderVolume(Filtered), "W2B.2: the filtered frame was recorded");
	FW2B2Volume Raw;
	FW2B2Volume FilteredVolume;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelScatterExtinction(), Raw),
		"W2B.2: the raw scatter volume was read back");
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelFiltered(), FilteredVolume),
		"W2B.2: the filtered volume was read back");

	std::uint32_t PeakX = 0u;
	std::uint32_t PeakY = 0u;
	std::uint32_t PeakZ = 0u;
	const float RawPeak = Raw.PeakColumn(PeakX, PeakY, PeakZ);
	const float FilteredPeak = FilteredVolume.LuminanceAt(PeakX, PeakY, PeakZ);
	const float RawNeighbour  = Raw.LuminanceAt(PeakX + 2u, PeakY, PeakZ);
	const float FilteredNeighbour = FilteredVolume.LuminanceAt(PeakX + 2u, PeakY, PeakZ);
	const float RawTv  = Raw.TotalVariation(PeakZ > 4u ? PeakZ - 4u : 0u, PeakZ + 5u);
	const float FilteredTv = FilteredVolume.TotalVariation(PeakZ > 4u ? PeakZ - 4u : 0u, PeakZ + 5u);
	std::printf("[W2B.2] spatial filter: peak %.5f -> %.5f, neighbour(+2) %.5f -> %.5f, total variation "
				"%.2f -> %.2f\n",
		static_cast<double>(RawPeak), static_cast<double>(FilteredPeak),
		static_cast<double>(RawNeighbour), static_cast<double>(FilteredNeighbour),
		static_cast<double>(RawTv), static_cast<double>(FilteredTv));
	Expect(FilteredPeak < RawPeak,
		"W2B.2: HARD: the peak voxel is LOWER after the filter (the energy really is spread, not rescaled)");
	Expect(FilteredNeighbour > RawNeighbour,
		"W2B.2: HARD: a voxel two texels away from the peak is BRIGHTER after the filter -- the 3x3x1 "
		"neighbourhood mean is what removes the single-voxel sparkle");
	Expect(FilteredTv < RawTv,
		"W2B.2: HARD: the total variation over the light's slab falls (that IS the noise the filter exists "
		"to remove)");

	// J.2 -- `SpatialFilterStrength == 0` is an EXACT identity: the strength really is a blend, and the
	// filter is a pass whose cost a caller can waive rather than a hard-wired blur.
	const FAtmosphereFrameDesc Bypass = W2B2MakeFrame(Camera, 0.0f, 0u, false, false, 0.9f, 0.0f, Lit);
	Expect(Harness.RenderVolume(Bypass), "W2B.2: the filter-bypass frame was recorded");
	FW2B2Volume RawBypass;
	FW2B2Volume BypassVolume;
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelScatterExtinction(), RawBypass),
		"W2B.2: the raw scatter of the bypass frame was read back");
	Expect(Harness.ReadVolume(Harness.Atmo->GetFroxelFiltered(), BypassVolume),
		"W2B.2: the filtered volume of the bypass frame was read back");
	double WorstIdentity = 0.0;
	for (std::size_t Index = 0; Index < BypassVolume.Voxels.size(); ++Index)
	{
		WorstIdentity = (std::max)(WorstIdentity, std::fabs(
			static_cast<double>(W2B2Luminance(BypassVolume.Voxels[Index]))
			- static_cast<double>(W2B2Luminance(RawBypass.Voxels[Index]))));
	}
	const double Scale = (RawPeak > 0.0f) ? static_cast<double>(RawPeak) : 1.0;
	std::printf("[W2B.2] spatial filter bypass: worst |filtered - raw| = %.3e (peak %.3e)\n", WorstIdentity,
		Scale);
	Expect(WorstIdentity < 1.0e-3 * Scale,
		"W2B.2: HARD: `SpatialFilterStrength == 0` reproduces the raw scatter exactly (the strength is a "
		"blend, not a rescale)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The suite entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The GPU half: installs `Platform` / `RHI` / `Render` / `Atmosphere`, creates a REAL headless
///        Vulkan device and runs the whole volumetric-fog closed loop on it.
inline void RunWave2BVolumetricFogGpuSuite()
{
	std::printf("[W2B.2] GPU half: booting a headless Vulkan device\n");
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// `Paths -> Config`, `Log -> Paths + Config`, `RHI -> Platform + Config + Log`,
	// `Render -> RHI + Platform + Log`: the batch names every runtime dependency the device stack declares.
	const std::array<std::string_view, 9> Batch{ "Paths", "Config", "Log", "Platform", "RHI", "Render",
		"ShaderProgram", "ShaderProgramCompiler",
		"Atmosphere" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("RHI") && Modules.IsInstalled("Render")
			&& Modules.IsInstalled("Atmosphere"),
		"W2B.2: Paths + Config + Log + Platform + RHI + Render + Atmosphere installed as one batch");
	if (!Modules.IsInstalled("RHI") || !Modules.IsInstalled("Render")
		|| !Modules.IsInstalled("Atmosphere"))
	{
		Modules.UninstallAll();
		return;
	}

	Maho::IPlatform* const     Platform = Maho::GetPlatform();
	IRHI* const                Rhi      = Maho::GetRHI();
	IRenderService* const      Render   = Maho::GetRenderService();
	IAtmosphereService* const  Atmo     = Maho::GetAtmosphere();
	Expect(Platform != nullptr && Rhi != nullptr && Render != nullptr && Atmo != nullptr,
		"W2B.2: Platform / RHI / RenderService / Atmosphere resolved across the DLL boundaries");
	if (Platform == nullptr || Rhi == nullptr || Render == nullptr || Atmo == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W2B.2 volumetric fog probe";
	WindowDesc.Width     = 128;
	WindowDesc.Height    = 128;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc), "W2B.2: the headless platform window was created");

	Maho::FWorkerPool Pool(2);
	const std::size_t FramesInFlight = 2;
	Expect(Rhi->InitializeForPlatform(FramesInFlight, Pool.GetParallelSlotCount()),
		"W2B.2: IRHI::InitializeForPlatform created a real headless Vulkan device");
	Expect(Rhi->IsInitialized() && Rhi->IsHeadless(),
		"W2B.2: the device reports initialized and HEADLESS");
	Expect(Render->Initialize(Pool, FramesInFlight),
		"W2B.2: IRenderService initialized (the GLSL -> SPIR-V bridge is live)");

	const std::uint64_t ValidationBefore = Rhi->GetValidationErrorCount();
	const std::uint64_t WarningsBefore   = Rhi->GetValidationWarningCount();

	FAtmosphereConfig Config;
	Config.Froxel.GridWidth  = KW2B2GridWidth;
	Config.Froxel.GridHeight = KW2B2GridHeight;
	Config.Froxel.GridDepth  = KW2B2GridDepth;
	Config.Froxel.NearMeters = 0.5f;
	Config.Froxel.FarMeters  = 2000.0f;
	Config.Froxel.bEnable    = true;
	// The CSM is NOT asked for: with `CascadeCount == 0` the volume runs unshadowed, which keeps every
	// assertion below a statement about the three-piece and not about a shadow atlas.
	Config.Csm.CascadeCount = 0u;

	FW2B2GpuHarness Harness;
	Expect(Harness.Create(*Rhi, *Atmo, Config),
		"W2B.2: HARD: Atmosphere::Initialize created the five Froxel volumes (raw scatter, filtered, TWO "
		"ping-pong history halves, integrated), the volume block ring, the light SSBO ring AND the seven "
		"compute pipelines -- which also means all SEVEN SHADERS COMPILED");
	if (!Atmo->IsInitialized())
	{
		Harness.Destroy();
		Render->Shutdown();
		Rhi->ShutdownDevice();
		Platform->DestroyWindow();
		Modules.UninstallAll();
		return;
	}

	TestW2B2GpuLocalLight(Harness);
	TestW2B2GpuTemporal(Harness);
	TestW2B2GpuReprojection(Harness);
	TestW2B2GpuJitter(Harness);
	TestW2B2GpuSpatialFilter(Harness);

	// The ping-pong really is a ping-pong: the index the module reports must be one of the two halves the
	// service hands out, and it must have flipped an odd/even number of times consistent with the frames.
	Expect(Harness.Atmo->GetFroxelHistoryIndex() <= 1u,
		"W2B.2: the history index is one of the two ping-pong halves");
	Expect(Harness.Atmo->GetFroxelHistory().IsValid() && Harness.Atmo->GetFroxelFiltered().IsValid(),
		"W2B.2: both new volumes are live after the whole closed loop");

	const FAtmosphereStats FinalStats = Harness.Atmo->GetStats();
	std::printf("[W2B.2] stats: %llu volume updates, %llu temporal resolves, %llu spatial filters, "
				"%llu history resets, %llu local lights injected\n",
		static_cast<unsigned long long>(FinalStats.FroxelUpdates),
		static_cast<unsigned long long>(FinalStats.FroxelTemporalResolves),
		static_cast<unsigned long long>(FinalStats.FroxelSpatialFilters),
		static_cast<unsigned long long>(FinalStats.FroxelHistoryResets),
		static_cast<unsigned long long>(FinalStats.LocalLightInjections));
	Expect(FinalStats.FroxelUpdates >= 14u,
		"W2B.2: HARD: every recorded volume went through the whole chain (the update counter advanced once "
		"per frame)");
	Expect(FinalStats.FroxelSpatialFilters == FinalStats.FroxelUpdates,
		"W2B.2: HARD: the 3x3x1 spatial filter ran on EVERY volume, i.e. it really sits between the scatter "
		"and the integration");

	Harness.Destroy();
	Render->Shutdown();
	Rhi->WaitIdle();

	// ── K. Zero validation errors / warnings for the whole device lifetime ────────────────────────
	const std::uint64_t Errors   = Rhi->GetValidationErrorCount() - ValidationBefore;
	const std::uint64_t Warnings = Rhi->GetValidationWarningCount() - WarningsBefore;
	std::printf("[W2B.2] Vulkan validation: %llu errors, %llu warnings over the whole volumetric-fog "
				"closed loop\n",
		static_cast<unsigned long long>(Errors), static_cast<unsigned long long>(Warnings));
	Expect(Errors == 0u,
		"W2B.2: HARD: 0 Vulkan Validation ERRORS across the whole multi-frame volumetric-fog closed loop");
	Expect(Warnings == 0u,
		"W2B.2: HARD: 0 Vulkan Validation WARNINGS across the whole multi-frame volumetric-fog closed loop");

	Rhi->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetAtmosphere() == nullptr,
		"W2B.2: every service was withdrawn on uninstall (no dangling pointer across the next suite)");
}

/// @brief The suite entry point the host calls once.
inline void RunWave2BVolumetricFogTests()
{
	std::printf("[W2B.2] volumetric-fog suite starting (previous checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);

	// ── Part 1: the appended contract, with NO device at all ───────────────────────────────────────
	TestW2B2Contract();

	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);
		const std::array<std::string_view, 1> Batch{ "Atmosphere" };
		Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Atmosphere"),
			"W2B.2: Atmosphere.dll installed STANDALONE (the whole CPU reference needs no device)");
		IAtmosphereService* const Atmo = Maho::GetAtmosphere();
		Expect(Atmo != nullptr,
			"W2B.2: GetAtmosphere() resolved the appended three-piece contract across the DLL boundary");
		if (Atmo != nullptr)
		{
			Expect(!Atmo->IsInitialized(),
				"W2B.2: with no device the service reports uninitialized (a cook process can still grade "
				"the whole reprojection / light / filter math)");
			const std::size_t BlocksBefore = Modules.InstalledCount();
			Expect(BlocksBefore >= 1u,
				"W2B.2: the standalone install really loaded the module (nothing was stubbed)");

			TestW2B2HaltonZJitter(*Atmo);
			TestW2B2Reprojection(*Atmo);
			TestW2B2LocalLightMath(*Atmo);
			TestW2B2CpuChain(*Atmo);

			Expect(!Atmo->GetFroxelHistory().IsValid() && !Atmo->GetFroxelFiltered().IsValid(),
				"W2B.2: no Froxel volume handle exists before the GPU half ran (a cook process allocates "
				"nothing)");
			const FAtmosphereStats Stats = Atmo->GetStats();
			Expect(Stats.FroxelTemporalResolves == 0u && Stats.FroxelSpatialFilters == 0u
					&& Stats.LocalLightInjections == 0u,
				"W2B.2: the three new counters start at zero (they count work, not intent)");
		}
		Modules.UninstallAll();
		Expect(Maho::GetAtmosphere() == nullptr,
			"W2B.2: UninstallAll unloaded Atmosphere.dll and withdrew the service");
	}

	std::printf("[W2B.2] CPU reference half done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 2: the real headless Vulkan device ───────────────────────────────────────────────────
	RunWave2BVolumetricFogGpuSuite();

	std::printf("[W2B.2] volumetric-fog suite finished (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave2B
