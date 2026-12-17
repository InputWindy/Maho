/// Standalone diagnostic pump for residency producers. All CPU task joins
/// precede subsequent submissions. GPU completion and consumption are separate.
#pragma once

#include <PageStreaming/PageReadQueue.h>
#include <Render/IRender.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <format>
#include <sstream>
#include <thread>

namespace Maho::Inspection
{
struct FResidencyReport
{
	using U64 = std::uint64_t;
	std::ostringstream Registry, Submissions, Probes;
	std::string Error;
	PageStreaming::FReadStats IO;
	PageStreaming::FReadBudget Budget;
	U64 OpenBytes{}, OpenRanges{}, DeviceGeneration{}, Frames{}, PeakPending{}, UploadedBytes{}, ReadbackBytes{};
	U64 RingSize{}, Samples{}, AcceptedDemandGeneration{};
	double ElapsedMs{};
	U64 BlockingUploads{}, BlockingReads{}, Waits{}, Live{}, Reclaimed{}, Errors{}, Warnings{};

	bool Fail(std::string Reason)
	{
		if (Error.empty()) Error = std::move(Reason);
		return false;
	}

	/// Start after device and render initialization. Include residency setup,
	/// frame execution, readback verification, diagnostics and session cleanup.
	/// Stop before renderer teardown. Count live handles immediately before
	/// device shutdown, reclaimed handles and validation messages after it.
	template<class TRun>
	bool Measure(IRHI& Rhi, IRenderService& Render, bool Initialized, TRun Run)
	{
		using FClock = std::chrono::steady_clock;
		const auto BaseUpload = Rhi.GetBlockingUploadCount();
		const auto BaseRead = Rhi.GetReadbackCount();
		const auto BaseWait = Rhi.GetWaitIdleCount();
		const auto Start = FClock::now();
		const bool OK = Initialized ? Run() : Fail("ResidencyDeviceFailed");
		ElapsedMs = std::chrono::duration<double,std::milli>(FClock::now()-Start).count();
		BlockingUploads = Rhi.GetBlockingUploadCount()-BaseUpload;
		BlockingReads = Rhi.GetReadbackCount()-BaseRead;
		Waits = Rhi.GetWaitIdleCount()-BaseWait;
		Render.Shutdown();
		Live = Rhi.GetLiveResourceCount();
		Rhi.ShutdownDevice();
		Reclaimed = Rhi.GetLastReclaimedLeakCount();
		Errors = Rhi.GetValidationErrorCount();
		Warnings = Rhi.GetValidationWarningCount();
		if (OK && (BlockingUploads || BlockingReads || Waits || Live || Reclaimed || Errors || Warnings))
			return Fail("ResidencyValidationOrLifetimeFailed");
		return OK;
	}
};

template<class TBatch, class TStream, class TDevice, class TReport>
class TResidencyInspection : public IRenderFeature
{
protected:
	using FClock = std::chrono::steady_clock;
	using U32 = std::uint32_t;
	using U64 = std::uint64_t;

public:
	TResidencyInspection(IRHI& InRhi, IRenderService& InRender, FTaskSystem& InTasks,
		TDevice& InDevice, TReport& InReport, U32 Limit)
		: Device(InDevice), Report(InReport), BatchLimit(Limit), Rhi(InRhi), Render(InRender), Tasks(InTasks)
	{
	}

	bool InitializeResources(IRenderService&, IRHI&) final
	{
		if (InitializeDevice()) return true;
		Closed = Device.Close();
		return false;
	}
	void ReleaseResources(IRHI&) final { Closed = Device.Close(); }
	void SetupPasses(IRDGBuilder& Graph, const FFrameAdvance& Adv) final
	{
		if (!Current || Current->Frame != Adv.Frame || !Record(Graph,Adv.Slot,*Current)) Graph.FailFrame();
	}

protected:
	virtual bool InitializeDevice() = 0;
	virtual bool Record(IRDGBuilder&,std::size_t,TBatch&) = 0;
	virtual bool Exercise() = 0;
	virtual void TraceChanges(TBatch&) const = 0;
	virtual bool Consume(const TBatch&,U64) = 0;

	template<class TResources>
	bool Inspect(const TResources& Resources, U32 Pool)
	{
		Report.DeviceGeneration = Rhi.GetDeviceGeneration();
		Report.RingSize = Tasks.FramesInFlight();
		if (!Report.RingSize || !Rhi.IsHeadless() || !Render.RegisterFeature(this))
			return Report.Fail("ResidencyFeatureInitializationFailed");
		Progress = FClock::now();
		const bool OK = Stream.Start(Resources,Pool,Report.Budget,Report.DeviceGeneration,Report.Error) &&
			Exercise() && Drain();
		Report.Stats = Stream.Stats();
		Stream.Shutdown();
		Report.IO = Stream.IO();
		// On success all receipts and feedback lanes have already retired.
		if (!OK) Rhi.WaitIdle();
		if (!Render.UnregisterFeature(this) || !Closed) return Report.Fail("ResidencyFeatureTeardownFailed");
		if (!OK) return Report.Fail("ResidencyInspectionFailed");
		return (Report.Frames && Pending.empty() && Report.Samples && !Report.IO.Failed &&
			Report.Registry.good() && Report.Submissions.good() && Report.Probes.good()) ||
			Report.Fail("ResidencyInspectionIncomplete");
	}

	bool Issue(TBatch B)
	{
		while (Pending.size() >= Report.RingSize)
			if (!ConsumeNext()) return false;
		if (!Poll()) return false;
		B.CompletedBefore = Rhi.GetCompletedFrameEpoch();
		if (!Stream.Prepare(Rhi.GetDeviceGeneration(),B.CompletedBefore,BatchLimit,Report.Error)) return false;
		if (!B.Inspect && B.Requests.empty() && Stream.Changes().empty())
		{
			if (!Stream.Submit({})) return Report.Fail("ResidencyEmptyRollbackFailed");
			return Yield();
		}
		TraceChanges(B);
		const auto Adv = Tasks.Advance(Tasks.Frame()+1);
		B.Frame = Adv.Frame;
		Current = &B;
		Render.BuildFrame(Tasks,Adv);
		const auto Task = Render.GetLastSubmitTaskHandle();
		if (Task.IsValid()) Tasks.Wait(Task);
		Current = nullptr;
		if (Task.IsValid()) B.Receipt = Render.GetLastFrameReceipt();
		if (!Stream.Submit(B.Receipt) || !B.Receipt.Epoch || B.Receipt.DeviceGeneration != Report.DeviceGeneration ||
			B.Receipt.Slot != Adv.Slot || B.Receipt.PresentStatus != ERHIPresentStatus::NotRequested)
			return Report.Fail(std::format("ResidencySubmissionRejected frame {}",Adv.Frame));
		++Report.Frames;
		Report.UploadedBytes += B.Gpu.UploadedBytes;
		Report.ReadbackBytes += B.Gpu.ReadbackBytes;
		Pending.push_back(std::move(B));
		Report.PeakPending = (std::max<U64>)(Report.PeakPending,Pending.size());
		Progress = FClock::now();
		return true;
	}

	bool Apply(std::string_view Stage)
	{
		while (!Stream.Settled())
		{
			TBatch B;
			B.Stage = Stage;
			if (!Issue(std::move(B))) return false;
		}
		return true;
	}

	bool Drain()
	{
		while (!Pending.empty())
			if (!ConsumeNext()) return false;
		return true;
	}

	TDevice& Device;
	TReport& Report;
	TStream Stream;
	const U32 BatchLimit;

private:
	bool Poll()
	{
		return (Rhi.GetDeviceGeneration() == Report.DeviceGeneration && Rhi.PollFrameEpochs()) ||
			Report.Fail("ResidencyCompletionFailed");
	}

	bool Yield()
	{
		// Only the standalone inspector drives unresolved I/O and scheduled
		// feedback to completion. Frame producers can defer instead.
		if (FClock::now()-Progress > std::chrono::seconds(30)) return Report.Fail("ResidencyInspectionStalled");
		std::this_thread::yield();
		return true;
	}

	bool ConsumeNext()
	{
		const auto& B = Pending.front();
		if (!Poll()) return false;
		const U64 Completed = Rhi.GetCompletedFrameEpoch();
		if (Completed < B.Receipt.Epoch) return Yield();
		if (!Device.Ready(B.Gpu) || !Consume(B,Completed)) return Report.Fail("ResidencyFeedbackRejected");
		Pending.pop_front();
		Progress = FClock::now();
		return Report.Submissions.view().size()+Report.Probes.view().size() <= (256ull<<20) ||
			Report.Fail("ResidencyDiagnosticOutputBudgetExceeded");
	}

	IRHI& Rhi;
	IRenderService& Render;
	FTaskSystem& Tasks;
	std::deque<TBatch> Pending;
	TBatch* Current{};
	FClock::time_point Progress{};
	bool Closed{};
};
} // namespace Maho::Inspection
