# The ENGINE-MECHANISM plugins. Every one of them is zero-app-assumption:
#   Common/    Paths, Name, Config, Log   (infrastructure services)
#   Platform/  the OS surface (window / input / message pump)
#   Math/      header-only vector / matrix math (INTERFACE)
#   Physics/   the light physical mechanism: static AABBs, raycast, LOS, capsule slide (no app concept)
#   ECS/       the multi-instance ECS data container (NO world / system / phase concept)
#   Asset/     the FORMAT-FREE asynchronous asset mechanism (bytes + caller codec + catalog)
#   RHI/       the Vulkan device (no engine type above it)
#   Render/    the FLAT RDG + named persistent targets + factory/PSO mechanism (no topology)
#   UI/        the declarative component-tree registry (cannot draw)
#   Script/    the language-AGNOSTIC scripting host (zero Lua, zero sol2, zero third-party)
#   LuaScript/ the Lua backend for Script (ANONYMOUS; the only target that sees Lua 5.4 + sol2)
#
# Nothing concrete lives here: standard assets, the 3D render kit, components, the scene mirror, the UI
# translator and the whole editor suite are project-side and live under
# `Maho/Projects/DefaultGame/Plugins/`.
#
# Order matters only for `target_link_libraries` forward references: a plugin that names another
# plugin's header-only `*.Interfaces` target in its INTERFACE_DEPS / PRIVATE_DEPS must be configured
# AFTER that target exists. Nothing here changes the runtime install order -- that is
# `StartupModules` + each module's own `Dependencies` array.
add_subdirectory(Common)
add_subdirectory(Platform)
add_subdirectory(Math)
# `Physics` needs only `Math` (its Public header's value vectors) and `Log.Interfaces` (Private sources),
# so it is configured right after `Math` and before every consumer of `Physics.Interfaces`.
add_subdirectory(Physics)
add_subdirectory(ECS)
add_subdirectory(RHI)
# `Asset` is format-free and links NO Math: it is configured before `Render`, whose `.Interfaces`
# target is then a pure include path as well.
add_subdirectory(Asset)
# `NanoMesh` is the pure-CPU Cluster-LOD DAG builder. Its `Public/NanoMesh/INanoMesh.h` needs only
# `Math`, but its `.masset` persistence header (`Public/NanoMesh/NanoMeshCodec.h`) names the header-only
# `Asset.Interfaces` target in its PRIVATE_DEPS -- so it is configured AFTER `Asset` and BEFORE
# `GPUDriven` (the first consumer of `NanoMesh.Interfaces`). That ordering is a `target_link_libraries`
# forward-reference requirement only: `NanoMesh.dll` still names no RHI / Render / platform / Asset
# `.lib`, and `Asset` is probed at run time through `GetAssetService()`.
add_subdirectory(NanoMesh)
add_subdirectory(Render)
# `VoxelSDF` is the INDEPENDENT voxel / SDF mechanism (Batch 2, subtask 2A): a two-level sparse brick
# volume, a pure-CPU exact mesh-SDF baker with a `.masset` payload, and a four-cascade toroidal 3D
# clipmap. It is configured right after `Render` because its Private sources name `Render.Interfaces`
# (the `Setup`-stage feature) and its `.masset` codec header names `Asset.Interfaces` -- both are
# include-path-only targets, so `VoxelSDF.dll` still imports nothing but MahoCore + CRT + KERNEL32 and
# falls back to its CPU-only surface when no RHI / Render / Asset is installed.
add_subdirectory(VoxelSDF)
# `SurfaceCache` is the INDEPENDENT surface-cache mechanism (Batch 2, subtask 2B): six-face mesh cards, a
# binary-buddy atlas, the static G-Buffer capture / temporal compute relight split, octahedral probes and
# the sky TextureCube + L2 SH bake. It is configured right after `Render` (its Private sources name the
# header-only `Render.Interfaces` target for the `Setup`-stage feature and the GLSL -> SPIR-V bridge), so
# `SurfaceCache.dll` still imports nothing but MahoCore + CRT + KERNEL32 and falls back to its CPU-only
# surface when no RHI / Render is installed. It shares NOTHING with `VoxelSDF` -- the two are sibling
# modules, and either one installs without the other.
add_subdirectory(SurfaceCache)
# `SpatialAccel` is the engine's spatial-acceleration mechanism: a 64 B BVH2 with inlined child AABBs,
# a 16-bin SAH builder, a Morton LBVH builder, an in-place O(N) refit, three exact CPU queries and the
# GPU upload + the standard GLSL traversal snippet. It is configured AFTER `Render` (its Private sources
# name the header-only `Render.Interfaces` target) and BEFORE `GPUDriven`, which names only its
# `.Interfaces` target -- include paths, never `SpatialAccel.lib`, so `GPUDriven.dll` still imports
# nothing but MahoCore + CRT + KERNEL32 and falls back to its flat cull when this DLL is absent.
add_subdirectory(SpatialAccel)
# `VirtualTexture` is the SVT + RVT virtual-texturing engine (phase ③). It is configured AFTER `Render`
# because its sources name `Render.Interfaces` (the `Setup`-stage feature + the flat RDG), and it is
# deliberately independent of `NanoMesh` / `GPUDriven`: virtual textures and virtual geometry share the
# engine's mechanisms (`RHI` / `Render` / `VFS` / `Log`) and never each other, so either one installs,
# hot-reloads and unloads without the other. Its `.Interfaces` target is include paths only.
add_subdirectory(VirtualTexture)
# `GPUDriven` builds on the indirect / bindless primitives Step 1 added to `RHI` and on the RDG buffer
# tracking in `Render`, so it is configured only after both header-only interface targets exist. It is a
# pure mechanism (mesh ranges + instances + a cull count), never a project concern.
add_subdirectory(GPUDriven)
add_subdirectory(UI)
# `Script` is the language-agnostic host; `LuaScript` is a backend of it and therefore names
# `Script.Interfaces` in its PRIVATE_DEPS -- so it MUST be configured after `Script` exists.
# The build order has nothing to do with the RUNTIME install order (that is each module's own
# `Dependencies` array: `LuaScript -> Script -> Log`).
add_subdirectory(Script)
add_subdirectory(LuaScript)

# `GameEngine/` holds the ENGINE-side content mechanisms (`PCG/PCGScatter`, `WorldFX/*`, ...). It is
# configured LAST on purpose: every one of those plugins names `Math` (and, for its Private sources,
# `Log.Interfaces`) in its dependency list, so those header-only `.Interfaces` targets must already
# exist. Nothing here depends on `Projects/DefaultGame/`, and no project-side target may be reachable
# from this directory.
add_subdirectory(GameEngine)