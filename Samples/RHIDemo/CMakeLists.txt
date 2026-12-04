# End-to-end verification executable for the Step 2.2 RHI plugin (plus the S1.1 / S2.2 render + GPU
# material slices it now covers).
#
# It links NO plugin DLL: only the anonymous-host runtime (`MahoRuntime`) and header-only interface
# targets. `RHI` / `Platform` / `Config` / `Log` / `Render` / `PCGMaterial` reach it exclusively through
# `Maho::GetService<T>()` at runtime, so the PE import table of MahoRHIDemo.exe can never contain
# RHI.dll, Render.dll or PCGMaterial.dll (verified with `dumpbin /DEPENDENTS`).
add_executable(MahoRHIDemo
	Private/Main.cpp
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
# `GPUParticles` (M3-B) is the same kind of entry: `GPUParticles.dll` is installed by `StartupModules` and
# resolved through `Maho::GetGPUParticles()`, so this target names only its header-only `.Interfaces` target.
# `P4.8` builds a sphere SDF through the SEPARATE `VoxelSDF` plugin, hands its two 3D textures to the particle
# plugin as bare handles, runs 25 frames of `Emit -> Simulate -> Compact -> Draw`, and grades the readback
# (zero penetrations, a real rebound, ONE indirect draw per frame) -- zero `.lib`, zero `vulkan.h`.
add_dependencies(MahoRHIDemo Paths Name Config Log Platform RHI Render PCGMaterial PCGGeom PCGScatter
	GPUDriven NanoMesh VFS VirtualTexture SpatialAccel VoxelSDF SurfaceCache Atmosphere PostProcess
	Terrain Water Foliage VolumetricCloud GPUParticles)

target_link_libraries(MahoRHIDemo PRIVATE
	MahoRuntime
	Paths.Interfaces
	Name.Interfaces
	Config.Interfaces
	Log.Interfaces
	Platform.Interfaces
	RHI.Interfaces
	Render.Interfaces
	PCGMaterial.Interfaces
	# `PCGGeom/IPCGGeom.h` (M4-A's four fantasy generators) and `PCGScatter/IPCGScatter.h` (M4-B's
	# blue-noise scatter + the `PCGGeom -> NanoMesh + MeshSDF -> .masset` bakery) are header-only too:
	# `P4.9` drives both through `Maho::GetPCGGeomService()` / `Maho::GetPCGScatter()` and never links a
	# `.lib`, so the demo's PE import table stays free of both DLLs. Their `NanoMesh.Interfaces` /
	# `VoxelSDF.Interfaces` / `Asset.Interfaces` / `VFS.Interfaces` dependencies are the same headers this
	# target already names transitively.
	PCGGeom.Interfaces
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
	# `GPUParticles/IGPUParticles.h` (P4.8 drives the whole particle loop, imports the public
	# `KParticlesGlsl` snippet -- which itself re-exposes the header-only `KVoxelSdfGlsl` -- and hands the
	# plugin two bare `VoxelSDF` textures plus a plain CPU callback) is header-only too: include paths only,
	# zero `.lib`.
	GPUParticles.Interfaces
)
target_compile_features(MahoRHIDemo PRIVATE cxx_std_20)

add_custom_command(TARGET MahoRHIDemo POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:MahoRHIDemo>/Config"
	COMMAND ${CMAKE_COMMAND} -E copy_if_different
		"${CMAKE_CURRENT_SOURCE_DIR}/Config/DefaultEngine.ini"
		"$<TARGET_FILE_DIR:MahoRHIDemo>/Config/DefaultEngine.ini"
	COMMENT "Copying DefaultEngine.ini next to MahoRHIDemo"
)