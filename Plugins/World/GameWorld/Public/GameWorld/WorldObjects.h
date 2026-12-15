/// @file Logical-object index for one loaded world. Mutations run on the simulation thread
/// between structural barriers. A part handle is transient; only the logical GUID is published.
#pragma once

#include <GameWorld/IGameWorld.h>
#include <GameWorld/WorldPartDirectory.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// Project a unit quaternion onto the standard world transform's XYZ angles.
[[nodiscard]] inline FVec3 WorldRotationEuler(FQuat Q) noexcept
{
	// Shoemake, Graphics Gems IV, EulerAngles.c: extract Rz * Ry * Rx from
	// the rotated basis columns, fixing Z to zero at the pitch singularity.
	const auto X = Q.RotateVector({ 1, 0, 0 });
	const auto Y = Q.RotateVector({ 0, 1, 0 });
	const auto Z = Q.RotateVector({ 0, 0, 1 });
	const float Cy = std::sqrt(X.X * X.X + X.Y * X.Y);
	return {
		Cy > KMathEpsilon ? std::atan2(Y.Z, Z.Z) : std::atan2(-Z.Y, Y.Y),
		std::atan2(-X.Z, Cy), Cy > KMathEpsilon ? std::atan2(X.Y, X.X) : 0.0f };
}

// A hierarchy stores TRS, not general affine matrices. Match the no-shear
// convention of Unreal FTransform::Multiply. In particular, a rotated child of
// a non-uniformly scaled parent inherits component-wise scale; the unrepresentable
// shear of matrix multiplication is deliberately excluded from the contract.
[[nodiscard]] inline FTransformComponent ComposeWorldTransform(const FTransformComponent& Parent,
	const FTransformComponent& Local)
{
	const auto Product = [](FVec3 A, FVec3 B) { return FVec3{ A.X * B.X, A.Y * B.Y, A.Z * B.Z }; };
	const auto ParentQ = FQuat::FromEulerXYZ(Parent.RotationEuler);
	const auto Offset = ParentQ.RotateVector(Product(Parent.Scale, Local.Position));
	const auto Q = (ParentQ * FQuat::FromEulerXYZ(Local.RotationEuler)).Normalized();
	return { Parent.Position + Offset, WorldRotationEuler(Q), Product(Parent.Scale, Local.Scale) };
}

struct FLogicalObject
{
	FEntityGuid Id;
	std::string Name;
	std::vector<FEntity> Parts;
	FEntityGuid Parent;
	FTransformComponent Local;
	std::vector<FEntityGuid> Children;
};

class FWorldObjects
{
public:
	FWorldObjects() = default;
	FWorldObjects(FWorldObjects&&) = default;
	FWorldObjects& operator=(FWorldObjects&&) = default;

	// Owners borrow addresses of stable std::map nodes. Rebuild them on
	// copy and leave the transient transform staging buffer behind.
	FWorldObjects(const FWorldObjects& Other)
		: Objects(Other.Objects), Names(Other.Names), SpawnSequence(Other.SpawnSequence)
	{
		for (const auto& Pair : Objects)
		{
			for (const auto Part : Pair.second.Parts)
			{
				(void)Owners.Add(Part, Pair.second);
			}
		}
	}

	FWorldObjects& operator=(const FWorldObjects& Other)
	{
		if (this != &Other)
		{
			*this = FWorldObjects(Other);
		}
		return *this;
	}

	// Handles and aliases expire together. Keep the monotonic spawn counter for
	// the entire run so a reload cannot accidentally resurrect a former GUID.
	void Clear()
	{
		Pending.clear();
		Owners.Clear();
		Names.clear();
		Objects.clear();
	}

	[[nodiscard]] const auto& Ordered() const { return Objects; }

	[[nodiscard]] const FLogicalObject* Find(FEntityGuid Id) const
	{
		const auto It = Objects.find(Id);
		return It == Objects.end() ? nullptr : &It->second;
	}

	[[nodiscard]] const FLogicalObject* Find(std::string_view Name) const
	{
		const auto It = Names.find(Name);
		return It == Names.end() ? nullptr : Find(It->second);
	}

	[[nodiscard]] const FLogicalObject* Find(FEntity Part) const
	{
		return Owners.Find(Part);
	}

	/// Reacquire the logical row for one exclusive step. Only the GUID and
	/// generation-checked primary handle survive between steps. Even reimporting
	/// the same GUID cannot redirect an active session to a replacement object.
	[[nodiscard]] const FLogicalObject* ResolveRoot(FEntityGuid Id, FEntity Primary) const
	{
		const auto* Object = Owners.Find(Primary);
		return Object && Object->Id == Id && !Object->Parent.IsValid() && Object->Parts.front() == Primary
			? Object : nullptr;
	}

	[[nodiscard]] bool Add(const IGameWorld& World, FEntityGuid Id, std::string Name, std::vector<FEntity> Parts)
	{
		if (!Id.IsValid() || Objects.contains(Id) || Parts.empty() || (!Name.empty() && Names.contains(Name)))
		{
			return false;
		}
		const auto It = Objects.emplace(Id, FLogicalObject{ Id, std::move(Name), std::move(Parts), {}, {}, {} }).first;
		const auto& Object = It->second;
		std::size_t Added = 0;
		const auto Rollback = [&]()
		{
			while (Added > 0)
			{
				Owners.Remove(Object.Parts[--Added]);
			}
			Objects.erase(It);
		};
		try
		{
			for (const auto Entity : Object.Parts)
			{
				if (!World.IsAlive(Entity) || !Owners.Add(Entity, Object))
				{
					Rollback();
					return false;
				}
				++Added;
			}
			if (!Object.Name.empty())
			{
				Names.emplace(Object.Name, Id);
			}
		}
		catch (...)
		{
			Rollback();
			throw;
		}
		return true;
	}

	[[nodiscard]] bool AddSpawn(IGameWorld& World, std::string Name, FEntity Entity)
	{
		// Sequence belongs to the run. Recycling a slot or a name never reuses a spawn identity.
		const auto Id = FEntityGuid::FromName("maho.spawn/1", ++SpawnSequence);
		// These are run-local entities. Registering every spawn in the persistent
		// import table would retain one dead entry per destruction until world unload.
		return Add(World, Id, std::move(Name), { Entity });
	}

	/// Validate every part before the first mutation so a stale child cannot leave
	/// half a door moved. Ungrouped handles retain the single-entity API.
	template<class T, class F>
	bool Edit(IGameWorld& World, FEntity Entity, F Apply)
	{
		const auto* Object = Find(Entity);
		const auto Parts = Object ? std::span<const FEntity>(Object->Parts) : std::span<const FEntity>(&Entity, 1);
		auto& Registry = *World.GetRegistry();
		if (!HasAll<T>(Registry, Parts))
		{
			return false;
		}
		for (const auto Part : Parts)
		{
			Apply(*Registry.GetComponent<T>(Part));
		}
		return true;
	}

	/// Resolved references are borrowed only until the next structural change.
	/// Each distinct root supplies its final position and rotation for this step.
	struct FRootPose
	{
		const FLogicalObject& Root;
		FVec3 Position;
		FVec3 RotationEuler;
	};

	/// Validate all parts and expand the affected subtrees once before writing
	/// anything. Local scales and each root part's existing scale are preserved.
	bool SetRootPoses(IECSRegistry& Registry, std::span<const FRootPose> Poses)
	{
		Pending.clear();
		for (const auto& Pose : Poses)
		{
			if (Pose.Root.Parent.IsValid() || !HasAll<FTransformComponent>(Registry, Pose.Root.Parts))
			{
				return false;
			}
			if (!Pose.Root.Children.empty())
			{
				const auto* T = std::as_const(Registry).GetComponent<FTransformComponent>(Pose.Root.Parts.front());
				if (!StageChildren(Registry, Pose.Root, { Pose.Position, Pose.RotationEuler, T->Scale }))
				{
					return false;
				}
			}
		}
		if (!StageDescendants(Registry))
		{
			return false;
		}
		for (const auto& Pose : Poses)
		{
			for (auto Part : Pose.Root.Parts)
			{
				auto* T = Registry.GetComponent<FTransformComponent>(Part);
				T->Position = Pose.Position;
				T->RotationEuler = Pose.RotationEuler;
			}
		}
		CommitDescendants(Registry);
		return true;
	}

	/// Attach using an explicit local transform. Validate the chain before linking;
	/// parent-relative values use the same convention as GameWorld::SpawnPrefab.
	bool Attach(IGameWorld& World, FEntity Child, FEntity Parent, const FTransformComponent& Local)
	{
		const auto* C = Find(Child);
		const auto* P = Find(Parent);
		if (!C || !P)
		{
			return false;
		}
		for (auto* Ancestor = P; Ancestor; Ancestor = Find(Ancestor->Parent))
		{
			if (Ancestor == C)
			{
				return false;
			}
		}
		auto& Registry = *World.GetRegistry();
		if (!StageAttachment(Registry, *C, *P, Local))
		{
			return false;
		}
		auto& Node = Objects.at(C->Id);
		auto& Children = Objects.at(P->Id).Children;
		if (Node.Parent == P->Id)
		{
			// Reattach at the end as before. Erasing first leaves enough capacity.
			std::erase(Children, Node.Id);
			Children.push_back(Node.Id);
		}
		else
		{
			// Grow the destination before unlinking. No structural changes or
			// observers can intervene during this exclusive commit.
			Children.push_back(Node.Id);
			Detach(Node);
			Node.Parent = P->Id;
		}
		Node.Local = Local;
		CommitDescendants(Registry);
		return true;
	}

	/// Iterative parent-first traversal. Work scales with the affected subtree.
	bool Propagate(IGameWorld& World, FEntity Changed)
	{
		const auto* Root = Find(Changed);
		if (!Root || Root->Children.empty())
		{
			return true;
		}
		Pending.clear();
		auto& Registry = *World.GetRegistry();
		const auto* Parent = std::as_const(Registry).GetComponent<FTransformComponent>(Root->Parts.front());
		if (!Parent || !StageChildren(Registry, *Root, *Parent) || !StageDescendants(Registry))
		{
			return false;
		}
		CommitDescendants(Registry);
		return true;
	}

	bool SetVector(IGameWorld& World, FEntity Entity, FVec3 FTransformComponent::*Field, FVec3 Value)
	{
		const auto* Object = Find(Entity);
		if (!Object)
		{
			return Edit<FTransformComponent>(World, Entity, [&](auto& T) { T.*Field = Value; });
		}
		auto& Registry = *World.GetRegistry();
		if (Object->Parent.IsValid())
		{
			auto Local = Object->Local;
			Local.*Field = Value;
			const auto* Parent = Find(Object->Parent);
			if (!Parent || !StageAttachment(Registry, *Object, *Parent, Local))
			{
				return false;
			}
			Objects.at(Object->Id).Local = Local;
		}
		else
		{
			if (!HasAll<FTransformComponent>(Registry, Object->Parts))
			{
				return false;
			}
			Pending.clear();
			if (!Object->Children.empty())
			{
				auto Candidate = *std::as_const(Registry).GetComponent<FTransformComponent>(Object->Parts.front());
				Candidate.*Field = Value;
				if (!StageChildren(Registry, *Object, Candidate) || !StageDescendants(Registry))
				{
					return false;
				}
			}
			for (const auto Part : Object->Parts)
			{
				Registry.GetComponent<FTransformComponent>(Part)->*Field = Value;
			}
		}
		CommitDescendants(Registry);
		return true;
	}

	bool Destroy(IGameWorld& World, FEntity Entity)
	{
		const auto* Node = Find(Entity);
		if (!Node)
		{
			return World.DestroyEntity(Entity);
		}
		for (const auto Part : Node->Parts)
		{
			if (!World.IsAlive(Part))
			{
				return false;
			}
		}
		for (const auto Part : Node->Parts)
		{
			if (!World.DestroyEntity(Part))
			{
				return false;
			}
			Owners.Remove(Part);
		}
		// Orphan children in place, preserving their last world transform.
		for (auto Id : Node->Children)
		{
			auto& Child = Objects.at(Id);
			Child.Parent = {};
			Child.Local = {};
		}
		Detach(*Node);
		Names.erase(Node->Name);
		const auto Id = Node->Id;
		Objects.erase(Id);
		return true;
	}

private:
	friend class FSpatialObjectBridge;

	template<class T>
	static bool HasAll(const IECSRegistry& Registry, std::span<const FEntity> Parts)
	{
		// HasComponent checks the entity generation as well as column presence.
		for (const auto Part : Parts)
		{
			if (!Registry.HasComponent<T>(Part))
			{
				return false;
			}
		}
		return !Parts.empty();
	}

	struct FPlacement
	{
		const FLogicalObject* Object;
		FTransformComponent Transform;
	};

	bool StageAttachment(const IECSRegistry& Registry, const FLogicalObject& Child,
		const FLogicalObject& Parent, const FTransformComponent& Local)
	{
		Pending.clear();
		if (!HasAll<FTransformComponent>(Registry, Parent.Parts)
			|| !HasAll<FTransformComponent>(Registry, Child.Parts))
		{
			return false;
		}
		const auto* Transform = Registry.GetComponent<FTransformComponent>(Parent.Parts.front());
		Pending.push_back({ &Child, ComposeWorldTransform(*Transform, Local) });
		return StageDescendants(Registry);
	}

	bool StageChildren(const IECSRegistry& Registry, const FLogicalObject& Parent,
		const FTransformComponent& Transform)
	{
		for (const auto Id : Parent.Children)
		{
			const auto* Child = Find(Id);
			if (!Child || !HasAll<FTransformComponent>(Registry, Child->Parts))
			{
				return false;
			}
			Pending.push_back({ Child, ComposeWorldTransform(Transform, Child->Local) });
		}
		return true;
	}

	bool StageDescendants(const IECSRegistry& Registry)
	{
		// Breadth-first, one growing work list. Copy the current placement before
		// pushing children because a first-time capacity increase may move it.
		for (std::size_t Index = 0; Index < Pending.size(); ++Index)
		{
			const auto Placement = Pending[Index];
			if (!StageChildren(Registry, *Placement.Object, Placement.Transform))
			{
				return false;
			}
		}
		return true;
	}

	void CommitDescendants(IECSRegistry& Registry)
	{
		for (const auto& Placement : Pending)
		{
			for (const auto Part : Placement.Object->Parts)
			{
				*Registry.GetComponent<FTransformComponent>(Part) = Placement.Transform;
			}
		}
		Pending.clear();
	}

	void Detach(const FLogicalObject& Child)
	{
		if (Child.Parent.IsValid())
		{
			std::erase(Objects.at(Child.Parent).Children, Child.Id);
		}
	}

	std::map<FEntityGuid, FLogicalObject> Objects;
	std::map<std::string, FEntityGuid, std::less<>> Names;
	WorldDetail::FPartDirectory Owners;
	std::vector<FPlacement> Pending;
	std::uint64_t SpawnSequence = 0;
};

} // namespace Maho
