/// @file
/// @brief The ONE splice of every generated GPU block into the kernels of `StreamingCore`, plus the
///        compile-time proof that the Set 0 storage run this plugin binds is the run its shaders declare.
///
/// WHAT THIS HEADER OWNS
///   Fifteen `.block` files are the single source of every GPU parameter block this plugin owns:
///
///     Push constants (4)                    Set 0 storage buffers (11)
///     ------------------------------------  ------------------------------------------------------
///     StreamingProducePush.block            StreamingProduceOutput.block   (slot 0, writeonly)
///     StreamingCompactionPush.block         StreamingHashInput.block       (slot 0, readonly)
///     StreamingFinalizePush.block           StreamingHashTable.block       (slot 1, read-write)
///     InstanceScatterPush.block             StreamingHashStats.block       (slot 2, read-write)
///                                           StreamingFinalizeInput.block   (slot 0, readonly)
///                                           StreamingFinalizeTable.block   (slot 1, readonly)
///                                           StreamingFinalizeOutput.block  (slot 2, read-write)
///                                           InstanceScatterRows.block      (slot 0, readonly)
///                                           InstanceBoundsTable.block      (slot 1, writeonly)
///                                           InstanceMetaTable.block        (slot 2, writeonly)
///                                           InstanceCustomTable.block      (slot 3, writeonly)
///
///   `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) turns each one into a generated header in
///   `GeneratedUboLayout/`, holding `K<Prefix>BlockBytes`, the per-member `Offset_` / `Span_` constants,
///   `K<Prefix>Binding` / `K<Prefix>Set` for the storage blocks, and `K<Prefix>BlockGlsl` -- the GLSL
///   declaration itself.
///
///   The FOUR push-constant blocks are included by the two public headers that own their C++ mirrors
///   (`StreamingFeedback.h`, `InstanceTable.h`), right next to the `struct`, because that is where their
///   constants are used and asserted. The ELEVEN storage blocks are included HERE, because the only C++
///   that consumes their numbers is the descriptor-set registration in `StreamingCoreModule.cpp`.
///
/// WHY THE MARKER IS SPLICED IN FILE ORDER
///   Each kernel keeps one `//@MAHO_UBO_BLOCK@` line for every declaration it used to spell by hand:
///   `KStreamingFeedbackProduceGlsl` two, `KStreamingFeedbackCompactionGlsl` four,
///   `KStreamingFeedbackFinalizeGlsl` four, `KInstanceScatterGlsl` five. A block declaration's POSITION
///   is load-bearing (this codebase has already paid for that lesson: moving one reproducibly changed a
///   driver's codegen while the SPIR-V offsets stayed byte-identical), so a declaration may not simply be
///   appended "somewhere convenient" -- it goes back exactly where it was, and the marker is the only
///   thing that fixes that place.
///
///   A bare marker is used for all of them, so the splice is driven by ORDER: the Nth marker of a kernel
///   receives the Nth entry of that kernel's splice list. Two mechanisms make a wrong order a BUILD
///   error rather than a silent miscompile:
///     * `static_assert(CountBlockMarkers(<kernel>) == <that kernel's list>.size())` below, so adding or
///       deleting a declaration without its marker (or the reverse) fails the build in every translation
///       unit that includes this header;
///     * the lists are ordered exactly as the declarations appear in each `.glsl`, and the resulting
///       block NAMES and MEMBER names are what the kernel body uses -- a swapped entry makes the kernel
///       reference a member that no longer exists, which `glslang` rejects on the first assembly.
///
/// WHY THERE ARE ELEVEN DECLARATIONS FOR EIGHT BUFFERS
///   A Vulkan storage-block declaration carries its ACCESS qualifier, so the same physical buffer is
///   declared once per access pattern: the request array is `writeonly` in the feeder and `readonly` in
///   the two consumers; the hash table is read-write in the build pass and `readonly` in the emit pass;
///   the stats/compact buffer is read-write in both. All declarations of one buffer must therefore land
///   on the SAME slot, which the `static_assert`s below prove in the compiler instead of in a comment.
///
/// THE F2 ASSEMBLY PATH (section 3, below)
///   The four kernels are no longer assembled by a `std::string` append sequence inside the module. Each one
///   is a `constexpr FShaderProgramDesc` (`KProduceProgramDesc` / `KCompactionProgramDesc` /
///   `KFinalizeProgramDesc` / `KScatterProgramDesc`) walked by the renderer's ONE assembler
///   (`Maho::AssembleShaderProgram`, `Render/ShaderProgramDesc.h`), whose part order IS the byte order:
///
///     [Preamble = "#version 450\n"] [SourceText = KStreamingPriorityGlsl]? [slice][block]["\n"]... [tail]
///
///   * the `#version` line is a `Preamble` part, so no caller can prepend a second one;
///   * the priority quantizer prelude is a `SourceText` part (it is text the stage composes, not a
///     declaration), which is also what keeps it out of the scatter kernel that does not use it;
///   * every generated block is a `BlockDeclaration` part AT ITS POSITION -- the position that used to be
///     found with `Source.find("//@MAHO_UBO_BLOCK@")`. Its slot is baked into its own generated text
///     (`binding = 12`), so no part carries a `Binding` token and the assembler emits no `#undef` /
///     `#define GD_UBO_BINDING` line, exactly like the pre-F2 splice;
///   * the ONE `'\n'` the pre-F2 splice wrote after every block (`Source.append(Block)` followed by
///     `Source.push_back('\n')`) is a `SourceText` part too, sourced from `KNewlineSlots` so each one has
///     its OWN address: `CheckShaderProgramPartIdentity` compares `(data, size)`, so two parts sharing one
///     read-only `"\n"` literal would be refused as `DuplicatedPart`.
///
///   The marker splice of section 2 is retained as the DIAGNOSTIC-ONLY oracle of the reconciliation
///   (`Build*KernelSourceLegacy`), so "the desc-driven source is byte-identical to the pre-F2 source" is
///   measured against the code it replaced, in `Samples/Sandbox/Private/B5_StreamingCoreTests.h`. The
///   PRODUCTION path of `StreamingCoreModule.cpp` contains no `find(KUboBlockMarker)` at all.
#pragma once

#include <Core/Base/Fatal.h>

#include <StreamingCore/InstanceTable.h>
#include <StreamingCore/StreamingFeedback.h>

#include <Render/ShaderProgramDesc.h>

#include <RHI/IRHI.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace Maho
{

// The eleven Set 0 storage declarations, generated from their `.block` files (see the file header for
// the mapping). Included inside `namespace Maho` exactly like the `Shaders/*.glsl.h` snippets: the
// generated header carries no `#include` of its own, so the includer owns `<cstdint>` (above) and the
// namespace.
#include "StreamingProduceOutput.generated.h"
#include "StreamingHashInput.generated.h"
#include "StreamingHashTable.generated.h"
#include "StreamingHashStats.generated.h"
#include "StreamingFinalizeInput.generated.h"
#include "StreamingFinalizeTable.generated.h"
#include "StreamingFinalizeOutput.generated.h"
#include "InstanceScatterRows.generated.h"
#include "InstanceBoundsTable.generated.h"
#include "InstanceMetaTable.generated.h"
#include "InstanceCustomTable.generated.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The Set 0 storage run: one slot, one number -- proved here, not asserted in a comment
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `IRHI` fixes the storage group at `KStorageBufferBindingBase + 0 .. + 7` (12..19) and
// `BindStorageBuffer(index, ...)` binds `KStorageBufferBindingBase + index`. The four slots this plugin
// uses are 12..15:
//
//   slot  index  the buffers that share it                    declarations that must ALL live there
//   ----  -----  -------------------------------------------  --------------------------------------
//    12     0     Feedback.RequestBuffer (3 feedback passes)   StreamingProduceOutput (writeonly),
//                 Instance.DeltaBuffer    (scatter pass)       StreamingHashInput (readonly),
//                                                              StreamingFinalizeInput (readonly),
//                                                              InstanceScatterRows (readonly)
//    13     1     Feedback.HashBuffer     (2 feedback passes)  StreamingHashTable (read-write),
//                 Instance.BoundsBuffer   (scatter pass)       StreamingFinalizeTable (readonly),
//                                                              InstanceBoundsTable (writeonly)
//    14     2     Feedback.CompactBuffer + Feedback.StatsBuffer StreamingHashStats (read-write),
//                 Instance.MetaBuffer      (scatter pass)      StreamingFinalizeOutput (read-write),
//                                                              InstanceMetaTable (writeonly)
//    15     3     Instance.CustomDataBuffer (scatter pass)     InstanceCustomTable (writeonly)
//
// `StreamingCore.Feedback*` and `StreamingCore.InstanceScatter` are two different pipelines that reuse the
// same four slots, which is legal because they never run in one pass -- and each pipeline's storage
// declarations are pinned as the contiguous run below.
static_assert(KStreamingProduceOutputBinding == KStorageBufferBindingBase + 0u
		&& KStreamingHashInputBinding == KStorageBufferBindingBase + 0u
		&& KStreamingFinalizeInputBinding == KStorageBufferBindingBase + 0u
		&& KInstanceScatterRowsBinding == KStorageBufferBindingBase + 0u,
	"the three declarations of the request array (feeder output / hash input / emit input) and the "
	"scatter kernel's row ring all live at Set 0 storage slot 0: `BindStorageBuffer(0u, ...)` binds "
	"exactly one slot, so a generated binding that moved would make one pass read another pass's buffer");
static_assert(KStreamingHashTableBinding == KStorageBufferBindingBase + 1u
		&& KStreamingFinalizeTableBinding == KStorageBufferBindingBase + 1u
		&& KInstanceBoundsTableBinding == KStorageBufferBindingBase + 1u,
	"the hash table is read-write in the build pass and readonly in the emit pass, both at Set 0 storage "
	"slot 1 -- one buffer, one slot, two access qualifiers");
static_assert(KStreamingHashStatsBinding == KStorageBufferBindingBase + 2u
		&& KStreamingFinalizeOutputBinding == KStorageBufferBindingBase + 2u
		&& KInstanceMetaTableBinding == KStorageBufferBindingBase + 2u,
	"the counter block and the compact array are ONE buffer seen through two declarations, and the "
	"scatter pass writes the resident meta table into the same slot: all three at Set 0 storage slot 2");
static_assert(KInstanceCustomTableBinding == KStorageBufferBindingBase + 3u,
	"the scatter pass's fourth output (the custom-data table) is Set 0 storage slot 3, the last slot the "
	"`StorageBufferBindingCount = 4` pipeline descriptor declares");

// The four scatter declarations are the CONTIGUOUS run 12..15 the scatter pipeline declares with
// `StorageBufferBindingCount = 4u`: if one of them moved, the pipeline would declare a slot no shader
// writes (and silently dispatch a kernel whose fourth buffer is aliased).
static_assert(KInstanceScatterRowsBinding + 1u == KInstanceBoundsTableBinding
		&& KInstanceBoundsTableBinding + 1u == KInstanceMetaTableBinding
		&& KInstanceMetaTableBinding + 1u == KInstanceCustomTableBinding,
	"the four InstanceScatter declarations must be the contiguous Set 0 storage run 12/13/14/15 that "
	"`CreateKernel(..., StorageBufferCount = 4u)` describes");

// Every declaration is Set 0: the whole plugin binds one descriptor set, and the bindless table lives in
// Set 1 (unused here).
static_assert(KStreamingProduceOutputSet == 0u && KStreamingHashInputSet == 0u
		&& KStreamingHashTableSet == 0u && KStreamingHashStatsSet == 0u
		&& KStreamingFinalizeInputSet == 0u && KStreamingFinalizeTableSet == 0u
		&& KStreamingFinalizeOutputSet == 0u && KInstanceScatterRowsSet == 0u
		&& KInstanceBoundsTableSet == 0u && KInstanceMetaTableSet == 0u
		&& KInstanceCustomTableSet == 0u,
	"every storage block of this plugin is descriptor Set 0 (`bUseBindlessSet1 = false`); Set 1 carries "
	"only the global bindless sampled-image table");

// Each of these blocks is ONE runtime-sized array and nothing else, so the array begins at byte 0 and
// the block's fixed header is empty. That is exactly the fact the C++ relies on when it uploads records
// from offset 0 (and when it `FillBuffer`s the stats/compact headers): if a member were ever inserted in
// front of the array, the generated offset would move and this assertion -- not a device readback --
// would be the first thing to notice.
static_assert(KStreamingProduceOutputOffset_uRequests == 0u
		&& KStreamingHashInputOffset_uRequests == 0u
		&& KStreamingFinalizeInputOffset_uRequests == 0u
		&& KInstanceScatterRowsOffset_uRows == 0u,
	"the request array / delta rows start at byte 0 of their buffer: the CPU writes element 0 there");
static_assert(KStreamingHashTableOffset_uTable == 0u && KStreamingFinalizeTableOffset_uTable == 0u,
	"the hash table's first bucket is byte 0 (`Bucket * 4u` indexes from there)");
static_assert(KStreamingHashStatsOffset_uStats == 0u && KStreamingFinalizeOutputOffset_uOut == 0u,
	"the stats counters and the compact array header start at byte 0 (the CPU zeroes / reads them there)");
static_assert(KInstanceBoundsTableOffset_uBounds == 0u && KInstanceMetaTableOffset_uMeta == 0u
		&& KInstanceCustomTableOffset_uCustom == 0u,
	"the three resident tables start at byte 0: `InstanceIndex * words` indexes from there");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The marker splice -- **DIAGNOSTIC-ONLY** since F2 (the oracle of the byte reconciliation)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Everything in this section ran in production before F2 and is now the ORACLE only: `BuildKernelSource`
// (renamed `BuildKernelSourceLegacy`) and the four `Build*KernelSourceLegacy` composites have exactly one
// caller in the whole repository -- `Samples/Sandbox/Private/B5_StreamingCoreTests.h` -- which assembles
// every kernel BOTH ways and asserts equal length, equal bytes and an equal SHA-256 digest. The production
// path is section 3, and it searches no text at all.
//
// Why keep the old code instead of rebuilding it inside the test: the oracle then IS the code the batch
// replaced, so a later edit on one side only cannot silently weaken the comparison, and a future batch
// deletes one function instead of transcribing it.
//
// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines (and splits each `.glsl`
// at those positions) deletes this section together with the marker constants it uses.

namespace StreamingCoreDetail
{

/// @brief The ONE line a `.glsl` leaves where it used to declare a GPU block by hand.
inline constexpr std::string_view KUboBlockMarker = "//@MAHO_UBO_BLOCK@";

// The F2 construction primitive searches `Maho::KShaderBlockMarker` (`Render/ShaderProgramDesc.h`), the
// retained legacy oracle below searches `KUboBlockMarker`. They are the SAME token, and a divergence would
// make the reconciliation compare two DIFFERENT splices while still reporting equality of nothing -- so the
// identity is pinned here instead of trusted.
static_assert(KUboBlockMarker == KShaderBlockMarker,
	"the plugin-local marker and the engine-wide `KShaderBlockMarker` are one token: the descs of section 3 "
	"are built from the shared primitive, the DIAGNOSTIC-ONLY oracle from this constant, and the two must "
	"consume the same line or the byte reconciliation proves nothing");

/// @brief How many `KUboBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: the marker count of an embedded kernel is a BUILD-time fact, so the
/// `static_assert`s below pin it instead of leaving it to a run-time scan.
[[nodiscard]] constexpr std::size_t CountBlockMarkers(std::string_view Source) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Source.find(KUboBlockMarker); At != std::string_view::npos;
		At = Source.find(KUboBlockMarker, At + KUboBlockMarker.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 splice: replaces every `KUboBlockMarker` of `Kernel` with its
///        generated block text, IN FILE ORDER, and writes ONE `'\n'` after each block.
///
/// This is the code the F2 migration replaced, kept VERBATIM so the reconciliation cannot be weakened by a
/// later edit on one side. Its `Source.push_back('\n')` is the byte the F2 descs reproduce through
/// `KNewlineSlots` (see section 3): the generated `K<Prefix>BlockGlsl` already ENDS with `'\n'`, so this
/// extra newline is the blank line between a declaration and whatever follows it -- dropping it would be a
/// 1-byte-per-block drift that only a byte comparison catches.
///
/// @param Kernel the embedded `.glsl` bytes of one kernel (still without `#version`).
/// @param Blocks the generated `K<Prefix>BlockGlsl` texts, in the order their markers appear.
/// @return the kernel with every marker replaced, ready to be prefixed with `#version 450`.
///
/// A marker-count mismatch is FATAL at source-assembly time with a message that names the contract,
/// instead of a `glslang` error on the first frame that needs the kernel. With `MAHO_DO_CHECK` off the
/// check vanishes and the unspliced source is returned, so the same defect then fails loudly at shader
/// compile rather than building a string with the markers left in it.
///
/// @note DIAGNOSTIC-ONLY: no production path calls this (see the section note above).
[[nodiscard]] inline std::string BuildKernelSourceLegacy(std::string_view Kernel,
	std::span<const std::string_view> Blocks)
{
	const std::size_t Markers = CountBlockMarkers(Kernel);
	MAHO_CHECKF(Markers == Blocks.size(),
		"a StreamingCore kernel must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated block: "
		"none means the .glsl lost the position of a declaration, a mismatch means the splice order of "
		"Private/StreamingCoreShaderBlocks.h no longer matches the file");
	if (Markers != Blocks.size())
	{
		return std::string(Kernel);
	}

	std::size_t Capacity = Kernel.size();
	for (const std::string_view Block : Blocks)
	{
		Capacity += Block.size() + 1u;
	}

	std::string Source;
	Source.reserve(Capacity);

	std::size_t Cursor = 0u;
	for (const std::string_view Block : Blocks)
	{
		const std::size_t At = Kernel.find(KUboBlockMarker, Cursor);
		Source.append(Kernel.substr(Cursor, At - Cursor));
		Source.append(Block);
		Source.push_back('\n');
		Cursor = At + KUboBlockMarker.size();
	}
	Source.append(Kernel.substr(Cursor));
	return Source;
}

/// @brief The generated block texts of `KStreamingFeedbackProduceGlsl`, in FILE ORDER.
///
/// The order is the order of the declarations the kernel used to spell by hand: the request array first,
/// then the push constant. Reordering this array without reordering the `.glsl` is what the marker count
/// and the member names in the kernel body catch.
inline constexpr std::array<std::string_view, 2> KProduceBlockSplice = {
	KStreamingProduceOutputBlockGlsl,
	KStreamingProducePushBlockGlsl,
};

/// @brief The generated block texts of `KStreamingFeedbackCompactionGlsl`, in FILE ORDER.
inline constexpr std::array<std::string_view, 4> KCompactionBlockSplice = {
	KStreamingHashInputBlockGlsl,
	KStreamingHashTableBlockGlsl,
	KStreamingHashStatsBlockGlsl,
	KStreamingCompactionPushBlockGlsl,
};

/// @brief The generated block texts of `KStreamingFeedbackFinalizeGlsl`, in FILE ORDER.
inline constexpr std::array<std::string_view, 4> KFinalizeBlockSplice = {
	KStreamingFinalizeInputBlockGlsl,
	KStreamingFinalizeTableBlockGlsl,
	KStreamingFinalizeOutputBlockGlsl,
	KStreamingFinalizePushBlockGlsl,
};

/// @brief The generated block texts of `KInstanceScatterGlsl`, in FILE ORDER.
inline constexpr std::array<std::string_view, 5> KScatterBlockSplice = {
	KInstanceScatterRowsBlockGlsl,
	KInstanceBoundsTableBlockGlsl,
	KInstanceMetaTableBlockGlsl,
	KInstanceCustomTableBlockGlsl,
	KInstanceScatterPushBlockGlsl,
};

// ── How many Set 0 storage slots each pipeline descriptor must declare ─────────────────────────────
//
// A GLSL stage may declare at most ONE `push_constant` block (a Vulkan rule, not a convention), and each
// splice list above ends with exactly that one block, so `size() - 1` IS the number of storage blocks the
// kernel declares -- which is what `IRHI::FRHIComputePipelineDesc::StorageBufferBindingCount` has to be.
// Feeding these to `CreateKernel(...)` turns "the pipeline declares as many Set 0 storage slots as its
// shader declares storage blocks" into a consequence of the declarations instead of four numbers a
// developer has to keep in step with two `.glsl` files and one `.block` set.
inline constexpr std::uint32_t KProduceStorageBlockCount =
	static_cast<std::uint32_t>(KProduceBlockSplice.size()) - 1u;
inline constexpr std::uint32_t KCompactionStorageBlockCount =
	static_cast<std::uint32_t>(KCompactionBlockSplice.size()) - 1u;
inline constexpr std::uint32_t KFinalizeStorageBlockCount =
	static_cast<std::uint32_t>(KFinalizeBlockSplice.size()) - 1u;
inline constexpr std::uint32_t KScatterStorageBlockCount =
	static_cast<std::uint32_t>(KScatterBlockSplice.size()) - 1u;

static_assert(KProduceStorageBlockCount <= KMaxStorageBufferBindings
		&& KCompactionStorageBlockCount <= KMaxStorageBufferBindings
		&& KFinalizeStorageBlockCount <= KMaxStorageBufferBindings
		&& KScatterStorageBlockCount <= KMaxStorageBufferBindings,
	"no kernel may declare more Set 0 storage blocks than the frozen table has slots (12..19): a pass "
	"that needs more has to reach the rest through the Set 0 block's BDA / bindless pointers");

// The two feedback consumer kernels each declare the same three-slot shape (input / table / output),
// which the module's descriptor registration relies on: `BindStorageBuffer(0u .. 2u, ...)` for both.
static_assert(KCompactionStorageBlockCount == 3u && KFinalizeStorageBlockCount == 3u,
	"the hash-build and emit kernels both declare input / table / output, so both pipelines declare "
	"three Set 0 storage slots and both bind the same three buffers into them");
static_assert(KProduceStorageBlockCount == 1u,
	"the feeder declares ONE storage block (its request output): its pipeline declares one storage slot");
static_assert(KScatterStorageBlockCount == 4u,
	"the scatter kernel declares the contiguous run rows / bounds / meta / custom, i.e. four storage slots");

// The marker counts are a COMPILE-TIME property of the four kernels: a `.glsl` whose declaration was
// deleted without leaving its marker (or whose marker was duplicated) fails the build of every consumer,
// not the first frame that records the pass. The kernel bodies are what break a reordered SPLICE list --
// they name the block members (`uRequests`, `uTable`, `uStats`, `uOut`, `uRows`, `uBounds`, `uMeta`,
// `uCustom`, `uProduce`, `uCompact`, `uFinal`, `uScatter`), so a swapped entry assembles into GLSL that
// references a member no block declares, which `glslang` rejects.
static_assert(CountBlockMarkers(KStreamingFeedbackProduceGlsl) == KProduceBlockSplice.size(),
	"KStreamingFeedbackProduceGlsl keeps one marker per generated block (the request array + the push "
	"constant), exactly where its hand-written declarations used to be");
static_assert(CountBlockMarkers(KStreamingFeedbackCompactionGlsl) == KCompactionBlockSplice.size(),
	"KStreamingFeedbackCompactionGlsl keeps one marker per generated block (input, table, stats, push)");
static_assert(CountBlockMarkers(KStreamingFeedbackFinalizeGlsl) == KFinalizeBlockSplice.size(),
	"KStreamingFeedbackFinalizeGlsl keeps one marker per generated block (input, table, output, push)");
static_assert(CountBlockMarkers(KInstanceScatterGlsl) == KScatterBlockSplice.size(),
	"KInstanceScatterGlsl keeps one marker per generated block (rows, bounds, meta, custom, push)");

// The priority prelude composes the three feedback kernels and carries no block declaration of its own: it
// is the shared quantizer, a `SourceText` part (section 3) and NOT a marker-spliced declaration. A marker
// left in it would make every assembled kernel carry one too many.
static_assert(CountBlockMarkers(KStreamingPriorityGlsl) == 0u,
	"KStreamingPriorityGlsl is the shared quantizer prelude: it declares no block and must carry no "
	"marker (it is a SourceText part, never marker-spliced)");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The F2 program descriptions: the four kernels as DATA, walked by the ONE assembler
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHAT REPLACED WHAT. The module used to assemble each kernel with a `std::string` sequence:
//
//     const std::string Prefix = std::string("#version 450\n") + KStreamingPriorityGlsl;
//     Prefix + BuildKernelSource(<kernel>, <that kernel's splice list>)   // one Source.find per block
//
// Each kernel is now a `constexpr FShaderProgramDesc` traversed by `Maho::AssembleShaderProgram`
// (`Render/ShaderProgramDesc.h`), and the only thing that still knows about a marker is the `constexpr`
// conversion below, which runs ONCE at compile time and produces the part list the assembler walks. The
// assembler itself has no `find`, no `replace` and no count -- and neither does the module any more.
//
// WHY THREE PARTS PER BLOCK. The pre-F2 splice wrote `Source.append(Block); Source.push_back('\n');`, and
// the generated `K<Prefix>BlockGlsl` ALREADY ends with `'\n'`, so that extra byte is a real blank line in
// the compiled text, not a formality. A part list of `[slice][block]` -- which is exactly what
// `Maho::MakeMarkedProgramParts` produces, correctly, for the plugins whose splice inserted no newline --
// would therefore be ONE BYTE SHORT PER BLOCK here. Each block consequently contributes
// `[slice][block]["\n"]`, and that `"\n"` comes from `KNewlineSlots`: `CheckShaderProgramPartIdentity`
// compares `(data(), size())`, so two parts pointing at ONE `"\n"` literal would be refused as
// `DuplicatedPart`, while one address per block index can never collide.

/// @brief The ONE `#version` line of every kernel of this plugin (the pre-F2 prefix's first half).
inline constexpr std::string_view KStreamingVersionLine = "#version 450\n";

/// @brief One `'\n'` per block splice, each byte at its OWN address (see `NewlineSlot`).
///
/// The bound is the largest splice list of this plugin (the scatter kernel's five) with room to spare;
/// `MakeStreamingKernelParts` `static_assert`s every kernel against it. The array is deliberately `char`
/// and not an array of `"\n"` string literals: literals with identical contents MAY be merged by the
/// compiler, which would hand two parts the same `data()` and turn a legal program into `DuplicatedPart`.
inline constexpr std::array<char, 8u> KNewlineSlots = {
	{ '\n', '\n', '\n', '\n', '\n', '\n', '\n', '\n' } };

/// @brief A view of exactly ONE `'\n'`, at the address that belongs to block index `Index`.
[[nodiscard]] constexpr std::string_view NewlineSlot(std::size_t Index) noexcept
{
	return std::string_view(&KNewlineSlots[Index], 1u);
}

// The two facts the array exists for: one byte, and one address per index.
static_assert(NewlineSlot(0u).size() == 1u && NewlineSlot(0u) == "\n",
	"a newline slot is exactly one '\\n' byte -- the byte the pre-F2 splice pushed after every block");
static_assert(NewlineSlot(0u).data() != NewlineSlot(1u).data()
		&& NewlineSlot(0u).data() != NewlineSlot(7u).data(),
	"every newline slot has its OWN address: two parts sharing one address is `DuplicatedPart`, which is "
	"the whole reason this array exists instead of one shared \"\\n\" literal");

/// @brief The `'\n'`-terminated parts of ONE kernel: every marker replaced by its block, plus one `'\n'`.
///
/// PART ORDER (which IS the byte order): `[slice0][Block0]["\n"][slice1][Block1]["\n"] ... [tail]`, i.e.
/// `3 * BlockCount + 1` parts -- the pre-F2 splice expressed as data, byte for byte.
///
/// @param Kernel the embedded `.glsl` (still carrying one `//@MAHO_UBO_BLOCK@` per block).
/// @param Blocks the generated `K<Prefix>BlockGlsl` texts, IN MARKER ORDER.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 3u * BlockCount + 1u> MakeStreamingKernelParts(
	std::string_view Kernel, const std::array<std::string_view, BlockCount>& Blocks) noexcept
{
	static_assert(BlockCount <= KNewlineSlots.size(),
		"a kernel splices at most one block per '\\n' slot: more blocks would need more slots, because "
		"reusing one address for two of them is refused as `DuplicatedPart`");

	std::array<FShaderProgramPart, 3u * BlockCount + 1u> Parts{};
	std::size_t Cursor     = 0u;
	std::size_t SearchFrom = 0u;
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		const std::size_t Found = Kernel.find(KShaderBlockMarker, SearchFrom);
		// Unreachable: `CountBlockMarkers(Kernel) == Blocks.size()` is asserted above for every kernel.
		// Clamped instead of left to underflow, so a counting mistake cannot become an out-of-range slice.
		const std::size_t MarkerAt = (Found == std::string_view::npos) ? Kernel.size() : Found;
		Parts[Cursor++] = SourcePart(Kernel.substr(SearchFrom, MarkerAt - SearchFrom));
		// No `Binding`: every storage block bakes its literal slot into its own generated text and a push
		// constant is not descriptor-backed, so the assembler emits no `#undef` / `#define` line -- which
		// is exactly what the pre-F2 splice emitted (nothing).
		Parts[Cursor++] = BlockPart(Blocks[Index]);
		Parts[Cursor++] = SourcePart(NewlineSlot(Index));
		SearchFrom = (MarkerAt >= Kernel.size()) ? Kernel.size() : MarkerAt + KShaderBlockMarker.size();
	}
	Parts[Cursor++] = SourcePart(Kernel.substr(SearchFrom));
	return Parts;
}

/// @brief The text bytes of `Parts`, summed (the part table's own claim about the program's length).
[[nodiscard]] constexpr std::size_t TotalPartBytes(std::span<const FShaderProgramPart> Parts) noexcept
{
	std::size_t Total = 0u;
	for (const FShaderProgramPart& Part : Parts)
	{
		Total += Part.Text.size();
	}
	return Total;
}

/// @brief How many `KShaderBlockMarker` lines the parts of a program still carry. MUST be zero.
///
/// A marker that survives the conversion is a GLSL COMMENT, i.e. legal text, i.e. a block declaration that
/// silently never got spliced -- the one failure mode of this migration that `glslang` would NOT report.
/// Counting it over the PARTS makes it a build-time fact instead of a review habit.
[[nodiscard]] constexpr std::size_t CountLeftoverMarkers(std::span<const FShaderProgramPart> Parts) noexcept
{
	std::size_t Count = 0u;
	for (const FShaderProgramPart& Part : Parts)
	{
		Count += CountShaderBlockMarkers(Part.Text);
	}
	return Count;
}

/// @brief The length the pre-F2 assembly of one kernel produced, derived from its SOURCES.
///
///     version line + prelude + kernel - (marker bytes) + (block bytes + one '\n' each)
///
/// This is the closed form of the old splice, written from the same literals it read. Comparing a part
/// table's `TotalPartBytes` against it at BUILD time proves the `constexpr` conversion dropped no byte and
/// invented none; the Sandbox's byte comparison then proves the same thing about the assembler.
[[nodiscard]] constexpr std::size_t ExpectedProgramBytes(std::string_view Prelude, std::string_view Kernel,
	std::span<const std::string_view> Blocks) noexcept
{
	std::size_t Total = KStreamingVersionLine.size() + Prelude.size() + Kernel.size();
	for (const std::string_view Block : Blocks)
	{
		Total += Block.size() + 1u;
	}
	return Total - Blocks.size() * KShaderBlockMarker.size();
}

// ── `StreamingCore.FeedbackProduce`: the feeder (priority prelude + request output + push constant) ──

/// @brief The feeder's kernel-only parts (no prologue, no prelude).
inline constexpr auto KProduceKernelParts =
	MakeStreamingKernelParts(KStreamingFeedbackProduceGlsl, KProduceBlockSplice);

/// @brief The feeder's program parts: `Preamble` + the priority prelude + the kernel's own parts.
///
/// The prelude is a `SourceText` part, NOT text glued onto the prologue: `#version` stays the first line of
/// the `Preamble` and nothing else, and the quantizer is text this stage composes -- exactly what the
/// per-batch `Prefix` string was, now typed and validated (a second copy of it is refused by identity).
inline constexpr auto KProduceProgramParts = JoinProgramParts(MakePreambleParts(KStreamingVersionLine),
	MakeSourceParts(KStreamingPriorityGlsl), KProduceKernelParts);

/// @brief THE description of the `StreamingCore.FeedbackProduce` compute program.
inline constexpr FShaderProgramDesc KProduceProgramDesc = {
	"StreamingCore.FeedbackProduce", EShaderStageType::Compute, KProduceProgramParts };

static_assert(CheckShaderProgramDesc(KProduceProgramDesc).IsLegal(),
	"`KProduceProgramDesc` must satisfy the F2 assembly contract (Render/ShaderProgramDesc.h): exactly one "
	"`Preamble` carrying the ONE `#version` line, first; every block part carrying its text; the priority "
	"prelude spliced once");
static_assert(KProduceProgramParts.size() == 3u + 3u * KProduceBlockSplice.size(),
	"the feeder's part table must be [preamble][prelude][slice][block]['\\n']... [tail]: the part count is "
	"what proves no text and no block was dropped while the desc replaced the append sequence");
static_assert(CountLeftoverMarkers(KProduceProgramParts) == 0u,
	"no part of the feeder may still carry a '//@MAHO_UBO_BLOCK@' line: a surviving marker is a COMMENT, "
	"i.e. a declaration that silently never got spliced");
static_assert(TotalPartBytes(KProduceProgramParts)
		== ExpectedProgramBytes(KStreamingPriorityGlsl, KStreamingFeedbackProduceGlsl, KProduceBlockSplice),
	"the feeder's parts must carry EXACTLY the bytes the pre-F2 splice produced (including the one '\\n' "
	"after each of its two blocks)");

// ── `StreamingCore.FeedbackCompact`: MurmurMix + open addressing + `atomicCompSwap` ────────────────

/// @brief The compaction kernel's kernel-only parts (no prologue, no prelude).
inline constexpr auto KCompactionKernelParts =
	MakeStreamingKernelParts(KStreamingFeedbackCompactionGlsl, KCompactionBlockSplice);

/// @brief The compaction kernel's program parts: `Preamble` + the priority prelude + its own parts.
inline constexpr auto KCompactionProgramParts = JoinProgramParts(MakePreambleParts(KStreamingVersionLine),
	MakeSourceParts(KStreamingPriorityGlsl), KCompactionKernelParts);

/// @brief THE description of the `StreamingCore.FeedbackCompact` compute program.
inline constexpr FShaderProgramDesc KCompactionProgramDesc = {
	"StreamingCore.FeedbackCompact", EShaderStageType::Compute, KCompactionProgramParts };

static_assert(CheckShaderProgramDesc(KCompactionProgramDesc).IsLegal(),
	"`KCompactionProgramDesc` must satisfy the F2 assembly contract: one `Preamble`, one `#version`, four "
	"block declarations, the priority prelude once");
static_assert(KCompactionProgramParts.size() == 3u + 3u * KCompactionBlockSplice.size(),
	"the compaction kernel's part table must be [preamble][prelude][slice][block]['\\n']... [tail]");
static_assert(CountLeftoverMarkers(KCompactionProgramParts) == 0u,
	"no part of the compaction kernel may still carry a marker line");
static_assert(TotalPartBytes(KCompactionProgramParts)
		== ExpectedProgramBytes(KStreamingPriorityGlsl, KStreamingFeedbackCompactionGlsl,
			KCompactionBlockSplice),
	"the compaction kernel's parts must carry EXACTLY the bytes the pre-F2 splice produced");

// ── `StreamingCore.FeedbackFinalize`: one bucket per thread -> a compact unique array ──────────────

/// @brief The finalize kernel's kernel-only parts (no prologue, no prelude).
inline constexpr auto KFinalizeKernelParts =
	MakeStreamingKernelParts(KStreamingFeedbackFinalizeGlsl, KFinalizeBlockSplice);

/// @brief The finalize kernel's program parts: `Preamble` + the priority prelude + its own parts.
inline constexpr auto KFinalizeProgramParts = JoinProgramParts(MakePreambleParts(KStreamingVersionLine),
	MakeSourceParts(KStreamingPriorityGlsl), KFinalizeKernelParts);

/// @brief THE description of the `StreamingCore.FeedbackFinalize` compute program.
inline constexpr FShaderProgramDesc KFinalizeProgramDesc = {
	"StreamingCore.FeedbackFinalize", EShaderStageType::Compute, KFinalizeProgramParts };

static_assert(CheckShaderProgramDesc(KFinalizeProgramDesc).IsLegal(),
	"`KFinalizeProgramDesc` must satisfy the F2 assembly contract: one `Preamble`, one `#version`, four "
	"block declarations, the priority prelude once");
static_assert(KFinalizeProgramParts.size() == 3u + 3u * KFinalizeBlockSplice.size(),
	"the finalize kernel's part table must be [preamble][prelude][slice][block]['\\n']... [tail]");
static_assert(CountLeftoverMarkers(KFinalizeProgramParts) == 0u,
	"no part of the finalize kernel may still carry a marker line");
static_assert(TotalPartBytes(KFinalizeProgramParts)
		== ExpectedProgramBytes(KStreamingPriorityGlsl, KStreamingFeedbackFinalizeGlsl, KFinalizeBlockSplice),
	"the finalize kernel's parts must carry EXACTLY the bytes the pre-F2 splice produced");

// ── `StreamingCore.InstanceScatter`: the B5 delta scatter (NO priority prelude) ────────────────────
//
// This is the one kernel of the plugin that does NOT compose the priority quantizer: the pre-F2 module
// assembled it as `std::string("#version 450\n") + BuildKernelSource(...)`, with no `Prefix`. A desc is
// what keeps that asymmetry EXPRESSIBLE instead of accidental -- the prelude is simply not a part.

/// @brief The scatter kernel's kernel-only parts (no prologue: five blocks, five `'\n'` slots).
inline constexpr auto KScatterKernelParts =
	MakeStreamingKernelParts(KInstanceScatterGlsl, KScatterBlockSplice);

/// @brief The scatter kernel's program parts: `Preamble` + its own parts -- and NO priority prelude.
inline constexpr auto KScatterProgramParts =
	JoinProgramParts(MakePreambleParts(KStreamingVersionLine), KScatterKernelParts);

/// @brief THE description of the `StreamingCore.InstanceScatter` compute program.
inline constexpr FShaderProgramDesc KScatterProgramDesc = {
	"StreamingCore.InstanceScatter", EShaderStageType::Compute, KScatterProgramParts };

static_assert(CheckShaderProgramDesc(KScatterProgramDesc).IsLegal(),
	"`KScatterProgramDesc` must satisfy the F2 assembly contract: one `Preamble`, one `#version`, five "
	"block declarations, no prelude");
static_assert(KScatterProgramParts.size() == 2u + 3u * KScatterBlockSplice.size(),
	"the scatter kernel's part table must be [preamble][slice][block]['\\n']... [tail] -- one part FEWER "
	"than the three feedback kernels, because it composes no priority prelude");
static_assert(CountLeftoverMarkers(KScatterProgramParts) == 0u,
	"no part of the scatter kernel may still carry a marker line");
static_assert(TotalPartBytes(KScatterProgramParts)
		== ExpectedProgramBytes(std::string_view{}, KInstanceScatterGlsl, KScatterBlockSplice),
	"the scatter kernel's parts must carry EXACTLY the bytes the pre-F2 splice produced (empty prelude, "
	"five blocks, five trailing '\\n')");

// The longest splice list this plugin has must still fit the newline table, so a sixth block fails the
// build instead of silently reusing a slot address.
static_assert(KScatterBlockSplice.size() <= KNewlineSlots.size(),
	"the longest splice list must still fit `KNewlineSlots`: a sixth block would need a sixth slot (see "
	"`MakeStreamingKernelParts`)");

// ── **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of the four kernels, the oracle of the reconciliation ──
//
// Verbatim transcriptions of the four lines `StreamingCoreModule.cpp` used to run (including the `Prefix`
// string, which was shared by exactly the three feedback kernels). Their ONLY caller is
// `Samples/Sandbox/Private/B5_StreamingCoreTests.h`, which asserts that `AssembleShaderProgram(<desc>)`
// and these produce the SAME length, the SAME bytes and the SAME SHA-256 digest.
//
// Removal criterion: the batch that deletes the marker lines deletes these four functions, the
// `BuildKernelSourceLegacy` they call and the marker constants.

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of the feeder kernel.
[[nodiscard]] inline std::string BuildProduceKernelSourceLegacy()
{
	const std::string Prefix = std::string("#version 450\n") + KStreamingPriorityGlsl;
	return Prefix + BuildKernelSourceLegacy(KStreamingFeedbackProduceGlsl, KProduceBlockSplice);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of the compaction kernel.
[[nodiscard]] inline std::string BuildCompactionKernelSourceLegacy()
{
	const std::string Prefix = std::string("#version 450\n") + KStreamingPriorityGlsl;
	return Prefix + BuildKernelSourceLegacy(KStreamingFeedbackCompactionGlsl, KCompactionBlockSplice);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of the finalize kernel.
[[nodiscard]] inline std::string BuildFinalizeKernelSourceLegacy()
{
	const std::string Prefix = std::string("#version 450\n") + KStreamingPriorityGlsl;
	return Prefix + BuildKernelSourceLegacy(KStreamingFeedbackFinalizeGlsl, KFinalizeBlockSplice);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of the scatter kernel (no priority prefix).
[[nodiscard]] inline std::string BuildScatterKernelSourceLegacy()
{
	return std::string("#version 450\n")
		+ BuildKernelSourceLegacy(KInstanceScatterGlsl, KScatterBlockSplice);
}

} // namespace StreamingCoreDetail

} // namespace Maho