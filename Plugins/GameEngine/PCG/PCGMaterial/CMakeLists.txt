# Anonymous GPU PROCEDURAL-MATERIAL plugin (`PCGMaterial.dll`): 35 procedural surface kernels baked on the
# GPU by compute dispatches into a complete PBR texture triple (Albedo + ORM + Normal, each with a full
# mip chain), registered as 37 texture sets and composed into 60 named PBR presets.
#
# Zero third-party: the GLSL is a string literal in `Private/PCGMaterialShaders.h` and is compiled by
# `IRenderService::CompileGlslStageToSpirv` (the renderer's shaderc), so this target's PE import table can
# never gain a shader-compiler DLL. Zero project dependency: nothing under `Projects/DefaultGame/` is
# reachable from here -- the public ABI is the pure `IPCGMaterial.h` value header.
#
# The two compile-time contracts this file encodes:
#   - `INTERFACE_DEPS RHI.Interfaces Math`  : the PUBLIC header names `FRHITextureHandle` and `FVec2/FVec4`.
#   - `PRIVATE_DEPS  Render.Interfaces Log.Interfaces` : the SOURCES use the GLSL -> SPIR-V bridge, the
#     renderer's compute-PSO cache / RDG / `IRenderFeature`, and the header-only log macros. Both are
#     header-only interface targets -- `PCGMaterial.dll` imports MahoCore.dll + the CRT + KERNEL32.dll
#     and nothing else (verified with `dumpbin /DEPENDENTS`).
maho_add_plugin(
	NAME PCGMaterial
	TYPE Runtime
	HEADERS
		Public/PCGMaterial/IPCGMaterial.h
	SOURCES
		Private/PCGMaterialInternal.h
		Private/PCGMaterialShaders.h
		Private/PCGMaterialTables.cpp
		Private/PCGMaterialModule.cpp
		Private/PCGMaterialBake.cpp
	INTERFACE_DEPS
		RHI.Interfaces
		Math
	PRIVATE_DEPS
		Render.Interfaces
		Log.Interfaces
)