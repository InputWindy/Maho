/// @file
/// @brief F2: the ONE assembly of `MahoSandbox`'s compute kernels -- the generated GPU parameter blocks
///        spliced AT THEIR POSITIONS, the `#version` prologue owned by ONE `Preamble` part, and the whole
///        kernel handed to the renderer's ONE assembler (`Render/ShaderProgramDesc.h`).
///
/// WHAT THIS HEADER OWNS
///   Three `.block` files under `Private/Shaders/Blocks/` are the single source of every GPU parameter
///   block this sample declares:
///
///     SandboxData.block    `block Data as Out`   -- Set 0 binding 12, one runtime-sized `uint` array
///     SandboxResult.block  `block Result as Out` -- Set 0 binding 12, FOUR `vec4` (64 B)
///     SandboxParams.block  `block Params as P`   -- push constant, two `vec4` (32 B)
///
///   `maho_generate_ubo_layout(TARGET MahoSandbox ...)` turns each one into a generated header in
///   `<build>/Samples/Sandbox/GeneratedUboLayout/`, holding `K<Prefix>BlockBytes`, the per-field
///   `Offset_` / `Span_` constants, `K<Prefix>Binding` / `K<Prefix>Set` (the blocks name literal slots)
///   and `K<Prefix>BlockGlsl` -- the GLSL declaration itself.
///
/// WHAT F2 CHANGED (and why the production path searches for nothing)
///   Before F2 `SpliceBlocks` was a TEXT SEARCH: one `Source.find("//@MAHO_UBO_BLOCK@")` per block, an
///   `append` of the generated declaration, and a `push_back('\n')` of its own (the line feed the
///   `.block` splice of the samples always emitted). The kernel was assembled by whoever called it, so
///   the two defects that made F2 necessary -- a second `#version` (glslang only accepts the directive
///   as a stage's first token) and a shared fragment injected twice -- were unobservable here.
///
///   The kernel is DATA now:
///
///     * the marker is the ENGINE's token (`Maho::KShaderBlockMarker`) and `CountBlockMarkers` forwards
///       `Maho::CountShaderBlockMarkers`, so the sample cannot own a second spelling of either;
///     * `AppendMarkedProgramParts` scans the embedded literal ONCE, at part-construction time, and turns
///       each marker into its INDEX in the part list -- the position IS the list, so nothing is searched
///       for after that;
///     * the `#version` line is ONE `Preamble` part (see `SplitProgramPreamble`), so a second directive is
///       impossible and the directive is guaranteed to be the stage's first token;
///     * the line feed the pre-F2 splice pushed after EVERY declaration is a `SourceText` part taken from
///       a DISTINCT offset of `KNewlineBank` (`BlockTerminator(Index)`). Distinct offsets are not
///       cosmetic: the contract's identity rule compares `(data(), size())`, so ONE shared `"\n"` view
///       used twice would be "the same part twice" and the desc would be refused as `DuplicatedPart`;
///     * `SpliceBlocks` is ONE `AssembleShaderProgram` (or `AssembleShaderFragment`) call on that part
///       list. A literal that carries `#version` is a COMPLETE program; a literal that carries none is a
///       FRAGMENT (text a pass prepends to its own prologue). The two entry points refuse each other's
///       text, so a wrong dispatch is a named FATAL rather than a subtly different assembly.
///
/// BYTE ACCOUNTING (the migration's acceptance criterion)
///   `SpliceBlocksLegacy` is the pre-F2 body kept VERBATIM and marked `DIAGNOSTIC-ONLY`; it is the byte
///   oracle `B8_SampleAssemblyTests.h` reconciles against, which turns "the migration changed no shader
///   text" into a test result instead of a claim.
///
///   ONE byte of the two shipped kernels does change, and it is named here rather than glossed over:
///   `KW2CAsyncComputeShaderGlsl.glsl` and `KW2CBcSampleShaderGlsl.glsl` open with an EMPTY FIRST LINE and
///   put `#version 450` on line 2 (that is how the files have always looked, and this batch may not edit
///   them). The contract requires the `Preamble`'s FIRST line to be the directive
///   (`PreambleVersionNotFirstLine`), so the whitespace in front of the directive is not program text: it
///   is dropped ONCE, here. Nothing else moves -- `B8_SampleAssemblyTests.h` proves that the assembled
///   bytes are the pre-F2 bytes minus exactly that one line feed, with both SHA-256 digests printed, and
///   proves on a fixture whose byte 0 IS `#version` that the splice is byte-identical with NO delta at all.
///   Dropping whitespace in front of `#version` is GLSL-neutral (`#version` may legally be preceded by
///   whitespace), so the stage that reaches glslang is the same program.
///
/// WHY THE MARKER IS SPLICED IN FILE ORDER  (unchanged)
///   `KW2CAsyncComputeShaderGlsl.glsl` keeps ONE `//@MAHO_UBO_BLOCK@` line and
///   `KW2CBcSampleShaderGlsl.glsl` keeps TWO, each at exactly the position its hand-written declaration
///   occupied. The Nth marker of a kernel receives the Nth entry of that kernel's list, and
///   `static_assert(CountBlockMarkers(<kernel>) == <that kernel's list>.size())` in
///   `Wave2C_RhiUpgradeTests.h` turns a lost or duplicated marker into a BUILD failure rather than a
///   `glslang` error on the first `W2C.3` frame.
///
/// WHY THE RESULT BLOCK IS FIXED AT FOUR ROWS  (unchanged)
///   The BCn test samples exactly four block texels per run and reads them back POSITIONALLY, so the
///   length is a layout fact (64 B) and the `.block` states it. `KW2CResultBlockBytes` is what the result
///   buffer's `SizeBytes` is derived from, so a fifth row would be a build-time change and can never
///   become a silent overrun.
#pragma once

// `MAHO_CHECKF`: a kernel whose marker count does not match its splice list is a CONTRACT violation, and
// it must be reported where the source is assembled rather than as a `glslang` syntax error later.
#include <Core/Base/Fatal.h>

// §7 of `Render/ShaderProgramDesc.h`: the shared construction primitives (`KShaderBlockMarker`,
// `MakeMarkedProgramParts`, `AppendMarkedProgramParts`, `PreamblePart`, `SourcePart`, `BlockPart`,
// `AssembleShaderProgram`, `AssembleShaderFragment`). Engine-owned and read-only for this sample: the
// splice below is a COMPOSITION of them, never a local re-implementation of one.
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::SandboxDetail
{

// The three generated parameter blocks (see the file header for the mapping). Included INSIDE this
// namespace so the generated `K<Prefix>...` constants have ONE owner.
#include "SandboxData.generated.h"
#include "SandboxParams.generated.h"
#include "SandboxResult.generated.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The frozen byte counts: every block is exactly what the W2C.3 dispatch was built for
// ══════════════════════════════════════════════════════════════════════════════════════════════════

static_assert(KW2CDataBlockBytes == 0u && KW2CDataOffset_Values == 0u,
	"the async-compute output is ONE runtime-sized `uint` array: no fixed header, the array starts at "
	"byte 0 and the buffer the CPU allocates IS the array");
static_assert(KW2CResultBlockBytes == 64u && KW2CResultOffset_Values == 0u,
	"the BCn sampling result is FOUR `vec4` rows: std430 strides `vec4[]` by 16, so the block is 64 B");
static_assert(KW2CParamsBlockBytes == 32u,
	"the BCn sampling push block is two `vec4` rows (UvA / UvB), 32 B -- the size the harness passes to "
	"`PushComputeConstants` and the `PushConstantBytes` the pipeline declares");
static_assert(KW2CParamsOffset_UvA == 0u && KW2CParamsOffset_UvB == 16u,
	"the two uv rows are 16 bytes apart: the harness fills one flat `std::array<float, 8>` whose first "
	"four words are `UvA` and last four are `UvB`");

static_assert(KW2CDataSet == 0u && KW2CDataBinding == 12u && KW2CResultSet == 0u
		&& KW2CResultBinding == 12u,
	"both storage blocks are Set 0 storage slot 0 (GLSL binding 12): each dispatch declares "
	"`StorageBufferBindingCount = 1` and binds it with `BindStorageBuffer(0, ...)`");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The marker: the ENGINE's token, aliased -- not a second spelling of the same string
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The ONE line a `.glsl` leaves where it used to declare a GPU parameter block by hand.
///
/// An ALIAS of `Maho::KShaderBlockMarker` (the engine's §7 token), so the marker a `.glsl` keeps and the
/// marker `MakeMarkedProgramParts` / `AppendMarkedProgramParts` scan for can never be two different
/// strings that happen to look alike.
inline constexpr std::string_view KUboBlockMarker = Maho::KShaderBlockMarker;

/// @brief How many `KUboBlockMarker` occurrences `Source` carries (a BUILD-time fact, see above).
[[nodiscard]] constexpr std::size_t CountBlockMarkers(std::string_view Source) noexcept
{
	return Maho::CountShaderBlockMarkers(Source);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The prologue: `#version` is ONE part, and it is the part that carries it
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A kernel literal split at its `#version` line: the `Preamble` and the text it precedes.
///
/// `Preamble` is EMPTY when the literal carries no directive at all -- i.e. the literal is a FRAGMENT (the
/// text a pass splices after its own prologue), which is the other form the assembler accepts.
struct FProgramPreambleSplit
{
	/// @brief The `#version` line INCLUDING its line feed, or EMPTY for a fragment.
	std::string_view Preamble = {};

	/// @brief Everything after that line (the whole literal for a fragment): the text the declarations are
	///        spliced into.
	std::string_view Body = {};
};

/// @brief `true` for the four bytes GLSL treats as whitespace between tokens.
[[nodiscard]] constexpr bool IsGlslWhitespace(char Char) noexcept
{
	return Char == ' ' || Char == '\t' || Char == '\n' || Char == '\r';
}

/// @brief Splits `Literal` at its `#version` line (the COMPLETE form) or reports it as a fragment.
///
/// WHY THIS SCAN EXISTS AT ALL: `#version` is a LINE directive, and both `.glsl` files of this sample keep
/// an empty FIRST line, so the directive is not at byte 0. The contract nevertheless requires the
/// `Preamble` part's first line to BE the directive (`PreambleVersionNotFirstLine`), so the line has to be
/// lifted out of the literal exactly once. This is a desc-CONSTRUCTION-time scan of ONE line -- the same
/// "#version split" `GPUDriven`'s cull desc performs -- and it is NOT a marker search: the marker scan is
/// `AppendMarkedProgramParts`' job, and the assembler itself never reads the text.
///
/// The whitespace in front of the directive is not program text (see the file header's byte accounting) and
/// is therefore dropped; everything from the directive's first byte on is preserved byte for byte. A literal
/// whose directive is preceded by anything OTHER than whitespace (a comment, say) is NOT a
/// `#version`-owning stage for this split: it is reported as a FRAGMENT, and `AssembleShaderFragment` then
/// refuses it as `VersionInFragment` instead of the directive being silently moved into the middle of a
/// stage.
/// @param Literal an embedded kernel literal, complete (`#version`) or a fragment (no directive).
[[nodiscard]] constexpr FProgramPreambleSplit SplitProgramPreamble(std::string_view Literal) noexcept
{
	std::size_t Begin = 0u;
	while (Begin < Literal.size() && IsGlslWhitespace(Literal[Begin]))
	{
		++Begin;
	}
	const std::string_view Rest = Literal.substr(Begin);
	if (!Rest.starts_with(Maho::KShaderProgramVersionDirective))
	{
		// A FRAGMENT: the directive belongs to the consumer, so the whole literal is body text.
		return FProgramPreambleSplit{ std::string_view{}, Literal };
	}

	const std::size_t LineEnd = Rest.find('\n');
	const std::size_t LineSize = (LineEnd == std::string_view::npos) ? Rest.size() : LineEnd + 1u;
	return FProgramPreambleSplit{ Rest.substr(0u, LineSize), Literal.substr(Begin + LineSize) };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The line feed the pre-F2 splice pushed after every declaration -- from DISTINCT offsets
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The bank every declaration terminator is a view INTO (`BlockTerminator(Index)`).
///
/// ONE object, one byte per offset. The bank is as long as the largest splice list of this sample plus
/// headroom, and its length is what makes "each terminator is a different `(data(), size())`" a build-time
/// fact instead of a hope: `CheckShaderProgramDesc`'s identity rule refuses two parts that ARE the same
/// view, which is exactly what a shared `"\n"` constant would be.
inline constexpr std::string_view KNewlineBank = "\n\n\n\n\n\n\n\n";

/// @brief The terminator of the `Index`-th declaration: EXACTLY one line feed, from offset `Index`.
/// @param Index the declaration's position in its kernel's splice list (0-based).
[[nodiscard]] constexpr std::string_view BlockTerminator(std::size_t Index) noexcept
{
	return KNewlineBank.substr(Index, 1u);
}

static_assert(KNewlineBank.size() == 8u,
	"the bank must cover every splice list of this sample (2 is the current maximum) with headroom, so "
	"`BlockTerminator(Index)` can never return an empty view -- an empty part would silently drop the line "
	"feed the pre-F2 bytes carry");
static_assert(BlockTerminator(0u).size() == 1u && BlockTerminator(1u).size() == 1u
		&& BlockTerminator(0u).data() != BlockTerminator(1u).data(),
	"two terminators must be ONE byte each and live at DIFFERENT addresses, or the identity rule reports "
	"the second declaration's line feed as `DuplicatedPart` -- the trap this batch had to avoid");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The declarations as parts, then the part table of ONE kernel (compile time and run time)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `Glsl`'s generated declarations as `BlockDeclaration` parts, in marker order.
///
/// Every `Binding` is EMPTY on purpose: each `.block` of this sample bakes its slot into the generated text
/// (`layout(std430, set = 0, binding = 12)`) or declares a push constant, so a `GD_UBO_BINDING` token here
/// would emit an `#undef` / `#define` pair the pre-F2 bytes never had -- a silent byte-level regression.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<Maho::FShaderProgramPart, BlockCount> MakeSpliceBlockParts(
	const std::array<std::string_view, BlockCount>& Glsl) noexcept
{
	std::array<Maho::FShaderProgramPart, BlockCount> Parts{};
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		// EMPTY `Binding` -- see the declaration's doc comment above.
		Parts[Index] = Maho::BlockPart(Glsl[Index]);
	}
	return Parts;
}

/// @brief The parts of ONE COMPLETE kernel, at COMPILE time: `[Preamble][slice][BLOCK][LF]...[tail]`.
///
/// The part order (which IS the byte order) is `3 * BlockCount + 2` parts:
///
///     [Preamble = the literal's `#version` line]
///     [slice0 = the text after it, up to marker 0][BLOCK0][LF]
///     [slice1][BLOCK1][LF] ... [tail]
///
/// Everything except the two things this sample owns -- the `#version` split and the pushed line feed -- is
/// `Maho::MakeMarkedProgramParts` itself: ONE marker scan, the marker consumed, the first slice a
/// `SourceText` (the `Preamble` is already the directive's owner). The run-time twin below performs the
/// SAME construction through `Maho::AppendMarkedProgramParts`, and `B8_SampleAssemblyTests.h` asserts the
/// two agree part by part -- the property a kernel whose body arrives at run time depends on.
/// @param Literal the embedded `.glsl` literal: a COMPLETE stage (it must carry `#version`).
/// @param Blocks  the generated declarations, IN MARKER ORDER.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<Maho::FShaderProgramPart, 3u * BlockCount + 2u>
MakeSplicedProgramParts(std::string_view Literal,
	const std::array<Maho::FShaderProgramPart, BlockCount>& Blocks) noexcept
{
	const FProgramPreambleSplit Split = SplitProgramPreamble(Literal);
	const std::array<Maho::FShaderProgramPart, 2u * BlockCount + 1u> Marked =
		Maho::MakeMarkedProgramParts(Split.Body, Blocks);

	std::array<Maho::FShaderProgramPart, 3u * BlockCount + 2u> Parts{};
	Parts[0] = Maho::PreamblePart(Split.Preamble);

	std::size_t Cursor = 1u;
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		Parts[Cursor] = Marked[2u * Index];                        // the text before this marker
		++Cursor;
		Parts[Cursor] = Marked[2u * Index + 1u];                   // the declaration itself
		++Cursor;
		Parts[Cursor] = Maho::SourcePart(BlockTerminator(Index));  // the line feed the old splice pushed
		++Cursor;
	}
	Parts[Cursor] = Marked[2u * BlockCount];                       // the text after the LAST marker
	return Parts;
}

/// @brief The RUN-time twin of `MakeSplicedProgramParts`: the parts of ONE kernel, from the span form.
///
/// `SpliceBlocks`' signature takes a `std::span`, so the part table cannot be `constexpr` there; the list is
/// built here and handed to `AssembleShaderProgram` / `AssembleShaderFragment`, which is the ONE place that
/// decides the bytes. The construction is item-for-item the same as the template above, and the two are
/// compared by `B8_SampleAssemblyTests.h`.
///
/// A literal with NO `#version` produces a FRAGMENT part list (no `Preamble` part at all), which is what
/// `AssembleShaderFragment` accepts and `AssembleShaderProgram` refuses -- the form is a property of the
/// TEXT, and the entry point is chosen by `SplitProgramPreamble`'s verdict rather than by a field nobody
/// would keep in sync.
/// @param Literal the embedded kernel literal.
/// @param Blocks  the generated declarations, IN MARKER ORDER.
[[nodiscard]] inline std::vector<Maho::FShaderProgramPart> BuildSplicedProgramParts(
	std::string_view Literal, std::span<const std::string_view> Blocks)
{
	const FProgramPreambleSplit Split = SplitProgramPreamble(Literal);

	std::vector<Maho::FShaderProgramPart> Parts;
	Parts.reserve(3u * Blocks.size() + 2u);
	if (!Split.Preamble.empty())
	{
		Parts.push_back(Maho::PreamblePart(Split.Preamble));
	}

	std::vector<Maho::FShaderProgramPart> BlockParts;
	BlockParts.reserve(Blocks.size());
	for (const std::string_view BlockGlsl : Blocks)
	{
		BlockParts.push_back(Maho::BlockPart(BlockGlsl));
	}

	std::vector<Maho::FShaderProgramPart> Marked;
	Maho::AppendMarkedProgramParts(Marked, Split.Body, BlockParts, /*bFirstSliceIsPreamble=*/false);

	const std::size_t ExpectedMarkedParts = 2u * Blocks.size() + 1u;
	MAHO_CHECKF(Marked.size() == ExpectedMarkedParts,
		"a MahoSandbox kernel must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated block: %zu "
		"part(s) came back for %zu declared block(s) -- none means the .glsl lost the position of a "
		"declaration, a mismatch means the splice order in Shaders/ShaderBlocks.h no longer matches the file",
		Marked.size(), Blocks.size());
	if (Marked.size() != ExpectedMarkedParts)
	{
		// Unreachable in a checked build (the check above is fatal). Deliberately TOTAL: the caller gets a
		// list the assembler will refuse, so the stage fails to compile loudly instead of splicing a
		// declaration at an ambiguous position.
		return Parts;
	}

	for (std::size_t Index = 0u; Index < Blocks.size(); ++Index)
	{
		Parts.push_back(Marked[2u * Index]);
		Parts.push_back(Marked[2u * Index + 1u]);
		MAHO_CHECKF(Index < KNewlineBank.size(),
			"the newline bank holds %zu terminators but %zu declarations were spliced: raise "
			"`KNewlineBank` in Shaders/ShaderBlocks.h", KNewlineBank.size(), Blocks.size());
		if (Index < KNewlineBank.size())
		{
			Parts.push_back(Maho::SourcePart(BlockTerminator(Index)));
		}
	}
	Parts.push_back(Marked[2u * Blocks.size()]);
	return Parts;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The production entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Assembles ONE kernel: its `.glsl` literal with every generated block at its marker's position.
///
/// This is the ONLY way `MahoSandbox` builds a kernel source. It searches for nothing itself: the marker
/// scan, the `#version` ownership and the byte layout all belong to the renderer's assembler, and the part
/// list it hands over is the whole of what this sample decides.
///
/// @param Source the embedded GLSL of one kernel (still containing its markers).
/// @param Blocks the generated `K<Prefix>BlockGlsl` texts, in the order their markers appear.
/// @return the GLSL source the compiler is handed.
[[nodiscard]] inline std::string SpliceBlocks(std::string_view Source,
	std::span<const std::string_view> Blocks)
{
	const FProgramPreambleSplit Split = SplitProgramPreamble(Source);
	const std::vector<Maho::FShaderProgramPart> Parts = BuildSplicedProgramParts(Source, Blocks);
	const std::span<const Maho::FShaderProgramPart> PartSpan(Parts);

	if (Split.Preamble.empty())
	{
		// FRAGMENT form: this literal owns no `#version`, so whoever consumes it owns the directive.
		return Maho::AssembleShaderFragment(Maho::FShaderProgramDesc{
			"MahoSandbox.KernelFragment", Maho::EShaderStageType::Compute, PartSpan });
	}
	return Maho::AssembleShaderProgram(Maho::FShaderProgramDesc{
		"MahoSandbox.KernelProgram", Maho::EShaderStageType::Compute, PartSpan });
}

/// @brief The pre-F2 splice, kept VERBATIM as the byte oracle. **DIAGNOSTIC-ONLY.**
///
/// This is the body `SpliceBlocks` ran before F2: a `find` per block, an `append` of the generated text, and
/// a `push_back('\n')` of its own. It has NO production caller -- `SpliceBlocks` above is the entry point --
/// and it exists only so `B8_SampleAssemblyTests.h` can assemble every kernel BOTH ways and reconcile
/// lengths, bytes and SHA-256. It is deleted together with the marker lines it searches for.
///
/// @param Source the embedded GLSL of one kernel (still containing its markers).
/// @param Blocks the generated `K<Prefix>BlockGlsl` texts, in the order their markers appear.
/// @return `Source` with every marker replaced, or `Source` unchanged when the counts disagree.
[[nodiscard]] [[maybe_unused]] inline std::string SpliceBlocksLegacy(std::string_view Source,
	std::span<const std::string_view> Blocks)
{
	const std::size_t Markers = CountBlockMarkers(Source);
	MAHO_CHECKF(Markers == Blocks.size(),
		"a MahoSandbox kernel must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated block: "
		"none means the .glsl lost the position of a declaration, a mismatch means the splice order in "
		"Shaders/ShaderBlocks.h no longer matches the file");
	if (Markers != Blocks.size())
	{
		return std::string(Source);
	}

	std::size_t Capacity = Source.size();
	for (const std::string_view Block : Blocks)
	{
		Capacity += Block.size() + 1u;
	}

	std::string Spliced;
	Spliced.reserve(Capacity);

	std::size_t Cursor = 0u;
	for (const std::string_view Block : Blocks)
	{
		const std::size_t At = Source.find(KUboBlockMarker, Cursor);
		Spliced.append(Source.substr(Cursor, At - Cursor));
		Spliced.append(Block);
		Spliced.push_back('\n');
		Cursor = At + KUboBlockMarker.size();
	}
	Spliced.append(Source.substr(Cursor));
	return Spliced;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The two splice lists: which generated declaration goes to which marker, IN FILE ORDER
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `KW2CAsyncComputeShaderGlsl.glsl`: the async-compute output table only.
inline constexpr std::array<std::string_view, 1> KAsyncComputeSplice = {
	KW2CDataBlockGlsl,
};

/// @brief `KW2CBcSampleShaderGlsl.glsl`: the result table, then the push constant.
inline constexpr std::array<std::string_view, 2> KBcSampleSplice = {
	KW2CResultBlockGlsl,
	KW2CParamsBlockGlsl,
};

// Every splice list must fit in the bank, or a declaration would share its terminator with an earlier one --
// on the COMPILE-time route (the `constexpr` descs) that cannot be reported by a `MAHO_CHECKF`, so it is
// pinned here instead: one terminator per declaration, each from its own offset.
static_assert(KAsyncComputeSplice.size() <= KNewlineBank.size()
		&& KBcSampleSplice.size() <= KNewlineBank.size(),
	"`KNewlineBank` must hold at least one terminator per declaration of every kernel: a list longer than "
	"the bank would make `BlockTerminator(Index)` return an EMPTY view, which silently drops the line feed "
	"the pre-F2 bytes carry");

} // namespace Maho::SandboxDetail
