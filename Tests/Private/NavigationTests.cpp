/// @file Directed route oracle, publication boundaries and confirmed movement.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/Navigation.h>

#include <array>
#include <chrono>
#include <string>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = ENavigationStatus;
using M = ENavigationFollowStatus;
using Edge = FNavigationEdge;

void CheckSearch(FContext& C)
{
	const std::array Points{ FVec3{}, FVec3{ 2, 0, 0 }, FVec3{ 0, 2, 0 }, FVec3{ 2, 2, 0 } };
	std::array Edges{ Edge{ 0, 3, 6 }, Edge{ 0, 2, 1 }, Edge{ 2, 3, 1 }, Edge{ 1, 3, 1 },
		Edge{ 1, 0, 0 }, Edge{ 0, 1, 1 }, Edge{ 0, 1, 2 } };
	FNavigationGraph Graph;
	FNavigationPath Path;
	FNavigationSearch Search;
	const std::array Expected{ 0u, 1u, 3u };
	for (std::uint64_t Version : { 1u, 2u })
	{
		MAHO_TEST_REQUIRE(C, Graph.Build(Points, Edges, Version));
		const FNavigationRequest Q{ Version, 7, 0, 3 };
		auto R = Search.Find(Graph, Q, 4, Path);
		MAHO_TEST_REQUIRE(C, R.Status == E::Found && R.Cost == 2 && R.Expanded == 4 && R.Examined == 7);
		MAHO_TEST_CHECK(C, std::ranges::equal(Path.Nodes(), Expected));
		MAHO_TEST_CHECK(C, Search.Find(Graph, Q, 3, Path).Status == E::BudgetExceeded);
		R = Search.Find(Graph, Q, 4, Path, 2);
		MAHO_TEST_CHECK(C, R.Status == E::BudgetExceeded && R.Examined == 2 && R.Expanded == 1);
		MAHO_TEST_CHECK(C, Search.Find(Graph, { Version, 8, 3, 0 }, 4, Path).Status == E::Unreachable);
		MAHO_TEST_CHECK(C, Search.Find(Graph, { Version, 9, 0, 4 }, 4, Path).Status == E::InvalidInput);
		MAHO_TEST_CHECK(C, Search.Find(Graph, { Version - 1, 10, 0, 0 }, 4, Path).Status == E::Stale);
		MAHO_TEST_CHECK(C, std::ranges::equal(Path.Nodes(), Expected));
		std::reverse(Edges.begin(), Edges.end());
	}
	MAHO_TEST_CHECK(C, !Graph.Build(Points, Edges, 2));
	MAHO_TEST_CHECK(C, !Graph.Build(Points, std::array{ Edge{ 0, 4, 0 } }, 3));
	constexpr auto Limit = (std::numeric_limits<std::uint32_t>::max)();
	MAHO_TEST_REQUIRE(C, Graph.Build(Points, std::array{ Edge{ 0, 1, Limit }, Edge{ 1, 2, Limit } }, 3));
	const auto R = Search.Find(Graph, { 3, 1, 0, 2 }, 3, Path);
	MAHO_TEST_CHECK(C, R.Status == E::Found && R.Cost == 2ull * Limit);
}

void CheckFollower(FContext& C)
{
	FNavigationGraph Graph, Other;
	FNavigationPath Path;
	FNavigationSearch Search;
	FNavigationFollower AI;
	auto Points = std::array{ FVec3{}, FVec3{ 2, 0, 0 }, FVec3{ 2, 3, 4 } };
	const std::array Edges{ Edge{ 0, 1, 1 }, Edge{ 1, 2, 1 } };
	const FNavigationRequest Q{ 1, 5, 0, 2 };
	MAHO_TEST_REQUIRE(C, Graph.Build(Points, Edges, 1) && Other.Build(Points, Edges, 1));
	MAHO_TEST_REQUIRE(C, Search.Find(Graph, Q, 3, Path).Status == E::Found);
	MAHO_TEST_CHECK(C, AI.Update(Other, Path, Q, {}, 2, 0, false).Status == M::Stale);
	MAHO_TEST_CHECK(C, AI.Update(Graph, Path, { 1, 6, 0, 2 }, {}, 1, 0, false).Status == M::Stale);
	auto Move = AI.Update(Graph, Path, Q, {}, 3, 0, false);
	MAHO_TEST_CHECK(C, Move.Status == M::Moving && Move.Delta.X == 2);
	const FVec3 Actual{ 0.5f, 0, 0 };
	Move = AI.Update(Graph, Path, Q, Actual, 3, 0, false);
	MAHO_TEST_CHECK(C, Move.Status == M::Moving && Move.Delta.X == 1.5f);
	MAHO_TEST_CHECK(C, AI.Update(Graph, Path, Q, Actual, 3, 0, true).Status == M::Replan);
	MAHO_TEST_CHECK(C, AI.Update(Graph, Path, Q, Actual, 3, 0, false).Status == M::Replan);

	const auto Old = Graph;
	const auto OldPath = Path;
	Points[0] = Actual;
	MAHO_TEST_REQUIRE(C, Graph.Build(Points, Edges, 2));
	MAHO_TEST_CHECK(C, AI.Update(Graph, Path, Q, Actual, 3, 0, false).Status == M::Stale);
	const FNavigationRequest New{ 2, 6, 0, 2 };
	MAHO_TEST_REQUIRE(C, Search.Find(Graph, New, 3, Path).Status == E::Found);
	Move = AI.Update(Graph, Path, New, Actual, 1, 0, false);
	MAHO_TEST_CHECK(C, Move.Status == M::Moving && Move.Delta.X == 1);
	MAHO_TEST_CHECK(C, AI.Update(Old, OldPath, Q, Actual, 3, 0, false).Status == M::Stale);
	MAHO_TEST_CHECK(C, AI.Update(Graph, Path, New, Actual, -1, 0, false).Status == M::InvalidInput);
	Move = AI.Update(Graph, Path, New, Points[1], 2.5f, 0, false);
	MAHO_TEST_CHECK(C, Move.Status == M::Moving && Move.Delta.Y == 1.5f && Move.Delta.Z == 2);
	Move = AI.Update(Graph, Path, New, { 2, 3, 3.75f }, 2, 0.25f, false);
	MAHO_TEST_CHECK(C, Move.Status == M::Arrived && Move.Delta.Length() == 0);

	Points[0].X = (std::numeric_limits<float>::infinity)();
	MAHO_TEST_CHECK(C, !Graph.Build(Points, Edges, 3) && Graph.Revision() == 2);
	Points[0].X = 1e12f;
	MAHO_TEST_REQUIRE(C, Graph.Build(Points, Edges, 3));
	const FNavigationRequest Far{ 3, 7, 0, 1 };
	MAHO_TEST_REQUIRE(C, Search.Find(Graph, Far, 3, Path).Status == E::Found);
	MAHO_TEST_CHECK(C, AI.Update(Graph, Path, Far, Points[0], 1, 0, false).Status == M::PrecisionLoss);
	constexpr float Limit = (std::numeric_limits<float>::max)();
	Points[0].X = 0x1p102f;
	Points[1].X = Limit;
	const FNavigationRequest Boundary{ 4, 8, 0, 1 };
	MAHO_TEST_REQUIRE(C, Graph.Build(Points, Edges, 4));
	MAHO_TEST_REQUIRE(C, Search.Find(Graph, Boundary, 3, Path).Status == E::Found);
	MAHO_TEST_CHECK(C, AI.Update(Graph, Path, Boundary, Points[0], Limit, 0, false).Status == M::PrecisionLoss);
	Points[0] = { 1e12f, 0, 0 };
	Points[1] = { Points[0].X + 65536, 65536, 0 };
	const FNavigationRequest Diagonal{ 5, 9, 0, 1 };
	MAHO_TEST_REQUIRE(C, Graph.Build(Points, Edges, 5));
	MAHO_TEST_REQUIRE(C, Search.Find(Graph, Diagonal, 3, Path).Status == E::Found);
	MAHO_TEST_CHECK(C, AI.Update(Graph, Path, Diagonal, Points[0], 1, 0, false).Status == M::PrecisionLoss);
}

void CheckOracle(FContext& C)
{
	constexpr std::uint32_t N = 32, Inf = 1'000'000;
	std::array<FVec3, N> Points{};
	std::vector<Edge> Edges;
	std::array<std::array<std::uint32_t, N>, N> Cost{};
	for (unsigned I = 0; I < N; ++I)
	{
		for (unsigned J = 0; J < N; ++J)
		{
			const auto Hash = (I * 71 + J * 53 + I * J) % 97;
			Cost[I][J] = I == J ? 0u : Inf;
			if (I != J && Hash < 17)
			{
				Cost[I][J] = Hash;
				Edges.push_back({ I, J, Hash });
			}
		}
	}
	const auto Direct = Cost;
	for (unsigned K = 0; K < N; ++K)
		for (unsigned I = 0; I < N; ++I)
			for (unsigned J = 0; J < N; ++J)
				Cost[I][J] = (std::min)(Cost[I][J], Cost[I][K] + Cost[K][J]);
	FNavigationGraph Graph;
	MAHO_TEST_REQUIRE(C, Graph.Build(Points, Edges, 1));
	FNavigationSearch Search;
	FNavigationPath Path;
	for (unsigned I = 0; I < N; ++I)
	{
		for (unsigned J = 0; J < N; ++J)
		{
			const auto R = Search.Find(Graph, { 1, 1 + I * N + J, I, J }, N, Path);
			if (Cost[I][J] == Inf) { MAHO_TEST_REQUIRE(C, R.Status == E::Unreachable); }
			else
			{
				MAHO_TEST_REQUIRE(C, R.Status == E::Found && R.Cost == Cost[I][J]);
				const auto Route = Path.Nodes();
				MAHO_TEST_REQUIRE(C, !Route.empty() && Route.size() <= N && Route.front() == I && Route.back() == J);
				std::uint64_t Sum = 0;
				std::array<bool, N> Seen{};
				Seen[I] = true;
				for (std::size_t K = 1; K < Route.size(); ++K)
				{
					MAHO_TEST_REQUIRE(C, Route[K] < N && !Seen[Route[K]]);
					Seen[Route[K]] = true;
					MAHO_TEST_REQUIRE(C, Direct[Route[K - 1]][Route[K]] < Inf);
					Sum += Direct[Route[K - 1]][Route[K]];
				}
				MAHO_TEST_CHECK(C, Sum == R.Cost);
			}
		}
	}
	std::array<long long, N> Ns{};
	const auto Before = FMemory::CaptureSnapshot();
	for (unsigned I = 0; I < N; ++I)
	{
		const auto Start = std::chrono::steady_clock::now();
		for (unsigned J = 0; J < N; ++J)
		{
			const auto R = Search.Find(Graph, { 1, 1 + I * N + J, I, J }, N, Path);
			MAHO_TEST_REQUIRE(C, Cost[I][J] == Inf ? R.Status == E::Unreachable
				: R.Status == E::Found && R.Cost == Cost[I][J]);
		}
		Ns[I] = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - Start).count() / N;
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(C, Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
	std::sort(Ns.begin(), Ns.end());
	C.Report("nodes=32 edges=" + std::to_string(Edges.size()) + " ns/query (32 per batch) p50="
		+ std::to_string(Ns[N / 2]) + " max=" + std::to_string(Ns.back()));
}

void Navigation(FContext& C)
{
	CheckSearch(C);
	if (!C.IsAborted()) { CheckFollower(C); }
	if (!C.IsAborted()) { CheckOracle(C); }
}
} // namespace

MAHO_TEST_CASE("World.Navigation", Navigation)
