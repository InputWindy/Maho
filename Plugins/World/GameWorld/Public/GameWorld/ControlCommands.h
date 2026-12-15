/// @file Bounded ordered inputs for one decision. See docs/ME06_07_CONTROL.md.
#pragma once

#include <GameWorld/ControlAuthority.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho::Simulation
{

enum class EControlCommandError : std::uint8_t
{
	None, Phase, Step, Unauthorized, Duplicate, Capacity
};

struct FControlCommandWork
{
	std::uint64_t Probes{};
	std::uint64_t Rechecked{};
	std::uint64_t Invalidated{};
	std::uint64_t Comparisons{};
};

/// One writer merges private producer spans after their barrier. No world writes
/// until Prepare succeeds. Abort only before execution. During publication retry
/// keep the prepared view and do not execute it again.
template<class T>
class TControlCommands final
{
	static_assert(std::is_trivially_copyable_v<T> && std::is_copy_constructible_v<T>
		&& std::is_copy_assignable_v<T>, "Command payloads must be plain values");

public:
	struct FInput
	{
		FControlGrant Grant;
		std::uint64_t Step;
		std::uint64_t Sequence; // Unique within this grant and step, including zero.
		T Value;
	};

	struct FCommand
	{
		FControlAccess Access;
		std::uint64_t Sequence;
		T Value;
	};

	TControlCommands(std::uint32_t MaxEndpoints, std::uint32_t MaxBindings, std::uint32_t MaxCommands)
		: Owners(MaxEndpoints, MaxBindings), Limit(MaxCommands),
		  Index(std::size_t{ 2 } * MaxCommands + 1)
	{
		Rows.reserve(Limit);
		Occupied.reserve(Limit);
	}

	[[nodiscard]] const FControlAuthority& Authority() const noexcept { return Owners; }
	[[nodiscard]] FControlEndpoint Register(FControlKey Key, EControlMode Mode = EControlMode::Exclusive)
	{
		return Owners.Register(Key, Mode);
	}
	[[nodiscard]] bool Unregister(FControlEndpoint Endpoint) { return Owners.Unregister(Endpoint); }
	[[nodiscard]] FControlBinding Bind(FControlEndpoint Endpoint, FEntityGuid Source,
		std::int32_t Priority = 0, std::uint64_t ExpiresAt = 0)
	{
		return Owners.Bind(Endpoint, Source, Priority, ExpiresAt);
	}
	[[nodiscard]] bool Revoke(FControlBinding Binding) { return Owners.Revoke(Binding); }
	[[nodiscard]] FControlGrant Grant(FControlBinding Binding) const { return Owners.Grant(Binding); }

	[[nodiscard]] bool BeginStep(std::uint64_t Step)
	{
		if ((RetryStep && *RetryStep != Step) || !Owners.BeginStep(Step)) { return false; }
		Counters = {};
		Error = EControlCommandError::None;
		if (RetryStep)
		{
			// Structure may have changed since Abort. Return invalidated space
			// before admitting replacements, even when the queue was full.
			Revalidate();
			for (std::size_t I = 0; I < Rows.size(); ++I)
			{
				AddIndex(FindSlot(Rows[I].Access.Grant, Rows[I].Sequence), I);
			}
			RetryStep.reset();
		}
		return true;
	}

	[[nodiscard]] bool Submit(FControlGrant Token, std::uint64_t Step, std::uint64_t Sequence, const T& Value)
	{
		const FInput Input{ Token, Step, Sequence, Value };
		return Submit(std::span{ &Input, 1 });
	}

	[[nodiscard]] bool Submit(std::span<const FInput> Inputs)
	{
		return SubmitBatches(std::span{ &Inputs, 1 });
	}

	/// Atomic admission across all producers. On failure no prefix survives.
	/// Call with the entire barrier's set to reject ambiguous keys or overload
	/// independently of the order in which producers finished.
	[[nodiscard]] bool SubmitBatches(std::span<const std::span<const FInput>> Batches)
	{
		Error = EControlCommandError::None;
		if (!Owners.Frozen() || bPrepared) { Error = EControlCommandError::Phase; return false; }
		const auto Start = Rows.size();
		for (const auto Batch : Batches)
		{
			if (Batch.size() > Limit - Rows.size()) { return Reject(Start, EControlCommandError::Capacity); }
			for (const auto& Input : Batch)
			{
				if (Input.Step != Owners.Step()) { return Reject(Start, EControlCommandError::Step); }
				FControlAccess Access{};
				if (!Owners.Resolve(Input.Grant, Access)) { return Reject(Start, EControlCommandError::Unauthorized); }
				const auto Slot = FindSlot(Input.Grant, Input.Sequence);
				if (Index[Slot]) { return Reject(Start, EControlCommandError::Duplicate); }
				AddIndex(Slot, Rows.size());
				Rows.push_back({ Access, Input.Sequence, Input.Value });
			}
		}
		return true;
	}

	[[nodiscard]] bool Prepare()
	{
		if (!Owners.Frozen() || bPrepared) { return false; }
		ClearIndex(0);
		Revalidate();
		OrderRows();
		bPrepared = true;
		return true;
	}

	[[nodiscard]] bool IsPrepared() const noexcept { return bPrepared; }
	/// Borrowed only between Prepare and Commit/Abort.
	[[nodiscard]] std::span<const FCommand> Prepared() const noexcept
	{
		return bPrepared ? std::span<const FCommand>{ Rows } : std::span<const FCommand>{};
	}

	[[nodiscard]] bool Commit()
	{
		if (!bPrepared || !Owners.Commit()) { return false; }
		Rows.clear();
		bPrepared = false;
		return true;
	}

	[[nodiscard]] bool Abort()
	{
		const auto Step = Owners.Step();
		if (!Owners.Abort()) { return false; }
		RetryStep = Step;
		ClearIndex(0);
		bPrepared = false;
		return true;
	}

	[[nodiscard]] std::size_t Pending() const noexcept { return Rows.size(); }
	[[nodiscard]] EControlCommandError LastError() const noexcept { return Error; }
	[[nodiscard]] const FControlCommandWork& Work() const noexcept { return Counters; }
	[[nodiscard]] std::size_t ResidentBytes() const noexcept
	{
		return Owners.ResidentBytes() + Rows.capacity() * sizeof(FCommand)
			+ Index.capacity() * sizeof(std::uint32_t) + Occupied.capacity() * sizeof(std::size_t);
	}

private:
	void OrderRows()
	{
		if (Rows.size() < 2) { return; }
		const auto Before = [this](const FCommand& A, const FCommand& B)
		{
			++Counters.Comparisons;
			if (A.Access.Key != B.Access.Key) { return A.Access.Key < B.Access.Key; }
			if (A.Access.Priority != B.Access.Priority) { return A.Access.Priority > B.Access.Priority; }
			if (A.Access.Source != B.Access.Source) { return A.Access.Source < B.Access.Source; }
			return A.Sequence < B.Sequence;
		};

		// Revalidation leaves one grant per (key, source), with unique sequences.
		// Thus every pair has a strict direction and reversing cannot reorder ties.
		const bool bAscending = Before(Rows[0], Rows[1]);
		for (std::size_t I = 2; I < Rows.size(); ++I)
		{
			if (Before(Rows[I - 1], Rows[I]) != bAscending)
			{
				std::sort(Rows.begin(), Rows.end(), Before);
				return;
			}
		}
		if (!bAscending) { std::reverse(Rows.begin(), Rows.end()); }
	}

	// Linear probing below half load. Physical slot only seeds the hash. The
	// complete grant is checked and never used as a logical ordering key.
	[[nodiscard]] std::size_t FindSlot(FControlGrant Token, std::uint64_t Sequence)
	{
		auto Slot = FEntityGuid{ Token.Binding.Index, Sequence }.Hash() % Index.size();
		for (;;)
		{
			++Counters.Probes;
			if (!Index[Slot]) { return Slot; }
			const auto& Row = Rows[Index[Slot] - 1];
			if (Row.Sequence == Sequence && Row.Access.Grant == Token) { return Slot; }
			if (++Slot == Index.size()) { Slot = 0; }
		}
	}

	void AddIndex(std::size_t Slot, std::size_t Row)
	{
		Index[Slot] = static_cast<std::uint32_t>(Row + 1);
		Occupied.push_back(Slot);
	}

	// Only reverse insertion order is removed, preserving older probe chains.
	void ClearIndex(std::size_t Start)
	{
		while (Occupied.size() > Start)
		{
			Index[Occupied.back()] = 0;
			Occupied.pop_back();
		}
	}

	bool Reject(std::size_t Start, EControlCommandError Reason)
	{
		ClearIndex(Start);
		while (Rows.size() > Start) { Rows.pop_back(); }
		Error = Reason;
		return false;
	}

	void Revalidate()
	{
		Counters.Rechecked += Rows.size();
		Counters.Invalidated += std::erase_if(Rows, [this](const FCommand& Row)
		{
			FControlAccess Access{};
			return !Owners.Resolve(Row.Access.Grant, Access);
		});
	}

	FControlAuthority Owners;
	std::size_t Limit;
	std::vector<FCommand> Rows;
	std::vector<std::uint32_t> Index;
	std::vector<std::size_t> Occupied;
	std::optional<std::uint64_t> RetryStep;
	FControlCommandWork Counters{};
	EControlCommandError Error{};
	bool bPrepared{};
};

} // namespace Maho::Simulation
