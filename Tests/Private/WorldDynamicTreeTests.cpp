/// @file Mutable broad phase against an independent flat set, including degenerate distributions.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/SimulationDynamicTree.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <numeric>
#include <random>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FTree = SpatialDetail::FDynamicSpatialTree;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
constexpr FBox3d KHidden{ { 1, 0, 0 }, {} };

FBox3d Cell(double X, double Y = 0, double Z = 0)
{
	return { { X, Y, Z }, { X + 1, Y + 1, Z + 1 } };
}

// An AVL tree of edge height h requires at least Fibonacci(h+2) leaves.
bool HeightFits(const FTree& Tree)
{
	if (Tree.Size() < 2) { return Tree.Height() == 0; }
	std::size_t A = 1, B = 2;
	for (std::size_t H = 1; H < Tree.Height() && B <= Tree.Size(); ++H)
	{
		const auto Sum = A + B;
		A = B;
		B = Sum;
	}
	return Tree.Height() > 0 && B <= Tree.Size();
}

void CheckTraversal(FContext& Context)
{
	FTree Tree;
	MAHO_TEST_REQUIRE(Context, Tree.Reserve(0) && Tree.Reserve(3));
	const auto Near = Tree.Insert(1, Cell(4));
	const auto Far = Tree.Insert(2, Cell(8));
	MAHO_TEST_REQUIRE(Context, !Tree.Reserve((std::numeric_limits<std::size_t>::max)()));
	const SpatialDetail::FSegment Ray{ { 10, 0, 0 }, { -10, 0, 0 }, {} };
	const auto Enter = [&](const FBox3d& B) { return Ray.Entry(B); };
	FSpatialCounters Counters;
	double Limit = 1;
	std::size_t Visits = 0;
	const auto Clip = [&](std::size_t Ref)
	{
		++Visits;
		Limit = 0.1;
		return Ref != 2;
	};
	MAHO_TEST_REQUIRE(Context, !Tree.Visit(Limit, &Counters, Enter, Clip));
	MAHO_TEST_REQUIRE(Context, Visits == 1 && Counters.NodeVisits == 2 && !Counters.Candidates
		&& !Counters.ExactTests && !Counters.LocalNodeVisits);
	Tree.Refit(Near, Cell(8));
	Tree.SetRef(Near, 2);
	MAHO_TEST_REQUIRE(Context, !Tree.Visit(Limit, &Counters, Enter, Clip));
	MAHO_TEST_REQUIRE(Context, Visits == 3 && Counters.NodeVisits == 5);
	MAHO_TEST_REQUIRE(Context, Tree.Visit(Limit, &Counters, Enter, [](std::size_t) { return true; })
		&& Counters.NodeVisits == 7);
	Tree.Refit(Near, KHidden);
	Tree.Refit(Far, KHidden);
	MAHO_TEST_REQUIRE(Context, !Tree.Visit(Limit, &Counters, Enter, Clip) && Visits == 3 && Counters.NodeVisits == 7);
	MAHO_TEST_REQUIRE(Context, !Tree.Visit(std::numeric_limits<double>::infinity(), &Counters, Enter, Clip)
		&& Visits == 3 && Counters.NodeVisits == 7);
	Tree.Refit(Near, Cell(8));
	Tree.Remove(Far);
	MAHO_TEST_REQUIRE(Context, !Tree.Visit(Limit, nullptr, Enter, Clip) && Visits == 4);
	Tree.Remove(Near);
	MAHO_TEST_REQUIRE(Context, Tree.Size() == 0 && !Tree.Visit(Limit, nullptr, Enter, Clip) && Visits == 4);
	const auto NewLeaf = Tree.Insert(99, Cell(8));
	MAHO_TEST_REQUIRE(Context, NewLeaf == Near && Tree.Visit(Limit, nullptr, Enter,
		[](std::size_t Ref) { return Ref == 99; }));

	// Finite endpoints can overflow naive centre and distance calculations.
	constexpr auto Max = (std::numeric_limits<double>::max)();
	constexpr FBox3d Extreme{ { Max, 0, Max }, { Max, 0, Max } };
	const auto Low = Tree.Insert(17, { { -Max, 0, -Max }, { -Max, 0, -Max } });
	const auto High = Tree.Insert(19, Extreme);
	const auto AtHigh = [&](const FBox3d& B) { return B.Intersects(Extreme) ? 0.0 : 1.0; };
	MAHO_TEST_REQUIRE(Context, Tree.Visit(0.0, nullptr, AtHigh, [](std::size_t Ref) { return Ref == 19; }));
	Tree.Remove(High);
	Tree.Refit(Low, Extreme);
	MAHO_TEST_REQUIRE(Context, Tree.Visit(0.0, nullptr, AtHigh, [](std::size_t Ref) { return Ref == 17; }));
}

void CheckWholeTree(FContext& Context)
{
	FTree Tree;
	MAHO_TEST_REQUIRE(Context, Tree.Reserve(5));
	std::array<unsigned, 5> Reads{};
	const auto Projected = [&](std::size_t Ref) noexcept
	{
		++Reads[Ref];
		return Ref == 2 ? KHidden : Cell(-4.0 * double(Ref), 7, 9);
	};
	Tree.RefitAll(Projected);
	MAHO_TEST_CHECK(Context, std::ranges::count(Reads, 0u) == 5);
	const auto First = Tree.Insert(0, Cell(0));
	Tree.RefitAll(Projected);
	const auto Hit = [&](double X, std::size_t Target)
	{
		const auto Enter = [X](const FBox3d& B) { return B.Intersects(Cell(X, 7, 9)) ? 0.0 : 1.0; };
		return Tree.Visit(0.0, nullptr, Enter, [Target](std::size_t Ref) { return Target == Ref; });
	};
	MAHO_TEST_REQUIRE(Context, Reads[0] == 1 && Hit(0, 0));
	const auto Hole = Tree.Insert(1, Cell(4));
	const auto Hidden = Tree.Insert(2, Cell(8));
	const auto Last = Tree.Insert(3, Cell(12));
	Tree.Remove(Hole);
	Tree.SetRef(Last, 4);
	const auto Height = Tree.Height();
	Reads.fill(0);
	const auto Before = FMemory::CaptureSnapshot();
	Tree.RefitAll(Projected);
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
	constexpr std::array<unsigned, 5> Expected{ 1, 0, 1, 0, 1 };
	MAHO_TEST_REQUIRE(Context, Reads == Expected && Tree.Height() == Height && Tree.Size() == 3);
	MAHO_TEST_CHECK(Context, Hit(0, 0) && Hit(-16, 4) && !Hit(-8, 2) && !Hit(-4, 1));
	Tree.Refit(Hidden, Cell(48, 7, 9));
	MAHO_TEST_REQUIRE(Context, Hit(48, 2) && Tree.Insert(1, Cell(8, 7, 9)) == Hole && Hit(8, 1));
	for (const auto Leaf : { First, Hole, Hidden, Last }) { Tree.Remove(Leaf); }
	MAHO_TEST_CHECK(Context, !Tree.Size());
}

void CheckPermutations(FContext& Context)
{
	// Exercise every combination of insertion order and removal order at five leaves.
	std::array<std::size_t, 5> Add{ 0, 1, 2, 3, 4 }, Drop = Add, Handles{};
	FTree Tree;
	MAHO_TEST_REQUIRE(Context, Tree.Reserve(Add.size()));
	do
	{
		do
		{
			unsigned Live = 0;
			for (const auto I : Add)
			{
				Handles[I] = Tree.Insert(I, Cell(double(I) * 3));
				Live |= 1u << I;
			}
			for (const auto I : Drop)
			{
				unsigned Seen = 0;
				const bool Invalid = Tree.Visit(0.0, nullptr, [](const FBox3d&) { return 0.0; },
					[&](std::size_t Ref)
					{
						if (Ref >= Handles.size() || (Seen & (1u << Ref))) { return true; }
						Seen |= 1u << Ref;
						return false;
					});
				MAHO_TEST_REQUIRE(Context, !Invalid && Seen == Live && HeightFits(Tree));
				Tree.Remove(Handles[I]);
				Live &= ~(1u << I);
			}
			MAHO_TEST_REQUIRE(Context, Tree.Size() == 0);
		} while (std::next_permutation(Drop.begin(), Drop.end()));
	} while (std::next_permutation(Add.begin(), Add.end()));
}

void CheckFlat(FContext& Context)
{
	constexpr std::size_t KRows = 521;
	std::array<FBox3d, KRows> Boxes{};
	std::array<std::size_t, KRows> Handles{}, Refs{};
	std::mt19937 Random(17);
	const auto Coord = [&] { return double(Random() % 113) - 56; };
	const auto Next = [&]
	{
		const double X = Coord(), Y = Coord(), Z = Coord();
		return Cell(X, Y, Z);
	};
	std::iota(Refs.begin(), Refs.end(), std::size_t{});
	std::generate(Boxes.begin(), Boxes.end(), Next);
	Boxes.back() = KHidden;
	const auto Get = [&](std::size_t I) { return Boxes[I]; };
	const auto Set = [&](std::size_t I, std::size_t Leaf) { Handles[I] = Leaf; };
	FTree Tree;
	MAHO_TEST_REQUIRE(Context, Tree.Build({}, Get, Set) && Tree.Build(Refs, Get, Set));
	MAHO_TEST_REQUIRE(Context, !Tree.Build(Refs, Get, Set) && Tree.Size() == KRows && Tree.Height() == 10);
	MAHO_TEST_REQUIRE(Context, Tree.Reserve(32 * KRows));
	for (int Step = 0; Step < 4096; ++Step)
	{
		const auto I = Random() % KRows;
		switch (Step % 5)
		{
		case 0:
			Tree.Remove(Handles[I]);
			Handles[I] = Tree.Insert(I, Boxes[I] = Next());
			break;
		case 1:
		{
			const auto J = Random() % KRows;
			std::swap(Handles[I], Handles[J]);
			std::swap(Boxes[I], Boxes[J]);
			Tree.SetRef(Handles[I], I);
			Tree.SetRef(Handles[J], J);
			break;
		}
		case 2: Tree.Refit(Handles[I], Boxes[I] = KHidden); break;
		case 3: Tree.Refit(Handles[I], Boxes[I] = Next()); break;
		case 4:
			if (Boxes[I].IsValid())
			{
				Boxes[I].Min.Z -= 0.5;
				Tree.Refit(Handles[I], Boxes[I]);
			}
			break;
		}
		FBox3d Query = Next();
		Query.Encapsulate(Next());
		if (Boxes[I].IsValid() && Step % 3 == 0) { Query = { Boxes[I].Max, Boxes[I].Max }; }
		std::array<bool, KRows> Seen{};
		const bool Invalid = Tree.Visit(0.0, nullptr,
			[&](const FBox3d& B) { return B.Intersects(Query) ? 0.0 : 1.0; },
			[&](std::size_t Ref)
			{
				if (Ref >= KRows || Seen[Ref]) { return true; }
				Seen[Ref] = true;
				return false;
			});
		MAHO_TEST_REQUIRE(Context, !Invalid && Tree.Size() == KRows && HeightFits(Tree));
		for (std::size_t J = 0; J < KRows; ++J)
		{
			const auto& B = Boxes[J];
			const bool Hit = B.IsValid() && B.Min.X <= Query.Max.X && B.Max.X >= Query.Min.X
				&& B.Min.Y <= Query.Max.Y && B.Max.Y >= Query.Min.Y
				&& B.Min.Z <= Query.Max.Z && B.Max.Z >= Query.Min.Z;
			MAHO_TEST_REQUIRE(Context, Hit == Seen[J]);
		}
	}
}

void CheckScale(FContext& Context, bool Overlap)
{
	constexpr std::size_t KCount = 100000;
	std::vector<std::size_t> Handles(KCount);
	FTree Tree;
	const auto BoxAt = [&](std::size_t I) { return Cell(Overlap ? 0 : double(I) * 2); };
	MAHO_TEST_REQUIRE(Context, Tree.Reserve(KCount));
	const auto Before = FMemory::CaptureSnapshot();
	const auto Start = FClock::now();
	for (std::size_t I = 0; I < KCount; ++I)
	{
		Handles[I] = Tree.Insert(I, BoxAt(I));
	}
	const auto Built = FClock::now();
	const auto Height = Tree.Height();
	MAHO_TEST_REQUIRE(Context, Tree.Size() == KCount && HeightFits(Tree));
	const auto Focus = BoxAt(KCount / 2);
	FSpatialCounters Counts;
	std::size_t Hits = 0;
	const auto Query = [&]
	{
		return Tree.Visit(0.0, &Counts, [&](const FBox3d& B) { return B.Intersects(Focus) ? 0.0 : 1.0; },
			[&](std::size_t Ref) { ++Hits; return !Overlap && Ref != KCount / 2; });
	};
	MAHO_TEST_REQUIRE(Context, !Query() && Hits == (Overlap ? KCount : 1));
	MAHO_TEST_REQUIRE(Context, Overlap ? Counts.NodeVisits == 2 * KCount - 1 : Counts.NodeVisits <= Height + 1);
	const auto FirstVisits = Counts.NodeVisits;

	// Remove every other leaf, fill the holes in reverse order and change the spatial
	// placement twice. All operations, including complete drain, must reuse reserved pages.
	const auto Changed = FClock::now();
	for (std::size_t I = 0; I < KCount; I += 2) { Tree.Remove(Handles[I]); }
	MAHO_TEST_REQUIRE(Context, Tree.Size() == KCount / 2 && HeightFits(Tree));
	for (std::size_t I = KCount; I; I -= 2) { Handles[I - 2] = Tree.Insert(I - 2, BoxAt(I - 2)); }
	for (std::size_t I = 0; I < KCount; I += 100)
	{
		Tree.Refit(Handles[I], Cell(-10));
		Tree.Refit(Handles[I], BoxAt(I));
	}
	const auto Updated = FClock::now();
	const auto NewHeight = Tree.Height();
	MAHO_TEST_REQUIRE(Context, Tree.Size() == KCount && HeightFits(Tree));
	Counts = {};
	Hits = 0;
	MAHO_TEST_REQUIRE(Context, !Query() && Hits == (Overlap ? KCount : 1));
	MAHO_TEST_REQUIRE(Context, Overlap ? Counts.NodeVisits == 2 * KCount - 1 : Counts.NodeVisits <= NewHeight + 1);
	for (const auto Leaf : Handles) { Tree.Remove(Leaf); }
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, !Tree.Size() && !Tree.Height());
	MAHO_TEST_REQUIRE(Context, After.TotalAllocCount == Before.TotalAllocCount && After.TotalFreeCount == Before.TotalFreeCount);
	Context.Report(std::format("dynamicTree overlap={} leaves={} height={} visits={} insertUs={} "
		"changedHeight={} changedVisits={} changeUs={} reservedBytes={} allocs={}",
		Overlap, KCount, Height, FirstVisits, std::chrono::duration_cast<std::chrono::microseconds>(Built - Start).count(),
		NewHeight, Counts.NodeVisits, std::chrono::duration_cast<std::chrono::microseconds>(Updated - Changed).count(),
		Tree.ReservedBytes(), After.TotalAllocCount - Before.TotalAllocCount));
}

void CheckRelocation(FContext& Context, std::size_t KCount, bool Gradual)
{
	std::vector<std::size_t> Handles(KCount), Destination(KCount);
	std::iota(Destination.begin(), Destination.end(), std::size_t{});
	std::mt19937 Random(47);
	std::shuffle(Destination.begin(), Destination.end(), Random);
	FTree Tree;
	MAHO_TEST_REQUIRE(Context, Tree.Reserve(KCount));
	for (std::size_t I = 0; I < KCount; ++I) { Handles[I] = Tree.Insert(I, Cell(double(I) * 3)); }
	for (std::size_t I = 0; I < KCount; ++I)
	{
		const double Target = double(Destination[I]) * 3;
		if (Gradual)
		{
			const double Step = I < Destination[I] ? 1.0 : -1.0;
			for (double X = double(I) * 3; X != Target; X += Step) { Tree.Refit(Handles[I], Cell(X + Step)); }
		}
		else { Tree.Refit(Handles[I], Cell(Target)); }
	}
	std::uint64_t Total = 0, MaxVisits = 0;
	for (std::size_t I = 0; I < KCount; ++I)
	{
		const auto Q = Cell(double(I) * 3);
		FSpatialCounters Counts;
		std::size_t Hits = 0;
		const bool Invalid = Tree.Visit(0.0, &Counts, [&](const FBox3d& B) { return B.Intersects(Q) ? 0.0 : 1.0; },
			[&](std::size_t Ref) { ++Hits; return Ref >= KCount || Destination[Ref] != I; });
		MAHO_TEST_REQUIRE(Context, !Invalid && Hits == 1);
		Total += Counts.NodeVisits;
		MaxVisits = (std::max)(MaxVisits, Counts.NodeVisits);
	}
	Context.Report(std::format("dynamicRelocation leaves={} gradual={} height={} averageVisits={:.2f} maxVisits={}",
		KCount, Gradual, Tree.Height(), double(Total) / KCount, MaxVisits));
	MAHO_TEST_REQUIRE(Context, HeightFits(Tree));
	// A workload regression guard for these separated cells. Overlapping leaves
	// have no such query bound, as CheckScale verifies independently.
	MAHO_TEST_REQUIRE(Context, Total < KCount * Tree.Height() * Tree.Height());
}

// Match World.SceneProxyScale's dense collision lane. Time only the tree,
// with two bindings on each of ten movers crossing the static plane.
void CheckSparse(FContext& Context)
{
	constexpr std::size_t KRows = 100000, KActive = 10, KSamples = 100;
	std::vector<FBox3d> Boxes;
	std::array<std::size_t, 2 * KActive> Movers{};
	for (std::size_t I = 0; I < KRows; ++I)
	{
		Boxes.push_back(Cell(double(I * 8)));
		if (I % (KRows / KActive) == 0)
		{
			const auto Offset = 2 * (I / (KRows / KActive));
			Movers[Offset] = Boxes.size() - 1;
			Movers[Offset + 1] = Boxes.size();
			Boxes.push_back(Cell(double(I * 8 + 3)));
		}
	}
	std::vector<std::size_t> Refs(Boxes.size()), Handles(Boxes.size());
	std::iota(Refs.begin(), Refs.end(), std::size_t{});
	FTree Tree;
	MAHO_TEST_REQUIRE(Context, Tree.Build(Refs, [&](std::size_t I) { return Boxes[I]; },
		[&](std::size_t Ref, std::size_t Leaf) { Handles[Ref] = Leaf; }));
	std::array<std::int64_t, KSamples> MoveNs{}, QueryNs{};
	std::uint64_t Visits = 0;
	const auto Before = FMemory::CaptureSnapshot();
	for (std::size_t S = 0; S < KSamples + 4; ++S)
	{
		const double Z = S % 2 ? 32.0 : -32.0;
		const FBox3d Slab{ { 0, 0, Z + 1 }, { double(KRows * 8), 1, Z + 1 } };
		FSpatialCounters Counts;
		std::size_t Hits = 0;
		const auto Start = FClock::now();
		for (const auto I : Movers) { Tree.Refit(Handles[I], Cell(Boxes[I].Min.X, 0, Z)); }
		const auto Moved = FClock::now();
		const bool Invalid = Tree.Visit(0.0, &Counts,
			[&](const FBox3d& B) { return B.Intersects(Slab) ? 0.0 : 1.0; },
			[&](std::size_t I) { ++Hits; return std::ranges::find(Movers, I) == Movers.end(); });
		const auto End = FClock::now();
		MAHO_TEST_REQUIRE(Context, !Invalid && Hits == Movers.size() && HeightFits(Tree));
		if (S >= 4)
		{
			MoveNs[S - 4] = std::chrono::duration_cast<std::chrono::nanoseconds>(Moved - Start).count();
			QueryNs[S - 4] = std::chrono::duration_cast<std::chrono::nanoseconds>(End - Moved).count();
			Visits += Counts.NodeVisits;
		}
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, Before.TotalAllocCount == After.TotalAllocCount);
	std::ranges::sort(MoveNs);
	std::ranges::sort(QueryNs);
	Context.Report(std::format("dynamicSparse leaves={} height={} samples={} active={} moveNsP50={} moveNsP99={} "
		"queryNsP50={} queryNsP99={} totalVisits={}", Tree.Size(), Tree.Height(), KSamples, Movers.size(),
		MoveNs[49], MoveNs[98], QueryNs[49], QueryNs[98], Visits));
}

void CheckDynamicTree(FContext& Context)
{
	CheckTraversal(Context);
	if (!Context.IsAborted()) { CheckWholeTree(Context); }
	if (!Context.IsAborted()) { CheckPermutations(Context); }
	if (!Context.IsAborted()) { CheckFlat(Context); }
	if (!Context.IsAborted()) { CheckScale(Context, false); }
	if (!Context.IsAborted()) { CheckScale(Context, true); }
	if (!Context.IsAborted()) { CheckRelocation(Context, 8192, false); }
	if (!Context.IsAborted()) { CheckRelocation(Context, 512, true); }
	if (!Context.IsAborted()) { CheckSparse(Context); }
}
} // namespace

MAHO_TEST_CASE("World.DynamicTree", CheckDynamicTree)
