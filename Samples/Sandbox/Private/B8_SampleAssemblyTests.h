/// @file
/// @brief ACCEPTANCE SUITE **B8** for F2 on `Samples/Sandbox`'s OWN shader assembly -- the two compute
///        kernels `Samples/Sandbox/Private/Shaders/ShaderBlocks.h` splices
///        (`docs/MAHO_RENDERING_FOUNDATION_F2_F7_MASTER_PLAN.md`, F2-B5).
///
/// ## What the migration did
///
/// `SandboxDetail::SpliceBlocks` used to be a TEXT SEARCH: one `Source.find("//@MAHO_UBO_BLOCK@")` per
/// generated declaration, an `append` of the block, and a `Spliced.push_back('\n')` of its own. The two
/// kernels are now `FShaderProgramDesc`s -- a `Preamble` owning the `#version` line, the generated
/// declarations as `BlockDeclaration` parts at their positions, and one `SourceText` per slice -- and the
/// production entry point is ONE `AssembleShaderProgram` / `AssembleShaderFragment` call:
///
///   | kernel | parts (`3 * blocks + 2`) | shape |
///   |---|---|---|
///   | `W2C3.AsyncCompute` (`1` declaration) | 5 | `[Preamble][slice][DATA][LF][tail]` |
///   | `W2C3.BcSample`     (`2` declarations) | 8 | `[Preamble][slice][RESULT][LF][slice][PARAMS][LF][tail]` |
///
/// The pre-F2 splice survives VERBATIM as `SandboxDetail::SpliceBlocksLegacy` (`DIAGNOSTIC-ONLY`) and is the
/// byte oracle every reconciliation below grades against -- never another desc.
///
/// ## The three properties this suite grades
///
///   A. **the shipped kernels** (A): `SpliceBlocks` vs the pre-F2 splice, byte by byte, with BOTH SHA-256
///      digests printed, the closed-form pre-F2 length, the exact number of line feeds after every
///      declaration (ONE pushed byte -- a second one is the classic splice regression), and the equality
///      `SpliceBlocks(...) == AssembleShaderProgram(K<...>ProgramDesc)`, i.e. the production entry point and
///      the `constexpr` desc are ONE table.
///   B. **the two forms** (B): a fixture whose byte 0 IS `#version 450` (the form every cleaned-up `.glsl`
///      will have) splices to the pre-F2 bytes with ZERO delta, and a fixture with NO directive splices as a
///      FRAGMENT with zero delta -- which is what isolates the ONE difference the shipped kernels do have
///      (see below) to the blank first line of those two `.glsl` files rather than to this rewrite.
///   C. **the traps** (C): the compile-time table and the run-time appender are one list item by item; the
///      pushed line feed must come from DISTINCT offsets of `SandboxDetail::KNewlineBank` (one shared `"\n"`
///      view is refused as `DuplicatedPart`, offender/peer asserted); and the form dispatch is CHECKED in
///      both directions (`VersionInFragment` / `MissingPreamble`), so a wrong entry point is a named FATAL
///      instead of a stage that compiles with a directive in the middle of it.
///
/// ## The ONE byte that changes, stated exactly
///
/// `KW2CAsyncComputeShaderGlsl.glsl` and `KW2CBcSampleShaderGlsl.glsl` open with an EMPTY FIRST LINE and put
/// `#version 450` on line 2 (that is how the files have always looked; this batch may not edit them). The
/// assembly contract requires the `Preamble`'s FIRST line to be the directive
/// (`PreambleVersionNotFirstLine`), so `SandboxDetail::SplitProgramPreamble` drops the whitespace in front
/// of it -- ONE line feed per kernel. Everything after it is preserved byte for byte, which A proves as
/// `Assembled == Legacy.substr(1)` (lengths differing by exactly that byte, digests reconciled), and B proves
/// is caused by the `.glsl` and NOT by the rewrite: with the directive at byte 0 the delta is ZERO. Dropping
/// whitespace in front of `#version` is GLSL-neutral (`#version` may legally be preceded by whitespace), so
/// the program glslang receives is the same program.
///
/// Contract of this header (identical to every other `B*Tests.h`): `Main.cpp` includes it AFTER
/// `Expect(bool, const char*)` is declared and calls `RunB8SampleAssemblyTests()` once. PURE CPU: no device,
/// no plugin, no window, no file. It edits nothing else -- no `Main.cpp`, no `.glsl`, no `.block`.
#pragma once

// The assembly contract itself (`Render.Interfaces` is linked by `MahoSandbox`).
#include <Render/ShaderProgramDesc.h>

// `MAHO_CHECKF`, which the retained pre-F2 oracle reports a marker mismatch through.
#include <Core/Base/Fatal.h>

// The engine's FIPS 180-4 SHA-256 (`Material.Interfaces` is an include path): the digest is never the only
// evidence -- the full bytes are compared as well -- but it makes a drift readable in the log.
#include <Material/MaterialShaderABI.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The two SHIPPED kernels (their `.glsl.h` literals), their splice lists, the retained pre-F2 splice and the
// two `constexpr FShaderProgramDesc`s that pin them all live in `Wave2C_RhiUpgradeTests.h` -- that is the file
// that `#include`s the embedded literals, so including it here is what makes this suite grade the shipped
// bytes instead of a fixture that merely looks like them (`#pragma once` makes it free when `Main.cpp` has
// already included it).
#include "Wave2C_RhiUpgradeTests.h"

namespace MahoSandboxB8Samples
{

// The assembly contract's own names (`Render/ShaderProgramDesc.h`). `using`-declarations, not
// `using namespace`: this header is included into `Main.cpp`'s translation unit and imports nothing into it.
using Maho::AssembleShaderFragment;
using Maho::AssembleShaderProgram;
using Maho::CheckShaderFragmentDesc;
using Maho::CheckShaderProgramDesc;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramAssemblyViolation;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FShaderProgramAssemblyCheck;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::KShaderBlockMarker;
using Maho::KShaderProgramVersionDirective;
using Maho::SourcePart;

// The two SHIPPED literals are declared inside `namespace MahoSandboxWave2C` (the generated `.glsl.h` files
// are included there, next to that kernel's own marker assertions), so they are imported by name rather than
// reached through a `using namespace` that would drag the whole RHI suite into this one.
using MahoSandboxWave2C::KW2CAsyncComputeShaderGlsl;
using MahoSandboxWave2C::KW2CBcSampleShaderGlsl;

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// The fixtures: the two FORMS, reproduced exactly, so the shipped kernels' one-byte delta is attributable
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

namespace Fixture
{

/// @brief A COMPLETE kernel whose BYTE 0 is `#version 450` -- the form the shipped `.glsl` files will have
///        once their leading blank line is gone.
///
/// It separates the two possible causes of a byte difference: the shape this batch introduced
/// (`[Preamble][slice][BLOCK][LF][tail]`) and the empty first line those two `.glsl` files keep. With the
/// directive at byte 0 the spliced text must equal the pre-F2 text with NO delta at all.
inline constexpr std::string_view KVersionFirstGlsl =
	"#version 450\n"
	"layout(local_size_x = 1) in;\n"
	"//@MAHO_UBO_BLOCK@\n"
	"\n"
	"void main() {}\n";

/// @brief One generated declaration, shaped like the sample's `.block` output (slot spelled LITERALLY).
inline constexpr std::array<std::string_view, 1> KVersionFirstBlocks = { {
	"layout(std430, set = 0, binding = 12) buffer FixtureData\n{\n  uint Values[];\n} Out;\n",
} };

/// @brief A FRAGMENT kernel: NO `#version` anywhere, and TWO markers on ADJACENT lines.
///
/// That is the other form the assembler accepts -- text a pass splices after its OWN prologue -- and it is
/// the case that proves `SpliceBlocks` picks the entry point from the TEXT: the fragment entry point refuses
/// a directive, the complete one refuses a missing `Preamble`, so a wrong dispatch cannot be silent.
inline constexpr std::string_view KFragmentGlsl =
	"\n"
	"// a body the consuming pass prepends to its own prologue\n"
	"layout(local_size_x = 64) in;\n"
	"//@MAHO_UBO_BLOCK@\n"
	"//@MAHO_UBO_BLOCK@\n"
	"\n"
	"void main() {}\n";

/// @brief The fragment's two generated declarations: one storage block, then one push constant.
inline constexpr std::array<std::string_view, 2> KFragmentBlocks = { {
	"layout(std430, set = 0, binding = 12) buffer FixtureFirst\n{\n  uint Values[];\n} Out;\n",
	"layout(push_constant, std430) uniform FixtureSecond\n{\n  vec4 UvA;\n  vec4 UvB;\n} P;\n",
} };

} // namespace Fixture

namespace Detail
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// The helpers (unqualified, inside `Detail`: the test bodies below name them fully qualified)
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many times `Needle` occurs in `Haystack` (an empty needle counts zero times).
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

/// @brief SHA-256 (FIPS 180-4) of `Text`, through the engine's own content hasher.
[[nodiscard]] inline FMaterialHash128 DigestOf(std::string_view Text)
{
	FMaterialHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize128();
}

/// @brief The PRE-F2 byte count: the literal minus one marker per declaration, plus every declaration and the
///        ONE line feed the old splice pushed after it.
///
/// The closed form matters: reconciling against it means the assembled LENGTH is understood, not just
/// observed equal to another string's.
[[nodiscard]] inline std::size_t LegacySplicedBytes(std::string_view Literal,
	std::span<const std::string_view> Blocks)
{
	std::size_t Total = Literal.size() - Blocks.size() * KShaderBlockMarker.size();
	for (const std::string_view Block : Blocks)
	{
		Total += Block.size() + 1u;
	}
	return Total;
}

/// @brief The number of bytes in front of the `#version` directive (`0` for a literal without one).
///
/// This is EXACTLY what `SandboxDetail::SplitProgramPreamble` drops, so the reconciliation can state "the
/// assembled text is the pre-F2 text minus these bytes" instead of hard-coding a 1.
[[nodiscard]] inline std::size_t BytesBeforeVersion(std::string_view Literal)
{
	const std::size_t At = Literal.find(KShaderProgramVersionDirective);
	return (At == std::string_view::npos) ? 0u : At;
}

/// @brief `true` when everything in front of the directive is whitespace (i.e. the split drops only space).
[[nodiscard]] inline bool OnlyWhitespaceBeforeVersion(std::string_view Literal)
{
	const std::size_t At = Literal.find(KShaderProgramVersionDirective);
	if (At == std::string_view::npos)
	{
		return false;
	}
	for (std::size_t Index = 0u; Index < At; ++Index)
	{
		if (!Maho::SandboxDetail::IsGlslWhitespace(Literal[Index]))
		{
			return false;
		}
	}
	return true;
}

/// @brief The text after `Literal`'s LAST marker (the whole literal when it has none).
[[nodiscard]] inline std::string_view TailAfterLastMarker(std::string_view Literal)
{
	const std::size_t At = Literal.rfind(KShaderBlockMarker);
	if (At == std::string_view::npos)
	{
		return Literal;
	}
	return Literal.substr(At + KShaderBlockMarker.size());
}

/// @brief A desc over a RUN-time part list (the assembler takes a `std::span` of parts, so this is enough).
[[nodiscard]] inline FShaderProgramDesc MakeDesc(std::string_view Id, EShaderStageType Stage,
	const std::vector<FShaderProgramPart>& Parts)
{
	return FShaderProgramDesc{ Id, Stage, Parts };
}

/// @brief The facts EVERY assembled kernel must satisfy, whatever produced it.
///
///   1. the digest is FED (a reconciliation of two empty strings would also "agree") and the source non-empty;
///   2. the pre-F2 length is the CLOSED FORM of the literal, its markers and its declarations;
///   3. the assembled length is the pre-F2 length minus the bytes in front of `#version` (0 for a directive at
///      byte 0 and for a fragment -- the whole reason a well-formed literal has no delta);
///   4. HARD: the assembled bytes ARE the pre-F2 bytes from that offset on, and their SHA-256 agrees while
///      the pre-F2 digest (printed) is different exactly when a byte was dropped;
///   5. ZERO leftover `//@MAHO_UBO_BLOCK@` markers;
///   6. exactly ONE `#version` for a COMPLETE kernel, ZERO for a fragment, and the directive at byte 0 in the
///      first case;
///   7. ZERO `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING` lines: every `.block` of this sample bakes its
///      slot into the generated declaration, so a BOUND block part would be a byte-level regression;
///   8. the text after the LAST marker appears ONCE, at the END (the tail was appended exactly once).
inline void ExpectKernelReconciliation(std::string_view Label, std::string_view Literal,
	std::span<const std::string_view> Blocks, std::string_view Assembled, std::string_view Legacy,
	std::size_t ExpectedVersionDirectives)
{
	const std::size_t Dropped = BytesBeforeVersion(Literal);
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);

	std::printf(
		"[B8] %.*s: F2 source %s (%zu B) / pre-F2 source %s (%zu B) with %zu byte(s) in front of `#version`\n",
		static_cast<int>(Label.size()), Label.data(), AssembledDigest.ToHexString().c_str(),
		Assembled.size(), LegacyDigest.ToHexString().c_str(), Legacy.size(), Dropped);

	Expect(AssembledDigest.IsValid(),
		(std::string(Label) + ": the digest of the assembled source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(), (std::string(Label) + ": the assembled source is not empty").c_str());

	Expect(Legacy.size() == LegacySplicedBytes(Literal, Blocks),
		(std::string(Label) + ": the pre-F2 length is the closed form -- literal minus markers, plus every "
			"declaration, plus ONE pushed line feed each").c_str());
	Expect(Legacy.size() == Assembled.size() + Dropped,
		(std::string(Label) + ": the assembled source is the pre-F2 source minus the bytes in front of "
			"`#version` and nothing else").c_str());

	const std::string_view LegacyNormalized = Legacy.substr(Dropped);
	Expect(Assembled == LegacyNormalized,
		(std::string(Label) + ": HARD: every byte from `#version` on is the pre-F2 byte").c_str());
	Expect(DigestOf(LegacyNormalized) == AssembledDigest,
		(std::string(Label) + ": HARD: ... and the two SHA-256 digests agree from that offset on").c_str());
	Expect(Dropped == 0u || OnlyWhitespaceBeforeVersion(Literal),
		(std::string(Label) + ": the only bytes that may be dropped are whitespace BEFORE `#version` -- never "
			"program text").c_str());

	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Label) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountVersionDirectives(Assembled) == ExpectedVersionDirectives,
		(std::string(Label) + ": the `#version` count is EXACT -- one for a complete kernel, zero for a "
			"fragment").c_str());
	Expect(Assembled.starts_with(KShaderProgramVersionDirective) == (ExpectedVersionDirectives == 1u),
		(std::string(Label) + ": a complete kernel puts the directive at byte 0, a fragment has none").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		(std::string(Label) + ": no `GD_UBO_BINDING` pair -- a bound block part would change the bytes")
			.c_str());

	const std::string_view Tail = TailAfterLastMarker(Literal);
	Expect(!Tail.empty() && Assembled.ends_with(Tail),
		(std::string(Label) + ": the kernel's last section is at the END of the source").c_str());
	Expect(CountOccurrencesOf(Assembled, Tail) == 1u,
		(std::string(Label) + ": ... and it occurs exactly ONCE (the tail was appended exactly once)")
			.c_str());
}

/// @brief The declarations of `Assembled`, each spliced into `Kernel`, must be followed by EXACTLY four line
///        feeds: the generated text's own, the ONE the pre-F2 splice pushed, and the two the `.glsl` keeps
///        after its marker line. A FIFTH is the regression this batch exists to prevent.
///
/// @param Label    the assertion label prefix.
/// @param Kernel   the assembled kernel source.
/// @param BlockGlsl one generated declaration that occurs in `Kernel` exactly once.
inline void ExpectPushedLineFeed(std::string_view Label, std::string_view Kernel,
	std::string_view BlockGlsl)
{
	const std::string Declared(BlockGlsl);
	Expect(CountOccurrencesOf(Kernel, BlockGlsl) == 1u,
		(std::string(Label) + ": the generated declaration lands in the kernel exactly ONCE").c_str());
	Expect(Kernel.find(Declared + "\n\n\n") != std::string_view::npos,
		(std::string(Label) + ": the declaration is followed by the pushed line feed plus the two the `.glsl` "
			"keeps after its marker line").c_str());
	Expect(Kernel.find(Declared + "\n\n\n\n") == std::string_view::npos,
		(std::string(Label) + ": ... and NOT by a fifth: exactly ONE pushed byte per declaration, never one "
			"per marker line").c_str());
}

} // namespace Detail

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The two SHIPPED kernels, reconciled byte for byte against the retained pre-F2 splice
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A1..A10: the async-compute (1 declaration) and BCn sampling (2 declarations) kernels.
inline void TestB8ShippedKernels()
{
	// A1/A2: the async-compute kernel. Its ONE declaration is spliced where its marker stands, the `#version`
	// line becomes the `Preamble`, and the one line feed the old splice pushed is its own part.
	const std::string AsyncAssembled = Maho::SandboxDetail::SpliceBlocks(
		KW2CAsyncComputeShaderGlsl, Maho::SandboxDetail::KAsyncComputeSplice);
	const std::string AsyncLegacy = Maho::SandboxDetail::SpliceBlocksLegacy(
		KW2CAsyncComputeShaderGlsl, Maho::SandboxDetail::KAsyncComputeSplice);
	Detail::ExpectKernelReconciliation("B8.A1 W2C3.AsyncCompute", KW2CAsyncComputeShaderGlsl,
		Maho::SandboxDetail::KAsyncComputeSplice, AsyncAssembled, AsyncLegacy, 1u);

	// A2: the production entry point IS the desc -- one part table, one assembler, nothing hand-appended.
	Expect(AsyncAssembled == AssembleShaderProgram(MahoSandboxWave2C::KAsyncComputeProgramDesc),
		"B8.A2: `SpliceBlocks` assembles exactly the bytes of `KAsyncComputeProgramDesc` -- the run-time "
		"entry point and the `constexpr` desc are one table, not two opinions");
	Detail::ExpectPushedLineFeed("B8.A3 W2C3.AsyncCompute declaration",
		AsyncAssembled, Maho::SandboxDetail::KW2CDataBlockGlsl);

	// A4/A5: the BCn sampling kernel: TWO declarations on either side of one line feed of source, the storage
	// block first and the push constant second (file order).
	const std::string SampleAssembled = Maho::SandboxDetail::SpliceBlocks(
		KW2CBcSampleShaderGlsl, Maho::SandboxDetail::KBcSampleSplice);
	const std::string SampleLegacy = Maho::SandboxDetail::SpliceBlocksLegacy(
		KW2CBcSampleShaderGlsl, Maho::SandboxDetail::KBcSampleSplice);
	Detail::ExpectKernelReconciliation("B8.A4 W2C3.BcSample", KW2CBcSampleShaderGlsl,
		Maho::SandboxDetail::KBcSampleSplice, SampleAssembled, SampleLegacy, 1u);
	Expect(SampleAssembled == AssembleShaderProgram(MahoSandboxWave2C::KBcSampleProgramDesc),
		"B8.A5: `SpliceBlocks` assembles exactly the bytes of `KBcSampleProgramDesc`");

	// A6: each of the two declarations is pushed exactly one line feed, in its own position.
	Detail::ExpectPushedLineFeed("B8.A6 W2C3.BcSample result declaration", SampleAssembled,
		Maho::SandboxDetail::KW2CResultBlockGlsl);
	Detail::ExpectPushedLineFeed("B8.A7 W2C3.BcSample params declaration", SampleAssembled,
		Maho::SandboxDetail::KW2CParamsBlockGlsl);

	// A8: the push constant really is one, and it carries no slot: the `.block` says `push_constant` and the
	// generated text spells no `binding = <N>`, which is why the desc leaves `Binding` EMPTY for it.
	const std::string_view ParamsBlock(Maho::SandboxDetail::KW2CParamsBlockGlsl);
	Expect(ParamsBlock.find("push_constant") != std::string_view::npos
			&& ParamsBlock.find("binding =") == std::string_view::npos,
		"B8.A8: the `Params` declaration is a PUSH CONSTANT -- no `binding = <N>` slot, so no "
		"`GD_UBO_BINDING` token is emitted for it");

	// A9: the two declarations are ordered exactly as their markers are (result, then params) -- a swap would
	// still compile and would still pass every count, so the ORDER is what gets asserted.
	const std::size_t ResultAt = SampleAssembled.find(Maho::SandboxDetail::KW2CResultBlockGlsl);
	const std::size_t ParamsAt = SampleAssembled.find(Maho::SandboxDetail::KW2CParamsBlockGlsl);
	Expect(ResultAt != std::string::npos && ParamsAt != std::string::npos && ResultAt < ParamsAt,
		"B8.A9: the `Result` declaration precedes the `Params` one -- the marker order IS the file order");

	// A10: the two kernels are DIFFERENT sources (a shared desc would be a regression, not a shortcut).
	Expect(AsyncAssembled != SampleAssembled,
		"B8.A10: the async-compute and BCn sampling kernels are different sources");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The two FORMS: a directive at byte 0 and a fragment -- both with ZERO delta
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief B1..B6: the form is a property of the TEXT, and only the shipped `.glsl`'s blank first line moves.
inline void TestB8FixtureForms()
{
	// B1/B2: a COMPLETE kernel whose byte 0 IS `#version 450`: the assembled text is the pre-F2 text, byte for
	// byte, with NO delta. This is what attributes the shipped kernels' one dropped line feed to their blank
	// first line rather than to the rewrite.
	const std::string VersionFirstAssembled = Maho::SandboxDetail::SpliceBlocks(
		Fixture::KVersionFirstGlsl, Fixture::KVersionFirstBlocks);
	const std::string VersionFirstLegacy = Maho::SandboxDetail::SpliceBlocksLegacy(
		Fixture::KVersionFirstGlsl, Fixture::KVersionFirstBlocks);
	Detail::ExpectKernelReconciliation("B8.B1 directive at byte 0", Fixture::KVersionFirstGlsl,
		Fixture::KVersionFirstBlocks, VersionFirstAssembled, VersionFirstLegacy, 1u);
	Expect(VersionFirstAssembled == VersionFirstLegacy,
		"B8.B2: with `#version` at byte 0 the migration changes NOTHING -- the delta of the two shipped "
		"kernels is their blank first line, not this splice");

	// B3/B4: a FRAGMENT: no directive anywhere, two declarations on ADJACENT lines, and therefore zero bytes
	// in front of anything -- the fragment form is byte-identical to the pre-F2 splice as well.
	const std::string FragmentAssembled = Maho::SandboxDetail::SpliceBlocks(
		Fixture::KFragmentGlsl, Fixture::KFragmentBlocks);
	const std::string FragmentLegacy = Maho::SandboxDetail::SpliceBlocksLegacy(
		Fixture::KFragmentGlsl, Fixture::KFragmentBlocks);
	Detail::ExpectKernelReconciliation("B8.B3 fragment (no `#version`)", Fixture::KFragmentGlsl,
		Fixture::KFragmentBlocks, FragmentAssembled, FragmentLegacy, 0u);
	Expect(FragmentAssembled == FragmentLegacy,
		"B8.B4: the FRAGMENT form is byte-identical to the pre-F2 splice -- zero delta");

	// B5: and the fragment part list is LEGAL for the fragment entry point, which assembles the same bytes.
	// (`SpliceBlocks` chose that entry point from the text; this proves the choice was the right one.)
	const std::vector<FShaderProgramPart> FragmentParts =
		Maho::SandboxDetail::BuildSplicedProgramParts(Fixture::KFragmentGlsl, Fixture::KFragmentBlocks);
	const FShaderProgramDesc FragmentDesc =
		Detail::MakeDesc("B8.Fixture.Fragment", EShaderStageType::Compute, FragmentParts);
	Expect(CheckShaderFragmentDesc(FragmentDesc).IsLegal(),
		"B8.B5: the fragment part list is legal for `CheckShaderFragmentDesc`: no `Preamble`, no directive");
	Expect(AssembleShaderFragment(FragmentDesc) == FragmentAssembled,
		"B8.B6: ... and `AssembleShaderFragment` produces exactly the bytes `SpliceBlocks` returned");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The part-list algebra and the traps this migration had to survive
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief C1..C7: compile-time vs run-time part tables, the newline bank, and the checked form dispatch.
inline void TestB8PartListAlgebra()
{
	// C1/C2: the `constexpr` table of the BCn sampling kernel and the run-time one `SpliceBlocks` builds are
	// the SAME list, item by item -- the property a kernel whose body arrives at run time depends on.
	const std::vector<FShaderProgramPart> RunTimeParts = Maho::SandboxDetail::BuildSplicedProgramParts(
		KW2CBcSampleShaderGlsl, Maho::SandboxDetail::KBcSampleSplice);
	const auto& CompileTimeParts = MahoSandboxWave2C::KBcSampleProgramParts;
	Expect(RunTimeParts.size() == CompileTimeParts.size(),
		"B8.C1: the run-time appender and the `constexpr` table have the SAME part count");
	bool bSameItems = RunTimeParts.size() == CompileTimeParts.size();
	for (std::size_t Index = 0u; bSameItems && Index < RunTimeParts.size(); ++Index)
	{
		const FShaderProgramPart& RunTime     = RunTimeParts[Index];
		const FShaderProgramPart& CompileTime = CompileTimeParts[Index];
		bSameItems = RunTime.Type == CompileTime.Type && RunTime.Text == CompileTime.Text
			&& RunTime.Binding == CompileTime.Binding
			&& RunTime.BindingMacro == CompileTime.BindingMacro;
	}
	Expect(bSameItems,
		"B8.C2: ... and every part agrees in type, text and binding -- one part list, not two implementations");

	// C3: the part count is ARITHMETIC: one `Preamble`, then [slice][declaration][line feed] per marker, then
	// the tail.
	Expect(RunTimeParts.size() == 3u * Maho::SandboxDetail::KBcSampleSplice.size() + 2u,
		"B8.C3: the BCn sampling kernel is `3 * blocks + 2` parts -- a dropped slice or declaration shifts the "
		"table and fails here");

	// C4: the two pushed line feeds are DIFFERENT one-byte views of one bank. One shared constant would be the
	// same part twice, which `CheckShaderProgramDesc` refuses -- so this is the reason the bank exists.
	Expect(CompileTimeParts[3u].Type == EShaderProgramPartType::SourceText
			&& CompileTimeParts[6u].Type == EShaderProgramPartType::SourceText
			&& CompileTimeParts[3u].Text.size() == 1u && CompileTimeParts[6u].Text.size() == 1u
			&& CompileTimeParts[3u].Text.data() != CompileTimeParts[6u].Text.data(),
		"B8.C4: the two pushed line feeds are ONE byte each and live at DIFFERENT addresses -- `/OPT:ICF` "
		"cannot fold them into the shared `\"\\n\"` that would be refused as `DuplicatedPart`");

	// C5: THE trap, reproduced: share one `"\n"` view between the two declarations and the contract refuses
	// the desc -- `DuplicatedPart`, at the second terminator (offender 6), naming the first as its peer (3).
	std::vector<FShaderProgramPart> SharedParts(RunTimeParts.begin(), RunTimeParts.end());
	SharedParts[6u] = SourcePart(SharedParts[3u].Text);
	const FShaderProgramAssemblyCheck SharedCheck = CheckShaderProgramDesc(
		Detail::MakeDesc("B8.Fixture.SharedTerminator", EShaderStageType::Compute, SharedParts));
	Expect(SharedCheck.Violation == EShaderProgramAssemblyViolation::DuplicatedPart
			&& SharedCheck.Offender == 6u && SharedCheck.Peer == 3u,
		"B8.C5: a line feed SHARED between the two declarations is refused as DuplicatedPart (offender 6, "
		"peer 3) -- which is exactly why every terminator is its own offset of `KNewlineBank`");

	// C6/C7: the form dispatch is CHECKED in both directions, so choosing the wrong entry point is a named
	// FATAL rather than a stage that compiles with a directive in the middle of it.
	const std::vector<FShaderProgramPart> FragmentParts =
		Maho::SandboxDetail::BuildSplicedProgramParts(Fixture::KFragmentGlsl, Fixture::KFragmentBlocks);
	Expect(CheckShaderFragmentDesc(MahoSandboxWave2C::KBcSampleProgramDesc).Violation
			== EShaderProgramAssemblyViolation::VersionInFragment,
		"B8.C6: the COMPLETE kernel desc handed to the FRAGMENT checker is refused as VersionInFragment -- a "
		"`#version` may never be spliced after a consumer's prologue");
	Expect(CheckShaderProgramDesc(Detail::MakeDesc("B8.Fixture.FragmentAsProgram",
			EShaderStageType::Compute, FragmentParts)).Violation
			== EShaderProgramAssemblyViolation::MissingPreamble,
		"B8.C7: ... and the fragment part list handed to the COMPLETE checker is refused as MissingPreamble -- "
		"the two entry points reject exactly each other's text, which is what makes the dispatch safe");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B8 sample-assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry point
/// of this file, so a reviewer can wire it without touching anyone else's suite.
inline void RunB8SampleAssemblyTests()
{
	// A: the two shipped kernels against the retained pre-F2 splice.
	TestB8ShippedKernels();
	// B: the two forms (directive at byte 0 / fragment) -- both with zero delta.
	TestB8FixtureForms();
	// C: the part-list algebra, the newline bank and the checked form dispatch.
	TestB8PartListAlgebra();
}

} // namespace MahoSandboxB8Samples
