/// @file Selected-owner cost of motion layers followed by shared settlement.
/// Indices, commands and storage are ready before timing. No ECS, collision,
/// scheduling, journal or task submission. Verify every step outside the timers.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <GameWorld/MotionMix.h>
#include <GameWorld/SkillGroup.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <optional>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
using FStep = std::uint64_t;
using FIndex = std::uint32_t;
using P = ESkillPhase;
using E = ESkillEventType;
constexpr FIndex KOwners = 100'000, KMaxWidth = 16;
#if defined(_DEBUG)
constexpr FIndex KWarm = 1, KSamples = 2;
#else
constexpr FIndex KWarm = 6, KSamples = 102;
#endif
using FTimes = std::array<std::int64_t, KSamples>;

struct FOwner
{
	FStep Balance{}, NextWake{};
	std::size_t EventCount{};
	FCharacterMotionInput Motion{};
};

std::int64_t Ns(FClock::time_point A, FClock::time_point B)
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(B - A).count();
}

struct FTrial
{
	FIndex Width;
	bool Direct;
	std::vector<FSkillSlot> Slots;
	std::vector<FOwner> Owners;
	std::vector<FSkillGroupEvent> Events;
	std::vector<FSkillEvent> SingleEvents;
	std::array<FSkillOrder, KMaxWidth> Orders{};
	std::array<FSkillExecution, KMaxWidth> Scratch{};
	std::array<FMotionLayer, KMaxWidth + 2> Layers{};
	FTimes MixTimes{}, SettleTimes{}, Times{};
	FStep EventCount{}, LayerCount{}, Allocs{}, Frees{};

	FTrial(FIndex InWidth, bool InDirect, std::span<const FIndex> Selected)
		: Width(InWidth), Direct(InDirect), Slots(KOwners * Width), Owners(KOwners),
		  Events(Direct ? 0 : Selected.size() * (Width + 2)), SingleEvents(Direct ? Selected.size() * 3 : 0)
	{
		for (FIndex I = 0; I < Width; ++I) { Orders[I] = { I + 1, ESkillCommand::Start }; }
		for (FIndex Id = 0; Id < KOwners; ++Id)
		{
			for (FIndex I = 0; I < Width; ++I)
			{
				Slots[Id * Width + I] = { I + 1, { 1, 1, 1, 1 + Id % 3 }, { 1 } };
			}
		}
		// Two alternating cohorts at boundary 1. The first is finishing a
		// paid activation. The second has started charging all instances.
		for (std::size_t J = 0; J < Selected.size(); ++J)
		{
			const auto Id = Selected[J];
			auto Group = Members(Id);
			if (J % 2)
			{
				Owners[Id].Balance = Group.front().Rules.Cost;
				for (auto& Slot : Group) { Slot.State = { 1, 2, 0, P::Charging }; }
			}
			else { Group.front().State = { 1, 2, 2, P::Active }; }
		}
	}

	std::span<FSkillSlot> Members(FIndex Id)
	{
		return std::span{ Slots }.subspan(Id * Width, Width);
	}

	// Freeze all contributions from the interval start before advancing any
	// skill. Active slots supply overrides between an additive and a cap layer.
	bool Mix(std::span<const FIndex> Selected, FStep& Count)
	{
		for (auto Id : Selected)
		{
			const float Sign = Id % 2 ? -1.0f : 1.0f;
			const FCharacterMotionInput Base{ { 0, -2, 0 }, { -Sign, 0, 0 }, { Sign, 0, 0 } };
			std::size_t N = 0;
			Layers[N++] = { 0, EMotionMixType::Add, { Sign, 0, 0 } };
			for (const auto& Slot : Members(Id))
			{
				if (Slot.State.Phase == P::Active)
				{
					Layers[N++] = { Slot.Instance, EMotionMixType::Override, { 4 * Sign, 0, 0 } };
				}
			}
			Layers[N++] = { Width + 1, EMotionMixType::Limit, {}, 0, 3 };
			if (!MixMotion(Base, std::span{ Layers }.first(N), Owners[Id].Motion)) { return false; }
			Count += N;
		}
		return true;
	}

	template<bool Single>
	bool Settle(std::span<const FIndex> Selected, FStep Step, FStep& Count)
	{
		constexpr std::array Start{ ESkillCommand::Start };
		for (std::size_t J = 0; J < Selected.size(); ++J)
		{
			auto& Owner = Owners[Selected[J]];
			auto Group = Members(Selected[J]);
			// Replenish one payment only on start boundaries. On the next
			// boundary every outstanding charge competes for that same balance.
			const bool Activate = (Step + J) % 2 == 0;
			if (Activate) { Owner.Balance += Group.front().Rules.Cost; }
			if constexpr (Single)
			{
				auto& Slot = Group.front();
				const auto Result = AdvanceSkill(Slot.State, Slot.Rules, Owner.Balance, Step,
					std::span{ Start }.first(Activate ? 1u : 0u), std::span{ SingleEvents }.subspan(3 * J, 3));
				if (!Result) { return false; }
				Owner.NextWake = Slot.State.NextWakeStep();
				Owner.EventCount = Result.EventCount;
			}
			else
			{
				const auto Result = AdvanceSkillGroup(Group, Owner.Balance, Step,
					std::span{ Orders }.first(Activate ? Width : 0u), Scratch,
					std::span{ Events }.subspan(J * (Width + 2), Width + 2));
				if (!Result) { return false; }
				Owner.NextWake = Result.NextWake;
				Owner.EventCount = Result.EventCount;
			}
			Count += Owner.EventCount;
		}
		return true;
	}

	bool Run(std::span<const FIndex> Selected, FIndex Sample)
	{
		const FStep Step = Sample + 2;
		FStep NumLayers{}, NumEvents{};
		const auto Before = FMemory::CaptureSnapshot();
		const auto Start = FClock::now();
		if (!Mix(Selected, NumLayers)) { return false; }
		const auto Mixed = FClock::now();
		const bool Ok = Direct ? Settle<true>(Selected, Step, NumEvents) : Settle<false>(Selected, Step, NumEvents);
		const auto End = FClock::now();
		const auto After = FMemory::CaptureSnapshot();
		if (Sample >= KWarm)
		{
			const auto I = Sample - KWarm;
			MixTimes[I] = Ns(Start, Mixed);
			SettleTimes[I] = Ns(Mixed, End);
			Times[I] = Ns(Start, End);
			EventCount += NumEvents;
			LayerCount += NumLayers;
			Allocs += After.TotalAllocCount - Before.TotalAllocCount;
			Frees += After.TotalFreeCount - Before.TotalFreeCount;
		}
		return Ok && NumEvents == Selected.size() * (Width + 1) && NumLayers == Selected.size() * 5 / 2;
	}

	bool Verify(std::span<const FIndex> Selected, FStep Step) const
	{
		constexpr auto Due = FSkillEvent::NoCommand;
		for (std::size_t J = 0; J < Selected.size(); ++J)
		{
			const auto Id = Selected[J];
			const auto& Owner = Owners[Id];
			const bool Charging = Step % 2 == J % 2;
			const float Sign = Id % 2 ? -1.0f : 1.0f;
			const FVec3d Air{ (Charging ? 3 : 2) * Sign, -2, 0 };
			const FVec3d Ground{ (Charging ? 3 : 1) * Sign, 0, 0 };
			if (Owner.Balance != (Charging ? 1 + Id % 3 : 0) || Owner.NextWake != Step + 1
				|| Owner.EventCount != Width + (Charging ? 2u : 0u)
				|| FVec3d::FromFloat(Owner.Motion.AirVelocity) != Air
				|| FVec3d::FromFloat(Owner.Motion.GroundVelocity) != Ground
				|| FVec3d::FromFloat(Owner.Motion.ExternalVelocity) != FVec3d{}) { return false; }

			const auto Match = [&](FIndex Offset, FIndex Instance, std::size_t Command, E Type)
			{
				const FSkillEvent Expected{ Step, Command, Type };
				return Direct ? SingleEvents[3 * J + Offset] == Expected
					: Events[(Width + 2) * J + Offset] == FSkillGroupEvent{ Instance, Expected };
			};
			if (Charging && (!Match(0, 1, Due, E::Ended) || !Match(1, 1, Due, E::CooldownExpired))) { return false; }
			for (FIndex I = 0; I < Width; ++I)
			{
				FSkillExecution Want{ Step };
				if (Charging)
				{
					Want = { Step, Step + 1, 0, P::Charging };
					if (!Match(I + 2, I + 1, I, E::Started)) { return false; }
				}
				else
				{
					if (!I) { Want = { Step, Step + 1, Step + 1, P::Active }; }
					if (!Match(I, I + 1, Due, I ? E::CommitFailed : E::Committed)) { return false; }
				}
				if (Slots[Id * Width + I].State != Want) { return false; }
			}
		}
		return true;
	}

	void Report(FContext& C, std::span<const FIndex> Selected)
	{
		const auto Calls = Selected.size() * KSamples;
		const auto Payload = Slots.capacity() * sizeof(FSkillSlot) + Owners.capacity() * sizeof(FOwner);
		const auto Output = Events.capacity() * sizeof(FSkillGroupEvent) + SingleEvents.capacity() * sizeof(FSkillEvent);
		C.Report(std::format("abilityScale active={} width={} direct={} callsEach={} layers={} slotsEachPass={}"
			" orders={} commits={} failedCommits={} events={} ownerAndSlotBytes={} eventBytes={} scratchAndOrderBytes={}"
			" indexBytes={} allocs={} frees={}", Selected.size(), Width, Direct, Calls, LayerCount, Calls * Width,
			Calls / 2 * Width, Calls / 2, Calls / 2 * (Width - 1), EventCount, Payload, Output,
			sizeof(Scratch) + sizeof(Orders) + sizeof(Layers), Selected.size_bytes(), Allocs, Frees));
		const auto Log = [&](const char* Path, FTimes& Data)
		{
			std::ranges::sort(Data);
			C.Report(std::format("abilityScale active={} width={} direct={} path={} p50Ns={} p99Ns={} maxNs={}",
				Selected.size(), Width, Direct, Path, Data[(KSamples - 1) / 2],
				Data[(KSamples * 99 + 99) / 100 - 1], Data.back()));
		};
		Log("motion", MixTimes);
		Log("settlement", SettleTimes);
		Log("combined", Times);
		MAHO_TEST_CHECK(C, !Allocs && !Frees);
	}
};

void Compare(FContext& C, FIndex Active, FIndex Width)
{
	const FIndex Stride = KOwners / Active;
	std::vector<FIndex> Selected(Active);
	for (FIndex J = 0; J < Active; ++J) { Selected[J] = J * Stride + (3571u * J) % Stride; }

	FTrial Group(Width, false, Selected);
	std::optional<FTrial> Direct;
	if (Width == 1) { Direct.emplace(Width, true, Selected); }
	for (FIndex Sample = 0; Sample < KWarm + KSamples; ++Sample)
	{
		if (Direct && Sample % 2) { MAHO_TEST_REQUIRE(C, Direct->Run(Selected, Sample)); }
		MAHO_TEST_REQUIRE(C, Group.Run(Selected, Sample));
		if (Direct && !(Sample % 2)) { MAHO_TEST_REQUIRE(C, Direct->Run(Selected, Sample)); }
		MAHO_TEST_REQUIRE(C, Group.Verify(Selected, Sample + 2));
		if (Direct) { MAHO_TEST_REQUIRE(C, Direct->Verify(Selected, Sample + 2)); }
	}

	// Unselected owners stay at their original boundary.
	std::size_t J = 0;
	for (FIndex Id = 0; Id < KOwners; ++Id)
	{
		if (J < Selected.size() && Id == Selected[J]) { ++J; continue; }
		for (const auto& Slot : Group.Members(Id)) { MAHO_TEST_REQUIRE(C, Slot.State == FSkillExecution{ 1 }); }
		if (Direct) { MAHO_TEST_REQUIRE(C, Direct->Slots[Id].State == FSkillExecution{ 1 }); }
	}
	MAHO_TEST_REQUIRE(C, J == Selected.size());
	Group.Report(C, Selected);
	if (Direct) { Direct->Report(C, Selected); }
}

void CheckAbilityScale(FContext& C)
{
	C.Report(std::format("abilityScale owners={} warm={} samples={}", KOwners, KWarm, KSamples));
	for (FIndex Width : { 1u, 4u, KMaxWidth })
	for (FIndex Active : { 10u, 1000u, KOwners })
	{
		Compare(C, Active, Width);
		if (C.IsAborted()) { return; }
	}
	C.Report(std::format("abilityScale processPeakBytes={}", FMemory::CaptureSnapshot().TotalPeakBytes));
}
} // namespace

MAHO_TEST_CASE("World.AbilityScale", CheckAbilityScale)
