# ME-01 Clean Rebuild — Migration & Acceptance Ledger

## 1. Frozen Baseline & Untouched Base (R1)

- **Frozen baseline commit**: `4743f944859823a741699863cfd9f0beda9fed8e`
- **`Engine/Core` tree hash**: `55dc8a99832d0c688165c72385816478f8931014` (byte-identical)
- **`Engine/Runtime` tree hash**: `b6bb3cb52b9f1c2f0718470fbdda9b8d2dabeb08` (byte-identical)

## 2. Module Migration Inventory

### 2.1 Retained Capabilities (23)

| Domain | Module | Path | Retained Responsibility | Real Consumers | Verified Tests |
| --- | --- | --- | --- | --- | --- |
| Platform & Base | `Paths` | `Plugins/Foundation/Common/Paths` | Engine/project path resolution | `Config`, `Log`, `VFS`, `Asset`, `MahoGamePlayer` | `Runtime.PluginLifecycle` |
| Platform & Base | `Config` | `Plugins/Foundation/Common/Config` | INI/CVar configuration | `Log`, `RHI`, `Render`, `RenderKit`, `MahoGamePlayer` | `Runtime.PluginLifecycle` |
| Platform & Base | `Log` | `Plugins/Foundation/Common/Log` | Structured runtime logging | All runtime plugins, `MahoGamePlayer` | `Runtime.PluginLifecycle` |
| Platform & Base | `Name` | `Plugins/Foundation/Common/Name` | Interned string identity | `Asset`, `MahoGamePlayer` | `Runtime.PluginLifecycle` |
| Platform & Base | `Platform` | `Plugins/Foundation/Platform` | OS window & input events (`FInputFrame`) | `RHI`, `Render`, `ScriptBindings`, `MahoGamePlayer` | `Script.GameplayContract`, `GamePlayer.HonestReporting` |
| Platform & Base | `VFS` | `Plugins/Foundation/Common/VFS` | Read-only `/Game` & `.mpak` content mount | `Config`, `Asset`, `Material`, `LuaScript`, `MahoGamePlayer` | `GamePlayer.HonestReporting` |
| Platform & Base | `Math` | `Plugins/Foundation/Math` | Header-only coordinate/matrix/quaternion math | All math/render/world modules | `Math.GeometryBoundaries` |
| Data & Assets | `Archive` | `Plugins/Foundation/Common/Archive` | JSON/Binary runtime serialization | `GameWorld`, `Material` | `Script.GameplayContract` |
| Data & Assets | `Reflect` | `Plugins/Foundation/Common/Reflect` | Runtime type reflection | `Archive`, `StandardAssets`, `GameWorld`, `Material` | `Script.GameplayContract` |
| Data & Assets | `Asset` | `Plugins/Foundation/Asset` | Format-free async asset hub & lifecycle | `StandardAssets`, `RenderKit`, `GameWorld`, `Material` | `Importer.ProjectIntegrity` |
| Data & Assets | `StandardAssets` | `Plugins/Foundation/StandardAssets` | PNG/OBJ/static-mesh codecs (private `ThirdParty/stb`); skeletal authoring helpers dropped | `RenderKit`, `GameWorld`, `ProjectImporter` | `Importer.ProjectIntegrity` |
| Graphics | `RHI` | `Plugins/Rendering/RHI` | Vulkan device, pipeline cache, validation & GPU live/reclaimed leak counters | `Render`, `RenderKit`, `SceneRenderer`, `Atmosphere`, `PostProcess`, `Material`, `MahoGamePlayer` | `Importer.ProjectIntegrity`, `GamePlayer.HonestReporting` |
| Graphics | `ShaderProgram` | `Plugins/Rendering/ShaderProgram` | `MHSL` v1 precompiled shader library, `FProgramKey`, `FProgramId`, `ContentHash`, `KShaderRevision` | `Render`, `Material`, `RenderKit`, `SceneRenderer`, `Atmosphere`, `PostProcess`, `MahoGamePlayer` | `GamePlayer.HonestReporting` |
| Graphics | `Render` | `Plugins/Rendering/Render` | Flat RDG, RT registry, mesh pool, vertex factory, PSO cache; `Animation`/GPU-skinning removed | `RenderKit`, `SceneRenderer`, `Atmosphere`, `PostProcess`, `MahoGamePlayer` | `Importer.ProjectIntegrity`, `GamePlayer.HonestReporting` |
| Graphics | `Material` | `Plugins/Rendering/Material` | Runtime `.mcmat` loader, `MaterialParamSSBO`, fallback pipeline via `ShaderLibrary.bin`; compiler removed | `ProjectImporter`, `MahoGamePlayer` | `Material.SsboCapacityContract`, `Importer.ProjectIntegrity` |
| Graphics | `Atmosphere` | `Plugins/WorldFX/Atmosphere` | Physical sky LUTs, height/froxel fog, 4-cascade CSM math; all 10 programs acquired from `ShaderLibrary.bin` | `RenderKit`, `ProjectImporter` | `Atmosphere.SunIlluminanceScaling`, `Atmosphere.GroundRayRadiance` |
| Graphics | `PostProcess` | `Plugins/WorldFX/PostProcess` | Bloom, 64-bin auto-exposure, AgX/ACES/Reinhard tonemapping, FXAA, TAA/TSR; all programs acquired from `ShaderLibrary.bin` | `RenderKit` | `RenderKit.DebugViewBypassesExposure` |
| Graphics | `RenderKit` | `Plugins/Rendering/RenderKit` | Named targets (`Scene3DColor`/`Scene3DDepth`/`Scene3DColorHdr`/`Scene3DCsmAtlas`), `FLocalVertexFactory`, built-in meshes, HDR resolve, PNG readback; `NanoMesh`/`GPUDriven` removed | `SceneRenderer`, `ProjectImporter`, `MahoGamePlayer` | `RenderKit.DebugViewBypassesExposure`, `GamePlayer.HonestReporting` |
| Graphics | `SceneRenderer` | `Plugins/Rendering/SceneRenderer` | Clean HDR/LDR forward mesh renderer consuming `FRenderSceneSnapshot`; all excluded rendering plugins removed | `MahoGamePlayer` | `GamePlayer.HonestReporting` |
| World | `ECS` | `Plugins/World/ECS` | Multi-instance archetype container with process-unique generational handles & cross-container liveness | `GameWorld`, `SceneMirror`, `ScriptBindings`, `ProjectImporter` | `World.EntityLifecycle`, `World.EntityIdentity` |
| World | `SceneMirror` | `Plugins/World/SceneMirror` | Immutable `FRenderSceneSnapshot` publisher; `SkeletalRuntime` removed | `SceneRenderer`, `RenderKit`, `ProjectImporter`, `MahoGamePlayer` | `GamePlayer.HonestReporting` |
| Scripting | `Script` | `Plugins/Scripting/Script` | Language-agnostic script host (optional; absent in Presentation profile) | `LuaScript`, `ScriptBindings`, `MahoGamePlayer` | `Script.GameplayContract` |
| Scripting | `LuaScript` | `Plugins/Scripting/LuaScript` | Isolated Lua 5.4.7 + sol2 backend (private `ThirdParty/lua`, `ThirdParty/sol2`), per-script env isolation & honest error reporting | `MahoGamePlayer` (Scripted Game profile only) | `Script.GameplayContract`, `GamePlayer.HonestReporting` |

### 2.2 Decomposed & Absorbed Capabilities (5)

| Module | Path | Retained / Absorbed | Removed Legacy Responsibilities | Verified Tests |
| --- | --- | --- | --- | --- |
| `Components` | `Plugins/World/Components` | `FTransformComponent`, `FVelocityComponent`, `FNameComponent`, `FMeshRenderComponent`, `FCameraComponent`, `FLightComponent` | `Physics/IPhysics.h`, `FCharacterControllerComponent`, skeletal/attachment/editor components | `World.EntityLifecycle`, `Script.GameplayContract` |
| `WorldPartition` | `Plugins/World/WorldPartition` | Spatial hash, grid/cell streaming state machine, data-layer evaluator, LWC origin tracker, `LevelInstancePacker`, `FEntityGuid` | `ISpatialLease.h`, `SpatialLeaseManager.*`, Agent leases, write locks, conflict arbitration | `World.EntityIdentity` |
| `GameWorld` | `Plugins/World/GameWorld` | World tick/phases, generational entity spawn/destroy, `CEntityGuidRegistry`, `.mscene` save/load round-trip, read-only `.mworld` loader & streaming bridge | `EnterPlayMode`/`ExitPlayMode`/`IsInPlayMode`, `EntityEditContract.h`/edit revisions, `WorldDocumentWriter.*`/`SaveWorldEntitiesToDirectory` | `World.EntityIdentity`, `Script.GameplayContract` |
| `ScriptBindings` | `Plugins/Scripting/ScriptBindings` | Minimal 26-function runtime surface (`World.*`, `Input.*`, `Time.*`, `Log.*`) over host-owned clock & string state serialization | All 14 excluded gameplay domain tables (`Ability`, `AI`, `Navigation`, `Physics`, `UI`, etc.), editor mode & source write-back | `Script.GameplayContract`, `GamePlayer.HonestReporting` |
| `ProjectImporter` | `Projects/DefaultGame/Plugins/ProjectImporter` | Native Studio manifest + GLB + PNG + `.mcmat` decoding, strict pre-filter per-reference validation, full `ReleaseWorld()` rollback, legal empty world | `Physics` collision baking (`WorldCollision.cpp`), UE conversion adapters, auto-asset fabrication, guessing rules | `Importer.ManifestAtmosphereAndLux`, `Importer.ProjectIntegrity` |

### 2.3 Excluded Capabilities (38) — Completely Absent from Git Tree, Build Targets, and Shipped Bundles

- Editor & Agent protocols: `MahoAgentBus`, `MahoMCP`, `AssimpImporter`, `Samples/AgentHost`, `Tools/MahoMcpGateway`, `Tools/MahoPerfAgent`, `ThirdParty/assimp`, `ThirdParty/imgui`.
- Runtime compilers & authoring tools: `ShaderProgramCompiler`, `MaterialCompiler`, `Tools/MahoShaderCook`, `PCGScatter`, `FileWatch`, `Transaction`.
- Deferred/on-demand plugins (not in initial clean rebuild): `Diag`, `VirtualShadowMap`, `GPUDriven`, `NanoMesh`, `SurfaceCache`, `VoxelSDF`, `SpatialAccel`, `StreamingCore`, `VirtualTexture`, `Terrain`, `Foliage`, `Water`, `VolumetricCloud`, `VFX`, `Physics`, `Input`, `Camera`, `GameplayRuntime`, `Animation`, `SkeletalRuntime`, `Sequencer`, `Audio`, `GameplaySave`, `GameplayTags`, `DataTable`, `UI`, `UIFeature`, `Ability`, `AI`, `Navigation`.

### 2.4 Offline Shader Packing Command & Version

Built automatically by CMake target `MahoOfflineShaderLibrary` (27 built-in programs × 2 platforms `Vulkan11`/`Vulkan12` → `ShaderLibrary.bin` in `MHSL` v1 format):

```powershell
python cmake/MahoOfflineShaderPack.py \
  --src-root . \
  --build-root build/runtime \
  --revision-file build/runtime/Generated/MahoShaderRevision.txt \
  --glslang <VULKAN_SDK>/Bin/glslangValidator.exe \
  --out build/runtime/bin/Shipping/ShaderLibrary.bin
```

## 3. Baseline Test Mapping & Retired-Domain Attribution

| Baseline Test (`4743f944`) | New CTest Entry (`Tests/`) | Status / Attribution |
| --- | --- | --- |
| `Core.MemoryAndServices` | `Core.MemoryAndServices` | Migrated verbatim — PASS |
| `Math.GeometryBoundaries` | `Math.GeometryBoundaries` | Migrated verbatim — PASS |
| `Runtime.PluginLifecycle` | `Runtime.PluginLifecycle` | Migrated verbatim — PASS |
| `World.EntityLifecycle` | `World.EntityLifecycle` | Migrated verbatim — PASS |
| `World.EntityIdentityAndRevision` | `World.EntityIdentity` | Migrated (edit-revision assertions retired with edit-revision removal; cross-container identity & duplicate-GUID refusal strengthened) — PASS |
| `Atmosphere.SunIlluminanceScaling` | `Atmosphere.SunIlluminanceScaling` | Migrated verbatim — PASS |
| `Atmosphere.GroundRayRadiance` | `Atmosphere.GroundRayRadiance` | Migrated verbatim — PASS |
| `Importer.ManifestAtmosphereAndLux` | `Importer.ManifestAtmosphereAndLux` | Migrated verbatim — PASS |
| `Material.SsboCapacityContract` | `Material.SsboCapacityContract` | Migrated verbatim — PASS |
| `RenderKit.DebugViewBypassesExposure` | `RenderKit.DebugViewBypassesExposure` | Migrated verbatim — PASS |
| `Vsm.SunShadowContract` | *(Retired in clean tree)* | Remains runnable on archived baseline `4743f944` (`VirtualShadowMap` excluded per ME-01 §3.4) |
| `Vsm.GpuPageChainContract` | *(Retired in clean tree)* | Remains runnable on archived baseline `4743f944` (`VirtualShadowMap` excluded per ME-01 §3.4) |
| `Vsm.SamplingDepthSpaceContract` | *(Retired in clean tree)* | Remains runnable on archived baseline `4743f944` (`VirtualShadowMap` excluded per ME-01 §3.4) |
| *(New — ME-01 §5)* | `Importer.ProjectIntegrity` | Full pre-filter integrity matrix + Vulkan GPU/entity rollback — PASS |
| *(New — ME-01 §4/§5)* | `Script.GameplayContract` | Input-driven Lua entity spawn/move/destroy, fixed-dt, save/load round-trip, absent vs throwing callbacks — PASS |
| *(New — ME-01 §4/§5)* | `GamePlayer.HonestReporting` | 11 child-process E2E cases (`--version`, 48-cube 640×360×30, empty/conflicting args, input protection, output alias/dir, stale capture, Lua tick error, missing `ShaderLibrary.bin`) — PASS |
| `Guard.EmptySelectionFails` | `Guard.EmptySelectionFails` | Migrated verbatim (`WILL_FAIL`) — PASS |
| `Guard.AssertionFailureIsReported` | `Guard.AssertionFailureIsReported` | Migrated verbatim (`WILL_FAIL`) — PASS |
