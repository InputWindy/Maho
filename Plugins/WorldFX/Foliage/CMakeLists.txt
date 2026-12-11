# `Foliage.dll` -- the INDEPENDENT GPU grass-sea mechanism (M2-C):
#
#   1. **GPU compute generation, zero CPU blade storage.** `Foliage.Generate` lays multi-layer density
#      grids around the camera, jitters every cell with a deterministic float-only hash, samples the
#      caller's `R32_SFloat` height map (steep slope => no grass), samples the caller's density / ecology
#      mask, sphere-tests the six frustum planes, applies a distance fade-out and `atomicAdd`s the
#      survivors into a 32 B `FFoliageBladeGpu` compact list while bumping the indirect command's
#      `instanceCount`. The whole sea is then ONE `DrawIndexedIndirect`. The Vulkan 1.3 Core baseline
#      always exposes that path, so GPU Compute is the ONLY generator: there is no CPU-emitted draw path.
#
#   2. **Multi-frequency rolling wind + a 128x128 `R16G16_SFloat` interaction field.**
#      The wind is a travelling gust wave plus a flutter octave plus a lateral sway, and the vertex stage
#      applies it as `bend * (h * h)` so a blade root is pinned to the ground to the last bit while the
#      tip arcs. `Foliage.Interaction` decays the previous field by `exp(-dt * RecoverySpeed)`, adds up to
#      32 `FFoliageInteractor` radial pushes, clamps the magnitude, re-projects the field when the camera
#      moves a whole texel (so it "scrolls with the world" instead of crawling) and resets the indirect
#      arguments -- the frame's first dispatch, so the reset can never race the atomic append.
#
#   3. **Ground-colour seam + back-lit translucency.** The vertex stage samples an OPTIONAL external
#      ground-colour texture (`<0.4>`, typically a terrain colour map or the RVT physical atlas) and
#      blends the blade root into it, so grass never reads as a sticker standing on the soil; the pixel
#      stage adds `pow(max(dot(-ViewDir, SunDir), 0), 4)` translucency, so a low sun behind the meadow
#      makes it glow.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Foliage.dll`):
#   INTERFACE_DEPS  Math            (`Public/Foliage/IFoliage.h` names `FVec2` / `FVec3` / `FMat4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList`: header-only, so `RHI.dll` is
#                                    reached at RUN time through `Maho::GetRHI()`, never at link time)
#                   Render.Interfaces
#                                   (F2: the PUBLIC `Public/Foliage/IFoliage.h` now spells its program
#                                    assembly -- `FShaderProgramDesc` / `AssembleShaderProgram` / the
#                                    `Preamble`-`SourceText`-`BlockDeclaration` parts -- in
#                                    `Render/ShaderProgramDesc.h`, so the header needs that include path
#                                    in EVERY translation unit that includes it, not only in this
#                                    plugin's Private sources. Header-only, depends on `Core` only, so
#                                    naming the Interfaces target here is an INCLUDE path and never a
#                                    link edge; `maho_add_plugin` PRIVATE-links the same list to the
#                                    plugin target as well, so the Private `IRenderService` bridge
#                                    (`CompileGlslStageToSpirv`) keeps resolving from the same
#                                    header-only target. No `.lib` either way -- exactly the shape
#                                    `Atmosphere/CMakeLists.txt` and `PostProcess/CMakeLists.txt` use.)
#   PRIVATE_DEPS    Log.Interfaces    (the log macros resolve through the service registry)
#                   Material.Interfaces
#                                     (Stage 3A: the anonymous `Maho::GetMaterialService()` probe, the
#                                      `EVertexFactoryType::FoliageInstanced` PSO query, the unified
#                                      `MaterialParamSSBO` and the generated `FMaterialFrameConstants` /
#                                      material push-constant ABI in the Private sources only.
#                                      HEADER-ONLY: `Material.dll` is reached through the service registry
#                                      at RUN time, is NEVER linked, and a process without it keeps the
#                                      native scatter + wind draw byte for byte)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `Terrain` / `Water` / `Atmosphere` / `PostProcess` /
# `NanoMesh` / `GPUDriven` / `VirtualTexture` / `VoxelSDF` / `SurfaceCache` / `Projects/*` symbol and
# includes no such header. EVERY external texture it consumes -- the height map, the density / ecology
# mask and the optional ground colour -- arrives as a plain `FRHITextureHandle` in `FFoliageDrawDesc`.
# A consumer links only the header-only `Foliage.Interfaces` target and resolves `GetFoliage()` at run
# time, so the whole mechanism disappears from the process when this DLL is not installed.
#
# `Math` / `RHI` / `Render` are configured BEFORE the `WorldFX/` group, so naming their header-only
# `.Interfaces` targets here is a forward reference the configure order already satisfies.

# ── GLSL source separation (docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md, contract 1.1) ────────────
# The 6 shaders of this plugin are pure `.glsl` files under `Private/Shaders/` and
# `Public/Foliage/Shaders/`. The FILE STEM IS THE C++ VARIABLE NAME (`KTransmittanceBody.glsl` ->
# `inline constexpr const char* KTransmittanceBody`), and `maho_embed_shaders(TARGET Foliage)` below
# generates `Shaders/<VarName>.glsl.h` into the build tree at build time. The C++ side is unchanged
# apart from the `#include` PATH (the old short names became the variable names), and the declared
# TYPE stays the default `const char*` because every assembler here concatenates
# (`std::string("#version 450\n") + KX`) and/or calls `std::strlen(KX)` -- `std::string_view` breaks both.
#
# Each shader's doc block (`@brief` + definition site + namespace) used to live inside its own
# `.glsl.h`; it lives HERE now, because the `.glsl` body is frozen byte-for-byte and most bodies must
# keep their exact first byte (a leading newline, or `#version 450` at offset 0).
#   KFoliageFragmentStageGlsl.glsl          The blade pixel stage: two-sided diffuse, the root -> tip
#                                           ramp and the back-lit translucency.  (was
#                                           FoliageFragmentStage.glsl.h)
#   KFoliageGenerateStageGlsl.glsl          `Foliage.Generate`: one invocation per density cell,
#                                           `atomicAdd` into the compact blade list.  (was
#                                           FoliageGenerateStage.glsl.h)
#   KFoliageInteractionStageGlsl.glsl       `Foliage.Interaction`: the elastic bend field, its
#                                           whole-texel re-projection and the arg reset.  (was
#                                           FoliageInteractionStage.glsl.h)
#   KFoliageVertexStageGlsl.glsl            The blade vertex stage: the static strip, the packed record,
#                                           the wind, the field and the seam.  (was
#                                           FoliageVertexStage.glsl.h)
#   KFoliageGlsl.glsl                       The meadow model as GLSL, expression-for-expression identical
#                                           to the CPU helpers above.  (was Foliage.glsl.h)
#   KFoliageLodPivotWindGlsl.glsl           The per-instance LOD ladder, the octahedral impostor atlas
#                                           addressing and the two-level PivotPainter wind, as GLSL.
#                                           (was FoliageLodPivotWind.glsl.h)
maho_add_plugin(
	NAME Foliage
	TYPE Runtime
	HEADERS
		Public/Foliage/IFoliage.h
		Private/FoliageMath.h
		Private/FoliageShaders.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only.
		Private/Shaders/KFoliageFragmentStageGlsl.glsl
		Private/Shaders/KFoliageGenerateStageGlsl.glsl
		Private/Shaders/KFoliageInteractionStageGlsl.glsl
		Private/Shaders/KFoliageVertexStageGlsl.glsl
		Public/Foliage/Shaders/KFoliageGlsl.glsl
		Public/Foliage/Shaders/KFoliageLodPivotWindGlsl.glsl
		# The declarative sources of the plugin's SIX parameter blocks -- SEVEN files, because the compact
		# blade list needs one declaration per ACCESS QUALIFIER (read-write for `Foliage.Generate`, which
		# appends into it; `readonly` for the blade vertex stages, which only read it -- see the note at
		# the `maho_generate_ubo_layout` call). `maho_generate_ubo_layout` below turns each one into
		# `GeneratedUboLayout/<Name>.generated.h` (the C++ offsets AND the GLSL declaration, from ONE
		# std140 / std430 pass) at build time; `IFoliage.h` pins every field with `offsetof`, and each
		# `.glsl` keeps a `//@MAHO_UBO_BLOCK@` marker that `BuildFoliageGlsl` replaces with the generated
		# text. HEADERS is IDE grouping only -- the generation is attached by the
		# `maho_generate_ubo_layout(...)` call at the bottom of this file.
		Private/Shaders/Blocks/FoliageFrame.block
		Private/Shaders/Blocks/FoliageBlades.block
		Private/Shaders/Blocks/FoliageBladesReadOnly.block
		Private/Shaders/Blocks/FoliageArgs.block
		Private/Shaders/Blocks/FoliageGeneratePush.block
		Private/Shaders/Blocks/FoliageInteractionPush.block
		Private/Shaders/Blocks/FoliageBladePush.block
	SOURCES
		Private/FoliageModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		# The PUBLIC header spells its program assembly in `Render/ShaderProgramDesc.h` (F2), and the
		# Private sources use `IRenderService` as the GLSL -> SPIR-V bridge. Header-only on both counts,
		# so this propagates an include directory and never a link edge -- see the note at the top.
		Render.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
		Material.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the 6 kernels above. The generated headers are reached
# from this plugin's own `Public/` and `Private/` headers, so the function also exports the build-side
# include directory through `Foliage.Interfaces`: that is what lets a consuming target resolve
# `#include "Shaders/<VarName>.glsl.h"` out of its own `-I` list. `const char*` (the default) is
# REQUIRED here -- `std::strlen(KX)` does not accept a `std::string_view`.
maho_embed_shaders(TARGET Foliage)

# ── The six parameter blocks: ONE declarative source each, generated at build time ───────────────
#
# SIX blocks, SEVEN `.block` files: the compact blade list is the ONE block this plugin declares twice,
# because GLSL's access qualifier (`buffer` vs `readonly buffer`) is part of the declaration and the two
# consumers need opposite ones -- `Foliage.Generate` appends into the list, the blade vertex stage only
# reads it (and a writable SSBO is illegal in a vertex stage). Same set, same binding, same byte count;
# `FoliageShaders.h` pins the three equalities.
#
# The plugin used to declare its blocks by hand in ELEVEN places -- the frame block inside the PUBLIC
# `KFoliageGlsl.glsl`, the blade list in two stages, the indirect arguments in two stages at two
# different bindings, the three push constants, plus the written-in `1408` / `80` / `64` / `32` byte
# counts in `IFoliage.h` and `FoliageModule.cpp`. Nothing compared them, so a field inserted in one copy
# shifted the copies that nothing watched.
#
# Now `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) emits, from ONE layout pass per block,
# `GeneratedUboLayout/<Name>.generated.h` in the build tree:
#
#   K<Prefix>BlockBytes / K<Prefix>Offset_<Field> / K<Prefix>Span_<Field>   (C++ side)
#   K<Prefix>Binding / K<Prefix>Set                                        (where the binding is a literal)
#   K<Prefix>BlockGlsl   -- the declaration, every member `layout(offset = N)`; for a push constant the
#                           `BlockBytes` IS the `VkPushConstantRange::size`
#
# `Public/Foliage/IFoliage.h` includes the SIX headers whose C++ mirror structs it owns (that is where the
# CPU-side offsets are pinned) and pins every field with `offsetof` against the generated offset, so a
# reorder is a BUILD failure in every translation unit that includes it. The SEVENTH header -- the
# read-only view of the blade list -- is included by `Private/FoliageShaders.h`, the only place that
# splices it, next to the `static_assert`s that keep the two views on one slot.
# `BuildFoliageGlsl` splices each stage's generated text at its `//@MAHO_UBO_BLOCK@` markers;
# `FoliageShaders.h` pins every stage's marker COUNT with a `static_assert`.
#
# `FoliageArgs` is the ONE block declared by two kernels at two different Set 0 storage slots, so its
# `.block` spells the `binding` as the macro `FOLIAGE_ARGS_BINDING` and the assembler defines it from the
# slot each pass uses (`FoliageShaders::KFoliageGenerateArgsSlot` / `KFoliageInteractionArgsSlot`) plus
# the RHI's `KStorageBufferBindingBase`. No binding number is written by hand in either half.
#
# The directory is exported through `Foliage.Interfaces` for the same reason `maho_embed_shaders` exports
# its own: `IFoliage.h` is a PUBLIC header and it splices `KFoliageBlockGlsl` from `BuildFoliageGlsl`, so a
# consumer that links only the header-only interface target has to resolve it out of its own `-I` list
# too.
maho_generate_ubo_layout(TARGET Foliage
	BLOCKS
		# The per-frame block (`FFoliageGpuFrame`, 1408 B) the public snippet declares at slot 0.
		Private/Shaders/Blocks/FoliageFrame.block
		# The compact blade list (`KFoliageBladeGpuBytes * capacity`): Set 0 storage slot 0, `binding 12`.
		Private/Shaders/Blocks/FoliageBlades.block
		# The SAME buffer, declared `readonly`: the blade VERTEX stages splice this one. A writable storage
		# block is illegal in a vertex stage unless `vertexPipelineStoresAndAtomics` is enabled
		# (`VUID-RuntimeSpirv-NonWritable-06341`), and this engine deliberately does not enable it -- the
		# vertex stage only reads `uBlades[]`, so the declaration says so. `Foliage.Generate` keeps the
		# read-write twin above (it appends through `atomicAdd`), and `Private/FoliageShaders.h` pins the
		# two views' set / binding / byte count against each other, so only the qualifier can differ.
		Private/Shaders/Blocks/FoliageBladesReadOnly.block
		# The indirect arguments (20 B = one `VkDrawIndexedIndirectCommand`): two passes, two slots.
		Private/Shaders/Blocks/FoliageArgs.block
		# The 80 B generate push constant (five std430 rows).
		Private/Shaders/Blocks/FoliageGeneratePush.block
		# The 64 B interaction push constant (four std430 rows).
		Private/Shaders/Blocks/FoliageInteractionPush.block
		# The 32 B blade-draw push constant (the two ambient inputs).
		Private/Shaders/Blocks/FoliageBladePush.block)

# ── M4-3: the declarative ShaderCatalog (`Foliage.Generate` / `.Interaction` / `.BladeVertex` /
#    `.BladePixel`) ─────────────────────────────────────────────────────────────────────────────────
#
# `Private/FoliageShaderCatalog.cpp` describes the four meadow programs to the build's program catalog, so
# that `AcquireProgram` (dev) and `MahoShaderCook --enumerate` (offline) can bake them WITHOUT any caller
# holding GLSL. The blade vertex stage is ONE program with TWO `FOLIAGE_GROUND_COLOR` variants, enumerated
# from `KFoliageVertexVariantDomain` -- the same resolver the module assembles with.
#
# The translation unit is NOT part of this target: the declaration below attaches it to
# `ShaderProgramCompiler` (`TYPE Compiler`), which is the only module allowed to know what a program's
# assembly is. That is why the file can include `<ShaderCompiler/IShaderProgramRegistry.h>` and
# `FoliageShaders.h` while `Foliage.dll`'s PE import table and `IFoliageService`'s vtable stay byte-identical.
#
# `DEPS` are INTERFACE targets ONLY -- the macro refuses a real library. `Foliage.Interfaces` carries
# `<Foliage/IFoliage.h>` plus the `Render.Interfaces` / `RHI.Interfaces` / `Math` headers it propagates, and
# it exports the build-side directory of BOTH generators (`Shaders/*.glsl.h` from `maho_embed_shaders`,
# `GeneratedUboLayout/*.generated.h` from `maho_generate_ubo_layout`). `INCLUDE_DIRS Private` is what lets
# the catalog say `#include <FoliageShaders.h>` instead of climbing out of the directory with `../../`.
maho_register_shader_catalog(
	OWNER Foliage
	LAYER Engine
	SOURCES Private/FoliageShaderCatalog.cpp
	DEPS Foliage.Interfaces ShaderProgram.Interfaces
	INCLUDE_DIRS Private)
