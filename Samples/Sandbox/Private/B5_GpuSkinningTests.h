/// @file
/// @brief ACCEPTANCE SUITE for B5 / F2 — `Render.GpuSkinCompute`, the GPU skinning kernel migrated onto
///        `FShaderProgramDesc` (`docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md` G4 / F2).
///
/// ## Contract of this header (the "one program, one test file" rhythm of the B5 batch)
///
///   1. It is the ONLY test header of this batch. `Samples/Sandbox/Private/Main.cpp` includes it AFTER the
///      `Expect(bool, const char*)` primitive is declared and calls `RunB5GpuSkinningAssemblyTests()` once,
///      near the end of `main()`. Nothing else here is wired: no shared test file, no `Main.cpp`, no other
///      plugin's suite.
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The contract's validator
///      (`CheckShaderProgramDesc`) is `constexpr` over the description's PARTS and the assembler is a
///      `std::string` append loop, so "the shader text this program compiles is exactly the text it
///      compiled before" is a CI result in a process that never created a `VkDevice`.
///   3. The ORACLE is independent: `BuildGpuSkinComputeSourceLegacy()` is the PRE-F2 assembly of the very
///      same kernel, kept verbatim in `Render/GpuSkinning.h` and marked `DIAGNOSTIC-ONLY`. The two strings
///      are compared by LENGTH, by BYTES and by SHA-256, so a byte of drift in any part, in the block's
///      position or in the prologue fails.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two empty
///      strings.
///
/// ## What the migration replaced (and what this suite therefore pins)
///
/// The kernel used to be a `std::string` built by one append sequence plus a marker search:
///
///     const std::size_t At = KGpuSkinComputeGlsl.find(KGpuSkinBlockMarker);
///     std::string Source{ KGpuSkinComputeGlsl.substr(0u, At) };         // the caller owned the prologue
///     Source.append(GpuSkinLayoutDetail::KGpuSkinPushBlockGlsl);       // ... and the splice position
///     Source.append(KGpuSkinComputeGlsl.substr(At + KGpuSkinBlockMarker.size()));
///
/// It is now one `FShaderProgramDesc` (`KGpuSkinComputeProgramDesc`) walked by the renderer's ONE
/// assembler. Two properties have to hold for the swap to be a no-op, and each is graded below:
///   * the BYTES are identical (block A: length + byte equality + SHA-256 + the marker / `#version`
///     counts, plus "the parts' byte sum IS the assembled length" and "the three parts concatenated by
///     hand equal the assembler's output");
///   * the DESC says what the old code did (block B: three parts, their types and order, the `Id`, the
///     stage, and the generated declaration at index 1 with no binding token).
///
/// ## The kernel's shape, as numbers this suite pins
///
///   - **1 parameter block**: `GpuSkinPushConstants` (32 B, a PUSH CONSTANT). It bakes no `binding` into its
///     generated declaration, so the block part carries NO `GD_UBO_BINDING` token and the assembler emits
///     no `#undef` / `#define` pair -- that is why the assembled bytes are the literal's plus the block's;
///   - **1 marker-carrying `.glsl` source**: `KGpuSkinComputeGlsl` is a COMPLETE single-file stage (its
///     FIRST line is `#version 450`), so its desc is built by ONE `MakeMarkedProgramParts` call with
///     `bFirstSliceIsPreamble = true` and is THREE parts: `[Preamble][PUSH BLOCK][tail]`;
///   - **1 assembly point migrated** (`BuildGpuSkinComputeSource`) and **1 legacy oracle**
///     (`BuildGpuSkinComputeSourceLegacy`).
///
/// ## Why the digest is the engine's own SHA-256
///
/// The digest is `Maho::FMaterialHasher` -- the FIPS 180-4 SHA-256 the material DDC already keys on -- so
/// this batch adds no new SHA-256 to the repository. It exposes the first 128 bits; that is 2^-128
/// collision resistance for a reconciliation, and it is never the only evidence: the full bytes are
/// compared as well, so a (hypothetical) digest collision cannot make this suite pass.
#pragma once

#include <Material/MaterialShaderABI.h>
#include <Render/GpuSkinning.h>
#include <Render/ShaderProgramDesc.h>

#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

namespace MahoSandboxB5GpuSkin
{

// The assembly contract's own names (`Render/ShaderProgramDesc.h`), then the kernel's
// (`Render/GpuSkinning.h`). Aliases, not `using namespace`: this header is included into `Main.cpp`'s TU
// and must not import anything into it.
using Maho::AssembleShaderProgram;
using Maho::CheckShaderProgramDesc;
using Maho::CountShaderBlockMarkers;
using Maho::CountVersionDirectives;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::FirstLineOf;
using Maho::FShaderProgramDesc;
using Maho::FShaderProgramPart;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::KShaderBlockMarker;

using Maho::BuildGpuSkinComputeSource;
using Maho::BuildGpuSkinComputeSourceLegacy;
using Maho::KGpuSkinBlockMarker;
using Maho::KGpuSkinComputeGlsl;
using Maho::KGpuSkinComputeProgramDesc;
using Maho::KGpuSkinComputeProgramParts;
using Maho::KGpuSkinGlslOutputMarker;
using Maho::KGpuSkinGlslThreadGroupMarker;
using Maho::KGpuSkinPushConstantBytes;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a desc that could not be assembled does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// `static_assert` is the strongest possible witness that the composition is DATA: a desc built from a
// run-time string could not appear here at all. The plugin's own header already pins the desc it ships;
// this suite pins the SAME desc again, independently, which is what catches a desc that was quietly made
// runtime-only or edited in the header without the suite noticing.

static_assert(CheckShaderProgramDesc(KGpuSkinComputeProgramDesc).IsLegal(),
	"B5: `Render.GpuSkinCompute` must satisfy the assembly contract at BUILD time");

// The desc's identity: a stable `Render.*` Id (diagnostics now, the F3 cache key later), the stage the
// bytes compile as (a FIELD, so a rename cannot silently change it), and the reserved `Defines` list
// EMPTY (the contract REFUSES a non-empty one rather than ignoring it).
static_assert(KGpuSkinComputeProgramDesc.Id == "Render.GpuSkinCompute",
	"B5: the desc carries the stable program Id `Render.GpuSkinCompute`");
static_assert(KGpuSkinComputeProgramDesc.Stage == EShaderStageType::Compute,
	"B5: the kernel's bytes compile as a COMPUTE stage");
static_assert(KGpuSkinComputeProgramDesc.Defines.empty(),
	"B5: no desc fills `Defines` -- the field is reserved and refused, never silently ignored");

// The kernel's shape, as a BUILD-time fact: `KGpuSkinComputeGlsl` is a COMPLETE single-file stage, so the
// ONE `MakeMarkedProgramParts` call (1 block, `bFirstSliceIsPreamble = true`) must produce exactly
// `[Preamble][BlockDeclaration][SourceText]`.
static_assert(KGpuSkinComputeProgramParts.size() == 3u,
	"B5: `Render.GpuSkinCompute` is THREE parts -- [Preamble: the kernel up to the marker][the generated "
	"push-constant declaration][the kernel after it]");
static_assert(KGpuSkinComputeProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KGpuSkinComputeProgramParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KGpuSkinComputeProgramParts[2].Type == EShaderProgramPartType::SourceText,
	"B5: the three parts are the Preamble, the block declaration and a SourceText, in that order -- the "
	"prologue is a part TYPE, never a caller's append");
static_assert(FirstLineOf(KGpuSkinComputeProgramParts[0].Text) == "#version 450"
		&& KGpuSkinComputeProgramParts[0].Text.starts_with("#version 450\n"),
	"B5: the Preamble's FIRST line is exactly '#version 450' (glslang accepts the directive only as the "
	"first token of the stage)");
static_assert(KGpuSkinComputeProgramParts[1].Binding.empty()
		&& KGpuSkinComputeProgramParts[1].BindingMacro.empty(),
	"B5: the push-constant block part carries NO slot token -- a push constant is not descriptor-backed, "
	"so the assembler must emit no `#undef` / `#define GD_UBO_BINDING` line");
static_assert(KGpuSkinComputeProgramParts[1].Text.ends_with("};\n"),
	"B5: the generated push-constant declaration ends with '};' plus a line break, so the marker line's "
	"own '\\n' (the first byte of part 2) still terminates it");

// The directive lives in the Preamble and ONLY there: the kernel's literal carries exactly one, the tail
// carries none, and the marker the desc consumed is the SHARED token (`//@MAHO_UBO_BLOCK@`), not a
// second spelling that would make the migration greppable only half-way.
static_assert(CountVersionDirectives(KGpuSkinComputeGlsl) == 1u
		&& CountVersionDirectives(KGpuSkinComputeProgramParts[0].Text) == 1u
		&& CountVersionDirectives(KGpuSkinComputeProgramParts[2].Text) == 0u,
	"B5: the kernel literal carries exactly ONE `#version`, it is inside the Preamble part, and the tail "
	"carries none");
static_assert(CountShaderBlockMarkers(KGpuSkinComputeGlsl) == 1u
		&& KGpuSkinBlockMarker == KShaderBlockMarker,
	"B5: the kernel carries exactly ONE shared `//@MAHO_UBO_BLOCK@` marker, and the plugin's marker "
	"constant IS the shared one (one spelling codebase-wide)");

namespace B5GpuSkinDetail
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

/// @brief How many of them carry a macro slot token (ZERO here: the push constant is literal-free).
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

/// @brief Asserts the facts that hold for the ASSEMBLED kernel, desc or not.
///
/// These are the production results the batch exists for: a marker that survived into the source would
/// reach glslang as a comment, i.e. a kernel reading a push constant that was never declared, and a second
/// `#version` is not even legal GLSL. The two content markers are the ones
/// `FGpuSkinningContext::Initialize` refuses to compile without, so a migration that dropped a line of the
/// body must fail here first.
inline void ExpectAssembledShape(std::string_view Prefix, std::string_view Assembled)
{
	Expect(Assembled.starts_with("#version 450\n"),
		(std::string(Prefix) + ": the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Assembled) == 1u,
		(std::string(Prefix) + ": exactly ONE '#version' directive").c_str());
	Expect(CountOccurrencesOf(Assembled, KShaderBlockMarker) == 0u,
		(std::string(Prefix) + ": ZERO leftover '//@MAHO_UBO_BLOCK@' markers").c_str());
	Expect(CountOccurrencesOf(Assembled, KGpuSkinGlslThreadGroupMarker) == 1u,
		(std::string(Prefix) + ": the kernel still declares its workgroup width ('local_size_x = 64'), "
			"which is the marker `FGpuSkinningContext::Initialize` verifies").c_str());
	Expect(CountOccurrencesOf(Assembled, KGpuSkinGlslOutputMarker) == 1u,
		(std::string(Prefix) + ": the kernel still writes 'SkinnedVertices[VertexIndex].CurrTangent' -- "
			"the output marker the driver refuses to compile without").c_str());
	Expect(CountOccurrencesOf(Assembled, "#undef GD_UBO_BINDING") == 0u
			&& CountOccurrencesOf(Assembled, "#define GD_UBO_BINDING") == 0u,
		(std::string(Prefix) + ": no 'GD_UBO_BINDING' macro line at all -- a PUSH CONSTANT `.block` bakes "
			"no binding into its generated declaration").c_str());
	Expect(CountOccurrencesOf(Assembled, "layout(push_constant, std430) uniform GpuSkinPushConstants") == 1u,
		(std::string(Prefix) + ": the generated push-constant declaration is spliced exactly ONCE, at the "
			"position its marker occupied").c_str());
}

/// @brief The reconciliation of `Render.GpuSkinCompute`: the desc bytes vs its retained oracle.
///
/// `Prefix` names the program so a failure is a diagnosis and not "some skinning shader":
///   1. the desc satisfies the assembly contract (again, at run time, on the same object the builder uses);
///   2. the digest is FED (a reconciliation of two empty strings would also "agree");
///   3. the assembled source is non-empty;
///   4. the two paths produce the same LENGTH;
///   5. HARD: the same BYTES as the `DIAGNOSTIC-ONLY` pre-desc builder;
///   6. HARD: the same SHA-256 digest -- printed, so a reader can compare the evidence without trusting
///      the boolean below it;
///   7. the prologue / `#version` / zero-marker / content-marker facts (see `ExpectAssembledShape`);
///   8. the PARTS' byte sum IS the assembled length -- the property that proves the assembler added no
///      macro lines, i.e. that the block part was not given a `Binding` by mistake;
///   9. no block part carries a slot token, and the desc declares exactly ONE block;
///  10. the desc's parts concatenated BY HAND equal the assembler's output -- an independent witness that
///      the assembler neither reorders nor embellishes the list.
inline void ExpectReconciled(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::string_view Assembled, std::string_view Legacy)
{
	const FMaterialHash128 AssembledDigest = DigestOf(Assembled);
	const FMaterialHash128 LegacyDigest    = DigestOf(Legacy);
	std::printf("[B5] %.*s: desc %s (%zu B) / legacy %s (%zu B)\n", static_cast<int>(Prefix.size()),
		Prefix.data(), AssembledDigest.ToHexString().c_str(), Assembled.size(),
		LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(CheckShaderProgramDesc(Desc).IsLegal(),
		(std::string(Prefix) + ": the desc satisfies the assembly contract").c_str());
	Expect(AssembledDigest.IsValid(),
		(std::string(Prefix) + ": the digest of the desc-driven source is fed (non-zero)").c_str());
	Expect(!Assembled.empty(),
		(std::string(Prefix) + ": the desc-driven source is not empty (the facts below would hold for \"\")")
			.c_str());
	Expect(Assembled.size() == Legacy.size(),
		(std::string(Prefix) + ": the desc path and the pre-desc path produce the same LENGTH").c_str());
	Expect(Assembled == Legacy,
		(std::string(Prefix) + ": HARD: the desc-driven source is BYTE-IDENTICAL to the pre-desc source")
			.c_str());
	Expect(AssembledDigest == LegacyDigest,
		(std::string(Prefix) + ": HARD: both paths hash to the same SHA-256 digest").c_str());

	ExpectAssembledShape(Prefix, Assembled);

	Expect(SumOfPartBytes(Desc) == Assembled.size(),
		(std::string(Prefix) + ": the parts' byte sum IS the assembled length -- the assembler inserted no "
			"`#undef` / `#define` line, i.e. the block part carries no `Binding`").c_str());
	Expect(CountBoundBlockParts(Desc) == 0u && CountBlockParts(Desc) == 1u,
		(std::string(Prefix) + ": the desc declares exactly ONE block and it carries no macro slot token")
			.c_str());

	// The hand concatenation of the parts. This is deliberately NOT `AssembleShaderProgram`: it is the
	// spec of what the assembler is allowed to do with a binding-free part list, spelled out here.
	const std::string HandJoined = std::string(Desc.Parts[0].Text) + std::string(Desc.Parts[1].Text)
		+ std::string(Desc.Parts[2].Text);
	Expect(HandJoined == Assembled,
		(std::string(Prefix) + ": the desc's three parts concatenated BY HAND equal the assembler's output "
			"-- no reordering, no inserted line").c_str());
}

} // namespace B5GpuSkinDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The ONE assembly point — the desc vs its retained `DIAGNOSTIC-ONLY` oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB5GpuSkinningAssembly()
{
	B5GpuSkinDetail::ExpectReconciled("B5.A1 Render.GpuSkinCompute", KGpuSkinComputeProgramDesc,
		BuildGpuSkinComputeSource(), BuildGpuSkinComputeSourceLegacy());

	// A2: the production builder IS `AssembleShaderProgram(its desc)` -- there is no second assembly path,
	// and in particular no `find` left on this path (the pre-F2 splice is the oracle above and nothing
	// else).
	Expect(BuildGpuSkinComputeSource() == AssembleShaderProgram(KGpuSkinComputeProgramDesc),
		"B5.A2: `BuildGpuSkinComputeSource()` IS `AssembleShaderProgram(KGpuSkinComputeProgramDesc)`");

	// A3: the assembled bytes are the literal's bytes with the marker line replaced in place: the head and
	// the tail survive on both sides of the declaration, and the declaration sits where the marker sat.
	const std::string Assembled = BuildGpuSkinComputeSource();
	const std::string_view Head  = KGpuSkinComputeProgramParts[0].Text;
	const std::string_view Block = KGpuSkinComputeProgramParts[1].Text;
	const std::string_view Tail  = KGpuSkinComputeProgramParts[2].Text;
	Expect(Assembled.starts_with(Head) && Assembled.ends_with(Tail),
		"B5.A3: the kernel's own text survives on BOTH sides of the spliced declaration (head is a prefix, "
		"tail is a suffix)");
	Expect(Assembled.size() == Head.size() + Block.size() + Tail.size(),
		"B5.A4: the assembly is EXACTLY head + block + tail -- the marker's own text is consumed and nothing "
		"else is added or removed");
	Expect(Assembled.find(KGpuSkinBlockMarker) == std::string::npos
			&& KGpuSkinComputeGlsl.find(KGpuSkinBlockMarker) != std::string_view::npos,
		"B5.A5: the FROZEN `.glsl` still carries its ONE marker (that is what the oracle splices), while the "
			"assembled source the compiler is handed has none");
	Expect(KGpuSkinComputeGlsl.starts_with(Head),
		"B5.A6: the Preamble part IS the literal's own head (the whole `#version` line and the declarations "
			"above the block) -- `bFirstSliceIsPreamble` did not fabricate a prologue");

	// A7: the digest of the assembled source is printed once more next to the byte count, so a reviewer
	// comparing two branches has the reconciliation's evidence in the log without reading the strings.
	std::printf("[B5] B5.A7 Render.GpuSkinCompute: %s (%zu B, one block of %zu B, push constant %u B)\n",
		B5GpuSkinDetail::DigestOf(Assembled).ToHexString().c_str(), Assembled.size(), Block.size(),
		static_cast<unsigned>(KGpuSkinPushConstantBytes));
	Expect(KGpuSkinPushConstantBytes == 32u,
		"B5.A7: the spliced declaration and the pipeline range still describe the SAME 32 B push-constant "
		"range (`KGpuSkinPushConstantBytes` IS the generated `KGpuSkinPushBlockBytes`)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The desc says what the old code did — three parts, their order, the block at index 1
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void TestB5GpuSkinningProgramShape()
{
	const FShaderProgramDesc& Desc = KGpuSkinComputeProgramDesc;

	// B1: the preamble is part 0, it is the type that OWNS the directive, and it carries no binding (a
	// `Binding` on a `Preamble` is a contract violation the assembler refuses).
	Expect(!Desc.Parts.empty() && Desc.Parts[0].Type == EShaderProgramPartType::Preamble
			&& Desc.Parts[0].Binding.empty() && Desc.Parts[0].BindingMacro.empty(),
		"B5.B1: part 0 IS the `Preamble` and carries no `Binding` / `BindingMacro`");
	Expect(Desc.Parts[0].Text.size() > std::string_view{ "#version 450\n" }.size(),
		"B5.B2: the Preamble holds the whole head of the kernel (the directive LINE plus the declarations "
		"above the block), not just the directive");

	// B3: the block part IS the generated declaration -- compared by TEXT against the part list, and the
	// part list is what the header pins against `KGpuSkinPushBlockGlsl` at build time.
	Expect(Desc.Parts[1].Type == EShaderProgramPartType::BlockDeclaration
			&& !Desc.Parts[1].Text.empty() && Desc.Parts[1].Binding.empty(),
		"B5.B3: part 1 IS the push-constant `BlockDeclaration`, with no slot token");
	Expect(Desc.Parts[1].Text.find("//@MAHO_UBO_BLOCK@") == std::string_view::npos,
		"B5.B4: the block part carries the generated DECLARATION, never the marker it replaces");
	Expect(Desc.Parts[1].Text.find("uniform GpuSkinPushConstants") != std::string_view::npos
			&& Desc.Parts[1].Text.find("GpuSkinDispatchDesc Dispatch") != std::string_view::npos,
		"B5.B5: ... and that declaration names the block and the record the kernel reads "
			"(`Dispatch.VertexCount` ...)");

	// B6: the tail is the rest of the kernel -- it must still contain `main` and the palette helper, i.e.
	// the body that reads the declaration is in the SAME part order the old splice produced.
	Expect(Desc.Parts[2].Type == EShaderProgramPartType::SourceText
			&& Desc.Parts[2].Text.find("mat4 LoadBoneMatrix(") != std::string_view::npos
			&& Desc.Parts[2].Text.find("void main()") != std::string_view::npos,
		"B5.B6: part 2 is the kernel AFTER the declaration, still holding `LoadBoneMatrix` and `main`");

	// B7: the three parts are three DIFFERENT texts (the identity rule the `DuplicatedPart` violation
	// names), and their order is the byte order.
	Expect(!Desc.Parts[0].Text.empty() && !Desc.Parts[2].Text.empty()
			&& Desc.Parts[0].Text.data() != Desc.Parts[2].Text.data(),
		"B5.B7: the head and the tail are two distinct slices of the literal (no text is used twice)");
	Expect(Desc.Parts[0].Text.back() == '\n' && Desc.Parts[2].Text.front() == '\n',
		"B5.B8: the marker line's neighbours are exact -- the head still ends with the '\\n' that preceded "
		"the marker, and the tail starts with the '\\n' that terminated the marker line (that is why the "
		"assembled bytes are identical to the old in-place splice)");
	Expect(Desc.Defines.empty() && Desc.Id == "Render.GpuSkinCompute",
		"B5.B9: the desc keeps its stable Id and refuses to fill `Defines` at run time too");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the B5 GPU-skinning assembly suite (pure CPU: no device, no plugin, no window, no file).
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry
/// point of this batch's test file -- the "one program, one test header" rhythm -- so a reviewer can wire
/// it without touching anyone else's suite.
inline void RunB5GpuSkinningAssemblyTests()
{
	// A: the ONE assembly point, reconciled against its retained `DIAGNOSTIC-ONLY` oracle.
	TestB5GpuSkinningAssembly();
	// B: what the desc SAYS -- three parts, their types, and the generated declaration at index 1.
	TestB5GpuSkinningProgramShape();
}

} // namespace MahoSandboxB5GpuSkin