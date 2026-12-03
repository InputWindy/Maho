/// @file
/// @brief Anonymous `GameWorld.dll`: the PROJECT-SPECIALIZED world built on top of the pure ECS data
///        container (`Plugins/ECS`, `IECSService` / `IECSRegistry`).
///
/// What it adds over the engine mechanism:
///   - it OWNS a default container (`"DefaultGameWorld"`) and tracks the ACTIVE one, so
///     `SetActiveRegistry` swaps the whole downstream (editor state <-> PIE <-> preview) in one call;
///   - it defines the project's `EGameWorldSystemPhase` order (Simulation -> PostSimulation) and
///     dispatches every registered `IGameWorldSystem` in it, flat, into the host's `FTaskSystem`;
///   - it turns an imported `FPrefabAsset` into entities with composed world transforms, resolving
///     GPU mesh / material / texture handles when `Asset` + `RenderKit` happen to be installed.
///
/// Dependency red lines:
///   - `Dependencies = { "ECS", "Asset", "StandardAssets", "Log" }` (runtime install order only).
///   - The build links header-only interface targets ONLY, so `dumpbin /DEPENDENTS GameWorld.dll`
///     shows `MahoCore.dll` + CRT + `KERNEL32` -- never a plugin `.lib`, and never `RenderKit`
///     (which is resolved at RUNTIME and is therefore OPTIONAL: a Vulkan-less CLI process still runs
///     the whole world, it simply gets no GPU handles).

#include <Archive/IArchive.h>
#include <Components/StandardComponents.h>
#include <Core/Module/Module.h>
#include <GameWorld/IGameWorld.h>
#include <Log/ILog.h>
#include <Reflect/IReflect.h>
#include <RenderKit/IRenderKit.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{

/// @brief Component-wise product of two scale vectors.
[[nodiscard]] Maho::FVec3 Hadamard(const Maho::FVec3& Left, const Maho::FVec3& Right) noexcept
{
	return Maho::FVec3{ Left.X * Right.X, Left.Y * Right.Y, Left.Z * Right.Z };
}

/// @brief Converts a path string into a native `std::filesystem::path`, WITHOUT ever throwing.
///
/// Two spellings can reach a public path parameter and both must work:
///   - UTF-8 (anything the engine built, e.g. `Paths->GetExecutableDir()`), for which
///     `path(std::string)` would decode the bytes in the process's ANSI code page and produce a
///     mojibake path -- i.e. "the file I just wrote does not exist";
///   - the process's own narrow encoding (a path handed in through `argv`), which is NOT valid UTF-8 and
///     makes MSVC's `u8string` constructor throw `system_error`.
/// So the UTF-8 constructor is tried first and a malformed sequence falls back to the narrow one.
[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view Text)
{
	const std::u8string Utf8(reinterpret_cast<const char8_t*>(Text.data()), Text.size());
	try
	{
		return std::filesystem::path(Utf8);
	}
	catch (const std::exception&)
	{
		return std::filesystem::path(std::string(Text));
	}
}

/// @brief The composed WORLD transform of one prefab node.
struct FComposedNode
{
	Maho::FVec3 Position      = { 0.0f, 0.0f, 0.0f };
	Maho::FVec3 RotationEuler = { 0.0f, 0.0f, 0.0f };
	Maho::FVec3 Scale         = { 1.0f, 1.0f, 1.0f };
};

/// @brief Resolves one prefab node's GPU-facing description (mesh id / base colour / albedo texture).
struct FResolvedSurface
{
	std::uint32_t        MeshId = Maho::KInvalidMeshId;
	Maho::FVec4          BaseColor = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	Maho::FRHITextureHandle AlbedoTexture{};
	/// @brief STABLE identities behind `MeshId` / `AlbedoTexture`, so a `.mscene` can persist them.
	Maho::FAssetGuid     MeshAssetGuid{};
	Maho::FAssetGuid     AlbedoAssetGuid{};

	[[nodiscard]] bool HasMesh() const noexcept { return MeshId != Maho::KInvalidMeshId; }
};

/// @brief The anonymous `GameWorld` module: `IModule` + the project `IGameWorld` service.
class FGameWorldModule final : public Maho::IModule, public Maho::IGameWorld
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override
	{
		Maho::IECSService* ECS = Maho::GetECSService();
		if (ECS == nullptr)
		{
			Maho::ReportError("GameWorld: IECSService is absent (ECS must be installed first)");
			return false;
		}

		// The project's home container: whatever the game drives when nobody switched worlds.
		DefaultRegistry = ECS->CreateRegistry("DefaultGameWorld");
		if (DefaultRegistry == nullptr)
		{
			Maho::ReportError("GameWorld: the ECS factory refused to create the default container");
			return false;
		}
		ActiveRegistry = DefaultRegistry;

		if (!Context.Services.Register<Maho::IGameWorld>(static_cast<Maho::IGameWorld*>(this)))
		{
			Maho::ReportError("GameWorld: failed to register the IGameWorld service");
			(void)ECS->DestroyRegistry(DefaultRegistry);
			DefaultRegistry = nullptr;
			ActiveRegistry  = nullptr;
			return false;
		}

		MAHO_LOG_INFO("GameWorld", "project world ready (default container '{}', {} registries alive)",
			DefaultRegistry->GetName(), ECS->GetRegistryCount());

		// ── B2 / M1: the component + scene-document reflection metadata (OPTIONAL plugin) ──
		//
		// `GetReflectRegistry()` answers `nullptr` when `Reflect.dll` is not installed, and this plugin
		// never declares it as a module dependency: the world still starts and runs (and `SpawnPrefab`
		// still works) in a process with no reflection at all. What reflection buys here is the `.mscene`
		// format: `SaveSceneToString` serializes `FSceneDocument` through `IArchiveService`, which reads
		// exactly these descriptors.
		//
		// Four records for the four STANDARD components, plus the two records that make up the document
		// itself. `FMeshRenderComponent::AlbedoTexture` is marked `bTransient` on purpose: it is a device
		// handle, so the codecs skip it in BOTH directions and the persistent identities
		// (`MeshAssetGuid` / `AlbedoAssetGuid`) are what travel.
		if (Maho::IReflectRegistry* Reflect = Maho::GetReflectRegistry())
		{
			const bool bTransform = Maho::TReflectTypeBuilder<Maho::FTransformComponent>(
										"FTransformComponent", 1)
										.FieldVec3("Position", &Maho::FTransformComponent::Position)
										.FieldVec3("RotationEuler", &Maho::FTransformComponent::RotationEuler)
										.FieldVec3("Scale", &Maho::FTransformComponent::Scale)
										.Register(*Reflect);

			const bool bVelocity = Maho::TReflectTypeBuilder<Maho::FVelocityComponent>(
									   "FVelocityComponent", 1)
									   .FieldVec3("LinearVelocity", &Maho::FVelocityComponent::LinearVelocity)
									   .FieldVec3("AngularVelocity", &Maho::FVelocityComponent::AngularVelocity)
									   .Register(*Reflect);

			const bool bMesh = Maho::TReflectTypeBuilder<Maho::FMeshRenderComponent>(
								   "FMeshRenderComponent", 1)
								   .Field("MeshId", &Maho::FMeshRenderComponent::MeshId)
								   .FieldVec4("BaseColor", &Maho::FMeshRenderComponent::BaseColor)
								   .Field("bVisible", &Maho::FMeshRenderComponent::bVisible)
								   // Runtime-only: a `FRHITextureHandle` is a device value, never a file value.
								   .Field("AlbedoTexture", &Maho::FMeshRenderComponent::AlbedoTexture,
									   { .bTransient = true })
								   .FieldGuid("MeshAssetGuid", &Maho::FMeshRenderComponent::MeshAssetGuid)
								   .FieldGuid("AlbedoAssetGuid",
									   &Maho::FMeshRenderComponent::AlbedoAssetGuid)
								   .Register(*Reflect);

			const bool bCamera = Maho::TReflectTypeBuilder<Maho::FCameraComponent>(
									 "FCameraComponent", 1)
									 .FieldVec3("Target", &Maho::FCameraComponent::Target)
									 .FieldVec3("Up", &Maho::FCameraComponent::Up)
									 .Field("FovYRadians", &Maho::FCameraComponent::FovYRadians)
									 .Field("NearZ", &Maho::FCameraComponent::NearZ)
									 .Field("FarZ", &Maho::FCameraComponent::FarZ)
									 .Field("bPrimary", &Maho::FCameraComponent::bPrimary)
									 .Register(*Reflect);

			const bool bRecord = Maho::TReflectTypeBuilder<Maho::FSceneEntityRecord>(
									 "FSceneEntityRecord", 1)
									 .Field("ComponentMask", &Maho::FSceneEntityRecord::ComponentMask)
									 .FieldStruct("Transform", &Maho::FSceneEntityRecord::Transform)
									 .FieldStruct("Velocity", &Maho::FSceneEntityRecord::Velocity)
									 .FieldStruct("Mesh", &Maho::FSceneEntityRecord::Mesh)
									 .FieldStruct("Camera", &Maho::FSceneEntityRecord::Camera)
									 .Register(*Reflect);

			const bool bDocument = Maho::TReflectTypeBuilder<Maho::FSceneDocument>("FSceneDocument", 1)
									   .Field("SchemaVersion", &Maho::FSceneDocument::SchemaVersion)
									   .Field("Name", &Maho::FSceneDocument::Name)
									   .FieldArray("Entities", &Maho::FSceneDocument::Entities)
									   .Register(*Reflect);

			const std::size_t Published = (bTransform ? 1u : 0u) + (bVelocity ? 1u : 0u)
				+ (bMesh ? 1u : 0u) + (bCamera ? 1u : 0u) + (bRecord ? 1u : 0u) + (bDocument ? 1u : 0u);
			MAHO_LOG_INFO("GameWorld", "reflection metadata published: {} of 6 component / scene types",
				Published);
			(void)Published; // a Shipping build strips the log body, so the value must stay "used"
		}
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		// Withdraw the reflection entries FIRST: the table outlives this module, and a descriptor left
		// behind would describe a type whose metadata is no longer guaranteed to mean anything.
		// Reverse registration order, exactly like `Reflect`'s own contract states.
		if (Maho::IReflectRegistry* Reflect = Maho::GetReflectRegistry())
		{
			(void)Reflect->UnregisterType(Maho::TypeToken<Maho::FSceneDocument>());
			(void)Reflect->UnregisterType(Maho::TypeToken<Maho::FSceneEntityRecord>());
			(void)Reflect->UnregisterType(Maho::TypeToken<Maho::FCameraComponent>());
			(void)Reflect->UnregisterType(Maho::TypeToken<Maho::FMeshRenderComponent>());
			(void)Reflect->UnregisterType(Maho::TypeToken<Maho::FVelocityComponent>());
			(void)Reflect->UnregisterType(Maho::TypeToken<Maho::FTransformComponent>());
		}

		Context.Services.Unregister<Maho::IGameWorld>(static_cast<Maho::IGameWorld*>(this));

		Systems.clear();

		// A play-mode clone is this module's own temporary container: it must never outlive the module.
		if (PlayRegistry != nullptr)
		{
			if (Maho::IECSService* ECS = Maho::GetECSService())
			{
				(void)ECS->DestroyRegistry(PlayRegistry);
			}
			PlayRegistry = nullptr;
			EditRegistry = nullptr;
			bInPlayMode  = false;
		}

		// Only the container THIS module created is destroyed: an externally created registry (editor /
		// PIE / preview) belongs to its own owner and must survive a GameWorld uninstall.
		if (DefaultRegistry != nullptr)
		{
			if (Maho::IECSService* ECS = Maho::GetECSService())
			{
				(void)ECS->DestroyRegistry(DefaultRegistry);
			}
			DefaultRegistry = nullptr;
		}
		ActiveRegistry = nullptr;
	}

	// ── Registry ownership ────────────────────────────────────────────────────────────────

	[[nodiscard]] Maho::IECSRegistry* GetRegistry() noexcept override { return ActiveRegistry; }

	[[nodiscard]] const Maho::IECSRegistry* GetRegistry() const noexcept override
	{
		return ActiveRegistry;
	}

	[[nodiscard]] Maho::IECSRegistry* GetDefaultRegistry() noexcept override
	{
		return DefaultRegistry;
	}

	bool SetActiveRegistry(Maho::IECSRegistry* Registry) override
	{
		// A null request means "back to the project's own container", which is the one every caller can
		// count on existing; any other pointer is adopted as-is (its lifetime stays its owner's).
		ActiveRegistry = (Registry != nullptr) ? Registry : DefaultRegistry;
		return ActiveRegistry != nullptr;
	}

	// ── System registry ───────────────────────────────────────────────────────────────────

	bool RegisterSystem(Maho::IGameWorldSystem* System) override
	{
		if (System == nullptr)
		{
			return false;
		}
		// Detection is the boolean result (a duplicate is a caller bug, not a recoverable engine error,
		// so it must not spam the error log during an intentional negative-path test).
		if (std::find(Systems.begin(), Systems.end(), System) != Systems.end())
		{
			return false;
		}
		Systems.push_back(System);
		return true;
	}

	bool UnregisterSystem(Maho::IGameWorldSystem* System) override
	{
		const auto Found = std::find(Systems.begin(), Systems.end(), System);
		if (Found == Systems.end())
		{
			return false;
		}
		Systems.erase(Found);
		return true;
	}

	[[nodiscard]] std::size_t GetSystemCount() const noexcept override { return Systems.size(); }

	void BuildFrame(Maho::FTaskSystem& Tasks, const Maho::FFrameAdvance& Adv, double Dt) override
	{
		Maho::IECSRegistry* Registry = ActiveRegistry;
		if (Registry == nullptr)
		{
			return;
		}

		// The data clock first: `WithChanged<T>` compares against this frame from the first system on.
		Registry->BeginFrame(Adv.Frame);

		// Two explicit phases, so an unordered install / registration order can never make a publisher
		// observe the PREVIOUS frame's transforms (it always runs after every writer).
		for (const Maho::EGameWorldSystemPhase Phase :
			{ Maho::EGameWorldSystemPhase::Simulation, Maho::EGameWorldSystemPhase::PostSimulation })
		{
			for (Maho::IGameWorldSystem* System : Systems)
			{
				if (System != nullptr && System->GetPhase() == Phase)
				{
					System->RegisterTasks(Tasks, *this, Adv, Dt);
				}
			}
		}
	}

	// ── Prefab instantiation ──────────────────────────────────────────────────────────────

	bool SpawnPrefab(const Maho::FPrefabAsset& Prefab, const Maho::FVec3& WorldOrigin,
		std::vector<Maho::FEntity>* OutEntities) override
	{
		if (OutEntities != nullptr)
		{
			OutEntities->clear();
		}

		Maho::IECSRegistry* Registry = ActiveRegistry;
		if (Registry == nullptr || Prefab.Nodes.empty())
		{
			return false;
		}

		// Idempotent: the container learns the layouts once, so components exist even before the first
		// entity and a `Query()` lead-in is safe.
		(void)Registry->RegisterComponent<Maho::FTransformComponent>();
		(void)Registry->RegisterComponent<Maho::FMeshRenderComponent>();

		const std::size_t NodeCount = Prefab.Nodes.size();
		std::vector<FComposedNode> WorldTransforms(NodeCount);
		std::vector<Maho::FEntity> Spawned;
		Spawned.reserve(NodeCount);

		for (std::size_t Index = 0; Index < NodeCount; ++Index)
		{
			const Maho::FPrefabNode& Node = Prefab.Nodes[Index];

			// Parent indices are emitted in topological order by every importer; a forward pass is
			// therefore enough, and a malformed forward reference falls back to a root node.
			const bool bHasParent = Node.ParentIndex >= 0
				&& static_cast<std::size_t>(Node.ParentIndex) < Index;

			FComposedNode Composed;
			if (!bHasParent)
			{
				Composed.Position      = Maho::FVec3{ WorldOrigin.X + Node.LocalPosition.X,
					WorldOrigin.Y + Node.LocalPosition.Y, WorldOrigin.Z + Node.LocalPosition.Z };
				Composed.RotationEuler = Node.LocalRotationEuler;
				Composed.Scale         = Node.LocalScale;
			}
			else
			{
				const FComposedNode& Parent = WorldTransforms[static_cast<std::size_t>(Node.ParentIndex)];

				// The parent's scale stretches the child's local offset, the parent's rotation turns it,
				// and only then is it added to the parent's world position: the standard TRS hierarchy.
				const Maho::FVec3 ScaledOffset = Hadamard(Parent.Scale, Node.LocalPosition);
				const Maho::FVec3 RotatedOffset =
					Maho::FQuat::FromEulerXYZ(Parent.RotationEuler).RotateVector(ScaledOffset);

				Composed.Position = Maho::FVec3{ Parent.Position.X + RotatedOffset.X,
					Parent.Position.Y + RotatedOffset.Y,
					Parent.Position.Z + RotatedOffset.Z };
				Composed.RotationEuler = Maho::FVec3{
					Parent.RotationEuler.X + Node.LocalRotationEuler.X,
					Parent.RotationEuler.Y + Node.LocalRotationEuler.Y,
					Parent.RotationEuler.Z + Node.LocalRotationEuler.Z };
				Composed.Scale = Hadamard(Parent.Scale, Node.LocalScale);
			}
			WorldTransforms[Index] = Composed;

			Maho::FTransformComponent Transform;
			Transform.Position      = Composed.Position;
			Transform.RotationEuler = Composed.RotationEuler;
			Transform.Scale         = Composed.Scale;

			// One entity per node (a pure transform node included -- the hierarchy stays intact), and a
			// render component only when the node's mesh really resolved to a GPU mesh.
			const FResolvedSurface Surface = ResolveSurface(Node);
			Maho::FEntity Entity{};
			if (Surface.HasMesh())
			{
				Maho::FMeshRenderComponent Mesh;
				Mesh.MeshId        = Surface.MeshId;
				Mesh.BaseColor     = Surface.BaseColor;
				Mesh.AlbedoTexture = Surface.AlbedoTexture;
				Mesh.bVisible      = true;
				// The PERSISTENT identities: a `.mscene` written from this entity resolves its GPU handles
				// back from them, so the scene survives a reload / a different process.
				Mesh.MeshAssetGuid   = Surface.MeshAssetGuid;
				Mesh.AlbedoAssetGuid = Surface.AlbedoAssetGuid;

				Entity = Registry->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
					Transform, Mesh);
			}
			else
			{
				Entity = Registry->CreateEntity<Maho::FTransformComponent>(Transform);
			}

			if (!Entity.IsValid())
			{
				MAHO_LOG_WARN("GameWorld", "SpawnPrefab: node '{}' could not be created", Node.Name);
				continue;
			}
			Spawned.push_back(Entity);
		}

		if (OutEntities != nullptr)
		{
			*OutEntities = Spawned;
		}

		MAHO_LOG_INFO("GameWorld", "SpawnPrefab '{}': {} nodes -> {} entities (container '{}')",
			Prefab.Name, NodeCount, Spawned.size(), Registry->GetName());
		return !Spawned.empty();
	}

	bool SpawnPrefabByGuid(Maho::FAssetGuid PrefabGuid, const Maho::FVec3& WorldOrigin,
		std::vector<Maho::FEntity>* OutEntities) override
	{
		if (OutEntities != nullptr)
		{
			OutEntities->clear();
		}
		if (!PrefabGuid.IsValid())
		{
			return false;
		}

		Maho::IAssetService* Asset = Maho::GetAssetService();
		if (Asset == nullptr)
		{
			return false; // no hub: nothing was streamed, so there is nothing to instantiate
		}

		// The streaming package already resolved this identity, so the root is ONE hash lookup -- no
		// import, no registry scan, no IO. That is the entire point of opening the request in the caller.
		const Maho::FAssetHandle Handle = Asset->ResolveGuidHandle(PrefabGuid);
		if (!Handle.IsValid())
		{
			MAHO_LOG_WARN("GameWorld",
				"SpawnPrefabByGuid: guid {} is not resident (open a RequestLoadAsync first)",
				Maho::GuidToString(PrefabGuid));
			return false;
		}
		if (Asset->GetTypeId(Handle) != Maho::TypeToken<Maho::FPrefabAsset>())
		{
			MAHO_LOG_ERROR("GameWorld", "SpawnPrefabByGuid: guid {} is not an FPrefabAsset",
				Maho::GuidToString(PrefabGuid));
			return false;
		}

		const std::shared_ptr<const Maho::FPrefabAsset> Prefab =
			Asset->Get<Maho::FPrefabAsset>(Handle);
		if (Prefab == nullptr)
		{
			// The slot is resident but its CPU payload was dropped (a consumer called `ReleasePayload`):
			// the hierarchy is genuinely unavailable, so say so instead of instantiating nothing.
			MAHO_LOG_WARN("GameWorld",
				"SpawnPrefabByGuid: the prefab payload of guid {} was released",
				Maho::GuidToString(PrefabGuid));
			return false;
		}

		return SpawnPrefab(*Prefab, WorldOrigin, OutEntities);
	}

	// ── `.mscene` scene serialization ──────────────────────────────────────────────────────

	bool SaveSceneToString(std::string& OutJson) const override
	{
		OutJson.clear();

		Maho::IArchiveService* Archive = Maho::GetArchiveService();
		if (Archive == nullptr)
		{
			MAHO_LOG_ERROR("GameWorld",
				"SaveSceneToString requires Archive.dll (the reflected JSON codec)");
			return false;
		}

		Maho::IECSRegistry* Registry = ActiveRegistry;
		if (Registry == nullptr)
		{
			return false;
		}

		Maho::FSceneDocument Document;
		Document.Name = std::string(Registry->GetName());

		// A bare query (no filters) collects every archetype -- the empty one included -- so the sweep is
		// the whole container, not "the entities that happen to own a component".
		std::vector<Maho::FEntityChunkView> Chunks;
		Registry->Query().CollectChunks(Chunks);

		for (const Maho::FEntityChunkView& Chunk : Chunks)
		{
			for (std::uint32_t Row = 0; Row < Chunk.EntityCount; ++Row)
			{
				const Maho::FEntity Entity = Chunk.Entities[Row];

				Maho::FSceneEntityRecord Record;
				std::uint32_t             Mask = 0;

				if (const auto* Transform = static_cast<const Maho::FTransformComponent*>(
						Registry->GetComponentConstRaw(Entity, Maho::TypeToken<Maho::FTransformComponent>())))
				{
					Record.Transform = *Transform;
					Mask |= static_cast<std::uint32_t>(Maho::ESceneComponentMask::Transform);
				}
				if (const auto* Velocity = static_cast<const Maho::FVelocityComponent*>(
						Registry->GetComponentConstRaw(Entity, Maho::TypeToken<Maho::FVelocityComponent>())))
				{
					Record.Velocity = *Velocity;
					Mask |= static_cast<std::uint32_t>(Maho::ESceneComponentMask::Velocity);
				}
				if (const auto* Mesh = static_cast<const Maho::FMeshRenderComponent*>(
						Registry->GetComponentConstRaw(Entity, Maho::TypeToken<Maho::FMeshRenderComponent>())))
				{
					Record.Mesh = *Mesh;
					Mask |= static_cast<std::uint32_t>(Maho::ESceneComponentMask::Mesh);
				}
				if (const auto* Camera = static_cast<const Maho::FCameraComponent*>(
						Registry->GetComponentConstRaw(Entity, Maho::TypeToken<Maho::FCameraComponent>())))
				{
					Record.Camera = *Camera;
					Mask |= static_cast<std::uint32_t>(Maho::ESceneComponentMask::Camera);
				}

				Record.ComponentMask = Mask;
				Document.Entities.push_back(Record);
			}
		}

		const Maho::FArchiveResult Result = Archive->SerializeJson(Document, OutJson);
		if (!Result.bSucceeded)
		{
			OutJson.clear();
			MAHO_LOG_ERROR("GameWorld", "SaveSceneToString: the JSON codec failed: {}", Result.ErrorMessage);
			return false;
		}

		MAHO_LOG_INFO("GameWorld", "scene saved to string ({} entities, {} bytes)",
			Document.Entities.size(), OutJson.size());
		return true;
	}

	bool LoadSceneFromString(std::string_view Json, bool bClearFirst) override
	{
		Maho::IArchiveService* Archive = Maho::GetArchiveService();
		if (Archive == nullptr)
		{
			MAHO_LOG_ERROR("GameWorld",
				"LoadSceneFromString requires Archive.dll (the reflected JSON codec)");
			return false;
		}

		Maho::IECSRegistry* Registry = ActiveRegistry;
		if (Registry == nullptr || Json.empty())
		{
			return false;
		}

		Maho::FSceneDocument Document;
		const Maho::FArchiveResult Result = Archive->DeserializeJson(Document, Json);
		if (!Result.bSucceeded)
		{
			MAHO_LOG_ERROR("GameWorld", "LoadSceneFromString: the JSON codec failed: {}",
				Result.ErrorMessage);
			return false;
		}

		// Idempotent: the layouts must exist before the first entity, so a query lead-in is safe and the
		// archetype set is deterministic.
		(void)Registry->RegisterComponent<Maho::FTransformComponent>();
		(void)Registry->RegisterComponent<Maho::FVelocityComponent>();
		(void)Registry->RegisterComponent<Maho::FMeshRenderComponent>();
		(void)Registry->RegisterComponent<Maho::FCameraComponent>();

		if (bClearFirst)
		{
			Registry->Clear();
		}

		bool bAllCreated = true;
		for (const Maho::FSceneEntityRecord& Record : Document.Entities)
		{
			const Maho::FEntity Entity = CreateEntityFromRecord(*Registry, Record);
			if (!Entity.IsValid())
			{
				bAllCreated = false;
				continue;
			}
			ApplyRecordAssets(*Registry, Entity, Record);
		}

		MAHO_LOG_INFO("GameWorld", "scene loaded from string ({} entities -> container '{}', {})",
			Document.Entities.size(), Registry->GetName(), bAllCreated ? "complete" : "partial");
		return bAllCreated;
	}

	bool SaveSceneFile(std::string_view VirtualOrPhysicalPath) const override
	{
		if (VirtualOrPhysicalPath.empty())
		{
			MAHO_LOG_ERROR("GameWorld", "SaveSceneFile rejected an empty destination path");
			return false;
		}

		std::string Json;
		if (!SaveSceneToString(Json))
		{
			return false;
		}

		// The path rule is the asset layer's own: a leading '/' is a VFS path, anything else is physical.
		if (VirtualOrPhysicalPath.front() == '/')
		{
			Maho::IVirtualFileSystem* Vfs = Maho::GetVFS();
			if (Vfs == nullptr)
			{
				MAHO_LOG_ERROR("GameWorld",
					"SaveSceneFile: VFS path '{}' needs VFS.dll (not installed)", VirtualOrPhysicalPath);
				return false;
			}
			const std::span<const std::byte> Bytes(
				reinterpret_cast<const std::byte*>(Json.data()), Json.size());
			if (!Vfs->WriteFile(VirtualOrPhysicalPath, Bytes))
			{
				MAHO_LOG_ERROR("GameWorld", "SaveSceneFile: VFS write of '{}' failed",
					VirtualOrPhysicalPath);
				return false;
			}
			MAHO_LOG_INFO("GameWorld", "scene written to VFS '{}' ({} bytes)", VirtualOrPhysicalPath,
				Json.size());
			return true;
		}

		const std::filesystem::path Destination = PathFromUtf8(VirtualOrPhysicalPath);
		std::error_code             ErrorCode;
		if (Destination.has_parent_path())
		{
			std::filesystem::create_directories(Destination.parent_path(), ErrorCode);
		}

		std::ofstream File(Destination, std::ios::binary | std::ios::trunc);
		if (!File.is_open())
		{
			MAHO_LOG_ERROR("GameWorld", "SaveSceneFile: cannot open '{}' for writing",
				VirtualOrPhysicalPath);
			return false;
		}
		File.write(Json.data(), static_cast<std::streamsize>(Json.size()));
		File.close();
		if (File.fail())
		{
			MAHO_LOG_ERROR("GameWorld", "SaveSceneFile: writing '{}' failed", VirtualOrPhysicalPath);
			return false;
		}

		MAHO_LOG_INFO("GameWorld", "scene written to '{}' ({} bytes)", VirtualOrPhysicalPath, Json.size());
		return true;
	}

	bool LoadSceneFile(std::string_view VirtualOrPhysicalPath, bool bClearFirst) override
	{
		if (VirtualOrPhysicalPath.empty())
		{
			return false;
		}

		std::string Json;
		if (VirtualOrPhysicalPath.front() == '/')
		{
			Maho::IVirtualFileSystem* Vfs = Maho::GetVFS();
			if (Vfs == nullptr)
			{
				MAHO_LOG_ERROR("GameWorld",
					"LoadSceneFile: VFS path '{}' needs VFS.dll (not installed)",
					VirtualOrPhysicalPath);
				return false;
			}
			if (!Vfs->ReadTextFile(VirtualOrPhysicalPath, Json))
			{
				MAHO_LOG_ERROR("GameWorld", "LoadSceneFile: VFS read of '{}' failed",
					VirtualOrPhysicalPath);
				return false;
			}
			return LoadSceneFromString(Json, bClearFirst);
		}

		std::ifstream File(PathFromUtf8(VirtualOrPhysicalPath), std::ios::binary | std::ios::ate);
		if (!File.is_open())
		{
			MAHO_LOG_ERROR("GameWorld", "LoadSceneFile: cannot open '{}'", VirtualOrPhysicalPath);
			return false;
		}
		const std::streamsize Size = File.tellg();
		if (Size <= 0)
		{
			return false;
		}
		Json.resize(static_cast<std::size_t>(Size));
		File.seekg(0, std::ios::beg);
		File.read(Json.data(), Size);
		if (File.fail())
		{
			MAHO_LOG_ERROR("GameWorld", "LoadSceneFile: reading '{}' failed", VirtualOrPhysicalPath);
			return false;
		}
		return LoadSceneFromString(Json, bClearFirst);
	}

	// ── Play mode: an isolated `"PlayWorld"` clone of the edit state ────────────────────────

	bool EnterPlayMode() override
	{
		if (bInPlayMode)
		{
			return true; // idempotent: a second Play press is not an error
		}

		Maho::IECSService* ECS = Maho::GetECSService();
		if (ECS == nullptr || ActiveRegistry == nullptr)
		{
			return false;
		}

		Maho::IECSRegistry* Play = ECS->CreateRegistry("PlayWorld");
		if (Play == nullptr)
		{
			MAHO_LOG_ERROR("GameWorld", "EnterPlayMode: the ECS factory refused 'PlayWorld'");
			return false;
		}

		(void)Play->RegisterComponent<Maho::FTransformComponent>();
		(void)Play->RegisterComponent<Maho::FVelocityComponent>();
		(void)Play->RegisterComponent<Maho::FMeshRenderComponent>();
		(void)Play->RegisterComponent<Maho::FCameraComponent>();

		// The container play mode was entered FROM. It is captured here, not re-derived on exit, so an
		// application that had switched to a preview world still comes back to exactly that one.
		Maho::IECSRegistry* const Source = ActiveRegistry;

		std::vector<Maho::FEntityChunkView> Chunks;
		Source->Query().CollectChunks(Chunks);

		std::size_t Cloned = 0;
		for (const Maho::FEntityChunkView& Chunk : Chunks)
		{
			for (std::uint32_t Row = 0; Row < Chunk.EntityCount; ++Row)
			{
				const Maho::FEntity Entity = Chunk.Entities[Row];

				Maho::FSceneEntityRecord Record;
				std::uint32_t             Mask = 0;
				if (const auto* Transform = static_cast<const Maho::FTransformComponent*>(
						Source->GetComponentConstRaw(Entity, Maho::TypeToken<Maho::FTransformComponent>())))
				{
					Record.Transform = *Transform;
					Mask |= static_cast<std::uint32_t>(Maho::ESceneComponentMask::Transform);
				}
				if (const auto* Velocity = static_cast<const Maho::FVelocityComponent*>(
						Source->GetComponentConstRaw(Entity, Maho::TypeToken<Maho::FVelocityComponent>())))
				{
					Record.Velocity = *Velocity;
					Mask |= static_cast<std::uint32_t>(Maho::ESceneComponentMask::Velocity);
				}
				if (const auto* Mesh = static_cast<const Maho::FMeshRenderComponent*>(
						Source->GetComponentConstRaw(Entity, Maho::TypeToken<Maho::FMeshRenderComponent>())))
				{
					Record.Mesh = *Mesh;
					Mask |= static_cast<std::uint32_t>(Maho::ESceneComponentMask::Mesh);
				}
				if (const auto* Camera = static_cast<const Maho::FCameraComponent*>(
						Source->GetComponentConstRaw(Entity, Maho::TypeToken<Maho::FCameraComponent>())))
				{
					Record.Camera = *Camera;
					Mask |= static_cast<std::uint32_t>(Maho::ESceneComponentMask::Camera);
				}
				Record.ComponentMask = Mask;

				if (CreateEntityFromRecord(*Play, Record).IsValid())
				{
					++Cloned;
				}
			}
		}

		EditRegistry = Source;
		PlayRegistry = Play;
		ActiveRegistry = Play;
		bInPlayMode    = true;

		MAHO_LOG_INFO("GameWorld", "play mode entered: {} entities cloned into '{}' ({} containers live)",
			Cloned, Play->GetName(), ECS->GetRegistryCount());
		return true;
	}

	bool ExitPlayMode() override
	{
		if (!bInPlayMode)
		{
			return false;
		}

		Maho::IECSService* ECS = Maho::GetECSService();
		if (PlayRegistry != nullptr)
		{
			if (ECS == nullptr || !ECS->DestroyRegistry(PlayRegistry))
			{
				MAHO_LOG_ERROR("GameWorld", "ExitPlayMode: 'PlayWorld' could not be destroyed");
				return false;
			}
		}

		PlayRegistry   = nullptr;
		ActiveRegistry = EditRegistry;
		EditRegistry   = nullptr;
		bInPlayMode    = false;

		MAHO_LOG_INFO("GameWorld", "play mode exited: back on '{}' ({} containers live)",
			ActiveRegistry != nullptr ? ActiveRegistry->GetName() : "none",
			ECS != nullptr ? ECS->GetRegistryCount() : 0u);
		return true;
	}

	[[nodiscard]] bool IsInPlayMode() const noexcept override { return bInPlayMode; }

private:
	/// @brief Creates one entity in `Registry` from a `.mscene` record (canonical component order).
	///
	/// The descriptor array is always built in the SAME order (`Transform, Velocity, Mesh, Camera`), so
	/// two records with the same mask always land in the same archetype -- a load therefore reproduces the
	/// container's own layout instead of fragmenting it.
	[[nodiscard]] static Maho::FEntity CreateEntityFromRecord(Maho::IECSRegistry& Registry,
		const Maho::FSceneEntityRecord& Record)
	{
		const auto Mask = static_cast<Maho::ESceneComponentMask>(Record.ComponentMask);

		std::array<Maho::FComponentTypeDesc, 4> Descs{};
		std::array<const void*, 4>              Data{};
		std::size_t                             Count = 0;

		const auto Push = [&Descs, &Data, &Count](Maho::FComponentTypeDesc Desc, const void* Value)
		{
			Descs[Count] = Desc;
			Data[Count]  = Value;
			++Count;
		};

		if (Maho::HasSceneComponent(Mask, Maho::ESceneComponentMask::Transform))
		{
			Push(Maho::MakeComponentDesc<Maho::FTransformComponent>(), &Record.Transform);
		}
		if (Maho::HasSceneComponent(Mask, Maho::ESceneComponentMask::Velocity))
		{
			Push(Maho::MakeComponentDesc<Maho::FVelocityComponent>(), &Record.Velocity);
		}
		if (Maho::HasSceneComponent(Mask, Maho::ESceneComponentMask::Mesh))
		{
			Push(Maho::MakeComponentDesc<Maho::FMeshRenderComponent>(), &Record.Mesh);
		}
		if (Maho::HasSceneComponent(Mask, Maho::ESceneComponentMask::Camera))
		{
			Push(Maho::MakeComponentDesc<Maho::FCameraComponent>(), &Record.Camera);
		}

		return Registry.CreateEntityRaw(
			std::span<const Maho::FComponentTypeDesc>(Descs.data(), Count),
			std::span<const void* const>(Data.data(), Count));
	}

	/// @brief Re-resolves the GPU `MeshId` / `AlbedoTexture` of a loaded entity from its asset guids.
	///
	/// Both services are OPTIONAL by design: a CLI process has no `Asset` / `RenderKit`, and the scene
	/// still loads (the record keeps its persisted `MeshId`, which is the built-in cube / plane / sphere
	/// for a scene that only used built-ins).
	static void ApplyRecordAssets(Maho::IECSRegistry& Registry, Maho::FEntity Entity,
		const Maho::FSceneEntityRecord& Record)
	{
		if (!Maho::HasSceneComponent(static_cast<Maho::ESceneComponentMask>(Record.ComponentMask),
				Maho::ESceneComponentMask::Mesh))
		{
			return;
		}

		Maho::FMeshRenderComponent* Mesh = Registry.GetComponent<Maho::FMeshRenderComponent>(Entity);
		if (Mesh == nullptr)
		{
			return;
		}

		Maho::IAssetService*     Asset = Maho::GetAssetService();
		Maho::IRenderKitService* Kit   = Maho::GetRenderKit();
		if (Asset == nullptr || Kit == nullptr)
		{
			return;
		}

		if (Record.Mesh.MeshAssetGuid.IsValid())
		{
			const Maho::FAssetHandle Handle =
				ResolveGuidAsset<Maho::FStaticMeshAsset>(*Asset, Record.Mesh.MeshAssetGuid);
			if (Handle.IsValid())
			{
				const std::uint32_t MeshId = Kit->ResolveMeshAsset(Handle);
				if (MeshId != Maho::KInvalidMeshId)
				{
					Mesh->MeshId = MeshId;
				}
			}
		}

		if (Record.Mesh.AlbedoAssetGuid.IsValid())
		{
			const Maho::FAssetHandle Handle =
				ResolveGuidAsset<Maho::FTexture2DAsset>(*Asset, Record.Mesh.AlbedoAssetGuid);
			if (Handle.IsValid())
			{
				const Maho::FRHITextureHandle Texture = Kit->ResolveTextureAsset(Handle);
				if (Texture.IsValid())
				{
					Mesh->AlbedoTexture = Texture;
				}
			}
		}
	}

	/// @brief Mesh id / base colour / albedo of one node, resolved through `Asset` + `RenderKit`.
	///
	/// Both services are OPTIONAL by design: without them every lookup answers "nothing", and the node
	/// is still instantiated with its transform. Handles are cached by `RenderKit`, so a second call
	/// for an already-uploaded asset is a hash lookup (the CPU payload may already be gone).
	[[nodiscard]] FResolvedSurface ResolveSurface(const Maho::FPrefabNode& Node) const
	{
		FResolvedSurface Surface;
		if (!Node.MeshGuid.IsValid())
		{
			return Surface; // a pure transform node
		}

		Maho::IAssetService* Asset = Maho::GetAssetService();
		if (Asset == nullptr)
		{
			return Surface;
		}

		// The mesh is resolved BY IDENTITY, never by path: first against the STREAMING PACKAGE the hub
		// already made resident (an O(1) hash lookup, zero filesystem work), and only if that misses
		// does the guid get imported -- which keeps the pre-4.4 behaviour for a caller that never opened
		// a request. The import is idempotent per (path, type), so this is safe on every spawn.
		const Maho::FAssetHandle MeshHandle =
			ResolveGuidAsset<Maho::FStaticMeshAsset>(*Asset, Node.MeshGuid);
		if (!MeshHandle.IsValid())
		{
			return Surface;
		}

		if (Maho::IRenderKitService* Kit = Maho::GetRenderKit())
		{
			Surface.MeshId = Kit->ResolveMeshAsset(MeshHandle);
		}
		if (!Surface.HasMesh())
		{
			return Surface;
		}
		// The node's own identity, not the GPU pool index: this is what a `.mscene` persists.
		Surface.MeshAssetGuid = Node.MeshGuid;

		if (!Node.MaterialGuid.IsValid())
		{
			return Surface;
		}

		const Maho::FAssetHandle MaterialHandle =
			ResolveGuidAsset<Maho::FMaterialAsset>(*Asset, Node.MaterialGuid);
		if (!MaterialHandle.IsValid())
		{
			return Surface;
		}

		const std::shared_ptr<const Maho::FMaterialAsset> Material =
			Asset->Get<Maho::FMaterialAsset>(MaterialHandle);
		if (Material == nullptr)
		{
			return Surface; // a released payload: the GPU mirror is still the renderer's cache
		}
		Surface.BaseColor = Material->BaseColor;

		if (Material->AlbedoTextureGuid.IsValid())
		{
			if (Maho::IRenderKitService* Kit = Maho::GetRenderKit())
			{
				const Maho::FAssetHandle TextureHandle =
					ResolveGuidAsset<Maho::FTexture2DAsset>(*Asset, Material->AlbedoTextureGuid);
				if (TextureHandle.IsValid())
				{
					Surface.AlbedoTexture = Kit->ResolveTextureAsset(TextureHandle);
					if (Surface.AlbedoTexture.IsValid())
					{
						// Same rule as the mesh: the persistent identity is the guid, not the handle.
						Surface.AlbedoAssetGuid = Material->AlbedoTextureGuid;
					}
				}
			}
		}
		return Surface;
	}

	/// @brief The live handle of `Guid` as `TAsset`: the streaming package first, an import second.
	///
	/// `ResolveGuidHandle` is the Hub's zero-work answer -- if the asset is already resident (the normal
	/// case inside a `RequestLoadAsync` closure) nothing is read, decoded or allocated. The type token is
	/// checked because a guid could be resident under a different type, and the fallback import keeps the
	/// pre-4.4 "resolve on demand" path intact for a caller with no request open.
	template <typename TAsset>
	[[nodiscard]] static Maho::FAssetHandle ResolveGuidAsset(Maho::IAssetService& Asset,
		Maho::FAssetGuid Guid)
	{
		if (!Guid.IsValid())
		{
			return {};
		}
		if (const Maho::FAssetHandle Resident = Asset.ResolveGuidHandle(Guid);
			Resident.IsValid() && Asset.GetTypeId(Resident) == Maho::TypeToken<TAsset>())
		{
			return Resident;
		}
		return Asset.ImportByGuidAsync<TAsset>(Guid);
	}

	/// @brief The project's home container (`"DefaultGameWorld"`).
	Maho::IECSRegistry* DefaultRegistry = nullptr;

	/// @brief The container every accessor forwards to (default until `SetActiveRegistry` says otherwise).
	Maho::IECSRegistry* ActiveRegistry = nullptr;

	/// @brief The isolated play-mode clone (`"PlayWorld"`); `nullptr` while play mode is off.
	Maho::IECSRegistry* PlayRegistry = nullptr;

	/// @brief The container `EnterPlayMode` cloned FROM; `ExitPlayMode` restores exactly this one.
	Maho::IECSRegistry* EditRegistry = nullptr;

	/// @brief Whether `PlayWorld` is the active container.
	bool bInPlayMode = false;

	/// @brief Registered project systems, in registration order (phase decides the dispatch order).
	std::vector<Maho::IGameWorldSystem*> Systems;
};

} // namespace

static constexpr const char* KGameWorldDependencies[] = { "ECS", "Asset", "StandardAssets", "Log",
	nullptr };

MAHO_IMPLEMENT_MODULE(FGameWorldModule, "GameWorld", KGameWorldDependencies)