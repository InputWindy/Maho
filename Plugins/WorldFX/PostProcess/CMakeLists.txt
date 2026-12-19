# `PostProcess.dll` -- the INDEPENDENT HDR post-processing mechanism (M1-B):
#
#   1. **5-level Jimenez 2014 energy-conserving Bloom.** `Prefilter` (half resolution) applies the
#      soft-knee threshold AND the KARIS AVERAGE (a 4-tap `1/(1+luma)` weighted average, which is what
#      stops a sub-pixel specular from becoming a flickering firefly); `Downsample` runs the 13-tap
#      dual filter (COD:AW) from mip 0 to mip 4 (1/32); `Upsample` runs the 9-tap tent filter back up,
#      accumulating each level onto the coarser one. No cheap single gaussian anywhere.
#   2. **GPU 64-bin log-luminance histogram auto exposure.** A shared-memory histogram compute pass
#      (one atomic per tile) + a percentile pass that rejects the darkest `LowPercent` and the
#      brightest `HighPercent` of the PIXELS, an eye-adaptation smoothing in log space
#      (`AdaptSpeedUp` / `AdaptSpeedDown`) and a persistent `ExposureBuffer` the tone mapper reads.
#      The whole loop is GPU-closed: no frame ever reads the exposure back. `bAutoExposure = false`
#      locks a manual EV100 for exact colour-regression asserts.
#   3. **Three industrial tone mappers + a fantasy grade.** `AgX` (the real inset/outset matrices and
#      a monotone degree-6 contrast polynomial), `ACESFitted` (Hill RRT+ODT) and `ReinhardExtended`,
#      then white balance, Lift/Gamma/Gain, saturation / contrast, a vignette, sRGB encoding with IGN
#      dithering, and the luma packed into alpha for FXAA.
#   4. **FXAA 3.11 Quality**: edge gradient + tangent-direction endpoint search + sub-pixel blend.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS PostProcess.dll`):
#   INTERFACE_DEPS  Math            (`Public/PostProcess/IPostProcess.h` names `FVec3` / `FVec4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                    header-only, so `RHI.dll` is reached at RUN time through
#                                    `Maho::GetRHI()`, never at link time)
#                   Render.Interfaces (`Public/PostProcess/IPostProcess.h` hands out a
#                                    `FShaderProgramDesc` -- the renderer's ONE shader assembler,
#                                    `Render/ShaderProgramDesc.h`, is header-only, so this adds an
#                                    include path and NOT a `.lib`)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderFeature` / `IRDGBuilder` / the GLSL -> SPIR-V bridge in
#                                      the Private sources only)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# NOTE on the `.Interfaces` promotion of `Render.Interfaces` (F2/B3, the same step
# `Plugins/VirtualShadowMap/CMakeLists.txt` took): `IPostProcess.h` is PUBLIC and the consumer assembler
# it exposes returns a desc, whose type lives in `Render/`. Every consumer of `PostProcess.Interfaces`
# (GPUDriven, RenderKit, MahoSandbox) therefore has to resolve `<Render/ShaderProgramDesc.h>` too, which
# is what an INTERFACE dependency propagates. The dependency DIRECTION is unchanged (a mechanism plugin
# above `Render`) and the red line this file is about -- zero cross-plugin `.lib` -- is untouched, because
# `Render.Interfaces` is headers only.
#
# Independence red line: this target names NO `Atmosphere` / `NanoMesh` / `GPUDriven` / `VirtualTexture`
# / `SpatialAccel` / `VoxelSDF` / `SurfaceCache` interface and its sources include no such header. A
# consumer links only the header-only `PostProcess.Interfaces` target and resolves `GetPostProcess()` at
# run time, so the whole mechanism disappears from the process (and every consumer falls back to its own
# path) when this DLL is not installed. The two WorldFX siblings never reference each other.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory (`Plugins/CMakeLists.txt` runs
# the `WorldFX/` group in its step 5, after the whole `Rendering/` mechanism group), so naming their
# header-only `.Interfaces` targets here is a forward reference the configure order already satisfies.

# ── GLSL source separation (docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md, contract 1.1) ────────────
# The 24 shaders of this plugin are pure `.glsl` files under `Private/Shaders/` and
# `Public/PostProcess/Shaders/` (18 pre-WAVE-2C + 6 WAVE 2C). The FILE STEM IS THE C++ VARIABLE NAME
# (`KTransmittanceBody.glsl` -> `inline constexpr const char* KTransmittanceBody`), and
# `maho_embed_shaders(TARGET PostProcess)` below generates `Shaders/<VarName>.glsl.h` into the build
# tree at build time. The C++ side is unchanged
# apart from the `#include` PATH (the old short names became the variable names), and the declared
# TYPE stays the default `const char*` because every part table here views one of these as a
# `std::string_view` and the legacy oracles still `std::char_traits<char>::length(KX)` them --
# declaring them `std::string_view` would need a different embed TYPE for the whole target.
#
# Each shader's doc block (`@brief` + definition site + namespace) used to live inside its own
# `.glsl.h`; it lives HERE now, because the `.glsl` body is frozen byte-for-byte and most bodies must
# keep their exact first byte (a leading newline, or `#version 450` at offset 0).
#   KBloomDownsampleBody.glsl               `PostProcess.BloomDownsample`: the Jimenez 13-tap dual
#                                           filter, one level per dispatch.  (was
#                                           BloomDownsampleBody.glsl.h)
#   KBloomPrefilterBody.glsl                `PostProcess.BloomPrefilter`: soft-knee threshold + the KARIS
#                                           AVERAGE, at half resolution.  (was BloomPrefilterBody.glsl.h)
#   KBloomUpsampleBody.glsl                 `PostProcess.BloomUpsample`: the 9-tap tent filter,
#                                           accumulated onto the finer downsample.  (was
#                                           BloomUpsampleBody.glsl.h)
#   KDownsample13Glsl.glsl                  The 13-tap dual-filter downsample (Jimenez, COD:AW) -- the
#                                           weights sum to exactly 1.  (was Downsample13.glsl.h)
#   KExposureAdaptBody.glsl                 `PostProcess.ExposureAdapt`: percentile rejection + eye
#                                           adaptation + histogram reset.  (was ExposureAdaptBody.glsl.h)
#   KFullscreenVertexBody.glsl              The fullscreen triangle (Vulkan NDC: x right, y down, `z =
#                                           0`).  (was FullscreenVertexBody.glsl.h)
#   KFxaaFragmentBody.glsl                  `PostProcess.FXAA`: the 3.11 Quality resolve over the graded
#                                           LDR image.  (was FxaaFragmentBody.glsl.h)
#   KHistogramBody.glsl                     `PostProcess.LumHistogram`: the 64-bin `log2` luminance
#                                           histogram, shared-memory reduced.  (was HistogramBody.glsl.h)
#   KLensComputeBody.glsl                   The `PostProcess.Lens` compute body: one pass that composes
#                                           the three lens kernels (W3.1).  (was LensComputeBody.glsl.h)
#   KTaaComputeBody.glsl                    `PostProcess.Taa`: the temporal resolve,
#                                           `R16G16B16A16_SFloat` history ping-pong.  (was
#                                           TaaComputeBody.glsl.h)
#   KTaaMathGlsl.glsl                       The binding-free TAA math: YCoCg and the 5-tap Catmull-Rom
#                                           history fetch.  (was TaaMath.glsl.h)
#   KToneMapFragmentBody.glsl               `PostProcess.ToneMap`: exposure + Bloom composite + grade +
#                                           sRGB, luma packed into alpha.  (was
#                                           ToneMapFragmentBody.glsl.h)
#   KTsrComputeBody.glsl                    The binding-free TSR math plus the uniform block and the
#                                           resolve's `main()`.  (was TsrComputeBody.glsl.h)
#   KUpsampleTentGlsl.glsl                  The 9-tap tent upsample (weights `4, 2, 2, 2, 2, 1, 1, 1, 1`
#                                           over 16).  (was UpsampleTent.glsl.h)
#   KPostProcessGlsl.glsl                   The composed resolve / FXAA functions + the ONE
#                                           `//@MAHO_UBO_BLOCK@` line that RECORDS where the generated
#                                           `PostProcessBlock` declaration sits (turned into a
#                                           `BlockDeclaration` part of `KPostProcessSnippetParts` at
#                                           COMPILE time -- nothing searches for it at assembly time).
#                                           (was PostProcess.glsl.h)
#   KPostProcessLensGlsl.glsl               Binding-free GLSL: the bilateral local exposure, the
#                                           motion-blur kernel and the DOF CoC (W3.1).  (was
#                                           PostProcessLens.glsl.h)
#   KPostProcessMathGlsl.glsl               Binding-free GLSL: the tone curves, the soft-knee Bloom
#                                           window, sRGB and the dither.  (was PostProcessMath.glsl.h)
#   KPostProcessTsrGlsl.glsl                Binding-free GLSL: TSR's reconstruction, shading rejection
#                                           and reprojection-field math (W3.1).  (was
#                                           PostProcessTsr.glsl.h)
maho_add_plugin(
	NAME PostProcess
	TYPE Runtime
	HEADERS
		Public/PostProcess/IPostProcess.h
		Private/PostProcessMath.h
		Private/PostProcessShaders.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only.
		Private/Shaders/KBloomDownsampleBody.glsl
		Private/Shaders/KBloomPrefilterBody.glsl
		Private/Shaders/KBloomUpsampleBody.glsl
		Private/Shaders/KDownsample13Glsl.glsl
		Private/Shaders/KExposureAdaptBody.glsl
		Private/Shaders/KFullscreenVertexBody.glsl
		Private/Shaders/KFxaaFragmentBody.glsl
		Private/Shaders/KHistogramBody.glsl
		Private/Shaders/KLensComputeBody.glsl
		Private/Shaders/KTaaComputeBody.glsl
		Private/Shaders/KTaaMathGlsl.glsl
		Private/Shaders/KToneMapFragmentBody.glsl
		Private/Shaders/KTsrComputeBody.glsl
		Private/Shaders/KUpsampleTentGlsl.glsl
		# WAVE 2C: physical Bloom, UE 5.6 histogram auto-exposure, ACES 32^3 LUT bake + LUT tone map.
		Private/Shaders/KBloomPrefilterPhysicalBody.glsl
		Private/Shaders/KBloomUpsamplePhysicalBody.glsl
		Private/Shaders/KHistogramUeBody.glsl
		Private/Shaders/KExposureAdaptUeBody.glsl
		Private/Shaders/KCombineLutBody.glsl
		Private/Shaders/KToneMapLutFragmentBody.glsl
		Public/PostProcess/Shaders/KPostProcessGlsl.glsl
		Public/PostProcess/Shaders/KPostProcessLensGlsl.glsl
		Public/PostProcess/Shaders/KPostProcessMathGlsl.glsl
		Public/PostProcess/Shaders/KPostProcessTsrGlsl.glsl
		# The declarative sources of the plugin's parameter blocks: four std140 uniform blocks
		# (`PostProcessBlock` / `TaaBlock` / `TsrBlock` / `LensBlock`), the histogram SSBO, the two
		# declarations of the 16 B exposure row (`ExposureBuffer` read-write at slot 13, and its
		# `readonly` sibling at slot 12 -- the adapt and tone-map passes fill DIFFERENT storage slots
		# with the same buffer) and the Bloom upsample push constant.
		# `maho_generate_ubo_layout` below turns each one into `GeneratedUboLayout/<Stem>.generated.h`
		# (the C++ offsets AND the GLSL block, from ONE std140 / std430 pass) at build time;
		# `PostProcess/IPostProcess.h` pins every field with `offsetof`, and each `.glsl` keeps a
		# `//@MAHO_UBO_BLOCK@` line recording where its declaration sits -- `PostProcessDetail::MarkedParts`
		# turns that run into `BlockDeclaration` PARTS once, at compile time (F2/B3).
		# HEADERS is IDE grouping only -- the generation is attached by the
		# `maho_generate_ubo_layout(...)` call at the bottom of this file.
		Private/Shaders/Blocks/PostProcessBlock.block
		Private/Shaders/Blocks/TaaBlock.block
		Private/Shaders/Blocks/TsrBlock.block
		Private/Shaders/Blocks/LensBlock.block
		Private/Shaders/Blocks/UpsamplePush.block
		Private/Shaders/Blocks/HistogramBuffer.block
		Private/Shaders/Blocks/ExposureBuffer.block
		Private/Shaders/Blocks/ExposureReadBuffer.block
		# WAVE 2C: three NEW blocks (the eight above stay byte-identical).
		Private/Shaders/Blocks/BloomAdvancedBlock.block
		Private/Shaders/Blocks/ExposureAdvancedBlock.block
		Private/Shaders/Blocks/ColorGradingBlock.block
	SOURCES
		Private/PostProcessModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		# The consumer assembler hands out a `FShaderProgramDesc` (F2/B3), so this PUBLIC header needs
		# `Render/ShaderProgramDesc.h` -- header-only, hence no `.lib` and no dependency inversion.
		Render.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the 24 kernels above. The generated headers are reached
# from this plugin's own `Public/` and `Private/` headers, so the function also exports the build-side
# include directory through `PostProcess.Interfaces`: that is what lets a consuming target resolve
# `#include "Shaders/<VarName>.glsl.h"` out of its own `-I` list. `const char*` (the default) is
# REQUIRED here -- `std::strlen(KX)` does not accept a `std::string_view`.
maho_embed_shaders(TARGET PostProcess)

# ── The parameter blocks: ONE declarative source each, generated at build time ─────────────────────
#
# The plugin used to declare its GPU parameter blocks NINE times by hand: the post-process block inside
# the PUBLIC `KPostProcessGlsl.glsl`, the TAA and TSR blocks inside their compute bodies, the lens block
# inside `KLensComputeBody.glsl`, the histogram block TWICE (histogram + adapt), the exposure block
# TWICE (adapt at slot 13, tone map `readonly` at slot 12) and the Bloom upsample push inside
# `KBloomUpsampleBody.glsl` -- plus every byte count written again as a literal
# (`224` / `176` / `224` / `160` / `sizeof(float)` / `16`) and every binding spelled a third time in the
# C++ bind calls. Nothing compared the copies, so a row inserted in one of them shifted the others
# silently: the post-process block is read by EVERY stage of the chain, so that is a scrambled image with
# no diagnostic pointing at it.
#
# Now each `.glsl` keeps the single line `//@MAHO_UBO_BLOCK@` at exactly the position its hand-written
# `layout(...)` declaration used to occupy -- that line is the RECORDED POSITION of the declaration, and
# `PostProcessDetail::MarkedParts` (`Public/PostProcess/IPostProcess.h`) converts the run into
# `BlockDeclaration` PARTS once, at COMPILE time, so no assembled text is searched (F2/B3).
# `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake)
# emits, from ONE std140 / std430 pass per block, `GeneratedUboLayout/<Stem>.generated.h` in the build
# tree:
#
#   K<Prefix>BlockBytes / K<Prefix>Offset_<Field> / K<Prefix>Span_<Field>   (C++ side)
#   K<Prefix>Binding / K<Prefix>Set                                        (literal slots only)
#   K<Prefix>BlockGlsl   -- the declaration, every member `layout(offset = N)`, with the LITERAL
#                           `binding = N` the shader used to spell by hand (no number is typed twice:
#                           `K<Prefix>Binding` IS that number on the C++ side)
#
# `Public/PostProcess/IPostProcess.h` includes the generated headers (that is where the C++ mirror structs
# live) and pins every field with `offsetof` against the generated offset, so a reorder is a BUILD failure
# in every translation unit that includes it. The four uniform slots stay EXACTLY what they were
# (`PostProcessBlock` 0, `TaaBlock` 0 in its own pipeline, `TsrBlock` 0 in its own, `LensBlock` 1), the
# storage band stays `12` / `13`, and the upsample push stays 4 B.
#
# The directory is exported through `PostProcess.Interfaces` for the same reason `maho_embed_shaders`
# exports its own: `IPostProcess.h` is a PUBLIC header and it owns the `PostProcessBlock`
# `BlockDeclaration` part (`KPostProcessSnippetParts` -> `KPostProcessBlockGlsl`), so a consumer that links
# only the header-only interface target has to resolve the generated headers out of its own `-I` list too.
maho_generate_ubo_layout(TARGET PostProcess
	BLOCKS
		# The per-frame block (`FPostProcessGpuParams`, 224 B) `uPost` reads at slot 0.
		Private/Shaders/Blocks/PostProcessBlock.block
		# The TAA resolve's own block (`FTaaGpuParams`, 176 B) at slot 0 of ITS pipeline.
		Private/Shaders/Blocks/TaaBlock.block
		# The TSR resolve's own block (`FTsrGpuParams`, 224 B) at slot 0 of ITS pipeline.
		Private/Shaders/Blocks/TsrBlock.block
		# The lens composition's block (`FPostProcessLensBlock`, 160 B) at slot 1.
		Private/Shaders/Blocks/LensBlock.block
		# The Bloom upsample push constant (4 B): `K...BlockBytes` IS the push range size.
		Private/Shaders/Blocks/UpsamplePush.block
		# The 64-bin histogram SSBO at slot 12 (declared by BOTH the histogram and the adapt kernel).
		Private/Shaders/Blocks/HistogramBuffer.block
		# The 16 B exposure row: read-write at slot 13 (adapt) and `readonly` at slot 12 (tone map).
		Private/Shaders/Blocks/ExposureBuffer.block
		Private/Shaders/Blocks/ExposureReadBuffer.block
		# WAVE 2C: the physical-Bloom controls (binding 1), the exact histogram controls (binding 1) and
		# the ACES LUT bake inputs (binding 0, no `uPost` in that pipeline).
		Private/Shaders/Blocks/BloomAdvancedBlock.block
		Private/Shaders/Blocks/ExposureAdvancedBlock.block
		Private/Shaders/Blocks/ColorGradingBlock.block)
