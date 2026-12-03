/// @file
/// @brief Implements the two built-in palettes of `UI/Public/UI/IUI.h`'s `EUIThemeType`.
///
/// The values below are a byte-for-byte port of the legacy Maho editor:
///   the legacy `ExampleEditor/Private/ImGuiTheme.cpp` ->
///   `BuildDefaultColors()` (58 colours) / `BuildDefaultStyles()` (34 metrics) /
///   `ApplyMahoNightTheme()` (the two enum-style fields).
///
/// Only this translation unit (and `UIFeatureModule.cpp` / `UIRenderer.cpp`) of the whole engine sees
/// `<imgui.h>`: every consumer names a palette by `EUIThemeType` instead.

#include "UITheme.h"

#include <imgui.h>

namespace Maho::UIFeatureDetail
{

namespace
{

/// @brief One tuned colour slot: the GUIs colour id + its legacy-tuned RGBA value.
///
/// The ORDER is the legacy theme's own group order (text -> faces -> borders -> input frames ->
/// interactive -> tabs -> docking -> plot -> overlays) so this table stays diff-able against
/// `ImGuiTheme.cpp`'s `GEntries` + `BuildDefaultColors()`.
struct FThemeColor
{
	ImGuiCol Id;
	float    R;
	float    G;
	float    B;
	float    A;
};

/// @brief The 58 colours of the editor's night chrome. Alpha 0 entries are deliberate: the legacy editor
///        tuned ImGui's borders / headers / popups / tabs to INVISIBLE so only the panel faces read.
constexpr FThemeColor KMahoEditorDarkColors[] = {
	// Text.
	{ ImGuiCol_Text, 1.000000f, 1.000000f, 1.000000f, 1.000000f },
	{ ImGuiCol_TextDisabled, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TextLink, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TextSelectedBg, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_CheckMark, 1.000000f, 1.000000f, 1.000000f, 0.000000f },

	// Faces -- the near-black backgrounds.
	{ ImGuiCol_WindowBg, 0.044053f, 0.044053f, 0.044053f, 1.000000f },
	{ ImGuiCol_ChildBg, 0.026432f, 0.026432f, 0.026432f, 1.000000f },
	{ ImGuiCol_PopupBg, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_MenuBarBg, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TableHeaderBg, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TitleBg, 0.026432f, 0.026432f, 0.026432f, 1.000000f },
	{ ImGuiCol_TitleBgActive, 0.026432f, 0.026432f, 0.026432f, 1.000000f },
	{ ImGuiCol_TitleBgCollapsed, 0.026432f, 0.026432f, 0.026432f, 1.000000f },

	// Border / recess.
	{ ImGuiCol_Border, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_BorderShadow, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_Separator, 0.026432f, 0.026432f, 0.026432f, 1.000000f },
	{ ImGuiCol_SeparatorHovered, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_SeparatorActive, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TableBorderStrong, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TableBorderLight, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TableRowBg, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TableRowBgAlt, 1.000000f, 1.000000f, 1.000000f, 0.000000f },

	// Input frames (recessed inside a panel).
	{ ImGuiCol_FrameBg, 0.026432f, 0.026315f, 0.026315f, 1.000000f },
	{ ImGuiCol_FrameBgHovered, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_FrameBgActive, 0.058824f, 0.058824f, 0.058824f, 1.000000f },

	// Interactive / emphasis faces.
	{ ImGuiCol_Button, 0.083700f, 0.083700f, 0.083700f, 1.000000f },
	{ ImGuiCol_ButtonHovered, 0.083700f, 0.083700f, 0.083700f, 1.000000f },
	{ ImGuiCol_ButtonActive, 0.158590f, 0.155796f, 0.155796f, 1.000000f },
	{ ImGuiCol_Header, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_HeaderHovered, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_HeaderActive, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_ScrollbarBg, 0.066079f, 0.066079f, 0.066079f, 1.000000f },
	{ ImGuiCol_ScrollbarGrab, 0.105727f, 0.105727f, 0.105727f, 1.000000f },
	{ ImGuiCol_ScrollbarGrabHovered, 0.105727f, 0.105727f, 0.105727f, 1.000000f },
	{ ImGuiCol_ScrollbarGrabActive, 0.154185f, 0.154185f, 0.154185f, 1.000000f },
	{ ImGuiCol_SliderGrab, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_SliderGrabActive, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_ResizeGrip, 0.105727f, 0.105727f, 0.105727f, 1.000000f },
	{ ImGuiCol_ResizeGripHovered, 0.105727f, 0.105727f, 0.105727f, 1.000000f },
	{ ImGuiCol_ResizeGripActive, 0.154185f, 0.154185f, 0.154185f, 1.000000f },

	// Tabs.
	{ ImGuiCol_Tab, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TabHovered, 0.044053f, 0.044053f, 0.044053f, 1.000000f },
	{ ImGuiCol_TabSelected, 0.044053f, 0.044053f, 0.044053f, 1.000000f },
	{ ImGuiCol_TabSelectedOverline, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TabDimmed, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TabDimmedSelected, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_TabDimmedSelectedOverline, 1.000000f, 1.000000f, 1.000000f, 0.000000f },

	// Docking preview / empty area.
	{ ImGuiCol_DockingPreview, 0.264317f, 0.264317f, 0.264317f, 1.000000f },
	{ ImGuiCol_DockingEmptyBg, 0.264317f, 0.264317f, 0.264317f, 1.000000f },

	// Plot.
	{ ImGuiCol_PlotLines, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_PlotLinesHovered, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_PlotHistogram, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_PlotHistogramHovered, 1.000000f, 1.000000f, 1.000000f, 0.000000f },

	// Diagnostics / overlays.
	{ ImGuiCol_DragDropTarget, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_NavCursor, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_NavWindowingHighlight, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_NavWindowingDimBg, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
	{ ImGuiCol_ModalWindowDimBg, 1.000000f, 1.000000f, 1.000000f, 0.000000f },
};

constexpr int KThemeColorCount = static_cast<int>(sizeof(KMahoEditorDarkColors) / sizeof(KMahoEditorDarkColors[0]));

/// @brief The 34 numeric metrics of the legacy theme (`GStyles` + `BuildDefaultStyles()`), applied to the
///        live style. Every field the legacy table did not expose is left alone on purpose: the legacy
///        editor's `ImGuiStyle` ctor baseline and this port's `StyleColorsDark()` baseline are identical.
void ApplyMahoEditorDarkMetrics(ImGuiStyle& Style)
{
	// General.
	Style.Alpha                 = 1.0f;
	Style.DisabledAlpha         = 0.38f;
	Style.WindowPadding         = ImVec2(5.0f, 5.0f);
	Style.WindowRounding        = 0.0f;
	Style.WindowBorderSize      = 0.0f;
	Style.WindowMinSize         = ImVec2(95.0f, 48.0f);
	Style.DockingSeparatorSize  = 4.0f;

	// Child / popup.
	Style.ChildRounding         = 0.0f;
	Style.ChildBorderSize       = 0.0f;
	Style.PopupRounding         = 2.0f;
	Style.PopupBorderSize       = 1.0f;

	// Frame.
	Style.FramePadding          = ImVec2(0.0f, 5.0f);
	Style.FrameRounding         = 2.0f;
	Style.FrameBorderSize       = 0.0f;

	// Spacing.
	Style.ItemSpacing           = ImVec2(5.0f, 5.0f);
	Style.ItemInnerSpacing      = ImVec2(1.0f, 1.0f);
	Style.CellPadding           = ImVec2(5.0f, 5.0f);
	Style.IndentSpacing         = 16.0f;
	Style.ColumnsMinSpacing     = 4.0f;

	// Scrollbar / grab.
	Style.ScrollbarSize         = 15.0f;
	Style.ScrollbarRounding     = 1.0f;
	Style.GrabMinSize           = 40.0f;
	Style.GrabRounding          = 2.0f;

	// Tabs.
	Style.TabRounding           = 3.0f;
	Style.TabBorderSize         = 0.0f;
	Style.TabBarBorderSize      = 0.0f;
	Style.TabBarOverlineSize    = 2.0f;
	Style.TabCloseButtonMinWidthSelected   = -1.0f;
	Style.TabCloseButtonMinWidthUnselected = 0.0f;

	// Text align.
	Style.ButtonTextAlign       = ImVec2(0.5f, 0.5f);
	Style.SelectableTextAlign   = ImVec2(0.0f, 0.0f);

	// Separator.
	Style.SeparatorTextBorderSize = 1.0f;
	Style.SeparatorTextAlign      = ImVec2(0.0f, 0.5f);
	Style.SeparatorTextPadding    = ImVec2(10.0f, 2.0f);
}

/// @brief The legacy editor's tuned night chrome: chrome-less panels, black dock gutters ("black
///        dock-chassis gutters" in the legacy header), a tab strip that reads as a face rather than a tab.
void ApplyMahoEditorDark()
{
	// Start from the SAME baseline the legacy context had (an `ImGuiStyle` ctor == `StyleColorsDark`),
	// so every field the legacy theme never exposed keeps its library default instead of whatever a
	// previously applied palette left behind. Also makes Default <-> MahoEditorDark idempotent.
	ImGui::StyleColorsDark();

	ImGuiStyle& Style = ImGui::GetStyle();

	// Enum-style fields (not numerically exposed by the legacy theme table).
	Style.WindowMenuButtonPosition = ImGuiDir_None;
	Style.ColorButtonPosition      = ImGuiDir_Right;

	ApplyMahoEditorDarkMetrics(Style);

	for (int Index = 0; Index < KThemeColorCount; ++Index)
	{
		const FThemeColor& Entry        = KMahoEditorDarkColors[Index];
		Style.Colors[Entry.Id]          = ImVec4(Entry.R, Entry.G, Entry.B, Entry.A);
	}
}

} // namespace

void ApplyUITheme(EUIThemeType Type)
{
	switch (Type)
	{
	case EUIThemeType::MahoEditorDark:
		ApplyMahoEditorDark();
		break;
	case EUIThemeType::Default:
	default:
		// The stock look, and the state a fresh context is in: every engine process that never asks for
		// the editor palette (the game demos included) renders byte-for-byte as it did before.
		ImGui::StyleColorsDark();
		break;
	}
}

const char* GetUIThemeName(EUIThemeType Type) noexcept
{
	switch (Type)
	{
	case EUIThemeType::MahoEditorDark: return "MahoEditorDark";
	case EUIThemeType::Default:
	default:                           return "Default";
	}
}

} // namespace Maho::UIFeatureDetail