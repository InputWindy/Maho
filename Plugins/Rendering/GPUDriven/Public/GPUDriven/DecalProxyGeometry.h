/// @file
/// @brief The DECAL PROXY's geometry: the twelve triangles of the `[-1, +1]^3` unit cube the deferred decal
///        vertex stage rasterises, as a HEADER-ONLY CPU value so the shipped table can be asserted.
///
/// WHY THIS IS A PUBLIC HEADER AND NOT A GLSL LITERAL. The decal pass draws an oriented box and lets
/// `CullMode::Front` select one side of it; the winding of these twelve triangles is therefore the ONE
/// property of the pass that decides whether a decal is visible at all, and it fails SILENTLY: a face wound
/// the wrong way is simply culled, and the frame shows "no decals" with no error, no validation message and
/// no missing draw call. A table that lives only inside a GLSL string cannot be asserted by a test, and the
/// defect this file was introduced to end was exactly that -- five of the six faces wound INWARD, so the two
/// faces a floor decal projects with were removed by the same cull test and 1 704 decals painted nothing.
///
/// The table is now single-sourced here:
///   * `GPUDrivenShaders.h`'s `BuildDecalVertexSource()` EMITS the GLSL `const vec3 Corners[36]` from
///     `KGPUDrivenDecalProxyCorners` (a sign-for-sign text emission -- no float formatting, no locale, and a
///     `static_assert` proves every coordinate is exactly `+/-1`), so the array a test grades IS the array
///     the GPU is handed;
///   * `Samples/Sandbox` asserts `DecalProxyOutwardArea()` is `+4.0` for all twelve triangles (a strictly
///     outward right-handed counter-clockwise winding), and that a floor decal and a vertical wall decal each
///     keep a NON-ZERO back-face footprint under `FMat4::Perspective` + a positive-height viewport.
///
/// `Math` + `<cstdint>` only: no RHI type, no service, no `.lib`. Including it adds nothing to any import
/// table.
#pragma once

#include <Math/IMath.h>

#include <cstdint>

namespace Maho
{

/// @brief Triangles in the decal proxy's cube (`Draw(36, DecalCount)` = 12 triangles x 3 vertices).
inline constexpr std::uint32_t KGPUDrivenDecalProxyTriangleCount = 12u;

/// @brief Vertices in the decal proxy's cube (the pass owns NO vertex buffer: this table IS the stream).
inline constexpr std::uint32_t KGPUDrivenDecalProxyVertexCount = KGPUDrivenDecalProxyTriangleCount * 3u;

/// @brief The twelve triangles of the unit cube, each wound strictly OUTWARD.
///
/// For every triangle `t`:
///     dot(cross(V1 - V0, V2 - V0), DecalProxyFaceCentre(t)) == +4.0
/// i.e. a right-handed counter-clockwise winding seen from OUTSIDE the cube -- the same convention Maho's
/// mesh geometry uses (`cross(P1 - P0, P2 - P0)` is the outward triangle normal, see
/// `SurfaceCache/Private/MeshCardBuilder.h`), which is what lets one `FrontFace` setting mean the same thing
/// for the decal proxy as it does for a mesh.
///
/// A face centre is therefore never needed as a table: it is recoverable from the triangle itself (the one
/// coordinate all three of its vertices share), which is what `DecalProxyFaceCentre` does -- so the outward
/// test cannot drift from the geometry it grades.
inline constexpr FVec3 KGPUDrivenDecalProxyCorners[KGPUDrivenDecalProxyVertexCount] = {
	// -X (left)
	FVec3{ -1.0f, -1.0f, -1.0f }, FVec3{ -1.0f, -1.0f, 1.0f }, FVec3{ -1.0f, 1.0f, 1.0f },
	FVec3{ -1.0f, -1.0f, -1.0f }, FVec3{ -1.0f, 1.0f, 1.0f }, FVec3{ -1.0f, 1.0f, -1.0f },
	// +X (right)
	FVec3{ 1.0f, -1.0f, 1.0f }, FVec3{ 1.0f, -1.0f, -1.0f }, FVec3{ 1.0f, 1.0f, -1.0f },
	FVec3{ 1.0f, -1.0f, 1.0f }, FVec3{ 1.0f, 1.0f, -1.0f }, FVec3{ 1.0f, 1.0f, 1.0f },
	// -Y (bottom)
	FVec3{ -1.0f, -1.0f, -1.0f }, FVec3{ 1.0f, -1.0f, -1.0f }, FVec3{ 1.0f, -1.0f, 1.0f },
	FVec3{ -1.0f, -1.0f, -1.0f }, FVec3{ 1.0f, -1.0f, 1.0f }, FVec3{ -1.0f, -1.0f, 1.0f },
	// +Y (top)
	FVec3{ -1.0f, 1.0f, 1.0f }, FVec3{ 1.0f, 1.0f, 1.0f }, FVec3{ 1.0f, 1.0f, -1.0f },
	FVec3{ -1.0f, 1.0f, 1.0f }, FVec3{ 1.0f, 1.0f, -1.0f }, FVec3{ -1.0f, 1.0f, -1.0f },
	// -Z (back)
	FVec3{ 1.0f, -1.0f, -1.0f }, FVec3{ -1.0f, -1.0f, -1.0f }, FVec3{ -1.0f, 1.0f, -1.0f },
	FVec3{ 1.0f, -1.0f, -1.0f }, FVec3{ -1.0f, 1.0f, -1.0f }, FVec3{ 1.0f, 1.0f, -1.0f },
	// +Z (front -- the decal's own projection plane, the box's local XY)
	FVec3{ -1.0f, -1.0f, 1.0f }, FVec3{ 1.0f, -1.0f, 1.0f }, FVec3{ 1.0f, 1.0f, 1.0f },
	FVec3{ -1.0f, -1.0f, 1.0f }, FVec3{ 1.0f, 1.0f, 1.0f }, FVec3{ -1.0f, 1.0f, 1.0f },
};

/// @brief The `Index`-th corner of triangle `TriangleIndex`.
[[nodiscard]] inline constexpr const FVec3& DecalProxyCorner(std::uint32_t TriangleIndex,
	std::uint32_t Index) noexcept
{
	return KGPUDrivenDecalProxyCorners[TriangleIndex * 3u + Index];
}

/// @brief The outward CENTRE of triangle `TriangleIndex`'s cube face, recovered from the triangle itself.
///
/// Exactly one coordinate is constant across a face's three vertices and equals `+/-1`, so that coordinate
/// (with the other two at `0`) IS the face centre. Recovering it instead of tabulating it means the outward
/// test below has no second table to fall out of sync with.
[[nodiscard]] inline constexpr FVec3 DecalProxyFaceCentre(std::uint32_t TriangleIndex) noexcept
{
	const FVec3& A = DecalProxyCorner(TriangleIndex, 0u);
	const FVec3& B = DecalProxyCorner(TriangleIndex, 1u);
	const FVec3& C = DecalProxyCorner(TriangleIndex, 2u);
	if (A.X == B.X && B.X == C.X)
	{
		return FVec3{ A.X, 0.0f, 0.0f };
	}
	if (A.Y == B.Y && B.Y == C.Y)
	{
		return FVec3{ 0.0f, A.Y, 0.0f };
	}
	return FVec3{ 0.0f, 0.0f, A.Z };
}

/// @brief The outward-facing area term of triangle `TriangleIndex`: `dot(cross(V1-V0, V2-V0), FaceCentre)`.
///
/// `+4.0` for an outward CCW unit-cube face, `-4.0` for an INWARD (clockwise) one. The magnitude is
/// `2 x area x distance`, so the sign is the only thing being asked about -- and the sign is the whole
/// answer, because it is also what decides which side `CullMode::Front` removes.
[[nodiscard]] inline constexpr float DecalProxyOutwardArea(std::uint32_t TriangleIndex) noexcept
{
	const FVec3& A = DecalProxyCorner(TriangleIndex, 0u);
	const FVec3& B = DecalProxyCorner(TriangleIndex, 1u);
	const FVec3& C = DecalProxyCorner(TriangleIndex, 2u);
	const FVec3  Cross = (B - A).Cross(C - A);
	return Cross.Dot(DecalProxyFaceCentre(TriangleIndex));
}

/// @brief The triangle's geometric normal (NOT normalised: the outward area term's vector half).
[[nodiscard]] inline constexpr FVec3 DecalProxyFaceNormal(std::uint32_t TriangleIndex) noexcept
{
	const FVec3& A = DecalProxyCorner(TriangleIndex, 0u);
	const FVec3& B = DecalProxyCorner(TriangleIndex, 1u);
	const FVec3& C = DecalProxyCorner(TriangleIndex, 2u);
	return (B - A).Cross(C - A);
}

} // namespace Maho