#include <Core/Task/TaskTrace.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <utility>
#include <vector>

namespace Maho
{
namespace
{

const auto GTraceEpoch = std::chrono::steady_clock::now();

/// @brief How many independent span shards exist (one per recording thread, round-robin).
constexpr std::uint32_t KTraceShardCount = 64;

/// @brief Sentinel for "this thread has not been assigned a shard yet".
constexpr std::uint32_t KInvalidShard = 0xFFFFFFFFu;

/// @brief Hard cap of the per-window frame boundary table (`NotifyFrameBegin` / `End`).
constexpr std::size_t KMaxFrameBoundaries = 8192;

#if MAHO_WITH_TRACE
/// @brief Hands out one shard index per recording thread (wraps after `KTraceShardCount`).
[[nodiscard]] std::uint32_t AssignTraceShard() noexcept
{
	static std::atomic<std::uint32_t> NextShard{ 0 };
	const std::uint32_t               Raw = NextShard.fetch_add(1, std::memory_order_relaxed);
	return Raw % KTraceShardCount;
}

thread_local std::uint32_t GThreadTraceShard = KInvalidShard;

/// @brief The calling thread's shard / slot index, registered lazily on first use.
///
/// The same value doubles as the "thread slot" a span is tagged with: it is unique per thread for the
/// first 64 threads (the engine never spawns more recording threads than that) and costs one TLS read.
[[nodiscard]] std::uint32_t CurrentTraceShard() noexcept
{
	if (GThreadTraceShard == KInvalidShard)
	{
		GThreadTraceShard = AssignTraceShard();
	}
	return GThreadTraceShard;
}

[[nodiscard]] std::uint64_t PackHandle(FTaskHandle Handle) noexcept
{
	return (static_cast<std::uint64_t>(Handle.Generation) << 32) | static_cast<std::uint64_t>(Handle.Index);
}
#endif // MAHO_WITH_TRACE

[[nodiscard]] std::string EscapeJson(std::string_view Input)
{
	std::string Out;
	Out.reserve(Input.size());
	for (char Ch : Input)
	{
		if (Ch == '"' || Ch == '\\')
		{
			Out.push_back('\\');
			Out.push_back(Ch);
		}
		else if (Ch == '\n')
		{
			Out += "\\n";
		}
		else if (static_cast<unsigned char>(Ch) >= 0x20)
		{
			Out.push_back(Ch);
		}
	}
	return Out;
}

} // namespace

struct FTaskTrace::FImpl
{
	static constexpr std::size_t KShardCount = KTraceShardCount;

	struct FNodeEntry
	{
		std::uint64_t PackedId = 0;
		std::uint64_t Frame    = 0;
		std::string   Name;
	};

	struct FEdgeEntry
	{
		std::uint64_t FromId = 0;
		std::uint64_t ToId   = 0;
	};

	struct FSpanEntry
	{
		std::uint64_t          PackedId   = 0;
		std::uint64_t          Frame      = 0;
		std::string            Name;
		std::uint32_t          ThreadSlot = 0;
		ETraceSpanCategoryType Category   = ETraceSpanCategoryType::Task;
		std::int64_t           StartUs    = 0;
		std::int64_t           DurationUs = 0;
	};

	struct FFrameBoundaryEntry
	{
		std::uint64_t Frame   = 0;
		std::int64_t  StartUs = 0;
		std::int64_t  EndUs   = 0;
	};

	/// @brief One per-thread span buffer: its OWN mutex, cacheline aligned so two threads never share a
	///        cacheline on the recording path (that is the whole point of sharding).
	struct alignas(64) FTraceShard
	{
		std::mutex              Mutex;
		std::vector<FSpanEntry> Spans;
	};

	/// @brief `mutable` because the const accessors take the per-shard leaf lock to copy a stable snapshot.
	mutable std::array<FTraceShard, KShardCount> Shards{};

	/// @brief The single recording gate. `IsEnabled()` reads it, every writer short-circuits on it.
	std::atomic<bool> bEnabled{ false };

	/// @brief Nodes / edges are written by the SUBMIT thread only, so one mutex (not a shard) is correct.
	mutable std::mutex      NodeMutex;
	std::vector<FNodeEntry> Nodes;
	std::vector<FEdgeEntry> Edges;

	mutable std::mutex              FrameMutex;
	std::vector<FFrameBoundaryEntry> Frames;

	// ── Bounded capture window state (every scalar is atomic: the status reader is a different thread) ──
	std::atomic<bool>          bWindowConfigured{ false };
	std::atomic<bool>          bWindowActive{ false };
	std::atomic<bool>          bWindowCompleted{ false };
	std::atomic<bool>          bTruncated{ false };
	std::atomic<std::uint32_t> TargetFrames{ 0 };
	std::atomic<std::uint32_t> WarmupRemaining{ 0 };
	std::atomic<std::uint32_t> CapturedFrames{ 0 };
	std::atomic<std::uint64_t> CurrentFrame{ 0 };
	std::atomic<std::uint64_t> LastNotifiedFrame{ 0 };
	std::atomic<std::uint64_t> StopPendingFrame{ 0 };
	std::atomic<std::uint64_t> StartFrame{ 0 };
	std::atomic<std::uint64_t> EndFrame{ 0 };
	std::atomic<std::size_t>   MaxSpans{ 262144 };
	std::atomic<std::size_t>   MaxNodes{ 131072 };
	std::atomic<std::size_t>   MaxEdges{ 262144 };
	std::atomic<std::size_t>   SpanCount{ 0 };
	std::atomic<std::size_t>   NodeCount{ 0 };
	std::atomic<std::size_t>   EdgeCount{ 0 };

	/// @brief Appends one span to the calling thread's shard (one relaxed load + one leaf lock).
	void AppendSpan(FSpanEntry&& Entry)
	{
#if MAHO_WITH_TRACE
		const std::size_t Cap = MaxSpans.load(std::memory_order_relaxed);
		if (Cap != 0 && SpanCount.load(std::memory_order_relaxed) >= Cap)
		{
			bTruncated.store(true, std::memory_order_relaxed);
			return;
		}

		FTraceShard& Shard = Shards[CurrentTraceShard()];
		{
			const std::lock_guard<std::mutex> Lock(Shard.Mutex);
			Shard.Spans.push_back(std::move(Entry));
		}
		SpanCount.fetch_add(1, std::memory_order_relaxed);
#else
		(void)Entry;
#endif
	}

	/// @brief Copies every shard's spans out in a deterministic order (shard order, then append order).
	void CopySpans(std::vector<FSpanEntry>& OutSpans) const
	{
		OutSpans.clear();
		OutSpans.reserve(SpanCount.load(std::memory_order_relaxed));
		for (FTraceShard& Shard : Shards)
		{
			const std::lock_guard<std::mutex> Lock(Shard.Mutex);
			OutSpans.insert(OutSpans.end(), Shard.Spans.begin(), Shard.Spans.end());
		}
		// Sharding destroys completion order, so the export re-establishes a STABLE one: by start time,
		// then by id. That is what keeps a "3D pass starts before the UI composite" order assertion valid
		// and what makes two exports of the same capture byte-identical.
		std::stable_sort(OutSpans.begin(), OutSpans.end(),
			[](const FSpanEntry& Left, const FSpanEntry& Right)
			{
				if (Left.StartUs != Right.StartUs)
				{
					return Left.StartUs < Right.StartUs;
				}
				return Left.PackedId < Right.PackedId;
			});
	}

	void AppendFrameBoundary(std::uint64_t Frame, std::int64_t StartUs, std::int64_t EndUs)
	{
		const std::lock_guard<std::mutex> Lock(FrameMutex);
		for (FFrameBoundaryEntry& Entry : Frames)
		{
			if (Entry.Frame == Frame)
			{
				if (Entry.StartUs == 0 && StartUs != 0)
				{
					Entry.StartUs = StartUs;
				}
				if (EndUs != 0)
				{
					Entry.EndUs = EndUs;
				}
				return;
			}
		}
		if (Frames.size() >= KMaxFrameBoundaries)
		{
			bTruncated.store(true, std::memory_order_relaxed);
			return;
		}
		Frames.push_back(FFrameBoundaryEntry{ Frame, StartUs, EndUs });
	}

	void CopyFrameBoundaries(std::vector<FFrameBoundaryEntry>& OutFrames) const
	{
		const std::lock_guard<std::mutex> Lock(FrameMutex);
		OutFrames = Frames;
	}

	/// @brief Closes the newest boundary whose end never arrived.
	///
	/// A START-ONLY host (`FTaskSystem::Advance` is the only publisher -- `MahoAgentHost`, a bare task
	/// system test) never calls `NotifyFrameEnd`. Without this, the exported `frames[]` keeps
	/// `{"startUs":<t>,"endUs":0,"durationUs":0}` rows. The next frame's begin IS the honest end of the
	/// previous frame: the boundary is closed there (and at window completion for the final frame).
	void CloseOpenFrameBoundary(std::int64_t EndUs)
	{
		const std::lock_guard<std::mutex> Lock(FrameMutex);
		if (!Frames.empty() && Frames.back().EndUs == 0 && EndUs != 0)
		{
			Frames.back().EndUs = EndUs;
		}
	}

	void CopyGraph(std::vector<FNodeEntry>& OutNodes, std::vector<FEdgeEntry>& OutEdges) const
	{
		const std::lock_guard<std::mutex> Lock(NodeMutex);
		OutNodes = Nodes;
		OutEdges = Edges;
	}

	/// @brief Ends the window and latches every observable a client reads afterwards.
	void CompleteWindow(std::uint64_t EndFrameValue)
	{
		EndFrame.store(EndFrameValue, std::memory_order_relaxed);
		StopPendingFrame.store(0, std::memory_order_relaxed);
		bWindowActive.store(false, std::memory_order_release);
		bWindowCompleted.store(true, std::memory_order_release);
		bEnabled.store(false, std::memory_order_release);
	}

	void ClearBuffers()
	{
		for (FTraceShard& Shard : Shards)
		{
			const std::lock_guard<std::mutex> Lock(Shard.Mutex);
			Shard.Spans.clear();
		}
		{
			const std::lock_guard<std::mutex> Lock(NodeMutex);
			Nodes.clear();
			Edges.clear();
		}
		{
			const std::lock_guard<std::mutex> Lock(FrameMutex);
			Frames.clear();
		}
		SpanCount.store(0, std::memory_order_relaxed);
		NodeCount.store(0, std::memory_order_relaxed);
		EdgeCount.store(0, std::memory_order_relaxed);
	}
};

FTaskTrace::FTaskTrace()
	: Impl(std::make_unique<FImpl>())
{
}

FTaskTrace::~FTaskTrace() = default;

void FTaskTrace::SetEnabled(bool bInEnabled) noexcept
{
#if MAHO_WITH_TRACE
	Impl->bEnabled.store(bInEnabled, std::memory_order_release);
#else
	(void)bInEnabled;
#endif
}

bool FTaskTrace::IsEnabled() const noexcept
{
#if MAHO_WITH_TRACE
	return Impl->bEnabled.load(std::memory_order_acquire);
#else
	return false;
#endif
}

void FTaskTrace::Clear()
{
	Impl->ClearBuffers();
}

void FTaskTrace::BeginCaptureWindow(const FTaskTraceCaptureConfig& Config)
{
#if MAHO_WITH_TRACE
	FImpl& I = *Impl;

	// Stop first, so a re-Begin while a window is live can never leave `bCompleted` set on the new one.
	I.bWindowActive.store(false, std::memory_order_release);
	I.bEnabled.store(false, std::memory_order_release);
	I.ClearBuffers();

	I.MaxSpans.store(Config.MaxSpans == 0 ? std::size_t{ 262144 } : Config.MaxSpans,
		std::memory_order_relaxed);
	I.MaxNodes.store(Config.MaxNodes == 0 ? std::size_t{ 131072 } : Config.MaxNodes,
		std::memory_order_relaxed);
	I.MaxEdges.store(Config.MaxEdges == 0 ? std::size_t{ 262144 } : Config.MaxEdges,
		std::memory_order_relaxed);

	I.TargetFrames.store(Config.MaxFrames, std::memory_order_relaxed);
	I.WarmupRemaining.store(Config.WarmupFrames, std::memory_order_relaxed);
	I.CapturedFrames.store(0, std::memory_order_relaxed);
	I.CurrentFrame.store(0, std::memory_order_relaxed);
	I.LastNotifiedFrame.store(0, std::memory_order_relaxed);
	I.StopPendingFrame.store(0, std::memory_order_relaxed);
	I.StartFrame.store(0, std::memory_order_relaxed);
	I.EndFrame.store(0, std::memory_order_relaxed);
	I.bTruncated.store(false, std::memory_order_relaxed);
	I.bWindowCompleted.store(false, std::memory_order_release);
	I.bWindowConfigured.store(true, std::memory_order_release);

	// A window WITHOUT warmup records from the very first frame; one WITH warmup stays off until the
	// warmup frames have been consumed by `NotifyFrameBegin`.
	const bool bStartImmediately = (Config.WarmupFrames == 0);
	I.bWindowActive.store(bStartImmediately, std::memory_order_release);
	I.bEnabled.store(bStartImmediately, std::memory_order_release);
#else
	(void)Config;
#endif
}

void FTaskTrace::StopCaptureWindow()
{
#if MAHO_WITH_TRACE
	FImpl& I = *Impl;
	if (!I.bWindowConfigured.load(std::memory_order_relaxed))
	{
		// Nothing was ever captured: keep the status `idle` instead of inventing a completed window.
		I.bEnabled.store(false, std::memory_order_release);
		return;
	}
	// A manual stop of a start-only host must not leave the newest frame with `endUs = 0`.
	I.CloseOpenFrameBoundary(NowMicros());
	I.CompleteWindow(I.CurrentFrame.load(std::memory_order_relaxed));
#endif
}

void FTaskTrace::NotifyFrameBegin(std::uint64_t Frame, std::int64_t StartUs)
{
#if MAHO_WITH_TRACE
	FImpl& I = *Impl;

	const bool bWindow = I.bWindowConfigured.load(std::memory_order_relaxed);
	if (!bWindow && !I.bEnabled.load(std::memory_order_relaxed))
	{
		return;
	}

	// Idempotence: `FEngineRuntime::Run` AND `FTaskSystem::Advance` both publish the frame, so the same
	// frame number must never be counted twice (that would halve the effective window).
	const std::uint64_t Last = I.LastNotifiedFrame.load(std::memory_order_relaxed);
	if (Last != 0 && Frame <= Last)
	{
		return;
	}
	I.LastNotifiedFrame.store(Frame, std::memory_order_relaxed);
	I.CurrentFrame.store(Frame, std::memory_order_relaxed);

	if (bWindow)
	{
		if (I.bWindowCompleted.load(std::memory_order_relaxed))
		{
			return;
		}
		const std::uint64_t StopPending = I.StopPendingFrame.load(std::memory_order_relaxed);
		if (StopPending != 0 && Frame > StopPending)
		{
			// The budgeted frame's own end never arrived (a host that only publishes frame starts): the
			// window closes here instead of staying open forever -- and the last recorded frame is closed
			// at this instant so it does not export `endUs = 0`.
			I.CloseOpenFrameBoundary(NowMicros());
			I.CompleteWindow(StopPending);
			return;
		}
		if (I.WarmupRemaining.load(std::memory_order_relaxed) > 0)
		{
			I.WarmupRemaining.fetch_sub(1, std::memory_order_acq_rel);
			return;
		}
		if (!I.bWindowActive.load(std::memory_order_relaxed))
		{
			I.bWindowActive.store(true, std::memory_order_release);
			I.bEnabled.store(true, std::memory_order_release);
		}
		if (I.StartFrame.load(std::memory_order_relaxed) == 0)
		{
			I.StartFrame.store(Frame, std::memory_order_relaxed);
		}
	}

	if (!I.bEnabled.load(std::memory_order_acquire))
	{
		return;
	}

	// `StartUs == 0` is the call-site contract of the default argument (`FEngineRuntime::Run` and
	// `FTaskSystem::Advance` both publish a bare `NotifyFrameBegin(Frame)`): stamp the real steady-clock
	// time here so the exported `frames[]` carries usable boundaries instead of all-zero timestamps.
	const std::int64_t ResolvedStartUs = (StartUs != 0) ? StartUs : NowMicros();
	// A start-only host never closes the previous frame: THIS begin is its honest end.
	I.CloseOpenFrameBoundary(ResolvedStartUs);
	I.AppendFrameBoundary(Frame, ResolvedStartUs, 0);

	const std::uint32_t Target = I.TargetFrames.load(std::memory_order_relaxed);
	if (bWindow && Target > 0)
	{
		const std::uint32_t Captured = I.CapturedFrames.fetch_add(1, std::memory_order_acq_rel) + 1u;
		if (Captured >= Target)
		{
			// Do NOT stop here: the spans of this very frame are still being recorded. The window closes
			// at this frame's `NotifyFrameEnd` (or at the next frame's begin for a start-only host).
			I.StopPendingFrame.store(Frame, std::memory_order_relaxed);
		}
	}
#else
	(void)Frame;
	(void)StartUs;
#endif
}

void FTaskTrace::NotifyFrameEnd(std::uint64_t Frame, std::int64_t EndUs)
{
#if MAHO_WITH_TRACE
	FImpl& I = *Impl;
	if (!I.bEnabled.load(std::memory_order_relaxed) && !I.bWindowConfigured.load(std::memory_order_relaxed))
	{
		return;
	}

	if (I.bEnabled.load(std::memory_order_acquire))
	{
		// Same default-argument contract as `NotifyFrameBegin`: a bare `NotifyFrameEnd(Frame)` must still
		// close the boundary with a real timestamp, otherwise `durationUs` is always 0.
		const std::int64_t ResolvedEndUs = (EndUs != 0) ? EndUs : NowMicros();
		I.AppendFrameBoundary(Frame, 0, ResolvedEndUs);
	}

	const std::uint64_t StopPending = I.StopPendingFrame.load(std::memory_order_relaxed);
	if (StopPending != 0 && Frame >= StopPending)
	{
		I.CompleteWindow(StopPending);
	}
#else
	(void)Frame;
	(void)EndUs;
#endif
}

FTaskTraceCaptureStatus FTaskTrace::GetCaptureStatus() const noexcept
{
	FTaskTraceCaptureStatus Status;
#if MAHO_WITH_TRACE
	const FImpl& I = *Impl;
	const bool   bWindow = I.bWindowConfigured.load(std::memory_order_relaxed);
	Status.bActive         = bWindow ? I.bWindowActive.load(std::memory_order_acquire)
									 : I.bEnabled.load(std::memory_order_acquire);
	Status.bCompleted      = I.bWindowCompleted.load(std::memory_order_acquire);
	Status.bTruncated      = I.bTruncated.load(std::memory_order_relaxed);
	Status.WarmupRemaining = I.WarmupRemaining.load(std::memory_order_relaxed);
	Status.TargetFrames    = I.TargetFrames.load(std::memory_order_relaxed);
	Status.CapturedFrames  = I.CapturedFrames.load(std::memory_order_relaxed);
	Status.StartFrame      = I.StartFrame.load(std::memory_order_relaxed);
	Status.EndFrame        = I.EndFrame.load(std::memory_order_relaxed);
	Status.SpanCount       = I.SpanCount.load(std::memory_order_relaxed);
	Status.NodeCount       = I.NodeCount.load(std::memory_order_relaxed);
	Status.EdgeCount       = I.EdgeCount.load(std::memory_order_relaxed);
#endif
	return Status;
}

void FTaskTrace::CopySpanRecords(std::vector<FTaskTraceSpanRecord>& OutSpans) const
{
	std::vector<FImpl::FSpanEntry> Spans;
	Impl->CopySpans(Spans);
	OutSpans.clear();
	OutSpans.reserve(Spans.size());
	for (FImpl::FSpanEntry& Span : Spans)
	{
		FTaskTraceSpanRecord Record;
		Record.Id         = Span.PackedId;
		Record.Frame      = Span.Frame;
		Record.Name       = std::move(Span.Name);
		Record.Category   = Span.Category;
		Record.ThreadSlot = Span.ThreadSlot;
		Record.StartUs    = Span.StartUs;
		Record.DurationUs = Span.DurationUs;
		OutSpans.push_back(std::move(Record));
	}
}

void FTaskTrace::CopyNodeRecords(std::vector<FTaskTraceNodeRecord>& OutNodes) const
{
	std::vector<FImpl::FNodeEntry> Nodes;
	std::vector<FImpl::FEdgeEntry> Edges;
	Impl->CopyGraph(Nodes, Edges);
	(void)Edges;
	OutNodes.clear();
	OutNodes.reserve(Nodes.size());
	for (FImpl::FNodeEntry& Node : Nodes)
	{
		FTaskTraceNodeRecord Record;
		Record.Id    = Node.PackedId;
		Record.Frame = Node.Frame;
		Record.Name  = std::move(Node.Name);
		OutNodes.push_back(std::move(Record));
	}
}

void FTaskTrace::CopyEdgeRecords(std::vector<FTaskTraceEdgeRecord>& OutEdges) const
{
	std::vector<FImpl::FNodeEntry> Nodes;
	std::vector<FImpl::FEdgeEntry> Edges;
	Impl->CopyGraph(Nodes, Edges);
	(void)Nodes;
	OutEdges.clear();
	OutEdges.reserve(Edges.size());
	for (const FImpl::FEdgeEntry& Edge : Edges)
	{
		OutEdges.push_back(FTaskTraceEdgeRecord{ Edge.FromId, Edge.ToId });
	}
}

void FTaskTrace::CopyFrameRecords(std::vector<FTaskTraceFrameRecord>& OutFrames) const
{
	std::vector<FImpl::FFrameBoundaryEntry> Frames;
	Impl->CopyFrameBoundaries(Frames);
	OutFrames.clear();
	OutFrames.reserve(Frames.size());
	for (const FImpl::FFrameBoundaryEntry& Frame : Frames)
	{
		OutFrames.push_back(FTaskTraceFrameRecord{ Frame.Frame, Frame.StartUs, Frame.EndUs });
	}
}

std::uint64_t FTaskTrace::GetCurrentFrame() const noexcept
{
#if MAHO_WITH_TRACE
	return Impl->CurrentFrame.load(std::memory_order_relaxed);
#else
	return 0;
#endif
}

std::uint32_t FTaskTrace::GetCurrentThreadSlot() noexcept
{
#if MAHO_WITH_TRACE
	return CurrentTraceShard();
#else
	return 0;
#endif
}

void FTaskTrace::RecordSubmit(FTaskHandle Handle, std::uint64_t Frame, std::string_view Name,
	const FTaskHandle* Predecessors, std::size_t PredCount)
{
#if MAHO_WITH_TRACE
	if (!Impl->bEnabled.load(std::memory_order_acquire) || !Handle.IsValid())
	{
		return;
	}
	const std::uint64_t ToId = PackHandle(Handle);

	const std::lock_guard<std::mutex> Lock(Impl->NodeMutex);
	if (Impl->NodeCount.load(std::memory_order_relaxed) >= Impl->MaxNodes.load(std::memory_order_relaxed))
	{
		Impl->bTruncated.store(true, std::memory_order_relaxed);
		return;
	}
	Impl->Nodes.push_back(
		FImpl::FNodeEntry{ ToId, Frame, Name.empty() ? std::string("(unnamed)") : std::string(Name) });
	Impl->NodeCount.fetch_add(1, std::memory_order_relaxed);

	if (Predecessors != nullptr)
	{
		for (std::size_t I = 0; I < PredCount; ++I)
		{
			if (!Predecessors[I].IsValid())
			{
				continue;
			}
			if (Impl->EdgeCount.load(std::memory_order_relaxed)
				>= Impl->MaxEdges.load(std::memory_order_relaxed))
			{
				Impl->bTruncated.store(true, std::memory_order_relaxed);
				return;
			}
			Impl->Edges.push_back(FImpl::FEdgeEntry{ PackHandle(Predecessors[I]), ToId });
			Impl->EdgeCount.fetch_add(1, std::memory_order_relaxed);
		}
	}
#else
	(void)Handle;
	(void)Frame;
	(void)Name;
	(void)Predecessors;
	(void)PredCount;
#endif
}

void FTaskTrace::RecordExecution(FTaskHandle Handle, std::string_view Name, std::uint32_t ThreadSlot,
	std::int64_t StartUs, std::int64_t DurationUs)
{
	RecordExecutionEx(Handle, Name, ThreadSlot, StartUs, DurationUs, 0);
}

void FTaskTrace::RecordExecutionEx(FTaskHandle Handle, std::string_view Name, std::uint32_t ThreadSlot,
	std::int64_t StartUs, std::int64_t DurationUs, std::uint64_t Frame)
{
#if MAHO_WITH_TRACE
	if (!Impl->bEnabled.load(std::memory_order_acquire))
	{
		return;
	}
	FImpl::FSpanEntry Entry;
	Entry.PackedId   = PackHandle(Handle);
	Entry.Frame      = (Frame != 0) ? Frame : Impl->CurrentFrame.load(std::memory_order_relaxed);
	Entry.Name       = Name.empty() ? std::string("(unnamed)") : std::string(Name);
	Entry.ThreadSlot = ThreadSlot;
	Entry.Category   = ETraceSpanCategoryType::Task;
	Entry.StartUs    = StartUs;
	Entry.DurationUs = DurationUs;
	Impl->AppendSpan(std::move(Entry));
#else
	(void)Handle;
	(void)Name;
	(void)ThreadSlot;
	(void)StartUs;
	(void)DurationUs;
	(void)Frame;
#endif
}

void FTaskTrace::RecordScope(std::string_view Name, ETraceSpanCategoryType Category,
	std::uint32_t ThreadSlot, std::int64_t StartUs, std::int64_t DurationUs, std::uint64_t Frame)
{
#if MAHO_WITH_TRACE
	if (!Impl->bEnabled.load(std::memory_order_acquire))
	{
		return;
	}
	FImpl::FSpanEntry Entry;
	Entry.PackedId   = 0;
	Entry.Frame      = (Frame != 0) ? Frame : Impl->CurrentFrame.load(std::memory_order_relaxed);
	Entry.Name       = Name.empty() ? std::string("(unnamed)") : std::string(Name);
	Entry.ThreadSlot = ThreadSlot;
	Entry.Category   = Category;
	Entry.StartUs    = StartUs;
	Entry.DurationUs = DurationUs;
	Impl->AppendSpan(std::move(Entry));
#else
	(void)Name;
	(void)Category;
	(void)ThreadSlot;
	(void)StartUs;
	(void)DurationUs;
	(void)Frame;
#endif
}

std::string FTaskTrace::ExportChromeTraceJson() const
{
	std::vector<FImpl::FSpanEntry> Spans;
	Impl->CopySpans(Spans);

	std::ostringstream Out;
	Out << "{\"traceEvents\":[\n";
	for (std::size_t I = 0; I < Spans.size(); ++I)
	{
		const auto& Span = Spans[I];
		Out << "  {\"name\":\"" << EscapeJson(Span.Name)
			<< "\",\"cat\":\"" << ToTraceSpanCategoryName(Span.Category)
			<< "\",\"ph\":\"X\",\"pid\":1,\"tid\":" << Span.ThreadSlot
			<< ",\"ts\":" << Span.StartUs
			<< ",\"dur\":" << Span.DurationUs
			<< ",\"args\":{\"frame\":" << Span.Frame << ",\"id\":" << Span.PackedId << "}}";
		if (I + 1 < Spans.size())
		{
			Out << ',';
		}
		Out << '\n';
	}
	Out << "]}\n";
	return Out.str();
}

std::string FTaskTrace::ExportGraphvizDot() const
{
	std::vector<FImpl::FNodeEntry> Nodes;
	std::vector<FImpl::FEdgeEntry> Edges;
	Impl->CopyGraph(Nodes, Edges);

	std::ostringstream Out;
	Out << "digraph MahoTaskGraph {\n";
	Out << "  rankdir=LR;\n";
	for (const auto& Node : Nodes)
	{
		Out << "  n" << Node.PackedId << " [label=\"" << EscapeJson(Node.Name)
			<< "\\nF" << Node.Frame << "\"];\n";
	}
	for (const auto& Edge : Edges)
	{
		Out << "  n" << Edge.FromId << " -> n" << Edge.ToId << ";\n";
	}
	Out << "}\n";
	return Out.str();
}

std::string FTaskTrace::ExportPerfBundleJson() const
{
	std::vector<FImpl::FNodeEntry>            Nodes;
	std::vector<FImpl::FEdgeEntry>            Edges;
	std::vector<FImpl::FSpanEntry>            Spans;
	std::vector<FImpl::FFrameBoundaryEntry>   Frames;
	Impl->CopyGraph(Nodes, Edges);
	Impl->CopySpans(Spans);
	Impl->CopyFrameBoundaries(Frames);

	const FTaskTraceCaptureStatus Status = GetCaptureStatus();
	const char*                   Phase  = Status.bCompleted ? "completed" : (Status.bActive ? "capturing" : "idle");

	std::ostringstream Out;
	Out << "{\"schemaVersion\":1";
	Out << ",\"status\":\"" << Phase << "\"";
	Out << ",\"capture\":{"
		<< "\"active\":" << (Status.bActive ? "true" : "false")
		<< ",\"completed\":" << (Status.bCompleted ? "true" : "false")
		<< ",\"truncated\":" << (Status.bTruncated ? "true" : "false")
		<< ",\"warmupRemaining\":" << Status.WarmupRemaining
		<< ",\"targetFrames\":" << Status.TargetFrames
		<< ",\"capturedFrames\":" << Status.CapturedFrames
		<< ",\"startFrame\":" << Status.StartFrame
		<< ",\"endFrame\":" << Status.EndFrame
		<< ",\"spanCount\":" << Status.SpanCount
		<< ",\"nodeCount\":" << Status.NodeCount
		<< ",\"edgeCount\":" << Status.EdgeCount
		<< "}";

	Out << ",\"frames\":[";
	for (std::size_t I = 0; I < Frames.size(); ++I)
	{
		if (I != 0)
		{
			Out << ',';
		}
		const std::int64_t Duration = (Frames[I].EndUs >= Frames[I].StartUs)
			? (Frames[I].EndUs - Frames[I].StartUs)
			: 0;
		Out << "{\"frame\":" << Frames[I].Frame
			<< ",\"startUs\":" << Frames[I].StartUs
			<< ",\"endUs\":" << Frames[I].EndUs
			<< ",\"durationUs\":" << Duration << '}';
	}
	Out << ']';

	Out << ",\"nodes\":[";
	for (std::size_t I = 0; I < Nodes.size(); ++I)
	{
		if (I != 0)
		{
			Out << ',';
		}
		Out << "{\"id\":" << Nodes[I].PackedId << ",\"frame\":" << Nodes[I].Frame
			<< ",\"name\":\"" << EscapeJson(Nodes[I].Name) << "\"}";
	}
	Out << ']';

	Out << ",\"edges\":[";
	for (std::size_t I = 0; I < Edges.size(); ++I)
	{
		if (I != 0)
		{
			Out << ',';
		}
		Out << "{\"from\":" << Edges[I].FromId << ",\"to\":" << Edges[I].ToId << '}';
	}
	Out << ']';

	Out << ",\"spans\":[";
	for (std::size_t I = 0; I < Spans.size(); ++I)
	{
		if (I != 0)
		{
			Out << ',';
		}
		const FImpl::FSpanEntry& Span = Spans[I];
		Out << "{\"id\":" << Span.PackedId << ",\"frame\":" << Span.Frame
			<< ",\"name\":\"" << EscapeJson(Span.Name) << "\""
			<< ",\"cat\":\"" << ToTraceSpanCategoryName(Span.Category) << "\""
			<< ",\"tid\":" << Span.ThreadSlot
			<< ",\"ts\":" << Span.StartUs
			<< ",\"dur\":" << Span.DurationUs << '}';
	}
	Out << "]}\n";
	return Out.str();
}

bool FTaskTrace::WriteChromeTraceFile(std::string_view FilePath) const
{
	std::ofstream Out{ std::string(FilePath) };
	if (!Out)
	{
		return false;
	}
	Out << ExportChromeTraceJson();
	return Out.good();
}

bool FTaskTrace::WriteGraphvizDotFile(std::string_view FilePath) const
{
	std::ofstream Out{ std::string(FilePath) };
	if (!Out)
	{
		return false;
	}
	Out << ExportGraphvizDot();
	return Out.good();
}

bool FTaskTrace::WritePerfBundleFile(std::string_view FilePath) const
{
	std::ofstream Out{ std::string(FilePath) };
	if (!Out)
	{
		return false;
	}
	Out << ExportPerfBundleJson();
	return Out.good();
}

std::size_t FTaskTrace::RecordedEventCount() const noexcept
{
#if MAHO_WITH_TRACE
	return Impl->SpanCount.load(std::memory_order_relaxed);
#else
	return 0;
#endif
}

std::size_t FTaskTrace::RecordedEdgeCount() const noexcept
{
#if MAHO_WITH_TRACE
	return Impl->EdgeCount.load(std::memory_order_relaxed);
#else
	return 0;
#endif
}

std::int64_t FTaskTrace::NowMicros() noexcept
{
	const auto Delta = std::chrono::steady_clock::now() - GTraceEpoch;
	return std::chrono::duration_cast<std::chrono::microseconds>(Delta).count();
}

FTaskTrace& GetTaskTrace() noexcept
{
	static FTaskTrace* const Instance = new FTaskTrace();
	return *Instance;
}

// ── `FScopedTaskTrace` ─────────────────────────────────────────────────────────────────────────

FScopedTaskTrace::FScopedTaskTrace(std::string_view InName, ETraceSpanCategoryType InCategory,
	std::uint32_t InThreadSlot) noexcept
{
#if MAHO_WITH_TRACE
	FTaskTrace& Trace = GetTaskTrace();
	if (!Trace.IsEnabled())
	{
		return;
	}
	NamePtr    = InName.data();
	NameLen    = InName.size();
	Category   = InCategory;
	ThreadSlot = (InThreadSlot == 0xFFFFFFFFu) ? FTaskTrace::GetCurrentThreadSlot() : InThreadSlot;
	StartUs    = FTaskTrace::NowMicros();
	bActive    = true;
#else
	(void)InName;
	(void)InCategory;
	(void)InThreadSlot;
#endif
}

FScopedTaskTrace::~FScopedTaskTrace() noexcept
{
#if MAHO_WITH_TRACE
	if (!bActive)
	{
		return;
	}
	const std::int64_t EndUs = FTaskTrace::NowMicros();
	GetTaskTrace().RecordScope(std::string_view(NamePtr, NameLen), Category, ThreadSlot, StartUs,
		EndUs - StartUs, 0);
#endif
}

} // namespace Maho
