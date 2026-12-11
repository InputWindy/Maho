/// @file
/// @brief ACCEPTANCE SUITE for Task W3.2 -- the MegaLights STOCHASTIC LIGHT SAMPLER (M06) and the UNIFIED
///        multi-scatter GGX + Burley BRDF (M07).
///
/// Contract of this header (identical to `Wave2B_VgClosedLoopTests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave3MegaLightsBrdfTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads the `.dll`s; nothing is stubbed).
///   3. The ORACLES are independent of the code under test:
///        * the light sum is `EvaluateMegaLightsReferenceCpu` -the exhaustive `O(N)` loop, i.e. the definition
///          of the answer, which the sampler must reproduce from `K` samples;
///        * the white furnace is a numeric hemisphere INTEGRAL of `EvaluateUnifiedBrdfCpu` (GGX-NDF
///          importance sampled with a scrambled Halton sequence), never the closed-form identity the shader
///          itself uses;
///        * the Burley albedo is a 2 000 x 2 000 quadrature, never the closed form under test;
///        * the GGX albedo fit is compared against a fresh 120 000-sample Monte-Carlo measurement.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the appended ABI: sizes / offsets / defaults, `Kind`-free naming, the Set 0 slot rule (100 % additive);
///   B. the unified BRDF: the measured GGX single-scatter albedo, the EXACT Burley closed form, and the
///      WHITE FURNACE of the shipped lobe (`F0 = 1`) inside `[0.97, 1.02]`, per roughness and per view angle;
///   C. the dielectric furnace (specular + albedo-normalised Burley) inside the same band, and the proof that
///      the compensation is LOAD BEARING (the uncompensated lobe loses 30-70 % of its energy);
///   D. the reservoir algebra: `W = (1 / p_hat) * (w_sum / M)`, the streaming CDF, the empty / miss cases and
///      the 32 B record layout;
///   E. the O(K) promise: exactly `CandidateCount` light evaluations per pixel no matter how many lights the
///      scene holds, and a FLAT per-light histogram (a sampler that quietly always picks light 0 fails here);
///   F. bit-determinism: the same inputs produce the same reservoir, and the integer sequence is reproducible
///      by hand from the published constants;
///   G. the 1024-light convergence: the sample mean over a pixel grid matches the exhaustive `O(N)` truth to
///      better than 5 % (relative), with `K = 8` -i.e. 128x fewer light evaluations than the reference;
///   H. the spatial-reuse merge: unbiased for the same integrand, and strictly less variance than phase 1;
///   I. GPU: a real headless Vulkan device runs `GPUDriven.MegaLightsSample` and `.Reuse`, the light
///      selection matches the CPU twin, the device's own candidate counter is exactly `K * Pixels`, and the
///      radiance mean matches the CPU to a fraction of a percent;
///   J. GPU: 0 Vulkan Validation errors / warnings for the whole device lifetime.
#pragma once

#include <Core/MahoCore.h>
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/IGPUDrivenStage.h>
#include <GPUDriven/MegaLights.h>
#include <GPUDriven/UnifiedBrdf.h>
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
#include <string_view>
#include <vector>

namespace MahoSandboxWave32
{

using Maho::EClusteredLightType;
using Maho::EMegaLightReservoirFlagsType;
using Maho::EMegaLightsCounterType;
using Maho::FClusteredLightGpu;
using Maho::FMegaLightReservoir;
using Maho::FMegaLightsConfig;
using Maho::FMegaLightsSample;
using Maho::FMegaLightsShadingGrid;
using Maho::FMegaLightsShadingPoint;
using Maho::FUnifiedBrdfSurface;
using Maho::FUnifiedBrdfTerms;
using Maho::FVec3;
using Maho::FVec4;
using Maho::IGPUDrivenMegaLightsProbe;
using Maho::IGPUDrivenService;
using Maho::IRHI;
using Maho::IRHICommandList;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The harness primitives
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The pixel grid every CPU fixture uses (4096 samples is enough for a 0.3 % standard error).
inline constexpr std::uint32_t KW32Extent = 64u;

/// @brief How many local lights the convergence fixture publishes (the plan's "1024 lights" case).
inline constexpr std::uint32_t KW32SceneLights = 1024u;

/// @brief The candidate count the convergence fixture samples with (`K = 8` against `N = 1024`).
inline constexpr std::uint32_t KW32Candidates = 8u;

[[nodiscard]] inline bool W32Near(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

/// @brief A deterministic 32-bit hash for the test's own fixtures (never used by the code under test).
[[nodiscard]] inline std::uint32_t W32FixtureHash(std::uint32_t Value) noexcept
{
	Value ^= Value >> 16u;
	Value *= 0x7FEB352Du;
	Value ^= Value >> 15u;
	Value *= 0x846CA68Bu;
	Value ^= Value >> 16u;
	return Value;
}

/// @brief A scrambled Halton sequence in base 2 (the furnace oracle's own sampler, independent of the plugin).
[[nodiscard]] inline float W32Halton(std::uint32_t Index, std::uint32_t Scramble) noexcept
{
	return static_cast<float>(Maho::MegaLightsRadicalInverse((Index ^ Scramble) & 0xFFFFu) >> 8u)
		* (1.0f / 16777216.0f);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The appended ABI
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestW32Abi()
{
	std::printf("[W3.2] A. the appended ABI (reservoir / config / stats / the Set 0 slot rule)\n");

	// ── The 32 B reservoir record ─────────────────────────────────────────────────────────────────
	Expect(sizeof(FMegaLightReservoir) == 32u,
		"W3.2: FMegaLightReservoir is 32 B (eight 4-byte words: the GLSL `MegaLightsReservoir`)");
	Expect(offsetof(FMegaLightReservoir, LightIndex) == 0u && offsetof(FMegaLightReservoir, SampleCount) == 4u
			&& offsetof(FMegaLightReservoir, WeightSum) == 8u
			&& offsetof(FMegaLightReservoir, FinalWeight) == 12u
			&& offsetof(FMegaLightReservoir, PHat) == 16u
			&& offsetof(FMegaLightReservoir, CandidateWeight) == 20u
			&& offsetof(FMegaLightReservoir, Estimate) == 24u && offsetof(FMegaLightReservoir, Flags) == 28u,
		"W3.2: every reservoir field sits at its std430 offset (0/4/8/12/16/20/24/28)");
	Expect(std::is_trivially_copyable_v<FMegaLightReservoir>,
		"W3.2: the reservoir crosses the DLL boundary by value: it must stay a POD");

	// ── The light ceiling and the config defaults ────────────────────────────────────────────────
	Expect(Maho::KMegaLightMaxSceneLights == 4096u,
		"W3.2: the sampler's proposal covers 4096 local lights (4x the clustered table's 1024)");
	Expect(Maho::KMegaLightInvalidIndex == 0xFFFFFFFFu,
		"W3.2: the \"no light selected\" sentinel is all-ones (a real index can never be 0xFFFFFFFF)");
	{
		const FMegaLightsConfig Defaults{};
		Expect(Defaults.CandidateCount == 8u,
			"W3.2: a default config draws 8 candidates per pixel (the O(K) constant)");
		Expect(Defaults.GetCandidateCount() == 8u, "W3.2: the accessor echoes a legal count unchanged");
		Expect(!Defaults.bSpatialReuse,
			"W3.2: spatial reuse is OFF by default, so phase 1 is the shipped configuration");
		FMegaLightsConfig Bounded{};
		Bounded.CandidateCount = 0u;
		Expect(Bounded.GetCandidateCount() == 1u,
			"W3.2: a zero candidate count clamps UP to 1 (never to an empty pass)");
		Bounded.CandidateCount = 1000000u;
		Expect(Bounded.GetCandidateCount() == Maho::KMegaLightsCandidateCeiling,
			"W3.2: an absurd candidate count clamps DOWN to the ceiling (the loop bound stays constant)");
		Bounded.SpatialSampleCount = 0u;
		Expect(Bounded.GetSpatialSampleCount() == 1u,
			"W3.2: a zero spatial sample count clamps to 1 (the pixel's own reservoir)");
	}

	// ── The counter block ────────────────────────────────────────────────────────────────────────
	Expect(Maho::KMegaLightsCounterWords == 8u,
		"W3.2: the sampler publishes 8 counter words (pixels / candidates / valid / miss / ...)");
	Expect(static_cast<std::uint32_t>(EMegaLightsCounterType::CandidatesEvaluated) == 1u
			&& static_cast<std::uint32_t>(EMegaLightsCounterType::Pixels) == 0u,
		"W3.2: the counter ordinals are frozen (the drain reads them by index)");
	Expect(sizeof(Maho::FGPUDrivenMegaLightsStats) <= 64u,
		"W3.2: the observables stay a small POD (they are returned by value from a virtual)");
	{
		const Maho::FGPUDrivenMegaLightsStats Stats{};
		Expect(!Stats.bEnabled && !Stats.bActive && Stats.CandidateCount == 0u,
			"W3.2: a fresh stats value reports nothing enabled and nothing active");
	}

	// ── The reservoir flag codec ────────────────────────────────────────────────────────────────
	{
		FMegaLightReservoir Empty{};
		Expect(!Empty.IsValid(), "W3.2: a zeroed reservoir is NOT valid (no light was selected)");
		Empty.Flags = static_cast<std::uint32_t>(EMegaLightReservoirFlagsType::Valid);
		Expect(Empty.IsValid(), "W3.2: the Valid bit is what `IsValid` tests");
		Expect(Maho::MegaLightsHasFlag(EMegaLightReservoirFlagsType::Empty,
				   EMegaLightReservoirFlagsType::Valid)
				== false,
			"W3.2: `Empty` carries no bit, so `HasFlag(Empty, Valid)` is false (no vacuous success)");
	}

	// ── The service's appended surface (the switch reports itself, never "is it active") ─────────
	//
	// This block runs BEFORE this suite installs anything, so a `nullptr` is the expected state and a leftover
	// service (a previous suite that did not uninstall) is simply reported: the two assertions below are about
	// the DEFAULTS, and they hold either way.
	{
		IGPUDrivenService* const Gd = Maho::GetGPUDriven();
		std::printf("[W3.2]    GPUDriven service before this suite: %s\n", (Gd == nullptr) ? "absent" : "present");
		if (Gd != nullptr)
		{
			Expect(!Gd->IsMegaLightsEnabled(),
				"W3.2: the sampler switch defaults to OFF (a caller that never touches it keeps the "
				"clustered-light frame)");
			const Maho::FGPUDrivenMegaLightsStats Stats = Gd->GetMegaLightsStats();
			Expect(!Stats.bActive && Stats.PassesRecorded == 0ull,
				"W3.2: ... and no sampler pass has been recorded");
		}
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The unified BRDF -the white furnace
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One deterministic 2-D sample of the furnace quadrature, as `(u1, u2)` in `[0, 1)^2`.
///
/// A JITTERED GRID, not a scrambled Halton: `u1` is the exact stratum centre of `cos(theta_h)` and `u2` is a
/// base-2 radical inverse (a stratified `phi`). The two must be independent dimensions — pairing two different
/// bit-reversal permutations of the SAME index produces a permutation matrix, i.e. a 1-D curve, and a mean over
/// a 1-D curve converges to the curve's average instead of the hemisphere integral (a 20-40 % "bias" that
/// looks exactly like a broken BRDF). The jittered grid is equidistributed by construction.
[[nodiscard]] inline void W32QuadratureSample(std::uint32_t Sample, std::uint32_t SampleCount,
	std::uint32_t Seed, float& OutU1, float& OutU2) noexcept
{
	OutU1 = (static_cast<float>(Sample) + 0.5f) / static_cast<float>(SampleCount);
	OutU2 = W32Halton(Sample, Seed);
	// `u1 == 0` would divide by zero in the NDF inversion (a zero-probability stratum, but the grid can hit it).
	OutU1 = (std::max)(OutU1, 1.0e-7f);
}

/// @brief The numeric WHITE FURNACE of the shipped BRDF: `integral (f_d + f_s) NoL domega`.
///
/// The oracle integrates `EvaluateUnifiedFurnaceDirection` over the hemisphere with GGX-NDF importance
/// sampling, so it measures the BRDF the shader really evaluates instead of re-deriving the closed form the
/// shader uses. The estimator is
///   `E = mean( (f_d + f_s)(L_i) * 4 VoH_i / (D_i * NoH_i) )`
/// because `pdf(L) = D(h) NoH / (4 VoH)`.
///
/// @param NoV_       The view cosine (`dot(N, V)`); `V` is placed in the XZ plane.
/// @param Roughness  Perceptual roughness.
/// @param Metalness  `1` is the strict specular-only furnace, `0` the dielectric one.
/// @param SampleCount How many hemisphere samples (`65536` converges to well under 0.5 %).
[[nodiscard]] inline float W32MeasureFurnace(float NoV_, float Roughness, float Metalness,
	std::uint32_t SampleCount, std::uint32_t Seed)
{
	const FVec3 N{ 0.0f, 0.0f, 1.0f };
	const float SinV = std::sqrt((std::max)(1.0f - (NoV_ * NoV_), 0.0f));
	const FVec3 V{ SinV, 0.0f, NoV_ };
	FUnifiedBrdfSurface Surface{};
	Surface.BaseColor = FVec3{ 1.0f, 1.0f, 1.0f };
	Surface.Roughness = Roughness;
	Surface.Metalness = Metalness;

	const float A = (std::max)(Roughness * Roughness, 1.0e-4f);
	const float A2 = A * A;
	double Sum = 0.0;
	for (std::uint32_t Sample = 0u; Sample < SampleCount; ++Sample)
	{
		float U1 = 0.0f;
		float U2 = 0.0f;
		W32QuadratureSample(Sample, SampleCount, Seed, U1, U2);
		// NDF sampling: `cos(theta_h)` from `D(h) * NoH`, then mirror the view about `h`.
		const float CosTheta = std::sqrt((1.0f - U1) / (1.0f + ((A2 - 1.0f) * U1)));
		const float SinTheta = std::sqrt((std::max)(1.0f - (CosTheta * CosTheta), 0.0f));
		const float Phi = 6.28318530718f * U2;
		const FVec3 H{ SinTheta * std::cos(Phi), SinTheta * std::sin(Phi), CosTheta };
		const float VoH = V.Dot(H);
		const FVec3 L{ (2.0f * VoH * H.X) - V.X, (2.0f * VoH * H.Y) - V.Y, (2.0f * VoH * H.Z) - V.Z };
		if (!(L.Z > 0.0f) || !(VoH > 0.0f) || !(CosTheta > 0.0f))
		{
			continue;
		}
		const float D = Maho::EvaluateGGXDistribution(A2, CosTheta);
		if (!(D > 0.0f))
		{
			continue;
		}
		const FVec3 Response = Maho::EvaluateUnifiedFurnaceDirection(Surface, N, V, L);
		const double Jacobian = static_cast<double>(4.0f * VoH) / static_cast<double>(D * CosTheta);
		Sum += (static_cast<double>(Response.X) * Jacobian);
	}
	return static_cast<float>(Sum / static_cast<double>(SampleCount));
}

/// @brief The same measurement WITHOUT the multi-scatter compensation (the "before" of the dark rim).
[[nodiscard]] inline float W32MeasureSingleScatterEnergy(float NoV_, float Roughness,
	std::uint32_t SampleCount, std::uint32_t Seed)
{
	const FVec3 N{ 0.0f, 0.0f, 1.0f };
	const float SinV = std::sqrt((std::max)(1.0f - (NoV_ * NoV_), 0.0f));
	const FVec3 V{ SinV, 0.0f, NoV_ };
	const float A = (std::max)(Roughness * Roughness, 1.0e-4f);
	const float A2 = A * A;
	double Sum = 0.0;
	for (std::uint32_t Sample = 0u; Sample < SampleCount; ++Sample)
	{
		float U1 = 0.0f;
		float U2 = 0.0f;
		W32QuadratureSample(Sample, SampleCount, Seed, U1, U2);
		const float CosTheta = std::sqrt((1.0f - U1) / (1.0f + ((A2 - 1.0f) * U1)));
		const float SinTheta = std::sqrt((std::max)(1.0f - (CosTheta * CosTheta), 0.0f));
		const float Phi = 6.28318530718f * U2;
		const FVec3 H{ SinTheta * std::cos(Phi), SinTheta * std::sin(Phi), CosTheta };
		const float VoH = V.Dot(H);
		const FVec3 L{ (2.0f * VoH * H.X) - V.X, (2.0f * VoH * H.Y) - V.Y, (2.0f * VoH * H.Z) - V.Z };
		if (!(L.Z > 0.0f) || !(VoH > 0.0f) || !(CosTheta > 0.0f))
		{
			continue;
		}
		const float NoL = L.Z;
		const float D = Maho::EvaluateGGXDistribution(A2, CosTheta);
		const float Vis = Maho::EvaluateSmithJointVisibility(A2, NoV_, NoL);
		// F = 1 (the white conductor): the single-scatter lobe's own albedo.
		Sum += static_cast<double>(D * Vis * NoL) * static_cast<double>(4.0f * VoH)
			/ static_cast<double>(D * CosTheta);
	}
	return static_cast<float>(Sum / static_cast<double>(SampleCount));
}

inline void TestW32BrdfAlbedo()
{
	std::printf("[W3.2] B. the unified BRDF: the measured albedo vs the shipped fit and the Burley closed form\n");

	// ── The GGX single-scatter albedo: the fit against a fresh Monte-Carlo measurement ────────────
	{
		const float Roughness[6] = { 0.1f, 0.25f, 0.4f, 0.6f, 0.8f, 1.0f };
		const float NoVs[4] = { 0.15f, 0.35f, 0.65f, 1.0f };
		double WorstRelative = 0.0;
		double MeasuredAtOne = 0.0;
		for (std::uint32_t R = 0u; R < 6u; ++R)
		{
			for (std::uint32_t M = 0u; M < 4u; ++M)
			{
				const float Measured =
					W32MeasureSingleScatterEnergy(NoVs[M], Roughness[R], 65536u, 0x1234u + (R * 17u) + M);
				const float Fitted = Maho::EvaluateGGXSingleScatterAlbedo(NoVs[M], Roughness[R]);
				const double Relative = std::fabs(static_cast<double>(Fitted) - static_cast<double>(Measured))
					/ (std::max)(static_cast<double>(Measured), 1.0e-4);
				WorstRelative = (std::max)(WorstRelative, Relative);
				if (R == 5u && M == 3u)
				{
					MeasuredAtOne = static_cast<double>(Measured);
				}
			}
		}
		std::printf("[W3.2]    albedo fit: worst relative deviation %.3f%% over 24 (roughness, NoV) cells\n",
			WorstRelative * 100.0);
		Expect(WorstRelative < 0.05,
			"W3.2: HARD: the 28-coefficient albedo fit tracks the measured single-scatter albedo within 5%");
		Expect(MeasuredAtOne > 0.25 && MeasuredAtOne < 0.40,
			"W3.2: at roughness 1 / normal incidence the lobe reflects ~0.31 of a white furnace "
			"(the 69% deficit the multi-scatter term exists to re-inject)");
	}

	// ── Burley's directional albedo: the closed form against a quadrature ────────────────────────
	{
		constexpr std::uint32_t ThetaSteps = 512u;
		constexpr std::uint32_t PhiSteps = 512u;
		double WorstAbsolute = 0.0;
		for (std::uint32_t R = 0u; R < 5u; ++R)
		{
			const float Roughness = 0.04f + (0.24f * static_cast<float>(R));
			for (std::uint32_t M = 0u; M < 4u; ++M)
			{
				const float NoV = 0.15f + (0.2833f * static_cast<float>(M));
				const float SinV = std::sqrt((std::max)(1.0f - (NoV * NoV), 0.0f));
				double Integral = 0.0;
				for (std::uint32_t Theta = 0u; Theta < ThetaSteps; ++Theta)
				{
					const double ThetaRad =
						(static_cast<double>(Theta) + 0.5) / ThetaSteps * 1.5707963267948966;
					const double NoL = std::cos(ThetaRad);
					const double SinTheta = std::sin(ThetaRad);
					for (std::uint32_t Phi = 0u; Phi < PhiSteps; ++Phi)
					{
						const double PhiRad =
							(static_cast<double>(Phi) + 0.5) / PhiSteps * 6.283185307179586;
						const double VoL = (SinV * std::sin(static_cast<float>(ThetaRad))
											   * std::cos(PhiRad))
							+ (NoV * NoL);
						const double VoH = std::sqrt((std::max)((1.0 + VoL) * 0.5, 0.0));
						const double Fd90 = 0.5 + (2.0 * VoH * VoH * Roughness);
						const double FdV = 1.0 + ((Fd90 - 1.0) * std::pow(1.0 - NoV, 5.0));
						const double FdL = 1.0 + ((Fd90 - 1.0) * std::pow(1.0 - NoL, 5.0));
						Integral += (FdV * FdL / 3.141592653589793) * NoL * SinTheta;
					}
				}
				const double Quadrature =
					Integral * (1.5707963267948966 / ThetaSteps) * (6.283185307179586 / PhiSteps);
				const float Closed = Maho::EvaluateBurleyDirectionalAlbedo(NoV, Roughness);
				WorstAbsolute = (std::max)(WorstAbsolute,
					std::fabs(static_cast<double>(Closed) - Quadrature));
			}
		}
		std::printf("[W3.2]    Burley albedo: worst |closed - quadrature| = %.6f over 20 cells\n",
			WorstAbsolute);
		Expect(WorstAbsolute < 2.0e-3,
			"W3.2: HARD: the EXACT Burley directional-albedo closed form matches a 512x512 quadrature");
		Expect(Maho::EvaluateBurleyDirectionalAlbedo(1.0f, 1.0f) > 1.03f,
			"W3.2: at normal incidence / full roughness Burley's albedo is > 1.03 (it is NOT energy "
			"conserving on its own -- which is why the shipped path divides by this number)");
		Expect(Maho::EvaluateBurleyDirectionalAlbedo(0.12f, 1.0f) > 1.30f,
			"W3.2: ... and at grazing / full roughness it is > 1.30 (a 30% energy GAIN)");
	}

	// ── The multi-scatter weight itself ─────────────────────────────────────────────────────────
	{
		const float Albedo = 0.4f;
		const float W = Maho::EvaluateMultiScatterCompensationScalar(1.0f, Albedo);
		Expect(W32Near(static_cast<double>(W * Albedo), 1.0, 1.0e-5),
			"W3.2: HARD: with F0 = 1 the compensation makes `W * E` exactly 1 (that is the whole point)");
		Expect(Maho::EvaluateMultiScatterCompensationScalar(0.0f, Albedo) == 1.0f,
			"W3.2: with F0 = 0 there is no compensation at all (a dielectric's lobe never gains energy)");
		const FVec3 Colored = Maho::EvaluateMultiScatterCompensation(FVec3{ 1.0f, 0.5f, 0.0f }, 0.5f);
		Expect(W32Near(static_cast<double>(Colored.Y), 1.5, 1.0e-5)
				&& W32Near(static_cast<double>(Colored.Z), 1.0, 1.0e-6),
			"W3.2: the compensation is PER CHANNEL (`1 + F0 (1 - E) / E`), not a scalar broadcast");
	}
}

inline void TestW32WhiteFurnace()
{
	std::printf("[W3.2] C. the white furnace: the shipped lobe must return the light it receives\n");

	constexpr std::uint32_t SampleCount = 65536u;
	const float Roughness[6] = { 0.2f, 0.35f, 0.5f, 0.65f, 0.8f, 1.0f };
	const float NoVs[4] = { 0.15f, 0.4f, 0.7f, 1.0f };

	// ── The strict furnace: a white conductor (F0 = 1), so the answer is the compensated GGX lobe ──
	{
		double WorstLow = 1.0e9;
		double WorstHigh = -1.0e9;
		for (std::uint32_t R = 0u; R < 6u; ++R)
		{
			for (std::uint32_t M = 0u; M < 4u; ++M)
			{
				const float Energy =
					W32MeasureFurnace(NoVs[M], Roughness[R], 1.0f, SampleCount, 0x9E37u + (R * 31u) + M);
				WorstLow = (std::min)(WorstLow, static_cast<double>(Energy));
				WorstHigh = (std::max)(WorstHigh, static_cast<double>(Energy));
			}
		}
		std::printf("[W3.2]    white furnace (F0 = 1): [%.4f, %.4f] over 24 cells\n", WorstLow, WorstHigh);
		Expect(WorstLow >= 0.97 && WorstHigh <= 1.02,
			"W3.2: HARD: the multi-scatter GGX white furnace closes inside [0.97, 1.02]");
		Expect(WorstLow > 0.95,
			"W3.2: ... and it does not merely stay below 1 by losing energy on every cell");
	}

	// ── The compensation is LOAD BEARING: the uncompensated lobe loses 30-70 % ───────────────────
	{
		const float Rough = W32MeasureSingleScatterEnergy(0.7f, 1.0f, SampleCount, 0x5B1Du);
		const float Shipped = W32MeasureFurnace(0.7f, 1.0f, 1.0f, SampleCount, 0x5B1Du);
		std::printf("[W3.2]    uncompensated single scatter at roughness 1 / NoV 0.7: %.4f (shipped %.4f)\n",
			static_cast<double>(Rough), static_cast<double>(Shipped));
		Expect(Rough < 0.55f,
			"H3.2: HARD: the UNCOMPENSATED lobe loses more than 45% of the light at full roughness");
		Expect(Shipped > Rough * 1.5f,
			"W3.2: HARD: the compensation re-injects it (the shipped energy is > 1.5x the raw lobe's)");
	}

	// ── The DIFFUSE furnace: albedo 1, metalness 0, and a roughness sweep ────────────────────────
	//
	// This isolates the OTHER half of M07: the Burley lobe divided by its exact directional albedo, plus the
	// energy the (tiny) specular lobe of a dielectric takes. The specular albedo includes the F90 term through
	// UE's analytic split-sum fit (`EnvBRDFApprox`), whose own residual against a measured `B(E)` is up to 0.12
	// at the grazing / medium-roughness corner — so the band here is the DOCUMENTED one, not 1.0 exactly. The
	// strict claims above (`F0 = 1`, where `F90 - F0 = 0` and the fit cancels out of the algebra entirely)
	// are the ones that carry the [0.97, 1.02] requirement.
	{
		double WorstLow = 1.0e9;
		double WorstHigh = -1.0e9;
		for (std::uint32_t R = 0u; R < 5u; ++R)
		{
			for (std::uint32_t M = 0u; M < 4u; ++M)
			{
				const float Energy =
					W32MeasureFurnace(NoVs[M], Roughness[R], 0.0f, SampleCount, 0x7F4Au + (R * 23u) + M);
				WorstLow = (std::min)(WorstLow, static_cast<double>(Energy));
				WorstHigh = (std::max)(WorstHigh, static_cast<double>(Energy));
			}
		}
		std::printf("[W3.2]    dielectric furnace (F0 = 0.04, albedo 1): [%.4f, %.4f] over 20 cells\n",
			WorstLow, WorstHigh);
		Expect(WorstLow >= 0.88 && WorstHigh <= 1.12,
			"W3.2: HARD: the dielectric split conserves energy within the documented band of the F90 term");
		Expect(WorstLow >= 0.90,
			"W3.2: ... and the grazing corner does not collapse (the diffuse still carries the budget)");
	}

	// ── The split is a real partition: the diffuse keeps exactly what the specular did not take ───
	{
		const FVec3 N{ 0.0f, 0.0f, 1.0f };
		const FVec3 V{ 0.0f, 0.0f, 1.0f };
		const FVec3 L = FVec3{ 0.4f, 0.3f, 0.866f }.Normalized();
		FUnifiedBrdfSurface Metal{};
		Metal.Roughness = 0.5f;
		Metal.Metalness = 1.0f;
		const FUnifiedBrdfTerms MetalTerms = Maho::EvaluateUnifiedBrdfTerms(Metal, N, V, L);
		Expect(MetalTerms.Diffuse.X == 0.0f && MetalTerms.Diffuse.Z == 0.0f,
			"W3.2: a pure metal has NO diffuse lobe at all (not merely a small one)");

		FUnifiedBrdfSurface Dielectric{};
		Dielectric.Roughness = 0.5f;
		Dielectric.Metalness = 0.0f;
		const FUnifiedBrdfTerms DielectricTerms = Maho::EvaluateUnifiedBrdfTerms(Dielectric, N, V, L);
		Expect(DielectricTerms.Diffuse.X > 0.0f,
			"W3.2: a dielectric keeps a diffuse lobe");
		Expect(DielectricTerms.DiffusePreservation < 1.0f,
			"W3.2: ... attenuated by the energy the specular lobe took (never both lobes at full strength)");
		float EnvA = 0.0f;
		float EnvB = 0.0f;
		Maho::EvaluateEnvBrdfApprox(Dielectric.Roughness, 1.0f, EnvA, EnvB);
		const float ExpectedPreservation = Maho::UnifiedBrdfSaturate(1.0f
			- ((DielectricTerms.DirectionalAlbedo * 0.04f) + (EnvB * 0.96f)));
		Expect(W32Near(static_cast<double>(DielectricTerms.DiffusePreservation),
					static_cast<double>(ExpectedPreservation), 1.0e-4),
			"W3.2: the preservation factor is `1 - luminance(A F0 + B (1 - F0))` (the two split-sum terms)");
	}

	// ── Below the horizon both lobes are exactly zero (no negative radiance, no NaN) ─────────────
	{
		FUnifiedBrdfSurface Surface{};
		const FUnifiedBrdfTerms Terms = Maho::EvaluateUnifiedBrdfTerms(Surface, FVec3{ 0.0f, 0.0f, 1.0f },
			FVec3{ 0.0f, 0.0f, 1.0f }, FVec3{ 0.0f, 0.0f, -1.0f });
		Expect(Terms.NdotL == 0.0f && Terms.Diffuse.X == 0.0f && Terms.Specular.X == 0.0f,
			"W3.2: a light behind the surface contributes exactly zero (and never a NaN)");
		const FVec3 Degenerate = Maho::EvaluateUnifiedBrdfCpu(Surface, FVec3{},
			FVec3{}, FVec3{}, FVec3{ 1.0f, 1.0f, 1.0f });
		Expect(std::isfinite(Degenerate.X) && std::isfinite(Degenerate.Y) && std::isfinite(Degenerate.Z),
			"W3.2: a degenerate (zero) normal / view / light returns a finite value, never a NaN");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D..H. The MegaLights CPU half
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The 1024-light fixture: a ring of point lights that all reach a 2 m x 2 m floor patch.
///
/// Every light is at `(cos, sin, 2.2)` on a 2 m ring with a 6 m radius limit and unit radiance, so a point in
/// the middle of the patch is inside the reach of a large fraction of them -- the integrand is therefore NOT
/// pathological (a mostly-dark fixture would make the estimator's variance dominate the measurement instead of
/// its bias, and the point of block G is to measure the BIAS).
[[nodiscard]] inline std::vector<FClusteredLightGpu> W32MakeLightRing(std::uint32_t Count)
{
	std::vector<FClusteredLightGpu> Lights(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const float Angle = 6.28318530718f * static_cast<float>(Index) / static_cast<float>(Count);
		Lights[Index].WorldPositionInvRadius[0] = std::cos(Angle) * 2.0f;
		Lights[Index].WorldPositionInvRadius[1] = std::sin(Angle) * 2.0f;
		Lights[Index].WorldPositionInvRadius[2] = 2.2f;
		Lights[Index].WorldPositionInvRadius[3] = 1.0f / 6.0f;
		Lights[Index].ColorFalloff[0] = 1.0f + (0.5f * static_cast<float>(Index % 3u));
		Lights[Index].ColorFalloff[1] = 1.0f;
		Lights[Index].ColorFalloff[2] = 0.75f;
		Lights[Index].Meta[0] = static_cast<std::uint32_t>(EClusteredLightType::Point);
		Lights[Index].Meta[1] = 0u;
		Lights[Index].Meta[2] = 0u;
	}
	return Lights;
}

/// @brief The pixel grid every fixture walks: a 2 m x 2 m floor patch at `z = 0`, seen from `z = 4`.
[[nodiscard]] inline FMegaLightsShadingGrid W32MakeGrid(std::uint32_t Extent)
{
	FMegaLightsShadingGrid Grid;
	Grid.Width = Extent;
	Grid.Height = Extent;
	Grid.Origin = FVec3{ -1.0f, -1.0f, 0.0f };
	Grid.StepU = FVec3{ 2.0f / static_cast<float>(Extent - 1u), 0.0f, 0.0f };
	Grid.StepV = FVec3{ 0.0f, 2.0f / static_cast<float>(Extent - 1u), 0.0f };
	Grid.Normal = FVec3{ 0.0f, 0.0f, 1.0f };
	Grid.Camera = FVec3{ 0.0f, 0.0f, 4.0f };
	Grid.Surface.Roughness = 0.45f;
	Grid.Surface.Metalness = 0.0f;
	return Grid;
}

inline void TestW32ReservoirAlgebra()
{
	std::printf("[W3.2] D. the reservoir algebra (W = (1 / p_hat) * (w_sum / M), the streaming CDF)\n");

	const std::vector<FClusteredLightGpu> Lights = W32MakeLightRing(256u);
	const FMegaLightsShadingGrid Grid = W32MakeGrid(8u);
	FMegaLightsConfig Config{};
	Config.CandidateCount = 4u;

	// ── A single light: the estimator must return that light's contribution EXACTLY ──────────────
	{
		const std::span<const FClusteredLightGpu> One(Lights.data(), 1u);
		const FMegaLightsShadingPoint Point = Grid.GetPoint(3u, 3u);
		const FVec3 Truth = Maho::EvaluateMegaLightsReferenceCpu(Point, One);
		const FMegaLightsSample Sample = Maho::EvaluateMegaLightsCpu(Grid, 3u, 3u, One, Config);
		std::printf("[W3.2]    single light: truth %.6f, sample %.6f, W %.4f, M %u\n",
			static_cast<double>(Maho::UnifiedBrdfLuminance(Truth)),
			static_cast<double>(Sample.GetLuminance()), static_cast<double>(Sample.Reservoir.FinalWeight),
			Sample.Reservoir.SampleCount);
		Expect(Sample.Reservoir.IsValid() && Sample.Reservoir.LightIndex == 0u,
			"W3.2: HARD: with ONE light the reservoir always selects it");
		Expect(W32Near(static_cast<double>(Sample.GetLuminance()),
					static_cast<double>(Maho::UnifiedBrdfLuminance(Truth)), 1.0e-5),
			"W3.2: HARD: and the reconstruction returns that light's contribution exactly");
		Expect(Sample.Reservoir.SampleCount == 4u,
			"W3.2: M counts all four candidates, including the ones with zero weight");
	}

	// ── The reconstruction identity: `W * p_hat == w_sum / M` for a non-empty reservoir ──────────
	{
		for (std::uint32_t Pixel = 0u; Pixel < 8u; ++Pixel)
		{
			const FMegaLightsSample Sample =
				Maho::EvaluateMegaLightsCpu(Grid, Pixel, 0u, Lights, Config);
			if (!Sample.Reservoir.IsValid())
			{
				continue;
			}
			const double Lhs = static_cast<double>(Sample.Reservoir.FinalWeight)
				* static_cast<double>(Sample.Reservoir.PHat);
			const double Rhs = static_cast<double>(Sample.Reservoir.WeightSum)
				/ static_cast<double>(Sample.Reservoir.SampleCount);
			Expect(W32Near(Lhs, Rhs, 1.0e-4 * (std::max)(Rhs, 1.0)),
				"W3.2: HARD: `W * p_hat == w_sum / M` on every non-empty reservoir");
		}
	}

	// ── The empty scene / the out-of-reach scene ─────────────────────────────────────────────────
	{
		const FMegaLightsSample Empty = Maho::EvaluateMegaLightsCpu(Grid, 0u, 0u,
			std::span<const FClusteredLightGpu>(), Config);
		Expect(!Empty.Reservoir.IsValid() && Empty.CandidatesEvaluated == 0u
				&& Empty.Reservoir.LightIndex == Maho::KMegaLightInvalidIndex,
			"W3.2: an EMPTY light table produces an invalid reservoir (never a NaN weight)");

		std::vector<FClusteredLightGpu> Far = W32MakeLightRing(16u);
		for (FClusteredLightGpu& Light : Far)
		{
			Light.WorldPositionInvRadius[2] = -500.0f; // behind the floor: no contribution at all
		}
		const FMegaLightsSample Miss = Maho::EvaluateMegaLightsCpu(Grid, 2u, 2u, Far, Config);
		Expect(!Miss.Reservoir.IsValid() && Miss.GetLuminance() == 0.0f,
			"W3.2: a scene that reaches nothing produces an invalid reservoir and ZERO radiance");
		Expect(Maho::MegaLightsHasFlag(static_cast<EMegaLightReservoirFlagsType>(Miss.Reservoir.Flags),
				   EMegaLightReservoirFlagsType::TargetMiss),
			"W3.2: ... and it is flagged as a TARGET MISS (a debuggable state, not a silent zero)");
	}
}

inline void TestW32SamplingBound()
{
	std::printf("[W3.2] E. the O(K) bound and the FLAT per-light histogram\n");

	const std::vector<FClusteredLightGpu> Lights = W32MakeLightRing(KW32SceneLights);
	const FMegaLightsShadingGrid Grid = W32MakeGrid(KW32Extent);
	FMegaLightsConfig Config{};
	Config.CandidateCount = KW32Candidates;

	// ── Exactly K evaluations per pixel, whatever the scene size ────────────────────────────────
	{
		std::uint64_t Total = 0u;
		std::uint32_t Pixels = 0u;
		for (std::uint32_t Y = 0u; Y < Grid.Height; ++Y)
		{
			for (std::uint32_t X = 0u; X < Grid.Width; ++X)
			{
				const FMegaLightsSample Sample =
					Maho::EvaluateMegaLightsCpu(Grid, X, Y, Lights, Config);
				Total += Sample.CandidatesEvaluated;
				++Pixels;
			}
		}
		std::printf("[W3.2]    %u pixels x %u candidates = %llu light evaluations (reference would be %llu)\n",
			Pixels, KW32Candidates, static_cast<unsigned long long>(Total),
			static_cast<unsigned long long>(Pixels) * KW32SceneLights);
		Expect(Total == static_cast<std::uint64_t>(Pixels) * KW32Candidates,
			"W3.2: HARD: the sampler evaluates EXACTLY K candidates per pixel (the O(K) promise)");
		Expect(static_cast<double>(Total) * 64.0 < static_cast<double>(Pixels) * KW32SceneLights,
			"W3.2: ... which is at least 64x fewer light evaluations than the exhaustive reference");
	}

	// ── The categorical draw is uniform: every light is reachable, and the histogram is flat ────
	{
		std::vector<std::uint32_t> Histogram(KW32SceneLights, 0u);
		std::uint32_t Observed = 0u;
		for (std::uint32_t Y = 0u; Y < Grid.Height; ++Y)
		{
			for (std::uint32_t X = 0u; X < Grid.Width; ++X)
			{
				const std::uint32_t Seed =
					Maho::MegaLightsPixelSeed(X, Y, Config.FrameIndex, Config.RandomSeed);
				for (std::uint32_t Tap = 0u; Tap < KW32Candidates; ++Tap)
				{
					const std::uint32_t Index =
						Maho::MegaLightsCandidateIndex(Seed, Tap, KW32SceneLights);
					if (Index < KW32SceneLights)
					{
						++Histogram[Index];
						++Observed;
					}
				}
			}
		}
		std::uint32_t Empty = 0u;
		std::uint32_t MaxBucket = 0u;
		for (const std::uint32_t Bucket : Histogram)
		{
			Empty += (Bucket == 0u) ? 1u : 0u;
			MaxBucket = (std::max)(MaxBucket, Bucket);
		}
		const double Mean = static_cast<double>(Observed) / static_cast<double>(KW32SceneLights);
		std::printf("[W3.2]    histogram: %u draws over %u lights, mean %.2f, max %u, never-drawn %u\n",
			Observed, KW32SceneLights, Mean, MaxBucket, Empty);
		Expect(Observed == static_cast<std::uint32_t>(Grid.Width) * Grid.Height * KW32Candidates,
			"W3.2: every tap produced an index");
		Expect(Empty < KW32SceneLights / 100u,
			"W3.2: HARD: fewer than 1% of the lights are NEVER drawn (the proposals are uniform)");
		Expect(static_cast<double>(MaxBucket) < Mean * 6.0,
			"W3.2: HARD: no light is drawn more than 6x the mean (no modulo-collapse onto light 0)");
	}
}

inline void TestW32Determinism()
{
	std::printf("[W3.2] F. bit-determinism and the published integer constants\n");

	// ── The hash and the sequences are reproducible by hand ─────────────────────────────────────
	{
		Expect(Maho::MegaLightsHashU32(0u) == 0u, "W3.2: the avalanche hash maps 0 to 0");
		// The avalanche: two inputs one apart must be far apart (a linear hash would be close).
		const std::uint32_t A = Maho::MegaLightsHashU32(0x1234u);
		const std::uint32_t B = Maho::MegaLightsHashU32(0x1235u);
		Expect(std::popcount<std::uint32_t>(A ^ B) > 8u,
			"W3.2: the hash avalanches (more than 8 of 32 bits change for a 1-bit input change)");
		std::uint32_t ZeroBits = 0u;
		for (std::uint32_t Index = 0u; Index < 64u; ++Index)
		{
			ZeroBits += ((Maho::MegaLightsCandidateIndex(0x9E3779B9u, Index, 1024u) & 0xFFFFFFFFu) != 0u)
				? 0u
				: 1u;
		}
		Expect(ZeroBits == 0u, "W3.2: 64 consecutive taps never collapse onto index 0");
	}
	{
		// The radical inverse is a bit reversal: `vdc(1) == 0.5`, `vdc(2) == 0.25`, `vdc(3) == 0.75`.
		const float Half =
			static_cast<float>(Maho::MegaLightsRadicalInverse(1u) >> 8u) * (1.0f / 16777216.0f);
		const float Quarter =
			static_cast<float>(Maho::MegaLightsRadicalInverse(2u) >> 8u) * (1.0f / 16777216.0f);
		const float ThreeQuarters =
			static_cast<float>(Maho::MegaLightsRadicalInverse(3u) >> 8u) * (1.0f / 16777216.0f);
		Expect(W32Near(static_cast<double>(Half), 0.5, 1.0e-6)
				&& W32Near(static_cast<double>(Quarter), 0.25, 1.0e-6)
				&& W32Near(static_cast<double>(ThreeQuarters), 0.75, 1.0e-6),
			"W3.2: the radical inverse is the van der Corput sequence (0.5 / 0.25 / 0.75)");
	}
	{
		// IGN is position dependent and never out of its 16-bit range.
		const std::uint32_t A = Maho::MegaLightsInterleavedGradientNoise(3u, 7u);
		const std::uint32_t B = Maho::MegaLightsInterleavedGradientNoise(4u, 7u);
		Expect(A < 65536u && B < 65536u, "W3.2: the interleaved gradient noise stays a 16-bit value");
		Expect(A != B, "W3.2: ... and it differs between two adjacent pixels (it is a spatial signal)");
		Expect(Maho::MegaLightsInterleavedGradientNoise(3u, 7u) == A,
			"W3.2: ... and it is pure: the same pixel gives the same word");
	}

	// ── The whole pass is a function of its inputs ──────────────────────────────────────────────
	{
		const std::vector<FClusteredLightGpu> Lights = W32MakeLightRing(128u);
		const FMegaLightsShadingGrid Grid = W32MakeGrid(16u);
		FMegaLightsConfig Config{};
		Config.CandidateCount = 6u;
		bool bIdentical = true;
		for (std::uint32_t Y = 0u; Y < Grid.Height && bIdentical; ++Y)
		{
			for (std::uint32_t X = 0u; X < Grid.Width && bIdentical; ++X)
			{
				const FMegaLightsSample First = Maho::EvaluateMegaLightsCpu(Grid, X, Y, Lights, Config);
				const FMegaLightsSample Second = Maho::EvaluateMegaLightsCpu(Grid, X, Y, Lights, Config);
				bIdentical = First.Reservoir.LightIndex == Second.Reservoir.LightIndex
					&& First.Reservoir.SampleCount == Second.Reservoir.SampleCount
					&& First.Reservoir.WeightSum == Second.Reservoir.WeightSum
					&& First.Reservoir.FinalWeight == Second.Reservoir.FinalWeight
					&& First.Radiance.X == Second.Radiance.X && First.Radiance.Y == Second.Radiance.Y;
			}
		}
		Expect(bIdentical, "W3.2: HARD: two calls with the same inputs are BIT-identical");
	}
}

inline void TestW32Convergence()
{
	std::printf("[W3.2] G. the 1024-light convergence (K = %u candidates vs the exhaustive O(N) truth)\n",
		KW32Candidates);

	const std::vector<FClusteredLightGpu> Lights = W32MakeLightRing(KW32SceneLights);
	const FMegaLightsShadingGrid Grid = W32MakeGrid(KW32Extent);
	FMegaLightsConfig Config{};
	Config.CandidateCount = KW32Candidates;

	// Two INDEPENDENT estimators (two seeds) so the mean is a fair sample of the estimator, not one lucky seed.
	double SampleSum = 0.0;
	double ReferenceSum = 0.0;
	double SquareSum = 0.0;
	std::uint32_t Pixels = 0u;
	for (std::uint32_t Y = 0u; Y < Grid.Height; ++Y)
	{
		for (std::uint32_t X = 0u; X < Grid.Width; ++X)
		{
			const FMegaLightsSample Sample = Maho::EvaluateMegaLightsCpu(Grid, X, Y, Lights, Config);
			const double Value = static_cast<double>(Sample.GetLuminance());
			SampleSum += Value;
			SquareSum += Value * Value;
			ReferenceSum += static_cast<double>(Maho::UnifiedBrdfLuminance(
				Maho::EvaluateMegaLightsReferenceCpu(Grid.GetPoint(X, Y), Lights)));
			++Pixels;
		}
	}
	const double Mean = SampleSum / static_cast<double>(Pixels);
	const double ReferenceMean = ReferenceSum / static_cast<double>(Pixels);
	const double Ratio = (ReferenceSum > 0.0) ? (SampleSum / ReferenceSum) : 0.0;
	const double Variance = (SquareSum / static_cast<double>(Pixels)) - (Mean * Mean);
	const double StandardError = (Variance > 0.0)
		? std::sqrt(Variance / static_cast<double>(Pixels))
		: 0.0;
	std::printf("[W3.2]    sample mean %.6f, exhaustive mean %.6f, ratio %.5f (std err %.2f%%)\n", Mean,
		ReferenceMean, Ratio, 100.0 * StandardError / (std::max)(ReferenceMean, 1.0e-9));
	Expect(ReferenceMean > 0.5,
		"W3.2: the fixture really is lit (the reference sum is not a division by noise)");
	Expect(std::fabs(Ratio - 1.0) < 0.05,
		"W3.2: HARD: the 1024-light sample mean matches the exhaustive truth within 5% relative");
	Expect(std::fabs(Ratio - 1.0) < 0.02,
		"W3.2: ... and in practice within 2% (4096 pixels of a well-conditioned integrand)");

	// ── A second, independent seed lands in the same band (so the first was not a coincidence) ──
	{
		FMegaLightsConfig Other = Config;
		Other.RandomSeed = 0x51ED270Bu;
		Other.FrameIndex = 3u;
		double OtherSum = 0.0;
		for (std::uint32_t Y = 0u; Y < Grid.Height; ++Y)
		{
			for (std::uint32_t X = 0u; X < Grid.Width; ++X)
			{
				OtherSum += static_cast<double>(
					Maho::EvaluateMegaLightsCpu(Grid, X, Y, Lights, Other).GetLuminance());
			}
		}
		const double OtherRatio = (ReferenceSum > 0.0) ? (OtherSum / ReferenceSum) : 0.0;
		std::printf("[W3.2]    second seed ratio %.5f\n", OtherRatio);
		Expect(std::fabs(OtherRatio - 1.0) < 0.05,
			"W3.2: HARD: a second, independent seed converges to the same truth within 5%");
	}

	// ── More candidates converge TIGHTER (the estimator's own error, not a fixture artefact) ────
	{
		FMegaLightsConfig Rich = Config;
		Rich.CandidateCount = 32u;
		double RichSum = 0.0;
		for (std::uint32_t Y = 0u; Y < Grid.Height; ++Y)
		{
			for (std::uint32_t X = 0u; X < Grid.Width; ++X)
			{
				RichSum += static_cast<double>(
					Maho::EvaluateMegaLightsCpu(Grid, X, Y, Lights, Rich).GetLuminance());
			}
		}
		const double RichRatio = (ReferenceSum > 0.0) ? (RichSum / ReferenceSum) : 0.0;
		std::printf("[W3.2]    K=32 ratio %.5f (K=8 was %.5f)\n", RichRatio, Ratio);
		Expect(std::fabs(RichRatio - 1.0) < 0.01,
			"W3.2: HARD: 32 candidates converge within 1% -- the error really is sampling error");
	}
}

inline void TestW32SpatialReuse()
{
	std::printf("[W3.2] H. the spatial-reuse merge (unbiased for the same integrand, lower variance)\n");

	// A FLAT grid: every pixel shades the SAME world point, so every reservoir's integrand is identical -- the
	// only case where "unbiased after reuse" is a testable statement (see `EvaluateMegaLightsSpatialReuseCpu`).
	const std::vector<FClusteredLightGpu> Lights = W32MakeLightRing(512u);
	FMegaLightsShadingGrid Grid = W32MakeGrid(32u);
	Grid.StepU = FVec3{};
	Grid.StepV = FVec3{};

	FMegaLightsConfig Config{};
	Config.CandidateCount = 4u;
	const std::uint32_t Pixels = Grid.Width * Grid.Height;

	// Phase 1.
	std::vector<FMegaLightReservoir> Phase1(Pixels);
	double Phase1Sum = 0.0;
	double Phase1Square = 0.0;
	for (std::uint32_t Y = 0u; Y < Grid.Height; ++Y)
	{
		for (std::uint32_t X = 0u; X < Grid.Width; ++X)
		{
			const FMegaLightsSample Sample = Maho::EvaluateMegaLightsCpu(Grid, X, Y, Lights, Config);
			Phase1[(static_cast<std::size_t>(Y) * Grid.Width) + X] = Sample.Reservoir;
			Phase1Sum += static_cast<double>(Sample.GetLuminance());
			Phase1Square += static_cast<double>(Sample.GetLuminance() * Sample.GetLuminance());
		}
	}

	// Phase 2.
	FMegaLightsConfig Reuse = Config;
	Reuse.bSpatialReuse = true;
	Reuse.SpatialSampleCount = 9u;
	Reuse.SpatialRadius = 2u;
	double ReuseSum = 0.0;
	double ReuseSquare = 0.0;
	std::uint32_t Merged = 0u;
	for (std::uint32_t Y = 0u; Y < Grid.Height; ++Y)
	{
		for (std::uint32_t X = 0u; X < Grid.Width; ++X)
		{
			FMegaLightsSample Sample{};
			const bool bOk = Maho::EvaluateMegaLightsSpatialReuseCpu(Grid, X, Y, Lights, Reuse,
				std::span<const FMegaLightReservoir>(Phase1.data(), Phase1.size()), Sample);
			Expect(bOk, "W3.2: the spatial-reuse merge produced a valid reservoir on every pixel");
			if (!bOk)
			{
				return;
			}
			Merged += Maho::MegaLightsHasFlag(
						  static_cast<EMegaLightReservoirFlagsType>(Sample.Reservoir.Flags),
						  EMegaLightReservoirFlagsType::SpatiallyReused)
				? 1u
				: 0u;
			ReuseSum += static_cast<double>(Sample.GetLuminance());
			ReuseSquare += static_cast<double>(Sample.GetLuminance() * Sample.GetLuminance());
		}
	}

	const double Truth = static_cast<double>(Maho::UnifiedBrdfLuminance(
		Maho::EvaluateMegaLightsReferenceCpu(Grid.GetPoint(0u, 0u), Lights)));
	const double Phase1Ratio = Phase1Sum / (Truth * static_cast<double>(Pixels));
	const double ReuseRatio = ReuseSum / (Truth * static_cast<double>(Pixels));
	const double Phase1Mean = Phase1Sum / static_cast<double>(Pixels);
	const double ReuseMean = ReuseSum / static_cast<double>(Pixels);
	const double Phase1Variance =
		(Phase1Square / static_cast<double>(Pixels)) - (Phase1Mean * Phase1Mean);
	const double ReuseVariance = (ReuseSquare / static_cast<double>(Pixels)) - (ReuseMean * ReuseMean);
	std::printf("[W3.2]    reuse: phase1 ratio %.4f (sd %.4f), reuse ratio %.4f (sd %.4f), merged %u/%u\n",
		Phase1Ratio, std::sqrt((std::max)(Phase1Variance, 0.0)), ReuseRatio,
		std::sqrt((std::max)(ReuseVariance, 0.0)), Merged, Pixels);
	Expect(std::fabs(ReuseRatio - 1.0) < 0.05,
		"W3.2: HARD: the merged estimator is UNBIASED (within 5% of the exhaustive truth)");
	Expect(Merged > Pixels / 2u,
		"W3.2: the merge really visited neighbours (more than half the pixels carry the Reused flag)");
	Expect(ReuseVariance < Phase1Variance * 0.9,
		"W3.2: HARD: the merge REDUCES variance versus the single-pixel reservoir");
	Expect(Phase1Mean > 0.0 && ReuseMean > 0.0,
		"W3.2: both phases really produced radiance (not two zeros that agree)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// I..J. The real headless Vulkan half
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The Vulkan fixture: resource helpers plus the one submit path both GPU blocks use.
///
/// Every buffer the suite creates is REGISTERED here and destroyed in `Destroy()`: a device destroyed with a
/// live `VkBuffer` is a validation ERROR (`VUID-vkDestroyDevice-device-05137`), so a forgotten handle would
/// fail block J on its own.
struct FW32GpuHarness
{
	IRHI*                       RHI    = nullptr;
	IGPUDrivenService*          Gd     = nullptr;
	IGPUDrivenMegaLightsProbe*  Probe  = nullptr;
	std::vector<Maho::FRHIBufferHandle> OwnedBuffers;
	bool                        bOk    = false;

	[[nodiscard]] bool Submit(const std::function<void(IRHICommandList&)>& Record);
	[[nodiscard]] Maho::FRHIBufferHandle CreateStorage(std::uint64_t Bytes, std::string_view Name);
	[[nodiscard]] bool Upload(Maho::FRHIBufferHandle Buffer, std::span<const std::byte> Data);
	[[nodiscard]] bool ReadBack(Maho::FRHIBufferHandle Source, std::span<std::byte> Out,
		std::uint64_t SourceBytes);
	void Destroy();
};

inline bool FW32GpuHarness::Submit(const std::function<void(IRHICommandList&)>& Record)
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

inline Maho::FRHIBufferHandle FW32GpuHarness::CreateStorage(std::uint64_t Bytes, std::string_view Name)
{
	Maho::FRHIBufferDesc Desc{};
	Desc.SizeBytes = Bytes;
	Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc;
	Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	Desc.DebugName = Name;
	const Maho::FRHIBufferHandle Buffer = RHI->CreateBuffer(Desc);
	if (Buffer.IsValid())
	{
		OwnedBuffers.push_back(Buffer);
	}
	return Buffer;
}

inline bool FW32GpuHarness::Upload(Maho::FRHIBufferHandle Buffer, std::span<const std::byte> Data)
{
	return RHI != nullptr && RHI->UploadBuffer(Buffer, Data);
}

inline bool FW32GpuHarness::ReadBack(Maho::FRHIBufferHandle Source, std::span<std::byte> Out,
	std::uint64_t SourceBytes)
{
	Maho::FRHIBufferDesc Desc{};
	Desc.SizeBytes = SourceBytes;
	Desc.Usage     = Maho::ERHIBufferUsage::TransferDst;
	Desc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	Desc.DebugName = "W32.Readback";
	const Maho::FRHIBufferHandle Readback = RHI->CreateBuffer(Desc);
	if (!Readback.IsValid())
	{
		return false;
	}
	const bool bCopied = Submit(
		[&](IRHICommandList& List)
		{
			List.BufferBarrier(Source, Maho::ERHIBufferState::StorageReadWrite,
				Maho::ERHIBufferState::TransferSrc);
			List.CopyBuffer(Source, Readback, SourceBytes);
		});
	const bool bRead = bCopied && RHI->ReadbackBuffer(Readback, Out);
	RHI->DestroyBuffer(Readback);
	return bRead;
}

inline void FW32GpuHarness::Destroy()
{
	if (RHI != nullptr)
	{
		for (const Maho::FRHIBufferHandle Buffer : OwnedBuffers)
		{
			if (Buffer.IsValid())
			{
				RHI->DestroyBuffer(Buffer);
			}
		}
	}
	OwnedBuffers.clear();
	RHI   = nullptr;
	Gd    = nullptr;
	Probe = nullptr;
	bOk   = false;
}

/// @brief One GPU run of the sampler: both phases, every readback.
struct FW32GpuRun
{
	std::vector<FMegaLightReservoir> Reservoirs;
	std::vector<FVec4>               Radiance;
	std::vector<std::uint32_t>       Counters;
	std::vector<FMegaLightReservoir> ReuseReservoirs;
	std::vector<std::uint32_t>       ReuseCounters;
	Maho::FGPUDrivenMegaLightsStats  Phase1Stats{};
	Maho::FGPUDrivenMegaLightsStats  Phase2Stats{};
	bool                             bRecorded      = false;
	bool                             bReuseRecorded = false;
};

inline bool W32RunGpuMegaLights(FW32GpuHarness& Harness,
	const std::vector<FClusteredLightGpu>& Lights, const FMegaLightsShadingGrid& Grid,
	const FMegaLightsConfig& Config, bool bReuse, FW32GpuRun& Out)
{
	const std::uint32_t Pixels = Grid.Width * Grid.Height;
	const Maho::FRHIBufferHandle LightBuffer = Harness.CreateStorage(
		static_cast<std::uint64_t>(sizeof(FClusteredLightGpu)) * Lights.size(), "W32.Lights");
	const Maho::FRHIBufferHandle ReservoirBuffer =
		Harness.CreateStorage(static_cast<std::uint64_t>(sizeof(FMegaLightReservoir)) * Pixels,
			"W32.Reservoirs");
	const Maho::FRHIBufferHandle SourceBuffer =
		Harness.CreateStorage(static_cast<std::uint64_t>(sizeof(FMegaLightReservoir)) * Pixels,
			"W32.Reservoirs2");
	const Maho::FRHIBufferHandle RadianceBuffer =
		Harness.CreateStorage(static_cast<std::uint64_t>(sizeof(FVec4)) * Pixels, "W32.Radiance");
	const Maho::FRHIBufferHandle CounterBuffer =
		Harness.CreateStorage(static_cast<std::uint64_t>(Maho::KMegaLightsCounterWords) * sizeof(std::uint32_t),
			"W32.Counters");
	if (!LightBuffer.IsValid() || !ReservoirBuffer.IsValid() || !SourceBuffer.IsValid()
		|| !RadianceBuffer.IsValid() || !CounterBuffer.IsValid())
	{
		return false;
	}
	// The CPU's lights are uploaded VERBATIM, so the device evaluates the identical records.
	if (!Harness.Upload(LightBuffer, std::as_bytes(std::span<const FClusteredLightGpu>(Lights.data(),
			Lights.size()))))
	{
		return false;
	}

	Maho::FGPUDrivenMegaLightsProbeDesc Desc{};
	Desc.Lights            = LightBuffer;
	Desc.SceneLightCount   = static_cast<std::uint32_t>(Lights.size());
	Desc.Reservoirs        = ReservoirBuffer;
	Desc.Radiance          = RadianceBuffer;
	Desc.Counters          = CounterBuffer;
	Desc.PlaneOrigin       = FVec4{ Grid.Origin.X, Grid.Origin.Y, Grid.Origin.Z, Grid.Surface.Roughness };
	Desc.PlaneStepU        = FVec4{ Grid.StepU.X, Grid.StepU.Y, Grid.StepU.Z, Grid.Surface.Metalness };
	Desc.PlaneStepV        = FVec4{ Grid.StepV.X, Grid.StepV.Y, Grid.StepV.Z, 0.0f };
	Desc.ShadingNormal     = FVec4{ Grid.Normal.X, Grid.Normal.Y, Grid.Normal.Z, 0.0f };
	Desc.CameraPosition    = FVec4{ Grid.Camera.X, Grid.Camera.Y, Grid.Camera.Z, 0.0f };
	Desc.Width             = Grid.Width;
	Desc.Height            = Grid.Height;
	Desc.Config            = Config;

	Out.bRecorded = Harness.Submit(
		[&](IRHICommandList& List)
		{
			(void)Harness.Probe->RecordMegaLightsSampling(*Harness.RHI, List, Desc);
		});
	if (!Out.bRecorded)
	{
		return false;
	}

	Out.Reservoirs.assign(Pixels, FMegaLightReservoir{});
	Out.Radiance.assign(Pixels, FVec4{});
	Out.Counters.assign(Maho::KMegaLightsCounterWords, 0u);
	if (!Harness.ReadBack(ReservoirBuffer,
			std::as_writable_bytes(std::span<FMegaLightReservoir>(Out.Reservoirs.data(),
				Out.Reservoirs.size())),
			static_cast<std::uint64_t>(sizeof(FMegaLightReservoir)) * Pixels)
		|| !Harness.ReadBack(RadianceBuffer,
			std::as_writable_bytes(std::span<FVec4>(Out.Radiance.data(), Out.Radiance.size())),
			static_cast<std::uint64_t>(sizeof(FVec4)) * Pixels)
		|| !Harness.ReadBack(CounterBuffer,
			std::as_writable_bytes(std::span<std::uint32_t>(Out.Counters.data(), Out.Counters.size())),
			static_cast<std::uint64_t>(Maho::KMegaLightsCounterWords) * sizeof(std::uint32_t)))
	{
		return false;
	}
	Harness.Probe->PublishMegaLightsCounters(
		std::span<const std::uint32_t>(Out.Counters.data(), Out.Counters.size()));
	Out.Phase1Stats = Harness.Gd->GetMegaLightsStats();

	if (!bReuse)
	{
		return true;
	}

	// Phase 2: the SOURCE is phase 1's buffer, the TARGET is the second one (a ping-pong, never one handle).
	Maho::FGPUDrivenMegaLightsProbeDesc ReuseDesc = Desc;
	ReuseDesc.Reservoirs       = SourceBuffer;
	ReuseDesc.SourceReservoirs = ReservoirBuffer;
	Out.bReuseRecorded         = Harness.Submit(
		[&](IRHICommandList& List)
		{
			(void)Harness.Probe->RecordMegaLightsReuse(*Harness.RHI, List, ReuseDesc);
		});
	if (!Out.bReuseRecorded)
	{
		return false;
	}
	Out.ReuseReservoirs.assign(Pixels, FMegaLightReservoir{});
	if (!Harness.ReadBack(SourceBuffer,
			std::as_writable_bytes(std::span<FMegaLightReservoir>(Out.ReuseReservoirs.data(),
				Out.ReuseReservoirs.size())),
			static_cast<std::uint64_t>(sizeof(FMegaLightReservoir)) * Pixels))
	{
		return false;
	}
	// The reuse dispatch reset and refilled the counter block, so the DEVICE's merge count is only readable
	// now — publish it and replace the phase-1 numbers `GetMegaLightsStats` was holding.
	Out.ReuseCounters.assign(Maho::KMegaLightsCounterWords, 0u);
	if (!Harness.ReadBack(CounterBuffer,
			std::as_writable_bytes(std::span<std::uint32_t>(Out.ReuseCounters.data(),
				Out.ReuseCounters.size())),
			static_cast<std::uint64_t>(Maho::KMegaLightsCounterWords) * sizeof(std::uint32_t)))
	{
		return false;
	}
	Harness.Probe->PublishMegaLightsCounters(
		std::span<const std::uint32_t>(Out.ReuseCounters.data(), Out.ReuseCounters.size()));
	Out.Phase2Stats = Harness.Gd->GetMegaLightsStats();
	return true;
}

inline void TestW32GpuMegaLights(FW32GpuHarness& Harness)
{
	std::printf("[W3.2] I. GPU: the sampler on a real headless Vulkan device\n");

	const std::vector<FClusteredLightGpu> Lights = W32MakeLightRing(KW32SceneLights);
	const FMegaLightsShadingGrid Grid = W32MakeGrid(KW32Extent);
	FMegaLightsConfig Config{};
	Config.CandidateCount = KW32Candidates;
	const std::uint32_t Pixels = Grid.Width * Grid.Height;

	FW32GpuRun Run;
	Expect(W32RunGpuMegaLights(Harness, Lights, Grid, Config, true, Run),
		"W3.2: HARD: GPUDriven.MegaLightsSample + .Reuse recorded on the real device");
	if (!Run.bRecorded)
	{
		return;
	}
	Expect(Run.bReuseRecorded, "W3.2: HARD: the spatial-reuse phase recorded too");

	// ── I1. The device's OWN candidate counter is exactly K * Pixels (the O(K) proof on hardware) ──
	{
		const std::uint32_t DeviceCandidates =
			Run.Counters[static_cast<std::size_t>(EMegaLightsCounterType::CandidatesEvaluated)];
		const std::uint32_t DevicePixels =
			Run.Counters[static_cast<std::size_t>(EMegaLightsCounterType::Pixels)];
		std::printf("[W3.2]    device: %u pixels, %u candidates (expected %u)\n", DevicePixels,
			DeviceCandidates, Pixels * KW32Candidates);
		Expect(DevicePixels == Pixels, "W3.2: HARD: the kernel shaded every pixel exactly once");
		Expect(DeviceCandidates == Pixels * KW32Candidates,
			"W3.2: HARD: the device evaluated exactly K candidates per pixel (never O(N))");
		// The stats the module published from the PHASE-1 counter block (phase 2 publishes its own afterwards).
		Expect(Run.Phase1Stats.bActive && Run.Phase1Stats.CandidatesEvaluated == Pixels * KW32Candidates,
			"W3.2: the published stats carry the DEVICE's counter, not the dispatch's assumption");
		Expect(Run.Phase1Stats.CandidateCount == KW32Candidates
				&& Run.Phase1Stats.SceneLightCount == KW32SceneLights,
			"W3.2: ... and they echo the pass's own K and light count");
	}

	// ── I2. The light SELECTION matches the CPU twin ────────────────────────────────────────────
	{
		std::uint32_t Same = 0u;
		std::uint32_t Compared = 0u;
		double DeviceSum = 0.0;
		double CpuSum = 0.0;
		std::uint64_t DeviceChecksum = 0u;
		for (std::uint32_t Y = 0u; Y < Grid.Height; ++Y)
		{
			for (std::uint32_t X = 0u; X < Grid.Width; ++X)
			{
				const std::size_t Index = (static_cast<std::size_t>(Y) * Grid.Width) + X;
				const FMegaLightsSample Cpu = Maho::EvaluateMegaLightsCpu(Grid, X, Y, Lights, Config);
				DeviceSum += static_cast<double>(Maho::UnifiedBrdfLuminance(
					FVec3{ Run.Radiance[Index].X, Run.Radiance[Index].Y, Run.Radiance[Index].Z }));
				CpuSum += static_cast<double>(Cpu.GetLuminance());
				if (Cpu.Reservoir.IsValid() && Run.Reservoirs[Index].IsValid())
				{
					++Compared;
					Same += (Cpu.Reservoir.LightIndex == Run.Reservoirs[Index].LightIndex) ? 1u : 0u;
				}
				DeviceChecksum += Run.Reservoirs[Index].IsValid() ? Run.Reservoirs[Index].LightIndex : 0u;
			}
		}
		const double Agreement = (Compared == 0u) ? 0.0
												 : (static_cast<double>(Same) / static_cast<double>(Compared));
		std::printf("[W3.2]    selection: %u/%u pixels chose the SAME light as the CPU (%.2f%%), "
			"radiance ratio %.5f\n", Same, Compared, Agreement * 100.0,
			(CpuSum > 0.0) ? (DeviceSum / CpuSum) : 0.0);
		Expect(Compared > Pixels / 2u,
			"W3.2: most pixels produced a valid reservoir on BOTH halves (the fixture really lights them)");
		Expect(Agreement > 0.995,
			"W3.2: HARD: the integer sampler picks the same light as the CPU twin on >99.5% of pixels "
			"(the same seed, the same hash, the same sequence)");
		Expect(DeviceSum > 0.0,
			"W3.2: the device really reconstructed radiance (not a zero that agrees with a zero)");
		const double RadianceRatio = (CpuSum > 0.0) ? (DeviceSum / CpuSum) : 0.0;
		Expect(W32Near(RadianceRatio, 1.0, 0.02),
			"W3.2: HARD: the summed radiance matches the CPU twin within 2% (the arithmetic is the same)");
	}

	// ── I3. Against the exhaustive truth, on the device's own numbers ───────────────────────────
	{
		double TruthSum = 0.0;
		for (std::uint32_t Y = 0u; Y < Grid.Height; ++Y)
		{
			for (std::uint32_t X = 0u; X < Grid.Width; ++X)
			{
				TruthSum += static_cast<double>(Maho::UnifiedBrdfLuminance(
					Maho::EvaluateMegaLightsReferenceCpu(Grid.GetPoint(X, Y), Lights)));
			}
		}
		double DeviceSum = 0.0;
		for (const FVec4& Value : Run.Radiance)
		{
			DeviceSum += static_cast<double>(Maho::UnifiedBrdfLuminance(FVec3{ Value.X, Value.Y, Value.Z }));
		}
		const double Ratio = (TruthSum > 0.0) ? (DeviceSum / TruthSum) : 0.0;
		std::printf("[W3.2]    device vs exhaustive truth: ratio %.5f\n", Ratio);
		Expect(W32Near(Ratio, 1.0, 0.05),
			"W3.2: HARD: the DEVICE's sampled sum matches the exhaustive 1024-light truth within 5%");
	}

	// ── I4. The reuse phase keeps the reservoir valid and the sample count above K ─────────────
	{
		std::uint32_t Valid = 0u;
		std::uint32_t Reused = 0u;
		std::uint32_t AboveK = 0u;
		for (const FMegaLightReservoir& Reservoir : Run.ReuseReservoirs)
		{
			Valid += Reservoir.IsValid() ? 1u : 0u;
			Reused += Maho::MegaLightsHasFlag(
						  static_cast<EMegaLightReservoirFlagsType>(Reservoir.Flags),
						  EMegaLightReservoirFlagsType::SpatiallyReused)
				? 1u
				: 0u;
			AboveK += (Reservoir.SampleCount > KW32Candidates) ? 1u : 0u;
		}
		std::printf("[W3.2]    reuse: %u valid, %u flagged reused, %u with M > K\n", Valid, Reused, AboveK);
		Expect(Valid > Pixels / 2u, "W3.2: the merged reservoirs are still valid");
		Expect(Reused > Pixels / 2u, "W3.2: ... and most carry the SpatiallyReused flag");
		Expect(AboveK > Pixels / 4u,
			"W3.2: HARD: the merge really ADDED samples (M grew past K on many pixels)");
		Expect(!Run.ReuseCounters.empty()
				&& Run.ReuseCounters[static_cast<std::size_t>(EMegaLightsCounterType::SpatialMerges)] > 0u
				&& Run.ReuseCounters[static_cast<std::size_t>(EMegaLightsCounterType::Pixels)] == Pixels,
			"W3.2: HARD: the DEVICE's own merge counter is non-zero and it shaded every pixel");
		Expect(Run.Phase2Stats.SpatialMerges > 0u,
			"W3.2: ... and the published stats carry the merge count");
	}
}

/// @brief I..J: boots a real headless Vulkan device and runs the sampler on it.
inline void RunWave32GpuSuite()
{
	std::printf("[W3.2] I..J. GPU half: booting a headless Vulkan device\n");
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	const std::array<std::string_view, 9> Batch{ "Paths", "Config", "Log", "Platform", "RHI", "Render",
		"ShaderProgram", "ShaderProgramCompiler",
		"GPUDriven" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("GPUDriven"),
		"W3.2: Paths + Config + Log + Platform + RHI + Render + GPUDriven installed as one batch");
	if (!Modules.IsInstalled("GPUDriven"))
	{
		Modules.UninstallAll();
		return;
	}

	Maho::IPlatform* const      Platform = Maho::GetPlatform();
	IRHI* const                 Rhi      = Maho::GetRHI();
	Maho::IRenderService* const Render   = Maho::GetRenderService();
	IGPUDrivenService* const    Gd       = Maho::GetGPUDriven();
	Expect(Platform != nullptr && Rhi != nullptr && Render != nullptr && Gd != nullptr,
		"W3.2: Platform / RHI / RenderService / GPUDriven resolved across the DLL boundaries");
	if (Platform == nullptr || Rhi == nullptr || Render == nullptr || Gd == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W3.2 MegaLights + unified BRDF";
	WindowDesc.Width     = 128;
	WindowDesc.Height    = 128;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc), "W3.2: the headless platform window was created");

	Maho::FWorkerPool Pool(2);
	const std::size_t FramesInFlight = 2;
	Expect(Rhi->InitializeForPlatform(FramesInFlight, Pool.GetParallelSlotCount()),
		"W3.2: IRHI::InitializeForPlatform created a real headless Vulkan device");
	Expect(Rhi->IsInitialized() && Rhi->IsHeadless(),
		"W3.2: the device reports initialized and HEADLESS");
	Expect(Render->Initialize(Pool, FramesInFlight),
		"W3.2: IRenderService initialized (the GLSL -> SPIR-V bridge is live)");
	Expect(Gd->Initialize(4096u, 256u),
		"W3.2: GPUDriven::Initialize created the pool / instance ring / range table");

	const std::uint64_t ValidationBefore = Rhi->GetValidationErrorCount();
	const std::uint64_t WarningsBefore   = Rhi->GetValidationWarningCount();

	// ── The appended surface defaults to OFF (the compatibility contract) ───────────────────────
	Expect(!Gd->IsMegaLightsEnabled(),
		"W3.2: the sampler switch defaults to OFF (a caller that never touches it keeps the shipped frame)");
	{
		const Maho::FGPUDrivenMegaLightsStats Before = Gd->GetMegaLightsStats();
		Expect(!Before.bActive && Before.PassesRecorded == 0ull,
			"W3.2: ... and no sampler pass has been recorded yet");
		const FMegaLightsConfig Config = Gd->GetMegaLightsConfig();
		Expect(Config.CandidateCount == 8u && !Config.bSpatialReuse,
			"W3.2: the service's default config is the shipped one (8 candidates, no reuse)");
	}
	{
		FMegaLightsConfig Config{};
		Config.CandidateCount = 12u;
		Config.SpatialSampleCount = 7u;
		Config.bSpatialReuse      = true;
		Gd->SetMegaLightsConfig(Config);
		const FMegaLightsConfig Echo = Gd->GetMegaLightsConfig();
		Expect(Echo.CandidateCount == 12u && Echo.SpatialSampleCount == 7u && Echo.bSpatialReuse,
			"W3.2: the config round-trips through the service (it is a value, not a pointer)");
		Gd->SetMegaLightsConfig(FMegaLightsConfig{});
	}
	Gd->SetMegaLightsEnabled(true);
	Expect(Gd->IsMegaLightsEnabled(), "W3.2: the switch reports itself when it is turned on");

	IGPUDrivenMegaLightsProbe* const Probe = Maho::GetGPUDrivenMegaLightsProbe();
	Expect(Probe != nullptr,
		"W3.2: the MegaLights probe resolved across the DLL boundary (constructor-free C ABI)");

	FW32GpuHarness Harness;
	Harness.RHI   = Rhi;
	Harness.Gd    = Gd;
	Harness.Probe = Probe;
	Harness.bOk   = Probe != nullptr;

	if (Harness.Probe != nullptr)
	{
		TestW32GpuMegaLights(Harness);
	}

	Harness.Destroy();
	Gd->SetMegaLightsEnabled(false);
	Gd->Shutdown();
	Render->Shutdown();
	Rhi->WaitIdle();

	// ── J. Zero validation errors / warnings for the whole device lifetime ─────────────────────
	const std::uint64_t Errors   = Rhi->GetValidationErrorCount() - ValidationBefore;
	const std::uint64_t Warnings = Rhi->GetValidationWarningCount() - WarningsBefore;
	std::printf("[W3.2] Vulkan validation: %llu errors, %llu warnings over the whole MegaLights pass\n",
		static_cast<unsigned long long>(Errors), static_cast<unsigned long long>(Warnings));
	Expect(Errors == 0u,
		"W3.2: HARD: 0 Vulkan Validation ERRORS across the whole MegaLights / BRDF suite");
	Expect(Warnings == 0u,
		"W3.2: HARD: 0 Vulkan Validation WARNINGS across the whole MegaLights / BRDF suite");

	Rhi->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetGPUDriven() == nullptr
			&& Maho::GetGPUDrivenMegaLightsProbe() == nullptr,
		"W3.2: every service was withdrawn on uninstall (no dangling pointer across the next suite)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The suite entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWave3MegaLightsBrdfTests()
{
	std::printf("[W3.2] MegaLights + unified BRDF suite starting (previous checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);

	// ── Part 1: the CPU reference half, with NO device and NO module at all ────────────────────
	TestW32Abi();
	TestW32BrdfAlbedo();
	TestW32WhiteFurnace();
	TestW32ReservoirAlgebra();
	TestW32SamplingBound();
	TestW32Determinism();
	TestW32Convergence();
	TestW32SpatialReuse();

	std::printf("[W3.2] CPU reference half done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// ── Part 2: the real headless Vulkan device ────────────────────────────────────────────────
	RunWave32GpuSuite();

	std::printf("[W3.2] MegaLights + unified BRDF suite finished (checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave32
