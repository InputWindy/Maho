/// @file
/// @brief Pure interface for the NANOMESH mechanism (`INanoMeshService`): a deterministic, pure-CPU
///        Cluster-LOD DAG builder plus a reference cut selector.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO RHI / ZERO Render / ZERO platform.** The header includes `<Core/Module/ServiceRegistry.h>`,
///     `<Math/IMath.h>` and the standard library -- nothing else. There is no texture handle, no
///     pipeline state, no window and no Vulkan type anywhere in the ABI, so `NanoMesh.dll` installs in
///     a CLI / server / headless process and its PE import table stays `MahoCore.dll + CRT + KERNEL32.dll`.
///   - **ZERO third-party.** No meshoptimizer / no simplification library: the builder (Morton
///     partition + boundary-locked QEM edge collapse + monotone DAG) is implemented from scratch in
///     `Private/NanoMeshBuilder.h`.
///   - **ZERO app assumption.** The header never mentions an entity, a scene, a renderer or a game mode.
///     It speaks only about triangles in, a cluster DAG out; a GPU-driven renderer (a project-side
///     concern) is what uploads `FNanoMeshAsset::Indices` into a MegaPool.
///   - **Deterministic by construction.** The same input + options always produce a byte-identical
///     asset (Morton sort, index tie-breaks, cost tie-breaks are all total orders), so a cooked asset
///     can be hashed, diffed and reproduced on another machine.
///   - **Trivially copyable values across the DLL.** Every record that crosses the module boundary is a
///     POD; the container (`FNanoMeshAsset`) is a plain value with `std::vector` storage, returned by
///     reference through the caller's own object -- no allocation of a foreign type ever crosses.
///
/// The DAG invariant (the mathematical guarantee the cut selector relies on):
///   - `SelfError` is the geometric error of the cluster's own representation (LOD 0 == `0.0f`);
///   - `ParentError` is the error at which this cluster is replaced by the cluster(s) that simplified it;
///   - every cluster satisfies `ParentError > SelfError`, and every level's error is strictly greater
///     than the maximum child error, so for ANY `Threshold >= 0` the set
///     `{ C | C.SelfError <= Threshold && C.ParentError > Threshold }` is a complete, non-overlapping
///     partition of the mesh at that error budget (a legal cut), and raising the threshold can only
///     lower the selected triangle count.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief Hard upper bound on the triangles of one cluster (the builder clamps options to it).
inline constexpr std::uint32_t KNanoMeshMaxClusterTriangles = 128;

/// @brief Hard upper bound on the vertices referenced by one cluster.
inline constexpr std::uint32_t KNanoMeshMaxClusterVertices = 128;

/// @brief Lower bound on `MaxClusterTriangles` (below it a cluster is not a simplification unit).
inline constexpr std::uint32_t KNanoMeshMinClusterTriangles = 4;

/// @brief Lower bound on `MaxClusterVertices`.
inline constexpr std::uint32_t KNanoMeshMinClusterVertices = 12;

/// @brief Upper bound on `MaxLodLevels` (the builder stops there even if the DAG has not converged).
inline constexpr std::uint32_t KNanoMeshMaxLodLevels = 16;

/// @brief The "no group / no generator" sentinel of `GroupId` / `GeneratingGroupId`.
inline constexpr std::uint32_t KNanoMeshInvalidGroup = 0xFFFFFFFFu;

/// @brief The `ParentError` of a top-level cluster: never replaced, so a cut at any budget keeps it.
inline constexpr float KNanoMeshRootParentError = 1.0e30f;

/// @brief The flat vertex / index streams a caller hands the builder (all in object space).
///
/// `Normals` and `UV0` may be EMPTY (the builder derives smooth normals / zero UVs), but when they are
/// provided they MUST match `Positions.size()` exactly -- a mismatched stream is rejected with `false`
/// instead of being silently truncated.
struct FNanoMeshBuildInput
{
	std::span<const FVec3>         Positions;
	std::span<const FVec3>         Normals;
	std::span<const FVec2>         UV0;
	std::span<const std::uint32_t> Indices;  ///< 3 per triangle, indexing `Positions`.
	std::string_view               DebugName; ///< Diagnostics only; never affects the result.
};

/// @brief The build knobs. Every field is clamped into its documented range by the builder.
struct FNanoMeshBuildOptions
{
	/// @brief Maximum triangles per LOD 0 cluster (`[4, 128]`).
	std::uint32_t MaxClusterTriangles = 64;

	/// @brief Maximum distinct vertices per cluster (`[12, 256]`, capped at `KNanoMeshMaxClusterVertices`).
	std::uint32_t MaxClusterVertices = 128;

	/// @brief Maximum number of DAG levels to build (`[1, 16]`).
	std::uint32_t MaxLodLevels = 8;

	/// @brief Target triangle reduction per group simplification (`[0.05, 0.95]`, 0.5 == halve).
	float TargetReduction = 0.5f;
};

/// @brief A bounding sphere (a center and a non-negative radius).
struct FNanoBoundingSphere
{
	FVec3 Center{};
	float Radius = 0.0f;
};

/// @brief A normal cone: `Axis` is unit length, `Cutoff` is `cos(half-angle)`.
///
/// A `Cutoff >= 1.0f` means "the cone is unusable" (degenerate / closed cluster): a consumer must then
/// never use it to reject a cluster (the honest answer for a sphere of triangles facing every way).
struct FNanoNormalCone
{
	FVec3 Axis{ 0.0f, 0.0f, 1.0f };
	float Cutoff = 1.0f;
};

/// @brief One cluster of the DAG: a triangle range in `FNanoMeshAsset::Indices`.
///
/// The range indexes `FNanoMeshAsset::Positions` / `Normals` / `UV0` DIRECTLY (`VertexOffset == 0`
/// by the global-addressing convention), so the whole `Indices` array is one contiguous GPU upload.
struct FNanoCluster
{
	std::uint32_t FirstIndex   = 0;  ///< Offset into `FNanoMeshAsset::Indices`.
	std::uint32_t IndexCount   = 0;  ///< Triangles * 3.
	std::uint32_t VertexOffset = 0;  ///< Always 0: indices are globally addressed (see above).

	std::uint32_t LodLevel = 0;

	/// @brief The group this cluster is a CHILD of (`KNanoMeshInvalidGroup` for a top-level cluster).
	std::uint32_t GroupId = KNanoMeshInvalidGroup;

	/// @brief The group that GENERATED this cluster (`KNanoMeshInvalidGroup` for LOD 0).
	std::uint32_t GeneratingGroupId = KNanoMeshInvalidGroup;

	FNanoBoundingSphere Bounds{};       ///< This cluster's own bounding sphere.
	FNanoBoundingSphere ParentBounds{}; ///< The JOINT sphere of the whole group (one sphere per group).

	float SelfError   = 0.0f;               ///< Geometric error of this cluster (LOD 0 == 0).
	float ParentError = KNanoMeshRootParentError; ///< Error of the parent representation (> SelfError).

	FNanoNormalCone NormalCone{};
};

/// @brief One simplification group: the 2..N clusters that were merged into parent cluster(s).
struct FNanoClusterGroup
{
	std::uint32_t FirstCluster = 0; ///< First CHILD cluster in `FNanoMeshAsset::Clusters`.
	std::uint32_t ClusterCount = 0; ///< Number of CHILD clusters of this group.
	std::uint32_t LodLevel     = 0; ///< The LOD level of the children.

	FNanoBoundingSphere Bounds{};     ///< Joint sphere of every child vertex (`== ParentBounds`).
	float               MaxParentError = 0.0f; ///< The monotone error the children are replaced at.
};

/// @brief The whole cooked asset: shared vertex streams + cluster-contiguous indices + the DAG tables.
struct FNanoMeshAsset
{
	std::vector<FVec3>         Positions;
	std::vector<FVec3>         Normals;
	std::vector<FVec2>         UV0;
	std::vector<std::uint32_t> Indices;  ///< Cluster after cluster: directly GPU-uploadable.

	std::vector<FNanoCluster>      Clusters;
	std::vector<FNanoClusterGroup> Groups;

	std::uint32_t LodCount = 0; ///< Number of distinct LOD levels actually built (>= 1).

	FNanoBoundingSphere TotalBounds{};

	[[nodiscard]] bool IsValid() const noexcept { return !Clusters.empty() && !Indices.empty(); }

	/// @brief Drops every stream (the service leaves no storage behind on unload).
	void Clear() noexcept
	{
		Positions.clear();
		Normals.clear();
		UV0.clear();
		Indices.clear();
		Clusters.clear();
		Groups.clear();
		LodCount   = 0;
		TotalBounds = FNanoBoundingSphere{};
	}
};

/// @brief The NanoMesh service (implemented by the anonymous `NanoMesh.dll` plugin).
class INanoMeshService
{
public:
	virtual ~INanoMeshService() = default;

	/// @brief Builds the complete Cluster-LOD DAG of one mesh.
	///
	/// The implemented behaviour (each step is asserted by the Sandbox suite):
	///   1. **Morton partition**: triangles are sorted by the Z-order code of their centroid and greedily
	///      packed into LOD 0 clusters of at most `MaxClusterTriangles` / `MaxClusterVertices`.
	///   2. **Adjacency grouping**: clusters that share vertices are packed 2..4 per group (a lone
	///      leftover joins the nearest group; a level with exactly ONE cluster becomes the root).
	///   3. **Boundary-locked QEM**: inside each group, every vertex that is reachable from OUTSIDE the
	///      group (or that sits on a group-boundary edge) is LOCKED -- it can neither move nor be
	///      collapsed -- and the remaining interior edges are collapsed in Garland-Heckbert quadric
	///      cost order until the group reaches `TargetReduction`.
	///   4. **Monotone errors**: every child of a group gets the SAME `ParentBounds` and the SAME
	///      `ParentError = max(maxChildSelfError, groupError) + 1e-5`, which is strictly greater than
	///      any child `SelfError`; the clusters the group produced inherit that value as `SelfError`;
	///      every top-level cluster gets `ParentError = 1.0e30f`.
	///
	/// @param Input   The mesh streams (see `FNanoMeshBuildInput` for the validation rules).
	/// @param Options The build knobs (every value is clamped, never trusted).
	/// @param OutAsset Replaced with the cooked asset; CLEARED on failure.
	/// @return `true` on success; `false` (with `OutAsset` cleared) for an empty mesh, an out-of-range
	///         index, a non-finite position or a stream whose length does not match `Positions`.
	virtual bool BuildClusterHierarchy(const FNanoMeshBuildInput& Input, const FNanoMeshBuildOptions& Options,
		FNanoMeshAsset& OutAsset) const = 0;

	/// @brief Selects the reference cut of the DAG for one uniform error threshold.
	///
	/// The rule is exactly `SelfError <= ErrorThreshold && ParentError > ErrorThreshold`, which is the
	/// CPU twin of the per-cluster screen-space projection test a GPU-driven renderer performs. The
	/// selected clusters form a complete, non-overlapping, gap-free view of the mesh for that budget.
	///
	/// @param Asset             A successfully built asset (an invalid one selects nothing).
	/// @param ErrorThreshold    The error budget in object-space units (`>= 0`).
	/// @param OutClusterIndices Replaced with the selected cluster indices, ascending.
	virtual void SelectCut(const FNanoMeshAsset& Asset, float ErrorThreshold,
		std::vector<std::uint32_t>& OutClusterIndices) const = 0;
};

/// @brief Anonymous cross-DLL lookup of the NanoMesh service (`nullptr` when `NanoMesh` is absent).
[[nodiscard]] inline INanoMeshService* GetNanoMesh() noexcept
{
	return GetService<INanoMeshService>();
}

static_assert(std::is_trivially_copyable_v<FNanoBoundingSphere>
		&& std::is_trivially_copyable_v<FNanoNormalCone> && std::is_trivially_copyable_v<FNanoCluster>
		&& std::is_trivially_copyable_v<FNanoClusterGroup>,
	"Every NanoMesh record that crosses the DLL boundary must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FNanoMeshBuildInput>
		&& std::is_trivially_copyable_v<FNanoMeshBuildOptions>,
	"The build input / options are pure value structs: a caller may pass them by value");

} // namespace Maho