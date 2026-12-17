/// @file
/// @brief The PRIVATE declaration of the `ProjectImporter` module: one class that is simultaneously the
///        `IModule` and the `IProjectImporter` service, split across five translation units so each step
///        of the import lives in the file its name promises.
///
/// Why a private header instead of "everything inline in the module .cpp": the import is one long,
/// strictly ordered pipeline whose steps share a large amount of state (the parsed manifest, the GPU
/// handle maps, the base environment the light re-rank mutates). Keeping the STATE in one class and the
/// STEPS in one file each is what lets a reader answer "where is the texture upload?" and "who owns the
/// uploaded mesh ids?" without scrolling a few thousand lines.
///
/// STATE ACCESS RULE: every step reads and writes the CALLER's `FProjectImportResult` (`ActiveResult`),
/// never a private copy. That is deliberate and load-bearing -- `RefreshEnvironmentLights` changes
/// `Stats.EnvironmentLights` after `ImportWorld` returned, and a copy taken at import time would report a
/// stale light count in the host's summary line.
///
/// VALIDATION ORDER RULE: `ValidateReferences` runs BEFORE any upload or spawn, so the common failure
/// (a bundle naming a file that is absent / truncated / corrupt) never leaves a half-built world behind.
/// The release path still exists and is still complete, because a GPU upload can also fail on its own.
///
/// @note `ActiveResult` is a BORROWED pointer. It is set by `ImportWorld`, cleared by `ReleaseWorld`, and
///       `Shutdown` must never dereference it: the host's result object is destroyed with the host, which
///       happens before the module is unloaded.
#pragma once

#include <ProjectImporter/IProjectImporter.h>

#include <Components/StandardComponents.h>
#include <Core/Module/Module.h>
#include <ECS/EntityQuery.h>
#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
#include <Log/ILog.h>
// The engine material service the importer REGISTERS cooked `.mcmat` / source `.mmat` files with.
// HEADER-ONLY (`Material.Interfaces` is an include path), so `Material.dll` is resolved through
// `Maho::GetMaterialService()` at call time and NOT ONE BYTE of its `.lib` is linked -- a process without
// it imports the world exactly as before, with zero registered materials.
#include <Material/IMaterial.h>
#include <Math/IMath.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <SceneMirror/ISceneMirror.h>
#include <StandardAssets/StandardAssets.h>
#include <WorldPartition/IWorldPartition.h>

#include "GlbLoader.h"
#include "MiniJson.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho
{
namespace ProjectImportDetail
{

struct FRenderManifestSource
{
	MahoProjectImportJson::FJsonValue Root;
	FRenderAssetRead Read;
};

[[nodiscard]] EProjectImportValidationType ValidatePngStructure(std::span<const std::byte> Bytes,
	std::string& OutReason);

[[nodiscard]] bool DecodeRenderSections(std::span<const std::byte> Bytes,
	FRenderAssetMesh& Mesh, std::string& Error);

[[nodiscard]] bool ResolveRenderInput(const std::filesystem::path& Root,
	const std::filesystem::path& Path, std::filesystem::path& Canonical, std::string& Relative);

/// @brief The import pipeline: `IModule` + the anonymous `IProjectImporter` service.
class FProjectImporterModule final : public Maho::IModule, public Maho::IProjectImporter
{
public:
	FProjectImporterModule()           = default;
	~FProjectImporterModule() override = default;

	FProjectImporterModule(const FProjectImporterModule&)            = delete;
	FProjectImporterModule& operator=(const FProjectImporterModule&) = delete;

	// ── IModule ─────────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IProjectImporter ────────────────────────────────────────────────────────────────────────
	bool ImportWorld(const Maho::FProjectImportConfig& ImportConfig,
		Maho::FProjectImportResult& OutResult, std::string* OutError) override;
	void ReleaseWorld() override;
	void RefreshEnvironmentLights(const Maho::FVec3& Focus) override;
	void SetSupplementLights(std::span<const Maho::FProjectSupplementLight> Lights) override;
	[[nodiscard]] bool IsWorldImported() const noexcept override;
	void RefreshCellStatistics(const Maho::FVec3& Focus) override;
	/// @brief The manifest-only door -- the public face of the private `ParseWorldManifest` below.
	[[nodiscard]] bool LoadWorldManifest(const std::filesystem::path& ProjectDir,
		Maho::FProjectManifest& OutManifest, std::string* OutError) override;
	[[nodiscard]] bool LoadRenderAssetInputs(const std::filesystem::path& ProjectDir,
		const FRenderAssetSelection& Selection, FRenderAssetInputs& Out, std::string* OutError) override;

private:
	// ── the services THIS plugin resolves, all of them OPTIONAL by construction ─────────────────
	//
	// A CLI process that installs no `RenderKit.dll` / `WorldPartition.dll` still loads the manifest and
	// reports exactly which handle it could not produce, instead of crashing.
	struct FImportServices
	{
		Maho::IGameWorld*                 World     = nullptr;
		Maho::ISceneMirror*               Mirror    = nullptr;
		Maho::IRenderKitService*          Kit       = nullptr;
		Maho::IStandardAssetCodecService* Codecs    = nullptr;
		Maho::IRenderService*             Render    = nullptr;
		Maho::IWorldPartitionService*     Partition = nullptr;
	};

	/// @brief Resolves every service the import (and the light re-rank) needs, right now.
	[[nodiscard]] static FImportServices ResolveServices() noexcept;

	// ── diagnostics ────────────────────────────────────────────────────────────────────────────
	/// @brief Records ONE structured diagnostic on the caller's manifest report.
	///
	/// The single writer of `FProjectManifest::AssetDiagnostics`, so every stage reports the same shape of
	/// fact and the counters in `FProjectAssetDiagnostics` can never drift from the item list.
	void ReportIssue(Maho::EProjectAssetReferenceType ReferenceType, Maho::EProjectImportStageType StageType,
		Maho::EProjectImportValidationType ValidationType, bool bRequired, std::string AssetId,
		std::string OwnerId, std::string ResolvedPath, std::uint32_t RecordIndex, std::string Reason);

	// ── ManifestParser.cpp ──────────────────────────────────────────────────────────────────────
	/// @brief Parses + structurally validates `world_scene_manifest.json` from `ProjectDir`.
	///
	/// The PRIVATE half of the pair: `ImportWorld` and the public `LoadWorldManifest` above both call it, so
	/// there is one parser and two doors to it. Structural validation (required keys, JSON types, duplicate
	/// ids, dangling references, unsupported capabilities, the explicit-empty-world statement) happens HERE,
	/// on the RAW document, before any record could be filtered away.
	[[nodiscard]] static bool ParseWorldManifest(const std::filesystem::path& ProjectDir,
		Maho::FProjectManifest& Out, std::string* OutError, FRenderManifestSource* Source = nullptr);

	// ── WorldStreaming.cpp ──────────────────────────────────────────────────────────────────────
	/// @brief Mounts the Wave A `.mworld` package (`GameWorld::LoadWorldPackageFromDirectory`).
	void LoadWaveAPackage();
	/// @brief Re-reads the live cell statistics around `Focus` (the HUD's counters).
	void UpdateCellStatistics(const Maho::FVec3& Focus);

	// ── WorldAssets.cpp ─────────────────────────────────────────────────────────────────────────
	/// @brief The STRICT pre-filter: proves every referenced payload is present and intact BEFORE an upload.
	///
	/// Checks, in this order and on the RAW manifest (never on a filtered view):
	///   - every instance / skeletal instance names a `meshId` the manifest declares;
	///   - every referenced `meshes[]` record names a `.glb` that exists, is a Binary glTF 2.0 container and
	///     whose declared chunk lengths agree with its real size (the truncated / corrupt cases);
	///   - every material's albedo / normal / ORM / emissive / ramp texture id is declared, and every
	///     referenced `.png` exists, has a valid signature and a complete chunk stream;
	///   - every `materials[].mmatPath` resolves, and its sibling cooked `.mcmat` (when present) decodes:
	///     magic `MHMC`, container version 1, the current material ABI version, and an intact payload hash.
	///
	/// @return `false` when at least one REQUIRED check failed (the caller releases and refuses).
	[[nodiscard]] bool ValidateReferences();
	/// @brief Decodes + uploads every texture a material references (downsampled once, on the CPU).
	[[nodiscard]] bool LoadTextures();
	/// @brief Parses + uploads every `.glb` a spawned instance references, split per material slot.
	[[nodiscard]] bool LoadMeshes();
	/// @brief Resolves the manifest's materials into the exact surface the renderer consumes.
	void BuildMaterials();
	/// @brief Registers the converted `.mmat.json` / `.mmatinst.json` files with `IMaterialService`.
	///
	/// Runs BETWEEN `BuildMaterials` (it writes `FProjectSurface::MaterialInstanceId`) and `SpawnInstances`
	/// (it reads it into `FMeshRenderComponent::PrimaryMaterialInstanceId`). Every failure is COUNTED and
	/// the world still loads: a material the engine's own analyzer rejects keeps the surface it already has.
	void LoadMaterialAssets();
	/// @brief Instantiates every manifest instance as one ECS entity per material slot.
	///
	/// @return `false` when a persistent identity could not be bound (the world already holds a DIFFERENT
	///         live object under that GUID). Nothing is half-imported in that case: `ImportWorld` releases
	///         what this step created and fails with the reason.
	[[nodiscard]] bool SpawnInstances();
	/// @brief How many resolved materials use `ShadingModel` (`0` / `1` / `2` / `3` / `4`).
	[[nodiscard]] std::size_t CountShadingModel(std::uint32_t ShadingModel) const noexcept;
	/// @brief `true` when material slot `SlotIndex` of `Instance` is a leftover EDITOR white-box surface.
	[[nodiscard]] bool IsBlockoutSlotMaterial(const Maho::FProjectInstanceDesc& Instance,
		std::uint32_t SlotIndex) const noexcept;

	// ── WorldEnvironment.cpp ────────────────────────────────────────────────────────────────────
	/// @brief Builds + publishes the sun / sky / fog / grade and the first local-light table.
	void BuildEnvironment();
	/// @brief The world height the fog's base sits at (the playable ground, not the raw bounds).
	[[nodiscard]] float GroundReferenceHeight() const noexcept;
	/// @brief The focus the FIRST light ranking uses (the player start: the character does not exist yet).
	[[nodiscard]] Maho::FVec3 ImportFocusPosition() const noexcept;
	/// @brief Rebuilds the local-light table: the nearest manifest lights + the host's supplement lights.
	void UpdateEnvironmentLights(const Maho::FVec3& Focus);
	/// @brief UE intensity -> this engine's linear radiance, honouring the authoring UNIT (F4).
	[[nodiscard]] static float LumensToRadiance(float Intensity,
		Maho::FProjectLightDesc::EIntensityUnit Unit) noexcept;

	// ── check helpers ───────────────────────────────────────────────────────────────────────────
	void Fail(const std::string& Label, const std::string& Reason);

	// ── state ──────────────────────────────────────────────────────────────────────────────────
	/// @brief The CALLER's result (see the note in this file's header): never null while imported.
	Maho::FProjectImportResult* ActiveResult = nullptr;

	/// @brief The configuration `ImportWorld` was called with (every step reads it).
	Maho::FProjectImportConfig Config{};

	/// @brief `true` between a successful `ImportWorld` and `ReleaseWorld`.
	bool bWorldImported = false;

	/// @brief `true` only while this module's own `Shutdown` has not yet withdrawn the service.
	///
	/// It gates the one thing `ReleaseWorld` may not do after the runtime is gone: call back into
	/// `IGameWorld` / `IRenderKitService` / `IRenderService` to destroy the entities, textures and meshes
	/// this import created. Those services live in OTHER modules, so once the process has shut its module
	/// graph down, their pointers are stale -- and a host object destroyed after `Runtime.Shutdown()` still
	/// calls `ReleaseWorld()`. With the flag false, that call is a pure, safe no-op.
	bool bEngineServicesAlive = false;

	/// @brief The environment WITHOUT its local lights: the base every re-rank copies from.
	Maho::FRenderSceneEnvironment BaseEnvironment{};

	/// @brief The last focus the light table was ranked around (diagnostics only).
	Maho::FVec3 LastLightFocus{};

	/// @brief The lights the HOST's gameplay layer contributes, verbatim (see `SetSupplementLights`).
	std::vector<Maho::FProjectSupplementLight> SupplementLights;

	/// @brief Every ECS entity this import created, so `ReleaseWorld` can destroy exactly its own rows.
	///
	/// Tracked in the MODULE and not in the result on purpose: `ReleaseWorld` also runs from `Shutdown`,
	/// by which time the caller's result object is already gone.
	std::vector<Maho::FEntity> OwnedEntities;

	/// @brief Every GPU texture this import created through `IRenderKitService::CreateTextureFromRgba8(Ex)`.
	///
	/// Tracked in the MODULE, not read back from the caller's result: `ReleaseWorld` must be able to hand
	/// the textures back WITHOUT dereferencing the borrowed `ActiveResult`, which by then may already belong
	/// to a destroyed host.
	///
	/// Why the import has to own them at all: the `CreateTextureFromRgba8` door is a direct upload, so these
	/// handles are neither asset mirrors (no asset handle names them) nor a feature's resources -- nothing in
	/// the engine would ever free them. A converted level uploads one per referenced material map, so an
	/// import that does not return this list is the "reclaimed N leaked GPU resource handle(s)" report
	/// verbatim. `ReleaseWorld` returns them while the render kit and the device are alive.
	std::vector<Maho::FRHITextureHandle> OwnedWorldTextures;

	/// @brief Every GPU mesh this import uploaded through `IRenderKitService::UploadStaticMesh(Raw)`.
	///
	/// The geometry pool's ONLY release path is `IRenderService::DestroyMeshGeometry`, and `RenderKit`
	/// keeps no mesh registry of its own, so these ids are the entire record of what the import put in that
	/// pool. Releasing them is what keeps an `ImportWorld` / `ReleaseWorld` cycle at zero live geometry
	/// (and what makes `IRenderService::GetLiveMeshGeometryCount()` return to its pre-import value).
	std::vector<std::uint32_t> OwnedMeshIds;

	/// @brief `materialId` -> the ORM texture `LoadTextures` COMPOSED from split R / M / AO maps.
	///
	/// A separate lookup from `FProjectImportResult::Textures` because a synthesised map has no manifest
	/// `textureId` to be keyed by: it is a product of ONE material, not a decoded file. `BuildMaterials`
	/// reads this FIRST (a packed `ormTextureId` still wins) and the resulting handle is what the surface
	/// publishes. The handles are ALSO in `OwnedWorldTextures` (same upload door), so `ReleaseWorld`
	/// returns them with everything else.
	std::unordered_map<std::string, Maho::FRHITextureHandle> SynthesizedOrmByMaterial;

	/// @brief The texture ids `LoadTextures` really uploaded as `R8G8B8A8_SRGB`.
	///
	/// `BuildMaterials` derives `FProjectSurface::bAlbedoSrgb` / `bEmissiveSrgb` from THIS set and not from
	/// the manifest, because the flag has to describe the texture that exists: an upload that degraded to
	/// UNORM must not tell the fragment stage to skip its `pow(2.2)` decode.
	std::unordered_set<std::string> SrgbTextureIds;

	// ── the `IMaterialService` objects this import OWNS ────────────────────────────────────────────────
	//
	// Tracked in the MODULE for exactly the reason the entities / textures / meshes above are: `ReleaseWorld`
	// must hand them back without dereferencing the borrowed `ActiveResult`, and it runs from `Shutdown` too.
	//
	// The ORDER of the two lists is load-bearing on release: an instance must be destroyed BEFORE its parent
	// master, or the service is asked to unregister a material that still has live children.
	std::vector<Maho::FMaterialHandle>         OwnedMaterialMasters;
	std::vector<Maho::FMaterialInstanceHandle> OwnedMaterialInstances;
};

} // namespace ProjectImportDetail
} // namespace Maho
