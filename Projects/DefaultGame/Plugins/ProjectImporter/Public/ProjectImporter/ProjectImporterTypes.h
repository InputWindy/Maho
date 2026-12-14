/// @file
/// @brief The VALUE types of the ProjectImporter plugin: the manifest PODs, the check rows, the import
///        statistics, the resolved surfaces, the tuning constants and the tiny helpers every user of
///        this plugin needs.
///
/// Why these live in a PUBLIC header and not in the plugin's `Private/`: the host holds the import
/// RESULT (a `FProjectImportResult`) for its whole lifetime -- it walks `Manifest.BenchmarkCameras`,
/// prints `Stats`, replays `Checks` into its own tracker and greps `Manifest.WorldName` -- so every one
/// of these structures is part of the plugin's contract, not an implementation detail.
///
/// What is deliberately NOT here: no service interface, no `IModule`, no engine object. This header is
/// pure data plus eight `inline` helpers, so it costs a consumer nothing but an include path.
///
/// Naming: every classification field is spelled `Type`, per the engine-wide rule.
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>
// `KInvalidMeshId` -- the renderer owns the GPU mesh-id space, so the "no mesh" sentinel is ITS constant
// and not a number invented here. `IRender.h` is a header-only interface: including it costs an include
// path, never a `.lib`.
#include <Render/IRender.h>
// T08: `FEntityGuid` -- the 128-bit PERSISTENT identity a logical instance owns. The GUID contract lives
// in the world-partition value header (the one type both the streaming documents and the editor use), so
// this is an include path and no `.lib` either.
#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

// ── The generic vertex-slot contract (declared HERE, above the PODs that default to it) ──────────
//
// These two numbers are read by a DEFAULT MEMBER INITIALIZER (`FProjectMaterialDesc::VertexTintSlot`),
// so they have to be visible before the structs -- which is the only reason this namespace is opened
// twice. The rest of the importer's tuning constants stay at the bottom of this header.

namespace ProjectImport
{

/// @brief How many generic auxiliary vertex slots a mesh may carry (`AuxSlot0..3`).
///
/// The renderer's authority is `Maho::KMaxAuxVertexSlots` (`<Render/VertexFactory.h>`) and the asset
/// layer mirrors it as `Maho::KStaticMeshMaxAuxSlots` (`<StandardAssets/StandardAssets.h>`); this is the
/// THIRD spelling of the same 4, and it exists because a game-side header must not include a render or
/// asset plugin just for one integer. A binding outside `[0, KVertexAuxSlotCount)` is not a slot and is
/// refused by the parser.
inline constexpr std::uint8_t KVertexAuxSlotCount = 4u;

/// @brief The "this material does not bind that generic slot" sentinel.
///
/// Every slot field carries it as its default, because "no slot" and "slot 0" are completely different
/// statements: a material with `VertexTintSlot = 0` MUST have its albedo multiplied by `AuxSlot0.rgb`,
/// while one with `0xFF` must not be touched at all.
inline constexpr std::uint8_t KUnboundVertexAuxSlot = 0xFFu;

} // namespace ProjectImport

// ── The per-reference validation vocabulary ────────────────────────────────────────────────────

/// @brief WHICH kind of reference a diagnostic is about.
///
/// The distinction is what makes a report actionable: "the instance named a mesh that does not exist" and
/// "the mesh's `.glb` is truncated" are both import-blocking, but only the second one is a corrupted
/// file. A consumer filters on this field, so it must be exhaustive over the things a bundle references.
enum class EProjectAssetReferenceType : std::uint8_t
{
	None             = 0,
	Manifest         = 1, ///< the `world_scene_manifest.json` document itself.
	Mesh             = 2, ///< a `meshes[]` record (and the `.glb` it names).
	Instance         = 3, ///< an `instances[]` record.
	SkeletalInstance = 4, ///< a `skeletalInstances[]` record (an UNSUPPORTED capability here).
	Material         = 5, ///< a `materials[]` record.
	Texture          = 6, ///< a `textures[]` record (and the `.png` it names).
	MaterialAsset    = 7, ///< a cooked `.mcmat` / authoring `.mmat` file.
	ScenePackage     = 8, ///< the optional `.mworld` streaming package.
	Light            = 9, ///< a `lights[]` record (environment data, not a drawable reference).
};

/// @brief HOW FAR the import got before a reference failed.
///
/// Recorded per diagnostic rather than reported once, because a bundle with nine bad textures and one bad
/// `.glb` produces ten diagnostics and the operator needs to see that the textures failed at Decode while
/// the mesh failed at Validate -- one aggregate stage would hide exactly that.
enum class EProjectImportStageType : std::uint8_t
{
	None             = 0,
	Locate           = 1, ///< finding the manifest / bundle directory.
	Parse            = 2, ///< reading the manifest document.
	ValidateStructure = 3, ///< the manifest's own shape (required keys, array types, duplicate ids).
	ValidateReference = 4, ///< the cross-reference closure (dangling ids, unsupported capabilities).
	Decode           = 5, ///< decoding a `.glb` / `.png` / `.mcmat` payload.
	Upload           = 6, ///< creating the GPU texture / mesh.
	Spawn            = 7, ///< creating the ECS entity.
	Environment      = 8, ///< publishing the sun / sky / fog / light table.
	Streaming        = 9, ///< mounting the optional `.mworld` package.
};

/// @brief WHAT was wrong with one reference.
///
/// A closed list instead of free text alone: `Reason` carries the human sentence, this field carries the
/// machine-testable classification (a contract test asserts "this bundle must produce exactly one
/// `WrongFieldType` at `instances`", which free text cannot express).
enum class EProjectImportValidationType : std::uint8_t
{
	None                 = 0,
	MissingField         = 1, ///< a REQUIRED key is absent.
	EmptyField           = 2, ///< a required key is present but empty.
	WrongFieldType       = 3, ///< present, but not the JSON type the schema declares (e.g. an object where an array is required).
	MalformedRecord      = 4, ///< an array element that is not the object the schema declares.
	DuplicateId          = 5, ///< two records claim one id.
	DanglingReference    = 6, ///< a record names an id no other record declares.
	UnsupportedCapability = 7, ///< a legal-but-unsupported reference (a skeletal instance without the skeletal runtime).
	UnreadableFile       = 8, ///< the referenced file is absent or cannot be opened.
	TruncatedFile        = 9, ///< the referenced file is shorter than its own header declares.
	CorruptFile          = 10, ///< the file is present and long enough but its payload does not decode.
	UnsupportedRevision  = 11, ///< a cooked payload whose version / ABI this build does not read.
	EmptyWorldNotAllowed = 12, ///< the bundle IS a legal empty world, but the host did not permit one.
};

/// @brief ONE structured, machine-testable import diagnostic.
///
/// `bRequired` is the field a caller acts on: a required failure refuses the import (and rolls the world
/// back to its pre-import baseline), an optional one is reported and skipped. Nothing about the report is
/// inferred from the message text, which is what lets the acceptance suite assert on the exact case a
/// bundle was constructed to trigger.
struct FProjectAssetDiagnostic
{
	/// @brief What the reference IS (a mesh, an instance, a texture, ...).
	EProjectAssetReferenceType ReferenceType = EProjectAssetReferenceType::None;

	/// @brief How far the import got when it failed.
	EProjectImportStageType StageType = EProjectImportStageType::None;

	/// @brief The machine-testable classification of the failure.
	EProjectImportValidationType ValidationType = EProjectImportValidationType::None;

	/// @brief `true` when this failure refuses the import; `false` when it is reported and skipped.
	bool bRequired = true;

	/// @brief The id the bundle itself used (`""` when the record carried none).
	std::string AssetId;

	/// @brief The id of the record that OWNS the reference (`""` for a top-level record).
	std::string OwnerId;

	/// @brief The path the reference resolved to, relative to the bundle (`""` when it names no file).
	std::string ResolvedPath;

	/// @brief The raw ARRAY INDEX of the offending record (`0` for a document-level diagnostic).
	///
	/// The index is the one number that survives a filter: section 5 of the plan exists because a parser
	/// that drops a bad record can no longer say which record it was, so the index is recorded BEFORE any
	/// filtering happens.
	std::uint32_t RecordIndex = 0;

	/// @brief The human-readable sentence (`"instance 'x' names mesh 'y' that the manifest does not declare"`).
	std::string Reason;
};

/// @brief The ordered diagnostic list of one import, plus the two failure counters a caller asks about.
struct FProjectAssetDiagnostics
{
	/// @brief Every diagnostic in the order the import produced them (first failure first).
	std::vector<FProjectAssetDiagnostic> Items;

	/// @brief How many REQUIRED references the import checked at all.
	std::uint32_t RequiredAssetChecks = 0;

	/// @brief How many of those checks failed (`> 0` means the import was refused).
	std::uint32_t RequiredAssetFailures = 0;

	/// @brief How many OPTIONAL references failed (reported and skipped; never refuses the import).
	std::uint32_t OptionalAssetFailures = 0;

	/// @brief Appends one diagnostic and keeps the two counters in step with it.
	void Add(FProjectAssetDiagnostic Diagnostic)
	{
		if (Diagnostic.bRequired)
		{
			++RequiredAssetFailures;
		}
		else
		{
			++OptionalAssetFailures;
		}
		Items.push_back(std::move(Diagnostic));
	}

	/// @brief Records one REQUIRED reference that was checked and passed.
	void CountPassedRequired() noexcept
	{
		++RequiredAssetChecks;
	}

	/// @brief `true` when at least one required reference failed.
	[[nodiscard]] bool HasRequiredFailure() const noexcept
	{
		return RequiredAssetFailures > 0u;
	}

	/// @brief Clears every item and every counter (one import, one report).
	void Reset()
	{
		Items.clear();
		RequiredAssetChecks    = 0;
		RequiredAssetFailures  = 0;
		OptionalAssetFailures  = 0;
	}
};

// ── The manifest, parsed into exactly the fields the importer consumes ───────────────────────────

/// @brief One `meshes[].vertexSlotBindings[]` entry: which glTF attribute feeds which generic `AuxSlot`.
///
/// The asset layer's generic slots (`AuxSlot0..3`) carry NO business name -- the DCC declares one here,
/// per mesh, and the importer is the boundary that turns a declaration into physical metadata:
///   - `GltfAttribute`  the `.glb` attribute that carries the data (`TANGENT`, `COLOR_0`, `TEXCOORD_1`,
///                      ...). This is the only field the byte-level reader needs to find the stream;
///   - `RoleType`       the DCC's own semantic label (`Color0SemanticMasks`, `SmoothOutlineNormal`,
///                      `Tangent`, ...). Recorded, never interpreted: a business name must not decide how
///                      the value is transformed or interpolated;
///   - `InterpolationType` / `TransformType` the PHYSICAL metadata (`Linear` / `NormalizedDirection` /
///                      `TangentVec4` / `Discrete`, `None` / `Direction` / `Tangent4`), i.e. what a QEM
///                      simplification and an object transform must do to the value.
///
/// An absent declaration means the DEFAULT mapping (`AuxSlot0 = TANGENT`, `AuxSlot1 = COLOR_0`,
/// `AuxSlot2 = TEXCOORD_1`), which is what a bundle predating the field means.
struct FProjectVertexSlotBinding
{
	/// @brief The generic slot this binding feeds (`0 .. 3`; see `ProjectImport::KVertexAuxSlotCount`).
	std::uint8_t SlotIndex = 0;

	/// @brief The glTF `attributes` key that carries the stream (`"TANGENT"`, `"COLOR_0"`, ...).
	std::string GltfAttribute;

	/// @brief The DCC's semantic label for the slot (recorded for diagnostics; never interpreted here).
	std::string RoleType;

	/// @brief The QEM interpolation the slot needs (empty == derive it from `GltfAttribute`).
	std::string InterpolationType;

	/// @brief How the slot follows the object transform (empty == derive it from `GltfAttribute`).
	std::string TransformType;
};

/// @brief One `meshes[]` entry.
struct FProjectMeshDesc
{
	std::string MeshId;
	std::string GlbPath;
	std::string Name;

	/// @brief `true` when the author states this mesh never becomes WORLD GEOMETRY.
	///
	/// This is the data source that replaces the `sky` / `cloud` / `backdrop` name substrings: a sky dome, a
	/// cloud shell or a world-sized matte painting is exactly what an artist marks that way, and the
	/// spawner hands it to the physical sky instead of drawing a flat world-sized sphere over it.
	bool bBackdrop = false;

	/// @brief The declared mapping from `.glb` attributes to the renderer's generic `AuxSlot0..3`.
	std::vector<FProjectVertexSlotBinding> VertexSlotBindings;
};

/// @brief One `textures[]` entry.
struct FProjectTextureDesc
{
	std::string TextureId;
	std::string PngPath;
	bool        bSrgb      = false;
	bool        bNormalMap = false;
};

/// @brief One `materials[]` entry, reduced to the PBR + shading-model surface the renderer consumes.
struct FProjectMaterialDesc
{
	std::string MaterialId;
	std::string Name;
	Maho::FVec4 BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
	float       Roughness = 0.6f;
	float       Metallic  = 0.0f;
	Maho::FVec3 Emissive{ 0.0f, 0.0f, 0.0f };
	std::string AlbedoTextureId;
	std::string NormalTextureId;
	std::string OrmTextureId;

	// ── Stage 3 / 3A-2: the SHADING MODEL surface (APPENDED, every default == the old surface) ────
	//
	// The ordinals are the `EShadingModelType` / `EMaterialBlendModeType` values the render plugin's ABI
	// defines. They are spelled as plain numbers here because this header is game-side and must not include
	// a render plugin; `SceneRendererModule.cpp` asserts the two agree.
	//
	// The OLD pipeline collapsed `STYLIZE_UNLIT` (421 of the level's 453 materials!) onto
	// `bUnlit = true`, then hand-wrote `Emissive = BaseColor * 0.10` and `Roughness = 0.9`. That is the
	// single reason the whole level looked like one grey plate: every building, every roof, every
	// lantern post went through ONE flat unlit formula. `StylizedToon` is now its OWN model, with the
	// material's real `ShadowTint` driving the dark side.
	std::uint32_t ShadingModelType = 0u; ///< 0 DefaultLit / 1 StylizedToon / 2 SubsurfaceFoliage / 3 WaterOptical /
	                                    ///< 4 TranslucentGlass / 5 Unlit / 6 CustomLighting (== `EShadingModelType`)
	std::uint32_t BlendModeType    = 0u; ///< 0 Opaque / 1 Masked / 2 Translucent / 3 Additive / 4 PremultipliedAlpha

	/// @brief The alpha-test threshold a `Masked` surface compares the albedo alpha against.
	float AlphaCutoff = 0.333f;

	/// @brief `true` when this material is rendered on BOTH faces (UE `Two Sided`).
	///
	/// Gap #1 / 1.2: the flag travels the WHOLE chain (`FProjectSurface` -> `FMeshRenderComponent` ->
	/// `FRenderPrimitive` -> the material record) and is what makes the fragment stage flip the world
	/// normal on a back face. Without it a leaf card / a curtain / a chain-link fence drawn from behind
	/// interpolates the FRONT normal, `N.L` clamps to zero and the surface renders as a black silhouette.
	bool bTwoSided = false;

	/// @brief Linear RGB the shadowed / unlit side of a STYLISED surface is tinted with (UE `ShadowColor`).
	Maho::FVec3 ShadowTint{ 0.32f, 0.36f, 0.46f };

	/// @brief Multiplier on the sun's radiance for the LIT side of a stylised surface.
	float DirectLightScale = 1.0f;

	/// @brief How much of the direct term survives inside a CSM shadow (the stylised lift).
	float ShadowDirectLightScale = 0.35f;

	/// @brief Width of the banded `NdotL` transition (UE `NdotL阴影强度` / `High` / `Low`).
	float ToonRampHardness = 1.0f;

	/// @brief UV scale applied to every surface sample of the 3A branch (UE `Basecolor_Tilling X/Y`).
	Maho::FVec2 UvTiling{ 1.0f, 1.0f };

	/// @brief `true` when this material is a leftover EDITOR white-box surface (`M_BlockoutTools_Grid`,
	///        `WorldGridMaterial`, `MI_LD_*`). An instance wearing one is skipped by default.
	bool bBlockoutMaterial = false;

	// ── W3-R3-R1 (round 4): the DECAL SURFACE the manifest keeps on the MATERIAL, not on the decal ──────
	//
	// THE DEFECT THIS CLOSES. `uvSubRect` / `opacityLevel` are authored per MATERIAL INSTANCE (a
	// `MI_Signs01_12` picks its atlas cell; a `MI_Decal_DirtStains1` sets its strength), and the exporter
	// writes them into `materials[]` -- the converted factory has ZERO decals carrying either field and
	// 75 + 9 materials that do. The parser used to read only `decals[]`, so all 1 704 decals sampled the
	// whole atlas with strength 1: every sign showed a 4x4 grid of cells instead of one triangle, every
	// dirt stain sampled the wrong quadrant. They are read HERE now and inherited by the decal that wears
	// the material (`WorldEnvironment.cpp`).
	//
	// `{0, 0, 1, 1}` and `1.0` are the exact pre-fix values, so a bundle that authors neither loads
	// byte-identically.
	Maho::FVec4 UvSubRect{ 0.0f, 0.0f, 1.0f, 1.0f };

	/// @brief UE decal-master `OpacityLevel` (a multiplier on the authored coverage; `1.0` = as authored).
	float OpacityLevel = 1.0f;

	/// @brief `true` when `blendModeType == "Modulate"` (the engine's multiplicative decal blend).
	///
	/// This is NOT one of the five `EMaterialBlendModeType` ordinals: a modulate decal is still a
	/// translucent surface, but it must be drawn with `ERHIBlendModeType::Modulate` (`DstColor / Zero`)
	/// instead of `AlphaBlend`, and its fragment variant writes `mix(vec3(1), Albedo.rgb, Opacity)`.
	bool bModulate = false;

	// ── 3A-3 / F3: the EMISSIVE MAP channel (APPENDED, defaults == the pre-F3 factor-only surface) ──
	//
	// A converted UE level puts its lamps' brightness in an emissive TEXTURE and, for 42 of this project's
	// 62 emissive materials, authors `emissiveFactor == [0,0,0]` -- so the factor-only path emitted nothing
	// at all and 1828 of the level's 8717 instances went dark. Both fields default to the old behaviour: an
	// empty id means "no map" and `1.0` is the intensity the old loader hard-coded.
	std::string EmissiveTextureId;

	/// @brief The emissive level (`emissiveIntensity`), clamped to `[0, 512]` by the parser.
	///
	/// `512` is the ceiling because the value multiplies a linear HDR radiance that the tone mapper still has
	/// to fit: a corrupt manifest carrying `1e9` must not be able to turn one lamp into a full-frame white
	/// clip. `0` is legal and means "the map is loaded but emits nothing".
	float EmissiveIntensity = 1.0f;

	// ── Gap #1 / 1.2: the SEPARATE roughness / metallic / AO maps (APPENDED) ─────────────────────────
	//
	// A UE material can author its three ORM channels as three INDEPENDENT textures instead of one packed
	// `_ORM` map. Treating those three ids as "no ORM at all" is what dropped a whole class of surfaces back
	// onto the scalar factors -- i.e. every metal part of the level became flat dielectric paint.
	//
	// The loader therefore SYNTHESISES one engine ORM texture from whatever subset the bundle supplies (the
	// UE packing is `R = AO, G = roughness, B = metallic`) whenever `OrmTextureId` is empty. Empty ids leave a
	// channel at its neutral default (AO `255`, roughness `153` == the `0.6` default, metallic `0`), so a
	// material that authored only a roughness map still gets a correct, mip-mapped ORM texture.
	std::string RoughnessTextureId;
	std::string MetallicTextureId;
	std::string AmbientOcclusionTextureId;

	// ── Gap #1 / 1.3: the converted `.mmat` / `.mmatinst` sibling files (APPENDED) ────────────────────
	//
	// The converter writes them next to the PNG / GLB payloads and names them in the manifest. They are what
	// lets the importer register a REAL Master Material + Material Instance with `IMaterialService` instead of
	// only publishing a handful of scalar overrides. Both are optional: an older bundle omits them and the
	// importer simply registers no material-service entry for that surface (the render path is unchanged).
	std::string MmatPath;
	std::string MmatInstPath;

	// ── The DCC's own SURFACE + generic vertex-slot semantics (APPENDED, every default == "nothing declared") ──
	//
	// THE DEFECT THIS CLOSES. Everything below used to be GUESSED from the material's NAME: a
	// vendor-prefixed instance name chose the collision surface, a shading-model spelling chose the
	// shading model, and a "does the name contain metal" table decided the impact sound. That is a
	// substring table approximating data the artist already authored -- and it silently mis-classified
	// every asset whose name happened not to carry one of the words. The compiler now writes these
	// fields explicitly, so this header only has to carry them.
	//
	// Every default is the pre-field value: an empty name means "the material declares no semantic
	// surface" (the surface then comes from the shading model / the PBR channel, as it always did), and a
	// slot bound to `0xFF` means "this material does not read that generic slot".

	/// @brief The authored semantic surface (`Concrete`, `PaintedMetal`, `BareMetal`, `Wood`, `Stone`,
	///        `Glass`, `Fabric`, `Foliage`, `Terrain`, `Water`, `Emissive`, `Plastic`, `Decal`).
	///
	/// It is the DCC's closed vocabulary (`MahoStudio`'s `SEMANTIC_SURFACE_TYPES`), carried as text so a
	/// project may add a surface without a C++ enum change. It is PARSED AND PUBLISHED, never interpreted
	/// here: a consumer that needs a physical surface classification maps it itself, and a second mapping
	/// living in this importer is exactly the kind of duplicate truth this file exists to avoid.
	std::string SemanticSurfaceType;

	/// @brief The toon ramp LUT this material samples (`""` == the shading model builds no ramp).
	///
	/// A ramp is a TEXTURE the DCC baked (look-dev), not a shader constant: two materials of the same
	/// `StylizedToon` model but different ramp LUTs must shade differently, which is only expressible if
	/// the id travels with the material.
	std::string RampTextureId;

	/// @brief The generic slot whose `.rgb` multiplies the albedo, or `0xFF` for NONE (the default).
	///
	/// `0xFF` is the important half of this field: the pre-slot pipeline multiplied `COLOR_0` into every
	/// surface unconditionally, which is what dyed every mesh whose COLOR_0 actually carried baked
	/// `[Curvature, AO, UpMask, Ground]` semantic masks. A material that wants a vertex tint says so; one
	/// that does not says nothing and gets its albedo untouched.
	std::uint8_t VertexTintSlot = ProjectImport::KUnboundVertexAuxSlot;

	/// @brief The generic slot that carries this surface's TANGENT (`0xFF` == derive the basis from
	///        screen-space derivatives of the UVs).
	std::uint8_t TangentSlot = 0u;

	/// @brief The generic slot that carries the baked SMOOTH OUTLINE normal, or `0xFF` for none.
	std::uint8_t OutlineNormalSlot = ProjectImport::KUnboundVertexAuxSlot;
};

/// @brief One `instances[]` entry.
struct FProjectInstanceDesc
{
	std::string MeshId;
	std::string Name;

	/// @brief The PERSISTENT, project-assigned identity of this logical instance (`""` == none).
	///
	/// This is the one field that survives a restart: `name`, `meshId`, position and material order are
	/// all presentation and may change, so none of them can address the object across sessions. The
	/// manifest carries the id the exporting project allocated (`instanceId`, with `entityId` as the
	/// historical spelling), and `ManifestParser.cpp` reads it verbatim -- it is domain data, so it is
	/// neither trimmed, re-derived nor guessed.
	///
	/// Empty is a legal, BACKWARD-COMPATIBLE state: a bundle produced before the field existed carries no
	/// identity at all, and the importer then publishes no identity for those instances (`FindGuidByEntity`
	/// answers `false`, an OCC edit answers `NotFound`). Guessing one from the array index or the actor
	/// name is exactly the "position/name used as identity" bug this field exists to remove, so it is not
	/// done -- a legacy bundle has to be re-exported to become editable by identity.
	std::string InstanceId;

	std::string Region;
	std::vector<std::string> MaterialIds;
	Maho::FVec3 Position{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 RotationEuler{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 Scale{ 1.0f, 1.0f, 1.0f };
	bool        bCastShadow = true;

	/// @brief `true` when this instance is a leftover EDITOR white-box volume, not shipping art.
	///
	/// The UE white-box DataLayer (`DL_M_TF_WB_*`) overlaps the real art at the SAME coordinates, so a
	/// bundle that still carries it renders grey boxes biting through the buildings. The converter marks
	/// these; this loader ALSO re-derives the flag from the instance's primary material, so an older
	/// bundle that predates the flag is still filtered. `--show-blockout` renders them on demand.
	bool bBlockout = false;

	// ── The RESOLVED world-geometry flags (APPENDED; every default == "inherit the mesh record") ──
	//
	// The manifest authors `isBackdrop` on the MESH and lets an INSTANCE override it, which is what a placed
	// actor's own profile says. `ManifestParser.cpp` performs that join exactly once, at load, so the
	// spawner reads ONE value instead of re-deriving it per file and drifting apart.

	/// @brief `true` when this instance must never be drawn as world geometry (a sky dome / a shell).
	bool bBackdrop = false;
};

/// @brief One `lights[]` entry.
struct FProjectLightDesc
{
	std::string LightId;
	std::string Name;
	/// @brief `0` = directional, `1` = point, `2` = spot, `3` = rect (drawn as a point), `4` = sky.
	std::uint32_t LightType = 0;
	Maho::FVec3   Position{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3   Direction{ 0.0f, -1.0f, 0.0f };
	Maho::FVec3   Color{ 1.0f, 1.0f, 1.0f };
	float         Intensity       = 1.0f;
	float         Radius          = 10.0f;
	/// @brief UE `ULightComponent::SourceRadius` in METRES (`0` = the component default = a point light).
	///
	/// The asset pipeline emits it directly in metres (`sourceRadiusMeters = UELight.sourceRadius (cm) *
	/// 0.01`), i.e. the same unit as `FProjectLightDesc::Radius`. It is the radius of the emitting SPHERE,
	/// so the shading integrates `d^2 + SourceRadius^2` (`Engine/Shaders/Private/DeferredLightingCommon.ush:512`).
	///
	/// The importer used to parse neither this nor anything else of the light's SHAPE: every lamp was a
	/// mathematical point regardless of what the level authored. Absent (`0`) stays a legal author value --
	/// UE's own default -- and is NOT replaced by an engine-side luminaire radius.
	float         SourceRadiusMeters = 0.0f;
	float         InnerConeDegrees = 0.0f;
	float         OuterConeDegrees = 45.0f;
	bool          bCastShadow     = false;

	// ── F4: the authoring UNIT of `Intensity` (APPENDED, default == the old "lumens" assumption) ────
	//
	// UE authors a LightComponent's intensity against `ELightUnits`, and the four units differ by orders of
	// magnitude: a `Candelas` value of 5 is 62.8 lumens, a `Unitless` value of 5 is 5, and an `EV` value of 5
	// is 32x. The old importer assumed lumens for every light -- 600 of the 601 lights in the converted
	// factory carry `intensityUnit: "Lumens"` from the exporter's class default, which happens to be right
	// for THIS level, but a re-export that reads the real unit would have been off by 4pi. Carrying the unit
	// is what makes `LumensToRadiance` a conversion instead of an assumption.
	//
	// `Lux` is APPENDED (ordinal 4) and is the one unit that belongs to a DIRECTIONAL light: UE measures a
	// directional light's `Intensity` as ILLUMINANCE in lux whatever `IntensityUnits` says, and a native
	// scene package states it explicitly. The four punctual units keep their ordinals because
	// `WorldEnvironment.cpp` pins them ordinal-for-ordinal against `Maho::EAtmosphereLightUnitType` with
	// `static_assert`s, and renumbering would re-scale every already-imported lamp.
	enum class EIntensityUnit : std::uint8_t
	{
		Lumens   = 0, ///< luminous flux (the pre-F4 default)
		Candelas = 1, ///< luminous intensity; a full-sphere point light is `cd * 4pi` lumens
		Unitless = 2, ///< UE's legacy scale, carried through unchanged
		Ev       = 3, ///< exposure value; radiance = `2^EV`
		Lux      = 4, ///< ILLUMINANCE on a plane perpendicular to the light: the DIRECTIONAL light's unit
	};

	/// @brief The unit `Intensity` is authored in.
	EIntensityUnit IntensityUnit = EIntensityUnit::Lumens;

	/// @brief UE `ULightComponent::VolumetricScatteringIntensity` -- this light's share of the Froxel medium.
	///
	/// `1.0` is UE's own default and therefore the pre-fix behaviour of every manifest that never wrote it.
	/// The factory authors `0.0` on its directional light: a 15-lux deep-orange sun then scatters NOTHING
	/// into the volume, which is the difference between "a dark plant with lamps" and "an orange haze".
	float VolumetricScatteringIntensity = 1.0f;

	/// @brief `true` when the manifest really wrote `intensityUnit` for THIS light (APPENDED).
	///
	/// The flag exists so a consumer can tell an AUTHORED unit from the parser's default, which is the
	/// difference between "the level says lumens" and "nobody said anything, so lumens (the pre-F4
	/// behaviour)". `WorldEnvironment.cpp` needs exactly that distinction for a DIRECTIONAL light: UE
	/// measures a directional light's intensity as ILLUMINANCE in lux by definition, so the resolved unit
	/// of a sun that authored nothing is `Lux` even though `IntensityUnit` still holds the punctual
	/// default. `false` is the pre-field behaviour of every bundle that never wrote the key.
	bool bIntensityUnitAuthored = false;
};

/// @brief One `playerStarts[]` entry.
struct FProjectPlayerStartDesc
{
	std::string Name;
	Maho::FVec3 Position{ 0.0f, 0.0f, 0.0f };
	float       YawRadians = 0.0f;
};

/// @brief One `benchmarkCameras[]` entry (plus the UE reference shot the converter paired with it).
struct FProjectBenchmarkCameraDesc
{
	std::string CameraId;
	std::string Name;
	Maho::FVec3 Position{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 Target{ 0.0f, 0.0f, -1.0f };
	float       FovYRadians = 60.0f * Maho::KDegToRad;
	float       NearZ       = 0.1f;
	float       FarZ        = 500.0f;
	std::string UeReferenceShot;
};

/// @brief The `worldFx` block (`skyLight` / `skyAtmosphere` / `heightFog` / `postProcess`), the
///        environment's source.
struct FProjectWorldFx
{
	Maho::FVec3 SkyLightColor{ 0.55f, 0.72f, 0.95f };
	Maho::FVec3 SkyLowerHemisphereColor{ 0.25f, 0.24f, 0.22f };
	float       SkyIntensityScale = 1.0f;

	Maho::FVec3 FogColor{ 0.50f, 0.54f, 0.56f };
	float       FogDensity       = 0.0f;
	float       FogHeightFalloff = 0.2f;
	float       FogStartDistance = 0.0f;
	bool        bVolumetricFog   = false;

	float       ExposureCompensation = 0.0f;
	float       BloomIntensity       = 1.0f;
	bool        bAutoExposure        = true;

	/// @brief The AUTHORED exposure window, already in `EV100` (`log2(brightness)`, UE's own conversion).
	///
	/// The defaults are the engine's pre-fix window (`-4 .. +12`), so a manifest that never authored the
	/// pair renders exactly as before. `MinEv100 == MaxEv100` is the LOCKED form: the factory authors
	/// `auto_exposure_min_brightness = 1.0` and `max = 1.0`, i.e. a fixed 1x exposure at `EV100 0`.
	float       MinEv100             = -4.0f;
	float       MaxEv100             = 12.0f;

	// ── W2B.4d: the `worldFx.postProcess` COLOUR GRADE + FILM CURVE (APPENDED, defaults == no grade) ────
	//
	// A UE `PostProcessVolume` carries a whole ACES film curve and a white-balance pair beside the exposure
	// and the bloom, and until this block existed the importer parsed exactly two of those fields and threw
	// the rest away -- which is why the converted factory rendered with a hard black clip and a warm cast no
	// matter what the level authored. Every default here is the NEUTRAL value (`6500 K / 0 tint / no
	// vignette / 1:1 saturation`) and `bColorGradeAuthored` is what tells the render side "the manifest
	// really wrote these", so a bundle that predates the fields keeps the engine's historical look.
	bool        bColorGradeAuthored     = false;
	Maho::FVec3 ColorSaturation{ 1.0f, 1.0f, 1.0f };
	Maho::FVec3 ColorContrast{ 1.0f, 1.0f, 1.0f };
	Maho::FVec3 ColorGamma{ 1.0f, 1.0f, 1.0f };
	Maho::FVec3 ColorGain{ 1.0f, 1.0f, 1.0f };
	float       WhiteTempKelvin         = 6500.0f;
	float       WhiteTint               = 0.0f;
	float       VignetteIntensity       = 0.0f;

	// ── W2B.4d: the UE 5.6 `FilmToneMap` curve (`TonemapCommon.ush`) ──────────────────────────────────
	//
	// The five authored numbers of UE's film segments. `bFilmCurveAuthored` is the switch: when it is false
	// the engine's `PostProcess` chain applies NO film curve at all and produces the image it always did.
	// The DEFAULTS are UE 5.6's own (`FilmSlope 0.88`, `FilmToe 0.55`, `FilmShoulder 0.26`,
	// `FilmBlackClip 0.0`, `FilmWhiteClip 0.04`), so a manifest that authors only some of them still gets a
	// physically coherent curve rather than a half-set one.
	bool        bFilmCurveAuthored      = false;
	float       FilmSlope               = 0.88f;
	float       FilmToe                 = 0.55f;
	float       FilmShoulder            = 0.26f;
	float       FilmBlackClip           = 0.0f;
	float       FilmWhiteClip           = 0.04f;

	// ── R6B: `worldFx.skyAtmosphere` -- the PHYSICAL sky the level authored (APPENDED) ───────────────
	//
	// THE GAP THIS CLOSES. `FAtmosphereParams` (`Atmosphere/IAtmosphere.h`) is a full physical model of a
	// planet's atmosphere -- Rayleigh + Mie + ozone, each with its own coefficient, scale height and
	// scattering lobe -- and the importer could drive exactly TWO of its inputs (the sun and the ground
	// albedo). Every other number stayed the Earth default, so a project that authored a thin alien
	// atmosphere, a polluted one or a different planet radius rendered with Earth's sky and there was no
	// field anywhere in the pipeline that could say otherwise.
	//
	// WHY A SWITCH (`bSkyAtmosphereAuthored`). The eleven numbers below default to the SAME values
	// `FAtmosphereParams` defaults to, so an unauthored block would be numerically harmless. The switch is
	// still needed, because two of them are NOT purely additive: `GroundAlbedo` otherwise comes from
	// `worldFx.skyLight.lowerHemisphereColor` (see `bAtmosphereGroundAlbedoAuthored`), and a consumer must
	// be able to tell "the manifest asked for these physics" from "nobody said anything" without diffing
	// floats. `false` is therefore the exact pre-field behaviour: the renderer keeps driving the same two
	// inputs it always drove and every other field of `FAtmosphereParams` stays the engine's default.
	//
	// UNITS are the engine header's units, verbatim: km for lengths and altitudes, `km^-1` for the volume
	// coefficients, an albedo / unit-interval scalar for the ground, and `0.8`-ish for the Henyey-Greenstein
	// `g`. There is no conversion here -- `ManifestParser.cpp` validates the domain and the renderer copies
	// the values into `FAtmosphereParams`, which is the one authority for what they mean.

	/// @brief `true` when the manifest carried a `worldFx.skyAtmosphere` object.
	bool        bSkyAtmosphereAuthored = false;

	/// @brief Rayleigh volume scattering per channel (`km^-1`) at sea level (`1/lambda^4`, so B >> R).
	Maho::FVec3 AtmosphereRayleighScattering{ 5.802e-3f, 13.558e-3f, 33.1e-3f };

	/// @brief Rayleigh density e-folding altitude (`km`).
	float       AtmosphereRayleighScaleHeightKm = 8.0f;

	/// @brief Mie (aerosol) volume scattering coefficient (`km^-1`, grey).
	float       AtmosphereMieScattering = 3.996e-3f;

	/// @brief Mie volume extinction coefficient (`km^-1`, grey; `>= MieScattering` -- the rest is absorption).
	float       AtmosphereMieExtinction = 4.40e-3f;

	/// @brief Henyey-Greenstein anisotropy of the aerosol lobe (`0` isotropic, `0.8` a strong forward glow).
	float       AtmosphereMieAnisotropyG = 0.8f;

	/// @brief Mie density e-folding altitude (`km`).
	float       AtmosphereMieScaleHeightKm = 1.2f;

	/// @brief OZONE absorption per channel (`km^-1`) at the layer's peak (the Chappuis band: teal zenith).
	Maho::FVec3 AtmosphereOzoneAbsorption{ 0.650e-3f, 1.881e-3f, 0.085e-3f };

	/// @brief Diffuse albedo of the ground the multiple-scattering estimate bounces off (per channel, 0..1).
	Maho::FVec3 AtmosphereGroundAlbedo{ 0.18f, 0.22f, 0.28f };

	/// @brief `true` when `groundAlbedo` was really authored (otherwise `skyLight.lowerHemisphereColor` owns
	///        the ground bounce, exactly as it did before this block existed).
	bool        bAtmosphereGroundAlbedoAuthored = false;

	/// @brief Camera altitude above the ground (`km`). The sky-view / transmittance LUTs bake for it.
	float       AtmosphereCameraAltitudeKm = 0.2f;

	/// @brief Planet radius (`km`) -- the surface the ray marches hit.
	float       AtmospherePlanetRadiusKm = 6360.0f;

	/// @brief Top-of-atmosphere radius (`km`); must exceed `AtmospherePlanetRadiusKm`.
	float       AtmosphereRadiusKm = 6460.0f;
};

/// @brief One `decals[]` entry (a UE `DecalComponent`), reduced to the box + the surface it wears.
///
/// The manifest authors a decal the way UE does: a component transform, a `DecalSize` (the box), a
/// `materialId` and a `sortOrder`. The two matrices below are built by the importer (once, at load) so the
/// render side receives exactly what the pass consumes.
struct FProjectDecalDesc
{
	std::string DecalId;
	std::string Name;
	Maho::FVec3 Position{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 RotationEuler{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 Scale{ 1.0f, 1.0f, 1.0f };

	/// @brief UE `DecalSize`: the box's HALF extents in the component frame (`x` = depth, `y`/`z` = plane).
	Maho::FVec3 HalfExtentMeters{ 0.5f, 0.5f, 0.5f };

	std::string MaterialId;
	std::int32_t SortOrder = 0;
	bool bVisible = true;

	// ── W3-R3: the sprite-sheet cell + the strength multiplier (defaults == the whole image / as authored) ──
	//
	// The converter reduces UE's `Length` / `Height` / `SelectX` / `SelectY` / `CellSizeX` / `CellSizeY`
	// flipbook scalars to this ONE rectangle (`xy` = the cell's offset, `zw` = its scale) and the decal
	// master's `OpacityLevel` to a scalar. Both default to "no atlas / as authored", so a manifest that
	// predates them loads byte-identically.
	Maho::FVec4 UvSubRect{ 0.0f, 0.0f, 1.0f, 1.0f };
	float       OpacityLevel = 1.0f;

	// ── W3-R3-R1 (round 4): "did THIS decal override it, or is it inherited from the material?" ────────
	//
	// The exporter writes `uvSubRect` / `opacityLevel` on the MATERIAL (`materials[]`), not on the decal, so
	// the decal's own fields above are OVERRIDES: when the node carries the key the decal wins, otherwise
	// the surface's value is inherited. Two booleans are the whole mechanism -- a sentinel value in the
	// rectangle would be a second convention to keep consistent, and a "does the rect equal the default"
	// test would misfire on the one material that legitimately samples the whole image.
	bool bUvSubRectAuthored   = false;
	bool bOpacityLevelAuthored = false;
};

/// @brief One `reflectionCaptures[]` entry (a UE sphere / box reflection probe).
///
/// The mechanism this feeds is still being built (a baked cubemap per probe), so today the importer RESOLVES
/// and COUNTS them and publishes the nearest probe's influence as data. Parsing them is the part that has to
/// exist first: a level whose 40 probes are silently dropped can never be lit by them, and "40 loaded" is the
/// observable an acceptance run can assert instead of inferring it from a picture.
struct FProjectReflectionCaptureDesc
{
	std::string CaptureId;
	std::string Name;
	/// @brief `"Sphere"` / `"Box"` (the UE capture component's shape; recorded, not yet branched on).
	std::string CaptureType;
	Maho::FVec3 Position{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 RotationEuler{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 Scale{ 1.0f, 1.0f, 1.0f };

	/// @brief The sphere's influence radius in metres (`0` = unbounded / whole level).
	float InfluenceRadiusMeters = 0.0f;

	/// @brief The box transition distance in metres (ignored for a sphere probe).
	float BoxTransitionDistanceMeters = 0.0f;

	/// @brief The probe's brightness multiplier (UE `brightness`; `1.0` = as captured).
	float Brightness = 1.0f;

	bool bVisible = true;
};

/// @brief Everything the importer reads out of one `world_scene_manifest.json`.
struct FProjectManifest
{
	bool        bValid = false;
	std::string ManifestPath;
	std::string ProjectDir;
	std::string WorldName;
	std::string SourceEngine;
	Maho::FVec3 BoundsMin{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 BoundsMax{ 0.0f, 0.0f, 0.0f };

	/// @brief `true` when this bundle is an EXPLICIT, LEGAL empty world (see `FProjectImportConfig::bAllowEmptyWorld`).
	///
	/// A bundle states that in exactly one way and this flag is only ever set from that statement: both
	/// `meshes[]` and `instances[]` are PRESENT and EMPTY arrays (the author said "nothing here"), or the
	/// document carries a non-empty `worldName` and no content array at all (a named, content-free world a
	/// streaming layer will fill later). An ABSENT array is not the same fact as an empty one, and a field
	/// of the wrong JSON type is not an empty world at all -- that is a `WrongFieldType` diagnostic, which
	/// is the exact defect a bundle whose `instances` is an object used to slip through.
	bool bEmptyWorld = false;

	/// @brief Every structured, per-reference diagnostic this parse produced (see `FProjectAssetDiagnostic`).
	///
	/// Published on the MANIFEST because the manifest is what the parse is about: a caller that only used
	/// the manifest-only door (`IProjectImporter::LoadWorldManifest`) sees the same report the import does.
	FProjectAssetDiagnostics AssetDiagnostics;

	std::vector<FProjectMeshDesc>            Meshes;
	std::vector<FProjectTextureDesc>         Textures;
	std::vector<FProjectMaterialDesc>        Materials;
	std::vector<FProjectInstanceDesc>        Instances;
	/// @brief `skeletalInstances[]` -- the SAME value type as `instances[]`, on purpose, and the capability
	///        this build does NOT have.
	///
	/// The array is PARSED (so the report can state what the bundle declared, with the raw index of every
	/// entry) and then REFUSED: this engine has no skeletal runtime, so a skinned object cannot be posed or
	/// drawn. Refusing honestly is the whole point of keeping the field -- the previous behaviour spawned a
	/// skeletal object as a static bind-pose mesh and reported success, which is a wrong picture that looks
	/// like a right one. One `UnsupportedCapability` diagnostic per declared entry is what makes the
	/// missing capability visible instead of silently ignored.
	std::vector<FProjectInstanceDesc>        SkeletalInstances;
	std::vector<FProjectLightDesc>           Lights;
	std::vector<FProjectPlayerStartDesc>     PlayerStarts;
	std::vector<FProjectBenchmarkCameraDesc> BenchmarkCameras;
	/// @brief `reflectionCaptures[]` -- the level's reflection probes (40 in the converted factory).
	std::vector<FProjectReflectionCaptureDesc> ReflectionCaptures;
	/// @brief `decals[]` -- the level's projected decals (1,704 in the converted factory).
	std::vector<FProjectDecalDesc>             Decals;
	FProjectWorldFx                          WorldFx;
};

// ── The importer's own values ───────────────────────────────────────────────────────────────────

/// @brief T08: the persistent identities ONE logical instance owns after an import.
///
/// Why this is published rather than left implicit in the world's GUID table: a project document records
/// "instance X owns these runtime parts", and it must be able to reconstruct
/// that from the import without re-deriving anything. `MasterGuid` names the LOGICAL instance (the
/// project object); `SlotGuids[n]` names the runtime part that draws material slot `n`, which is the
/// entity an editor actually patches. The relation is also recomputable by anyone from
/// `(worldName, instanceId, slotIndex)` alone (`InstanceIdentity.h`), so this list is a receipt, never a
/// second source of truth.
struct FProjectInstanceIdentity
{
	/// @brief The manifest's `instanceId` (never empty: an anonymous instance owns no identity).
	std::string InstanceId;

	/// @brief The logical-instance identity (the slot-less GUID the project document stores).
	Maho::FEntityGuid MasterGuid;

	/// @brief One GUID per material slot: `SlotGuids[n]` is the runtime part drawing slot `n`.
	///
	/// A slot whose entity was filtered out (a backdrop shell, an editor white-box slot, a budget cut)
	/// still has a defined, deterministic GUID -- it simply has no live entity, which is a different fact
	/// from "the bundle declared no such slot".
	std::vector<Maho::FEntityGuid> SlotGuids;
};

/// @brief One falsifiable check produced by the importer, replayed into the host's own tracker.
struct FProjectCheck
{
	bool        bPassed = false;
	std::string Label;
};

/// @brief One material resolved to the exact surface channels the renderer consumes.
struct FProjectSurface
{
	Maho::FVec4             BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
	Maho::FRHITextureHandle Albedo{};
	Maho::FRHITextureHandle Normal{};
	Maho::FRHITextureHandle Orm{};
	/// @brief The emissive map (invalid == "emit `Emissive.rgb * Emissive.a`", the pre-F3 behaviour).
	Maho::FRHITextureHandle EmissiveTexture{};
	float                   Roughness = 0.6f;
	float                   Metallic  = 0.0f;
	Maho::FVec4             Emissive{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief The 3A-2 shading-model surface, carried verbatim to `FMeshRenderComponent`.
	std::uint32_t ShadingModelType       = 0u;
	std::uint32_t BlendModeType          = 0u;
	float         AlphaCutoff            = 0.333f;
	Maho::FVec3   ShadowTint{ 0.32f, 0.36f, 0.46f };
	float         DirectLightScale       = 1.0f;
	float         ShadowDirectLightScale = 0.35f;
	float         ToonRampHardness       = 1.0f;
	Maho::FVec2   UvTiling{ 1.0f, 1.0f };

	// ── Gap #1 / 1.2: the sRGB transfer flags + the two-sided bit (APPENDED, defaults == the old surface) ──
	//
	// `bAlbedoSrgb` / `bEmissiveSrgb` state that the handle above was uploaded as a HARDWARE
	// `R8G8B8A8_SRGB` image, so the fragment stage must NOT run its own `pow(2.2)` on it (the sampler already
	// decoded it -- decoding twice is the "imported level looks washed out" double gamma). `bTwoSided` states
	// that the surface is drawn on both faces and its back-face normal must be flipped. All three default to
	// the pre-Gap-#1 behaviour, so a caller that never sets them renders byte-identically.
	bool bAlbedoSrgb   = false;
	bool bEmissiveSrgb = false;
	bool bTwoSided     = false;

	/// @brief The `IMaterialService` instance this surface resolved, or `0` when the plugin is absent.
	///
	/// Gap #1 / 1.3: `PackMaterialInstanceId(Index, Generation)` of the `.mmatinst` the importer registered, so
	/// the render bridge can publish the REAL engine material instance instead of a scalar-only id. `0`
	/// (the default) means "no material-service instance" -- every existing behaviour is unchanged.
	std::uint32_t MaterialInstanceId = 0u;

	/// @brief `true` when this surface is a leftover EDITOR white-box material.
	///
	/// Carried into the resolved surface so the SPAWNER can skip one white-box SLOT of an otherwise
	/// real object instead of hiding the whole object: a converted `SM_Stair_02` whose slot 1 is the
	/// editor grid is a real staircase, and hiding it is the "my stairs are missing" bug.
	bool bBlockoutMaterial = false;

	// ── Round 4: the DECAL-surface fields inherited from the material (`materials[]`) ────────────────
	//
	// See `FProjectMaterialDesc::UvSubRect`: the manifest authors the atlas cell and the decal
	// strength on the MATERIAL, so every `FRenderDecal` that wears this surface inherits them unless the
	// decal node carries its own override. `bModulate` selects the engine's multiply blend recipe
	// (`ERHIBlendModeType::Modulate`).
	Maho::FVec4 UvSubRect{ 0.0f, 0.0f, 1.0f, 1.0f };
	float       OpacityLevel = 1.0f;
	bool        bModulate    = false;

	// ── Wave 2 / E3: the GENERIC VERTEX-SLOT bindings + the TOON RAMP LUT (APPENDED) ─────────────────
	//
	// The manifest's own `vertexSlotBindings` / `rampTextureId`, resolved into the surface the spawner hands
	// the ECS component. Every default is the pre-slot behaviour: no ramp LUT (`smoothstep` banding stays),
	// no vertex tint (`0xFF` -- a baked `COLOR_0` semantic mask is NOT multiplied into the albedo),
	// `TangentSlot == 0` (`AuxSlot0`, the `location = 3` stream where a tangent has always lived).

	/// @brief The toon ramp LUT (`RampTextureId` resolved through the uploaded-texture map).
	Maho::FRHITextureHandle RampTexture{};

	/// @brief `true` when `RampTexture` was uploaded as a hardware `R8G8B8A8_SRGB` image.
	bool bRampSrgb = false;

	/// @brief The generic slot whose `.rgb` multiplies the albedo, or `0xFF` for none.
	std::uint8_t VertexTintSlot = ProjectImport::KUnboundVertexAuxSlot;

	/// @brief The generic slot that carries this surface's tangent (`0` == `AuxSlot0`), or `0xFF`.
	std::uint8_t TangentSlot = 0u;

	/// @brief The generic slot that carries the baked smooth outline normal, or `0xFF` for none.
	std::uint8_t OutlineNormalSlot = ProjectImport::KUnboundVertexAuxSlot;
};

/// @brief One decoded glTF material slot with its optional GPU mesh and source triangle count.
///
/// This is the whole point of the sub-mesh split: a machine whose file declares slots 0..3 becomes
/// four GPU meshes, and instance `i` spawns four entities that share one world transform but bind
/// `MaterialIds[0]` / `[1]` / `[2]` / `[3]` respectively, so the chrome trim really is metal and the
/// indicator really glows instead of the whole machine wearing slot 0's paint.
struct FProjectMeshSlot
{
	std::uint32_t MaterialSlotIndex = 0;
	std::uint32_t MeshId            = Maho::KInvalidMeshId;
	std::uint32_t TriangleCount     = 0;
};

/// @brief The numbers a host prints in its summary line and its HUD.
///
/// The import-populated half is written by `ImportWorld` / `RefreshEnvironmentLights`; the gameplay
/// half (`BeaconCount` / `ActivatedBeacons` / `ActiveCells` / `bSceneCleared`) is written by the HOST
/// through `FProjectImportResult::Stats`, because only the host knows what its own game mode spawned.
struct FProjectImportStats
{
	std::uint32_t MeshAssetCount       = 0;
	std::uint32_t TextureCount         = 0;
	std::uint32_t MaterialCount        = 0;
	std::uint32_t InstanceCount        = 0;
	std::uint32_t LightCount           = 0;
	std::uint32_t PlayerStartCount     = 0;
	std::uint32_t BenchmarkCameraCount = 0;
	std::uint32_t BeaconCount          = 0;
	std::uint32_t ActivatedBeacons     = 0;
	std::uint32_t EnvironmentLights    = 0;
	std::uint32_t RegisteredCells      = 0;
	std::uint32_t ActiveCells          = 0;
	bool          bHdrEnabled          = false;
	bool          bWorldStreamingMounted = false;
	bool          bSceneCleared        = false;

	// ── Multi-SubMesh / multi-material-slot accounting (APPENDED) ─────────────────────────────────
	//
	// `MeshAssetCount` is still "how many `.glb` files became GPU meshes"; these say what those files
	// turned into once the material slots were respected, which is the number that actually decides the
	// world's draw / cluster cost.
	std::uint32_t SubMeshCount       = 0; ///< GPU meshes uploaded (>= `MeshAssetCount`).
	std::uint32_t MultiSlotMeshCount = 0; ///< `.glb` files that really declared more than one slot.
	std::uint32_t MaxMaterialSlots   = 0; ///< the widest slot list any one `.glb` declared.
	std::uint32_t SkippedEntityCount = 0; ///< instances (or slot entities) dropped by a budget guard.
	std::uint32_t ClusterEstimate    = 0; ///< `sum(ceil(triangles / 128))` over the spawned entities.

	// ── The per-reference validation census (APPENDED) ───────────────────────────────────────────
	//
	// The two numbers a strict import reports: how many REQUIRED references it really checked (so "0
	// failures" can never be confused with "0 checks") and how many of them failed (a non-zero value is
	// the refusal itself; the structured cause is `FProjectManifest::AssetDiagnostics`).
	std::uint32_t RequiredAssetChecks   = 0;
	std::uint32_t RequiredAssetFailures = 0;

	// ── The SKELETAL census (APPENDED) ─────────────────────────────────────────────────────────────
	//
	// Four numbers instead of one, because they answer four different questions: how many the MANIFEST
	// declared, how many really became entities, how many sub-mesh entities those produced and how many
	// entities the STATIC half produced (so the total can be split without re-deriving it). This build has
	// no skeletal runtime, so `SkeletalInstancesSpawned` is always `0` and `SkeletalInstanceCount > 0` is
	// the refusal a bundle triggers -- the pair is published together so the report can never read as
	// "the manifest declared none" when it declared many.
	std::uint32_t SkeletalInstanceCount    = 0; ///< `skeletalInstances[]` entries the manifest declared.
	std::uint32_t SkeletalInstancesSpawned = 0; ///< of those, the ones that produced at least one entity.
	std::uint32_t SkeletalSubMeshEntities  = 0; ///< ECS entities the skeletal half created (per material slot).
	std::uint32_t StaticInstanceEntities   = 0; ///< ECS entities the `instances[]` half created.
	/// @brief Entities that bound `MaterialIds[slot]` for a slot OTHER than 0 -- the proof that a
	///        multi-material object really wears more than one surface.
	std::uint32_t PerSlotMaterialEntities = 0;

	// ── The BLEND-MODE accounting (APPENDED) ──────────────────────────────────────────────────────
	//
	// The two numbers that decide whether the whole translucent / masked chain was exercised at all. A
	// level full of shop windows whose `Translucent*` counters read `0` means the manifest never carried
	// `blendModeType` (or the bridge dropped it), and every window will be drawn as a solid brick no
	// matter how correct the engine's blend pass is. The material counts are the MANIFEST's own view, the
	// entity counts are the post-filter (blockout / backdrop / budget) view the renderer really drew.
	std::uint32_t TranslucentMaterials  = 0; ///< manifest materials with `blendModeType == Translucent`
	std::uint32_t MaskedMaterials       = 0; ///< manifest materials with `blendModeType == Masked`
	std::uint32_t TranslucentEntities   = 0; ///< spawned entities wearing a translucent surface
	std::uint32_t MaskedEntities        = 0; ///< spawned entities wearing a masked (alpha-clipped) surface

	// ── 3A-3 / F3: the EMISSIVE-MAP census (APPENDED) ─────────────────────────────────────────────
	//
	// The two numbers that decide whether the emissive chain was exercised at all. A level whose lamps
	// carry 62 emissive maps in the manifest but whose `EmissiveEntities` reads 0 means the map was dropped
	// somewhere between the parser and the component, and the frame will go back to being dark -- a fact a
	// picture can only hint at, so it is published rather than inferred.
	std::uint32_t EmissiveMaterials = 0; ///< resolved surfaces that own a live emissive map
	std::uint32_t EmissiveEntities  = 0; ///< spawned entities whose component carries that map

	// ── Gap #1 / 1.2 + 1.3: the TEXTURE + MATERIAL-SERVICE census (APPENDED) ──────────────────────────
	//
	// The four numbers that decide whether the new chains were exercised at all. A level whose 453 materials
	// carry `sRGB` maps but whose `SrgbTextures` reads 0 means the flag never reached the upload door, and the
	// frame is back to the double gamma; a level with `.mmat` files on disk but `MaterialServiceMasters`
	// reading 0 means `IMaterialService` was never reached. Both are the kind of defect a picture can only
	// hint at, so they are PUBLISHED rather than inferred.
	std::uint32_t SrgbTextures            = 0; ///< textures uploaded as hardware `R8G8B8A8_SRGB`
	std::uint32_t MipmappedTextures       = 0; ///< textures uploaded with a full hardware mip chain
	std::uint32_t SynthesizedOrmTextures  = 0; ///< ORM textures composed from split R / M / AO maps
	std::uint32_t TwoSidedMaterials       = 0; ///< manifest materials that authored `twoSided`

	// ── A6: the texture-budget census (APPENDED) ─────────────────────────────────────────────────────
	//
	// The importer keeps every map at its SOURCE resolution by default (`KDefaultTextureEdgeBudget`), so
	// these three numbers are the whole story of any resolution that was NOT kept: how much the bundle
	// authored, how much reached the GPU, and how many maps the HOST's own budget reduced. Without them a
	// "the level looks soft" report has no way to tell an authored 512 map from a 2048 one the importer
	// quietly halved.
	std::uint32_t TexturesDownsampled = 0; ///< maps reduced by an explicit `MaxTextureEdge` budget.
	std::uint32_t TextureSourceMaxEdge = 0; ///< the largest SOURCE edge seen in this bundle (texels).
	std::uint32_t TextureUploadMaxEdge = 0; ///< the largest edge actually uploaded (texels).

	/// @brief `.mmat` Masters this import registered with `IMaterialService` (0 when the plugin is absent).
	std::uint32_t MaterialServiceMasters = 0;
	/// @brief `.mmatinst` instances this import created with `IMaterialService`.
	std::uint32_t MaterialServiceInstances = 0;
	/// @brief Registered Masters whose `.mmat.json` carried a non-empty `SurfaceCode`.
	std::uint32_t MaterialServiceSurfaceCode = 0;
};

/// @brief One light the HOST's gameplay layer contributes to the importer's local-light table.
///
/// A game mode owns lights the importer cannot know about (a relic beacon, a pickup, a muzzle flash) but
/// the local-light table is ONE ranked budget of `KMaxEnvironmentLights` entries: if the host merged its
/// own lights itself it would have to re-implement the ranking, the radius clamp and the radiance
/// conversion. So it declares them here and the importer appends them AFTER the manifest's ranked
/// entries, in the order it was given, exactly like the pre-plugin loader appended its beacon lights.
struct FProjectSupplementLight
{
	/// @brief The light's own position (the host applies its own offset before handing it over).
	Maho::FVec3 Position{};
	/// @brief The already-linear colour the renderer receives.
	Maho::FVec3 Color{ 1.0f, 1.0f, 1.0f };
	float       Radius      = 9.0f;
	/// @brief The light's own emitting radius in metres (`0` = a point light; see `FProjectLightDesc`).
	float       SourceRadiusMeters = 0.0f;
	std::uint32_t Type      = 0; ///< `0` = point, `1` = spot
	bool        bCastShadow = false;
};

// ── Tuning constants (metres / seconds / radians: the engine's physical units) ───────────────────
//
// The two generic vertex-slot constants (`KVertexAuxSlotCount` / `KUnboundVertexAuxSlot`) are declared at
// the TOP of this header instead: a POD above this point defaults a member to the sentinel, and a default
// member initializer cannot name a constant that has not been declared yet.

namespace ProjectImport
{

/// @brief The most local lights one frame may publish (the cluster grid's own budget).
inline constexpr std::size_t KMaxEnvironmentLights = 256;

/// @brief The DEFAULT texture budget: `0` == the importer keeps every map at its SOURCE resolution.
///
/// A6: this constant used to be an absolute edge (`KMaxTextureDimension = 1024`), and its justification
/// was literally "a 512 ceiling threw away three quarters of the authored resolution of the second
/// bundle, so 1024 halves it instead" -- an importer-side number reverse-engineered from one bundle, which
/// then silently destroyed half of every authored map in EVERY bundle. Resolution is author DATA (UE's
/// `Texture.LODGroup` / `r.Streaming.PoolSize` choose it per texture and per device budget, not once for
/// all time), so the importer no longer has an opinion: it uploads the decoded source extent, and a HOST
/// that really needs a ceiling states it explicitly through `FProjectImportConfig::MaxTextureEdge`. Any
/// reduction that does happen is a REPORTED decision (`FProjectImportStats::TexturesDownsampled` plus the
/// per-texture source extent), never an invisible information loss.
inline constexpr std::uint32_t KDefaultTextureEdgeBudget = 0;

/// @brief The roughness a manifest entry carries when the exporter did NOT author one.
///
/// `FProjectMaterialDesc::Roughness` and `Maho::FMeshRenderComponent::Roughness` both default to it, so
/// "this surface still has the untouched default" is a testable fact rather than a guess -- and that is
/// exactly the condition under which a real ORM map must own the channel instead.
inline constexpr float KDefaultSurfaceRoughness = 0.6f;

/// @brief The entity ceiling this importer refuses to exceed (`1u << 18`, the renderer's instance arena).
///
/// The renderer's instance table is a 32-bit index space, i.e. `1u << 18` (262144) instances. Splitting
/// every multi-slot mesh into one entity per slot multiplies the object count, so the spawner checks the
/// budget explicitly and REPORTS it instead of letting the renderer truncate silently. The value is
/// mirrored here (not included) because this header must stay free of render-plugin headers.
inline constexpr std::uint32_t KMaxWorldEntities = 1u << 18;

/// @brief The cluster ceiling the spawner's budget statement is measured against (`262144`).
inline constexpr std::uint32_t KMaxWorldClusters = 1u << 18;

/// @brief The cluster arena's nominal triangles per cluster, used ONLY to print an honest cluster estimate
///        for a world this importer never cooks itself.
inline constexpr std::uint32_t KClusterTrianglesEstimate = 128u;

/// @brief Above this many manifest instances a world is loaded through the WHOLE-MESH upload path.
///
/// A cluster-LOD cook is `ceil(triangles / 128)` clusters PER SUB-MESH, serially, at load time: on a
/// 757-sub-mesh level that is ~1.3M clusters and ~100 s of the load, against a range table that would
/// reject most of the meshes. The whole-mesh path draws the SAME geometry as ONE range + ONE instance per
/// object, so a large level is strictly better off on it (757 ranges, ~11k instances, a load measured in
/// seconds, and nothing truncated). Small scenes (the 48-cube demo, the unit tests, a handful of props)
/// stay on the cluster-LOD path, which is what keeps their LOD behaviour exactly as it was. 1500 is the
/// documented crossover.
inline constexpr std::size_t KLargeWorldInstanceThreshold = 1500u;

/// @brief The tone mapper the importer asks for: `1` = ACES fitted (the UE default filmic curve).
inline constexpr std::uint32_t KToneMapperAces = 1;

// ── Small path / string helpers (inline: a consumer pays an include, not a link) ────────────────

/// @brief UTF-8 bytes of a path (the spelling every engine API expects).
[[nodiscard]] inline std::string ToUtf8Text(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief A path from a UTF-8 or narrow-encoded string, without ever throwing.
[[nodiscard]] inline std::filesystem::path PathFromText(std::string_view Text)
{
	const char8_t* Begin = reinterpret_cast<const char8_t*>(Text.data());
	return std::filesystem::path{ std::u8string(Begin, Begin + Text.size()) };
}

/// @brief Clamps a float without relying on reference semantics on `constexpr` bounds.
[[nodiscard]] inline float ClampFloat(float Value, float Low, float High) noexcept
{
	return (Value < Low) ? Low : ((Value > High) ? High : Value);
}

/// @brief The bytes of one file (`false` when it cannot be opened, or is absurdly large).
[[nodiscard]] inline bool ReadBinaryFile(const std::filesystem::path& Path,
	std::vector<std::byte>& Out)
{
	std::ifstream Stream(Path, std::ios::binary | std::ios::ate);
	if (!Stream)
	{
		return false;
	}
	const std::streamoff Size = Stream.tellg();
	if (Size <= 0 || Size > (256ll << 20))
	{
		return false;
	}
	Out.resize(static_cast<std::size_t>(Size));
	Stream.seekg(0, std::ios::beg);
	Stream.read(reinterpret_cast<char*>(Out.data()), static_cast<std::streamsize>(Size));
	return static_cast<bool>(Stream);
}

/// @brief `"%.3f"` for a diagnostic string.
[[nodiscard]] inline std::string FormatScalar(float Value)
{
	char Buffer[48] = {};
	std::snprintf(Buffer, sizeof(Buffer), "%.3f", static_cast<double>(Value));
	return std::string(Buffer);
}

/// @brief `"(x, y, z)"` with one decimal, for diagnostics.
[[nodiscard]] inline std::string FormatVector(const Maho::FVec3& Value)
{
	char Buffer[96] = {};
	std::snprintf(Buffer, sizeof(Buffer), "(%.1f, %.1f, %.1f)", static_cast<double>(Value.X),
		static_cast<double>(Value.Y), static_cast<double>(Value.Z));
	return std::string(Buffer);
}

} // namespace ProjectImport

} // namespace Maho