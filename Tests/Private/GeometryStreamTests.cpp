/// Physical-slot ownership under pressure. Feedback records are fixtures for
/// the scheduler, independent from the Vulkan closure and patching tests.
#include "TestFramework.h"

#include "GeometryStreamFixture.h"

namespace
{
using namespace Maho;
using namespace Maho::GeometryGpu;
using namespace Maho::Test::GeometryStreamFixture;

using F = FFixture;
constexpr U64 Device = F::Device;

void Registry(Test::FCaseContext& Context)
{
	F A, B;
	MAHO_TEST_REQUIRE(Context,A.Open() && B.Open(2));
	auto& S = A.Stream;
	auto& E = A.Error;
	const auto Start = [&](const auto& Items, U32 Slots){ return S.Start(Items,Slots,F::Budget,Device,E); };
	std::array Both{A.R,B.R};
	MAHO_TEST_CHECK(Context,!Start(Both,UINT32_MAX) && !Start(Both,1) && !Start(std::array{A.R,A.R},2));
	Both[0].Generation = 0;
	MAHO_TEST_CHECK(Context,!Start(Both,2));
	Both[0] = A.R;
	Both[0].Directory = B.R.Directory;
	MAHO_TEST_CHECK(Context,!Start(Both,2));
	Both[0].Roots.clear();
	Both[0].Directory = A.R.Directory;
	MAHO_TEST_CHECK(Context,!Start(Both,2));
	Both[0] = A.R;
	B.Root.back() ^= std::byte{1};
	MAHO_TEST_CHECK(Context,!Start(Both,2));
	B.Root.back() ^= std::byte{1};
	MAHO_TEST_REQUIRE(Context,Start(Both,3) && !S.Settled() && !S.Select(1,{},E));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,0,1,E) && S.Changes().size()==2);
	MAHO_TEST_CHECK(Context,S.Changes()[0].Resource==0 && S.Changes()[1].Resource==1 &&
		S.Changes()[0].Slot != S.Changes()[1].Slot && S.Changes()[1].Data.data()==B.Root.data());
	MAHO_TEST_CHECK(Context,!S.Prepare(Device,0,1,E) && !S.Submit({Device-1,1,0}));
	MAHO_TEST_REQUIRE(Context,S.Submit({}) && !S.Settled() && S.Stats().Mapped==0);
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,0,1,E) && S.Changes().size()==2 && S.Submit({Device,1,1}));
	auto Other = F::Second();
	Other.Demand.Resource = 1;
	Other.Demand.Priority = 5;
	MAHO_TEST_REQUIRE(Context,S.Select(1,std::array{F::Second(),Other},E));
	MAHO_TEST_CHECK(Context,S.Stats().Deferred==1 && S.Stats().MinRequiredSlots==4 && S.Stats().RootPages==2);
	MAHO_TEST_REQUIRE(Context,A.Next(1));
	MAHO_TEST_CHECK(Context,S.Changes().front().Resource==1 && S.Changes().front().Page==2);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,2,0}) && S.Settled());
	MAHO_TEST_CHECK(Context,!S.Select(1,{},E) && S.Stats().Mapped==3);
	auto Bad = Other;
	Bad.Demand.Generation -= 1ull << 32;
	MAHO_TEST_CHECK(Context,!S.Select(2,std::array{Bad},E) && S.Stats().Stale==2);
	const std::vector<U32> Malformed[] = {{}, {2}, {0,2,2}, {0,2,1}, {0,5}};
	for (const auto& Pages : Malformed)
	{
		Bad = Other;
		Bad.Pages = Pages;
		MAHO_TEST_CHECK(Context,!S.Select(2,std::array{Bad},E));
	}
	Bad.Pages = {0,3};
	MAHO_TEST_CHECK(Context,!S.Select(2,std::array{Other,Bad},E) && S.Stats().Mapped==3);
	MAHO_TEST_CHECK(Context,S.Select(2,{},E) && S.Settled() && S.Stats().Mapped==3);
	S.Shutdown();
	MAHO_TEST_CHECK(Context,!S.Prepare(Device,2,1,E) && !Start(Both,3));
}

void Priority(Test::FCaseContext& Context)
{
	F A;
	MAHO_TEST_REQUIRE(Context,A.Open() && A.Start(3,{1,1,KPageBytes,KPageBytes}));
	auto& S = A.Stream;
	auto& E = A.Error;
	// A single closure wins on maximum priority after deduplication. The
	// overlapping loser cannot consume its extra page, even on repeated polls.
	S.Hold(0,1);
	MAHO_TEST_REQUIRE(Context,S.Select(1,std::array{F::Pair12(1),F::Pair23(10),F::Pair12(11)},E));
	const auto Stats = S.Stats();
	MAHO_TEST_CHECK(Context,Stats.Accepted==1 && Stats.Deferred==1 && Stats.UniqueDemands==2 &&
		Stats.Duplicates==1 && Stats.SelectedPages==3 && Stats.MinRequiredSlots==4 && Stats.Held==1);
	MAHO_TEST_REQUIRE(Context,A.Next(1) && S.Changes().front().Page==2 && S.Submit({Device,2,1}));
	MAHO_TEST_CHECK(Context,S.Settled() && S.IO().Requests==1);
	S.Hold();
	MAHO_TEST_REQUIRE(Context,!S.Settled() && A.Next(1) && S.Changes().front().Page==1 && S.Submit({Device,3,0}));
	MAHO_TEST_CHECK(Context,S.Settled() && S.Stats().Mapped==3);
	for (U64 I=4; I<20; ++I)
	{
		MAHO_TEST_CHECK(Context,!S.Select(1,std::array{F::Pair23(99)},E));
		MAHO_TEST_REQUIRE(Context,S.Prepare(Device,I-1,1,E) && S.Changes().empty() && S.Submit({Device,I,0}));
	}
	MAHO_TEST_CHECK(Context,S.IO().Requests==2 && S.Stats().Evicted==0);
	// Prior heat breaks a priority tie in favor of group 8 over group 4.
	MAHO_TEST_REQUIRE(Context,S.Select(2,std::array{F::Pair23(),F::Pair12()},E) && S.Settled());
	// Change priority without trimming. Keep shared page 2 even though page
	// 1 arrived last. Reuse only the slot of the now-unselected page 1.
	MAHO_TEST_REQUIRE(Context,S.Select(3,std::array{F::Pair23(2),F::Pair12()},E) && !S.Settled());
	MAHO_TEST_REQUIRE(Context,A.Next(19) && S.Changes().front().Page==1 && S.Changes().front().Data.empty());
	const auto Released = S.Changes().front().Slot;
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,20,0}) && A.Next(20));
	const auto Change = S.Changes().front();
	MAHO_TEST_CHECK(Context,Change.Page==3 && Change.Slot==Released && Change.SlotGeneration==2 &&
		Change.LastUse==20 && Change.RetiredAt==20);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,21,1}) && S.Settled());
	MAHO_TEST_CHECK(Context,S.Stats().Mapped==3 && S.Stats().PeakReserved==3 && S.Stats().PeakMapped==3 &&
		S.Stats().Reused==1 && S.IO().Requests==3);
	MAHO_TEST_REQUIRE(Context,S.Select(4,{},E,true) && S.Prepare(Device,21,2,E) && S.Changes().size()==2);
	MAHO_TEST_CHECK(Context,S.Changes()[0].Page==3 && S.Changes()[1].Page==2);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,22,0}) && S.Settled() && S.Stats().Mapped==1);
}

void Retire(Test::FCaseContext& Context)
{
	F A;
	MAHO_TEST_REQUIRE(Context,A.Open() && A.Start(2));
	auto& S = A.Stream;
	auto& E = A.Error;
	MAHO_TEST_REQUIRE(Context,S.Select(1,std::array{F::Pair12()},E));
	MAHO_TEST_CHECK(Context,S.Settled() && S.Stats().Accepted==0 && S.Stats().Deferred==1 &&
		S.Stats().MinRequiredSlots==3 && S.IO().Requests==0);
	MAHO_TEST_REQUIRE(Context,S.Select(2,std::array{F::First()},E) && A.Next(1));
	const auto Initial = S.Changes().front();
	MAHO_TEST_CHECK(Context,Initial.Page==1 && Initial.SlotGeneration==1 && Initial.Range.Bytes>0);
	MAHO_TEST_REQUIRE(Context,S.Submit({}) && S.Stats().Mapped==1 && A.Next(1));
	MAHO_TEST_CHECK(Context,S.Changes().front().Data.data()==Initial.Data.data() && S.IO().Requests==1);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,2,0,ERHIPresentStatus::Failed}));
	// Two later readers have no uploads and still extend the retirement floor.
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,1,1,E) && S.Changes().empty() && S.Submit({Device,3,1}));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,2,1,E) && S.Changes().empty() && S.Submit({Device,4,0}));
	MAHO_TEST_REQUIRE(Context,S.Select(3,std::array{F::Second()},E) && A.Next(2));
	MAHO_TEST_CHECK(Context,S.Changes().front().Data.empty() && S.Changes().front().Slot==Initial.Slot);
	MAHO_TEST_CHECK(Context,!S.Select(4,{},E) && !S.Submit({Device,3,1}) && !S.Submit({Device,4,0}));
	MAHO_TEST_REQUIRE(Context,S.Submit({}) && S.Stats().Evicted==0 && A.Next(2));
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,5,1}) && !S.Submit({Device,5,1}));
	MAHO_TEST_REQUIRE(Context,Until([&]{return S.IO().DecodedBytes==A.R.Directory->Pages[1].GpuBytes+
		U64(A.R.Directory->Pages[2].GpuBytes);}));
	MAHO_TEST_CHECK(Context,!S.Prepare(Device+1,10,1,E) && !S.Prepare(Device,1,1,E));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,4,1,E) && S.Changes().empty() && S.Submit({}));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,5,1,E) && S.Changes().size()==1);
	const auto Reused = S.Changes().front();
	MAHO_TEST_CHECK(Context,Reused.Page==2 && Reused.Slot==Initial.Slot && Reused.SlotGeneration==2 &&
		Reused.LastUse==5 && Reused.RetiredAt==5);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,6,0}) && S.Settled());
}

void Cancel(Test::FCaseContext& Context)
{
	F A;
	MAHO_TEST_REQUIRE(Context,A.Open() && A.Start(3));
	auto& S = A.Stream;
	auto& E = A.Error;
	A.Source->Block = true;
	MAHO_TEST_REQUIRE(Context,S.Select(1,std::array{F::First()},E) &&
		S.Prepare(Device,1,1,E) && S.Changes().empty() && S.Submit({}));
	MAHO_TEST_REQUIRE(Context,Until([&]{ return A.Source->Entered.load(); }));
	MAHO_TEST_REQUIRE(Context,S.Select(2,{},E) && S.Settled() && S.Stats().Cancelled==1);
	// Resubmit the exact identity before allowing the old worker to return.
	MAHO_TEST_REQUIRE(Context,S.Select(3,std::array{F::First()},E) && A.Next(1));
	MAHO_TEST_CHECK(Context,S.Changes().front().Page==1 && S.Changes().front().SlotGeneration==1);
	A.Source->Entered = false;
	MAHO_TEST_REQUIRE(Context,Until([&]{return S.IO().Discarded==1;}));
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,2,1}) && S.Settled());
	MAHO_TEST_CHECK(Context,S.IO().Requests==2 && S.IO().Cancelled==1);
	A.Source->Corrupt = true;
	MAHO_TEST_REQUIRE(Context,S.Select(4,std::array{F::Pair12()},E));
	MAHO_TEST_CHECK(Context,!A.Next(2) && E.find("logical page 2") != std::string::npos &&
		S.Changes().empty() && S.Stats().Mapped==2 && S.IO().Failed==1);
	A.Source->Corrupt = false;
	MAHO_TEST_REQUIRE(Context,S.Select(5,std::array{F::Pair12()},E) && S.Select(6,std::array{F::First()},E));
	MAHO_TEST_CHECK(Context,S.Settled() && S.Stats().Cancelled==2);
	MAHO_TEST_REQUIRE(Context,S.Select(7,std::array{F::Pair12()},E) && A.Next(2));
	MAHO_TEST_CHECK(Context,S.Changes().front().Page==2);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,3,0}) && S.Settled() && S.Stats().Mapped==3);
}
} // namespace

MAHO_TEST_CASE("GeometryStream.Registry", Registry)
MAHO_TEST_CASE("GeometryStream.Priority", Priority)
MAHO_TEST_CASE("GeometryStream.Retire", Retire)
MAHO_TEST_CASE("GeometryStream.Cancel", Cancel)
