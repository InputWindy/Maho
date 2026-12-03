# Anonymous UI renderer plugin (`UIFeature.dll`): the ONE ImGui translation boundary of the engine.
#
# Third-party isolation, as a build-level guarantee rather than a convention:
#   - `ThirdParty/imgui/` (ImGui 1.91.9 Docking, 10 core files, ZERO `imgui_impl_*` backend) is compiled
#     PRIVATE into this DLL only. No other target has that include path, so no other plugin can even
#     accidentally see `<imgui.h>`;
#   - the four third-party `.cpp` files are pinned to `/W0`: our own `UIRenderer.cpp` /
#     `UIFeatureModule.cpp` / `UITheme.cpp` stay on the project's `/W4 /permissive-` and must keep 0
#     warnings;
#   - `Private/UITheme.cpp` is the ONE place a colour / rounding / padding value is spelled: it is the
#     port of the legacy Maho editor's tuned ImGuiStyle, and it stays inside this translation boundary
#     so `EditorCore` and every `Projects/DefaultGame/Plugins/Editor/*` plugin can stay `<imgui.h>`-free;
#   - PRIVATE links are the header-only interface targets (`UI.Interfaces` / `Render.Interfaces` /
#     `RenderKit.Interfaces` / `RHI.Interfaces` / `Platform.Interfaces` / `Log.Interfaces` / `Math`), so
#     this DLL's PE import table can never contain `UI.dll`, `Render.dll`, `RenderKit.dll`, `RHI.dll`,
#     `Platform.dll` or `vulkan-1.dll`.
#   - there is NO `Public/` directory: nothing includes `UIFeature`, it only registers itself into
#     `IRenderService` and `IUIFeatureService`.
maho_add_plugin(
	NAME UIFeature
	TYPE Runtime
	HEADERS
		Private/UIRenderer.h
		Private/UITheme.h
	SOURCES
		Private/UIRenderer.cpp
		Private/UITheme.cpp
		Private/UIFeatureModule.cpp
		${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui.cpp
		${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui_draw.cpp
		${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui_tables.cpp
		${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui_widgets.cpp
	PRIVATE_DEPS
		UI.Interfaces
		Render.Interfaces
		RenderKit.Interfaces
		RHI.Interfaces
		Platform.Interfaces
		Log.Interfaces
		Math
)

target_include_directories(UIFeature PRIVATE "${CMAKE_SOURCE_DIR}/ThirdParty/imgui")

if(MSVC)
	# Third-party sources only: /W0 keeps ImGui's own warnings out of our 0-warning gate without
	# weakening a single one of our translation units. Source-level COMPILE_OPTIONS are appended after
	# the target-level /W4, so the last switch wins.
	set_source_files_properties(
		"${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui.cpp"
		"${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui_draw.cpp"
		"${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui_tables.cpp"
		"${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui_widgets.cpp"
		PROPERTIES COMPILE_OPTIONS "/W0"
	)
endif()