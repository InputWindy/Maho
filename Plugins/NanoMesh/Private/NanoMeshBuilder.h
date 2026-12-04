/// @file
/// @brief The deterministic pure-CPU Cluster-LOD DAG builder behind `INanoMeshService`.
///
/// Pipeline (each stage is a total order, so two runs on the same input are byte-identical):
///   1. **Morton partition** -- every triangle is keyed by the 30-bit Z-order code of its centroid and
///      sorted by `(code, triangleIndex)`; consecutive triangles are packed into LOD 0 clusters until
///      `MaxClusterTriangles` or `MaxClusterVertices` would be exceeded.
///   2. **Adjacency grouping** -- clusters that share vertices are packed 2..4 per group (a lone
///      leftover joins the nearest group by centroid distance; a level with a single cluster becomes
///      the root and ends the loop). Groups are then made CONTIGUOUS in the cluster table, so a
///      `FNanoClusterGroup` is exactly a `[FirstCluster, FirstCluster + ClusterCount)` range.
///   3. **Boundary-locked QEM** -- every vertex reachable from OUTSIDE the group (or sitting on a
///      group-boundary edge, i.e. an edge used by a single group triangle) is LOCKED: it can neither
///      move nor be collapsed. Interior edges are then collapsed in Garland-Heckbert 4x4 quadric cost
///      order (a cost-sorted candidate queue with lazy invalidation) until the group reaches
///      `1 - TargetReduction` of its triangle count.
///   4. **Monotone errors** -- all children of a group share one `ParentBounds` and one
///      `ParentError = max(maxChildSelfError, groupError) + 1e-5`, which is strictly greater than any
///      child `SelfError`; the clusters the group produced inherit that value as `SelfError`; every
///      top-level cluster carries `ParentError = 1e30`.
///
/// Why the boundary lock is the whole correctness argument: groups are simplified INDEPENDENTLY, so the
/// only way two neighbouring groups can disagree about the seam between them is if either one moves,
/// removes or re-creates a seam vertex. Locking does exactly the opposite -- a seam vertex keeps its
/// global index AND its exact float coordinates -- while a free interior vertex is never referenced by
/// any other group. Hence `Zero T-junctions / cracks`, by construction rather than by tolerance.
///
/// Why the error values can be trusted: the quadric cost at the collapse position is a squared
/// distance-to-planes estimate, so `sqrt(cost)` is a length in object space; the level error is
/// `max(child errors, this group's worst cost) + KMonotonicStep`, which makes the chain strictly
/// increasing and therefore makes `{SelfError <= T < ParentError}` a legal cut for every `T`.
///
/// Why attributes survive simplification (the multi-stream contract): EVERY per-vertex stream -- the two
/// legacy ones (`Normal`, `UV0`) and every `ExtraAttributes` entry (`Tangent`, `UV1`, `Color`,
/// `BoneIndices`, ...) -- is carried through EVERY collapse with the interpolation its
/// `ENanoInterpolationType` demands:
///   - `Linear` lerps component-wise at the collapse weight;
///   - `NormalizedVec3` lerps xyz and re-normalizes, so a normal never decays into a sub-unit vector;
///   - `TangentVec4` lerps+normalizes xyz but takes the handedness `w` from the DOMINANT endpoint of the
///     edge (averaging `+1` and `-1` would yield a meaningless `0`, which flips the bitangent sign);
///   - `DiscreteDominant` copies the dominant endpoint wholesale, so a bone index that was `3.0f` stays
///     exactly `3.0f` -- it never becomes `4.5f`.
/// The blend weight is the projection of the new vertex onto the (pre-collapse) edge, so a midpoint
/// collapse is exactly `0.5f`, a collapse that lands on A keeps A's payload and one that lands on B
/// takes B's. A vertex that does NOT move keeps its source payload bit for bit (it keeps its asset slot
/// too), so the zero-crack guarantee of the seam extends to every attribute stream.
#pragma once

#include <NanoMesh/INanoMesh.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <unordered_map>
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

/// @brief A quadric solve below this relative determinant falls back to the endpoint candidates.
inline constexpr float KQuadricDeterminantEpsilon = 1.0e-6f;

/// @brief Hard cap on the candidate-queue rebuilds of one group (lazy invalidation bound).
inline constexpr int KMaxCollapsePasses = 64;

/// @brief A group never simplifies below this many triangles (a cluster needs real geometry).
inline constexpr std::uint32_t KMinGroupTriangles = 4;

/// @brief Maximum clusters the greedy adjacency grouper puts into one group.
inline constexpr std::size_t KMaxClustersPerGroup = 4;

/// @brief Hard cap on `FNanoMeshBuildOptions::MaxClustersPerPage` (the builder clamps the option to it).
inline constexpr std::uint32_t KMaxClustersPerPage = 1024;

/// @brief The sentinel used by the local index tables (never a real index).
inline constexpr std::uint32_t KInvalidIndex = 0xFFFFFFFFu;

// ── small value helpers ──────────────────────────────────────────────────────────────────────────

[[nodiscard]] inline bool IsFinite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] inline bool IsFinite(const FVec2& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y);
}

[[nodiscard]] inline std::uint32_t ClampU32(std::uint32_t Value, std::uint32_t Low, std::uint32_t High) noexcept
{
	return std::min(std::max(Value, Low), High);
}

[[nodiscard]] inline float ClampF(float Value, float Low, float High) noexcept
{
	return std::min(std::max(Value, Low), High);
}

[[nodiscard]] inline bool SamePosition(const FVec3& Left, const FVec3& Right) noexcept
{
	return Left.X == Right.X && Left.Y == Right.Y && Left.Z == Right.Z;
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
[[nodiscard]] inline std::uint64_t MortonCodeOf(const FVec3& Point, const FVec3& Low, const FVec3& Span) noexcept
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

/// @brief An exact-containment bounding sphere: centroid of the points, then the farthest distance.
///
/// (No Ritter refinement is needed: `Center` is the arithmetic mean, so `Radius = max |P - Center|`
/// is a PROOF of containment by construction rather than an approximation of one.)
[[nodiscard]] inline FNanoBoundingSphere MakeSphere(const std::vector<FVec3>& Points) noexcept
{
	FNanoBoundingSphere Sphere;
	if (Points.empty())
	{
		return Sphere;
	}
	FVec3 Sum{};
	for (const FVec3& Point : Points)
	{
		Sum += Point;
	}
	Sphere.Center = Sum / static_cast<float>(Points.size());

	float RadiusSq = 0.0f;
	for (const FVec3& Point : Points)
	{
		RadiusSq = std::max(RadiusSq, (Point - Sphere.Center).LengthSq());
	}
	Sphere.Radius = std::sqrt(RadiusSq);
	return Sphere;
}

/// @brief The tightest normal cone of a triangle set: area-weighted axis, then the worst `dot`.
///
/// A cone whose axis collapses (a closed shell) reports `Cutoff = 1.0f`, the documented "unusable"
/// value: a consumer must never cull by it.
[[nodiscard]] inline FNanoNormalCone MakeCone(const std::vector<FVec3>& Points,
	const std::vector<std::uint32_t>& Indices) noexcept
{
	FNanoNormalCone Cone;
	if (Indices.size() < 3)
	{
		return Cone;
	}

	FVec3 WeightedSum{};
	for (std::size_t Corner = 0; Corner + 2 < Indices.size(); Corner += 3)
	{
		const FVec3& P0 = Points[Indices[Corner + 0]];
		const FVec3& P1 = Points[Indices[Corner + 1]];
		const FVec3& P2 = Points[Indices[Corner + 2]];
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
	for (std::size_t Corner = 0; Corner + 2 < Indices.size(); Corner += 3)
	{
		const FVec3& P0 = Points[Indices[Corner + 0]];
		const FVec3& P1 = Points[Indices[Corner + 1]];
		const FVec3& P2 = Points[Indices[Corner + 2]];
		const FVec3  FaceNormal = (P1 - P0).Cross(P2 - P0);
		const float  FaceLength = FaceNormal.Length();
		if (!(FaceLength > KCollapseAreaEpsilon))
		{
			continue;
		}
		WorstDot = std::min(WorstDot, Axis.Dot(FaceNormal / FaceLength));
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

// ── attribute streams: validation + the collapse interpolation kernel ───────────────────────────

/// @brief `true` for the documented `ENanoAttributeType` values (`Normal .. Custom0`).
///
/// A `static_cast` from an out-of-range byte is the one input a caller can hand us that no other check
/// would catch: rejecting it here keeps every later `switch` total.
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
///
/// A `NormalizedVec3` stream with two components or a `TangentVec4` stream with three would index past
/// the payload, so the pairing is validated up front and rejected with `false` instead of read OOB.
[[nodiscard]] inline bool IsInterpolationCompatible(ENanoInterpolationType Interpolation,
	std::uint32_t ComponentCount) noexcept
{
	switch (Interpolation)
	{
	case ENanoInterpolationType::NormalizedVec3: return ComponentCount >= 3u;
	case ENanoInterpolationType::TangentVec4:    return ComponentCount == 4u;
	case ENanoInterpolationType::Linear:
	case ENanoInterpolationType::DiscreteDominant: return ComponentCount >= 1u;
	}
	return false;
}

/// @brief The blend weight of one edge collapse: `0` at `PositionA`, `1` at `PositionB`, otherwise the
///        projection of the new position onto the edge (a midpoint collapse is exactly `0.5`).
[[nodiscard]] inline float CollapseWeight(const FVec3& PositionA, const FVec3& PositionB,
	const FVec3& NewPosition) noexcept
{
	const FVec3 Delta    = PositionB - PositionA;
	const float LengthSq = Delta.LengthSq();
	if (!(LengthSq > 1.0e-12f))
	{
		return 0.0f; // a zero-length edge collapses onto A: A wins every stream
	}
	return ClampF(Delta.Dot(NewPosition - PositionA) / LengthSq, 0.0f, 1.0f);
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

/// @brief Blends EVERY stream of one group mesh between `IdxA` and `IdxB`, writing back into `IdxA`.
///
/// In place on purpose: `IdxA` becomes the collapsed vertex and `IdxB` dies with the collapse, so the
/// two endpoints of the payload are also the source and the destination. Each stream is blended by its
/// own `ENanoInterpolationType` (see the file header for why handedness and discrete ids are NOT lerped).
inline void InterpolateAttributes(std::vector<FNanoAttributeStream>& Streams, std::size_t IdxA,
	std::size_t IdxB, float WeightB) noexcept
{
	for (FNanoAttributeStream& Stream : Streams)
	{
		const std::uint32_t Count = Stream.ComponentCount;
		if (Count == 0u)
		{
			continue;
		}
		float*       A     = Stream.Data.data() + IdxA * Count;
		const float* B     = Stream.Data.data() + IdxB * Count;
		const float  Inv   = 1.0f - WeightB;

		switch (Stream.InterpolationType)
		{
		case ENanoInterpolationType::Linear:
		{
			for (std::uint32_t Component = 0; Component < Count; ++Component)
			{
				A[Component] = Inv * A[Component] + WeightB * B[Component];
			}
			break;
		}
		case ENanoInterpolationType::NormalizedVec3:
		{
			// The direction is blended and re-normalized; any extra component (a 4th scalar riding on a
			// 3-vector semantic) is blended linearly, because it is not part of the direction.
			const FVec3 EndpointA{ A[0], A[1], A[2] };
			const FVec3 Blended{ Inv * A[0] + WeightB * B[0], Inv * A[1] + WeightB * B[1],
				Inv * A[2] + WeightB * B[2] };
			const FVec3 Unit = NormalizeOrFallback(Blended, EndpointA);
			A[0] = Unit.X;
			A[1] = Unit.Y;
			A[2] = Unit.Z;
			for (std::uint32_t Component = 3u; Component < Count; ++Component)
			{
				A[Component] = Inv * A[Component] + WeightB * B[Component];
			}
			break;
		}
		case ENanoInterpolationType::TangentVec4:
		{
			// xyz is a direction (blend + normalize); w is a SIGN, so it comes from the dominant endpoint
			// -- 0.5 * (+1 + -1) == 0 would silently destroy the bitangent handedness.
			const FVec3 EndpointA{ A[0], A[1], A[2] };
			const FVec3 Blended{ Inv * A[0] + WeightB * B[0], Inv * A[1] + WeightB * B[1],
				Inv * A[2] + WeightB * B[2] };
			const FVec3 Unit   = NormalizeOrFallback(Blended, EndpointA);
			const float Handed = (WeightB < 0.5f) ? A[3] : B[3];
			A[0] = Unit.X;
			A[1] = Unit.Y;
			A[2] = Unit.Z;
			A[3] = Handed;
			for (std::uint32_t Component = 4u; Component < Count; ++Component)
			{
				A[Component] = Inv * A[Component] + WeightB * B[Component];
			}
			break;
		}
		case ENanoInterpolationType::DiscreteDominant:
		{
			// A bone index (or any id) is a LABEL, not a quantity: copy the dominant endpoint wholesale.
			const float* Source = (WeightB < 0.5f) ? A : B;
			float        Copied[KNanoMeshMaxAttributeComponents] = {};
			std::copy_n(Source, Count, Copied);
			std::copy_n(Copied, Count, A);
			break;
		}
		}
	}
}

// ── Garland-Heckbert quadric ────────────────────────────────────────────────────────────────────

/// @brief A 4x4 symmetric quadric `p^T Q p` stored as its 10 unique coefficients.
///
/// Layout: `M[0]=a00 M[1]=a01 M[2]=a02 M[3]=a03 M[4]=a11 M[5]=a12 M[6]=a13 M[7]=a22 M[8]=a23
/// M[9]=a33`, i.e. the exact outer product `[n, d] [n, d]^T` of one plane, accumulated.
struct FQuadric
{
	float M[10] = {};

	[[nodiscard]] static FQuadric FromPlane(const FVec3& Normal, float Offset) noexcept
	{
		FQuadric Quadric;
		const float A = Normal.X;
		const float B = Normal.Y;
		const float C = Normal.Z;
		const float D = Offset;
		Quadric.M[0] = A * A;
		Quadric.M[1] = A * B;
		Quadric.M[2] = A * C;
		Quadric.M[3] = A * D;
		Quadric.M[4] = B * B;
		Quadric.M[5] = B * C;
		Quadric.M[6] = B * D;
		Quadric.M[7] = C * C;
		Quadric.M[8] = C * D;
		Quadric.M[9] = D * D;
		return Quadric;
	}

	void Add(const FQuadric& Rhs) noexcept
	{
		for (int Index = 0; Index < 10; ++Index)
		{
			M[Index] += Rhs.M[Index];
		}
	}

	/// @brief `p^T Q p` for a homogeneous point `(X, Y, Z, 1)`.
	[[nodiscard]] float Evaluate(const FVec3& Point) const noexcept
	{
		const float X = Point.X;
		const float Y = Point.Y;
		const float Z = Point.Z;
		return M[0] * X * X + 2.0f * M[1] * X * Y + 2.0f * M[2] * X * Z + 2.0f * M[3] * X
			+ M[4] * Y * Y + 2.0f * M[5] * Y * Z + 2.0f * M[6] * Y + M[7] * Z * Z + 2.0f * M[8] * Z
			+ M[9];
	}

	/// @brief Solves `grad(p^T Q p) == 0` (Cramer). False when the 3x3 block is (near) singular.
	[[nodiscard]] bool SolveOptimal(FVec3& OutPoint) const noexcept
	{
		const float Scale = std::max(std::max(std::fabs(M[0]), std::fabs(M[4])), std::fabs(M[7]));
		if (!(Scale > 0.0f))
		{
			return false;
		}

		const float A00 = M[0] / Scale;
		const float A01 = M[1] / Scale;
		const float A02 = M[2] / Scale;
		const float A11 = M[4] / Scale;
		const float A12 = M[5] / Scale;
		const float A22 = M[7] / Scale;
		const float B0  = -M[3] / Scale;
		const float B1  = -M[6] / Scale;
		const float B2  = -M[8] / Scale;

		const float Determinant = A00 * (A11 * A22 - A12 * A12) - A01 * (A01 * A22 - A12 * A02)
			+ A02 * (A01 * A12 - A11 * A02);
		if (!(std::fabs(Determinant) > KQuadricDeterminantEpsilon))
		{
			return false;
		}

		const float Inverse = 1.0f / Determinant;
		const float X = (B0 * (A11 * A22 - A12 * A12) - A01 * (B1 * A22 - A12 * B2)
						  + A02 * (B1 * A12 - A11 * B2))
			* Inverse;
		const float Y = (A00 * (B1 * A22 - A12 * B2) - B0 * (A01 * A22 - A12 * A02)
						  + A02 * (A01 * B2 - B1 * A02))
			* Inverse;
		const float Z = (A00 * (A11 * B2 - B1 * A12) - A01 * (A01 * B2 - B1 * A02)
						  + B0 * (A01 * A12 - A11 * A02))
			* Inverse;

		const FVec3 Candidate{ X, Y, Z };
		if (!IsFinite(Candidate))
		{
			return false;
		}
		OutPoint = Candidate;
		return true;
	}
};

// ── the working simplification mesh ─────────────────────────────────────────────────────────────

/// @brief One vertex of a group's private working copy (never shared with another group).
///
/// Only the POSITION lives here: the payload of every attribute stream is kept in the group's SoA mirror
/// (`FSimplificationMesh::Attributes`), so adding a semantic never means adding a member and the collapse
/// kernel blends all streams uniformly.
struct FGroupVertex
{
	FVec3 Position{};

	FQuadric Quadric{};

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
	std::vector<FGroupVertex>               Vertices;
	std::vector<std::uint32_t>              Tris; ///< 3 per triangle, local indices.
	std::vector<std::uint8_t>               TriangleAlive;
	std::vector<std::vector<std::uint32_t>> TrianglesOfVertex;
	std::vector<std::uint32_t>              TriangleCountOfVertex;

	/// @brief The group's private SoA mirror of EVERY attribute stream (`Data[LocalVertex * C + c]`).
	///
	/// Same metadata (type / interpolation / component count) as the builder's `Streams`, but addressed by
	/// LOCAL vertex index: a collapse can therefore blend attributes without touching another group.
	std::vector<FNanoAttributeStream> Attributes;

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
	std::size_t   FirstChild = 0; ///< Offset into the level's cluster list.
	std::size_t   ChildCount = 0;
	std::size_t   AssetFirst = 0; ///< First child's index in `FNanoMeshAsset::Clusters`.
};

/// @brief One cluster of the level being simplified (global indices + its asset record index).
struct FWorkingCluster
{
	std::vector<std::uint32_t> Tris;
	std::uint32_t              ClusterIndex = 0;
};

// ── triangle chunking ───────────────────────────────────────────────────────────────────────────

/// @brief Packs an ordered triangle stream into chunks bounded by triangle AND vertex count.
///
/// "Ordered" is the caller's spatial order (Morton), so each chunk is a spatially compact island --
/// which is what makes a cluster's bounding sphere and normal cone tight enough to be useful.
inline void ChunkTriangles(const std::vector<std::uint32_t>& Tris, std::uint32_t MaxTriangles,
	std::uint32_t MaxVertices, std::vector<std::vector<std::uint32_t>>& OutChunks)
{
	OutChunks.clear();
	const std::size_t TriangleCount = Tris.size() / 3u;

	std::vector<std::uint32_t>               Current;
	std::unordered_map<std::uint32_t, std::uint32_t> UniqueVertices;
	std::uint32_t                            CurrentTriangles = 0;

	const auto CloseChunk = [&OutChunks, &Current, &UniqueVertices, &CurrentTriangles]()
	{
		if (!Current.empty())
		{
			OutChunks.push_back(std::move(Current));
		}
		Current            = std::vector<std::uint32_t>{};
		UniqueVertices     = std::unordered_map<std::uint32_t, std::uint32_t>{};
		CurrentTriangles   = 0;
	};

	for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
	{
		std::uint32_t NewVertices = 0;
		for (std::size_t Corner = 0; Corner < 3u; ++Corner)
		{
			const std::uint32_t Vertex = Tris[Triangle * 3u + Corner];
			if (UniqueVertices.find(Vertex) == UniqueVertices.end())
			{
				++NewVertices;
			}
		}

		const std::uint32_t VertexTotal = static_cast<std::uint32_t>(UniqueVertices.size()) + NewVertices;
		if (CurrentTriangles > 0u
			&& (CurrentTriangles + 1u > MaxTriangles || VertexTotal > MaxVertices))
		{
			CloseChunk();
		}

		for (std::size_t Corner = 0; Corner < 3u; ++Corner)
		{
			const std::uint32_t Vertex = Tris[Triangle * 3u + Corner];
			++UniqueVertices[Vertex];
			Current.push_back(Vertex);
		}
		++CurrentTriangles;
	}

	if (!Current.empty())
	{
		OutChunks.push_back(std::move(Current));
	}
}

// ── the builder ─────────────────────────────────────────────────────────────────────────────────

/// @brief The stateless-per-call, fully deterministic Cluster-LOD DAG builder.
class FClusterLodBuilder final
{
public:
	/// @brief Builds the whole DAG into `OutAsset` (cleared first, and cleared again on any failure).
	[[nodiscard]] bool Build(const FNanoMeshBuildInput& Input, const FNanoMeshBuildOptions& Options,
		FNanoMeshAsset& OutAsset)
	{
		OutAsset.Clear();
		Asset = &OutAsset;

		MaxTriangles = ClampU32(Options.MaxClusterTriangles, KNanoMeshMinClusterTriangles,
			KNanoMeshMaxClusterTriangles);
		MaxVertices = ClampU32(Options.MaxClusterVertices, KNanoMeshMinClusterVertices,
			KNanoMeshMaxClusterVertices);
		MaxLevels   = ClampU32(Options.MaxLodLevels, 1u, KNanoMeshMaxLodLevels);
		Reduction   = ClampF(Options.TargetReduction, 0.05f, 0.95f);

		if (!ValidateInput(Input))
		{
			OutAsset.Clear();
			Asset = nullptr;
			return false;
		}

		CopyStreams(Input);
		BuildLevelZero(Input.Indices);
		BuildHierarchy();
		Finalize(Input.Positions);
		// The page table is derived from the FINISHED DAG (it needs `LodCount` and the contiguous group
		// runs), and it RE-PACKS `Clusters` / `Indices` in page order -- so it has to be the last step.
		BuildPageTable(ClampU32(Options.MaxClustersPerPage, 1u, KMaxClustersPerPage));

		const bool bValid = OutAsset.IsValid();
		if (!bValid)
		{
			OutAsset.Clear();
		}
		Asset = nullptr;
		return bValid;
	}

private:
	// ── input validation / stream copy ───────────────────────────────────────────────────────────

	/// @brief Rejects everything a caller could get wrong, BEFORE a single byte is written.
	[[nodiscard]] static bool ValidateInput(const FNanoMeshBuildInput& Input) noexcept
	{
		const std::size_t VertexCount = Input.Positions.size();
		if (VertexCount < 3u)
		{
			return false;
		}
		if (Input.Indices.empty() || (Input.Indices.size() % 3u) != 0u)
		{
			return false;
		}
		// Optional streams must be either absent or EXACTLY the vertex count (never truncated).
		if (!Input.Normals.empty() && Input.Normals.size() != VertexCount)
		{
			return false;
		}
		if (!Input.UV0.empty() && Input.UV0.size() != VertexCount)
		{
			return false;
		}
		// Every extra stream must be complete, finite, uniquely typed and legal for its interpolation.
		// `SeenTypes` starts from the two legacy streams, so an `ExtraAttributes` entry that re-declares a
		// non-empty `Normals` / `UV0` is a duplicate too -- a caller can never smuggle two streams with the
		// same meaning into one asset.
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
			// The two legacy mirrors (`Asset.Normals` / `Asset.UV0`) are exact copies of those streams, so
			// their width is fixed by the legacy ABI rather than by the caller.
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

		// A mesh made exclusively of degenerate triangles has no geometry to simplify.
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
	///
	/// `ValidateInput` already rejected everything malformed, so this is pure plumbing:
	///   - `Normal` comes from `Input.Normals` when present, else from an `ExtraAttributes` entry with that
	///     semantic, else it is DERIVED (area-weighted smooth normals); either way it is stored unit-length;
	///   - `UV0` comes from `Input.UV0` / that extra, else a zero stream -- an asset ALWAYS has both;
	///   - every other extra is copied verbatim (its interpolation type is the caller's declaration).
	/// The table is then sorted, so the output order is a total order (`AttributeType` is unique by
	/// validation) and two builds of the same input remain byte-identical.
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
				// Area-weighted smooth normals: a caller may hand us positions + indices only.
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
			// A caller-supplied UV0 keeps ITS declared interpolation; the legacy `Input.UV0` span and the
			// generated zero stream are both plain linear UVs.
			const ENanoInterpolationType UvInterpolation = (ExtraUv0 != nullptr && Input.UV0.empty())
				? ExtraUv0->InterpolationType
				: ENanoInterpolationType::Linear;
			AppendStream(Streams, ENanoAttributeType::UV0, UvInterpolation, 2u, std::move(Data));
		}

		// 3) Every remaining semantic verbatim (its declared interpolation rides along untouched).
		for (const FNanoAttributeStreamView& Extra : Input.ExtraAttributes)
		{
			if (Extra.AttributeType == ENanoAttributeType::Normal || Extra.AttributeType == ENanoAttributeType::UV0)
			{
				continue; // already materialized above (as the legacy stream or as its own entry)
			}
			std::vector<float> Data(Extra.Data.begin(), Extra.Data.end());
			AppendStream(Streams, Extra.AttributeType, Extra.InterpolationType, Extra.ComponentCount,
				std::move(Data));
		}

		// `AttributeType` is unique (validated), so this is a total, reproducible order.
		std::sort(Streams.begin(), Streams.end(),
			[](const FNanoAttributeStream& Left, const FNanoAttributeStream& Right)
			{
				return static_cast<std::uint8_t>(Left.AttributeType)
					< static_cast<std::uint8_t>(Right.AttributeType);
			});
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
			Low.X  = std::min(Low.X, Position.X);
			Low.Y  = std::min(Low.Y, Position.Y);
			Low.Z  = std::min(Low.Z, Position.Z);
			High.X = std::max(High.X, Position.X);
			High.Y = std::max(High.Y, Position.Y);
			High.Z = std::max(High.Z, Position.Z);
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
			const FVec3 Centroid = (Asset->Positions[I0] + Asset->Positions[I1] + Asset->Positions[I2])
				/ 3.0f;
			Sorted[Triangle].Code     = MortonCodeOf(Centroid, Low, Span);
			Sorted[Triangle].Triangle = static_cast<std::uint32_t>(Triangle);
		}

		// `(code, triangle)` is a total order, so the sort is byte-for-byte reproducible.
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
			FWorkingCluster Working;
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
			// Per-level "which clusters touch this vertex" table: the boundary oracle of the lock.
			std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> VertexClusters;
			for (std::size_t Cluster = 0; Cluster < Level.size(); ++Cluster)
			{
				for (const std::uint32_t Vertex : Level[Cluster].Tris)
				{
					std::vector<std::uint32_t>& Owners = VertexClusters[Vertex];
					if (Owners.empty() || Owners.back() != static_cast<std::uint32_t>(Cluster))
					{
						Owners.push_back(static_cast<std::uint32_t>(Cluster));
					}
				}
			}

			std::vector<std::vector<std::uint32_t>> Groups = MakeGroups(VertexClusters);
			std::vector<FGroupPlan>                 Plans  = MakeGroupsContiguous(Groups);

			const std::size_t NextFirst = Asset->Clusters.size();
			std::vector<FWorkingCluster> NextLevel;
			NextLevel.reserve(Plans.size());

			for (std::size_t GroupIndex = 0; GroupIndex < Plans.size(); ++GroupIndex)
			{
				const FGroupPlan& Plan = Plans[GroupIndex];

				std::vector<char> InGroup(Level.size(), 0);
				for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
				{
					InGroup[Plan.FirstChild + Member] = 1;
				}

				std::vector<std::uint32_t> ParentTris;
				FNanoBoundingSphere GroupBounds;
				float               GroupError    = 0.0f;
				float               ChildMaxError = 0.0f;
				for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
				{
					const FNanoCluster& Child = Asset->Clusters[Plan.AssetFirst + Member];
					ChildMaxError = std::max(ChildMaxError, Child.SelfError);
				}

				SimplifyGroup(Plan, Level, VertexClusters, InGroup, ParentTris, GroupBounds, GroupError);

				if (ParentTris.empty())
				{
					// Defensive fallback: keep every child triangle (a group can never vanish).
					for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
					{
						const std::vector<std::uint32_t>& ChildTris = Level[Plan.FirstChild + Member].Tris;
						ParentTris.insert(ParentTris.end(), ChildTris.begin(), ChildTris.end());
					}
				}

				const float MonotonicError = std::max(ChildMaxError, GroupError) + KMonotonicStep;

				const std::uint32_t GroupAssetIndex = static_cast<std::uint32_t>(Asset->Groups.size());
				{
					FNanoClusterGroup Group;
					Group.FirstCluster   = static_cast<std::uint32_t>(Plan.AssetFirst);
					Group.ClusterCount   = static_cast<std::uint32_t>(Plan.ChildCount);
					Group.LodLevel       = LevelIndex;
					Group.Bounds         = GroupBounds;
					Group.MaxParentError = MonotonicError;
					Asset->Groups.push_back(Group);
				}

				// Every child of this group shares EXACTLY one ParentBounds and one ParentError.
				for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
				{
					FNanoCluster& Child          = Asset->Clusters[Plan.AssetFirst + Member];
					Child.ParentBounds           = GroupBounds;
					Child.ParentError            = MonotonicError;
					Child.GroupId                = GroupAssetIndex;
				}

				// Spatial order inside the group, then chunk into parent clusters of legal size.
				std::vector<std::uint32_t> SortedParent = SortTrianglesSpatially(ParentTris, GroupBounds);
				std::vector<std::vector<std::uint32_t>> Chunks;
				ChunkTriangles(SortedParent, MaxTriangles, MaxVertices, Chunks);

				for (std::vector<std::uint32_t>& Chunk : Chunks)
				{
					const std::uint32_t ClusterIndex = EmitCluster(Chunk, LevelIndex + 1u);
					FNanoCluster&       Cluster      = Asset->Clusters[ClusterIndex];
					Cluster.SelfError        = MonotonicError;
					Cluster.ParentBounds     = GroupBounds;
					Cluster.GeneratingGroupId = GroupAssetIndex;
					Cluster.GroupId          = KNanoMeshInvalidGroup;

					FWorkingCluster Working;
					Working.Tris         = std::move(Chunk);
					Working.ClusterIndex = ClusterIndex;
					NextLevel.push_back(std::move(Working));
				}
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

	/// @brief Greedy adjacency grouping: 2..4 vertex-sharing clusters per group, leftovers merged.
	[[nodiscard]] std::vector<std::vector<std::uint32_t>> MakeGroups(
		const std::unordered_map<std::uint32_t, std::vector<std::uint32_t>>& VertexClusters) const
	{
		const std::size_t ClusterCount = Level.size();

		// Pairwise shared-vertex weights (the adjacency metric).
		std::unordered_map<std::uint64_t, std::uint32_t> PairWeights;
		for (const auto& Entry : VertexClusters)
		{
			const std::vector<std::uint32_t>& Owners = Entry.second;
			for (std::size_t Left = 0; Left < Owners.size(); ++Left)
			{
				for (std::size_t Right = Left + 1u; Right < Owners.size(); ++Right)
				{
					const std::uint32_t A = std::min(Owners[Left], Owners[Right]);
					const std::uint32_t B = std::max(Owners[Left], Owners[Right]);
					PairWeights[(static_cast<std::uint64_t>(A) << 32) | static_cast<std::uint64_t>(B)] += 1u;
				}
			}
		}

		std::vector<std::vector<std::pair<std::uint32_t, std::uint32_t>>> Adjacency(ClusterCount);
		for (const auto& Entry : PairWeights)
		{
			const std::uint32_t A = static_cast<std::uint32_t>(Entry.first >> 32);
			const std::uint32_t B = static_cast<std::uint32_t>(Entry.first & 0xFFFFFFFFu);
			const std::uint32_t Weight = Entry.second;
			Adjacency[A].emplace_back(B, Weight);
			Adjacency[B].emplace_back(A, Weight);
		}
		// The neighbour lists are SORTED, so the greedy pick never depends on hash iteration order.
		for (std::vector<std::pair<std::uint32_t, std::uint32_t>>& Neighbours : Adjacency)
		{
			std::sort(Neighbours.begin(), Neighbours.end(),
				[](const std::pair<std::uint32_t, std::uint32_t>& Left,
					const std::pair<std::uint32_t, std::uint32_t>& Right)
				{
					if (Left.first != Right.first)
					{
						return Left.first < Right.first;
					}
					return Left.second < Right.second;
				});
		}

		std::vector<char>                        Grouped(ClusterCount, 0);
		std::vector<std::vector<std::uint32_t>>  Groups;
		for (std::size_t Seed = 0; Seed < ClusterCount; ++Seed)
		{
			if (Grouped[Seed] != 0)
			{
				continue;
			}
			std::vector<std::uint32_t> Group;
			Group.push_back(static_cast<std::uint32_t>(Seed));
			Grouped[Seed] = 1;

			while (Group.size() < KMaxClustersPerGroup)
			{
				std::uint32_t Best       = KInvalidIndex;
				std::uint32_t BestWeight = 0;
				for (const std::uint32_t Member : Group)
				{
					for (const std::pair<std::uint32_t, std::uint32_t>& Neighbour : Adjacency[Member])
					{
						if (Grouped[Neighbour.first] != 0)
						{
							continue;
						}
						if (Best == KInvalidIndex || Neighbour.second > BestWeight
							|| (Neighbour.second == BestWeight && Neighbour.first < Best))
						{
							Best       = Neighbour.first;
							BestWeight = Neighbour.second;
						}
					}
				}
				if (Best == KInvalidIndex)
				{
					break;
				}
				Group.push_back(Best);
				Grouped[Best] = 1;
			}
			Groups.push_back(std::move(Group));
		}

		// A group of ONE is not a simplification unit: fold it into the nearest real group.
		if (Groups.size() > 1u)
		{
			std::vector<std::vector<std::uint32_t>> Merged;
			Merged.reserve(Groups.size());
			for (const std::vector<std::uint32_t>& Group : Groups)
			{
				if (Group.size() > 1u)
				{
					Merged.push_back(Group);
				}
			}
			if (Merged.empty())
			{
				// No cluster shares a vertex with any other: the whole level is one spatial island,
				// so it converges as a single group instead of producing orphan singletons.
				std::vector<std::uint32_t> Everything;
				Everything.reserve(Level.size());
				for (std::size_t Cluster = 0; Cluster < Level.size(); ++Cluster)
				{
					Everything.push_back(static_cast<std::uint32_t>(Cluster));
				}
				std::vector<std::vector<std::uint32_t>> Single;
				Single.push_back(std::move(Everything));
				return Single;
			}
			for (const std::vector<std::uint32_t>& Group : Groups)
			{
				if (Group.size() != 1u)
				{
					continue;
				}
				const FVec3 Reference = Asset->Clusters[Level[Group[0]].ClusterIndex].Bounds.Center;
				std::size_t BestGroup = 0;
				float       BestDist  = std::numeric_limits<float>::max();
				for (std::size_t Candidate = 0; Candidate < Merged.size(); ++Candidate)
				{
					const FVec3 Center =
						Asset->Clusters[Level[Merged[Candidate][0]].ClusterIndex].Bounds.Center;
					const float Dist = (Center - Reference).LengthSq();
					if (Dist < BestDist)
					{
						BestDist  = Dist;
						BestGroup = Candidate;
					}
				}
				Merged[BestGroup].push_back(Group[0]);
			}
			Groups = std::move(Merged);
		}

		return Groups;
	}

	/// @brief Reorders the level (its cluster slice AND its index block) so every group is contiguous.
	///
	/// The cluster table is a TILING of `Indices` (`FirstIndex` is always the running end of the previous
	/// cluster), so a permutation of the records must permute the index slices with them -- otherwise the
	/// asset would still be correct geometry but no longer one contiguous MegaPool upload.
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
			// Defensive: a grouping that lost a cluster would be a silent hole -- rebuild the level
			// as one single group instead of dropping geometry.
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
		const float       Extent        = std::max(Bounds.Radius * 2.0f, 1.0e-6f);
		const FVec3 Low = Bounds.Center - FVec3{ Bounds.Radius, Bounds.Radius, Bounds.Radius };
		const FVec3 Span{ Extent, Extent, Extent };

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

	/// @brief Appends one cluster (bounds / cone included) and returns its asset index.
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

		Asset->Indices.insert(Asset->Indices.end(), Tris.begin(), Tris.end());
		Asset->Clusters.push_back(Cluster);
		return static_cast<std::uint32_t>(Asset->Clusters.size() - 1u);
	}

	// ── step 3: boundary-locked QEM simplification of ONE group ──────────────────────────────────

	/// @brief Simplifies one group in place into `OutParentTris` (global indices).
	void SimplifyGroup(const FGroupPlan& Plan, const std::vector<FWorkingCluster>& CurrentLevel,
		const std::unordered_map<std::uint32_t, std::vector<std::uint32_t>>& VertexClusters,
		const std::vector<char>& InGroup, std::vector<std::uint32_t>& OutParentTris,
		FNanoBoundingSphere& OutGroupBounds, float& OutGroupError)
	{
		OutParentTris.clear();
		OutGroupError = 0.0f;

		// 1) Private local copy of the group's geometry (global index -> local index).
		FSimplificationMesh          Mesh;
		Mesh.Attributes = MakeStreamMirror(Streams);
		std::unordered_map<std::uint32_t, std::uint32_t> GlobalToLocal;
		const auto LocalOf = [&Mesh, &GlobalToLocal, this](std::uint32_t Global) -> std::uint32_t
		{
			const auto Found = GlobalToLocal.find(Global);
			if (Found != GlobalToLocal.end())
			{
				return Found->second;
			}
			FGroupVertex Vertex;
			Vertex.Position    = Asset->Positions[Global];
			Vertex.SourceIndex = Global;
			Mesh.Vertices.push_back(Vertex);
			// Every stream gains one local slot, copied from the source vertex: `Data[Local * C]` holds.
			for (std::size_t StreamIndex = 0; StreamIndex < Streams.size(); ++StreamIndex)
			{
				const FNanoAttributeStream& Source = Streams[StreamIndex];
				FNanoAttributeStream&       Mirror = Mesh.Attributes[StreamIndex];
				const std::size_t           Count  = Source.ComponentCount;
				const std::size_t           Begin  = static_cast<std::size_t>(Global) * Count;
				Mirror.Data.insert(Mirror.Data.end(), Source.Data.begin() + static_cast<std::ptrdiff_t>(Begin),
					Source.Data.begin() + static_cast<std::ptrdiff_t>(Begin + Count));
			}
			const std::uint32_t Local = static_cast<std::uint32_t>(Mesh.Vertices.size() - 1u);
			GlobalToLocal[Global]     = Local;
			return Local;
		};

		for (std::size_t Member = 0; Member < Plan.ChildCount; ++Member)
		{
			for (const std::uint32_t Global : CurrentLevel[Plan.FirstChild + Member].Tris)
			{
				Mesh.Tris.push_back(LocalOf(Global));
			}
		}

		const std::size_t LocalVertices = Mesh.Vertices.size();
		const std::size_t LocalTriangles = Mesh.Tris.size() / 3u;
		if (LocalVertices < 4u || LocalTriangles == 0u)
		{
			OutGroupBounds = ComputeGroupBounds(Mesh, {});
			return;
		}

		// 2) Boundary oracle: a vertex used by ANY cluster outside this group is a seam vertex.
		std::vector<char> Locked(LocalVertices, 0);
		for (std::size_t Vertex = 0; Vertex < LocalVertices; ++Vertex)
		{
			const std::uint32_t Global = Mesh.Vertices[Vertex].SourceIndex;
			const auto          Found  = VertexClusters.find(Global);
			if (Found == VertexClusters.end())
			{
				continue;
			}
			for (const std::uint32_t Owner : Found->second)
			{
				if (Owner < InGroup.size() && InGroup[Owner] == 0)
				{
					Locked[Vertex] = 1;
					break;
				}
			}
		}

		// ... and a vertex on an edge that only ONE group triangle uses is on the mesh/group border.
		{
			std::unordered_map<std::uint64_t, std::uint32_t> EdgeUse;
			for (std::size_t Triangle = 0; Triangle < LocalTriangles; ++Triangle)
			{
				for (int Corner = 0; Corner < 3; ++Corner)
				{
					const std::uint32_t A = Mesh.Tris[Triangle * 3u + static_cast<std::size_t>(Corner)];
					const std::uint32_t B =
						Mesh.Tris[Triangle * 3u + static_cast<std::size_t>((Corner + 1) % 3)];
					const std::uint32_t Low  = std::min(A, B);
					const std::uint32_t High = std::max(A, B);
					EdgeUse[(static_cast<std::uint64_t>(Low) << 32) | static_cast<std::uint64_t>(High)] +=
						1u;
				}
			}
			for (const auto& Entry : EdgeUse)
			{
				if (Entry.second != 1u)
				{
					continue;
				}
				Locked[static_cast<std::size_t>(Entry.first >> 32)] = 1;
				Locked[static_cast<std::size_t>(Entry.first & 0xFFFFFFFFu)] = 1;
			}
		}
		for (std::size_t Vertex = 0; Vertex < LocalVertices; ++Vertex)
		{
			Mesh.Vertices[Vertex].bLocked = Locked[Vertex] != 0;
		}

		// 3) Quadrics + incidence tables.
		Mesh.TriangleAlive.assign(LocalTriangles, 1);
		Mesh.TrianglesOfVertex.assign(LocalVertices, {});
		Mesh.TriangleCountOfVertex.assign(LocalVertices, 0u);
		Mesh.AliveTriangles = static_cast<std::uint32_t>(LocalTriangles);
		for (std::size_t Triangle = 0; Triangle < LocalTriangles; ++Triangle)
		{
			const std::uint32_t I0 = Mesh.Tris[Triangle * 3u + 0u];
			const std::uint32_t I1 = Mesh.Tris[Triangle * 3u + 1u];
			const std::uint32_t I2 = Mesh.Tris[Triangle * 3u + 2u];
			const FVec3& P0 = Mesh.Vertices[I0].Position;
			const FVec3& P1 = Mesh.Vertices[I1].Position;
			const FVec3& P2 = Mesh.Vertices[I2].Position;

			const FVec3 Cross = (P1 - P0).Cross(P2 - P0);
			const float Length = Cross.Length();
			if (Length > KCollapseAreaEpsilon)
			{
				const FVec3 Normal = Cross / Length;
				const FQuadric Quadric = FQuadric::FromPlane(Normal, -Normal.Dot(P0));
				Mesh.Vertices[I0].Quadric.Add(Quadric);
				Mesh.Vertices[I1].Quadric.Add(Quadric);
				Mesh.Vertices[I2].Quadric.Add(Quadric);
			}

			const std::uint32_t Corners[3] = { I0, I1, I2 };
			for (const std::uint32_t Corner : Corners)
			{
				Mesh.TrianglesOfVertex[Corner].push_back(static_cast<std::uint32_t>(Triangle));
				Mesh.TriangleCountOfVertex[Corner] += 1u;
			}
		}

		const FVec3 GroupCenter = ComputeCentroid(Mesh, 0, Mesh.Vertices.size());
		float       GroupRadius = 0.0f;
		for (const FGroupVertex& Vertex : Mesh.Vertices)
		{
			GroupRadius = std::max(GroupRadius, (Vertex.Position - GroupCenter).LengthSq());
		}
		GroupRadius = std::sqrt(GroupRadius);

		// 4) Collapse interior edges in quadric-cost order until the reduction target is met.
		std::uint32_t Target = static_cast<std::uint32_t>(
			std::lround(static_cast<double>(LocalTriangles) * (1.0 - static_cast<double>(Reduction))));
		Target = std::max(Target, std::min(static_cast<std::uint32_t>(LocalTriangles), KMinGroupTriangles));

		float MaxCost = 0.0f;
		for (int Pass = 0; Pass < KMaxCollapsePasses; ++Pass)
		{
			if (Mesh.AliveTriangles <= Target)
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
					MaxCost = std::max(MaxCost, Applied);
					bProgress = true;
				}
			}
			if (!bProgress)
			{
				break;
			}
		}
		OutGroupError = std::sqrt(std::max(MaxCost, 0.0f));

		// 5) Materialize: unmoved vertices KEEP their asset index (that is the zero-crack guarantee),
		//    moved / merged vertices get a brand-new asset slot (the children keep their own geometry).
		std::vector<std::uint32_t> LocalToGlobal(Mesh.Vertices.size(), KInvalidIndex);
		for (std::size_t Vertex = 0; Vertex < Mesh.Vertices.size(); ++Vertex)
		{
			const FGroupVertex& Working = Mesh.Vertices[Vertex];
			if (!Working.bAlive)
			{
				continue;
			}
			if (!Working.bMoved)
			{
				LocalToGlobal[Vertex] = Working.SourceIndex;
				continue;
			}
			LocalToGlobal[Vertex] = static_cast<std::uint32_t>(Asset->Positions.size());
			Asset->Positions.push_back(Working.Position);
			AppendVertexAttributes(Mesh.Attributes, Vertex);
		}

		OutParentTris.reserve(static_cast<std::size_t>(Mesh.AliveTriangles) * 3u);
		for (std::size_t Triangle = 0; Triangle < LocalTriangles; ++Triangle)
		{
			if (Mesh.TriangleAlive[Triangle] == 0)
			{
				continue;
			}
			for (std::size_t Corner = 0; Corner < 3u; ++Corner)
			{
				OutParentTris.push_back(LocalToGlobal[Mesh.Tris[Triangle * 3u + Corner]]);
			}
		}

		OutGroupBounds = ComputeGroupBounds(Mesh, OutParentTris);
	}

	/// @brief The group's private SoA mirror: the SAME stream metadata with an empty payload.
	///
	/// Local indices only, so a collapse inside one group can never write into another group's data (the
	/// seam lock already guarantees the same thing for positions).
	[[nodiscard]] static std::vector<FNanoAttributeStream> MakeStreamMirror(
		const std::vector<FNanoAttributeStream>& Source)
	{
		std::vector<FNanoAttributeStream> Mirror;
		Mirror.reserve(Source.size());
		for (const FNanoAttributeStream& Stream : Source)
		{
			FNanoAttributeStream Copy;
			Copy.AttributeType     = Stream.AttributeType;
			Copy.InterpolationType = Stream.InterpolationType;
			Copy.ComponentCount    = Stream.ComponentCount;
			Mirror.push_back(std::move(Copy));
		}
		return Mirror;
	}

	/// @brief Appends one slot of a group mirror to EVERY global stream (a moved vertex's new asset slot).
	///
	/// Called right after `Asset->Positions.push_back`, which is what keeps the invariant
	/// `Stream.Data.size() == Asset->Positions.size() * Stream.ComponentCount` true for every stream.
	void AppendVertexAttributes(const std::vector<FNanoAttributeStream>& Mirror, std::size_t LocalVertex)
	{
		for (std::size_t StreamIndex = 0; StreamIndex < Streams.size(); ++StreamIndex)
		{
			FNanoAttributeStream&       Target = Streams[StreamIndex];
			const FNanoAttributeStream& Source = Mirror[StreamIndex];
			const std::size_t           Count  = Target.ComponentCount;
			const std::size_t           Begin  = LocalVertex * Count;
			Target.Data.insert(Target.Data.end(),
				Source.Data.begin() + static_cast<std::ptrdiff_t>(Begin),
				Source.Data.begin() + static_cast<std::ptrdiff_t>(Begin + Count));
		}
	}

	/// @brief The joint sphere of a group: its INPUT vertices plus everything its parents produced.
	[[nodiscard]] FNanoBoundingSphere ComputeGroupBounds(const FSimplificationMesh& Mesh,
		const std::vector<std::uint32_t>& ParentTris) const
	{
		std::vector<FVec3> Points;
		Points.reserve(Mesh.Vertices.size() + ParentTris.size());
		for (const FGroupVertex& Vertex : Mesh.Vertices)
		{
			Points.push_back(Vertex.Position);
		}
		for (const std::uint32_t Index : ParentTris)
		{
			Points.push_back(Asset->Positions[Index]);
		}
		return MakeSphere(Points);
	}

	[[nodiscard]] static FVec3 ComputeCentroid(const FSimplificationMesh& Mesh, std::size_t First,
		std::size_t Count) noexcept
	{
		FVec3 Sum{};
		if (Count == 0u)
		{
			return Sum;
		}
		for (std::size_t Vertex = First; Vertex < First + Count; ++Vertex)
		{
			Sum += Mesh.Vertices[Vertex].Position;
		}
		return Sum / static_cast<float>(Count);
	}

	/// @brief Builds the cost-sorted collapse queue (a total order, so it is reproducible).
	///
	/// This is a priority queue with lazy invalidation: the list is built once per pass in ascending
	/// cost, and every entry is re-validated when it is popped because earlier collapses changed the
	/// topology underneath it.
	[[nodiscard]] std::vector<FCollapseCandidate> CollectCandidates(const FSimplificationMesh& Mesh,
		const FVec3& GroupCenter, float GroupRadius) const
	{
		std::unordered_map<std::uint64_t, std::uint32_t> EdgeUse;
		const std::size_t TriangleCount = Mesh.Tris.size() / 3u;
		for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
		{
			if (Mesh.TriangleAlive[Triangle] == 0)
			{
				continue;
			}
			for (int Corner = 0; Corner < 3; ++Corner)
			{
				const std::uint32_t A = Mesh.Tris[Triangle * 3u + static_cast<std::size_t>(Corner)];
				const std::uint32_t B = Mesh.Tris[Triangle * 3u + static_cast<std::size_t>((Corner + 1) % 3)];
				const std::uint32_t Low  = std::min(A, B);
				const std::uint32_t High = std::max(A, B);
				EdgeUse[(static_cast<std::uint64_t>(Low) << 32) | static_cast<std::uint64_t>(High)] += 1u;
			}
		}

		std::vector<FCollapseCandidate> Candidates;
		Candidates.reserve(EdgeUse.size());
		for (const auto& Entry : EdgeUse)
		{
			if (Entry.second != 2u)
			{
				continue; // an open border edge or a non-manifold fan is never collapsible
			}
			const std::uint32_t A = static_cast<std::uint32_t>(Entry.first >> 32);
			const std::uint32_t B = static_cast<std::uint32_t>(Entry.first & 0xFFFFFFFFu);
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

			FQuadric Quadric = VA.Quadric;
			Quadric.Add(VB.Quadric);

			FCollapseCandidate Candidate;
			Candidate.Survivor = A;
			Candidate.Removed  = B;
			Candidate.Cost     = std::numeric_limits<float>::max();
			Candidate.Position = VA.Position;

			const auto Consider = [&Quadric, &Candidate, &VA, &VB, &GroupCenter, GroupRadius](const FVec3& Point)
			{
				if (!IsFinite(Point))
				{
					return;
				}
				if ((Point - GroupCenter).LengthSq() > GroupRadius * GroupRadius * 4.0f + 1.0e-6f)
				{
					return; // never trust a quadric solution that leaves the neighbourhood
				}
				const float Raw  = Quadric.Evaluate(Point);
				const float Cost = (Raw > 0.0f) ? Raw : 0.0f;
				if (Cost < Candidate.Cost)
				{
					Candidate.Cost     = Cost;
					Candidate.Position = Point;
				}
			};

			Consider(VA.Position);
			Consider(VB.Position);
			Consider((VA.Position + VB.Position) * 0.5f);
			FVec3 Optimal;
			if (Quadric.SolveOptimal(Optimal))
			{
				Consider(Optimal);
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
	/// Rejected (returns false, mesh untouched) when: either endpoint is locked or dead, the edge is
	/// not shared by exactly two triangles, the link condition fails, a triangle would degenerate or
	/// flip, or a LOCKED vertex would lose its last incident triangle (the crack guard).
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
			if (Mesh.TriangleAlive[Triangle] != 0)
			{
				Touched.push_back(Triangle);
			}
		}
		for (const std::uint32_t Triangle : Mesh.TrianglesOfVertex[Removed])
		{
			if (Mesh.TriangleAlive[Triangle] != 0)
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

		// The two opposite vertices are the only legal common neighbours (link condition).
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

		// Geometry: no degenerate and no inverted triangle after the collapse.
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

		// Crack guard: a LOCKED third vertex may not be orphaned by the two triangles that die here.
		for (const std::uint32_t Third : Thirds)
		{
			if (Mesh.Vertices[Third].bLocked && Mesh.TriangleCountOfVertex[Third] <= 1u)
			{
				return false;
			}
		}

		// ── commit ──────────────────────────────────────────────────────────────────────────────
		const FVec3 PreviousPosition = SurvivorVertex.Position;
		SurvivorVertex.Position = Target;
		SurvivorVertex.Quadric.Add(RemovedVertex.Quadric);
		if (!SamePosition(Target, PreviousPosition))
		{
			SurvivorVertex.bMoved = true;
		}
		if (SurvivorVertex.bMoved)
		{
			// Only a MOVED vertex owns a private asset slot, so blending here never touches a child.
			// The weight is the projection of the new position onto the (pre-collapse) edge: a collapse that
			// lands on A keeps A's payload, one that lands on B takes B's, a midpoint is exactly 0.5.
			const float WeightB = CollapseWeight(PreviousPosition, RemovedVertex.Position, Target);
			InterpolateAttributes(Mesh.Attributes, Survivor, Removed, WeightB);
		}

		for (const std::uint32_t Triangle : Shared)
		{
			Mesh.TriangleAlive[Triangle] = 0;
			Mesh.AliveTriangles          -= 1u;
			const std::size_t Base        = static_cast<std::size_t>(Triangle) * 3u;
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

		const float Applied = SurvivorVertex.Quadric.Evaluate(Target);
		OutCost             = (Applied > 0.0f) ? Applied : 0.0f;
		return true;
	}

	// ── the streaming page table ────────────────────────────────────────────────────────────────

	/// @brief Re-packs `Clusters` / `Indices` into the deterministic page order and emits `Pages`.
	///
	/// The page table is what turns a cooked DAG into a STREAMABLE asset, and it has exactly one hard
	/// constraint: a simplification GROUP may never be split across two pages. `FNanoClusterGroup` describes
	/// its children as ONE contiguous `[FirstCluster, FirstCluster + ClusterCount)` run, so a page boundary
	/// inside a group would leave the group's range naming another page's clusters. The chunker therefore
	/// counts in GROUPS, not in clusters: it starts a new page only at a group boundary, which is why a page
	/// may exceed `MaxClustersPerPage` by at most one group's width.
	///
	/// Order: page 0 is the Root Page (every top-level cluster), then pages from `LodCount - 2` down to 0,
	/// i.e. coarse to fine. Within a level the clusters keep their spatial (Morton) order.
	void BuildPageTable(std::uint32_t MaxClustersPerPage)
	{
		Asset->Pages.clear();
		Asset->RootPageCount = 0;
		if (Asset->Clusters.empty() || Asset->Indices.empty() || Asset->LodCount == 0u)
		{
			return;
		}

		const std::uint32_t                      LodCount = Asset->LodCount;
		std::vector<std::vector<std::uint32_t>>  PageClusters;

		// ── Page 0: the Root Page -- EVERY top-level cluster, however many there are ──────────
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
			PageClusters.push_back(std::move(Root));
		}

		// ── Pages 1..N-1: coarse -> fine, chunked at GROUP boundaries ─────────────────────────
		for (std::uint32_t LevelPlusOne = LodCount - 1u; LevelPlusOne-- > 0u;)
		{
			const std::uint32_t PageLodLevel = LevelPlusOne;

			std::vector<std::vector<std::uint32_t>> Runs;
			std::uint32_t                            LastGroup = KNanoMeshInvalidGroup;
			for (std::uint32_t Index = 0; Index < Asset->Clusters.size(); ++Index)
			{
				const FNanoCluster& Cluster = Asset->Clusters[Index];
				if (Cluster.LodLevel != PageLodLevel)
				{
					continue;
				}
				const bool bContinueRun = !Runs.empty() && Cluster.GroupId != KNanoMeshInvalidGroup
					&& Cluster.GroupId == LastGroup;
				if (!bContinueRun)
				{
					Runs.emplace_back();
				}
				Runs.back().push_back(Index);
				LastGroup = Cluster.GroupId;
			}

			std::vector<std::uint32_t> Current;
			for (const std::vector<std::uint32_t>& Run : Runs)
			{
				if (!Current.empty() && Current.size() + Run.size() > MaxClustersPerPage)
				{
					PageClusters.push_back(std::move(Current));
					Current = std::vector<std::uint32_t>{};
				}
				Current.insert(Current.end(), Run.begin(), Run.end());
			}
			if (!Current.empty())
			{
				PageClusters.push_back(std::move(Current));
			}
		}

		// ── The permutation, validated BEFORE a single byte is written ────────────────────────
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
					First = std::min(First, Mapped);
					Last  = std::max(Last, Mapped);
				}
				if (First != KInvalidIndex && Last - First + 1u != Group.ClusterCount)
				{
					return; // a SPLIT group: do not repack at all, the flat asset stays correct
				}
			}
		}

		// ── Re-pack the cluster table and the index array in page order ──────────────────────
		std::vector<FNanoCluster>  NewClusters;
		std::vector<std::uint32_t> NewIndices;
		NewClusters.reserve(Asset->Clusters.size());
		NewIndices.reserve(Asset->Indices.size());

		std::uint32_t NextFirstCluster = 0;
		for (const std::vector<std::uint32_t>& Page : PageClusters)
		{
			FNanoMeshPageDesc Descriptor;
			Descriptor.PageIndex    = static_cast<std::uint32_t>(Asset->Pages.size());
			Descriptor.FirstCluster = NextFirstCluster;
			Descriptor.ClusterCount = static_cast<std::uint32_t>(Page.size());
			Descriptor.bIsRootPage  = (Descriptor.PageIndex == 0u) ? 1u : 0u;
			Descriptor.MinLodLevel  = KInvalidIndex;

			std::uint32_t MinVertex = KInvalidIndex;
			std::uint32_t MaxVertex = 0;
			for (const std::uint32_t Old : Page)
			{
				FNanoCluster Cluster = Asset->Clusters[Old];
				const std::uint32_t SourceFirst = Cluster.FirstIndex;
				const std::uint32_t SourceCount = Cluster.IndexCount;

				Cluster.FirstIndex = static_cast<std::uint32_t>(NewIndices.size());
				NewIndices.insert(NewIndices.end(),
					Asset->Indices.begin() + static_cast<std::ptrdiff_t>(SourceFirst),
					Asset->Indices.begin() + static_cast<std::ptrdiff_t>(SourceFirst + SourceCount));
				for (std::uint32_t Corner = 0; Corner < SourceCount; ++Corner)
				{
					const std::uint32_t Vertex = Asset->Indices[SourceFirst + Corner];
					MinVertex = std::min(MinVertex, Vertex);
					MaxVertex = std::max(MaxVertex, Vertex);
				}

				Descriptor.MinLodLevel = std::min(Descriptor.MinLodLevel, Cluster.LodLevel);
				Descriptor.MaxLodLevel = std::max(Descriptor.MaxLodLevel, Cluster.LodLevel);
				NewClusters.push_back(Cluster);
			}

			if (Descriptor.ClusterCount > 0u)
			{
				const FNanoCluster& First = NewClusters[Descriptor.FirstCluster];
				const FNanoCluster& Last  = NewClusters[Descriptor.FirstCluster + Descriptor.ClusterCount - 1u];
				Descriptor.FirstIndex = First.FirstIndex;
				Descriptor.IndexCount = (Last.FirstIndex + Last.IndexCount) - First.FirstIndex;
			}
			if (Descriptor.ClusterCount == 0u || Descriptor.IndexCount == 0u
				|| MinVertex == KInvalidIndex)
			{
				return; // an EMPTY page is not a page: keep the flat asset rather than emit a hole
			}
			Descriptor.FirstVertex = MinVertex;
			Descriptor.VertexCount = (MaxVertex - MinVertex) + 1u;
			Descriptor.MinLodLevel = (Descriptor.MinLodLevel == KInvalidIndex) ? 0u
																			  : Descriptor.MinLodLevel;
			// `FileOffset` / `ByteSize` are the CODEC's business: an in-memory asset has no file bytes.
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
					return;
				}
				TotalClusters += Page.ClusterCount;
				TotalIndices += Page.IndexCount;
				if (Slot > 0u && Page.FirstIndex != TotalIndices - Page.IndexCount)
				{
					Asset->Pages.clear();
					return;
				}
			}
			if (TotalClusters != NewClusters.size() || TotalIndices != NewIndices.size())
			{
				Asset->Pages.clear();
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
			// Validated above: every member maps into one contiguous run, in order.
			Group.FirstCluster = OldToNew[Group.FirstCluster];
		}
		Asset->RootPageCount = 1;
	}

	// ── final bookkeeping ────────────────────────────────────────────────────────────────────────

	void Finalize(const std::span<const FVec3>& Positions)
	{
		std::vector<FVec3> Points(Positions.begin(), Positions.end());
		Asset->TotalBounds = MakeSphere(Points);
		std::uint32_t HighestLevel = 0;
		for (const FNanoCluster& Cluster : Asset->Clusters)
		{
			HighestLevel = std::max(HighestLevel, Cluster.LodLevel);
		}
		Asset->LodCount = HighestLevel + 1u;

		// Publish the streams in their deterministic order (ascending `AttributeType`) and re-derive the two
		// legacy members FROM them, so `Normals` / `UV0` and `Attributes` can never disagree: an old caller
		// reads exactly the floats a new one reads out of the streams.
		Asset->Attributes = std::move(Streams);
		Streams.clear();

		const std::size_t VertexCount = Asset->Positions.size();
		Asset->Normals.assign(VertexCount, FVec3{ 0.0f, 0.0f, 1.0f });
		Asset->UV0.assign(VertexCount, FVec2{});
		for (const FNanoAttributeStream& Stream : Asset->Attributes)
		{
			if (Stream.AttributeType == ENanoAttributeType::Normal && Stream.ComponentCount == 3u)
			{
				const std::size_t Count = std::min(VertexCount, Stream.VertexCount());
				for (std::size_t Vertex = 0; Vertex < Count; ++Vertex)
				{
					Asset->Normals[Vertex] = FVec3{ Stream.Data[Vertex * 3u + 0u], Stream.Data[Vertex * 3u + 1u],
						Stream.Data[Vertex * 3u + 2u] };
				}
			}
			else if (Stream.AttributeType == ENanoAttributeType::UV0 && Stream.ComponentCount == 2u)
			{
				const std::size_t Count = std::min(VertexCount, Stream.VertexCount());
				for (std::size_t Vertex = 0; Vertex < Count; ++Vertex)
				{
					Asset->UV0[Vertex] = FVec2{ Stream.Data[Vertex * 2u + 0u], Stream.Data[Vertex * 2u + 1u] };
				}
			}
		}
	}

	// ── state ───────────────────────────────────────────────────────────────────────────────────

	FNanoMeshAsset*             Asset        = nullptr;
	std::vector<FWorkingCluster> Level;

	/// @brief EVERY per-vertex attribute stream (`Normal` + `UV0` included), sorted by `AttributeType`.
	///
	/// This table is the single source of truth while the build runs: `Streams[s].Data` is indexed
	/// `[GlobalVertex * ComponentCount]` and `Asset->Positions` is the matching position column, so a vertex
	/// slot is one entry here and one entry there -- never two parallel bookkeeping schemes.
	std::vector<FNanoAttributeStream> Streams;

	std::size_t                 LevelFirst   = 0;
	std::uint32_t               MaxTriangles = 64;
	std::uint32_t               MaxVertices  = 128;
	std::uint32_t               MaxLevels    = 8;
	float                       Reduction    = 0.5f;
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