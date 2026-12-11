/// @file
/// @brief ACCEPTANCE SUITE for B6 / F2 — the **UIFeature** plugin's THREE assembly points migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header (the "one plugin, one test file" rhythm of the F2 batches)
///
///   1. It is the ONLY test header of the UIFeature batch. `Samples/Sandbox/Private/Main.cpp` includes
///      it AFTER the `Expect(bool, const char*)` primitive is declared and calls
///      `RunB6UIFeatureAssemblyTests()` once, next to the other F2 batches. Nothing else here is wired.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validators are
///      `constexpr` functions over a description's PARTS and the assembler is a `std::string` append
///      loop, so "the shader text this plugin compiles is exactly the text it compiled before" is a CI
///      result in a process that never created a `VkDevice`.
///   3. NO `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two
///      empty strings.
///
/// ## WHY THIS SUITE GRADES AN EQUIVALENT DESC INSTEAD OF THE PLUGIN'S OWN
///
/// `UIFeature` has **no `.Interfaces` target** (`Plugins/UI/UIFeature/CMakeLists.txt`
/// has no `Public/` directory: nothing includes the plugin, it only registers itself into
/// `IRenderService` / `IUIFeatureService`). Its generated `Shaders/*.glsl.h` and
/// `GeneratedUboLayout/UIPushConstant.generated.h` are therefore PRIVATE to `UIFeature.dll`, and
/// `MahoSandbox` has neither an include path nor an interface target through which it could reach them
/// — including one here would be a hard `C1083` in the sample.
///
/// So the suite grades the SHAPE the plugin now depends on, on a desc built with the SAME shared
/// primitives and the SAME self-imposed facts as `UIRenderer.cpp`'s three descs:
///
///   | fact                                        | where the plugin pins it            | here            |
///   |---------------------------------------------|-------------------------------------|-----------------|
///   | each `.glsl` starts with `#version 450`      | `FirstLineOf(parts[0].Text)`        | B6 static asserts |
///   | exactly ONE `//@MAHO_UBO_BLOCK@` per stage    | `CountShaderBlockMarkers`           | B6 static asserts |
///   | the marker becomes ONE `BlockDeclaration`    | `MakeMarkedProgramParts(..., true)` | B6 static asserts |
///   | the block part carries NO slot token         | `Binding` / `BindingMacro` empty    | B6 static asserts |
///   | `[Preamble][BLOCK][tail]`, tail starts `\n`  | part count / `starts_with("\n")`    | B6 static asserts + A13 |
///   | the parts sum to the closed form             | `SumUIProgramPartBytes`             | B6 static asserts |
///   | assembled bytes == the pre-F2 splice         | retained `DIAGNOSTIC-ONLY` oracle   | B6 section B     |
///
/// The plugin's own descs are pinned in-place by its `static_assert`s (they cannot be reached from
/// here); this suite proves the CONTRACT those descs rely on — including the newline question, which is
/// the one the pre-F2 splices of this repository answered differently per plugin: `UIFeature`'s old
/// `SpliceBlockMarker` did a bare `Source.replace` and appended NOTHING, so the `'\n'` that ended the
/// marker line stays in the tail slice and no newline bank belongs in the desc.
#pragma once

#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxB6UIFeature
{

// The assembly contract's own names (`Render/ShaderProgramDesc.h`).
using Maho::AppendMarkedProgramParts;
using Maho::AssembleShaderProgram;
using Maho::BlockPart;
using Maho::CheckShaderFragmentDesc;
using Maho::CheckShaderProgramDesc;
using Maho::CountShaderBlockMarkers;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramAssemblyViolation;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::JoinProgramParts;
using Maho::KShaderBlockMarker;
using Maho::MakeMarkedProgramParts;
using Maho::MakePreambleParts;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The FIXTURE: the shape of the plugin's three stages, byte for byte in structure
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// Each literal mirrors the corresponding `UIFeature/Private/Shaders/K*.glsl`:
//   - `#version 450` on LINE 1 (which is the fact that makes `bFirstSliceIsPreamble = true` correct),
//   - its own comment / declaration header before the marker,
//   - the bare `//@MAHO_UBO_BLOCK@` line where the hand-written
//     `layout(push_constant) uniform UIPushConstantBlock { ... } uPC;` used to sit,
//   - a body AFTER it that READS `uPC` (so "the declaration precedes its first use" is measurable).
//
// This repository's pre-F2 splices disagreed on exactly ONE byte: some pushed a `'\n'` after every
// declaration (`SceneRendererModule.cpp`'s `SpliceBlockMarkers`) while `UIFeature` did not (a bare
// `Source.replace`). Every fixture here mirrors the `UIFeature` shape: the marker line is terminated
// by `'\n'`, that `'\n'` is the first byte of the tail slice, and the desc therefore needs NO newline
// bank -- which is what the `static_assert`s below (and case A13) pin.

/// @brief The vertex stage fixture: pixel coordinates -> clip space, packed colour unpacked by hand.
inline constexpr std::string_view KUITestVertexGlsl =
	"#version 450\n"
	"\n"
	"layout(location = 0) in vec2 aPos;\n"
	"layout(location = 1) in vec2 aUV;\n"
	"layout(location = 2) in uint aColor;\n"
	"//@MAHO_UBO_BLOCK@\n"
	"\n"
	"layout(location = 0) out vec2 vUV;\n"
	"layout(location = 1) out vec4 vColor;\n"
	"\n"
	"void main()\n"
	"{\n"
	"    vUV    = aUV;\n"
	"    vColor = vec4(float(aColor & 0xFFu)) / 255.0;\n"
	"    gl_Position = vec4(aPos * uPC.Scale + uPC.Translate, 0.0, 1.0);\n"
	"}\n";

/// @brief The classic coverage fragment stage fixture: the atlas modulated by the vertex colour.
inline constexpr std::string_view KUITestFragmentGlsl =
	"#version 450\n"
	"\n"
	"layout(location = 0) in vec2 vUV;\n"
	"layout(location = 1) in vec4 vColor;\n"
	"\n"
	"layout(set = 0, binding = 4) uniform sampler2D uFontTex;\n"
	"//@MAHO_UBO_BLOCK@\n"
	"\n"
	"layout(location = 0) out vec4 OutColor;\n"
	"\n"
	"void main()\n"
	"{\n"
	"    OutColor = vColor * texture(uFontTex, vUV);\n"
	"}\n";

/// @brief The MSDF fragment stage fixture (Wave 2C.1): `median(r, g, b)` + `fwidth` anti-aliasing.
inline constexpr std::string_view KUITestMsdfFragmentGlsl =
	"#version 450\n"
	"\n"
	"layout(location = 0) in vec2 vUV;\n"
	"layout(location = 1) in vec4 vColor;\n"
	"\n"
	"layout(set = 0, binding = 4) uniform sampler2D uFontTex;\n"
	"//@MAHO_UBO_BLOCK@\n"
	"\n"
	"layout(location = 0) out vec4 OutColor;\n"
	"\n"
	"float MsdfMedian(float R, float G, float B)\n"
	"{\n"
	"    return min(max(R, G), max(min(R, G), B));\n"
	"}\n"
	"\n"
	"void main()\n"
	"{\n"
	"    vec3  Msdf   = texture(uFontTex, vUV).rgb;\n"
	"    float Dist   = MsdfMedian(Msdf.r, Msdf.g, Msdf.b);\n"
	"    float Width  = max(fwidth(Dist) * max(uPC.PxRange, 1.0e-4), 1.0e-4);\n"
	"    float Cover  = clamp((uPC.PxRange * (Dist - 0.5) / Width) + 0.5, 0.0, 1.0);\n"
	"    OutColor = vec4(vColor.rgb, vColor.a * Cover);\n"
	"}\n";

/// @brief The fixture's ONE generated declaration: `UIPushConstant.block`, as the plugin declares it.
///
/// `layout(offset = N)` on every member and no `binding`, exactly like the generated literal: a PUSH
/// CONSTANT is not descriptor-backed, so no slot token exists for it.
inline constexpr std::string_view KUITestPushConstantBlockGlsl =
	"layout(push_constant) uniform UIPushConstantBlock\n"
	"{\n"
	"    layout(offset = 0)  vec2  Scale;\n"
	"    layout(offset = 8)  vec2  Translate;\n"
	"    layout(offset = 16) float PxRange;\n"
	"} uPC;\n";

/// @brief The ONE block part table, shared by all three fixture stages — one `.block`, three stages.
inline constexpr std::array<FShaderProgramPart, 1u> KUITestPushBlockParts = { {
	BlockPart(KUITestPushConstantBlockGlsl),
} };

/// @brief `[Preamble][BLOCK][tail]` for the vertex stage.
inline constexpr auto KUITestVertexParts =
	MakeMarkedProgramParts(KUITestVertexGlsl, KUITestPushBlockParts, /*bFirstSliceIsPreamble=*/true);

/// @brief `[Preamble][BLOCK][tail]` for the classic coverage fragment stage.
inline constexpr auto KUITestFragmentParts =
	MakeMarkedProgramParts(KUITestFragmentGlsl, KUITestPushBlockParts, /*bFirstSliceIsPreamble=*/true);

/// @brief `[Preamble][BLOCK][tail]` for the MSDF fragment stage.
inline constexpr auto KUITestMsdfFragmentParts =
	MakeMarkedProgramParts(KUITestMsdfFragmentGlsl, KUITestPushBlockParts, /*bFirstSliceIsPreamble=*/true);

/// @brief The vertex desc, carrying the id `UIRenderer.cpp`'s `KUIVertexProgramDesc` carries.
inline constexpr FShaderProgramDesc KUITestVertexProgramDesc = {
	"UIFeature.ImGui.Vertex",
	EShaderStageType::Vertex,
	KUITestVertexParts,
};

/// @brief The coverage fragment desc (id mirrored from `KUIFragmentProgramDesc`).
inline constexpr FShaderProgramDesc KUITestFragmentProgramDesc = {
	"UIFeature.ImGui.Fragment",
	EShaderStageType::Fragment,
	KUITestFragmentParts,
};

/// @brief The MSDF fragment desc (id mirrored from `KUIMsdfFragmentProgramDesc`).
inline constexpr FShaderProgramDesc KUITestMsdfFragmentProgramDesc = {
	"UIFeature.ImGui.MsdfFragment",
	EShaderStageType::Fragment,
	KUITestMsdfFragmentParts,
};

/// @brief A BODY-shaped fixture: no `#version` anywhere — the shape a FRAGMENT desc has.
///
/// It carries the same marker and the same declaration, so the only difference from the program
/// fixture above is the missing prologue: that is exactly the axis the two forms are told apart on.
inline constexpr std::string_view KUITestBodyGlsl =
	"// a body that a CONSUMER's stage would prepend its own prologue to\n"
	"//@MAHO_UBO_BLOCK@\n"
	"void UITestBody() {}\n";

/// @brief `[head][BLOCK][tail]` of `KUITestBodyGlsl`, built WITHOUT the preamble flag.
inline constexpr auto KUITestBodyParts = MakeMarkedProgramParts(KUITestBodyGlsl, KUITestPushBlockParts);

/// @brief The same body as a FRAGMENT desc: legal, and provably not a program.
///
/// `Stage` is not read by either checker (it is the compiler call's argument and F3's key ingredient),
/// so the value only has to be stable; `Fragment` is what the body's SPLICE would compile inside.
inline constexpr FShaderProgramDesc KUITestBodyFragmentDesc = {
	"UIFeature.ImGui.BodyFixture",
	EShaderStageType::Fragment,
	KUITestBodyParts,
};

namespace Detail
{

/// @brief The number of BYTES `Parts` contributes to an assembly (the sum, BEFORE any macro line).
///
/// Equal to the assembled length only when the assembler emitted no `#undef` / `#define` pair — i.e.
/// when no part carried a `Binding`. Every fixture block part is a push constant, so that equality IS
/// the assertion, measured rather than assumed.
[[nodiscard]] constexpr std::size_t SumOfPartBytes(std::span<const FShaderProgramPart> Parts) noexcept
{
	std::size_t Total = 0u;
	for (const FShaderProgramPart& Part : Parts)
	{
		Total += Part.Text.size();
	}
	return Total;
}

/// @brief The CLOSED FORM of one stage's assembled length: the literal minus its ONE marker, plus the
///        ONE generated declaration (an in-place `replace` of the marker changes no other byte).
[[nodiscard]] constexpr std::size_t AssembledBytes(std::string_view Literal,
	std::string_view Declaration) noexcept
{
	return Literal.size() - KShaderBlockMarker.size() + Declaration.size();
}

/// @brief How many times `Needle` occurs in `Haystack`.
[[nodiscard]] inline std::size_t CountOccurrencesOf(std::string_view Haystack, std::string_view Needle)
{
	if (Needle.empty())
	{
		return 0u;
	}
	std::size_t Count = 0u;
	for (std::size_t At = Haystack.find(Needle); At != std::string_view::npos;
		At = Haystack.find(Needle, At + Needle.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief Two part tables element by element: type, TEXT IDENTITY, binding token and macro name.
///
/// IDENTITY (pointer + size), not equality: a `BlockDeclaration` must be the very generated literal,
/// and a slice must be the very substring of the very `.glsl` — a copy is a different fact even when it
/// reads the same, exactly as `CheckShaderProgramPartIdentity` treats it.
[[nodiscard]] inline bool SameParts(std::span<const FShaderProgramPart> Left,
	std::span<const FShaderProgramPart> Right)
{
	if (Left.size() != Right.size())
	{
		return false;
	}
	for (std::size_t Index = 0u; Index < Left.size(); ++Index)
	{
		const FShaderProgramPart& A = Left[Index];
		const FShaderProgramPart& B = Right[Index];
		if (A.Type != B.Type || A.Text.data() != B.Text.data() || A.Text.size() != B.Text.size()
			|| A.Binding.data() != B.Binding.data() || A.Binding.size() != B.Binding.size()
			|| A.BindingMacro.data() != B.BindingMacro.data()
			|| A.BindingMacro.size() != B.BindingMacro.size())
		{
			return false;
		}
	}
	return true;
}

/// @brief The PRE-F2 splice, re-derived: ONE `find` + an in-place `replace`, NO newline appended.
///
/// This is `UIRenderer.cpp`'s old `SpliceBlockMarker` reduced to the statements that produce the bytes
/// (the plugin's own copy keeps its two `MAHO_CHECKF`s and is marked `DIAGNOSTIC-ONLY`). The marker is
/// expected to be present EXACTLY once; the caller asserts that independently, so a literal that lost
/// its marker fails an `Expect` instead of silently comparing two equal-ish strings.
[[nodiscard]] inline std::string SpliceLegacy(std::string_view Literal, std::string_view Block)
{
	std::string Source{ Literal };
	const std::size_t At = Source.find(KShaderBlockMarker);
	if (At == std::string::npos)
	{
		// Unreachable in this suite (every fixture carries its marker, and A/B assert it): returning the
		// unspliced text keeps this a total function and the byte comparison then FAILS, loudly.
		return Source;
	}
	Source.replace(At, KShaderBlockMarker.size(), Block);
	return Source;
}

/// @brief ONE reconciliation of a desc-driven assembly against the retained pre-F2 oracle.
///
/// `Prefix` names the stage (`"B6.B1 UIFeature.ImGui.Vertex"`) so a failure is a diagnosis and not "some
/// UI shader". The facts graded here hold for all three stages:
///   1. the result is non-empty (the byte facts would also hold for two empty strings);
///   2. the two paths produce the same LENGTH;
///   3. HARD: the same BYTES as the pre-F2 splice;
///   4. ZERO leftover `//@MAHO_UBO_BLOCK@` markers: the declaration really landed, and no marker reached
///      glslang as a comment where a declaration is required;
///   5. the assembled length IS the parts' byte sum: the assembler added no `#undef` / `#define` line,
///      which is what "a push constant carries no slot token" means in bytes.
inline void ExpectReconciled(std::string_view Prefix, std::string_view Assembled,
	std::string_view Legacy, std::size_t PartBytes)
{
	std::printf("[B6] %.*s: assembled %zu B / pre-F2 %zu B\n", static_cast<int>(Prefix.size()),
		Prefix.data(), Assembled.size(), Legacy.size());

	Expect(!Assembled.empty(),
		(std::string(Prefix) + ": the assembled text is not empty (the byte facts would hold for \"\")")
			.c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-F2 path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven text is BYTE-IDENTICAL to the pre-F2 text")
			.c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(Assembled.size() == PartBytes,
		(std::string(Prefix) + ": the assembled length IS the parts' byte sum — no `#undef` / `#define` "
								"line, i.e. the block part carried no slot token")
			.c_str());
}

} // namespace Detail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA. The plugin proves the
// same facts about its OWN descs; this suite proves them about the equivalent ones, so a contract that
// quietly weakened (or a primitive that changed shape) cannot pass here while the plugin still compiles.

static_assert(CheckShaderProgramDesc(KUITestVertexProgramDesc).IsLegal(),
	"B6: the vertex fixture must satisfy the COMPLETE assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KUITestFragmentProgramDesc).IsLegal(),
	"B6: the coverage fragment fixture must satisfy the COMPLETE assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KUITestMsdfFragmentProgramDesc).IsLegal(),
	"B6: the MSDF fragment fixture must satisfy the COMPLETE assembly contract at BUILD time");

// ONE marker per stage, and it is the SAME declaration table for all three: the property that makes a
// single pushed range serve both pipelines.
static_assert(CountShaderBlockMarkers(KUITestVertexGlsl) == 1u
		&& CountShaderBlockMarkers(KUITestFragmentGlsl) == 1u
		&& CountShaderBlockMarkers(KUITestMsdfFragmentGlsl) == 1u,
	"B6: every stage fixture carries EXACTLY one '//@MAHO_UBO_BLOCK@' marker");
static_assert(CountShaderBlockMarkers(KUITestVertexGlsl) == KUITestPushBlockParts.size()
		&& CountShaderBlockMarkers(KUITestFragmentGlsl) == KUITestPushBlockParts.size()
		&& CountShaderBlockMarkers(KUITestMsdfFragmentGlsl) == KUITestPushBlockParts.size(),
	"B6: one marker per generated declaration — the count must equal `KUITestPushBlockParts.size()`, "
	"or a declaration would be placed at an ambiguous position");

// The part counts are ARITHMETIC: `MakeMarkedProgramParts` is `2 * BlockCount + 1`, so a stage with one
// declaration is `[Preamble][BLOCK][tail]` and nothing else.
static_assert(KUITestVertexParts.size() == 3u && KUITestFragmentParts.size() == 3u
		&& KUITestMsdfFragmentParts.size() == 3u,
	"B6: each stage fixture is EXACTLY three parts — [Preamble][BLOCK][tail]");

// The prologue facts: part 0 is the `Preamble`, its FIRST line is the directive, and the three parts
// together carry exactly ONE `#version` — glslang accepts it only as the first token of a stage.
static_assert(KUITestVertexParts[0].Type == EShaderProgramPartType::Preamble
		&& FirstLineOf(KUITestVertexParts[0].Text) == std::string_view{ "#version 450" }
		&& CountVersionDirectives(KUITestVertexParts[0].Text) == 1u
		&& KUITestFragmentParts[0].Type == EShaderProgramPartType::Preamble
		&& FirstLineOf(KUITestFragmentParts[0].Text) == std::string_view{ "#version 450" }
		&& CountVersionDirectives(KUITestFragmentParts[0].Text) == 1u
		&& KUITestMsdfFragmentParts[0].Type == EShaderProgramPartType::Preamble
		&& FirstLineOf(KUITestMsdfFragmentParts[0].Text) == std::string_view{ "#version 450" }
		&& CountVersionDirectives(KUITestMsdfFragmentParts[0].Text) == 1u,
	"B6: part 0 of all three fixtures is the Preamble and its first line is exactly '#version 450' — "
	"the facts that make `bFirstSliceIsPreamble = true` correct");

// The declaration sits at part 1, its text IS the generated literal (a projection of it, never a second
// copy), and it carries NO slot token: a push constant has no `binding`, so the assembler's `#undef` /
// `#define` branch is not taken for any UI stage.
static_assert(KUITestVertexParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KUITestVertexParts[1].Text == KUITestPushConstantBlockGlsl
		&& KUITestVertexParts[1].Binding.empty() && KUITestVertexParts[1].BindingMacro.empty()
		&& KUITestFragmentParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KUITestFragmentParts[1].Text == KUITestPushConstantBlockGlsl
		&& KUITestFragmentParts[1].Binding.empty() && KUITestFragmentParts[1].BindingMacro.empty()
		&& KUITestMsdfFragmentParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KUITestMsdfFragmentParts[1].Text == KUITestPushConstantBlockGlsl
		&& KUITestMsdfFragmentParts[1].Binding.empty()
		&& KUITestMsdfFragmentParts[1].BindingMacro.empty(),
	"B6: part 1 of all three fixtures IS the generated push-constant declaration, with NO slot token");

// ZERO `find` / `replace` left in the production path, as a build-time fact: the marker was consumed at
// desc-construction time, so NO part of any desc carries one.
static_assert(CountShaderBlockMarkers(KUITestVertexParts[0].Text) == 0u
		&& CountShaderBlockMarkers(KUITestVertexParts[2].Text) == 0u
		&& CountShaderBlockMarkers(KUITestFragmentParts[0].Text) == 0u
		&& CountShaderBlockMarkers(KUITestFragmentParts[2].Text) == 0u
		&& CountShaderBlockMarkers(KUITestMsdfFragmentParts[0].Text) == 0u
		&& CountShaderBlockMarkers(KUITestMsdfFragmentParts[2].Text) == 0u,
	"B6: the marker is consumed by `MakeMarkedProgramParts` — no part of any fixture carries one");

// THE NEWLINE DETAIL: the `'\n'` that terminated each marker line is the FIRST byte of the tail slice,
// so `MakeMarkedProgramParts` (and not a variant that pushes a newline after every declaration) is the
// exact pre-F2 spelling. This is the fact the plugin's `SpliceBlockMarker` established by doing a bare
// `Source.replace` and appending nothing.
static_assert(KUITestVertexParts[2].Text.starts_with("\n")
		&& KUITestFragmentParts[2].Text.starts_with("\n")
		&& KUITestMsdfFragmentParts[2].Text.starts_with("\n"),
	"B6: each tail slice begins with the '\\n' that terminated its marker line — no newline bank");

// The BYTE CLOSED FORM: each desc's parts sum to the literal with its ONE marker replaced by the ONE
// declaration, which is what makes the assembled bytes the pre-F2 bytes.
static_assert(Detail::SumOfPartBytes(KUITestVertexParts)
		== Detail::AssembledBytes(KUITestVertexGlsl, KUITestPushConstantBlockGlsl),
	"B6: the vertex fixture's parts sum to `|literal| - |marker| + |declaration|`");
static_assert(Detail::SumOfPartBytes(KUITestFragmentParts)
		== Detail::AssembledBytes(KUITestFragmentGlsl, KUITestPushConstantBlockGlsl),
	"B6: the coverage fragment fixture's parts sum to the same closed form");
static_assert(Detail::SumOfPartBytes(KUITestMsdfFragmentParts)
		== Detail::AssembledBytes(KUITestMsdfFragmentGlsl, KUITestPushConstantBlockGlsl),
	"B6: the MSDF fixture's parts sum to the same closed form — one `.block` for THREE stages");

// The two FORMS reject each other's text, which is what makes a mis-called entry point a NAMED failure.
static_assert(CheckShaderFragmentDesc(KUITestVertexProgramDesc).Violation
		== EShaderProgramAssemblyViolation::VersionInFragment,
	"B6: a COMPLETE fixture desc handed to the FRAGMENT checker is `VersionInFragment`, by name");
static_assert(CheckShaderProgramDesc(KUITestBodyFragmentDesc).Violation
		== EShaderProgramAssemblyViolation::MissingPreamble,
	"B6: a BODY-shaped desc handed to the COMPLETE checker is `MissingPreamble`, by name");
static_assert(CheckShaderFragmentDesc(KUITestBodyFragmentDesc).IsLegal(),
	"B6: ... and the SAME body desc is a legal FRAGMENT: the two forms reject exactly each other's descs");

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The descs really describe the three stages (ids, stages, part positions, no tokens, one declaration)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB6DescriptionShape()
{
	// A1 - A3: the ids are the stable names the plugin's descs carry (`UIRenderer.cpp`'s
	// `KUIVertexProgramDesc` / `KUIFragmentProgramDesc` / `KUIMsdfFragmentProgramDesc`), so F3's key and
	// the pipeline's `DebugName` family talk about the same programs.
	Expect(KUITestVertexProgramDesc.Id == "UIFeature.ImGui.Vertex",
		"B6.A1: the vertex desc's id is the stable program name `UIFeature.ImGui.Vertex`");
	Expect(KUITestFragmentProgramDesc.Id == "UIFeature.ImGui.Fragment",
		"B6.A2: the coverage fragment desc's id is `UIFeature.ImGui.Fragment`");
	Expect(KUITestMsdfFragmentProgramDesc.Id == "UIFeature.ImGui.MsdfFragment",
		"B6.A3: the MSDF fragment desc's id is `UIFeature.ImGui.MsdfFragment`");

	// A4 / A5: the STAGE each text compiles as, spelled on the desc rather than inferred from the id, and
	// the reserved `Defines` field left EMPTY (a non-empty one is refused by the contract).
	Expect(KUITestVertexProgramDesc.Stage == EShaderStageType::Vertex
			&& KUITestFragmentProgramDesc.Stage == EShaderStageType::Fragment
			&& KUITestMsdfFragmentProgramDesc.Stage == EShaderStageType::Fragment,
		"B6.A4: one Vertex and two Fragment descs — the stage the compiler call passes, never inferred");
	Expect(KUITestVertexProgramDesc.Defines.empty() && KUITestFragmentProgramDesc.Defines.empty()
			&& KUITestMsdfFragmentProgramDesc.Defines.empty(),
		"B6.A5: no desc fills `Defines` — the field is reserved and refused, never ignored");

	// A6: the desc's parts ARE the static table (no copy, no second truth source).
	Expect(KUITestVertexProgramDesc.Parts.data() == KUITestVertexParts.data()
			&& KUITestVertexProgramDesc.Parts.size() == KUITestVertexParts.size()
			&& KUITestFragmentProgramDesc.Parts.data() == KUITestFragmentParts.data()
			&& KUITestFragmentProgramDesc.Parts.size() == KUITestFragmentParts.size()
			&& KUITestMsdfFragmentProgramDesc.Parts.data() == KUITestMsdfFragmentParts.data()
			&& KUITestMsdfFragmentProgramDesc.Parts.size() == KUITestMsdfFragmentParts.size(),
		"B6.A6: every desc's `Parts` view IS its static three-part table");

	// A7: the marker token has ONE owner — the renderer's `KShaderBlockMarker` — so a `.glsl` cannot be
	// migrated under one spelling and consumed under another.
	Expect(KShaderBlockMarker == "//@MAHO_UBO_BLOCK@",
		"B6.A7: the shared marker IS '//@MAHO_UBO_BLOCK@' — exactly the line the three `.glsl` files keep");

	// A8 - A12: one Preamble (at part 0), one `#version` in it and none elsewhere, one block declaration
	// (at part 1) and NO slot token anywhere on any stage.
	std::size_t Preambles = 0u;
	std::size_t Blocks    = 0u;
	std::size_t Bound     = 0u;
	std::size_t Versions  = 0u;
	const std::array<std::span<const FShaderProgramPart>, 3u> Tables = { {
		std::span<const FShaderProgramPart>{ KUITestVertexParts },
		std::span<const FShaderProgramPart>{ KUITestFragmentParts },
		std::span<const FShaderProgramPart>{ KUITestMsdfFragmentParts },
	} };
	for (const std::span<const FShaderProgramPart> Table : Tables)
	{
		for (const FShaderProgramPart& Part : Table)
		{
			Preambles += (Part.Type == EShaderProgramPartType::Preamble) ? 1u : 0u;
			if (Part.Type == EShaderProgramPartType::BlockDeclaration)
			{
				++Blocks;
				Bound += Part.Binding.empty() ? 0u : 1u;
			}
			Versions += CountVersionDirectives(Part.Text);
		}
	}
	Expect(Preambles == 3u,
		"B6.A8: the three fixtures have exactly ONE Preamble each — three across the three tables");
	Expect(Versions == 3u,
		"B6.A9: exactly ONE '#version' across each stage's parts — three across the three tables");
	Expect(Blocks == 3u,
		"B6.A10: exactly ONE block declaration per stage — three across the three tables");
	Expect(Bound == 0u,
		"B6.A11: no block part carries a slot token — a push constant has no `binding`, so the assembler "
		"emits no `#undef` / `#define` pair (and the length is the parts' sum)");

	// A12: the SAME declaration text in all three, by IDENTITY — one `.block` for three stages is what
	// makes one `VkPushConstantRange` cover both pipelines.
	Expect(KUITestVertexProgramDesc.Parts[1].Text.data()
				== KUITestMsdfFragmentProgramDesc.Parts[1].Text.data()
			&& KUITestVertexProgramDesc.Parts[1].Text.size()
				== KUITestMsdfFragmentProgramDesc.Parts[1].Text.size()
			&& KUITestFragmentProgramDesc.Parts[1].Text.data()
				== KUITestMsdfFragmentProgramDesc.Parts[1].Text.data(),
		"B6.A12: all three stages' block parts are the SAME literal (identity, not equality) — one "
		"`.block`, three stages, one pushed range");

	// A13: the newline that terminated the marker line is the tail's first byte, on every stage. This is
	// the byte-level reason no newline bank belongs in the desc.
	Expect(KUITestVertexParts[2].Text.starts_with("\n")
			&& KUITestFragmentParts[2].Text.starts_with("\n")
			&& KUITestMsdfFragmentParts[2].Text.starts_with("\n"),
		"B6.A13: each tail slice begins with the '\\n' that ended the marker line — the pre-F2 "
		"`replace` appended nothing, so nothing is appended here either");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The three stage assemblies vs the retained pre-F2 splice, byte for byte
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB6AssemblyReconciliation()
{
	// B1: the VERTEX stage. `AssembleShaderProgram` is the only production entry point now, so its bytes
	// are compared against the old `find` + `replace` oracle for the same literal and the same block.
	const std::string VertexLegacy =
		Detail::SpliceLegacy(KUITestVertexGlsl, KUITestPushConstantBlockGlsl);
	const std::string VertexSource = AssembleShaderProgram(KUITestVertexProgramDesc);
	Detail::ExpectReconciled("B6.B1 UIFeature.ImGui.Vertex", VertexSource, VertexLegacy,
		Detail::SumOfPartBytes(KUITestVertexProgramDesc.Parts));
	Expect(VertexSource.starts_with("#version 450\n"),
		"B6.B2: the assembled vertex stage starts with '#version 450' at byte 0 — glslang accepts the "
		"directive only as the first token");
	Expect(CountVersionDirectives(VertexSource) == 1u,
		"B6.B3: exactly ONE '#version' directive in the assembled vertex stage");
	// Both offsets are checked for `npos` FIRST: `find(...) < find(...)` alone would pass vacuously when
	// the use site is missing (npos is the largest value), which is exactly the silent success this suite
	// must not offer.
	{
		const std::size_t BlockAt = VertexSource.find(KUITestPushConstantBlockGlsl);
		const std::size_t UseAt   = VertexSource.find("uPC.Scale");
		Expect(BlockAt != std::string::npos && UseAt != std::string::npos && BlockAt < UseAt,
			"B6.B4: the push-constant declaration is present AND precedes its first use (`uPC.Scale`) — "
			"the marker's position, preserved");
	}

	// B5: the CLASSIC COVERAGE fragment stage. It reads `vColor` and the atlas only, but declares the same
	// block, which is the point: one range serves a stage that never reads `PxRange`.
	const std::string FragmentLegacy =
		Detail::SpliceLegacy(KUITestFragmentGlsl, KUITestPushConstantBlockGlsl);
	const std::string FragmentSource = AssembleShaderProgram(KUITestFragmentProgramDesc);
	Detail::ExpectReconciled("B6.B5 UIFeature.ImGui.Fragment", FragmentSource, FragmentLegacy,
		Detail::SumOfPartBytes(KUITestFragmentProgramDesc.Parts));
	Expect(FragmentSource.starts_with("#version 450\n") && CountVersionDirectives(FragmentSource) == 1u,
		"B6.B6: the assembled coverage stage starts with '#version 450' and carries exactly one directive");

	// B7: the MSDF fragment stage — the stage that READS `uPC.PxRange`, so the declaration must precede
	// that use too (a block spliced after its first read would not compile).
	const std::string MsdfLegacy = Detail::SpliceLegacy(KUITestMsdfFragmentGlsl,
		KUITestPushConstantBlockGlsl);
	const std::string MsdfSource = AssembleShaderProgram(KUITestMsdfFragmentProgramDesc);
	Detail::ExpectReconciled("B6.B7 UIFeature.ImGui.MsdfFragment", MsdfSource, MsdfLegacy,
		Detail::SumOfPartBytes(KUITestMsdfFragmentProgramDesc.Parts));
	{
		const std::size_t BlockAt = MsdfSource.find(KUITestPushConstantBlockGlsl);
		const std::size_t UseAt   = MsdfSource.find("uPC.PxRange");
		Expect(BlockAt != std::string::npos && UseAt != std::string::npos && BlockAt < UseAt,
			"B6.B8: the MSDF stage's declaration precedes `uPC.PxRange`, the one member only it reads");
	}
	Expect(Detail::CountOccurrencesOf(MsdfSource, "uPC.PxRange") >= 1u,
		"B6.B9: the MSDF stage really reads the push range (the `PxRange` member is not dead text)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The compile-time and run-time conversions produce the SAME part list (one idea, two entry points)
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `MakeMarkedProgramParts` (compile time, for an embedded literal) and `AppendMarkedProgramParts` (run
// time, for a caller's text) are two entry points of ONE idea. If they disagreed, the static and the
// dynamic assembly of the same literal would differ while both reconciled against the oracle.

inline void TestB6StaticDynamicAgreement()
{
	std::vector<FShaderProgramPart> VertexParts;
	AppendMarkedProgramParts(VertexParts, KUITestVertexGlsl, KUITestPushBlockParts,
		/*bFirstSliceIsPreamble=*/true);
	Expect(Detail::SameParts(VertexParts, KUITestVertexParts),
		"B6.C1: `AppendMarkedProgramParts` reproduces `KUITestVertexParts` element for element — same "
		"types, same TEXT views, same (empty) binding tokens");

	std::vector<FShaderProgramPart> FragmentParts;
	AppendMarkedProgramParts(FragmentParts, KUITestFragmentGlsl, KUITestPushBlockParts,
		/*bFirstSliceIsPreamble=*/true);
	Expect(Detail::SameParts(FragmentParts, KUITestFragmentParts),
		"B6.C2: ... and it reproduces `KUITestFragmentParts` the same way");

	std::vector<FShaderProgramPart> MsdfParts;
	AppendMarkedProgramParts(MsdfParts, KUITestMsdfFragmentGlsl, KUITestPushBlockParts,
		/*bFirstSliceIsPreamble=*/true);
	Expect(Detail::SameParts(MsdfParts, KUITestMsdfFragmentParts),
		"B6.C3: ... and `KUITestMsdfFragmentParts`");

	// C4: the run-time list assembles to the pre-F2 splice's bytes, which is the property a caller of the
	// dynamic entry actually depends on.
	Expect(AssembleShaderProgram(FShaderProgramDesc{ "UIFeature.ImGui.Vertex.Runtime",
			  EShaderStageType::Vertex, VertexParts })
			== Detail::SpliceLegacy(KUITestVertexGlsl, KUITestPushConstantBlockGlsl),
		"B6.C4: the run-time part list assembles to the pre-F2 splice's bytes — one assembler, one result");

	// C5 / C6: the shape GENERALIZES to a literal with more than one marker, which is how the primitive is
	// used by plugins whose stage declares two or three generated declarations. The order is the TABLE's,
	// not a search result.
	{
		constexpr std::string_view KSecondBlockGlsl =
			"layout(set = 0, binding = 7) uniform sampler2D UITestSecond;\n";
		constexpr std::string_view KTwoMarkerGlsl =
			"#version 450\n"
			"//@MAHO_UBO_BLOCK@\n"
			"layout(location = 0) out vec4 OutColor;\n"
			"//@MAHO_UBO_BLOCK@\n"
			"void main() { OutColor = vec4(1.0); }\n";
		const std::array<FShaderProgramPart, 2u> TwoBlocks = { {
			BlockPart(KUITestPushConstantBlockGlsl),
			BlockPart(KSecondBlockGlsl),
		} };
		const auto TwoParts = MakeMarkedProgramParts(KTwoMarkerGlsl, TwoBlocks,
			/*bFirstSliceIsPreamble=*/true);
		const FShaderProgramDesc TwoDesc{ "UIFeature.ImGui.TwoMarkerFixture",
			EShaderStageType::Fragment, TwoParts };
		Expect(TwoParts.size() == 5u && CheckShaderProgramDesc(TwoDesc).IsLegal(),
			"B6.C5: a two-marker literal becomes five parts ([Preamble][B0][mid][B1][tail]) and a legal "
			"COMPLETE desc");

		const std::string Expected = std::string("#version 450\n")
			+ std::string(KUITestPushConstantBlockGlsl)
			+ "\nlayout(location = 0) out vec4 OutColor;\n" + std::string(KSecondBlockGlsl)
			+ "\nvoid main() { OutColor = vec4(1.0); }\n";
		Expect(AssembleShaderProgram(TwoDesc) == Expected,
			"B6.C6: both declarations land at THEIR marker positions, byte for byte, in table order — the "
			"same rule the single-marker UI stages rely on");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The contract itself: the two forms refuse each other's text, and every verdict is NAMED
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The migration's safety argument is not "we always call the right entry point" — it is "the wrong entry
// point is a named FATAL". These cases are the independent evidence, at run time, so a regression shows
// up as a diagnosis in the log instead of a glslang message nobody localised.

inline void TestB6FormContract()
{
	// D1: a complete fixture desc handed to the FRAGMENT checker is `VersionInFragment`, at part 0 (the
	// `Preamble` that owns the directive).
	Expect(CheckShaderFragmentDesc(KUITestVertexProgramDesc).Violation
			== EShaderProgramAssemblyViolation::VersionInFragment
			&& CheckShaderFragmentDesc(KUITestVertexProgramDesc).Offender == 0u,
		"B6.D1: the vertex PROGRAM is `VersionInFragment` at part 0 when handed to the fragment checker");

	// D2: the body-shaped desc is `MissingPreamble` for the complete checker and LEGAL for the fragment
	// one — the body's shape is a fragment by definition, and the entry point is what states the form.
	Expect(CheckShaderProgramDesc(KUITestBodyFragmentDesc).Violation
			== EShaderProgramAssemblyViolation::MissingPreamble,
		"B6.D2: the body fixture handed to the COMPLETE checker is `MissingPreamble`, by name");
	Expect(CheckShaderFragmentDesc(KUITestBodyFragmentDesc).IsLegal(),
		"B6.D3: ... and it IS a legal fragment, which is the form a consumer's stage splices");

	// D4: the flag is what states the form — promoting a head that does not start with `#version` to a
	// `Preamble` is refused as `MissingVersionDirective`, not assembled into a stage whose directive is
	// missing. This is why every UI desc passes `true` only because its `.glsl` starts with `#version`.
	{
		const auto Promoted = MakeMarkedProgramParts(KUITestBodyGlsl, KUITestPushBlockParts,
			/*bFirstSliceIsPreamble=*/true);
		const FShaderProgramDesc PromotedDesc{ "UIFeature.ImGui.BodyFixture.Promoted",
			EShaderStageType::Vertex, Promoted };
		Expect(CheckShaderProgramDesc(PromotedDesc).Violation
				== EShaderProgramAssemblyViolation::MissingVersionDirective,
			"B6.D4: promoting a comment head to a `Preamble` is `MissingVersionDirective` — the reason "
			"`bFirstSliceIsPreamble` is only `true` for a literal whose byte 0 is '#version'");
	}

	// D5: a second `Preamble` is `MultiplePreambles`, and the verdict names the OFFENDER (the second one)
	// and its PEER (the first): the one defect F2 exists to kill, reported rather than assembled.
	{
		const auto TwoPreambles = JoinProgramParts(MakePreambleParts("#version 450\n"),
			MakeMarkedProgramParts(KUITestBodyGlsl, KUITestPushBlockParts,
				/*bFirstSliceIsPreamble=*/true));
		const FShaderProgramDesc TwoPreambleDesc{ "UIFeature.ImGui.TwoPreambleFixture",
			EShaderStageType::Vertex, TwoPreambles };
		Expect(CheckShaderProgramDesc(TwoPreambleDesc).Violation
				== EShaderProgramAssemblyViolation::MultiplePreambles
				&& CheckShaderProgramDesc(TwoPreambleDesc).Offender == 1u
				&& CheckShaderProgramDesc(TwoPreambleDesc).Peer == 0u,
			"B6.D5: two `Preamble` parts are `MultiplePreambles` with offender=1 / peer=0 — the second "
			"directive is the defect, the first is its peer");
	}

	// D6: the same text twice is refused by IDENTITY, which is what catches "the declaration was spliced
	// at two positions" (a GLSL redeclaration) without parsing a character.
	{
		const std::array<FShaderProgramPart, 2u> Duplicated = { {
			BlockPart(KUITestPushConstantBlockGlsl),
			BlockPart(KUITestPushConstantBlockGlsl),
		} };
		const FShaderProgramDesc DuplicatedDesc{ "UIFeature.ImGui.DuplicateFixture",
			EShaderStageType::Fragment, Duplicated };
		Expect(CheckShaderFragmentDesc(DuplicatedDesc).Violation
				== EShaderProgramAssemblyViolation::DuplicatedPart
				&& CheckShaderFragmentDesc(DuplicatedDesc).Offender == 1u,
			"B6.D6: the same declaration twice is `DuplicatedPart` at the second part — the rule that "
			"makes 'one `.block`, three stages' mean ONE declaration per stage");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B6 / F2 UIFeature assembly suite (pure CPU: no device, no plugin, no window).
///
/// The plugin's own three descs cannot be reached from here (no `.Interfaces` target — see the file
/// header), so this suite grades the EQUIVALENT single-push-constant, three-part shape those descs
/// depend on: the marker consumed at desc-construction time, `#version` first, the declaration at its
/// marker position, no newline appended, no slot token, and byte identity with the retained pre-F2
/// splice on every one of the three stages.
inline void RunB6UIFeatureAssemblyTests()
{
	TestB6DescriptionShape();
	TestB6AssemblyReconciliation();
	TestB6StaticDynamicAgreement();
	TestB6FormContract();
}

} // namespace MahoSandboxB6UIFeature