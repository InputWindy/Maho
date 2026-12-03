# Anonymous render plugin: the FLAT RDG (`Render.dll`) built on the host's single `FTaskSystem`.
#
# This target is PURE MECHANISM: the frame graph, the named persistent render-target registry, the
# multi-stream geometry pool, the vertex-factory registry, the PSO cache and the GLSL -> SPIR-V bridge.
# It contains NO concrete topology (no SceneColor / ViewportColor / GameCompositeColor), NO clear
# colour, NO built-in mesh and NO built-in vertex factory: every one of those is a project-side concern
# (`Projects/DefaultGame/Plugins/RenderKit`).
#
# Third-party isolation, as a build-level guarantee rather than a convention:
#   - `shaderc_combined` (from the installed Vulkan SDK) is linked PRIVATE and is the ONLY static
#     third-party library in the whole dependency graph;
#   - `shaderc/shaderc.hpp` is included by exactly one translation unit
#     (`Private/ShaderCompiler.cpp`), never by a Public header;
#   - `Public/Render/IRender.h` stays zero-third-party (Core + Math + RHI interface headers only);
#   - the generated `Render.Interfaces` target carries include paths ONLY, so a consumer never puts
#     `Render.dll` into its PE import table;
#   - `AdditionalIncludeDirectories` of `Render.vcxproj` contains no `Asset` and no `Projects` path.
#
# Debug uses `shaderc_combinedd.lib` because MSVC /MDd must never be mixed with a /MD static library:
# the C runtime is not interchangeable, and mixing produces link errors at best and heap corruption at
# worst.
find_package(Vulkan REQUIRED)

# Resolve the Vulkan SDK lib directory robustly (Vulkan_INCLUDE_DIRS -> parent/Lib, or $ENV{VULKAN_SDK}/Lib)
get_filename_component(_maho_vk_root "${Vulkan_INCLUDE_DIRS}" DIRECTORY)
set(_maho_shaderc_release "${_maho_vk_root}/Lib/shaderc_combined.lib")
set(_maho_shaderc_debug   "${_maho_vk_root}/Lib/shaderc_combinedd.lib")

if(NOT EXISTS "${_maho_shaderc_release}")
	message(FATAL_ERROR
		"Render needs '${_maho_shaderc_release}'. Install the Vulkan SDK (LunarG) and re-configure; "
		"the GLSL -> SPIR-V compiler is statically isolated inside Render.dll.")
endif()
if(NOT EXISTS "${_maho_shaderc_debug}")
	message(FATAL_ERROR
		"Render needs '${_maho_shaderc_debug}' for Debug builds (MSVC /MDd must not link the /MD "
		"shaderc_combined.lib).")
endif()

maho_add_plugin(
	NAME Render
	TYPE Runtime
	HEADERS
		Public/Render/IRender.h
		Public/Render/VertexFactory.h
	SOURCES
		Private/ShaderCompiler.cpp
		Private/RDGBuilder.cpp
		Private/RenderModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Platform.Interfaces
		Config.Interfaces
		Log.Interfaces
)

target_include_directories(Render PRIVATE "${Vulkan_INCLUDE_DIRS}")
target_link_libraries(Render PRIVATE
	$<$<CONFIG:Debug>:${_maho_shaderc_debug}>
	$<$<NOT:$<CONFIG:Debug>>:${_maho_shaderc_release}>
)

if(MSVC)
	# LNK4099 fires once per object pulled out of the SDK's prebuilt `shaderc_combinedd.lib` in a Debug
	# build: those objects record `vc140.pdb` in their debug directory and LunarG does not ship it. The
	# warning says nothing about THIS project (only that a third-party prebuilt has no PDB), and without
	# this the Debug cells would report 247 link warnings that are not ours to fix. The library is
	# statically isolated inside Render.dll, so there is no other consumer to attribute it to.
	target_link_options(Render PRIVATE /IGNORE:4099)
endif()