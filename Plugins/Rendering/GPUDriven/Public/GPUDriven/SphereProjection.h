/// @file
/// @brief The EXACT projected-footprint / LOD-scale / depth-bucket math of the GPU-driven cull (W3-4:
///        NM-13 / NM-10 / NM-18 / NM-20), as a pure-CPU reference with no RHI, no Vulkan and no shader.
///
/// WHY A CPU REFERENCE EXISTS AT ALL
///   `GPUDrivenShaders.h` is one big string: the compiler checks the C++ around it and nothing checks the
///   GLSL semantics. Every formula here is therefore mirrored THREE times -- this header (CPU), the cull
///   kernel, and the `GPUDriven` module's CPU twin -- and the acceptance suite compares them on the same
///   inputs. A formula that only lives in the shader is unverifiable; this is the copy a test can call.
///
/// WHAT REPLACES WHAT
///   * `GPUDrivenShaders.h` used to bound a cluster by projecting its 8 clip-space AABB corners and taking
///     the UV union. That rectangle is the projected CUBE, which for a large sphere in a wide FOV is much
///     larger than the sphere's real footprint -- and a larger rectangle makes the HZB read occluders that
///     are farther away, so `Near16 < MinOccluder` fails more often and more clusters survive (NM-13).
///     `SphereToScreenRect` below is the closed-form 2D polyhedral bound of a sphere (Mara & Morgan 2013),
///     which is EXACT for the sphere and needs 8 multiplies + one sqrt.
///   * The HZB mip used to be `ceil(log2(maxDim * 0.5))` on a UV rectangle. `MipLevelForRect` is the
///     `firstbithigh`/`findMSB` form plus the alignment-conservatism rule (a quantised footprint can lose up
///     to `2^k - 1` pixels, so one extra level is required when the alignment would under-cover).
///   * The LOD scale used to be `max(abs(ViewProj[1][1]), 0.1)` for every view, which is meaningless for an
///     ORTHOGRAPHIC CSM cascade (NM-18). `GetProjectedEdgeScales` returns `(1, 1)` for an ortho view -- the
///     documented degenerate answer, which makes the cut an object-space compare -- and the true
///     `(min, max)` pixel-per-metre window for a perspective one, including the near-plane clamp.
///   * `DepthToBucket` is the log2 distribution UE prefers over linear for raster bins (NM-16c).
///
/// PORTED FROM UE 5.6 (read-only reference; every ported block names its source)
///   - `Engine/Shaders/Private/Nanite/NaniteHZBCull.ush:565-586` (`ProjectSphere`),
///     `:589-595` (`SphereToScreenRect`), `:598-628` (`ProjectSphereNearClip`),
///     `:632-638` (`SphereToScreenRectNearClip`), `:640-646` (`SphereToScreenRectOrtho`),
///     `:648-704` (`SphereCullFrustum`, the near/far/ortho dispatch).
///   - `:40-69` (`MipLevelForRect`), `:71-107` (`GetScreenRect`, the pixel-centre footprint).
///   - `Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:240-286` (`GetProjectedEdgeScales`),
///     `:340-353` (`DepthToBucket`).
#pragma once

#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Maho
{

/// @brief The HZB footprint size the mip selection targets (`FScreenRect`'s `DesiredFootprintPixels`).
///
/// UE uses 4 because its HZB read is a real 4x4 `GatherLODRed` block (`GetMinDepthFromHZB`). Maho's cull takes
/// FIVE taps -- the four rectangle corners plus its centre -- and a corner tap only lands on the texel that
/// owns the corresponding screen corner when the rectangle spans AT MOST 2x2 texels at the chosen level.
/// With a 4-texel footprint an 8x8 rectangle selects mip 1, whose 4x4 span leaves the interior texels
/// unsampled, so a far pixel only a COARSE mip covers is invisible to the MIN and a visible bound gets culled
/// (`P3.2g`). `2` is therefore the only conservative value for this tap pattern, and the GPU cull passes the
/// same literal to `GDMipLevelForRect`.
inline constexpr std::int32_t KGPUDrivenHzbFootprintPixels = 2;

/// @brief What one sphere projects to: an inclusive pixel rectangle plus the mip the HZB read uses.
struct FGPUDrivenProjectedRect
{
	/// @brief Inclusive pixel bounds in FULL-resolution pixels (`MaxX < MinX` means "covers no pixel").
	std::int32_t MinPixelX = 0;
	std::int32_t MinPixelY = 0;
	std::int32_t MaxPixelX = -1;
	std::int32_t MaxPixelY = -1;

	/// @brief The HZB texel bounds at `HzbLevel` (inclusive).
	std::int32_t MinHzbX = 0;
	std::int32_t MinHzbY = 0;
	std::int32_t MaxHzbX = 0;
	std::int32_t MaxHzbY = 0;

	/// @brief The HZB mip the read must use.
	std::int32_t HzbLevel = 0;

	/// @brief The sphere's own near depth in Reverse-Z clip space (`z/w`), clamped to `[0, 1]`.
	float Depth = 0.0f;

	/// @brief `true` when a pixel CENTRE is covered (the rectangle has a rasterisable area).
	bool bOverlapsPixelCenter = false;

	/// @brief `true` when the sphere is at least partly inside the view (`>= 0` in every clip plane).
	bool bVisible = true;

	/// @brief `true` when the sphere crosses the near plane (the caller then uses the conservative path).
	bool bCrossesNearPlane = false;
};

/// @brief The number of significant bits of `Value` (`-1` for `0`), i.e. GLSL `findMSB`.
///
/// `firstbithigh` on GCN is a FULL-rate instruction while `log2` is QUARTER rate, which is why UE picks the
/// mip with this instead of a logarithm (the comment at `NaniteHZBCull.ush:53` makes that argument).
[[nodiscard]] inline std::int32_t FindMsb32(std::uint32_t Value) noexcept
{
	if (Value == 0u)
	{
		return -1;
	}
	std::int32_t Bit = 31;
	while ((Value & 0x80000000u) == 0u)
	{
		Value <<= 1;
		--Bit;
	}
	return Bit;
}

namespace GPUDrivenSphereDetail
{

/// @brief One axis' half of `ProjectSphere` (`NaniteHZBCull.ush:565-586`), WITHOUT the near-plane clamp.
///
/// The closed form, in the paper's notation: a sphere `(x, z)` of radius `r` in view space, seen through a
/// projection whose `[axis][axis]` term is `ResultScale`, projects to the screen interval whose endpoints are
/// `(t*x -/+ r*z) * ResultScale / ((t*z +/- r*x))` with `t = sqrt(x^2 + z^2 - r^2)`. UE divides by the product
/// `A * B` once instead of twice; that is preserved here (one reciprocal instead of two).
[[nodiscard]] inline FVec2 ProjectSphereAxis(float X, float Z, float Radius, float ResultScale) noexcept
{
	const float ClampedRadius = (std::max)(Radius, 0.0f);
	const float T = std::sqrt((std::max)(X * X + Z * Z - ClampedRadius * ClampedRadius, 0.0f));
	const float A = T * Z + ClampedRadius * X;
	const float B = T * Z - ClampedRadius * X;
	const float Denominator = A * B;
	// A sphere that touches the eye plane has `A*B == 0`: the interval is unbounded, so report the full range
	// instead of dividing by zero (a NaN here would make the mip select garbage and the HZB test undefined).
	if (!(std::fabs(Denominator) > 1.0e-20f))
	{
		return FVec2{ -1.0e30f, 1.0e30f };
	}
	const float Scale = ResultScale / Denominator;
	const float Min = (T * X - ClampedRadius * Z) * B * Scale;
	const float Max = (T * X + ClampedRadius * Z) * A * Scale;
	return FVec2{ Min, Max };
}

/// @brief `ProjectSphereNearClip` (`NaniteHZBCull.ush:598-628`): one axis, clipped against the near plane.
///
/// The sphere crosses the near plane, so its silhouette is no longer a circle-on-screen but the cone tangent
/// to the sphere, cut by the near plane. `T` / `B` are the tangent points rotated by `+/-theta`; when a tangent
/// point is behind the near plane the corresponding bound is replaced by the near-plane intersection.
[[nodiscard]] inline FVec2 ProjectSphereAxisNearClip(float X, float Z, float Radius, float ResultScale,
	float ZNear) noexcept
{
	const float ClampedRadius = (std::max)(Radius, 0.0f);
	const float CenterLenSq = X * X + Z * Z;
	const float DistSq = CenterLenSq - ClampedRadius * ClampedRadius;
	const float SqrtTerm = std::sqrt((std::max)(DistSq, 0.0f));

	const float ScaledCos = (std::max)(DistSq, 0.0f);
	const float ScaledSin = ClampedRadius * SqrtTerm;

	// Rotate by `+theta` for one tangent point and by `-theta` for the other (UE `:608-610`).
	const FVec2 BitangentPoint{ ScaledCos * X + ScaledSin * Z, -ScaledSin * X + ScaledCos * Z };
	const FVec2 TangentPoint{ ScaledCos * X - ScaledSin * Z, ScaledSin * X + ScaledCos * Z };

	const float H = ZNear - Z;
	const float D = std::sqrt((std::max)(ClampedRadius * ClampedRadius - H * H, 0.0f));

	FVec2 Tangent = TangentPoint;
	FVec2 Bitangent = BitangentPoint;
	if (DistSq < 0.0f || Tangent.Y < ZNear * CenterLenSq)
	{
		Tangent = FVec2{ X - D, ZNear };
	}
	if (DistSq < 0.0f || Bitangent.Y < ZNear * CenterLenSq)
	{
		Bitangent = FVec2{ X + D, ZNear };
	}
	const float MinDenominator = (std::fabs(Tangent.Y) > 1.0e-20f) ? Tangent.Y : 1.0e-20f;
	const float MaxDenominator = (std::fabs(Bitangent.Y) > 1.0e-20f) ? Bitangent.Y : 1.0e-20f;
	return FVec2{ (Tangent.X / MinDenominator) * ResultScale, (Bitangent.X / MaxDenominator) * ResultScale };
}

/// @brief `true` when `ViewProj` is an ORTHOGRAPHIC view-to-clip mapping (`clip.w == 1` everywhere).
///
/// UE's test is `ViewToClip[3][3] >= 1.0f`, which is exact for a PURE projection matrix: an orthographic one
/// writes `1` there and a perspective one `0`. Maho hands the cull the COMBINED `ViewProj = Projection *
/// View`, and the product's w ROW is the projection's w row pushed through the view:
///   * orthographic: `(0, 0, 0, 1) * View == (0, 0, 0, 1)` -- xyz part `0`, `At(3,3) == 1`;
///   * perspective:  `(0, 0, -1, 0) * View == (Forward, -Forward . Eye)` -- UNIT xyz part and
///     `At(3,3) == -Forward . Eye`.
/// So `At(3,3) >= 1` alone classifies every perspective camera that looks AWAY from the world origin as
/// orthographic (`-Forward . Eye == 19.68` for the camera at `(120, 1.7, -60)` at yaw 35), and the sphere is
/// then projected through the orthographic branch -- `(centre -+ R) * P00 + At(3,0)` with `At(3,0) ==
/// -129.3 m` for that camera. The w-row test below is the same predicate, stated on the matrix the cull
/// actually carries.
[[nodiscard]] inline bool IsOrthographic(const FMat4& ViewProj) noexcept
{
	// A perspective view's w-row xyz part is the UNIT forward axis, so `1e-8` on the squared norm cannot be
	// mistaken for it; an orthographic view's is exactly zero.
	const float Wx = ViewProj.At(0, 3);
	const float Wy = ViewProj.At(1, 3);
	const float Wz = ViewProj.At(2, 3);
	return (((Wx * Wx) + (Wy * Wy) + (Wz * Wz)) <= 1.0e-8f) && (ViewProj.At(3, 3) >= 1.0f);
}

/// @brief The X focal term of the COMBINED `ViewProj` (`P00`), recovered from a ROW NORM.
///
/// `ViewProj = Projection * View`, and `View`'s rows are the unit basis `(Side, Up, -Forward)`, so row `R` of
/// the product is `P_RR * (basis row R)`. Two consequences, and both of them bit:
///   * the `(0,0)` ELEMENT is `P00 * Side.x` -- the focal term only when the camera's right axis happens to
///     be world `+X`, i.e. at yaw 0. A `Clip.x / At(0,0)` recovery is exact there and off by `1 / Side.x`
///     everywhere else: +22% at yaw 35, a factor 2 at yaw 60, and a DIVISION BY ZERO at yaw 90
///     (`Side.x == 0`, the "the horizontal constraint became a vertical one" report).
///   * the ROW NORM is `|P00|` for every heading, because `|Side| == 1`.
///
/// The SIGN is the projection's convention and nothing the merged matrix can expose (the view basis is
/// orthonormal only up to a global reflection): `FMat4::Perspective` keeps the X focal POSITIVE and NEGATES
/// the Y focal for Vulkan's Y-down NDC, which is what `ProjectionScaleY` reproduces below.
[[nodiscard]] inline float ProjectionScaleX(const FMat4& ViewProj) noexcept
{
	return std::sqrt((ViewProj.At(0, 0) * ViewProj.At(0, 0)) + (ViewProj.At(1, 0) * ViewProj.At(1, 0))
		+ (ViewProj.At(2, 0) * ViewProj.At(2, 0)));
}

/// @brief The Y focal term of the COMBINED `ViewProj` (`P11`, negative: Vulkan's NDC is Y-down).
[[nodiscard]] inline float ProjectionScaleY(const FMat4& ViewProj) noexcept
{
	return -std::sqrt((ViewProj.At(0, 1) * ViewProj.At(0, 1)) + (ViewProj.At(1, 1) * ViewProj.At(1, 1))
		+ (ViewProj.At(2, 1) * ViewProj.At(2, 1)));
}

/// @brief `P32` of the combined `ViewProj`: the PROJECTION's own z translation.
///
/// The merged matrix stores `At(3,2) == P22 * (Forward . Eye) + P32` (the view's translation rides along in
/// row 2), and `At(3,3) == -Forward . Eye` for a perspective view, so the projection's term is recoverable.
[[nodiscard]] inline float ProjectionTranslationZ(const FMat4& ViewProj) noexcept
{
	return ViewProj.At(3, 2) + (ViewProj.At(2, 2) * ViewProj.At(3, 3));
}

/// @brief Reverse-Z NDC depth of the point `Distance` metres in front of the eye (`clip.z / clip.w`).
///
/// With `clip.w == Distance` and `clip.z == P32 - P22 * Distance` this is `P32 / Distance - P22`, which is
/// `1` at the near plane and `0` at the far one. It replaces the pure-projection form `P22 + P32 / Distance`
/// that the merged matrix made meaningless (the `P22` term appears with the WRONG sign there).
[[nodiscard]] inline float PerspectiveDepthAt(const FMat4& ViewProj, float Distance) noexcept
{
	const float SafeDistance = (std::fabs(Distance) > 1.0e-20f) ? Distance : 1.0e-20f;
	return (ProjectionTranslationZ(ViewProj) / SafeDistance) - ViewProj.At(2, 2);
}

} // namespace GPUDrivenSphereDetail

/// @brief The view-space centre of a world point, recovered from the combined `ViewProj`.
///
/// `z` is the POSITIVE distance along the view forward (the `+Clip.w` of a perspective view): that is the
/// convention `ProjectSphereAxis` / `ProjectSphereAxisNearClip` / `GetProjectedEdgeScales` are written
/// against ("in front" is a positive `Z`, and the near plane is a positive distance).
///
/// PERSPECTIVE, derived once here for the merged matrix (`P = Projection`, `V = View`):
///   `clip.x = P00 * x_view`, `clip.y = P11 * y_view`, `clip.z = P22 * z_view + P32`,
///   `clip.w = -z_view` (the `-1` that `Perspective` writes at `At(2,3)`).
///   Hence `x = clip.x / P00`, `y = clip.y / P11`, `z = clip.w`. There is NO `- P20 * w` term and no
///   `At(2,0)` anywhere: those are the PURE-projection forms, where `clip.x` carries the projection's own `z`
///   translation. In the merged matrix `At(2,0)` is `P00 * (-Forward.x)`, i.e. a heading, not an offset.
///
/// ORTHOGRAPHIC: `x` / `y` are the same two divisions (`clip.w == 1`); `z` is `(clip.z - At(3,2)) / At(2,2)`,
/// which is the view-space `z` shifted by the composed `P22 * (Forward . Eye)`. A merged ortho matrix cannot
/// separate that shift from the projection's own z translation, so the shift is documented rather than
/// removed: `Rect.Depth` is invariant to it (it evaluates to `clip.z - R * P22` exactly), and the
/// near-crossing flag it influences is only consumed by the perspective near-clip path.
[[nodiscard]] inline FVec3 ComputeViewSpaceCenter(const FMat4& ViewProj, const FVec3& WorldCenter) noexcept
{
	const FVec4 Clip = ViewProj * FVec4{ WorldCenter.X, WorldCenter.Y, WorldCenter.Z, 1.0f };
	const float P00 = GPUDrivenSphereDetail::ProjectionScaleX(ViewProj);
	const float P11 = GPUDrivenSphereDetail::ProjectionScaleY(ViewProj);
	const float X = (std::fabs(P00) > 1.0e-20f) ? (Clip.X / P00) : 0.0f;
	const float Y = (std::fabs(P11) > 1.0e-20f) ? (Clip.Y / P11) : 0.0f;
	if (GPUDrivenSphereDetail::IsOrthographic(ViewProj))
	{
		const float P22 = ViewProj.At(2, 2);
		const float Z = (std::fabs(P22) > 1.0e-20f) ? ((Clip.Z - ViewProj.At(3, 2)) / P22) : 0.0f;
		return FVec3{ X, Y, Z };
	}
	const float W = Clip.W;
	if (!(std::fabs(W) > 1.0e-20f))
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	return FVec3{ X, Y, W };
}

/// @brief `SphereToScreenRect` (`NaniteHZBCull.ush:589-595`): the EXACT NDC rectangle of a view-space sphere.
///
/// Returns `(minX, minY, maxX, maxY)` in NDC `[-1, 1]`. The result is the tight polyhedral bound of the
/// sphere's silhouette -- the whole point of the Mara & Morgan port: the previous 8-corner AABB of the
/// projected cube is strictly larger, so this version rejects MORE (it can only reject clusters that are
/// really outside the occluder footprint, so the visible image is unchanged).
///
/// The interval comes straight out of `ProjectSphereAxis` with the MERGED matrix's focal terms: the closed
/// form is written for `ndc == Scale * x / z`, so it already returns NDC and NO projection translation may be
/// added back. The old `+ At(2,0)` was the pure-projection `P20` term; in the merged matrix it is a heading
/// (`P00 * -Forward.x`), and adding it moved the HZB rectangle off the object by up to the camera's own
/// distance from the origin.
[[nodiscard]] inline FVec4 SphereToScreenRect(const FMat4& ViewProj, const FVec3& ViewCenter,
	float Radius) noexcept
{
	const FVec2 ExtentX = GPUDrivenSphereDetail::ProjectSphereAxis(ViewCenter.X, ViewCenter.Z, Radius,
		GPUDrivenSphereDetail::ProjectionScaleX(ViewProj));
	const FVec2 ExtentY = GPUDrivenSphereDetail::ProjectSphereAxis(ViewCenter.Y, ViewCenter.Z, Radius,
		GPUDrivenSphereDetail::ProjectionScaleY(ViewProj));
	// `P11` is NEGATIVE (Vulkan's Y-down NDC), so the Y pair arrives in either order; the documented contract
	// is `(minX, minY, maxX, maxY)` and the GPU twin orders the same two values the same way.
	return FVec4{ (std::min)(ExtentX.X, ExtentX.Y), (std::min)(ExtentY.X, ExtentY.Y),
		(std::max)(ExtentX.X, ExtentX.Y), (std::max)(ExtentY.X, ExtentY.Y) };
}

/// @brief `SphereToScreenRectOrtho` (`:640-646`): the orthographic variant (radius is a constant NDC offset).
///
/// `clip.w == 1`, so the NDC of the centre IS `clip.x` / `clip.y`, and the radius is the constant NDC offset
/// `R * P00`. `(ViewCenter.X -+ R) * P00` is `clip.x -+ R * P00` because `ViewCenter` came from the same
/// `P00`; the old `+ At(3,0)` was, again, the pure-projection translation, which in a merged matrix is
/// `-P00 * (Side . Eye)` and must not be added.
[[nodiscard]] inline FVec4 SphereToScreenRectOrtho(const FMat4& ViewProj, const FVec3& ViewCenter,
	float Radius) noexcept
{
	const float ClampedRadius = (std::max)(Radius, 0.0f);
	const float P00 = GPUDrivenSphereDetail::ProjectionScaleX(ViewProj);
	const float P11 = GPUDrivenSphereDetail::ProjectionScaleY(ViewProj);
	const float MinX = (ViewCenter.X - ClampedRadius) * P00;
	const float MaxX = (ViewCenter.X + ClampedRadius) * P00;
	const float MinY = (ViewCenter.Y - ClampedRadius) * P11;
	const float MaxY = (ViewCenter.Y + ClampedRadius) * P11;
	return FVec4{ (std::min)(MinX, MaxX), (std::min)(MinY, MaxY), (std::max)(MinX, MaxX),
		(std::max)(MinY, MaxY) };
}

/// @brief `SphereToScreenRectNearClip` (`:632-638`): the near-plane-clipped variant.
[[nodiscard]] inline FVec4 SphereToScreenRectNearClip(const FMat4& ViewProj, const FVec3& ViewCenter,
	float Radius, float ZNear) noexcept
{
	const FVec2 ExtentX = GPUDrivenSphereDetail::ProjectSphereAxisNearClip(ViewCenter.X, ViewCenter.Z,
		Radius, GPUDrivenSphereDetail::ProjectionScaleX(ViewProj), ZNear);
	const FVec2 ExtentY = GPUDrivenSphereDetail::ProjectSphereAxisNearClip(ViewCenter.Y, ViewCenter.Z,
		Radius, GPUDrivenSphereDetail::ProjectionScaleY(ViewProj), ZNear);
	return FVec4{ (std::min)(ExtentX.X, ExtentX.Y), (std::min)(ExtentY.X, ExtentY.Y),
		(std::max)(ExtentX.X, ExtentX.Y), (std::max)(ExtentY.X, ExtentY.Y) };
}

/// @brief `MipLevelForRect` (`NaniteHZBCull.ush:40-69`): the smallest mip that covers the rectangle.
///
/// `RectPixels` is INCLUSIVE, so `Max - Min` is one less than the pixel count -- which is exactly what makes
/// `firstbithigh(Max - Min)` the answer instead of `ceil(log2(n))`. The alignment rule then adds one level:
/// HZB footprints are quantised to powers of two, so a rectangle can lose up to `2^k - 1` pixels at the left
/// edge of its bucket and the next level is the only guaranteed-covering choice.
[[nodiscard]] inline std::int32_t MipLevelForRect(std::int32_t MinX, std::int32_t MinY, std::int32_t MaxX,
	std::int32_t MaxY, std::int32_t DesiredFootprintPixels = KGPUDrivenHzbFootprintPixels) noexcept
{
	const std::int32_t Desired = (std::max)(DesiredFootprintPixels, 2);
	const std::int32_t MaxPixelOffset = Desired - 1;
	// log2(Desired) - 1, for a power-of-two Desired: `FindMsb32(Desired) - 1` is the exact integer form.
	const std::int32_t MipOffset = (std::max)(FindMsb32(static_cast<std::uint32_t>(Desired)) - 1, 0);

	const std::uint32_t SpanX = static_cast<std::uint32_t>((std::max)(MaxX - MinX, 0));
	const std::uint32_t SpanY = static_cast<std::uint32_t>((std::max)(MaxY - MinY, 0));
	const std::int32_t  MipLevelXY = (std::max)(FindMsb32(SpanX), FindMsb32(SpanY));
	std::int32_t MipLevel = (std::max)(MipLevelXY - MipOffset, 0);

	// One extra level when the quantised footprint would not cover the rectangle (UE `:66`).
	const std::int32_t ShiftedMinX = MinX >> MipLevel;
	const std::int32_t ShiftedMinY = MinY >> MipLevel;
	const std::int32_t ShiftedMaxX = MaxX >> MipLevel;
	const std::int32_t ShiftedMaxY = MaxY >> MipLevel;
	if ((ShiftedMaxX - ShiftedMinX) > MaxPixelOffset || (ShiftedMaxY - ShiftedMinY) > MaxPixelOffset)
	{
		MipLevel += 1;
	}
	return MipLevel;
}

/// @brief `GetScreenRect` (`:71-107`): the sphere's footprint in PIXELS plus the HZB mip to read.
///
/// The pixel-centre rounding matters: a pixel is part of the footprint only when its CENTRE is inside the
/// rectangle, because that is the only case in which anything inside the rectangle can rasterise it. UE
/// documents "~5% fewer clusters drawn" for this versus conservative floor/ceil bounds (`:83`).
///
/// @param ViewWidth  Target width in pixels (`> 0`).
/// @param ViewHeight Target height in pixels (`> 0`).
[[nodiscard]] inline FGPUDrivenProjectedRect ComputeProjectedRect(const FMat4& ViewProj,
	const FVec3& WorldCenter, float Radius, std::uint32_t ViewWidth, std::uint32_t ViewHeight,
	float ZNear = 0.0f, bool bNearClip = false) noexcept
{
	FGPUDrivenProjectedRect Rect{};
	const FVec3 ViewCenter = ComputeViewSpaceCenter(ViewProj, WorldCenter);
	const float ClampedRadius = (std::max)(Radius, 0.0f);

	// Near / far plane visibility (Reverse-Z: `z_ndc = P22*z + P32 / w` style, but the sign test is the
	// same one `SphereCullFrustum` performs: a sphere beyond the far plane has `MinZ*P22 + P32 <= 0`).
	// Only the NEAR end is needed: the far end of the bound is what `Rect.Depth` already encodes, and the
	// frustum's own far plane test is the cull's job (this projector answers "where on screen", not "is it
	// in the view volume").
	const float SphereMinZ = ViewCenter.Z - ClampedRadius;
	Rect.bCrossesNearPlane = (SphereMinZ < ZNear);

	FVec4 Ndc{};
	if (GPUDrivenSphereDetail::IsOrthographic(ViewProj))
	{
		Ndc = SphereToScreenRectOrtho(ViewProj, ViewCenter, ClampedRadius);
		// `SphereMinZ` is `(clip.z - At(3,2)) / P22 - R`, so this evaluates to `clip.z - R * P22` -- the
		// orthographic NDC depth of the sphere's nearest surface, exactly (the composed translation cancels).
		Rect.Depth = SphereMinZ * ViewProj.At(2, 2) + ViewProj.At(3, 2);
	}
	else if (bNearClip && Rect.bCrossesNearPlane)
	{
		Ndc = SphereToScreenRectNearClip(ViewProj, ViewCenter, ClampedRadius, ZNear);
		Rect.Depth = GPUDrivenSphereDetail::PerspectiveDepthAt(ViewProj, SphereMinZ);
	}
	else
	{
		Ndc = SphereToScreenRect(ViewProj, ViewCenter, ClampedRadius);
		Rect.Depth = GPUDrivenSphereDetail::PerspectiveDepthAt(ViewProj, SphereMinZ);
	}
	Rect.Depth = (std::min)((std::max)(Rect.Depth, 0.0f), 1.0f);
	Rect.bVisible = (Ndc.X < 1.0f) && (Ndc.Z > -1.0f) && (Ndc.Y < 1.0f) && (Ndc.W > -1.0f);

	// NDC -> UV: X maps `[-1, 1] -> [0, 1]`, Y maps `[-1, 1] -> [1, 0]` (UE `:76-78`).
	const float U0 = (std::min)((std::max)(Ndc.X * 0.5f + 0.5f, 0.0f), 1.0f);
	const float U1 = (std::min)((std::max)(Ndc.Z * 0.5f + 0.5f, 0.0f), 1.0f);
	const float V0 = (std::min)((std::max)(-Ndc.Y * 0.5f + 0.5f, 0.0f), 1.0f);
	const float V1 = (std::min)((std::max)(-Ndc.W * 0.5f + 0.5f, 0.0f), 1.0f);

	const float Width  = static_cast<float>((ViewWidth == 0u) ? 1u : ViewWidth);
	const float Height = static_cast<float>((ViewHeight == 0u) ? 1u : ViewHeight);

	// Pixel centres: `rect * size + 0.5` for the min edges, `- 0.5` for the max edges (UE `:86`), then clamp
	// into the viewport and round toward the pixel whose centre is covered.
	Rect.MinPixelX = static_cast<std::int32_t>(std::ceil((std::min)(U0, U1) * Width - 0.5f));
	Rect.MinPixelY = static_cast<std::int32_t>(std::ceil((std::min)(V0, V1) * Height - 0.5f));
	Rect.MaxPixelX = static_cast<std::int32_t>(std::floor((std::max)(U0, U1) * Width - 0.5f));
	Rect.MaxPixelY = static_cast<std::int32_t>(std::floor((std::max)(V0, V1) * Height - 0.5f));
	Rect.MinPixelX = (std::max)(Rect.MinPixelX, 0);
	Rect.MinPixelY = (std::max)(Rect.MinPixelY, 0);
	Rect.MaxPixelX = (std::min)(Rect.MaxPixelX, static_cast<std::int32_t>(ViewWidth) - 1);
	Rect.MaxPixelY = (std::min)(Rect.MaxPixelY, static_cast<std::int32_t>(ViewHeight) - 1);
	Rect.bOverlapsPixelCenter = (Rect.MaxPixelX >= Rect.MinPixelX) && (Rect.MaxPixelY >= Rect.MinPixelY);

	// HZB texel space: Maho's pyramid level 0 is FULL resolution (UE halves it), so the rectangle maps 1:1 and
	// the mip selection is the only difference from UE's `GetScreenRect`.
	Rect.MinHzbX = Rect.MinPixelX;
	Rect.MinHzbY = Rect.MinPixelY;
	Rect.MaxHzbX = (std::max)(Rect.MinPixelX, Rect.MaxPixelX);
	Rect.MaxHzbY = (std::max)(Rect.MinPixelY, Rect.MaxPixelY);
	Rect.HzbLevel = MipLevelForRect(Rect.MinHzbX, Rect.MinHzbY, Rect.MaxHzbX, Rect.MaxHzbY);

	Rect.MinHzbX >>= Rect.HzbLevel;
	Rect.MinHzbY >>= Rect.HzbLevel;
	Rect.MaxHzbX >>= Rect.HzbLevel;
	Rect.MaxHzbY >>= Rect.HzbLevel;
	return Rect;
}

/// @brief `GetProjectedEdgeScales` (`NaniteClusterCulling.usf:240-286`): the pixel-per-metre window of a sphere.
///
/// Returns `(min, max)`; `Min` is what the LOD cut compares against `error * LODScale` and what the HW/SW
/// raster split compares against `edgeLength * LODScaleHW` (NM-10). An ORTHOGRAPHIC view answers `(1, 1)`:
/// the projection has no perspective falloff, so the only meaningful LOD metric is object-space size, and
/// returning a constant is what turns the cut into that compare instead of a meaningless `abs(vp[1][1])`.
///
/// @param ViewForward Unit vector the camera looks along (view-space `+Z` in the closed form).
/// @param NearPlane   The view's near distance (metres).
/// @param DistanceScale Scales the result (pixels per metre at one unit of distance).
[[nodiscard]] inline FVec2 GetProjectedEdgeScales(const FMat4& ViewProj, const FVec3& ViewForward,
	float NearPlane, const FVec3& ViewCenter, float Radius) noexcept
{
	if (GPUDrivenSphereDetail::IsOrthographic(ViewProj))
	{
		return FVec2{ 1.0f, 1.0f };
	}
	const float ClampedRadius = (std::max)(Radius, 0.0f);
	const float ClampedNear   = (std::max)(NearPlane, 1.0e-4f);

	const FVec3  Center = ViewCenter;
	const float DistToCenterSq = Center.LengthSq();
	if (!(DistToCenterSq > 1.0e-12f))
	{
		return FVec2{ 0.0f, 0.0f };
	}
	const float Z = ViewForward.Dot(Center);
	const float XSq = DistToCenterSq - Z * Z;
	const float X = std::sqrt((std::max)(XSq, 0.0f));
	const float DistToTSq = DistToCenterSq - ClampedRadius * ClampedRadius;
	const float DistToT = std::sqrt((std::max)(DistToTSq, 0.0f));

	const float ScaledCos = DistToT;
	const float ScaledSin = ClampedRadius;
	const float ScaleToUnit = 1.0f / DistToCenterSq;
	float By = (ScaledSin * X + ScaledCos * Z) * ScaleToUnit;
	float Ty = (-ScaledSin * X + ScaledCos * Z) * ScaleToUnit;

	const float H = ClampedNear - Z;
	const float HDiff = (std::max)(ClampedRadius * ClampedRadius - H * H, 0.0f);
	const float SqrtH = std::sqrt(HDiff);
	if (DistToTSq < 0.0f || By * DistToT < ClampedNear)
	{
		const float Bx = (std::max)(X - SqrtH, 0.0f);
		By = ClampedNear / std::sqrt(Bx * Bx + ClampedNear * ClampedNear);
	}
	if (DistToTSq < 0.0f || Ty * DistToT < ClampedNear)
	{
		const float Tx = X + SqrtH;
		Ty = ClampedNear / std::sqrt(Tx * Tx + ClampedNear * ClampedNear);
	}

	const float MinZ = (std::max)(Z - ClampedRadius, ClampedNear);
	const float MaxZ = (std::max)(Z + ClampedRadius, ClampedNear);
	if (Z + ClampedRadius > ClampedNear)
	{
		return FVec2{ MinZ * Ty, MaxZ * By };
	}
	return FVec2{ 0.0f, 0.0f };
}

/// @brief `DepthToBucket` (`NaniteClusterCulling.usf:340-353`): the log2 depth-bin index.
///
/// A perspective projection distributes screen AREA as `1/z`, so linear buckets put almost every cluster in
/// the near bins; the log2 mapping makes each bin hold a comparable number of pixels, which is the locality
/// the raster / shade bins are for (NM-16c). The `clamp` is what keeps `log2(0) = -inf` and `log2(<0) = NaN`
/// out of the arithmetic.
[[nodiscard]] inline std::uint32_t DepthToBucket(float Z, float MinZ, float MaxZ,
	std::uint32_t BucketCount) noexcept
{
	const std::uint32_t Count = (std::max)(BucketCount, 1u);
	const float Lo = (std::max)(MinZ, 1.0e-6f);
	const float Hi = (std::max)(MaxZ, Lo * 1.000001f);
	const float ClampedZ = (std::min)((std::max)(Z, Lo), Hi);

	const float A = 1.0f / (std::log2(Hi) - std::log2(Lo));
	const float B = -std::log2(Lo) * A;
	const float T = std::log2(ClampedZ) * A + B;
	const float Scaled = std::floor(T * static_cast<float>(Count));
	if (!(Scaled > 0.0f))
	{
		return 0u;
	}
	const float MaxIndex = static_cast<float>(Count - 1u);
	return static_cast<std::uint32_t>((std::min)(Scaled, MaxIndex));
}

/// @brief The normal-cone back-face test (NM-10): `true` when EVERY normal in the cone faces away.
///
/// A cluster carries `PackedNormalCone` (axis + `cos(halfAngle)`). The cone's widest angle toward the viewer is
/// `dot(axis, toEyeUnit) + sin(halfAngle)`; when that maximum is still negative, no triangle in the cluster
/// can face the camera and the whole cluster is rejected.
///
/// Three degenerate bands are NEVER culled, and getting that boundary wrong is a silent whole-scene
/// disappearance rather than a slow frame:
///   * `Cutoff >= 1` -- "the cone is unusable" (a collapsed / closed shell the builder refuses to describe);
///   * `Cutoff <= 0` -- the half-angle is at least 90 degrees, so the cone necessarily contains a normal that
///     faces the viewer. The `dot + sin(acos(C))` form degenerates here as well (`sin(acos(-1)) == 0`), which
///     is precisely the defect this guard encodes: without it a cluster whose builder cone spans the whole
///     sphere was rejected as soon as its axis pointed away from the eye.
///   * `Radius <= 0`-free: the caller's `ToEyeUnit` is `(eye - centre)`, so a camera AT the centre is the
///     `1e-4` fallback axis and cannot produce a NaN.
///
/// @param ToEyeUnit Unit vector from the cluster's bounds centre toward the camera.
[[nodiscard]] inline bool IsClusterBackFaceCulled(const FVec3& ConeAxis, float ConeCutoff,
	const FVec3& ToEyeUnit) noexcept
{
	if (!(ConeCutoff > 0.0f) || !(ConeCutoff < 0.9999f))
	{
		return false; // an unusable / hemisphere-spanning cone is never a proof of a back face
	}
	const float SinHalfAngle = std::sqrt((std::max)(1.0f - ConeCutoff * ConeCutoff, 0.0f));
	const FVec3 Axis = ConeAxis.Normalized();
	const float MaxFacing = Axis.Dot(ToEyeUnit) + SinHalfAngle;
	return MaxFacing < 0.0f;
}

} // namespace Maho
