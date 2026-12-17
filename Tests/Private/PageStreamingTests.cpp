/// Cross-frame I/O, ownership and device transfer contracts.
#include "TestFramework.h"
#include "PlayerTestProcess.h"

#include <PageStreaming/PageReadQueue.h>
#include <PageStreaming/PageTransfer.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

#include <array>
#include <atomic>
#include <chrono>

namespace
{
using namespace Maho;
using namespace Maho::PageStreaming;
using FBytes = std::vector<std::byte>;

class FBackend final : public IVFSBackend
{
public:
	FBytes Image;
	mutable std::atomic<U64> Reads{};
	mutable std::atomic<bool> Hold{}, Entered{}, Corrupt{};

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
		++Reads;
		if (Hold.exchange(false))
		{
			Entered = true;
			const auto End = std::chrono::steady_clock::now()+std::chrono::seconds(10);
			while (Entered && std::chrono::steady_clock::now() < End) std::this_thread::yield();
			if (Entered) return false;
		}
		const auto S = std::span(Image).subspan(Offset,Count);
		Out.assign(S.begin(),S.end());
		if (Corrupt && Count) Out.front() ^= std::byte{1};
		return true;
	}
};

template<class T>
bool Until(T Predicate)
{
	const auto End = std::chrono::steady_clock::now()+std::chrono::seconds(5);
	do
	{
		if (Predicate()) return true;
		std::this_thread::yield();
	} while (std::chrono::steady_clock::now() < End);
	return false;
}

void IO(Test::FCaseContext& Context)
{
	auto Backend = std::make_shared<FBackend>();
	FBytes Bytes(2048,std::byte{73});
	FVirtualResourceBuild Build;
	Build.Identity = {1,2,ComputeSha256(Bytes)};
	Build.Pages = {{0,0,Bytes.size(),Bytes,{}},{UINT64_MAX,1,Bytes.size(),Bytes,{}}};
	MAHO_TEST_REQUIRE(Context,BuildVirtualResource(Build,Backend->Image));
	auto Reader = std::make_shared<FVirtualResourceReader>();
	MAHO_TEST_REQUIRE(Context,Reader->Open({Backend,"",Backend->Image.size()},Build.Identity));
	const auto& D = *Reader->GetDirectory();
	const auto Size = D.Pages[0].StoredBytes;
	MAHO_TEST_REQUIRE(Context,Size > 1 && Size < Bytes.size());
	using enum ERequest;
	FPageReadQueue Stopped, Small, Storage, Decode, Queue;
	Stopped.Shutdown();
	MAHO_TEST_CHECK(Context,!Stopped.Start({1,1,Size,Bytes.size()}));
	MAHO_TEST_REQUIRE(Context,Small.Start({1,1,Size-1,Bytes.size()}));
	MAHO_TEST_REQUIRE(Context,Storage.Start({1,2,Size,2*Bytes.size()}));
	MAHO_TEST_REQUIRE(Context,Decode.Start({1,2,Size*2,Bytes.size()}));
	FReadTicket A,B,C;
	MAHO_TEST_CHECK(Context,Small.Request(Reader,1,0,A)==TooLarge);
	MAHO_TEST_CHECK(Context,Storage.Request(Reader,1,0,A)==Started);
	MAHO_TEST_CHECK(Context,Storage.Request(Reader,1,UINT64_MAX,B)==Full);
	const auto Foreign = A;
	MAHO_TEST_CHECK(Context,Decode.Request(Reader,1,0,A)==Started);
	MAHO_TEST_CHECK(Context,A != Foreign && !Decode.Inspect(Foreign) && !Decode.Cancel(Foreign) &&
		!Storage.Release(A) && !Storage.Cancel(A));
	MAHO_TEST_CHECK(Context,Decode.Request(Reader,1,UINT64_MAX,B)==Full);
	Storage.Shutdown();
	Decode.Shutdown();
	MAHO_TEST_REQUIRE(Context,Queue.Start({2,2,Size*2,2*Bytes.size()}));
	MAHO_TEST_CHECK(Context,Queue.Request(Reader,0,0,A)==Invalid);
	MAHO_TEST_CHECK(Context,Queue.Request(Reader,1,2,A)==Invalid);
	const auto Baseline = Backend->Reads.load();
	Backend->Hold = true;
	MAHO_TEST_REQUIRE(Context,Queue.Request(Reader,1,0,A)==Started);
	MAHO_TEST_REQUIRE(Context,Until([&]{return Backend->Entered.load();}));
	MAHO_TEST_CHECK(Context,Queue.Request(Reader,1,0,B)==Duplicate && A==B);
	MAHO_TEST_CHECK(Context,Queue.Request(Reader,2,0,B)==Started && A!=B);
	MAHO_TEST_REQUIRE(Context,Until([&]{return Queue.Inspect(B);}));
	const auto& R = *Queue.Inspect(B);
	MAHO_TEST_CHECK(Context,R.Valid && R.Bytes==Bytes && R.Range.Offset==D.Chunks[0].FileOffset &&
		R.Range.Bytes==Size && R.Key.ResourceGeneration==2 && R.Key.DirectoryHash==D.DirectoryHash);
	MAHO_TEST_CHECK(Context,!Queue.Inspect(A) && !Queue.Release(A) && Queue.Cancel(A));
	MAHO_TEST_CHECK(Context,Queue.Request(Reader,1,0,C)==Full && Queue.Release(B));
	MAHO_TEST_REQUIRE(Context,Queue.Request(Reader,1,0,C)==Started && C.Index==B.Index && C.Serial!=B.Serial);
	MAHO_TEST_CHECK(Context,!Queue.Cancel(B) && !Queue.Release(B) && !Queue.Cancel(A));
	MAHO_TEST_REQUIRE(Context,Until([&]{return Queue.Inspect(C);}));
	Backend->Entered = false;
	MAHO_TEST_REQUIRE(Context,Until([&]{return Queue.GetStats().Discarded==1;}));
	MAHO_TEST_CHECK(Context,Queue.Request(Reader,1,0,A)==Duplicate && A==C && Queue.Release(C));
	Backend->Corrupt = true;
	MAHO_TEST_REQUIRE(Context,Queue.Request(Reader,1,UINT64_MAX,B)==Started);
	MAHO_TEST_REQUIRE(Context,Until([&]{return Queue.Inspect(B);}));
	MAHO_TEST_CHECK(Context,!Queue.Inspect(B)->Valid && Queue.Inspect(B)->Bytes.empty() &&
		Queue.Inspect(B)->Range.Bytes==Size && Queue.Release(B));
	const auto S = Queue.GetStats();
	MAHO_TEST_CHECK(Context,S.Requests==4 && S.Duplicates==2 && S.Deferred==1 &&
		S.Cancelled==1 && S.Discarded==1 && S.Failed==1 && S.PeakRequests==2 &&
		S.PeakStored==2*Size && S.PeakDecoded==2*Bytes.size() && S.ReadRanges==4 &&
		S.ReadBytes==4*Size && S.DecodedBytes==3*Bytes.size() && Backend->Reads==Baseline+4);
	Queue.Shutdown();
	MAHO_TEST_CHECK(Context,!Queue.Inspect(C) && Queue.Request(Reader,1,0,C)==Invalid);
}

void Tickets(Test::FCaseContext& Context)
{
	FSlotUse Use;
	MAHO_TEST_CHECK(Context,!Use.Complete(1,UINT64_MAX) && !Use.Extend({}));
	MAHO_TEST_CHECK(Context,!Use.Extend({1,0,0}) && !Use.Extend({0,1,0}));
	MAHO_TEST_REQUIRE(Context,Use.Extend({1,4,0}));
	MAHO_TEST_CHECK(Context,!Use.Complete(1,3) && Use.Complete(1,4) && !Use.Complete(2,9));
	MAHO_TEST_CHECK(Context,Use.Extend({1,9,1,ERHIPresentStatus::Failed}) && Use.Extend({1,6,0}));
	MAHO_TEST_CHECK(Context,!Use.Extend({2,16,1}) && !Use.Complete(1,8) && Use.Complete(1,9));
}

struct FTransferFeature final : IRenderFeature
{
	FPageTransferRing Up, Down;
	FTransferTicket A, B;
	FRHIBufferDesc BufferDesc{64,ERHIBufferUsage::TransferDst|ERHIBufferUsage::TransferSrc|
		ERHIBufferUsage::Storage,ERHIMemoryUsage::GpuOnly,"Contract.Buffer"};
	FRHITextureDesc ImageDesc{16,8,2,ERHIFormat::R8G8B8A8_UNorm,
		ERHITextureUsage::TransferDst|ERHITextureUsage::TransferSrc|ERHITextureUsage::Sampled,"Contract.Image"};
	FRHIBufferHandle Buffer;
	FRHITextureHandle Image;
	FBytes Bytes = FBytes(32);
	bool Reject{}, CaptureOnly{}, Used{}, Valid{}, Closed{};

	std::string_view GetName() const noexcept override { return "PageTransferContract"; }
	bool InitializeResources(IRenderService&, IRHI& Rhi) override
	{
		Buffer = Rhi.CreateBuffer(BufferDesc);
		Image = Rhi.CreateTexture(ImageDesc);
		const FTransferBudget Budget{2,3,32};
		if (Buffer.IsValid() && Image.IsValid() && Up.Initialize(Rhi,ETransfer::Upload,Budget)
			&& Down.Initialize(Rhi,ETransfer::Readback,Budget)) return true;
		ReleaseResources(Rhi);
		return false;
	}
	void ReleaseResources(IRHI& Rhi) override
	{
		const auto Released = Up.Close();
		Closed = Down.Close() && Released;
		if (Image.IsValid()) Rhi.DestroyTexture(Image);
		if (Buffer.IsValid()) Rhi.DestroyBuffer(Buffer);
	}
	void SetupPasses(IRDGBuilder& Graph, const FFrameAdvance& Adv) override
	{
		Valid = Record(Graph,Adv);
		if (!Valid || Reject) Graph.FailFrame();
	}
	bool Record(IRDGBuilder& Graph, const FFrameAdvance& Adv)
	{
		FPageTarget Dst{}, Tile{};
		Dst.Buffer = Graph.ImportExternalBuffer("Contract.Buffer",Buffer,BufferDesc,
			Used ? ERHIBufferState::TransferSrc : ERHIBufferState::Undefined);
		Dst.Offset = 8;
		Tile.Texture = Graph.ImportExternalTexture("Contract.Image",Image,ImageDesc,
			Used ? ERHITextureState::TransferSrc : ERHITextureState::Undefined);
		Tile.Region.MipLevel = 1;
		Tile.Region.DstOffset = {4,2,0};
		Tile.Region.Extent = {3,2,1};
		U64 Offset{};
		if (!Down.Open(Adv.Slot,B)) return false;
		if (!CaptureOnly)
		{
			if (!Up.Open(Adv.Slot,A) || A==B || Up.Cancel(B) || Down.Cancel(A)) return false;
			const auto Header = std::span(Bytes).first(8);
			const auto Payload = std::span(Bytes).subspan(8);
			auto Bad = Dst;
			Bad.Offset = UINT64_MAX-3;
			if (Up.Stage(A,Graph,Bad,Header,Offset) || Down.Stage(B,Graph,Dst,Header,Offset) ||
				Up.Capture(A,Graph,Dst,8,Offset) || !Up.Stage(A,Graph,Dst,Header,Offset) || Offset) return false;
			Bad = Dst;
			Bad.Offset += 4;
			Bad.Texture.Index = 7; // an invalid texture must not break buffer alias checks
			if (Up.Stage(A,Graph,Bad,Header,Offset)) return false;
			Bad = Tile;
			Bad.Region.DstOffset.Y = 3;
			if (Up.Stage(A,Graph,Bad,Payload,Offset) || Up.Stage(A,Graph,Tile,Header,Offset) ||
				!Up.Stage(A,Graph,Tile,Payload,Offset) || Offset != 8 ||
				Up.Stage(A,Graph,Dst,Header,Offset) || !Up.Record(A,Graph) || Up.Cancel(A)) return false;
		}
		if (!Down.Capture(B,Graph,Dst,8,Offset) || Offset ||
			!Down.Capture(B,Graph,Tile,24,Offset) || Offset != 8 ||
			!Down.Record(B,Graph) || Down.Cancel(B) || Down.Read(B,Bytes) || Down.Retire(B)) return false;
		Graph.OnFrameSubmitted([this](const FRHIFrameReceipt& Receipt)
		{
			if (Receipt.Epoch) Used = true;
		});
		return true;
	}
};

void Transfer(Test::FCaseContext& Context)
{
	FTransferFeature Feature;
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 2;
	Config.StartupModules = {"Paths","Config","Log","Platform","ShaderProgram","RHI","Render"};
	MAHO_TEST_REQUIRE(Context,Runtime.Initialize(Context.GetArgc(),Context.GetArgv(),Config));
	auto* Rhi = GetRHI();
	auto* Render = GetRenderService();
	auto* Library = GetShaderProgramLibrary();
	auto* Pool = Runtime.GetWorkerPool();
	auto* Tasks = Runtime.GetTaskSystem();
	using namespace Test::PlayerProcess;
	const auto File = GetExecutableDirectory() / "ShaderLibrary.bin";
	std::string Error;
	MAHO_TEST_REQUIRE(Context,Rhi && Render && Library && Pool && Tasks &&
		Library->LoadLibraryFromFile(WideToUtf8(File.wstring()),KShaderRevision,&Error) &&
		Rhi->InitializeForPlatform(Tasks->FramesInFlight(),Pool->GetParallelSlotCount()) &&
		Rhi->IsHeadless() && Render->Initialize(*Pool,Tasks->FramesInFlight()));
	const auto Uploads = Rhi->GetBlockingUploadCount();
	const auto Readbacks = Rhi->GetReadbackCount();
	const auto Waits = Rhi->GetWaitIdleCount();
	MAHO_TEST_REQUIRE(Context,Render->RegisterFeature(&Feature));
	const auto Submit = [&](bool Reject)
	{
		Feature.Reject = Reject;
		Feature.Valid = false;
		const auto Adv = Tasks->Advance(Tasks->Frame()+1);
		Render->BuildFrame(*Tasks,Adv);
		const auto Task = Render->GetLastSubmitTaskHandle();
		if (Task.IsValid()) Tasks->Wait(Task);
		const auto Receipt = Render->GetLastFrameReceipt();
		return Feature.Valid && (Reject ? Receipt.Epoch == 0 :
			(Task.IsValid() && Receipt.Epoch && Receipt.Slot==Adv.Slot &&
				Receipt.DeviceGeneration==Rhi->GetDeviceGeneration()));
	};
	MAHO_TEST_REQUIRE(Context,Submit(true) && !Feature.Used && !Feature.Down.Ready(Feature.B));
	const auto Rejected = Feature.B;
	for (std::size_t I=0; I<Feature.Bytes.size(); ++I) Feature.Bytes[I] = std::byte(I);
	const auto First = Feature.Bytes;
	MAHO_TEST_REQUIRE(Context,Submit(false) && Feature.Used);
	const auto A = Feature.A, B = Feature.B;
	for (auto& Value : Feature.Bytes) Value ^= std::byte{255};
	MAHO_TEST_REQUIRE(Context,Submit(false));
	MAHO_TEST_CHECK(Context,Rejected.Index==Feature.B.Index && Rejected.Generation!=Feature.B.Generation);
	auto& Up = Feature.Up;
	auto& Down = Feature.Down;
	FTransferTicket Extra;
	FBytes Out(32);
	MAHO_TEST_REQUIRE(Context,Until([&]{return Rhi->PollFrameEpochs() && Down.Ready(Feature.B);}));
	MAHO_TEST_CHECK(Context,!Down.Open(0,Extra) && !Up.Open(0,Extra) && !Down.Read(Rejected,Out));
	MAHO_TEST_CHECK(Context,!Down.Read(B,Out,UINT64_MAX) && !Down.Read(A,Out) && !Up.Read(A,Out));
	MAHO_TEST_REQUIRE(Context,Down.Read(Feature.B,Out) && Out==Feature.Bytes && Down.Retire(Feature.B));
	MAHO_TEST_REQUIRE(Context,Down.Read(B,Out) && Out==First && Down.Retire(B));
	MAHO_TEST_CHECK(Context,!Down.Read(B,Out) && !Down.Retire(B) && Up.Retire(A) && Up.Retire(Feature.A));
	MAHO_TEST_CHECK(Context,Up.Open(0,Extra) && Up.Cancel(Extra) && !Up.Cancel(Extra));
	Feature.CaptureOnly = true;
	MAHO_TEST_REQUIRE(Context,Submit(false));
	MAHO_TEST_REQUIRE(Context,Until([&]{return Rhi->PollFrameEpochs() && Down.Ready(Feature.B);}));
	MAHO_TEST_CHECK(Context,Down.Read(Feature.B,Out) && Out==Feature.Bytes && Down.Retire(Feature.B));
	MAHO_TEST_CHECK(Context,Uploads==Rhi->GetBlockingUploadCount() && Readbacks==Rhi->GetReadbackCount() &&
		Waits==Rhi->GetWaitIdleCount());
	MAHO_TEST_REQUIRE(Context,Render->UnregisterFeature(&Feature) && Feature.Closed);
	Render->Shutdown();
	MAHO_TEST_CHECK(Context,!Rhi->GetLiveResourceCount());
	Rhi->ShutdownDevice();
	MAHO_TEST_CHECK(Context,!Rhi->GetLastReclaimedLeakCount() &&
		!Rhi->GetValidationErrorCount() && !Rhi->GetValidationWarningCount());
}
} // namespace

MAHO_TEST_CASE("PageStreaming.IO", IO)
MAHO_TEST_CASE("PageStreaming.Tickets", Tickets)
MAHO_TEST_CASE("PageStreaming.Transfer", Transfer)
