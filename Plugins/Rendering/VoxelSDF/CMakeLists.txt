# `VoxelSDF.dll` — the INDEPENDENT voxel / signed-distance-field mechanism (Batch 2, subtask 2A):
# a two-level sparse brick volume (L1 `R32_UInt` indirection + L2 `R8_UNorm` physical brick pool with a
# 1-texel protective border), a pure-CPU exact mesh-SDF baker with a native `.masset` payload, and a
# four-cascade toroidal 3D clipmap whose sparse-volume upload is recorded into the caller's command list
# (never a blocking upload), plus the standard GLSL snippet `KVoxelSdfGlsl` a compute pass includes.
# Wave 0 / W0-2 made the clipmap's INITIAL state defined: every cascade is filled with `255`
# (`+MaxDistance`) by ONE init-time blocking upload before its handle is exposed, and a runtime reset
# (teleport / voxel-size change) is a recorded copy pass instead -- see `VoxelSDFModule.cpp`.
# Wave 2 / W2-1 made the build side industrial: the brick allocator is an O(1) free chain (VX-04a /
# VX-05), the mesh-SDF bake runs on a `SpatialAccel` triangle BLAS with a per-brick `FTaskSystem`
# fan-out (VX-06), and the narrow band + conservative mip chain are persisted as `.masset` payload v2
# (VX-09) -- all four changes are confined to `Public/VoxelSDF/*.h` and `Private/*`, with no new
# cross-plugin `.lib`.
# Wave 3 / W3-1 closes four loops WITHOUT a new `.lib` either:
#   - VX-03: the dirty-brick scatter (`FSparseVoxelVolume::DirtyBrickIndices` -> one region copy per
#     changed brick, `516 B` of staging for a one-brick edit, `< PerFrameUploadBytes` per call);
#   - VX-04bc: the L1 compose (`Private/VoxelSDFShaders.h` owns the two kernels, the module records
#     `VoxelSDF.CullObjectsToClipmap` + `VoxelSDF.CompositeObjects` into the frame graph and writes the
#     ring through an `image3D` storage view);
#   - VX-07: the L3 residency loop (`Private/VoxelSDFStreaming.h`, built on the header-only
#     `StreamingCore/PageAllocator.h` + `StreamingFeedback.h`);
#   - VX-11 / VX-12: `KVoxelSdfTraceGlsl` + `KVoxelSdfTraceAoGlsl` (translated-world trace, surface
#     expansion, interleaved-gradient-noise jitter, 9-cone AO, cross-brick normal) with CPU twins.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS VoxelSDF.dll`):
#   INTERFACE_DEPS  Math             (`Public/VoxelSDF/IVoxelSDF.h` names `FVec3` / `FMat4`)
#                   RHI.Interfaces    (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                      header-only, so `RHI.dll` is reached at RUN time through
#                                      `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderFeature` / `IRDGBuilder` in the Private sources only)
#                   Asset.Interfaces  (`Public/VoxelSDF/VoxelSDFCodec.h` names the `.masset` container;
#                                      the Hub itself is probed through `GetAssetService()`)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#                   Diag.Interfaces   (Wave 0 / W0-2: `MahoDiagAdd` / `MahoDiagWarnThrottled` in the
#                                      Private sources only -- `Diag/IDiag.h` is standard-library + the
#                                      registry probe, so this adds ZERO `.lib` to the import table and the
#                                      plugin still works in a process where `Diag.dll` is not installed)
#                   SpatialAccel.Interfaces
#                                     (Wave 2 / W2-1: `Private/MeshSdfBaker.h` builds the triangle BLAS
#                                      through this header-only target. `ISpatialAccel.h` is an interface
#                                      header plus the anonymous `GetSpatialAccel()` probe, so the import
#                                      table still contains no `SpatialAccel.lib` and a process WITHOUT
#                                      the plugin bakes through the flat-scan fallback instead of failing
#                                      to load.)
#                   StreamingCore.Interfaces
#                                     (Wave 3 / W3-1: the four shared bases. `IStreamingCore.h` /
#                                      `PageAllocator.h` / `StreamingFeedback.h` / `InstanceTable.h` are
#                                      HEADER-ONLY plus the anonymous `GetStreamingCore()` probe, so this
#                                      adds no `StreamingCore.lib`: a process WITHOUT the plugin keeps its
#                                      private header-only page pool / binding registry / instance table
#                                      and simply loses the cross-plugin conflict checking. This is the
#                                      same discipline SpatialAccel.Interfaces follows, and the include-path
#                                      fallback below makes it work even if the configure order changes.)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Configure order caveat (why the dependency below is conditional): `Plugins/CMakeLists.txt` adds
# `SpatialAccel` AFTER `VoxelSDF`, so `SpatialAccel.Interfaces` does not exist yet when this file is
# processed. Naming it unconditionally in PRIVATE_DEPS would make CMake treat it as a LINK LIBRARY
# (`SpatialAccel.Interfaces.lib`) and fail at link time, so the block below links the interface target
# when it exists and otherwise adds its `Public/` directory as a private include path -- the identical
# include surface, zero `.lib` either way. Moving `add_subdirectory(SpatialAccel)` above
# `add_subdirectory(VoxelSDF)` in `Plugins/CMakeLists.txt` (out of this task's scope) makes the first
# branch the one that runs.
# `StreamingCore` IS configured before this directory (it sits right after `Render`), so its target is
# normally present -- the same guarded pattern is used so a re-ordered checkout still configures.
get_filename_component(_maho_spatial_accel_public
	"${CMAKE_CURRENT_SOURCE_DIR}/../SpatialAccel/Public" ABSOLUTE)
get_filename_component(_maho_streaming_core_public
	"${CMAKE_CURRENT_SOURCE_DIR}/../StreamingCore/Public" ABSOLUTE)

set(_maho_voxelsdf_spatial_accel_deps "")
if(TARGET SpatialAccel.Interfaces)
	list(APPEND _maho_voxelsdf_spatial_accel_deps SpatialAccel.Interfaces)
endif()

set(_maho_voxelsdf_streaming_core_deps "")
if(TARGET StreamingCore.Interfaces)
	list(APPEND _maho_voxelsdf_streaming_core_deps StreamingCore.Interfaces)
endif()

# `Math` / `RHI` / `Render` / `Asset` are all configured BEFORE this directory in `Plugins/CMakeLists.txt`
# (it sits right after `Render`), so naming their header-only `.Interfaces` targets here is a forward
# reference the configure order already satisfies.
#
# GLSL SOURCE SEPARATION (S4, docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md):
# the five kernels / snippets below are pure `.glsl` files under `Private/Shaders/` and
# `Public/VoxelSDF/Shaders/`, and `maho_embed_shaders(TARGET VoxelSDF ...)` generates
# `Shaders/<VarName>.glsl.h` into the build tree at build time. The `Public/` ones are reached from
# `Public/VoxelSDF/IVoxelSDF.h`, so the function also exports that build-side include directory through
# `VoxelSDF.Interfaces`; `SurfaceCache` consumes `KVoxelSdfGlsl` through exactly that path.
#
# The C++ side stays as it was: the `CompileKernel` lambda in `VoxelSDFModule.cpp` takes `const char* Body`
# and prepends `#version 450` itself, and `IVoxelSDF.h` hands its snippets to consumers as `const char*`,
# so this target keeps the DEFAULT generated type `const char*`. No call site uses
# `.find`/`.rfind`/`.substr`/`.size`. The only C++ edit is the `#include` PATH in
# `Private/VoxelSDFShaders.h` and `Public/VoxelSDF/IVoxelSDF.h`, which moves from the old short names
# (`"Shaders/VoxelSdfTrace.glsl.h"`) to the variable names (`"Shaders/KVoxelSdfTraceGlsl.glsl.h"`)
# because contract 1.1 makes the file stem the variable name. No consuming statement changed.
#
# The kernels and their provenance (this NOTE has to stay here: the `.glsl` bytes are frozen shader text,
# the module prepends `#version 450`, and `KVoxelSdfTraceGlsl` / `KVoxelSdfTraceAoGlsl` are an
# append-pair of function fragments that must stay separately addressable, so one file cannot absorb the
# other). The file stem IS the C++ variable name (contract 1.1).
#   KSdfCullObjectsGlsl.glsl      `VoxelSDF.CullObjectsToClipmap`: one thread per object, AABB-vs-ring
#                                 test, atomic compaction (was VoxelSDFShaders.h:119-179;
#                                 `Engine/Shaders/Private/DistanceField/GlobalDistanceField.usf:104-149`).
#   KSdfCompositeObjectsGlsl.glsl `VoxelSDF.CompositeObjects`: one WRAPPED texel box of one cascade from
#                                 the object list (VoxelSDFShaders.h:201-346;
#                                 `GlobalDistanceFieldCompositeObjects.usf:46-180`).
#   KVoxelSdfGlsl.glsl            the canonical declarations + samplers + trace a pass prepends
#                                 (IVoxelSDF.h:3205-3470; `DistanceFieldLightingShared.ush:452-472`,
#                                 `GlobalDistanceFieldShared.ush:193-200`).
#   KVoxelSdfTraceGlsl.glsl       the LARGE-WORLD-COORDINATE trace half: translated-world trace,
#                                 expansion, AO, normals (IVoxelSDF.h:3508-3766;
#                                 `GlobalDistanceFieldShared.ush:291-312`,
#                                 `GlobalDistanceFieldShared.ush:378-394`,
#                                 `DistanceFieldAmbientOcclusion.cpp:189-200`).
#   KVoxelSdfTraceAoGlsl.glsl     the AO / normal half, appended AFTER the trace half (the pair is split
#                                 because the combined snippet would exceed the MSVC C2026 literal limit)
#                                 (IVoxelSDF.h:3774-3871; Maho-only).
maho_add_plugin(
	NAME VoxelSDF
	TYPE Runtime
	HEADERS
		Public/VoxelSDF/IVoxelSDF.h
		Public/VoxelSDF/VoxelSDFCodec.h
		Private/MeshSdfBaker.h
		Private/VoxelSDFShaders.h
		Private/VoxelSDFStreaming.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only.
		Private/Shaders/KSdfCompositeObjectsGlsl.glsl
		Private/Shaders/KSdfCullObjectsGlsl.glsl
		Public/VoxelSDF/Shaders/KVoxelSdfGlsl.glsl
		Public/VoxelSDF/Shaders/KVoxelSdfTraceGlsl.glsl
		Public/VoxelSDF/Shaders/KVoxelSdfTraceAoGlsl.glsl
		# The declarative sources of the two L1 kernels' parameter blocks: three storage buffers (the
		# culled list twice -- RW for the writer kernel, `readonly` for the reader one) and two
		# push-constant ranges. `maho_generate_ubo_layout` (see the call below) turns each into
		# `GeneratedUboLayout/<Name>.generated.h`; listed here for IDE grouping only.
		Private/Shaders/Blocks/SdfAssetWords.block
		Private/Shaders/Blocks/SdfComposeObjects.block
		Private/Shaders/Blocks/SdfCompositePush.block
		Private/Shaders/Blocks/SdfCullPush.block
		Private/Shaders/Blocks/SdfCulledObjects.block
		Private/Shaders/Blocks/SdfCulledObjectsReadOnly.block
	SOURCES
		Private/VoxelSDFModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Asset.Interfaces
		Log.Interfaces
		Diag.Interfaces
		${_maho_voxelsdf_spatial_accel_deps}
		${_maho_voxelsdf_streaming_core_deps}
)

# Generate `Shaders/<VarName>.glsl.h` for the five snippets above. `TYPE` is deliberately left at its
# default (`const char*`): the `CompileKernel` lambda takes a `std::string_view` body (the embedded bytes
# with the generated declarations spliced in), and every public snippet is concatenated onto a
# `std::string` by its consumer.
maho_embed_shaders(TARGET VoxelSDF)

# Generate ONE `GeneratedUboLayout/<Name>.generated.h` per parameter block of the two L1 kernels, from ONE
# std430 pass each:
#
#   SdfComposeObjects          `layout(std430, set = 0, binding = 12) readonly buffer SdfComposeObjects`
#                              -> `KSdfComposeObjectsBinding` / `_Set` / `_Offset_ObjectWords` /
#                                 `_BlockBytes` (0: the runtime array starts at byte 0) / `_BlockGlsl`
#   SdfCulledObjects           `layout(std430, set = 0, binding = 13) buffer SdfCulledObjects`  (RW)
#   SdfCulledObjectsReadOnly   `layout(std430, set = 0, binding = 13) readonly buffer ...`       (reader)
#                              -> `KSdfCulledObjectsBlockBytes` == `_RoBlockBytes` == 4, the count word
#   SdfAssetWords              `layout(std430, set = 0, binding = 14) readonly buffer SdfAssetWords`
#   SdfCullPush                `layout(push_constant, std430) uniform SdfCullPush`               (48 B)
#   SdfCompositePush           `layout(push_constant, std430) uniform SdfCompositePush`          (80 B)
#                              -> `KSdfC*PushBlockBytes` is the `VkPushConstantRange::size` to declare
#
# There is exactly ONE `.block` per declaration and NO hand-written copy of any of them left in a `.glsl`:
# `KSdfCullObjectsGlsl.glsl` keeps three `//@MAHO_UBO_BLOCK@` markers where its three declarations used to
# sit, `KSdfCompositeObjectsGlsl.glsl` keeps four, and `SpliceBlockDeclarations`
# (`Private/VoxelSDFShaders.h`) replaces them IN DECLARATION ORDER when the module assembles the kernel.
# The header `static_assert`s those counts (3 and 4), so a `.glsl` that loses or duplicates a marker is a
# BUILD failure instead of a `glslang` error on the first frame that needs the pipeline.
#
# The culled list is TWO blocks on purpose: GLSL's access qualifier is part of the declaration, and the
# writer (RW, `atomicAdd`) and the reader (`readonly`) are two different kernels. `VoxelSDFShaders.h` pins
# the pair against itself (same set, same binding, same fixed header), so only the qualifier may differ.
#
# The build-side directory is added PRIVATE (this plugin compiles the block's users) AND exported through
# `VoxelSDF.Interfaces` by the generator itself; `Private/VoxelSDFShaders.h` is the one header that
# includes the generated headers, and it is Private, so the export is belt-and-braces today.
maho_generate_ubo_layout(TARGET VoxelSDF
	BLOCKS
		Private/Shaders/Blocks/SdfAssetWords.block
		Private/Shaders/Blocks/SdfComposeObjects.block
		Private/Shaders/Blocks/SdfCompositePush.block
		Private/Shaders/Blocks/SdfCullPush.block
		Private/Shaders/Blocks/SdfCulledObjects.block
		Private/Shaders/Blocks/SdfCulledObjectsReadOnly.block)

# The include-path fallback for the SpatialAccel case described above. Guarded by `EXISTS` so a checkout
# that legitimately moved the plugin still configures (and then compiles the flat-scan fallback path).
if(NOT TARGET SpatialAccel.Interfaces AND EXISTS "${_maho_spatial_accel_public}/SpatialAccel/ISpatialAccel.h")
	target_include_directories(VoxelSDF PRIVATE "${_maho_spatial_accel_public}")
	message(STATUS
		"[Maho] VoxelSDF: SpatialAccel.Interfaces is not defined yet (configure order); using its Public/ "
		"include path directly -- include-only, still zero SpatialAccel.lib")
endif()

# The same fallback for `StreamingCore.Interfaces` (Wave 3 / W3-1). Note that `StreamingCore` itself
# depends on `Math` / `RHI.Interfaces` / `Render.Interfaces`, all of which this plugin already names, so
# the include path alone is a complete substitute.
if(NOT TARGET StreamingCore.Interfaces AND EXISTS "${_maho_streaming_core_public}/StreamingCore/IStreamingCore.h")
	target_include_directories(VoxelSDF PRIVATE "${_maho_streaming_core_public}")
	message(STATUS
		"[Maho] VoxelSDF: StreamingCore.Interfaces is not defined yet (configure order); using its Public/ "
		"include path directly -- include-only, still zero StreamingCore.lib")
endif()

unset(_maho_voxelsdf_spatial_accel_deps)
unset(_maho_voxelsdf_streaming_core_deps)

# ── The declarative ShaderCatalog: the two L1 kernels by ID ───────────────────────────────────────
#
# `Private/VoxelSDFShaderCatalog.cpp` registers `VoxelSDF.CullObjectsToClipmap` and
# `VoxelSDF.CompositeObjects`, so `IShaderProgramLibrary::AcquireProgram(<id>, Compute, {}, ...)` assembles
# and compiles them without any caller holding GLSL. The file is compiled INTO `ShaderProgramCompiler`
# (`TYPE Compiler`), never into this DLL: `VoxelSDF.dll`'s import table is unchanged.
#
# `INCLUDE_DIRS Private` is what makes the catalog reach `Private/VoxelSDFShaders.h` by NAME
# (`#include <VoxelSDFShaders.h>`) instead of a `../../VoxelSDF/Private/...` climb: that header is the
# single owner of both kernels' descs, and it stays private because it owns the descriptor bindings.
#
# `DEPS` is header-only include surface only, and both entries are INTERFACE targets:
#   VoxelSDF.Interfaces  `<VoxelSDF/IVoxelSDF.h>`, the embedded `Shaders/*.glsl.h` and the generated
#                        `GeneratedUboLayout/*.generated.h` this plugin's kernels splice
#   Render.Interfaces    `<Render/ShaderProgramDesc.h>` (`FShaderProgramDesc` / `AssembleShaderProgram`)
maho_register_shader_catalog(
	OWNER VoxelSDF
	LAYER Engine
	SOURCES Private/VoxelSDFShaderCatalog.cpp
	DEPS VoxelSDF.Interfaces Render.Interfaces
	INCLUDE_DIRS Private)
