# ME-01 Clean Rebuild Execution Blueprint

> Worktree: `codex/engine-clean-rebuild`
> Frozen Baseline: `4743f944859823a741699863cfd9f0beda9fed8e`
> Frozen Base Subtrees (byte-identical, R1):
> - `Engine/Core` = `55dc8a99832d0c688165c72385816478f8931014`
> - `Engine/Runtime` = `b6bb3cb52b9f1c2f0718470fbdda9b8d2dabeb08`

## 1. Architecture Decisions

### 1.1 Hard Boundaries
- `Engine/Core/` and `Engine/Runtime/` are **100% untouched** (R1).
- Five-layer unidirectional dependencies: `Engine/Core -> Engine/Runtime -> Plugins/ -> Projects/DefaultGame/ -> Tests/`.
- Zero cross-plugin `.lib` linking (R3): every plugin DLL imports ONLY `MahoCore.dll` + MSVC CRT + `KERNEL32.dll` (`RHI.dll` additionally imports `vulkan-1.dll`; `Platform.dll` imports `USER32.dll`/`SHELL32.dll`).
- Third-party libraries isolated strictly in `Private/` (R4): ONLY `ThirdParty/stb` (for `StandardAssets`), `ThirdParty/lua` and `ThirdParty/sol2` (for `LuaScript`). NO `assimp`, NO `imgui`.
- MSVC `/W4` 0 errors / 0 warnings (R5), zero `#pragma warning(disable: ...)` (R6), `Type` not `Kind` (R9), UTF-8 no BOM (R10), zero local absolute paths (R11).
- All 5 presets green: `runtime-debug`, `runtime-release`, `runtime-shipping`, `editor-debug`, `editor-release` (R7).
- Pure GLSL in `Shaders/<VarName>.glsl`, generated `.glsl.h` only in build tree (R22).

### 1.2 Offline Precompiled Shaders (No Runtime Shader Compiler in Tree)
- `ShaderProgramCompiler` and `MaterialCompiler` are **NOT** in the engine tree (per ME-01 §3.4).
- All built-in runtime shaders (RenderKit, SceneRenderer, Atmosphere, PostProcess, Material fallback) are compiled **offline** at build time by a deterministic Python script `cmake/MahoOfflineShaderPack.py` invoking the Vulkan SDK's `glslangValidator` (`-V --target-env vulkan1.1` / `vulkan1.2`) and packing the resulting SPIR-V blobs into a standard `MHSL` v1 `ShaderLibrary.bin` stamped with `Maho::KShaderRevision` (`cmake/MahoShaderRevision.cmake`).
- Runtime plugins (`RenderKit`, `SceneRenderer`, `Atmosphere`, `PostProcess`, `Material`) acquire their shaders exclusively via `IShaderProgramLibrary::AcquireProgramForDevice(FProgramId, Stage, Defines, Spirv)` from the loaded `ShaderLibrary.bin` (with zero runtime GLSL compilation or `shaderc` dependency).
- `ShaderProgram` preserves `IShaderProgramLibrary`, `FProgramKey`, `FProgramId`, `MHSL` v1 reader/writer, and `KShaderRevision` verification. Missing or mismatched `ShaderLibrary.bin` causes explicit refusal (non-zero exit, zero frames).
- `Material` loads cooked `.mcmat` (`MHMC` v1) records validated against `ShaderLibrary.bin`, plus manages the `MaterialParamSSBO` ring and fallback checkerboard pipeline (acquired by ID `"Material.Fallback.Vertex"` / `"Material.Fallback.Fragment"` from `ShaderLibrary.bin`).

### 1.3 Complete Whitelist Inventory (23 Retained + 5 Decomposed)

#### Base (2, Untouched)
1. `Engine/Core` (`MahoCore.dll`)
2. `Engine/Runtime` (`MahoRuntime.dll`)

#### Retained Capabilities (23)
- **Platform & Foundation (7)**:
  1. `Paths` (`Plugins/Foundation/Common/Paths`)
  2. `Config` (`Plugins/Foundation/Common/Config`)
  3. `Log` (`Plugins/Foundation/Common/Log`)
  4. `Name` (`Plugins/Foundation/Common/Name`)
  5. `Platform` (`Plugins/Foundation/Platform`)
  6. `VFS` (`Plugins/Foundation/Common/VFS`)
  7. `Math` (`Plugins/Foundation/Math` — header-only INTERFACE)
- **Data & Assets (4)**:
  8. `Archive` (`Plugins/Foundation/Common/Archive`)
  9. `Reflect` (`Plugins/Foundation/Common/Reflect`)
  10. `Asset` (`Plugins/Foundation/Asset`)
  11. `StandardAssets` (`Plugins/Foundation/StandardAssets` — `stb_image`/`stb_image_write` in `Private/`; drops unused skeletal authoring helpers if unconsumed)
- **Graphics (8)**:
  12. `RHI` (`Plugins/Rendering/RHI` — Vulkan backend; adds live GPU handle count query for R14 leak verification & keeps validation error/warning counters readable through shutdown)
  13. `ShaderProgram` (`Plugins/Rendering/ShaderProgram` — `MHSL` v1 library, `FProgramKey`, `FProgramId`, `ContentHash`, `ShaderRevision`)
  14. `Render` (`Plugins/Rendering/Render` — flat RDG, RT registry, mesh pool, vertex factory, PSO cache; drops `Animation`-dependent `GpuSkinning.h`/`SkinnedMeshVertexFactory.h` & `RenderShaderCatalog.cpp`)
  15. `Material` (`Plugins/Rendering/Material` — runtime material registry, `.mcmat` loader, `MaterialParamSSBO`, fallback pipeline via `ShaderLibrary.bin`)
  16. `Atmosphere` (`Plugins/WorldFX/Atmosphere` — Bruneton/Hillaire sky LUTs, height fog, froxel fog, 4-cascade PSSM sun CSM; acquires all 10 programs by ID from `ShaderLibrary.bin`)
  17. `PostProcess` (`Plugins/WorldFX/PostProcess` — 5-level Jimenez bloom, 64-bin auto-exposure, AgX/ACES/Reinhard tonemapping, FXAA, TAA/TSR; acquires programs by ID from `ShaderLibrary.bin`)
  18. `RenderKit` (`Plugins/Rendering/RenderKit` — named targets `Scene3DColor`/`Scene3DDepth`/`Scene3DColorHdr`/`Scene3DCsmAtlas`, `FLocalVertexFactory`, built-in meshes `Cube`/`Plane`/`Sphere`, asset mirrors, HDR resolve pass, PNG capture; removes `NanoMesh` and `GPUDriven` dependencies, uses own `ERenderKitResolveType` control)
  19. `SceneRenderer` (`Plugins/Rendering/SceneRenderer` — pure classic/PBR HDR forward scene renderer drawing `FRenderSceneSnapshot` into `Scene3DColorHdr` (when HDR enabled) or `Scene3DColor` (LDR), with PBR albedo/normal/ORM/emissive textures, directional sun + local lights + hemisphere sky + Atmosphere CSM shadows + alpha blending/masking; completely removes `GPUDriven`, `NanoMesh`, `SurfaceCache`, `VirtualShadowMap`, `VoxelSDF`, `SkeletalRuntime` dependencies)
- **World (2)**:
  20. `ECS` (`Plugins/World/ECS`)
  21. `SceneMirror` (`Plugins/World/SceneMirror` — immutable `FRenderSceneSnapshot` publisher; removes `SkeletalRuntime` dependency)
- **Scripting (2)**:
  22. `Script` (`Plugins/Scripting/Script`)
  23. `LuaScript` (`Plugins/Scripting/LuaScript` — vendored Lua 5.4.7 + sol2 in `Private/`; pure runtime script execution, error propagation, clean teardown)

#### Decomposed & Absorbed Capabilities (5)
24. `Components` (`Plugins/World/Components` — header-only INTERFACE): retains `FTransformComponent`, `FNameComponent`, `FMeshRenderComponent`, `FLightComponent`, `FCameraComponent` (transform, identity, asset handles, render data). Removes `Physics/IPhysics.h` and `FCharacterControllerComponent`.
25. `WorldPartition` (`Plugins/World/WorldPartition`): retains spatial hash, grid/cell streaming state machine, data-layer evaluator, LWC origin tracker, `LevelInstancePacker`, stable `FEntityGuid` types. Removes `ISpatialLease.h`, `SpatialLeaseManager.*`, edit leases/write locks/conflict arbitration.
26. `GameWorld` (`Plugins/World/GameWorld`): retains world tick/phases, entity spawn/destroy with generational handles, `EntityGuidRegistry` (stable GUID ↔ FEntity bidirectional mapping), `.mscene` / runtime game state save/load round-trip, `.mworld` read-only document loading + `WorldStreamingBridge`. Removes `EnterPlayMode`/`ExitPlayMode`/`IsInPlayMode`, `EntityEditContract.h` / `GetEntityEditRevision` / `CommitEntityEditRevision`, and `WorldDocumentWriter.*` / `SaveWorldEntitiesToDirectory` (source-scene write-back).
27. `ScriptBindings` (`Plugins/Scripting/ScriptBindings`): retains minimal runtime bindings for `World.*` (spawn, destroy, transform get/set, visibility, entity count, find by name/guid, state save/load to separate save path — never writing source content), `Input.*` (keyboard/mouse state from `FInputFrame`), `Time.*` (delta time, elapsed time, frame index, fixed step), `Log.*`. Removes all 14 excluded gameplay domain tables (`Ability`, `AI`, `Navigation`, `Physics`, `UI`, `Camera`, `Audio`, etc.) and all editor/source-write bindings.
28. `ProjectImporter` (`Projects/DefaultGame/Plugins/ProjectImporter`): retains native Studio package decoding (`world_scene_manifest.json` + `.glb` binary glTF 2.0 + PNG textures + `.mcmat` cooked materials), per-reference validation BEFORE filtering (detecting missing/empty `meshId`, skeletal instances, wrong JSON array types, mixed good/bad records, duplicate IDs, dangling material/texture refs, truncated/corrupt GLB/PNG, wrong-revision `.mcmat`), staged construction, full rollback (`ReleaseWorld()` returning GPU handles and entities to baseline), and structured `FProjectAssetDiagnostic` reporting. Removes `Physics` collision baking, UE conversion adapters, auto-asset fabrication, and project guessing rules.

### 1.4 New Player & Acceptance Surface
- **Single Player Executable**: `Projects/DefaultGame/App/MahoGamePlayer` (`MahoGamePlayer.exe`).
  - Supports **Presentation Mode** (runs with `Script.dll`, `LuaScript.dll`, `ScriptBindings.dll` completely absent/deleted from distribution directory; loads native Studio package or explicit `--demo` 48-cube benchmark, renders and captures honest frames).
  - Supports **Scripted Game Mode** (adds `Script.dll`, `LuaScript.dll`, `ScriptBindings.dll`; loads project Lua scripts, feeds deterministic/real input events, advances world at fixed timestep, spawns/destroys entities, verifies save/load round-trip to isolated save directory, refuses source-content writes).
  - **Honest Failure & Input Protection**:
    - Independently protects ALL declared inputs (`--content-dir`, `--pak`) BEFORE conflict resolution so even invalid/conflicting arguments never overwrite any input.
    - Rejects explicit empty args (`--content-dir=`, `--pak=`, `--capture=`, `--runtime-report=`, etc.), conflicting source args (`--pak` + `--content-dir`, `--demo` + `--content-dir`), output path aliasing (`--capture` == `--runtime-report`), output inside input dir or targeting existing directory.
    - Never silently falls back to `--demo` or default camera/sky when content fails; explicitly classifies `CameraSourceType` (`Authored`, `BoundsDiagnostic`, `DemoDefault`) and `WorldModeType` (`NativePackage`, `EmptyWorld`, `Demo48Cube`, `LoadFailed`).
    - Stale screenshot protection: writes to attempt-unique temp file and verifies byte size + SHA-256; on failure deletes temp and never reports `captured: true`.
    - Script errors during load, frame 0, or mid-run callbacks immediately stop execution, record completed frames and error stage/reason, refuse success screenshot, and exit non-zero (while cleanly distinguishing absent optional callbacks).
    - Reads final `IRHI::GetValidationErrorCount()`, `GetValidationWarningCount()`, and live GPU resource count AFTER world release and BEFORE/AFTER `ShutdownDevice`, reflecting any validation error, warning, leak, or cleanup failure into non-zero exit code.
    - Supports `--demo` (explicit 48-cube benchmark, 640x360x30 frames) and `--require-script` / capability manifest gating (explicitly refuses if content requires script/capability that is missing).
- **Independent Acceptance Suite**: `Tests/` (`MahoEngineContractTests.exe`, `EXCLUDE_FROM_ALL`, registered in CTest).
  - Covers all retained mechanism contracts from baseline + new tests for every row of ME-01 §5 negative/positive matrix, GPU leak rollback, Lua gameplay & fixed-step save/load round-trip, standalone presentation vs scripted game combinations, and 48-cube default scene regression.

## 2. Build Phases & Parallelization Plan

- **Phase 1**: Root `CMakeLists.txt`, `CMakePresets.json`, `cmake/` build helpers (cleanly adapted for zero-compiler offline shader pack `MahoOfflineShaderPack.py`), minimal smoke test verifying Core+Runtime build.
- **Phase 2**: `ThirdParty/{stb,lua,sol2}` + Foundation (`Paths`, `Config`, `Log`, `Name`, `VFS`, `Archive`, `Reflect`, `Platform`, `Math`, `Asset`, `StandardAssets`).
- **Phase 3**: Graphics (`RHI`, `ShaderProgram`, `Render`, `Material`, `Atmosphere`, `PostProcess`, `RenderKit`, `SceneRenderer`) + offline `ShaderLibrary.bin` generator compiling all built-in shaders via `glslangValidator` into `MHSL` v1.
- **Phase 4**: World & Importer (`Components`, `ECS`, `WorldPartition`, `GameWorld`, `SceneMirror`, `ProjectImporter`).
- **Phase 5**: Scripting (`Script`, `LuaScript`, `ScriptBindings`) + `Projects/DefaultGame/App/MahoGamePlayer`.
- **Phase 6**: `Tests/` complete CTest contract & E2E acceptance suite (all §5 negative/positive cases, 48-cube, Studio package, Lua game, Vulkan validation & GPU leak assertions).
- **Phase 7**: Full 5-preset build verification (`/W4` 0 warn / 0 err), `dumpbin /DEPENDENTS`, standalone Presentation & Scripted Game shipping directory verification + benchmarks.
- **Phase 8**: Update `AGENTS.md`, `docs/MAHO_ENGINEERING_RED_LINES.md`, `README.md`, migration ledger, independent architect audit, `git-commit-sanitized`, fast-forward publish to `origin/master`, clean checkout verification.
