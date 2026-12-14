/// @file
/// @brief CPU-only geometry contracts, including an independent exhaustive reference.
#include "TestFramework.h"

#include <GameWorld/SimulationSpatial.h>
#include <Core/Memory/Memory.h>

#include <chrono>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;

bool Near(float A, float B) { return std::abs(A - B) < 0.00001f; }

void CheckBoxes(Test::FCaseContext& Context)
{
	FSpatialIndex Index;
	FSpatialQuery Ray;
	Ray.Start = { -10, 0, 0 };
	Ray.End = { 10, 0, 0 };
	MAHO_TEST_CHECK(Context, Index.Sweep(Ray).StatusType == ESpatialStatusType::Unavailable);
	MAHO_TEST_REQUIRE(Context, Index.Build({}, 1));
	MAHO_TEST_CHECK(Context, Index.Sweep(Ray).bValid && !Index.Sweep(Ray).bHit);
	const auto Thin = FSpatialShape::Box({0,1}, {0,-1,-1}, {0.001f,1,1});
	const auto Other = FSpatialShape::Box({0,2}, {0,-1,-1}, {0.1f,1,1});
	auto Trigger = FSpatialShape::Box({0,3}, {-2,-1,-1}, {-1.999f,1,1});
	Trigger.bTrigger = true;
	const std::array Shapes{ Other, Trigger, Thin };
	MAHO_TEST_REQUIRE(Context, Index.Build(Shapes, 2));
	MAHO_TEST_CHECK(Context, !Index.Build(Shapes, 2));
	MAHO_TEST_CHECK(Context, !Index.Build(std::array{ Thin, Thin }, 3));
	MAHO_TEST_CHECK(Context, Index.Revision() == 2);
	const auto Hit = Index.Sweep(Ray);
	MAHO_TEST_CHECK(Context, Hit.bHit && Hit.Id == Thin.Id && Hit.Revision == 2);
	MAHO_TEST_CHECK(Context, Hit.Fraction == 0.5f && Hit.Normal.X == -1.0f && Hit.Point.X == 0.0f);
	Ray.Ignore = Thin.Id;
	MAHO_TEST_CHECK(Context, Index.Sweep(Ray).Id == Other.Id);
	Ray.Ignore = {};
	Ray.bIncludeTriggers = true;
	std::vector<FSpatialHit> Hits;
	MAHO_TEST_REQUIRE(Context, Index.All(Ray, Hits) && Hits.size() == 3);
	MAHO_TEST_CHECK(Context, Hits[0].bTrigger && Hits[0].Id == Trigger.Id && Near(Hits[0].Fraction, 0.4f));
	MAHO_TEST_CHECK(Context, Hits[1].Id == Thin.Id && Hits[2].Id == Other.Id);
	Ray.RequiredRevision = 3;
	MAHO_TEST_CHECK(Context, Index.Sweep(Ray).StatusType == ESpatialStatusType::Expired);
	MAHO_TEST_CHECK(Context, !Index.All(Ray, Hits) && Hits.empty());
	Ray.RequiredRevision = 0;
	Ray.Radius = -1;
	MAHO_TEST_CHECK(Context, Index.Sweep(Ray).StatusType == ESpatialStatusType::InvalidRequest);
	Ray.Radius = 0;
	Ray.Start.X = std::numeric_limits<float>::quiet_NaN();
	MAHO_TEST_CHECK(Context, !Index.Any(Ray).bValid);

	const auto Unit = FSpatialShape::Box({0,4}, {0,0,0}, {1,1,1});
	MAHO_TEST_REQUIRE(Context, Index.Build(std::array{ Unit }, 3));
	FSpatialQuery Q;
	Q.Start = { -1, 0.5f, -0.4f };
	Q.End = { -0.4f, 0.5f, -0.4f };
	Q.Radius = 0.5f;
	// The ray crosses the inflated slabs, but the centre misses the rounded corner.
	MAHO_TEST_CHECK(Context, !Index.Sweep(Q).bHit);
	Q.End.X = 1;
	const auto Corner = Index.Sweep(Q);
	MAHO_TEST_CHECK(Context, Corner.bHit && Near(Corner.Fraction, 0.35f));
	MAHO_TEST_CHECK(Context, Near(Corner.Normal.X, -0.6f) && Near(Corner.Normal.Z, -0.8f));
	Q.Start = Q.End = {0.25f,0.5f,0.5f};
	const auto Inside = Index.Sweep(Q);
	MAHO_TEST_REQUIRE(Context, Inside.bHit && Inside.bStartPenetrating);
	MAHO_TEST_CHECK(Context, Inside.Depth == 0.75f && Inside.Normal.X == -1.0f);
	Q.Start += Inside.Normal * Inside.Depth;
	Q.End = Q.Start;
	MAHO_TEST_CHECK(Context, Index.Sweep(Q).bHit && !Index.Sweep(Q).bStartPenetrating);
	Q.End.Z += 1.0f;
	MAHO_TEST_CHECK(Context, !Index.Sweep(Q).bHit);
	Q.End.X -= 1.0f;
	MAHO_TEST_CHECK(Context, !Index.Sweep(Q).bHit);
	Q.End.X += 2.0f;
	MAHO_TEST_CHECK(Context, Index.Sweep(Q).bHit && Index.Sweep(Q).Fraction == 0.0f);

	Q = {};
	MAHO_TEST_CHECK(Context, Index.Rectangle({1.5f,1.5f,0.5f}, {1,0,0}, {0,1,0}, Q).bHit);
	// Rotated diamond: its AABB overlaps, but the bottom-left boundary misses the corner.
	MAHO_TEST_CHECK(Context, !Index.Rectangle({1.75f,1.75f,0.5f}, {0.5f,0.5f,0}, {-0.5f,0.5f,0}, Q).bHit);
	MAHO_TEST_CHECK(Context, !Index.Rectangle({}, {}, {}, Q).bValid);
}

void CheckBoundary(Test::FCaseContext& Context)
{
	FSpatialIndex Index;
	const auto Unit = FSpatialShape::Box({0,1}, {0,0,0}, {1,1,1});
	MAHO_TEST_REQUIRE(Context, Index.Build(std::array{ Unit }));
	FSpatialQuery Q;
	Q.Start = {0,0,0.5f};
	Q.End = {0.5f,0.5f,0.5f};
	const auto Inward = Index.Sweep(Q);
	MAHO_TEST_REQUIRE(Context, Inward.bHit && !Inward.bStartPenetrating && Inward.Fraction == 0);
	MAHO_TEST_CHECK(Context, Inward.Normal.LengthSq() == 1 && Inward.Normal.Dot(Q.End - Q.Start) < 0);
	Q.End.Y = -0.5f;
	MAHO_TEST_CHECK(Context, !Index.Sweep(Q).bHit);
	Q.End = Q.Start;
	Q.Radius = 0.25f;
	const auto Edge = Index.Sweep(Q);
	MAHO_TEST_REQUIRE(Context, Edge.bStartPenetrating && Edge.Depth == Q.Radius && Edge.Normal.LengthSq() == 1);
	Q.Start += Edge.Normal * Edge.Depth;
	Q.End = Q.Start;
	const auto Rest = Index.Sweep(Q);
	MAHO_TEST_CHECK(Context, Rest.bHit && !Rest.bStartPenetrating && Rest.Normal.LengthSq() == 1);

	// Both entry times round to float 0.5. The closest shape has the greater ID.
	const auto Nearer = FSpatialShape::Box({0,2}, {0,-1,-1}, {1,1,1});
	auto Farther = Nearer;
	Farther.Id = Unit.Id;
	Farther.A.X = 0.0000001f;
	MAHO_TEST_REQUIRE(Context, Index.Build(std::array{ Farther, Nearer }, 2));
	Q = {};
	Q.Start = {-10,0,0};
	Q.End = {10,0,0};
	std::vector<FSpatialHit> Hits;
	MAHO_TEST_REQUIRE(Context, Index.All(Q, Hits) && Hits.size() == 2);
	MAHO_TEST_CHECK(Context, Hits[0].Fraction == Hits[1].Fraction && Hits[0].ExactFraction < Hits[1].ExactFraction);
	MAHO_TEST_CHECK(Context, Index.Sweep(Q).Id == Nearer.Id && Hits.front().Id == Nearer.Id);
	const auto Floor = FSpatialShape::Box({0,1}, {-5,-1,-5}, {5,0,5});
	MAHO_TEST_REQUIRE(Context, Index.Build(std::array{ Floor, Nearer }, 3));
	Q.Start = Q.End = {-0.25f,0.5f,0};
	Q.Radius = 0.5f;
	MAHO_TEST_CHECK(Context, Index.Sweep(Q).Id == Floor.Id);
	Q.bPenetratingOnly = true;
	const auto Recovery = Index.Sweep(Q);
	MAHO_TEST_CHECK(Context, Recovery.Id == Nearer.Id && Recovery.bStartPenetrating && Recovery.Depth == 0.25f);
	Q.Start += Recovery.Normal * Recovery.Depth;
	Q.End = Q.Start;
	MAHO_TEST_CHECK(Context, !Index.Sweep(Q).bHit);
}

void CheckTriangles(Test::FCaseContext& Context)
{
	const auto Slope = FSpatialShape::Triangle({0,1}, {-4,-4,-4}, {4,4,-4}, {0,0,4});
	FSpatialIndex Index;
	MAHO_TEST_CHECK(Context, !Index.Build(std::array{ FSpatialShape::Triangle({0,2}, {}, {}, {}) }));
	MAHO_TEST_REQUIRE(Context, Index.Build(std::array{ Slope }));
	FSpatialQuery Q;
	Q.Start = {0,3,0};
	Q.End = {0,-3,0};
	const auto Ray = Index.Sweep(Q);
	MAHO_TEST_CHECK(Context, Ray.bHit && Near(Ray.Fraction, 0.5f) && Ray.Normal.Y > 0.0f);
	std::swap(Q.Start, Q.End);
	MAHO_TEST_CHECK(Context, Index.Sweep(Q).Normal.Y < 0.0f);
	std::swap(Q.Start, Q.End);
	Q.Radius = 0.5f;
	Q.HalfSegment = 0.5f;
	const auto Capsule = Index.Sweep(Q);
	const float Unit = std::sqrt(0.5f);
	MAHO_TEST_REQUIRE(Context, Capsule.bHit);
	MAHO_TEST_CHECK(Context, Near(Capsule.Fraction, (2.5f - Unit) / 6.0f));
	MAHO_TEST_CHECK(Context, Near(Capsule.Normal.X, -Unit) && Near(Capsule.Normal.Y, Unit));
	MAHO_TEST_CHECK(Context, Near(Capsule.Point.X, Capsule.Point.Y) && Near(Capsule.Point.Y, Unit * 0.5f));
	auto Reverse = Slope;
	std::swap(Reverse.A, Reverse.C);
	MAHO_TEST_REQUIRE(Context, Index.Update(Reverse));
	const auto Reversed = Index.Sweep(Q);
	MAHO_TEST_CHECK(Context, Reversed.bHit && Near(Reversed.Fraction, Capsule.Fraction));
	MAHO_TEST_CHECK(Context, Near(Reversed.Normal.Dot(Capsule.Normal), 1.0f));
	Q.Start = Q.End = {0,0.25f,0};
	const auto Penetration = Index.Sweep(Q);
	MAHO_TEST_CHECK(Context, Penetration.bStartPenetrating && Near(Penetration.Depth, 0.5f + 0.25f * Unit));
	MAHO_TEST_CHECK(Context, Near(Penetration.Normal.LengthSq(), 1.0f));
	Q.Start += Penetration.Normal * (Penetration.Depth + std::numeric_limits<float>::epsilon());
	Q.End = Q.Start;
	MAHO_TEST_CHECK(Context, !Index.Sweep(Q).bStartPenetrating);
	MAHO_TEST_CHECK(Context, Index.Rectangle({}, {1,0,0}, {0,1,0}, Q).bHit);
	MAHO_TEST_CHECK(Context, !Index.Rectangle({3,3,3}, {1,0,0}, {0,1,0}, Q).bHit);

	const auto Wall = FSpatialShape::Triangle({0,2}, {0,-1,-1}, {0,1,-1}, {0,0,1});
	MAHO_TEST_REQUIRE(Context, Index.Build(std::array{ Wall }, 3));
	Q.Start = {-2,1.25f,0};
	Q.End = {2,1.25f,0};
	Q.HalfSegment = 1.0f;
	auto Hit = Index.Sweep(Q);
	MAHO_TEST_CHECK(Context, Hit.bHit && Near(Hit.Fraction, 0.375f) && Near(Hit.Normal.X, -1.0f));
	MAHO_TEST_CHECK(Context, std::abs(Hit.Point.Y) <= 0.5f);
	MAHO_TEST_CHECK(Context, Index.Rectangle({}, {0,0.25f,0}, {0,0,0.25f}, Q).bHit);
}

void CheckIndex(Test::FCaseContext& Context)
{
	std::vector<FSpatialShape> Shapes;
	for (int I = 0; I < 96; ++I)
	{
		const float X = static_cast<float>(I * 5);
		Shapes.push_back(FSpatialShape::Box({ 1, static_cast<std::uint64_t>(I) },
			{X,-1,-1}, {X+1,1,1}));
	}
	FSpatialIndex Index;
	using FClock = std::chrono::steady_clock;
	const auto StartBuild = FClock::now();
	MAHO_TEST_REQUIRE(Context, Index.Build(Shapes));
	const auto EndBuild = FClock::now();
	auto Last = Shapes.back();
	Last.A.X = -2;
	Last.B.X = -1;
	Last.Channels = KVisibilityChannel;
	const auto StartUpdate = FClock::now();
	MAHO_TEST_REQUIRE(Context, Index.Update(Last));
	const auto EndUpdate = FClock::now();
	Shapes.back() = Last;
	MAHO_TEST_CHECK(Context, Index.Revision() == 2);

	FSpatialCounters Counters;
	FSpatialQuery Q;
	Q.Start = {-10,0,0};
	Q.End = {500,0,0};
	Q.Counters = &Counters;
	const auto Before = FMemory::CaptureSnapshot();
	const auto First = Index.Sweep(Q);
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, First.Id == Shapes.front().Id && Counters.NodeVisits > 0);
	MAHO_TEST_CHECK(Context, Counters.ExactTests < Shapes.size() && Counters.ExactTests > 0);
	MAHO_TEST_CHECK(Context, Counters.Candidates > 0 && Counters.Candidates < Shapes.size());
	MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount);
	const auto Nearest = Counters;
	Counters = {};
	MAHO_TEST_REQUIRE(Context, Index.Any(Q).bHit && Counters.ExactTests == 1);
	const auto Any = Counters;
	Counters = {};
	std::vector<FSpatialHit> All;
	MAHO_TEST_REQUIRE(Context, Index.All(Q, All) && All.size() == Shapes.size() - 1);
	MAHO_TEST_CHECK(Context, Counters.ExactTests == All.size() && Counters.Candidates == Shapes.size());
	MAHO_TEST_CHECK(Context, Nearest.NodeVisits < Counters.NodeVisits);
	Context.Report("96 boxes, build ns=" + std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(
		EndBuild - StartBuild).count()) + ", refit ns=" + std::to_string(std::chrono::duration_cast<
		std::chrono::nanoseconds>(EndUpdate - StartUpdate).count()));
	const auto Report = [&](std::string Name, const FSpatialCounters& Values)
	{
		Context.Report(Name + " nodes=" + std::to_string(Values.NodeVisits) + " candidates=" +
			std::to_string(Values.Candidates) + " exact=" + std::to_string(Values.ExactTests));
	};
	Report("any", Any);
	Report("nearest", Nearest);
	Report("all", Counters);

	Q.Channel = KVisibilityChannel;
	MAHO_TEST_CHECK(Context, Index.Sweep(Q).Id == Last.Id);
	std::reverse(Shapes.begin(), Shapes.end());
	FSpatialIndex Reversed;
	MAHO_TEST_REQUIRE(Context, Reversed.Build(Shapes));
	std::vector<FSpatialHit> Hits;
	// Parallel X casts reduce to intersection with one interval per qualifying box.
	// The reference reads every shape directly and never consults the BVH or narrow phase.
	for (int I = -8; I <= 8; ++I)
	{
		Q.Start.Z = Q.End.Z = static_cast<float>(I) * 0.25f;
		Q.Radius = 0.5f;
		const double D = (std::max)(0.0, std::abs(static_cast<double>(Q.Start.Z)) - 1.0);
		const std::size_t Expected = D <= Q.Radius ? Shapes.size() : 0;
		MAHO_TEST_REQUIRE(Context, Index.All(Q, Hits) && Hits.size() == Expected);
		MAHO_TEST_CHECK(Context, Reversed.Any(Q).bHit == (Expected != 0));
		if (Expected == 0)
		{
			continue;
		}
		MAHO_TEST_CHECK(Context, Index.Sweep(Q).Id == Hits.front().Id);
		MAHO_TEST_CHECK(Context, Reversed.Sweep(Q).Id == Hits.front().Id);
		for (const auto& Shape : Shapes)
		{
			const auto It = std::find_if(Hits.begin(), Hits.end(), [&](const auto& Hit) { return Hit.Id == Shape.Id; });
			MAHO_TEST_REQUIRE(Context, It != Hits.end());
			const double Contact = Shape.A.X - std::sqrt(Q.Radius * Q.Radius - D * D);
			MAHO_TEST_CHECK(Context, Near(It->Fraction, static_cast<float>((Contact - Q.Start.X) / 510.0)));
		}
	}
}

void RunSpatial(Test::FCaseContext& Context)
{
	CheckBoxes(Context);
	CheckBoundary(Context);
	CheckTriangles(Context);
	CheckIndex(Context);
}
} // namespace

MAHO_TEST_CASE("Simulation.Spatial", RunSpatial)
