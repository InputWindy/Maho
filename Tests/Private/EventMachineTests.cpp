/// @file Deterministic, finite event folds over one frozen reading set.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/EventMachine.h>
#include <GameWorld/TimedAttribute.h>

#include <array>
#include <chrono>
#include <format>
#include <limits>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using U = std::uint64_t;
using S = EMachineSource;
using C = EMachineCompare;
using E = EMachineError;

void CheckSequences(FContext& Context)
{
	// High priority requires both readings. A failed guard falls through to
	// two tied defaults. Both choice and event order are independently observable.
	constexpr FMachineCondition Tests[]{ { S::Payload, C::Greater, 0, 0 }, { S::Scalar, C::AtMost, 0, 5 } };
	std::array Rules{ FMachineRule{ 5, 0, 1, 2, 50, -1 }, FMachineRule{ 2, 1, 2, 0, 20 },
		FMachineRule{ 4, 0, 1, 1, 40, -1 }, FMachineRule{ 1, 0, 1, 2, 10, 0, 0, 2 },
		FMachineRule{ 3, 2, 2, 2, 30 }, FMachineRule{ 6, 2, 1, 1, 60 } };
	FEventMachine Machine;
	for (int Pass = 0; Pass < 2; ++Pass)
	{
		MAHO_TEST_REQUIRE(Context, Machine.Build(3, 1, 0, Rules, Tests));
		std::ranges::reverse(Rules);
		for (double Level : { 5., 6. })
		for (unsigned Code = 0; Code < 4096; ++Code)
		{
			FMachineState State{};
			std::array<FMachineInput, 6> Inputs{};
			std::array<FMachineFact, 6> Facts{}, Expected{};
			std::uint32_t Row = 0;
			auto Word = Code;
			for (std::size_t I = 0; I < Inputs.size(); ++I, Word >>= 2)
			{
				const auto Digit = Word & 3;
				const auto Trigger = Digit < 2 ? 1u : Digit;
				Inputs[I] = { 2 * I + 1, Trigger, Digit == 0 ? 1. : 0. };
				std::uint32_t Id = 0;
				const auto From = Row;
				if (From == 0 && Trigger == 1)
				{
					const bool High = Digit == 0 && Level == 5;
					Id = High ? 1 : 4;
					Row = High ? 2 : 1;
				}
				else if (From == 1 && Trigger == 2) { Id = 2; Row = 0; }
				else if (From == 2 && Trigger == 2) { Id = 3; }
				else if (From == 2 && Trigger == 1) { Id = 6; Row = 1; }
				Expected[I] = { 7, Inputs[I].Order, Trigger, From, Row, Id, 10 * Id };
			}
			const auto R = Machine.Advance(State, 7, Inputs, { &Level, 1 }, {}, Facts);
			MAHO_TEST_REQUIRE(Context, R && R.FactCount == 6 && Facts == Expected
				&& State.State == Row && State.LastStep == 7);
		}
	}
}

void CheckCounts(FContext& Context)
{
	constexpr U Limit = U{ 1 } << 53;
	constexpr FMachineCondition Tests[]{ { S::CounterPair, C::AtLeast, 0, 0, 0, 1 },
		{ S::Counter, C::NotEqual, 0, 0, Limit }, { S::Counter, C::Equal, 0, 0, Limit },
		{ S::CounterPair, C::Less, 0, 0, 0, 1 } };
	constexpr FMachineRule Rules[]{ { 1, 0, 1, 0, 1, 1, 0, 2 }, { 2, 0, 1, 0, 2, 0, 2, 2 } };
	FEventMachine Machine;
	MAHO_TEST_REQUIRE(Context, Machine.Build(1, 0, 2, Rules, Tests));
	FMachineState State{};
	constexpr FMachineInput Inputs[]{ { 1, 1 }, { 2, 1 } };
	std::array<FMachineFact, 2> Facts{};
	std::array Counts{ Limit, Limit + 1 };
	MAHO_TEST_REQUIRE(Context, Machine.Advance(State, 1, Inputs, {}, Counts, Facts));
	MAHO_TEST_CHECK(Context, Facts[0].Rule == 2 && Facts[1].Rule == 2);
	Counts[0]++;
	MAHO_TEST_REQUIRE(Context, Machine.Advance(State, 2, Inputs, {}, Counts, Facts));
	MAHO_TEST_CHECK(Context, Facts[0].Rule == 1 && Facts[1].Rule == 1);
	Counts[1]++;
	MAHO_TEST_REQUIRE(Context, Machine.Advance(State, 3, Inputs, {}, Counts, Facts));
	MAHO_TEST_CHECK(Context, Facts[0].Rule == 0 && Facts[1].Rule == 0);
}

void CheckTimedInput(FContext& Context)
{
	constexpr FMachineCondition Tests[]{ { S::Scalar, C::AtLeast, 0, 16 }, { S::Scalar, C::Less, 0, 16 } };
	constexpr FMachineRule Rules[]{ { 1, 0, 1, 1, 10, 0, 0, 1 }, { 2, 1, 1, 0, 20, 0, 1, 1 } };
	FEventMachine Machine;
	MAHO_TEST_REQUIRE(Context, Machine.Build(2, 1, 0, Rules, Tests));
	FMachineState State{};
	FTimedAttribute Energy{ 2, 2 };
	std::array<FTimedLayer, 2> Layers{}, Scratch{};
	std::array<FTimedEvent, 4> Events{};
	constexpr FTimedOrder Start[]{ { ETimedOrderType::Apply, { 1, 1 }, 1, 0, 2, 1, 0, 2, 2 },
		{ ETimedOrderType::Apply, { 1, 1 }, 1, 0, 3, 0, 0, 2 } };
	constexpr FMachineInput Inputs[]{ { 1, 1 } };
	FMachineFact Facts[1]{};
	constexpr double Expected[]{ 8, 16, 12, 6 };
	constexpr unsigned Actions[]{ 0, 10, 20, 0 };
	for (U Step = 1; Step <= 4; ++Step)
	{
		const auto Orders = Step == 1 ? std::span<const FTimedOrder>{ Start } : std::span<const FTimedOrder>{};
		const auto Timed = AdvanceTimedAttribute(Energy, Layers, 2, Step, Orders, Scratch, Events);
		MAHO_TEST_REQUIRE(Context, Timed && Energy.Value == Expected[Step - 1]);
		MAHO_TEST_REQUIRE(Context, Machine.Advance(State, Step, Inputs, { &Energy.Value, 1 }, {}, Facts));
		MAHO_TEST_CHECK(Context, Facts[0].Action == Actions[Step - 1] && State.State == (Step == 2 ? 1u : 0u));
	}
}

void CheckFailures(FContext& Context)
{
	FEventMachine Machine;
	FMachineState State{ 0, 2 };
	std::array Facts{ FMachineFact{ 10, 1 }, FMachineFact{ 20, 2 }, FMachineFact{ 30, 3 } };
	const auto Before = State;
	const auto Old = Facts;
	constexpr auto NaN = std::numeric_limits<double>::quiet_NaN();
	constexpr U Counts[]{ 1 };
	constexpr double Values[]{ 3 };
	constexpr FMachineInput Inputs[]{ { 2, 1 }, { 4, 1 } };
	constexpr FMachineRule Rules[]{ { 1, 0, 1, 1, 4, 0, 0, 1 }, { 2, 1, 1, 1 } };
	constexpr FMachineCondition Tests[]{ { S::Counter, C::Equal, 0, 0, 1 } };
	const auto Try = [&](U Step, std::span<const FMachineInput> Batch, std::span<const double> Read,
		std::span<const U> Stock, std::size_t Capacity = 3)
	{
		return Machine.Advance(State, Step, Batch, Read, Stock, std::span{ Facts }.first(Capacity));
	};
	MAHO_TEST_CHECK(Context, Try(3, Inputs, Values, Counts).Error == E::State);
	MAHO_TEST_REQUIRE(Context, Machine.Build(2, 1, 1, Rules, Tests));
	auto BadRules = std::to_array(Rules);
	BadRules[1].Id = 1;
	MAHO_TEST_CHECK(Context, !Machine.Build(2, 1, 1, BadRules, Tests));
	BadRules[1].Id = 3;
	BadRules[1].To = 2;
	MAHO_TEST_CHECK(Context, !Machine.Build(2, 1, 1, BadRules, Tests));
	BadRules[1].To = 1;
	BadRules[1].ConditionCount = (std::numeric_limits<std::uint32_t>::max)();
	MAHO_TEST_CHECK(Context, !Machine.Build(2, 1, 1, BadRules, Tests));
	constexpr FMachineCondition Invalid[]{ { S::Scalar, C::Less, 1 }, { S::Scalar, C::Less, 0, NaN },
		{ S::CounterPair, C::Less, 0, 0, 0, 1 }, { S::Counter, C::Less, 0, 1 },
		{ static_cast<S>(99) }, { S::Payload, static_cast<C>(99) } };
	for (const auto& Cnd : Invalid)
	{
		MAHO_TEST_CHECK(Context, !Machine.Build(2, 1, 1, Rules, { &Cnd, 1 }));
	}
	MAHO_TEST_CHECK(Context, Try(2, Inputs, Values, Counts).Error == E::Step);
	MAHO_TEST_CHECK(Context, Try(3, Inputs, Values, Counts, 1).Error == E::Capacity);
	MAHO_TEST_CHECK(Context, Try(3, Inputs, {}, Counts).Error == E::Readings);
	MAHO_TEST_CHECK(Context, Try(3, Inputs, { &NaN, 1 }, Counts).Error == E::Readings);
	MAHO_TEST_CHECK(Context, Try(3, Inputs, Values, {}).Error == E::Readings);
	MAHO_TEST_CHECK(Context, Try(3, Inputs, Values, { &Facts[2].Order, 1 }).Error == E::Alias);
	MAHO_TEST_CHECK(Context, Try(3, Inputs, Values, { &State.LastStep, 1 }).Error == E::Alias);
	auto Bad = std::to_array(Inputs);
	for (auto Index : { 2u, 1u, 0u })
	{
		Bad[1].Order = Index;
		MAHO_TEST_CHECK(Context, Try(3, Bad, Values, Counts).Error == E::Order);
	}
	Bad[1] = { 4, 0 };
	MAHO_TEST_CHECK(Context, Try(3, Bad, Values, Counts).Error == E::Input);
	Bad[1] = { 4, 1, NaN };
	MAHO_TEST_CHECK(Context, Try(3, Bad, Values, Counts).Error == E::Input);
	MAHO_TEST_CHECK(Context, State == Before && Facts == Old);
	const auto Idle = Try(3, {}, Values, Counts, 0);
	MAHO_TEST_CHECK(Context, Idle && !Idle.FactCount && State.LastStep == 3 && Facts == Old);
	const auto Good = Try(5, Inputs, Values, Counts);
	MAHO_TEST_CHECK(Context, Good && Good.FactCount == 2 && Facts[0].Action == 4 && Facts[1].Rule == 2
		&& State.State == 1 && Facts[2] == Old[2]);
}

void Measure(FContext& Context, std::uint32_t Width)
{
	using Clock = std::chrono::steady_clock;
	constexpr std::size_t Active = 1024, Batch = 4, Warm = 4, Samples = 100;
	FEventMachine Machine;
	std::vector<FMachineRule> Rules;
	for (std::uint32_t I = 0; I < Width; ++I)
	{
		Rules.push_back({ I + 1, 0, 1, 0, I + 1, 0, 0, I + 1 == Width ? 0u : 1u });
	}
	constexpr FMachineCondition Tests[]{ { S::Scalar, C::Less, 0, 1 } };
	MAHO_TEST_REQUIRE(Context, Machine.Build(1, 1, 0, Rules, Tests));
	std::vector<FMachineState> States(Active);
	std::vector<FMachineFact> Facts(Active * Batch);
	constexpr FMachineInput Inputs[Batch]{ { 1, 1 }, { 2, 1 }, { 3, 1 }, { 4, 1 } };
	constexpr double Values[]{ 1 };
	std::array<std::int64_t, Samples> Times{};
	const auto Before = FMemory::CaptureSnapshot();
	for (std::size_t I = 0; I < Samples + Warm; ++I)
	{
		const auto Start = Clock::now();
		for (std::size_t J = 0; J < Active; ++J)
		{
			const auto R = Machine.Advance(States[J], I + 1, Inputs, Values, {},
				std::span{ Facts }.subspan(J * Batch, Batch));
			MAHO_TEST_REQUIRE(Context, R && R.FactCount == Batch);
		}
		const auto Ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - Start).count();
		if (I >= Warm) { Times[I - Warm] = Ns; }
		for (const auto& Fact : Facts)
		{
			MAHO_TEST_REQUIRE(Context, Fact.Step == I + 1 && Fact.Rule == Width && Fact.Action == Width);
		}
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount && After.TotalFreeCount == Before.TotalFreeCount);
	std::ranges::sort(Times);
	Context.Report(std::format("eventMachine active={} batch={} candidates={} samples={} p50Ns={} p99Ns={} maxNs={}"
		" allocs={} frees={} peakBytes={} stateBytes={} factBytes={} ruleBytes={} conditionBytes={}",
		Active, Batch, Width, Samples, Times[49], Times[98], Times.back(), After.TotalAllocCount - Before.TotalAllocCount,
		After.TotalFreeCount - Before.TotalFreeCount, After.TotalPeakBytes, sizeof(FMachineState), sizeof(FMachineFact),
		sizeof(FMachineRule), sizeof(FMachineCondition)));
}

void CheckEventMachine(FContext& Context)
{
	CheckSequences(Context);
	if (!Context.IsAborted()) { CheckCounts(Context); }
	if (!Context.IsAborted()) { CheckTimedInput(Context); }
	if (!Context.IsAborted()) { CheckFailures(Context); }
	for (auto Width : { 1u, 16u })
	{
		if (!Context.IsAborted()) { Measure(Context, Width); }
	}
}
} // namespace

MAHO_TEST_CASE("World.EventMachine", CheckEventMachine)
