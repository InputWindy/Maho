/// A deployment owns one isolated, published ECS registry. See
/// docs/RENDER_PROXY_ARCHITECTURE.md and docs/ue_distill/RenderGpuScene.md.
#pragma once

#include <ProjectImporter/RenderGpuSceneCatalog.h>
#include <ECS/EntityPublication.h>
#include <GameWorld/IGameWorld.h>
#include <SceneMirror/ISceneMirror.h>

#include <new>
#include <stdexcept>
#include <utility>

namespace Maho
{
/// A hot row refers to an immutable catalog. The legacy fixed-size material
/// fields and RenderKit mesh index have no meaning for a virtual mesh.
struct FRenderGpuSceneReference
{
	std::uint32_t Instance{}, BindingSet{};
};

struct FRenderGpuSceneDelta
{
	GpuScene::FBatch Batch;
	FChangeCursor Before{}, Upper{};
	std::size_t First{}, Second{}, Chunks{}, Rows{};

private:
	friend class FRenderGpuSceneWorld;
	std::uint64_t Ticket{};
};

/// Single host owner. The loaded revision, previous registry and runtime must
/// outlive this object. Create/destroy and write only at quiescent boundaries.
/// Between PublishChanges and the CPU submit join no writer or switch is legal.
/// The GPU keeps its own versioned table and never borrows ECS addresses.
class FRenderGpuSceneWorld final
{
	using U32 = std::uint32_t;

public:
	FRenderGpuSceneWorld() = default;
	FRenderGpuSceneWorld(const FRenderGpuSceneWorld&) = delete;
	FRenderGpuSceneWorld& operator=(const FRenderGpuSceneWorld&) = delete;
	~FRenderGpuSceneWorld() { Release(); }

	[[nodiscard]] bool Open(const FLoadedRenderScene& Scene, std::size_t JournalCapacity,
		std::string& Error, std::span<const FRenderGpuSceneBinding> Extra = {})
	{
		if (Registry || !JournalCapacity) { Error = "invalid GPU world lifetime or journal capacity"; return false; }
		World = GetGameWorld();
		Ecs = GetECSService();
		Mirror = GetSceneMirror();
		if (!World || !Ecs || !Mirror || Mirror->GetActiveScene() || !World->GetRegistry())
		{
			Error = "GPU world requires an idle game world and scene mirror";
			return false;
		}
		try
		{
			Previous = World->GetRegistry();
			Registry = Ecs->CreateRegistry(Scene.Index.WorldName);
			if (!Registry || !Registry->ConfigureChanges(JournalCapacity))
				return AbortOpen(Error, "cannot start GPU world registry");
			// The journal allocates non-repeating sessions across all registries
			// in this runtime. Pin this one for the entire resource registration,
			// independently of any later changes to the journal or its capacity.
			Registration = Registry->ReadChanges({}).Upper.Session;
			if (!BuildRenderGpuSceneCatalog(Scene, Registration, Extra, Catalog, Error))
			{
				Release();
				return false;
			}
			Index = &Scene.Index;
			ExtraOwners.clear();
			for (const auto& B : Extra) ExtraOwners.push_back(B.Instance);
			if (!World->SetActiveRegistry(Registry)) return AbortOpen(Error, "cannot activate GPU world");
			for (U32 I = 0; I < Index->Instances.size(); ++I)
			{
				if (!Spawn(I)) return AbortOpen(Error, "cannot register GPU instance " + Index->Instances[I].Desc.InstanceId);
			}
			if (!Registry->PublishChanges() || Registry->ReadChanges({}).Upper.Session != Registration)
				return AbortOpen(Error, "cannot publish GPU world");
			return true;
		}
		catch (const std::bad_alloc&) { return AbortOpen(Error, "GPU world allocation failed"); }
		catch (const std::length_error&) { return AbortOpen(Error, "GPU world capacity exceeded"); }
	}

	[[nodiscard]] const GpuScene::FCatalog& GetCatalog() const noexcept { return Catalog; }
	[[nodiscard]] std::uint64_t GetRegistrationGeneration() const noexcept { return Registration; }
	[[nodiscard]] IECSRegistry& GetRegistry() noexcept { return *Registry; }
	[[nodiscard]] const IECSRegistry& GetRegistry() const noexcept { return *Registry; }
	[[nodiscard]] FChangeCursor GetCursor() const noexcept { return Cursor; }

	/// Stable ordinals refer to the same MSI1 records even when their rows
	/// are absent. EntityId can be shared or empty, so it is never the lookup key.
	[[nodiscard]] FEntity GetEntity(U32 Instance) const noexcept
	{
		FEntity Entity{};
		if (Registry && Instance < Index->Instances.size()
			&& World->FindEntityByGuid(Index->Instances[Instance].InstanceGuid, Entity)
			&& Registry->IsAlive(Entity)) return Entity;
		return {};
	}

	/// Mutations are pending until the host has finished its batch of writers
	/// and called GetRegistry().PublishChanges().
	[[nodiscard]] bool Spawn(U32 Instance)
	{
		if (!Writable() || Instance >= Index->Instances.size()) return false;
		const auto& Row = Index->Instances[Instance];
		FEntity Existing{};
		if (World->FindEntityByGuid(Row.InstanceGuid, Existing)) return false;
		const auto& D = Row.Desc;
		FMeshRenderComponent Mesh;
		Mesh.MeshId = KInvalidMeshId;
		Mesh.bVisible = !D.bBlockout && !D.bBackdrop;
		Mesh.bCastShadow = D.bCastShadow;
		const auto Entity = Registry->CreateEntity(FTransformComponent{ D.Position, D.RotationEuler, D.Scale },
			Mesh, FRenderGpuSceneReference{ Instance, Instance });
		if (!Entity.IsValid()) return false;
		if (World->RegisterEntityGuid(Entity, Row.InstanceGuid)) return true;
		(void)Registry->DestroyEntity(Entity);
		return false;
	}

	[[nodiscard]] bool Remove(U32 Instance)
	{
		return Writable() && Registry->DestroyEntity(GetEntity(Instance));
	}

	/// [0,N) addresses the N original binding sets. N+k addresses Extra[k].
	[[nodiscard]] bool SetBinding(U32 Instance, U32 BindingSet)
	{
		if (!Writable() || !Owns(Instance, BindingSet)) return false;
		auto* Ref = Registry->GetComponent<FRenderGpuSceneReference>(GetEntity(Instance));
		if (!Ref || Ref->Instance != Instance) return false;
		Ref->BindingSet = BindingSet;
		return true;
	}

	/// Call inside FRenderSceneRead. Rows counts current entity lookups,
	/// including departures. Chunks counts full view blocks on rebuild or
	/// distinct ColumnIntent blocks expanded at this window's upper bound.
	/// ForceRebuild establishes a new baseline after replacing a consumer.
	[[nodiscard]] bool Prepare(FRenderGpuSceneDelta& Out, std::string& Error, bool ForceRebuild = false)
	{
		Error.clear();
		Pending = {};
		// Retain only scratch capacity. An unavailable window cannot look
		// like a valid empty rebuild to a later observer.
		auto Storage = std::move(Out.Batch.Changes);
		Storage.clear();
		Out = {};
		Out.Batch.Changes = std::move(Storage);
		const auto* View = Mirror ? Mirror->GetActiveScene() : nullptr;
		if (!View || !Registry || World->GetRegistry() != Registry)
		{
			Error = "GPU scene requires its active render read phase";
			return false;
		}
		const auto Window = Registry->ReadChanges(Cursor);
		if (Window.Status != EChangeStatusType::Ready && Window.Status != EChangeStatusType::Rebuild)
		{
			Error = "GPU world publication unavailable, status " + std::to_string(static_cast<unsigned>(Window.Status));
			return false;
		}
		if (Issued == UINT64_MAX) { Error = "GPU world ticket exhausted"; return false; }
		Out.Before = Cursor;
		Out.Upper = Window.Upper;
		Out.First = Window.First.size();
		Out.Second = Window.Second.size();
		Out.Chunks = Out.Rows = 0;
		Out.Batch.Session = Window.Upper.Session;
		Out.Batch.Rebuild = ForceRebuild || Window.Status == EChangeStatusType::Rebuild;
		try
		{
			if (Out.Batch.Rebuild ? Rebuild(*View, Out) : Increment(Window, Out))
			{
				Out.Ticket = ++Issued;
				Pending = Window.Upper;
				PendingFrame = View->FrameNumber;
				return true;
			}
			Error = "GPU scene reference or stable identity mismatch";
		}
		catch (const std::bad_alloc&) { Error = "GPU scene change allocation failed"; }
		catch (const std::length_error&) { Error = "GPU scene change capacity exceeded"; }
		Out.Batch.Session = 0;
		Out.Batch.Changes.clear();
		return false;
	}

	/// Only after a successful queue receipt and the submit join, still inside
	/// the same read scope. For rejection discard the delta and Prepare again.
	[[nodiscard]] bool Commit(const FRenderGpuSceneDelta& Delta) noexcept
	{
		const auto* View = Mirror ? Mirror->GetActiveScene() : nullptr;
		if (!View || !Registry || World->GetRegistry() != Registry || PendingFrame != View->FrameNumber
			|| !Delta.Ticket || Delta.Ticket != Issued || Delta.Before != Cursor || Delta.Upper != Pending)
			return false;
		const auto Window = Registry->ReadChanges(Pending);
		if (Window.Status != EChangeStatusType::Ready || Window.Upper != Pending) return false;
		Cursor = Pending;
		Pending = {};
		return true;
	}

private:
	[[nodiscard]] bool Writable() const noexcept
	{
		return Registry && World->GetRegistry() == Registry && !Mirror->GetActiveScene();
	}

	void Release() noexcept
	{
		if (!Registry) return;
		if (World->GetRegistry() == Registry) (void)World->SetActiveRegistry(Previous);
		(void)Ecs->DestroyRegistry(Registry);
		Registry = nullptr;
		Registration = 0;
		Index = nullptr;
		Catalog = {};
		ExtraOwners.clear();
	}

	bool AbortOpen(std::string& Error, std::string Reason)
	{
		Release();
		Error = std::move(Reason);
		return false;
	}

	bool Owns(U32 Instance, U32 BindingSet) const noexcept
	{
		const auto Count = Catalog.Instances.size();
		if (Instance >= Count || BindingSet >= Catalog.BindingSets.size()) return false;
		return BindingSet < Count ? Instance == BindingSet : Instance == ExtraOwners[BindingSet - Count];
	}

	/// Only the reference component and the two published columns are hot.
	/// The immutable GUID directory detects stale or misassigned references.
	bool Append(FRenderGpuSceneDelta& Out, FEntity Entity, const FTransformComponent* Pose,
		const FMeshRenderComponent* Mesh, bool ResetHistory) const
	{
		++Out.Rows;
		const auto* Ref = std::as_const(*Registry).GetComponent<FRenderGpuSceneReference>(Entity);
		if (!Ref || !Pose || !Mesh)
		{
			if (!Out.Batch.Rebuild)
			{
				auto& Removed = Out.Batch.Changes.emplace_back();
				Removed.EntityIndex = Entity.Index;
				Removed.EntityGeneration = Entity.Generation;
				Removed.Removed = true;
			}
			return true;
		}
		if (!Owns(Ref->Instance, Ref->BindingSet) || GetEntity(Ref->Instance) != Entity
			|| Mesh->MeshId != KInvalidMeshId) return false;
		auto& Change = Out.Batch.Changes.emplace_back();
		Change.EntityIndex = Entity.Index;
		Change.EntityGeneration = Entity.Generation;
		Change.Instance = Ref->Instance;
		Change.BindingSet = Ref->BindingSet;
		Change.Position = Pose->Position;
		Change.RotationEuler = Pose->RotationEuler;
		Change.Scale = Pose->Scale;
		Change.Visible = Mesh->bVisible;
		Change.CastShadow = Mesh->bCastShadow;
		Change.ResetHistory = ResetHistory;
		return true;
	}

	bool Rebuild(const FRenderSceneView& View, FRenderGpuSceneDelta& Out) const
	{
		Out.Chunks = View.Chunks.size();
		Out.Batch.Changes.reserve(Registry->GetEntityCount());
		for (const auto& Chunk : View.Chunks)
		{
			for (std::size_t I = 0; I < Chunk.Entities.size(); ++I)
				if (!Append(Out, Chunk.Entities[I], &Chunk.Transforms[I], &Chunk.Meshes[I], true)) return false;
		}
		return true;
	}

	struct FDirty
	{
		FEntity Entity;
		bool Reset;
	};

	// Borrow only the window's ordered spans. Historical locations never point
	// at live component values. Structural events also cover moved tail rows.
	void Collect(std::span<const FEntityChange> Records)
	{
		using Type = EEntityChangeType;
		for (const auto& R : Records)
		{
			const bool Relevant = R.Component == TypeToken<FTransformComponent>()
				|| R.Component == TypeToken<FMeshRenderComponent>()
				|| R.Component == TypeToken<FRenderGpuSceneReference>();
			if (R.Type == Type::ColumnIntent)
			{
				if (Relevant) Columns.push_back(R.After);
			}
			else if (Relevant || R.Type != Type::WriteIntent)
			{
				Dirty.push_back({ R.Entity, Relevant && R.Type == Type::Removed });
			}
		}
	}

	bool Increment(const FChangeWindow& Window, FRenderGpuSceneDelta& Out)
	{
		if (Window.First.empty() && Window.Second.empty()) return true;
		Dirty.clear();
		Columns.clear();
		Collect(Window.First);
		Collect(Window.Second);
		const auto ChunkKey = [](FChangeLocation L) { return std::pair{ L.ArchetypeId, L.ChunkIndex }; };
		std::ranges::sort(Columns, {}, ChunkKey);
		for (std::size_t I = 0; I < Columns.size(); ++I)
		{
			if (I && ChunkKey(Columns[I]) == ChunkKey(Columns[I - 1])) continue;
			++Out.Chunks;
			for (const auto Entity : Registry->ResolveChangedChunk(Window.Upper, Columns[I]))
				Dirty.push_back({ Entity, false });
		}
		std::ranges::sort(Dirty, {}, [](const FDirty& D) { return std::pair{ D.Entity.Index, D.Entity.Generation }; });
		const IECSRegistry& Source = *Registry;
		for (std::size_t I = 0; I < Dirty.size();)
		{
			const auto Entity = Dirty[I].Entity;
			bool Reset = false;
			do { Reset |= Dirty[I++].Reset; } while (I < Dirty.size() && Dirty[I].Entity == Entity);
			if (!Append(Out, Entity, Source.GetComponent<FTransformComponent>(Entity),
				Source.GetComponent<FMeshRenderComponent>(Entity), Reset)) return false;
		}
		return true;
	}

	IGameWorld* World{};
	IECSService* Ecs{};
	ISceneMirror* Mirror{};
	IECSRegistry* Previous{};
	IECSRegistry* Registry{};
	const FRenderSceneIndex* Index{};
	GpuScene::FCatalog Catalog;
	std::vector<U32> ExtraOwners;
	FChangeCursor Cursor{}, Pending{};
	std::uint64_t Registration{}, Issued{}, PendingFrame{};
	std::vector<FChangeLocation> Columns;
	std::vector<FDirty> Dirty;
};
} // namespace Maho
