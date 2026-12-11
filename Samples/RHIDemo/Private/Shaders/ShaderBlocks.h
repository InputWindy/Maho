/// @file
/// @brief The ONE splice of every generated GPU parameter block into the `.glsl` kernels of
///        `MahoRHIDemo`, plus the compile-time proof that each block is still the size it was.
///
/// WHAT THIS HEADER OWNS
///   Forty-three `.block` files under `Private/Shaders/Blocks/` are the single source of every GPU
///   parameter block this sample declares:
///
///     Push constants (15 files)                 Uniform blocks (7 files)
///     ----------------------------------------  ----------------------------------------------
///     RHIDemoBakePush (3 kernels)               RHIDemoProbeView               (624 B)
///     RHIDemoBindlessPushConstants              RHIDemoSurfaceCacheProbeBlock   (272 B)
///     RHIDemoCloudProbePush                     RHIDemoSurfaceCacheSkyBlock     (144 B)
///     RHIDemoFoliageProbePush                   RHIDemoVoxelSdfClipView        (1 056 B)
///     RHIDemoMahoProbeConstants                 RHIDemoVoxelSdfView             (592 B)
///     RHIDemoProbePush                          RHIDemoSpatialBvhRayView      (32 784 B)
///     RHIDemoPush (2 kernels)                   RHIDemoWave2ParityBlock         (128 B)
///     RHIDemoComputePushConstants
///     RHIDemoStorageFormatPushConstants         Storage buffers (21 files)
///     RHIDemoSeabedPush                         ------------------------  ----------------------
///     RHIDemoSpatialBvhRayPush                  RHIDemoAtmosphereProbeIn   RHIDemoAtmosphereProbeOut
///     RHIDemoTerrainProbePush                   RHIDemoCloudProbe         RHIDemoComputeInputValues
///     RHIDemoVtProbePush                        RHIDemoComputeOutputValues RHIDemoCubeOut
///     RHIDemoVoxelSdfPush                       RHIDemoFoliageArgs         RHIDemoFoliageProbe
///     RHIDemoWave3VoxelPush                     RHIDemoIndirectDispatchOutput
///                                               RHIDemoMaterialProbe       RHIDemoPalette
///                                               RHIDemoProbeOut            RHIDemoSpatialBvhRayOut
///                                               RHIDemoStep0Out            RHIDemoSurfaceCacheProbeOut
///                                               RHIDemoSurfaceCacheSkyOut  RHIDemoVolumeOut
///                                               RHIDemoVoxelSdfClipOut     RHIDemoVoxelSdfOut
///                                               RHIDemoWave2ParityOut      RHIDemoWave3VoxelOut
///
///   `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) turns each one into a generated header in
///   `<build>/Samples/RHIDemo/GeneratedUboLayout/`, holding `K<Prefix>BlockBytes`, the per-field
///   `Offset_` / `Span_` constants and `K<Prefix>BlockGlsl` -- the GLSL declaration itself. The
///   headers are included HERE, inside `Maho::RHIDemoDetail`, exactly like the `Shaders/*.glsl.h`
///   snippets are included inside Main.cpp's anonymous namespace: a generated header carries no
///   `#include` of its own, so the includer owns `<cstdint>` and the namespace.
///
/// WHY THE MARKER IS SPLICED IN FILE ORDER
///   Each kernel keeps one `//@MAHO_UBO_BLOCK@` line for every declaration it used to spell by hand,
///   at exactly the position that declaration occupied. A block declaration's POSITION is
///   load-bearing (a `Struct` a block stores must already be defined; the body reads the instance by
///   name), so a declaration may not simply be appended "somewhere convenient" -- the marker fixes
///   where it goes, and the Nth marker of a kernel receives the Nth entry of that kernel's list.
///   Two mechanisms make a wrong order a BUILD error instead of a silent miscompile:
///     * `static_assert(CountBlockMarkers(<kernel>) == <that kernel's list>.size())` in Main.cpp --
///       a `.glsl` that lost a marker (or gained one) fails the build of every TU, not the first
///       frame that records the pass;
///     * the kernel bodies name the block INSTANCES (`uPush`, `uView`, `uBlock`, `OutputBuffer`,
///       `uMeshCards`, ...), so a swapped entry assembles into GLSL that references a member no
///       block declares -- which `glslang` rejects on the first runtime compile.
///
/// WHY THE SAME `.block` APPEARS IN SEVERAL LISTS
///   `RHIDemoBakePush` is declared by THREE kernels under the SAME GLSL block name (`BakePush`, all
///   three written against `uPush.*`), and `RHIDemoPush` by TWO (`Push as pc`). Writing them once is
///   the point: the same six / one members used to be spelled three / two times by hand, and the
///   `48u` / `4u` push ranges in the pipeline descriptions were a third copy of the same fact.
///
/// THE F2 ASSEMBLY PATH (section 2, below)
///   `SpliceBlocks` no longer performs the splice itself. It converts `(source, generated blocks)` into
///   typed `FShaderProgramPart`s with the SHARED primitive (`Maho::AppendMarkedProgramParts`) and hands
///   them to the renderer's ONE assembler (`AssembleShaderProgram` for a COMPLETE stage,
///   `AssembleShaderFragment` for a fragment) -- so the position of every declaration is a list INDEX,
///   never a `Source.find`. The part order below IS the byte order of the pre-F2 splice:
///
///     [slice0][Block0]["\n"][slice1][Block1]["\n"] ... [tail]
///
///   and the ONE `'\n'` the old loop pushed after every block is a `SourceText` part (`KNewlineBank`),
///   so the bytes do not move by even one character. The pre-F2 loop survives VERBATIM as
///   `SpliceBlocksLegacy`, marked DIAGNOSTIC-ONLY, because it is the oracle a byte reconciliation
///   compares against.
///
/// WHY THE TWO `PushConstants` BLOCKS ARE TWO FILES
///   `KComputeShaderGlsl` (`float Scale; float Offset;`) and `KStorageFormatShaderGlsl`
///   (`uint Width; uint Height;`) declare blocks with the SAME GLSL name over DIFFERENT member sets
///   and different C++ prefixes (`ComputeParams` / `StorageFormatParams`). The GLSL block names are
///   deliberately NOT renamed: the `.glsl` text a kernel is authored against is frozen. Same name,
///   different shape -- the one case where "one block, one file" cannot apply, so the file names and
///   the C++ prefixes carry the distinction instead.
#pragma once

// `MAHO_CHECKF`: a kernel whose marker count does not match its splice list is a CONTRACT violation,
// and it must be reported where the source is assembled rather than as a `glslang` syntax error later.
#include <Core/Base/Fatal.h>

// The renderer's ONE program-assembly contract (plan item F2): the part types, the shared construction
// primitives (`KShaderBlockMarker` / `CountShaderBlockMarkers` / `AppendMarkedProgramParts`) and the two
// entry points whose append loop decides the bytes. Header-only and third-party free, so this sample
// names it through `Render.Interfaces` and still links no `.lib`.
#include <Render/ShaderProgramDesc.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::RHIDemoDetail
{

// The forty-three generated parameter blocks (see the file header for the mapping). Included INSIDE
// this namespace so the generated `K<Prefix>...` constants have ONE owner and cannot collide with a
// plugin's identically named block of another target (`FoliageArgs` exists in the Foliage plugin
// too -- a different `.block`, a different header, a different prefix).
#include "RHIDemoAtmosphereProbeIn.generated.h"
#include "RHIDemoAtmosphereProbeOut.generated.h"
#include "RHIDemoBakePush.generated.h"
#include "RHIDemoBindlessPushConstants.generated.h"
#include "RHIDemoCloudProbe.generated.h"
#include "RHIDemoCloudProbePush.generated.h"
#include "RHIDemoComputeInputValues.generated.h"
#include "RHIDemoComputeOutputValues.generated.h"
#include "RHIDemoComputePushConstants.generated.h"
#include "RHIDemoCubeOut.generated.h"
#include "RHIDemoFoliageArgs.generated.h"
#include "RHIDemoFoliageProbe.generated.h"
#include "RHIDemoFoliageProbePush.generated.h"
#include "RHIDemoIndirectDispatchOutput.generated.h"
#include "RHIDemoMahoProbeConstants.generated.h"
#include "RHIDemoMaterialProbe.generated.h"
#include "RHIDemoPalette.generated.h"
#include "RHIDemoProbeOut.generated.h"
#include "RHIDemoProbePush.generated.h"
#include "RHIDemoProbeView.generated.h"
#include "RHIDemoPush.generated.h"
#include "RHIDemoSeabedPush.generated.h"
#include "RHIDemoSpatialBvhRayOut.generated.h"
#include "RHIDemoSpatialBvhRayPush.generated.h"
#include "RHIDemoSpatialBvhRayView.generated.h"
#include "RHIDemoStep0Out.generated.h"
#include "RHIDemoStorageFormatPushConstants.generated.h"
#include "RHIDemoSurfaceCacheProbeBlock.generated.h"
#include "RHIDemoSurfaceCacheProbeOut.generated.h"
#include "RHIDemoSurfaceCacheSkyBlock.generated.h"
#include "RHIDemoSurfaceCacheSkyOut.generated.h"
#include "RHIDemoTerrainProbePush.generated.h"
#include "RHIDemoVolumeOut.generated.h"
#include "RHIDemoVoxelSdfClipOut.generated.h"
#include "RHIDemoVoxelSdfClipView.generated.h"
#include "RHIDemoVoxelSdfOut.generated.h"
#include "RHIDemoVoxelSdfPush.generated.h"
#include "RHIDemoVoxelSdfView.generated.h"
#include "RHIDemoVtProbePush.generated.h"
#include "RHIDemoWave2ParityBlock.generated.h"
#include "RHIDemoWave2ParityOut.generated.h"
#include "RHIDemoWave3VoxelOut.generated.h"
#include "RHIDemoWave3VoxelPush.generated.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The frozen byte counts: every block is exactly the size the pipelines and buffers were built for
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The numbers on the right are the sizes the DEMO WAS ALREADY BUILT AGAINST (the `48u`, `36u`, `272`,
// `10 240` and friends that used to be hand-written in Main.cpp or in a comment). Pinning them here
// means a `.block` edit that grows a block fails THIS build, in every translation unit, instead of
// silently shifting a field out from under a `PushComputeConstants` call or a `memcpy`.
//
// A `0` block is ONE runtime-sized array and nothing else: no fixed header, so the array starts at
// byte 0 and the buffer the CPU allocates is the array itself.

static_assert(KBakePushBlockBytes == 48u,
	"the RVT bake push range is 48 B: vec4 (0) + ivec2 (16) + four ints (24..36), padded to the vec4's "
	"16-byte alignment -- the number the three `BakeDesc.PushConstantBytes` sites declare");
static_assert(KBakePushOffset_uDstOrigin == 16u && KBakePushOffset_uTileSize == 24u
		&& KBakePushOffset_uPageY == 36u,
	"the bake push block is consumed as a flat C++ array: `uColor` at 0, `uDstOrigin` at 16, then the "
	"four ints 4 bytes apart ending at 36");

static_assert(KBindlessPushBlockBytes == 8u,
	"the bindless push block is two uints (two Set 1 slot indices), 8 B");
static_assert(KCloudProbePushBlockBytes == 32u,
	"the cloud probe push block is two ivec4 rows (info + flags), 32 B");
static_assert(KFoliageProbePushBlockBytes == 16u,
	"the foliage probe push block is one ivec4 row, 16 B");
static_assert(KMahoProbeBlockBytes == 16u,
	"the material probe push block is 4 words (width, height, two pads), 16 B");
static_assert(KProbePushBlockBytes == 16u, "the BVH probe push block is one uvec4, 16 B");
static_assert(KReadbackPushBlockBytes == 4u,
	"the two texture-readback kernels push ONE uint; the range is `sizeof(std::uint32_t)`");
static_assert(KComputeParamsBlockBytes == 8u,
	"the B4 compute push block is two floats -- `2u * sizeof(float)`, the range both pipeline "
	"descriptions declare");
static_assert(KStorageFormatParamsBlockBytes == 8u,
	"the S1.1 storage-format push block is two uints (width + height), 8 B");
static_assert(KSeabedPushBlockBytes == 64u,
	"the seabed push block is one mat4 -- 64 B, what `PushConstants(..., sizeof(Maho::FMat4), ...)` "
	"pushes");
static_assert(KSpatialBvhRayPushBlockBytes == 16u,
	"the W0-4 exact-ray push block is one uvec4 (the output word base), 16 B");
static_assert(KTerrainProbePushBlockBytes == 32u,
	"the P4.4 RVT readback push block is two ivec4 rows (page + sample), 32 B");
static_assert(KVTProbeBlockBytes == 36u,
	"the P3.6a probe push block is NINE uints, 36 B after W0-5 added `uReserved` / `uJitter`");
static_assert(KVTProbeOffset_uReserved == 28u && KVTProbeOffset_uJitter == 32u,
	"`uReserved` / `uJitter` sit at words 7 and 8: a row-shaped block would have put `uJitter` at 32 "
	"with 12 B of padding after it, which is NOT what `FVTProbePush` mirrors");
static_assert(KVoxelSdfPushBlockBytes == 32u,
	"the P3.8 voxel-SDF push block is uvec4 mode + vec4 probe, 32 B");
static_assert(KWave3VoxelPushBlockBytes == 64u,
	"the W3-1 LWC push block is four vec4 rows, 64 B");

static_assert(KProbeViewBlockBytes == 624u,
	"the P3.7 view block is 32 ray rows + 6 planes + 1 parameter row = 624 B");
static_assert(KProbeViewOffset_uPlanes == 512u && KProbeViewOffset_uParams == 608u,
	"the ray table, the plane table and the parameter row are 512 / 96 / 16 bytes");
static_assert(KSurfaceCacheProbeBlockBytes == 272u,
	"the P3.9 probe block is sixteen vec4 probe rows plus one vec4 of parameters");
static_assert(KSurfaceCacheProbeOffset_uProbeParams == 256u,
	"the parameter row follows the sixteen probe rows at byte 256");
static_assert(KSurfaceCacheSkyBlockBytes == 144u,
	"the P3.9 sky block is eight vec4 directions plus one vec4 of parameters");
static_assert(KSurfaceCacheSkyOffset_uParams == 128u,
	"the sky parameter row follows the eight direction rows at byte 128");
static_assert(KVoxelSdfClipBlockBytes == 1056u,
	"the W0-2 clip view is anchor + params + 64 sample rows = 1056 B (the `(8 + 64) * 16` allocation)");
static_assert(KVoxelSdfClipOffset_uSamples == 32u,
	"the 64 clipmap sample positions begin right after anchor + params");
static_assert(KVoxelSdfViewBlockBytes == 592u,
	"the P3.8 view block is five view rows + 32 ray rows = 592 B");
static_assert(KVoxelSdfViewOffset_uRays == 80u,
	"the ray table follows the five volume / probe / count rows at byte 80");
static_assert(KSpatialBvhRayViewBlockBytes == 32784u,
	"the W0-4 view block is ALL 1024 rays x 2 rows (32 768 B) + one parameter row");
static_assert(KSpatialBvhRayViewOffset_uParams == 32768u,
	"the parameter row sits after the full 2048-row ray table");
static_assert(KWave2ParityBlockBytes == 128u,
	"the W2-2 parity block is two vec3 rows + one vec4 row + the 80 B mesh-cards record");
static_assert(KWave2ParityOffset_uProbeNormal == 16u && KWave2ParityOffset_uParams == 32u
		&& KWave2ParityOffset_uMeshCards == 48u,
	"std140 puts the two vec3 rows at 0 / 16, the parameter row at 32 and the record at 48");
static_assert(KWave2ParityStructBytes_uMeshCards == 80u,
	"`SurfaceCacheMeshCards` is `FSurfaceCacheMeshCardsGpu`: five 16-byte rows, 80 B");

static_assert(KAtmosphereProbeInBlockBytes == 0u && KAtmosphereProbeOutBlockBytes == 0u,
	"the two P4.2 probe tables are pure runtime-sized `vec4` arrays: no fixed header");
static_assert(KCloudProbeBlockBytes == 10240u,
	"the P4.7 census payload is 64 slots x 16 words (4096 B) + 384 vec4 oracle samples (6144 B)");
static_assert(KCloudProbeOffset_uNoise == 4096u && KCloudProbeSpan_uFrames == 4096u,
	"the per-frame census table is the block's first 4096 bytes and the oracle block follows it");
static_assert(KComputeInputBlockBytes == 0u && KComputeOutputBlockBytes == 0u,
	"the two B4 storage tables are pure runtime-sized `float` arrays");
static_assert(KFoliageArgsBlockBytes == 20u,
	"the foliage indirect args are `Maho::FRHIDrawIndexedIndirectCommand`: five 4-byte words, 20 B");
static_assert(KFoliageArgsOffset_uVertexOffset == 12u && KFoliageArgsOffset_uFirstInstance == 16u,
	"the args block is five tightly packed scalars: 0 / 4 / 8 / 12 / 16");
static_assert(KFoliageProbeBlockBytes == 16u && KFoliageProbeOffset_uCounters == 0u
		&& KFoliageProbeOffset_uBend == 16u,
	"the foliage census header is one uvec4 of counters; the bend array starts at byte 16");
static_assert(KIndirectOutputBlockBytes == 0u && KMahoMaterialProbeBlockBytes == 0u
		&& KPaletteBlockBytes == 0u && KProbeOutBlockBytes == 0u,
	"the GPU-driven / material / palette / BVH-census tables are pure runtime-sized arrays");
static_assert(KSpatialBvhRayOutBlockBytes == 0u && KStep0OutBlockBytes == 0u,
	"the exact-ray result table and the step-0 readback table are pure runtime-sized arrays");
static_assert(KSurfaceCacheProbeOutBlockBytes == 0u && KSurfaceCacheSkyOutBlockBytes == 0u
		&& KVolumeOutBlockBytes == 0u && KCubeOutBlockBytes == 0u,
	"the surface-cache / volume / cube result tables are pure runtime-sized arrays");
static_assert(KVoxelSdfClipOutBlockBytes == 0u && KVoxelSdfOutBlockBytes == 0u
		&& KWave2ParityOutBlockBytes == 0u && KWave3VoxelOutBlockBytes == 0u,
	"the clipmap / voxel / parity / LWC result tables are pure runtime-sized arrays");

// The bindings the demo binds by hand have to be the bindings the shaders declare. Each storage block
// is Set 0 at the slot the RHI's fixed table puts it (`KStorageBufferBindingBase + slot`), and the
// uniform blocks are Set 0 slot 0 / the push constant is not descriptor-backed at all.
static_assert(KProbeViewBinding == 0u && KProbeViewSet == 0u
		&& KSurfaceCacheProbeBinding == 0u && KSurfaceCacheSkyBinding == 0u
		&& KVoxelSdfClipBinding == 0u && KVoxelSdfViewBinding == 0u
		&& KSpatialBvhRayViewBinding == 0u && KWave2ParityBinding == 0u,
	"the seven uniform blocks are all Set 0 slot 0: every one of those passes binds a SINGLE uniform "
	"buffer with `BindUniformBuffer(0, ...)` and declares `UniformBindingCount = 1`");
static_assert(KSpatialBvhRayOutBinding == 15u,
	"the exact-ray results take the FOURTH Set 0 storage slot (GLSL 15); the snippets above the "
	"marker already own 12 / 13 / 14");
static_assert(KProbeOutBinding == 14u,
	"the BVH census table is Set 0 storage slot 2 (GLSL 14): the two `KSpatialBvhGlsl` table bindings "
	"below it are 12 / 13");
static_assert(KFoliageArgsBinding == 12u && KFoliageProbeBinding == 13u,
	"the foliage probe declares the indirect args at storage slot 0 and its own census at slot 1");
static_assert(KCloudProbeBinding == 12u && KAtmosphereProbeInBinding == 12u
		&& KAtmosphereProbeOutBinding == 13u,
	"the cloud census / atmosphere probe read tables are storage slot 0, the atmosphere write table "
	"is slot 1 -- exactly what `BindStorageBuffer(0/1, ...)` binds");
static_assert(KSurfaceCacheProbeOutBinding == 13u && KSurfaceCacheSkyOutBinding == 12u
		&& KWave2ParityOutBinding == 13u,
	"the surface-cache card table (snippet, slot 0) is followed by each probe's own result at slot 1; "
	"the sky probe owns slot 0 because it has no card table");
static_assert(KComputeInputBinding == 12u && KComputeOutputBinding == 13u
		&& KIndirectOutputBinding == 12u,
	"the B4 kernel declares input at storage slot 0 and output at slot 1; the GPU-driven indirect "
	"dispatch declares its single output at slot 0");
static_assert(KVoxelSdfOutBinding == 12u && KVoxelSdfClipOutBinding == 12u
		&& KWave3VoxelOutBinding == 12u && KVolumeOutBinding == 12u && KCubeOutBinding == 12u
		&& KStep0OutBinding == 12u && KPaletteBinding == 12u && KProbeOutBinding == 14u,
	"every single-result compute kernel of this demo writes Set 0 storage slot 0 (12); the BVH probe "
	"is the one that also reads the snippet's 12 / 13 and therefore writes 14");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The marker splice: ONE `FShaderProgramDesc`, walked by the renderer's ONE assembler
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHAT REPLACED WHAT. `SpliceBlocks` used to be this sample's OWN text splice:
//
//     const std::size_t Markers = CountBlockMarkers(Source);          // a count
//     for (Block : Blocks) { Source.find(KUboBlockMarker, Cursor); }  // one SEARCH per block
//     Spliced.append(Block); Spliced.push_back('\n');                 // text CONCATENATION
//
// It is now a composition of the renderer's assembly contract (`Render/ShaderProgramDesc.h`, plan item
// F2), so this sample owns no search and no concatenation at all:
//
//   * `AppendMarkedProgramParts` turns `(source, generated blocks)` into typed PARTS -- the Nth marker
//     becomes the Nth `BlockDeclaration` at the position it occupied -- and it REFUSES a marker/block
//     count mismatch itself, i.e. the same defense the old loop spelled locally now comes from the ONE
//     engine implementation;
//   * `AssembleShaderProgram` / `AssembleShaderFragment` are the only functions that decide the bytes:
//     one append loop over the part list, one `Preamble` rule, one duplicate-text rule.
//
// THE BYTES DO NOT MOVE. The old loop wrote `Spliced.push_back('\n')` after EVERY block, and a generated
// `K<Prefix>BlockGlsl` already ends with '\n', so that extra byte is a real blank line in the compiled
// text. `SpliceBlocks` reproduces it as a `SourceText` part taken from `KNewlineBank`, which makes the
// part order literally the byte order of the pre-F2 splice:
//
//     [slice0][Block0]["\n"][slice1][Block1]["\n"] ... [tail]
//
// The bank is ONE 8-byte literal sliced with `substr(Index, 1u)`, so every block index owns its own
// ADDRESS: `CheckShaderProgramPartIdentity` compares `(data(), size())`, and two parts sharing one
// read-only "\n" literal would be refused as `DuplicatedPart`.
//
// TWO FORMS, AND THE SOURCE ITSELF SAYS WHICH. A kernel of this sample is either
//   * a COMPLETE stage -- `#version` is the FIRST LINE of the source, because the `.glsl` starts with it
//     or because the call site prepends one (`KSeabedGlsl` / `KVoxelSdfGlsl` / `KSurfaceCacheGlsl` /
//     `KSpatialBvhGlsl` / ... all arrive that way); the FIRST SLICE is then the `Preamble`, and
//     `AssembleShaderProgram` validates it; or
//   * a FRAGMENT -- NO `#version` anywhere (`KGpuDriven*`'s dispatch / bindless bodies,
//     `KAtmosphereProbeBody`, whose consumer prepends the prologue), assembled with
//     `AssembleShaderFragment`, which refuses to let a directive in.
// `SpliceBlocks` asks `CountVersionDirectives` which one it has. That is a decision about the SOURCE's
// FORM -- not about where a declaration goes: positions still come from the marker count and the part
// order, and neither branch searches for anything.
//
// WHY THE OLD LOOP IS STILL HERE. `SpliceBlocksLegacy` is the pre-F2 code, kept VERBATIM and marked
// DIAGNOSTIC-ONLY (no production caller), so a byte reconciliation can compare the desc-driven bytes
// against the exact code they replaced instead of against a transcription of it.

/// @brief The ONE line a `.glsl` leaves where it used to declare a GPU parameter block by hand.
///
/// An ALIAS of the engine-wide `Maho::KShaderBlockMarker` (`Render/ShaderProgramDesc.h`), not a second
/// spelling of the same token: `SpliceBlocks` hands the source to the SHARED primitive, so a local
/// constant that drifted from the engine's would make every kernel of this sample assemble with "no
/// marker found" instead of failing where the difference was introduced.
inline constexpr std::string_view KUboBlockMarker = KShaderBlockMarker;

/// @brief How many `KUboBlockMarker` occurrences `Source` carries -- `Maho::CountShaderBlockMarkers`.
///
/// `constexpr` on purpose: the marker count of an embedded kernel is a BUILD-time fact, so Main.cpp
/// pins it with `static_assert` instead of leaving it to a run-time scan. Forwarded rather than
/// reimplemented so the count the `static_assert`s pin and the count the assembler's own primitive
/// checks are the SAME function -- one marker, one answer.
[[nodiscard]] constexpr std::size_t CountBlockMarkers(std::string_view Source) noexcept
{
	return CountShaderBlockMarkers(Source);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 splice: replaces every `KUboBlockMarker` of `Source` with its
///        generated block text, IN FILE ORDER, and writes ONE `'\n'` after each block.
///
/// This is the code the F2 migration replaced, kept VERBATIM so the reconciliation cannot be weakened by
/// a later edit on one side only. Its `Spliced.push_back('\n')` is the byte `SpliceBlocks` reproduces
/// through `KNewlineBank`: the generated `K<Prefix>BlockGlsl` already ENDS with '\n', so that extra
/// newline is the blank line between a declaration and whatever follows it -- dropping it would be a
/// 1-byte-per-block drift that only a byte comparison catches.
///
/// Its only purpose now is to be the ORACLE: `SpliceBlocks` calls the assembler instead (section 2
/// above), and no production path reaches this function.
///
/// @param Source the assembled GLSL of one kernel (still containing its markers).
/// @param Blocks the generated `K<Prefix>BlockGlsl` texts, in the order their markers appear.
/// @return `Source` with every marker replaced, or `Source` unchanged when the counts disagree.
///
/// A marker-count mismatch is FATAL at source-assembly time with a message that names the contract,
/// instead of a `glslang` error on the first frame that needs the kernel. With `MAHO_DO_CHECK` off the
/// check vanishes and the unspliced source is compiled instead, which then fails loudly at shader
/// compile rather than building a string with a marker comment in it.
///
/// @note DIAGNOSTIC-ONLY: no production caller (see the section note above).
[[nodiscard]] [[maybe_unused]] inline std::string SpliceBlocksLegacy(std::string_view Source,
	std::span<const std::string_view> Blocks)
{
	const std::size_t Markers = CountBlockMarkers(Source);
	MAHO_CHECKF(Markers == Blocks.size(),
		"a MahoRHIDemo kernel must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated block: "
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

// The oracle has no production caller BY DESIGN, so its address is materialised once: that keeps the
// function "used" for a compiler that only looks at call sites (MSVC C4505 / C4189) without inventing a
// call that would run the old splice in a shipping build.
[[maybe_unused]] inline constexpr auto KSpliceBlocksLegacyAddress = &SpliceBlocksLegacy;

/// @brief One `'\n'` per block splice, each byte at its OWN address (see `SpliceBlocks`).
///
/// EIGHT bytes for a sample whose longest splice list is three blocks (`KBvhProbeSplice`,
/// `KComputeShaderSplice`, `KFoliageProbeSplice`, `KSpatialBvhRayProbeSplice`, `KVoxelSdfProbeSplice`),
/// with room to spare; the `static_assert` at the bottom of this header pins that every list fits.
///
/// The bank is ONE literal sliced with `substr`, NOT an array of `"\n"` string literals: literals with
/// identical contents MAY be merged by the compiler, which would hand two parts the same `data()` and
/// turn a legal program into `DuplicatedPart`.
inline constexpr std::string_view KNewlineBank = "\n\n\n\n\n\n\n\n";

/// @brief `Source` with every `KUboBlockMarker` replaced by its generated block text, IN FILE ORDER.
///
/// @param Source the assembled GLSL of one kernel (still containing its markers). It must be either a
///               COMPLETE stage -- `#version` on its FIRST LINE -- or a FRAGMENT with no `#version` at
///               all: those are the two forms `Render/ShaderProgramDesc.h` can describe, and the
///               assembler names the exact violation of anything else (`PreambleVersionNotFirstLine`,
///               `VersionInFragment`, ...) at a part index, instead of leaving a `glslang` error on the
///               first frame that needs the kernel.
/// @param Blocks the generated `K<Prefix>BlockGlsl` texts, in the order their markers appear.
/// @return `Source` with every marker replaced, plus the ONE `'\n'` the pre-F2 splice wrote after each
///         block -- byte for byte the same text, now produced by the renderer's ONE assembler.
///
/// A marker-count mismatch is FATAL inside `AppendMarkedProgramParts` (the same contract, one
/// implementation). With `MAHO_DO_CHECK` off nothing is appended, so `AssembleShaderProgram` /
/// `AssembleShaderFragment` then refuse an empty part list and the stage fails to compile LOUDLY rather
/// than compiling a string that still carries a marker comment and lost a declaration.
///
/// @note The `Stage` of the transient desc is `Compute` for EVERY kernel. This function produces TEXT,
///       and the stage those bytes are compiled as is the caller's own argument to
///       `CompileGlslStageToSpirv` (`KSeabedGlsl` is compiled as a VERTEX stage and `KGpuDrivenBindlessGlsl`
///       as a FRAGMENT one, so `Stage` is not even available here): it is never inferred from the text,
///       because inferring it would be a guess -- the one thing this batch removed. Nearly every splice
///       site of this sample IS compute, and the two desc ids below (not `Stage`) are what a diagnostic
///       prints.
[[nodiscard]] inline std::string SpliceBlocks(std::string_view Source,
	std::span<const std::string_view> Blocks)
{
	// Every block contributes ONE `'\n'` out of `KNewlineBank`; a longer list would slice past its end.
	// Unreachable for every list of this header (the `static_assert` at the bottom of the file pins the
	// longest one), and deliberately TOTAL: an out-of-range `substr` would be UB instead of a diagnosis.
	MAHO_CHECKF(Blocks.size() <= KNewlineBank.size(),
		"a MahoRHIDemo splice writes one '\\n' per generated block out of KNewlineBank ('%zu' bytes), so a "
		"list of '%zu' blocks cannot be assembled -- extend the bank and this message together",
		KNewlineBank.size(), Blocks.size());
	if (Blocks.size() > KNewlineBank.size())
	{
		return std::string(Source);
	}

	// 1) The blocks as `BlockDeclaration` parts. NO `Binding`: every `.block` of this sample bakes its
	//    slot into its own generated text (a literal `binding` for the seven uniform blocks, the
	//    `KStorageBufferBindingBase + slot` constant for the storage buffers) and a push constant is not
	//    descriptor-backed at all, so the assembler emits no `#undef` / `#define GD_UBO_BINDING` line --
	//    exactly what the pre-F2 splice emitted (nothing).
	std::vector<FShaderProgramPart> BlockParts;
	BlockParts.reserve(Blocks.size());
	for (const std::string_view Block : Blocks)
	{
		BlockParts.push_back(BlockPart(Block));
	}

	// 2) Which FORM the source is (see the section note). `#version` first line of the source means the
	//    prologue is inside slice 0, so slice 0 may be the `Preamble`; no directive at all means the
	//    consumer owns it and this text must stay a set of `SourceText` parts.
	const bool bHasVersion = CountVersionDirectives(Source) > 0u;

	// 3) The marker conversion -- the ONE shared primitive, which also validates the marker count.
	std::vector<FShaderProgramPart> MarkedParts;
	AppendMarkedProgramParts(MarkedParts, Source, BlockParts, bHasVersion);

	// 4) One `'\n'` right after every `BlockDeclaration`, at that block's own index: the byte the pre-F2
	//    loop's `Spliced.push_back('\n')` wrote, and the reason this is not simply `MarkedParts`.
	std::vector<FShaderProgramPart> FinalParts;
	FinalParts.reserve(MarkedParts.size() + BlockParts.size());
	std::size_t NewlineIndex = 0u;
	for (const FShaderProgramPart& Part : MarkedParts)
	{
		FinalParts.push_back(Part);
		if (Part.Type == EShaderProgramPartType::BlockDeclaration)
		{
			FinalParts.push_back(SourcePart(KNewlineBank.substr(NewlineIndex, 1u)));
			++NewlineIndex;
		}
	}

	// 5) The ONE engine assembler, chosen by the form step 2 established. A `Preamble` part in a fragment
	//    (or a `#version` in a complete stage's non-preamble text) is FATAL with its own name, so a wrong
	//    classification here cannot silently assemble a different program.
	if (bHasVersion)
	{
		return AssembleShaderProgram(FShaderProgramDesc{
			"RHIDemo.Kernel", EShaderStageType::Compute, FinalParts });
	}
	return AssembleShaderFragment(FShaderProgramDesc{
		"RHIDemo.Fragment", EShaderStageType::Compute, FinalParts });
}

// ── The per-kernel splice lists, each in the ORDER its markers appear in the `.glsl` ───────────────

/// @brief `KAtmosphereProbeBody.glsl`: the read table at slot 0, then the write table at slot 1.
inline constexpr std::array<std::string_view, 2> KAtmosphereProbeSplice = {
	KAtmosphereProbeInBlockGlsl,
	KAtmosphereProbeOutBlockGlsl,
};

/// @brief `KBakeGlsl.glsl` / `KBake2Glsl.glsl` / `KRvtBakeProviderGlsl.glsl`: the shared bake push.
inline constexpr std::array<std::string_view, 1> KBakeSplice = {
	KBakePushBlockGlsl,
};

/// @brief `KBvhProbeBodyGlsl.glsl`: view block, census table, then the push constant.
inline constexpr std::array<std::string_view, 3> KBvhProbeSplice = {
	KProbeViewBlockGlsl,
	KProbeOutBlockGlsl,
	KProbePushBlockGlsl,
};

/// @brief `KCloudProbeBodyGlsl.glsl`: the census / oracle table, then the push constant.
inline constexpr std::array<std::string_view, 2> KCloudProbeSplice = {
	KCloudProbeBlockGlsl,
	KCloudProbePushBlockGlsl,
};

/// @brief `KComputeShaderGlsl.glsl`: input, output, then the push constant.
inline constexpr std::array<std::string_view, 3> KComputeShaderSplice = {
	KComputeInputBlockGlsl,
	KComputeOutputBlockGlsl,
	KComputeParamsBlockGlsl,
};

/// @brief `KFoliageProbeBodyGlsl.glsl`: indirect args, census table, then the push constant.
inline constexpr std::array<std::string_view, 3> KFoliageProbeSplice = {
	KFoliageArgsBlockGlsl,
	KFoliageProbeBlockGlsl,
	KFoliageProbePushBlockGlsl,
};

/// @brief `KGpuDrivenBindlessGlsl.glsl`: the push constant only (the bindless array is not a block).
inline constexpr std::array<std::string_view, 1> KBindlessSplice = {
	KBindlessPushBlockGlsl,
};

/// @brief `KGpuDrivenIndirectDispatchGlsl.glsl`: the output table only.
inline constexpr std::array<std::string_view, 1> KIndirectDispatchSplice = {
	KIndirectOutputBlockGlsl,
};

/// @brief `KMaterialProbeGlsl.glsl`: the sample table, then the push constant.
inline constexpr std::array<std::string_view, 2> KMaterialProbeSplice = {
	KMahoMaterialProbeBlockGlsl,
	KMahoProbeBlockGlsl,
};

/// @brief `KSampleFragmentGlsl.glsl`: the read-only palette only.
inline constexpr std::array<std::string_view, 1> KSampleFragmentSplice = {
	KPaletteBlockGlsl,
};

/// @brief `KSeabedGlsl.glsl`: the view-projection push constant only.
inline constexpr std::array<std::string_view, 1> KSeabedSplice = {
	KSeabedPushBlockGlsl,
};

/// @brief `KSpatialBvhRayProbeBody.glsl`: view block, result table, then the push constant.
inline constexpr std::array<std::string_view, 3> KSpatialBvhRayProbeSplice = {
	KSpatialBvhRayViewBlockGlsl,
	KSpatialBvhRayOutBlockGlsl,
	KSpatialBvhRayPushBlockGlsl,
};

/// @brief `KStep0ReadbackGlsl.glsl`: the readback word table only.
inline constexpr std::array<std::string_view, 1> KStep0ReadbackSplice = {
	KStep0OutBlockGlsl,
};

/// @brief `KStorageFormatShaderGlsl.glsl`: the push constant only.
inline constexpr std::array<std::string_view, 1> KStorageFormatSplice = {
	KStorageFormatParamsBlockGlsl,
};

/// @brief `KSurfaceCacheProbeBody.glsl`: the probe block, then the result table.
inline constexpr std::array<std::string_view, 2> KSurfaceCacheProbeSplice = {
	KSurfaceCacheProbeBlockGlsl,
	KSurfaceCacheProbeOutBlockGlsl,
};

/// @brief `KSurfaceCacheSkyProbeBody.glsl`: the sky block, then the result table.
inline constexpr std::array<std::string_view, 2> KSurfaceCacheSkyProbeSplice = {
	KSurfaceCacheSkyBlockGlsl,
	KSurfaceCacheSkyOutBlockGlsl,
};

/// @brief `KTexture3DReadbackGlsl.glsl`: the volume table, then the `Push` constant.
inline constexpr std::array<std::string_view, 2> KTexture3DReadbackSplice = {
	KVolumeOutBlockGlsl,
	KReadbackPushBlockGlsl,
};

/// @brief `KTextureCubeReadbackGlsl.glsl`: the cube table, then the `Push` constant.
inline constexpr std::array<std::string_view, 2> KTextureCubeReadbackSplice = {
	KCubeOutBlockGlsl,
	KReadbackPushBlockGlsl,
};

/// @brief `KVoxelSdfClipmapProbeBody.glsl`: the clip view, then the result table.
inline constexpr std::array<std::string_view, 2> KVoxelSdfClipmapProbeSplice = {
	KVoxelSdfClipBlockGlsl,
	KVoxelSdfClipOutBlockGlsl,
};

/// @brief `KVoxelSdfProbeBody.glsl`: the view block, the result table, then the push constant.
inline constexpr std::array<std::string_view, 3> KVoxelSdfProbeSplice = {
	KVoxelSdfViewBlockGlsl,
	KVoxelSdfOutBlockGlsl,
	KVoxelSdfPushBlockGlsl,
};

/// @brief `KVoxelSdfWave3ProbeBody.glsl`: the result table, then the push constant.
inline constexpr std::array<std::string_view, 2> KVoxelSdfWave3ProbeSplice = {
	KWave3VoxelOutBlockGlsl,
	KWave3VoxelPushBlockGlsl,
};

/// @brief `KVtProbePreludeGlsl.glsl`: the `VTProbePush` constant only.
inline constexpr std::array<std::string_view, 1> KVtProbeSplice = {
	KVTProbeBlockGlsl,
};

/// @brief `KVtReadbackProbeBodyGlsl.glsl`: the `TerrainProbePush` constant only.
inline constexpr std::array<std::string_view, 1> KVtReadbackProbeSplice = {
	KTerrainProbePushBlockGlsl,
};

/// @brief `KWave2ParityBody.glsl`: the parity block, then the result table.
inline constexpr std::array<std::string_view, 2> KWave2ParitySplice = {
	KWave2ParityBlockGlsl,
	KWave2ParityOutBlockGlsl,
};

// ── `KNewlineBank` covers every list of this header (a BUILD-time fact, not a run-time hope) ────────
//
// `SpliceBlocks` writes ONE `'\n'` per block out of `KNewlineBank`, so the bank must be at least as long
// as the longest list ABOVE. The five three-block kernels are the longest; naming them here means a
// fourth block on one of them (or a new four-block kernel) fails the BUILD instead of leaving the
// run-time guard in `SpliceBlocks` as the only thing between a longer list and an out-of-range `substr`.
static_assert(KBvhProbeSplice.size() <= KNewlineBank.size()
		&& KComputeShaderSplice.size() <= KNewlineBank.size()
		&& KFoliageProbeSplice.size() <= KNewlineBank.size()
		&& KSpatialBvhRayProbeSplice.size() <= KNewlineBank.size()
		&& KVoxelSdfProbeSplice.size() <= KNewlineBank.size(),
	"the longest splice list of this sample must still fit `KNewlineBank` (Shaders/ShaderBlocks.h): "
	"each block consumes one '\\n' slot, and two parts sharing one address are refused as "
	"`DuplicatedPart`, so a longer list needs a longer bank rather than a reused slot");

} // namespace Maho::RHIDemoDetail