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
///   - **Generic SoA attribute streams.** `Normals` / `UV0` are just the two historical convenience
///     streams: a caller may hand the builder ANY number of extra per-vertex float streams (`Tangent`,
///     `UV1`, `Color`, bone indices / weights, `Custom0`, ...) and the builder carries every one of them
///     through the QEM edge collapses according to its declared `ENanoInterpolationType` -- unit vectors
///     are re-normalized, tangents keep their discrete handedness, discrete ids are never averaged. The
///     semantic enum deliberately MIRRORS the `EVertexAttributeType` ordinals instead of including
///     `<Render/VertexFactory.h>`, so this header stays inside the pure-CPU boundary.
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

/// @brief Hard upper bound on the component count of one attribute stream (a float4 is the widest).
inline constexpr std::uint32_t KNanoMeshMaxAttributeComponents = 4;

/// @brief Semantic identity of a per-vertex attribute stream.
///
/// The ordinals MIRROR `EVertexAttributeType` (`Plugins/Render/Public/Render/VertexFactory.h`) without
/// pulling `<Render/VertexFactory.h>` or `<RHI/IRHI.h>` into this pure-CPU plugin: a renderer can map
/// `static_cast<EVertexAttributeType>(static_cast<std::uint8_t>(NanoType))` and then ask
/// `GetVertexAttributeLocation` for the shader location, while `NanoMesh.dll` keeps its
/// `MahoCore.dll + CRT + KERNEL32.dll` import table.
enum class ENanoAttributeType : std::uint8_t
{
	Normal      = 1, ///< 3 floats (unit vector, re-normalized on edge collapse).
	Tangent     = 2, ///< 4 floats (xyz = unit tangent, w = handedness +/-1).
	UV0         = 3, ///< 2 floats.
	UV1         = 4, ///< 2 floats.
	Color       = 5, ///< 4 floats (RGBA).
	BoneIndices = 6, ///< 4 floats or packed indices (discrete dominant on collapse).
	BoneWeights = 7, ///< 4 floats (linear + re-normalize sum on collapse).
	Custom0     = 8, ///< 1..4 floats (caller-defined).
};

/// @brief How one attribute stream is carried through a QEM edge collapse.
enum class ENanoInterpolationType : std::uint8_t
{
	Linear           = 0, ///< Component-wise lerp (UV0 / UV1 / Color / Custom0).
	NormalizedVec3   = 1, ///< Lerp xyz then normalize (Normal).
	TangentVec4      = 2, ///< Lerp xyz then normalize; keep dominant endpoint's handedness w (+/-1).
	DiscreteDominant = 3, ///< Copy from the dominant endpoint without blending (BoneIndices / ids).
};

/// @brief Non-owning view of one INPUT attribute stream: a SoA float array of
///        `VertexCount * ComponentCount` floats, vertex-major (`Data[Vertex * ComponentCount + c]`).
struct FNanoAttributeStreamView
{
	ENanoAttributeType     AttributeType     = ENanoAttributeType::UV0;
	ENanoInterpolationType InterpolationType = ENanoInterpolationType::Linear;
	std::uint32_t          ComponentCount    = 0; ///< 1..4
	std::span<const float> Data;                  ///< Exact length == VertexCount * ComponentCount.
};

/// @brief Owned OUTPUT attribute stream stored inside `FNanoMeshAsset` (same layout as the view).
struct FNanoAttributeStream
{
	ENanoAttributeType     AttributeType     = ENanoAttributeType::UV0;
	ENanoInterpolationType InterpolationType = ENanoInterpolationType::Linear;
	std::uint32_t          ComponentCount    = 0; ///< 1..4
	std::vector<float>     Data;                  ///< Exact length == VertexCount * ComponentCount.

	/// @brief Number of vertices this stream describes (`0` for a malformed stream).
	[[nodiscard]] std::size_t VertexCount() const noexcept
	{
		return (ComponentCount == 0u) ? 0u : (Data.size() / ComponentCount);
	}
};

/// @brief The flat vertex / index streams a caller hands the builder (all in object space).
///
/// `Normals` and `UV0` may be EMPTY (the builder derives smooth normals / zero UVs), but when they are
/// provided they MUST match `Positions.size()` exactly -- a mismatched stream is rejected with `false`
/// instead of being silently truncated.
///
/// `ExtraAttributes` carries every stream BEYOND the two legacy ones (`Tangent`, `UV1`, `Color`,
/// `BoneIndices`, ...). Each entry is validated before anything is written: `ComponentCount` must be in
/// `[1, 4]`, `Data.size()` must be exactly `Positions.size() * ComponentCount`, every value must be
/// finite, the type must be a known `ENanoAttributeType`, the type may appear only ONCE across
/// `ExtraAttributes` (and must not collide with a non-empty legacy `Normals` / `UV0` stream), and the
/// interpolation type must fit the width (`NormalizedVec3` needs 3+ components, `TangentVec4` exactly
/// 4). Any violation is a hard `false` -- never a silent truncation or a reordering.
struct FNanoMeshBuildInput
{
	std::span<const FVec3>         Positions;
	std::span<const FVec3>         Normals;
	std::span<const FVec2>         UV0;
	std::span<const std::uint32_t> Indices;  ///< 3 per triangle, indexing `Positions`.
	std::string_view               DebugName; ///< Diagnostics only; never affects the result.

	/// @brief Every extra per-vertex stream, carried through simplification (may be empty).
	std::span<const FNanoAttributeStreamView> ExtraAttributes;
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

	/// @brief Upper bound on the clusters of one STREAMING page (`[1, 1024]`, default 8).
	///
	/// The builder chunks every level from coarse to fine into pages of at most this many clusters, but it
	/// NEVER splits a simplification group: a group's children must stay one contiguous cluster range, or
	/// `FNanoClusterGroup::FirstCluster` could no longer describe them. A page may therefore exceed the cap
	/// by at most one group's width. The Root Page (page 0) is exempt: it always holds every top-level
	/// cluster, however many there are.
	std::uint32_t MaxClustersPerPage = 8;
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
/// The range indexes `FNanoMeshAsset::Positions` and EVERY `FNanoMeshAsset::Attributes` stream DIRECTLY
/// (`VertexOffset == 0` by the global-addressing convention): one vertex index addresses the same slot in
/// all of them, so the whole `Indices` array is one contiguous GPU upload and so is each stream.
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

/// @brief One self-contained streaming page of a Cluster-LOD DAG.
///
/// Page 0 is ALWAYS the **Root Page** (coarsest top-level clusters, permanently resident in VRAM so an
/// object NEVER pops in or leaves a hole). Pages `1..N-1` are **Streaming Pages** (progressively finer
/// clusters packed by LOD descending -> spatial order), streamed on demand from disk / VFS byte ranges.
///
/// The page table partitions the CLUSTER table (and therefore the INDEX array) into disjoint, contiguous,
/// ascending ranges: `Clusters[FirstCluster .. FirstCluster + ClusterCount)` and
/// `Indices[FirstIndex .. FirstIndex + IndexCount)`. Both ranges are contiguous BY CONSTRUCTION (the builder
/// re-packs the asset in page order), which is what makes one page a single `VFS::ReadFileRange` and one
/// `vkCmdCopyBuffer` / `UploadBuffer` window: no scatter, no per-cluster upload.
struct FNanoMeshPageDesc
{
	std::uint32_t PageIndex    = 0;
	std::uint32_t FirstCluster = 0;  ///< Offset into `FNanoMeshAsset::Clusters`
	std::uint32_t ClusterCount = 0;
	std::uint32_t FirstIndex   = 0;  ///< Offset into `FNanoMeshAsset::Indices`
	std::uint32_t IndexCount   = 0;

	/// @brief First vertex of this page's GLOBAL vertex span, and how many vertices that span covers.
	///
	/// Indices are globally addressed (`FNanoCluster::VertexOffset == 0`), so the asset's vertex streams are
	/// never repacked: this is the `[first, last]` window of `FNanoMeshAsset::Positions` the page really
	/// references, i.e. what a vertex-cache-resident renderer would have to keep hot for that page.
	std::uint32_t FirstVertex  = 0;
	std::uint32_t VertexCount  = 0;

	std::uint32_t MinLodLevel  = 0;
	std::uint32_t MaxLodLevel  = 0;
	std::uint32_t bIsRootPage  = 0;  ///< 1 for Page 0 (permanently resident), 0 for streaming pages

	/// @brief Byte offset of this page's payload inside a paged `.masset` (0 for an in-memory asset).
	std::uint64_t FileOffset   = 0;

	/// @brief Byte size of this page's payload (`IndexCount * sizeof(std::uint32_t)` for a real page).
	std::uint64_t ByteSize     = 0;
};

/// @brief The whole cooked asset: shared vertex streams + cluster-contiguous indices + the DAG tables.
///
/// `Attributes` is the FULL, uniform view of every per-vertex stream the builder produced -- always
/// including `Normal` and `UV0` (derived when the caller did not supply them) -- sorted by ascending
/// `ENanoAttributeType` so two builds of the same input are byte-identical. `Normals` / `UV0` remain as
/// mirrored legacy views of those two streams (exactly the same floats), so every pre-existing consumer
/// keeps working unchanged.
struct FNanoMeshAsset
{
	std::vector<FVec3>         Positions;
	std::vector<FVec3>         Normals; ///< MIRROR of the `ENanoAttributeType::Normal` stream.
	std::vector<FVec2>         UV0;     ///< MIRROR of the `ENanoAttributeType::UV0` stream.
	std::vector<std::uint32_t> Indices; ///< Cluster after cluster: directly GPU-uploadable.

	std::vector<FNanoAttributeStream> Attributes; ///< Ascending `ENanoAttributeType`, always has Normal + UV0.

	std::vector<FNanoCluster>      Clusters;
	std::vector<FNanoClusterGroup> Groups;

	/// @brief The deterministic streaming page table (`Pages[0]` is the Root Page).
	///
	/// The builder emits it, `TAssetCodec<FNanoMeshAsset>` writes it into the `.masset` header, and a
	/// streaming GPU pool consumes it: `Clusters` / `Indices` are RE-PACKED in page order, so page `p`'s
	/// cluster run and index run are both contiguous. An asset with an empty table (a hand-built one) is
	/// still legal: the codec then synthesizes one game-wide Root Page covering every cluster.
	std::vector<FNanoMeshPageDesc> Pages;

	/// @brief How many pages are permanently resident (`1`: the Root Page is never evicted).
	std::uint32_t RootPageCount = 0;

	std::uint32_t LodCount = 0; ///< Number of distinct LOD levels actually built (>= 1).

	FNanoBoundingSphere TotalBounds{};

	[[nodiscard]] bool IsValid() const noexcept { return !Clusters.empty() && !Indices.empty(); }

	/// @brief Finds one stream by semantic identity (`nullptr` when the asset does not carry it).
	[[nodiscard]] const FNanoAttributeStream* FindAttribute(ENanoAttributeType Type) const noexcept
	{
		for (const FNanoAttributeStream& Stream : Attributes)
		{
			if (Stream.AttributeType == Type)
			{
				return &Stream;
			}
		}
		return nullptr;
	}

	/// @brief `true` when the asset carries the stream `Type`.
	[[nodiscard]] bool HasAttribute(ENanoAttributeType Type) const noexcept
	{
		return FindAttribute(Type) != nullptr;
	}

	/// @brief Drops every stream (the service leaves no storage behind on unload).
	void Clear() noexcept
	{
		Positions.clear();
		Normals.clear();
		UV0.clear();
		Indices.clear();
		Attributes.clear();
		Clusters.clear();
		Groups.clear();
		Pages.clear();
		RootPageCount = 0;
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
		&& std::is_trivially_copyable_v<FNanoClusterGroup>
		&& std::is_trivially_copyable_v<FNanoMeshPageDesc>,
	"Every NanoMesh record that crosses the DLL boundary must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FNanoMeshBuildInput>
		&& std::is_trivially_copyable_v<FNanoMeshBuildOptions>
		&& std::is_trivially_copyable_v<FNanoAttributeStreamView>,
	"The build input / options / attribute-stream VIEW are pure value structs: a caller may pass them by value");
static_assert(static_cast<std::uint8_t>(ENanoAttributeType::Normal) == 1u
		&& static_cast<std::uint8_t>(ENanoAttributeType::Tangent) == 2u
		&& static_cast<std::uint8_t>(ENanoAttributeType::UV0) == 3u,
	"`ENanoAttributeType` mirrors the `EVertexAttributeType` ordinals a renderer maps onto locations");

} // namespace Maho