# `VolumetricCloud.dll` -- the INDEPENDENT volumetric-cloud mechanism (M3-A):
#
#   1. **Native `Texture3D` cloud noise, baked by three GPU compute dispatches.** `BaseShapeNoise3D`
#      (64^3 `R8G8B8A8_UNorm`: `R` = Perlin-Worley, `G/B/A` = the 4 / 8 / 16 Worley FBM octaves),
#      `DetailErosionNoise3D` (32^3, the 8 / 16 / 32 erosion octaves) and `WeatherMap2D`
#      (256^2: coverage / rain absorption / cloud type). Every lattice coordinate is hashed AFTER
#      `mod(cell, period)`, so each asset is a true 3D / 2D torus and a `repeat` sampler tiles it forever
#      with ZERO seam -- one 64^3 volume covers a 6 km sky. The CPU mirror of every bake kernel lives in
#      `Private/VolumetricCloudMath.h`, which is what lets the demo compare GPU texels against a host
#      reference instead of merely checking that the dispatch did not crash.
#
#   2. **Beer-Powder + Wrenninge multiple scattering + a dual-lobe HG silver lining.** The Schneider curve
#      `2 exp(-d) (1 - exp(-2 d))` is exactly 0 at d == 0 and peaks at d == ln(3)/2, so a cloud rim glows
#      while a thick core turns to "sugar powder"; the three-octave sum
#      `sum a^n exp(-d b^n) HG(cos, g0 c^n, g1 c^n)` is strictly greater than single scattering (its n = 0
#      term IS single scattering), which is what removes the dead-black cloud base. The `CloudType` channel
#      drives a per-shape height envelope: a flat base, a rounded top, a towering anvil.
#
#   3. **4x4 Bayer temporal reconstruction with a clamped reprojection.** 1/16 of the pixels march per frame
#      (`rank == frameIndex % 16`), the other 15/16 re-project `PrevViewProj` into the previous
#      `R16G16B16A16_SFloat` history and are clamped to its own 3x3 neighbourhood, and
#      `bFullResolutionThisFrame` forces the whole frame to march for captures and deterministic
#      regressions. The march itself skips empty space at 1.6x per step and snaps back to the fine step on
#      the first hit.
#
#   4. **A ground `CloudShadowMap` (`256^2` `R8_UNorm`).** An independent compute pass integrates the same
#      density function along the sun ray from each ground texel and stores the transmittance, ready for a
#      terrain / water / foliage shader to sample as a drifting cloud shadow.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS VolumetricCloud.dll`):
#   INTERFACE_DEPS  Math            (`Public/VolumetricCloud/IVolumetricCloud.h` names `FVec2`/`FVec3`/`FMat4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList` in the GPU half: header-only,
#                                    so `RHI.dll` is reached at RUN time through `Maho::GetRHI()`, never at
#                                    link time)
#                   Render.Interfaces (`Public/VolumetricCloud/IVolumetricCloud.h` spells its public
#                                    `BuildVolumetricCloudGlsl` in `Render/ShaderProgramDesc.h` -- plan item
#                                    F2 -- exactly like `Atmosphere` / `PostProcess`; the Private sources
#                                    also use `IRenderService` as the GLSL -> SPIR-V bridge. Header-only on
#                                    BOTH counts, so this propagates include directories and never a link
#                                    edge: `Render.dll` is reached at RUN time through `Maho::GetRender()`,
#                                    never at link time.)
#   PRIVATE_DEPS    Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `Atmosphere` / `PostProcess` / `Terrain` / `Water` / `Foliage`
# / `VoxelSDF` / `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SurfaceCache` /
# `Projects/*` symbol and its sources include no such header. The ONLY external texture the mechanism
# consumes is the opaque scene's Reverse-Z depth, and it arrives as a bare `FRHITextureHandle` in
# `FCloudRenderDesc`. A consumer links only the header-only `VolumetricCloud.Interfaces` target and resolves
# `GetVolumetricCloud()` at run time, so the whole mechanism disappears from the process when this DLL is
# not installed.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory (`Plugins/CMakeLists.txt` runs
# the `WorldFX/` group in its step 5, after the whole `Rendering/` mechanism group), so naming their
# header-only `.Interfaces` targets here is a forward reference the configure order already satisfies.

# ── GLSL source separation (docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md, contract 1.1) ────────────
# The 11 shaders of this plugin are pure `.glsl` files under `Private/Shaders/` and
# `Public/VolumetricCloud/Shaders/`. The FILE STEM IS THE C++ VARIABLE NAME (`KTransmittanceBody.glsl` ->
# `inline constexpr const char* KTransmittanceBody`), and `maho_embed_shaders(TARGET VolumetricCloud)` below
# generates `Shaders/<VarName>.glsl.h` into the build tree at build time. The C++ side is unchanged
# apart from the `#include` PATH (the old short names became the variable names), and the declared
# TYPE stays the default `const char*` because the DIAGNOSTIC-ONLY oracles at the bottom of
# `VolumetricCloudShaders.h` / `IVolumetricCloud.h` still concatenate
# (`std::string("#version 450\n") + KX`) and call `std::strlen(KX)` -- `std::string_view` breaks both, and
# those oracles are the byte-level proof that the F2 desc path changed no shader text.
#
# Each shader's doc block (`@brief` + definition site + namespace) used to live inside its own
# `.glsl.h`; it lives HERE now, because the `.glsl` body is frozen byte-for-byte and most bodies must
# keep their exact first byte (a leading newline, or `#version 450` at offset 0).
#   KCloudBakeVolumeStageGlsl.glsl          `Cloud.BakeVolume`: one of the two `Texture3D` assets, `4 x 4
#                                           x 4` invocations per group.  (was
#                                           CloudBakeVolumeStage.glsl.h)
#   KCloudBakeWeatherStageGlsl.glsl         `Cloud.BakeWeather`: the `256^2` `WeatherMap2D` (`R`
#                                           coverage, `G` absorption, `B` cloud type).  (was
#                                           CloudBakeWeatherStage.glsl.h)
#   KCloudCompositeStageGlsl.glsl           `Cloud.Composite`: the history is resolved into the caller's
#                                           target with a soft shoulder.  (was
#                                           CloudCompositeStage.glsl.h)
#   KCloudDensityGlsl.glsl                  The density function BOTH the raymarch and the shadow
#                                           dispatch call.  (was CloudDensity.glsl.h)
#   KCloudFullscreenVertexGlsl.glsl         The fullscreen-triangle vertex stage both screen-space passes
#                                           share (no vertex buffer at all).  (was
#                                           CloudFullscreenVertex.glsl.h)
#   KCloudNoiseGlsl.glsl                    The shared periodic-noise preamble: hash, lattice wrap,
#                                           gradient, Perlin, Worley, value noise.  (was
#                                           CloudNoise.glsl.h)
#   KCloudRaymarchStageMainGlsl.glsl        the march: adaptive step, Wrenninge octaves, Beer-Powder,
#                                           3x3-clamped history reprojection  (was
#                                           CloudRaymarchStage.glsl.h, one of its two literals)
#   KCloudRaymarchStageSamplersGlsl.glsl    the five samplers, declared BEFORE the density function (GLSL
#                                           has no forward declarations)  (was CloudRaymarchStage.glsl.h,
#                                           one of its two literals)
#   KCloudShadowStageMainGlsl.glsl          the dispatch itself: shell interval + N sun samples of
#                                           `CloudDensityAt` + `exp(-opticalDepth)`  (was
#                                           CloudShadowStage.glsl.h, one of its two literals)
#   KCloudShadowStageSamplersGlsl.glsl      the three noise samplers, declared BEFORE the density
#                                           function (GLSL has no forward declarations)  (was
#                                           CloudShadowStage.glsl.h, one of its two literals)
#   KVolumetricCloudGlsl.glsl               The cloud model as GLSL, expression-for-expression identical
#                                           to the CPU helpers above.  (was VolumetricCloud.glsl.h)
maho_add_plugin(
	NAME VolumetricCloud
	TYPE Runtime
	HEADERS
		Public/VolumetricCloud/IVolumetricCloud.h
		Private/VolumetricCloudMath.h
		Private/VolumetricCloudShaders.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only.
		Private/Shaders/KCloudBakeVolumeStageGlsl.glsl
		Private/Shaders/KCloudBakeWeatherStageGlsl.glsl
		Private/Shaders/KCloudCompositeStageGlsl.glsl
		Private/Shaders/KCloudDensityGlsl.glsl
		Private/Shaders/KCloudFullscreenVertexGlsl.glsl
		Private/Shaders/KCloudNoiseGlsl.glsl
		Private/Shaders/KCloudRaymarchStageMainGlsl.glsl
		Private/Shaders/KCloudRaymarchStageSamplersGlsl.glsl
		Private/Shaders/KCloudShadowStageMainGlsl.glsl
		Private/Shaders/KCloudShadowStageSamplersGlsl.glsl
		Public/VolumetricCloud/Shaders/KVolumetricCloudGlsl.glsl
		# The declarative sources of the plugin's parameter blocks: the per-frame uniform block
		# (`CloudFrame`, std140, 400 B) and the three std430 push constant ranges of the bake /
		# weather / shadow dispatches. `maho_generate_ubo_layout` below turns each into
		# `GeneratedUboLayout/<Stem>.generated.h` (the C++ offsets AND the GLSL block, from ONE
		# std140 / std430 pass) at build time; `IVolumetricCloud.h` pins every field with `offsetof`,
		# and each `.glsl` keeps a `//@MAHO_UBO_BLOCK@` marker that the assemblers replace with the
		# generated declaration. HEADERS is IDE grouping only -- the generation is attached by the
		# `maho_generate_ubo_layout(...)` call at the bottom of this file.
		Public/VolumetricCloud/Shaders/Blocks/CloudFrame.block
		Private/Shaders/Blocks/CloudBakePush.block
		Private/Shaders/Blocks/CloudWeatherPush.block
		Private/Shaders/Blocks/CloudShadowPush.block
	SOURCES
		Private/VolumetricCloudModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		# The PUBLIC header spells its assembly entry point in `Render/ShaderProgramDesc.h` (F2):
		# `BuildVolumetricCloudGlsl` builds a `FShaderProgramDesc` and hands it to the renderer's ONE
		# assembler, and the Private stages walk `constexpr` descs of the same type. Header-only, so this
		# propagates an include directory and never a link edge -- see the note at the top of this file.
		Render.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the 11 kernels above. The generated headers are reached
# from this plugin's own `Public/` and `Private/` headers, so the function also exports the build-side
# include directory through `VolumetricCloud.Interfaces`: that is what lets a consuming target resolve
# `#include "Shaders/<VarName>.glsl.h"` out of its own `-I` list. `const char*` (the default) is
# REQUIRED here -- `std::strlen(KX)` does not accept a `std::string_view`.
maho_embed_shaders(TARGET VolumetricCloud)

# ── The parameter blocks: ONE declarative source each, generated at build time ─────────────────────
#
# The plugin used to declare its GPU parameter blocks SEVEN times by hand: the frame block inside the
# PUBLIC `KVolumetricCloudGlsl.glsl` (sixteen members, three of them matrices), the bake push inside
# `KCloudBakeVolumeStageGlsl.glsl`, the weather push inside `KCloudBakeWeatherStageGlsl.glsl` and the
# shadow push inside `KCloudShadowStageMainGlsl.glsl` -- plus every byte count written again as a literal
# (`400` / `16u` / `16u` / `32u`) and every push size measured a second and a third time with
# `sizeof(FCloudBakePush)` / `sizeof(BasePush)` / `sizeof(WeatherPush)` / `sizeof(Push)`. Nothing compared
# the copies. A shifted frame row marches the wrong shell; a push range that is 4 B too small silently
# truncates the field that follows it, and the noise bake only runs ONCE at scene load, so a broken bake
# is a permanently wrong cloud rather than a visible failure.
#
# Now each `.glsl` keeps the single line `//@MAHO_UBO_BLOCK@` at exactly the position its hand-written
# `layout(...)` declaration used to occupy, and `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake)
# emits, from ONE std140 / std430 pass per block, `GeneratedUboLayout/<Stem>.generated.h` in the build
# tree:
#
#   K<Prefix>BlockBytes / K<Prefix>Offset_<Field> / K<Prefix>Span_<Field>   (C++ side)
#   K<Prefix>Binding / K<Prefix>Set                                        (descriptor blocks only)
#   K<Prefix>BlockGlsl   -- the declaration, every member `layout(offset = N)`. For a `pushconstant`
#                           block `K<Prefix>BlockBytes` IS the `VkPushConstantRange::size`, so the range
#                           declaration, the `PushComputeConstants` call and the shader text read ONE
#                           number.
#
# Every cloud block bakes its own slot into its `.block` (`CloudFrame` spells `binding 0`; a push constant
# spells neither `set` nor `binding`), so a cloud `BlockDeclaration` part carries NO `GD_UBO_BINDING` token
# and the assembler emits no `#undef` / `#define` line for it -- the spliced bytes are exactly the generated
# text, which is what the pre-desc `SpliceUboBlocks` produced. (Atmosphere's blocks use the macro form and
# therefore the token form of the part; the assembler owns both shapes, each plugin picks one.)
#
# F2 (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md`): the marker position becomes a part INDEX once,
# at COMPILE time, through the shared primitives of `Render/ShaderProgramDesc.h` --
# `MakeMarkedProgramParts` for the `constexpr` stage descs of `Private/VolumetricCloudShaders.h`, and
# `AppendMarkedProgramParts` for the PUBLIC `BuildVolumetricCloudGlsl`, whose body belongs to the caller and
# therefore arrives at run time. No production path searches the text for the marker any more; the only
# remaining reader is the DIAGNOSTIC-ONLY `CloudDetail::SpliceUboBlocks` oracle the Sandbox reconciles with.
#
# `Public/VolumetricCloud/IVolumetricCloud.h` includes the generated headers (that is where the C++ mirror
# structs live) and pins every field with `offsetof` against the generated offset, so a reorder is a BUILD
# failure in every translation unit that includes it. The three push ranges stay EXACTLY what they were
# (16 B / 16 B / 32 B) and the frame block stays 400 B.
#
# The directory is exported through `VolumetricCloud.Interfaces` for the same reason `maho_embed_shaders`
# exports its own: `IVolumetricCloud.h` is a PUBLIC header and its `KVolumetricCloudSnippetParts` (plus
# `BuildVolumetricCloudGlsl`) carry `KCloudFrameBlockGlsl`, so a consumer that links only the header-only
# interface target has to resolve the generated headers out of its own `-I` list too.
maho_generate_ubo_layout(TARGET VolumetricCloud
	BLOCKS
		# The per-frame block (`FCloudGpuFrame`, 400 B) `uCloud` reads at slot 0.
		Public/VolumetricCloud/Shaders/Blocks/CloudFrame.block
		# The shared noise-bake push (`FCloudBakePush`, 16 B): base shape and detail, one range.
		Private/Shaders/Blocks/CloudBakePush.block
		# The weather-map bake push (`FCloudWeatherPush`, 16 B).
		Private/Shaders/Blocks/CloudWeatherPush.block
		# The ground shadow dispatch push (`FCloudShadowPush`, 32 B).
		Private/Shaders/Blocks/CloudShadowPush.block)
