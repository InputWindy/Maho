/// @file
/// @brief One-stop frame-aware task execution environment (`FTaskSystem`):
///   - Private decentralized `FTaskGraph` + Pimpl `FMemoryAccessLedger` (exact byte-interval overlap + GC)
///   - Mode 1: static signature-recorded `FTaskBuffer` + zero-alloc linear-arena `FTaskSupplies`
///   - Mode 2: dynamic two-phase closure tasks (`AddTask(Name, SetupFn)`) with move-only captures
///   - Mode 3: chunked `ParallelFor` (`GrainSize` slicing for 10k+ ECS workloads with 1 ledger slot + implicit Join)
///   - Submit-thread ownership check (`MAHO_DO_CHECK`) catching accidental concurrent submits on scratch state.
#pragma once

#include <Core/Base/Fatal.h>
#include <Core/Task/AccessLedger.h>
#include <Core/Task/EventChannel.h>
#include <Core/Task/TaskBuffer.h>
#include <Core/Task/TaskBuilder.h>
#include <Core/Task/TaskGraph.h>
#include <Core/Task/TaskTrace.h>
#include <Core/Task/WorkerPool.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace Maho
{

struct FFrameAdvance
{
	std::uint64_t Frame        = 0;
	std::size_t   Slot         = 0;
	std::uint64_t RetiredFrame = 0;
};

class FTaskSystem
{
public:
	FTaskSystem(FWorkerPool& InPool, std::size_t InFramesInFlight = 2)
		: K(InFramesInFlight == 0 ? 1 : InFramesInFlight)
		, Ledger(K)
		, Graph(InPool)
	{
	}

	~FTaskSystem()
	{
		Shutdown();
	}

	FTaskSystem(const FTaskSystem&) = delete;
	FTaskSystem& operator=(const FTaskSystem&) = delete;

	void Shutdown()
	{
		Graph.Wait();
		InFlightFrames.clear();
		Ledger.Clear();
	}

	/// @brief Opens a new monotonic frame, retires `Frame - K` (with work-helping), and periodically
	///        reclaims expired ledger slots.
	FFrameAdvance Advance(std::uint64_t Frame)
	{
		FSubmitGuard Guard(bInSubmit);
		MAHO_CHECKF(Frame > CurrentFrame,
			"FTaskSystem::Advance: frame numbers must strictly increase (got %llu after %llu)",
			static_cast<unsigned long long>(Frame),
			static_cast<unsigned long long>(CurrentFrame));

		// The trace window is advanced HERE as well as in `FEngineRuntime::Run`: a host that drives a
		// bare `FTaskSystem` (MahoSandbox, a unit test) still gets correct frame attribution, and the
		// call is idempotent for the same frame number so a runtime host counts each frame exactly once.
		GetTaskTrace().NotifyFrameBegin(Frame);

		std::uint64_t RetiredFrame = 0;
		while (!InFlightFrames.empty() && (Frame - InFlightFrames.front().Frame) >= K)
		{
			RetiredFrame = InFlightFrames.front().Frame;
			if (!InFlightFrames.front().Handles.empty())
			{
				MAHO_TRACE_SCOPE("TaskSystem.AdvanceWait", ETraceSpanCategoryType::Wait);
				Graph.Wait(InFlightFrames.front().Handles);
			}
			InFlightFrames.pop_front();
		}

		if (RetiredFrame > 0 && (Frame % K) == 0)
		{
			(void)Ledger.CollectExpiredSlots(Frame);
		}

		CurrentFrame = Frame;
		InFlightFrames.push_back(FFrameRecord{ Frame, {} });
		return FFrameAdvance{ CurrentFrame, Slot(), RetiredFrame };
	}

	/// @brief Mode 1: Submits a pre-recorded `FTaskBuffer` with this frame's concrete `Supplies`.
	std::size_t Submit(const FTaskBuffer& Buffer, FTaskSupplies& Supplies)
	{
		FSubmitGuard Guard(bInSubmit);
		MAHO_CHECKF(CurrentFrame > 0, "FTaskSystem::Submit called before Advance()");
		MAHO_CHECKF(Buffer.IsReady(), "FTaskBuffer must be finalized with End() before Submit()");

		if (Buffer.RecordedSlot() != KAnySlot && Buffer.RecordedSlot() != Slot())
		{
			ReportError("FTaskSystem::Submit: FTaskBuffer was recorded for a different ring slot");
			return 0;
		}

		auto SupplySpan = Supplies.Items();
		for (FErasedSupply& S : SupplySpan)
		{
			S.Used = 0;
		}

		std::size_t SubmittedCount = 0;
		for (const FTaskBuffer::FRecord& Rec : Buffer.Entries())
		{
			FErasedSupply* Matched = nullptr;
			for (FErasedSupply& Candidate : SupplySpan)
			{
				if (Candidate.TypeId == Rec.TypeId && Candidate.Used < Candidate.Capacity)
				{
					Matched = &Candidate;
					break;
				}
			}

			if (Matched == nullptr)
			{
				ReportError("FTaskSystem::Submit: insufficient supply capacity for recorded task type");
				return SubmittedCount;
			}

			const std::size_t ElemIndex = Matched->Used++;
			const FTaskHandle Handle    = Matched->SubmitOne(
				Supplies.PayloadAt(Matched->ArenaOffset), ElemIndex, CurrentFrame,
				Ledger, Graph, ScratchPredecessors);

			InFlightFrames.back().Handles.push_back(Handle);
			++SubmittedCount;
		}

		for (const FErasedSupply& S : SupplySpan)
		{
			if (S.Used < S.Capacity)
			{
				ReportError("FTaskSystem::Submit: unused supply entries remained after buffer submission");
			}
		}

		Buffer.NoteSubmitted();
		return SubmittedCount;
	}

	/// @brief Mode 2: Dynamic two-phase closure submission (supports move-only captures!).
	template <typename TSetupFn>
	FTaskHandle AddTask(std::string_view Name, TSetupFn&& Setup)
	{
		FSubmitGuard Guard(bInSubmit);
		MAHO_CHECKF(CurrentFrame > 0, "FTaskSystem::AddTask called before Advance()");

		ScratchBuilder.Reset();
		auto ExecuteFn = std::forward<TSetupFn>(Setup)(ScratchBuilder);

		const std::span<const FAccessClaim> Claims = ScratchBuilder.DeclaredClaims();
		ScratchPredecessors.clear();
		Ledger.DerivePredecessors(CurrentFrame, Claims, ScratchPredecessors);

		for (const FTaskHandle& Extra : ScratchBuilder.ExplicitPredecessors())
		{
			if (Extra.IsValid()
				&& std::find(ScratchPredecessors.begin(), ScratchPredecessors.end(), Extra)
					== ScratchPredecessors.end())
			{
				ScratchPredecessors.push_back(Extra);
			}
		}

		const FTaskHandle Handle = Graph.Submit(
			std::move(ExecuteFn), ScratchPredecessors, Name, CurrentFrame);
		Ledger.Commit(Handle, CurrentFrame, Claims);
		InFlightFrames.back().Handles.push_back(Handle);
		return Handle;
	}

	/// @brief Mode 3: Chunked ParallelFor for large contiguous workloads (e.g. 10k+ ECS components).
	///
	/// Registers ONE range claim in the ledger (O(1) ledger work regardless of `Count`), fans out
	/// `ceil(Count / GrainSize)` independent chunk tasks in parallel, and commits ONE lightweight
	/// join handle back to the ledger so any downstream task reading/writing the same range or any
	/// element inside it automatically waits for all chunks to complete!
	///
	/// Example:
	///   System.ParallelFor("SimBodies", Bodies.size(), 256, [&](FTaskBuilder& B) {
	///       auto Writable = B.WriteSpan(Bodies);
	///       return [Writable, Dt](std::size_t Begin, std::size_t End) {
	///           for (std::size_t I = Begin; I < End; ++I) { Writable[I].Position += ...; }
	///       };
	///   });
	template <typename TSetupFn>
	FTaskHandle ParallelFor(std::string_view Name, std::size_t Count, std::size_t GrainSize, TSetupFn&& Setup)
	{
		FSubmitGuard Guard(bInSubmit);
		MAHO_CHECKF(CurrentFrame > 0, "FTaskSystem::ParallelFor called before Advance()");

		if (Count == 0)
		{
			return KInvalidTaskHandle;
		}
		if (GrainSize == 0)
		{
			GrainSize = 64;
		}

		ScratchBuilder.Reset();
		auto ChunkFn = std::forward<TSetupFn>(Setup)(ScratchBuilder);

		const std::span<const FAccessClaim> Claims = ScratchBuilder.DeclaredClaims();
		ScratchPredecessors.clear();
		Ledger.DerivePredecessors(CurrentFrame, Claims, ScratchPredecessors);

		for (const FTaskHandle& Extra : ScratchBuilder.ExplicitPredecessors())
		{
			if (Extra.IsValid()
				&& std::find(ScratchPredecessors.begin(), ScratchPredecessors.end(), Extra)
					== ScratchPredecessors.end())
			{
				ScratchPredecessors.push_back(Extra);
			}
		}

		const std::size_t NumChunks = (Count + GrainSize - 1u) / GrainSize;

		// Single-chunk fast path: no join node needed at all.
		if (NumChunks == 1)
		{
			const FTaskHandle OnlyHandle = Graph.Submit(
				[Fn = std::move(ChunkFn), Count]() mutable { Fn(0, Count); },
				ScratchPredecessors, Name, CurrentFrame);
			Ledger.Commit(OnlyHandle, CurrentFrame, Claims);
			InFlightFrames.back().Handles.push_back(OnlyHandle);
			return OnlyHandle;
		}

		// Zero heap allocation when the chunk lambda is small & copyable (e.g. TWriteSpan + Dt);
		// fall back to one shared_ptr only for large or move-only callables.
		using FChunkFn = std::decay_t<decltype(ChunkFn)>;
		ScratchChunkHandles.clear();
		ScratchChunkHandles.reserve(NumChunks);

		if constexpr (std::is_copy_constructible_v<FChunkFn> && sizeof(FChunkFn) <= 48)
		{
			for (std::size_t ChunkIdx = 0; ChunkIdx < NumChunks; ++ChunkIdx)
			{
				const std::size_t Begin = ChunkIdx * GrainSize;
				const std::size_t End   = std::min(Begin + GrainSize, Count);
				const FTaskHandle ChunkHandle = Graph.Submit(
					[Fn = ChunkFn, Begin, End]() { Fn(Begin, End); },
					ScratchPredecessors, Name, CurrentFrame);
				ScratchChunkHandles.push_back(ChunkHandle);
				InFlightFrames.back().Handles.push_back(ChunkHandle);
			}
		}
		else
		{
			auto SharedFn = std::make_shared<FChunkFn>(std::move(ChunkFn));
			for (std::size_t ChunkIdx = 0; ChunkIdx < NumChunks; ++ChunkIdx)
			{
				const std::size_t Begin = ChunkIdx * GrainSize;
				const std::size_t End   = std::min(Begin + GrainSize, Count);
				const FTaskHandle ChunkHandle = Graph.Submit(
					[SharedFn, Begin, End]() { (*SharedFn)(Begin, End); },
					ScratchPredecessors, Name, CurrentFrame);
				ScratchChunkHandles.push_back(ChunkHandle);
				InFlightFrames.back().Handles.push_back(ChunkHandle);
			}
		}

		// Lightweight join node (empty body) acts as the single frontier handle in the ledger.
		const FTaskHandle JoinHandle = Graph.Submit(
			FTaskCallable{}, ScratchChunkHandles, Name, CurrentFrame);
		Ledger.Commit(JoinHandle, CurrentFrame, Claims);
		InFlightFrames.back().Handles.push_back(JoinHandle);
		return JoinHandle;
	}

	/// @brief Convenience Mode 1 single-shot dispatch without pre-recording a buffer.
	template <auto Func, typename... TSupplied>
	FTaskHandle Dispatch(TSupplied... Args)
	{
		FSubmitGuard Guard(bInSubmit);
		MAHO_CHECKF(CurrentFrame > 0, "FTaskSystem::Dispatch called before Advance()");
		OneShotSupplies.Clear();
		OneShotSupplies.Add<Func>(std::move(Args)...);
		FErasedSupply& S = OneShotSupplies.Items()[0];

		FTaskHandle LastHandle{};
		for (std::size_t I = 0; I < S.Capacity; ++I)
		{
			LastHandle = S.SubmitOne(OneShotSupplies.PayloadAt(S.ArenaOffset), I, CurrentFrame,
				Ledger, Graph, ScratchPredecessors);
			InFlightFrames.back().Handles.push_back(LastHandle);
		}
		return LastHandle;
	}

	void Wait() { Graph.Wait(); }
	void Wait(FTaskHandle Handle) { Graph.Wait(Handle); }

	std::size_t CollectExpiredLedgerSlots()
	{
		FSubmitGuard Guard(bInSubmit);
		return Ledger.CollectExpiredSlots(CurrentFrame);
	}

	[[nodiscard]] std::uint64_t Frame() const noexcept { return CurrentFrame; }
	[[nodiscard]] std::size_t   Slot() const noexcept { return static_cast<std::size_t>(CurrentFrame % K); }
	[[nodiscard]] std::size_t   FramesInFlight() const noexcept { return K; }
	[[nodiscard]] std::size_t   LedgerActiveEntries() const noexcept { return Ledger.ActiveEntryCount(); }
	[[nodiscard]] std::size_t   LedgerTrackedSlots() const noexcept { return Ledger.TrackedSlotCount(); }

private:
	struct FSubmitGuard
	{
#if MAHO_DO_CHECK
		std::atomic<bool>& Flag;
		explicit FSubmitGuard(std::atomic<bool>& InFlag)
			: Flag(InFlag)
		{
			const bool bAlready = Flag.exchange(true, std::memory_order_acq_rel);
			MAHO_CHECKF(!bAlready,
				"FTaskSystem: concurrent or re-entrant submission detected! Submit/AddTask/ParallelFor "
				"must be called serially from the driving submission thread.");
		}
		~FSubmitGuard() { Flag.store(false, std::memory_order_release); }
#else
		explicit FSubmitGuard(std::atomic<bool>&) noexcept {}
#endif
	};

	struct FFrameRecord
	{
		std::uint64_t            Frame = 0;
		std::vector<FTaskHandle> Handles;
	};

	std::size_t              K            = 2;
	std::uint64_t            CurrentFrame = 0;
	std::atomic<bool>        bInSubmit{ false };
	FMemoryAccessLedger      Ledger;
	FTaskGraph               Graph;
	std::deque<FFrameRecord> InFlightFrames;
	FTaskBuilder             ScratchBuilder;
	std::vector<FTaskHandle> ScratchPredecessors;
	std::vector<FTaskHandle> ScratchChunkHandles;
	FTaskSupplies            OneShotSupplies;
};

} // namespace Maho
