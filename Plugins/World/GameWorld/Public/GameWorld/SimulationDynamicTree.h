/// @file
/// @brief Mutable 3D broad phase. See docs/ME04_DYNAMIC_TREE.md for the balance proof.
#pragma once

#include <GameWorld/SimulationGeometry.h>

#include <memory>
#include <vector>

namespace Maho::Simulation::SpatialDetail
{

/// Leaf indices are private to the owner and expire on Remove. The owner validates
/// boxes, references and peak capacity before an exclusive, allocation-free commit.
class FDynamicSpatialTree
{
	using FIndex = std::uint32_t;
	static constexpr FIndex KNone = (std::numeric_limits<FIndex>::max)();

	struct FChildren
	{
		FIndex A, B;
	};

	struct FNode
	{
		Box Bounds;
		FIndex Parent; // Next free index when recycled.
		FIndex Height; // Zero for leaves.
		union
		{
			std::size_t Ref;
			FChildren Children;
		};
	};
	static_assert(sizeof(FNode) == 64);
	static constexpr FIndex KPage = 16 * 1024 / sizeof(FNode);

	std::vector<std::unique_ptr<FNode[]>> Pages;
	FIndex Root = KNone;
	FIndex Free = KNone;
	FIndex Tail = 0;
	FIndex Count = 0;

	[[nodiscard]] FNode& At(FIndex I) noexcept { return Pages[I / KPage][I % KPage]; }
	[[nodiscard]] const FNode& At(FIndex I) const noexcept { return Pages[I / KPage][I % KPage]; }

	// UE 5.6 Renderer/Private/DynamicBVH.h:899-967. Growth never moves a node.
	FIndex Allocate() noexcept
	{
		if (Free == KNone) { return Tail++; }
		const auto I = Free;
		Free = At(I).Parent;
		return I;
	}

	void Release(FIndex I) noexcept
	{
		At(I).Parent = Free;
		Free = I;
	}

	// Match SimulationSpatialTree.h: unloaded boxes have an inverted X interval.
	static bool Empty(const Box& B) noexcept { return B.Min.X > B.Max.X; }

	static Box Union(Box A, const Box& B) noexcept
	{
		if (Empty(A)) { return B; }
		if (!Empty(B)) { A.Encapsulate(B); }
		return A;
	}

	// Scale before adding to keep the centre finite even for large finite endpoints.
	static V Center(const Box& B) noexcept { return B.Min * 0.5 + B.Max * 0.5; }

	// UE 5.6 Renderer/Private/DynamicBVH.h:455-490, single-path centroid descent.
	static double Distance(V P, const Box& B) noexcept
	{
		const V D = Center(B) - P;
		return std::abs(D.X) + std::abs(D.Y) + std::abs(D.Z);
	}

	static bool PreferFirst(V P, const FNode& A, const FNode& B) noexcept
	{
		const auto L = Distance(P, A.Bounds);
		const auto R = Distance(P, B.Bounds);
		return L != R ? L < R : A.Height <= B.Height;
	}

	void Refresh(FNode& N) noexcept
	{
		const auto& A = At(N.Children.A);
		const auto& B = At(N.Children.B);
		N.Bounds = Union(A.Bounds, B.Bounds);
		N.Height = 1 + (std::max)(A.Height, B.Height);
	}

	// AVL single rotation on unordered children, keeping the subtree's root slot.
	// Move the taller grandchild up. On equal heights pair the nearer one with Light.
	void Rotate(FIndex Parent, FIndex Heavy, FIndex& Light) noexcept
	{
		auto& H = At(Heavy);
		auto& A = At(H.Children.A);
		auto& B = At(H.Children.B);
		const bool LiftA = A.Height != B.Height ? A.Height > B.Height
			: !PreferFirst(Center(At(Light).Bounds), A, B);
		auto& Lift = LiftA ? H.Children.A : H.Children.B;
		At(Lift).Parent = Parent;
		At(Light).Parent = Heavy;
		std::swap(Lift, Light);
		Refresh(H);
	}

	void Repair(FIndex I) noexcept
	{
		while (I != KNone)
		{
			auto& N = At(I);
			auto& [A, B] = N.Children;
			const auto L = At(A).Height;
			const auto R = At(B).Height;
			if (L > R + 1) { Rotate(I, A, B); }
			else if (R > L + 1) { Rotate(I, B, A); }
			Refresh(N);
			I = N.Parent;
		}
	}

	void Replace(FIndex Old, FIndex Next) noexcept
	{
		const auto Parent = At(Old).Parent;
		At(Next).Parent = Parent;
		if (Parent == KNone) { Root = Next; }
		else
		{
			auto& [A, B] = At(Parent).Children;
			(A == Old ? A : B) = Next;
		}
	}

	FIndex FindSibling(V P) const noexcept
	{
		auto I = Root;
		while (At(I).Height)
		{
			const auto [A, B] = At(I).Children;
			I = PreferFirst(P, At(A), At(B)) ? A : B;
		}
		return I;
	}

	void Attach(FIndex Leaf, FIndex Sibling) noexcept
	{
		if (Root == KNone)
		{
			Root = Leaf;
			At(Leaf).Parent = KNone;
			return;
		}
		const auto Parent = Allocate();
		Replace(Sibling, Parent);
		At(Parent).Children = { Sibling, Leaf };
		At(Sibling).Parent = At(Leaf).Parent = Parent;
		Repair(Parent);
	}

	// UE 5.6 Experimental/Chaos/Public/Chaos/AABBTree.h:1741-1798.
	void Detach(FIndex Leaf) noexcept
	{
		const auto Parent = At(Leaf).Parent;
		if (Parent == KNone)
		{
			Root = KNone;
			return;
		}
		const auto [A, B] = At(Parent).Children;
		Replace(Parent, A == Leaf ? B : A);
		Repair(At(Parent).Parent);
		Release(Parent);
	}

	// Same longest-centroid-axis median as FSpatialTree::Split, one ref per leaf.
	template<class FGet, class FSet>
	FIndex Split(std::span<std::size_t> Refs, FIndex Parent, const FGet& Get, const FSet& Set)
	{
		const auto I = Allocate();
		auto& N = At(I);
		N.Parent = Parent;
		if (Refs.size() == 1)
		{
			N.Height = 0;
			N.Ref = Refs.front();
			N.Bounds = Get(N.Ref);
			Set(N.Ref, I);
			return I;
		}
		const auto First = Center(Get(Refs.front()));
		Box Centers{ First, First };
		for (const auto Ref : Refs.subspan(1))
		{
			const auto P = Center(Get(Ref));
			Centers.Encapsulate({ P, P });
		}
		const auto E = Centers.Extent();
		int AxisIndex = E.Y > E.X ? 1 : 0;
		if (E.Z > Axis(E, AxisIndex)) { AxisIndex = 2; }
		const auto Middle = Refs.size() / 2;
		std::nth_element(Refs.begin(), Refs.begin() + Middle, Refs.end(),
			[&](std::size_t A, std::size_t B)
			{
				const auto X = Axis(Center(Get(A)), AxisIndex);
				const auto Y = Axis(Center(Get(B)), AxisIndex);
				return X != Y ? X < Y : A < B;
			});
		N.Children = { Split(Refs.first(Middle), I, Get, Set), Split(Refs.subspan(Middle), I, Get, Set) };
		Refresh(N);
		return I;
	}

public:
	[[nodiscard]] std::size_t Size() const noexcept { return Count; }
	/// Borrowed until the next edit. An all-hidden tree has no visible bounds.
	[[nodiscard]] const Box* RootBounds() const noexcept
	{
		return Count && !Empty(At(Root).Bounds) ? &At(Root).Bounds : nullptr;
	}
	[[nodiscard]] std::size_t Height() const noexcept { return Count ? At(Root).Height : 0; }
	[[nodiscard]] std::size_t ReservedBytes() const noexcept
	{
		return Pages.size() * KPage * sizeof(FNode) + Pages.capacity() * sizeof(Pages.front());
	}

	/// Reserve for peak live leaves, including existing ones. A failed reservation
	/// leaves the published nodes untouched. Successfully allocated pages can stay.
	[[nodiscard]] bool Reserve(std::size_t MaxLiveLeaves) noexcept
	{
		if (MaxLiveLeaves > KNone / 2 + 1) { return false; }
		if (!MaxLiveLeaves) { return true; }
		const auto Required = (2 * MaxLiveLeaves - 2) / KPage + 1;
		try
		{
			if (Required > Pages.capacity())
			{
				Pages.reserve((std::max)(Required, Pages.capacity() * 2));
			}
			while (Pages.size() < Required)
			{
				Pages.push_back(std::make_unique_for_overwrite<FNode[]>(KPage));
			}
		}
		catch (const std::bad_alloc&)
		{
			return false;
		}
		return true;
	}

	/// Cold build on an empty tree. Reorders Refs and calls Set(Ref, Leaf) once
	/// per input. Get and Set must not throw or change any source bounds.
	/// Ties use Ref, so reproducible topology requires stable numeric references.
	template<class FGet, class FSet>
	[[nodiscard]] bool Build(std::span<std::size_t> Refs, const FGet& Get, const FSet& Set)
	{
		if (Count || !Reserve(Refs.size())) { return false; }
		if (!Refs.empty())
		{
			Root = Split(Refs, KNone, Get, Set);
			Count = static_cast<FIndex>(Refs.size());
		}
		return true;
	}

	[[nodiscard]] std::size_t Insert(std::size_t Ref, const Box& Bounds) noexcept
	{
		const auto I = Allocate();
		auto& N = At(I);
		N.Bounds = Bounds;
		N.Ref = Ref;
		N.Height = 0;
		Attach(I, Root == KNone ? KNone : FindSibling(Center(Bounds)));
		++Count;
		return I;
	}

	void Remove(std::size_t Leaf) noexcept
	{
		const auto I = static_cast<FIndex>(Leaf);
		Detach(I);
		Release(I);
		--Count;
	}

	void SetRef(std::size_t Leaf, std::size_t Ref) noexcept
	{
		At(static_cast<FIndex>(Leaf)).Ref = Ref;
	}

	void Refit(std::size_t Leaf, const Box& Bounds) noexcept
	{
		const auto I = static_cast<FIndex>(Leaf);
		auto& N = At(I);
		if (Bounds.Min == N.Bounds.Min && Bounds.Max == N.Bounds.Max) { return; }
		const auto P = Center(Bounds);
		double SiblingDistance = 0;
		N.Bounds = Bounds;
		for (auto Child = I; At(Child).Parent != KNone; )
		{
			const auto Parent = At(Child).Parent;
			auto& A = At(Parent);
			const auto [L, R] = A.Children;
			// Test competing branches on the refit path, including overlapping
			// steps. Many small moves can cross a whole scene. Detach repairs
			// all affected ancestors, including any already refreshed below.
			if (!Empty(Bounds))
			{
				const auto D = Distance(P, At(Child == L ? R : L).Bounds);
				if (Child == I) { SiblingDistance = D; }
				else if (D < SiblingDistance)
				{
					Detach(I);
					Attach(I, FindSibling(P));
					return;
				}
			}
			const auto Merged = Union(At(L).Bounds, At(R).Bounds);
			if (Merged.Min == A.Bounds.Min && Merged.Max == A.Bounds.Max) { break; }
			A.Bounds = Merged;
			Child = Parent;
		}
	}

	/// Fixed topology, e.g. a common translation. Visit only live nodes, including hidden leaves.
	/// The owner supplies the actual projected boxes. See docs/ue_distill/ME04_BULK_REFIT.md.
	template<class FGet>
	void RefitAll(const FGet& Get) noexcept
	{
		const auto Walk = [&](const auto& Self, FIndex I) noexcept -> void
		{
			auto& N = At(I);
			if (!N.Height)
			{
				N.Bounds = Get(N.Ref);
				return;
			}
			Self(Self, N.Children.A);
			Self(Self, N.Children.B);
			Refresh(N);
		};
		if (Count) { Walk(Walk, Root); }
	}

	/// FSpatialTree::Visit<false, true>. Only the leaf callback counts candidates.
	template<class FEntry, class FLeaf>
	bool Visit(const double& Limit, FSpatialCounters* Counters, const FEntry& Entry, const FLeaf& Leaf) const
	{
		const auto Enter = [&](FIndex I)
		{
			const auto& B = At(I).Bounds;
			return Empty(B) ? std::numeric_limits<double>::infinity() : Entry(B);
		};
		const auto Walk = [&](const auto& Self, FIndex I, double DistanceIn) -> bool
		{
			if (DistanceIn > Limit || DistanceIn == std::numeric_limits<double>::infinity()) { return false; }
			if (Counters) { ++Counters->NodeVisits; }
			const auto& N = At(I);
			if (!N.Height) { return Leaf(N.Ref); }
			const auto [A, B] = N.Children;
			const auto L = Enter(A);
			const auto R = Enter(B);
			if (L <= R) { return Self(Self, A, L) || Self(Self, B, R); }
			return Self(Self, B, R) || Self(Self, A, L);
		};
		return Count && Walk(Walk, Root, Enter(Root));
	}
};

} // namespace Maho::Simulation::SpatialDetail
