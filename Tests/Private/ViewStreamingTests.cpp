/// Exercise the streaming owner independently of shader scheduling. Source
/// demands stand in for decoded A13 records. The reference GPAG expander
/// supplies A9 results in arbitrary return order. All decisions consume the
/// real stream, its authenticated directories, I/O queue and page budget.
#include "TestFramework.h"
#include "GeometryStreamFixture.h"

#include <GpuScene/ViewStreaming.h>

#include <array>
#include <bit>
#include <set>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::GeometryStreamFixture;
using GeometryGpu::FGeometryResult;
using GeometryGpu::FDemand;

constexpr U64 Device = FFixture::Device;
constexpr U64 Generation = FFixture::Generation;
constexpr U64 Upper = 1ull << 32;

struct FHit
{
	U32 Resource{}, Group{}, Instance{};
	float Priority = 1.0f;
	bool Expanded{};
};
using FViewHits = std::vector<FHit>;

struct FDelivery
{
	FViewStreaming::FBatch Batch;
	FRHIFrameReceipt Receipt;
	FGeometryResult Geometry;
	U64 Scene{}, Texture{};
	std::vector<U32> Ids;
	std::vector<FVertexResult> Views;
};

struct FAdmission
{
	FDemand Request;
	U64 Hits;
	U32 Admitted;
};

struct FSelection
{
	U64 Source{}, Raw{}, Batches{}, Cached{};
	bool Trim{};
	GeometryGpu::FStreamStats Stats;
	std::vector<FAdmission> Groups;

	const FAdmission* Find(U32 Resource,U32 Group) const
	{
		for (const auto& G : Groups)
			if (G.Request.Resource==Resource && G.Request.Group==Group) return &G;
		return nullptr;
	}
};

struct FOwner
{
	std::array<FFixture,3> Data;
	GeometryGpu::FGeometryStream& Stream = Data[0].Stream;
	FViewStreaming Flow{Stream};
	std::string Error;
	U64 Epoch{}, Completed{};
	std::vector<FSelection> Decisions;

	bool Start(U32 Slots,U32 Resources=1)
	{
		std::vector<GeometryGpu::FStreamResource> Registry;
		for (U32 I=0; I<Resources; ++I)
		{
			auto& Item = Data[I];
			if (!Item.Open(I+1)) return false;
			Registry.push_back(Item.R);
		}
		return Stream.Start(Registry,Slots,FFixture::Budget,Device,Error);
	}

	// Generate only the closure records corresponding to this submitted
	// batch. Do not assume the order of distinct merged requests.
	bool Send(FDelivery& F,const std::vector<FViewHits>& Inputs={},bool Reject=false)
	{
		F = {};
		F.Batch = Flow.Next();
		auto& G = F.Geometry;
		G.Snapshot = Upper+Epoch+1;
		G.Valid = 1;
		G.PageLimit = 15;
		G.RequestedGroups = static_cast<U32>(F.Batch.Demands.size());
		std::set<std::pair<U32,U32>> Union;
		for (const auto& D : F.Batch.Demands)
		{
			auto& C = G.Closures.emplace_back();
			C.Demand = D;
			if (D.Resource>=Data.size() || !Data[D.Resource].R.Directory ||
				!GP::RequestPages(*Data[D.Resource].R.Directory,std::span(&D.Group,1),C.Pages)) return false;
			for (const auto P : C.Pages) Union.emplace(D.Resource,P);
		}
		G.RequestedPages = static_cast<U32>(Union.size());
		F.Scene = G.Snapshot+Upper;
		F.Texture = G.Snapshot+2*Upper;
		for (const auto& Hits : Inputs)
		{
			const U32 View = 41+static_cast<U32>(F.Views.size());
			F.Ids.push_back(View);
			auto& Result = F.Views.emplace_back();
			Result.View = View;
			Result.Version = KVertexVersion;
			Result.SceneSnapshot = F.Scene;
			Result.GeometrySnapshot = G.Snapshot;
			Result.TextureSnapshot = F.Texture;
			auto& V = Result.Culling;
			V.Header[27] = KViewVersion;
			V.Header[28] = View;
			V.Header[31] = 128;
			for (const auto& Hit : Hits)
			{
				const U32 Priority = std::bit_cast<U32>(Hit.Priority);
				const FDemand Request{Hit.Resource,Hit.Group,Priority,Generation};
				V.Demands.push_back({Hit.Instance,Upper+3,Hit.Instance,Request,Hit.Expanded?1u:0u,Priority,1});
				++V.Header[10];
				V.Header[12] += Hit.Expanded?1u:0u;
				++V.Header[13];
			}
		}
		if (!Stream.Prepare(Device,Completed,1,Error)) return false;
		if (!Reject)
		{
			++Epoch;
			F.Receipt = {Device,Epoch,static_cast<std::size_t>(Epoch%4)};
		}
		return Stream.Submit(F.Receipt) && Flow.Submit(F.Batch,F.Receipt,G.Snapshot,F.Scene,F.Texture,F.Ids,Error);
	}

	bool Read(const FDelivery& F,bool Trim=false)
	{
		Completed = (std::max)(Completed,F.Receipt.Epoch);
		return Flow.Consume(F.Batch,F.Receipt,Completed,F.Geometry,F.Scene,F.Texture,F.Ids,F.Views,Trim,Error,
			[&](const FViewStreaming::FDecision& D)
			{
				auto& Out = Decisions.emplace_back();
				Out.Source = D.Source;
				Out.Raw = D.Raw;
				Out.Batches = D.Batches;
				Out.Cached = D.Cached;
				Out.Trim = D.Trim;
				Out.Stats = D.Stats;
				if (D.Hits.size()!=D.Closures.size() || D.Admitted.size()!=D.Closures.size()) return;
				for (std::size_t I=0; I<D.Closures.size(); ++I)
					Out.Groups.push_back({D.Closures[I].Demand,D.Hits[I],D.Admitted[I]});
			});
	}
};

FViewHits Requests(U32 Count)
{
	FViewHits Hits;
	for (U32 I=0; I<Count; ++I) Hits.push_back({I/16,I%16,I/16});
	return Hits;
}

void Batches(Test::FCaseContext& Context)
{
	for (U32 Count : {31u,32u,33u,48u})
	{
		FOwner A;
		auto& Flow = A.Flow;
		FDelivery Source, First, Failed, Last;
		const auto Hits = Requests(Count);
		MAHO_TEST_REQUIRE_MSG(Context,A.Start(15,3) && A.Send(Source,{Hits,Hits}) && A.Read(Source),A.Error);
		MAHO_TEST_REQUIRE(Context,A.Decisions.empty() && !Flow.Idle() && A.Stream.Stats().Mapped==3);
		MAHO_TEST_REQUIRE_MSG(Context,A.Send(First),A.Error);
		MAHO_TEST_CHECK(Context,First.Batch.Source==Source.Receipt.Epoch && First.Batch.Index==0 &&
			First.Batch.Demands.size()==(std::min)(Count,32u));
		if (Count>32)
		{
			// No second submission until the rejected final batch has
			// been retried. Return it before the still outstanding first.
			MAHO_TEST_REQUIRE_MSG(Context,A.Send(Failed,{},true) && A.Send(Last),A.Error);
			MAHO_TEST_CHECK(Context,!Failed.Receipt.Epoch && Flow.Stats().Rejected==1 &&
				Failed.Batch.Demands==Last.Batch.Demands && Last.Batch.Source==First.Batch.Source &&
				Last.Batch.Index==1 && Last.Batch.Demands.size()==Count-32);
			MAHO_TEST_REQUIRE_MSG(Context,A.Read(Last),A.Error);
			MAHO_TEST_CHECK(Context,!A.Read(Last) && !Flow.Idle() && Flow.Next().Demands.empty() &&
				!A.Stream.Stats().UniqueDemands && A.Decisions.empty());
		}
		MAHO_TEST_REQUIRE_MSG(Context,A.Read(First),A.Error);
		MAHO_TEST_REQUIRE(Context,Flow.Idle() && A.Decisions.size()==1 && !A.Read(First));
		const auto& D = A.Decisions.front();
		MAHO_TEST_CHECK(Context,D.Source==1 && D.Raw==2*Count && !D.Cached && D.Batches==(Count+31)/32 &&
			!D.Trim && D.Stats.Accepted==Count && !D.Stats.Deferred && D.Groups.size()==Count);
		for (const auto& Hit : Hits)
		{
			const auto* G = D.Find(Hit.Resource,Hit.Group);
			MAHO_TEST_CHECK(Context,G && G->Hits==2 && G->Admitted && G->Request.Generation==Generation);
		}
		if (Count==48) MAHO_TEST_CHECK(Context,D.Stats.SelectedPages==15);
		// Streaming reads must only be enqueued by a later Prepare.
		MAHO_TEST_CHECK(Context,!A.Stream.IO().Requests && !A.Stream.Settled());
	}
}

void Pending(Test::FCaseContext& Context)
{
	FOwner A;
	auto& Flow = A.Flow;
	FDelivery Source, First, Last, Late, Latest;
	MAHO_TEST_REQUIRE_MSG(Context,A.Start(15,3) && A.Send(Source,{Requests(33)}) && A.Read(Source),A.Error);
	// Views can keep changing while the two batches are in flight.
	// Supersede only the pending generation and consume a stale result.
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(First,{Requests(5)}) && A.Send(Last,{Requests(7)}) &&
		A.Send(Late,{Requests(9)}) && A.Read(Last),A.Error);
	MAHO_TEST_REQUIRE(Context,A.Decisions.empty() && Flow.Stats().Latest==Last.Receipt.Epoch);
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(Latest,{Requests(34)}) && A.Read(Latest,true) && A.Read(Late),A.Error);
	MAHO_TEST_CHECK(Context,Flow.Stats().Latest==Latest.Receipt.Epoch && Flow.Stats().Stale==1 &&
		Flow.Stats().Coalesced==1 && A.Decisions.empty());
	MAHO_TEST_REQUIRE_MSG(Context,A.Read(First),A.Error);
	MAHO_TEST_REQUIRE(Context,A.Decisions.size()==1 && A.Decisions[0].Source==Source.Receipt.Epoch &&
		A.Decisions[0].Groups.size()==33 && Flow.Stats().Stale==2);
	FDelivery Patch;
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(Patch),A.Error);
	MAHO_TEST_REQUIRE(Context,Patch.Batch.Source==Latest.Receipt.Epoch && Patch.Batch.Demands.size()==1 &&
		Patch.Batch.Demands[0].Resource==2 && Patch.Batch.Demands[0].Group==1);
	MAHO_TEST_REQUIRE_MSG(Context,A.Read(Patch),A.Error);
	MAHO_TEST_REQUIRE(Context,Flow.Idle() && A.Decisions.size()==2);
	const auto& D = A.Decisions.back();
	MAHO_TEST_CHECK(Context,D.Source==Latest.Receipt.Epoch && D.Trim && D.Cached==33 && D.Batches==1 &&
		D.Raw==34 && D.Groups.size()==34 && D.Stats.Accepted==34);
	for (const auto& G : D.Groups) MAHO_TEST_CHECK(Context,G.Hits==1 && G.Admitted==1);
}

void Supersede(Test::FCaseContext& Context)
{
	FOwner A;
	auto& Flow = A.Flow;
	FDelivery First, Second, Mixed;
	MAHO_TEST_REQUIRE_MSG(Context,A.Start(2) && A.Send(First,{{{0,11,0}}}) &&
		A.Send(Second,{{{0,7,0}}}) && A.Read(First),A.Error);
	const auto Early = Flow.Next();
	MAHO_TEST_REQUIRE(Context,Early.Source==1 && Early.Demands.size()==1 && Early.Demands[0].Group==11);
	// No closure batch was submitted for epoch one. Only epoch two
	// needs expansion, even when epoch three arrives on the same return.
	MAHO_TEST_REQUIRE_MSG(Context,A.Read(Second) &&
		A.Send(Mixed,{{{0,7,0,2.0f}},{{0,7,0,4.0f}}}),A.Error);
	MAHO_TEST_REQUIRE(Context,Mixed.Batch.Source==2 && Mixed.Batch.Demands.size()==1 &&
		Mixed.Batch.Demands[0].Group==7 && Flow.Stats().Coalesced==1 && A.Decisions.empty());
	std::swap(Mixed.Views[0],Mixed.Views[1]);
	MAHO_TEST_REQUIRE_MSG(Context,A.Read(Mixed),A.Error);
	MAHO_TEST_REQUIRE(Context,A.Decisions.size()==2 && Flow.Idle() && Flow.Stats().Batches==1);
	const auto& Before = A.Decisions[0];
	const auto& After = A.Decisions[1];
	const auto* Winner = After.Find(0,7);
	MAHO_TEST_CHECK(Context,Before.Source==2 && Before.Batches==1 && !Before.Cached && Before.Raw==1 &&
		After.Source==3 && !After.Batches && After.Cached==1 && After.Raw==2 &&
		Winner && Winner->Hits==2 && Winner->Request.Priority==std::bit_cast<U32>(4.0f));
	MAHO_TEST_CHECK(Context,A.Stream.Stats().Duplicates==1 && !A.Stream.IO().Requests);
}

void Heat(Test::FCaseContext& Context)
{
	FOwner A;
	auto& Flow = A.Flow;
	FDelivery Frame;
	auto& S = A.Stream;
	FViewHits Tied{{0,7,0},{0,11,0}};
	// Group 11 needs page 1, group 7 needs page 2. The single available
	// fine slot rewards heat, including all distinct views and instances.
	MAHO_TEST_REQUIRE_MSG(Context,A.Start(2) &&
		A.Send(Frame,{Tied,{{0,11,0},{0,11,1}}}) && A.Read(Frame) && A.Send(Frame) && A.Read(Frame),A.Error);
	MAHO_TEST_REQUIRE(Context,A.Decisions.size()==1);
	const auto& D = A.Decisions[0];
	const auto* Hot = D.Find(0,11);
	const auto* Cold = D.Find(0,7);
	MAHO_TEST_CHECK(Context,D.Raw==4 && Hot && Hot->Hits==3 && Hot->Admitted &&
		Cold && Cold->Hits==1 && !Cold->Admitted && D.Stats.SelectedPages==2 &&
		D.Stats.Accepted==1 && D.Stats.Deferred==1 && D.Stats.MinRequiredSlots==3);
	MAHO_TEST_REQUIRE_MSG(Context,A.Data[0].Next(A.Completed) && S.Changes().front().Page==1 &&
		S.Submit({}),A.Error);
	Tied[1].Expanded = true;
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(Frame,{Tied}) && A.Read(Frame),A.Error);
	MAHO_TEST_CHECK(Context,S.Settled() && S.Stats().Mapped==2 && S.IO().Requests==1);
	MAHO_TEST_REQUIRE(Context,A.Decisions.size()==2 && A.Decisions.back().Cached==2 &&
		!A.Decisions.back().Batches && A.Decisions.back().Find(0,11));
	// Only the immediately preceding generation contributes prior heat.
	MAHO_TEST_CHECK(Context,A.Decisions.back().Find(0,11)->Admitted==1);
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(Frame,{Tied}) && A.Read(Frame),A.Error);
	MAHO_TEST_REQUIRE(Context,A.Decisions.size()==3 && A.Decisions.back().Find(0,7));
	MAHO_TEST_CHECK(Context,A.Decisions.back().Find(0,7)->Admitted==1);
	// Maximum propagated priority takes precedence over a warmer group.
	Tied[1].Expanded = false;
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(Frame,{Tied,{{0,7,0},{0,7,1},{0,11,1,2.0f}}}),A.Error);
	// Verify upper level requests with no direct priority are retained.
	auto& V = Frame.Views[1].Culling;
	V.Demands.back().DirectPriority = 0;
	--V.Header[13];
	MAHO_TEST_REQUIRE_MSG(Context,A.Read(Frame),A.Error);
	MAHO_TEST_REQUIRE(Context,A.Decisions.size()==4 && A.Decisions.back().Find(0,11));
	Hot = A.Decisions.back().Find(0,11);
	MAHO_TEST_CHECK(Context,Hot->Admitted && Hot->Hits==2 && Hot->Request.Priority==std::bit_cast<U32>(2.0f));
	MAHO_TEST_CHECK(Context,Flow.Stats().Decisions==4 && Flow.Idle() && S.Stats().PeakReserved==2);
}

void Cancel(Test::FCaseContext& Context)
{
	FOwner A;
	auto& F = A.Data[0];
	auto& Stream = A.Stream;
	FDelivery Frame;
	const FViewHits Request{{0,11,0}};
	MAHO_TEST_REQUIRE_MSG(Context,A.Start(2) && A.Send(Frame,{Request}) && A.Read(Frame) &&
		A.Send(Frame) && A.Read(Frame),A.Error);
	MAHO_TEST_CHECK(Context,A.Decisions.size()==1 && !Stream.Settled() && !Stream.IO().Requests);
	F.Source->Block = true;
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(Frame) && A.Read(Frame),A.Error);
	MAHO_TEST_REQUIRE(Context,Until([&]{return F.Source->Entered.load();}));
	// An update with no view only advances the queue. A completed view
	// with no demands replaces the selection, cancelling the in-flight read.
	MAHO_TEST_CHECK(Context,A.Decisions.size()==1 && !Stream.Stats().Cancelled);
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(Frame,{FViewHits{}}) && A.Read(Frame,true),A.Error);
	MAHO_TEST_CHECK(Context,A.Decisions.size()==2 && A.Decisions.back().Trim && !A.Decisions.back().Raw &&
		A.Decisions.back().Stats.SelectedPages==1 && Stream.Settled() && Stream.Stats().Cancelled==1);
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(Frame,{Request}) && A.Read(Frame),A.Error);
	MAHO_TEST_REQUIRE(Context,A.Flow.Next().Demands.size()==1);
	MAHO_TEST_REQUIRE_MSG(Context,A.Send(Frame) && A.Read(Frame),A.Error);
	MAHO_TEST_REQUIRE(Context,A.Decisions.size()==3 && !Stream.Settled() && F.Next(A.Completed));
	const auto Change = Stream.Changes().front();
	MAHO_TEST_CHECK(Context,Change.Page==1 && Change.Range.Bytes>0 && Change.SlotGeneration==1);
	F.Source->Entered = false;
	MAHO_TEST_REQUIRE(Context,Until([&]{return Stream.IO().Discarded==1;}));
	MAHO_TEST_REQUIRE(Context,Stream.Submit({Device,A.Epoch+1,1}) && Stream.Settled());
	MAHO_TEST_CHECK(Context,Stream.Stats().Mapped==2 && Stream.IO().Requests==2 && Stream.IO().Cancelled==1);
}

void Weights(Test::FCaseContext& Context)
{
	FFixture F;
	auto& S = F.Stream;
	auto& E = F.Error;
	const auto First = F.First();
	const std::array Groups{First,F.Second(),First};
	std::array<U32,3> Accepted{};
	std::array<U64,3> Hits{1,3,3};
	MAHO_TEST_REQUIRE_MSG(Context,F.Open() && F.Start(2),E);
	MAHO_TEST_CHECK(Context,!S.Select(1,Groups,std::span(Hits).first(2),E) &&
		!S.Select(1,Groups,Hits,E,false,std::span(Accepted).first(2)));
	MAHO_TEST_CHECK(Context,!S.Select(1,Groups,std::array<U64,3>{1,0,2},E) &&
		!S.Select(1,Groups,std::array<U64,3>{UINT64_MAX-1,1,1},E) &&
		!S.Select(1,Groups,std::array<U64,3>{1,UINT64_MAX,1},E));
	MAHO_TEST_CHECK(Context,!S.Stats().UniqueDemands && S.Settled());
	MAHO_TEST_REQUIRE_MSG(Context,S.Select(1,Groups,Hits,E,false,Accepted),E);
	const std::array<U32,3> Both{1,0,1};
	MAHO_TEST_CHECK(Context,Accepted==Both && S.Stats().Duplicates==5 && S.Stats().UniqueDemands==2);
	// Exact UINT64_MAX is representable. One additional hit in the previous
	// interval must reject the whole generation without replacing the winner.
	const std::array Only{First};
	MAHO_TEST_CHECK(Context,!S.Select(2,Only,std::array<U64,1>{UINT64_MAX-3},E) &&
		S.Stats().UniqueDemands==2 && S.Stats().Duplicates==5);
	MAHO_TEST_REQUIRE_MSG(Context,S.Select(2,Only,std::array<U64,1>{UINT64_MAX-4},E),E);
	MAHO_TEST_CHECK(Context,S.Stats().Duplicates==UINT64_MAX-5 && S.Stats().Accepted==1);
}

void Reject(Test::FCaseContext& Context)
{
	FOwner A;
	FDelivery Source, Batch;
	const FViewHits Hits{{0,11,0},{0,7,0}};
	MAHO_TEST_REQUIRE_MSG(Context,A.Start(3) && A.Send(Source,{Hits,Hits}),A.Error);
	const auto Invalid = [&](const FDelivery& F)
	{
		return !A.Read(F) && !A.Error.empty() && A.Decisions.empty() && !A.Stream.Stats().UniqueDemands;
	};
	MAHO_TEST_CHECK(Context,!A.Flow.Consume(Source.Batch,Source.Receipt,0,Source.Geometry,Source.Scene,
		Source.Texture,Source.Ids,Source.Views,false,A.Error));
	auto Bad = Source;
	Bad.Receipt.DeviceGeneration -= Upper;
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	Bad = Source;
	++Bad.Receipt.Slot;
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	Bad = Source;
	Bad.Views.pop_back();
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	Bad.Ids.pop_back();
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	Bad = Source;
	Bad.Scene -= Upper;
	for (auto& V : Bad.Views) V.SceneSnapshot = Bad.Scene;
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	Bad = Source;
	Bad.Texture -= Upper;
	for (auto& V : Bad.Views) V.TextureSnapshot = Bad.Texture;
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	Bad = Source;
	Bad.Views[1] = Bad.Views[0];
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	Bad.Ids.back() = Bad.Ids[0];
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	const auto RejectView = [&](auto Corrupt)
	{
		auto Copy = Source;
		Corrupt(Copy.Views.back());
		return Invalid(Copy);
	};
	MAHO_TEST_CHECK(Context,RejectView([](auto& V){ V.SceneSnapshot -= Upper; }) &&
		RejectView([](auto& V){ V.GeometrySnapshot -= Upper; }) &&
		RejectView([](auto& V){ V.TextureSnapshot -= Upper; }) &&
		RejectView([](auto& V){ V.Fault = 1; }) && RejectView([](auto& V){ V.Overflow = 1; }));
	MAHO_TEST_CHECK(Context,RejectView([](auto& V){ ++V.Culling.Header[11]; }) &&
		RejectView([](auto& V){ V.Culling.Header[31] = 1; }) &&
		RejectView([](auto& V){ V.Culling.Demands.pop_back(); }) &&
		RejectView([](auto& V){ V.Culling.Demands[1] = V.Culling.Demands[0]; }));
	const auto RejectHit = [&](auto Corrupt)
	{
		return RejectView([&](auto& V){ Corrupt(V.Culling.Demands.back()); });
	};
	MAHO_TEST_CHECK(Context,RejectHit([](auto& H){ H.Generation -= Upper; }) &&
		RejectHit([](auto& H){ ++H.Instance; }) && RejectHit([](auto& H){ H.Demand.Generation -= Upper; }) &&
		RejectHit([](auto& H){ ++H.Demand.Resource; }) && RejectHit([](auto& H){ H.Demand.Group = 16; }) &&
		RejectHit([](auto& H){ ++H.Level; }));
	for (const U32 Bits : {0u,0x80000000u,0x7f800000u,0x7fc00000u,0xbf800000u})
		MAHO_TEST_CHECK(Context,RejectHit([&](auto& H){ H.Demand.Priority = H.DirectPriority = Bits; }));
	MAHO_TEST_CHECK(Context,RejectView([](auto& V)
	{
		V.Culling.Demands[0].Expanded = 1;
		++V.Culling.Header[12];
	}));
	MAHO_TEST_REQUIRE_MSG(Context,A.Read(Source) && !A.Read(Source) && A.Send(Batch),A.Error);
	MAHO_TEST_REQUIRE(Context,Batch.Geometry.Closures.size()==2 && A.Decisions.empty());
	Bad = Batch;
	++Bad.Batch.Index;
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	Bad = Batch;
	++Bad.Batch.Source;
	MAHO_TEST_CHECK(Context,Invalid(Bad));
	const auto RejectBatch = [&](auto Corrupt)
	{
		auto Copy = Batch;
		Corrupt(Copy.Geometry);
		return Invalid(Copy);
	};
	MAHO_TEST_CHECK(Context,RejectBatch([](auto& G){ ++G.Snapshot; }) &&
		RejectBatch([](auto& G){ G.Valid = 0; }) && RejectBatch([](auto& G){ G.Valid = 2; }) &&
		RejectBatch([](auto& G){ --G.RequestedGroups; }) && RejectBatch([](auto& G){ ++G.Overflow; }) &&
		RejectBatch([](auto& G){ ++G.Fault; }) && RejectBatch([](auto& G){ G.PageLimit = 1; }));
	MAHO_TEST_CHECK(Context,RejectBatch([](auto& G){ G.Closures.pop_back(); }) &&
		RejectBatch([](auto& G){ G.Closures[0] = G.Closures[1]; }) &&
		RejectBatch([](auto& G){ ++G.Closures[1].Demand.Priority; }) &&
		RejectBatch([](auto& G){ G.Closures[0].Pages.pop_back(); }) &&
		RejectBatch([](auto& G){ G.Closures[0].Pages.push_back(0); }));
	MAHO_TEST_REQUIRE_MSG(Context,A.Read(Batch),A.Error);
	MAHO_TEST_CHECK(Context,A.Decisions.size()==1 && A.Stream.Stats().Accepted==2 &&
		A.Stream.Stats().Duplicates==2 && A.Stream.Stats().SelectedPages==3 && A.Flow.Idle());
}
} // namespace

MAHO_TEST_CASE("ViewStreaming.Batches",Batches)
MAHO_TEST_CASE("ViewStreaming.Pending",Pending)
MAHO_TEST_CASE("ViewStreaming.Supersede",Supersede)
MAHO_TEST_CASE("ViewStreaming.Heat",Heat)
MAHO_TEST_CASE("ViewStreaming.Cancel",Cancel)
MAHO_TEST_CASE("ViewStreaming.Weights",Weights)
MAHO_TEST_CASE("ViewStreaming.Reject",Reject)
