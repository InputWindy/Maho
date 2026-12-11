# Anonymous declarative-UI plugin (`UI.dll`): the component-tree registry, and NOTHING else.
#
# Isolation, as a build-level guarantee rather than a convention:
#   - no `imgui` include path and no `imgui*` source: `UI.dll` cannot draw even by accident, and its
#     PE import table therefore contains no ImGui, no RHI / Render / Platform DLL;
#   - `Public/UI/IUI.h` needs only `Math` (FVec3 / FVec4) and the 8-byte `FRHITextureHandle` value
#     handle from the header-only `RHI.Interfaces` target, so it stays zero-third-party;
#   - `Public/UI/UIFontAtlas.h` (Wave 2C.1) is the pure-mechanism MSDF font machinery: UTF-8, grapheme
#     clusters, the multi-level fallback chain, the 3-channel distance-field reference rasterizer and the
#     `median(r, g, b)` / `fwidth` sampling core. It parses NO font file and calls NO library, so the
#     MSDF half of the upgrade needs no third-party DLL either;
#   - zero `Delegate`: interactions travel through `IUIService::PushEvent` / `DrainEvents` queues.
maho_add_plugin(
	NAME UI
	TYPE Runtime
	HEADERS
		Public/UI/IUI.h
		Public/UI/UIFontAtlas.h
	SOURCES
		Private/UIModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)