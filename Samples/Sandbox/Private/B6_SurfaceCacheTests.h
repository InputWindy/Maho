/// @file
/// @brief ACCEPTANCE SUITE for **F2 on the `SurfaceCache` plugin's six compute stages**
///        (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header
///
///   1. It is the ONLY test header of this migration. `Samples/Sandbox/Private/Main.cpp` includes it AFTER
///      the `Expect(bool, const char*)` primitive is declared and calls `RunB6SurfaceCacheAssemblyTests()`
///      once. Nothing else is edited here -- no shared test file, no `Main.cpp`, no `.glsl`, no `.block`.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over a desc's PARTS and the assembler is a `std::string`
///      append loop, so "the six shader sources this plugin compiles are exactly the sources it compiled
///      before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: each of the six stages has a retained `...Legacy()` builder holding the
///      PRE-F2 `SubstituteUboBlockMarker` / `SubstituteStorageBlockMarker(s)` code verbatim (marked
///      `DIAGNOSTIC-ONLY` in the plugin). Each pair is compared by LENGTH, by BYTES and by SHA-256, so one
///      byte of drift -- in a slice, in a declaration's position, or in the `'\n'` the old storage splice
///      pushed after every declaration -- fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two empty
///      strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// `SurfaceCacheModule.cpp` used to assemble all six sources itself, at RUN time:
///
///     std::string Shared = std::string("#version 450\n") + Defines + Maho::KSurfaceCacheGlsl + ...;
///     SubstituteUboBlockMarker(Shared, 0u, KLightingBlockGlsl);            // a TEXT SEARCH per block
///     std::string Declarations = KSurfaceCacheRelightDeclarationsGlsl;
///     SubstituteStorageBlockMarkers(Declarations, KRelightDeclarationBlocks);
///     const std::string Source = Shared + Declarations + ... ;              // hand-ordered `+` chains
///
/// They are `FShaderProgramDesc`s in `Plugins/Rendering/SurfaceCache/Private/SurfaceCacheShaders.h` now, and the
/// module's production path names no `Substitute*`, no marker and no GLSL literal at all:
///
///   | stage                                | parts | block parts | the variant changes           |
///   |--------------------------------------|-------|-------------|-------------------------------|
///   | `SurfaceCache.Relight`               |  20   |      4      | only the `Preamble` (defines) |
///   | `SurfaceCache.ShadowMask`            |  19   |      4      | only the `Preamble` (defines) |
///   | `SurfaceCache.ScreenProbeTrace`      |   6   |      1      | nothing                       |
///   | `SurfaceCache.ScreenProbeFilter`     |   6   |      1      | nothing                       |
///   | `SurfaceCache.ReflectionTrace`       |   8   |      2      | nothing                       |
///   | `SurfaceCache.ReflectionTemporal`    |   6   |      1      | nothing                       |
///
/// Two properties have to hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (A / B: length + byte equality + SHA-256 + zero leftover markers + exactly
///     one `#version`, for every stage and for all EIGHT permutations of the W3-2 variant);
///   * the desc says what the old code did (C: part counts and types, the declarations at their marker
///     positions, the pushed terminator after each storage block, the RW/`readonly` mask block in exactly
///     one kernel each, and the exact byte accounting of both splices).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this migration adds no fourth SHA-256 to the repository. It exposes the first 128 bits: 2^-128 collision
/// resistance for a reconciliation, and it is never the only evidence, because the full bytes are compared
/// as well (a hypothetical digest collision therefore cannot make this suite pass).
#pragma once

// The plugin's shader-assembly header, BY RELATIVE PATH: this suite grades the PRODUCTION descriptions and
// their PRODUCTION builders, not a copy of them.
#include "../../../Plugins/Rendering/SurfaceCache/Private/SurfaceCacheShaders.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxB6SurfaceCache
{

/// The plugin's assembly namespace, aliased so the assertions read as the plugin's own vocabulary instead
/// of a wall of `Maho::`. An alias, not a `using namespace`: this header is included into `Main.cpp`'s TU
/// and must not import anything into it.
namespace SC = Maho::SurfaceCacheDetail;

// The assembly contract's own names (`Render/ShaderProgramDesc.h`).
using Maho::AssembleShaderProgram;
using Maho::CheckShaderProgramDesc;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::KShaderBlockMarker;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// run-time string could not appear here at all. The four static descs are `inline constexpr` (every part is
// an embedded literal, a generated declaration or a one-byte terminator), so this suite proves each one
// legal at build time independently of the plugin header that declares it. The two W3-2 descs carry a
// run-time `Preamble`, so their proof is their `constexpr` BODY table behind a static `#version` line plus
// the run-time legality assertion of all eight permutations in `B`.

static_assert(CheckShaderProgramDesc(SC::KSurfaceProbeTraceProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(SC::KSurfaceProbeFilterProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(SC::KSurfaceReflectionTraceProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(SC::KSurfaceReflectionTemporalProgramDesc).IsLegal(),
	"B6: all four static SurfaceCache stages must satisfy the assembly contract at BUILD time");
static_assert(SC::KSurfaceProbeTraceProgramDesc.Stage == EShaderStageType::Compute
		&& SC::KSurfaceProbeFilterProgramDesc.Stage == EShaderStageType::Compute
		&& SC::KSurfaceReflectionTraceProgramDesc.Stage == EShaderStageType::Compute
		&& SC::KSurfaceReflectionTemporalProgramDesc.Stage == EShaderStageType::Compute,
	"B6: `Stage` is the stage the bytes compile as -- all six stages of this plugin are COMPUTE, and the "
	"field is never inferred from `Id`");
static_assert(SC::KSurfaceProbeTraceProgramParts.size() == 6u
		&& SC::KSurfaceProbeFilterProgramParts.size() == 6u
		&& SC::KSurfaceReflectionTraceProgramParts.size() == 8u
		&& SC::KSurfaceReflectionTemporalProgramParts.size() == 6u,
	"B6: the four static descs are 6 / 6 / 8 / 6 parts (the shared prefix of five plus one body piece, and "
	"the reflection tracer's THREE-part spliced declaration -- its singular splice pushed no byte)");
static_assert(SC::KSurfaceCacheRelightBodyParts.size() == 19u
		&& SC::KSurfaceCacheShadowMaskBodyParts.size() == 18u,
	"B6: the W3-2 body tables are 19 / 18 parts, i.e. 20 / 19 with the dynamic `Preamble` in front -- the "
	"shape `BuildSurfaceCacheRelightGlsl` / `BuildSurfaceCacheShadowMaskGlsl` assemble");
static_assert(SC::KRelightDeclarationParts.size() == 10u
		&& SC::KShadowMaskDeclarationParts.size() == 10u
		&& SC::KSurfaceReflectionTraceDeclarationParts.size() == 3u,
	"B6: the PLURAL splice is `3 * blocks + 1` parts (block + the pushed `'\\n'` per marker), the SINGULAR "
	"one is `2 * blocks + 1` (it pushes nothing) -- the asymmetry this suite exists to pin");
static_assert(SC::KDeclarationTerminators[0u].size() == 1u
		&& SC::KDeclarationTerminators[1u].size() == 1u
		&& SC::KDeclarationTerminators[2u].size() == 1u
		&& SC::KDeclarationTerminators[0u][0u] == '\n'
		&& SC::KDeclarationTerminators[1u][0u] == '\n'
		&& SC::KDeclarationTerminators[2u][0u] == '\n',
	"B6: each storage terminator is exactly ONE line feed -- the byte `Spliced.push_back('\\n')` pushed");
static_assert(SC::KDeclarationTerminators[0u].data() != SC::KDeclarationTerminators[1u].data()
		&& SC::KDeclarationTerminators[1u].data() != SC::KDeclarationTerminators[2u].data()
		&& SC::KDeclarationTerminators[0u].data() != SC::KDeclarationTerminators[2u].data(),
	"B6: the three terminators are DIFFERENT views of one object, which is what keeps "
	"`CheckShaderProgramPartIdentity` from reporting `DuplicatedPart` on a three-block kernel");
static_assert(FirstLineOf(SC::KSurfaceCacheVersionLine) == "#version 450"
		&& CountVersionDirectives(SC::KSurfaceCacheVersionLine) == 1u,
	"B6: the plugin's single prologue spelling is '#version 450' on the first line, one directive");
static_assert(SC::KSurfaceCacheUniformBindingToken == "0",
	"B6: the three `std140` blocks bind Set 0 binding 0 through `GD_UBO_BINDING`, exactly the slot the "
	"module's `UniformBindingCount = 1` declares");

namespace B6SurfaceCacheDetail
{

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

/// @brief SHA-256 (FIPS 180-4, truncated to 128 bits) of `Text`, through the engine's own content hasher.
[[nodiscard]] inline FMaterialHash128 DigestOf(std::string_view Text)
{
	FMaterialHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize128();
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

/// @brief `<Prefix>: <Suffix>` -- the label every assertion below is filed under.
[[nodiscard]] inline std::string Label(std::string_view Prefix, std::string_view Suffix)
{
	std::string Result(Prefix);
	Result.append(": ");
	Result.append(Suffix);
	return Result;
}

/// @brief `<Prefix>: <Suffix> #<Index>` -- the label of a per-variant assertion.
[[nodiscard]] inline std::string LabelWithIndex(std::string_view Prefix, std::string_view Suffix,
	std::uint32_t Index)
{
	std::string Result = Label(Prefix, Suffix);
	Result.append(" #");
	Result.append(std::to_string(Index));
	return Result;
}

/// @brief `Literal`'s byte count with every marker replaced by `BlockBytes + 1` -- the storage splice's size.
///
/// This is the arithmetic the pre-F2 `SubstituteStorageBlockMarkers` performed (`Spliced.append(Block)` +
/// `Spliced.push_back('\n')` per marker, the surrounding text untouched), so a desc that lost a terminator,
/// landed a declaration twice or consumed a byte of the `.glsl` fails here even before the byte comparison.
[[nodiscard]] inline std::size_t ExpectedSplicedBytes(std::string_view Literal,
	std::span<const std::string_view> Blocks)
{
	std::size_t Total = Literal.size() - Blocks.size() * KShaderBlockMarker.size();
	for (const std::string_view Block : Blocks)
	{
		Total += Block.size() + 1u;
	}
	return Total;
}

/// @brief The bytes ONE bound `std140` block adds to a program: the macro pair + the declaration.
///
/// `AssembleShaderProgram` emits exactly `#undef <macro>` / `#define <macro> <token>` before the generated
/// text for a part that carries a `Binding`, which is byte for byte what `SubstituteUboBlockMarker` wrote.
inline constexpr std::string_view KUboMacroPair =
	"#undef GD_UBO_BINDING\n#define GD_UBO_BINDING 0\n";

/// @brief The byte span of every `SourceText` part -- the `.glsl` slices, with the markers consumed.
template <std::size_t Count>
[[nodiscard]] inline std::size_t SumSourceTextBytes(
	const std::array<FShaderProgramPart, Count>& Parts)
{
	std::size_t Total = 0u;
	for (const FShaderProgramPart& Part : Parts)
	{
		if (Part.Type == EShaderProgramPartType::SourceText)
		{
			Total += Part.Text.size();
		}
	}
	return Total;
}

/// @brief The facts EVERY assembled stage of this plugin must satisfy, whatever produced it.
///
/// They are the ones a byte-level regression cannot survive:
///   1. the desc is LEGAL, names a `SurfaceCache.*` program, is a COMPUTE stage, fills no `Defines` (the
///      field is reserved and refused) and opens with a `Preamble`;
///   2. the builder IS the assembler: `Build*(...args) == AssembleShaderProgram(desc)`;
///   3. the digest is FED (a reconciliation of two empty strings would also "agree") and the source is
///      non-empty;
///   4. HARD: the same LENGTH, the same BYTES and the same SHA-256 as the `DIAGNOSTIC-ONLY` oracle (the
///      digest is printed so a reader can compare the evidence without trusting the boolean below it);
///   5. `#version 450` at byte 0 and exactly ONE directive (all six stages are COMPLETE programs);
///   6. ZERO leftover `//@MAHO_UBO_BLOCK@` markers on BOTH paths -- every declaration really landed;
///   7. exactly ONE `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING 0` pair: each stage declares exactly
///      one `std140` block, and the three storage blocks leave `Binding` empty (their `.block` bakes the
///      slot), so a storage declaration must NOT have gained a macro pair.
inline void ExpectProgramFacts(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B6] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		Label(Prefix, "the desc satisfies the assembly contract").c_str());
	Expect(!Desc.Id.empty() && Desc.Id.starts_with("SurfaceCache."),
		Label(Prefix, "the desc carries a stable `SurfaceCache.<Stage>` Id").c_str());
	Expect(Desc.Stage == EShaderStageType::Compute,
		Label(Prefix, "the desc compiles as a COMPUTE stage").c_str());
	Expect(Desc.Defines.empty(),
		Label(Prefix, "the desc fills no `Defines` -- reserved and refused, never silently ignored").c_str());
	Expect(!Desc.Parts.empty() && Desc.Parts[0u].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0u].Text.starts_with("#version 450"),
		Label(Prefix, "part 0 IS the `Preamble`, and it starts with '#version 450'").c_str());
	// The explicit `std::string_view` conversion is deliberate: it keeps the comparison a pure
	// `string_view`/`string_view` one instead of relying on the C++20 rewritten-candidate tie-break.
	Expect(Assembled == std::string_view{ AssembleShaderProgram(Desc) },
		Label(Prefix, "the builder IS the assembler -- it hand-appends nothing").c_str());
	Expect(AssembledDigest.IsValid(),
		Label(Prefix, "the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(),
		Label(Prefix, "the desc-driven source is not empty").c_str());
	Expect(Assembled.size() == Legacy.size(),
		Label(Prefix, "the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		Label(Prefix, "HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source").c_str());
	Expect(AssembledDigest == LegacyDigest,
		Label(Prefix, "HARD: both paths hash to the same SHA-256 digest").c_str());
	Expect(Assembled.starts_with("#version 450"),
		Label(Prefix, "the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		Label(Prefix, "exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		Label(Prefix, "ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Legacy, KShaderBlockMarker) == 0u,
		Label(Prefix, "ZERO leftover markers in the ORACLE too (both paths consumed every one)").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 1u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING 0") == 1u,
		Label(Prefix, "exactly ONE '#undef/#define GD_UBO_BINDING 0' pair -- one `std140` block per stage, "
			"and the storage blocks stay macro-free").c_str());
}

/// @brief `ExpectProgramFacts` PLUS the desc-shape facts shared by every stage (block count).
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy, std::size_t ExpectedBlockParts)
{
	Expect(CountBlockParts(Desc) == ExpectedBlockParts,
		Label(Prefix, "the desc declares the expected number of block parts").c_str());
	ExpectProgramFacts(Prefix, Desc, Assembled, Legacy);
}

} // namespace B6SurfaceCacheDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The four STATIC stages -- each desc vs its retained `DIAGNOSTIC-ONLY` oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `SurfaceCache.ScreenProbeTrace` / `...Filter` / `ReflectionTrace` / `...Temporal`.
void TestB6StaticPrograms()
{
	using B6SurfaceCacheDetail::ExpectReconciled;
	using B6SurfaceCacheDetail::KUboMacroPair;

	// A1 / A2: the SPG pair. ONE `std140` block (`SurfaceProbeGather`), one `#version 450`, no storage.
	const std::string TraceDesc   = SC::BuildSurfaceProbeTraceGlsl();
	const std::string TraceLegacy = SC::BuildSurfaceProbeTraceGlslLegacy();
	ExpectReconciled("B6.A1 SurfaceCache.ScreenProbeTrace", SC::KSurfaceProbeTraceProgramDesc, TraceDesc,
		TraceLegacy, 1u);

	const std::string FilterDesc   = SC::BuildSurfaceProbeFilterGlsl();
	const std::string FilterLegacy = SC::BuildSurfaceProbeFilterGlslLegacy();
	ExpectReconciled("B6.A2 SurfaceCache.ScreenProbeFilter", SC::KSurfaceProbeFilterProgramDesc, FilterDesc,
		FilterLegacy, 1u);

	// A3 / A4: the reflection pair. The tracer adds the GENERATED tile-classification SSBO; the temporal
	// kernel declares the `SurfaceReflection` block only.
	const std::string ReflTraceDesc   = SC::BuildSurfaceReflectionTraceGlsl();
	const std::string ReflTraceLegacy = SC::BuildSurfaceReflectionTraceGlslLegacy();
	ExpectReconciled("B6.A3 SurfaceCache.ReflectionTrace", SC::KSurfaceReflectionTraceProgramDesc,
		ReflTraceDesc, ReflTraceLegacy, 2u);

	const std::string ReflTemporalDesc   = SC::BuildSurfaceReflectionTemporalGlsl();
	const std::string ReflTemporalLegacy = SC::BuildSurfaceReflectionTemporalGlslLegacy();
	ExpectReconciled("B6.A4 SurfaceCache.ReflectionTemporal",
		SC::KSurfaceReflectionTemporalProgramDesc, ReflTemporalDesc, ReflTemporalLegacy, 1u);

	// A5: the SPG pair differs ONLY in its body, so the shared prefix is byte-identical and the UBO cannot
	// drift between the tracer and the filter.
	const std::string_view ProbeGatherBlock(SC::KProbeGatherBlockGlsl);
	Expect(B6SurfaceCacheDetail::CountOccurrencesOf(TraceDesc, ProbeGatherBlock) == 1u
			&& B6SurfaceCacheDetail::CountOccurrencesOf(FilterDesc, ProbeGatherBlock) == 1u,
		"B6.A5: the SAME generated `SurfaceProbeGather` declaration lands in both SPG kernels, exactly once");
	Expect(TraceDesc != FilterDesc,
		"B6.A6: the tracer and the filter are different sources (their bodies differ)");

	// A7: the reflection tracer's tile-classification block is in the TRACER only.
	const std::string_view ReflectionTilesBlock(SC::KSurfaceReflectionTilesBlockGlsl);
	Expect(B6SurfaceCacheDetail::CountOccurrencesOf(ReflTraceDesc, ReflectionTilesBlock) == 1u
			&& B6SurfaceCacheDetail::CountOccurrencesOf(ReflTemporalDesc, ReflectionTilesBlock) == 0u,
		"B6.A7: the tile-classification SSBO lands ONLY in `ReflectionTrace` (the temporal kernel only reads "
		"images)");

	// A8 / A9: the independent byte accounting of the two reflection sources -- the prologue's marker becomes
	// the macro pair + the declaration, and the tracer's storage marker becomes the declaration ALONE (the
	// pre-F2 code spliced that snippet through the SINGULAR helper, which pushes no byte). A desc that added
	// a terminator here -- or lost the prologue's macro pair -- fails before the comparison above.
	const std::string_view ReflectionBlock(SC::KReflectionBlockGlsl);
	const std::string_view ReflectionShared(SC::KSurfaceReflectionSharedGlsl);
	const std::string_view ReflectionTemporalSnippet(SC::KSurfaceReflectionTemporalGlsl);
	const std::string_view ReflectionTraceSnippet(SC::KSurfaceReflectionTraceGlsl);
	const std::string_view SkySh(Maho::KSurfaceCacheSkyShGlsl);

	const std::size_t TemporalExpected = SC::KSurfaceCacheVersionLine.size() + SkySh.size()
		+ (ReflectionShared.size() - KShaderBlockMarker.size()) + KUboMacroPair.size()
		+ ReflectionBlock.size() + ReflectionTemporalSnippet.size();
	Expect(ReflTemporalDesc.size() == TemporalExpected,
		"B6.A8: `ReflectionTemporal` is `#version` + the sky SH + the shared snippet minus ONE marker plus "
		"the macro pair and the block + the body -- the exact arithmetic of the pre-F2 splice");

	const std::size_t TraceExpected = SC::KSurfaceCacheVersionLine.size() + SkySh.size()
		+ (ReflectionShared.size() - KShaderBlockMarker.size()) + KUboMacroPair.size()
		+ ReflectionBlock.size()
		+ (ReflectionTraceSnippet.size() - KShaderBlockMarker.size()) + ReflectionTilesBlock.size();
	Expect(ReflTraceDesc.size() == TraceExpected,
		"B6.A9: `ReflectionTrace` is that same prefix plus the tracer snippet, where the storage marker "
		"becomes its declaration and NOTHING ELSE -- the singular splice pushed no `'\\n'`");

	// A10: the SINGULAR/PLURAL byte difference, stated in terms of the `.glsl` itself. The pre-F2 plural
	// helper emitted `block + "\n" + <the text after the marker>`; the singular one emitted
	// `block + <the text after the marker>`. The tracer used the SINGULAR form, so its source carries the
	// block followed DIRECTLY by the snippet's own bytes -- and the plural neighbourhood is absent. This is
	// the one byte that separates "the shipped shader text" from "one byte longer than the shipped text".
	const std::string_view TraceTail = ReflectionTraceSnippet.substr(
		ReflectionTraceSnippet.rfind(KShaderBlockMarker) + KShaderBlockMarker.size());
	const std::string SingularNeighbourhood =
		std::string(ReflectionTilesBlock) + std::string(TraceTail);
	const std::string PluralNeighbourhood =
		std::string(ReflectionTilesBlock) + "\n" + std::string(TraceTail);
	Expect(ReflTraceDesc.find(SingularNeighbourhood) != std::string::npos
			&& ReflTraceDesc.find(PluralNeighbourhood) == std::string::npos,
		"B6.A10: the tracer's declaration is followed DIRECTLY by the snippet's own text -- the singular "
		"splice pushed no byte, and the plural neighbourhood is absent");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The two VARIANT stages -- all EIGHT permutations of the W3-2 defines
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The variant is exactly three `#define`s (`KSC_ENCODED`, `KSC_HISTORY`, `KSC_LEGACY_BOUNCE`), and they
// live INSIDE the `Preamble` part -- so all eight permutations share ONE `constexpr` body table and differ
// only in the prologue text. Each permutation is reconciled against its own oracle, and the eight digests
// must be distinct: a desc that dropped a define would collapse two permutations into the same bytes.

void TestB6RelightVariants()
{
	using B6SurfaceCacheDetail::DigestOf;
	using B6SurfaceCacheDetail::ExpectedSplicedBytes;
	using B6SurfaceCacheDetail::ExpectProgramFacts;
	using B6SurfaceCacheDetail::ExpectReconciled;
	using B6SurfaceCacheDetail::KUboMacroPair;
	using B6SurfaceCacheDetail::LabelWithIndex;

	const std::string_view SkySh(Maho::KSurfaceCacheSkyShGlsl);
	const std::string_view CardTileSnippet(Maho::KSurfaceCacheCardTileGlsl);
	const std::string_view SampleSnippet(Maho::KSurfaceCacheGlsl);
	const std::string_view SamplerDeclarations(SC::KSurfaceCacheSamplerDeclarationsGlsl);
	const std::string_view Prologue(SC::KSurfaceCacheRelightPrologueGlsl);
	const std::string_view LightingBlock(SC::KLightingBlockGlsl);
	const std::string_view Gather(SC::KSurfaceCacheRelightGatherGlsl);
	const std::string_view RelightBody(SC::KSurfaceCacheRelightBodyGlsl);
	const std::string_view MaskBody(SC::KSurfaceCacheShadowMaskBodyGlsl);

	std::vector<FMaterialHash128> RelightDigests;
	std::vector<FMaterialHash128> ShadowMaskDigests;
	RelightDigests.reserve(8u);
	ShadowMaskDigests.reserve(8u);

	for (std::uint32_t Bits = 0u; Bits < 8u; ++Bits)
	{
		const SC::FSurfaceCacheRelightVariant Variant{ (Bits & 1u) != 0u, (Bits & 2u) != 0u,
			(Bits & 4u) != 0u };

		// B1: the `Preamble` IS `#version 450` + the three defines, in that order, and nothing else.
		const std::string Preamble = SC::MakeSurfaceCacheRelightPreamble(Variant);
		Expect(Preamble.starts_with("#version 450\n"),
			LabelWithIndex("B6.B1", "the Preamble starts with '#version 450\\n'", Bits).c_str());
		Expect(CountVersionDirectives(Preamble) == 1u,
			LabelWithIndex("B6.B1", "the Preamble carries exactly ONE '#version'", Bits).c_str());
		// The EXACT text, byte for byte: the three defines in the pre-F2 order and spelling, with the two
		// one-character values each variant selects (so a stale define, a swapped order or a lost space is a
		// failure here rather than a `#if` that silently takes the other branch).
		const std::string ExpectedPreamble = std::string("#version 450\n")
			+ "#define KSC_ENCODED " + (Variant.bEncoded ? "1\n" : "0\n")
			+ "#define KSC_HISTORY " + (Variant.bHistory ? "1\n" : "0\n")
			// `KSC_LEGACY_BOUNCE` is INVERTED: the real 1-bounce gather is opt-in, `1` is the legacy path.
			+ "#define KSC_LEGACY_BOUNCE " + (Variant.bIndirect1Bounce ? "0\n" : "1\n");
		Expect(Preamble == ExpectedPreamble,
			LabelWithIndex("B6.B1", "the Preamble is byte-identical to the pre-F2 define chain", Bits)
				.c_str());

		// B2: `SurfaceCache.Relight` for this permutation, desc vs oracle.
		{
			const std::vector<FShaderProgramPart> Parts =
				SC::MakeSurfaceCacheRelightProgramParts(Preamble);
			const FShaderProgramDesc Desc{ SC::KSurfaceCacheRelightProgramId,
				EShaderStageType::Compute, Parts };
			const std::string Assembled = SC::BuildSurfaceCacheRelightGlsl(Variant);
			const std::string Legacy    = SC::BuildSurfaceCacheRelightGlslLegacy(Variant);
			const std::string Prefix    = std::string("B6.B2 SurfaceCache.Relight[")
				+ std::to_string(Bits) + "]";

			Expect(Desc.Parts.size() == 20u,
				LabelWithIndex("B6.B2", "the composed desc is 20 parts (1 Preamble + 19 body parts)",
					Bits).c_str());
			Expect(Preamble.size() == Desc.Parts[0u].Text.size()
					&& Desc.Parts[0u].Text.data() == Preamble.data(),
				LabelWithIndex("B6.B2", "the Preamble part aliases the text built for this variant",
					Bits).c_str());
			ExpectReconciled(Prefix, Desc, Assembled, Legacy, 4u);

			// B3: the independent byte accounting of the whole relight source: the preamble, the four plain
			// snippets, the prologue minus its marker plus the macro pair + the block, the spliced
			// declarations (3 declarations, each followed by the pushed line feed), the gather and `main()`.
			const std::size_t Expected = Preamble.size() + CardTileSnippet.size() + SkySh.size()
				+ SampleSnippet.size() + SamplerDeclarations.size()
				+ (Prologue.size() - KShaderBlockMarker.size()) + KUboMacroPair.size()
				+ LightingBlock.size()
				+ ExpectedSplicedBytes(SC::KSurfaceCacheRelightDeclarationsGlsl,
					std::span<const std::string_view>(SC::KRelightDeclarationBlocks.data(),
						SC::KRelightDeclarationBlocks.size()))
				+ Gather.size() + RelightBody.size();
			Expect(Assembled.size() == Expected,
				LabelWithIndex("B6.B3", "the relight source's byte count is the exact accounting of the "
					"pre-F2 chain, terminator bytes included", Bits).c_str());

			RelightDigests.push_back(DigestOf(Assembled));
		}

		// B4: `SurfaceCache.ShadowMask` for this permutation -- the SAME prefix and defines, the RW mask
		// declaration, no gather, its own body.
		{
			const std::vector<FShaderProgramPart> Parts =
				SC::MakeSurfaceCacheShadowMaskProgramParts(Preamble);
			const FShaderProgramDesc Desc{ SC::KSurfaceCacheShadowMaskProgramId,
				EShaderStageType::Compute, Parts };
			const std::string Assembled = SC::BuildSurfaceCacheShadowMaskGlsl(Variant);
			const std::string Legacy    = SC::BuildSurfaceCacheShadowMaskGlslLegacy(Variant);
			const std::string Prefix    = std::string("B6.B4 SurfaceCache.ShadowMask[")
				+ std::to_string(Bits) + "]";

			Expect(Desc.Parts.size() == 19u,
				LabelWithIndex("B6.B4", "the composed desc is 19 parts (1 Preamble + 18 body parts)",
					Bits).c_str());
			ExpectReconciled(Prefix, Desc, Assembled, Legacy, 4u);

			ShadowMaskDigests.push_back(DigestOf(Assembled));
		}

		// B5: the mask block that each kernel declares is the OPPOSITE one -- the RW writer and the
		// `readonly` reader are two `.block` files, and a swap would compile yet race on the same buffer.
		const std::string Relight = SC::BuildSurfaceCacheRelightGlsl(Variant);
		const std::string Mask    = SC::BuildSurfaceCacheShadowMaskGlsl(Variant);
		const std::string_view RwBlock(SC::KShadowMaskTilesBlockGlsl);
		const std::string_view RoBlock(SC::KShadowMaskTilesRoBlockGlsl);
		Expect(B6SurfaceCacheDetail::CountOccurrencesOf(Relight, RoBlock) == 1u
				&& B6SurfaceCacheDetail::CountOccurrencesOf(Relight, RwBlock) == 0u,
			LabelWithIndex("B6.B5", "the relight kernel declares the READ-ONLY mask block", Bits).c_str());
		Expect(B6SurfaceCacheDetail::CountOccurrencesOf(Mask, RwBlock) == 1u
				&& B6SurfaceCacheDetail::CountOccurrencesOf(Mask, RoBlock) == 0u,
			LabelWithIndex("B6.B5", "the mask kernel declares the READ/WRITE mask block", Bits).c_str());
		Expect(B6SurfaceCacheDetail::CountOccurrencesOf(Relight, Gather) == 1u
				&& B6SurfaceCacheDetail::CountOccurrencesOf(Mask, Gather) == 0u
				&& B6SurfaceCacheDetail::CountOccurrencesOf(Mask, MaskBody) == 1u,
			LabelWithIndex("B6.B5", "the 1-bounce gather is in the relight kernel only; each kernel has its "
				"own `main()`", Bits).c_str());
	}

	// B6: the eight permutations really produce eight DIFFERENT sources: a define that stopped reaching the
	// `Preamble` would collapse two of them into the same bytes and this is what catches it.
	for (std::size_t Left = 0u; Left < RelightDigests.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < RelightDigests.size(); ++Right)
		{
			Expect(RelightDigests[Left] != RelightDigests[Right],
				LabelWithIndex("B6.B6", "the relight variants hash differently", static_cast<std::uint32_t>(
					Left * 8u + Right)).c_str());
			Expect(ShadowMaskDigests[Left] != ShadowMaskDigests[Right],
				LabelWithIndex("B6.B6", "the shadow-mask variants hash differently",
					static_cast<std::uint32_t>(Left * 8u + Right)).c_str());
		}
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The descs say what the old code did -- part order, terminators, declarations, slices
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB6ProgramShapes()
{
	using B6SurfaceCacheDetail::CountOccurrencesOf;
	using B6SurfaceCacheDetail::Label;
	using B6SurfaceCacheDetail::SumSourceTextBytes;

	// C1: the SPG prefix, type by type: preamble first, the `SurfaceProbeGather` block at index 3, the
	// kernel body last. Every position is a list index, never a search result.
	const std::array<EShaderProgramPartType, 6u> ProbeTypes = { {
		EShaderProgramPartType::Preamble,
		EShaderProgramPartType::SourceText,
		EShaderProgramPartType::SourceText,
		EShaderProgramPartType::BlockDeclaration,
		EShaderProgramPartType::SourceText,
		EShaderProgramPartType::SourceText,
	} };
	bool bProbeOrder = SC::KSurfaceProbeTraceProgramParts.size() == ProbeTypes.size();
	for (std::size_t Index = 0u; bProbeOrder && Index < ProbeTypes.size(); ++Index)
	{
		bProbeOrder = SC::KSurfaceProbeTraceProgramParts[Index].Type == ProbeTypes[Index];
	}
	Expect(bProbeOrder,
		"B6.C1: `ScreenProbeTrace` is [PREAMBLE][sky SH][shared slice][PROBE GATHER BLOCK][tail][body]");

	// C2: the reflection tracer's nine parts -- TWO declarations at their marker positions, each followed by
	// the byte the pre-F2 storage splice pushed.
	Expect(SC::KSurfaceReflectionTraceProgramParts[3u].Type == EShaderProgramPartType::BlockDeclaration
			&& SC::KSurfaceReflectionTraceProgramParts[3u].Text == SC::KReflectionBlockGlsl,
		"B6.C2: the `SurfaceReflection` block is part 3 -- inside the shared prefix, at its marker");
	Expect(SC::KSurfaceReflectionTraceProgramParts[6u].Type == EShaderProgramPartType::BlockDeclaration
			&& SC::KSurfaceReflectionTraceProgramParts[6u].Text == SC::KSurfaceReflectionTilesBlockGlsl
			&& SC::KSurfaceReflectionTraceProgramParts[6u].Binding.empty(),
		"B6.C3: the tile-classification block is part 6 and carries an EMPTY `Binding` (its `.block` bakes "
		"the literal slot 12)");
	Expect(SC::KSurfaceReflectionTraceProgramParts[7u].Type == EShaderProgramPartType::SourceText
			&& SC::KSurfaceReflectionTraceProgramParts[7u].Text.starts_with("\n")
			&& SC::KSurfaceReflectionTraceProgramParts[7u].Text.size() > 1u,
		"B6.C4: part 7 is the tracer `.glsl`'s OWN text -- the singular splice pushed no byte, so there is "
		"no terminator part in this desc (only the two W3-2 declarations have one)");

	// C5: the three `std140` block parts are BOUND; the five storage block parts are not. A `std140` block
	// without its token would leave `binding = GD_UBO_BINDING` undefined; a storage block WITH one would
	// gain a macro pair the pre-F2 bytes never had.
	Expect(SC::KLightingUniformBlockParts[0u].Binding == SC::KSurfaceCacheUniformBindingToken
			&& SC::KProbeGatherUniformBlockParts[0u].Binding == SC::KSurfaceCacheUniformBindingToken
			&& SC::KReflectionUniformBlockParts[0u].Binding == SC::KSurfaceCacheUniformBindingToken,
		"B6.C5: the three `std140` blocks are declared through `GD_UBO_BINDING` at Set 0 binding 0");
	bool bStorageBlocksAreLiteral = true;
	for (const FShaderProgramPart& Part : SC::KRelightDeclarationBlockParts)
	{
		bStorageBlocksAreLiteral = bStorageBlocksAreLiteral && Part.Binding.empty()
			&& Part.BindingMacro.empty();
	}
	for (const FShaderProgramPart& Part : SC::KShadowMaskDeclarationBlockParts)
	{
		bStorageBlocksAreLiteral = bStorageBlocksAreLiteral && Part.Binding.empty()
			&& Part.BindingMacro.empty();
	}
	bStorageBlocksAreLiteral = bStorageBlocksAreLiteral
		&& SC::KSurfaceReflectionTraceBlockParts[0u].Binding.empty();
	Expect(bStorageBlocksAreLiteral,
		"B6.C6: every storage block part carries an EMPTY `Binding` -- its `.block` names the literal slot");

	// C7: the slices plus the consumed markers reconstruct each spliced literal's SIZE exactly -- the proof
	// that the marker scan consumed the marker and no surrounding byte. The terminators are EXCLUDED here
	// (they are the pushed bytes, not `.glsl` text), so the four slices are spelled out.
	const std::size_t RelightSliceBytes =
		SC::KRelightDeclarationParts[0u].Text.size() + SC::KRelightDeclarationParts[3u].Text.size()
		+ SC::KRelightDeclarationParts[6u].Text.size() + SC::KRelightDeclarationParts[9u].Text.size();
	Expect(RelightSliceBytes + 3u * KShaderBlockMarker.size()
			== std::string_view(SC::KSurfaceCacheRelightDeclarationsGlsl).size(),
		"B6.C7: the relight declarations' slices + three markers are exactly its `.glsl`");
	Expect(SumSourceTextBytes(SC::KSurfaceReflectionTraceDeclarationParts) + KShaderBlockMarker.size()
			== std::string_view(SC::KSurfaceReflectionTraceGlsl).size(),
		"B6.C8: the reflection tracer's slices + one marker are exactly its `.glsl`");

	// C9: the desc tables and the ORACLE's block lists are ONE spelling of the same fact.
	Expect(SC::KRelightDeclarationBlockParts[0u].Text == SC::KRelightDeclarationBlocks[0u]
			&& SC::KRelightDeclarationBlockParts[1u].Text == SC::KRelightDeclarationBlocks[1u]
			&& SC::KRelightDeclarationBlockParts[2u].Text == SC::KRelightDeclarationBlocks[2u]
			&& SC::KShadowMaskDeclarationBlockParts[0u].Text == SC::KShadowMaskDeclarationBlocks[0u]
			&& SC::KShadowMaskDeclarationBlockParts[1u].Text == SC::KShadowMaskDeclarationBlocks[1u]
			&& SC::KShadowMaskDeclarationBlockParts[2u].Text == SC::KShadowMaskDeclarationBlocks[2u],
		"B6.C9: the desc's block tables and the oracle's block lists name the same texts in the same order");

	// C10: the declarations land in the assembled text in FILE ORDER -- card tiles, lights, then the mask
	// block -- which is what the CPU's Set 0 binding table assumes.
	const std::string Relight = SC::BuildSurfaceCacheRelightGlsl(SC::FSurfaceCacheRelightVariant{});
	const std::size_t CardTilesAt = Relight.find(std::string_view(SC::KSurfaceCacheCardTilesBlockGlsl));
	const std::size_t LightsAt    = Relight.find(std::string_view(SC::KSurfaceCacheLightsBlockGlsl));
	const std::size_t MaskAt      = Relight.find(std::string_view(SC::KShadowMaskTilesRoBlockGlsl));
	Expect(CardTilesAt != std::string::npos && LightsAt != std::string::npos
			&& MaskAt != std::string::npos && CardTilesAt < LightsAt && LightsAt < MaskAt,
		"B6.C10: the three storage declarations appear in file order (card tiles, lights, mask)");

	// C11 / C12: the NEGATIVE controls. The pushed `'\n'` of the PLURAL splice is load-bearing: a relight desc
	// with one terminator emptied assembles exactly ONE byte shorter. And the declaration ORDER is
	// load-bearing: swapping two blocks changes the bytes.
	{
		const std::string Preamble = SC::MakeSurfaceCacheRelightPreamble(
			SC::FSurfaceCacheRelightVariant{});
		std::vector<FShaderProgramPart> WithoutOneTerminator =
			SC::MakeSurfaceCacheRelightProgramParts(Preamble);
		// The relight declaration section is [slice][BLOCK][\n][slice][BLOCK][\n][slice][BLOCK][\n][tail] and
		// starts at index 8, so index 10 is the first pushed terminator.
		WithoutOneTerminator[10u] = Maho::SourcePart(std::string_view{});
		const std::string Shorter = AssembleShaderProgram(FShaderProgramDesc{
			"SurfaceCache.Relight.NoTerminator", EShaderStageType::Compute, WithoutOneTerminator });
		Expect(!Shorter.empty() && Shorter.size() + 1u == Relight.size() && Shorter != Relight,
			Label("B6.C11", "emptying ONE pushed '\\n' makes the source exactly ONE byte shorter").c_str());
	}
	{
		std::vector<FShaderProgramPart> Swapped(SC::KRelightDeclarationParts.begin(),
			SC::KRelightDeclarationParts.end());
		Swapped[1u] = SC::KRelightDeclarationBlockParts[1u];
		Swapped[4u] = SC::KRelightDeclarationBlockParts[0u];
		// The preamble is a NAMED local: the parts alias its bytes, so it must outlive the assembly below.
		const std::string Preamble = SC::MakeSurfaceCacheRelightPreamble(
			SC::FSurfaceCacheRelightVariant{});
		const std::vector<FShaderProgramPart> Parts = SC::MakeSurfaceCacheRelightProgramParts(Preamble);
		std::vector<FShaderProgramPart> Mutated;
		const std::size_t DeclarationBegin = 8u; // 1 Preamble + 4 snippets + 3 prologue parts
		for (std::size_t Index = 0u; Index < Parts.size(); ++Index)
		{
			const bool bInDeclarations = Index >= DeclarationBegin
				&& Index < DeclarationBegin + Swapped.size();
			Mutated.push_back(bInDeclarations ? Swapped[Index - DeclarationBegin] : Parts[Index]);
		}
		const std::string Reordered = AssembleShaderProgram(FShaderProgramDesc{
			"SurfaceCache.Relight.SwappedDeclarations", EShaderStageType::Compute, Mutated });
		const std::string_view CardTilesBlock(SC::KSurfaceCacheCardTilesBlockGlsl);
		const std::string_view LightsBlock(SC::KSurfaceCacheLightsBlockGlsl);
		const std::size_t ReorderedLights = Reordered.find(LightsBlock);
		const std::size_t ReorderedCards  = Reordered.find(CardTilesBlock);
		Expect(!Reordered.empty() && ReorderedLights != std::string::npos
				&& ReorderedCards != std::string::npos && ReorderedLights < ReorderedCards
				&& Reordered != Relight,
			Label("B6.C12", "swapping two declaration PARTS swaps them in the BYTES: the order IS the list, "
				"not a property of the text").c_str());
	}

	// C13: the marker count each desc accounts for, as ONE table -- so a `.glsl` that gained a marker fails
	// a build in the plugin AND here.
	Expect(Maho::CountShaderBlockMarkers(SC::KSurfaceCacheRelightPrologueGlsl) == 1u
			&& Maho::CountShaderBlockMarkers(SC::KSurfaceProbeSharedGlsl) == 1u
			&& Maho::CountShaderBlockMarkers(SC::KSurfaceReflectionSharedGlsl) == 1u
			&& Maho::CountShaderBlockMarkers(SC::KSurfaceCacheRelightDeclarationsGlsl) == 3u
			&& Maho::CountShaderBlockMarkers(SC::KSurfaceCacheShadowMaskDeclarationsGlsl) == 3u
			&& Maho::CountShaderBlockMarkers(SC::KSurfaceReflectionTraceGlsl) == 1u
			&& Maho::CountShaderBlockMarkers(SC::KSurfaceProbeTraceGlsl) == 0u
			&& Maho::CountShaderBlockMarkers(SC::KSurfaceProbeFilterGlsl) == 0u
			&& Maho::CountShaderBlockMarkers(SC::KSurfaceReflectionTemporalGlsl) == 0u,
		"B6.C13: every embedded snippet carries exactly the number of markers its desc accounts for");

	// C14: `KSurfaceCacheRelightSharedParts` -- the LIGHTING block sits between the prologue's two slices,
	// which is the position every helper below it reads `uLight` from.
	Expect(SC::KSurfaceCacheRelightSharedParts.size() == 7u
			&& SC::KSurfaceCacheRelightSharedParts[4u].Type == EShaderProgramPartType::SourceText
			&& SC::KSurfaceCacheRelightSharedParts[5u].Type == EShaderProgramPartType::BlockDeclaration
			&& SC::KSurfaceCacheRelightSharedParts[5u].Text == SC::KLightingBlockGlsl
			&& SC::KSurfaceCacheRelightSharedParts[6u].Type == EShaderProgramPartType::SourceText,
		"B6.C14: the shared prefix is [4 snippets][prologue slice][LIGHTING BLOCK][prologue tail]");

	// C15: the two W3-2 kernels share that prefix verbatim, so `uLight`'s declaration cannot drift between
	// the mask writer and the relight reader.
	bool bSharedPrefixIdentical = true;
	for (std::size_t Index = 0u; Index < SC::KSurfaceCacheRelightSharedParts.size(); ++Index)
	{
		bSharedPrefixIdentical = bSharedPrefixIdentical
			&& SC::KSurfaceCacheRelightBodyParts[Index].Text.data()
				== SC::KSurfaceCacheShadowMaskBodyParts[Index].Text.data()
			&& SC::KSurfaceCacheRelightBodyParts[Index].Text.size()
				== SC::KSurfaceCacheShadowMaskBodyParts[Index].Text.size();
	}
	Expect(bSharedPrefixIdentical,
		"B6.C15: both W3-2 kernels start from the SAME seven-part prefix (identity, not equality of text)");

	// C16: exactly one `#undef`/`#define` pair in every source, and one directive -- the two facts the
	// pre-F2 splices existed to keep true.
	Expect(CountOccurrencesOf(Relight, "#undef GD_UBO_BINDING") == 1u
			&& CountOccurrencesOf(Relight, SC::KUboBlockMarker) == 0u
			&& CountVersionDirectives(Relight) == 1u,
		"B6.C16: the relight source has one macro pair, zero markers and one directive");

	// C17: the asymmetry, seen from the PLURAL side. The pre-F2 plural helper emitted
	// `block + "\n" + <the text after the marker>`, so the relight's mask declaration is followed by the
	// PUSHED line feed and THEN by the snippet's own bytes. The tracer's has no pushed byte (B6.A10 pins
	// that side). Both are the shipped bytes; only one of them is obvious from reading the old code.
	const std::string_view RelightDeclarations(SC::KSurfaceCacheRelightDeclarationsGlsl);
	const std::string_view RelightDeclTail = RelightDeclarations.substr(
		RelightDeclarations.rfind(KShaderBlockMarker) + KShaderBlockMarker.size());
	const std::string PluralNeighbourhood =
		std::string(SC::KShadowMaskTilesRoBlockGlsl) + "\n" + std::string(RelightDeclTail);
	const std::string SingularNeighbourhood =
		std::string(SC::KShadowMaskTilesRoBlockGlsl) + std::string(RelightDeclTail);
	Expect(Relight.find(PluralNeighbourhood) != std::string::npos
			&& Relight.find(SingularNeighbourhood) == std::string::npos,
		"B6.C17: the relight's mask declaration is followed by the PUSHED line feed and then the snippet's "
		"own text -- the byte only the plural splice produced");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B6 SurfaceCache assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this migration's test file, so a reviewer can wire it without touching anyone else's suite.
inline void RunB6SurfaceCacheAssemblyTests()
{
	// A: the four static stages, each reconciled against its retained `DIAGNOSTIC-ONLY` oracle.
	TestB6StaticPrograms();
	// B: the two variant stages, for all EIGHT permutations of the three W3-2 defines.
	TestB6RelightVariants();
	// C: what the descs SAY -- part order, terminators, declarations, slices, and the negative controls.
	TestB6ProgramShapes();
}

} // namespace MahoSandboxB6SurfaceCache