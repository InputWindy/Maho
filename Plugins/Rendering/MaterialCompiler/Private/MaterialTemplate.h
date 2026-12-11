/// @file
/// @brief The NAMED-parameter template engine plus the `#line` round trip that turns a `shaderc` error back
///        into `(Section, Line)` of the author's `.mmat` block.
///
/// Both halves are direct ports of UE's mechanism, and both exist because the alternative is unacceptable
/// for a human AND for an Agent:
///   - **Named, not positional.** `%{surface_code}` cannot be mismatched by inserting a new placeholder,
///     which is exactly why UE replaced its `%s` template with `FStringTemplateResolver`
///     (`Engine/Source/Runtime/Engine/Private/Materials/StringTemplate.h:12-169`).
///   - **Every block carries its own line base.** The emitted GLSL puts `#line 10001` in front of the
///     surface block, `#line 20001` in front of the vertex-offset block and `#line 30001` in front of the
///     custom-lighting block, so `shaderc` reports `"...frag:10003: error: ..."` and the mapper answers
///     "SurfaceCode line 3" instead of "generated GLSL line 812"
///     (UE `MaterialSourceTemplate.cpp:108-129` does the same with a line offset per block).
#pragma once

#include <Material/MaterialTypes.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

/// @brief The `#line` base of the sandboxed `SurfaceCode` block (the first author line becomes 10001).
inline constexpr std::uint32_t KSurfaceCodeLineBase = 10001u;

/// @brief The `#line` base of the sandboxed `VertexOffsetCode` block.
inline constexpr std::uint32_t KVertexOffsetLineBase = 20001u;

/// @brief The `#line` base of the sandboxed `CustomLightingCode` block.
inline constexpr std::uint32_t KCustomLightingLineBase = 30001u;

/// @brief The `Section` name reported for a failure inside the fixed emitter (not in author code).
inline constexpr const char* KTemplateSection = "Template";

/// @brief The `Section` name of the surface block (`FMaterialCompileDiagnostic::Section`).
inline constexpr const char* KSurfaceSection = "SurfaceCode";

/// @brief The `Section` name of the world-position-offset block.
inline constexpr const char* KVertexOffsetSection = "VertexOffsetCode";

/// @brief The `Section` name of the custom-lighting block.
inline constexpr const char* KCustomLightingSection = "CustomLightingCode";

/// @brief Substitutes every `%{name}` placeholder in `TemplateValue`.
///
/// Syntax (frozen):
///   - `%{name}`      — replaced by `Params[name]`; an UNKNOWN name is an ERROR (never silently empty, that
///                      would emit a shader with a hole in it);
///   - `%%`           — a literal `%`;
///   - every other `%` is a literal.
/// The substitution is single-pass: a replacement's own `%{...}` text is never rescanned, so injecting
/// author code can never re-trigger the engine (that would be a template-injection hole).
/// @param OutText Receives the expanded text.
/// @param OutError Set to the first unknown placeholder (`""` on success).
/// @return `true` on success.
[[nodiscard]] bool ApplyNamedTemplate(std::string_view TemplateValue,
	const std::vector<std::pair<std::string, std::string>>& Params, std::string& OutText,
	std::string& OutError);

/// @brief Parses `shaderc`'s text and fills the structured diagnostic, mapping line bases back to sections.
///
/// Recognized shape (one diagnostic per line, `shaderc`'s own format):
/// ```text
/// <file>.frag:10003: error: 'foo' : undeclared identifier
/// ```
/// A line whose number falls inside one of the three block ranges is attributed to that section with a
/// 1-based line RELATIVE to the author's block; anything else (a template-level error, GLSL version
/// mismatch, ...) keeps `Section == "Template"` and `Line == 0`.
/// @param RawLog     The complete compiler output.
/// @param ShaderName The `<name><suffix>` the compiler prints (used only to reject foreign lines).
/// @param OutDiag    Receives `bSuccess == false`, `Section`, `Line`, `Column`, `Message`, `RawCompilerLog`.
void MapCompilerDiagnostics(std::string_view RawLog, std::string_view ShaderName,
	FMaterialCompileDiagnostic& OutDiag);

/// @brief `true` when `Line` lies inside `[Base, Base + KMaterialMaxBlockLines)`.
[[nodiscard]] bool IsAuthorBlockLine(std::uint32_t Base, std::uint32_t Line) noexcept;

/// @brief How many author lines one block may occupy before the line mapping becomes ambiguous.
inline constexpr std::uint32_t KMaterialMaxBlockLines = 8000u;

} // namespace Maho::MaterialDetail
