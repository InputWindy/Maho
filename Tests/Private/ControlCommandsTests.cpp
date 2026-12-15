/// @file Typed one-shot commands, producer barriers, structural edits and retry.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/ControlCommands.h>

#include <chrono>
#include <format>
#include <limits>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FQueue = TControlCommands<int>;
using FInput = FQueue::FInput;
using FBatch = std::span<const FInput>;
using EError = EControlCommandError;
constexpr FControlKey KFirst{ { 1, 8 }, 1 }, KSecond{ { 1, 8 }, 2 };
constexpr FEntityGuid KA{ 2, 1 }, KB{ 2, 2 }, KC{ 2, 3 };

void CheckOrder(FContext& Context, bool ReverseRegistration, bool ReverseBatches)
{
	FQueue Q(2, 4, 6);
	const auto X = Q.Register(ReverseRegistration ? KSecond : KFirst, EControlMode::Shared);
	const auto Y = Q.Register(ReverseRegistration ? KFirst : KSecond, EControlMode::Shared);
	const auto First = ReverseRegistration ? Y : X;
	const auto Second = ReverseRegistration ? X : Y;
	const auto Left = Q.Bind(First, ReverseRegistration ? KB : KA);
	const auto Right = Q.Bind(First, ReverseRegistration ? KA : KB);
	const auto A = Q.Grant(ReverseRegistration ? Right : Left);
	const auto B = Q.Grant(ReverseRegistration ? Left : Right);
	const auto C = Q.Grant(Q.Bind(First, KC, 1));
	const auto D = Q.Grant(Q.Bind(Second, KA, 2));
	MAHO_TEST_REQUIRE(Context, A && B && C && D);
	constexpr auto Last = (std::numeric_limits<std::uint64_t>::max)();
	const FInput P[]{ { D, 8, 0, 6 }, { A, 8, Last, 4 }, { A, 8, 0, 2 } };
	const FInput R[]{ { B, 8, 0, 5 }, { A, 8, 2, 3 }, { C, 8, 0, 1 } };
	FBatch Batches[]{ P, R };
	if (ReverseBatches) { std::swap(Batches[0], Batches[1]); }

	MAHO_TEST_REQUIRE(Context, Q.BeginStep(8) && Q.SubmitBatches(Batches));
	MAHO_TEST_CHECK(Context, Q.Prepared().empty() && !Q.IsPrepared() && !Q.Commit());
	MAHO_TEST_REQUIRE(Context, Q.Prepare() && Q.IsPrepared());
	MAHO_TEST_CHECK(Context, !Q.Prepare() && !Q.BeginStep(9) && !Q.Revoke(Left));
	MAHO_TEST_CHECK(Context, !Q.Submit(A, 8, 4, 7) && Q.LastError() == EError::Phase);
	const auto Rows = Q.Prepared();
	MAHO_TEST_REQUIRE(Context, Rows.size() == 6);
	for (int I = 0; I < 6; ++I)
	{
		const auto& Row = Rows[static_cast<std::size_t>(I)];
		MAHO_TEST_CHECK(Context, Row.Value == I + 1);
		MAHO_TEST_CHECK(Context, Row.Access.Endpoint == (I == 5 ? Second : First));
	}
	MAHO_TEST_CHECK(Context, Rows[3].Sequence == Last && Rows[3].Access.Grant == A);
	MAHO_TEST_REQUIRE(Context, Q.Commit() && Q.Pending() == 0 && Q.Prepared().empty());
	MAHO_TEST_CHECK(Context, !Q.Commit() && !Q.Abort() && !Q.BeginStep(8));
	MAHO_TEST_REQUIRE(Context, Q.BeginStep(9) && Q.Prepare());
	MAHO_TEST_CHECK(Context, Q.Prepared().empty() && Q.Commit());
}

void CheckAdmission(FContext& Context)
{
	FQueue Q(1, 1, 4), Foreign(1, 1, 1);
	const auto G = Q.Grant(Q.Bind(Q.Register(KFirst), KA));
	const auto Other = Foreign.Grant(Foreign.Bind(Foreign.Register(KFirst), KA));
	MAHO_TEST_REQUIRE(Context, G && Other);
	MAHO_TEST_CHECK(Context, !Q.Submit(G, 1, 0, 5) && Q.LastError() == EError::Phase);
	MAHO_TEST_REQUIRE(Context, Q.BeginStep(1) && Q.Submit(G, 1, 0, 5));
	MAHO_TEST_CHECK(Context, !Q.Submit(G, 2, 0, 2) && Q.LastError() == EError::Step);
	MAHO_TEST_CHECK(Context, !Q.Submit(G, 1, 0, 6) && Q.LastError() == EError::Duplicate);
	const FInput P[]{ { G, 1, 1, 5 }, { G, 1, 2, 8 } };
	const FInput R[]{ { G, 1, 2, 9 } };
	const FInput S[]{ { Other, 1, 3, 9 } };
	const FBatch Ambiguous[]{ P, R }, Invalid[]{ P, S }, Overflow[]{ P, P };
	MAHO_TEST_CHECK(Context, !Q.SubmitBatches(Ambiguous) && Q.LastError() == EError::Duplicate);
	MAHO_TEST_CHECK(Context, !Q.SubmitBatches(Invalid) && Q.LastError() == EError::Unauthorized);
	MAHO_TEST_CHECK(Context, !Q.SubmitBatches(Overflow) && Q.LastError() == EError::Capacity);
	MAHO_TEST_CHECK(Context, Q.Pending() == 1 && !Q.Submit(G, 1, 0, 1));
	MAHO_TEST_REQUIRE(Context, Q.Submit(P) && Q.Submit(G, 1, 3, 0));
	MAHO_TEST_CHECK(Context, !Q.Submit(G, 1, 4, 4) && Q.LastError() == EError::Capacity);
	MAHO_TEST_REQUIRE(Context, Q.Prepare() && Q.Prepared().size() == 4);
	MAHO_TEST_CHECK(Context, Q.Prepared()[0].Value == 5 && Q.Prepared()[1].Value == 5);
	MAHO_TEST_CHECK(Context, Q.Prepared()[2].Value == 8 && Q.Prepared()[3].Value == 0);
	MAHO_TEST_REQUIRE(Context, Q.Commit() && Q.BeginStep(2));
	MAHO_TEST_CHECK(Context, !Q.Submit(G, 1, 4, 4) && Q.LastError() == EError::Step);
	MAHO_TEST_REQUIRE(Context, Q.Submit(G, 2, 0, 6) && Q.Prepare() && Q.Commit());

	FQueue Empty(1, 1, 0);
	const auto Token = Empty.Grant(Empty.Bind(Empty.Register(KFirst), KA));
	MAHO_TEST_REQUIRE(Context, Token && Empty.BeginStep(1) && Empty.Submit({}));
	MAHO_TEST_CHECK(Context, !Empty.Submit(Token, 1, 0, 0) && Empty.LastError() == EError::Capacity);
	MAHO_TEST_REQUIRE(Context, Empty.Prepare() && Empty.Commit());
}

void CheckRetry(FContext& Context)
{
	FQueue Q(2, 3, 2);
	const auto E = Q.Register(KFirst);
	const auto F = Q.Register(KSecond);
	const auto Player = Q.Bind(E, KA);
	const auto A = Q.Grant(Player);
	const auto B = Q.Grant(Q.Bind(F, KB));
	MAHO_TEST_REQUIRE(Context, Q.BeginStep(4) && Q.Submit(A, 4, 1, 11) && Q.Submit(B, 4, 1, 22));
	MAHO_TEST_REQUIRE(Context, Q.Abort() && !Q.BeginStep(5) && Q.BeginStep(4));
	MAHO_TEST_CHECK(Context, Q.Pending() == 2 && Q.Work().Rechecked == 2);
	MAHO_TEST_REQUIRE(Context, Q.Prepare() && Q.Prepared().size() == 2 && Q.Abort());
	MAHO_TEST_CHECK(Context, Q.Prepared().empty() && !Q.IsPrepared() && !Q.Authority().Frozen());
	const auto Takeover = Q.Bind(E, KC, 1);
	MAHO_TEST_REQUIRE(Context, Takeover && !Q.Grant(Player) && Q.Revoke(Takeover));
	const auto Fresh = Q.Grant(Player);
	MAHO_TEST_REQUIRE(Context, Fresh && Fresh != A && Q.BeginStep(4));
	MAHO_TEST_CHECK(Context, Q.Work().Invalidated == 1 && Q.Pending() == 1);
	MAHO_TEST_CHECK(Context, !Q.Submit(A, 4, 1, 11) && Q.LastError() == EError::Unauthorized);
	MAHO_TEST_CHECK(Context, !Q.Submit(B, 4, 1, 77) && Q.LastError() == EError::Duplicate);
	MAHO_TEST_REQUIRE(Context, Q.Submit(Fresh, 4, 1, 33) && Q.Prepare() && Q.Prepared().size() == 2);
	MAHO_TEST_CHECK(Context, Q.Prepared()[0].Value == 33 && Q.Prepared()[1].Value == 22);
	MAHO_TEST_REQUIRE(Context, Q.Abort() && Q.Unregister(F));
	const auto Replacement = Q.Register(KSecond);
	MAHO_TEST_REQUIRE(Context, Replacement.Index == F.Index && Replacement != F);
	const auto NewB = Q.Grant(Q.Bind(Replacement, KB, 0, 5));
	MAHO_TEST_REQUIRE(Context, NewB && Q.BeginStep(4) && Q.Pending() == 1);
	MAHO_TEST_CHECK(Context, !Q.Submit(B, 4, 1, 22));
	MAHO_TEST_REQUIRE(Context, Q.Submit(NewB, 4, 1, 44) && Q.Prepare() && Q.Prepared().size() == 2);
	MAHO_TEST_CHECK(Context, Q.Prepared()[0].Value == 33 && Q.Prepared()[1].Value == 44);
	MAHO_TEST_REQUIRE(Context, Q.Commit() && Q.BeginStep(5));
	MAHO_TEST_CHECK(Context, !Q.Submit(NewB, 5, 0, 1) && Q.LastError() == EError::Unauthorized);
	MAHO_TEST_REQUIRE(Context, Q.Prepare() && Q.Prepared().empty() && Q.Commit());

	MAHO_TEST_REQUIRE(Context, Q.BeginStep(6) && Q.Submit(Fresh, 6, 0, 55) && Q.Abort());
	MAHO_TEST_REQUIRE(Context, Q.Revoke(Player) && Q.BeginStep(6));
	MAHO_TEST_CHECK(Context, Q.Pending() == 0 && Q.Work().Invalidated == 1);
	MAHO_TEST_REQUIRE(Context, Q.Prepare() && Q.Prepared().empty() && Q.Commit());
}

void CheckWork(FContext& Context)
{
	constexpr std::uint32_t Count = 100000;
	FQueue Q(Count, Count, Count);
	const auto Bytes = Q.ResidentBytes();
	std::vector<FControlGrant> Tokens(Count);
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		Tokens[I] = Q.Grant(Q.Bind(Q.Register({ { 1, I }, 1 }), KA));
		MAHO_TEST_REQUIRE(Context, Tokens[I]);
	}
	MAHO_TEST_REQUIRE(Context, Q.BeginStep(1) && Q.Prepare() && Q.Commit());
	std::uint64_t Step = 1;
	for (const auto Active : { 10u, Count, 0u })
	{
		++Step;
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = std::chrono::steady_clock::now();
		MAHO_TEST_REQUIRE(Context, Q.BeginStep(Step));
		for (auto I = Active; I > 0; --I)
		{
			MAHO_TEST_REQUIRE(Context, Q.Submit(Tokens[I - 1], Step, 0, static_cast<int>(I)));
		}
		MAHO_TEST_REQUIRE(Context, Q.Prepare());
		const auto End = std::chrono::steady_clock::now();
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Q.Prepared().size() == Active);
		for (std::uint32_t I = 0; I < Active; ++I)
		{
			MAHO_TEST_CHECK(Context, Q.Prepared()[I].Value == static_cast<int>(I + 1));
		}
		MAHO_TEST_CHECK(Context, Q.Work().Rechecked == Active && Q.Work().Invalidated == 0);
		MAHO_TEST_CHECK(Context, Active || (!Q.Work().Probes && !Q.Work().Comparisons));
		MAHO_TEST_CHECK(Context, Before.TotalAllocCount == After.TotalAllocCount);
		MAHO_TEST_CHECK(Context, Before.TotalFreeCount == After.TotalFreeCount && Q.ResidentBytes() == Bytes);
		Context.Report(std::format("commands={} probes={} comparisons={} payload_bytes={} begin_to_prepare_us={:.2f}",
			Active, Q.Work().Probes, Q.Work().Comparisons, Bytes, std::chrono::duration<double, std::micro>(End - Start).count()));
		MAHO_TEST_REQUIRE(Context, Q.Commit());
	}
}

void CheckControlCommands(FContext& Context)
{
	for (bool BindReverse : { false, true })
	{
		for (bool SubmitReverse : { false, true }) { CheckOrder(Context, BindReverse, SubmitReverse); }
	}
	CheckAdmission(Context);
	CheckRetry(Context);
	CheckWork(Context);
}
} // namespace

MAHO_TEST_CASE("World.ControlCommands", CheckControlCommands)
