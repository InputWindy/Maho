/// @file
/// @brief The `ProjectImporter` module: the `IModule` lifecycle, the ONE import entry point and the
///        release path.
///
/// This file owns the ORDER of the pipeline, and that order is the whole design:
///   1. parse + STRUCTURALLY validate the manifest (nothing else can be attempted without it);
///   2. refuse an explicit empty world the host did not allow;
///   3. prove the render / world / codec stack (a failure here must be ONE readable row, not a crash);
///   4. **validate every referenced payload BEFORE an upload** (`ValidateReferences`);
///   5. textures -> meshes -> materials        (each step reads the handle map the previous one filled);
///   6. spawn one entity per (instance, material slot);
///   7. build the environment LAST             (its fog base height and light ranking want the world's
///                                              real ground, not the origin).
///
/// Every step that can fail REQUIRED returns `false`, and the caller then runs `ReleaseWorld()` -- which
/// hands back every texture, mesh, material and entity this import created. An import therefore either
/// completes or leaves the engine exactly at its pre-import baseline; there is no half-loaded world.
///
/// The game side (player capsule, beacons, HUD, benchmark shots) is deliberately NOT here: it is the one
/// part of a world that is a project decision, and it is the reason this plugin exists at all.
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
	Services.Render    = Maho::GetRenderService();
	Services.Partition = Maho::GetWorldPartitionService();
	return Services;
}

// ── diagnostics ─────────────────────────────────────────────────────────────────────────────────

void FProjectImporterModule::ReportIssue(Maho::EProjectAssetReferenceType ReferenceType,
	Maho::EProjectImportStageType StageType, Maho::EProjectImportValidationType ValidationType,
	bool bRequired, std::string AssetId, std::string OwnerId, std::string ResolvedPath,
	std::uint32_t RecordIndex, std::string Reason)
{
	if (ActiveResult == nullptr)
	{
		// Nothing to report into (a release-time call): the log line is still worth writing.
		MAHO_LOG_ERROR("ProjectImporter", "{}", Reason);
		return;
	}
	Maho::FProjectAssetDiagnostic Diagnostic;
	Diagnostic.ReferenceType  = ReferenceType;
	Diagnostic.StageType      = StageType;
	Diagnostic.ValidationType = ValidationType;
	Diagnostic.bRequired      = bRequired;
	Diagnostic.AssetId        = std::move(AssetId);
	Diagnostic.OwnerId        = std::move(OwnerId);
	Diagnostic.ResolvedPath   = std::move(ResolvedPath);
	Diagnostic.RecordIndex    = RecordIndex;
	Diagnostic.Reason         = std::move(Reason);
	ActiveResult->Manifest.AssetDiagnostics.Add(std::move(Diagnostic));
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
		"world importer ready (manifest -> strict reference validation -> textures -> meshes -> materials "
		"-> entities -> environment -> streaming; every service resolved at call time)");

	bEngineServicesAlive = true;
	return true;
}

void FProjectImporterModule::Shutdown(Maho::FModuleContext& Context)
{
	// Release FIRST, while every service this import used is still installed: this is the ONLY point in
	// the process's life at which the entities / textures / meshes the import created may be handed back
	// (see `ReleaseWorld`). The flag is cleared immediately afterwards, so the host's own `ReleaseWorld`
	// call -- which happens after `Runtime.Shutdown()` -- stays a pure no-op.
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

	/// @brief Fails the import with the FIRST required diagnostic as the human-readable reason.
	///
	/// Every refusal in this function goes through it, so `OutError` and the structured report can never
	/// tell two different stories about the same failure.
	const auto RefuseImport = [this, &OutResult, OutError](const std::string& Fallback) -> bool
	{
		std::string Reason = Fallback;
		for (const Maho::FProjectAssetDiagnostic& Diagnostic : OutResult.Manifest.AssetDiagnostics.Items)
		{
			if (Diagnostic.bRequired)
			{
				Reason = Diagnostic.Reason;
				break;
			}
		}
		OutResult.Checks.push_back(Maho::FProjectCheck{ false, "world import refused: " + Reason });
		ReleaseWorld();
		// Preserve diagnostics and counters, never expose a partial set of stale runtime handles.
		OutResult.Stats.RequiredAssetFailures = OutResult.Manifest.AssetDiagnostics.RequiredAssetFailures;
		OutResult.LogicalInstances.clear();
		OutResult.InstanceIdentities.clear();
		OutResult.Textures.clear();
		OutResult.MeshIds.clear();
		OutResult.MeshSlots.clear();
		OutResult.SubMeshTriangles.clear();
		OutResult.Materials.clear();
		if (OutError != nullptr)
		{
			*OutError = Reason;
		}
		return false;
	};

	std::string Error;
	if (!ParseWorldManifest(Config.ProjectDir, Result.Manifest, &Error))
	{
		Checks.push_back(Maho::FProjectCheck{ false,
			"world_scene_manifest.json parsed + structurally validated [FAILED: " + Error + "]" });
		ActiveResult = nullptr;
		if (OutError != nullptr)
		{
			*OutError = Error;
		}
		return false;
	}
	Checks.push_back(Maho::FProjectCheck{ true,
		"world_scene_manifest.json parsed + structurally validated (world '"
			+ Result.Manifest.WorldName + "', " + std::to_string(Result.Manifest.Meshes.size())
			+ " meshes, " + std::to_string(Result.Manifest.Instances.size()) + " instances, "
			+ std::to_string(Result.Manifest.Textures.size()) + " textures, "
			+ std::to_string(Result.Manifest.AssetDiagnostics.RequiredAssetChecks)
			+ " required reference(s) checked)" });

	Stats.RequiredAssetChecks   = Result.Manifest.AssetDiagnostics.RequiredAssetChecks;
	Stats.RequiredAssetFailures = Result.Manifest.AssetDiagnostics.RequiredAssetFailures;

	// ── the explicit EMPTY WORLD, and the host's permission for one ────────────────────────────────
	//
	// An empty world is a legal package, and it is also the shape a BROKEN manifest used to take, so the
	// two are separated by the bundle's own statement (see `FProjectManifest::bEmptyWorld`) and by the
	// host saying it accepts one. A host that expected a level must never silently receive an empty one.
	if (Result.Manifest.bEmptyWorld && !Config.bAllowEmptyWorld)
	{
		ReportIssue(Maho::EProjectAssetReferenceType::Manifest,
			Maho::EProjectImportStageType::ValidateStructure,
			Maho::EProjectImportValidationType::EmptyWorldNotAllowed, /*bRequired=*/true,
			Result.Manifest.WorldName, "world_scene_manifest.json", Result.Manifest.ManifestPath, 0,
			"the manifest is an explicit empty world but the host did not allow one "
			"(FProjectImportConfig::bAllowEmptyWorld is false)");
		return RefuseImport("the manifest declares an empty world that the host did not allow");
	}

	const FImportServices Services = ResolveServices();
	if (Services.World == nullptr || Services.Codecs == nullptr
		|| (!Config.bSimulationOnly && (Services.Kit == nullptr || Services.Mirror == nullptr)))
	{
		Checks.push_back(Maho::FProjectCheck{ false, Config.bSimulationOnly
			? "the simulation world or codec service is missing"
			: "the render / world / codec stack is present [FAILED: a required service is null]" });
		ReleaseWorld();
		ActiveResult = nullptr;
		if (OutError != nullptr)
		{
			*OutError = "a required engine service is not installed";
		}
		return false;
	}

	if (!Config.bSimulationOnly)
	{
		Stats.bHdrEnabled = Services.Kit->IsHdrPipelineEnabled();
		Checks.push_back(Maho::FProjectCheck{ true,
			std::string("the 3A HDR pipeline state is the HOST's (IsHdrPipelineEnabled() == ")
				+ (Stats.bHdrEnabled ? "true)" : "false)") });
	}

	if (Config.bRequireInstanceIds)
	{
		for (std::size_t Index = 0; Index < Result.Manifest.Instances.size(); ++Index)
		{
			const auto& Instance = Result.Manifest.Instances[Index];
			if (Instance.InstanceId.empty())
			{
				ReportIssue(EProjectAssetReferenceType::Instance, EProjectImportStageType::ValidateStructure,
					EProjectImportValidationType::MissingField, true, Instance.MeshId, Instance.Name,
					Result.Manifest.ManifestPath, static_cast<std::uint32_t>(Index),
					"instance " + std::to_string(Index) + " requires a stable instanceId");
				return RefuseImport("an instance has no persistent identity");
			}
		}
	}

	// ── the STRICT pre-filter: every referenced payload, BEFORE anything is uploaded ───────────────
	if (!ValidateReferences())
	{
		Stats.RequiredAssetChecks   = Result.Manifest.AssetDiagnostics.RequiredAssetChecks;
		Stats.RequiredAssetFailures = Result.Manifest.AssetDiagnostics.RequiredAssetFailures;
		return RefuseImport("a required asset reference could not be resolved");
	}

	if (!LoadTextures())
	{
		Stats.RequiredAssetChecks   = Result.Manifest.AssetDiagnostics.RequiredAssetChecks;
		Stats.RequiredAssetFailures = Result.Manifest.AssetDiagnostics.RequiredAssetFailures;
		return RefuseImport("a required texture could not be decoded or uploaded");
	}
	if (!LoadMeshes())
	{
		Stats.RequiredAssetChecks   = Result.Manifest.AssetDiagnostics.RequiredAssetChecks;
		Stats.RequiredAssetFailures = Result.Manifest.AssetDiagnostics.RequiredAssetFailures;
		return RefuseImport("a required .glb could not be decoded or uploaded");
	}
	BuildMaterials();
	// The engine material registration runs BETWEEN the two steps that depend on it -- it writes
	// `FProjectSurface::MaterialInstanceId` that `BuildMaterials` just created the slot for, and
	// `SpawnInstances` copies that into `FMeshRenderComponent::PrimaryMaterialInstanceId`.
	if (!Config.bSimulationOnly)
	{
		LoadMaterialAssets();
	}
	// Spawning is the step that binds every runtime part to its persistent identity. A refusal there (the
	// world already holds ANOTHER live object under that GUID) means an object's edits would land on
	// somebody else, so the step's failure refuses the import instead of returning a load that looks
	// complete.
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
		return RefuseImport(Reason);
	}
	// The environment is built LAST: its fog base height and its local-light ranking both want the
	// world's real ground, not the origin.
	if (!Config.bSimulationOnly)
	{
		BuildEnvironment();
	}
	// Defer the optional mount until no required stage can fail and leave streaming state behind.
	LoadWaveAPackage();

	if (!Result.Manifest.bEmptyWorld)
	{
		Checks.push_back(Maho::FProjectCheck{ Stats.MeshAssetCount > 0 && Stats.InstanceCount > 0,
			"world content non-empty: " + std::to_string(Stats.MeshAssetCount) + " meshes, "
				+ std::to_string(Stats.TextureCount) + " textures, "
				+ std::to_string(Stats.InstanceCount) + " instances, "
				+ std::to_string(Stats.LightCount) + " lights" });
	}
	else
	{
		Checks.push_back(Maho::FProjectCheck{ true,
			"world content: explicit EMPTY world accepted by the host "
			"(FProjectImportConfig::bAllowEmptyWorld)" });
	}

	bWorldImported = true;
	MAHO_LOG_INFO("ProjectImporter",
		"world imported from '{}': {} meshes / {} textures / {} materials / {} entities, {} required "
		"reference(s) checked, {} cells",
		Result.Manifest.ProjectDir, Stats.MeshAssetCount, Stats.TextureCount, Stats.MaterialCount,
		Stats.InstanceCount, Stats.RequiredAssetChecks, Stats.RegisteredCells);
	// One line for the emissive chain, because "the lamps are black" is indistinguishable from "the manifest
	// had no emissive maps" in a picture. Both halves are the numbers the importer itself resolved.
	MAHO_LOG_INFO("ProjectImporter",
		"emissive chain: {} of {} materials own an emissive map, {} of {} entities carry it",
		Stats.EmissiveMaterials, Stats.MaterialCount, Stats.EmissiveEntities, Stats.InstanceCount);
	// `ActiveResult` deliberately STAYS set: `RefreshEnvironmentLights` writes the live light count into
	// the caller's stats after this function returned, and `ReleaseWorld` is what clears the borrow.
	return true;
}

void FProjectImporterModule::ReleaseWorld()
{
	// Idempotent by construction: every step below tolerates an empty state, and the borrowed result
	// pointer is NEVER dereferenced here (see the note in `ProjectImporterInternal.h`).
	//
	// OWNERSHIP, spelled out because it is the one thing a release path can get fatally wrong: the
	// entities, textures and meshes this import created live in containers / pools that belong to
	// `GameWorld`, `RenderKit` and `Render`, i.e. to OTHER modules, so they may only be touched while this
	// module's own `Shutdown` is still on the stack (`bEngineServicesAlive`). A host object destroyed after
	// `Runtime.Shutdown()` also calls this function -- with the flag false, which is what makes that call
	// safe instead of a use-after-free.
	if (bEngineServicesAlive)
	{
		// ── the world's GPU textures go back FIRST, while the device is unquestionably alive ───────────
		//
		// `LoadTextures` created one texture per referenced material map through the render kit's direct
		// upload door. Those handles are neither asset mirrors nor a feature's resources, so THIS function
		// is the only place that can hand them back -- and it must do so before the device teardown, or
		// `IRHI::ShutdownDevice` reclaims them as leaked hardware handles. Returning them here (and not only
		// in `RenderKit::Shutdown`) is what makes a long-lived host's `ImportWorld` / `ReleaseWorld` cycle
		// leak-free: the kit's own registry is a BACKSTOP for a caller that forgets, not the mechanism this
		// importer relies on.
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
		// Return uploaded GPU meshes to RenderKit (which frees both CPU mirror and GPU geometry pool).
		if (const FImportServices Services = ResolveServices(); Services.Kit != nullptr)
		{
			std::size_t Released = 0;
			for (const std::uint32_t MeshId : OwnedMeshIds)
			{
				if (MeshId != Maho::KInvalidMeshId && Services.Kit->DestroyStaticMesh(MeshId))
				{
					++Released;
				}
			}
			if (Released > 0)
			{
				MAHO_LOG_INFO("ProjectImporter",
					"world released: {} GPU mesh(es) returned to the geometry pool ({} still live)",
					Released, Services.Render->GetLiveMeshGeometryCount());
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
		// ── the engine MATERIAL objects go back too, INSTANCES FIRST ─────────────────────────────────
		//
		// Two reasons for the order and both are hard:
		//   1. an instance's parameter block lives inside a `MaterialParamSSBO` slot its parent's layout
		//      sized (`GetInstanceIndex`), so unregistering the parent while a child is live leaves the
		//      service holding an index into a layout that no longer exists;
		//   2. `Material->Shutdown()` performs a zero-leak check of its own, and a survivor would be
		//      reported as a leak this importer created.
		//
		// `GetMaterialService()` is a header-only probe, so this is a no-op in a process that never
		// installed `Material.dll` -- exactly like every other optional service in this function.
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
	// Whether or not the services were still alive, this import no longer owns a GPU handle: keeping stale
	// values would make a second `ReleaseWorld` (or the next `ImportWorld`) hand back a recycled one.
	OwnedWorldTextures.clear();
	OwnedMeshIds.clear();
	OwnedMaterialMasters.clear();
	OwnedMaterialInstances.clear();
	// The synthesised ORM handles are IN `OwnedWorldTextures` (same upload door), so this map is only the
	// lookup `BuildMaterials` reads: it must not survive the world it describes.
	SynthesizedOrmByMaterial.clear();
	SrgbTextureIds.clear();
	BaseEnvironment = Maho::FRenderSceneEnvironment{};
	SupplementLights.clear();
	LastLightFocus = Maho::FVec3{};
	bWorldImported = false;
	ActiveResult = nullptr;
}

void FProjectImporterModule::RefreshEnvironmentLights(const Maho::FVec3& Focus)
{
	if (ActiveResult != nullptr && !Config.bSimulationOnly)
	{
		UpdateEnvironmentLights(Focus);
	}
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
	// The manifest-only door. Deliberately a one-line delegation: the parser is the SAME function
	// `ImportWorld` runs, so "what this bundle says" and "what the import consumed" cannot diverge -- a
	// second entry point that re-implemented part of the read would be a second set of defaults, clamps and
	// validations, which is exactly the drift this plugin exists to prevent.
	//
	// No engine object and no service is touched here (see `ManifestParser.cpp`'s header), which is why a
	// tool / test with no device at all can grade the parse path -- and it deliberately opens NO binary
	// payload, so a bundle is not refused here for a `.glb` the caller never asked it to load.
	return ParseWorldManifest(ProjectDir, OutManifest, OutError);
}

// ── check helpers ──────────────────────────────────────────────────────────────────────────────

void FProjectImporterModule::Fail(const std::string& Label, const std::string& Reason)
{
	if (ActiveResult == nullptr)
	{
		MAHO_LOG_ERROR("ProjectImporter", "{}: {}", Label, Reason);
		return;
	}
	ActiveResult->Checks.push_back(Maho::FProjectCheck{ false, Label + " [FAILED: " + Reason + "]" });
}

} // namespace ProjectImportDetail
} // namespace Maho

// World import requires the host to install GameWorld (which owns the ECS registry).
// CPU asset inspection does not. ImportWorld probes it before acquiring anything,
// and ReleaseWorld resolves it again on teardown, never holding a borrowed world.
static constexpr const char* KProjectImporterDependencies[] = { "Asset",
	"StandardAssets", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(Maho::ProjectImportDetail::FProjectImporterModule, "ProjectImporter",
	KProjectImporterDependencies)
