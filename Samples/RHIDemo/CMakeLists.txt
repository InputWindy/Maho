# End-to-end verification executable for the Step 2.2 RHI plugin (plus the S1.1 / S2.2 render + GPU
# baseline slices it now covers).
#
# It links NO plugin DLL: only the anonymous-host runtime (`MahoRuntime`) and header-only interface
# targets. `RHI` / `Platform` / `Config` / `Log` / `Render` reach it exclusively through
# `Maho::GetService<T>()` at runtime, so the PE import table of MahoRHIDemo.exe can never contain
# RHI.dll or Render.dll (verified with `dumpbin /DEPENDENTS`).
add_executable(MahoRHIDemo
	Private/Main.cpp
	# GLSL sources: pure `.glsl`, embedded at build time into `Shaders/<VarName>.glsl.h` by the
	# `maho_embed_shaders` call below. Listed for IDE grouping only: never a translation unit.
	Private/Shaders/KAtmosphereProbeBody.glsl
	Private/Shaders/KBake2Glsl.glsl
	Private/Shaders/KBakeGlsl.glsl
	Private/Shaders/KBvhProbeBodyGlsl.glsl
	Private/Shaders/KCloudProbeBodyGlsl.glsl
	Private/Shaders/KComputeShaderGlsl.glsl
	Private/Shaders/KFoliageProbeBodyGlsl.glsl
	Private/Shaders/KFullscreenVertexGlsl.glsl
	Private/Shaders/KGpuDrivenBindlessGlsl.glsl
	Private/Shaders/KGpuDrivenFullscreenVertexGlsl.glsl
	Private/Shaders/KGpuDrivenIndirectDispatchGlsl.glsl
	Private/Shaders/KGpuDrivenSolidGreenGlsl.glsl
	Private/Shaders/KMaterialProbeGlsl.glsl
	Private/Shaders/KRvtBakeProviderGlsl.glsl
	Private/Shaders/KSampleFragmentGlsl.glsl
	Private/Shaders/KSeabedFragmentGlsl.glsl
	Private/Shaders/KSeabedGlsl.glsl
	Private/Shaders/KSpatialBvhRayProbeBody.glsl
	Private/Shaders/KStep0IntegerFragmentGlsl.glsl
	Private/Shaders/KStep0IntegerVertexGlsl.glsl
	Private/Shaders/KStep0ReadbackGlsl.glsl
	Private/Shaders/KStorageFormatShaderGlsl.glsl
	Private/Shaders/KSurfaceCacheProbeBody.glsl
	Private/Shaders/KSurfaceCacheSkyProbeBody.glsl
	Private/Shaders/KTexture3DReadbackGlsl.glsl
	Private/Shaders/KTexture3DWriteGlsl.glsl
	Private/Shaders/KTextureCubeReadbackGlsl.glsl
	Private/Shaders/KVoxelSdfClipmapProbeBody.glsl
	Private/Shaders/KVoxelSdfProbeBody.glsl
	Private/Shaders/KVoxelSdfWave3ProbeBody.glsl
	Private/Shaders/KVtProbeMainGlsl.glsl
	Private/Shaders/KVtProbePreludeGlsl.glsl
	Private/Shaders/KVtReadbackProbeBodyGlsl.glsl
	Private/Shaders/KWave2ParityBody.glsl
)

# ── GLSL sources (pure `.glsl`, embedded at BUILD time)
#    Contract + pitfalls: docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md §1 and Appendix A.
#
# Each kernel is now a real shader source file under `Private/Shaders/`, with `#version ...` at byte 0
# wherever the legacy literal carried one (a few are BODIES appended to a shared snippet, exactly as
# before -- they are fragments, not standalone shaders, and stay that way byte for byte).
# `maho_embed_shaders` regenerates `Shaders/<VarName>.glsl.h` in the build tree from these files,
# holding the SAME BYTES, so the C++ changed only by the `#include` path (plus, where a site sat inside
# a function or a struct, one statement that binds the legacy name to the embedded variable).
#
# The file stem IS the C++ variable name (contract 1.1). The legacy `/// @file / @brief / 原文件:行号`
# block lives HERE and not inside the `.glsl`: the embedded bytes are the frozen shader text, and a
# leading comment would push `#version` off byte 0.
#
#   KAtmosphereProbeBody.glsl                The probe kernel: samples every LUT the plugin baked and grades the composed answer.
#                                            was Samples/RHIDemo/Private/Main.cpp:10949-10995; legacy declaration `constexpr const char* KAtmosphereProbeBody`; UE provenance: none recorded above the original definition.
#   KBakeGlsl.glsl                           The `P3.6b` RVT bake kernel `FDemoBakeProvider` runs: paint one `136 x 136` page slot (border
#                                            included) flat, per-mip shaded so a mip-0 pixel is provably distinct from its fallback.
#                                            was Samples/RHIDemo/Private/Main.cpp:7873-7902; legacy declaration `const std::string BakeGlsl`; UE provenance: none recorded above the original definition.
#   KBake2Glsl.glsl                          The `W0-5 / VT-05` RVT bake kernel: paint one page slot flat with the pushed colour, the kernel the
#                                            500-page bake queue is proven with.
#                                            was Samples/RHIDemo/Private/Main.cpp:8244-8269; legacy declaration `const std::string BakeGlsl`; UE provenance: none recorded above the original definition.
#   KGpuDrivenBindlessGlsl.glsl              The Set 1 Bindless consumer: two pushed slot indices, two solid 4x4 textures.
#                                            was Samples/RHIDemo/Private/Main.cpp:2733-2747; legacy declaration `static constexpr std::string_view BindlessFragment`; UE provenance: none recorded above the original definition.
#   KComputeShaderGlsl.glsl                  The `B4` compute ceiling kernel whose offline `glslc` output is `KComputeShaderSpirv`: two SSBOs, a
#                                            storage image, push constants, a buffer barrier and a copy into the host-visible readback buffer.
#                                            was Samples/RHIDemo/Private/Main.cpp:255-282; legacy declaration `constexpr const char* KComputeShaderGlsl`; UE provenance: none recorded above the original definition.
#   KFullscreenVertexGlsl.glsl               Fullscreen-triangle vertex stage (no vertex buffer, no vertex attributes).
#                                            was Samples/RHIDemo/Private/Main.cpp:444-456; legacy declaration `constexpr const char* KFullscreenVertexGlsl`; UE provenance: none recorded above the original definition.
#   KGpuDrivenFullscreenVertexGlsl.glsl      A fullscreen triangle generated from `gl_VertexIndex` (no vertex buffer is needed).
#                                            was Samples/RHIDemo/Private/Main.cpp:2698-2705; legacy declaration `static constexpr std::string_view FullscreenVertex`; UE provenance: none recorded above the original definition.
#   KGpuDrivenIndirectDispatchGlsl.glsl      256 invocations' worth of work, dispatched INDIRECTLY (local_size 64 x 4 groups).
#                                            was Samples/RHIDemo/Private/Main.cpp:2718-2730; legacy declaration `static constexpr std::string_view IndirectDispatchCompute`; UE provenance: none recorded above the original definition.
#   KMaterialProbeGlsl.glsl                  The material probe kernel: the `#version 460` source `GetMaterialProbeGlsl()` returns, which copies
#                                            one LINEAR HDR texel per pixel into an SSBO for CPU readback.
#                                            was Samples/RHIDemo/Private/Main.cpp:16170-16193; legacy declaration `const char* GetMaterialProbeGlsl()`; UE provenance: none recorded above the original definition.
#   KBvhProbeBodyGlsl.glsl                   The `P3.7` BVH probe: `Maho::KSpatialBvhGlsl` + the dispatch body that runs one exact nearest-hit
#                                            ray query per lane and writes the hit census.
#                                            was Samples/RHIDemo/Private/Main.cpp:8430-8515; legacy declaration `const std::string ProbeGlsl`; UE provenance: none recorded above the original definition.
#   KVtReadbackProbeBodyGlsl.glsl            The RVT read-back probe: the page-table / physical-atlas sampler declarations,
#                                            `Maho::KVirtualTextureSampleGlsl`, then the `main()` that samples one baked page.
#                                            was Samples/RHIDemo/Private/Main.cpp:12803-12839; legacy declaration `const std::string ProbeGlsl`; UE provenance: none recorded above the original definition.
#   KFoliageProbeBodyGlsl.glsl               The `P4.6` foliage probe: reads the indirect args, the interaction field and the frame's colour
#                                            target, and writes a GpuToCpu census.
#                                            was Samples/RHIDemo/Private/Main.cpp:14957-15028; legacy declaration `const std::string ProbeGlsl`; UE provenance: none recorded above the original definition.
#   KCloudProbeBodyGlsl.glsl                 The `P4.7` cloud probe: the per-frame census, the shadow extrema and the noise oracle.
#                                            was Samples/RHIDemo/Private/Main.cpp:15538-15638; legacy declaration `const std::string ProbeGlsl`; UE provenance: none recorded above the original definition.
#   KSampleFragmentGlsl.glsl                 Fragment stage: samples Set 0 slot 0 (binding 4) AND reads Set 0 SSBO slot 0 (binding 12).
#                                            was Samples/RHIDemo/Private/Main.cpp:495-514; legacy declaration `constexpr const char* KSampleFragmentGlsl`; UE provenance: none recorded above the original definition.
#   KSeabedGlsl.glsl                         The `P4.5` seabed vertex stage: one push-constant view-projection, the world position forwarded.
#                                            was Samples/RHIDemo/Private/Main.cpp:14197-14211; legacy declaration `const std::string SeabedGlsl`; UE provenance: none recorded above the original definition.
#   KSeabedFragmentGlsl.glsl                 The `P4.5` seabed fragment stage: the headland colour above the mean surface, a warm sand bed below
#                                            it (the fixture the water fragment stage composits over).
#                                            was Samples/RHIDemo/Private/Main.cpp:14213-14239; legacy declaration `const std::string SeabedFragmentGlsl`; UE provenance: none recorded above the original definition.
#   KGpuDrivenSolidGreenGlsl.glsl            Solid green: the indirect-draw targets only have to prove "the draw landed".
#                                            was Samples/RHIDemo/Private/Main.cpp:2708-2715; legacy declaration `static constexpr std::string_view SolidGreenFragment`; UE provenance: none recorded above the original definition.
#   KSpatialBvhRayProbeBody.glsl             The exact-ray dispatch body appended to `KSpatialBvhGlsl` + `KSpatialBvhExactRayGlsl`.
#                                            was Samples/RHIDemo/Private/Main.cpp:7001-7036; legacy declaration `constexpr const char* KSpatialBvhRayProbeBody`; UE provenance: none recorded above the original definition.
#   KStep0IntegerFragmentGlsl.glsl           Fragment stage: an INTEGER output matching an `R32G32_UInt` attachment (no float conversion).
#                                            was Samples/RHIDemo/Private/Main.cpp:1652-1661; legacy declaration `constexpr const char* KStep0IntegerFragmentGlsl`; UE provenance: none recorded above the original definition.
#   KStep0IntegerVertexGlsl.glsl             Vertex stage of the integer-colour draw: a fullscreen triangle out of `gl_VertexIndex`.
#                                            was Samples/RHIDemo/Private/Main.cpp:1642-1649; legacy declaration `constexpr const char* KStep0IntegerVertexGlsl`; UE provenance: none recorded above the original definition.
#   KStep0ReadbackGlsl.glsl                  Compute stage: reads the three integer textures through `usampler2D` into ONE SSBO.
#                                            was Samples/RHIDemo/Private/Main.cpp:1588-1639; legacy declaration `constexpr const char* KStep0ReadbackGlsl`; UE provenance: none recorded above the original definition.
#   KStorageFormatShaderGlsl.glsl            The `S1.1` storage-format kernel whose offline `glslc` output is `KStorageFormatShaderSpirv`: three
#                                            storage images (R32_SFloat, R16_SFloat and the mip-1 view of an rgba8 texture) in one dispatch.
#                                            was Samples/RHIDemo/Private/Main.cpp:358-384; legacy declaration `constexpr const char* KStorageFormatShaderGlsl`; UE provenance: none recorded above the original definition.
#   KSurfaceCacheProbeBody.glsl              The card-sampling dispatch body appended to `KSurfaceCacheGlsl`.
#                                            was Samples/RHIDemo/Private/Main.cpp:9919-9946; legacy declaration `constexpr const char* KSurfaceCacheProbeBody`; UE provenance: none recorded above the original definition.
#   KSurfaceCacheSkyProbeBody.glsl           The sky `samplerCube` dispatch: one direction per lane, the raw cube radiance out.
#                                            was Samples/RHIDemo/Private/Main.cpp:9949-9967; legacy declaration `constexpr const char* KSurfaceCacheSkyProbeBody`; UE provenance: none recorded above the original definition.
#   KTexture3DReadbackGlsl.glsl              Compute stage: reads every texel of the 3D volume through `sampler3D` into one SSBO.
#                                            was Samples/RHIDemo/Private/Main.cpp:2000-2027; legacy declaration `constexpr const char* KTexture3DReadbackGlsl`; UE provenance: none recorded above the original definition.
#   KTexture3DWriteGlsl.glsl                 Compute stage: writes ONE texel of the 3D volume through an `image3D` storage view.
#                                            was Samples/RHIDemo/Private/Main.cpp:2030-2041; legacy declaration `constexpr const char* KTexture3DWriteGlsl`; UE provenance: none recorded above the original definition.
#   KTextureCubeReadbackGlsl.glsl            Compute stage: samples the cube from the six axis directions and writes 24 channel values.
#                                            was Samples/RHIDemo/Private/Main.cpp:2047-2073; legacy declaration `constexpr const char* KTextureCubeReadbackGlsl`; UE provenance: none recorded above the original definition.
#   KVtProbePreludeGlsl.glsl, KVtProbeMainGlsl.glsl The virtual-texture probe kernel source: `#version` + the push block, the plugin's own
#                                            `Maho::KVirtualTextureSampleGlsl` snippet, then the `main()` that samples one requested page.
#                                            was Samples/RHIDemo/Private/Main.cpp:6726-6784; legacy declaration `std::string Source`; UE provenance: none recorded above the original definition.
#   KVoxelSdfClipmapProbeBody.glsl           The CLIPMAP probe body appended to `KVoxelSdfGlsl` (W0-2 / VX-01 + VX-02).
#                                            was Samples/RHIDemo/Private/Main.cpp:8809-8833; legacy declaration `constexpr const char* KVoxelSdfClipmapProbeBody`; UE provenance: none recorded above the original definition.
#   KVoxelSdfProbeBody.glsl                  The dispatch body appended to `KVoxelSdfGlsl` (mode 0 = sparse sample lattice, mode 1 = trace).
#                                            was Samples/RHIDemo/Private/Main.cpp:8718-8801; legacy declaration `constexpr const char* KVoxelSdfProbeBody`; UE provenance: none recorded above the original definition.
#   KVoxelSdfWave3ProbeBody.glsl             The consumer snippet pair (`KVoxelSdfTraceGlsl` + `KVoxelSdfTraceAoGlsl`) compiled as ONE stage.
#                                            was Samples/RHIDemo/Private/Main.cpp:18786-18831; legacy declaration `constexpr const char* KVoxelSdfWave3ProbeBody`; UE provenance: none recorded above the original definition.
#   KWave2ParityBody.glsl                    The parity kernel's body: BOTH six-face blends for the SAME point, side by side.
#                                            was Samples/RHIDemo/Private/Main.cpp:17995-18035; legacy declaration `constexpr const char* KWave2ParityBody`; UE provenance: none recorded above the original definition.
#   KRvtBakeProviderGlsl.glsl                The three-layer RVT bake kernel `FWave2RvtBakeProvider::Glsl()` returns: paint one `TileSize x
#                                            TileSize` block (border included) flat.
#                                            was Samples/RHIDemo/Private/Main.cpp:18600-18628; legacy declaration `static const char* FWave2RvtBakeProvider::Glsl()`; UE provenance: none recorded above the original definition.

maho_embed_shaders(TARGET MahoRHIDemo)

# ── GPU parameter blocks (the THIRD build-time generator)
#
# Forty-three `.block` files under `Private/Shaders/Blocks/` are now the ONLY declaration of every
# parameter block this demo's `.glsl` kernels used to spell by hand: 15 push constants, 7 uniform
# blocks and 21 storage buffers. `maho_generate_ubo_layout` turns each one into
# `<build>/Samples/RHIDemo/GeneratedUboLayout/<Name>.generated.h`, holding `K<Prefix>BlockBytes`, the
# per-field `Offset_` / `Span_` constants and `K<Prefix>BlockGlsl` -- produced by ONE std140 / std430
# pass, so the C++ `static_assert`s in `Private/Main.cpp` and the `layout(offset = N)` inside the GLSL
# are the same arithmetic. Each `.glsl` keeps `//@MAHO_UBO_BLOCK@` exactly where its hand-written
# declaration used to sit, and `Private/Shaders/ShaderBlocks.h` splices the generated text there in
# file order.
#
# `MahoRHIDemo` is an `add_executable` with no `.Interfaces` target, so the generator logs one STATUS
# line and keeps the generated headers PRIVATE to this executable -- which is all this demo needs
# (nothing else includes them; they are reached from `Main.cpp` only). `maho_generate_ubo_layout` also
# adds `GeneratedUboLayout/` to this target's include path and orders the generation before the compile.
maho_generate_ubo_layout(TARGET MahoRHIDemo
	BLOCKS
		Private/Shaders/Blocks/RHIDemoAtmosphereProbeIn.block
		Private/Shaders/Blocks/RHIDemoAtmosphereProbeOut.block
		Private/Shaders/Blocks/RHIDemoBakePush.block
		Private/Shaders/Blocks/RHIDemoBindlessPushConstants.block
		Private/Shaders/Blocks/RHIDemoCloudProbe.block
		Private/Shaders/Blocks/RHIDemoCloudProbePush.block
		Private/Shaders/Blocks/RHIDemoComputeInputValues.block
		Private/Shaders/Blocks/RHIDemoComputeOutputValues.block
		Private/Shaders/Blocks/RHIDemoComputePushConstants.block
		Private/Shaders/Blocks/RHIDemoCubeOut.block
		Private/Shaders/Blocks/RHIDemoFoliageArgs.block
		Private/Shaders/Blocks/RHIDemoFoliageProbe.block
		Private/Shaders/Blocks/RHIDemoFoliageProbePush.block
		Private/Shaders/Blocks/RHIDemoIndirectDispatchOutput.block
		Private/Shaders/Blocks/RHIDemoMahoProbeConstants.block
		Private/Shaders/Blocks/RHIDemoMaterialProbe.block
		Private/Shaders/Blocks/RHIDemoPalette.block
		Private/Shaders/Blocks/RHIDemoProbeOut.block
		Private/Shaders/Blocks/RHIDemoProbePush.block
		Private/Shaders/Blocks/RHIDemoProbeView.block
		Private/Shaders/Blocks/RHIDemoPush.block
		Private/Shaders/Blocks/RHIDemoSeabedPush.block
		Private/Shaders/Blocks/RHIDemoSpatialBvhRayOut.block
		Private/Shaders/Blocks/RHIDemoSpatialBvhRayPush.block
		Private/Shaders/Blocks/RHIDemoSpatialBvhRayView.block
		Private/Shaders/Blocks/RHIDemoStep0Out.block
		Private/Shaders/Blocks/RHIDemoStorageFormatPushConstants.block
		Private/Shaders/Blocks/RHIDemoSurfaceCacheProbeBlock.block
		Private/Shaders/Blocks/RHIDemoSurfaceCacheProbeOut.block
		Private/Shaders/Blocks/RHIDemoSurfaceCacheSkyBlock.block
		Private/Shaders/Blocks/RHIDemoSurfaceCacheSkyOut.block
		Private/Shaders/Blocks/RHIDemoTerrainProbePush.block
		Private/Shaders/Blocks/RHIDemoVolumeOut.block
		Private/Shaders/Blocks/RHIDemoVoxelSdfClipOut.block
		Private/Shaders/Blocks/RHIDemoVoxelSdfClipView.block
		Private/Shaders/Blocks/RHIDemoVoxelSdfOut.block
		Private/Shaders/Blocks/RHIDemoVoxelSdfPush.block
		Private/Shaders/Blocks/RHIDemoVoxelSdfView.block
		Private/Shaders/Blocks/RHIDemoVtProbePush.block
		Private/Shaders/Blocks/RHIDemoWave2ParityBlock.block
		Private/Shaders/Blocks/RHIDemoWave2ParityOut.block
		Private/Shaders/Blocks/RHIDemoWave3VoxelOut.block
		Private/Shaders/Blocks/RHIDemoWave3VoxelPush.block
)

# B3: this EXE allocates through MahoCore's `FMemory` like every DLL in the process.
maho_attach_global_new(MahoRHIDemo)
maho_group_sources(MahoRHIDemo)

# Build-order only: guarantees the DLLs land next to the executable before it is run. `NanoMesh` is a
# START-ORDER / file-presence dependency only: the demo resolves `INanoMeshService` at run time through
# `Maho::GetNanoMesh()`, so it names the header-only `NanoMesh.Interfaces` target and never `NanoMesh.lib`.
#
# `VirtualTexture` is the same kind of entry: `VirtualTexture.dll` is installed by the process's own
# `StartupModules` list and its service is resolved through `Maho::GetVirtualTexture()`, so this target
# names only the header-only `VirtualTexture.Interfaces` target. That is what keeps the demo's PE import
# table free of `VirtualTexture.dll` and proves the plugin is an INDEPENDENT module (P3.6a / P3.6b drive a
# 2048x2048 `.mvtex` stream and an RVT bake through it without linking it).
#
# `SpatialAccel` (1B) is the same kind of entry: the 64 B BVH2 plugin is installed by `StartupModules` and
# resolved through `Maho::GetSpatialAccel()`, so this target names only its header-only `.Interfaces`
# target. `P3.7` runs a GPU ray + frustum traversal of the tree the plugin built (through the standard
# `KSpatialBvhGlsl` snippet) AND drives the `GPUDriven` TLAS gate -- neither of which links a `.lib`.
#
# `SurfaceCache` (Batch 2 / 2B) is the same kind of entry, and it names NOTHING `VoxelSDF` names: the
# plugin is installed by `StartupModules` and resolved through `Maho::GetSurfaceCache()`, so this target
# names only its header-only `.Interfaces` target. `P3.9` builds six cards, uploads their static G-Buffer,
# runs the plugin's own `SurfaceCache.Relight` compute pass and imports `KSurfaceCacheGlsl` -- without
# linking a single `.lib`.
#
# `Atmosphere` (M1-A) is the same kind of entry: `Atmosphere.dll` is installed by `StartupModules` and
# resolved through `Maho::GetAtmosphere()`, so this target names only its header-only `.Interfaces`
# target. `P4.2` bakes the three physical sky LUTs on the GPU, renders a Reverse-Z sky pass, runs the
# native `Texture3D` 80x45x64 Froxel scatter + integrate and validates the 4-cascade texel-snapped CSM
# through the public `KAtmosphereGlsl` snippet -- zero `.lib`, zero `vulkan.h`.
#
# `PostProcess` (M1-B) is the same kind of entry: `PostProcess.dll` is installed by `StartupModules` and
# resolved through `Maho::GetPostProcess()`, so this target names only its header-only `.Interfaces`
# target. `P4.3` builds a 128x128 HDR fixture, runs the 9-dispatch Bloom pyramid + the 64-bin histogram
# auto exposure + AgX/ACES + Lift/Gamma/Gain + FXAA 3.11 into an LDR target, and grades the readback --
# zero `.lib`, zero `vulkan.h`.
#
# `Water` (M2-B) is the same kind of entry: `Water.dll` is installed by `StartupModules` and resolved
# through `Maho::GetWater()`, so this target names only its header-only `.Interfaces` target. `P4.5`
# rasterizes an inclined seabed into a real Reverse-Z depth target, bakes a native `TextureCube` sky and a
# shoreline distance field, hands all four textures to the plugin as bare `FRHITextureHandle`s, and grades
# the water readback (shallow bank brighter / cyan / foamy, deep basin B > R) -- zero `.lib`, zero
# `vulkan.h`.
# `VolumetricCloud` (M3-A) is the same kind of entry: `VolumetricCloud.dll` is installed by
# `StartupModules` and resolved through `Maho::GetVolumetricCloud()`, so this target names only its
# header-only `.Interfaces` target. `P4.7` bakes the three noise assets on the GPU, raymarches the cloud
# deck with the Beer-Powder + multiple-scattering light model, converges sixteen 4x4-Bayer frames and grades
# the ground shadow map -- zero `.lib`, zero `vulkan.h`.
#
# `Diag` (W0-1) is the same kind of entry: `Diag.dll` is installed by `StartupModules` and resolved through
# `Maho::GetDiagService()`, so this target names only its header-only `.Interfaces` target. The W0-1 check
# drives 120 frames of deferred destruction and asserts that every refused readback incremented exactly one
# `EDiagCounterType::DeferredDrains` -- with `Diag.lib` never linked.
# `StreamingCore` (Wave 1 / M2) is the same kind of entry: `StreamingCore.dll` is installed by
# `StartupModules` and resolved through `Maho::GetStreamingCore()`, so this target names only its
# header-only `.Interfaces` target. `RunStreamingCoreGpuTest` drives the 1 000 000-thread feedback
# compaction burst through the 4-deep epoch-gated readback ring and the 10 000-instance delta scatter
# through the resident SoA tables -- zero `.lib`, zero `vulkan.h`, zero blocking upload / readback.
add_dependencies(MahoRHIDemo Paths Name Config Log Platform RHI Diag Render
	GPUDriven NanoMesh VFS VirtualTexture SpatialAccel VoxelSDF SurfaceCache Atmosphere PostProcess
	Terrain Water Foliage VolumetricCloud Material
	StreamingCore
	# F3-F7 / M0: `Config.StartupModules` names `ShaderProgram`. Compiler targets are guarded below.
	ShaderProgram)

if(TARGET ShaderProgramCompiler)
	add_dependencies(MahoRHIDemo ShaderProgramCompiler)
endif()

# ── M3-4: the material COMPILER plugin (`TYPE Compiler`) ───────────────────────────────────────────
#
# `Config.StartupModules` now names `"MaterialCompiler"` for the M3..M4 transition window, so its DLL has
# to land next to `MahoRHIDemo.exe` before the first run: `Material`'s `RegisterMaterial` forwards to
# whichever `IMaterialFallbackCompiler` that module registers at its own `Startup()`, which is what keeps
# the `S2` / `B5` material probes compiling real SPIR-V in process. `Material` never links it, and this
# demo links neither: build order only, zero `.lib`.
#
# Guarded by `if(TARGET ...)` because `MAHO_BUILD_COMPILER=OFF` (the `runtime` presets, from M5 on)
# creates no Compiler target at all, and `add_dependencies` on a missing target is a generate-time error.
if(TARGET MaterialCompiler)
	add_dependencies(MahoRHIDemo MaterialCompiler)
endif()

target_link_libraries(MahoRHIDemo PRIVATE
	MahoRuntime
	Paths.Interfaces
	Name.Interfaces
	Config.Interfaces
	Log.Interfaces
	Platform.Interfaces
	RHI.Interfaces
	Render.Interfaces
	# `PCGScatter/IPCGScatter.h` (M4-B's blue-noise scatter + the
	# `FScatterSourceMesh -> NanoMesh + MeshSDF -> .masset` bakery) is header-only too:
	# the demo drives it through `Maho::GetPCGScatter()` and never links a
	# `.lib`, so the demo's PE import table stays free of the DLL. Its `NanoMesh.Interfaces` /
	# `VoxelSDF.Interfaces` / `Asset.Interfaces` / `VFS.Interfaces` dependencies are the same headers this
	# target already names transitively.
	PCGScatter.Interfaces
	GPUDriven.Interfaces
	NanoMesh.Interfaces
	# `NanoMesh/NanoMeshCodec.h` (P3.5b writes a PAGED `.masset` and decodes its page directory) is the
	# persistence adapter, and it names `<Asset/AssetContainer.h>`. That is INCLUDE PATHS ONLY: no
	# `Asset.lib` is linked and no `Asset.dll` import appears -- the demo never resolves the asset hub.
	Asset.Interfaces
	VFS.Interfaces
	# `VirtualTexture/VirtualTextureCodec.h` (P3.6a cooks a 2048x2048 `.mvtex`) is header-only, and the
	# service is reached through `GetVirtualTexture()` -- include paths only, zero `.lib`.
	VirtualTexture.Interfaces
	# `SpatialAccel/ISpatialAccel.h` (P3.7 builds a 64 B BVH2, uploads it and imports `KSpatialBvhGlsl`) is
	# header-only too: include paths only, zero `.lib`.
	SpatialAccel.Interfaces
	# `VoxelSDF/IVoxelSDF.h` (P3.8 builds a sparse brick volume, uploads it and imports `KVoxelSdfGlsl`) is
	# header-only too: include paths only, zero `.lib`.
	VoxelSDF.Interfaces
	# `SurfaceCache/ISurfaceCache.h` (P3.9 projects six cards, uploads a static G-Buffer and imports
	# `KSurfaceCacheGlsl`) is header-only too: include paths only, zero `.lib`.
	SurfaceCache.Interfaces
	# `Atmosphere/IAtmosphere.h` (P4.2 bakes the sky LUTs, renders the Reverse-Z sky pass, runs the Froxel
	# volume and imports `KAtmosphereGlsl`) is header-only too: include paths only, zero `.lib`.
	Atmosphere.Interfaces
	# `PostProcess/IPostProcess.h` (P4.3 builds an HDR fixture, runs the Bloom pyramid + histogram auto
	# exposure + AgX/ACES + FXAA chain and imports `KPostProcessGlsl`) is header-only too.
	PostProcess.Interfaces
	# `Terrain/ITerrain.h` (P4.4 renders the CDLOD terrain and registers the plugin's own
	# `IVirtualTextureBakeProvider` into the `VirtualTexture` pool) is header-only too: include paths only,
	# zero `.lib`, and its `VirtualTexture.Interfaces` dependency is the same header the demo already names.
	Terrain.Interfaces
	# `Water/IWater.h` (P4.5 renders the Gerstner water over an inclined Reverse-Z seabed and imports the
	# public `KWaterGlsl` snippet for its own fixture) is header-only too: include paths only, zero `.lib`.
	Water.Interfaces
	# `Foliage/IFoliage.h` (P4.6 renders the GPU-generated meadow through ONE indirect draw and grades the
	# interaction field, the generated instance count and the rasterized frame through its own compute probe)
	# is header-only too: include paths only, zero `.lib`.
	Foliage.Interfaces
	# `VolumetricCloud/IVolumetricCloud.h` (P4.7 bakes the native 3D noise, raymarches the Beer-Powder +
	# multiple-scattering cloud layer, converges the 4x4 Bayer reconstruction and imports the public
	# `KVolumetricCloudGlsl` snippet) is header-only too: include paths only, zero `.lib`.
	VolumetricCloud.Interfaces
	# Stage 2: `Material/IMaterial.h` (the typed IR, the pruning matrix, the frozen GPU layout, the CPU math
	# reference and the service) is header-only: the plugin is installed by `StartupModules` and resolved
	# through `Maho::GetMaterialService()`, so `Material.lib` is never linked.
	Material.Interfaces
	# W0-1: `Diag/IDiag.h` (the atomic counter table + the throttled warning channel) is header-only too:
	# the plugin is installed by `StartupModules` and resolved through `Maho::GetDiagService()`, so the
	# demo's PE import table stays free of `Diag.dll`.
	Diag.Interfaces
	# Wave 1 / M2: `StreamingCore/IStreamingCore.h` and the four shared-base headers (binding registry +
	# ABI gate, streaming feedback protocol, page allocator / residency regulator, SoA instance table) are
	# header-only: the plugin is installed by `StartupModules`, the GPU half is driven by
	# `RunStreamingCoreGpuTest` through `Maho::GetStreamingCore()`, and `StreamingCore.lib` is never
	# linked.
	StreamingCore.Interfaces
)
target_compile_features(MahoRHIDemo PRIVATE cxx_std_20)

add_custom_command(TARGET MahoRHIDemo POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MahoRHIDemo>/Config"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Config/DefaultEngine.ini"
		"$<TARGET_FILE_DIR:MahoRHIDemo>/Config/DefaultEngine.ini"
	COMMENT "Copying DefaultEngine.ini next to MahoRHIDemo"
)