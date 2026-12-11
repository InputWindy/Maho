/// @file
/// @brief `FGpuSkinningContext` -- the REAL GPU skinning pipeline (task W1B.2, audit item M46): one GLSL
///        450 compute dispatch turns a static bind-pose mesh plus a current and a previous bone palette
///        into the interleaved `FGpuSkinnedVertex` cache that `FSkinnedMeshVertexFactory` draws.
///
/// What it is, and what it is not:
///   - it IS the executable mechanism: four Set 0 SSBOs, one 32-byte push-constant descriptor, one compute
///     pipeline, one dispatch, one barrier;
///   - it is NOT a renderer feature. It owns no pass, no target and no view: a caller records
///     `RecordDispatch` inside its OWN pass (an RDG pass, a bake, a headless test) and then either draws
///     the cache (`BuildSkinnedGeometry` + `FSkinnedMeshVertexFactory`) or reads it back.
///
/// Why the implementation is header-only (`inline`) rather than a Render.dll export:
///   - the ONE thing a consumer cannot do itself is ACQUIRE the kernel, and that is the anonymous
///     header-only `IShaderProgramLibrary` (`AcquireProgramForDevice`, zero `.lib`): the kernel is the
///     declarative `Render.GpuSkinCompute` entry of the build's ShaderCatalog, so no GLSL text travels
///     through a call site at all;
///   - everything else is `IRHI` virtual calls. Keeping the driver inline is therefore what lets a
///     plugin that must not link `Render.lib` (every plugin except `Render`) drive real GPU skinning,
///     and it adds NOT ONE symbol to `Render.dll`'s export table nor one byte to `IRenderService`'s
///     vtable (which is why the "append only" vtable rule is satisfied by construction: nothing here
///     touches the interface).
///
/// Set 0 SSBO slots (Wave 0's widened table: storage buffers live at `12 .. 19`, storage images at
/// `20 .. 23`, so the `12 .. 16` band this pass lives in collides with nothing):
/// @code
///   binding 12 (slot 0) : source vertices          FGpuSkinSourceVertex[MaxVertexCount]   GpuOnly
///   binding 13 (slot 1) : current bone palette     FMat4[MaxBoneCount] * 4 vec4           CpuToGpu
///   binding 14 (slot 2) : previous bone palette    FMat4[MaxBoneCount] * 4 vec4           CpuToGpu
///   binding 15 (slot 3) : skinned vertices         FGpuSkinnedVertex[MaxVertexCount]      GpuOnly
///   binding 16 (FREE)   : headroom (the pass needs no fifth descriptor)
///   push constants      : dispatch descriptor      FGpuSkinDispatchDesc (32 B, offset 0)
/// @endcode
///
/// Why the descriptor is a PUSH CONSTANT and not a fifth SSBO: it is 32 bytes that change per dispatch,
/// so a push constant costs one already-batched `vkCmdPushConstants` and needs no descriptor, no
/// `CpuToGpu` allocation and no upload at all. It also keeps the pipeline inside the four storage slots
/// every Set 0 table revision has (the Wave-0 table widened 4 -> 8; this pass needs only 4, so it runs
/// unchanged on both).
///
/// Zero-blocking upload contract: both bone palettes live in `CpuToGpu` (persistently mapped) memory, so
/// a per-frame `UploadBones` is a `memcpy` + flush and is NOT counted by `IRHI::GetBlockingUploadCount()`
/// — the observable a steady-state frame is graded against. The source vertex buffer is a one-time
/// `GpuOnly` upload (a mesh is uploaded once, never per frame).
///
/// MULTI-FRAME-IN-FLIGHT contract (the palette RING): one pair of palettes is not enough for a host with
/// `IRHI::GetFramesInFlight() >= 2`. `IRHI::BeginFrameSlot(Slot)` only waits THAT slot's fence, so slot
/// N+1's `UploadBones` for frame N+1 would rewrite the `CpuToGpu` bytes that slot N's still-in-flight
/// dispatch is reading (a torn palette: a limb drawn with half of the previous pose). The palettes are
/// therefore a RING of `SlotCount == IRHI::GetFramesInFlight()` pairs, and the ring depth is the DEVICE's
/// own `K` — the same value `r.FramesInFlight` resolves to, never a local copy of it — so a frame may only
/// ever touch the slot whose fence was just waited:
/// @code
///   UploadBonesForSlot(Curr, Prev, Frame, Payload.Slot);   // memcpy into ring[Slot % SlotCount]
///   RecordDispatchForSlot(Commands, Payload.Slot);         // reads ring[Slot % SlotCount]
/// @endcode
/// `UploadBones` / `RecordDispatch` keep operating on slot 0 with byte-identical behaviour, so every
/// pre-ring caller (the sandbox suites, a bake, a headless probe) is source- and behaviour-compatible: a
/// single-slot host has `SlotCount == 1` and slot 0 IS the only slot.
///
/// Why a fixed-capacity array and not a `std::vector`: the ring is created ONCE in `Initialize` and read
/// on the frame path, so it must not allocate (a per-frame allocation inside the gather is exactly the
/// hidden cost the GPU path exists to remove). `KMaxGpuSkinningRingSlots` is that capacity, and a device
/// whose `K` exceeds it is REFUSED at `Initialize` with a diagnostic instead of having its slots aliased
/// onto each other — the refusal `IRHI::GetFramesInFlight()`'s own contract asks a consumer for ("derive
/// its own depth from this value, and REFUSE a disagreement or an out-of-range slot instead of clamping").
/// Every host in this repository runs `K == 2` (`Samples/Sandbox` pins `KFramesInFlight = 2` and the engine
/// runtime's default is 2), i.e. the ring has one slot of headroom; raising the constant is a one-line
/// change with no other code to touch.
///
/// Arithmetic contract: `GpuSkinComputeGlsl` performs exactly the accumulation order of
/// `Animation::SkinMeshCpu` (influence order, skip a non-positive weight, skip an out-of-range bone,
/// rescale by `1 / sum` above `KGpuSkinWeightSumEpsilon`, normalise at the end), so the two agree inside
/// `1e-4` per component. `Animation::BuildGpuSkinnedVerticesCpu` is the same arithmetic in CPU form and
/// is the second oracle the acceptance suite uses.
#pragma once

#include <Animation/GpuSkinningTypes.h>
#include <Math/IMath.h>
#include <Render/IRender.h>
#include <Render/ShaderProgramDesc.h>
#include <Render/SkinnedMeshVertexFactory.h>
#include <Render/VertexFactory.h>
#include <RHI/IRHI.h>
#include <Shader/IShaderProgramLibrary.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

// =============================================================================================
// 0. The push-constant block, generated from ONE `.block`
// =============================================================================================
//
// `maho_generate_ubo_layout(TARGET Render BLOCKS
//                           Public/Render/Shaders/Blocks/GpuSkinPushConstants.block)`
// (this plugin's `CMakeLists.txt`) writes `GeneratedUboLayout/GpuSkinPushConstants.generated.h` into
// the BUILD tree, and the generator exports that directory through `Render.Interfaces` -- this header
// is public and header-only, so a consumer of `GpuSkinning.h` needs the path as much as `Render.dll`
// does. The header carries, from ONE std430 pass:
//
//   KGpuSkinPushBlockBytes                 the range size = `VkPushConstantRange::size` (32)
//   KGpuSkinPushOffset_Dispatch            the record's offset in the block (0)
//   KGpuSkinPushStructBytes_Dispatch       the record's size (32)
//   KGpuSkinPushOffset_Dispatch_<Member>   per-member offset -- what `offsetof` reports on the CPU
//   KGpuSkinPushBlockGlsl                  the GLSL declaration, every member `layout(offset = N)`
//
// The generated header carries no `#include` of its own -- it is expanded INSIDE this namespace, so a
// standard header pulled in there would be a namespace-pollution bug -- which is why `<cstdint>` above
// must precede it.
namespace GpuSkinLayoutDetail
{
#include "GpuSkinPushConstants.generated.h"
} // namespace GpuSkinLayoutDetail

// =============================================================================================
// 1. The Set 0 binding contract (frozen, and derived from `IRHI`'s own constants)
// =============================================================================================

/// @brief Storage-buffer SLOT (0-based inside the storage group, i.e. `binding = 12 + Slot`) of each SSBO.
inline constexpr std::uint32_t KGpuSkinSourceVertexSlot  = 0u;
inline constexpr std::uint32_t KGpuSkinCurrentBoneSlot  = 1u;
inline constexpr std::uint32_t KGpuSkinPreviousBoneSlot = 2u;
inline constexpr std::uint32_t KGpuSkinOutputVertexSlot = 3u;

/// @brief How many Set 0 storage-buffer slots the skinning pipeline declares (`4`).
inline constexpr std::uint32_t KGpuSkinStorageBufferBindingCount = 4u;

/// @brief How many palette ring slots a `FGpuSkinningContext` can hold (`IRHI::GetFramesInFlight()` sized).
///
/// The capacity of the FIXED array the palettes live in (see the file header's "MULTI-FRAME-IN-FLIGHT
/// contract"): `Initialize` creates exactly `IRHI::GetFramesInFlight()` pairs and REFUSES a device whose
/// `K` is larger, rather than aliasing two frames onto one palette. `4` is one slot of headroom over the
/// `K == 2` every host in this repository runs.
inline constexpr std::size_t KMaxGpuSkinningRingSlots = 4u;

/// @brief The push-constant byte range the dispatch descriptor occupies (offset 0, 32 bytes).
///
/// GENERATED, never hand-computed: `GpuSkinPushConstants.block` is the single source of the record's
/// field list, the order and this byte count. This number IS
/// `FRHIComputePipelineDesc::PushConstantBytes` and the size `PushConstants` uploads, so the pipeline
/// range and the shader declaration cannot disagree -- the kernel splices the same header's GLSL text
/// (see `BuildGpuSkinComputeSource`).
inline constexpr std::uint32_t KGpuSkinPushConstantBytes = GpuSkinLayoutDetail::KGpuSkinPushBlockBytes;

static_assert(KGpuSkinSourceVertexSlot == 0u && KGpuSkinOutputVertexSlot == 3u,
	"the four skinning SSBOs occupy the CONTIGUOUS slots 0..3 so one count describes the whole layout");
static_assert(KStorageBufferBindingBase + KGpuSkinStorageBufferBindingCount
		<= KStorageBufferBindingBase + KMaxStorageBufferBindings,
	"the GPU skinning SSBOs must fit inside the Set 0 storage-buffer group");
static_assert(KStorageBufferBindingBase + KGpuSkinStorageBufferBindingCount <= KStorageImageBindingBase,
	"the GPU skinning SSBOs must END before the storage-image group starts");
static_assert(KGpuSkinPushConstantBytes == 32u && KGpuSkinPushConstantBytes <= 128u,
	"Vulkan guarantees 128 push-constant bytes; the 32-byte descriptor uses a quarter of them");
// THE CPU <-> GLSL LAYOUT GUARD of the push range. The CPU mirror is `FGpuSkinDispatchDesc`
// (`Animation/GpuSkinningTypes.h`, 32 B, `alignas(16)`); the GPU side is the `.block`'s
// `GpuSkinDispatchDesc` record, whose record-relative offsets are zero-based exactly like the C++
// struct's (the record sits at byte 0 of the range), so each `offsetof` is pinned DIRECTLY against the
// generated number. A member inserted on EITHER side therefore fails HERE, in every translation unit
// that includes this header, instead of the shader reading one field out of another.
static_assert(GpuSkinLayoutDetail::KGpuSkinPushOffset_Dispatch == 0u
		&& GpuSkinLayoutDetail::KGpuSkinPushStructBytes_Dispatch == sizeof(FGpuSkinDispatchDesc),
	"the dispatch record is the WHOLE push range: its generated offset must be 0 and its generated "
	"size the CPU record's `sizeof` (a record that grew on one side would move the last member past "
	"the 32 B the pipeline declares)");
static_assert(offsetof(FGpuSkinDispatchDesc, VertexCount)
		== GpuSkinLayoutDetail::KGpuSkinPushOffset_Dispatch_VertexCount,
	"VertexCount: the CPU offsetof must equal the .block's generated std430 offset");
static_assert(offsetof(FGpuSkinDispatchDesc, BoneCount)
		== GpuSkinLayoutDetail::KGpuSkinPushOffset_Dispatch_BoneCount,
	"BoneCount: the CPU offsetof must equal the .block's generated std430 offset");
static_assert(offsetof(FGpuSkinDispatchDesc, ThreadGroupSize)
		== GpuSkinLayoutDetail::KGpuSkinPushOffset_Dispatch_ThreadGroupSize,
	"ThreadGroupSize: the CPU offsetof must equal the .block's generated std430 offset");
static_assert(offsetof(FGpuSkinDispatchDesc, bHasPreviousFrame)
		== GpuSkinLayoutDetail::KGpuSkinPushOffset_Dispatch_bHasPreviousFrame,
	"bHasPreviousFrame: the CPU offsetof must equal the .block's generated std430 offset");
static_assert(offsetof(FGpuSkinDispatchDesc, WeightSumEpsilon)
		== GpuSkinLayoutDetail::KGpuSkinPushOffset_Dispatch_WeightSumEpsilon,
	"WeightSumEpsilon: the CPU offsetof must equal the .block's generated std430 offset");
static_assert(offsetof(FGpuSkinDispatchDesc, FrameNumber)
		== GpuSkinLayoutDetail::KGpuSkinPushOffset_Dispatch_FrameNumber,
	"FrameNumber: the CPU offsetof must equal the .block's generated std430 offset");
static_assert(offsetof(FGpuSkinDispatchDesc, PreviousFrameNumber)
		== GpuSkinLayoutDetail::KGpuSkinPushOffset_Dispatch_PreviousFrameNumber,
	"PreviousFrameNumber: the CPU offsetof must equal the .block's generated std430 offset");
static_assert(offsetof(FGpuSkinDispatchDesc, Reserved)
			+ GpuSkinLayoutDetail::KGpuSkinPushSpan_Dispatch_Reserved
		== KGpuSkinPushConstantBytes,
	"the LAST member must end exactly at the generated range size: that end IS the "
	"`VkPushConstantRange::size`, so a member appended to the .block without the C++ struct would push "
	"fewer bytes than the shader declares");
static_assert(KGpuSkinSourceVertexStride == 20u * sizeof(float),
	"the source vertex is 80 B: 5 vec4 (position / normal / tangent / indices / weights)");
static_assert(KGpuSkinnedVertexStride == 16u * sizeof(float),
	"the skinned vertex is 64 B: 4 vec4 (current / previous / normal / tangent)");
static_assert(KGpuSkinBoneMatrixStride == sizeof(FMat4),
	"one bone palette entry is one FMat4, uploaded verbatim as 4 column-major vec4");

// =============================================================================================
// 2. The GLSL 450 compute skinning shader
// =============================================================================================

/// @brief The complete compute skinning shader (one dispatch writes current AND previous frames).
///
/// It is a `std::string_view` constant (not a file) for the same reason every other GPU mechanism in
/// this engine embeds its GLSL: a shader that ships next to its caller can never drift from the C++ that
/// binds it, and `FGpuSkinningContext::Initialize` verifies the two markers below before it compiles.
///
/// Structure follows UE 5.6 `GpuSkinCacheComputeShader.usf` + `GpuSkinCommon.ush`: the bone matrices are
/// a palette indexed by the vertex's own 4 packed indices, the blend is a weighted sum, a weight sum that
/// is not 1 is rescaled (the "importer rounded the weights" fix), and the tangent basis is skinned with
/// the same blend matrix as the normal. What is Maho-specific is the DOUBLE-ENDED output: the previous
/// frame's position is skinned in the same pass with the previous palette, which is what a motion-vector
/// / TAA consumer needs and what UE computes in a second `SkinPreviousPosition` path.
#include "Shaders/KGpuSkinComputeGlsl.glsl.h"

/// @brief Marker the shader MUST contain (the workgroup width the CPU's group count is derived from).
inline constexpr std::string_view KGpuSkinGlslThreadGroupMarker = "local_size_x = 64";

/// @brief Marker the shader MUST contain (it really writes all four skinned components).
inline constexpr std::string_view KGpuSkinGlslOutputMarker = "SkinnedVertices[VertexIndex].CurrTangent";

/// @brief The ONE line a `.glsl` leaves where it used to declare a GPU block by hand.
///
/// `//@MAHO_UBO_BLOCK@` is the codebase-wide spelling of "a generated declaration is spliced here"; a
/// second spelling would make the migration greppable only half-way.
inline constexpr std::string_view KGpuSkinBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief How many `KGpuSkinBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: the marker count of the EMBEDDED kernel is a BUILD-time fact, so the
/// `static_assert` below pins it instead of leaving it to a run-time scan on the first `Initialize`.
[[nodiscard]] constexpr std::size_t CountGpuSkinBlockMarkers(std::string_view Source) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Source.find(KGpuSkinBlockMarker); At != std::string_view::npos;
		At = Source.find(KGpuSkinBlockMarker, At + KGpuSkinBlockMarker.size()))
	{
		++Count;
	}
	return Count;
}

// ── 2.1 The kernel's own invariants, pinned at BUILD time ──────────
//
// These two `static_assert`s are about the LITERAL (`KGpuSkinComputeGlsl`), not about the assembly: they
// are what turns "the `.glsl` lost (or gained) a marker" or "the kernel renamed its dispatch record" into
// a build failure in every translation unit that includes this header, instead of into a splice at an
// ambiguous position or a glslang error on the first `Initialize`.

static_assert(CountGpuSkinBlockMarkers(KGpuSkinComputeGlsl) == 1u,
	"the compute kernel keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker: none means the .glsl lost the "
	"position of its push-constant declaration, two mean an ambiguous splice position");
// The `.block` declares `GpuSkinDispatchDesc` as an EXTERNAL record: it owns that record's LAYOUT and
// the kernel must keep OWNING its definition (the spliced declaration names the type, the kernel
// supplies it above the marker). A rename in the kernel alone would otherwise surface only when the
// stage is compiled, on the first `Initialize`, so the type name is pinned here at BUILD time.
static_assert(KGpuSkinComputeGlsl.find("struct GpuSkinDispatchDesc") != std::string_view::npos,
	"the kernel must still define `struct GpuSkinDispatchDesc`: `GpuSkinPushConstants.block` declares "
	"it external, so the two names cannot diverge (a rename would leave the spliced push-constant "
	"declaration naming an undeclared type)");

// ── 2.2 The program description -- the kernel's assembly, as DATA ──────────
//
// Before F2 this stage was a `std::string` built by one append sequence plus a `Source.find` splice:
//
//     const std::size_t At = KGpuSkinComputeGlsl.find(KGpuSkinBlockMarker);
//     std::string Source{ KGpuSkinComputeGlsl.substr(0u, At) };             // the caller owned the prologue
//     Source.append(GpuSkinLayoutDetail::KGpuSkinPushBlockGlsl);           // ... and the splice position
//     Source.append(KGpuSkinComputeGlsl.substr(At + KGpuSkinBlockMarker.size()));
//
// `KGpuSkinComputeGlsl.glsl` is a COMPLETE single-file stage -- its FIRST line is `#version 450` -- so
// `MakeMarkedProgramParts` converts it in ONE call with `bFirstSliceIsPreamble = true`: the text before
// the marker becomes the `Preamble` (so the directive is still at byte 0), the marker becomes the
// `BlockDeclaration`, and the text after it stays a `SourceText`. The marker scan happens ONCE, HERE, at
// compile time; the assembler that walks the result has no `find`, no `replace` and no count, and the
// `bFirstSliceIsPreamble` flag is the ONE place that says "this `.glsl` owns its `#version`".
//
// WHY A `BlockPart` AND NOT `BlockPartWithMacro`: a push constant is not descriptor-backed, so the
// generated declaration bakes no `binding` and names no slot macro. The part therefore carries neither a
// `Binding` nor a `BindingMacro`, and the assembler emits no `#undef` / `#define` line -- which is why
// the assembled bytes are the literal's bytes plus the block's bytes and nothing else.

/// @brief The parts of `Render.GpuSkinCompute` (3): `[Preamble][PUSH BLOCK][tail]`.
inline constexpr auto KGpuSkinComputeProgramParts = MakeMarkedProgramParts(KGpuSkinComputeGlsl,
	std::array<FShaderProgramPart, 1u>{ BlockPart(GpuSkinLayoutDetail::KGpuSkinPushBlockGlsl) },
	/*bFirstSliceIsPreamble=*/true);

static_assert(CountShaderBlockMarkers(KGpuSkinComputeGlsl) == 1u
		&& KGpuSkinComputeProgramParts.size() == 3u,
	"the kernel carries exactly ONE '//@MAHO_UBO_BLOCK@' marker and `MakeMarkedProgramParts` was given "
	"exactly ONE block for it, so the part table is [Preamble][PUSH BLOCK][tail]: one marker per "
	"generated declaration, in order");
static_assert(KGpuSkinComputeProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KGpuSkinComputeProgramParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KGpuSkinComputeProgramParts[2].Type == EShaderProgramPartType::SourceText,
	"`Render.GpuSkinCompute` is [Preamble: the kernel up to the marker][the generated push-constant "
	"declaration][the kernel after it] -- the prologue is a part TYPE, never a caller's append");
static_assert(KGpuSkinComputeProgramParts[0].Text.starts_with(KShaderProgramVersionDirective)
		&& CountVersionDirectives(KGpuSkinComputeProgramParts[0].Text) == 1u
		&& CountVersionDirectives(KGpuSkinComputeProgramParts[2].Text) == 0u,
	"the ONE `#version` line lives in the `Preamble` part (the kernel's first line) and never in the "
	"tail: glslang accepts the directive only as the first token of the stage");
static_assert(KGpuSkinComputeProgramParts[1].Text
			== std::string_view{ GpuSkinLayoutDetail::KGpuSkinPushBlockGlsl }
		&& KGpuSkinComputeProgramParts[1].Binding.empty()
		&& KGpuSkinComputeProgramParts[1].BindingMacro.empty()
		&& KGpuSkinComputeProgramParts[1].Text.ends_with("};\n"),
	"part 1 IS the generated `GpuSkinPushConstants` declaration, verbatim, carrying NO `GD_UBO_BINDING` "
	"token (a push constant has no descriptor slot). Its trailing newline is what keeps the byte after "
	"the declaration a line break: the marker line's own `\\n` is the first byte of part 2");

/// @brief THE description of the GPU skinning kernel (`Render.GpuSkinCompute`).
///
/// The stage is `Compute` because that is the stage these bytes compile as -- it is a field and not an
/// inference from `Id`, so a rename cannot silently change it. The `Id` is the program's stable name
/// (`FGpuSkinningContextDesc::DebugName`'s family today, the F3 cache key's name later).
inline constexpr FShaderProgramDesc KGpuSkinComputeProgramDesc = {
	"Render.GpuSkinCompute",
	EShaderStageType::Compute,
	KGpuSkinComputeProgramParts,
};

static_assert(CheckShaderProgramDesc(KGpuSkinComputeProgramDesc).IsLegal(),
	"`Render.GpuSkinCompute` must satisfy the assembly contract at BUILD time: ONE `Preamble` carrying "
	"the ONE `#version` line, first, then the generated push-constant declaration at its position");

// ── 2.3 The production entry point ──────────

/// @brief The kernel the compiler is handed: `KGpuSkinComputeProgramDesc`, assembled by the ONE assembler.
///
/// This is what `FGpuSkinningContext::Initialize` compiles, never the raw embedded text, so the
/// push-constant block the shader declares and the range the pipeline declares
/// (`KGpuSkinPushConstantBytes`) come from the same `.block`.
///
/// There is no second assembly path: the function is a call, not a sequence. That is also what removes
/// the pre-F2 `Source.find(...)` -- and with it the constant-conditional `if` on its result, which MSVC
/// /W4 reports as C4127.
[[nodiscard]] inline std::string BuildGpuSkinComputeSource()
{
	return AssembleShaderProgram(KGpuSkinComputeProgramDesc);
}

// ── 2.4 The DIAGNOSTIC-ONLY oracle -- the pre-F2 assembly, VERBATIM ──────────
//
// This is the code the desc replaced, kept byte for byte: `Samples/Sandbox/Private/B5_GpuSkinningTests.h`
// asserts that the desc path and this oracle produce the same LENGTH, the same BYTES and the same
// SHA-256, which is what makes "the migration changed no shader text" a CI result instead of an
// argument. Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes this
// together with them, at which point there is no text left to reconcile against.

/// @brief **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly of the kernel (the oracle of `Render.GpuSkinCompute`).
///
/// `At` is `constexpr` and the branch is `if constexpr` on purpose: the marker's position is a BUILD-time
/// fact of the embedded literal, so testing it with a plain `if` is the constant conditional `/W4` flags
/// as C4127. The condition is still spelled out -- and the discarded branch still returns the literal, as
/// the old code did when the marker was missing -- so the taken branch's bytes are UNCHANGED.
[[nodiscard]] inline std::string BuildGpuSkinComputeSourceLegacy()
{
	constexpr std::size_t At = KGpuSkinComputeGlsl.find(KGpuSkinBlockMarker);
	if constexpr (At == std::string_view::npos)
	{
		// Unreachable -- the `static_assert` above proves the marker is there exactly once -- but a
		// silent `substr` on `npos` would be a thrown exception inside a `[[nodiscard]]` factory.
		return std::string{ KGpuSkinComputeGlsl };
	}
	else
	{
		std::string Source{ KGpuSkinComputeGlsl.substr(0u, At) };
		Source.append(GpuSkinLayoutDetail::KGpuSkinPushBlockGlsl);
		Source.append(KGpuSkinComputeGlsl.substr(At + KGpuSkinBlockMarker.size()));
		return Source;
	}
}

// =============================================================================================
// 3. The context description
// =============================================================================================

/// @brief The capacity a `FGpuSkinningContext` is created with (every buffer is sized from it once).
struct FGpuSkinningContextDesc
{
	/// @brief Maximum vertices of ONE dispatch (`> 0`). The source / output SSBOs are sized for it.
	std::uint32_t    MaxVertexCount = 0u;

	/// @brief Maximum bones of the palette (`1 .. KGpuSkinMaxBones`, the packed 8-bit index limit).
	std::uint32_t    MaxBoneCount = 0u;

	/// @brief Diagnostics name (pipeline / buffer labels).
	std::string_view DebugName = "Maho.GpuSkinning";
};

// =============================================================================================
// 4. The context
// =============================================================================================

/// @brief Owns the four SSBOs and the compute pipeline of ONE skinned mesh (or one pooled bank).
///
/// Lifetime: `Initialize` creates GPU objects, `Release` (and the destructor) destroys them. Every handle
/// is the RHI's own 8-byte value, so the context never outlives the device it was created on — the caller
/// releases it before uninstalling `RHI`, exactly like every other GPU resource in the engine.
class FGpuSkinningContext final
{
public:
	FGpuSkinningContext() = default;

	~FGpuSkinningContext()
	{
		Release();
	}

	FGpuSkinningContext(const FGpuSkinningContext&)            = delete;
	FGpuSkinningContext& operator=(const FGpuSkinningContext&) = delete;
	FGpuSkinningContext(FGpuSkinningContext&&)                 = delete;
	FGpuSkinningContext& operator=(FGpuSkinningContext&&)      = delete;

	// ── Lifetime ──────────────────────────────────────────────────────────────────────────────

	/// @brief Acquires the declared kernel (`Render.GpuSkinCompute`) and creates every GPU object.
	/// @param Render Unused since the M1 cut-over: the kernel is acquired from the anonymous
	///        `IShaderProgramLibrary` by program id, so no `IRenderService` entry point is needed. The
	///        parameter stays so every existing caller keeps compiling unchanged.
	/// @param OutError Receives a human-readable reason on failure (cleared on success). The library
	///        logs the catalog / compiler detail (`ShaderProgram` category) and files every compiled
	///        program in `/Saved/ShaderDDC`, so this driver never has to hold a diagnostic string.
	/// @return `false` when the RHI / the shader-program library is absent, the description is invalid
	///         or the program cannot be acquired.
	[[nodiscard]] bool Initialize(IRHI& InRHI, IRenderService& Render, const FGpuSkinningContextDesc& InDesc,
		std::string* OutError = nullptr)
	{
		(void)Render;
		if (OutError != nullptr)
		{
			OutError->clear();
		}
		// The shader and the CPU group-count arithmetic share ONE constant; verify the source before the
		// program is acquired so a hand-edited GLSL can never silently disagree with
		// `GetGpuSkinDispatchGroupCount`. The text checked is the SPLICED one
		// (`BuildGpuSkinComputeSource`), because that -- not the raw embedded text -- is what the catalog
		// registers: the push-constant declaration lives in `GpuSkinPushConstants.block`, so the markers
		// of interest are the body's own. This check is the ONLY reader of `Source` here: the kernel
		// itself is acquired BY ID, so no GLSL string is handed to the library.
		const std::string Source = BuildGpuSkinComputeSource();
		if (Source.find(KGpuSkinGlslThreadGroupMarker) == std::string_view::npos
			|| Source.find(KGpuSkinGlslOutputMarker) == std::string_view::npos)
		{
			if (OutError != nullptr)
			{
				*OutError = "KGpuSkinComputeGlsl lost its thread-group or output marker";
			}
			return false;
		}

		// `Render.GpuSkinCompute` is the ONE declarative record of this kernel (its `FShaderProgramDesc`
		// below, registered by `Render/Private/RenderShaderCatalog.cpp`), so this driver asks the
		// anonymous library for it by id: the content key, the memory LRU, the in-flight de-duplication
		// and the `/Saved/ShaderDDC` entry are all derived from the SAME assembled bytes, in a shipped
		// build answered from the loaded catalog without compiling anything at all.
		std::vector<std::uint32_t> Spirv;
		IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
		if (ShaderLib == nullptr
			|| !ShaderLib->AcquireProgramForDevice(FProgramId::FromLiteral("Render.GpuSkinCompute"),
				EShaderStageType::Compute, {}, Spirv)
			|| Spirv.empty())
		{
			if (OutError != nullptr)
			{
				*OutError = "the 'Render.GpuSkinCompute' program could not be acquired from the "
							"shader-program library (see the 'ShaderProgram' log line for the catalog / "
							"compiler diagnostic)";
			}
			return false;
		}
		return InitializeWithSpirv(InRHI, Spirv, InDesc, OutError);
	}

	/// @brief The same as `Initialize` but with the SPIR-V already in hand (a pre-baked shader blob).
	[[nodiscard]] bool InitializeWithSpirv(IRHI& InRHI, std::span<const std::uint32_t> Spirv,
		const FGpuSkinningContextDesc& InDesc, std::string* OutError = nullptr)
	{
		if (OutError != nullptr)
		{
			OutError->clear();
		}
		const auto Fail = [OutError](const char* Reason) -> bool
		{
			if (OutError != nullptr)
			{
				*OutError = Reason;
			}
			return false;
		};
		// The same refusal with a COMPUTED message (a diagnostic that has to name two numbers cannot be a
		// `const char*`; nothing on the success path allocates a string).
		const auto FailText = [OutError](const std::string& Reason) -> bool
		{
			if (OutError != nullptr)
			{
				*OutError = Reason;
			}
			return false;
		};

		Release();

		if (Spirv.empty())
		{
			return Fail("the compute SPIR-V bytecode is empty");
		}
		if (InDesc.MaxVertexCount == 0u)
		{
			return Fail("MaxVertexCount must be >= 1");
		}
		if (InDesc.MaxBoneCount == 0u || InDesc.MaxBoneCount > KGpuSkinMaxBones)
		{
			return Fail("MaxBoneCount must be in 1 .. KGpuSkinMaxBones (the packed 8-bit index limit)");
		}

		RHI            = &InRHI;
		MaxVertexCount = InDesc.MaxVertexCount;
		MaxBoneCount   = InDesc.MaxBoneCount;

		// The palette ring's depth IS the device's ring depth (`IRHI::GetFramesInFlight()`), never a local
		// copy of `r.FramesInFlight` and never a constant: that is what makes "a frame only rewrites the
		// slot whose fence `BeginFrameSlot` just waited" true by construction. `0` means the device is not
		// initialized (no buffer can be created on it either), for which ONE slot is the correct ring (a
		// device that holds no submission in flight cannot tear a palette).
		const std::size_t DeviceSlots = InRHI.GetFramesInFlight();
		const std::size_t RingSlots   = (DeviceSlots == 0u) ? 1u : DeviceSlots;
		if (RingSlots > KMaxGpuSkinningRingSlots)
		{
			// REFUSED, not clamped (see the file header): aliasing two in-flight frames onto one palette
			// would be a torn pose that no test can see, so the caller is told to grow the capacity.
			return FailText("the device's ring depth K=" + std::to_string(DeviceSlots)
				+ " exceeds KMaxGpuSkinningRingSlots=" + std::to_string(KMaxGpuSkinningRingSlots)
				+ " (Render/GpuSkinning.h): a palette ring cannot be deeper than its fixed capacity, and "
				  "aliasing two in-flight frames onto one palette would tear it");
		}
		SlotCount = RingSlots;

		FRHIBufferDesc SourceDesc{};
		SourceDesc.SizeBytes = static_cast<std::uint64_t>(MaxVertexCount) * KGpuSkinSourceVertexStride;
		SourceDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		SourceDesc.Memory    = ERHIMemoryUsage::GpuOnly;
		SourceDesc.DebugName = InDesc.DebugName;
		SourceVertexBuffer   = RHI->CreateBuffer(SourceDesc);

		// The palette RING: `SlotCount` pairs of `CpuToGpu` (persistently mapped) buffers, so a frame's
		// `UploadBonesForSlot` is a memcpy + flush and is NOT a blocking staging round trip, while a slot's
		// bytes are only rewritten after that slot's fence was waited.
		FRHIBufferDesc BoneDesc{};
		BoneDesc.SizeBytes = static_cast<std::uint64_t>(MaxBoneCount) * KGpuSkinBoneMatrixStride;
		BoneDesc.Usage     = ERHIBufferUsage::Storage;
		BoneDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		BoneDesc.DebugName = InDesc.DebugName;
		for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
		{
			CurrentBoneBuffers[Slot]  = RHI->CreateBuffer(BoneDesc);
			PreviousBoneBuffers[Slot] = RHI->CreateBuffer(BoneDesc);
		}

		FRHIBufferDesc OutputDesc{};
		OutputDesc.SizeBytes = static_cast<std::uint64_t>(MaxVertexCount) * KGpuSkinnedVertexStride;
		// `Vertex` is what makes the SAME buffer drawable by `FSkinnedMeshVertexFactory`; `TransferSrc` is
		// the readback path the acceptance suite grades.
		OutputDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc
			| ERHIBufferUsage::Vertex;
		OutputDesc.Memory    = ERHIMemoryUsage::GpuOnly;
		OutputDesc.DebugName = InDesc.DebugName;
		SkinnedVertexBuffer  = RHI->CreateBuffer(OutputDesc);

		if (!SourceVertexBuffer.IsValid() || !SkinnedVertexBuffer.IsValid())
		{
			Release();
			return Fail("buffer creation failed");
		}
		for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
		{
			if (!CurrentBoneBuffers[Slot].IsValid() || !PreviousBoneBuffers[Slot].IsValid())
			{
				Release();
				return Fail("palette ring buffer creation failed");
			}
		}

		FRHIComputePipelineDesc PipelineDesc{};
		PipelineDesc.ComputeSpirv              = Spirv;
		// The 32-byte descriptor is the ONLY push constant: `RecordDispatch` re-pushes it per dispatch, so
		// the pipeline layout never needs a fifth storage slot and no upload happens on the frame path.
		PipelineDesc.PushConstantBytes         = KGpuSkinPushConstantBytes;
		PipelineDesc.UniformBindingCount       = 0u;
		PipelineDesc.SampledTextureBindingCount = 0u;
		PipelineDesc.StorageBufferBindingCount = KGpuSkinStorageBufferBindingCount;
		PipelineDesc.StorageImageBindingCount  = 0u;
		PipelineDesc.DebugName                 = InDesc.DebugName;
		Pipeline                               = RHI->CreateComputePipeline(PipelineDesc);
		if (!Pipeline.IsValid())
		{
			Release();
			return Fail("compute pipeline creation failed");
		}

		// A freshly initialized context dispatches nothing: `RecordDispatch` refuses until a caller has
		// uploaded vertices, so a shader can never read a vertex count the caller did not ask for. Every
		// ring slot starts in the same "no palette" state.
		CurrentVertexCount = 0u;
		SlotStates         = {};
		for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
		{
			SlotStates[Slot].PreviousFrameNumber = KGpuSkinNoPreviousFrameNumber;
		}
		return true;
	}

	/// @brief Destroys every GPU object this context owns (idempotent; safe on a never-initialized one).
	void Release()
	{
		if (RHI != nullptr)
		{
			if (Pipeline.IsValid())
			{
				RHI->DestroyComputePipeline(Pipeline);
			}
			if (SourceVertexBuffer.IsValid())
			{
				RHI->DestroyBuffer(SourceVertexBuffer);
			}
			// EVERY ring slot, not just the ones the current depth happens to name: a context that was
			// initialized with K=2 and is released after a device change still owns both pairs (R14: 0
			// leaked GPU handles, no "the deepest slot leaked because SlotCount was cleared first").
			for (std::size_t Slot = 0; Slot < KMaxGpuSkinningRingSlots; ++Slot)
			{
				if (CurrentBoneBuffers[Slot].IsValid())
				{
					RHI->DestroyBuffer(CurrentBoneBuffers[Slot]);
				}
				if (PreviousBoneBuffers[Slot].IsValid())
				{
					RHI->DestroyBuffer(PreviousBoneBuffers[Slot]);
				}
			}
			if (SkinnedVertexBuffer.IsValid())
			{
				RHI->DestroyBuffer(SkinnedVertexBuffer);
			}
		}
		Pipeline             = {};
		SourceVertexBuffer   = {};
		CurrentBoneBuffers   = {};
		PreviousBoneBuffers  = {};
		SkinnedVertexBuffer  = {};
		RHI                  = nullptr;
		MaxVertexCount       = 0u;
		MaxBoneCount         = 0u;
		CurrentVertexCount   = 0u;
		SlotCount            = 0u;
		SlotStates           = {};
	}

	// ── State ────────────────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (RHI == nullptr || SlotCount == 0u || SlotCount > KMaxGpuSkinningRingSlots
			|| !Pipeline.IsValid() || !SourceVertexBuffer.IsValid() || !SkinnedVertexBuffer.IsValid())
		{
			return false;
		}
		for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
		{
			if (!CurrentBoneBuffers[Slot].IsValid() || !PreviousBoneBuffers[Slot].IsValid())
			{
				return false;
			}
		}
		return true;
	}

	/// @brief How many palette ring slots this context created (`1` for a never-initialized one).
	[[nodiscard]] std::size_t GetSlotCount() const noexcept
	{
		return SlotCount;
	}

	[[nodiscard]] std::uint32_t GetMaxVertexCount() const noexcept
	{
		return MaxVertexCount;
	}
	[[nodiscard]] std::uint32_t GetMaxBoneCount() const noexcept
	{
		return MaxBoneCount;
	}
	/// @brief The descriptor the NEXT `RecordDispatch` (slot 0) would push.
	///
	/// A value: it is built from the live counters of that slot, never stored, so it cannot go stale.
	[[nodiscard]] FGpuSkinDispatchDesc GetDispatchDesc() const noexcept
	{
		return GetDispatchDescForSlot(0u);
	}

	/// @brief The descriptor the NEXT `RecordDispatchForSlot(.., Slot)` would push.
	///
	/// Per slot, because a frame's `BoneCount` / frame numbers describe THAT slot's palette: a ring slot
	/// that has never been uploaded reports `BoneCount == 0`, so its dispatch is refused rather than
	/// pushing the other slot's numbers over an uninitialised palette.
	[[nodiscard]] FGpuSkinDispatchDesc GetDispatchDescForSlot(std::size_t Slot) const noexcept
	{
		if (SlotCount == 0u)
		{
			return {};
		}
		const FGpuSkinSlotState& State = SlotStates[Slot % SlotCount];
		return BuildGpuSkinDispatchDesc(CurrentVertexCount, State.CurrentBoneCount,
			State.bHasPreviousFrame, State.CurrentFrameNumber, State.PreviousFrameNumber);
	}

	/// @brief The X workgroup count of the next dispatch (`0` before any vertex upload).
	[[nodiscard]] std::uint32_t GetDispatchGroupCount() const noexcept
	{
		return GetGpuSkinDispatchGroupCount(CurrentVertexCount);
	}

	[[nodiscard]] FRHIBufferHandle GetSourceVertexBuffer() const noexcept
	{
		return SourceVertexBuffer;
	}
	/// @brief Slot 0's current palette (the pre-ring behaviour; see `GetCurrentBoneBufferForSlot`).
	[[nodiscard]] FRHIBufferHandle GetCurrentBoneBuffer() const noexcept
	{
		return GetCurrentBoneBufferForSlot(0u);
	}
	/// @brief Slot 0's previous palette (the pre-ring behaviour).
	[[nodiscard]] FRHIBufferHandle GetPreviousBoneBuffer() const noexcept
	{
		return GetPreviousBoneBufferForSlot(0u);
	}
	[[nodiscard]] FRHIBufferHandle GetCurrentBoneBufferForSlot(std::size_t Slot) const noexcept
	{
		return (SlotCount == 0u) ? FRHIBufferHandle{} : CurrentBoneBuffers[Slot % SlotCount];
	}
	[[nodiscard]] FRHIBufferHandle GetPreviousBoneBufferForSlot(std::size_t Slot) const noexcept
	{
		return (SlotCount == 0u) ? FRHIBufferHandle{} : PreviousBoneBuffers[Slot % SlotCount];
	}
	[[nodiscard]] FRHIBufferHandle GetSkinnedVertexBuffer() const noexcept
	{
		return SkinnedVertexBuffer;
	}
	[[nodiscard]] FRHIComputePipelineHandle GetPipeline() const noexcept
	{
		return Pipeline;
	}

	// ── Uploads (one blocking mesh upload at load time; two zero-blocking per-frame palette writes) ──

	/// @brief Uploads the static bind-pose vertices ONCE (`GpuOnly`, staged: a mesh is not per-frame data).
	/// @return `false` on an uninitialized context, an empty span or a span beyond `MaxVertexCount`.
	[[nodiscard]] bool UploadSourceVertices(std::span<const FGpuSkinSourceVertex> Vertices)
	{
		if (!IsValid() || Vertices.empty()
			|| Vertices.size() > static_cast<std::size_t>(MaxVertexCount))
		{
			return false;
		}
		if (!RHI->UploadBuffer(SourceVertexBuffer, std::as_bytes(Vertices)))
		{
			return false;
		}
		CurrentVertexCount = static_cast<std::uint32_t>(Vertices.size());
		return true;
	}

	/// @brief Uploads the current AND the previous bone palette for one frame into ring SLOT 0.
	///
	/// The pre-ring entry point, kept byte-identical for every existing caller: it IS
	/// `UploadBonesForSlot(..., 0u)`, and a single-slot host (`IRHI::GetFramesInFlight() == 1`) has no
	/// other slot anyway.
	[[nodiscard]] bool UploadBones(std::span<const FMat4> CurrentBones,
		std::span<const FMat4> PreviousBones, std::uint32_t FrameNumber)
	{
		return UploadBonesForSlot(CurrentBones, PreviousBones, FrameNumber, 0u);
	}

	/// @brief Uploads the current AND the previous bone palette for one frame into ring slot `Slot`.
	///
	/// ZERO blocking uploads: both palettes are `CpuToGpu` (persistently mapped), so this is a memcpy plus
	/// a flush, never a staged round trip.
	///
	/// @param CurrentBones  The palette this frame's pose produced (`BuildSkinningMatrices`).
	/// @param PreviousBones The palette of the previous frame, or an EMPTY span for the "reuse current"
	///                      path (the shader then writes `PrevPosition == CurrPosition`: a zero motion
	///                      vector instead of a stale one).
	/// @param FrameNumber   The frame the current palette was sampled at.
	/// @param Slot          The frame ring slot to write (`Slot % GetSlotCount()`; pass the SAME slot the
	///                      frame's `RecordDispatchForSlot` will read). Any monotonic counter works: the
	///                      RHI's own frame slot is already `< GetSlotCount()`.
	/// @return `false` when the two palettes disagree in size, a span exceeds `MaxBoneCount`, the context
	///         is invalid, or a write failed. On success THAT slot's descriptor is updated with it.
	[[nodiscard]] bool UploadBonesForSlot(std::span<const FMat4> CurrentBones,
		std::span<const FMat4> PreviousBones, std::uint32_t FrameNumber, std::size_t Slot)
	{
		if (!IsValid() || CurrentBones.empty()
			|| CurrentBones.size() > static_cast<std::size_t>(MaxBoneCount))
		{
			return false;
		}
		if (!PreviousBones.empty() && PreviousBones.size() != CurrentBones.size())
		{
			return false;
		}
		const std::size_t Index = Slot % SlotCount;
		if (!RHI->UploadBuffer(CurrentBoneBuffers[Index], std::as_bytes(CurrentBones)))
		{
			return false;
		}
		if (!PreviousBones.empty()
			&& !RHI->UploadBuffer(PreviousBoneBuffers[Index], std::as_bytes(PreviousBones)))
		{
			return false;
		}

		FGpuSkinSlotState& State = SlotStates[Index];
		State.CurrentBoneCount    = static_cast<std::uint32_t>(CurrentBones.size());
		State.bHasPreviousFrame   = !PreviousBones.empty();
		State.PreviousFrameNumber = State.bHasPreviousFrame ? State.CurrentFrameNumber
														  : KGpuSkinNoPreviousFrameNumber;
		State.CurrentFrameNumber  = FrameNumber;
		return true;
	}

	// ── Recording ────────────────────────────────────────────────────────────────────────────

	/// @brief Records the whole skinning dispatch of ring SLOT 0 (the pre-ring entry point).
	///
	/// @return `false` (recording NOTHING) when the context is invalid or slot 0 has no palette yet.
	[[nodiscard]] bool RecordDispatch(IRHICommandList& Commands) const
	{
		return RecordDispatchForSlot(Commands, 0u);
	}

	/// @brief Records the whole skinning dispatch of ring slot `Slot`: pipeline, the four SSBOs (the
	///        source stream, THAT slot's current + previous palette, the output cache), the push
	///        constants, the barrier and the dispatch.
	///
	/// The slot MUST be the one `UploadBonesForSlot` wrote for this frame: pairing them is what makes the
	/// dispatch read a palette whose bytes belong to it, and a slot that was never uploaded answers
	/// `false` instead of dispatching against an uninitialised palette.
	/// @return `false` (recording NOTHING) when the context is invalid or that slot has no palette yet.
	[[nodiscard]] bool RecordDispatchForSlot(IRHICommandList& Commands, std::size_t Slot) const
	{
		if (!IsValid() || CurrentVertexCount == 0u || SlotCount == 0u)
		{
			return false;
		}
		const std::size_t            Index = Slot % SlotCount;
		const FGpuSkinSlotState&     State = SlotStates[Index];
		if (State.CurrentBoneCount == 0u)
		{
			return false;
		}

		Commands.BindComputePipeline(Pipeline);
		Commands.BindStorageBuffer(KGpuSkinSourceVertexSlot, SourceVertexBuffer);
		Commands.BindStorageBuffer(KGpuSkinCurrentBoneSlot, CurrentBoneBuffers[Index]);
		Commands.BindStorageBuffer(KGpuSkinPreviousBoneSlot, PreviousBoneBuffers[Index]);
		Commands.BindStorageBuffer(KGpuSkinOutputVertexSlot, SkinnedVertexBuffer);
		// The descriptor is a push constant: no descriptor slot, no upload, one already-batched command.
		const FGpuSkinDispatchDesc Dispatch = GetDispatchDescForSlot(Index);
		Commands.PushComputeConstants(Pipeline, 0u, KGpuSkinPushConstantBytes, &Dispatch);

		// Write-after-write against this buffer's PREVIOUS use (the last frame's dispatch) inside the same
		// command stream. It is valid on a first use too: it orders the compute stage against nothing.
		Commands.BufferBarrier(SkinnedVertexBuffer, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::StorageReadWrite);
		Commands.Dispatch(GetDispatchGroupCount(), 1u, 1u);
		return true;
	}

	/// @brief Records the hand-off from the dispatch to whoever consumes the cache.
	///
	/// Call it AFTER `RecordDispatch` and before the consumer reads the buffer:
	///   - `ERHIBufferState::TransferSrc` for a `CopyBuffer` readback,
	///   - `ERHIBufferState::VertexInput` for a `DrawIndexed` through `FSkinnedMeshVertexFactory`.
	/// @return `false` when the context is invalid (nothing was recorded).
	[[nodiscard]] bool RecordOutputBarrier(IRHICommandList& Commands,
		ERHIBufferState NewState = ERHIBufferState::TransferSrc) const
	{
		if (!IsValid())
		{
			return false;
		}
		Commands.BufferBarrier(SkinnedVertexBuffer, ERHIBufferState::StorageReadWrite, NewState);
		return true;
	}

	// ── Draw side ────────────────────────────────────────────────────────────────────────────

	/// @brief The `FMeshGeometry` a `DrawIndexed` consumes: ONE interleaved `FGpuSkinnedVertex` stream.
	///
	/// It carries `Position` (loc 0), `PreviousPosition` (loc 9), `Normal` (loc 1) and `Tangent` (loc 3)
	/// at the offsets `offsetof` froze, so `FSkinnedMeshVertexFactory`
	/// (`ESkinnedMeshVertexSourceType::SkinnedCache`) binds it as-is: `Default` reads the deformed
	/// geometry, `PositionOnly` the 12 B depth subset, `Velocity` the current + previous position pair.
	[[nodiscard]] FMeshGeometry BuildSkinnedGeometry(std::uint32_t IndexCount,
		FRHIBufferHandle IndexBuffer, bool bIndex32 = true) const noexcept
	{
		FMeshGeometry Geometry{};
		if (!IsValid() || IndexCount == 0u || !IndexBuffer.IsValid() || CurrentVertexCount == 0u)
		{
			return Geometry;
		}

		Geometry.Streams[0].Buffer       = SkinnedVertexBuffer;
		Geometry.Streams[0].Offset       = 0u;
		Geometry.Streams[0].Stride       = KGpuSkinnedVertexStride;
		Geometry.Streams[0].bPerInstance = false;
		Geometry.StreamCount             = 1u;

		std::array<FVertexStreamElement, 4> Elements{};
		if (FSkinnedMeshVertexFactory::MakeSkinnedCacheElements(0u, Elements) != Elements.size())
		{
			return FMeshGeometry{};
		}
		for (std::size_t Index = 0; Index < Elements.size(); ++Index)
		{
			Geometry.Elements[Index] = Elements[Index];
		}
		Geometry.ElementCount = static_cast<std::uint32_t>(Elements.size());
		Geometry.IndexBuffer  = IndexBuffer;
		Geometry.IndexCount   = IndexCount;
		Geometry.VertexCount  = CurrentVertexCount;
		Geometry.bIndex32     = bIndex32;
		return Geometry;
	}

private:
	/// @brief The per-ring-slot dispatch state (one palette pair's live descriptor inputs).
	///
	/// Kept PER SLOT rather than as four scalars on the context: frame N's slot must keep reporting the
	/// frame numbers / bone count of the palette it holds even after frame N+1 uploaded a different pose
	/// into another slot (that is exactly the multi-frame-in-flight case the ring exists for).
	struct FGpuSkinSlotState
	{
		std::uint32_t CurrentBoneCount     = 0u;
		bool          bHasPreviousFrame    = false;
		std::uint32_t CurrentFrameNumber   = 0u;
		std::uint32_t PreviousFrameNumber  = KGpuSkinNoPreviousFrameNumber;
	};

	IRHI*                   RHI  = nullptr;
	FRHIComputePipelineHandle Pipeline{};
	FRHIBufferHandle        SourceVertexBuffer{};
	/// @brief The palette RING: `SlotCount` current + `SlotCount` previous `CpuToGpu` palettes.
	std::array<FRHIBufferHandle, KMaxGpuSkinningRingSlots> CurrentBoneBuffers{};
	std::array<FRHIBufferHandle, KMaxGpuSkinningRingSlots> PreviousBoneBuffers{};
	FRHIBufferHandle        SkinnedVertexBuffer{};
	std::uint32_t           MaxVertexCount = 0u;
	std::uint32_t           MaxBoneCount   = 0u;

	/// @brief The ring depth this context was created with (`0` before `Initialize`).
	std::size_t             SlotCount = 0u;

	/// @brief One entry per ring slot (`[0, SlotCount)`; the tail is unused and zeroed by `Release`).
	std::array<FGpuSkinSlotState, KMaxGpuSkinningRingSlots> SlotStates{};

	// The live dispatch state, as plain scalars: `FGpuSkinDispatchDesc` carries an `alignas(16)` ABI, and
	// keeping it as a MEMBER would pad this whole class (MSVC C4324). The per-slot descriptors above are
	// assembled on demand, so the value pushed to the shader can never disagree with the slot it is built
	// from. The vertex count is per CONTEXT (the source stream and the output cache are slotless: one
	// context is one mesh, and the output is consumed inside the same frame that wrote it).
	std::uint32_t           CurrentVertexCount   = 0u;
};

} // namespace Maho
