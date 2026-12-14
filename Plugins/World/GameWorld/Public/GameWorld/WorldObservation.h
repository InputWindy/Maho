/// @file CPU observation of committed, logically named game state. No service pointer,
/// ECS handle, transient GPU resource or pointer into a chunk escapes the writer.
#pragma once

#include <GameWorld/WorldObjects.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <ranges>
#include <variant>

namespace Maho
{

struct FObservedField
{
	FEntityGuid Id;
	std::string Name;
	std::variant<std::uint64_t, double> Value;

	bool operator<(const FObservedField& Other) const
	{
		return Id == Other.Id ? Name < Other.Name : Id < Other.Id;
	}
	bool operator==(const FObservedField&) const = default;
};

enum class EWorldEventType { Created, Changed, Destroyed };

struct FWorldEvent
{
	FEntityGuid Id;
	EWorldEventType Type;
};

/// Extensible numeric fields keep exact counters and identities separate from
/// continuous measures. Named fields are unique within a logical object.
struct FWorldObservation
{
	std::uint64_t Step = 0;
	std::vector<FObservedField> Fields;
	std::vector<FWorldEvent> Events;
	// Operation counts can change after an optimization without changing game
	// state. Keep them queryable but exclude them from change events and replay.
	std::vector<FObservedField> Work;

	void RecordWork(FEntityGuid Id, std::string_view Name, std::uint64_t Count)
	{
		Work.push_back({ Id, std::string(Name), Count });
	}

	void Record(FEntityGuid Id, std::string_view Field, double Value)
	{
		Fields.push_back({ Id, std::string(Field), Value });
	}
	void RecordExact(FEntityGuid Id, std::string_view Field, std::uint64_t Value)
	{
		Fields.push_back({ Id, std::string(Field), Value });
	}

	[[nodiscard]] std::span<const FObservedField> Find(FEntityGuid Id) const
	{
		const auto Range = std::ranges::equal_range(Fields, Id, std::less<>{}, &FObservedField::Id);
		return { Range.begin(), Range.end() };
	}

	bool Capture(const IGameWorld& World, const FWorldObjects& Objects)
	{
		// Transform, parent and part count are present on every logical object,
		// with five additional channels per mesh surface.
		Fields.reserve(12 * Objects.Ordered().size() + 5 * World.GetEntityCount());
		std::size_t Parts = 0;
		for (const auto& [Id, Object] : Objects.Ordered())
		{
			const auto Primary = Object.Parts.front();
			const auto* T = World.GetComponent<FTransformComponent>(Primary);
			if (!T)
			{
				return false;
			}
			RecordExact(Id, "parts", Object.Parts.size());
			RecordExact(Id, "parentHigh", Object.Parent.High);
			RecordExact(Id, "parentLow", Object.Parent.Low);
			const auto Vec = [&](std::string_view Prefix, FVec3 V)
			{
				Record(Id, std::string(Prefix) + ".x", V.X);
				Record(Id, std::string(Prefix) + ".y", V.Y);
				Record(Id, std::string(Prefix) + ".z", V.Z);
			};
			Vec("position", T->Position);
			Vec("rotation", T->RotationEuler);
			Vec("scale", T->Scale);
			if (Object.Parent.IsValid())
			{
				Vec("local.position", Object.Local.Position);
				Vec("local.rotation", Object.Local.RotationEuler);
				Vec("local.scale", Object.Local.Scale);
			}
			if (const auto* V = World.GetComponent<FVelocityComponent>(Primary))
			{
				Vec("linear", V->LinearVelocity);
				Vec("angular", V->AngularVelocity);
			}
			if (const auto* Camera = World.GetComponent<FCameraComponent>(Primary))
			{
				Vec("target", Camera->Target);
				Vec("up", Camera->Up);
				Record(Id, "fovY", Camera->FovYRadians);
				Record(Id, "near", Camera->NearZ);
				Record(Id, "far", Camera->FarZ);
				RecordExact(Id, "primary", Camera->bPrimary);
			}
			for (std::size_t Index = 0; Index < Object.Parts.size(); ++Index)
			{
				const auto Part = Object.Parts[Index];
				const auto* Placement = World.GetComponent<FTransformComponent>(Part);
				if (!Placement || !SamePlacement(*Placement, *T))
				{
					return false;
				}
				if (const auto* Mesh = World.GetComponent<FMeshRenderComponent>(Part))
				{
					const auto Prefix = std::to_string(Index) + ".";
					RecordExact(Id, Prefix + "visible", Mesh->bVisible);
					Record(Id, Prefix + "r", Mesh->BaseColor.X);
					Record(Id, Prefix + "g", Mesh->BaseColor.Y);
					Record(Id, Prefix + "b", Mesh->BaseColor.Z);
					Record(Id, Prefix + "a", Mesh->BaseColor.W);
				}
				++Parts;
			}
		}
		return Parts == World.GetEntityCount();
	}

	/// Consume only after task completion. Reject malformed and duplicate extension
	/// fields before exposing the new revision to any reader.
	bool Canonicalize()
	{
		std::sort(Fields.begin(), Fields.end());
		for (std::size_t Index = 0; Index < Fields.size(); ++Index)
		{
			const auto& F = Fields[Index];
			const auto* Float = std::get_if<double>(&F.Value);
			if (!F.Id.IsValid() || F.Name.empty() || F.Name.find_first_of("\t\r\n") != std::string::npos
				|| (Float && !std::isfinite(*Float))
				|| (Index != 0 && !(Fields[Index - 1] < F)))
			{
				return false;
			}
		}
		return true;
	}

private:
	static bool SamePlacement(const FTransformComponent& A, const FTransformComponent& B)
	{
		const auto Equal = [](FVec3 X, FVec3 Y) { return X.X == Y.X && X.Y == Y.Y && X.Z == Y.Z; };
		return Equal(A.Position, B.Position) && Equal(A.RotationEuler, B.RotationEuler) && Equal(A.Scale, B.Scale);
	}
};

enum class EObservationStatusType { Available, Expired, NotCommitted, WrongWorld, Invalid, Busy };

/// A single producer publishes monotonic steps; readers can hold a complete immutable
/// frame. Never overwrite an outstanding reader or retain an unbounded version chain.
class FWorldHistory
{
public:
	using FSnapshot = std::shared_ptr<const FWorldObservation>;

	FWorldHistory(FEntityGuid InWorld, std::size_t Capacity) : World(InWorld), Slots(Capacity) {}

	[[nodiscard]] EObservationStatusType Publish(FWorldObservation Observation)
	{
		if (!World.IsValid() || Slots.empty() || !Observation.Canonicalize())
		{
			return EObservationStatusType::Invalid;
		}
		FSnapshot Previous;
		{
			std::lock_guard Lock(Mutex);
			if (Observation.Step != Next)
			{
				return EObservationStatusType::Invalid;
			}
			if (Next != 0)
			{
				Previous = Slots[(Next - 1) % Slots.size()];
			}
		}
		Observation.Events.clear();
		MakeEvents(Observation, Previous.get());
		Previous.reset();
		const auto Ready = std::make_shared<const FWorldObservation>(std::move(Observation));
		FSnapshot Retire;
		{
			std::lock_guard Lock(Mutex);
			if (Ready->Step != Next)
			{
				return EObservationStatusType::Invalid;
			}
			auto& Slot = Slots[Next % Slots.size()];
			if (Slot && Slot.use_count() != 1)
			{
				return EObservationStatusType::Busy;
			}
			Retire.swap(Slot);
			Slot = Ready;
			++Next;
		}
		return EObservationStatusType::Available;
	}

	[[nodiscard]] EObservationStatusType Read(FEntityGuid Instance, std::uint64_t Step, FSnapshot& Out) const
	{
		Out.reset();
		std::lock_guard Lock(Mutex);
		if (Instance != World)
		{
			return EObservationStatusType::WrongWorld;
		}
		if (Step >= Next)
		{
			return EObservationStatusType::NotCommitted;
		}
		const auto& Slot = Slots[Step % Slots.size()];
		if (Slot->Step != Step)
		{
			return EObservationStatusType::Expired;
		}
		Out = Slot;
		return EObservationStatusType::Available;
	}

	/// The host supplies its own permission set. No diagnostic pointer or unfiltered
	/// event stream is returned to a player, and a hidden parent cannot be identified.
	[[nodiscard]] EObservationStatusType Perceive(FEntityGuid Instance, std::uint64_t Step,
		std::span<const FEntityGuid> Allowed, std::vector<FObservedField>& Out) const
	{
		Out.clear();
		FSnapshot Snapshot;
		const auto Status = Read(Instance, Step, Snapshot);
		if (Snapshot)
		{
			for (auto Id : Allowed)
			{
				for (const auto& Field : Snapshot->Find(Id))
				{
					if (Field.Name.starts_with("position.") || Field.Name.starts_with("rotation.")
						|| Field.Name.starts_with("scale."))
					{
						Out.push_back(Field);
					}
				}
			}
		}
		return Status;
	}

private:
	static void MakeEvents(FWorldObservation& Current, const FWorldObservation* Previous)
	{
		std::span<const FObservedField> Before;
		if (Previous)
		{
			Before = Previous->Fields;
		}
		std::span<const FObservedField> After(Current.Fields);
		while (!Before.empty() || !After.empty())
		{
			const auto Id = Before.empty() ? After.front().Id : After.empty() ? Before.front().Id
				: (std::min)(Before.front().Id, After.front().Id);
			const auto Take = [Id](std::span<const FObservedField>& Values)
			{
				std::size_t Size = 0;
				while (Size < Values.size() && Values[Size].Id == Id)
				{
					++Size;
				}
				const auto Group = Values.first(Size);
				Values = Values.subspan(Size);
				return Group;
			};
			const auto Old = Take(Before);
			const auto New = Take(After);
			if (!std::ranges::equal(Old, New))
			{
				Current.Events.push_back({ Id, Old.empty() ? EWorldEventType::Created :
					New.empty() ? EWorldEventType::Destroyed : EWorldEventType::Changed });
			}
		}
	}

	FEntityGuid World;
	std::vector<FSnapshot> Slots;
	std::uint64_t Next = 0;
	mutable std::mutex Mutex;
};

} // namespace Maho
