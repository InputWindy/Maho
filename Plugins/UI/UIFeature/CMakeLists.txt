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
		# The declarative source of the plugin's push-constant range. ONE `.block` for THREE stages:
		# the vertex, the classic coverage and the MSDF fragment stage declare the same GLSL block name
		# with the same members at the same offsets, so the member list is written once.
		# `maho_generate_ubo_layout` (see the call below) turns it into
		# `GeneratedUboLayout/UIPushConstant.generated.h`; listed here for IDE grouping only.
		Private/Shaders/Blocks/UIPushConstant.block
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h`
		# (see the `maho_embed_shaders` call below). Listed for IDE grouping only.
		Private/Shaders/KFragmentShader.glsl
		Private/Shaders/KMsdfFragmentShader.glsl
		Private/Shaders/KVertexShader.glsl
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

# ── GLSL sources (pure `.glsl`, embedded at BUILD time)
#    Contract + pitfalls: docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md §1 and Appendix A.
#
# Each kernel is now a real shader source file under `Private/Shaders/`, with `#version ...` at byte 0
# wherever the legacy literal carried one (a few are BODIES appended to a shared snippet, exactly as
# before -- they are fragments, not standalone shaders, and stay that way byte for byte).
# `maho_embed_shaders` regenerates `Shaders/<VarName>.glsl.h` in the build tree from these files,
# holding the SAME BYTES, so the C++ changed only by the `#include` path (plus, where a site sat inside
# a function or a struct, one statement that binds the legacy name to the embedded variable).
#
# The file stem IS the C++ variable name (contract 1.1). The legacy `/// @file / @brief / 原文件:行号`
# block lives HERE and not inside the `.glsl`: the embedded bytes are the frozen shader text, and a
# leading comment would push `#version` off byte 0.
#
#   KFragmentShader.glsl                     Fragment stage: the font atlas (or a UI image) modulated by the interpolated vertex colour.
#                                            was Projects/DefaultGame/Plugins/UIFeature/Private/UIRenderer.cpp:87-107; legacy declaration `constexpr const char* KFragmentShader`; UE provenance: none recorded above the original definition.
#   KMsdfFragmentShader.glsl                 Fragment stage of the MSDF pipeline (Wave 2C.1): `median(r, g, b)` + `fwidth` anti-aliasing.
#                                            was Projects/DefaultGame/Plugins/UIFeature/Private/UIRenderer.cpp:117-150; legacy declaration `constexpr const char* KMsdfFragmentShader`; UE provenance: none recorded above the original definition.
#   KVertexShader.glsl                       Vertex stage: pixel coordinates -> clip space, packed colour unpacked by hand.
#                                            was Projects/DefaultGame/Plugins/UIFeature/Private/UIRenderer.cpp:57-81; legacy declaration `constexpr const char* KVertexShader`; UE provenance: none recorded above the original definition.

maho_embed_shaders(TARGET UIFeature)

# ── The UI push-constant range, generated from its `.block` declaration ────────────────────────────
#
# ONE `GeneratedUboLayout/UIPushConstant.generated.h`, holding -- from ONE std430 pass -- the
# `KUIPushConstantBlockBytes` (24, i.e. the 20 B member span plus std430 tail padding), the
# per-field `Offset_` / `Span_` constants and `KUIPushConstantBlockGlsl` (the GLSL declaration
# itself, every member carrying `layout(offset = N)`).
#
# All THREE stages carry the single line `//@MAHO_UBO_BLOCK@` where their
# `layout(push_constant) uniform UIPushConstantBlock { ... } uPC;` used to sit, and
# `BuildUIStageSource` / `SpliceBlockMarker` (`Private/UIRenderer.cpp`) replace it with the SAME
# generated text while the renderer assembles each stage: one `.block` for the vertex, the coverage
# and the MSDF stage, and no member list spelled anywhere else. The pushed range stays the 20 bytes
# of members (`sizeof(FUIPushConstants)`), which is a STRICT PREFIX of the 24 B declaration -- legal
# because Vulkan requires the pipeline layout's `VkPushConstantRange` to cover what a stage declares,
# not to equal it.
#
# The build-side directory is added PRIVATE here, and this plugin has no `Public/` -- so there is no
# `UIFeature.Interfaces` target for the generator to export it through, which is exactly right for an
# anonymous feature plugin.
maho_generate_ubo_layout(TARGET UIFeature
	BLOCKS
		Private/Shaders/Blocks/UIPushConstant.block)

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