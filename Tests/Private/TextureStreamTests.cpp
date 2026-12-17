/// TEX8 stream ownership, dependency order and budget tests. The feedback
/// fixtures exercise the host independently from the device compaction tests.
#include "TestFramework.h"

#include <TextureBuilder/TextureBuilder.h>
#include <TextureGpu/TextureStream.h>

#include <array>
#include <atomic>
#include <chrono>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::TextureGpu;
using FBytes = std::vector<std::byte>;
constexpr U64 Device = (1ull << 32) + 13;
constexpr U64 Generation = (1ull << 32) + 29;
constexpr U64 PageBytes = 6 * 6 * 4;
constexpr PageStreaming::FReadBudget Budget{2,5,5*PageBytes,5*PageBytes};

template<class T>
bool Until(T Condition)
{
	const auto Stop = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	do
	{
		if (Condition()) return true;
		std::this_thread::yield();
	} while (std::chrono::steady_clock::now() < Stop);
	return false;
}

/// Hold exactly one read at an explicit byte offset. A retry of that same
/// interval must still complete on an independent worker.
class FSource final : public IVFSBackend
{
public:
	FBytes Image;
	mutable std::atomic<U64> HoldAt{UINT64_MAX};
	mutable std::atomic<bool> Held{}, Corrupt{};

	EVFSMountType GetBackendType() const noexcept override { return EVFSMountType::Custom; }
	bool IsReadOnly() const noexcept override { return true; }
	bool Exists(std::string_view) const override { return true; }
	bool ReadFile(std::string_view, FBytes&) const override { return false; }
	bool WriteFile(std::string_view, std::span<const std::byte>) override { return false; }
	bool DeleteFile(std::string_view) override { return false; }
	void EnumerateFiles(std::string_view, bool, std::vector<std::string>&) const override {}
	bool GetFileSize(std::string_view, U64& Out) const override { Out = Image.size(); return true; }
	bool ReadFileRange(std::string_view, U64 Offset, std::size_t Count, FBytes& Out) const override
	{
		if (Offset > Image.size() || Count > Image.size()-Offset) return false;
		auto Expected = Offset;
		if (HoldAt.compare_exchange_strong(Expected,UINT64_MAX))
		{
			Held = true;
			if (!Until([&]{ return !Held; })) return false;
		}
		const auto Data = std::span(Image).subspan(Offset,Count);
		Out.assign(Data.begin(),Data.end());
		if (Corrupt && Count) Out.back() ^= std::byte{1};
		return true;
	}
};

/// Two layers at 17x17, tile 4, border 1. The middle tile in level zero
/// reaches all four tiles in level one. Levels 2, 3 and 4 are pinned.
struct FFixture
{
	std::shared_ptr<FSource> Source = std::make_shared<FSource>();
	std::vector<FBytes> Tail;
	FStreamResource R;
	FTextureStream Stream;
	std::string Error;

	bool Open(U32 Seed=0)
	{
		namespace T = TextureBuilder;
		FBytes Pixels(17*17*4);
		for (U32 I=0; I<Pixels.size(); ++I) Pixels[I] = static_cast<std::byte>((I+Seed)%251);
		T::FInput Input{17,17,T::EStorageType::Virtual,4,1};
		Input.Layers = {{T::ESemanticType::Data,0,Pixels},{T::ESemanticType::ColorSrgb,0.5f,Pixels}};
		FVirtualResourceId Id;
		auto Reader = std::make_shared<FVirtualResourceReader>();
		auto Dir = std::make_shared<T::FDirectory>();
		if (!T::Identity(Input,Id) || !T::Build(Input,Source->Image) ||
			!Reader->Open({Source,"",Source->Image.size()},Id) ||
			!T::DecodeDirectory(*Reader->GetDirectory(),*Dir) ||
			Dir->FirstResidentMip != 2 || Dir->Pages.size() != 64) return false;
		R = {Generation,Reader,Dir,{}};
		for (const auto& Page : Dir->Pages)
		{
			if (Page.Mip < Dir->FirstResidentMip) continue;
			auto& Bytes = Tail.emplace_back();
			if (!Reader->ReadPage(Page.PageId,Bytes)) return false;
			R.Pinned.push_back({static_cast<U32>(Page.PageId),Bytes});
		}
		const auto& Parents = Reader->GetDirectory()->Pages[Middle()-1].Dependencies;
		return R.Pinned.size()==6 && Parents == std::vector<U64>{51,53,55,57};
	}

	U32 Middle() const { return static_cast<U32>(R.Directory->FindPage(0,0,2,2)->PageId); }

	U64 Offset(U32 Page) const
	{
		const auto& D = *R.Reader->GetDirectory();
		const auto& P = D.Pages[Page-1];
		return D.Chunks[P.ChunkIndex].FileOffset + P.ChunkOffset;
	}

	bool Start(U32 Slots, PageStreaming::FReadBudget Limits=Budget)
	{
		return Stream.Start(std::span(&R,1),Slots,Limits,Device,Error) &&
			Stream.Prepare(Device,0,1,Error) && Stream.Changes().size() == R.Pinned.size() &&
			Stream.Submit({Device,1,0}) && Stream.Settled();
	}

	bool Next(U64 Completed)
	{
		bool Valid = true;
		return Until([&]
		{
			if (!Stream.Prepare(Device,Completed,1,Error))
			{
				Valid = false;
				return true;
			}
			if (!Stream.Changes().empty()) return true;
			Valid = Stream.Submit({});
			return !Valid;
		}) && Valid && Stream.Changes().size() == 1;
	}
};

/// One compact pair, hitting the pinned mip in the corresponding layer.
std::array<FFeedback,2> Missing(U32 Page, U32 Count=1)
{
	const U32 Layer = (Page-1)%2;
	return {FFeedback{0,Page,UINT32_MAX,Generation,0,Count,Count,0},
		FFeedback{0,59+Layer,Layer,Generation,1,0,0,Count}};
}

FFeedback Hit(U32 Page, U32 Slot, U64 Serial, U32 Count=1)
{
	return {0,Page,Slot,Generation,Serial,Count,0,Count};
}

void Registration(Test::FCaseContext& Context)
{
	FFixture A, B;
	MAHO_TEST_REQUIRE(Context,A.Open() && B.Open(1));
	auto& S = A.Stream;
	auto& E = A.Error;
	std::array Both{A.R,B.R};
	const auto Start = [&](U32 Count){ return S.Start(Both,Count,Budget,Device,E); };
	MAHO_TEST_CHECK(Context,!Start(11));
	Both[1] = A.R;
	MAHO_TEST_CHECK(Context,!Start(12));
	Both[1] = B.R;
	Both[0].Generation = 0;
	MAHO_TEST_CHECK(Context,!Start(12));
	Both[0] = A.R;
	Both[0].Directory = B.R.Directory;
	MAHO_TEST_CHECK(Context,!Start(12));
	auto Copy = std::make_shared<TextureBuilder::FDirectory>(*A.R.Directory);
	++Copy->Mips[0].TileOffsets[1];
	Both[0].Directory = Copy;
	MAHO_TEST_CHECK(Context,!Start(12));
	*Copy = *A.R.Directory;
	++Copy->Pages[0].PhysicalHeight;
	MAHO_TEST_CHECK(Context,!Start(12));
	*Copy = *A.R.Directory;
	Copy->Layers[0].AlphaThreshold = 0.25f;
	MAHO_TEST_CHECK(Context,!Start(12));
	Both[0] = A.R;
	Both[0].Pinned[0] = Both[0].Pinned[1];
	MAHO_TEST_CHECK(Context,!Start(12));
	Both[0].Pinned.clear();
	MAHO_TEST_CHECK(Context,!Start(12));
	Both[0] = A.R;
	A.Tail.front().back() ^= std::byte{7};
	MAHO_TEST_CHECK(Context,!Start(12));
	A.Tail.front().back() ^= std::byte{7};
	std::reverse(Both[1].Pinned.begin(),Both[1].Pinned.end());
	MAHO_TEST_REQUIRE(Context,Start(13) && !S.Settled() && !S.Select(1,{},E));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,0,1,E) && S.Changes().size()==12);
	MAHO_TEST_CHECK(Context,S.Changes()[6].Resource==1 && S.Changes()[6].Page==64 &&
		S.Changes()[6].Slot==6 && S.Changes()[6].Data.data()==B.Tail.back().data());
	MAHO_TEST_CHECK(Context,!S.Prepare(Device,0,1,E) && !S.Submit({Device-1,1,0}));
	MAHO_TEST_REQUIRE(Context,S.Submit({}) && S.Stats().Mapped==0 && S.Stats().Rejected==1);
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,0,2,E) && S.Changes().size()==12 && S.Submit({Device,1,0}));
	auto Other = Missing(51,2);
	for (auto& F : Other) F.Resource = 1;
	Other[1].Slot = 11;
	const auto First = Missing(51);
	MAHO_TEST_REQUIRE(Context,S.Select(1,std::array{First[0],First[1],Other[0],Other[1]},E));
	MAHO_TEST_CHECK(Context,S.Stats().Accepted==1 && S.Stats().Deferred==1 &&
		S.Stats().SelectedPages==13 && S.Stats().RequiredSlots==14 && S.Stats().PinnedPages==12);
	MAHO_TEST_REQUIRE(Context,A.Next(1) && S.Changes()[0].Resource==1 && S.Changes()[0].Page==51);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,2,0}) && S.Settled());
	MAHO_TEST_CHECK(Context,!S.Select(1,{},E));
	auto Bad = First;
	Bad[1].Generation -= 1ull << 32;
	MAHO_TEST_CHECK(Context,!S.Select(2,Bad,E) && S.Stats().Stale==2);
	MAHO_TEST_CHECK(Context,!S.Select(2,std::span(First).first(1),E));
	for (const U32 Page : {0u,59u,65u}) MAHO_TEST_CHECK(Context,!S.Select(2,Missing(Page),E));
	Bad = First;
	Bad[0].Slot = 0;
	MAHO_TEST_CHECK(Context,!S.Select(2,Bad,E));
	Bad = First;
	Bad[1].SlotGeneration = 0;
	MAHO_TEST_CHECK(Context,!S.Select(2,Bad,E));
	Bad = First;
	Bad[0].Misses = 2;
	MAHO_TEST_CHECK(Context,!S.Select(2,Bad,E) && S.Stats().Mapped==13);
	MAHO_TEST_REQUIRE(Context,S.Select(2,{},E) && S.Settled() && S.Stats().Mapped==13);
	S.Shutdown();
	MAHO_TEST_CHECK(Context,!S.Prepare(Device,2,1,E) && !Start(13));
}

void Capacity(Test::FCaseContext& Context)
{
	FFixture A;
	// One decoded page at a time, regardless of the number of queue slots.
	MAHO_TEST_REQUIRE(Context,A.Open() && A.Start(10,{1,5,5*PageBytes,PageBytes}));
	auto& S = A.Stream;
	auto& E = A.Error;
	const auto High = Missing(A.Middle(),3);
	const auto Low = Missing(52,5);
	MAHO_TEST_REQUIRE(Context,S.Select(1,std::array{High[0],High[1],Low[0],Low[1],High[0],High[1]},E));
	auto Stats = S.Stats();
	MAHO_TEST_CHECK(Context,Stats.UniqueDemands==2 && Stats.Duplicates==1 && Stats.Requests==11 &&
		Stats.Misses==11 && Stats.Hits==11 && Stats.Accepted==0 && Stats.Deferred==2 &&
		Stats.SelectedPages==10 && Stats.RequiredSlots==12 && Stats.MinRequiredSlots==11);
	U64 Epoch = 1;
	for (const U32 Parent : {57u,55u,53u,51u})
	{
		MAHO_TEST_REQUIRE(Context,A.Next(Epoch));
		const auto& C = S.Changes().front();
		MAHO_TEST_CHECK(Context,C.Page==Parent && C.Data.size()==PageBytes && C.Range.Offset==A.Offset(Parent));
		MAHO_TEST_REQUIRE(Context,S.Submit({Device,++Epoch,0}));
	}
	MAHO_TEST_CHECK(Context,S.Settled() && S.Stats().Mapped==10 && S.IO().PeakRequests==1 &&
		S.IO().Requests==4 && S.IO().PeakDecoded==PageBytes && S.IO().Deferred>0);
	// Equal current counts retain the earlier high-demand prefix. The hit
	// on mip 1 is a real fallback and has no direct request of its own.
	auto Pair = Missing(A.Middle(),5);
	Pair[1] = {0,57,6,Generation,1,0,0,5};
	MAHO_TEST_REQUIRE(Context,S.Select(2,std::array{Low[0],Low[1],Pair[0],Pair[1]},E) && S.Settled());
	MAHO_TEST_CHECK(Context,S.IO().Requests==4 && S.Stats().Deferred==2);
	MAHO_TEST_REQUIRE(Context,S.Select(3,Low,E) && A.Next(Epoch));
	MAHO_TEST_CHECK(Context,S.Changes().front().Page==51 && S.Changes().front().Data.empty());
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,++Epoch,1}) && A.Next(Epoch));
	MAHO_TEST_CHECK(Context,S.Changes().front().Page==52 && S.Changes().front().SlotGeneration==2);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,++Epoch,0}) && S.Settled() && S.Stats().Mapped==10);

	FFixture Small;
	MAHO_TEST_REQUIRE(Context,Small.Open() && Small.Start(7,{1,1,PageBytes,PageBytes-1}));
	MAHO_TEST_REQUIRE(Context,Small.Stream.Select(1,Low,Small.Error));
	MAHO_TEST_CHECK(Context,!Small.Stream.Prepare(Device,1,1,Small.Error) && !Small.Error.empty() &&
		Small.Stream.IO().Requests==0 && Small.Stream.Changes().empty());
	FFixture Full;
	MAHO_TEST_REQUIRE(Context,Full.Open() && Full.Start(6));
	MAHO_TEST_REQUIRE(Context,Full.Stream.Select(1,High,Full.Error) && Full.Stream.Settled());
	MAHO_TEST_CHECK(Context,Full.Stream.IO().Requests==0 && Full.Stream.Stats().RequiredSlots==11);
}

void Retirement(Test::FCaseContext& Context)
{
	FFixture A;
	MAHO_TEST_REQUIRE(Context,A.Open() && A.Start(8));
	auto& S = A.Stream;
	auto& E = A.Error;
	MAHO_TEST_REQUIRE(Context,S.Select(1,Missing(51),E) && A.Next(1));
	const auto Initial = S.Changes().front();
	MAHO_TEST_CHECK(Context,Initial.Slot==6 && Initial.SlotGeneration==1);
	MAHO_TEST_REQUIRE(Context,S.Submit({}) && S.Stats().Mapped==6 && A.Next(1));
	MAHO_TEST_CHECK(Context,S.Changes().front().Data.data()==Initial.Data.data() && S.IO().Requests==1);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,2,0,ERHIPresentStatus::Failed}));
	MAHO_TEST_REQUIRE(Context,S.Select(2,Missing(53),E) && A.Next(1));
	MAHO_TEST_CHECK(Context,S.Changes().front().Slot==7);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,3,1}));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,2,1,E) && S.Changes().empty() && S.Submit({Device,4,0}));
	MAHO_TEST_REQUIRE(Context,S.Select(3,std::array{Hit(53,7,1)},E,true) && A.Next(2));
	MAHO_TEST_CHECK(Context,S.Changes().front().Page==51 && S.Changes().front().Data.empty());
	MAHO_TEST_CHECK(Context,!S.Select(4,{},E) && !S.Submit({Device,3,1}) && !S.Submit({Device,4,0}));
	MAHO_TEST_REQUIRE(Context,S.Submit({}) && S.Stats().Evicted==0 && A.Next(2));
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,5,1}) && !S.Submit({Device,5,1}));
	MAHO_TEST_REQUIRE(Context,S.Select(4,Missing(51),E));
	MAHO_TEST_CHECK(Context,!S.Prepare(Device+1,10,1,E) && !S.Prepare(Device,1,1,E));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,4,1,E) && S.Changes().empty() && S.Submit({}));
	MAHO_TEST_REQUIRE(Context,Until([&]{ return S.IO().DecodedBytes==3*PageBytes; }));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,4,1,E) && S.Changes().empty() && S.Submit({}));
	MAHO_TEST_REQUIRE(Context,A.Next(5));
	const auto& C = S.Changes().front();
	MAHO_TEST_CHECK(Context,C.Page==51 && C.Slot==6 && C.SlotGeneration==2 && C.LastUse==5 && C.RetiredAt==5);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,6,0}) && S.Settled());
	// Old feedback identifies the same logical page and the same slot, but
	// must not refresh it. A valid hit from generation 3 protects page 53.
	MAHO_TEST_REQUIRE(Context,S.Select(5,std::array{Hit(51,6,1,42)},E) && S.Settled());
	MAHO_TEST_CHECK(Context,S.Stats().StaleHits==42 && S.Stats().Hits==42);
	MAHO_TEST_REQUIRE(Context,S.Select(6,Missing(55),E) && A.Next(6));
	MAHO_TEST_CHECK(Context,S.Changes().front().Page==51 && S.Changes().front().Data.empty());
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,7,0}) && A.Next(7));
	MAHO_TEST_CHECK(Context,S.Changes().front().Page==55 && S.Changes().front().SlotGeneration==3);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,8,1}) && S.Settled());
	MAHO_TEST_CHECK(Context,S.Stats().Mapped==8 && S.Stats().Reused==2 && S.Stats().Rejected==2);
}

void Cancellation(Test::FCaseContext& Context)
{
	FFixture A;
	MAHO_TEST_REQUIRE(Context,A.Open() && A.Start(11));
	auto& S = A.Stream;
	auto& E = A.Error;
	// The highest parent stays in flight while the child and all siblings
	// finish. Only complete branches can be installed.
	A.Source->HoldAt = A.Offset(57);
	const auto Request = Missing(A.Middle());
	MAHO_TEST_REQUIRE(Context,S.Select(1,Request,E) && S.Prepare(Device,1,5,E) && S.Submit({}));
	MAHO_TEST_REQUIRE(Context,Until([&]{ return A.Source->Held && S.IO().ReadRanges==4; }));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,1,5,E) && S.Changes().size()==3);
	MAHO_TEST_CHECK(Context,S.Changes()[0].Page==55 && S.Changes()[1].Page==53 && S.Changes()[2].Page==51);
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,2,1}) && !S.Settled());
	MAHO_TEST_REQUIRE(Context,S.Select(2,Request,E) && S.Prepare(Device,2,5,E) && S.Changes().empty() && S.Submit({}));
	A.Source->Held = false;
	MAHO_TEST_REQUIRE(Context,Until([&]{ return S.IO().ReadRanges==5; }));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,2,5,E) && S.Changes().size()==2);
	MAHO_TEST_CHECK(Context,S.Changes()[0].Page==57 && S.Changes()[1].Page==A.Middle());
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,3,0}) && S.Settled());
	MAHO_TEST_REQUIRE(Context,S.Select(3,{},E,true) && S.Prepare(Device,3,5,E) && S.Changes().size()==1);
	MAHO_TEST_CHECK(Context,S.Changes()[0].Page==A.Middle() && S.Changes()[0].Data.empty());
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,4,1}));
	MAHO_TEST_REQUIRE(Context,S.Prepare(Device,4,5,E) && S.Changes().size()==4 && S.Submit({Device,5,0}));
	MAHO_TEST_CHECK(Context,S.Settled() && S.Stats().Mapped==6 && S.Stats().Evicted==5);

	// A cancelled worker completes after the replacement read of the same
	// address. It cannot release or publish the replacement ticket.
	A.Source->HoldAt = A.Offset(51);
	MAHO_TEST_REQUIRE(Context,S.Select(4,Missing(51),E) && S.Prepare(Device,5,1,E) && S.Changes().empty() && S.Submit({}));
	MAHO_TEST_REQUIRE(Context,Until([&]{ return A.Source->Held.load(); }));
	MAHO_TEST_REQUIRE(Context,S.Select(5,{},E) && S.Settled() && S.Stats().Cancelled==1);
	MAHO_TEST_REQUIRE(Context,S.Select(6,Missing(51),E) && A.Next(5));
	MAHO_TEST_CHECK(Context,S.Changes().front().Page==51 && S.Changes().front().SlotGeneration==2);
	A.Source->Held = false;
	MAHO_TEST_REQUIRE(Context,Until([&]{ return S.IO().Discarded==1; }));
	MAHO_TEST_REQUIRE(Context,S.Submit({Device,6,1}) && S.Settled() && S.IO().Requests==7);
	A.Source->Corrupt = true;
	MAHO_TEST_REQUIRE(Context,S.Select(7,Missing(52),E));
	MAHO_TEST_CHECK(Context,!A.Next(6) && E.find("MVRS page 52") != std::string::npos &&
		S.Changes().empty() && S.Stats().Mapped==7 && S.IO().Failed==1);
	A.Source->Corrupt = false;
	MAHO_TEST_REQUIRE(Context,S.Select(8,{},E) && S.Stats().Cancelled==2 && S.Select(9,Missing(52),E));
	MAHO_TEST_REQUIRE(Context,A.Next(6) && S.Changes().front().Page==52 && S.Submit({Device,7,0}) && S.Settled());
}
} // namespace

MAHO_TEST_CASE("TextureStream.Registration", Registration)
MAHO_TEST_CASE("TextureStream.Budget", Capacity)
MAHO_TEST_CASE("TextureStream.Retirement", Retirement)
MAHO_TEST_CASE("TextureStream.Cancellation", Cancellation)
