/// @file CPU rigid-body service. The SDK is private to this module.
/// See docs/PHYSICS_BACKEND.md and docs/ue_distill/PHYSICS_BACKEND.md.
#include <Core/Base/Fatal.h>
#include <Core/Memory/Memory.h>
#include <Core/Module/Module.h>
#include <Physics/IPhysics.h>
#include <PxPhysicsAPI.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>
#include <utility>

namespace
{
using namespace Maho;
using namespace physx;
using E = EPhysicsStatus;

PxVec3 Vector(FVec3 V) { return { V.X, V.Y, V.Z }; }
FVec3 Vector(PxVec3 V) { return { V.x, V.y, V.z }; }
bool Positive(PxVec3 V) { return V.isFinite() && V.minElement() > 0; }
bool Zero(FVec3 V) { return V.X == 0 && V.Y == 0 && V.Z == 0; }

// PhysX 5.9.1 include/extensions/PxMassProperties.h:64-80. A single
// centred solid has principal axes in actor space. Substitute the supplied
// mass directly, widening before squaring to avoid a float volume overflow.
FVec3d Inertia(const FRigidBodyDesc& D)
{
	if (D.ShapeType == ERigidShapeType::Sphere)
	{
		const double I = (2.0 / 5.0) * D.Mass * D.Radius * D.Radius;
		return { I, I, I };
	}
	const auto H = FVec3d::FromFloat(D.HalfExtents);
	return FVec3d{ H.Y * H.Y + H.Z * H.Z, H.X * H.X + H.Z * H.Z, H.X * H.X + H.Y * H.Y } * (D.Mass / 3.0);
}

bool Regular(double I)
{
	return I >= (std::numeric_limits<float>::min)() && I <= (std::numeric_limits<float>::max)()
		&& std::isnormal(1.f / static_cast<float>(I));
}

bool Valid(const FRigidBodyDesc& D)
{
	if (!D.Id.IsValid() || !ValidRigidPose(D.Position, D.Rotation)
		|| !(D.DynamicFriction >= 0 && D.StaticFriction >= D.DynamicFriction && std::isfinite(D.StaticFriction))
		|| !(D.Restitution >= 0 && D.Restitution <= 1)) { return false; }
	if (D.BodyType == ERigidBodyType::Static || D.BodyType == ERigidBodyType::Kinematic)
	{
		if (D.Mass != 0 || !Zero(D.LinearVelocity) || !Zero(D.AngularVelocity)) { return false; }
	}
	else if (D.BodyType != ERigidBodyType::Dynamic || D.Sensor || !Regular(D.Mass)
		|| !std::isfinite(D.LinearVelocity.LengthSq()) || !std::isfinite(D.AngularVelocity.LengthSq())) { return false; }
	if (D.ShapeType == ERigidShapeType::Box)
	{
		if (!Positive(Vector(D.HalfExtents)) || D.Radius != 0 || !std::isfinite(D.HalfExtents.LengthSq())) { return false; }
	}
	else if (D.ShapeType != ERigidShapeType::Sphere || !Zero(D.HalfExtents)
		|| !(D.Radius > 0 && std::isfinite(D.Radius * D.Radius))) { return false; }
	if (D.BodyType == ERigidBodyType::Static || D.BodyType == ERigidBodyType::Kinematic) { return true; }
	const auto I = Inertia(D);
	return Regular(I.X) && Regular(I.Y) && Regular(I.Z);
}

// PxAllocatorCallback requires 16-byte alignment and a non-null return.
struct FDiagnostics final : PxAllocatorCallback, PxErrorCallback
{
	std::atomic<std::uint64_t> Warnings{}, Errors{}, Allocations{}, Bytes{}, Peak{}, Tasks{};

	void* allocate(std::size_t Size, const char*, const char*, int) override
	{
		void* Ptr = FMemory::Malloc(Size, 16);
		if (!Ptr) { ReportFatal("Physics SDK allocation failed"); }
		++Allocations;
		const auto Amount = FMemory::GetAllocSize(Ptr);
		const auto Total = Bytes.fetch_add(Amount) + Amount;
		auto Previous = Peak.load();
		while (Total > Previous && !Peak.compare_exchange_weak(Previous, Total)) {}
		return Ptr;
	}

	void deallocate(void* Ptr) override
	{
		if (!Ptr) { return; }
		Bytes -= FMemory::GetAllocSize(Ptr);
		FMemory::Free(Ptr);
	}

	void reportError(PxErrorCode::Enum Code, const char* Message, const char*, int) override
	{
		if (Code == PxErrorCode::eDEBUG_INFO || Code == PxErrorCode::eNO_ERROR) { return; }
		if (Code == PxErrorCode::eABORT) { ReportFatal(Message); }
		if (Code == PxErrorCode::eDEBUG_WARNING || Code == PxErrorCode::ePERF_WARNING) { ++Warnings; }
		else { ++Errors; }
		ReportError(Message);
	}
};

PxTransform PoseOf(FVec3 Position, FQuat Rotation)
{
	const auto Q = Rotation.Normalized();
	return PxTransform(Vector(Position), PxQuat(Q.X, Q.Y, Q.Z, Q.W));
}

PxFilterFlags Contacts(PxFilterObjectAttributes A, PxFilterData, PxFilterObjectAttributes B,
	PxFilterData, PxPairFlags& Flags, const void*, PxU32)
{
	const bool SensorA = PxFilterObjectIsTrigger(A);
	const bool SensorB = PxFilterObjectIsTrigger(B);
	if (SensorA || SensorB)
	{
		if ((SensorA && SensorB) || PxGetFilterObjectType(SensorA ? B : A) == PxFilterObjectType::eRIGID_STATIC)
		{
			return PxFilterFlag::eKILL;
		}
		Flags = PxPairFlag::eTRIGGER_DEFAULT;
		return PxFilterFlag::eDEFAULT;
	}
	Flags = PxPairFlag::eCONTACT_DEFAULT | PxPairFlag::eNOTIFY_TOUCH_FOUND | PxPairFlag::eNOTIFY_TOUCH_LOST;
	return PxFilterFlag::eDEFAULT;
}

struct FActor
{
	PxRigidActor* Actor{};
	PxRigidDynamic* Dynamic{};
	FRigidState State{};
	std::uint64_t JointCount{};
	bool Selected{}, Kinematic{}, Sensor{};

	// PhysX ScKinematics.cpp:49-66. Validate the actual target delta and
	// derived velocities before either command stream starts writing.
	bool Accepts(const FKinematicTarget& Target, float InvDt) const
	{
		if (!Kinematic || !ValidRigidPose(Target.Position, Target.Rotation)) { return false; }
		const auto Next = PoseOf(Target.Position, Target.Rotation);
		const auto Prev = Actor->getGlobalPose();
		auto Q = Next.q * Prev.q.getConjugate();
		if (Q.w < 0) { Q = -Q; }
		float Angle{};
		PxVec3 Axis;
		Q.toRadiansAndUnitAxis(Angle, Axis);
		return std::isfinite(((Next.p - Prev.p) * InvDt).magnitudeSquared())
			&& std::isfinite((Axis * Angle * InvDt).magnitudeSquared());
	}

	bool Capture()
	{
		const auto Pose = Actor->getGlobalPose();
		if (!Pose.isValid()) { return false; }
		State.Position = Vector(Pose.p);
		State.Rotation = FQuat{ Pose.q.x, Pose.q.y, Pose.q.z, Pose.q.w }.Normalized();
		if (!ValidRigidPose(State.Position, State.Rotation)) { return false; }
		if (Dynamic)
		{
			const auto V = Dynamic->getLinearVelocity();
			const auto W = Dynamic->getAngularVelocity();
			if (!V.isFinite() || !W.isFinite()) { return false; }
			State.LinearVelocity = Vector(V);
			State.AngularVelocity = Vector(W);
			State.Sleeping = Dynamic->isSleeping();
		}
		return true;
	}

	bool Create(PxPhysics& SDK, PxScene& Scene, const FRigidBodyDesc& D, FRigidBodyHandle Handle)
	{
		State.Id = D.Id;
		State.Handle = Handle;
		Kinematic = D.BodyType == ERigidBodyType::Kinematic;
		Sensor = D.Sensor;
		const auto Pose = PoseOf(D.Position, D.Rotation);
		if (D.BodyType != ERigidBodyType::Static) { Actor = Dynamic = SDK.createRigidDynamic(Pose); }
		else { Actor = SDK.createRigidStatic(Pose); }
		if (!Actor) { return false; }
		Actor->userData = this;

		auto* Material = SDK.createMaterial(D.StaticFriction, D.DynamicFriction, D.Restitution);
		if (!Material) { return false; }
		const PxShapeFlags Flags = PxShapeFlag::eSCENE_QUERY_SHAPE
			| (Sensor ? PxShapeFlag::eTRIGGER_SHAPE : PxShapeFlag::eSIMULATION_SHAPE);
		auto* Shape = D.ShapeType == ERigidShapeType::Box
			? SDK.createShape(PxBoxGeometry(Vector(D.HalfExtents)), *Material, true, Flags)
			: SDK.createShape(PxSphereGeometry(D.Radius), *Material, true, Flags);
		Material->release();
		if (!Shape) { return false; }
		const bool Attached = Actor->attachShape(*Shape);
		Shape->release();
		if (!Attached) { return false; }
		if (Dynamic)
		{
			Dynamic->setActorFlag(PxActorFlag::eSEND_SLEEP_NOTIFIES, true);
			if (Kinematic) { Dynamic->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, true); }
			else
			{
				Dynamic->setMass(D.Mass);
				Dynamic->setMassSpaceInertiaTensor(Vector(Inertia(D).ToFloat()));
				Dynamic->setLinearVelocity(Vector(D.LinearVelocity));
				Dynamic->setAngularVelocity(Vector(D.AngularVelocity));
			}
		}
		return Scene.addActor(*Actor) && Capture();
	}
};

class FPhysicsModule final : public IModule, public IPhysics
{
	// Stable task addresses during dispatch, reuse up to the per-step high
	// water mark. The task may recycle itself during release().
	struct FDispatcher final : PxCpuDispatcher
	{
		FWorkerPool& Pool;
		FDiagnostics& Diagnostics;
		std::deque<FJob> Jobs;
		std::mutex Mutex;
		std::atomic<std::uint64_t> Pending{};
		std::size_t Used{};
		FHostRun Host{};

		FDispatcher(FWorkerPool& InPool, FDiagnostics& InDiagnostics) : Pool(InPool), Diagnostics(InDiagnostics) {}
		std::uint32_t getWorkerCount() const override { return Pool.GetWorkerCount(); }

		static void Execute(void* Context)
		{
			PxFPUGuard Guard;
			auto* Task = static_cast<PxBaseTask*>(Context);
			Task->run();
			Task->release();
		}

		void submitTask(PxBaseTask& Task) override
		{
			++Diagnostics.Tasks;
			FJob* Job{};
			try
			{
				std::lock_guard Lock(Mutex);
				if (Used == Jobs.size()) { Jobs.emplace_back(); }
				Job = &Jobs[Used++];
				*Job = { { Execute, &Task }, &Pending };
			}
			catch (const std::bad_alloc&) { ReportFatal("Physics task storage exhausted"); }
			++Pending;
			try { Pool.Enqueue({ Host, Job }); }
			catch (const std::bad_alloc&) { ReportFatal("Physics task queue exhausted"); }
		}

		void Drain()
		{
			// fetchResults can observe completion before release() returns.
			while (Pending.load(std::memory_order_acquire)) { std::this_thread::yield(); }
			Used = 0;
			Host = nullptr;
		}
	};

	struct FScene final : PxSimulationEventCallback
	{
		FDispatcher Dispatcher;
		PxScene* Scene{};
		FPhysicsSceneConfig Config;
		struct FJoint
		{
			PxJoint* Joint{};
			FActor* A{};
			FActor* B{};
		};

		std::map<std::uint64_t, FJoint> Joints;
		std::uint64_t LastJoint{};
		std::vector<FActor> Bodies;
		std::vector<PxU32> Free;
		std::map<FEntityGuid, PxU32> Slots;
		std::vector<FActor*> Active;
		std::vector<FRigidState> Changed;
		std::vector<FContactEvent> Events;
		bool Halted{};

		FScene(FWorkerPool& Pool, FDiagnostics& Diagnostics, FPhysicsSceneConfig InConfig)
			: Dispatcher(Pool, Diagnostics), Config(InConfig) {}

		~FScene() override
		{
			Dispatcher.Drain();
			for (auto& Entry : Joints) { if (Entry.second.Joint) { Entry.second.Joint->release(); } }
			for (auto& Body : Bodies) { if (Body.Actor) { Body.Actor->release(); } }
			if (Scene) { Scene->release(); }
		}

		bool Build(PxPhysics& SDK, FPhysicsSceneHandle Id, std::span<const FRigidBodyDesc> Descs)
		{
			PxSceneDesc Desc(SDK.getTolerancesScale());
			Desc.cpuDispatcher = &Dispatcher;
			Desc.simulationEventCallback = this;
			Desc.gravity = Vector(Config.Gravity);
			Desc.filterShader = Contacts;
			Desc.flags |= PxSceneFlag::eENABLE_ACTIVE_ACTORS | PxSceneFlag::eENABLE_ENHANCED_DETERMINISM;
			Desc.solverType = PxSolverType::ePGS;
			const auto Capacity = Config.MaxBodies ? Config.MaxBodies : static_cast<PxU32>(Descs.size());
			Desc.limits.maxNbActors = Capacity;
			Bodies.resize(Capacity);
			Free.reserve(Capacity);
			for (auto I = Capacity; I > Descs.size(); --I) { Free.push_back(I - 1); }
			Active.reserve(Capacity);
			Changed.reserve(Capacity);
			Events.reserve(Config.MaxContacts);
			Scene = SDK.createScene(Desc);
			if (!Scene) { return false; }
			for (PxU32 I = 0; I < Descs.size(); ++I)
			{
				Slots.emplace_hint(Slots.end(), Descs[I].Id, I);
				if (!Bodies[I].Create(SDK, *Scene, Descs[I], { Id, I, 1 })) { return false; }
			}
			return true;
		}

		const FActor* Resolve(FRigidBodyHandle Handle) const
		{
			if (Handle.Slot >= Bodies.size()) { return nullptr; }
			const auto& Body = Bodies[Handle.Slot];
			return Body.Actor && Body.State.Handle == Handle ? &Body : nullptr;
		}

		FActor* Resolve(FRigidBodyHandle Handle)
		{
			return std::as_const(*this).Resolve(Handle) ? &Bodies[Handle.Slot] : nullptr;
		}

		void Select(PxActor** Actors, PxU32 Count)
		{
			for (PxU32 I = 0; I < Count; ++I)
			{
				auto* Body = static_cast<FActor*>(Actors[I]->userData);
				if (!Body->Selected && Body->Dynamic)
				{
					Active.push_back(Body);
					Body->Selected = true;
				}
			}
		}

		void onWake(PxActor** Actors, PxU32 Count) override { Select(Actors, Count); }
		void onSleep(PxActor** Actors, PxU32 Count) override { Select(Actors, Count); }
		void onConstraintBreak(PxConstraintInfo*, PxU32) override {}
		void onAdvance(const PxRigidBody* const*, const PxTransform*, const PxU32) override {}

		void Append(const PxActor& First, const PxActor& Second, EContactType Type)
		{
			if (Events.size() == Config.MaxContacts) { Halted = true; return; }
			const auto* A = static_cast<const FActor*>(First.userData);
			const auto* B = static_cast<const FActor*>(Second.userData);
			if (B->State.Id < A->State.Id) { std::swap(A, B); }
			Events.push_back({ Config.CompletedStep + 1, A->State.Id, B->State.Id, Type,
				A->State.Handle, B->State.Handle, A->Sensor });
		}

		void onTrigger(PxTriggerPair* Pairs, PxU32 Count) override
		{
			for (PxU32 I = 0; I < Count; ++I)
			{
				const auto& Pair = Pairs[I];
				// Removal terminated this membership at the structural barrier.
				// The SDK may still report it with dead pointers on the next step.
				if (Pair.flags & (PxTriggerPairFlag::eREMOVED_SHAPE_TRIGGER | PxTriggerPairFlag::eREMOVED_SHAPE_OTHER)) { continue; }
				if (Pair.status != PxPairFlag::eNOTIFY_TOUCH_FOUND && Pair.status != PxPairFlag::eNOTIFY_TOUCH_LOST)
				{
					Halted = true;
					return;
				}
				Append(*Pair.triggerActor, *Pair.otherActor, Pair.status == PxPairFlag::eNOTIFY_TOUCH_FOUND
					? EContactType::Enter : EContactType::Exit);
			}
		}

		void onContact(const PxContactPairHeader& Header, const PxContactPair* Pairs, PxU32 Count) override
		{
			if (Header.flags) { return; }
			for (PxU32 I = 0; I < Count; ++I)
			{
				const auto& Pair = Pairs[I];
				if (Pair.flags & (PxContactPairFlag::eREMOVED_SHAPE_0 | PxContactPairFlag::eREMOVED_SHAPE_1)) { continue; }
				if (Pair.events & PxPairFlag::eNOTIFY_TOUCH_FOUND)
				{
					Append(*Header.actors[0], *Header.actors[1], EContactType::Found);
				}
				if (Pair.events & PxPairFlag::eNOTIFY_TOUCH_LOST)
				{
					Append(*Header.actors[0], *Header.actors[1], EContactType::Lost);
				}
			}
		}

		FPhysicsStepResult Simulate(FPhysicsSceneHandle Id, std::uint64_t Number,
			std::span<const FRigidImpulse> Impulses, std::span<const FKinematicTarget> Targets, FHostRun Run)
		{
			if (Halted) { return { E::Halted }; }
			if (!Number || Number != Config.CompletedStep + 1) { return { E::WrongStep }; }
			for (std::size_t I = 0; I < Impulses.size(); ++I)
			{
				const auto& Cmd = Impulses[I];
				const auto* Body = Resolve(Cmd.Handle);
				if (!Body) { return { E::StaleHandle }; }
				if (!Body->Dynamic || Body->Kinematic || (I && Impulses[I - 1].Handle.Slot >= Cmd.Handle.Slot)) { return {}; }
				const auto Delta = Vector(Cmd.Impulse) * Body->Dynamic->getInvMass();
				if (!std::isfinite(Delta.magnitudeSquared())
					|| !std::isfinite((Delta + Vector(Body->State.LinearVelocity)).magnitudeSquared())) { return {}; }
			}

			for (std::size_t I = 0; I < Targets.size(); ++I)
			{
				const auto& Cmd = Targets[I];
				const auto* Body = Resolve(Cmd.Handle);
				if (!Body) { return { E::StaleHandle }; }
				if ((I && Targets[I - 1].Handle.Slot >= Cmd.Handle.Slot)
					|| !Body->Accepts(Cmd, 1.f / Config.StepSeconds)) { return {}; }
			}

			const auto Errors = Dispatcher.Diagnostics.Errors.load();
			Dispatcher.Host = Run;
			Active.clear();
			Changed.clear();
			Events.clear();
			for (const auto& Cmd : Impulses)
			{
				Bodies[Cmd.Handle.Slot].Dynamic->addForce(Vector(Cmd.Impulse), PxForceMode::eIMPULSE);
			}
			for (const auto& Cmd : Targets)
			{
				Bodies[Cmd.Handle.Slot].Dynamic->setKinematicTarget(PoseOf(Cmd.Position, Cmd.Rotation));
			}
			PxU32 Failure{};
			const bool Done = Scene->simulate(Config.StepSeconds) && Scene->fetchResults(true, &Failure);
			Dispatcher.Drain();
			if (!Done || Failure || Halted || Dispatcher.Diagnostics.Errors.load() != Errors)
			{
				Halted = true;
				return { E::Halted };
			}

			PxU32 Count{};
			auto** Moved = Scene->getActiveActors(Count);
			Select(Moved, Count);
			std::sort(Active.begin(), Active.end(), [](const FActor* A, const FActor* B)
			{
				return A->State.Handle.Slot < B->State.Handle.Slot;
			});
			for (auto* Body : Active)
			{
				if (!Body->Capture()) { Halted = true; return { E::Halted }; }
				Changed.push_back(Body->State);
				Body->Selected = false;
			}
			std::sort(Events.begin(), Events.end(), [](const auto& A, const auto& B)
			{
				return std::tie(A.A, A.B, A.Type) < std::tie(B.A, B.B, B.Type);
			});
			Config.CompletedStep = Number;
			return { E::Completed, Number, Changed, Events, Id };
		}
	};

	struct FLess
	{
		bool operator()(FPhysicsSceneHandle A, FPhysicsSceneHandle B) const noexcept
		{
			return A.Domain != B.Domain ? std::less<const void*>{}(A.Domain, B.Domain) : A.Serial < B.Serial;
		}
	};
	std::thread::id Owner{};
	FDiagnostics Diagnostics;
	PxFoundation* Foundation{};
	PxPhysics* SDK{};
	bool Extensions{};
	std::map<FPhysicsSceneHandle, std::unique_ptr<FScene>, FLess> Scenes;
	std::uint64_t BodyCount{};

	void Close()
	{
		Scenes.clear();
		BodyCount = 0;
		if (Extensions) { PxCloseExtensions(); Extensions = false; }
		if (SDK) { SDK->release(); SDK = nullptr; }
		if (Foundation) { Foundation->release(); Foundation = nullptr; }
		if (Diagnostics.Bytes.load()) { ReportError("Physics SDK retained allocations after shutdown"); }
	}

	bool Startup(FModuleContext& Context) override
	{
		Owner = std::this_thread::get_id();
		Foundation = PxCreateFoundation(PX_PHYSICS_VERSION, Diagnostics, Diagnostics);
		if (Foundation) { SDK = PxCreatePhysics(PX_PHYSICS_VERSION, *Foundation, PxTolerancesScale{}); }
		if (SDK) { Extensions = PxInitExtensions(*SDK, nullptr); }
		if (!Extensions || Diagnostics.Errors.load() || !Context.Services.Register<IPhysics>(this))
		{
			Close();
			return false;
		}
		return true;
	}

	void Shutdown(FModuleContext& Context) override
	{
		Context.Services.Unregister<IPhysics>(this);
		Close();
	}

	FPhysicsStats Stats() const noexcept override
	{
		return { Diagnostics.Warnings, Diagnostics.Errors, Diagnostics.Allocations, Diagnostics.Bytes,
			Diagnostics.Peak, Diagnostics.Tasks, Scenes.size(), BodyCount };
	}

	E Create(FPhysicsSceneHandle Id, FWorkerPool& Pool, const FPhysicsSceneConfig& Config,
		std::span<const FRigidBodyDesc> Bodies, std::span<FRigidState> Initial) override try
	{
		if (Owner != std::this_thread::get_id() || Pool.GetCurrentWorkerIndex() >= 0) { return E::WrongThread; }
		if (!(Config.StepSeconds > 0 && std::isnormal(Config.StepSeconds) && std::isfinite(1 / Config.StepSeconds))
			|| !Vector(Config.Gravity).isFinite() || Config.CompletedStep == (std::numeric_limits<std::uint64_t>::max)()
			|| (Bodies.empty() && !Config.MaxBodies) || Bodies.size() != Initial.size()) { return E::InvalidInput; }
		if ((Config.MaxBodies && Bodies.size() > Config.MaxBodies) || Bodies.size() > (std::numeric_limits<PxU32>::max)()) { return E::Capacity; }
		for (std::size_t I = 0; I < Bodies.size(); ++I)
		{
			if (!Valid(Bodies[I]) || (I && !(Bodies[I - 1].Id < Bodies[I].Id))) { return E::InvalidInput; }
		}
		const auto Errors = Diagnostics.Errors.load();
		auto Next = std::make_unique<FScene>(Pool, Diagnostics, Config);
		if (!Next->Build(*SDK, Id, Bodies) || Diagnostics.Errors.load() != Errors) { return E::BackendFailure; }
		const auto [It, Ok] = Scenes.try_emplace(Id, std::move(Next));
		if (!Ok) { return E::StaleHandle; }
		BodyCount += Bodies.size();
		for (std::size_t I = 0; I < Bodies.size(); ++I) { Initial[I] = It->second->Bodies[I].State; }
		return E::Completed;
	}
	catch (const std::bad_alloc&) { return E::Capacity; }
	catch (const std::length_error&) { return E::Capacity; }

	FPhysicsStepResult Advance(FPhysicsSceneHandle Id, std::uint64_t Number,
		std::span<const FRigidImpulse> Impulses, std::span<const FKinematicTarget> Targets, FHostRun Run) override
	{
		if (Owner != std::this_thread::get_id()) { return { E::WrongThread }; }
		const auto It = Scenes.find(Id);
		if (It == Scenes.end()) { return { E::StaleHandle }; }
		return It->second->Simulate(Id, Number, Impulses, Targets, Run);
	}

	E ReadBodies(FPhysicsSceneHandle Id, std::span<const FRigidBodyHandle> Handles,
		std::span<FRigidState> States) const override
	{
		if (Owner != std::this_thread::get_id()) { return E::WrongThread; }
		const auto It = Scenes.find(Id);
		if (It == Scenes.end()) { return E::StaleHandle; }
		const auto& Scene = *It->second;
		if (Scene.Halted) { return E::Halted; }
		if (Handles.size() != States.size()) { return E::InvalidInput; }
		for (const auto& Handle : Handles) { if (!Scene.Resolve(Handle)) { return E::StaleHandle; } }
		for (std::size_t I = 0; I < Handles.size(); ++I) { States[I] = Scene.Bodies[Handles[I].Slot].State; }
		return E::Completed;
	}

	// Each structural edit is independent. Reserve host storage before any
	// SDK scene write. From that point on, failure is terminal for this scene.
	E Edit(FPhysicsSceneHandle Id, auto&& Apply) try
	{
		if (Owner != std::this_thread::get_id()) { return E::WrongThread; }
		const auto It = Scenes.find(Id);
		if (It == Scenes.end()) { return E::StaleHandle; }
		auto& Scene = *It->second;
		if (Scene.Halted) { return E::Halted; }
		const auto Errors = Diagnostics.Errors.load();
		const auto Result = Apply(Scene);
		if (Result == E::Halted || Diagnostics.Errors.load() != Errors)
		{
			Scene.Halted = true;
			return E::Halted;
		}
		return Result;
	}
	catch (const std::bad_alloc&) { return E::Capacity; }
	catch (const std::length_error&) { return E::Capacity; }

	E AddBody(FPhysicsSceneHandle Id, const FRigidBodyDesc& Desc, FRigidState& Initial) override
	{
		FRigidState Added;
		const auto Status = Edit(Id, [&](FScene& Scene)
		{
			if (!Valid(Desc) || Scene.Slots.contains(Desc.Id)) { return E::InvalidInput; }
			if (Scene.Free.empty()) { return E::Capacity; }
			const auto Slot = Scene.Free.back();
			auto& Body = Scene.Bodies[Slot];
			const auto Generation = Body.State.Handle.Generation + 1;
			Scene.Slots.emplace(Desc.Id, Slot);
			if (!Body.Create(*SDK, *Scene.Scene, Desc, { Id, Slot, Generation }))
			{
				Scene.Slots.erase(Desc.Id);
				return E::Halted;
			}
			Scene.Free.pop_back();
			++BodyCount;
			Added = Body.State;
			return E::Completed;
		});
		if (Status == E::Completed) { Initial = Added; }
		return Status;
	}

	E RemoveBody(FPhysicsSceneHandle Id, FRigidBodyHandle Handle, FRigidRemoval& Removal) override
	{
		FRigidRemoval Removed;
		const auto Status = Edit(Id, [&](FScene& Scene)
		{
			auto* Body = Scene.Resolve(Handle);
			if (!Body) { return E::StaleHandle; }
			if (Body->JointCount) { return E::InvalidInput; }
			Removed = { Handle, Body->State.Id, Scene.Config.CompletedStep };
			Scene.Scene->removeActor(*Body->Actor);
			Body->Actor->release();
			Scene.Slots.erase(Removed.Id);
			*Body = {};
			Body->State.Handle.Generation = Handle.Generation;
			if (Handle.Generation < (std::numeric_limits<PxU32>::max)()) { Scene.Free.push_back(Handle.Slot); }
			--BodyCount;
			return E::Completed;
		});
		if (Status == E::Completed) { Removal = Removed; }
		return Status;
	}

	E CreateJoint(FPhysicsSceneHandle Id, const FRigidJointDesc& Desc, FRigidJointHandle& Joint) override
	{
		FRigidJointHandle Added;
		const auto Status = Edit(Id, [&](FScene& Scene)
		{
			const bool World = Desc.BodyB == FRigidBodyHandle{};
			auto* A = Scene.Resolve(Desc.BodyA);
			auto* B = World ? nullptr : Scene.Resolve(Desc.BodyB);
			if (!A || (!B && !World)) { return E::StaleHandle; }
			if (!A->Dynamic || A->Kinematic || A == B || (B && B->Sensor)
				|| Desc.Type > ERigidJointType::Prismatic
				|| !ValidRigidPose(Desc.FrameA.Position, Desc.FrameA.Rotation)
				|| !ValidRigidPose(Desc.FrameB.Position, Desc.FrameB.Rotation)) { return E::InvalidInput; }
			if (Scene.LastJoint == (std::numeric_limits<std::uint64_t>::max)()) { return E::Capacity; }
			const auto FrameA = PoseOf(Desc.FrameA.Position, Desc.FrameA.Rotation);
			const auto FrameB = PoseOf(Desc.FrameB.Position, Desc.FrameB.Rotation);
			const auto Serial = Scene.LastJoint + 1;
			auto& Entry = Scene.Joints.try_emplace(Serial).first->second;
			auto* Other = B ? B->Actor : nullptr;
			if (Desc.Type == ERigidJointType::Revolute)
			{
				Entry.Joint = PxRevoluteJointCreate(*SDK, A->Actor, FrameA, Other, FrameB);
			}
			else { Entry.Joint = PxPrismaticJointCreate(*SDK, A->Actor, FrameA, Other, FrameB); }
			if (!Entry.Joint) { return E::Halted; }
			Entry.A = A;
			Entry.B = B;
			++A->JointCount;
			if (B) { ++B->JointCount; }
			Scene.LastJoint = Serial;
			Added = { Id, Serial };
			return E::Completed;
		});
		if (Status == E::Completed) { Joint = Added; }
		return Status;
	}

	E DestroyJoint(FRigidJointHandle Handle) override
	{
		return Edit(Handle.Scene, [&](FScene& Scene)
		{
			const auto It = Scene.Joints.find(Handle.Serial);
			if (It == Scene.Joints.end()) { return E::StaleHandle; }
			const auto& Entry = It->second;
			Entry.Joint->release();
			--Entry.A->JointCount;
			if (Entry.B) { --Entry.B->JointCount; }
			Scene.Joints.erase(It);
			return E::Completed;
		});
	}

	E DestroyScene(FPhysicsSceneHandle Id) override
	{
		if (Owner != std::this_thread::get_id()) { return E::WrongThread; }
		const auto It = Scenes.find(Id);
		if (It == Scenes.end()) { return E::StaleHandle; }
		BodyCount -= It->second->Slots.size();
		Scenes.erase(It);
		return E::Completed;
	}
};
} // namespace

MAHO_IMPLEMENT_MODULE(FPhysicsModule, "PhysicsPhysX", nullptr)
