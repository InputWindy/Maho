# Anonymous GPU-DRIVEN geometry plugin (`GPUDriven.dll`): a SoA mega geometry pool, a per-frame GPU
# scene of instances, a compute cull pass and ONE multi-draw-indirect call instead of one CPU draw per
# object. This is Step 2 of the GPU-Driven route; Step 1 (`IRHI` indirect / FillBuffer / Set 1 bindless +
# RDG buffer tracking) is already committed under `Plugins/RHI` and `Plugins/Render`.
#
# Zero cross-plugin `.lib`:
#   INTERFACE_DEPS  Math                                     (the public header names FMat4/FVec4/FVec3)
#                   NanoMesh.Interfaces                     (ONLY the header-only `INanoMesh.h` value ABI:
#                                                           `RegisterNanoMesh` takes an `FNanoMeshAsset` by
#                                                            const&, so `NanoMesh.dll` is resolved at RUN time
#                                                            through `Maho::GetNanoMesh()`, never at link time)
#                   RHI.Interfaces                           (the stage contract names FRHI handles; header-only)
#                   Render.Interfaces                        (the public `IGPUDrivenStage.h` now names the
#                                                            engine's `FMeshGeometry` / `IVertexFactory` so a
#                                                            consumer can ask for the pool geometry and swap the
#                                                            vertex factory -- PURE HEADERS, no `.lib`, so the
#                                                            import table below is unchanged)
#   PRIVATE_DEPS    RHI.Interfaces Render.Interfaces Log.Interfaces   (header-only)
#                   Diag.Interfaces                                 (W0-1 / NM-12: the unified telemetry
#                                                                    layer -- `MahoDiagAdd(Overflow, ...)` and
#                                                                    the throttled warning channel. The header
#                                                                    is STANDARD LIBRARY ONLY and the service is
#                                                                    resolved through `Maho::GetDiagService()`,
#                                                                    so `Diag.dll` is a RUN time dependency
#                                                                    and not one byte of `.lib` is linked: a
#                                                                    process that never installs it still runs
#                                                                    with every counter as a no-op)
#                   SpatialAccel.Interfaces                         (ONLY the header-only
#                                                                    `ISpatialAccel.h` value ABI: the TLAS
#                                                                    is built through
#                                                                    `GetSpatialAccel()`, so
#                                                                    `SpatialAccel.dll` is resolved at
#                                                                    RUN time and NOT ONE BYTE of its
#                                                                    `.lib` is linked. A process that
#                                                                    never installs it falls back to the
#                                                                    flat cull -- that is the whole
#                                                                    point of the header-only link)
#                   VFS.Interfaces                                  (the virtual-geometry page pool streams a
#                                                                    single page through
#                                                                    `IVirtualFileSystem::ReadFileRange`, so
#                                                                    the plugin names the header-only VFS
#                                                                    interface -- `VFS.dll` is resolved at
#                                                                    RUN time through `Maho::GetVFS()`, so not
#                                                                    one byte of `.lib` is linked and the PE
#                                                                    import table below is unchanged)
#   => `dumpbin /DEPENDENTS GPUDriven.dll` == MahoCore.dll + CRT + KERNEL32.dll
#
# `NanoMesh` is configured BEFORE `GPUDriven` in `Plugins/CMakeLists.txt`, so naming its `.Interfaces` target
# here is a forward reference the configure order already satisfies.
#
# Zero business leakage: nothing here knows what an entity, a level, a material or a camera IS -- it
# speaks about mesh ranges, instances, a view and a draw count, which is exactly what the plan
# (`docs/GPU_DRIVEN_STEP2_PLAN.md`) requires of a pure mechanism.
#
# GLSL SOURCE SEPARATION (S1, docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md + Appendix A):
# every kernel of this plugin is a PURE `.glsl` file -- `Private/Shaders/` for the implementation
# shaders, `Public/GPUDriven/Shaders/` for the one snippet a `Public/` header hands to consumers
# (`MegaLights.h`). `maho_embed_shaders(TARGET GPUDriven TYPE std::string_view)` below turns each of
# them into `${CMAKE_CURRENT_BINARY_DIR}/Shaders/<VarName>.glsl.h` at build time, holding the SAME
# BYTES as one or more adjacent raw string literals (chunked at line ends, so no single literal can
# reach MSVC's C2026 limit). Nothing in the C++ changed except the `#include` PATHS: the file stem IS
# the variable name (contract 1.1), so `"Shaders/HzbShader.glsl.h"` became
# `"Shaders/KHzbShader.glsl.h"`. The old short names are gone and must not come back: a leftover
# `.glsl.h` in the source tree silently shadows the generated one, because a quoted include resolves
# next to the including file first.
#
# TYPE is `std::string_view` (NOT the `const char*` default): every call site is a string_view one --
# `Source.reserve(KX.size())` / `Source.append(KX)` in the `Build*ShaderSource()` assemblers and the
# `KMegaLightsSamplingGlsl` splice in `GPUDrivenMegaLights.cpp`. A `const char*` has no `.size()`.
#
# Composed kernels (prologue + a shared snippet + epilogue: the two cull kernels, the Phase-2
# re-test, the three NanoMesh passes, the MegaLights phases) are STILL assembled at RUN time by their
# existing `Build*ShaderSource()` functions -- the split into `.glsl` pieces is per-literal, and no
# concatenation expression moved into CMake or into Python. That keeps ONE source of truth for the
# shared Cluster-LOD cut / HZB snippets.
#
# Each `.glsl` carries the identical bytes its old literal did (SHA-256 verified; LF, no BOM). The
# `/// @file/@brief` + UE provenance blocks that used to sit above each literal live HERE, because
# `#version 450` has to stay the first token of a shader that owns one, and several of these files are
# also fed straight to glslang:
#   Private/Shaders/KBvhCullShaderBody.glsl         1B: the TLAS hierarchy prune (`GPUDriven.BvhCull`). -- was
#                                                   Private/GPUDrivenShaders.h:4686.
#   Private/Shaders/KCapsuleLightCommonGlsl.glsl    THE CAPSULE LIGHT MODEL -- the ONE definition every local-light
#                                                   arm compiles against. -- was Private/GPUDrivenShaders.h:1640.
#                                                   Provenance: CapsuleLightIntegrate.ush:14-35,
#                                                   DeferredLightingCommon.ush:320.
#   Private/Shaders/KClusterBatchArgsShaderBody.glsl  `GPUDriven.ClusterBatch` TRIM: ONE thread that runs
#                                                   `CalculateSafeRasterizerArgs`'s collision trim. -- was
#                                                   Private/GPUDrivenVgClosedLoopShaders.h:424.
#   Private/Shaders/KClusterBatchPushShaderBody.glsl  `GPUDriven.ClusterBatch` PUSH: one invocation per visible
#                                                   cluster, appended from ONE of two ends. -- was
#                                                   Private/GPUDrivenVgClosedLoopShaders.h:377.
#   Private/Shaders/KClusterLodCutGlsl.glsl         The ONE Cluster-LOD cut (NM-01), appended to BOTH cull kernels
#                                                   (`KPhase2Shader` / `KCullShader`). -- was
#                                                   Private/GPUDrivenShaders.h:235.
#   Private/Shaders/KClusteredLightCullShader.glsl  Bins every local light into the `16 x 9 x 24` froxel grid: ONE
#                                                   THREAD PER LIGHT, scattered. -- was
#                                                   Private/GPUDrivenShaders.h:6324.
#   Private/Shaders/KCullShaderEpilogue.glsl        The half of the per-instance cull kernel that follows the shared
#                                                   Cluster-LOD snippet. -- was Private/GPUDrivenShaders.h:930.
#   Private/Shaders/KCullShaderPrologue.glsl        The per-instance cull kernel (`local_size_x = 64`: one lane per
#                                                   instance). -- was Private/GPUDrivenShaders.h:853.
#   Private/Shaders/KDecalCommonGlsl.glsl           The `struct DecalGpu` mirror (208 B) of
#                                                   `Maho::FGPUDrivenDecalGpu`, shared by both stages. -- was
#                                                   Private/GPUDrivenShaders.h:6496.
#   Private/Shaders/KDecalFragmentBody.glsl         The decal FRAGMENT stage's `main()`. -- was
#                                                   Private/GPUDrivenShaders.h:6784.
#   Private/Shaders/KDecalFragmentBodyLighting.glsl  The decal FRAGMENT stage, part 2: the DIRECT light sum and the
#                                                   colour write. -- was Private/GPUDrivenShaders.h:7016.
#   Private/Shaders/KDecalFragmentShader.glsl       The decal FRAGMENT stage: depth-projected UV, rim + side-wall
#                                                   fade, lit alpha blend. -- was Private/GPUDrivenShaders.h:6605.
#   Private/Shaders/KDecalVertexShader.glsl         The decal VERTEX stage: one unit cube per instance, placed by
#                                                   the decal's own OBB. -- was Private/GPUDrivenShaders.h:6549.
#   Private/Shaders/KDepthToColorShader.glsl        Depth -> RGBA8 conversion (the bridge from a depth attachment to
#                                                   the HZB input). -- was Private/GPUDrivenShaders.h:88.
#   Private/Shaders/KEmitDepthTargetsFragmentShader.glsl  The BRIDGE: a full-screen pass that turns `VisBuffer64`
#                                                   back into hardware depth + `R32G32_UInt`. -- was
#                                                   Private/GPUDrivenShaders.h:5919.
#   Private/Shaders/KFragmentShaderBodyPart1.glsl   The opaque fragment stage, piece 1: the stage inputs and the
#                                                   `GDEnvironment` uniform block. -- was
#                                                   Private/GPUDrivenShaders.h:1722.
#   Private/Shaders/KFragmentShaderBodyPart1Brdf.glsl  Fragment body, piece 1d: the Cook-Torrance GGX micro-facet
#                                                   BRDF (the industrial PBR reference). -- was
#                                                   Private/GPUDrivenShaders.h:2114.
#   Private/Shaders/KFragmentShaderBodyPart1ReflectionProbe.glsl  Fragment body, piece 1c: the W3-R3 reflection-
#                                                   probe radiance function. -- was Private/GPUDrivenShaders.h:2015.
#   Private/Shaders/KFragmentShaderBodyPart1SurfaceCacheGi.glsl  Fragment body, piece 1b: the W0.2 SurfaceCache + L2
#                                                   sky SH indirect channel. -- was Private/GPUDrivenShaders.h:2179.
#   Private/Shaders/KFragmentShaderBodyPart2.glsl   Fragment body, piece 2: the tangent frame, the height fog and
#                                                   the clustered local-light helpers. -- was
#                                                   Private/GPUDrivenShaders.h:2470.
#   Private/Shaders/KFragmentShaderBodyPart2FroxelGrid.glsl  The froxel grid declarations + helpers
#                                                   (`GD_FROXEL_LIGHT_GRID`), spliced right before `main()`. -- was
#                                                   Private/GPUDrivenShaders.h:2752.
#   Private/Shaders/KFragmentShaderBodyPart3.glsl   The 3A HDR branch: the surface stage + the seven shading models
#                                                   + local lights + fog. -- was Private/GPUDrivenShaders.h:3119.
#   Private/Shaders/KFragmentShaderBodyPart3Arms.glsl  Fragment body, piece 3b: the seven shading arms (the rest of
#                                                   the 3A ladder). -- was Private/GPUDrivenShaders.h:3296.
#   Private/Shaders/KFragmentShaderBodyPart3Foliage.glsl  Fragment body, piece 3b of 5 (the foliage / water /
#                                                   DefaultLit arm of the same `main()`). -- was
#                                                   Private/GPUDrivenShaders.h:3428.
#   Private/Shaders/KFragmentShaderBodyPart4.glsl   The local-light loop, the emissive add and the height fog of the
#                                                   3A branch. -- was Private/GPUDrivenShaders.h:3654.
#   Private/Shaders/KFragmentShaderBodyPart5.glsl   The pre-3A linear + legacy encoded branches and the end of
#                                                   `main()`. -- was Private/GPUDrivenShaders.h:3815.
#   Private/Shaders/KFragmentShaderBodyVoxelSdfAo.glsl  W3-R3: the VoxelSDF DFAO clipmap samplers + the bounded cone
#                                                   trace (FILE SCOPE, before `main()`). -- was
#                                                   Private/GPUDrivenShaders.h:2953. Provenance:
#                                                   DistanceFieldAOShared.ush:36-39,
#                                                   GlobalDistanceFieldShared.ush:378-394.
#   Private/Shaders/KFragmentShaderBodyVsm.glsl     The VSM variant's helpers over the GENERATED `VsmBlock`
#                                                   (`Shaders/Blocks/VsmBlock.block`: the projection table +
#                                                   the SMRT tuning) and the sampled pool. -- was
#                                                   Private/GPUDrivenShaders.h:3863.
#   Private/Shaders/KFragmentShaderHeaderBindless.glsl  The Set 1 bindless header: `#version` first, then the
#                                                   extension, then the runtime sampler array. -- was
#                                                   Private/GPUDrivenShaders.h:4153.
#   Private/Shaders/KFragmentShaderHeaderPlain.glsl  The non-bindless fragment source (a `Desktop` device without
#                                                   descriptor indexing). -- was Private/GPUDrivenShaders.h:4142.
#   Private/Shaders/KHierarchyCullShaderBody.glsl   The traversal itself: the groupshared queue, the three prunes
#                                                   and the leaf-band candidate write. -- was
#                                                   Private/GPUDrivenShaders.h:4851.
#   Private/Shaders/KHierarchyCullShaderPrologue.glsl  W3-4 / NM-02 -- `GPUDriven.HierarchyCull`: the 4-wide NODE-
#                                                   LAYER traversal. -- was Private/GPUDrivenShaders.h:4789.
#   Private/Shaders/KHzbShader.glsl                 The HZB downsample kernel: one level per dispatch, 2x2 MIN,
#                                                   clamp-to-edge on odd extents. -- was
#                                                   Private/GPUDrivenShaders.h:801.
#   Private/Shaders/KMaterialClassifyShader.glsl    The tile classifier: `8 x 8` workgroups walk the visibility
#                                                   buffer ONCE and bin every pixel. -- was
#                                                   Private/GPUDrivenShaders.h:6002.
#   Private/Shaders/KMegaLightsShaderBody.glsl      The deterministic sampler + the two MegaLights phases (one body,
#                                                   `GD_MEGALIGHTS_PHASE`). -- was
#                                                   Private/GPUDrivenMegaLightsShaders.h:37.
#   Private/Shaders/KNanoArgsShader.glsl            The 1-thread argument builder: publishes the next layer's
#                                                   `DispatchIndirect` command. -- was
#                                                   Private/GPUDrivenShaders.h:5391.
#   Private/Shaders/KNanoClusterCullShader.glsl     Pass C: one lane per CANDIDATE CLUSTER -- the exact cut, cone,
#                                                   HZB and bucket write. -- was Private/GPUDrivenShaders.h:5542.
#   Private/Shaders/KNanoCommonGlsl.glsl            The structs / view block / queue arithmetic shared by the plan-B
#                                                   kernels. -- was Private/GPUDrivenShaders.h:5134.
#   Private/Shaders/KNanoHelpersGlsl.glsl           The plan-B helpers, concatenated AFTER the sphere-projection /
#                                                   occlusion snippets they call. -- was
#                                                   Private/GPUDrivenShaders.h:5225.
#   Private/Shaders/KNanoInstanceCullShader.glsl    Pass A: one lane per INSTANCE; routes a surviving NanoObject's
#                                                   root node(s) into queue 0. -- was
#                                                   Private/GPUDrivenShaders.h:5327.
#   Private/Shaders/KNanoNodeBfsShader.glsl         Pass B: one lane per CANDIDATE NODE -- the bounded, layer-
#                                                   synchronous BFS step. -- was Private/GPUDrivenShaders.h:5431.
#   Private/Shaders/KOccludedByPyramidGlsl.glsl     The conservative HZB occlusion test + the NM-10 normal-cone test
#                                                   (second half of the shared block). -- was
#                                                   Private/GPUDrivenShaders.h:536.
#   Private/Shaders/KPhase2ShaderEpilogue.glsl      The half of the Phase-2 kernel that follows the shared Cluster-
#                                                   LOD snippet (HZB + `main`). -- was
#                                                   Private/GPUDrivenShaders.h:668.
#   Private/Shaders/KPhase2ShaderPrologue.glsl      Phase 2 of the two-phase cull: re-test the DEFERRED set against
#                                                   THIS frame's pyramid. -- was Private/GPUDrivenShaders.h:134.
#   Private/Shaders/KProgrammableRasterShaderBody.glsl  `GPUDriven.ProgrammableRaster`: WPO displacement + masked
#                                                   alpha clip + the `VisBuffer64` record. -- was
#                                                   Private/GPUDrivenVgClosedLoopShaders.h:33.
#   Private/Shaders/KScatterShader.glsl             The GPU-scene SCATTER kernel (`local_size_x = 64`: one lane per
#                                                   changed row). -- was Private/GPUDrivenShaders.h:30.
#   Private/Shaders/KShadingBinShaderBody.glsl      The four-pass shading binning, ONE body selected by `#define
#                                                   GD_BIN_PASS` (COUNT..VALIDATE). -- was
#                                                   Private/GPUDrivenVgClosedLoopShaders.h:504.
#   Private/Shaders/KSphereProjectionGlsl.glsl      The ONE shared hierarchical-Z occlusion test (NM-13), appended
#                                                   to BOTH cull kernels. -- was Private/GPUDrivenShaders.h:335.
#                                                   Provenance: NaniteHZBCull.ush:565-595.
#   Private/Shaders/KStreamingFeedbackShader.glsl   The virtual-geometry FEEDBACK kernel: one lane per instance, one
#                                                   request per unresident cluster. -- was
#                                                   Private/GPUDrivenShaders.h:4575.
#   Private/Shaders/KSwDepthExtractShaderBody.glsl  `GPUDriven.SwDepthExtract`: copies the packed depth of every
#                                                   record into an `R32_SFloat` target. -- was
#                                                   Private/GPUDrivenVgClosedLoopShaders.h:467.
#   Private/Shaders/KSwRasterShader.glsl            The fixed-point software rasteriser: one thread per SW CANDIDATE
#                                                   cluster, `atomicMax` per pixel. -- was
#                                                   Private/GPUDrivenShaders.h:5678. Provenance:
#                                                   NaniteRasterizer.ush:5-130, NaniteRasterizer.ush:132-200.
#   Private/Shaders/KThinNormalFragmentShader.glsl  The auxiliary resolve: the OPTIONAL `ThinNormalRoughnessTarget`
#                                                   (`FGPUDrivenViewDesc`). It splices the GENERATED
#                                                   `Shaders/Blocks/ResolveView.block` (the same bytes the colour
#                                                   resolve binds). -- was Private/GPUDrivenShaders.h:6142.
#   Private/Shaders/KUnifiedBrdfGlsl.glsl           The UNIFIED multi-scatter GGX + Burley BRDF (Wave 3 / W3.2,
#                                                   closes M07), at file scope. -- was
#                                                   Private/GPUDrivenShaders.h:1404. Provenance:
#                                                   ShadingEnergyConservationTemplate.ush:57, BRDF.ush:183-189.
#   Private/Shaders/KVertexShaderBody.glsl          The DEFAULT vertex body: instance transform + the quantized
#                                                   position / normal / UV decode. -- was
#                                                   Private/GPUDrivenShaders.h:1191.
#   Private/Shaders/KVertexShaderHeader.glsl        The `#version` + optional stream `#define`s of the DEFAULT
#                                                   vertex stage (always the first line). -- was
#                                                   Private/GPUDrivenShaders.h:1184.
#   Private/Shaders/KVertexShaderPositionOnly.glsl  The POSITION-ONLY vertex stage (depth prepass / shadow map): ONE
#                                                   stream, 8 B per vertex. -- was Private/GPUDrivenShaders.h:1321.
#   Private/Shaders/KVisBufferFragmentShader.glsl   Pass 1's FRAGMENT stage: write `{InstanceId + 1, (RangeId << 16)
#                                                   | PrimitiveId}` and NOTHING else. -- was
#                                                   Private/GPUDrivenShaders.h:4245.
#   Private/Shaders/KVisBufferVertexShader.glsl     Pass 1's VERTEX stage: the `PositionOnly` 8 B stream, the
#                                                   instance transform, nothing else. -- was
#                                                   Private/GPUDrivenShaders.h:4172.
#   Private/Shaders/KVisResolveFragmentBody.glsl    Pass 2's FRAGMENT body: fetch, reconstruct, shade ONCE per
#                                                   pixel. It splices the GENERATED
#                                                   `Shaders/Blocks/ResolveView.block` (view rows + the inline
#                                                   material table) at its `//@MAHO_UBO_BLOCK@` marker. -- was
#                                                   Private/GPUDrivenShaders.h:4305.
#   Private/Shaders/KVisResolveFragmentHeader.glsl  Pass 2's FRAGMENT header: the bindless albedo table and the
#                                                   `usampler2D` visibility buffer. -- was
#                                                   Private/GPUDrivenShaders.h:4283.
#   Private/Shaders/KVisResolveVertexShader.glsl    Pass 2's VERTEX stage: a single full-screen triangle with NO
#                                                   vertex buffer at all. -- was Private/GPUDrivenShaders.h:4264.
#   Public/GPUDriven/Shaders/KMegaLightsSamplingGlsl.glsl  The GLSL consumer snippet: the reservoir record and the
#                                                   two operations a shading pass needs. -- was
#                                                   Public/GPUDriven/MegaLights.h:782.
#
	maho_add_plugin(
	NAME GPUDriven
	TYPE Runtime
	HEADERS
		Public/GPUDriven/IGPUDriven.h
		Public/GPUDriven/IGPUDrivenStage.h
		Public/GPUDriven/Hzb.h
		# W3-4: the pure-CPU references the cull / raster / binning kernels are mirrored against. Header-only,
		# `Math` + the standard library only -- they add no link dependency and no RHI type to the ABI.
		Public/GPUDriven/SphereProjection.h
		Public/GPUDriven/SwRaster.h
		Public/GPUDriven/MaterialTileBinning.h
		# Stage 3: the unified Clustered Light Grid (16 x 9 x 24 froxels) + the 64 B `FClusteredLightGpu`
		# record that the main view, the forward-translucent pass and `SurfaceCache` ALL shade from. Header-only
		# and `Math` + `std` only, so it adds neither a link dependency nor an RHI type to the ABI.
		Public/GPUDriven/ClusteredLightGrid.h
		# Wave 2B / W2B.4: the virtual-geometry CLOSED LOOP's three CPU twins (programmable raster /
		# cluster batch / four-pass shading binning). Header-only and `Math` + `std` only, so the import
		# table stays `MahoCore.dll + CRT + KERNEL32.dll`.
		Public/GPUDriven/ProgrammableRaster.h
		Public/GPUDriven/ClusterBatch.h
		Public/GPUDriven/ShadeBinning.h
		# Wave 3 / W3.2 (closes M07 / M06): the UNIFIED multi-scatter GGX + Burley BRDF and the MegaLights
		# stochastic light sampler. Header-only, `Math` + the clustered light record + the standard library
		# only, so the import table stays `MahoCore.dll + CRT + KERNEL32.dll`.
		Public/GPUDriven/UnifiedBrdf.h
		Public/GPUDriven/MegaLights.h
		# W2B.4f: the DEFERRED DECAL proxy's twelve cube triangles. Header-only (`Math` + `<cstdint>`) and
		# PUBLIC on purpose: the winding of these triangles is the one property of the decal pass that fails
		# SILENTLY when it is wrong (the cull removes the face and the frame simply shows no decal), so the
		# table is single-sourced here and asserted by `Samples/Sandbox`, while `GPUDrivenShaders.h` EMITS
		# the GLSL corner array from it instead of carrying a second copy that could drift.
		Public/GPUDriven/DecalProxyGeometry.h
		# W2B.4f: the decal pass's PROJECTION math as header-only CPU twins -- the exact inverse of the
		# camera's `ViewProj`, the Reverse-Z world-position reconstruction the fragment stage performs, and the
		# framebuffer-space orientation test the `CullMode` / `FrontFace` pair rests on. PUBLIC for the same
		# reason: every one of the three is a sign whose error is invisible in a log (a wrong inverse moves the
		# decal to another wall, a wrong orientation rule culls the faces the pass needs), and
		# `GPUDrivenModule.cpp` calls THIS inverse rather than carrying a private copy, so what
		# `Samples/Sandbox` grades is what the pass ships.
		Public/GPUDriven/DecalProjection.h
		# M2-A / F4a: THE DRAW FAMILY'S VARIANT DOMAIN -- the 14 typed axes, the mandatory usage table per
		# shader type and the ONE resolver (`ResolveGpuDrivenDrawVariant`) the five consumers read, plus the
		# `GPUDriven.Decal` 3-axis domain. PUBLIC and header-only on purpose: `Samples/Sandbox` grades it
		# without a device, F7's cook enumerates it, and the header depends on NOTHING but
		# `<RHI/IRHI.h>` + `<Shader/ShaderPlatform.h>` + `<Shader/ShaderVariantDomain.h>` (all include-only,
		# so `dumpbin /DEPENDENTS GPUDriven.dll` is unchanged).
		Public/GPUDriven/DrawShaderVariants.h
		Private/GPUDrivenInternal.h
		Private/GPUDrivenShaders.h
		# Gap #1 / 1.1: the ONE place allowed to include a `Material` header. It `static_assert`s every
		# `EGPUDrivenShadingModelType` / `EGPUDrivenBlendModeType` / `EGPUDrivenVertexFactoryRoute` value
		# against the `Plugins/Material` authority, so the two ABIs cannot drift again (they DID: this
		# plugin's `Unlit` was 3 while the authority's `WaterOptical` was 3). `GPUDrivenModule.cpp` is the
		# translation unit that instantiates the asserts.
		Private/GPUDrivenMaterialBridge.h
		# The W2B.4 GLSL bodies (one per mechanism, `#define`-parameterised). PRIVATE: no consumer may
		# name a kernel string.
		Private/GPUDrivenVgClosedLoopShaders.h
		# The W3.2 MegaLights bodies (the two phases, one `#define`-parameterised kernel).
		Private/GPUDrivenMegaLightsShaders.h
		Public/GPUDriven/GPUDrivenStreamingBatch.h
		# GLSL SOURCE: pure `.glsl` (first line `#version 450` where the stage owns it), embedded
		# at build time into `Shaders/<VarName>.glsl.h` by `maho_embed_shaders` below. The file
		# stem IS the variable name (plan contract 1.1); HEADERS is IDE grouping only.
		Private/Shaders/KBvhCullShaderBody.glsl
		Private/Shaders/KCapsuleLightCommonGlsl.glsl
		Private/Shaders/KClusterBatchArgsShaderBody.glsl
		Private/Shaders/KClusterBatchPushShaderBody.glsl
		Private/Shaders/KClusteredLightCullShader.glsl
		Private/Shaders/KClusterLodCutGlsl.glsl
		Private/Shaders/KCullShaderEpilogue.glsl
		Private/Shaders/KCullShaderPrologue.glsl
		Private/Shaders/KDecalCommonGlsl.glsl
		Private/Shaders/KDecalFragmentBody.glsl
		Private/Shaders/KDecalFragmentBodyLighting.glsl
		Private/Shaders/KDecalFragmentShader.glsl
		Private/Shaders/KDecalVertexShader.glsl
		Private/Shaders/KDepthToColorShader.glsl
		Private/Shaders/KEmitDepthTargetsFragmentShader.glsl
		Private/Shaders/KFragmentShaderBodyPart1.glsl
		Private/Shaders/KFragmentShaderBodyPart1Brdf.glsl
		Private/Shaders/KFragmentShaderBodyPart1ReflectionProbe.glsl
		Private/Shaders/KFragmentShaderBodyPart1SurfaceCacheGi.glsl
		Private/Shaders/KFragmentShaderBodyPart2.glsl
		Private/Shaders/KFragmentShaderBodyPart2FroxelGrid.glsl
		Private/Shaders/KFragmentShaderBodyPart3.glsl
		Private/Shaders/KFragmentShaderBodyPart3Arms.glsl
		Private/Shaders/KFragmentShaderBodyPart3Foliage.glsl
		Private/Shaders/KFragmentShaderBodyPart4.glsl
		Private/Shaders/KFragmentShaderBodyPart5.glsl
		Private/Shaders/KFragmentShaderBodyVoxelSdfAo.glsl
		Private/Shaders/KFragmentShaderBodyVsm.glsl
		Private/Shaders/KFragmentShaderHeaderBindless.glsl
		Private/Shaders/KFragmentShaderHeaderPlain.glsl
		Private/Shaders/KHierarchyCullShaderBody.glsl
		Private/Shaders/KHierarchyCullShaderPrologue.glsl
		Private/Shaders/KHzbShader.glsl
		Private/Shaders/KMaterialClassifyShader.glsl
		Private/Shaders/KMegaLightsShaderBody.glsl
		Private/Shaders/KNanoArgsShader.glsl
		Private/Shaders/KNanoClusterCullShader.glsl
		Private/Shaders/KNanoCommonGlsl.glsl
		Private/Shaders/KNanoHelpersGlsl.glsl
		Private/Shaders/KNanoInstanceCullShader.glsl
		Private/Shaders/KNanoNodeBfsShader.glsl
		Private/Shaders/KOccludedByPyramidGlsl.glsl
		# B2b / W4: `GPUDriven.PackSkinnedPool` -- the ZERO-BLOCKING tail of the GPU skinning pipeline
		# (`local_size_x = 64`: one lane per skinned vertex). Reads the engine skinner's 64 B
		# `FGpuSkinnedVertex` cache and writes the pool window (position / normal / optional tangent /
		# optional combined visibility vertex) with THIS plugin's canonical codec. This kernel is what lets
		# a per-frame character pose cost `IRHI::GetBlockingUploadCount() == 0`.
		Private/Shaders/KPackSkinnedPoolShader.glsl
		Private/Shaders/KPhase2ShaderEpilogue.glsl
		Private/Shaders/KPhase2ShaderPrologue.glsl
		Private/Shaders/KProgrammableRasterShaderBody.glsl
		Private/Shaders/KScatterShader.glsl
		Private/Shaders/KShadingBinShaderBody.glsl
		Private/Shaders/KSphereProjectionGlsl.glsl
		Private/Shaders/KStreamingFeedbackShader.glsl
		Private/Shaders/KSwDepthExtractShaderBody.glsl
		Private/Shaders/KSwRasterShader.glsl
		Private/Shaders/KThinNormalFragmentShader.glsl
		Private/Shaders/KUnifiedBrdfGlsl.glsl
		Private/Shaders/KVertexShaderBody.glsl
		Private/Shaders/KVertexShaderHeader.glsl
		Private/Shaders/KVertexShaderPositionOnly.glsl
		Private/Shaders/KVisBufferFragmentShader.glsl
		Private/Shaders/KVisBufferVertexShader.glsl
		Private/Shaders/KVisResolveFragmentBody.glsl
		Private/Shaders/KVisResolveFragmentHeader.glsl
		Private/Shaders/KVisResolveVertexShader.glsl
		Public/GPUDriven/Shaders/KMegaLightsSamplingGlsl.glsl
		# The declarative std140 sources of the plugin's uniform blocks. `maho_generate_ubo_layout`
		# below turns each one into `GeneratedUboLayout/<Name>.generated.h` (the C++ offsets AND the
		# GLSL block, from ONE std140 pass) at build time; `GPUDrivenInternal.h` pins every offset with
		# `offsetof`, and each kernel / stage assembler replaces the `//@MAHO_UBO_BLOCK@` marker of the
		# `.glsl` it appends with the generated declaration. HEADERS is IDE grouping only -- the
		# generation is attached by the `maho_generate_ubo_layout(...)` call below.
		Private/Shaders/Blocks/Environment.block
		# The per-view block (`FGPUDrivenCullView`, 256 B) the six cull-family kernels read.
		Private/Shaders/Blocks/CullView.block
		# The CSM cascade block (`FGPUDrivenShadowBlock`, 336 B) the opaque and decal stages sample.
		Private/Shaders/Blocks/Shadow.block
		# The SurfaceCache / L2 sky-SH block (192 B) the `GD_SURFACE_CACHE_GI` variant reads.
		Private/Shaders/Blocks/SurfaceCacheGi.block
		# The froxel grid's view block (`FClusteredLightGridBlock`, 112 B).
		Private/Shaders/Blocks/ClusteredLightGrid.block
		# The VSM variant's block (`FGPUDrivenVsmBlock`, 11 888 B): four tuning rows, the 24 x 16 B
		# per-light lookup and the 65 x 176 B projection table. The record itself is DEFINED by
		# `VirtualShadowMap` (`KVsmCoreBodyGlsl.glsl`), so the `.block` declares it `external`.
		Private/Shaders/Blocks/VsmBlock.block
		# The visibility-resolve block (`FGPUDrivenVisResolveView`, 3 744 B): 160 B of view rows + the
		# 32 x 112 B inline material table, spliced by BOTH the colour resolve and the thin-normal pass.
		Private/Shaders/Blocks/ResolveView.block
		# The THREE Set 0 STORAGE blocks every kernel of this plugin shares (`buffer`, std430, literal
		# binding): the 112 B instance table (12), the 96 B mesh-range table (13) and the flat 20 B
		# indirect-command word array (14). Each record is `external` (the kernels keep their own
		# `struct`), so the `.block` owns the LAYOUT and `GPUDrivenInternal.h` pins the C++ records
		# against the generated offsets.
		Private/Shaders/Blocks/InstanceTable.block
		Private/Shaders/Blocks/MeshRanges.block
		Private/Shaders/Blocks/DrawCommands.block
		Private/Shaders/Blocks/ClusteredLightCounters.block
		Private/Shaders/Blocks/CompactElements.block
		Private/Shaders/Blocks/BinCounters.block
		Private/Shaders/Blocks/HierarchyMask.block
		# The SECOND storage-block wave: the 17 declarations that were still hand-written in the kernels
		# (14 `.glsl` files). Same `buffer` form with a literal `binding`; what they add is that the slot and
		# the member list -- including the two frozen 11-word counter arrays and the three `external`
		# records (`MaterialBin` 16 B, `MegaLightsReservoir` 32 B, `ShadingBin` 32 B) -- come from one place.
		# `NanoQueue*` is ONE buffer declared at three slots (12 / 14 / 15): a `.block` bakes its `binding`,
		# so one buffer seen by three pipelines is three files.
		Private/Shaders/Blocks/DrawCount.block
		Private/Shaders/Blocks/ClusterBatchPushBuffer.block
		Private/Shaders/Blocks/ClusterBatchArgsBuffer.block
		Private/Shaders/Blocks/ClusteredLightGridBuffer.block
		Private/Shaders/Blocks/MaterialBins.block
		Private/Shaders/Blocks/TileBins.block
		Private/Shaders/Blocks/MegaReservoirTable.block
		Private/Shaders/Blocks/MegaCounterTable.block
		Private/Shaders/Blocks/NanoQueueArgs.block
		Private/Shaders/Blocks/NanoQueueBfs.block
		Private/Shaders/Blocks/NanoQueueInstanceCull.block
		Private/Shaders/Blocks/NanoQueueCounts.block
		Private/Shaders/Blocks/RasterCounters.block
		Private/Shaders/Blocks/ShadingBins.block
		Private/Shaders/Blocks/ShadingBinArgs.block
		# The 64-bit VISIBILITY BUFFER, in its two declarations: the writers' one (`binding 15`, read/
		# write -- `ProgrammableRaster` and `SwRaster` keep their job / index / vertex buffers at 12..14)
		# and the readers' one (`binding 12`, `readonly` -- the depth bridge and the depth-extract kernel
		# both put it at slot 0). A `.block` bakes its binding AND its access qualifier, so one buffer
		# seen by four kernels is two files, exactly like `ShadowMaskTiles` / `ShadowMaskTilesReadOnly`.
		# This is also the ONLY block whose member is a 64-bit integer (`uint64_t VisRecords[] as uVis64`)
		# -- the packed `(depth << 32) | visId` word the rasterisers `atomicMax`.
		Private/Shaders/Blocks/VisBuffer64.block
		Private/Shaders/Blocks/VisBuffer64ReadOnly.block
		Private/Shaders/Blocks/StreamingFeedback.block
		# The PUSH CONSTANT ranges (`pushconstant`, std430, no binding): one per pipeline layout, so a
		# range that grows moves its `VkPushConstantRange::size` and its GLSL declaration together.
		# `Push` is a reused GLSL name on purpose (a block name may only be declared once per assembled
		# source, and these are nine DIFFERENT sources with nine DIFFERENT records -- sharing one
		# `.block` between two of them would couple two ranges that are uploaded separately).
		Private/Shaders/Blocks/HzbPush.block
		Private/Shaders/Blocks/DepthToColorPush.block
		Private/Shaders/Blocks/ScatterPush.block
		# B2b / W4: the GPU skinning pool-pack range (48 B: `uvec4 uParams` + `vec4 uMin` + `vec4 uExtent`).
		# Its own file for the same reason as every other push range: a range is pushed by ONE call site, and
		# sharing a `.block` between two of them would couple two ranges that are sized independently.
		Private/Shaders/Blocks/PackSkinnedPoolPush.block
		# B2b / W4: the SAME kernel's six Set 0 STORAGE blocks (slots 0..5 == bindings 12..17) -- the
		# engine skinner's 64 B input cache plus the five pool streams the pack writes / reads. They were
		# hand-written `layout(...) buffer` lines until the configure-time layout invariant caught them;
		# one `.block` per slot is what makes the binding, the access qualifier and the record stride
		# generated instead of restated (`GPUDrivenShaders.h` pins the six bindings and the 64 B stride).
		Private/Shaders/Blocks/SkinnedPoolSrc.block
		Private/Shaders/Blocks/SkinnedPoolPos.block
		Private/Shaders/Blocks/SkinnedPoolNorm.block
		Private/Shaders/Blocks/SkinnedPoolTan.block
		Private/Shaders/Blocks/SkinnedPoolUv.block
		Private/Shaders/Blocks/SkinnedPoolVis.block
		Private/Shaders/Blocks/EmitDepthPush.block
		Private/Shaders/Blocks/DrawPush.block
		Private/Shaders/Blocks/DecalPush.block
		Private/Shaders/Blocks/ClassifyPush.block
		Private/Shaders/Blocks/RasterPush.block
		Private/Shaders/Blocks/ShadeBinPush.block
		Private/Shaders/Blocks/ClusterBatchPush.block
		Private/Shaders/Blocks/ClusterBatchArgsPush.block
		Private/Shaders/Blocks/SwDepthPush.block
		Private/Shaders/Blocks/MegaLightsPush.block
	SOURCES
		Private/GPUDrivenModule.cpp
		# Wave 2B / W2B.4: the three mechanisms' module half (switches, nine pipelines, the probe surface).
		# A separate translation unit so the shipped 10k-line frame path stays untouched by this wave.
		Private/GPUDrivenVgClosedLoop.cpp
		# Wave 3 / W3.2: the MegaLights sampler's module half (one switch, two pipelines, the probe).
		Private/GPUDrivenMegaLights.cpp
	INTERFACE_DEPS
		Math
		NanoMesh.Interfaces
		RHI.Interfaces
		Render.Interfaces
		# M2-A / F4a: the PUBLIC `GPUDriven/DrawShaderVariants.h` includes `<Shader/ShaderVariantDomain.h>`
		# (the engine-level declarative variant framework: `MakeAxisTable` / `MakeAxisUsageTable` /
		# `EVariantLegalityType` / `EnumerateVariantDomain`). A public header that names another plugin's
		# header must name that plugin's `.Interfaces` target ITSELF instead of relying on
		# `Render.Interfaces` re-exporting it, so the dependency survives a change in Render's own list.
		# `Runtime -> Runtime`, header-only: ZERO `.lib` is linked.
		ShaderProgram.Interfaces
	PRIVATE_DEPS
		# B2b / W4: the GPU skinning ABI (`Animation/GpuSkinningTypes.h`: `FGpuSkinnedVertex` and its
		# `KGpuSkinnedVertexStride`) that `GPUDriven.PackSkinnedPool` reads. A HEADER-ONLY value header
		# (`Animation` is configured BEFORE this plugin, so the target exists), exactly like
		# `Render/GpuSkinning.h` already consumes it: no `.lib`, no import, no RHI type in the ABI.
		Animation.Interfaces
		RHI.Interfaces
		Render.Interfaces
		Log.Interfaces
		# The `r.GPUDriven.DebugView` console variable: `IConfig.h` is HEADER-ONLY (the registry is
		# resolved through `Maho::GetCVarRegistry()`), so `Config.dll` is a RUN time dependency at most and
		# not one byte of its `.lib` is linked -- the PE import table below is unchanged.
		Config.Interfaces
		# W0-1: the shared `FMahoDiag` telemetry base. `PRIVATE` on purpose: nothing in `Public/` names it.
		Diag.Interfaces
		VFS.Interfaces
		SpatialAccel.Interfaces
		# W3-4 / NM-04 + NM-05: the shared streaming bases (`TUniquePageList`, the 4-deep readback ring,
		# `FCompactLruPagePool`, `FResidencyRegulator`). HEADER-ONLY: `StreamingCore.dll` is resolved at run time
		# through `Maho::GetStreamingCore()` and NOT ONE BYTE of its `.lib` is linked, so the PE import table
		# below is unchanged and a process without it keeps the local fallbacks.
		StreamingCore.Interfaces
		# W3-4 / NM-16: `MaterialId` + the `EVertexFactoryType` route bits the classify kernel packs. Again
		# HEADER-ONLY (`Material.Interfaces`), never `Material.lib`: the ordinals are the ABI, and
		# `Private/GPUDrivenMaterialBridge.h` is the ONE place allowed to include the Material headers.
		Material.Interfaces
		# Wave 2A / S1..S7: the virtual-shadow-map mechanism's public headers
		# (`VsmTypes.h` value ABI + `VsmShaders.h`'s consumer GLSL `KVsmSamplingGlsl`, which the
		# `GD_VIRTUAL_SHADOW_MAP` fragment variant concatenates). HEADER-ONLY, PRIVATE on purpose: nothing in
		# `Public/` names a `VirtualShadowMap` type (the published ABI is this plugin's own
		# `FGPUDrivenVsmProjectionGpu` mirror), so `VirtualShadowMap.lib` is NEVER linked -- the page table and
		# the physical pool reach the fragment stage as plain `IRHI` handles the PRODUCER owns, and the service
		# itself is resolved at RUN time through `Maho::GetVirtualShadowMap()`.
		VirtualShadowMap.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the 63 `.glsl` sources above (62 private + the public
# MegaLights snippet). The headers are reached from `Private/GPUDrivenShaders.h`,
# `Private/GPUDrivenVgClosedLoopShaders.h`, `Private/GPUDrivenMegaLightsShaders.h` and from the
# PUBLIC `GPUDriven/MegaLights.h`, so the function also exports the build-side include directory
# through `GPUDriven.Interfaces` -- that is what lets a consuming target resolve
# `#include "Shaders/KMegaLightsSamplingGlsl.glsl.h"` out of its own `-I` list. The default glob
# already covers `Private/Shaders/` + `Public/*/Shaders/`, so no DIRS is needed.
maho_embed_shaders(TARGET GPUDriven TYPE std::string_view)

# Generate ONE `GeneratedUboLayout/<Name>.generated.h` per uniform block:
# `K<Prefix>Offset_<Field>` / `K<Prefix>Span_<Field>` / `K<Prefix>BlockBytes` (the C++ half,
# `static_assert`ed against `offsetof` in `GPUDrivenInternal.h`) and `K<Prefix>BlockGlsl` (the GLSL half,
# every member carrying `layout(offset = N)`), all from ONE std140 pass per block. There is exactly ONE
# `.block` per std140 block and no hand-written copy of any of them left in a `.glsl`.
#
# The directory is added PRIVATE (the plugin compiles the block's users) AND exported through
# `GPUDriven.Interfaces`: `GPUDrivenShaders.h` is included by the Sandbox decal compile tests through a
# relative path and its inline assemblers splice `KEnvBlockGlsl` / `KShadowBlockGlsl` /
# `KCullViewBlockGlsl` / `KSurfaceCacheGiBlockGlsl` / `KClusteredLightGridBlockGlsl` /
# `KVsmBlockGlsl` / `KResolveBlockGlsl`, exactly the reason `maho_embed_shaders` exports its build
# directory too.
maho_generate_ubo_layout(TARGET GPUDriven
	BLOCKS
		Private/Shaders/Blocks/Environment.block
		Private/Shaders/Blocks/CullView.block
		Private/Shaders/Blocks/Shadow.block
		Private/Shaders/Blocks/SurfaceCacheGi.block
		Private/Shaders/Blocks/ClusteredLightGrid.block
		Private/Shaders/Blocks/VsmBlock.block
		Private/Shaders/Blocks/ResolveView.block
		# The Set 0 STORAGE blocks (std430) and the PUSH CONSTANT ranges (std430, no descriptor) --
		# the same generator, one `.block` per block, three declaration forms in total.
		Private/Shaders/Blocks/InstanceTable.block
		Private/Shaders/Blocks/MeshRanges.block
		Private/Shaders/Blocks/DrawCommands.block
		Private/Shaders/Blocks/ClusteredLightCounters.block
		Private/Shaders/Blocks/CompactElements.block
		Private/Shaders/Blocks/BinCounters.block
		Private/Shaders/Blocks/HierarchyMask.block
		Private/Shaders/Blocks/DrawCount.block
		Private/Shaders/Blocks/ClusterBatchPushBuffer.block
		Private/Shaders/Blocks/ClusterBatchArgsBuffer.block
		Private/Shaders/Blocks/ClusteredLightGridBuffer.block
		Private/Shaders/Blocks/MaterialBins.block
		Private/Shaders/Blocks/TileBins.block
		Private/Shaders/Blocks/MegaReservoirTable.block
		Private/Shaders/Blocks/MegaCounterTable.block
		Private/Shaders/Blocks/NanoQueueArgs.block
		Private/Shaders/Blocks/NanoQueueBfs.block
		Private/Shaders/Blocks/NanoQueueInstanceCull.block
		Private/Shaders/Blocks/NanoQueueCounts.block
		Private/Shaders/Blocks/RasterCounters.block
		Private/Shaders/Blocks/ShadingBins.block
		Private/Shaders/Blocks/ShadingBinArgs.block
		# The two declarations of the 64-bit visibility buffer (see the HEADERS note above): `15` read/write
		# for the two rasterisers, `12` read-only for the depth bridge and the depth-extract kernel. These
		# are the only blocks whose member is a 64-bit integer, which is why the generator's type table
		# gained `uint64_t` / `int64_t` in the same round.
		Private/Shaders/Blocks/VisBuffer64.block
		Private/Shaders/Blocks/VisBuffer64ReadOnly.block
		Private/Shaders/Blocks/StreamingFeedback.block
		Private/Shaders/Blocks/HzbPush.block
		Private/Shaders/Blocks/DepthToColorPush.block
		Private/Shaders/Blocks/ScatterPush.block
		# B2b / W4: the GPU skinning pool-pack range (48 B: `uvec4 uParams` + `vec4 uMin` + `vec4 uExtent`).
		# Its own file for the same reason as every other push range: a range is pushed by ONE call site, and
		# sharing a `.block` between two of them would couple two ranges that are sized independently.
		Private/Shaders/Blocks/PackSkinnedPoolPush.block
		# B2b / W4: the SAME kernel's six Set 0 STORAGE blocks (slots 0..5 == bindings 12..17) -- the
		# engine skinner's 64 B input cache plus the five pool streams the pack writes / reads. They were
		# hand-written `layout(...) buffer` lines until the configure-time layout invariant caught them;
		# one `.block` per slot is what makes the binding, the access qualifier and the record stride
		# generated instead of restated (`GPUDrivenShaders.h` pins the six bindings and the 64 B stride).
		Private/Shaders/Blocks/SkinnedPoolSrc.block
		Private/Shaders/Blocks/SkinnedPoolPos.block
		Private/Shaders/Blocks/SkinnedPoolNorm.block
		Private/Shaders/Blocks/SkinnedPoolTan.block
		Private/Shaders/Blocks/SkinnedPoolUv.block
		Private/Shaders/Blocks/SkinnedPoolVis.block
		Private/Shaders/Blocks/EmitDepthPush.block
		Private/Shaders/Blocks/DrawPush.block
		Private/Shaders/Blocks/DecalPush.block
		Private/Shaders/Blocks/ClassifyPush.block
		Private/Shaders/Blocks/RasterPush.block
		Private/Shaders/Blocks/ShadeBinPush.block
		Private/Shaders/Blocks/ClusterBatchPush.block
		Private/Shaders/Blocks/ClusterBatchArgsPush.block
		Private/Shaders/Blocks/SwDepthPush.block
		Private/Shaders/Blocks/MegaLightsPush.block)
