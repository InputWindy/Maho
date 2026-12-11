# `Water.dll` -- the INDEPENDENT water-optics mechanism (M2-B):
#
#   1. **Multiple Gerstner waves (4..8 directional trains).** `FGerstnerWave` carries direction / steepness
#      / wavelength / speed; `WaterClampWaves` scales the whole stack so that `sum(Steepness) <= 0.95`,
#      which is the exact condition under which the Gerstner horizontal Jacobian can never reach zero --
#      i.e. the surface can never fold through itself and the crests can never knot. The CPU reference
#      (`EvaluateGerstnerCpu`) returns the displaced position plus the tangent / bitangent / normal, and
#      the GLSL in `KWaterGlsl` is the same expression tree, so a buoyancy probe, a wading character and
#      the pixel stage all agree.
#   2. **Vlachos dual-phase flowmap.** `Phase0 = fract(t * FlowSpeed)`, `Phase1 = fract(... + 0.5)`,
#      `Blend = |2 * Phase0 - 1|`, and the two flow-offset detail layers are cross-faded by
#      `w0 = 1 - Blend` / `w1 = Blend`: the layer that is about to wrap is exactly the one whose weight
#      has reached zero, so the streaming pattern never pops back.
#   3. **Physical optics.** The two optical distances are kept APART: Beer-Lambert EXTINCTION of the seabed
#      radiance over the SLANT path (`exp(-sigma_t * ViewWaterDist)`) and single-scatter IN-SCATTERING of the
#      vertical water COLUMN (`Scatter * (1 - exp(-sigma_t * WaterDepth))`), i.e.
#      `WaterApplyAbsorptionSplit` with the plan's `{0.42, 0.14, 0.06}` per-metre extinction and no blend
#      weight anywhere; a screen-space refraction whose offset is
#      DEPTH-GATED against the scene depth (an offset that lands on geometry above the surface falls back
#      to the un-offset uv, which is what removes the ghost), two-source shoreline foam (water depth plus
#      an OPTIONAL external distance field), Schlick Fresnel with the physical `F0 = 0.02` into an optional
#      `samplerCube` sky (or the neutral unit-radiance placeholder when the caller installs no sky
#      producer: this plugin carries no invented sky colour), a GGX sun glitter lobe that reflects the
#      caller's own sun irradiance, and a double-layer counter-flowing Voronoi seabed caustic.
#   4. **Reverse-Z throughout.** Reconstruction of the seabed world position goes through the INVERSE of
#      the Reverse-Z `ViewProj` (near == 1.0, far == 0.0), and the water pass depth-tests with `Greater`
#      against a clear of `0.0`.
#
# Wave 2C / W2C.5 appends three orthogonal mechanisms (all of them strict APPENDS: `FWaterGpuFrame` is still
# exactly 544 B and every pre-existing vtable slot keeps its position):
#
#   5. **`WaterQuadTree`** -- the screen-space adaptive cut that replaces the fixed `96^2` patch.
#      `FWaterQuadTreeConfig` / the 64 B `FWaterQuadTreeNode` / the deterministic `BuildWaterQuadTree`
#      (nested lattices + a continuous morph to the parent lattice + a border skirt => crack-free by
#      construction, frustum + view-distance culled, near dense / far sparse) live in `IWater.h`;
#      `WaterShaders::BuildQuadTreeVertexGlsl` draws the whole cut in ONE instanced draw out of a
#      `CpuToGpu` node table bound at Set 0 `binding = 12`, and the four optics fragment variants are
#      shared with the fixed patch. `RecordWaterPass` selects it with `FWaterDrawDesc::bUseQuadTree` and
#      falls back (counted) to the fixed patch when the pipelines are unavailable.
#
#   6. **`WaterInfoTexture`** -- ONE `R16G16B16A16_SFloat` image per water body shared by every system:
#      `R` = the displaced surface height, `G` = the water depth, `BA` = the 2D flow. Baked on the CPU
#      (`BakeWaterInfoCpu`, exact with no device at all) and pushed either with a blocking FULL upload or a
#      frame-recorded PARTIAL upload that preserves every texel outside its rectangle. Exposed through
#      `GetWaterInfoTexture()` for the shader (`WaterInfoFetch` in `KWaterUnderwaterGlsl`) and
#      `SampleWaterInfoCpu` for gameplay (swimming / vegetation clearance / foam).
#
#   7. **The underwater optics** -- `FWaterUnderwaterState` + `EvaluateUnderwaterState`, which samples the
#      SAME Gerstner surface the mesh and the buoyancy probe use at the eye's own XZ and reports the SIGNED
#      submersion depth, the per-channel Beer-Lambert transmittance, the exponential absorption fog, the
#      caustic attenuation, the waterline refraction band and the sun's own transmittance; the
#      parameter-driven `KWaterUnderwaterGlsl` snippet carries the identical model to a post-process stage.
#      No new binding, no new GPU block: the frozen Set 0 table is untouched.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Water.dll`):
#   INTERFACE_DEPS  Math            (`Public/Water/IWater.h` names `FVec2` / `FVec3` / `FMat4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList`: header-only, so `RHI.dll` is
#                                    reached at RUN time through `Maho::GetRHI()`, never at link time)
#                   Render.Interfaces (`Public/Water/IWater.h` spells `BuildWaterGlsl` /
#                                    `BuildWaterUnderwaterGlsl` in terms of `FShaderProgramDesc` and
#                                    `AssembleShaderProgram` -- `Render/ShaderProgramDesc.h` (F2), the
#                                    renderer's ONE shader assembler. Header-only: GLSL still reaches
#                                    SPIR-V at run time through `IRenderService`, never at link time)
#   PRIVATE_DEPS    Log.Interfaces    (the log macros resolve through the service registry)
#                   Material.Interfaces
#                                     (Stage 3A: the anonymous `Maho::GetMaterialService()` probe, the
#                                      `EVertexFactoryType::WaterGerstner x EMaterialPassType::
#                                      ForwardTranslucent` PSO query, the unified `MaterialParamSSBO` and the
#                                      generated `FMaterialFrameConstants` / material push-constant ABI in the
#                                      Private sources only. HEADER-ONLY: `Material.dll` is reached through
#                                      the service registry at RUN time, is NEVER linked, and a process
#                                      without it keeps the native `DirectDraw` optics path byte for byte)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `Terrain` / `Foliage` / `Atmosphere` / `PostProcess` /
# `NanoMesh` / `GPUDriven` / `VirtualTexture` / `VoxelSDF` / `SurfaceCache` / `Projects/*` symbol and
# includes no such header. EVERY external texture it consumes -- the opaque colour snapshot, the Reverse-Z
# scene depth, the optional shoreline distance field and the optional sky `TextureCube` -- arrives as a
# plain `FRHITextureHandle` in `FWaterDrawDesc`. A consumer links only the header-only `Water.Interfaces`
# target and resolves `GetWater()` at run time, so the whole mechanism disappears from the process when
# this DLL is not installed.
#
# `Math` / `RHI` / `Render` are all configured BEFORE the `WorldFX/` group, so naming their header-only
# `.Interfaces` targets here is a forward reference the configure order already satisfies.

# ── GLSL source separation (docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md, contract 1.1) ────────────
# The 5 shaders of this plugin are pure `.glsl` files under `Private/Shaders/` and
# `Public/Water/Shaders/`. The FILE STEM IS THE C++ VARIABLE NAME (`KTransmittanceBody.glsl` ->
# `inline constexpr const char* KTransmittanceBody`), and `maho_embed_shaders(TARGET Water)` below
# generates `Shaders/<VarName>.glsl.h` into the build tree at build time. The C++ side is unchanged
# apart from the `#include` PATH (the old short names became the variable names), and the declared
# TYPE stays the default `const char*` because every assembler here concatenates
# (`std::string("#version 450\n") + KX`) and/or calls `std::strlen(KX)` -- `std::string_view` breaks both.
#
# Each shader's doc block (`@brief` + definition site + namespace) used to live inside its own
# `.glsl.h`; it lives HERE now, because the `.glsl` body is frozen byte-for-byte and most bodies must
# keep their exact first byte (a leading newline, or `#version 450` at offset 0).
#   KWaterFragmentStageGlsl.glsl            One fragment variant of the water optics.  (was
#                                           WaterFragmentStage.glsl.h)
#   KWaterQuadTreeVertexStageGlsl.glsl      The ADAPTIVE QUAD-TREE vertex stage: ONE INSTANCE PER NODE,
#                                           the grid decoded from `gl_VertexIndex`.  (was
#                                           WaterQuadTreeVertexStage.glsl.h)
#   KWaterVertexStageGlsl.glsl              The mesh vertex stage: ONE Gerstner grid, decoded from
#                                           `gl_VertexIndex`.  (was WaterVertexStage.glsl.h)
#   KWaterGlsl.glsl                         The water model as GLSL, expression-for-expression identical
#                                           to the CPU helpers above.  (was Water.glsl.h)
#   KWaterUnderwaterGlsl.glsl               The underwater optical model and the water-info fetch as
#                                           GLSL, identical to the CPU helpers.  (was
#                                           WaterUnderwater.glsl.h)
maho_add_plugin(
	NAME Water
	TYPE Runtime
	HEADERS
		Public/Water/IWater.h
		Private/WaterMath.h
		Private/WaterShaders.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only.
		Private/Shaders/KWaterFragmentStageGlsl.glsl
		Private/Shaders/KWaterQuadTreeVertexStageGlsl.glsl
		Private/Shaders/KWaterVertexStageGlsl.glsl
		Public/Water/Shaders/KWaterGlsl.glsl
		Public/Water/Shaders/KWaterUnderwaterGlsl.glsl
		# The declarative sources of the plugin's THREE parameter blocks. `maho_generate_ubo_layout`
		# below turns each one into `GeneratedUboLayout/<Name>.generated.h` (the C++ offsets AND the
		# GLSL declaration, from ONE std140 / std430 pass) at build time; `IWater.h` pins every field
		# with `offsetof`, and each `.glsl` keeps a `//@MAHO_UBO_BLOCK@` marker whose declared position
		# is a `BlockDeclaration` index in the stage's `FShaderProgramDesc` (F2; `BuildWaterGlsl` still
		# consults the markers for a CONSUMER body it does not own). HEADERS is IDE grouping only -- the
		# generation is attached by the `maho_generate_ubo_layout(...)` call at the bottom of this file.
		Private/Shaders/Blocks/WaterFrame.block
		Private/Shaders/Blocks/WaterPassPush.block
		Private/Shaders/Blocks/WaterQuadTreeNodeTable.block
	SOURCES
		Private/WaterModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		# The PUBLIC header spells its program descs in `Render/ShaderProgramDesc.h` (F2), and the
		# Private sources use `IRenderService` as the GLSL -> SPIR-V bridge. Header-only, so a consuming
		# target (and the Sandbox suite) resolves it out of its own `-I` list and no `.lib` is imported.
		Render.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
		Material.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the 5 kernels above. The generated headers are reached
# from this plugin's own `Public/` and `Private/` headers, so the function also exports the build-side
# include directory through `Water.Interfaces`: that is what lets a consuming target resolve
# `#include "Shaders/<VarName>.glsl.h"` out of its own `-I` list. `const char*` (the default) is
# REQUIRED here -- `std::strlen(KX)` does not accept a `std::string_view`.
maho_embed_shaders(TARGET Water)

# ── The three parameter blocks: ONE declarative source each, generated at build time ─────────────
#
# The plugin used to declare its blocks by hand in SIX places -- the frame block inside the PUBLIC
# `KWaterGlsl.glsl`, the pass push constant in BOTH vertex stages (two copies of the same four floats), the
# quad-tree node table (record + block), plus the written-in `544` / `16` / `64` byte counts in `IWater.h`
# and `WaterModule.cpp`. Nothing compared them, so a field inserted in one copy shifted the ones nothing
# watched -- and a displaced `uWaves[]` train is a surface height the shader and the buoyancy probe
# disagree about with no validation error pointing at it.
#
# Now `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) emits, from ONE layout pass per block,
# `GeneratedUboLayout/<Name>.generated.h` in the build tree:
#
#   K<Prefix>BlockBytes / K<Prefix>Offset_<Field> / K<Prefix>Span_<Field>   (C++ side)
#   K<Prefix>Binding / K<Prefix>Set                                        (the two literal declarations)
#   K<Prefix>BlockGlsl   -- the declaration, every member `layout(offset = N)`; for the push constant the
#                           `BlockBytes` IS the `VkPushConstantRange::size`, and for the node table it is
#                           the fixed header (0: the runtime-sized array is the whole block)
#
# `Public/Water/IWater.h` includes the three headers (that is where the C++ mirror structs live) and pins
# every field with `offsetof` against the generated offset, so a reorder is a BUILD failure in every
# translation unit that includes it. After F2 the generated declarations are `BlockDeclaration` PARTS of an
# `FShaderProgramDesc` (`WaterDetail::KWaterSnippetParts` for the frame block, the per-stage part tables in
# `WaterShaders.h` for the push constant and the node table), each sitting at the index its
# `//@MAHO_UBO_BLOCK@` marker occupied, and `AssembleShaderProgram` splices them in list order. The marker
# COUNT of every stage is still pinned with a `static_assert` next to its part table.
#
# The directory is exported through `Water.Interfaces` for the same reason `maho_embed_shaders` exports its
# own: `IWater.h` is a PUBLIC header and it carries `KWaterBlockGlsl` in `WaterDetail::KWaterSnippetParts`, so
# a consumer that links only the header-only interface target has to resolve it out of its own `-I` list too.
maho_generate_ubo_layout(TARGET Water
	BLOCKS
		# The per-frame block (`FWaterGpuFrame`, 544 B) the public snippet declares at slot 0.
		Private/Shaders/Blocks/WaterFrame.block
		# The 16 B pass push constant both vertex stages read (ONE declaration, ONE layout).
		Private/Shaders/Blocks/WaterPassPush.block
		# The adaptive-cut node table (`FWaterQuadTreeNode`, 64 B per node): Set 0 slot 0, `binding 12`.
		Private/Shaders/Blocks/WaterQuadTreeNodeTable.block)

# ── M4-3: the declarative ShaderCatalog (`Water.Vertex` / `Water.QuadTreeVertex` / `Water.Fragment`) ───
#
# `Private/WaterShaderCatalog.cpp` describes the three optics programs to the build's program catalog, so
# that `AcquireProgram` (dev) and `MahoShaderCook --enumerate` (offline) can bake them WITHOUT any caller
# holding GLSL. The fragment stage is ONE program with FOUR `(WATER_SHORE_SDF, WATER_SKY_CUBE)` variants,
# enumerated from `KWaterFragmentVariantDomain` -- the same resolver the module assembles with.
#
# The translation unit is NOT part of this target: the declaration below attaches it to
# `ShaderProgramCompiler` (`TYPE Compiler`), which is the only module allowed to know what a program's
# assembly is. That is why the file can include `<ShaderCompiler/IShaderProgramRegistry.h>` and
# `WaterShaders.h` while `Water.dll`'s PE import table and `IWaterService`'s vtable stay byte-identical.
#
# `DEPS` are INTERFACE targets ONLY -- the macro refuses a real library, because a catalog needs include
# paths and inline code and nothing else. `Water.Interfaces` carries `<Water/IWater.h>` plus the
# `Render.Interfaces` / `RHI.Interfaces` / `Math` headers it propagates, and it exports the build-side
# directory of BOTH generators (`Shaders/*.glsl.h` from `maho_embed_shaders`,
# `GeneratedUboLayout/*.generated.h` from `maho_generate_ubo_layout`). `INCLUDE_DIRS Private` is what lets
# the catalog say `#include <WaterShaders.h>` instead of climbing out of the directory with `../../`.
maho_register_shader_catalog(
	OWNER Water
	LAYER Engine
	SOURCES Private/WaterShaderCatalog.cpp
	DEPS Water.Interfaces ShaderProgram.Interfaces
	INCLUDE_DIRS Private)
