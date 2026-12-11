# The ENGINE-MECHANISM plugins, organised as EIGHT functional domains. Every entry is zero-app-assumption:
#
#   Foundation/  the infrastructure bottom: `Common` (Paths / Name / Config / Log / Diag / VFS / Reflect /
#                Archive / Transaction / FileWatch), `Platform` (the OS surface), `Math` (header-only value
#                vectors / matrices), `Asset` (the FORMAT-FREE asynchronous asset mechanism) and
#                `StandardAssets` (the standard asset TYPES + their byte formats: stb_image / OBJ).
#   World/       the data + simulation layer: `ECS` (a multi-instance data container with NO world /
#                system / phase concept), `WorldPartition` (the large-world partitioning DECISION layer),
#                `Physics`, `Components` (the standard ECS components), `GameWorld` (the project-agnostic
#                world host: phases + systems + prefab spawn) and `SceneMirror` (the Game -> Render
#                snapshot bridge).
#   Rendering/   everything that turns data into pixels: `RHI` (Vulkan), `ShaderProgram` (shader identity +
#                MHSL library), `ShaderProgramCompiler` + `MaterialCompiler` (the two `TYPE Compiler`
#                modules), `NanoMesh`, `Render` (the flat RDG), `StreamingCore`, `Material`,
#                `SpatialAccel`, `VoxelSDF`, `SurfaceCache`, `VirtualShadowMap`, `VirtualTexture`,
#                `GPUDriven`, `RenderKit` (the standard vertex factory / built-in meshes / 3-RT kit) and
#                `SceneRenderer` (the scene-rendering orchestrator).
#   WorldFX/     the world-environment mechanisms: `Atmosphere`, `PostProcess`, `Terrain`, `Foliage`,
#                `Water`, `VolumetricCloud`, `VFX` (the particle mechanism) and `PCG/PCGScatter`.
#   Gameplay/    twelve PURE-MECHANISM gameplay leaves: GameplayTags .. Sequencer.
#   Scripting/   `Script` (the language-agnostic host), `LuaScript` (its Lua backend) and
#                `ScriptBindings` (the game-side control surface).
#   UI/          `UI` (the declarative component-tree registry, which cannot draw) and `UIFeature` (the
#                sole ImGui translation boundary).
#   Editor/      `AssimpImporter`, `MahoMCP`, `MahoAgentBus` -- every one `TYPE Editor`, so a Runtime
#                configure skips all three.
#
# Order matters only for `target_link_libraries` forward references: a plugin that names another plugin's
# header-only `*.Interfaces` target in its INTERFACE_DEPS / PRIVATE_DEPS must be configured AFTER that
# target exists. Nothing here changes the runtime install order -- that is `StartupModules` + each
# module's own `Dependencies` array. The order below is the topology order, domain by domain:
#
#   1. Foundation          (nothing above it)
#   2. World bottom        (`WorldPartition` / `Physics` / `ECS`: `Math` + `Log.Interfaces` only)
#   3. Gameplay            (twelve leaves: `Math` + `Log.Interfaces` only)
#   4. Rendering mechanism (`RHI` .. `GPUDriven`, each named only by later siblings)
#   5. WorldFX             (the world-environment mechanisms + VFX + PCGScatter)
#   6. World top + Rendering top (`Components` / `GameWorld` / `SceneMirror` / `RenderKit` /
#                           `SceneRenderer` -- the order the project tree used before the reorg, kept
#                           verbatim because it is a verified one)
#   7. UI                  (`UI`, then `UIFeature`, which needs `RenderKit.Interfaces`)
#   8. Scripting           (`Script`, then its `LuaScript` backend, then `ScriptBindings`)
#   9. Editor              (last: every `TYPE Editor` plugin consumes the runtime tree)

# ── 1. Foundation ───────────────────────────────────────────────────────────────────────────────
# `Common` is a family (Paths / Name / Config / Log / Diag / VFS / Reflect / Archive / Transaction /
# FileWatch) with its own ordering inside its own directory.
add_subdirectory(Foundation/Common)
add_subdirectory(Foundation/Platform)
add_subdirectory(Foundation/Math)
# `Asset` is format-free and links NO `Math`; it is configured here, before every consumer, because its
# `Private` sources name the header-only `Paths` / `Name` / `Log` / `VFS` `.Interfaces` targets.
add_subdirectory(Foundation/Asset)
# `StandardAssets` is the standard asset TYPE layer (stb_image / OBJ codecs). It names `Asset.Interfaces`
# and `Math` in INTERFACE_DEPS and `Log.Interfaces` / `Reflect.Interfaces` in PRIVATE_DEPS -- all of them
# exist by now.
add_subdirectory(Foundation/StandardAssets)

# ── 2. World bottom ────────────────────────────────────────────────────────────────────────────
# `WorldPartition` is the large-world partitioning DECISION layer (Wave A / milestone P2). It is a pure
# mechanism: it names `Math` (value vectors) and the header-only `Log.Interfaces` (one start-up line) and
# nothing else, so `WorldPartition.dll` imports only `MahoCore + CRT + KERNEL32`, installs in a headless
# CLI process and knows no ECS / asset / filesystem / GPU concept. Configured right after `Math` (the only
# `.Interfaces` target it names) and BEFORE every consumer (`GameWorld`).
add_subdirectory(World/WorldPartition)
# `Physics` needs only `Math` (its Public header's value vectors) and `Log.Interfaces` (Private sources).
add_subdirectory(World/Physics)
# `ECS` is the multi-instance data container: no world / system / phase concept, `Math` + `Log.Interfaces`.
add_subdirectory(World/ECS)

# ── 3. Gameplay: twelve PURE-MECHANISM runtime leaves ──────────────────────────────────────────
# Each one names only `Math` (value vectors in its Public header) and the header-only `Log.Interfaces`
# target, so every one of them stays a leaf: `dumpbin /DEPENDENTS <Name>.dll` is MahoCore + KERNEL32 +
# CRT. None of them names another plugin's header or `.lib`, so the order inside this group is irrelevant.
#   GameplayTags    hierarchical dot-path tags + queries + `.mtags` JSON
#   DataTable       typed row tables + sampled curves + data assets
#   GameplaySave    MSAV container + SHA-256 + `From -> To` migration chain
#   Input           Enhanced-Input-shaped actions / contexts / modifier chains / triggers
#   Camera          rig stack + blends + spring arm + deterministic shake
#   GameplayRuntime behaviour host + frame-safe bus + timers + fixed step
#   Ability         attributes + owned tags + effects + ability gating + cue queue
#   Navigation      tiled height-grid bake + A* + funnel + reciprocal avoidance
#   AI              flat StateTree IR + BehaviorTree + perception + EQS
#   Animation       skeletal assets + quaternion codecs + pose solvers + graph IR
#   Audio           deterministic multi-bus software mixer + 3D + occlusion + ducking
#   Sequencer       multi-track timeline + camera cuts + half-open event windows
# (`VFX` is the thirteenth gameplay-slice plugin: it moved to `WorldFX/VFX`, where it sits with the
#  world-effect mechanisms that consume its render batch.)
add_subdirectory(Gameplay/GameplayTags)
add_subdirectory(Gameplay/DataTable)
add_subdirectory(Gameplay/GameplaySave)
add_subdirectory(Gameplay/Input)
add_subdirectory(Gameplay/Camera)
add_subdirectory(Gameplay/GameplayRuntime)
add_subdirectory(Gameplay/Ability)
add_subdirectory(Gameplay/Navigation)
add_subdirectory(Gameplay/AI)
add_subdirectory(Gameplay/Animation)
add_subdirectory(Gameplay/Audio)
add_subdirectory(Gameplay/Sequencer)

# ── 4. Rendering: the core mechanisms ──────────────────────────────────────────────────────────
add_subdirectory(Rendering/RHI)
# `ShaderProgram` (F3-F7 / M0) is the Runtime owner of the shader IDENTITY layer: the ONE SHA-256 in the
# repository, the stage / platform enumerations (lifted out of `Render`), `FProgramKey` / `FProgramId` /
# `FShaderDefineToken`, the engine-level variant framework, the `MHSL` v1 container and the
# `IShaderProgramLibrary` + `IShaderFallbackCompiler` contracts. Configured right after `RHI` (its only
# `.Interfaces` dependency) and BEFORE every consumer -- `Render`, `Material`, `ShaderProgramCompiler` --
# all of which name the header-only `ShaderProgram.Interfaces` target.
add_subdirectory(Rendering/ShaderProgram)
# `ShaderProgramCompiler` is `TYPE Compiler`: the ONLY `shaderc` owner in the repository. Configured AFTER
# `ShaderProgram` (it registers itself as that library's fallback at `Startup()` through
# `IShaderFallbackCompiler`) and BEFORE `Render` (which no longer sees shaderc at all). A Runtime configure
# with `MAHO_BUILD_COMPILER=OFF` skips this directory; the configure-time gate in
# `maho_finalize_module_manifest()` refuses any `TYPE Runtime` target that names it, so the direction of
# this dependency cannot be reversed by accident.
add_subdirectory(Rendering/ShaderProgramCompiler)
# `NanoMesh` is the pure-CPU Cluster-LOD DAG builder. Its `Public/NanoMesh/INanoMesh.h` needs only `Math`,
# but its `.masset` persistence header names the header-only `Asset.Interfaces` target in PRIVATE_DEPS --
# hence AFTER `Asset` and BEFORE `GPUDriven` (the first consumer of `NanoMesh.Interfaces`).
add_subdirectory(Rendering/NanoMesh)
add_subdirectory(Rendering/Render)
# `VirtualShadowMap` (Wave 2A / S1..S7) is the INDEPENDENT virtual-shadow-map mechanism: a 128x128 page
# virtual address space, a 17-level directional-light clipmap, page marking (CPU reference + GLSL 450
# compute) with page DILATION, 4x4-block HZB culling, the SMRT soft-shadow fragment. Configured right
# after `Render` (its Private sources name `Render.Interfaces`) and BEFORE `GPUDriven`, whose Stage-3
# wiring consumes `VirtualShadowMap.Interfaces` (include paths only, never a `.lib`).
add_subdirectory(Rendering/VirtualShadowMap)
# `StreamingCore` (Wave 1 / milestone M2) is the four CROSS-MODULE shared bottoms B2..B5: the
# shader-binding registry + ABI gate, the streaming feedback protocol, the page allocator and the ONE SoA
# instance table. Configured right after `Render` (its GPU half names `Render.Interfaces`) and BEFORE
# every consumer (`Material`, `VoxelSDF`, `SurfaceCache`, `SpatialAccel`, `VirtualTexture`, `GPUDriven`).
add_subdirectory(Rendering/StreamingCore)
# `Material` is the typed material IR + multi-pass GLSL emitter + parameter / PSO governance mechanism.
# Configured right after `Render` and BEFORE `MaterialCompiler` (which names `Material.Interfaces`).
add_subdirectory(Rendering/Material)
# `MaterialCompiler` (M3 / F6.3) is `TYPE Compiler`: the material GLSL emitter, the static analyzer, the
# template engine, the CPU-math oracle, the two fallback stages and the `.mcmat` cook -- split out of
# `Material` so the SHIPPED `Material.dll` carries no emitter, no analyzer and no GLSL text. It names
# `Material.Interfaces` and reverse-registers itself into `IMaterialService` at `Startup()`.
add_subdirectory(Rendering/MaterialCompiler)
# `SpatialAccel` is the spatial-acceleration mechanism: a 64 B BVH2 with inlined child AABBs, a 16-bin SAH
# builder, a Morton LBVH builder, an in-place refit, three exact CPU queries, the time-sliced builder, the
# FatAABB incremental tree, `GlobalPayloads`, `QuerySweep` / `QueryPairs`, the versioned `Serialize`, the
# GPU upload and the standard GLSL traversal snippet. Configured AFTER `Render` and BEFORE `VoxelSDF`,
# whose mesh-SDF baker names `SpatialAccel.Interfaces` in PRIVATE_DEPS.
add_subdirectory(Rendering/SpatialAccel)
# `VoxelSDF` is the INDEPENDENT voxel / SDF mechanism: a two-level sparse brick volume, a pure-CPU exact
# mesh-SDF baker with a `.masset` payload, and a four-cascade toroidal 3D clipmap.
add_subdirectory(Rendering/VoxelSDF)
# `SurfaceCache` is the INDEPENDENT surface-cache mechanism: six-face mesh cards, a binary-buddy atlas, the
# static G-Buffer capture / temporal compute relight split, octahedral probes and the sky cube + L2 SH
# bake. A sibling of `VoxelSDF`, and either one installs without the other.
add_subdirectory(Rendering/SurfaceCache)
# `VirtualTexture` is the SVT + RVT virtual-texturing engine, independent of `NanoMesh` / `GPUDriven`.
add_subdirectory(Rendering/VirtualTexture)
# `GPUDriven` builds on the indirect / bindless primitives in `RHI` and on the RDG buffer tracking in
# `Render`, so it is configured only after both header-only interface targets exist.
add_subdirectory(Rendering/GPUDriven)

# ── 5. WorldFX: world-environment mechanisms, VFX and procedural scatter ───────────────────────
# `VFX` is the emitter-stack particle mechanism (curl noise + SDF collision + render batch). It names only
# `Math` / `Log.Interfaces` / `RHI.Interfaces` / `Render.Interfaces`, all of which exist by now.
add_subdirectory(WorldFX/VFX)
# `PCGScatter` is CPU ecology scatter (Bridson blue noise + cross-layer suppression + road/river splines)
# plus the offline `FScatterSourceMesh -> NanoMesh Cluster-LOD DAG + MeshSDF -> .masset` bakery. It owns
# its own lightweight source-mesh value type, so it depends on no geometry plugin.
add_subdirectory(WorldFX/PCG/PCGScatter)
# `Atmosphere` owns the physical sky (transmittance / height fog / CSM CPU half + the froxel scatter
# volume). `PostProcess` owns the 5-level 13-tap/9-tap bloom chain, TAA, the tonemap exit and the
# diaphragm DOF lens kernels. Both name `Math` / `RHI.Interfaces` / `Render.Interfaces` only.
add_subdirectory(WorldFX/Atmosphere)
add_subdirectory(WorldFX/PostProcess)
# `Terrain` (CDLOD quadtree + bake), `Foliage` (procedural grass atlases), `Water` (quadtree + FFT/Gerstner
# surfaces) and `VolumetricCloud` (Perlin-Worley noise bake + Beer-Powder curve) follow. Each one names
# `Math` / `RHI.Interfaces` / `Render.Interfaces` (+ `VirtualTexture.Interfaces` for `Terrain`) and no
# sibling WorldFX plugin, so the order inside this group is irrelevant.
add_subdirectory(WorldFX/Terrain)
add_subdirectory(WorldFX/Foliage)
add_subdirectory(WorldFX/Water)
add_subdirectory(WorldFX/VolumetricCloud)

# ── 6. World top + Rendering top (the verified project-tree order, kept verbatim) ──────────────
# `Components` is header-only and names `RHI.Interfaces` + `Asset.Interfaces`.
add_subdirectory(World/Components)
# `SkeletalRuntime` is the FIRST COMPOSITE gameplay runtime rather than a leaf: it names
# `Animation.Interfaces` + `StandardAssets.Interfaces` + `Asset.Interfaces` + `Math` (all header-only),
# plus -- from Wave B2a -- `ECS.Interfaces` + `Components` for the entity-side half, and bridges the
# skeletal asset types into the animation service at run time -- anonymously, so its DLL still imports
# only MahoCore + CRT + KERNEL32. It is placed here, right after `Components`, because `Components` must
# already exist as a target for the bridge's interface dependency; it still names neither `GameWorld`
# nor `SceneMirror` (the bridge takes the registry from its caller and knows no world host).
add_subdirectory(Gameplay/SkeletalRuntime)
# `GameWorld` needs `ECS` / `Asset` / `StandardAssets` / `WorldPartition` and names `RenderKit.Interfaces`
# in PRIVATE_DEPS. It sits before `RenderKit` exactly as it did in the project tree: CMake resolves a
# `target_link_libraries` name at GENERATE time, so a later-defined `.Interfaces` target is still found.
add_subdirectory(World/GameWorld)
# `SceneMirror` names `GameWorld.Interfaces` in PRIVATE_DEPS, so it must follow `GameWorld`.
add_subdirectory(World/SceneMirror)
# `RenderKit` depends on `SceneMirror.Interfaces`, `PostProcess.Interfaces`, `Atmosphere.Interfaces`,
# `NanoMesh.Interfaces` and `StandardAssets.Interfaces` -- all of them configured above.
add_subdirectory(Rendering/RenderKit)
# `SceneRenderer` depends on `RenderKit.Interfaces`, `SceneMirror.Interfaces`, `GPUDriven.Interfaces`,
# `PostProcess.Interfaces`, `Atmosphere.Interfaces`, `Material.Interfaces`, `SurfaceCache.Interfaces`,
# `VirtualShadowMap.Interfaces` and `VoxelSDF.Interfaces` -- all of them configured above.
add_subdirectory(Rendering/SceneRenderer)

# ── 7. UI ──────────────────────────────────────────────────────────────────────────────────────
# `UI` is the declarative component-tree registry (it cannot draw). `UIFeature` is the sole ImGui
# translation boundary and names `UI` + `Render` + `RenderKit` + `RHI` + `Platform` interfaces.
add_subdirectory(UI/UI)
add_subdirectory(UI/UIFeature)

# ── 8. Scripting ───────────────────────────────────────────────────────────────────────────────
# `Script` is the language-agnostic host; `LuaScript` is a backend of it and therefore names
# `Script.Interfaces` in its PRIVATE_DEPS, so it MUST be configured after `Script` exists. The build order
# has nothing to do with the RUNTIME install order (that is each module's own `Dependencies` array:
# `LuaScript -> Script -> Log`). `ScriptBindings` is the game-side control surface: it names only the
# engine plugins' header-only `.Interfaces` targets, so it imports no plugin `.lib`.
add_subdirectory(Scripting/Script)
add_subdirectory(Scripting/LuaScript)
add_subdirectory(Scripting/ScriptBindings)

# ── 9. Editor ──────────────────────────────────────────────────────────────────────────────────
# Every target inside is `TYPE Editor`, so a `MAHO_TARGET_TYPE=Runtime` configure creates none of them and
# prints one `[Maho] Skipping Editor-only plugin` status line per plugin. They are configured LAST because
# each one consumes the whole runtime tree above.
add_subdirectory(Editor/AssimpImporter)
add_subdirectory(Editor/MahoMCP)
add_subdirectory(Editor/MahoAgentBus)