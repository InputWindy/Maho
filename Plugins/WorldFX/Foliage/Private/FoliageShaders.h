/// @file
/// @brief The foliage GLSL stages: the `Foliage.Generate` placement kernel, the `Foliage.Interaction`
///        elastic-field kernel, the blade vertex stage and the blade pixel stage -- plus the FIVE
///        `FShaderProgramDesc`s that assemble them.
///
/// Every stage is assembled from the PUBLIC snippet `KFoliageGlsl`, so the CPU reference in
/// `Public/Foliage/IFoliage.h` (and the CPU fallback generator in `FoliageMath.h`) and the GPU
/// implementation are the same expression tree by construction.
///
/// The blade geometry is a static 10-vertex / 24-index strip uploaded ONCE in `Initialize`; every blade in
/// the meadow is one instance of it, and its world transform comes from the 32 B record the instance index
/// addresses. That is why a million blades cost zero bytes of per-frame vertex bandwidth.
///
/// Two things are worth spelling out because they are load-bearing:
///   - **The blade buffer is declared as `uint` words** on both sides. A `vec4` declaration would carry the
///     packed yaw/scale word as a float bit pattern through a float register, and a driver is free to
///     canonicalise a signalling NaN on the way -- integers are never canonicalised.
///   - **The wind displacement already contains `h * h`** (`FoliageWindBend` applies it). The interaction
///     field does not, so the vertex stage multiplies the FIELD offset by `h * h` itself. Multiplying the
///     wind again would pin the tip instead of the root and flatten the meadow into a carpet.
///
/// ## What the F2 migration changed (and what it did NOT)
///
/// Before this batch a stage was a `std::string` built by the public `BuildFoliageGlsl`:
///
///     Source += "#version 450\n";              // the caller owned the prologue
///     Source += ExtraDefines;                  // ... and the `+Ground` variant's define
///     Source += KFoliageGlsl;                  // ... and the shared snippet
///     Source += Body;                          // ... and the body, with its markers inside it
///     FoliageDetail::SubstituteBlockMarkers(Source, ...);   // a TEXT SEARCH decided where the blocks go
///
/// Each of the FIVE variants (`Foliage.Generate`, `Foliage.Interaction`, the two `+Ground` blade vertex
/// stages and the blade pixel stage) is now a `FShaderProgramDesc` -- ONE ordered part table, walked by
/// the renderer's ONE assembler (`Render/ShaderProgramDesc.h`, plan item F2) -- so:
///   - the `#version` line is the ONE `Preamble` part of every desc and can never be re-emitted by a body;
///     the `+Ground` variant differs from the plain one ONLY in that `Preamble`'s second line, which is what
///     makes "one source, two variants" a build-time fact instead of a string concatenation;
///   - the shared snippet is `Maho::KFoliageSnippetParts` (`[head][FRAME BLOCK][tail]`, converted from the
///     snippet's ONE marker at COMPILE time), so "the snippet arrived twice" is a REFUSED `DuplicatedPart`
///     instead of a GLSL redeclaration;
///   - every generated block is a `BlockDeclaration` part AT ITS POSITION, carrying either nothing (the
///     `.block` spells a literal binding) or the `FOLIAGE_ARGS_BINDING` token of the storage slot the pass
///     occupies. Nothing searches the text.
///
/// The `.glsl` bodies are BYTE-FROZEN (plan §1.4 / `docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md`), so each
/// one still keeps its `//@MAHO_UBO_BLOCK@` marker at the position its hand-written `layout(...)` occupied;
/// `MakeMarkedProgramParts` turns that marker into a part INDEX once, at COMPILE time, and the marker itself
/// never reaches an assembled source.
///
/// ## The five variants, the two slots of ONE block, and the two views of the OTHER
///
///   | desc | stage | blocks (besides the snippet's frame block) |
///   |---|---|---|
///   | `KFoliageGenerateProgramDesc`      | Compute  | blades **read-write** (`binding 12`), args (`13`), generate push |
///   | `KFoliageInteractionProgramDesc`   | Compute  | args (`12`), interaction push |
///   | `KFoliageVertexNoGroundProgramDesc`| Vertex   | blades **readonly** (`binding 12`) |
///   | `KFoliageVertexGroundProgramDesc`  | Vertex   | blades **readonly** (`binding 12`) |
///   | `KFoliageFragmentProgramDesc`      | Fragment | blade push constant |
///
/// `FoliageArgs` is the ONE block declared by TWO kernels at TWO different Set 0 storage slots (slot 0 in
/// `Foliage.Interaction`, slot 1 in `Foliage.Generate`), so its `.block` spells the macro
/// `FOLIAGE_ARGS_BINDING` and each desc supplies the token `KStorageBufferBindingBase + slot` ("12" / "13")
/// through `BlockPartWithMacro`. The number is therefore derived from the RHI's own base plus the pass's own
/// slot index, and no shader text and no part table carries a hand-written Vulkan binding.
///
/// ## ... and the two VIEWS of the OTHER block (`FoliageBlades`)
///
/// `FoliageBlades` is the second block with two declarations, for the opposite reason: not two slots, but two
/// ACCESS QUALIFIERS, because GLSL's qualifier is part of the declaration. `Foliage.Generate` appends the
/// survivors into the list with `atomicAdd` (`FoliageBlades.block`, no qualifier), while the two blade VERTEX
/// stages only read it (`FoliageBladesReadOnly.block`, `readonly`). That second file exists because of
/// `VUID-RuntimeSpirv-NonWritable-06341`: a storage block without `readonly` / `writeonly` is WRITABLE, and a
/// writable SSBO is illegal in a vertex stage unless `vertexPipelineStoresAndAtomics` is enabled -- which this
/// engine deliberately does not enable, since no vertex stage writes SSBO memory. The pair is pinned below
/// (same set, same binding, same byte count, same member offset), so only the qualifier may differ.
#pragma once

#include <Foliage/IFoliage.h>

// F4b: the ENGINE-LEVEL declarative variant framework (`FAxisDesc` / `MakeAxisTable` /
// `MakeAxisUsageTable` / `FVariantDomain` / `EnumerateVariantDomain`). Header-only and Runtime-compilable, so
// this private header declares the blade-vertex domain next to the two stages it selects between.
#include <Shader/ShaderVariantDomain.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

// ── The blade list's SECOND declaration: the `readonly` view the blade VERTEX stages splice ──────
//
// `Public/Foliage/IFoliage.h` includes the SIX generated block headers whose C++ mirrors it owns. The
// read-only twin of the compact blade list is the SEVENTH, and it is included HERE because this header is the
// only place that consumes it: the two blade vertex descs splice it, every other stage keeps the read-write
// `FoliageBlades` declaration (`Foliage.Generate` appends into the list with `atomicAdd`).
//
// WHY THE VERTEX STAGE MUST NOT DECLARE THE READ-WRITE TEXT: a storage block without `readonly` / `writeonly`
// is WRITABLE, and `VUID-RuntimeSpirv-NonWritable-06341` forbids a writable storage buffer in a VERTEX stage
// unless the `vertexPipelineStoresAndAtomics` feature is enabled. This engine does not enable it (no vertex
// stage writes SSBO memory), and it must not be enabled to make a false declaration legal, so the vertex
// stage's declaration says what the stage does: `readonly`.
//
// The generated header is expanded inside `namespace FoliageDetail` (the plugin's ONE `Detail` namespace,
// where the other six blocks' constants already live), so the pair is named alike and can be pinned against
// itself immediately below. It carries no `#include` of its own -- the `<cstdint>` above is what makes its
// `std::uint32_t` visible, exactly like the six in `IFoliage.h`.
namespace Maho::FoliageDetail
{
#include "FoliageBladesReadOnly.generated.h"
} // namespace Maho::FoliageDetail

namespace Maho::FoliageShaders
{

// ── The read-write / read-only pair is ONE buffer, ONE slot, ONE layout ───────────────────────────
//
// Two `.block` files, one buffer: `Foliage.Generate` appends the survivors into it and the blade vertex stages
// read it back. GLSL's access qualifier is part of the DECLARATION, so the split is unavoidable -- and this
// is what makes it safe. Only the QUALIFIER may differ; every number below is pinned to be equal, so an edit
// to one half (a moved binding, a member inserted in front of the array) fails this build instead of sending
// the vertex stage at a descriptor the compute pass never wrote.
static_assert(FoliageDetail::KFoliageBladesReadOnlySet == FoliageDetail::KFoliageBladesSet,
	"the read-write and read-only declarations of the blade list must live in the SAME descriptor set: they "
	"are one buffer, bound once per pipeline -- a different set would mean the vertex stage reads a different "
	"descriptor set than `Foliage.Generate` writes");
static_assert(FoliageDetail::KFoliageBladesReadOnlyBinding == FoliageDetail::KFoliageBladesBinding,
	"the two declarations of the blade list must name the SAME binding: `IRHICommandList::BindStorageBuffer` "
	"takes ONE slot index and both passes pass it, so a generated binding that moved would make the meadow "
	"read the neighbour's descriptor");
static_assert(FoliageDetail::KFoliageBladesReadOnlyBinding == KStorageBufferBindingBase,
	"the blade list is Set 0 storage slot 0, i.e. GLSL `binding 12` (`KStorageBufferBindingBase`): "
	"`FoliageModule` declares `StorageBufferBindingCount = 1` for the blade draw and `2` for the generate "
	"kernel, and both bind the list into slot 0");
static_assert(FoliageDetail::KFoliageBladesReadOnlyBlockBytes == FoliageDetail::KFoliageBladesBlockBytes,
	"the read-only view must describe the SAME fixed header as the read-write one (0 B: the runtime-sized "
	"array starts at byte 0). A different header would mean the vertex stage decodes blade word 0 at an "
	"offset the generator never wrote");
static_assert(FoliageDetail::KFoliageBladesReadOnlyOffset_Blades == FoliageDetail::KFoliageBladesOffset_Blades
		&& FoliageDetail::KFoliageBladesReadOnlySpan_Blades == FoliageDetail::KFoliageBladesSpan_Blades,
	"`uBlades` must start at the same byte and span the same bytes in both views: the vertex body's "
	"`uBladeBuffer.uBlades[Base + n]` is byte-frozen and must decode exactly the words `Foliage.Generate` "
	"appended");

/// @brief Does the generated declaration of `Glsl` carry the SSBO access qualifier `Qualifier`?
///
/// `constexpr` on purpose: "the vertex stage's block says `readonly` and the compute kernel's does not" is a
/// BUILD-time fact about two generated literals, so it is asserted rather than reviewed. It is the ONE
/// difference the two `.block` files are allowed to have, and the two asserts below are what stop a
/// copy-paste of `FoliageBlades.block` into `FoliageBladesReadOnly.block` (which would silently restore
/// `VUID-RuntimeSpirv-NonWritable-06341` on the next frame) from compiling.
/// @param Glsl the whole generated declaration, `layout(...) [qualifier ]buffer <Name>` included.
/// @param Qualifier `"readonly"` / `"writeonly"` -- matched as `<Qualifier> buffer`, the emitted spelling.
///
/// A declared qualifier is emitted exactly ONCE, in the `layout(...)` line, so the first occurrence is the one
/// that matters; a trailing member comment that happens to contain the word can therefore only make this
/// function return `false`, which fails the assert below (a loud build failure) and never a silent pass.
[[nodiscard]] constexpr bool HasBufferAccessQualifier(std::string_view Glsl,
	std::string_view Qualifier) noexcept
{
	const std::size_t At = Glsl.find(Qualifier);
	if (At == std::string_view::npos)
	{
		return false;
	}
	// The qualifier is only an access qualifier when the STORAGE qualifier follows it: `buffer readonly` is a
	// comment, `readonly buffer` is the declaration.
	return Glsl.substr(At + Qualifier.size()).starts_with(" buffer");
}

static_assert(HasBufferAccessQualifier(FoliageDetail::KFoliageBladesReadOnlyBlockGlsl, "readonly"),
	"`FoliageBladesReadOnly.block` MUST emit `readonly buffer`: that qualifier (the NonWritable decoration in "
	"SPIR-V) is the whole reason the second `.block` exists -- without it the blade vertex stage declares a "
	"writable SSBO, which `VUID-RuntimeSpirv-NonWritable-06341` forbids at `VK_SHADER_STAGE_VERTEX_BIT` while "
	"`vertexPipelineStoresAndAtomics` is off");
static_assert(!HasBufferAccessQualifier(FoliageDetail::KFoliageBladesBlockGlsl, "readonly"),
	"`FoliageBlades.block` must NOT be `readonly`: `Foliage.Generate` appends into that buffer through "
	"`atomicAdd`, and a `readonly` declaration would make the kernel's own write a compile error (glslang) "
	"instead of the generated declaration the pass needs");
static_assert(std::string_view(FoliageDetail::KFoliageBladesReadOnlyBlockGlsl)
		!= std::string_view(FoliageDetail::KFoliageBladesBlockGlsl),
	"the two views must be DIFFERENT declarations: identical text would mean the second `.block` was copied "
	"from the first and the access qualifier was lost");

// ── The two `FoliageArgs` slots, and the tokens they resolve to ──────────────────────────────────
//
// The slot below is the very index `IRHICommandList::BindStorageBuffer` is called with; the token is its
// GLSL spelling, i.e. `KStorageBufferBindingBase + slot` as DECIMAL TEXT, because a `BlockDeclaration`'s
// `Binding` is the PREPROCESSOR token and not a number. Both `static_assert`s pin the derivation against
// the RHI constant, so a change of `KStorageBufferBindingBase` (12 today) fails this build instead of
// sending the meadow to a descriptor slot nobody bound.
inline constexpr std::uint32_t KFoliageGenerateArgsSlot    = 1u;
inline constexpr std::uint32_t KFoliageInteractionArgsSlot = 0u;

/// @brief The `FOLIAGE_ARGS_BINDING` token of `Foliage.Generate` (`KStorageBufferBindingBase + 1`).
inline constexpr std::string_view KFoliageGenerateArgsBindingToken = "13";

/// @brief The `FOLIAGE_ARGS_BINDING` token of `Foliage.Interaction` (`KStorageBufferBindingBase + 0`).
inline constexpr std::string_view KFoliageInteractionArgsBindingToken = "12";

static_assert(KStorageBufferBindingBase + KFoliageGenerateArgsSlot == 13u,
	"`Foliage.Generate` declares `FoliageArgs` at Set 0 storage slot 1, i.e. GLSL `binding 13`: the token "
	"the desc supplies and the slot the module binds through `BindStorageBuffer` are ONE derivation of "
	"`KStorageBufferBindingBase`");
static_assert(KStorageBufferBindingBase + KFoliageInteractionArgsSlot == 12u,
	"`Foliage.Interaction` declares `FoliageArgs` at Set 0 storage slot 0, i.e. GLSL `binding 12` -- the "
	"same `.block`, a different slot, no hand-written number in either half");
static_assert(KFoliageGenerateArgsBindingToken == "13" && KFoliageInteractionArgsBindingToken == "12",
	"the two tokens must be the DECIMAL TEXT of the two `static_assert`ed bindings above, because the "
	"assembler emits `#define FOLIAGE_ARGS_BINDING <token>` verbatim");
static_assert(FoliageDetail::KFoliageArgsBindingMacro == "FOLIAGE_ARGS_BINDING",
	"`FoliageArgs.block` spells its binding as this macro: the desc must define the very name the generated "
	"declaration reads");

// ── The DIAGNOSTIC-ONLY block manifests (the `...Legacy()` oracle's input) ────────────────────────
//
// `Private/Shaders/Blocks/*.block` are the ONLY declaration of every parameter block this plugin splices --
// the frame block (`FoliageFrame.block`, inside the PUBLIC snippet), the four Set 0 storage declarations
// (`FoliageBlades.block` for the generate kernel, `FoliageBladesReadOnly.block` for the two blade vertex
// stages, `FoliageArgs.block` for the two compute kernels) and the three push constants
// (`FoliageGeneratePush.block`, `FoliageInteractionPush.block`, `FoliageBladePush.block`).
//
// The four tables below are what the pre-F2 `BuildFoliageGlsl` consumed. The PRODUCTION path no longer
// reads them: each desc spells its own `BlockDeclaration` parts (below), and the manifests survive as the
// input of the `...Legacy()` builders so `Samples/Sandbox/Private/B4_FoliageTests.h` can reconcile the two
// paths byte for byte. They are kept in marker order, exactly as they were -- with the one substitution of this
// batch: a VERTEX body's manifest carries the READ-ONLY view of the blade list, because the declaration is
// part of what is being reconciled and the writable one is illegal at `VK_SHADER_STAGE_VERTEX_BIT`.
/// @brief **DIAGNOSTIC-ONLY** -- the blocks `KFoliageGenerateStageGlsl` declares, in marker order.
inline constexpr std::array<FoliageDetail::FFoliageKernelBlock, 3> KFoliageGenerateStageBlocks = {{
	{ FoliageDetail::KFoliageBladesBlockGlsl, FoliageDetail::KFoliageNoArgsSlot },
	{ FoliageDetail::KFoliageArgsBlockGlsl, KFoliageGenerateArgsSlot },
	{ FoliageDetail::KFoliageGeneratePushBlockGlsl, FoliageDetail::KFoliageNoArgsSlot },
}};

/// @brief **DIAGNOSTIC-ONLY** -- the blocks `KFoliageInteractionStageGlsl` declares, in marker order.
inline constexpr std::array<FoliageDetail::FFoliageKernelBlock, 2> KFoliageInteractionStageBlocks = {{
	{ FoliageDetail::KFoliageArgsBlockGlsl, KFoliageInteractionArgsSlot },
	{ FoliageDetail::KFoliageInteractionPushBlockGlsl, FoliageDetail::KFoliageNoArgsSlot },
}};

/// @brief **DIAGNOSTIC-ONLY** -- the block `KFoliageVertexStageGlsl` declares, in marker order.
///
/// The READ-ONLY view of the blade list, because this is a VERTEX body: the declaration a vertex stage splices
/// may not be writable (`VUID-RuntimeSpirv-NonWritable-06341`). It is the same buffer, slot and layout as
/// `Foliage.Generate`'s read-write declaration -- pinned by the `static_assert`s at the top of this header --
/// so the retained oracle reconciles against the very text the two vertex descs splice.
inline constexpr std::array<FoliageDetail::FFoliageKernelBlock, 1> KFoliageVertexStageBlocks = {{
	{ FoliageDetail::KFoliageBladesReadOnlyBlockGlsl, FoliageDetail::KFoliageNoArgsSlot },
}};

/// @brief **DIAGNOSTIC-ONLY** -- the block `KFoliageFragmentStageGlsl` declares, in marker order.
inline constexpr std::array<FoliageDetail::FFoliageKernelBlock, 1> KFoliageFragmentStageBlocks = {{
	{ FoliageDetail::KFoliageBladePushBlockGlsl, FoliageDetail::KFoliageNoArgsSlot },
}};

static_assert(FoliageDetail::CountUboBlockMarkers(KFoliageGlsl) == 1u,
	"the public foliage snippet carries EXACTLY one block marker: the frame block's");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) `Foliage.Generate` -- the placement kernel
// ══════════════════════════════════════════════════════════════════════════════════════════════════

#include "Shaders/KFoliageGenerateStageGlsl.glsl.h"

/// @brief `Foliage.Generate`: one invocation per density cell, `atomicAdd` into the compact blade list.
///
/// The pass exists to make the plan a GPU-side one. Per cell it
///   1. snaps the layer grid to whole WORLD lattice cells, derives the cell's world lattice centre and a
///      deterministic hash jitter from the WORLD cell (`FoliageHash3`, sin-free) -- never from the
///      layer-local thread index, so no blade can follow the camera,
///   2. rejects the annulus' outside (`InnerRadius` / `OuterRadius`),
///   3. samples the caller's height map for the ground height AND the central-difference normal (a steep
///      slope grows no grass),
///   4. rejects the lake bed (`Height < WaterLevel + WaterClearance`),
///   5. compares a second hash against the density mask and the distance fade,
///   6. sphere-tests the six frustum planes,
///   7. `atomicAdd`s the shared instance counter and, if there is room, writes the 8-word record.
///
/// The dispatch bound (`sum(CountX * CountZ) <= MaxVisibleBlades`, enforced by `PlanLayers`) is what makes
/// step 7 safe without a clamping pass: the counter can never run past the buffer.
///
/// Bindings: `0` = the frame block, `4` = the height map, `5` = the density mask, `12` = the blade buffer,
/// `13` = the indirect arguments. Push constants: `FFoliageGeneratePush` (80 B).
/// The blocks below are `[blades][ARGS@13][generate push]`, in the body's marker order.
inline constexpr std::array<FShaderProgramPart, 3u> KFoliageGenerateBodyBlocks = { {
	BlockPart(FoliageDetail::KFoliageBladesBlockGlsl),
	BlockPartWithMacro(FoliageDetail::KFoliageArgsBlockGlsl, FoliageDetail::KFoliageArgsBindingMacro,
		KFoliageGenerateArgsBindingToken),
	BlockPart(FoliageDetail::KFoliageGeneratePushBlockGlsl),
} };

/// @brief The parts of `Foliage.Generate` (11): the prologue, the snippet's three and the body's seven.
inline constexpr auto KFoliageGenerateProgramParts = JoinProgramParts(
	MakePreambleParts(KFoliageVersionLine),
	KFoliageSnippetParts,
	MakeMarkedProgramParts(KFoliageGenerateStageGlsl, KFoliageGenerateBodyBlocks));

/// @brief THE description of the GPU placement kernel (`Foliage.Generate`).
inline constexpr FShaderProgramDesc KFoliageGenerateProgramDesc = {
	"Foliage.Generate",
	EShaderStageType::Compute,
	KFoliageGenerateProgramParts,
};

static_assert(CheckShaderProgramDesc(KFoliageGenerateProgramDesc).IsLegal(),
	"`Foliage.Generate` must satisfy the assembly contract at BUILD time: ONE `Preamble` carrying the ONE "
	"`#version`, first, then the snippet's frame block and the body's three declarations, each a "
	"`BlockDeclaration` part at its position");
static_assert(KFoliageGenerateProgramParts.size() == 11u,
	"`Foliage.Generate` is [Preamble][snippet head][FRAME BLOCK][snippet tail][body head][BLADES][ARGS@13]"
	"[GEN PUSH][body tail] -- eleven parts, and the `Args` token is the only one that is a macro");
static_assert(KFoliageGenerateBodyBlocks.size() == KFoliageGenerateStageBlocks.size(),
	"the desc's body manifests exactly the declarations the legacy manifest carries -- one block per marker, "
	"in source order, or the two paths would splice different text");
static_assert(KFoliageGenerateBodyBlocks[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KFoliageGenerateBodyBlocks[1].BindingMacro == FoliageDetail::KFoliageArgsBindingMacro
		&& KFoliageGenerateBodyBlocks[1].Binding == KFoliageGenerateArgsBindingToken,
	"part 1 of the generate manifest IS the `FoliageArgs` declaration, bound through "
	"`FOLIAGE_ARGS_BINDING` = '13' -- the assembler emits `#undef` / `#define FOLIAGE_ARGS_BINDING 13` "
	"before it, byte for byte what the pre-F2 splice emitted");

/// @brief `Foliage.Generate` source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildGenerateGlsl()
{
	return AssembleShaderProgram(KFoliageGenerateProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) `Foliage.Interaction` -- the elastic bend field
// ══════════════════════════════════════════════════════════════════════════════════════════════════

#include "Shaders/KFoliageInteractionStageGlsl.glsl.h"

/// @brief `Foliage.Interaction`: the elastic bend field, its whole-texel re-projection and the arg reset.
///
/// Per texel: re-project the previous value through the frame's integer scroll, decay it by
/// `exp(-dt * RecoverySpeed)`, add every interactor's radial push, clamp the magnitude and store. Invocation
/// `(0, 0)` additionally resets the indirect arguments -- this pass is the frame's FIRST meadow dispatch, so
/// the reset is ordered before the atomic append by construction.
///
/// Bindings: `0` = the frame block (the interactor table), `16` = the `R16G16_SFloat` field (storage image),
/// `12` = the indirect arguments. Push constants: `FFoliageInteractionPush` (64 B).
/// The blocks below are `[ARGS@12][interaction push]`, in the body's marker order.
inline constexpr std::array<FShaderProgramPart, 2u> KFoliageInteractionBodyBlocks = { {
	BlockPartWithMacro(FoliageDetail::KFoliageArgsBlockGlsl, FoliageDetail::KFoliageArgsBindingMacro,
		KFoliageInteractionArgsBindingToken),
	BlockPart(FoliageDetail::KFoliageInteractionPushBlockGlsl),
} };

/// @brief The parts of `Foliage.Interaction` (9): the prologue, the snippet's three and the body's five.
inline constexpr auto KFoliageInteractionProgramParts = JoinProgramParts(
	MakePreambleParts(KFoliageVersionLine),
	KFoliageSnippetParts,
	MakeMarkedProgramParts(KFoliageInteractionStageGlsl, KFoliageInteractionBodyBlocks));

/// @brief THE description of the elastic-field kernel (`Foliage.Interaction`).
inline constexpr FShaderProgramDesc KFoliageInteractionProgramDesc = {
	"Foliage.Interaction",
	EShaderStageType::Compute,
	KFoliageInteractionProgramParts,
};

static_assert(CheckShaderProgramDesc(KFoliageInteractionProgramDesc).IsLegal(),
	"`Foliage.Interaction` must satisfy the assembly contract at BUILD time: the same `.block` as the "
	"generate kernel, at slot 0 instead of slot 1, so its token is '12'");
static_assert(KFoliageInteractionProgramParts.size() == 9u,
	"`Foliage.Interaction` is [Preamble][snippet head][FRAME BLOCK][snippet tail][body head][ARGS@12]"
	"[INTERACTION PUSH][body tail] -- nine parts");
static_assert(KFoliageInteractionBodyBlocks.size() == KFoliageInteractionStageBlocks.size(),
	"the interaction desc declares one block per marker of its body, in source order");

/// @brief `Foliage.Interaction` source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildInteractionGlsl()
{
	return AssembleShaderProgram(KFoliageInteractionProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The blade vertex stage -- ONE source, TWO `Preamble`s (`+Ground` variant)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

#include "Shaders/KFoliageVertexStageGlsl.glsl.h"

/// @brief **DIAGNOSTIC-ONLY** — the PRE-F4b `FOLIAGE_GROUND_COLOR 0` preamble (the acceptance suite's pin).
///
/// It is the pre-migration shape of the plain blade's prologue, kept VERBATIM because
/// `Samples/Sandbox/Private/B4_FoliageTests.h` asserts its exact bytes and that the desc it belongs to fills
/// no `Defines`. The PRODUCTION variant is `KFoliageVertexNoGroundVariantProgramDesc` (below), whose
/// `Preamble` is the directive alone and whose switch is `Defines`.
///
/// REMOVAL CRITERION: the batch that updates B4's "`Defines` is reserved" assertions (the class of assertion
/// plan §M2-Step 0 already retired in `B2_ShaderProgramDescTests.h`) deletes this literal, its `Ground`
/// twin, their two part tables and their two descs.
inline constexpr std::string_view KFoliageVertexNoGroundPreamble =
	"#version 450\n#define FOLIAGE_GROUND_COLOR 0\n";

/// @brief **DIAGNOSTIC-ONLY** — the PRE-F4b `FOLIAGE_GROUND_COLOR 1` preamble (see above).
inline constexpr std::string_view KFoliageVertexGroundPreamble =
	"#version 450\n#define FOLIAGE_GROUND_COLOR 1\n";

static_assert(CountVersionDirectives(KFoliageVertexNoGroundPreamble) == 1u
		&& FirstLineOf(KFoliageVertexNoGroundPreamble) == "#version 450"
		&& CountVersionDirectives(KFoliageVertexGroundPreamble) == 1u
		&& FirstLineOf(KFoliageVertexGroundPreamble) == "#version 450",
	"both blade vertex variants put the ONE `#version` on the `Preamble`'s FIRST line: the only difference "
	"between the two programs is the second line of that part");
static_assert(KFoliageVertexNoGroundPreamble
		== std::string_view("#version 450\n#define FOLIAGE_GROUND_COLOR 0\n")
		&& KFoliageVertexGroundPreamble
			== std::string_view("#version 450\n#define FOLIAGE_GROUND_COLOR 1\n"),
	"the two preambles must be exactly the bytes the pre-desc `BuildVertexGlsl(bool)` produced: "
	"'#version 450\\n' + ('#define FOLIAGE_GROUND_COLOR 0\\n' | '... 1\\n')");

/// @brief The block every blade vertex stage declares: the compact blade list (`binding 12`), **read-only**.
///
/// The READ-ONLY file, not the read-write one, and that is a Vulkan requirement rather than a preference: a
/// storage block whose declaration carries no `readonly` / `writeonly` is WRITABLE, and a writable SSBO in a
/// VERTEX stage is `VUID-RuntimeSpirv-NonWritable-06341` unless `vertexPipelineStoresAndAtomics` is enabled --
/// a feature this engine never asks for, because no vertex stage writes SSBO memory. The blade list is the
/// vertex stage's INPUT (the generator filled it), so the declaration says `readonly` and the SPIR-V gains the
/// `NonWritable` decoration.
///
/// The instance (`uBladeBuffer`) and the member (`uBlades`) are the SAME strings the read-write file declares,
/// so the body below is untouched by the substitution: only the qualifier differs, and the two views' set /
/// binding / byte count / member offsets are pinned equal at the top of this header.
inline constexpr std::array<FShaderProgramPart, 1u> KFoliageVertexBodyBlocks = { {
	BlockPart(FoliageDetail::KFoliageBladesReadOnlyBlockGlsl),
} };

// The substitution above is the ONE fact a reader cannot see from the list itself: WHICH generated text each
// stage's part table carries. A copy-paste that put the read-write text back into a vertex list would compile,
// assemble and draw -- and would silently restore the VUID on the next frame. These two asserts make the split
// a property of the tables: the blade VERTEX list carries the READ-ONLY text, and the generate kernel's list
// keeps the READ-WRITE one. The retained vertex oracle (`KFoliageVertexStageBlocks`, below) carries the
// read-only text as well, because it is reconciled byte for byte against `BuildVertexGlsl` and must therefore
// splice exactly what the two vertex descs splice.
static_assert(KFoliageVertexBodyBlocks[0u].Type == EShaderProgramPartType::BlockDeclaration
		&& KFoliageVertexBodyBlocks[0u].Text
			== std::string_view(FoliageDetail::KFoliageBladesReadOnlyBlockGlsl),
	"the blade vertex stage splices the READ-ONLY declaration of the blade list: a writable SSBO at "
	"`VK_SHADER_STAGE_VERTEX_BIT` is `VUID-RuntimeSpirv-NonWritable-06341`, and `vertexPipelineStoresAndAtomics` "
	"stays off");
static_assert(KFoliageGenerateBodyBlocks[0u].Text == std::string_view(FoliageDetail::KFoliageBladesBlockGlsl),
	"`Foliage.Generate` keeps the READ-WRITE declaration: it appends the survivors into this very buffer with "
	"`atomicAdd`, so its block may not be `readonly` -- one buffer, two views, and each pass gets the one its "
	"stage is allowed to declare");

/// @brief The parts of `Foliage.BladeVertex` without the ground seam (7).
inline constexpr auto KFoliageVertexNoGroundProgramParts = JoinProgramParts(
	MakePreambleParts(KFoliageVertexNoGroundPreamble),
	KFoliageSnippetParts,
	MakeMarkedProgramParts(KFoliageVertexStageGlsl, KFoliageVertexBodyBlocks));

/// @brief The parts of `Foliage.BladeVertex` with the ground seam (7).
inline constexpr auto KFoliageVertexGroundProgramParts = JoinProgramParts(
	MakePreambleParts(KFoliageVertexGroundPreamble),
	KFoliageSnippetParts,
	MakeMarkedProgramParts(KFoliageVertexStageGlsl, KFoliageVertexBodyBlocks));

/// @brief THE description of the plain blade vertex stage (`Foliage.BladeVertex`).
inline constexpr FShaderProgramDesc KFoliageVertexNoGroundProgramDesc = {
	"Foliage.BladeVertex",
	EShaderStageType::Vertex,
	KFoliageVertexNoGroundProgramParts,
};

/// @brief THE description of the ground-seam blade vertex stage (`Foliage.BladeVertexGround`).
inline constexpr FShaderProgramDesc KFoliageVertexGroundProgramDesc = {
	"Foliage.BladeVertexGround",
	EShaderStageType::Vertex,
	KFoliageVertexGroundProgramParts,
};

static_assert(CheckShaderProgramDesc(KFoliageVertexNoGroundProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(KFoliageVertexGroundProgramDesc).IsLegal(),
	"both blade vertex variants must satisfy the assembly contract at BUILD time -- the `+Ground` variant "
	"is a SECOND desc, not a runtime string, so a malformed variant cannot reach glslang");
static_assert(KFoliageVertexNoGroundProgramParts.size() == 7u
		&& KFoliageVertexGroundProgramParts.size() == 7u,
	"a blade vertex stage is [Preamble][snippet head][FRAME BLOCK][snippet tail][body head][BLADES]"
	"[body tail] -- seven parts, identical in both variants except for the `Preamble`'s text");
static_assert(KFoliageVertexNoGroundProgramParts[0].Text != KFoliageVertexGroundProgramParts[0].Text,
	"the two descs must differ in EXACTLY one place: the `Preamble`. A body that carried the define would "
	"be a `#define` after the first statement, i.e. a variant that silently stopped differing");
static_assert(KFoliageVertexBodyBlocks.size() == KFoliageVertexStageBlocks.size(),
	"the blade vertex desc declares one block per marker of its body: the READ-ONLY blade list at "
	"`binding 12`");

// ── F4b — the BLADE VERTEX variant domain: `GroundColor { Off, On }` = 2 legal variants ──────────
//
// The `+Ground` seam is ONE compile-time switch, so its variant domain is ONE axis with two values, declared
// here ONCE. Before F4b the switch reached glslang as the TEXT of a second `Preamble`
// (`"#version 450\n#define FOLIAGE_GROUND_COLOR 1\n"`). It is now `FShaderProgramDesc::Defines`: the resolver
// below produces the one `(name, value)` entry and the renderer's ONE assembler emits it directly after
// `#version`, so the two variants share EVERY part (and cannot drift into two bodies).

/// @brief `FOLIAGE_GROUND_COLOR`: whether the blade root blends towards the sampled ground colour.
enum class EFoliageGroundColorType : std::uint32_t
{
	/// @brief The plain blade: no ground sampler, the root keeps its own tint.
	Off = 0,
	/// @brief The seam variant: declare `uGroundColor` at binding 5 and mix the root towards it.
	On = 1,
};

/// @brief The blade vertex axis table: ONE axis (`GroundColor`, 2 values).
///
/// `bInterface == true`: the `On` variant declares ONE MORE sampled texture (`uGroundColor`, binding 5), so
/// the axis changes the descriptor-set shape as well as the code.
inline constexpr std::array<FAxisDesc, 1u> KFoliageVertexAxes = MakeAxisTable(
	std::array<FAxisDesc, 1u>{ {
		{ 0u, "GroundColor", 2u, true },
	} });

/// @brief What `Foliage.BladeVertex` does with `GroundColor`: it reads it.
inline constexpr std::array<FAxisUsageEntry, 1u> KFoliageVertexAxisUsage =
	MakeAxisUsageTable<1u>(std::array<FAxisUsageEntry, 1u>{ {
		{ 0u, EAxisUsageType::Consumed, {} },
	} });

/// @brief The blade vertex domain: one axis, two combinations, both `Legal`.
inline constexpr FVariantDomain KFoliageVertexVariantDomain = {
	"WorldFX.Foliage.BladeVertex",
	KFoliageVertexAxes,
	nullptr,
	2u,
};

static_assert(IsAxisTableValid(KFoliageVertexAxes),
	"the foliage axis table must be `MakeAxisTable`-valid: indices 0..N-1, a value count, a unique name");
static_assert(IsAxisUsageTableValid(KFoliageVertexAxisUsage,
		static_cast<std::uint32_t>(KFoliageVertexAxes.size())),
	"the foliage usage table must name EVERY axis exactly once (G4: a new axis cannot be forgotten)");
static_assert(IsAxisConsumed(KFoliageVertexAxisUsage, 0u),
	"`GroundColor` is the whole variant: the blade vertex type READS it");
static_assert(GetVariantDomainSize(KFoliageVertexAxes) == KFoliageVertexVariantDomain.MaxCandidates,
	"the declared upper bound must be the domain's real size (2), or a coverage test would grade a phantom");

/// @brief The verdict + the `#define`s of ONE blade vertex variant.
struct FFoliageVertexVariantResolution
{
	/// @brief `Legal` for both values: both variants ship.
	EVariantLegalityType Legality = EVariantLegalityType::Legal;

	/// @brief Empty when `Legality == Legal`.
	std::string_view Reason{};

	/// @brief The ONE macro of this variant, `FOLIAGE_GROUND_COLOR 0|1`.
	std::array<FShaderDefine, 1u> Defines{};

	/// @brief How many entries of `Defines` are live (always `1`: the value differs, the macro does not).
	std::size_t DefineCount = 0u;

	/// @brief `Defines` as the span `FShaderProgramDesc::Defines` takes.
	[[nodiscard]] constexpr std::span<const FShaderDefine> GetDefines() const noexcept
	{
		return std::span<const FShaderDefine>(Defines.data(), DefineCount);
	}
};

/// @brief THE blade vertex resolver: `FOLIAGE_GROUND_COLOR` as `0` / `1`.
///
/// Both values DEFINE the macro (never leave it undefined): the body reads it with `#if`, and an undefined
/// identifier is `0` in the preprocessor but a typo is not -- defining it is what keeps the two variants one
/// body with one switch, exactly as the pre-migration preambles did.
[[nodiscard]] constexpr FFoliageVertexVariantResolution ResolveFoliageVertexVariant(
	EFoliageGroundColorType GroundColor) noexcept
{
	FFoliageVertexVariantResolution Resolution{};
	Resolution.Defines[0] = FShaderDefine{ "FOLIAGE_GROUND_COLOR",
		(GroundColor == EFoliageGroundColorType::On) ? std::string_view{ "1" } : std::string_view{ "0" } };
	Resolution.DefineCount = 1u;
	return Resolution;
}

/// @brief The parts of BOTH blade vertex variants: `[Preamble "#version 450\n"][snippet][body]` (7).
inline constexpr auto KFoliageVertexVariantProgramParts = JoinProgramParts(
	MakePreambleParts(KFoliageVersionLine),
	KFoliageSnippetParts,
	MakeMarkedProgramParts(KFoliageVertexStageGlsl, KFoliageVertexBodyBlocks));

/// @brief The two blade vertex resolutions, pinned at BUILD time (the resolver is `constexpr`).
inline constexpr FFoliageVertexVariantResolution KFoliageVertexNoGroundResolution =
	ResolveFoliageVertexVariant(EFoliageGroundColorType::Off);
inline constexpr FFoliageVertexVariantResolution KFoliageVertexGroundResolution =
	ResolveFoliageVertexVariant(EFoliageGroundColorType::On);

/// @brief THE production description of the plain blade vertex stage (`Foliage.BladeVertex`).
inline constexpr FShaderProgramDesc KFoliageVertexNoGroundVariantProgramDesc = {
	"Foliage.BladeVertex",
	EShaderStageType::Vertex,
	KFoliageVertexVariantProgramParts,
	KFoliageVertexNoGroundResolution.GetDefines(),
};

/// @brief THE production description of the ground-seam blade vertex stage (`Foliage.BladeVertexGround`).
inline constexpr FShaderProgramDesc KFoliageVertexGroundVariantProgramDesc = {
	"Foliage.BladeVertexGround",
	EShaderStageType::Vertex,
	KFoliageVertexVariantProgramParts,
	KFoliageVertexGroundResolution.GetDefines(),
};

static_assert(CheckShaderProgramDesc(KFoliageVertexNoGroundVariantProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(KFoliageVertexGroundVariantProgramDesc).IsLegal(),
	"both blade vertex productions must satisfy the assembly contract at BUILD time: the directive is the "
	"first token and the switch is a FIELD, so no caller can place a `#define` above it");
static_assert(KFoliageVertexVariantProgramParts.size() == KFoliageVertexNoGroundProgramParts.size(),
	"the production table is the pre-migration table with a directive-only `Preamble`: the part COUNT must "
	"not change, or the snippet/body would be sliced differently");
static_assert(KFoliageVertexVariantProgramParts[0u].Type == EShaderProgramPartType::Preamble
		&& KFoliageVertexVariantProgramParts[0u].Text == KFoliageVersionLine,
	"the production `Preamble` IS the ONE `#version 450\\n` for BOTH variants");
static_assert(KFoliageVertexNoGroundResolution.Defines[0u].Value == "0"
		&& KFoliageVertexGroundResolution.Defines[0u].Value == "1",
	"the two resolutions must differ in the macro's VALUE and nothing else -- one body, one switch");

/// @brief The blade vertex stage: the static strip, the packed record, the wind, the field and the seam.
///
/// `aBladeCorner` is `(side, height fraction)`: `side` is `-1` / `+1` and the height fraction runs `0` at
/// the root to `1` at the tip, so the strip's four segments are enough for `h * h` to read as an arc.
///
/// The root is PINNED: at `h == 0` the local position is `WorldPos + Right * side * Width * 0.5` with a
/// ZERO bend term, because both the wind and the field are multiplied by `h * h`.
/// @param bGroundColor `true` selects the variant whose `Defines` carries `FOLIAGE_GROUND_COLOR 1`.
[[nodiscard]] inline std::string BuildVertexGlsl(bool bGroundColor)
{
	return AssembleShaderProgram(bGroundColor ? KFoliageVertexGroundVariantProgramDesc
											  : KFoliageVertexNoGroundVariantProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The blade pixel stage
// ══════════════════════════════════════════════════════════════════════════════════════════════════

#include "Shaders/KFoliageFragmentStageGlsl.glsl.h"

/// @brief The blade pixel stage: two-sided diffuse, the root -> tip ramp and the back-lit translucency.
///
/// The last term is the plan's `pow(max(dot(-ViewDir, SunDir), 0), 4) * TranslucencyColor`: a blade is a
/// thin translucent sheet, so the light that passes THROUGH it is strongest when the sun is behind it and
/// the eye is looking into it -- the "逆光通透" glow of a back-lit meadow.
/// The block below is the `FFoliageBladePush` push constant (its `.block` carries no binding at all).
inline constexpr std::array<FShaderProgramPart, 1u> KFoliageFragmentBodyBlocks = { {
	BlockPart(FoliageDetail::KFoliageBladePushBlockGlsl),
} };

/// @brief The parts of `Foliage.BladePixel` (7).
inline constexpr auto KFoliageFragmentProgramParts = JoinProgramParts(
	MakePreambleParts(KFoliageVersionLine),
	KFoliageSnippetParts,
	MakeMarkedProgramParts(KFoliageFragmentStageGlsl, KFoliageFragmentBodyBlocks));

/// @brief THE description of the blade pixel stage (`Foliage.BladePixel`).
inline constexpr FShaderProgramDesc KFoliageFragmentProgramDesc = {
	"Foliage.BladePixel",
	EShaderStageType::Fragment,
	KFoliageFragmentProgramParts,
};

static_assert(CheckShaderProgramDesc(KFoliageFragmentProgramDesc).IsLegal(),
	"`Foliage.BladePixel` must satisfy the assembly contract at BUILD time");
static_assert(KFoliageFragmentProgramParts.size() == 7u,
	"`Foliage.BladePixel` is [Preamble][snippet head][FRAME BLOCK][snippet tail][body head][BLADE PUSH]"
	"[body tail] -- seven parts");
static_assert(KFoliageFragmentBodyBlocks.size() == KFoliageFragmentStageBlocks.size(),
	"the blade pixel desc declares one block per marker of its body (the blade push constant)");

/// @brief `Foliage.BladePixel` source, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildFragmentGlsl()
{
	return AssembleShaderProgram(KFoliageFragmentProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The marker counts: a BUILD-time property of every stage (production AND oracle)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// A `.glsl` whose declaration was deleted without leaving the marker -- or whose marker was duplicated --
// fails the build of every consumer here, not the first frame. It is also the number of texts the
// assembler's `AppendMarkedProgramParts` / `MakeMarkedProgramParts` consumes, so these `static_assert`s are
// what prove the conversion can neither run out of markers nor leave one behind at run time.
static_assert(CountShaderBlockMarkers(KFoliageGenerateStageGlsl) == KFoliageGenerateBodyBlocks.size()
		&& CountShaderBlockMarkers(KFoliageGenerateStageGlsl) == KFoliageGenerateStageBlocks.size(),
	"the generate kernel declares exactly three blocks besides the frame block (blades / args / push), in "
	"its `.glsl`, in its production part manifest AND in the legacy manifest");
static_assert(CountShaderBlockMarkers(KFoliageInteractionStageGlsl) == KFoliageInteractionBodyBlocks.size()
		&& CountShaderBlockMarkers(KFoliageInteractionStageGlsl) == KFoliageInteractionStageBlocks.size(),
	"the interaction kernel declares exactly two blocks besides the frame block (args / push)");
static_assert(CountShaderBlockMarkers(KFoliageVertexStageGlsl) == KFoliageVertexBodyBlocks.size()
		&& CountShaderBlockMarkers(KFoliageVertexStageGlsl) == KFoliageVertexStageBlocks.size(),
	"the blade vertex stage declares exactly one block besides the frame block (the blade list)");
static_assert(CountShaderBlockMarkers(KFoliageFragmentStageGlsl) == KFoliageFragmentBodyBlocks.size()
		&& CountShaderBlockMarkers(KFoliageFragmentStageGlsl) == KFoliageFragmentStageBlocks.size(),
	"the blade pixel stage declares exactly one block besides the frame block (the blade push constant)");

// ── The `#version` proofs: a body that re-emits a header is a BUILD failure ───────────────────────
//
// The ONE `#version` of every assembled source is the `Preamble` part. A body that carried one too would be
// the exact defect F2 exists to kill (glslang accepts the directive only as the FIRST token of the stage),
// and `CheckShaderProgramDesc` would report `MultipleVersionDirectives` -- but only for a desc it can see.
// These asserts make "every body literal is a fragment" a compile-time fact of the literal itself.
static_assert(CountVersionDirectives(KFoliageGenerateStageGlsl) == 0u
		&& CountVersionDirectives(KFoliageInteractionStageGlsl) == 0u
		&& CountVersionDirectives(KFoliageVertexStageGlsl) == 0u
		&& CountVersionDirectives(KFoliageFragmentStageGlsl) == 0u,
	"the four `.glsl` bodies are bodies: the `Preamble` part of their desc owns the ONE `#version` line, "
	"and a body that carried a second one would be spliced AFTER the prologue -- a directive in the middle "
	"of a stage");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The DIAGNOSTIC-ONLY oracles -- the pre-desc builders, verbatim
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the code the descs REPLACED, kept byte for byte: `Samples/Sandbox/Private/B4_FoliageTests.h`
// asserts that, for every one of the five variants, the desc path and its oracle produce the same LENGTH,
// the same BYTES and the same SHA-256. An oracle that had been "tidied up" would prove nothing, which is
// why each one still calls `Maho::BuildFoliageGlslLegacy` -- the pre-F2 public entry point, with its
// `Source.find("//@MAHO_UBO_BLOCK@")` splice intact.
//
// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes these together
// with them, at which point there is no text to reconcile against.

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Foliage.Generate` (`B4.A1`).
[[nodiscard]] inline std::string BuildGenerateGlslLegacy()
{
	return BuildFoliageGlslLegacy(KFoliageGenerateStageGlsl, {}, KFoliageGenerateStageBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Foliage.Interaction` (`B4.A2`).
[[nodiscard]] inline std::string BuildInteractionGlslLegacy()
{
	return BuildFoliageGlslLegacy(KFoliageInteractionStageGlsl, {}, KFoliageInteractionStageBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of the two blade vertex variants (`B4.A3` / `B4.A4`).
///
/// Parameterized on `bGroundColor` because the pre-F2 `BuildVertexGlsl(bool)` was: the SAME define block it
/// built by hand is what the desc now puts in its `Preamble`, so one oracle reconciles both descs.
[[nodiscard]] inline std::string BuildVertexGlslLegacy(bool bGroundColor)
{
	std::string Defines;
	Defines += bGroundColor ? "#define FOLIAGE_GROUND_COLOR 1\n" : "#define FOLIAGE_GROUND_COLOR 0\n";

	return BuildFoliageGlslLegacy(KFoliageVertexStageGlsl, Defines, KFoliageVertexStageBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `Foliage.BladePixel` (`B4.A5`).
[[nodiscard]] inline std::string BuildFragmentGlslLegacy()
{
	return BuildFoliageGlslLegacy(KFoliageFragmentStageGlsl, {}, KFoliageFragmentStageBlocks);
}

} // namespace Maho::FoliageShaders