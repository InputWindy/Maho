# `SpatialAccel.dll` — the INDUSTRIAL spatial-acceleration mechanism (phase ① of the AAA foundation):
# a 64-byte cache-line BVH2 with INLINED child AABBs and stackless miss links, three builders
# (16-bin SAH for static BLAS, 30-bit Morton LBVH for a per-frame TLAS, and an in-place O(N) refit),
# three exact CPU queries (ray / frustum / sphere) and the GPU upload + the standard GLSL traversal
# snippet a compute pass includes.
#
# Wave 2 / Task W2-3 added (all still inside this target):
#   - `Private/BvhBuilder.h`: the 1 ms time-sliced SAH build state machine (SA-04, with the optional
#     host-task parallel slices and the deterministic slice-order merge), the stackless `MissLink` ray
#     walk + its validator (SA-06), the `GlobalPayloads` merge in every query (SA-09), and the swept /
#     pair queries (SA-10).
#   - `Private/DynamicBvh.h` (SA-07 / SA-08): the incremental fat-AABB tree (best-sibling insert, node
#     rotation, stable slots, free list) and its 64 KB dirty-segment accounting.
#   - `Private/BvhSerialize.h` (SA-12 / SA-10): the Magic + Version + OOM-gated binary form.
# None of them adds a dependency: `Private/` stays pure C++ over the public value header.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS SpatialAccel.dll`):
#   INTERFACE_DEPS  Math             (`Public/SpatialAccel/ISpatialAccel.h` names `FVec3` / `FVec4`)
#                   RHI.Interfaces    (the GPU upload entry points take `FRHIBufferHandle` + `IRHI&`:
#                                      header-only, so `RHI.dll` is reached at RUN time through
#                                      `Maho::GetRHI()`, never at link time)
#   PRIVATE_DEPS    Diag.Interfaces   (W0-4: `MahoDiagAdd` / `MahoDiagWarnThrottled` are header-only
#                                      probes of `GetDiagService()`, so a process without `Diag.dll`
#                                      still builds a tree and simply records nothing)
#                   Log.Interfaces    (the log macros resolve through the service registry)
#                   Render.Interfaces (nothing today; the include path stays available for a future
#                                      GPU-timing scope, exactly like every other RHI consumer)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# `Engine/Core/Public/Core/Task/TaskSystem.h` is named by `Private/SpatialAccelModule.cpp` ONLY (the
# public header forward-declares `FTaskSystem`): the time-sliced builder accepts a C function pointer
# plus an opaque user value (`Detail::FSpatialParallelExecutor`), so the pure-CPU builder header never
# pulls a task header -- and the plugin still owns NO thread of its own: every parallel slice is a
# `FTaskSystem::AddTask` closure the host schedules.
#
# The CPU half is device-free by construction: `Private/BvhBuilder.h` includes NOTHING but the public
# value header, so the SAH / LBVH builders, the refit and the three exact queries all compile and run in
# a CLI / Cook / Headless process with no RHI, no Render and no Vulkan loader. `RHI/IRHI.h` and
# `RHI/RHIDeferredDestroy.h` are pure header mechanisms (`IRHI&` in, handles out); naming
# `RHI.Interfaces` adds an include path, never an import entry.
#
# Independence red line: this target names NO geometry / streaming / virtual-texturing interface and its
# sources include no such header. A consumer links only the header-only `SpatialAccel.Interfaces` target
# and resolves `GetSpatialAccel()` at run time, so the whole hierarchy disappears from the process -- and
# every consumer falls back to its own flat path -- when this DLL is not installed.
#
# `Math` / `RHI` / `Common/Diag` are configured BEFORE this directory in `Plugins/CMakeLists.txt` (the
# `Common` subtree is first, and this target sits right after `Render`), so naming their header-only
# `.Interfaces` targets here is a forward reference the configure order already satisfies.
#
# GLSL SOURCE SEPARATION (S5, docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md Appendix A):
# the two traversal snippets are pure `.glsl` files (UTF-8, LF) and `maho_embed_shaders(TARGET SpatialAccel
# TYPE std::string_view)` below generates `Shaders/<VarName>.glsl.h` into the build tree at build time. The
# file stem IS the C++ variable name (contract 1.1), so the files carry the `K` names now
# (`SpatialBvh.glsl.h` -> `KSpatialBvhGlsl.glsl`); the only C++ edit is the `#include` PATH, and no call
# site changed. Each `.glsl` is byte-identical to the raw-string literals that used to sit in the old header
# -- `KSpatialBvhGlsl` was three adjacent literals for MSVC C2026 and is now ONE file that the build step
# re-splits at line ends.
#
# TYPE: `std::string_view`, exactly what the deleted headers declared and what the call sites require --
# `GPUDriven` does `Source.reserve(KSpatialBvhGlsl.size() ...)` / `Source.append(KSpatialBvhGlsl)`
# (`GPUDrivenShaders.h:518-520`) and `RHIDemo` builds `std::string(Maho::KSpatialBvhGlsl)` from it. A
# `const char*` would have no `.size()`.
#
# The snippets and their provenance (the doc blocks of the deleted `.glsl.h`, preserved):
#   KSpatialBvhGlsl.glsl          the BVH traversal snippet: the 64 B node, the parallel-axis masked slab
#                                 test, the ray state, the near-first TOI stack walk and the stackless
#                                 miss-link walk.
#                                 (was SpatialBvh.glsl.h; ISpatialAccel.h:1184-1611;
#                                 Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBVectorized.h:44-78
#                                 (FAABBVectorized::RaycastFast), AABBTree.h:3097-3104)
#   KSpatialBvhExactRayGlsl.glsl  the OPTIONAL exact-per-primitive ray query (binding 14): every primitive of
#                                 a leaf band tested against its own AABB, so the GPU answers exactly what the
#                                 CPU `QueryRay` answers.
#                                 (was SpatialBvhExactRay.glsl.h; ISpatialAccel.h:1624-1768; no separate UE
#                                 entry point: Maho's exact counterpart of the band-granular traversal)
maho_add_plugin(
	NAME SpatialAccel
	TYPE Runtime
	HEADERS
		Public/SpatialAccel/ISpatialAccel.h
		Private/BvhBuilder.h
		Private/DynamicBvh.h
		Private/BvhSerialize.h
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call at the end of this file). Listed for IDE grouping only.
		Public/SpatialAccel/Shaders/KSpatialBvhGlsl.glsl
		Public/SpatialAccel/Shaders/KSpatialBvhExactRayGlsl.glsl
	SOURCES
		Private/SpatialAccelModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Diag.Interfaces
		Render.Interfaces
		Log.Interfaces
)

# Generate `Shaders/<VarName>.glsl.h` for the two snippets above. Both live under
# `Public/SpatialAccel/Shaders/` and are included from `Public/SpatialAccel/ISpatialAccel.h`, so the function
# also exports the build-side include directory through `SpatialAccel.Interfaces` -- that is what lets
# `GPUDriven` (cull shader) and `RHIDemo` (P3.6b ray probe) resolve
# `#include "Shaders/KSpatialBvhGlsl.glsl.h"` out of their own `-I` list.
maho_embed_shaders(TARGET SpatialAccel TYPE std::string_view)
