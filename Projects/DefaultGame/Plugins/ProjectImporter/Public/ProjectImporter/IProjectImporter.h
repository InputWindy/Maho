/// @file
/// @brief The ONE public contract of `ProjectImporter.dll`: "turn a native scene package directory into a
///        loaded, lit, streamed Maho world -- in a single call".
///
/// The whole point of this plugin is that a host does not have to know HOW a converted world is
/// assembled. It says WHERE the bundle is (a directory holding `world_scene_manifest.json` and the
/// `.glb` / `.png` / `.mcmat` files the manifest names) and WHAT it wants mounted (the WorldPartition
/// streaming package, a texture ceiling, whether an explicit empty world is acceptable), and it gets back:
///   1. a READ-ONLY description of the world (`Manifest`) -- the host's own gameplay layer places
///      player starts, beacons and benchmark poses from it;
///   2. the numbers it prints (`Stats`) and the falsifiable gate rows (`Checks`) the acceptance run
///      replays into its own tracker;
///   3. the engine-side handle maps (`FindTexture` / `FindSubMesh` / `FindSurface`), so a host that wants
///      to reuse the uploaded GPU textures or a resolved PBR surface can ask for them by IDENTITY
///      instead of importing anything twice;
///   4. the structured per-reference diagnostics (`Manifest.AssetDiagnostics`), so a REFUSED bundle says
///      exactly which reference was bad, in which stage, at which array index.
///
/// Why the interface is this small: every step of the import is a deterministic function of the bundle.
/// There is deliberately NO "load the meshes, then let me spawn" half-API, because a host that could
/// interleave those two would be able to leave the engine in a half-loaded state -- and "no half-loaded
/// world, ever" is the guarantee this plugin exists to provide.
///
/// Dependency red line: this header is HEADER-ONLY. A consumer links zero plugin `.lib`; the service is
/// reached through `Maho::GetProjectImporter()` (`GetService<T>()`) at run time, so a process that never
/// installs `ProjectImporter.dll` simply gets `nullptr` and keeps working.
///
/// Naming: every classification field is spelled `Type`, per the engine-wide rule.
#pragma once

#include <ProjectImporter/ProjectImporterTypes.h>
#include <ProjectImporter/RenderAssetInputs.h>

#include <Components/StandardComponents.h>
#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Maho
{

/// @brief What the caller must hand the importer: everything comes from the host's command line, the
///        plugin never decides anything the caller could have said.
struct FProjectImportConfig
{
	/// @brief The converted-project directory (holds `world_scene_manifest.json`; searched recursively).
	std::filesystem::path ProjectDir;

	/// @brief Mount the `.mworld` package on the WorldPartition streaming layer.
	bool bMountStreaming = true;

	/// @brief OPTIONAL upload budget: the largest texture edge this import may upload (`0` = no budget).
	///
	/// A6: the default is `0`, i.e. "keep the source resolution" -- resolution is author data and the
	/// importer has no opinion about it. A host that really needs a ceiling (a low-memory device, a
	/// thumbnail bake) states it here, and every reduction is then reported
	/// (`FProjectImportStats::TexturesDownsampled` / `TextureSourceMaxEdge` / `TextureUploadMaxEdge`).
	/// The reduction itself is an AREA BOX FILTER, so a downsampled checker plate reads as the same
	/// material at a lower resolution instead of aliasing into moire.
	std::uint32_t MaxTextureEdge = ProjectImport::KDefaultTextureEdgeBudget;

	/// @brief Whether a bundle that declares an EXPLICIT empty world may import successfully.
	///
	/// An empty world is a legal package: a level whose props are all streamed in later, or a benchmark
	/// bundle that only ships an environment. It is also the exact shape a BROKEN manifest used to take,
	/// so the two are separated by the bundle's own statement and never by counting instances
	/// (`FProjectManifest::bEmptyWorld` is only set from "both arrays are present and empty" or "a named
	/// world with no content at all"). With this `false` (the default) such a bundle is REFUSED with an
	/// `EmptyWorldNotAllowed` diagnostic, because a host that expected a level must not silently get an
	/// empty one; a host that accepts one sets it to `true` and gets a successful, honest empty import.
	bool bAllowEmptyWorld = false;

	/// @brief Decode and instantiate the native package without any presentation services.
	/// Required references, geometry, identities and cameras follow the same import rules.
	bool bSimulationOnly = false;

	/// @brief Reject anonymous logical objects when a caller needs stable cross-run references.
	bool bRequireInstanceIds = false;
};

/// @brief A live ECS slot of a logical instance. The handle is valid only for this world lifetime.
struct FProjectInstancePart
{
	std::uint32_t MaterialSlotIndex = 0;
	FEntity       Entity{};
	FEntityGuid   Guid{};
};

/// @brief One instance in manifest order. The index is a source lookup, never a persistent ID.
/// Legacy packages leave both master and part GUIDs invalid. Filtered parts have no live entry.
struct FProjectLogicalInstance
{
	std::size_t                       ManifestIndex = 0;
	FEntityGuid                       MasterGuid{};
	FTransformComponent               InitialTransform{};
	std::vector<FProjectInstancePart> Parts;
};

/// @brief What the import produced: the host reads this and never has to assemble anything itself.
///
/// @note The object belongs to the CALLER and must outlive `IProjectImporter::ReleaseWorld()`: the
///       importer writes the live `Stats` of `RefreshEnvironmentLights` into it (the local-light count
///       changes every time the focus moves), so a copy taken before the last refresh would be stale.
struct FProjectImportResult
{
	/// @brief The parsed manifest (material / instance / mesh / light / camera / start data, read-only).
	FProjectManifest Manifest;

	/// @brief Counters, timings and the downsample / skip accounting the host prints.
	FProjectImportStats Stats;

	/// @brief The falsifiable rows, isomorphic with the pre-plugin `--test-play-world` gate list.
	std::vector<FProjectCheck> Checks;

	// ── Engine-side handle maps (filled by `ImportWorld`, queried by the host's gameplay layer) ──

	/// @brief `textureId` -> the GPU texture the importer uploaded for it.
	std::unordered_map<std::string, Maho::FRHITextureHandle> Textures;

	/// @brief `glb mesh id` -> the GPU mesh its FIRST slot uploaded (the legacy one-mesh view).
	std::unordered_map<std::string, std::uint32_t> MeshIds;

	/// @brief `glb mesh id` -> EVERY decoded slot. In CPU mode the GPU mesh id stays invalid.
	std::unordered_map<std::string, std::vector<FProjectMeshSlot>> MeshSlots;

	/// @brief GPU mesh id -> the triangles it draws (the cluster estimate's input).
	std::unordered_map<std::uint32_t, std::uint32_t> SubMeshTriangles;

	/// @brief `materialId` -> the PBR + shading-model surface the renderer was handed.
	std::unordered_map<std::string, FProjectSurface> Materials;

	/// @brief T08: `instanceId` -> the persistent identities that instance owns, SORTED by `instanceId`.
	///
	/// Only instances whose manifest entry carries an `instanceId` appear here: a legacy bundle declares no
	/// identity, and the importer does not invent one. Every listed identity is registered in
	/// `IGameWorld`'s GUID table before the load returns, so a project document can address an imported
	/// object by identity immediately after the load -- and can recompute the same GUIDs itself
	/// (`ProjectImport::DeriveInstanceSlotGuid`), which is why this list is a receipt rather than a second
	/// source of truth.
	std::vector<FProjectInstanceIdentity> InstanceIdentities;

	/// @brief `true` when this world was loaded through the WHOLE-MESH path (see `WorldAssets.cpp`).
	bool bWholeMeshWorld = false;

	/// @brief Live logical objects with their actual part handles, independent of GPU uploads.
	std::vector<FProjectLogicalInstance> LogicalInstances;

	/// @brief The GPU texture of `TextureId` (`{}` when the bundle declared no such texture).
	[[nodiscard]] FRHITextureHandle FindTexture(std::string_view TextureId) const
	{
		const auto It = Textures.find(std::string(TextureId));
		return (It != Textures.end()) ? It->second : FRHITextureHandle{};
	}

	/// @brief The GPU mesh that draws material slot `SlotIndex` of `MeshId` (`KInvalidMeshId` if absent).
	[[nodiscard]] std::uint32_t FindSubMesh(std::string_view MeshId, std::uint32_t SlotIndex) const
	{
		const auto It = MeshSlots.find(std::string(MeshId));
		if (It == MeshSlots.end())
		{
			return KInvalidMeshId;
		}
		for (const FProjectMeshSlot& Slot : It->second)
		{
			if (Slot.MaterialSlotIndex == SlotIndex)
			{
				return Slot.MeshId;
			}
		}
		return KInvalidMeshId;
	}

	/// @brief The resolved surface of `MaterialId` (`nullptr` when the bundle declared no such material).
	[[nodiscard]] const FProjectSurface* FindSurface(std::string_view MaterialId) const
	{
		const auto It = Materials.find(std::string(MaterialId));
		return (It != Materials.end()) ? &It->second : nullptr;
	}

	/// @brief Resolves one manifest-relative path against `Manifest.ProjectDir` (absolute paths pass
	///        through untouched).
	///
	/// The host needs this for the one thing the importer does not own: decoding a `ueReferenceShot`
	/// next to a benchmark capture.
	[[nodiscard]] std::filesystem::path ResolveProjectPath(std::string_view Relative) const
	{
		std::filesystem::path Path = ProjectImport::PathFromText(Relative);
		if (Path.is_absolute())
		{
			return Path;
		}
		return ProjectImport::PathFromText(Manifest.ProjectDir) / Path;
	}
};

/// @brief The importer service: one import, one release, one per-frame light re-rank.
///
/// Lifetime / ownership rule: this plugin owns NO service's lifetime. Every renderer / ECS / partition
/// pointer is resolved through `Maho::GetService<T>()` inside `ImportWorld` (so a simulation host
/// can import without presentation services by setting `bSimulationOnly`), and `ReleaseWorld` only frees
/// what `ImportWorld` itself created. Import and release run at the structural barrier,
/// outside the render read phase and after all CPU recording tasks have joined.
class IProjectImporter
{
public:
	virtual ~IProjectImporter() = default;

	/// @brief One-shot import: manifest -> strict reference validation -> textures -> meshes -> materials
	///        -> entities -> environment -> streaming mount.
	///
	/// EVERY referenced asset is validated BEFORE anything is uploaded or spawned, and a required failure
	/// anywhere (a missing / empty id, a dangling reference, a wrong JSON array type, a duplicate id, an
	/// unsupported skeletal instance, an unreadable / truncated / corrupt `.glb` or `.png`, a corrupt or
	/// wrong-revision `.mcmat`) REFUSES the import: `ReleaseWorld()` then destroys every texture, mesh and
	/// entity it had created, so the engine is back at its pre-import baseline instead of half loaded.
	///
	/// @param Config    Where the bundle is and what to mount (the host's command line).
	/// @param OutResult The import's result; it must outlive `ReleaseWorld` (see `FProjectImportResult`).
	/// @param OutError  A human-readable reason on failure (`nullptr` is allowed).
	/// @return `true` only when the world is COMPLETE. Every failure path fills
	///         `OutResult.Manifest.AssetDiagnostics` with the structured cause and leaves the engine in an
	///         "empty world" state -- it never half-loads (a half-loaded world renders holes, which is worse
	///         than an honest failure).
	virtual bool ImportWorld(const FProjectImportConfig& Config,
	                         FProjectImportResult& OutResult, std::string* OutError) = 0;

	/// @brief Releases every GPU / ECS / material resource this import created. IDEMPOTENT.
	///
	/// "Back to baseline" is the contract, not "mostly free": every texture uploaded through the render
	/// kit, every static mesh uploaded into the render mesh pool, every material instance / master
	/// registered with the material service and every ECS entity this import created is handed back, so a
	/// failed import can be followed by another import in the same process without leaking a single handle.
	virtual void ReleaseWorld() = 0;

	/// @brief Re-ranks the local-light table around `Focus` and publishes the environment.
	///
	/// The table is the `KMaxEnvironmentLights` NEAREST local lights to the focus, plus whatever the host
	/// declared through `SetSupplementLights`. A host calls this whenever it moves the eye or switches a
	/// benchmark pose, so a 200 m level is always lit by the lamps nearest the CAMERA rather than the ones
	/// nearest the spawn point.
	virtual void RefreshEnvironmentLights(const FVec3& Focus) = 0;

	/// @brief Declares the point lights the HOST's gameplay layer contributes (see the struct's docs).
	///
	/// Not part of the original load path: it exists because the light table is one ranked budget, and a
	/// game mode (a relic beacon, a pickup) must be able to add to it without re-implementing the ranking.
	/// The importer keeps a COPY, so the span only has to live for the call.
	virtual void SetSupplementLights(std::span<const FProjectSupplementLight> Lights) = 0;

	/// @brief `true` while a complete world is imported (`false` after `ReleaseWorld`).
	[[nodiscard]] virtual bool IsWorldImported() const noexcept = 0;

	/// @brief Re-reads the WorldPartition cell statistics around `Focus` (the HUD's live counters).
	virtual void RefreshCellStatistics(const FVec3& Focus) = 0;

	// ── R6B: the MANIFEST-ONLY door (APPENDED to the interface) ────────────────────────────────────
	//
	// Appended at the end to preserve existing method slots. Inserting a
	// virtual anywhere above would shift the vtable slot of every method declared after it.
	//
	// Why this exists at all: `ImportWorld` is all-or-nothing and needs the whole render / world / codec
	// stack, so there was no way to grade the PARSER -- the layer that turns author text into physical
	// values -- without a device. Every argument this function needs is a file path, and every value it
	// produces is a POD, so a tool, an inspector or a contract test can now ask "what did this bundle say
	// about its atmosphere / its light units" and get the same answer `ImportWorld` gets, with no service
	// installed. It touches no engine object and mutates nothing: the manifest is the return value.
	//
	/// @param ProjectDir The bundle directory (the manifest is searched recursively, like the import).
	/// @param OutManifest Replaced with the parsed manifest (`FProjectManifest{}` on failure).
	/// @param OutError A human-readable reason on failure (`nullptr` is allowed).
	/// @return `true` when a `world_scene_manifest.json` was found, read, parsed AND is structurally valid.
	///
	/// This door runs the SAME parser (and therefore the same structural validation) `ImportWorld` runs, so
	/// a document whose required keys are missing / empty / of the wrong JSON type, whose ids collide, or
	/// that names an unsupported capability answers `false` here too -- with the exact cause in
	/// `OutManifest.AssetDiagnostics`. It deliberately does NOT touch a binary payload: no `.glb` / `.png` /
	/// `.mcmat` is opened, so a tool with no device can grade the document alone.
	virtual bool LoadWorldManifest(const std::filesystem::path& ProjectDir, FProjectManifest& OutManifest,
		std::string* OutError) = 0;

	/// CPU-only snapshot. Requires StandardAssets for images. Failure empties Out.
	virtual bool LoadRenderAssetInputs(const std::filesystem::path& ProjectDir,
		const FRenderAssetSelection& Selection, FRenderAssetInputs& Out, std::string* OutError) = 0;
};

/// @brief Anonymous service probe (header-only, `nullptr` when `ProjectImporter.dll` is absent).
///
/// A consumer never links this plugin: it calls this and works with whatever it gets, so a build without
/// `ProjectImporter.dll` degrades to "no world" instead of failing to load.
[[nodiscard]] inline IProjectImporter* GetProjectImporter() noexcept
{
	return GetService<IProjectImporter>();
}

} // namespace Maho
