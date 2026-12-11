add_executable(MahoSandbox
	Private/Main.cpp
	# GLSL sources: pure `.glsl`, embedded at build time into `Shaders/<VarName>.glsl.h` by the
	# `maho_embed_shaders` call below. Listed for IDE grouping only: never a translation unit.
	Private/Shaders/KW2CAsyncComputeShaderGlsl.glsl
	Private/Shaders/KW2CBcSampleShaderGlsl.glsl
	Private/Shaders/KW3TsrLensProbeBody.glsl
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
#   KW2CAsyncComputeShaderGlsl.glsl          The GLSL of the async-compute dispatch: an analytic pattern no other pass can produce.
#                                            was Samples/Sandbox/Private/Wave2C_RhiUpgradeTests.h:379-391; legacy declaration `inline constexpr const char* KW2CAsyncComputeShaderGlsl`; UE provenance: none recorded above the original definition.
#   KW2CBcSampleShaderGlsl.glsl              The GLSL of the BCn verification dispatch: four `texture()` taps into one SSBO.
#                                            was Samples/Sandbox/Private/Wave2C_RhiUpgradeTests.h:352-376; legacy declaration `inline constexpr const char* KW2CBcSampleShaderGlsl`; UE provenance: none recorded above the original definition.
#   KW3TsrLensProbeBody.glsl                 A CONSUMER kernel: the three lens snippets composed exactly the way a game pass would, with its own
#                                            three sampled binds and its own storage image at `binding = 20`.
#                                            was Samples/Sandbox/Private/Wave3_TsrVolumeTests.h:1901-1961; legacy declaration `inline constexpr const char* KW3TsrLensProbeBody`; UE provenance: none recorded above the original definition.

maho_embed_shaders(TARGET MahoSandbox)

# ── GPU parameter blocks (the THIRD build-time generator)
#
# Three `.block` files under `Private/Shaders/Blocks/` are now the ONLY declaration of the two W2C.3
# kernels' GPU parameter blocks -- `Data as Out` (Set 0 binding 12, one runtime-sized `uint` array),
# `Result as Out` (four `vec4`, 64 B) and `Params as P` (push constant, two `vec4`, 32 B).
# `maho_generate_ubo_layout` turns each one into
# `<build>/Samples/Sandbox/GeneratedUboLayout/<Name>.generated.h`, holding `K<Prefix>BlockBytes`, the
# per-field offsets and `K<Prefix>BlockGlsl`; `Private/Shaders/ShaderBlocks.h` splices those texts at
# the `//@MAHO_UBO_BLOCK@` markers each `.glsl` keeps where its hand-written declaration used to sit,
# and the `static_assert`s there pin the three sizes (0 / 64 / 32) the dispatch was built against.
#
# `MahoSandbox` is an `add_executable` with no `.Interfaces` target, so the generator logs one STATUS
# line and keeps the generated headers PRIVATE to this executable -- which is all this sample needs.
maho_generate_ubo_layout(TARGET MahoSandbox
	BLOCKS
		Private/Shaders/Blocks/SandboxData.block
		Private/Shaders/Blocks/SandboxParams.block
		Private/Shaders/Blocks/SandboxResult.block
)

# B3: every self-built EXE compiles the global `operator new` override, so this executable's own `new`s
# (and those of every std container instantiated here) are accounted by -- and released through --
# MahoCore's `FMemory`, exactly like every plugin DLL it loads. This is what makes the cross-DLL heap
# test in `TestMemoryFoundation()` a real proof instead of a formality.
maho_attach_global_new(MahoSandbox)
maho_group_sources(MahoSandbox)

# Notice: MahoSandbox does NOT link SandboxPlugin / Log / Config / Paths / ECS / GameWorld / SceneMirror /
# Asset / Reflect / Archive! It only depends on build order so those DLLs are present next to
# MahoSandbox.exe for anonymous runtime Install/Uninstall (the plugins are resolved purely through
# `Maho::GetService<IECSService>()` / `Maho::GetService<IGameWorld>()` /
# `Maho::GetService<ISceneMirror>()` / `Maho::GetService<IAssetService>()` /
# `Maho::GetReflectRegistry()` / `Maho::GetArchiveService()`). Linking them would create a load-time
# import, which would defeat both the anonymous-plugin model and clean FreeLibrary teardown.
#
# `Asset` / `StandardAssets` are in the dependency list because `GameWorld` declares them as RUNTIME
# dependencies (its `SpawnPrefab` resolves `.masset` guids through `IAssetService` when it is installed);
# `TestGenericAssetPluginStandalone` additionally installs `Asset.dll` ALONE (no Platform, no RHI, no
# Render) and drives the whole generic codec pipeline.
#
# `VFS` is a build-order dependency only as well: `TestVFSPlugin` installs `VFS.dll` ALONE first (mount
# table, `.mpak`, custom backend) and then boots `Asset` / `LuaScript` / `Config` next to it to prove the
# cross-plugin `.mpak` loop end to end.
#
# `Reflect` / `Archive` (B2) are the same kind of build-order-only entry: `TestReflectAndArchivePlugin`
# installs them through the same scrambled `InstallBatch` and drives every field type through both
# backends, then proves the `StandardAssets` / `GameWorld` registrations are withdrawn on unload.
#
# `Transaction` / `FileWatch` (B5) are build-order-only as well: `TestTransactionAndFileWatchPlugin`
# installs both next to `Reflect` / `Archive` / `Script` / `LuaScript` / `Asset` and proves the undo/redo
# history AND the end-to-end auto-hot-reload loop (a Chinese-named directory is watched, an on-disk
# `.lua` / `.masset` edit is captured, and the captured path drives `ReloadModule` / `ReloadAssetAsync`).
# `Physics` / `ScriptBindings` (S1.2) are build-order-only too: `TestPhysicsPlugin` installs `Physics.dll`
# on its own and drives raycast / LOS / capsule movement, while `TestScriptBindingsAndVfsRequire` mounts
# a VFS and runs the WHOLE `World.*` / `Input.*` / `Physics.*` / `UI.*` surface from a Lua chunk loaded by
# a VFS `require`, then proves the bindings withdraw cleanly on unload.
#
# `PCGScatter` (S2.2) is build-order-only as well: `TestPCGScatterPlugin` installs the ecology-scatter +
# offline-bake plugin ALONE first (proving it needs nothing at load time), installs `VFS` / `NanoMesh` /
# `VoxelSDF` afterwards to prove the per-call resolution, and then bakes a closed `FScatterSourceMesh`
# through `BakePcgMeshToDisk` into a paged NanoMesh + MeshSDF `.masset` pair.
#
# `NanoMesh` (S2.4) is the same kind of build-order-only entry: `TestNanoMeshPlugin` installs the pure-CPU
# Cluster-LOD DAG builder ALONE (no Log, no Platform, no RHI, no Render) and drives a real 512-triangle
# curved mesh through Morton partitioning, boundary-locked QEM edge collapse, monotone error propagation,
# DAG cut selection, byte-for-byte determinism and a crack-free seam audit.
#
# `VirtualTexture` (V3.6) is build-order-only as well AND CPU-only: `TestVirtualTextureCodecAndStreaming`
# never installs the DLL — it drives the header-only `.mvtex` codec (build -> header/directory parse ->
# negative corruption rejection) and then reads ONE tile's 73 984 bytes through `VFS::ReadFileRange` from
# a real memory mount to verify the 4 px protective border pixel by pixel. Linking `VirtualTexture.lib`
# would defeat the anonymous-plugin model, so only its header-only `.Interfaces` target is named.
#
# `SpatialAccel` (1B) is the same kind of entry: `TestSpatialAccelPlugin` installs the 64 B BVH2 plugin
# ALONE (no Log, no Platform, no RHI, no Render) and grades the SAH tree, the Morton LBVH, the in-place
# refit and all three queries against a brute-force oracle written inside the test. Only its header-only
# `.Interfaces` target is named -- `SpatialAccel.lib` is never linked.
#
# `VoxelSDF` (Batch 2 / 2A) is the same kind of entry: `TestVoxelSdfPlugin` installs the voxel / SDF
# plugin ALONE (no Log, no Platform, no RHI, no Render, no Asset) and drives the exact mesh-SDF bake, the
# two-level sparse brick volume with its 1-texel border, the `.masset` payload (in memory and on disk
# through the OPTIONAL asset hub) -- all through `Maho::GetVoxelSDF()`, so `VoxelSDF.lib` is never
# linked either.
#
# `SurfaceCache` (Batch 2 / 2B) is the same kind of entry, and it shares NOTHING with `VoxelSDF`:
# `TestSurfaceCachePlugin` installs the surface-cache plugin ALONE (no Log, no Platform, no RHI, no
# Render, no Asset) and drives the six-face card projector, the static G-Buffer rasterizer, the 2D
# binary-buddy atlas (mixed 16/32/64/128, coalescing, LRU) and the octahedral probe codec with its
# mirrored 1-texel guard -- through `Maho::GetSurfaceCache()`, so `SurfaceCache.lib` is never linked.
#
# `Atmosphere` (M1-A) is the same kind of build-order-only entry: `TestAtmospherePlugin` installs the
# physical-atmosphere plugin ALONE and grades the CPU reference half -- the 32-step Rayleigh + Mie +
# ozone transmittance, the ozone green notch, the Henyey-Greenstein normalisation, the analytic height
# fog's `dy == 0` limit, the exponential Froxel slice ladder and the 4-cascade texel-snapped PSSM (splits
# monotone, planes inward, a sub-texel camera nudge moving the shadow uv by WHOLE texels) -- through
# `Maho::GetAtmosphere()`, so `Atmosphere.lib` is never linked.
#
# `PostProcess` (M1-B) is the same kind of entry: `TestPostProcessPlugin` installs the HDR post-process
# plugin ALONE and grades the CPU reference half -- AgX / ACES strictly monotone over the HDR range and
# inside [0, 1), AgX smoothly desaturating a {50, 0, 0} pure colour, the Bloom soft knee continuous at
# both boundaries, the 64-bin log histogram's percentile reduction ignoring 10,000-nit outliers, the
# manual EV100 lock and the luminance-preserving white balance -- through `Maho::GetPostProcess()`, so
# `PostProcess.lib` is never linked.
#
# `Water` (M2-B) is the same kind of entry: `TestWaterPlugin` installs the water-optics plugin ALONE (no
# Log, no Platform, no RHI, no Render, no Terrain) and grades the whole CPU half -- the automatic
# `sum(Steepness) <= 0.95` anti-knot clamp (an 8 x 0.30 stack really is rescaled onto the ceiling), the
# Gerstner tangent / bitangent / normal frame and its strictly positive horizontal Jacobian over 35 s of
# animation, the Beer-Lambert decay order (T(0) == 1 exactly, then R < G < B at 1 / 5 / 12 m), Schlick's
# `F0 = 0.02` / `F(90) == 1` boundaries, the Vlachos dual-phase weights (sum == 1, continuous across the
# phase wrap) and the Reverse-Z inverse-projection round trip -- through `Maho::GetWater()`, so
# `Water.lib` is never linked.
# `VolumetricCloud` (M3-A) is the same kind of entry: `TestVolumetricCloudPlugin` installs the
# volumetric-cloud plugin ALONE (no Log, no Platform, no RHI, no Render, no Atmosphere / Terrain / Water /
# Foliage) and grades the whole CPU half -- the Beer-Powder curve's analytic peak at `ln(3)/2`, the
# three-octave Wrenninge sum against the test's own closed form (and strictly above single scattering), the
# dual-lobe Henyey-Greenstein forward/side ratio and its unit sphere integral, the spherical-shell
# intersection in all four geometries at a 100 km planet radius, the 4x4 Bayer schedule's exact 16-frame
# bijection, the noise's seamless periodicity (`u == u + 1`), the bake's byte-for-byte determinism and the
# density chain's clear gaps vs dense cores -- through `Maho::GetVolumetricCloud()`, so `VolumetricCloud.lib`
# is never linked.
#
# `Diag` (W0-1) is build-order-only as well: `TestDiagPlugin` installs the telemetry plugin ALONE (no Log,
# no Platform, no RHI, no Render) to prove it has zero runtime dependency, then grades the 8-thread atomic
# accumulation, the throttled warning channel and the deterministic CSV -- through
# `Maho::GetDiagService()`. Linking `Diag.lib` would defeat the anonymous-plugin model, so only its
# header-only `.Interfaces` target is named.
add_dependencies(MahoSandbox SandboxPlugin Paths Name Config Log Diag ECS GameWorld SceneMirror UI Asset
	StandardAssets RenderKit Script LuaScript VFS Reflect Archive Transaction FileWatch Platform
	Physics NanoMesh ScriptBindings PCGScatter VirtualTexture SpatialAccel
	VoxelSDF SurfaceCache Atmosphere PostProcess Terrain Water Foliage VolumetricCloud Material
	# F3-F7 / M0: the shader IDENTITY layer (`ShaderProgram`, TYPE Runtime) and the `shaderc` owner
	# (`ShaderProgramCompiler`, TYPE Compiler). Both are BUILD-ORDER only: `TestM0ShaderProgramIntegration`
	# installs them ANONYMOUSLY through `FModuleManager` and resolves `IShaderProgramLibrary` /
	# `IShaderProgramCompiler` through `GetService<T>()`, so neither `.lib` is ever linked. The CPU half of
	# the M0 suite (`ContentHash` / `ShaderProgramKey` / `ShaderVariantDomain` / `MHSL` / the ShaderDDC
	# core) needs no plugin at all -- it includes the headers through `ShaderProgram.Interfaces`, and
	# `ShaderProgramCacheCore.h` through a RELATIVE path, which is why `ShaderProgramCompiler.Interfaces`
	# is deliberately absent from the `target_link_libraries` list below.
	ShaderProgram
	# Wave 1 / M2: the four CROSS-MODULE shared bases B2..B5 (`StreamingCore.dll`) are installed by
	# `TestStreamingCorePlugin` ALONE -- proving they have no runtime dependency at all -- and every base
	# class is header-only, so `StreamingCore.lib` is NEVER linked either.
	StreamingCore
	# Wave A / P2: `WorldPartition.dll` (the large-world decision layer) is installed by
	# `RunWaveAWorldPartitionTest` ALONE first -- proving it has zero runtime dependency -- and then next
	# to `GameWorld` to drive real `.mworld` streaming. `WorldPartition.lib` is NEVER linked: the two
	# services are resolved through `Maho::GetWorldPartitionService()` / `Maho::GetSpatialLeaseService()`.
	WorldPartition
	# R0 / batch B: the manifest's authoring-truth fields (`collisionType` / `collisionPrimitiveCount` /
	# `isBackdrop`, see `docs/MAHO_R0_COMPLIANCE_REMEDIATION_PLAN.md`) live in
	# `ProjectImporter/ProjectImporterTypes.h`, so the manifest-parsing assertions in
	# `Wave6_R0ManifestTests.h` need this plugin's DLL built (build ORDER only: the plugin is installed
	# anonymously and `ProjectImporter.lib` is NEVER linked; only its header-only `.Interfaces` target is
	# named below, exactly like every other plugin in this list).
	ProjectImporter
	# Wave 5 / S2..S4: the thirteen PURE-MECHANISM gameplay runtime plugins. They are build-order-only
	# dependencies: every test installs the plugin ANONYMOUSLY through `Maho::FModuleManager` and resolves
	# its service with `GetService<T>()`, so NOT ONE of their import libraries is linked here. Linking a
	# single one would create a load-time import and defeat clean `FreeLibrary` teardown.
	GameplayTags DataTable GameplaySave Input Camera GameplayRuntime Ability Navigation AI Animation
	Audio VFX Sequencer
	# Wave B1 / P0 character pipeline: `SkeletalRuntime.dll` is the FIRST COMPOSITE gameplay runtime
	# (it bridges `StandardAssets` skeletal assets into `Animation`). Build-order only, exactly like the
	# leaves above: `RunWaveB1SkeletalRuntimeTests` installs it ANONYMOUSLY next to `Animation.dll` and
	# resolves it through `Maho::GetSkeletalRuntime()`, so `SkeletalRuntime.lib` is NEVER linked.
	SkeletalRuntime
	# Wave 2A / S1..S7: `VirtualShadowMap.dll` is installed by `RunWave2AVsmTests` alone (the CPU half with NO
	# device at all) and next to `RHI` / `Render` for the real headless Vulkan half -- anonymously in both
	# cases, so only the build ORDER is declared here and `VirtualShadowMap.lib` is never linked.
	VirtualShadowMap
	# Wave 2B / W2B.4: `GPUDriven.dll` is installed ANONYMOUSLY by `RunWave2BVgClosedLoopTests` next to
	# `RHI` / `Render`, and its three new mechanisms (programmable raster, the HW/SW cluster batch, the
	# four-pass shading binning) are driven through `IGPUDrivenVgClosedLoopProbe`, i.e. through the same
	# real kernels the frame path uses. Only the build ORDER is declared here: `GPUDriven.lib` is NEVER
	# linked (only its header-only `.Interfaces` target is named below), exactly like every plugin above.
	GPUDriven)

if(TARGET ShaderProgramCompiler)
	add_dependencies(MahoSandbox ShaderProgramCompiler)
endif()

# ── M3-4: the material COMPILER plugin (`TYPE Compiler`) ───────────────────────────────────────────
#
# Two separate reasons, and neither one links a `.lib`:
#
#   * BUILD ORDER. `TestMaterialPlugin` installs the plugin ANONYMOUSLY (M3-3.4), so `MaterialCompiler.dll`
#     must exist before `MahoSandbox.exe` runs -- `Material`'s `RegisterMaterial` forwards to whichever
#     `IMaterialFallbackCompiler` that module registers at its own `Startup()`, and the fallback's absence
#     is itself one of the graded cases.
#   * INCLUDE PATHS. `B5_MaterialFallbackTests.h` and `M3_MaterialSplitTests.h` reach the compiler's
#     HEADERS directly: `MaterialCompiler/IMaterialCompiler.h` (the `CookMaterialToBytes` entry point) and
#     the generated `Shaders/KMaterialFallback*.glsl.h` twins the B5 byte-parity assertion diffs against
#     the runtime-visible GLSL. Those headers live in the plugin's `Public/` and in its BUILD directory
#     (the `maho_embed_shaders` output), and `MahoSandbox` is an executable -- not a `TYPE Runtime`
#     plugin -- so naming them here cannot leak a compiler header into a Runtime target.
#
# The include paths are spelled out instead of linking `MaterialCompiler.Interfaces` for the M5 reason:
# `MAHO_BUILD_COMPILER=OFF` (the `runtime` presets, from M5 on) does not create that target, a
# `target_link_libraries` on a missing target stops the configure, and `add_dependencies` on one is a
# generate-time error. The `if(TARGET ...)` guard makes this whole block simply vanish in such a
# configure, which is exactly when the two test headers are not compiled either.
if(TARGET MaterialCompiler)
	add_dependencies(MahoSandbox MaterialCompiler)
	target_include_directories(MahoSandbox PRIVATE
		"${CMAKE_BINARY_DIR}/Plugins/Rendering/MaterialCompiler"
		"${CMAKE_SOURCE_DIR}/Plugins/Rendering/MaterialCompiler/Public")
endif()

# Header-only interface targets ONLY: include paths, zero plugin .lib imports.
target_link_libraries(MahoSandbox PRIVATE
	MahoCore
	Math
	Components
	Paths.Interfaces
	Config.Interfaces
	SceneMirror.Interfaces
	ECS.Interfaces
	GameWorld.Interfaces
	Asset.Interfaces
	StandardAssets.Interfaces
	RenderKit.Interfaces
	RHI.Interfaces
	Render.Interfaces
	# F3-F7 / M0: `<Shader/ContentHash.h>`, `<Shader/ShaderPlatform.h>`, `<Shader/ShaderProgramKey.h>`,
	# `<Shader/ShaderVariantDomain.h>`, `<Shader/ShaderLibraryFormat.h>` and
	# `<Shader/IShaderProgramLibrary.h>` are header-only (`ShaderProgram` is a TYPE Runtime plugin), so this
	# is include paths only -- `ShaderProgram.dll` is installed anonymously, never linked. The ShaderDDC
	# core is reached by RELATIVE path
	# (`#include "../../../Plugins/Rendering/ShaderProgramCompiler/Private/ShaderProgramCacheCore.h"`),
	# which is why no compiler interface target appears here at all: a TYPE Runtime target naming
	# `ShaderProgramCompiler.Interfaces` would fail the configure gate.
	ShaderProgram.Interfaces
	Platform.Interfaces
	UI.Interfaces
	Script.Interfaces
	VFS.Interfaces
	Reflect.Interfaces
	Archive.Interfaces
	Transaction.Interfaces
	FileWatch.Interfaces
	Physics.Interfaces
	NanoMesh.Interfaces
	ScriptBindings.Interfaces
	# `PCGScatter/IPCGScatter.h` (M4-B installs the plugin ALONE first -- proving it has no runtime
	# dependency at all -- scatters a three-layer ecology over a real height field, audits every spacing /
	# suppression / spline / filter rule, and then drives the whole `FScatterSourceMesh -> NanoMesh +
	# MeshSDF -> `.masset` -> VFS -> decode` production loop) is header-only too: include paths only, zero
	# `.lib`. Its `NanoMesh.Interfaces` / `VoxelSDF.Interfaces` / `Asset.Interfaces` dependencies are the
	# same headers this target already names transitively.
	PCGScatter.Interfaces
	VirtualTexture.Interfaces
	SpatialAccel.Interfaces
	VoxelSDF.Interfaces
	SurfaceCache.Interfaces
	Atmosphere.Interfaces
	PostProcess.Interfaces
	# `Terrain/ITerrain.h` (M2-A grades the height field, the CDLOD cut, the continuous morph, the
	# Height-Lerp boundary and the triplanar weights) is header-only too: include paths only, zero `.lib`.
	# Its own `VirtualTexture.Interfaces` dependency arrives transitively and is still only headers.
	Terrain.Interfaces
	# `Water/IWater.h` (M2-B grades the Gerstner clamp / frame / Jacobian, the Beer-Lambert decay order,
	# the Schlick boundaries, the Vlachos flow weights and the Reverse-Z reverse projection) is header-only
	# too: include paths only, zero `.lib`.
	Water.Interfaces
	# `Foliage/IFoliage.h` (M2-C grades the density-layer plan, the deterministic placement kernel and every
	# one of its filters, the `bend * h*h` wind, the 32-byte blade packing and the interaction field's radial
	# push / whole-texel re-projection / elastic recovery) is header-only too: include paths only, zero `.lib`.
	Foliage.Interfaces
	# `VolumetricCloud/IVolumetricCloud.h` (M3-A grades the Beer-Powder curve, the multiple-scattering octave
	# sum, the dual-lobe phase, the spherical-shell intersection, the Bayer schedule, the periodic noise and
	# the density chain) is header-only too: include paths only, zero `.lib`.
	VolumetricCloud.Interfaces
	# Stage 2: `Material/IMaterial.h` carries the pruning matrix, the frozen GPU layout and the UE 5.6 CPU
	# math reference the test grades; `Material.lib` is NEVER linked (the service is resolved at run time
	# through `Maho::GetMaterialService()`).
	Material.Interfaces
	# W0-1: `Diag/IDiag.h` (the atomic counter table, the throttled warning channel and the deterministic
	# CSV) is header-only too: the plugin is installed by `TestDiagPlugin` and resolved through
	# `Maho::GetDiagService()`, so `Diag.lib` is never linked.
	Diag.Interfaces
	# Wave 1 / M2: `StreamingCore/IStreamingCore.h` + the four base headers (binding registry, streaming
	# feedback, page allocator, instance table) are header-only: `TestStreamingCorePlugin` installs
	# `StreamingCore.dll` alone and resolves it through `Maho::GetStreamingCore()`, and every base class is
	# exercised with NO device and NO plugin loaded. Include paths only, zero `.lib`.
	StreamingCore.Interfaces
	# Wave 2A / S1..S7: `VirtualShadowMap/IVirtualShadowMap.h` (the 16k^2 page table ABI, the 17-level
	# clipmap value types, the pure functions of `VsmMath.h` and the consumer GLSL of `VsmShaders.h`) is
	# header-only too: `RunWave2AVsmTests` installs `VirtualShadowMap.dll` anonymously next to a real headless
	# Vulkan device and resolves the service through `Maho::GetVirtualShadowMap()`, so `VirtualShadowMap.lib`
	# is NEVER linked (an `add_dependencies` entry below only fixes the build ORDER).
	VirtualShadowMap.Interfaces
	# W0-6: `GPUDriven/IGPUDriven.h` + `GPUDriven/Hzb.h` carry the CPU twins of the two GPU contracts the
	# W0-6 regressions grade -- `KClusterLodCutGlsl` (`EvaluateClusterLodCutSingleDenom` /
	# `EvaluateClusterLodCutPaths`) and the Reverse-Z HZB quantizer (`EncodeDepth16` /
	# `EncodeObjectNearDepth16` / `BuildPyramidQuantized`). Header-only include paths: `GPUDriven.lib` is
	# NEVER linked and no device is created here, which is what keeps the CPU half runnable in a cook / CLI
	# process.
	GPUDriven.Interfaces
	# Wave A / P2: `WorldPartition/IWorldPartition.h` + `ISpatialLease.h` + `WorldPartitionTypes.h` are the
	# frozen value / interface contract the `.mworld` streaming tests grade (spatial hash determinism, the
	# five-state hysteresis cycle, data-layer parent-chain `min`, 200 km LWC precision, lease TTL + CAS).
	# Header-only include paths: `WorldPartition.lib` is never linked, the services are resolved at run time.
	WorldPartition.Interfaces
	# R0 / batch B: header-only include path for the authoring-truth manifest fields the
	# `Wave6_R0ManifestTests.h` assertions read (`ProjectImporter.dll` is installed anonymously at run
	# time; its import library is never linked -- see the `add_dependencies` note above).
	ProjectImporter.Interfaces
	# Wave 5 / S2..S4: the thirteen gameplay-runtime interface targets. Header-only include paths, zero
	# `.lib`: `Samples/Sandbox/Private/GameplayS2S4Tests.h` installs each plugin ALONE, resolves its
	# service with `GetService<T>()`, grades the whole contract and uninstalls it again.
	GameplayTags.Interfaces
	DataTable.Interfaces
	GameplaySave.Interfaces
	Input.Interfaces
	Camera.Interfaces
	GameplayRuntime.Interfaces
	Ability.Interfaces
	Navigation.Interfaces
	AI.Interfaces
	Animation.Interfaces
	Audio.Interfaces
	VFX.Interfaces
	Sequencer.Interfaces
	# Wave B1 / P0 character pipeline: `SkeletalRuntime/ISkeletalRuntime.h` (the instance handle, the
	# three-space socket query, the double-buffered view and the stats) is header-only, so this is
	# include paths only -- `SkeletalRuntime.dll` is installed anonymously and never linked, and the
	# suite drives `Animation.dll` + `SkeletalRuntime.dll` together through `GetService<T>()`.
	SkeletalRuntime.Interfaces
)
target_include_directories(MahoSandbox PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/Public"
	"${CMAKE_SOURCE_DIR}/Samples/SandboxInterfaces/Public"
)
target_compile_features(MahoSandbox PRIVATE cxx_std_20)
# `Main.cpp` is the whole engine's acceptance suite in one translation unit (the thirteen gameplay
# plugin suites alone add several thousand inlined template instantiations). Debug builds exceed the
# default COFF section budget and stop with C1128, so this one target asks for the larger object
# format. It is a compiler-capacity switch only: no diagnostic is suppressed and `/W4` still applies.
if(MSVC)
	target_compile_options(MahoSandbox PRIVATE /bigobj)
endif()