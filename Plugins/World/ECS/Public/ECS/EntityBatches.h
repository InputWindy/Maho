/// @file Blocking, whole-chunk batches over a reusable column query.
#pragma once

#include <ECS/EntityColumns.h>
#include <Core/Task/TaskSystem.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace Maho
{

struct FColumnBatchPolicy
{
	std::size_t RowsPerTask = 1;
	std::size_t MaxTasks = 1;
};

struct FColumnBatchStats
{
	std::size_t Rows = 0;
	std::size_t BoundChunks = 0;
	std::size_t Ranges = 0;
	std::size_t Batches = 0;
	std::size_t WorkerTasks = 0;
	std::size_t JoinTasks = 0;
	std::size_t ReservedBytes = 0;
};

struct FColumnBatchTimings
{
	std::uint64_t PrepareNs = 0;
	std::uint64_t SubmitNs = 0;
	std::uint64_t WaitNs = 0;   ///< Prerequisite and join, including any work helped by this thread.
	std::uint64_t InlineNs = 0; ///< Includes traversal when the policy guarantees a single batch.
};

/// Construct and run on the task submission thread. The caller owns the phase:
/// keep the structure stable, serialize metadata access and fence outstanding
/// work before binding columns. A prerequisite must belong to this task graph.
/// Body is shared as const and may only mutate its own rows. No nested submits.
template <typename... TAccesses> requires Detail::CChunkAccesses<TAccesses...>
class TEntityBatches
{
public:
	explicit TEntityBatches(const FEntityQueryBuilder& Query,
		EColumnGroupingType InGrouping = EColumnGroupingType::Comparison)
		: Columns(Query, InGrouping)
	{
		Metrics.ReservedBytes = Columns.Stats().ReservedBytes;
	}

	[[nodiscard]] const FColumnBatchStats& Stats() const noexcept { return Metrics; }

	template <typename Fn>
	[[nodiscard]] bool RunChunks(FTaskSystem& Tasks, std::string_view Name, FColumnBatchPolicy Policy,
		Fn&& Body, FTaskHandle Prerequisite = {}, FColumnBatchTimings* Timings = nullptr)
	{
		return Run(Tasks, Name, Policy, Body, Prerequisite, Timings, Policy.MaxTasks == 1,
			[this](const auto& Visit) { return Columns.ForEachChunk(Visit); });
	}

	template <typename Fn>
	[[nodiscard]] bool RunSelected(FTaskSystem& Tasks, std::string_view Name, FColumnBatchPolicy Policy,
		std::span<const FActiveEntity> Selection, Fn&& Body, FTaskHandle Prerequisite = {},
		FColumnBatchTimings* Timings = nullptr)
	{
		return Run(Tasks, Name, Policy, Body, Prerequisite, Timings,
			Policy.MaxTasks == 1 || Selection.size() <= Policy.RowsPerTask,
			[this, Selection](const auto& Visit) { return Columns.ForEachSelected(Selection, Visit); });
	}

private:
	template <typename TAccess>
	using TSpan = std::conditional_t<Detail::TAccessResolver<TAccess>::bIsWrite,
		TWriteSpan<typename Detail::TAccessResolver<TAccess>::FValue>,
		TReadSpan<typename Detail::TAccessResolver<TAccess>::FValue>>;
	using FSlice = std::tuple<FEntityChunkInfo, TSpan<TAccesses>...>;

	struct FChunkEnd
	{
		std::size_t Rows;
		std::size_t Ranges;
	};

	struct FBatch
	{
		std::size_t Begin;
		std::size_t End;
		std::exception_ptr Error;
	};

	struct FRun
	{
		TEntityBatches& Plan;

		explicit FRun(TEntityBatches& Owner) noexcept : Plan(Owner)
		{
			Plan.bBusy = true;
			Plan.Metrics = {};
		}

		~FRun()
		{
			Plan.Slices.clear();
			Plan.ChunkEnds.clear();
			Plan.Batches.clear();
			const auto& Stats = Plan.Columns.Stats();
			Plan.Metrics.Rows = Stats.Rows;
			Plan.Metrics.BoundChunks = Stats.BoundChunks;
			Plan.Metrics.Ranges = Stats.Ranges;
			Plan.Metrics.ReservedBytes = Stats.ReservedBytes + Plan.Slices.capacity() * sizeof(FSlice)
				+ Plan.ChunkEnds.capacity() * sizeof(FChunkEnd) + Plan.Batches.capacity() * sizeof(FBatch);
			Plan.bBusy = false;
		}
	};

	// The synchronous terminal advances its counters before each visit. Record
	// cumulative ends so partitioning only scans chunks, even for fragmented rows.
	void Collect(FEntityChunkInfo Info, TSpan<TAccesses>... Spans)
	{
		Slices.emplace_back(Info, Spans...);
		const auto& Stats = Columns.Stats();
		if (ChunkEnds.size() != Stats.BoundChunks)
		{
			ChunkEnds.push_back({ Stats.Rows, Stats.Ranges });
		}
		else
		{
			ChunkEnds.back() = { Stats.Rows, Stats.Ranges };
		}
	}

	void Partition(FColumnBatchPolicy Policy)
	{
		const auto Rows = Columns.Stats().Rows;
		if (Rows == 0)
		{
			return;
		}
		const auto Target = std::max(Policy.RowsPerTask, 1 + (Rows - 1) / Policy.MaxTasks);
		FChunkEnd Start{};
		for (const auto& End : ChunkEnds)
		{
			if (End.Rows - Start.Rows >= Target || End.Rows == Rows)
			{
				Batches.push_back({ Start.Ranges, End.Ranges, {} });
				Start = End;
			}
		}
		Metrics.Batches = Batches.size();
	}

	template <typename Fn>
	void Execute(const FBatch& Batch, const Fn& Body)
	{
		for (auto I = Batch.Begin; I < Batch.End; ++I)
		{
			std::apply(Body, std::move(Slices[I]));
		}
	}

	template <typename Fn, typename FTraverse>
	bool Run(FTaskSystem& Tasks, std::string_view Name, FColumnBatchPolicy Policy, const Fn& Body,
		FTaskHandle Prerequisite, FColumnBatchTimings* Timings, bool bDirect, FTraverse Traverse)
	{
		if (std::this_thread::get_id() != OwnerThread || bBusy || Tasks.Frame() == 0
			|| Policy.RowsPerTask == 0 || Policy.MaxTasks == 0)
		{
			return false;
		}

		const FRun Scope(*this);
		using FClock = std::chrono::steady_clock;
		FClock::time_point Last;
		if (Timings)
		{
			*Timings = {};
			Last = FClock::now();
		}
		const auto Record = [&](std::uint64_t FColumnBatchTimings::* Field)
		{
			if (Timings)
			{
				const auto Now = FClock::now();
				const auto Ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Now - Last);
				Timings->*Field += static_cast<std::uint64_t>(Ns.count());
				Last = Now;
			}
		};

		if (Prerequisite.IsValid())
		{
			Tasks.Wait(Prerequisite);
			Record(&FColumnBatchTimings::WaitNs);
		}
		if (bDirect)
		{
			const bool Completed = Traverse(Body);
			Metrics.Batches = Columns.Stats().Rows == 0 ? 0 : 1;
			Record(&FColumnBatchTimings::InlineNs);
			return Completed;
		}

		if (!Traverse([this](FEntityChunkInfo Info, auto... Spans) { Collect(Info, Spans...); }))
		{
			return false;
		}
		Partition(Policy);
		Record(&FColumnBatchTimings::PrepareNs);
		if (Batches.empty())
		{
			return true;
		}
		if (Batches.size() == 1)
		{
			Execute(Batches.front(), Body);
			Record(&FColumnBatchTimings::InlineNs);
			return true;
		}

		Metrics.WorkerTasks = Batches.size();
		Metrics.JoinTasks = 1;
		try
		{
			const auto Join = Tasks.ParallelFor(Name, Batches.size(), 1, [&](FTaskBuilder& Builder)
			{
				Columns.DeclareClaims(Builder);
				return [this, &Body](std::size_t Begin, std::size_t End)
				{
					for (auto I = Begin; I < End; ++I)
					{
						auto& Batch = Batches[I];
						try
						{
							Execute(Batch, Body);
						}
						catch (...)
						{
							Batch.Error = std::current_exception();
						}
					}
				};
			});
			Record(&FColumnBatchTimings::SubmitNs);
			Tasks.Wait(Join);
			Record(&FColumnBatchTimings::WaitNs);
		}
		catch (...)
		{
			// A partial submission may already have borrowed slices without
			// returning a join handle. Drain before unwinding the phase.
			Tasks.Wait();
			throw;
		}
		for (const auto& Batch : Batches)
		{
			if (Batch.Error)
			{
				std::rethrow_exception(Batch.Error);
			}
		}
		return true;
	}

	const std::thread::id OwnerThread = std::this_thread::get_id();
	TEntityColumns<TAccesses...> Columns;
	std::vector<FSlice> Slices;
	std::vector<FChunkEnd> ChunkEnds;
	std::vector<FBatch> Batches;
	FColumnBatchStats Metrics;
	bool bBusy = false;
};

} // namespace Maho
