/// @file
/// @brief `FShaderProgramDesc` — the typed description of ONE assembled GLSL program — and
///        `AssembleShaderProgram`, the renderer's ONLY shader-assembly entry point
///        (plan item **F2**, `docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md`).
///
/// ## The defect this replaces
///
/// Before F2 an assembled program was a `std::string` built by one of 47 `Build*Source` functions, each
/// with its own `Source.append(...)` sequence:
///
///     Source.append(KFragmentShaderHeader);        // the caller decided where `#version` goes
///     Source.append(KUnifiedBrdfGlsl);             // the caller decided to inject the math library
///     Source.append(KFragmentShaderBodyPart1);
///     SubstituteBlockMarker(Source, 0u, KEnvBlockGlsl);   // a TEXT SEARCH decided where the block goes
///
/// Three responsibilities — the `#version` prologue, the shared fragments (the math libraries / common
/// snippets), and the generated parameter blocks — were therefore decided ad hoc by each caller. That is
/// plan item **G4** ("no self-written text parsing": 47 hand-written concatenations plus a
/// `Source.find("//@MAHO_UBO_BLOCK@")` per splice), and it produced the last round's two bugs: a caller
/// re-emitted `#version` (glslang only accepts it as the first token, so the stage stopped compiling) and
/// a caller appended a common fragment twice (redeclaration).
///
/// ## The contract
///
/// After F2 a program is DATA. One `FShaderProgramDesc`:
///
///   - `Id`      a stable program name, `"GPUDriven.Cull"`, for diagnostics and (F3) the cache key;
///   - `Stage`   the stage the bytes compile as;
///   - `Parts`   ONE ordered list. Assembly is a traversal of this list — nothing is searched for;
///   - `Defines` the `(name, value)` macros of THIS permutation: the variant resolver (F4) decides the list,
///               the assembler emits it — in list order, immediately after the `Preamble`'s `#version` line,
///               so no caller ever hand-builds a `#define` string again.
///
/// and the responsibility each part carries is expressed by its TYPE, once, for every program:
///
/// | `EShaderProgramPartType` | what it is                                       | rule the assembler enforces |
/// |---|---|---|
/// | `Preamble`               | `#version` (then, verbatim, whatever the program writes after it) | EXACTLY one, FIRST part of the program, `#version` on its first line; `Desc.Defines` is spliced DIRECTLY after that line |
/// | `SourceText`             | an ordinary GLSL fragment (a body, a math library) | appended verbatim; carries no `#version`; the SAME fragment twice is rejected |
/// | `BlockDeclaration`       | one generated `K<Prefix>BlockGlsl`                 | appended AT ITS POSITION in `Parts` -- the position is the list, never a marker |
///
/// That table is the **Complete** form: one self-contained stage whose `#version` is at byte 0. The renderer
/// also composes **fragments** — sources with NO `#version` at all, which a program (or, in
/// `KVsmSamplingGlsl`'s case, a CONSUMER such as `GPUDriven`) prepends to its own prologue. After this batch
/// the form is expressed by the ENTRY POINT, never by a field on the desc:
///
/// | form | checker | assembler | `Preamble` parts | `#version` directives |
/// |---|---|---|---|---|
/// | **Complete** | `CheckShaderProgramDesc` | `AssembleShaderProgram` | EXACTLY one, FIRST | exactly one, in it, first line |
/// | **Fragment** | `CheckShaderFragmentDesc` | `AssembleShaderFragment` | NONE | NONE, in any part |
///
/// WHY THE ENTRY POINT AND NOT A FIELD ON THE DESC (this batch's decision, option (a) of the two):
///
///   - the thirteen descs that already ship are COMPLETE, and their bytes are in production. A `Form` field
///     would have to be threaded through `CheckShaderProgramDesc`, i.e. every one of them would be swept into
///     a function that now branches. Leaving that function a literal, branch-free sequence of exactly the
///     rules it shipped with is what makes "the migration changed no shader text" REVIEWABLE instead of
///     argued — the Complete half is not merely tested, it is untouched;
///   - the two forms are mutually exclusive ANYWAY, so the entry point cannot be ambiguous in practice: a
///     Complete desc carries a `Preamble` holding `#version`, which `CheckShaderFragmentDesc` refuses as
///     `VersionInFragment`, and a fragment is refused by `CheckShaderProgramDesc` as `MissingPreamble`. A
///     wrong call is therefore FATAL with a named reason, never a silently different assembly;
///   - a field would also have to be spelled at every desc site and hashed by F3 (two forms of one key),
///     whereas the entry point is spelled once, at the site that is already choosing what it composes.
///
/// A `BlockDeclaration` may carry a `Binding` token. When it does, the assembler emits exactly what the
/// pre-F2 single splice emitted:
///
///     #undef GD_UBO_BINDING
///     #define GD_UBO_BINDING <Binding>
///     <the generated block text>
///
/// (`#undef` is what lets ONE source declare two `std140` blocks: the macro is expanded in textual
/// order, so re-defining it after an earlier declaration cannot retroactively move that declaration's
/// slot.) The token is the PREPROCESSOR token, so it is a `std::string_view` rather than an integer: it
/// is either a literal slot (`"0"`) or a macro the stage names (`"GD_GI_BINDING"`), and the generated
/// block text spells `binding = GD_UBO_BINDING`, so no shader text hard-codes a slot. A storage block
/// (a literal `binding` in its `.block`) and a push constant leave `Binding` EMPTY and then no
/// `#define` line is emitted at all.
///
/// The macro NAME is overridable through `FShaderProgramPart::BindingMacro` (empty = the historical
/// `GD_UBO_BINDING`). It exists because a stage may bind its `std140` block under a slot macro the
/// shader text already names for another purpose -- `Foliage`'s `.glsl` spells
/// `FOLIAGE_ARGS_BINDING` -- and the pre-F2 code expressed that as a bespoke `Source.replace` in the
/// plugin. Now it is a field: the assembler emits
///
///     #undef <BindingMacro>
///     #define <BindingMacro> <Binding>
///     <the generated block text>
///
/// for a bound block, whichever macro the desc names, and there is still exactly ONE place that decides
/// that shape. A `BindingMacro` on any other part type, or with an EMPTY `Binding`, is refused
/// (`BindingOnNonBlockPart`): there would be nothing for it to define, and accepting it would mean two
/// spellings of the same contract.
///
/// ## Why the checks are `constexpr`
///
/// `CheckShaderProgramDesc` is a PURE function over the parts, so:
///
///   - a desc can be pinned at BUILD time (`static_assert(CheckShaderProgramDesc(Desc).IsLegal())` next
///     to the desc) — a program that would emit two `#version` lines, splice a math library twice or
///     declare a block in the wrong class fails the build of every consumer, not the first frame;
///   - `Samples/Sandbox` grades the same rules with no device, no plugin and no window, including the
///     negative cases (one mutation each), which is what makes the rules measurable instead of asserted
///     in prose.
///
/// The check reads the PARTS and never an assembled buffer: the assembler only ever ADDS `#undef` /
/// `#define` lines between parts, so the `#version` count of the assembled text is exactly the count the
/// check validated. `Desc.Defines` is validated the same way — as DATA (a name is non-empty and unique) —
/// so the assembled byte count is `sum(parts) + 10 + name + value` per define, a fact the reserve
/// computation can rely on.
///
/// ## What it deliberately does NOT do
///
///   - no hashing (`ProgramKey` is F3's job; this header exposes no `ComputeProgramKey` so there cannot be
///     a half-implemented one),
///   - no variant RESOLUTION: this header emits the `Defines` a resolver (F4) hands it, in the resolver's
///     order, but it never decides WHICH macros a permutation needs — that is the variant domain's job,
///     and putting it here would mean the assembler knows about draw paths, platforms and features,
///   - no `#define`-into-`Preamble` assembly by the caller: the one place that writes a define line is
///     `Detail::AppendShaderProgramParts`, so two programs cannot spell the same macro differently,
///   - no SUB-PROGRAM part: a fragment's bytes enter a program as ONE `SourceText` holding that fragment's
///     assembled text, because a part carrying a `FShaderProgramDesc*` would need a cycle check and a
///     lifetime rule the part type does not have. That is the ONE composition the migration still spells
///     as text (`VirtualShadowMap`: `VsmSourceParts(KVsmCoreGlsl)` and friends), and it is listed as the
///     remaining gap in the batch report rather than hidden behind a helper that looks structural,
///   - no compiler call (this header knows GLSL text, not `IRenderService`).
#pragma once

#include <Core/Base/Fatal.h>
#include <Shader/ShaderPlatform.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The stage enumeration
// ══════════════════════════════════════════════════════════════════════════════════════════════════

// `EShaderStageType` (and its `ToString`) MOVED to `Plugins/Rendering/ShaderProgram/Public/Shader/ShaderPlatform.h`
// in F3-F7 / M0: the shader LIBRARY (`ShaderProgram`, `TYPE Runtime`) owns the key, the catalog and the
// binary container, so it has to be able to name a stage without including `Render`. `ShaderPlatform.h`
// is included above, so every existing consumer of `Maho::EShaderStageType` /
// `Maho::ToString(EShaderStageType)` is unchanged -- same enumerators, same values, same signatures.

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The parts
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The responsibility ONE part of an assembled program carries.
///
/// This enum is the whole F2 contract: the caller says WHAT a piece of text IS, and the assembler derives
/// HOW it is spliced. A caller can no longer "just append a `#version`" or "just append the math library
/// again" — those are `Preamble` / `SourceText` parts, and both are validated.
enum class EShaderProgramPartType : std::uint8_t
{
	/// @brief An ordinary GLSL fragment, appended verbatim (a body, a shared math library, a snippet).
	///
	/// `SourceText = 0` on purpose: it is the NEUTRAL value, so a zero-initialised part never silently
	/// claims to be a `Preamble`.
	SourceText = 0,

	/// @brief The `#version` line (plus, in the future, the stage's own `#define`s). EXACTLY ONE, FIRST.
	Preamble = 1,

	/// @brief One generated `K<Prefix>BlockGlsl`, spliced AT THIS POSITION — never through a marker.
	BlockDeclaration = 2,
};

/// @brief Human-readable part-type name (`"SourceText"` / `"Preamble"` / `"BlockDeclaration"`).
[[nodiscard]] constexpr const char* ToString(EShaderProgramPartType Type) noexcept
{
	switch (Type)
	{
	case EShaderProgramPartType::SourceText:       return "SourceText";
	case EShaderProgramPartType::Preamble:         return "Preamble";
	case EShaderProgramPartType::BlockDeclaration: return "BlockDeclaration";
	}
	return "Unknown";
}

/// @brief ONE element of `FShaderProgramDesc::Parts`.
///
/// @note `Text` is NEVER mutated and NEVER searched by the assembler: for a `BlockDeclaration` it IS the
///       generated declaration, so the "where does the block go" question is answered by this element's
///       POSITION in the list and by nothing else. That is the whole difference from the pre-F2 splice,
///       which answered it with `Source.find("//@MAHO_UBO_BLOCK@")`.
struct FShaderProgramPart
{
	/// @brief What this piece of text is (see `EShaderProgramPartType`).
	EShaderProgramPartType Type = EShaderProgramPartType::SourceText;

	/// @brief The text: the literal for `Preamble` / `SourceText`, the generated block for a
	///        `BlockDeclaration`.
	std::string_view Text = {};

	/// @brief `BlockDeclaration` only: the `GD_UBO_BINDING` token this declaration's slot resolves to.
	///
	/// EMPTY for a storage block (its `.block` carries a LITERAL `binding`, so the generated text names
	/// the slot itself) and for a push constant (not descriptor-backed at all). Non-empty means the
	/// assembler prepends `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING <Binding>` to the declaration.
	/// Setting it on any other part type is a CONTRACT VIOLATION (the caller confused two responsibilities).
	std::string_view Binding = {};

	/// @brief `BlockDeclaration` only: the macro NAME the assembler re-defines instead of
	///        `GD_UBO_BINDING`.
	///
	/// EMPTY (the default) keeps the historical `GD_UBO_BINDING` shape byte for byte, so every existing
	/// desc is unchanged. Non-empty emits `#undef <BindingMacro>` / `#define <BindingMacro> <Binding>`
	/// instead, which is how a stage whose `.glsl` already names its own slot macro (`Foliage`:
	/// `FOLIAGE_ARGS_BINDING`) is described without a plugin-local `Source.replace`.
	///
	/// Only meaningful together with a non-empty `Binding` on a `BlockDeclaration`: there would be nothing
	/// to define otherwise, so any other combination is refused as `BindingOnNonBlockPart`.
	std::string_view BindingMacro = {};
};

/// @brief A `Preamble` part: the `#version` line (+ the stage's own prologue defines).
[[nodiscard]] constexpr FShaderProgramPart PreamblePart(std::string_view Text) noexcept
{
	FShaderProgramPart Part{};
	Part.Type = EShaderProgramPartType::Preamble;
	Part.Text = Text;
	return Part;
}

/// @brief An ordinary fragment: appended verbatim, at this position, exactly once.
[[nodiscard]] constexpr FShaderProgramPart SourcePart(std::string_view Text) noexcept
{
	FShaderProgramPart Part{};
	Part.Type = EShaderProgramPartType::SourceText;
	Part.Text = Text;
	return Part;
}

/// @brief A generated block declaration, spliced at this position.
/// @param Glsl    the generated `K<Prefix>BlockGlsl`.
/// @param Binding the `GD_UBO_BINDING` token for a `std140` block (see `FShaderProgramPart::Binding`);
///                EMPTY for a storage block / a push constant.
[[nodiscard]] constexpr FShaderProgramPart BlockPart(std::string_view Glsl,
	std::string_view Binding = {}) noexcept
{
	FShaderProgramPart Part{};
	Part.Type = EShaderProgramPartType::BlockDeclaration;
	Part.Text = Glsl;
	Part.Binding = Binding;
	return Part;
}

/// @brief A generated block declaration that re-defines a macro OTHER than `GD_UBO_BINDING`.
///
/// The one desc in this repository that uses it today is `Foliage`, whose `.glsl` spells its `std140`
/// slot as `FOLIAGE_ARGS_BINDING`; the assembler emits `#undef FOLIAGE_ARGS_BINDING` /
/// `#define FOLIAGE_ARGS_BINDING <Binding>` before `Glsl`, which is byte for byte what the plugin's
/// hand-written splice did.
/// @param Glsl         the generated block declaration.
/// @param BindingMacro the macro NAME to define (must be non-empty -- that is the whole point of this
///                     factory; `BlockPart` is the `GD_UBO_BINDING` spelling).
/// @param Binding      the token the macro is defined to (a literal slot or another macro name).
[[nodiscard]] constexpr FShaderProgramPart BlockPartWithMacro(std::string_view Glsl,
	std::string_view BindingMacro, std::string_view Binding) noexcept
{
	FShaderProgramPart Part{};
	Part.Type = EShaderProgramPartType::BlockDeclaration;
	Part.Text = Glsl;
	Part.Binding = Binding;
	Part.BindingMacro = BindingMacro;
	return Part;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The description
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One `(name, value)` shader define — the unit of the variant model (F4) and of the cache key (F3).
///
/// It is EMITTED by the assembler, never by the caller: a variant resolver (F4) decides the LIST, and
/// `CheckShaderProgramStructure` proves each entry can be written as a directive at all
/// (`EmptyDefineName` / `DuplicateDefineName`), so the ONE place that knows the `#define` spelling is
/// `Detail::AppendShaderProgramParts` — no caller assembles a define string into its `Preamble` again.
struct FShaderDefine
{
	/// @brief The macro name, exactly as it is emitted (`GD_VERTEX_COLOR`).
	std::string_view Name = {};

	/// @brief The replacement token, or EMPTY for a bare `#define NAME`.
	std::string_view Value = {};
};

/// @brief The ONE description of an assembled GLSL program (plan item F2, batch B2).
///
/// The fields are ordered for the next step, not for today:
///   - `Id` is stable text, so a cache entry / a log line can name the program (`"GPUDriven.Cull"`);
///   - `Stage` is the stage the bytes compile as, which the compiler call needs and which the (F3) key
///     hashes — it is NOT inferred from `Id`, so a rename cannot silently change the stage;
///   - `Parts` is the assembly order, and only that;
///   - `Defines` is `(name, value)` so that hashing it (F3) can be order-independent by sorting, so that
///     F4's resolver has one place to put its verdict, and so that the assembler has ONE list to emit —
///     in that list's order — right after the `Preamble`'s `#version` line.
///
/// A desc is expected to be `constexpr` and `static`, so that the program's shape is a BUILD-time fact
/// (see the `static_assert` next to `KCullProgramDesc` in `GPUDrivenShaders.h`).
struct FShaderProgramDesc
{
	/// @brief Stable program name, e.g. `"GPUDriven.Cull"` (diagnostics now, cache key in F3).
	std::string_view Id = {};

	/// @brief The stage these bytes compile as (already the pipeline's stage today).
	EShaderStageType Stage = EShaderStageType::Compute;

	/// @brief The ordered parts. Assembly is a traversal of this list; nothing is searched for.
	std::span<const FShaderProgramPart> Parts = {};

	/// @brief The `(name, value)` macros of THIS permutation, in EMISSION order (F4's resolver fills it).
	///
	/// The assembler emits them immediately after the `Preamble`'s first line, i.e. after `#version ...\n`
	/// and before the rest of the preamble — the only legal position, since glslang accepts the directive
	/// only as the stage's first token and a `#define` before it would make it illegal.
	///
	/// The FRAGMENT form REFUSES a non-empty list (`DefinesInFragment`): a fragment has no `#version` to
	/// emit them after, so the COMPLETE program that consumes it owns them. (A `#define` inside a
	/// `SourceText` part is a different thing and stays legal — the VSM allocator ships two group-size
	/// macros that way; what must not happen is two spellings of ONE macro, one from text and one from a
	/// resolver, which is precisely what this field removes.)
	std::span<const FShaderDefine> Defines = {};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The pure contract check
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The ONE GLSL directive whose position may never be in doubt.
inline constexpr std::string_view KShaderProgramVersionDirective = "#version";

/// @brief Why a `FShaderProgramDesc` cannot be assembled.
///
/// Every value is a defect a mechanical edit of a desc can introduce, so the names are the diagnosis and
/// `Samples/Sandbox` asserts each one individually.
enum class EShaderProgramAssemblyViolation : std::uint8_t
{
	/// @brief The desc is legal.
	None = 0,

	/// @brief `Parts` is empty: nothing to assemble (a caller that forgot to declare anything).
	NoParts,

	/// @brief `Preamble` parts are missing: the program would reach glslang with no `#version`.
	MissingPreamble,

	/// @brief More than one `Preamble`: a second one is the exact defect F2 exists to kill.
	MultiplePreambles,

	/// @brief A non-empty part precedes the `Preamble`: `#version` would not be the first token.
	PreambleNotFirst,

	/// @brief No part carries a `#version` line: glslang rejects the program with no useful diagnosis.
	MissingVersionDirective,

	/// @brief More than one `#version` line across all parts: the classic "caller re-emitted the header".
	MultipleVersionDirectives,

	/// @brief The ONE `#version` is not inside the `Preamble` part: the responsibility is misplaced.
	VersionOutsidePreamble,

	/// @brief The `Preamble`'s `#version` is not on its FIRST line (`#define` before it is illegal).
	PreambleVersionNotFirstLine,

	/// @brief The same text is used by two parts: a shared fragment (or a block) injected twice.
	DuplicatedPart,

	/// @brief A `BlockDeclaration` whose `Text` is empty: a slot in the list that would splice nothing.
	BlockDeclarationWithoutText,

	/// @brief `Binding` set on a part that is not a `BlockDeclaration` (two responsibilities confused).
	BindingOnNonBlockPart,

	/// @brief One `Defines` entry has an EMPTY `Name`.
	///
	/// The assembler would write `#define  <value>`, which is not a directive: the name is the ONLY part of
	/// the line that a shader can reference, so an unnamed define is a resolver bug with no possible use.
	/// REFUSED rather than skipped, because silently dropping an entry is the silent-drift class this batch
	/// exists to remove.
	EmptyDefineName,

	/// @brief Two `Defines` entries carry the SAME `Name`.
	///
	/// The list is emitted in ORDER, so the second occurrence would be a re-`#define` of a macro the first
	/// one already defined: with a different value glslang rejects the stage (the "macro redefined" error
	/// that reads like a shader bug), and with the same value it is a line whose position the resolver did
	/// not intend. Either way the fix belongs at the resolver, so the desc reports it by name.
	DuplicateDefineName,

	/// @brief **FRAGMENT form only:** a part's text carries a `#version` line.
	///
	/// The DEFINITION of a fragment is "no `#version`": the consumer (a program's `Preamble` part, or
	/// `GPUDriven` for `KVsmSamplingGlsl`) owns the directive, and glslang only accepts it as the first
	/// token of the stage. A fragment that carried one would be spliced AFTER that prologue, i.e. a
	/// directive in the middle of a stage.
	VersionInFragment,

	/// @brief **FRAGMENT form only:** the desc has a `Preamble` part.
	///
	/// `Preamble` IS the type that owns the `#version` line, so its presence means a COMPLETE program reached
	/// the fragment entry point — refused rather than assembled, because the fragment output would then be a
	/// second program's prologue in the middle of the consumer's stage.
	PreambleInFragment,

	/// @brief **FRAGMENT form only:** `Defines` is non-empty.
	///
	/// The field is emitted directly after the `Preamble`'s `#version` line, and a fragment has NO preamble
	/// by definition — so there is no legal position for it here: anything the assembler wrote would land
	/// before (or in the middle of) the consumer's prologue, i.e. exactly the "directive that is not the
	/// first token" failure the form exists to prevent. The macros therefore belong to the COMPLETE program
	/// that consumes the fragment.
	DefinesInFragment,
};

/// @brief Human-readable violation name (the failure label, and the Sandbox's assertion text).
[[nodiscard]] constexpr const char* ToString(EShaderProgramAssemblyViolation Violation) noexcept
{
	switch (Violation)
	{
	case EShaderProgramAssemblyViolation::None:                        return "None";
	case EShaderProgramAssemblyViolation::NoParts:                     return "NoParts";
	case EShaderProgramAssemblyViolation::MissingPreamble:             return "MissingPreamble";
	case EShaderProgramAssemblyViolation::MultiplePreambles:           return "MultiplePreambles";
	case EShaderProgramAssemblyViolation::PreambleNotFirst:            return "PreambleNotFirst";
	case EShaderProgramAssemblyViolation::MissingVersionDirective:     return "MissingVersionDirective";
	case EShaderProgramAssemblyViolation::MultipleVersionDirectives:   return "MultipleVersionDirectives";
	case EShaderProgramAssemblyViolation::VersionOutsidePreamble:      return "VersionOutsidePreamble";
	case EShaderProgramAssemblyViolation::PreambleVersionNotFirstLine: return "PreambleVersionNotFirstLine";
	case EShaderProgramAssemblyViolation::DuplicatedPart:              return "DuplicatedPart";
	case EShaderProgramAssemblyViolation::BlockDeclarationWithoutText: return "BlockDeclarationWithoutText";
	case EShaderProgramAssemblyViolation::BindingOnNonBlockPart:       return "BindingOnNonBlockPart";
	case EShaderProgramAssemblyViolation::EmptyDefineName:             return "EmptyDefineName";
	case EShaderProgramAssemblyViolation::DuplicateDefineName:         return "DuplicateDefineName";
	case EShaderProgramAssemblyViolation::VersionInFragment:           return "VersionInFragment";
	case EShaderProgramAssemblyViolation::PreambleInFragment:          return "PreambleInFragment";
	case EShaderProgramAssemblyViolation::DefinesInFragment:           return "DefinesInFragment";
	}
	return "Unknown";
}

/// @brief The verdict of `CheckShaderProgramDesc`, with the part indexes that produced it.
struct FShaderProgramAssemblyCheck
{
	/// @brief `None` when the desc may be assembled.
	EShaderProgramAssemblyViolation Violation = EShaderProgramAssemblyViolation::None;

	/// @brief Index into `Parts` of the offending part (`0` when the defect is not about one part).
	std::size_t Offender = 0u;

	/// @brief Index of the OTHER part involved (the earlier duplicate / the preamble), when there is one.
	std::size_t Peer = 0u;

	[[nodiscard]] constexpr bool IsLegal() const noexcept
	{
		return Violation == EShaderProgramAssemblyViolation::None;
	}
};

/// @brief How many `#version` directives `Text` carries.
///
/// A directive is LINE-ANCHORED, so a comment that mentions `#version` (`// #version 450`) is not counted
/// and a real one always is. `constexpr` on purpose: the count is a BUILD-time fact of an embedded
/// literal, and `CheckShaderProgramDesc` (also `constexpr`) is what turns it into a build failure.
[[nodiscard]] constexpr std::size_t CountVersionDirectives(std::string_view Text) noexcept
{
	std::size_t Count = 0u;
	std::size_t LineBegin = 0u;
	while (LineBegin < Text.size())
	{
		const std::size_t LineEnd = Text.find('\n', LineBegin);
		const std::size_t Stop    = (LineEnd == std::string_view::npos) ? Text.size() : LineEnd;
		if (Text.substr(LineBegin, Stop - LineBegin).starts_with(KShaderProgramVersionDirective))
		{
			++Count;
		}
		if (LineEnd == std::string_view::npos)
		{
			break;
		}
		LineBegin = LineEnd + 1u;
	}
	return Count;
}

/// @brief `Text` up to (excluding) its first `'\n'`.
[[nodiscard]] constexpr std::string_view FirstLineOf(std::string_view Text) noexcept
{
	const std::size_t LineEnd = Text.find('\n');
	return (LineEnd == std::string_view::npos) ? Text : Text.substr(0u, LineEnd);
}

/// @brief Rules 1-3 of the contract — shared VERBATIM by both FORMS (complete and fragment).
///
/// A fragment has the same list discipline as a program (a non-empty list, a block that carries its text,
/// a `Binding` only on a block, and a `Defines` list whose every entry can actually be written as a
/// directive); only the `Preamble` / `#version` rules differ. Extracting exactly those rules is what keeps
/// the forms from drifting apart while leaving the Complete form's version rules a literal sequence below.
///
/// `Defines` is validated as DATA here, not as text: a name is non-empty (`EmptyDefineName`) and unique
/// (`DuplicateDefineName`). Those two facts are what make the assembler's byte count a pure function of the
/// desc, and they hold for BOTH forms — whether the form may EMIT the list is a separate question, answered
/// by `DefinesInFragment` in the fragment checker.
[[nodiscard]] constexpr FShaderProgramAssemblyCheck CheckShaderProgramStructure(
	const FShaderProgramDesc& Desc) noexcept
{
	FShaderProgramAssemblyCheck Result{};

	// 1) There has to be something to assemble.
	if (Desc.Parts.empty())
	{
		Result.Violation = EShaderProgramAssemblyViolation::NoParts;
		return Result;
	}

	// 2) Every define can be written as a directive: it needs a name, and no two entries may claim the
	//    same one. Both are checked BEFORE any text rule, because they are properties of the variant list
	//    the resolver produced -- the earliest, cheapest defect to name, and the one whose `Offender` /
	//    `Peer` are `Defines` indexes rather than part indexes.
	for (std::size_t Index = 0u; Index < Desc.Defines.size(); ++Index)
	{
		if (Desc.Defines[Index].Name.empty())
		{
			Result.Violation = EShaderProgramAssemblyViolation::EmptyDefineName;
			Result.Offender  = Index;
			return Result;
		}
		for (std::size_t Earlier = 0u; Earlier < Index; ++Earlier)
		{
			if (Desc.Defines[Earlier].Name == Desc.Defines[Index].Name)
			{
				Result.Violation = EShaderProgramAssemblyViolation::DuplicateDefineName;
				Result.Offender  = Index;
				Result.Peer      = Earlier;
				return Result;
			}
		}
	}

	// 3) Structural per-part validity: a block has text, and only a block owns a binding (or the NAME of
	//    the macro that binding is defined through -- a macro name with nothing to define is the same
	//    confusion, so it is refused rather than silently emitting an empty `#define`).
	for (std::size_t Index = 0u; Index < Desc.Parts.size(); ++Index)
	{
		const FShaderProgramPart& Part = Desc.Parts[Index];
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			if (Part.Text.empty())
			{
				Result.Violation = EShaderProgramAssemblyViolation::BlockDeclarationWithoutText;
				Result.Offender  = Index;
				return Result;
			}
			if (!Part.BindingMacro.empty() && Part.Binding.empty())
			{
				// A custom slot macro with no slot to define: `#undef X` / `#define X` (nothing) would
				// hand glslang a macro that expands to nothing, i.e. a `binding = ;` line.
				Result.Violation = EShaderProgramAssemblyViolation::BindingOnNonBlockPart;
				Result.Offender  = Index;
				return Result;
			}
		}
		else if (!Part.Binding.empty() || !Part.BindingMacro.empty())
		{
			Result.Violation = EShaderProgramAssemblyViolation::BindingOnNonBlockPart;
			Result.Offender  = Index;
			return Result;
		}
	}

	return Result;
}

/// @brief Rule 4 of the contract — shared VERBATIM by both FORMS: no text appears twice.
///
/// IDENTITY comparison of (data, size): the same embedded literal used by two parts. This is what catches
/// "the shared math library was appended twice" WITHOUT parsing any text, and it equally catches one block
/// declaration spliced at two positions (a GLSL redeclaration). Empty texts have no identity (and adding
/// nothing twice is harmless), so they are skipped.
///
/// The two forms share it because the defect it names ("the core arrived twice", the SMRT redeclaration) is
/// a property of the PARTS, not of the form: a fragment assembled with its own core twice is exactly as
/// broken as a program, and the consumer only sees the resulting glslang error.
[[nodiscard]] constexpr FShaderProgramAssemblyCheck CheckShaderProgramPartIdentity(
	const FShaderProgramDesc& Desc) noexcept
{
	FShaderProgramAssemblyCheck Result{};
	for (std::size_t Index = 0u; Index < Desc.Parts.size(); ++Index)
	{
		const FShaderProgramPart& Part = Desc.Parts[Index];
		if (Part.Text.empty())
		{
			continue;
		}
		for (std::size_t Earlier = 0u; Earlier < Index; ++Earlier)
		{
			const FShaderProgramPart& Other = Desc.Parts[Earlier];
			if (Other.Text.data() == Part.Text.data() && Other.Text.size() == Part.Text.size())
			{
				Result.Violation = EShaderProgramAssemblyViolation::DuplicatedPart;
				Result.Offender  = Index;
				Result.Peer      = Earlier;
				return Result;
			}
		}
	}
	return Result;
}

/// @brief THE **COMPLETE**-form assembly contract, as a PURE function over a desc (no device, no allocation,
///        `constexpr`).
///
/// The rules, in the order they are reported:
///   1. `Parts` is non-empty;
///   2. every `Defines` entry has a non-empty, unique `Name` (`EmptyDefineName` / `DuplicateDefineName`);
///   3. every `BlockDeclaration` has text, and no other part carries a `Binding`;
///   4. exactly one `Preamble`, it carries the ONE `#version` (on its first line) and it is the first
///      non-empty part;
///   5. no text appears twice (a shared fragment or a block spliced at two positions).
///
/// Rules 1-3 and rule 5 are `CheckShaderProgramStructure` / `CheckShaderProgramPartIdentity` (shared with
/// the FRAGMENT form); only step 4 — the part of the contract that IS the difference between a stage and a
/// fragment — is written out here. Its text, its order and its verdicts are exactly what shipped before the
/// fragment form existed, and the thirteen shipped descs prove it: every one of them still passes THIS
/// function with the same result and the same bytes.
///
/// A NON-EMPTY `Defines` is legal here and is EMITTED by the assembler (see
/// `Detail::AppendShaderProgramParts`), which is why this form — the one that owns a `#version` line — is the
/// only form that may carry one: the `#define`s go directly after that line.
///
/// The version rules come BEFORE the duplicate rule on purpose: the defect that made F2 necessary is
/// "a caller emitted a second `#version`", and reporting it as `MultipleVersionDirectives` is the
/// diagnosis that names the glslang failure. Two identical parts are still caught — just after the
/// version facts pass.
///
/// The order is fixed so that a desc with two defects always reports the same one, which is what makes a
/// negative Sandbox case able to assert the exact reason instead of "some rejection".
[[nodiscard]] constexpr FShaderProgramAssemblyCheck CheckShaderProgramDesc(
	const FShaderProgramDesc& Desc) noexcept
{
	// 1-3) Non-empty parts, the `Defines` list's own validity, per-part structure.
	FShaderProgramAssemblyCheck Result = CheckShaderProgramStructure(Desc);
	if (!Result.IsLegal())
	{
		return Result;
	}

	// 4) The preamble / `#version` facts.
	std::size_t PreambleCount    = 0u;
	std::size_t PreambleIndex    = Desc.Parts.size();
	std::size_t SecondPreamble   = Desc.Parts.size();
	std::size_t FirstNonEmpty    = Desc.Parts.size();
	std::size_t VersionTotal     = 0u;
	std::size_t VersionPartIndex = Desc.Parts.size();
	std::size_t SecondVersionPart = Desc.Parts.size();

	for (std::size_t Index = 0u; Index < Desc.Parts.size(); ++Index)
	{
		const FShaderProgramPart& Part = Desc.Parts[Index];
		if (!Part.Text.empty() && FirstNonEmpty == Desc.Parts.size())
		{
			FirstNonEmpty = Index;
		}
		if (Part.Type == EShaderProgramPartType::Preamble)
		{
			if (PreambleCount == 0u)
			{
				PreambleIndex = Index;
			}
			else if (PreambleCount == 1u)
			{
				SecondPreamble = Index;
			}
			++PreambleCount;
		}

		const std::size_t Directives = CountVersionDirectives(Part.Text);
		if (Directives > 0u)
		{
			if (VersionTotal == 0u)
			{
				VersionPartIndex = Index;
			}
			else if (SecondVersionPart == Desc.Parts.size())
			{
				SecondVersionPart = Index;
			}
			VersionTotal += Directives;
		}
	}

	if (PreambleCount == 0u)
	{
		Result.Violation = EShaderProgramAssemblyViolation::MissingPreamble;
		return Result;
	}
	if (PreambleCount > 1u)
	{
		Result.Violation = EShaderProgramAssemblyViolation::MultiplePreambles;
		Result.Offender  = SecondPreamble;
		Result.Peer      = PreambleIndex;
		return Result;
	}
	if (VersionTotal == 0u)
	{
		Result.Violation = EShaderProgramAssemblyViolation::MissingVersionDirective;
		Result.Offender  = PreambleIndex;
		return Result;
	}
	if (VersionTotal > 1u)
	{
		Result.Violation = EShaderProgramAssemblyViolation::MultipleVersionDirectives;
		if (SecondVersionPart != Desc.Parts.size())
		{
			// Two DIFFERENT parts each carry one: the second is the defect, the first is its peer.
			Result.Offender = SecondVersionPart;
			Result.Peer     = VersionPartIndex;
		}
		else
		{
			// ONE part carries both (a preamble that prepended a header to another header): offender and
			// peer are the same part, which is how a reader tells the two cases apart.
			Result.Offender = VersionPartIndex;
			Result.Peer     = VersionPartIndex;
		}
		return Result;
	}
	if (VersionPartIndex != PreambleIndex)
	{
		Result.Violation = EShaderProgramAssemblyViolation::VersionOutsidePreamble;
		Result.Offender  = VersionPartIndex;
		Result.Peer      = PreambleIndex;
		return Result;
	}
	if (FirstNonEmpty != PreambleIndex)
	{
		Result.Violation = EShaderProgramAssemblyViolation::PreambleNotFirst;
		Result.Offender  = PreambleIndex;
		Result.Peer      = FirstNonEmpty;
		return Result;
	}
	if (!FirstLineOf(Desc.Parts[PreambleIndex].Text).starts_with(KShaderProgramVersionDirective))
	{
		Result.Violation = EShaderProgramAssemblyViolation::PreambleVersionNotFirstLine;
		Result.Offender  = PreambleIndex;
		return Result;
	}

	// 4) No text appears twice -- the one rule that is form-INDEPENDENT (a fragment assembled with its own
	// core twice is exactly as broken as a program), so it is the shared identity check.
	return CheckShaderProgramPartIdentity(Desc);
}

/// @brief THE **FRAGMENT**-form assembly contract: the same structure rules, NO `Preamble`, NO `#version`.
///
/// A fragment is the text a program (or a consumer) splices AFTER its own prologue: `KVsmCoreGlsl`,
/// `KVsmSamplingGlsl` (`GPUDriven` composes it after its fragment `#version`), the per-tile work-item
/// mapping, the allocator's generated `#define`s and its shared prelude. What makes those texts fragments,
/// and what this function enforces, is exactly three negative facts:
///
///   1. NO part's text carries a `#version` line (`VersionInFragment`). That is the definition: the
///      directive belongs to the consumer's `Preamble`, and glslang only accepts it as the first token of a
///      stage — a fragment that smuggled one in would be a directive in the MIDDLE of that stage;
///   2. NO part is a `Preamble` (`PreambleInFragment`). The type exists to own the directive, so its
///      presence means a COMPLETE program reached this entry point; assembling it here would paste a second
///      program's prologue into the consumer's stage.
///   3. NO `Defines` (`DefinesInFragment`). The macros are emitted directly after a `#version` line, and a
///      fragment has none — so the COMPLETE program that consumes the fragment owns them, which is also
///      what keeps ONE program's variants from being spelled inside a text two programs share.
///
/// Everything else is IDENTICAL to the Complete form on purpose (a fragment is still a list of typed parts):
/// non-empty `Parts`, a `Defines` list that is either empty or valid (names present and unique), a block with
/// its text, a `Binding` only on a block, and no text twice. A `#define` INSIDE a part's text is NOT
/// forbidden — the allocator's two group-size macros are a fragment, and the rule that puts them after
/// `#version` is enforced by the Preamble of the program that consumes them (`PreambleVersionNotFirstLine` +
/// the fragment rule above: the consumer's `#version` must be its own first line, and this text cannot carry
/// one). The `Defines` FIELD is what a variant resolver owns, and it belongs to the program, not the fragment.
///
/// The rule order is fixed for the same reason as the Complete form's: a desc with two defects must always
/// report the same one, or a negative test can only assert "some rejection".
[[nodiscard]] constexpr FShaderProgramAssemblyCheck CheckShaderFragmentDesc(
	const FShaderProgramDesc& Desc) noexcept
{
	// 1-3) The shared structure rules: a fragment's part list obeys the same discipline as a program's.
	FShaderProgramAssemblyCheck Result = CheckShaderProgramStructure(Desc);
	if (!Result.IsLegal())
	{
		return Result;
	}

	// 4) The DEFINITION of a fragment: no part carries a `#version` line.
	for (std::size_t Index = 0u; Index < Desc.Parts.size(); ++Index)
	{
		if (CountVersionDirectives(Desc.Parts[Index].Text) > 0u)
		{
			Result.Violation = EShaderProgramAssemblyViolation::VersionInFragment;
			Result.Offender  = Index;
			return Result;
		}
	}

	// 5) ... no `Preamble` part either: that type IS the directive's owner.
	for (std::size_t Index = 0u; Index < Desc.Parts.size(); ++Index)
	{
		if (Desc.Parts[Index].Type == EShaderProgramPartType::Preamble)
		{
			Result.Violation = EShaderProgramAssemblyViolation::PreambleInFragment;
			Result.Offender  = Index;
			return Result;
		}
	}

	// 6) ... and no `Defines` list: the emission site is a `#version` line, which a fragment by definition
	//    does not have. Reported without an `Offender`: the defect is the FORM, not one element of a list.
	if (!Desc.Defines.empty())
	{
		Result.Violation = EShaderProgramAssemblyViolation::DefinesInFragment;
		return Result;
	}

	// 7) No text appears twice -- the shared identity rule.
	return CheckShaderProgramPartIdentity(Desc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The ONE append loop, and the TWO entry points that feed it
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace Detail
{

/// @brief `Desc.Parts` in order, and nothing else — the append loop both entry points share.
///
/// NOT an entry point: it assumes the caller already validated `Desc` with the checker of ITS form. It exists
/// as a named function so that "a fragment is assembled exactly like a program, minus the prologue" is a
/// property of the CODE rather than an argument: there is one loop, one reserve computation, one
/// `#undef` / `#define <slot macro>` shape and one `#define <name> <value>` shape in this header (the slot
/// macro being `GD_UBO_BINDING` unless the part names another one through `BindingMacro`).
///
/// TWO things are ADDED to the parts' text, and nowhere else in the engine is either written:
///   - a bound `BlockDeclaration` is preceded by its `#undef` / `#define <slot macro>` pair;
///   - `Desc.Defines` is emitted — in LIST ORDER — directly after the `Preamble`'s first line, i.e. after
///     `#version ...\n` and before the rest of the preamble. That position is the only legal one: glslang
///     accepts `#version` only as the stage's first token, so a define may not precede it, and a define
///     placed after a later part would be a macro introduced in the middle of the declarations it governs.
///     `CheckShaderProgramDesc` guarantees the `Preamble` is the first non-empty part and that its first
///     line IS the directive; `CheckShaderFragmentDesc` refuses a non-empty `Defines` at all, so a fragment
///     never reaches this branch.
///
/// @param Desc a desc that has already passed `CheckShaderProgramDesc` or `CheckShaderFragmentDesc`.
/// @return the assembled bytes.
[[nodiscard]] inline std::string AppendShaderProgramParts(const FShaderProgramDesc& Desc)
{
	// The define lines are bytes this function WRITES, not part text, so the reserve computation has to
	// account for them: `#define ` (8) + Name + ` ` (one, only when there is a value) + Value + `\n` (1)
	// is at most `10 + Name.size() + Value.size()`. That is the SAME formula the loop below appends with,
	// so a long define list cannot reallocate the buffer mid-span (which would be a silent performance
	// cliff on every variant permutation) and the count can never drift from the emission.
	std::size_t DefineBytes = 0u;
	for (const FShaderDefine& Define : Desc.Defines)
	{
		DefineBytes += 10u + Define.Name.size() + Define.Value.size();
	}

	std::size_t ReserveBytes = 16u + DefineBytes;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		ReserveBytes += Part.Text.size();
		if (Part.Type == EShaderProgramPartType::BlockDeclaration && !Part.Binding.empty())
		{
			// `#undef <macro>\n#define <macro> <token>\n` -- counted with the macro the part NAMES, so a
			// custom slot macro (`FOLIAGE_ARGS_BINDING`) reserves exactly as much as `GD_UBO_BINDING`.
			const std::string_view Macro =
				Part.BindingMacro.empty() ? std::string_view{ "GD_UBO_BINDING" } : Part.BindingMacro;
			ReserveBytes += 2u * Macro.size() + Part.Binding.size() + 20u;
		}
	}

	std::string Source;
	Source.reserve(ReserveBytes);
	bool bDefinesEmitted = false;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration && !Part.Binding.empty())
		{
			// Exactly what the pre-F2 single-marker splice emitted, byte for byte -- for the historical
			// `GD_UBO_BINDING` AND for a slot macro the desc names.
			const std::string_view Macro =
				Part.BindingMacro.empty() ? std::string_view{ "GD_UBO_BINDING" } : Part.BindingMacro;
			Source.append("#undef ");
			Source.append(Macro);
			Source.append("\n#define ");
			Source.append(Macro);
			Source.append(" ");
			Source.append(Part.Binding);
			Source.append("\n");
		}

		// The ONE emission site of `Desc.Defines` (see the doc comment above): the preamble's first line
		// first, then the defines in list order, then whatever the preamble wrote after `#version ...\n`.
		// A value EMPTY means a bare `#define <Name>` (GLSL's "defined, no replacement"), which is exactly
		// how the pre-resolver code spelled the two group-size macros it hand-appended.
		if (!bDefinesEmitted && !Desc.Defines.empty() && Part.Type == EShaderProgramPartType::Preamble)
		{
			const std::size_t LineEnd = Part.Text.find('\n');
			if (LineEnd == std::string_view::npos)
			{
				// A preamble that is ONE line with no trailing newline: the directive still has to END
				// before a define may start, so the newline is supplied (the reserve's 16-byte slack
				// covers it).
				Source.append(Part.Text);
				Source.append("\n");
			}
			else
			{
				Source.append(Part.Text.substr(0u, LineEnd + 1u));
			}
			for (const FShaderDefine& Define : Desc.Defines)
			{
				Source.append("#define ");
				Source.append(Define.Name);
				if (!Define.Value.empty())
				{
					Source.append(" ");
					Source.append(Define.Value);
				}
				Source.append("\n");
			}
			if (LineEnd != std::string_view::npos)
			{
				Source.append(Part.Text.substr(LineEnd + 1u));
			}
			bDefinesEmitted = true;
			continue;
		}

		Source.append(Part.Text);
	}
	return Source;
}

} // namespace Detail

/// @brief THE COMPLETE-form assembler: `Desc.Parts` in order, `#version` first, and nothing else.
///
/// This is the ONLY function in the engine that turns a COMPLETE program description into GLSL bytes. It:
///   - validates the desc first (`CheckShaderProgramDesc`) and is FATAL on a violation in a checked
///     build, so a malformed desc is caught at source-assembly time instead of as a glslang error that
///     reads like a shader bug. In a shipping build it returns an EMPTY source, which then fails to
///     compile loudly rather than compiling a program that silently lost a block;
///   - appends each `SourceText` / `Preamble` verbatim, and each `BlockDeclaration` at its position,
///     prefixed by the `#undef` / `#define <slot macro>` pair when the part carries a `Binding`;
///   - splices `Desc.Defines` in list order directly after the `Preamble`'s `#version` line, so a variant
///     resolver's verdict reaches the compiler without any caller building a `#define` string;
///   - never searches the text: there is no marker, no `find`, no count.
///
/// Byte-for-byte equality with the pre-F2 path is the migration's acceptance criterion: for
/// `GPUDriven.Cull` it is asserted by `Samples/Sandbox` (`B2_ShaderProgramDescTests.h`) against the
/// retained `DIAGNOSTIC-ONLY` legacy builder, so the refactor is proven to change no shader text. That
/// statement, and every byte of every program it covers, is UNCHANGED by the fragment form: this function
/// validates with the same checker as before and appends with the shared loop, which is the code it always
/// ran.
/// @param Desc the program description (expected to be `constexpr` / `static`).
/// @return the complete GLSL source the compiler is handed.
[[nodiscard]] inline std::string AssembleShaderProgram(const FShaderProgramDesc& Desc)
{
	const FShaderProgramAssemblyCheck Check = CheckShaderProgramDesc(Desc);
	MAHO_CHECKF(Check.IsLegal(),
		"shader program '%.*s' (%s) cannot be assembled: %s at part #%zu (peer #%zu) -- see "
		"Render/ShaderProgramDesc.h for the contract",
		static_cast<int>(Desc.Id.size()), Desc.Id.data(), ToString(Desc.Stage),
		ToString(Check.Violation), Check.Offender, Check.Peer);
	if (!Check.IsLegal())
	{
		// Unreachable in a checked build (the check above is fatal) and deliberately total here: the stage
		// then fails to compile, loudly, instead of shader bytes that lost a declaration.
		return std::string{};
	}
	return Detail::AppendShaderProgramParts(Desc);
}

/// @brief THE FRAGMENT-form assembler: `Desc.Parts` in order, with NO prologue of its own.
///
/// The bytes it returns are meant to be SPLICED into a program (or, for `KVsmSamplingGlsl`, into a
/// consumer's stage) AFTER that program's `Preamble`. It therefore:
///   - validates with `CheckShaderFragmentDesc`, which is what proves the output carries no `#version` —
///     the one property the consumer cannot verify for itself, because it only ever sees the joined text;
///   - is FATAL on a violation for the same reason `AssembleShaderProgram` is: a fragment that carried a
///     directive would otherwise fail inside a stage nobody localised the defect to, and a name plus a part
///     index is the whole diagnosis;
///   - appends through the SAME loop as the Complete form, so a `BlockDeclaration` in a fragment is spliced
///     at its position, and `#undef` / `#define GD_UBO_BINDING` is emitted for a bound block exactly as it is
///     in a program (no VSM fragment uses a `Binding` today — every one of its blocks bakes its slot into its
///     own `.block` — but a fragment is not a special text format, so the capability is not restricted).
///
/// It performs NO prologue work at all: no `#version` is emitted, none is assumed, and none is stripped.
/// @param Desc the fragment description (a desc with zero `Preamble` parts and no `#version` anywhere).
/// @return the fragment's GLSL text, ready to be placed after a prologue.
[[nodiscard]] inline std::string AssembleShaderFragment(const FShaderProgramDesc& Desc)
{
	const FShaderProgramAssemblyCheck Check = CheckShaderFragmentDesc(Desc);
	MAHO_CHECKF(Check.IsLegal(),
		"shader fragment '%.*s' (%s) cannot be assembled: %s at part #%zu (peer #%zu) -- a FRAGMENT carries "
		"no `#version` and no `Preamble` (the consumer owns the directive); see Render/ShaderProgramDesc.h "
		"for the contract",
		static_cast<int>(Desc.Id.size()), Desc.Id.data(), ToString(Desc.Stage),
		ToString(Check.Violation), Check.Offender, Check.Peer);
	if (!Check.IsLegal())
	{
		// Unreachable in a checked build (the check above is fatal) and deliberately total here: the
		// CONSUMER's stage then fails to compile, loudly, instead of the process handing glslang a fragment
		// that silently lost a declaration or a prologue.
		return std::string{};
	}
	return Detail::AppendShaderProgramParts(Desc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The BUILD-time proofs of the FRAGMENT form (a self-test of this header, not an API)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `CheckShaderFragmentDesc` is `constexpr` for the same reason `CheckShaderProgramDesc` is: a desc that
// cannot be assembled should break the BUILD of every consumer, not the first frame that needs the stage.
// These cases are the proof that the checker itself does what its doc says — one LEGAL fragment (including a
// `#define`, which the form allows) and one mutation per rule, each pinned to its exact violation. They are
// not an API: nothing outside this block names it.
namespace ShaderFragmentContractProof
{

/// @brief Two ordinary fragment texts (a body and a constant), plus a directive that must be refused.
inline constexpr std::string_view KFragmentBodyA = "layout(local_size_x = 64) in;\n";
inline constexpr std::string_view KFragmentBodyB = "const uint VSM_SELF_TEST = 1u;\n";
inline constexpr std::string_view KFragmentDefine = "#define VSM_SELF_TEST_GROUP 256\n";
inline constexpr std::string_view KFragmentVersion = "#version 450\n";

/// @brief LEGAL: a fragment may carry ordinary text, a constant AND a `#define` — not a `#version`.
inline constexpr std::array<FShaderProgramPart, 3> KLegalParts = { {
	SourcePart(KFragmentBodyB),
	SourcePart(KFragmentDefine),
	SourcePart(KFragmentBodyA),
} };
inline constexpr FShaderProgramDesc KLegalDesc = {
	"SelfTest.Fragment",
	EShaderStageType::Compute,
	KLegalParts,
};
static_assert(CheckShaderFragmentDesc(KLegalDesc).IsLegal(),
	"a fragment of ordinary text + a `#define` is legal: only `#version` (and a `Preamble` part) is "
	"forbidden, because the directive is the CONSUMER's");

// A fragment whose part text carries the directive: THE rule this form exists for.
inline constexpr std::array<FShaderProgramPart, 2> KVersionParts = { {
	SourcePart(KFragmentBodyA),
	SourcePart(KFragmentVersion),
} };
inline constexpr FShaderProgramDesc KVersionDesc = {
	"SelfTest.FragmentVersion",
	EShaderStageType::Compute,
	KVersionParts,
};
static_assert(CheckShaderFragmentDesc(KVersionDesc).Violation
		== EShaderProgramAssemblyViolation::VersionInFragment
	&& CheckShaderFragmentDesc(KVersionDesc).Offender == 1u,
	"a fragment part carrying a `#version` line is refused as VersionInFragment, at the offending part");

// A COMPLETE desc handed to the fragment entry point: refused by its structure, not assembled.
inline constexpr std::array<FShaderProgramPart, 2> KPreambleParts = { {
	PreamblePart(KFragmentVersion),
	SourcePart(KFragmentBodyA),
} };
inline constexpr FShaderProgramDesc KPreambleDesc = {
	"SelfTest.FragmentWithPreamble",
	EShaderStageType::Compute,
	KPreambleParts,
};
static_assert(CheckShaderFragmentDesc(KPreambleDesc).Violation
		== EShaderProgramAssemblyViolation::VersionInFragment,
	"a COMPLETE desc reaches the fragment entry point as an ordinary `#version` violation first (its "
	"directive is in a part's text), which is what makes a mis-called form a named FATAL");
static_assert(CheckShaderProgramDesc(KPreambleDesc).IsLegal(),
	"... and the SAME desc is a legal COMPLETE program, i.e. the two forms reject exactly each other's "
	"descs and nothing else");

// The type rule on its own: a `Preamble` with fragment-shaped text (no directive) is still refused.
inline constexpr std::array<FShaderProgramPart, 2> KPreambleOnlyParts = { {
	SourcePart(KFragmentBodyA),
	PreamblePart(KFragmentDefine),
} };
inline constexpr FShaderProgramDesc KPreambleOnlyDesc = {
	"SelfTest.FragmentPreambleType",
	EShaderStageType::Compute,
	KPreambleOnlyParts,
};
static_assert(CheckShaderFragmentDesc(KPreambleOnlyDesc).Violation
		== EShaderProgramAssemblyViolation::PreambleInFragment,
	"a `Preamble` part in a fragment is refused as PreambleInFragment: the type exists to OWN the `#version` "
	"line, so its presence means the wrong form was called");

// The shared structure rule still applies: an empty part list.
inline constexpr FShaderProgramDesc KEmptyDesc = {
	"SelfTest.FragmentEmpty",
	EShaderStageType::Compute,
	std::span<const FShaderProgramPart>{},
};
static_assert(CheckShaderFragmentDesc(KEmptyDesc).Violation == EShaderProgramAssemblyViolation::NoParts,
	"a fragment still needs at least one part (the structure rules are SHARED with the Complete form)");

// The shared identity rule still applies: the same text twice.
inline constexpr std::array<FShaderProgramPart, 2> KDuplicatedParts = { {
	SourcePart(KFragmentBodyA),
	SourcePart(KFragmentBodyA),
} };
inline constexpr FShaderProgramDesc KDuplicatedDesc = {
	"SelfTest.FragmentDuplicate",
	EShaderStageType::Compute,
	KDuplicatedParts,
};
static_assert(CheckShaderFragmentDesc(KDuplicatedDesc).Violation
		== EShaderProgramAssemblyViolation::DuplicatedPart,
	"a fragment that spliced the same text twice is refused by identity, exactly like a program");

// The Complete form is untouched: its own rules are still reported by the same checker.
inline constexpr std::array<FShaderProgramPart, 2> KCompleteParts = { {
	PreamblePart(KFragmentVersion),
	SourcePart(KFragmentBodyA),
} };
inline constexpr FShaderProgramDesc KCompleteDesc = {
	"SelfTest.Complete",
	EShaderStageType::Compute,
	KCompleteParts,
};
static_assert(CheckShaderProgramDesc(KCompleteDesc).IsLegal()
		&& CheckShaderFragmentDesc(KCompleteDesc).Violation
			== EShaderProgramAssemblyViolation::VersionInFragment,
	"the two forms are mutually exclusive by construction: a complete desc is legal for one checker and a "
	"named violation for the other, in both directions");

} // namespace ShaderFragmentContractProof

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6b) The BUILD-time proof of the `Defines` contract (a self-test of this header, not an API)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `Desc.Defines` is the ONE part of the desc a VARIANT RESOLVER fills in, so its defects are the ones a
// resolver can produce mechanically: an entry with no name, or two entries that claim the same macro. Both
// are named here, at BUILD time, for the same reason as the rules above — a desc that would emit
// `#define  <value>` or re-define a macro should break the build of every consumer, not one permutation at
// one frame. The emission itself (the position and the exact bytes) is proven by `Samples/Sandbox`, because
// it produces a `std::string` and is therefore not a `constexpr` fact.
//
// Nothing outside this block names it.
namespace ShaderDefinesContractProof
{

/// @brief One preamble, one body, and the three define lists the contract distinguishes.
inline constexpr std::string_view KDefinesPreamble = "#version 450\nlayout(local_size_x = 64) in;\n";
inline constexpr std::string_view KDefinesBody = "void main() {}\n";

inline constexpr std::array<FShaderProgramPart, 2> KDefinesParts = { {
	PreamblePart(KDefinesPreamble),
	SourcePart(KDefinesBody),
} };

/// @brief LEGAL: one define with a value and one bare define — the two shapes the assembler emits.
inline constexpr FShaderDefine KLegalDefines[] = { { "GD_HAS_VALUE", "1" }, { "GD_BARE", "" } };
inline constexpr FShaderProgramDesc KLegalDefinesDesc = {
	"SelfTest.Defines",
	EShaderStageType::Compute,
	KDefinesParts,
	KLegalDefines,
};
static_assert(CheckShaderProgramDesc(KLegalDefinesDesc).IsLegal(),
	"a non-empty `Defines` is legal data for the Complete form: the assembler emits it after `#version`, and "
	"an entry with an empty `Value` is the bare `#define <Name>` spelling");

// An entry with no name: the line would be `#define  <value>`, which no shader could reference.
inline constexpr FShaderDefine KEmptyNameDefines[] = { { "GD_FIRST", "1" }, { "", "2" } };
inline constexpr FShaderProgramDesc KEmptyNameDesc = {
	"SelfTest.DefinesEmptyName",
	EShaderStageType::Compute,
	KDefinesParts,
	KEmptyNameDefines,
};
static_assert(CheckShaderProgramDesc(KEmptyNameDesc).Violation
		== EShaderProgramAssemblyViolation::EmptyDefineName
	&& CheckShaderProgramDesc(KEmptyNameDesc).Offender == 1u,
	"a define with an EMPTY `Name` is refused as EmptyDefineName, and `Offender` is its index in `Defines` "
	"(not a part index)");

// Two entries claiming the same macro: the second would re-`#define` the first.
inline constexpr FShaderDefine KDuplicateDefines[] = { { "GD_SAME", "1" }, { "GD_OTHER", "3" },
	{ "GD_SAME", "2" } };
inline constexpr FShaderProgramDesc KDuplicateDesc = {
	"SelfTest.DefinesDuplicate",
	EShaderStageType::Compute,
	KDefinesParts,
	KDuplicateDefines,
};
static_assert(CheckShaderProgramDesc(KDuplicateDesc).Violation
		== EShaderProgramAssemblyViolation::DuplicateDefineName
	&& CheckShaderProgramDesc(KDuplicateDesc).Offender == 2u
	&& CheckShaderProgramDesc(KDuplicateDesc).Peer == 0u,
	"two defines with the SAME `Name` are refused as DuplicateDefineName, `Offender` naming the later entry "
	"and `Peer` the earlier one it would re-define");

// The FRAGMENT form refuses the field outright: it has no `#version` line to emit it after. The parts here
// are a genuine fragment (one `SourceText`, no `Preamble`, no directive), so the `Defines` rule is the one
// that fires and not the version rule.
inline constexpr std::array<FShaderProgramPart, 1> KFragmentOnlyParts = { {
	SourcePart(KDefinesBody),
} };
inline constexpr FShaderProgramDesc KFragmentDefinesDesc = {
	"SelfTest.FragmentDefines",
	EShaderStageType::Compute,
	KFragmentOnlyParts,
	KLegalDefines,
};
static_assert(CheckShaderFragmentDesc(KFragmentDefinesDesc).Violation
		== EShaderProgramAssemblyViolation::DefinesInFragment,
	"a non-empty `Defines` is refused by the FRAGMENT form as DefinesInFragment: a fragment owns no "
	"`#version`, so the COMPLETE program that consumes it is what emits the macros");
static_assert(CheckShaderProgramDesc(KFragmentDefinesDesc).Violation
		== EShaderProgramAssemblyViolation::MissingPreamble,
	"... and the same desc is refused by the Complete form for the other reason (no `Preamble`), i.e. "
	"`Defines` alone is never what decides a desc's form");

} // namespace ShaderDefinesContractProof

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The SHARED construction primitives — the ONE copy every plugin composes its descs with
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHY THEY LIVE HERE, AND NOT IN A PLUGIN: a `.glsl` still leaves a `//@MAHO_UBO_BLOCK@` line where a
// generated declaration belongs, and a desc cannot express that as a marker (a `BlockDeclaration` IS the
// declaration). Every migration therefore needs the same two conversions -- "turn this marker-carrying
// literal plus these generated blocks into typed parts" (once at compile time for an embedded literal,
// once at run time for a dynamic `Body`) and "concatenate these part tables" -- and a per-plugin copy of
// those is how the previous rounds produced three differently-broken variants of one idea. They are here,
// once. The `constexpr` half makes a plugin's desc a BUILD-time fact (its part order cannot drift from
// the `.glsl` it was derived from without failing a `static_assert`); the run-time half is the same code
// path, so a dynamic `Body` cannot take a different route to the same assembler.
//
// None of this re-introduces text PARSING into the assembler: the marker scan happens ONCE, at
// desc-CONSTRUCTION time, and its output is the ordered part list the assembler traverses. The assembler
// itself still has no `find`, no `replace` and no count.
//
// They are also the reason `BindingMacro` exists: a stage whose `.glsl` names its own slot macro
// (`Foliage`'s `FOLIAGE_ARGS_BINDING`) is described by `BlockPartWithMacro` and needs no plugin-local
// `Source.replace` at all.

/// @brief The marker line an embedded `.glsl` leaves where a generated block declaration belongs.
///
/// The SAME token the pre-F2 splice searched for, so a `.glsl` needs no edit to be consumed by the
/// primitives below -- and `static_assert`-able, so a literal that lost a marker (or gained one) fails a
/// build instead of splicing a declaration into an ambiguous position.
inline constexpr std::string_view KShaderBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief How many `KShaderBlockMarker` lines `Literal` carries (the count a desc must account for).
[[nodiscard]] constexpr std::size_t CountShaderBlockMarkers(std::string_view Literal) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Literal.find(KShaderBlockMarker); At != std::string_view::npos;
		At = Literal.find(KShaderBlockMarker, At + KShaderBlockMarker.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief One `Preamble` part, as a table — the first element of every Complete desc.
[[nodiscard]] constexpr std::array<FShaderProgramPart, 1u> MakePreambleParts(
	std::string_view Preamble) noexcept
{
	return std::array<FShaderProgramPart, 1u>{ { PreamblePart(Preamble) } };
}

/// @brief One `SourceText` part, as a table — a body, a shared math library, a snippet.
[[nodiscard]] constexpr std::array<FShaderProgramPart, 1u> MakeSourceParts(std::string_view Text) noexcept
{
	return std::array<FShaderProgramPart, 1u>{ { SourcePart(Text) } };
}

/// @brief One `BlockDeclaration` part, as a table — the block keeps the macro/binding it was built with.
[[nodiscard]] constexpr std::array<FShaderProgramPart, 1u> MakeBlockParts(FShaderProgramPart Block) noexcept
{
	return std::array<FShaderProgramPart, 1u>{ { Block } };
}

namespace Detail
{

/// @brief Copies ONE part table into `Out` at `Cursor`, then advances it (the fold's unit operation).
template <std::size_t Count>
constexpr void CopyProgramPartTable(std::size_t& Cursor, FShaderProgramPart* Out,
	const std::array<FShaderProgramPart, Count>& Table) noexcept
{
	for (std::size_t Index = 0u; Index < Count; ++Index)
	{
		Out[Cursor + Index] = Table[Index];
	}
	Cursor += Count;
}

} // namespace Detail

/// @brief Concatenates any number of part tables, in argument order, into ONE table.
///
/// The size is the SUM of the inputs' sizes, so the result is a `static` table whenever the inputs are
/// `constexpr` ones — the plugin never has to count parts by hand (the arithmetic mistake the previous
/// rounds made: "Terrain miscounted the blocks").
template <std::size_t... Counts>
[[nodiscard]] constexpr std::array<FShaderProgramPart, (Counts + ... + 0u)> JoinProgramParts(
	const std::array<FShaderProgramPart, Counts>&... Tables) noexcept
{
	std::array<FShaderProgramPart, (Counts + ... + 0u)> Joined{};
	std::size_t Cursor = 0u;
	(Detail::CopyProgramPartTable(Cursor, Joined.data(), Tables), ...);
	return Joined;
}

/// @brief Splits a marker-carrying literal around its generated blocks: the COMPILE-time conversion.
///
/// PART ORDER (which IS the byte order):
///
///     [slice0][Blocks[0]][slice1][Blocks[1]] ... [sliceN][Blocks[N-1]][tail]
///
/// i.e. `2 * BlockCount + 1` parts, with each marker REPLACED by the block that belongs at its position —
/// exactly the `Source.replace(marker, block)` the pre-F2 helpers performed, expressed as data. The marker
/// text itself is consumed; the line ending that followed it stays in the next slice, which is why the
/// assembled bytes are identical to the old in-place splice.
///
/// @param Literal               the `.glsl` literal (or any text) carrying one marker per block.
/// @param Blocks                the generated declarations, IN MARKER ORDER.
/// @param bFirstSliceIsPreamble when `true`, `slice0` is a `Preamble` part instead of a `SourceText`.
///                              That is the one-step conversion for a COMPLETE single-file `.glsl` that
///                              starts with `#version 450\n` (the form `GpuSkinning` / `VFX` /
///                              `StreamingCore` / `VoxelSDF` / `VirtualTexture` ship), and for
///                              `BlockCount == 0` it makes the WHOLE literal the `Preamble` — the
///                              degenerate single-part program.
///
/// With `BlockCount == 0` this returns `{ bFirstSliceIsPreamble ? PreamblePart(Literal) : SourcePart(Literal) }`.
///
/// EMPTY slices are kept rather than dropped: an empty `Text` has no identity, so
/// `CheckShaderProgramPartIdentity` skips it (two adjacent empty slices cannot be reported as
/// `DuplicatedPart`), and keeping them makes the returned table's indexes a pure function of the marker
/// count instead of a function of the text's content.
///
/// THE CALLER MUST ACCOUNT FOR THE MARKERS: `BlockCount` is deduced from `Blocks`, so a literal whose marker
/// count disagrees still compiles, and the surplus marker would survive inside a slice as a GLSL COMMENT —
/// i.e. silently, because a comment is legal. Every desc therefore pins the fact at build time, one line
/// next to the literal:
///
///     static_assert(Maho::CountShaderBlockMarkers(KFooGlsl) == KFooBlocks.size());
///
/// which is what turns "the `.glsl` lost (or gained) a marker" into a build failure instead of a block
/// declaration at an ambiguous position. The run-time twin below DOES check the same fact, fatally, because a
/// dynamic `Body` has no build time to be checked at.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 2u * BlockCount + 1u> MakeMarkedProgramParts(
	std::string_view Literal, const std::array<FShaderProgramPart, BlockCount>& Blocks,
	bool bFirstSliceIsPreamble = false) noexcept
{
	std::array<FShaderProgramPart, 2u * BlockCount + 1u> Parts{};
	std::size_t Cursor = 0u;
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		const std::size_t Found = Literal.find(KShaderBlockMarker, Cursor);
		const std::size_t Stop  = (Found == std::string_view::npos) ? Literal.size() : Found;
		const std::string_view Slice = Literal.substr(Cursor, Stop - Cursor);
		Parts[2u * Index] = (Index == 0u && bFirstSliceIsPreamble) ? PreamblePart(Slice) : SourcePart(Slice);
		Parts[2u * Index + 1u] = Blocks[Index];
		Cursor = (Found == std::string_view::npos) ? Literal.size() : Found + KShaderBlockMarker.size();
	}

	const std::string_view Tail = Literal.substr(Cursor);
	Parts[2u * BlockCount] =
		(BlockCount == 0u && bFirstSliceIsPreamble) ? PreamblePart(Tail) : SourcePart(Tail);
	return Parts;
}

/// @brief The RUN-time equivalent of `MakeMarkedProgramParts`: appends the slices and blocks to `Out`.
///
/// The assembler entry points take a `std::span` of parts, so a PUBLIC builder whose `Body` arrives at run
/// time (`BuildTerrainGlsl` / `BuildWaterGlsl` / `BuildFoliageGlsl` / `BuildVolumetricCloudGlsl`) cannot
/// use the `constexpr` form: it builds the list here (typically after its own `Preamble` part) and hands
/// it to `AssembleShaderProgram` / `AssembleShaderFragment` — the ONE place that decides the bytes. That
/// is the point: the dynamic path must not grow a second `Source.replace`.
///
/// The marker count is CHECKED to be exactly `Blocks.size()` before anything is appended, which is the
/// same defense the old splice had: a missing marker means the `.glsl` lost the position of a declaration,
/// an extra one means the position is ambiguous. In a checked build the mismatch is FATAL; in a build
/// without checks nothing is appended, so the stage fails to compile loudly instead of compiling with a
/// declaration at the wrong place.
///
/// The appended `string_view`s ALIAS `Literal`: the caller keeps it alive for as long as the parts are used
/// (the same lifetime rule every other part has, and the reason a complete desc is usually `constexpr`).
///
/// @param Out                   the list to append to; existing parts are untouched and keep their order.
/// @param Literal               the text carrying one `KShaderBlockMarker` per block.
/// @param Blocks                the generated declarations, IN MARKER ORDER.
/// @param bFirstSliceIsPreamble `true` makes the FIRST appended slice a `Preamble` (see above).
inline void AppendMarkedProgramParts(std::vector<FShaderProgramPart>& Out, std::string_view Literal,
	std::span<const FShaderProgramPart> Blocks, bool bFirstSliceIsPreamble = false)
{
	const std::size_t MarkerCount = CountShaderBlockMarkers(Literal);
	MAHO_CHECKF(MarkerCount == Blocks.size(),
		"a marked program literal carries %zu '%.*s' marker(s) but %zu block part(s) were supplied -- one "
		"marker per generated declaration, in order (Render/ShaderProgramDesc.h)",
		MarkerCount, static_cast<int>(KShaderBlockMarker.size()), KShaderBlockMarker.data(), Blocks.size());
	if (MarkerCount != Blocks.size())
	{
		// Unreachable in a checked build (the check above is fatal). Deliberately TOTAL: a mismatched marker
		// list would splice declarations at ambiguous positions, so the caller gets the parts it already
		// had and its program then fails to compile, loudly.
		return;
	}

	Out.reserve(Out.size() + 2u * Blocks.size() + 1u);
	std::size_t Cursor = 0u;
	for (std::size_t Index = 0u; Index < Blocks.size(); ++Index)
	{
		const std::size_t Found = Literal.find(KShaderBlockMarker, Cursor);
		const std::size_t Stop  = (Found == std::string_view::npos) ? Literal.size() : Found;
		const std::string_view Slice = Literal.substr(Cursor, Stop - Cursor);
		Out.push_back((Index == 0u && bFirstSliceIsPreamble) ? PreamblePart(Slice) : SourcePart(Slice));
		Out.push_back(Blocks[Index]);
		Cursor = (Found == std::string_view::npos) ? Literal.size() : Found + KShaderBlockMarker.size();
	}
	// The degenerate case mirrors `MakeMarkedProgramParts` EXACTLY: with no blocks the tail IS the first
	// slice, so `bFirstSliceIsPreamble` must make it a `Preamble` here too. Without this the two entry points
	// would disagree on the one desc that has a single part -- the shape a single-file `.glsl` uses.
	const std::string_view Tail = Literal.substr(Cursor);
	Out.push_back((Blocks.empty() && bFirstSliceIsPreamble) ? PreamblePart(Tail) : SourcePart(Tail));
}

// ── The BUILD-time proof of the primitives (a self-test of this header, not an API) ─────────────────
//
// Same reasoning as section 6: these are `constexpr`, so a marker that is not where the desc says it is
// breaks the build of every consumer instead of producing a program whose block declaration landed in the
// middle of a function. Nothing outside this block names it.
namespace ShaderProgramPartsContractProof
{

/// @brief A marker-free literal and a one-block literal (a prologue with its `#version`, then a block).
inline constexpr std::string_view KPlainLiteral = "const uint SELF_TEST = 1u;\n";
inline constexpr std::string_view KMarkedLiteral =
	"#version 450\nlayout(local_size_x = 64) in;\n//@MAHO_UBO_BLOCK@\nvoid main() {}\n";
inline constexpr std::string_view KProofBlockGlsl =
	"layout(set = 0, binding = GD_UBO_BINDING) uniform SelfTestBlock { vec4 Value; } uSelfTest;\n";

inline constexpr std::array<FShaderProgramPart, 0u> KNoBlocks = {};
inline constexpr std::array<FShaderProgramPart, 1u> KOneBlock = { { BlockPart(KProofBlockGlsl, "0") } };

static_assert(CountShaderBlockMarkers(KPlainLiteral) == 0u
		&& CountShaderBlockMarkers(KMarkedLiteral) == 1u,
	"the marker counter sees exactly the marker lines an embedded `.glsl` carries");

// 0 blocks: the degenerate single-part table, in both flavours.
inline constexpr auto KPlainParts = MakeMarkedProgramParts(KPlainLiteral, KNoBlocks);
static_assert(KPlainParts.size() == 1u && KPlainParts[0].Type == EShaderProgramPartType::SourceText
		&& KPlainParts[0].Text == KPlainLiteral,
	"a marker-free literal becomes ONE SourceText part carrying the whole literal");
inline constexpr auto KPlainPreambleParts = MakeMarkedProgramParts(KPlainLiteral, KNoBlocks, true);
static_assert(KPlainPreambleParts.size() == 1u
		&& KPlainPreambleParts[0].Type == EShaderProgramPartType::Preamble
		&& KPlainPreambleParts[0].Text == KPlainLiteral,
	"... and `bFirstSliceIsPreamble` makes that ONE part a Preamble (the single-file COMPLETE form)");

// 1 block: [slice0][block][tail], with the marker consumed and slice0 optionally a Preamble.
inline constexpr auto KOneBlockParts = MakeMarkedProgramParts(KMarkedLiteral, KOneBlock, true);
static_assert(KOneBlockParts.size() == 3u
		&& KOneBlockParts[0].Type == EShaderProgramPartType::Preamble
		&& KOneBlockParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KOneBlockParts[2].Type == EShaderProgramPartType::SourceText
		&& KOneBlockParts[0].Text == "#version 450\nlayout(local_size_x = 64) in;\n"
		&& KOneBlockParts[1].Text == KProofBlockGlsl && KOneBlockParts[1].Binding == "0"
		&& KOneBlockParts[2].Text == "\nvoid main() {}\n",
	"`MakeMarkedProgramParts` replaces each marker with its block, keeps the surrounding text byte for byte "
	"and can make the first slice the Preamble");

inline constexpr FShaderProgramDesc KOneBlockDesc = {
	"SelfTest.Step0OneBlock",
	EShaderStageType::Compute,
	KOneBlockParts,
};
static_assert(CheckShaderProgramDesc(KOneBlockDesc).IsLegal(),
	"a single-file `.glsl` + its generated blocks is a LEGAL Complete desc in one call: the prologue is the "
	"first slice, so `#version` is still first");

// `JoinProgramParts` sizes its result by the SUM of its inputs' sizes, at build time.
inline constexpr auto KJoinedParts =
	JoinProgramParts(MakePreambleParts("#version 450\n"), MakeBlockParts(BlockPart(KProofBlockGlsl, "0")),
		MakeSourceParts("void main() {}\n"));
static_assert(KJoinedParts.size() == 3u
		&& KJoinedParts[0].Type == EShaderProgramPartType::Preamble
		&& KJoinedParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KJoinedParts[2].Type == EShaderProgramPartType::SourceText,
	"`JoinProgramParts` concatenates the tables in argument order and the result's size is their sum");

} // namespace ShaderProgramPartsContractProof

} // namespace Maho
