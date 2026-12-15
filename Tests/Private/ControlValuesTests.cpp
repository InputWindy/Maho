/// @file CPU-only typed control values, temporal validity and sparse work.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/ControlValues.h>

#include <array>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using EState = EControlValueState;
using FHeld = TControlValues<int>;
using FInterval = TControlValues<int, EControlLifetime::Interval>;
constexpr FControlKey KTargetKey{ { 1, 2 }, 7 };
constexpr FEntityGuid First{ 0, 1 }, Second{ 0, 2 };

int Digits(std::span<const TControlContribution<int>> Rows) noexcept
{
	int Result = 0;
	for (const auto& Row : Rows) { Result = Result * 10 + Row.Value; }
	return Result;
}

bool Has(const auto& Values, FControlEndpoint Target, int Expected)
{
	const int* Current = Values.Read(Target);
	return Values.State(Target) == EState::Value && Current && *Current == Expected;
}

void CheckHolding(Test::FCaseContext& Context)
{
	FHeld Values(2, 2, 1);
	MAHO_TEST_CHECK(Context, !Values.Register(KTargetKey, EControlMode::Shared));
	const auto Target = Values.Register(KTargetKey);
	const auto Other = Values.Register({ KTargetKey.Target, 8 });
	const auto Binding = Values.Bind(Target, First);
	const auto A = Values.Grant(Binding);
	const auto B = Values.Grant(Values.Bind(Other, First));
	MAHO_TEST_REQUIRE(Context, A && B && !Values.Submit(A, 1, 0, 7));
	MAHO_TEST_CHECK(Context, !Values.Prepare() && !Values.Abort() && !Values.Commit());
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(1) && !Values.BeginStep(1));
	MAHO_TEST_CHECK(Context, !Values.Revoke(Binding) && !Values.Unregister(Target));
	MAHO_TEST_CHECK(Context, !Values.Submit(A, 2, 0, 8) && !Values.Submit(A, 0, 0, 8));
	MAHO_TEST_REQUIRE(Context, Values.Submit(A, 1, 0, 9));
	MAHO_TEST_CHECK(Context, !Values.Submit(B, 1, 1, 8) && !Values.Withdraw(A, 1, 0));
	MAHO_TEST_REQUIRE(Context, Values.Submit(A, 1, 2, 0) && !Values.Submit(A, 1, 1, 8));
	MAHO_TEST_CHECK(Context, !Values.Commit() && !Values.Read(Target) && Values.Changed().empty());
	MAHO_TEST_REQUIRE(Context, Values.Prepare() && Values.IsPrepared() && !Values.Prepare());
	MAHO_TEST_CHECK(Context, Has(Values, Target, 0) && Values.State(Other) == EState::Missing);
	MAHO_TEST_CHECK(Context, Values.Stats().Samples == 1 && !Values.Submit(A, 1, 3, 8));
	MAHO_TEST_REQUIRE(Context, Values.Abort() && !Values.IsPrepared() && !Values.BeginStep(2));
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(1) && !Values.Submit(A, 1, 2, 4) && Values.Prepare());
	MAHO_TEST_REQUIRE(Context, Has(Values, Target, 0) && Values.Commit() && !Values.Read(Target));
	MAHO_TEST_REQUIRE(Context, !Values.BeginStep(1) && Values.BeginStep(2) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Values.Changed().empty() && Has(Values, Target, 0));
	MAHO_TEST_REQUIRE(Context, Values.Commit() && Values.BeginStep(3));
	MAHO_TEST_CHECK(Context, !Values.Submit(A, 2, 4, 7));
	MAHO_TEST_REQUIRE(Context, Values.Withdraw(A, 3, 0) && Values.Prepare());
	MAHO_TEST_CHECK(Context, !Values.Read(Target) && Values.State(Target) == EState::Withdrawn);
	MAHO_TEST_REQUIRE(Context, Values.Commit() && Values.BeginStep(4) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Values.State(Target) == EState::Withdrawn && Values.Changed().empty());
	MAHO_TEST_REQUIRE(Context, Values.Commit());
}

void CheckOwnership(Test::FCaseContext& Context)
{
	FHeld Values(1, 2, 1), Foreign(1, 1, 1);
	const auto Target = Values.Register(KTargetKey);
	const auto Other = Foreign.Register(KTargetKey);
	const auto WrongTable = Foreign.Grant(Foreign.Bind(Other, First));
	const auto Binding = Values.Bind(Target, First);
	const auto Old = Values.Grant(Binding);
	MAHO_TEST_REQUIRE(Context, WrongTable && Old && Values.BeginStep(1));
	MAHO_TEST_CHECK(Context, !Values.Submit(WrongTable, 1, 0, 9));
	MAHO_TEST_REQUIRE(Context, Values.Submit(Old, 1, 0, 5) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Has(Values, Target, 5) && !Values.Read(Other));
	MAHO_TEST_REQUIRE(Context, Values.Commit());
	const auto Override = Values.Grant(Values.Bind(Target, Second, 3, 3));
	MAHO_TEST_REQUIRE(Context, Override && Values.BeginStep(2) && !Values.Submit(Old, 2, 0, 7));
	MAHO_TEST_REQUIRE(Context, Values.Submit(Override, 2, 0, 8) && Values.Prepare());
	MAHO_TEST_REQUIRE(Context, Has(Values, Target, 8) && Values.Commit() && Values.BeginStep(3));
	const auto New = Values.Grant(Binding);
	MAHO_TEST_CHECK(Context, New && New != Old && !Values.Submit(Old, 3, 0, 5) && !Values.Submit(Override, 3, 0, 8));
	MAHO_TEST_REQUIRE(Context, Values.Prepare() && Values.State(Target) == EState::Missing && Values.Commit());
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(4) && Values.Submit(New, 4, 0, 3) && Values.Prepare());
	MAHO_TEST_REQUIRE(Context, Values.Abort() && Values.Unregister(Target));
	const auto Replacement = Values.Register(KTargetKey);
	const auto C = Values.Grant(Values.Bind(Replacement, First));
	MAHO_TEST_REQUIRE(Context, Replacement.Index == Target.Index && Replacement != Target && C && Values.BeginStep(4));
	MAHO_TEST_CHECK(Context, !Values.Submit(New, 4, 1, 7));
	MAHO_TEST_REQUIRE(Context, Values.Submit(C, 4, 0, 4) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Has(Values, Replacement, 4) && !Values.Read(Target) && Values.Changed().size() == 1);
	MAHO_TEST_REQUIRE(Context, Values.Commit() && Values.Unregister(Replacement));
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(5) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Values.Changed().size() == 1 && !Values.Authority().Endpoint(Values.Changed()[0]));
	MAHO_TEST_REQUIRE(Context, Values.Commit());
}

void CheckShared(Test::FCaseContext& Context, bool bReverse)
{
	FHeld Values(1, 2, 2, Digits);
	const auto Target = Values.Register(KTargetKey, EControlMode::Shared);
	const auto X = Values.Bind(Target, bReverse ? Second : First, bReverse ? 1 : 0);
	const auto Y = Values.Bind(Target, bReverse ? First : Second, bReverse ? 0 : 1);
	const auto A = Values.Grant(bReverse ? Y : X);
	const auto B = Values.Grant(bReverse ? X : Y);
	MAHO_TEST_REQUIRE(Context, A && B && Values.BeginStep(1));
	MAHO_TEST_REQUIRE(Context, Values.Submit(Values.Grant(X), 1, 0, bReverse ? 2 : 1));
	MAHO_TEST_REQUIRE(Context, Values.Submit(Values.Grant(Y), 1, 0, bReverse ? 1 : 2) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Has(Values, Target, 12) && Values.Stats().Compositions == 1);
	MAHO_TEST_REQUIRE(Context, Values.Commit() && Values.BeginStep(2) && Values.Withdraw(B, 2, 0) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Has(Values, Target, 1) && Values.Stats().Compositions == 0);
	MAHO_TEST_REQUIRE(Context, Values.Commit() && Values.Revoke(A.Binding) && Values.BeginStep(3) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Values.State(Target) == EState::Withdrawn);
	MAHO_TEST_REQUIRE(Context, Values.Commit());
}

// The table supports sharing even while individual endpoints have a single
// writer. Retry can preserve one endpoint and invalidate a different one.
void CheckDirectRetry(Test::FCaseContext& Context)
{
	FHeld Values(2, 3, 2, Digits);
	const auto Target = Values.Register(KTargetKey);
	const auto Shared = Values.Register({ KTargetKey.Target, 8 }, EControlMode::Shared);
	const auto A = Values.Grant(Values.Bind(Target, First));
	const auto B = Values.Grant(Values.Bind(Shared, First));
	MAHO_TEST_REQUIRE(Context, A && B && Values.BeginStep(1));
	MAHO_TEST_REQUIRE(Context, Values.Submit(A, 1, 1, 9) && Values.Withdraw(A, 1, 2)
		&& Values.Submit(B, 1, 0, 4) && !Values.Submit(A, 1, 2, 8));
	MAHO_TEST_REQUIRE(Context, Values.Abort() && Values.BeginStep(1) && !Values.Submit(A, 1, 1, 6)
		&& Values.State(Target) == EState::Missing && Values.Prepare());
	MAHO_TEST_CHECK(Context, Values.State(Target) == EState::Withdrawn && Has(Values, Shared, 4)
		&& Values.Stats().Samples == 2 && Values.Stats().Bindings == 2 && Values.Stats().Contributions == 1);
	MAHO_TEST_REQUIRE(Context, Values.Abort() && Values.BeginStep(1) && Values.Submit(A, 1, 3, 5)
		&& Values.Prepare() && Has(Values, Target, 5) && Values.Abort());

	// Change authority and return it before the same step retries. The old
	// result must disappear even though the binding itself still exists.
	const auto Override = Values.Bind(Target, Second, 2);
	MAHO_TEST_REQUIRE(Context, Override && Values.Revoke(Override));
	const auto Restored = Values.Grant(A.Binding);
	MAHO_TEST_REQUIRE(Context, Restored && Restored != A && Values.BeginStep(1) && !Values.Submit(A, 1, 4, 7)
		&& Values.Prepare() && Values.State(Target) == EState::Missing && Has(Values, Shared, 4));
	MAHO_TEST_CHECK(Context, Values.Stats().Samples == 1 && Values.Stats().Contributions == 1);
	MAHO_TEST_REQUIRE(Context, Values.Abort() && Values.BeginStep(1) && Values.Submit(Restored, 1, 0, 6)
		&& Values.Prepare() && Values.Abort() && Values.Unregister(Target));

	const auto Reused = Values.Register(KTargetKey, EControlMode::Shared);
	const auto C = Values.Grant(Values.Bind(Reused, First, 0, 3));
	MAHO_TEST_REQUIRE(Context, C && C.Binding.Index == A.Binding.Index && Values.BeginStep(1)
		&& Values.Prepare() && Values.State(Reused) == EState::Missing && Has(Values, Shared, 4) && Values.Commit());
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(2) && Values.Submit(C, 2, 0, 8)
		&& Values.Prepare() && Has(Values, Reused, 8) && Values.Commit());
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(3) && !Values.Submit(C, 3, 0, 9) && Values.Prepare()
		&& Values.Changed().size() == 1 && Values.State(Reused) == EState::Missing && Has(Values, Shared, 4));
	MAHO_TEST_CHECK(Context, Values.Stats().Samples == 0 && Values.Stats().Bindings == 0 && Values.Commit());
}

void CheckInterval(Test::FCaseContext& Context)
{
	FInterval Values(1, 2, 4, Digits);
	const auto Target = Values.Register(KTargetKey, EControlMode::Shared);
	const auto B = Values.Grant(Values.Bind(Target, Second));
	const auto A = Values.Grant(Values.Bind(Target, First));
	MAHO_TEST_REQUIRE(Context, A && B && Values.BeginStep(1));
	MAHO_TEST_REQUIRE(Context, Values.Submit(B, 1, 2, 4) && Values.Submit(A, 1, 1, 2));
	MAHO_TEST_CHECK(Context, !Values.Submit(B, 1, 2, 9));
	MAHO_TEST_REQUIRE(Context, Values.Submit(A, 1, 0, 1) && Values.Submit(B, 1, 0, 3));
	MAHO_TEST_CHECK(Context, !Values.Submit(B, 1, 3, 5));
	MAHO_TEST_REQUIRE(Context, Values.Prepare() && Has(Values, Target, 1234) && Values.Abort());
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(1) && Values.Prepare() && Has(Values, Target, 1234));
	MAHO_TEST_REQUIRE(Context, Values.Abort() && Values.Revoke(B.Binding));
	const auto New = Values.Grant(Values.Bind(Target, Second));
	MAHO_TEST_REQUIRE(Context, New && New != B && Values.BeginStep(1));
	MAHO_TEST_CHECK(Context, !Values.Submit(B, 1, 2, 0) && !Values.Submit(A, 1, 1, 0));
	MAHO_TEST_REQUIRE(Context, Values.Submit(New, 1, 2, 6) && Values.Abort() && Values.BeginStep(1));
	MAHO_TEST_REQUIRE(Context, Values.Submit(New, 1, 0, 5) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Has(Values, Target, 1256) && Values.Stats().Contributions == 4);
	MAHO_TEST_REQUIRE(Context, Values.Commit() && Values.BeginStep(2) && Values.Prepare());
	MAHO_TEST_CHECK(Context, !Values.Read(Target) && Values.Changed().empty() && Values.Stats().Bindings == 0);
	MAHO_TEST_REQUIRE(Context, Values.Commit() && Values.BeginStep(3));
	MAHO_TEST_REQUIRE(Context, Values.Submit(A, 3, 0, 0) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Has(Values, Target, 0) && Values.Stats().Compositions == 0);
	MAHO_TEST_REQUIRE(Context, Values.Commit());

	MAHO_TEST_REQUIRE(Context, Values.Revoke(New.Binding) && Values.BeginStep(4));
	MAHO_TEST_REQUIRE(Context, Values.Submit(A, 4, 0, 7) && Values.Prepare());
	MAHO_TEST_REQUIRE(Context, Has(Values, Target, 7) && Values.Stats().Compositions == 0 && Values.Commit());
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(5) && Values.Submit(A, 5, 2, 7) && Values.Submit(A, 5, 1, 8));
	MAHO_TEST_REQUIRE(Context, Values.Prepare() && Has(Values, Target, 87) && Values.Commit());

	FInterval Empty(1, 1, 0, Digits);
	const auto Endpoint = Empty.Register(KTargetKey);
	const auto NoSpace = Empty.Grant(Empty.Bind(Endpoint, First));
	MAHO_TEST_REQUIRE(Context, NoSpace && Empty.BeginStep(1) && !Empty.Submit(NoSpace, 1, 0, 0));
	MAHO_TEST_REQUIRE(Context, Empty.Prepare() && !Empty.Read(Endpoint) && Empty.Commit());
}

// A function pointer can still reach its table through external state.
struct FReentry
{
	inline static FHeld* Table{};
	inline static FControlGrant Token{};
	inline static bool bRejected{};
	static int Combine(std::span<const TControlContribution<int>> Rows) noexcept
	{
		bRejected = !Table->BeginStep(1) && !Table->Submit(Token, 1, 3, 9) && !Table->Withdraw(Token, 1, 4)
			&& !Table->Prepare() && !Table->Commit() && !Table->Abort() && !Table->IsPrepared();
		return Digits(Rows);
	}
};

void CheckReentry(Test::FCaseContext& Context)
{
	FHeld Values(1, 2, 2, FReentry::Combine);
	const auto Target = Values.Register(KTargetKey, EControlMode::Shared);
	const auto A = Values.Grant(Values.Bind(Target, First));
	const auto B = Values.Grant(Values.Bind(Target, Second));
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(1) && Values.Submit(A, 1, 0, 2) && Values.Submit(B, 1, 0, 3));
	FReentry::Table = &Values;
	FReentry::Token = A;
	const bool bPrepared = Values.Prepare();
	FReentry::Table = nullptr;
	MAHO_TEST_CHECK(Context, bPrepared && FReentry::bRejected && Has(Values, Target, 23));
	MAHO_TEST_REQUIRE(Context, Values.Commit());
}

void CheckSparse(Test::FCaseContext& Context)
{
	struct FPair { int X{}, Y{}; };
	constexpr std::uint32_t Count = 256;
	TControlValues<FPair> Values(Count, Count, 1);
	std::array<FControlEndpoint, Count> Targets{};
	std::array<FControlGrant, Count> Tokens{};
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		Targets[I] = Values.Register({ KTargetKey.Target, I });
		Tokens[I] = Values.Grant(Values.Bind(Targets[I], First));
		MAHO_TEST_REQUIRE(Context, Tokens[I]);
	}
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(1) && Values.Prepare() && Values.Commit());
	const auto Bytes = Values.ResidentBytes();
	const auto Start = FMemory::CaptureSnapshot();
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		const auto Step = I + 2;
		const auto Index = Count - 1 - I;
		MAHO_TEST_REQUIRE(Context, Values.BeginStep(Step) && Values.Submit(Tokens[Index], Step, 0, { 1, 2 }));
		MAHO_TEST_REQUIRE(Context, Values.Prepare() && Values.Changed().size() == 1);
		const auto* Pair = Values.Read(Targets[Index]);
		MAHO_TEST_CHECK(Context, Pair && Pair->X == 1 && Pair->Y == 2 && Values.Changed()[0] == Targets[Index].Index);
		const auto Stats = Values.Stats();
		MAHO_TEST_CHECK(Context, Stats.Samples == 1 && Stats.Endpoints == 1 && Stats.Bindings == 1
			&& Stats.Contributions == 1 && Stats.Compositions == 0);
		MAHO_TEST_REQUIRE(Context, Values.Commit());
	}
	MAHO_TEST_REQUIRE(Context, Values.BeginStep(Count + 2) && Values.Prepare());
	MAHO_TEST_CHECK(Context, Values.Changed().empty() && Values.Stats().Bindings == 0);
	for (auto Target : Targets) { MAHO_TEST_CHECK(Context, Values.Read(Target)); }
	MAHO_TEST_REQUIRE(Context, Values.Commit());
	const auto End = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, Values.ResidentBytes() == Bytes && Bytes > Values.Authority().ResidentBytes());
	MAHO_TEST_CHECK(Context, Start.TotalAllocCount == End.TotalAllocCount && Start.TotalCurrentBytes == End.TotalCurrentBytes);
}

void CheckValues(Test::FCaseContext& Context)
{
	for (auto Check : { CheckHolding, CheckOwnership, CheckInterval, CheckReentry, CheckSparse, CheckDirectRetry })
	{
		Check(Context);
		if (Context.IsAborted()) { return; }
	}
	CheckShared(Context, false);
	if (!Context.IsAborted()) { CheckShared(Context, true); }
}
} // namespace

MAHO_TEST_CASE("World.ControlValues", CheckValues)
