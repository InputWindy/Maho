/// @file
/// @brief DefaultGame's explicit Lua declarations for a player, a follow camera and static
///        world-space collision geometry. No material, scene name or mesh implies a collider.
#pragma once

#include <Core/Task/TaskTrace.h>
#include <GameWorld/SimulationCharacter.h>
#include <GameWorld/SimulationView.h>
#include <GameWorld/WorldObservation.h>
#include <Platform/SimulationInput.h>
#include <Script/IScript.h>

#include <array>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Maho::Simulation
{

class FGameplaySession
{
	using FArgs = std::span<const FScriptValue>;

public:
	[[nodiscard]] const std::string& Error() const { return Failure; }

	/// The host withdraws the Simulation module before releasing the session.
	bool Register(IScriptService& Script)
	{
		for (std::string_view Name : { "Box", "Triangle", "Trigger", "Character", "Follow" })
		{
			if (!Script.RegisterNativeFunction("Simulation", Name, [this, Name](FArgs Args)
				{ return FScriptValue::MakeBool(Declare(Name, Args)); }))
			{
				return Fail("failed to register Simulation." + std::string(Name));
			}
		}
		return (Script.RegisterNativeFunction("Simulation", "Grounded", [this](FArgs)
			{ return FScriptValue::MakeBool(Motor.State.bGrounded); })
			&& Script.RegisterNativeFunction("Simulation", "InTrigger", [this](FArgs Args)
			{
				if (Args.size() != 1 || Args[0].Type != EScriptValueType::String)
				{
					return FScriptValue::MakeNil();
				}
				const auto Id = ShapeId(Args[0].StringValue);
				return FScriptValue::MakeBool(std::binary_search(Motor.Inside.begin(), Motor.Inside.end(), Id));
			})) || Fail("failed to register Simulation queries");
	}

	bool Seal(const IGameWorld& World, FWorldObjects& InObjects)
	{
		bSealed = true;
		if (!Failure.empty() || !bDeclared)
		{
			return Failure.empty();
		}
		if (Shapes.empty() || !Index.Build(Shapes))
		{
			return Fail("missing, invalid or duplicate simulation geometry");
		}
		std::vector<FSpatialShape>().swap(Shapes);
		const auto* Actor = InObjects.Find(PlayerName);
		const auto* Lens = InObjects.Find(CameraName);
		if (!Actor || !Lens || Actor == Lens || Actor->Parent.IsValid() || Lens->Parent.IsValid()
			|| !World.HasComponent<FTransformComponent>(Actor->Parts.front())
			|| !World.HasComponent<FTransformComponent>(Lens->Parts.front())
			|| !World.HasComponent<FCameraComponent>(Lens->Parts.front()))
		{
			return Fail("invalid player or camera binding: " + PlayerName + " / " + CameraName);
		}
		const auto* Primary = World.GetComponent<FCameraComponent>(Lens->Parts.front());
		if (!Primary || !Primary->bPrimary)
		{
			return Fail("bound camera is not primary");
		}
		for (const auto& [Key, Object] : InObjects.Ordered())
		{
			for (const auto Part : Object.Parts)
			{
				const auto* Camera = World.GetComponent<FCameraComponent>(Part);
				if (Camera && Camera->bPrimary && Part != Lens->Parts.front())
				{
					return Fail("multiple primary camera bindings");
				}
			}
		}
		PlayerId = Actor->Id;
		CameraId = Lens->Id;
		PlayerPart = Actor->Parts.front();
		CameraPart = Lens->Parts.front();
		Objects = &InObjects;
		return true;
	}

	bool Advance(IGameWorld& World, const FSimulationControls& Controls, double Dt,
		std::uint32_t Width, std::uint32_t Height)
	{
		if (!Failure.empty() || !Objects)
		{
			return Failure.empty();
		}
		// Lua may have moved, replaced or reparented either subject since Seal.
		// Resolve each identity once. Every ECS address stays within this call.
		const auto* Actor = Objects->ResolveRoot(PlayerId, PlayerPart);
		const auto* Lens = Objects->ResolveRoot(CameraId, CameraPart);
		auto* Registry = World.GetRegistry();
		if (!Actor || !Lens || !Registry)
		{
			return Fail("simulation binding removed or reparented");
		}
		const auto& Read = std::as_const(*Registry);
		const auto* Transform = Read.GetComponent<FTransformComponent>(PlayerPart);
		const auto* Camera = Read.GetComponent<FCameraComponent>(CameraPart);
		if (!Transform || !Camera || !Camera->bPrimary)
		{
			return Fail("player transform or primary camera unavailable");
		}
		for (std::size_t I = 1; I < Lens->Parts.size(); ++I)
		{
			if (!Read.HasComponent<FCameraComponent>(Lens->Parts[I]))
			{
				return Fail("camera part unavailable");
			}
		}
		const float Seconds = static_cast<float>(Dt);
		const bool Cut = bStarted && (Transform->Position - Motor.State.Center).LengthSq() > 0;
		if (Cut)
		{
			Motor.State = {};
		}
		Motor.State.Center = Transform->Position;
		Follow.Yaw = std::remainder(Follow.Yaw + Controls.MouseDeltaX * Follow.Sensitivity, KTwoPi);
		// Keep the horizontal basis resolvable when a mouse delta crosses a pole.
		const float Limit = KPi * 0.5f - std::sqrt(std::numeric_limits<float>::epsilon());
		Follow.Pitch = std::clamp(Follow.Pitch + Controls.MouseDeltaY * Follow.Sensitivity, -Limit, Limit);
		const float X = static_cast<float>(Controls.IsDown('D') || Controls.IsDown(0x27))
			- static_cast<float>(Controls.IsDown('A') || Controls.IsDown(0x25));
		const float Z = static_cast<float>(Controls.IsDown('S') || Controls.IsDown(0x28))
			- static_cast<float>(Controls.IsDown('W') || Controls.IsDown(0x26));
		const float C = std::cos(Follow.Yaw), S = std::sin(Follow.Yaw);
		{
			MAHO_TRACE_SCOPE("Simulation.Character", ETraceSpanCategoryType::FrameScope);
			if (!Motor.Step(Index, Config, { X*C - Z*S, 0, X*S + Z*C }, Controls.WasPressed(0x20),
				Seconds, bTriggers))
			{
				if (Motor.bIterationLimit)
				{
					const auto& V = Motor.Unresolved;
					return Fail("character contact iteration limit, pending displacement ("
						+ std::to_string(V.X) + ", " + std::to_string(V.Y) + ", " + std::to_string(V.Z) + ")");
				}
				return Fail("character collision query failed or motion unresolved");
			}
		}
		auto NextCamera = *Camera;
		{
			MAHO_TRACE_SCOPE("Simulation.Camera", ETraceSpanCategoryType::FrameScope);
			const FViewRect Rect{ 0, 0, static_cast<float>(Width), static_cast<float>(Height) };
			if (!Follow.Update(Index, PlayerId, Motor.State.Center, NextCamera, Rect, Seconds, Cut))
			{
				return Fail("invalid lens, obstructed pivot or camera query unavailable");
			}
		}
		{
			MAHO_TRACE_SCOPE("Simulation.Visibility", ETraceSpanCategoryType::FrameScope);
			const FVec3 Extent{ Config.Radius, Config.Radius + Config.HalfSegment, Config.Radius };
			Bounds = Follow.View.ProjectBox(Motor.State.Center - Extent, Motor.State.Center + Extent);
			const FVec3 Offset{ 0, Config.HalfSegment, 0 };
			std::size_t I = 0;
			for (auto Point : { Motor.State.Center + Offset, Motor.State.Center, Motor.State.Center - Offset })
			{
				Samples[I++] = Follow.View.Sight(Index, Point, PlayerId, &Follow.Counters);
			}
		}
		if (!Bounds.bValid)
		{
			return Fail("cannot project character bounds");
		}
		auto Rotation = Transform->RotationEuler;
		if (X != 0 || Z != 0)
		{
			Rotation.Y = std::atan2(-X, -Z) - Follow.Yaw;
		}
		const FWorldObjects::FRootPose Poses[] = {
			{ *Actor, Motor.State.Center, Rotation },
			{ *Lens, Follow.Position, { -Follow.Pitch, -Follow.Yaw, 0 } }
		};
		if (!Objects->SetRootPoses(*Registry, Poses))
		{
			return Fail("cannot commit player or camera transform");
		}
		for (const auto Part : Lens->Parts)
		{
			*Registry->GetComponent<FCameraComponent>(Part) = NextCamera;
		}
		bStarted = true;
		return true;
	}

	void Record(FWorldObservation& Out) const
	{
		if (!bStarted)
		{
			return;
		}
		const auto& State = Motor.State;
		Out.Record(PlayerId, "intent.x", State.DesiredVelocity.X);
		Out.Record(PlayerId, "intent.y", State.DesiredVelocity.Y);
		Out.Record(PlayerId, "intent.z", State.DesiredVelocity.Z);
		if (State.Blocker.IsValid())
		{
			Out.Record(PlayerId, "contact.x", State.ContactPoint.X);
			Out.Record(PlayerId, "contact.y", State.ContactPoint.Y);
			Out.Record(PlayerId, "contact.z", State.ContactPoint.Z);
			Out.Record(PlayerId, "normal.x", State.ContactNormal.X);
			Out.Record(PlayerId, "normal.y", State.ContactNormal.Y);
			Out.Record(PlayerId, "normal.z", State.ContactNormal.Z);
		}
		Out.RecordExact(PlayerId, "grounded", State.bGrounded);
		Out.RecordExact(PlayerId, "stepped", State.bStepped);
		Out.RecordExact(PlayerId, "hitCeiling", State.bHitCeiling);
		Out.RecordExact(PlayerId, "recovered", State.bRecovered);
		Out.RecordWork(PlayerId, "sweeps", State.Sweeps);
		Out.RecordWork(PlayerId, "iterations", State.Iterations);
		Out.RecordWork(PlayerId, "triggerQueries", State.TriggerQueries);
		Out.RecordExact(PlayerId, "support.high", State.Support.High);
		Out.RecordExact(PlayerId, "support.low", State.Support.Low);
		Out.RecordExact(PlayerId, "blocker.high", State.Blocker.High);
		Out.RecordExact(PlayerId, "blocker.low", State.Blocker.Low);
		Out.Record(PlayerId, "velocity.x", State.Velocity.X);
		Out.Record(PlayerId, "velocity.y", State.Velocity.Y);
		Out.Record(PlayerId, "velocity.z", State.Velocity.Z);
		for (auto Id : Motor.Inside)  { Out.RecordExact(Id, "inside", 1); }
		for (auto Id : Motor.Entered) { Out.RecordExact(Id, "entered", 1); }
		for (auto Id : Motor.Exited)  { Out.RecordExact(Id, "exited", 1); }
		Out.Record(CameraId, "distance", Follow.Arm);
		Out.Record(CameraId, "correction", Follow.Distance - Follow.Arm);
		Out.RecordWork(CameraId, "visibilityRays", std::count_if(Samples.begin(), Samples.end(),
			[](const FScreenSight& Sample) { return Sample.Projection.bInView; }));
		Out.Record(CameraId, "yaw", Follow.Yaw);
		Out.Record(CameraId, "pitch", Follow.Pitch);
		Out.RecordExact(CameraId, "probeHit", Follow.Probe.bHit);
		Out.RecordExact(CameraId, "clipped", Bounds.bClipped);
		Out.Record(CameraId, "desired.x", Follow.Desired.X);
		Out.Record(CameraId, "desired.y", Follow.Desired.Y);
		Out.Record(CameraId, "desired.z", Follow.Desired.Z);
		Out.RecordExact(CameraId, "probe.high", Follow.Probe.Id.High);
		Out.RecordExact(CameraId, "probe.low", Follow.Probe.Id.Low);
		Out.RecordExact(CameraId, "near.high", Follow.NearPlane.Id.High);
		Out.RecordExact(CameraId, "near.low", Follow.NearPlane.Id.Low);
		Out.RecordExact(CameraId, "nearIntrusion", Follow.NearPlane.bHit);
		Out.RecordExact(CameraId, "inView", Bounds.bInView);
		if (Bounds.bInView)
		{
			Out.Record(CameraId, "left", Bounds.Min.X);
			Out.Record(CameraId, "right", Bounds.Max.X);
			Out.Record(CameraId, "top", Bounds.Min.Y);
			Out.Record(CameraId, "bottom", Bounds.Max.Y);
		}
		for (std::size_t I = 0; I < Samples.size(); ++I)
		{
			const auto& Sample = Samples[I];
			const auto Name = std::string("s") + std::to_string(I);
			Out.RecordExact(CameraId, Name + ".inView", Sample.Projection.bInView);
			Out.RecordExact(CameraId, Name + ".known", Sample.bKnown);
			if (Sample.bKnown)
			{
				Out.Record(CameraId, Name + ".x", Sample.Projection.UV.X);
				Out.Record(CameraId, Name + ".y", Sample.Projection.UV.Y);
				Out.RecordExact(CameraId, Name + ".clear", Sample.bClear);
				Out.RecordExact(CameraId, Name + ".high", Sample.Blocker.High);
				Out.RecordExact(CameraId, Name + ".low", Sample.Blocker.Low);
			}
		}
		for (const auto Id : { PlayerId, CameraId })
		{
			const auto& Count = Id == PlayerId ? State.Counters : Follow.Counters;
			Out.RecordWork(Id, "nodeVisits", Count.NodeVisits);
			Out.RecordWork(Id, "candidates", Count.Candidates);
			Out.RecordWork(Id, "exactTests", Count.ExactTests);
		}
	}

private:
	static FEntityGuid ShapeId(std::string_view Name)
	{
		return FEntityGuid::FromName(Name, FEntityGuid::FromName("maho.static-proxy/1").Hash());
	}

	bool Fail(std::string Reason)
	{
		if (Failure.empty())
		{
			Failure = std::move(Reason);
		}
		return false;
	}

	bool Declare(std::string_view Name, FArgs Args)
	{
		if (bSealed || Args.empty() || Args[0].Type != EScriptValueType::String || Args[0].StringValue.empty())
		{
			return Fail("Simulation." + std::string(Name) + " requires an object name during startup");
		}
		bDeclared = true;
		std::array<float, 10> N{};
		if (Args.size() > N.size() + 1)
		{
			return Fail("too many Simulation." + std::string(Name) + " arguments");
		}
		for (std::size_t I = 1; I < Args.size(); ++I)
		{
			const auto Type = Args[I].Type;
			const double Number = Args[I].AsNumber();
			if ((Type != EScriptValueType::Int64 && Type != EScriptValueType::Double)
				|| !std::isfinite(Number) || std::abs(Number) > (std::numeric_limits<float>::max)())
			{
				return Fail("invalid numeric argument to Simulation." + std::string(Name));
			}
			N[I-1] = static_cast<float>(Number);
		}
		const auto& Id = Args[0].StringValue;
		if (Name == "Character")
		{
			Config = { N[0], N[1], N[2], N[3], N[4], N[5], N[6] };
			if (!PlayerName.empty() || Args.size() != 8 || !Config.Valid())
			{
				return Fail("invalid or duplicate Simulation.Character");
			}
			PlayerName = Id;
			return true;
		}
		if (Name == "Follow")
		{
			Follow = { N[0], N[1], N[2], N[3], N[4], N[5] };
			if (!CameraName.empty() || Args.size() != 7 || !Follow.Valid())
			{
				return Fail("invalid or duplicate Simulation.Follow");
			}
			CameraName = Id;
			return true;
		}
		const bool Triangle = Name == "Triangle";
		const bool Trigger = Name == "Trigger";
		const std::size_t Required = Triangle ? 10 : 7;
		if (Args.size() != Required && (Trigger || Args.size() != Required + 1))
		{
			return Fail("invalid geometry arguments to Simulation." + std::string(Name));
		}
		const FVec3 A{ N[0], N[1], N[2] }, B{ N[3], N[4], N[5] };
		auto Shape = Triangle ? FSpatialShape::Triangle(ShapeId(Id), A, B, { N[6], N[7], N[8] })
			: FSpatialShape::Box(ShapeId(Id), A, B);
		if (Args.size() > Required)
		{
			const double Mask = Args.back().AsNumber();
			if (Mask < 1 || Mask > KAllChannels || Mask != std::floor(Mask))
			{
				return Fail("invalid spatial channel mask");
			}
			Shape.Channels = static_cast<std::uint32_t>(Mask);
		}
		if (Trigger)
		{
			Shape.Channels = KTriggerChannel;
			Shape.bTrigger = bTriggers = true;
		}
		Shapes.push_back(Shape);
		return true;
	}

	std::string Failure, PlayerName, CameraName;
	bool bSealed = false, bDeclared = false, bStarted = false, bTriggers = false;
	FWorldObjects* Objects = nullptr;
	FEntityGuid PlayerId{}, CameraId{};
	FEntity PlayerPart{}, CameraPart{};
	std::vector<FSpatialShape> Shapes;
	FSpatialIndex Index;
	FCharacterConfig Config;
	FCharacterMotor Motor;
	FFollowCamera Follow;
	FScreenBounds Bounds;
	std::array<FScreenSight, 3> Samples{};
};

} // namespace Maho::Simulation
