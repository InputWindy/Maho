# `VoxelSDF.dll` — the INDEPENDENT voxel / signed-distance-field mechanism (Batch 2, subtask 2A):
# a two-level sparse brick volume (L1 `R32_UInt` indirection + L2 `R8_UNorm` physical brick pool with a
# 1-texel protective border), a pure-CPU exact mesh-to-SDF baker with a native `.masset` payload, and a
# four-cascade toroidal 3D clipmap whose upload is recorded into the caller's command list (never a
# blocking upload), plus the standard GLSL snippet `KVoxelSdfGlsl` a compute pass includes.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS VoxelSDF.dll`):
#   INTERFACE_DEPS  Math             (`Public/VoxelSDF/IVoxelSDF.h` names `FVec3` / `FMat4`)
#                   RHI.Interfaces    (`FRHITextureHandle` / `IRHICommandList` in the GPU half:
#                                      header-only, so `RHI.dll` is reached at RUN time through
#                                      `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Render.Interfaces (`IRenderFeature` / `IRDGBuilder` in the Private sources only)
#                   Asset.Interfaces  (`Public/VoxelSDF/VoxelSDFCodec.h` names the `.masset` container;
#                                      the Hub itself is probed through `GetAssetService()`)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `NanoMesh` / `GPUDriven` / `VirtualTexture` /
# `SpatialAccel` / `SurfaceCache` interface and its sources include no such header. A consumer links only
# the header-only `VoxelSDF.Interfaces` target and resolves `GetVoxelSDF()` at run time, so the whole
# mechanism disappears from the process (and every consumer falls back to its own path) when this DLL is
# not installed.
#
# `Math` / `RHI` / `Render` / `Asset` are all configured BEFORE this directory in `Plugins/CMakeLists.txt`
# (it sits right after `Render`), so naming their header-only `.Interfaces` targets here is a forward
# reference the configure order already satisfies.
maho_add_plugin(
	NAME VoxelSDF
	TYPE Runtime
	HEADERS
		Public/VoxelSDF/IVoxelSDF.h
		Public/VoxelSDF/VoxelSDFCodec.h
		Private/MeshSdfBaker.h
	SOURCES
		Private/VoxelSDFModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Asset.Interfaces
		Log.Interfaces
)
