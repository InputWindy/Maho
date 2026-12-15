/// @file Step-gated data preparation, fairness, and measured Core task feedback.
#include "TestFramework.h"

#include <GameWorld/SimulationBudget.h>
#include <Core/Memory/Memory.h>
#include <Core/Task/TaskSystem.h>
#include <WorldPartition/WorldSpace.h>

#include <array>
#include <cmath>
#include <format>
#include <numeric>
#include <thread>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = EPreparationType;
using S = EPreparationSampleType;
using FGroup = std::span<const FPreparationTicket>;

bool Current(const FPreparationTicket& T) { return T.Revision == 1; }
bool Accept(FGroup) { return true; }

void CheckLifecycle(FContext& C)
{
	FPreparationQueue Q(2, 2), Other(1, 2);
	FPreparationTicket T, Foreign, Spare;
	const FPreparationWork Work{ 4, 1, 8, 5 };
	MAHO_TEST_CHECK(C, Q.Enqueue({}, T) == E::Invalid && Q.Check(8, Current) == E::Idle);
	MAHO_TEST_REQUIRE(C, Q.Enqueue(Work, T) == E::Accepted && Other.Enqueue(Work, Foreign) == E::Accepted);
	MAHO_TEST_CHECK(C, !Q.Cancel(Foreign) && !Other.Inspect(T) && Q.Enqueue(Work, Spare) == E::Duplicate);
	const auto Prepare = [&](const auto& Ticket, auto, auto)
	{
		MAHO_TEST_CHECK(C, !Q.Cancel(Ticket) && Q.Check(8, Current) == E::Busy && Q.Enqueue(Work, Spare) == E::Busy);
		return true;
	};
	MAHO_TEST_CHECK(C, Q.Pump({ 2, 0 }, Current, Prepare).Status == E::Invalid);
	MAHO_TEST_CHECK(C, Q.Pump({ 0, 4 }, Current, Prepare).RemainingUnits == 5);
	MAHO_TEST_REQUIRE(C, Q.Pump({ 2, 2 }, Current, Prepare).Units == 2);
	MAHO_TEST_CHECK(C, Q.Inspect(T)->Cursor == 2);
	const auto Failed = Q.Pump({ 5, 2 }, Current, [](const auto&, auto, auto) { return false; });
	MAHO_TEST_CHECK(C, Failed.Status == E::Failed && Failed.Units == 0 && Q.Inspect(T)->Cursor == 2);
	try
	{
		(void)Q.Pump({ 3, 2 }, Current, [](const auto&, auto, auto) -> bool { throw std::runtime_error("source"); });
		MAHO_TEST_CHECK(C, false);
	}
	catch (const std::runtime_error&) { MAHO_TEST_CHECK(C, Q.Inspect(T)->Cursor == 2); }
	const auto Cancelled = T;
	MAHO_TEST_REQUIRE(C, Q.Cancel(T) && Q.Enqueue(Work, T) == E::Accepted);
	MAHO_TEST_CHECK(C, !Q.Cancel(Cancelled) && !Q.Inspect(Cancelled) && Q.Inspect(T)->Cursor == 0);

	bool Valid = true;
	auto Live = [&](const auto&) { return Valid; };
	const auto Invalidated = Q.Pump({ 5, 3 }, Live, [&](const auto&, auto, auto) { Valid = false; return true; });
	MAHO_TEST_CHECK(C, Invalidated.Status == E::Stale && Q.Inspect(T)->Cursor == 0);
	MAHO_TEST_CHECK(C, Q.Check(8, Current) == E::Stale && !Q.Cancel(T) && !Q.Reopen(7));
	MAHO_TEST_REQUIRE(C, Q.Reopen(8) && Q.Cancel(T) && Q.Enqueue(Work, T) == E::Accepted);
	MAHO_TEST_REQUIRE(C, Q.Pump({ 5, 2 }, Current, Prepare).Status == E::Ready);
	MAHO_TEST_CHECK(C, Q.Publish(8, Live, Accept) == E::Stale && Q.Publish(8, Current, Accept) == E::Stale);
	MAHO_TEST_REQUIRE(C, Q.Reopen(8) && Q.Cancel(T) && Q.Enqueue(Work, T) == E::Accepted);
	MAHO_TEST_CHECK(C, Q.Check(9, Current) == E::WrongStep && Q.Check(8, Current) == E::Pending);
	MAHO_TEST_CHECK(C, Q.Enqueue({ 1, 1, 8, 1 }, Spare) == E::Frozen && Q.Enqueue({ 1, 1, 7, 1 }, Spare) == E::Frozen);
	MAHO_TEST_REQUIRE(C, Q.Enqueue({ 1, 1, 9, 1, 1 }, Spare) == E::Accepted);
	MAHO_TEST_CHECK(C, Q.Enqueue({ 9, 1, 11, 2 }, Foreign) == E::Full && Q.Size() == 2);
	MAHO_TEST_CHECK(C, Q.Pump({ 1, 1 }, Current, Prepare).Units == 1 && Q.Inspect(Spare)->Cursor == 1);
	MAHO_TEST_CHECK(C, Q.Publish(9, Current, Accept) == E::WrongStep);
	MAHO_TEST_CHECK(C, Q.Pump({ 5, 3 }, Current, Prepare).Status == E::Ready);
	MAHO_TEST_CHECK(C, Q.Publish(8, Current, [&](FGroup Jobs)
	{
		MAHO_TEST_CHECK(C, Jobs.size() == 1 && Jobs.front() == T && !Q.Reopen(8));
		return false;
	}) == E::Failed);
	MAHO_TEST_CHECK(C, Q.Pump({ 8, 1 }, Current, Prepare).Batches == 0 && Q.Size() == 2);
	MAHO_TEST_REQUIRE(C, Q.Publish(8, Current, Accept) == E::Published && Q.NextStep() == 9);
	MAHO_TEST_CHECK(C, Q.Enqueue(Work, T) == E::WrongStep && Q.Publish(9, Current, Accept) == E::Published);
	MAHO_TEST_CHECK(C, Q.NextStep() == 0 && Q.Publish(9, Current, Accept) == E::Idle);
}

void CheckAging(FContext& C)
{
	FPreparationQueue Q(4, 3);
	std::array<FPreparationTicket, 4> Tickets{};
	for (std::uint32_t I = 0; I < Tickets.size(); ++I)
	{
		MAHO_TEST_REQUIRE(C, Q.Enqueue({ I + 1, 1, 1, 100, I }, Tickets[I]) == E::Accepted);
	}
	const auto Run = [](const auto&, auto, auto) { return true; };
	MAHO_TEST_REQUIRE(C, Q.Pump({ 3, 1 }, Current, Run).Units == 3 && Q.Inspect(Tickets.back())->Cursor == 3);
	const auto R = Q.Pump({ 3, 1 }, Current, Run);
	MAHO_TEST_CHECK(C, R.Promotions == 3 && R.MaxWaitBatches == 5);
	for (const auto& T : Tickets) { MAHO_TEST_CHECK(C, Q.Inspect(T)->Cursor > 0); }
}

// Compare the indexed path to independent linear selection across failed
// batches, staggered completions, ticket reuse and changed priorities.
void CheckSelection(FContext& C)
{
	constexpr std::uint32_t N = 53, Threshold = 7;
	FPreparationQueue Q(N, Threshold);
	std::array<FPreparationTicket, N> Items{};
	std::array<std::uint32_t, N> Wait{}, Done{};
	for (auto I = N; I; --I)
	{
		MAHO_TEST_REQUIRE(C, Q.Enqueue({ I, 1, 2, I % 13 + 1, I % 9 }, Items[I - 1]) == E::Accepted);
	}
	for (std::uint32_t Round = 1; Round <= N * 32; ++Round)
	{
		if (Round % 17 == 0)
		{
			const auto I = Round % N;
			MAHO_TEST_REQUIRE(C, Q.Cancel(Items[I]) && Q.Enqueue({ I + 1, 1, 2, 3, 11 }, Items[I]) == E::Accepted);
			Wait[I] = Done[I] = 0;
		}
		auto Best = N;
		for (std::uint32_t I = 0; I < N; ++I)
		{
			if (Done[I] == Items[I].Units) { continue; }
			const auto Score = [&](auto J)
			{
				return Wait[J] < Threshold ? std::pair{ false, Items[J].Urgency } : std::pair{ true, Wait[J] };
			};
			if (Best == N || Score(I) > Score(Best)) { Best = I; }
		}
		if (Best == N)
		{
			MAHO_TEST_CHECK(C, Q.Publish(2, Current, Accept) == E::Published);
			return;
		}
		const bool Success = Round % 5 != 0;
		const auto R = Q.Pump({ 1, 1 }, Current, [&](const auto& T, auto Begin, auto Count)
		{
			MAHO_TEST_CHECK(C, T == Items[Best] && Begin == Done[Best] && Count == 1);
			return Success;
		});
		MAHO_TEST_REQUIRE(C, R.Batches == 1 && R.Units == static_cast<std::uint32_t>(Success));
		if (Success) { ++Done[Best]; }
		for (std::uint32_t I = 0; I < N; ++I)
		{
			Wait[I] = I == Best || Done[I] == Items[I].Units ? 0 : Wait[I] + 1;
			MAHO_TEST_CHECK(C, Q.Inspect(Items[I])->WaitBatches == Wait[I]);
		}
	}
	MAHO_TEST_CHECK(C, false);
}

struct FGridBatch
{
	std::vector<FVec3d> Points;
	std::vector<FWorldCell3d> Staging, Published;

	explicit FGridBatch(std::size_t Count) : Points(Count), Staging(Count)
	{
		for (std::size_t I = 0; I < Count; ++I)
		{
			const auto N = static_cast<double>(I);
			Points[I] = { N * 256, -N * 256 - 0.25, 256e9 + N * 256 };
		}
	}

	bool Verify() const
	{
		if (Published.size() != Points.size()) { return false; }
		for (std::size_t I = 0; I < Published.size(); ++I)
		{
			const auto N = static_cast<std::int64_t>(I);
			if (Published[I] != FWorldCell3d{ N, -N - 1, 1000000000 + N }) { return false; }
		}
		return true;
	}
};

void CheckBudget(FContext& C, FPreparationBudget Budget)
{
	constexpr std::uint32_t Rows = 4099;
	FGridBatch Grid(Rows * 3);
	const auto Before = FMemory::CaptureSnapshot();
	FPreparationQueue Q(3, 4);
	const auto Reserved = FMemory::CaptureSnapshot();
	std::array<FPreparationTicket, 3> Tickets{};
	std::array<std::uint32_t, 3> Done{};
	for (const auto Id : { 2u, 3u, 1u })
	{
		MAHO_TEST_REQUIRE(C, Q.Enqueue({ Id, 1, 17, Rows, Id }, Tickets[Id - 1]) == E::Accepted);
	}
	std::uint32_t Calls{}, Frames{};
	std::int64_t TotalUs{};
	const auto Publish = [&](FGroup Jobs)
	{
		++Calls;
		if (!std::equal(Jobs.begin(), Jobs.end(), Tickets.begin(), Tickets.end())) { return false; }
		Grid.Published.swap(Grid.Staging);
		return true;
	};
	while (Q.Check(17, Current) == E::Pending)
	{
		MAHO_TEST_REQUIRE(C, Q.Publish(17, Current, Publish) == E::Pending && Calls == 0 && Grid.Published.empty());
		const auto R = Q.Pump(Budget, Current, [&](const FPreparationTicket& T, auto Begin, auto Count)
		{
			if (Done[T.Id - 1] != Begin || !Count || Count > Budget.BatchUnits || Count > Rows - Begin) { return false; }
			const auto First = (T.Id - 1) * Rows + Begin;
			for (auto I = First; I < First + Count; ++I)
			{
				if (!TryWorldCell({}, Grid.Points[I], Grid.Staging[I])) { return false; }
			}
			Done[T.Id - 1] += Count;
			return true;
		});
		MAHO_TEST_REQUIRE(C, R.Units && R.Units <= Budget.FrameUnits && R.MaxBatch <= Budget.BatchUnits);
		MAHO_TEST_REQUIRE(C, ++Frames <= Rows * 3 && R.Status != E::Failed);
		TotalUs += R.ElapsedUs;
	}
	MAHO_TEST_REQUIRE(C, Q.Publish(17, Current, Publish) == E::Published && Calls == 1 && Grid.Verify());
	MAHO_TEST_CHECK(C, Q.Publish(17, Current, Publish) == E::Idle && Calls == 1);
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(C, Reserved.TotalAllocCount == After.TotalAllocCount);
	C.Report(std::format("grid step=17 units={} batch={} frames={} prepare_us={} reserved_bytes={} hot_allocs={}",
		Budget.FrameUnits, Budget.BatchUnits, Frames, TotalUs, Reserved.TotalCurrentBytes - Before.TotalCurrentBytes,
		After.TotalAllocCount - Reserved.TotalAllocCount));
}

void CheckFeedback(FContext& C)
{
	constexpr FTaskHandle Handle{ 5, 7 };
	FPreparationFeedback Model(12, 3, 0.5, 1000);
	FTaskTraceCaptureStatus Capture;
	FTaskTraceSpanRecord Span;
	Span.Id = (7ull << 32) | 5;
	Span.DurationUs = 40;
	Span.Frame = 1;
	const auto Feed = [&](std::uint64_t Frame)
	{
		return Model.Observe(Capture, { &Span, 1 }, Frame, Span.Frame, Handle, 10);
	};
	MAHO_TEST_CHECK(C, Model.Suggest(1, 100, 64) == 12 && Feed(1) == S::Accepted && Feed(1) == S::Stale);
	MAHO_TEST_CHECK(C, Model.Suggest(2, 100, 64) == 25 && Model.Suggest(2, 1, 64) == 1);
	Span.Frame = 2;
	Span.DurationUs = 160;
	MAHO_TEST_REQUIRE(C, Feed(2) == S::Accepted && Model.CostUs(2) == 10 && Model.Suggest(2, 100, 64) == 6);
	MAHO_TEST_CHECK(C, Model.Suggest(2, 15, 64, false) == 0);
	Span.Frame = 3;
	Capture.bTruncated = true;
	MAHO_TEST_CHECK(C, Feed(3) == S::Truncated);
	Capture.bTruncated = false;
	Span.Category = ETraceSpanCategoryType::Wait;
	MAHO_TEST_CHECK(C, Feed(3) == S::Missing);
	Span.Category = ETraceSpanCategoryType::Task;
	const std::array Repeated{ Span, Span };
	MAHO_TEST_CHECK(C, Model.Observe(Capture, Repeated, 3, 3, Handle, 10) == S::Ambiguous);
	MAHO_TEST_CHECK(C, Model.Observe(Capture, Repeated, 3, 3, { 5, 8 }, 10) == S::Missing);
	MAHO_TEST_CHECK(C, Model.Observe(Capture, Repeated, 3, 3, Handle, 0) == S::Invalid);
	for (const auto Duration : { -1, 0, 1001 })
	{
		Span.DurationUs = Duration;
		MAHO_TEST_CHECK(C, Feed(3) == S::Invalid && Model.CostUs(3) == 10);
	}
	Span.DurationUs = 20;
	MAHO_TEST_CHECK(C, Feed(2) == S::Invalid && Feed(7) == S::Stale && Model.CostUs(6) == 0);
	MAHO_TEST_CHECK(C, Model.Suggest(6, 100, 64) == 12 && Model.Suggest(6, 0, 64) == 0);
	Span.Frame = 7;
	MAHO_TEST_CHECK(C, Model.Observe(Capture, { &Span, 1 }, 7, 7, Handle, 10, 19) == S::Invalid);
	MAHO_TEST_CHECK(C, Model.Observe(Capture, { &Span, 1 }, 7, 7, Handle, 10, 26) == S::Accepted);
	MAHO_TEST_CHECK(C, Model.OverheadUs(7) == 6 && Model.CostUs(7) == 2 && Model.Suggest(7, INT64_MAX, 64) == 64);
	MAHO_TEST_CHECK(C, Model.Suggest(7, 10, 64) == 2 && Model.Suggest(7, 7, 64, false) == 0);
	// Deliberately cross a clock tick in a non-preemptible callback.
	FPreparationQueue Q(1, 1);
	FPreparationTicket Ticket;
	MAHO_TEST_REQUIRE(C, Q.Enqueue({ 1, 1, 1, 10 }, Ticket) == E::Accepted);
	const auto R = Q.Pump({ 10, 10, 1, 7, &Model }, Current, [](const auto&, auto, auto)
	{
		const auto Begin = FTaskTrace::NowMicros();
		while (FTaskTrace::NowMicros() == Begin) { std::this_thread::yield(); }
		return true;
	});
	MAHO_TEST_CHECK(C, R.TimedOut && R.Units == 1 && R.Batches == 1 && R.RemainingUnits == 9);
}

void CheckScale(FContext& C, std::uint32_t Jobs)
{
	constexpr std::uint32_t Calls = 128, Frame = 256, Total = Calls * Frame;
	const auto Base = FMemory::CaptureSnapshot();
	FPreparationQueue Q(Jobs, 16);
	const auto Reserved = FMemory::CaptureSnapshot();
	std::array<std::int64_t, Calls> Times{};
	const auto NoOp = [](const auto&, auto, auto) { return true; };
	for (const auto Sparse : { false, true })
	{
		const auto Step = Sparse ? 2u : 1u;
		FPreparationTicket Ticket;
		const auto Start = FTaskTrace::NowMicros();
		for (std::uint32_t I = 1; I <= Jobs; ++I)
		{
			const auto Units = Sparse ? (I == Jobs ? Total + 1 : 1) : Total / Jobs;
			MAHO_TEST_REQUIRE(C, Q.Enqueue({ I, 1, Step, Units }, Ticket) == E::Accepted);
		}
		const auto Enqueued = FTaskTrace::NowMicros();
		const auto Before = FMemory::CaptureSnapshot();
		// All jobs initially have equal urgency. In the sparse run, only the last remains after warmup.
		if (Sparse)
		{
			MAHO_TEST_REQUIRE(C, Q.Pump({ Jobs, 1 }, Current, NoOp).RemainingUnits == Total && Q.Inspect(Ticket)->Cursor == 1);
		}
		std::uint64_t Wait{};
		for (auto& Time : Times)
		{
			const auto Result = Q.Pump({ Frame, 1 }, Current, NoOp);
			MAHO_TEST_REQUIRE(C, Result.Batches == Frame && Result.Units == Frame);
			Wait = (std::max)(Wait, Result.MaxWaitBatches);
			Time = Result.ElapsedUs;
		}
		MAHO_TEST_CHECK(C, Wait < 16 + Jobs);
		const auto Ready = FTaskTrace::NowMicros();
		MAHO_TEST_REQUIRE(C, Q.Publish(Step, Current, Accept) == E::Published);
		const auto Published = FTaskTrace::NowMicros();
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(C, After.TotalAllocCount == Before.TotalAllocCount);
		std::sort(Times.begin(), Times.end());
		C.Report(std::format("jobs={} active={} reserved_bytes={} enqueue_us={} publish_us={} max_wait={} "
			"ns_per_batch={:.1f} 256_batches_us[p50,p99,max]={},{},{}",
			Jobs, Sparse ? 1 : Jobs, Reserved.TotalCurrentBytes - Base.TotalCurrentBytes, Enqueued - Start,
			Published - Ready, Wait, 1000.0 * std::accumulate(Times.begin(), Times.end(), 0ll) / Total,
			Times[Calls / 2], Times[Calls - 2], Times.back()));
	}
}

#if MAHO_WITH_TRACE
void CheckTasks(FContext& C)
{
	auto& Trace = GetTaskTrace();
	FWorkerPool Pool(2);
	FTaskSystem Tasks(Pool);
	FPreparationQueue Q(1, 1);
	FPreparationFeedback Model(32, 4, 0.5, 1000000);
	std::vector<FTaskTraceSpanRecord> Spans;
	std::uint64_t Frame{}, TicketStep{ 1 };
	constexpr std::uint32_t Units = 8192;
	for (const std::uint32_t PointsPerUnit : { 32u, 256u, 32u })
	{
		FGridBatch Grid(Units * PointsPerUnit);
		FPreparationTicket Ticket;
		const auto Step = TicketStep++;
		MAHO_TEST_REQUIRE(C, Q.Enqueue({ 1, 1, Step, Units }, Ticket) == E::Accepted);
		std::vector<std::int64_t> Times;
		std::uint32_t Samples{}, Timeouts{}, Attempts{}, Predictions{};
		std::int64_t SpanUs{}, Overrun{}, CopyUs{};
		double AbsoluteError{}, PredictedUs{};
		while (Q.Check(Step, Current) == E::Pending)
		{
			Trace.BeginCaptureWindow({ 1, 0, 4096, 4096, 4096 });
			(void)Tasks.Advance(++Frame);
			FTaskHandle First;
			std::uint32_t SampleUnits{};
			const auto Execute = [&](const auto&, std::uint32_t Begin, std::uint32_t Count)
			{
				const auto Offset = Begin * PointsPerUnit;
				const auto Size = Count * PointsPerUnit;
				bool Success = true;
				const auto Handle = Tasks.AddTask("World.CellKeys", [&](FTaskBuilder& Builder)
				{
					const auto Input = Builder.ReadSpan(std::span(Grid.Points).subspan(Offset, Size));
					const auto Output = Builder.WriteSpan(std::span(Grid.Staging).subspan(Offset, Size));
					const auto Result = Builder.Write(Success);
					return [=]
					{
						for (std::uint32_t I = 0; I < Size; ++I)
						{
							if (!TryWorldCell({}, Input[I], Output[I])) { *Result = false; return; }
						}
					};
				});
				if (!First.IsValid()) { First = Handle; SampleUnits = Count; }
				Tasks.Wait(Handle);
				return Success;
			};
			constexpr std::int64_t Limit = 100;
			const double Cost = Model.CostUs(Frame);
			const auto R = Q.Pump({ 512, 256, Limit, Frame, &Model }, Current, Execute);
			Trace.NotifyFrameEnd(Frame);
			MAHO_TEST_REQUIRE(C, R.Units && R.Units <= 512 && First.IsValid() && R.Status != E::Failed);
			MAHO_TEST_CHECK(C, SampleUnits <= Model.Suggest(Frame, Limit, 256));
			if (R.TimedOut) { ++Timeouts; Overrun = (std::max)(Overrun, R.ElapsedUs - Limit); }
			Attempts += R.Batches;
			Times.push_back(R.ElapsedUs);
			const auto Start = FTaskTrace::NowMicros();
			Trace.CopySpanRecords(Spans);
			const auto Status = Model.Observe(Trace.GetCaptureStatus(), Spans, Frame, Frame, First, SampleUnits, R.FirstBatchUs);
			CopyUs += FTaskTrace::NowMicros() - Start;
			MAHO_TEST_REQUIRE(C, Status == S::Accepted || Status == S::Invalid);
			std::uint32_t Seen{};
			for (const auto& Span : Spans)
			{
				if (Span.Category != ETraceSpanCategoryType::Task) { continue; }
				MAHO_TEST_CHECK(C, Span.Frame == Frame && Span.Name == "World.CellKeys");
				SpanUs += Span.DurationUs;
				if (++Seen == 1 && Status == S::Accepted)
				{
					++Samples;
					if (Cost)
					{
						++Predictions;
						PredictedUs += Cost * SampleUnits;
						AbsoluteError += std::abs(Cost * SampleUnits - static_cast<double>(Span.DurationUs));
					}
				}
			}
			MAHO_TEST_CHECK(C, Seen == R.Batches);
		}
		MAHO_TEST_REQUIRE(C, Samples && Predictions && Q.Publish(Step, Current, [&](FGroup)
		{
			Grid.Published.swap(Grid.Staging);
			return true;
		}) == E::Published && Grid.Verify());
		std::sort(Times.begin(), Times.end());
		C.Report(std::format("core points_per_unit={} tasks={} frames={} samples={} span_us={} snapshot_model_us={} "
			"cost_us={:.3f} overhead_us={:.2f} forecast_us={:.2f} mae_us={:.2f} timeout={} max_overrun_us={} pump_us[p50,p99,max]={},{},{}",
			PointsPerUnit, Attempts, Times.size(), Samples, SpanUs, CopyUs, Model.CostUs(Frame), Model.OverheadUs(Frame), PredictedUs / Predictions,
			AbsoluteError / Predictions, Timeouts, Overrun, Times[Times.size() / 2], Times[Times.size() * 99 / 100], Times.back()));
	}
}
#endif

void SimulationBudget(FContext& C)
{
	CheckLifecycle(C);
	CheckAging(C);
	CheckSelection(C);
	CheckFeedback(C);
	CheckBudget(C, { 7, 3 });
	CheckBudget(C, { 1024, 64 });
	CheckBudget(C, { 16384, 16384 });
	for (const auto Jobs : { 1u, 64u, 1024u }) { CheckScale(C, Jobs); }
#if MAHO_WITH_TRACE
	CheckTasks(C);
#else
	MAHO_TEST_CHECK(C, !GetTaskTrace().IsEnabled());
#endif
}
} // namespace

MAHO_TEST_CASE("World.SimulationBudget", SimulationBudget)
