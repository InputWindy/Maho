/// @file Fixed-step rigid scenes. See docs/PHYSICS_BACKEND.md.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Core/Task/WorkerPool.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>

namespace Maho
{
struct FPhysicsSceneHandle
{
	const void* Domain{};
	std::uint64_t Serial{};
	bool operator==(const FPhysicsSceneHandle&) const = default;
	[[nodiscard]] bool IsValid() const noexcept { return Domain && Serial; }
};

struct FRigidBodyHandle
{
	FPhysicsSceneHandle Scene{};
	std::uint32_t Slot{}, Generation{};
	bool operator==(const FRigidBodyHandle&) const = default;
	[[nodiscard]] bool IsValid() const noexcept { return Scene.IsValid() && Generation; }
};

enum class ERigidBodyType : std::uint8_t { Static, Dynamic, Kinematic };
enum class ERigidShapeType : std::uint8_t { Box, Sphere };
enum class EContactType : std::uint8_t { Found, Lost, Enter, Exit };
enum class EPhysicsStatus : std::uint8_t
{
	Completed, InvalidInput, WrongThread, WrongStep, StaleHandle, Capacity, BackendFailure, Halted
};

struct FPhysicsSceneConfig
{
	float StepSeconds{};
	FVec3 Gravity{};
	std::uint64_t CompletedStep{};
	std::uint32_t MaxContacts{};
	std::uint32_t MaxBodies{}; // Zero reserves exactly the initial body count.
};

/// SI units. Use HalfExtents for boxes, Radius for spheres. Leave unused
/// dimensions zero. Static and kinematic bodies have zero mass and initial velocities.
struct FRigidBodyDesc
{
	FEntityGuid Id{};
	ERigidBodyType BodyType{};
	ERigidShapeType ShapeType{};
	FVec3 Position{};
	FQuat Rotation{};
	FVec3 HalfExtents{};
	float Radius{}, Mass{};
	FVec3 LinearVelocity{}, AngularVelocity{};
	float StaticFriction{}, DynamicFriction{}, Restitution{};
	bool Sensor{}; // Static or kinematic. Detects non-sensor dynamic and kinematic bodies.
};

/// Pose boundary shared by drivers and world writeback.
[[nodiscard]] inline bool ValidRigidPose(FVec3 Position, FQuat Rotation) noexcept
{
	const auto NormSq = FVec3d{ Rotation.X, Rotation.Y, Rotation.Z }.LengthSq()
		+ static_cast<double>(Rotation.W) * Rotation.W;
	return FVec3d::FromFloat(Position).IsFinite()
		&& std::abs(NormSq - 1) <= 8 * std::numeric_limits<float>::epsilon();
}

struct FRigidState
{
	FRigidBodyHandle Handle{};
	FEntityGuid Id{};
	FVec3 Position{};
	FQuat Rotation{};
	FVec3 LinearVelocity{}, AngularVelocity{};
	bool Sleeping{};
};

struct FRigidImpulse
{
	FRigidBodyHandle Handle{};
	FVec3 Impulse{}; // At centre of mass, world axes, kg m/s.
};

struct FKinematicTarget
{
	FRigidBodyHandle Handle{};
	FVec3 Position{};
	FQuat Rotation{};
};

/// Ends membership in every contact and overlap for this incarnation.
struct FRigidRemoval
{
	FRigidBodyHandle Handle{};
	FEntityGuid Id{};
	std::uint64_t CompletedStep{};
};

enum class ERigidJointType : std::uint8_t { Revolute, Prismatic };

struct FRigidJointFrame
{
	FVec3 Position{};
	FQuat Rotation{}; // The local X direction is the joint axis.
};

struct FRigidJointDesc
{
	ERigidJointType Type{};
	FRigidBodyHandle BodyA{}, BodyB{}; // A is dynamic. An empty B denotes the world.
	FRigidJointFrame FrameA{}, FrameB{};
};

struct FRigidJointHandle
{
	FPhysicsSceneHandle Scene{};
	std::uint64_t Serial{};
	bool operator==(const FRigidJointHandle&) const = default;
	[[nodiscard]] bool IsValid() const noexcept { return Scene.IsValid() && Serial; }
};

struct FContactEvent
{
	std::uint64_t Step{};
	FEntityGuid A{}, B{};
	EContactType Type{};
	FRigidBodyHandle BodyA{}, BodyB{};
	bool SensorIsA{}; // Enter/Exit only. Otherwise false.
	bool operator==(const FContactEvent&) const = default;
};

/// Borrowed until the next accepted simulation, structural edit or unload.
/// Changed is ordered by slot. Contacts are ordered by (A, B, Type), A < B.
struct FPhysicsStepResult
{
	EPhysicsStatus Status = EPhysicsStatus::InvalidInput;
	std::uint64_t Step{};
	std::span<const FRigidState> Changed{};
	std::span<const FContactEvent> Contacts{};
	FPhysicsSceneHandle Scene{};
	explicit operator bool() const noexcept { return Status == EPhysicsStatus::Completed; }
};

struct FPhysicsStats
{
	std::uint64_t Warnings{}, Errors{}, Allocations{}, LiveBytes{}, PeakBytes{}, Tasks{};
	std::uint64_t Scenes{}, Bodies{};
};

/// Submit thread only. Host owns the pool through destruction and keeps the
/// submitting module loaded while any scene, work item or handle can survive.
/// No calls overlap other service entries, module shutdown or pool teardown.
class IPhysics
{
public:
	virtual ~IPhysics() = default;

	/// Strictly increasing logical identities. Output all initial states and
	/// handles on success. No partial writes on failure.
	[[nodiscard]] EPhysicsStatus CreateScene(FWorkerPool& Pool, const FPhysicsSceneConfig& Config,
		std::span<const FRigidBodyDesc> Bodies, FPhysicsSceneHandle& Scene, std::span<FRigidState> Initial)
	{
		// The issuing module outlives the backend. A backend reload cannot
		// restart the serial while these handles remain in scope.
		static std::atomic<std::uint64_t> Last{};
		auto Value = Last.load(std::memory_order_relaxed);
		do
		{
			if (Value == (std::numeric_limits<std::uint64_t>::max)()) { return EPhysicsStatus::Capacity; }
		} while (!Last.compare_exchange_weak(Value, Value + 1, std::memory_order_relaxed));
		const FPhysicsSceneHandle Id{ &Last, Value + 1 };
		const auto Result = Create(Id, Pool, Config, Bodies, Initial);
		if (Result == EPhysicsStatus::Completed) { Scene = Id; }
		return Result;
	}

	/// One composed impulse per dynamic body, strictly increasing slots.
	[[nodiscard]] FPhysicsStepResult Step(FPhysicsSceneHandle Scene, std::uint64_t Number,
		std::span<const FRigidImpulse> Impulses = {}, std::span<const FKinematicTarget> Targets = {})
	{
		return Advance(Scene, Number, Impulses, Targets, [](void* Context)
		{
			// This entry point is instantiated in the host. Return from all
			// backend frames before the final access to any backend storage.
			const auto Job = *static_cast<const FJob*>(Context);
			Job.Item.Execute(Job.Item.Context);
			Job.Pending->fetch_sub(1, std::memory_order_acq_rel);
		});
	}

	[[nodiscard]] virtual EPhysicsStatus ReadBodies(FPhysicsSceneHandle Scene,
		std::span<const FRigidBodyHandle> Handles, std::span<FRigidState> States) const = 0;
	/// Structural barrier only. Wait for all consumers of the last published step.
	[[nodiscard]] virtual EPhysicsStatus AddBody(FPhysicsSceneHandle Scene, const FRigidBodyDesc& Body,
		FRigidState& Initial) = 0;
	[[nodiscard]] virtual EPhysicsStatus RemoveBody(FPhysicsSceneHandle Scene, FRigidBodyHandle Body,
		FRigidRemoval& Removal) = 0;
	[[nodiscard]] virtual EPhysicsStatus CreateJoint(FPhysicsSceneHandle Scene, const FRigidJointDesc& Desc,
		FRigidJointHandle& Joint) = 0;
	[[nodiscard]] virtual EPhysicsStatus DestroyJoint(FRigidJointHandle Joint) = 0;
	[[nodiscard]] virtual EPhysicsStatus DestroyScene(FPhysicsSceneHandle Scene) = 0;
	[[nodiscard]] virtual FPhysicsStats Stats() const noexcept = 0;

protected:
	struct FJob
	{
		FWorkItem Item{};
		std::atomic<std::uint64_t>* Pending{};
	};
	using FHostRun = void (*)(void*);

private:
	virtual EPhysicsStatus Create(FPhysicsSceneHandle Scene, FWorkerPool& Pool,
		const FPhysicsSceneConfig& Config, std::span<const FRigidBodyDesc> Bodies, std::span<FRigidState> Initial) = 0;
	virtual FPhysicsStepResult Advance(FPhysicsSceneHandle Scene, std::uint64_t Number,
		std::span<const FRigidImpulse> Impulses, std::span<const FKinematicTarget> Targets, FHostRun Run) = 0;
};
} // namespace Maho
