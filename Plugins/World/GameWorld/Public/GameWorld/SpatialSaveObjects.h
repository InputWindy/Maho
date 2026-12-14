/// @file Bridge between a persistent logical directory and one resident ECS world.
#pragma once

#include <GameWorld/SpatialSave.h>
#include <GameWorld/WorldObjects.h>

namespace Maho
{

class FSpatialObjectBridge
{
public:
	/// Called at a structural barrier, before eviction. The caller supplies the
	/// changed GUIDs including propagated children. A missing source is an error,
	/// never an implicit deletion. Optional project data is staged with each pose.
	template<class F>
	[[nodiscard]] static bool Capture(FSpatialSaveDirectory& Directory, const FWorldObjects& Objects,
		const IECSRegistry& Registry, const FWorldOriginState& Origin, std::span<const FEntityGuid> Changed, F Store)
	{
		if (Changed.empty()) { return true; }
		std::vector<FSpatialObjectState> Values;
		Values.reserve(Changed.size());
		for (const auto Id : Changed)
		{
			const auto* Object = Objects.Find(Id);
			if (!Object || Object->Parts.empty()) { return false; }
			auto& Row = Values.emplace_back();
			if (const auto Previous = Directory.Find(Id))
			{
				Row.References = Previous->References;
				Row.WeakReferences = Previous->WeakReferences;
				Row.State = Previous->State;
			}
			Row.Id = Id;
			Row.Parent = Object->Parent;
			if (Row.Parent.IsValid()) { Row.Local = Object->Local; }
			for (std::size_t Index = 0; Index < Object->Parts.size(); ++Index)
			{
				const auto* T = Registry.GetComponent<FTransformComponent>(Object->Parts[Index]);
				FSpatialPartPose Pose;
				if (!T || !TryWorldAbsolute(Origin, T->Position, Pose.Position)) { return false; }
				Pose.RotationEuler = T->RotationEuler;
				Pose.Scale = T->Scale;
				if (Index == 0)
				{
					Row.Position = Pose.Position;
					Row.RotationEuler = Pose.RotationEuler;
					Row.Scale = Pose.Scale;
				}
				else if (!Row.ExtraParts.empty() || Pose != Row.Pose())
				{
					if (Row.ExtraParts.empty()) { Row.ExtraParts.resize(Index - 1, Row.Pose()); }
					Row.ExtraParts.push_back(Pose);
				}
			}
			if (!TryWorldCell(Directory.Grid(), Row.Position, Row.Cell) || !Store(Id, Row.State))
			{
				return false;
			}
		}
		return Directory.Apply(Values);
	}

	[[nodiscard]] static bool Capture(FSpatialSaveDirectory& Directory, const FWorldObjects& Objects,
		const IECSRegistry& Registry, const FWorldOriginState& Origin, std::span<const FEntityGuid> Changed)
	{
		return Capture(Directory, Objects, Registry, Origin, Changed, [](auto, auto&) { return true; });
	}

	/// Rebind an explicitly populated resident set in authored part order.
	/// Every resident child requires its parent here. Other logical rows remain unloaded.
	/// All narrowing, identity checks and allocations precede the first ECS write.
	[[nodiscard]] static bool RestoreResident(const FSpatialSaveDirectory& Directory, FWorldObjects& Objects,
		IECSRegistry& Registry, const FWorldOriginState& Origin)
	{
		struct FPlacement
		{
			FLogicalObject* Object;
			const FSpatialObjectState* Row;
			std::vector<FEntityGuid> Children;
		};
		std::vector<FPlacement> Nodes;
		std::vector<std::pair<FEntity, FTransformComponent>> Parts;
		Nodes.reserve(Objects.Objects.size());
		for (auto& [Id, Object] : Objects.Objects)
		{
			const auto Row = Directory.Find(Id);
			if (!Row || Object.Parts.empty() || (Row->Parent.IsValid() && !Objects.Find(Row->Parent))
				|| (!Row->ExtraParts.empty() && Row->ExtraParts.size() != Object.Parts.size() - 1))
			{
				return false;
			}
			auto& Node = Nodes.emplace_back(FPlacement{ &Object, Row.get(), {} });
			Directory.ForEachChild(Id, [&](FEntityGuid Child)
			{
				if (Objects.Find(Child)) { Node.Children.push_back(Child); }
			});
			for (std::size_t Index = 0; Index < Object.Parts.size(); ++Index)
			{
				const auto Part = Object.Parts[Index];
				const auto Pose = Index == 0 || Row->ExtraParts.empty() ? Row->Pose() : Row->ExtraParts[Index - 1];
				FTransformComponent T{ {}, Pose.RotationEuler, Pose.Scale };
				if (!Registry.HasComponent<FTransformComponent>(Part) || !TryWorldRelative(Origin, Pose.Position, T.Position))
				{
					return false;
				}
				Parts.emplace_back(Part, T);
			}
		}
		for (auto& Node : Nodes)
		{
			Node.Object->Parent = Node.Row->Parent;
			Node.Object->Local = Node.Row->Local;
			Node.Object->Children.swap(Node.Children);
		}
		for (const auto& [Part, Pose] : Parts)
		{
			*Registry.GetComponent<FTransformComponent>(Part) = Pose;
		}
		return true;
	}
};
} // namespace Maho
