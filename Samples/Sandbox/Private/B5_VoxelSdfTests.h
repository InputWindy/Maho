/// @file
/// @brief ACCEPTANCE SUITE for B5 / F2 -- the **VoxelSDF** plugin's two L1 compute kernels migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` F2 / G4).
///
/// ## Contract of this header
///
///   1. It is the ONLY test header of the VoxelSDF half of batch B5, and its namespace
///      (`MahoSandboxB5VoxelSdf`) is private to it: no other plugin's suite is touched, no shared test
///      file is edited. `Samples/Sandbox/Private/Main.cpp` includes it AFTER `Expect(bool, const char*)`
///      is declared and calls `RunB5VoxelSdfAssemblyTests()` once.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The validator
///      (`CheckShaderProgramDesc`) is `constexpr` over a desc's PARTS and the assembler is a
///      `std::string` append loop, so "this plugin compiles exactly the bytes it compiled before F2" is
///      a result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: `VoxelSDFShaders.h` retains the PRE-F2 splice as the
///      `DIAGNOSTIC-ONLY` `SpliceBlockDeclarationsLegacy` / `BuildSdfCullKernelSourceLegacy` /
///      `BuildSdfCompositeKernelSourceLegacy`, i.e. the old `std::string` copy plus one
///      `find("//@MAHO_UBO_BLOCK@")` / `replace(...)` per declaration. Every pair below is compared by
///      LENGTH, by BYTES and by SHA-256, so a byte of drift in a slice, in a declaration's position or in
///      the prologue fails.
///   4. No `#pragma warning`, no helper that swallows a failure, and no assertion that could pass on two
///      empty strings (the length equality is checked FIRST, so two empty buffers can never "match").
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// Each kernel used to be one hand-written assembly sequence:
///
///     std::string Source = std::string("#version 450\n") + std::string(Body);   // the MODULE owned the prologue
///     Source = SpliceBlockDeclarations(Source, { Block0, Block1, Block2 });      // one find + replace per block
///
/// After F2 each kernel is ONE `FShaderProgramDesc` part list --
/// `[Preamble "#version 450\n"][head][BLOCK 0][mid][BLOCK 1][mid][BLOCK 2][tail]` -- walked by the
/// renderer's ONE `AssembleShaderProgram`, which validates the desc first and is FATAL on a violation.
/// The plugin's two kernels declare 3 and 4 parameter blocks, so the two part tables have 8 and 10 parts.
///
/// TWO properties have to hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (block B/C: length + byte equality + SHA-256 + "the legacy body is the
///     assembled text minus its ONE prologue line" + zero leftover markers + exactly one `#version`);
///   * the DESC says what the old code did (block A: ids, stage, part count, the prologue at part 0 and
///     every declaration at the odd index its marker occupied).
///
/// ## The prologue's ownership (the one integration fact this suite documents)
///
/// `VoxelSDFModule.cpp` used to prepend `"#version 450\n"` to the builder's return value. The desc owns
/// that line now, so the module must hand `BuildSdfCullKernelSource()` / `BuildSdfCompositeKernelSource()`
/// to `CompileGlslStageToSpirv` VERBATIM -- a second directive would be rejected by `glslang`, which is
/// precisely the defect F2 exists to kill. Block D proves the assembled text starts with the directive and
/// that the retained oracle body does NOT (i.e. the prologue really did move from the caller into the
/// desc, and did not get duplicated).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch adds no fourth SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are
/// compared as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include "../../../Plugins/Rendering/VoxelSDF/Private/VoxelSDFShaders.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxB5VoxelSdf
{

// The plugin's private namespace, aliased so the assertions below read as the plugin's own vocabulary
// instead of a wall of `Maho::`. An alias, not a `using namespace`: this header is included into
// `Main.cpp`'s translation unit and must not import anything into it.
namespace VoxelSdfDetail = Maho::VoxelSdfDetail;

// The assembly contract's own names (`Render/ShaderProgramDesc.h`).
using Maho::AssembleShaderProgram;
using Maho::CheckShaderProgramDesc;
using Maho::CountShaderBlockMarkers;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramAssemblyViolation;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::KShaderBlockMarker;
using Maho::ToString;

// The plugin's own assembly names (the two migrated entry points and their oracles).
using VoxelSdfDetail::BuildSdfCompositeKernelSource;
using VoxelSdfDetail::BuildSdfCompositeKernelSourceLegacy;
using VoxelSdfDetail::BuildSdfCullKernelSource;
using VoxelSdfDetail::BuildSdfCullKernelSourceLegacy;
using VoxelSdfDetail::KSdfAssetWordsBlockGlsl;
using VoxelSdfDetail::KSdfCompositeObjectsGlsl;
using VoxelSdfDetail::KSdfCompositeProgramBlockParts;
using VoxelSdfDetail::KSdfCompositeProgramDesc;
using VoxelSdfDetail::KSdfCompositeProgramParts;
using VoxelSdfDetail::KSdfCompositePushBlockGlsl;
using VoxelSdfDetail::KSdfComposeObjectsBlockGlsl;
using VoxelSdfDetail::KSdfCulledObjectsBlockGlsl;
using VoxelSdfDetail::KSdfCulledObjectsRoBlockGlsl;
using VoxelSdfDetail::KSdfCullObjectsGlsl;
using VoxelSdfDetail::KSdfCullProgramBlockParts;
using VoxelSdfDetail::KSdfCullProgramDesc;
using VoxelSdfDetail::KSdfCullProgramParts;
using VoxelSdfDetail::KSdfCullPushBlockGlsl;
using VoxelSdfDetail::KSdfVersionLine;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// runtime string could not appear here at all. The plugin's own header already pins each desc legal; this
// suite pins it INDEPENDENTLY, which is what catches a desc that was quietly made runtime-only, plus the
// three facts the reconciliation below depends on (the prologue literal, its position, and the part count
// implied by the marker counts).

static_assert(CheckShaderProgramDesc(KSdfCullProgramDesc).IsLegal(),
	"B5-VoxelSDF: `KSdfCullProgramDesc` must satisfy the Complete-form assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KSdfCompositeProgramDesc).IsLegal(),
	"B5-VoxelSDF: `KSdfCompositeProgramDesc` must satisfy the Complete-form assembly contract at BUILD "
	"time");
static_assert(CountVersionDirectives(KSdfVersionLine) == 1u && FirstLineOf(KSdfVersionLine) == "#version 450",
	"B5-VoxelSDF: the ONE prologue literal is a single `#version 450` line");
static_assert(KSdfCullProgramParts.size() == 8u && KSdfCompositeProgramParts.size() == 10u,
	"B5-VoxelSDF: the cull program is [Preamble] + 2 * 3 block slices + [tail] == 8 parts and the compose "
	"program 2 * 4 + 2 == 10");
static_assert(KSdfCullProgramDesc.Stage == EShaderStageType::Compute
		&& KSdfCompositeProgramDesc.Stage == EShaderStageType::Compute,
	"B5-VoxelSDF: both kernels are compute stages (the stage `CompileGlslStageToSpirv` is handed)");
static_assert(KSdfCullProgramBlockParts.size() == 3u && KSdfCompositeProgramBlockParts.size() == 4u,
	"B5-VoxelSDF: three declarations in the cull kernel, four in the compose kernel (it also reads the "
	"asset arena) -- exactly the marker counts the plugin's `.glsl` files carry");

namespace Detail
{

/// @brief How many times `Needle` occurs in `Haystack` (0 for an empty needle, which has no identity).
[[nodiscard]] inline std::size_t CountOf(std::string_view Haystack, std::string_view Needle)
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

/// @brief Prints a reconciliation through `std::printf` so a reader of the log can compare the two
///        digests WITHOUT trusting the boolean that follows it.
inline void PrintReconciliation(const char* Kernel, std::size_t AssembledBytes, std::size_t LegacyBytes,
	const FMaterialHash128& AssembledDigest, const FMaterialHash128& LegacyDigest)
{
	std::printf(
		"[B5-VoxelSDF] %s: assembled %zu B sha256=%s | legacy %zu B sha256=%s\n", Kernel, AssembledBytes,
		AssembledDigest.ToHexString().c_str(), LegacyBytes, LegacyDigest.ToHexString().c_str());
}

} // namespace Detail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The descs really describe the two programs (the prologue, the part count, every declaration)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5VoxelSdfProgramDescriptions()
{
	Expect(KSdfCullProgramDesc.Id == "VoxelSDF.CullObjectsToClipmap",
		"B5VoxelSdf.A1: the cull program id is the stable name the pipeline's DebugName uses");
	Expect(KSdfCompositeProgramDesc.Id == "VoxelSDF.CompositeObjects",
		"B5VoxelSdf.A2: the compose program id is the stable name the pipeline's DebugName uses");
	Expect(KSdfCullProgramDesc.Parts.data() == KSdfCullProgramParts.data()
			&& KSdfCullProgramDesc.Parts.size() == KSdfCullProgramParts.size(),
		"B5VoxelSdf.A3: the cull desc's parts ARE the static table (no copy, no second truth source)");
	Expect(KSdfCompositeProgramDesc.Parts.data() == KSdfCompositeProgramParts.data()
			&& KSdfCompositeProgramDesc.Parts.size() == KSdfCompositeProgramParts.size(),
		"B5VoxelSdf.A4: the compose desc's parts ARE the static table");
	Expect(KSdfCullProgramDesc.Defines.empty() && KSdfCompositeProgramDesc.Defines.empty(),
		"B5VoxelSdf.A5: `Defines` is reserved this batch, so the shipped descs carry none");

	// Part 0 is the Preamble and it is nothing but the version banner: the pre-F2 path had the banner in
	// the MODULE, where any other caller could have prepended a second one.
	Expect(!KSdfCullProgramParts.empty()
			&& KSdfCullProgramParts[0].Type == EShaderProgramPartType::Preamble
			&& KSdfCullProgramParts[0].Text == KSdfVersionLine,
		"B5VoxelSdf.A6: part 0 of the cull program is the Preamble, carrying exactly '#version 450\\n'");
	Expect(!KSdfCompositeProgramParts.empty()
			&& KSdfCompositeProgramParts[0].Type == EShaderProgramPartType::Preamble
			&& KSdfCompositeProgramParts[0].Text == KSdfVersionLine,
		"B5VoxelSdf.A7: part 0 of the compose program is the Preamble, carrying exactly '#version 450\\n'");

	// Exactly one Preamble and exactly one `#version` ACROSS THE PARTS: the check reads the parts, and the
	// assembler only ever ADDS `#undef` / `#define` lines between them, so this is the count of the bytes.
	std::size_t CullPreambles     = 0u;
	std::size_t CullVersions      = 0u;
	std::size_t CullBlocks        = 0u;
	std::size_t CompositeBlocks   = 0u;
	std::size_t CompositeVersions = 0u;
	for (const FShaderProgramPart& Part : KSdfCullProgramParts)
	{
		if (Part.Type == EShaderProgramPartType::Preamble)
		{
			++CullPreambles;
		}
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++CullBlocks;
			Expect(!Part.Text.empty(),
				"B5VoxelSdf.A8: every cull block part carries its generated declaration");
			Expect(Part.Binding.empty() && Part.BindingMacro.empty(),
				"B5VoxelSdf.A9: no cull block part names a binding token (its `.block` bakes the slot / it "
				"is a push constant)");
		}
		CullVersions += CountVersionDirectives(Part.Text);
	}
	for (const FShaderProgramPart& Part : KSdfCompositeProgramParts)
	{
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			++CompositeBlocks;
			Expect(!Part.Text.empty(),
				"B5VoxelSdf.A10: every compose block part carries its generated declaration");
			Expect(Part.Binding.empty() && Part.BindingMacro.empty(),
				"B5VoxelSdf.A11: no compose block part names a binding token");
		}
		CompositeVersions += CountVersionDirectives(Part.Text);
	}
	Expect(CullPreambles == 1u && CullVersions == 1u,
		"B5VoxelSdf.A12: the cull program has ONE Preamble carrying the ONE '#version' directive");
	Expect(CompositeVersions == 1u,
		"B5VoxelSdf.A13: the compose program carries exactly ONE '#version' directive");
	Expect(CullBlocks == 3u && CompositeBlocks == 4u,
		"B5VoxelSdf.A14: three block declarations in the cull program and four in the compose program");

	// Each declaration sits at the index its marker occupied in the literal: the position IS the list.
	Expect(KSdfCullProgramParts[2].Type == EShaderProgramPartType::BlockDeclaration
			&& KSdfCullProgramParts[2].Text == std::string_view(KSdfComposeObjectsBlockGlsl),
		"B5VoxelSdf.A15: cull part 2 is the compose-object array (marker order, binding 12)");
	Expect(KSdfCullProgramParts[4].Type == EShaderProgramPartType::BlockDeclaration
			&& KSdfCullProgramParts[4].Text == std::string_view(KSdfCulledObjectsBlockGlsl),
		"B5VoxelSdf.A16: cull part 4 is the READ/WRITE culled list (this kernel appends with `atomicAdd`)");
	Expect(KSdfCullProgramParts[6].Type == EShaderProgramPartType::BlockDeclaration
			&& KSdfCullProgramParts[6].Text == std::string_view(KSdfCullPushBlockGlsl),
		"B5VoxelSdf.A17: cull part 6 is the push-constant range (48 B)");
	Expect(KSdfCompositeProgramParts[4].Type == EShaderProgramPartType::BlockDeclaration
			&& KSdfCompositeProgramParts[4].Text == std::string_view(KSdfCulledObjectsRoBlockGlsl),
		"B5VoxelSdf.A18: compose part 4 is the READ-ONLY culled list (this kernel only walks it)");
	Expect(KSdfCompositeProgramParts[6].Type == EShaderProgramPartType::BlockDeclaration
			&& KSdfCompositeProgramParts[6].Text == std::string_view(KSdfAssetWordsBlockGlsl)
			&& KSdfCompositeProgramParts[8].Type == EShaderProgramPartType::BlockDeclaration
			&& KSdfCompositeProgramParts[8].Text == std::string_view(KSdfCompositePushBlockGlsl),
		"B5VoxelSdf.A19: compose parts 6 and 8 are the asset arena (14) and the push range (80 B)");
	Expect(CountShaderBlockMarkers(KSdfCullObjectsGlsl) == KSdfCullProgramBlockParts.size()
			&& CountShaderBlockMarkers(KSdfCompositeObjectsGlsl) == KSdfCompositeProgramBlockParts.size(),
		"B5VoxelSdf.A20: one '//@MAHO_UBO_BLOCK@' marker per generated declaration in each `.glsl` -- the "
		"fact the part tables are built from");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The cull kernel: length, bytes and SHA-256 against the retained PRE-F2 oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5VoxelSdfCullKernelReconciliation()
{
	const std::string Assembled = BuildSdfCullKernelSource();
	const std::string LegacyBody = BuildSdfCullKernelSourceLegacy();

	// The pre-F2 production bytes were the module's `"#version 450\n"` followed by this body, so the
	// oracle for the WHOLE stage is that one line plus the retained splice -- reconstructed here ONCE, in
	// the test, because the prologue moved from the caller into the desc (block D grades that movement).
	const std::string PreF2 = std::string(KSdfVersionLine) + LegacyBody;

	const FMaterialHash128 AssembledDigest = Detail::DigestOf(Assembled);
	const FMaterialHash128 PreF2Digest     = Detail::DigestOf(PreF2);
	Detail::PrintReconciliation("CullObjectsToClipmap", Assembled.size(), PreF2.size(), AssembledDigest,
		PreF2Digest);

	// Length FIRST: two empty buffers must never be able to "match".
	Expect(!Assembled.empty() && !LegacyBody.empty(),
		"B5VoxelSdf.B1: neither the assembled program nor its oracle is empty");
	Expect(Assembled.size() == PreF2.size(),
		"B5VoxelSdf.B2: the assembled cull program is the SAME LENGTH as the pre-F2 bytes");
	Expect(Assembled == PreF2, "B5VoxelSdf.B3: ... and the SAME BYTES (the migration changed no shader text)");
	Expect(AssembledDigest == PreF2Digest,
		"B5VoxelSdf.B4: ... and the SAME SHA-256 (truncated to the engine's 128-bit digest)");
	Expect(Assembled.substr(KSdfVersionLine.size()) == LegacyBody,
		"B5VoxelSdf.B5: removing the ONE prologue line leaves exactly the retained legacy body -- the desc "
		"adds the directive and changes nothing else");
	Expect(Detail::CountOf(Assembled, KShaderBlockMarker) == 0u,
		"B5VoxelSdf.B6: zero leftover '//@MAHO_UBO_BLOCK@' markers reach the compiler");
	Expect(CountVersionDirectives(Assembled) == 1u,
		"B5VoxelSdf.B7: the assembled cull program carries exactly ONE '#version' directive");
	Expect(Assembled.starts_with(KSdfVersionLine),
		"B5VoxelSdf.B8: ... and it is the FIRST line (glslang accepts the directive only as the first token)");
	Expect(Detail::CountOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& Detail::CountOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		"B5VoxelSdf.B9: no block part carries a binding token, so the assembler emits no `#undef` / "
		"`#define` pair -- byte for byte what the pre-F2 splice emitted");
	Expect(Detail::CountOf(Assembled, std::string_view(KSdfComposeObjectsBlockGlsl)) == 1u
			&& Detail::CountOf(Assembled, std::string_view(KSdfCulledObjectsBlockGlsl)) == 1u
			&& Detail::CountOf(Assembled, std::string_view(KSdfCullPushBlockGlsl)) == 1u,
		"B5VoxelSdf.B10: each of the three generated declarations appears exactly ONCE (no duplicate splice)");
	Expect(AssembleShaderProgram(KSdfCullProgramDesc) == Assembled,
		"B5VoxelSdf.B11: the entry point IS `AssembleShaderProgram(KSdfCullProgramDesc)` -- one assembly "
		"path, no second one, and it is deterministic");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The compose kernel: the same reconciliation, with four declarations
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5VoxelSdfCompositeKernelReconciliation()
{
	const std::string Assembled = BuildSdfCompositeKernelSource();
	const std::string LegacyBody = BuildSdfCompositeKernelSourceLegacy();
	const std::string PreF2 = std::string(KSdfVersionLine) + LegacyBody;

	const FMaterialHash128 AssembledDigest = Detail::DigestOf(Assembled);
	const FMaterialHash128 PreF2Digest     = Detail::DigestOf(PreF2);
	Detail::PrintReconciliation("CompositeObjects", Assembled.size(), PreF2.size(), AssembledDigest,
		PreF2Digest);

	Expect(!Assembled.empty() && !LegacyBody.empty(),
		"B5VoxelSdf.C1: neither the assembled program nor its oracle is empty");
	Expect(Assembled.size() == PreF2.size(),
		"B5VoxelSdf.C2: the assembled compose program is the SAME LENGTH as the pre-F2 bytes");
	Expect(Assembled == PreF2,
		"B5VoxelSdf.C3: ... and the SAME BYTES (the migration changed no shader text)");
	Expect(AssembledDigest == PreF2Digest,
		"B5VoxelSdf.C4: ... and the SAME SHA-256");
	Expect(Assembled.substr(KSdfVersionLine.size()) == LegacyBody,
		"B5VoxelSdf.C5: removing the ONE prologue line leaves exactly the retained legacy body");
	Expect(Detail::CountOf(Assembled, KShaderBlockMarker) == 0u,
		"B5VoxelSdf.C6: zero leftover '//@MAHO_UBO_BLOCK@' markers reach the compiler");
	Expect(CountVersionDirectives(Assembled) == 1u,
		"B5VoxelSdf.C7: the assembled compose program carries exactly ONE '#version' directive");
	Expect(Assembled.starts_with(KSdfVersionLine),
		"B5VoxelSdf.C8: ... and it is the FIRST line");
	Expect(Detail::CountOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& Detail::CountOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		"B5VoxelSdf.C9: no block part carries a binding token, so no `#undef` / `#define` pair is emitted");
	Expect(Detail::CountOf(Assembled, std::string_view(KSdfComposeObjectsBlockGlsl)) == 1u
			&& Detail::CountOf(Assembled, std::string_view(KSdfCulledObjectsRoBlockGlsl)) == 1u
			&& Detail::CountOf(Assembled, std::string_view(KSdfAssetWordsBlockGlsl)) == 1u
			&& Detail::CountOf(Assembled, std::string_view(KSdfCompositePushBlockGlsl)) == 1u,
		"B5VoxelSdf.C10: each of the four generated declarations appears exactly ONCE");
	Expect(AssembleShaderProgram(KSdfCompositeProgramDesc) == Assembled,
		"B5VoxelSdf.C11: the entry point IS `AssembleShaderProgram(KSdfCompositeProgramDesc)` -- one "
		"assembly path, no second one, and it is deterministic");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. The prologue moved into the desc (it was the MODULE's line before F2) and was not duplicated
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5VoxelSdfPrologueOwnership()
{
	// The retained oracle is the PRE-F2 BUILD of the body: it carries no directive, because the module
	// prepended one. That is exactly the fact that makes the desc's `Preamble` part the owner now.
	Expect(CountVersionDirectives(BuildSdfCullKernelSourceLegacy()) == 0u
			&& CountVersionDirectives(BuildSdfCompositeKernelSourceLegacy()) == 0u,
		"B5VoxelSdf.D1: the pre-F2 bodies carried NO '#version' -- the module prepended it");
	Expect(CountVersionDirectives(BuildSdfCullKernelSource()) == 1u
			&& CountVersionDirectives(BuildSdfCompositeKernelSource()) == 1u,
		"B5VoxelSdf.D2: the migrated entry points return a COMPLETE stage with exactly ONE directive, so "
		"`VoxelSDFModule.cpp` must compile them VERBATIM (a prepended second one is refused by glslang)");
	Expect(FirstLineOf(BuildSdfCullKernelSource()) == "#version 450",
		"B5VoxelSdf.D3: the cull stage's first line IS the directive");
	Expect(FirstLineOf(BuildSdfCompositeKernelSource()) == "#version 450",
		"B5VoxelSdf.D4: the compose stage's first line IS the directive");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The contract is really IN the path (two mutations of the shipped desc, each with its named reason)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestB5VoxelSdfContractIsEnforced()
{
	// E1: dropping the Preamble is refused -- the desc, not the module, is what guarantees the directive.
	const FShaderProgramDesc NoPreamble{
		"VoxelSDF.CullObjectsToClipmap",
		EShaderStageType::Compute,
		std::span<const FShaderProgramPart>{ KSdfCullProgramParts.data() + 1u,
			KSdfCullProgramParts.size() - 1u },
	};
	const EShaderProgramAssemblyViolation NoPreambleViolation = CheckShaderProgramDesc(NoPreamble).Violation;
	if (NoPreambleViolation != EShaderProgramAssemblyViolation::MissingPreamble)
	{
		std::printf("[B5-VoxelSDF] expected MissingPreamble, got %s\n", ToString(NoPreambleViolation));
	}
	Expect(NoPreambleViolation == EShaderProgramAssemblyViolation::MissingPreamble,
		"B5VoxelSdf.E1: a cull desc without its Preamble is refused as MissingPreamble");

	// E2: splicing one declaration twice is refused by IDENTITY -- the defect a second `replace` used to
	// produce silently (a GLSL redeclaration that only glslang would report).
	std::vector<FShaderProgramPart> Duplicated(KSdfCullProgramParts.begin(), KSdfCullProgramParts.end());
	Duplicated.push_back(KSdfCullProgramParts[2]);
	const FShaderProgramDesc DuplicatedDesc{
		"VoxelSDF.CullObjectsToClipmap",
		EShaderStageType::Compute,
		std::span<const FShaderProgramPart>{ Duplicated.data(), Duplicated.size() },
	};
	const EShaderProgramAssemblyViolation DuplicatedViolation =
		CheckShaderProgramDesc(DuplicatedDesc).Violation;
	if (DuplicatedViolation != EShaderProgramAssemblyViolation::DuplicatedPart)
	{
		std::printf("[B5-VoxelSDF] expected DuplicatedPart, got %s\n", ToString(DuplicatedViolation));
	}
	Expect(DuplicatedViolation == EShaderProgramAssemblyViolation::DuplicatedPart,
		"B5VoxelSdf.E2: a desc that splices the same declaration twice is refused as DuplicatedPart");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The suite entry point (`Main.cpp` calls this once)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunB5VoxelSdfAssemblyTests()
{
	std::printf("[B5-VoxelSDF] F2 assembly suite: two L1 compute kernels (`VoxelSDF.CullObjectsToClipmap`, "
		"`VoxelSDF.CompositeObjects`)\n");
	TestB5VoxelSdfProgramDescriptions();
	TestB5VoxelSdfCullKernelReconciliation();
	TestB5VoxelSdfCompositeKernelReconciliation();
	TestB5VoxelSdfPrologueOwnership();
	TestB5VoxelSdfContractIsEnforced();
}

} // namespace MahoSandboxB5VoxelSdf