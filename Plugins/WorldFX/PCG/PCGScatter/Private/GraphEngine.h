/// @file
/// @brief The deterministic declarative-graph engine behind `IPCGScatterService::ExecuteGraph`.
///
/// Structure (why it is shaped this way):
///   - **A topological sort, then a `switch`.** There is no instruction stream, no operand stack, no jump
///     table and no interpreter loop: `BuildExecutionPlan` proves the graph is a DAG (Kahn's algorithm,
///     smallest-index tie-break) and `EvaluateNode` dispatches on `EPCGNodeType`. "Zero bytecode VM" is
///     therefore what the code DOES, not a promise in a comment, and the whole plugin keeps its
///     `MahoCore.dll + CRT + KERNEL32.dll` import table.
///   - **Determinism is structural.** Every random decision is `FSplitMix64` seeded from
///     `MixHash(point.SeedHash, node.Seed)`, so a point's jitter is a pure function of the point and the
///     node -- never of the order in which the node happened to visit it. Every node emits its points in
///     the total order `(X, Z, SeedHash, Y)` and `ExecuteGraphImpl` sorts the final array the same way, so
///     two runs of the same graph over the same surface are `memcmp`-identical.
///   - **Bounded and typed.** The ceilings in `IPCGScatter.h` (`KPCGGraphMaxNodes` / `...Edges` /
///     `...PointsPerNode` / `...WorkItems`) are enforced here, and a refusal carries an
///     `EPCGGraphErrorType` plus the offending node -- never an empty result with no explanation.
///
/// Why an explicit proximity grid instead of loops: `Difference`, `Union` and `PointPrune` are all
/// "is anything within `r` of this point" queries. A nested loop over 100k points is 10^10 distance tests;
/// a uniform grid with one cell per `r` answers each query by examining the nine cells around it, which
/// keeps a whole 10-node ecology graph at interactive authoring speed while producing the SAME answer the
/// brute-force loop would (the cell test is a pure accelerator, the exact distance is what decides).
#pragma once

#include "ScatterEngine.h"

#include <PCGScatter/IPCGScatter.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace Maho::PCGScatter::Detail
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Deterministic helpers + the point total order
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One node's evaluated point set.
using FPCGNodePoints = std::vector<FPCGPoint>;

/// @brief The `[0, 1)` float behind a 32-bit hash (the same 24-bit trick as `FSplitMix64::NextUnit`).
[[nodiscard]] inline float GraphHashUnit(std::uint32_t Hash) noexcept
{
	return static_cast<float>(Hash >> 8u) * (1.0f / 16777216.0f);
}

/// @brief The random-stream key of one point inside one node (`SeedHash` mixed with the node's `Seed`).
[[nodiscard]] inline std::uint32_t GraphPointSeed(std::uint32_t SeedHash, std::uint32_t Seed) noexcept
{
	return MixHash(SeedHash ^ 0x9E3779B9u, Seed);
}

/// @brief Wraps an angle into `[0, 2pi)` (an exact multiple of `2pi` becomes `0`, never `2pi`).
[[nodiscard]] inline float GraphWrapAngle(float Radians) noexcept
{
	float Wrapped = std::fmod(Radians, KTwoPi);
	if (!(Wrapped >= 0.0f))
	{
		Wrapped += KTwoPi;
	}
	if (Wrapped >= KTwoPi)
	{
		Wrapped = 0.0f;
	}
	return Wrapped;
}

/// @brief The TOTAL order every node emits with: `X`, then `Z`, then `SeedHash`, then `Y`.
///
/// It is a total order (the triple `(X, Z, SeedHash)` already is), which is what makes a byte-identical
/// `memcmp` possible: two runs cannot "tie" and leave the order to the sort implementation.
[[nodiscard]] inline bool GraphPointLess(const FPCGPoint& A, const FPCGPoint& B) noexcept
{
	if (A.Position.X != B.Position.X)
	{
		return A.Position.X < B.Position.X;
	}
	if (A.Position.Z != B.Position.Z)
	{
		return A.Position.Z < B.Position.Z;
	}
	if (A.SeedHash != B.SeedHash)
	{
		return A.SeedHash < B.SeedHash;
	}
	return A.Position.Y < B.Position.Y;
}

/// @brief Sorts a node's output into the documented total order.
inline void GraphSortPoints(FPCGNodePoints& Points)
{
	std::sort(Points.begin(), Points.end(), GraphPointLess);
}

/// @brief The bounding box of a point set (`false` for an empty set).
[[nodiscard]] inline bool GraphPointBounds(const FPCGNodePoints& Points, FVec3& OutMin,
	FVec3& OutMax) noexcept
{
	if (Points.empty())
	{
		return false;
	}
	OutMin = Points[0].Position;
	OutMax = Points[0].Position;
	for (const FPCGPoint& Point : Points)
	{
		OutMin.X = (std::min)(OutMin.X, Point.Position.X);
		OutMin.Y = (std::min)(OutMin.Y, Point.Position.Y);
		OutMin.Z = (std::min)(OutMin.Z, Point.Position.Z);
		OutMax.X = (std::max)(OutMax.X, Point.Position.X);
		OutMax.Y = (std::max)(OutMax.Y, Point.Position.Y);
		OutMax.Z = (std::max)(OutMax.Z, Point.Position.Z);
	}
	return true;
}

/// @brief The point cap a node really runs with (`0` == the graph ceiling).
[[nodiscard]] inline std::size_t GraphNodePointCap(const FPCGGraphNodeDesc& Node) noexcept
{
	if (Node.MaxPoints == 0u)
	{
		return KPCGGraphMaxPointsPerNode;
	}
	return (Node.MaxPoints < KPCGGraphMaxPointsPerNode) ? Node.MaxPoints : KPCGGraphMaxPointsPerNode;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The uniform proximity grid (the accelerator behind Difference / Union / PointPrune)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A uniform XZ hash grid of positions: "is anything within `r` of `(x, z)`".
///
/// The grid is built over the point bounds EXPANDED by `r`, so a query that lands outside the grid is
/// provably farther than `r` from every stored point (and answers `false` without a single distance test).
/// That is the one property the callers rely on: the accelerator may never change the answer.
class FGraphProximityGrid
{
public:
	/// @brief Prepares an empty grid for one cell size (`Radius`), over a world rectangle.
	void Reset(float OriginX, float OriginZ, float SizeX, float SizeZ, float Radius)
	{
		CellSize = (Radius > 1.0e-3f) ? Radius : 1.0e-3f;
		Origin   = FVec2{ OriginX, OriginZ };
		const float SafeX = (SizeX > 0.0f) ? SizeX : 1.0f;
		const float SafeZ = (SizeZ > 0.0f) ? SizeZ : 1.0f;
		CellsX = (std::max)(1u, static_cast<std::uint32_t>(std::ceil(SafeX / CellSize)) + 1u);
		CellsZ = (std::max)(1u, static_cast<std::uint32_t>(std::ceil(SafeZ / CellSize)) + 1u);
		Buckets.assign(static_cast<std::size_t>(CellsX) * CellsZ, std::vector<std::uint32_t>{});
		Positions.clear();
	}

	/// @brief Builds the grid over a point set (bounds expanded by `Radius`).
	void Build(const FPCGNodePoints& Points, float Radius)
	{
		Reset(0.0f, 0.0f, 1.0f, 1.0f, Radius);
		if (Points.empty())
		{
			return;
		}
		float MinX = Points[0].Position.X;
		float MaxX = MinX;
		float MinZ = Points[0].Position.Z;
		float MaxZ = MinZ;
		for (const FPCGPoint& Point : Points)
		{
			MinX = (std::min)(MinX, Point.Position.X);
			MaxX = (std::max)(MaxX, Point.Position.X);
			MinZ = (std::min)(MinZ, Point.Position.Z);
			MaxZ = (std::max)(MaxZ, Point.Position.Z);
		}
		const float RadiusExpansion = (Radius > 0.0f) ? Radius : 0.0f;
		Reset(MinX - RadiusExpansion, MinZ - RadiusExpansion, (MaxX - MinX) + 2.0f * RadiusExpansion,
			(MaxZ - MinZ) + 2.0f * RadiusExpansion, Radius);
		for (const FPCGPoint& Point : Points)
		{
			Add(Point.Position.X, Point.Position.Z);
		}
	}

	/// @brief Appends one position (the grid keeps no ownership of the point itself).
	void Add(float WorldX, float WorldZ)
	{
		const auto Index = static_cast<std::uint32_t>(Positions.size());
		Positions.push_back(FVec2{ WorldX, WorldZ });
		bool                bInside = false;
		const std::uint32_t Cell = CellOf(WorldX, WorldZ, bInside);
		if (bInside && Cell < Buckets.size())
		{
			Buckets[Cell].push_back(Index);
		}
	}

	/// @brief `true` when a stored position lies within `Radius` of `(WorldX, WorldZ)` in the XZ plane.
	[[nodiscard]] bool HasWithin(float WorldX, float WorldZ, float Radius) const noexcept
	{
		if (Positions.empty() || !(Radius > 0.0f))
		{
			return false;
		}
		bool                bInside = false;
		const std::uint32_t Cell = CellOf(WorldX, WorldZ, bInside);
		if (!bInside)
		{
			return false; // outside the radius-expanded bounds: nothing can be this close
		}
		const std::uint32_t CellX = Cell % CellsX;
		const std::uint32_t CellZ = Cell / CellsX;
		const std::int32_t  Reach = static_cast<std::int32_t>(std::ceil(Radius / CellSize));
		const std::int32_t  MinX = static_cast<std::int32_t>(CellX) - Reach;
		const std::int32_t  MaxX = static_cast<std::int32_t>(CellX) + Reach;
		const std::int32_t  MinZ = static_cast<std::int32_t>(CellZ) - Reach;
		const std::int32_t  MaxZ = static_cast<std::int32_t>(CellZ) + Reach;
		const float         RadiusSq = Radius * Radius;

		for (std::int32_t Z = MinZ; Z <= MaxZ; ++Z)
		{
			if (Z < 0 || Z >= static_cast<std::int32_t>(CellsZ))
			{
				continue;
			}
			for (std::int32_t X = MinX; X <= MaxX; ++X)
			{
				if (X < 0 || X >= static_cast<std::int32_t>(CellsX))
				{
					continue;
				}
				const std::uint32_t Bucket =
					static_cast<std::uint32_t>(Z) * CellsX + static_cast<std::uint32_t>(X);
				for (const std::uint32_t Index : Buckets[Bucket])
				{
					const FVec2& Stored = Positions[Index];
					const float  Dx = Stored.X - WorldX;
					const float  Dz = Stored.Y - WorldZ;
					if ((Dx * Dx + Dz * Dz) <= RadiusSq)
					{
						return true;
					}
				}
			}
		}
		return false;
	}

	/// @brief `true` when the grid holds no position at all.
	[[nodiscard]] bool IsEmpty() const noexcept
	{
		return Positions.empty();
	}

private:
	/// @brief The clamped cell of a world position, and whether it landed inside the grid.
	[[nodiscard]] std::uint32_t CellOf(float WorldX, float WorldZ, bool& bOutInside) const noexcept
	{
		const float LocalX = (WorldX - Origin.X) / CellSize;
		const float LocalZ = (WorldZ - Origin.Y) / CellSize;
		bOutInside = !(LocalX < 0.0f) && !(LocalZ < 0.0f) && (LocalX < static_cast<float>(CellsX))
			&& (LocalZ < static_cast<float>(CellsZ));
		if (!bOutInside)
		{
			return 0u;
		}
		const auto X = static_cast<std::uint32_t>(LocalX);
		const auto Z = static_cast<std::uint32_t>(LocalZ);
		return Z * CellsX + X;
	}

	float CellSize = 1.0f;
	FVec2 Origin{ 0.0f, 0.0f };

	std::uint32_t CellsX = 1u;
	std::uint32_t CellsZ = 1u;

	std::vector<std::vector<std::uint32_t>> Buckets;
	std::vector<FVec2>                       Positions;
};

/// @brief Prepares `Grid` for incremental insertion over one point set, with the bounds grown by `Radius`.
///
/// The grown bounds are what make the "outside the grid means farther than `Radius`" shortcut sound: a
/// query outside them is at least `Radius` away from every stored point, so `HasWithin` answering `false`
/// without a distance test is exact, not an approximation.
inline void ResetGraphGridForPoints(FGraphProximityGrid& Grid, const FPCGNodePoints& Points,
	float Radius)
{
	FVec3 Min{};
	FVec3 Max{};
	if (!GraphPointBounds(Points, Min, Max))
	{
		Grid.Reset(0.0f, 0.0f, 1.0f, 1.0f, Radius);
		return;
	}
	const float Expansion = (Radius > 0.0f) ? Radius : 0.0f;
	Grid.Reset(Min.X - Expansion, Min.Z - Expansion, (Max.X - Min.X) + 2.0f * Expansion,
		(Max.Z - Min.Z) + 2.0f * Expansion, Radius);
}

/// @brief Prepares `Grid` over the union of TWO point sets (the operands of `Union`).
inline void ResetGraphGridForPoints(FGraphProximityGrid& Grid, const FPCGNodePoints& First,
	const FPCGNodePoints& Second, float Radius)
{
	FPCGNodePoints Both;
	Both.reserve(First.size() + Second.size());
	Both.insert(Both.end(), First.begin(), First.end());
	Both.insert(Both.end(), Second.begin(), Second.end());
	ResetGraphGridForPoints(Grid, Both, Radius);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The execution plan: node inputs + the topological order (with cycle detection)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One node's two input ports (`KPCGGraphNoNode` == unconnected).
struct FPCGNodePlan
{
	std::uint32_t BaseInput = KPCGGraphNoNode;
	std::uint32_t MaskInput = KPCGGraphNoNode;
};

/// @brief The proved graph shape: the evaluation order and the resolved input ports.
struct FPCGExecutionPlan
{
	std::vector<std::uint32_t>              Order;
	std::vector<FPCGNodePlan>               Inputs;
	std::vector<std::vector<std::uint32_t>> Consumers;
};

/// @brief `true` for the two operations that generate points instead of transforming them.
[[nodiscard]] inline bool IsGraphGeneratorNode(EPCGNodeType NodeType) noexcept
{
	return NodeType == EPCGNodeType::SurfaceSampler || NodeType == EPCGNodeType::SplineSampler;
}

/// @brief `true` for the two set operators (`Base` + `Mask`).
[[nodiscard]] inline bool IsGraphSetOperatorNode(EPCGNodeType NodeType) noexcept
{
	return NodeType == EPCGNodeType::Difference || NodeType == EPCGNodeType::Union;
}

/// @brief `true` when the value is one of the ten declared operations.
[[nodiscard]] inline bool IsGraphNodeTypeValid(EPCGNodeType NodeType) noexcept
{
	return static_cast<std::uint8_t>(NodeType)
		<= static_cast<std::uint8_t>(EPCGNodeType::StaticMeshSpawner);
}

/// @brief Validates the graph and builds its topological plan (`false` + a typed error on refusal).
///
/// The checks, in the order they run (so a caller can reason about which error wins):
///   - size ceilings (`EmptyGraph` / `TooManyNodes` / `TooManyEdges`);
///   - the ten node operations (`InvalidNodeType`);
///   - every edge's endpoints, self edges, the port value and duplicate `(To, Port)` pairs
///     (`InvalidEdge`); an edge into a GENERATOR is an `InvalidEdge` too (a sampler takes no input);
///   - every consumer's required ports (`MissingInput`);
///   - the Kahn topological sort (`CyclicGraph`, with the smallest still-blocked node as `ErrorNodeId`);
///   - the output node (`InvalidOutputNode`).
[[nodiscard]] inline bool BuildGraphExecutionPlan(const FPCGGraphDesc& Graph, FPCGExecutionPlan& OutPlan,
	EPCGGraphErrorType& OutError, std::uint32_t& OutErrorNodeId)
{
	OutPlan = FPCGExecutionPlan{};
	OutError = EPCGGraphErrorType::None;
	OutErrorNodeId = KPCGGraphNoNode;

	if (Graph.Nodes.empty())
	{
		OutError = EPCGGraphErrorType::EmptyGraph;
		return false;
	}
	if (Graph.Nodes.size() > KPCGGraphMaxNodes)
	{
		OutError = EPCGGraphErrorType::TooManyNodes;
		return false;
	}
	if (Graph.Edges.size() > KPCGGraphMaxEdges)
	{
		OutError = EPCGGraphErrorType::TooManyEdges;
		return false;
	}

	const auto NodeCount = static_cast<std::uint32_t>(Graph.Nodes.size());
	OutPlan.Inputs.assign(NodeCount, FPCGNodePlan{});
	OutPlan.Consumers.assign(NodeCount, std::vector<std::uint32_t>{});

	for (std::uint32_t Index = 0; Index < NodeCount; ++Index)
	{
		if (!IsGraphNodeTypeValid(Graph.Nodes[Index].NodeType))
		{
			OutError = EPCGGraphErrorType::InvalidNodeType;
			OutErrorNodeId = Index;
			return false;
		}
	}

	for (const FPCGGraphEdgeDesc& Edge : Graph.Edges)
	{
		if (Edge.FromNode >= NodeCount || Edge.ToNode >= NodeCount || Edge.FromNode == Edge.ToNode)
		{
			OutError = EPCGGraphErrorType::InvalidEdge;
			return false;
		}
		const auto Port = static_cast<std::uint8_t>(Edge.ToPort);
		if (Port > static_cast<std::uint8_t>(EPCGGraphPortType::Mask))
		{
			OutError = EPCGGraphErrorType::InvalidEdge;
			return false;
		}
		if (IsGraphGeneratorNode(Graph.Nodes[Edge.ToNode].NodeType))
		{
			OutError = EPCGGraphErrorType::InvalidEdge;
			OutErrorNodeId = Edge.ToNode;
			return false; // a sampler takes no input
		}

		FPCGNodePlan& Plan = OutPlan.Inputs[Edge.ToNode];
		std::uint32_t& Slot = (Port == static_cast<std::uint8_t>(EPCGGraphPortType::Mask))
			? Plan.MaskInput
			: Plan.BaseInput;
		if (Slot != KPCGGraphNoNode)
		{
			OutError = EPCGGraphErrorType::InvalidEdge;
			OutErrorNodeId = Edge.ToNode;
			return false; // two producers into one port: a contradictory declaration
		}
		Slot = Edge.FromNode;
		OutPlan.Consumers[Edge.FromNode].push_back(Edge.ToNode);
	}

	// Every consumer needs its `Base`, and the set operators need their `Mask` as well.
	for (std::uint32_t Index = 0; Index < NodeCount; ++Index)
	{
		const EPCGNodeType NodeType = Graph.Nodes[Index].NodeType;
		if (IsGraphGeneratorNode(NodeType))
		{
			continue;
		}
		const FPCGNodePlan& Plan = OutPlan.Inputs[Index];
		if (Plan.BaseInput == KPCGGraphNoNode)
		{
			OutError = EPCGGraphErrorType::MissingInput;
			OutErrorNodeId = Index;
			return false;
		}
		if (IsGraphSetOperatorNode(NodeType) && Plan.MaskInput == KPCGGraphNoNode)
		{
			OutError = EPCGGraphErrorType::MissingInput;
			OutErrorNodeId = Index;
			return false;
		}
	}

	// Kahn's algorithm. Ties are broken by the SMALLEST node index, so the order is a total function of
	// the declaration -- a regression can pin it and a reordered `Nodes` array is a different graph.
	std::vector<std::uint32_t> InDegree(NodeCount, 0u);
	for (std::uint32_t Index = 0; Index < NodeCount; ++Index)
	{
		const FPCGNodePlan& Plan = OutPlan.Inputs[Index];
		std::uint32_t       Degree = 0u;
		if (Plan.BaseInput != KPCGGraphNoNode)
		{
			++Degree;
		}
		if (Plan.MaskInput != KPCGGraphNoNode)
		{
			++Degree;
		}
		InDegree[Index] = Degree;
	}

	std::vector<bool> Emitted(NodeCount, false);
	OutPlan.Order.reserve(NodeCount);
	for (std::uint32_t Step = 0; Step < NodeCount; ++Step)
	{
		std::uint32_t Next = KPCGGraphNoNode;
		for (std::uint32_t Index = 0; Index < NodeCount; ++Index)
		{
			if (!Emitted[Index] && InDegree[Index] == 0u)
			{
				Next = Index;
				break; // the scan is ascending, so this IS the smallest ready index
			}
		}
		if (Next == KPCGGraphNoNode)
		{
			OutError = EPCGGraphErrorType::CyclicGraph;
			for (std::uint32_t Index = 0; Index < NodeCount; ++Index)
			{
				if (!Emitted[Index])
				{
					OutErrorNodeId = Index;
					break;
				}
			}
			return false;
		}
		Emitted[Next] = true;
		OutPlan.Order.push_back(Next);
		for (const std::uint32_t Consumer : OutPlan.Consumers[Next])
		{
			if (InDegree[Consumer] > 0u)
			{
				--InDegree[Consumer];
			}
		}
	}

	const std::uint32_t OutputNode = (Graph.OutputNode == KPCGGraphNoNode)
		? (NodeCount - 1u)
		: Graph.OutputNode;
	if (OutputNode >= NodeCount)
	{
		OutError = EPCGGraphErrorType::InvalidOutputNode;
		OutErrorNodeId = OutputNode;
		return false;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The per-node kernels
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `SurfaceSampler`: a jittered lattice over the surface rectangle (the graph's origin node).
[[nodiscard]] inline bool EvaluateSurfaceSampler(const FPCGGraphNodeDesc& Node, std::uint32_t NodeIndex,
	const FPCGScatterSurfaceView& Surface, const FSurfaceSampler& Sampler, FPCGNodePoints& Out,
	FPCGGraphExecResult& Result)
{
	Out.clear();
	const float Margin = (Node.EdgeMargin > 0.0f) ? Node.EdgeMargin : 0.0f;
	const float MinX = Surface.WorldOriginX + Margin;
	const float MinZ = Surface.WorldOriginZ + Margin;
	const float SizeX = Surface.WorldSizeX - 2.0f * Margin;
	const float SizeZ = Surface.WorldSizeZ - 2.0f * Margin;
	if (!(SizeX > 1.0e-3f) || !(SizeZ > 1.0e-3f))
	{
		return true; // an empty domain is a legal (empty) result, not an error
	}

	const float         Spacing = (Node.Spacing > 0.05f) ? Node.Spacing : 0.05f;
	const std::size_t   Cap = GraphNodePointCap(Node);
	const auto          AxisCount = [Spacing](float Extent) noexcept -> std::uint32_t
	{
		const float Cells = std::ceil(Extent / Spacing);
		if (!(Cells >= 1.0f))
		{
			return 1u;
		}
		return (Cells > 2048.0f) ? 2048u : static_cast<std::uint32_t>(Cells);
	};
	const std::uint32_t CountX = AxisCount(SizeX);
	const std::uint32_t CountZ = AxisCount(SizeZ);

	const float Jitter = 0.45f * Spacing;
	for (std::uint32_t CellZ = 0; CellZ < CountZ; ++CellZ)
	{
		for (std::uint32_t CellX = 0; CellX < CountX; ++CellX)
		{
			if (Out.size() >= Cap)
			{
				return true;
			}
			++Result.WorkItems;
			const float LatticeX = MinX + (static_cast<float>(CellX) + 0.5f) * Spacing;
			const float LatticeZ = MinZ + (static_cast<float>(CellZ) + 0.5f) * Spacing;
			if (LatticeX > MinX + SizeX || LatticeZ > MinZ + SizeZ)
			{
				continue;
			}

			// The jitter is hashed from the INTEGER lattice cell, so it is a stable property of a world
			// position: the same cell yields the same offset in every run and in every node that reuses
			// the seed, which is what keeps two evaluations byte-identical.
			FSplitMix64 Rng{ static_cast<std::uint64_t>(
				MixHash(MixHash(CellX, CellZ), Node.Seed)) * 0x9E3779B97F4A7C15ull };
			const float X = LatticeX + Rng.NextRange(-Jitter, Jitter);
			const float Z = LatticeZ + Rng.NextRange(-Jitter, Jitter);

			const FPCGScatterSurfaceSample Sample = Sampler.Sample(X, Z, 0.5f);
			if (!Sample.bInsideWorld)
			{
				++Result.PointsRejected;
				continue;
			}
			FPCGPoint Point;
			Point.Position = FVec3{ X, Sample.Height, Z };
			Point.Normal = Sample.Normal;
			Point.YawRadians = Rng.NextRange(0.0f, KTwoPi);
			Point.Scale = 1.0f;
			Point.Density = 1.0f;
			Point.SeedHash = MixHash(HashPosition(X, Z), Node.Seed);
			Point.SourceNodeId = NodeIndex;
			Point.ArchetypeId = 0u;
			Out.push_back(Point);
			++Result.PointsSampled;
		}
	}
	GraphSortPoints(Out);
	return true;
}

/// @brief `SplineSampler`: arc-length stepped points along the graph's exclusion splines.
[[nodiscard]] inline bool EvaluateSplineSampler(const FPCGGraphDesc& Graph,
	const FPCGGraphNodeDesc& Node, std::uint32_t NodeIndex, const FSurfaceSampler& Sampler,
	FPCGNodePoints& Out, FPCGGraphExecResult& Result)
{
	Out.clear();
	const std::size_t Cap = GraphNodePointCap(Node);
	const float       Step = (Node.Spacing > 0.05f) ? Node.Spacing : 0.05f;
	const std::size_t SplineCount = (std::min)(Graph.Splines.size(),
		static_cast<std::size_t>(KPCGGraphMaxSplines));

	for (std::size_t SplineIndex = 0; SplineIndex < SplineCount; ++SplineIndex)
	{
		if (!Node.bAllSplines && SplineIndex != static_cast<std::size_t>(Node.SplineIndex))
		{
			continue;
		}
		const FPCGExclusionSpline& Spline = Graph.Splines[SplineIndex];
		if (Spline.Points.empty())
		{
			continue;
		}

		/// Emits the point at one centreline position (the surface supplies the height and the normal).
		const auto Emit = [&](float WorldX, float WorldZ) -> bool
		{
			if (Out.size() >= Cap)
			{
				return false;
			}
			++Result.WorkItems;
			const FPCGScatterSurfaceSample Sample = Sampler.Sample(WorldX, WorldZ, 0.5f);
			if (!Sample.bInsideWorld)
			{
				++Result.PointsRejected;
				return true;
			}
			FPCGPoint Point;
			Point.Position = FVec3{ WorldX, Sample.Height, WorldZ };
			Point.Normal = Sample.Normal;
			Point.YawRadians = 0.0f;
			Point.Scale = 1.0f;
			Point.Density = 1.0f;
			Point.SeedHash = MixHash(MixHash(HashPosition(WorldX, WorldZ), Node.Seed),
				static_cast<std::uint32_t>(SplineIndex));
			Point.SourceNodeId = NodeIndex;
			Out.push_back(Point);
			++Result.PointsSampled;
			return true;
		};

		if (Spline.Points.size() == 1u)
		{
			if (!Emit(Spline.Points[0].X, Spline.Points[0].Y))
			{
				break;
			}
			continue;
		}

		for (std::size_t Segment = 0; (Segment + 1u) < Spline.Points.size(); ++Segment)
		{
			const FVec2& A = Spline.Points[Segment];
			const FVec2& B = Spline.Points[Segment + 1u];
			const float  Dx = B.X - A.X;
			const float  Dz = B.Y - A.Y;
			const float  Length = std::sqrt(Dx * Dx + Dz * Dz);
			const std::uint32_t Steps = (std::max)(1u,
				static_cast<std::uint32_t>(std::ceil(Length / Step)));
			for (std::uint32_t StepIndex = 0; StepIndex < Steps; ++StepIndex)
			{
				const float T = static_cast<float>(StepIndex) / static_cast<float>(Steps);
				if (!Emit(A.X + Dx * T, A.Y + Dz * T))
				{
					break;
				}
			}
		}
		// The polyline's final vertex: without it a road would end one step short of its own end.
		const FVec2& Last = Spline.Points.back();
		(void)Emit(Last.X, Last.Y);
	}
	GraphSortPoints(Out);
	return true;
}

/// @brief `DensityFilter`: keeps a deterministic fraction of the points.
[[nodiscard]] inline bool EvaluateDensityFilter(const FPCGGraphNodeDesc& Node,
	const FPCGNodePoints& Input, FPCGNodePoints& Out, FPCGGraphExecResult& Result)
{
	Out.clear();
	const float Density = Saturate(Node.Density);
	const std::size_t Cap = GraphNodePointCap(Node);
	Out.reserve((std::min)(Input.size(), Cap));
	for (const FPCGPoint& Point : Input)
	{
		++Result.WorkItems;
		const std::uint32_t Key = GraphPointSeed(Point.SeedHash, Node.Seed);
		if (GraphHashUnit(Key) >= Density)
		{
			++Result.PointsRejected;
			continue;
		}
		Out.push_back(Point);
		if (Out.size() >= Cap)
		{
			break;
		}
	}
	return true;
}

/// @brief `SlopeHeightFilter`: the inclusive height / slope / water-distance ranges.
[[nodiscard]] inline bool EvaluateSlopeHeightFilter(const FPCGGraphNodeDesc& Node,
	const FSurfaceSampler& Sampler, const FPCGNodePoints& Input, FPCGNodePoints& Out,
	FPCGGraphExecResult& Result)
{
	Out.clear();
	const std::size_t Cap = GraphNodePointCap(Node);
	Out.reserve((std::min)(Input.size(), Cap));
	for (const FPCGPoint& Point : Input)
	{
		++Result.WorkItems;
		const FPCGScatterSurfaceSample Sample = Sampler.Sample(Point.Position.X, Point.Position.Z, 0.5f);
		if (!Sample.bInsideWorld || Sample.Height < Node.MinHeight || Sample.Height > Node.MaxHeight
			|| Sample.SlopeDegrees < Node.MinSlopeDeg || Sample.SlopeDegrees > Node.MaxSlopeDeg
			|| Sample.DistanceFromWater < Node.MinDistanceFromWater
			|| Sample.DistanceFromWater > Node.MaxDistanceFromWater)
		{
			++Result.PointsRejected;
			continue;
		}
		FPCGPoint Accepted = Point;
		Accepted.Position.Y = Sample.Height; // re-seated: a filter never leaves a point floating
		Accepted.Normal = Sample.Normal;
		Out.push_back(Accepted);
		if (Out.size() >= Cap)
		{
			break;
		}
	}
	return true;
}

/// @brief `BoundsModifier`: the inclusive AABB.
[[nodiscard]] inline bool EvaluateBoundsModifier(const FPCGGraphNodeDesc& Node,
	const FPCGNodePoints& Input, FPCGNodePoints& Out, FPCGGraphExecResult& Result)
{
	Out.clear();
	const std::size_t Cap = GraphNodePointCap(Node);
	Out.reserve((std::min)(Input.size(), Cap));
	for (const FPCGPoint& Point : Input)
	{
		++Result.WorkItems;
		const FVec3& P = Point.Position;
		if (P.X < Node.BoundsMin.X || P.X > Node.BoundsMax.X || P.Y < Node.BoundsMin.Y
			|| P.Y > Node.BoundsMax.Y || P.Z < Node.BoundsMin.Z || P.Z > Node.BoundsMax.Z)
		{
			++Result.PointsRejected;
			continue;
		}
		Out.push_back(Point);
		if (Out.size() >= Cap)
		{
			break;
		}
	}
	return true;
}

/// @brief `Difference`: `Base` minus every point within `MergeRadius` of a `Mask` point (XZ).
[[nodiscard]] inline bool EvaluateDifference(const FPCGGraphNodeDesc& Node,
	const FPCGNodePoints& Base, const FPCGNodePoints& Mask, FPCGNodePoints& Out,
	FPCGGraphExecResult& Result)
{
	Out.clear();
	const float Radius = (Node.MergeRadius > 1.0e-3f) ? Node.MergeRadius : 1.0e-3f;
	FGraphProximityGrid Grid;
	Grid.Build(Mask, Radius);

	const std::size_t Cap = GraphNodePointCap(Node);
	Out.reserve((std::min)(Base.size(), Cap));
	for (const FPCGPoint& Point : Base)
	{
		++Result.WorkItems;
		if (Grid.HasWithin(Point.Position.X, Point.Position.Z, Radius))
		{
			++Result.PointsRejected;
			continue;
		}
		Out.push_back(Point);
		if (Out.size() >= Cap)
		{
			break;
		}
	}
	return true;
}

/// @brief `Union`: `Base` plus `Mask`, deduplicated by `MergeRadius` (XZ) and re-sorted.
///
/// The base set is inserted FIRST, so a duplicate is always resolved in favour of the base point -- the
/// rule has to be fixed or the output would depend on which operand happened to be visited first.
[[nodiscard]] inline bool EvaluateUnion(const FPCGGraphNodeDesc& Node, const FPCGNodePoints& Base,
	const FPCGNodePoints& Mask, FPCGNodePoints& Out, FPCGGraphExecResult& Result)
{
	Out.clear();
	const float Radius = (Node.MergeRadius > 1.0e-3f) ? Node.MergeRadius : 1.0e-3f;
	const std::size_t Cap = GraphNodePointCap(Node);

	// The accepted set keeps its own incremental grid: a candidate is kept only when nothing already
	// ACCEPTED lies within `Radius`, which is the only test that answers "is this a duplicate" correctly.
	FGraphProximityGrid Accepted;
	ResetGraphGridForPoints(Accepted, Base, Mask, Radius);
	Out.reserve((std::min)(Base.size() + Mask.size(), Cap));

	for (const FPCGPoint& Point : Base)
	{
		++Result.WorkItems;
		Accepted.Add(Point.Position.X, Point.Position.Z);
		Out.push_back(Point);
		if (Out.size() >= Cap)
		{
			GraphSortPoints(Out);
			return true;
		}
	}
	for (const FPCGPoint& Point : Mask)
	{
		++Result.WorkItems;
		if (Accepted.HasWithin(Point.Position.X, Point.Position.Z, Radius))
		{
			++Result.PointsMerged;
			continue;
		}
		Accepted.Add(Point.Position.X, Point.Position.Z);
		Out.push_back(Point);
		if (Out.size() >= Cap)
		{
			break;
		}
	}
	GraphSortPoints(Out);
	return true;
}

/// @brief `TransformJitter`: per-point offset / yaw / scale, re-seated on the surface.
///
/// The random stream is keyed by `(point.SeedHash, node.Seed)`, so a point's offset does not depend on
/// where the node visited it -- which is the property that makes the result order-independent AND
/// byte-identical between runs.
[[nodiscard]] inline bool EvaluateTransformJitter(const FPCGGraphNodeDesc& Node, std::uint32_t NodeIndex,
	const FSurfaceSampler& Sampler, const FPCGNodePoints& Input, FPCGNodePoints& Out,
	FPCGGraphExecResult& Result)
{
	Out.clear();
	const float MinOffsetX = (std::min)(Node.JitterMin.X, Node.JitterMax.X);
	const float MaxOffsetX = (std::max)(Node.JitterMin.X, Node.JitterMax.X);
	const float MinOffsetY = (std::min)(Node.JitterMin.Y, Node.JitterMax.Y);
	const float MaxOffsetY = (std::max)(Node.JitterMin.Y, Node.JitterMax.Y);
	const float MinOffsetZ = (std::min)(Node.JitterMin.Z, Node.JitterMax.Z);
	const float MaxOffsetZ = (std::max)(Node.JitterMin.Z, Node.JitterMax.Z);
	const float YawRange = std::fabs(Node.YawJitterDegrees) * KDegToRad;
	const float ScaleMin = (std::min)(Node.ScaleMin, Node.ScaleMax);
	const float ScaleMax = (std::max)(Node.ScaleMin, Node.ScaleMax);
	const std::size_t Cap = GraphNodePointCap(Node);

	Out.reserve((std::min)(Input.size(), Cap));
	for (const FPCGPoint& Point : Input)
	{
		++Result.WorkItems;
		const std::uint32_t Key = GraphPointSeed(Point.SeedHash, Node.Seed);
		FSplitMix64 Rng{ static_cast<std::uint64_t>(Key) * 0xD1B54A32D192ED03ull
			+ static_cast<std::uint64_t>(NodeIndex) };

		FPCGPoint Jittered = Point;
		const float OffsetX = Rng.NextRange(MinOffsetX, MaxOffsetX);
		const float OffsetY = Rng.NextRange(MinOffsetY, MaxOffsetY);
		const float OffsetZ = Rng.NextRange(MinOffsetZ, MaxOffsetZ);
		Jittered.Position.X += OffsetX;
		Jittered.Position.Z += OffsetZ;
		const FPCGScatterSurfaceSample Sample =
			Sampler.Sample(Jittered.Position.X, Jittered.Position.Z, 0.5f);
		if (Sample.bInsideWorld)
		{
			Jittered.Position.Y = Sample.Height + OffsetY; // the XZ jitter rides the ground
			Jittered.Normal = Sample.Normal;
		}
		else
		{
			Jittered.Position.Y += OffsetY;
		}
		Jittered.YawRadians = GraphWrapAngle(Jittered.YawRadians
			+ Rng.NextRange(-YawRange, YawRange));
		Jittered.Scale *= Rng.NextRange(ScaleMin, ScaleMax);
		Jittered.SeedHash = MixHash(Point.SeedHash, Node.Seed);
		Jittered.SourceNodeId = NodeIndex;
		Out.push_back(Jittered);
		if (Out.size() >= Cap)
		{
			break;
		}
	}
	GraphSortPoints(Out);
	return true;
}

/// @brief `PointPrune`: minimum-spacing pruning in the total order, then the point cap.
[[nodiscard]] inline bool EvaluatePointPrune(const FPCGGraphNodeDesc& Node, const FPCGNodePoints& Input,
	FPCGNodePoints& Out, FPCGGraphExecResult& Result)
{
	Out.clear();
	const float Spacing = (Node.MinSpacing > 1.0e-3f) ? Node.MinSpacing
		: ((Node.MergeRadius > 1.0e-3f) ? Node.MergeRadius : 0.5f);
	const std::size_t Cap = GraphNodePointCap(Node);

	FPCGNodePoints Sorted = Input;
	GraphSortPoints(Sorted);

	// Greedy over the total order, with the ACCEPTED points in an incremental grid: the first point of a
	// cluster always wins, so the surviving set is a pure function of the sorted input (a brute-force
	// loop would keep exactly the same points, which is what a regression compares against).
	FGraphProximityGrid Accepted;
	ResetGraphGridForPoints(Accepted, Sorted, Spacing);
	Out.reserve((std::min)(Sorted.size(), Cap));
	for (const FPCGPoint& Point : Sorted)
	{
		++Result.WorkItems;
		if (Accepted.HasWithin(Point.Position.X, Point.Position.Z, Spacing))
		{
			++Result.PointsRejected;
			continue;
		}
		Accepted.Add(Point.Position.X, Point.Position.Z);
		Out.push_back(Point);
		if (Out.size() >= Cap)
		{
			break;
		}
	}
	GraphSortPoints(Out);
	return true;
}

/// @brief `StaticMeshSpawner`: the terminal node (archetype + sink + normal alignment + final order).
[[nodiscard]] inline bool EvaluateStaticMeshSpawner(const FPCGGraphNodeDesc& Node, std::uint32_t NodeIndex,
	const FPCGNodePoints& Input, FPCGNodePoints& Out, FPCGGraphExecResult& Result)
{
	Out.clear();
	const float Sink = (Node.SinkIntoGround > -1.0e6f && Node.SinkIntoGround < 1.0e6f)
		? Node.SinkIntoGround
		: 0.0f;
	const float Align = Saturate(Node.NormalAlign);
	const std::size_t Cap = GraphNodePointCap(Node);

	Out.reserve((std::min)(Input.size(), Cap));
	for (const FPCGPoint& Point : Input)
	{
		++Result.WorkItems;
		FPCGPoint Spawned = Point;
		Spawned.ArchetypeId = Node.ArchetypeId;
		Spawned.SourceNodeId = NodeIndex;
		Spawned.Position.Y -= Sink;
		if (Align > 0.0f)
		{
			const FVec3 Up{ 0.0f, 1.0f, 0.0f };
			const FVec3 Blended = Spawned.Normal * (1.0f - Align) + Up * Align;
			Spawned.Normal = (Blended.LengthSq() > KMathEpsilonSq) ? Blended.Normalized() : Up;
		}
		Out.push_back(Spawned);
		if (Out.size() >= Cap)
		{
			break;
		}
	}
	GraphSortPoints(Out);
	return true;
}

/// @brief Evaluates ONE node from its already-evaluated inputs.
[[nodiscard]] inline bool EvaluateGraphNode(const FPCGGraphDesc& Graph, std::uint32_t NodeIndex,
	const FPCGScatterSurfaceView& Surface, const FSurfaceSampler& Sampler, const FPCGExecutionPlan& Plan,
	const std::vector<FPCGNodePoints>& NodeOutputs, FPCGNodePoints& Out, FPCGGraphExecResult& Result,
	EPCGGraphErrorType& OutError)
{
	const FPCGGraphNodeDesc& Node = Graph.Nodes[NodeIndex];
	const FPCGNodePlan&      Inputs = Plan.Inputs[NodeIndex];

	// An unconnected port reads the shared empty set (validation already refused that case for every
	// consumer, so this only guards the generators). It must NOT alias the node's own output buffer --
	// `Out` is that buffer, and an operand that aliased it would be cleared before it was read.
	static const FPCGNodePoints KNoPoints;
	const FPCGNodePoints& Base = (Inputs.BaseInput == KPCGGraphNoNode) ? KNoPoints
																	   : NodeOutputs[Inputs.BaseInput];
	const FPCGNodePoints& Mask = (Inputs.MaskInput == KPCGGraphNoNode) ? KNoPoints
																	   : NodeOutputs[Inputs.MaskInput];

	switch (Node.NodeType)
	{
	case EPCGNodeType::SurfaceSampler:
		return EvaluateSurfaceSampler(Node, NodeIndex, Surface, Sampler, Out, Result);
	case EPCGNodeType::SplineSampler:
		return EvaluateSplineSampler(Graph, Node, NodeIndex, Sampler, Out, Result);
	case EPCGNodeType::DensityFilter:
		return EvaluateDensityFilter(Node, Base, Out, Result);
	case EPCGNodeType::SlopeHeightFilter:
		return EvaluateSlopeHeightFilter(Node, Sampler, Base, Out, Result);
	case EPCGNodeType::BoundsModifier:
		return EvaluateBoundsModifier(Node, Base, Out, Result);
	case EPCGNodeType::Difference:
		return EvaluateDifference(Node, Base, Mask, Out, Result);
	case EPCGNodeType::Union:
		return EvaluateUnion(Node, Base, Mask, Out, Result);
	case EPCGNodeType::TransformJitter:
		return EvaluateTransformJitter(Node, NodeIndex, Sampler, Base, Out, Result);
	case EPCGNodeType::PointPrune:
		return EvaluatePointPrune(Node, Base, Out, Result);
	case EPCGNodeType::StaticMeshSpawner:
		return EvaluateStaticMeshSpawner(Node, NodeIndex, Base, Out, Result);
	default:
		break;
	}
	OutError = EPCGGraphErrorType::InvalidNodeType;
	return false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The whole run
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Executes one graph (see `IPCGScatterService::ExecuteGraph` for the public contract).
///
/// The run is: validate + sort (`BuildGraphExecutionPlan`), evaluate every node in that order into its own
/// buffer, then copy the output node's buffer into `OutResult.Points` and sort it into the total order.
/// A failure at any point leaves `Points` EMPTY and the error typed -- a caller can always tell a refused
/// graph from a graph whose rules produced nothing.
[[nodiscard]] inline bool ExecuteGraphImpl(const FPCGGraphDesc& Graph,
	const FPCGScatterSurfaceView& Surface, FPCGGraphExecResult& OutResult)
{
	OutResult = FPCGGraphExecResult{};
	if (!Surface.IsValid())
	{
		OutResult.ErrorType = EPCGGraphErrorType::InvalidSurface;
		return false;
	}

	FPCGExecutionPlan Plan;
	EPCGGraphErrorType Error = EPCGGraphErrorType::None;
	std::uint32_t      ErrorNodeId = KPCGGraphNoNode;
	if (!BuildGraphExecutionPlan(Graph, Plan, Error, ErrorNodeId))
	{
		// The partial order the sort DID prove is published even on a refusal: it is the difference
		// between "your graph is cyclic, here is how far the sort got" and an opaque failure.
		OutResult.TopologicalOrder = Plan.Order;
		OutResult.ErrorType = Error;
		OutResult.ErrorNodeId = ErrorNodeId;
		return false;
	}
	OutResult.TopologicalOrder = Plan.Order;

	const FSurfaceSampler Sampler(Surface);
	std::vector<FPCGNodePoints> NodeOutputs(Graph.Nodes.size());

	for (const std::uint32_t NodeIndex : Plan.Order)
	{
		if (OutResult.WorkItems > KPCGGraphMaxWorkItems)
		{
			OutResult.ErrorType = EPCGGraphErrorType::WorkLimitExceeded;
			OutResult.ErrorNodeId = NodeIndex;
			OutResult.Points.clear();
			return false;
		}
		if (!EvaluateGraphNode(Graph, NodeIndex, Surface, Sampler, Plan, NodeOutputs,
				NodeOutputs[NodeIndex], OutResult, Error))
		{
			OutResult.ErrorType = Error;
			OutResult.ErrorNodeId = NodeIndex;
			OutResult.Points.clear();
			return false;
		}
		++OutResult.NodesEvaluated;
	}

	const std::uint32_t OutputNode = (Graph.OutputNode == KPCGGraphNoNode)
		? (static_cast<std::uint32_t>(Graph.Nodes.size()) - 1u)
		: Graph.OutputNode;
	OutResult.Points = NodeOutputs[OutputNode];
	GraphSortPoints(OutResult.Points);
	if (OutResult.Points.size() > KPCGGraphMaxPointsPerNode)
	{
		OutResult.ErrorType = EPCGGraphErrorType::PointLimitExceeded;
		OutResult.ErrorNodeId = OutputNode;
		OutResult.Points.clear();
		return false;
	}
	if (OutResult.WorkItems > KPCGGraphMaxWorkItems)
	{
		OutResult.ErrorType = EPCGGraphErrorType::WorkLimitExceeded;
		OutResult.ErrorNodeId = OutputNode;
		OutResult.Points.clear();
		return false;
	}

	OutResult.bSucceeded = true;
	OutResult.ErrorType = EPCGGraphErrorType::None;
	OutResult.ErrorNodeId = KPCGGraphNoNode;
	return true;
}

} // namespace Maho::PCGScatter::Detail
