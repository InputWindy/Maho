/// @file Consume a single authorised displacement for a target instance.
#pragma once

#include <GameWorld/ControlCommands.h>
#include <GameWorld/LocomotionStep.h>

namespace Maho::Simulation
{
/// Key must designate State. The host owns the prepared phase and commits
/// the entire table only after all candidate world writes have succeeded.
[[nodiscard]] inline FLocomotionResult AdvanceControlledLocomotion(const TControlCommands<FVec3>& Orders,
	FControlKey Key, const FSpatialIndex& Index, const FCharacterConfig& Config, const FObjectPlayback& Clip,
	FLocomotionState& State, std::uint64_t Step, FQuat LocalRotationDelta, std::uint32_t MaxSweeps,
	double TicksPerMetre, std::span<FObjectEvent> Events) noexcept
{
	if (!Orders.IsPrepared() || Orders.Authority().Step() != Step) { return {}; }
	// TControlCommands::OrderRows sorts by target and instance before source
	// priority and sequence. A second row for the key requires arbitration.
	const auto Rows = Orders.Prepared();
	const auto It = std::lower_bound(Rows.begin(), Rows.end(), Key,
		[](const auto& Command, FControlKey Target) { return Command.Access.Key < Target; });
	if (It == Rows.end() || It->Access.Key != Key
		|| (It + 1 != Rows.end() && (It + 1)->Access.Key == Key))
	{
		return {};
	}
	return AdvanceLocomotion(Index, Config, Clip, State, Step, It->Value, LocalRotationDelta, MaxSweeps,
		TicksPerMetre, Events);
}

} // namespace Maho::Simulation
