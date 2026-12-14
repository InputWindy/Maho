/// @file
/// @brief Deterministic static BVH with incremental refit. Build/update only on
/// a writable world revision. Const queries are read-only and allocate no scratch.
#pragma once

#include <GameWorld/SimulationGeometry.h>

#include <numeric>
#include <span>
#include <vector>

namespace Maho::Simulation
{

class FSpatialIndex
{
	using V = FVec3d;
	using Box = FBox3d;
	using FSegment = SpatialDetail::FSegment;
	static constexpr std::size_t KNone = static_cast<std::size_t>(-1);

	struct FNode
	{
		Box Bounds;
		std::size_t Parent = KNone;
		std::size_t Left = 0;
		std::size_t Right = 0;
		std::size_t Count = 0; ///< For leaves Left stores the first reference.
	};

public:
	/// A missing index and a successfully loaded empty collision set are distinct.
	/// Bulk replacement handles insertion, removal, streaming and origin changes.
	/// Failed changes leave the previous revision intact.
	[[nodiscard]] bool Build(std::span<const FSpatialShape> Shapes, std::uint64_t Revision = 1)
	{
		if (Revision <= Version || !std::all_of(Shapes.begin(), Shapes.end(), SpatialDetail::Usable))
		{
			return false;
		}
		FSpatialIndex Next;
		Next.Items.assign(Shapes.begin(), Shapes.end());
		std::sort(Next.Items.begin(), Next.Items.end(), Before);
		for (std::size_t I = 1; I < Next.Items.size(); ++I)
		{
			if (!Before(Next.Items[I - 1], Next.Items[I]))
			{
				return false;
			}
		}
		if (!Shapes.empty())
		{
			Next.Refs.resize(Shapes.size());
			std::iota(Next.Refs.begin(), Next.Refs.end(), std::size_t{0});
			Next.Leaves.resize(Shapes.size());
			Next.Nodes.reserve(Shapes.size());
			Next.Split(0, Shapes.size(), KNone);
		}
		Next.Version = Revision;
		*this = std::move(Next);
		return true;
	}

	[[nodiscard]] std::uint64_t Revision() const noexcept { return Version; }

	/// Same-key replacement only. The height of the median tree bounds refit work.
	[[nodiscard]] bool Update(const FSpatialShape& Shape)
	{
		if (!SpatialDetail::Usable(Shape) || Version == (std::numeric_limits<std::uint64_t>::max)())
		{
			return false;
		}
		const auto It = std::lower_bound(Items.begin(), Items.end(), Shape, Before);
		if (It == Items.end() || Before(Shape, *It))
		{
			return false;
		}
		*It = Shape;
		std::size_t Index = Leaves[static_cast<std::size_t>(It - Items.begin())];
		FNode& Leaf = Nodes[Index];
		Leaf.Bounds = RangeBounds(Leaf.Left, Leaf.Left + Leaf.Count);
		while (Nodes[Index].Parent != KNone)
		{
			Index = Nodes[Index].Parent;
			FNode& Node = Nodes[Index];
			Node.Bounds = Nodes[Node.Left].Bounds;
			Node.Bounds.Encapsulate(Nodes[Node.Right].Bounds);
		}
		++Version;
		return true;
	}

	/// Radius and half-segment both zero cast a finite ray. Start == End tests overlap.
	[[nodiscard]] FSpatialHit Sweep(const FSpatialQuery& Query) const noexcept
	{
		return CastQuery(Query, nullptr, false);
	}

	/// First accepted blocker only. Only the boolean answer is independent of tree order.
	[[nodiscard]] FSpatialHit Any(const FSpatialQuery& Query) const noexcept
	{
		return CastQuery(Query, nullptr, true);
	}

	/// Complete sorted intersection list. Never clipped to the first blocker.
	[[nodiscard]] bool All(const FSpatialQuery& Query, std::vector<FSpatialHit>& Out) const
	{
		Out.clear();
		const auto Result = CastQuery(Query, &Out, false);
		std::sort(Out.begin(), Out.end(), Earlier);
		return Result.bValid;
	}

	/// Rectangle is specified by its centre and two half-edge vectors.
	[[nodiscard]] FSpatialHit Rectangle(FVec3 Center, FVec3 HalfAxisU, FVec3 HalfAxisV,
		const FSpatialQuery& Filter) const noexcept
	{
		const V C = V::FromFloat(Center), U = V::FromFloat(HalfAxisU), W = V::FromFloat(HalfAxisV);
		const V E{ std::abs(U.X) + std::abs(W.X), std::abs(U.Y) + std::abs(W.Y),
			std::abs(U.Z) + std::abs(W.Z) };
		return Search(Filter, { C, {}, E }, U.IsFinite() && W.IsFinite()
			&& SpatialDetail::Cross(U, W).LengthSq() > 0.0, nullptr, false,
			[&](const FSpatialShape& Shape, double, int) { return SpatialDetail::NearPlane(Shape, C, U, W); });
	}

private:
	[[nodiscard]] static bool Before(const FSpatialShape& A, const FSpatialShape& B) noexcept
	{
		return A.Id != B.Id ? A.Id < B.Id : A.Part < B.Part;
	}

	[[nodiscard]] static bool Earlier(const FSpatialHit& A, const FSpatialHit& B) noexcept
	{
		if (A.ExactFraction != B.ExactFraction)
		{
			return A.ExactFraction < B.ExactFraction;
		}
		return A.Id != B.Id ? A.Id < B.Id : A.Part < B.Part;
	}

	[[nodiscard]] Box RangeBounds(std::size_t First, std::size_t End) const noexcept
	{
		Box Result = SpatialDetail::Bounds(Items[Refs[First]]);
		for (std::size_t I = First + 1; I < End; ++I)
		{
			Result.Encapsulate(SpatialDetail::Bounds(Items[Refs[I]]));
		}
		return Result;
	}

	/// Adapted from 4743f94 Plugins/World/Physics/Private/PhysicsModule.cpp:1028-1093.
	/// Split the longest centroid axis at its median. Ties are broken by sorted
	/// logical identity, never by insertion order. Recursion depth is logarithmic.
	std::size_t Split(std::size_t First, std::size_t End, std::size_t Parent)
	{
		const std::size_t Index = Nodes.size();
		const Box Bounds = RangeBounds(First, End);
		Nodes.push_back({ Bounds, Parent });
		constexpr std::size_t KLeafCapacity = 4; // KMeshMaxLeafTriangles from the source above.
		if (End - First <= KLeafCapacity)
		{
			Nodes[Index].Left = First;
			Nodes[Index].Count = End - First;
			for (std::size_t I = First; I < End; ++I)
			{
				Leaves[Refs[I]] = Index;
			}
			return Index;
		}
		const auto Center = [&](std::size_t Ref) { return SpatialDetail::Bounds(Items[Ref]).Center(); };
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
		Nodes[Index].Left = Split(First, Middle, Index);
		Nodes[Index].Right = Split(Middle, End, Index);
		return Index;
	}

	[[nodiscard]] FSpatialHit CastQuery(const FSpatialQuery& Q, std::vector<FSpatialHit>* Out,
		bool bAny) const
	{
		const V Start = V::FromFloat(Q.Start);
		const double R = Q.Radius, H = Q.HalfSegment;
		const FSegment Path{ Start, V::FromFloat(Q.End) - Start, { R, R + H, R } };
		return Search(Q, Path, R >= 0 && H >= 0 && (R > 0 || H == 0), Out, bAny,
			[&](const FSpatialShape& Shape, double Entry, int Axis)
			{
				return SpatialDetail::Cast(Path, Shape, R, H, Entry, Axis);
			});
	}

	/// Near-first traversal and progressively clipped length follow UE 5.6 Chaos/
	/// AABBTree.h:3097-3123 and PhysicsCore/Public/SQVisitor.h:378-409.
	template<class FTest>
	[[nodiscard]] FSpatialHit Search(const FSpatialQuery& Q, const FSegment& Path, bool bValidShape,
		std::vector<FSpatialHit>* Out, bool bAny, FTest Test) const
	{
		FSpatialHit Best;
		Best.Revision = Version;
		if (!bValidShape || Q.Channel == 0 || !Path.Start.IsFinite() || !Path.Delta.IsFinite()
			|| !Path.Extent.IsFinite())
		{
			Best.StatusType = ESpatialStatusType::InvalidRequest;
			return Best;
		}
		if (Version == 0)
		{
			return Best;
		}
		if (Q.RequiredRevision != 0 && Q.RequiredRevision != Version)
		{
			Best.StatusType = ESpatialStatusType::Expired;
			return Best;
		}
		Best.StatusType = ESpatialStatusType::Valid;
		Best.bValid = true;
		if (Nodes.empty())
		{
			return Best;
		}
		double Limit = 1.0;
		const auto Visit = [&](const auto& Self, std::size_t Index, double Entry) -> bool
		{
			if (Entry > Limit)
			{
				return false;
			}
			if (Q.Counters)
			{
				++Q.Counters->NodeVisits;
			}
			const FNode& Node = Nodes[Index];
			if (Node.Count == 0)
			{
				const double L = Path.Entry(Nodes[Node.Left].Bounds);
				const double R = Path.Entry(Nodes[Node.Right].Bounds);
				if (L <= R)
				{
					return Self(Self, Node.Left, L) || Self(Self, Node.Right, R);
				}
				return Self(Self, Node.Right, R) || Self(Self, Node.Left, L);
			}
			for (std::size_t I = Node.Left; I < Node.Left + Node.Count; ++I)
			{
				const FSpatialShape& S = Items[Refs[I]];
				if (Q.Counters)
				{
					++Q.Counters->Candidates;
				}
				if ((S.Channels & Q.Channel) == 0 || (S.bTrigger && !Q.bIncludeTriggers)
					|| S.Id == Q.Ignore)
				{
					continue;
				}
				int Axis = -1;
				const double ShapeEntry = Path.Entry(SpatialDetail::Bounds(S), &Axis);
				if (ShapeEntry > Limit)
				{
					continue;
				}
				if (Q.Counters)
				{
					++Q.Counters->ExactTests;
				}
				const auto Result = Test(S, ShapeEntry, Axis);
				if (!(Result.Time <= Limit) || (Q.bPenetratingOnly && Result.Depth <= 0.0))
				{
					continue;
				}
				FSpatialHit Hit;
				Hit.bValid = Hit.bHit = true;
				Hit.StatusType = ESpatialStatusType::Valid;
				Hit.Revision = Version;
				Hit.bStartPenetrating = Result.Depth > 0.0;
				Hit.Depth = static_cast<float>(Result.Depth);
				Hit.Fraction = static_cast<float>(Result.Time);
				Hit.ExactFraction = Result.Time;
				Hit.Normal = Result.Normal.ToFloat();
				Hit.Point = Result.Point.ToFloat();
				Hit.Id = S.Id;
				Hit.Part = S.Part;
				Hit.bTrigger = S.bTrigger;
				if (Out != nullptr)
				{
					Out->push_back(Hit);
				}
				if (!Best.bHit || Earlier(Hit, Best))
				{
					Best = Hit;
					if (Out == nullptr)
					{
						Limit = Result.Time;
					}
				}
				if (bAny)
				{
					return true;
				}
			}
			return false;
		};
		Visit(Visit, 0, Path.Entry(Nodes.front().Bounds));
		return Best;
	}

	std::uint64_t Version = 0;
	std::vector<FSpatialShape> Items;
	std::vector<std::size_t> Refs;
	std::vector<std::size_t> Leaves;
	std::vector<FNode> Nodes;
};

} // namespace Maho::Simulation
