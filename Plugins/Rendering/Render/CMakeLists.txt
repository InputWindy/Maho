# Anonymous render plugin: the FLAT RDG (`Render.dll`) built on the host's single `FTaskSystem`.
#
# This target is PURE MECHANISM: the frame graph (`Private/RDGBuilder.*`), the named persistent
# render-target registry, the multi-stream geometry pool, the vertex-factory registry and the PSO cache
# (`Private/RenderModule.cpp`). It contains NO concrete topology, NO clear colour, NO built-in mesh, NO
# built-in vertex factory, NO shader source and NO built-in program: every one of those belongs to a
# consumer (`RenderKit`, `SceneRenderer`, a project). That is why this manifest embeds zero GLSL, generates
# zero headers and registers zero programs -- the whole target is two translation units and three headers.
#
# There is therefore NO build-time shader work in this file at all: no embedded `.glsl`, no generated UBO
# block, no program declaration. A shader is owned by the plugin that DISPATCHES it, and the engine's built-in
# programs are baked offline into `ShaderLibrary.bin` by `cmake/MahoOfflineShaderPack.py`; a consumer fetches
# SPIR-V from that library through `IShaderProgramLibrary::AcquireProgramForDevice`. This target has no shader
# compiler, no `shaderc`, no `find_package(Vulkan)` and no skinning / animation ABI of its own.
#
# Third-party isolation, as a build-level guarantee rather than a convention:
#   - `Public/Render/IRender.h` stays zero-third-party (Core + TaskSystem + Math + RHI + Shader interface
#     headers);
#   - the generated `Render.Interfaces` target carries include paths ONLY, so a consumer never puts
#     `Render.dll` into its PE import table (`dumpbin /DEPENDENTS Render.dll` = MahoCore + CRT + KERNEL32);
#   - `AdditionalIncludeDirectories` of `Render.vcxproj` contains no `Asset` and no `Projects` path.
maho_add_plugin(
	NAME Render
	TYPE Runtime
	HEADERS
		Public/Render/IRender.h
		Public/Render/FrameUpload.h
		# `IRender.h` includes it, and it owns the stage / part / desc vocabulary the RDG passes carry --
		# header-only, no translation unit, no export.
		Public/Render/ShaderProgramDesc.h
		Public/Render/VertexFactory.h
	SOURCES
		Private/RDGBuilder.cpp
		Private/RenderModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		# `Public/Render/ShaderProgramDesc.h` and `Public/Render/IRender.h` take their stage / platform
		# enumerations from `<Shader/ShaderPlatform.h>`. `ShaderProgram.Interfaces` is the header-only
		# Runtime interface target (include paths + `Math`), never a `.lib`, so `Render.dll` still imports
		# nothing but MahoCore + CRT + KERNEL32.
		ShaderProgram.Interfaces
	PRIVATE_DEPS
		Platform.Interfaces
		Config.Interfaces
		Log.Interfaces
)
