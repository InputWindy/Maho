# Anonymous GPU-DRIVEN geometry plugin (`GPUDriven.dll`): a SoA mega geometry pool, a per-frame GPU
# scene of instances, a compute cull pass and ONE multi-draw-indirect call instead of one CPU draw per
# object. This is Step 2 of the GPU-Driven route; Step 1 (`IRHI` indirect / FillBuffer / Set 1 bindless +
# RDG buffer tracking) is already committed under `Plugins/RHI` and `Plugins/Render`.
#
# Zero cross-plugin `.lib`:
#   INTERFACE_DEPS  Math                                     (the public header names FMat4/FVec4/FVec3)
#   PRIVATE_DEPS    RHI.Interfaces Render.Interfaces Log.Interfaces   (header-only)
#   => `dumpbin /DEPENDENTS GPUDriven.dll` == MahoCore.dll + CRT + KERNEL32.dll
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
		RHI.Interfaces
	PRIVATE_DEPS
		RHI.Interfaces
		Render.Interfaces
		Log.Interfaces
)
