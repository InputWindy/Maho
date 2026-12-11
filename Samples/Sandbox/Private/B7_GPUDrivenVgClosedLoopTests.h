/// @file
/// @brief ACCEPTANCE SUITE for B7 / F2 -- the Wave 2B / W2B.4 virtual-geometry CLOSED LOOP migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md`, G4 / F2).
///
/// ## What this batch migrated (and what this suite therefore pins)
///
/// `GPUDrivenVgClosedLoop.cpp` used to assemble every kernel with ONE hand-written append sequence plus a
/// marker search:
///
///     std::string Source;
///     Source.append("#version 450\n");                       // the caller owned the prologue
///     Source.append(Prologue);                               // ... and the variant's defines
///     Source.append(Body);                                   // ... and the body
///     Detail::SpliceBlockMarkers(Source, Blocks);            // a TEXT SEARCH decided where blocks go
///
/// Six compile points (`EnsureProgrammableRasterPipelines` twice, `EnsureClusterBatchPipelines` twice,
/// `EnsureSwDepthExtractPipeline`, `EnsureShadingBinPipelines`) assembled NINE variants out of FIVE bodies.
/// Each of them is now ONE `FShaderProgramDesc` declared in `GPUDrivenVgClosedLoopShaders.h` and walked by
/// the renderer's ONE assembler:
///
/// | # | variant                                    | desc / builder |
/// |---|---|---|
/// | 1 | `GPUDriven.ProgrammableRaster`             | `KProgrammableRasterProgramDesc` (opaque, no prologue) |
/// | 2 | `GPUDriven.ProgrammableRaster.Masked`      | `KProgrammableRasterMaskedProgramDesc` (`#define GD_ALPHA_MASK 1`) |
/// | 3 | `GPUDriven.ClusterBatch`                   | `KClusterBatchPushProgramDesc` |
/// | 4 | `GPUDriven.ClusterBatch.Args`              | `KClusterBatchArgsProgramDesc` |
/// | 5 | `GPUDriven.SwDepthExtract`                 | `KSwDepthExtractProgramDesc` |
/// | 6-9 | `GPUDriven.ShadingBin` pass 0..3         | `BuildVgClosedLoopShadingBinProgram(Pass)` (run-time `#define`s) |
///
/// ## Contract of this header (the "one batch, one test file" rhythm of B5 / B6)
///
///   1. It is the ONLY test header of this batch. `Samples/Sandbox/Private/Main.cpp` includes it after the
///      `Expect(bool, const char*)` primitive is declared and calls `RunB7GPUDrivenVgClosedLoopAssemblyTests()`
///      once. Nothing else here is wired.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the shader text these programs compile is exactly the text they
///      compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: `BuildVgClosedLoopShaderLegacy()` is the PRE-F2 assembly of the very same
///      kernels, kept verbatim in `GPUDrivenVgClosedLoopShaders.h` and marked `DIAGNOSTIC-ONLY`. Every
///      variant is compared by LENGTH, by BYTES and by SHA-256, so a byte of drift in any part, in a block's
///      position or in a prologue fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two empty
///      strings.
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on, so this
/// batch adds no new SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128 collision
/// resistance for a reconciliation, and it is never the only evidence: the full bytes are compared as well,
/// so a (hypothetical) digest collision cannot make this suite pass.
///
/// ## The byte this suite exists for
///
/// `Detail::SpliceBlockMarkers` replaces the marker with `[the generated declaration]` and NOTHING else: the
/// `'\n'` that terminated the marker line survives in the body and becomes the terminator of the
/// declaration. `MakeMarkedProgramParts` reproduces exactly that by keeping the marker's trailing `'\n'` in
/// the next slice -- so the assembled bytes are identical, with no `#undef` / `#define GD_UBO_BINDING` pair
/// anywhere (every block here bakes a literal `binding` into its own `.block`, or is a push constant).
#pragma once

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

// INCLUDE ORDER: `GPUDrivenShaders.h` FIRST. The second header consumes that one's `FBlockSplice`, its
// per-body block manifests (`K...ShaderBodyBlocks`) and `SpliceBlockMarkers` -- the oracle below is the
// pre-F2 splice and therefore needs them. (The plugin header includes `GPUDrivenShaders.h` itself as well,
// so a translation unit that reversed these two lines still compiles; this suite states the order the
// production translation unit uses, and a reversal here would be a silent difference in what is tested.)
#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenShaders.h"
#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenVgClosedLoopShaders.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxB7VgClosedLoop
{

// The assembly contract's own names (`Render/ShaderProgramDesc.h`), then the kernels'. Aliases, not `using
// namespace`: this header is included into `Main.cpp`'s TU and must not import anything into it.
using Maho::AppendMarkedProgramParts;
using Maho::AssembleShaderProgram;
using Maho::CheckShaderProgramDesc;
using Maho::CountShaderBlockMarkers;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::KShaderBlockMarker;
using Maho::PreamblePart;

/// The five kernels + the module that compiles them (the plugin's private detail namespace).
namespace VG = Maho::GPUDriven::Detail;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// run-time string could not appear here at all. The plugin's own header pins the same descs; this suite pins
// them again, independently, which is what catches a desc edited in the header without the suite noticing.

static_assert(CheckShaderProgramDesc(VG::KProgrammableRasterProgramDesc).IsLegal(),
	"B7: `GPUDriven.ProgrammableRaster` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(VG::KProgrammableRasterMaskedProgramDesc).IsLegal(),
	"B7: `GPUDriven.ProgrammableRaster.Masked` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(VG::KClusterBatchPushProgramDesc).IsLegal(),
	"B7: `GPUDriven.ClusterBatch` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(VG::KClusterBatchArgsProgramDesc).IsLegal(),
	"B7: `GPUDriven.ClusterBatch.Args` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(VG::KSwDepthExtractProgramDesc).IsLegal(),
	"B7: `GPUDriven.SwDepthExtract` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(VG::KShadingBinPass0ProgramDesc).IsLegal(),
	"B7: `GPUDriven.ShadingBin` (pass 0) must satisfy the assembly contract at BUILD time");

// The variant count is the batch's own arithmetic: FIVE bodies, NINE compiled variants, SIX compile points.
// A desc table of `2 * blocks + 2` parts is the shape `[Preamble][slice][block]...[tail]`.
static_assert(VG::KProgrammableRasterProgramParts.size() == 8u
		&& VG::KProgrammableRasterMaskedProgramParts.size() == 8u
		&& VG::KClusterBatchPushProgramParts.size() == 6u
		&& VG::KClusterBatchArgsProgramParts.size() == 6u
		&& VG::KSwDepthExtractProgramParts.size() == 6u
		&& VG::KShadingBinPass0ProgramParts.size() == 12u,
	"B7: the six static descs are [Preamble] + one [slice][block] pair per declaration + [tail] -- 8, 8, 6, "
	"6, 6 and 12 parts");

// The bodies are FRAGMENTS (no `#version` of their own) and their markers are the SHARED token, one per
// declaration: the two facts the descs above are built from.
static_assert(CountVersionDirectives(VG::KProgrammableRasterShaderBody) == 0u
		&& CountVersionDirectives(VG::KClusterBatchPushShaderBody) == 0u
		&& CountVersionDirectives(VG::KClusterBatchArgsShaderBody) == 0u
		&& CountVersionDirectives(VG::KSwDepthExtractShaderBody) == 0u
		&& CountVersionDirectives(VG::KShadingBinShaderBody) == 0u,
	"B7: none of the five bodies carries a `#version` -- the directive is the Preamble part's, and glslang "
	"accepts it only as the stage's first token");
static_assert(CountShaderBlockMarkers(VG::KProgrammableRasterShaderBody) == 3u
		&& CountShaderBlockMarkers(VG::KClusterBatchPushShaderBody) == 2u
		&& CountShaderBlockMarkers(VG::KClusterBatchArgsShaderBody) == 2u
		&& CountShaderBlockMarkers(VG::KSwDepthExtractShaderBody) == 2u
		&& CountShaderBlockMarkers(VG::KShadingBinShaderBody) == 5u,
	"B7: one SHARED '//@MAHO_UBO_BLOCK@' marker per generated declaration -- 3, 2, 2, 2 and 5");

// The variant rule of the four binning passes, proven at BUILD time: RESERVE (1) and VALIDATE (3) run ONE
// 256-thread workgroup (deterministic prefix sum), COUNT (0) and SCATTER (2) walk at 64.
static_assert(VG::VgClosedLoopShadingBinGroupSize(0u) == 64u
		&& VG::VgClosedLoopShadingBinGroupSize(1u) == 256u
		&& VG::VgClosedLoopShadingBinGroupSize(2u) == 64u
		&& VG::VgClosedLoopShadingBinGroupSize(3u) == 256u,
	"B7: the binning pass -> workgroup-width rule is 64 / 256 / 64 / 256");

static_assert(FirstLineOf(VG::KShadingBinPass0Preamble) == "#version 450"
		&& FirstLineOf(VG::KProgrammableRasterMaskedPreamble) == "#version 450",
	"B7: both `Preamble` literals start with the directive -- a `#define` above it is illegal GLSL");

namespace B7VgClosedLoopDetail
{

/// @brief The ONE line that opens every assembled kernel here (`#version` must be the stage's first token).
inline constexpr std::string_view KVersionLine = "#version 450\n";

/// @brief The MASKED variant's define, as the pre-F2 `.cpp` spelled it.
inline constexpr std::string_view KAlphaMaskDefine = "#define GD_ALPHA_MASK 1\n";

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

/// @brief SHA-256 (FIPS 180-4) of `Text`, through the engine's own content hasher (see the file header).
[[nodiscard]] inline FMaterialHash128 DigestOf(std::string_view Text)
{
	FMaterialHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize128();
}

/// @brief `"<Prefix>: <What>"` -- the label of one assertion, so a failure names the KERNEL and the fact.
[[nodiscard]] inline std::string Label(std::string_view Prefix, std::string_view What)
{
	std::string Text(Prefix);
	Text.append(": ");
	Text.append(What);
	return Text;
}

/// @brief How many `BlockDeclaration` parts `Desc` carries -- the assembler's only block concept.
[[nodiscard]] inline std::size_t CountBlockParts(const FShaderProgramDesc& Desc)
{
	std::size_t Blocks = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++Blocks;
		}
	}
	return Blocks;
}

/// @brief How many of them carry a macro slot token (ZERO here: every block bakes its own `binding`).
[[nodiscard]] inline std::size_t CountBoundBlockParts(const FShaderProgramDesc& Desc)
{
	std::size_t Bound = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration && !Part.Binding.empty())
		{
			++Bound;
		}
	}
	return Bound;
}

/// @brief The number of BYTES `Desc.Parts` contributes to the assembly (the pre-`#undef`/`#define` sum).
[[nodiscard]] inline std::size_t SumOfPartBytes(const FShaderProgramDesc& Desc)
{
	std::size_t Total = 0u;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		Total += Part.Text.size();
	}
	return Total;
}

/// @brief `Desc.Parts` concatenated BY HAND -- the spec of what the assembler may do with a binding-free list.
[[nodiscard]] inline std::string HandJoinedParts(const FShaderProgramDesc& Desc)
{
	std::string Text;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		Text.append(Part.Text);
	}
	return Text;
}

/// @brief The facts that hold for the ASSEMBLED kernel, desc or not.
///
/// These are the production results the batch exists for: a marker that survived into the source would reach
/// glslang as a comment (i.e. a kernel reading a push constant that was never declared), a second `#version`
/// is not even legal GLSL, and a `#undef GD_UBO_BINDING` line would mean a block part claimed a `std140` slot
/// none of these kernels has.
inline void ExpectAssembledShape(std::string_view Prefix, std::string_view Assembled)
{
	Expect(Assembled.starts_with(KVersionLine),
		Label(Prefix, "the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		Label(Prefix, "exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		Label(Prefix, "ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		Label(Prefix, "no 'GD_UBO_BINDING' macro line at all -- every block of these kernels bakes a literal "
			"`binding` into its own `.block`, or is a push constant").c_str());
	Expect(CountOccurrencesOf(Assembled, "void main(") >= 1u,
		Label(Prefix, "the kernel still declares its entry point ('void main(') -- the body was not truncated")
			.c_str());
}

/// @brief The reconciliation of ONE variant: the desc bytes vs its retained `DIAGNOSTIC-ONLY` oracle.
///
/// `Prefix` names the program so a failure is a diagnosis and not "some virtual-geometry shader":
///   1. the desc satisfies the assembly contract (at run time too, on the very object the module passes);
///   2. the assembled bytes ARE `AssembleShaderProgram(Desc)` -- there is no second assembly path;
///   3. the digest is FED (a reconciliation of two empty strings would also "agree");
///   4. the two paths produce the same LENGTH, the same BYTES (HARD) and the same SHA-256 (HARD, printed);
///   5. the prologue / `#version` / zero-marker / content facts of `ExpectAssembledShape`;
///   6. the PARTS' byte sum IS the assembled length -- the property that proves the assembler inserted no
///      macro line, i.e. that no block part was given a `Binding` by mistake;
///   7. the desc declares exactly `ExpectedBlockParts` blocks, none of them bound;
///   8. the desc's parts concatenated BY HAND equal the assembler's output.
///
/// @param InOutReconciled incremented once: the runner asserts the TOTAL is the batch's nine variants, so a
///        variant that silently stopped being reconciled cannot pass.
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy, std::size_t ExpectedBlockParts,
	std::size_t& InOutReconciled)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B7] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		Label(Prefix, "the desc satisfies the assembly contract").c_str());
	Expect(Desc.Stage == EShaderStageType::Compute,
		Label(Prefix, "the desc compiles as a COMPUTE stage").c_str());
	Expect(Desc.Defines.empty(),
		Label(Prefix, "the desc fills no `Defines` -- the field is reserved and REFUSED, never ignored").c_str());
	Expect(!Desc.Parts.empty() && Desc.Parts[0u].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0u].Text.starts_with(KVersionLine),
		Label(Prefix, "part 0 IS the `Preamble`, and it starts with '#version 450'").c_str());
	Expect(Assembled == std::string_view{ AssembleShaderProgram(Desc) },
		Label(Prefix, "the production path IS the assembler -- it hand-appends nothing").c_str());
	Expect(AssembledDigest.IsValid(),
		Label(Prefix, "the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty() && !Legacy.empty(),
		Label(Prefix, "neither source is empty (the facts below would hold for \"\")").c_str());
	Expect(Assembled.size() == Legacy.size(),
		Label(Prefix, "the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		Label(Prefix, "HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source").c_str());
	Expect(AssembledDigest == LegacyDigest,
		Label(Prefix, "HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(CountOccurrencesOf(Legacy, KShaderBlockMarker) == 0u,
		Label(Prefix, "ZERO leftover markers in the ORACLE too (both paths consumed every one)").c_str());

	ExpectAssembledShape(Prefix, Assembled);

	Expect(SumOfPartBytes(Desc) == Assembled.size(),
		Label(Prefix, "the parts' byte sum IS the assembled length -- the assembler inserted no `#undef` / "
			"`#define` line").c_str());
	Expect(CountBlockParts(Desc) == ExpectedBlockParts && CountBoundBlockParts(Desc) == 0u,
		Label(Prefix, "the desc declares the expected number of block parts and NONE carries a slot token")
			.c_str());
	// The explicit `std::string_view` conversion keeps the comparison a pure `string_view`/`string_view`
	// one (the temporary lives to the end of this full expression, so the view is never dangling).
	Expect(std::string_view{ HandJoinedParts(Desc) } == Assembled,
		Label(Prefix, "the desc's parts concatenated BY HAND equal the assembler's output -- no reordering, "
			"no inserted line").c_str());

	++InOutReconciled;
}

/// @brief The shape every one of these descs must have: `[Preamble]` + alternating `[slice][block]` + tail.
inline void ExpectDescShape(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view ExpectedId, std::size_t ExpectedBlocks)
{
	Expect(Desc.Id == ExpectedId,
		Label(Prefix, "the desc carries its stable program Id").c_str());
	Expect(Desc.Parts.size() == 2u * ExpectedBlocks + 2u,
		Label(Prefix, "the part count is [Preamble] + one [slice][block] pair per declaration + [tail]")
			.c_str());
	Expect(Desc.Parts[0u].Binding.empty() && Desc.Parts[0u].BindingMacro.empty(),
		Label(Prefix, "the `Preamble` carries no `Binding` / `BindingMacro`").c_str());

	// The alternation IS the byte order: index 1 is the first body slice, index 2 its declaration, and so on,
	// with a trailing `SourceText` (the body's tail, which still holds `main`).
	bool bAlternates = true;
	bool bBlocksCarryDeclaration = true;
	bool bNoMarkerInParts           = true;
	for (std::size_t Index = 0u; Index < Desc.Parts.size(); ++Index)
	{
		const FShaderProgramPart& Part = Desc.Parts[Index];
		if (Index > 0u)
		{
			const bool bWantBlock = ((Index % 2u) == 0u);
			bAlternates = bAlternates
				&& Part.Type == (bWantBlock ? EShaderProgramPartType::BlockDeclaration
											: EShaderProgramPartType::SourceText);
		}
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			bBlocksCarryDeclaration = bBlocksCarryDeclaration && !Part.Text.empty()
				&& Part.Binding.empty() && Part.BindingMacro.empty();
		}
		bNoMarkerInParts = bNoMarkerInParts && CountOccurrencesOf(Part.Text, KShaderBlockMarker) == 0u;
	}
	Expect(bAlternates,
		Label(Prefix, "the parts alternate SourceText / BlockDeclaration after the `Preamble`").c_str());
	Expect(bBlocksCarryDeclaration,
		Label(Prefix, "every block part carries the generated DECLARATION and no slot token").c_str());
	Expect(bNoMarkerInParts,
		Label(Prefix, "no part carries the marker it replaced").c_str());

	Expect(Desc.Parts.back().Type == EShaderProgramPartType::SourceText
			&& CountOccurrencesOf(Desc.Parts.back().Text, "void main(") >= 1u,
		Label(Prefix, "the last part is the body's tail and still holds 'void main('").c_str());

	// The bodies all begin with a newline (the `.glsl` files do), so the FIRST slice starts with it: the
	// marker's neighbours are exact, which is why the assembled bytes equal the old in-place splice.
	Expect(Desc.Parts[1u].Text.starts_with("\n"),
		Label(Prefix, "the first body slice starts with the '\\n' the body itself begins with").c_str());
}

} // namespace B7VgClosedLoopDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The five STATIC variants -- each desc vs its retained `DIAGNOSTIC-ONLY` oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Variants 1-5: the programmable raster (opaque + masked), the cluster batch (push + trim) and the
///        SW depth extract. Returns the number of variants reconciled (always 5).
[[nodiscard]] inline std::size_t TestB7StaticKernels(std::size_t& InOutReconciled)
{
	using B7VgClosedLoopDetail::CountOccurrencesOf;
	using B7VgClosedLoopDetail::ExpectReconciled;
	using B7VgClosedLoopDetail::KAlphaMaskDefine;
	using B7VgClosedLoopDetail::KVersionLine;

	// A1: the OPAQUE programmable raster -- the largest kernel of the batch (WPO displacement, the masked
	// alpha clip and the packed `atomicMax` record), and the one whose body carries THREE declarations.
	const std::string RasterDesc = AssembleShaderProgram(VG::KProgrammableRasterProgramDesc);
	const std::string RasterLegacy = VG::BuildVgClosedLoopShaderLegacy({}, VG::KProgrammableRasterShaderBody,
		VG::KProgrammableRasterShaderBodyBlocks);
	ExpectReconciled("B7.A1 GPUDriven.ProgrammableRaster", VG::KProgrammableRasterProgramDesc, RasterDesc,
		RasterLegacy, 3u, InOutReconciled);

	// A2: the MASKED variant -- the SAME body and the SAME three declarations behind one `#define`.
	const std::string MaskedDesc = AssembleShaderProgram(VG::KProgrammableRasterMaskedProgramDesc);
	const std::string MaskedLegacy = VG::BuildVgClosedLoopShaderLegacy(KAlphaMaskDefine,
		VG::KProgrammableRasterShaderBody, VG::KProgrammableRasterShaderBodyBlocks);
	ExpectReconciled("B7.A2 GPUDriven.ProgrammableRaster.Masked",
		VG::KProgrammableRasterMaskedProgramDesc, MaskedDesc, MaskedLegacy, 3u, InOutReconciled);

	// A3: the push pass, A4: the trim pass -- ONE bidirectional buffer each, plus their push range.
	const std::string PushDesc = AssembleShaderProgram(VG::KClusterBatchPushProgramDesc);
	const std::string PushLegacy = VG::BuildVgClosedLoopShaderLegacy({}, VG::KClusterBatchPushShaderBody,
		VG::KClusterBatchPushShaderBodyBlocks);
	ExpectReconciled("B7.A3 GPUDriven.ClusterBatch", VG::KClusterBatchPushProgramDesc, PushDesc, PushLegacy,
		2u, InOutReconciled);

	const std::string ArgsDesc = AssembleShaderProgram(VG::KClusterBatchArgsProgramDesc);
	const std::string ArgsLegacy = VG::BuildVgClosedLoopShaderLegacy({}, VG::KClusterBatchArgsShaderBody,
		VG::KClusterBatchArgsShaderBodyBlocks);
	ExpectReconciled("B7.A4 GPUDriven.ClusterBatch.Args", VG::KClusterBatchArgsProgramDesc, ArgsDesc,
		ArgsLegacy, 2u, InOutReconciled);

	// A5: the SW depth extract -- the READ-ONLY `VisBuffer64` declaration plus its push range.
	const std::string DepthDesc = AssembleShaderProgram(VG::KSwDepthExtractProgramDesc);
	const std::string DepthLegacy = VG::BuildVgClosedLoopShaderLegacy({}, VG::KSwDepthExtractShaderBody,
		VG::KSwDepthExtractShaderBodyBlocks);
	ExpectReconciled("B7.A5 GPUDriven.SwDepthExtract", VG::KSwDepthExtractProgramDesc, DepthDesc, DepthLegacy,
		2u, InOutReconciled);

	// A6: the MASKED variant differs from the opaque one by EXACTLY the define, inserted directly below the
	// directive -- not by a second `#version`, not by a re-spliced body.
	const std::string MaskedExpected = std::string(KVersionLine) + std::string(KAlphaMaskDefine)
		+ RasterDesc.substr(KVersionLine.size());
	Expect(MaskedDesc == MaskedExpected,
		"B7.A6: the MASKED source is the opaque source with '#define GD_ALPHA_MASK 1' inserted directly "
		"below the directive -- one define, no other byte");
	Expect(RasterDesc != MaskedDesc,
		"B7.A7: the two raster variants are different sources (the define really takes effect)");
	Expect(CountOccurrencesOf(MaskedDesc, KAlphaMaskDefine) == 1u
			&& CountOccurrencesOf(RasterDesc, KAlphaMaskDefine) == 0u,
		"B7.A8: the define appears EXACTLY ONCE, and only in the MASKED variant");

	// A9: every generated declaration of every variant landed EXACTLY once, at the position its marker held.
	Expect(CountOccurrencesOf(RasterDesc, std::string_view{ VG::KVisBuffer64BlockGlsl }) == 1u
			&& CountOccurrencesOf(RasterDesc, std::string_view{ VG::KRasterCountersBlockGlsl }) == 1u
			&& CountOccurrencesOf(RasterDesc, std::string_view{ VG::KRasterPushBlockGlsl }) == 1u,
		"B7.A9: the programmable raster's three declarations (the 64-bit target, the counters and the push "
		"range) each land exactly once");
	Expect(CountOccurrencesOf(PushDesc, std::string_view{ VG::KClusterBatchPushBufferBlockGlsl }) == 1u
			&& CountOccurrencesOf(PushDesc, std::string_view{ VG::KClusterBatchPushBlockGlsl }) == 1u
			&& CountOccurrencesOf(ArgsDesc, std::string_view{ VG::KClusterBatchArgsBufferBlockGlsl }) == 1u
			&& CountOccurrencesOf(ArgsDesc, std::string_view{ VG::KClusterBatchArgsPushBlockGlsl }) == 1u,
		"B7.A10: the two cluster-batch passes each declare their batch buffer and their push range exactly "
		"once");
	Expect(CountOccurrencesOf(DepthDesc, std::string_view{ VG::KVisBuffer64RoBlockGlsl }) == 1u
			&& CountOccurrencesOf(DepthDesc, std::string_view{ VG::KSwDepthPushBlockGlsl }) == 1u,
		"B7.A11: the depth extract declares the READ-ONLY visibility buffer and its push range exactly once");

	// A12: ... and the depth extract must NOT carry the READ/WRITE 64-bit declaration the rasterisers use:
	// the two are different `.block` files precisely so one buffer seen by four kernels stays two texts.
	Expect(CountOccurrencesOf(DepthDesc, std::string_view{ VG::KVisBuffer64BlockGlsl }) == 0u,
		"B7.A12: the depth extract carries the read-only declaration only -- never the writers' one");

	// A13: the rasteriser's `#extension`s (needed by the 64-bit atomics) stay ABOVE the declaration that uses
	// them: the splice position is load-bearing, and an `#extension` below it is too late for glslang.
	const std::size_t ExtensionAt = RasterDesc.find("#extension GL_EXT_shader_atomic_int64");
	const std::size_t VisBufferAt = RasterDesc.find(std::string_view{ VG::KVisBuffer64BlockGlsl });
	Expect(ExtensionAt != std::string::npos && VisBufferAt != std::string::npos && ExtensionAt < VisBufferAt,
		"B7.A13: the two `#extension` lines precede the 64-bit declaration they enable");
	// A14: the directive is the FIRST line and the body's own leading blank line follows it directly -- the
	// `#extension`s are the first non-preprocessor-looking tokens of the stage, exactly as the `.glsl` has
	// them (the body begins with a newline, so the assembled prefix is `#version 450\n` + `\n#extension`).
	Expect(RasterDesc.starts_with(std::string(KVersionLine) + "\n#extension"),
		"B7.A14: the directive is followed by the body's first line immediately -- no define was wedged in");

	return 5u;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The FOUR shading-bin passes -- the only variants whose prologue carries a RUN-TIME number
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The pre-F2 prologue, re-spelled here (the ORACLE for the run-time `#define`s).
///
/// It is deliberately NOT `MakeVgClosedLoopShadingBinPrologue`: the point of an oracle is to be written
/// independently of the code under test, so a changed format (a missing `'\n'`, a reordered define) fails
/// before the byte comparison below.
[[nodiscard]] inline std::string OracleShadingBinPrologue(std::uint32_t Pass, std::uint32_t GroupSize)
{
	std::string Prologue;
	Prologue.append("#define GD_BIN_PASS ");
	Prologue.append(std::to_string(Pass));
	Prologue.append("\n");
	Prologue.append("#define GD_BIN_GROUP_SIZE ");
	Prologue.append(std::to_string(GroupSize));
	Prologue.append("\n");
	return Prologue;
}

/// @brief Variants 6-9: `GPUDriven.ShadingBin` pass 0..3. Returns the number reconciled (always 4).
[[nodiscard]] inline std::size_t TestB7ShadingBinVariants(std::size_t& InOutReconciled)
{
	using B7VgClosedLoopDetail::CountOccurrencesOf;
	using B7VgClosedLoopDetail::DigestOf;
	using B7VgClosedLoopDetail::ExpectReconciled;
	using B7VgClosedLoopDetail::KVersionLine;

	std::array<FMaterialHash128, 4u> Digests{};

	for (std::uint32_t Pass = 0u; Pass < 4u; ++Pass)
	{
		// The rule, re-spelled independently of `VgClosedLoopShadingBinGroupSize`.
		const std::uint32_t ExpectedGroupSize = ((Pass == 1u) || (Pass == 3u)) ? 256u : 64u;
		Expect(VG::VgClosedLoopShadingBinGroupSize(Pass) == ExpectedGroupSize,
			(std::string("B7.B: pass ") + std::to_string(Pass)
				+ " runs at the workgroup width the four-pass binning requires (64/256/64/256)")
				.c_str());

		const std::string OraclePrologue = OracleShadingBinPrologue(Pass, ExpectedGroupSize);
		const std::string Prologue       = VG::MakeVgClosedLoopShadingBinPrologue(Pass);
		Expect(Prologue == OraclePrologue,
			(std::string("B7.B: pass ") + std::to_string(Pass)
				+ " builds the SAME two `#define`s the pre-F2 builder wrote, byte for byte").c_str());

		// The desc the run-time builder assembles: `[Preamble = directive + prologue][the body's parts]`.
		// Building it here is what makes the reconciliation a DESC test, not only a string test. The
		// `Preamble` text is a NAMED local on purpose: `FShaderProgramPart::Text` is a `string_view`, so a
		// part pointing at a temporary would be read after that temporary died.
		const std::string BinPreamble = std::string(KVersionLine) + OraclePrologue;
		std::vector<FShaderProgramPart> Parts;
		Parts.reserve(1u + 2u * VG::KShadingBinProgramBlockParts.size() + 1u);
		Parts.push_back(PreamblePart(BinPreamble));
		AppendMarkedProgramParts(Parts, VG::KShadingBinShaderBody, VG::KShadingBinProgramBlockParts, false);
		const FShaderProgramDesc BinDesc{ VG::KShadingBinProgramId, EShaderStageType::Compute, Parts };

		const std::string BinAssembled = VG::BuildVgClosedLoopShadingBinProgram(Pass);
		const std::string BinLegacy = VG::BuildVgClosedLoopShaderLegacy(OraclePrologue,
			VG::KShadingBinShaderBody, VG::KShadingBinShaderBodyBlocks);

		const std::string Prefix = std::string("B7.B") + std::to_string(Pass + 1u) + " GPUDriven.ShadingBin pass "
			+ std::to_string(Pass);
		ExpectReconciled(Prefix, BinDesc, BinAssembled, BinLegacy, 5u, InOutReconciled);

		// The variant really is the variant: the pass index and the width are in the source, exactly once.
		Expect(CountOccurrencesOf(BinAssembled,
				   std::string("#define GD_BIN_PASS ") + std::to_string(Pass) + "\n") == 1u,
			(std::string("B7.B: pass ") + std::to_string(Pass) + " carries its own 'GD_BIN_PASS "
				+ std::to_string(Pass) + "'").c_str());
		Expect(CountOccurrencesOf(BinAssembled,
				   std::string("#define GD_BIN_GROUP_SIZE ") + std::to_string(ExpectedGroupSize) + "\n") == 1u,
			(std::string("B7.B: pass ") + std::to_string(Pass) + " carries 'GD_BIN_GROUP_SIZE "
				+ std::to_string(ExpectedGroupSize) + "'").c_str());

		// The five declarations of the binning kernel, each exactly once.
		Expect(CountOccurrencesOf(BinAssembled, std::string_view{ VG::KShadingBinsBlockGlsl }) == 1u
				&& CountOccurrencesOf(BinAssembled, std::string_view{ VG::KShadingBinArgsBlockGlsl }) == 1u
				&& CountOccurrencesOf(BinAssembled, std::string_view{ VG::KCompactElementsBlockGlsl }) == 1u
				&& CountOccurrencesOf(BinAssembled, std::string_view{ VG::KBinCountersBlockGlsl }) == 1u
				&& CountOccurrencesOf(BinAssembled, std::string_view{ VG::KShadeBinPushBlockGlsl }) == 1u,
			(std::string("B7.B: pass ") + std::to_string(Pass) + " splices all five declarations exactly once")
				.c_str());

		Digests[Pass] = DigestOf(BinAssembled);
	}

	// B5: pass 0 is the variant whose prologue is ALSO a `constexpr` literal, so the run-time builder and the
	// static desc must produce the same bytes -- that is what keeps the desc table honest for the other three.
	Expect(VG::BuildVgClosedLoopShadingBinProgram(0u)
			== AssembleShaderProgram(VG::KShadingBinPass0ProgramDesc),
		"B7.B5: the run-time builder's PASS 0 is byte-identical to the static `KShadingBinPass0ProgramDesc`");
	const std::string Pass0Prologue = VG::MakeVgClosedLoopShadingBinPrologue(0u);
	const std::string_view Pass0PreambleTail =
		std::string_view{ VG::KShadingBinPass0Preamble }.substr(KVersionLine.size());
	Expect(std::string_view{ Pass0Prologue } == Pass0PreambleTail,
		"B7.B6: ... and its prologue is the static literal's text below the directive");

	// B7: the four passes are FOUR DIFFERENT sources. A desc that dropped a define would collapse two of them
	// into one source -- and a pipeline bound to the wrong pass would then be a silent no-op.
	bool bAllDistinct = true;
	for (std::size_t Left = 0u; Left < Digests.size(); ++Left)
	{
		bAllDistinct = bAllDistinct && Digests[Left].IsValid();
		for (std::size_t Right = Left + 1u; Right < Digests.size(); ++Right)
		{
			bAllDistinct = bAllDistinct && Digests[Left] != Digests[Right];
		}
	}
	Expect(bAllDistinct,
		"B7.B7: the FOUR binning passes hash to four DISTINCT digests -- each pass really is its own stage");

	return 4u;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. What the descs SAY -- the part tables, the Ids and the stage
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The shape of all six static descs, stated as data (`[Preamble]` + alternating slices/blocks).
inline void TestB7ProgramShapes()
{
	using B7VgClosedLoopDetail::ExpectDescShape;

	ExpectDescShape("B7.C1 GPUDriven.ProgrammableRaster", VG::KProgrammableRasterProgramDesc,
		"GPUDriven.ProgrammableRaster", 3u);
	ExpectDescShape("B7.C2 GPUDriven.ProgrammableRaster.Masked",
		VG::KProgrammableRasterMaskedProgramDesc, "GPUDriven.ProgrammableRaster.Masked", 3u);
	ExpectDescShape("B7.C3 GPUDriven.ClusterBatch", VG::KClusterBatchPushProgramDesc,
		"GPUDriven.ClusterBatch", 2u);
	ExpectDescShape("B7.C4 GPUDriven.ClusterBatch.Args", VG::KClusterBatchArgsProgramDesc,
		"GPUDriven.ClusterBatch.Args", 2u);
	ExpectDescShape("B7.C5 GPUDriven.SwDepthExtract", VG::KSwDepthExtractProgramDesc,
		"GPUDriven.SwDepthExtract", 2u);
	ExpectDescShape("B7.C6 GPUDriven.ShadingBin", VG::KShadingBinPass0ProgramDesc, "GPUDriven.ShadingBin", 5u);

	// C7: the block part IS the generated declaration, in the manifest's order -- compared by TEXT, which is
	// the only thing the assembler ever looks at.
	bool bRasterBlocksMatch = true;
	for (std::size_t Index = 0u; Index < VG::KProgrammableRasterProgramBlockParts.size(); ++Index)
	{
		bRasterBlocksMatch = bRasterBlocksMatch
			&& VG::KProgrammableRasterProgramBlockParts[Index].Text
				== VG::KProgrammableRasterShaderBodyBlocks[Index].Glsl;
	}
	Expect(bRasterBlocksMatch,
		"B7.C7: the programmable raster's block parts ARE its generated declarations, in manifest order");

	bool bBinBlocksMatch = true;
	for (std::size_t Index = 0u; Index < VG::KShadingBinProgramBlockParts.size(); ++Index)
	{
		bBinBlocksMatch = bBinBlocksMatch
			&& VG::KShadingBinProgramBlockParts[Index].Text == VG::KShadingBinShaderBodyBlocks[Index].Glsl;
	}
	Expect(bBinBlocksMatch,
		"B7.C8: the binning kernel's block parts ARE its generated declarations, in manifest order");

	// C9: the five static variants share ONE directive line and ONE default prologue; the two variants that
	// add defines are the only ones whose `Preamble` is longer than it.
	const std::string_view OpaquePreamble   = VG::KProgrammableRasterProgramDesc.Parts[0u].Text;
	const std::string_view PushPreamble     = VG::KClusterBatchPushProgramDesc.Parts[0u].Text;
	const std::string_view ArgsPreamble     = VG::KClusterBatchArgsProgramDesc.Parts[0u].Text;
	const std::string_view DepthPreamble    = VG::KSwDepthExtractProgramDesc.Parts[0u].Text;
	const std::string_view MaskedPreamble   = VG::KProgrammableRasterMaskedProgramDesc.Parts[0u].Text;
	const std::string_view BinPass0Preamble = VG::KShadingBinPass0ProgramDesc.Parts[0u].Text;
	Expect(OpaquePreamble == PushPreamble && OpaquePreamble == ArgsPreamble
			&& OpaquePreamble == DepthPreamble,
		"B7.C9: the four prologue-free variants share the identical `Preamble` ('#version 450\\n')");
	Expect(MaskedPreamble.size() > OpaquePreamble.size()
			&& BinPass0Preamble.size() > OpaquePreamble.size(),
		"B7.C10: the MASKED and the binning variants carry a LONGER `Preamble` -- the variant defines");

	// C11: the tail of every variant still holds the kernel's `main`, i.e. no slice was dropped while the
	// append sequence became a part list.
	Expect(VG::KProgrammableRasterProgramDesc.Parts.back().Text.find("VisBuffer64") != std::string_view::npos
			|| VG::KProgrammableRasterProgramDesc.Parts.back().Text.find("uVis64") != std::string_view::npos,
		"B7.C11: the programmable raster's tail still writes the 64-bit visibility record");
	Expect(VG::KClusterBatchPushProgramDesc.Parts.back().Text.find("atomicAdd")
				!= std::string_view::npos,
		"B7.C12: the push pass's tail still appends through `atomicAdd` (the two-ended queue)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B7 virtual-geometry closed-loop assembly suite (pure CPU: no device, no plugin, no window).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry point
/// of this batch's test file, so a reviewer can wire it without touching anyone else's suite.
inline void RunB7GPUDrivenVgClosedLoopAssemblyTests()
{
	// The reconciliation counter: NINE compiled variants (5 static + 4 binning passes) of FIVE bodies at SIX
	// compile points. Asserted at the end so a variant cannot silently stop being reconciled.
	std::size_t Reconciled = 0u;

	// A: variants 1-5 against their retained `DIAGNOSTIC-ONLY` oracle.
	const std::size_t StaticVariants = TestB7StaticKernels(Reconciled);
	// B: variants 6-9, the four numeric binning passes.
	const std::size_t BinVariants = TestB7ShadingBinVariants(Reconciled);
	// C: what the descs SAY -- the part tables, the Ids and the stage.
	TestB7ProgramShapes();

	Expect(StaticVariants == 5u && BinVariants == 4u && Reconciled == 9u,
		"B7.Z1: all NINE variants of the FIVE closed-loop kernels were reconciled against the pre-F2 "
		"assembly (5 static descs + 4 run-time binning passes)");

	std::printf("[B7] %zu/%zu variants reconciled (five bodies, six compile points)\n", Reconciled,
		static_cast<std::size_t>(9u));
}

} // namespace MahoSandboxB7VgClosedLoop