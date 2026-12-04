# 《FantasyWorld》's one and only project plugin: `FantasyScene.dll` + header-only `FantasyScene.Interfaces`.
#
# This is the ONLY thing that knows what a "dawn sanctuary valley", a "SanctuarySpire", a "floating
# island" or a "golden-hour preset" is. Every engine mechanism it drives (`Atmosphere` / `Terrain` /
# `Water` / `Foliage` / `VolumetricCloud` / `GPUParticles` / `PostProcess` / `GPUDriven` / `SurfaceCache`
# / `VirtualTexture` / `VoxelSDF` / `SpatialAccel` / `PCGGeom` / `PCGMaterial` / `PCGScatter` /
# `NanoMesh` / `VFS`) is resolved ANONYMOUSLY at run time and named here only as a header-only interface.
#
# Zero cross-plugin `.lib`:
#   INTERFACE_DEPS  Math / RHI.Interfaces                     (types in the plugin's own Public header)
#   PRIVATE_DEPS    every other plugin's `.Interfaces` target (include paths only)
#   => `dumpbin /DEPENDENTS FantasyScene.dll` == MahoCore.dll + CRT + KERNEL32.dll
maho_add_plugin(
	NAME FantasyScene
	TYPE Runtime
	HEADERS
		Public/FantasyScene/IFantasyScene.h
		Private/FantasySceneRecipe.h
	SOURCES
		Private/FantasySceneModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
		Config.Interfaces
		Paths.Interfaces
		VFS.Interfaces
		Render.Interfaces
		PCGGeom.Interfaces
		PCGMaterial.Interfaces
		PCGScatter.Interfaces
		NanoMesh.Interfaces
		GPUDriven.Interfaces
		SpatialAccel.Interfaces
		SurfaceCache.Interfaces
		VirtualTexture.Interfaces
		VoxelSDF.Interfaces
		Atmosphere.Interfaces
		Terrain.Interfaces
		Water.Interfaces
		Foliage.Interfaces
		VolumetricCloud.Interfaces
		GPUParticles.Interfaces
		PostProcess.Interfaces
)
