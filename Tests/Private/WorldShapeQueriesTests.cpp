/// @file Shared local geometry, backend contracts, dynamic revisions and a flat oracle.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/SimulationShapeQueries.h>
#include <WorldPartition/WorldSpace.h>

#include <array>
#include <chrono>
#include <format>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;

constexpr FEntityGuid KWorld{ 1, 2 };
constexpr FEntityGuid KOther{ 1, 3 };
constexpr FSpatialMeshKey KMesh{ { 3, 5 }, 1, 11, 2 };

std::vector<FSpatialTriangle> MakeFaces(std::uint32_t Count)
{
	std::vector<FSpatialTriangle> Result;
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		const float X = static_cast<float>(I);
		Result.push_back({ {X,-2,-2}, {X,2,-2}, {X,0,2} });
	}
	return Result;
}

FSpatialInstance MakeInstance(std::uint64_t Id, float Offset)
{
	FSpatialInstance Result;
	Result.Id = { 5, Id };
	Result.Mesh = KMesh;
	Result.Transform.At(3,0) = Offset;
	return Result;
}

void Flatten(FContext& Context, const FSpatialMesh& Mesh, const FSpatialInstance& S,
	std::vector<FSpatialShape>& Out)
{
	for (std::uint32_t I = 0; I < Mesh.Faces.size(); ++I)
	{
		const auto& T = Mesh.Faces[I];
		FVec3d A, B, C;
		MAHO_TEST_REQUIRE(Context, TryAssetPoint({}, S.Transform, T.A, A));
		MAHO_TEST_REQUIRE(Context, TryAssetPoint({}, S.Transform, T.B, B));
		MAHO_TEST_REQUIRE(Context, TryAssetPoint({}, S.Transform, T.C, C));
		auto Flat = FSpatialShape::Triangle(S.Id, A.ToFloat(), B.ToFloat(), C.ToFloat());
		Flat.Part = S.Part * static_cast<std::uint32_t>(Mesh.Faces.size()) + I;
		Flat.Channels = S.Channels;
		Flat.bTrigger = S.bTrigger;
		Out.push_back(Flat);
	}
}

bool Same(const FSpatialHit& A, const FSpatialHit& B, std::size_t FaceCount)
{
	return A.bValid && B.bValid && A.bHit == B.bHit && (!A.bHit ||
		(A.Id == B.Id && A.Part * FaceCount + A.Face == B.Part && A.ExactFraction == B.ExactFraction
			&& A.Depth == B.Depth && A.bTrigger == B.bTrigger && A.bStartPenetrating == B.bStartPenetrating
			&& (A.Point - B.Point).LengthSq() == 0.0f && (A.Normal - B.Normal).LengthSq() == 0.0f));
}

void CheckFlat(FContext& Context)
{
	const auto Faces = MakeFaces(16);
	const std::array Sources{ FSpatialMesh{ KMesh, Faces } };
	std::array Bindings{ MakeInstance(1,0), MakeInstance(1,0), MakeInstance(2,-24), MakeInstance(3,24),
		MakeInstance(4,20), MakeInstance(5,36) };
	Bindings[0].Part = 4;
	Bindings[2].bTrigger = true;
	Bindings[3].Transform = FMat4{ { -2,0,0,0, 0,0,0.5f,0, 0,1,-1,0, 24,0,0,1 } };
	Bindings[4].Channels = KVisibilityChannel;
	const auto Box = FSpatialShape::Box({ 2, 1 }, { 3,-1,-1 }, { 4,1,1 });
	FSpatialIndex Shared, Flat;
	MAHO_TEST_REQUIRE(Context, Shared.BuildScene(KWorld, std::array{ Box }, Sources, Bindings));
	std::vector<FSpatialShape> Expanded{ Box };
	for (const auto& B : Bindings)
	{
		Flatten(Context, Sources[0], B, Expanded);
	}
	MAHO_TEST_REQUIRE(Context, Flat.Build(Expanded));
	std::vector<FSpatialHit> A, B;
	for (int I = -16; I <= 16; ++I)
	{
		for (int Mode = 0; Mode < 6; ++Mode)
		{
			FSpatialQuery Q;
			Q.Start = { -30, I / 8.0f, -0.25f };
			Q.End = { 48, Q.Start.Y, 0.25f };
			Q.Radius = Mode ? 0.5f : 0.0f;
			Q.HalfSegment = Mode >= 2 ? 0.75f : 0.0f;
			Q.bIncludeTriggers = Mode == 1;
			if (Mode == 2)
			{
				std::swap(Q.Start, Q.End);
				Q.Channel = KVisibilityChannel;
			}
			if (Mode == 3)
			{
				Q.Start.X = Q.End.X = 4;
				Q.End = Q.Start;
			}
			if (Mode == 4)
			{
				Q.Ignore = Bindings[0].Id;
				Q.bPenetratingOnly = true;
			}
			if (Mode == 5)
			{
				Q.Start.Y = Q.End.Y = 64;
			}
			MAHO_TEST_REQUIRE(Context, Shared.All(Q, A) && Flat.All(Q, B) && A.size() == B.size());
			for (std::size_t J = 0; J < A.size(); ++J)
			{
				MAHO_TEST_REQUIRE(Context, Same(A[J], B[J], Faces.size()));
			}
			MAHO_TEST_REQUIRE(Context, Same(Shared.Sweep(Q), Flat.Sweep(Q), Faces.size()));
			MAHO_TEST_REQUIRE(Context, Shared.Any(Q).bHit == !B.empty());
			const auto Plane = [&](const FSpatialIndex& Index)
			{
				return Index.Rectangle({ 0, Q.Start.Y, 0 }, {1,0,0}, {0,0.5f,0}, Q);
			};
			MAHO_TEST_REQUIRE(Context, Same(Plane(Shared), Plane(Flat), Faces.size()));
		}
	}
}

void CheckChanges(FContext& Context)
{
	auto Faces = MakeFaces(8);
	const std::array Sources{ FSpatialMesh{ KMesh, Faces } };
	auto A = MakeInstance(1,0);
	auto B = MakeInstance(2,12);
	const std::array Bindings{ A, B };
	FSpatialIndex Index;
	FSpatialQuery Q;
	Q.Start = {-1,0,0};
	Q.End = {40,0,0};
	auto Box = FSpatialShape::Box({1,3}, {9,-1,-1}, {10,1,1});
	const std::array Boxes{ Box };
	MAHO_TEST_REQUIRE(Context, Index.BuildScene(KWorld, Boxes, Sources, Bindings, 5));
	MAHO_TEST_REQUIRE(Context, Index.Sweep(Q).Id == A.Id);
	MAHO_TEST_CHECK(Context, !Index.Update(Box) && !Index.Build({},6));
	MAHO_TEST_CHECK(Context, !Index.BuildScene(KOther, Boxes, Sources, Bindings,6));
	MAHO_TEST_CHECK(Context, !Index.BuildScene(KWorld, Boxes, Sources, std::array{ A,A },6));
	MAHO_TEST_CHECK(Context, !Index.BuildScene(KWorld, Boxes, {}, Bindings,6));
	MAHO_TEST_CHECK(Context, !Index.BuildScene(KWorld, Boxes, std::array{ Sources[0], Sources[0] }, {},6));
	auto Duplicate = A;
	Duplicate.Id = Box.Id;
	MAHO_TEST_CHECK(Context, !Index.BuildScene(KWorld, Boxes, Sources, std::array{ Duplicate },6));
	MAHO_TEST_CHECK(Context, !Index.Publish(KOther,5,6,Boxes,{},{}));
	MAHO_TEST_CHECK(Context, !Index.Publish(KWorld,4,6,Boxes,{},{}));
	MAHO_TEST_CHECK(Context, !Index.Publish(KWorld,5,5,Boxes,{},{}));
	const std::array DropA{ FSpatialKey{A.Id,0} };
	MAHO_TEST_CHECK(Context, !Index.Publish(KWorld,5,6,{},Bindings,DropA));
	MAHO_TEST_CHECK(Context, !Index.Publish(KWorld,5,6,{},std::array{ A,A },{}));
	for (int I = 0; I < 5; ++I)
	{
		auto Invalid = B;
		switch (I)
		{
		case 0: Invalid.Transform.At(0,0) = 0; break;
		case 1: Invalid.Transform.At(1,3) = 1; break;
		case 2: Invalid.Transform.At(3,0) = std::numeric_limits<float>::infinity(); break;
		case 3: Invalid.Transform.At(3,0) = 1.0e25f; break;
		default: ++Invalid.Mesh.Parameters; break;
		}
		MAHO_TEST_CHECK(Context, !Index.Publish(KWorld,5,6,{},std::array{ Invalid },DropA));
	}
	MAHO_TEST_REQUIRE(Context, Index.Revision() == 5 && Index.Sweep(Q).Id == A.Id);
	B.Transform.At(3,0) = 2;
	MAHO_TEST_REQUIRE(Context, Index.Publish(KWorld,5,6,Boxes,std::array{ B },DropA));
	MAHO_TEST_REQUIRE(Context, Index.Sweep(Q).Id == B.Id && Index.Sweep(Q).Point.X == 2);
	MAHO_TEST_CHECK(Context, !Index.Publish(KWorld,6,7,{},{},DropA));
	MAHO_TEST_CHECK(Context, !Index.ReplaceMesh(KWorld,6,7,Sources[0]));
	auto Changed = KMesh;
	++Changed.ContentRevision;
	const auto Old = Faces[0];
	Faces[0] = {};
	MAHO_TEST_CHECK(Context, !Index.ReplaceMesh(KWorld,6,7,{Changed,Faces}));
	Faces[0] = Old;
	for (auto& F : Faces)
	{
		F.A.X += 4; F.B.X += 4; F.C.X += 4;
	}
	MAHO_TEST_REQUIRE(Context, Index.ReplaceMesh(KWorld,6,7,{Changed,Faces}));
	Faces.clear();
	MAHO_TEST_REQUIRE(Context, Index.Sweep(Q).Point.X == 6);
	MAHO_TEST_CHECK(Context, !Index.Publish(KWorld,7,8,{},Bindings,{}));
	A.Mesh = Changed;
	MAHO_TEST_REQUIRE(Context, Index.Publish(KWorld,7,8,{},std::array{ A },{}));
	MAHO_TEST_REQUIRE(Context, Index.Sweep(Q).Point.X == 4);
	Q.RequiredRevision = 7;
	MAHO_TEST_CHECK(Context, Index.Sweep(Q).StatusType == ESpatialStatusType::Expired);
	Q.RequiredRevision = 0;
	const std::array All{ FSpatialKey{A.Id,0}, FSpatialKey{B.Id,0}, FSpatialKey{Box.Id,0} };
	MAHO_TEST_REQUIRE(Context, Index.Publish(KWorld,8,9,{},{},All));
	MAHO_TEST_REQUIRE(Context, Index.GeometryMask() == 0 && Index.Sweep(Q).bValid && !Index.Sweep(Q).bHit);
	MAHO_TEST_REQUIRE(Context, Index.Publish(KWorld,9,10,Boxes,{},{}));
	MAHO_TEST_REQUIRE(Context, Index.GeometryMask() == 1 && Index.Sweep(Q).Id == Box.Id);
}

void CheckBackends(FContext& Context)
{
	const auto Faces = MakeFaces(8);
	const std::array Sources{ FSpatialMesh{ KMesh, Faces } };
	const std::array Bindings{ MakeInstance(1,0), MakeInstance(2,24) };
	FSpatialIndex Index, Other;
	MAHO_TEST_REQUIRE(Context, Index.BuildScene(KWorld, {}, Sources, Bindings));
	MAHO_TEST_REQUIRE(Context, Other.BuildScene(KOther, {}, Sources, Bindings));
	FSpatialBackends Table;
	const auto Cpu = FSpatialBackend::Cpu(1);
	MAHO_TEST_REQUIRE(Context, Table.Register(Cpu));
	MAHO_TEST_CHECK(Context, !Table.Register(Cpu) && !Table.Register({}));
	auto Boxes = FSpatialBackend::Cpu(2);
	Boxes.Geometry = static_cast<std::uint8_t>(ESpatialGeometryType::Box);
	MAHO_TEST_REQUIRE(Context, Table.Register(Boxes));
	// A visibility-only backend may give a stronger answer than its declared minimum precision.
	auto Broad = FSpatialBackend::Cpu(3);
	Broad.Operations = static_cast<std::uint8_t>(ESpatialOperationType::Any);
	Broad.Geometry = static_cast<std::uint8_t>(ESpatialGeometryType::Mesh);
	Broad.PrecisionType = ESpatialPrecisionType::Bounds;
	Broad.Reads = 3;
	Broad.Run = [](const FSpatialIndex& Scene, const FSpatialRequest& Request, std::vector<FSpatialHit>*)
	{
		auto Query = Request.Query;
		Query.Channel = KVisibilityChannel;
		return Scene.Any(Query);
	};
	MAHO_TEST_REQUIRE(Context, Table.Register(Broad));
	using Op = ESpatialOperationType;
	using Precision = ESpatialPrecisionType;
	FSpatialPlan Plan;
	FSpatialRequest R;
	R.Query.Start = {-2,0,0};
	R.Query.End = {48,0,0};
	R.Query.Channel = 0x100u;
	MAHO_TEST_REQUIRE(Context, !Table.Resolve(2, Index, Op::Nearest, Precision::Exact, 1, Plan));
	MAHO_TEST_REQUIRE(Context, !Table.Resolve(3, Index, Op::Any, Precision::Exact, 3, Plan));
	MAHO_TEST_REQUIRE(Context, !Table.Resolve(3, Index, Op::Any, Precision::Bounds, 1, Plan));
	MAHO_TEST_REQUIRE(Context, !Table.Resolve(3, Index, Op::Nearest, Precision::Bounds, 3, Plan));
	MAHO_TEST_REQUIRE(Context, Table.Resolve(3, Index, Op::Any, Precision::Bounds, 3, Plan));
	MAHO_TEST_CHECK(Context, Plan.Execute(Index, R).StatusType == ESpatialStatusType::Unsupported);
	R.OperationType = Op::Any;
	MAHO_TEST_CHECK(Context, Plan.Execute(Index, R).bHit && !Index.Any(R.Query).bHit);
	MAHO_TEST_REQUIRE(Context, !Table.Resolve(0, Index, Op::Nearest, Precision::Exact, 1, Plan));
	MAHO_TEST_CHECK(Context, !Plan.Execute(Index, R).bValid);
	R.Query.Channel = KVisibilityChannel;
	R.Center = {};
	R.HalfAxisU = {1,0,0};
	R.HalfAxisV = {0,1,0};
	std::vector<FSpatialHit> Hits;
	for (const auto Operation : { Op::Nearest, Op::Any, Op::Rectangle, Op::All })
	{
		R.OperationType = Operation;
		MAHO_TEST_REQUIRE(Context, Table.Resolve(1, Index, Operation, Precision::Exact, 1, Plan));
		MAHO_TEST_REQUIRE(Context, Plan.Execute(Index, R, Operation == Op::All ? &Hits : nullptr).bHit);
	}
	MAHO_TEST_CHECK(Context, Hits.size() == 16);
	MAHO_TEST_CHECK(Context, Plan.Execute(Index, R).StatusType == ESpatialStatusType::InvalidRequest);
	MAHO_TEST_CHECK(Context, Plan.Execute(Other, R, &Hits).StatusType == ESpatialStatusType::Expired && Hits.empty());
	MAHO_TEST_REQUIRE(Context, Index.Publish(KWorld,1,2,{},{},{}));
	MAHO_TEST_CHECK(Context, Plan.Execute(Index, R, &Hits).StatusType == ESpatialStatusType::Expired);
	const FSpatialTriangle* First = nullptr;
	std::size_t Count = 0;
	Index.ForEachLoaded([&](const FSpatialShape&) { MAHO_TEST_CHECK(Context, false); },
		[&](const FSpatialInstance& Instance, const FSpatialMesh& Mesh)
		{
			if (!Count++)
			{
				First = Mesh.Faces.data();
			}
			MAHO_TEST_CHECK(Context, Instance.Mesh == KMesh && First == Mesh.Faces.data());
		});
	MAHO_TEST_CHECK(Context, Count == 2);
}

template<class FRun>
void Measure(FContext& Context, std::string_view Path, FRun Run)
{
	using namespace std::chrono;
	constexpr int Batch = 32;
	std::array<std::uint64_t, 100> Ns{};
	for (int I = 0; I < Batch; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Run());
	}
	const auto Before = FMemory::CaptureSnapshot();
	for (auto& Time : Ns)
	{
		bool Valid = true;
		const auto Begin = FClock::now();
		for (int I = 0; I < Batch; ++I)
		{
			Valid &= Run();
		}
		Time = static_cast<std::uint64_t>(duration_cast<nanoseconds>(FClock::now() - Begin).count());
		MAHO_TEST_REQUIRE(Context, Valid);
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, After.TotalAllocCount == Before.TotalAllocCount);
	std::sort(Ns.begin(), Ns.end());
	Context.Report(std::format("shapeQueries path={} batch={} samples={} p50Ns={:.3f} p99Ns={:.3f} allocs={}",
		Path, Batch, Ns.size(), static_cast<double>(Ns[49]) / Batch,
		static_cast<double>(Ns[98]) / Batch, After.TotalAllocCount - Before.TotalAllocCount));
}

template<class FBuild>
void MeasureBuild(FContext& Context, std::string_view Path, FBuild Build)
{
	const auto Before = FMemory::CaptureSnapshot();
	const auto Begin = FClock::now();
	const bool Ok = Build();
	const auto Duration = std::chrono::duration_cast<std::chrono::nanoseconds>(FClock::now() - Begin).count();
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, Ok);
	Context.Report(std::format("shapeBuild path={} ns={} bytes={} allocs={}",
		Path, Duration, After.TotalCurrentBytes - Before.TotalCurrentBytes,
		After.TotalAllocCount - Before.TotalAllocCount));
}

void CheckCost(FContext& Context)
{
	const auto Faces = MakeFaces(64);
	const std::array Sources{ FSpatialMesh{ KMesh, Faces } };
	std::vector<FSpatialInstance> Bindings;
	std::vector<FSpatialShape> Expanded, Boxes;
	for (std::uint32_t I = 0; I < 256; ++I)
	{
		auto& B = Bindings.emplace_back(MakeInstance(I + 1,0));
		const float Y = static_cast<float>(I) * 8;
		B.Transform.At(3,1) = Y;
		Flatten(Context, Sources[0], B, Expanded);
		Boxes.push_back(FSpatialShape::Box(B.Id, {0,Y-1,-1}, {1,Y+1,1}));
	}
	FSpatialIndex Shared, Flat, Simple;
	MeasureBuild(Context, "shared", [&] { return Shared.BuildScene(KWorld, {}, Sources, Bindings); });
	MeasureBuild(Context, "flat", [&] { return Flat.Build(Expanded); });
	MeasureBuild(Context, "boxes", [&] { return Simple.Build(Boxes); });
	if (Context.IsAborted())
	{
		return;
	}
	FSpatialQuery Q;
	Q.Start = {-1,0,0};
	Q.End = {65,0,0};
	FSpatialCounters Counters;
	Q.Counters = &Counters;
	MAHO_TEST_REQUIRE(Context, Shared.Sweep(Q).bHit && Counters.MeshVisits == 1 && Counters.LocalNodeVisits > 0);
	Context.Report(std::format("shapeVisits nodes={} local={} candidates={} exact={}",
		Counters.NodeVisits, Counters.LocalNodeVisits, Counters.Candidates, Counters.ExactTests));
	Q.Counters = nullptr;
	Measure(Context, "boxes", [&] { return Simple.Sweep(Q).bHit; });
	Measure(Context, "flat", [&] { return Flat.Sweep(Q).bHit; });
	Measure(Context, "nearest", [&] { return Shared.Sweep(Q).bHit; });
	Measure(Context, "any", [&] { return Shared.Any(Q).bHit; });
	std::vector<FSpatialHit> Hits;
	Hits.reserve(Faces.size());
	Measure(Context, "all", [&] { return Shared.All(Q, Hits) && Hits.size() == Faces.size(); });
	Measure(Context, "rectangle", [&] { return Shared.Rectangle({}, {1,0,0}, {0,1,0}, Q).bHit; });
	Q.Radius = 0.25f;
	Measure(Context, "sphere", [&] { return Shared.Sweep(Q).bHit; });
	Q.HalfSegment = 0.5f;
	Measure(Context, "capsule", [&] { return Shared.Sweep(Q).bHit; });
	Q.Start = Q.End = {};
	Measure(Context, "overlap", [&] { return Shared.Sweep(Q).bHit; });
	auto& Moved = Bindings.front();
	Measure(Context, "refit", [&]
	{
		Moved.Transform.At(3,0) = 1.0f - Moved.Transform.At(3,0);
		return Shared.Publish(KWorld, Shared.Revision(), Shared.Revision() + 1, {}, { &Moved, 1 }, {});
	});
}

void CheckShapes(FContext& Context)
{
	CheckFlat(Context);
	if (!Context.IsAborted())
	{
		CheckChanges(Context);
	}
	if (!Context.IsAborted())
	{
		CheckBackends(Context);
	}
	if (!Context.IsAborted())
	{
		CheckCost(Context);
	}
}
} // namespace

MAHO_TEST_CASE("World.ShapeQueries", CheckShapes)
