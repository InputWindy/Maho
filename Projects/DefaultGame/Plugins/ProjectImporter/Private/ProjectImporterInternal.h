/// @file
/// @brief The PRIVATE declaration of the `ProjectImporter` module: one class that is simultaneously the
///        `IModule` and the `IProjectImporter` service, split across six translation units so each step
///        of the import lives in the file its name promises.
///
/// Why a private header instead of "everything inline in the module .cpp": the import is one long,
/// strictly ordered pipeline whose steps share a large amount of state (the parsed manifest, the GPU
/// handle maps, the CPU geometry the collision bake re-reads, the base environment the light re-rank
/// mutates). Keeping the STATE in one class and the STEPS in one file each is what lets a reader answer
/// "where is the texture upload?" and "who owns the CPU triangle soup?" without scrolling 3k lines -- and
/// it is the same split the pre-plugin host header had, so every function body below is the body that
/// was proven on the 27-shot benchmark.
///
/// STATE ACCESS RULE: every step reads and writes the CALLER's `FProjectImportResult` (`ActiveResult`),
/// never a private copy. That is deliberate and load-bearing -- `RefreshEnvironmentLights` changes
/// `Stats.EnvironmentLights` after `ImportWorld` returned, and a copy taken at import time would report a
/// stale light count in the host's summary line.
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
// Gap #1 / 1.3: the engine material service the importer REGISTERS the converted `.mmat` / `.mmatinst` files
// with. HEADER-ONLY (`Material.Interfaces` is an include path and its transitive `*.Interfaces`), so
// `Material.dll` is resolved through `Maho::GetMaterialService()` at call time and NOT ONE BYTE of its `.lib`
// is linked -- a process without it imports the world exactly as before, with zero registered materials.
#include <Material/IMaterial.h>
#include <Math/IMath.h>
#include <Physics/IPhysics.h>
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
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho
{
namespace ProjectImportDetail
{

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
	/// @brief R6B: the manifest-only door -- the public face of the private `ParseWorldManifest` below.
	[[nodiscard]] bool LoadWorldManifest(const std::filesystem::path& ProjectDir,
		Maho::FProjectManifest& OutManifest, std::string* OutError) override;

private:
	// ── the services THIS plugin resolves, all of them OPTIONAL by construction ─────────────────
	//
	// A CLI process that installs no `RenderKit.dll` / `Physics.dll` / `WorldPartition.dll` still loads
	// the manifest and reports exactly which handle it could not produce, instead of crashing.
	struct FImportServices
	{
		Maho::IGameWorld*                 World     = nullptr;
		Maho::ISceneMirror*               Mirror    = nullptr;
		Maho::IRenderKitService*          Kit       = nullptr;
		Maho::IStandardAssetCodecService* Codecs    = nullptr;
		Maho::IPhysicsService*            Physics   = nullptr;
		Maho::IWorldPartitionService*     Partition = nullptr;
	};

	/// @brief Resolves every service the import (and the light re-rank) needs, right now.
	[[nodiscard]] static FImportServices ResolveServices() noexcept;

	// ── ManifestParser.cpp ──────────────────────────────────────────────────────────────────────
	/// @brief Parses `world_scene_manifest.json` from `ProjectDir` (recursively searched).
	///
	/// The PRIVATE half of the pair: `ImportWorld` and the public `LoadWorldManifest` above both call it, so
	/// there is one parser and two doors to it. (It cannot share the public method's name -- a `static` and a
	/// non-`static` member may not have the same parameter list.)
	[[nodiscard]] static bool ParseWorldManifest(const std::filesystem::path& ProjectDir,
		Maho::FProjectManifest& Out, std::string* OutError);

	// ── WorldStreaming.cpp ──────────────────────────────────────────────────────────────────────
	/// @brief Mounts the Wave A `.mworld` package (`GameWorld::LoadWorldPackageFromDirectory`).
	void LoadWaveAPackage();
	/// @brief Re-reads the live cell statistics around `Focus` (the HUD's counters).
	void UpdateCellStatistics(const Maho::FVec3& Focus);

	// ── WorldAssets.cpp ─────────────────────────────────────────────────────────────────────────
	/// @brief Decodes + uploads every texture a material references (downsampled once, on the CPU).
	void LoadTextures();
	/// @brief Parses + uploads every `.glb` a spawned instance references, split per material slot.
	void LoadMeshes();
	/// @brief Resolves the manifest's materials into the exact surface the renderer consumes.
	void BuildMaterials();
	/// @brief Registers the converted `.mmat.json` / `.mmatinst.json` files with `IMaterialService` (Gap #1 / 1.3).
	///
	/// Runs BETWEEN `BuildMaterials` (it writes `FProjectSurface::MaterialInstanceId`) and `SpawnInstances` (it
	/// reads it into `FMeshRenderComponent::PrimaryMaterialInstanceId`). Every failure is COUNTED and the world
	/// still loads: a material the engine's own analyzer rejects keeps the GPUDriven-only surface it already has.
	void LoadMaterialAssets();
	/// @brief Instantiates every manifest instance as one ECS entity per material slot.
	///
	/// @return `false` when a persistent identity could not be bound (the world already holds a DIFFERENT
	///         live object under that GUID). Nothing is half-imported in that case: `ImportWorld` releases
	///         what this step created and fails with the reason.
	[[nodiscard]] bool SpawnInstances();
	/// @brief How many resolved materials use `ShadingModel` (`0` / `1` / `2` / `3` / `4`).
	[[nodiscard]] std::size_t CountShadingModel(std::uint32_t ShadingModel) const noexcept;
	/// @brief The triangles the GPU mesh `MeshId` really draws (`0` when the id is unknown).
	[[nodiscard]] std::uint32_t SubMeshTriangleCount(std::uint32_t MeshId) const noexcept;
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

	// ── WorldCollision.cpp ──────────────────────────────────────────────────────────────────────
	/// @brief The two-tier triangle-mesh bake (structural surfaces first, props by distance).
	void BakePhysics();
	/// @brief Tier 0 test: the AUTHOR's own simple-collision data (`CollisionType` / primitive count) says
	///        this mesh is architecture. There is no mesh-NAME table -- the retired name-substring test and
	///        the ">= 2 m span" guess are both gone (`WorldCollision.cpp`).
	[[nodiscard]] static bool IsStructuralInstance(const Maho::FProjectInstanceDesc& Instance,
		const Maho::FStaticMeshAsset& Asset) noexcept;

	/// @brief Props above this triangle count become a 12-triangle OBB proxy (10,000x cheaper).
	static constexpr std::uint64_t KPhysicsProxyTriangleThreshold = 4000ull;

	// ── check helpers ───────────────────────────────────────────────────────────────────────────
	void Fail(const std::string& Label, const std::string& Reason);

	// ── state ──────────────────────────────────────────────────────────────────────────────────
	/// @brief The CALLER's result (see the note in this file's header): never null while imported.
	Maho::FProjectImportResult* ActiveResult = nullptr;

	/// @brief The configuration `ImportWorld` was called with (every step reads it).
	Maho::FProjectImportConfig Config{};

	/// @brief `true` between a successful `ImportWorld` and `ReleaseWorld`.
	bool bWorldImported = false;

	/// @brief `true` only while THIS module's own `Shutdown` has not yet withdrawn the service.
	///
	/// It gates the one thing `ReleaseWorld` may not do after the runtime is gone: call back into
	/// `IGameWorld` / `IPhysicsService` to destroy the entities and colliders this import created. Those
	/// two services live in OTHER modules, so once the process has shut its module graph down, their
	/// pointers are stale -- and a host object destroyed after `Runtime.Shutdown()` still calls
	/// `ReleaseWorld()`. With the flag false, that call is a pure, safe no-op.
	bool bEngineServicesAlive = false;

	/// @brief The CPU triangle soup of every imported `.glb`, keyed by manifest mesh id.
	///
	/// Deliberately NOT part of the result: the host never reads a vertex, and this is the single largest
	/// block of CPU memory a converted level allocates. It lives exactly as long as the import.
	std::unordered_map<std::string, Maho::FStaticMeshAsset> CpuMeshes;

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

	/// @brief Every collision mesh this import registered, so `ReleaseWorld` can withdraw exactly its own.
	std::vector<Maho::FPhysicsMeshHandle> OwnedPhysicsMeshes;

	/// @brief Every GPU texture this import created through `IRenderKitService::CreateTextureFromRgba8`.
	///
	/// Tracked in the MODULE, not read back from the caller's result, for the same reason as the two lists
	/// above: `ReleaseWorld` must be able to hand the textures back WITHOUT dereferencing the borrowed
	/// `ActiveResult`, which by then may already belong to a destroyed host.
	///
	/// Why the import has to own them at all: `CreateTextureFromRgba8` is the direct-upload door, so these
	/// handles are neither asset mirrors (no asset handle names them) nor a feature's resources -- nothing in
	/// the engine would ever free them. A converted level uploads one per referenced material map (582 on the
	/// factory scene), so an import that does not return this list is the "reclaimed N leaked GPU resource
	/// handle(s)" report verbatim. `ReleaseWorld` returns them while `RenderKit` and the device are alive.
	std::vector<Maho::FRHITextureHandle> OwnedWorldTextures;

	/// @brief `materialId` -> the ORM texture `LoadTextures` COMPOSED from split R / M / AO maps (Gap #1 / 1.2).
	///
	/// A separate lookup from `FProjectImportResult::Textures` because a synthesised map has no manifest
	/// `textureId` to be keyed by: it is a product of ONE material, not a decoded file. `BuildMaterials` reads
	/// this FIRST (a packed `ormTextureId` still wins) and the resulting handle is what the surface publishes.
	///
	/// The handles are ALSO in `OwnedWorldTextures` (they came from the same `CreateTextureFromRgba8Ex` door),
	/// so `ReleaseWorld` returns them with everything else and a world release stays at zero leaked GPU handles.
	std::unordered_map<std::string, Maho::FRHITextureHandle> SynthesizedOrmByMaterial;

	/// @brief The texture ids `LoadTextures` really uploaded as `R8G8B8A8_SRGB` (Gap #1 / 1.2).
	///
	/// `BuildMaterials` derives `FProjectSurface::bAlbedoSrgb` / `bEmissiveSrgb` from THIS set and not from the
	/// manifest, because the flag has to describe the texture that exists: an upload that degraded to UNORM
	/// must not tell the fragment stage to skip its `pow(2.2)` decode.
	std::unordered_set<std::string> SrgbTextureIds;

	// ── Gap #1 / 1.3: the `IMaterialService` objects this import OWNS ──────────────────────────────────
	//
	// Tracked in the MODULE for exactly the reason the entities / colliders / textures above are: `ReleaseWorld`
	// must hand them back without dereferencing the borrowed `ActiveResult`, and it runs from `Shutdown` too.
	//
	// The ORDER of the two lists is load-bearing on release: an instance must be destroyed BEFORE its parent
	// master, or the service is asked to unregister a material that still has live children.
	std::vector<Maho::FMaterialHandle>         OwnedMaterialMasters;
	std::vector<Maho::FMaterialInstanceHandle> OwnedMaterialInstances;
};

} // namespace ProjectImportDetail
} // namespace Maho