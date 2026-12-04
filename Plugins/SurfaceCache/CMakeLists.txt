# `SurfaceCache.dll` — the INDEPENDENT surface-cache mechanism (Batch 2, subtask 2B): six-face
# axis-aligned mesh cards, a variable-size 2D binary-buddy atlas, the STATIC G-Buffer capture / temporal
# Compute relighting split (`SurfaceCache.Relight`), the octahedral probe codec with a mirrored 1-texel
# guard border, and the sky `TextureCube` + 9-coefficient L2 SH bake — plus the standard GLSL snippet
# `KSurfaceCacheGlsl` a consumer pass includes.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS SurfaceCache.dll`):
#   INTERFACE_DEPS  Math             (`Public/SurfaceCache/ISurfaceCache.h` names `FVec3`)
#                   RHI.Interfaces    (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                      header-only, so `RHI.dll` is reached at RUN time through
#                                      `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderFeature` / `IRDGBuilder` / the GLSL -> SPIR-V bridge in
#                                      the Private sources only)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `NanoMesh` / `GPUDriven` / `VirtualTexture` /
# `SpatialAccel` / `VoxelSDF` interface and its sources include no such header. A consumer links only
# the header-only `SurfaceCache.Interfaces` target and resolves `GetSurfaceCache()` at run time, so the
# whole mechanism disappears from the process (and every consumer falls back to its own path) when this
# DLL is not installed.
#
# `Math` / `RHI` / `Render` are all configured BEFORE this directory in `Plugins/CMakeLists.txt` (it sits
# right after `Render`, next to the other Batch 2 independent module), so naming their header-only
# `.Interfaces` targets here is a forward reference the configure order already satisfies.
maho_add_plugin(
	NAME SurfaceCache
	TYPE Runtime
	HEADERS
		Public/SurfaceCache/ISurfaceCache.h
		Private/MeshCardBuilder.h
		Private/BuddyAtlasAllocator.h
	SOURCES
		Private/SurfaceCacheModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)
