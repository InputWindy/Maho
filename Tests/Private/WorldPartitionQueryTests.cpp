/// @file Registered content can extend beyond its home cell. Exercise the public CPU service.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <Runtime/EngineRuntime.h>
#include <WorldPartition/IWorldPartition.h>

#include <algorithm>
#include <array>
#include <latch>
#include <limits>
#include <vector>

namespace
{
using namespace Maho;

FCellDescriptor Cell(FCellKey Key, FBox3d Bounds)
{
	FCellDescriptor Desc;
	Desc.Key = Key;
	Desc.Bounds = Bounds;
	return Desc;
}

void CheckPartitionQuery(Test::FCaseContext& Context)
{
	std::latch WorkerReady(1);
	struct FFixture
	{
		FEngineRuntime Runtime;
		~FFixture() { Runtime.Shutdown(); }
	} Fixture;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "WorldPartition" };
	MAHO_TEST_REQUIRE(Context, Fixture.Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	// The process-wide FMemory counters include worker startup (notably the
	// Windows thread name). Wait for the only worker to enter its task loop
	// before measuring any queries. The latch outlives the runtime.
	auto* Pool = Fixture.Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, Pool && Pool->GetWorkerCount() == 1);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &WorkerReady });
	WorkerReady.wait();

	auto* World = GetWorldPartitionService();
	MAHO_TEST_REQUIRE(Context, World);
	FGridDesc Grid;
	Grid.Name = "primary";
	Grid.CellSize = 1;
	Grid.LevelCount = 3;
	MAHO_TEST_REQUIRE(Context, World->RegisterGrid(Grid));

	std::vector<FCellKey> Hits;
	const auto Cross = Cell({0,0,-3,1}, {{-7,-9,-1}, {6,10,2}});
	const auto Neighbor = Cell({0,0,0,0}, {{0,0,0}, {1,1,1}});
	const auto Far = Cell({0,0,0,3000000}, {{0,3000000,0}, {1,3000001,1}});
	for (const auto& Desc : { Far, Cross, Neighbor })
	{
		MAHO_TEST_REQUIRE(Context, World->RegisterCell(Desc));
	}
	MAHO_TEST_CHECK(Context, !World->RegisterCell(Cross));
	World->QueryIntersectingCells({{6,10,2}, {6,10,2}}, Hits);
	MAHO_TEST_CHECK(Context, Hits == std::vector{ Cross.Key });
	World->QueryIntersectingCells({{-7,-9,-1}, {-7,-9,-1}}, Hits);
	MAHO_TEST_CHECK(Context, Hits == std::vector{ Cross.Key });
	World->QueryIntersectingCells({{1,1,1}, {1,1,1}}, Hits);
	const std::vector Touching{ Neighbor.Key, Cross.Key };
	MAHO_TEST_CHECK(Context, Hits == Touching);
	World->QueryIntersectingCells({{0,0,3}, {0,0,4}}, Hits);
	MAHO_TEST_CHECK(Context, Hits.empty());
	World->QueryIntersectingCells({{-1,-1,-1}, {1,3000001,1}}, Hits);
	const std::vector All{ Neighbor.Key, Cross.Key, Far.Key };
	MAHO_TEST_CHECK(Context, Hits == All);
	World->QueryIntersectingCells({{-1e300,-1e300,-1e300}, {1e300,1e300,1e300}}, Hits);
	MAHO_TEST_CHECK(Context, Hits == All);
	World->QueryCellsAt({-0.5,4,9}, Hits);
	const std::vector<FCellKey> Coords{ {0,0,-1,4}, {0,1,-1,2}, {0,2,-1,1} };
	MAHO_TEST_CHECK(Context, Hits == Coords);
	World->QueryIntersectingCells({{1,1,1}, {0,0,0}}, Hits);
	MAHO_TEST_CHECK(Context, Hits.empty());
	MAHO_TEST_REQUIRE(Context, World->UnregisterCell(Cross.Key));
	World->QueryIntersectingCells({{0,0,0}, {0,0,0}}, Hits);
	MAHO_TEST_CHECK(Context, Hits == std::vector{ Neighbor.Key });
	World->ClearCells();

	// The most extreme valid keys are wider than the coordinate quantizer's domain.
	constexpr auto Low = (std::numeric_limits<std::int64_t>::min)();
	constexpr auto High = (std::numeric_limits<std::int64_t>::max)();
	const FVec3d Point{static_cast<double>(Low), static_cast<double>(High), 0};
	const auto Extreme = Cell({0,0,Low,High}, {Point, Point});
	MAHO_TEST_REQUIRE(Context, World->RegisterCell(Extreme));
	World->QueryIntersectingCells({Point, Point}, Hits);
	MAHO_TEST_CHECK(Context, Hits == std::vector{ Extreme.Key });
	MAHO_TEST_REQUIRE(Context, World->UnregisterCell(Extreme.Key));

	FHlodLayerDesc Layer;
	Layer.Name = "coarse";
	Layer.CellSize = 4;
	MAHO_TEST_REQUIRE(Context, World->RegisterHlodLayer(Layer));
	auto Source = Neighbor;
	Source.HlodLayerIndex = 0;
	MAHO_TEST_REQUIRE(Context, World->RegisterCell(Source));
	const FCellKey Proxy{0,2,0,0};
	MAHO_TEST_REQUIRE(Context, World->GetHlodProxyCellCount() == 1 && World->FindCell(Proxy));
	World->QueryIntersectingCells({{4,4,0}, {4,4,0}}, Hits);
	MAHO_TEST_CHECK(Context, Hits == std::vector{ Proxy });
	Source.Key.CoordX = 1;
	Source.Bounds = {{1,0,0}, {2,1,1}};
	MAHO_TEST_REQUIRE(Context, World->RegisterCell(Source));
	MAHO_TEST_REQUIRE(Context, World->UnregisterCell(Neighbor.Key));
	World->QueryIntersectingCells({{4,4,0}, {4,4,0}}, Hits);
	MAHO_TEST_CHECK(Context, Hits == std::vector{ Proxy });
	MAHO_TEST_REQUIRE(Context, World->UnregisterCell(Source.Key));
	World->QueryIntersectingCells({{0,0,0}, {4,4,0}}, Hits);
	MAHO_TEST_CHECK(Context, Hits.empty() && World->GetCellCount() == 0);

	std::array<FGridDesc,2> Grids{ Grid, Grid };
	Grids[1].Name = "offset";
	Grids[1].CellSize = 2;
	Grids[1].OriginX = -0.5;
	Grids[1].OriginY = 1.25;
	MAHO_TEST_REQUIRE(Context, World->RegisterGrid(Grids[1]));
	std::vector<FCellDescriptor> Records;
	for (std::uint32_t I = 0; I < 192; ++I)
	{
		const auto G = I % 2;
		const int Level = static_cast<int>(I % 3);
		const auto Col = static_cast<int>((I * 11) % 31) - 15;
		const auto Row = static_cast<int>((I * 17) % 29) - 14;
		const double S = Grids[G].CellSize * (1 << Level);
		const double X = Grids[G].OriginX + Col * S, Y = Grids[G].OriginY + Row * S;
		const FBox3d Bounds{{X - I%7, Y - I%9, -2}, {X + S + I%11, Y + S + I%13, 2}};
		Records.push_back(Cell({G,Level,Col,Row}, Bounds));
		MAHO_TEST_REQUIRE(Context, World->RegisterCell(Records.back()));
	}
	std::vector<FCellKey> Expected;
	Hits.reserve(Records.size());
	std::size_t Mismatches = 0;
	for (int I = 0; I < 256; ++I)
	{
		const double X = (I * 17) % 101 - 50, Y = (I * 13) % 91 - 45;
		const FBox3d Q{{X,Y,0}, {X + I%6,Y + I%4,1}};
		Expected.clear();
		for (const auto& Desc : Records)
		{
			if (Desc.Bounds.Intersects(Q))
			{
				Expected.push_back(Desc.Key);
			}
		}
		std::sort(Expected.begin(), Expected.end());
		const auto Before = FMemory::CaptureSnapshot();
		World->QueryIntersectingCells(Q, Hits);
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(Context, Before.TotalAllocCount == After.TotalAllocCount);
		Mismatches += Hits != Expected;
	}
	Context.Report("192 cells, 256 exhaustive comparisons, mismatches=" + std::to_string(Mismatches));
	MAHO_TEST_CHECK(Context, Mismatches == 0);
	World->ClearCells();
	World->QueryIntersectingCells({{-1e300,-1e300,-1e300}, {1e300,1e300,1e300}}, Hits);
	MAHO_TEST_CHECK(Context, Hits.empty());
	World->Reset();

	// Division can overflow at both ends of this query. The interior must remain searchable.
	Grid.CellSize = 1e-300;
	Grid.LevelCount = 1;
	MAHO_TEST_REQUIRE(Context, World->RegisterGrid(Grid));
	const FVec3d Tiny{42.5e-300, -11.5e-300, 0};
	const auto Local = Cell({0,0,42,-12}, {Tiny,Tiny});
	MAHO_TEST_REQUIRE(Context, World->RegisterCell(Local));
	World->QueryIntersectingCells({{-1e300,-1e300,-1}, {1e300,1e300,1}}, Hits);
	MAHO_TEST_CHECK(Context, Hits == std::vector{ Local.Key });
	World->Reset();
	World->QueryIntersectingCells({{-100,-100,-100}, {100,100,100}}, Hits);
	MAHO_TEST_CHECK(Context, Hits.empty());
	World->QueryCellsAt({}, Hits);
	MAHO_TEST_CHECK(Context, Hits.empty());
}
} // namespace

MAHO_TEST_CASE("World.PartitionQuery", CheckPartitionQuery)
