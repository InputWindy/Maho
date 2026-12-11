/// @file
/// @brief The ONE translation of `EUIThemeType` into a concrete `ImGuiStyle` -- the port of the legacy
///        Maho editor's tuned palette, kept inside the single ImGui boundary.
///
/// Architecture (the single translation boundary): every consumer -- the game HUD of an application, a
/// sample, an AI agent host -- stays `<imgui.h>`-free and only NAMES a palette
/// (`UI/Public/UI/IUI.h`'s `EUIThemeType`); this file, compiled into `UIFeature.dll`, is the only place a
/// colour, a rounding or a padding value is spelled.
///
/// What was ported (verbatim, from the legacy engine's `ExampleEditor/Private/ImGuiTheme.cpp`):
///   - the 58 tuned colours of `BuildDefaultColors()` (text -> faces -> borders -> input frames ->
///     interactive -> tabs -> docking -> plot -> overlays), including the deliberately TRANSPARENT
///     (alpha 0) slots the legacy editor tuned to make ImGui's chrome disappear;
///   - the 34 numeric metrics of `BuildDefaultStyles()` (padding / rounding / border / scrollbar / grab /
///     tab / text-align / separator), and the two enum-style fields `ApplyMahoNightTheme()` set
///     (`WindowMenuButtonPosition = None`, `ColorButtonPosition = Right`);
///   - every field the legacy theme did NOT touch is left at the library's own default, exactly as the
///     legacy code left it (it started from the same `StyleColorsDark()` baseline this port starts from).
///
/// What was deliberately NOT ported: the legacy editor's live-tuning theme panel + its
/// `Saved/editor_theme.theme` persistence (`EditorTheme.cpp`'s `FEditorTheme`) -- a *panel* feature, not
/// part of the palette; the tuned values it snapshots are exactly what this file restores. The legacy
/// editor loaded NO system font: `UI::BakeUIThemeFonts()` baked the library's OWN default font at the UI
/// theme's size steps (`FUITheme::Font{}` == "None", no `AddFontFromFileTTF` anywhere in the legacy
/// editor), so the faithful font port is the default atlas this plugin already uploads through
/// `FUIRenderer::CreateFontTexture` (`Fonts->GetTexDataAsRGBA32` + one `UploadTexture`), with nothing to
/// re-bake and therefore no atlas rebuild to sequence.
#pragma once

#include <UI/IUI.h>

namespace Maho::UIFeatureDetail
{

/// @brief Applies `Type` to the CURRENTLY selected GUI context's style, restoring every colour, every
///        numeric metric and both enum-style fields the legacy editor tuned.
///
/// @warning Context-thread only (the submit thread that owns the context): `FUIFeatureModule::BuildFrame`
///          is the one caller, and `SetTheme` only records the request. Calling this from a consumer
///          thread would touch the context from two threads at once, which the module forbids.
void ApplyUITheme(EUIThemeType Type);

/// @brief Log-facing name of a palette (`"Default"` / `"MahoEditorDark"`), never null.
[[nodiscard]] const char* GetUIThemeName(EUIThemeType Type) noexcept;

} // namespace Maho::UIFeatureDetail