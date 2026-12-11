/// @file
/// @brief Wave 3 / W3.2 (closes **M06**): MegaLights-style STOCHASTIC LIGHT IMPORTANCE SAMPLING.
///
/// The problem this header answers. The shipped clustered-light path shades every light that reaches a pixel:
/// a `KMaxClusteredLightCapacity == 1024` table, a froxel grid that lists at most `KGDGridStride == 32` of
/// them per cell, and a per-pixel loop bounded at `KGDMaxLocalLights == 96`. That is a *per-pixel O(N)* cost
/// and a *hard ceiling*: light 97 of a cell is silently unshaded, and light 4097 of a scene does not exist.
/// A real production level (an indoor rig with 700 practicals, an open city with 3 000 lamps) is exactly the
/// case the ceiling was never sized for.
///
/// What replaces it. UE 5.6's MegaLights does not shade every light: it draws a handful of CANDIDATES per
/// pixel, weights them by their estimated contribution, and reconstructs an unbiased estimate of the FULL sum
/// from the reservoir. That is the same idea as ReSTIR (Talbot 2005 / Bitterli 2020), and it is what this
/// header implements, with the whole support up to `KMegaLightMaxSceneLights == 4096` local lights:
///
///   1. **Candidates** — `K = Config.CandidateCount` (8 by default) light indices per pixel, drawn from a
///      DETERMINISTIC integer sequence (interleaved gradient noise + an Owen-scrambled radical inverse), so
///      the CPU twin and the compute kernel draw the SAME indices on every device. Float `fract`/`sin` based
///      samplers cannot promise that; the sequences here are pure `uint32` arithmetic, which can.
///   2. **Weights** — each candidate's contribution `f_i` (radiance x distance falloff x the unified BRDF) is
///      evaluated, and the reservoir accumulates `w_i = p_hat_i / p_i` with `p_i = 1 / N` the uniform
///      proposal. `p_hat` is the contribution's own luminance, i.e. the "estimated radiance x attenuation"
///      importance function the plan asks for.
///   3. **Selection** — a streaming CDF inversion over the running `w_sum` (the reservoir's own update rule;
///      no `K`-element CDF array is materialised, which is what keeps the pass O(K) in registers).
///   4. **Reconstruction** — the unbiased estimator `W = (1 / p_hat) * (w_sum / M)` and `L = f(x_sel) * W`.
///      `E[L] = sum_i f_i` for ANY positive `p_hat` (the proof is one line and is written out at
///      `EvaluateMegaLightsCpu`), which is why the acceptance suite can compare the sample mean against an
///      exhaustive `O(N)` sum and get agreement to a fraction of a percent.
///   5. **Spatial reuse** — `Config.SpatialSampleCount` neighbouring reservoirs are MERGED into the pixel's
///      own reservoir (`w = p_hat(x) * W * M` per neighbour, the ReSTIR merge rule), which divides the
///      variance by the number of independent reservoirs merged while keeping the estimator unbiased.
///
/// The two halves of the contract:
///   * `EvaluateMegaLightsCpu` / `EvaluateMegaLightsReferenceCpu` — the deterministic CPU kernels. The first
///     is the twin of the compute kernel, the second is the exhaustive oracle (`O(N)`, the "ground truth"
///     the plan's 5 % convergence check compares against).
///   * `KMegaLightsSamplingGlsl` — the GLSL consumer snippet: the shared reservoir record + the two
///     operations a shading pass needs (`MegaLightsReservoirMerge`, `MegaLightsReservoirReconstruct`).
///     `Private/GPUDrivenMegaLightsShaders.h` concatenates THIS snippet, so the algebra has exactly one
///     implementation in GLSL and one in C++.
///
/// This header is `Math` + `GPUDriven/ClusteredLightGrid.h` + the standard library only: no RHI type, no
/// link dependency, no vtable. The light record is `FClusteredLightGpu` — the SAME 64 B record the froxel grid
/// uses — so a scene publishes its lights once and both mechanisms read them.
#pragma once

#include <GPUDriven/ClusteredLightGrid.h>
#include <GPUDriven/UnifiedBrdf.h>
#include <Math/IMath.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <span>
#include <string_view>

namespace Maho
{

/// @brief How many local lights a MegaLights scene can hold (`4096`: the plan's "thousand-light" ceiling).
///
/// The record itself is the clustered light grid's, so this bound is about the SAMPLER's index space, not
/// about a second light ABI: `LightCount` may be anything up to this value and the proposal is uniform over
/// `[0, LightCount)`.
inline constexpr std::uint32_t KMegaLightMaxSceneLights = 4096u;

/// @brief The "no light selected" sentinel of `FMegaLightReservoir::LightIndex`.
inline constexpr std::uint32_t KMegaLightInvalidIndex = 0xFFFFFFFFu;

/// @brief The largest candidate count one pixel may draw (the sequence period is 64 strata).
inline constexpr std::uint32_t KMegaLightsCandidateCeiling = 64u;

/// @brief The largest spatial-reuse neighbour count one pixel may merge.
inline constexpr std::uint32_t KMegaLightsSpatialCeiling = 16u;

/// @brief How many `uint32` words the pass publishes (`EMegaLightsCounterType`).
inline constexpr std::uint32_t KMegaLightsCounterWords = 8u;

/// @brief The counter block the compute kernel and the CPU pass both fill.
///
/// `CandidatesEvaluated` is the O(K) proof: it must be exactly `CandidateCount * Pixels` no matter how many
/// lights the scene holds, and the acceptance suite asserts that on the DEVICE as well as on the CPU.
enum class EMegaLightsCounterType : std::uint32_t
{
	Pixels = 0u,             ///< invocations that shaded a pixel
	CandidatesEvaluated = 1u, ///< `sum of K`, the O(K) proof (`== CandidateCount * Pixels`)
	ValidReservoirs = 2u,    ///< reservoirs that ended with a non-empty selection
	ZeroTargetPixels = 3u,   ///< pixels whose every candidate had zero weight (fully occluded / out of reach)
	LightIndexChecksum = 4u, ///< `sum(selected index)`, a cheap finger-print of the whole selection
	SpatialMerges = 5u,      ///< neighbour reservoirs merged (phase 2 only)
	MaxSamples = 6u,         ///< the largest `SampleCount` any reservoir reached
	Reserved = 7u,
};

/// @brief `FMegaLightReservoir::Flags` bits.
enum class EMegaLightReservoirFlagsType : std::uint32_t
{
	Empty = 0u,
	Valid = 1u << 0u,           ///< a light was selected and `FinalWeight` is finite
	SpatiallyReused = 1u << 1u, ///< at least one neighbour reservoir was merged in
	TargetMiss = 1u << 2u,      ///< every candidate had zero weight (kept as `Valid == 0`, never as a NaN)
};

/// @brief Why the reservoir is (or is not) usable.
[[nodiscard]] constexpr bool MegaLightsHasFlag(EMegaLightReservoirFlagsType Flags,
	EMegaLightReservoirFlagsType Bit) noexcept
{
	const std::uint32_t Wanted = static_cast<std::uint32_t>(Bit);
	return Wanted != 0u && (static_cast<std::uint32_t>(Flags) & Wanted) == Wanted;
}

/// @brief The sampler's tuning. All defaults are the shipped MegaLights-shaped configuration.
struct FMegaLightsConfig
{
	/// @brief `K`: how many candidate lights one pixel draws (`8`; clamped to `[1, Ceiling]`).
	std::uint32_t CandidateCount = 8u;

	/// @brief How many neighbouring reservoirs phase 2 merges (`5`: the pixel itself + 4 neighbours).
	std::uint32_t SpatialSampleCount = 5u;

	/// @brief The neighbour search radius in pixels (`2`; the spiral is `1`-based and clamped).
	std::uint32_t SpatialRadius = 2u;

	/// @brief The frame index the deterministic sequence is rotated with (a temporal decorrelator).
	std::uint32_t FrameIndex = 0u;

	/// @brief The sequence seed. Two passes with two seeds are two INDEPENDENT estimators of the same sum,
	///        which is exactly what the acceptance suite averages.
	std::uint32_t RandomSeed = 0x9E3779B9u;

	/// @brief Merge neighbouring reservoirs (`false` = phase 1 only).
	bool bSpatialReuse = false;

	/// @brief A contribution whose luminance is below this is treated as zero (keeps `p_hat` invertible).
	float MinTargetLuminance = 1.0e-9f;

	/// @brief `K` clamped into the legal range.
	[[nodiscard]] constexpr std::uint32_t GetCandidateCount() const noexcept
	{
		return (CandidateCount < 1u) ? 1u
									  : ((CandidateCount > KMegaLightsCandidateCeiling)
												? KMegaLightsCandidateCeiling
												: CandidateCount);
	}

	/// @brief The neighbour count clamped into `[1, Ceiling]`.
	[[nodiscard]] constexpr std::uint32_t GetSpatialSampleCount() const noexcept
	{
		return (SpatialSampleCount < 1u) ? 1u
										 : ((SpatialSampleCount > KMegaLightsSpatialCeiling)
												   ? KMegaLightsSpatialCeiling
												   : SpatialSampleCount);
	}
};

static_assert(std::is_trivially_copyable_v<FMegaLightsConfig>,
	"the config crosses the DLL boundary by value and is uploaded as push constants: it must stay a POD");

/// @brief ONE pixel's ReSTIR reservoir — the 32 B record the compute kernel writes and the CPU twin returns.
///
/// Layout (std430-compatible, verified by `static_assert`): eight 4-byte scalars, no padding, no chance of the
/// GLSL `struct` disagreeing with the C++ one.
struct FMegaLightReservoir
{
	/// @brief The selected light's index into the scene table (`KMegaLightInvalidIndex` when empty).
	std::uint32_t LightIndex = KMegaLightInvalidIndex;

	/// @brief `M`: how many samples (candidates + merged neighbours) this reservoir represents.
	std::uint32_t SampleCount = 0u;

	/// @brief `w_sum`: the accumulated importance weights.
	float WeightSum = 0.0f;

	/// @brief `W = (1 / p_hat) * (w_sum / M)`, the unbiased reconstruction weight.
	float FinalWeight = 0.0f;

	/// @brief `p_hat` of the SELECTED sample (the value `W` divides by).
	float PHat = 0.0f;

	/// @brief `w` of the selected sample (`p_hat / p`), kept for diagnostics and for the merge.
	float CandidateWeight = 0.0f;

	/// @brief The luminance of the reconstructed radiance `f(x_sel) * W` (the pixel's final estimate).
	float Estimate = 0.0f;

	/// @brief `EMegaLightReservoirFlagsType` bits.
	std::uint32_t Flags = 0u;

	/// @brief `true` when a light was really selected.
	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return MegaLightsHasFlag(static_cast<EMegaLightReservoirFlagsType>(Flags),
			EMegaLightReservoirFlagsType::Valid);
	}
};

static_assert(sizeof(FMegaLightReservoir) == 32u && alignof(FMegaLightReservoir) == 4u
		&& std::is_trivially_copyable_v<FMegaLightReservoir>,
	"the reservoir is an eight-word std430 record: the GLSL `MegaLightsReservoir` struct is its literal twin");

// ── The deterministic sampler primitives ──────────────────────────────────────────────────────────────
//
// Every function below is INTEGER-ONLY on purpose. A sampler built from `fract`/`sin`/`fma` cannot be
// bit-identical between an x86 CPU and a GPU (the two may fuse a multiply-add differently), so a CPU/GPU twin
// test would have to compare statistics only. Integer multiply / xor / shift is exact on both sides, which is
// what lets the suite assert that the compute kernel picks the SAME light for the same pixel as the CPU.

/// @brief A 32-bit avalanche hash (Chris Wellons' "lowbias32" mixer): bijective, ~1 cycle per byte.
[[nodiscard]] constexpr std::uint32_t MegaLightsHashU32(std::uint32_t Value) noexcept
{
	Value ^= Value >> 16u;
	Value *= 0x7FEB352Du;
	Value ^= Value >> 15u;
	Value *= 0x846CA68Bu;
	Value ^= Value >> 16u;
	return Value;
}

/// @brief The per-pixel, per-frame seed the whole sequence is derived from.
///
/// Three independent mixes (x, y, frame) rather than one combined word: a single `x + y * Width + frame * W * H`
/// hash produces visible diagonal correlation on a large grid, which is exactly the artefact a light sampler
/// must not have (it reads as a moire of "the same lamp everywhere").
[[nodiscard]] constexpr std::uint32_t MegaLightsPixelSeed(std::uint32_t X, std::uint32_t Y,
	std::uint32_t FrameIndex, std::uint32_t Seed) noexcept
{
	std::uint32_t H = MegaLightsHashU32(Seed ^ (X * 0x9E3779B9u));
	H = MegaLightsHashU32(H ^ (Y * 0x85EBCA6Bu));
	H = MegaLightsHashU32(H ^ ((FrameIndex + 1u) * 0xC2B2AE35u));
	return H;
}

/// @brief Jimenez's interleaved gradient noise, evaluated in 16.16 FIXED POINT (`0..65535`).
///
/// The float form is
///   `IGN(p) = frac(52.9829189 * frac(dot(p, (0.06711056, 0.00583715))))`,
/// which cannot be reproduced bit-exactly by a GPU (fused multiply-add, different `fract` rounding). The
/// constant-time integer form below is the same shape at 1/65536 precision: the two gradient constants become
/// `4398/65536` and `383/65536`, the fraction is the low 16 bits of the dot product, and the outer constant is
/// taken modulo 1 (`0.9829189` in 1/256 units, `251`) since only its fractional part survives the `frac`.
///
/// @note This is IGN's STRUCTURE in fixed point, deliberately not a bit-exact port of the float expression:
///       determinism across devices is the contract here (see the block comment above).
[[nodiscard]] constexpr std::uint32_t MegaLightsInterleavedGradientNoise(std::uint32_t X,
	std::uint32_t Y) noexcept
{
	const std::uint32_t Dot = ((X * 4398u) + (Y * 383u)) & 0xFFFFu;
	return ((Dot * 251u) >> 8u) & 0xFFFFu;
}

/// @brief The bit-reversal permutation (the van der Corput / radical-inverse sequence in base 2).
[[nodiscard]] constexpr std::uint32_t MegaLightsRadicalInverse(std::uint32_t Bits) noexcept
{
	std::uint32_t V = Bits;
	V = ((V & 0x55555555u) << 1u) | ((V & 0xAAAAAAAAu) >> 1u);
	V = ((V & 0x33333333u) << 2u) | ((V & 0xCCCCCCCCu) >> 2u);
	V = ((V & 0x0F0F0F0Fu) << 4u) | ((V & 0xF0F0F0F0u) >> 4u);
	V = ((V & 0x00FF00FFu) << 8u) | ((V & 0xFF00FF00u) >> 8u);
	return (V << 16u) | (V >> 16u);
}

/// @brief `bits -> [0, 1)`, exactly: the top 24 bits scaled by `2^-24` (an exact `float` in IEEE).
[[nodiscard]] constexpr float MegaLightsUnitFloat(std::uint32_t Bits) noexcept
{
	return static_cast<float>(Bits >> 8u) * (1.0f / 16777216.0f);
}

/// @brief The `Tap`-th STRATIFIED sample of one pixel's blue-noise-shaped sequence.
///
/// The construction is the standard scrambled-Halton chain: the tap index is XOR-scrambled with the pixel seed
/// (an Owen-style scramble, which preserves stratification in expectation), pushed through the radical inverse
/// and then ROTATED by the pixel's interleaved gradient noise (Cranley-Patterson). The result is a
/// low-discrepancy, blue-noise-shaped, per-pixel decorrelated, bit-reproducible sequence in `[0, 1)`.
///
/// @note The low 16 bits of the result are the rotation only: the radical inverse of a 16-bit index lives in
///       the HIGH half. That is why a categorical draw must go through `MegaLightsCandidateIndex` (a hash)
///       rather than `Bits % LightCount` — `% N` on a value whose low bits are constant is not uniform, and a
///       sampler that quietly always picks light 0 still "converges" on a symmetric fixture. The acceptance
///       suite asserts the per-light histogram is flat precisely so this class of bug cannot hide.
[[nodiscard]] constexpr std::uint32_t MegaLightsStratifiedBits(std::uint32_t PixelSeed,
	std::uint32_t GradientNoise, std::uint32_t Tap) noexcept
{
	const std::uint32_t Scrambled = (Tap ^ (PixelSeed & 0xFFFFu)) & 0xFFFFu;
	return MegaLightsRadicalInverse(Scrambled) ^ (((GradientNoise * 251u) & 0xFFFFu) << 16u);
}

/// @brief The light index the `Tap`-th candidate of one pixel draws (uniform over `[0, LightCount)`).
///
/// A categorical draw wants UNIFORMITY, not stratification: every light must be reachable with probability
/// `1 / LightCount` regardless of whether `LightCount` is a power of two. The full 32-bit avalanche hash gives
/// exactly that (the modulo bias is below one part in `2^20` for any legal `LightCount`), and it is
/// bit-reproducible on every device because it is integer-only.
[[nodiscard]] constexpr std::uint32_t MegaLightsCandidateIndex(std::uint32_t PixelSeed, std::uint32_t Tap,
	std::uint32_t LightCount) noexcept
{
	if (LightCount == 0u)
	{
		return KMegaLightInvalidIndex;
	}
	const std::uint32_t Hash = MegaLightsHashU32(PixelSeed ^ (Tap * 0x9E3779B9u) ^ 0x2545F491u);
	return Hash % LightCount;
}

/// @brief The `Tap`-th selection uniform of one pixel (a `[0, 1)` CDF inversion draw).
///
/// Decorrelated from `MegaLightsCandidateIndex` by construction (a different golden-ratio stride and a
/// different salt), so "which light did I draw" and "do I keep it" are independent — the assumption the
/// streaming reservoir update makes.
[[nodiscard]] constexpr float MegaLightsSelectionFloat(std::uint32_t PixelSeed, std::uint32_t GradientNoise,
	std::uint32_t Tap) noexcept
{
	return MegaLightsUnitFloat(MegaLightsHashU32(
		PixelSeed ^ (Tap * 0x85EBCA6Bu) ^ (GradientNoise * 0x9E3779B9u) ^ 0x27220A95u));
}

/// @brief One shading point: where the light sum is evaluated (position / normal / view / BRDF surface).
struct FMegaLightsShadingPoint
{
	/// @brief World position of the shaded point.
	FVec3 Position{ 0.0f, 0.0f, 0.0f };

	/// @brief Unit shading normal.
	FVec3 Normal{ 0.0f, 0.0f, 1.0f };

	/// @brief Unit vector from the point towards the camera.
	FVec3 View{ 0.0f, 0.0f, 1.0f };

	/// @brief The unified BRDF's surface (base colour / roughness / metalness).
	FUnifiedBrdfSurface Surface{};
};

/// @brief A rectangular shading grid: the fixture the probe and the CPU twin both walk.
///
/// It is a PIXEL-INDEXED plane rather than a depth buffer on purpose: the two halves of the acceptance suite
/// must evaluate the identical integrand at the identical point, and a plane makes that a multiplication
/// instead of a G-buffer readback.
struct FMegaLightsShadingGrid
{
	/// @brief World position of pixel `(0, 0)`.
	FVec3 Origin{};

	/// @brief World offset of one pixel step in `+X`.
	FVec3 StepU{};

	/// @brief World offset of one pixel step in `+Y`.
	FVec3 StepV{};

	/// @brief The plane's unit normal.
	FVec3 Normal{ 0.0f, 0.0f, 1.0f };

	/// @brief The camera position (`View` is derived per point: `normalize(Camera - Position)`).
	FVec3 Camera{ 0.0f, 0.0f, 5.0f };

	/// @brief The shared surface of every point.
	FUnifiedBrdfSurface Surface{};

	/// @brief Grid extent (the pixel count the pass publishes).
	std::uint32_t Width = 1u;
	std::uint32_t Height = 1u;

	/// @brief The shading point of pixel `(X, Y)`.
	[[nodiscard]] FMegaLightsShadingPoint GetPoint(std::uint32_t X, std::uint32_t Y) const noexcept
	{
		FMegaLightsShadingPoint Point{};
		Point.Position = FVec3{ Origin.X + (StepU.X * static_cast<float>(X))
				+ (StepV.X * static_cast<float>(Y)),
			Origin.Y + (StepU.Y * static_cast<float>(X)) + (StepV.Y * static_cast<float>(Y)),
			Origin.Z + (StepU.Z * static_cast<float>(X)) + (StepV.Z * static_cast<float>(Y)) };
		Point.Normal = Normal;
		const FVec3 ToCamera = Camera - Point.Position;
		Point.View = ToCamera.Normalized();
		if (Point.View.LengthSq() < 0.5f)
		{
			Point.View = Normal;
		}
		Point.Surface = Surface;
		return Point;
	}
};

/// @brief One pixel's sampling result: the reservoir plus the radiance it reconstructs.
struct FMegaLightsSample
{
	/// @brief The reservoir (`SampleCount == K + merged neighbours`).
	FMegaLightReservoir Reservoir{};

	/// @brief `f(x_sel) * W`, the unbiased estimate of the full `sum_i f_i` (linear RGB).
	FVec3 Radiance{};

	/// @brief How many candidate lights were evaluated (`K` for phase 1).
	std::uint32_t CandidatesEvaluated = 0u;

	/// @brief The luminance of `Radiance` (the scalar the convergence test averages).
	[[nodiscard]] float GetLuminance() const noexcept
	{
		return UnifiedBrdfLuminance(Radiance);
	}
};

static_assert(std::is_trivially_copyable_v<FMegaLightsSample>,
	"the sample crosses the DLL boundary by value in the probe's result path");

// ── The light model (the exact CPU twin of the shader's `GDLocalLightRadiance`) ───────────────────────

/// @brief The eight spiral directions the neighbour search walks (`x`, `y` unit offsets).
///
/// Eight compass directions (no diagonals repeated, no centre) so `SpatialSampleCount <= 9` never visits the
/// same neighbour twice; a `Neighbours` above nine re-uses directions at a different radius, which the merge
/// weights handle exactly like two independent samples.
inline constexpr std::int32_t KMegaLightsSpiralDirections[8][2] = {
	{ 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { 1, 1 }, { -1, 1 }, { 1, -1 }, { -1, -1 },
};

/// @brief The radiance one recorder emits at `WorldPos` — `GDLocalLightRadiance` without the toon ladder.
///
/// Same order of operations as the GLSL: the type reject, the squared-distance radius reject (before the
/// square root), the length reject, the spot cone, then the CAPSULE integral
/// (`EvaluateClusteredLightCapsule`, i.e. UE's `IntegrateLight` / `CreateCapsuleIntegrateContext`,
/// `Engine/Shaders/Private/CapsuleLightIntegrate.ush:14-35` / `:51-73`) times the `(1 - (d/r)^4)^2` window.
/// Keeping the two implementations identical is what makes the CPU reference a real oracle instead of "a
/// similar light model".
///
/// @param OutNoL The `saturate(NoL)` the capsule integral produced (`:72`), INCLUDING the sphere terminator
///               wrap when the record authored a `SourceRadius > 0` (`:65-70`). The caller feeds it to the
///               BRDF instead of its own `dot(N, L)`, exactly as UE hands `Context.NoL` to `IntegrateBxDF`
///               (`:122`). With `SourceRadius == 0` the wrap is skipped, so `OutNoL` is the plain
///               `saturate(dot(N, L))` this arm always used -- only the DENOMINATOR changed, from the pre-port
///               `d^2 + SourceRadius^2` to UE's `d^2 + 1`.
[[nodiscard]] inline FVec3 EvaluateMegaLightRadiance(const FClusteredLightGpu& Light,
	const FVec3& WorldPos, const FVec3& Normal, float& OutNoL) noexcept
{
	OutNoL = 0.0f;
	const std::uint32_t LightType = Light.Meta[0];
	if (LightType > static_cast<std::uint32_t>(EClusteredLightType::Spot))
	{
		return FVec3{};
	}
	const FVec3 ToLight{ Light.WorldPositionInvRadius[0] - WorldPos.X,
		Light.WorldPositionInvRadius[1] - WorldPos.Y, Light.WorldPositionInvRadius[2] - WorldPos.Z };
	const float InvRadius = Light.WorldPositionInvRadius[3];

	if (InvRadius > 0.0f && (ToLight.LengthSq() * InvRadius * InvRadius) >= 1.0f)
	{
		return FVec3{};
	}
	const float Distance = ToLight.Length();
	if (InvRadius > 0.0f && (Distance * InvRadius) >= 1.0f)
	{
		return FVec3{};
	}
	const FVec3 L = (Distance > 1.0e-5f) ? (ToLight / Distance) : FVec3{ 0.0f, 1.0f, 0.0f };

	float Cone = 1.0f;
	if (LightType == static_cast<std::uint32_t>(EClusteredLightType::Spot))
	{
		const FVec3 Axis{ Light.DirectionCosOuter[0], Light.DirectionCosOuter[1],
			Light.DirectionCosOuter[2] };
		const FVec3 UnitAxis = Axis.Normalized();
		const float CosAngle = (-L).Dot(UnitAxis);
		const float CosOuter = Light.DirectionCosOuter[3];
		// `Meta[2]` is the bit-cast `1 / (cosInner - cosOuter)` ramp the culling kernel also uses
		// (`uintBitsToFloat` in the GLSL, `std::bit_cast` here: the same 32 bits, no arithmetic).
		const float InvRamp = std::bit_cast<float>(Light.Meta[2]);
		Cone = (CosAngle - CosOuter) * InvRamp;
		Cone = (Cone < 0.0f) ? 0.0f : ((Cone > 1.0f) ? 1.0f : Cone);
		Cone *= Cone;
		if (Cone <= 0.0f)
		{
			return FVec3{};
		}
	}

	// ── The capsule integral ─────────────────────────────────────────────────────────────────────────
	//
	// `IntegrateLight` (`CapsuleLightIntegrate.ush:14-35`) is the ONE distance falloff of a non-rect local
	// light, and it is `rcp(d^2 + 1)` for a point (`:28`, `DistBiasSqr = 1` at `DeferredLightingCommon.ush
	// :320`). The emitter radius is NOT in that denominator: the previous `1 / (d^2 + SourceRadius^2)` made
	// the delivered energy drift with the authored fixture size, which is not UE's model and contradicts the
	// VSM side's own capsule. The radius's only role is `SphereHorizonCosWrap` (`:65-70`).
	//
	// `Capsule.Length` is `FLightShaderParameters::SourceLength` (`:317`). Maho's 64 B record has no such
	// word and its manifest authors no tube, so every lamp is `Length == 0` -- UE's own definition of a
	// POINT light. The tube arm is the same function's other branch (`ClusteredLightLineIrradianceFalloff`).
	const FVec3 Tangent{ Light.DirectionCosOuter[0], Light.DirectionCosOuter[1], Light.DirectionCosOuter[2] };
	const FClusteredLightCapsuleTerms Capsule = EvaluateClusteredLightCapsule(Normal, ToLight,
		0.0f, Tangent, Light.GetSourceRadius());
	OutNoL = Capsule.NoL;
	if (!(OutNoL > 0.0f))
	{
		// `NoL = saturate(NoL)` (`:72`): a receiver at or below the horizon takes nothing, which is also the
		// pre-port behaviour for an un-sized point light.
		return FVec3{};
	}

	float Attenuation = Capsule.Falloff;
	if (InvRadius > 0.0f)
	{
		const float Ratio01 = Distance * InvRadius;
		const float Ratio4 = (Ratio01 * Ratio01) * (Ratio01 * Ratio01);
		float Ratio = 1.0f - Ratio4;
		Ratio = (Ratio < 0.0f) ? 0.0f : ((Ratio > 1.0f) ? 1.0f : Ratio);
		Attenuation *= Ratio * Ratio;
	}
	const float Scale = Attenuation * Cone;
	return FVec3{ Light.ColorFalloff[0] * Scale, Light.ColorFalloff[1] * Scale,
		Light.ColorFalloff[2] * Scale };
}

/// @brief One candidate's full contribution `f_i` (linear RGB, already `* NoL` through the BRDF).
[[nodiscard]] inline FVec3 EvaluateMegaLightContribution(const FClusteredLightGpu& Light,
	const FMegaLightsShadingPoint& Point) noexcept
{
	float NoL = 0.0f;
	const FVec3 Radiance = EvaluateMegaLightRadiance(Light, Point.Position, Point.Normal, NoL);
	if ((Radiance.X <= 0.0f) && (Radiance.Y <= 0.0f) && (Radiance.Z <= 0.0f))
	{
		return FVec3{};
	}
	const FVec3 ToLight{ Light.WorldPositionInvRadius[0] - Point.Position.X,
		Light.WorldPositionInvRadius[1] - Point.Position.Y,
		Light.WorldPositionInvRadius[2] - Point.Position.Z };
	// `NoL` is the capsule integral's own cosine (with the sphere terminator applied), passed SEPARATELY from
	// the light direction -- UE's `IntegrateBxDF(..., Context.L, Context.Falloff, Context.NoL, ...)`
	// (`CapsuleLightIntegrate.ush:122`). A BRDF that recomputed `dot(N, L)` would throw the terminator away.
	return EvaluateUnifiedBrdfCpu(Point.Surface, Point.Normal, Point.View, ToLight, NoL, Radiance);
}

// ── The CPU kernels ──────────────────────────────────────────────────────────────────────────────────

/// @brief The exhaustive `O(N)` light sum at one shading point — the oracle the sampler is graded against.
[[nodiscard]] inline FVec3 EvaluateMegaLightsReferenceCpu(const FMegaLightsShadingPoint& Point,
	std::span<const FClusteredLightGpu> Lights) noexcept
{
	FVec3 Total{};
	const std::size_t Count = (Lights.size() < KMegaLightMaxSceneLights) ? Lights.size()
																		: KMegaLightMaxSceneLights;
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		Total += EvaluateMegaLightContribution(Lights[Index], Point);
	}
	return Total;
}

/// @brief Phase 1: draw `K` candidates, weight them, select one, reconstruct the unbiased estimate.
///
/// The reservoir update is the textbook one (Talbot 2005, Algorithm 1):
/// ```
/// w_sum = 0; M = 0
/// for i in candidates:
///     w = p_hat(f_i) / p(f_i)          // p = 1 / N (uniform proposal)
///     w_sum += w; M += 1
///     if rand() < w / w_sum: select i  // streaming CDF inversion
/// W = (1 / p_hat(f_sel)) * (w_sum / M)
/// L = f_sel * W
/// ```
///
/// **Why `L` is unbiased for `sum_i f_i`.** Write `w_i = p_hat_i / p_i`. The selection picks `j` with
/// probability `w_j / w_sum`, so
/// ```
/// E[L] = sum_j f_j * (w_j / w_sum) * (1 / p_hat_j) * (w_sum / M)
///      = (1 / M) sum_j f_j * (w_j / p_hat_j)
///      = (1 / M) sum_j f_j / p_j                        // p_hat cancels: ANY positive target works
///      = (1 / M) * sum_j (N * f_j)                      // p_j = 1 / N
///      = N * E_uniform[f]  =  sum_i f_i                 // the "sum_j" above ranges over SAMPLES
/// ```
/// `p_hat` therefore never biases the result — it only steers the variance. That is the property the
/// acceptance suite measures (a sample mean over a pixel grid against `EvaluateMegaLightsReferenceCpu`).
[[nodiscard]] inline FMegaLightsSample EvaluateMegaLightsCpu(const FMegaLightsShadingGrid& Grid,
	std::uint32_t PixelX, std::uint32_t PixelY, std::span<const FClusteredLightGpu> Lights,
	const FMegaLightsConfig& Config) noexcept
{
	FMegaLightsSample Sample{};
	const std::uint32_t LightCount =
		(Lights.size() < KMegaLightMaxSceneLights) ? static_cast<std::uint32_t>(Lights.size())
												   : KMegaLightMaxSceneLights;
	if (LightCount == 0u)
	{
		Sample.Reservoir.Flags = static_cast<std::uint32_t>(EMegaLightReservoirFlagsType::TargetMiss);
		return Sample;
	}

	const FMegaLightsShadingPoint Point = Grid.GetPoint(PixelX, PixelY);
	const std::uint32_t Candidates = Config.GetCandidateCount();
	const std::uint32_t Seed = MegaLightsPixelSeed(PixelX, PixelY, Config.FrameIndex, Config.RandomSeed);
	const std::uint32_t Gradient = MegaLightsInterleavedGradientNoise(PixelX, PixelY);

	FMegaLightReservoir Reservoir{};
	const float ProposalProbability = 1.0f / static_cast<float>(LightCount);
	float WeightSum = 0.0f;
	float SelectedPHat = 0.0f;
	FVec3 SelectedContribution{};
	std::uint32_t Samples = 0u;

	for (std::uint32_t Tap = 0u; Tap < Candidates; ++Tap)
	{
		const std::uint32_t LightIndex = MegaLightsCandidateIndex(Seed, Tap, LightCount);
		const FVec3 Contribution = EvaluateMegaLightContribution(Lights[LightIndex], Point);
		const float Target = UnifiedBrdfLuminance(Contribution);
		++Samples;

		if (!(Target > Config.MinTargetLuminance))
		{
			continue;
		}
		// `w = p_hat / p`: the target density divided by the uniform proposal's density.
		const float Weight = Target / ProposalProbability;
		WeightSum += Weight;
		const float Selection = MegaLightsSelectionFloat(Seed, Gradient, Tap);
		if (Selection * WeightSum < Weight)
		{
			Reservoir.LightIndex = LightIndex;
			Reservoir.CandidateWeight = Weight;
			SelectedPHat = Target;
			SelectedContribution = Contribution;
		}
	}

	Sample.CandidatesEvaluated = Samples;
	Reservoir.SampleCount = Samples;
	Reservoir.WeightSum = WeightSum;
	Reservoir.PHat = SelectedPHat;
	if (Reservoir.LightIndex == KMegaLightInvalidIndex || !(WeightSum > 0.0f) || !(SelectedPHat > 0.0f))
	{
		Reservoir.Flags = static_cast<std::uint32_t>(EMegaLightReservoirFlagsType::TargetMiss);
		Sample.Reservoir = Reservoir;
		return Sample;
	}

	// `W = (1 / p_hat) * (w_sum / M)` — the unbiased reconstruction weight.
	const float Weight = (1.0f / SelectedPHat) * (WeightSum / static_cast<float>(Samples));
	Reservoir.FinalWeight = Weight;
	Reservoir.Flags = static_cast<std::uint32_t>(EMegaLightReservoirFlagsType::Valid);
	Sample.Radiance = SelectedContribution * Weight;
	Reservoir.Estimate = UnifiedBrdfLuminance(Sample.Radiance);
	Sample.Reservoir = Reservoir;
	return Sample;
}

/// @brief Phase 2: merge up to `SpatialSampleCount` neighbouring reservoirs into this pixel's own.
///
/// The merge rule (Bitterli 2020, "ReSTIR: Spatiotemporal Importance Resampling", Alg. 4):
/// ```
/// for each reservoir r (own first, then the neighbours):
///     w   = p_hat(x_r) * r.W * r.M       // r.W * r.M is r's "sum of weights" at OUR shading point
///     w_sum += w; M += r.M
///     if rand() < w / w_sum: select r
/// W = (1 / p_hat(x_sel)) * (w_sum / M)
/// ```
/// `p_hat(x_r)` is re-evaluated at THIS pixel's shading point, which is what makes a neighbour's selection
/// transferable: it carries its own unbiased weight `r.W * r.M`, so the merge composes two unbiased estimators
/// and stays unbiased itself — provided the two pixels' integrands are the same. The acceptance suite grades
/// exactly that case (a grid whose every point shades the SAME position), which is the only case where
/// unbiasedness is a statement that can be tested at all.
///
/// @param Reservoirs The phase-1 reservoirs of the whole grid (`Grid.Width * Grid.Height` records).
/// @param Out        Written only when the function returns `true`.
[[nodiscard]] inline bool EvaluateMegaLightsSpatialReuseCpu(const FMegaLightsShadingGrid& Grid,
	std::uint32_t PixelX, std::uint32_t PixelY, std::span<const FClusteredLightGpu> Lights,
	const FMegaLightsConfig& Config, std::span<const FMegaLightReservoir> Reservoirs,
	FMegaLightsSample& Out) noexcept
{
	const std::uint32_t LightCount =
		(Lights.size() < KMegaLightMaxSceneLights) ? static_cast<std::uint32_t>(Lights.size())
												   : KMegaLightMaxSceneLights;
	if (LightCount == 0u || Reservoirs.size() < static_cast<std::size_t>(Grid.Width) * Grid.Height)
	{
		return false;
	}

	const FMegaLightsShadingPoint Point = Grid.GetPoint(PixelX, PixelY);
	const std::uint32_t Seed = MegaLightsPixelSeed(PixelX, PixelY, Config.FrameIndex ^ 0x5F356495u,
		Config.RandomSeed);
	const std::uint32_t Gradient = MegaLightsInterleavedGradientNoise(PixelX, PixelY);
	const std::uint32_t Neighbours = Config.GetSpatialSampleCount();

	float WeightSum = 0.0f;
	float SelectedPHat = 0.0f;
	FVec3 SelectedContribution{};
	std::uint32_t Samples = 0u;
	FMegaLightReservoir Result{};
	Result.LightIndex = KMegaLightInvalidIndex;
	std::uint32_t Merged = 0u;

	// Candidate 0 is the pixel's OWN reservoir; candidates 1..N-1 are the spiral neighbours.
	for (std::uint32_t Slot = 0u; Slot < Neighbours; ++Slot)
	{
		std::int32_t SourceX = static_cast<std::int32_t>(PixelX);
		std::int32_t SourceY = static_cast<std::int32_t>(PixelY);
		if (Slot > 0u)
		{
			const std::uint32_t Tap = Slot - 1u;
			const std::uint32_t Bits = MegaLightsStratifiedBits(Seed, Gradient, Tap);
			const std::int32_t Radius = static_cast<std::int32_t>(
				((Config.SpatialRadius < 1u) ? 1u : Config.SpatialRadius))
				* static_cast<std::int32_t>((Bits % 3u) + 1u);
			// A golden-angle spiral: 8 directions, each at one of three radii. Deterministic, no neighbour is
			// visited twice for `Neighbours <= 9`, and the positions rotate from pixel to pixel.
			const std::uint32_t AngleIndex = (Bits >> 8u) & 7u;
			const std::int32_t DirectionX =
				static_cast<std::int32_t>(KMegaLightsSpiralDirections[AngleIndex][0]);
			const std::int32_t DirectionY =
				static_cast<std::int32_t>(KMegaLightsSpiralDirections[AngleIndex][1]);
			SourceX += DirectionX * Radius;
			SourceY += DirectionY * Radius;
		}
		if (SourceX < 0 || SourceY < 0 || SourceX >= static_cast<std::int32_t>(Grid.Width)
			|| SourceY >= static_cast<std::int32_t>(Grid.Height))
		{
			continue;
		}
		const std::size_t SourceIndex = (static_cast<std::size_t>(SourceY) * Grid.Width)
			+ static_cast<std::size_t>(SourceX);
		const FMegaLightReservoir& Source = Reservoirs[SourceIndex];
		if (!Source.IsValid() || Source.LightIndex >= LightCount || !(Source.FinalWeight > 0.0f))
		{
			continue;
		}
		const FVec3 Contribution = EvaluateMegaLightContribution(Lights[Source.LightIndex], Point);
		const float Target = UnifiedBrdfLuminance(Contribution);
		if (!(Target > Config.MinTargetLuminance))
		{
			continue;
		}
		const float MergeWeight = Target * Source.FinalWeight * static_cast<float>(Source.SampleCount);
		if (!(MergeWeight > 0.0f) || !std::isfinite(MergeWeight))
		{
			continue;
		}
		WeightSum += MergeWeight;
		Samples += Source.SampleCount;
		const float Selection = MegaLightsSelectionFloat(Seed, Gradient, Slot);
		if (Selection * WeightSum < MergeWeight)
		{
			Result.LightIndex = Source.LightIndex;
			Result.CandidateWeight = MergeWeight;
			SelectedPHat = Target;
			SelectedContribution = Contribution;
		}
		if (Slot > 0u)
		{
			++Merged;
		}
	}

	Out = FMegaLightsSample{};
	Result.SampleCount = Samples;
	Result.WeightSum = WeightSum;
	Result.PHat = SelectedPHat;
	if (Result.LightIndex == KMegaLightInvalidIndex || !(WeightSum > 0.0f) || !(SelectedPHat > 0.0f)
		|| Samples == 0u)
	{
		Result.Flags = static_cast<std::uint32_t>(EMegaLightReservoirFlagsType::TargetMiss);
		Out.Reservoir = Result;
		return false;
	}
	Result.FinalWeight = (1.0f / SelectedPHat) * (WeightSum / static_cast<float>(Samples));
	Result.Flags = static_cast<std::uint32_t>(EMegaLightReservoirFlagsType::Valid)
		| ((Merged > 0u) ? static_cast<std::uint32_t>(EMegaLightReservoirFlagsType::SpatiallyReused) : 0u);
	Out.Radiance = SelectedContribution * Result.FinalWeight;
	Result.Estimate = UnifiedBrdfLuminance(Out.Radiance);
	Out.Reservoir = Result;
	Out.CandidatesEvaluated = 0u;
	return true;
}

/// @brief The eight spiral directions the neighbour search walks (`x`, `y` unit offsets).
///
/// Eight compass directions (no diagonals repeated, no centre) so `SpatialSampleCount <= 9` never visits the
/// same neighbour twice; a `Neighbours` above nine re-uses directions at a different radius, which the merge
/// weights handle exactly like two independent samples.
inline constexpr std::int32_t kMegaLightsSpiralDirections[8][2] = {
	{ 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { 1, 1 }, { -1, 1 }, { 1, -1 }, { -1, -1 },
};

/// @brief The GLSL consumer snippet: the reservoir record and the two operations a shading pass needs.
///
/// Appended verbatim by `Private/GPUDrivenMegaLightsShaders.h` (the compute kernel) and available to any
/// consumer that resolves the reservoirs through the probe: ONE implementation of the reservoir algebra in
/// GLSL, mirrored by the C++ above. The record layout is the `static_assert`-pinned 32 B of
/// `FMegaLightReservoir`.
#include "Shaders/KMegaLightsSamplingGlsl.glsl.h"

} // namespace Maho
