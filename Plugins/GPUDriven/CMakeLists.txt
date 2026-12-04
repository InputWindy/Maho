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
maho_add_plugin(
	NAME GPUDriven
	TYPE Runtime
	HEADERS
		Public/GPUDriven/IGPUDriven.h
		Public/GPUDriven/IGPUDrivenStage.h
		Public/GPUDriven/Hzb.h
		Private/GPUDrivenInternal.h
		Private/GPUDrivenShaders.h
	SOURCES
		Private/GPUDrivenModule.cpp
	INTERFACE_DEPS
		Math
		NanoMesh.Interfaces
		RHI.Interfaces
		Render.Interfaces
	PRIVATE_DEPS
		RHI.Interfaces
		Render.Interfaces
		Log.Interfaces
		VFS.Interfaces
		SpatialAccel.Interfaces
)
