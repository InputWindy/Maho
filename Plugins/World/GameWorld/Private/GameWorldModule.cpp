/// @file
/// @brief Anonymous `GameWorld.dll`: the PROJECT-SPECIALIZED world built on top of the pure ECS data
///        container (`Plugins/World/ECS`, `IECSService` / `IECSRegistry`).
///
/// What it adds over the engine mechanism:
///   - it OWNS a default container (`"DefaultGameWorld"`) and tracks the ACTIVE one, so
///     `SetActiveRegistry` swaps the whole downstream (level <-> preview <-> test) in one call;
///   - it defines the project's `EGameWorldSystemPhase` order (Simulation -> PostSimulation) and
///     dispatches every registered `IGameWorldSystem` in it, flat, into the host's `FTaskSystem`;
///   - it turns an imported `FPrefabAsset` into entities with composed world transforms, resolving
///     GPU mesh / material / texture handles when `Asset` + `RenderKit` happen to be installed;
///   - it owns the STANDARD COMPONENT VOCABULARY (`Components/StandardComponents.h`): the six standard
///     layouts are registered together (`RegisterAllStandardComponents`), so the default container, the
///     prefab / `.mscene` / world-package spawn paths and the streaming bridge all speak the same
///     vocabulary;
///   - it owns the stable identity table (`CEntityGuidRegistry`) that makes `FEntityGuid` resolution
///     survive a cell unload / reload, and the READ-ONLY large-world layer (`WorldDocumentLoader` +
///     `WorldStreamingBridge`): this plugin never writes a world document, never arbitrates an edit and
///     never keeps a revision number.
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
#include <WorldPartition/IWorldPartition.h>

#include "EntityGuidRegistry.h"
#include "WorldDocumentLoader.h"
#include "WorldStreamingBridge.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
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

/// @brief Resolves one prefab node's GPU-facing description (mesh id / base colour / PBR maps).
struct FResolvedSurface
{
	std::uint32_t        MeshId = Maho::KInvalidMeshId;
	Maho::FVec4          BaseColor = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	Maho::FRHITextureHandle AlbedoTexture{};
	Maho::FRHITextureHandle NormalTexture{};
	Maho::FRHITextureHandle OrmTexture{};
	/// @brief STABLE identities behind the handles, so a `.mscene` can persist them.
	Maho::FAssetGuid     MeshAssetGuid{};
	Maho::FAssetGuid     AlbedoAssetGuid{};
	Maho::FAssetGuid     NormalAssetGuid{};
	Maho::FAssetGuid     OrmAssetGuid{};

	[[nodiscard]] bool HasMesh() const noexcept { return MeshId != Maho::KInvalidMeshId; }
};

// ── Stage 4: the FIXED-capacity MaterialSlot guid array in the reflection table ───────────────────
//
// `FMeshRenderComponent::MaterialSlotGuids` is a `std::array<FAssetGuid, 4>`, not a `std::vector`:
// keeping it POD is what keeps the whole component a legal ECS chunk column. `TReflectTypeBuilder` has
// no fixed-array helper (its `FieldArray` requires `std::vector<E>`, because only a vector can be
// RESIZED by the decoder), so the descriptor is completed HERE with the four type-erased `ArrayOps`
// callbacks, which is the same contract the builder's own `FieldArray` fills in for a vector.
//
// The ops are total: `GetSize` is the frozen capacity, `Resize` accepts at most that many and CLEARS
// the tail (so a short JSON array leaves deterministic defaults), and both element accessors answer
// `nullptr` out of range -- which the codecs turn into a clean "element could not be addressed"
// failure instead of an out-of-bounds write.
using FMaterialSlotGuidArray = decltype(Maho::FMeshRenderComponent::MaterialSlotGuids);
constexpr std::size_t KMaterialSlotCapacity = Maho::FMeshRenderComponent::KMaxMaterialSlots;

[[nodiscard]] std::size_t MaterialSlotGuidArraySize(const void* ArrayPtr) noexcept
{
	(void)ArrayPtr; // a fixed array never changes its element count
	return KMaterialSlotCapacity;
}

void MaterialSlotGuidArrayResize(void* ArrayPtr, std::size_t Count)
{
	auto* Array = static_cast<FMaterialSlotGuidArray*>(ArrayPtr);
	if (Array == nullptr || Count > KMaterialSlotCapacity)
	{
		return; // too many elements: the next `GetElement` reports it cannot be addressed
	}
	for (std::size_t Index = Count; Index < KMaterialSlotCapacity; ++Index)
	{
		(*Array)[Index] = Maho::FAssetGuid{};
	}
}

[[nodiscard]] void* MaterialSlotGuidArrayElement(void* ArrayPtr, std::size_t Index) noexcept
{
	auto* Array = static_cast<FMaterialSlotGuidArray*>(ArrayPtr);
	return (Array != nullptr && Index < KMaterialSlotCapacity) ? &(*Array)[Index] : nullptr;
}

[[nodiscard]] const void* MaterialSlotGuidArrayElementConst(const void* ArrayPtr,
	std::size_t Index) noexcept
{
	const auto* Array = static_cast<const FMaterialSlotGuidArray*>(ArrayPtr);
	return (Array != nullptr && Index < KMaterialSlotCapacity) ? &(*Array)[Index] : nullptr;
}

/// @brief Builds the `Array`-of-`Guid` descriptor of `FMeshRenderComponent::MaterialSlotGuids`.
///
/// The byte offset is MEASURED on a default-constructed local instance (never through a null pointer),
/// exactly like `TReflectTypeBuilder::MakeField`, so the descriptor cannot drift from the struct.
[[nodiscard]] Maho::FReflectFieldDesc MakeMaterialSlotGuidsField()
{
	Maho::FMeshRenderComponent Dummy{};
	const auto* Base = reinterpret_cast<const std::byte*>(std::addressof(Dummy));
	const auto* Slot = reinterpret_cast<const std::byte*>(std::addressof(Dummy.MaterialSlotGuids));

	Maho::FReflectFieldDesc Field;
	Field.Name        = "MaterialSlotGuids";
	Field.FieldType   = Maho::EReflectFieldType::Array;
	Field.Offset      = static_cast<std::size_t>(Slot - Base);
	Field.Size        = sizeof(FMaterialSlotGuidArray);
	Field.ElementType = Maho::EReflectFieldType::Guid;
	Field.ElementSize = sizeof(Maho::FAssetGuid);
	Field.ArrayOps.GetSize         = &MaterialSlotGuidArraySize;
	Field.ArrayOps.Resize          = &MaterialSlotGuidArrayResize;
	Field.ArrayOps.GetElement      = &MaterialSlotGuidArrayElement;
	Field.ArrayOps.GetElementConst = &MaterialSlotGuidArrayElementConst;
	Field.Meta.DisplayName         = "Material Slot Guids";
	Field.Meta.Category            = "Material";
	return Field;
}

/// @brief Builds one scalar `uint32` field descriptor of `FMeshRenderComponent`, offset measured.
[[nodiscard]] Maho::FReflectFieldDesc MakeMeshRenderUInt32Field(std::string_view Name,
	std::size_t Offset, std::string_view DisplayName, bool bTransient)
{
	Maho::FReflectFieldDesc Field;
	Field.Name      = std::string(Name);
	Field.FieldType = Maho::EReflectFieldType::UInt32;
	Field.Offset    = Offset;
	Field.Size      = sizeof(std::uint32_t);
	Field.Meta.DisplayName = std::string(DisplayName);
	Field.Meta.Category    = "Material";
	Field.Meta.bTransient  = bTransient;
	return Field;
}

/// @brief Byte offsets of the two Stage-4 scalar fields, MEASURED on a default-constructed instance.
struct FMeshRenderScalarOffsets
{
	std::size_t MaterialSlotCount         = 0;
	std::size_t PrimaryMaterialInstanceId = 0;
};

[[nodiscard]] FMeshRenderScalarOffsets MeasureMeshRenderScalarOffsets()
{
	Maho::FMeshRenderComponent Dummy{};
	const auto* Base = reinterpret_cast<const std::byte*>(std::addressof(Dummy));

	FMeshRenderScalarOffsets Offsets;
	Offsets.MaterialSlotCount = static_cast<std::size_t>(
		reinterpret_cast<const std::byte*>(std::addressof(Dummy.MaterialSlotCount)) - Base);
	Offsets.PrimaryMaterialInstanceId = static_cast<std::size_t>(
		reinterpret_cast<const std::byte*>(std::addressof(Dummy.PrimaryMaterialInstanceId)) - Base);
	return Offsets;
}

/// @brief Publishes the `FMeshRenderComponent` descriptor (schema `2`: the three Stage-4 fields added).
///
/// The builder owns the ordinary fields; this function appends the fixed-capacity guid array plus the
/// two scalar bookkeeping fields and registers the whole descriptor, so a `.mscene` written by this
/// build carries the multi-MaterialSlot binding while a document written by an OLDER build (which has
/// none of them) still loads: the codecs match fields by NAME and leave an absent one at the value it
/// already holds.
/// @return Whatever `IReflectRegistry::RegisterType` answered.
[[nodiscard]] bool RegisterMeshRenderComponentDescriptor(Maho::IReflectRegistry& Reflect)
{
	const FMeshRenderScalarOffsets Offsets = MeasureMeshRenderScalarOffsets();

	Maho::TReflectTypeBuilder<Maho::FMeshRenderComponent> Builder("FMeshRenderComponent", 2);
	Builder.Field("MeshId", &Maho::FMeshRenderComponent::MeshId)
		.FieldVec4("BaseColor", &Maho::FMeshRenderComponent::BaseColor)
		.Field("bVisible", &Maho::FMeshRenderComponent::bVisible)
		// Runtime-only: a `FRHITextureHandle` is a device value, never a file value.
		.Field("AlbedoTexture", &Maho::FMeshRenderComponent::AlbedoTexture, { .bTransient = true })
		.FieldGuid("MeshAssetGuid", &Maho::FMeshRenderComponent::MeshAssetGuid)
		.FieldGuid("AlbedoAssetGuid", &Maho::FMeshRenderComponent::AlbedoAssetGuid)
		.FieldGuid("NormalAssetGuid", &Maho::FMeshRenderComponent::NormalAssetGuid)
		.FieldGuid("OrmAssetGuid", &Maho::FMeshRenderComponent::OrmAssetGuid)
		.FieldGuid("EmissiveAssetGuid", &Maho::FMeshRenderComponent::EmissiveAssetGuid);

	// Stage 4: the persistent multi-MaterialSlot identities + their two run-time bookkeeping fields.
	// `PrimaryMaterialInstanceId` is a RUNTIME packed handle (never a file value), so it is transient.
	Maho::FReflectTypeDesc Desc = Builder.GetDesc();
	Desc.Fields.push_back(MakeMaterialSlotGuidsField());

	Maho::FReflectFieldDesc SlotCount = MakeMeshRenderUInt32Field("MaterialSlotCount",
		Offsets.MaterialSlotCount, "Material Slot Count", false);
	SlotCount.Meta.bHasRange = true;
	SlotCount.Meta.MinValue  = 0.0f;
	SlotCount.Meta.MaxValue  = static_cast<float>(Maho::FMeshRenderComponent::KMaxMaterialSlots);
	Desc.Fields.push_back(std::move(SlotCount));

	Desc.Fields.push_back(MakeMeshRenderUInt32Field("PrimaryMaterialInstanceId",
		Offsets.PrimaryMaterialInstanceId, "Primary Material Instance Id", true));

	return Reflect.RegisterType(std::move(Desc));
}

/// @brief Is `Entity` live in ANY ECS container this process holds?
///
/// The identity table is WORLD-WIDE while a handle is allocated by ONE container, so the question "is the
/// current owner of this identity still alive" can only be answered by the factory that owns every
/// container (`IECSService::IsEntityAlive`). Asking the ACTIVE container instead is the defect this
/// helper exists to remove: a live owner in another container would be reported dead, and a live
/// identity would be silently re-bound to a second part.
///
/// A missing `IECSService` (the plugin is not installed) answers `false`: with no container there is no
/// live row, and "no container" must never be mistaken for "alive".
[[nodiscard]] bool IsEntityAliveAnywhere(Maho::FEntity Entity) noexcept
{
	const Maho::IECSService* ECS = Maho::GetECSService();
	return (ECS != nullptr) && ECS->IsEntityAlive(Entity);
}

/// @brief The anonymous `GameWorld` module: `IModule` + the project `IGameWorld` service.
class FGameWorldModule final : public Maho::IModule, public Maho::IGameWorld
{public:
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

		// Every standard layout exists in the project's home container from the first frame on, so a
		// system that queries before anything spawned is safe and the archetype set is deterministic.
		RegisterAllStandardComponents(*DefaultRegistry);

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
		// Six records: the four components a `.mscene` record can carry, plus the two records that make up
		// the document itself. `FMeshRenderComponent` is published by
		// `RegisterMeshRenderComponentDescriptor`, which also adds the Stage-4 multi-MaterialSlot fields
		// (`MaterialSlotGuids` / `MaterialSlotCount`). `AlbedoTexture` is marked `bTransient` on purpose: it
		// is a device handle, so the codecs skip it in BOTH directions and the persistent identities
		// (`MeshAssetGuid` / `AlbedoAssetGuid` / `MaterialSlotGuids`) are what travel.
		//
		// `FNameComponent` / `FLightComponent` have NO descriptor on purpose: a `.mscene` record's
		// vocabulary is the four payloads above (`ESceneComponentMask`), and extending the on-disk schema
		// for a component no document carries yet would be a format change with no producer.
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

			const bool bMesh = RegisterMeshRenderComponentDescriptor(*Reflect);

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
			MAHO_LOG_INFO("GameWorld",
				"reflection metadata published: {} of 6 component / scene types", Published);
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

		// The streaming bridge destroys its entities through the ACTIVE registry, so it must go away
		// BEFORE that container is destroyed -- otherwise it would call into a dead registry.
		TeardownStreamingWorld();

		// Only the container THIS module created is destroyed: an externally created registry (a level /
		// preview / test world) belongs to its own owner and must survive a GameWorld uninstall.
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

		// Idempotent: the container learns every standard layout once, so components exist even before
		// the first entity and a `Query()` lead-in is safe.
		RegisterAllStandardComponents(*Registry);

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
				Mesh.NormalTexture = Surface.NormalTexture;
				Mesh.OrmTexture    = Surface.OrmTexture;
				Mesh.bVisible      = true;
				// The PERSISTENT identities: a `.mscene` written from this entity resolves its GPU handles
				// back from them, so the scene survives a reload / a different process.
				Mesh.MeshAssetGuid     = Surface.MeshAssetGuid;
				Mesh.AlbedoAssetGuid   = Surface.AlbedoAssetGuid;
				Mesh.NormalAssetGuid   = Surface.NormalAssetGuid;
				Mesh.OrmAssetGuid      = Surface.OrmAssetGuid;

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
		RegisterAllStandardComponents(*Registry);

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

	// ── The large-world layer: read-only document loading + streaming ─────────────────────────

	bool LoadWorldPackageFromDirectory(std::string_view ProjectDir,
		Maho::FLoadedWorldPackage& OutPackage, std::string* OutError) override
	{
		OutPackage = Maho::FLoadedWorldPackage{};
		if (!Maho::WorldDetail::CWorldDocumentLoader::LoadFromDirectory(ProjectDir, OutPackage,
				OutError))
		{
			return false;
		}

		// Instances are bucketed into their spatial cell right here -- but NOTHING is instantiated:
		// a 100k-instance world costs zero ECS rows until the streaming pump walks into it.
		if (Maho::IWorldPartitionService* Partition = Maho::GetWorldPartitionService())
		{
			OutPackage.RegisteredCellCount =
				Maho::WorldDetail::CWorldStreamingBridge::RegisterPackageCells(*Partition, OutPackage);
		}

		MAHO_LOG_INFO("GameWorld",
			"world package loaded: '{}' ({} grids, {} layers, {} entities, {} clusters, {} manifest "
			"instances, {} cells registered)",
			OutPackage.WorldName, OutPackage.Grids.size(), OutPackage.DataLayers.size(),
			OutPackage.Entities.size(), OutPackage.Clusters.size(),
			OutPackage.Manifest.Instances.size(), OutPackage.RegisteredCellCount);
		return true;
	}

	bool MountWorldPartitionStreaming(const Maho::FLoadedWorldPackage& Package, double FocusX,
		double FocusY, double FocusZ) override
	{
		Maho::IWorldPartitionService* Partition = Maho::GetWorldPartitionService();
		if (Partition == nullptr || ActiveRegistry == nullptr || Package.Grids.empty())
		{
			return false; // no partitioning plugin / no container / nothing to stream
		}

		// Idempotent re-mount: the previous bridge destroys its own entities before it goes away.
		TeardownStreamingWorld();

		// The bridge holds REFERENCES to these two members, so they must outlive it -- they are
		// declared before it in the class body exactly for that reason.
		StreamingPackage = Package;
		GuidRegistry.Reset();

		// Idempotent layout registration: a query lead-in is then always safe.
		RegisterAllStandardComponents(*ActiveRegistry);

		auto Bridge = std::make_unique<Maho::WorldDetail::CWorldStreamingBridge>(*ActiveRegistry,
			*Partition, StreamingPackage, GuidRegistry);

		std::string MountError;
		if (!Bridge->Mount(&MountError))
		{
			MAHO_LOG_ERROR("GameWorld", "MountWorldPartitionStreaming failed: {}", MountError);
			return false;
		}
		Streaming = std::move(Bridge);
		StreamingFrameCount = 0;

		// The very first origin is placed at the focus, so the first pump's relative coordinates are
		// already small instead of being a 200 km f32 cast.
		Partition->UpdateWorldOrigin(Maho::FVec3d{ FocusX, FocusY, FocusZ });

		MAHO_LOG_INFO("GameWorld", "world streaming mounted: '{}' ({} cells, {} instances, focus "
			"({:.3f}, {:.3f}, {:.3f}))",
			StreamingPackage.WorldName, StreamingPackage.RegisteredCellCount,
			StreamingPackage.TotalInstanceCount, FocusX, FocusY, FocusZ);
		return true;
	}

	std::size_t PumpWorldStreaming(double FocusX, double FocusY, double FocusZ,
		std::uint32_t MaxCellsPerFrame) override
	{
		Maho::IWorldPartitionService* Partition = Maho::GetWorldPartitionService();
		if (!Streaming || Partition == nullptr)
		{
			return 0;
		}

		++StreamingFrameCount;

		// 1) LWC: rebase the origin onto the focus (snapped), so every relative coordinate stays inside
		//    the f32 sweet spot no matter how far the world extends.
		Partition->UpdateWorldOrigin(Maho::FVec3d{ FocusX, FocusY, FocusZ });

		// 2) One streaming source at the focus. `Radius == 0` means "each grid's own LoadingRange".
		Maho::FStreamingSourceDesc Source;
		Source.Name       = "Focus";
		Source.Location   = Maho::FVec3d{ FocusX, FocusY, FocusZ };
		Source.ShapeType  = Maho::EStreamingSourceShapeType::Sphere;
		Source.Radius     = 0.0;
		Source.bActivate  = true;
		Partition->SetStreamingSources(std::span<const Maho::FStreamingSourceDesc>(&Source, 1));

		// 3) The decision layer: deterministic ordering + per-class budgets + hysteresis unload.
		const std::size_t Actions =
			Partition->UpdateStreaming(MaxCellsPerFrame, MaxCellsPerFrame, MaxCellsPerFrame);

		// 4) Content is already parsed in memory, so "loaded" is a bookkeeping step -- reported in the
		//    SAME frame, which is what turns one cell into a two-frame load->activate cycle.
		const std::size_t Completed = Streaming->CompletePendingLoads();

		const Maho::FWorldStreamingProgress Progress = Streaming->GetProgress(
			static_cast<std::uint32_t>(Actions + Completed));
		MAHO_LOG_INFO("GameWorld",
			"streaming frame {}: {} actions, {} completed, {} activated, {} spawned, complete={}",
			StreamingFrameCount, Actions, Completed, Progress.ActivatedCells,
			Progress.SpawnedEntityCount, Progress.bComplete);
		(void)Progress; // a Shipping build strips the log body, so the value must stay "used"

		return Actions + Completed;
	}

	[[nodiscard]] bool FindEntityByGuid(const Maho::FEntityGuid& Guid,
		Maho::FEntity& OutEntity) const noexcept override
	{
		Maho::FEntity Candidate{};
		if (!GuidRegistry.FindEntity(Guid, Candidate))
		{
			return false;
		}
		// A binding whose runtime part is GONE answers nothing: "the identity exists but has no live row"
		// is `false` (the GUID was never instantiated in the current streaming/loading state), never a
		// handle that a container has already released.
		if (!IsEntityAliveAnywhere(Candidate))
		{
			return false;
		}
		OutEntity = Candidate;
		return true;
	}

	[[nodiscard]] bool FindGuidByEntity(Maho::FEntity Entity,
		Maho::FEntityGuid& OutGuid) const noexcept override
	{
		// The same rule in the other direction, and it is what makes "a recycled slot inherits somebody
		// else's object" unrepresentable: a destroyed handle has no identity even if a stale row still
		// names it, because the handle itself is no longer live anywhere.
		if (!IsEntityAliveAnywhere(Entity))
		{
			return false;
		}
		return GuidRegistry.FindGuid(Entity, OutGuid);
	}

	// ── The stable cross-container identity ────────────────────────────────────────────────────
	//
	// One table (`CEntityGuidRegistry`) is the ONLY place an identity is stored, so no consumer can ever
	// observe "the transport says one guid, the world says another". There is deliberately no revision
	// number and no write-conflict arbitration here: the identity is engine mechanism, the edit protocol
	// is not.

	[[nodiscard]] bool RegisterEntityGuid(Maho::FEntity Entity,
		const Maho::FEntityGuid& Guid) override
	{
		// A dead handle has nothing to identify: registering it would bind a GUID to a row that the next
		// allocation may hand to somebody else. `IsAlive` is the container's own authority, not a guess.
		if (ActiveRegistry == nullptr || !ActiveRegistry->IsAlive(Entity))
		{
			return false;
		}

		// ── Re-binding an identity whose runtime part is GONE ────────────────────────────────────────
		//
		// The identity belongs to the logical object, the handle belongs to one runtime part of it, and
		// a part can be destroyed without the object ceasing to exist (a released world + a re-import, a
		// streamed cell unloading and re-loading). Without this step the second registration would be
		// refused as a conflict against a handle that no container is using any more -- i.e. a released
		// world could never take its own identities back.
		//
		// The liveness question is asked of the SERVICE, not of `ActiveRegistry`, and that distinction is
		// the whole point: the identity table is world-wide, so the current owner may live in a DIFFERENT
		// container (an editor edit-state registry next to a PIE one, or the two containers this
		// contract case opens). Asking the active container would declare a live owner dead and silently
		// steal its identity.
		//
		// A LIVE owner is still a conflict (the table refuses it): "two live parts, one identity" is
		// never a legal state.
		Maho::FEntity PreviousOwner{};
		if (GuidRegistry.FindEntity(Guid, PreviousOwner) && PreviousOwner != Entity
			&& !IsEntityAliveAnywhere(PreviousOwner))
		{
			(void)GuidRegistry.UnregisterEntity(PreviousOwner);
		}
		return GuidRegistry.Register(Guid, Entity);
	}

	// ── Wave 2C / W2C.2: HLOD proxy + LevelInstance cluster diagnostics ───────────────────────
	//
	// A zeroed snapshot when nothing is mounted: a caller never has to guard for "is there a world".
	// The HLOD half comes from the partition service (it owns the decision), the cluster half from the
	// bridge (it owns the ECS churn), so this one call grades the whole proxy/cluster path.
	[[nodiscard]] Maho::FWorldStreamingClusterStats GetStreamingClusterStats() const noexcept override
	{
		if (!Streaming)
		{
			return Maho::FWorldStreamingClusterStats{};
		}
		return Streaming->GetClusterStats();
	}

	std::size_t SpawnWorldPackage(const Maho::FLoadedWorldPackage& Package,
		bool bClearFirst) override
	{
		Maho::IECSRegistry* Registry = ActiveRegistry;
		if (Registry == nullptr)
		{
			return 0;
		}

		// 布局幂等注册：a query lead-in 永远安全，archetype 集合也确定。
		RegisterAllStandardComponents(*Registry);

		if (bClearFirst)
		{
			// A mounted streaming bridge owns entities of the world that is about to disappear, so it
			// is torn down FIRST. Leaving it alive would mean pumping cells into handles the `Clear()`
			// just invalidated.
			TeardownStreamingWorld();
			Registry->Clear();
			GuidRegistry.Reset(); // 容器清空后旧句柄的反查必须一起失效
		}

		std::size_t Created = 0;
		for (const Maho::FWorldEntityRecord& Record : Package.Entities)
		{
			Maho::FTransformComponent Transform;
			Transform.Position = Maho::FVec3{ static_cast<float>(Record.Translation.X),
				static_cast<float>(Record.Translation.Y), static_cast<float>(Record.Translation.Z) };
			Transform.RotationEuler = Maho::FVec3{ static_cast<float>(Record.RotationEulerRadians.X),
				static_cast<float>(Record.RotationEulerRadians.Y),
				static_cast<float>(Record.RotationEulerRadians.Z) };
			Transform.Scale = Maho::FVec3{ static_cast<float>(Record.Scale.X),
				static_cast<float>(Record.Scale.Y), static_cast<float>(Record.Scale.Z) };

			// 全零缩放会塌掉实例：与加载器"未声明 == 1"的规则保持一致。
			if (Transform.Scale.X == 0.0f && Transform.Scale.Y == 0.0f
				&& Transform.Scale.Z == 0.0f)
			{
				Transform.Scale = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
			}

			Maho::FMeshRenderComponent Mesh;
			Mesh.bVisible          = true;
			Mesh.MeshAssetGuid     = Record.MeshAssetGuid;
			Mesh.MaterialSlotGuids = Record.MaterialSlotGuids;
			Mesh.MaterialSlotCount = std::min<std::uint32_t>(Record.MaterialSlotCount,
				Maho::FMeshRenderComponent::KMaxMaterialSlots);
			ResolveRecordSurface(Record, Mesh);

			// 只有真的拥有网格 / 材质身份的记录才拿到 MeshRender 组件：一份纯变换记录读回来必须
			// 还是纯变换实体，绝不能凭空长出一个缺省立方体。
			const bool bHasSurface = Record.MeshAssetGuid.IsValid() || Mesh.MaterialSlotCount > 0;
			Maho::FEntity Entity{};
			if (bHasSurface)
			{
				Entity = Registry->CreateEntity<Maho::FTransformComponent,
					Maho::FMeshRenderComponent>(Transform, Mesh);
			}
			else
			{
				Entity = Registry->CreateEntity<Maho::FTransformComponent>(Transform);
			}
			if (!Entity.IsValid())
			{
				continue;
			}

			// 持久身份 → ECS 句柄：`FindEntityByGuid` 立刻可查。
			if (Record.EntityGuid.IsValid())
			{
				(void)GuidRegistry.Register(Record.EntityGuid, Entity);
			}
			++Created;
		}

		MAHO_LOG_INFO("GameWorld",
			"world package spawned: {} of {} .mentity records into '{}' ({} guid bindings, cleared={})",
			Created, Package.Entities.size(), Registry->GetName(), GuidRegistry.GetCount(),
			bClearFirst);
		return Created;
	}

private:
	/// @brief Registers EVERY standard component this world can create, idempotently.
	///
	/// ONE place instead of the copies that used to be scattered over the entry points (default
	/// container, `.mscene` loader, prefab spawn, world-package spawn, streaming mount): those paths
	/// create entities through different code, but they all need the same layouts registered BEFORE
	/// their first entity, so a `Query()` lead-in is always safe and the archetype set is deterministic.
	/// Adding a standard component means adding it HERE, which is what keeps every entry point speaking
	/// the same vocabulary.
	/// @note `FNameComponent` / `FLightComponent` are registered even though no path in THIS plugin
	///       creates them: they belong to the project vocabulary (an authored label, an authored lamp),
	///       and a project system that adds one through `AddComponent` must find its layout already
	///       present -- an unregistered layout would silently drop the component.
	/// @note `RegisterComponent` is idempotent for the same `TypeId`, so the repeated calls from the
	///       different entry points are no-ops rather than layout conflicts.
	static void RegisterAllStandardComponents(Maho::IECSRegistry& Registry)
	{
		(void)Registry.RegisterComponent<Maho::FTransformComponent>();
		(void)Registry.RegisterComponent<Maho::FVelocityComponent>();
		(void)Registry.RegisterComponent<Maho::FNameComponent>();
		(void)Registry.RegisterComponent<Maho::FMeshRenderComponent>();
		(void)Registry.RegisterComponent<Maho::FCameraComponent>();
		(void)Registry.RegisterComponent<Maho::FLightComponent>();
	}

	/// @brief 把 `.mentity` 的持久身份（网格 / 材质槽 GUID）解析成 GPU 侧的 `MeshId` / 基色。
	///
	/// `Asset` 与 `RenderKit` 都是**可选**服务：纯 CLI 进程两个都没有，此时结构体保留内建缺省
	/// （立方体 id + 白色基色），实体照样被创建 —— 调用方从不需要为"有没有渲染器"写分支。
	/// `MeshAssetGuid` / `MaterialSlotGuids` 不变，渲染侧仍然以它们为真值重新解析。
	static void ResolveRecordSurface(const Maho::FWorldEntityRecord& Record,
		Maho::FMeshRenderComponent& Mesh)
	{
		Maho::IAssetService* Asset = Maho::GetAssetService();
		if (Asset == nullptr)
		{
			return;
		}

		if (Record.MeshAssetGuid.IsValid())
		{
			const Maho::FAssetHandle MeshHandle =
				ResolveGuidAsset<Maho::FStaticMeshAsset>(*Asset, Record.MeshAssetGuid);
			if (MeshHandle.IsValid())
			{
				if (Maho::IRenderKitService* Kit = Maho::GetRenderKit())
				{
					const std::uint32_t MeshId = Kit->ResolveMeshAsset(MeshHandle);
					if (MeshId != Maho::KInvalidMeshId)
					{
						Mesh.MeshId = MeshId;
					}
				}
			}
		}

		if (Mesh.MaterialSlotCount == 0 || !Mesh.MaterialSlotGuids[0].IsValid())
		{
			return;
		}

		const Maho::FAssetHandle MaterialHandle =
			ResolveGuidAsset<Maho::FLegacyMaterialAsset>(*Asset, Mesh.MaterialSlotGuids[0]);
		if (!MaterialHandle.IsValid())
		{
			return;
		}
		const std::shared_ptr<const Maho::FLegacyMaterialAsset> Material =
			Asset->Get<Maho::FLegacyMaterialAsset>(MaterialHandle);
		if (Material != nullptr)
		{
			Mesh.BaseColor = Material->BaseColor;
		}
	}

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

		const auto ResolveRecordMap = [&](Maho::FAssetGuid Guid, Maho::FRHITextureHandle& OutHandle)
		{
			if (!Guid.IsValid())
			{
				return;
			}
			const Maho::FAssetHandle Handle = ResolveGuidAsset<Maho::FTexture2DAsset>(*Asset, Guid);
			if (!Handle.IsValid())
			{
				return;
			}
			const Maho::FRHITextureHandle Texture = Kit->ResolveTextureAsset(Handle);
			if (Texture.IsValid())
			{
				OutHandle = Texture;
			}
		};
		ResolveRecordMap(Record.Mesh.NormalAssetGuid, Mesh->NormalTexture);
		ResolveRecordMap(Record.Mesh.OrmAssetGuid, Mesh->OrmTexture);
		ResolveRecordMap(Record.Mesh.EmissiveAssetGuid, Mesh->EmissiveTexture);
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
			ResolveGuidAsset<Maho::FLegacyMaterialAsset>(*Asset, Node.MaterialGuid);
		if (!MaterialHandle.IsValid())
		{
			return Surface;
		}

		const std::shared_ptr<const Maho::FLegacyMaterialAsset> Material =
			Asset->Get<Maho::FLegacyMaterialAsset>(MaterialHandle);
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

		// The normal and ORM maps travel exactly like the albedo: a handle for this frame, and the guid
		// for whoever persists the entity. Without them a spawned prefab drops the two maps the DCC
		// authored, which is what made every library preview look like flat-tinted clay.
		if (Maho::IRenderKitService* Kit = Maho::GetRenderKit())
		{
			const auto ResolveMap = [&](Maho::FAssetGuid Guid, Maho::FRHITextureHandle& OutHandle,
				Maho::FAssetGuid& OutGuid)
			{
				if (!Guid.IsValid())
				{
					return;
				}
				const Maho::FAssetHandle TextureHandle = ResolveGuidAsset<Maho::FTexture2DAsset>(*Asset, Guid);
				if (!TextureHandle.IsValid())
				{
					return;
				}
				OutHandle = Kit->ResolveTextureAsset(TextureHandle);
				if (OutHandle.IsValid())
				{
					OutGuid = Guid;
				}
			};
			ResolveMap(Material->NormalTextureGuid, Surface.NormalTexture, Surface.NormalAssetGuid);
			ResolveMap(Material->OrmTextureGuid, Surface.OrmTexture, Surface.OrmAssetGuid);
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

	/// @brief 拆除大世界流送：先销毁它创建的实体，再丢掉桥本身。
	///
	/// 顺序不能反：桥通过**活动容器**的引用销毁实体，容器一旦先死，桥就成了悬垂引用（这正是
	/// `Shutdown` 与 `SpawnWorldPackage(bClearFirst=true)` 都必须先调用它的原因）。
	void TeardownStreamingWorld()
	{
		if (Streaming)
		{
			Streaming->ReleaseAll();
			Streaming.reset();
		}
		StreamingPackage = Maho::FLoadedWorldPackage{};
		GuidRegistry.Reset();
		StreamingFrameCount = 0;
	}

	/// @brief The project's home container (`"DefaultGameWorld"`).
	Maho::IECSRegistry* DefaultRegistry = nullptr;

	/// @brief The container every accessor forwards to (default until `SetActiveRegistry` says otherwise).
	Maho::IECSRegistry* ActiveRegistry = nullptr;

	/// @brief Registered project systems, in registration order (phase decides the dispatch order).
	std::vector<Maho::IGameWorldSystem*> Systems;

	// ── The mounted world's state ────────────────────────────────────────────────────────────────
	//
	// DECLARATION ORDER IS LOAD-BEARING: the bridge stores references to `StreamingPackage` and
	// `GuidRegistry`, so both must be declared BEFORE it (members are destroyed in reverse order).

	/// @brief The mounted package (a COPY: the caller's `FLoadedWorldPackage` is never mutated).
	Maho::FLoadedWorldPackage StreamingPackage;

	/// @brief The bidirectional `FEntityGuid` <-> `FEntity` table of the ACTIVE container.
	///
	/// One truth for the whole world: the streaming bridge, `SpawnWorldPackage` and the public
	/// `RegisterEntityGuid` all write here. It is reset exactly when the entity set it describes is
	/// replaced (a re-mount, a clearing spawn, shutdown), because after that every handle it holds is
	/// dead by construction.
	Maho::WorldDetail::CEntityGuidRegistry GuidRegistry;

	/// @brief The `ICellActivationSink` implementation (`nullptr` = no world mounted).
	std::unique_ptr<Maho::WorldDetail::CWorldStreamingBridge> Streaming;

	/// @brief Pumps elapsed since the last mount (diagnostics only).
	std::uint64_t StreamingFrameCount = 0;
};

} // namespace

static constexpr const char* KGameWorldDependencies[] = { "ECS", "Asset", "StandardAssets", "Log",
	nullptr };

MAHO_IMPLEMENT_MODULE(FGameWorldModule, "GameWorld", KGameWorldDependencies)
