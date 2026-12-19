# `Atmosphere.dll` -- the INDEPENDENT physical-atmosphere / height-fog / froxel-volume-fog / CSM
# mechanism (M1-A):
#
#   1. **Bruneton / Hillaire multiple-scattering sky.** Three GPU `R16G16B16A16_SFloat` LUTs --
#      `TransmittanceLUT` (256x64), `MultiScatteringLUT` (32x32, 64-direction Fibonacci sphere) and
#      `SkyViewLUT` (192x108, non-linear horizon-dense mapping) -- integrated from Rayleigh + Mie +
#      OZONE absorption. No gradient approximation anywhere: the sky is a real radiative-transfer
#      precompute.
#   2. **Analytic exponential height fog** (exact ray integral with the `|k*dy| < 1e-4` Taylor branch
#      that keeps a horizontal ray from becoming 0/0) and a native `Texture3D` **80x45x64 Froxel**
#      volume fog (`FroxelScatterExtinction` + `FroxelIntegrated`, exponential depth slices,
#      Henyey-Greenstein phase, CSM-shadowed god rays, Beer-Lambert forward integration).
#   3. **4-cascade PSSM sun CSM** with log-linear splits, light-space TEXEL SNAPPING and the
#      `WorldTexelSize` a normal-offset bias needs -- plus the standard GLSL snippet `KAtmosphereGlsl`
#      (cascade select + transition blend + 9-tap Poisson PCF + height fog + froxel sampling).
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Atmosphere.dll`):
#   INTERFACE_DEPS  Math            (`Public/Atmosphere/IAtmosphere.h` names `FVec3` / `FMat4`)
#                   RHI.Interfaces  (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                    header-only, so `RHI.dll` is reached at RUN time through
#                                    `Maho::GetRHI()`, never at link time)
#                   Render.Interfaces (`Public/Atmosphere/IAtmosphere.h` spells `BuildAtmosphereGlsl`
#                                    in `FShaderProgramDesc` / `AssembleShaderProgram` --
#                                    `Render/ShaderProgramDesc.h`, the renderer's ONE shader assembler.
#                                    Header-only, depends on `Core` only, so naming the Interfaces
#                                    target here is an INCLUDE path, never a link edge: the assembled
#                                    GLSL still reaches SPIR-V at run time through `IRenderService`
#                                    resolved in the Private sources. The dependency DIRECTION is
#                                    unchanged -- a mechanism plugin above `Render` -- exactly like
#                                    `VirtualShadowMap`'s public `VsmShaders.h`.)
#   PRIVATE_DEPS    Log.Interfaces    (the log macros resolve through the service registry)
#                   -- `Render.Interfaces` is named under INTERFACE_DEPS (the PUBLIC header needs it for
#                      `FShaderProgramDesc`), and `maho_add_plugin` PRIVATE-links that list to the plugin
#                      target as well, so the Private `/ IRenderFeature / IRDGBuilder / GLSL -> SPIR-V`
#                      usage resolves from the same header-only target. No `.lib` either way.
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `PostProcess` / `NanoMesh` / `GPUDriven` / `VirtualTexture`
# / `SpatialAccel` / `VoxelSDF` / `SurfaceCache` interface and its sources include no such header. A
# consumer links only the header-only `Atmosphere.Interfaces` target and resolves `GetAtmosphere()` at
# run time, so the whole mechanism disappears from the process (and every consumer falls back to its own
# sky / fog path) when this DLL is not installed.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory (`Plugins/CMakeLists.txt` runs
# the `WorldFX/` group in its step 5, after the whole `Rendering/` mechanism group), so naming their
# header-only `.Interfaces` targets here is a forward reference the configure order already satisfies.

# ── GLSL source separation (docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md, contract 1.1) ────────────
# The 14 shaders of this plugin are pure `.glsl` files under `Private/Shaders/` and
# `Public/Atmosphere/Shaders/`. The FILE STEM IS THE C++ VARIABLE NAME (`KTransmittanceBody.glsl` ->
# `inline constexpr const char* KTransmittanceBody`), and `maho_embed_shaders(TARGET Atmosphere)` below
# generates `Shaders/<VarName>.glsl.h` into the build tree at build time. The C++ side is unchanged
# apart from the `#include` PATH (the old short names became the variable names), and the declared
# TYPE stays the default `const char*`: the F2 part tables read the literals as `std::string_view`, but
# the DIAGNOSTIC-ONLY oracles still concatenate (`std::string("#version 450\n") + KX`) and call
# `std::strlen(KX)`, and `std::string_view` breaks both.
#
# Each shader's doc block (`@brief` + definition site + namespace) used to live inside its own
# `.glsl.h`; it lives HERE now, because the `.glsl` body is frozen byte-for-byte and most bodies must
# keep their exact first byte (a leading newline, or `#version 450` at offset 0).
#   KApplyFogFragmentBody.glsl              The `Atmosphere.ApplyFog` fragment stage: the Reverse-Z depth
#                                           read + the fog composite.  (was ApplyFogFragmentBody.glsl.h)
#   KFroxelIntegrateBody.glsl               The Froxel `integrate` pass: one invocation per `(x, y)`
#                                           column, sweeping all depth slices.  (was
#                                           FroxelIntegrateBody.glsl.h)
#   KFroxelScatterBody.glsl                 The Froxel `scatter` pass: one invocation per voxel.  (was
#                                           FroxelScatterBody.glsl.h)
#   KFroxelSpatialBody.glsl                 The 3x3x1 SPATIAL filter: the pass that removes the slice
#                                           banding before the integration.  (was
#                                           FroxelSpatialBody.glsl.h)
#   KFroxelTemporalBody.glsl                The Froxel TEMPORAL resolve: reproject last frame's resolved
#                                           volume and blend it in.  (was FroxelTemporalBody.glsl.h)
#   KMultiScatteringBody.glsl               `MultiScatteringLUT` (32x32): Hillaire's isotropic
#                                           multiple-scattering estimate.  (was
#                                           MultiScatteringBody.glsl.h)
#   KSkyPassFragmentBody.glsl               The `Atmosphere.SkyPass` fragment stage: the `SkyViewLUT`
#                                           fetch for this pixel's view ray.  (was
#                                           SkyPassFragmentBody.glsl.h)
#   KSkyPassVertexBody.glsl                 The `Atmosphere.SkyPass` vertex stage: a fullscreen triangle
#                                           at `z = 0.0`.  (was SkyPassVertexBody.glsl.h)
#   KSkyViewBody.glsl                       `SkyViewLUT` (192x108): the view-dependent sky radiance a
#                                           screen pass samples.  (was SkyViewBody.glsl.h)
#   KTransmittanceBody.glsl                 `TransmittanceLUT` (256x64): `T(r, mu)` through Rayleigh +
#                                           Mie + ozone, 32 exact steps.  (was TransmittanceBody.glsl.h)
#   KAtmosphereGlsl.glsl                    The frame uniform block + the cascade / PCF / fog / Froxel
#                                           SAMPLING helpers.  (was Atmosphere.glsl.h)
#   KAtmosphereLocalLightGlsl.glsl          Binding-free GLSL for the Wave 2B.2 LOCAL LIGHT injection
#                                           (point / spot lights in the fog).  (was
#                                           AtmosphereLocalLight.glsl.h)
#   KAtmosphereLutGlsl.glsl                 Binding-free GLSL: constants, LUT mappings, phase functions
#                                           and the analytic fog.  (was AtmosphereLut.glsl.h)
maho_add_plugin(
	NAME Atmosphere
	TYPE Runtime
	HEADERS
		Public/Atmosphere/IAtmosphere.h
		Private/AtmosphereMath.h
		Private/AtmosphereShaders.h
		Private/AtmosphereIbl.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only.
		Private/Shaders/KApplyFogFragmentBody.glsl
		Private/Shaders/KAerialPerspectiveBody.glsl
		Private/Shaders/KAtmosphereIblCaptureBody.glsl
		Private/Shaders/KAtmosphereIblDiffuseShBody.glsl
		Private/Shaders/KAtmosphereIblDownsampleBody.glsl
		Private/Shaders/KAtmosphereIblPrefilterBody.glsl
		Private/Shaders/KFroxelIntegrateBody.glsl
		Private/Shaders/KFroxelScatterBody.glsl
		Private/Shaders/KFroxelSpatialBody.glsl
		Private/Shaders/KFroxelTemporalBody.glsl
		Private/Shaders/KMultiScatteringBody.glsl
		Private/Shaders/KSkyPassFragmentBody.glsl
		Private/Shaders/KSkyPassVertexBody.glsl
		Private/Shaders/KSkyViewBody.glsl
		Private/Shaders/KTransmittanceBody.glsl
		Public/Atmosphere/Shaders/KAtmosphereGlsl.glsl
		Public/Atmosphere/Shaders/KAtmosphereLocalLightGlsl.glsl
		Public/Atmosphere/Shaders/KAtmosphereLutGlsl.glsl
		# The declarative std140 sources of the plugin's three uniform blocks. `maho_generate_ubo_layout`
		# below turns each one into `GeneratedUboLayout/<Name>.generated.h` (the C++ offsets AND the
		# GLSL block, from ONE std140 pass) at build time; `IAtmosphere.h` pins every field with
		# `offsetof`, and each `.glsl` keeps a `//@MAHO_UBO_BLOCK@` marker at the position its
		# hand-written declaration occupied -- the marker names the PART INDEX the generated declaration
		# belongs at, and the assembly paths enter it as a `BlockDeclaration` part (F2), never through a
		# run-time text search. HEADERS is IDE grouping only -- the generation is attached by
		# the `maho_generate_ubo_layout(...)` call at the bottom of this file.
		Private/Shaders/Blocks/AtmosphereFrame.block
		Private/Shaders/Blocks/AtmosphereIbl.block
		Private/Shaders/Blocks/AtmosphereLut.block
		Private/Shaders/Blocks/AtmosphereVolume.block
	SOURCES
		Private/AtmosphereModule.cpp
		Private/AtmosphereIbl.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		# The PUBLIC header spells its program descs in `Render/ShaderProgramDesc.h` (F2), and the
		# Private sources use `IRenderFeature` / `IRDGBuilder` / the GLSL -> SPIR-V bridge. Header-only
		# on both counts, so this propagates an include directory and never a link edge -- see the note
		# at the top.
		Render.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the 13 kernels above. The generated headers are reached
# from this plugin's own `Public/` and `Private/` headers, so the function also exports the build-side
# include directory through `Atmosphere.Interfaces`: that is what lets a consuming target resolve
# `#include "Shaders/<VarName>.glsl.h"` out of its own `-I` list. `const char*` (the default) is
# REQUIRED here -- `std::strlen(KX)` does not accept a `std::string_view`.
maho_embed_shaders(TARGET Atmosphere)

# ── The three std140 uniform blocks: ONE declarative source each, generated at build time ─────────
#
# The plugin used to declare its uniform blocks SEVEN times by hand -- the frame block inside the
# PUBLIC `KAtmosphereGlsl.glsl`, the LUT block in each of the three LUT kernels, the volume block in
# each of the three Froxel kernels -- plus three written-in byte counts in `AtmosphereModule.cpp`.
# Nothing compared them, so a field inserted in one copy shifted the other copies silently.
#
# Now each `.glsl` keeps the single line `//@MAHO_UBO_BLOCK@` at exactly the position its hand-written
# `std140` block declaration used to occupy -- and the F2 assembly contract turns that position into a
# part INDEX once, at compile time: `AtmosphereDetail::AtmosphereMarkedParts` converts
# `(literal, block texts, slot token)` into `[head][BlockDeclaration][tail]`, so every assembled source
# is a `FShaderProgramDesc` part list walked by `AssembleShaderProgram`. No production path searches the
# text for the marker; the only remaining reader is the DIAGNOSTIC-ONLY `SubstituteBlockMarker` oracle
# the Sandbox reconciles against. `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) emits, from ONE
# std140 pass per block, `GeneratedUboLayout/<Name>.generated.h` in the build tree:
#
#   K<Prefix>BlockBytes / K<Prefix>Offset_<Field> / K<Prefix>Span_<Field>   (C++ side)
#   K<Prefix>BlockGlsl   -- the declaration, every member `layout(offset = N)`,
#                           `binding = GD_UBO_BINDING`, i.e. NO slot number hard-coded in shader text
#
# `Public/Atmosphere/IAtmosphere.h` includes the three headers (that is where the C++ mirror structs
# live) and pins every field with `offsetof` against the generated offset, so a reorder is a BUILD
# failure in every translation unit that includes it. The three binding slots stay EXACTLY what they
# were: the LUT block and the frame block at slot 0, the Wave 2B.2 volume block at slot 1 -- and each
# block's `BlockDeclaration` part carries that slot as its `GD_UBO_BINDING` token
# (`KAtmosphereFrameBindingToken` / `KAtmosphereLutBindingToken` / `KAtmosphereVolumeBindingToken`),
# `static_assert`ed against the VERY constants the descriptor bind calls read.
#
# The directory is exported through `Atmosphere.Interfaces` for the same reason `maho_embed_shaders`
# exports its own: `IAtmosphere.h` is a PUBLIC header and its `BuildAtmosphereGlsl` walks parts built
# from `KAtmosFrameBlockGlsl`, so a consumer that links only the header-only interface target
# (RHIDemo's probe kernel, a game pass, the sandbox) has to resolve it out of its own `-I` list too.
maho_generate_ubo_layout(TARGET Atmosphere
	BLOCKS
		# The per-frame block (`FAtmosphereGpuFrame`, 608 B) the frame snippet declares at slot 0.
		Private/Shaders/Blocks/AtmosphereFrame.block
		# The LUT-bake block (`FAtmosphereLutUniforms`, 112 B) the three LUT kernels declare at slot 0.
		Private/Shaders/Blocks/AtmosphereLut.block
		# The Wave 2B.2 volume block (`FAtmosphereVolumeGpuParams`, 112 B) at slot 1.
		Private/Shaders/Blocks/AtmosphereVolume.block
		# The Wave 2A real-time sky IBL SSBO (`FAtmosphereIblGpuBuffer`, 160 B, `buffer` std430 at
		# binding 12 == KStorageBufferBindingBase).
		Private/Shaders/Blocks/AtmosphereIbl.block)
