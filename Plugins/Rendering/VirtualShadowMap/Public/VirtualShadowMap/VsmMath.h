/// @file
/// @brief The CPU reference mathematics of the virtual-shadow-map mechanism: S2's clipmap construction
///        (page snapping + `log2(distance)` level selection), S1's page-table / pool arithmetic, S3's page
///        marking with dilation and the page raster's per-page clip matrix, S4's 4x4-block page HZB cull,
///        S5's receiver-mask mip selection, S6's deterministic page-cache state machine and S7's SMRT cone
///        trace (plus its screen-ray pre-kick).
///
/// Why the reference lives in a public header: the GPU half is a GLSL string, so nothing in the compiler
/// checks that the kernel builds the numbers the sampler assumes. This file states the contract once, the
/// unit test pins it against independent oracles, and the shader in `VsmShaders.h` is then verified
/// against these numbers instead of against intuition.
///
/// Determinism contract (every clause is load-bearing for the `memcmp == 0` regression):
///   - Every function here is PURE: no time, no `rand`, no unordered reduction.
///   - Container output is always produced in a STABLE order (`FVsmPageMark::GetSortKey`), so two calls
///     that visit the same pages in a different order still produce byte-identical vectors.
///   - Where a value must be EXACT (page addresses, page-table payloads, mask words) it is integer
///     arithmetic only; floating point is confined to the projection mathematics, which the test grades
///     with an explicit tolerance.
///
/// Everything UE-5.6-aligned is annotated with the source it mirrors, so a reader can diff the two.
#pragma once

#include <VirtualShadowMap/VsmTypes.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <span>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) S2 — the light view and the Reverse-Z orthographic projection
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds the light's view matrix from the direction light TRAVELS.
///
/// Contract: light view `+Z` is the direction the light travels, so a point FURTHER from the light has a
/// LARGER `z` in light view space. Under Reverse-Z the shadow map then keeps the LARGEST depth value
/// (`atomicMax`), which is the NEAREST occluder to the light — exactly what a shadow map means.
/// `+X` / `+Y` are an arbitrary but STABLE orthonormal basis (with a deterministic fallback for a
/// degenerate direction, never a NaN).
[[nodiscard]] inline FVsmMat4D VsmMakeLightViewMatrix(const FVec3& LightDirection) noexcept
{
	double DirX = static_cast<double>(LightDirection.X);
	double DirY = static_cast<double>(LightDirection.Y);
	double DirZ = static_cast<double>(LightDirection.Z);
	const double Length = std::sqrt((DirX * DirX) + (DirY * DirY) + (DirZ * DirZ));
	if (!(Length > 1.0e-9))
	{
		// A degenerate light direction must not poison every matrix downstream: fall back to "straight
		// down" (the most common real case) instead of emitting NaNs that silently disable the shadows.
		DirX = 0.0;
		DirY = -1.0;
		DirZ = 0.0;
	}
	else
	{
		DirX /= Length;
		DirY /= Length;
		DirZ /= Length;
	}

	// An up hint that is well conditioned against the light direction (a near-vertical light uses +X).
	double UpX = 0.0;
	double UpY = 0.0;
	double UpZ = 1.0;
	if (std::fabs(DirZ) > 0.999)
	{
		UpX = 1.0;
		UpY = 0.0;
		UpZ = 0.0;
	}

	// Side = normalize(cross(Up, Dir)); CorrectedUp = cross(Dir, Side).
	double SideX = (UpY * DirZ) - (UpZ * DirY);
	double SideY = (UpZ * DirX) - (UpX * DirZ);
	double SideZ = (UpX * DirY) - (UpY * DirX);
	double SideLength = std::sqrt((SideX * SideX) + (SideY * SideY) + (SideZ * SideZ));
	if (!(SideLength > 1.0e-9))
	{
		// Absolute last resort: a fixed basis. Orthonormal, deterministic, never NaN.
		SideX = 1.0;
		SideY = 0.0;
		SideZ = 0.0;
		SideLength = 1.0;
	}
	SideX /= SideLength;
	SideY /= SideLength;
	SideZ /= SideLength;

	const double UpCorrectedX = (DirY * SideZ) - (DirZ * SideY);
	const double UpCorrectedY = (DirZ * SideX) - (DirX * SideZ);
	const double UpCorrectedZ = (DirX * SideY) - (DirY * SideX);

	// The basis goes in the ROWS, because this matrix is used as `world -> light` (`TransformPoint` computes
	// `M * v`, so `out_i = sum_k M(k, i) * v_k`, and `out_0` must be `Side . world`). Storing the basis in the
	// COLUMNS instead would build the `light -> world` rotation, which is the transpose -- and a projection
	// composed with it produces a plausible-looking but wrong shadow map, which is exactly why the S2 test
	// re-projects the level centre and demands (0.5, 0.5).
	FVsmMat4D View = FVsmMat4D::Identity();
	View.Set(0, 0, SideX);
	View.Set(1, 0, SideY);
	View.Set(2, 0, SideZ);
	View.Set(3, 0, 0.0);
	View.Set(0, 1, UpCorrectedX);
	View.Set(1, 1, UpCorrectedY);
	View.Set(2, 1, UpCorrectedZ);
	View.Set(3, 1, 0.0);
	View.Set(0, 2, DirX);
	View.Set(1, 2, DirY);
	View.Set(2, 2, DirZ);
	View.Set(3, 2, 0.0);
	return View;
}

/// @brief The translation that puts a clipmap level's snapped centre at the origin of light view space.
[[nodiscard]] inline FVsmMat4D VsmMakeTranslation(double X, double Y, double Z) noexcept
{
	FVsmMat4D Result = FVsmMat4D::Identity();
	Result.Set(3, 0, -X);
	Result.Set(3, 1, -Y);
	Result.Set(3, 2, -Z);
	return Result;
}

/// @brief Builds a **Reverse-Z** orthographic `view -> clip` with an explicit depth range.
///
/// `z_ndc == 1` at `ZNear` (nearest to the light) and `z_ndc == 0` at `ZFar`. The clip-space `z` is already
/// in Vulkan's `[0, 1]` window, i.e. it is the DEVICE depth itself and needs no `* 0.5 + 0.5` remap anywhere
/// downstream (see §1b, which states that contract once and is what the sampler compares against).
///
/// `HalfExtent` is the half width in light view units, so light-view `x == HalfExtent` maps to `x_ndc == 1`.
[[nodiscard]] inline FVsmMat4D VsmMakeReverseZOrtho(double HalfExtent, double ZNear,
	double ZFar) noexcept
{
	const double SafeHalf = (HalfExtent > 1.0e-9) ? HalfExtent : 1.0e-9;
	const double SafeNear = ZNear;
	double SafeFar = ZFar;
	if (!(SafeFar > SafeNear + 1.0e-9))
	{
		SafeFar = SafeNear + 1.0e-6;
	}
	const double Range = SafeFar - SafeNear;

	FVsmMat4D Projection = FVsmMat4D::Identity();
	Projection.Set(0, 0, 1.0 / SafeHalf);
	Projection.Set(1, 1, 1.0 / SafeHalf);
	// z_ndc = (ZFar - z) / Range = (-1 / Range) * z + ZFar / Range  (Reverse-Z: 1 at the near end).
	Projection.Set(2, 2, -1.0 / Range);
	Projection.Set(3, 2, SafeFar / Range);
	return Projection;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1b) THE DEPTH-SPACE CONTRACT — what the page raster WRITES vs. what the sampler READS
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// A virtual shadow map has exactly ONE depth quantity, and it has to mean the same thing on both sides of
// the physical pool:
//
//   WRITE (`KVsmPageRasterFragmentBodyGlsl.glsl:6`): `floatBitsToUint(gl_FragCoord.z)`
//   READ  (`KVsmSamplingBodyGlsl.glsl:242-253`):      `ShadowUvz.z = (WorldToShadowUV * world).z / .w`
//
// They agree because every step from light-view depth to `gl_FragCoord.z` is the IDENTITY on `z`:
//
//   light-view z --`VsmMakeReverseZOrtho`--> clip z in [0, 1]   (Vulkan / UE convention, §1 above)
//   clip z       --`VsmMakeUvScaleBias`----> uv z == clip z      (`At(2,2) == 1`, `At(3,2) == 0`)
//   clip z       --viewport depth range---> device z == clip z  ([0, 1], `VsmRasterDeviceDepthFromNdc`)
//
// `gl_FragCoord.z` IS the device depth: Vulkan's viewport transform is `z_f = Min + z_ndc * (Max - Min)`,
// `IRHI.h:839-840` defaults the range to `[0, 1]`, and both page-raster call sites pass those numbers
// explicitly. UE 5.6 lives in the same space: its raster stores `asuint(SvPosition.z)`
// (`Engine/Shaders/Private/ShadowDepthPixelShader.usf:105-121`) and its sampler compares that against
// `ShadowUVz.z` (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:403-430`),
// while its `ClipToUVScaleTranslate` leaves `z` untouched exactly like `VsmMakeUvScaleBias`.
//
// The two mistakes this section exists to keep impossible are therefore both one-sided remaps: multiplying
// the READ or the WRITE side by `z * 0.5 + 0.5` (a GL-style `[-1, 1]` clip z, which a Vulkan projection
// never produces), or treating `ShadowUvz.z` as a linear distance rather than as device depth. Neither may
// be "fixed" on one side: the projection above is the single truth source and both ends read it.

/// @brief The `ndc -> uv` scale-bias: `u = 0.5 * ndc.x + 0.5`, `v = 0.5 * ndc.y + 0.5`, **`z` untouched**.
///
/// Every projection record folds this in (`AppendClipmapProjections` / `AppendLocalLightProjections`), which
/// is what lets the sampler work in UV space directly and what lets the page raster derive its per-page clip
/// matrix from the same record. The `z` row stays the identity because the chain above must not gain a step:
/// a scale here would silently put the writer in a different depth space from the reader.
[[nodiscard]] inline FMat4 VsmMakeUvScaleBias() noexcept
{
	FMat4 Result = FMat4::Identity();
	Result.At(0, 0) = 0.5f;
	Result.At(3, 0) = 0.5f;
	Result.At(1, 1) = 0.5f;
	Result.At(3, 1) = 0.5f;
	return Result;
}

/// @brief The page raster's viewport depth range (`IRHICommandList::SetViewport`'s `MinDepth` / `MaxDepth`).
///
/// A GL-style renderer would use `[-1, 1]` here, and then `gl_FragCoord.z` and the sampler's `ShadowUvz.z`
/// WOULD differ by `* 0.5 + 0.5`. Vulkan's window is `[0, 1]`, so the transform is the identity on `z` and
/// these two constants are what make that a stated fact instead of a coincidence of two literals.
inline constexpr float KVsmRasterViewportMinDepth = 0.0f;
inline constexpr float KVsmRasterViewportMaxDepth = 1.0f;

/// @brief `gl_FragCoord.z` for a clip-space `z`: Vulkan's viewport depth transform, `z_f = Min + z_ndc*(Max-Min)`.
///
/// With `KVsmRasterViewportMinDepth/MaxDepth` this is the identity; the function exists so the contract test
/// evaluates the SAME expression the hardware does rather than asserting `a == a`.
[[nodiscard]] inline constexpr float VsmRasterDeviceDepthFromNdc(float NdcZ) noexcept
{
	return KVsmRasterViewportMinDepth
		+ (NdcZ * (KVsmRasterViewportMaxDepth - KVsmRasterViewportMinDepth));
}

/// @brief One biased depth compare — the single-tap path's entire decision
///        (`KVsmSamplingBodyGlsl.glsl:252-253`).
///
/// Reverse-Z: a SMALLER stored value is FARTHER, so the receiver is LIT unless a NEARER occluder exists.
/// Kept here as well as in GLSL so the CPU contract test grades the inequality the shader runs, including
/// the SIGN of `Bias`: because it is ADDED to the receiver's depth, a POSITIVE bias is a lift toward the
/// light — the stored depth must beat the receiver by that much before it counts as an occluder, which is
/// what suppresses self-shadow acne without moving the shadow. The shipped `Config.DepthBias` is positive
/// (`+1.0e-4`, published unnegated by `SceneShadowFeeder`), and a `ZRangeScale == 1` level of 64 m radius
/// makes it `1.0e-4 * 128 m = 1.28 cm` at level 0, doubling with every coarser level's radius.
[[nodiscard]] inline float VsmSampleShadowSingleTapReference(float StoredDepth, float ReferenceDepth,
	float Bias) noexcept
{
	return (StoredDepth > (ReferenceDepth + Bias)) ? 0.0f : 1.0f;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// 2) S2 — the 17-level clipmap
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The world-space RADIUS of one absolute clipmap level.
///
/// UE's `FVirtualShadowMapClipmap::GetLevelRadius` is `2^(Level + 1)` in CENTIMETRES. Maho's world is
/// metric, so the ladder is rebased on the FIRST level instead of on the origin:
/// `Radius(Level) = NearLevelRadius * 2^(Level - FirstLevel)`. The SHAPE (one power of two per level, so a
/// level's texel is a fixed multiple of the next level's) is identical; only the absolute origin moves,
/// which is what lets level 6 be a 4 m radius (a ~1 mm texel) instead of a 128 m one, and level 22 be a
/// 262 km radius instead of a 84 km one.
[[nodiscard]] inline double VsmGetLevelRadius(std::uint32_t AbsoluteLevel, std::uint32_t FirstLevel,
	double NearLevelRadius) noexcept
{
	const double Base = (NearLevelRadius > 0.0) ? NearLevelRadius : 1.0;
	if (AbsoluteLevel >= FirstLevel)
	{
		const std::uint32_t Delta = AbsoluteLevel - FirstLevel;
		const std::uint32_t Shift = (Delta < 40u) ? Delta : 40u;
		return Base * static_cast<double>(1ull << Shift);
	}
	// Below the first level the radius keeps halving. That never happens for a well-formed clipmap, but a
	// pure function must answer something finite rather than trap.
	const std::uint32_t Delta = FirstLevel - AbsoluteLevel;
	const std::uint32_t Shift = (Delta < 40u) ? Delta : 40u;
	return Base / static_cast<double>(1ull << Shift);
}

/// @brief The absolute clipmap level a receiver at `DistanceFromOrigin` uses (`log2` semantics).
///
/// This is the core of S2 and the reason a clipmap has no cascade seams: the level is chosen from the
/// receiver's DISTANCE from the clipmap origin's `log2`, not from which cascade plane it happens to be
/// behind. UE's `CalcAbsoluteClipmapLevel` (`VirtualShadowMapProjectionCommon.ush:15-21`) is the same
/// expression.
[[nodiscard]] inline std::uint32_t VsmCalcAbsoluteClipmapLevel(double DistanceFromOrigin,
	std::uint32_t FirstLevel, double NearLevelRadius) noexcept
{
	const double Base = (NearLevelRadius > 0.0) ? NearLevelRadius : 1.0;
	const double SafeDistance = (DistanceFromOrigin > Base) ? DistanceFromOrigin : Base;
	const double Log = std::log2(SafeDistance / Base);
	if (!(Log > 0.0))
	{
		return FirstLevel;
	}
	if (Log >= 64.0)
	{
		return FirstLevel + 64u;
	}
	return FirstLevel + static_cast<std::uint32_t>(Log);
}

/// @brief `CalcAbsoluteClipmapLevel` plus the resolution bias and an extra per-consumer bias.
///
/// UE's `GetBiasedClipmapLevel` (`VirtualShadowMapPageMarking.usf:49-53`): the SUM is floored once, so a
/// `-0.6` bias and a `+0.6` bias cannot cancel into a different integer level.
[[nodiscard]] inline std::uint32_t VsmGetBiasedClipmapLevel(const FVsmDirectionalClipmap& Clipmap,
	double DistanceFromOrigin, double NearLevelRadius, float ExtraBias, float GlobalBias) noexcept
{
	const double AbsoluteLevel = static_cast<double>(VsmCalcAbsoluteClipmapLevel(DistanceFromOrigin,
		Clipmap.FirstLevel, NearLevelRadius));
	const double Biased = AbsoluteLevel
		+ static_cast<double>(Clipmap.ResolutionLodBias)
		+ static_cast<double>(GlobalBias)
		+ static_cast<double>(ExtraBias);
	if (!(Biased > 0.0))
	{
		return Clipmap.FirstLevel;
	}
	const auto Floored = static_cast<std::uint32_t>(Biased);
	return (Floored < Clipmap.FirstLevel) ? Clipmap.FirstLevel
		: ((Floored > Clipmap.LastLevel) ? Clipmap.LastLevel : Floored);
}

/// @brief Builds one clipmap level's projection, honouring whole-page centre snapping.
///
/// The snapping is the mechanism that makes a clipmap CACHEABLE: the centre is rounded to a multiple of
/// `PageWorldSize` in light view space, so moving the camera by less than a page does not change a single
/// byte of any level's projection — and therefore does not invalidate a single page. UE snaps to the level
/// RADIUS (`VirtualShadowMapClipmap.cpp:350-357`, i.e. 32 of this level's pages); snapping to the EXACT
/// page size is strictly finer, and it is what the S6 scroll reuse fraction is measured against.
[[nodiscard]] inline FVsmClipmapLevel VsmBuildClipmapLevel(std::uint32_t AbsoluteLevel,
	double ViewCenterX, double ViewCenterY, double ViewCenterZ, double NearLevelRadius,
	std::uint32_t FirstLevel, double ZRangeScale, std::int64_t PreviousPageOriginX,
	std::int64_t PreviousPageOriginY, FVsmClipmapScroll* OutScroll) noexcept
{
	FVsmClipmapLevel Level;
	Level.Level = AbsoluteLevel;
	Level.LevelRadius = VsmGetLevelRadius(AbsoluteLevel, FirstLevel, NearLevelRadius);
	Level.HalfLevelDim = 2.0 * Level.LevelRadius;
	Level.LevelWorldSpan = 2.0 * Level.HalfLevelDim;
	Level.PageWorldSize = Level.LevelWorldSpan / static_cast<double>(KVsmLevel0DimPagesXY);
	Level.TexelWorldSize = Level.PageWorldSize / static_cast<double>(KVsmPageSize);

	// ── Whole-page centre snapping (light view space) ────────────────────────────────────────────
	const double PageSnapUnitsX = std::floor((ViewCenterX / Level.PageWorldSize) + 0.5);
	const double PageSnapUnitsY = std::floor((ViewCenterY / Level.PageWorldSize) + 0.5);
	Level.CenterX = PageSnapUnitsX * Level.PageWorldSize;
	Level.CenterY = PageSnapUnitsY * Level.PageWorldSize;
	Level.CenterZ = ViewCenterZ;

	// The toroidal page origin is an exact integer by construction. Keeping it as an INTEGER (rather than
	// deriving it from the double centre) is what makes the scroll delta an exact subtraction.
	Level.PageOriginX = -static_cast<std::int64_t>(PageSnapUnitsX);
	Level.PageOriginY = -static_cast<std::int64_t>(PageSnapUnitsY);

	// ── The Reverse-Z orthographic depth range ───────────────────────────────────────────────────
	// Centred on the level centre and scaled by `ZRangeScale`. Keeping the range a function of the LEVEL
	// RADIUS only (never of the camera) is what lets a cached level survive motion along the light axis:
	// UE keeps a per-light cache entry's `ViewRadiusZ` stable for exactly this reason
	// (`VirtualShadowMapClipmap.cpp:383-447`).
	const double SafeZRangeScale = (ZRangeScale > 0.05) ? ZRangeScale : 0.05;
	const double ViewRadiusZ = Level.LevelRadius * SafeZRangeScale;
	Level.ZScale = -1.0 / (2.0 * ViewRadiusZ);
	Level.ZOffset = (Level.CenterZ + ViewRadiusZ) / (2.0 * ViewRadiusZ);

	// ── `view -> clip` (light view space, already centred) and `light -> clip` ───────────────────
	Level.ViewToClip = VsmMakeReverseZOrtho(Level.HalfLevelDim, Level.CenterZ - ViewRadiusZ,
		Level.CenterZ + ViewRadiusZ);
	// Translate in LIGHT VIEW space, i.e. BEFORE the projection (`V * T`); the depth translation is
	// already folded into `ZOffset`, so the translation's `z` component is zero.
	//
	// @note `WorldToClip` here is still `light view -> clip`: the caller that owns the LIGHT VIEW (this pure
	//       function does not receive it) post-multiplies by its world -> light matrix. Doing it that way
	//       keeps this function a function of the LEVEL alone, and it is what lets the S2 test build a level
	//       without building a whole clipmap.
	const FVsmMat4D LightViewToClip = Level.ViewToClip * VsmMakeTranslation(Level.CenterX, Level.CenterY, 0.0);
	Level.WorldToClip = LightViewToClip;
	Level.WorldToClipFloat = LightViewToClip.ToFloat();

	if (OutScroll != nullptr)
	{
		FVsmClipmapScroll Scroll;
		Scroll.DeltaPagesX = Level.PageOriginX - PreviousPageOriginX;
		Scroll.DeltaPagesY = Level.PageOriginY - PreviousPageOriginY;
		Scroll.TotalPages = KVsmLevel0DimPagesXY * KVsmLevel0DimPagesXY;
		// A scroll of `n` pages invalidates `n` entire page RINGS: `n * 128` pages per axis, saturating at
		// the level's size. That is the toroidal clipmap's whole point -- a one-page pan costs a 128-page
		// ring (0.8% of the level), not a full re-render.
		const std::uint64_t RingX = static_cast<std::uint64_t>(
			(Scroll.DeltaPagesX < 0) ? -Scroll.DeltaPagesX : Scroll.DeltaPagesX)
			* static_cast<std::uint64_t>(KVsmLevel0DimPagesXY);
		const std::uint64_t RingY = static_cast<std::uint64_t>(
			(Scroll.DeltaPagesY < 0) ? -Scroll.DeltaPagesY : Scroll.DeltaPagesY)
			* static_cast<std::uint64_t>(KVsmLevel0DimPagesXY);
		const std::uint64_t Invalidated = ((RingX + RingY) < Scroll.TotalPages)
			? (RingX + RingY) : Scroll.TotalPages;
		Scroll.InvalidatedPages = static_cast<std::uint32_t>(Invalidated);
		*OutScroll = Scroll;
	}
	return Level;
}

/// @brief Builds the whole `FirstLevel .. LastLevel` clipmap for one directional light.
///
/// @param OutClipmap      Filled with `LastLevel - FirstLevel + 1` levels in ascending level order.
/// @param PreviousClipmap `nullptr` on the first frame; otherwise last frame's clipmap, whose per-level
///                        `PageOrigin*` are the scroll baseline.
/// @param OutScrolls      Optional per-level scroll records (`OutClipmap.GetLevelCount()` entries).
[[nodiscard]] inline bool VsmBuildDirectionalClipmap(const FVsmConfig& Config,
	const FVsmDirectionalLightDesc& Desc, FVsmDirectionalClipmap& OutClipmap,
	const FVsmDirectionalClipmap* PreviousClipmap, std::vector<FVsmClipmapScroll>* OutScrolls)
{
	std::uint32_t FirstLevel = (Desc.FirstLevel != 0u) ? Desc.FirstLevel : Config.ClipmapFirstLevel;
	std::uint32_t LastLevel = (Desc.LastLevel != 0u) ? Desc.LastLevel : Config.ClipmapLastLevel;
	LastLevel = (LastLevel >= FirstLevel) ? LastLevel : FirstLevel;
	const double NearRadius = (Desc.NearLevelRadius > 0.0f)
		? static_cast<double>(Desc.NearLevelRadius)
		: static_cast<double>(Config.NearLevelRadius);

	OutClipmap.FirstLevel = FirstLevel;
	OutClipmap.LastLevel = LastLevel;
	OutClipmap.ResolutionLodBias = static_cast<std::uint32_t>((Desc.ResolutionLodBias > 0.0f)
		? Desc.ResolutionLodBias : 0.0f);
	OutClipmap.VsmIndexBase = Desc.VsmIndexBase;
	OutClipmap.Levels.clear();
	const std::size_t LevelCount = static_cast<std::size_t>(LastLevel - FirstLevel) + 1u;
	OutClipmap.Levels.reserve(LevelCount);
	if (OutScrolls != nullptr)
	{
		OutScrolls->clear();
		OutScrolls->reserve(LevelCount);
	}

	// The camera in light view space. The light VIEW is a pure rotation (zero translation), so the
	// camera's light-space position is `WorldToLightView * ViewOrigin` with no extra bookkeeping.
	const FVsmMat4D WorldToLightView = VsmMakeLightViewMatrix(Desc.LightDirection);
	const std::array<double, 4> ViewCenter = WorldToLightView.TransformPoint(
		static_cast<double>(Desc.ViewOrigin.X), static_cast<double>(Desc.ViewOrigin.Y),
		static_cast<double>(Desc.ViewOrigin.Z));

	for (std::uint32_t Level = FirstLevel; Level <= LastLevel; ++Level)
	{
		const std::size_t Index = static_cast<std::size_t>(Level - FirstLevel);
		std::int64_t PreviousOriginX = 0;
		std::int64_t PreviousOriginY = 0;
		if (PreviousClipmap != nullptr && Index < PreviousClipmap->Levels.size())
		{
			PreviousOriginX = PreviousClipmap->Levels[Index].PageOriginX;
			PreviousOriginY = PreviousClipmap->Levels[Index].PageOriginY;
		}
		FVsmClipmapScroll Scroll;
		FVsmClipmapLevel LevelData = VsmBuildClipmapLevel(Level, ViewCenter[0], ViewCenter[1],
			ViewCenter[2], NearRadius, FirstLevel, static_cast<double>(Desc.ZRangeScale),
			PreviousOriginX, PreviousOriginY, (OutScrolls != nullptr) ? &Scroll : nullptr);
		// Fold the light view in: `VsmBuildClipmapLevel` knows only the level, so the matrix it returns is
		// light-view -> clip and this is where it becomes world -> clip (the matrix every pass and every
		// projection record consumes).
		LevelData.WorldToClip = LevelData.WorldToClip * WorldToLightView;
		LevelData.WorldToClipFloat = LevelData.WorldToClip.ToFloat();
		if (OutScrolls != nullptr)
		{
			OutScrolls->push_back(Scroll);
		}
		OutClipmap.Levels.push_back(LevelData);
	}

	// The WORLD centre of each level: the inverse of the world -> light rotation. `WorldToLightView` now
	// stores its basis in the ROWS (so `M * v` is world -> light), which makes its TRANSPOSE `light -> world`:
	// `world_i = sum_k light_k * basis_k[i] = sum_k light_k * M(i, k)`.
	for (FVsmClipmapLevel& Level : OutClipmap.Levels)
	{
		Level.WorldCenterX = (Level.CenterX * WorldToLightView.At(0, 0))
			+ (Level.CenterY * WorldToLightView.At(0, 1)) + (Level.CenterZ * WorldToLightView.At(0, 2));
		Level.WorldCenterY = (Level.CenterX * WorldToLightView.At(1, 0))
			+ (Level.CenterY * WorldToLightView.At(1, 1)) + (Level.CenterZ * WorldToLightView.At(1, 2));
		Level.WorldCenterZ = (Level.CenterX * WorldToLightView.At(2, 0))
			+ (Level.CenterY * WorldToLightView.At(2, 1)) + (Level.CenterZ * WorldToLightView.At(2, 2));
	}
	return OutClipmap.IsValid();
}

/// @brief Projects a world position into one clipmap level's shadow UV + Reverse-Z depth.
///
/// @param OutUv `x` / `y` in `[0, 1]` over the level (V grows with light-view `+Y`), `z` the Reverse-Z
///              depth, `w` the clip `w` (always `1` for an orthographic level).
/// @return `false` when the position falls outside the level, i.e. "this level does not cover it".
[[nodiscard]] inline bool VsmProjectToLevelUv(const FVsmClipmapLevel& Level,
	const FVsmMat4D& WorldToLightView, double WorldX, double WorldY, double WorldZ,
	std::array<double, 4>& OutUv) noexcept
{
	const std::array<double, 4> ViewSpace = WorldToLightView.TransformPoint(WorldX, WorldY, WorldZ);
	const double ClipX = (ViewSpace[0] - Level.CenterX) / Level.HalfLevelDim;
	const double ClipY = (ViewSpace[1] - Level.CenterY) / Level.HalfLevelDim;
	const double ClipZ = (Level.ZScale * ViewSpace[2]) + Level.ZOffset;
	OutUv[0] = (ClipX * 0.5) + 0.5;
	OutUv[1] = (ClipY * 0.5) + 0.5;
	OutUv[2] = ClipZ;
	OutUv[3] = 1.0;
	return OutUv[0] >= 0.0 && OutUv[0] <= 1.0 && OutUv[1] >= 0.0 && OutUv[1] <= 1.0
		&& OutUv[2] >= 0.0 && OutUv[2] <= 1.0;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) S3 — page marking (the CPU reference, incl. page dilation)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Marks one world position's page in one clipmap level (the `MarkPage` body, S3).
///
/// The page-dilation half is a **direct port of `VirtualShadowMapPageMarking.usf:117-141`**:
///
/// ```hlsl
/// float2 PageAddressFloat = VirtualAddressFloat / float(VSM_PAGE_SIZE);
/// PageAddress2 = clamp(uint2(PageAddressFloat + PageDilationOffset), 0, MaxPageAddress);
/// PageAddress3 = clamp(uint2(PageAddressFloat - PageDilationOffset), 0, MaxPageAddress);
/// ```
///
/// Three properties follow from that expression and each one is load-bearing:
///   1. the offset is added to the **float PAGE address**, never to a texel address and never rounded to
///      whole pages: `0.05` means "the receiver sits in the outer 5 % of the page" (= ~6.4 texels of a
///      128-texel page), so a page whose receivers are all interior marks NOTHING extra;
///   2. the offset is a **single diagonal** (`PageDilationDither` is `±(1, 1)`, `PageMarking.usf:606-612`),
///      not a four-page cross and not a ring of `N` pages;
///   3. `PageDilationBorderSize == 0` really disables it, because `PageDilationOffset` becomes `0` and both
///      candidates truncate back to the main page.
///
/// @param DilationBorderSize The page-dilation BORDER as a fraction of one page (`Config.PageDilation*`,
///                           UE default `0.05`; `0` disables). The dither sign is chosen from the marked
///                           page's own parity -- the CPU analogue of UE's per-2x2-pixel-group
///                           `GroupIndex & 1 / & 2` (`PageMarking.usf:606-612`), so neighbouring pages pick
///                           different diagonals and the four corners are covered collectively.
/// @param OutMarks           Appended with the exact page plus at most two diagonal dilation pages.
/// @return `false` when the position is outside the level (the `bInClip` rejection).
[[nodiscard]] inline bool VsmMarkPageClipmap(const FVsmClipmapLevel& Level,
	const FVsmMat4D& WorldToLightView, double WorldX, double WorldY, double WorldZ,
	double DilationBorderSize, std::uint32_t VsmIndex, bool bMarkReceiverMask,
	std::vector<FVsmPageMark>& OutMarks)
{
	std::array<double, 4> Uv{};
	if (!VsmProjectToLevelUv(Level, WorldToLightView, WorldX, WorldY, WorldZ, Uv))
	{
		return false;
	}

	const std::uint32_t LevelTexels = VsmGetLevelDimsTexels(0u);
	const double AddressX = Uv[0] * static_cast<double>(LevelTexels);
	const double AddressY = Uv[1] * static_cast<double>(LevelTexels);
	const double MaxAddress = static_cast<double>(LevelTexels - 1u);
	const auto TexelX = static_cast<std::uint32_t>(std::clamp(AddressX, 0.0, MaxAddress));
	const auto TexelY = static_cast<std::uint32_t>(std::clamp(AddressY, 0.0, MaxAddress));
	const std::uint32_t PageX = TexelX >> KVsmLog2PageSize;
	const std::uint32_t PageY = TexelY >> KVsmLog2PageSize;

	FVsmPageMark Mark;
	Mark.VsmIndex = VsmIndex;
	Mark.MipLevel = 0;
	Mark.PageX = PageX;
	Mark.PageY = PageY;
	Mark.Flags = KVsmPageFlagAllocated | KVsmPageFlagDetailGeometry;
	if (bMarkReceiverMask)
	{
		Mark.ReceiverMask.Mark(TexelX & KVsmPageSizeMask, TexelY & KVsmPageSizeMask);
	}
	OutMarks.push_back(Mark);

	if (!(DilationBorderSize > 0.0))
	{
		return true;
	}

	// `PageDilationDither` (`PageMarking.usf:606-612`): ONE diagonal, chosen from a per-group parity.
	const double DitherX = ((PageX & 1u) != 0u) ? 1.0 : -1.0;
	const double DitherY = ((PageY & 1u) != 0u) ? 1.0 : -1.0;
	const double OffsetX = DilationBorderSize * DitherX;
	const double OffsetY = DilationBorderSize * DitherY;

	const double PageAddressX = AddressX / static_cast<double>(KVsmPageSize);
	const double PageAddressY = AddressY / static_cast<double>(KVsmPageSize);
	const double MaxPage = static_cast<double>((LevelTexels - 1u) >> KVsmLog2PageSize);

	const auto MarkCandidate = [&](double CandidateX, double CandidateY)
	{
		const auto AddressPageX = static_cast<std::uint32_t>(std::clamp(CandidateX, 0.0, MaxPage));
		const auto AddressPageY = static_cast<std::uint32_t>(std::clamp(CandidateY, 0.0, MaxPage));
		if (AddressPageX == PageX && AddressPageY == PageY)
		{
			return;
		}
		// A dilation page is marked for RENDERING but carries NO receiver: no on-screen pixel landed in
		// it, and a mask bit there would make S5's mip selection over-estimate coverage and blur a shadow
		// that has no receiver behind it. UE writes only `MarkPageAddress` for the two candidates too.
		FVsmPageMark DilationMark = Mark;
		DilationMark.PageX = AddressPageX;
		DilationMark.PageY = AddressPageY;
		DilationMark.ReceiverMask = FVsmReceiverMask{};
		OutMarks.push_back(DilationMark);
	};
	MarkCandidate(PageAddressX + OffsetX, PageAddressY + OffsetY);
	MarkCandidate(PageAddressX - OffsetX, PageAddressY - OffsetY);
	return true;
}

/// @brief Deterministic dedupe: sorts by `GetSortKey` and merges duplicate pages (flags / masks OR-ed).
[[nodiscard]] inline std::vector<FVsmPageMark> VsmMergePageMarks(std::vector<FVsmPageMark> Marks)
{
	std::sort(Marks.begin(), Marks.end(),
		[](const FVsmPageMark& Lhs, const FVsmPageMark& Rhs)
		{
			return Lhs.GetSortKey() < Rhs.GetSortKey();
		});
	std::vector<FVsmPageMark> Merged;
	Merged.reserve(Marks.size());
	for (const FVsmPageMark& Mark : Marks)
	{
		if (!Merged.empty() && Merged.back().GetSortKey() == Mark.GetSortKey())
		{
			Merged.back().Flags |= Mark.Flags;
			Merged.back().ReceiverMask.Merge(Mark.ReceiverMask);
			continue;
		}
		Merged.push_back(Mark);
	}
	return Merged;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3b) S3 — the COARSE pages (`MarkCoarsePages`) and the cross-level page transform
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `true` when a clipmap level owns the directional light's coarse pages.
///
/// Port of `VirtualShadowMapClipmap.cpp:548-556`:
/// ```cpp
/// if (Config.FirstCoarseLevel >= 0)
///     if ((ClipmapLevel >= Config.FirstCoarseLevel && ClipmapLevel <= Config.LastCoarseLevel)
///         || ClipmapLevelCountRemaining == 1)  // Always mark coarse pages in the last level
///         Data.Flags |= VSM_PROJ_FLAG_IS_COARSE_CLIP_LEVEL;
/// ```
/// The `LastCoarseLevel`/`FirstCoarseLevel` values are UE's (`:57-69`) and the last-level rule is UE's own
/// comment, not a Maho convenience: clouds and sky atmosphere sample the sun shadow without a screen pixel
/// of their own, and the last level is the only one that covers them.
[[nodiscard]] inline bool VsmIsCoarseClipLevel(std::uint32_t AbsoluteLevel, bool bIsLastLevel) noexcept
{
	return ((AbsoluteLevel >= KVsmCoarseFirstLevel && AbsoluteLevel <= KVsmCoarseLastLevel) || bIsLastLevel);
}

/// @brief `MarkCoarsePages` (`VirtualShadowMapPageMarking.usf:926-1011`): the pages that give every
///        consumer lowest-resolution data even where no screen pixel asks for a page.
///
/// Per projection, exactly as UE's kernel does it:
///   - **directional, `bIsCoarseClipLevel`** -> the **mip-0** page(s) around the clipmap origin:
///     `int4 PageAddressLowHigh = int4(floor(a - 0.5), ceil(a - 0.5))` over the float page address,
///     i.e. the surrounding 4 pages (`:977-987`, "Page addresses round down/truncate normally, so grab
///     the surrounding 4"). Flags are `VSM_FLAG_ALLOCATED` ONLY -- no `DETAIL_GEOMETRY` (`:960`), which is
///     what keeps non-Nanite / expensive detail geometry out of a page that is invalidated constantly.
///   - **directional, not coarse** -> nothing (`:962-986`).
///   - **local light / single-page VSM** -> the single page `(0, 0)` at `VSM_MAX_MIP_LEVELS - 1` = mip 7
///     (`:999-1010`, "always mark last mip for 'distant' light").
///   - every coarse page gets the FULL receiver mask (`MarkFullPageReceiverMask`, `:929-936`), because it
///     is the backstop for the consumers that have no primary-view pixel behind them.
///
/// Ordering matters and is handled by the caller: UE writes these FIRST and lets the per-pixel pass
/// OVERWRITE them (`VirtualShadowMapArray.cpp:2076-2081`, "Must do this *first*"), because the request
/// flags are plain stores, not atomics.
///
/// @param OutMarks Appended with the coarse marks of every coarse-capable projection.
[[nodiscard]] inline bool VsmMarkCoarsePages(std::span<const FVsmLightProjectionGpu> Projections,
	bool bWriteReceiverMask, std::vector<FVsmPageMark>& OutMarks)
{
	if (Projections.empty())
	{
		return false;
	}
	const std::uint32_t MaxPage = KVsmLevel0DimPagesXY - 1u;
	std::size_t Before = OutMarks.size();
	for (std::uint32_t Index = 0; Index < static_cast<std::uint32_t>(Projections.size()); ++Index)
	{
		const FVsmLightProjectionGpu& Record = Projections[Index];
		if ((Record.Meta[3] & KVsmProjectionFlagClipmap) != 0u)
		{
			if ((Record.Meta[3] & KVsmProjectionFlagCoarseClipLevel) == 0u)
			{
				continue;
			}
			// Project the clipmap ORIGIN (UE's `ClipmapWorldOriginOffset`) into mip 0's page space. Every
			// clipmap level is an ortho map of `KVsmLevel0DimPagesXY` pages per edge at mip 0, so the page
			// address is `uv * 128` with no mip arithmetic.
			const FVec4 Clip = Record.WorldToShadowUv
				* FVec4{ Record.LightParams[0], Record.LightParams[1], Record.LightParams[2], 1.0f };
			if (!(Clip.W > 0.0f))
			{
				continue;
			}
			const double U = static_cast<double>(Clip.X) / static_cast<double>(Clip.W);
			const double V = static_cast<double>(Clip.Y) / static_cast<double>(Clip.W);
			if (U < 0.0 || U > 1.0 || V < 0.0 || V > 1.0)
			{
				continue;
			}
			const double PageAddressX = U * static_cast<double>(KVsmLevel0DimPagesXY);
			const double PageAddressY = V * static_cast<double>(KVsmLevel0DimPagesXY);
			const auto ClampPage = [MaxPage](double Value) noexcept
			{
				if (!(Value > 0.0))
				{
					return 0u;
				}
				const auto Page = static_cast<std::uint32_t>(Value);
				return (Page < MaxPage) ? Page : MaxPage;
			};
			const std::uint32_t LowX = ClampPage(std::floor(PageAddressX - 0.5));
			const std::uint32_t LowY = ClampPage(std::floor(PageAddressY - 0.5));
			const std::uint32_t HighX = ClampPage(std::ceil(PageAddressX - 0.5));
			const std::uint32_t HighY = ClampPage(std::ceil(PageAddressY - 0.5));
			const std::uint32_t Corners[4][2] = {
				{ LowX, LowY }, { LowX, HighY }, { HighX, LowY }, { HighX, HighY },
			};
			for (const auto& Corner : Corners)
			{
				FVsmPageMark Mark;
				Mark.VsmIndex = Index;
				Mark.MipLevel = 0u;
				Mark.PageX = Corner[0];
				Mark.PageY = Corner[1];
				Mark.Flags = KVsmPageFlagAllocated;
				if (bWriteReceiverMask)
				{
					Mark.ReceiverMask = FVsmReceiverMask::Full();
				}
				OutMarks.push_back(Mark);
			}
			continue;
		}

		// A local light / single-page virtual shadow map: ONE page, the coarsest mip, address `(0, 0)`.
		FVsmPageMark Mark;
		Mark.VsmIndex = Index;
		Mark.MipLevel = KVsmMaxMipLevels - 1u;
		Mark.PageX = 0u;
		Mark.PageY = 0u;
		Mark.Flags = KVsmPageFlagAllocated;
		if (bWriteReceiverMask)
		{
			Mark.ReceiverMask = FVsmReceiverMask::Full();
		}
		OutMarks.push_back(Mark);
	}
	return OutMarks.size() > Before;
}

/// @brief The affine map between two clipmap levels' shadow UV / depth (`CalcClipmapRelativeTransform`,
///        `VirtualShadowMapProjectionCommon.ush:157-189`).
///
/// UE derives it from the two projections' `ClipmapCornerRelativeOffset` plus the ortho depth translation:
/// `Scale = 1 / (1 << LevelOffset)`, `Bias.z = OffsetZB - Scale * OffsetZA`. Maho's clipmap levels are
/// independent ortho maps whose snapped centres are kept in light-view space (`FVsmClipmapLevel::CenterX`
/// / `CenterY`), so the SAME affine map is available in closed form:
///
/// ```text
/// uvA = 0.5 + (p - cA) / (2 * halfA)          uvB = 0.5 + (p - cB) / (2 * halfB)
/// =>  uvB = uvA * Scale + 0.5 * (1 - Scale) + (cA - cB) / (2 * halfB),   Scale = halfA / halfB
/// ```
///
/// `Scale == 2^-k` because each level doubles its radius, and the depth term is the same ratio applied to
/// the Reverse-Z translation (`ZOffset`), which is what makes a coarse level's stored depth comparable to
/// the receiver's own level.
struct FVsmClipmapRelativeTransform
{
	/// @brief `halfA / halfB` (`2^-k` for `k` levels of offset).
	double Scale = 1.0;

	/// @brief The uv bias of the coarse level (`uvB = uvA * Scale + BiasX/Y`).
	double BiasX = 0.0;
	double BiasY = 0.0;

	/// @brief `OffsetZB - Scale * OffsetZA`: converts a coarse-level depth into the fine level's range.
	double DepthBias = 0.0;
};

/// @brief Builds the transform from a FINE level to a COARSER one (see the struct's derivation).
[[nodiscard]] inline FVsmClipmapRelativeTransform VsmCalcClipmapRelativeTransform(
	const FVsmClipmapLevel& Fine, const FVsmClipmapLevel& Coarse) noexcept
{
	FVsmClipmapRelativeTransform Result;
	const double CoarseHalf = (Coarse.HalfLevelDim > 1.0e-12) ? Coarse.HalfLevelDim : 1.0;
	Result.Scale = Fine.HalfLevelDim / CoarseHalf;
	Result.BiasX = (0.5 * (1.0 - Result.Scale)) + ((Fine.CenterX - Coarse.CenterX) / (2.0 * CoarseHalf));
	Result.BiasY = (0.5 * (1.0 - Result.Scale)) + ((Fine.CenterY - Coarse.CenterY) / (2.0 * CoarseHalf));
	// The depth half of `CalcClipmapRelativeTransform` (`ProjectionCommon.ush:185-188`).
	const double ZScaleRatio = (std::fabs(Fine.ZScale) > 1.0e-30) ? (Coarse.ZScale / Fine.ZScale) : 1.0;
	Result.DepthBias = Coarse.ZOffset - (ZScaleRatio * Fine.ZOffset);
	return Result;
}

/// @brief `CalcClipmapOffsetLevelPage` (`VirtualShadowMapProjectionCommon.ush:180-189`): the page of the
///        COARSER level that a page of the fine level maps to.
///
/// UE evaluates it entirely in integer math because its sampler and its `PropagateMappedMips` must agree on
/// ONE page. The same agreement is what matters here: `VsmCalcClipmapFallbackPage` below floors this value
/// and that single coarse page is written into the FINE page's own entry, which is exactly the page the
/// sampler re-projects the receiver into. There is no 2x2 block: the page grids of two clipmap levels are
/// nested (`Scale == 2^-k` and both centres are snapped to their own page size), so a fine page is strictly
/// INSIDE one coarse page and never straddles two.
///
/// @param BasePageX/Y The FINE page address (integer).
/// @param CoarsePageDim Pages per edge of the coarse level (all clipmap levels: `128`).
/// @return The coarse page address as a FLOAT (before flooring).
[[nodiscard]] inline std::array<double, 2> VsmCalcClipmapOffsetLevelPage(double BasePageX,
	double BasePageY, const FVsmClipmapRelativeTransform& Transform, double CoarsePageDim) noexcept
{
	// The page's own centre, in the fine level's uv.
	const double UvX = (BasePageX + 0.5) / static_cast<double>(KVsmLevel0DimPagesXY);
	const double UvY = (BasePageY + 0.5) / static_cast<double>(KVsmLevel0DimPagesXY);
	const double CoarseU = (UvX * Transform.Scale) + Transform.BiasX;
	const double CoarseV = (UvY * Transform.Scale) + Transform.BiasY;
	return { CoarseU * CoarsePageDim, CoarseV * CoarsePageDim };
}

/// @brief The COARSE page a fine page falls back to, as an in-range integer page address.
///
/// `CalcClipmapOffsetLevelPage` returns a float; this is its integer form plus the
/// `IsVirtualShadowMapPageAddressValid` bound check UE performs before it reads the coarse entry
/// (`VirtualShadowMapPageManagement.usf:318-327`). A fine page whose mapped coarse page is off the coarse
/// level (the two levels have different snapped centres) has NO fallback: writing one would name a page
/// outside the coarse map, which the sampler can never re-project into.
///
/// @param Fine    The RECEIVER's level.
/// @param Coarse  A strictly coarser level of the same clipmap.
/// @return `false` when the mapped page is outside the coarse level's `128 x 128` page grid.
[[nodiscard]] inline bool VsmCalcClipmapFallbackPage(const FVsmClipmapLevel& Fine,
	const FVsmClipmapLevel& Coarse, std::uint32_t FinePageX, std::uint32_t FinePageY,
	std::uint32_t& OutCoarsePageX, std::uint32_t& OutCoarsePageY) noexcept
{
	const FVsmClipmapRelativeTransform Transform = VsmCalcClipmapRelativeTransform(Fine, Coarse);
	const std::array<double, 2> PageFloat = VsmCalcClipmapOffsetLevelPage(
		static_cast<double>(FinePageX), static_cast<double>(FinePageY), Transform,
		static_cast<double>(KVsmLevel0DimPagesXY));
	const auto PageX = static_cast<std::int64_t>(std::floor(PageFloat[0]));
	const auto PageY = static_cast<std::int64_t>(std::floor(PageFloat[1]));
	const auto PageDim = static_cast<std::int64_t>(KVsmLevel0DimPagesXY);
	if (PageX < 0 || PageY < 0 || PageX >= PageDim || PageY >= PageDim)
	{
		return false;
	}
	OutCoarsePageX = static_cast<std::uint32_t>(PageX);
	OutCoarsePageY = static_cast<std::uint32_t>(PageY);
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3b-2) D3 — the hierarchical pointer chains (`PropagateMappedMips`, BOTH branches)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// One rule, two readings of `LodOffset` (`VirtualShadowMapPageManagement.usf:270-380`):
//
//   - LOCAL lights (`:337-380`): `LodOffset` is a MIP offset inside ONE virtual shadow map. The pass
//     walks each requested page from the COARSEST mip down to the finest, remembers the last mip that is
//     `bThisLODValid`, and writes that page's physical address into every FINER mip's entry with
//     `MipOffset = MappedPageLevel - Level`.
//   - DIRECTIONAL lights (`:281-336`): each clipmap level is its own virtual shadow map, so `LodOffset` is
//     a CLIPMAP LEVEL offset. The pass reads the RECEIVER's own level-0 entry; if it is not
//     `bThisLODValid` it searches COARSER levels for the first resident page and writes
//     `ShadowEncodePageTable(pPage.PhysicalAddress, ClipmapOffset)` into the RECEIVER's own entry.
//
// Both branches therefore write the pointer into the FINER table and point UPWARD at a COARSER resident
// page. The sampler is the other half of that contract and reads it as `SampledMip = MinMip + LodOffset`
// (`VirtualShadowMapProjectionCommon.ush:203-229`, `KVsmSamplingBodyGlsl.glsl`), which only ever lands on
// the resident page if the offset is a POSITIVE jump from the entry's own level. Writing the same offset
// into the COARSER table (the inversion this type replaces) makes the sampler jump one level too far, read
// a page nobody rendered, and answer "fully lit" -- silently, because a missing page is a legal answer.
//
// Both functions below are pure: the residency question is a caller-supplied predicate, so the unit test
// can grade the direction against a synthetic residency set and the module can grade it against its real
// page table, with ONE implementation between them.

/// @brief One page-table pointer a coarse -> fine propagation writes.
struct FVsmMappedPagePointer
{
	/// @brief The virtual shadow map whose table receives the entry (always the FINER of the two).
	std::uint32_t VsmIndex = 0;

	/// @brief The mip the entry lives at: the fine mip (local) / `0` (clipmap, whose pages are mip-0 only).
	std::uint32_t MipLevel = 0;

	/// @brief The page address AT `MipLevel` (the sampler's own address, so the entry is found).
	std::uint32_t PageX = 0;
	std::uint32_t PageY = 0;

	/// @brief How many levels the sampler jumps UP from this entry to reach the resident page (`>= 1`).
	std::uint32_t LodOffset = 0;

	/// @brief The RESIDENT page's physical slot, shared by every entry of one chain.
	std::uint32_t PhysPageX = 0;
	std::uint32_t PhysPageY = 0;
};

/// @brief Capacity of one chain: the longest is a clipmap jump of every level (`KVsmClipmapLevelCount - 1`).
inline constexpr std::uint32_t KVsmMappedPointerChainCapacity = KVsmClipmapLevelCount;

/// @brief A completed coarse -> fine chain (fixed capacity, no allocation: this runs per marked page).
struct FVsmMappedPageChain
{
	std::array<FVsmMappedPagePointer, KVsmMappedPointerChainCapacity> Pointers{};
	std::uint32_t Count = 0;

	[[nodiscard]] bool IsEmpty() const noexcept { return Count == 0u; }
};

/// @brief The residency question both chains ask: `true` = a page is RESIDENT (rendered) at this address.
///
/// A HIERARCHICAL POINTER does not answer yes: it names a page at another level, so treating it as
/// resident would build a chain out of pointers and lose the only real physical address in it.
using FVsmPageResidentFn = bool (*)(const void* Context, std::uint32_t VsmIndex, std::uint32_t MipLevel,
	std::uint32_t PageX, std::uint32_t PageY, std::uint32_t& OutPhysPageX, std::uint32_t& OutPhysPageY);

/// @brief The LOCAL-light chain: a page at `MipLevel` that is not resident asks the coarser MIPS.
///
/// Mirrors `VirtualShadowMapPageManagement.usf:350-379`: the nearest resident mip wins (`break` on the
/// first hit while scanning upward), and EVERY level between the requested one and that resident mip gets
/// an entry, because a receiver at any of them re-projects into the same page chain.
[[nodiscard]] inline FVsmMappedPageChain VsmBuildLocalMipPointerChain(std::uint32_t VsmIndex,
	std::uint32_t MipLevel, std::uint32_t PageX, std::uint32_t PageY, const void* Context,
	FVsmPageResidentFn IsResidentAt) noexcept
{
	FVsmMappedPageChain Chain;
	// Clipmap levels are mip-0 only, and the local chain never crosses into another virtual shadow map.
	for (std::uint32_t ResidentMip = MipLevel + 1u; ResidentMip < KVsmMaxMipLevels; ++ResidentMip)
	{
		const std::uint32_t Shift = ResidentMip - MipLevel;
		std::uint32_t PhysPageX = 0u;
		std::uint32_t PhysPageY = 0u;
		if (!IsResidentAt(Context, VsmIndex, ResidentMip, PageX >> Shift, PageY >> Shift, PhysPageX,
				PhysPageY))
		{
			continue;
		}
		for (std::uint32_t Level = MipLevel; Level < ResidentMip; ++Level)
		{
			if (Chain.Count >= KVsmMappedPointerChainCapacity)
			{
				break;
			}
			const std::uint32_t Down = Level - MipLevel;
			FVsmMappedPagePointer& Pointer = Chain.Pointers[Chain.Count];
			Pointer.VsmIndex = VsmIndex;
			Pointer.MipLevel = Level;
			Pointer.PageX = PageX >> Down;
			Pointer.PageY = PageY >> Down;
			Pointer.LodOffset = ResidentMip - Level;
			Pointer.PhysPageX = PhysPageX;
			Pointer.PhysPageY = PhysPageY;
			++Chain.Count;
		}
		return Chain;
	}
	return Chain;
}

/// @brief The DIRECTIONAL chain: a page of the receiver's clipmap level asks the COARSER LEVELS.
///
/// Mirrors `VirtualShadowMapPageManagement.usf:298-333`. `FineIndex` is the receiver's level INDEX inside
/// `Clipmap` (not the absolute level and not the VSM index); the first resident coarser level wins, and
/// every level between the receiver's and that one gets an entry whose page address is that level's own
/// (`VsmCalcClipmapFallbackPage`), which is precisely the page the sampler re-projects the receiver into.
[[nodiscard]] inline FVsmMappedPageChain VsmBuildClipmapPointerChain(
	const FVsmDirectionalClipmap& Clipmap, std::uint32_t FineIndex, std::uint32_t PageX,
	std::uint32_t PageY, const void* Context, FVsmPageResidentFn IsResidentAt) noexcept
{
	FVsmMappedPageChain Chain;
	const std::uint32_t LevelCount = Clipmap.GetLevelCount();
	if (FineIndex >= LevelCount || !Clipmap.IsValid())
	{
		return Chain;
	}
	const FVsmClipmapLevel& Fine = Clipmap.Levels[FineIndex];
	for (std::uint32_t ResidentIndex = FineIndex + 1u; ResidentIndex < LevelCount; ++ResidentIndex)
	{
		std::uint32_t CoarsePageX = 0u;
		std::uint32_t CoarsePageY = 0u;
		if (!VsmCalcClipmapFallbackPage(Fine, Clipmap.Levels[ResidentIndex], PageX, PageY, CoarsePageX,
				CoarsePageY))
		{
			continue; // off the coarse level: no fallback exists for this page
		}
		std::uint32_t PhysPageX = 0u;
		std::uint32_t PhysPageY = 0u;
		if (!IsResidentAt(Context, Clipmap.VsmIndexBase + ResidentIndex, 0u, CoarsePageX, CoarsePageY,
				PhysPageX, PhysPageY))
		{
			continue;
		}
		for (std::uint32_t Level = FineIndex; Level < ResidentIndex; ++Level)
		{
			if (Chain.Count >= KVsmMappedPointerChainCapacity)
			{
				break;
			}
			std::uint32_t LevelPageX = 0u;
			std::uint32_t LevelPageY = 0u;
			if (!VsmCalcClipmapFallbackPage(Fine, Clipmap.Levels[Level], PageX, PageY, LevelPageX,
					LevelPageY))
			{
				continue; // this level's copy of the page is outside its grid: nothing to point from
			}
			FVsmMappedPagePointer& Pointer = Chain.Pointers[Chain.Count];
			Pointer.VsmIndex = Clipmap.VsmIndexBase + Level;
			Pointer.MipLevel = 0u;
			Pointer.PageX = LevelPageX;
			Pointer.PageY = LevelPageY;
			Pointer.LodOffset = ResidentIndex - Level;
			Pointer.PhysPageX = PhysPageX;
			Pointer.PhysPageY = PhysPageY;
			++Chain.Count;
		}
		return Chain;
	}
	return Chain;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3c) S3 — the page raster's per-page clip matrix (`uv -> page clip`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `uv -> page clip` for one page: `x_clip = 2 * PageDim * (u - u0) - 1`, `PageDim = 128 >> Mip`.
///
/// Derivation (the ONLY correct scale): the page GRID at `MipLevel` is `PageDim` pages per edge, so ONE page
/// occupies exactly `1 / PageDim` of the level's uv. Mapping that span onto the page raster's clip window
/// `[-1, +1]` (a span of `2`) requires
///
/// ```text
/// Scale = 2 / (1 / PageDim) = 2 * PageDim
/// u = u0               -> x_clip = -1     (the page's own left/top corner is at the NDC corner)
/// u = u0 + 1/PageDim   -> x_clip = +1     (its right/bottom corner is at the opposite NDC corner)
/// ```
///
/// so the scale is `2 * Dim` and the `- 1` puts the page's own corner at NDC. Folding this onto the shadow
/// matrix gives the raster its per-page projection with no branch and no page-table lookup in the shader.
///
/// **Why the scale may NOT be written as the constant `2 * KVsmPageSize` (= `256`).** That spelling is only
/// right at `MipLevel == 0`, where `PageDim == KVsmLevel0DimPagesXY == KVsmPageSize == 128` and the two
/// expressions coincide. At `MipLevel > 0` the page's uv span is `1 / PageDim`, so a fixed `256` magnifies the
/// page by `256 / (2 * PageDim) = 128 / PageDim` and the page's own `128 x 128` viewport therefore shows only
/// the `PageDim / 128 = 2^-Mip` strip of the uv range it is supposed to cover — at mip 1 half of the page's
/// data lands outside its clip window, at mip 7 (a whole level in ONE page) `1/128` of it does. The shadow
/// then pops, drifts and leaks at every coarse level; nothing about the pixel path can hide it.
///
/// The `-1` put-apart and the per-mip grid are UE's: the `2 * uv - 1` affine is `UVToClip`
/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:200-204`), applied to the
/// PAGE's own uv; the `PageDim` it divides by and scales to is UE's `CalcLevelDimsPages`
/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:69-77`, `1 << (VSM_LOG2_LEVEL0_DIM_PAGES_XY - Level)`),
/// and `CalcLevelDimsTexels` (`:79-82`) is the same grid in texels. A page is
/// `KVsmPageSize` texels at EVERY mip, so the level's `PageDim * 128` texels and its `PageDim` pages are the
/// same cells — only their uv size changes, and that is what the scale follows.
///
/// @param MipLevel The page's mip. The page GRID is `128 >> Mip` pages per edge at that mip, so BOTH `u0` and
///                 the scale must use THAT count: a mip-7 coarse page is the whole level (`1` page per edge)
///                 and a `/128` origin would rasterise only its bottom-right corner, while a `/128`-sized
///                 scale would rasterise only its bottom-right `1/128` strip — the two halves of the same
///                 bug (one in the origin, one in the scale).
///
/// **This is the mechanism's SINGLE definition of the page clip matrix** (origin AND scale, both from the
/// page grid of the page's own mip). It used to be a private helper of `VirtualShadowMapModule.cpp`'s
/// anonymous namespace, which forced every GPU consumer to re-derive the arithmetic in GLSL with nothing to
/// diff against -- the exact drift a public reference exists to prevent.
/// Its element-for-element GLSL twin is `VsmMakePageClipFromUv` in `VsmShaders.h`: change one, change the
/// other (改一处必改另一处).
[[nodiscard]] inline FMat4 VsmMakePageClipFromUvForMip(std::uint32_t PageX, std::uint32_t PageY,
	std::uint32_t MipLevel) noexcept
{
	const std::uint32_t PageDim = VsmGetLevelPageDim(MipLevel);
	const float Dim = static_cast<float>((PageDim > 0u) ? PageDim : 1u);
	const float U0 = static_cast<float>(PageX) / Dim;
	const float V0 = static_cast<float>(PageY) / Dim;
	// `2 * PageDim`, NOT `2 * KVsmPageSize`: see the derivation above. The two agree only at mip 0.
	const float Scale = 2.0f * Dim;

	FMat4 Result = FMat4::Identity();
	Result.At(0, 0) = Scale;
	Result.At(1, 1) = Scale;
	Result.At(3, 0) = -(Scale * U0) - 1.0f;
	Result.At(3, 1) = -(Scale * V0) - 1.0f;
	return Result;
}

/// @brief `VsmMakePageClipFromUvForMip` at `MipLevel == 0`.
///
/// At mip 0 the page grid is `KVsmLevel0DimPagesXY` = `128` pages per edge
/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:79-82` at `Level == 0`),
/// so `u0` is `PageX / 128` AND the scale is `2 * 128 = 256` — the only mip at which the constant
/// `2 * KVsmPageSize` happens to be right (see `VsmMakePageClipFromUvForMip`'s derivation). The wrapper
/// exists so a mip-0 call site states that invariant instead of spelling a `0u` it could get wrong.
[[nodiscard]] inline FMat4 VsmMakePageClipFromUv(std::uint32_t PageX, std::uint32_t PageY) noexcept
{
	return VsmMakePageClipFromUvForMip(PageX, PageY, 0u);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// 3c-2) THE PHYSICAL PAGE'S DEPTH FIELD — the two storages that must be written together
// ══════════════════════════════════════════════════════════════════════════════════════════════════════
//
// Maho's page raster keeps "the nearest occluder" in TWO storages, produced by ONE fragment
// (`KVsmPageRasterFragmentBodyGlsl.glsl`):
//
//   * the POOL texel (an `R32_UINT` colour attachment) — the value the sampler reads through
//     `VsmSampleResidentPage`, i.e. `floatBitsToUint(gl_FragCoord.z)`;
//   * the DEPTH ATTACHMENT (`D32_SFloat`) — what decides WHICH fragment wins (`Greater` under Reverse-Z).
//
// UE needs only the first, because its raster writes the pool UAV with `InterlockedMax`
// (`Engine/Shaders/Private/ShadowDepthPixelShader.usf:105-121`) after the page was cleared to `0`
// (`.../VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:868-892`): there, the "keep the maximum"
// state IS the pool. A hardware depth test cannot atomic-max, so Maho's equivalent additionally requires the
// two storages to be INITIALISED to the far plane together and WRITTEN together — a property of pipeline
// state that no compiler and no single-sided depth value can check.
//
// The failure mode of a partial init is not "a slightly wrong shadow". The colour is reset to the far plane,
// the depth attachment still holds the PREVIOUS frame's nearest occluder, every caster then fails `Greater`,
// the page keeps reading "far", and the sun is fully lit from the second frame onward — with the page chain,
// the page table and the draw list all provably correct. `FVsmRasterPageDepthField` below is that contract in
// CPU form; the `Vsm.SamplingDepthSpaceContract` case drives it exactly as the pass does (init -> rasterise ->
// init -> rasterise) and demands that a page re-rendered in frame N ends up with the SAME field as one
// rendered in frame 1.

/// @brief The far plane in the page raster's device-depth space: what an initialised page's depth FIELD holds.
///
/// Reverse-Z far == `0` (`VsmMakeReverseZOrtho` maps `z_view == ZFar` to `z_ndc == 0`), and it is the same
/// zero the pool's `R32_UINT` texel carries (`floatBitsToUint(0.0f) == 0`), which is why one value can
/// initialise both storages.
inline constexpr float KVsmPageInitDepth = 0.0f;

/// @brief One physical texel's depth, as the page-raster pass produces it (§3c-2).
struct FVsmRasterPageDepthField
{
	/// @brief The pool value the sampler reads (Reverse-Z device depth; `0` = far plane).
	float PoolDepth = KVsmPageInitDepth;

	/// @brief The hardware depth attachment's value (`Greater` keeps the nearest occluder).
	float DepthAttachment = KVsmPageInitDepth;

	/// @brief The per-page init draw: BOTH storages return to the far plane.
	///
	/// This is `RecordPageInitDraws` + `PageInitPipeline`. The init pass must run with the depth test
	/// ENABLED and `CompareOp::Always`, because Vulkan disables depth WRITES whenever
	/// `depthTestEnable == VK_FALSE` — a "depth write without a depth test" does not exist in that API.
	void Init() noexcept
	{
		PoolDepth = KVsmPageInitDepth;
		DepthAttachment = KVsmPageInitDepth;
	}

	/// @brief One caster fragment; `true` when it passed the depth test and therefore WROTE the pool.
	///
	/// The order is the mechanism's: test against the depth attachment first, then write both. A fragment at
	/// exactly the stored depth does NOT pass (strict `Greater`), which is why the init has to happen before
	/// the casters of every re-rendered page.
	bool Rasterize(float FragmentDepth) noexcept
	{
		if (!(FragmentDepth > DepthAttachment))
		{
			return false;
		}
		DepthAttachment = FragmentDepth;
		PoolDepth = FragmentDepth;
		return true;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// 3d) O6 — the page ↔ caster bucket: which casters ONE page must draw, as one `[first, count)` range
// ══════════════════════════════════════════════════════════════════════════════════════════════════════
//
// **What O6 is.** UE does not draw a page's casters by walking every instance: `CullPerPageDrawCommandsCs`
// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapBuildPerPageDrawCommands.usf:150-430`) tests each
// instance against each mip view's page rect and appends only the survivors to that instance's visible list,
// so a page's draw command carries the instances that can actually touch it. That is the mechanism this
// section is the CPU reference for: a page's CASTER BUCKET plus the `[FirstIndex, IndexCount)` range the draw
// command reads (`FVsmCasterRangePerPage`, `Private/VsmGpuPageWorkItems.h:170-184`).
//
// **Why it is a CPU reference and not (yet) the GPU shader.** The GPU half of O6 needs the page list that
// lives on the device (M4-B's `PagesToRaster`); Maho's per-caster mesh raster can only be recorded from a page
// list the host can name, because a caster is its own GPU-resident vertex/index buffer with its own
// `LocalToWorld`. So the SAME bucket arithmetic runs here, on the host, over the pages the host is about to
// rasterise — one definition of "which casters does this page need", shared by the raster and by the contract
// test, which is what keeps a future GPU port honest instead of a second opinion.
//
// **Conservativeness is the contract.** A caster must be in a page's bucket whenever its world AABB can touch
// that page, and the rect is derived from the AABB's eight projected corners — the same conservative test UE
// does with `GetScreenRect(ViewRect, FrustumCull, 4)`
// (`VirtualShadowMapBuildPerPageDrawCommands.usf:290`, `VirtualShadowMapPageOverlap.ush`). A caster behind the
// projection plane makes the uv projection meaningless, and the answer there is the WHOLE page grid
// (`bCoversAllPages`), never "skip it": dropping a caster that straddles the light's own plane is how a wall
// whose light sits inside it loses the wall's shadow.

/// @brief The page rectangle one world AABB covers under one projection record — O6's only culling key.
struct FVsmCasterPageRect
{
	/// @brief `false` when the caster contributes nothing at all to this projection (outside its uv/depth
	///        window), in which case no page must be given it.
	bool bVisible = false;

	/// @brief `true` when the rect covers the projection's WHOLE page grid (a corner at/behind the
	///        projection plane). `PageMin*` / `PageMax*` are then `0` / `PageDim - 1`.
	bool bCoversAllPages = false;

	std::uint32_t PageMinX = 0;
	std::uint32_t PageMinY = 0;
	std::uint32_t PageMaxX = 0;
	std::uint32_t PageMaxY = 0;
};

/// @brief One page's caster range: byte-for-byte the shape of `FVsmCasterRangePerPage`.
///
/// `FirstIndex` / `IndexCount` name a contiguous run of the flat caster-index list a bucket build produces,
/// and `VertexOffset` is the indirect command's base vertex (`0` for the mesh path: the caster identity is
/// carried by the list entry, not by an offset into a merged vertex stream).
struct FVsmPageCasterRange
{
	std::uint32_t FirstIndex = 0;
	std::uint32_t IndexCount = 0;
	std::int32_t  VertexOffset = 0;
};

/// @brief What one bucket build produced, in the numbers an acceptance report needs.
struct FVsmPageCasterBucketStats
{
	/// @brief Pages offered this call (one range per page, in the caller's order).
	std::uint32_t Pages = 0;

	/// @brief Pages whose bucket is non-empty (`IndexCount > 0`).
	std::uint32_t PagesWithCasters = 0;

	/// @brief `(page, caster)` pairs stored across every bucket.
	std::uint32_t CasterEntries = 0;

	/// @brief Pages whose bucket hit `MaxCastersPerPage` (the per-page draw budget).
	std::uint32_t PagesCapped = 0;

	/// @brief Casters rejected by the coverage-ball test (they cannot reach the projection at all).
	std::uint32_t CastersOutOfReach = 0;

	/// @brief Distinct casters that landed in at least one bucket (the ones the raster will draw).
	std::uint32_t CastersBucketed = 0;

	/// @brief Histogram of the per-page caster count: `[0]` = 0 casters, `[1]` = 1, `[2]` = 2-3, `[3]` = 4-7,
	///        `[4]` = 8-15, `[5]` = 16-31, `[6]` = 32-63, `[7]` = 64+. Buckets are wide on purpose: the shape
	///        of the distribution is what proves the buckets are per-page and not per-map.
	std::array<std::uint32_t, 8> PageCasterHistogram = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
};

/// @brief The world-space ball a projection record can possibly see (its clipmap level, or its light).
///
/// `LightParams` carries the clipmap's world origin (or the light's position) and, in `w`, the near level
/// radius (or the light radius) — see `FVsmLightProjectionGpu`'s own documentation. A clipmap level is an
/// ORTHO map whose `WorldToShadowUv` has one uniform world-per-uv scale, so the span is the reciprocal of that
/// row's length; half of it is the level's half extent and the diagonal (`sqrt(2)`) makes the ball
/// conservative for a caster sitting in a corner of the level.
[[nodiscard]] inline void VsmGetProjectionCoverageBall(const FVsmLightProjectionGpu& Record,
	FVec3& OutCenter, float& OutRadius) noexcept
{
	OutCenter = FVec3{ Record.LightParams[0], Record.LightParams[1], Record.LightParams[2] };
	const float BaseRadius = (std::max)(Record.LightParams[3], 1.0e-3f);
	if ((Record.Meta[3] & KVsmProjectionFlagClipmap) == 0u)
	{
		// A local light's face: the perspective projection reaches exactly the light's own radius.
		OutRadius = BaseRadius;
		return;
	}
	const FMat4& M = Record.WorldToShadowUv;
	const float RowX = M.M[0];
	const float RowY = M.M[4];
	const float RowZ = M.M[8];
	const float Scale = std::sqrt((RowX * RowX) + (RowY * RowY) + (RowZ * RowZ));
	const float HalfSpan = (Scale > 1.0e-12f) ? (0.5f / Scale) : BaseRadius;
	OutRadius = HalfSpan * 1.4142136f;
}

/// @brief The page rectangle of one world AABB under one projection record (O6's conservative culling key).
///
/// Exactly the arithmetic `VirtualShadowMapBuildPerPageDrawCommands.usf:290` feeds into
/// `VirtualShadowMapGetPageRect` (`VirtualShadowMapPageOverlap.ush`): project the eight AABB corners through
/// the projection's own `WorldToShadowUv`, take the inclusive uv / depth box, reject a box entirely outside the
/// projection's window, and convert the surviving uv box to a PAGE rectangle with
/// `PageDim = LevelTexels / KVsmPageSize` (the page grid at that mip).
///
/// @param WorldToShadowUv The projection's world -> shadow-uv matrix (`FVsmLightProjectionGpu`).
/// @param LevelTexels     `Record.Meta[2]`: texels per edge of that mip's level.
/// @return `bVisible == false` when the AABB cannot contribute; `bCoversAllPages == true` when a corner is at
///         or behind the projection plane (a conservative "may touch every page", never a skip).
[[nodiscard]] inline FVsmCasterPageRect VsmProjectWorldBoundsToPageRect(const FVec3& BoundsMin,
	const FVec3& BoundsMax, const FMat4& WorldToShadowUv, std::uint32_t LevelTexels) noexcept
{
	FVsmCasterPageRect Result;
	if (LevelTexels < KVsmPageSize)
	{
		return Result;
	}
	const std::uint32_t PageDim = (std::max)(LevelTexels >> KVsmLog2PageSize, 1u);
	const std::uint32_t MaxPage = PageDim - 1u;

	float MinU = (std::numeric_limits<float>::max)();
	float MinV = (std::numeric_limits<float>::max)();
	float MinZ = (std::numeric_limits<float>::max)();
	float MaxU = -(std::numeric_limits<float>::max)();
	float MaxV = -(std::numeric_limits<float>::max)();
	float MaxZ = -(std::numeric_limits<float>::max)();

	for (std::uint32_t Corner = 0u; Corner < 8u; ++Corner)
	{
		const float X = ((Corner & 1u) != 0u) ? BoundsMax.X : BoundsMin.X;
		const float Y = ((Corner & 2u) != 0u) ? BoundsMax.Y : BoundsMin.Y;
		const float Z = ((Corner & 4u) != 0u) ? BoundsMax.Z : BoundsMin.Z;
		const float ClipX = (WorldToShadowUv.M[0] * X) + (WorldToShadowUv.M[4] * Y)
			+ (WorldToShadowUv.M[8] * Z) + WorldToShadowUv.M[12];
		const float ClipY = (WorldToShadowUv.M[1] * X) + (WorldToShadowUv.M[5] * Y)
			+ (WorldToShadowUv.M[9] * Z) + WorldToShadowUv.M[13];
		const float ClipZ = (WorldToShadowUv.M[2] * X) + (WorldToShadowUv.M[6] * Y)
			+ (WorldToShadowUv.M[10] * Z) + WorldToShadowUv.M[14];
		const float ClipW = (WorldToShadowUv.M[3] * X) + (WorldToShadowUv.M[7] * Y)
			+ (WorldToShadowUv.M[11] * Z) + WorldToShadowUv.M[15];
		if (!(ClipW > 1.0e-6f))
		{
			// Any corner at or behind the projection's own plane makes the uv projection meaningless. The
			// conservative answer is "this caster may touch every page of the map", which is what keeps a light
			// that is INSIDE a wall from losing that wall's shadow.
			Result.bVisible = true;
			Result.bCoversAllPages = true;
			Result.PageMinX = 0u;
			Result.PageMinY = 0u;
			Result.PageMaxX = MaxPage;
			Result.PageMaxY = MaxPage;
			return Result;
		}
		const float InvW = 1.0f / ClipW;
		const float U = ClipX * InvW;
		const float V = ClipY * InvW;
		const float ZUv = ClipZ * InvW;
		MinU = (std::min)(MinU, U);
		MaxU = (std::max)(MaxU, U);
		MinV = (std::min)(MinV, V);
		MaxV = (std::max)(MaxV, V);
		MinZ = (std::min)(MinZ, ZUv);
		MaxZ = (std::max)(MaxZ, ZUv);
	}

	// A caster entirely outside the projection's own uv / depth window contributes nothing at all.
	if (MaxU < 0.0f || MinU > 1.0f || MaxV < 0.0f || MinV > 1.0f || MaxZ < 0.0f || MinZ > 1.0f)
	{
		return Result;
	}

	const float VirtualEdge = static_cast<float>(LevelTexels) * (1.0f / static_cast<float>(KVsmPageSize));
	const auto ToPageIndex = [&](float Uv) noexcept
	{
		const float Pages = Uv * VirtualEdge;
		if (!(Pages > 0.0f))
		{
			return 0u;
		}
		const std::uint32_t Index = static_cast<std::uint32_t>(Pages);
		return (std::min)(Index, MaxPage);
	};
	Result.bVisible = true;
	Result.PageMinX = ToPageIndex(MinU);
	Result.PageMaxX = ToPageIndex(MaxU);
	Result.PageMinY = ToPageIndex(MinV);
	Result.PageMaxY = ToPageIndex(MaxV);
	return Result;
}

/// @brief `true` when page `(PageX, PageY)` is inside `Rect` — the per-page half of the bucket test.
[[nodiscard]] inline bool VsmPageRectOverlaps(const FVsmCasterPageRect& Rect, std::uint32_t PageX,
	std::uint32_t PageY) noexcept
{
	return Rect.bVisible && PageX >= Rect.PageMinX && PageX <= Rect.PageMaxX && PageY >= Rect.PageMinY
		&& PageY <= Rect.PageMaxY;
}

/// @brief Builds every page's caster bucket and its `[FirstIndex, IndexCount)` range (the O6 CPU reference).
///
/// The algorithm, in the order it runs:
///   1. **Per projection, once:** the coverage-ball test rejects every caster the projection cannot reach
///      (`VsmGetProjectionCoverageBall`), and each survivor pays ONE eight-corner projection that yields its
///      page rect (`VsmProjectWorldBoundsToPageRect`). This is the `GetScreenRect` half of
///      `CullPerPageDrawCommandsCs` (`:285-300`), hoisted out of the page loop because a caster's rect does not
///      depend on which page asks.
///   2. **Per page, in the caller's order:** walk that projection's rect list in ascending caster order and
///      append every caster whose rect covers the page, up to `MaxCastersPerPage`. Ascending order is what
///      makes the output deterministic (no hash iteration, no parallel reduction).
///   3. **Ranges:** `OutRanges[i] = [FirstIndex, IndexCount)` into the flat `OutCasterIndices`, exactly the
///      record a draw command reads. Ranges are contiguous and non-overlapping BY CONSTRUCTION (each page
///      starts where the previous one ended), which is the property the contract test pins.
///
/// @param CasterBoundsMin / CasterBoundsMax  One world AABB per caster (parallel arrays; the shorter length
///        wins, and a non-finite or inverted AABB is skipped).
/// @param Projections  The frame's projection records, indexed by `FVsmPageRasterItem::VsmIndex`.
/// @param Pages        The pages about to be rasterised, in the order the raster will visit them.
/// @param MaxCastersPerPage The per-page bucket capacity (`KVsmMeshRasterMaxDrawsPerPage`); `0` = unlimited.
/// @param OutCasterIndices  Flat list of caster indices, page by page.
/// @param OutRanges    One range per page, same order as `Pages`.
/// @param OutStats     Coverage / histogram numbers for the report.
/// @return `true` when at least one page received a caster.
[[nodiscard]] inline bool VsmBuildPageCasterBuckets(std::span<const FVec3> CasterBoundsMin,
	std::span<const FVec3> CasterBoundsMax, std::span<const FVsmLightProjectionGpu> Projections,
	std::span<const FVsmPageRasterItem> Pages, std::uint32_t MaxCastersPerPage,
	std::vector<std::uint32_t>& OutCasterIndices, std::vector<FVsmPageCasterRange>& OutRanges,
	FVsmPageCasterBucketStats& OutStats) noexcept
{
	OutCasterIndices.clear();
	OutRanges.clear();
	OutStats = FVsmPageCasterBucketStats{};
	OutStats.Pages = static_cast<std::uint32_t>(Pages.size());
	OutRanges.resize(Pages.size());
	if (Pages.empty())
	{
		return false;
	}

	const std::size_t CasterCount = (std::min)(CasterBoundsMin.size(), CasterBoundsMax.size());
	const std::uint32_t Capacity = (MaxCastersPerPage == 0u)
		? (std::numeric_limits<std::uint32_t>::max)() : MaxCastersPerPage;

	// Which projections does this page list actually use? A page whose projection nothing publishes (a stale
	// raster item) is dropped instead of being drawn with another projection's matrix.
	std::vector<char> ProjectionUsed(Projections.size(), 0);
	for (const FVsmPageRasterItem& Page : Pages)
	{
		if (Page.VsmIndex < Projections.size())
		{
			ProjectionUsed[Page.VsmIndex] = 1;
		}
	}

	// 1) Per projection: the coherent (caster, rect) list, in ascending caster order.
	std::vector<std::vector<std::uint32_t>> BucketCasters(Projections.size());
	std::vector<std::vector<FVsmCasterPageRect>> BucketRects(Projections.size());
	for (std::size_t ProjectionIndex = 0; ProjectionIndex < Projections.size(); ++ProjectionIndex)
	{
		if (ProjectionUsed[ProjectionIndex] == 0)
		{
			continue;
		}
		const FVsmLightProjectionGpu& Record = Projections[ProjectionIndex];
		FVec3 Center{ 0.0f, 0.0f, 0.0f };
		float Coverage = 0.0f;
		VsmGetProjectionCoverageBall(Record, Center, Coverage);
		const std::uint32_t LevelTexels = Record.Meta[2];
		for (std::size_t CasterIndex = 0; CasterIndex < CasterCount; ++CasterIndex)
		{
			const FVec3& BoundsMin = CasterBoundsMin[CasterIndex];
			const FVec3& BoundsMax = CasterBoundsMax[CasterIndex];
			if (!(BoundsMin.X <= BoundsMax.X) || !(BoundsMin.Y <= BoundsMax.Y)
				|| !(BoundsMin.Z <= BoundsMax.Z))
			{
				continue;
			}
			// The coverage ball vs the caster's ball: ONE squared-distance test rejects a caster for every
			// clipmap level whose span does not reach it and for every light that cannot illuminate it.
			const float CasterCenterX = (BoundsMin.X + BoundsMax.X) * 0.5f;
			const float CasterCenterY = (BoundsMin.Y + BoundsMax.Y) * 0.5f;
			const float CasterCenterZ = (BoundsMin.Z + BoundsMax.Z) * 0.5f;
			const float HalfX = (BoundsMax.X - BoundsMin.X) * 0.5f;
			const float HalfY = (BoundsMax.Y - BoundsMin.Y) * 0.5f;
			const float HalfZ = (BoundsMax.Z - BoundsMin.Z) * 0.5f;
			const float CasterRadius = std::sqrt((HalfX * HalfX) + (HalfY * HalfY) + (HalfZ * HalfZ));
			const float DX = CasterCenterX - Center.X;
			const float DY = CasterCenterY - Center.Y;
			const float DZ = CasterCenterZ - Center.Z;
			const float Reach = Coverage + CasterRadius;
			if (((DX * DX) + (DY * DY) + (DZ * DZ)) > (Reach * Reach))
			{
				++OutStats.CastersOutOfReach;
				continue;
			}
			FVsmCasterPageRect Rect = VsmProjectWorldBoundsToPageRect(BoundsMin, BoundsMax,
				Record.WorldToShadowUv, LevelTexels);
			if (!Rect.bVisible)
			{
				continue;
			}
			BucketCasters[ProjectionIndex].push_back(static_cast<std::uint32_t>(CasterIndex));
			BucketRects[ProjectionIndex].push_back(Rect);
		}
	}

	// 2) Per page: append the casters whose rect covers it, up to the per-page capacity.
	for (std::size_t PageIndex = 0; PageIndex < Pages.size(); ++PageIndex)
	{
		const FVsmPageRasterItem& Page = Pages[PageIndex];
		FVsmPageCasterRange& Range = OutRanges[PageIndex];
		Range.FirstIndex = static_cast<std::uint32_t>(OutCasterIndices.size());
		Range.IndexCount = 0u;
		Range.VertexOffset = 0;
		if (Page.VsmIndex < BucketCasters.size())
		{
			const std::vector<std::uint32_t>& Casters = BucketCasters[Page.VsmIndex];
			const std::vector<FVsmCasterPageRect>& Rects = BucketRects[Page.VsmIndex];
			for (std::size_t Cursor = 0; Cursor < Rects.size(); ++Cursor)
			{
				if (!VsmPageRectOverlaps(Rects[Cursor], Page.PageX, Page.PageY))
				{
					continue;
				}
				if (Range.IndexCount >= Capacity)
				{
					++OutStats.PagesCapped;
					break;
				}
				OutCasterIndices.push_back(Casters[Cursor]);
				++Range.IndexCount;
			}
		}
		if (Range.IndexCount > 0u)
		{
			++OutStats.PagesWithCasters;
		}
		// The histogram is bucketed by the range's COUNT: `[0]` = empty, then 1, 2-3, 4-7, 8-15, 16-31,
		// 32-63, 64+ — the distribution an acceptance report quotes.
		const std::uint32_t Count = Range.IndexCount;
		std::uint32_t Slot = 7u;
		if (Count == 0u)
		{
			Slot = 0u;
		}
		else if (Count == 1u)
		{
			Slot = 1u;
		}
		else if (Count <= 3u)
		{
			Slot = 2u;
		}
		else if (Count <= 7u)
		{
			Slot = 3u;
		}
		else if (Count <= 15u)
		{
			Slot = 4u;
		}
		else if (Count <= 31u)
		{
			Slot = 5u;
		}
		else if (Count <= 63u)
		{
			Slot = 6u;
		}
		++OutStats.PageCasterHistogram[Slot];
	}
	OutStats.CasterEntries = static_cast<std::uint32_t>(OutCasterIndices.size());
	// Distinct casters that reached at least one bucket: the number the raster will actually draw, and the
	// complement of "fully culled" in the caller's own stats.
	std::vector<char> CasterUsed(CasterCount, 0);
	for (const std::uint32_t CasterIndex : OutCasterIndices)
	{
		if (CasterIndex < CasterUsed.size())
		{
			CasterUsed[CasterIndex] = 1;
		}
	}
	for (const char Used : CasterUsed)
	{
		if (Used != 0)
		{
			++OutStats.CastersBucketed;
		}
	}
	return OutStats.PagesWithCasters > 0u;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) S4 — the conservative MIN Reverse-Z HZB and the page-level 4x4-block test
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `floor(log2(max(W, H))) + 1` — the number of levels until a 1x1 top.
[[nodiscard]] inline std::uint32_t VsmComputeHzbLevelCount(std::uint32_t Width,
	std::uint32_t Height) noexcept
{
	std::uint32_t Longest = (Width > Height) ? Width : Height;
	std::uint32_t Levels = 1;
	while (Longest > 1u)
	{
		Longest >>= 1u;
		++Levels;
	}
	return Levels;
}

/// @brief Builds the pyramid: level 0 is `Source`, every parent is the MIN of its 2x2 children.
///
/// The MIN is the conservative reduction under Reverse-Z: a smaller value is FARTHER, so the parent holds
/// the FARTHEST occluder in its block and "is the whole box behind it?" stays answerable.
[[nodiscard]] inline FVsmHzbPyramid VsmBuildHzbPyramid(const float* Source, std::uint32_t Width,
	std::uint32_t Height)
{
	FVsmHzbPyramid Pyramid;
	if (Source == nullptr || Width == 0u || Height == 0u)
	{
		return Pyramid;
	}

	FVsmHzbLevel Base;
	Base.Width = Width;
	Base.Height = Height;
	Base.Depth.assign(Source, Source + (static_cast<std::size_t>(Width) * Height));
	Pyramid.Levels.push_back(std::move(Base));

	const std::uint32_t LevelCount = VsmComputeHzbLevelCount(Width, Height);
	for (std::uint32_t Level = 1; Level < LevelCount; ++Level)
	{
		const FVsmHzbLevel& Child = Pyramid.Levels[Level - 1u];
		FVsmHzbLevel Parent;
		Parent.Width = (Child.Width > 1u) ? (Child.Width / 2u) : 1u;
		Parent.Height = (Child.Height > 1u) ? (Child.Height / 2u) : 1u;
		// `1.0` is the MIN identity under Reverse-Z (the nearest possible depth), so an incomplete block
		// still reduces to the MIN of the children it actually has.
		Parent.Depth.assign(static_cast<std::size_t>(Parent.Width) * Parent.Height, 1.0f);

		for (std::uint32_t Y = 0; Y < Parent.Height; ++Y)
		{
			for (std::uint32_t X = 0; X < Parent.Width; ++X)
			{
				float Minimum = 1.0f;
				for (std::uint32_t OffsetY = 0; OffsetY < 2u; ++OffsetY)
				{
					for (std::uint32_t OffsetX = 0; OffsetX < 2u; ++OffsetX)
					{
						const std::uint32_t ChildX = (X * 2u) + OffsetX;
						const std::uint32_t ChildY = (Y * 2u) + OffsetY;
						if (ChildX >= Child.Width || ChildY >= Child.Height)
						{
							// clamp-to-edge: a missing child can only make the parent NEARER, i.e. the
							// test stricter -- never a false cull.
							continue;
						}
						const float Value =
							Child.Depth[(static_cast<std::size_t>(ChildY) * Child.Width) + ChildX];
						Minimum = (Value < Minimum) ? Value : Minimum;
					}
				}
				Parent.Depth[(static_cast<std::size_t>(Y) * Parent.Width) + X] = Minimum;
			}
		}
		Pyramid.Levels.push_back(std::move(Parent));
	}
	return Pyramid;
}

/// @brief The conservative occlusion test over an INCLUSIVE screen rectangle at one pyramid level.
///
/// @param FarZ  The box's FAR end (the SMALLER Reverse-Z value) — the `MinZ` of the interval.
/// @param NearZ The box's NEAR end (the LARGER Reverse-Z value) — the `MaxZ` of the interval.
///
/// The box is rejected only when its NEAREST depth is still strictly smaller than the farthest occluder in
/// EVERY texel it covers. `<` (not `<=`) keeps a touching box: a tie is ambiguous and ambiguity keeps.
[[nodiscard]] inline bool VsmIsOccludedAtLevel(const FVsmHzbPyramid& Pyramid, std::uint32_t Level,
	float FarZ, float NearZ, const FVsmScreenRect& Rect) noexcept
{
	if (!Pyramid.IsValid() || Level >= Pyramid.GetLevelCount() || !(FarZ <= NearZ))
	{
		return false;
	}
	const FVsmHzbLevel& LevelData = Pyramid.Levels[Level];
	if (LevelData.Width == 0u || LevelData.Height == 0u || Rect.IsEmpty())
	{
		return false;
	}
	const auto ToTexel = [](std::int32_t Value, std::uint32_t Extent)
	{
		const std::int32_t Limit = static_cast<std::int32_t>(Extent);
		return (Value < 0) ? 0 : ((Value >= Limit) ? (Limit - 1) : Value);
	};
	const std::int32_t FirstX = ToTexel(Rect.MinX, LevelData.Width);
	const std::int32_t LastX  = ToTexel(Rect.MaxX, LevelData.Width);
	const std::int32_t FirstY = ToTexel(Rect.MinY, LevelData.Height);
	const std::int32_t LastY  = ToTexel(Rect.MaxY, LevelData.Height);

	for (std::int32_t Y = FirstY; Y <= LastY; ++Y)
	{
		for (std::int32_t X = FirstX; X <= LastX; ++X)
		{
			const float Occluder =
				LevelData.Depth[(static_cast<std::size_t>(Y) * LevelData.Width) + static_cast<std::size_t>(X)];
			if (!(NearZ < Occluder))
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief Sets up the pre-computed state of one page-rect HZB test (UE's `SetupPageHZBRect`).
///
/// UE clamps the rect to the mip where a page is 4x4 HZB texels, because a coarser level would hide a hole
/// INSIDE a page behind one texel that spans more than the page itself
/// (`VirtualShadowMapPageOverlap.ush:214-234`). The shift is therefore
/// `KVsmLog2PageSize - 1 - HzbLevel`, i.e. a 4x4 block per page at HZB level `KVsmLog2PageSize - 3` = `4`.
[[nodiscard]] inline FVsmPageHzbRect VsmSetupPageHzbRect(FVsmScreenRect Rect,
	std::int32_t MappedPageCountX, std::int32_t MappedPageCountY) noexcept
{
	FVsmPageHzbRect Result;
	constexpr std::uint32_t MaxHzbLevel = KVsmLog2PageSize - 3u; // 4: one page == 4x4 HZB texels

	if (Rect.HzbLevel > MaxHzbLevel)
	{
		// Scale the texel rect down to the clamped level. A 4x4 block spans `1 << 5` = 32 of the page's
		// 128 texels, so the integer divide is `>> (KVsmLog2PageSize - 2)`.
		const std::uint32_t Shift = KVsmLog2PageSize - 2u;
		Rect.MinX >>= Shift;
		Rect.MinY >>= Shift;
		Rect.MaxX >>= Shift;
		Rect.MaxY >>= Shift;
		Rect.HzbLevel = MaxHzbLevel;
	}

	Result.ScreenRect = Rect;
	Result.HzbLevelPageSizeShift = (KVsmLog2PageSize - 1u) - Rect.HzbLevel;
	Result.HzbLevelPageSizeInclusive = (1u << Result.HzbLevelPageSizeShift) - 1u;

	const std::int32_t PageSize = static_cast<std::int32_t>(KVsmPageSize);
	const std::int32_t SafeCountX = (MappedPageCountX > 0) ? MappedPageCountX : 1;
	const std::int32_t SafeCountY = (MappedPageCountY > 0) ? MappedPageCountY : 1;
	const std::int32_t RawMinX = Rect.MinX / PageSize;
	const std::int32_t RawMinY = Rect.MinY / PageSize;
	const std::int32_t RawMaxX = Rect.MaxX / PageSize;
	const std::int32_t RawMaxY = Rect.MaxY / PageSize;

	Result.RectPagesMinX = std::clamp<std::int32_t>(RawMinX, 0, SafeCountX - 1);
	Result.RectPagesMinY = std::clamp<std::int32_t>(RawMinY, 0, SafeCountY - 1);
	Result.RectPagesMaxX = std::clamp<std::int32_t>(RawMaxX, 0, SafeCountX - 1);
	Result.RectPagesMaxY = std::clamp<std::int32_t>(RawMaxY, 0, SafeCountY - 1);
	Result.bWasPageRectClipped = (Result.RectPagesMinX > RawMinX) || (Result.RectPagesMinY > RawMinY)
		|| (Result.RectPagesMaxX < RawMaxX) || (Result.RectPagesMaxY < RawMaxY);
	return Result;
}

/// @brief Tests ONE page's 4x4 HZB block: `true` means "visible" (the safe answer on any doubt).
///
/// @param PageRect From `VsmSetupPageHzbRect`.
/// @param PageX/PageY The page's VIRTUAL address inside its level.
/// @param FarZ/NearZ The page's depth interval in Reverse-Z (`FarZ <= NearZ`, near == 1).
/// @param Unmapped  `true` when no resident geometry is mapped to this page, in which case the caller's
///                  policy (`bTreatUnmappedAsOccluded`) decides and this function never guesses.
[[nodiscard]] inline bool VsmIsPageVisibleHzb(const FVsmHzbPyramid& Pyramid,
	const FVsmPageHzbRect& PageRect, std::uint32_t PageX, std::uint32_t PageY, float FarZ, float NearZ,
	bool Unmapped, bool bTreatUnmappedAsOccluded)
{
	if (Unmapped)
	{
		return !bTreatUnmappedAsOccluded;
	}
	if (!Pyramid.IsValid() || PageRect.HzbLevelPageSizeShift >= 32u)
	{
		return true;
	}

	// Move the rect into the page's own space, clamp it to the 4x4 block, then evaluate it against the
	// clamped HZB level. That is `IsPageVisibleHZB`'s exact sequence (`PageOverlap.ush:245-253`).
	const auto Shift = static_cast<std::int32_t>(PageRect.HzbLevelPageSizeShift);
	FVsmScreenRect Test = PageRect.ScreenRect;
	Test.MinX -= static_cast<std::int32_t>(PageX) << Shift;
	Test.MinY -= static_cast<std::int32_t>(PageY) << Shift;
	Test.MaxX -= static_cast<std::int32_t>(PageX) << Shift;
	Test.MaxY -= static_cast<std::int32_t>(PageY) << Shift;

	const auto Inclusive = static_cast<std::int32_t>(PageRect.HzbLevelPageSizeInclusive);
	Test.MinX = std::clamp<std::int32_t>(Test.MinX, 0, Inclusive);
	Test.MinY = std::clamp<std::int32_t>(Test.MinY, 0, Inclusive);
	Test.MaxX = std::clamp<std::int32_t>(Test.MaxX, 0, Inclusive);
	Test.MaxY = std::clamp<std::int32_t>(Test.MaxY, 0, Inclusive);
	if (Test.IsEmpty())
	{
		return true;
	}
	return !VsmIsOccludedAtLevel(Pyramid, PageRect.ScreenRect.HzbLevel, FarZ, NearZ, Test);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) S5 — the receiver-mask mip selection for local lights
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `GetMipLevelLocal(Footprint, ...)`: the mip a footprint (in level-0 virtual texels) selects.
///
/// The rule is `floor(log2(Footprint))` clamped to `[MinMipLevel, KVsmMaxMipLevels-1]`, with both LOD
/// biases added BEFORE the floor (so they are not truncated independently). A `Fixed` mode answers
/// `MinMipLevel` unconditionally, which is what a light without a receiver mask MUST do.
[[nodiscard]] inline std::uint32_t VsmGetMipLevelLocal(double Footprint, EVsmMipModeType MipMode,
	float ResolutionLodBias, float GlobalResolutionLodBias, std::uint32_t MinMipLevel = 0u,
	float ExtraBias = 0.0f) noexcept
{
	if (MipMode == EVsmMipModeType::Fixed)
	{
		return MinMipLevel;
	}
	double Biased = 0.0;
	if (Footprint > 1.0)
	{
		Biased = std::log2(Footprint);
	}
	Biased += static_cast<double>(ResolutionLodBias) + static_cast<double>(GlobalResolutionLodBias)
		+ static_cast<double>(ExtraBias);
	if (!(Biased > 0.0))
	{
		return MinMipLevel;
	}
	const auto Mip = static_cast<std::uint32_t>(Biased);
	const std::uint32_t MaxMip = KVsmMaxMipLevels - 1u;
	const std::uint32_t Clamped = (Mip < MaxMip) ? Mip : MaxMip;
	return (Clamped < MinMipLevel) ? MinMipLevel : Clamped;
}

/// @brief `VirtualShadowMapCalcPixelFootprintLocal` (`VirtualShadowMapProjectionCommon.ush:53-57`).
///
/// UE's exact sequence, and every term is load-bearing:
/// ```hlsl
/// float4 RadiusClipH = mul(float4(RadiusWorld, 0, ShadowUVz.w, 1), ProjectionData.ShadowViewToClipMatrix);
/// Footprint = abs(RadiusClipH.x / RadiusClipH.w) * float(2 * VSM_VIRTUAL_MAX_RESOLUTION_XY);
/// ```
/// i.e. the world-space radius of one primary-view pixel is carried through the light's OWN projection
/// (`ShadowViewToClipMatrix`, the record's `ShadowViewToClip`) together with the receiver's shadow clip `w`,
/// and the resulting CLIP-space radius is converted to level-0 virtual texels by `2 * 16384` -- the `2`
/// because a clip-space radius spans `2` NDC units over the full map, which is exactly the factor the
/// previous hand-rolled "clip units per view unit == 1 / z" square-cube shortcut dropped (it made every
/// local-light footprint half as large as UE's, which selected a mip one level too fine and multiplied the
/// page count).
///
/// @param RadiusWorld   The world-space radius of one primary-view pixel at the receiver's depth.
/// @param ShadowViewToClip The record's own `ShadowViewToClip` (`FVsmLightProjectionGpu::ShadowViewToClip`).
/// @param ShadowClipW   The receiver's shadow clip `w` (`ShadowUVz.w`; for a perspective face, the
///                      view-space depth along the face axis).
[[nodiscard]] inline double VsmCalcPixelFootprintLocal(double RadiusWorld,
	const FMat4& ShadowViewToClip, double ShadowClipW) noexcept
{
	// `mul(float4(R, 0, w, 1), M)` in our column-major / column-vector convention.
	const double ClipX = (static_cast<double>(ShadowViewToClip.M[0]) * RadiusWorld)
		+ (static_cast<double>(ShadowViewToClip.M[8]) * ShadowClipW)
		+ static_cast<double>(ShadowViewToClip.M[12]);
	const double ClipW = (static_cast<double>(ShadowViewToClip.M[3]) * RadiusWorld)
		+ (static_cast<double>(ShadowViewToClip.M[11]) * ShadowClipW)
		+ static_cast<double>(ShadowViewToClip.M[15]);
	const double SafeW = (std::fabs(ClipW) > 1.0e-9) ? ClipW : 1.0e-9;
	const double RadiusClip = std::fabs(ClipX / SafeW);
	return RadiusClip * static_cast<double>(2u * KVsmVirtualMaxResolutionXY);
}

/// @brief `VirtualShadowMapGetMipLevelLocalFromReceiver` — the S5 gate.
///
/// The `bUseReceiverMask` check is the whole point: without a receiver mask the answer is mip 0, because a
/// coarser mip's page may cover texels the primary view never saw, so the sample would read a depth
/// belonging to a surface that is not the receiver. That is precisely how a local light leaks through a
/// wall, which makes this branch correctness rather than an optimisation.
[[nodiscard]] inline std::uint32_t VsmGetMipLevelLocalFromReceiver(bool bUseReceiverMask,
	double FootprintInLevel0Texels, EVsmMipModeType MipMode, float ResolutionLodBias,
	float GlobalResolutionLodBias, std::uint32_t MinMipLevel = 0u) noexcept
{
	if (!bUseReceiverMask)
	{
		return 0u;
	}
	return VsmGetMipLevelLocal(FootprintInLevel0Texels, MipMode, ResolutionLodBias,
		GlobalResolutionLodBias, MinMipLevel);
}

/// @brief The mip a RECEIVER'S PAGE is marked at (`GetMipLevelLocal` at the marking site, the producer
///        half of the S5 contract).
///
/// This is `VirtualShadowMapGetMipLevelLocalFromReceiver`
/// (`VirtualShadowMapProjectionCommon.ush:57-72`) expressed in the quantity the renderer already has per
/// receiver: `RadiusWorld` is one primary-view pixel's WORLD radius there (`:42-46`), so the two entry
/// points differ only in how they carry the camera's lens. `VirtualShadowMapGetMipLevelLocalFromReceiver`
/// takes `(SceneDepth, near, tanHalfFov, viewportHeight)` and derives it; this one takes the derived radius.
/// Keeping ONE of them per side is the whole point: the page a receiver MARKS and the mip it SAMPLES are
/// read from the same rule, so a marked page is never one mip away from the page the sampler looks up.
///
/// The gate is UE's exactly (`:63-71`): without a receiver mask the answer is mip 0 unconditionally, because
/// a coarser page covers texels the primary view never saw and sampling one would read another surface's
/// depth -- how a local light leaks through a wall.
[[nodiscard]] inline std::uint32_t VsmSelectLocalPageMip(bool bUseReceiverMask, double RadiusWorld,
	const FMat4& ShadowViewToClip, double ShadowClipW, EVsmMipModeType MipMode,
	float ResolutionLodBias, float GlobalResolutionLodBias, std::uint32_t MinMipLevel = 0u) noexcept
{
	if (!bUseReceiverMask)
	{
		return 0u;
	}
	const double Footprint = VsmCalcPixelFootprintLocal(RadiusWorld, ShadowViewToClip, ShadowClipW);
	return VsmGetMipLevelLocal(Footprint, MipMode, ResolutionLodBias, GlobalResolutionLodBias,
		MinMipLevel);
}

/// @brief The virtual texel and PAGE address of one shadow uv at `MipLevel` (UE's `MarkPage` body,
///        `VirtualShadowMapPageMarking.usf:111-116`).
///
/// UE's three lines, in order:
/// ```hlsl
/// uint MaxVirtualAddress = CalcLevelDimsTexels(MipLevel) - 1U;
/// float2 VirtualAddressFloat = ShadowUVz.xy * CalcLevelDimsTexels(MipLevel);
/// uint2 VirtualAddress = clamp(uint2(VirtualAddressFloat), 0U, MaxVirtualAddress);
/// uint2 PageAddress = VirtualAddress >> VSM_LOG2_PAGE_SIZE;
/// ```
/// The MIP SCALING of `CalcLevelDimsTexels` is what this exists to stop being forgotten: the level is
/// `16 384 >> Mip`, so the page grid is `128 >> Mip` pages per edge. Computing the address at mip 0 and
/// then storing it under a mip-`k` entry would mark a page in the wrong corner of the wrong grid.
struct FVsmPageMarkAddress
{
	std::uint32_t TexelX = 0;
	std::uint32_t TexelY = 0;
	std::uint32_t PageX  = 0;
	std::uint32_t PageY  = 0;

	/// @brief `x` in the page's own `128 x 128` texel grid (`VirtualAddress & VSM_PAGE_SIZE_MASK`).
	[[nodiscard]] constexpr std::uint32_t GetInPageX() const noexcept { return TexelX & KVsmPageSizeMask; }
	[[nodiscard]] constexpr std::uint32_t GetInPageY() const noexcept { return TexelY & KVsmPageSizeMask; }
};

[[nodiscard]] inline FVsmPageMarkAddress VsmCalcPageMarkAddress(std::uint32_t MipLevel, double U,
	double V) noexcept
{
	const std::uint32_t Mip = (MipLevel < KVsmMaxMipLevels) ? MipLevel : (KVsmMaxMipLevels - 1u);
	const double LevelTexels = static_cast<double>(VsmGetLevelDimsTexels(Mip));
	const double MaxAddress = LevelTexels - 1.0;
	FVsmPageMarkAddress Address;
	Address.TexelX = static_cast<std::uint32_t>(std::clamp(U * LevelTexels, 0.0, MaxAddress));
	Address.TexelY = static_cast<std::uint32_t>(std::clamp(V * LevelTexels, 0.0, MaxAddress));
	Address.PageX = Address.TexelX >> KVsmLog2PageSize;
	Address.PageY = Address.TexelY >> KVsmLog2PageSize;
	return Address;
}

/// @brief The page dilation of `MarkPage` (`VirtualShadowMapPageMarking.usf:118-141`), at `MipLevel`.
///
/// The offset is added to the FLOAT PAGE ADDRESS (`VirtualAddressFloat / VSM_PAGE_SIZE`) and clamped to the
/// MIP'S OWN page grid (`MaxVirtualAddress >> VSM_LOG2_PAGE_SIZE`), so a dilation from a mip-3 page can
/// never name a page of the mip-0 grid. Both signs are tried and a candidate that truncates back onto the
/// marked page is dropped.
/// @param OutPages Receives up to two dilated page addresses (the caller filters the marked page itself).
/// @return How many entries `OutPages` received (`0` when `BorderSize` is `0`).
[[nodiscard]] inline std::uint32_t VsmCalcPageDilation(std::uint32_t MipLevel, double U, double V,
	double BorderSize, double DitherX, double DitherY,
	std::array<std::array<std::uint32_t, 2>, 2>& OutPages) noexcept
{
	if (!(BorderSize > 0.0))
	{
		return 0u;
	}
	const std::uint32_t Mip = (MipLevel < KVsmMaxMipLevels) ? MipLevel : (KVsmMaxMipLevels - 1u);
	const double LevelTexels = static_cast<double>(VsmGetLevelDimsTexels(Mip));
	const double MaxPageAddress = static_cast<double>(VsmGetLevelPageDim(Mip) - 1u);
	const double PageAddressX = (U * LevelTexels) / static_cast<double>(KVsmPageSize);
	const double PageAddressY = (V * LevelTexels) / static_cast<double>(KVsmPageSize);
	std::uint32_t Count = 0u;
	const auto Append = [&](double CandidateX, double CandidateY)
	{
		if (Count >= OutPages.size())
		{
			return;
		}
		const std::uint32_t PageX = static_cast<std::uint32_t>(std::clamp(CandidateX, 0.0, MaxPageAddress));
		const std::uint32_t PageY = static_cast<std::uint32_t>(std::clamp(CandidateY, 0.0, MaxPageAddress));
		const FVsmPageMarkAddress Base = VsmCalcPageMarkAddress(Mip, U, V);
		if (PageX == Base.PageX && PageY == Base.PageY)
		{
			return; // truncates back onto the marked page: nothing new
		}
		OutPages[Count][0] = PageX;
		OutPages[Count][1] = PageY;
		++Count;
	};
	Append(PageAddressX + (BorderSize * DitherX), PageAddressY + (BorderSize * DitherY));
	Append(PageAddressX - (BorderSize * DitherX), PageAddressY - (BorderSize * DitherY));
	return Count;
}

/// @brief `r.Shadow.Virtual.NormalBias` (`0.5`, in millimetres) divided by `1000` -- UE
///        `VirtualShadowMapArray.cpp:406-412, 561-563`.
inline constexpr double KVsmNormalBiasRatio = 0.0005;

/// @brief UE's hard-coded lower bound of the normal-bias length (`0.02` world units).
///
/// UE's world is centimetric, so `0.02` is `0.2 mm`; Maho's is metric, so the SAME physical length is
/// `2.0e-4` metres. This is UE's floor, not a Maho invention: `VirtualShadowMapProjectionCommon.ush:143`
/// is literally `max(0.02f, ...)`, and it is what keeps a receiver centimetres from the camera from getting
/// a zero offset (which would re-introduce acne exactly where the depth gradient is steepest).
inline constexpr double KVsmNormalBiasMinLength = 2.0e-4;

/// @brief `VirtualShadowMapGetNormalBiasLength` (`VirtualShadowMapProjectionCommon.ush:140-145`).
///
/// UE 5.6:
/// ```hlsl
/// float3 VirtualShadowMapGetNormalBiasLength(float3 TranslatedWorldPosition)
/// {
///     float DistanceToCamera = GetDistanceToCameraFromViewVector(
///         TranslatedWorldPosition - View.TranslatedWorldCameraOrigin);
///     return max(0.02f,
///         VirtualShadowMap.NormalBias * DistanceToCamera / GetCotanHalfFieldOfView().x);
/// }
/// ```
/// The bias therefore grows LINEARLY with the distance to the camera (that is what keeps a distant
/// receiver's acne proportional to its own pixel footprint) and is divided by the cotangent of half the
/// vertical field of view (a narrower lens has a larger cotangent and needs LESS bias).
///
/// Use: the caller offsets the shaded world position by `Normal * Length` before projecting it into the
/// shadow map (`VirtualShadowMapProjection.usf:249`; UE skips it for sub-surface shading, `:247-250`).
///
/// @param DistanceToCamera The camera-to-receiver distance in Maho world units (metres).
/// @param CotHalfFieldOfViewX `1 / tan(halfFov)`, UE's `GetCotanHalfFieldOfView().x`.
/// @return The bias length in world units (metres), never below `KVsmNormalBiasMinLength`.
[[nodiscard]] inline double VsmGetNormalBiasLength(double DistanceToCamera,
	double CotHalfFieldOfViewX) noexcept
{
	const double SafeCotan = (std::fabs(CotHalfFieldOfViewX) > 1.0e-9) ? std::fabs(CotHalfFieldOfViewX)
		: 1.0e-9;
	const double Bias = (KVsmNormalBiasRatio * DistanceToCamera) / SafeCotan;
	return (Bias > KVsmNormalBiasMinLength) ? Bias : KVsmNormalBiasMinLength;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) S7 — SMRT: the pow2 cone step, the slope extrapolation and the screen-ray pre-kick
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `SampleTime` of step `i` of an SMRT cone: `Pow2(TimeScale * i + TimeBias)`.
///
/// `Pow2` is UE's **square**, NOT `2^x` (`Engine/Shaders/Private/Common.ush:1130-1133`):
/// ```hlsl
/// float Pow2( float x )
/// {
///     return x * x;
/// }
/// ```
/// and that is the function `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:55`
/// applies to the NORMALIZED time:
/// ```hlsl
/// const float SampleTime = ( i == NumSteps ) ? 0 : Pow2( TimeScale * i + TimeBias );
/// ```
/// The argument is a normalized time in `(0, 1]`, so squaring it is what gives the cone its cost model:
/// sample times crowd toward `1` (the receiver) and spread out toward `0` (the ray's far end), so a 5 cm
/// and a 50 m ray cost the same `NumSteps`. `2^x` of the same argument is a DIFFERENT curve -- it starts
/// at `1 - (1 - StepOffset) / NumSteps` and RISES toward `2`, so every interior sample lands BEYOND the
/// ray's far end (`RayLength * t > RayLength`) and the cone can no longer hit anything inside its own ray.
///
/// With UE's own defaults (`NumSteps = 8`, `StepOffset = 0.5`) the ladder is
/// `0.87890625, 0.66015625, 0.47265625, 0.31640625, 0.19140625, 0.09765625, 0.03515625, 0.00390625, 0`
/// -- strictly decreasing, every interior sample strictly inside `(0, 1)`. The last step is exactly `0`
/// (`SMRTTemplate.ush:55`): a hit there means the ray never left the receiver's own surface, which is the
/// "fully self-occluded" answer.
[[nodiscard]] inline float VsmSmrtSampleTime(std::uint32_t Step, std::uint32_t NumSteps,
	float StepOffset) noexcept
{
	// `Step >= NumSteps` rather than `==`: this is public API, and a caller that overshoots must land on
	// the same `t == 0` terminal sample the GLSL mirror takes (`VsmShaders.h`, `Step >= NumSteps`) instead
	// of a positive time outside the ladder's domain.
	if (NumSteps == 0u || Step >= NumSteps)
	{
		return 0.0f;
	}
	const float TimeScale = -1.0f / static_cast<float>(NumSteps);
	const float TimeBias = 1.0f + ((1.0f - StepOffset) * TimeScale);
	const float NormalizedTime = (TimeScale * static_cast<float>(Step)) + TimeBias;
	return NormalizedTime * NormalizedTime;
}

/// @brief The SMRT cone trace (a faithful port of `VirtualShadowMapSMRTTemplate.ush:26-137`).
///
/// @param NumSteps   Steps per ray (`8`). The loop runs `NumSteps + 1` times (the last sample is `t == 0`).
/// @param StepOffset The stochastic step offset (`Dither - 0.5`); `0.0` is the deterministic CPU choice.
/// @param EpsScale   The relative compare tolerance scale (`1.05`).
/// @param FindSample Callable `(std::uint32_t Step, float SampleTime) -> FVsmSmrtSample`.
///
/// The three mechanisms that make this a SOFT shadow instead of a binary one:
///   1. **pow2 sampling**: near samples are dense (`t` near 1), far samples are sparse, so one cone costs
///      the same for a 5 cm and a 50 m ray.
///   2. **Depth-history slope extrapolation**: once a surface has been seen twice the reference depth is
///      PREDICTED (`DepthSlope * DeltaTime + DepthHistory`) instead of compared literally, so a ray that
///      grazes a plane does not report a hit at every step (that is shadow acne).
///   3. **Relative tolerance** (`|DeltaRefDepth| * 1.05`): the tolerance grows with how fast the reference
///      depth is changing — what a sloped surface needs — and shrinks to almost nothing on a flat one,
///      which is what kills the fireflies.
template <typename TFindSample>
[[nodiscard]] inline FVsmSmrtResult VsmSmrtRayCast(std::uint32_t NumSteps, float StepOffset,
	float EpsScale, TFindSample&& FindSample)
{
	// UE's magic initializer: `DepthHistory` CAN be negative when a ray crosses a clipmap boundary (the
	// depth range expands), so `0` cannot be the "not set" marker. `-10000` is outside any Reverse-Z depth.
	constexpr float DepthHistoryNotSet = -10000.0f;

	float DepthHistory = DepthHistoryNotSet;
	float DepthHistoryTime = -1.0f;
	float DepthSlope = 0.0f;
	float PrevReferenceDepth = -1.0f;
	FVsmSmrtResult Result;
	const float SafeEps = (EpsScale > 1.0f) ? EpsScale : 1.0f;

	for (std::uint32_t Step = 0; Step <= NumSteps; ++Step)
	{
		const float SampleTime = VsmSmrtSampleTime(Step, NumSteps, StepOffset);
		const FVsmSmrtSample Sample = FindSample(Step, SampleTime);
		++Result.SampleCount;

		const float ReferenceDepth = Sample.ReferenceDepth;
		if (Sample.bResetExtrapolation)
		{
			DepthSlope = Sample.ExtrapolateSlope;
		}
		if (!Sample.bValid)
		{
			continue;
		}

		const float SampleDepth = Sample.SampleDepth;
		if (DepthHistory == DepthHistoryNotSet)
		{
			// The first valid sample does a plain depth compare: there is no history to extrapolate from.
			DepthHistory = SampleDepth;
			DepthHistoryTime = SampleTime;
			if (SampleDepth > ReferenceDepth)
			{
				Result.bValidHit = true;
				Result.HitDepth = SampleDepth;
				return Result;
			}
			PrevReferenceDepth = ReferenceDepth;
			continue;
		}

		const float DeltaReferenceDepth = ReferenceDepth - PrevReferenceDepth;
		const float CompareTolerance = std::fabs(DeltaReferenceDepth) * SafeEps;
		const bool bBehind = (SampleDepth - ReferenceDepth) > CompareTolerance;
		float DepthForComparison = SampleDepth;

		const float DeltaHistoryTime = SampleTime - DepthHistoryTime;
		if (bBehind)
		{
			// The occluder is behind the ray at this step: PREDICT where the ray should be from the slope
			// it has been following, instead of accepting the literal sample.
			DepthForComparison = (DepthSlope * DeltaHistoryTime) + DepthHistory;
		}
		else if (SampleDepth != DepthHistory)
		{
			// The ray is in front: learn the slope. A non-positive `DeltaHistoryTime` cannot produce a
			// meaningful slope (it happens when two steps map to the same `SampleTime`), so the history is
			// re-seeded without dividing.
			if (DeltaHistoryTime > 1.0e-9f)
			{
				const float SlopeClamp = (Sample.ExtrapolateSlope > 0.0f) ? Sample.ExtrapolateSlope : 1.0f;
				const float Slope = (SampleDepth - DepthHistory) / DeltaHistoryTime;
				DepthSlope = std::clamp(Slope, -SlopeClamp, SlopeClamp);
			}
			DepthHistory = SampleDepth;
			DepthHistoryTime = SampleTime;
		}

		const float DepthDiff = ReferenceDepth - DepthForComparison;
		const float HalfCompareTolerance = 0.5f * CompareTolerance;
		if (std::fabs(DepthDiff + HalfCompareTolerance) < HalfCompareTolerance)
		{
			Result.bValidHit = true;
			Result.HitDepth = DepthForComparison;
			return Result;
		}
		PrevReferenceDepth = ReferenceDepth;
	}
	return Result;
}

/// @brief The S7 screen-space short-ray pre-kick (`VirtualShadowMapScreenRayTrace.ush:12-61`).
///
/// Marches `SampleCount` steps of the ray in SCREEN space against the opaque depth buffer and returns the
/// length at which the virtual-shadow-map ray should START: once the screen ray has gone behind geometry,
/// everything before that point is known to be unoccluded, so the expensive cone trace begins there.
///
/// @param RayLength   The full shadow ray length in world units.
/// @param SampleCount `SCREEN_RAY_SAMPLES` (`4`).
/// @param StepOffset  `Dither - 0.5`, the same dithered offset the cone trace uses.
/// @param SampleRayDepth Callable `(float Time, float& OutSceneDepth, float& OutRayDepth)`.
/// @return The ray length to start the SMRT trace at, in `[0, RayLength]`.
template <typename TSampleRayDepth>
[[nodiscard]] inline float VsmScreenRayTrace(float RayLength, std::uint32_t SampleCount,
	float StepOffset, TSampleRayDepth&& SampleRayDepth)
{
	if (!(RayLength > 0.0f))
	{
		return 0.0f;
	}
	if (SampleCount == 0u)
	{
		return RayLength;
	}
	const float Step = 1.0f / static_cast<float>(SampleCount);
	float SampleTime = (StepOffset * Step) + Step;

	// The start pixel's depth: the comparison against it is EXACT (not within an epsilon) because a
	// point-sampled depth buffer makes "the same pixel" an exact identity.
	float StartDepth = 0.0f;
	float RayDepthAtStart = 0.0f;
	SampleRayDepth(0.0f, StartDepth, RayDepthAtStart);

	for (std::uint32_t Index = 0; Index < SampleCount; ++Index)
	{
		float SceneDepth = 0.0f;
		float RayDepth = 0.0f;
		SampleRayDepth(SampleTime, SceneDepth, RayDepth);
		if (SceneDepth != StartDepth && RayDepth < SceneDepth)
		{
			// Behind geometry: back up 1.5 steps along the ray and start the cone trace from there.
			const float Backed = SampleTime - (1.5f * Step);
			return RayLength * ((Backed > 0.0f) ? Backed : 0.0f);
		}
		SampleTime += Step;
	}
	return RayLength;
}

/// @brief The deterministic golden-angle spiral a soft-shadow ray spread uses.
///
/// Not `rand`: a per-run random spread would make the `memcmp == 0` regression impossible, and the
/// golden-angle spiral is uniform for ANY ray count, so the penumbra does not band when the count changes.
[[nodiscard]] inline void VsmSoftShadowRayOffset(std::uint32_t RayIndex, std::uint32_t RayCount,
	double FootprintRadius, float& OutOffsetX, float& OutOffsetY) noexcept
{
	constexpr double GoldenAngle = 2.39996322972865332;
	const std::uint32_t Rays = (RayCount == 0u) ? 1u : RayCount;
	const double Theta = GoldenAngle * static_cast<double>(RayIndex);
	const double NormalizedRadius =
		std::sqrt((static_cast<double>(RayIndex) + 0.5) / static_cast<double>(Rays));
	const double Radius = (FootprintRadius > 0.0) ? FootprintRadius : 0.0;
	OutOffsetX = static_cast<float>(std::cos(Theta) * NormalizedRadius * Radius);
	OutOffsetY = static_cast<float>(std::sin(Theta) * NormalizedRadius * Radius);
}

/// @brief One receiver's soft-shadow factor: the fraction of `RayCount` cone rays that do NOT hit.
///
/// This is the operator S7 exposes to a shading pass, and the reason it is a FRACTION rather than a
/// boolean: a single ray can only answer "hard shadow", while `RayCount` rays whose origins are spread
/// over the receiver's projected footprint answer "how much of my pixel is occluded". The footprint grows
/// with distance (and with the mip S5 selects), so the penumbra widens with distance — the physically
/// correct behaviour a fixed-radius 9-tap PCF could never produce.
///
/// @param TraceRay Callable `(std::uint32_t RayIndex, float OffsetX, float OffsetY) -> bool`
///                 (`true` = this ray hit an occluder).
/// @param OutSamples Optional: accumulates the rays traced.
template <typename TTraceRay>
[[nodiscard]] inline float VsmEvaluateSoftShadowFactor(std::uint32_t RayCount, double FootprintRadius,
	TTraceRay&& TraceRay, std::uint64_t* OutSamples)
{
	const std::uint32_t Rays = (RayCount == 0u) ? 1u : RayCount;
	std::uint32_t Hits = 0;
	for (std::uint32_t Index = 0; Index < Rays; ++Index)
	{
		float OffsetX = 0.0f;
		float OffsetY = 0.0f;
		VsmSoftShadowRayOffset(Index, Rays, FootprintRadius, OffsetX, OffsetY);
		if (TraceRay(Index, OffsetX, OffsetY))
		{
			++Hits;
		}
	}
	if (OutSamples != nullptr)
	{
		*OutSamples += Rays;
	}
	return 1.0f - (static_cast<float>(Hits) / static_cast<float>(Rays));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6b) S7 — the LOCAL light's cone and `VirtualShadowMapGetClampedRayDistanceScaleLocal`
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `1 / tan(MaxRayAngleFromLight)` — UE's `SMRTCotMaxRayAngleFromLight`
///        (`VirtualShadowMapArray.cpp:649`), derived from `KVsmSmrtMaxRayAngleFromLight`.
///
/// `inline const` rather than `constexpr` because `std::tan` is not usable in a constant expression
/// before C++26; the value is computed once at load, from the ONE definition of the angle.
inline const float KVsmSmrtCotMaxRayAngleFromLight =
	1.0f / std::tan(KVsmSmrtMaxRayAngleFromLight);

/// @brief The cone's sine as seen from a local-light receiver: `SourceRadius / DistToLight`
///        (`VirtualShadowMapProjectionSpot.ush:305`).
///
/// This is the light's ANGULAR size, and it is what makes a bigger lamp cast a softer shadow: every ray of
/// the receiver's cone is drawn from a disc of this angular radius (`:368`), so the ray directions — not the
/// receiver's normal — determine how far each ray is allowed to travel (`:384`).
///
/// The result is clamped into `[0, 1]`: a receiver INSIDE the emitting sphere would otherwise ask for a
/// cone wider than a hemisphere, where `sqrt(1 - ConeSin^2)` is undefined. `1` is the physical limit (a
/// hemispherical cone) and it is the same limit UE's `saturate`-wrapped arithmetic reaches.
[[nodiscard]] inline float VsmGetLocalConeSin(float SourceRadius, float DistToLight) noexcept
{
	// A cone cannot be wider than a hemisphere, so the quotient is saturated at `1`: that is the geometric
	// limit of the light's angular size (a receiver inside the emitting sphere), not a visual fallback.
	const float ConeSin = (DistToLight > 0.0f) ? (SourceRadius / DistToLight) : 1.0f;
	return std::clamp(ConeSin, 0.0f, 1.0f);
}

/// @brief `VirtualShadowMapGetClampedRayDistanceScaleLocal` — a direct port of
///        `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:278-287`:
///
/// ```hlsl
/// float VirtualShadowMapGetClampedRayDistanceScaleLocal(float CosTheta)
/// {
///     float SinTheta = sqrt(1.0f - CosTheta * CosTheta);
///     return 0.75f * saturate(1.5f / (CosTheta + VirtualShadowMap.SMRTCotMaxRayAngleFromLight * SinTheta));
/// }
/// ```
///
/// The comment UE puts above it is the mechanism, and it is why this is not a tuning knob: *"The further
/// afield our rays go the poorer our approximation is as the 'bend' due to our testing against a shadow map
/// instead of along the ray increases. Thus we avoid going all the way to the light where the projection
/// becomes extreme."* A local shadow ray therefore ends at `DistToLight * scale` instead of at the lamp.
///
/// Shape (load-bearing for the acceptance assertions):
///   - `CosTheta == 1` (the ray IS the cone axis) -> `saturate(1.5) == 1` -> exactly **`0.75`**, the
///     maximum of the function. `saturate` holds it there while `1.5 / (cos + cot*sin) >= 1`, i.e. for the
///     near-axis rays: that PLATEAU is part of the expression (a slightly off-axis ray is not punished);
///   - once past the plateau a falling `CosTheta` strictly falls with it: a ray further from the cone axis
///     is cut SHORTER;
///   - `CosTheta == 0` -> `0.75 * saturate(1.5 * tan(angle))` ≈ `0.0337`, the grazing limit.
///   - the expression has a shallow interior minimum at `CosTheta = 1 / sqrt(1 + cot^2)` = `tan(angle)`,
///     i.e. at `0.03`; the scale is non-decreasing in `CosTheta` on `[tan(angle), 1]`. That sliver is UE's
///     own shape and is reproduced verbatim.
///
/// @param CosTheta            Cosine of the angle between a ray of the cone and the cone AXIS
///                            (`sqrt(1 - |LightUV|^2)`, `ProjectionSpot.ush:369-370`) — NEVER `N . L`: the
///                            receiver's normal does not enter the mechanism at all. The domain is `[0, 1]`;
///                            every producer in this file builds it with `sqrt(1 - sin^2)`.
/// @param CotMaxRayAngleFromLight `KVsmSmrtCotMaxRayAngleFromLight` (UE's uniform of the same name).
/// @return The fraction of `DistToLight` a ray is allowed to travel, in `[0, 0.75]`.
[[nodiscard]] inline float VsmGetClampedRayDistanceScaleLocal(float CosTheta,
	float CotMaxRayAngleFromLight) noexcept
{
	// Verbatim `:285-286`. No guard, no extra clamp: with `cot = 1 / tan(0.03) = 33.33` the denominator is
	// `>= 1` on the whole domain, and the `saturate` is UE's own (it keeps a near-axis ray at `0.75`).
	const float SinTheta = std::sqrt(1.0f - (CosTheta * CosTheta));
	const float Saturated = std::min(1.5f / (CosTheta + (CotMaxRayAngleFromLight * SinTheta)), 1.0f);
	return 0.75f * Saturated;
}

/// @brief The cosine between the cone AXIS and the ray drawn at `NormalizedDiskRadius` inside the light's
///        cone (`VirtualShadowMapProjectionSpot.ush:367-371`):
///        `LightUV = diskSample * ConeSin`, `CosTheta = sqrt(1 - |LightUV|^2)`.
///
/// @param NormalizedDiskRadius The radius of the receiver's disc sample in `[0, 1]` (`0` = the axis,
///                             `1` = the cone's edge). UE draws it with
///                             `UniformSampleDiskConcentricApprox`; Maho's cone uses the same
///                             golden-angle disc `VsmSoftShadowRayOffset` already fills, whose
///                             `sqrt((i + 0.5) / N)` radius is uniform in AREA.
[[nodiscard]] inline float VsmGetLocalConeCosTheta(float ConeSin, float NormalizedDiskRadius) noexcept
{
	// `ConeSin` is already saturated by its producer; the disc radius is clamped because a caller's
	// `1.0000001` would otherwise push the cosine's argument negative and turn it into a NaN.
	const float SinTheta = ConeSin * std::clamp(NormalizedDiskRadius, 0.0f, 1.0f);
	return std::sqrt(std::max(0.0f, 1.0f - (SinTheta * SinTheta)));
}

/// @brief The composite the local-light trace performs per ray: `SourceRadius` + the receiver's distance
///        + the ray's own disc sample -> the fraction of `DistToLight` that ray may travel.
///
/// It takes NO normal: `N . L` cannot reach the mechanism, which is the whole point of doing it this way
/// (`ProjectionSpot.ush:384` clamps by the ray's angle to the CONE AXIS, never by the shading normal).
[[nodiscard]] inline float VsmGetLocalRayDistanceScale(float SourceRadius, float DistToLight,
	float NormalizedDiskRadius, float CotMaxRayAngleFromLight) noexcept
{
	const float ConeSin = VsmGetLocalConeSin(SourceRadius, DistToLight);
	const float CosTheta = VsmGetLocalConeCosTheta(ConeSin, NormalizedDiskRadius);
	return VsmGetClampedRayDistanceScaleLocal(CosTheta, CotMaxRayAngleFromLight);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) S1 / S6 — the deterministic physical page pool and the page-cache state machine
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The physical page pool's allocator: a LIFO free list plus a `last requested frame` table.
///
/// Deliberately simpler than the streaming page allocator: a shadow page's lifetime is driven by the
/// REQUEST (page marking) and by AGE (S6), not by an LRU key, so a free list + an age table is the whole
/// mechanism. Determinism is trivially preserved because every operation is index-ordered.
class FVsmPhysicalPagePool
{
public:
	/// @brief A page slot in the physical pool.
	struct FSlot
	{
		std::int32_t      PageX = 0;            ///< pool-grid page x
		std::int32_t      PageY = 0;            ///< pool-grid page y
		std::uint64_t     LastRequestFrame = 0; ///< last frame a mark requested this slot
		EVsmPageStateType State = EVsmPageStateType::Free;
		std::uint32_t     VsmIndex = 0;         ///< the virtual page currently mapped here
		std::uint32_t     MipLevel = 0;
		std::uint32_t     VirtualPageX = 0;
		std::uint32_t     VirtualPageY = 0;
	};

	/// @brief The pool grid's edge in pages (`ceil(sqrt(PageCount))`).
	[[nodiscard]] static std::uint32_t ComputeDim(std::uint32_t PageCount) noexcept
	{
		std::uint32_t Dim = 1;
		while ((Dim * Dim) < PageCount)
		{
			++Dim;
		}
		return Dim;
	}

	[[nodiscard]] bool Initialize(std::uint32_t PageCount)
	{
		Slots.assign(PageCount, FSlot{});
		FreeList.clear();
		FreeList.reserve(PageCount);
		const std::uint32_t Dim = ComputeDim(PageCount);
		// A DESCENDING push means the FIRST allocation hands out slot 0: allocation order is then the
		// lexical order of the pool grid, which makes a `memcmp` of two runs trivially equal and a debug
		// dump readable.
		for (std::uint32_t Index = PageCount; Index > 0u; --Index)
		{
			const std::uint32_t SlotIndex = Index - 1u;
			FSlot& Slot = Slots[SlotIndex];
			Slot.PageX = static_cast<std::int32_t>(SlotIndex % Dim);
			Slot.PageY = static_cast<std::int32_t>(SlotIndex / Dim);
			FreeList.push_back(SlotIndex);
		}
		return !Slots.empty();
	}

	[[nodiscard]] std::uint32_t GetPageCount() const noexcept
	{
		return static_cast<std::uint32_t>(Slots.size());
	}

	[[nodiscard]] const std::vector<FSlot>& GetSlots() const noexcept
	{
		return Slots;
	}

	[[nodiscard]] std::uint32_t GetFreeCount() const noexcept
	{
		return static_cast<std::uint32_t>(FreeList.size());
	}

	[[nodiscard]] const FSlot* FindByVirtualPage(std::uint32_t VsmIndex, std::uint32_t MipLevel,
		std::uint32_t PageX, std::uint32_t PageY) const noexcept
	{
		for (const FSlot& Slot : Slots)
		{
			if (Slot.State != EVsmPageStateType::Free && Slot.VsmIndex == VsmIndex
				&& Slot.MipLevel == MipLevel && Slot.VirtualPageX == PageX
				&& Slot.VirtualPageY == PageY)
			{
				return &Slot;
			}
		}
		return nullptr;
	}

	/// @brief Allocates a free slot for a virtual page, or `nullptr` when the pool is exhausted.
	[[nodiscard]] FSlot* Allocate(std::uint32_t VsmIndex, std::uint32_t MipLevel, std::uint32_t PageX,
		std::uint32_t PageY, std::uint64_t FrameIndex)
	{
		if (FreeList.empty())
		{
			return nullptr;
		}
		const std::uint32_t SlotIndex = FreeList.back();
		FreeList.pop_back();
		FSlot& Slot = Slots[SlotIndex];
		Slot.State = EVsmPageStateType::Dynamic;
		Slot.VsmIndex = VsmIndex;
		Slot.MipLevel = MipLevel;
		Slot.VirtualPageX = PageX;
		Slot.VirtualPageY = PageY;
		Slot.LastRequestFrame = FrameIndex;
		return &Slot;
	}

	/// @brief Releases a slot back to the free list (the pool stays a fixed-size array).
	void Release(std::uint32_t SlotIndex) noexcept
	{
		if (SlotIndex >= Slots.size())
		{
			return;
		}
		FSlot& Slot = Slots[SlotIndex];
		if (Slot.State == EVsmPageStateType::Free)
		{
			return;
		}
		Slot.State = EVsmPageStateType::Free;
		Slot.VsmIndex = 0u;
		Slot.MipLevel = 0u;
		Slot.VirtualPageX = 0u;
		Slot.VirtualPageY = 0u;
		Slot.LastRequestFrame = 0u;
		FreeList.push_back(SlotIndex);
	}

	/// @brief The slot index of a slot pointer into `GetSlots()` (`GetPageCount()` when `Slot` is foreign).
	[[nodiscard]] std::uint32_t IndexOf(const FSlot* Slot) const noexcept
	{
		if (Slot == nullptr || Slots.empty())
		{
			return GetPageCount();
		}
		const auto Offset = static_cast<std::size_t>(Slot - Slots.data());
		return (Offset < Slots.size()) ? static_cast<std::uint32_t>(Offset) : GetPageCount();
	}

	[[nodiscard]] std::uint32_t CountByState(EVsmPageStateType State) const noexcept
	{
		std::uint32_t Count = 0;
		for (const FSlot& Slot : Slots)
		{
			if (Slot.State == State)
			{
				++Count;
			}
		}
		return Count;
	}

	/// @brief Evicts the OLDEST unrequested non-static slot and returns its index (`UINT32_MAX` if none).
	///
	/// Age-ordered with the lowest index on a tie: an eviction that depended on container order would be
	/// the one place determinism could silently break.
	///
	/// @param OutEvicted When non-`nullptr`, receives the slot's state BEFORE it is released. The eviction
	///                   itself frees the slot (that is its contract), so a caller that has to invalidate the
	///                   page-table entries naming it -- everything that pointed at this physical page -- can
	///                   only learn WHICH page it was from here. `Release` zeroes `VsmIndex` / `MipLevel` /
	///                   `VirtualPage*`, so after the call the information is gone by design.
	[[nodiscard]] std::uint32_t EvictOldest(std::uint64_t CurrentFrame, std::uint32_t MaxAge,
		FSlot* OutEvicted = nullptr) noexcept
	{
		std::uint32_t BestIndex = std::numeric_limits<std::uint32_t>::max();
		std::uint64_t BestAge = 0;
		for (std::uint32_t Index = 0; Index < Slots.size(); ++Index)
		{
			const FSlot& Slot = Slots[Index];
			if (Slot.State == EVsmPageStateType::Free || Slot.State == EVsmPageStateType::Static)
			{
				continue;
			}
			const std::uint64_t Age = (CurrentFrame > Slot.LastRequestFrame)
				? (CurrentFrame - Slot.LastRequestFrame) : 0u;
			if (Age < MaxAge)
			{
				continue;
			}
			if (BestIndex == std::numeric_limits<std::uint32_t>::max() || Age > BestAge)
			{
				BestIndex = Index;
				BestAge = Age;
			}
		}
		if (BestIndex != std::numeric_limits<std::uint32_t>::max())
		{
			if (OutEvicted != nullptr)
			{
				*OutEvicted = Slots[BestIndex];
			}
			Release(BestIndex);
		}
		return BestIndex;
	}

private:
	std::vector<FSlot>         Slots;
	std::vector<std::uint32_t> FreeList;
};

/// @brief One cached page's ageing record (S6).
struct FVsmPageCacheEntry
{
	std::uint32_t     VsmIndex = 0;
	std::uint32_t     MipLevel = 0;
	std::uint32_t     PageX = 0;
	std::uint32_t     PageY = 0;
	std::uint64_t     LastRequestFrame = 0;
	std::uint64_t     LastInvalidateFrame = 0;
	std::uint32_t     InvalidationAge = 0;
	EVsmPageStateType State = EVsmPageStateType::Dynamic;

	[[nodiscard]] std::uint64_t GetSortKey() const noexcept
	{
		return (static_cast<std::uint64_t>(VsmIndex) << 40)
			| (static_cast<std::uint64_t>(MipLevel) << 32)
			| (static_cast<std::uint64_t>(PageY) << 16)
			| static_cast<std::uint64_t>(PageX);
	}
};

/// @brief The S6 page cache: ageing, static promotion and intersecting-page invalidation.
///
/// The state machine per page, per frame:
///   1. a page-marking REQUEST refreshes `LastRequestFrame` (retention) but does NOT touch
///      `LastInvalidateFrame` — a page that keeps being requested forever must still be able to promote,
///      which is exactly what makes a static scene cost nothing;
///   2. a page that has not been INVALIDATED for more than `FramesStaticThreshold` frames is promoted to
///      `Static` (`VirtualShadowMapCacheManager.cpp:1632-1633`'s `InvalidationAge > FramesStaticThreshold`);
///   3. `InvalidatePrimitive` re-seeds `LastInvalidateFrame` and demotes a `Static` page to `Dynamic`, so
///      the next `RequestPage` re-renders it;
///   4. an unrequested page older than `MaxPageAgeSinceLastRequest` is retired and its slot released.
///
/// The observable the S6 acceptance gate measures is `GetRedrawFraction()`: from frame 60 of a static
/// scene it must be below 30% of frame 1's, i.e. a >70% drop in re-rendered pages.
class FVsmPageCacheManager
{
public:
	void Initialize(const FVsmConfig& InConfig)
	{
		Config = InConfig;
		Entries.clear();
		ByKey.clear();
		Stats = FVsmPageCacheStats{};
	}

	void Reset()
	{
		Entries.clear();
		ByKey.clear();
		Stats = FVsmPageCacheStats{};
	}

	[[nodiscard]] std::size_t GetEntryCount() const noexcept
	{
		return Entries.size();
	}

	[[nodiscard]] const std::vector<FVsmPageCacheEntry>& GetEntries() const noexcept
	{
		return Entries;
	}

	/// @brief Inserts / refreshes one page's cache entry for `FrameIndex` (the page-marking side).
	///
	/// @return `true` when the page must be RE-RENDERED this frame (new, invalidated, or not static yet).
	bool RequestPage(std::uint32_t VsmIndex, std::uint32_t MipLevel, std::uint32_t PageX,
		std::uint32_t PageY, std::uint64_t FrameIndex)
	{
		const std::uint64_t SortKey = MakeKey(VsmIndex, MipLevel, PageX, PageY);
		auto It = ByKey.find(SortKey);
		if (It == ByKey.end())
		{
			FVsmPageCacheEntry Key;
			Key.VsmIndex = VsmIndex;
			Key.MipLevel = MipLevel;
			Key.PageX = PageX;
			Key.PageY = PageY;
			Key.LastRequestFrame = FrameIndex;
			Key.LastInvalidateFrame = FrameIndex;
			Key.InvalidationAge = 0u;
			Key.State = EVsmPageStateType::Dynamic;
			Entries.push_back(Key);
			ByKey.emplace(SortKey, Entries.size() - 1u);
			++Stats.RenderedPages;
			return true;
		}

		FVsmPageCacheEntry& Entry = Entries[It->second];
		Entry.LastRequestFrame = FrameIndex;
		const bool bNeedsRender = !Config.bEnablePageCache
			|| Entry.State != EVsmPageStateType::Static;
		if (bNeedsRender)
		{
			++Stats.RenderedPages;
		}
		else
		{
			++Stats.ReusedPages;
		}
		return bNeedsRender;
	}

	/// @brief `InvalidatePrimitive(Bounds, ReasonType)`'s page side: every listed page becomes dirty.
	///
	/// @param IntersectingPages The pages the caller resolved from the primitive's bounds (the clipmap /
	///                          local-light projection lives in the service, which owns the projections).
	/// @return How many pages were invalidated.
	std::uint32_t InvalidatePages(const std::vector<FVsmPageMark>& IntersectingPages,
		EVsmInvalidationReasonType Reason, std::uint64_t FrameIndex)
	{
		std::uint32_t Count = 0;
		for (const FVsmPageMark& Mark : IntersectingPages)
		{
			const std::uint64_t SortKey = MakeKey(Mark.VsmIndex, Mark.MipLevel, Mark.PageX, Mark.PageY);
			auto It = ByKey.find(SortKey);
			if (It == ByKey.end())
			{
				// A page nobody requested this frame still has to be tracked: a REMOVED caster that left a
				// stale depth behind is exactly the "ghost shadow" a cache without invalidation produces.
				FVsmPageCacheEntry Key;
				Key.VsmIndex = Mark.VsmIndex;
				Key.MipLevel = Mark.MipLevel;
				Key.PageX = Mark.PageX;
				Key.PageY = Mark.PageY;
				Key.LastRequestFrame = FrameIndex;
				Key.LastInvalidateFrame = FrameIndex;
				Key.InvalidationAge = 0u;
				Key.State = EVsmPageStateType::Dynamic;
				Entries.push_back(Key);
				ByKey.emplace(SortKey, Entries.size() - 1u);
				++Count;
				continue;
			}
			FVsmPageCacheEntry& Entry = Entries[It->second];
			Entry.InvalidationAge = 0u;
			Entry.LastInvalidateFrame = FrameIndex;
			Entry.LastRequestFrame = FrameIndex;
			if (Reason == EVsmInvalidationReasonType::Removed
				|| Reason == EVsmInvalidationReasonType::Updated
				|| Entry.State == EVsmPageStateType::Static)
			{
				Entry.State = EVsmPageStateType::Dynamic;
			}
			++Count;
		}
		if (Count > 0u)
		{
			++Stats.Invalidations;
			Stats.InvalidatedPages += Count;
		}
		return Count;
	}

	/// @brief Demotes EVERY tracked page to `Dynamic` (the cache side of "the physical pool was CLEARED").
	///
	/// The pool is the mechanism's ONLY physical storage, so clearing it destroys every page's depth. A page
	/// the cache still believed was `Static` would then be REUSED with no re-render, the sampler would read
	/// the cleared far plane and the shadow it carried would silently vanish -- the third hole of the
	/// pre-remediation cache. `RecordPhysicalPoolClear` (and every raster pass that starts from
	/// `bClearPool`) therefore funnels through here, which makes "the pool was wiped" and "nothing may be
	/// reused" the same statement instead of two counters that can drift.
	///
	/// @return How many pages were demoted.
	std::uint32_t InvalidateAll(std::uint64_t FrameIndex)
	{
		std::uint32_t Count = 0;
		for (FVsmPageCacheEntry& Entry : Entries)
		{
			if (Entry.State == EVsmPageStateType::Free)
			{
				continue;
			}
			Entry.State = EVsmPageStateType::Dynamic;
			Entry.LastInvalidateFrame = FrameIndex;
			Entry.InvalidationAge = 0u;
			++Count;
		}
		if (Count > 0u)
		{
			++Stats.Invalidations;
			Stats.InvalidatedPages += Count;
		}
		return Count;
	}

	/// @brief Advances every page's age by one frame and performs the static promotions (`EndFrame`).
	void EndFrame(std::uint64_t FrameIndex)
	{
		const auto Threshold = (Config.FramesStaticThreshold > 0u) ? Config.FramesStaticThreshold : 1u;
		const auto MaxAge = static_cast<std::uint64_t>(
			(Config.MaxPageAgeSinceLastRequest > 0u) ? Config.MaxPageAgeSinceLastRequest : 1u);

		// Age in ENTRY order (stable), then promote, then retire: two passes so a page cannot be promoted
		// and retired in the same frame regardless of where it sits in the vector.
		for (FVsmPageCacheEntry& Entry : Entries)
		{
			const std::uint64_t FrameDelta = (FrameIndex > Entry.LastInvalidateFrame)
				? (FrameIndex - Entry.LastInvalidateFrame) : 0u;
			Entry.InvalidationAge = (FrameDelta > 0xFFFFFFFFull)
				? 0xFFFFFFFFu : static_cast<std::uint32_t>(FrameDelta);
		}
		for (FVsmPageCacheEntry& Entry : Entries)
		{
			if (Config.bEnablePageCache && Entry.State == EVsmPageStateType::Dynamic
				&& Entry.InvalidationAge > Threshold)
			{
				Entry.State = EVsmPageStateType::Static;
				++Stats.Promotions;
			}
		}

		std::vector<FVsmPageCacheEntry> Kept;
		Kept.reserve(Entries.size());
		std::uint32_t Evicted = 0;
		for (const FVsmPageCacheEntry& Entry : Entries)
		{
			const std::uint64_t Age = (FrameIndex > Entry.LastRequestFrame)
				? (FrameIndex - Entry.LastRequestFrame) : 0u;
			if (Age > MaxAge && Entry.State != EVsmPageStateType::Static)
			{
				++Evicted;
				continue;
			}
			Kept.push_back(Entry);
		}
		if (Evicted > 0u)
		{
			Entries.swap(Kept);
			ByKey.clear();
			for (std::size_t Index = 0; Index < Entries.size(); ++Index)
			{
				ByKey.emplace(Entries[Index].GetSortKey(), Index);
			}
			Stats.EvictedPages += Evicted;
		}
		Stats.FrameIndex = FrameIndex;
		// The residency counts are DERIVED from the entry table, so they are refreshed here rather than
		// accumulated: `StaticPages` is the observable the S6 gate reads, and a counter that is never written
		// would report "nothing is cached" for a cache that is working perfectly.
		Stats.StaticPages = CountStatic();
		Stats.DynamicPages = static_cast<std::uint32_t>(Entries.size()) - Stats.StaticPages;
		Stats.ResidentPages = static_cast<std::uint32_t>(Entries.size());
	}

	[[nodiscard]] const FVsmPageCacheStats& GetStats() const noexcept
	{
		return Stats;
	}

	void ResetFrameStats() noexcept
	{
		// Only the PER-FRAME counters are cleared. `Promotions`, `Invalidations` and `InvalidatedPages` are
		// cumulative on purpose: the S6 acceptance gate reads them after 60 frames, and resetting them would
		// report "nothing was ever promoted" for the one observable that proves the cache works.
		Stats.RenderedPages = 0u;
		Stats.ReusedPages = 0u;
		Stats.ScrolledPages = 0u;
	}

	[[nodiscard]] std::uint32_t CountStatic() const noexcept
	{
		std::uint32_t Count = 0;
		for (const FVsmPageCacheEntry& Entry : Entries)
		{
			if (Entry.State == EVsmPageStateType::Static)
			{
				++Count;
			}
		}
		return Count;
	}

private:
	[[nodiscard]] static std::uint64_t MakeKey(std::uint32_t VsmIndex, std::uint32_t MipLevel,
		std::uint32_t PageX, std::uint32_t PageY) noexcept
	{
		return (static_cast<std::uint64_t>(VsmIndex) << 40)
			| (static_cast<std::uint64_t>(MipLevel) << 32)
			| (static_cast<std::uint64_t>(PageY) << 16)
			| static_cast<std::uint64_t>(PageX);
	}

	FVsmConfig                                     Config;
	std::vector<FVsmPageCacheEntry>                Entries;
	std::map<std::uint64_t, std::size_t>           ByKey;
	FVsmPageCacheStats                             Stats;
};

} // namespace Maho
