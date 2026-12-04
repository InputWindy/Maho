add_executable(MahoSandbox
	Private/Main.cpp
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
# `PCGGeom` (S2.1) is the same kind of build-order-only entry: `TestPCGGeomPlugin` installs the engine's
# procedural geometry plugin ALONE (no Log, no Platform, no RHI, no Render) and drives every primitive,
# the polygon triangulator, the vertex weathering, the batcher, the rig and the analytic 2-bone IK.
#
# `PCGTex2D` / `PCGAudio` (S2.3) are build-order-only as well: `TestPCGTex2DAndAudioPlugins` installs each
# one ALONE and drives the whole CPU bake / synthesis surface. `PCGAudio` is started in its SILENT mode, so
# the sandbox asserts on the REAL software mixer output (`MixFramesForTest`) on a machine with no sound
# card at all -- no device, no audio thread, no test-only mock.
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
# `GPUParticles` (M3-B) is the same kind of entry: `TestGPUParticlesPlugin` installs the GPU-particle
# plugin ALONE (no Log, no Platform, no RHI, no Render, no VoxelSDF) and grades the whole CPU half -- the
# 3D curl-noise field's numerical divergence (`|div v| < 1e-3`, which is what a discrete `curl(psi)` gives
# for free because the mixed partials cancel in the same central difference), the lossless spawn-rate
# accumulator, the lifetime expiry + slot recycling of a 40-frame run, the `GroundPlaneY` bounce
# (clamped onto the floor, `vel.y` reversed and scaled by `Restitution`, the tangential speed damped by
# `Friction`, energy strictly lost) and the external SDF resolve (pushed back out to `radius` from the
# surface, a real upward bounce, zero penetration) -- through `Maho::GetGPUParticles()`, so
# `GPUParticles.lib` is never linked.
add_dependencies(MahoSandbox SandboxPlugin Paths Config Log ECS GameWorld SceneMirror UI Asset
	StandardAssets RenderKit Script LuaScript VFS Reflect Archive Transaction FileWatch Platform
	Physics NanoMesh ScriptBindings PCGGeom PCGScatter PCGTex2D PCGAudio VirtualTexture SpatialAccel
	VoxelSDF SurfaceCache Atmosphere PostProcess Terrain Water Foliage VolumetricCloud GPUParticles)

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
	PCGGeom.Interfaces
	# `PCGScatter/IPCGScatter.h` (M4-B installs the plugin ALONE first -- proving it has no runtime
	# dependency at all -- scatters a three-layer ecology over a real height field, audits every spacing /
	# suppression / spline / filter rule, and then drives the whole `PCGGeom -> NanoMesh + MeshSDF ->
	# `.masset` -> VFS -> decode` production loop) is header-only too: include paths only, zero `.lib`.
	# Its `NanoMesh.Interfaces` / `VoxelSDF.Interfaces` / `Asset.Interfaces` dependencies are the same
	# headers this target already names transitively.
	PCGScatter.Interfaces
	PCGTex2D.Interfaces
	PCGAudio.Interfaces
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
	# `GPUParticles/IGPUParticles.h` (M3-B grades the 64 B record layout, the divergence-free curl field, the
	# spawn-rate accumulator, the lifetime recycling, both collision paths and the Reverse-Z soft-depth
	# linearisation -- and re-exposes the header-only `KVoxelSdfGlsl` snippet its stages reuse) is header-only
	# too: include paths only, zero `.lib`. `VoxelSDF.Interfaces` above already supplies the voxel snippet.
	GPUParticles.Interfaces
)
target_include_directories(MahoSandbox PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/Public"
	"${CMAKE_SOURCE_DIR}/Samples/SandboxInterfaces/Public"
)
target_compile_features(MahoSandbox PRIVATE cxx_std_20)