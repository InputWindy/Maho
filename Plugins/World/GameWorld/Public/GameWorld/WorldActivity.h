/// @file Fixed-step spatial interest and independent ECS consumers. See docs/ME03_WORLD_ACTIVITY.md.
#pragma once

#include <ECS/EntityActiveSet.h>
#include <WorldPartition/SparsePartition.h>

#include <map>
#include <memory>
#include <optional>
#include <tuple>

namespace Maho
{

enum class EActivityStatusType : std::uint8_t
{
	Ready, Busy, InvalidWorld, InvalidRevision, InvalidCell, InvalidMember, InvalidInterest, CapacityExceeded
};

struct FActivityCell3d
{
	FWorldCell3d Key{};
	std::uint64_t BeforeRequest{};
	std::uint64_t AfterRequest{}; // Zero means absent. Equal nonzero requests revalidate a changed registration box.
};

struct FActivityMember3d
{
	FEntity Entity{};
	FWorldCell3d Key{};
	std::uint64_t Request{}; // Zero removes this member.
	FBox3d Bounds{};
	std::uint64_t BeforeRequest{};
};

struct FActivityInterest3d
{
	std::size_t System{};
	std::optional<FBox3d> Bounds; // One closed box per consumer. nullopt suspends spatial activity.
};

struct FActivityPublication3d
{
	FEntityGuid World{};
	std::uint64_t Revision{};
	std::uint64_t Step{};
	std::span<const FActivityCell3d> Cells{};
	std::span<const FActivityMember3d> Members{};
	std::span<const FActivityInterest3d> Interests{};
};

struct FActivityTarget3d
{
	FEntityGuid World{};
	FEntity Entity{};
	std::uint64_t Binding{}; // Revision at entry into this residency. Expires even on A -> B -> A.
	bool operator==(const FActivityTarget3d&) const = default;
};

struct FActivityWork3d
{
	std::size_t Queries{};
	std::size_t Nodes{};
	std::size_t CellHits{};
	std::size_t MembersTested{};
	std::size_t Removed{};
	std::size_t Notifications{};
};

struct FActivityScratch3d
{
	std::size_t CellEdits{};
	std::size_t MemberEdits{};
	std::size_t Retirements{};
	std::size_t QueryHits{};
	std::size_t ActionsPerSystem{};
};

struct FActivityBacklog3d
{
	std::size_t Occupied{};
	std::size_t Pending{};
	std::size_t Scheduled{};
	std::size_t Due{};
	std::uint64_t LongestWait{};
	std::uint64_t LatestOverdue{};
};

namespace WorldActivityDetail
{
struct FEntityLess
{
	bool operator()(FEntity A, FEntity B) const noexcept
	{
		return std::tie(A.Index, A.Generation) < std::tie(B.Index, B.Generation);
	}
};

struct FCellLess
{
	bool operator()(FWorldCell3d A, FWorldCell3d B) const noexcept
	{
		return std::tie(A.X, A.Y, A.Z) < std::tie(B.X, B.Y, B.Z);
	}
};

// Reserve both tree indexes up front. Node handles let the same slots cycle
// through different identities and deadlines without a heap call in Commit.
template<class K, class V, class Less = std::less<K>>
class TSlots
{
	using FMap = std::map<K, V, Less>;
	FMap Tree;
	std::vector<typename FMap::node_type> Free;

public:
	explicit TSlots(std::size_t Capacity)
	{
		Free.reserve(Capacity);
		for (std::size_t I = 0; I < Capacity; ++I)
		{
			Free.push_back(Tree.extract(Tree.try_emplace(K{}).first));
		}
	}

	[[nodiscard]] const FMap& Items() const noexcept { return Tree; }

	[[nodiscard]] V* Find(K Key) noexcept
	{
		const auto It = Tree.find(Key);
		return It == Tree.end() ? nullptr : &It->second;
	}

	// Caller checks uniqueness and available capacity.
	V& Insert(K Key, V Value = {}) noexcept
	{
		auto& Node = Free.back();
		Node.key() = Key;
		Node.mapped() = Value;
		auto Result = Tree.insert(std::move(Node));
		Free.pop_back();
		return Result.position->second;
	}

	void Erase(K Key) noexcept { Free.push_back(Tree.extract(Key)); }
};

struct FAction
{
	FEntity Entity;
	bool Reset;
	bool Enter;
};

struct FConsumer
{
	using FDeadline = std::pair<std::uint64_t, std::uint64_t>;
	static constexpr std::size_t KNone = (std::numeric_limits<std::size_t>::max)();
	struct FRequest
	{
		FDeadline Alarm{};
		std::size_t PendingIndex = KNone;
		std::uint64_t Since{};
		bool Explicit{};
	};

	FEntityActiveSet Set;
	const std::size_t Capacity;
	TSlots<FEntity, FRequest, FEntityLess> Requests;
	TSlots<FDeadline, FEntity> Timers;
	std::vector<FEntity> Pending;
	std::vector<FEntity> Batch;
	std::vector<FAction> Actions;
	std::optional<FBox3d> Interest;
	std::optional<FBox3d> NextInterest;
	bool Changed{};
	bool Prepared{};

	FConsumer(std::uint32_t Rows, std::uint32_t Slots, std::initializer_list<const void*> Watched)
		: Set(Rows, Watched), Capacity(Slots), Requests(Slots), Timers(Slots)
	{
		Pending.reserve(Slots);
		Batch.reserve(Slots);
	}

	[[nodiscard]] FRequest* Acquire(FEntity Entity) noexcept
	{
		if (auto* Existing = Requests.Find(Entity))
		{
			return Existing;
		}
		return Requests.Items().size() < Capacity ? &Requests.Insert(Entity) : nullptr;
	}

	void Wake(FRequest& Request, FEntity Entity, std::uint64_t Step, bool Explicit) noexcept
	{
		if (Request.PendingIndex == KNone)
		{
			Request.Since = Step;
			Request.PendingIndex = Pending.size();
			Pending.push_back(Entity);
		}
		Request.Explicit |= Explicit;
	}

	void Drop(FEntity Entity, bool Reset) noexcept
	{
		auto* Work = Requests.Find(Entity);
		if (!Work || (!Reset && Work->Explicit))
		{
			return;
		}
		if (Work->PendingIndex != KNone)
		{
			Requests.Find(Pending.back())->PendingIndex = Work->PendingIndex;
			Pending[Work->PendingIndex] = Pending.back();
			Pending.pop_back();
			Work->PendingIndex = KNone;
		}
		if (Work->Alarm.second)
		{
			if (!Reset)
			{
				return;
			}
			Timers.Erase(Work->Alarm);
		}
		Requests.Erase(Entity);
	}

	void Disarm(FEntity Entity, FRequest& Work) noexcept
	{
		Timers.Erase(Work.Alarm);
		Work.Alarm = {};
		if (Work.PendingIndex == KNone)
		{
			Requests.Erase(Entity);
		}
	}

	// Each affected identity occurs once, even if its interest and its cell
	// both change. Count departures before arrivals to allow a full swap.
	[[nodiscard]] bool Fits() noexcept
	{
		auto Total = Requests.Items().size();
		for (const auto& Action : Actions)
		{
			const auto* Work = Requests.Find(Action.Entity);
			if (Action.Enter)
			{
				Total += !Work;
			}
			else if (Work && (Action.Reset || (!Work->Explicit && !Work->Alarm.second)))
			{
				--Total;
			}
		}
		return Total <= Capacity;
	}

	void Apply(std::uint64_t Step) noexcept
	{
		Interest = NextInterest;
		for (const auto& Action : Actions)
		{
			if (Action.Reset || !Action.Enter)
			{
				Drop(Action.Entity, Action.Reset);
			}
		}
		for (const auto& Action : Actions)
		{
			if (Action.Enter)
			{
				Wake(*Acquire(Action.Entity), Action.Entity, Step, false);
			}
		}
	}

	void Collect(std::uint64_t Step) noexcept
	{
		Batch.assign(Pending.begin(), Pending.end());
		for (const auto& [When, Entity] : Timers.Items())
		{
			if (When.first > Step)
			{
				break;
			}
			if (Requests.Find(Entity)->PendingIndex == KNone)
			{
				Batch.push_back(Entity);
			}
		}
	}

	void Consume(std::uint64_t Step) noexcept
	{
		for (const auto Entity : Pending)
		{
			auto& Work = *Requests.Find(Entity);
			Work.PendingIndex = KNone;
			Work.Explicit = false;
			if (!Work.Alarm.second)
			{
				Requests.Erase(Entity);
			}
		}
		Pending.clear();
		const auto& Due = Timers.Items();
		while (!Due.empty() && Due.begin()->first.first <= Step)
		{
			const auto Entity = Due.begin()->second;
			Disarm(Entity, *Requests.Find(Entity));
		}
	}

	// Diagnostic inspection is explicitly proportional to pending and due work.
	[[nodiscard]] FActivityBacklog3d Backlog(std::uint64_t Step) noexcept
	{
		FActivityBacklog3d Result{ Requests.Items().size(), Pending.size(), Timers.Items().size() };
		for (const auto Entity : Pending)
		{
			Result.LongestWait = (std::max)(Result.LongestWait, Step - Requests.Find(Entity)->Since);
		}
		for (const auto& Alarm : Timers.Items())
		{
			if (Alarm.first.first > Step)
			{
				break;
			}
			++Result.Due;
			Result.LatestOverdue = (std::max)(Result.LatestOverdue, Step - Alarm.first.first);
		}
		return Result;
	}
};
} // namespace WorldActivityDetail

/// One world instance and one registry for this owner's entire lifetime. The
/// driver serializes publication and selection at structure-stable barriers.
class FWorldActivity3d
{
	using FConsumer = WorldActivityDetail::FConsumer;
	using FEntityLess = WorldActivityDetail::FEntityLess;
	using FCellLess = WorldActivityDetail::FCellLess;
	using EStatus = EActivityStatusType;
	struct FMember;
	struct FCell
	{
		std::uint64_t Request{};
		FMember* Head{};
	};
	struct FMember
	{
		FEntity Entity{};
		FWorldCell3d Key{};
		FBox3d Bounds{};
		std::uint64_t Binding{};
		FMember* Next{};
		FMember** Link{}; // Stable map node or preceding member owns the incoming link.

		void Detach() noexcept
		{
			*Link = Next;
			if (Next)
			{
				Next->Link = Link;
			}
		}

		void Attach(FMember*& Head) noexcept
		{
			Next = Head;
			Link = &Head;
			if (Next)
			{
				Next->Link = &Next;
			}
			Head = this;
		}
	};

public:
	explicit FWorldActivity3d(FEntityGuid World, IECSRegistry& Registry)
		: Id(World), Source(Registry) {}

	FWorldActivity3d(const FWorldActivity3d&) = delete;
	FWorldActivity3d& operator=(const FWorldActivity3d&) = delete;

	static constexpr std::size_t KInvalidSystem = (std::numeric_limits<std::size_t>::max)();

	/// Registration starts with no spatial interest. Slots bounds all unique
	/// pending or scheduled targets. Rows bounds the resulting ECS selection.
	[[nodiscard]] std::size_t RegisterSystem(std::uint32_t Rows, std::uint32_t Slots,
		std::initializer_list<const void*> Watched = {})
	{
		if (Busy())
		{
			return KInvalidSystem;
		}
		Systems.push_back(std::make_unique<FConsumer>(Rows, Slots, Watched));
		return Systems.size() - 1;
	}

	[[nodiscard]] std::uint64_t GetRevision() const noexcept { return Revision; }
	[[nodiscard]] std::uint64_t GetStep() const noexcept { return Step; }
	[[nodiscard]] std::size_t GetMemberCount() const noexcept { return Members.size(); }
	[[nodiscard]] const FActivityWork3d& GetWork() const noexcept { return Work; }

	/// At a quiescent boundary, release previous high-water capacities and
	/// optionally preallocate for the next workload. Growth is still allowed.
	[[nodiscard]] bool ConfigureScratch(FActivityScratch3d Plan = {})
	{
		if (Busy())
		{
			return false;
		}
		const auto Resize = []<class T>(std::vector<T>& Buffer, std::size_t Capacity)
		{
			std::vector<T> Storage;
			Storage.reserve(Capacity);
			Storage.swap(Buffer);
		};
		Resize(CellEdits, Plan.CellEdits);
		Resize(Edits, Plan.MemberEdits);
		Resize(Removed, Plan.Retirements);
		Resize(HitsBuffer, Plan.QueryHits);
		for (auto& System : Systems)
		{
			Resize(System->Actions, Plan.ActionsPerSystem);
		}
		return true;
	}

	[[nodiscard]] FActivityTarget3d Resolve(FEntity Entity) const noexcept
	{
		const auto It = Members.find(Entity);
		return It != Members.end() && Source.IsAlive(Entity)
			? FActivityTarget3d{ Id, Entity, It->second.Binding } : FActivityTarget3d{};
	}

	/// Verify a binding against its source residency without borrowing an index node.
	[[nodiscard]] bool Matches(const FActivityMember3d& Expected) const noexcept
	{
		const auto It = Members.find(Expected.Entity);
		return It != Members.end() && Source.IsAlive(Expected.Entity)
			&& It->second.Key == Expected.Key && It->second.Bounds.Min == Expected.Bounds.Min
			&& It->second.Bounds.Max == Expected.Bounds.Max
			&& Cells.find(Expected.Key)->second.Request == Expected.Request;
	}

	/// Partition describes the desired state after this publication. The owner
	/// supplies every changed residency or registration envelope exactly once.
	/// Success borrows no input. Exclusive until CommitPublish or CancelPublish.
	[[nodiscard]] EStatus PreparePublish(const FActivityPublication3d& Input, const FSparsePartition3d& Partition)
	{
		if (Busy())
		{
			return EStatus::Busy;
		}
		if (!Id.IsValid() || Input.World != Id)
		{
			return EStatus::InvalidWorld;
		}
		if (Input.Revision <= Revision || Input.Step < Step)
		{
			return EStatus::InvalidRevision;
		}
		struct FAttempt
		{
			FWorldActivity3d& Owner;
			~FAttempt()
			{
				if (!Owner.Staged)
				{
					Owner.ClearScratch();
				}
			}
		} Attempt{ *this };

		NextRevision = Input.Revision;
		NextStep = Input.Step;
		NextWork = {};
		for (auto& System : Systems)
		{
			System->NextInterest = System->Interest;
			System->Changed = false;
		}
		for (const auto& Change : Input.Interests)
		{
			if (Change.System >= Systems.size() || Systems[Change.System]->Changed
				|| (Change.Bounds && !Change.Bounds->IsValid()))
			{
				return EStatus::InvalidInterest;
			}
			auto& System = *Systems[Change.System];
			System.Changed = true;
			System.NextInterest = Change.Bounds;
		}

		if (const auto Status = StageDirectory(Input, Partition); Status != EStatus::Ready)
		{
			return Status;
		}
		for (auto& System : Systems)
		{
			if (System->Changed && !StageInterest(*System, Partition))
			{
				return EStatus::InvalidInterest;
			}
			if (!System->Fits())
			{
				return EStatus::CapacityExceeded;
			}
		}
		Staged = true;
		return EStatus::Ready;
	}

	/// All new nodes and action storage exist before entering this barrier.
	void CommitPublish() noexcept
	{
		if (!Staged)
		{
			return;
		}
		Cells.merge(AddedCells);
		Members.merge(AddedMembers);
		for (const auto Entity : Removed)
		{
			const auto It = Members.find(Entity);
			It->second.Detach();
			Members.erase(It);
		}
		for (const auto& Edit : Edits)
		{
			if (!Edit.Request)
			{
				continue;
			}
			auto& Target = Members.find(Edit.Entity)->second;
			if (!Target.Binding || Target.Key != Edit.Key || Edit.BeforeRequest != Edit.Request)
			{
				if (Target.Binding)
				{
					Target.Detach();
				}
				Target.Entity = Edit.Entity;
				Target.Key = Edit.Key;
				Target.Binding = NextRevision;
				Target.Attach(Cells.find(Edit.Key)->second.Head);
			}
			Target.Bounds = Edit.Bounds;
		}
		for (const auto& Change : CellEdits)
		{
			if (Change.AfterRequest)
			{
				Cells.find(Change.Key)->second.Request = Change.AfterRequest;
			}
			else
			{
				Cells.erase(Change.Key);
			}
		}
		for (auto& System : Systems)
		{
			System->Apply(NextStep);
		}
		Revision = NextRevision;
		Step = NextStep;
		Work = NextWork;
		ClearScratch();
	}

	void CancelPublish() noexcept
	{
		if (Staged)
		{
			ClearScratch();
		}
	}

	[[nodiscard]] EStatus Publish(const FActivityPublication3d& Input, const FSparsePartition3d& Partition)
	{
		const auto Status = PreparePublish(Input, Partition);
		if (Status == EStatus::Ready)
		{
			CommitPublish();
		}
		return Status;
	}

	/// Explicit and timed wakes may run a sleeping or out-of-interest entity
	/// once. Excluded remains a hard veto. Retry false/zero upstream.
	[[nodiscard]] bool TryWake(std::size_t System, FActivityTarget3d Target) noexcept
	{
		if (auto* Consumer = Receiver(System, Target))
		{
			if (auto* Request = Consumer->Acquire(Target.Entity))
			{
				Consumer->Wake(*Request, Target.Entity, Step, true);
				return true;
			}
		}
		return false;
	}

	/// Replaces this target's previous alarm. Zero is failure, never a valid cancellation token.
	[[nodiscard]] std::uint64_t Schedule(std::size_t System, FActivityTarget3d Target, std::uint64_t Due) noexcept
	{
		auto* Consumer = Receiver(System, Target);
		if (!Consumer || Serial == (std::numeric_limits<std::uint64_t>::max)())
		{
			return 0;
		}
		auto* Request = Consumer->Acquire(Target.Entity);
		if (!Request)
		{
			return 0;
		}
		if (Request->Alarm.second)
		{
			Consumer->Timers.Erase(Request->Alarm);
		}
		Request->Alarm = { Due, ++Serial };
		Consumer->Timers.Insert(Request->Alarm, Target.Entity);
		return Serial;
	}

	[[nodiscard]] bool Unschedule(std::size_t System, FActivityTarget3d Target, std::uint64_t Token) noexcept
	{
		if (auto* Consumer = Receiver(System, Target))
		{
			auto* Request = Consumer->Requests.Find(Target.Entity);
			if (Token && Request && Request->Alarm.second == Token)
			{
				Consumer->Disarm(Target.Entity, *Request);
				return true;
			}
		}
		return false;
	}

	/// The pure classifier and the protected phase follow FEntityActiveSet.
	/// Cancel leaves all inputs unacknowledged. Newer publications coalesce
	/// state, expire old bindings and preserve still-valid explicit requests.
	template<class Fn>
	[[nodiscard]] EActiveSetStatusType Prepare(std::size_t System, Fn&& Classify)
	{
		using EMode = EEntityActivityType;
		using EResult = EActiveSetStatusType;
		if (System >= Systems.size())
		{
			return EResult::InvalidRoute;
		}
		auto& Consumer = *Systems[System];
		if (Staged || Selecting || Consumer.Prepared)
		{
			return EResult::Busy;
		}
		struct FGuard
		{
			bool& Flag;
			~FGuard() { Flag = false; }
		} Guard{ Selecting };
		Selecting = true;
		Consumer.Collect(Step);
		const auto Result = Consumer.Set.Prepare(Source, [&](const IECSRegistry& View, FEntity Entity)
		{
			const auto It = Members.find(Entity);
			if (It == Members.end())
			{
				return EMode::Excluded;
			}
			const bool Inside = Hits(Consumer.Interest, It->second.Bounds);
			const auto* Request = Consumer.Requests.Find(Entity);
			const bool Forced = Request && (Request->Explicit || (Request->Alarm.second && Request->Alarm.first <= Step));
			if (!Inside && !Forced)
			{
				return EMode::Excluded;
			}
			const auto Mode = Classify(View, Entity);
			if (Mode == EMode::Excluded || (Mode == EMode::Sleeping && !Forced))
			{
				return EMode::Excluded;
			}
			return Inside ? Mode : EMode::Sleeping;
		}, Consumer.Batch);
		if (Result == EResult::Ready)
		{
			Consumer.Prepared = true;
			++Readers;
		}
		return Result;
	}

	[[nodiscard]] std::span<const FActiveEntity> Selection(std::size_t System) const noexcept
	{
		return System < Systems.size() ? Systems[System]->Set.Selection() : std::span<const FActiveEntity>{};
	}

	[[nodiscard]] FActiveSetStats Stats(std::size_t System) const noexcept
	{
		return System < Systems.size() ? Systems[System]->Set.Stats() : FActiveSetStats{};
	}

	[[nodiscard]] FActivityBacklog3d Backlog(std::size_t System) const noexcept
	{
		return System < Systems.size() ? Systems[System]->Backlog(Step) : FActivityBacklog3d{};
	}

	[[nodiscard]] bool Acknowledge(std::size_t System) noexcept
	{
		if (Selecting || System >= Systems.size() || !Systems[System]->Prepared)
		{
			return false;
		}
		auto& Consumer = *Systems[System];
		if (!Consumer.Set.Acknowledge())
		{
			return false;
		}
		Consumer.Consume(Step);
		Consumer.Prepared = false;
		--Readers;
		return true;
	}

	void Cancel(std::size_t System) noexcept
	{
		if (!Selecting && System < Systems.size() && Systems[System]->Prepared)
		{
			Systems[System]->Set.Cancel();
			Systems[System]->Prepared = false;
			--Readers;
		}
	}

private:
	FEntityGuid Id;
	IECSRegistry& Source;
	std::uint64_t Revision{};
	std::uint64_t Step{};
	std::uint64_t Serial{};
	std::size_t Readers{};
	bool Selecting{};
	bool Staged{};
	FActivityWork3d Work{};
	std::vector<std::unique_ptr<FConsumer>> Systems;
	std::map<FWorldCell3d, FCell, FCellLess> Cells;
	std::map<FEntity, FMember, FEntityLess> Members;

	// Scratch only. No borrowed partition nodes or component addresses.
	std::uint64_t NextRevision{};
	std::uint64_t NextStep{};
	FActivityWork3d NextWork{};
	decltype(Cells) AddedCells;
	decltype(Members) AddedMembers;
	std::vector<FActivityCell3d> CellEdits;
	std::vector<FActivityMember3d> Edits;
	std::vector<FEntity> Removed;
	std::vector<FSparseCell3d> HitsBuffer;

	[[nodiscard]] bool Busy() const noexcept { return Staged || Selecting || Readers; }

	[[nodiscard]] FConsumer* Receiver(std::size_t System, FActivityTarget3d Target) noexcept
	{
		if (Staged || Selecting || System >= Systems.size() || Systems[System]->Prepared
			|| !Target.Binding || Target != Resolve(Target.Entity))
		{
			return nullptr;
		}
		return Systems[System].get();
	}

	void ClearScratch() noexcept
	{
		Staged = false;
		AddedCells.clear();
		AddedMembers.clear();
		CellEdits.clear();
		Edits.clear();
		Removed.clear();
		HitsBuffer.clear();
		for (auto& System : Systems)
		{
			System->Actions.clear();
		}
	}

	static bool Hits(const std::optional<FBox3d>& Region, const FBox3d& Box) noexcept
	{
		return Region && Region->Intersects(Box);
	}

	static bool Contains(const FSparseCell3d& Cell, const FBox3d& Box) noexcept
	{
		return Box.IsValid() && Cell.Bounds.Contains(Box.Min) && Cell.Bounds.Contains(Box.Max);
	}

	[[nodiscard]] bool Edited(FEntity Entity) const noexcept
	{
		const auto It = std::lower_bound(Edits.begin(), Edits.end(), Entity,
			[](const auto& Edit, FEntity Value) { return FEntityLess{}(Edit.Entity, Value); });
		return It != Edits.end() && It->Entity == Entity;
	}

	[[nodiscard]] std::uint64_t RequestAfter(FWorldCell3d Key) const noexcept
	{
		const auto It = std::lower_bound(CellEdits.begin(), CellEdits.end(), Key,
			[](const auto& Edit, FWorldCell3d Value) { return FCellLess{}(Edit.Key, Value); });
		if (It != CellEdits.end() && It->Key == Key)
		{
			return It->AfterRequest;
		}
		const auto Current = Cells.find(Key);
		return Current == Cells.end() ? 0 : Current->second.Request;
	}

	void Remove(FEntity Entity)
	{
		Removed.push_back(Entity);
		++NextWork.Removed;
		for (auto& System : Systems)
		{
			System->Actions.push_back({ Entity, true, false });
		}
	}

	[[nodiscard]] EStatus StageDirectory(const FActivityPublication3d& Input, const FSparsePartition3d& Partition)
	{
		Edits.assign(Input.Members.begin(), Input.Members.end());
		CellEdits.assign(Input.Cells.begin(), Input.Cells.end());
		std::sort(Edits.begin(), Edits.end(), [](const auto& A, const auto& B)
		{
			return FEntityLess{}(A.Entity, B.Entity);
		});
		std::sort(CellEdits.begin(), CellEdits.end(), [](const auto& A, const auto& B)
		{
			return FCellLess{}(A.Key, B.Key);
		});
		for (std::size_t I = 0; I < CellEdits.size(); ++I)
		{
			const auto& Edit = CellEdits[I];
			const auto It = Cells.find(Edit.Key);
			const auto* Cell = Partition.Find(Edit.Key);
			if ((I && CellEdits[I - 1].Key == Edit.Key) || (!Edit.BeforeRequest && !Edit.AfterRequest)
				|| (It == Cells.end() ? 0 : It->second.Request) != Edit.BeforeRequest
				|| (Cell && Cell->bLoaded) != (Edit.AfterRequest != 0))
			{
				return EStatus::InvalidCell;
			}
			if (It == Cells.end())
			{
				AddedCells.try_emplace(Edit.Key);
				continue;
			}
			// Explicit migrations take precedence over the cell-wide retirement.
			for (auto* Row = It->second.Head; Row; Row = Row->Next)
			{
				++NextWork.MembersTested;
				if (Edited(Row->Entity))
				{
					continue;
				}
				if (Edit.BeforeRequest != Edit.AfterRequest)
				{
					Remove(Row->Entity);
				}
				else if (!Contains(*Cell, Row->Bounds))
				{
					return EStatus::InvalidCell;
				}
			}
		}
		for (std::size_t I = 0; I < Edits.size(); ++I)
		{
			const auto& Edit = Edits[I];
			const auto It = Members.find(Edit.Entity);
			const auto* Old = It == Members.end() ? nullptr : &It->second;
			++NextWork.MembersTested;
			if ((I && Edits[I - 1].Entity == Edit.Entity)
				|| (Old ? Cells.find(Old->Key)->second.Request : 0) != Edit.BeforeRequest)
			{
				return EStatus::InvalidMember;
			}
			if (!Edit.Request)
			{
				if (!Old || Edit.Key != Old->Key)
				{
					return EStatus::InvalidMember;
				}
				Remove(Edit.Entity);
				continue;
			}
			const auto* Cell = Partition.Find(Edit.Key);
			if (!Cell || !Cell->bLoaded || RequestAfter(Edit.Key) != Edit.Request
				|| !Contains(*Cell, Edit.Bounds) || !Source.IsAlive(Edit.Entity))
			{
				return EStatus::InvalidMember;
			}
			if (!Old)
			{
				AddedMembers.try_emplace(Edit.Entity);
			}
			const bool Rebound = Old && (Old->Key != Edit.Key || Edit.Request != Edit.BeforeRequest);
			const bool Moved = !Old || Rebound || Old->Bounds.Min != Edit.Bounds.Min || Old->Bounds.Max != Edit.Bounds.Max;
			for (auto& Consumer : Systems)
			{
				const bool Before = Old && Hits(Consumer->Interest, Old->Bounds);
				const bool After = Hits(Consumer->NextInterest, Edit.Bounds);
				if (Rebound || Before != After || (After && Moved))
				{
					Consumer->Actions.push_back({ Edit.Entity, Rebound, After });
					NextWork.Notifications += After;
				}
			}
		}
		return EStatus::Ready;
	}

	// For unchanged rows the new cell envelopes conservatively enclose both
	// endpoints. The two disjoint set differences cannot duplicate a row.
	[[nodiscard]] bool StageInterest(FConsumer& Consumer, const FSparsePartition3d& Partition)
	{
		const auto& From = Consumer.Interest;
		const auto& To = Consumer.NextInterest;
		if (From && To && From->Min == To->Min && From->Max == To->Max)
		{
			return true;
		}
		for (const bool Enter : { false, true })
		{
			const auto& Region = Enter ? To : From;
			if (!Region)
			{
				continue;
			}
			FSparseQueryStats Stats;
			if (!Partition.Query(*Region, HitsBuffer, &Stats))
			{
				return false;
			}
			++NextWork.Queries;
			NextWork.Nodes += Stats.NodesVisited;
			NextWork.CellHits += Stats.Hits;
			for (const auto& Cell : HitsBuffer)
			{
				const auto It = Cells.find(Cell.Key);
				if (!Cell.bLoaded || It == Cells.end() || RequestAfter(Cell.Key) != It->second.Request)
				{
					continue;
				}
				for (auto* Row = It->second.Head; Row; Row = Row->Next)
				{
					++NextWork.MembersTested;
					if (Hits(From, Row->Bounds) != Enter && Hits(To, Row->Bounds) == Enter && !Edited(Row->Entity))
					{
						Consumer.Actions.push_back({ Row->Entity, false, Enter });
						NextWork.Notifications += Enter;
					}
				}
			}
		}
		return true;
	}
};

} // namespace Maho
