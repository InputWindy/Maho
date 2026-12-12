/// @file
/// @brief The `ProjectImporter` module: the `IModule` lifecycle, the ONE import entry point and the
///        release path.
///
/// This file owns the ORDER of the pipeline, and that order is the whole design:
///   1. parse the manifest                     (nothing else can be attempted without it);
///   2. prove the render / world / codec stack (a failure here must be ONE readable row, not a crash);
///   3. arm the 3A HDR chain                   (the resolve path every later frame depends on);
///   4. mount the WorldPartition package       (so the first spawned entity is already streamable);
///   5. textures -> meshes -> materials        (each step reads the handle map the previous one filled);
///   6. spawn one entity per (instance, material slot);
///   7. bake collision                         (on the SAME CPU arrays the renderer was handed);
///   8. build the environment LAST             (its fog base height and light ranking want the world's
///                                              real ground, not the origin).
///
/// The game side (player capsule, beacons, HUD, benchmark shots) is deliberately NOT here: it is the one
/// part of a converted world that is a project decision, and it is the reason this plugin exists at all.
///
/// Dependency red line: `dumpbin /DEPENDENTS ProjectImporter.dll` shows `MahoCore.dll` + the CRT +
/// `KERNEL32.dll`, and nothing else. Every engine service below is resolved through
/// `Maho::GetService<T>()` at CALL time, which is also why a process with no `RenderKit.dll` still gets
/// a readable failure instead of a loader error.
#include "ProjectImporterInternal.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Maho
{
namespace ProjectImportDetail
{

FProjectImporterModule::FImportServices FProjectImporterModule::ResolveServices() noexcept
{
	FImportServices Services;
	Services.World     = Maho::GetGameWorld();
	Services.Mirror    = Maho::GetService<Maho::ISceneMirror>();
	Services.Kit       = Maho::GetRenderKit();
	Services.Codecs    = Maho::GetStandardAssetCodecs();
	Services.Physics   = Maho::GetPhysicsService();
	Services.Partition = Maho::GetWorldPartitionService();
	return Services;
}

// ── IModule ─────────────────────────────────────────────────────────────────────────────────────

bool FProjectImporterModule::Startup(Maho::FModuleContext& Context)
{
	if (!Context.Services.Register<Maho::IProjectImporter>(static_cast<Maho::IProjectImporter*>(this)))
	{
		Maho::ReportError("ProjectImporter: failed to register the IProjectImporter service");
		return false;
	}

	MAHO_LOG_INFO("ProjectImporter",
		"world importer ready (manifest -> textures -> meshes -> materials -> entities -> environment -> "
		"collision -> streaming; every service resolved at call time)");

	bEngineServicesAlive = true;
	return true;
}

void FProjectImporterModule::Shutdown(Maho::FModuleContext& Context)
{
	// Release FIRST, while every service this import used is still installed: this is the ONLY point in
	// the process's life at which the entities / colliders the import created may be handed back (see
	// `ReleaseWorld`). The flag is cleared immediately afterwards, so the host's own `ReleaseWorld` call
	// -- which happens after `Runtime.Shutdown()` -- stays a pure no-op.
	ReleaseWorld();
	bEngineServicesAlive = false;

	Context.Services.Unregister<Maho::IProjectImporter>(static_cast<Maho::IProjectImporter*>(this));

	// The host's result object is destroyed with the host, which happens before this module unloads, so
	// the borrowed pointer must simply be forgotten here -- never dereferenced.
	ActiveResult = nullptr;
}

// ── IProjectImporter ────────────────────────────────────────────────────────────────────────────

bool FProjectImporterModule::ImportWorld(const Maho::FProjectImportConfig& ImportConfig,
	Maho::FProjectImportResult& OutResult, std::string* OutError)
{
	ReleaseWorld();

	Config       = ImportConfig;
	ActiveResult = &OutResult;
	OutResult    = Maho::FProjectImportResult{};

	Maho::FProjectImportResult&      Result = OutResult;
	Maho::FProjectImportStats&       Stats  = Result.Stats;
	std::vector<Maho::FProjectCheck>& Checks = Result.Checks;

	std::string Error;
	if (!ParseWorldManifest(Config.ProjectDir, Result.Manifest, &Error))
	{
		Checks.push_back(Maho::FProjectCheck{ false,
			"world_scene_manifest.json parsed [FAILED: " + Error + "]" });
		if (OutError != nullptr)
		{
			*OutError = Error;
		}
		ActiveResult = nullptr;
		return false;
	}
	Checks.push_back(Maho::FProjectCheck{ true,
		"world_scene_manifest.json parsed (world '"
			+ Result.Manifest.WorldName + "', " + std::to_string(Result.Manifest.Meshes.size())
			+ " meshes, " + std::to_string(Result.Manifest.Instances.size()) + " instances, "
			+ std::to_string(Result.Manifest.Textures.size()) + " textures)" });

	const FImportServices Services = ResolveServices();
	if (Services.World == nullptr || Services.Kit == nullptr || Services.Mirror == nullptr
		|| Services.Codecs == nullptr)
	{
		Checks.push_back(Maho::FProjectCheck{ false,
			"the render / world / codec stack is present [FAILED: a required service is null]" });
		if (OutError != nullptr)
		{
			*OutError = "a required engine service is not installed";
		}
		ActiveResult = nullptr;
		return false;
	}

	// ── The 3A HDR pipeline: READ it, never OVERRIDE it ────────────────────────────────────────────
	//
	// This used to call `Services.Kit->SetHdrPipelineEnabled(true)` unconditionally, which is an importer
	// reaching into a global renderer switch: it silently defeated a host's `--legacy-ldr`, a CVar
	// (`r.RenderKit.HdrPipeline=0`) and any explicit `SetHdrPipelineEnabled(false)` a test made before the
	// import. `RenderKit` already DEFAULTS to the highest-quality HDR stack, so there is nothing for an
	// importer to "arm": it only reports what the host decided.
	Stats.bHdrEnabled = Services.Kit->IsHdrPipelineEnabled();
	Checks.push_back(Maho::FProjectCheck{ true,
		std::string("the 3A HDR pipeline state is the HOST's (IsHdrPipelineEnabled() == ")
			+ (Stats.bHdrEnabled ? "true)" : "false)") });

	LoadWaveAPackage();
	LoadTextures();
	LoadMeshes();
	BuildMaterials();
	// Gap #1 / 1.3: the engine material registration runs BETWEEN the two steps that depend on it -- it writes
	// `FProjectSurface::MaterialInstanceId` that `BuildMaterials` just created the slot for, and
	// `SpawnInstances` copies that into `FMeshRenderComponent::PrimaryMaterialInstanceId`.
	LoadMaterialAssets();
	// T08: spawning is the step that binds every runtime part to its persistent identity. A refusal there
	// (the world already holds ANOTHER live object under that GUID) means an object's edits would land on
	// somebody else, so the step RELEASES what it created and the import fails with the reason instead of
	// returning a load that looks complete.
	if (!SpawnInstances())
	{
		std::string Reason = "a persistent instance identity could not be bound";
		for (const Maho::FProjectCheck& Check : Checks)
		{
			if (!Check.bPassed && Check.Label.rfind("persistent instance identities", 0) == 0)
			{
				Reason = Check.Label;
			}
		}
		ReleaseWorld();
		if (OutError != nullptr)
		{
			*OutError = Reason;
		}
		ActiveResult = nullptr;
		return false;
	}
	if (Config.bBuildPhysics)
	{
		BakePhysics();
	}
	// The environment is built LAST: its fog base height and its local-light ranking both want the
	// world's real ground, not the origin.
	BuildEnvironment();

	Checks.push_back(Maho::FProjectCheck{ Stats.MeshAssetCount > 0 && Stats.TextureCount > 0
			&& Stats.InstanceCount > 0 && Stats.LightCount > 0,
		"world content non-empty: " + std::to_string(Stats.MeshAssetCount) + " meshes, "
			+ std::to_string(Stats.TextureCount) + " textures, "
			+ std::to_string(Stats.InstanceCount) + " instances, "
			+ std::to_string(Stats.LightCount) + " lights" });
	if (Config.bPlayMode)
	{
		Checks.push_back(Maho::FProjectCheck{ Stats.PhysicsTriangleCount > 0,
			"physics bake registered " + std::to_string(Stats.PhysicsMeshCount)
				+ " triangle meshes / "
				+ std::to_string(static_cast<unsigned long long>(Stats.PhysicsTriangleCount))
				+ " triangles" });
	}

	bWorldImported = true;
	MAHO_LOG_INFO("ProjectImporter",
		"world imported from '{}': {} meshes / {} textures / {} materials / {} entities, {} physics "
		"meshes, {} cells",
		Result.Manifest.ProjectDir, Stats.MeshAssetCount, Stats.TextureCount, Stats.MaterialCount,
		Stats.InstanceCount, Stats.PhysicsMeshCount, Stats.RegisteredCells);
	// 3A-3 / F3: one line for the emissive chain, because "the lamps are black" is indistinguishable from
	// "the manifest had no emissive maps" in a picture. Both halves are the numbers the importer itself
	// resolved, so a level whose maps were dropped between the parser and the component says so here.
	MAHO_LOG_INFO("ProjectImporter",
		"emissive chain: {} of {} materials own an emissive map, {} of {} entities carry it",
		Stats.EmissiveMaterials, Stats.MaterialCount, Stats.EmissiveEntities, Stats.InstanceCount);
	return true;
}

void FProjectImporterModule::ReleaseWorld()
{
	// Idempotent by construction: every step below tolerates an empty state, and the borrowed result
	// pointer is NEVER dereferenced here (see the note in `ProjectImporterInternal.h`).
	//
	// OWNERSHIP, spelled out because it is the one thing a release path can get fatally wrong: the
	// entities and colliders this import created live in containers/registries that belong to
	// `GameWorld` and `Physics`, i.e. to OTHER modules, so they may only be touched while this module's
	// own `Shutdown` is still on the stack (`bEngineServicesAlive`). A host object destroyed after
	// `Runtime.Shutdown()` also calls this function -- with the flag false, which is what makes that call
	// safe instead of a use-after-free.
	if (bEngineServicesAlive)
	{
		// ── Gap5: the world's GPU textures go back FIRST, while the device is unquestionably alive ───────
		//
		// `LoadTextures` created one texture per referenced material map through
		// `IRenderKitService::CreateTextureFromRgba8` (582 of them on the converted factory). Those handles
		// are neither asset mirrors nor a feature's resources, so THIS function is the only place that can
		// hand them back -- and it must do so before the device teardown, or `IRHI::ShutdownDevice` reclaims
		// them as leaked hardware handles. `Services.Kit` is resolved at CALL time and the
		// `bEngineServicesAlive` gate above is what makes the post-`Runtime.Shutdown()` call (flag false) skip
		// this block instead of calling into an already-unloaded `RenderKit.dll`.
		//
		// Returning them here (and not only in `RenderKit::Shutdown`) is what makes a long-lived host's
		// `ImportWorld` / `ReleaseWorld` cycle leak-free: the kit's own registry is a BACKSTOP for a caller
		// that forgets, not the mechanism this importer relies on.
		if (const FImportServices Services = ResolveServices(); Services.Kit != nullptr)
		{
			std::size_t Released = 0;
			for (const Maho::FRHITextureHandle Texture : OwnedWorldTextures)
			{
				if (Texture.IsValid())
				{
					Services.Kit->DestroyTexture(Texture);
					++Released;
				}
			}
			if (Released > 0)
			{
				MAHO_LOG_INFO("ProjectImporter",
					"world released: {} GPU texture(s) returned to the render kit ({} still owned by it)",
					Released, Services.Kit->GetOwnedExternalTextureCount());
			}
		}
		if (const FImportServices Services = ResolveServices(); Services.World != nullptr)
		{
			for (const Maho::FEntity Entity : OwnedEntities)
			{
				if (Entity.IsValid())
				{
					(void)Services.World->DestroyEntity(Entity);
				}
			}
		}
		if (const FImportServices Services = ResolveServices(); Services.Physics != nullptr)
		{
			for (const Maho::FPhysicsMeshHandle Handle : OwnedPhysicsMeshes)
			{
				if (Handle.IsValid())
				{
					(void)Services.Physics->RemoveStaticTriangleMesh(Handle);
				}
			}
		}
		// ── Gap #1 / 1.3: the engine MATERIAL objects go back too, INSTANCES FIRST ─────────────────────
		//
		// Two reasons for the order and both are hard:
		//   1. an instance's parameter block lives inside a `MaterialParamSSBO` slot its parent's layout sized
		//      (`GetInstanceIndex`), so unregistering the parent while a child is live leaves the service holding
		//      an index into a layout that no longer exists;
		//   2. `Material->Shutdown()` performs a zero-leak check of its own (the `MaterialParamSSBO` ring and the
		//      four default textures), and a survivor would be reported as a leak this importer created.
		//
		// `GetMaterialService()` is a header-only probe, so this is a no-op in a process that never installed
		// `Material.dll` -- exactly like every other optional service in this function.
		if (Maho::IMaterialService* const Material = Maho::GetMaterialService(); Material != nullptr)
		{
			std::size_t ReleasedInstances = 0;
			for (const Maho::FMaterialInstanceHandle Instance : OwnedMaterialInstances)
			{
				if (Instance.IsValid() && Material->DestroyInstance(Instance))
				{
					++ReleasedInstances;
				}
			}
			std::size_t ReleasedMasters = 0;
			for (const Maho::FMaterialHandle Master : OwnedMaterialMasters)
			{
				if (Master.IsValid() && Material->UnregisterMaterial(Master))
				{
					++ReleasedMasters;
				}
			}
			if (ReleasedInstances > 0 || ReleasedMasters > 0)
			{
				MAHO_LOG_INFO("ProjectImporter",
					"world released: {} material instance(s) + {} master material(s) handed back to "
					"IMaterialService",
					ReleasedInstances, ReleasedMasters);
			}
		}
	}
	OwnedEntities.clear();
	OwnedPhysicsMeshes.clear();
	// Whether or not the services were still alive, this import no longer owns a texture: keeping stale
	// handles would make a second `ReleaseWorld` (or the next `ImportWorld`) hand back a recycled value.
	OwnedWorldTextures.clear();
	OwnedMaterialMasters.clear();
	OwnedMaterialInstances.clear();
	// The synthesised ORM handles are IN `OwnedWorldTextures` (same upload door), so this map is only the
	// lookup `BuildMaterials` reads: it must not survive the world it describes.
	SynthesizedOrmByMaterial.clear();
	SrgbTextureIds.clear();

	// The CPU triangle soup is the single largest block this import allocates, and nothing outside the
	// collision bake reads a vertex: it dies here.
	CpuMeshes.clear();
	BaseEnvironment = Maho::FRenderSceneEnvironment{};
	SupplementLights.clear();
	LastLightFocus  = Maho::FVec3{};
	bWorldImported  = false;
}

void FProjectImporterModule::RefreshEnvironmentLights(const Maho::FVec3& Focus)
{
	if (ActiveResult == nullptr)
	{
		return;
	}
	UpdateEnvironmentLights(Focus);
}

void FProjectImporterModule::SetSupplementLights(std::span<const Maho::FProjectSupplementLight> Lights)
{
	SupplementLights.assign(Lights.begin(), Lights.end());
}

[[nodiscard]] bool FProjectImporterModule::IsWorldImported() const noexcept
{
	return bWorldImported;
}

void FProjectImporterModule::RefreshCellStatistics(const Maho::FVec3& Focus)
{
	if (ActiveResult == nullptr)
	{
		return;
	}
	UpdateCellStatistics(Focus);
}

bool FProjectImporterModule::LoadWorldManifest(const std::filesystem::path& ProjectDir,
	Maho::FProjectManifest& OutManifest, std::string* OutError)
{
	// The manifest-only door (R6B). Deliberately a one-line delegation: the parser is the SAME function
	// `ImportWorld` runs, so "what this bundle says" and "what the import consumed" cannot diverge -- a
	// second entry point that re-implemented part of the read would be a second set of defaults, clamps and
	// re-derivations, which is exactly the drift this plugin exists to prevent.
	//
	// No engine object and no service is touched here (see `ManifestParser.cpp`'s header), which is why a
	// tool / test with no device at all can grade the parse path.
	return ParseWorldManifest(ProjectDir, OutManifest, OutError);
}

// ── check helpers ──────────────────────────────────────────────────────────────────────────────

void FProjectImporterModule::Fail(const std::string& Label, const std::string& Reason)
{
	ActiveResult->Checks.push_back(Maho::FProjectCheck{ false, Label + " [FAILED: " + Reason + "]" });
}

} // namespace ProjectImportDetail
} // namespace Maho

static constexpr const char* KProjectImporterDependencies[] = { "ECS", "GameWorld", "Asset",
	"StandardAssets", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(Maho::ProjectImportDetail::FProjectImporterModule, "ProjectImporter",
	KProjectImporterDependencies)