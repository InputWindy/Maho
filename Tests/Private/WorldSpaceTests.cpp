/// @file Checked space conversions and continuous box queries through the public partition service.
#include "TestFramework.h"

#include <Runtime/EngineRuntime.h>
#include <WorldPartition/IWorldPartition.h>
#include <WorldPartition/WorldSpace.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
constexpr auto KInf = std::numeric_limits<double>::infinity();

bool Near(FVec3d A, FVec3d B)
{
	return std::abs(A.X - B.X) <= 0.0005 && std::abs(A.Y - B.Y) <= 0.0005 && std::abs(A.Z - B.Z) <= 0.0005;
}

void CheckGrid(FContext& Context)
{
	const FWorldGrid3d Grid{ { 123.125, -1000000.25, 10 }, 0.1 };
	FWorldCell3d Cell{};
	FBox3d Box{};
	// The quotient can round to an integer on either side of a stored face.
	for (std::int64_t I = -128; I <= 128; ++I)
	{
		const double Index = static_cast<double>(I);
		const auto Face = [&](double N)
		{
			return FVec3d{ std::fma(N, Grid.CellSize, Grid.Origin.X), std::fma(N, Grid.CellSize, Grid.Origin.Y),
				std::fma(N, Grid.CellSize, Grid.Origin.Z) };
		};
		const auto P = Face(Index);
		const FWorldCell3d Expected{ I, I, I };
		const FWorldCell3d Previous{ I - 1, I - 1, I - 1 };
		MAHO_TEST_REQUIRE(Context, TryWorldCellBounds(Grid, Expected, Box) && Box.Min == P && Box.Max == Face(Index + 1));
		MAHO_TEST_REQUIRE(Context, TryWorldCell(Grid, P, Cell) && Cell == Expected);
		const FVec3d Below{ std::nextafter(P.X, -KInf), std::nextafter(P.Y, -KInf), std::nextafter(P.Z, -KInf) };
		const FVec3d Above{ std::nextafter(P.X, KInf), std::nextafter(P.Y, KInf), std::nextafter(P.Z, KInf) };
		MAHO_TEST_REQUIRE(Context, TryWorldCell(Grid, Below, Cell) && Cell == Previous);
		MAHO_TEST_REQUIRE(Context, TryWorldCell(Grid, Above, Cell) && Cell == Expected);
	}
	constexpr auto Limit = std::int64_t{ 1 } << 50;
	const FWorldGrid3d Unit{ {}, 1 };
	const FWorldCell3d Edge{ -Limit, 0, Limit - 1 };
	constexpr double End = static_cast<double>(Limit);
	MAHO_TEST_REQUIRE(Context, TryWorldCell(Unit, { -End, 0, End - 0.5 }, Cell) && Cell == Edge);
	MAHO_TEST_REQUIRE(Context, TryWorldCellBounds(Unit, Edge, Box) && Box.Min.X == -End && Box.Max.Z == End);
	for (const auto& P : { FVec3d{ End, 0, 0 }, FVec3d{ 0, 0, -End - 1 }, FVec3d{ 0, KInf, 0 } })
	{
		MAHO_TEST_CHECK(Context, !TryWorldCell(Unit, P, Cell) && Cell == Edge);
	}
	const auto Saved = Box;
	MAHO_TEST_CHECK(Context, !TryWorldCellBounds(Unit, { 0, Limit, 0 }, Box)
		&& Box.Min == Saved.Min && Box.Max == Saved.Max);
	for (const auto& Invalid : { FWorldGrid3d{ {}, 0 }, FWorldGrid3d{ {}, -1 }, FWorldGrid3d{ {}, KInf },
		FWorldGrid3d{ { 0, KInf, 0 }, 1 }, FWorldGrid3d{ { 0, 0, 1e20 }, 1 } })
	{
		MAHO_TEST_CHECK(Context, !TryWorldCell(Invalid, Invalid.Origin, Cell) && Cell == Edge);
		MAHO_TEST_CHECK(Context, !TryWorldCellBounds(Invalid, {}, Box) && Box.Min == Saved.Min && Box.Max == Saved.Max);
	}
}

void CheckTransforms(FContext& Context)
{
	FWorldOriginState State;
	State.Origin = { 1e12, -1e12, 2e11 };
	const FVec3d Point = State.Origin + FVec3d{ 8192, -8192, 5123.123456 };
	FVec3 Local{};
	FVec3d Back{};
	MAHO_TEST_REQUIRE(Context, TryWorldRelative(State, Point, Local) && Local.X == 8192 && Local.Y == -8192);
	MAHO_TEST_REQUIRE(Context, TryWorldAbsolute(State, Local, Back) && Near(Point, Back));
	const auto Saved = FVec3d::FromFloat(Local);
	const auto Original = Back;
	MAHO_TEST_CHECK(Context, !TryWorldRelative(State, { Point.X, Point.Y, KInf }, Local)
		&& FVec3d::FromFloat(Local) == Saved);
	MAHO_TEST_CHECK(Context, !TryWorldRelative(State, { std::nextafter(Point.X, KInf), Point.Y, Point.Z }, Local)
		&& FVec3d::FromFloat(Local) == Saved);
	MAHO_TEST_CHECK(Context, !TryWorldAbsolute(State, { 0, -8193, 0 }, Back) && Back == Original);
	State.Origin = { 1e20, 0, 0 };
	MAHO_TEST_CHECK(Context, !TryWorldAbsolute(State, { 1, 0, 0 }, Back) && Back == Original);
	State.Origin.Y = std::numeric_limits<double>::quiet_NaN();
	MAHO_TEST_CHECK(Context, !TryWorldRelative(State, Point, Local) && FVec3d::FromFloat(Local) == Saved);
	MAHO_TEST_CHECK(Context, !TryWorldAbsolute(State, {}, Back) && Back == Original);

	// A quarter turn about Z follows a nonuniform reflection and precedes translation.
	const FTransform Transform{ { 0.125f, -1, 2 }, { 0, 0, 1.57079632679f }, { -2, 3, 0.5f } };
	const FVec3 Input{ 1, 2, 3 };
	auto Matrix = Transform.ToMatrix();
	const auto Expected = Point + FVec3d{ -5.875, -3, 3.5 };
	MAHO_TEST_REQUIRE(Context, TryAssetPoint(Point, Matrix, Input, Back) && Near(Back, Expected));
	const auto Asset = Back;
	Matrix.At(1, 3) = 0.5f;
	MAHO_TEST_CHECK(Context, !TryAssetPoint(Point, Matrix, Input, Back) && Back == Asset);
	Matrix = FMat4::Identity();
	Matrix.At(3, 1) = std::numeric_limits<float>::infinity();
	MAHO_TEST_CHECK(Context, !TryAssetPoint(Point, Matrix, Input, Back) && Back == Asset);
}

void CheckOrigin(FContext& Context, IWorldPartitionService& World)
{
	World.ConfigureLwc(KWorldPartitionTileSize, 1.0);
	const FVec3d Point{ 29.25, -45.5, 3.375 };
	const auto Before = World.ToRelative(Point);
	auto Reader = World.GetOriginRebaseEventSequence();
	auto SlowReader = Reader;
	World.UpdateWorldOrigin({ -1, 0, 0 }); // Exactly on the threshold.
	World.UpdateWorldOrigin({ 234, 0, 0 }); // Beyond it but snapped to the current origin.
	World.UpdateWorldOrigin({ 256, 0, KInf });
	MAHO_TEST_REQUIRE(Context, World.GetWorldOriginState().RebaseCount == 0 && World.GetOriginRebaseEventCount() == 0);

	const FVec3d Focus{ -1.5, 257, 2 };
	const FVec3d Snapped{ -256, 256, 0 };
	World.UpdateWorldOrigin(Focus);
	World.UpdateWorldOrigin(Focus);
	const auto State = World.GetWorldOriginState();
	MAHO_TEST_REQUIRE(Context, State.Origin == Snapped && State.RebaseCount == 1);
	std::vector<FWorldOriginRebaseEvent> Events;
	MAHO_TEST_REQUIRE(Context, World.ReadOriginRebaseEvents(Reader, Events) == 1 && Events.size() == 1);
	const auto Event = Events.front();
	MAHO_TEST_CHECK(Context, Event.Focus == Focus && Event.OldOrigin == FVec3d{} && Event.NewOrigin == Snapped);
	MAHO_TEST_CHECK(Context, Event.Delta == Snapped && Event.RebaseCount == 1 && Event.Sequence == Reader);
	FVec3 Relative{};
	MAHO_TEST_REQUIRE(Context, TryWorldRelative(State, Point, Relative));
	MAHO_TEST_CHECK(Context, FVec3d::FromFloat(Before) - Event.Delta == FVec3d::FromFloat(Relative));
	MAHO_TEST_CHECK(Context, World.ToAbsolute(Relative) == Point);
	MAHO_TEST_CHECK(Context, World.ReadOriginRebaseEvents(Reader, Events) == 0 && Events.empty());
	MAHO_TEST_REQUIRE(Context, World.ReadOriginRebaseEvents(SlowReader, Events) == 1 && SlowReader == Reader);

	for (int I = 1; I <= 65; ++I)
	{
		World.UpdateWorldOrigin({ I * 256.0, 0, 0 });
	}
	MAHO_TEST_REQUIRE(Context, World.ReadOriginRebaseEvents(SlowReader, Events) == 64 && Events.size() == 64);
	for (const auto& E : Events)
	{
		MAHO_TEST_REQUIRE(Context, E.Sequence == Event.Sequence + E.RebaseCount - 1 && E.Delta == E.NewOrigin - E.OldOrigin);
	}
	MAHO_TEST_CHECK(Context, Events.front().RebaseCount == 3 && Events.back().RebaseCount == 66);
	World.Reset();
	MAHO_TEST_CHECK(Context, World.GetOriginRebaseEventSequence() == 0 && World.GetOriginRebaseEventCount() == 0);
	MAHO_TEST_CHECK(Context, World.ReadOriginRebaseEvents(SlowReader, Events) == 0 && Events.empty());
	const auto Previous = SlowReader;
	MAHO_TEST_CHECK(Context, Previous == Event.Sequence + 65);
	constexpr double Max = (std::numeric_limits<double>::max)();
	World.UpdateWorldOrigin({ Max, 0, 0 });
	World.UpdateWorldOrigin({ -Max, 0, 0 }); // The delta would overflow.
	MAHO_TEST_REQUIRE(Context, World.ReadOriginRebaseEvents(SlowReader, Events) == 1 && Events.size() == 1);
	MAHO_TEST_CHECK(Context, SlowReader > Previous && Events.front().RebaseCount == 1);
	MAHO_TEST_CHECK(Context, World.GetWorldOriginState().Origin.X == Max && World.GetWorldOriginState().RebaseCount == 1);
	World.Reset();
}

// Every face starts on an integer and moves 0, 1, 2, 4 or 8 units.
// Every contact interval therefore contains some I/8, even a single instant.
bool ReferenceHit(const FBox3d& A, const FBox3d& B, const FBox3d& Fixed)
{
	for (int I = 0; I <= 8; ++I)
	{
		const double T = I / 8.0;
		const FBox3d Current{ A.Min + (B.Min - A.Min) * T, A.Max + (B.Max - A.Max) * T };
		if (Current.Intersects(Fixed))
		{
			return true;
		}
	}
	return false;
}

void CheckSweep(FContext& Context, IWorldPartitionService& World)
{
	FGridDesc Grid;
	Grid.Name = "lattice";
	Grid.CellSize = 1;
	Grid.LevelCount = 2;
	MAHO_TEST_REQUIRE(Context, World.RegisterGrid(Grid));
	const auto Negative = std::nextafter(0.0, -KInf);
	MAHO_TEST_CHECK(Context, QuantizePartitionAxis(Negative, 256, 0) == -1);
	FWorldCell3d Cell{};
	MAHO_TEST_CHECK(Context, TryWorldCell({}, { 0, Negative, -256.5 }, Cell) && Cell.Y == -1 && Cell.Z == -2);
	std::vector<FCellKey> Hits;
	const std::vector<FCellKey> Keys{ {0,0,-1,-3}, {0,1,-1,-2} };
	World.QueryCellsAt({ Negative, -3, 1e12 }, Hits);
	MAHO_TEST_CHECK(Context, Hits == Keys);

	std::vector<FCellDescriptor> Records;
	for (int X = -5; X <= 5; ++X)
	{
		for (int Y = -5; Y <= 5; ++Y)
		{
			const FVec3d P{ static_cast<double>(X), static_cast<double>(Y), static_cast<double>((X - Y + 12) % 5 - 2) };
			FCellDescriptor Desc;
			Desc.Key = {0,0,X,Y};
			Desc.Bounds = { P, P + FVec3d{ 1, 1, 1 } };
			Records.push_back(Desc);
			MAHO_TEST_REQUIRE(Context, World.RegisterCell(Desc));
		}
	}
	Hits.reserve(Records.size());
	const auto Capacity = Hits.capacity();
	const FBox3d A{ {-4,-4,0}, {-4,-4,0} };
	const FBox3d B{ {4,4,0}, {4,4,0} };
	const FBox3d C{ {-4,-4,-2}, {-3,-2,-1} };
	const FBox3d D{ {4,0,0}, {5,6,3} };
	const FBox3d E{ {-4,-4,4}, {-4,-4,4} };
	const FBox3d F{ {-4,-4,-4}, {-4,-4,-4} };
	FBox3d Envelope;
	MAHO_TEST_REQUIRE(Context, TrySweptBounds(D, C, Envelope) && Envelope.Min == C.Min && Envelope.Max == D.Max);
	World.QueryIntersectingCells({ A.Min, B.Max }, Hits);
	const auto Candidates = Hits.size();
	struct FSweep { FBox3d Start, End; };
	const FSweep Sweeps[] = { {A,B}, {B,A}, {C,D}, {D,C}, {E,F}, {F,E}, {B,B}, {E,E} };
	for (const auto& Sweep : Sweeps)
	{
		std::vector<FCellKey> Expected;
		for (const auto& Desc : Records)
		{
			if (ReferenceHit(Sweep.Start, Sweep.End, Desc.Bounds))
			{
				Expected.push_back(Desc.Key);
			}
		}
		std::sort(Expected.begin(), Expected.end());
		MAHO_TEST_REQUIRE(Context, QuerySweptCells(World, Sweep.Start, Sweep.End, Hits));
		MAHO_TEST_CHECK(Context, Hits == Expected && Hits.capacity() == Capacity);
	}
	World.UpdateWorldOrigin({ 1e12, 0, 0 });
	MAHO_TEST_REQUIRE(Context, World.GetWorldOriginState().Origin.X != 0);
	World.QueryCellsAt({ Negative, -3, 0 }, Hits);
	MAHO_TEST_CHECK(Context, Hits == Keys);
	MAHO_TEST_REQUIRE(Context, QuerySweptCells(World, A, B, Hits));
	MAHO_TEST_CHECK(Context, !Hits.empty() && Hits.size() < Candidates);
	for (const auto& Desc : Records)
	{
		const bool Found = std::binary_search(Hits.begin(), Hits.end(), Desc.Key);
		MAHO_TEST_REQUIRE(Context, Found == ReferenceHit(A, B, Desc.Bounds));
	}
	// This corner is touched only at t=1/3, which has no exact binary representation.
	const FBox3d Third{ {-2,-2,0}, {-2,-2,0} };
	MAHO_TEST_REQUIRE(Context, QuerySweptCells(World, Third, B, Hits));
	MAHO_TEST_CHECK(Context, std::binary_search(Hits.begin(), Hits.end(), FCellKey{0,0,-1,0}));

	// Endpoint subtraction overflows. A continuous horizontal path still covers its entire envelope.
	const FVec3d Left{ -1e308, 0, 0 }, Right{ 1e308, 0, 0 };
	MAHO_TEST_REQUIRE(Context, QuerySweptCells(World, { Left, Left }, { Right, Right }, Hits));
	const FBox3d Path{ Left, Right };
	for (const auto& Desc : Records)
	{
		const bool Found = std::binary_search(Hits.begin(), Hits.end(), Desc.Key);
		MAHO_TEST_REQUIRE(Context, Found == Path.Intersects(Desc.Bounds));
	}
	const FBox3d Invalid{ {}, {1,1,-1} };
	const FBox3d Infinite{ {}, {1,KInf,1} };
	MAHO_TEST_CHECK(Context, !TrySweptBounds(Invalid, B, Envelope) && Envelope.Min == C.Min && Envelope.Max == D.Max);
	MAHO_TEST_CHECK(Context, !QuerySweptCells(World, A, Infinite, Hits) && Hits.empty());
	World.Reset();
}

void CheckWorldSpace(FContext& Context)
{
	CheckGrid(Context);
	if (Context.IsAborted())
	{
		return;
	}
	CheckTransforms(Context);
	if (Context.IsAborted())
	{
		return;
	}
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "WorldPartition" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* World = GetWorldPartitionService();
	MAHO_TEST_REQUIRE(Context, World);
	CheckOrigin(Context, *World);
	if (!Context.IsAborted())
	{
		CheckSweep(Context, *World);
	}
}
} // namespace

MAHO_TEST_CASE("World.WorldSpace", CheckWorldSpace)
