/// @file One transition per ordered input and no callbacks. See docs/EVENT_MACHINE.md.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <utility>
#include <vector>

namespace Maho::Simulation
{

enum class EMachineSource : std::uint8_t { Scalar, Payload, Counter, CounterPair };
enum class EMachineCompare : std::uint8_t { Less, AtMost, Equal, NotEqual, AtLeast, Greater };

/// Scalar and Payload compare to Threshold. Counter compares to Count;
/// CounterPair compares Counters[Index] to Counters[OtherIndex]. Zero any unused fields.
struct FMachineCondition
{
	EMachineSource Source{};
	EMachineCompare Compare{};
	std::uint32_t Index{};
	double Threshold{};
	std::uint64_t Count{};
	std::uint32_t OtherIndex{};
};

struct FMachineRule
{
	std::uint32_t Id{}, From{}, Trigger{}, To{}, Action{};
	std::int32_t Priority{};
	std::uint32_t FirstCondition{}, ConditionCount{};
};

struct FMachineState
{
	std::uint32_t State{};
	std::uint64_t LastStep{};
	bool operator==(const FMachineState&) const = default;
};

struct FMachineInput
{
	std::uint64_t Order{};
	std::uint32_t Trigger{};
	double Payload{};
};

struct FMachineFact
{
	std::uint64_t Step{}, Order{};
	std::uint32_t Trigger{}, From{}, To{}, Rule{}, Action{};
	bool operator==(const FMachineFact&) const = default;
};

enum class EMachineError : std::uint8_t { None, Alias, State, Step, Readings, Capacity, Input, Order };

struct FMachineResult
{
	EMachineError Error{};
	std::size_t FactCount{};
	explicit operator bool() const noexcept { return Error == EMachineError::None; }
};

/// Bind a fixed definition version to each state for its lifetime.
/// Build on a cold path. Concurrent readers may share a built table.
class FEventMachine
{
public:
	[[nodiscard]] bool Build(std::uint32_t StateCount, std::uint32_t ScalarCount, std::uint32_t CounterCount,
		std::span<const FMachineRule> Rules, std::span<const FMachineCondition> Conditions)
	{
		if (!StateCount) { return false; }
		for (const auto& C : Conditions)
		{
			if (!Valid(C, ScalarCount, CounterCount)) { return false; }
		}
		for (const auto& R : Rules)
		{
			if (!R.Id || !R.Trigger || R.From >= StateCount || R.To >= StateCount
				|| R.FirstCondition > Conditions.size()
				|| R.ConditionCount > Conditions.size() - R.FirstCondition) { return false; }
		}
		std::vector<FMachineRule> Sorted(Rules.begin(), Rules.end());
		std::ranges::sort(Sorted, {}, &FMachineRule::Id);
		if (std::ranges::adjacent_find(Sorted, {}, &FMachineRule::Id) != Sorted.end()) { return false; }
		std::ranges::sort(Sorted, [](const FMachineRule& A, const FMachineRule& B)
		{
			if (A.From != B.From) { return A.From < B.From; }
			if (A.Trigger != B.Trigger) { return A.Trigger < B.Trigger; }
			if (A.Priority != B.Priority) { return A.Priority > B.Priority; }
			return A.Id < B.Id;
		});
		std::vector<FMachineCondition> Checks(Conditions.begin(), Conditions.end());
		Table.swap(Sorted);
		Guards.swap(Checks);
		States = StateCount;
		Scalars = ScalarCount;
		Counters = CounterCount;
		return true;
	}

	/// The caller supplies one authorized batch with frozen readings.
	/// Preflight failures leave both State and all Facts untouched.
	[[nodiscard]] FMachineResult Advance(FMachineState& State, std::uint64_t Step,
		std::span<const FMachineInput> Inputs, std::span<const double> Values,
		std::span<const std::uint64_t> Counts, std::span<FMachineFact> Facts) const noexcept
	{
		using E = EMachineError;
		const auto Row = std::as_bytes(std::span{ &State, 1 });
		const auto Output = std::as_bytes(Facts);
		if (Overlap(Row, Output)) { return { E::Alias }; }
		for (auto Read : { std::as_bytes(Inputs), std::as_bytes(Values), std::as_bytes(Counts) })
		{
			if (Overlap(Row, Read) || Overlap(Output, Read)) { return { E::Alias }; }
		}
		if (State.State >= States) { return { E::State }; }
		if (Step <= State.LastStep) { return { E::Step }; }
		if (Inputs.size() > Facts.size()) { return { E::Capacity }; }
		if (Scalars != Values.size() || Counters != Counts.size()) { return { E::Readings }; }
		for (double Value : Values)
		{
			if (!std::isfinite(Value)) { return { E::Readings }; }
		}
		std::uint64_t Previous = 0;
		for (const auto& Input : Inputs)
		{
			if (!Input.Trigger || !std::isfinite(Input.Payload)) { return { E::Input }; }
			if (Input.Order <= Previous) { return { E::Order }; }
			Previous = Input.Order;
		}

		auto Current = State.State;
		std::size_t Written = 0;
		for (const auto& Input : Inputs)
		{
			FMachineFact Fact{ Step, Input.Order, Input.Trigger, Current, Current };
			auto It = std::ranges::lower_bound(Table, std::pair{ Current, Input.Trigger }, {},
				[](const FMachineRule& R) { return std::pair{ R.From, R.Trigger }; });
			for (; It != Table.end() && It->From == Current && It->Trigger == Input.Trigger; ++It)
			{
				const auto Tests = std::span{ Guards }.subspan(It->FirstCondition, It->ConditionCount);
				if (!std::ranges::all_of(Tests, [&](const auto& C) { return Pass(C, Input.Payload, Values, Counts); }))
				{
					continue;
				}
				Fact.Rule = It->Id;
				Fact.Action = It->Action;
				Fact.To = It->To;
				break;
			}
			Facts[Written++] = Fact;
			Current = Fact.To;
		}
		State = { Current, Step };
		return { E::None, Written };
	}

private:
	static bool Overlap(std::span<const std::byte> A, std::span<const std::byte> B) noexcept
	{
		const std::less<const std::byte*> Less;
		return !A.empty() && !B.empty() && Less(A.data(), B.data() + B.size()) && Less(B.data(), A.data() + A.size());
	}

	static bool Valid(const FMachineCondition& C, std::uint32_t ScalarCount, std::uint32_t CounterCount) noexcept
	{
		using S = EMachineSource;
		if (C.Compare > EMachineCompare::Greater || !std::isfinite(C.Threshold)) { return false; }
		switch (C.Source)
		{
		case S::Scalar: return C.Index < ScalarCount && !C.Count && !C.OtherIndex;
		case S::Payload: return !C.Index && !C.Count && !C.OtherIndex;
		case S::Counter: return C.Index < CounterCount && C.Threshold == 0 && !C.OtherIndex;
		case S::CounterPair: return C.Index < CounterCount && C.OtherIndex < CounterCount && C.Threshold == 0 && !C.Count;
		}
		return false;
	}

	template<class T>
	static bool Compare(T A, EMachineCompare Op, T B) noexcept
	{
		using C = EMachineCompare;
		switch (Op)
		{
		case C::Less: return A < B;
		case C::AtMost: return A <= B;
		case C::Equal: return A == B;
		case C::NotEqual: return A != B;
		case C::AtLeast: return A >= B;
		case C::Greater: return A > B;
		}
		return false;
	}

	static bool Pass(const FMachineCondition& C, double Payload, std::span<const double> Values,
		std::span<const std::uint64_t> Counts) noexcept
	{
		using S = EMachineSource;
		switch (C.Source)
		{
		case S::Scalar: return Compare(Values[C.Index], C.Compare, C.Threshold);
		case S::Payload: return Compare(Payload, C.Compare, C.Threshold);
		case S::Counter: return Compare(Counts[C.Index], C.Compare, C.Count);
		case S::CounterPair: return Compare(Counts[C.Index], C.Compare, Counts[C.OtherIndex]);
		}
		return false;
	}

	std::vector<FMachineRule> Table;
	std::vector<FMachineCondition> Guards;
	std::uint32_t States{}, Scalars{}, Counters{};
};

} // namespace Maho::Simulation
