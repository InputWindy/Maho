/// @file Independent finite clocks and ordered settlement at one boundary.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/TimedAttribute.h>

#include <chrono>
#include <format>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using U = std::uint64_t;
using E = ETimedError;
using C = ETimedOrderType;
using T = ETimedEventType;
constexpr FEntityGuid A{ 7, 1 }, B{ 2, 3 };
constexpr auto Due = FTimedEvent::NoCommand;
constexpr auto Last = (std::numeric_limits<U>::max)();

void CheckOrdering(FContext& Context)
{
	FTimedAttribute State{ 4, 4 };
	std::array<FTimedLayer, 2> Layers{}, Scratch{};
	std::array<FTimedEvent, 5> Events{};
	const auto Run = [&](U Step, std::span<const FTimedOrder> Orders)
	{
		return AdvanceTimedAttribute(State, Layers, 2, Step, Orders, Scratch, Events);
	};
	constexpr FTimedOrder Slow[]{ { C::Apply, A, 1, 0, 2, 2, 0, 0.5, 3 },
		{ C::Apply, B, 2, 0, 2, 2, 0, 0.5, -1 } };
	const auto Begin = Run(1, Slow);
	MAHO_TEST_REQUIRE(Context, Begin && Begin.NextWake == 3 && Begin.EventCount == 2 && State.Value == 1);
	constexpr FTimedOrder Freeze[]{ { C::Apply, A, 2, 0, 4, 0, 0, 0 } };
	const auto Full = Run(2, Freeze);
	MAHO_TEST_REQUIRE(Context, Full && Full.EventCount == 1 && Events[0].Type == T::RejectedFull
		&& Full.NextWake == 3 && State.LastSerial == 2 && State.Value == 1);
	const auto Next = Run(3, Freeze);
	constexpr std::array Expected{
		FTimedEvent{ 3, A, 1, 1, Due, 7, T::Pulsed }, FTimedEvent{ 3, B, 2, 2, Due, 6, T::Pulsed },
		FTimedEvent{ 3, A, 1, 1, Due, 6, T::Expired }, FTimedEvent{ 3, B, 2, 2, Due, 6, T::Expired },
		FTimedEvent{ 3, A, 2, 3, 0, 6, T::Applied } };
	MAHO_TEST_REQUIRE(Context, Next && Next.EventCount == 5 && Next.NextWake == 7 && Events == Expected);
	MAHO_TEST_CHECK(Context, State.Base == 6 && State.Value == 0 && State.Count == 1);

	constexpr FTimedOrder Edits[]{ { C::Remove, A, 1, 3 }, { C::Remove, B, 2, 3 },
		{ C::SetBase, {}, 0, 0, 0, 0, 9 }, { C::Apply, B, 1, 0, 2, 0, 1, 2 } };
	const auto Hidden = Run(4, Edits);
	MAHO_TEST_REQUIRE(Context, Hidden && Hidden.NextWake == 6 && Hidden.EventCount == 4 && State.Value == 0
		&& State.Base == 9 && Events[0].Type == T::Missing && Events[1].Type == T::Missing
		&& Events[2].Type == T::BaseSet && Events[3].Serial == 4);
	constexpr FTimedOrder Undo[]{ { C::Remove, A, 2, 3 }, { C::Remove, A, 2, 3 } };
	const auto Removed = Run(5, Undo);
	MAHO_TEST_CHECK(Context, Removed && Removed.NextWake == 6 && Removed.EventCount == 2
		&& Events[0].Type == T::Removed && Events[1].Type == T::Missing
		&& Layers[0].Serial == 4 && State.Count == 1 && State.Value == 20);
	const auto End = Run(6, {});
	MAHO_TEST_CHECK(Context, End && End.EventCount == 1 && !End.NextWake && !State.Count && State.Value == 9);
}

void CheckRefresh(FContext& Context)
{
	FTimedAttribute State{ 2, 2 };
	std::array<FTimedLayer, 2> Layers{}, Scratch{};
	std::array<FTimedEvent, 6> Events{};
	const auto Run = [&](U Step, std::span<const FTimedOrder> Orders, std::size_t Capacity = 6)
	{
		return AdvanceTimedAttribute(State, Layers, 2, Step, Orders, Scratch, std::span{ Events }.first(Capacity));
	};
	constexpr FTimedOrder Start[]{ { C::Apply, A, 1, 0, 4, 3, 1, 2, 5 }, { C::Apply, A, 1, 0, 9 } };
	MAHO_TEST_REQUIRE(Context, Run(1, Start));
	const auto Second = Layers[1];
	constexpr FTimedOrder Change[]{ { C::Apply, B, 1, 0, 2 }, { C::Refresh, B, 1, 1, 1 },
		{ C::Refresh, A, 2, 1, 1 }, { C::Refresh, A, 1, 1, 4 } };
	const auto Renew = Run(3, Change);
	MAHO_TEST_REQUIRE(Context, Renew && Renew.EventCount == 4 && Renew.NextWake == 4
		&& Events[0].Type == T::RejectedFull && Events[1].Type == T::Missing && Events[2].Type == T::Missing
		&& Events[3].Type == T::Refreshed && Events[3].Serial == 1 && Events[3].CommandIndex == 3);
	MAHO_TEST_CHECK(Context, State.LastSerial == 2 && State.Value == 6 && Layers[0].Deadline == 7
		&& Layers[0].Start == 1 && Layers[1] == Second);

	const auto Before = State;
	const auto Old = Layers;
	constexpr FTimedOrder Shorten[]{ { C::Refresh, A, 1, 2, 1 }, { C::Refresh, A, 1, 1, Last } };
	MAHO_TEST_CHECK(Context, Run(4, Shorten).Error == E::Overflow && Before == State && Old == Layers);
	const auto One = std::span{ Shorten }.first(1);
	MAHO_TEST_CHECK(Context, Run(4, One, 1).Error == E::Capacity && Before == State && Old == Layers);
	constexpr FTimedOrder Invalid[]{ { C::Refresh, A, 1, 1 }, { C::Refresh, A, 1, 1, 2, 0, 3 },
		{ C::Remove, A, 1, 1, 2 }, { C::SetBase, {}, 0, 0, 2 } };
	for (const auto& Order : Invalid)
	{
		MAHO_TEST_CHECK(Context, Run(4, { &Order, 1 }).Error == E::Command && Before == State && Old == Layers);
	}
	const auto Cut = Run(4, One);
	MAHO_TEST_REQUIRE(Context, Cut && Cut.NextWake == 5 && State.Base == 7 && State.Value == 16
		&& Events[0].Type == T::Pulsed && Events[1].Type == T::Refreshed);
	const auto Middle = Run(5, {});
	MAHO_TEST_REQUIRE(Context, Middle && Middle.NextWake == 7 && State.Count == 1 && Layers[0].Serial == 1);
	constexpr FTimedOrder Replace[]{ { C::Apply, A, 1, 0, 3 }, { C::Refresh, A, 1, 1, 2 },
		{ C::Refresh, A, 1, 3, Last - 7 } };
	const auto Final = Run(7, Replace);
	MAHO_TEST_REQUIRE(Context, Final && Final.NextWake == Last && Final.EventCount == 5 && State.Value == 12
		&& Events[0].Type == T::Pulsed && Events[1].Type == T::Expired && Events[2].Type == T::Applied
		&& Events[3].Type == T::Missing && Events[4].Type == T::Refreshed && Layers[0].Serial == 3);
	MAHO_TEST_CHECK(Context, Run(Last, {}) && State.Count == 0);
}

void CheckFailures(FContext& Context)
{
	FTimedAttribute State{ 2, 2 };
	std::array<FTimedLayer, 3> Layers{}, Scratch{};
	std::array<FTimedEvent, 5> Events{};
	constexpr FTimedOrder Start[]{ { C::Apply, A, 1, 0, 6, 2, 0, 2, 3 } };
	MAHO_TEST_REQUIRE(Context, AdvanceTimedAttribute(State, Layers, 3, 1, Start, Scratch, Events));
	const auto Reject = [&](E Error, U Step, std::span<const FTimedOrder> Orders,
		std::size_t Space = 3, std::size_t Capacity = 5)
	{
		const auto Old = State;
		const auto Copy = Layers;
		const auto R = AdvanceTimedAttribute(State, Layers, 3, Step, Orders,
			std::span{ Scratch }.first(Space), std::span{ Events }.first(Capacity));
		return !R && R.Error == Error && !R.EventCount && !R.NextWake && Old == State && Copy == Layers;
	};
	MAHO_TEST_CHECK(Context, Reject(E::Step, 1, {}) && Reject(E::Step, 4, {}));
	MAHO_TEST_CHECK(Context, Reject(E::Capacity, 3, Start, 3, 1) && Reject(E::Capacity, 3, Start, 1));
	const auto Old = State;
	const auto Copy = Layers;
	MAHO_TEST_CHECK(Context, AdvanceTimedAttribute(State, Layers, 3, 3, Start,
		std::span{ Layers }.subspan(1), Events).Error == E::Alias && Old == State && Copy == Layers);

	constexpr auto Big = (std::numeric_limits<double>::max)();
	constexpr auto Inf = std::numeric_limits<double>::infinity();
	for (const auto Bad : { FTimedOrder{ C::Apply, A, 0, 0, 1 }, FTimedOrder{ C::Apply, {}, 1, 0, 1 },
		FTimedOrder{ C::Apply, A, 1 }, FTimedOrder{ C::Apply, A, 1, 0, 1, 0, 0, 1, 2 },
		FTimedOrder{ C::Apply, A, 1, 0, 1, 0, Inf }, FTimedOrder{ C::Remove, B, 1, 0 },
		FTimedOrder{ C::SetBase, A }, FTimedOrder{ static_cast<C>(255) } })
	{
		const std::array Edits{ Start[0], Bad };
		MAHO_TEST_CHECK(Context, Reject(E::Command, 3, Edits));
	}
	for (const auto Bad : { FTimedOrder{ C::Apply, A, 1, 0, Last }, FTimedOrder{ C::Apply, A, 1, 0, 1, 0, 0, Big },
		FTimedOrder{ C::SetBase, {}, 0, 0, 0, 0, Big } })
	{
		const std::array Edits{ Start[0], Bad };
		MAHO_TEST_CHECK(Context, Reject(E::Overflow, 3, Edits));
	}
	Layers[0].Serial = 0;
	MAHO_TEST_CHECK(Context, Reject(E::State, 3, {}));
	Layers = Copy;
	State.LastSerial = Last - 1;
	const std::array Two{ Start[0], Start[0] };
	MAHO_TEST_CHECK(Context, Reject(E::Overflow, 3, Two));
	const auto Retry = AdvanceTimedAttribute(State, Layers, 3, 3, Start, Scratch, Events);
	MAHO_TEST_CHECK(Context, Retry && Retry.EventCount == 2 && State.LastSerial == Last
		&& State.Base == 5 && State.Value == 20 && Retry.NextWake == 5);
	MAHO_TEST_CHECK(Context, Reject(E::Overflow, 5, Start));

	State = { Big, Big };
	constexpr FTimedOrder Final[]{ { C::Apply, A, 1, 0, 2, Last, 0, 1, 1 },
		{ C::Apply, B, 1, 0, 2, 2, 0, 1, Big } };
	const auto AtLimit = AdvanceTimedAttribute(State, Layers, 3, Last - 2, Final, Scratch, Events);
	MAHO_TEST_REQUIRE(Context, AtLimit && AtLimit.NextWake == Last);
	MAHO_TEST_CHECK(Context, Reject(E::Overflow, Last, {}));
	State.Base = 0;
	const auto End = AdvanceTimedAttribute(State, Layers, 3, Last, {}, Scratch, Events);
	MAHO_TEST_CHECK(Context, End && End.EventCount == 3 && Events[0].Source == B && State.Base == Big && !End.NextWake);
}

// The reference visits each integer step and builds its event calendar by
// repeated addition. The tested group jumps to its own next wake.
void CheckCalendar(FContext& Context)
{
	for (U D = 1; D <= 12; ++D)
	for (U P = 0; P <= 12; ++P)
	for (U Shift = 0; Shift <= 6; ++Shift)
	{
		const std::array Orders{ FTimedOrder{ C::Apply, A, 1, 0, D, P, 1, 0.5, P ? 3.0 : 0.0 },
			FTimedOrder{ C::Apply, A, 2, 0, 7, 3, -2, 2, -1 } };
		const std::array<U, 2> Starts{ 1, 1 + Shift };
		FTimedAttribute State{ 4, 4 };
		std::array<FTimedLayer, 2> Layers{}, Scratch{};
		std::array<FTimedEvent, 5> Events{};
		double Base = 4;
		U Wake = 0;
		for (U Step = 1; Step <= 14; ++Step)
		{
			std::array<FTimedEvent, 5> Expected{};
			std::size_t Count = 0, Active = 0;
			double Sum = 0, Product = 1;
			U Next = 0;
			const auto Observe = [&](U At) { if (At > Step && (!Next || At < Next)) { Next = At; } };
			for (std::size_t I = 0; I < 2; ++I)
			{
				const auto& Item = Orders[I];
				if (Starts[I] > Step) { continue; }
				const U End = Starts[I] + Item.Duration;
				Observe(End);
				if (Step < End) { Sum += Item.Add; Product *= Item.Multiply; ++Active; }
				if (!Item.Period) { continue; }
				for (U At = Starts[I] + Item.Period; At <= End; At += Item.Period)
				{
					Observe(At);
					if (At != Step) { continue; }
					Base += Item.Pulse;
					Expected[Count++] = { Step, A, I + 1, I + 1, Due, Base, T::Pulsed };
				}
			}
			for (std::size_t I = 0; I < 2; ++I)
			{
				if (Step == Starts[I] + Orders[I].Duration)
				{
					Expected[Count++] = { Step, A, I + 1, I + 1, Due, Base, T::Expired };
				}
			}
			std::size_t Inputs = 0;
			for (std::size_t I = 0; I < 2; ++I)
			{
				if (Step == Starts[I]) { Expected[Count++] = { Step, A, I + 1, I + 1, Inputs++, Base, T::Applied }; }
			}
			if (Inputs || Wake == Step)
			{
				const auto Commands = std::span{ Orders }.subspan(Step == 1 ? 0 : 1, Inputs);
				const auto Result = AdvanceTimedAttribute(State, Layers, 2, Step, Commands, Scratch, Events);
				MAHO_TEST_REQUIRE(Context, Result && Result.EventCount == Count
					&& std::equal(Expected.begin(), Expected.begin() + Count, Events.begin()));
				Wake = Result.NextWake;
			}
			else { MAHO_TEST_REQUIRE(Context, !Count); }
			MAHO_TEST_REQUIRE(Context, Next == Wake && State.Base == Base && State.Value == (Base + Sum) * Product
				&& State.Count == Active);
		}
	}
}

void CheckRebuild(FContext& Context)
{
	FTimedAttribute State{ 2, 2 };
	std::array<FTimedLayer, 4> Layers{}, Scratch{};
	std::array<FTimedEvent, 4> Events{};
	constexpr FTimedOrder Orders[]{ { C::Apply, A, 1, 0, 3 }, { C::Apply, A, 2, 0, 4, 0, 1e20 },
		{ C::Apply, A, 3, 0, 4, 0, -1e20 }, { C::Apply, B, 1, 0, 4, 0, 1 } };
	MAHO_TEST_REQUIRE(Context, AdvanceTimedAttribute(State, Layers, 4, 1, Orders, Scratch, Events));
	MAHO_TEST_REQUIRE(Context, State.Value == 3);
	State.Value = std::numeric_limits<double>::quiet_NaN(); // Discard the derived cache.
	MAHO_TEST_REQUIRE(Context, AdvanceTimedAttribute(State, Layers, 4, 4, {}, Scratch, Events));
	MAHO_TEST_CHECK(Context, State.Value == 3 && State.Count == 3 && Layers[0].Serial == 2 && Layers[2].Serial == 4);
	State.Base = std::numeric_limits<double>::infinity();
	MAHO_TEST_CHECK(Context, AdvanceTimedAttribute(State, Layers, 4, 5, {}, Scratch, Events).Error == E::State);
}

// A selected batch, each group starting with empty storage. Simultaneous
// final pulses and expiration are measured separately from initial insertion.
void CheckWidth(FContext& Context, std::size_t Width)
{
	using Clock = std::chrono::steady_clock;
	constexpr std::size_t Active = 1024, Warm = 4, Samples = 100;
	std::vector<FTimedAttribute> States(Active);
	std::vector<FTimedLayer> Layers(Active * Width), Scratch(Width);
	std::vector<FTimedOrder> Orders(Width, FTimedOrder{ C::Apply, A, 1, 0, 1, 1, 1, 1, 1 });
	std::vector<FTimedEvent> Events(2 * Width * Active);
	std::array<std::int64_t, Samples> Times[2]{};
	const auto Before = FMemory::CaptureSnapshot();
	for (std::size_t N = 0; N < Warm + Samples; ++N)
	for (std::size_t Pass = 0; Pass < 2; ++Pass)
	{
		const auto Step = 2 * N + 1 + Pass;
		const auto Commands = Pass ? std::span<const FTimedOrder>{} : std::span<const FTimedOrder>{ Orders };
		const auto Start = Clock::now();
		for (std::size_t I = 0; I < Active; ++I)
		{
			const auto Result = AdvanceTimedAttribute(States[I], std::span{ Layers }.subspan(I * Width, Width),
				Width, Step, Commands, Scratch, std::span{ Events }.subspan(I * Width * 2, Width * 2));
			MAHO_TEST_REQUIRE(Context, Result && Result.EventCount == Width * (1 + Pass)
				&& Result.NextWake == (Pass ? 0 : Step + 1));
		}
		const auto Elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - Start).count();
		if (N >= Warm) { Times[Pass][N - Warm] = Elapsed; }
		for (std::size_t I = 0; I < Active; ++I)
		{
			MAHO_TEST_REQUIRE(Context, States[I].Count == (Pass ? 0 : Width)
				&& States[I].Base == static_cast<double>((N + Pass) * Width)
				&& States[I].Value == static_cast<double>((N + 1) * Width));
			const auto& Final = Events[I * Width * 2 + Width * (1 + Pass) - 1];
			MAHO_TEST_REQUIRE(Context, Final.Type == (Pass ? T::Expired : T::Applied)
				&& Final.Serial == (N + 1) * Width && Final.Step == Step);
		}
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
	for (std::size_t Pass = 0; Pass < 2; ++Pass)
	{
		auto& Data = Times[Pass];
		std::ranges::sort(Data);
		Context.Report(std::format("timedAttribute active={} width={} pass={} samples={} p50Ns={} p99Ns={} maxNs={}"
			" allocs={} frees={} peakBytes={} stateBytes={} layerBytes={} orderBytes={} eventBytes={}",
			Active, Width, Pass, Samples, Data[49], Data[98], Data.back(), After.TotalAllocCount - Before.TotalAllocCount,
			After.TotalFreeCount - Before.TotalFreeCount, After.TotalPeakBytes, sizeof(FTimedAttribute),
			sizeof(FTimedLayer), sizeof(FTimedOrder), sizeof(FTimedEvent)));
	}
}

void CheckTimedAttribute(FContext& Context)
{
	CheckOrdering(Context);
	if (!Context.IsAborted()) { CheckRefresh(Context); }
	if (!Context.IsAborted()) { CheckFailures(Context); }
	if (!Context.IsAborted()) { CheckCalendar(Context); }
	if (!Context.IsAborted()) { CheckRebuild(Context); }
	for (auto Width : { 1u, 4u, 16u })
	{
		if (!Context.IsAborted()) { CheckWidth(Context, Width); }
	}
}
} // namespace

MAHO_TEST_CASE("World.TimedAttribute", CheckTimedAttribute)
