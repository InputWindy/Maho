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

	for (std::size_t Corner = 0; Corner < Corners.size(); ++Corner)
	{
		Mesh.Positions.push_back(Corners[Corner]);
		Mesh.Normals.push_back(Normal);
		Mesh.Tangents.push_back(FVec4{ U, 1.0f });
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
[[nodiscard]] FBuiltinMeshData MakePlane()
{
	FBuiltinMeshData Mesh;
	Mesh.Positions.reserve(4);
	Mesh.Normals.reserve(4);
	Mesh.Tangents.reserve(4);
	Mesh.UV0.reserve(4);
	Mesh.Indices.reserve(6);

	const FVec3 X{ 1.0f, 0.0f, 0.0f };
	const FVec3 Y{ 1.0f, 0.0f, 0.0f };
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
		const float SinPhi = std::sin(Phi);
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

} // namespace Maho::RenderKit