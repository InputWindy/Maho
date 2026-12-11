# `SurfaceCache.dll` — the INDEPENDENT surface-cache mechanism (Batch 2, subtask 2B): six-face
# axis-aligned mesh cards, a variable-size 2D binary-buddy atlas, the STATIC G-Buffer capture / temporal
# Compute relighting split (`SurfaceCache.Relight`), the octahedral probe codec with a mirrored 1-texel
# guard border, and the sky `TextureCube` + 9-coefficient L2 SH bake — plus the standard GLSL snippet
# `KSurfaceCacheGlsl` a consumer pass includes.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS SurfaceCache.dll`):
#   INTERFACE_DEPS  Math             (`Public/SurfaceCache/ISurfaceCache.h` names `FVec3`)
#                   RHI.Interfaces    (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                      header-only, so `RHI.dll` is reached at RUN time through
#                                      `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderFeature` / `IRDGBuilder` / the GLSL -> SPIR-V bridge in
#                                      the Private sources only)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#                   Diag.Interfaces   (Wave 0 / W0-1 telemetry: `MahoDiagAdd` / `MahoDiagWarnThrottled`
#                                      are header-only null-checking wrappers, so `Diag.dll` is reached
#                                      through `Maho::GetDiagService()` at RUN time and NEVER linked --
#                                      the plugin still installs and runs with no Diag.dll present)
#                   StreamingCore.Interfaces
#                                     (W2-2 / SC-02: `FBinaryHeapPageAllocator` from
#                                      `Public/StreamingCore/PageAllocator.h` -- the shared Wave-1 page
#                                      pool. HEADER-ONLY: the page pool is a plain C++ value type, so
#                                      `StreamingCore.dll` is neither linked nor needed at run time, and
#                                      the plugin keeps working when that DLL is not installed)
#                   Material.Interfaces
#                                     (W2-2 / SC-08: the anonymous `Maho::GetMaterialService()` probe and
#                                      `EMaterialPassType::SurfaceCacheCapture` in the Private capture
#                                      bridge. HEADER-ONLY: `Material.dll` is reached through the service
#                                      registry at RUN time, never linked, and a process with no material
#                                      plugin falls back to the CPU software capture)
#                   VoxelSDF.Interfaces
#                                     (Wave 3 / W3-2 / SC-07: the `Maho::GetVoxelSDF()` probe plus
#                                      `FVoxelClipmapCascade` / `FVoxelSdfConfig` / `KVoxelSdfGlsl` in the
#                                      Private sources only. HEADER-ONLY, so `VoxelSDF.dll` is reached
#                                      through the service registry at RUN time, is NEVER linked, and a
#                                      process without it -- or one whose cascade is mid-reset -- falls
#                                      back to "no SDF occlusion" with every shadow factor at 1: a counted
#                                      degrade, never a failed load)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel`
# interface and its sources include no such header. A consumer links only the header-only
# `SurfaceCache.Interfaces` target and resolves `GetSurfaceCache()` at run time, so the whole mechanism
# disappears from the process (and every consumer falls back to its own path) when this DLL is not
# installed. `VoxelSDF` is an OPTIONAL data source in exactly that sense: the SDF is sampled through a
# descriptor the module binds only when the anonymous probe answers a valid cascade.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory in `Plugins/CMakeLists.txt` (it sits
# right after `Render`, next to the other Batch 2 independent module), so naming their header-only
# `.Interfaces` targets here is a forward reference the configure order already satisfies. `Diag` is
# configured in `Plugins/Common` (before everything), so `Diag.Interfaces` is available too. `VoxelSDF` is
# added BEFORE `SurfaceCache` (`Plugins/CMakeLists.txt:74` vs `:82`), so `VoxelSDF.Interfaces` really is
# defined by the time this file is processed; the conditional below plus its include-path fallback makes
# the build survive a checkout that legitimately reordered them (include-only either way, zero `.lib`).
get_filename_component(_maho_voxelsdf_public
	"${CMAKE_CURRENT_SOURCE_DIR}/../VoxelSDF/Public" ABSOLUTE)

set(_maho_surfacecache_voxelsdf_deps "")
if(TARGET VoxelSDF.Interfaces)
	list(APPEND _maho_surfacecache_voxelsdf_deps VoxelSDF.Interfaces)
endif()

# GLSL SOURCE SEPARATION (S4, docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md):
# the eighteen kernels / snippets below are pure `.glsl` files under `Private/Shaders/` and
# `Public/SurfaceCache/Shaders/`, and `maho_embed_shaders(TARGET SurfaceCache ...)` generates
# `Shaders/<VarName>.glsl.h` into the build tree at build time (that path is on the target's PRIVATE
# include list, and on `SurfaceCache.Interfaces` for the `Public/` ones, so the `#include` lines keep
# resolving for consumers such as `MahoSandbox`).
#
# The C++ side stays as it was: `SurfaceCacheModule.cpp` builds a stage by appending snippet to snippet
# (`std::string("#version 450\n") + Defines + KSurfaceCacheGlsl + ...`), which is exactly why this target
# keeps the DEFAULT generated type `const char*`. `std::string + std::string_view` does not compile
# (`std::string`'s `string_view` constructor is explicit), and no call site here uses
# `.find`/`.rfind`/`.substr`/`.size`, so `const char*` is the one type that keeps all of them unchanged.
# The only C++ edit is the `#include` PATH in `Private/SurfaceCacheShaders.h` and
# `Public/SurfaceCache/ISurfaceCache.h`, which moves from the old short names
# (`"Shaders/SurfaceCacheRelightBody.glsl.h"`) to the variable names
# (`"Shaders/KSurfaceCacheRelightBodyGlsl.glsl.h"`) because contract 1.1 makes the file stem the variable
# name. No consuming statement changed.
#
# The snippets and their provenance (this NOTE has to stay here: the `.glsl` bytes are frozen shader text,
# they are concatenated AFTER a `#version 450` the module prepends, and several of them are function
# fragments with no `#version` of their own). The file stem IS the C++ variable name (contract 1.1).
#   KSurfaceCacheRelightPrologueGlsl.glsl        the helpers BOTH relight kernels share, plus the
#                                                `//@MAHO_UBO_BLOCK@` marker the generated
#                                                `SurfaceCacheLighting` declaration is spliced into
#                                                (was SurfaceCacheShaders.h:149-327 -- block included,
#                                                until the block moved to `Blocks/SurfaceCacheLighting.block`;
#                                                Maho-only, no UE source).
#   KSurfaceCacheSamplerDeclarationsGlsl.glsl    the `sampler2D` / `sampler3D` declarations at the slots
#                                                the module binds (SurfaceCacheShaders.h:338-352).
#   KSurfaceCacheShadowMaskDeclarationsGlsl.glsl shadow-mask kernel declarations: two hand-written
#                                                SSBOs (the struct-typed card-tile / light arrays) plus
#                                                the `//@MAHO_UBO_BLOCK@` marker for the generated
#                                                read/write `ShadowMaskTiles` block
#                                                (SurfaceCacheShaders.h:359-376).
#   KSurfaceCacheShadowMaskBodyGlsl.glsl         shadow-mask body: one workgroup per `(tile, light slot)`
#                                                (SurfaceCacheShaders.h:383-464;
#                                                `LumenSceneDirectLighting.ush:146-154`).
#   KSurfaceCacheRelightDeclarationsGlsl.glsl    relight declarations (the same two SSBOs, the marker for
#                                                the generated READ-ONLY `ShadowMaskTiles` block, and 3
#                                                storage images) (SurfaceCacheShaders.h:471-494).
#   KSurfaceCacheRelightGatherGlsl.glsl          relight body part 1: per-texel gather helpers (direct,
#                                                ambient, 1-bounce) (SurfaceCacheShaders.h:502-587).
#   KSurfaceCacheRelightBodyGlsl.glsl            relight body part 2: `main()` -- direct + ambient +
#                                                bounce + the second-moment history
#                                                (SurfaceCacheShaders.h:590-747).
#   KSurfaceProbeSharedGlsl.glsl                 the SPG helpers both kernels share + the
#                                                `//@MAHO_UBO_BLOCK@` marker for the generated
#                                                `SurfaceProbeGather` block
#                                                (SurfaceCacheShaders.h:831-966).
#   KSurfaceProbeTraceGlsl.glsl                  `SurfaceCache.ScreenProbeTrace`: one workgroup per probe
#                                                (SurfaceCacheShaders.h:974-1097).
#   KSurfaceProbeFilterGlsl.glsl                 `SurfaceCache.ScreenProbeFilter`: bilateral + temporal
#                                                (SurfaceCacheShaders.h:1105-1221).
#   KSurfaceReflectionSharedGlsl.glsl            every helper the two reflection kernels share + the
#                                                `//@MAHO_UBO_BLOCK@` marker for the generated
#                                                `SurfaceReflection` block (the `uProbeRadiance`
#                                                sampler right below it stays hand-written)
#                                                (SurfaceCacheShaders.h:1298-1533).
#   KSurfaceReflectionTraceGlsl.glsl             `SurfaceCache.ReflectionTrace`: one workgroup per 8x8
#                                                tile (SurfaceCacheShaders.h:1542-1675).
#   KSurfaceReflectionTemporalGlsl.glsl          `SurfaceCache.ReflectionTemporal`: bilateral + 4-frame
#                                                history (SurfaceCacheShaders.h:1684-1797;
#                                                `LumenReflectionDenoiserTemporal.usf:390-500`,
#                                                `LumenReflectionDenoiserSpatial.usf:80-135`).
#   KSurfaceCacheGlsl.glsl                       the canonical snippet a pass prepends to SAMPLE the cache
#                                                (ISurfaceCache.h:6674-7003; was shipped as TWO adjacent
#                                                literals to stay under MSVC C2026 -- one file now, the
#                                                build step does the chunking).
#   KSurfaceCacheCardTileGlsl.glsl               SC-07 `8 x 8` tile codec, local-light record, shadow-mask
#                                                helpers (ISurfaceCache.h:7018-7279;
#                                                `LumenSceneLighting.ush:17-36`,
#                                                `LumenSceneDirectLighting.ush:101-155`,
#                                                `LumenCardTile.ush:20-35`).
#   KSurfaceCacheSkyShGlsl.glsl                  SC-10 `SurfaceCacheEvaluateSkyShIrradianceAoCone`
#                                                (ISurfaceCache.h:7291-7353; Maho-only).
#   KSurfaceCacheRadianceCacheGlsl.glsl          SC-13 `SurfaceCacheSampleRadianceCacheInterpolated`
#                                                (ISurfaceCache.h:7367-7554;
#                                                `StochasticLightingUpsample.ush:51-87`,
#                                                `Common.ush:2009-2036`,
#                                                `LumenRadianceCacheInterpolation.ush:277-440`).
#   KSurfaceCacheFeedbackGlsl.glsl               SC-13 feedback record codec + Murmur dedupe key
#                                                (ISurfaceCache.h:7565-7655;
#                                                `GPUFeedbackCompaction.usf:69-180`,
#                                                `LumenSurfaceCacheFeedback.cpp:301-380`).
maho_add_plugin(
	NAME SurfaceCache
	TYPE Runtime
	HEADERS
		Public/SurfaceCache/ISurfaceCache.h
		Private/MeshCardBuilder.h
		Private/BuddyAtlasAllocator.h
		Private/SurfaceCacheShaders.h
		# The declarative sources of the plugin's parameter blocks: three std140 uniform blocks, the
		# shadow-mask SSBO in its two access-qualifier variants, the per-object card-tile list and light
		# array (the two SC-07 storage declarations) and the reflection tile classification.
		# `maho_generate_ubo_layout` (see the call below) turns each into
		# `GeneratedUboLayout/<Name>.generated.h`; they are listed here for IDE grouping only -- the
		# generation is attached by that call, which also re-adds them as target sources (a repeated
		# `target_sources` entry is one source file, not two).
		Private/Shaders/Blocks/SurfaceCacheLighting.block
		Private/Shaders/Blocks/SurfaceProbeGather.block
		Private/Shaders/Blocks/SurfaceReflection.block
		Private/Shaders/Blocks/ShadowMaskTiles.block
		Private/Shaders/Blocks/ShadowMaskTilesReadOnly.block
		Private/Shaders/Blocks/SurfaceCacheCardTiles.block
		Private/Shaders/Blocks/SurfaceCacheLights.block
		Private/Shaders/Blocks/SurfaceReflectionTiles.block
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only.
		Private/Shaders/KSurfaceCacheRelightBodyGlsl.glsl
		Private/Shaders/KSurfaceCacheRelightDeclarationsGlsl.glsl
		Private/Shaders/KSurfaceCacheRelightGatherGlsl.glsl
		Private/Shaders/KSurfaceCacheRelightPrologueGlsl.glsl
		Private/Shaders/KSurfaceCacheSamplerDeclarationsGlsl.glsl
		Private/Shaders/KSurfaceCacheShadowMaskBodyGlsl.glsl
		Private/Shaders/KSurfaceCacheShadowMaskDeclarationsGlsl.glsl
		Private/Shaders/KSurfaceProbeFilterGlsl.glsl
		Private/Shaders/KSurfaceProbeSharedGlsl.glsl
		Private/Shaders/KSurfaceProbeTraceGlsl.glsl
		Private/Shaders/KSurfaceReflectionSharedGlsl.glsl
		Private/Shaders/KSurfaceReflectionTemporalGlsl.glsl
		Private/Shaders/KSurfaceReflectionTraceGlsl.glsl
		Public/SurfaceCache/Shaders/KSurfaceCacheGlsl.glsl
		Public/SurfaceCache/Shaders/KSurfaceCacheCardTileGlsl.glsl
		Public/SurfaceCache/Shaders/KSurfaceCacheFeedbackGlsl.glsl
		Public/SurfaceCache/Shaders/KSurfaceCacheRadianceCacheGlsl.glsl
		Public/SurfaceCache/Shaders/KSurfaceCacheSkyShGlsl.glsl
	SOURCES
		Private/SurfaceCacheModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
		Diag.Interfaces
		StreamingCore.Interfaces
		Material.Interfaces
		${_maho_surfacecache_voxelsdf_deps}
)

# Generate `Shaders/<VarName>.glsl.h` for the eighteen snippets listed above. `TYPE` is deliberately left
# at its default (`const char*`): every consumer in `SurfaceCacheModule.cpp` concatenates them onto a
# `std::string`, so a `std::string_view` would stop `std::string + shader` from compiling.
maho_embed_shaders(TARGET SurfaceCache)

# Generate ONE `GeneratedUboLayout/<Name>.generated.h` per parameter block:
# `K<Prefix>Offset_<Field>` / `K<Prefix>Span_<Field>` / `K<Prefix>BlockBytes` (the C++ half,
# `static_assert`ed per field against `offsetof` in `SurfaceCacheShaders.h`) and `K<Prefix>BlockGlsl` (the
# GLSL half, every member carrying `layout(offset = N)`), all from ONE layout pass per block (std140 for a
# `uniform` block, std430 for a `buffer` one). There is exactly ONE `.block` per declaration and no
# hand-written copy of any of them left in a `.glsl`: each of `KSurfaceCacheRelightPrologueGlsl.glsl`,
# `KSurfaceProbeSharedGlsl.glsl` and `KSurfaceReflectionSharedGlsl.glsl` carries the single line
# `//@MAHO_UBO_BLOCK@` where its `layout(...) uniform ...` declaration used to sit, and
# `KSurfaceCacheShadowMaskDeclarationsGlsl.glsl` / `KSurfaceCacheRelightDeclarationsGlsl.glsl` carry it
# where their `layout(std430, binding = 15) ... buffer ...` used to sit. `SubstituteUboBlockMarker` (the
# three uniforms) and `SubstituteStorageBlockMarker` (the storage block, whose generated text carries its
# own literal binding) splice the generated text there while the module assembles the kernel source.
#
# The build-side directory is added PRIVATE (this plugin compiles the block's users) AND exported through
# `SurfaceCache.Interfaces` by the generator itself. The `GLSL` text is reached through
# `SurfaceCacheShaders.h`, which is `Private/`, so the export is belt-and-braces today -- it is what keeps
# the header usable from a test translation unit that includes it by relative path later, exactly the
# reason `maho_embed_shaders` exports its directory too.
#
# The eight blocks are `SurfaceCacheLighting` (UBO 0 of the relight / shadow-mask pair),
# `SurfaceProbeGather` (UBO 0 of the SPG pair) and `SurfaceReflection` (UBO 0 of the reflection pair),
# the shadow-mask STORAGE block in the two variants the two W3-2 kernels declare
# (`ShadowMaskTiles`, RW, set 0 binding 15, and `ShadowMaskTilesReadOnly`, the same bytes declared
# `readonly` by the relight reader), the two SC-07 storage declarations the W3-2 kernels share
# (`SurfaceCacheCardTiles` at binding 13 and `SurfaceCacheLights` at binding 14, both `readonly`, both
# storing an EXTERNAL record the shared `Public/SurfaceCache/Shaders/` snippets define) and the
# reflection tracer's tile classification (`SurfaceReflectionTiles`, `writeonly`, binding 12). The
# storage pair is two `.block` files because GLSL's access qualifier is part of the declaration, and
# `SurfaceCacheShaders.h` pins them against each other (binding / set / fixed header must agree byte for
# byte, so only the qualifier may differ).
#
# The two SC-07 declarations used to be spelled by hand in BOTH declarations snippets; each snippet now
# carries one `//@MAHO_UBO_BLOCK@` per storage block (three each) and the module splices them through
# `SubstituteStorageBlockMarkers`, which is what keeps the ORDER of the declarations identical to the
# hand-written form.
#
# A `buffer` block carries a LITERAL binding (`binding 12/13/14/15`): the generator refuses to invent a
# storage slot, and the emitted text therefore needs no `GD_UBO_BINDING` macro. That is why the storage
# splices go through `SubstituteStorageBlockMarker(s)` (no macro) while the three `uniform` blocks keep
# `SubstituteUboBlockMarker`. The C++ side reads each number back as `K<Prefix>Binding -
# KStorageBufferBindingBase`, so `BindStorageBuffer` cannot point at a neighbour's descriptor.
maho_generate_ubo_layout(TARGET SurfaceCache
	BLOCKS
		Private/Shaders/Blocks/SurfaceCacheLighting.block
		Private/Shaders/Blocks/SurfaceProbeGather.block
		Private/Shaders/Blocks/SurfaceReflection.block
		Private/Shaders/Blocks/ShadowMaskTiles.block
		Private/Shaders/Blocks/ShadowMaskTilesReadOnly.block
		Private/Shaders/Blocks/SurfaceCacheCardTiles.block
		Private/Shaders/Blocks/SurfaceCacheLights.block
		Private/Shaders/Blocks/SurfaceReflectionTiles.block)

# The include-path fallback for the `VoxelSDF` case described above. Guarded by `EXISTS` so a checkout
# that legitimately moved the plugin still configures (and then compiles the "no SDF occlusion" path).
if(NOT TARGET VoxelSDF.Interfaces AND EXISTS "${_maho_voxelsdf_public}/VoxelSDF/IVoxelSDF.h")
	target_include_directories(SurfaceCache PRIVATE "${_maho_voxelsdf_public}")
	message(STATUS
		"[Maho] SurfaceCache: VoxelSDF.Interfaces is not defined yet (configure order); using its Public/ "
		"include path directly -- include-only, still zero VoxelSDF.lib")
endif()

unset(_maho_surfacecache_voxelsdf_deps)
