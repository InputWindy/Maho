# Project-specialized world-IMPORT plugin (`ProjectImporter.dll`) of `DefaultGame`.
#
# It is the general "native scene package -> a loaded, lit, streamed Maho world" layer: every step that has
# nothing to do with a particular game lives here, and a game (a host, a sample, an editor) only says WHERE
# the bundle is and WHAT it wants mounted.
#
#   - `Public/ProjectImporter/ProjectImporterTypes.h`  the pure value types (manifest PODs, check rows,
#     statistics, resolved surfaces) plus the PER-REFERENCE DIAGNOSTIC vocabulary
#     (`EProjectAssetReferenceType` / `EProjectImportStageType` / `EProjectImportValidationType` /
#     `FProjectAssetDiagnostic`) and the tuning constants;
#   - `Public/ProjectImporter/IProjectImporter.h`      the ONE call that imports a world
#     (`ImportWorld`), the full-rollback release path (`ReleaseWorld`), the per-frame light re-rank
#     (`RefreshEnvironmentLights`), a header-only anonymous probe and no `.lib` on the other side;
#   - `Private/ManifestParser.cpp`  `world_scene_manifest.json` -> `FProjectManifest` (recursive find,
#     RFC 8259 read, every array / string / vector field, the blockout flags, the clamps) AND the
#     STRUCTURAL validation that runs on the raw document before any record can be filtered away;
#   - `Private/WorldAssets.cpp`     the strict per-reference pre-filter (`.glb` / `.png` / `.mcmat`
#     container integrity), then textures (PNG -> GPU) -> mesh slots -> PBR + shading-model material table
#     -> one ECS entity per (instance, material slot);
#   - `Private/WorldEnvironment.cpp` sun / sky / height fog / ACES grade + the ranked local-light table
#     (the `N` nearest manifest lights plus whatever the host's gameplay layer contributes);
#   - `Private/WorldStreaming.cpp`  the `GameWorld` `.mworld` package mount + the live cell statistics;
#   - `Private/MiniJson.h`          the zero-dependency RFC 8259 reader the parser and the GLB reader
#     share (a CLI process has neither `Archive.dll` nor a third-party JSON library);
#   - `Private/GlbLoader.h`         the zero-dependency Binary glTF 2.0 reader: one `.glb` -> the GPU
#     sub-meshes of its material slots.
#
# ABSOLUTE dependency red line (verified with `dumpbin /DEPENDENTS`):
#   - the ONLY imports are `MahoCore.dll` + the MSVC CRT + `KERNEL32.dll`: every dependency below is a
#     header-only `*.Interfaces` target (include paths only), so `ProjectImporter.dll` never imports a
#     plugin `.lib`;
#   - EVERY service this plugin drives (`IGameWorld`, `ISceneMirror`, `IRenderKitService`,
#     `IRenderService`, `IStandardAssetCodecService`, `IMaterialService`, `IWorldPartitionService`) is
#     resolved through `Maho::GetService<T>()` at the moment it is used, which is what makes the whole
#     import path optional: a simulation-only import creates the same ECS parts without GPU
#     handles, while presentations require the render stack;
#   - `MiniJson.h` / `GlbLoader.h` / `MaterialAssetJson.h` are PRIVATE headers: no other plugin, no other
#     sample and no public header of this plugin may include them. They are the importer's own byte-level
#     readers.
maho_add_plugin(
	NAME ProjectImporter
	TYPE Runtime
	HEADERS
		Public/ProjectImporter/IProjectImporter.h
		Public/ProjectImporter/ProjectImporterTypes.h
		Public/ProjectImporter/RenderAssetInputs.h
		Public/ProjectImporter/DerivedRenderResource.h
		Public/ProjectImporter/DerivedRenderInputs.h
		Public/ProjectImporter/RenderDerivation.h
		Public/ProjectImporter/RenderSceneDeployment.h
		Public/ProjectImporter/RenderSceneIndex.h
		Public/ProjectImporter/RenderSceneIndexBuilder.h
		Public/ProjectImporter/RenderSceneIndexFields.h
		Public/ProjectImporter/RenderSceneIndexSlots.h
		Public/ProjectImporter/RenderSceneIndexTexture.h
		Public/ProjectImporter/RenderSceneIndexValidation.h
		Public/ProjectImporter/RenderSceneIndexWire.h
		Public/ProjectImporter/RenderSceneLoading.h
		Public/ProjectImporter/RenderGpuSceneWorld.h
		Public/ProjectImporter/RenderGpuSceneCatalog.h
		Public/ProjectImporter/InstanceIdentity.h
		Private/GlbLoader.h
		Private/MiniJson.h
		Private/MaterialAssetJson.h
		Private/ProjectImporterInternal.h
	SOURCES
		Private/ProjectImporterModule.cpp
		Private/ManifestParser.cpp
		Private/RenderAssetInputs.cpp
		Private/RenderAssetGeometry.cpp
		Private/WorldAssets.cpp
		Private/WorldEnvironment.cpp
		Private/WorldStreaming.cpp
	INTERFACE_DEPS
		# `ProjectImporterTypes.h` names `FVec3` / `FVec4` / `FMat4`, `FRHITextureHandle` and the
		# renderer's `KInvalidMeshId` sentinel: all three are pure value headers (`Math` is header-only,
		# `RHI.Interfaces` carries the handle types and `Render.Interfaces` the mesh-id space). None of
		# them is a `.lib`.
		Math
		BinaryData
		VirtualResource
		TextureBuilder
		GeometryBuilder
		RHI.Interfaces
		Render.Interfaces
		# The ECS container the imported entities land in -- `IGameWorld` owns the active registry, and
		# the importer creates / destroys entities through it. Header-only, no `.lib`.
		ECS.Interfaces
		GameWorld.Interfaces
		GpuScene.Interfaces
		SceneMirror.Interfaces
		StandardAssets.Interfaces
		# `ProjectImporterTypes.h` PUBLISHES `FEntityGuid` (the persistent identity of a logical instance
		# and of each of its material slots), so a consumer of this plugin's interface target needs that
		# include path itself. It arrives through `GameWorld.Interfaces` today; naming it here makes the
		# public-header dependency explicit instead of incidental.
		WorldPartition.Interfaces
	PRIVATE_DEPS
		# Every one of these is an INCLUDE PATH only: the duck-typed service is probed through
		# `Maho::GetService<T>()` inside the call that needs it, so a process that installs none of them
		# still loads the manifest and reports why nothing could be uploaded.
		RenderKit.Interfaces
		Log.Interfaces
		# `IMaterialService` -- the converted `.mmat` / `.mmatinst` / cooked `.mcmat` records this importer
		# registers and VALIDATES. HEADER-ONLY exactly like the ones above: the service is resolved through
		# `Maho::GetMaterialService()`, so `Material.dll` is NEVER linked and a process that does not install
		# it imports the world unchanged.
		Material.Interfaces
		# `Atmosphere/IAtmosphere.h` for the ENGINE's physical unit calibration
		# (`AtmosphereLuxToLinearSunRadiance` / `AtmosphereLumensToPointRadiance` /
		# `AtmosphereCmFogDensityToPerMeter` / `AtmosphereExposureCompensationToEvBias`). PURE INLINE MATH in
		# a header, so this adds an include path and no import: the importer stops owning a single unit
		# constant.
		Atmosphere.Interfaces
)
