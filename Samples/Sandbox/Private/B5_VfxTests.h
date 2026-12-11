/// @file
/// @brief ACCEPTANCE SUITE for B5 / F2 — the **VFX** plugin's four GPU compute kernels plus its
///        soft-particle fragment snippet migrated onto `FShaderProgramDesc`
///        (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header (the "one plugin, one test file" rhythm of the batch)
///
///   1. It is the ONLY test header of the VFX batch. `Samples/Sandbox/Private/Main.cpp` includes it
///      AFTER the `Expect(bool, const char*)` primitive is declared and calls
///      `RunB5VfxAssemblyTests()` once. Nothing else here is wired: no shared test file, no `Main.cpp`,
///      no other plugin's suite.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc` / `CheckShaderFragmentDesc`) is `constexpr` over a description's PARTS
///      and the assembler is a `std::string` append loop, so "the shader text this plugin compiles is
///      exactly the text it compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: the plugin's pre-F2 splice survives as
///      `BuildVfxKernelSourceLegacy` (marked `DIAGNOSTIC-ONLY` in `VFX/VfxGpuPipeline.h`), so this suite
///      can assemble every kernel THREE ways — the static `FShaderProgramDesc`, the dynamic public
///      builder and the retained legacy splice — and compare all three by LENGTH, by BYTES and by
///      SHA-256.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two
///      empty strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Every VFX kernel used to be a `std::string` built by a text search:
///
///     std::string Source{ KVfxSimulateGlsl };
///     for (const FVfxKernelBlock& Block : Blocks) {
///         const std::size_t At = Source.find("//@MAHO_UBO_BLOCK@");   // where does this belong?
///         Replacement = Block.bSpellsUboBinding
///             ? "#undef GD_UBO_BINDING\n#define GD_UBO_BINDING " + std::to_string(Slot) + "\n"
///             : "";
///         Replacement += Block.Glsl;
///         Source.replace(At, KVfxUboBlockMarker.size(), Replacement);
///     }
///
/// After F2 a kernel is DATA — one `FShaderProgramDesc` whose ordered part list IS the byte order — and
/// the renderer's ONE assembler (`AssembleShaderProgram`) walks it. Two properties have to hold for the
/// swap to be a no-op, and each is graded below:
///   * the BYTES are identical (the reconciliation: length + byte equality + SHA-256 + zero leftover
///     marker + exactly one `#version`, plus "the parts' byte sum + the emitted `#undef` / `#define`
///     lines IS the assembled length");
///   * the DESC says what the old code did (the shape section: part counts, ids, stages and the ONE
///     emitter block whose declaration is bound through `GD_UBO_BINDING`).
///
/// ## The plugin's shape, as numbers this suite pins
///
///   - **4 compute kernels**: `VFX.Simulate` (7 generated blocks), `VFX.SortKeyGen` (8),
///     `VFX.BitonicSort` (7) and `VFX.DrawIndirectArgs` (3) — **25 `BlockDeclaration` parts** in total;
///   - **3 of them bind the emitter uniform block** through the `GD_UBO_BINDING` token
///     (`VFX.Simulate` / `VFX.SortKeyGen` / `VFX.DrawIndirectArgs`); the bitonic stage reads no uniform
///     block at all, so it carries NO token and the assembler emits no `#undef` / `#define` line for it;
///   - **1 fragment snippet** (`VFX.SoftParticleFragment`): the depth-fade function a caller's fragment
///     stage pastes in. It has no `#version` and no marker, so it is the FRAGMENT form of the contract
///     (`AssembleShaderFragment`) — the form whose defining property is the ABSENCE of the directive.
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` — the FIPS 180-4 SHA-256 the material DDC already keys on — so
/// this batch adds no fifth SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are
/// compared as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>
#include <VFX/IVFX.h>
#include <VFX/VfxGpuPipeline.h>

#include <array>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

namespace MahoSandboxB5Vfx
{

// The plugin's generated-block namespace, aliased so the assertions below read as the plugin's own
// vocabulary instead of a wall of `Maho::VfxDetail::`. Aliases and `using` DECLARATIONS, not
// `using namespace`: this header is included into `Main.cpp`'s TU and must not import anything into it.
namespace VfxBlocks = Maho::VfxDetail;

// The assembly contract's own names (`Render/ShaderProgramDesc.h`).
using Maho::AssembleShaderFragment;
using Maho::AssembleShaderProgram;
using Maho::CheckShaderFragmentDesc;
using Maho::CheckShaderProgramDesc;
using Maho::CountShaderBlockMarkers;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::KShaderBlockMarker;

// The plugin's assembly names (the ones the Sandbox grades).
using Maho::BuildVfxKernelSource;
using Maho::BuildVfxKernelSourceLegacy;
using Maho::FVfxKernelBlock;
using Maho::VfxCountUboBlockMarkers;

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// runtime string could not appear here at all. The plugin's own header proves each of its five descs
// legal; this suite proves it AGAIN, independently, which is what catches a desc that was quietly made
// runtime-only (a `constexpr` table would stop being usable here).

static_assert(CheckShaderProgramDesc(Maho::KVfxSimulateProgramDesc).IsLegal(),
	"B5: `VFX.Simulate` must satisfy the Complete-form assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(Maho::KVfxSortKeyGenProgramDesc).IsLegal(),
	"B5: `VFX.SortKeyGen` must satisfy the Complete-form assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(Maho::KVfxBitonicSortProgramDesc).IsLegal(),
	"B5: `VFX.BitonicSort` must satisfy the Complete-form assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(Maho::KVfxDrawIndirectArgsProgramDesc).IsLegal(),
	"B5: `VFX.DrawIndirectArgs` must satisfy the Complete-form assembly contract at BUILD time");

// The snippet is the OTHER form: no `Preamble`, no `#version`. Proving it here is what makes "this
// snippet can never smuggle a second `#version` into a consumer's stage" a build-time fact.
static_assert(!CheckShaderProgramDesc(Maho::KVfxSoftParticleFragmentDesc).IsLegal(),
	"B5: the soft-particle snippet must NOT be a complete program (it has no `#version`), i.e. the "
	"Complete-form checker refuses it as `MissingPreamble` -- the two forms reject each other's descs");
static_assert(
	CheckShaderProgramDesc(Maho::KVfxSoftParticleFragmentDesc).Violation
		== Maho::EShaderProgramAssemblyViolation::MissingPreamble,
	"B5: ... and the refusal names the reason (`MissingPreamble`), so a mis-called form is a named "
	"FATAL and never a silently different assembly");
static_assert(CheckShaderFragmentDesc(Maho::KVfxSoftParticleFragmentDesc).IsLegal(),
	"B5: `VFX.SoftParticleFragment` must satisfy the FRAGMENT-form contract at BUILD time");

// The part counts are arithmetic (`MakeMarkedProgramParts` returns `2 * blocks + 1` parts), so these are
// numbers, not opinions: 15 / 17 / 15 / 7 parts for 7 / 8 / 7 / 3 generated blocks.
static_assert(Maho::KVfxSimulateProgramParts.size() == 15u
		&& Maho::KVfxSortKeyGenProgramParts.size() == 17u
		&& Maho::KVfxBitonicSortProgramParts.size() == 15u
		&& Maho::KVfxDrawIndirectArgsProgramParts.size() == 7u,
	"B5: the four kernels are 15 / 17 / 15 / 7 parts -- 1 preamble + (block + slice) per marker + 1 tail");

// Every kernel's part 0 IS the `Preamble`: slice 0 of the literal, which starts with `#version 450\n`.
static_assert(Maho::KVfxSimulateProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& Maho::KVfxSortKeyGenProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& Maho::KVfxBitonicSortProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& Maho::KVfxDrawIndirectArgsProgramParts[0].Type == EShaderProgramPartType::Preamble,
	"B5: `bFirstSliceIsPreamble = true` makes slice 0 the ONE `Preamble` of each kernel, which is what "
	"keeps `#version 450` the first token glslang sees");

// The emitter block is the ONE part of its kernel that carries a slot token, at the index its marker
// occupies. `KVfxGpuEmitterBindingToken` is the `constexpr` spelling of `KVfxGpuEmitterUniformBinding`
// (the plugin's `static_assert` pins that); the run-time builder formats the constant instead, and the
// two are compared byte for byte below.
static_assert(Maho::KVfxSimulateProgramParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& Maho::KVfxSimulateProgramParts[1].Binding == Maho::KVfxGpuEmitterBindingToken
		&& Maho::KVfxSortKeyGenProgramParts[3].Binding == Maho::KVfxGpuEmitterBindingToken
		&& Maho::KVfxDrawIndirectArgsProgramParts[1].Binding == Maho::KVfxGpuEmitterBindingToken,
	"B5: the emitter block sits at part 1 of `VFX.Simulate` / `VFX.DrawIndirectArgs` and part 3 of "
	"`VFX.SortKeyGen`, and it is bound through `GD_UBO_BINDING` in all three");
static_assert(Maho::KVfxBitonicSortProgramParts[1].Binding.empty(),
	"B5: `VFX.BitonicSort` declares no emitter block, so its declaration at part 1 carries NO token");

// The shared primitive consumes the SAME marker line the frozen `.glsl` files carry: one constant, two
// names, so the desc path and the retained oracle can never disagree about where a declaration belongs.
static_assert(KShaderBlockMarker == Maho::KVfxUboBlockMarker,
	"B5: `KShaderBlockMarker` and the plugin's `KVfxUboBlockMarker` are ONE token -- the primitive's "
	"marker scan and the pre-F2 splice must split on the same line");

// The snippet is a fragment: no marker, no `#version`, one part.
static_assert(CountShaderBlockMarkers(Maho::KVfxSoftParticleFragmentGlsl) == 0u
		&& CountVersionDirectives(Maho::KVfxSoftParticleFragmentGlsl) == 0u
		&& Maho::KVfxSoftParticleFragmentParts.size() == 1u,
	"B5: the soft-particle snippet is ONE part with no marker and no `#version` (the consumer's "
	"`Preamble` owns the directive)");

namespace B5VfxDetail
{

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

/// @brief How many of them carry a macro slot token (the emitter block of three kernels; nothing else).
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

/// @brief The EXACT text the assembler prepends to every bound `BlockDeclaration`, rebuilt here.
///
/// The shape is the contract's (`Render/ShaderProgramDesc.h`): `#undef <macro>\n#define <macro>
/// <token>\n` per bound part, with `GD_UBO_BINDING` as the macro unless the part names another one. This
/// suite reconstructs it INDEPENDENTLY of the assembler's `AppendShaderProgramParts`, so the arithmetic
/// below is a reconciliation and not a restatement of the code it grades.
[[nodiscard]] inline std::string BindingPrologue(const FShaderProgramDesc& Desc)
{
	std::string Prologue;
	for (const FShaderProgramPart& Part : Desc.Parts)
	{
		if (Part.Type != EShaderProgramPartType::BlockDeclaration || Part.Binding.empty())
		{
			continue;
		}
		const std::string_view Macro =
			Part.BindingMacro.empty() ? std::string_view{ "GD_UBO_BINDING" } : Part.BindingMacro;
		Prologue.append("#undef ");
		Prologue.append(Macro);
		Prologue.append("\n#define ");
		Prologue.append(Macro);
		Prologue.append(" ");
		Prologue.append(Part.Binding);
		Prologue.append("\n");
	}
	return Prologue;
}

/// @brief Asserts the facts that hold for EVERY assembled VFX kernel, desc or not.
///
/// The prologue / `#version` / marker facts are the production result the batch exists for: a marker that
/// survived into a source would reach glslang as a comment, i.e. a kernel reading a block that was never
/// declared, and a second `#version` is not even legal GLSL.
inline void ExpectKernelShape(std::string_view Prefix, std::string_view Assembled)
{
	Expect(Assembled.starts_with("#version 450\n"),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
}

/// @brief The triple reconciliation of ONE migrated kernel: static desc, dynamic builder, legacy oracle.
///
/// Every migrated assembly point of `Plugins/WorldFX/VFX` is graded by the SAME facts, and `Prefix` names the
/// program (`"B5.A1 VFX.Simulate"`) so a failure is a diagnosis and not "some VFX shader":
///   1. the desc carries a stable `VFX.*` `Id`, compiles as a COMPUTE stage and refuses to fill
///      `Defines` (reserved by the contract);
///   2. the desc satisfies the Complete-form assembly contract;
///   3. every digest is FED (a reconciliation of two empty strings would also "agree");
///   4. none of the three sources is empty;
///   5. HARD: `desc == dynamic` — `FVfxGpuPipeline::Initialize` compiles the DESCS, while
///      `BuildVfxKernelSource` is the header's public entry point; the two must be the same bytes or the
///      tests would be grading a path production does not use;
///   6. HARD: `desc == legacy` (the pre-F2 source), by LENGTH, by BYTES and by SHA-256;
///   7. the prologue / single-`#version` / zero-marker facts (see `ExpectKernelShape`);
///   8. the parts' byte sum + the emitted `#undef`/`#define` lines IS the assembled length — the property
///      that proves the assembler added exactly ONE macro pair, i.e. that exactly the emitter block part
///      carries a `Binding` and no other part does;
///   9. the macro pair is present exactly once (or absent, for the kernel that has no emitter block).
inline void ExpectTripleReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	const std::string& Dynamic, const std::string& Legacy)
{
	const std::string Static       = AssembleShaderProgram(Desc);
	const FMaterialHash128 StaticDigest  = DigestOf(Static);
	const FMaterialHash128 DynamicDigest = DigestOf(Dynamic);
	const FMaterialHash128 LegacyDigest  = DigestOf(Legacy);
	const std::string Prologue           = BindingPrologue(Desc);
	const std::size_t BoundBlocks        = CountBoundBlockParts(Desc);
	std::printf("[B5] %.*s: desc %s (%zu B) / dynamic %s (%zu B) / legacy %s (%zu B)\n",
		static_cast<int>(Prefix.size()), Prefix.data(), StaticDigest.ToHexString().c_str(),
		Static.size(), DynamicDigest.ToHexString().c_str(), Dynamic.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(!Desc.Id.empty() && Desc.Id.starts_with("VFX."),
		(std::string(Prefix) + ": the desc carries a stable `VFX.*` program Id").c_str());
	Expect(Desc.Stage == EShaderStageType::Compute,
		(std::string(Prefix) + ": the desc compiles as a COMPUTE stage (the pipeline's stage)").c_str());
	Expect(Desc.Defines.empty(),
		(std::string(Prefix) + ": no desc fills `Defines` -- the field is reserved and refused").c_str());
	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the Complete-form assembly contract").c_str());

	Expect(StaticDigest.IsValid() && DynamicDigest.IsValid() && LegacyDigest.IsValid(),
		(std::string(Prefix) + ": all three digests are fed (non-zero)").c_str());
	Expect(!Static.empty() && !Dynamic.empty() && !Legacy.empty(),
		(std::string(Prefix) + ": no source is empty (facts 5-6 would hold for \"\")").c_str());

	Expect(Static == Dynamic,
		(std::string(Prefix) + ": HARD: the desc-driven source IS `BuildVfxKernelSource`'s output -- the "
			"builder production replaced and the desc `Initialize` compiles are one program").c_str());
	Expect(Static.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-F2 splice produce the same LENGTH").c_str());
	Expect(Static == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-F2 source")
			.c_str());
	Expect(StaticDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());

	ExpectKernelShape(Prefix, Static);
	ExpectKernelShape(Prefix, Dynamic);
	ExpectKernelShape(Prefix, Legacy);

	Expect(Static.size() == SumOfPartBytes(Desc) + Prologue.size(),
		(std::string(Prefix) + ": the parts' byte sum + the emitted `#undef`/`#define` lines IS the "
			"assembled length -- the assembler inserted NOTHING else").c_str());
	if (BoundBlocks == 0u)
	{
		Expect(Prologue.empty()
				&& CountOccurrencesOf(Static, "#define GD_UBO_BINDING") == 0u
				&& CountOccurrencesOf(Static, "#undef GD_UBO_BINDING") == 0u,
			(std::string(Prefix) + ": the kernel declares no emitter block, so the assembler emitted NO "
				"`GD_UBO_BINDING` macro line at all").c_str());
	}
	else
	{
		Expect(!Prologue.empty() && CountOccurrencesOf(Static, Prologue) == 1u,
			(std::string(Prefix) + ": the ONE `#undef`/`#define GD_UBO_BINDING` pair the assembler emits "
				"appears exactly once, immediately before the emitter declaration").c_str());
		Expect(CountOccurrencesOf(Static, "#define GD_UBO_BINDING") == 1u
				&& CountOccurrencesOf(Static, "#undef GD_UBO_BINDING") == 1u,
			(std::string(Prefix) + ": ... and there is exactly one `#undef` and one `#define` of the "
				"slot macro, so the emitter slot is defined once").c_str());
	}
}

} // namespace B5VfxDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The FOUR kernels — each desc vs the public builder vs the retained `DIAGNOSTIC-ONLY` oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief ONE row of the kernel table: the literal, its manifest, its desc and the numbers it must hold.
///
/// Declaring the four kernels as DATA here (rather than as four copy-pasted blocks) is what makes the
/// "every kernel went through the same facts" claim reviewable: a kernel added to the table is graded by
/// the same loop, and `ExpectedParts` / `ExpectedBlocks` / `ExpectedBoundBlocks` are the batch report's
/// own numbers.
struct FKernelCase
{
	/// @brief The program name, for the assertion labels (`"B5.A1 VFX.Simulate"`).
	std::string_view Prefix = {};

	/// @brief The embedded `.glsl` bytes (one `//@MAHO_UBO_BLOCK@` marker per generated block).
	std::string_view Kernel = {};

	/// @brief The generated blocks that kernel declares, in marker order.
	std::span<const FVfxKernelBlock> Blocks = {};

	/// @brief The `constexpr` description the pipeline compiles.
	const FShaderProgramDesc* Desc = nullptr;

	/// @brief `2 * Blocks.size() + 1` — pinned so a dropped block or slice fails here.
	std::size_t ExpectedParts = 0u;

	/// @brief How many `BlockDeclaration` parts the desc must carry.
	std::size_t ExpectedBlocks = 0u;

	/// @brief How many of them carry the `GD_UBO_BINDING` token (the emitter block: 0 or 1).
	std::size_t ExpectedBoundBlocks = 0u;
};

inline void TestB5VfxKernels()
{
	// The four manifests as spans, named once so the table below is four rows of data rather than four
	// differently-shaped conversions.
	const std::span<const FVfxKernelBlock> SimulateBlocks(Maho::KVfxSimulateGlslBlocks);
	const std::span<const FVfxKernelBlock> SortKeyGenBlocks(Maho::KVfxSortKeyGenGlslBlocks);
	const std::span<const FVfxKernelBlock> BitonicSortBlocks(Maho::KVfxBitonicSortGlslBlocks);
	const std::span<const FVfxKernelBlock> DrawArgsBlocks(Maho::KVfxDrawIndirectArgsGlslBlocks);

	const std::array<FKernelCase, 4u> Cases = { {
		{ "B5.A1 VFX.Simulate", Maho::KVfxSimulateGlsl, SimulateBlocks,
			&Maho::KVfxSimulateProgramDesc, 15u, 7u, 1u },
		{ "B5.A2 VFX.SortKeyGen", Maho::KVfxSortKeyGenGlsl, SortKeyGenBlocks,
			&Maho::KVfxSortKeyGenProgramDesc, 17u, 8u, 1u },
		{ "B5.A3 VFX.BitonicSort", Maho::KVfxBitonicSortGlsl, BitonicSortBlocks,
			&Maho::KVfxBitonicSortProgramDesc, 15u, 7u, 0u },
		{ "B5.A4 VFX.DrawIndirectArgs", Maho::KVfxDrawIndirectArgsGlsl, DrawArgsBlocks,
			&Maho::KVfxDrawIndirectArgsProgramDesc, 7u, 3u, 1u },
	} };

	for (const FKernelCase& Case : Cases)
	{
		const FShaderProgramDesc& Desc = *Case.Desc;

		// The desc says what the pre-F2 code did: the part count is `2 * blocks + 1`, the block parts
		// are exactly the manifest's length, and only the emitter block carries a slot token.
		Expect(Desc.Parts.size() == Case.ExpectedParts,
			(std::string(Case.Prefix) + ": the desc carries the documented part count").c_str());
		Expect(Desc.Parts.size() == 2u * Case.Blocks.size() + 1u,
			(std::string(Case.Prefix) + ": the part count IS `2 * blocks + 1` -- nothing was dropped")
				.c_str());
		Expect(B5VfxDetail::CountBlockParts(Desc) == Case.ExpectedBlocks
				&& Case.ExpectedBlocks == Case.Blocks.size(),
			(std::string(Case.Prefix) + ": one `BlockDeclaration` part per generated block of the "
				"manifest").c_str());
		Expect(B5VfxDetail::CountBoundBlockParts(Desc) == Case.ExpectedBoundBlocks,
			(std::string(Case.Prefix) + ": the number of parts carrying `GD_UBO_BINDING` is the number "
				"of emitter blocks in this kernel").c_str());

		// The three paths, reconciled. `BuildVfxKernelSource` is the dynamic builder a consumer (and
		// `Wave2B_GpuVfxTests.h`) calls; `BuildVfxKernelSourceLegacy` is the pre-F2 code kept verbatim.
		const std::string Dynamic = BuildVfxKernelSource(Case.Kernel, Case.Blocks);
		const std::string Legacy  = BuildVfxKernelSourceLegacy(Case.Kernel, Case.Blocks);
		B5VfxDetail::ExpectTripleReconciled(Case.Prefix, Desc, Dynamic, Legacy);

		// The oracle still SEARCHES: its input literal really carries one marker per block. This is a
		// statement about the frozen `.glsl` and the retained splice, not about the assembled text.
		Expect(VfxCountUboBlockMarkers(Case.Kernel) == Case.Blocks.size()
				&& CountShaderBlockMarkers(Case.Kernel) == Case.Blocks.size(),
			(std::string(Case.Prefix) + ": the frozen `.glsl` still carries exactly one marker per "
				"generated block, which both the primitive and the oracle consume").c_str());

		// The assembled text carries each of the kernel's own declarations exactly ONCE: a declaration
		// spliced twice would be a GLSL redeclaration, and one spliced zero times is a kernel reading a
		// block that was never declared.
		for (const FVfxKernelBlock& Block : Case.Blocks)
		{
			Expect(B5VfxDetail::CountOccurrencesOf(Dynamic, Block.Glsl) == 1u,
				(std::string(Case.Prefix) + ": every generated declaration appears exactly once")
					.c_str());
		}
	}

	// A5: the totals the batch report claims -- 25 block parts over four kernels, 3 of them the bound
	// emitter block. A kernel that silently stopped being reconciled fails here instead of shrinking the
	// suite.
	std::size_t TotalBlocks      = 0u;
	std::size_t TotalBoundBlocks = 0u;
	for (const FKernelCase& Case : Cases)
	{
		TotalBlocks      += B5VfxDetail::CountBlockParts(*Case.Desc);
		TotalBoundBlocks += B5VfxDetail::CountBoundBlockParts(*Case.Desc);
	}
	Expect(TotalBlocks == 25u,
		"B5.A5: the four kernels carry 25 `BlockDeclaration` parts in total (7 + 8 + 7 + 3)");
	Expect(TotalBoundBlocks == 3u,
		"B5.A6: exactly THREE of them are the emitter block bound through `GD_UBO_BINDING` (the three "
		"particle kernels; the bitonic stage reads no uniform block)");

	// A7: the four descs are four DIFFERENT programs -- distinct ids and distinct assembled bytes, so the
	// suite is not comparing one kernel with itself four times.
	const std::array<std::string_view, 4u> Ids = { {
		Maho::KVfxSimulateProgramDesc.Id,
		Maho::KVfxSortKeyGenProgramDesc.Id,
		Maho::KVfxBitonicSortProgramDesc.Id,
		Maho::KVfxDrawIndirectArgsProgramDesc.Id,
	} };
	for (std::size_t Left = 0u; Left < Ids.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < Ids.size(); ++Right)
		{
			Expect(Ids[Left] != Ids[Right], "B5.A7: the four program Ids are pairwise distinct");
		}
	}
	const std::array<std::string, 4u> Sources = { {
		AssembleShaderProgram(Maho::KVfxSimulateProgramDesc),
		AssembleShaderProgram(Maho::KVfxSortKeyGenProgramDesc),
		AssembleShaderProgram(Maho::KVfxBitonicSortProgramDesc),
		AssembleShaderProgram(Maho::KVfxDrawIndirectArgsProgramDesc),
	} };
	for (std::size_t Left = 0u; Left < Sources.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < Sources.size(); ++Right)
		{
			Expect(Sources[Left] != Sources[Right],
				"B5.A8: the four assembled kernel sources are pairwise DISTINCT");
		}
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The slot token — the `constexpr` descs and the dynamic builder must bind the SAME descriptor slot
// ════════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The static descs carry the token as a LITERAL (a `FShaderProgramPart` in a `constexpr` table can only
// hold a view onto static storage), while `BuildVfxKernelSource` formats the constant with
// `std::to_string`. That pair is the one place where the two paths could drift, so it is graded
// explicitly -- `std::to_string` is not `constexpr`, which is why this fact can only be a run-time one.

inline void TestB5VfxSlotToken()
{
	const std::string ExpectedToken = std::to_string(Maho::KVfxGpuEmitterUniformBinding);
	Expect(Maho::KVfxGpuEmitterBindingToken == std::string_view(ExpectedToken),
		"B5.B1: the compile-time slot token IS the decimal spelling of `KVfxGpuEmitterUniformBinding`, "
		"so the static descs and the dynamic builder bind the SAME slot");

	const std::string ExpectedDefine = "#define GD_UBO_BINDING " + ExpectedToken + "\n";
	const std::array<std::string, 3u> BoundSources = { {
		AssembleShaderProgram(Maho::KVfxSimulateProgramDesc),
		AssembleShaderProgram(Maho::KVfxSortKeyGenProgramDesc),
		AssembleShaderProgram(Maho::KVfxDrawIndirectArgsProgramDesc),
	} };
	for (const std::string& Source : BoundSources)
	{
		Expect(B5VfxDetail::CountOccurrencesOf(Source, ExpectedDefine) == 1u,
			"B5.B2: every kernel that declares the emitter block carries `#define GD_UBO_BINDING <slot>` "
			"exactly once, spelled from the ONE constant");
	}

	// B3: the generated emitter declaration really names the MACRO (not a number): that is what makes the
	// assembler's `#undef`/`#define` pair the mechanism, rather than a decoration. A `uniform` block with
	// no explicit `binding` clause in its `.block` gets `binding = GD_UBO_BINDING` from the generator,
	// which is why no shader text and no `.block` hard-codes the emitter slot.
	const std::string_view EmitterBlock = VfxBlocks::KVfxEmitterBlockGlsl;
	Expect(EmitterBlock.find("binding = GD_UBO_BINDING") != std::string_view::npos,
		"B5.B3: `VfxEmitter.block`'s generated declaration spells `binding = GD_UBO_BINDING`, so the "
		"assembler's macro pair is what places the slot");

	// B4: the macro pair PRECEDES the declaration that uses it. The `binding = GD_UBO_BINDING` text stays
	// in the source on purpose (the GLSL preprocessor expands it, the assembler never does), so the fact
	// that has to hold is ordering: `#define GD_UBO_BINDING <slot>` is emitted immediately before the
	// generated block, and the block is where its marker sat.
	const std::string SimulateSource = AssembleShaderProgram(Maho::KVfxSimulateProgramDesc);
	const std::size_t DefineAt      = SimulateSource.find(ExpectedDefine);
	const std::size_t EmitterAt     = SimulateSource.find(EmitterBlock);
	Expect(DefineAt != std::string::npos && EmitterAt != std::string::npos
			&& DefineAt + ExpectedDefine.size() == EmitterAt,
		"B5.B4: `#define GD_UBO_BINDING <slot>\\n` ends EXACTLY where the generated emitter declaration "
		"begins -- the macro is defined immediately before the block that uses it, and nowhere else");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The FRAGMENT form — the soft-particle snippet (`AssembleShaderFragment`, no `#version`)
// ════════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5VfxSoftParticleFragment()
{
	const std::string Assembled = AssembleShaderFragment(Maho::KVfxSoftParticleFragmentDesc);
	const std::string_view Literal = Maho::KVfxSoftParticleFragmentGlsl;

	const FMaterialHash128 AssembledDigest = B5VfxDetail::DigestOf(Assembled);
	const FMaterialHash128 LiteralDigest   = B5VfxDetail::DigestOf(Literal);
	std::printf("[B5] B5.C VFX.SoftParticleFragment: fragment %s (%zu B)\n",
		AssembledDigest.ToHexString().c_str(), Assembled.size());

	Expect(!Assembled.empty() && Assembled.size() == Literal.size(),
		"B5.C1: the assembled fragment has the literal's LENGTH (one part, appended verbatim)");
	Expect(std::string_view(Assembled) == Literal,
		"B5.C2: HARD: `AssembleShaderFragment(KVfxSoftParticleFragmentDesc)` IS "
		"`KVfxSoftParticleFragmentGlsl`, byte for byte");
	Expect(AssembledDigest == LiteralDigest,
		"B5.C3: HARD: the fragment and the literal hash to the same SHA-256 digest");
	Expect(CountVersionDirectives(Assembled) == 0u,
		"B5.C4: the fragment carries ZERO `#version` directives -- the consumer's `Preamble` owns it");
	Expect(B5VfxDetail::CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		"B5.C5: the fragment carries ZERO block markers (it declares no parameter block)");
	Expect(Maho::KVfxSoftParticleFragmentDesc.Stage == EShaderStageType::Fragment,
		"B5.C6: the desc compiles as a FRAGMENT stage, which is a field and never inferred from its Id");
	Expect(Maho::KVfxSoftParticleFragmentDesc.Defines.empty()
			&& Maho::KVfxSoftParticleFragmentDesc.Parts.size() == 1u
			&& Maho::KVfxSoftParticleFragmentDesc.Parts[0].Type == EShaderProgramPartType::SourceText
			&& Maho::KVfxSoftParticleFragmentDesc.Parts[0].Binding.empty(),
		"B5.C7: the desc is ONE `SourceText` part with no `Binding`/`BindingMacro` and no `Defines`");
	Expect(B5VfxDetail::CountOccurrencesOf(Assembled, Maho::KVfxSoftParticleFragmentMarker) == 1u,
		"B5.C8: the assembled fragment still carries the fade clamp the compute pass depends on (the "
		"depth convention that must not drift)");
	Expect(CountShaderBlockMarkers(Literal) == 0u && CountVersionDirectives(Literal) == 0u,
		"B5.C9: the frozen `.glsl` will keep being a FRAGMENT (no marker, no directive), so the desc "
		"cannot silently become a program");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The pipeline-wide invariants — the numbers `FVfxGpuPipeline::Initialize` relies on
// ════════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5VfxPipelineInvariants()
{
	// D1: the four descs `Initialize` compiles carry the FOUR distinct ids the pipeline's kernels are
	// indexed by, in `EKernelIndexType` order -- so a reader can map the compile loop to the enum.
	const std::array<std::string_view, 4u> OrderedIds = { {
		Maho::KVfxSimulateProgramDesc.Id,
		Maho::KVfxSortKeyGenProgramDesc.Id,
		Maho::KVfxBitonicSortProgramDesc.Id,
		Maho::KVfxDrawIndirectArgsProgramDesc.Id,
	} };
	const std::array<std::string_view, 4u> ExpectedIds = { {
		"VFX.Simulate",
		"VFX.SortKeyGen",
		"VFX.BitonicSort",
		"VFX.DrawIndirectArgs",
	} };
	for (std::size_t Index = 0u; Index < OrderedIds.size(); ++Index)
	{
		Expect(OrderedIds[Index] == ExpectedIds[Index],
			"B5.D1: the descs are ordered exactly like `EKernelIndexType` "
			"(Simulate / SortKeyGen / Bitonic / DrawArgs), so the compile loop's index is the enum's");
	}

	// D2: every kernel's ONE `#version` is the first line of its `Preamble` part -- the fact
	// `PreambleVersionNotFirstLine` exists for, restated on the descs the pipeline actually compiles.
	const std::array<const FShaderProgramDesc*, 4u> Descs = { {
		&Maho::KVfxSimulateProgramDesc,
		&Maho::KVfxSortKeyGenProgramDesc,
		&Maho::KVfxBitonicSortProgramDesc,
		&Maho::KVfxDrawIndirectArgsProgramDesc,
	} };
	for (const FShaderProgramDesc* DescPtr : Descs)
	{
		const FShaderProgramDesc& Desc = *DescPtr;
		const bool bPreambleFirst      = !Desc.Parts.empty()
			&& Desc.Parts[0].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0].Text.starts_with("#version 450\n")
			&& Desc.Parts[0].Binding.empty()
			&& CountVersionDirectives(Desc.Parts[0].Text) == 1u;
		Expect(bPreambleFirst,
			"B5.D2: every kernel desc's part 0 is the `Preamble`, starts with '#version 450', carries the "
			"ONE directive and holds no `Binding`");
		Expect(!Desc.Id.empty() && Desc.Defines.empty(),
			"B5.D3: every kernel desc has a non-empty Id and refuses `Defines`");
	}
	Expect(Descs.size() == static_cast<std::size_t>(Maho::FVfxGpuPipeline::KKernelCount),
		"B5.D4: the four descs cover the pipeline's four kernel slots");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B5 VFX-assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this batch's test file -- the "one plugin, one test header" rhythm -- so a reviewer can wire
/// it without touching anyone else's suite.
inline void RunB5VfxAssemblyTests()
{
	// A: the four kernels, each reconciled three ways (static desc / dynamic builder / legacy oracle).
	TestB5VfxKernels();
	// B: the slot token -- the compile-time `BlockDeclaration` token vs the formatted constant.
	TestB5VfxSlotToken();
	// C: the fragment form -- the soft-particle snippet.
	TestB5VfxSoftParticleFragment();
	// D: the pipeline-wide invariants `FVfxGpuPipeline::Initialize` relies on.
	TestB5VfxPipelineInvariants();
}

} // namespace MahoSandboxB5Vfx