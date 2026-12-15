/// @file Typed held values and interval contributions. See docs/ME06_07_CONTROL.md.
#pragma once

#include <GameWorld/ControlAuthority.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho::Simulation
{

enum class EControlLifetime : std::uint8_t { Held, Interval };
enum class EControlValueState : std::uint8_t { Missing, Value, Withdrawn };

template<class T>
struct TControlContribution
{
	FEntityGuid Source{};
	std::uint64_t Sequence{};
	T Value{};
};

struct FControlValueStats
{
	std::size_t Samples{};       // Retained rows, after held-value coalescing.
	std::size_t Endpoints{};     // Dirty slots, including removed endpoints.
	std::size_t Bindings{};      // Authorized bindings visited in Prepare.
	std::size_t Contributions{};
	std::size_t Compositions{};
};

/// Single writer after the producer barrier. BeginStep freezes ownership.
/// Prepare exposes immutable results until Commit or Abort. Abort preserves
/// submissions for the same step only, subject to a fresh authorization check.
/// The pure combiner gets two or more contributions in (Source, Sequence) order.
/// Priority arbitrates exclusive access only. A shared composition ignores it.
/// Its result must depend only on those rows so unchanged endpoints can sleep.
template<class T, EControlLifetime Lifetime = EControlLifetime::Held>
class TControlValues final
{
	static_assert(std::is_trivially_copyable_v<T> && std::is_nothrow_copy_assignable_v<T>
		&& std::is_nothrow_default_constructible_v<T>);
	static_assert(Lifetime == EControlLifetime::Held || Lifetime == EControlLifetime::Interval);
	static constexpr bool Held = Lifetime == EControlLifetime::Held;
	using FIndex = std::uint32_t;
	static constexpr FIndex None = (std::numeric_limits<FIndex>::max)();
	using FContribution = TControlContribution<T>;
	using EState = EControlValueState;

	struct FResult
	{
		T Value{};
		EState State{};
		bool bDirty{};
	};

	struct FHolding
	{
		FControlGrant Grant{};
		std::uint64_t Sequence{};
		T Value{};
		EState State{};
		bool bQueued{};
	};

	struct FDelta
	{
		FControlGrant Grant{};
		std::uint64_t Sequence{};
		T Value{};
		FIndex Next = None;
		FIndex HashNext = None;
	};

	using FSlot = std::conditional_t<Held, FHolding, FIndex>;
	using FPending = std::conditional_t<Held, FIndex, FDelta>;

public:
	using FCombine = T (*)(std::span<const FContribution>) noexcept;

	/// MaxSamples limits distinct sampled bindings (held) or individual deltas
	/// (interval). All storage, including sort scratch, is reserved up front.
	TControlValues(FIndex MaxEndpoints, FIndex MaxBindings, FIndex MaxSamples, FCombine Combine = nullptr)
		: Control(MaxEndpoints, MaxBindings), Results(MaxEndpoints), Slots(MaxBindings),
		  Buckets(Held ? 0 : MaxSamples, None), Limit(MaxSamples), Compose(Combine)
	{
		if constexpr (!Held) { std::fill(Slots.begin(), Slots.end(), None); }
		Dirty.reserve(MaxEndpoints);
		Pending.reserve(Held ? (std::min)(MaxSamples, MaxBindings) : MaxSamples);
		if (Compose) { Scratch.reserve(Held ? MaxBindings : MaxSamples); }
	}

	TControlValues(const TControlValues&) = delete;
	TControlValues& operator=(const TControlValues&) = delete;

	[[nodiscard]] const FControlAuthority& Authority() const noexcept { return Control; }
	[[nodiscard]] bool IsPrepared() const noexcept { return bPrepared; }
	/// Includes removals. Resolve current occupants through Authority().Endpoint().
	/// Structural order has no gameplay meaning. Valid only while prepared.
	[[nodiscard]] std::span<const FIndex> Changed() const noexcept
	{
		return bPrepared ? std::span<const FIndex>(Dirty) : std::span<const FIndex>{};
	}
	[[nodiscard]] FControlValueStats Stats() const noexcept { return Work; }
	[[nodiscard]] std::size_t ResidentBytes() const noexcept
	{
		return Control.ResidentBytes()
			+ Results.capacity() * sizeof(FResult) + Slots.capacity() * sizeof(FSlot)
			+ (Dirty.capacity() + Buckets.capacity()) * sizeof(FIndex)
			+ Pending.capacity() * sizeof(FPending) + Scratch.capacity() * sizeof(FContribution);
	}

	[[nodiscard]] FControlEndpoint Register(FControlKey Key, EControlMode Mode = EControlMode::Exclusive)
	{
		if (!Compose && (!Held || Mode == EControlMode::Shared)) { return {}; }
		return Control.Register(Key, Mode);
	}
	[[nodiscard]] bool Unregister(FControlEndpoint Endpoint) { return Control.Unregister(Endpoint); }
	[[nodiscard]] FControlBinding Bind(FControlEndpoint Endpoint, FEntityGuid Source,
		std::int32_t Priority = 0, std::uint64_t ExpiresAt = 0)
	{
		return Control.Bind(Endpoint, Source, Priority, ExpiresAt);
	}
	[[nodiscard]] bool Revoke(FControlBinding Binding) { return Control.Revoke(Binding); }
	[[nodiscard]] FControlGrant Grant(FControlBinding Binding) const { return Control.Grant(Binding); }

	[[nodiscard]] bool BeginStep(std::uint64_t Step)
	{
		if (bPreparing || (bRetry && Step != RetryStep) || !Control.BeginStep(Step)) { return false; }
		if (bRetry) { FilterRetry(); }
		for (const auto Index : Control.Changed()) { Touch(Index); }
		Work = {};
		return true;
	}

	/// Step is explicit even for a frozen table so late producers cannot silently
	/// relabel a sample. Sequence is local to the grant and step, starting at zero.
	[[nodiscard]] bool Submit(FControlGrant Token, std::uint64_t Step, std::uint64_t Sequence, const T& Value)
	{
		return Record(Token, Step, Sequence, Value, EState::Value);
	}

	[[nodiscard]] bool Withdraw(FControlGrant Token, std::uint64_t Step, std::uint64_t Sequence) requires Held
	{
		return Record(Token, Step, Sequence, T{}, EState::Withdrawn);
	}

	[[nodiscard]] bool Prepare()
	{
		if (bPreparing || !Control.Frozen() || bPrepared) { return false; }
		bPreparing = true;
		Work.Samples = Pending.size();
		Work.Endpoints = Dirty.size();
		for (const FIndex Index : Dirty)
		{
			auto& Out = Results[Index];
			Out.State = EState::Missing;
			const auto Endpoint = Control.Endpoint(Index);
			if (!Endpoint) { continue; }
			Scratch.clear();
			FControlAccess Single{};
			if (Control.TrySingle(Endpoint, Single))
			{
				++Work.Bindings;
				const auto& Slot = Slots[Single.Grant.Binding.Index];
				if constexpr (Held)
				{
					if (Slot.Grant != Single.Grant) { continue; }
					Out.State = Slot.State;
					if (Slot.State == EState::Value)
					{
						Out.Value = Slot.Value;
						++Work.Contributions;
					}
				}
				else if (Slot != None)
				{
					const auto& Row = Pending[Slot];
					if (Row.Next != None) { CollectDeltas(Single, Slot); }
					else if (Row.Grant == Single.Grant)
					{
						Out.State = EState::Value;
						Out.Value = Row.Value;
						++Work.Contributions;
					}
				}
			}
			else
			{
				Control.ForEach(Endpoint, [&](const FControlAccess& Access)
				{
					++Work.Bindings;
					const auto& Slot = Slots[Access.Grant.Binding.Index];
					if constexpr (Held)
					{
						if (Slot.Grant != Access.Grant) { return; }
						if (Slot.State == EState::Withdrawn) { Out.State = EState::Withdrawn; }
						else { Scratch.push_back({ Access.Source, Slot.Sequence, Slot.Value }); }
					}
					else { CollectDeltas(Access, Slot); }
				});
			}
			if (!Scratch.empty()) { Reduce(Out); }
		}
		bPreparing = false;
		bPrepared = true;
		return true;
	}

	[[nodiscard]] EState State(FControlEndpoint Endpoint) const
	{
		return bPrepared && Control.IsValid(Endpoint) ? Results[Endpoint.Index].State : EState::Missing;
	}
	[[nodiscard]] const T* Read(FControlEndpoint Endpoint) const
	{
		return State(Endpoint) == EState::Value ? &Results[Endpoint.Index].Value : nullptr;
	}

	[[nodiscard]] bool Commit()
	{
		if (bPreparing || !bPrepared || !Control.Commit()) { return false; }
		for (const auto Index : Dirty)
		{
			Results[Index].bDirty = false;
			if constexpr (!Held) { Results[Index].State = EState::Missing; }
		}
		Dirty.clear();
		if constexpr (Held)
		{
			for (auto Index : Pending) { Slots[Index].bQueued = false; }
		}
		else { ClearDeltaLinks(); }
		Pending.clear();
		bPrepared = false;
		bRetry = false;
		return true;
	}

	[[nodiscard]] bool Abort()
	{
		const auto Step = Control.Step();
		if (bPreparing || !Control.Abort()) { return false; }
		bPrepared = false;
		bRetry = true;
		RetryStep = Step;
		return true;
	}

private:
	void Touch(FIndex Index)
	{
		if (Results[Index].bDirty) { return; }
		Results[Index].bDirty = true;
		Dirty.push_back(Index);
	}

	[[nodiscard]] bool Record(FControlGrant Token, std::uint64_t Step, std::uint64_t Sequence,
		const T& Value, EState StateToSet)
	{
		FControlAccess Access{};
		if (bPreparing || bPrepared || !Control.Frozen() || Control.Step() != Step || !Control.Resolve(Token, Access)) { return false; }
		const FIndex Index = Token.Binding.Index;
		if constexpr (Held)
		{
			auto& Slot = Slots[Index];
			if (Slot.bQueued)
			{
				if (Sequence <= Slot.Sequence) { return false; }
			}
			else
			{
				if (Pending.size() >= Limit) { return false; }
				Pending.push_back(Index);
			}
			Slot = { Token, Sequence, Value, StateToSet, true };
		}
		else
		{
			if (Pending.size() >= Limit) { return false; }
			const auto Bucket = BucketFor(Index, Sequence);
			for (auto I = Buckets[Bucket]; I != None; I = Pending[I].HashNext)
			{
				const auto& Row = Pending[I];
				if (Row.Grant == Token && Row.Sequence == Sequence) { return false; }
			}
			Pending.push_back({ Token, Sequence, Value });
			LinkDelta(static_cast<FIndex>(Pending.size() - 1));
		}
		Touch(Access.Endpoint.Index);
		return true;
	}

	// Two sparse indexes on interval rows. The first groups samples by binding
	// for consumption, the second checks duplicates independent of arrival order.
	[[nodiscard]] FIndex BucketFor(FIndex Index, std::uint64_t Sequence) const
	{
		return static_cast<FIndex>(FEntityGuid{ Index, Sequence }.Hash() % Limit);
	}

	void LinkDelta(FIndex I) requires (!Held)
	{
		auto& Row = Pending[I];
		auto& Head = Slots[Row.Grant.Binding.Index];
		auto& Bucket = Buckets[BucketFor(Row.Grant.Binding.Index, Row.Sequence)];
		Row.Next = Head;
		Head = I;
		Row.HashNext = Bucket;
		Bucket = I;
	}

	void ClearDeltaLinks() requires (!Held)
	{
		for (const auto& Row : Pending)
		{
			Slots[Row.Grant.Binding.Index] = None;
			Buckets[BucketFor(Row.Grant.Binding.Index, Row.Sequence)] = None;
		}
	}

	// Structure can change between Abort and the next BeginStep. Free revoked
	// rows here so retries can use the full budget, including a recycled slot.
	void FilterRetry()
	{
		FControlAccess Access{};
		if constexpr (Held)
		{
			std::erase_if(Pending, [&](FIndex I)
			{
				auto& Slot = Slots[I];
				Slot.bQueued = Control.Resolve(Slot.Grant, Access);
				return !Slot.bQueued;
			});
		}
		else
		{
			ClearDeltaLinks();
			std::erase_if(Pending, [&](const FDelta& Row) { return !Control.Resolve(Row.Grant, Access); });
			for (FIndex I = 0; I < Pending.size(); ++I) { LinkDelta(I); }
		}
	}

	void CollectDeltas(const FControlAccess& Access, FIndex Head) requires (!Held)
	{
		for (auto I = Head; I != None; I = Pending[I].Next)
		{
			const auto& Row = Pending[I];
			if (Row.Grant == Access.Grant) { Scratch.push_back({ Access.Source, Row.Sequence, Row.Value }); }
		}
	}

	void Reduce(FResult& Out)
	{
		Work.Contributions += Scratch.size();
		Out.State = EState::Value;
		if (Scratch.size() == 1)
		{
			Out.Value = Scratch.front().Value;
			return;
		}
		std::sort(Scratch.begin(), Scratch.end(), [](const FContribution& A, const FContribution& B)
		{
			return A.Source == B.Source ? A.Sequence < B.Sequence : A.Source < B.Source;
		});
		Out.Value = Compose(Scratch);
		++Work.Compositions;
	}

	FControlAuthority Control;
	std::vector<FResult> Results;
	std::vector<FSlot> Slots;
	std::vector<FIndex> Buckets;
	std::vector<FIndex> Dirty;
	std::vector<FPending> Pending;
	std::vector<FContribution> Scratch;
	FIndex Limit;
	FCombine Compose;
	FControlValueStats Work{};
	std::uint64_t RetryStep{};
	bool bRetry{};
	bool bPreparing{};
	bool bPrepared{};
};
} // namespace Maho::Simulation
