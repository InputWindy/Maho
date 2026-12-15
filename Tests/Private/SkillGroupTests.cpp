/// @file Shared skill deadlines, flat command order and failure isolation.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/SkillGroup.h>

#include <array>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using C = ESkillCommand;
using T = ESkillEventType;
using E = ESkillError;
using P = ESkillPhase;
constexpr auto KDue = FSkillEvent::NoCommand;
constexpr auto KLast = (std::numeric_limits<std::uint64_t>::max)();

void CheckContention(FContext& Context)
{
	// Instance zero can start instantly. Both higher instances are already
	// charging and must resolve first. Only one payment is possible.
	std::array Slots{ FSkillSlot{ 0, { 0, 1, 2, 4 } }, FSkillSlot{ 4, { 2, 1, 3, 4 } },
		FSkillSlot{ 9, { 2, 0, 1, 4 } } };
	std::array<FSkillExecution, 3> Temp{};
	std::array<FSkillGroupEvent, 6> Events{};
	std::uint64_t Balance = 4;
	const FSkillOrder Charge[]{ { 4, C::Start }, { 9, C::Start } };
	const auto Start = AdvanceSkillGroup(Slots, Balance, 1, Charge, Temp, Events);
	MAHO_TEST_REQUIRE(Context, Start && Start.EventCount == 2 && Start.NextWake == 3 && Balance == 4);
	const FSkillOrder Contest[]{ { 0, C::Start }, { 4, C::Cancel }, { 4, C::Start }, { 9, C::Start } };
	const auto Result = AdvanceSkillGroup(Slots, Balance, 3, Contest, Temp, Events);
	constexpr std::array Expected{
		FSkillGroupEvent{ 4, { 3, KDue, T::Committed } }, FSkillGroupEvent{ 9, { 3, KDue, T::CommitFailed } },
		FSkillGroupEvent{ 0, { 3, 0, T::RejectedResource } }, FSkillGroupEvent{ 4, { 3, 1, T::Cancelled } },
		FSkillGroupEvent{ 4, { 3, 2, T::RejectedCooldown } }, FSkillGroupEvent{ 9, { 3, 3, T::RejectedResource } }
	};
	MAHO_TEST_REQUIRE(Context, Result && Result.EventCount == Expected.size() && Events == Expected);
	MAHO_TEST_CHECK(Context, Balance == 0 && Result.NextWake == 6 && Slots[1].State.Phase == P::Idle
		&& !Slots[2].State.NextWakeStep() && Slots[0].State.LastStep == 3);

	// Release a cooldown before handling commands on any instance. The first
	// new instant start spends the replenished balance and sets the next timer.
	Balance = 4;
	const FSkillOrder StartBoth[]{ { 0, C::Start }, { 4, C::Start } };
	const auto Next = AdvanceSkillGroup(Slots, Balance, 6, StartBoth, Temp, Events);
	MAHO_TEST_REQUIRE(Context, Next && Next.EventCount == 4 && Next.NextWake == 7 && !Balance);
	constexpr std::array NextEvents{
		FSkillGroupEvent{ 4, { 6, KDue, T::CooldownExpired } }, FSkillGroupEvent{ 0, { 6, 0, T::Started } },
		FSkillGroupEvent{ 0, { 6, 0, T::Committed } }, FSkillGroupEvent{ 4, { 6, 1, T::RejectedResource } }
	};
	MAHO_TEST_CHECK(Context, std::equal(NextEvents.begin(), NextEvents.end(), Events.begin()));
	const auto End = AdvanceSkillGroup(Slots, Balance, 7, {}, Temp, Events);
	MAHO_TEST_CHECK(Context, End && End.EventCount == 1 && End.NextWake == 8 && Events[0].Event.Type == T::Ended);
	const auto Ready = AdvanceSkillGroup(Slots, Balance, 8, {}, Temp, Events);
	MAHO_TEST_CHECK(Context, Ready && Ready.EventCount == 1 && !Ready.NextWake && Events[0].Event.Type == T::CooldownExpired);
}

void CheckRetry(FContext& Context)
{
	// Stage a real payment before the late failure. Failed scratch is never read.
	constexpr FSkillSlot Charging{ 1, { 2, 1, 2, 3 }, { 1, 3, 0, P::Charging } };
	constexpr FSkillSlot Idle{ 8, { 0, 1, 1, 2 }, { 1 } };
	std::array Slots{ Charging, Idle };
	std::array<FSkillExecution, 2> Temp{};
	std::array<FSkillGroupEvent, 4> Events{};
	std::uint64_t Balance = 5;
	const FSkillOrder Good[]{ { 8, C::Start } };
	const FSkillOrder Bad[]{ { 8, C::Start }, { 8, static_cast<C>(255) } };
	const FSkillOrder Decreasing[]{ { 8, C::Start }, { 1, C::Cancel } };
	const FSkillOrder Unknown[]{ { 8, C::Start }, { 9, C::Start } };
	const auto Reject = [&](E Error, std::uint64_t Step, std::span<const FSkillOrder> Orders,
		std::size_t ScratchCount = 2, std::size_t Capacity = 4)
	{
		const auto Before = Slots;
		const auto Result = AdvanceSkillGroup(Slots, Balance, Step, Orders,
			std::span{ Temp }.first(ScratchCount), std::span{ Events }.first(Capacity));
		return Result.Error == Error && !Result && !Result.EventCount && !Result.NextWake && Balance == 5
			&& Slots[0].State == Before[0].State && Slots[1].State == Before[1].State;
	};
	MAHO_TEST_CHECK(Context, AdvanceSkillGroup({}, Balance, 3, {}, Temp, Events).Error == E::State);
	MAHO_TEST_CHECK(Context, Reject(E::Step, 1, {}) && Reject(E::Step, 4, {}));
	MAHO_TEST_CHECK(Context, Reject(E::Capacity, 3, Good, 1) && Reject(E::Capacity, 3, Good, 2, 2));
	MAHO_TEST_CHECK(Context, Reject(E::Capacity, 3, {}, 2, 0));
	MAHO_TEST_CHECK(Context, Reject(E::Command, 3, Bad) && Reject(E::Command, 3, Decreasing)
		&& Reject(E::Command, 3, Unknown));
	Slots[1].Instance = 1;
	MAHO_TEST_CHECK(Context, Reject(E::State, 3, {}));
	Slots[1].Instance = 0;
	MAHO_TEST_CHECK(Context, Reject(E::State, 3, {}));
	Slots[1] = Idle;
	Slots[1].State.LastStep = 2;
	MAHO_TEST_CHECK(Context, Reject(E::Step, 3, {}));
	Slots[1] = Idle;
	Slots[1].State.Deadline = 2;
	MAHO_TEST_CHECK(Context, Reject(E::State, 3, {}));
	Slots[1] = Idle;
	Slots[1].Rules.CooldownSteps = KLast;
	MAHO_TEST_CHECK(Context, Reject(E::Overflow, 3, Good));
	Slots[1] = Idle;
	const auto Retry = AdvanceSkillGroup(Slots, Balance, 3, Good, Temp, Events);
	MAHO_TEST_REQUIRE(Context, Retry && Retry.EventCount == 3 && Retry.NextWake == 4 && !Balance);
	MAHO_TEST_CHECK(Context, Slots[0].State.Phase == P::Active && Slots[1].State.Phase == P::Active
		&& Events[0].Event.Type == T::Committed && Events[1].Event.Type == T::Started && Events[2].Event.Type == T::Committed);
	MAHO_TEST_CHECK(Context, AdvanceSkillGroup(Slots, Balance, 3, Good, Temp, Events).Error == E::Step && !Balance);
}

void CheckSingleton(FContext& Context)
{
	const auto Before = FMemory::CaptureSnapshot();
	for (auto Charge : { 0u, 1u, 2u })
	for (auto Active : { 0u, 1u, 3u })
	for (auto Cooldown : { 0u, 1u, 4u })
	{
		const FSkillRules Rules{ Charge, Active, Cooldown, 2 };
		FSkillExecution Single{};
		FSkillSlot Slots[]{ { KLast, Rules } };
		FSkillExecution Temp[1]{};
		std::uint64_t First = 13, Second = First;
		for (std::uint64_t Step = 1; Step <= 32; ++Step)
		{
			const std::array Commands{ C::Start, C::Cancel, C::Start };
			const std::array Orders{ FSkillOrder{ KLast, C::Start }, FSkillOrder{ KLast, C::Cancel },
				FSkillOrder{ KLast, C::Start } };
			const auto Count = static_cast<std::size_t>(Step % 4);
			std::array<FSkillEvent, 12> A{};
			std::array<FSkillGroupEvent, 12> B{};
			const auto One = AdvanceSkill(Single, Rules, First, Step, std::span{ Commands }.first(Count), A);
			const auto Group = AdvanceSkillGroup(Slots, Second, Step, std::span{ Orders }.first(Count), Temp, B);
			MAHO_TEST_REQUIRE(Context, One && Group && One.EventCount == Group.EventCount);
			MAHO_TEST_CHECK(Context, Single == Slots[0].State && First == Second && Single.NextWakeStep() == Group.NextWake);
			for (std::size_t I = 0; I < One.EventCount; ++I)
			{
				MAHO_TEST_CHECK(Context, B[I].Instance == KLast && B[I].Event == A[I]);
			}
		}
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount && After.TotalFreeCount == Before.TotalFreeCount);
}

void CheckSkillGroup(FContext& Context)
{
	CheckContention(Context);
	if (!Context.IsAborted()) { CheckRetry(Context); }
	if (!Context.IsAborted()) { CheckSingleton(Context); }
}
} // namespace

MAHO_TEST_CASE("World.SkillGroup", CheckSkillGroup)
