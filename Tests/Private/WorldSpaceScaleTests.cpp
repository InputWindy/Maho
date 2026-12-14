/// @file CPU coordinate costs and diagonal sweep candidates through public partition contracts.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <Runtime/EngineRuntime.h>
#include <WorldPartition/WorldSpace.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <latch>
#include <numeric>
#include <string_view>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
constexpr std::size_t KRows = 4096;
constexpr std::size_t KWarmup = 12;
constexpr std::size_t KSamples = 100;

// The conversion group stores one result per point. The query group stores
// the ordered hits of one sweep. Inspect every result outside the clock.
template <typename T, typename FRun, typename FCheck>
void Measure(FContext& Context, std::string_view Path, std::size_t Rows, std::size_t Candidates,
	std::size_t Hits, FRun Run, FCheck Check)
{
	if (Context.IsAborted())
	{
		return;
	}
	std::vector<T> Output(Candidates);
	std::array<std::uint64_t, KSamples> Times{};
	double Error = 0;
	FMemorySnapshot Before{};
	for (std::size_t Step = 0; Step < KWarmup + KSamples; ++Step)
	{
		if (Step == KWarmup)
		{
			Before = FMemory::CaptureSnapshot();
		}
		const auto Start = FClock::now();
		const bool Ok = Run(Output);
		const auto End = FClock::now();
		MAHO_TEST_REQUIRE_MSG(Context, Ok && Output.size() == Hits && Check(Output, Error), Path);
		if (Step >= KWarmup)
		{
			Times[Step - KWarmup] = static_cast<std::uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count());
		}
	}
	const auto After = FMemory::CaptureSnapshot();
	std::sort(Times.begin(), Times.end());
	const auto Median = Times[KSamples / 2 - 1];
	Context.Report(std::format("spaceScale layout={} path={} rows={} samples={} candidates={} hits={}"
		" batchP50Ns={} batchP99Ns={} meanNs={:.2f} perRowNs={:.4f} maxErrorM={:.12g}"
		" outputBytes={} allocs={} frees={}",
		Rows == KRows ? "mixed" : "diagonal", Path, Rows, KSamples, Candidates, Hits,
		Median, Times[KSamples * 99 / 100 - 1], std::accumulate(Times.begin(), Times.end(), 0.0) / KSamples,
		static_cast<double>(Median) / static_cast<double>(Rows), Error, Output.capacity() * sizeof(T),
		After.TotalAllocCount - Before.TotalAllocCount, After.TotalFreeCount - Before.TotalFreeCount));
}

template <typename T, typename FConvert, typename FValidate>
void Convert(FContext& Context, std::string_view Path, FConvert Apply, FValidate Validate)
{
	Measure<T>(Context, Path, KRows, KRows, KRows, [&](std::vector<T>& Output)
	{
		bool Valid = true;
		for (std::size_t I = 0; I < KRows; ++I)
		{
			Valid &= Apply(I, Output[I]);
		}
		return Valid;
	}, [&](const std::vector<T>& Output, double& Error)
	{
		for (std::size_t I = 0; I < KRows; ++I)
		{
			if (!Validate(I, Output[I], Error))
			{
				return false;
			}
		}
		return true;
	});
}

bool Close(FVec3d A, FVec3d B, double& Error)
{
	const auto D = A - B;
	if (!D.IsFinite())
	{
		return false;
	}
	Error = (std::max)({ Error, std::abs(D.X), std::abs(D.Y), std::abs(D.Z) });
	return Error <= 0.0005;
}

void CheckConversions(FContext& Context)
{
	// All grid and point coordinates are binary fractions. A tick is exactly
	// one double ULP at 10^12 m. At 4096 m a float spans four such ticks.
	constexpr std::int64_t Ticks = 8192;
	constexpr std::int64_t Width = 256 * Ticks;
	constexpr std::array<std::int64_t, 7> Anchors{ 0, 781, -781, 3906250, -3906250, 3906250000, -3906250000 };
	const FWorldGrid3d Grid{ { 0.25, -0.5, 0.75 }, 256.0 };
	std::vector<FWorldOriginState> Origins(KRows);
	std::vector<FVec3d> World(KRows);
	std::vector<FVec3> Relative(KRows);
	std::vector<FWorldCell3d> Cells(KRows);
	std::vector<FVec3> Points(KRows);
	std::vector<FMat4> Transforms(KRows);
	std::vector<FBox3d> Starts(KRows), Ends(KRows);
	const FVec3d Half{ 0.25, 0.5, 0.125 };
	for (std::size_t I = 0; I < KRows; ++I)
	{
		const auto Anchor = Anchors[I % Anchors.size()];
		const auto Base = static_cast<double>(Anchor) * Grid.CellSize;
		auto& Origin = Origins[I].Origin;
		Origin = Grid.Origin + FVec3d{ Base, -Base, Base };
		// Include exact cell faces, both relative limits, and a half-ULP tie.
		const auto J = static_cast<std::int64_t>(I);
		const auto X = J % 8 == 0 ? (J % 65) * Width : (J * 912931) % (64 * Width);
		const auto Y = J % 8 == 1 ? 48 * Width + 2 : (J * 456461) % (64 * Width);
		const auto Z = (J * 752077) % (64 * Width);
		const FVec3d Delta{ static_cast<double>(X - 32 * Width) / Ticks,
			static_cast<double>(Y - 32 * Width) / Ticks, static_cast<double>(Z - 32 * Width) / Ticks };
		World[I] = Origin + Delta;
		Relative[I] = Delta.ToFloat();
		Cells[I] = { Anchor + X / Width - 32, -Anchor + Y / Width - 32, Anchor + Z / Width - 32 };
		Points[I] = { static_cast<float>(X % 512 - 256) / 8, static_cast<float>(Y % 512 - 256) / 8,
			static_cast<float>(Z % 512 - 256) / 8 };
		// Quarter turn around Z with nonuniform scale and per-instance translation.
		Transforms[I] = FMat4{ { 0, 2, 0, 0, -4, 0, 0, 0, 0, 0, 0.5f, 0, static_cast<float>(I), -3, 7, 1 } };
		Starts[I] = { Origin - Half, Origin + Half };
		Ends[I] = { World[I] - Half, World[I] + Half };
	}

	const auto CheckRelative = [&](std::size_t I, FVec3 Out, double& Error)
	{
		const auto& R = Relative[I];
		return Out.X == R.X && Out.Y == R.Y && Out.Z == R.Z
			&& Close(Origins[I].ToAbsoluteDouble(Out), World[I], Error);
	};
	const auto CheckAbsolute = [&](std::size_t I, FVec3d Out, double& Error)
	{
		return Out == Origins[I].Origin + FVec3d::FromFloat(Relative[I]) && Close(Out, World[I], Error);
	};
	Convert<FVec3>(Context, "rawRelative", [&](std::size_t I, FVec3& R)
	{
		R = Origins[I].ToRelativeFloat(World[I]);
		return true;
	}, CheckRelative);
	Convert<FVec3>(Context, "relative", [&](std::size_t I, FVec3& R)
	{
		return TryWorldRelative(Origins[I], World[I], R);
	}, CheckRelative);
	Convert<FVec3d>(Context, "rawAbsolute", [&](std::size_t I, FVec3d& P)
	{
		P = Origins[I].ToAbsoluteDouble(Relative[I]);
		return true;
	}, CheckAbsolute);
	Convert<FVec3d>(Context, "absolute", [&](std::size_t I, FVec3d& P)
	{
		return TryWorldAbsolute(Origins[I], Relative[I], P);
	}, CheckAbsolute);

	using FXY = std::array<std::int64_t, 2>;
	Convert<FXY>(Context, "legacyXY", [&](std::size_t I, FXY& Pair)
	{
		Pair = { QuantizePartitionAxis(World[I].X, Grid.CellSize, Grid.Origin.X),
			QuantizePartitionAxis(World[I].Y, Grid.CellSize, Grid.Origin.Y) };
		return true;
	}, [&](std::size_t I, FXY Pair, double&) { return Pair[0] == Cells[I].X && Pair[1] == Cells[I].Y; });
	Convert<FWorldCell3d>(Context, "cell", [&](std::size_t I, FWorldCell3d& Cell)
	{
		return TryWorldCell(Grid, World[I], Cell);
	}, [&](std::size_t I, const FWorldCell3d& Cell, double&) { return Cell == Cells[I]; });
	Convert<FBox3d>(Context, "bounds", [&](std::size_t I, FBox3d& Box)
	{
		return TryWorldCellBounds(Grid, Cells[I], Box);
	}, [&](std::size_t I, const FBox3d& Box, double&)
	{
		const auto& C = Cells[I];
		const auto Lower = Grid.Origin + FVec3d{ static_cast<double>(C.X), static_cast<double>(C.Y),
			static_cast<double>(C.Z) } * Grid.CellSize;
		return Box.Min == Lower && Box.Max == Lower + FVec3d{ 256, 256, 256 };
	});

	Convert<FVec3d>(Context, "asset", [&](std::size_t I, FVec3d& P)
	{
		return TryAssetPoint(Origins[I].Origin, Transforms[I], Points[I], P);
	}, [&](std::size_t I, FVec3d P, double&)
	{
		const auto& V = Points[I];
		return P == Origins[I].Origin + FVec3d{ static_cast<double>(I) - 4 * V.Y, -3 + 2 * V.X, 7 + 0.5 * V.Z };
	});
	Convert<FBox3d>(Context, "sweep", [&](std::size_t I, FBox3d& Box)
	{
		return TrySweptBounds(Starts[I], Ends[I], Box);
	}, [&](std::size_t I, const FBox3d& Box, double&)
	{
		const auto& A = Starts[I];
		const auto& B = Ends[I];
		const auto Tight = [](double X, double Y, double V) { return V == X || V == Y; };
		return Box.Contains(A.Min) && Box.Contains(A.Max) && Box.Contains(B.Min) && Box.Contains(B.Max)
			&& Tight(A.Min.X, B.Min.X, Box.Min.X) && Tight(A.Min.Y, B.Min.Y, Box.Min.Y)
			&& Tight(A.Min.Z, B.Min.Z, Box.Min.Z) && Tight(A.Max.X, B.Max.X, Box.Max.X)
			&& Tight(A.Max.Y, B.Max.Y, Box.Max.Y) && Tight(A.Max.Z, B.Max.Z, Box.Max.Z);
	});
}

void CheckSweepQuery(FContext& Context, IWorldPartitionService& World)
{
	FGridDesc Grid;
	Grid.Name = "diagonal";
	Grid.CellSize = 1;
	MAHO_TEST_REQUIRE(Context, World.RegisterGrid(Grid));
	std::vector<FCellKey> All;
	std::vector<FCellKey> Diagonal;
	for (int Y = -8; Y < 8; ++Y)
	{
		for (int X = -8; X < 8; ++X)
		{
			FCellDescriptor Cell;
			Cell.Key = { 0, 0, X, Y };
			Cell.Bounds = { { X + 0.25, Y + 0.25, -0.25 }, { X + 0.75, Y + 0.75, 0.25 } };
			MAHO_TEST_REQUIRE(Context, World.RegisterCell(Cell));
			All.push_back(Cell.Key);
			if (X == Y)
			{
				Diagonal.push_back(Cell.Key);
			}
		}
	}
	// Along x = y, the sum of moving and fixed half-widths is 3/8
	// on each axis. Adjacent off-diagonal boxes miss by a positive gap.
	const FBox3d Start{ { -8.625, -8.625, -0.125 }, { -8.375, -8.375, 0.125 } };
	const FBox3d End{ { 8.375, 8.375, -0.125 }, { 8.625, 8.625, 0.125 } };
	Measure<FCellKey>(Context, "envelope", 1, All.size(), All.size(), [&](auto& Output)
	{
		FBox3d Bounds;
		if (!TrySweptBounds(Start, End, Bounds))
		{
			return false;
		}
		World.QueryIntersectingCells(Bounds, Output);
		return true;
	}, [&](const auto& Output, double&) { return Output == All; });
	Measure<FCellKey>(Context, "swept", 1, All.size(), Diagonal.size(), [&](auto& Output)
	{
		return QuerySweptCells(World, Start, End, Output);
	}, [&](const auto& Output, double&) { return Output == Diagonal; });
}

void CheckSpaceScale(FContext& Context)
{
	std::latch Ready(1);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "WorldPartition" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, Pool);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &Ready });
	Ready.wait();
	auto* World = GetWorldPartitionService();
	MAHO_TEST_REQUIRE(Context, World);
	CheckConversions(Context);
	if (!Context.IsAborted())
	{
		CheckSweepQuery(Context, *World);
	}
}
} // namespace

MAHO_TEST_CASE("World.SpaceScale", CheckSpaceScale)
