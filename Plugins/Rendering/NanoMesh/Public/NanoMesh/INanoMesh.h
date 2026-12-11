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
///
/// Wave 2 (W2-5) additions, all APPENDED to their records with a default value so every pre-existing
/// consumer keeps compiling AND keeps its exact field semantics:
///   - `FNanoCluster::PackedNormalCone` -- the 4-byte tight packing of `NormalCone` (octahedral axis
///     2 x 12 bit + 8-bit `cos(halfAngle)`), so a GPU cull kernel can consume the cone without a
///     16-byte axis+cutoff fetch (NM-19);
///   - `FNanoCluster::PageIndex` -- the streaming page the cluster lives on, so a residency check is
///     O(1) instead of a linear page scan (NM-03 / NM-05);
///   - `FNanoClusterGroup::FirstPart` / `PartCount` + `FNanoMeshGroupPart` -- the `FClusterGroupPart`
///     indirection layer: a group is a list of `(page, first cluster in that page, count)` parts, so a
///     group may legally STRADDLE a page boundary instead of forcing every page to be group-sized
///     (NM-03);
///   - `FNanoMeshPageDesc::DiskBytes` / `GpuBytes` / `QuantizationPrecision` / `NumBitsX/Y/Z` /
///     `QuantMinX/Y/Z` -- the v3 page payload is a COMPRESSED, page-local geometry block, so a page
///     record has to state both its disk footprint and its GPU footprint, and the 21-bit position
///     grid it was quantized against (NM-06 / NM-11 / NM-15 / NM-17).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief The host's single flat task system (`Engine/Core/Public/Core/Task/TaskSystem.h`).
///
/// Forward declared on purpose: `FNanoMeshBuildOptions` only STORES the pointer, so this header keeps
/// zero task-framework include weight and a CLI / cook process that has no host task system never has
/// to link one. `NanoMeshBuilder.h` (private) is the only place that includes the real header.
class FTaskSystem;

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

/// @brief The `PageIndex` of a cluster that belongs to no page (a hand-built / flat asset).
inline constexpr std::uint32_t KNanoMeshInvalidPage = 0xFFFFFFFFu;

/// @brief The `FNanoClusterGroup::FirstPart` of a group that carries no part list.
inline constexpr std::uint32_t KNanoMeshInvalidPart = 0xFFFFFFFFu;

/// @brief Lower bound on `MinClustersPerGroup` (below 2 a "group" is not a simplification unit).
inline constexpr std::uint32_t KNanoMeshMinClustersPerGroupFloor = 2u;

/// @brief Hard upper bound on `MaxClustersPerGroup` (a group is simplified as ONE private mesh, so it
///        may not grow without bound; 64 is the point where the per-group quadric working set stops
///        fitting in L2 and the win over a smaller group disappears).
inline constexpr std::uint32_t KNanoMeshMaxClustersPerGroupCeiling = 64u;

/// @brief Hard upper bound on `FNanoMeshPageDesc::PartCount` / the parts of one group.
///
/// Mirrors `NANITE_MAX_GROUP_PARTS_MASK`: a group spanning more pages than this is not a group any
/// more, it is a streaming hazard (every extra part is one more page the cut has to keep resident).
inline constexpr std::uint32_t KNanoMeshMaxGroupParts = 32u;

/// @brief Hard upper bound on the vertices of one v3 page payload (16-bit local vertex references).
inline constexpr std::uint32_t KNanoMeshMaxPageVertices = 0xFFFFu;

// ── Wave 3 (W3-4) / NM-02: the 4-wide NODE LAYER of the DAG ─────────────────────────────────────
//
// The flat cluster table says WHAT may be drawn; it says nothing about "this whole subtree is off
// screen", which is the strongest cull there is. The node layer is the missing hierarchy: an EQUAL-DEPTH
// 4-ary tree over the leaf bands (a leaf band is one simplification group, or one ungrouped cluster),
// built offline by the deterministic `BVH_SortNodes + BuildHierarchyTopDown` port in
// `Public/NanoMesh/NanoMeshHierarchy.h` (UE 5.6 `NaniteEncode.cpp:3386-3520`).
//
// Why a NODE and not another cluster record: a GPU traversal must decide "descend / stop" from ONE
// 128 B fetch, so the node carries everything that decision needs -- the node's own conservative sphere,
// the 4 child LOD spheres, the child block offset, the leaf band, and the two error bounds. It is
// `alignas(16)` and exactly 128 B so the GLSL side declares it as `vec4 x6 + uvec4 x2` with no padding
// guesswork, and it is trivially copyable so it crosses the DLL boundary as plain bytes.

/// @brief The fanout of the node layer (UE's `NANITE_MAX_BVH_NODE_FANOUT`).
inline constexpr std::uint32_t KNanoMeshMaxHierarchyFanout = 4u;

/// @brief The `FNanoHierarchyNode::ChildrenStartIndex` of a node that has no children (a leaf band).
inline constexpr std::uint32_t KNanoMeshInvalidHierarchyNode = 0xFFFFFFFFu;

// ── `KNanoMeshHierarchyNodeBytes` ────────────────────────────────────────────────────────────────
//
// The node's BYTE SIZE is `sizeof(FNanoHierarchyNode)`, so its definition sits immediately AFTER the
// struct below: a `sizeof` cannot be spelled before the type it measures, and `FNanoHierarchyNode` needs
// `FVec4` / `KNanoMeshMaxHierarchyFanout` (both declared just above). Historically this was a literal
// `128u` that the record's `static_assert` had to defend; now the record produces the number, and the
// assert at the bottom of this header still pins the 128 B std430 slice the traversal kernel declares.

/// @brief Sanity ceiling on the node count of one asset (a guard against a corrupt decoded table).
inline constexpr std::uint32_t KNanoMeshMaxHierarchyNodes = 1u << 22;

/// @brief Hard upper bound on `MaxRootPageBytes` (below it a root page cannot even hold one cluster).
/// @note 外部格式/预算: a caller-facing root-page BYTE BUDGET floor, not the layout of a structure.
inline constexpr std::uint64_t KNanoMeshMinRootPageBytes = 4096u;

/// @brief Hard upper bound on `MaxRootPageBytes` accepted from a caller (1 GiB: a root page is the
///        permanently resident part of an object, so an unbounded budget is a VRAM leak by contract).
inline constexpr std::uint64_t KNanoMeshMaxRootPageBytesCeiling = 1ull << 30;

/// @brief Bits per axis of the v3 per-page position quantization (Nanite's 21-bit ceiling).
///
/// `3 * 21 == 63 < 64`, so one position always fits in a single bit-packed run.
inline constexpr std::uint32_t KNanoMeshMaxPositionQuantizationBits = 21u;

/// @brief Semantic identity of a per-vertex attribute stream.
///
/// The ordinals MIRROR `EVertexAttributeType` (`Plugins/Rendering/Render/Public/Render/VertexFactory.h`) without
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
	/// The builder chunks every level from coarse to fine into pages of at most this many clusters. When
	/// `bAllowGroupsToSpanPages` is `false` (the default) a page never splits a simplification group, so a
	/// page may exceed the cap by at most one group's width -- `FNanoClusterGroup::FirstCluster` then
	/// describes its children as one contiguous run. When the flag is `true` the group is split into
	/// `FNanoMeshGroupPart` records and the page really is capped (NM-03).
	///
	/// A page may never hold more than `KNanoMeshMaxPageVertices` vertices: the v3 page payload addresses
	/// its page-local vertices with 16-bit references.
	std::uint32_t MaxClustersPerPage = 8;

	/// @brief Lower bound on the clusters of one simplification group (`[2, 64]`, default 8).
	///
	/// Wave 2 raises the group from `2..4` to `8..32`: a bigger group is what turns the parent level into
	/// a real simplification (2..4 members barely dedup anything, so the DAG needed ~`log_4 N` levels
	/// instead of ~`log_16 N`). A level whose cluster count is already below this floor is grouped as ONE
	/// group -- a "group" smaller than the floor is still legal, it just cannot be subdivided further.
	std::uint32_t MinClustersPerGroup = 8;

	/// @brief Upper bound on the clusters of one simplification group (`[Min, 64]`, default 32).
	std::uint32_t MaxClustersPerGroup = 32;

	/// @brief Byte budget of ONE root page (`[4096, 1 GiB]`, default 1 MiB).
	///
	/// The root page is the permanently resident part of an object, so it needs an explicit ceiling: a
	/// DAG whose coarsest level is huge would otherwise pin an unbounded amount of VRAM forever. When the
	/// top-level clusters do not fit, the builder emits SEVERAL root pages (`RootPageCount > 1`), each
	/// inside the budget -- never a single oversized one.
	std::uint64_t MaxRootPageBytes = 1ull << 20;

	/// @brief `true` when a group may be split across a page boundary (`FNanoMeshGroupPart`, NM-03).
	///
	/// Default `false`: the historical invariant "no page boundary ever splits a group" is what every
	/// existing consumer (and the `GPUDriven` page-range math) was written against, so flipping it is an
	/// explicit opt-in. When `true`, pages are chunked purely by cluster count and every group publishes
	/// `FNanoClusterGroup::FirstPart` / `PartCount` parts; a group that fits in one page still publishes
	/// exactly one part, so the two layouts agree field for field on the easy cases.
	bool bAllowGroupsToSpanPages = false;

	/// @brief Optional host task system; `nullptr` keeps the builder fully synchronous (NM-07).
	///
	/// Contract: NEVER a private thread pool. The builder only calls `ParallelFor` / `Wait` on this
	/// pointer, and only when the host has already advanced a frame (`Frame() > 0`) -- a cook process that
	/// never advanced a frame therefore falls back to the synchronous path instead of tripping the
	/// submit guard. The pointer must outlive the call; the builder stores nothing.
	FTaskSystem* TaskSystem = nullptr;

	/// @brief Optional cooperative cancellation flag; polled at every group / level boundary (NM-07).
	///
	/// On cancellation `BuildClusterHierarchy` returns `false` with the output CLEARED (never a partial
	/// DAG) and the module logs a warning, so a cancelled cook is never a silent failure.
	const std::atomic<bool>* CancellationFlag = nullptr;

	/// @brief `true` emits the 4-wide node layer (`FNanoMeshAsset::HierarchyNodes`, NM-02).
	///
	/// Default `true`: the node layer is what makes a GPU cull cost follow the SCREEN COVERAGE instead of
	/// `Instances x Clusters`, and every consumer of the asset treats an empty node table as "fall back to
	/// the flat cluster list". The build is O(`Clusters` log `Clusters`), single-threaded and deterministic
	/// (it runs AFTER the page table, on the final cluster order), so turning it off is a pure diagnostic
	/// switch -- it changes no other field of the asset.
	bool bBuildHierarchy = true;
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

// ── The 4-byte tight packing of a normal cone (NM-19 / NM-R21) ──────────────────────────────────
//
// `Axis` is octahedral-mapped to 2 x 12 bit and `Cutoff` (which lives in `[-1, 1]`) maps to 8 bit, so a
// whole cone is one `u32`: a cull kernel fetches 4 bytes instead of an axis + a scalar, and a range
// record can carry the cone without growing.
//
// Bit layout (little endian `u32`):
//   bits  0..11  octahedral U  (UNORM12 over `[-1, 1]`)
//   bits 12..23  octahedral V  (UNORM12 over `[-1, 1]`)
//   bits 24..31  `Cutoff`      (UNORM8  over `[-1, 1]`: `0` == -1, `255` == +1)
//
// `0` is a VALID encoding (axis = -X, cutoff = -1) and is deliberately not a "missing" sentinel: a cone
// with `Cutoff >= 1.0f` is the documented "unusable" case and every consumer already tests it.

/// @brief Packs the octahedral `(U, V)` pair of a unit axis into `[0, 4095]^2` (12 bit per channel).
[[nodiscard]] inline std::uint32_t NanoOctahedralEncode12(const FVec3& Axis) noexcept
{
	// Octahedral mapping (Cigolle et al. 2014): project onto the L1 sphere, then fold the lower
	// hemisphere over the upper one. `AbsSum` is `> 0` for every finite non-zero axis.
	const float AbsSum = std::fabs(Axis.X) + std::fabs(Axis.Y) + std::fabs(Axis.Z);
	if (!(AbsSum > 0.0f))
	{
		return 0u; // a zero axis is not a direction: encode the +X pole, the caller's cutoff says "unusable"
	}
	float U = Axis.X / AbsSum;
	float V = Axis.Y / AbsSum;
	if (Axis.Z < 0.0f)
	{
		const float SignU = (U >= 0.0f) ? 1.0f : -1.0f;
		const float SignV = (V >= 0.0f) ? 1.0f : -1.0f;
		const float FoldU = (1.0f - std::fabs(V)) * SignU;
		const float FoldV = (1.0f - std::fabs(U)) * SignV;
		U = FoldU;
		V = FoldV;
	}
	const auto Quantize = [](float Value) -> std::uint32_t
	{
		const float Clamped = (Value < -1.0f) ? -1.0f : ((Value > 1.0f) ? 1.0f : Value);
		const float Scaled  = (Clamped * 0.5f + 0.5f) * 4095.0f;
		return static_cast<std::uint32_t>(Scaled + 0.5f);
	};
	const std::uint32_t EncodedU = Quantize(U);
	const std::uint32_t EncodedV = Quantize(V);
	return (EncodedU & 0xFFFu) | ((EncodedV & 0xFFFu) << 12);
}

/// @brief Inverse of `NanoOctahedralEncode12` (always returns a unit-length axis, never a zero vector).
[[nodiscard]] inline FVec3 NanoOctahedralDecode12(std::uint32_t Packed) noexcept
{
	const auto Dequantize = [](std::uint32_t Value) -> float
	{
		return static_cast<float>(Value & 0xFFFu) * (2.0f / 4095.0f) - 1.0f;
	};
	const float U = Dequantize(Packed);
	const float V = Dequantize(Packed >> 12);

	// The L1 sphere is a square in `(U, V)`: inside it the axis is `(U, V, 1 - |U| - |V|)`, outside it the
	// point came from the folded hemisphere and is un-folded by pushing it back along the diagonal.
	const float Z = 1.0f - std::fabs(U) - std::fabs(V);
	const float Fold = (Z < 0.0f) ? -Z : 0.0f;
	const FVec3  Axis{ U + ((U >= 0.0f) ? -Fold : Fold), V + ((V >= 0.0f) ? -Fold : Fold), Z };
	const FVec3  Unit = Axis.Normalized();
	return (Unit.LengthSq() > 0.0f) ? Unit : FVec3{ 0.0f, 0.0f, 1.0f };
}

/// @brief Packs one cone into a `u32` (see the bit layout above).
[[nodiscard]] inline std::uint32_t NanoPackNormalCone(const FNanoNormalCone& Cone) noexcept
{
	const std::uint32_t AxisBits = NanoOctahedralEncode12(Cone.Axis);
	const float         Cutoff   = (Cone.Cutoff < -1.0f) ? -1.0f : ((Cone.Cutoff > 1.0f) ? 1.0f : Cone.Cutoff);
	const auto          Quantized = static_cast<std::uint32_t>((Cutoff * 0.5f + 0.5f) * 255.0f + 0.5f);
	return AxisBits | ((Quantized & 0xFFu) << 24);
}

/// @brief Unpacks a cone written by `NanoPackNormalCone`.
[[nodiscard]] inline FNanoNormalCone NanoUnpackNormalCone(std::uint32_t Packed) noexcept
{
	FNanoNormalCone Cone;
	Cone.Axis   = NanoOctahedralDecode12(Packed & 0x00FFFFFFu);
	Cone.Cutoff = static_cast<float>((Packed >> 24) & 0xFFu) * (2.0f / 255.0f) - 1.0f;
	return Cone;
}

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

	/// @brief The 4-byte tight packing of `NormalCone` (see `NanoPackNormalCone`).
	///
	/// Appended in Wave 2 so a GPU cull kernel can read one `u32` instead of 16 bytes of axis+cutoff. It is
	/// always exactly `NanoPackNormalCone(NormalCone)` for a builder-produced asset -- a decoder that reads
	/// a stale value is a bug, not a variant -- and `0` (the default) decodes to a valid but useless cone.
	std::uint32_t PackedNormalCone = 0;

	/// @brief The streaming page this cluster lives on (`KNanoMeshInvalidPage` for a flat asset).
	///
	/// Appended in Wave 2: `FNanoMeshPageDesc::FirstCluster..+ClusterCount` already describes the mapping,
	/// but a residency check in a hot loop must not scan the page table (NM-05 asks for O(1)).
	std::uint32_t PageIndex = KNanoMeshInvalidPage;
};

/// @brief One simplification group: the 2..N clusters that were merged into parent cluster(s).
struct FNanoClusterGroup
{
	std::uint32_t FirstCluster = 0; ///< First CHILD cluster in `FNanoMeshAsset::Clusters`.
	std::uint32_t ClusterCount = 0; ///< Number of CHILD clusters of this group.
	std::uint32_t LodLevel     = 0; ///< The LOD level of the children.

	FNanoBoundingSphere Bounds{};     ///< Joint sphere of every child vertex (`== ParentBounds`).
	float               MaxParentError = 0.0f; ///< The monotone error the children are replaced at.

	/// @brief The `FNanoMeshGroupPart` records describing WHERE the children physically live.
	///
	/// With `bAllowGroupsToSpanPages == false` (the default) every group publishes exactly ONE part, and
	/// `FNanoMeshAsset::GroupParts[FirstPart].FirstClusterInPage` is the group's page-local offset. With
	/// the flag on, a group whose children straddle a page boundary publishes one part per page, which is
	/// what makes a page legally smaller than a group (NM-03 / `FClusterGroupPart`).
	std::uint32_t FirstPart = KNanoMeshInvalidPart;
	std::uint32_t PartCount = 0;
};

/// @brief One physical slice of a group: `ClusterCount` children starting at `FirstClusterInPage` of page
///        `PageIndex` (the Maho twin of UE's `FClusterGroupPart`).
///
/// The parts of one group are emitted in ASCENDING `PageIndex` order and their `ClusterCount`s sum to
/// `FNanoClusterGroup::ClusterCount`, so a consumer can walk a group's geometry page by page without ever
/// stitching a partial cluster range.
struct FNanoMeshGroupPart
{
	std::uint32_t PageIndex          = 0;
	std::uint32_t FirstClusterInPage = 0; ///< Offset into the page's OWN cluster run (`Page.FirstCluster + X`).
	std::uint32_t ClusterCount       = 0;
	std::uint32_t Reserved           = 0; ///< Must stay 0: a version bump is what changes it.
};

// ── IEEE binary16 helpers (the packed per-child LOD errors of a hierarchy node) ─────────────────
//
// A node carries FOUR children, and each child has a `(MinLODError, MaxParentLODError)` pair. Storing the
// pairs as floats would cost 32 B per node -- a quarter of the whole record -- so they ride as binary16,
// exactly like UE's `FFloat16` packing (`NaniteEncode.cpp:971`). The encode below is the IEEE
// round-to-nearest-even conversion (NOT a truncation): a one-ULP-off error would make a GPU cut decision
// differ from the CPU twin, which is precisely the class of divergence the `memcmp` determinism test exists
// to catch.

/// @brief Encodes `Value` as IEEE binary16 bits (round-to-nearest-even, saturating to infinity).
[[nodiscard]] inline std::uint32_t NanoEncodeHalfBits(float Value) noexcept
{
	// The bit pattern is read through a union on purpose: `std::bit_cast` is C++20 and this header stays
	// C++17-clean, and a `memcpy` would need `<cstring>` for one statement.
	union
	{
		float         AsFloat;
		std::uint32_t AsBits;
	} Punner{ Value };
	const std::uint32_t Bits = Punner.AsBits;

	const std::uint32_t Sign     = (Bits >> 16) & 0x8000u;
	const std::uint32_t Exponent = (Bits >> 23) & 0xFFu;
	const std::uint32_t Mantissa = Bits & 0x7FFFFFu;

	if (Exponent == 0xFFu)
	{
		// Inf / NaN: a quiet NaN keeps a non-zero mantissa so it stays a NaN.
		return Sign | 0x7C00u | ((Mantissa != 0u) ? 0x200u : 0u);
	}

	const std::int32_t HalfExponent = static_cast<std::int32_t>(Exponent) - 127 + 15;
	if (HalfExponent >= 0x1F)
	{
		return Sign | 0x7C00u; // overflow: +-infinity
	}
	if (HalfExponent <= 0)
	{
		if (HalfExponent < -10)
		{
			return Sign; // underflow to +-zero
		}
		// Subnormal half: shift the implicit one back in and round to nearest-even.
		const std::uint32_t Sig     = Mantissa | 0x800000u;
		const std::uint32_t Shift   = static_cast<std::uint32_t>(14 - HalfExponent);
		const std::uint32_t Shifted = Sig >> Shift;
		const std::uint32_t Rem     = Sig & ((1u << Shift) - 1u);
		const std::uint32_t Half    = (1u << (Shift - 1u));
		std::uint32_t       Result  = Shifted;
		if (Rem > Half || (Rem == Half && (Shifted & 1u) != 0u))
		{
			Result += 1u;
		}
		return Sign | Result;
	}

	const std::uint32_t Rounded = Mantissa + 0x1000u; // 13 discarded bits: round at bit 12
	const std::uint32_t NewExp  = static_cast<std::uint32_t>(HalfExponent) + (Rounded >> 23);
	return Sign | (NewExp << 10) | ((Rounded >> 13) & 0x3FFu);
}

/// @brief Decodes IEEE binary16 bits produced by `NanoEncodeHalfBits`.
[[nodiscard]] inline float NanoDecodeHalfBits(std::uint32_t Half) noexcept
{
	const std::uint32_t Sign     = (Half & 0x8000u) << 16;
	const std::uint32_t Exponent = (Half >> 10) & 0x1Fu;
	const std::uint32_t Mantissa = Half & 0x3FFu;

	std::uint32_t Bits = 0u;
	if (Exponent == 0u)
	{
		if (Mantissa == 0u)
		{
			Bits = Sign;
		}
		else
		{
			// Subnormal: normalize it into a float32 normal (deterministic, no loop on the exponent).
			std::uint32_t Shift = 0u;
			std::uint32_t Value = Mantissa;
			while ((Value & 0x400u) == 0u)
			{
				Value <<= 1;
				++Shift;
			}
			Bits = Sign | ((127u - 15u - Shift + 1u) << 23) | ((Value & 0x3FFu) << 13);
		}
	}
	else if (Exponent == 0x1Fu)
	{
		Bits = Sign | 0x7F800000u | (Mantissa << 13);
	}
	else
	{
		Bits = Sign | ((Exponent - 15u + 127u) << 23) | (Mantissa << 13);
	}

	union
	{
		std::uint32_t AsBits;
		float         AsFloat;
	} Punner{ Bits };
	return Punner.AsFloat;
}

/// @brief Packs one child's `(MinLODError, MaxParentLODError)` pair into one `u32`.
///
/// Bit layout: low 16 bits = `MinLODError`, high 16 bits = `MaxParentLODError` (both binary16). This is the
/// same packing UE performs in `PackHierarchyNode` (`NaniteEncode.cpp:971`), kept identical so a kernel
/// ported from either side decodes the same node.
[[nodiscard]] inline std::uint32_t NanoPackChildLodErrors(float MinLodError, float MaxParentLodError) noexcept
{
	return (NanoEncodeHalfBits(MinLodError) & 0xFFFFu)
		| ((NanoEncodeHalfBits(MaxParentLodError) & 0xFFFFu) << 16);
}

/// @brief One node of the 4-wide, equal-depth hierarchy layer (128 B, `alignas(16)`).
///
/// Layout (the GPU declares it as `vec4 uLodBounds[4]; vec4 uBounds; uvec4 uChildren; uvec4 uPacked;`):
///   - `LODBounds[i]` -- the LOD sphere (`xyz` centre, `w` radius) of child `i`, in OBJECT space. A
///     traversal tests these to decide which children are worth descending into.
///   - `Bounds` -- the node's OWN conservative sphere, the union of every cluster below it. A node is
///     rejected when this sphere is outside a frustum plane or fully occluded, which is what prunes a
///     whole subtree in ONE fetch.
///   - `ChildrenStartIndex` / `NumChildren` -- the child block. The layout is BREADTH-FIRST, so a node's
///     children are CONTIGUOUS at `HierarchyNodes[ChildrenStartIndex .. +NumChildren)`: a kernel can loop
///     `for (i in 0..NumChildren) child = Nodes[ChildrenStartIndex + i]` with no indirection.
///   - `FirstCluster` / `ClusterCount` -- the LEAF BAND. `ClusterCount > 0` marks a leaf (its band is one
///     contiguous run of `FNanoMeshAsset::Clusters`, in page order, so a GPU can emit `ClusterCount`
///     draws without a second lookup); `0` marks an internal node.
///   - `MinLODError` / `MaxParentLODError` -- the LOD window of the subtree, the node-level twin of
///     `FNanoCluster::SelfError` / `ParentError` (the traversal's LOD cut is the same
///     `Self <= T && Parent > T` rule, applied one level higher).
///   - `PackedChildErrors[i]` -- `NanoPackChildLodErrors` of child `i` (binary16 pair), so a kernel solves
///     the per-child LOD decision without touching the child record.
struct alignas(16) FNanoHierarchyNode
{
	/// @brief Per-child LOD sphere (`xyz` centre, `w` radius), object space.
	FVec4 LODBounds[KNanoMeshMaxHierarchyFanout]{};

	/// @brief This node's own conservative sphere (`xyz` centre, `w` radius), object space.
	FVec4 Bounds{};

	/// @brief Index of the first child in `FNanoMeshAsset::HierarchyNodes` (invalid for a leaf).
	std::uint32_t ChildrenStartIndex = KNanoMeshInvalidHierarchyNode;

	/// @brief How many children this node has (`0` = leaf band).
	std::uint32_t NumChildren = 0;

	/// @brief First cluster of the leaf band (valid only when `ClusterCount > 0`).
	std::uint32_t FirstCluster = 0;

	/// @brief How many contiguous clusters the leaf band covers (`0` = internal node).
	std::uint32_t ClusterCount = 0;

	/// @brief Smallest `SelfError` in this subtree (object-space units).
	float MinLODError = 0.0f;

	/// @brief Largest `ParentError` in this subtree (object-space units).
	float MaxParentLODError = 0.0f;

	/// @brief Per child: `NanoPackChildLodErrors(MinLODError, MaxParentLODError)`.
	std::uint32_t PackedChildErrors[KNanoMeshMaxHierarchyFanout]{};

	/// @brief Must stay 0: a version bump is what changes it (a future node field reuses this space).
	std::uint32_t Reserved0 = 0;

	/// @brief Must stay 0 (see `Reserved0`).
	std::uint32_t Reserved1 = 0;

	/// @brief `true` when this node covers a contiguous cluster band instead of a child block.
	[[nodiscard]] constexpr bool IsLeaf() const noexcept { return ClusterCount > 0u; }

	/// @brief `true` when the node is structurally usable (a leaf with a band, or an internal node).
	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return (ClusterCount > 0u) ? (NumChildren == 0u)
								   : (NumChildren > 0u && ChildrenStartIndex != KNanoMeshInvalidHierarchyNode);
	}

	/// @brief The child LOD sphere of slot `Child` (`w <= 0` when the slot is unused).
	[[nodiscard]] constexpr FVec4 GetChildLodBounds(std::uint32_t Child) const noexcept
	{
		return (Child < KNanoMeshMaxHierarchyFanout) ? LODBounds[Child] : FVec4{};
	}
};

/// @brief Bytes of ONE hierarchy node: the `sizeof` of the record the GPU is handed verbatim.
///
/// This is a GPU record, not a wire format: `NanoMeshHierarchy.h`'s upload view is
/// `std::as_bytes(FNanoHierarchyNode[...])` with NO repacking, and the traversal kernel re-declares the
/// same 128 B slice as `vec4 x6 + uvec4 x2` (96 + 32). Both ends therefore read the number from here.
inline constexpr std::uint32_t KNanoMeshHierarchyNodeBytes =
	static_cast<std::uint32_t>(sizeof(FNanoHierarchyNode));

static_assert(sizeof(FNanoHierarchyNode) == 128u && KNanoMeshHierarchyNodeBytes == 128u,
	"one node is a single 128 B fetch: six vec4 (96 B) + two uvec4 (32 B), the std430 slice the kernel declares");

/// @brief One self-contained streaming page of a Cluster-LOD DAG.
///
/// Pages `[0, RootPageCount)` are **Root Pages** (the coarsest top-level clusters, permanently resident in
/// VRAM so an object NEVER pops in or leaves a hole). There is normally exactly ONE of them; a DAG whose
/// coarsest level would exceed `FNanoMeshBuildOptions::MaxRootPageBytes` is split into several, so the
/// permanently resident footprint has an explicit, caller-chosen ceiling instead of being unbounded.
/// Pages `[RootPageCount, PageCount)` are **Streaming Pages** (progressively finer clusters packed by LOD
/// descending -> spatial order), streamed on demand from disk / VFS byte ranges.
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

	/// @brief Byte size of this page's payload in a **v2** `.masset` (`IndexCount * sizeof(uint32)`).
	///
	/// Kept at exactly that meaning on purpose: the v2 page payload really is a bare `u32` index list, and
	/// every pre-existing consumer (and assertion) computes the byte size from `IndexCount`. A v3 payload
	/// is a COMPRESSED, self-contained geometry block instead, and it reports its own footprint through
	/// `DiskBytes` / `GpuBytes` below.
	std::uint64_t ByteSize     = 0;

	// ── v3 page-payload accounting (APPENDED, all default 0 == "this page has no v3 block") ──────────
	//
	// A v3 page carries its own quantized, page-local vertices PLUS the compressed indices, so it needs two
	// separate sizes: what it costs on disk (compressed bit stream) and what it costs in VRAM (the unpacked
	// vertex + reference block the GPU page pool allocates). `FNanoMeshPageDesc::ByteSize` cannot express
	// that pair, hence the two explicit fields (NM-06 asks for exactly this pair).

	/// @brief Bytes of the page's compressed payload inside a v3 `.masset` (0 when not v3-planned).
	std::uint64_t DiskBytes = 0;

	/// @brief Bytes the page occupies once installed (quantized vertices + 16-bit refs), 0 when unplanned.
	std::uint64_t GpuBytes = 0;

	/// @brief The `2^Precision` quantization scale the page's positions were snapped to (NM-15 / NM-R13).
	///
	/// `0` is the "not v3-planned" default. A real page carries the value the encoder decided from the
	/// precision heuristic (`7 - round(avg(log2(clusterExtent)))`, floor 4) AFTER any automatic downgrade,
	/// so a consumer can decode a position without re-running the heuristic.
	std::int32_t QuantizationPrecision = 0;

	/// @brief Per-axis bit widths of the page's quantized positions (each `<= 21`, NM-R13).
	std::uint32_t NumBitsX = 0;
	std::uint32_t NumBitsY = 0;
	std::uint32_t NumBitsZ = 0;

	/// @brief The integer grid origin the page's quantized positions are relative to (NM-R13).
	std::int32_t QuantMinX = 0;
	std::int32_t QuantMinY = 0;
	std::int32_t QuantMinZ = 0;

	// ── W0.3: the payload VERSION this page's bytes are written in (APPENDED, default 2) ─────────────
	//
	// A streaming consumer must know how to interpret `FileOffset` / `ByteSize` / `DiskBytes` BEFORE it
	// reads a byte, because the two payload versions mean completely different things:
	//   * `2` (the default, and what `TAssetCodec<FNanoMeshAsset>::EncodePayload` still writes): the page's
	//     payload is a bare little-endian `uint32` index list of `ByteSize` bytes, and the vertices come
	//     from the asset's GLOBAL float streams (`FirstVertex` / `VertexCount`);
	//   * `3` (what `EncodePayloadV3` writes): the payload is a COMPRESSED, SELF-CONTAINED `"NMPG"` block
	//     of `DiskBytes` bytes carrying the page's own quantized, page-local vertices AND its compressed
	//     indices, decoded by `DecodeNanoMeshPageV3` with no global vertex array involved.
	//
	// `2` is the default so every pre-existing asset keeps its exact meaning; a v2 descriptor that never
	// touches this field therefore streams through the historical path byte for byte.
	std::uint32_t PayloadVersion = 2;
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

	/// @brief The `FNanoMeshGroupPart` slices every group's children are physically split into (NM-03).
	///
	/// Sorted by `(group, ascending PageIndex)`; `FNanoClusterGroup::FirstPart` / `PartCount` index it. An
	/// asset whose groups never straddle a page still populates it (one part per group), so a consumer has
	/// exactly ONE code path. Empty is legal for a hand-built asset: a consumer must then fall back to
	/// `FNanoClusterGroup::FirstCluster` / `ClusterCount`.
	std::vector<FNanoMeshGroupPart> GroupParts;

	/// @brief The deterministic streaming page table (`Pages[0]` is the first Root Page).
	///
	/// The builder emits it, `TAssetCodec<FNanoMeshAsset>` writes it into the `.masset` header, and a
	/// streaming GPU pool consumes it: `Clusters` / `Indices` are RE-PACKED in page order, so page `p`'s
	/// cluster run and index run are both contiguous. An asset with an empty table (a hand-built one) is
	/// still legal: the codec then synthesizes one game-wide Root Page covering every cluster.
	std::vector<FNanoMeshPageDesc> Pages;

	/// @brief How many leading pages are permanently resident (`1` in the normal case).
	///
	/// `Pages[0 .. RootPageCount)` are the Root Pages; every other page is streamable. `> 1` only happens
	/// when the coarsest level does not fit `FNanoMeshBuildOptions::MaxRootPageBytes`.
	std::uint32_t RootPageCount = 0;

	/// @brief The 4-wide NODE LAYER over the cluster table (NM-02; empty when not built).
	///
	/// Breadth-first, so a node's children are contiguous at `ChildrenStartIndex`; `HierarchyNodes[0]` is
	/// the root. Every cluster of the asset is covered by EXACTLY ONE leaf band, which is what lets a GPU
	/// traversal emit a draw set that is a partition (never a double draw, never a hole). An EMPTY vector is
	/// legal -- a hand-built or legacy asset -- and a consumer must then run the flat cluster path.
	std::vector<FNanoHierarchyNode> HierarchyNodes;

	/// @brief How many leading nodes of `HierarchyNodes` are ROOTS (`0` = no hierarchy, `1` = normal).
	///
	/// `> 1` only when the coarsest level has more than `KNanoMeshMaxHierarchyFanout` leaf bands AND the
	/// builder chose to publish several roots instead of a synthetic empty root; the traversal then starts
	/// from `HierarchyNodes[0 .. HierarchyRootCount)`.
	std::uint32_t HierarchyRootCount = 0;

	/// @brief How many LEVELS the node layer has, the root level included (`0` = no hierarchy).
	std::uint32_t HierarchyDepth = 0;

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

	/// @brief `true` when `Page` is one of the permanently resident root pages.
	[[nodiscard]] bool IsRootPage(std::uint32_t Page) const noexcept
	{
		return Page < RootPageCount && Page < Pages.size() && Pages[Page].bIsRootPage != 0u;
	}

	/// @brief `true` when the asset carries a structurally usable node layer (NM-02).
	[[nodiscard]] bool HasHierarchy() const noexcept
	{
		return !HierarchyNodes.empty() && HierarchyRootCount > 0u
			&& HierarchyRootCount <= HierarchyNodes.size() && HierarchyNodes[0].IsValid();
	}

	/// @brief The `Child`-th child of `Node` (`nullptr` when the slot is out of range, so a corrupt
	///        `ChildrenStartIndex` can never read out of bounds).
	[[nodiscard]] const FNanoHierarchyNode* GetHierarchyChild(const FNanoHierarchyNode& Node,
		std::uint32_t Child) const noexcept
	{
		if (Child >= Node.NumChildren || Child >= KNanoMeshMaxHierarchyFanout
			|| Node.ChildrenStartIndex == KNanoMeshInvalidHierarchyNode)
		{
			return nullptr;
		}
		const std::size_t Index = static_cast<std::size_t>(Node.ChildrenStartIndex) + Child;
		return (Index < HierarchyNodes.size()) ? &HierarchyNodes[Index] : nullptr;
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
		GroupParts.clear();
		Pages.clear();
		HierarchyNodes.clear();
		RootPageCount = 0;
		HierarchyRootCount = 0;
		HierarchyDepth = 0;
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
	///   2. **Graph grouping (8..32)**: the level's clusters form a GRAPH -- an edge per shared vertex,
	///      weighted `NumSharedEdges * (bSiblings ? 1 : 16) + 4`, plus `BuildLocalityLinks` Morton/island
	///      locality edges -- which is partitioned into groups of `[MinClustersPerGroup,
	///      MaxClustersPerGroup]` by greedy aggregation followed by a Kernighan-Lin boundary pass. There is
	///      no METIS and no third-party library: the partitioner is `Private/GraphPartitioner.h`.
	///   3. **Attribute QEM, boundary-locked**: inside each group, every vertex that is reachable from
	///      OUTSIDE the group (or that sits on a group-boundary / attribute-discontinuity edge) is LOCKED --
	///      it can neither move nor be collapsed -- and the remaining interior edges are collapsed in Hoppe
	///      attribute-quadric cost order (`FQuadricAttr` + `FEdgeQuadric` + `VOLUME_CONSTRAINT`) until the
	///      group reaches `TargetReduction`. Group scale is normalized through a lossless exponent shift
	///      (triangle size -> ~0.25) so the error metric is dimensionally stable from millimetres to
	///      kilometres.
	///   4. **Monotone errors**: every child of a group gets the SAME `ParentBounds` and the SAME
	///      `ParentError = max(maxChildSelfError, groupError) + 1e-5`, which is strictly greater than
	///      any child `SelfError`; the clusters the group produced inherit that value as `SelfError`;
	///      every top-level cluster gets `ParentError = 1.0e30f`.
	///
	/// Groups are simplified INDEPENDENTLY and in PARALLEL on the host task system (never a private thread
	/// pool), each into a thread-private result, and then merged strictly in `(group, cluster order)`.
	/// That is why the multi-threaded build is byte-identical to the single-threaded one.
	///
	/// @param Input   The mesh streams (see `FNanoMeshBuildInput` for the validation rules).
	/// @param Options The build knobs (every value is clamped, never trusted).
	/// @param OutAsset Replaced with the cooked asset; CLEARED on failure.
	/// @return `true` on success; `false` (with `OutAsset` cleared) for an empty mesh, an out-of-range
	///         index, a non-finite position, a stream whose length does not match `Positions`, or a
	///         cancellation observed through `Options.CancellationFlag`.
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
		&& std::is_trivially_copyable_v<FNanoMeshGroupPart>
		&& std::is_trivially_copyable_v<FNanoHierarchyNode>
		&& std::is_trivially_copyable_v<FNanoMeshPageDesc>,
	"Every NanoMesh record that crosses the DLL boundary must stay trivially copyable");
static_assert(sizeof(FNanoHierarchyNode) == KNanoMeshHierarchyNodeBytes
		&& alignof(FNanoHierarchyNode) == 16u,
	"A hierarchy node IS the std430 slice the traversal kernel declares: 128 B, 16 B aligned, "
	"vec4 x6 + uvec4 x2 with no implicit padding (the GLSL re-declares it field by field)");
static_assert(offsetof(FNanoHierarchyNode, Bounds) == 64u
		&& offsetof(FNanoHierarchyNode, ChildrenStartIndex) == 80u
		&& offsetof(FNanoHierarchyNode, ClusterCount) == 92u
		&& offsetof(FNanoHierarchyNode, PackedChildErrors) == 104u,
	"The node's byte offsets are the shader's contract: a shifted field makes the traversal read another "
	"node's children");
static_assert(std::is_trivially_copyable_v<FNanoMeshBuildInput>
		&& std::is_trivially_copyable_v<FNanoMeshBuildOptions>
		&& std::is_trivially_copyable_v<FNanoAttributeStreamView>,
	"The build input / options / attribute-stream VIEW are pure value structs: a caller may pass them by value");
static_assert(static_cast<std::uint8_t>(ENanoAttributeType::Normal) == 1u
		&& static_cast<std::uint8_t>(ENanoAttributeType::Tangent) == 2u
		&& static_cast<std::uint8_t>(ENanoAttributeType::UV0) == 3u,
	"`ENanoAttributeType` mirrors the `EVertexAttributeType` ordinals a renderer maps onto locations");
static_assert(KNanoMeshMaxPositionQuantizationBits == 21u && 3u * KNanoMeshMaxPositionQuantizationBits < 64u,
	"A v3 position is one 63-bit run: 3 x 21-bit axes must fit inside a single 64-bit word");
static_assert(KNanoMeshMaxPageVertices == 0xFFFFu,
	"A v3 page addresses its page-local vertices with 16-bit references, so the cap is 65535 vertices");

} // namespace Maho