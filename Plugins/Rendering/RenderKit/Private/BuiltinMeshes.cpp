/// @file
/// @brief CPU-side generators for the three standard static meshes (`Cube`, `Plane`, `Sphere`).
///
/// Every generator emits four SoA streams (position / normal / tangent+handedness / uv0) plus a 32-bit
/// index list, with outward-counter-clockwise winding and its tangents derived from the same UV
/// parameterization it writes -- so an uploader never has to repair a missing stream.

#include "BuiltinMeshes.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Maho::RenderKit
{

namespace
{

/// @brief `cos` / `sin` at `Pi` fractions, kept local so this file needs no global constant names.
constexpr float KPi = 3.14159265358979323846f;

/// @brief Appends one quad (`P0`, `P1`, `P2`, `P3`, CCW seen from OUTSIDE) as two triangles.
void AppendQuad(FBuiltinMeshData& Mesh, std::uint32_t Base)
{
	Mesh.Indices.push_back(Base + 0);
	Mesh.Indices.push_back(Base + 1);
	Mesh.Indices.push_back(Base + 2);
	Mesh.Indices.push_back(Base + 0);
	Mesh.Indices.push_back(Base + 2);
	Mesh.Indices.push_back(Base + 3);
}

/// @brief Appends the four corners of an outward face built from two orthonormal axes.
///
/// Contract: `Cross(U, V) == Normal`, so walking `(-U-V) -> (+U-V) -> (+U+V) -> (-U+V)` is
/// counter-clockwise when the face is seen from OUTSIDE along `+Normal`. The tangent is `U` with
/// handedness `+1`, because `Cross(Normal, U) == V` for a right-handed orthonormal basis.
///
/// A1: the stored tangent is `normalize(U)`, NOT `U`. The axes handed in are HALF-EXTENT vectors (the cube
/// passes `Y * 0.5`), so writing `U` itself produced a `(0, 0.5, 0)` tangent on every cube face: not unit
/// length, and therefore `Cross(T, B) != N` for `B = Cross(N, T)` -- a normal map applied to a cube would
/// have had its perturbation scaled by the face's half extent. glTF / UE both require a UNIT tangent
/// (`FVector::Normalize` on the vertex factory's tangent basis), and `ValidateBuiltinMesh` now rejects
/// anything else instead of leaving it to the shader to repair.
void AppendFace(FBuiltinMeshData& Mesh, const FVec3& Centre, const FVec3& U, const FVec3& V,
	const FVec3& Normal)
{
	const std::uint32_t Base = static_cast<std::uint32_t>(Mesh.Positions.size());
	const std::array<FVec3, 4> Corners{ {
		Centre - U - V,
		Centre + U - V,
		Centre + U + V,
		Centre - U + V,
	} };
	const std::array<FVec2, 4> Uvs{ {
		FVec2{ 0.0f, 0.0f },
		FVec2{ 1.0f, 0.0f },
		FVec2{ 1.0f, 1.0f },
		FVec2{ 0.0f, 1.0f },
	} };

	const FVec3 Tangent = (U.LengthSq() > 0.0f) ? U.Normalized() : FVec3{ 1.0f, 0.0f, 0.0f };
	for (std::size_t Corner = 0; Corner < Corners.size(); ++Corner)
	{
		Mesh.Positions.push_back(Corners[Corner]);
		Mesh.Normals.push_back(Normal);
		Mesh.Tangents.push_back(FVec4{ Tangent, 1.0f });
		Mesh.UV0.push_back(Uvs[Corner]);
	}
	AppendQuad(Mesh, Base);
}

/// @brief A unit cube centred at the origin: six independent faces (24 vertices, hard normals).
[[nodiscard]] FBuiltinMeshData MakeCube()
{
	FBuiltinMeshData Mesh;
	Mesh.Positions.reserve(24);
	Mesh.Normals.reserve(24);
	Mesh.Tangents.reserve(24);
	Mesh.UV0.reserve(24);
	Mesh.Indices.reserve(36);

	constexpr float KHalf = 0.5f;
	const FVec3 X{ 1.0f, 0.0f, 0.0f };
	const FVec3 Y{ 0.0f, 1.0f, 0.0f };
	const FVec3 Z{ 0.0f, 0.0f, 1.0f };

	// U x V == the face normal in every row (right-handed), so `AppendFace` keeps the winding outward.
	AppendFace(Mesh, X * KHalf, Y * KHalf, Z * KHalf, X);   // +X
	AppendFace(Mesh, X * -KHalf, Z * KHalf, Y * KHalf, X * -1.0f); // -X
	AppendFace(Mesh, Y * KHalf, Z * KHalf, X * KHalf, Y);   // +Y
	AppendFace(Mesh, Y * -KHalf, X * KHalf, Z * KHalf, Y * -1.0f); // -Y
	AppendFace(Mesh, Z * KHalf, X * KHalf, Y * KHalf, Z);   // +Z
	AppendFace(Mesh, Z * -KHalf, Y * KHalf, X * KHalf, Z * -1.0f); // -Z
	return Mesh;
}

/// @brief A 2x2 plane in the XZ plane, normal `+Y` (the ground every demo draws first).
///
/// A1: `Y` used to be written `{1, 0, 0}` -- the SAME vector as `X`. The face's contract is
/// `Cross(U, V) == Normal` with `U = Z, V = X`, i.e. `Cross(+Z, +X) == +Y`, so the literal typo made the
/// plane's NORMAL point along `+X` while its winding stayed the `+Y` one: a ground plane lit as a wall,
/// and the first mesh every demo draws is that one. The three components are now spelled out and
/// `ValidateBuiltinMesh` below re-derives `Cross(U, V) == Normal` from the emitted stream itself, so a
/// repeated typo fails the upload instead of shading wrong.
[[nodiscard]] FBuiltinMeshData MakePlane()
{
	FBuiltinMeshData Mesh;
	Mesh.Positions.reserve(4);
	Mesh.Normals.reserve(4);
	Mesh.Tangents.reserve(4);
	Mesh.UV0.reserve(4);
	Mesh.Indices.reserve(6);

	const FVec3 X{ 1.0f, 0.0f, 0.0f };
	const FVec3 Y{ 0.0f, 1.0f, 0.0f };
	const FVec3 Z{ 0.0f, 0.0f, 1.0f };
	AppendFace(Mesh, FVec3{ 0.0f, 0.0f, 0.0f }, Z, X, Y);
	return Mesh;
}

/// @brief A UV sphere: radius 0.5, 16 stacks x 24 slices, duplicated seam, outward winding.
[[nodiscard]] FBuiltinMeshData MakeSphere()
{
	constexpr std::uint32_t KStacks = 16;
	constexpr std::uint32_t KSlices = 24;
	constexpr float         KRadius = 0.5f;

	FBuiltinMeshData Mesh;
	const std::uint32_t VertexCount = (KStacks + 1) * (KSlices + 1);
	Mesh.Positions.reserve(VertexCount);
	Mesh.Normals.reserve(VertexCount);
	Mesh.Tangents.reserve(VertexCount);
	Mesh.UV0.reserve(VertexCount);

	for (std::uint32_t Stack = 0; Stack <= KStacks; ++Stack)
	{
		const float V     = static_cast<float>(Stack) / static_cast<float>(KStacks);
		const float Phi   = KPi * V;           // 0 at +Y, pi at -Y
		// A1: a pole is ONE point, so its ring radius is EXACTLY zero. `std::sin(KPi)` is `-8.7e-8`, not
		// `0`, so the previous code emitted the two pole rings as microscopic circles whose sliver
		// triangles had an orientation decided by the sign of that float residue -- enough to fail an
		// outward-winding check (and to hand a tangent-space shader a normal ring that is not a point).
		const bool  bPole = (Stack == 0u) || (Stack == KStacks);
		const float SinPhi = bPole ? 0.0f : std::sin(Phi);
		const float CosPhi = std::cos(Phi);

		for (std::uint32_t Slice = 0; Slice <= KSlices; ++Slice)
		{
			const float U     = static_cast<float>(Slice) / static_cast<float>(KSlices);
			const float Theta = 2.0f * KPi * U;

			const FVec3 Normal{ SinPhi * std::cos(Theta), CosPhi, SinPhi * std::sin(Theta) };
			// d(position)/d(theta), normalized: the +U direction of this parameterization.
			const FVec3 Tangent{ -std::sin(Theta), 0.0f, std::cos(Theta) };

			Mesh.Positions.push_back(Normal * KRadius);
			Mesh.Normals.push_back(Normal);
			Mesh.Tangents.push_back(FVec4{ Tangent, 1.0f });
			Mesh.UV0.push_back(FVec2{ U, 1.0f - V });
		}
	}

	Mesh.Indices.reserve(KStacks * KSlices * 6u);
	for (std::uint32_t Stack = 0; Stack < KStacks; ++Stack)
	{
		for (std::uint32_t Slice = 0; Slice < KSlices; ++Slice)
		{
			const std::uint32_t A = Stack * (KSlices + 1u) + Slice;
			const std::uint32_t B = A + 1u;
			const std::uint32_t C = A + (KSlices + 1u);
			const std::uint32_t D = C + 1u;

			// (A, B, D) and (A, D, C) are outward: increasing theta (+Z at theta == 0) crossed with
			// increasing phi (downward, -Y at the equator) yields +X, the outward normal there.
			Mesh.Indices.push_back(A);
			Mesh.Indices.push_back(B);
			Mesh.Indices.push_back(D);
			Mesh.Indices.push_back(A);
			Mesh.Indices.push_back(D);
			Mesh.Indices.push_back(C);
		}
	}
	return Mesh;
}

} // namespace

FBuiltinMeshData MakeBuiltinMesh(std::uint32_t BuiltinMeshIndex)
{
	switch (BuiltinMeshIndex)
	{
	case 0: return MakeCube();
	case 1: return MakePlane();
	case 2: return MakeSphere();
	default: return FBuiltinMeshData{};
	}
}

bool ValidateBuiltinMesh(const FBuiltinMeshData& Mesh, std::size_t& OutBadTriangle,
	std::size_t& OutBadVertex) noexcept
{
	OutBadTriangle = static_cast<std::size_t>(-1);
	OutBadVertex   = static_cast<std::size_t>(-1);
	if (!Mesh.IsValid() || (Mesh.Indices.size() % 3u) != 0u)
	{
		return false;
	}

	// ── (1) the tangent frame: `Cross(T, B) == N` with `B = Cross(N, T) * Tangent.w` ────────────────
	//
	// The vertex stage consumes exactly this basis (`SceneRenderer` builds `B` the same way), so a
	// generator that emitted `w == -1` while deriving `T` from `+U` would flip every normal map's green
	// channel with no other symptom. `1e-3` is a float-precision bound, not a tolerance on the geometry.
	constexpr float KFrameEpsilon = 1.0e-3f;
	for (std::size_t Vertex = 0; Vertex < Mesh.Positions.size(); ++Vertex)
	{
		const FVec3& N = Mesh.Normals[Vertex];
		const FVec4& T = Mesh.Tangents[Vertex];
		const FVec3  Tangent{ T.X, T.Y, T.Z };
		if (!(std::fabs(N.LengthSq() - 1.0f) <= KFrameEpsilon)
			|| !(std::fabs(Tangent.LengthSq() - 1.0f) <= KFrameEpsilon)
			|| !(std::fabs(N.Dot(Tangent)) <= KFrameEpsilon))
		{
			OutBadVertex = Vertex;
			return false;
		}
		const FVec3 Bitangent = N.Cross(Tangent) * T.W;
		const FVec3 Rebuilt   = Tangent.Cross(Bitangent);
		if (!(std::fabs(Rebuilt.X - N.X) <= KFrameEpsilon)
			|| !(std::fabs(Rebuilt.Y - N.Y) <= KFrameEpsilon)
			|| !(std::fabs(Rebuilt.Z - N.Z) <= KFrameEpsilon))
		{
			OutBadVertex = Vertex;
			return false;
		}
	}

	// ── (2) the winding: `(p1 - p0) x (p2 - p0)` must point ALONG the vertex normal ────────────────
	//
	// The UV sphere's two pole rows emit zero-area triangles (all of their vertices collapse onto the
	// pole), and a zero-area triangle has no orientation to test. They are therefore required only to be
	// non-INVERTED (`dot >= 0`), while every triangle with a real angle must be strictly outward
	// (`sin(angle) > 1e-6`). Anything else is a generator bug, not a tolerance question.
	constexpr float KDegenerateSine = 1.0e-6f;
	for (std::size_t Triangle = 0; Triangle + 2u < Mesh.Indices.size(); Triangle += 3u)
	{
		const std::uint32_t I0 = Mesh.Indices[Triangle + 0u];
		const std::uint32_t I1 = Mesh.Indices[Triangle + 1u];
		const std::uint32_t I2 = Mesh.Indices[Triangle + 2u];
		if (I0 >= Mesh.Positions.size() || I1 >= Mesh.Positions.size()
			|| I2 >= Mesh.Positions.size())
		{
			OutBadTriangle = Triangle / 3u;
			return false;
		}
		const FVec3& P0 = Mesh.Positions[I0];
		const FVec3  Edge1 = Mesh.Positions[I1] - P0;
		const FVec3  Edge2 = Mesh.Positions[I2] - P0;
		const FVec3  Cross = Edge1.Cross(Edge2);
		const float  Dot   = Cross.Dot(Mesh.Normals[I0]);
		const float  Scale = Edge1.Length() * Edge2.Length();
		const float  Sine  = (Scale > 0.0f) ? (Cross.Length() / Scale) : 0.0f;
		if (Sine > KDegenerateSine)
		{
			if (!(Dot > 0.0f))
			{
				OutBadTriangle = Triangle / 3u;
				return false;
			}
		}
		else if (!(Dot >= 0.0f))
		{
			OutBadTriangle = Triangle / 3u;
			return false;
		}
	}
	return true;
}

} // namespace Maho::RenderKit