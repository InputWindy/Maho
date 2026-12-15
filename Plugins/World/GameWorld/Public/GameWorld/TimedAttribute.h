/// @file Ordered finite contributions to one scalar. See docs/ME10_TIMED_ATTRIBUTE.md.
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>

namespace Maho::Simulation
{

struct FTimedAttribute
{
	double Base{}, Value{}; // Value is the derived interval input. Initialize both to the same scalar.
	std::uint64_t LastStep{}, LastSerial{};
	std::size_t Count{};
	bool operator==(const FTimedAttribute&) const = default;
};

struct FTimedLayer
{
	FEntityGuid Source{};
	std::uint64_t Lifetime{}, Serial{}, Start{}, Deadline{}, Period{};
	double Add{}, Multiply = 1, Pulse{};
	bool operator==(const FTimedLayer&) const = default;
};

enum class ETimedOrderType : std::uint8_t { Apply, Remove, SetBase, Refresh };

/// Apply captures a contribution and an optional, independent periodic base delta.
/// Remove identifies one layer by source, lifetime and serial. SetBase replaces
/// the base with Add. Refresh gives a matching layer Duration more steps from
/// this boundary, preserving the original pulse phase. Leave unused fields at defaults.
struct FTimedOrder
{
	ETimedOrderType Type{};
	FEntityGuid Source{};
	std::uint64_t Lifetime{}, Serial{}, Duration{}, Period{};
	double Add{}, Multiply = 1, Pulse{};
};

enum class ETimedEventType : std::uint8_t { Pulsed, Expired, Applied, RejectedFull, Removed, Missing, BaseSet, Refreshed };

struct FTimedEvent
{
	static constexpr auto NoCommand = (std::numeric_limits<std::size_t>::max)();
	std::uint64_t Step{};
	FEntityGuid Source{};
	std::uint64_t Lifetime{}, Serial{};
	std::size_t CommandIndex = NoCommand;
	double Base{}; // After this operation, before any later writes at the same boundary.
	ETimedEventType Type{};
	bool operator==(const FTimedEvent&) const = default;
};

enum class ETimedError : std::uint8_t { None, Alias, Step, State, Command, Overflow, Capacity };

struct FTimedResult
{
	ETimedError Error{};
	std::size_t EventCount{};
	std::uint64_t NextWake{}; // Zero when no layer remains.
	explicit operator bool() const noexcept { return Error == ETimedError::None; }
};

namespace TimedDetail
{
/// Include unused tails. In particular the candidate and authority may be
/// partially overlapping subspans of the same arena.
inline bool Disjoint(std::span<const std::span<const std::byte>> Buffers) noexcept
{
	const std::less<const std::byte*> Less;
	for (std::size_t I = 0; I < Buffers.size(); ++I)
	{
		const auto A = Buffers[I];
		if (A.empty()) { continue; }
		for (const auto B : Buffers.first(I))
		{
			if (!B.empty() && Less(A.data(), B.data() + B.size()) && Less(B.data(), A.data() + A.size()))
			{
				return false;
			}
		}
	}
	return true;
}

inline bool ValidPayload(double Add, double Multiply, double Pulse, std::uint64_t Period) noexcept
{
	return std::isfinite(Add) && std::isfinite(Multiply) && std::isfinite(Pulse) && (Period || Pulse == 0);
}

/// Last is within [Start, Deadline). Compare remaining times before adding
/// so a pulse beyond the finite lifetime never needs a representable date.
inline std::uint64_t NextDue(const FTimedLayer& Layer, std::uint64_t Last) noexcept
{
	if (!Layer.Period) { return Layer.Deadline; }
	const auto Delta = Layer.Period - (Last - Layer.Start) % Layer.Period;
	return Last + (std::min)(Delta, Layer.Deadline - Last);
}
} // namespace TimedDetail

/// One target lifetime, one attribute, one fixed stacking rule. Provide all
/// authorized orders exactly once in logical order. The caller binds the group
/// to its owner and rule version. Synchronize on each input and earliest wake.
/// All five buffers must be disjoint. Scratch and Events may be dirty on error.
/// Success publishes the state, Layers[0,Count) and Events[0,EventCount) together.
[[nodiscard]] inline FTimedResult AdvanceTimedAttribute(FTimedAttribute& State, std::span<FTimedLayer> Layers,
	std::size_t StackLimit, std::uint64_t Step, std::span<const FTimedOrder> Orders,
	std::span<FTimedLayer> Scratch, std::span<FTimedEvent> Events) noexcept
{
	using E = ETimedError;
	using T = ETimedEventType;
	constexpr auto Max = (std::numeric_limits<std::uint64_t>::max)();
	const std::array Buffers{ std::as_bytes(std::span{ &State, 1 }), std::as_bytes(Layers),
		std::as_bytes(Orders), std::as_bytes(Scratch), std::as_bytes(Events) };
	if (!TimedDetail::Disjoint(Buffers)) { return { E::Alias }; }
	if (Step <= State.LastStep) { return { E::Step }; }
	if (!StackLimit || State.Count > StackLimit || !std::isfinite(State.Base)
		|| (!State.LastStep && State.LastSerial)) { return { E::State }; }
	if (State.Count > Layers.size() || Orders.size() > Events.size()) { return { E::Capacity }; }

	// Value is a disposable cache, excluded from authoritative input.
	FTimedAttribute Next{ State.Base, 0, Step, State.LastSerial };
	std::size_t Index = FTimedEvent::NoCommand;
	std::size_t Count = 0;
	const auto Emit = [&](T Type, const auto& Item)
	{
		if (Count == Events.size()) { return false; }
		Events[Count++] = { Step, Item.Source, Item.Lifetime, Item.Serial, Index, Next.Base, Type };
		return true;
	};

	// All old pulses precede every expiration, including the final pulse at
	// the deadline. Preserve serial order in both passes and after compaction.
	const auto Old = Layers.first(State.Count);
	std::uint64_t Previous = 0;
	for (const auto& Layer : Old)
	{
		if (!Layer.Source.IsValid() || !Layer.Lifetime || Layer.Serial <= Previous || Layer.Serial > State.LastSerial
			|| !Layer.Start || Layer.Start > State.LastStep || Layer.Deadline <= State.LastStep
			|| !TimedDetail::ValidPayload(Layer.Add, Layer.Multiply, Layer.Pulse, Layer.Period)) { return { E::State }; }
		Previous = Layer.Serial;
		if (TimedDetail::NextDue(Layer, State.LastStep) < Step) { return { E::Step }; }
		if (Layer.Period && (Step - Layer.Start) % Layer.Period == 0)
		{
			Next.Base += Layer.Pulse;
			if (!std::isfinite(Next.Base)) { return { E::Overflow }; }
			if (!Emit(T::Pulsed, Layer)) { return { E::Capacity }; }
		}
	}
	for (const auto& Layer : Old)
	{
		if (Layer.Deadline == Step)
		{
			if (!Emit(T::Expired, Layer)) { return { E::Capacity }; }
		}
		else
		{
			if (Next.Count == Scratch.size()) { return { E::Capacity }; }
			Scratch[Next.Count++] = Layer;
		}
	}

	for (Index = 0; Index < Orders.size(); ++Index)
	{
		const auto& Order = Orders[Index];
		if (!TimedDetail::ValidPayload(Order.Add, Order.Multiply, Order.Pulse, Order.Period)) { return { E::Command }; }
		if (Order.Type == ETimedOrderType::Apply)
		{
			if (!Order.Source.IsValid() || !Order.Lifetime || Order.Serial || !Order.Duration) { return { E::Command }; }
			if (Next.Count == StackLimit)
			{
				if (!Emit(T::RejectedFull, Order)) { return { E::Capacity }; }
				continue;
			}
			if (Order.Duration > Max - Step || Next.LastSerial == Max) { return { E::Overflow }; }
			if (Next.Count == Scratch.size()) { return { E::Capacity }; }
			auto& Layer = Scratch[Next.Count++];
			Layer = { Order.Source, Order.Lifetime, ++Next.LastSerial, Step, Step + Order.Duration,
				Order.Period, Order.Add, Order.Multiply, Order.Pulse };
			if (!Emit(T::Applied, Layer)) { return { E::Capacity }; }
			continue;
		}
		if (Order.Period || Order.Multiply != 1) { return { E::Command }; }
		if (Order.Type == ETimedOrderType::SetBase)
		{
			if (Order.Source.IsValid() || Order.Lifetime || Order.Serial || Order.Duration) { return { E::Command }; }
			Next.Base = Order.Add;
			if (!Emit(T::BaseSet, Order)) { return { E::Capacity }; }
			continue;
		}
		const bool Refresh = Order.Type == ETimedOrderType::Refresh;
		if ((!Refresh && Order.Type != ETimedOrderType::Remove) || Refresh != (Order.Duration != 0)
			|| !Order.Source.IsValid()
			|| !Order.Lifetime || !Order.Serial || Order.Add != 0) { return { E::Command }; }
		const auto Live = Scratch.first(Next.Count);
		const auto It = std::ranges::lower_bound(Live, Order.Serial, {}, &FTimedLayer::Serial);
		const bool Found = It != Live.end() && It->Serial == Order.Serial
			&& It->Source == Order.Source && It->Lifetime == Order.Lifetime;
		if (!Found)
		{
			if (!Emit(T::Missing, Order)) { return { E::Capacity }; }
			continue;
		}
		if (Refresh)
		{
			if (Order.Duration > Max - Step) { return { E::Overflow }; }
			It->Deadline = Step + Order.Duration;
		}
		else
		{
			std::move(It + 1, Live.end(), It);
			--Next.Count;
		}
		if (!Emit(Refresh ? T::Refreshed : T::Removed, Order)) { return { E::Capacity }; }
	}

	// Re-evaluate from the current base. Neither zero multipliers nor rounded
	// floating-point sums admit a general inverse when a contribution leaves.
	if (Next.Count > Layers.size()) { return { E::Capacity }; }
	std::uint64_t Wake = 0;
	double Sum = 0, Product = 1;
	const auto Live = Scratch.first(Next.Count);
	for (const auto& Layer : Live)
	{
		Sum += Layer.Add;
		Product *= Layer.Multiply;
		if (!std::isfinite(Sum) || !std::isfinite(Product)) { return { E::Overflow }; }
		const auto At = TimedDetail::NextDue(Layer, Step);
		if (!Wake || At < Wake) { Wake = At; }
	}
	Next.Value = Next.Base + Sum;
	if (!std::isfinite(Next.Value)) { return { E::Overflow }; }
	Next.Value *= Product;
	if (!std::isfinite(Next.Value)) { return { E::Overflow }; }

	std::copy(Live.begin(), Live.end(), Layers.begin());
	State = Next;
	return { E::None, Count, Wake };
}

} // namespace Maho::Simulation
