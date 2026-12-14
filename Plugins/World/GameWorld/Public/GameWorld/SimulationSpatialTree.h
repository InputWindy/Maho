/// @file
/// @brief Shared median BVH for the instance layer and immutable local triangle sets.
#pragma once

#include <GameWorld/SimulationGeometry.h>

#include <numeric>
#include <vector>

namespace Maho::Simulation::SpatialDetail
{

class FSpatialTree
{
	static constexpr std::size_t KNone = static_cast<std::size_t>(-1);

	struct FNode
	{
		Box Bounds;
		std::size_t Parent = KNone;
		std::size_t Left = 0;
		std::size_t Right = 0;
		std::size_t Count = 0; ///< For leaves Left stores the first reference.
	};

	std::vector<std::size_t> Refs;
	std::vector<std::size_t> Leaves;
	std::vector<FNode> Nodes;

	// Only unloaded slots have an inverted X interval. Do not propagate
	// an empty child's other axes into its parent's union.
	[[nodiscard]] static Box Union(Box A, const Box& B) noexcept
	{
		if (A.Min.X > A.Max.X)
		{
			return B;
		}
		if (B.Min.X <= B.Max.X)
		{
			A.Encapsulate(B);
		}
		return A;
	}

	template<class FBounds>
	[[nodiscard]] Box RangeBounds(std::size_t First, std::size_t End, const FBounds& Get) const noexcept
	{
		Box Result = Get(Refs[First]);
		for (std::size_t I = First + 1; I < End; ++I)
		{
			Result = Union(Result, Get(Refs[I]));
		}
		return Result;
	}

	/// Adapted from 4743f94 Plugins/World/Physics/Private/PhysicsModule.cpp:1028-1093.
	/// Split the longest centroid axis at its median. Ties are broken by sorted
	/// logical identity, never by insertion order. Recursion depth is logarithmic.
	template<class FBounds>
	std::size_t Split(std::size_t First, std::size_t End, std::size_t Parent, const FBounds& Get)
	{
		const std::size_t Index = Nodes.size();
		const Box Bounds = RangeBounds(First, End, Get);
		Nodes.push_back({ Bounds, Parent });
		constexpr std::size_t KLeafCapacity = 4; // KMeshMaxLeafTriangles from the source above.
		if (End - First <= KLeafCapacity)
		{
			Nodes[Index].Left = First;
			Nodes[Index].Count = End - First;
			for (std::size_t I = First; I < End && !Leaves.empty(); ++I)
			{
				Leaves[Refs[I]] = Index;
			}
			return Index;
		}
		const auto Center = [&](std::size_t Ref) { return Get(Ref).Center(); };
		Box Centers{ Center(Refs[First]), Center(Refs[First]) };
		for (std::size_t I = First + 1; I < End; ++I)
		{
			const V P = Center(Refs[I]);
			Centers.Encapsulate({ P, P });
		}
		const V Extent = Centers.Extent();
		int Axis = Extent.Y > Extent.X ? 1 : 0;
		if (Extent.Z > SpatialDetail::Axis(Extent, Axis))
		{
			Axis = 2;
		}
		const std::size_t Middle = First + (End - First) / 2;
		std::nth_element(Refs.begin() + First, Refs.begin() + Middle, Refs.begin() + End,
			[&](std::size_t A, std::size_t B)
			{
				const double X = SpatialDetail::Axis(Center(A), Axis);
				const double Y = SpatialDetail::Axis(Center(B), Axis);
				return X != Y ? X < Y : A < B;
			});
		Nodes[Index].Left = Split(First, Middle, Index, Get);
		Nodes[Index].Right = Split(Middle, End, Index, Get);
		return Index;
	}

public:
	/// Called on a fresh tree, after ordering records by their logical identity.
	template<class FBounds>
	void Build(std::size_t Size, const FBounds& Get, bool bMutable)
	{
		if (Size != 0)
		{
			Refs.resize(Size);
			std::iota(Refs.begin(), Refs.end(), std::size_t{0});
			if (bMutable)
			{
				Leaves.resize(Size);
			}
			Nodes.reserve(Size);
			Split(0, Size, KNone, Get);
		}
	}

	[[nodiscard]] const Box& Root() const noexcept { return Nodes.front().Bounds; }

	template<class FBounds>
	void Refit(std::size_t Ref, const FBounds& Get) noexcept
	{
		std::size_t Index = Leaves[Ref];
		FNode& Leaf = Nodes[Index];
		Leaf.Bounds = RangeBounds(Leaf.Left, Leaf.Left + Leaf.Count, Get);
		while (Nodes[Index].Parent != KNone)
		{
			Index = Nodes[Index].Parent;
			FNode& Node = Nodes[Index];
			Node.Bounds = Union(Nodes[Node.Left].Bounds, Nodes[Node.Right].Bounds);
		}
	}

	/// Near-first traversal and progressively clipped length follow UE 5.6 Chaos/
	/// AABBTree.h:3097-3123 and PhysicsCore/Public/SQVisitor.h:378-409.
	template<bool Local, bool CanUnload, class FEntry, class FLeaf>
	bool Visit(const double& Limit, FSpatialCounters* Counters, const FEntry& Entry, const FLeaf& Leaf) const
	{
		const auto Enter = [&](std::size_t Index)
		{
			const Box& B = Nodes[Index].Bounds;
			if constexpr (CanUnload)
			{
				if (B.Min.X > B.Max.X)
				{
					return 2.0;
				}
			}
			return Entry(B);
		};
		const auto Walk = [&](const auto& Self, std::size_t Index, double Distance) -> bool
		{
			if (Distance > Limit)
			{
				return false;
			}
			if (Counters)
			{
				++Counters->NodeVisits;
				if constexpr (Local)
				{
					++Counters->LocalNodeVisits;
				}
			}
			const FNode& Node = Nodes[Index];
			if (Node.Count == 0)
			{
				const double L = Enter(Node.Left);
				const double R = Enter(Node.Right);
				if (L <= R)
				{
					return Self(Self, Node.Left, L) || Self(Self, Node.Right, R);
				}
				return Self(Self, Node.Right, R) || Self(Self, Node.Left, L);
			}
			for (std::size_t I = Node.Left; I < Node.Left + Node.Count; ++I)
			{
				if (Leaf(Refs[I]))
				{
					return true;
				}
			}
			return false;
		};
		return !Nodes.empty() && Walk(Walk, 0, Enter(0));
	}
};

} // namespace Maho::Simulation::SpatialDetail
