/// @file Single-writer XYZ streaming. See docs/ME03_STREAMING.md.
#pragma once

#include <Core/Task/WorkerPool.h>
#include <GameWorld/WorldStreamTypes.h>
#include <WorldPartition/SparsePartition.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <map>
#include <tuple>

namespace Maho
{

/// @brief Own on the fixed-step driver. Stop before destroying the borrowed pool or unloading source code.
/// Only Read runs in a worker. Read-only queries require a stable phase. Acquired payloads may outlive it.
class FWorldStreaming3d
{
	using EResult = EStreamResultType;
	using FPayload = std::shared_ptr<FStreamPayload3d>;
	static constexpr auto KEnd = (std::numeric_limits<std::uint64_t>::max)();

	struct FLess
	{
		bool operator()(FWorldCell3d A, FWorldCell3d B) const noexcept
		{
			return std::tie(A.X, A.Y, A.Z) < std::tie(B.X, B.Y, B.Z);
		}
	};

	// The task owns its input, output and cancellation flag. Only the completion mailbox is shared.
	struct FJob;
	struct FMailbox
	{
		std::mutex Mutex;
		std::condition_variable Changed;
		FJob* Head{};
		std::size_t Count{};
	};

	struct FJob
	{
		FMailbox* Mailbox{};
		FStreamTicket3d Ticket{};
		std::shared_ptr<const IStreamSource3d> Source;
		std::size_t Size{};
		std::size_t Scratch{};
		std::atomic<bool> Cancelled{};
		FStreamReceipt3d Receipt{};
		FPayload Output;
		FJob* Next{};
	};

	struct FSlot
	{
		FStreamCell3d Cell;
		std::uint64_t Registration{};
		std::uint64_t LastWanted{};
		FPayload Resident;
		FPayload Prepared;
		FJob* Job{};
		std::uint64_t Request{};
		std::size_t RootIndex{}; // One based while collecting region hits.
		bool bProbe{};
		bool bDraft{};
		bool bWanted{};
		bool bLoadedBefore{};

		[[nodiscard]] bool Current() const noexcept
		{
			return Resident && Resident->Ticket.Version == Cell.Content.Version;
		}
	};

	struct FRoot
	{
		std::int32_t Priority{};
		double Distance{};
		FSlot* Slot{};
	};

	struct FCapacity
	{
		FStreamUsage3d Needed{}, Added{};
		std::size_t Scratch{};
		std::uint64_t Tickets{};
	};

	struct FVisit
	{
		FSlot* Slot{};
		std::size_t Next{};
	};

public:
	/// @brief Exclusive, driver-owned reservation. The stream must outlive all uses of its views.
	/// Reset or destruction releases only the reservation, keeping the active request ready for retry.
	class FPublication
	{
		friend class FWorldStreaming3d;
		FWorldStreaming3d* Owner{};

	public:
		FPublication() noexcept = default;
		FPublication(const FPublication&) = delete;
		FPublication& operator=(const FPublication&) = delete;
		~FPublication() { Reset(); }

		[[nodiscard]] explicit operator bool() const noexcept { return Owner != nullptr; }

		/// @brief Both views expire on Reset, Commit or destruction. No ownership escapes preparation.
		[[nodiscard]] std::span<const FStreamChange3d> Changes() const noexcept
		{
			return Owner ? std::span<const FStreamChange3d>(Owner->PendingChanges)
				: std::span<const FStreamChange3d>{};
		}

		[[nodiscard]] const FStreamPayload3d* Preview(FWorldCell3d Key) const noexcept
		{
			if (!Owner)
			{
				return nullptr;
			}
			const auto It = Owner->Slots.find(Key);
			if (It == Owner->Slots.end())
			{
				return nullptr;
			}
			const auto& Slot = It->second;
			if (Slot.bWanted)
			{
				return Slot.Prepared ? Slot.Prepared.get() : Slot.Resident.get();
			}
			return Owner->WillRetain(Slot) ? Slot.Resident.get() : nullptr;
		}

		void Reset() noexcept
		{
			if (Owner)
			{
				Owner->Reservation = nullptr;
				Owner = nullptr;
			}
		}

		void Commit() noexcept
		{
			if (Owner)
			{
				Owner->Publish();
				Reset();
			}
		}
	};

	FWorldStreaming3d(FWorkerPool& InPool, FEntityGuid InWorld, FWorldGrid3d Grid, FStreamBudget3d InBudget)
		: Pool(InPool), World(InWorld), Partition(Grid), Budget(InBudget) {}

	FWorldStreaming3d(const FWorldStreaming3d&) = delete;
	FWorldStreaming3d& operator=(const FWorldStreaming3d&) = delete;

	~FWorldStreaming3d()
	{
		if (Reservation)
		{
			Reservation->Reset();
		}
		Cancel();
		std::unique_lock Lock(Mailbox.Mutex);
		Mailbox.Changed.wait(Lock, [&] { return Mailbox.Count == Jobs.size(); });
	}

	[[nodiscard]] FEntityGuid GetWorld() const noexcept { return World; }
	[[nodiscard]] bool HasRequest() const noexcept { return Active; }
	[[nodiscard]] std::uint64_t GetRevision() const noexcept { return Revision; }
	[[nodiscard]] const FSparsePartition3d& GetPartition() const noexcept { return Partition; }
	[[nodiscard]] bool IsResident(FWorldCell3d Key) const noexcept
	{
		return Partition.State(Key) == ESparseCellStateType::Loaded;
	}

	[[nodiscard]] std::shared_ptr<const FStreamPayload3d> Acquire(FWorldCell3d Key) const noexcept
	{
		const auto It = Slots.find(Key);
		return It == Slots.end() ? nullptr : It->second.Resident;
	}

	/// @brief Borrowed until the next successful commit. Value copies never pin bytes.
	[[nodiscard]] std::span<const FStreamChange3d> GetChanges() const noexcept { return Changes; }

	/// @brief Diagnostics describe the latest planning attempt, including a rejected replacement.
	[[nodiscard]] FStreamPlanStats3d GetPlanStats() const noexcept { return LastPlan; }
	[[nodiscard]] std::span<const FStreamDeferral3d> GetDeferrals() const noexcept { return Deferrals; }

	[[nodiscard]] FStreamStats3d GetStats() const
	{
		auto Snapshot = Stats;
		std::lock_guard Lock(Readers->Mutex);
		Snapshot.Readers = Readers->Usage;
		return Snapshot;
	}

	[[nodiscard]] bool Register(FStreamCell3d Cell)
	{
		if (Active || !World.IsValid() || LastRegistration == KEnd || !ValidContent(Cell.Content))
		{
			return false;
		}
		const auto [It, Added] = Slots.try_emplace(Cell.Key);
		if (!Added)
		{
			return false;
		}
		try
		{
			if (!Partition.Register({ Cell.Key, Cell.Bounds }))
			{
				Slots.erase(It);
				return false;
			}
		}
		catch (...)
		{
			Slots.erase(It);
			throw;
		}
		It->second.Cell = std::move(Cell);
		It->second.Registration = ++LastRegistration;
		return true;
	}

	/// @brief Replace the desired content. Published bytes keep their old version until a successful commit.
	[[nodiscard]] bool UpdateContent(FWorldCell3d Key, FStreamContent3d Content)
	{
		const auto It = Slots.find(Key);
		if (Active || It == Slots.end() || Content.Version <= It->second.Cell.Content.Version || !ValidContent(Content))
		{
			return false;
		}
		InvalidateRetention |= static_cast<bool>(It->second.Resident);
		It->second.Cell.Content = std::move(Content);
		return true;
	}

	[[nodiscard]] bool Unregister(FWorldCell3d Key)
	{
		const auto It = Slots.find(Key);
		if (Active || It == Slots.end() || It->second.Resident || !Partition.Unregister(Key))
		{
			return false;
		}
		Slots.erase(It);
		return true;
	}

	/// @brief Freeze a complete target set. A valid replacement preserves overlapping reads.
	/// On rejection the previous batch remains intact. Empty regions with retention off force an unload.
	[[nodiscard]] EStreamResultType Request(std::uint64_t TargetStep, std::span<const FStreamRegion3d> Regions,
		EStreamSelectionType Selection = EStreamSelectionType::RequireAll, bool AllowRetention = true)
	{
		if (Reservation)
		{
			return EResult::Invalid;
		}
		LastPlan = {};
		Deferrals.clear();
		Roots.clear();
		if (!World.IsValid() || TargetStep <= LastStep || !WorldSpaceDetail::ValidGrid(Partition.GetGrid()))
		{
			return EResult::Invalid;
		}
		if (Revision == KEnd)
		{
			return EResult::Exhausted;
		}

		struct FClearMarks
		{
			std::vector<FSlot*>& Touched;
			std::vector<FRoot>& Roots;
			std::vector<FSlot*>& Probe;
			~FClearMarks()
			{
				for (auto* Slot : Touched)
				{
					Slot->bDraft = false;
				}
				Touched.clear();
				for (auto& Root : Roots)
				{
					Root.Slot->RootIndex = 0;
				}
				for (auto* Slot : Probe)
				{
					Slot->bProbe = false;
				}
				Probe.clear();
			}
		} Guard{ Touched, Roots, Probe };

		const auto Result = BuildDraft(Regions, Selection);
		if (Result != EResult::Accepted)
		{
			++Stats.Rejected;
			return Result;
		}

		for (auto* Slot : Plan)
		{
			if (!Slot->bDraft)
			{
				Discard(*Slot);
			}
		}
		Plan.swap(Draft);
		Active = true;
		Step = TargetStep;
		Retain = AllowRetention && !InvalidateRetention;
		Outstanding = NextLoad = Stats.Backlog = 0;
		for (auto* Slot : Plan)
		{
			Slot->bWanted = true;
			if (Slot->Current() || Slot->Prepared)
			{
				continue;
			}
			++Outstanding;
			if (!Slot->Job)
			{
				if (!Slot->Request)
				{
					Slot->Request = ++LastRequest;
				}
				++Stats.Backlog;
			}
		}
		Dispatch();
		return EResult::Accepted;
	}

	/// @brief No effect during a reservation. Cancelled sources stay charged until collected.
	void Cancel() noexcept
	{
		if (Reservation)
		{
			return;
		}
		for (auto* Slot : Plan)
		{
			Discard(*Slot);
		}
		Plan.clear();
		Active = false;
		Stats.Backlog = 0;
	}

	/// @brief Nonblocking. A pending business batch must keep its original target step.
	[[nodiscard]] EStreamResultType Pump()
	{
		FJob* Job;
		{
			std::lock_guard Lock(Mailbox.Mutex);
			Job = std::exchange(Mailbox.Head, nullptr);
			Mailbox.Count = 0;
		}
		bool Failed = false;
		while (Job)
		{
			auto* Next = Job->Next;
			Failed |= !Collect(*Job);
			const auto RequestId = Job->Ticket.Request;
			Jobs.erase(RequestId);
			Job = Next;
		}
		if (Failed)
		{
			Cancel();
			return EResult::SourceFailed;
		}
		if (!Active)
		{
			return EResult::Idle;
		}
		if (!Outstanding)
		{
			return EResult::Ready;
		}
		Dispatch();
		return Jobs.empty() ? EResult::BlockedByReaders : EResult::Pending;
	}

	/// @brief Wait without executing source code on the driver. External reader pressure is reported to the caller.
	[[nodiscard]] EStreamResultType Wait()
	{
		for (;;)
		{
			const auto Result = Pump();
			if (Result != EResult::Pending)
			{
				return Result;
			}
			std::unique_lock Lock(Mailbox.Mutex);
			Mailbox.Changed.wait(Lock, [&] { return Mailbox.Head != nullptr; });
		}
	}

	/// @brief Nonblocking. Ready reserves the next revision for Out. Conflicts leave both owners intact.
	[[nodiscard]] EStreamResultType PrepareCommit(std::uint64_t TargetStep, FPublication& Out)
	{
		if (Reservation || Out)
		{
			return EResult::Invalid;
		}
		if (!Active)
		{
			return EResult::Idle;
		}
		if (Step != TargetStep)
		{
			return EResult::WrongStep;
		}
		const auto Result = Pump();
		if (Result != EResult::Ready)
		{
			return Result;
		}

		NextResidents.clear();
		PendingChanges.clear();
		for (auto* Slot : Residents)
		{
			if (!Slot->bWanted)
			{
				if (WillRetain(*Slot))
				{
					NextResidents.push_back(Slot);
				}
				else
				{
					PendingChanges.push_back({ Slot->Cell.Key, Slot->Resident->Ticket, {} });
				}
			}
		}
		for (auto* Slot : Plan)
		{
			NextResidents.push_back(Slot);
			if (Slot->Prepared)
			{
				if (Slot->Prepared->Ticket != TicketOf(*Slot))
				{
					return EResult::Invalid;
				}
				PendingChanges.push_back({ Slot->Cell.Key,
					Slot->Resident ? Slot->Resident->Ticket : FStreamTicket3d{}, Slot->Prepared->Ticket });
			}
			else if (!Slot->Current())
			{
				return EResult::Invalid;
			}
		}
		if (PendingChanges.size() > KEnd - Partition.GetRevision())
		{
			return EResult::Exhausted;
		}
		std::sort(PendingChanges.begin(), PendingChanges.end(), [](const auto& A, const auto& B)
		{
			return FLess{}(A.Key, B.Key);
		});
		Reservation = &Out;
		Out.Owner = this;
		return EResult::Ready;
	}

	/// @brief Exclusive boundary. No state is published on any result other than Committed.
	[[nodiscard]] EStreamResultType Commit(std::uint64_t TargetStep)
	{
		FPublication Publication;
		const auto Result = PrepareCommit(TargetStep, Publication);
		if (Result != EResult::Ready)
		{
			return Result == EResult::Idle ? EResult::WrongStep : Result;
		}
		Publication.Commit();
		return EResult::Committed;
	}

private:
	bool WillRetain(const FSlot& Slot) const noexcept
	{
		return Retain && Slot.Resident && Step - Slot.LastWanted <= Budget.RetainSteps;
	}

	void Publish() noexcept
	{
		for (const auto& Change : PendingChanges)
		{
			auto& Slot = Slots.find(Change.Key)->second;
			if (Slot.Resident)
			{
				Stats.Resident.Remove(Slot.Resident->Size);
				Slot.Resident->Retire(Readers);
				Slot.Resident.reset();
				if (!Change.After.Request)
				{
					++Stats.Unloads;
					Stats.MaxUnloadDelay = (std::max)(Stats.MaxUnloadDelay, Step - Slot.LastWanted - 1);
				}
			}
			if (Slot.Prepared)
			{
				Stats.Prepared.Remove(Slot.Prepared->Size);
				Stats.Resident.Add(Slot.Prepared->Size);
				Slot.Resident = std::move(Slot.Prepared);
			}
			// Membership and revision space are guaranteed by exclusive registration and preflight.
			(void)Partition.SetLoaded(Change.Key, static_cast<bool>(Slot.Resident));
		}
		for (auto* Slot : Plan)
		{
			Slot->LastWanted = Step;
			Slot->bWanted = false;
			Slot->Request = 0;
		}
		Plan.clear();
		Residents.swap(NextResidents);
		Changes.swap(PendingChanges);
		Active = InvalidateRetention = false;
		LastStep = Step;
		++Revision;
	}

	static bool ValidContent(FStreamContent3d& Content)
	{
		if (!Content.Version || !Content.Bytes || !Content.Source)
		{
			return false;
		}
		auto& Edges = Content.Dependencies;
		std::sort(Edges.begin(), Edges.end(), FLess{});
		Edges.erase(std::unique(Edges.begin(), Edges.end()), Edges.end());
		return true;
	}

	FStreamTicket3d TicketOf(const FSlot& Slot) const noexcept
	{
		return { World, Slot.Cell.Key, Slot.Registration, Slot.Request, Slot.Cell.Content.Version };
	}

	// Highest priority root claims its whole closure first. Iterative postorder avoids recursion and
	// handles cycles: independent byte reads have no dependency on each other, only publication does.
	EResult BuildDraft(std::span<const FStreamRegion3d> Regions, EStreamSelectionType Selection)
	{
		Draft.clear();
		Stack.clear();
		for (const auto& Region : Regions)
		{
			FSparseQueryStats Query;
			if (!Region.Focus.IsFinite() || !Partition.Query(Region.Bounds, Hits, &Query))
			{
				return EResult::Invalid;
			}
			LastPlan.NodesVisited += Query.NodesVisited;
			LastPlan.LeavesTested += Query.LeavesTested;
			LastPlan.Hits += Hits.size();
			for (const auto& Hit : Hits)
			{
				const auto& P = Region.Focus;
				const auto& Box = Hit.Bounds;
				const double Distance = std::hypot(P.X - std::clamp(P.X, Box.Min.X, Box.Max.X),
					P.Y - std::clamp(P.Y, Box.Min.Y, Box.Max.Y), P.Z - std::clamp(P.Z, Box.Min.Z, Box.Max.Z));
				if (!std::isfinite(Distance))
				{
					return EResult::Invalid;
				}
				auto& Slot = Slots.find(Hit.Key)->second;
				if (!Slot.RootIndex)
				{
					Roots.push_back({ Region.Priority, Distance, &Slot });
					Slot.RootIndex = Roots.size();
				}
				else
				{
					auto& Previous = Roots[Slot.RootIndex - 1];
					if (std::tie(Region.Priority, Distance) < std::tie(Previous.Priority, Previous.Distance))
					{
						Previous = { Region.Priority, Distance, &Slot };
					}
				}
			}
		}
		std::sort(Roots.begin(), Roots.end(), [](const auto& A, const auto& B)
		{
			const auto& L = A.Slot->Cell;
			const auto& R = B.Slot->Cell;
			return std::tie(A.Priority, L.Priority, A.Distance, L.Key.X, L.Key.Y, L.Key.Z)
				< std::tie(B.Priority, R.Priority, B.Distance, R.Key.X, R.Key.Y, R.Key.Z);
		});

		LastPlan.Roots = Roots.size();
		FCapacity Total;
		for (const auto& Root : Roots)
		{
			const auto Begin = Draft.size();
			Visit(Root.Slot);
			while (!Stack.empty())
			{
				auto& Top = Stack.back();
				const auto& Edges = Top.Slot->Cell.Content.Dependencies;
				if (Top.Next == Edges.size())
				{
					Draft.push_back(Top.Slot);
					Stack.pop_back();
					continue;
				}
				++LastPlan.EdgesVisited;
				const auto It = Slots.find(Edges[Top.Next++]);
				if (It == Slots.end())
				{
					return EResult::MissingDependency;
				}
				Visit(&It->second);
			}

			auto Candidate = Total;
			bool Fits = true;
			for (std::size_t I = Begin; I < Draft.size(); ++I)
			{
				if (!Include(Candidate, *Draft[I]))
				{
					Fits = false;
					break;
				}
			}
			if (Fits)
			{
				Total = Candidate;
				continue;
			}
			if (Selection != EStreamSelectionType::ByPriority)
			{
				return EResult::TooLarge;
			}
			// Roll back this root and its unique edges only. Shared dependencies remain selected.
			while (Touched.size() > Begin)
			{
				Touched.back()->bDraft = false;
				Touched.pop_back();
			}
			Draft.resize(Begin);
			const auto Reason = Begin && FitsAlone(Root.Slot)
				? EStreamDeferralType::RemainingBudget : EStreamDeferralType::OversizedClosure;
			Deferrals.push_back({ Root.Slot->Cell.Key, Reason });
		}
		LastPlan.Selected = Draft.size();
		if (Draft.empty() && !Roots.empty())
		{
			return EResult::TooLarge;
		}
		// Check transition space after ranking. Old low-priority data cannot influence the winner.
		if (Stats.Resident.Entries > Budget.MaxEntries - Total.Added.Entries
			|| Stats.Resident.Bytes > Budget.MaxBytes - Total.Added.Bytes - Total.Scratch)
		{
			return EResult::NeedsUnload;
		}
		return Total.Tickets > KEnd - LastRequest ? EResult::Exhausted : EResult::Accepted;
	}

	void Visit(FSlot* Slot)
	{
		if (!Slot->bDraft)
		{
			Touched.push_back(Slot);
			Slot->bDraft = true;
			Stack.push_back({ Slot });
		}
	}

	// Leave room for one decoder alongside the complete output set, even if jobs finish in reverse.
	bool Include(FCapacity& Total, const FSlot& Slot) const noexcept
	{
		const auto& Content = Slot.Cell.Content;
		if (Total.Needed.Entries == Budget.MaxEntries || Content.Bytes > Budget.MaxBytes - Total.Needed.Bytes)
		{
			return false;
		}
		Total.Needed.Add(Content.Bytes);
		if (!Slot.Current())
		{
			if (!Budget.MaxInFlight || Content.Bytes > Budget.MaxInFlightBytes
				|| Content.ScratchBytes > Budget.MaxInFlightBytes - Content.Bytes)
			{
				return false;
			}
			Total.Added.Add(Content.Bytes);
			Total.Scratch = (std::max)(Total.Scratch, Content.ScratchBytes);
			Total.Tickets += !Slot.Request;
		}
		return Total.Scratch <= Budget.MaxBytes - Total.Needed.Bytes;
	}

	// Diagnose rejected roots against an empty selection, counting shared prerequisites again.
	bool FitsAlone(FSlot* Root)
	{
		FCapacity Total;
		Probe.push_back(Root);
		Root->bProbe = true;
		bool Fits = true;
		for (std::size_t I = 0; I < Probe.size(); ++I)
		{
			if (!Include(Total, *Probe[I]))
			{
				Fits = false;
				break;
			}
			for (const auto& Key : Probe[I]->Cell.Content.Dependencies)
			{
				++LastPlan.EdgesVisited;
				auto* Slot = &Slots.find(Key)->second;
				if (!Slot->bProbe)
				{
					Probe.push_back(Slot);
					Slot->bProbe = true;
				}
			}
		}
		for (auto* Slot : Probe)
		{
			Slot->bProbe = false;
		}
		Probe.clear();
		return Fits;
	}

	void Discard(FSlot& Slot) noexcept
	{
		Slot.bWanted = false;
		Slot.Request = 0;
		if (Slot.Job)
		{
			Slot.Job->Cancelled.store(true);
			Slot.Job = nullptr;
			++Stats.Cancelled;
		}
		if (Slot.Prepared)
		{
			Stats.Prepared.Remove(Slot.Prepared->Size);
			Slot.Prepared.reset();
		}
	}

	void Dispatch()
	{
		while (NextLoad < Plan.size() && Jobs.size() < Budget.MaxInFlight)
		{
			auto& Slot = *Plan[NextLoad];
			if (Slot.Current() || Slot.Prepared || Slot.Job)
			{
				++NextLoad;
				continue;
			}
			const auto& Content = Slot.Cell.Content;
			const auto Cost = Content.Bytes + Content.ScratchBytes;
			const auto Used = GetStats();
			if (Used.Entries() >= Budget.MaxEntries || Cost > Budget.MaxBytes - Used.Bytes()
				|| Cost > Budget.MaxInFlightBytes - Used.InFlight.Bytes)
			{
				break; // Strict FIFO among the remaining priority-ordered requests.
			}
			auto& Job = Jobs.try_emplace(Slot.Request).first->second;
			Job.Ticket = TicketOf(Slot);
			Job.Mailbox = &Mailbox;
			Job.Source = Content.Source;
			Job.Size = Content.Bytes;
			Job.Scratch = Content.ScratchBytes;
			try
			{
				Pool.Enqueue({ &Execute, &Job });
			}
			catch (...)
			{
				Jobs.erase(Slot.Request);
				throw;
			}
			Slot.Job = &Job;
			++NextLoad;
			--Stats.Backlog;
			Stats.InFlight.Add(Cost);
			Stats.ScratchBytes += Content.ScratchBytes;
			++Stats.Loads;
			Stats.Reloads += Slot.bLoadedBefore;
			Slot.bLoadedBefore = true;
			Stats.PeakInFlight = (std::max)(Stats.PeakInFlight, Stats.InFlight.Entries);
			Stats.PeakInFlightBytes = (std::max)(Stats.PeakInFlightBytes, Stats.InFlight.Bytes);
			Stats.PeakBytes = (std::max)(Stats.PeakBytes, Used.Bytes() + Cost);
			Stats.PeakEntries = (std::max)(Stats.PeakEntries, Used.Entries() + 1);
		}
		Stats.PeakBacklog = (std::max)(Stats.PeakBacklog, Stats.Backlog);
	}

	static void Execute(void* Context) noexcept
	{
		auto& Job = *static_cast<FJob*>(Context);
		try
		{
			if (!Job.Cancelled.load())
			{
				Job.Output.reset(new FStreamPayload3d(Job.Ticket, Job.Size));
				std::unique_ptr<std::byte[]> Scratch;
				if (Job.Scratch)
				{
					Scratch = std::make_unique_for_overwrite<std::byte[]>(Job.Scratch);
				}
				Job.Receipt = Job.Source->Read(Job.Ticket, { Job.Output->Data.get(), Job.Size },
					{ Scratch.get(), Job.Scratch }, Job.Cancelled);
			}
		}
		catch (...)
		{
			Job.Receipt = {};
		}
		// Last interaction with the task and mailbox. The driver may delete both after unlock.
		auto& Box = *Job.Mailbox;
		std::lock_guard Lock(Box.Mutex);
		Job.Next = Box.Head;
		Box.Head = &Job;
		++Box.Count;
		Box.Changed.notify_one();
	}

	bool Collect(FJob& Job) noexcept
	{
		Stats.InFlight.Remove(Job.Size + Job.Scratch);
		Stats.ScratchBytes -= Job.Scratch;
		const auto It = Slots.find(Job.Ticket.Key);
		if (Job.Cancelled.load() || It == Slots.end() || !It->second.bWanted || It->second.Job != &Job)
		{
			++Stats.Stale;
			return true;
		}
		auto& Slot = It->second;
		Slot.Job = nullptr;
		if (Job.Ticket != TicketOf(Slot) || !Job.Output || Job.Receipt.Ticket != Job.Ticket
			|| Job.Receipt.BytesRead != Job.Size)
		{
			++Stats.Failures;
			return false;
		}
		Slot.Prepared = std::move(Job.Output);
		Stats.Prepared.Add(Job.Size);
		--Outstanding;
		return true;
	}

	FWorkerPool& Pool;
	const FEntityGuid World;
	FSparsePartition3d Partition;
	const FStreamBudget3d Budget;
	std::map<FWorldCell3d, FSlot, FLess> Slots;
	FMailbox Mailbox;
	std::map<std::uint64_t, FJob> Jobs;
	std::shared_ptr<FStreamPayload3d::FReaders> Readers = std::make_shared<FStreamPayload3d::FReaders>();
	FStreamStats3d Stats{};
	FStreamPlanStats3d LastPlan{};
	std::vector<FStreamDeferral3d> Deferrals;
	std::uint64_t LastRegistration{}, LastRequest{}, LastStep{}, Revision{}, Step{};
	std::size_t NextLoad{}, Outstanding{};
	bool Active{}, Retain{}, InvalidateRetention{};
	FPublication* Reservation{};

	// Reuse high-water buffers. Only Plan and Residents survive a registration phase.
	std::vector<FSparseCell3d> Hits;
	std::vector<FRoot> Roots;
	std::vector<FVisit> Stack;
	std::vector<FSlot*> Touched, Probe, Draft, Plan, Residents, NextResidents;
	std::vector<FStreamChange3d> Changes, PendingChanges;
};

} // namespace Maho
