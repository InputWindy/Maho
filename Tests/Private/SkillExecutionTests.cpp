/// @file CPU skill deadlines, authorization and shared resource ordering.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/ControlCommands.h>
#include <GameWorld/SkillExecution.h>

#include <array>
#include <initializer_list>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using E = ESkillEventType;
using C = ESkillCommand;
using P = ESkillPhase;
constexpr auto KDue = FSkillEvent::NoCommand;
constexpr auto KLast = (std::numeric_limits<std::uint64_t>::max)();

struct FTrial
{
	FSkillRules Rules;
	std::uint64_t Balance;
	FSkillExecution State{};

	bool Check(std::uint64_t Step, std::initializer_list<C> Commands, std::initializer_list<FSkillEvent> Expected)
	{
		std::array<FSkillEvent, 12> Events{};
		const auto Result = AdvanceSkill(State, Rules, Balance, Step, Commands, Events);
		return Result && State.LastStep == Step && Result.EventCount == Expected.size()
			&& std::equal(Expected.begin(), Expected.end(), Events.begin());
	}
};

void CheckDeadlines(FContext& Context)
{
	FTrial Slow{ { 2, 1, 5, 3 }, 7 };
	MAHO_TEST_REQUIRE(Context, Slow.Check(1, { C::Start }, { { 1, 0, E::Started } }));
	MAHO_TEST_CHECK(Context, Slow.State.Phase == P::Charging && Slow.State.NextWakeStep() == 3 && Slow.Balance == 7);
	auto Fast = Slow;
	MAHO_TEST_REQUIRE(Context, Slow.Check(2, {}, {}) && Slow.Check(3, {}, { { 3, KDue, E::Committed } }));
	MAHO_TEST_CHECK(Context, Slow.State.Phase == P::Active && Slow.State.NextWakeStep() == 4 && Slow.Balance == 4);
	auto Blocked = Slow;
	MAHO_TEST_REQUIRE(Context, Blocked.Check(4, { C::Start }, { { 4, KDue, E::Ended }, { 4, 0, E::RejectedCooldown } }));
	MAHO_TEST_REQUIRE(Context, Slow.Check(4, {}, { { 4, KDue, E::Ended } }));
	MAHO_TEST_CHECK(Context, Slow.State == Blocked.State && Slow.Balance == Blocked.Balance);
	MAHO_TEST_CHECK(Context, Slow.State.Phase == P::Idle && Slow.State.NextWakeStep() == 8);
	for (std::uint64_t Step = 5; Step < 8; ++Step) { MAHO_TEST_REQUIRE(Context, Slow.Check(Step, {}, {})); }
	MAHO_TEST_REQUIRE(Context, Slow.Check(8, { C::Start }, { { 8, KDue, E::CooldownExpired }, { 8, 0, E::Started } }));
	MAHO_TEST_REQUIRE(Context, Fast.Check(8, { C::Start }, { { 3, KDue, E::Committed }, { 4, KDue, E::Ended },
		{ 8, KDue, E::CooldownExpired }, { 8, 0, E::Started } }));
	MAHO_TEST_CHECK(Context, Fast.State == Slow.State && Fast.Balance == Slow.Balance && Fast.Balance == 4);

	FTrial Early{ { 0, 5, 2, 1 }, 2 };
	MAHO_TEST_REQUIRE(Context, Early.Check(1, { C::Start }, { { 1, 0, E::Started }, { 1, 0, E::Committed } }));
	MAHO_TEST_REQUIRE(Context, Early.Check(3, { C::Start }, { { 3, KDue, E::CooldownExpired }, { 3, 0, E::RejectedBusy } }));
	MAHO_TEST_CHECK(Context, Early.State.Phase == P::Active && Early.State.NextWakeStep() == 6 && Early.Balance == 1);
	MAHO_TEST_REQUIRE(Context, Early.Check(7, {}, { { 6, KDue, E::Ended } }));
	MAHO_TEST_CHECK(Context, !Early.State.NextWakeStep());

	FTrial Tie{ { 1, 2, 2, 1 }, 1 };
	MAHO_TEST_REQUIRE(Context, Tie.Check(1, { C::Start }, { { 1, 0, E::Started } }));
	MAHO_TEST_REQUIRE(Context, Tie.Check(4, { C::Start }, { { 2, KDue, E::Committed }, { 4, KDue, E::Ended },
		{ 4, KDue, E::CooldownExpired }, { 4, 0, E::RejectedResource } }));
	MAHO_TEST_CHECK(Context, Tie.Balance == 0 && !Tie.State.NextWakeStep());
}

void CheckCancellation(FContext& Context)
{
	FTrial Trial{ { 2, 4, 3, 7 }, 9 };
	MAHO_TEST_REQUIRE(Context, Trial.Check(1, { C::Start, C::Cancel, C::Cancel, C::Start },
		{ { 1, 0, E::Started }, { 1, 1, E::Cancelled }, { 1, 2, E::RejectedIdle }, { 1, 3, E::Started } }));
	MAHO_TEST_CHECK(Context, Trial.Balance == 9 && Trial.State.NextWakeStep() == 3);
	MAHO_TEST_REQUIRE(Context, Trial.Check(3, { C::Cancel, C::Start }, { { 3, KDue, E::Committed },
		{ 3, 0, E::Cancelled }, { 3, 1, E::RejectedCooldown } }));
	MAHO_TEST_CHECK(Context, Trial.Balance == 2 && Trial.State.Phase == P::Idle && Trial.State.NextWakeStep() == 6);
	MAHO_TEST_REQUIRE(Context, Trial.Check(12, {}, { { 6, KDue, E::CooldownExpired } }));
	MAHO_TEST_CHECK(Context, Trial.Balance == 2 && !Trial.State.NextWakeStep());

	FTrial Interrupted{ { 2, 4, 3, 7 }, 9 };
	MAHO_TEST_REQUIRE(Context, Interrupted.Check(1, { C::Start }, { { 1, 0, E::Started } }));
	Interrupted.Balance = 6;
	MAHO_TEST_REQUIRE(Context, Interrupted.Check(3, {}, { { 3, KDue, E::CommitFailed } }));
	MAHO_TEST_CHECK(Context, Interrupted.State.Phase == P::Idle && !Interrupted.State.NextWakeStep()
		&& Interrupted.Balance == 6);

	FTrial Instant{ { 0, 0, 0, 1 }, 2 };
	MAHO_TEST_REQUIRE(Context, Instant.Check(1, { C::Start, C::Start, C::Start }, { { 1, 0, E::Started },
		{ 1, 0, E::Committed }, { 1, 0, E::Ended }, { 1, 1, E::Started }, { 1, 1, E::Committed },
		{ 1, 1, E::Ended }, { 1, 2, E::RejectedResource } }));
	MAHO_TEST_CHECK(Context, Instant.Balance == 0 && !Instant.State.NextWakeStep());
}

void CheckFailures(FContext& Context)
{
	using Error = ESkillError;
	const C Start[]{ C::Start };
	const C Bad[]{ C::Start, static_cast<C>(255) };
	FSkillExecution State{};
	std::uint64_t Balance = KLast;
	const FSkillRules Instant{ 0, 0, 0, KLast };
	std::array<FSkillEvent, 4> Events{};
	const auto ExpectFailure = [&](Error Expected, FSkillRules Rules, std::uint64_t Step,
		std::span<const C> Commands, std::size_t Capacity)
	{
		const auto Initial = State;
		const auto Funds = Balance;
		const auto Original = Events;
		const auto Result = AdvanceSkill(State, Rules, Balance, Step, Commands, std::span{ Events }.first(Capacity));
		return !Result && Result.Error == Expected && !Result.EventCount
			&& State == Initial && Balance == Funds && Events == Original;
	};
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::Step, Instant, 0, Start, 4));
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::Capacity, Instant, 1, Start, 2));
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::Command, Instant, 1, Bad, 4));
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::Overflow, { 1, 0, 0, 0 }, KLast, Start, 4));
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::Overflow, { 0, 1, 0, 0 }, KLast, Start, 4));
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::Overflow, { 1, 0, 1, 0 }, KLast - 1, Start, 4));
	State = { 5, 5, 0, P::Charging };
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::State, Instant, 6, {}, 4));
	State = { 5, 8, 9, P::Charging };
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::State, Instant, 6, {}, 4));
	State = {};
	const FSkillRules Final{ 1, 0, 0, KLast };
	MAHO_TEST_REQUIRE(Context, AdvanceSkill(State, Final, Balance, KLast - 1, Start, Events));
	MAHO_TEST_CHECK(Context, State.NextWakeStep() == KLast && Balance == KLast);
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::Capacity, Final, KLast, {}, 1));
	MAHO_TEST_REQUIRE(Context, AdvanceSkill(State, Final, Balance, KLast, {}, Events));
	MAHO_TEST_CHECK(Context, Balance == 0 && !State.NextWakeStep() && Events[0].Step == KLast
		&& Events[0].Type == E::Committed && Events[1].Type == E::Ended);
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::Step, Final, KLast, {}, 4));
	MAHO_TEST_CHECK(Context, ExpectFailure(Error::Step, Final, 1, {}, 4));
}

// Equal deadlines settle by logical key. A lower-priority position in that
// order cannot delay an earlier deadline, even when advancing over a long gap.
void CheckSharedResource(FContext& Context, bool bSecondEarlier)
{
	constexpr FEntityGuid Target{ 1, 2 }, Source{ 3, 4 };
	TControlCommands<C> Queue(2, 2, 4);
	const auto Second = Queue.Register({ Target, 2 });
	const auto First = Queue.Register({ Target, 1 });
	const auto B = Queue.Grant(Queue.Bind(Second, Source));
	const auto Old = Queue.Grant(Queue.Bind(First, Source));
	MAHO_TEST_REQUIRE(Context, B && Old && First.Index > Second.Index);
	const auto Before = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, Queue.BeginStep(1) && Queue.Submit(B, 1, 0, C::Start)
		&& Queue.Submit(Old, 1, 0, C::Cancel) && Queue.Prepare() && Queue.Abort());
	MAHO_TEST_REQUIRE(Context, Queue.Revoke(Old.Binding));
	const auto A = Queue.Grant(Queue.Bind(First, Source));
	MAHO_TEST_REQUIRE(Context, A && Queue.BeginStep(1) && Queue.Work().Invalidated == 1);
	MAHO_TEST_CHECK(Context, !Queue.Submit(Old, 1, 1, C::Start));
	MAHO_TEST_REQUIRE(Context, Queue.Submit(A, 1, 2, C::Start) && Queue.Submit(A, 1, 1, C::Cancel)
		&& Queue.Submit(A, 1, 0, C::Start) && Queue.Prepare());
	const auto Rows = Queue.Prepared();
	MAHO_TEST_REQUIRE(Context, Rows.size() == 4);

	const FSkillRules Rules[]{ { 2, 0, 0, 1 }, { bSecondEarlier ? 1u : 2u, 0, 0, 1 } };
	FSkillExecution Skills[2]{};
	std::uint64_t Balance = 1;
	std::array<FSkillEvent, 3> Events{};
	std::size_t Cursor = 0;
	for (std::size_t I = 0; I < 2; ++I)
	{
		std::array<C, 3> Commands{};
		std::size_t Size = 0;
		while (Cursor < Rows.size() && Rows[Cursor].Access.Key.Instance == I + 1)
		{
			MAHO_TEST_REQUIRE(Context, Size < Commands.size());
			Commands[Size++] = Rows[Cursor++].Value;
		}
		const auto Result = AdvanceSkill(Skills[I], Rules[I], Balance, Queue.Authority().Step(),
			std::span{ Commands }.first(Size), Events);
		MAHO_TEST_REQUIRE(Context, Result && Result.EventCount == (I == 0 ? 3u : 1u));
		MAHO_TEST_CHECK(Context, Events[0].Type == E::Started && Skills[I].Phase == P::Charging);
		if (!I) { MAHO_TEST_CHECK(Context, Events[1].Type == E::Cancelled && Events[2].Type == E::Started); }
	}
	MAHO_TEST_REQUIRE(Context, Cursor == Rows.size() && Balance == 1 && Queue.Commit());

	const auto FirstDue = (std::min)(Skills[0].NextWakeStep(), Skills[1].NextWakeStep());
	const auto Winner = bSecondEarlier ? 1u : 0u;
	MAHO_TEST_REQUIRE(Context, FirstDue == (bSecondEarlier ? 2u : 3u));
	for (std::uint64_t Step = FirstDue; Step <= 3; ++Step)
	{
		MAHO_TEST_REQUIRE(Context, Queue.BeginStep(Step) && Queue.Prepare() && Queue.Prepared().empty());
		for (std::size_t I = 0; I < 2; ++I)
		{
			const auto Due = Skills[I].NextWakeStep();
			const auto Result = AdvanceSkill(Skills[I], Rules[I], Balance, Step, {}, Events);
			MAHO_TEST_REQUIRE(Context, Result);
			if (Step != Due) { MAHO_TEST_CHECK(Context, !Result.EventCount); }
			else if (I == Winner)
			{
				MAHO_TEST_CHECK(Context, Result.EventCount == 2 && Events[0].Step == Step
					&& Events[0].Type == E::Committed && Events[1].Type == E::Ended);
			}
			else
			{
				MAHO_TEST_CHECK(Context, Result.EventCount == 1 && Events[0].Step == Step
					&& Events[0].Type == E::CommitFailed && !Skills[I].CooldownUntil);
			}
		}
		MAHO_TEST_REQUIRE(Context, Queue.Commit());
	}
	MAHO_TEST_CHECK(Context, Balance == 0 && !Skills[0].NextWakeStep() && !Skills[1].NextWakeStep());
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount);
}

void CheckSkillExecution(FContext& Context)
{
	for (auto Check : { CheckDeadlines, CheckCancellation, CheckFailures })
	{
		Check(Context);
		if (Context.IsAborted()) { return; }
	}
	CheckSharedResource(Context, false);
	if (!Context.IsAborted()) { CheckSharedResource(Context, true); }
}
} // namespace

MAHO_TEST_CASE("World.SkillExecution", CheckSkillExecution)
