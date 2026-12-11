# Anonymous scene-rendering orchestrator plugin (`SceneRenderer.dll`), a pure implementation plugin:
#   - no `Public/` directory at all: nothing includes this plugin, it only registers itself into
#     `IRenderService` through the frozen `Render.Interfaces` header;
#   - PRIVATE links only interface targets (`Render.Interfaces` / `SceneMirror.Interfaces` /
#     `RHI.Interfaces` / `Log.Interfaces` / `Math`), so its PE import table can never contain
#     `Render.dll`, `SceneMirror.dll`, `RHI.dll` or `vulkan-1.dll`;
#   - zero third-party headers: the shaders are GLSL strings compiled by `IRenderService`.
#
# It is the project side's `FDeferredShadingSceneRenderer` analogue: the ONE module that turns a
# `FRenderSceneSnapshot` into what the GPU-driven pipeline draws, shades and shadows. It was called
# `MeshFeature` until the split that gave each render responsibility its own translation unit:
#
#   Private/SceneRendererModule.cpp     module lifecycle + `SetupPasses` (incl. the classic fallback draw)
#   Private/SceneGeometryFeeder.cpp     NanoMesh / WholeMesh / fallback registration + `PublishInstances`
#   Private/SceneLightingAndViews.cpp   local lights, decals, reflection probes, DFAO, the view set
#   Private/SceneGiAndSdfFeeder.cpp     SurfaceCache cards + sky SH + VoxelSDF + the indirect channel
#   Private/SceneShadowFeeder.cpp       the 17-level virtual shadow map (clipmap + page raster)
#
# `Private/SceneRendererInternal.h` is the ONE shared header (constants, POD records, pure helpers and the
# `FSceneRendererModule` declaration); `Private/SceneRendererShaders.h` is the ONE shader description table.
maho_add_plugin(
	NAME SceneRenderer
	TYPE Runtime
	HEADERS
		# The declarative sources of the plugin's three GPU parameter blocks (two std140 uniform
		# blocks + the per-draw push range). `maho_generate_ubo_layout` (see the call below) turns each
		# into `GeneratedUboLayout/<Name>.generated.h`; they are listed here for IDE grouping only --
		# the generation is attached by that call, which also re-adds them as target sources (a
		# repeated `target_sources` entry is one source file, not two).
		#
		# The `.block` FILE NAMES are deliberately unchanged by the rename: they are the single source of
		# the generated `KMeshScene*` / `KThinNormal*` / `KMeshObjectPush*` constants every TU pins its
		# `offsetof`/`sizeof` asserts against, so renaming a block would churn the generated symbol names
		# (and the spliced GLSL) for no behavioural gain.
		Private/Shaders/Blocks/MeshSceneUniform.block
		Private/Shaders/Blocks/ThinNormal.block
		Private/Shaders/Blocks/MeshObjectPush.block
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h`
		# (see the `maho_embed_shaders` call below). Listed for IDE grouping only.
		#
		# The `.glsl` FILE STEMS are unchanged for the same reason (plus the F2 byte contract): the stem
		# IS the generated C++ variable name (`KMeshFeatureVertexShader`, ...), and those bytes are what
		# `SceneRendererShaders.h`'s `constexpr FShaderProgramDesc`s reproduce byte for byte.
		Private/Shaders/KMeshFeatureFragmentShader.glsl
		Private/Shaders/KMeshFeatureThinNormalFragmentShader.glsl
		Private/Shaders/KMeshFeatureThinNormalVertexShader.glsl
		Private/Shaders/KMeshFeatureVertexShader.glsl
		# The one shared internal header (moved verbatim out of the old single translation unit) and the
		# one shader description table. `Private/` is already on this target's PRIVATE include path, so
		# every `.cpp` reaches them with `#include "SceneRendererInternal.h"`.
		Private/SceneRendererInternal.h
		Private/SceneRendererShaders.h
	SOURCES
		# Module lifecycle, the GPUDriven binding, `DriveMaterialService`, `SetupPasses` and the module
		# entry point. It also carries the four assembled-byte `static_assert`s, because it is the TU that
		# hands the stage bytes to `IShaderProgramLibrary::AcquireGlslStage`.
		Private/SceneRendererModule.cpp
		# Scene -> GPU instance/material feeding (one primitive -> its instances, whatever geometry path).
		Private/SceneGeometryFeeder.cpp
		# Lights, decals, probes, DFAO and the frame's view set.
		Private/SceneLightingAndViews.cpp
		# SurfaceCache cards + sky SH + VoxelSDF + the thin-normal / screen-probe-gather indirect channel.
		Private/SceneGiAndSdfFeeder.cpp
		# The virtual shadow map: clipmap, receiver marking, page raster and publication.
		Private/SceneShadowFeeder.cpp
	PRIVATE_DEPS
		Config.Interfaces
		GPUDriven.Interfaces
		# The pure-CPU Cluster-LOD container (`FNanoMeshAsset`) this feature registers with the plugin.
		# Header-only: an include path and NO import, so `NanoMesh.dll` stays out of the PE import table.
		NanoMesh.Interfaces
		# W0.2 / M10-G1: the `ISurfaceCacheService` contract the 3A HDR path drives (mesh cards + the
		# time-sliced relight + the L2 sky SH + the card atlases). HEADER-ONLY exactly like the two above:
		# the service is resolved through `Maho::GetSurfaceCache()`, so `SurfaceCache.dll` is never linked
		# and a process that does not install it keeps the pre-W0.2 hemisphere ambient.
		SurfaceCache.Interfaces
		# Wave 2A / S1..S7: the `IVirtualShadowMapService` contract the 3A HDR path drives (the 17-level
		# directional clipmap, the page cache, the physical page raster and the SMRT tuning). HEADER-ONLY
		# exactly like the three above: the service is resolved through `Maho::GetVirtualShadowMap()`, so
		# `VirtualShadowMap.dll` is never linked and a process that does not install it keeps the shipped
		# four-cascade CSM PCF.
		VirtualShadowMap.Interfaces
		# Gap #2 / 2.1: the `IVoxelSDFService` contract the card relight's shadow masks trace (the four
		# toroidal clipmap cascades + the mesh-SDF block registry). HEADER-ONLY exactly like the four above:
		# the service is resolved through `Maho::GetVoxelSDF()`, so `VoxelSDF.dll` is never linked and a
		# process without it keeps the documented "no SDF occlusion, every shadow factor 1" degrade.
		VoxelSDF.Interfaces
		# 3A / W1B.3: the TAA projection jitter. `PostProcess.Interfaces` is HEADER-ONLY here: the only
		# symbol used is the inline `Maho::PostProcessApplyProjectionJitter` (plus the `IPostProcess.h`
		# declarations it lives beside), so this adds an include path and NO import -- `dumpbin
		# /DEPENDENTS SceneRenderer.dll` still shows no `PostProcess.dll`, and a process that never installs
		# the chain still renders (the kit simply publishes a zero jitter).
		PostProcess.Interfaces
		Render.Interfaces
		RenderKit.Interfaces
		SceneMirror.Interfaces
		# Wave B2b-2: the CPU producer of a DYNAMIC skinned mesh (`ISkeletalRuntime`, resolved through
		# `Maho::GetSkeletalRuntime()`). HEADER-ONLY exactly like the services around it: no `.lib`, no
		# import, and a process without the plugin draws no character instead of failing to load.
		SkeletalRuntime.Interfaces
		# Wave B2b / W4: the GPU skinning ABI (`Animation/GpuSkinningTypes.h`: `FGpuSkinSourceVertex` /
		# `FGpuSkinnedVertex` and the pure `MakeGpuSkinSourceVertex` converter) that
		# `ISkeletalRuntime::GetMeshDrawData` publishes and that `Render/GpuSkinning.h` reads. It arrives
		# transitively through BOTH `SkeletalRuntime.Interfaces` and `Render.Interfaces`, but a header this
		# plugin includes DIRECTLY names its own target -- the rule `Plugins/Rendering/GPUDriven/CMakeLists.txt`
		# documents for `ShaderProgram.Interfaces` -- so a change in either neighbour's own dependency list
		# cannot silently break this one. Header-only, no `.lib`: `Animation.dll` stays out of the PE import
		# table.
		Animation.Interfaces
		# Stage 3 / 3A: the ENGINE's 4-cascade sun CSM (`IAtmosphereService::ComputeCsmCascades`). The
		# project side used to keep its own 260-line copy of that math; it is gone and this header is what
		# replaced it. HEADER-ONLY: the service is resolved through `Maho::GetAtmosphere()`, so
		# `Atmosphere.dll` stays out of the PE import table and a process without it simply publishes no
		# cascades (`ShadowCascadeCount == 0`), never a second private implementation.
		Atmosphere.Interfaces
		RHI.Interfaces
		Log.Interfaces
		Math
		# Gap #1 / 1.3: `IMaterialService` (the async permutation pump, the dirty-parameter flush, the real
		# `MaterialInstanceIndex` / `ShadingBinId`). HEADER-ONLY exactly like the four above: the service is
		# resolved through `Maho::GetMaterialService()`, so `Material.dll` is NEVER linked and a process that
		# does not install it keeps the pre-Gap-#1 GPUDriven-only path byte-for-byte.
		Material.Interfaces
)

# ── GLSL sources (pure `.glsl`, embedded at BUILD time)
#    Contract + pitfalls: docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md §1 and Appendix A.
#
# Each kernel is a real shader source file under `Private/Shaders/`, with `#version ...` at byte 0
# wherever the legacy literal carried one (a few are BODIES appended to a shared snippet, exactly as
# before -- they are fragments, not standalone shaders, and stay that way byte for byte).
# `maho_embed_shaders` regenerates `Shaders/<VarName>.glsl.h` in the build tree from these files,
# holding the SAME BYTES, so the C++ changed only by the `#include` path (plus, where a site sat inside
# a function or a struct, one statement that binds the legacy name to the embedded variable).
#
# The file stem IS the C++ variable name (contract 1.1). The legacy `/// @file / @brief / 原文件:行号`
# block lives HERE and not inside the `.glsl`: the embedded bytes are the frozen shader text, and a
# leading comment would push `#version` off byte 0.
#
# The four kernels carry the `MeshFeature` prefix because they were extracted while this plugin had that
# name, and the stems are FROZEN by the F2 byte contract (a stem change renames the generated variable and
# every `K<Stage>ShaderLiteral` with it). They also collide-proof this plugin against `GPUDriven`, which
# exports its build-side `Shaders/` directory (it owns `Public/.../Shaders/`): `GPUDriven`'s
# `KThinNormalFragmentShader.glsl` is a DIFFERENT shader (the vis-buffer thin pass, 5384 B, against this
# project pass's 4729 B), so an unprefixed stem would put two different headers under one name on one
# include path -- the cross-target twin of the shadowing hazard in the plan's A5 #1. The legacy C++ names
# (`KVertexShader`, ...) are kept at each site by one `constexpr` binding.
#   KMeshFeatureFragmentShader.glsl            Fragment stage — the SAME lit model, now modulated by an optional albedo texture.
#                                            was Projects/DefaultGame/Plugins/MeshFeature/Private/MeshFeatureModule.cpp:535-580; legacy declaration `constexpr const char* KFragmentShader`; UE provenance: none recorded above the original definition.
#   KMeshFeatureThinNormalFragmentShader.glsl  The thin G-buffer's fragment stage: depth -> world position -> world normal + roughness.
#                                            was Projects/DefaultGame/Plugins/MeshFeature/Private/MeshFeatureModule.cpp:647-770; legacy declaration `constexpr const char* KThinNormalFragmentShader`; UE provenance: none recorded above the original definition.
#   KMeshFeatureThinNormalVertexShader.glsl    The thin G-buffer's vertex stage: one full-screen triangle, no vertex buffer at all.
#                                            was Projects/DefaultGame/Plugins/MeshFeature/Private/MeshFeatureModule.cpp:635-644; legacy declaration `constexpr const char* KThinNormalVertexShader`; UE provenance: none recorded above the original definition.
#   KMeshFeatureVertexShader.glsl              Vertex stage: object transform + scene view-projection, world normal / tangent / colour forwarded.
#                                            was Projects/DefaultGame/Plugins/MeshFeature/Private/MeshFeatureModule.cpp:488-527; legacy declaration `constexpr const char* KVertexShader`; UE provenance: none recorded above the original definition.

maho_embed_shaders(TARGET SceneRenderer)

# ── GPU parameter blocks, generated from their `.block` declarations ─────────────────────────────
#
# ONE `GeneratedUboLayout/<Name>.generated.h` per block, holding -- from ONE layout pass per block --
# `KMeshSceneBlockBytes` / `KThinNormalBlockBytes` (std140) and `KMeshObjectPushBlockBytes` (std430
# push range), the per-field `Offset_` / `Span_` constants, `K<Prefix>Set` / `K<Prefix>Binding` (the
# `.block` spells both as numbers) and `K<Prefix>BlockGlsl` (the GLSL declaration itself, every member
# carrying `layout(offset = N)`).
#
# There are THREE `.block` files for FOUR declarations: `MeshSceneUniform.block` is declared by BOTH
# the vertex and the fragment stage (they read the same 96 B per-slot upload), so it is one block and
# one generated text, spliced into both. Each `.glsl` carries the single line `//@MAHO_UBO_BLOCK@`
# where its `layout(...) uniform ...` declaration used to sit, and the `constexpr` desc tables in
# `Private/SceneRendererShaders.h` put the generated text back at that marker position in source order,
# asserting the marker count at BUILD time.
#
# The build-side directory is added PRIVATE here (this plugin is the only block user), and because
# this plugin has no `Public/` there is no `SceneRenderer.Interfaces` target for the generator to export
# it through: `maho_add_plugin` only creates one when `Public/` exists, which is exactly right for an
# anonymous feature plugin.
maho_generate_ubo_layout(TARGET SceneRenderer
	BLOCKS
		Private/Shaders/Blocks/MeshSceneUniform.block
		Private/Shaders/Blocks/ThinNormal.block
		Private/Shaders/Blocks/MeshObjectPush.block)