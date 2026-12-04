/// @file
/// @brief Private plumbing shared by the `PCGGeom` translation units: the module class declaration and
///        the small, dependency-free helpers every builder uses.
///
/// Nothing here is exported (the DLL's only public surface is `PCGGeom/IPCGGeom.h`) and nothing here
/// allocates a GPU type: this header exists so that the primitives / extrusion / skinning sources can
/// agree on one mesh-appending convention, one noise function and one affine inverse.
#pragma once

#include <Core/Module/Module.h>
#include <Math/IMath.h>
#include <PCGGeom/IPCGGeom.h>

#include <cstdint>
#include <vector>

namespace Maho::PCGGeom::Detail
{

/// @brief Two profile/corner normals closer than this (`cos(30 deg)`) smooth into one shared vertex.
inline constexpr float KSmoothAngleCosine = 0.86602540f;

/// @brief `true` when all three components are finite (no NaN / inf reached the builder).
[[nodiscard]] bool IsFinite3(const FVec3& Value) noexcept;

/// @brief Returns `Value` normalized, or `Fallback` when it is (near-)zero or non-finite.
[[nodiscard]] FVec3 SafeUnit(const FVec3& Value,
	const FVec3& Fallback = FVec3{ 0.0f, 1.0f, 0.0f }) noexcept;

/// @brief Builds any orthonormal pair `(OutU, OutV)` with `OutU x OutV == Axis` (a stable frame).
void BuildBasis(const FVec3& Axis, FVec3& OutU, FVec3& OutV) noexcept;

/// @brief Appends one vertex (position + normal + UV) and returns its index.
[[nodiscard]] std::uint32_t AppendVertex(FPCGMeshData& Mesh, const FVec3& Position,
	const FVec3& Normal, const FVec2& UV);

/// @brief Appends one triangle (dropped when any index repeats, which is never a real triangle).
void AppendTriangle(FPCGMeshData& Mesh, std::uint32_t A, std::uint32_t B, std::uint32_t C);

/// @brief Appends the quad `A-B-C-D` as the triangles `(A, B, C)` and `(A, C, D)`.
void AppendQuad(FPCGMeshData& Mesh, std::uint32_t A, std::uint32_t B, std::uint32_t C,
	std::uint32_t D);

/// @brief Area-weighted smooth vertex normals (degenerate vertices fall back to `+Y`).
void RecomputeSmoothNormals(FPCGMeshData& Mesh);

/// @brief Mikk-style tangents from the UV gradient: orthogonal to the normal, unit, `w` = handedness.
void ComputeTangentsFromUV(FPCGMeshData& Mesh);

/// @brief Fills the attribute streams a builder left absent, then computes the tangents.
void FinalizeMesh(FPCGMeshData& Mesh);

/// @brief The 32-bit lattice hash behind the value noise (deterministic across every platform).
[[nodiscard]] std::uint32_t HashLattice(std::int32_t X, std::int32_t Y, std::int32_t Z,
	std::uint32_t Seed) noexcept;

/// @brief A smooth 3D value noise sample in `[-1, 1]` (quintic fade, no table, no state).
[[nodiscard]] float ValueNoise(const FVec3& P, std::uint32_t Seed) noexcept;

/// @brief `Octaves` of `ValueNoise` at doubling frequency, normalized back into `[-1, 1]`.
[[nodiscard]] float FractalNoise(const FVec3& P, std::uint32_t Seed, int Octaves) noexcept;

/// @brief The inverse of an affine matrix (rotation + translation + scale), identity when singular.
[[nodiscard]] FMat4 InverseAffine(const FMat4& Matrix) noexcept;

} // namespace Maho::PCGGeom::Detail

namespace Maho::PCGGeom
{

/// @brief The anonymous `PCGGeom` module: `IModule` lifecycle plus the whole `IPCGGeomService`.
///
/// The service is pure value plumbing (no cache, no table, no lock), so it installs FIRST in any batch
/// and answers from any thread.
class FPCGGeomService final
	: public Maho::IModule
	, public Maho::IPCGGeomService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── primitives ────────────────────────────────────────────────────────────────────────────
	FPCGMeshData MakeBox(float Width, float Height, float Depth,
		EPCGPivotType Pivot = EPCGPivotType::Center) const override;
	FPCGMeshData MakeBeveledBox(float Width, float Height, float Depth,
		float BevelRadius = 0.02f, EPCGPivotType Pivot = EPCGPivotType::Center) const override;
	FPCGMeshData MakeCylinder(float RadiusTop, float RadiusBottom, float Height,
		std::uint32_t RadialSegments = 16, bool bOpenEnded = false,
		EPCGPivotType Pivot = EPCGPivotType::Center,
		EPCGAxisType Axis = EPCGAxisType::Y) const override;
	FPCGMeshData MakeSphere(float Radius, std::uint32_t WidthSegments = 16,
		std::uint32_t HeightSegments = 12) const override;
	FPCGMeshData MakeTube(std::span<const FVec3> ControlPoints, float Radius,
		std::uint32_t RadialSegments = 8, bool bClosed = false, float Tension = 0.5f) const override;
	FPCGMeshData MakeStrut(const FVec3& From, const FVec3& To, float Radius,
		std::uint32_t RadialSegments = 6, bool bCapped = true) const override;
	FPCGMeshData MakeLathe(std::span<const FPCGLathePoint> Profile, std::uint32_t RadialSegments = 16,
		float EdgeWearStrength = 0.0f) const override;
	FPCGMeshData MakeExtrudedPolygon(const FPCGExtrudeDesc& Desc) const override;

	// ── attribute maths / weathering / batching ───────────────────────────────────────────────
	void TransformMesh(FPCGMeshData& Mesh, const FPCGTransform& Transform) const override;
	void ComputeNormalsAndTangents(FPCGMeshData& Mesh, bool bRecomputeNormals = false) const override;
	void ApplyVertexWeathering(FPCGMeshData& Mesh, const FPCGWeatheringDesc& Desc) const override;
	FPCGMeshData MergeMeshes(std::span<const FPCGMeshData> Meshes) const override;
	float SampleValueNoise3D(const FVec3& P) const noexcept override;

	// ── rigs / IK / skin matrices ─────────────────────────────────────────────────────────────
	FPCGRigData BuildSkinnedRig(std::span<const FPCGBoneDef> Bones,
		std::span<const FPCGSkinnedPart> Parts) const override;
	FPCGTwoBoneIKResult SolveTwoBoneIK(float LocalX, float LocalY, float LocalZ, float SideSign,
		float HipOffset, float UpperLen, float LowerLen) const noexcept override;
	void ComputeSkinMatrices(std::span<const FPCGBoneDef> Bones,
		std::span<const FVec3> LocalRotationsEuler,
		std::vector<FMat4>& OutSkinMatrices) const override;

	// ── natural / fantasy generators (M4-A) ──────────────────────────────────────────────────
	FPCGMeshData MakeTree(const FPCGTreeDesc& Desc) const override;
	FPCGMeshData MakeRock(const FPCGRockDesc& Desc) const override;
	FPCGMeshData MakeFantasyArch(const FPCGArchDesc& Desc) const override;
	FPCGMeshData MakeFantasyTower(const FPCGTowerDesc& Desc) const override;

private:
	/// @brief Revolves a profile (already expanded to per-face normals) -- the body of `MakeLathe`.
	[[nodiscard]] static FPCGMeshData BuildLathe(std::span<const FPCGLathePoint> Profile,
		std::uint32_t RadialSegments, float EdgeWearStrength);

	/// @brief Rotates a `+Y`-aligned mesh onto `Axis`, preserving the outward winding.
	static void RotateOntoAxis(FPCGMeshData& Mesh, EPCGAxisType Axis);
};

} // namespace Maho::PCGGeom