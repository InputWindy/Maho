/// @file Sparse partition semantics and an independent exhaustive oracle.
#include "TestFramework.h"

#include <WorldPartition/SparsePartition.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using EState = ESparseCellStateType;
using FCells = std::vector<FSparseCell3d>;

constexpr auto KLimit = std::int64_t{ 1 } << 50;
constexpr FBox3d KAll{ { -1e300, -1e300, -1e300 }, { 1e300, 1e300, 1e300 } };

bool Same(const FSparseCell3d& A, const FSparseCell3d& B)
{
	return A.Key == B.Key && A.Bounds.Min == B.Bounds.Min && A.Bounds.Max == B.Bounds.Max
		&& A.bLoaded == B.bLoaded;
}

// Walk the logical interleaved string directly, including all sign bits.
bool MortonLess(const FSparseCell3d& A, const FSparseCell3d& B)
{
	const auto X = A.Key;
	const auto Y = B.Key;
	for (int Bit = 50; Bit >= 0; --Bit)
	{
		const auto Mask = std::int64_t{ 1 } << Bit;
		const auto Level = [&](const FWorldCell3d& Key)
		{
			return (((Key.Z + KLimit) & Mask) ? 4 : 0)
				+ (((Key.Y + KLimit) & Mask) ? 2 : 0) + (((Key.X + KLimit) & Mask) ? 1 : 0);
		};
		if (Level(X) != Level(Y))
		{
			return Level(X) < Level(Y);
		}
	}
	return false;
}

void CheckState(FContext& Context)
{
	const FWorldGrid3d Grid{ { 10, 20, -30 }, 2 };
	FSparsePartition3d Index(Grid);
	FCells Out;
	FSparseQueryStats Stats{};
	const FSparseCell3d A{ { -1, 0, 0 }, { { 7, 12, -30 }, { 9, 21, -20 } }, false };
	const FSparseCell3d B{ { 0, 0, 0 }, { { 20, 2, 0 }, { 22, 3, 2 } }, true };
	MAHO_TEST_REQUIRE(Context, Index.GetRevision() == 0 && Index.Query(KAll, Out, &Stats));
	MAHO_TEST_REQUIRE(Context, Out.empty() && Stats.NodesVisited == 0 && Index.GetCount() == 0);
	MAHO_TEST_REQUIRE(Context, Index.Reserve(2) && !Index.Reserve((std::numeric_limits<std::size_t>::max)()));
	const auto Bytes = Index.GetAllocatedBytes();
	MAHO_TEST_REQUIRE(Context, Index.Register(A) && Index.Register(B) && Index.GetRevision() == 2);
	MAHO_TEST_CHECK(Context, Index.State(A.Key) == EState::Unloaded);
	MAHO_TEST_CHECK(Context, Index.StateAt({ 9.999, 20, -30 }) == EState::Unloaded);
	MAHO_TEST_CHECK(Context, Index.StateAt(Grid.Origin) == EState::Loaded);
	MAHO_TEST_CHECK(Context, Index.StateAt({ 12, 20, -30 }) == EState::Unregistered);
	MAHO_TEST_CHECK(Context, Index.State({ KLimit, 0, 0 }) == EState::Invalid);
	MAHO_TEST_CHECK(Context, Index.StateAt({ 0, std::numeric_limits<double>::infinity(), 0 }) == EState::Invalid);
	MAHO_TEST_REQUIRE(Context, Index.Query({ Grid.Origin, Grid.Origin }, Out) && Out.empty());
	MAHO_TEST_REQUIRE(Context, Index.Query({ A.Bounds.Max, A.Bounds.Max }, Out, &Stats));
	MAHO_TEST_REQUIRE(Context, Out.size() == 1 && Same(Out.front(), A) && Stats.Hits == 1);
	MAHO_TEST_CHECK(Context, Index.SetLoaded(A.Key, true) && Index.SetLoaded(A.Key, true));
	MAHO_TEST_CHECK(Context, Index.GetRevision() == 3 && Index.State(A.Key) == EState::Loaded && !Out.front().bLoaded);
	const FBox3d Invalid{ {}, { 0, -1, 0 } };
	MAHO_TEST_CHECK(Context, !Index.Register(B) && !Index.Update(A.Key, B));
	MAHO_TEST_CHECK(Context, !Index.Register({ { KLimit, 0, 0 }, KAll, true }));
	MAHO_TEST_CHECK(Context, !Index.Update(B.Key, { B.Key, Invalid, false }) && Index.Update(B.Key, B));
	MAHO_TEST_CHECK(Context, !Index.Update(B.Key, { { 0, 0, -KLimit - 1 }, B.Bounds, true }));
	MAHO_TEST_CHECK(Context, !Index.Unregister({ 1, 2, 3 }) && !Index.SetLoaded({ 1, 2, 3 }, true));
	MAHO_TEST_CHECK(Context, Index.GetRevision() == 3 && Index.GetCount() == 2);
	MAHO_TEST_REQUIRE(Context, Index.Find(B.Key) && Same(*Index.Find(B.Key), B));
	MAHO_TEST_CHECK(Context, !Index.Query(Invalid, Out, &Stats) && Out.empty() && !Stats.NodesVisited && !Stats.Hits);
	MAHO_TEST_CHECK(Context, !Index.Sweep(Invalid, KAll, Out, &Stats) && Out.empty() && !Stats.LeavesTested);
	MAHO_TEST_REQUIRE(Context, Index.Unregister(B.Key) && Index.GetRevision() == 4 && !Index.Find(B.Key));
	MAHO_TEST_REQUIRE(Context, Index.Reset() && Index.GetCount() == 0 && Index.GetRevision() == 5);
	MAHO_TEST_CHECK(Context, Index.GetAllocatedBytes() == Bytes && Index.Reset() && Index.GetRevision() == 5);
	FSparsePartition3d Bad({ {}, 0.0 });
	MAHO_TEST_CHECK(Context, !Bad.Register(A) && !Bad.Query(KAll, Out) && Bad.State({}) == EState::Invalid);
}

void CheckDepth(FContext& Context)
{
	// Every possible split bit along one zero-side path. Exercise the full pending stack.
	FSparsePartition3d Index({ {}, 1 });
	const FWorldCell3d Lowest{ -KLimit, -KLimit, -KLimit };
	FCells Reference{ { Lowest, KAll, false } };
	for (int Bit = 0; Bit < 51; ++Bit)
	{
		auto Key = Lowest;
		Key.X += std::int64_t{ 1 } << Bit;
		Reference.push_back({ Key, KAll, true });
		std::swap(Key.X, Key.Y);
		Reference.push_back({ Key, KAll, false });
		std::swap(Key.Y, Key.Z);
		Reference.push_back({ Key, KAll, true });
	}
	for (auto It = Reference.rbegin(); It != Reference.rend(); ++It)
	{
		MAHO_TEST_REQUIRE(Context, Index.Register(*It));
	}
	FSparseQueryStats Stats;
	FCells Out;
	MAHO_TEST_REQUIRE(Context, Index.Query(KAll, Out, &Stats));
	MAHO_TEST_CHECK(Context, Stats.NodesVisited == 307 && Stats.LeavesTested == 154 && Stats.Hits == 154);
	MAHO_TEST_CHECK(Context, std::equal(Out.begin(), Out.end(), Reference.begin(), Reference.end(), Same));
	auto Copy = Index;
	auto Moved = std::move(Copy);
	MAHO_TEST_REQUIRE(Context, Copy.GetCount() == 0 && Copy.Register(Reference.front()));
	for (const auto& Cell : Reference)
	{
		MAHO_TEST_REQUIRE(Context, Moved.Unregister(Cell.Key) && !Moved.Find(Cell.Key));
	}
	MAHO_TEST_CHECK(Context, !Moved.GetCount() && Index.GetCount() == Reference.size());
}

void CheckChurn(FContext& Context)
{
	FSparsePartition3d Index;
	FCells Model;
	FCells Expected;
	FCells Out;
	std::uint32_t Seed = 777;
	const auto Random = [&]() -> int
	{
		Seed = Seed * 1664525u + 1013904223u;
		return static_cast<int>(Seed >> 17);
	};
	const auto Point = [&]()
	{
		return FVec3d{ Random() % 97 - 48.0, Random() % 97 - 48.0, Random() % 97 - 48.0 };
	};
	const auto NextCell = [&](int ID)
	{
		const auto P = Point();
		return FSparseCell3d{ { ID, Random() - 16384, Random() - 16384 },
			{ P, P + FVec3d{ 7, 5, 3 } }, (ID % 2) == 0 };
	};
	for (int Step = 0; Step < 2400; ++Step)
	{
		const auto I = static_cast<std::size_t>(Random()) % (std::max)(Model.size(), std::size_t{ 1 });
		const auto Mode = Step < 193 ? 0 : Random() % 4;
		const auto Before = Index.GetRevision();
		if (Mode == 0 || Model.empty())
		{
			Model.push_back(NextCell(Step));
			MAHO_TEST_REQUIRE(Context, Index.Register(Model.back()));
		}
		else if (Mode == 1)
		{
			MAHO_TEST_REQUIRE(Context, Index.Unregister(Model[I].Key));
			Model[I] = Model.back();
			Model.pop_back();
		}
		else
		{
			auto Next = NextCell(Step);
			const auto Old = Model[I].Key;
			if (Mode == 2)
			{
				Next.Key = Old;
				Next.bLoaded = !Model[I].bLoaded;
			}
			MAHO_TEST_REQUIRE(Context, Index.Update(Old, Next));
			MAHO_TEST_REQUIRE(Context, Mode != 3 || !Index.Find(Old));
			Model[I] = Next;
		}
		MAHO_TEST_REQUIRE(Context, Index.GetRevision() == Before + 1 && Index.GetCount() == Model.size());
		const auto P = Point();
		const auto Region = Step % 79 == 0 ? KAll : FBox3d{ P, P + FVec3d{ 21, 21, 21 } };
		Expected.clear();
		for (const auto& Cell : Model)
		{
			if (Region.Intersects(Cell.Bounds))
			{
				Expected.push_back(Cell);
			}
		}
		std::sort(Expected.begin(), Expected.end(), MortonLess);
		MAHO_TEST_REQUIRE(Context, Index.Query(Region, Out));
		MAHO_TEST_REQUIRE(Context, std::equal(Out.begin(), Out.end(), Expected.begin(), Expected.end(), Same));
		for (const auto& Cell : Expected)
		{
			const auto* Found = Index.Find(Cell.Key);
			MAHO_TEST_REQUIRE(Context, Found && Same(Cell, *Found));
		}
	}
}

void CheckSweep(FContext& Context)
{
	FSparsePartition3d Index;
	// A corner touched only at t = 1/3, an off-diagonal box inside the envelope, and the endpoint.
	const FSparseCell3d A{ { 15, 7, 3 }, { { -1, 0, -1 }, { 0, 1, 1 } }, true };
	const FSparseCell3d B{ { 30, -8, 0 }, { { 0, 2, -1 }, { 1, 3, 1 } }, true };
	const FSparseCell3d C{ { -5, 0, 0 }, { { 4, 4, 0 }, { 4, 4, 1 } }, false };
	MAHO_TEST_REQUIRE(Context, Index.Register(A) && Index.Register(B) && Index.Register(C));
	FCells Out;
	FSparseQueryStats Stats;
	const FBox3d Begin{ { -2, -2, 0 }, { -2, -2, 0 } };
	const FBox3d End{ { 4, 4, 0 }, { 4, 4, 0 } };
	MAHO_TEST_REQUIRE(Context, Index.Query({ Begin.Min, End.Max }, Out) && Out.size() == 3);
	MAHO_TEST_REQUIRE(Context, Index.Sweep(Begin, End, Out, &Stats) && Stats.Hits == 2);
	MAHO_TEST_REQUIRE(Context, Out.size() == 2 && Same(Out.front(), C) && Same(Out.back(), A));
	MAHO_TEST_REQUIRE(Context, Index.Sweep(End, Begin, Out) && Out.size() == 2 && Same(Out.front(), C));
}

void CheckSparse(FContext& Context)
{
	CheckState(Context);
	if (!Context.IsAborted()) CheckDepth(Context);
	if (!Context.IsAborted()) CheckChurn(Context);
	if (!Context.IsAborted()) CheckSweep(Context);
}
} // namespace

MAHO_TEST_CASE("World.SparsePartition", CheckSparse)
