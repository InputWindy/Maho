# `Terrain.dll` -- the INDEPENDENT GPU CDLOD terrain mechanism (M2-A):
#
#   1. **Deterministic fantasy height field + CPU CDLOD quadtree.** `GenerateFantasyHeightmap` builds a
#      multi-octave RIDGED multifractal mountain range, carves eroded river valleys, terraces the gentle
#      grass slopes and derives an eight-channel ecology splat map (grass / moss / rock / flowers / sand /
#      snow / dirt / gravel) from height + slope + curvature. `SelectCdlodNodes(CameraPos, Planes[6], ...)`
#      walks the quadtree from the root, AABB-culls against the six frustum planes and subdivides by the
#      level's split radius, emitting a flat array of 64-byte `FTerrainPatchInstance` records.
#   2. **Continuous vertex morphing.** The vertex stage snaps every vertex towards its PARENT lattice with
#      a per-vertex factor derived from the camera distance, and the per-level morph range is exactly the
#      level's split radius -- so a patch reaches `t == 1` (parent lattice) at the same distance at which
#      its parent takes over. Shared edges carry identical world positions and both sides sample the SAME
#      height texel, so the LOD switch is crack-free by construction, not by a stitch pass.
#   3. **Eight-layer Height-Lerp + steep-slope triplanar.** `EffectiveWeight[i] = max(Splat[i] +
#      HeightBias[i] * HeightContrast[i] - (MaxWeight - BlendDepth), 0)`, then normalised: a grass seam
#      shows rock and a sand edge meets stone sharply instead of dissolving into semi-transparent mud.
#      Above `1 - N.y > SlopeThreshold` the detail is blended from three `pow(abs(N), 4)` projections.
#      The CPU reference (`EvaluateTerrainSurfaceCpu`) and the GPU shader are the same expression tree.
#   4. **Native RVT bake provider.** `GetRvtBakeProvider()` implements
#      `IVirtualTextureBakeProvider::OnBakeVirtualPage` and bakes any `(PageX, PageY, MipLevel)` with a
#      compute dispatch into the pool's `136 x 136` physical tile -- 4 px protective border included, and
#      replicated by clamping the local coordinate so the seam is filter-clean.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Terrain.dll`):
#   INTERFACE_DEPS  Math                  (`Public/Terrain/ITerrain.h` names `FVec2` / `FVec3` / `FMat4`)
#                   RHI.Interfaces        (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                          header-only, so `RHI.dll` is reached at RUN time, never at link)
#                   Render.Interfaces     (`Public/Terrain/ITerrain.h` spells `BuildTerrainGlsl` --
#                                          and `KTerrainSurfaceParts` -- in `FShaderProgramDesc` /
#                                          `AssembleShaderProgram` / `MakeMarkedProgramParts`
#                                          (`Render/ShaderProgramDesc.h`, plan item F2: the renderer's ONE
#                                          shader assembler). Header-only, depends on `Core` only, so
#                                          naming the Interfaces target here is an INCLUDE path, never a
#                                          link edge: `IRenderService` still turns the assembled GLSL into
#                                          SPIR-V at RUN time and it is named in the Private sources only.
#                                          The dependency DIRECTION is unchanged -- a mechanism plugin
#                                          above `Render` -- exactly like `Atmosphere` / `PostProcess` /
#                                          `VirtualShadowMap`, whose public headers did the same in F2)
#                   VirtualTexture.Interfaces (`IVirtualTextureBakeProvider` -- the WHOLE coupling between
#                                          this plugin and virtual texturing: one pure interface header)
#                   Physics.Interfaces    (WAVE 1A: `Public/Terrain/TerrainCollisionBridge.h` converts the
#                                          terrain's pure-numeric height-field export into the physics
#                                          service's collision body. HEADER-ONLY, so `Physics.dll` is still
#                                          reached ONLY through the anonymous `GetPhysicsService()` probe
#                                          at RUN time -- `Terrain.dll` keeps importing nothing but
#                                          MahoCore + CRT + KERNEL32, and a process without `Physics.dll`
#                                          keeps the pre-1A terrain byte for byte)
#   PRIVATE_DEPS    Log.Interfaces        (the log macros resolve through the service registry)
#                   Material.Interfaces
#                                         (Stage 3A: the anonymous `Maho::GetMaterialService()` probe, the
#                                          `EVertexFactoryType::TerrainCdlod` PSO query, the unified
#                                          `MaterialParamSSBO` and the generated `FMaterialFrameConstants` /
#                                          material push-constant ABI in the Private sources only.
#                                          HEADER-ONLY: `Material.dll` is reached through the service
#                                          registry at RUN time, is NEVER linked, and a process without it
#                                          keeps the native `DirectDraw` / `RvtAtlas` path byte for byte)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `Water` / `Foliage` / `Atmosphere` / `PostProcess` /
# `NanoMesh` / `GPUDriven` / `Projects/*` symbol and includes no such header. A consumer links only the
# header-only `Terrain.Interfaces` target and resolves `GetTerrain()` at run time, so the whole mechanism
# disappears from the process when this DLL is not installed -- and with no `VirtualTexture.dll` the
# terrain still renders through its own direct-draw path (`VirtualTexture` is an OPTIONAL accelerator).
#
# `Math` / `RHI` / `Render` / `VirtualTexture` are all configured BEFORE the `WorldFX/` group, so naming
# their header-only `.Interfaces` targets here is a forward reference the configure order already
# satisfies.

# ── GLSL source separation (docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md, contract 1.1) ────────────
# The 6 shaders of this plugin are pure `.glsl` files under `Private/Shaders/` and
# `Public/Terrain/Shaders/`. The FILE STEM IS THE C++ VARIABLE NAME (`KTerrainBakeStageGlsl.glsl` ->
# `inline constexpr const char* KTerrainBakeStageGlsl`), and `maho_embed_shaders(TARGET Terrain)` below
# generates `Shaders/<VarName>.glsl.h` into the build tree at build time. The declared TYPE stays the
# default `const char*` because the DIAGNOSTIC-ONLY legacy assembler concatenates
# (`std::string("#version 450\n") + KX`) and calls `std::strlen(KX)` -- `std::string_view` breaks both --
# while the PRODUCTION path (F2) takes the same literal as a `std::string_view` PART
# (`KTerrainSurfaceParts` in `ITerrain.h`, the five stage descs in `TerrainShaders.h`), which is exactly why
# one embedded declaration serves both.
#
# Each shader's doc block (`@brief` + definition site + namespace) used to live inside its own
# `.glsl.h`; it lives HERE now, because the `.glsl` body is frozen byte-for-byte and most bodies must
# keep their exact first byte (a leading newline, or `#version 450` at offset 0).
#   KTerrainBakeStageGlsl.glsl              The RVT bake kernel: one physical tile of the terrain
#                                           surface, border included.  (was TerrainBakeStage.glsl.h)
#   KTerrainFragmentStageGlsl.glsl          The direct-draw fragment stage: eight-layer Height-Lerp +
#                                           steep-slope triplanar, per pixel.  (was
#                                           TerrainFragmentStage.glsl.h)
#   KTerrainRvtFragmentStageGlsl.glsl       The RVT-atlas fragment stage: ONE virtual-texture sample
#                                           instead of the whole layer stack.  (was
#                                           TerrainRvtFragmentStage.glsl.h)
#   KTerrainShadowFragmentStageGlsl.glsl    The SHADOWED direct-draw fragment stage: the same surface
#                                           model, lit through a 4-cascade atlas.  (was
#                                           TerrainShadowFragmentStage.glsl.h)
#   KTerrainVertexStageGlsl.glsl            The CDLOD vertex stage (used by BOTH the PBR and the
#                                           `PositionOnly` pipelines).  (was TerrainVertexStage.glsl.h)
#   KTerrainSurfaceGlsl.glsl                The terrain surface model as GLSL, expression-for-expression
#                                           identical to the CPU helpers above.  (was
#                                           TerrainSurface.glsl.h)
maho_add_plugin(
	NAME Terrain
	TYPE Runtime
	HEADERS
		Public/Terrain/ITerrain.h
		Public/Terrain/TerrainCollisionBridge.h
		Private/TerrainCdlod.h
		Private/TerrainShaders.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only.
		Private/Shaders/KTerrainBakeStageGlsl.glsl
		Private/Shaders/KTerrainFragmentStageGlsl.glsl
		Private/Shaders/KTerrainRvtFragmentStageGlsl.glsl
		Private/Shaders/KTerrainShadowFragmentStageGlsl.glsl
		Private/Shaders/KTerrainVertexStageGlsl.glsl
		Public/Terrain/Shaders/KTerrainSurfaceGlsl.glsl
		# The declarative sources of the plugin's FOUR parameter blocks. `maho_generate_ubo_layout`
		# below turns each one into `GeneratedUboLayout/<Name>.generated.h` (the C++ offsets AND the
		# GLSL declaration, from ONE std140 / std430 pass) at build time; `ITerrain.h` pins every field
		# with `offsetof`, and each `.glsl` keeps a `//@MAHO_UBO_BLOCK@` marker that `BuildTerrainGlsl`
		# replaces with the generated text. HEADERS is IDE grouping only -- the generation is attached by
		# the `maho_generate_ubo_layout(...)` call at the bottom of this file.
		Private/Shaders/Blocks/TerrainFrame.block
		Private/Shaders/Blocks/TerrainShadowBlock.block
		Private/Shaders/Blocks/TerrainPatchPush.block
		Private/Shaders/Blocks/TerrainBakePush.block
	SOURCES
		Private/TerrainModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		Render.Interfaces
		VirtualTexture.Interfaces
		Physics.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
		Material.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the 6 kernels above. The generated headers are reached
# from this plugin's own `Public/` and `Private/` headers, so the function also exports the build-side
# include directory through `Terrain.Interfaces`: that is what lets a consuming target resolve
# `#include "Shaders/<VarName>.glsl.h"` out of its own `-I` list. `const char*` (the default) is
# REQUIRED here -- `std::strlen(KX)` does not accept a `std::string_view`.
maho_embed_shaders(TARGET Terrain)

# ── The four parameter blocks: ONE declarative source each, generated at build time ──────────────
#
# The plugin used to declare its blocks by hand in SEVEN places -- `TerrainFrame` inside the PUBLIC
# `KTerrainSurfaceGlsl.glsl`, `TerrainShadowBlock` in the shadow fragment stage, the two push constants in
# the vertex / bake stages, plus the written-in `544` / `352` / `32` byte counts in `ITerrain.h` and
# `TerrainModule.cpp`. Nothing compared them, so a field inserted in one copy shifted the others silently.
#
# Now `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) emits, from ONE layout pass per block,
# `GeneratedUboLayout/<Name>.generated.h` in the build tree:
#
#   K<Prefix>BlockBytes / K<Prefix>Offset_<Field> / K<Prefix>Span_<Field>   (C++ side)
#   K<Prefix>Binding / K<Prefix>Set                                        (the two UBO slots)
#   K<Prefix>BlockGlsl   -- the declaration, every member `layout(offset = N)`; the UBOs spell their
#                           `binding` as a LITERAL, so neither the shader nor the C++ side holds a copy
#
# `Public/Terrain/ITerrain.h` includes the four headers (that is where the C++ mirror structs live) and
# pins every field with `offsetof` against the generated offset, so a reorder is a BUILD failure in every
# translation unit that includes it. Since F2 each stage's generated text enters the program as a
# `BlockDeclaration` PART: `KTerrainSurfaceParts` in `ITerrain.h` converts the PUBLIC snippet's marker into
# a part index at COMPILE time, and `TerrainShaders.h` does the same for the five stage bodies, pinning
# every stage's marker COUNT with a `static_assert`. No production path searches the text any more.
#
# The directory is exported through `Terrain.Interfaces` for the same reason `maho_embed_shaders` exports
# its own: `ITerrain.h` is a PUBLIC header and it builds `KTerrainSurfaceParts` out of `KTerrainBlockGlsl`,
# so a consumer that links only the header-only interface target (a game pass, the sandbox) has to resolve
# it out of its own `-I` list too.
maho_generate_ubo_layout(TARGET Terrain
	BLOCKS
		# The per-frame block (`FTerrainGpuFrame`, 544 B) the public snippet declares at slot 0.
		Private/Shaders/Blocks/TerrainFrame.block
		# The cascade-shadow block (`FTerrainShadowBlock`, 352 B) the shadow variant declares at slot 1.
		Private/Shaders/Blocks/TerrainShadowBlock.block
		# The per-patch push constant (`FTerrainPatchInstance`, 64 B) of the CDLOD vertex stage.
		Private/Shaders/Blocks/TerrainPatchPush.block
		# The RVT bake push constant (32 B, two `ivec4` rows) of the bake kernel.
		Private/Shaders/Blocks/TerrainBakePush.block)

# ── M4-3: the declarative ShaderCatalog (the FIVE static terrain stages) ─────────────────────────────
#
# `Private/TerrainShaderCatalog.cpp` describes `Terrain.Vertex` / `.Fragment` / `.ShadowFragment` /
# `.RvtFragment` / `.Bake` to the build's program catalog, so that `AcquireProgram` (dev) and
# `MahoShaderCook --enumerate` (offline) can bake them WITHOUT any caller holding GLSL. All five are STATIC
# descs -- the shadow / RVT variants are separate BODIES selected by the caller, so there is no define set
# that changes the assembled bytes and the catalog refuses one instead of filing a key that claims a
# variant the module is not.
#
# The translation unit is NOT part of this target: the declaration below attaches it to
# `ShaderProgramCompiler` (`TYPE Compiler`), which is the only module allowed to know what a program's
# assembly is. That is why the file can include `<ShaderCompiler/IShaderProgramRegistry.h>` and
# `TerrainShaders.h` while `Terrain.dll`'s PE import table and `ITerrainService`'s vtable stay byte-identical.
#
# `DEPS` are INTERFACE targets ONLY -- the macro refuses a real library. `Terrain.Interfaces` carries
# `<Terrain/ITerrain.h>` plus the `Render.Interfaces` / `RHI.Interfaces` / `Math` / `VirtualTexture.Interfaces`
# / `Physics.Interfaces` headers it propagates, and it exports the build-side directory of BOTH generators
# (`Shaders/*.glsl.h` from `maho_embed_shaders`, `GeneratedUboLayout/*.generated.h` from
# `maho_generate_ubo_layout`). `INCLUDE_DIRS Private` is what lets the catalog say
# `#include <TerrainShaders.h>` instead of climbing out of the directory with `../../`.
maho_register_shader_catalog(
	OWNER Terrain
	LAYER Engine
	SOURCES Private/TerrainShaderCatalog.cpp
	DEPS Terrain.Interfaces ShaderProgram.Interfaces
	INCLUDE_DIRS Private)
