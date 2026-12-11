# `VirtualShadowMap.dll` -- the INDEPENDENT virtual-shadow-map mechanism (Wave 2A / S1..S7):
#   S1  a 128x128 PAGE virtual address space (128 texels per page => a 16 384 x 16 384 virtual shadow
#       resolution), an 8-level mip chain, an `R32_UInt` page-table entry ABI and a physical page pool;
#   S2  a 17-level directional-light clipmap (FirstLevel = 6 .. LastLevel = 22), a per-level Reverse-Z
#       orthographic projection, whole-page centre snapping and `log2(distance)` level selection;
#   S3  page marking (a CPU reference plus a GLSL 450 compute pass) with page DILATION, for the
#       directional clipmap and for local point (6 faces) / spot (1 face) lights;
#   S4  4x4-block page-level HZB rectangle culling under Maho's conservative MIN Reverse-Z contract;
#   S5  the per-page `2x2 x 8x8` receiver mask (4 x uint32) and the local-light
#       `GetMipLevelLocalFromReceiver` mip selection that makes local-light VSM sampling correct;
#   S6  the static / dynamic page cache (`InvalidationAge` ageing, static promotion,
#       `InvalidatePrimitive(Bounds, ReasonType)` intersecting only the pages a primitive really touches);
#   S7  SMRT soft shadows (the 4-step screen ray pre-kick, the pow2 cone step, the depth-history slope
#       extrapolation and the 1.05 relative tolerance) as a CPU reference AND the standard
#       `KVsmSamplingGlsl` fragment a consumer (`GPUDriven`) concatenates to sample a VSM directly.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS VirtualShadowMap.dll`):
#   INTERFACE_DEPS  Math              (`Public/VirtualShadowMap/IVirtualShadowMap.h` names `FVec3` / `FMat4`)
#                   RHI.Interfaces    (`FRHITextureHandle` / `FRHIBufferHandle` / `IRHICommandList` in the
#                                      GPU half -- header-only, so `RHI.dll` is reached at RUN time through
#                                      `Maho::GetRHI()`, never at link time)
#                   Render.Interfaces (`Public/VirtualShadowMap/VsmShaders.h` spells its program
#                                      descriptions in `FShaderProgramDesc` / `AssembleShaderProgram` --
#                                      `Render/ShaderProgramDesc.h`, the renderer's ONE shader assembler.
#                                      That header is header-only and depends on `Core` only, so naming the
#                                      Interfaces target here is an INCLUDE path, never a link edge: the
#                                      assembled GLSL still reaches SPIR-V at run time through `IRenderService`
#                                      resolved in the Private sources.)
#   PRIVATE_DEPS    Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# NOTE on the `.Interfaces` promotion of `Render.Interfaces`: `VsmShaders.h` is PUBLIC, and the descs it
# declares name a type from `Render/`, so every consumer of `VirtualShadowMap.Interfaces` (`GPUDriven`,
# `MahoSandbox`) must resolve `<Render/ShaderProgramDesc.h>` too. CMake propagates INTERFACE dependencies
# transitively, so this one line is what makes that work without touching a single consumer's CMakeLists.
# The dependency DIRECTION is unchanged (a mechanism plugin above `Render`), and the red line this file is
# about -- zero cross-plugin `.lib` -- is untouched because `Render.Interfaces` is header-only.
#
# Independence red line: this target names NO `GPUDriven` / `NanoMesh` / `VirtualTexture` /
# `SurfaceCache` / `VoxelSDF` interface and its sources include no such header. The HZB page test it needs
# is the CONTRACT of `GPUDriven/Hzb.h` (conservative MIN in Reverse-Z, clamp-to-edge odd extents), restated
# inside this plugin as `FVsmHzbPyramid` so the page cull can never depend on another plugin being present
# -- and so `VirtualShadowMap` can be configured BEFORE `GPUDriven` does not exist yet (see
# `Plugins/CMakeLists.txt`). A consumer links only the header-only `VirtualShadowMap.Interfaces` target and
# resolves `GetVirtualShadowMap()` at run time, so the whole mechanism disappears from the process (and
# every consumer falls back to its own CSM path) when this DLL is not installed.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory in `Plugins/CMakeLists.txt` (it sits
# right after `Render`, immediately before `StreamingCore` / `Material` / `GPUDriven`), so naming their
# header-only `.Interfaces` targets here is a forward reference the configure order already satisfies.
#
# GLSL SOURCE SEPARATION (S5, docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md Appendix A):
# every kernel of this plugin is a pure `.glsl` file (UTF-8, LF) and `maho_embed_shaders(TARGET
# VirtualShadowMap)` below generates `Shaders/<VarName>.glsl.h` into the build tree at build time. The file
# stem IS the C++ variable name (contract 1.1), which is why the files are no longer named after the old short
# names (`VsmCore.glsl.h` -> `KVsmCoreBodyGlsl.glsl`); the only C++ edits are the `#include` PATHs plus one
# `inline const std::string` composition line per assembled source (plan §1.4: C++ composes, `.glsl` holds
# text). The bytes handed to Vulkan are unchanged -- each `.glsl` is byte-identical to the raw-string literal
# that used to sit in the old header.
#
# TYPE: the default `const char*`. Every GENERATED name is only ever concatenated onto a `std::string`, or
# bound to a `const std::string&` (`MahoSandbox` does exactly that with `KVsmPageRasterPackingGlsl`), so
# `const char*` compiles at every call site. The two names whose call sites call `.size()`
# (`KVsmSamplingGlsl`, `KVsmPageRasterPackingGlsl`) are NOT generated: each is a runtime assembly of a
# `std::to_string` prologue plus the `.glsl` text, so both stay `inline const std::string` (plan §0③ / §1.4).
#
# The kernels and their provenance. This NOTE has to stay here instead of inside the files: it is C++
# documentation, and a `.glsl` is frozen GLSL (where a source has a `#version` line it must stay at byte 0,
# which is why the version prologue is assembled in C++). Each entry is `<file>  <what>  (was <old header>;
# <old extraction range>; <UE provenance>)`, i.e. the doc block of the deleted `.glsl.h`, preserved.
#   PUBLIC, reached from consumers through `VirtualShadowMap.Interfaces`:
#     KVsmCoreBodyGlsl.glsl                  the S1 address-space constants, the `R32_UInt` page-table entry
#                                             ABI, the 176 B `VsmProjection` record and the per-page clip
#                                             matrix (no bindings, no `#version`). Composed as the FRAGMENT
#                                             `KVsmCoreFragmentDesc = [<body>][<generated SMRT cotangent line>]`,
#                                             assembled by `AssembleShaderFragment` into `KVsmCoreGlsl` (the
#                                             SMRT constant is generated from the C++ value).
#                                             (was VsmCore.glsl.h; VsmShaders.h:57-174;
#                                             VirtualShadowMapPageAccessCommon.ush:242-248, :69-77)
#     KVsmSamplingBodyGlsl.glsl              the consumer-facing sampling snippet: the page-table SSBO at
#                                             binding 19, the local / clipmap sample paths, the S5 mip rule, the
#                                             S7 SMRT cone and the local light's cone. Composed as the FRAGMENT
#                                             `KVsmSamplingFragmentDesc = [<core>][<body head>][<PAGE TABLE
#                                             declaration>][<body tail>]`, assembled by `AssembleShaderFragment`
#                                             into `KVsmSamplingGlsl` (the consumer API).
#                                             (was VsmSampling.glsl.h; VsmShaders.h:218-722;
#                                             VirtualShadowMapProjectionCommon.ush:102-330,
#                                             VirtualShadowMapSMRTTemplate.ush:26-137,
#                                             VirtualShadowMapProjectionSpot.ush:278-388)
#     KVsmPageMarkingBodyGlsl.glsl           S3 page-marking compute body: the Set 0 bindings,
#                                             `VsmMarkOnePage` (request flags + receiver mask + dilation ring)
#                                             and `main`.
#                                             (was VsmPageMarkingBody.glsl.h; VsmShaders.h:736-895;
#                                             VirtualShadowMapPageMarking.usf:117-141, :381-382, :606-612)
#     KVsmPageRasterVertexBodyGlsl.glsl      S3 page-raster vertex stage, one caster vertex through the page's
#                                             own `WorldToPageClip`; composed as the `constexpr` program desc
#                                             `KVsmPageRasterVertexProgramDesc = [Preamble][<body>]`.
#                                             (was VsmPageRasterVertex.glsl.h; VsmShaders.h:910-922;
#                                             no separate UE entry point)
#     KVsmPageRasterFragmentBodyGlsl.glsl    S3 page-raster fragment stage: `floatBitsToUint(gl_FragCoord.z)`
#                                             into the `R32_UINT` pool; composed as the `constexpr` program desc
#                                             `KVsmPageRasterFragmentProgramDesc = [Preamble][<body>]`.
#                                             (was VsmPageRasterFragment.glsl.h; VsmShaders.h:935-942;
#                                             no separate UE entry point)
#     KVsmPageRasterPackingBodyGlsl.glsl     the `PagesToRaster` page-identity word: the decoded struct and both
#                                             codecs; composed as
#                                             `KVsmPageRasterPackingGlsl = <eight generated masks> + <body>`.
#                                             (was VsmPageRasterPacking.glsl.h; VsmPageRasterPacking.h:223-263;
#                                             VirtualShadowMapPageAccessCommon.ush:330-350)
#     KVsmSmrtEvaluateKernelGlsl.glsl        S7 SMRT evaluation kernel: one shadow factor per receiver pixel.
#                                             Composed as the program
#                                             `KVsmSmrtEvaluateProgramDesc = [Preamble][KVsmSamplingGlsl]
#                                             [<kernel>]`, walked by `AssembleShaderProgram`.
#                                             (was VsmSmrtEvaluateBody.glsl.h; VsmShaders.h:965-1076;
#                                             VirtualShadowMapProjection.usf)
#   PRIVATE (`Private/Shaders/`, reached only from this plugin's own Private headers):
#     KVsmMarkPagesFromPixelsBodyGlsl.glsl   M4-A per-pixel page marking; composed with `#version`, the core and
#                                             the generated `layout(local_size_*)` line.
#                                             (was MarkPagesFromPixels.glsl.h; VsmGpuPageMarkerShaders.h:65-531;
#                                             VirtualShadowMapPageMarking.usf:444-745, helpers :49-158)
#     KVsmBuildPageWorkItemsKernelGlsl.glsl  M4-C build kernel: dispatch args, page clip and draw command per
#                                             page slot; composed with the generated workgroup-size line.
#                                             (was VsmBuildPageWorkItemsBody.glsl.h;
#                                             VsmGpuPageWorkItemsShaders.h:245-318;
#                                             VirtualShadowMapPhysicalPageManagement.usf:773-779, :845)
#     KVsmPageAllocatorBodyGlsl.glsl         M4-B shared prelude: the push-constant block, the seven storage
#                                             buffers and every ported helper. Composed as the FRAGMENT
#                                             `KVsmPageAllocatorPreludeFragmentDesc = [<to_string constants>
#                                             + KVsmPageRasterPackingGlsl][<body head>][<PUSH CONSTANT>]
#                                             [<slice>] x7`, assembled by `AssembleShaderFragment` into
#                                             `KVsmPageAllocatorGlsl` (its eight declarations are parts at their
#                                             positions -- this was the plugin's last marker `find`).
#                                             (was VsmPageAllocator.glsl.h; VsmGpuPageAllocatorShaders.h:107-378;
#                                             VirtualShadowMapPhysicalPageManagement.usf:45-105, 181-254;
#                                             ThreadGroupPrefixSum.ush:30-68)
#     KVsmPageAllocatorClearBodyGlsl.glsl    M4-B kernel 1: clear the page table and the four list counters.
#                                             (was VsmPageAllocatorClearBody.glsl.h;
#                                             VsmGpuPageAllocatorShaders.h:392-415;
#                                             VirtualShadowMapPhysicalPageManagement.usf:574-579, :134-143)
#     KVsmPageAllocatorUpdateBodyGlsl.glsl   M4-B kernel 2: the cross-frame reuse / invalidation pass.
#                                             (was VsmPageAllocatorUpdateBody.glsl.h;
#                                             VsmGpuPageAllocatorShaders.h:444-508;
#                                             VirtualShadowMapPhysicalPageManagement.usf:226-415)
#     KVsmPageAllocatorPackBodyGlsl.glsl     M4-B kernel 3: the single-group exclusive prefix-sum compaction.
#                                             (was VsmPageAllocatorPackBody.glsl.h;
#                                             VsmGpuPageAllocatorShaders.h:524-561;
#                                             VirtualShadowMapPhysicalPageManagement.usf:616-658;
#                                             ThreadGroupPrefixSum.ush:30-68)
#     KVsmPageAllocatorAppendBodyGlsl.glsl   M4-B kernel 4: the two-pass list concatenation.
#                                             (was VsmPageAllocatorAppendBody.glsl.h;
#                                             VsmGpuPageAllocatorShaders.h:580-613;
#                                             VirtualShadowMapPhysicalPageManagement.usf:667-735)
#     KVsmPageAllocatorAllocateBodyGlsl.glsl M4-B kernel 5: pop a free page, publish its page-table entry and
#                                             metadata.
#                                             (was VsmPageAllocatorAllocateBody.glsl.h;
#                                             VsmGpuPageAllocatorShaders.h:638-713;
#                                             VirtualShadowMapPhysicalPageManagement.usf:417-477)
#     KVsmPageTileWorkItemBodyGlsl.glsl      M4-C per-tile work-item mapping (consumer API). Composed as the
#                                             FRAGMENT `KVsmPageTileWorkItemFragmentDesc = [<core>][<tile
#                                             ladder>][<mapping>]`, assembled by `AssembleShaderFragment` into
#                                             `KVsmPageTileWorkItemGlsl`.
#                                             (was VsmPageTileWorkItem.glsl.h;
#                                             VsmGpuPageWorkItemsShaders.h:168-210;
#                                             VirtualShadowMapPhysicalPageManagement.usf:825-857)
#     KVsmPageWorkItemConstantsBodyGlsl.glsl the per-page draw command, the caster range and their codecs;
#                                             composed with the tile ladder's generated constants.
#                                             (was VsmPageWorkItemConstants.glsl.h;
#                                             VsmGpuPageWorkItemsShaders.h:68-116;
#                                             VirtualShadowMapPhysicalPageManagement.usf:823-857)
#     KVsmPageRasterInstancedVertexBodyGlsl.glsl the instanced page-raster vertex stage
#                                             (`PageClip[gl_InstanceIndex]`, no push constant); composed with
#                                             `#version` and the generated storage-buffer binding.
#                                             (was VsmPageRasterInstancedVertex.glsl.h;
#                                             VsmGpuPageWorkItemsShaders.h:352-370; no separate UE entry point)
maho_add_plugin(
	NAME VirtualShadowMap
	TYPE Runtime
	HEADERS
		Public/VirtualShadowMap/IVirtualShadowMap.h
		Public/VirtualShadowMap/VsmTypes.h
		Public/VirtualShadowMap/VsmMath.h
		Public/VirtualShadowMap/VsmShaders.h
		# The one header that includes the PRIVATE generated block headers, owns their splice lists and
		# pins every byte count / slot the C++ mirrors assert (see the file header there).
		Private/VsmShaderBlocks.h
		# The declarative sources of this plugin's GPU parameter blocks. `maho_generate_ubo_layout` turns
		# each one into `GeneratedUboLayout/<Name>.generated.h` (build tree only); listing them here is
		# IDE grouping, the generation is attached by the `maho_generate_ubo_layout(...)` call below.
		#
		# The seven PUBLIC blocks (`VsmMarkingParams`, `VsmPageFlags`, `VsmReceiverMasks`,
		# `VsmProjectionBuffer`, `VsmPageTable`, `VsmSmrtParams`, `VsmRasterPush`) are included and spliced by
		# `Public/VirtualShadowMap/VsmShaders.h`; the twelve private ones by `Private/VsmShaderBlocks.h`.
		Private/Shaders/Blocks/VsmMarkingParams.block
		Private/Shaders/Blocks/VsmPageMarkParams.block
		Private/Shaders/Blocks/VsmPageWorkParams.block
		Private/Shaders/Blocks/VsmSmrtParams.block
		Private/Shaders/Blocks/VsmPageAllocPush.block
		Private/Shaders/Blocks/VsmRasterPush.block
		Private/Shaders/Blocks/VsmPageFlags.block
		Private/Shaders/Blocks/VsmReceiverMasks.block
		Private/Shaders/Blocks/VsmProjectionBuffer.block
		Private/Shaders/Blocks/VsmMarkProjectionTable.block
		Private/Shaders/Blocks/VsmMarkRequestFlags.block
		Private/Shaders/Blocks/VsmPageLists.block
		Private/Shaders/Blocks/VsmPageMeta.block
		Private/Shaders/Blocks/VsmPageTableOut.block
		Private/Shaders/Blocks/VsmPageTablePrev.block
		Private/Shaders/Blocks/VsmRequestFlags.block
		Private/Shaders/Blocks/VsmPagesToRaster.block
		Private/Shaders/Blocks/VsmRasterCount.block
		Private/Shaders/Blocks/VsmPageTable.block
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call at the end of this file). Listed for IDE grouping only.
		Private/Shaders/KVsmMarkPagesFromPixelsBodyGlsl.glsl
		Private/Shaders/KVsmBuildPageWorkItemsKernelGlsl.glsl
		Private/Shaders/KVsmPageAllocatorBodyGlsl.glsl
		Private/Shaders/KVsmPageAllocatorAllocateBodyGlsl.glsl
		Private/Shaders/KVsmPageAllocatorAppendBodyGlsl.glsl
		Private/Shaders/KVsmPageAllocatorClearBodyGlsl.glsl
		Private/Shaders/KVsmPageAllocatorPackBodyGlsl.glsl
		Private/Shaders/KVsmPageAllocatorUpdateBodyGlsl.glsl
		Private/Shaders/KVsmPageRasterInstancedVertexBodyGlsl.glsl
		Private/Shaders/KVsmPageTileWorkItemBodyGlsl.glsl
		Private/Shaders/KVsmPageWorkItemConstantsBodyGlsl.glsl
		Public/VirtualShadowMap/Shaders/KVsmCoreBodyGlsl.glsl
		Public/VirtualShadowMap/Shaders/KVsmPageMarkingBodyGlsl.glsl
		Public/VirtualShadowMap/Shaders/KVsmPageRasterFragmentBodyGlsl.glsl
		Public/VirtualShadowMap/Shaders/KVsmPageRasterPackingBodyGlsl.glsl
		Public/VirtualShadowMap/Shaders/KVsmPageRasterVertexBodyGlsl.glsl
		Public/VirtualShadowMap/Shaders/KVsmSamplingBodyGlsl.glsl
		Public/VirtualShadowMap/Shaders/KVsmSmrtEvaluateKernelGlsl.glsl
	SOURCES
		Private/VirtualShadowMapModule.cpp
		# M4 (`docs/MAHO_M4_VSM_GPU_PIPELINE_EXECUTION_PLAN.md`): the three GPU stages of the UE 5.6
		# page pipeline, each an independent class so a stage can be verified on its own --
		#   - `FVsmGpuPageMarker`    : full-screen 1/4-density pixel page marking (`GeneratePageFlagsFromPixels`);
		#   - `FVsmGpuPageAllocator` : the four-list GPU page allocator (`BuildPageAllocations`);
		#   - `FVsmGpuPageWorkItems` : the page -> 16 tile work-item map + indirect args (`EmitPageToProcess`).
		# They are compiled but NOT yet wired into `VirtualShadowMapModule.cpp`; the wiring is its own step
		# because it has to change the service interface (see the plan's "步骤 4").
		Private/VsmGpuPageMarker.cpp
		Private/VsmGpuPageAllocator.cpp
		Private/VsmGpuPageWorkItems.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		Render.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the eighteen sources above. The `Public/VirtualShadowMap/Shaders/`
# half is included from `Public/VirtualShadowMap/VsmShaders.h` and `VsmPageRasterPacking.h`, so the function
# also exports the build-side include directory through `VirtualShadowMap.Interfaces` -- that is what lets
# `GPUDriven` and `MahoSandbox` resolve `#include "Shaders/KVsmSamplingBodyGlsl.glsl.h"` out of their own
# `-I` list. The `Private/Shaders/` half stays private, exactly like the headers that include it.
maho_embed_shaders(TARGET VirtualShadowMap)

# Generate the C++ + GLSL halves of every GPU parameter block this plugin declares. The `.block` files are
# the SINGLE source of each block's form (`uniform` / `buffer` / `pushconstant`), layout, binding, field list
# and every byte offset: `maho_generate_ubo_layout` emits `K<Prefix>BlockBytes`, the per-field
# `Offset_` / `Span_`, `K<Prefix>Binding` / `Set`, and `K<Prefix>BlockGlsl` -- the declaration itself, every
# member carrying `layout(offset = N)` -- from ONE layout pass, into
# `${CMAKE_CURRENT_BINARY_DIR}/GeneratedUboLayout/` (never the source tree).
#
# The generated directory is exported through `VirtualShadowMap.Interfaces` by that function, which is what
# lets the PUBLIC `VsmShaders.h` include the seven generated headers of the public sources: a consumer
# (`GPUDriven`) compiles `KVsmSamplingGlsl`, so the declarations must be visible from an Interfaces include
# path. `Private/VsmShaderBlocks.h` includes the twelve private ones from the plugin's own `-I`.
maho_generate_ubo_layout(TARGET VirtualShadowMap
	BLOCKS
		Private/Shaders/Blocks/VsmMarkingParams.block
		Private/Shaders/Blocks/VsmPageMarkParams.block
		Private/Shaders/Blocks/VsmPageWorkParams.block
		Private/Shaders/Blocks/VsmSmrtParams.block
		Private/Shaders/Blocks/VsmPageAllocPush.block
		Private/Shaders/Blocks/VsmRasterPush.block
		Private/Shaders/Blocks/VsmPageFlags.block
		Private/Shaders/Blocks/VsmReceiverMasks.block
		Private/Shaders/Blocks/VsmProjectionBuffer.block
		Private/Shaders/Blocks/VsmMarkProjectionTable.block
		Private/Shaders/Blocks/VsmMarkRequestFlags.block
		Private/Shaders/Blocks/VsmPageLists.block
		Private/Shaders/Blocks/VsmPageMeta.block
		Private/Shaders/Blocks/VsmPageTableOut.block
		Private/Shaders/Blocks/VsmPageTablePrev.block
		Private/Shaders/Blocks/VsmRequestFlags.block
		Private/Shaders/Blocks/VsmPagesToRaster.block
		Private/Shaders/Blocks/VsmRasterCount.block
		Private/Shaders/Blocks/VsmPageTable.block)
