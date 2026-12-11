/// @file
/// @brief The unified CLUSTERED LIGHT GRID (Stage 3): one 3D froxel partition of the view frustum, one local
///        light list per froxel, and the ONE light record every consumer shades from.
///
/// WHY ONE GRID, AND WHY IT IS A PUBLIC HEADER
///   The engine has three shading paths that all need "which local lights touch this point?": the opaque
///   material shading of the main view, the forward-translucent pass, and the `SurfaceCache` relight. Each of
///   them used to walk the whole local-light array per fragment, which is `O(pixels x lights)` and is exactly
///   the cost a clustered grid exists to remove. This header is the MECHANISM (`froxel <-> world`, the light
///   record, the per-froxel capacity arithmetic) as plain data + pure math, so all three paths -- and any
///   project code -- share one definition instead of three subtly different ones.
///
///   It has NO RHI type and NO Vulkan include: `FClusteredLightGpu` is four `vec4` rows of plain floats, and
///   the grid is integers. A consumer links the header-only `GPUDriven.Interfaces` target and never a `.lib`,
///   which is what keeps "the main view, translucency and the surface cache agree about lighting" a data
///   property rather than a link-time one.
///
/// THE RECORD IS `SurfaceCache::FSurfaceCacheLightGpu`, BYTE FOR BYTE
///   `FClusteredLightGpu` below is laid out identically (four 16 B rows: position + `1/radius`, colour +
///   falloff exponent, direction + `cos(outer)`, and the meta word). That is deliberate and load-bearing: the
///   grid's output list can be handed to `SurfaceCache` WITHOUT a conversion pass, so the main view, the
///   translucent pass and the surface cache shade from literally the same bytes. `static_assert`s pin every
///   offset, and `Private/GPUDrivenClusteredLightBridge.h` asserts the two structs stay the same size.
///
/// THE GRID
///   A `16 x 9 x 24` froxel partition in VIEW space: 16 columns x 9 rows of the screen, sliced 24 times along
///   the view Z axis in a LOG distribution (a perspective projection spreads screen area as `1/z`, so linear
///   slices put almost every light in the near one or two). The constants below are the UE / DOOM-2016
///   defaults; they are compile-time so a shader and the CPU twin cannot disagree.
#pragma once

#include <Math/IMath.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace Maho
{

/// @brief Froxel columns (`16` is UE's `GCDLIGHTGRID_TILE_SIZE_X` count for a 16:9 view).
inline constexpr std::uint32_t KClusteredLightGridX = 16u;

/// @brief Froxel rows (`9`: the 16:9 partner of `16`, so a froxel is square in pixels).
inline constexpr std::uint32_t KClusteredLightGridY = 9u;

/// @brief Froxel slices along view Z (24 is the DOOM-2016 / UE clustered default).
inline constexpr std::uint32_t KClusteredLightGridZ = 24u;

/// @brief How many light indices ONE froxel's compact list holds before the overflow counter fires (32).
///
/// 32 is the stride of the GPU list `GPUDriven.ClusteredLightCull` writes: a froxel of a `16 x 9` screen
/// partition covers ~1/144 of the frame, and a froxel that wants more than 32 overlapping LOCAL lights is a
/// scene no forward renderer can shade per pixel anyway. The excess is COUNTED (never silently dropped):
/// `FClusteredLightGridStats::OverflowFroxels` is how many froxels refused at least one light, which is
/// exactly the "a light is simply missing from a region" failure a clustered grid exists to make visible.
///
/// The stride is also the ONE number the CPU-side byte arithmetic (`ClusteredLightListBytes`) and the GLSL
/// `#define K_LIGHT_LIST_STRIDE` share, so a grid buffer can never be allocated smaller than the kernel
/// writes.
inline constexpr std::uint32_t KClusteredLightMaxPerFroxel = 32u;

/// @brief Total froxels of one grid (`16 * 9 * 24 == 3456`).
inline constexpr std::uint32_t KClusteredLightFroxelCount =
	KClusteredLightGridX * KClusteredLightGridY * KClusteredLightGridZ;

/// @brief The view-space Z range one grid covers, as a LOG distribution (`Near` .. `Far` metres).
///
/// `SliceToViewZ` / `ViewZToSlice` below are the ONLY two functions that convert, so the CPU and the kernel
/// cannot pick different conventions. `Near` must be `> 0`: a log distribution is undefined at zero, and a
/// projection's near plane is never zero in practice.
struct FClusteredLightGridRange
{
	/// @brief The view-space distance of slice 0's front face (metres, `> 0`).
	float Near = 0.1f;

	/// @brief The view-space distance of the LAST slice's back face (metres, `> Near`).
	float Far = 200.0f;

	[[nodiscard]] bool IsValid() const noexcept { return Near > 0.0f && Far > Near; }
};

/// @brief `kind` of a light record (mirrors `SurfaceCache::ESurfaceCacheLightType`, pinned by a test).
enum class EClusteredLightType : std::uint32_t
{
	Directional = 0, ///< an infinite light (the sun still travels through the view's own sun term)
	Point       = 1, ///< a radial light (`InvRadius` and `FalloffExponent` decide the attenuation)
	Spot        = 2, ///< a radial light with a cone (`Direction` + `CosOuter` + the spot ramp)
};

/// @brief Flag bits of `FClusteredLightGpu::Meta[1]` (mirrors `SurfaceCache::ESurfaceCacheLightFlags`).
enum class EClusteredLightFlags : std::uint32_t
{
	None            = 0u,
	CastShadow      = 1u << 0u, ///< this light gets a shadow-mask slot
	UseSdfOcclusion = 1u << 1u, ///< the SDF clipmap may occlude this light
	InverseSquared  = 1u << 2u, ///< `FalloffExponent == 0` means "physical 1/d^2", mirrored as a bit
	AffectsIndirect = 1u << 3u, ///< the light is folded into the 1-bounce gather
};

/// @brief One local light as the grid emits it: 64 B, 16-byte aligned, `std430`-compatible.
///
/// Layout (identical to `SurfaceCache::FSurfaceCacheLightGpu`, and to the GLSL `ClusteredLight`):
///
///   row 0 `WorldPositionInvRadius` : xyz = world position, w = `1 / radius` (`0` = no radial falloff)
///   row 1 `ColorFalloff`           : rgb = HDR radiance (intensity folded in), w = `FalloffExponent`
///   row 2 `DirectionCosOuter`      : xyz = unit "the light travels this way", w = `cos(outer cone)`
///   row 3 `Meta`                   : x = `EClusteredLightType`, y = `EClusteredLightFlags`,
///                                    z = bit-cast `1 / (cos(inner) - cos(outer))`, w = the bit-cast
///                                    `SourceRadius` in metres (`GetSourceRadius` / `SetSourceRadius`)
struct alignas(16) FClusteredLightGpu
{
	/// @brief xyz = world position, w = `1 / radius` (`0` = a directional / no-falloff light).
	float WorldPositionInvRadius[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief rgb = HDR radiance, w = `FalloffExponent` (`0` = physical inverse-square).
	float ColorFalloff[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief xyz = unit direction the light travels, w = `cos(outer cone)` (spot only).
	float DirectionCosOuter[4] = { 0.0f, 0.0f, -1.0f, -1.0f };

	/// @brief x = type, y = flags, z = spot ramp (bit-cast float), w = the bit-cast `SourceRadius`.
	std::uint32_t Meta[4] = { 0u, 0u, 0u, 0u };

	[[nodiscard]] constexpr std::uint32_t GetLightType() const noexcept { return Meta[0]; }
	[[nodiscard]] constexpr std::uint32_t GetFlags() const noexcept { return Meta[1]; }

	/// @brief The radius of the light's EMITTING shape in metres (`0` = a true point light).
	///
	/// UE 5.6 draws a `PointLight` / `SpotLight` as a small SPHERE (`ULightComponent::SourceRadius`,
	/// `Engine/Source/Runtime/Engine/Classes/Components/PointLightComponent.h:38-44`), but that radius does
	/// **not** enter the inverse-square denominator. The unique distance falloff of a non-rect local light is
	/// `Engine/Shaders/Private/CapsuleLightIntegrate.ush:14-35` (`IntegrateLight`):
	///
	///   `Capsule.Length == 0` (every Maho record): `Falloff = rcp(dot(ToLight, ToLight) + DistBiasSqr)` at
	///   `:28`, with `Capsule.DistBiasSqr = 1` (`Engine/Shaders/Private/DeferredLightingCommon.ush:320`) --
	///   i.e. **`1 / (d^2 + 1)`**, whose `+1` is a dimensional sentinel and NOT a fixture size, exactly as
	///   `:512`'s own comment says ("technically just 1/d2 but this avoids inf");
	///
	///   `Capsule.Radius > 0` then only softens the TERMINATOR: `SinAlphaSqr = saturate(Radius^2 * Falloff)`
	///   and `NoL = SphereHorizonCosWrap(NoL, SinAlphaSqr)` (`:65-70`, `CapsuleLight.ush:95-128`).
	///
	/// The bit lives in `Meta[3]`, the row's fourth word, which is where the record's ABI always reserved a
	/// scalar -- so carrying the author's radius costs no byte and adds no second copy of the record. It is
	/// the AUTHOR's value end to end (manifest `sourceRadiusMeters` -> `FRenderSceneLight::SourceRadius` ->
	/// here) and it is NEVER substituted by the engine: `0` really is a point light, and the three GLSL arms
	/// (`GDLocalLightRadiance`, the decal arm, MegaLights) plus the CPU oracles (`MegaLights.h`,
	/// `ISurfaceCache.h`) all read this SAME word, so no two consumers can disagree about a lamp's size.
	[[nodiscard]] constexpr float GetSourceRadius() const noexcept
	{
		return std::bit_cast<float>(Meta[3]);
	}

	/// @brief Stores the author's emitting radius (consumed by `SphereHorizonCosWrap`'s `SinAlphaSqr`).
	constexpr void SetSourceRadius(float RadiusMetres) noexcept
	{
		Meta[3] = std::bit_cast<std::uint32_t>(RadiusMetres);
	}

	[[nodiscard]] constexpr bool HasFlag(EClusteredLightFlags Flag) const noexcept
	{
		return (Meta[1] & static_cast<std::uint32_t>(Flag)) != 0u;
	}

	/// @brief `true` when the type word names a light this build understands.
	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return GetLightType() <= static_cast<std::uint32_t>(EClusteredLightType::Spot);
	}
};

static_assert(sizeof(FClusteredLightGpu) == 64,
	"a clustered light record is four 16-byte rows: the std430 layout the kernel declares");
static_assert(alignof(FClusteredLightGpu) == 16,
	"the record must be 16-byte aligned or a std430 array stride would disagree with sizeof");
static_assert(offsetof(FClusteredLightGpu, ColorFalloff) == 16, "ABI: row 1 is the colour / falloff");
static_assert(offsetof(FClusteredLightGpu, DirectionCosOuter) == 32, "ABI: row 2 is the cone");
static_assert(offsetof(FClusteredLightGpu, Meta) == 48, "ABI: row 3 is the meta word");
static_assert(std::is_trivially_copyable_v<FClusteredLightGpu>,
	"a light record crosses the DLL boundary and the SSBO upload as plain bytes");

// WHY THE EMITTER RADIUS IS NOT A CONSTANT IN THIS HEADER (and must never become one again)
//
// UE 5.6's `PointLight` / `SpotLight` carry a `SourceRadius`: the emitter is a small SPHERE, drawn as a soft
// area light. That radius is SCENE DATA, and its ONLY role in the shading integral is the terminator wrap
// (`SphereHorizonCosWrap`, `Engine/Shaders/Private/CapsuleLight.ush:95-128`, called from
// `CapsuleLightIntegrate.ush:65-70`). It is NOT part of the distance falloff -- see
// `EvaluateClusteredLightCapsule` below. This header used to publish one engine-wide `0.15 m` "smallest
// sensible fixture" and every consumer -- the forward shader, the decal shader, the MegaLights kernel, the
// SurfaceCache gather and two CPU oracles -- quoted it, which silently rewrote every converted level's
// lighting model. The value now travels ON the record (`Meta[3]`, see `FClusteredLightGpu::GetSourceRadius`),
// so there is exactly one copy of it and it is the level's.

// ── The capsule light model: `IntegrateLight` / `CreateCapsuleIntegrateContext`, as scalars ─────────────
//
// UE's non-rect local light is a CAPSULE (`FCapsuleLight`, `Engine/Shaders/Private/DeferredLightingCommon.ush
// :314-324`): `Capsule.Length = SourceLength`, `Capsule.Radius = SourceRadius`, and
// `Capsule.LightPos[0/1] = ToLight -/+ 0.5 * Length * Tangent` (`:321-322`). Two formulas come out of it and
// both are ported VERBATIM below:
//
//   1. the distance falloff, `CapsuleLightIntegrate.ush:14-35`;
//   2. the cosine plus the sphere terminator, `:51-73`.

/// @brief `Capsule.DistBiasSqr` -- the `1` of `1 / (d^2 + 1)` (`DeferredLightingCommon.ush:320`).
///
/// It is a dimensional sentinel that keeps the falloff finite as `d -> 0`; `:512`'s own comment says so
/// ("Sphere falloff (technically just 1/d2 but this avoids inf)"). It is NOT the emitter radius, and the
/// radius must never be added here: `+ r^2` makes the delivered energy drift with the authored size, which
/// UE's model does not do.
inline constexpr float KClusteredLightCapsuleDistBiasSqr = 1.0f;

/// @brief `SphereHorizonCosWrap` (`Engine/Shaders/Private/CapsuleLight.ush:95-128`), the `#if 1` branch.
///
/// `SinAlphaSqr` is the squared sine of half the sphere's subtended angle. Below `SinAlpha` the surface is
/// inside the emitter's own shadow terminator, and a hard `saturate` there is what makes a sphere light look
/// like a point light with a hard edge; UE's Hermite spline (`:115-120`) instead ramps `0` at `-SinAlpha` to
/// `SinAlpha` at `+SinAlpha` with unit slope, which is what "soft terminator" means visually.
///
/// @note `SinAlphaSqr` MUST be `> 0`; the caller guarantees it by gating on `SourceRadius > 0`
///       (`CapsuleLightIntegrate.ush:65`). `SinAlphaSqr == 0` divides by zero, so this is never called then.
[[nodiscard]] inline float ClusteredLightSphereHorizonCosWrap(float NoL, float SinAlphaSqr) noexcept
{
	const float SinAlpha = std::sqrt(SinAlphaSqr);
	if (NoL < SinAlpha)
	{
		// `NoL = max(NoL, -SinAlpha)` then `NoL = Pow2(SinAlpha + NoL) / (4 * SinAlpha)` (`:102`, `:120`).
		const float Clamped = (NoL > -SinAlpha) ? NoL : -SinAlpha;
		const float Sum     = SinAlpha + Clamped;
		NoL = (Sum * Sum) / (4.0f * SinAlpha);
	}
	return NoL;
}

/// @brief The TUBE arm of the capsule falloff: `LineIrradiance`'s `BaseIrradiance`
///        (`Engine/Shaders/Private/CapsuleLight.ush:78-92`).
///
/// `Line0` / `Line1` are the vectors from the shaded point to the capsule's two ends
/// (`DeferredLightingCommon.ush:321-322`). The expression is `:84-87` line for line:
/// `InvLength01 = 1 / (|L0| |L1|)`, `CosSubtended = dot(L0, L1) * InvLength01`, and
/// `BaseIrradiance = InvLength01 / (CosSubtended * 0.5 + 0.5 + DistanceBiasSqr * InvLength01)`.
///
/// Multiplied out it is the closed form `1 / (|L0| |L1| (1 + cos) / 2 + DistanceBiasSqr)`; with
/// `L0 == L1 == ToLight` (`Length == 0`) it collapses to `1 / (d^2 + DistanceBiasSqr)`, i.e. exactly the point
/// branch of `IntegrateLight` (`CapsuleLightIntegrate.ush:28`) -- which is the self-check the port is graded
/// against. The denominator is `>= DistanceBiasSqr > 0`, so no epsilon is needed or wanted.
[[nodiscard]] inline float ClusteredLightLineIrradianceFalloff(const FVec3& Line0, const FVec3& Line1,
	float DistanceBiasSqr) noexcept
{
	const float InvLength0  = 1.0f / std::sqrt(Line0.LengthSq());
	const float InvLength1  = 1.0f / std::sqrt(Line1.LengthSq());
	const float InvLength01 = InvLength0 * InvLength1;
	const float CosSubtended = Line0.Dot(Line1) * InvLength01;
	return InvLength01 / ((CosSubtended * 0.5f) + 0.5f + (DistanceBiasSqr * InvLength01));
}

/// @brief The two scalars a capsule light contributes to the shading integral.
struct FClusteredLightCapsuleTerms
{
	/// @brief `IntegrateLight`'s `Falloff` (`CapsuleLightIntegrate.ush:16-34`), BEFORE `bInverseSquared`
	///        (Maho's non-inverse-squared case is the radial window, `DeferredLightingCommon.ush:519`).
	float Falloff = 0.0f;

	/// @brief `saturate(NoL)` after the sphere terminator (`CapsuleLightIntegrate.ush:72`).
	float NoL = 0.0f;
};

/// @brief `CreateCapsuleIntegrateContext`'s falloff + cosine half (`CapsuleLightIntegrate.ush:51-73`).
///
/// @param Normal         The shading normal (unit).
/// @param ToLight        The vector from the shaded point TO the light centre.
/// @param CapsuleLength  UE's `Capsule.Length` = `FLightShaderParameters::SourceLength`. Maho's 64 B record
///                       carries no such word and neither does its manifest, so every Maho lamp is
///                       `Length == 0`; UE itself only sets it for an optional TUBE
///                       (`PointLightComponent.h:44/58`). The `> 0` branch is kept verbatim because it is the
///                       same function's other arm -- a record that starts carrying a length enters it with
///                       no change to any caller.
/// @param CapsuleTangent The tube's axis (`FLightShaderParameters::Tangent`).
/// @param SourceRadius   `FLightShaderParameters::SourceRadius`; `0` skips the terminator wrap entirely
///                       (`CapsuleLightIntegrate.ush:65`).
[[nodiscard]] inline FClusteredLightCapsuleTerms EvaluateClusteredLightCapsule(const FVec3& Normal,
	const FVec3& ToLight, float CapsuleLength, const FVec3& CapsuleTangent, float SourceRadius) noexcept
{
	FClusteredLightCapsuleTerms Terms{};
	const float DistanceBiasSqr = KClusteredLightCapsuleDistBiasSqr;

	if (CapsuleLength > 0.0f)
	{
		// `Capsule.LightPos[0/1] = ToLight -/+ 0.5 * Length * Tangent` (`DeferredLightingCommon.ush:321-322`).
		const FVec3 HalfAxis = CapsuleTangent * (0.5f * CapsuleLength);
		const FVec3 Line0    = ToLight - HalfAxis;
		const FVec3 Line1    = ToLight + HalfAxis;
		// `LineIrradiance(N, LightPos[0], LightPos[1], DistBiasSqr, LineCosSubtended, Falloff, NoL)`
		// (`CapsuleLightIntegrate.ush:54`): `Falloff` is `BaseIrradiance`, `NoL` is the mean cosine `:88`.
		Terms.Falloff = ClusteredLightLineIrradianceFalloff(Line0, Line1, DistanceBiasSqr);
		const float InvLength0 = 1.0f / std::sqrt(Line0.LengthSq());
		const float InvLength1 = 1.0f / std::sqrt(Line1.LengthSq());
		Terms.NoL = 0.5f * ((Normal.Dot(Line0) * InvLength0) + (Normal.Dot(Line1) * InvLength1));
	}
	else
	{
		// `Falloff = rcp(DistSqr + DistBiasSqr)` (`:58-59`) and `NoL = dot(N, rsqrt(DistSqr) * LightPos[0])`
		// (`:61-62`). For `Length == 0` this is `LineIrradiance`'s own degenerate case, so both arms agree.
		const float DistSqr = ToLight.LengthSq();
		Terms.Falloff = 1.0f / (DistSqr + DistanceBiasSqr);
		Terms.NoL     = Normal.Dot(ToLight / std::sqrt(DistSqr));
	}

	if (SourceRadius > 0.0f)
	{
		// `SinAlphaSqr = saturate(Pow2(Capsule.Radius) * Falloff)` (`:68`), then the wrap (`:69`).
		const float SinAlphaSqr = (std::min)(1.0f, (std::max)(0.0f, SourceRadius * SourceRadius * Terms.Falloff));
		Terms.NoL = ClusteredLightSphereHorizonCosWrap(Terms.NoL, SinAlphaSqr);
	}

	// `NoL = saturate(NoL)` (`:72`).
	Terms.NoL = (std::min)(1.0f, (std::max)(0.0f, Terms.NoL));
	return Terms;
}

/// @brief The froxel index of a `(x, y, z)` coordinate (row-major in `x`, then `y`, then the slice).
[[nodiscard]] constexpr std::uint32_t ClusteredLightFroxelIndex(std::uint32_t X, std::uint32_t Y,
	std::uint32_t Z) noexcept
{
	const std::uint32_t Cx = (X < KClusteredLightGridX) ? X : (KClusteredLightGridX - 1u);
	const std::uint32_t Cy = (Y < KClusteredLightGridY) ? Y : (KClusteredLightGridY - 1u);
	const std::uint32_t Cz = (Z < KClusteredLightGridZ) ? Z : (KClusteredLightGridZ - 1u);
	return (Cz * KClusteredLightGridY + Cy) * KClusteredLightGridX + Cx;
}

/// @brief The view-space Z of a slice boundary (`Slice == 0` is the near plane).
///
/// The log distribution is `z(s) = Near * (Far / Near)^(s / Z)`, the standard clustered-forward slice
/// function. It is computed with `pow`, which the CPU and GLSL both implement to the same ULP contract for
/// these exponents, and it is deliberately NOT a lookup table: a table is one more thing that can drift.
[[nodiscard]] inline float ClusteredLightSliceToViewZ(const FClusteredLightGridRange& Range,
	float Slice) noexcept
{
	const float Near = (std::max)(Range.Near, 1.0e-3f);
	const float Far  = (std::max)(Range.Far, Near * 1.0001f);
	const float T    = (std::min)((std::max)(Slice / static_cast<float>(KClusteredLightGridZ), 0.0f), 1.0f);
	return Near * std::pow(Far / Near, T);
}

/// @brief The slice index a view-space Z falls in (`0 .. Z-1`).
[[nodiscard]] inline std::uint32_t ClusteredLightViewZToSlice(const FClusteredLightGridRange& Range,
	float ViewZ) noexcept
{
	const float Near = (std::max)(Range.Near, 1.0e-3f);
	const float Far  = (std::max)(Range.Far, Near * 1.0001f);
	const float Z    = (std::min)((std::max)(ViewZ, Near), Far);
	const float T    = std::log(Z / Near) / std::log(Far / Near);
	const float Slice = std::floor(T * static_cast<float>(KClusteredLightGridZ));
	if (!(Slice > 0.0f))
	{
		return 0u;
	}
	return static_cast<std::uint32_t>((std::min)(Slice, static_cast<float>(KClusteredLightGridZ - 1u)));
}

/// @brief The froxel a WORLD point falls in, or `0xFFFFFFFFu` when it is behind the view / past `Far`.
///
/// @param ViewProjection The view's world -> clip matrix.
/// @param WorldPosition  The point.
/// @param Range          The grid's near / far window.
[[nodiscard]] inline std::uint32_t ClusteredLightFroxelOfWorldPoint(const FMat4& ViewProjection,
	const FVec3& WorldPosition, const FClusteredLightGridRange& Range) noexcept
{
	const FVec4 Clip = ViewProjection * FVec4{ WorldPosition.X, WorldPosition.Y, WorldPosition.Z, 1.0f };
	// `w` is the VIEW-SPACE depth for a standard perspective matrix, which is the quantity the log slices
	// partition. A `w <= 0` point is behind the eye and belongs to no froxel.
	if (!(Clip.W > 1.0e-5f))
	{
		return 0xFFFFFFFFu;
	}
	if (Clip.W > Range.Far)
	{
		return 0xFFFFFFFFu;
	}
	const float NdcX = Clip.X / Clip.W;
	const float NdcY = Clip.Y / Clip.W;
	const float U = (std::min)((std::max)(NdcX * 0.5f + 0.5f, 0.0f), 0.99999994f);
	const float V = (std::min)((std::max)(NdcY * 0.5f + 0.5f, 0.0f), 0.99999994f);
	const std::uint32_t X = static_cast<std::uint32_t>(U * static_cast<float>(KClusteredLightGridX));
	const std::uint32_t Y = static_cast<std::uint32_t>(V * static_cast<float>(KClusteredLightGridY));
	const std::uint32_t Z = ClusteredLightViewZToSlice(Range, Clip.W);
	return ClusteredLightFroxelIndex(X, Y, Z);
}

/// @brief The conservative `(first, last)` slice window a sphere's view-space Z span covers.
///
/// A light is NOT a point: a light with a radius straddles several slices, and a grid that binned it by its
/// centre would drop it for the froxels its radius still reaches (a visible light leaking out of a wall).
/// The window is inclusive on both ends and clamped into `[0, Z-1]`.
struct FClusteredLightSliceSpan
{
	std::uint32_t First = 0u;
	std::uint32_t Last  = 0u;
};

[[nodiscard]] inline FClusteredLightSliceSpan ClusteredLightSliceSpanOfSphere(
	const FClusteredLightGridRange& Range, float ViewZCenter, float Radius) noexcept
{
	FClusteredLightSliceSpan Span;
	const float R = (std::max)(Radius, 0.0f);
	Span.First = ClusteredLightViewZToSlice(Range, (std::max)(ViewZCenter - R, Range.Near));
	Span.Last  = ClusteredLightViewZToSlice(Range, ViewZCenter + R);
	if (Span.Last < Span.First)
	{
		Span.Last = Span.First;
	}
	return Span;
}

/// @brief How many `uint32` words one froxel's list header occupies (`0` = start, `1` = count).
inline constexpr std::uint32_t KClusteredLightFroxelHeaderWords = 2u;

/// @brief The byte size of the per-froxel header array (`FroxelCount * 2 * 4`).
[[nodiscard]] constexpr std::uint64_t ClusteredLightHeaderBytes() noexcept
{
	return static_cast<std::uint64_t>(KClusteredLightFroxelCount) * KClusteredLightFroxelHeaderWords
		* sizeof(std::uint32_t);
}

/// @brief The byte size of the compact per-froxel light-index list.
[[nodiscard]] constexpr std::uint64_t ClusteredLightListBytes() noexcept
{
	return static_cast<std::uint64_t>(KClusteredLightFroxelCount) * KClusteredLightMaxPerFroxel
		* sizeof(std::uint32_t);
}

/// @brief The byte size of the ONE grid storage buffer the module owns: headers first, then the lists.
///
/// Layout (the ONLY layout `GPUDriven.ClusteredLightCull` writes and the opaque/translucent shading reads):
///   * `[0, ClusteredLightHeaderBytes())` -- `FroxelCount` pairs of `(ListOffset, ListCount)` `uint32`s;
///   * `[ClusteredLightHeaderBytes(), GridBufferBytes())` -- `FroxelCount` runs of
///     `KClusteredLightMaxPerFroxel` light indices, so `ListOffset == FroxelIndex * Stride`.
///
/// The offset of a run is therefore implicit (a multiply, not a stored table), which is what lets the kernel
/// be a pure gather with no allocation and no compaction pass: every thread OWNS one froxel and writes its
/// own run, so there is no atomic and no ordering requirement at all.
[[nodiscard]] constexpr std::uint64_t ClusteredLightGridBufferBytes() noexcept
{
	return ClusteredLightHeaderBytes() + ClusteredLightListBytes();
}

/// @brief The counters `GPUDriven.ClusteredLightCull` publishes (a POD a test can assert).
///
/// Every field is a real count of the dispatch, never a re-derivation: `AssignedIndices` is what the kernel
/// `atomicAdd`-ed, and `OverflowFroxels` is how many froxels refused at least one light (the zero-silent
/// failure of a clustered grid -- a light that is simply missing from a region).
struct FClusteredLightGridStats
{
	std::uint32_t Froxels             = KClusteredLightFroxelCount;
	std::uint32_t Lights              = 0u; ///< live light records the kernel read
	std::uint32_t NonEmptyFroxels     = 0u; ///< froxels that received at least one light
	std::uint32_t AssignedIndices     = 0u; ///< `(light, froxel)` pairs written into the compact list
	std::uint32_t OverflowFroxels     = 0u; ///< froxels that refused at least one light
	std::uint32_t MaxFroxelLightCount = 0u; ///< the fullest froxel's count (the locality the grid exists for)

	[[nodiscard]] float GetAverageLightsPerNonEmptyFroxel() const noexcept
	{
		return (NonEmptyFroxels == 0u) ? 0.0f
			: (static_cast<float>(AssignedIndices) / static_cast<float>(NonEmptyFroxels));
	}
};

} // namespace Maho
