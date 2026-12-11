/// @file
/// @brief The GLSL `#version 450` sources `GPUDriven.dll` renders with: the per-instance cull compute
///        kernel, and the vertex / fragment pair of the one multi-draw-indirect call.
///
/// Why a string literal instead of a `.glsl` asset: the shaders are compiled through
/// `IShaderProgramLibrary::AcquireGlslStage` (the Runtime funnel onto the shaderc backend), so this DLL never links a shader
/// compiler and its PE import table cannot gain one. The exact C++ mirrors of the two buffer structs live
/// in `GPUDrivenInternal.h`, with `static_assert`ed byte sizes (112 B instance / 80 B range) nothing in
/// the compiler checks a GLSL layout, so those assertions are the only guard against a silent misalignment.
#pragma once

#include <Core/Base/Fatal.h>
// B2b / W4: the GPU skinning ABI this plugin READS (`Animation::FGpuSkinnedVertex` and its
// `KGpuSkinnedVertexStride`). Header-only value ABI (`Animation.Interfaces`): no `.lib`, no RHI type.
// It is named here because `GPUDriven.PackSkinnedPool`'s storage block declares that record's stride,
// and the `static_assert` below pins the two against each other at BUILD time.
#include <Animation/GpuSkinningTypes.h>
#include <GPUDriven/DecalProxyGeometry.h>
// M2-A / F4a: the DRAW + DECAL variant domains. The three assemblers below no longer read a `bool` per
// switch: they read ONE `FGpuDrivenDrawResolution` / `FGpuDrivenDecalResolution` and splice its typed
// `#define` list, so the macro names, their order and their values are decided in ONE place.
#include <GPUDriven/DrawShaderVariants.h>
#include <Render/ShaderProgramDesc.h>
#include <SpatialAccel/ISpatialAccel.h>
// Wave 2A / S1..S7: `KVsmSamplingGlsl` -- the VirtualShadowMap mechanism's CONSUMER snippet, which this
// header's `GD_VIRTUAL_SHADOW_MAP` draw-fragment desc appends as ONE `SourceText` part (a fragment carries no
// `#version`; the stage's `Preamble` owns the directive). HEADER-ONLY, exactly like
// `SpatialAccel/ISpatialAccel.h` above: `VirtualShadowMap.Interfaces` is an include path and
// `VirtualShadowMap.dll` is resolved at RUN time through `Maho::GetVirtualShadowMap()`, so no `.lib` is
// named and the PE import table of whatever includes this header is unchanged.
#include <VirtualShadowMap/VsmShaders.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::GPUDriven::Detail
{

// The std140 uniform-block layouts generated at build time from `Shaders/Blocks/<Name>.block` -- the ONE
// source of truth for every block's field list, offsets and byte size. Each generated header holds
// `K<Prefix>BlockBytes` / `K<Prefix>Offset_<Field>` / `K<Prefix>Span_<Field>` (which `GPUDrivenInternal.h`
// pins against the compiler's own `offsetof`) and `K<Prefix>BlockGlsl` (the block declaration, every member
// carrying `layout(offset = N)`), all emitted by the SAME std140 pass, so the CPU and the GPU cannot
// disagree about a byte.
//
// They are included HERE (not only in `GPUDrivenInternal.h`) because the inline assemblers below splice the
// generated GLSL: those functions are called from the module AND from `Samples/Sandbox`'s decal / kernel
// compile tests, so the names have to be visible in every translation unit that includes this header.
// `maho_generate_ubo_layout` therefore exports its build-side directory through `GPUDriven.Interfaces` for
// exactly the same reason `maho_embed_shaders` does (see the module).
//
// The headers have no `#include` of their own on purpose: they are included INSIDE this namespace, exactly
// like the `Shaders/*.glsl.h` literals below, and `<cstdint>` -- which they need -- is already included
// above, before the namespace opens.
#include "Environment.generated.h"
#include "CullView.generated.h"
#include "Shadow.generated.h"
#include "SurfaceCacheGi.generated.h"
#include "ClusteredLightGrid.generated.h"
// The VSM variant's block: the 176 B projection record is DEFINED by `VirtualShadowMap`
// (`KVsmCoreBodyGlsl.glsl`), so its `.block` marks the record `external` and this header contributes only
// the layout -- see `Shaders/Blocks/VsmBlock.block`.
#include "VsmBlock.generated.h"
// The visibility-resolve block, spliced by TWO separate fragment sources (`GPUDriven.VisResolve` and the
// auxiliary thin-normal pass), neither of which contains the forward stage's `struct Material`.
#include "ResolveView.generated.h"
// -- The Set 0 STORAGE blocks (std430) and the PUSH CONSTANT ranges (std430, no descriptor) ---------
//
// The same generator, the other two declaration forms. Each `.block` is the ONE declaration of its
// block: a storage block names a LITERAL `binding` (so its generated text and the C++ descriptor
// arithmetic read the same number), a push constant block names nothing but its members (its
// `K<Prefix>BlockBytes` IS the `VkPushConstantRange::size`).
//
// The four storage blocks are shared by MANY kernels -- `InstanceTable` alone is declared by
// fourteen of them -- which is the whole point: `binding = 12` and the 112 B record used to be
// written once per kernel with nothing comparing any two copies.
#include "InstanceTable.generated.h"
#include "MeshRanges.generated.h"
#include "DrawCommands.generated.h"
// The four mechanism-private storage blocks (one each): the froxel grid's counter mirror, the tile
// binning's compact element list and counter array, and the node layer's candidate mask.
#include "ClusteredLightCounters.generated.h"
#include "CompactElements.generated.h"
#include "BinCounters.generated.h"
#include "HierarchyMask.generated.h"
// -- The SECOND storage-block wave: the blocks whose declarations were still hand-written in the
// kernels until this round (17 declarations over 14 `.glsl` files). They are the same `buffer` form
// with a literal `binding`; what they add is that the SLOT and the member list (including the two
// frozen 11-word counter arrays and the three `external` records) now come from one place.
//
// Three of them are the SAME buffer declared at three different slots (`NanoQueueArgs` 12 /
// `NanoQueueBfs` 14 / `NanoQueueInstanceCull` 15): a `.block` bakes its `binding`, so one buffer seen
// by three pipelines is three files, and `GPUDrivenInternal.h` pins all three against
// `KStorageBufferBindingBase`.
#include "DrawCount.generated.h"
#include "ClusterBatchPushBuffer.generated.h"
#include "ClusterBatchArgsBuffer.generated.h"
#include "ClusteredLightGridBuffer.generated.h"
#include "MaterialBins.generated.h"
#include "TileBins.generated.h"
#include "MegaReservoirTable.generated.h"
#include "MegaCounterTable.generated.h"
#include "NanoQueueArgs.generated.h"
#include "NanoQueueBfs.generated.h"
#include "NanoQueueInstanceCull.generated.h"
#include "NanoQueueCounts.generated.h"
#include "RasterCounters.generated.h"
#include "ShadingBins.generated.h"
#include "ShadingBinArgs.generated.h"
#include "StreamingFeedback.generated.h"
// The 64-bit VISIBILITY BUFFER, in its two declarations: the writers' (`binding 15`, read/write -- the
// programmable rasteriser and the SW rasteriser) and the readers' (`binding 12`, `readonly` -- the depth
// bridge and the depth-extract kernel, whose slot 0 it is). A `.block` bakes its binding AND its access
// qualifier, so one buffer seen by four kernels is two files. It is also the ONLY block in this build
// whose member is a 64-bit integer (`uint64_t uVis64[]`), which is why the generator's type table gained
// `uint64_t` / `int64_t` in the same round: the packed `(depth << 32) | visId` word the rasterisers
// `atomicMax`. The `#extension`s that type needs are in the `.glsl` sources, above the splice point.
#include "VisBuffer64.generated.h"
#include "VisBuffer64ReadOnly.generated.h"
// The push constants. `Push` is deliberately a REUSED GLSL block name: nine different assembled
// sources declare nine different `Push` records, and a block name may only appear once per source,
// so no two of them can ever meet. Sharing one `.block` between two of them would couple two ranges
// that are pushed by different call sites (`HzbPush` vs `DepthToColorPush` are the same SHAPE and
// different ranges) -- which is why each is its own file.
#include "HzbPush.generated.h"
#include "DepthToColorPush.generated.h"
#include "ScatterPush.generated.h"
// B2b / W4: the GPU skinning POOL-PACK kernel's push range (48 B: window base / count / flags + the
// range's frozen `Min` + `Extent`). Same `pushconstant` form as the twelve above.
#include "PackSkinnedPoolPush.generated.h"
// B2b / W4: the SAME kernel's six Set 0 STORAGE blocks -- the engine skinner's 64 B input cache
// (slot 0, `GpuSkinnedVertex` declared `external` because the producer owns the record) and the five
// pool streams it writes / reads (positions, octahedral normals, tangents, packed UV0, the combined
// visibility vertex). They were hand-written `layout(...) buffer` lines in the `.glsl` until the
// configure-time layout invariant caught them; one `.block` per slot is what makes the binding and
// the record stride generated instead of restated.
#include "SkinnedPoolSrc.generated.h"
#include "SkinnedPoolPos.generated.h"
#include "SkinnedPoolNorm.generated.h"
#include "SkinnedPoolTan.generated.h"
#include "SkinnedPoolUv.generated.h"
#include "SkinnedPoolVis.generated.h"
#include "EmitDepthPush.generated.h"
#include "DrawPush.generated.h"
#include "DecalPush.generated.h"
#include "ClassifyPush.generated.h"
#include "RasterPush.generated.h"
#include "ShadeBinPush.generated.h"
#include "ClusterBatchPush.generated.h"
#include "ClusterBatchArgsPush.generated.h"
#include "SwDepthPush.generated.h"
#include "MegaLightsPush.generated.h"

/// @brief The ONE line a `.glsl` leaves where it used to declare a uniform block by hand.
///
/// @note **DIAGNOSTIC-ONLY after F2 / B7**: the production path of this plugin no longer searches for this
///       token -- every program and stage is a `FShaderProgramDesc` whose block declarations sit at their
///       POSITION in the part list (see `Render/ShaderProgramDesc.h`). The constant, `CountBlockMarkers`,
///       `SpliceBlockMarkers`, `SubstituteBlockMarker` and `WithBlocks` are retained because the
///       `DIAGNOSTIC-ONLY` builders that produced the pre-F2 bytes still carry a marker where the desc
///       carries a part, and because `Samples/Sandbox`'s B2 / B7 suites count them. Removal criterion: the
///       batch that deletes the marker lines from the `.glsl` files deletes this block with them.
///
/// A block declaration is not a piece of text that may be appended "somewhere convenient": the position it
/// is declared at is load-bearing. Declaring the very same environment block at a different offset inside
/// the assembled fragment source reproducibly changed one surface's lighting while the SPIR-V member
/// offsets stayed byte-identical (see the note in `BuildFragmentShaderSource`), so each `.glsl` keeps this
/// marker at exactly the position its `layout(...) uniform ...` declaration used to occupy and the
/// assembler substitutes the generated text there.
inline constexpr std::string_view KUboBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief Replaces the assembled source's ONE `KUboBlockMarker` with the generated block declaration.
///
/// The replacement is `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING <Binding>` followed by the generated
/// text. The macro is how the generator names the slot (`K<Prefix>BlockGlsl` spells
/// `binding = GD_UBO_BINDING`), so no shader text hard-codes a binding number, and the number still comes
/// from the same helper the descriptor-set layout and the bind call read.
///
/// The `#undef` is what lets ONE assembled source declare TWO blocks: the fragment stage splices the
/// cascade block (`0`) and the GI block (`GD_GI_BINDING`), and a macro redefinition with a different body is
/// a preprocessing error. Re-defining the macro *after* an earlier block cannot retroactively move that
/// block's slot, because the preprocessor expands each `binding = GD_UBO_BINDING` in textual order.
///
/// A source that lost its marker, or carries two, is FATAL here -- at source-assembly time, on the frame
/// that needs the variant -- instead of a `glslang` error that reads like a shader bug. (With
/// `MAHO_DO_CHECK` off the checks vanish, and the same defect fails loudly at shader compile instead.)
///
/// @note **DIAGNOSTIC-ONLY** (F2): the production path is `AssembleShaderProgram` over a desc, whose
///       `BlockDeclaration` parts are spliced at their position. This function survives only to keep the
///       pre-F2 builders (including the B2 cull pilot's oracle) byte-identical.
///
/// @param Source  the assembled GLSL, mutated in place.
/// @param Binding the descriptor-set uniform slot, or a macro that expands to one.
/// @param Glsl    the generated `K<Prefix>BlockGlsl`.
inline void SubstituteBlockMarker(std::string& Source, std::string_view Binding, std::string_view Glsl)
{
	const std::size_t At = Source.find(KUboBlockMarker);
	MAHO_CHECKF(At != std::string::npos
			&& Source.find(KUboBlockMarker, At + KUboBlockMarker.size()) == std::string::npos,
		"an assembled GLSL source must carry the block marker '//@MAHO_UBO_BLOCK@' EXACTLY once: none means "
		"a .glsl lost the position of its declaration, two mean an ambiguous splice position");
	if (At == std::string::npos)
	{
		return;
	}

	std::string Replacement;
	Replacement.reserve(KUboBlockMarker.size() + Binding.size() + Glsl.size() + 48u);
	Replacement.append("#undef GD_UBO_BINDING\n#define GD_UBO_BINDING ");
	Replacement.append(Binding);
	Replacement.append("\n");
	Replacement.append(Glsl);
	Source.replace(At, KUboBlockMarker.size(), Replacement);
}

/// @overload
inline void SubstituteBlockMarker(std::string& Source, std::uint32_t Binding, std::string_view Glsl)
{
	const std::string Token = std::to_string(Binding);
	SubstituteBlockMarker(Source, std::string_view{ Token }, Glsl);
}

// ── The `//@MAHO_UBO_BLOCK@` splice, one marker per generated parameter block ─────────────────────
//
// A block declaration is not text that may be appended "somewhere convenient": the position it is
// declared at is load-bearing (see the note in `BuildFragmentShaderSource`, where moving ONE block
// changed a surface's lighting while every SPIR-V offset stayed identical). So every `.glsl` keeps a
// marker at exactly the position its hand-written `layout(...) <Block> { ... } <inst>;` used to
// occupy, and an assembler replaces the i-th marker of a literal with the i-th text of that literal's
// list -- `SubstituteBlockMarker` above is the ONE-marker case and stays as it is for the seven
// std140 blocks that were already migrated.
//
// WHY A PER-LITERAL LIST rather than "one text for the one marker": a literal may declare several
// blocks (`KPhase2ShaderPrologue.glsl` declares three storage blocks AND the per-view uniform block),
// so the sequence is a property of each source, and `Maho::GPUDriven::Detail::CountBlockMarkers`
// pins its LENGTH at build time (the `static_assert`s at the end of this header): a `.glsl` that
// gained or lost a marker fails the build instead of splicing the wrong text.
//
// A PERMUTATION cannot move a descriptor slot either: `binding = N` is baked inside each generated
// text (a storage block names a literal slot, a push constant names none), and these declarations
// are independent file-scope globals -- so the only ordering constraint is "a block precedes its
// first use", which holds because each marker sits exactly where the declaration used to be and
// every use of a block already followed it.

/// @brief ONE generated block of an assembled source's marker sequence.
struct FBlockSplice
{
	/// @brief The generated `K<Prefix>BlockGlsl` -- the whole declaration, spliced verbatim.
	std::string_view Glsl = {};

	/// @brief The slot, for a block whose `.block` spells `binding = GD_UBO_BINDING` (the std140 form).
	///
	/// EMPTY for a storage block (its `.block` carries a LITERAL `binding`, so its generated text names
	/// the slot itself) and for a push constant (not descriptor-backed at all) -- which is every block in
	/// the lists below. The field exists so a future std140 block can join an ordered list without a
	/// second splice API: the splice then emits `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING <slot>`
	/// immediately before the declaration, exactly like `SubstituteBlockMarker` does.
	std::string_view Binding = {};
};

/// @brief How many `KUboBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: a marker count is a BUILD-time fact of an embedded literal, so the
/// `static_assert`s at the end of this header pin it instead of leaving the match to run time.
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

/// @brief Replaces the FIRST `Blocks.size()` markers of `Source`, in order, with generated blocks.
///
/// A marker left over (a `.glsl` declares more blocks than the list has texts) or exhausted (fewer)
/// is FATAL here, at source-assembly time, instead of a `glslang` error that reads like a shader bug
/// on the first frame that needs the variant. The per-literal `static_assert`s below prove the two
/// counts are equal, so this `MAHO_CHECKF` is the checked-build belt to that compile-time brace.
///
/// @param Source the assembled GLSL, mutated in place.
/// @param Blocks the generated blocks, in the order their markers appear in `Source`.
///
/// @note **DIAGNOSTIC-ONLY** (F2): the production path never searches for a marker any more -- a desc's
///       `BlockDeclaration` parts ARE the ordered declaration list. This is the oracle's splice.
inline void SpliceBlockMarkers(std::string& Source, std::span<const FBlockSplice> Blocks)
{
	for (const FBlockSplice& Block : Blocks)
	{
		const std::size_t At = Source.find(KUboBlockMarker);
		MAHO_CHECKF(At != std::string::npos,
			"an assembled GLSL source declares MORE parameter blocks than its generated-block list has "
			"texts: a '.glsl' carries a '//@MAHO_UBO_BLOCK@' marker that no builder splices");
		if (At == std::string::npos)
		{
			// Unreachable in a checked build (the `static_assert`s prove the counts match), and this
			// early return keeps the function total in a shipping build: the shader then fails to
			// compile, loudly, instead of the process reading a source that silently lacks a block.
			return;
		}

		std::string Replacement;
		Replacement.reserve(Block.Glsl.size() + Block.Binding.size() + 64u);
		if (!Block.Binding.empty())
		{
			Replacement.append("#undef GD_UBO_BINDING\n#define GD_UBO_BINDING ");
			Replacement.append(Block.Binding);
			Replacement.append("\n");
		}
		Replacement.append(Block.Glsl);
		Source.replace(At, KUboBlockMarker.size(), Replacement);
	}
}

/// @brief `Literal` with its `//@MAHO_UBO_BLOCK@` markers replaced, in order, by `Blocks`.
///
/// The whole "assembler" of a kernel that is compiled straight from ONE literal (the HZB / depth-bridge
/// / scatter / classify / feedback family): without this the marker would reach `glslang` as a comment
/// and the kernel would read a block nobody declared. A kernel assembled from several pieces uses
/// `SpliceBlockMarkers` directly, because its markers are spread across the pieces.
///
/// @note **DIAGNOSTIC-ONLY** (F2): the production path is `AssembleShaderProgram(K<Name>ProgramDesc)`;
///       this function remains only as the pre-F2 oracle of the single-literal family.
[[nodiscard]] inline std::string WithBlocks(std::string_view Literal,
	std::span<const FBlockSplice> Blocks)
{
	std::string Source{ Literal };
	SpliceBlockMarkers(Source, Blocks);
	return Source;
}

// -- The per-literal marker manifests ---------------------------------------------------------------
//
// Each list is the `.glsl`'s declarations in SOURCE ORDER. The per-view / cascade / GI / VSM / resolve
// uniform blocks are NOT in these lists: they are spliced by the existing single-marker call
// (`SubstituteBlockMarker`) at the point their own builder reaches, which is why every list below
// stops before them and the builders splice in that order.

/// @brief The blocks `KPhase2ShaderPrologue.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 4> KPhase2ShaderPrologueBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KDrawCommandsBlockGlsl },
	{ KDrawCountBlockGlsl },
}};

/// @brief The blocks `KCullShaderPrologue.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 4> KCullShaderPrologueBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KDrawCommandsBlockGlsl },
	{ KDrawCountBlockGlsl },
}};

/// @brief The blocks `KHierarchyCullShaderPrologue.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 3> KHierarchyCullShaderPrologueBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KHierarchyMaskBlockGlsl },
}};

/// @brief The blocks `KStreamingFeedbackShader.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 3> KStreamingFeedbackShaderBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KStreamingFeedbackBlockGlsl },
}};

/// @brief The blocks `KMaterialClassifyShader.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 5> KMaterialClassifyShaderBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KMaterialBinsBlockGlsl },
	{ KTileBinsBlockGlsl },
	{ KClassifyPushBlockGlsl },
}};

/// @brief The blocks `KVertexShaderBody.glsl` declares, in marker order (the push comes last).
inline constexpr std::array<FBlockSplice, 3> KVertexShaderBodyBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KDrawPushBlockGlsl },
}};

/// @brief The blocks `KVertexShaderPositionOnly.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 3> KVertexShaderPositionOnlyBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KDrawPushBlockGlsl },
}};

/// @brief The blocks `KVisBufferVertexShader.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 3> KVisBufferVertexShaderBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KDrawPushBlockGlsl },
}};

/// @brief The blocks `KVisResolveFragmentBody.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 2> KVisResolveFragmentBodyBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
}};

/// @brief The blocks `KThinNormalFragmentShader.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 2> KThinNormalFragmentShaderBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
}};

/// @brief The blocks `KNanoInstanceCullShader.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 3> KNanoInstanceCullShaderBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KNanoQueueInstanceCullBlockGlsl },
}};

/// @brief The blocks `KNanoNodeBfsShader.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 3> KNanoNodeBfsShaderBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KNanoQueueBfsBlockGlsl },
}};

/// @brief The blocks `KNanoClusterCullShader.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 4> KNanoClusterCullShaderBlocks = {{
	{ KInstanceTableBlockGlsl },
	{ KMeshRangesBlockGlsl },
	{ KDrawCommandsBlockGlsl },
	{ KNanoQueueCountsBlockGlsl },
}};

/// @brief The blocks `KNanoArgsShader.glsl` declares, in marker order.
///
/// ONE, and it is the plan-B queue at this probe's only storage slot (`binding 12`). The per-view
/// uniform block is NOT in this list: it belongs to the shared plan-B prologue
/// (`KNanoCommonGlsl.glsl`) and `BuildNanoArgsShaderSource` splices it there with the single-marker
/// call before this literal is even appended.
inline constexpr std::array<FBlockSplice, 1> KNanoArgsShaderBlocks = {{
	{ KNanoQueueArgsBlockGlsl },
}};

/// @brief The blocks `KEmitDepthTargetsFragmentShader.glsl` declares, in marker order.
///
/// TWO: the 64-bit visibility read at slot 0 (`binding 12`, the READ-ONLY declaration) and the push
/// constant. The instance table is NOT in this list: this stage binds it at `binding = 13` (slot 1),
/// while the shared `InstanceTable.block` bakes `binding 12`, so that one declaration stays hand-written
/// -- see the note in the `.glsl`.
inline constexpr std::array<FBlockSplice, 2> KEmitDepthTargetsFragmentShaderBlocks = {{
	{ KVisBuffer64RoBlockGlsl },
	{ KEmitDepthPushBlockGlsl },
}};

/// @brief `KFragmentShaderBodyPart1.glsl`'s push constant (its cascade uniform block follows later).
inline constexpr std::array<FBlockSplice, 1> KFragmentShaderBodyPart1Blocks = {{
	{ KDrawPushBlockGlsl },
}};

/// @brief The blocks `KDecalCommonGlsl.glsl` declares, in marker order.
inline constexpr std::array<FBlockSplice, 1> KDecalCommonGlslBlocks = {{
	{ KDecalPushBlockGlsl },
}};

/// @brief `KClusteredLightCullShader.glsl`'s grid STORAGE block + counter block (its uniform block follows later).
///
/// The storage block (`ClusteredLightGridBuffer`, `binding 13`) comes FIRST because its marker sits above
/// the counter block's in the literal; the grid's UNIFORM block (`ClusteredLightGrid`, i.e. `uView`) keeps
/// the single-marker splice after this list, exactly where its declaration always sat.
inline constexpr std::array<FBlockSplice, 2> KClusteredLightCullShaderBlocks = {{
	{ KClusteredLightGridBufferBlockGlsl },
	{ KClusteredLightCountersBlockGlsl },
}};

/// @brief `KHzbShader.glsl`'s push constant.
inline constexpr std::array<FBlockSplice, 1> KHzbShaderBlocks = {{
	{ KHzbPushBlockGlsl },
}};

/// @brief `KDepthToColorShader.glsl`'s push constant.
inline constexpr std::array<FBlockSplice, 1> KDepthToColorShaderBlocks = {{
	{ KDepthToColorPushBlockGlsl },
}};

/// @brief `KScatterShader.glsl`'s push constant.
inline constexpr std::array<FBlockSplice, 1> KScatterShaderBlocks = {{
	{ KScatterPushBlockGlsl },
}};

/// @brief `KPackSkinnedPoolShader.glsl`'s SIX storage blocks plus its push constant, in marker order.
///
/// B2b / W4: the GPU skinning pool pack reads the engine skinner's 64 B cache and writes the pool
/// window. Every one of the seven declarations is generated (`Shaders/Blocks/SkinnedPool*.block` +
/// `PackSkinnedPoolPush.block`), so the slots (`12 .. 17`), the access qualifiers and the record
/// strides come from ONE std430 pass each instead of from a hand-written `layout(...) buffer` line --
/// the order below IS the order of the `//@MAHO_UBO_BLOCK@` markers in the `.glsl`.
inline constexpr std::array<FBlockSplice, 7> KPackSkinnedPoolShaderBlocks = {{
	{ KPackSkinnedSrcBlockGlsl },
	{ KPackSkinnedPosBlockGlsl },
	{ KPackSkinnedNormBlockGlsl },
	{ KPackSkinnedTanBlockGlsl },
	{ KPackSkinnedUvBlockGlsl },
	{ KPackSkinnedVisBlockGlsl },
	{ KPackSkinnedPoolPushBlockGlsl },
}};

// The six slots are `KStorageBufferBindingBase + 0..5` == `12 .. 17`, and the push range is not
// descriptor-backed. Pinned HERE (not in the `.glsl`) because a `.block` bakes its binding: a generator
// regression that renumbered one of them would otherwise surface as a validation error at run time.
static_assert(KPackSkinnedSrcBinding == 12u && KPackSkinnedPosBinding == 13u
		&& KPackSkinnedNormBinding == 14u && KPackSkinnedTanBinding == 15u
		&& KPackSkinnedUvBinding == 16u && KPackSkinnedVisBinding == 17u,
	"`GPUDriven.PackSkinnedPool` owns the CONTIGUOUS Set 0 storage slots 0..5 (bindings 12..17)");
static_assert(KPackSkinnedSrcStride_uSkinned == KGpuSkinnedVertexStride,
	"the pool-pack kernel reads the engine skinner's record at its OWN stride: a producer whose "
	"`FGpuSkinnedVertex` grew would otherwise be read 16 bytes out of phase (the .block is the ONE "
	"place that stride is declared for this side)");

/// @brief `KProgrammableRasterShaderBody.glsl`'s 64-bit target, counter block and push constant, in
///        marker order.
///
/// The visibility buffer comes FIRST because its marker sits above the counter block's in the literal
/// (it was the kernel's `binding = 15` declaration, the slot right below the jobs / indices / vertices).
inline constexpr std::array<FBlockSplice, 3> KProgrammableRasterShaderBodyBlocks = {{
	{ KVisBuffer64BlockGlsl },
	{ KRasterCountersBlockGlsl },
	{ KRasterPushBlockGlsl },
}};

/// @brief `KShadingBinShaderBody.glsl`'s storage blocks and push constant, in marker order.
inline constexpr std::array<FBlockSplice, 5> KShadingBinShaderBodyBlocks = {{
	{ KShadingBinsBlockGlsl },
	{ KShadingBinArgsBlockGlsl },
	{ KCompactElementsBlockGlsl },
	{ KBinCountersBlockGlsl },
	{ KShadeBinPushBlockGlsl },
}};

/// @brief `KClusterBatchPushShaderBody.glsl`'s batch buffer and push constant, in marker order.
inline constexpr std::array<FBlockSplice, 2> KClusterBatchPushShaderBodyBlocks = {{
	{ KClusterBatchPushBufferBlockGlsl },
	{ KClusterBatchPushBlockGlsl },
}};

/// @brief `KClusterBatchArgsShaderBody.glsl`'s batch buffer and push constant, in marker order.
inline constexpr std::array<FBlockSplice, 2> KClusterBatchArgsShaderBodyBlocks = {{
	{ KClusterBatchArgsBufferBlockGlsl },
	{ KClusterBatchArgsPushBlockGlsl },
}};

/// @brief `KSwDepthExtractShaderBody.glsl`'s 64-bit visibility read and push constant, in marker order.
inline constexpr std::array<FBlockSplice, 2> KSwDepthExtractShaderBodyBlocks = {{
	{ KVisBuffer64RoBlockGlsl },
	{ KSwDepthPushBlockGlsl },
}};

/// @brief The blocks `KSwRasterShader.glsl` declares, in marker order.
///
/// ONE: the 64-bit target at slot 3 (`binding 15`, the READ/WRITE declaration). The per-view uniform
/// block is spliced AFTER this list -- `BuildSwRasterShaderSource` calls this list first and then the
/// single-marker `SubstituteBlockMarker` for `CullView`, exactly like the other cull-family builders,
/// because this literal also carries the shared `FGPUDrivenCullView` declaration.
inline constexpr std::array<FBlockSplice, 1> KSwRasterShaderBlocks = {{
	{ KVisBuffer64BlockGlsl },
}};

/// @brief `KMegaLightsShaderBody.glsl`'s two storage blocks and push constant, in marker order.
inline constexpr std::array<FBlockSplice, 3> KMegaLightsShaderBodyBlocks = {{
	{ KMegaReservoirTableBlockGlsl },
	{ KMegaCounterTableBlockGlsl },
	{ KMegaLightsPushBlockGlsl },
}};

/// @brief The GPU-scene SCATTER kernel (`local_size_x = 64`: one lane per changed row).
///
/// The steady-state counterpart of a full instance upload: `DeltaTable` holds one 128 B record per row that
/// actually moved this frame (`x` = target row), and this kernel folds each record into the RESIDENT scene.
/// The scene buffer is `GpuOnly`, so the CPU never maps it which is what lets the table live across a
/// level load without a single blocking transfer.
#include "Shaders/KScatterShader.glsl.h"

/// @brief The GPU-SKINNING POOL PACK kernel (`local_size_x = 64`: one lane per skinned vertex).
///
/// The ZERO-BLOCKING tail of the GPU skinning pipeline: it reads the producer's 64 B `FGpuSkinnedVertex`
/// cache (`Render/GpuSkinning.h`), quantizes it with THIS plugin's canonical codec (`QuantizePosition` /
/// `EncodeOctahedralNormal`, mirrored bit for bit) and writes the pool window in place, plus the optional
/// tangent and combined visibility streams. No staging buffer, no readback, no fence: the whole step is
/// one compute pass inside the frame graph, which is what makes a per-frame character pose cost
/// `IRHI::GetBlockingUploadCount() == 0`.
#include "Shaders/KPackSkinnedPoolShader.glsl.h"

/// @brief Depth -> RGBA8 conversion (the bridge from a depth attachment to the HZB input).
///
/// The HZB chain and its readback both work on RGBA8 (`ReadbackTexture` accepts nothing else), while the
/// depth attachment is `D32_SFloat`. This pass samples the depth buffer and writes the Reverse-Z depth value
/// into R, so the pyramid built from it is byte-comparable and the occlusion test reads the SAME encoding.
#include "Shaders/KDepthToColorShader.glsl.h"

/// @brief Phase 2 of the two-phase cull: re-test the DEFERRED set against THIS frame's pyramid.
///
/// Phase 1 tests against the PREVIOUS frame's depth, which is wrong for every instance a camera that moved
/// just revealed. Every instance it rejected was queued; this kernel re-derives that queue (see `main`) and
/// appends whatever is now provably visible back into its bucket's command window, so the second draw
/// replays the accepted set plus these recoveries.
///
/// Why the deferred set is RE-DERIVED from the two pyramids instead of read out of the queue the cull wrote:
/// a queue entry only reaches this kernel if the two dispatches are correctly ordered *and* the command
/// buffer write is visible here, and in this RHI neither is guaranteed between two passes of one frame
/// (they are two command buffers). Re-deriving the predicate -- "the PREVIOUS pyramid occludes it AND the
/// CURRENT one does not" -- is exactly the queue's definition, costs one extra frustum + HZB test per
/// instance, and removes the dependency on that ordering entirely.
#include "Shaders/KPhase2ShaderPrologue.glsl.h"

// -- The ONE Cluster-LOD cut (NM-01) 
//
// This snippet is appended to BOTH cull kernels (`KPhase2Shader` and `KCullShader`) by their builders, so
// the Phase-1 decision and the Phase-2 re-test that re-derives it can never disagree. It used to be three
// verbatim copies (the two kernels plus the CPU twin in `GPUDrivenModule.cpp`); the CPU twin now calls the
// header-only `Maho::EvaluateClusterLodCutSingleDenom`, which is the same arithmetic.
//
// ## The defect this replaces
//
// The two halves of the cut used to be scaled by DIFFERENT projection factors: `SelfError` by the cluster's
// own sphere and `ParentError` by the parent group's joint sphere. Writing them `K_L` and `K_P`, a cluster
// survived iff `SelfError * K_L <= T < ParentError * K_P`, and along one root-to-leaf path that leaves a
// band `[ParentError * K_L, ParentError * K_P)` where the children have already dropped out and the parent
// has not entered yet -- a parent/child DOUBLE-DRAW band, i.e. z-fighting speckle and wasted bandwidth
// exactly where the LOD transition happens (NM-01, P0).
//
// ## The fix: ONE denominator
//
// Both halves are scaled by the SAME `K`, so the predicate becomes `SelfError * K <= T < ParentError * K`:
// the proven scalar cut (`SelfError <= T < ParentError` is a complete, non-overlapping partition) with
// `T / K` substituted for `T`. For the partition to hold ACROSS adjacent levels we additionally need `K` to
// be constant along the path: `ParentError(C) * K_C == SelfError(P) * K_P` only when `K_C == K_P`, and since
// siblings and ancestors are connected through the DAG, one `K` per connected component is the only
// invariant choice. `Range.ParentBounds` is therefore the DAG-COMPONENT joint sphere --
// `RegisterNanoMesh` / `RegisterStreamingNanoMesh` write the SAME sphere into every cluster range of one
// asset -- so `K` is a per-instance scalar and the cut is exactly the builder's cut. `LocalBounds` stays
// per-cluster because the per-instance CULL bound needs it (`AppendNanoMeshInstances`).
//
// ## Root / missing-bounds fallback
//
//   * A top-level cluster carries `ParentError == 1e30`; its coarse half short-circuits to `1e30 > T`, so
//     the root of every path is kept for ANY budget and the cut can never collapse to nothing.
//   * A range whose shared sphere is missing (`ParentBounds.w <= 0`, only reachable for a hand-authored
//     range: registration always writes a positive sphere) falls back to the cluster's own sphere, which
//     keeps `K` finite and keeps BOTH halves on the same denominator.
//
// `ProjScale = cot(fovY / 2)` is read back out of the view-projection (`abs(uViewProj[1][1])`, floored at
// 0.1 for a degenerate matrix); the distance is measured to the sphere's NEAR surface and clamped to 1 mm
// so a camera INSIDE the sphere cannot divide by zero; `MaxScale` is the largest basis-vector length of the
// instance matrix, so a scaled object's error scales with its pixels.
#include "Shaders/KClusterLodCutGlsl.glsl.h"

/// @brief The ONE shared hierarchical-Z occlusion test (NM-13), appended to BOTH cull kernels.
///
/// WHAT WAS WRONG
///   `OccludedByPyramid` existed as TWO verbatim copies (the Phase-1 cull and the Phase-2 re-test). A
///   recovery must agree with the rejection it re-tests, so two copies is one edit away from a pair of
///   kernels that disagree about a pixel. It is now ONE literal: `BuildCullShaderSource` and
///   `BuildPhase2ShaderSource` both append it, exactly like `KClusterLodCutGlsl`.
///
/// WHAT IT ADDS (NM-13: the exact sphere footprint)
///   The legacy bound is the projected 8-corner AABB of the instance's BOX, which is strictly larger than
///   the SPHERE the cull actually tests. A larger rectangle samples occluders that are farther away, so
///   `Near16 < MinOccluder` fails more often and more clusters survive than provably need to. The precise
///   path projects the sphere's exact silhouette (Mara & Morgan 2013, `NaniteHZBCull.ush:565-595`) and picks
///   the HZB mip with `findMSB` (`:40-69`, a full-rate instruction instead of a quarter-rate `log2`).
///
///   It can only reject MORE clusters, and only ones whose whole footprint is behind its occluders, so the
///   visible image is unchanged -- which is exactly what makes it safe to leave ON by default.
///
/// The switch is `uLod.w` bit 1 (`Wave3CullPrecise`); with it clear the legacy 8-corner rectangle runs, so a
/// regression can A/B the two paths on the same scene and compare pixels.
#include "Shaders/KSphereProjectionGlsl.glsl.h"

/// @brief The conservative HZB occlusion test + the NM-10 normal-cone test (second half of the shared block).
///
/// Split from `KSphereProjectionGlsl` on purpose: each raw string must stay far below MSVC's C2026 limit
/// (16 KiB), and the project's own red line is 12,000 characters per literal. The two literals are always
/// concatenated in order by BOTH builders, so the split is invisible to the shader.
#include "Shaders/KOccludedByPyramidGlsl.glsl.h"

/// @brief The half of the Phase-2 kernel that follows the shared Cluster-LOD snippet (HZB + `main`).
#include "Shaders/KPhase2ShaderEpilogue.glsl.h"

/// @brief Assembles the Phase-2 kernel: its prologue, the ONE shared Cluster-LOD cut, then the rest.
///
/// @note **DIAGNOSTIC-ONLY**: this is the PRE-F2 assembly of the very same program, kept verbatim as the
///       oracle `BuildPhase2ShaderSource` (the production, desc-driven path) is reconciled against by
///       `Samples/Sandbox`'s `B7_GPUDrivenCoreTests.h`. Removal criterion: the batch that deletes the
///       `//@MAHO_UBO_BLOCK@` marker lines (and with them `SpliceBlockMarkers` /
///       `SubstituteBlockMarker`) removes this function in the same edit.
[[nodiscard]] inline std::string BuildPhase2ShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KPhase2ShaderPrologue.size() + KClusterLodCutGlsl.size()
		+ KSphereProjectionGlsl.size() + KOccludedByPyramidGlsl.size()
		+ KPhase2ShaderEpilogue.size() + std::string_view{ KCullViewBlockGlsl }.size() + 96u);
	Source.append(KPhase2ShaderPrologue);
	// The THREE storage blocks the prologue declares (instance table, mesh ranges, command list), in the
	// order its markers appear. They are spliced BEFORE the per-view block because they sit above it in the
	// literal, and `SubstituteBlockMarker` consumes the FIRST remaining marker.
	SpliceBlockMarkers(Source, KPhase2ShaderPrologueBlocks);
	// The per-view block, spliced at the marker the prologue leaves where its hand-written declaration used
	// to sit. Slot 0 is the ONE `FGPUDrivenCullView` upload the whole cull family binds (`VK_WHOLE_SIZE`).
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	Source.append(KClusterLodCutGlsl);
	Source.append(KSphereProjectionGlsl);
	Source.append(KOccludedByPyramidGlsl);
	Source.append(KPhase2ShaderEpilogue);
	return Source;
}

/// @brief The HZB downsample kernel: one level per dispatch, 2x2 MIN, clamp-to-edge on odd extents.
///
/// Mirrors `Hzb::BuildPyramid` exactly -- Reverse-Z means the parent is the MINIMUM (farthest) child, and a
/// partially covered block IGNORES its missing children (clamp-to-edge) instead of treating them as `0.0`,
/// which would saturate every odd level (all-far) and silently disable culling there. RGBA8 with the value
/// in R is deliberate: `ReadbackTexture` only accepts RGBA8, and that is what lets the regression compare
/// this kernel against the CPU reference.
#include "Shaders/KHzbShader.glsl.h"

/// @brief The per-instance cull kernel (`local_size_x = 64`: one lane per instance).
///
/// Contract: an instance whose `MeshRange` is the invalid sentinel or out of range is SKIPPED (never drawn
/// with a stale range). A non-positive `Bounds.w` disables the frustum test for that instance (it is kept),
/// which is the safe default for a caller that published no bound. A kept instance claims a command slot
/// with `atomicAdd` and writes the five words of a `VkDrawIndexedIndirectCommand` verbatim, so the host
/// uploads nothing per object.
#include "Shaders/KCullShaderPrologue.glsl.h"

/// @brief The half of the per-instance cull kernel that follows the shared Cluster-LOD snippet.
#include "Shaders/KCullShaderEpilogue.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// F2 PILOT -- `GPUDriven.Cull` as a `FShaderProgramDesc` (batch B2)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// ONE program migrates in this batch, and `GPUDriven.Cull` is the pilot because it has the typical shape
// of the other 46 builders: ONE literal that declares five parameter blocks, plus three shared fragments
// appended after it. What the migration proves is that the program is now DATA and that the renderer's
// own `AssembleShaderProgram` (`Render/ShaderProgramDesc.h`) is the only place that decides how the bytes
// are laid out:
//
//   * the `#version` line is ONE `Preamble` part, so no caller can emit a second one;
//   * the three shared fragments (`KClusterLodCutGlsl` / `KSphereProjectionGlsl` /
//     `KOccludedByPyramidGlsl`) are `SourceText` parts, so a second copy of the same literal is rejected
//     by IDENTITY -- never by parsing the text;
//   * the five generated blocks are `BlockDeclaration` parts AT THEIR POSITION, the position that used to
//     be found with `Source.find("//@MAHO_UBO_BLOCK@")`. The per-view `CullView` block is the `std140`
//     form and therefore carries the `Binding` token `"0"`, which is what makes the assembler emit the
//     `#undef GD_UBO_BINDING` / `#define GD_UBO_BINDING 0` pair; the four storage blocks carry a literal
//     `binding` inside their generated text and leave `Binding` empty.
//
// BYTE-IDENTICAL: `BuildCullShaderSourceLegacy()` below is the pre-F2 body kept VERBATIM and marked
// DIAGNOSTIC-ONLY (it has no production caller and is deleted next batch). `Samples/Sandbox`'s
// `B2_ShaderProgramDescTests.h` assembles the program BOTH ways and asserts the two strings -- and their
// SHA-256 digests -- are equal, so this refactor is proven to change no shader text at all.
//
// TRANSITIONAL BOUNDARY (the ONLY one, and it dies with the markers): a `.glsl` still leaves a
// `//@MAHO_UBO_BLOCK@` line where each generated declaration used to sit, and this batch may not edit any
// `.glsl`. `MakeMarkedProgramParts` therefore converts `(literal, block list, trailing fragments)` into
// the typed parts ONCE, at COMPILE time: the conversion is `constexpr`, its marker count is
// `static_assert`ed next to the desc, and its result is a static table of `FShaderProgramPart`. From then
// on NOTHING searches anything -- the assembler walks the table. When the batch migration deletes the
// marker lines and splits each literal at those positions, this helper loses its last caller and the desc
// becomes a flat initializer list: no consumer of `AssembleShaderProgram`, and no line of this desc's
// meaning, changes.

/// @brief Converts a marker-carrying literal + its generated blocks into typed program parts (see above).
///
/// PART ORDER (which IS the byte order):
/// `[Preamble = the literal's #version line]`, `[SourceText = the rest of the literal's head]`, then for
/// every block `[BlockDeclaration][SourceText = the text from this marker to the next one]`, then the
/// literal's own tail, then `Fragments` verbatim.
///
/// The part count is `2 * BlockCount + 2 + FragmentCount`, which is exactly the array size below, so the
/// cursor arithmetic is a compile-time identity. The `#version` split is deliberate: the `Preamble`'s
/// responsibility is the version banner, so it must not swallow the first fragment's code.
/// @param Literal    the `.glsl` literal (must start with `#version`, like every kernel in this header).
/// @param Blocks     the generated blocks, IN MARKER ORDER.
/// @param Fragments  the fragments appended after the literal, in append order.
template <std::size_t BlockCount, std::size_t FragmentCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 2u * BlockCount + 2u + FragmentCount>
MakeMarkedProgramParts(std::string_view Literal, const std::array<FBlockSplice, BlockCount>& Blocks,
	const std::array<std::string_view, FragmentCount>& Fragments) noexcept
{
	std::array<FShaderProgramPart, 2u * BlockCount + 2u + FragmentCount> Parts{};
	std::size_t Cursor = 0u;

	// (1) The PREAMBLE: `#version 450\n` and nothing else.
	const std::size_t FirstBreak = Literal.find('\n');
	const std::string_view VersionLine =
		(FirstBreak == std::string_view::npos) ? Literal : Literal.substr(0u, FirstBreak + 1u);
	Parts[Cursor++] = PreamblePart(VersionLine);

	// (2) The rest of the head, then every block at the position its marker occupies.
	std::size_t SegmentBegin = VersionLine.size();
	std::size_t SearchFrom   = VersionLine.size();
	for (const FBlockSplice& Block : Blocks)
	{
		const std::size_t Found = Literal.find(KUboBlockMarker, SearchFrom);
		// Unreachable: `CountBlockMarkers(Literal) == Blocks.size()` is asserted next to the desc. It is
		// clamped instead of left to underflow so a counting mistake cannot become an out-of-range slice.
		const std::size_t MarkerAt = (Found == std::string_view::npos) ? Literal.size() : Found;
		const std::size_t SliceEnd = (MarkerAt > SegmentBegin) ? MarkerAt : SegmentBegin;
		Parts[Cursor++] = SourcePart(Literal.substr(SegmentBegin, SliceEnd - SegmentBegin));
		Parts[Cursor++] = BlockPart(Block.Glsl, Block.Binding);
		SegmentBegin    = (MarkerAt >= Literal.size()) ? Literal.size() : MarkerAt + KUboBlockMarker.size();
		SearchFrom      = SegmentBegin;
	}

	// (3) The literal's tail, then the fragments appended after the literal.
	Parts[Cursor++] = SourcePart(Literal.substr(SegmentBegin));
	for (const std::string_view Fragment : Fragments)
	{
		Parts[Cursor++] = SourcePart(Fragment);
	}
	return Parts;
}

/// @brief The five parameter blocks of `GPUDriven.Cull`, where their declarations sit.
///
/// The first four are the literal's own storage blocks (`InstanceTable` 12 / `MeshRanges` 13 /
/// `DrawCommands` 14 / `DrawCount` 15, each with a LITERAL `binding` inside its generated text). The fifth
/// is the per-view `std140` block (`FGPUDrivenCullView`, 256 B) at descriptor slot `0`, whose declaration
/// the pre-F2 path spliced with `SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl)` -- i.e. with the
/// `Binding` token `"0"`.
inline constexpr std::array<FBlockSplice, 5> KCullProgramBlocks = { {
	KCullShaderPrologueBlocks[0],
	KCullShaderPrologueBlocks[1],
	KCullShaderPrologueBlocks[2],
	KCullShaderPrologueBlocks[3],
	{ KCullViewBlockGlsl, "0" },
} };

/// @brief The fragments appended after the cull literal, in append order.
inline constexpr std::array<std::string_view, 4> KCullProgramFragments = { {
	KClusterLodCutGlsl,
	KSphereProjectionGlsl,
	KOccludedByPyramidGlsl,
	KCullShaderEpilogue,
} };

/// @brief The parts of `GPUDriven.Cull`, in the exact byte order the program is compiled in.
inline constexpr auto KCullProgramParts =
	MakeMarkedProgramParts(KCullShaderPrologue, KCullProgramBlocks, KCullProgramFragments);

/// @brief THE description of the `GPUDriven.Cull` compute program (the pipeline's `DebugName` matches).
inline constexpr FShaderProgramDesc KCullProgramDesc = {
	"GPUDriven.Cull",
	EShaderStageType::Compute,
	KCullProgramParts,
};

// The marker count is a BUILD-time fact of the literal, so a `.glsl` that lost a marker (or gained one)
// fails here instead of splicing a block into the wrong place.
static_assert(CountBlockMarkers(KCullShaderPrologue) == KCullProgramBlocks.size(),
	"the cull prologue must carry EXACTLY one '//@MAHO_UBO_BLOCK@' marker per generated block of "
	"`KCullProgramBlocks`: a missing one means the .glsl lost the position of a declaration, an extra one "
	"means an ambiguous position -- and this batch's only transitional assumption is that the two counts "
	"are equal");
// The desc itself must satisfy the assembly contract AT BUILD TIME: one `#version` in the `Preamble`, the
// preamble first, no duplicated shared fragment, no binding on a non-block part.
static_assert(CheckShaderProgramDesc(KCullProgramDesc).IsLegal(),
	"`KCullProgramDesc` must satisfy the F2 assembly contract (Render/ShaderProgramDesc.h): exactly one "
	"`Preamble` carrying the ONE `#version` line, first; every `BlockDeclaration` carrying text; no "
	"fragment spliced twice");
static_assert(KCullProgramParts.size() == 2u * KCullProgramBlocks.size() + 2u + KCullProgramFragments.size(),
	"the cull program's part table must be [preamble][head][block][slice]... [tail][fragments]: the part "
	"count is what proves no text and no block was dropped while the desc replaced the append sequence");

/// @brief Assembles the cull kernel: its description, through the renderer's ONE assembler (F2).
///
/// The kernel is `[prologue with its five GENERATED blocks] + [the ONE shared Cluster-LOD cut] + [the
/// sphere-projection / HZB-occlusion halves] + [the epilogue]` -- the same bytes as before F2, now
/// expressed as `KCullProgramDesc` instead of an ad-hoc sequence of `append` calls.
///
/// The Cluster-LOD snippet is CONCATENATED rather than copied, exactly like `KSpatialBvhGlsl` in the TLAS
/// traversal: `KClusterLodCutGlsl` is the single source of truth for the NM-01 arithmetic, so the Phase-1
/// cull and the Phase-2 re-test can never drift into two different opinions about which cluster is drawn.
[[nodiscard]] inline std::string BuildCullShaderSource()
{
	return AssembleShaderProgram(KCullProgramDesc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 assembly of `GPUDriven.Cull`, kept verbatim as the oracle of
///        the byte-level reconciliation and DELETED in the next batch.
///
/// It is not a production path: nothing in `GPUDriven.dll` or `Samples/Sandbox`'s release run calls it,
/// and as an `inline` function in a private header it costs the shipped binary nothing. Its ONLY caller is
/// `Samples/Sandbox`'s `B2_ShaderProgramDescTests.h`, which asserts that `BuildCullShaderSource()` and
/// this function produce the SAME bytes (and the same SHA-256 digest), i.e. that migrating the program to
/// the description changed no shader text.
///
/// Why keep the old code instead of rebuilding it inside the test: the oracle then IS the code it
/// replaces, so the comparison cannot be weakened by a later edit on one side only, and next batch deletes
/// one function instead of transcribing it.
///
/// @note DIAGNOSTIC-ONLY. Removal criterion: the batch migration of the remaining 46 builders (or any
///       round after this one) deletes this function together with the marker constants it uses.
[[nodiscard]] inline std::string BuildCullShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KCullShaderPrologue.size() + KClusterLodCutGlsl.size()
		+ KSphereProjectionGlsl.size() + KOccludedByPyramidGlsl.size()
		+ KCullShaderEpilogue.size() + std::string_view{ KCullViewBlockGlsl }.size() + 96u);
	Source.append(KCullShaderPrologue);
	// The THREE storage blocks the prologue declares, in marker order, BEFORE the per-view block below (they
	// sit above it in the literal, and the single-marker splice consumes the first remaining marker).
	SpliceBlockMarkers(Source, KCullShaderPrologueBlocks);
	// The per-view block, spliced at the marker the prologue leaves where its hand-written declaration used
	// to sit (slot 0). `FGPUDrivenCullView` is 256 B and the descriptor range is the whole buffer, so the
	// declaration can grow with the `.block` without a second binding.
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	Source.append(KClusterLodCutGlsl);
	Source.append(KSphereProjectionGlsl);
	Source.append(KOccludedByPyramidGlsl);
	Source.append(KCullShaderEpilogue);
	return Source;
}

/// @brief The `#version` + optional stream `#define`s of the DEFAULT vertex stage (always the first line).
///
/// The default body is assembled as `KVertexShaderHeader + [#define ...] + KVertexShaderBody`, exactly like
/// the fragment stage: `#version 450` must be the first token (glslang rejects anything before it), so the
/// header is its own literal and no caller can prepend to it. The two optional defines are what turn the
/// stream SET into a shader variant:
///   - `GD_VERTEX_TANGENT` declares `location = 3` (`vec4`), bound when the pool's geometry carries a
///     tangent element (`GetVertexAttributeLocation(Tangent) == 3`);
///   - `GD_VERTEX_COLOR` declares `location = 5` (`vec4`), bound when the geometry carries a colour
///     element, and forwards it to the fragment stage which MULTIPLIES it into the lit result -- that is
///     the only way a readback can prove the vertex-colour stream really reached the shader.
#include "Shaders/KVertexShaderHeader.glsl.h"

/// @brief The DEFAULT vertex body: instance transform + the quantized position / normal / UV decode.
///
/// This is the whole point of the pipeline: no per-object uniform, no per-object push constant, no
/// per-object bind. The same attributes + one storage buffer serve every draw the cull pass emits.
#include "Shaders/KVertexShaderBody.glsl.h"

/// @brief The POSITION-ONLY vertex stage (depth prepass / shadow map): ONE stream, 8 B per vertex.
///
/// It declares exactly one input (`location = 0`) and writes exactly `gl_Position`: no normal, no UV, no
/// tangent, no colour. The pipeline it feeds owns NO colour attachment and NO fragment stage at all, so a
/// depth-only pass pays for one 8 B/vertex stream and one depth write instead of five streams and a
/// fragment shader. The instance transform / range decode are the SAME arithmetic as the default body --
/// an object drawn by the prepass lands at exactly the depth the opaque pass would have written.
#include "Shaders/KVertexShaderPositionOnly.glsl.h"

/// @brief The fragment stage's FIXED body: one Lambert term, the instance tint and the material table.
///
/// Kept separate from its header because the bindless variant needs `#extension` / `#define` lines that are
/// ONLY legal AFTER `#version` (glslang rejects a `#version` that is not the first token, and rejects an
/// `#extension` that follows a non-preprocessor token). `CreatePipelines` assembles
/// `header + body` per device, so both variants share this one copy of the shading model.
///
/// The material table (P2.1a/P2.1b/3A-3): one 112 B record per registered material, matching
/// `FGPUDrivenMaterialGpu` byte for byte -- `AlbedoSlot` in particular is a `uint`, never a float component.
/// @note With Stage 3 the body grew past MSVC's **16383-character single-string-literal** limit (the classic
///       16 KiB preprocessor cap, reported as `C2026`), so it ships as THREE adjacent `string_view` facts
///       that `BuildFragmentShaderSource` appends IN ORDER. The split points are arbitrary GLSL text
///       boundaries -- the three pieces are concatenated verbatim into one source string before
///       `glslang` ever sees them, so no `#ifdef` below is split across a piece in a way that matters.
/// @brief The UNIFIED multi-scatter GGX + Burley BRDF (Wave 3 / W3.2, closes **M07**), at file scope.
///
/// Appended by `BuildFragmentShaderSource` BEFORE `KFragmentShaderBodyPart1` and by
/// `BuildVgClosedLoopShader`'s MegaLights sibling before its compute body, so ONE GLSL implementation of the
/// physics serves the fragment stage AND the stochastic light sampler. It is the literal twin of
/// `Public/GPUDriven/UnifiedBrdf.h` (`EvaluateUnifiedBrdfTerms`), and the acceptance suite proves that by
/// running this exact code on the device and diffing it against the CPU reference.
///
/// What it adds to the shipped 3A branch:
///   * `KDBrdfGgxDirectionalAlbedo` 閳?the single-scatter directional albedo `E(NoV, Roughness)`, a 28-coefficient
///     tensor polynomial fitted to a numerically measured table (max 0.65 % relative error over the legal
///     domain, `[0.996, 1.004]` white-furnace closure 閳?both re-derived by the acceptance suite);
///   * `KDBrdfMultiScatterWeight` 閳?Turquin's `W = 1 + F0 (1 - E) / E` (UE
///     `ShadingEnergyConservationTemplate.ush:57`), the SAME expression `MaterialShadersCommon.h` ships, so the
///     two plugins stop reading two different BRDFs for the same surface;
///   * `KDBrdfBurleyAlbedo` 閳?the EXACT closed-form directional albedo of Burley's diffuse lobe, which is what
///     lets the diffuse path be normalised to unit albedo (Burley alone gains up to 35 % at grazing);
///   * `KDBrdfBurleyLobe` 閳?UE's `Diffuse_Burley` (`BRDF.ush:183-189`), verbatim;
///   * `KDEvaluateUnifiedBrdfTerms` / `KDEvaluateUnifiedBrdf` 閳?the one entry point.
///
/// Names are `KDBrdf*`-prefixed so the snippet can be concatenated ahead of a source that already declares
/// `KGDPi` / `GDDistributionGGX` without redeclaring anything.
#include "Shaders/KUnifiedBrdfGlsl.glsl.h"

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// THE CAPSULE LIGHT MODEL -- the ONE definition every local-light arm compiles against
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// UE's non-rect local light is a CAPSULE (`FCapsuleLight`, `Engine/Shaders/Private/DeferredLightingCommon.ush
// :314-324`): `Capsule.Length = SourceLength`, `Capsule.Radius = SourceRadius`, and
// `Capsule.LightPos[0/1] = ToLight -/+ 0.5 * Length * Tangent` (`:321-322`). Two formulas come out of it, and
// both are ported VERBATIM below:
//
//   1. the distance falloff    -- `CapsuleLightIntegrate.ush:14-35` (`IntegrateLight`);
//   2. the cosine + terminator -- `:51-73` (`CreateCapsuleIntegrateContext`).
//
// The `1` of `1 / (d^2 + 1)` is `Capsule.DistBiasSqr` (`DeferredLightingCommon.ush:320`): a dimensional
// sentinel that keeps the falloff finite as `d -> 0` -- `:512`'s own comment, "Sphere falloff (technically
// just 1/d2 but this avoids inf)". It is NOT the emitter radius: putting `SourceRadius^2` in that denominator
// makes a lamp's delivered energy drift with the authored fixture size, which UE's model never does.
//
// WHY A SHARED LITERAL: the three arms that evaluate a local light are armed by DIFFERENT defines -- the
// opaque path by `GD_CLUSTERED_LIGHTS` (inside `KFragmentShaderBodyPart2`), the decal by
// `GD_DECAL_LOCAL_LIGHTS` (inside `KDecalFragmentBodyLighting`, a SEPARATE source), and MegaLights by its own
// kernel (a THIRD source) -- so a copy inside any one of them is invisible to the other two. All three
// builders append THIS literal (`BuildFragmentShaderSource`, `BuildDecalFragmentSource`,
// `BuildMegaLightsShader`), so the three stages compile one definition and cannot drift.
#include "Shaders/KCapsuleLightCommonGlsl.glsl.h"

#include "Shaders/KFragmentShaderBodyPart1.glsl.h"

// -- Fragment body, piece 1c: the W3-R3 reflection-probe radiance function -------------------------
//
// Spliced right after piece 1 (which ends with the environment block this function reads) and BEFORE the
// BRDF helpers, purely because MSVC rejects a single raw literal past 16383 characters (`C2026`): the split
// is a plain string join, so the source `glslang` receives is byte-identical to the unsplit text.
#include "Shaders/KFragmentShaderBodyPart1ReflectionProbe.glsl.h"

// -- Fragment body, piece 1d: the Cook-Torrance GGX micro-facet BRDF (the industrial PBR reference) --------
//
// Another pure `C2026` split point: MSVC caps ONE raw literal at 16383 characters, so the environment block
// (piece 1), its probe function (piece 1c) and these six helpers (piece 1d) ship as three literals the build
// concatenates into ONE source. Nothing here declares a binding, a uniform, or an `#ifdef` boundary.
#include "Shaders/KFragmentShaderBodyPart1Brdf.glsl.h"

// -- Fragment body, piece 1b: the W0.2 SurfaceCache + L2 sky SH indirect channel 
//
// Spliced BETWEEN piece 1 and piece 2 on purpose: piece 1 opens the `#ifdef GD_ENVIRONMENT` region that
// piece 2 closes, and this block needs `pc` (the view push constants) and the environment convention --
// while the shading ladder in piece 3 needs the helpers declared BEFORE `main()` starts using them.
//
// `GD_SURFACE_CACHE_GI` is emitted by `BuildFragmentShaderSource` only when the view really publishes a
// usable `FGPUDrivenSurfaceCacheGiDesc` (cards + per-object table + both atlases + a sane SH), so a plain
// frame compiles EXACTLY the pre-W0.2 source: the `#ifdef` has no `#else` side effects.
//
// The two sampler bindings are emitted as macros (`GD_GI_TEX_BINDING`), derived by the CPU from the same
// rule `BuildFragmentShaderSource` uses for `GD_UBO_BINDING`: the CSM atlas owns sampled slot 0
// (`binding = 4`) when a cascade block is present, so the two GI textures follow it as slots 1 / 2
// (`binding = 5 / 6`) -- or take slots 0 / 1 when the view is unshadowed.
#include "Shaders/KFragmentShaderBodyPart1SurfaceCacheGi.glsl.h"
#include "Shaders/KFragmentShaderBodyPart2.glsl.h"

/// @brief The froxel grid declarations + helpers (`GD_FROXEL_LIGHT_GRID`), spliced right before `main()`.
///
/// Must sit at FILE SCOPE (before `void main()`), never inside `main()`! Placing a `layout(set=0, binding=16)
/// readonly buffer ...` inside `main()` is a GLSL syntax error (`'buffer' : not allowed in nested scope`).
#include "Shaders/KFragmentShaderBodyPart2FroxelGrid.glsl.h"

// -- Fragment body, piece 3 of 5 (the 3A HDR shading-model branch) 
//
// Why the body is now FIVE literals instead of three: the 3A branch grew from ONE GGX ladder into SEVEN
// shading models (physical PBR / stylised toon / subsurface foliage / water / translucent glass / unlit /
// custom-lighting fallback) plus the alpha clip, the UV tiling and the directional micro-occlusion term, and
// a single literal past 16383 characters is an MSVC `C2026` hard error. The split points are arbitrary GLSL
// statement boundaries INSIDE one `main()` -- the pieces are concatenated verbatim before `glslang` ever sees
// them, so no `#ifdef` is split in a way that changes meaning.

// -- W3-R3: the VoxelSDF DFAO clipmap samplers + the bounded cone trace (FILE SCOPE, before `main()`) --
//
// Spliced between the froxel-grid block and the shading ladder: it declares `sampler3D`s (which may only
// live at file scope, exactly like the froxel grid's `buffer`), it needs `uEnv` (declared in piece 1) and
// `GDSkyVisibility`'s region, and the ladder in piece 3 is its only caller.
//
// WHAT IT IS: `Plugins/Rendering/VoxelSDF`'s clipmap, addressed with the MECHANISM's own toroidal rule and traced with
// a bounded cone ladder to answer "how much of the sky reaches this point". It is the real DFAO the execution
// plan asks for, and it replaces a physically wrong shortcut: the sky term used to be multiplied by the
// SUN's cascade factor (`GDSkyVisibility(Shadow)`), which makes a wall corner exactly as sky-lit as the open
// aisle beside it -- an interior's whole contact darkening had to be faked, and the fakes are what a
// reviewer sees as "flat".
//
// DELIBERATE DIFFERENCES from `KVoxelSdfTraceGlsl` (all of them performance, none of them semantics):
//   * NEAREST taps instead of 8-tap wrap-aware trilinear: a cone STEP only needs a bound, and the fragment
//     stage pays for every tap. The default is 6 cones x 6 steps = 36 fetches; UE's full 9 x 10 trilinear
//     configuration is 720 and would not fit a forward pixel budget.
//   * the cone directions, the equal-solid-angle half angle, the quadratic `t_i = S ((e i)^2 + 1)` ladder and
//     the weighted `W *= 0.5` accumulation are UE's own (`DistanceFieldAmbientOcclusion.cpp:189-200`,
//     `DistanceFieldAOShared.ush:36-39`, `GlobalDistanceFieldShared.ush:378-394`), unchanged.
//   * the cascade a query lands in is the FINEST ring whose box covers the point (a ring only answers for the
//     volume it covers), which is UE's `ComputeGlobalDistanceFieldClipmapIndex` rule for a near-field query.
#include "Shaders/KFragmentShaderBodyVoxelSdfAo.glsl.h"

/// @brief The 3A HDR branch: the surface stage + the seven shading models + local lights + fog.
#include "Shaders/KFragmentShaderBodyPart3.glsl.h"

// -- Fragment body, piece 3b: the seven shading arms (the rest of the 3A ladder) --------------------------
//
// The same `C2026` split point as pieces 1c / 1d: the surface stage above plus seven shading models is more
// than one literal may hold. The concatenation order is piece 3 then this one, so the split lands between two
// statements of one `main()` and the text `glslang` sees is unchanged.
#include "Shaders/KFragmentShaderBodyPart3Arms.glsl.h"

// -- Fragment body, piece 3b of 5 (the foliage / water / DefaultLit arm of the same `main()`) 
//
// Split out of piece 3a PURELY because a single MSVC string literal is capped at 16 383 BYTES (C2026) and
// the 3A branch's comments use multi-byte box-drawing characters. The split point is an `else if` of the
// shading-model ladder, and the pieces are concatenated verbatim before `glslang` sees them, so the source
// is byte-identical to the single literal it came from.
#include "Shaders/KFragmentShaderBodyPart3Foliage.glsl.h"

// -- Fragment body, piece 4 of 5 (this frame's LOCAL lights + emission + fog + the colour write) 
//
// Split out of piece 3 purely to stay under MSVC's 16383-character single-literal cap: the split point is
// a blank line between two statements of the same `main()`, so the concatenation is byte-identical to the
// single source it came from.

/// @brief The local-light loop, the emissive add and the height fog of the 3A branch.
#include "Shaders/KFragmentShaderBodyPart4.glsl.h"

// -- Fragment body, piece 5 of 5 (the two NON-environment fallbacks + the closing brace) 
//
// These two branches are the compile-time fallbacks of the `#ifdef GD_LINEAR_OUTPUT` / `#ifdef
// GD_ENVIRONMENT` ladder that opened in piece 1 and piece 3. They are kept VERBATIM so a caller that
// publishes `bLinearOutput` WITHOUT an environment block (the pre-3A linear path) or a caller on the
// legacy `[0, 1]`-encoded path gets exactly the pixels it always got -- every existing demo is graded on
// them, and no shading-model dispatch is allowed to reach them.

/// @brief The pre-3A linear + legacy encoded branches and the end of `main()`.
#include "Shaders/KFragmentShaderBodyPart5.glsl.h"

// 閳光偓閳光偓 Wave 2A / S1..S7: the virtual-shadow-map variant's fragment half 閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓
//
// Split points (MSVC C2026, the 16 383-character single-literal cap):
//   * the mechanism's own consumer snippet `Maho::KVsmSamplingGlsl` 閳?the page-table SSBO at `binding = 19`,
//     `VsmSampleVirtualShadowMap`, `VsmSampleShadowSingleTap`, `VsmSmrtTrace`, `VsmEvaluateSoftShadow` 閳?is a
//     RUNTIME `std::string` (`VsmShaders.h`), so it cannot be a literal here and `BuildFragmentShaderSource`
//     appends it immediately before this block;
//   * THIS literal is the GPUDriven-specific half: the sampled physical pool, the clipmap level ladder and the
//     three entry points piece 1 declared (`GDVsmShadowFactor` / `GDVsmAmbientLift` /
//     `GDVsmLocalLightShadow`). The uniform block itself is NO LONGER in it: it is the generated
//     `KVsmBlockGlsl` (`Shaders/Blocks/VsmBlock.block`), spliced at this literal's `//@MAHO_UBO_BLOCK@`
//     marker by `BuildFragmentShaderSource`, exactly where the hand-written declaration used to sit.
//
// Everything below is pure additive: with `GD_VIRTUAL_SHADOW_MAP` undefined the whole block is not even in
// the source, so every pre-existing variant compiles byte-for-byte the bytes it always compiled.

/// @brief The VSM variant's helpers over the GENERATED `VsmBlock` plus the sampled physical pool.
///
/// The block declaration itself comes from `Shaders/Blocks/VsmBlock.block`; this literal only carries the
/// `//@MAHO_UBO_BLOCK@` marker (`GD_VSM_POOL_BINDING` and `uVsmPool` are a sampled image, so they are not
/// part of the block and stay here).
#include "Shaders/KFragmentShaderBodyVsm.glsl.h"

/// @brief The non-bindless fragment source (a `Desktop` device without descriptor indexing).
///
/// `#version 450` is the FIRST line by construction: the header is a separate literal, so no caller can
/// prepend anything to it.
#include "Shaders/KFragmentShaderHeaderPlain.glsl.h"
/// @brief The Set 1 bindless header: `#version` first, then the extension, then the runtime sampler array.
///
/// The `GL_EXT_nonuniform_qualifier` extension is REQUIRED here because `uAlbedo[]` is a runtime-sized
/// descriptor array (`RuntimeDescriptorArray`, SPIR-V 1.5). Nothing sniffs this text: the SPIR-V target is
/// the DEVICE's shader platform, resolved once per compile
/// (`Plugins/Rendering/ShaderProgramCompiler/Private/ShaderCompilerBackend.h`: the backend takes `EShaderPlatformType`,
/// `Vulkan12` -> the SPIR-V 1.5 environment), so a bindless variant is only ever built for a device whose
/// `bBindless` capability is true and it compiles for that device directly — there is no retry at a newer
/// target and no `ShaderCompiler::UsesDescriptorIndexing` (that symbol does not exist).
#include "Shaders/KFragmentShaderHeaderBindless.glsl.h"

// =============
// NANITE-TERMINAL VISIBILITY BUFFER (Pass 1: rasterize, Pass 2: full-screen resolve)
// =============

/// @brief Pass 1's VERTEX stage: the `PositionOnly` 8 B stream, the instance transform, nothing else.
///
/// This is the whole thesis of a visibility buffer: rasterization writes TWO integers and no material,
/// texture or lighting term ever runs per fragment. The vertex stage is the SAME dequantization the forward
/// pass uses (`Min + unorm16 * Extent`, then `Model`, then `ViewProj`), so Pass 2 can reconstruct the exact
/// triangle that the rasterizer saw.
///
/// It consumes ONE vertex input (`location = 0`), the `FGPUDrivenVertexFactory`'s `PositionOnly` layout, and
/// the same two SSBOs the forward vertex stage reads (instances / mesh ranges).
#include "Shaders/KVisBufferVertexShader.glsl.h"

/// @brief Pass 1's FRAGMENT stage: write `{InstanceId + 1, (RangeId << 16) | PrimitiveId}` and NOTHING else.
///
/// `r == 0` is the reserved "no geometry" value, which is what a full-screen resolve tests before shading, so
/// the background is preserved with a `discard` instead of a special-case colour. `g` packs the mesh range
/// (the cluster) in the high half and the triangle index in the low half, which is exactly what Pass 2 needs
/// to fetch three indices and three vertices with no depth reverse-lookup at all.
#include "Shaders/KVisBufferFragmentShader.glsl.h"

/// @brief Pass 2's VERTEX stage: a single full-screen triangle with NO vertex buffer at all.
///
/// Three vertices, no attributes, no instance table: `gl_VertexIndex` 0/1/2 maps to (-1,-1) / (3,-1) /
/// (-1,3), which covers the whole viewport with ONE triangle (no diagonal seam, no quad overdraw at the edge).
#include "Shaders/KVisResolveVertexShader.glsl.h"

/// @brief Pass 2's FRAGMENT header: the bindless albedo table and the `usampler2D` visibility buffer.
///
/// `GL_EXT_nonuniform_qualifier` is what a runtime-sized descriptor array needs; the SPIR-V target that can
/// express it is the device's (`EShaderPlatformType::Vulkan12`, resolved by `AcquireGlslStage` from
/// the real device — never by scanning this source text). The resolve deliberately consumes its data
/// through FOUR Set 0
/// storage buffers + one inline material block instead of buffer-device-address pointers: this device does
/// not enable `shaderInt64` (VUID-VkShaderModuleCreateInfo-pCode-08740), so a `buffer_reference` stage would
/// be rejected by the validation layer, and the four storage slots are exactly enough once the vertex
/// streams are interleaved.
#include "Shaders/KVisResolveFragmentHeader.glsl.h"

/// @brief Pass 2's FRAGMENT body: fetch, reconstruct, shade ONCE per pixel.
///
/// The math, in order:
///   1. `texelFetch` the visibility buffer; `r == 0` means background -> `discard` (the colour target keeps
///      whatever the scene clear wrote, so a skybox / backdrop is never overwritten);
///   2. decode `InstanceId`, `RangeId`, `TriangleId` and fetch the three indices + the three quantized
///      vertices from the four SSBOs (instances / ranges / indices / the combined vertex stream);
///   3. project the three WORLD vertices with the same `ViewProj` the rasterizer used, so the screen-space
///      triangle matches the one that wrote the pixel;
///   4. solve the perspective-correct barycentrics at `gl_FragCoord` and the ANALYTICAL gradients
///      `dUV/dx, dUV/dy` (a full-screen pass has no `dFdx` of the interpolated UV, so `textureGrad` with
///      these gradients is what keeps the mip level honest);
///   5. shade with the SAME Lambert + material + bindless albedo + tint expression the forward fragment
///      stage uses, so a visibility-buffer frame and a forward frame agree.
#include "Shaders/KVisResolveFragmentBody.glsl.h"

/// @brief Assembles `GPUDriven.VisResolve`'s fragment source: its header, its body, the generated block.
///
/// The block (`Shaders/Blocks/ResolveView.block`: 160 B of view rows + 32 x 112 B inline material records =
/// 3 744 B) is spliced at the marker the body leaves where it used to declare itself AND its own `struct
/// Material` by hand -- the same lexical position, so a `set 0, binding 0` uniform nothing else shares keeps
/// its slot. The generator emits the record definition before the block, which is why this source no longer
/// carries a `struct Material` of its own.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.VisResolve`'s fragment stage, kept verbatim
///       as the oracle `BuildVisResolveFragmentSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildVisResolveFragmentSourceLegacy()
{
	std::string Source;
	Source.reserve(KVisResolveFragmentHeader.size() + KVisResolveFragmentBody.size()
		+ std::string_view{ KResolveBlockGlsl }.size() + 96u);
	Source.append(KVisResolveFragmentHeader);
	Source.append(KVisResolveFragmentBody);
	// The TWO shared storage blocks the body declares, in marker order; the index pool / vertex stream
	// below them stay hand-written. Then the resolve block at its own (single) marker.
	SpliceBlockMarkers(Source, KVisResolveFragmentBodyBlocks);
	SubstituteBlockMarker(Source, 0u, KResolveBlockGlsl);
	return Source;
}

/// @brief The virtual-geometry FEEDBACK kernel: one lane per instance, one request per unresident cluster.
///
/// It is a SEPARATE pass (not a branch inside the cull) on purpose: the cull already uses all four Set 0
/// storage-buffer slots, and a feedback write is not a cull decision -- it is a residency REQUEST. One lane
/// per instance means the frustum test uses that instance's real world bound, so a page is only requested
/// when the object that owns it is actually on screen.
///
/// The buffer is `GpuToCpu | Storage` and persistently mapped, so the CPU reads it next frame with an
/// invalidate + memcpy: zero `vkDeviceWaitIdle`, zero blocking readback, zero staging transfer.
#include "Shaders/KStreamingFeedbackShader.glsl.h"

/// @brief Assembles the feedback kernel: its body, with the generated per-view block spliced at its marker.
///
/// The kernel is compiled straight from this source (there is no other piece), so the substitution is the
/// whole "assembler": without it the marker would reach `glslang` as a comment and the kernel would read a
/// block nobody declared.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.StreamingFeedback`, kept verbatim as the
///       oracle `BuildStreamingFeedbackShaderSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildStreamingFeedbackShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KStreamingFeedbackShader.size() + std::string_view{ KCullViewBlockGlsl }.size() + 96u);
	Source.append(KStreamingFeedbackShader);
	SpliceBlockMarkers(Source, KStreamingFeedbackShaderBlocks);
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	return Source;
}

// -- 1B: the TLAS hierarchy prune (`GPUDriven.BvhCull`) 
//
// The kernel is ONE THREAD PER INTERNAL NODE of the resident 64 B BVH2, and it is a genuine HIERARCHY
// walk rather than a re-test of each instance:
//
//   * a thread reads its node ONCE (one 64 B cache line), tests BOTH inlined child AABBs against the
//     view's six planes and, for every LEAF child that survives, writes the leaf band's candidate bit
//     into the per-instance mask. It NEVER descends: an internal child is handled by that child's own
//     thread, because the tree's node array is DFS preorder and every node owns exactly one thread.
//   * a subtree whose bounding box is outside a plane is rejected at the node that inlines it, so the
//     instances under it are never touched at all -- the per-instance cost of a frustum-out object
//     becomes ONE mask texel store instead of a range fetch + Cluster-LOD projection + five HZB taps.
//
// Correctness argument (why the visible set cannot change): a leaf band's box CONTAINS every primitive's
// box, and an instance's sphere is inside its own box. So "band box outside a plane" implies "sphere
// outside that plane", which is exactly what the cull's own sphere test would reject. The mask can only
// ever skip a provable reject, never a visible instance.
//
// Every texel the cull reads is WRITTEN by this dispatch (each instance belongs to exactly one leaf band,
// which is a child of exactly one node), which is why the pass needs NO clear: the mask texture can be
// imported with `Undefined` initial state every frame.
#include "Shaders/KBvhCullShaderBody.glsl.h"

/// @brief Assembles the traversal kernel: `#version`, then the STANDARD `SpatialAccel` GLSL snippet (which
///        declares the 64 B node at Set 0 slot 0 / binding 12 and the primitive list at slot 1 / binding
///        13), then this plugin's own `main`.
///
/// Why the snippet is CONCATENATED instead of copied: `KSpatialBvhGlsl` is the single source of truth for
/// the node layout and the two tests, so a change to the 64 B format (or to the slab / frustum arithmetic)
/// can never leave the CPU builder, this kernel and a project's own probe three different opinions.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.BvhCull`, kept verbatim as the oracle
///       `BuildBvhCullShaderSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildBvhCullShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KSpatialBvhGlsl.size() + KBvhCullShaderBody.size()
		+ std::string_view{ KCullViewBlockGlsl }.size() + 96u);
	Source.append("#version 450\n");
	Source.append(KSpatialBvhGlsl);
	Source.append(KBvhCullShaderBody);
	// The WHOLE per-view block (the six planes are all this pass reads, but the upload is shared with the
	// flat cull and a prefix of a layout is still a second layout). Spliced at the body's marker, slot 0.
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	return Source;
}

// =============
// W3-4 / NM-02 -- `GPUDriven.HierarchyCull`: the 4-wide NODE-LAYER traversal
// =============
//
// THE PROBLEM THIS SOLVES
//   The flat cull evaluates ONE THREAD per (instance, cluster): a 10^4-cluster asset drawn 100 times is
//   10^6 lanes, and every lane pays a range fetch, a Cluster-LOD projection and five HZB taps even when the
//   whole object is behind the camera. The node layer turns that into a tree walk: a node whose sphere is
//   outside a frustum plane, whose SUBTREE LOD window is already too coarse, or whose sphere is fully behind
//   the pyramid rejects its whole subtree with ONE fetch.
//
// THE DISPATCH SHAPE
//   ONE WORKGROUP PER INSTANCE, 64 lanes draining a `groupshared` breadth-first queue. The dispatch is a
//   function of the INSTANCE count, not of `instances x clusters`, which is why the thread count falls by
//   more than an order of magnitude on any real scene (`Wave3Stats::HierarchyDispatchThreads` vs
//   `FlatEquivalentThreads` are both the REAL numbers, never an estimate).
//
// WHY IT CHANGES NO PIXEL
//   The traversal never *decides* a cluster is visible -- it only publishes CANDIDATES. Every rejection is a
//   conservative one (a sphere outside a plane; a subtree whose SMALLEST self error already projects above
//   the budget; a sphere whose whole footprint is behind the farthest occluder in its rectangle), and the
//   flat cull re-tests every surviving candidate with the exact per-cluster cut. Queue overflow is therefore
//   handled the safe way: the workgroup stamps EVERY cluster of the asset as a candidate and the flat path
//   does the full work.
#include "Shaders/KHierarchyCullShaderPrologue.glsl.h"

/// @brief The traversal itself: the groupshared queue, the three prunes and the leaf-band candidate write.
#include "Shaders/KHierarchyCullShaderBody.glsl.h"

/// @brief Assembles the traversal kernel: prologue, the TWO shared projection / occlusion snippets, the body.
///
/// The snippets are CONCATENATED, never copied: `KSphereProjectionGlsl` and `KOccludedByPyramidGlsl` are the
/// single source of truth for the exact sphere footprint and the conservative pyramid compare, so this pass
/// and the flat cull can never disagree about what "occluded" means.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.HierarchyCull`, kept verbatim as the oracle
///       `BuildHierarchyCullShaderSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildHierarchyCullShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KHierarchyCullShaderPrologue.size() + KSphereProjectionGlsl.size()
		+ KOccludedByPyramidGlsl.size() + KHierarchyCullShaderBody.size()
		+ std::string_view{ KCullViewBlockGlsl }.size() + 96u);
	Source.append(KHierarchyCullShaderPrologue);
	SpliceBlockMarkers(Source, KHierarchyCullShaderPrologueBlocks);
	// The per-view block, spliced at the prologue's marker (slot 0): the node layer prunes against the same
	// `FGPUDrivenCullView` upload the flat cull reads.
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	Source.append(KSphereProjectionGlsl);
	Source.append(KOccludedByPyramidGlsl);
	Source.append(KHierarchyCullShaderBody);
	return Source;
}

// =============
// Plan B: `GPUDriven.NanoObject*` -- 1 object = 1 instance, bounded layer-synchronous GPU BFS
//
// This is the UE 5.6 Nanite shape (`docs/ue_distill/NANITE_UE56_DISTILL.md` 鎼?.1 / 鎼?.4): the CPU
// publishes ONE 112 B instance per OBJECT, three compute passes expand its visible clusters, and the
// existing `DrawIndexedIndirectCount` pipeline rasterises them unchanged. The alternatives are both
// rejected on purpose:
//   * no CPU flat expansion (11k objects x ~130 clusters = >1.4M records per frame), and
//   * no cross-workgroup persistent spin loop (Vulkan has no forward-progress guarantee -> TDR).
//
// Every layer is a separate `vkCmdDispatchIndirect`: an empty layer writes `GroupCountX = 0`, which
// Vulkan executes as "no work". The only ordering between layers is an execution barrier plus a
// `COMPUTE -> INDIRECT` memory dependency, exactly the two facts 鎼?.3 requires.

/// @brief The structs / view block / queue arithmetic shared by the plan-B kernels.
#include "Shaders/KNanoCommonGlsl.glsl.h"

/// @brief The plan-B helpers, concatenated AFTER the sphere-projection / occlusion snippets they call.
#include "Shaders/KNanoHelpersGlsl.glsl.h"

/// @brief Pass A: one lane per INSTANCE; routes a surviving NanoObject's root node(s) into queue 0.
#include "Shaders/KNanoInstanceCullShader.glsl.h"

/// @brief The 1-thread argument builder: publishes the next layer's `DispatchIndirect` command.
#include "Shaders/KNanoArgsShader.glsl.h"

/// @brief Pass B: one lane per CANDIDATE NODE -- the bounded, layer-synchronous BFS step.
#include "Shaders/KNanoNodeBfsShader.glsl.h"

/// @brief Pass C: one lane per CANDIDATE CLUSTER -- the exact cut, cone, HZB and bucket write.
#include "Shaders/KNanoClusterCullShader.glsl.h"

/// @brief Assembles the 1-thread indirect-argument probe.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.NanoArgs`, kept verbatim as the oracle
///       `BuildNanoArgsShaderSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildNanoArgsShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KNanoCommonGlsl.size() + KNanoArgsShader.size()
		+ std::string_view{ KCullViewBlockGlsl }.size() + 96u);
	Source.append(KNanoCommonGlsl);
	// The per-view block, spliced at the marker in the shared plan-B prologue (slot 0). Every plan-B pass
	// reads the same `FGPUDrivenCullView` upload the flat cull filled in.
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	Source.append(KNanoArgsShader);
	// The kernel's ONE storage block (the plan-B queue at its only slot, `binding 12`), spliced at the
	// marker the hand-written declaration used to occupy. The per-view block above belongs to the shared
	// prologue, not to this literal, which is why this is the literal's only marker.
	SpliceBlockMarkers(Source, KNanoArgsShaderBlocks);
	return Source;
}

/// @brief Assembles Pass A (instance routing).
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.NanoInstanceCull`, kept verbatim as the oracle
///       `BuildNanoInstanceCullShaderSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildNanoInstanceCullShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KNanoCommonGlsl.size() + KSphereProjectionGlsl.size()
		+ KOccludedByPyramidGlsl.size() + KNanoInstanceCullShader.size()
		+ std::string_view{ KCullViewBlockGlsl }.size() + 96u);
	Source.append(KNanoCommonGlsl);
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	Source.append(KSphereProjectionGlsl);
	Source.append(KOccludedByPyramidGlsl);
	Source.append(KNanoHelpersGlsl);
	Source.append(KNanoInstanceCullShader);
	SpliceBlockMarkers(Source, KNanoInstanceCullShaderBlocks);
	return Source;
}

/// @brief Assembles Pass B (the BFS layer step).
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.NanoNodeBfs`, kept verbatim as the oracle
///       `BuildNanoNodeBfsShaderSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildNanoNodeBfsShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KNanoCommonGlsl.size() + KSphereProjectionGlsl.size()
		+ KOccludedByPyramidGlsl.size() + KNanoNodeBfsShader.size()
		+ std::string_view{ KCullViewBlockGlsl }.size() + 96u);
	Source.append(KNanoCommonGlsl);
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	Source.append(KSphereProjectionGlsl);
	Source.append(KOccludedByPyramidGlsl);
	Source.append(KNanoHelpersGlsl);
	Source.append(KNanoNodeBfsShader);
	SpliceBlockMarkers(Source, KNanoNodeBfsShaderBlocks);
	return Source;
}

/// @brief Assembles Pass C (candidate-cluster exact cull).
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.NanoClusterCull`, kept verbatim as the oracle
///       `BuildNanoClusterCullShaderSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildNanoClusterCullShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KNanoCommonGlsl.size() + KClusterLodCutGlsl.size() + KSphereProjectionGlsl.size()
		+ KOccludedByPyramidGlsl.size() + KNanoClusterCullShader.size()
		+ std::string_view{ KCullViewBlockGlsl }.size() + 96u);
	Source.append(KNanoCommonGlsl);
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	Source.append(KClusterLodCutGlsl);
	Source.append(KSphereProjectionGlsl);
	Source.append(KOccludedByPyramidGlsl);
	Source.append(KNanoHelpersGlsl);
	Source.append(KNanoClusterCullShader);
	SpliceBlockMarkers(Source, KNanoClusterCullShaderBlocks);
	return Source;
}

// W3-4 / NM-10 + NM-16a -- `GPUDriven.SwRaster` and `GPUDriven.EmitDepthTargets`
// =============

/// @brief The fixed-point software rasteriser: one thread per SW CANDIDATE cluster, `atomicMax` per pixel.
///
/// THE TWO HALVES OF THE 64-BIT RECORD
///   `(uint64(floatBitsToUint(depth)) << 32) | uint64(visId32)`. Reverse-Z means a LARGER depth is NEARER, so
///   a single `atomicMax` on the packed word keeps the nearest fragment -- no depth buffer, no
///   read-modify-write of two words, and the tie-break on the id is deterministic (the higher id wins a tie,
///   which is the same "later fragment" answer the hardware gives).
///
/// THE ARITHMETIC
///   The setup is UE's `SetupTriangle` (`NaniteRasterizer.ush:5-130`) in 4.8 subpixel fixed point with a 256
///   subpixel scale: `256` is a POWER OF TWO, so every `* 256` / `/ 256` is an exact exponent change and the
///   CPU twin (`RasterizeTriangleRect` in `Public/GPUDriven/SwRaster.h`) is bit-comparable. The Rect walk is
///   `NaniteRasterizer.ush:132-200`: one early-out per ROW, then step the edge constants.
#include "Shaders/KSwRasterShader.glsl.h"

/// @brief Assembles the software rasteriser: its body, with the generated storage block and the
///        generated per-view uniform block spliced in.
///
/// `KSwRasterShader` carries no `#version` splice of its own, so this is the whole source the module hands
/// to `IShaderProgramLibrary::AcquireGlslStage`. TWO declarations come out of generated text, in this order:
///   1. `KVisBuffer64BlockGlsl` -- the 64-bit target at slot 3 (`binding 15`), spliced by the ORDERED
///      list at the marker that used to hold the hand-written declaration;
///   2. `KCullViewBlockGlsl` -- the 256 B `FGPUDrivenCullView` declaration, spliced by the single-marker
///      call AFTER it (the ordered list consumed the earlier marker, so exactly one is left over).
/// The three `#extension` lines stay at the top: the 64-bit member type needs them ABOVE the splice.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.SwRaster`, kept verbatim as the oracle
///       `BuildSwRasterShaderSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildSwRasterShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KSwRasterShader.size() + std::string_view{ KCullViewBlockGlsl }.size()
		+ std::string_view{ KVisBuffer64BlockGlsl }.size() + 128u);
	Source.append(KSwRasterShader);
	SpliceBlockMarkers(Source, KSwRasterShaderBlocks);
	SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl);
	return Source;
}

/// @brief The BRIDGE: a full-screen pass that turns `VisBuffer64` back into hardware depth + `R32G32_UInt`.
///
/// Why it exists at all: the software rasteriser writes a 64-bit atomic record, but HZB, VolumetricCloud and
/// ForwardTranslucent all consume the SAME hardware `D32_SFloat` depth and `R32G32_UInt` visibility target the
/// hardware rasteriser writes. Without this pass the SW half of the frame would be invisible to every one of
/// them. It is a normal GRAPHICS pass (not a compute copy) because only a fragment stage can write
/// `gl_FragDepth`, and a depth WRITE with `GreaterOrEqual` is exactly the "nearest wins" rule the SW record
/// already encoded -- so a SW pixel only overrides the hardware one when it really is nearer.
#include "Shaders/KEmitDepthTargetsFragmentShader.glsl.h"

// =============
// W3-4 / NM-16b + NM-16c -- `GPUDriven.MaterialClassify` and the auxiliary thin normal / roughness resolve
// =============

/// @brief The tile classifier: `8 x 8` workgroups walk the visibility buffer ONCE and bin every pixel.
///
/// What it produces (all three are what "break the 32-material ceiling" means in data):
///   1. a per-BIN pixel count over `[material % 32, log2 depth bucket]` (`KGPUDrivenMaterialBinTotal` bins,
///      `MaterialTileBinning.h`), with the FIRST pixel of a bin bumping the ACTIVE BIN counter -- so the
///      "how many bins are live this frame" number needs no second pass;
///   2. the `EGPUDrivenVertexFactoryRoute` bitset of every bin (the pipeline route a bin shades with);
///   3. a COMPACT `(tile, bin)` list, one entry per (tile, distinct bin) pair, which is the tile bin list a
///      per-bin resolve dispatches over.
///
/// The counters live in the LAST record of the bin buffer (`[KGPUDrivenMaterialBinTotal]`), so this pass needs
/// no fifth storage buffer: `x` = active bins, `y` = tile-bin entries, `z` = classified pixels.
#include "Shaders/KMaterialClassifyShader.glsl.h"

/// @brief The auxiliary resolve: the OPTIONAL `ThinNormalRoughnessTarget` (`FGPUDrivenViewDesc`).
///
/// WHY A SEPARATE PASS AND NOT A SECOND COLOUR ATTACHMENT
///   `FRHIGraphicsPipelineDesc` in `Plugins/Rendering/RHI/Public/RHI/IRHI.h` carries exactly ONE `ColorFormat` (the
///   backend creates a single-colour dynamic-rendering pipeline from it), so a real MRT resolve is not
///   expressible through this RHI. The documented alternatives are therefore: a compute resolve that
///   `imageStore`s both targets -- which needs the CALLER's colour target to carry the `Storage` usage bit,
///   and the visibility pass is deliberately a graphics pass because it does not -- or a lightweight
///   full-screen pass AFTER the resolve. This is that second option: it reads the same visibility buffer and
///   the same four pool buffers as `GPUDriven.VisResolve`, recomputes the SAME analytic barycentrics, and
///   writes `vec4(normal * 0.5 + 0.5, roughness)`. The colour image is untouched, so a caller that publishes
///   no auxiliary target sees byte-identical output.
#include "Shaders/KThinNormalFragmentShader.glsl.h"

/// @brief Assembles the auxiliary resolve's fragment source: the stage, with the generated block spliced in.
///
/// The SAME `KResolveBlockGlsl` text (and therefore the same `struct Material` definition and the same
/// 3 744 B layout) `GPUDriven.VisResolve` splices: the block is uploaded ONCE per view per frame and both
/// stages read it at `set 0, binding 0`, so a drift between the two declarations would be a silent
/// re-interpretation of the same buffer. The stage is compiled straight from this source (there is no other
/// piece), which is why the substitution is the whole assembler.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of the auxiliary thin-normal stage, kept verbatim as the
///       oracle `BuildThinNormalFragmentSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildThinNormalFragmentSourceLegacy()
{
	std::string Source;
	Source.reserve(KThinNormalFragmentShader.size() + std::string_view{ KResolveBlockGlsl }.size() + 96u);
	Source.append(KThinNormalFragmentShader);
	SpliceBlockMarkers(Source, KThinNormalFragmentShaderBlocks);
	SubstituteBlockMarker(Source, 0u, KResolveBlockGlsl);
	return Source;
}

// =============
// Stage 3 -- `GPUDriven.ClusteredLightCull` (the unified 3A pipeline's shared light base)
// =============

/// @brief Bins every local light into the `16 x 9 x 24` froxel grid: ONE THREAD PER LIGHT, scattered.
///
/// WHY SCATTER AND NOT GATHER
///   A gather (one thread per froxel, loop over every light) needs the froxel's world volume, i.e. the
///   INVERSE of the view-projection and an exact near/far clip mapping -- 3456 matrix inverses per frame and
///   a projection convention this plugin does not own. A scatter needs neither: the sphere's froxel span is
///   derived from the light's own `Clip.w` (the view-space depth) with the SAME log bucket function the CPU
///   reference `ClusteredLightSliceSpanOfSphere` uses, so a light lands in exactly the slices the shading
///   lookup will read. The overlap expansion in X/Y is deliberately CONSERVATIVE (a sphere that crosses the
///   near plane covers every column), so a light that touches a cell is never dropped.
///
/// THE LIST IS AT A FIXED OFFSET PER FROXEL
///   `list = listBase + froxelIndex * K_LIGHT_LIST_STRIDE`, and the header pair `(listBase, count)` is
///   `atomicAdd`-ed once per assignment. Two writers of the same froxel therefore take two DIFFERENT slots,
///   which is why this kernel needs no compaction pass and no prefix sum. A froxel that wants more than the
///   stride refuses the extra light and COUNTS it (`OverflowFroxels`) instead of corrupting a neighbour.
#include "Shaders/KClusteredLightCullShader.glsl.h"

/// @brief Assembles the froxel light binder: its body, with the generated grid block spliced in.
///
/// The block is `Shaders/Blocks/ClusteredLightGrid.block` (`FClusteredLightGridBlock`, 112 B) and the
/// generated declaration lands at the kernel's marker, at `set 0, binding 0` -- the one uniform slot this
/// pipeline declares.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of `GPUDriven.ClusteredLightCull`, kept verbatim as the
///       oracle `BuildClusteredLightCullShaderSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildClusteredLightCullShaderSourceLegacy()
{
	std::string Source;
	Source.reserve(KClusteredLightCullShader.size()
		+ std::string_view{ KClusteredLightGridBlockGlsl }.size() + 96u);
	Source.append(KClusteredLightCullShader);
	// The kernel's counter block (`Shaders/Blocks/ClusteredLightCounters.block`) FIRST: its marker sits
	// above the grid's uniform marker, which the `SubstituteBlockMarker` below consumes.
	SpliceBlockMarkers(Source, KClusteredLightCullShaderBlocks);
	SubstituteBlockMarker(Source, 0u, KClusteredLightGridBlockGlsl);
	return Source;
}

// =============================================================================
// W2B.4f: THE DEFERRED / DEPTH-PROJECTED DECAL PASS (`GPUDriven.DeferredDecals`)
// =============================================================================
//
// The mechanism is UE's `DecalComponent`, expressed as a screen-space pass instead of a material graph:
//
//   1. RASTERISE the decal's ORIENTED BOX with its BACK faces (`CullMode::Front`), no depth test and no
//      depth write. Drawing the back faces is what keeps a decal alive when the camera walks INSIDE its
//      box (a floor decal under the player's feet), and the two disabled depth states are what make the
//      pass a pure COMPOSITE: it must never occlude, and it can never be occluded by its own proxy.
//   2. RECONSTRUCT the covered pixel's world position from the frame's OWN Reverse-Z depth
//      (`Scene3DDepth`), which is why the decal conforms to every surface behind it -- a staircase, a
//      crate, a pipe -- instead of floating in front of them.
//   3. MAP that position into the box's local `[-HalfExtent, +HalfExtent]` space; a pixel outside the box
//      is discarded, which is what clips the projection to the authored volume.
//   4. Sample the decal's RGBA through the SAME Set 1 bindless table the materials use (alpha = opacity),
//      modulate by the surface's ambient + sun (with the cascade shadow, so a decal in a dark room is
//      DARK instead of self-lit), fade at the box's rim and on surfaces nearly parallel to the projection
//      axis (which would smear), and alpha-blend into `Scene3DColorHdr`.

/// @brief The `struct DecalGpu` mirror (208 B) of `Maho::FGPUDrivenDecalGpu`, shared by both stages.
#include "Shaders/KDecalCommonGlsl.glsl.h"

/// @brief The decal VERTEX stage: one unit cube per instance, placed by the decal's own OBB.
///
/// There is no vertex buffer at all: the 36 corners are a compile-time table and `gl_InstanceIndex`
/// selects the decal, so ALL armed decals are drawn by ONE `Draw(36, DecalCount)` call.
/// @note The literal does NOT carry a `#version` line: `BuildDecalVertexSource` (and the fragment builder)
///       emit it as the FIRST line of the concatenated source. A literal that also began with `#version`
///       produced two of them, and `glslang` rejects the second with "'#version' : must occur first in
///       shader" -- which is why the decal pass never drew a single pixel before this round.
#include "Shaders/KDecalVertexShader.glsl.h"

/// @brief The decal FRAGMENT stage: depth-projected UV, rim + side-wall fade, lit alpha blend.
///
/// `GD_DECAL_CSM_SHADOW` is the ONE compiled variant: with it the stage reads the cascade atlas at Set 0
/// sampled slot 0 and the shadow block at uniform slot 0 (the environment block then sits at slot 1); without
/// it the stage reads the environment block alone at slot 0. The CPU derives BOTH the descriptor counts and
/// the define from one boolean, exactly like the draw pass's own variant ladder.
#include "Shaders/KDecalFragmentShader.glsl.h"

/// @brief The decal FRAGMENT stage's `main()`.
///
/// Split out of `KDecalFragmentShader` for the SAME reason `KFragmentShaderBodyPart*` is split out of the
/// opaque source: MSVC rejects ONE raw string literal past 16 383 characters (`C2026`). The split point is
/// the blank line between the last helper and `main()`, and `BuildDecalFragmentSource` appends the two
/// literals back to back, so the text `glslang` receives is byte-identical to the unsplit stage.
#include "Shaders/KDecalFragmentBody.glsl.h"

/// @brief The decal FRAGMENT stage, part 2: the DIRECT light sum and the colour write.  
///
/// Split from `KDecalFragmentBody` for the SAME `C2026` limit every other long stage in this header is
/// split for (MSVC rejects ONE raw string literal past 16 383 characters). The split point is the blank
/// statement boundary between "the sun term" and "the local-light loop", and the `#ifdef
/// GD_DECAL_LOCAL_LIGHTS` / `#endif` pair stays WHOLE inside this literal -- which is the property the
/// round-3 defect (an unmatched `#endif` that failed ALL FOUR variants) needs to stay unrepresentable.
/// `BuildDecalFragmentSource` appends the literals back to back, so the text `glslang` sees is unchanged.
#include "Shaders/KDecalFragmentBodyLighting.glsl.h"

/// @brief The GLSL token for one unit-cube coordinate: `-1.0` or `1.0`, with NO float formatting.
///
/// The coordinates of the decal proxy are exactly `+/-1` by construction (`static_assert`ed below), so the
/// emission is a two-way string substitution. That is deliberate: `snprintf("%.1f", ...)` would put the
/// process's C locale's decimal separator into a SHADER SOURCE, and a comma there is a GLSL syntax error that
/// only appears on a machine whose locale is not `C` -- the kind of defect that cannot be caught by any test
/// run on the machine that wrote it.
/// @note `constexpr` (not merely `inline`) because the decal VERTEX stage's desc emits its corner table at
///       COMPILE time (`MakeDecalCornerTableText`), so this two-way substitution has to be usable in a
///       constant expression. It allocates nothing and reads no state, so nothing else changes.
[[nodiscard]] inline constexpr std::string_view DecalProxyGlslComponent(float Value) noexcept
{
	return (Value < 0.0f) ? std::string_view("-1.0") : std::string_view("1.0");
}

/// @brief Emits `const vec3 Corners[36] = vec3[36](...)` from `KGPUDrivenDecalProxyCorners`.
///
/// The shader stage names the table through the `DECAL_PROXY_CORNERS_GLSL` placeholder and this function
/// replaces it, so the winding a test grades and the winding the GPU rasterises are the SAME array. The
/// `static_assert` below pins the only property the emission relies on (every coordinate is a unit value);
/// the outward-CCW property itself is `Samples/Sandbox`'s job, on the CPU table, before a device exists.
[[nodiscard]] inline std::string BuildDecalProxyCornerTable()
{
	for (const FVec3& Corner : KGPUDrivenDecalProxyCorners)
	{
		const bool bUnit = (Corner.X == 1.0f || Corner.X == -1.0f) && (Corner.Y == 1.0f || Corner.Y == -1.0f)
			&& (Corner.Z == 1.0f || Corner.Z == -1.0f);
		// `[[maybe_unused]]` because `MAHO_CHECK` compiles out in a Shipping build, exactly like the logging
		// macros, and an unused local would then be a `C4189` in the one build that must stay warning-free.
		[[maybe_unused]] const bool bUnitCoordinate = bUnit;
		MAHO_CHECK(bUnitCoordinate);
	}

	std::string Table;
	Table.reserve(1200u);
	Table.append("const vec3 Corners[36] = vec3[36](\n");
	for (std::uint32_t Triangle = 0u; Triangle < KGPUDrivenDecalProxyTriangleCount; ++Triangle)
	{
		for (std::uint32_t Index = 0u; Index < 3u; ++Index)
		{
			const FVec3& Corner = DecalProxyCorner(Triangle, Index);
			Table.append("    vec3(");
			Table.append(DecalProxyGlslComponent(Corner.X));
			Table.append(", ");
			Table.append(DecalProxyGlslComponent(Corner.Y));
			Table.append(", ");
			Table.append(DecalProxyGlslComponent(Corner.Z));
			Table.append(")");
			// One line per TRIANGLE (three corners), matching the layout a reader expects of `Corners[36]`.
			const bool bLastCornerOfTriangle = (Index == 2u);
			const bool bLastCornerOfCube     = bLastCornerOfTriangle
				&& (Triangle + 1u == KGPUDrivenDecalProxyTriangleCount);
			Table.append(bLastCornerOfCube ? ");\n" : (bLastCornerOfTriangle ? ",\n" : ", "));
		}
	}
	return Table;
}

/// @brief Assembles the decal VERTEX source (`#version` FIRST, then the shared block, then the stage).
///
/// The `#version` line lives HERE and not in the literals: a literal that also began with one produced two,
/// and `glslang` rejects the second with "'#version' : must occur first in shader" -- which is why the decal
/// pass never recorded a single draw before this round.
///
/// The corner table is INTERPOLATED here rather than written into the literal: see
/// `BuildDecalProxyCornerTable` and `Public/GPUDriven/DecalProxyGeometry.h`. The splice happens between the
/// shared block and the stage because the table is a `main()`-local declaration, and its indentation (four
/// spaces) matches the stage's own.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of the decal VERTEX stage, kept verbatim as the oracle
///       `BuildDecalVertexSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildDecalVertexSourceLegacy()
{
	const std::string Corners = BuildDecalProxyCornerTable();
	std::string Source;
	Source.reserve(KDecalCommonGlsl.size() + KDecalVertexShader.size() + Corners.size() + 48u);
	Source.append("#version 450\n");
	Source.append(KDecalCommonGlsl);
	// The shared literal carries the pass's ONE push constant (`Shaders/Blocks/DecalPush.block`, 128 B):
	// both stages read the SAME range, so both splice the SAME generated text.
	SpliceBlockMarkers(Source, KDecalCommonGlslBlocks);
	// The stage text, with its placeholder replaced by the emitted declaration.
	const std::string_view Stage = KDecalVertexShader;
	const std::string_view Placeholder = "DECAL_PROXY_CORNERS_GLSL";
	const std::size_t      At = Stage.find(Placeholder);
	if (At == std::string_view::npos)
	{
		// A stage that lost its placeholder would compile to a shader with NO `Corners` declaration, i.e. one
		// that fails at `glslang` -- loudly, but late. This catches it at the source-assembly step instead.
		MAHO_CHECK(false);
		Source.append(Stage);
		return Source;
	}
	Source.append(Stage.substr(0u, At));
	Source.append(Corners);
	// `Corners` already terminates its own line; the stage continues on the next character.
	Source.append(Stage.substr(At + Placeholder.size()));
	return Source;
}

// The value of `MAHO_DECAL_DEBUG_STAGE`, or `0` when the variable is unset / not a number in `1..5`.
//
// A DEVELOPMENT-ONLY switch, and the only way to separate "the decal pass never reaches the screen" from
// "it reaches the screen and the fragment stage discards": the stage probe documented in `main()` turns the
// same capture into either the OBB proxy's coverage (stage 1), the sampled Reverse-Z depth (2), or a colour
// that says which successive test the pixels survived (3 box / 4 rim / 5 opacity). It is read once per
// assembled source, so a build with the variable unset compiles exactly the shipping stage.
//
// `_dupenv_s` rather than `std::getenv`: MSVC flags the plain one `C4996` (unsafe), and a zero-warning matrix
// is a hard requirement here, so the compliant call is used instead of a suppression.
[[nodiscard]] inline int DecalDebugStageRequested() noexcept
{
	char*  Buffer = nullptr;
	size_t Size   = 0u;
	if (::_dupenv_s(&Buffer, &Size, "MAHO_DECAL_DEBUG_STAGE") != 0 || Buffer == nullptr)
	{
		return 0;
	}
	const int Stage = std::atoi(Buffer);
	std::free(Buffer);
	return (Stage >= 1 && Stage <= 8) ? Stage : 0;
}

/// @brief Assembles the decal fragment source (the three `#define`s are the only variant switches).
///
/// `GD_DECAL_CSM_SHADOW` adds the cascade atlas + the shadow block; `GD_DECAL_LOCAL_LIGHTS` adds the
/// clustered light table at `binding = 13`; `GD_DECAL_MODULATE` selects UE's `BLEND_Modulate` colour
/// write (`mix(vec3(1), Albedo.rgb, Opacity)`) instead of the lit alpha-blend one. The CPU derives ALL
/// THREE from its own booleans, exactly like the draw pass's own variant ladder.
///
/// @note **DIAGNOSTIC-ONLY**: the PRE-F2 assembly of the decal FRAGMENT stage, kept verbatim as the oracle
///       `BuildDecalFragmentSource` is reconciled against by `B7_GPUDrivenCoreTests.h`.
[[nodiscard]] inline std::string BuildDecalFragmentSourceLegacy(bool bCsmShadow, bool bLocalLights,
	bool bModulate = false)
{
	std::string Source;
	Source.reserve(KDecalCommonGlsl.size() + KCapsuleLightCommonGlsl.size() + KDecalFragmentShader.size()
		+ KDecalFragmentBody.size() + KDecalFragmentBodyLighting.size()
		+ std::string_view{ KEnvBlockGlsl }.size() + std::string_view{ KShadowBlockGlsl }.size() + 256u);
	Source.append("#version 450\n");
	// `#extension` must follow `#version` and precede every non-preprocessor token, so it is emitted HERE
	// rather than inside the fragment literal (which is appended after the `#define`s).
	Source.append("#extension GL_EXT_nonuniform_qualifier : enable\n");
	if (bCsmShadow)
	{
		Source.append("#define GD_DECAL_CSM_SHADOW 1\n");
	}
	// The development-only STAGE PROBE (see `main()` and `DecalDebugStageRequested`): a numeric value, not a
	// boolean, because the five probe points answer five different questions.
	if (const int DebugStage = DecalDebugStageRequested(); DebugStage != 0)
	{
		Source.append("#define GD_DECAL_DEBUG_STAGE ");
		Source.append(std::to_string(DebugStage));
		Source.append("\n");
	}
	if (bLocalLights)
	{
		Source.append("#define GD_DECAL_LOCAL_LIGHTS 1\n");
	}
	if (bModulate)
	{
		Source.append("#define GD_DECAL_MODULATE 1\n");
	}
	Source.append(KDecalCommonGlsl);
	// The shared literal's push constant (`Shaders/Blocks/DecalPush.block`), spliced BEFORE the cascade
	// block's single-marker splice below -- `SubstituteBlockMarker` consumes the FIRST remaining marker, and
	// the push declaration sits above the `#ifdef GD_DECAL_CSM_SHADOW` region in the accumulated source.
	SpliceBlockMarkers(Source, KDecalCommonGlslBlocks);
	// The capsule light model (`KCapsuleLightCommonGlsl`): the decal's local-light arm evaluates UE's
	// `IntegrateLight` exactly like the opaque path does, and this stage does NOT include the opaque path's
	// literals, so the shared block has to be spliced in here too (one definition, two stages).
	Source.append(KCapsuleLightCommonGlsl);
	// THE ENVIRONMENT BLOCK: the SAME generated text the opaque stage splices before its body
	// (`KEnvBlockGlsl`, from `Shaders/Blocks/Environment.block`). File scope, before any use, and before
	// `KDecalFragmentShader` because that literal's probe radiance helper reads `uEnv`. `KDecalCommonGlsl`
	// above already aliased `GD_UBO_BINDING` to this stage's slot (`GD_DECAL_ENV_BINDING`), so the
	// declaration needs nothing else and neither stage hard-codes a binding.
	//
	// The decal used to declare a hand-written TRUNCATED prefix of this block (through `uSdfTuning`, with
	// `Misc` spelled `uMisc`). A prefix is still a second layout, and it was bound over the very same
	// `ViewEnvironmentBlock`; declaring it once is what makes a field inserted before `uSdfTuning` shift
	// both stages together instead of one of them silently.
	Source.append(KEnvBlockGlsl);
	Source.append(KDecalFragmentShader);
	// The CASCADE block (`FGPUDrivenShadowBlock`, 336 B), spliced at the fragment literal's marker. That
	// marker sits inside `#ifdef GD_DECAL_CSM_SHADOW`, exactly where this stage used to declare its own
	// hand-written copy (`DecalShadowBlock`), so an unshadowed decal still declares no cascade block at all.
	// `KDecalCommonGlsl` aliased `GD_UBO_BINDING` to this stage's environment slot; the substitution
	// re-defines it to `0` for the cascade block, and the environment declaration spliced above was already
	// expanded with its own slot (the preprocessor expands in textual order), so neither is moved by this.
	SubstituteBlockMarker(Source, 0u, KShadowBlockGlsl);
	Source.append(KDecalFragmentBody);
	Source.append(KDecalFragmentBodyLighting);
	return Source;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// F2 / B7 -- EVERY OTHER `GPUDriven` PROGRAM AND STAGE AS A `FShaderProgramDesc`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHAT THIS SECTION REPLACES
//   Before it, this header and `GPUDrivenModule.cpp` assembled 28 further programs by TEXT: each one a
//   hand-written `Source.append(...)` sequence followed by a `Source.find("//@MAHO_UBO_BLOCK@")` per
//   generated declaration (`SpliceBlockMarkers` / `SubstituteBlockMarker` / `WithBlocks`). Two
//   responsibilities were therefore decided ad hoc at every site -- where `#version` goes, and where a
//   block is declared -- which is exactly the defect `Render/ShaderProgramDesc.h` exists to end.
//
// WHAT IT IS NOW
//   A program is DATA: ONE ordered `[Preamble][SourceText]...[BlockDeclaration]...` table walked by the
//   renderer's ONE assembler (`AssembleShaderProgram`). Nothing searches, nothing counts, nothing
//   substitutes. Every table below is `constexpr` and `static_assert`s its own legality next to itself,
//   EXCEPT the three families whose text is a function of a run-time input:
//
//     * the DRAW vertex / fragment stages (`#define`s derived from the stream mask and the
//       the variant axes, whose binding NUMBERS come from the layout rules in
//       `GPUDrivenInternal.h`), so their `Preamble` is a run-time `std::string` and the part list is a
//       `std::vector` built in one pass; `FDrawShaderVariant` is the whole input;
//     * the DECAL fragment stage (`GD_DECAL_DEBUG_STAGE` is read from the environment by
//       `DecalDebugStageRequested`), same treatment;
//     * the DECAL vertex stage is NOT in that family: its only generated text is the `Corners[36]`
//       array, which is a pure function of `KGPUDrivenDecalProxyCorners`, so it is emitted into a
//       `constexpr char` buffer (`KDecalCornerTableGlsl`) and the desc really is `constexpr`.
//
// WHY `...Legacy()` STILL EXISTS
//   Every builder above keeps the PRE-F2 body verbatim under a `Legacy` suffix, marked `DIAGNOSTIC-ONLY`.
//   `Samples/Sandbox`'s `B7_GPUDrivenCoreTests.h` assembles each program BOTH ways and asserts the two
//   strings -- and their SHA-256 digests -- are equal, so the migration is PROVEN to change no shader
//   text. Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` lines (and with them
//   `SpliceBlockMarkers` / `SubstituteBlockMarker` / `WithBlocks`) deletes these in the same edit.
//
// THE ONE TRANSITIONAL ASSUMPTION (dies with the markers)
//   A `.glsl` still leaves a `//@MAHO_UBO_BLOCK@` line where each generated declaration used to sit, and
//   this batch may not edit any `.glsl`. The conversions below read those markers ONCE, at desc
//   CONSTRUCTION time (compile time for a `constexpr` table), and turn them into the POSITION of a
//   `BlockDeclaration` element. From then on the assembler has no `find`, no `replace` and no count.
//
// THE CONVENTION THAT MAKES THE ORDER PROVABLE
//   Where a literal declares N ordered blocks AND one `std140` block (`CullView` / `ResolveView` /
//   `ClusteredLightGrid`), the pre-F2 code spliced the N first and then the single one, i.e. by MARKER
//   INDEX. The manifest below therefore lists `[N ordered entries][the std140 entry]`, which assigns the
//   same block to the same marker index -- byte-identically, and for a reason that does not depend on
//   where the `.glsl` happens to put that marker.

// ── The two composition helpers this section adds ──────────────────────────────────────────────────
//
// The primitives themselves (`BlockPart`, `MakeMarkedProgramParts`, `JoinProgramParts`, ...) live in
// `Render/ShaderProgramDesc.h` and are used directly. These two exist only because THIS header's marker
// manifests are `std::array<FBlockSplice, N>` (the historical shape the `static_assert`s at the bottom
// count against), so they adapt that shape to a `BlockDeclaration` table.

/// @brief The `BlockDeclaration` parts of one `FBlockSplice` manifest, in the same order.
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, BlockCount> MakeBlockPartTable(
	const std::array<FBlockSplice, BlockCount>& Blocks) noexcept
{
	std::array<FShaderProgramPart, BlockCount> Parts{};
	for (std::size_t Index = 0u; Index < BlockCount; ++Index)
	{
		// The `Binding` travels with the block: a `std140` declaration re-defines `GD_UBO_BINDING`, a
		// storage block / push constant carries a literal slot in its own text and leaves it EMPTY.
		Parts[Index] = BlockPart(Blocks[Index].Glsl, Blocks[Index].Binding);
	}
	return Parts;
}

/// @brief The parts of a marker-carrying literal that does NOT begin with `#version`.
///
/// `[slice][block][slice]...[tail]` -- `2 * BlockCount + 1` parts, with the marker text consumed and every
/// surrounding byte preserved. This is `Render/ShaderProgramDesc.h`'s own `MakeMarkedProgramParts` with
/// `bFirstSliceIsPreamble == false`, reached through an explicit `Maho::` qualification because this
/// namespace declares a DIFFERENT `MakeMarkedProgramParts` (the `#version`-splitting one the cull pilot
/// uses, which would hide it).
template <std::size_t BlockCount>
[[nodiscard]] constexpr std::array<FShaderProgramPart, 2u * BlockCount + 1u> MakeMarkedSourceParts(
	std::string_view Literal, const std::array<FBlockSplice, BlockCount>& Blocks) noexcept
{
	return ::Maho::MakeMarkedProgramParts(Literal, MakeBlockPartTable(Blocks), false);
}

/// @brief An EMPTY fragment list, so a single-literal program reads as one argument list.
///
/// `MakeMarkedProgramParts` (this header's, which splits `#version` off and appends trailing fragments)
/// deduces its fragment count from this table, so a program compiled straight from a kernel literal
/// passes it unchanged instead of spelling a second overload.
inline constexpr std::array<std::string_view, 0> KNoShaderFragments = {};

/// @brief An EMPTY block list, for a literal that declares no generated block at all.
inline constexpr std::array<FBlockSplice, 0> KNoShaderBlocks = {};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The COMPUTE kernels compiled straight from ONE literal
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Each is `[Preamble = the literal's #version line][rest of the literal with each block at its marker]`,
// which is the pre-F2 `WithBlocks(Literal, Blocks)` byte for byte: the marker text is consumed, the
// declaration it stood for is spliced in its place, and every other byte is untouched.

/// @brief `GPUDriven.Hzb` -- the HZB downsample kernel plus its push constant.
inline constexpr auto KHzbProgramParts =
	MakeMarkedProgramParts(KHzbShader, KHzbShaderBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KHzbProgramDesc = {
	"GPUDriven.Hzb",
	EShaderStageType::Compute,
	KHzbProgramParts,
};
static_assert(CountBlockMarkers(KHzbShader) == KHzbShaderBlocks.size(),
	"`GPUDriven.Hzb`: one marker per generated block, or a declaration lands at an ambiguous position");
static_assert(CheckShaderProgramDesc(KHzbProgramDesc).IsLegal(),
	"`GPUDriven.Hzb` must satisfy the F2 assembly contract at BUILD time");
static_assert(KHzbProgramParts.size() == 2u * KHzbShaderBlocks.size() + 2u,
	"`GPUDriven.Hzb` is [preamble][head][push][tail] -- the count proves no text and no block was dropped");

/// @brief Assembles `GPUDriven.Hzb` (production path: the desc, through the renderer's ONE assembler).
[[nodiscard]] inline std::string BuildHzbShaderSource()
{
	return AssembleShaderProgram(KHzbProgramDesc);
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly, kept verbatim as the B7 reconciliation oracle.
[[nodiscard]] inline std::string BuildHzbShaderSourceLegacy()
{
	return WithBlocks(KHzbShader, KHzbShaderBlocks);
}

/// @brief `GPUDriven.DepthToColor` -- the depth -> RGBA8 bridge plus its push constant.
inline constexpr auto KDepthToColorProgramParts =
	MakeMarkedProgramParts(KDepthToColorShader, KDepthToColorShaderBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KDepthToColorProgramDesc = {
	"GPUDriven.DepthToColor",
	EShaderStageType::Compute,
	KDepthToColorProgramParts,
};
static_assert(CountBlockMarkers(KDepthToColorShader) == KDepthToColorShaderBlocks.size(),
	"`GPUDriven.DepthToColor`: one marker per generated block");
static_assert(CheckShaderProgramDesc(KDepthToColorProgramDesc).IsLegal(),
	"`GPUDriven.DepthToColor` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.DepthToColor`.
[[nodiscard]] inline std::string BuildDepthToColorShaderSource()
{
	return AssembleShaderProgram(KDepthToColorProgramDesc);
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly, kept verbatim as the B7 reconciliation oracle.
[[nodiscard]] inline std::string BuildDepthToColorShaderSourceLegacy()
{
	return WithBlocks(KDepthToColorShader, KDepthToColorShaderBlocks);
}

/// @brief `GPUDriven.Scatter` -- the delta-row fold plus its push constant.
inline constexpr auto KScatterProgramParts =
	MakeMarkedProgramParts(KScatterShader, KScatterShaderBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KScatterProgramDesc = {
	"GPUDriven.Scatter",
	EShaderStageType::Compute,
	KScatterProgramParts,
};
static_assert(CountBlockMarkers(KScatterShader) == KScatterShaderBlocks.size(),
	"`GPUDriven.Scatter`: one marker per generated block");
static_assert(CheckShaderProgramDesc(KScatterProgramDesc).IsLegal(),
	"`GPUDriven.Scatter` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.Scatter`.
[[nodiscard]] inline std::string BuildScatterShaderSource()
{
	return AssembleShaderProgram(KScatterProgramDesc);
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly, kept verbatim as the B7 reconciliation oracle.
[[nodiscard]] inline std::string BuildScatterShaderSourceLegacy()
{
	return WithBlocks(KScatterShader, KScatterShaderBlocks);
}

/// @brief `GPUDriven.PackSkinnedPool` -- the GPU skinning pool pack plus its push constant.
///
/// One marker, one generated declaration: `PackSkinnedPoolPush.block` owns the 48 B range, so the
/// pipeline layout's `PushConstantBytes` and the shader's `pc.uParams` / `pc.uMin` / `pc.uExtent` come from
/// ONE std430 pass (see `FGPUDrivenPackSkinnedPoolPush`'s `static_assert`s in `GPUDrivenInternal.h`).
inline constexpr auto KPackSkinnedPoolProgramParts =
	MakeMarkedProgramParts(KPackSkinnedPoolShader, KPackSkinnedPoolShaderBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KPackSkinnedPoolProgramDesc = {
	"GPUDriven.PackSkinnedPool",
	EShaderStageType::Compute,
	KPackSkinnedPoolProgramParts,
};
static_assert(CountBlockMarkers(KPackSkinnedPoolShader) == KPackSkinnedPoolShaderBlocks.size(),
	"`GPUDriven.PackSkinnedPool`: one marker per generated block");
static_assert(CheckShaderProgramDesc(KPackSkinnedPoolProgramDesc).IsLegal(),
	"`GPUDriven.PackSkinnedPool` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.PackSkinnedPool`.
///
/// There is deliberately NO `...Legacy()` oracle for this program, unlike the kernels above: those are
/// MIGRATIONS whose pre-F2 splice has to be reproduced byte for byte (that is what B7 grades), while this
/// kernel was born AFTER F2 -- it has no earlier text to reconcile against, so a second builder would be
/// dead code pretending to be a proof.
[[nodiscard]] inline std::string BuildPackSkinnedPoolShaderSource()
{
	return AssembleShaderProgram(KPackSkinnedPoolProgramDesc);
}

/// @brief `GPUDriven.MaterialClassify` -- the tile classifier: four storage blocks + the push constant.
inline constexpr auto KMaterialClassifyProgramParts =
	MakeMarkedProgramParts(KMaterialClassifyShader, KMaterialClassifyShaderBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KMaterialClassifyProgramDesc = {
	"GPUDriven.MaterialClassify",
	EShaderStageType::Compute,
	KMaterialClassifyProgramParts,
};
static_assert(CountBlockMarkers(KMaterialClassifyShader) == KMaterialClassifyShaderBlocks.size(),
	"`GPUDriven.MaterialClassify`: one marker per generated block");
static_assert(CheckShaderProgramDesc(KMaterialClassifyProgramDesc).IsLegal(),
	"`GPUDriven.MaterialClassify` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.MaterialClassify`.
[[nodiscard]] inline std::string BuildMaterialClassifyShaderSource()
{
	return AssembleShaderProgram(KMaterialClassifyProgramDesc);
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly, kept verbatim as the B7 reconciliation oracle.
[[nodiscard]] inline std::string BuildMaterialClassifyShaderSourceLegacy()
{
	return WithBlocks(KMaterialClassifyShader, KMaterialClassifyShaderBlocks);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The PHASE-2 re-test and the NODE-LAYER traversal (literal + shared snippets)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The five blocks of `GPUDriven.Phase2Cull`, in MARKER order.
///
/// The first four are the prologue's own storage blocks (`InstanceTable` 12 / `MeshRanges` 13 /
/// `DrawCommands` 14 / `DrawCount` 15, each with a LITERAL `binding` inside its generated text). The fifth
/// is the per-view `std140` block (`FGPUDrivenCullView`, 256 B) at descriptor slot `0`, whose declaration
/// the pre-F2 path spliced with `SubstituteBlockMarker(Source, 0u, KCullViewBlockGlsl)` -- i.e. with the
/// `Binding` token `"0"`.
inline constexpr std::array<FBlockSplice, 5> KPhase2ProgramBlocks = { {
	KPhase2ShaderPrologueBlocks[0],
	KPhase2ShaderPrologueBlocks[1],
	KPhase2ShaderPrologueBlocks[2],
	KPhase2ShaderPrologueBlocks[3],
	{ KCullViewBlockGlsl, "0" },
} };

/// @brief The fragments appended after the Phase-2 prologue, in append order.
inline constexpr std::array<std::string_view, 4> KPhase2ProgramFragments = { {
	KClusterLodCutGlsl,
	KSphereProjectionGlsl,
	KOccludedByPyramidGlsl,
	KPhase2ShaderEpilogue,
} };

/// @brief The parts of `GPUDriven.Phase2Cull`, in the exact byte order the program is compiled in.
inline constexpr auto KPhase2ProgramParts =
	MakeMarkedProgramParts(KPhase2ShaderPrologue, KPhase2ProgramBlocks, KPhase2ProgramFragments);

/// @brief THE description of the `GPUDriven.Phase2Cull` compute program.
inline constexpr FShaderProgramDesc KPhase2ProgramDesc = {
	"GPUDriven.Phase2Cull",
	EShaderStageType::Compute,
	KPhase2ProgramParts,
};
static_assert(CountBlockMarkers(KPhase2ShaderPrologue) == KPhase2ProgramBlocks.size(),
	"the Phase-2 prologue must carry exactly one marker per generated block, INCLUDING the per-view one");
static_assert(CheckShaderProgramDesc(KPhase2ProgramDesc).IsLegal(),
	"`KPhase2ProgramDesc` must satisfy the F2 assembly contract at BUILD time");
static_assert(KPhase2ProgramParts.size()
		== 2u * KPhase2ProgramBlocks.size() + 2u + KPhase2ProgramFragments.size(),
	"the Phase-2 part table must be [preamble][head][block][slice]... [tail][fragments]");

/// @brief Assembles `GPUDriven.Phase2Cull`: its description, through the renderer's ONE assembler.
[[nodiscard]] inline std::string BuildPhase2ShaderSource()
{
	return AssembleShaderProgram(KPhase2ProgramDesc);
}

/// @brief The four blocks of `GPUDriven.HierarchyCull`, in MARKER order (the per-view block last).
inline constexpr std::array<FBlockSplice, 4> KHierarchyCullProgramBlocks = { {
	KHierarchyCullShaderPrologueBlocks[0],
	KHierarchyCullShaderPrologueBlocks[1],
	KHierarchyCullShaderPrologueBlocks[2],
	{ KCullViewBlockGlsl, "0" },
} };

/// @brief The fragments appended after the hierarchy-cull prologue, in append order.
inline constexpr std::array<std::string_view, 3> KHierarchyCullProgramFragments = { {
	KSphereProjectionGlsl,
	KOccludedByPyramidGlsl,
	KHierarchyCullShaderBody,
} };

/// @brief The parts of `GPUDriven.HierarchyCull`.
inline constexpr auto KHierarchyCullProgramParts = MakeMarkedProgramParts(
	KHierarchyCullShaderPrologue, KHierarchyCullProgramBlocks, KHierarchyCullProgramFragments);

/// @brief THE description of the `GPUDriven.HierarchyCull` compute program.
inline constexpr FShaderProgramDesc KHierarchyCullProgramDesc = {
	"GPUDriven.HierarchyCull",
	EShaderStageType::Compute,
	KHierarchyCullProgramParts,
};
static_assert(CountBlockMarkers(KHierarchyCullShaderPrologue) == KHierarchyCullProgramBlocks.size(),
	"the hierarchy prologue must carry exactly one marker per generated block");
static_assert(CheckShaderProgramDesc(KHierarchyCullProgramDesc).IsLegal(),
	"`KHierarchyCullProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.HierarchyCull`.
[[nodiscard]] inline std::string BuildHierarchyCullShaderSource()
{
	return AssembleShaderProgram(KHierarchyCullProgramDesc);
}

/// @brief The ONE block `GPUDriven.BvhCull` declares: the per-view `CullView` at slot 0.
inline constexpr std::array<FBlockSplice, 1> KBvhCullProgramBlocks = { {
	{ KCullViewBlockGlsl, "0" },
} };

/// @brief The parts of `GPUDriven.BvhCull`: `[#version][SpatialAccel snippet][body with its block]`.
///
/// The `#version` line is its OWN literal here (the pre-F2 builder appended `"#version 450\n"` as a
/// string): neither the `SpatialAccel` snippet nor this plugin's body carries one, so a Preamble part is
/// the only place it can live.
inline constexpr auto KBvhCullProgramParts = ::Maho::JoinProgramParts(
	::Maho::MakePreambleParts("#version 450\n"),
	::Maho::MakeSourceParts(KSpatialBvhGlsl),
	MakeMarkedSourceParts(KBvhCullShaderBody, KBvhCullProgramBlocks));

/// @brief THE description of the `GPUDriven.BvhCull` compute program.
inline constexpr FShaderProgramDesc KBvhCullProgramDesc = {
	"GPUDriven.BvhCull",
	EShaderStageType::Compute,
	KBvhCullProgramParts,
};
static_assert(CountBlockMarkers(KBvhCullShaderBody) == KBvhCullProgramBlocks.size(),
	"the BVH traversal body must carry exactly one marker (the per-view block)");
static_assert(CountBlockMarkers(KSpatialBvhGlsl) == 0u,
	"the shared `SpatialAccel` snippet declares no generated block: its slots are literal in its text");
static_assert(CheckShaderProgramDesc(KBvhCullProgramDesc).IsLegal(),
	"`KBvhCullProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.BvhCull`.
[[nodiscard]] inline std::string BuildBvhCullShaderSource()
{
	return AssembleShaderProgram(KBvhCullProgramDesc);
}

/// @brief The four blocks of `GPUDriven.StreamingFeedback`, in MARKER order.
///
/// The three storage tables (`InstanceTable` 12 / `MeshRanges` 13 / `StreamingFeedback` 14) and then the
/// per-view `std140` block at slot `0` -- the SAME `FGPUDrivenCullView` upload the whole cull family binds.
inline constexpr std::array<FBlockSplice, 4> KStreamingFeedbackProgramBlocks = { {
	KStreamingFeedbackShaderBlocks[0],
	KStreamingFeedbackShaderBlocks[1],
	KStreamingFeedbackShaderBlocks[2],
	{ KCullViewBlockGlsl, "0" },
} };

/// @brief The parts of `GPUDriven.StreamingFeedback`.
inline constexpr auto KStreamingFeedbackProgramParts = MakeMarkedProgramParts(
	KStreamingFeedbackShader, KStreamingFeedbackProgramBlocks, KNoShaderFragments);

/// @brief THE description of the `GPUDriven.StreamingFeedback` compute program.
inline constexpr FShaderProgramDesc KStreamingFeedbackProgramDesc = {
	"GPUDriven.StreamingFeedback",
	EShaderStageType::Compute,
	KStreamingFeedbackProgramParts,
};
static_assert(CountBlockMarkers(KStreamingFeedbackShader) == KStreamingFeedbackProgramBlocks.size(),
	"the feedback kernel must carry exactly one marker per generated block, INCLUDING the per-view one");
static_assert(CheckShaderProgramDesc(KStreamingFeedbackProgramDesc).IsLegal(),
	"`KStreamingFeedbackProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.StreamingFeedback`.
[[nodiscard]] inline std::string BuildStreamingFeedbackShaderSource()
{
	return AssembleShaderProgram(KStreamingFeedbackProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The plan-B `NanoObject*` kernels (a shared prologue + shared snippets + the pass body)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Every pass is `[shared plan-B common (its per-view block)][shared projection / occlusion / helper
// snippets][this pass's body (its own storage blocks)]`. The snippets are COMPOSED, never copied: they are
// the single source of truth for the cluster arithmetic, so the four passes cannot drift apart.

/// @brief The block `KNanoCommonGlsl.glsl` declares (the per-view `CullView` at slot 0).
inline constexpr std::array<FBlockSplice, 1> KNanoCommonProgramBlocks = { {
	{ KCullViewBlockGlsl, "0" },
} };

/// @brief The shared plan-B prologue's parts: `[Preamble][head][CullView][tail]`.
inline constexpr auto KNanoCommonProgramParts =
	MakeMarkedProgramParts(KNanoCommonGlsl, KNanoCommonProgramBlocks, KNoShaderFragments);
static_assert(CountBlockMarkers(KNanoCommonGlsl) == KNanoCommonProgramBlocks.size(),
	"the plan-B common prologue must carry exactly one marker (the per-view block)");

/// @brief `GPUDriven.NanoInstanceCull` -- pass A, one lane per NANO OBJECT.
inline constexpr auto KNanoInstanceCullProgramParts = ::Maho::JoinProgramParts(KNanoCommonProgramParts,
	::Maho::MakeSourceParts(KSphereProjectionGlsl), ::Maho::MakeSourceParts(KOccludedByPyramidGlsl),
	::Maho::MakeSourceParts(KNanoHelpersGlsl),
	MakeMarkedSourceParts(KNanoInstanceCullShader, KNanoInstanceCullShaderBlocks));
inline constexpr FShaderProgramDesc KNanoInstanceCullProgramDesc = {
	"GPUDriven.NanoInstanceCull",
	EShaderStageType::Compute,
	KNanoInstanceCullProgramParts,
};
static_assert(CheckShaderProgramDesc(KNanoInstanceCullProgramDesc).IsLegal(),
	"`KNanoInstanceCullProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.NanoInstanceCull`.
[[nodiscard]] inline std::string BuildNanoInstanceCullShaderSource()
{
	return AssembleShaderProgram(KNanoInstanceCullProgramDesc);
}

/// @brief `GPUDriven.NanoNodeBfs` -- pass B, the bounded layer-synchronous BFS step.
inline constexpr auto KNanoNodeBfsProgramParts = ::Maho::JoinProgramParts(KNanoCommonProgramParts,
	::Maho::MakeSourceParts(KSphereProjectionGlsl), ::Maho::MakeSourceParts(KOccludedByPyramidGlsl),
	::Maho::MakeSourceParts(KNanoHelpersGlsl),
	MakeMarkedSourceParts(KNanoNodeBfsShader, KNanoNodeBfsShaderBlocks));
inline constexpr FShaderProgramDesc KNanoNodeBfsProgramDesc = {
	"GPUDriven.NanoNodeBfs",
	EShaderStageType::Compute,
	KNanoNodeBfsProgramParts,
};
static_assert(CheckShaderProgramDesc(KNanoNodeBfsProgramDesc).IsLegal(),
	"`KNanoNodeBfsProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.NanoNodeBfs`.
[[nodiscard]] inline std::string BuildNanoNodeBfsShaderSource()
{
	return AssembleShaderProgram(KNanoNodeBfsProgramDesc);
}

/// @brief `GPUDriven.NanoClusterCull` -- pass C, the exact per-cluster cut, cone, HZB and bucket write.
///
/// It is the ONLY plan-B pass that also concatenates `KClusterLodCutGlsl`: the pass-A / pass-B rejections
/// are conservative broad-phase prunes, so only the surviving candidates need the exact cut.
inline constexpr auto KNanoClusterCullProgramParts = ::Maho::JoinProgramParts(KNanoCommonProgramParts,
	::Maho::MakeSourceParts(KClusterLodCutGlsl), ::Maho::MakeSourceParts(KSphereProjectionGlsl),
	::Maho::MakeSourceParts(KOccludedByPyramidGlsl), ::Maho::MakeSourceParts(KNanoHelpersGlsl),
	MakeMarkedSourceParts(KNanoClusterCullShader, KNanoClusterCullShaderBlocks));
inline constexpr FShaderProgramDesc KNanoClusterCullProgramDesc = {
	"GPUDriven.NanoClusterCull",
	EShaderStageType::Compute,
	KNanoClusterCullProgramParts,
};
static_assert(CheckShaderProgramDesc(KNanoClusterCullProgramDesc).IsLegal(),
	"`KNanoClusterCullProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.NanoClusterCull`.
[[nodiscard]] inline std::string BuildNanoClusterCullShaderSource()
{
	return AssembleShaderProgram(KNanoClusterCullProgramDesc);
}

/// @brief `GPUDriven.NanoArgs` -- the 1-thread indirect-argument probe (prologue + one storage block).
inline constexpr auto KNanoArgsProgramParts = ::Maho::JoinProgramParts(KNanoCommonProgramParts,
	MakeMarkedSourceParts(KNanoArgsShader, KNanoArgsShaderBlocks));
inline constexpr FShaderProgramDesc KNanoArgsProgramDesc = {
	"GPUDriven.NanoArgs",
	EShaderStageType::Compute,
	KNanoArgsProgramParts,
};
static_assert(CheckShaderProgramDesc(KNanoArgsProgramDesc).IsLegal(),
	"`KNanoArgsProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.NanoArgs`.
[[nodiscard]] inline std::string BuildNanoArgsShaderSource()
{
	return AssembleShaderProgram(KNanoArgsProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The software rasteriser, the visibility buffer and the two resolve stages
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The two blocks of `GPUDriven.SwRaster`, in MARKER order: the 64-bit target, then the view block.
inline constexpr std::array<FBlockSplice, 2> KSwRasterProgramBlocks = { {
	KSwRasterShaderBlocks[0],
	{ KCullViewBlockGlsl, "0" },
} };

/// @brief The parts of `GPUDriven.SwRaster`.
inline constexpr auto KSwRasterProgramParts =
	MakeMarkedProgramParts(KSwRasterShader, KSwRasterProgramBlocks, KNoShaderFragments);

/// @brief THE description of the `GPUDriven.SwRaster` compute program.
inline constexpr FShaderProgramDesc KSwRasterProgramDesc = {
	"GPUDriven.SwRaster",
	EShaderStageType::Compute,
	KSwRasterProgramParts,
};
static_assert(CountBlockMarkers(KSwRasterShader) == KSwRasterProgramBlocks.size(),
	"the software rasteriser must carry exactly two markers (the 64-bit target and the view block)");
static_assert(CheckShaderProgramDesc(KSwRasterProgramDesc).IsLegal(),
	"`KSwRasterProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.SwRaster`.
[[nodiscard]] inline std::string BuildSwRasterShaderSource()
{
	return AssembleShaderProgram(KSwRasterProgramDesc);
}

/// @brief `GPUDriven.VisBuffer`'s VERTEX stage: three storage blocks, `#version` first.
inline constexpr auto KVisBufferVertexProgramParts =
	MakeMarkedProgramParts(KVisBufferVertexShader, KVisBufferVertexShaderBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KVisBufferVertexProgramDesc = {
	"GPUDriven.VisBufferVertex",
	EShaderStageType::Vertex,
	KVisBufferVertexProgramParts,
};
static_assert(CountBlockMarkers(KVisBufferVertexShader) == KVisBufferVertexShaderBlocks.size(),
	"the visibility-buffer vertex stage: one marker per generated block");
static_assert(CheckShaderProgramDesc(KVisBufferVertexProgramDesc).IsLegal(),
	"`KVisBufferVertexProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.VisBuffer`'s vertex stage.
[[nodiscard]] inline std::string BuildVisBufferVertexShaderSource()
{
	return AssembleShaderProgram(KVisBufferVertexProgramDesc);
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly, kept verbatim as the B7 reconciliation oracle.
[[nodiscard]] inline std::string BuildVisBufferVertexShaderSourceLegacy()
{
	return WithBlocks(KVisBufferVertexShader, KVisBufferVertexShaderBlocks);
}

/// @brief `GPUDriven.VisBuffer`'s FRAGMENT stage: the ID write, and NOTHING else (no block at all).
inline constexpr auto KVisBufferFragmentProgramParts =
	MakeMarkedProgramParts(KVisBufferFragmentShader, KNoShaderBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KVisBufferFragmentProgramDesc = {
	"GPUDriven.VisBufferFragment",
	EShaderStageType::Fragment,
	KVisBufferFragmentProgramParts,
};
static_assert(CountBlockMarkers(KVisBufferFragmentShader) == 0u,
	"the visibility-buffer fragment stage declares no generated block");
static_assert(CheckShaderProgramDesc(KVisBufferFragmentProgramDesc).IsLegal(),
	"`KVisBufferFragmentProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.VisBuffer`'s fragment stage.
[[nodiscard]] inline std::string BuildVisBufferFragmentShaderSource()
{
	return AssembleShaderProgram(KVisBufferFragmentProgramDesc);
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly (the bare literal), kept as the B7 oracle.
[[nodiscard]] inline std::string BuildVisBufferFragmentShaderSourceLegacy()
{
	return std::string(KVisBufferFragmentShader);
}

/// @brief The full-screen RESOLVE vertex stage, shared by `GPUDriven.VisResolve`, the thin-normal pass and
///        the depth bridge: one `#version` line and a full-screen triangle, no block at all.
inline constexpr auto KVisResolveVertexProgramParts =
	MakeMarkedProgramParts(KVisResolveVertexShader, KNoShaderBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KVisResolveVertexProgramDesc = {
	"GPUDriven.VisResolveVertex",
	EShaderStageType::Vertex,
	KVisResolveVertexProgramParts,
};
static_assert(CountBlockMarkers(KVisResolveVertexShader) == 0u,
	"the full-screen resolve vertex stage declares no generated block");
static_assert(CheckShaderProgramDesc(KVisResolveVertexProgramDesc).IsLegal(),
	"`KVisResolveVertexProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles the shared full-screen resolve vertex stage.
[[nodiscard]] inline std::string BuildVisResolveVertexShaderSource()
{
	return AssembleShaderProgram(KVisResolveVertexProgramDesc);
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly (the bare literal), kept as the B7 oracle.
[[nodiscard]] inline std::string BuildVisResolveVertexShaderSourceLegacy()
{
	return std::string(KVisResolveVertexShader);
}

/// @brief `GPUDriven.VisResolve`'s FRAGMENT stage: header + body (two storage blocks) + the resolve block.
///
/// The resolve block is the THIRD marker of the body literal, so it belongs to the SAME manifest: a
/// manifest that stopped at the two storage blocks would leave that marker in the tail as a GLSL comment
/// and the declaration would never reach `glslang`.
inline constexpr std::array<FBlockSplice, 3> KVisResolveFragmentProgramBlocks = { {
	KVisResolveFragmentBodyBlocks[0],
	KVisResolveFragmentBodyBlocks[1],
	{ KResolveBlockGlsl, "0" },
} };

inline constexpr auto KVisResolveFragmentProgramParts = ::Maho::JoinProgramParts(
	MakeMarkedProgramParts(KVisResolveFragmentHeader, KNoShaderBlocks, KNoShaderFragments),
	MakeMarkedSourceParts(KVisResolveFragmentBody, KVisResolveFragmentProgramBlocks));

/// @brief THE description of the `GPUDriven.VisResolve` fragment stage.
inline constexpr FShaderProgramDesc KVisResolveFragmentProgramDesc = {
	"GPUDriven.VisResolveFragment",
	EShaderStageType::Fragment,
	KVisResolveFragmentProgramParts,
};
static_assert(CountBlockMarkers(KVisResolveFragmentHeader) == 0u
		&& CountBlockMarkers(KVisResolveFragmentBody) == KVisResolveFragmentProgramBlocks.size(),
	"the resolve header declares nothing and the body carries one marker per block, the resolve one last");
static_assert(CheckShaderProgramDesc(KVisResolveFragmentProgramDesc).IsLegal(),
	"`KVisResolveFragmentProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.VisResolve`'s fragment stage.
[[nodiscard]] inline std::string BuildVisResolveFragmentSource()
{
	return AssembleShaderProgram(KVisResolveFragmentProgramDesc);
}

/// @brief `GPUDriven.EmitDepthTargets`'s fragment stage: the 64-bit read (slot 0) and the push constant.
inline constexpr auto KEmitDepthTargetsProgramParts = MakeMarkedProgramParts(
	KEmitDepthTargetsFragmentShader, KEmitDepthTargetsFragmentShaderBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KEmitDepthTargetsProgramDesc = {
	"GPUDriven.EmitDepthTargetsFragment",
	EShaderStageType::Fragment,
	KEmitDepthTargetsProgramParts,
};
static_assert(CountBlockMarkers(KEmitDepthTargetsFragmentShader)
		== KEmitDepthTargetsFragmentShaderBlocks.size(),
	"the depth bridge declares exactly two blocks (the read-only 64-bit target and the push constant)");
static_assert(CheckShaderProgramDesc(KEmitDepthTargetsProgramDesc).IsLegal(),
	"`KEmitDepthTargetsProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles the depth bridge's fragment stage.
[[nodiscard]] inline std::string BuildEmitDepthTargetsFragmentSource()
{
	return AssembleShaderProgram(KEmitDepthTargetsProgramDesc);
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly, kept verbatim as the B7 reconciliation oracle.
[[nodiscard]] inline std::string BuildEmitDepthTargetsFragmentSourceLegacy()
{
	return WithBlocks(KEmitDepthTargetsFragmentShader, KEmitDepthTargetsFragmentShaderBlocks);
}

/// @brief The three blocks of the auxiliary thin-normal stage, in MARKER order (the resolve block last).
///
/// The SAME `KResolveBlockGlsl` text `GPUDriven.VisResolve` splices: the block is uploaded ONCE per view
/// per frame and both stages read it at `set 0, binding 0`, so a drift between the two declarations would
/// be a silent re-interpretation of the same buffer.
inline constexpr std::array<FBlockSplice, 3> KThinNormalProgramBlocks = { {
	KThinNormalFragmentShaderBlocks[0],
	KThinNormalFragmentShaderBlocks[1],
	{ KResolveBlockGlsl, "0" },
} };

/// @brief The parts of the auxiliary thin-normal fragment stage.
inline constexpr auto KThinNormalProgramParts =
	MakeMarkedProgramParts(KThinNormalFragmentShader, KThinNormalProgramBlocks, KNoShaderFragments);

/// @brief THE description of the auxiliary thin-normal / roughness fragment stage.
inline constexpr FShaderProgramDesc KThinNormalProgramDesc = {
	"GPUDriven.EmitThinNormalRoughnessFragment",
	EShaderStageType::Fragment,
	KThinNormalProgramParts,
};
static_assert(CountBlockMarkers(KThinNormalFragmentShader) == KThinNormalProgramBlocks.size(),
	"the thin-normal stage must carry exactly one marker per generated block");
static_assert(CheckShaderProgramDesc(KThinNormalProgramDesc).IsLegal(),
	"`KThinNormalProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles the auxiliary thin-normal / roughness fragment stage.
[[nodiscard]] inline std::string BuildThinNormalFragmentSource()
{
	return AssembleShaderProgram(KThinNormalProgramDesc);
}

/// @brief `GPUDriven.ClusteredLightCull`'s three blocks, in MARKER order (the grid's uniform block last).
inline constexpr std::array<FBlockSplice, 3> KClusteredLightCullProgramBlocks = { {
	KClusteredLightCullShaderBlocks[0],
	KClusteredLightCullShaderBlocks[1],
	{ KClusteredLightGridBlockGlsl, "0" },
} };

/// @brief The parts of `GPUDriven.ClusteredLightCull`.
inline constexpr auto KClusteredLightCullProgramParts = MakeMarkedProgramParts(
	KClusteredLightCullShader, KClusteredLightCullProgramBlocks, KNoShaderFragments);

/// @brief THE description of the `GPUDriven.ClusteredLightCull` compute program.
inline constexpr FShaderProgramDesc KClusteredLightCullProgramDesc = {
	"GPUDriven.ClusteredLightCull",
	EShaderStageType::Compute,
	KClusteredLightCullProgramParts,
};
static_assert(CountBlockMarkers(KClusteredLightCullShader) == KClusteredLightCullProgramBlocks.size(),
	"the froxel binder must carry exactly one marker per generated block");
static_assert(CheckShaderProgramDesc(KClusteredLightCullProgramDesc).IsLegal(),
	"`KClusteredLightCullProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles `GPUDriven.ClusteredLightCull`.
[[nodiscard]] inline std::string BuildClusteredLightCullShaderSource()
{
	return AssembleShaderProgram(KClusteredLightCullProgramDesc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The DRAW stage family -- the three vertex contracts and the fragment variant ladder
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The POSITION-ONLY vertex stage (depth prepass / shadow map): one block per marker, no `#define`.
inline constexpr auto KPositionOnlyVertexProgramParts = MakeMarkedProgramParts(
	KVertexShaderPositionOnly, KVertexShaderPositionOnlyBlocks, KNoShaderFragments);
inline constexpr FShaderProgramDesc KPositionOnlyVertexProgramDesc = {
	"GPUDriven.DrawVertexPositionOnly",
	EShaderStageType::Vertex,
	KPositionOnlyVertexProgramParts,
};
static_assert(CountBlockMarkers(KVertexShaderPositionOnly) == KVertexShaderPositionOnlyBlocks.size(),
	"the position-only vertex stage: one marker per generated block");
static_assert(CheckShaderProgramDesc(KPositionOnlyVertexProgramDesc).IsLegal(),
	"`KPositionOnlyVertexProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles the position-only vertex stage (the depth-only / shadow-map contract).
[[nodiscard]] inline std::string BuildPositionOnlyVertexShaderSource()
{
	return AssembleShaderProgram(KPositionOnlyVertexProgramDesc);
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly, kept verbatim as the B7 reconciliation oracle.
[[nodiscard]] inline std::string BuildPositionOnlyVertexShaderSourceLegacy()
{
	return WithBlocks(KVertexShaderPositionOnly, KVertexShaderPositionOnlyBlocks);
}

/// @brief **DIAGNOSTIC-ONLY** -- the PRE-M2-A variant record, kept as the B7 oracle's INPUT.
///
/// Production code does not build one of these any more: the module owns an `FGpuDrivenDrawAxes` record and
/// calls `ResolveGpuDrivenDrawVariant`, and the assemblers below take the `FGpuDrivenDrawResolution` that
/// comes back. This struct survives for exactly two readers:
///   * `BuildDrawVertexShaderSourceLegacy` / `BuildDrawFragmentShaderSourceLegacy`, the verbatim pre-F2
///     assemblers `Samples/Sandbox`'s `B7_GPUDrivenCoreTests.h` reconciles the new bytes against, and
///   * the `...Source(const FDrawShaderVariant&)` compatibility overloads, which map its booleans onto the
///     14 axes (`MakeDrawAxes`) and then run the SAME resolver -- so an old-shaped call site still gets the
///     authoritative answer.
///
/// A field the axes cannot express is therefore IGNORED by the compatibility path: the six slot numbers and
/// `bClusteredLights`/`bFroxelLightGrid` collapse into `LocalLightMode`, and the slots are DERIVED (the
/// resolver's layout is the only arithmetic left). The B7 fixture computes the same numbers with the
/// historical formulas, so a drift between the two surfaces as a byte difference in the reconciliation.
struct FDrawShaderVariant
{
	/// @brief `true` compiles the Set 1 bindless header (`uAlbedo[]` at a runtime descriptor index).
	bool bBindless = true;

	/// @brief The optional vertex streams (`GD_VERTEX_TANGENT` / `GD_VERTEX_COLOR`), declared by BOTH stages.
	bool bTangent = false;
	bool bColor   = false;

	/// @brief The old behaviour switches, in the ORDER the pre-F2 builder emitted their `#define`s.
	bool bLinearOutput     = false;
	bool bEnvironment      = false;
	bool bClusteredLights  = false;
	bool bFroxelLightGrid  = false;
	bool bCsmShadow        = false;
	bool bSurfaceCacheGi   = false;
	bool bVirtualShadowMap = false;
	bool bIndirectLighting = false;
	bool bVoxelSdfAo       = false;

	/// @brief The environment block's `std140` slot (`FGpuDrivenDrawLayout::EnvironmentUniformSlot`).
	std::uint32_t EnvironmentSlot = 0u;

	/// @brief The SurfaceCache GI block's `std140` slot (`FGpuDrivenDrawLayout::GiUniformSlot`).
	std::uint32_t GiSlot = 0u;

	/// @brief The VSM block's `std140` slot (`...VsmUniformSlot`), and its sampled pool BINDING.
	std::uint32_t VsmSlot     = 0u;
	std::uint32_t VsmPoolSlot = 0u;

	/// @brief The indirect-radiance pair's first sampled BINDING (`...IndirectFirstRelativeSlot`).
	std::uint32_t IndirectSlot = 0u;

	/// @brief The VoxelSDF clipmap's first sampled BINDING, and how many cascades actually fit.
	///
	/// A count of `0` means "the channel does not fit this variant's slot budget", which is exactly when the
	/// pre-F2 builder emitted NO define at all -- so the two paths agree on the disarmed case too.
	std::uint32_t VoxelSdfSlot         = 0u;
	std::uint32_t VoxelSdfCascadeCount = 0u;
};

/// @brief The `VertexStreams` axis of a `(tangent, colour)` pair (the boolean form of `MakeStreamMask`).
[[nodiscard]] constexpr EGpuDrivenDrawStreamsType MakeVertexStreamsTypeFromBooleans(bool bTangent,
	bool bColor) noexcept
{
	if (bTangent && bColor)
	{
		return EGpuDrivenDrawStreamsType::TangentColor;
	}
	if (bTangent)
	{
		return EGpuDrivenDrawStreamsType::Tangent;
	}
	return bColor ? EGpuDrivenDrawStreamsType::Color : EGpuDrivenDrawStreamsType::PositionNormalUv0;
}

/// @brief The 14 axes an old-shaped `FDrawShaderVariant` denotes (the compatibility adapter).
///
/// The mapping is the plan's appendix A.3 without the bit word: one boolean per axis value. `PassType` is
/// always `Color` (a `FDrawShaderVariant` is only ever built for the colour stages), and the depth
/// convention / bias / blend are the defaults -- those three are PSO state the colour pipeline derives from
/// the consuming view, not from this record.
[[nodiscard]] inline FGpuDrivenDrawAxes MakeDrawAxes(const FDrawShaderVariant& Variant) noexcept
{
	FGpuDrivenDrawAxes Axes{};
	Axes.Pass = EGpuDrivenDrawPassType::Color;
	Axes.Output = Variant.bLinearOutput ? EGpuDrivenDrawOutputType::LinearHdr
										: EGpuDrivenDrawOutputType::Ldr;
	Axes.Environment = Variant.bEnvironment ? EGpuDrivenDrawEnvironmentType::Physical
											: EGpuDrivenDrawEnvironmentType::Off;
	Axes.ShadowAtlas = Variant.bCsmShadow ? EGpuDrivenDrawShadowAtlasType::CascadeAtlas
										  : EGpuDrivenDrawShadowAtlasType::Off;
	Axes.SunShadow = Variant.bVirtualShadowMap ? EGpuDrivenDrawSunShadowType::VirtualShadowMap
											   : EGpuDrivenDrawSunShadowType::Off;
	// The two light booleans are ONE axis: the froxel grid indexes the flat table, so it subsumes it.
	Axes.LocalLightMode = Variant.bFroxelLightGrid
		? EGpuDrivenDrawLocalLightType::FroxelGrid
		: (Variant.bClusteredLights ? EGpuDrivenDrawLocalLightType::FlatTable
									: EGpuDrivenDrawLocalLightType::None);
	Axes.IndirectDiffuse = Variant.bSurfaceCacheGi ? EGpuDrivenDrawGiType::SurfaceCache
												  : EGpuDrivenDrawGiType::Off;
	Axes.IndirectSpecular = Variant.bIndirectLighting ? EGpuDrivenDrawSpecularType::ScreenProbe
													  : EGpuDrivenDrawSpecularType::Off;
	Axes.AmbientOcclusion = Variant.bVoxelSdfAo ? EGpuDrivenDrawAoType::VoxelSdf
												: EGpuDrivenDrawAoType::Off;
	Axes.BlendMode = EGpuDrivenDrawBlendType::Opaque;
	Axes.DepthConvention = EGpuDrivenDrawDepthType::ReverseZ;
	Axes.DepthBias = EGpuDrivenDrawBiasType::Off;
	Axes.VertexStreams = MakeVertexStreamsTypeFromBooleans(Variant.bTangent, Variant.bColor);
	Axes.BindlessMaterials = Variant.bBindless ? EGpuDrivenDrawBindlessType::On
											   : EGpuDrivenDrawBindlessType::Off;
	return Axes;
}

/// @brief The blocks `KVertexShaderBody.glsl` declares, in MARKER order.
///
/// The two storage tables (instance / mesh range) and the 96 B `Push` range. The vertex stage reads the
/// SAME `FGPUDrivenDrawPush` the fragment stage reads, so both splice the one `Shaders/Blocks/DrawPush.block`
/// text.
inline constexpr std::array<FBlockSplice, 3> KDrawVertexProgramBlocks = { {
	KVertexShaderBodyBlocks[0],
	KVertexShaderBodyBlocks[1],
	KVertexShaderBodyBlocks[2],
} };

/// @brief The `FShaderDefine` list of one resolution (the assembler's typed view of the same entries).
///
/// The desc's `Defines` span may not outlive this array, which is why it is a LOCAL of the assembler that
/// consumes it immediately (`AssembleShaderProgram` copies the bytes before returning) -- the lifetime rule
/// `Render/ShaderProgramDesc.h` states for every desc.
template <std::size_t Capacity>
[[nodiscard]] inline std::uint32_t FillShaderDefines(const FGpuDrivenDrawDefineSet& Defines,
	std::array<FShaderDefine, Capacity>& Out) noexcept
{
	static_assert(Capacity >= KGpuDrivenDrawMaxDefines,
		"the local FShaderDefine buffer must be able to hold every entry of a define set");
	const std::uint32_t Count = (Defines.Count < Capacity) ? Defines.Count : 0u;
	for (std::uint32_t Index = 0u; Index < Count; ++Index)
	{
		Out[Index] = FShaderDefine{ Defines.Entries[Index].GetName(), Defines.Entries[Index].GetValue() };
	}
	return Count;
}

/// @brief Assembles the DEFAULT draw vertex stage from a RESOLVED variant.
///
/// The vertex stage is the ONE place in this family whose `#version` line is the whole prologue
/// (`KVertexShaderHeader` is exactly `#version 450\n`), so its two stream defines go through
/// `FShaderProgramDesc::Defines` -- the assembler emits them immediately after that line, which is byte for
/// byte where the pre-F2 builder appended them. (The fragment / decal stages cannot use that slot: their
/// headers carry `#extension` BEFORE the variant defines; see `DrawShaderVariants.h`'s file comment.)
[[nodiscard]] inline std::string BuildDrawVertexShaderSource(const FGpuDrivenDrawResolution& Resolution)
{
	static_assert(KVertexShaderHeader == std::string_view("#version 450\n"),
		"`Defines` lands directly after the Preamble's FIRST line: the vertex header must be exactly that "
		"line, or the emitted bytes move (and every cached SPIR-V with them)");

	std::vector<FShaderProgramPart> Parts;
	Parts.reserve(8u);
	Parts.push_back(PreamblePart(KVertexShaderHeader));
	const auto BodyBlocks = MakeBlockPartTable(KDrawVertexProgramBlocks);
	AppendMarkedProgramParts(Parts, KVertexShaderBody, BodyBlocks);

	std::array<FShaderDefine, KGpuDrivenDrawMaxDefines> Defines{};
	const std::uint32_t DefineCount = FillShaderDefines(Resolution.Defines, Defines);
	const FShaderProgramDesc Desc{ "GPUDriven.DrawVertex", EShaderStageType::Vertex, Parts,
		std::span<const FShaderDefine>(Defines.data(), static_cast<std::size_t>(DefineCount)) };
	return AssembleShaderProgram(Desc);
}

/// @brief The compatibility entry point: an old-shaped `FDrawShaderVariant` resolved into the same path.
[[nodiscard]] inline std::string BuildDrawVertexShaderSource(const FDrawShaderVariant& Variant)
{
	return BuildDrawVertexShaderSource(ResolveGpuDrivenDrawVariant(EGpuDrivenDrawShaderType::DrawVertex,
		MakeDrawAxes(Variant), EShaderPlatformType::Vulkan12));
}

/// @brief The DEPTH-ONLY vertex stage: `[#version][the position-only body with its three blocks]`.
///
/// It emits NO `#define` at all -- the `DepthOnlyVertex` usage table's every axis is either
/// `NotApplicable` (a colour channel a depth-only pass cannot have) or `Consumed` only through the LAYOUT /
/// STATE it shares with `EnsureDrawPipeline`. The resolution is taken (and its legality asserted by the
/// caller) so the type's signature is uniform with the other two stages.
[[nodiscard]] inline std::string BuildDepthOnlyVertexShaderSource(const FGpuDrivenDrawResolution& Resolution)
{
	(void)Resolution;
	static_assert(KPositionOnlyVertexProgramDesc.Defines.empty(),
		"the depth-only stage must emit no define: if this ever changes, its axes are no longer pinned by "
		"legality and `KDepthOnlyVertexAxes` has to be re-derived");
	MAHO_CHECKF(Resolution.Axes.Pass == EGpuDrivenDrawPassType::DepthOnly,
		"`BuildDepthOnlyVertexShaderSource` was handed a COLOR resolution: the depth-only stage has no "
		"fragment stage and no colour attachment, so a colour variant cannot produce it");
	return BuildPositionOnlyVertexShaderSource();
}


/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly of the draw vertex stage, kept as the B7 oracle.
[[nodiscard]] inline std::string BuildDrawVertexShaderSourceLegacy(const FDrawShaderVariant& Variant)
{
	std::string Source;
	Source.reserve(KVertexShaderHeader.size() + KVertexShaderBody.size() + 64u);
	Source.append(KVertexShaderHeader);
	if (Variant.bTangent)
	{
		Source.append("#define GD_VERTEX_TANGENT 1\n");
	}
	if (Variant.bColor)
	{
		Source.append("#define GD_VERTEX_COLOR 1\n");
	}
	Source.append(KVertexShaderBody);
	SpliceBlockMarkers(Source, KVertexShaderBodyBlocks);
	return Source;
}

/// @brief The two blocks `KFragmentShaderBodyPart1.glsl` declares, in MARKER order: the push, then the
///        cascade block (`0`, inside its `#ifdef GD_CSM_SHADOW` region).
inline constexpr std::array<FBlockSplice, 2> KDrawFragmentPart1ProgramBlocks = { {
	KFragmentShaderBodyPart1Blocks[0],
	{ KShadowBlockGlsl, "0" },
} };

/// @brief The ONE block `KFragmentShaderBodyVsm.glsl` declares, spliced through the `GD_VSM_BINDING` macro.
inline constexpr std::array<FBlockSplice, 1> KDrawFragmentVsmProgramBlocks = { {
	{ KVsmBlockGlsl, "GD_VSM_BINDING" },
} };

/// @brief The ONE block `KFragmentShaderBodyPart1SurfaceCacheGi.glsl` declares (`GD_GI_BINDING`).
inline constexpr std::array<FBlockSplice, 1> KDrawFragmentGiProgramBlocks = { {
	{ KSurfaceCacheGiBlockGlsl, "GD_GI_BINDING" },
} };

static_assert(CountBlockMarkers(KFragmentShaderBodyPart1) == KDrawFragmentPart1ProgramBlocks.size(),
	"the fragment body's first piece must carry exactly two markers (the push and the cascade block)");
static_assert(CountBlockMarkers(KFragmentShaderBodyVsm) == KDrawFragmentVsmProgramBlocks.size(),
	"the VSM half must carry exactly one marker (the VSM block)");
static_assert(CountBlockMarkers(KFragmentShaderBodyPart1SurfaceCacheGi)
		== KDrawFragmentGiProgramBlocks.size(),
	"the GI piece must carry exactly one marker (the SurfaceCacheGi block)");

/// @brief Assembles the DRAW fragment stage from a RESOLVED variant.
///
/// `[Preamble = header + the variant's defines][the unified BRDF][the capsule light model][body piece 1
/// with its push + cascade blocks][the environment block][the probe radiance][the Cook-Torrance helpers]
/// [(VSM) the sampling snippet + the VSM half with its block][the GI piece with its block][pieces 2..5]`.
///
/// The order is the pre-F2 append order, byte for byte: the fragment pieces must be concatenated in an
/// order `glslang` accepts (piece 1 OPENS the `#ifdef GD_ENVIRONMENT` region piece 2 closes, the froxel
/// grid must sit at file scope before `main()` opens, ...), and the `#define`s must all precede every
/// non-preprocessor token.
///
/// THE DEFINES come from `Resolution.Defines` and nowhere else: their names, their order and their numeric
/// values are the resolver's verdict, and `AppendGpuDrivenVariantDefines` (the ONE function in the engine
/// that spells a `#define` line for this family) renders them at the position the pre-M2-A builder used.
/// They cannot go through `FShaderProgramDesc::Defines` here: the bindless header literal carries
/// `#extension` + the Set 1 `uAlbedo[]` declaration BEFORE the variant defines, and both
/// `B7_GPUDrivenCoreTests.h` and this batch's 16,384-bit-pattern reconciliation pin that order byte for
/// byte (see `DrawShaderVariants.h`'s file comment for the full argument).
[[nodiscard]] inline std::string BuildDrawFragmentShaderSource(const FGpuDrivenDrawResolution& Resolution)
{
	std::string Preamble(Resolution.Axes.BindlessMaterials == EGpuDrivenDrawBindlessType::On
			? KFragmentShaderHeaderBindless
			: KFragmentShaderHeaderPlain);
	Preamble.reserve(Preamble.size() + 512u);
	AppendGpuDrivenVariantDefines(Resolution.Defines, Preamble);

	// The environment block's slot token: emitted IMMEDIATELY before the declaration that reads it, because
	// the preprocessor expands `GD_UBO_BINDING` in textual order and the cascade block spliced above
	// re-defines the same macro for its own declaration.
	const std::string EnvironmentToken = std::to_string(Resolution.Layout.EnvironmentUniformSlot);

	std::vector<FShaderProgramPart> Parts;
	Parts.reserve(24u);
	Parts.push_back(PreamblePart(Preamble));
	Parts.push_back(SourcePart(KUnifiedBrdfGlsl));
	Parts.push_back(SourcePart(KCapsuleLightCommonGlsl));
	const auto Part1Blocks = MakeBlockPartTable(KDrawFragmentPart1ProgramBlocks);
	AppendMarkedProgramParts(Parts, KFragmentShaderBodyPart1, Part1Blocks);
	Parts.push_back(BlockPart(KEnvBlockGlsl, EnvironmentToken));
	Parts.push_back(SourcePart(KFragmentShaderBodyPart1ReflectionProbe));
	Parts.push_back(SourcePart(KFragmentShaderBodyPart1Brdf));
	if (Resolution.Axes.SunShadow != EGpuDrivenDrawSunShadowType::Off)
	{
		// `KVsmSamplingGlsl` is the mechanism's own CONSUMER snippet (a run-time `std::string`): the page
		// table at `binding = 19`, the virtual -> physical translation with the mip-chain fallback, the
		// single-tap compare and the SMRT cone. With the axis off it is not appended at all, so every
		// pre-existing variant keeps its exact bytes.
		Parts.push_back(SourcePart(KVsmSamplingGlsl));
		const auto VsmBlocks = MakeBlockPartTable(KDrawFragmentVsmProgramBlocks);
		AppendMarkedProgramParts(Parts, KFragmentShaderBodyVsm, VsmBlocks);
	}
	const auto GiBlocks = MakeBlockPartTable(KDrawFragmentGiProgramBlocks);
	AppendMarkedProgramParts(Parts, KFragmentShaderBodyPart1SurfaceCacheGi, GiBlocks);
	Parts.push_back(SourcePart(KFragmentShaderBodyPart2));
	Parts.push_back(SourcePart(KFragmentShaderBodyVoxelSdfAo));
	Parts.push_back(SourcePart(KFragmentShaderBodyPart2FroxelGrid));
	Parts.push_back(SourcePart(KFragmentShaderBodyPart3));
	Parts.push_back(SourcePart(KFragmentShaderBodyPart3Arms));
	Parts.push_back(SourcePart(KFragmentShaderBodyPart3Foliage));
	Parts.push_back(SourcePart(KFragmentShaderBodyPart4));
	Parts.push_back(SourcePart(KFragmentShaderBodyPart5));

	const FShaderProgramDesc Desc{ "GPUDriven.DrawFragment", EShaderStageType::Fragment, Parts };
	return AssembleShaderProgram(Desc);
}

/// @brief The compatibility entry point: an old-shaped `FDrawShaderVariant` resolved into the same path.
[[nodiscard]] inline std::string BuildDrawFragmentShaderSource(const FDrawShaderVariant& Variant)
{
	return BuildDrawFragmentShaderSource(ResolveGpuDrivenDrawVariant(
		EGpuDrivenDrawShaderType::DrawFragment, MakeDrawAxes(Variant), EShaderPlatformType::Vulkan12));
}

/// @note **DIAGNOSTIC-ONLY** -- the PRE-F2 assembly of the draw fragment stage, kept as the B7 oracle.
[[nodiscard]] inline std::string BuildDrawFragmentShaderSourceLegacy(const FDrawShaderVariant& Variant)
{
	std::string Source;
	Source.reserve(KFragmentShaderHeaderBindless.size() + KUnifiedBrdfGlsl.size()
		+ KFragmentShaderBodyPart1.size() + KFragmentShaderBodyPart1ReflectionProbe.size()
		+ KFragmentShaderBodyPart1Brdf.size() + KFragmentShaderBodyPart1SurfaceCacheGi.size()
		+ KFragmentShaderBodyPart2.size() + KFragmentShaderBodyPart2FroxelGrid.size()
		+ KFragmentShaderBodyVoxelSdfAo.size() + KFragmentShaderBodyPart3.size()
		+ KFragmentShaderBodyPart3Arms.size() + KFragmentShaderBodyPart3Foliage.size()
		+ KFragmentShaderBodyPart4.size() + KFragmentShaderBodyPart5.size()
		+ KFragmentShaderBodyVsm.size() + KVsmSamplingGlsl.size()
		+ std::string_view{ KEnvBlockGlsl }.size() + std::string_view{ KShadowBlockGlsl }.size()
		+ std::string_view{ KSurfaceCacheGiBlockGlsl }.size() + 512u);
	Source.append(Variant.bBindless ? KFragmentShaderHeaderBindless : KFragmentShaderHeaderPlain);
	if (Variant.bLinearOutput)
	{
		Source.append("#define GD_LINEAR_OUTPUT 1\n");
	}
	if (Variant.bEnvironment)
	{
		Source.append("#define GD_ENVIRONMENT 1\n");
	}
	if (Variant.bClusteredLights)
	{
		Source.append("#define GD_CLUSTERED_LIGHTS 1\n");
	}
	if (Variant.bFroxelLightGrid)
	{
		Source.append("#define GD_FROXEL_LIGHT_GRID 1\n");
	}
	if (Variant.bCsmShadow)
	{
		Source.append("#define GD_CSM_SHADOW 1\n");
	}
	if (Variant.bSurfaceCacheGi)
	{
		Source.append("#define GD_SURFACE_CACHE_GI 1\n");
		Source.append(Variant.bCsmShadow ? "#define GD_GI_TEX_BINDING 5\n"
										 : "#define GD_GI_TEX_BINDING 4\n");
		Source.append("#define GD_GI_BINDING ");
		Source.append(std::to_string(Variant.GiSlot));
		Source.append("\n");
	}
	if (Variant.bTangent)
	{
		Source.append("#define GD_VERTEX_TANGENT 1\n");
	}
	if (Variant.bColor)
	{
		Source.append("#define GD_VERTEX_COLOR 1\n");
	}
	if (Variant.bVirtualShadowMap)
	{
		Source.append("#define GD_VIRTUAL_SHADOW_MAP 1\n");
		Source.append("#define GD_VSM_BINDING ");
		Source.append(std::to_string(Variant.VsmSlot));
		Source.append("\n");
		Source.append("#define GD_VSM_POOL_BINDING ");
		Source.append(std::to_string(Variant.VsmPoolSlot));
		Source.append("\n");
	}
	if (Variant.bIndirectLighting)
	{
		Source.append("#define GD_INDIRECT_LIGHTING 1\n");
		Source.append("#define GD_INDIRECT_TEX_BINDING ");
		Source.append(std::to_string(Variant.IndirectSlot));
		Source.append("\n");
	}
	if (Variant.bVoxelSdfAo && Variant.VoxelSdfCascadeCount > 0u)
	{
		Source.append("#define GD_VOXEL_SDF_AO 1\n");
		Source.append("#define GD_VOXEL_SDF_TEX_BINDING ");
		Source.append(std::to_string(Variant.VoxelSdfSlot));
		Source.append("\n");
		Source.append("#define GD_VOXEL_SDF_CASCADE_COUNT ");
		Source.append(std::to_string(Variant.VoxelSdfCascadeCount));
		Source.append("\n");
	}
	Source.append(KUnifiedBrdfGlsl);
	Source.append(KCapsuleLightCommonGlsl);
	Source.append(KFragmentShaderBodyPart1);
	SpliceBlockMarkers(Source, KFragmentShaderBodyPart1Blocks);
	SubstituteBlockMarker(Source, 0u, KShadowBlockGlsl);
	Source.append("#undef GD_UBO_BINDING\n#define GD_UBO_BINDING ");
	Source.append(std::to_string(Variant.EnvironmentSlot));
	Source.append("\n");
	Source.append(KEnvBlockGlsl);
	Source.append(KFragmentShaderBodyPart1ReflectionProbe);
	Source.append(KFragmentShaderBodyPart1Brdf);
	if (Variant.bVirtualShadowMap)
	{
		Source.append(KVsmSamplingGlsl);
		Source.append(KFragmentShaderBodyVsm);
		SubstituteBlockMarker(Source, "GD_VSM_BINDING", KVsmBlockGlsl);
	}
	Source.append(KFragmentShaderBodyPart1SurfaceCacheGi);
	SubstituteBlockMarker(Source, "GD_GI_BINDING", KSurfaceCacheGiBlockGlsl);
	Source.append(KFragmentShaderBodyPart2);
	Source.append(KFragmentShaderBodyVoxelSdfAo);
	Source.append(KFragmentShaderBodyPart2FroxelGrid);
	Source.append(KFragmentShaderBodyPart3);
	Source.append(KFragmentShaderBodyPart3Arms);
	Source.append(KFragmentShaderBodyPart3Foliage);
	Source.append(KFragmentShaderBodyPart4);
	Source.append(KFragmentShaderBodyPart5);
	return Source;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The DEFERRED DECAL pair
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The maximum byte count the emitted `Corners[36]` declaration can occupy.
///
/// 36 corners x (4 spaces + `vec3(` + three `-1.0`/`1.0` components + two separators + `)` + a
/// terminator) = under 1 200 B, plus the 37-byte header. The array is deliberately oversized: the exact
/// size is `KDecalCornerTableText.Size`, and a `static_assert` proves it fits.
inline constexpr std::size_t KDecalCornerTableCapacity = 1600u;

/// @brief The emitted `const vec3 Corners[36] = vec3[36](...)` text, in a `constexpr`-buildable form.
///
/// It is a `char` buffer rather than a `std::string` because a `constexpr std::string` VARIABLE is
/// ill-formed (a constant expression may not leave an allocation behind), and because the alternative --
/// emitting the table at run time -- would make the decal VERTEX desc non-`constexpr` for a reason that
/// has nothing to do with the program's shape.
struct FDecalCornerTableText
{
	/// @brief The bytes, NUL-free and valid for `Bytes[0, Size)`.
	std::array<char, KDecalCornerTableCapacity> Bytes{};

	/// @brief How many bytes of `Bytes` the declaration uses.
	std::size_t Size = 0u;
};

/// @brief Appends `Piece` to `Text` (the ONE write primitive of the emitter below).
constexpr void AppendDecalCornerText(FDecalCornerTableText& Text, std::string_view Piece) noexcept
{
	for (std::size_t Index = 0u; Index < Piece.size(); ++Index)
	{
		Text.Bytes[Text.Size + Index] = Piece[Index];
	}
	Text.Size += Piece.size();
}

/// @brief Emits the corner table EXACTLY as `BuildDecalProxyCornerTable` does, at COMPILE time.
[[nodiscard]] constexpr FDecalCornerTableText MakeDecalCornerTableText() noexcept
{
	FDecalCornerTableText Text{};
	AppendDecalCornerText(Text, "const vec3 Corners[36] = vec3[36](\n");
	for (std::uint32_t Triangle = 0u; Triangle < KGPUDrivenDecalProxyTriangleCount; ++Triangle)
	{
		for (std::uint32_t Index = 0u; Index < 3u; ++Index)
		{
			const FVec3& Corner = DecalProxyCorner(Triangle, Index);
			AppendDecalCornerText(Text, "    vec3(");
			AppendDecalCornerText(Text, DecalProxyGlslComponent(Corner.X));
			AppendDecalCornerText(Text, ", ");
			AppendDecalCornerText(Text, DecalProxyGlslComponent(Corner.Y));
			AppendDecalCornerText(Text, ", ");
			AppendDecalCornerText(Text, DecalProxyGlslComponent(Corner.Z));
			AppendDecalCornerText(Text, ")");
			// One line per TRIANGLE (three corners), matching the layout a reader expects of `Corners[36]`.
			const bool bLastCornerOfTriangle = (Index == 2u);
			const bool bLastCornerOfCube =
				bLastCornerOfTriangle && (Triangle + 1u == KGPUDrivenDecalProxyTriangleCount);
			AppendDecalCornerText(Text, bLastCornerOfCube ? std::string_view(");\n")
				: (bLastCornerOfTriangle                      ? std::string_view(",\n")
															  : std::string_view(", ")));
		}
	}
	return Text;
}

/// @brief The emitted corner-table declaration (the ONE text the decal vertex stage splices).
inline constexpr FDecalCornerTableText KDecalCornerTableText = MakeDecalCornerTableText();
static_assert(KDecalCornerTableText.Size <= KDecalCornerTableCapacity,
	"the emitted corner table must fit `KDecalCornerTableCapacity`");
inline constexpr std::string_view KDecalCornerTableGlsl{ KDecalCornerTableText.Bytes.data(),
	KDecalCornerTableText.Size };

/// @brief Where `KDecalVertexShader` expects its `Corners[36]` declaration.
inline constexpr std::size_t KDecalCornerPlaceholderAt = KDecalVertexShader.find("DECAL_PROXY_CORNERS_GLSL");
static_assert(KDecalCornerPlaceholderAt != std::string_view::npos,
	"the decal vertex stage must keep its `DECAL_PROXY_CORNERS_GLSL` placeholder: without it the stage "
	"compiles with no `Corners` declaration at all");

/// @brief The length of the placeholder token (asserted, so the split cannot drift from the literal).
inline constexpr std::size_t KDecalCornerPlaceholderLength = std::string_view("DECAL_PROXY_CORNERS_GLSL").size();
static_assert(KDecalVertexShader.substr(KDecalCornerPlaceholderAt, KDecalCornerPlaceholderLength)
		== std::string_view("DECAL_PROXY_CORNERS_GLSL"),
	"the placeholder is split out by length: it must match at that position");

/// @brief The parts of the decal VERTEX stage.
///
/// `[#version][decal common = the push constant][stage head][the corner table][stage tail]`. The `#version`
/// line is its OWN literal here: the stage texts never carry one (a literal that also began with `#version`
/// produced two, and `glslang` rejects the second -- which is why the decal pass never drew a pixel before
/// that round).
inline constexpr auto KDecalVertexProgramParts = ::Maho::JoinProgramParts(
	::Maho::MakePreambleParts("#version 450\n"),
	MakeMarkedSourceParts(KDecalCommonGlsl, KDecalCommonGlslBlocks),
	::Maho::MakeSourceParts(KDecalVertexShader.substr(0u, KDecalCornerPlaceholderAt)),
	::Maho::MakeSourceParts(KDecalCornerTableGlsl),
	::Maho::MakeSourceParts(
		KDecalVertexShader.substr(KDecalCornerPlaceholderAt + KDecalCornerPlaceholderLength)));

/// @brief THE description of the decal VERTEX stage.
inline constexpr FShaderProgramDesc KDecalVertexProgramDesc = {
	"GPUDriven.DeferredDecalVertex",
	EShaderStageType::Vertex,
	KDecalVertexProgramParts,
};
static_assert(CountBlockMarkers(KDecalCommonGlsl) == KDecalCommonGlslBlocks.size(),
	"the shared decal literal declares exactly one generated block (the 128 B push constant)");
static_assert(CheckShaderProgramDesc(KDecalVertexProgramDesc).IsLegal(),
	"`KDecalVertexProgramDesc` must satisfy the F2 assembly contract at BUILD time");

/// @brief Assembles the decal VERTEX stage.
[[nodiscard]] inline std::string BuildDecalVertexSource()
{
	return AssembleShaderProgram(KDecalVertexProgramDesc);
}

/// @brief The ONE block the decal fragment's stage literal declares: the cascade block (`0`).
inline constexpr std::array<FBlockSplice, 1> KDecalFragmentProgramBlocks = { {
	{ KShadowBlockGlsl, "0" },
} };
static_assert(CountBlockMarkers(KDecalFragmentShader) == KDecalFragmentProgramBlocks.size(),
	"the decal fragment stage declares exactly one generated block (inside `#ifdef GD_DECAL_CSM_SHADOW`)");

/// @brief Assembles the decal FRAGMENT stage from a RESOLVED variant (M2-A: the same primitive as draw).
///
/// `GD_DECAL_CSM_SHADOW` adds the cascade atlas + the shadow block; `GD_DECAL_LOCAL_LIGHTS` adds the
/// clustered light table at `binding = 13`; `GD_DECAL_MODULATE` selects UE's `BLEND_Modulate` colour write
/// (`mix(vec3(1), Albedo.rgb, Opacity)`) instead of the lit alpha-blend one; `GD_DECAL_DEBUG_STAGE` is the
/// DEVELOPMENT-ONLY stage probe (an environment variable, passed into the resolver so it stays part of the
/// ONE emission list).
///
/// The `#extension` line must follow `#version` and precede every non-preprocessor token, so it belongs to
/// the `Preamble` part and never to a stage literal. The variant defines follow it (the pre-M2-A order,
/// byte for byte -- see `DrawShaderVariants.h`'s file comment for why they cannot ride
/// `FShaderProgramDesc::Defines`), rendered by the ONE shared emitter from
/// `FGpuDrivenDecalResolution::Defines`. The environment block is a `SourceText` part, NOT a
/// `BlockDeclaration`: `KDecalCommonGlsl` already aliases `GD_UBO_BINDING` to `GD_DECAL_ENV_BINDING`, so no
/// `#undef` / `#define` pair may be emitted in front of it.
[[nodiscard]] inline std::string BuildDecalFragmentSource(bool bCsmShadow, bool bLocalLights,
	bool bModulate = false)
{
	FGpuDrivenDecalAxes Axes{};
	Axes.bCsmShadow   = bCsmShadow;
	Axes.bLocalLights = bLocalLights;
	Axes.bModulate    = bModulate;
	// The stage probe is a DEVELOPMENT-ONLY environment switch: it is passed to the resolver (rather than
	// appended here) so that "which macros this stage emits" still has exactly ONE answer.
	const FGpuDrivenDecalResolution Resolution = ResolveGpuDrivenDecalVariant(Axes,
		EShaderPlatformType::Vulkan12, DecalDebugStageRequested());

	std::string Preamble;
	Preamble.reserve(192u);
	Preamble.append("#version 450\n");
	Preamble.append("#extension GL_EXT_nonuniform_qualifier : enable\n");
	AppendGpuDrivenVariantDefines(Resolution.Defines, Preamble);

	std::vector<FShaderProgramPart> Parts;
	Parts.reserve(12u);
	Parts.push_back(PreamblePart(Preamble));
	const auto CommonBlocks = MakeBlockPartTable(KDecalCommonGlslBlocks);
	AppendMarkedProgramParts(Parts, KDecalCommonGlsl, CommonBlocks);
	// The capsule light model: the decal's local-light arm evaluates UE's `IntegrateLight` exactly like the
	// opaque path does, and this stage does NOT include the opaque path's literals, so the shared block is
	// composed in here too (one definition, two stages).
	Parts.push_back(SourcePart(KCapsuleLightCommonGlsl));
	// THE ENVIRONMENT BLOCK: the SAME generated text the opaque stage splices before its body.
	Parts.push_back(SourcePart(KEnvBlockGlsl));
	const auto FragmentBlocks = MakeBlockPartTable(KDecalFragmentProgramBlocks);
	AppendMarkedProgramParts(Parts, KDecalFragmentShader, FragmentBlocks);
	Parts.push_back(SourcePart(KDecalFragmentBody));
	Parts.push_back(SourcePart(KDecalFragmentBodyLighting));

	const FShaderProgramDesc Desc{ "GPUDriven.DeferredDecalFragment", EShaderStageType::Fragment, Parts };
	return AssembleShaderProgram(Desc);
}

// ── The marker-count proofs: a lost or duplicated marker is a BUILD failure ───────────────────────
//
// The marker count of an embedded literal is a COMPILE-TIME fact, so it is pinned here instead of
// being left to the run-time `MAHO_CHECKF`s in `SpliceBlockMarkers`: a `.glsl` whose declaration was
// deleted without leaving the marker -- or whose marker was duplicated -- fails the build of every
// consumer, not the first frame. It is also the number of texts the partial sort above consumes, which
// is what proves the splice can neither run out of markers nor leave one behind. The seven std140
// blocks are NOT counted here: their markers are consumed one at a time by `SubstituteBlockMarker`
// (which asserts "exactly one" on the source it is handed), so a literal that carries one of them
// carries one marker MORE than its list below.
static_assert(
	CountBlockMarkers(KPhase2ShaderPrologue) == KPhase2ShaderPrologueBlocks.size() + 1u
		&& CountBlockMarkers(KCullShaderPrologue) == KCullShaderPrologueBlocks.size() + 1u
		&& CountBlockMarkers(KHierarchyCullShaderPrologue)
			== KHierarchyCullShaderPrologueBlocks.size() + 1u
		&& CountBlockMarkers(KStreamingFeedbackShader) == KStreamingFeedbackShaderBlocks.size() + 1u
		&& CountBlockMarkers(KMaterialClassifyShader) == KMaterialClassifyShaderBlocks.size()
		&& CountBlockMarkers(KVertexShaderBody) == KVertexShaderBodyBlocks.size()
		&& CountBlockMarkers(KVertexShaderPositionOnly) == KVertexShaderPositionOnlyBlocks.size()
		&& CountBlockMarkers(KVisBufferVertexShader) == KVisBufferVertexShaderBlocks.size()
		&& CountBlockMarkers(KVisResolveFragmentBody) == KVisResolveFragmentBodyBlocks.size() + 1u
		&& CountBlockMarkers(KThinNormalFragmentShader) == KThinNormalFragmentShaderBlocks.size() + 1u
		&& CountBlockMarkers(KNanoInstanceCullShader) == KNanoInstanceCullShaderBlocks.size()
		&& CountBlockMarkers(KNanoArgsShader) == KNanoArgsShaderBlocks.size()
		&& CountBlockMarkers(KNanoNodeBfsShader) == KNanoNodeBfsShaderBlocks.size()
		&& CountBlockMarkers(KNanoClusterCullShader) == KNanoClusterCullShaderBlocks.size()
		&& CountBlockMarkers(KEmitDepthTargetsFragmentShader)
			== KEmitDepthTargetsFragmentShaderBlocks.size()
		&& CountBlockMarkers(KFragmentShaderBodyPart1) == KFragmentShaderBodyPart1Blocks.size() + 1u
		&& CountBlockMarkers(KDecalCommonGlsl) == KDecalCommonGlslBlocks.size()
		&& CountBlockMarkers(KHzbShader) == KHzbShaderBlocks.size()
		&& CountBlockMarkers(KDepthToColorShader) == KDepthToColorShaderBlocks.size()
		&& CountBlockMarkers(KScatterShader) == KScatterShaderBlocks.size()
		&& CountBlockMarkers(KPackSkinnedPoolShader) == KPackSkinnedPoolShaderBlocks.size()
		&& CountBlockMarkers(KClusteredLightCullShader) == KClusteredLightCullShaderBlocks.size() + 1u
		&& CountBlockMarkers(KSwRasterShader) == KSwRasterShaderBlocks.size() + 1u,
	"every GPUDriven .glsl of THIS header keeps EXACTLY one '//@MAHO_UBO_BLOCK@' marker per parameter "
	"block it declares, and that line is the ONLY place an assembler may splice a generated "
	"declaration: one missing means the .glsl lost the position of a declaration, one too many means an "
	"ambiguous splice position. The `+ 1u`s are the literals that ALSO carry one of the seven std140 "
	"uniform blocks -- `CullView` in the four cull-family literals AND in the SW rasteriser (which is "
	"why `KSwRasterShader` is counted here), `ResolveView` in the two resolve literals and `Shadow` in "
	"the fragment body -- which `SubstituteBlockMarker` consumes one at a time AFTER the ordered splice "
	"above.");
// The five W2B.4 / W3.2 kernel bodies are NOT included by this header (they belong to
// `GPUDrivenVgClosedLoopShaders.h` and `GPUDrivenMegaLightsShaders.h`), so their marker counts are
// pinned next to the assemblers that consume them -- see the `static_assert`s in
// `GPUDrivenVgClosedLoop.cpp` and `GPUDrivenMegaLights.cpp`.

} // namespace Maho::GPUDriven::Detail