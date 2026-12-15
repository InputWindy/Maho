/// @file CPU-only lifetime, source ordering and sparse expiry contracts.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/ControlAuthority.h>

#include <array>
#include <optional>
#include <type_traits>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;

static_assert(!std::is_copy_constructible_v<FControlAuthority> && !std::is_move_constructible_v<FControlAuthority>);
constexpr FControlKey Key{ { 1, 2 }, 0 };
constexpr FControlKey Other{ Key.Target, 1 };
constexpr FEntityGuid A{ 1, 7 }, B{ 2, 1 }, C{ 1, 8 };

void CheckIdentity(Test::FCaseContext& Context)
{
	FControlAuthority Empty(0, 0);
	MAHO_TEST_CHECK(Context, !Empty.Register(Key) && !Empty.Bind({}, A) && !Empty.Grant({}));
	std::optional<FControlAuthority> Table(std::in_place, 2, 2);
	FControlAuthority Foreign(2, 2);
	MAHO_TEST_CHECK(Context, !Table->Register({}) && !Table->Register(Key, static_cast<EControlMode>(9)));
	const auto First = Table->Register(Key);
	MAHO_TEST_REQUIRE(Context, First && !Table->Register(Key));
	const auto Second = Table->Register(Other);
	MAHO_TEST_REQUIRE(Context, Second && !Table->Register({ A, 0 }) && Table->Stats().Endpoints == 2);
	const auto FirstSource = Table->Bind(First, A);
	const auto Old = Table->Grant(FirstSource);
	const auto OtherSource = Table->Bind(Second, A);
	MAHO_TEST_REQUIRE(Context, Old && OtherSource && !Table->Bind(Second, C));
	const auto Elsewhere = Foreign.Register(Key);
	const auto ForeignSource = Foreign.Bind(Elsewhere, A);
	FControlAccess Out;
	MAHO_TEST_CHECK(Context, First.Index == Elsewhere.Index && First.Generation == Elsewhere.Generation
		&& First.Owner != Elsewhere.Owner && !Table->Unregister(Elsewhere) && !Table->Bind(Elsewhere, C)
		&& !Table->Revoke(ForeignSource) && !Table->Grant(ForeignSource) && !Foreign.Resolve(Old, Out));
	MAHO_TEST_REQUIRE(Context, Table->BeginStep(1) && Table->Commit() && Table->Changed().empty());
	MAHO_TEST_REQUIRE(Context, Table->Unregister(First));
	MAHO_TEST_CHECK(Context, Table->Changed().size() == 1 && Table->Changed()[0] == First.Index
		&& !Table->Endpoint(First.Index) && !Table->Revoke(FirstSource) && !Table->Resolve(Old, Out));
	const auto Reused = Table->Register(Key);
	const auto Fresh = Table->Bind(Reused, A);
	MAHO_TEST_CHECK(Context, Table->Changed().size() == 1 && Table->Endpoint(First.Index) == Reused
		&& Reused != First && Fresh.Index == FirstSource.Index && Fresh.Generation != FirstSource.Generation
		&& !Table->Unregister(First) && !Table->Revoke(FirstSource) && !Table->Resolve(Old, Out)
		&& Table->Grant(Fresh) && Table->Grant(OtherSource));
	Table.emplace(2, 2);
	const auto Replacement = Table->Register(Key);
	MAHO_TEST_REQUIRE(Context, Table->Bind(Replacement, A));
	MAHO_TEST_CHECK(Context, Replacement.Index == First.Index && Replacement.Generation == First.Generation
		&& Replacement.Owner != First.Owner && !Table->Resolve(Old, Out) && !Table->Revoke(FirstSource));
}

void CheckOrder(Test::FCaseContext& Context, bool Reverse, EControlMode Mode)
{
	FControlAuthority Table(2, 4);
	const auto H = Table.Register(Key, Mode);
	const auto X = Table.Bind(H, Reverse ? B : A, -1);
	const auto Y = Table.Bind(H, Reverse ? A : B, -1);
	const auto Favored = Reverse ? Y : X;
	const auto Blocked = Reverse ? X : Y;
	const bool Shared = Mode == EControlMode::Shared;
	MAHO_TEST_REQUIRE(Context, H && Table.Mode(H) == Mode && X && Y && Table.Grant(Favored));
	MAHO_TEST_CHECK(Context, !Table.Bind(H, B, 2) && !Table.Bind(H, {}) && Table.Grant(Blocked).IsValid() == Shared);
	const auto Original = Table.Grant(Favored);
	const auto High = Table.Bind(H, C, 1, 5);
	const auto Winner = Table.Grant(High);
	FControlAccess Out;
	MAHO_TEST_REQUIRE(Context, Winner && Table.Resolve(Winner, Out));
	MAHO_TEST_CHECK(Context, Out.Endpoint == H && Out.Key == Key && Out.Priority == 1 && Out.Source == C
		&& Out.Grant == Winner && Table.Key(H) == Key && Table.Resolve(Original, Out) == Shared);
	MAHO_TEST_CHECK(Context, Table.TrySingle(H, Out) == !Shared && (Shared || Out.Grant == Winner));
	constexpr std::array Order{ C, A, B };
	auto Visit = [&]
	{
		std::size_t Count = 0;
		Table.ForEach(H, [&](const FControlAccess& Access)
		{
			MAHO_TEST_CHECK(Context, Count < Order.size() && Access.Source == Order[Count]);
			MAHO_TEST_CHECK(Context, Table.Resolve(Access.Grant, Out) && Out.Source == Access.Source);
			MAHO_TEST_CHECK(Context, !Table.Unregister(H) && !Table.Revoke(High) && !Table.Register(Other)
				&& !Table.BeginStep(2) && !Table.Commit() && !Table.Abort());
			++Count;
		});
		MAHO_TEST_CHECK(Context, Count == (Shared ? 3u : 1u));
	};
	Visit();
	MAHO_TEST_CHECK(Context, !Table.Commit() && !Table.Abort() && !Table.BeginStep(0));
	MAHO_TEST_REQUIRE(Context, Table.BeginStep(4) && Table.Frozen() && Table.Stats().Expired == 0);
	Visit();
	MAHO_TEST_CHECK(Context, !Table.Register(Other) && !Table.Bind(H, { 2, 9 }) && !Table.Unregister(H)
		&& !Table.Revoke(High) && !Table.BeginStep(5) && Table.Resolve(Winner, Out));
	MAHO_TEST_REQUIRE(Context, Table.Commit() && !Table.BeginStep(4) && Table.BeginStep(5));
	MAHO_TEST_CHECK(Context, Table.Stats().Expired == 1 && !Table.Resolve(Winner, Out) && Table.Changed().size() == 1);
	const auto Returned = Table.Grant(Favored);
	MAHO_TEST_CHECK(Context, Returned && (Original == Returned) == Shared && Table.Resolve(Original, Out) == Shared);
	MAHO_TEST_REQUIRE(Context, Table.Abort() && !Table.Frozen() && Table.Step() == 5 && !Table.BeginStep(4));
	MAHO_TEST_CHECK(Context, !Table.Bind(H, C, 1, 5) && !Table.Revoke(High) && Table.Changed().size() == 1);
	MAHO_TEST_REQUIRE(Context, Table.BeginStep(5) && Table.Stats().Expired == 0 && Table.Grant(Favored) == Returned);
	MAHO_TEST_REQUIRE(Context, Table.Commit() && Table.Changed().empty() && Table.Revoke(Blocked));
	MAHO_TEST_CHECK(Context, Table.TrySingle(H, Out) && Out.Grant == Returned && Table.Changed().size() == (Shared ? 1u : 0u));
	MAHO_TEST_REQUIRE(Context, Table.Revoke(Favored));
	MAHO_TEST_CHECK(Context, !Table.Resolve(Returned, Out) && !Table.TrySingle(H, Out) && Table.Changed().size() == 1);
}

void CheckExpiry(Test::FCaseContext& Context)
{
	// Repeated arbitrary heap cancellations, insertions, ties and jumps.
	constexpr std::uint32_t Count = 256;
	FControlAuthority Table(Count, Count);
	std::array<FControlEndpoint, Count> Targets{};
	std::array<FControlBinding, Count> Sources{};
	std::array<std::uint64_t, Count> Deadlines{};
	const auto Before = FMemory::CaptureSnapshot();
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		Targets[I] = Table.Register({ Key.Target, I });
		MAHO_TEST_REQUIRE(Context, Targets[I]);
	}
	MAHO_TEST_REQUIRE(Context, Table.BeginStep(1) && Table.Commit());
	for (std::uint64_t Step = 4; Step < 400; Step += 3)
	{
		std::uint32_t Pending = 0, Due = 0;
		for (std::uint32_t I = 0; I < Count; ++I)
		{
			if (Deadlines[I] && (Step + I) % 5 == 0)
			{
				MAHO_TEST_REQUIRE(Context, Table.Revoke(Sources[I]));
				Deadlines[I] = 0;
			}
			if (!Deadlines[I])
			{
				Deadlines[I] = Step + ((I * 19 + Step) % 23);
				Sources[I] = Table.Bind(Targets[I], A, 0, Deadlines[I]);
				MAHO_TEST_REQUIRE(Context, Sources[I]);
			}
			if (Deadlines[I] <= Step) { ++Due; }
			else { ++Pending; }
		}
		MAHO_TEST_REQUIRE(Context, Table.BeginStep(Step));
		const auto Stats = Table.Stats();
		MAHO_TEST_CHECK(Context, Stats.Expired == Due && Stats.Expiring == Pending && Stats.Bindings == Pending);
		for (std::uint32_t I = 0; I < Count; ++I)
		{
			if (Deadlines[I] <= Step) { Deadlines[I] = 0; }
			MAHO_TEST_REQUIRE(Context, Table.Grant(Sources[I]).IsValid() == (Deadlines[I] != 0));
		}
		MAHO_TEST_REQUIRE(Context, Table.Commit());
	}
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, Before.TotalAllocCount == After.TotalAllocCount
		&& Before.TotalCurrentBytes == After.TotalCurrentBytes && Table.ResidentBytes() > 0);
}

void CheckAuthority(Test::FCaseContext& Context)
{
	CheckIdentity(Context);
	for (bool Reverse : { false, true })
	{
		CheckOrder(Context, Reverse, EControlMode::Exclusive);
		CheckOrder(Context, Reverse, EControlMode::Shared);
	}
	CheckExpiry(Context);
}
} // namespace

MAHO_TEST_CASE("World.ControlAuthority", CheckAuthority)
