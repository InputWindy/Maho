/// @file
/// @brief The PRIVATE compute kernels of the L1 loop (Wave 3 / VX-04bc): `CullObjectsToClipmap` and
///        `CompositeObjects`, plus the 16-byte-aligned push-constant blocks that drive them.
///
/// Why these live in a PRIVATE header while `KVoxelSdfGlsl` / `KVoxelSdfTraceGlsl` are public:
///   - the two public snippets are BINDING-FREE helpers a consumer appends to its own shader;
///   - these two kernels own bindings (three storage buffers + one storage image), so exposing them
///     publicly would invite a second consumer to bind the same slots with a different layout -- exactly
///     the "three copies of the ABI" failure the gap report calls out.
///
/// The bindings follow the ONE engine-wide Set 0 convention (`RHI/IRHI.h`):
///   `StorageBuffer  0 .. 3`  -> `binding = KStorageBufferBindingBase + i == 12 .. 15`
///   `StorageImage   0 .. 3`  -> `binding = KStorageImageBindingBase + i == 16 .. 19`
/// and they are declared with `std430` / `push_constant` exactly like `StreamingCore`'s kernels, so the
/// same `FRHIComputePipelineDesc` field counts describe them.
///
/// 3D STORAGE-IMAGE SUPPORT (verified, not assumed): `VulkanResources.cpp:1254-1349` creates a
/// `VK_IMAGE_VIEW_TYPE_3D` view (per-level for a mip chain) for EVERY texture created with
/// `ERHITextureUsage::Storage`, and `VulkanCommandList.cpp:687-731` binds that view for slot `i`. So a
/// compute shader may declare `layout(set = 0, binding = 20, r8) uniform image3D` and write the clipmap
/// ring directly, with `TransitionTexture(..., ERHITextureState::StorageWrite)` before the dispatch and
/// `StorageWrite -> ShaderRead` after it. The ONE hardware caveat is `VK_FORMAT_R8_UNORM` as a storage
/// format: it needs `shaderStorageImageExtendedFormats`, so the module refuses to create this pipeline (and
/// degrades to the CPU-side clear-only ring, counted and warned) when
/// `IRHI::GetCapabilities().bExtendedStorageImageFormats` is false. R32_SFloat / R32_UInt are the mandatory
/// ones; R8_UNorm is NOT, which is why the gate exists rather than an assumption.
///
/// F2 (plan item G4): the two kernels are `FShaderProgramDesc` part tables now, assembled by the
/// renderer's ONE `AssembleShaderProgram`. The `.glsl` sources keep their `//@MAHO_UBO_BLOCK@` lines
/// (they are BYTE-FROZEN) but NOTHING in the production path searches for one any more: the marker is
/// consumed ONCE, at desc-construction time, and a declaration's position IS its part index. The pre-F2
/// `find` / `replace` splice survives only as the `DIAGNOSTIC-ONLY` `...Legacy()` oracles at the bottom
/// of this header, which `Samples/Sandbox/Private/B5_VoxelSdfTests.h` reconciles byte for byte.
#pragma once

#include <VoxelSDF/IVoxelSDF.h>

// `MAHO_CHECKF`: the block-marker splice below reports a `.glsl` that lost (or duplicated) one of its
// `//@MAHO_UBO_BLOCK@` markers through it. Core is header-only plus `MahoCore.dll`, which this plugin
// already links, so this adds no dependency.
#include <Core/Base/Fatal.h>

// `FShaderProgramDesc` / `AssembleShaderProgram` / `MakeMarkedProgramParts`: both kernels are DATA now
// -- ONE ordered part list that the renderer's single assembler walks (plan item F2). This header is
// Private and `VoxelSDF/CMakeLists.txt` already names `Render.Interfaces` in `PRIVATE_DEPS`, so the
// include adds no dependency and no new `.lib`.
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <type_traits>

namespace Maho::VoxelSdfDetail
{

// ── The build-time generated declarations: ONE `.block` per descriptor block of these two kernels ──
//
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake, called from this plugin's `CMakeLists.txt`)
// turns each `Private/Shaders/Blocks/<Name>.block` into `<Name>.generated.h` in the BUILD tree, and every
// header holds, from ONE std430 pass:
//
//   K<Prefix>BlockBytes        the block size (a `buffer` that ends in a runtime-sized array: its FIXED
//                              header; a `pushconstant`: exactly `VkPushConstantRange::size`)
//   K<Prefix>Binding / Set     the descriptor slot, when the `.block` spells it as a number
//   K<Prefix>Offset_<Field>    per-field byte offset
//   K<Prefix>Span_<Field>      per-field byte span
//   K<Prefix>BlockGlsl         the GLSL declaration, every member carrying `layout(offset = N)`
//
// The C++ offsets and the `layout(offset = N)` inside each `K<Prefix>BlockGlsl` are the same numbers from
// the same arithmetic, so the CPU and the GPU cannot disagree about a byte. There is NO hand-written copy
// of any of these blocks left: their field lists, orders and sizes live in the `.block` files only.
//
// There are SIX files for FIVE named blocks: `SdfCulledObjects` exists twice (RW for the cull kernel that
// compacts into it, `readonly` for the compose kernel that walks it) because GLSL's access qualifier is
// part of the declaration. The pair is pinned against itself where the slots are defined below.
//
// Why they are included HERE, and only here: this header is the single entry point for both kernels -- it
// consumes the constants (the slot arithmetic, the push-constant mirrors) and owns the two
// `FShaderProgramDesc`s that splice the GLSL (`KSdfCullProgramDesc` / `KSdfCompositeProgramDesc`), and
// `VoxelSDFModule.cpp` is its only includer.
//
// The generated headers deliberately `#include` nothing (they are expanded inside a namespace, so a
// standard header pulled in there would be a namespace-pollution bug); the `<cstdint>` above is what makes
// their `std::uint32_t` visible.
#include "SdfAssetWords.generated.h"
#include "SdfComposeObjects.generated.h"
#include "SdfCompositePush.generated.h"
#include "SdfCullPush.generated.h"
#include "SdfCulledObjects.generated.h"
#include "SdfCulledObjectsReadOnly.generated.h"

/// @brief Threads per `CullObjectsToClipmap` workgroup (one object per thread).
inline constexpr std::uint32_t KSdfCullThreads = 64u;

/// @brief Threads per axis of the 4x4x4 `CompositeObjects` workgroup (64 voxels per group).
inline constexpr std::uint32_t KSdfComposeGroupEdge = 4u;

/// @brief `vec4` rows per compose object record (`sizeof(FSdfComposeObjectGpu) / 16`).
inline constexpr std::uint32_t KSdfComposeObjectWords = 10u;

/// @brief Hard ceiling on the culled list a compose dispatch walks (`MAX_CULLED_DF_OBJECTS` is 511 in UE).
///
/// Ported from UE 5.6 `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldCompositeObjects.usf:129`
/// (`MAX_CULLED_DF_OBJECTS`), whose multi-pass loop exists because a cull CELL can hold more objects than
/// one `groupshared` list. Maho culls per CASCADE (one list per ring), so the budget is the service's own
/// `KVoxelSdfMaxInstances` (256) and one pass always suffices -- the constant documents the bound the
/// shader clips against, which is what keeps a corrupt count from walking off the buffer.
inline constexpr std::uint32_t KSdfMaxCulledObjects = KVoxelSdfMaxInstances;

/// @brief Set 0 storage-buffer slot of the compose-object array, DERIVED from the generated binding.
///
/// `Private/Shaders/Blocks/SdfComposeObjects.block` declares `binding 12` and `KStorageBufferBindingBase`
/// is `12` (`RHI/IRHI.h`: `UBO 0..3 | Sampler 4..11 | SSBO 12..19 | Image 20..23`), so the slot
/// `BindStorageBuffer` takes is `12 - 12 == 0`. That subtraction is the point of the generated
/// `K...Binding`: the shader's number and the CPU's slot are ONE number, so a `.block` edit cannot leave
/// the bind call pointing at the neighbour's descriptor.
inline constexpr std::uint32_t KSdfObjectBinding =
	KSdfComposeObjectsBinding - KStorageBufferBindingBase;
/// @brief Set 0 storage-buffer slot of the per-cascade culled list (`13` -> slot `1`).
inline constexpr std::uint32_t KSdfCulledBinding =
	KSdfCulledObjectsBinding - KStorageBufferBindingBase;
/// @brief Set 0 storage-buffer slot of the asset-block arena (`14` -> slot `2`).
inline constexpr std::uint32_t KSdfAssetBinding =
	KSdfAssetWordsBinding - KStorageBufferBindingBase;
/// @brief Set 0 storage-image slot of the cascade's 3D texture (`binding 20` -> slot `0`).
///
/// NOT generated: no `.glsl` of this plugin declares an IMAGE block (`layout(..., r8) uniform image3D` is
/// a sampled/storage image binding, not a parameter block), so there is no `.block` to derive it from.
inline constexpr std::uint32_t KSdfClipmapImageBinding = 0u;

// The three buffers live in ONE Set 0 storage-buffer group and must stay there: outside it no pipeline
// layout can bind them, and the group's frozen size (`KMaxStorageBufferBindings == 8`) is what the
// descriptor-set construction sizes itself from.
static_assert(KSdfObjectBinding < KMaxStorageBufferBindings
		&& KSdfCulledBinding < KMaxStorageBufferBindings
		&& KSdfAssetBinding < KMaxStorageBufferBindings,
	"every VoxelSDF storage buffer must fall inside the Set 0 storage-buffer group "
	"(KStorageBufferBindingBase .. KStorageBufferBindingBase + KMaxStorageBufferBindings - 1)");

// The RW / read-only pair of the culled list is ONE buffer seen by two kernels: the access qualifier is
// the only thing that may differ, so the two generated halves are pinned against each other here.
static_assert(KSdfCulledObjectsSet == KSdfCulledObjectsRoSet,
	"the RW and read-only culled-list declarations must live in the same descriptor set: they are the "
	"SAME buffer bound once per pipeline");
static_assert(KSdfCulledObjectsBinding == KSdfCulledObjectsRoBinding,
	"the two culled-list declarations must name the same binding, or the compose kernel would walk a "
	"different descriptor than the cull kernel compacted into");
static_assert(KSdfCulledObjectsBlockBytes == KSdfCulledObjectsRoBlockBytes,
	"the RW and read-only culled-list declarations must describe the same fixed header (the count word): "
	"the cull kernel writes exactly the bytes the compose kernel reads");
static_assert(KSdfCulledObjectsOffset_CulledIndices == KSdfCulledObjectsBlockBytes,
	"the indices must start immediately AFTER the count word: `KSdfCulledObjectsBlockBytes` is the header "
	"the CPU clears before the dispatch, so a gap would be a word the shader assumes is cleared and is not");
static_assert(KSdfComposeObjectsOffset_ObjectWords == 0u,
	"the runtime-sized array IS the compose-object buffer: its first element must start at byte 0, which "
	"is what `uObjectWords[ObjectIndex * SDF_OBJECT_WORDS]` and the CPU's record-strided upload assume");
static_assert(KSdfAssetWordsOffset_AssetWords == 0u,
	"the runtime-sized array IS the asset arena: an arena WORD offset must index `uAssetWords` directly");

/// @brief `CullObjectsToClipmap` push constants (`16 B`-aligned, `48 B`).
///
/// Every position is TRANSLATED-world (camera-relative), which is what lets the cull test run at 200 km
/// without a precision cliff: the ring centre and the object centres are both small numbers there.
struct alignas(16) FSdfCullPushConstants
{
	/// @brief Ring centre in translated world (`xyz`) + the influence radius (`w`).
	float RingCenterRadius[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief Ring half extent in translated world (`xyz`); `w` is unused (kept for alignment).
	float RingExtent[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = object count, `y` = list capacity, `z` = cascade index, `w` = unused.
	std::uint32_t Counts[4] = { 0u, 0u, 0u, 0u };
};

static_assert(std::is_trivially_copyable_v<FSdfCullPushConstants>);
static_assert(sizeof(FSdfCullPushConstants) == KSdfCullPushBlockBytes,
	"FSdfCullPushConstants must be EXACTLY the generated push-constant range: "
	"Private/Shaders/Blocks/SdfCullPush.block is the single source of truth for its field list, order and "
	"byte size (48 B = three vec4 rows), and `KSdfCullPushBlockBytes` is what the pipeline declares");
static_assert(offsetof(FSdfCullPushConstants, RingCenterRadius) == KSdfCullPushOffset_RingCenterRadius,
	"RingCenterRadius: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FSdfCullPushConstants, RingExtent) == KSdfCullPushOffset_RingExtent,
	"RingExtent: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FSdfCullPushConstants, Counts) == KSdfCullPushOffset_Counts,
	"Counts: the C++ offsetof must equal the generated std430 offset");

/// @brief `CompositeObjects` push constants (`16 B`-aligned, `80 B`).
struct alignas(16) FSdfCompositePushConstants
{
	/// @brief Ring centre in translated world (`xyz`) + the ring's voxel size (`w`).
	float RingCenterVoxelSize[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief Ring wrap anchor in translated world (`xyz`) + the `R8` decode range (`w`).
	float WrapAnchorMaxDistance[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief Wrapped box begin texel (`xyz`) + the cascade's influence radius (`w`).
	float BoxBeginInfluence[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief Box texel count (`xyz`) + the ring resolution (`w`).
	std::uint32_t BoxCountResolution[4] = { 0u, 0u, 0u, 0u };
	/// @brief `x` = culled object count, `y`/`z`/`w` reserved (zero, so the block is deterministic).
	std::uint32_t Culled[4] = { 0u, 0u, 0u, 0u };
};

static_assert(std::is_trivially_copyable_v<FSdfCompositePushConstants>);
static_assert(sizeof(FSdfCompositePushConstants) == KSdfCompositePushBlockBytes,
	"FSdfCompositePushConstants must be EXACTLY the generated push-constant range: "
	"Private/Shaders/Blocks/SdfCompositePush.block is the single source of truth for its field list, order "
	"and byte size (80 B = five vec4 rows), and `KSdfCompositePushBlockBytes` is what the pipeline declares");
static_assert(offsetof(FSdfCompositePushConstants, RingCenterVoxelSize)
		== KSdfCompositePushOffset_RingCenterVoxelSize,
	"RingCenterVoxelSize: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FSdfCompositePushConstants, WrapAnchorMaxDistance)
		== KSdfCompositePushOffset_WrapAnchorMaxDistance,
	"WrapAnchorMaxDistance: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FSdfCompositePushConstants, BoxBeginInfluence)
		== KSdfCompositePushOffset_BoxBeginInfluence,
	"BoxBeginInfluence: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FSdfCompositePushConstants, BoxCountResolution)
		== KSdfCompositePushOffset_BoxCountResolution,
	"BoxCountResolution: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FSdfCompositePushConstants, Culled) == KSdfCompositePushOffset_Culled,
	"Culled: the C++ offsetof must equal the generated std430 offset");
static_assert(sizeof(FSdfCompositePushConstants) <= 128,
	"the Vulkan 1.3 core floor is 128 B of push constants; this block must fit it with no extension");
static_assert(sizeof(FSdfComposeObjectGpu) == KSdfComposeObjectWords * 16u,
	"the GLSL kernel indexes `uObjectWords[ObjectIndex * 10 + Row]`, so the record MUST be 10 vec4 rows");

// ── The culled list's fixed header, as the CPU clears it ────────────────────────────────────────
//
// `[count | indices...]` is `SdfCulledObjects.block`'s layout; `KSdfCulledObjectsBlockBytes` (generated)
// is therefore both the size of this mirror and the number of bytes the cull dispatch clears before the
// kernel bumps the counter -- one number for the GPU's header and the CPU's fill, instead of a
// `sizeof(std::uint32_t)` that a second header word would silently leave behind.
struct alignas(4) FSdfCulledListHeader
{
	std::uint32_t Count = 0u; ///< the number of compacted indices that follow
};

static_assert(std::is_trivially_copyable_v<FSdfCulledListHeader>);
static_assert(sizeof(FSdfCulledListHeader) == KSdfCulledObjectsBlockBytes,
	"FSdfCulledListHeader must be EXACTLY the generated fixed header of `SdfCulledObjects.block`");
static_assert(offsetof(FSdfCulledListHeader, Count) == KSdfCulledObjectsOffset_CulledCount,
	"Count: the C++ offsetof must equal the generated std430 offset of `CulledCount`");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The cull kernel
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `VoxelSDF.CullObjectsToClipmap`: one thread per object, AABB-vs-ring test, atomic compaction.
///
/// Ported from UE 5.6 `Engine/Shaders/Private/DistanceField/GlobalDistanceField.usf:104-149`
/// (`CullObjectsToClipmapCS`), which walks its object grid and writes a compacted per-cell list plus the
/// "is anything streaming?" flag. Maho culls against ONE cascade ring at a time (the caller records one
/// dispatch per cascade) and compacts into a single `[count | indices...]` buffer, which is the same
/// information a compose dispatch needs and one fewer indirection than a per-cell header array.
///
/// The test is a padded AABB overlap: an object whose box is farther from the ring box than
/// `InfluenceRadius` cannot contribute a single texel (a compose value is clamped to `+/-MaxDistance` and
/// the influence radius is the largest distance it can hold), so dropping it here is exact, not heuristic.
#include "Shaders/KSdfCullObjectsGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The compose kernel
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `VoxelSDF.CompositeObjects`: writes one WRAPPED texel box of one cascade from the object list.
///
/// This is the `GlobalDistanceFieldCompositeObjects.usf:46-180` port with the parts that do not apply to a
/// Maho ring removed (page atlas indirection, cull-grid tile list, coverage atlas), and with the ONE part
/// that decides the whole performance envelope kept: `CompositeMeshSDF`'s per-voxel `MaxEarlyOutDistance`
/// (`:46-59`, VX-R12)
/// ```
/// MaxQueryDistance = min(InfluenceRadius, max(MinDistanceSoFar, ClipmapVoxelExtent * ONE_SIDED_BAND_SIZE))
/// ```
/// which turns "every object does a full block lookup for every voxel" into "every object does an AABB
/// test, and only a box-near object pays for its block".
///
/// The write is an ASSIGNMENT, not a `min` into the existing contents: a torus texel that just entered the
/// ring used to hold a DIFFERENT world position's distance (see `FVoxelClipmapAdvance::UpdateBoxes`), so
/// accumulating would bake the old alias into the new slice. The composed value is the `min` over objects,
/// which is the union operator UE's `MinDistance` accumulation implements.
#include "Shaders/KSdfCompositeObjectsGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The ONE assembly of the generated declarations (two storage blocks + a push range in the cull kernel;
// three storage blocks + a push range in the compose kernel, which also reads the asset arena), as TWO
// `FShaderProgramDesc` part tables -- one `Preamble`, then `[slice][declaration]` per marker, then tail.
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The ONE `#version` line both kernels are compiled from.
///
/// It is the `Preamble` part of BOTH descs below and appears NOWHERE else: `#version` is legal only as
/// the FIRST token of a stage, so a body that carried one would be refused by `CheckShaderProgramDesc`
/// as `MultipleVersionDirectives` instead of reaching `glslang` as a second directive.
///
/// CONSUMER CONTRACT: the bytes `BuildSdfCullKernelSource()` / `BuildSdfCompositeKernelSource()` return
/// are a COMPLETE stage -- prologue included. `VoxelSDFModule.cpp` used to prepend `"#version 450\n"` to
/// the returned body; after this migration it must hand the returned bytes to
/// `CompileGlslStageToSpirv` VERBATIM, because a second directive is exactly the defect F2 exists to
/// kill (and `#version 450\n#version 450\n` is rejected by `glslang`).
inline constexpr std::string_view KSdfVersionLine = "#version 450\n";

/// @brief The line a `.glsl` leaves where it used to declare one block by hand.
///
/// ALIASED to `Maho::KShaderBlockMarker`, never re-spelled: two literals would let a `.glsl` be migrated
/// by one name and searched for by the other. Nothing in the production path searches it any more --
/// `MakeMarkedProgramParts` consumes it ONCE, at desc-construction time, and the surviving
/// `DIAGNOSTIC-ONLY` oracle at the bottom of this header is its only remaining reader.
inline constexpr std::string_view KSdfBlockMarker = Maho::KShaderBlockMarker;

/// @brief The three generated declarations of `VoxelSDF.CullObjectsToClipmap`, IN MARKER ORDER.
///
/// `BlockPart(Glsl)` leaves the binding token EMPTY on purpose: an SSBO's slot is a literal `binding`
/// inside its own `.block` and a push constant is not descriptor-backed at all, so the assembler emits
/// the declaration text and NO `#undef` / `#define GD_UBO_BINDING` pair -- byte for byte what the pre-F2
/// splice emitted, and what `Samples/Sandbox/Private/B5_VoxelSdfTests.h` re-checks at run time.
inline constexpr std::array<FShaderProgramPart, 3u> KSdfCullProgramBlockParts = { {
	BlockPart(KSdfComposeObjectsBlockGlsl),
	BlockPart(KSdfCulledObjectsBlockGlsl),
	BlockPart(KSdfCullPushBlockGlsl),
} };

/// @brief The four generated declarations of `VoxelSDF.CompositeObjects`, IN MARKER ORDER.
///
/// The READ-ONLY culled list is the variant this kernel must see (it only walks the list), and the asset
/// arena sits between it and the push range, exactly as `KSdfCompositeObjectsGlsl.glsl` declares them.
inline constexpr std::array<FShaderProgramPart, 4u> KSdfCompositeProgramBlockParts = { {
	BlockPart(KSdfComposeObjectsBlockGlsl),
	BlockPart(KSdfCulledObjectsRoBlockGlsl),
	BlockPart(KSdfAssetWordsBlockGlsl),
	BlockPart(KSdfCompositePushBlockGlsl),
} };

// A `.glsl` whose declaration was deleted without leaving a marker (or whose marker was duplicated) fails
// the build of every consumer, not the first frame that needs the pipeline: the marker count is a
// COMPILE-TIME property of the embedded literal, pinned against the part table it is spliced from.
static_assert(Maho::CountShaderBlockMarkers(KSdfCullObjectsGlsl) == 3u,
	"`KSdfCullObjectsGlsl` declares EXACTLY three generated blocks (compose objects, culled list, push "
	"range), so it must carry EXACTLY three '//@MAHO_UBO_BLOCK@' markers");
static_assert(Maho::CountShaderBlockMarkers(KSdfCompositeObjectsGlsl) == 4u,
	"`KSdfCompositeObjectsGlsl` declares EXACTLY four generated blocks (compose objects, culled list, "
	"asset arena, push range), so it must carry EXACTLY four '//@MAHO_UBO_BLOCK@' markers");
static_assert(Maho::CountShaderBlockMarkers(KSdfCullObjectsGlsl) == KSdfCullProgramBlockParts.size(),
	"one marker per generated declaration: the marker count and `KSdfCullProgramBlockParts` must agree, "
	"or a declaration would be spliced at an ambiguous position");
static_assert(Maho::CountShaderBlockMarkers(KSdfCompositeObjectsGlsl)
		== KSdfCompositeProgramBlockParts.size(),
	"one marker per generated declaration: the marker count and `KSdfCompositeProgramBlockParts` must "
	"agree");

/// @brief The parts of `VoxelSDF.CullObjectsToClipmap` (8), in BYTE order:
///        `[Preamble][head][BLOCK 0][mid][BLOCK 1][mid][BLOCK 2][tail]`.
inline constexpr auto KSdfCullProgramParts = JoinProgramParts(MakePreambleParts(KSdfVersionLine),
	MakeMarkedProgramParts(KSdfCullObjectsGlsl, KSdfCullProgramBlockParts));

/// @brief THE description of `VoxelSDF.CullObjectsToClipmap` (one thread per object, AABB-vs-ring test,
///        atomic compaction into the RW culled list).
inline constexpr FShaderProgramDesc KSdfCullProgramDesc = {
	"VoxelSDF.CullObjectsToClipmap",
	EShaderStageType::Compute,
	KSdfCullProgramParts,
};

/// @brief The parts of `VoxelSDF.CompositeObjects` (10), in BYTE order:
///        `[Preamble][head][BLOCK 0][mid][BLOCK 1][mid][BLOCK 2][mid][BLOCK 3][tail]`.
inline constexpr auto KSdfCompositeProgramParts = JoinProgramParts(MakePreambleParts(KSdfVersionLine),
	MakeMarkedProgramParts(KSdfCompositeObjectsGlsl, KSdfCompositeProgramBlockParts));

/// @brief THE description of `VoxelSDF.CompositeObjects` (one WRAPPED texel box of one cascade, written
///        into the clipmap ring's `image3D`).
inline constexpr FShaderProgramDesc KSdfCompositeProgramDesc = {
	"VoxelSDF.CompositeObjects",
	EShaderStageType::Compute,
	KSdfCompositeProgramParts,
};

// The assembly contract, proven at BUILD time: ONE `Preamble` carrying the ONE `#version` (first), every
// declaration at its part position, no text twice. A desc that would emit a second directive, splice a
// declaration twice or drop one cannot compile.
static_assert(CheckShaderProgramDesc(KSdfCullProgramDesc).IsLegal(),
	"`VoxelSDF.CullObjectsToClipmap` must satisfy the assembly contract at BUILD time");
static_assert(CheckShaderProgramDesc(KSdfCompositeProgramDesc).IsLegal(),
	"`VoxelSDF.CompositeObjects` must satisfy the assembly contract at BUILD time");

// The two tables ARE the shape of the two programs, so their sizes are pinned to the marker counts: the
// prologue, then one `[slice][block]` pair per declaration, then the tail.
static_assert(KSdfCullProgramParts.size() == 2u * KSdfCullProgramBlockParts.size() + 2u,
	"the cull program is [Preamble] + 2 * 3 block slices + [tail] == 8 parts");
static_assert(KSdfCompositeProgramParts.size() == 2u * KSdfCompositeProgramBlockParts.size() + 2u,
	"the compose program is [Preamble] + 2 * 4 block slices + [tail] == 10 parts");
static_assert(KSdfCullProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KSdfCullProgramParts[0].Text == KSdfVersionLine
		&& KSdfCompositeProgramParts[0].Type == EShaderProgramPartType::Preamble
		&& KSdfCompositeProgramParts[0].Text == KSdfVersionLine,
	"part 0 of BOTH kernels is the Preamble and it carries exactly '#version 450\\n' -- the ONE prologue");

// Each declaration sits at its marker position (indexes 2 / 4 / 6 of the cull table, 2 / 4 / 6 / 8 of the
// compose one) and its text IS the generated literal: a projection of it, never a second copy.
static_assert(KSdfCullProgramParts[2].Type == EShaderProgramPartType::BlockDeclaration
		&& KSdfCullProgramParts[2].Text == std::string_view(KSdfComposeObjectsBlockGlsl)
		&& KSdfCullProgramParts[4].Type == EShaderProgramPartType::BlockDeclaration
		&& KSdfCullProgramParts[4].Text == std::string_view(KSdfCulledObjectsBlockGlsl)
		&& KSdfCullProgramParts[6].Type == EShaderProgramPartType::BlockDeclaration
		&& KSdfCullProgramParts[6].Text == std::string_view(KSdfCullPushBlockGlsl),
	"the cull kernel's three declarations are parts 2 / 4 / 6 and carry the generated texts VERBATIM");
static_assert(KSdfCompositeProgramParts[2].Type == EShaderProgramPartType::BlockDeclaration
		&& KSdfCompositeProgramParts[2].Text == std::string_view(KSdfComposeObjectsBlockGlsl)
		&& KSdfCompositeProgramParts[4].Type == EShaderProgramPartType::BlockDeclaration
		&& KSdfCompositeProgramParts[4].Text == std::string_view(KSdfCulledObjectsRoBlockGlsl)
		&& KSdfCompositeProgramParts[6].Type == EShaderProgramPartType::BlockDeclaration
		&& KSdfCompositeProgramParts[6].Text == std::string_view(KSdfAssetWordsBlockGlsl)
		&& KSdfCompositeProgramParts[8].Type == EShaderProgramPartType::BlockDeclaration
		&& KSdfCompositeProgramParts[8].Text == std::string_view(KSdfCompositePushBlockGlsl),
	"the compose kernel's four declarations are parts 2 / 4 / 6 / 8 and carry the generated texts "
	"VERBATIM (the READ-ONLY culled list -- this kernel only walks it)");
static_assert(KSdfCullProgramBlockParts[1].Text == std::string_view(KSdfCulledObjectsBlockGlsl)
		&& KSdfCompositeProgramBlockParts[1].Text == std::string_view(KSdfCulledObjectsRoBlockGlsl),
	"the cull kernel declares the RW culled list and the compose kernel the read-only one: the SAME "
	"buffer, two access qualifiers, and each desc names the half its own kernel needs");

// ── The production entry points: ONE call each, no text search ───────────────────────────────────────

/// @brief The assembled `VoxelSDF.CullObjectsToClipmap` stage: `#version` first, then the embedded
///        `.glsl` with its three generated declarations at their part positions.
///
/// Order: the compose-object array (binding 12), the READ/WRITE culled list (13), the cull push range
/// (48 B). The RW variant is the one this kernel must see -- it appends with `atomicAdd`.
[[nodiscard]] inline std::string BuildSdfCullKernelSource()
{
	return AssembleShaderProgram(KSdfCullProgramDesc);
}

/// @brief The assembled `VoxelSDF.CompositeObjects` stage: `#version` first, then the embedded `.glsl`
///        with its four generated declarations at their part positions.
///
/// Order: the compose-object array (12), the READ-ONLY culled list (13), the asset arena (14), the
/// compose push range (80 B). The read-only variant is the one this kernel must see -- it only walks the
/// list.
[[nodiscard]] inline std::string BuildSdfCompositeKernelSource()
{
	return AssembleShaderProgram(KSdfCompositeProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// DIAGNOSTIC-ONLY -- the PRE-F2 splice, retained as the reconciliation oracle
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// NOTHING IN PRODUCTION MAY CALL ANYTHING BELOW THIS LINE. It is the OLD `find` / `replace` splice, kept
// BYTE FOR BYTE -- same `Assembled` copy, same `Assembled.find(KSdfBlockMarker)`, same in-place
// `replace`, same two `MAHO_CHECKF`s -- so that `Samples/Sandbox/Private/B5_VoxelSdfTests.h` can prove
// the migrated descs assemble the bytes the plugin compiled before F2. When the F2 `DIAGNOSTIC-ONLY`
// oracles are removed (plan M1) this whole block goes with them.

/// @brief **DIAGNOSTIC-ONLY** -- replaces `Source`'s `//@MAHO_UBO_BLOCK@` markers, IN ORDER, with the
///        given declarations (the pre-F2 implementation, unchanged).
///
/// A marker carries no name -- the POSITION is the whole identity of a block declaration (the object array
/// must precede `uObjectWords[..]`, the push block must precede `uPush`, the culled list must precede
/// `uCulledCount`). Each kernel declares three or four of them, so the splice is ordered and the caller
/// passes the blocks in DECLARATION order.
///
/// @param Source       the embedded `.glsl` bytes of one kernel (every marker intact).
/// @param Declarations the generated `K<Prefix>BlockGlsl` texts, in the order the `.glsl` declares them.
/// @return the spliced source WITHOUT a prologue -- the caller (the module) prepended `#version 450`.
[[nodiscard]] inline std::string SpliceBlockDeclarationsLegacy(std::string_view Source,
	std::initializer_list<std::string_view> Declarations)
{
	std::string Assembled{ Source };
	for (const std::string_view Declaration : Declarations)
	{
		const std::size_t At = Assembled.find(KSdfBlockMarker);
		MAHO_CHECKF(At != std::string::npos,
			"a VoxelSDF kernel must carry one '//@MAHO_UBO_BLOCK@' marker per generated block: a missing "
			"marker means the .glsl lost the position of a declaration");
		if (At == std::string::npos)
		{
			// Unreachable: the `static_assert`s above prove the counts, and `MAHO_CHECKF` terminates in a
			// checked build. Returning the partly spliced source keeps this a total function in a shipping
			// build -- the shader then fails to compile, loudly, instead of a half-built string.
			return Assembled;
		}
		Assembled.replace(At, KSdfBlockMarker.size(), Declaration);
	}
	MAHO_CHECKF(Assembled.find(KSdfBlockMarker) == std::string::npos,
		"a VoxelSDF kernel carries MORE '//@MAHO_UBO_BLOCK@' markers than it has generated blocks: the "
		"extra one would reach glslang as a comment where a declaration is required");
	return Assembled;
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `BuildSdfCullKernelSource()`: the pre-F2 assembly of the
///        cull kernel, WITHOUT a prologue (the module used to prepend `"#version 450\n"` itself).
///
/// Its texts are the SAME three literals the desc's block parts carry, so the two halves cannot drift:
/// the desc says WHERE they go, this says what the old bytes were.
[[nodiscard]] inline std::string BuildSdfCullKernelSourceLegacy()
{
	return SpliceBlockDeclarationsLegacy(KSdfCullObjectsGlsl,
		{ KSdfComposeObjectsBlockGlsl, KSdfCulledObjectsBlockGlsl, KSdfCullPushBlockGlsl });
}

/// @brief **DIAGNOSTIC-ONLY** -- the oracle of `BuildSdfCompositeKernelSource()`: the pre-F2 assembly of
///        the compose kernel, WITHOUT a prologue.
[[nodiscard]] inline std::string BuildSdfCompositeKernelSourceLegacy()
{
	return SpliceBlockDeclarationsLegacy(KSdfCompositeObjectsGlsl,
		{ KSdfComposeObjectsBlockGlsl, KSdfCulledObjectsRoBlockGlsl, KSdfAssetWordsBlockGlsl,
			KSdfCompositePushBlockGlsl });
}

} // namespace Maho::VoxelSdfDetail
