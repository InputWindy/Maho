/// @file
/// @brief CPU-side generators for the three standard static meshes (`Cube` / `Plane` / `Sphere`), in
///        the STRUCTURE-OF-ARRAYS form the renderer uploads stream by stream.
///
/// This is PROJECT-SIDE data: `Render.dll` has no built-in geometry at all. The order is frozen against
/// `Components/StandardComponents.h`'s `EBuiltinMesh`: `0 = Cube`, `1 = Plane`, `2 = Sphere`, and this
/// plugin uploads them in exactly that order during `IRenderKitService::Initialize`.
///
/// @note Every face is generated outward-counter-clockwise in model space, i.e. for each triangle
///       `(p0, p1, p2)` with vertex normal `n0`: `(p1 - p0).Cross(p2 - p0).Dot(n0) > 0`. Combined with
///       `IMath::Perspective`'s Vulkan Y flip (which mirrors screen-space winding) the pipeline must
///       use `FrontFace = Clockwise` + `CullMode = Back` to see exactly the outside of every solid.
/// @note `Tangents` is computed from the UV parameterization, so every built-in mesh is a COMPLETE
///       four-stream geometry: position (12 B), normal (12 B), tangent (16 B, `w` = handedness) and uv0
///       (8 B) can each be uploaded as their own `GpuOnly` buffer with no CPU repacking.
#pragma once

#include <Math/IMath.h>

#include <cstdint>
#include <vector>

namespace Maho::RenderKit
{

/// @brief Number of standard meshes (`Cube`, `Plane`, `Sphere`); they own the first three `MeshId`s.
inline constexpr std::uint32_t KBuiltinMeshCount = 3;

/// @brief One generated mesh in CPU memory, as four SoA vertex streams plus indices.
struct FBuiltinMeshData
{
	std::vector<FVec3>         Positions; ///< 12 B per vertex (stream 0).
	std::vector<FVec3>         Normals;   ///< 12 B per vertex (stream 1).
	std::vector<FVec4>         Tangents;  ///< 16 B per vertex, xyz + handedness `w` (stream 2).
	std::vector<FVec2>         UV0;       ///< 8 B per vertex (stream 3).
	std::vector<std::uint32_t> Indices;

	/// @brief Whether the generator produced a drawable mesh (every stream present and equal-length).
	[[nodiscard]] bool IsValid() const noexcept
	{
		return !Positions.empty() && Normals.size() == Positions.size()
			&& Tangents.size() == Positions.size() && UV0.size() == Positions.size()
			&& !Indices.empty();
	}
};

/// @brief Generates built-in mesh `BuiltinMeshIndex`.
/// @param BuiltinMeshIndex `0` = Cube (1x1x1, centre at the origin), `1` = Plane (2x2 in XZ, normal
///        `+Y`), `2` = UV sphere (radius 0.5, 16 stacks x 24 slices).
/// @return The generated mesh; empty when the index is out of range.
[[nodiscard]] FBuiltinMeshData MakeBuiltinMesh(std::uint32_t BuiltinMeshIndex);

} // namespace Maho::RenderKit