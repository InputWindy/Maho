/// @file
/// @brief The deterministic pure-CPU Cluster-LOD DAG builder behind `INanoMeshService`.
///
/// Pipeline (each stage is a total order, so two runs on the same input are byte-identical):
///   1. **Morton partition** -- every triangle is keyed by the 30-bit Z-order code of its centroid and
///      sorted by `(code, triangleIndex)`; consecutive triangles are packed into LOD 0 clusters until
///      `MaxClusterTriangles` or `MaxClusterVertices` would be exceeded.
///   2. **Graph grouping (8..32)** -- the level's clusters become a GRAPH: one edge per pair that shares a
///      vertex, weighted `NumSharedEdges * (bSiblings ? 1 : 16) + 4` (the UE sibling bonus, so clusters that
///      already came out of the same group stay together), plus the purely geometric `BuildLocalityLinks`
///      fallback adjacency. `NanoMeshGraph::PartitionGraph` then partitions it into groups of
///      `[MinClustersPerGroup, MaxClustersPerGroup]` by greedy aggregation followed by Kernighan-Lin
///      boundary moves. There is NO METIS and no third-party library anywhere in the path.
///   3. **Attribute QEM, boundary-locked** -- inside each group, every vertex reachable from OUTSIDE the group
///      (or sitting on a group-boundary / attribute-discontinuity edge) is LOCKED: it can neither move nor be
///      collapsed. The remaining interior edges are collapsed in Hoppe attribute-quadric cost order
///      (`FQuadricAttr` + `FEdgeQuadric` + `VOLUME_CONSTRAINT`) until the group reaches `TargetReduction`.
///      Group scale is normalized through a LOSSLESS exponent shift (triangle size -> ~0.25) so the error
///      metric is dimensionally stable from millimetres to kilometres.
///   4. **Monotone errors** -- all children of a group share one `ParentBounds` and one
///      `ParentError = max(maxChildSelfError, groupError) + 1e-5`, which is strictly greater than any child
///      `SelfError`; the clusters the group produced inherit that value as `SelfError`; every top-level
///      cluster carries `ParentError = 1e30`.
///
/// Why the boundary lock is the whole correctness argument: groups are simplified INDEPENDENTLY, so the only
/// way two neighbouring groups can disagree about the seam between them is if either one moves, removes or
/// re-creates a seam vertex. Locking does exactly the opposite -- a seam vertex keeps its global index AND its
/// exact float coordinates -- while a free interior vertex is never referenced by any other group. Hence
/// `Zero T-junctions / cracks`, by construction rather than by tolerance.
///
/// Why attributes survive simplification (the multi-stream contract): every stream -- the two legacy ones
/// (`Normal`, `UV0`) and every `ExtraAttributes` entry -- enters the COLLAPSE COST through
/// `NanoMeshQuadric::FQuadricAttr` (one linear gradient per component, weight from the UE
/// `Cluster.cpp:484-537` table), so a UV-dense surface or a material seam is EXPENSIVE to collapse instead of
/// being invisible to the cost function. The attributes at the new position are then SOLVED by the quadric
/// (`CalcAttributesAndEvaluate`), which is what keeps a seam's UV value instead of blending across it. A
/// stream whose weight is `0` (bone indices, bone weights, or anything the caller declared
/// `DiscreteDominant`) is copied wholesale from the dominant endpoint, so an id that was `3.0f` stays exactly
/// `3.0f`. `NormalizedVec3` / `TangentVec4` streams are re-normalized afterwards, and a tangent keeps the
/// dominant endpoint's handedness (averaging `+1` and `-1` would yield a meaningless `0`).
///
/// # Determinism under parallelism (NM-07)
///
/// Groups are simplified on the host `FTaskSystem` (NEVER a private thread pool), each into a
/// THREAD-PRIVATE `FGroupResult`, and the results are merged strictly in `(group index, cluster order)` on the
/// calling thread. Nothing a worker produces can reach another worker's output, and no shared counter decides
/// an index, so an 8-thread build is byte-identical to a single-threaded one -- which is exactly what the
/// Sandbox suite asserts with a `memcmp`. A process with no task system (or one that has not advanced a frame)
/// takes the same code path serially.
///
/// No hash map is on the hot path any more: the per-level vertex->cluster table is a counting-sort CSR, the
/// edge tables are sorted `u64` runs, and the group adjacency is a CSR built from a sorted edge list.
#pragma once

#include <NanoMesh/INanoMesh.h>
#include <NanoMesh/NanoMeshHierarchy.h>

#include <Core/Task/TaskSystem.h>

#include "GraphPartitioner.h"
#include "NanoMeshEncoder.h"
#include "QuadricAttr.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace Maho
{
namespace NanoMeshBuilder
{

// ── tuning constants ─────────────────────────────────────────────────────────────────────────────

/// @brief Bits per axis of the Morton code (10 == 1024 buckets per axis, 30 significant bits).
inline constexpr int KMortonBits = 10;

/// @brief Buckets per axis minus one, as a float scale (1023).
inline constexpr float KMortonScale = 1023.0f;

/// @brief The strict epsilon added to every level's error (see the file header).
inline constexpr float KMonotonicStep = 1.0e-5f;

/// @brief The smallest triangle area a collapse may leave behind.
inline constexpr float KCollapseAreaEpsilon = 1.0e-12f;

/// @brief A collapse may not turn a triangle inside out (`dot(oldNormal, newNormal) > 0`).
inline constexpr float KCollapseFlipDot = 0.0f;

/// @brief Hard cap on the candidate-queue rebuilds of one group (lazy invalidation bound).
inline constexpr int KMaxCollapsePasses = 64;

/// @brief A group never simplifies below this many triangles (a cluster needs real geometry).
inline constexpr std::uint32_t KMinGroupTriangles = 4;

/// @brief Hard cap on `FNanoMeshBuildOptions::MaxClustersPerPage` (the builder clamps the option to it).
inline constexpr std::uint32_t KMaxClustersPerPage = 1024;

/// @brief The sentinel used by the local index tables (never a real index).
inline constexpr std::uint32_t KInvalidIndex = 0xFFFFFFFFu;

/// @brief The bit that tags a `FGroupResult::Tris` entry as "this group's own new vertex".
///
/// A global vertex index is always `< 2^31` (the builder rejects anything larger), so one bit is enough to
/// tell "reuse asset slot N" from "use this group's new slot N" WITHOUT a second array or a hash lookup.
inline constexpr std::uint32_t KNewVertexTag = 0x80000000u;

/// @brief The target triangle size the group geometry is normalized to (`Cluster.cpp:469`: 0.25).
inline constexpr float KDesiredTriangleSize = 0.25f;

/// @brief The edge-constraint weight of a group-border edge (`MeshSimplify.cpp:162-176` halves it to avoid
///        counting the same seam twice; a border edge is only visited once, so the halving is what makes it
///        comparable to a seam edge that IS visited from both sides).
inline constexpr float KBorderEdgeWeight = 0.5f;

/// @brief The edge-constraint weight of ONE side of an attribute-discontinuity (UV-mirrored) edge.
inline constexpr float KDiscontinuityEdgeWeight = 0.25f;

// ── small value helpers ──────────────────────────────────────────────────────────────────────────

[[nodiscard]] inline bool IsFinite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] inline bool IsFinite(const FVec2& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y);
}

[[nodiscard]] inline std::uint32_t ClampU32(std::uint32_t Value, std::uint32_t Low,
	std::uint32_t High) noexcept
{
	return (std::min)((std::max)(Value, Low), High);
}

[[nodiscard]] inline std::uint64_t ClampU64(std::uint64_t Value, std::uint64_t Low,
	std::uint64_t High) noexcept
{
	return (std::min)((std::max)(Value, Low), High);
}

[[nodiscard]] inline float ClampF(float Value, float Low, float High) noexcept
{
	return (std::min)((std::max)(Value, Low), High);
}

[[nodiscard]] inline bool SamePosition(const FVec3& Left, const FVec3& Right) noexcept
{
	return Left.X == Right.X && Left.Y == Right.Y && Left.Z == Right.Z;
}

/// @brief One component of an `FVec3` by index (0 == X).
[[nodiscard]] inline float GetComponent(const FVec3& Value, int Axis) noexcept
{
	return (Axis == 0) ? Value.X : ((Axis == 1) ? Value.Y : Value.Z);
}

/// @brief Interleaves the low 10 bits of three axes into a 30-bit Z-order (Morton) code.
[[nodiscard]] inline std::uint64_t EncodeMorton(std::uint32_t X, std::uint32_t Y, std::uint32_t Z) noexcept
{
	std::uint64_t Code = 0;
	for (int Bit = 0; Bit < KMortonBits; ++Bit)
	{
		const std::uint64_t Mask  = 1ull << static_cast<unsigned>(Bit);
		const std::uint64_t Shift = static_cast<std::uint64_t>(Bit) * 2ull;
		Code |= (static_cast<std::uint64_t>(X) & Mask) << (Shift + 0ull);
		Code |= (static_cast<std::uint64_t>(Y) & Mask) << (Shift + 1ull);
		Code |= (static_cast<std::uint64_t>(Z) & Mask) << (Shift + 2ull);
	}
	return Code;
}

/// @brief Quantizes one point into the 10-bit-per-axis grid and returns its Morton code.
[[nodiscard]] inline std::uint64_t MortonCodeOf(const FVec3& Point, const FVec3& Low,
	const FVec3& Span) noexcept
{
	const auto Quantize = [](float Value, float MinValue, float Extent) -> std::uint32_t
	{
		if (!(Extent > 0.0f))
		{
			return 0u;
		}
		const float Normalized = ClampF((Value - MinValue) / Extent, 0.0f, 1.0f);
		return static_cast<std::uint32_t>(Normalized * KMortonScale + 0.5f);
	};
	return EncodeMorton(Quantize(Point.X, Low.X, Span.X), Quantize(Point.Y, Low.Y, Span.Y),
		Quantize(Point.Z, Low.Z, Span.Z));
}

/// @brief A bounding sphere built with the Ritter 1990 incremental algorithm (NM-19 / NM-R21).
///
/// Ported from `Engine/Source/Runtime/Core/Private/Math/Sphere.cpp:12-67` (`ConstructFromPoints`):
///   1. take the pair of points that are farthest apart along the widest of the three AABB axes;
///   2. start from the sphere on that diameter;
///   3. walk every point once and, whenever one falls outside, grow the sphere to include it
///      (`t = 0.5 + 0.5 * r / d`, then `center = lerp(point, center, t)`, `radius = 0.5 * (r + d)`).
///
/// Why it replaces the old "arithmetic mean + max distance": a mean-centred sphere is only guaranteed to
/// CONTAIN the points, and on a skewed distribution it can be twice as large as necessary -- which inflates the
/// HZB screen rectangle and therefore weakens culling. Ritter is two O(n) passes and is on average within 5% of
/// the optimal sphere.
[[nodiscard]] inline FNanoBoundingSphere MakeSphere(const std::vector<FVec3>& Points) noexcept
{
	FNanoBoundingSphere Sphere;
	if (Points.empty())
	{
		return Sphere;
	}

	std::size_t MinIndex[3] = { 0u, 0u, 0u };
	std::size_t MaxIndex[3] = { 0u, 0u, 0u };
	for (std::size_t Index = 0; Index < Points.size(); ++Index)
	{
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			const float Value = GetComponent(Points[Index], Axis);
			if (Value < GetComponent(Points[MinIndex[Axis]], Axis))
			{
				MinIndex[Axis] = Index;
			}
			if (Value > GetComponent(Points[MaxIndex[Axis]], Axis))
			{
				MaxIndex[Axis] = Index;
			}
		}
	}

	float LargestDistSq = 0.0f;
	int   LargestAxis   = 0;
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		const float DistSq = (Points[MaxIndex[Axis]] - Points[MinIndex[Axis]]).LengthSq();
		if (DistSq > LargestDistSq)
		{
			LargestDistSq = DistSq;
			LargestAxis   = Axis;
		}
	}

	const FVec3 PointMin = Points[MinIndex[LargestAxis]];
	const FVec3 PointMax = Points[MaxIndex[LargestAxis]];
	Sphere.Center        = (PointMin + PointMax) * 0.5f;
	Sphere.Radius        = 0.5f * std::sqrt(LargestDistSq);
	float RadiusSq       = Sphere.Radius * Sphere.Radius;

	for (const FVec3& Point : Points)
	{
		const float DistSq = (Point - Sphere.Center).LengthSq();
		if (DistSq > RadiusSq)
		{
			const float Dist = std::sqrt(DistSq);
			const float T    = 0.5f + 0.5f * (Sphere.Radius / Dist);
			Sphere.Center    = Point + (Sphere.Center - Point) * T;
			Sphere.Radius    = 0.5f * (Sphere.Radius + Dist);
			RadiusSq         = Sphere.Radius * Sphere.Radius;
		}
	}
	return Sphere;
}

/// @brief The tightest normal cone of a triangle set: area-weighted axis, then the worst `dot`.
///
/// A cone whose axis collapses (a closed shell) reports `Cutoff = 1.0f`, the documented "unusable" value: a
/// consumer must never cull by it.
[[nodiscard]] inline FNanoNormalCone MakeCone(const std::vector<FVec3>& Points,
	const std::vector<std::uint32_t>& Indices) noexcept
{
	FNanoNormalCone Cone;
	if (Indices.size() < 3u)
	{
		return Cone;
	}

	FVec3 WeightedSum{};
	for (std::size_t Corner = 0; Corner + 2u < Indices.size(); Corner += 3u)
	{
		const FVec3& P0 = Points[Indices[Corner + 0u]];
		const FVec3& P1 = Points[Indices[Corner + 1u]];
		const FVec3& P2 = Points[Indices[Corner + 2u]];
		WeightedSum += (P1 - P0).Cross(P2 - P0); // length == 2 * area, so this is area weighted
	}

	const float AxisLength = WeightedSum.Length();
	if (!(AxisLength > KCollapseAreaEpsilon))
	{
		Cone.Axis   = FVec3{ 0.0f, 0.0f, 1.0f };
		Cone.Cutoff = 1.0f;
		return Cone;
	}

	const FVec3 Axis = WeightedSum / AxisLength;
	float       WorstDot = 1.0f;
	bool        bAnyFace = false;
	for (std::size_t Corner = 0; Corner + 2u < Indices.size(); Corner += 3u)
	{
		const FVec3& P0 = Points[Indices[Corner + 0u]];
		const FVec3& P1 = Points[Indices[Corner + 1u]];
		const FVec3& P2 = Points[Indices[Corner + 2u]];
		const FVec3  FaceNormal = (P1 - P0).Cross(P2 - P0);
		const float  FaceLength = FaceNormal.Length();
		if (!(FaceLength > KCollapseAreaEpsilon))
		{
			continue;
		}
		WorstDot = (std::min)(WorstDot, Axis.Dot(FaceNormal / FaceLength));
		bAnyFace = true;
	}

	Cone.Axis   = Axis;
	Cone.Cutoff = bAnyFace ? ClampF(WorstDot, -1.0f, 1.0f) : 1.0f;
	if (!(Cone.Cutoff < 1.0f))
	{
		Cone.Cutoff = 1.0f; // exactly 1.0f is the documented "no usable cone" value
	}
	return Cone;
}

// ── attribute stream metadata helpers ───────────────────────────────────────────────────────────

/// @brief `true` for the documented `ENanoAttributeType` values (`Normal .. Custom0`).
[[nodiscard]] inline bool IsKnownAttributeType(ENanoAttributeType Type) noexcept
{
	switch (Type)
	{
	case ENanoAttributeType::Normal:
	case ENanoAttributeType::Tangent:
	case ENanoAttributeType::UV0:
	case ENanoAttributeType::UV1:
	case ENanoAttributeType::Color:
	case ENanoAttributeType::BoneIndices:
	case ENanoAttributeType::BoneWeights:
	case ENanoAttributeType::Custom0: return true;
	}
	return false;
}

/// @brief `true` when `Interpolation` can legally drive `ComponentCount` floats.
[[nodiscard]] inline bool IsInterpolationCompatible(ENanoInterpolationType Interpolation,
	std::uint32_t ComponentCount) noexcept
{
	switch (Interpolation)
	{
	case ENanoInterpolationType::NormalizedVec3: return ComponentCount >= 3u;
	case ENanoInterpolationType::TangentVec4: return ComponentCount == 4u;
	case ENanoInterpolationType::Linear:
	case ENanoInterpolationType::DiscreteDominant: return ComponentCount >= 1u;
	}
	return false;
}

/// @brief Normalizes a blended 3-vector, falling back to the A endpoint and then to `+Z`.
[[nodiscard]] inline FVec3 NormalizeOrFallback(const FVec3& Candidate, const FVec3& EndpointA) noexcept
{
	const FVec3 Unit = Candidate.Normalized();
	if (Unit.LengthSq() > 0.0f)
	{
		return Unit;
	}
	const FVec3 Fallback = EndpointA.Normalized();
	if (Fallback.LengthSq() > 0.0f)
	{
		return Fallback;
	}
	return FVec3{ 0.0f, 0.0f, 1.0f };
}

// ── the working simplification mesh (one per group, never shared) ───────────────────────────────

/// @brief One vertex of a group's private working copy (`Position` is in NORMALIZED group space).
struct FGroupVertex
{
	FVec3                        Position{};
	NanoMeshQuadric::FQuadricAttr Quadric{};

	/// @brief The asset vertex this one came from (the index it keeps while it does not move).
	std::uint32_t SourceIndex = 0;

	/// @brief `true` when the vertex is part of the group's seam: it may not move or be collapsed.
	bool bLocked = false;

	/// @brief `true` once the vertex has left its source position (it then needs a fresh asset slot).
	bool bMoved = false;

	bool bAlive = true;
};

/// @brief A group's independent mesh: local indices only, so two groups can never alias each other.
struct FSimplificationMesh
{
	std::vector<FGroupVertex>  Vertices;
	std::vector<std::uint32_t> Tris; ///< 3 per triangle, local indices.
	std::vector<std::uint8_t>  TriangleAlive;
	std::vector<std::vector<std::uint32_t>> TrianglesOfVertex;
	std::vector<std::uint32_t> TriangleCountOfVertex;

	/// @brief The group's private AoS attribute block (`Attributes[Local * Stride + Component]`).
	std::vector<float> Attributes;

	std::uint32_t AliveTriangles = 0;
};

/// @brief One entry of the cost-sorted collapse queue (a validated prediction, re-checked on use).
struct FCollapseCandidate
{
	float         Cost     = 0.0f;
	FVec3         Position{};
	std::uint32_t Survivor = 0;
	std::uint32_t Removed  = 0;
};

/// @brief A group of the current level, expressed as a contiguous range of the cluster table.
struct FGroupPlan
{
	std::size_t FirstChild = 0; ///< Offset into the level's cluster list.
	std::size_t ChildCount = 0;
	std::size_t AssetFirst = 0; ///< First child's index in `FNanoMeshAsset::Clusters`.
};

/// @brief One cluster of the level being simplified (global indices + its asset record index).
struct FWorkingCluster
{
	std::vector<std::uint32_t> Tris;
	std::uint32_t              ClusterIndex = 0;
};

/// @brief The thread-private output of ONE group's simplification (NM-07's "private buffer" half).
///
/// Nothing here points into the asset: the group records the vertices it wants to ADD plus its triangles in
/// `KNewVertexTag`-tagged form, and the serial merge phase (see `MergeGroupResult`) turns that into asset
/// slots in group order. That is what lets the groups run in parallel while the result stays
/// byte-reproducible.
struct FGroupResult
{
	std::vector<FVec3>              NewPositions;
	std::vector<std::vector<float>> NewAttributes; ///< [stream], flat, aligned with `NewPositions`.
	std::vector<std::uint32_t>      Tris;          ///< Tagged: `KNewVertexTag` set == "new local vertex".
	FNanoBoundingSphere             GroupBounds{};
	float                           GroupError = 0.0f;
	bool                            bValid     = false;
};

// ── the per-level vertex -> cluster table (counting-sort CSR, no hash map) ──────────────────────

/// @brief A CSR table: `Owners[Offsets[V] .. Offsets[V + 1])` are the clusters that use vertex `V`.
///
/// This replaces the old `std::unordered_map<std::uint32_t, std::vector<std::uint32_t>>`: the key space is the
/// vertex count (a dense integer range), so a counting sort is `O(V + C)` with a total order and no allocator
/// traffic on the lookup path. It is the boundary oracle of the seam lock.
struct FVertexClusterTable
{
	std::vector<std::uint32_t> Offsets; ///< Size `VertexCount + 1`.
	std::vector<std::uint32_t> Owners;  ///< Ascending cluster indices per vertex.

	void Build(const std::vector<FWorkingCluster>& Level, std::size_t VertexCount)
	{
		Offsets.assign(VertexCount + 1u, 0u);
		Owners.clear();
		if (VertexCount == 0u || Level.empty())
		{
			Offsets.assign(1u, 0u);
			return;
		}

		// Pass 1: count the distinct (vertex, cluster) incidences. `Stamp` makes a cluster count once per
		// vertex even though a vertex appears in up to 6 of its triangles.
		std::vector<std::uint32_t> Stamp(VertexCount, KInvalidIndex);
		for (std::uint32_t Cluster = 0; Cluster < static_cast<std::uint32_t>(Level.size()); ++Cluster)
		{
			for (const std::uint32_t Vertex : Level[Cluster].Tris)
			{
				if (Vertex >= VertexCount)
				{
					continue; // defensively ignore an out-of-range index (validation already rejected those)
				}
				if (Stamp[Vertex] != Cluster)
				{
					Stamp[Vertex] = Cluster;
					Offsets[Vertex + 1u] += 1u;
				}
			}
		}
		for (std::size_t Vertex = 1; Vertex < Offsets.size(); ++Vertex)
		{
			Offsets[Vertex] += Offsets[Vertex - 1u];
		}
		Owners.assign(Offsets.back(), 0u);

		// Pass 2: fill, at a moving cursor per vertex. `Stamp` is reset so the same dedup rule applies.
		std::fill(Stamp.begin(), Stamp.end(), KInvalidIndex);
		std::vector<std::uint32_t> Cursor(Offsets.begin(), Offsets.end() - 1);
		for (std::uint32_t Cluster = 0; Cluster < static_cast<std::uint32_t>(Level.size()); ++Cluster)
		{
			for (const std::uint32_t Vertex : Level[Cluster].Tris)
			{
				if (Vertex >= VertexCount || Stamp[Vertex] == Cluster)
				{
					continue;
				}
				Stamp[Vertex] = Cluster;
				Owners[Cursor[Vertex]] = Cluster;
				++Cursor[Vertex];
			}
		}
	}

	[[nodiscard]] std::span<const std::uint32_t> OwnersOf(std::uint32_t Vertex) const noexcept
	{
		if (Vertex + 1u >= Offsets.size())
		{
			return {};
		}
		const std::size_t Begin = Offsets[Vertex];
		const std::size_t End   = Offsets[Vertex + 1u];
		return std::span<const std::uint32_t>(Owners.data() + Begin, End - Begin);
	}
};

// ── triangle chunking ───────────────────────────────────────────────────────────────────────────

/// @brief Packs an ordered triangle stream into chunks bounded by triangle AND vertex count.
///
/// "Ordered" is the caller's spatial order (Morton), so each chunk is a spatially compact island -- which is
/// what makes a cluster's bounding sphere and normal cone tight enough to be useful. The unique-vertex count
/// is kept in a small SORTED vector (at most `MaxVertices` entries) instead of a hash map: the chunk is
/// bounded, so a binary search beats hashing and is a total order by construction.
inline void ChunkTriangles(const std::vector<std::uint32_t>& Tris, std::uint32_t MaxTriangles,
	std::uint32_t MaxVertices, std::vector<std::vector<std::uint32_t>>& OutChunks)
{
	OutChunks.clear();
	const std::size_t TriangleCount = Tris.size() / 3u;

	std::vector<std::uint32_t> Current;
	std::vector<std::uint32_t> Unique; // sorted, distinct vertices of `Current`
	std::uint32_t              CurrentTriangles = 0;

	const auto CloseChunk = [&OutChunks, &Current, &Unique, &CurrentTriangles]()
	{
		if (!Current.empty())
		{
			OutChunks.push_back(std::move(Current));
		}
		Current.clear();
		Unique.clear();
		CurrentTriangles = 0u;
	};

	for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
	{
		std::uint32_t NewVertices[3] = { 0u, 0u, 0u };
		std::uint32_t NewCount       = 0u;
		for (std::size_t Corner = 0; Corner < 3u; ++Corner)
		{
			const std::uint32_t Vertex = Tris[Triangle * 3u + Corner];
			bool                bKnown = std::binary_search(Unique.begin(), Unique.end(), Vertex);
			for (std::uint32_t Seen = 0u; !bKnown && Seen < NewCount; ++Seen)
			{
				bKnown = (NewVertices[Seen] == Vertex);
			}
			if (!bKnown)
			{
				NewVertices[NewCount] = Vertex;
				++NewCount;
			}
		}

		if (CurrentTriangles > 0u
			&& (CurrentTriangles + 1u > MaxTriangles
				|| Unique.size() + static_cast<std::size_t>(NewCount) > MaxVertices))
		{
			CloseChunk();
		}

		for (std::uint32_t New = 0u; New < NewCount; ++New)
		{
			Unique.insert(std::lower_bound(Unique.begin(), Unique.end(), NewVertices[New]), NewVertices[New]);
		}
		for (std::size_t Corner = 0; Corner < 3u; ++Corner)
		{
			Current.push_back(Tris[Triangle * 3u + Corner]);
		}
		++CurrentTriangles;
	}

	CloseChunk();
}

// ── the builder ─────────────────────────────────────────────────────────────────────────────────

/// @brief The stateless-per-call, deterministic Cluster-LOD DAG builder.
class FClusterLodBuilder final
{
public:
	/// @brief Builds the whole DAG into `OutAsset` (cleared first, and cleared again on any failure).
	[[nodiscard]] bool Build(const FNanoMeshBuildInput& Input, const FNanoMeshBuildOptions& Options,
		FNanoMeshAsset& OutAsset)
	{
		OutAsset.Clear();
		Asset        = &OutAsset;
		bCancelled   = 0;
		bHierarchyFailed       = 0;
		HierarchyLeafCount     = 0u;
		HierarchyNodeCount     = 0u;
		HierarchyCoveredClusters = 0u;
		Tasks        = nullptr;
		Cancellation = Options.CancellationFlag;

		MaxTriangles = ClampU32(Options.MaxClusterTriangles, KNanoMeshMinClusterTriangles,
			KNanoMeshMaxClusterTriangles);
		MaxVertices  = ClampU32(Options.MaxClusterVertices, KNanoMeshMinClusterVertices,
			 KNanoMeshMaxClusterVertices);
		MaxLevels    = ClampU32(Options.MaxLodLevels, 1u, KNanoMeshMaxLodLevels);
		Reduction    = ClampF(Options.TargetReduction, 0.05f, 0.95f);

		MinGroupSize = ClampU32(Options.MinClustersPerGroup, KNanoMeshMinClustersPerGroupFloor,
			KNanoMeshMaxClustersPerGroupCeiling);
		MaxGroupSize = ClampU32(Options.MaxClustersPerGroup, MinGroupSize,
			KNanoMeshMaxClustersPerGroupCeiling);
		MaxRootPageBytes = ClampU64(Options.MaxRootPageBytes, NanoMeshEncoder::KMinRootPageBytes,
			KNanoMeshMaxRootPageBytesCeiling);
		bAllowGroupsToSpanPages = Options.bAllowGroupsToSpanPages;

		// The host task system is used ONLY when it has already advanced a frame: `FTaskSystem::ParallelFor`
		// asserts `CurrentFrame > 0`, and a cook process that never advanced one must fall back to the
		// synchronous path instead of tripping that guard.
		if (Options.TaskSystem != nullptr && Options.TaskSystem->Frame() > 0u)
		{
			Tasks = Options.TaskSystem;
		}

		if (!ValidateInput(Input))
		{
			OutAsset.Clear();
			Asset = nullptr;
			return false;
		}

		CopyStreams(Input);
		BuildAttributeWeights(Input.Indices);
		BuildLevelZero(Input.Indices);

		if (!CheckCancelled())
		{
			BuildHierarchy();
		}
		(void)CheckCancelled();
		if (bCancelled == 0)
		{
			Finalize(Input.Positions);
			// The page table is derived from the FINISHED DAG (it needs `LodCount` and the contiguous group
			// runs), and it RE-PACKS `Clusters` / `Indices` in page order -- so it has to be the last step.
			BuildPageTable(ClampU32(Options.MaxClustersPerPage, 1u, KMaxClustersPerPage));

			// W3-4 / NM-02: the 4-wide NODE LAYER, built over the FINAL (page-ordered) cluster table so a leaf
			// band is a contiguous run a GPU can emit without a second lookup. It runs last because it is the
			// only stage that must see the order every consumer will read. A failure is NOT fatal (the asset
			// stays legal and every consumer falls back to the flat cluster list), but it is never silent:
			// the builder latches `bHierarchyFailed`, and `NanoMeshModule` reports it as a warning.
			if (Options.bBuildHierarchy)
			{
				FNanoHierarchyBuildStats HierarchyStats{};
				if (BuildNanoMeshHierarchy(*Asset, Asset->HierarchyNodes, &HierarchyStats))
				{
					Asset->HierarchyRootCount = HierarchyStats.RootCount;
					Asset->HierarchyDepth     = HierarchyStats.Depth;
					HierarchyLeafCount        = HierarchyStats.LeafCount;
					HierarchyNodeCount        = HierarchyStats.NodeCount;
					HierarchyCoveredClusters  = HierarchyStats.ClustersCovered;
				}
				else
				{
					bHierarchyFailed = 1;
				}
			}
		}

		const bool bValid = bCancelled == 0 && OutAsset.IsValid();
		if (!bValid)
		{
			OutAsset.Clear();
		}
		Asset = nullptr;
		return bValid;
	}

	/// @brief `true` when the last `Build` stopped because `Options.CancellationFlag` was set.
	///
	/// A cancellation is NOT a silent failure: the caller (the module) logs it and the output is cleared, so a
	/// half-built DAG can never be mistaken for a finished one.
	[[nodiscard]] bool WasCancelled() const noexcept { return bCancelled != 0; }

	/// @brief `true` when the last `Build` really emitted the 4-wide node layer (NM-02).
	[[nodiscard]] bool WasHierarchyBuilt() const noexcept
	{
		return bCancelled == 0 && bHierarchyFailed == 0 && HierarchyNodeCount > 0u;
	}

	/// @brief How many leaf bands / nodes / covered clusters the last build's node layer produced.
	[[nodiscard]] std::uint32_t GetHierarchyLeafCount() const noexcept { return HierarchyLeafCount; }
	[[nodiscard]] std::uint32_t GetHierarchyNodeCount() const noexcept { return HierarchyNodeCount; }
	[[nodiscard]] std::uint32_t GetHierarchyCoveredClusters() const noexcept
	{
		return HierarchyCoveredClusters;
	}

private:
	// ── cancellation / diagnostics ──────────────────────────────────────────────────────────────

	/// @brief A PURE READ of the cancellation state (safe from any worker thread).
	[[nodiscard]] bool IsCancelled() const noexcept
	{
		return bCancelled != 0
			|| (Cancellation != nullptr && Cancellation->load(std::memory_order_relaxed));
	}

	/// @brief The calling-thread checkpoint: latches `bCancelled` so the failure is reported exactly once.
	[[nodiscard]] bool CheckCancelled() noexcept
	{
		if (IsCancelled())
		{
			bCancelled = 1;
		}
		return bCancelled != 0;
	}

	// ── input validation / stream copy ───────────────────────────────────────────────────────────

	/// @brief Rejects everything a caller could get wrong, BEFORE a single byte is written.
	[[nodiscard]] static bool ValidateInput(const FNanoMeshBuildInput& Input) noexcept
	{
		const std::size_t VertexCount = Input.Positions.size();
		if (VertexCount < 3u || VertexCount >= static_cast<std::size_t>(KNewVertexTag))
		{
			// `>= 2^31` vertices would make the new-vertex tag ambiguous: refuse instead of aliasing.
			return false;
		}
		if (Input.Indices.empty() || (Input.Indices.size() % 3u) != 0u)
		{
			return false;
		}
		if (!Input.Normals.empty() && Input.Normals.size() != VertexCount)
		{
			return false;
		}
		if (!Input.UV0.empty() && Input.UV0.size() != VertexCount)
		{
			return false;
		}
		std::uint32_t SeenTypes = 0u;
		if (!Input.Normals.empty())
		{
			SeenTypes |= 1u << static_cast<unsigned>(ENanoAttributeType::Normal);
		}
		if (!Input.UV0.empty())
		{
			SeenTypes |= 1u << static_cast<unsigned>(ENanoAttributeType::UV0);
		}
		for (const FNanoAttributeStreamView& Stream : Input.ExtraAttributes)
		{
			if (!IsKnownAttributeType(Stream.AttributeType))
			{
				return false;
			}
			if (Stream.ComponentCount < 1u || Stream.ComponentCount > KNanoMeshMaxAttributeComponents)
			{
				return false;
			}
			if (!IsInterpolationCompatible(Stream.InterpolationType, Stream.ComponentCount))
			{
				return false;
			}
			if (Stream.AttributeType == ENanoAttributeType::Normal && Stream.ComponentCount != 3u)
			{
				return false;
			}
			if (Stream.AttributeType == ENanoAttributeType::UV0 && Stream.ComponentCount != 2u)
			{
				return false;
			}
			const std::uint32_t TypeBit = 1u << static_cast<unsigned>(Stream.AttributeType);
			if ((SeenTypes & TypeBit) != 0u)
			{
				return false; // a duplicate semantic: two streams claiming one meaning is a silent overwrite
			}
			SeenTypes |= TypeBit;

			if (Stream.Data.size() != VertexCount * static_cast<std::size_t>(Stream.ComponentCount))
			{
				return false; // never a truncated / over-long stream
			}
			for (const float Value : Stream.Data)
			{
				if (!std::isfinite(Value))
				{
					return false;
				}
			}
		}
		for (const FVec3& Position : Input.Positions)
		{
			if (!IsFinite(Position))
			{
				return false;
			}
		}
		for (const FVec3& Normal : Input.Normals)
		{
			if (!IsFinite(Normal))
			{
				return false;
			}
		}
		for (const FVec2& Uv : Input.UV0)
		{
			if (!IsFinite(Uv))
			{
				return false;
			}
		}
		for (const std::uint32_t Index : Input.Indices)
		{
			if (Index >= VertexCount)
			{
				return false;
			}
		}

		bool bAnyRealTriangle = false;
		for (std::size_t Corner = 0; Corner + 2u < Input.Indices.size(); Corner += 3u)
		{
			const FVec3& P0 = Input.Positions[Input.Indices[Corner + 0u]];
			const FVec3& P1 = Input.Positions[Input.Indices[Corner + 1u]];
			const FVec3& P2 = Input.Positions[Input.Indices[Corner + 2u]];
			if ((P1 - P0).Cross(P2 - P0).LengthSq() > KCollapseAreaEpsilon * KCollapseAreaEpsilon)
			{
				bAnyRealTriangle = true;
				break;
			}
		}
		return bAnyRealTriangle;
	}

	/// @brief The first extra stream with the requested semantic (`nullptr` when absent).
	[[nodiscard]] static const FNanoAttributeStreamView* FindExtraStream(
		const std::span<const FNanoAttributeStreamView> Extra, ENanoAttributeType Type) noexcept
	{
		for (const FNanoAttributeStreamView& Stream : Extra)
		{
			if (Stream.AttributeType == Type)
			{
				return &Stream;
			}
		}
		return nullptr;
	}

	/// @brief Appends one fully materialized stream to the builder's stream table.
	static void AppendStream(std::vector<FNanoAttributeStream>& OutStreams, ENanoAttributeType Type,
		ENanoInterpolationType Interpolation, std::uint32_t ComponentCount, std::vector<float>&& Data)
	{
		FNanoAttributeStream Stream;
		Stream.AttributeType     = Type;
		Stream.InterpolationType = Interpolation;
		Stream.ComponentCount    = ComponentCount;
		Stream.Data              = std::move(Data);
		OutStreams.push_back(std::move(Stream));
	}

	/// @brief Materializes EVERY input stream into `Streams`, sorted by `ENanoAttributeType`.
	void CopyStreams(const FNanoMeshBuildInput& Input)
	{
		const std::size_t VertexCount = Input.Positions.size();
		Asset->Positions.assign(Input.Positions.begin(), Input.Positions.end());

		const FNanoAttributeStreamView* ExtraNormal =
			FindExtraStream(Input.ExtraAttributes, ENanoAttributeType::Normal);
		const FNanoAttributeStreamView* ExtraUv0 =
			FindExtraStream(Input.ExtraAttributes, ENanoAttributeType::UV0);

		Streams.clear();
		Streams.reserve(Input.ExtraAttributes.size() + 2u);

		// 1) Normal: explicit -> unit-normalized; absent -> area-weighted smooth normals.
		{
			std::vector<float> Data(VertexCount * 3u, 0.0f);
			if (!Input.Normals.empty() || ExtraNormal != nullptr)
			{
				for (std::size_t Index = 0; Index < VertexCount; ++Index)
				{
					FVec3 Source{};
					if (!Input.Normals.empty())
					{
						Source = Input.Normals[Index];
					}
					else
					{
						const std::size_t Base = Index * 3u;
						Source = FVec3{ ExtraNormal->Data[Base + 0u], ExtraNormal->Data[Base + 1u],
							ExtraNormal->Data[Base + 2u] };
					}
					const FVec3 Candidate = Source.Normalized();
					const FVec3 Unit = Candidate.LengthSq() > 0.0f ? Candidate : FVec3{ 0.0f, 0.0f, 1.0f };
					Data[Index * 3u + 0u] = Unit.X;
					Data[Index * 3u + 1u] = Unit.Y;
					Data[Index * 3u + 2u] = Unit.Z;
				}
			}
			else
			{
				for (std::size_t Corner = 0; Corner + 2u < Input.Indices.size(); Corner += 3u)
				{
					const std::uint32_t I0 = Input.Indices[Corner + 0u];
					const std::uint32_t I1 = Input.Indices[Corner + 1u];
					const std::uint32_t I2 = Input.Indices[Corner + 2u];
					const FVec3 FaceNormal = (Input.Positions[I1] - Input.Positions[I0])
						.Cross(Input.Positions[I2] - Input.Positions[I0]);
					for (const std::uint32_t Vertex : { I0, I1, I2 })
					{
						Data[Vertex * 3u + 0u] += FaceNormal.X;
						Data[Vertex * 3u + 1u] += FaceNormal.Y;
						Data[Vertex * 3u + 2u] += FaceNormal.Z;
					}
				}
				for (std::size_t Index = 0; Index < VertexCount; ++Index)
				{
					const FVec3 Accumulated{ Data[Index * 3u + 0u], Data[Index * 3u + 1u],
						Data[Index * 3u + 2u] };
					const FVec3 Candidate = Accumulated.Normalized();
					const FVec3 Unit = Candidate.LengthSq() > 0.0f ? Candidate : FVec3{ 0.0f, 0.0f, 1.0f };
					Data[Index * 3u + 0u] = Unit.X;
					Data[Index * 3u + 1u] = Unit.Y;
					Data[Index * 3u + 2u] = Unit.Z;
				}
			}
			AppendStream(Streams, ENanoAttributeType::Normal, ENanoInterpolationType::NormalizedVec3, 3u,
				std::move(Data));
		}

		// 2) UV0: explicit -> as provided, absent -> a zero stream (a UV0 stream ALWAYS exists).
		{
			std::vector<float> Data(VertexCount * 2u, 0.0f);
			if (!Input.UV0.empty())
			{
				for (std::size_t Index = 0; Index < VertexCount; ++Index)
				{
					Data[Index * 2u + 0u] = Input.UV0[Index].X;
					Data[Index * 2u + 1u] = Input.UV0[Index].Y;
				}
			}
			else if (ExtraUv0 != nullptr)
			{
				std::copy_n(ExtraUv0->Data.begin(), VertexCount * 2u, Data.begin());
			}
			const ENanoInterpolationType UvInterpolation = (ExtraUv0 != nullptr && Input.UV0.empty())
				? ExtraUv0->InterpolationType
				: ENanoInterpolationType::Linear;
			AppendStream(Streams, ENanoAttributeType::UV0, UvInterpolation, 2u, std::move(Data));
		}

		// 3) Every remaining semantic verbatim (its declared interpolation rides along untouched).
		for (const FNanoAttributeStreamView& Extra : Input.ExtraAttributes)
		{
			if (Extra.AttributeType == ENanoAttributeType::Normal
				|| Extra.AttributeType == ENanoAttributeType::UV0)
			{
				continue; // already materialized above (as the legacy stream or as its own entry)
			}
			std::vector<float> Data(Extra.Data.begin(), Extra.Data.end());
			AppendStream(Streams, Extra.AttributeType, Extra.InterpolationType, Extra.ComponentCount,
				std::move(Data));
		}

		std::sort(Streams.begin(), Streams.end(),
			[](const FNanoAttributeStream& Left, const FNanoAttributeStream& Right)
			{
				return static_cast<std::uint8_t>(Left.AttributeType)
					< static_cast<std::uint8_t>(Right.AttributeType);
			});
	}

	/// @brief Builds the per-component weight table (`Cluster.cpp:484-537`) ONCE for the whole build.
	///
	/// The table is the bridge between "how an attribute is blended" and "how expensive it is to collapse":
	///   - `Normal` gets weight `1`, so a normal error costs the same as a position error;
	///   - `Tangent` gets `0.0625` per axis plus `0.5` for the handedness (a direction is 16x cheaper than a
	///     normal, because tangent frames are recomputed from the normal + UV anyway);
	///   - `Color` gets `0.0625` per channel;
	///   - every `UV*` set gets `1 / (128 * TriangleUVSize)` from its own measured UV area, so a dense
	///     parameterization is expensive to distort -- that is the "1 texel of UV error == 1/128 world units"
	///     convention UE uses;
	///   - `BoneIndices` / `BoneWeights` get `0`: a discrete id must never influence the cost, it must be
	///     copied (which the `DiscreteDominant` branch then does).
	///
	/// The flattened order is the SAME order `GatherVertexAttributes` writes, so a quadric's component `i` is
	/// always stream `StreamComponentOffset[i]`'s owner.
	void BuildAttributeWeights(const std::span<const std::uint32_t>& Indices)
	{
		const std::size_t TriangleCount = Indices.size() / 3u;
		StreamComponentOffset.clear();
		AttributeWeights.clear();
		NumAttributes = 0u;

		for (const FNanoAttributeStream& Stream : Streams)
		{
			StreamComponentOffset.push_back(NumAttributes);
			NumAttributes += Stream.ComponentCount;
		}

		AttributeWeights.reserve(NumAttributes);
		for (const FNanoAttributeStream& Stream : Streams)
		{
			switch (Stream.AttributeType)
			{
			case ENanoAttributeType::Normal:
				for (std::uint32_t Component = 0; Component < Stream.ComponentCount; ++Component)
				{
					AttributeWeights.push_back(NanoMeshQuadric::KWeightNormal);
				}
				break;
			case ENanoAttributeType::Tangent:
				for (std::uint32_t Component = 0; Component < Stream.ComponentCount; ++Component)
				{
					AttributeWeights.push_back(Component < 3u ? NanoMeshQuadric::KWeightTangent
															 : NanoMeshQuadric::KWeightTangentSign);
				}
				break;
			case ENanoAttributeType::Color:
				for (std::uint32_t Component = 0; Component < Stream.ComponentCount; ++Component)
				{
					AttributeWeights.push_back(NanoMeshQuadric::KWeightColor);
				}
				break;
			case ENanoAttributeType::BoneIndices:
			case ENanoAttributeType::BoneWeights:
				for (std::uint32_t Component = 0; Component < Stream.ComponentCount; ++Component)
				{
					AttributeWeights.push_back(NanoMeshQuadric::KWeightBone);
				}
				break;
			case ENanoAttributeType::UV0:
			case ENanoAttributeType::UV1:
			{
				// Measure this UV set's own area so the weight reflects ITS texel density.
				double TotalUvArea = 0.0;
				for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
				{
					const std::size_t Uv0 = static_cast<std::size_t>(Indices[Triangle * 3u + 0u]) * 2u;
					const std::size_t Uv1 = static_cast<std::size_t>(Indices[Triangle * 3u + 1u]) * 2u;
					const std::size_t Uv2 = static_cast<std::size_t>(Indices[Triangle * 3u + 2u]) * 2u;
					const double Edge1X = static_cast<double>(Stream.Data[Uv1 + 0u])
						- static_cast<double>(Stream.Data[Uv0 + 0u]);
					const double Edge1Y = static_cast<double>(Stream.Data[Uv1 + 1u])
						- static_cast<double>(Stream.Data[Uv0 + 1u]);
					const double Edge2X = static_cast<double>(Stream.Data[Uv2 + 0u])
						- static_cast<double>(Stream.Data[Uv0 + 0u]);
					const double Edge2Y = static_cast<double>(Stream.Data[Uv2 + 1u])
						- static_cast<double>(Stream.Data[Uv0 + 1u]);
					const double SignedArea = 0.5 * (Edge1X * Edge2Y - Edge1Y * Edge2X);
					TotalUvArea += std::fabs(SignedArea);
				}
				const float UvWeight = NanoMeshQuadric::ComputeUvWeight(static_cast<float>(TotalUvArea),
					static_cast<std::uint32_t>(TriangleCount));
				for (std::uint32_t Component = 0; Component < Stream.ComponentCount; ++Component)
				{
					AttributeWeights.push_back(UvWeight);
				}
				break;
			}
			default:
				for (std::uint32_t Component = 0; Component < Stream.ComponentCount; ++Component)
				{
					AttributeWeights.push_back(NanoMeshQuadric::KWeightCustom);
				}
				break;
			}
		}
	}

	/// @brief Copies one global vertex's attributes into the flattened `Out` block.
	void GatherVertexAttributes(std::size_t GlobalVertex, std::vector<float>& Out) const
	{
		Out.assign(NumAttributes, 0.0f);
		for (std::size_t StreamIndex = 0; StreamIndex < Streams.size(); ++StreamIndex)
		{
			const FNanoAttributeStream& Stream = Streams[StreamIndex];
			const std::size_t           Offset = StreamComponentOffset[StreamIndex];
			const std::size_t           Begin  = GlobalVertex * Stream.ComponentCount;
			for (std::uint32_t Component = 0; Component < Stream.ComponentCount; ++Component)
			{
				Out[Offset + Component] = Stream.Data[Begin + Component];
			}
		}
	}

	// ── step 1: Morton partition into LOD 0 clusters ─────────────────────────────────────────────

	void BuildLevelZero(const std::span<const std::uint32_t>& Indices)
	{
		const std::size_t TriangleCount = Indices.size() / 3u;

		FVec3 Low{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
			std::numeric_limits<float>::max() };
		FVec3 High{ std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
			std::numeric_limits<float>::lowest() };
		for (const FVec3& Position : Asset->Positions)
		{
			Low.X  = (std::min)(Low.X, Position.X);
			Low.Y  = (std::min)(Low.Y, Position.Y);
			Low.Z  = (std::min)(Low.Z, Position.Z);
			High.X = (std::max)(High.X, Position.X);
			High.Y = (std::max)(High.Y, Position.Y);
			High.Z = (std::max)(High.Z, Position.Z);
		}
		const FVec3 Span{ High.X - Low.X, High.Y - Low.Y, High.Z - Low.Z };

		struct FMortonTriangle
		{
			std::uint64_t Code     = 0;
			std::uint32_t Triangle = 0;
		};

		std::vector<FMortonTriangle> Sorted(TriangleCount);
		for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
		{
			const std::uint32_t I0 = Indices[Triangle * 3u + 0u];
			const std::uint32_t I1 = Indices[Triangle * 3u + 1u];
			const std::uint32_t I2 = Indices[Triangle * 3u + 2u];
			const FVec3 Centroid =
				(Asset->Positions[I0] + Asset->Positions[I1] + Asset->Positions[I2]) / 3.0f;
			Sorted[Triangle].Code     = MortonCodeOf(Centroid, Low, Span);
			Sorted[Triangle].Triangle = static_cast<std::uint32_t>(Triangle);
		}

		std::sort(Sorted.begin(), Sorted.end(),
			[](const FMortonTriangle& Left, const FMortonTriangle& Right)
			{
				if (Left.Code != Right.Code)
				{
					return Left.Code < Right.Code;
				}
				return Left.Triangle < Right.Triangle;
			});

		std::vector<std::uint32_t> Ordered(TriangleCount * 3u);
		for (std::size_t Slot = 0; Slot < TriangleCount; ++Slot)
		{
			const std::uint32_t Source = Sorted[Slot].Triangle;
			Ordered[Slot * 3u + 0u] = Indices[static_cast<std::size_t>(Source) * 3u + 0u];
			Ordered[Slot * 3u + 1u] = Indices[static_cast<std::size_t>(Source) * 3u + 1u];
			Ordered[Slot * 3u + 2u] = Indices[static_cast<std::size_t>(Source) * 3u + 2u];
		}

		std::vector<std::vector<std::uint32_t>> Chunks;
		ChunkTriangles(Ordered, MaxTriangles, MaxVertices, Chunks);

		Level.clear();
		Level.reserve(Chunks.size());
		for (std::vector<std::uint32_t>& Chunk : Chunks)
		{
			const std::uint32_t ClusterIndex = EmitCluster(Chunk, 0u);
			FWorkingCluster     Working;
			Working.Tris         = std::move(Chunk);
			Working.ClusterIndex = ClusterIndex;
			Level.push_back(std::move(Working));
		}
		LevelFirst = 0;
	}

	// ── step 2..4: grouping / simplification / monotone errors ───────────────────────────────────

	void BuildHierarchy()
	{
		std::uint32_t LevelIndex = 0;

		while (Level.size() > 1u && LevelIndex + 1u < MaxLevels)
		{
			if (CheckCancelled())
			{
				return;
			}

			// Per-level "which clusters touch this vertex" table: the boundary oracle of the seam lock.
			FVertexClusterTable Owners;
			Owners.Build(Level, Asset->Positions.size());

			const std::vector<std::vector<std::uint32_t>> Groups = MakeGroups(Owners);
			std::vector<FGroupPlan>                       Plans  = MakeGroupsContiguous(Groups);

			// `MakeGroupsContiguous` PERMUTES the level, so every owner index the table holds is stale. It has
			// to be rebuilt before the simplify pass compares owner indices against `FGroupPlan` ranges --
			// getting that wrong would silently mis-classify a seam vertex as interior and open a crack.
			Owners.Build(Level, Asset->Positions.size());

			const std::size_t            NextFirst = Asset->Clusters.size();
			std::vector<FGroupResult>    Results(Plans.size());

			// ── the PARALLEL phase: every group solves into its own `FGroupResult` ────────────
			if (Tasks != nullptr && Plans.size() > 1u)
			{
				const std::vector<FGroupPlan>*      PlansPtr  = &Plans;
				const std::vector<FWorkingCluster>* LevelPtr  = &Level;
				const FVertexClusterTable*          OwnersPtr = &Owners;
				// A handful of chunks per worker rather than one task per group: a level can hold thousands of
				// groups, and the per-task bookkeeping would dominate.
				const std::size_t Grain = (std::max)(std::size_t{ 1u }, Plans.size() / 8u);
				const FTaskHandle Handle = Tasks->ParallelFor("NanoMesh.SimplifyGroups", Plans.size(), Grain,
					[this, PlansPtr, LevelPtr, OwnersPtr, &Results](FTaskBuilder& Builder)
					{
						auto Writable = Builder.WriteSpan(Results);
						// NOT `mutable`: `FTaskSystem::ParallelFor` invokes the chunk callable through a
						// `const` wrapper (TaskSystem.h:258), and every piece of state this body touches is
						// reached through a pointer / `TWriteSpan` (whose `operator[]` is already `const`).
						return [this, PlansPtr, LevelPtr, OwnersPtr, Writable](std::size_t Begin,
								  std::size_t End)
						{
							for (std::size_t Index = Begin; Index < End; ++Index)
							{
								if (IsCancelled())
								{
									return;
								}
								SimplifyGroupToResult((*PlansPtr)[Index], *LevelPtr, *OwnersPtr,
									Writable[Index]);
							}
						};
					});
				if (Handle.IsValid())
				{
					Tasks->Wait(Handle);
				}
			}
			else
			{
				for (std::size_t GroupIndex = 0; GroupIndex < Plans.size(); ++GroupIndex)
				{
					if (CheckCancelled())
					{
						return;
					}
					SimplifyGroupToResult(Plans[GroupIndex], Level, Owners, Results[GroupIndex]);
				}
			}

			if (CheckCancelled())
			{
				return;
			}

			// ── the DETERMINISTIC merge: strictly in `(group, cluster order)` ─────────────────
			std::vector<FWorkingCluster> NextLevel;
			NextLevel.reserve(Plans.size());
			for (std::size_t GroupIndex = 0; GroupIndex < Plans.size(); ++GroupIndex)
			{
				const FGroupPlan& Plan = Plans[GroupIndex];

				float ChildMaxError = 0.0f;
				for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
				{
					const FNanoCluster& Child = Asset->Clusters[Plan.AssetFirst + Member];
					ChildMaxError = (std::max)(ChildMaxError, Child.SelfError);
				}

				FGroupResult& Result = Results[GroupIndex];
				if (!Result.bValid)
				{
					// Defensive fallback: keep every child triangle (a group can never vanish), and derive the
					// joint sphere from those triangles so `ParentBounds` still CONTAINS the level.
					Result.NewPositions.clear();
					Result.Tris.clear();
					std::vector<FVec3> ChildPoints;
					for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
					{
						const std::vector<std::uint32_t>& ChildTris =
							Level[Plan.FirstChild + Member].Tris;
						Result.Tris.insert(Result.Tris.end(), ChildTris.begin(), ChildTris.end());
						for (const std::uint32_t Vertex : ChildTris)
						{
							ChildPoints.push_back(Asset->Positions[Vertex]);
						}
					}
					Result.GroupBounds = MakeSphere(ChildPoints);
					Result.GroupError  = 0.0f;
				}

				const float MonotonicError = (std::max)(ChildMaxError, Result.GroupError) + KMonotonicStep;

				const std::uint32_t GroupAssetIndex = static_cast<std::uint32_t>(Asset->Groups.size());
				{
					FNanoClusterGroup Group;
					Group.FirstCluster   = static_cast<std::uint32_t>(Plan.AssetFirst);
					Group.ClusterCount   = static_cast<std::uint32_t>(Plan.ChildCount);
					Group.LodLevel       = LevelIndex;
					Group.Bounds         = Result.GroupBounds;
					Group.MaxParentError = MonotonicError;
					Asset->Groups.push_back(Group);
				}

				for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
				{
					FNanoCluster& Child   = Asset->Clusters[Plan.AssetFirst + Member];
					Child.ParentBounds    = Result.GroupBounds;
					Child.ParentError     = MonotonicError;
					Child.GroupId         = GroupAssetIndex;
				}

				MergeGroupResult(Result, MonotonicError, LevelIndex + 1u, GroupAssetIndex, NextLevel);
			}

			Level      = std::move(NextLevel);
			LevelFirst = NextFirst;
			++LevelIndex;

			if (Level.empty())
			{
				break;
			}
		}

		// Every cluster still at the top of the DAG is a root: it is never replaced.
		for (const FWorkingCluster& Root : Level)
		{
			Asset->Clusters[Root.ClusterIndex].ParentError = KNanoMeshRootParentError;
		}
		Asset->LodCount = LevelIndex + 1u;
	}

	/// @brief A greedy + Kernighan-Lin graph partition of the current level (see `GraphPartitioner.h`).
	[[nodiscard]] std::vector<std::vector<std::uint32_t>> MakeGroups(
		const FVertexClusterTable& Owners) const
	{
		const std::size_t ClusterCount = Level.size();

		// ── 1) shared-vertex pair weights, as a SORTED `u64` run table (no hash map) ───────────
		std::vector<std::uint64_t> PairKeys;
		for (std::size_t Vertex = 0; Vertex + 1u < Owners.Offsets.size(); ++Vertex)
		{
			const std::span<const std::uint32_t> OwnerSpan = Owners.OwnersOf(static_cast<std::uint32_t>(Vertex));
			for (std::size_t Left = 0; Left < OwnerSpan.size(); ++Left)
			{
				for (std::size_t Right = Left + 1u; Right < OwnerSpan.size(); ++Right)
				{
					const std::uint32_t A = (std::min)(OwnerSpan[Left], OwnerSpan[Right]);
					const std::uint32_t B = (std::max)(OwnerSpan[Left], OwnerSpan[Right]);
					PairKeys.push_back((static_cast<std::uint64_t>(A) << 32) | static_cast<std::uint64_t>(B));
				}
			}
		}
		std::sort(PairKeys.begin(), PairKeys.end());

		std::vector<NanoMeshGraph::FGraphEdge> Edges;
		Edges.reserve(PairKeys.size());
		{
			std::size_t RunBegin = 0;
			while (RunBegin < PairKeys.size())
			{
				std::size_t RunEnd = RunBegin + 1u;
				while (RunEnd < PairKeys.size() && PairKeys[RunEnd] == PairKeys[RunBegin])
				{
					++RunEnd;
				}
				const std::uint32_t A = static_cast<std::uint32_t>(PairKeys[RunBegin] >> 32);
				const std::uint32_t B = static_cast<std::uint32_t>(PairKeys[RunBegin] & 0xFFFFFFFFu);
				const std::uint32_t SharedEdges = static_cast<std::uint32_t>(RunEnd - RunBegin);

				const FNanoCluster& ClusterA = Asset->Clusters[Level[A].ClusterIndex];
				const FNanoCluster& ClusterB = Asset->Clusters[Level[B].ClusterIndex];
				const bool bSiblings = ClusterA.GeneratingGroupId != KNanoMeshInvalidGroup
					&& ClusterA.GeneratingGroupId == ClusterB.GeneratingGroupId;

				NanoMeshGraph::FGraphEdge Edge;
				Edge.A    = A;
				Edge.B    = B;
				// `ClusterDAG.cpp:459-482`: a sibling pair costs 1 per shared edge, a stranger pair 16, plus a
				// flat 4 so that "shares at least one vertex" never degenerates to "free".
				Edge.Cost = SharedEdges * (bSiblings ? 1u : 16u) + 4u;
				Edges.push_back(Edge);
				RunBegin = RunEnd;
			}
		}

		// ── 2) the shared-vertex islands + the geometric locality links ───────────────────────
		NanoMeshGraph::FDisjointSet Islands(ClusterCount);
		for (const NanoMeshGraph::FGraphEdge& Edge : Edges)
		{
			Islands.UnionSequential(Edge.A, Edge.B);
		}

		std::vector<FVec3> Centers(ClusterCount);
		for (std::size_t Cluster = 0; Cluster < ClusterCount; ++Cluster)
		{
			Centers[Cluster] = Asset->Clusters[Level[Cluster].ClusterIndex].Bounds.Center;
		}
		std::vector<std::pair<std::uint32_t, std::uint32_t>> LocalityLinks;
		NanoMeshGraph::BuildLocalityLinks(Centers, Islands, LocalityLinks);
		Edges.reserve(Edges.size() + LocalityLinks.size());
		for (const std::pair<std::uint32_t, std::uint32_t>& Link : LocalityLinks)
		{
			NanoMeshGraph::FGraphEdge Edge;
			Edge.A    = Link.first;
			Edge.B    = Link.second;
			Edge.Cost = 1u; // a locality link is a last resort: it only ties an otherwise-unconnected cluster
			Edges.push_back(Edge);
		}

		// ── 3) the partition ──────────────────────────────────────────────────────────────────
		const NanoMeshGraph::FPartitionGraph Graph =
			NanoMeshGraph::BuildPartitionGraph(ClusterCount, Edges);
		std::vector<std::vector<std::uint32_t>> Groups;
		NanoMeshGraph::PartitionGraph(Graph, MinGroupSize, MaxGroupSize, Groups);
		if (Groups.empty())
		{
			// Defensive: one group covering the level (never drop geometry).
			std::vector<std::uint32_t> Everything;
			Everything.reserve(ClusterCount);
			for (std::size_t Cluster = 0; Cluster < ClusterCount; ++Cluster)
			{
				Everything.push_back(static_cast<std::uint32_t>(Cluster));
			}
			Groups.push_back(std::move(Everything));
		}
		return Groups;
	}

	/// @brief Reorders the level (its cluster slice AND its index block) so every group is contiguous.
	std::vector<FGroupPlan> MakeGroupsContiguous(const std::vector<std::vector<std::uint32_t>>& Groups)
	{
		std::vector<std::uint32_t> Order;
		Order.reserve(Level.size());
		for (const std::vector<std::uint32_t>& Group : Groups)
		{
			for (const std::uint32_t Member : Group)
			{
				Order.push_back(Member);
			}
		}
		if (Order.size() != Level.size())
		{
			// Defensive: a grouping that lost a cluster would be a silent hole -- rebuild the level as one
			// single group instead of dropping geometry.
			std::vector<std::uint32_t> Everything;
			Everything.reserve(Level.size());
			for (std::size_t Cluster = 0; Cluster < Level.size(); ++Cluster)
			{
				Everything.push_back(static_cast<std::uint32_t>(Cluster));
			}
			std::vector<std::vector<std::uint32_t>> Single;
			Single.push_back(std::move(Everything));
			return MakeGroupsContiguous(Single);
		}

		std::vector<FWorkingCluster> Reordered;
		std::vector<FNanoCluster>    ReorderedClusters;
		Reordered.reserve(Order.size());
		ReorderedClusters.reserve(Order.size());
		for (const std::uint32_t Slot : Order)
		{
			Reordered.push_back(std::move(Level[Slot]));
			ReorderedClusters.push_back(Asset->Clusters[LevelFirst + Slot]);
		}

		if (!Order.empty())
		{
			const FNanoCluster& FirstChild = Asset->Clusters[LevelFirst];
			const FNanoCluster& LastChild  = Asset->Clusters[LevelFirst + Order.size() - 1u];
			const std::uint32_t BlockBegin = FirstChild.FirstIndex;
			const std::uint32_t BlockEnd   = LastChild.FirstIndex + LastChild.IndexCount;
			std::vector<std::uint32_t> OldBlock(
				Asset->Indices.begin() + static_cast<std::ptrdiff_t>(BlockBegin),
				Asset->Indices.begin() + static_cast<std::ptrdiff_t>(BlockEnd));

			std::uint32_t Cursor = BlockBegin;
			for (FNanoCluster& Cluster : ReorderedClusters)
			{
				const std::ptrdiff_t Relative =
					static_cast<std::ptrdiff_t>(Cluster.FirstIndex - BlockBegin);
				std::copy_n(OldBlock.begin() + Relative, static_cast<std::ptrdiff_t>(Cluster.IndexCount),
					Asset->Indices.begin() + static_cast<std::ptrdiff_t>(Cursor));
				Cluster.FirstIndex = Cursor;
				Cursor += Cluster.IndexCount;
			}
		}

		for (std::size_t Slot = 0; Slot < Reordered.size(); ++Slot)
		{
			Level[Slot]                        = std::move(Reordered[Slot]);
			Level[Slot].ClusterIndex           = static_cast<std::uint32_t>(LevelFirst + Slot);
			Asset->Clusters[LevelFirst + Slot] = ReorderedClusters[Slot];
		}

		std::vector<FGroupPlan> Plans;
		Plans.reserve(Groups.size());
		std::size_t Offset = 0;
		for (const std::vector<std::uint32_t>& Group : Groups)
		{
			FGroupPlan Plan;
			Plan.FirstChild = Offset;
			Plan.ChildCount = Group.size();
			Plan.AssetFirst = LevelFirst + Offset;
			Offset += Group.size();
			Plans.push_back(Plan);
		}
		return Plans;
	}

	/// @brief Re-emits a triangle stream in Morton order around one group's own bounds.
	[[nodiscard]] std::vector<std::uint32_t> SortTrianglesSpatially(const std::vector<std::uint32_t>& Tris,
		const FNanoBoundingSphere& Bounds) const
	{
		struct FMortonTriangle
		{
			std::uint64_t Code     = 0;
			std::uint32_t Triangle = 0;
		};

		const std::size_t TriangleCount = Tris.size() / 3u;
		const float       Extent        = (std::max)(Bounds.Radius * 2.0f, 1.0e-6f);
		const FVec3       Low = Bounds.Center - FVec3{ Bounds.Radius, Bounds.Radius, Bounds.Radius };
		const FVec3       Span{ Extent, Extent, Extent };

		std::vector<FMortonTriangle> Sorted(TriangleCount);
		for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
		{
			const FVec3 Centroid = (Asset->Positions[Tris[Triangle * 3u + 0u]]
									   + Asset->Positions[Tris[Triangle * 3u + 1u]]
									   + Asset->Positions[Tris[Triangle * 3u + 2u]])
				/ 3.0f;
			Sorted[Triangle].Code     = MortonCodeOf(Centroid, Low, Span);
			Sorted[Triangle].Triangle = static_cast<std::uint32_t>(Triangle);
		}
		std::sort(Sorted.begin(), Sorted.end(),
			[](const FMortonTriangle& Left, const FMortonTriangle& Right)
			{
				if (Left.Code != Right.Code)
				{
					return Left.Code < Right.Code;
				}
				return Left.Triangle < Right.Triangle;
			});

		std::vector<std::uint32_t> Result(Tris.size());
		for (std::size_t Slot = 0; Slot < TriangleCount; ++Slot)
		{
			const std::size_t Source = static_cast<std::size_t>(Sorted[Slot].Triangle) * 3u;
			Result[Slot * 3u + 0u] = Tris[Source + 0u];
			Result[Slot * 3u + 1u] = Tris[Source + 1u];
			Result[Slot * 3u + 2u] = Tris[Source + 2u];
		}
		return Result;
	}

	/// @brief Appends one cluster (bounds / cone / packed cone included) and returns its asset index.
	std::uint32_t EmitCluster(const std::vector<std::uint32_t>& Tris, std::uint32_t LodLevel)
	{
		FNanoCluster Cluster;
		Cluster.FirstIndex   = static_cast<std::uint32_t>(Asset->Indices.size());
		Cluster.IndexCount   = static_cast<std::uint32_t>(Tris.size());
		Cluster.VertexOffset = 0; // global addressing: indices point straight into the shared streams
		Cluster.LodLevel     = LodLevel;
		Cluster.SelfError    = 0.0f;
		Cluster.ParentError  = KNanoMeshRootParentError;

		std::vector<FVec3> Points;
		Points.reserve(Tris.size());
		for (const std::uint32_t Index : Tris)
		{
			Points.push_back(Asset->Positions[Index]);
		}
		Cluster.Bounds       = MakeSphere(Points);
		Cluster.ParentBounds = Cluster.Bounds;
		Cluster.NormalCone   = MakeCone(Asset->Positions, Tris);
		// The 4-byte tight packing a GPU cull kernel reads instead of the 16-byte cone (NM-19).
		Cluster.PackedNormalCone = NanoPackNormalCone(Cluster.NormalCone);

		Asset->Indices.insert(Asset->Indices.end(), Tris.begin(), Tris.end());
		Asset->Clusters.push_back(Cluster);
		return static_cast<std::uint32_t>(Asset->Clusters.size() - 1u);
	}

	// ── step 3: attribute-QEM simplification of ONE group, into a thread-private result ──────────

	/// @brief Simplifies one group into `Out` (thread private; touches NO mutable builder state).
	void SimplifyGroupToResult(const FGroupPlan& Plan, const std::vector<FWorkingCluster>& CurrentLevel,
		const FVertexClusterTable& Owners, FGroupResult& Out) const
	{
		Out = FGroupResult{};
		Out.NewAttributes.resize(Streams.size());

		// 1) Private local copy of the group's geometry (global index -> local index, sorted global order).
		std::vector<std::uint32_t> Globals;
		for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
		{
			const std::vector<std::uint32_t>& ChildTris = CurrentLevel[Plan.FirstChild + Member].Tris;
			Globals.insert(Globals.end(), ChildTris.begin(), ChildTris.end());
		}
		std::sort(Globals.begin(), Globals.end());
		Globals.erase(std::unique(Globals.begin(), Globals.end()), Globals.end());
		if (Globals.size() < 4u)
		{
			return;
		}

		FSimplificationMesh Mesh;
		Mesh.Vertices.resize(Globals.size());
		Mesh.Attributes.resize(Globals.size() * NumAttributes, 0.0f);
		{
			// A LOCAL scratch block: `SimplifyGroupToResult` runs on worker threads, so the gather buffer must
			// never be shared (that would be a data race, and a non-deterministic one).
			std::vector<float> GatherScratch(NumAttributes, 0.0f);
			for (std::size_t Local = 0; Local < Globals.size(); ++Local)
			{
				FGroupVertex& Vertex = Mesh.Vertices[Local];
				Vertex.SourceIndex   = Globals[Local];
				Vertex.Quadric.Reset(NumAttributes);
				GatherVertexAttributes(Globals[Local], GatherScratch);
				std::copy(GatherScratch.begin(), GatherScratch.end(),
					Mesh.Attributes.begin() + static_cast<std::ptrdiff_t>(Local * NumAttributes));
			}
		}

		const auto LocalOf = [&Globals](std::uint32_t Global) -> std::uint32_t
		{
			return static_cast<std::uint32_t>(
				std::lower_bound(Globals.begin(), Globals.end(), Global) - Globals.begin());
		};

		for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
		{
			for (const std::uint32_t Global : CurrentLevel[Plan.FirstChild + Member].Tris)
			{
				Mesh.Tris.push_back(LocalOf(Global));
			}
		}

		const std::size_t LocalVertexCount = Mesh.Vertices.size();
		const std::size_t LocalTriangles   = Mesh.Tris.size() / 3u;
		if (LocalVertexCount < 4u || LocalTriangles == 0u)
		{
			return;
		}

		// 2) Boundary oracle: a vertex used by ANY cluster outside this group is a seam vertex. Group members
		//    are a CONTIGUOUS range of the level, so "inside" is an interval test -- no per-group mask buffer.
		const std::uint32_t GroupFirst = static_cast<std::uint32_t>(Plan.FirstChild);
		const std::uint32_t GroupLast  = static_cast<std::uint32_t>(Plan.FirstChild + Plan.ChildCount);
		for (std::size_t Local = 0; Local < LocalVertexCount; ++Local)
		{
			const std::span<const std::uint32_t> OwnerSpan = Owners.OwnersOf(Mesh.Vertices[Local].SourceIndex);
			for (const std::uint32_t Owner : OwnerSpan)
			{
				if (Owner < GroupFirst || Owner >= GroupLast)
				{
					Mesh.Vertices[Local].bLocked = true;
					break;
				}
			}
		}

		// ... and a vertex on an edge that only ONE group triangle uses is on the mesh / group border.
		{
			std::vector<std::uint64_t> EdgeKeys;
			EdgeKeys.reserve(LocalTriangles * 3u);
			for (std::size_t Triangle = 0; Triangle < LocalTriangles; ++Triangle)
			{
				for (std::size_t Corner = 0; Corner < 3u; ++Corner)
				{
					const std::uint32_t A = Mesh.Tris[Triangle * 3u + Corner];
					const std::uint32_t B = Mesh.Tris[Triangle * 3u + ((Corner + 1u) % 3u)];
					const std::uint32_t Low  = (std::min)(A, B);
					const std::uint32_t High = (std::max)(A, B);
					EdgeKeys.push_back((static_cast<std::uint64_t>(Low) << 32) | static_cast<std::uint64_t>(High));
				}
			}
			std::sort(EdgeKeys.begin(), EdgeKeys.end());
			std::size_t RunBegin = 0;
			while (RunBegin < EdgeKeys.size())
			{
				std::size_t RunEnd = RunBegin + 1u;
				while (RunEnd < EdgeKeys.size() && EdgeKeys[RunEnd] == EdgeKeys[RunBegin])
				{
					++RunEnd;
				}
				if (RunEnd - RunBegin == 1u)
				{
					Mesh.Vertices[static_cast<std::size_t>(EdgeKeys[RunBegin] >> 32)].bLocked = true;
					Mesh.Vertices[static_cast<std::size_t>(EdgeKeys[RunBegin] & 0xFFFFFFFFu)].bLocked = true;
				}
				RunBegin = RunEnd;
			}
		}

		// 3) Exponential normalization (`Cluster.cpp:466-482`): scale the group so its average triangle is
		//    ~0.25 units, which makes the quadric cost and every epsilon dimensionally stable from
		//    millimetres to kilometres. The scale is a POWER OF TWO, so scaling down after the solve is exact.
		double SurfaceArea = 0.0;
		for (std::size_t Triangle = 0; Triangle < LocalTriangles; ++Triangle)
		{
			const FVec3& P0 = Asset->Positions[Mesh.Vertices[Mesh.Tris[Triangle * 3u + 0u]].SourceIndex];
			const FVec3& P1 = Asset->Positions[Mesh.Vertices[Mesh.Tris[Triangle * 3u + 1u]].SourceIndex];
			const FVec3& P2 = Asset->Positions[Mesh.Vertices[Mesh.Tris[Triangle * 3u + 2u]].SourceIndex];
			SurfaceArea += 0.5 * static_cast<double>((P1 - P0).Cross(P2 - P0).Length());
		}
		const float TriangleSize = static_cast<float>(
			std::sqrt(SurfaceArea / static_cast<double>((std::max)(LocalTriangles, std::size_t{ 1u }))));
		const float PositionScale = NanoMeshQuadric::LosslessExponentScale(
			(std::max)(TriangleSize, 1.0e-6f), KDesiredTriangleSize);
		const float RcpPositionScale = 1.0f / PositionScale;

		for (FGroupVertex& Vertex : Mesh.Vertices)
		{
			Vertex.Position = Asset->Positions[Vertex.SourceIndex] * PositionScale;
		}

		// 4) Attribute + position quadrics, plus the edge-constraint quadrics (`Quadric.h:163-213`).
		Mesh.TriangleAlive.assign(LocalTriangles, 1u);
		Mesh.TrianglesOfVertex.assign(LocalVertexCount, {});
		Mesh.TriangleCountOfVertex.assign(LocalVertexCount, 0u);
		Mesh.AliveTriangles = static_cast<std::uint32_t>(LocalTriangles);

		// A UV-MIRRORED triangle (`Cluster.cpp:459-461`) is an attribute discontinuity: its three edges get an
		// edge-constraint quadric so the mirror seam is not smoothed across.
		std::vector<std::uint8_t> TriangleDiscontinuous(LocalTriangles, 0u);

		NanoMeshQuadric::FQuadricAttr TriangleQuadric; // reused per triangle: `AddTriangle` resets it
		for (std::size_t Triangle = 0; Triangle < LocalTriangles; ++Triangle)
		{
			const std::uint32_t I0 = Mesh.Tris[Triangle * 3u + 0u];
			const std::uint32_t I1 = Mesh.Tris[Triangle * 3u + 1u];
			const std::uint32_t I2 = Mesh.Tris[Triangle * 3u + 2u];
			const FVec3& P0 = Mesh.Vertices[I0].Position;
			const FVec3& P1 = Mesh.Vertices[I1].Position;
			const FVec3& P2 = Mesh.Vertices[I2].Position;

			const std::size_t Base0 = static_cast<std::size_t>(I0) * NumAttributes;
			const std::size_t Base1 = static_cast<std::size_t>(I1) * NumAttributes;
			const std::size_t Base2 = static_cast<std::size_t>(I2) * NumAttributes;

			TriangleQuadric.AddTriangle(P0, P1, P2, Mesh.Attributes.data() + Base0,
				Mesh.Attributes.data() + Base1, Mesh.Attributes.data() + Base2, AttributeWeights.data(),
				NumAttributes);
			Mesh.Vertices[I0].Quadric.AddPlain(TriangleQuadric);
			Mesh.Vertices[I1].Quadric.AddPlain(TriangleQuadric);
			Mesh.Vertices[I2].Quadric.AddPlain(TriangleQuadric);

			for (std::size_t StreamIndex = 0; StreamIndex < Streams.size(); ++StreamIndex)
			{
				const FNanoAttributeStream& Stream = Streams[StreamIndex];
				if (Stream.AttributeType != ENanoAttributeType::UV0
					&& Stream.AttributeType != ENanoAttributeType::UV1)
				{
					continue;
				}
				if (Stream.ComponentCount != 2u)
				{
					continue;
				}
				const std::size_t Offset = StreamComponentOffset[StreamIndex];
				const float Edge1X = Mesh.Attributes[Base1 + Offset + 0u] - Mesh.Attributes[Base0 + Offset + 0u];
				const float Edge1Y = Mesh.Attributes[Base1 + Offset + 1u] - Mesh.Attributes[Base0 + Offset + 1u];
				const float Edge2X = Mesh.Attributes[Base2 + Offset + 0u] - Mesh.Attributes[Base0 + Offset + 0u];
				const float Edge2Y = Mesh.Attributes[Base2 + Offset + 1u] - Mesh.Attributes[Base0 + Offset + 1u];
				const float SignedArea = 0.5f * (Edge1X * Edge2Y - Edge1Y * Edge2X);
				if (SignedArea < 0.0f)
				{
					TriangleDiscontinuous[Triangle] = 1u;
				}
			}

			const std::uint32_t Corners[3] = { I0, I1, I2 };
			for (const std::uint32_t Corner : Corners)
			{
				Mesh.TrianglesOfVertex[Corner].push_back(static_cast<std::uint32_t>(Triangle));
				Mesh.TriangleCountOfVertex[Corner] += 1u;
			}
		}

		// Edge constraints: an OPEN border edge (used once) must not be smoothed away, and neither must an
		// attribute-discontinuity edge. Both are what the plane quadrics alone cannot express
		// (`Quadric.h:163-213`, inserted exactly like `MeshSimplify.cpp:117-181`).
		{
			std::vector<std::uint64_t> EdgeKeys;
			std::vector<std::uint32_t> EdgeTriangle;
			EdgeKeys.reserve(LocalTriangles * 3u);
			EdgeTriangle.reserve(LocalTriangles * 3u);
			for (std::size_t Triangle = 0; Triangle < LocalTriangles; ++Triangle)
			{
				for (std::size_t Corner = 0; Corner < 3u; ++Corner)
				{
					const std::uint32_t A = Mesh.Tris[Triangle * 3u + Corner];
					const std::uint32_t B = Mesh.Tris[Triangle * 3u + ((Corner + 1u) % 3u)];
					const std::uint32_t Low  = (std::min)(A, B);
					const std::uint32_t High = (std::max)(A, B);
					EdgeKeys.push_back((static_cast<std::uint64_t>(Low) << 32) | static_cast<std::uint64_t>(High));
					EdgeTriangle.push_back(static_cast<std::uint32_t>(Triangle));
				}
			}

			std::vector<std::size_t> Order(EdgeKeys.size());
			for (std::size_t Index = 0; Index < Order.size(); ++Index)
			{
				Order[Index] = Index;
			}
			std::sort(Order.begin(), Order.end(),
				[&EdgeKeys](std::size_t Left, std::size_t Right)
				{
					if (EdgeKeys[Left] != EdgeKeys[Right])
					{
						return EdgeKeys[Left] < EdgeKeys[Right];
					}
					return Left < Right;
				});

			std::size_t RunBegin = 0;
			while (RunBegin < Order.size())
			{
				std::size_t RunEnd = RunBegin + 1u;
				while (RunEnd < Order.size() && EdgeKeys[Order[RunEnd]] == EdgeKeys[Order[RunBegin]])
				{
					++RunEnd;
				}
				const std::uint64_t Key      = EdgeKeys[Order[RunBegin]];
				const std::uint32_t A        = static_cast<std::uint32_t>(Key >> 32);
				const std::uint32_t B        = static_cast<std::uint32_t>(Key & 0xFFFFFFFFu);
				const std::uint32_t Triangle = EdgeTriangle[Order[RunBegin]];
				const std::size_t   TriBase  = static_cast<std::size_t>(Triangle) * 3u;

				const FVec3& P0 = Mesh.Vertices[A].Position;
				const FVec3& P1 = Mesh.Vertices[B].Position;
				const FVec3& Q0 = Mesh.Vertices[Mesh.Tris[TriBase + 0u]].Position;
				const FVec3& Q1 = Mesh.Vertices[Mesh.Tris[TriBase + 1u]].Position;
				const FVec3& Q2 = Mesh.Vertices[Mesh.Tris[TriBase + 2u]].Position;
				const FVec3  FaceCross = (Q1 - Q0).Cross(Q2 - Q0);
				const float  FaceLength = FaceCross.Length();
				if (FaceLength > KCollapseAreaEpsilon)
				{
					// `MeshSimplify.cpp:162-176`: the constraint weight is halved per incident side, so a seam
					// that is a discontinuity from BOTH sides costs the same as a one-sided border edge.
					float Weight = ((RunEnd - RunBegin) == 1u) ? KBorderEdgeWeight : 0.0f;
					for (std::size_t Incidence = RunBegin; Incidence < RunEnd; ++Incidence)
					{
						if (TriangleDiscontinuous[EdgeTriangle[Order[Incidence]]] != 0u)
						{
							Weight += KDiscontinuityEdgeWeight;
						}
					}
					if (Weight > 0.0f)
					{
						const FVec3 FaceNormal = FaceCross / FaceLength;
						const NanoMeshQuadric::FEdgeQuadric Edge =
							NanoMeshQuadric::FEdgeQuadric::Make(P0, P1, FaceNormal, Weight);
						Mesh.Vertices[A].Quadric.Pos.AddEdge(Edge, P0);
						Mesh.Vertices[B].Quadric.Pos.AddEdge(Edge, P1);
					}
				}
				RunBegin = RunEnd;
			}
		}

		const FVec3 GroupCenter = ComputeCentroid(Mesh);
		float       GroupRadius = 0.0f;
		for (const FGroupVertex& Vertex : Mesh.Vertices)
		{
			GroupRadius = (std::max)(GroupRadius, (Vertex.Position - GroupCenter).LengthSq());
		}
		GroupRadius = std::sqrt(GroupRadius);

		// 5) Collapse interior edges in quadric-cost order until the reduction target is met.
		std::uint32_t Target = static_cast<std::uint32_t>(
			std::lround(static_cast<double>(LocalTriangles) * (1.0 - static_cast<double>(Reduction))));
		Target = (std::max)(Target, (std::min)(static_cast<std::uint32_t>(LocalTriangles), KMinGroupTriangles));

		float MaxCost = 0.0f;
		for (int Pass = 0; Pass < KMaxCollapsePasses; ++Pass)
		{
			if (Mesh.AliveTriangles <= Target || IsCancelled())
			{
				break;
			}
			std::vector<FCollapseCandidate> Candidates = CollectCandidates(Mesh, GroupCenter, GroupRadius);
			if (Candidates.empty())
			{
				break;
			}
			bool bProgress = false;
			for (const FCollapseCandidate& Candidate : Candidates)
			{
				if (Mesh.AliveTriangles <= Target)
				{
					break;
				}
				float Applied = 0.0f;
				if (TryCollapse(Mesh, Candidate.Survivor, Candidate.Removed, Candidate.Position, Applied))
				{
					MaxCost   = (std::max)(MaxCost, Applied);
					bProgress = true;
				}
			}
			if (!bProgress)
			{
				break;
			}
		}
		// The quadric cost is a SQUARED distance in the NORMALIZED group space, so the object-space error is
		// `sqrt(cost)` scaled back down by the same power-of-two factor the geometry was scaled up by.
		Out.GroupError = std::sqrt((std::max)(MaxCost, 0.0f)) * RcpPositionScale;

		// 6) Materialize into the thread-private result.
		//
		// An UNMOVED vertex keeps its asset index (that is the zero-crack guarantee: the seam vertex is still
		// the same slot with the same float coordinates); a MOVED / merged vertex asks for a brand-new slot,
		// which the serial merge phase hands out in group order.
		std::vector<std::uint32_t> LocalToTagged(Mesh.Vertices.size(), KInvalidIndex);
		for (std::size_t Vertex = 0; Vertex < Mesh.Vertices.size(); ++Vertex)
		{
			const FGroupVertex& Working = Mesh.Vertices[Vertex];
			if (!Working.bAlive)
			{
				continue;
			}
			if (!Working.bMoved)
			{
				LocalToTagged[Vertex] = Working.SourceIndex;
				continue;
			}
			const std::uint32_t NewSlot = static_cast<std::uint32_t>(Out.NewPositions.size());
			Out.NewPositions.push_back(Working.Position * RcpPositionScale);
			for (std::size_t StreamIndex = 0; StreamIndex < Streams.size(); ++StreamIndex)
			{
				const FNanoAttributeStream& Stream = Streams[StreamIndex];
				const std::size_t           Offset = StreamComponentOffset[StreamIndex];
				std::vector<float>&         Target2 = Out.NewAttributes[StreamIndex];
				for (std::uint32_t Component = 0; Component < Stream.ComponentCount; ++Component)
				{
					Target2.push_back(
						Mesh.Attributes[static_cast<std::size_t>(Vertex) * NumAttributes + Offset + Component]);
				}
			}
			LocalToTagged[Vertex] = KNewVertexTag | NewSlot;
		}

		Out.Tris.reserve(static_cast<std::size_t>(Mesh.AliveTriangles) * 3u);
		for (std::size_t Triangle = 0; Triangle < LocalTriangles; ++Triangle)
		{
			if (Mesh.TriangleAlive[Triangle] == 0u)
			{
				continue;
			}
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				const std::uint32_t Tagged = LocalToTagged[Mesh.Tris[Triangle * 3u + Corner]];
				if (Tagged == KInvalidIndex)
				{
					Out = FGroupResult{};
					return;
				}
				Out.Tris.push_back(Tagged);
			}
		}

		// The joint sphere of the group: its INPUT vertices plus everything it produced (`ComputeGroupBounds`).
		std::vector<FVec3> Points;
		Points.reserve(Mesh.Vertices.size() + Out.NewPositions.size());
		for (const FGroupVertex& Vertex : Mesh.Vertices)
		{
			Points.push_back(Vertex.Position * RcpPositionScale);
		}
		for (const FVec3& Position : Out.NewPositions)
		{
			Points.push_back(Position);
		}
		Out.GroupBounds = MakeSphere(Points);
		Out.bValid      = !Out.Tris.empty();
	}

	[[nodiscard]] static FVec3 ComputeCentroid(const FSimplificationMesh& Mesh) noexcept
	{
		FVec3 Sum{};
		if (Mesh.Vertices.empty())
		{
			return Sum;
		}
		for (const FGroupVertex& Vertex : Mesh.Vertices)
		{
			Sum += Vertex.Position;
		}
		return Sum / static_cast<float>(Mesh.Vertices.size());
	}

	/// @brief Builds the cost-sorted collapse queue (a total order, so it is reproducible).
	///
	/// This is a priority queue with lazy invalidation: the list is built once per pass in ascending cost, and
	/// every entry is re-validated when it is popped because earlier collapses changed the topology underneath.
	///
	/// The COST is the Hoppe attribute quadric evaluated at the best of five candidate positions -- the two
	/// endpoints, the midpoint, the unconstrained optimum and the volume-constrained optimum -- with the edge
	/// segment as the last fallback. That is what makes a UV-dense or material-seam edge expensive instead of
	/// invisible.
	[[nodiscard]] std::vector<FCollapseCandidate> CollectCandidates(const FSimplificationMesh& Mesh,
		const FVec3& GroupCenter, float GroupRadius) const
	{
		std::vector<std::uint64_t> EdgeKeys;
		EdgeKeys.reserve(Mesh.Tris.size());
		for (std::size_t Triangle = 0; Triangle < Mesh.Tris.size() / 3u; ++Triangle)
		{
			if (Mesh.TriangleAlive[Triangle] == 0u)
			{
				continue;
			}
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				const std::uint32_t A = Mesh.Tris[Triangle * 3u + Corner];
				const std::uint32_t B = Mesh.Tris[Triangle * 3u + ((Corner + 1u) % 3u)];
				const std::uint32_t Low  = (std::min)(A, B);
				const std::uint32_t High = (std::max)(A, B);
				EdgeKeys.push_back((static_cast<std::uint64_t>(Low) << 32) | static_cast<std::uint64_t>(High));
			}
		}
		std::sort(EdgeKeys.begin(), EdgeKeys.end());

		std::vector<FCollapseCandidate> Candidates;
		std::size_t                     RunBegin = 0;
		while (RunBegin < EdgeKeys.size())
		{
			std::size_t RunEnd = RunBegin + 1u;
			while (RunEnd < EdgeKeys.size() && EdgeKeys[RunEnd] == EdgeKeys[RunBegin])
			{
				++RunEnd;
			}
			if (RunEnd - RunBegin != 2u)
			{
				RunBegin = RunEnd;
				continue; // an open border edge or a non-manifold fan is never collapsible
			}
			const std::uint32_t A = static_cast<std::uint32_t>(EdgeKeys[RunBegin] >> 32);
			const std::uint32_t B = static_cast<std::uint32_t>(EdgeKeys[RunBegin] & 0xFFFFFFFFu);
			RunBegin              = RunEnd;
			if (A == B || A >= Mesh.Vertices.size() || B >= Mesh.Vertices.size())
			{
				continue;
			}
			const FGroupVertex& VA = Mesh.Vertices[A];
			const FGroupVertex& VB = Mesh.Vertices[B];
			if (!VA.bAlive || !VB.bAlive || VA.bLocked || VB.bLocked)
			{
				continue; // the seam lock: a boundary vertex never moves and never disappears
			}

			NanoMeshQuadric::FQuadricAttr Merged = VA.Quadric;
			Merged.AddPlain(VB.Quadric);

			const std::size_t BaseA = static_cast<std::size_t>(A) * NumAttributes;

			FCollapseCandidate Candidate;
			Candidate.Survivor = A;
			Candidate.Removed  = B;
			Candidate.Cost     = std::numeric_limits<float>::max();
			Candidate.Position = VA.Position;

			// Hoisted OUT of the lambda: a member access inside a lambda with an explicit capture list is an
			// implicit `this` capture (C3493 under /W4), and the weight table is immutable for the whole
			// simplification, so a plain data pointer captures exactly the same state with no `this`.
			const float* const AttributeWeightData = AttributeWeights.data();

			const auto Consider = [&Merged, &Candidate, &Mesh, &GroupCenter, GroupRadius,
									  BaseA, AttributeWeightData](const FVec3& Point) -> void
			{
				if (!IsFinite(Point))
				{
					return;
				}
				if ((Point - GroupCenter).LengthSq() > GroupRadius * GroupRadius * 4.0f + 1.0e-6f)
				{
					return; // never trust a quadric solution that leaves the neighbourhood
				}
				const float Evaluate = static_cast<float>(Merged.Evaluate(Point,
					Mesh.Attributes.data() + BaseA, AttributeWeightData));
				if (Evaluate < Candidate.Cost)
				{
					Candidate.Cost     = Evaluate;
					Candidate.Position = Point;
				}
			};

			Consider(VA.Position);
			Consider(VB.Position);
			Consider((VA.Position + VB.Position) * 0.5f);

			NanoMeshQuadric::FQuadricAttrOptimizer Optimizer;
			Optimizer.AddQuadric(VA.Quadric, AttributeWeights.data());
			Optimizer.AddQuadric(VB.Quadric, AttributeWeights.data());
			FVec3 Optimal;
			if (Optimizer.OptimizeVolume(Optimal) || Optimizer.Optimize(Optimal))
			{
				Consider(Optimal);
			}
			FVec3 Linear;
			if (Optimizer.OptimizeLinear(VA.Position, VB.Position, Linear))
			{
				Consider(Linear);
			}

			if (!(Candidate.Cost < std::numeric_limits<float>::max()))
			{
				continue;
			}
			Candidates.push_back(Candidate);
		}

		std::sort(Candidates.begin(), Candidates.end(),
			[](const FCollapseCandidate& Left, const FCollapseCandidate& Right)
			{
				if (Left.Cost != Right.Cost)
				{
					return Left.Cost < Right.Cost;
				}
				if (Left.Survivor != Right.Survivor)
				{
					return Left.Survivor < Right.Survivor;
				}
				return Left.Removed < Right.Removed;
			});
		return Candidates;
	}

	/// @brief Validates and applies ONE half-edge collapse `Removed -> Survivor` at `Target`.
	///
	/// Rejected (returns false, mesh untouched) when: either endpoint is locked or dead, the edge is not shared
	/// by exactly two triangles, the link condition fails, a triangle would degenerate or flip, or a LOCKED
	/// vertex would lose its last incident triangle (the crack guard).
	bool TryCollapse(FSimplificationMesh& Mesh, std::uint32_t Survivor, std::uint32_t Removed,
		const FVec3& Target, float& OutCost) const
	{
		OutCost = 0.0f;
		if (Survivor == Removed || Survivor >= Mesh.Vertices.size() || Removed >= Mesh.Vertices.size())
		{
			return false;
		}
		FGroupVertex& SurvivorVertex = Mesh.Vertices[Survivor];
		FGroupVertex& RemovedVertex  = Mesh.Vertices[Removed];
		if (!SurvivorVertex.bAlive || !RemovedVertex.bAlive || SurvivorVertex.bLocked
			|| RemovedVertex.bLocked)
		{
			return false;
		}

		std::vector<std::uint32_t> Touched;
		for (const std::uint32_t Triangle : Mesh.TrianglesOfVertex[Survivor])
		{
			if (Mesh.TriangleAlive[Triangle] != 0u)
			{
				Touched.push_back(Triangle);
			}
		}
		for (const std::uint32_t Triangle : Mesh.TrianglesOfVertex[Removed])
		{
			if (Mesh.TriangleAlive[Triangle] != 0u)
			{
				Touched.push_back(Triangle);
			}
		}
		std::sort(Touched.begin(), Touched.end());
		Touched.erase(std::unique(Touched.begin(), Touched.end()), Touched.end());
		if (Touched.empty())
		{
			return false;
		}

		std::vector<std::uint32_t> Shared;
		std::vector<std::uint32_t> Remapped;
		for (const std::uint32_t Triangle : Touched)
		{
			const std::size_t Base = static_cast<std::size_t>(Triangle) * 3u;
			bool bHasSurvivor = false;
			bool bHasRemoved  = false;
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				bHasSurvivor = bHasSurvivor || (Mesh.Tris[Base + Corner] == Survivor);
				bHasRemoved  = bHasRemoved || (Mesh.Tris[Base + Corner] == Removed);
			}
			if (bHasSurvivor && bHasRemoved)
			{
				Shared.push_back(Triangle);
			}
			else
			{
				Remapped.push_back(Triangle);
			}
		}
		if (Shared.size() != 2u)
		{
			return false; // interior manifold edge only
		}

		std::vector<std::uint32_t> Thirds;
		for (const std::uint32_t Triangle : Shared)
		{
			const std::size_t Base = static_cast<std::size_t>(Triangle) * 3u;
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				const std::uint32_t Vertex = Mesh.Tris[Base + Corner];
				if (Vertex != Survivor && Vertex != Removed)
				{
					Thirds.push_back(Vertex);
				}
			}
		}
		if (Thirds.size() != 2u || Thirds[0] == Thirds[1])
		{
			return false;
		}

		std::vector<std::uint32_t> NeighboursSurvivor;
		std::vector<std::uint32_t> NeighboursRemoved;
		for (const std::uint32_t Triangle : Touched)
		{
			const std::size_t Base = static_cast<std::size_t>(Triangle) * 3u;
			bool bHasSurvivor = false;
			bool bHasRemoved  = false;
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				bHasSurvivor = bHasSurvivor || (Mesh.Tris[Base + Corner] == Survivor);
				bHasRemoved  = bHasRemoved || (Mesh.Tris[Base + Corner] == Removed);
			}
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				const std::uint32_t Vertex = Mesh.Tris[Base + Corner];
				if (Vertex == Survivor || Vertex == Removed)
				{
					continue;
				}
				if (bHasSurvivor)
				{
					NeighboursSurvivor.push_back(Vertex);
				}
				if (bHasRemoved)
				{
					NeighboursRemoved.push_back(Vertex);
				}
			}
		}
		std::sort(NeighboursSurvivor.begin(), NeighboursSurvivor.end());
		NeighboursSurvivor.erase(std::unique(NeighboursSurvivor.begin(), NeighboursSurvivor.end()),
			NeighboursSurvivor.end());
		std::sort(NeighboursRemoved.begin(), NeighboursRemoved.end());
		NeighboursRemoved.erase(std::unique(NeighboursRemoved.begin(), NeighboursRemoved.end()),
			NeighboursRemoved.end());
		{
			std::vector<std::uint32_t> Common;
			std::set_intersection(NeighboursSurvivor.begin(), NeighboursSurvivor.end(),
				NeighboursRemoved.begin(), NeighboursRemoved.end(), std::back_inserter(Common));
			for (const std::uint32_t Vertex : Common)
			{
				if (Vertex != Thirds[0] && Vertex != Thirds[1])
				{
					return false;
				}
			}
		}

		for (const std::uint32_t Triangle : Remapped)
		{
			const std::size_t Base = static_cast<std::size_t>(Triangle) * 3u;
			FVec3 OldPoints[3];
			FVec3 NewPoints[3];
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				const std::uint32_t Vertex = Mesh.Tris[Base + Corner];
				OldPoints[Corner] = Mesh.Vertices[Vertex].Position;
				NewPoints[Corner] = (Vertex == Survivor) ? Target : Mesh.Vertices[Vertex].Position;
			}
			const FVec3 NewCross = (NewPoints[1] - NewPoints[0]).Cross(NewPoints[2] - NewPoints[0]);
			if (!(NewCross.Length() > KCollapseAreaEpsilon))
			{
				return false;
			}
			const FVec3 OldCross = (OldPoints[1] - OldPoints[0]).Cross(OldPoints[2] - OldPoints[0]);
			if (OldCross.Length() > KCollapseAreaEpsilon && OldCross.Dot(NewCross) <= KCollapseFlipDot)
			{
				return false;
			}
		}

		for (const std::uint32_t Third : Thirds)
		{
			if (Mesh.Vertices[Third].bLocked && Mesh.TriangleCountOfVertex[Third] <= 1u)
			{
				return false;
			}
		}

		// ── commit ──────────────────────────────────────────────────────────────────────────────
		const FVec3 PreviousPosition = SurvivorVertex.Position;
		const FVec3 RemovedPosition  = RemovedVertex.Position;
		SurvivorVertex.Position      = Target;
		SurvivorVertex.Quadric.AddPlain(RemovedVertex.Quadric);
		if (!SamePosition(Target, PreviousPosition))
		{
			SurvivorVertex.bMoved = true;
		}
		if (SurvivorVertex.bMoved)
		{
			// The attributes at the new position are SOLVED by the merged quadric (Hoppe), with the
			// `DiscreteDominant` fallback for every zero-weight (discrete) component.
			WriteCollapsedAttributes(Mesh, Survivor, Removed, PreviousPosition, RemovedPosition);
		}

		for (const std::uint32_t Triangle : Shared)
		{
			Mesh.TriangleAlive[Triangle] = 0u;
			Mesh.AliveTriangles -= 1u;
			const std::size_t Base = static_cast<std::size_t>(Triangle) * 3u;
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				const std::uint32_t Vertex = Mesh.Tris[Base + Corner];
				Mesh.TriangleCountOfVertex[Vertex] -= 1u;
			}
		}

		for (const std::uint32_t Triangle : Remapped)
		{
			const std::size_t Base = static_cast<std::size_t>(Triangle) * 3u;
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				if (Mesh.Tris[Base + Corner] == Removed)
				{
					Mesh.Tris[Base + Corner] = Survivor;
					Mesh.TriangleCountOfVertex[Survivor] += 1u;
					Mesh.TriangleCountOfVertex[Removed] -= 1u;
				}
			}
		}

		Mesh.TrianglesOfVertex[Survivor].insert(Mesh.TrianglesOfVertex[Survivor].end(),
			Mesh.TrianglesOfVertex[Removed].begin(), Mesh.TrianglesOfVertex[Removed].end());
		Mesh.TrianglesOfVertex[Removed].clear();
		Mesh.Vertices[Removed].bAlive = false;

		const double Applied = SurvivorVertex.Quadric.Pos.Evaluate(Target);
		OutCost = static_cast<float>((Applied > 0.0) ? Applied : 0.0);
		return true;
	}

	/// @brief Writes the collapsed vertex's attributes: quadric-solved, with a discrete fallback.
	///
	/// Per stream:
	///   - every component with a NON-ZERO weight is solved by `CalcAttributesAndEvaluate`, i.e. it is the
	///     value that minimizes the attribute error at the new position (this is what keeps a UV seam's value
	///     instead of blending across it);
	///   - every component with weight `0` (`BoneIndices`, `BoneWeights`, anything `DiscreteDominant`) is
	///     copied wholesale from the DOMINANT endpoint, so an id is never averaged into a non-id;
	///   - `NormalizedVec3` / `TangentVec4` directions are re-normalized afterwards (the solve does not
	///     constrain the length), and a tangent keeps the dominant endpoint's handedness.
	void WriteCollapsedAttributes(FSimplificationMesh& Mesh, std::size_t Survivor, std::size_t Removed,
		const FVec3& SurvivorPosition, const FVec3& RemovedPosition) const
	{
		if (NumAttributes == 0u)
		{
			return;
		}
		const std::size_t BaseS = Survivor * NumAttributes;
		const std::size_t BaseR = Removed * NumAttributes;
		const FVec3       Delta = RemovedPosition - SurvivorPosition;
		const float       DeltaLengthSq = Delta.LengthSq();
		// The blend weight is the projection of the NEW position onto the (pre-collapse) edge: a collapse that
		// lands on A keeps A's payload, one that lands on B takes B's, a midpoint is exactly 0.5. It only
		// decides which endpoint is DOMINANT (i.e. which one a discrete attribute is copied from).
		const float WeightB =
			(DeltaLengthSq > 1.0e-12f)
			? ClampF((Mesh.Vertices[Survivor].Position - SurvivorPosition).Dot(Delta) / DeltaLengthSq, 0.0f,
				1.0f)
			: 0.0f;
		const bool bDominantIsSurvivor = WeightB < 0.5f;

		// The solved values land in a scratch block first: `Mesh.Attributes` is about to be overwritten in
		// place, and the discrete fallback still has to read the ORIGINAL endpoints.
		std::vector<float> Solved(NumAttributes, 0.0f);
		std::copy_n(Mesh.Attributes.begin() + static_cast<std::ptrdiff_t>(BaseS), NumAttributes,
			Solved.begin());
		// The in-place write below destroys the survivor's row, and a `Linear` stream's clamp needs BOTH
		// endpoints of the collapse edge to know the admissible interval, so keep the original here.
		std::vector<float> SurvivorOriginal(Solved);

		NanoMeshQuadric::FQuadricAttr Merged = Mesh.Vertices[Survivor].Quadric;
		Merged.AddPlain(Mesh.Vertices[Removed].Quadric);
		(void)Merged.CalcAttributesAndEvaluate(Mesh.Vertices[Survivor].Position, Solved.data(),
			AttributeWeights.data());

		// Snapshot the dominant endpoint BEFORE the in-place write destroys it.
		const std::vector<float>& Source = Mesh.Attributes;
		std::vector<float> Dominant(NumAttributes, 0.0f);
		for (std::uint32_t Component = 0; Component < NumAttributes; ++Component)
		{
			Dominant[Component] = bDominantIsSurvivor ? Source[BaseS + Component] : Source[BaseR + Component];
		}

		for (std::size_t StreamIndex = 0; StreamIndex < Streams.size(); ++StreamIndex)
		{
			const FNanoAttributeStream& Stream = Streams[StreamIndex];
			if (Stream.ComponentCount == 0u)
			{
				continue;
			}
			const std::size_t Offset = StreamComponentOffset[StreamIndex];
			for (std::uint32_t Component = 0; Component < Stream.ComponentCount; ++Component)
			{
				const std::size_t Slot = Offset + Component;
				float             Value = (AttributeWeights[Slot] == 0.0f) ? Dominant[Slot] : Solved[Slot];
				if (Stream.InterpolationType == ENanoInterpolationType::Linear)
				{
					// Hoppe's quadric SOLVES the attributes instead of lerping them, so its answer can land
					// outside the two endpoints' value interval. A `Linear` stream (UV0 / UV1 / colour /
					// custom) has no reason to leave the hull of the values it was built from, so the
					// solution is projected back onto the edge's per-component interval. Directions are NOT
					// clamped here: they are re-normalized below, which is the correct post-process for them.
					const float EndpointA = SurvivorOriginal[Slot];
					const float EndpointB = Source[BaseR + Slot];
					const float Low       = (std::min)(EndpointA, EndpointB);
					const float High      = (std::max)(EndpointA, EndpointB);
					Value                 = ClampF(Value, Low, High);
				}
				Mesh.Attributes[BaseS + Slot] = Value;
			}

			// Post-process the semantic: a direction stays unit length, a tangent keeps its handedness.
			if (Stream.InterpolationType == ENanoInterpolationType::NormalizedVec3
				&& Stream.ComponentCount >= 3u)
			{
				const FVec3 EndpointA{ Dominant[Offset + 0u], Dominant[Offset + 1u], Dominant[Offset + 2u] };
				const FVec3 Blended{ Mesh.Attributes[BaseS + Offset + 0u],
					Mesh.Attributes[BaseS + Offset + 1u], Mesh.Attributes[BaseS + Offset + 2u] };
				const FVec3 Unit = NormalizeOrFallback(Blended, EndpointA);
				Mesh.Attributes[BaseS + Offset + 0u] = Unit.X;
				Mesh.Attributes[BaseS + Offset + 1u] = Unit.Y;
				Mesh.Attributes[BaseS + Offset + 2u] = Unit.Z;
			}
			else if (Stream.InterpolationType == ENanoInterpolationType::TangentVec4
				&& Stream.ComponentCount == 4u)
			{
				const FVec3 EndpointA{ Dominant[Offset + 0u], Dominant[Offset + 1u], Dominant[Offset + 2u] };
				const FVec3 Blended{ Mesh.Attributes[BaseS + Offset + 0u],
					Mesh.Attributes[BaseS + Offset + 1u], Mesh.Attributes[BaseS + Offset + 2u] };
				const FVec3 Unit = NormalizeOrFallback(Blended, EndpointA);
				Mesh.Attributes[BaseS + Offset + 0u] = Unit.X;
				Mesh.Attributes[BaseS + Offset + 1u] = Unit.Y;
				Mesh.Attributes[BaseS + Offset + 2u] = Unit.Z;
				Mesh.Attributes[BaseS + Offset + 3u] = Dominant[Offset + 3u];
			}
		}
	}

	// ── the deterministic merge of one group's private result ────────────────────────────────────

	/// @brief Turns one `FGroupResult` into asset slots and parent clusters (called in group order).
	void MergeGroupResult(FGroupResult& Result, float MonotonicError, std::uint32_t ParentLodLevel,
		std::uint32_t GeneratingGroupIndex, std::vector<FWorkingCluster>& OutNextLevel)
	{
		// 1) Hand out the group's new asset slots (contiguous, in the order the group asked for them).
		const std::uint32_t NewBase = static_cast<std::uint32_t>(Asset->Positions.size());
		for (std::size_t Slot = 0; Slot < Result.NewPositions.size(); ++Slot)
		{
			Asset->Positions.push_back(Result.NewPositions[Slot]);
			for (std::size_t StreamIndex = 0; StreamIndex < Streams.size(); ++StreamIndex)
			{
				const std::uint32_t Count = Streams[StreamIndex].ComponentCount;
				const std::size_t   Begin = Slot * Count;
				Streams[StreamIndex].Data.insert(Streams[StreamIndex].Data.end(),
					Result.NewAttributes[StreamIndex].begin() + static_cast<std::ptrdiff_t>(Begin),
					Result.NewAttributes[StreamIndex].begin() + static_cast<std::ptrdiff_t>(Begin + Count));
			}
		}

		// 2) Resolve the tags into real global indices.
		std::vector<std::uint32_t> GlobalTris;
		GlobalTris.reserve(Result.Tris.size());
		for (const std::uint32_t Tagged : Result.Tris)
		{
			if ((Tagged & KNewVertexTag) != 0u)
			{
				GlobalTris.push_back(NewBase + (Tagged & ~KNewVertexTag));
			}
			else
			{
				GlobalTris.push_back(Tagged);
			}
		}

		// 3) Spatial order inside the group, then chunk into parent clusters of legal size.
		const std::vector<std::uint32_t> SortedParent = SortTrianglesSpatially(GlobalTris, Result.GroupBounds);
		std::vector<std::vector<std::uint32_t>> Chunks;
		ChunkTriangles(SortedParent, MaxTriangles, MaxVertices, Chunks);

		for (std::vector<std::uint32_t>& Chunk : Chunks)
		{
			const std::uint32_t ClusterIndex = EmitCluster(Chunk, ParentLodLevel);
			FNanoCluster&       Cluster      = Asset->Clusters[ClusterIndex];
			Cluster.SelfError         = MonotonicError;
			Cluster.ParentBounds      = Result.GroupBounds;
			Cluster.GeneratingGroupId = GeneratingGroupIndex;
			Cluster.GroupId           = KNanoMeshInvalidGroup;

			FWorkingCluster Working;
			Working.Tris         = std::move(Chunk);
			Working.ClusterIndex = ClusterIndex;
			OutNextLevel.push_back(std::move(Working));
		}
	}

	// ── the streaming page table ────────────────────────────────────────────────────────────────

	/// @brief Re-packs `Clusters` / `Indices` into the deterministic page order, emits `Pages` + `GroupParts`.
	///
	/// Two hard constraints, both enforced by construction:
	///   - `FNanoClusterGroup::FirstCluster` describes its children as one contiguous run, so a page boundary
	///     must fall at a group boundary UNLESS `bAllowGroupsToSpanPages` is on -- in which case every group
	///     additionally publishes one `FNanoMeshGroupPart` per page it touches (NM-03);
	///   - the leading `RootPageCount` pages are the permanently resident ones, each inside
	///     `MaxRootPageBytes` (measured with `NanoMeshEncoder::EstimateResidentBytes`, an upper bound on the
	///     encoded page), so the resident footprint has an explicit ceiling instead of "every top-level
	///     cluster, however many there are".
	///
	/// Order: the root page(s) first (the coarsest level), then pages from `LodCount - 2` down to 0, i.e.
	/// coarse to fine. Within a level the clusters keep their spatial (Morton) order.
	void BuildPageTable(std::uint32_t MaxClustersPerPage)
	{
		Asset->Pages.clear();
		Asset->GroupParts.clear();
		Asset->RootPageCount = 0;
		if (Asset->Clusters.empty() || Asset->Indices.empty() || Asset->LodCount == 0u)
		{
			return;
		}

		const std::uint32_t                     LodCount = Asset->LodCount;
		std::vector<std::vector<std::uint32_t>> PageClusters;

		// ── the Root Pages: the coarsest level, chunked so each page fits the resident budget ──
		{
			std::vector<std::uint32_t> Root;
			for (std::uint32_t Index = 0; Index < Asset->Clusters.size(); ++Index)
			{
				if (Asset->Clusters[Index].LodLevel + 1u >= LodCount)
				{
					Root.push_back(Index);
				}
			}
			if (Root.empty())
			{
				// Defensive: a cooked DAG always has a top-level cluster, but never break the "a Root Page
				// always exists" invariant -- promoting the coarsest cluster keeps the object pop-free.
				std::uint32_t Coarsest = 0;
				for (std::uint32_t Index = 1; Index < Asset->Clusters.size(); ++Index)
				{
					if (Asset->Clusters[Index].LodLevel > Asset->Clusters[Coarsest].LodLevel)
					{
						Coarsest = Index;
					}
				}
				Root.push_back(Coarsest);
			}

			std::vector<std::uint32_t> Current;
			std::uint64_t              CurrentBytes = 0u;
			for (const std::uint32_t ClusterIndex : Root)
			{
				FNanoMeshPageDesc Probe;
				Probe.FirstCluster = ClusterIndex;
				Probe.ClusterCount = 1u;
				Probe.IndexCount   = Asset->Clusters[ClusterIndex].IndexCount;
				const std::uint64_t ClusterBytes = NanoMeshEncoder::EstimateResidentBytes(*Asset, Probe);
				if (!Current.empty() && CurrentBytes + ClusterBytes > MaxRootPageBytes)
				{
					PageClusters.push_back(std::move(Current));
					Current.clear();
					CurrentBytes = 0u;
				}
				Current.push_back(ClusterIndex);
				CurrentBytes += ClusterBytes;
			}
			if (!Current.empty())
			{
				PageClusters.push_back(std::move(Current));
			}
			Asset->RootPageCount = static_cast<std::uint32_t>(PageClusters.size());
		}

		// ── Pages: coarse -> fine, chunked at GROUP boundaries unless the caller allowed spanning ──
		for (std::uint32_t LevelPlusOne = LodCount - 1u; LevelPlusOne-- > 0u;)
		{
			const std::uint32_t PageLodLevel = LevelPlusOne;

			std::vector<std::uint32_t> Current;
			std::uint32_t              LastGroup = KNanoMeshInvalidGroup;
			for (std::uint32_t Index = 0; Index < Asset->Clusters.size(); ++Index)
			{
				const FNanoCluster& Cluster = Asset->Clusters[Index];
				if (Cluster.LodLevel != PageLodLevel)
				{
					continue;
				}
				const bool bSameGroupRun = !bAllowGroupsToSpanPages && !Current.empty()
					&& Cluster.GroupId != KNanoMeshInvalidGroup && Cluster.GroupId == LastGroup;
				if (!Current.empty() && !bSameGroupRun && Current.size() >= MaxClustersPerPage)
				{
					PageClusters.push_back(std::move(Current));
					Current.clear();
				}
				Current.push_back(Index);
				LastGroup = Cluster.GroupId;
			}
			if (!Current.empty())
			{
				PageClusters.push_back(std::move(Current));
			}
		}

		// ── the permutation, validated BEFORE a single byte is written ────────────────────────
		std::vector<std::uint32_t> OldToNew(Asset->Clusters.size(), KInvalidIndex);
		{
			std::uint32_t NewIndex = 0;
			for (const std::vector<std::uint32_t>& Page : PageClusters)
			{
				for (const std::uint32_t Old : Page)
				{
					OldToNew[Old] = NewIndex++;
				}
			}
			if (NewIndex != Asset->Clusters.size())
			{
				return; // a page table that lost a cluster would be a silent hole: keep the flat asset
			}
			if (!bAllowGroupsToSpanPages)
			{
				for (const FNanoClusterGroup& Group : Asset->Groups)
				{
					std::uint32_t First = KInvalidIndex;
					std::uint32_t Last  = 0;
					for (std::uint32_t Member = 0; Member < Group.ClusterCount; ++Member)
					{
						const std::uint32_t Mapped = OldToNew[Group.FirstCluster + Member];
						if (Mapped == KInvalidIndex)
						{
							return;
						}
						First = (std::min)(First, Mapped);
						Last  = (std::max)(Last, Mapped);
					}
					if (First != KInvalidIndex && Last - First + 1u != Group.ClusterCount)
					{
						return; // a SPLIT group: do not repack at all, the flat asset stays correct
					}
				}
			}
		}

		// ── Re-pack the cluster table and the index array in page order ──────────────────────
		std::vector<FNanoCluster>  NewClusters;
		std::vector<std::uint32_t> NewIndices;
		NewClusters.reserve(Asset->Clusters.size());
		NewIndices.reserve(Asset->Indices.size());

		std::uint32_t              NextFirstCluster = 0;
		for (const std::vector<std::uint32_t>& Page : PageClusters)
		{
			FNanoMeshPageDesc Descriptor;
			Descriptor.PageIndex    = static_cast<std::uint32_t>(Asset->Pages.size());
			Descriptor.FirstCluster = NextFirstCluster;
			Descriptor.ClusterCount = static_cast<std::uint32_t>(Page.size());
			Descriptor.bIsRootPage  = (Descriptor.PageIndex < Asset->RootPageCount) ? 1u : 0u;
			Descriptor.MinLodLevel  = KInvalidIndex;

			std::uint32_t MinVertex = KInvalidIndex;
			std::uint32_t MaxVertex = 0;
			for (const std::uint32_t Old : Page)
			{
				FNanoCluster        Cluster     = Asset->Clusters[Old];
				const std::uint32_t SourceFirst = Cluster.FirstIndex;
				const std::uint32_t SourceCount = Cluster.IndexCount;

				Cluster.FirstIndex  = static_cast<std::uint32_t>(NewIndices.size());
				Cluster.PageIndex   = Descriptor.PageIndex;
				NewIndices.insert(NewIndices.end(),
					Asset->Indices.begin() + static_cast<std::ptrdiff_t>(SourceFirst),
					Asset->Indices.begin() + static_cast<std::ptrdiff_t>(SourceFirst + SourceCount));
				for (std::uint32_t Corner = 0; Corner < SourceCount; ++Corner)
				{
					const std::uint32_t Vertex = Asset->Indices[SourceFirst + Corner];
					MinVertex = (std::min)(MinVertex, Vertex);
					MaxVertex = (std::max)(MaxVertex, Vertex);
				}

				Descriptor.MinLodLevel = (std::min)(Descriptor.MinLodLevel, Cluster.LodLevel);
				Descriptor.MaxLodLevel = (std::max)(Descriptor.MaxLodLevel, Cluster.LodLevel);
				NewClusters.push_back(Cluster);
			}

			if (Descriptor.ClusterCount > 0u)
			{
				const FNanoCluster& First = NewClusters[Descriptor.FirstCluster];
				const FNanoCluster& Last =
					NewClusters[Descriptor.FirstCluster + Descriptor.ClusterCount - 1u];
				Descriptor.FirstIndex = First.FirstIndex;
				Descriptor.IndexCount = (Last.FirstIndex + Last.IndexCount) - First.FirstIndex;
			}
			if (Descriptor.ClusterCount == 0u || Descriptor.IndexCount == 0u || MinVertex == KInvalidIndex)
			{
				return; // an EMPTY page is not a page: keep the flat asset rather than emit a hole
			}
			Descriptor.FirstVertex = MinVertex;
			Descriptor.VertexCount = (MaxVertex - MinVertex) + 1u;
			Descriptor.MinLodLevel = (Descriptor.MinLodLevel == KInvalidIndex) ? 0u : Descriptor.MinLodLevel;
			// `FileOffset` / `ByteSize` are the CODEC's business: an in-memory asset has no file bytes, and a
			// v3 payload reports its compressed page size through `DiskBytes` / `GpuBytes` instead.
			Descriptor.FileOffset = 0;
			Descriptor.ByteSize   = static_cast<std::uint64_t>(Descriptor.IndexCount) * sizeof(std::uint32_t);
			Asset->Pages.push_back(Descriptor);
			NextFirstCluster += Descriptor.ClusterCount;
		}

		// ── Commit: the tiling invariants must hold exactly, or nothing is repacked ──────────
		{
			std::uint64_t TotalClusters = 0;
			std::uint64_t TotalIndices  = 0;
			for (std::uint32_t Slot = 0; Slot < Asset->Pages.size(); ++Slot)
			{
				const FNanoMeshPageDesc& Page = Asset->Pages[Slot];
				if (Page.FirstCluster != TotalClusters)
				{
					Asset->Pages.clear();
					Asset->GroupParts.clear();
					Asset->RootPageCount = 0;
					return;
				}
				TotalClusters += Page.ClusterCount;
				TotalIndices += Page.IndexCount;
				if (Slot > 0u && Page.FirstIndex != TotalIndices - Page.IndexCount)
				{
					Asset->Pages.clear();
					Asset->GroupParts.clear();
					Asset->RootPageCount = 0;
					return;
				}
			}
			if (TotalClusters != NewClusters.size() || TotalIndices != NewIndices.size())
			{
				Asset->Pages.clear();
				Asset->GroupParts.clear();
				Asset->RootPageCount = 0;
				return;
			}
		}

		Asset->Clusters = std::move(NewClusters);
		Asset->Indices  = std::move(NewIndices);
		for (FNanoClusterGroup& Group : Asset->Groups)
		{
			if (Group.ClusterCount == 0u)
			{
				continue;
			}
			// Validated above (in the non-spanning case): every member maps into one contiguous run, in order.
			Group.FirstCluster = OldToNew[Group.FirstCluster];
		}

		// ── the group parts: one page-local slice per (group, page) pair, ascending ──────────
		{
			std::vector<FNanoMeshGroupPart> Parts;
			bool                            bPartsValid = true;
			for (FNanoClusterGroup& Group : Asset->Groups)
			{
				Group.FirstPart = KNanoMeshInvalidPart;
				Group.PartCount = 0u;
				if (Group.ClusterCount == 0u)
				{
					continue;
				}
				const std::uint32_t FirstPart = static_cast<std::uint32_t>(Parts.size());
				std::uint32_t       RunPage   = KInvalidIndex;
				std::uint32_t       RunFirst  = 0u;
				std::uint32_t       RunCount  = 0u;
				bool                bGroupOk  = true;
				for (std::uint32_t Member = 0; Member < Group.ClusterCount; ++Member)
				{
					const std::uint32_t ClusterSlot = Group.FirstCluster + Member;
					if (ClusterSlot >= Asset->Clusters.size())
					{
						bGroupOk = false;
						break;
					}
					const std::uint32_t Page = Asset->Clusters[ClusterSlot].PageIndex;
					if (Page >= Asset->Pages.size())
					{
						bGroupOk = false;
						break;
					}
					if (Page != RunPage)
					{
						if (RunCount > 0u && RunPage < Asset->Pages.size())
						{
							FNanoMeshGroupPart Part;
							Part.PageIndex          = RunPage;
							Part.FirstClusterInPage = RunFirst - Asset->Pages[RunPage].FirstCluster;
							Part.ClusterCount       = RunCount;
							Parts.push_back(Part);
						}
						RunPage  = Page;
						RunFirst = ClusterSlot;
						RunCount = 0u;
					}
					++RunCount;
				}
				if (bGroupOk && RunCount > 0u && RunPage < Asset->Pages.size())
				{
					FNanoMeshGroupPart Part;
					Part.PageIndex          = RunPage;
					Part.FirstClusterInPage = RunFirst - Asset->Pages[RunPage].FirstCluster;
					Part.ClusterCount       = RunCount;
					Parts.push_back(Part);
				}
				if (!bGroupOk)
				{
					// Roll the half-built slices of THIS group back before giving up.
					Parts.resize(FirstPart);
					bPartsValid = false;
				}
				const std::uint32_t PartCount = static_cast<std::uint32_t>(Parts.size()) - FirstPart;
				if (!bPartsValid || PartCount == 0u || PartCount > KNanoMeshMaxGroupParts)
				{
					// A group with no page slice is a broken layout: drop the whole part table (a consumer then
					// falls back to `FirstCluster` / `ClusterCount`) instead of publishing a lie.
					bPartsValid = false;
					break;
				}
				Group.FirstPart = FirstPart;
				Group.PartCount = PartCount;
			}
			if (!bPartsValid)
			{
				Parts.clear();
				for (FNanoClusterGroup& Reset : Asset->Groups)
				{
					Reset.FirstPart = KNanoMeshInvalidPart;
					Reset.PartCount = 0u;
				}
			}
			Asset->GroupParts = std::move(Parts);
		}

		// ── the per-page v3 planning numbers (build-time, so a pool need not open the file) ──
		const std::uint32_t AuxStreams = NanoMeshEncoder::CountAuxStreams(*Asset);
		for (FNanoMeshPageDesc& Page : Asset->Pages)
		{
			NanoMeshEncoder::FPagePlan Plan;
			if (!NanoMeshEncoder::PlanPage(*Asset, Page, AuxStreams, Plan))
			{
				continue; // leave the derived fields at 0: the codec recomputes them when it encodes
			}
			Page.DiskBytes             = Plan.DiskBytes;
			Page.GpuBytes              = Plan.GpuBytes;
			Page.QuantizationPrecision = Plan.Precision;
			Page.NumBitsX              = Plan.Bits[0];
			Page.NumBitsY              = Plan.Bits[1];
			Page.NumBitsZ              = Plan.Bits[2];
			Page.QuantMinX             = static_cast<std::int32_t>(Plan.Min[0]);
			Page.QuantMinY             = static_cast<std::int32_t>(Plan.Min[1]);
			Page.QuantMinZ             = static_cast<std::int32_t>(Plan.Min[2]);
		}
		if (Asset->RootPageCount == 0u)
		{
			Asset->RootPageCount = 1u;
		}
	}

	// ── final bookkeeping ────────────────────────────────────────────────────────────────────────

	void Finalize(const std::span<const FVec3>& Positions)
	{
		std::vector<FVec3> Points(Positions.begin(), Positions.end());
		Asset->TotalBounds = MakeSphere(Points);
		std::uint32_t HighestLevel = 0;
		for (const FNanoCluster& Cluster : Asset->Clusters)
		{
			HighestLevel = (std::max)(HighestLevel, Cluster.LodLevel);
		}
		Asset->LodCount = HighestLevel + 1u;

		// Publish the streams in their deterministic order (ascending `AttributeType`) and re-derive the two
		// legacy members FROM them, so `Normals` / `UV0` and `Attributes` can never disagree.
		Asset->Attributes = std::move(Streams);
		Streams.clear();

		const std::size_t VertexCount = Asset->Positions.size();
		Asset->Normals.assign(VertexCount, FVec3{ 0.0f, 0.0f, 1.0f });
		Asset->UV0.assign(VertexCount, FVec2{});
		for (const FNanoAttributeStream& Stream : Asset->Attributes)
		{
			if (Stream.AttributeType == ENanoAttributeType::Normal && Stream.ComponentCount == 3u)
			{
				const std::size_t Count = (std::min)(VertexCount, Stream.VertexCount());
				for (std::size_t Vertex = 0; Vertex < Count; ++Vertex)
				{
					Asset->Normals[Vertex] = FVec3{ Stream.Data[Vertex * 3u + 0u],
						Stream.Data[Vertex * 3u + 1u], Stream.Data[Vertex * 3u + 2u] };
				}
			}
			else if (Stream.AttributeType == ENanoAttributeType::UV0 && Stream.ComponentCount == 2u)
			{
				const std::size_t Count = (std::min)(VertexCount, Stream.VertexCount());
				for (std::size_t Vertex = 0; Vertex < Count; ++Vertex)
				{
					Asset->UV0[Vertex] =
						FVec2{ Stream.Data[Vertex * 2u + 0u], Stream.Data[Vertex * 2u + 1u] };
				}
			}
		}
	}

	// ── state ───────────────────────────────────────────────────────────────────────────────────

	FNanoMeshAsset*             Asset = nullptr;
	std::vector<FWorkingCluster> Level;

	/// @brief EVERY per-vertex attribute stream (`Normal` + `UV0` included), sorted by `AttributeType`.
	std::vector<FNanoAttributeStream> Streams;

	/// @brief The flattened per-component quadric weights (`AttributeWeights[StreamComponentOffset[s] + c]`).
	std::vector<float> AttributeWeights;

	/// @brief The start of each stream's components inside the flattened attribute block.
	std::vector<std::uint32_t> StreamComponentOffset;

	/// @brief The total component count of all streams (the flattened attribute stride).
	std::uint32_t NumAttributes = 0u;

	std::size_t   LevelFirst        = 0;
	std::uint32_t MaxTriangles      = 64;
	std::uint32_t MaxVertices       = 128;
	std::uint32_t MaxLevels         = 8;
	float         Reduction         = 0.5f;
	std::uint32_t MinGroupSize      = 8;
	std::uint32_t MaxGroupSize      = 32;
	std::uint64_t MaxRootPageBytes  = 1ull << 20;
	bool          bAllowGroupsToSpanPages = false;
	int           bCancelled        = 0;

	/// @brief W3-4: `1` when the node layer could not be built (the asset keeps the flat cluster path).
	int           bHierarchyFailed = 0;

	/// @brief W3-4 diagnostics of the last successful node-layer build (reported by the module).
	std::uint32_t HierarchyLeafCount       = 0u;
	std::uint32_t HierarchyNodeCount       = 0u;
	std::uint32_t HierarchyCoveredClusters = 0u;

	FTaskSystem*  Tasks             = nullptr;
	const std::atomic<bool>* Cancellation = nullptr;
};

/// @brief The free-function entry point the module forwards to.
[[nodiscard]] inline bool BuildAsset(const FNanoMeshBuildInput& Input, const FNanoMeshBuildOptions& Options,
	FNanoMeshAsset& OutAsset)
{
	FClusterLodBuilder Builder;
	return Builder.Build(Input, Options, OutAsset);
}

/// @brief The reference cut: `SelfError <= Threshold && ParentError > Threshold`.
inline void SelectCut(const FNanoMeshAsset& Asset, float ErrorThreshold,
	std::vector<std::uint32_t>& OutClusterIndices)
{
	OutClusterIndices.clear();
	if (!(ErrorThreshold >= 0.0f))
	{
		return;
	}
	for (std::size_t Cluster = 0; Cluster < Asset.Clusters.size(); ++Cluster)
	{
		const FNanoCluster& Record = Asset.Clusters[Cluster];
		if (Record.SelfError <= ErrorThreshold && Record.ParentError > ErrorThreshold)
		{
			OutClusterIndices.push_back(static_cast<std::uint32_t>(Cluster));
		}
	}
}

} // namespace NanoMeshBuilder
} // namespace Maho
