# `StreamingCore.dll` -- Wave 1 (milestone M2) shared base: the four Pure-Mechanism bottoms every AAA
# closed loop in the engine stands on, in ONE lightweight plugin:
#
#   [B2] `ShaderBindingRegistry.h` -- the engine-wide (PassScope, Set, Binding, DescriptorType, Owner,
#        AbiVersion, sizeof) table, the frozen Set 0 20-slot class check, the ABI-mismatch gate a PSO
#        creation must pass, and `FSceneGlobalBindingsUbo` (BDA pointers + bindless indices in ONE block,
#        which is what keeps Set 0 from ever overflowing).
#   [B3] `StreamingFeedback.h`    -- the 3-dword request protocol + quantizer (UE `NaniteStreaming.ush`),
#        the 64-bit 6-dimension sort key (UE `VirtualTextureShared.h`), the zero-allocation open-addressing
#        unique page list (UE `UniquePageList.h`), the GPU MurmurMix + `atomicCompSwap` compaction GLSL
#        (UE `GPUFeedbackCompaction.usf`) and the 4-deep epoch-gated readback ring
#        (UE `NaniteStreamingManager.cpp`).
#   [B4] `PageAllocator.h`        -- the binary-heap LRU pool + the 15-frame hysteresis + lock / pinned
#        root (UE `TexturePagePool.cpp`), the double-bit + single-pass `CompactLRU` variant
#        (UE `NaniteStreamingManager.cpp`) and the closed-loop residency regulator
#        (UE `VirtualTexturePhysicalSpace.cpp`).
#   [B5] `InstanceTable.h`        -- the ONE SoA GPUScene instance table (32 B bounds + 64 B meta + 64 B
#        custom data), the explicit 20/24-bit id budget (UE `SceneDefinitions.h`), the packed `.w`
#        metadata lanes (UE `DistanceFieldLightingShared.ush`) and the pow2 delta-scatter uplink.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS StreamingCore.dll`):
#   INTERFACE_DEPS  Math             (`Public/StreamingCore/InstanceTable.h` describes transforms; the
#                                      header stays free of `Math` types on purpose -- a plain
#                                      `float[3][4]` ABI is what a GPU struct needs)
#                   RHI.Interfaces    (`FRHIBufferHandle` / `IRHI` / the frozen Set 0 constants in the GPU
#                                      half and in the readback ring: header-only, so `RHI.dll` is reached at
#                                      RUN time through `Maho::GetRHI()`, never at link time)
#                   Render.Interfaces (`IRenderService` / `IRHICommandList` recording in `Public/` headers)
#   PRIVATE_DEPS    Log.Interfaces    (the module's log macros resolve through the service registry)
#                   Diag.Interfaces   (W0-1 telemetry: `MahoDiagAdd` / `MahoDiagWarnThrottled` are
#                                      header-only null-checking wrappers, so `Diag.dll` is reached through
#                                      `Maho::GetDiagService()` at RUN time and NEVER linked -- the plugin
#                                      still installs and runs with no Diag.dll present)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SurfaceCache` /
# `SpatialAccel` / `VoxelSDF` / `Material` interface and its sources include no such header. Every one of
# those mechanisms is a CONSUMER: it links the header-only `StreamingCore.Interfaces` target and resolves
# `Maho::GetStreamingCore()` at run time, so the whole plugin disappears from the process (and every
# consumer keeps its private header-only copy of the four bases) when this DLL is not installed.
#
# No private thread pool: the GPU half records into the CALLER's command list, and nothing here submits,
# waits or spins. The only synchronization primitive is the mutex inside `TUniquePageList`, which exists
# because the CPU producer side is genuinely multi-threaded (task-system workers), not to replace the
# engine's task system.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory in `Plugins/CMakeLists.txt` (it sits
# right after `Render` and before `Material`, exactly as the Wave 1 plan requires), so naming their
# header-only `.Interfaces` targets here is a forward reference the configure order already satisfies.
#
# GLSL SOURCE SEPARATION (S4, docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md):
# the seven kernels / snippets below are pure `.glsl` files under `Public/StreamingCore/Shaders/`, and
# `maho_embed_shaders(TARGET StreamingCore ...)` generates `Shaders/<VarName>.glsl.h` into the build tree
# at build time. They are reached from `Public/` headers, so the function also exports that build-side
# include directory through `StreamingCore.Interfaces` -- that is what lets a consumer (e.g. `VoxelSDF`,
# which includes `<StreamingCore/StreamingFeedback.h>`) resolve `#include "Shaders/..."` from its own `-I`
# list.
#
# The C++ side stays as it was: `StreamingCoreModule.cpp` builds each stage as
# `std::string("#version 450\n") + KStreamingPriorityGlsl + <the kernel>`, which is why this target keeps
# the DEFAULT generated type `const char*` (`std::string + std::string_view` does not compile: the
# `std::string` constructor from `string_view` is explicit). No call site uses
# `.find`/`.rfind`/`.substr`/`.size`. The only C++ edit is the `#include` PATH in `InstanceTable.h`,
# `ShaderBindingRegistry.h` and `StreamingFeedback.h`, which moves from the old short names
# (`"Shaders/InstanceScatter.glsl.h"`) to the variable names (`"Shaders/KInstanceScatterGlsl.glsl.h"`)
# because contract 1.1 makes the file stem the variable name. No consuming statement changed.
#
# The kernels and their provenance (this NOTE has to stay here: the module prepends `#version 450`, and
# three of these are declaration-only fragments with no `#version` of their own). The file stem IS the
# C++ variable name (contract 1.1).
#   KInstanceMetaGlsl.glsl            the sanctioned GLSL accessors for the packed instance records
#                                     (was InstanceTable.h:816-837; Maho-only).
#   KInstanceScatterGlsl.glsl         the delta-scatter kernel: one thread per dirty row writes three
#                                     resident SSBO rows (InstanceTable.h:845-925).
#   KSceneGlobalBindingsUboGlsl.glsl  GLSL twin of `FSceneGlobalBindingsUbo` (std140, 80 bytes)
#                                     (ShaderBindingRegistry.h:743-760).
#   KStreamingPriorityGlsl.glsl       the shared priority/protocol prelude: the exact CPU formula in GLSL
#                                     (StreamingFeedback.h:700-721).
#   KStreamingFeedbackProduceGlsl.glsl the FEEDER kernel: `ThreadCount` pixels -> `ThreadCount` requests
#                                     (StreamingFeedback.h:728-772).
#   KStreamingFeedbackCompactionGlsl.glsl the COMPACTION kernel: MurmurMix + open addressing +
#                                     `atomicCompSwap` (StreamingFeedback.h:786-897;
#                                     `GPUFeedbackCompaction.usf:158-175`).
#   KStreamingFeedbackFinalizeGlsl.glsl the FINALIZE kernel: one bucket per thread -> a compact unique
#                                     request array (StreamingFeedback.h:909-968).
#
# GPU PARAMETER BLOCKS: the `.glsl` no longer declares any of them. Every `layout(std430, ...) buffer` and
# every `layout(push_constant) uniform` this plugin used to spell by hand now lives in ONE `.block` file
# under `Public/StreamingCore/Shaders/Blocks/`, and each `.glsl` keeps a `//@MAHO_UBO_BLOCK@` line exactly
# where its declaration used to be (`KStreamingPriorityGlsl` declares no block and carries no marker).
# `maho_generate_ubo_layout` below emits, from ONE layout pass per block,
# `<build>/Plugins/StreamingCore/GeneratedUboLayout/<Name>.generated.h`:
#
#   K<Prefix>BlockBytes                  the block's size. For a push constant this IS the
#                                        `VkPushConstantRange::size`; for a storage block it is the fixed
#                                        header (0 B here -- every one of them is a single runtime array)
#   K<Prefix>Offset_/Span_<Field>        per-member byte offset / span
#   K<Prefix>Binding / Set               the descriptor slot, for the 11 storage blocks
#   K<Prefix>BlockGlsl                   the GLSL declaration, every member carrying `layout(offset = N)`
#
# Four push constants (16 B each, std430): `StreamingProducePush`, `StreamingCompactionPush`,
# `StreamingFinalizePush`, `InstanceScatterPush` -- mirrored by `FFeedbackProducePushConstants`,
# `FFeedbackCompactionPushConstants`, `FFeedbackFinalizePushConstants`,
# `FInstanceScatterPushConstants`, each of which pins every field with `offsetof` and its `sizeof` against
# the generated `K<Prefix>BlockBytes`.
# Eleven storage blocks over eight buffers (one declaration per ACCESS qualifier): the request array
# (`StreamingProduceOutput` writeonly / `StreamingHashInput` readonly / `StreamingFinalizeInput` readonly),
# the hash table (`StreamingHashTable` read-write / `StreamingFinalizeTable` readonly), the stats +
# compact buffer (`StreamingHashStats` / `StreamingFinalizeOutput`) and the scatter pass's four outputs
# (`InstanceScatterRows` / `InstanceBoundsTable` / `InstanceMetaTable` / `InstanceCustomTable`).
# `Private/StreamingCoreShaderBlocks.h` splices them in file order and proves -- with `static_assert` --
# that every declaration of one buffer lands on one Set 0 slot, that the four slots are `base + 0 .. + 3`,
# and that each pipeline descriptor declares exactly as many storage slots as its kernel declares blocks.
maho_add_plugin(
	NAME StreamingCore
	TYPE Runtime
	HEADERS
		Public/StreamingCore/ShaderBindingRegistry.h
		Public/StreamingCore/StreamingFeedback.h
		Public/StreamingCore/PageAllocator.h
		Public/StreamingCore/InstanceTable.h
		Public/StreamingCore/IStreamingCore.h
		# The ONE splice of the generated GPU blocks (see the NOTE above). Private: the generated headers
		# are reached from the two public headers that own the push-constant mirrors, and from this one.
		Private/StreamingCoreShaderBlocks.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only.
		Public/StreamingCore/Shaders/KInstanceMetaGlsl.glsl
		Public/StreamingCore/Shaders/KInstanceScatterGlsl.glsl
		Public/StreamingCore/Shaders/KSceneGlobalBindingsUboGlsl.glsl
		Public/StreamingCore/Shaders/KStreamingFeedbackCompactionGlsl.glsl
		Public/StreamingCore/Shaders/KStreamingFeedbackFinalizeGlsl.glsl
		Public/StreamingCore/Shaders/KStreamingFeedbackProduceGlsl.glsl
		Public/StreamingCore/Shaders/KStreamingPriorityGlsl.glsl
		# The declarative sources of the fifteen GPU blocks (4 push constants + 11 storage blocks). The
		# generation is attached by the `maho_generate_ubo_layout(...)` call at the bottom of this file;
		# HEADERS is IDE grouping only, exactly like the `.glsl` list above.
		Public/StreamingCore/Shaders/Blocks/StreamingProducePush.block
		Public/StreamingCore/Shaders/Blocks/StreamingCompactionPush.block
		Public/StreamingCore/Shaders/Blocks/StreamingFinalizePush.block
		Public/StreamingCore/Shaders/Blocks/InstanceScatterPush.block
		Public/StreamingCore/Shaders/Blocks/StreamingProduceOutput.block
		Public/StreamingCore/Shaders/Blocks/StreamingHashInput.block
		Public/StreamingCore/Shaders/Blocks/StreamingHashTable.block
		Public/StreamingCore/Shaders/Blocks/StreamingHashStats.block
		Public/StreamingCore/Shaders/Blocks/StreamingFinalizeInput.block
		Public/StreamingCore/Shaders/Blocks/StreamingFinalizeTable.block
		Public/StreamingCore/Shaders/Blocks/StreamingFinalizeOutput.block
		Public/StreamingCore/Shaders/Blocks/InstanceScatterRows.block
		Public/StreamingCore/Shaders/Blocks/InstanceBoundsTable.block
		Public/StreamingCore/Shaders/Blocks/InstanceMetaTable.block
		Public/StreamingCore/Shaders/Blocks/InstanceCustomTable.block
	SOURCES
		Private/StreamingCoreModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		Render.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
		Diag.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the seven snippets above. `TYPE` is deliberately left at its
# default (`const char*`): `StreamingCoreModule.cpp` concatenates the priority prelude onto a `std::string`
# and passes each kernel through `StreamingCoreDetail::BuildKernelSource` (which returns `std::string`, so
# the embedded type has to be one the `std::string_view` parameter accepts unchanged).
maho_embed_shaders(TARGET StreamingCore)

# ── The fifteen GPU parameter blocks: ONE declarative source each, generated at build time ───────────
#
# Everything a GPU block needs is stated once, in its `.block`: the form (`pushconstant` / `buffer`), the
# memory layout (std430, implied by both forms), the Set 0 binding, the access qualifier, the members and
# their order. The generated header carries BOTH halves -- the C++ constants and the GLSL text -- from ONE
# layout pass, so the two sides read the same numbers by construction rather than by agreement:
#
#   * the push-constant ranges (`FRHIComputePipelineDesc::PushConstantBytes`) and the sizes the dispatches
#     push (`IRHICommandList::PushComputeConstants`) are `K<Prefix>BlockBytes`; neither is recomputed;
#   * the storage slots the descriptor-set registration publishes (`RegisterEngineBindings`) are
#     `K<Prefix>Binding`; the generated GLSL declares the same literal, so no binding number is copied;
#   * every member of every C++ mirror struct is pinned with `static_assert(offsetof(...) == K...Offset_...)`,
#     which turns a reordering / a widened type into a BUILD failure in every translation unit that
#     includes the header -- not a lane reading a field the CPU never wrote.
#
# There is no `.glsl` split anywhere: each kernel keeps the `//@MAHO_UBO_BLOCK@` line its declaration used
# to occupy, and `Maho::StreamingCoreDetail::BuildKernelSource` splices the generated text there at
# source-assembly time (the marker count of every kernel is a `static_assert`).
#
# The generated headers land in `${CMAKE_CURRENT_BINARY_DIR}/GeneratedUboLayout/` only; the directory is
# exported through `StreamingCore.Interfaces` because `StreamingFeedback.h` and `InstanceTable.h` are
# PUBLIC headers and they include the generated push-constant halves.
maho_generate_ubo_layout(TARGET StreamingCore
	BLOCKS
		Public/StreamingCore/Shaders/Blocks/StreamingProducePush.block
		Public/StreamingCore/Shaders/Blocks/StreamingCompactionPush.block
		Public/StreamingCore/Shaders/Blocks/StreamingFinalizePush.block
		Public/StreamingCore/Shaders/Blocks/InstanceScatterPush.block
		Public/StreamingCore/Shaders/Blocks/StreamingProduceOutput.block
		Public/StreamingCore/Shaders/Blocks/StreamingHashInput.block
		Public/StreamingCore/Shaders/Blocks/StreamingHashTable.block
		Public/StreamingCore/Shaders/Blocks/StreamingHashStats.block
		Public/StreamingCore/Shaders/Blocks/StreamingFinalizeInput.block
		Public/StreamingCore/Shaders/Blocks/StreamingFinalizeTable.block
		Public/StreamingCore/Shaders/Blocks/StreamingFinalizeOutput.block
		Public/StreamingCore/Shaders/Blocks/InstanceScatterRows.block
		Public/StreamingCore/Shaders/Blocks/InstanceBoundsTable.block
		Public/StreamingCore/Shaders/Blocks/InstanceMetaTable.block
		Public/StreamingCore/Shaders/Blocks/InstanceCustomTable.block)
