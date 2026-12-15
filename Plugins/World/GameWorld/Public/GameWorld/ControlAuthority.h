/// @file Bounded authority for one typed control table. See docs/ME06_07_CONTROL.md.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <atomic>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace Maho::Simulation
{

struct FControlKey
{
	FEntityGuid Target{};
	std::uint64_t Instance{};
	bool operator==(const FControlKey&) const = default;
	bool operator<(const FControlKey& Rhs) const noexcept
	{
		return Target == Rhs.Target ? Instance < Rhs.Instance : Target < Rhs.Target;
	}
};

enum class EControlMode : std::uint8_t { Exclusive, Shared };

namespace AuthorityDetail
{
inline constexpr auto None = (std::numeric_limits<std::uint32_t>::max)();

template<class TTag>
struct THandle
{
	FEntityGuid Owner{};
	std::uint32_t Index = None;
	std::uint32_t Generation{};
	bool operator==(const THandle&) const = default;
	[[nodiscard]] bool IsValid() const noexcept { return Owner.IsValid() && Index != None && Generation; }
	explicit operator bool() const noexcept { return IsValid(); }
};
} // namespace AuthorityDetail

using FControlEndpoint = AuthorityDetail::THandle<FControlKey>;
using FControlBinding = AuthorityDetail::THandle<FControlEndpoint>;

struct FControlGrant
{
	FControlBinding Binding{};
	std::uint64_t Epoch{};
	bool operator==(const FControlGrant&) const = default;
	[[nodiscard]] bool IsValid() const noexcept { return Epoch && Binding.IsValid(); }
	explicit operator bool() const noexcept { return IsValid(); }
};

struct FControlAccess
{
	FControlGrant Grant{};
	FControlEndpoint Endpoint{};
	FControlKey Key{};
	FEntityGuid Source{};
	std::int32_t Priority{};
};

struct FControlAuthorityStats
{
	std::uint32_t Endpoints{};
	std::uint32_t Bindings{};
	std::uint32_t Expiring{};
	std::uint32_t Expired{}; // Removed by the last successful BeginStep.
	std::uint32_t Changed{};
	std::size_t ReservedBytes{};
};

/// One structural writer at a barrier. Join all readers before changing phases.
/// Handles are local to a loaded module lifetime. Never serialize them.
class FControlAuthority
{
	using FIndex = std::uint32_t;
	static constexpr auto None = AuthorityDetail::None;
	static constexpr auto Last = (std::numeric_limits<std::uint64_t>::max)();

	struct FTarget
	{
		FControlKey Key{};
		FIndex Generation = 1;
		FIndex Next = None; // Key bucket or free list.
		FIndex First = None;
		EControlMode Mode = EControlMode::Exclusive;
		bool bChanged{};
	};
	struct FSource
	{
		FEntityGuid Source{};
		std::uint64_t ExpiresAt{};
		std::uint64_t Epoch{};
		std::int32_t Priority{};
		FIndex Generation = 1;
		FIndex Target = None;
		FIndex Next = None; // Ordered list or free list.
		FIndex Prev = None;
		FIndex Timer = None;
	};

public:
	FControlAuthority(FIndex MaxEndpoints, FIndex MaxBindings)
		: Targets(MaxEndpoints), Sources(MaxBindings), Heads(MaxEndpoints, None)
	{
		Dirty.reserve(MaxEndpoints);
		Timers.reserve(MaxBindings);
		for (auto I = MaxEndpoints; I > 0; --I) { Release(Targets[I - 1], I - 1, FreeTarget); }
		for (auto I = MaxBindings; I > 0; --I) { Release(Sources[I - 1], I - 1, FreeSource); }
	}
	FControlAuthority(const FControlAuthority&) = delete;
	FControlAuthority& operator=(const FControlAuthority&) = delete;
	FControlAuthority(FControlAuthority&&) = delete;
	FControlAuthority& operator=(FControlAuthority&&) = delete;

	[[nodiscard]] FControlEndpoint Register(FControlKey K, EControlMode Type = EControlMode::Exclusive) noexcept
	{
		if (!Editable() || FreeTarget == None || !Owner.IsValid() || !K.Target.IsValid()
			|| Type > EControlMode::Shared) { return {}; }
		auto& Head = Bucket(K);
		for (auto I = Head; I != None; I = Targets[I].Next)
		{
			if (Targets[I].Key == K) { return {}; }
		}
		const auto I = FreeTarget;
		auto& T = Targets[I];
		FreeTarget = T.Next;
		T.Key = K;
		T.Mode = Type;
		T.Next = Head;
		Head = I;
		++TargetCount;
		Mark(I);
		return Endpoint(I);
	}

	bool Unregister(FControlEndpoint H) noexcept
	{
		if (!Editable() || !IsValid(H)) { return false; }
		auto& T = Targets[H.Index];
		while (T.First != None) { Remove(T.First); }
		auto* Link = &Bucket(T.Key);
		while (*Link != H.Index) { Link = &Targets[*Link].Next; }
		*Link = T.Next;
		T.Key = {};
		Mark(H.Index);
		--TargetCount;
		Retire(T, H.Index, FreeTarget);
		return true;
	}

	/// ExpiresAt is the first ineligible step. Zero is unbounded.
	[[nodiscard]] FControlBinding Bind(FControlEndpoint H, FEntityGuid Id,
		std::int32_t Priority = 0, std::uint64_t ExpiresAt = 0) noexcept
	{
		// Keep one spare epoch per live binding for any subsequent removal.
		if (!Editable() || FreeSource == None || !IsValid(H) || !Id.IsValid()
			|| (ExpiresAt && ExpiresAt <= Current) || Last - Epoch < 2ull + SourceCount) { return {}; }
		auto& T = Targets[H.Index];
		FIndex Prev = None;
		for (auto I = T.First; I != None; I = Sources[I].Next)
		{
			const auto& S = Sources[I];
			if (S.Source == Id) { return {}; }
			if (S.Priority > Priority || (S.Priority == Priority && S.Source < Id)) { Prev = I; }
		}
		auto& Link = Prev == None ? T.First : Sources[Prev].Next;
		const auto I = FreeSource;
		auto& S = Sources[I];
		FreeSource = S.Next;
		S.Source = Id;
		S.Priority = Priority;
		S.Target = H.Index;
		S.Prev = Prev;
		S.Next = Link;
		if (Link != None) { Sources[Link].Prev = I; }
		Link = I;
		S.ExpiresAt = ExpiresAt;
		if (ExpiresAt)
		{
			S.Timer = static_cast<FIndex>(Timers.size());
			Timers.push_back(I);
			Repair(S.Timer);
		}
		++SourceCount;
		if (T.Mode == EControlMode::Shared || Prev == None)
		{
			if (T.Mode == EControlMode::Exclusive && S.Next != None) { Sources[S.Next].Epoch = 0; }
			S.Epoch = ++Epoch;
			Mark(H.Index);
		}
		return { Owner, I, S.Generation };
	}

	bool Revoke(FControlBinding H) noexcept
	{
		if (!Editable() || !IsValid(H)) { return false; }
		Remove(H.Index);
		return true;
	}

	[[nodiscard]] bool IsValid(FControlEndpoint H) const noexcept
	{
		return H.Owner == Owner && H.Index < Targets.size() && Targets[H.Index].Generation == H.Generation
			&& Targets[H.Index].Key.Target.IsValid();
	}
	[[nodiscard]] bool IsValid(FControlBinding H) const noexcept
	{
		return H.Owner == Owner && H.Index < Sources.size() && Sources[H.Index].Generation == H.Generation
			&& Sources[H.Index].Target != None;
	}
	[[nodiscard]] FControlEndpoint Endpoint(FIndex I) const noexcept
	{
		if (I >= Targets.size() || !Targets[I].Key.Target.IsValid()) { return {}; }
		return { Owner, I, Targets[I].Generation };
	}
	[[nodiscard]] FControlKey Key(FControlEndpoint H) const noexcept
	{
		return IsValid(H) ? Targets[H.Index].Key : FControlKey{};
	}
	[[nodiscard]] EControlMode Mode(FControlEndpoint H) const noexcept
	{
		return IsValid(H) ? Targets[H.Index].Mode : EControlMode::Exclusive;
	}
	[[nodiscard]] FControlGrant Grant(FControlBinding H) const noexcept
	{
		if (!IsValid(H) || !Sources[H.Index].Epoch) { return {}; }
		return { H, Sources[H.Index].Epoch };
	}
	[[nodiscard]] bool Resolve(FControlGrant G, FControlAccess& Out) const noexcept
	{
		if (!G.Epoch || !IsValid(G.Binding) || Sources[G.Binding.Index].Epoch != G.Epoch) { return false; }
		Out = Access(G.Binding.Index);
		return true;
	}

	/// Copy out the only authorized source without invoking user code.
	[[nodiscard]] bool TrySingle(FControlEndpoint H, FControlAccess& Out) const noexcept
	{
		if (!IsValid(H)) { return false; }
		const auto& T = Targets[H.Index];
		if (T.First == None || (T.Mode == EControlMode::Shared && Sources[T.First].Next != None)) { return false; }
		Out = Access(T.First);
		return true;
	}

	/// Highest priority first, then ascending source GUID. Only current grantees.
	template<class TVisit>
	void ForEach(FControlEndpoint H, TVisit&& Visit) const
	{
		if (!IsValid(H)) { return; }
		struct FGuard
		{
			std::atomic<FIndex>& Count;
			~FGuard() { Count.fetch_sub(1, std::memory_order_relaxed); }
		};
		Readers.fetch_add(1, std::memory_order_relaxed);
		const FGuard Guard{ Readers };
		const auto& T = Targets[H.Index];
		for (auto I = T.First; I != None; I = Sources[I].Next)
		{
			Visit(Access(I));
			if (T.Mode == EControlMode::Exclusive) { break; }
		}
	}

	/// Slots, including removals, coalesced until Commit. Resolve the current
	/// occupant through Endpoint(). Order is structural and has no priority.
	[[nodiscard]] std::span<const FIndex> Changed() const noexcept { return Dirty; }
	[[nodiscard]] bool Frozen() const noexcept { return bFrozen; }
	[[nodiscard]] std::uint64_t Step() const noexcept { return Current; }

	/// Time is monotonic. Expiry is a structural change even if consumption aborts.
	bool BeginStep(std::uint64_t Value) noexcept
	{
		if (!Editable() || Value < Current || (Value == Current && !bRetry)) { return false; }
		Current = Value;
		bFrozen = true;
		Expired = 0;
		while (!Timers.empty() && Sources[Timers.front()].ExpiresAt <= Current)
		{
			Remove(Timers.front());
			++Expired;
		}
		return true;
	}
	/// On the submit thread, after joining readers, preflight a group of tables.
	[[nodiscard]] bool CanFinish() const noexcept { return bFrozen && !Reading(); }
	bool Commit() noexcept
	{
		if (!CanFinish()) { return false; }
		for (auto I : Dirty) { Targets[I].bChanged = false; }
		Dirty.clear();
		bFrozen = bRetry = false;
		return true;
	}
	bool Abort() noexcept
	{
		if (!CanFinish()) { return false; }
		bFrozen = false;
		bRetry = true;
		return true;
	}

	[[nodiscard]] std::size_t ResidentBytes() const noexcept
	{
		return Targets.capacity() * sizeof(FTarget) + Sources.capacity() * sizeof(FSource)
			+ (Heads.capacity() + Dirty.capacity() + Timers.capacity()) * sizeof(FIndex);
	}
	[[nodiscard]] FControlAuthorityStats Stats() const noexcept
	{
		return { TargetCount, SourceCount, static_cast<FIndex>(Timers.size()), Expired,
			static_cast<FIndex>(Dirty.size()), ResidentBytes() };
	}

private:
	static FEntityGuid IssueOwner() noexcept
	{
		static std::atomic<std::uint64_t> Next{};
		auto V = Next.load(std::memory_order_relaxed);
		while (V != Last)
		{
			if (Next.compare_exchange_weak(V, V + 1, std::memory_order_relaxed))
			{
				return { reinterpret_cast<std::uintptr_t>(&Next), V + 1 };
			}
		}
		return {};
	}

	bool Reading() const noexcept { return Readers.load(std::memory_order_relaxed) != 0; }
	bool Editable() const noexcept { return !bFrozen && !Reading(); }

	static void Release(auto& Slot, FIndex I, FIndex& Free) noexcept
	{
		Slot.Next = Free;
		Free = I;
	}
	static void Retire(auto& Slot, FIndex I, FIndex& Free) noexcept
	{
		if (Slot.Generation == None) { return; } // Permanently exhausted.
		++Slot.Generation;
		Release(Slot, I, Free);
	}

	FIndex& Bucket(FControlKey K) noexcept
	{
		return Heads[FEntityGuid{ K.Target.Hash(), K.Instance }.Hash() % Heads.size()];
	}
	void Mark(FIndex I) noexcept
	{
		if (Targets[I].bChanged) { return; }
		Targets[I].bChanged = true;
		Dirty.push_back(I);
	}
	FControlAccess Access(FIndex I) const noexcept
	{
		const auto& S = Sources[I];
		const auto& T = Targets[S.Target];
		return { { { Owner, I, S.Generation }, S.Epoch }, { Owner, S.Target, T.Generation },
			T.Key, S.Source, S.Priority };
	}

	void Remove(FIndex I) noexcept
	{
		auto& S = Sources[I];
		auto& T = Targets[S.Target];
		if (S.Timer != None)
		{
			const auto Pos = S.Timer;
			Timers[Pos] = Timers.back();
			Timers.pop_back();
			if (Pos < Timers.size())
			{
				Sources[Timers[Pos]].Timer = Pos;
				Repair(Pos);
			}
			S.Timer = None;
		}
		if (S.Prev != None) { Sources[S.Prev].Next = S.Next; }
		else { T.First = S.Next; }
		if (S.Next != None) { Sources[S.Next].Prev = S.Prev; }
		if (S.Epoch)
		{
			Mark(S.Target);
			if (T.Mode == EControlMode::Exclusive && T.First != None) { Sources[T.First].Epoch = ++Epoch; }
		}
		S.Epoch = 0;
		S.Target = None;
		--SourceCount;
		Retire(S, I, FreeSource);
	}

	// Indexed min-heap. Cancellation removes the entry immediately, so no
	// expired tombstones accumulate when a source is rebound repeatedly.
	void Repair(FIndex I) noexcept
	{
		const auto Earlier = [&](FIndex A, FIndex B)
		{
			return Sources[Timers[A]].ExpiresAt < Sources[Timers[B]].ExpiresAt;
		};
		const auto Exchange = [&](FIndex A, FIndex B)
		{
			std::swap(Timers[A], Timers[B]);
			Sources[Timers[A]].Timer = A;
			Sources[Timers[B]].Timer = B;
		};
		while (I && Earlier(I, (I - 1) / 2))
		{
			Exchange(I, (I - 1) / 2);
			I = (I - 1) / 2;
		}
		while (I < Timers.size() / 2)
		{
			auto Child = I * 2 + 1;
			if (Child + 1 < Timers.size() && Earlier(Child + 1, Child)) { ++Child; }
			if (!Earlier(Child, I)) { break; }
			Exchange(Child, I);
			I = Child;
		}
	}

	const FEntityGuid Owner = IssueOwner();
	std::vector<FTarget> Targets;
	std::vector<FSource> Sources;
	std::vector<FIndex> Heads, Dirty, Timers;
	mutable std::atomic<FIndex> Readers{};
	FIndex FreeTarget = None, FreeSource = None;
	FIndex TargetCount{}, SourceCount{}, Expired{};
	std::uint64_t Current{}, Epoch{};
	bool bFrozen{}, bRetry{};
};

} // namespace Maho::Simulation
