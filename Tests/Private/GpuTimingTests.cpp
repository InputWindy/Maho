/// Timestamp ownership follows accepted GPU submissions, including the last slot before drain.
#include "TestFramework.h"

#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <cmath>
#include <thread>

namespace
{
using namespace Maho;
using U32 = std::uint32_t;
using U64 = std::uint64_t;
constexpr std::size_t KSlots = 3;

void Arithmetic(Test::FCaseContext& Context)
{
	U32 Count = 1;
	MAHO_TEST_CHECK(Context, TimestampQueryCount(0, Count) && Count == 0);
	MAHO_TEST_CHECK(Context, TimestampQueryCount(65, Count) && Count == 130);
	MAHO_TEST_CHECK(Context, TimestampQueryCount(UINT32_MAX / 2, Count) && Count == UINT32_MAX - 1);
	for (U64 Passes : {U64{1} << 31, U64{1} << 63, U64{UINT64_MAX}})
	{
		Count = 1;
		MAHO_TEST_CHECK(Context, !TimestampQueryCount(Passes, Count) && !Count);
	}

	U64 Delta{};
	for (U32 Width = 1; Width <= 64; ++Width)
	{
		const U64 Maximum = UINT64_MAX >> (64 - Width);
		MAHO_TEST_CHECK(Context, TimestampDelta(Maximum, 0, Width, Delta) && Delta == 1);
		MAHO_TEST_CHECK(Context, TimestampDelta(0, Maximum, Width, Delta) && Delta == Maximum);
		MAHO_TEST_CHECK(Context, TimestampDelta(Maximum, Maximum, Width, Delta) && !Delta);
	}
	MAHO_TEST_CHECK(Context, TimestampDelta(0xffff'ffff'ffff'fff0ull, 0x21, 36, Delta) && Delta == 49);
	for (U32 Width : {0u, 65u, UINT32_MAX})
	{
		Delta = 1;
		MAHO_TEST_CHECK(Context, !TimestampDelta(1, 2, Width, Delta) && !Delta);
	}
}

bool Same(const FRHIFrameReceipt& A, const FRHIFrameReceipt& B)
{
	return A.DeviceGeneration == B.DeviceGeneration && A.Slot == B.Slot && A.Epoch == B.Epoch;
}

bool Cleared(const FRHITimestampSnapshot& Snapshot)
{
	return Same(Snapshot.Receipt, {}) && !Snapshot.Capacity && !Snapshot.ValidBits &&
		!Snapshot.PeriodNs && Snapshot.Ticks.empty() && Snapshot.Available.empty();
}

struct FDevice
{
	FEngineRuntime Runtime;
	IRHI* Rhi{};
	IRHITimestampsV1* Timer{};
	U64 Waits{}, Reads{}, Uploads{};

	bool Open(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.FramesInFlight = KSlots;
		Config.NumWorkers = 3;
		Config.StartupModules = {"Paths", "Config", "Log", "Platform", "ShaderProgram", "RHI", "Render"};
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config)) return false;
		Rhi = GetRHI();
		Timer = GetRHITimestamps();
		return Rhi && Timer && Runtime.GetWorkerPool() && Start();
	}

	bool Start()
	{
		if (!Rhi->InitializeForPlatform(KSlots, Runtime.GetWorkerPool()->GetParallelSlotCount()) ||
			!Rhi->IsHeadless()) return false;
		Waits = Rhi->GetWaitIdleCount();
		Reads = Rhi->GetReadbackCount();
		Uploads = Rhi->GetBlockingUploadCount();
		return true;
	}

	bool Drain() const
	{
		const auto Epoch = Rhi->GetCurrentFrameEpoch();
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		do
		{
			if (!Rhi->PollFrameEpochs()) return false;
			if (Rhi->IsFrameEpochComplete(Epoch)) return true;
			std::this_thread::yield();
		} while (std::chrono::steady_clock::now() < Deadline);
		return false;
	}

	void NoStalls(Test::FCaseContext& Context) const
	{
		MAHO_TEST_CHECK(Context, Rhi->GetWaitIdleCount() == Waits && Rhi->GetReadbackCount() == Reads &&
			Rhi->GetBlockingUploadCount() == Uploads);
	}

	void Stop(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context, !Rhi->GetLiveResourceCount());
		Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context, !Rhi->GetDeviceGeneration() && !Rhi->GetLastReclaimedLeakCount());
		MAHO_TEST_CHECK(Context, !Rhi->GetValidationErrorCount() && !Rhi->GetValidationWarningCount());
	}
};

void Admission(Test::FCaseContext& Context)
{
	MAHO_TEST_CHECK(Context, !GetRHITimestamps() && !GetRenderTimings());
	FDevice D;
	MAHO_TEST_REQUIRE(Context, D.Open(Context));
	auto& R = *D.Rhi;
	auto Reserve = [&](U32 Count) { return D.Timer->ReserveTimestampQueries(&R, 0, Count); };
	const U32 Base = R.GetMaxTimestampQueriesPerSlot();
	MAHO_TEST_CHECK(Context, !Reserve(2) && R.GetTimestampPeriodNs() >= 0);
	MAHO_TEST_REQUIRE(Context, R.BeginFrameSlot(0));
	MAHO_TEST_CHECK(Context, !D.Timer->ReserveTimestampQueries(nullptr, 0, 2) &&
		!D.Timer->ReserveTimestampQueries(&R, KSlots, 2));
	MAHO_TEST_CHECK(Context, !Reserve(0) && !Reserve(1) && !Reserve(UINT32_MAX - 1));
	if (!Base)
	{
		MAHO_TEST_CHECK(Context, !Reserve(2) && !R.GetTimestampPeriodNs());
		FRHIFrameReceipt Empty;
		FRHITimestampSnapshot Unavailable;
		MAHO_TEST_REQUIRE(Context, R.SubmitFrameAndPresent(0, {}, {}, &Empty) && D.Drain());
		MAHO_TEST_CHECK(Context, !D.Timer->ReadTimestampSnapshot(&R, Empty, Unavailable) && Cleared(Unavailable));
		D.Stop(Context);
		return;
	}

	const auto Limit = D.Timer->TimestampQueryLimit(&R);
	MAHO_TEST_REQUIRE(Context, Limit > Base && !(Limit % 2) && Limit <= UINT32_MAX - 2);
	MAHO_TEST_CHECK(Context, !D.Timer->TimestampQueryLimit(nullptr) && !Reserve(Limit + 2));
	const auto Capacity = Reserve(Base + 2);
	MAHO_TEST_REQUIRE(Context, Capacity > Base && Reserve(2) == Capacity);
	MAHO_TEST_CHECK(Context, R.GetMaxTimestampQueriesPerSlot() == Base);
	MAHO_TEST_REQUIRE(Context, R.BeginFrameSlot(1));
	MAHO_TEST_CHECK(Context, D.Timer->ReserveTimestampQueries(&R, 1, 2) == Base);
	for (unsigned Attempt = 0; Attempt < 3; ++Attempt)
	{
		if (Attempt) MAHO_TEST_REQUIRE(Context, R.BeginFrameSlot(0));
		auto* List = R.AcquireCommandList(0, 0);
		MAHO_TEST_REQUIRE(Context, List);
		MAHO_TEST_CHECK(Context, !Reserve(Capacity + 2) && !Reserve(2));
		List->Begin();
		if (!Attempt) List->ResetTimestampQueries(Capacity - 1, 2);
		if (Attempt == 1) List->ResetTimestampQueries(UINT32_MAX, 2);
		if (Attempt == 2) List->WriteTimestamp(Capacity, true);
		List->End();
		const auto Handle = List->GetHandle();
		FRHIFrameReceipt Invalid;
		MAHO_TEST_CHECK(Context, !List->IsRecordingValid() &&
			!R.SubmitFrameAndPresent(0, std::span(&Handle, 1), {}, &Invalid));
		MAHO_TEST_CHECK(Context, !Invalid.Epoch && !R.GetCurrentFrameEpoch());
	}

	// Record the write first on another worker. Submitting in the wrong order, or writing
	// twice after a single reset, must fail before either list reaches the graphics queue.
	for (bool Duplicate : {false, true})
	{
		MAHO_TEST_REQUIRE(Context, R.BeginFrameSlot(0));
		auto* Write = R.AcquireCommandList(0, 1);
		auto* Reset = R.AcquireCommandList(0, 0);
		MAHO_TEST_REQUIRE(Context, Write && Reset);
		Write->Begin();
		Write->WriteTimestamp(0, true);
		Write->End();
		Reset->Begin();
		Reset->ResetTimestampQueries(0, 2);
		if (Duplicate) Reset->WriteTimestamp(0, false);
		Reset->End();
		MAHO_TEST_REQUIRE(Context, Write->IsRecordingValid() && Reset->IsRecordingValid());
		const auto Lists = Duplicate ? std::array{Reset->GetHandle(), Write->GetHandle()} :
			std::array{Write->GetHandle(), Reset->GetHandle()};
		FRHIFrameReceipt Invalid;
		MAHO_TEST_CHECK(Context, !R.SubmitFrameAndPresent(0, Lists, {}, &Invalid) &&
			!Invalid.Epoch && !R.GetCurrentFrameEpoch());
	}
	MAHO_TEST_REQUIRE(Context, R.BeginFrameSlot(0));
	FRHIFrameReceipt Empty;
	MAHO_TEST_REQUIRE(Context, R.SubmitFrameAndPresent(0, {}, {}, &Empty) && Empty.Epoch == 1 && D.Drain());
	FRHITimestampSnapshot Data;
	MAHO_TEST_CHECK(Context, !Reserve(2) && D.Timer->ReadTimestampSnapshot(&R, Empty, Data));
	MAHO_TEST_CHECK(Context, Same(Data.Receipt, Empty) && Data.Capacity == Capacity &&
		Data.Ticks.empty() && Data.Available.empty());
	D.NoStalls(Context);
	D.Stop(Context);
}

void Snapshot(Test::FCaseContext& Context)
{
	FDevice D;
	MAHO_TEST_REQUIRE(Context, D.Open(Context));
	auto& R = *D.Rhi;
	auto& Timer = *D.Timer;
	const auto Base = R.GetMaxTimestampQueriesPerSlot();
	FRHIFrameReceipt Old;
	for (U32 Cycle = 0; Cycle < 2; ++Cycle)
	{
		if (Cycle) MAHO_TEST_REQUIRE(Context, D.Start());
		MAHO_TEST_REQUIRE(Context, R.BeginFrameSlot(0));
		FRHIFrameReceipt Receipt;
		if (Base)
		{
			const auto Capacity = Timer.ReserveTimestampQueries(&R, 0, Base + 2);
			MAHO_TEST_REQUIRE(Context, Capacity > Base);
			auto* L = R.AcquireCommandList(0, 0);
			MAHO_TEST_REQUIRE(Context, L);
			L->Begin();
			L->ResetTimestampQueries(0, 2);
			L->ResetTimestampQueries(Base, 2);
			L->WriteTimestamp(0, false);
			L->WriteTimestamp(Base + 1, true);
			L->End();
			const auto Handle = L->GetHandle();
			MAHO_TEST_REQUIRE(Context, L->IsRecordingValid() &&
				R.SubmitFrameAndPresent(0, std::span(&Handle, 1), {}, &Receipt));
		}
		else MAHO_TEST_REQUIRE(Context, R.SubmitFrameAndPresent(0, {}, {}, &Receipt));
		MAHO_TEST_REQUIRE(Context, Receipt.Epoch == 1 && Receipt.DeviceGeneration != Old.DeviceGeneration && D.Drain());
		FRHITimestampSnapshot Data;
		for (const auto& Wrong : {Old, FRHIFrameReceipt{Receipt.DeviceGeneration, 1, 1},
			FRHIFrameReceipt{Receipt.DeviceGeneration, 2, 0}, FRHIFrameReceipt{Receipt.DeviceGeneration, 0, 0}})
		{
			Data.Receipt = Receipt;
			Data.Ticks.push_back(1);
			MAHO_TEST_CHECK(Context, !Timer.ReadTimestampSnapshot(&R, Wrong, Data) && Cleared(Data));
		}
		MAHO_TEST_CHECK(Context, !Timer.ReadTimestampSnapshot(nullptr, Receipt, Data));
		if (Base)
		{
			MAHO_TEST_REQUIRE(Context, Timer.ReadTimestampSnapshot(&R, Receipt, Data));
			MAHO_TEST_REQUIRE(Context, Same(Data.Receipt, Receipt) && Data.Ticks.size() == Base + 2 &&
				Data.Available.size() == Data.Ticks.size());
			// Reset but unwritten and untouched queries are unavailable, even on hardware returning a tick of zero.
			for (U32 I = 0; I < Base + 2; ++I)
				MAHO_TEST_CHECK(Context, bool(Data.Available[I]) == (!I || I == Base + 1));
			const auto Previous = Data;
			MAHO_TEST_REQUIRE(Context, R.BeginFrameSlot(0));
			MAHO_TEST_CHECK(Context, !Timer.ReadTimestampSnapshot(&R, Receipt, Data) && Cleared(Data));
			MAHO_TEST_REQUIRE(Context, Timer.ReadRetiredTimestampSnapshot(&R, Receipt, Data));
			MAHO_TEST_CHECK(Context, Same(Data.Receipt, Receipt) && Data.Ticks == Previous.Ticks &&
				Data.Available == Previous.Available);
			std::vector<U64> Values(Base + 2, UINT64_MAX);
			MAHO_TEST_REQUIRE(Context, R.ReadFrameTimestamps(0, Values) == Values.size());
			for (U32 I = 0; I < Values.size(); ++I)
				MAHO_TEST_CHECK(Context, Values[I] == (Data.Available[I] ? Data.Ticks[I] : 0));

			// Abandon this admission. The former occupant cannot become the outgoing frame twice.
			MAHO_TEST_REQUIRE(Context, R.BeginFrameSlot(0));
			MAHO_TEST_CHECK(Context, !Timer.ReadRetiredTimestampSnapshot(&R, Receipt, Data) && Cleared(Data));
		}
		else MAHO_TEST_CHECK(Context, !Timer.ReadTimestampSnapshot(&R, Receipt, Data));
		Old = Receipt;
		D.NoStalls(Context);
		D.Stop(Context);
		MAHO_TEST_CHECK(Context, !Timer.ReadTimestampSnapshot(&R, Old, Data) && Cleared(Data));
		MAHO_TEST_CHECK(Context, !Timer.ReadRetiredTimestampSnapshot(&R, Old, Data) && Cleared(Data));
	}
}

constexpr U32 KLongest = 257;
constexpr U32 KLanes = 3;
constexpr FRHIBufferDesc KOutput{KLongest * sizeof(U32), ERHIBufferUsage::TransferDst,
	ERHIMemoryUsage::GpuToCpu, "GpuTiming.Output"};

struct FGraph final : IRenderFeature
{
	FDevice Device;
	IRenderService* Render{};
	IRenderTimingsV1* Timing{};
	FTaskSystem* Tasks{};
	std::array<std::array<FRHIBufferHandle, KLanes>, KSlots> Outputs{};
	U32 Count{};
	bool Reject{}, Recorded{};

	std::string_view GetName() const noexcept override { return "GpuTiming"; }
	bool InitializeResources(IRenderService&, IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}

	bool Start(Test::FCaseContext& Context)
	{
		if (!Device.Open(Context)) return false;
		Render = GetRenderService();
		Timing = GetRenderTimings();
		Tasks = Device.Runtime.GetTaskSystem();
		if (!Render || !Timing || !Tasks || !GetRenderGraphPlan() ||
			!Render->Initialize(*Device.Runtime.GetWorkerPool(), KSlots) || !Render->RegisterFeature(this)) return false;
		for (auto& Slot : Outputs)
			for (auto& Out : Slot)
			{
				Out = Device.Rhi->CreateBuffer(KOutput);
				if (!Out.IsValid()) return false;
			}
		return true;
	}

	void Stop(Test::FCaseContext& Context)
	{
		Device.NoStalls(Context);
		Render->Shutdown();
		for (auto& Slot : Outputs)
			for (auto Out : Slot) Device.Rhi->DestroyBuffer(Out);
		Device.Stop(Context);
	}

	void SetupPasses(IRDGBuilder& G, const FFrameAdvance& Adv) override
	{
		if (Count > KLongest) return;
		std::array<FRDGBufferHandle, KLanes> Targets{};
		for (U32 Lane = 0; Lane < KLanes && Lane < Count; ++Lane)
		{
			Targets[Lane] = G.ImportExternalBuffer("Output", Outputs[Adv.Slot][Lane], KOutput,
				ERHIBufferState::TransferDst);
			if (!Targets[Lane].IsValid()) return;
		}

		// Three separate dependency chains can record concurrently. The two views deliberately
		// reuse the same name, swap order every frame and share a prefix and a suffix.
		const U32 First = Adv.Frame % 2 ? 7u : 19u;
		const U32 Second = Adv.Frame % 2 ? 19u : 7u;
		for (U32 I = 0; I < Count; ++I)
		{
			if (I == 1 && !Timing->SetTimingView(G, First)) return;
			if (I == Count / 2 && I && !Timing->SetTimingView(G, Second)) return;
			const bool Last = I + 1 == Count;
			if (Last && !Timing->SetTimingView(G, 0)) return;
			const auto B = Targets[I % KLanes];
			const auto Value = static_cast<U32>(Adv.Frame * KLongest + I);
			const auto Task = G.AddPass(Last ? "Tail" : "Work", [=](IRDGPassBuilder& Pass)
			{
				Pass.WriteBuffer(B, ERHIBufferState::TransferDst);
				return [=](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(B), I * sizeof(U32), sizeof(U32), Value);
				};
			});
			if (!Task.IsValid()) return;
		}
		Recorded = true;
		if (Reject) G.FailFrame();
	}

	FRHIFrameReceipt Run(U32 Passes, bool Refuse = false, U32 Forecast = 0)
	{
		Count = Passes;
		Reject = Refuse;
		Recorded = false;
		const auto Advance = Tasks->Advance(Tasks->Frame() + 1);
		GetRenderGraphPlan()->BuildPlannedFrame(*Tasks, Advance, {KLanes, 0, Forecast ? Forecast : Count});
		auto Handle = Render->GetLastSubmitTaskHandle();
		if (Handle.IsValid()) Tasks->Wait(Handle);
		return Render->GetLastFrameReceipt();
	}

	bool VerifyWrites(std::size_t Slot, U64 Frame, U32 Passes) const
	{
		for (U32 Lane = 0; Lane < KLanes && Lane < Passes; ++Lane)
		{
			std::array<U32, KLongest> Values{};
			if (!Device.Rhi->ReadbackBuffer(Outputs[Slot][Lane], std::as_writable_bytes(std::span(Values))))
				return false;
			for (U32 I = Lane; I < Passes; I += KLanes)
				if (Values[I] != Frame * KLongest + I) return false;
		}
		return true;
	}

	bool Stale(FRHIFrameReceipt Receipt) const
	{
		FRDGTimingSnapshot Data;
		Data.FrameNumber = 1;
		Data.Passes.emplace_back();
		Data.Queries.Ticks.push_back(2);
		return !Timing->ReadGpuTimings(Receipt, Data) && !Data.FrameNumber &&
			Data.Passes.empty() && Cleared(Data.Queries);
	}
};

bool VerifySnapshot(FGraph& G, FRHIFrameReceipt Receipt, U64 Frame, U32 Passes, FRDGTimingSnapshot& Output)
{
	if (!G.VerifyWrites(Receipt.Slot, Frame, Passes)) return false;
	if (!G.Device.Rhi->GetMaxTimestampQueriesPerSlot()) return G.Stale(Receipt);

	FRHITimestampSnapshot Raw;
	if (!G.Timing->ReadGpuTimings(Receipt, Output) ||
		!G.Device.Timer->ReadTimestampSnapshot(G.Device.Rhi, Receipt, Raw)) return false;
	const auto& Q = Output.Queries;
	if (Output.FrameNumber != Frame || !Same(Q.Receipt, Receipt) || !Same(Raw.Receipt, Receipt) ||
		Output.Passes.size() != Passes || Q.Ticks.size() != Passes * 2 || Q.Available.size() != Q.Ticks.size() ||
		Q.Capacity < Q.Ticks.size() || Q.Capacity != Raw.Capacity || Q.Ticks != Raw.Ticks ||
		Q.Available != Raw.Available || !Q.ValidBits || Q.ValidBits > 64 || Q.ValidBits != Raw.ValidBits ||
		Q.PeriodNs != G.Device.Rhi->GetTimestampPeriodNs() || !(Q.PeriodNs > 0)) return false;
	for (U32 I = 0; I < Passes; ++I)
	{
		if (!Q.Available[2 * I] || !Q.Available[2 * I + 1]) return false;
		const auto& Pass = Output.Passes[I];
		if (Pass.PassName != (I == Passes - 1 ? "Tail" : "Work")) return false;
		const auto View = (!I || I == Passes - 1) ? 0u :
			((I < Passes / 2) == bool(Frame % 2) ? 7u : 19u);
		if (Pass.View != View) return false;
	}
	return true;
}

bool Legacy(IRenderService& Render, const FRDGTimingSnapshot& Previous)
{
	std::vector<FRDGPassGpuTiming> Timings;
	if (Render.GetLastFrameGpuTimings(Timings) != !Previous.Passes.empty() ||
		Timings.size() != Previous.Passes.size()) return false;
	const auto& Q = Previous.Queries;
	for (std::size_t I = 0; I < Timings.size(); ++I)
	{
		const auto& T = Timings[I];
		U64 Ticks{};
		if (T.FrameNumber != Previous.FrameNumber || T.PassName != Previous.Passes[I].PassName ||
			!TimestampDelta(Q.Ticks[2 * I], Q.Ticks[2 * I + 1], Q.ValidBits, Ticks)) return false;
		const double Expected = static_cast<double>(Ticks) * Q.PeriodNs / 1.0e6;
		if (!std::isfinite(T.DurationMs) || T.DurationMs != Expected) return false;
	}
	return true;
}

void Graph(Test::FCaseContext& Context)
{
	FGraph G;
	MAHO_TEST_REQUIRE(Context, G.Start(Context));
	std::array<FRDGTimingSnapshot, KSlots> Previous{};
	std::array<FRHIFrameReceipt, KSlots> Receipts{};
	constexpr U32 Lengths[][KSlots]{{5, 64, 127}, {KLongest, 65, 0}, {2, 173, 128}};
	U64 Frame{};
	for (const auto& Round : Lengths)
	{
		for (U32 I = 0; I < KSlots; ++I)
		{
			const auto R = G.Run(Round[I]);
			++Frame;
			MAHO_TEST_REQUIRE(Context, G.Recorded && R.Epoch == Frame && R.Slot == G.Tasks->Slot());
			MAHO_TEST_CHECK(Context, G.Stale(Receipts[I]) && Legacy(*G.Render, Previous[I]));
			Receipts[I] = R;
		}

		// Read the final frame first. There must be no auxiliary submission to recover the tail.
		MAHO_TEST_REQUIRE(Context, G.Device.Drain());
		for (std::size_t I = KSlots; I-- > 0;)
		{
			const auto R = Receipts[I];
			const auto Before = Previous[I].Queries.Capacity;
			MAHO_TEST_CHECK(Context, G.Stale({R.DeviceGeneration + 1, R.Epoch, R.Slot}));
			MAHO_TEST_CHECK(Context, G.Stale({R.DeviceGeneration, R.Epoch, (R.Slot + 1) % KSlots}));
			MAHO_TEST_CHECK(Context, G.Stale({R.DeviceGeneration, R.Epoch + 1, R.Slot}));
			MAHO_TEST_REQUIRE(Context, VerifySnapshot(G, R, Frame - KSlots + I + 1, Round[I], Previous[I]));
			MAHO_TEST_CHECK(Context, Previous[I].Queries.Capacity >= Before);
		}
		MAHO_TEST_CHECK(Context, G.Device.Rhi->GetCurrentFrameEpoch() == Frame);
	}
	// An inflated forecast may exceed the addressable command lists. Time every real pass.
	const auto Limit = G.Device.Timer->TimestampQueryLimit(G.Device.Rhi);
	const auto Final = G.Run(3, false, Limit / 2 + 1);
	FRDGTimingSnapshot Last;
	MAHO_TEST_REQUIRE(Context, G.Recorded && Final.Epoch == Frame + 1 && G.Device.Drain() &&
		VerifySnapshot(G, Final, Frame + 1, 3, Last));
	MAHO_TEST_CHECK(Context, Last.Queries.Capacity == Limit);
	G.Stop(Context);
}

void Refusal(Test::FCaseContext& Context)
{
	FGraph G;
	MAHO_TEST_REQUIRE(Context, G.Start(Context));
	FRDGTimingSnapshot Outgoing;
	const auto First = G.Run(73);
	MAHO_TEST_REQUIRE(Context, G.Recorded && First.Epoch == 1 && G.Device.Drain() &&
		VerifySnapshot(G, First, 1, 73, Outgoing));
	for (U32 I = 0; I < KSlots; ++I)
	{
		const auto R = G.Run(KLongest, true);
		MAHO_TEST_REQUIRE(Context, G.Recorded && !R.Epoch && G.Stale(R) && G.Device.Rhi->GetCurrentFrameEpoch() == 1);
		if (I == KSlots - 1) MAHO_TEST_CHECK(Context, G.Stale(First) && Legacy(*G.Render, Outgoing));
	}

	for (U32 I = 0; I < KSlots; ++I)
	{
		const U32 Passes = I == 0 ? KLongest : I;
		const auto R = G.Run(Passes);
		MAHO_TEST_REQUIRE(Context, G.Recorded && R.Epoch == I + 2 && G.Device.Drain());
		MAHO_TEST_CHECK(Context, Legacy(*G.Render, {}));
		FRDGTimingSnapshot Retry;
		MAHO_TEST_REQUIRE(Context, VerifySnapshot(G, R, G.Tasks->Frame(), Passes, Retry));
	}
	G.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("GpuTiming.Arithmetic", Arithmetic)
MAHO_TEST_CASE("GpuTiming.Admission", Admission)
MAHO_TEST_CASE("GpuTiming.Snapshot", Snapshot)
MAHO_TEST_CASE("GpuTiming.Graph", Graph)
MAHO_TEST_CASE("GpuTiming.Refusal", Refusal)
