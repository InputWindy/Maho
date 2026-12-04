# `SpatialAccel.dll` — the INDUSTRIAL spatial-acceleration mechanism (phase ① of the AAA foundation):
# a 64-byte cache-line BVH2 with INLINED child AABBs and stackless miss links, three builders
# (16-bin SAH for static BLAS, 30-bit Morton LBVH for a per-frame TLAS, and an in-place O(N) refit),
# three exact CPU queries (ray / frustum / sphere) and the GPU upload + the standard GLSL traversal
# snippet a compute pass includes.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS SpatialAccel.dll`):
#   INTERFACE_DEPS  Math             (`Public/SpatialAccel/ISpatialAccel.h` names `FVec3` / `FVec4`)
#                   RHI.Interfaces    (the GPU upload entry points take `FRHIBufferHandle` + `IRHI&`:
#                                      header-only, so `RHI.dll` is reached at RUN time through
#                                      `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Render.Interfaces (nothing today; the include path stays available for a future
#                                      GPU-timing scope, exactly like every other RHI consumer)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO geometry / streaming / virtual-texturing interface and its
# sources include no such header. A consumer links only the header-only `SpatialAccel.Interfaces` target
# and resolves `GetSpatialAccel()` at run time, so the whole hierarchy disappears from the process -- and
# every consumer falls back to its own flat path -- when this DLL is not installed.
#
# `Math` / `RHI` are configured BEFORE this directory in `Plugins/CMakeLists.txt` (it sits right after
# `Render`), so naming their header-only `.Interfaces` targets here is a forward reference the configure
# order already satisfies.
maho_add_plugin(
	NAME SpatialAccel
	TYPE Runtime
	HEADERS
		Public/SpatialAccel/ISpatialAccel.h
		Private/BvhBuilder.h
	SOURCES
		Private/SpatialAccelModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)
