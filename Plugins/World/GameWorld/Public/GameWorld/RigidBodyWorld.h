/// @file Exclusive rigid scene writeback. See docs/RIGID_BODY_WORLD.md.
#pragma once

#include <GameWorld/SceneEntities3d.h>
#include <Physics/IPhysics.h>

#include <span>
#include <tuple>
#include <utility>

namespace Maho::Simulation
{

/// Bind one rigid scene slot to a managed root. Lifetime is a nonzero,
/// host-issued identity for this incarnation of Id, not a storage position.
struct FRigidBinding
{
	FEntityGuid Id{};
	std::uint64_t Lifetime{};
	FEntity Entity{};
	bool Sensor{};
};

/// Local to this physics scene. Destroy bindings before unloading the service.
/// Position and velocities live in the standard transform and velocity columns.
struct FRigidBodyComponent
{
	FRigidBodyHandle Handle{};
	FQuat Rotation{};
	std::uint64_t LastWriteStep{};
	bool Sleeping{};
};

/// Never forward the solver's borrowed spans or handle domains to readers.
struct FRigidContactFact
{
	std::uint64_t Step{};
	FEntityGuid A{}, B{};
	std::uint64_t LifetimeA{}, LifetimeB{};
	EContactType Type{};
	bool SensorIsA{};
	bool operator==(const FRigidContactFact&) const = default;
};

/// One origin and fixed-capacity slot table. Keep registry, rows and the table
/// alive throughout this borrow. Rebind only at structural barriers after all
/// readers acknowledge the last step. Install the initial state on each root
/// at the structural barrier. No competing pose, velocity or membership edits.
class FRigidBodyWorld final
{
public:
	FRigidBodyWorld(IECSRegistry& InRegistry, const FSceneEntities3d& InRows, FPhysicsSceneHandle InScene,
		std::span<const FRigidBinding> InBindings, std::uint64_t CompletedStep = 0) noexcept
		: Registry(InRegistry), Rows(InRows), Scene(InScene), Bindings(InBindings),
		  Frame(InRows.Origin()), Last(CompletedStep) {}

	FRigidBodyWorld(const FRigidBodyWorld&) = delete;
	FRigidBodyWorld& operator=(const FRigidBodyWorld&) = delete;

	/// Call once in the world's Write phase, after a successful solve. A false
	/// result stops the world. RetryPublication must never invoke this function.
	/// Sink is the exclusive TWorldFeedbackStep sink, with one fact per contact.
	[[nodiscard]] bool Write(const FPhysicsStepResult& Batch, auto& Sink)
	{
		if (!Batch || !Rows.IsBoundTo(Registry) || !Scene.IsValid() || Batch.Scene != Scene
			|| Batch.Step <= Last || Batch.Step - Last != 1
			|| Batch.Step != Registry.GetCurrentFrame() || Rows.Origin().Origin != Frame.Origin
			|| Rows.Origin().RebaseCount != Frame.RebaseCount || Batch.Contacts.size() > Sink.Remaining())
		{
			return false;
		}

		// Read-only checks do not stamp columns. No row pointers survive a move.
		const FRigidState* Previous = nullptr;
		for (const auto& State : Batch.Changed)
		{
			if ((Previous && Previous->Handle.Slot >= State.Handle.Slot) || !Matches(State.Id, State.Handle)
				|| !ValidRigidPose(State.Position, State.Rotation) || !FVec3d::FromFloat(State.LinearVelocity).IsFinite()
				|| !FVec3d::FromFloat(State.AngularVelocity).IsFinite()) { return false; }
			Previous = &State;
		}
		const FContactEvent* Prior = nullptr;
		for (const auto& Event : Batch.Contacts)
		{
			if (Event.Step != Batch.Step || !(Event.A < Event.B) || Event.Type > EContactType::Exit
				|| (Prior && std::tie(Event.A, Event.B, Event.Type) < std::tie(Prior->A, Prior->B, Prior->Type))
				|| !Matches(Event.A, Event.BodyA) || !Matches(Event.B, Event.BodyB)) { return false; }
			const bool Sensor = Event.Type == EContactType::Enter || Event.Type == EContactType::Exit;
			if (Bindings[Event.BodyA.Slot].Sensor != Event.SensorIsA
				|| Bindings[Event.BodyB.Slot].Sensor != (Sensor && !Event.SensorIsA)
				|| (!Sensor && Event.SensorIsA)) { return false; }
			Prior = &Event;
		}

		for (const auto& Event : Batch.Contacts)
		{
			const FRigidContactFact Fact{ Event.Step, Event.A, Event.B, Bindings[Event.BodyA.Slot].Lifetime,
				Bindings[Event.BodyB.Slot].Lifetime, Event.Type, Event.SensorIsA };
			if (!Sink.Append(Fact)) { return false; }
		}
		for (const auto& State : Batch.Changed)
		{
			const auto Entity = Bindings[State.Handle.Slot].Entity;
			auto& Transform = *Registry.GetComponent<FTransformComponent>(Entity);
			Transform.Position = State.Position;
			Transform.RotationEuler = WorldRotationEuler(State.Rotation.Normalized());
			*Registry.GetComponent<FVelocityComponent>(Entity) = { State.LinearVelocity, State.AngularVelocity };
			*Registry.GetComponent<FRigidBodyComponent>(Entity) = { State.Handle, State.Rotation, Batch.Step, State.Sleeping };
		}
		Last = Batch.Step;
		return true;
	}

private:
	[[nodiscard]] bool Matches(FEntityGuid Id, FRigidBodyHandle Handle) const noexcept
	{
		if (!Id.IsValid() || !Handle.IsValid() || Handle.Scene != Scene || Handle.Slot >= Bindings.size()) { return false; }
		const auto& Binding = Bindings[Handle.Slot];
		if (!Binding.Lifetime || Binding.Id != Id || Rows.Find(Id) != Binding.Entity) { return false; }
		const auto& Read = std::as_const(Registry);
		const auto* Owner = Read.GetComponent<FProxyOwner>(Binding.Entity);
		const auto* Body = Read.GetComponent<FRigidBodyComponent>(Binding.Entity);
		return Owner && Owner->Id == Id && !Owner->Part && Body && Body->Handle == Handle && Body->LastWriteStep <= Last
			&& Read.HasComponent<FTransformComponent>(Binding.Entity) && Read.HasComponent<FVelocityComponent>(Binding.Entity);
	}

	IECSRegistry& Registry;
	const FSceneEntities3d& Rows;
	const FPhysicsSceneHandle Scene;
	const std::span<const FRigidBinding> Bindings;
	const FWorldOriginState Frame;
	std::uint64_t Last;
};

} // namespace Maho::Simulation
