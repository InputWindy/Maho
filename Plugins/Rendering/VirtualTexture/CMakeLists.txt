# `VirtualTexture.dll` — the unified SVT + RVT virtual-texturing engine (phase ③ of the VG/VT master plan).
#
# What it owns:
#   - ONE fixed physical atlas (per layer) of `136 x 136` tiles, a multi-mip `R32_UInt` page table per
#     registered virtual texture, and a ring of `CpuToGpu` staging + feedback buffers;
#   - the SVT path: a `.mvtex` archive is addressed ONE TILE AT A TIME through
#     `IVirtualFileSystem::ReadFileRange`, uploaded with the frame-recorded (non-blocking)
#     `IRHICommandList::CopyBufferToTexture`;
#   - the RVT path: a registered `IVirtualTextureBakeProvider` produces pages on the GPU, on demand, and
#     `MarkRegionDirty` re-produces only the pages an edit touched;
#   - GPU feedback driven LRU streaming: a shader appends a page request to a persistently mapped ring,
#     the CPU drains it at the next frame boundary with zero staging and zero `WaitIdle`.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS VirtualTexture.dll`):
#   INTERFACE_DEPS  RHI.Interfaces      (`Public/VirtualTexture/IVirtualTexture.h` names `FRHITextureHandle`
#                                        / `FRHIBufferHandle` / `IRHICommandList`: header-only, no `.lib`)
#                   Render.Interfaces   (`IRenderFeature` / `IRDGBuilder` in the Private sources only)
#                   Math                (a consumer of this header very likely works in engine vectors)
#   PRIVATE_DEPS    VFS.Interfaces      (the `.mvtex` tile read; `VFS.dll` is resolved at RUN time through
#                                        `Maho::GetVFS()`, never at link time)
#                   Log.Interfaces      (the log macros resolve through the service registry)
#                   Diag.Interfaces     (Wave 0 / W0-5: `Diag/IDiag.h` is header-only and every counter
#                                        call goes through `Maho::MahoDiagAdd` / `MahoDiagSet` /
#                                        `MahoDiagWarnThrottled`, which null-check the anonymous service
#                                        probe -- so `VirtualTexture.dll` still installs, streams and
#                                        telemetries NOTHING in a process that never loads `Diag.dll`)
#                   StreamingCore.Interfaces
#                                       (Wave 2 / W2-4, VT-07: `StreamingCore/PageAllocator.h` is the shared
#                                        B4 bottom -- `FBinaryHeapPageAllocator` (binary-heap LRU, the
#                                        15-frame hysteresis band, LockPage/UnlockPage, pinned roots) and
#                                        `FResidencyRegulator` (the closed-loop `GlobalMipBias`). It is
#                                        HEADER-ONLY: this target gains include paths, never a
#                                        `StreamingCore.lib`, so `dumpbin /DEPENDENTS` stays
#                                        MahoCore + CRT + KERNEL32 and the plugin still installs with no
#                                        `StreamingCore.dll` in the process)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# `Diag.Interfaces` / `StreamingCore.Interfaces` are PRIVATE dependencies on purpose: no `Public/` header
# names a `Diag` or a `StreamingCore` symbol, so neither layer can leak into a consumer's include path or
# link line.
#
# `StreamingCore` is configured BEFORE this directory in `Plugins/CMakeLists.txt` (it sits right after
# `Render`), so naming its header-only `.Interfaces` target here is a forward reference the configure order
# already satisfies.
#
# Independence red line: this target names NO `NanoMesh` / `GPUDriven` interface and its sources include
# no such header. The virtual-GEOMETRY plugins are equally blind to this one, so the two mechanisms can be
# installed, hot-reloaded and uninstalled in any combination.
#
# `RHI` / `Render` are configured BEFORE this directory in `Plugins/CMakeLists.txt`, so naming their
# header-only `.Interfaces` targets here is a forward reference the configure order already satisfies.
#
# GLSL SOURCE SEPARATION (S5, docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md Appendix A):
# the three snippets this plugin publishes are pure `.glsl` files (UTF-8, LF) and
# `maho_embed_shaders(TARGET VirtualTexture)` below generates `Shaders/<VarName>.glsl.h` into the build tree
# at build time. The file stem IS the C++ variable name (contract 1.1), so the files carry the `K` names now
# (`VirtualTextureSample.glsl.h` -> `KVirtualTextureSampleGlsl.glsl`); the only C++ edit is the `#include`
# PATH, and no call site changed. Every `.glsl` is byte-identical to the raw-string literal(s) that used to
# sit in the old header -- the two snippets that were split into adjacent literals for MSVC C2026
# (`KVirtualTextureSampleGlsl`, 25 306 B) are now ONE file that the build step re-splits at line ends.
#
# TYPE: the default `const char*`, which is also what the deleted headers declared. The two sized-string
# proofs (`KVTPageTableRasterGlslView`, `KVTAdaptiveLookupGlslView`) build a `std::string_view` FROM the
# pointer, and every consumer either appends it to a `std::string` or passes it to a `std::string_view`
# parameter, so nothing needed `std::string_view` here.
#
# The snippets and their provenance (the doc blocks of the deleted `.glsl.h`, preserved):
#   KVirtualTextureSampleGlsl.glsl  the standard SVT/RVT sampling snippet: page-table decode, address-mode
#                                   fold, mip selection, anisotropic tap ladder, feedback decimation and the
#                                   three sampling entry points.
#                                   (was VirtualTextureSample.glsl.h; IVirtualTexture.h:1929-2427;
#                                   VirtualTextureCommon.ush:61-78, :103-156, :262-291, :815-820, :932-979)
#   KVTAdaptiveLookupGlsl.glsl      the adaptive-VT indirection lookup: the packed decode,
#                                   `VTApplyAdaptivePageTableEntry` and the `VTSampleAdaptivePageTable` driver
#                                   (CPU twin `VTResolveAdaptiveAddress`).
#                                   (was VTAdaptiveLookup.glsl.h; VirtualTextureAdaptive.h:932-1006;
#                                   VirtualTextureCommon.ush:294-325, packed decode :159-208)
#   KVTPageTableRasterGlsl.glsl     the page-table painter raster kernel: one invocation owns one update
#                                   rectangle, one or two words per texel (`#define KVT_TABLE_WORDS` variant).
#                                   (was VTPageTableRaster.glsl.h; IVirtualTexture.h:2453-2534;
#                                   PageTableUpdate.usf:21-110)
maho_add_plugin(
	NAME VirtualTexture
	TYPE Runtime
	HEADERS
		Public/VirtualTexture/IVirtualTexture.h
		Public/VirtualTexture/VirtualTextureCodec.h
		# Wave 3 / W3-3. Both are PRIVATE headers on purpose: neither names an RHI type beyond the value
		# handles the public header already exposes, so neither can leak into a consumer's include path.
		#   - `VirtualTexturePageMap.h`   : the Morton sort key + `EqualRange` painter expansion (VT-03 深化)
		#   - `VirtualTextureAllocator.h` : the quadtree shared page-table address space (VT-13 / VT-R14)
		Public/VirtualTexture/VirtualTexturePageMap.h
		Public/VirtualTexture/VirtualTextureAllocator.h
		# Wave 2C / W2C.4. Both are included BY `IVirtualTexture.h`, so they cost a consumer nothing extra
		# (one include path, no new link line) and both are pure value headers:
		#   - `VirtualTexturePhysicalFormat.h` : `EVirtualTexturePhysicalFormatType`, the 4x4 block
		#     geometry, `ResolvePhysicalPoolRhiFormat` (the single W2C.3 `ERHIFormat` seam), the residency
		#     byte budget and the CPU block-level page store;
		#   - `VirtualTextureAdaptive.h`       : the adaptive-VT indirect page table (sparse 64k^2 worlds),
		#     `VTResolveAdaptiveAddress` and the `KVTAdaptiveLookupGlsl` shader twin.
		Public/VirtualTexture/VirtualTexturePhysicalFormat.h
		Public/VirtualTexture/VirtualTextureAdaptive.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call at the end of this file). Listed for IDE grouping only.
		Public/VirtualTexture/Shaders/KVirtualTextureSampleGlsl.glsl
		Public/VirtualTexture/Shaders/KVTAdaptiveLookupGlsl.glsl
		Public/VirtualTexture/Shaders/KVTPageTableRasterGlsl.glsl
		# The declarative sources of this plugin's THREE parameter blocks: the page-table raster kernel's
		# update-list storage buffer and push-constant range, plus the sampling snippet's feedback ring.
		# `maho_generate_ubo_layout` (see the call below) turns each into
		# `GeneratedUboLayout/<Name>.generated.h`; listed here for IDE grouping only.
		Private/Shaders/Blocks/VTUpdateList.block
		Private/Shaders/Blocks/VTPageTableRasterPush.block
		Private/Shaders/Blocks/VTFeedbackRing.block
	SOURCES
		Private/VirtualTextureModule.cpp
	INTERFACE_DEPS
		RHI.Interfaces
		Render.Interfaces
		Math
	PRIVATE_DEPS
		VFS.Interfaces
		Log.Interfaces
		Diag.Interfaces
		StreamingCore.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the three snippets above. All three live under
# `Public/VirtualTexture/Shaders/` and are included from `Public/` headers, so the function also exports the
# build-side include directory through `VirtualTexture.Interfaces` -- that is what lets `MahoSandbox`,
# `RHIDemo` and the terrain consumer resolve `#include "Shaders/KVirtualTextureSampleGlsl.glsl.h"`.
maho_embed_shaders(TARGET VirtualTexture)

# Generate ONE `GeneratedUboLayout/<Name>.generated.h` per parameter block of this plugin, from ONE
# layout pass each (std430 for both the `buffer` blocks and the `pushconstant` one):
#
#   VTUpdateList            `layout(std430, set = 0, binding = 12) readonly buffer VTUpdateList`
#                           -> `KVTUpdateListBinding` / `KVTUpdateListSet` /
#                              `KVTUpdateListOffset_Updates` / `KVTUpdateListBlockBytes` (0: the
#                              runtime array starts at byte 0) / `KVTUpdateListBlockGlsl`
#   VTPageTableRasterPush   `layout(push_constant, std430) uniform VTPageTableRasterPush`
#                           -> `KVTRasterPushOffset_<Field>` per word and `KVTRasterPushBlockBytes`, which
#                              IS the `VkPushConstantRange::size` (16) -- no `sizeof` recomputes it
#   VTFeedbackRing          `layout(std430, set = 0, binding = 12) buffer VTFeedbackRing`
#                           -> `KVTFeedbackRingBinding` / `KVTFeedbackRingSet` /
#                              `KVTFeedbackRingOffset_Feedback` / `KVTFeedbackRingBlockBytes` (0: the
#                              ring is ONE runtime-sized `uint` array) / `KVTFeedbackRingBlockGlsl`
#
# There is exactly ONE `.block` per declaration and NO hand-written copy of either left:
# `Public/VirtualTexture/Shaders/KVTPageTableRasterGlsl.glsl` carries two `//@MAHO_UBO_BLOCK@` markers
# where its two declarations used to sit, and `SpliceVTPageTableRasterBlocks`
# (`Public/VirtualTexture/IVirtualTexture.h`) replaces them IN DECLARATION ORDER when the module assembles
# the kernel -- the same header `static_assert`s that the count is exactly 2, so a marker lost or
# duplicated at edit time is a BUILD failure, not a `glslang` error on the first frame.
#
# The build-side directory is added PRIVATE (this plugin compiles the block's users) AND exported through
# `VirtualTexture.Interfaces` by the generator itself, which is what matters here: `IVirtualTexture.h` is a
# PUBLIC header and it includes all three generated headers, so `MahoSandbox` / `RHIDemo` / the terrain
# consumer need that include path to compile the header at all.
#
# `KVirtualTextureSampleGlsl`'s `VTFeedbackRing` SSBO is the THIRD block and the first one that belongs to
# the PUBLISHED snippet rather than to a kernel of this plugin. That snippet is spliced OUTSIDE this
# plugin (`Samples/RHIDemo/Main.cpp` appends it to two kernels), so the splice ships WITH the snippet:
# `SpliceVTSampleBlocks` (`Public/VirtualTexture/IVirtualTexture.h`) replaces the ONE marker
# `KVirtualTextureSampleGlsl.glsl` keeps where its hand-written ring used to sit, and that header
# `static_assert`s `CountVTUboBlockMarkers(KVirtualTextureSampleGlsl) == 1u`, so an unspliced snapshot
# (a marker lost, or the declaration restored by hand) is a BUILD failure instead of a `glslang` error
# on the first frame that samples a virtual texture.
maho_generate_ubo_layout(TARGET VirtualTexture
	BLOCKS
		Private/Shaders/Blocks/VTUpdateList.block
		Private/Shaders/Blocks/VTPageTableRasterPush.block
		Private/Shaders/Blocks/VTFeedbackRing.block)
