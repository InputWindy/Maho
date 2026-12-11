/// @file
/// @brief Private shared state of `GPUDriven.dll`: the exact std430 GPU layouts the cull / draw shaders
///        declare, the Set 0 binding arithmetic, the module class and the `Scene3D` render feature.
///
/// Why the layouts are `static_assert`ed here (the same rule `JimaoRenderInternal.h` follows): the
/// shaders are GLSL string literals, so nothing in the compiler can check that a C++ struct matches a
/// `layout(std430)` buffer. Pinning the byte size (and keeping every member a `vec4` / `mat4` / `uvec4`
/// so std430 needs no padding decision) is the only thing that keeps a silently-misaligned instance
/// table from producing a wrong image with ZERO validation errors.
///
/// Set 0 groups this plugin uses (fixed by `IRHI.h` --Max*Bindings, never overlapping):
///   StorageBuffer  binding 12 = instances   13 = mesh ranges   14 = draw commands   15 = draw count
#pragma once

#include <Core/Module/Module.h>
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/IGPUDrivenStage.h>
// M2-A / F4a: the DRAW family's declarative variant domain (14 typed axes, a mandatory usage table per
// shader type, and the ONE resolver every consumer reads). HEADER-ONLY, `<RHI/IRHI.h>` +
// `<Shader/ShaderPlatform.h>` + `<Shader/ShaderVariantDomain.h>` only -- no `.lib`, no device, no GLSL --
// so `Samples/Sandbox` can include it (through `GPUDrivenShaders.h`) without installing anything.
#include <GPUDriven/DrawShaderVariants.h>
// W2B.4f: the deferred decal pass's projection math -- `InvertDecalViewProjCpu` (the ONE inverse, graded by
// `Samples/Sandbox`), the Reverse-Z world-position reconstruction its fragment stage performs, and the
// framebuffer-space orientation test its `CullMode` / `FrontFace` pair rests on. HEADER-ONLY (`Math` +
// `<cmath>`), so the PE import table stays `MahoCore.dll + CRT + KERNEL32.dll`.
#include <GPUDriven/DecalProjection.h>
// W3-4 / NM-16b/c: `FGPUDrivenMaterialBinGpu` (the 16 B bin record the classify kernel `atomicAdd`s into) and
// `FGPUDrivenMaterialBinningStats`. Header-only and `std` + integers only, so it adds no link dependency.
#include <GPUDriven/MaterialTileBinning.h>
// Wave 2B / W2B.4: the three virtual-geometry mechanisms' CPU twins (`RasterizeProgrammableClusters`,
// `AddToClusterBatch` / `CalculateClusterBatchArgs`, `RunFourPassShadingBinning`). HEADER-ONLY and
// `Math` + `std` only, so the PE import table stays `MahoCore.dll + CRT + KERNEL32.dll`.
#include <GPUDriven/ClusterBatch.h>
#include <GPUDriven/ProgrammableRaster.h>
#include <GPUDriven/ShadeBinning.h>
// The W2B.4 GLSL bodies (one per mechanism, `#define`-parameterised like the fragment variants). Private on
// purpose: nothing outside this plugin may name a kernel string.
#include "GPUDrivenVgClosedLoopShaders.h"
// W3-4 / NM-04 + NM-05: the O(1) `Cluster -> Page` map, the parent-page closure, the request fold, the
// dirty-range list, the batched install plan and the async read queue. Header-only (`StreamingCore` is
// resolved through `Maho::GetStreamingCore()` at run time), so the PE import table is unchanged.
#include <GPUDriven/GPUDrivenStreamingBatch.h>
#include <RHI/IRHI.h>
// W0-1: `FRHIDeferredDestroyQueue` is the ONE sanctioned way to retire a GPU handle whose last use may
// still be in flight (a re-created counter block, a resized visibility target). Header-only: it names the
// `IRHI` interface and its value handles, so the PE import table gains nothing.
#include <RHI/RHIDeferredDestroy.h>
#include <Render/IRender.h>
// The TLAS is built through the header-only `SpatialAccel.Interfaces` ABI: `FSpatialBvh` is a VALUE (its
// arrays are std::vectors the plugin fills from a pure function), so this include costs ZERO link
// dependency and `SpatialAccel.dll` stays resolved at RUN time through `Maho::GetSpatialAccel()`.
#include <SpatialAccel/ISpatialAccel.h>
// Wave 2A / S1..S7: the mechanism's own VALUE ABI (`FVsmLightProjectionGpu`, the page-table constants) and
// its consumer GLSL (`KVsmCoreGlsl` / `KVsmSamplingGlsl`). HEADER-ONLY (`VirtualShadowMap.Interfaces` is an
// include path), so `VirtualShadowMap.dll` is resolved at RUN time through
// `Maho::GetVirtualShadowMap()` and NOT ONE BYTE of its `.lib` is linked: a process that never installs it
// keeps the shipped four-cascade CSM PCF, and `dumpbin /DEPENDENTS GPUDriven.dll` is unchanged.
#include <VirtualShadowMap/VsmTypes.h>
#include <VirtualShadowMap/VsmShaders.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::GPUDriven
{

namespace Detail
{
// The build-time generated std140 layouts, ONE per `Shaders/Blocks/<Name>.block`:
// `K<Prefix>BlockBytes`, `K<Prefix>Offset_<Field>`, `K<Prefix>Span_<Field>` and the GLSL text
// `K<Prefix>BlockGlsl` (`cmake/MahoUboLayout.cmake` emits both halves from ONE std140 pass per block).
// The generated headers have no `#include` of their own by design (they are included inside a namespace,
// exactly like the `Shaders/*.glsl.h` literals), so `<cstdint>` above is what makes `std::uint32_t`
// visible here.
//
// They are included here for the C++ offsets (and their `offsetof` guards below), and from
// `GPUDrivenShaders.h` -- SAME namespace, so `#pragma once` makes whichever include comes second a no-op
// -- for the GLSL text the kernel / stage assemblers splice at each `.glsl`'s `//@MAHO_UBO_BLOCK@` marker.
// Both spellings are `Detail::K...*`, and there is exactly one definition per translation unit.
//
// The list is deliberately the WHOLE set, not just the ones this header mirrors: a translation unit that
// includes this header can assemble any of the plugin's shader sources, so a missing include would be a
// name that only resolves in the module's own translation unit.
#include "Environment.generated.h"
#include "CullView.generated.h"
#include "Shadow.generated.h"
#include "SurfaceCacheGi.generated.h"
#include "ClusteredLightGrid.generated.h"
#include "VsmBlock.generated.h"
#include "ResolveView.generated.h"
// -- The Set 0 STORAGE blocks and the PUSH CONSTANT ranges (the generator's other two forms) --------
//
// `buffer` blocks carry a LITERAL `binding`, so the generated header also yields
// `K<Prefix>Binding` / `K<Prefix>Set` -- the numbers the `static_assert`s at the bottom of this
// section pin against `KInstanceBinding` / `KMeshRangeBinding` / `KCommandBinding`. A `pushconstant`
// block yields `K<Prefix>BlockBytes`, which IS the `VkPushConstantRange::size`; no other number may
// size a push range any more.
#include "InstanceTable.generated.h"
#include "MeshRanges.generated.h"
#include "DrawCommands.generated.h"
#include "ClusteredLightCounters.generated.h"
#include "CompactElements.generated.h"
#include "BinCounters.generated.h"
#include "HierarchyMask.generated.h"
// The second storage-block wave (17 declarations over 14 `.glsl` files). Same reason as above: every
// `BindStorageBuffer(i, ...)` in this plugin has to read the block's OWN `K<Prefix>Binding`, and the
// static_asserts below are where that equality is proved.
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
// The 64-bit VISIBILITY BUFFER (`NM-10 / NM-16a`), in its two declarations: the writers' (`binding 15`,
// the two rasterisers) and the readers' (`binding 12`, read-only -- the depth bridge and the
// depth-extract kernel). It is the only block in this build whose member is a 64-bit integer, so it is
// also the reason the generator's type table carries `uint64_t` / `int64_t`.
#include "VisBuffer64.generated.h"
#include "VisBuffer64ReadOnly.generated.h"
#include "StreamingFeedback.generated.h"
#include "DrawPush.generated.h"
#include "DecalPush.generated.h"
#include "EmitDepthPush.generated.h"
#include "ClassifyPush.generated.h"
#include "ScatterPush.generated.h"
// B2b / W4: the GPU skinning pool-pack range (48 B: `uvec4 uParams` + `vec4 uMin` + `vec4 uExtent`).
#include "PackSkinnedPoolPush.generated.h"
#include "HzbPush.generated.h"
#include "DepthToColorPush.generated.h"
#include "RasterPush.generated.h"
#include "ShadeBinPush.generated.h"
#include "ClusterBatchPush.generated.h"
#include "ClusterBatchArgsPush.generated.h"
#include "SwDepthPush.generated.h"
#include "MegaLightsPush.generated.h"
} // namespace Detail

// -- Set 0 storage-buffer slots (the four fixed groups of `IRHI.h`) ---------------------------

inline constexpr std::uint32_t KInstanceBinding = KStorageBufferBindingBase + 0; ///< 12
inline constexpr std::uint32_t KMeshRangeBinding = KStorageBufferBindingBase + 1; ///< 13
inline constexpr std::uint32_t KCommandBinding   = KStorageBufferBindingBase + 2; ///< 14
inline constexpr std::uint32_t KCountBinding     = KStorageBufferBindingBase + 3; ///< 15

/// @brief How many Set 0 storage buffers every pipeline here declares (so one layout serves all).
inline constexpr std::uint32_t KGPUDrivenStorageBufferCount = 4;

// -- The optional multi-stream bits the draw pipeline keys on -------------------------------

/// @brief `FDrawPipelineKey::StreamMask` bit 0: the pool's geometry carries a `Tangent` element.
inline constexpr std::uint32_t KStreamMaskTangent = 1u;

/// @brief `FDrawPipelineKey::StreamMask` bit 1: the pool's geometry carries a `Color` element.
inline constexpr std::uint32_t KStreamMaskColor = 2u;

// -- The DRAW variant AXES (M2-A / F4a) ------------------------------------------------------
//
// The 14 bare variant bits that used to live here (linear output / CSM / standard depth / bias /
// environment / clustered lights / froxel grid / SurfaceCache GI / VSM / three blend recipes /
// indirect lighting / VoxelSdf AO) are GONE. Their meaning now lives in ONE declarative table,
// `GPUDriven/DrawShaderVariants.h`:
// 11 behaviour axes (three blend bits became ONE 4-value `BlendMode` axis, two light bits became ONE
// 3-value `LocalLightMode` axis), plus `PassType`, plus the two interface axes the bit word never
// carried (`VertexStreams` / `BindlessMaterials`). Every consumer -- shader assembly, descriptor
// layout, bind calls, PSO state, PSO cache key -- reads the ONE `FGpuDrivenDrawResolution` that
// `ResolveGpuDrivenDrawVariant` returns; nothing in this plugin re-derives a slot, a count or a
// `#define` from an axis, and nothing may reintroduce a bare bit.
//
// `FDrawPipelineKey` therefore carries `PackedVariantAxes` (the resolution's padding-free 17-bit
// word), not a bit mask: a key and the pipeline it names cannot disagree about what a variant is.

/// @brief The factory pass type the `PassType` axis means (`Default` = colour, `PositionOnly` = depth-only).
[[nodiscard]] constexpr EVertexFactoryPassType ToVertexFactoryPassType(EGpuDrivenDrawPassType Pass) noexcept
{
	return (Pass == EGpuDrivenDrawPassType::DepthOnly) ? EVertexFactoryPassType::PositionOnly
													   : EVertexFactoryPassType::Default;
}

/// @brief The `VertexStreams` axis value of a `KStreamMask*` pair (the geometry really has those streams).
[[nodiscard]] constexpr EGpuDrivenDrawStreamsType MakeVertexStreamsType(std::uint32_t StreamMask) noexcept
{
	const bool bTangent = (StreamMask & KStreamMaskTangent) != 0u;
	const bool bColor   = (StreamMask & KStreamMaskColor) != 0u;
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

/// @brief The `KStreamMask*` pair a `VertexStreams` axis value means (the key still carries the bits).
[[nodiscard]] constexpr std::uint32_t ToStreamMask(EGpuDrivenDrawStreamsType Streams) noexcept
{
	std::uint32_t Mask = 0u;
	if (Streams == EGpuDrivenDrawStreamsType::Tangent || Streams == EGpuDrivenDrawStreamsType::TangentColor)
	{
		Mask |= KStreamMaskTangent;
	}
	if (Streams == EGpuDrivenDrawStreamsType::Color || Streams == EGpuDrivenDrawStreamsType::TangentColor)
	{
		Mask |= KStreamMaskColor;
	}
	return Mask;
}

/// @brief The index of the TRANSPARENT render-state bucket (`MeshFeature`'s `KTransparentBucket`).
///
/// It is spelled here because TWO places in this plugin have to agree about it and neither may guess:
///   * the COLOUR view draws buckets `0, 2, 3` with the opaque PSO and then bucket `1` with the blend PSO;
///   * every DEPTH-ONLY pass (the four CSM cascades, the depth prepass) SKIPS it -- a transparent window
///     pane must never occlude the sun, or one sheet of shop-window glass puts the whole factory interior
///     into shadow while the opaque window FRAME still casts its own correct shadow.
inline constexpr std::uint32_t KGPUDrivenTransparentBucket = 1u;
static_assert(KGPUDrivenTransparentBucket < KGPUDrivenBucketCount,
	"the transparent bucket must be one of the cull's command windows: `DrawIndexedIndirectCount` addresses "
	"`CommandBuffer + BucketWindowBytes * Bucket` and its counter word `uCounts[Bucket]`");

/// @brief The index of the ADDITIVE render-state bucket (`EGPUDrivenBlendModeType::Additive` instances).
///
/// Gap #1 / 1.1. The four windows already exist (`K_BUCKETS == 4` in the cull kernels, pinned by a
/// `static_assert`), so a third and fourth blend recipe cost ZERO shader changes: only the draw stage has to
/// issue one more `DrawIndexedIndirectCount` against a PSO whose blend state is the additive one. Before this
/// the two windows were documented as "TwoSided / Custom" and were drawn with the OPAQUE pipeline, which for
/// an additive card means: one / zero, i.e. an opaque cut-out wherever the card overlaps the frame.
inline constexpr std::uint32_t KGPUDrivenAdditiveBucket = 2u;
static_assert(KGPUDrivenAdditiveBucket < KGPUDrivenBucketCount,
	"the additive bucket must be one of the cull's command windows (see KGPUDrivenTransparentBucket)");

/// @brief The index of the PREMULTIPLIED-ALPHA render-state bucket
///        (`EGPUDrivenBlendModeType::PremultipliedAlpha` instances).
inline constexpr std::uint32_t KGPUDrivenPremultipliedBucket = 3u;
static_assert(KGPUDrivenPremultipliedBucket < KGPUDrivenBucketCount,
	"the premultiplied bucket must be one of the cull's command windows");
static_assert(KGPUDrivenTransparentBucket != KGPUDrivenAdditiveBucket
		&& KGPUDrivenTransparentBucket != KGPUDrivenPremultipliedBucket
		&& KGPUDrivenAdditiveBucket != KGPUDrivenPremultipliedBucket,
	"the three translucent buckets must be three DISTINCT command windows: two recipes sharing one window "
	"would draw with whichever PSO won, i.e. silently the wrong blend state");

/// @brief Set 0 storage slot 7 (`binding = 19`): the virtual page table (Wave 2A's reserved slot).
inline constexpr std::uint32_t KVsmPageTableBinding = KStorageBufferBindingBase + 7;

/// @brief How many Set 0 storage buffers the VSM variant declares (`12..19`, the whole group).
inline constexpr std::uint32_t KGPUDrivenVsmStorageBufferCount = 8u;

/// @brief The number of cascades a shadow atlas may hold (a `2 x 2` tile grid).
inline constexpr std::uint32_t KGPUDrivenCsmCascades = 4u;

/// @brief The depth bias a CSM caster uses (the same pair `Terrain` bakes, so the two agree to the bit).
inline constexpr float KGPUDrivenDepthBiasConstant = 1.5f;
inline constexpr float KGPUDrivenDepthBiasSlope    = 2.25f;

/// @brief The bounds of the default (neutral) values the lazy extension streams are filled with.
///
/// A tangent's `w` is the handedness (+1), never 0 (a 0 handedness makes a TBN frame degenerate); a vertex
/// colour's neutral value is opaque WHITE, which is the multiplicative identity of the shading term.
/// @brief The neutral fills the slot layer used to spell as two loose constants.
///
/// Kept as a PIN rather than as data: `GetGpuDrivenAuxSlotDefault` (`<GPUDriven/IGPUDriven.h>`) is the ONE
/// place a slot's neutral value is decided, and these two names are the historical spellings of its slot 0
/// and slot 2 answers. A `static_assert` is what keeps the two from drifting now that the pool indexes
/// slots instead of naming streams.
inline constexpr FVec4 KDefaultAuxSlotTangent = GetGpuDrivenAuxSlotDefault(0u);
inline constexpr FVec4 KDefaultAuxSlotColor   = GetGpuDrivenAuxSlotDefault(2u);
static_assert(KDefaultAuxSlotTangent.X == 1.0f && KDefaultAuxSlotTangent.Y == 0.0f
		&& KDefaultAuxSlotTangent.Z == 0.0f && KDefaultAuxSlotTangent.W == 1.0f,
	"`AuxSlot0`'s neutral fill is the tangent basis `{1,0,0,1}`: `xyz` is a usable axis and `w = +1` is the "
	"handedness, so a normal map on a mesh that never authored a tangent still builds a valid frame");
static_assert(KDefaultAuxSlotColor.X == 1.0f && KDefaultAuxSlotColor.Y == 1.0f
		&& KDefaultAuxSlotColor.Z == 1.0f && KDefaultAuxSlotColor.W == 1.0f,
	"`AuxSlot2`'s neutral fill is opaque white: the multiplicative identity a vertex-tint term needs");

// -- `DrawPipeline`'s cache key --------------------------------------------------------------

/// @brief One PSO of the draw stage: the exact input contract it was compiled for.
///
/// The key is the FULL contract on purpose. The previous code cached ONE handle keyed by the two
/// attachment formats, so the frame that first switched a view to `PositionOnly` (or to a geometry that
/// had just gained a tangent / colour stream) silently rebound the opaque pipeline -- a vertex layout that
/// declares five attributes against a draw that binds one stream is a validation error, not a slower frame.
struct FDrawPipelineKey
{
	ERHIFormat             ColorFormat = ERHIFormat::Unknown;
	ERHIFormat             DepthFormat = ERHIFormat::Unknown;
	EVertexFactoryPassType PassType    = EVertexFactoryPassType::Default;
	std::uint32_t          StreamMask  = 0;
	const void*            FactoryTypeId = nullptr;

	/// @brief `FGpuDrivenDrawResolution::PackedAxes`: the whole 14-axis variant, padding-free.
	///
	/// It is part of the key because every axis that reaches it changes COMPILED state (a `#define`, a
	/// descriptor count, the compare op, the blend recipe or the depth-bias state), never a runtime value.
	/// The word is a BIJECTION over the axis domain (proved by the Sandbox's pack/unpack gate), and it is
	/// the ONLY variant field the key carries: a key and the pipeline it names cannot disagree about which
	/// variant was compiled, because both numbers come from the same resolution.
	std::uint32_t          PackedVariantAxes = 0;

	[[nodiscard]] bool operator==(const FDrawPipelineKey& Rhs) const noexcept
	{
		return ColorFormat == Rhs.ColorFormat && DepthFormat == Rhs.DepthFormat
			&& PassType == Rhs.PassType && StreamMask == Rhs.StreamMask
			&& FactoryTypeId == Rhs.FactoryTypeId && PackedVariantAxes == Rhs.PackedVariantAxes;
	}
};

/// @brief One cached draw PSO plus the SPIR-V of the variants it was built from.
struct FDrawPipelineEntry
{
	FDrawPipelineKey          Key{};
	FRHIPipelineHandle        Pipeline{};
	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv; ///< Empty for `PositionOnly` (no fragment stage at all).
};

// -- `binding = 13`: one mesh range (std430, 80 B stride) ------------------------------------

/// @brief One window of the mega pool: the exact fields a `VkDrawIndexedIndirectCommand` addresses.
///
/// `Min` / `Extent` are the mesh's OBJECT-SPACE AABB, and they are what makes the quantized position stream
/// possible: the vertex stage decodes `pos = Min + unorm16 * Extent` before applying the instance matrix.
///
/// The record is 80 B because the last two `vec4`s are what turns a mesh range into a NanoMesh CLUSTER:
///   - `Flags` bit 0 == 1 marks a cluster, which is the ONLY thing that arms `PassesClusterLodCut`;
///   - `Min.w` / `Extent.w` carry the cluster's `SelfError` / `ParentError` (object space);
///   - `LocalBounds` / `ParentBounds` carry the cluster's own sphere and its parent GROUP's joint sphere,
///     which is what the kernel projects to decide "is this cluster in the current LOD cut?".
/// A traditional whole-mesh registration leaves `Flags == 0` and the two spheres zeroed, so it evaluates
/// exactly the old behaviour (there is no arithmetic for the shader to get wrong).
struct FGPUDrivenMeshRangeGpu
{
	/// @brief First index of this mesh inside the SHARED index buffer.
	std::uint32_t FirstIndex = 0;

	/// @brief Index count of this mesh (three per triangle).
	std::uint32_t IndexCount = 0;

	/// @brief Base vertex of this mesh inside the SHARED vertex streams.
	std::uint32_t VertexBase = 0;

	/// @brief bit 0 == 1: a NanoMesh cluster (the cull evaluates the Cluster-LOD cut); bit 0 == 0: a whole
	///        mesh (always drawn, the pre-Cluster-LOD behaviour).
	std::uint32_t Flags = 0;

	/// @brief `xyz` = object-space AABB minimum, `w` = the cluster's `SelfError` (`0` for a whole mesh).
	FVec4 Min{};

	/// @brief `xyz` = object-space AABB extent, `w` = the cluster's `ParentError` (`1e30` for a whole mesh).
	FVec4 Extent{};

	/// @brief `xyz` = the cluster's own local sphere centre, `w` = its radius.
	FVec4 LocalBounds{};

	/// @brief `xyz` = the DAG-COMPONENT joint sphere centre (object space), `w` = its radius.
	///
	/// NM-01: this is the ONE projection denominator of the Cluster-LOD cut --the SAME value for every
	/// cluster of one asset (`RegisterNanoMesh` / `RegisterStreamingNanoMesh` write the asset's AABB sphere
	/// here, overwriting the per-group sphere the builder produced). A per-group sphere would make the two
	/// halves of consecutive levels use DIFFERENT denominators, and the cut would stop being a partition (it
	/// left a band where the children had dropped out and the parent had not yet entered). `LocalBounds`
	/// stays per-cluster because the per-instance CULL bound is derived from it.
	FVec4 ParentBounds{};

	// -- W3-4 (NM-10 / NM-16b): the material / normal-cone row (APPENDED, 16 B, record 80 -> 96 B) --
	//
	// ONE extra `uvec4` per range, laid out so the row stays `std430`-clean (offset 80 is a multiple of 16)
	// and every pre-Wave-3 offset above is untouched:
	//
	//   .x  `PackedNormalCone`  -- the cluster's octahedral axis + `cos(halfAngle)` in one `u32`, bit-for-bit
	//                              `NanoPackNormalCone(FNanoCluster::NormalCone)`. `NanoUnpackNormalCone`
	//                              and the cull kernel's GLSL twin decode it identically.
	//   .y  `MaterialInstanceId`-- the per-range material the classify kernel bins on. `0` is the built-in
	//                              default material, so a caller that never sets one classifies exactly as
	//                              before.
	//   .z  `VertexFactoryType` -- the `EGPUDrivenVertexFactoryRoute` ordinal (`MaterialTileBinning.h`), which
	//                              is the routing bitset of the material bin. `0` (`LocalMesh`) is the default.
	//   .w  `CustomFlags`       -- opaque consumer flags. `0` today; the classify kernel passes the value
	//                              through to the bin key so a project can split a bin without a new field.
	//
	// Why the row exists at all: the normal-cone back-face test (NM-10) needs the cone, and the material
	// tile binning (NM-16b) needs a material id + a route at CLASSIFY time. Both were previously derivable
	// only on the CPU, which is exactly the round trip this record removes.
	std::uint32_t PackedNormalCone = 0;

	/// @brief The per-range material the classify kernel bins on (`0` = the built-in default).
	std::uint32_t MaterialInstanceId = 0;

	/// @brief The `EGPUDrivenVertexFactoryRoute` ordinal of this range's geometry (`0` = `LocalMesh`).
	std::uint32_t VertexFactoryType = 0;

	/// @brief Opaque consumer flags passed through to the material bin key (`0` today).
	std::uint32_t CustomFlags = 0;
};

/// @brief Bytes of ONE `FGPUDrivenMeshRangeGpu` -- `sizeof`, never a hand-counted copy of it.
///
/// The record used to carry a literal `96` here, which was the THIRD spelling of a number the struct
/// already knew (`sizeof`), the GLSL mirror already knew (`MeshRange`, declared by each kernel because
/// `MeshRanges.block` marks the record `external`) and the table stride already knew. Deriving it means a
/// field appended to the struct moves this constant by construction; the ABI pin right below and the
/// `Detail::KMeshRanges*` asserts at the bottom of this header still prove the number is the FROZEN 96 B.
inline constexpr std::uint32_t KMeshRangeBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenMeshRangeGpu));
inline constexpr std::uint32_t KMeshRangeFlagCluster = 1u;

/// @brief `Flags` bit 1: this cluster's page is NOT in the physical page pool (it must not be drawn).
///
/// The cull skips such a range -- a draw against an evicted window would read another asset's geometry --
/// and the feedback kernel requests the page instead. The bit is CLEARED the frame the page streams in, so
/// the very next cull emits the draw with no CPU-side draw list to rebuild.
inline constexpr std::uint32_t KMeshRangeFlagNotResident = 1u << 1;

/// @brief `Flags` bit 2: this cluster's finer clusters are still streaming (it is the hole-free fallback).
///
/// Such a cluster ignores its OWN error bound in the Cluster-LOD cut (its children do not exist yet), so it
/// keeps covering the region its children will refine. It reverts to the plain cut the moment the children
/// arrive, because the flag is recomputed from the page table on every residency change.
inline constexpr std::uint32_t KMeshRangeFlagHasUnresidentChildren = 1u << 2;
static_assert(KMeshRangeBytes == 96u,
	"FGPUDrivenMeshRangeGpu must stay exactly 96 B (uvec4 + vec4 x4 + uvec4): the W3-4 material / "
	"normal-cone row is APPENDED, so every pre-Wave-3 offset is unchanged and one range is one 96 B record "
	"in BOTH the C++ table and the GLSL `struct MeshRange` (`KMeshRangeBytes` is now `sizeof`, so this is "
	"the pin on the FROZEN number rather than a second copy of it)");
static_assert(offsetof(FGPUDrivenMeshRangeGpu, LocalBounds) == 48,
	"the LOD spheres must sit at byte 48: a shifted offset makes every cluster project the wrong sphere");
static_assert(offsetof(FGPUDrivenMeshRangeGpu, PackedNormalCone) == 80,
	"the W3-4 material row must sit at byte 80, immediately after `ParentBounds`: it is the FIFTH vec4 and "
	"the GLSL mirror declares it exactly there");

// -- `binding = 12`: one instance (std430, 112 B stride) -------------------------------------

/// @brief The GPU mirror of `FGPUDrivenInstanceDesc` (vec4-quantized so a `memcpy` is std430-legal).
struct FGPUDrivenInstanceGpu
{
	/// @brief Object-to-world transform.
	FMat4 Model;

	/// @brief Linear RGBA tint.
	FVec4 Tint{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief `xyz` = world bound centre, `w` = world bound radius (`<= 0` disables culling).
	FVec4 Bounds;

	/// @brief `x` = mesh range index, `y` = the caller's `UserData`, `z` = bucket, `w` = reserved.
	std::uint32_t MeshRange = KGPUDrivenInvalidMeshId;
	std::uint32_t UserData  = 0;
	std::uint32_t Bucket    = 0;
	std::uint32_t MaterialId = 0;
};

/// @brief Bytes of ONE `FGPUDrivenInstanceGpu` -- `sizeof`, so the record is the only spelling.
///
/// `Detail::KInstanceTableStructBytes_uInstances` / `KInstanceTableStride_uInstances` (bottom of this
/// header) are compared against THIS number, so the C++ record and the GLSL `Instance` mirror are pinned to
/// each other; the ABI pin below keeps the frozen 112 B.
inline constexpr std::uint32_t KInstanceBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenInstanceGpu));
static_assert(KInstanceBytes == 112u,
	"FGPUDrivenInstanceGpu must stay exactly 112 B (mat4 + vec4 x2 + uvec4)");
static_assert(std::is_trivially_copyable_v<FGPUDrivenInstanceGpu>,
	"the instance table is one raw memcpy / UploadBuffer");

/// @brief Ring slots (one per frame in flight) every per-slot GPU table is indexed by.
///
/// It is a NAMESPACE constant (not a class member) on purpose: the visibility-buffer and streaming tables are
/// declared before the class reaches its own `KMaxSlots`, and a data-member declaration cannot see a member
/// declared later.
inline constexpr std::size_t KGPUDrivenRingSlots = 16;

// -- Push constants ---------------------------------------------------------------------------

/// @brief The cull kernel's per-frame VIEW block, bound as a uniform buffer (binding 0).
///
/// Why not push constants: the cull pass needs the six planes AND the full `ViewProj` (the occlusion test
/// projects the instance bound into screen space), which is 160 B -- past the 128 B guaranteed floor.
///
/// `Params` is the frame's scalar tuple (`x` = instance count, `y` = per-bucket capacity, `z` = mesh range
/// count, `w` = occlusion armed). It travels HERE, not in a push block, so the Phase-1 cull and the Phase-2
/// re-test read ONE source of truth for it -- and because this block is already uploaded once per view per
/// frame by the cull, the re-test has nothing extra to bind.
struct FGPUDrivenCullView
{
	/// @brief `xyz` = unit inward normal, `w` = `d` (inside when `dot(n, p) + d >= 0`).
	FVec4 Planes[KGPUDrivenFrustumPlaneCount]{};

	/// @brief The view-projection the cull pass uses to derive each instance's screen rectangle.
	FMat4 ViewProj;

	/// @brief `xyz` = eye position, `w` = the Cluster-LOD normalized screen-space error budget.
	///
	/// The occlusion test needs the eye to walk the bound TOWARD the camera by its radius; deriving the near
	/// depth from `radius / w` instead over-estimates it by an order of magnitude and silently disables the
	/// test. `w` used to be a constant `1.0f` nobody read, so the Cluster-LOD threshold rides there instead
	/// of growing this block by 16 B (the cull and the Phase-2 re-test both read it, and every growth has to
	/// be re-validated against both kernels' offsets -- which is exactly what the `offsetof` guard below does).
	FVec4 CameraPos{};

	/// @brief `x` = instance count, `y` = per-bucket capacity, `z` = range count, `w` = occlusion armed.
	///
	/// `y` is the EFFECTIVE per-bucket command-window capacity (`BucketCapacity()`), not necessarily the
	/// instance cap: the cull writes `(Bucket * y + Index) * 5` into the command table and the draw stage
	/// derives the same stride from this same word, so a capacity change can never desynchronize them.
	FVec4 Params{};

	/// @brief The TLAS hierarchy gate: `x` = armed (`0` / `1`), `y` = mask texture WIDTH in texels,
	///        `z` = TLAS node count (the dispatch bound), `w` = the mask texture HEIGHT in texels.
	///
	/// It rides at the END of this block on purpose: every existing field keeps its byte offset, so the
	/// Phase-2 / feedback kernels (which declare the same block name) keep reading identical bytes.
	FVec4 BvhParams{};

	/// @brief W3-4 (NM-02 / NM-10 / NM-13 / NM-18 / NM-20): the per-view LOD / precision tuple.
	///
	/// `x` = `FGPUDrivenViewDesc::LodScale`, `y` = `LodScaleHW`, `z` = the view's NEAR plane (metres, `0` when
	/// the caller did not publish one), `w` = the `EWave3CullFlag` bits below. Appending it moves NOTHING that
	/// a pre-Wave-3 kernel reads: a shader that declares the block without it still binds (the descriptor range
	/// is the buffer's, which is `>= ` the block's), and the CPU twin reads it by offset.
	FVec4 LodParams{};

	/// @brief `LodParams.w` bits: what the cull kernel is allowed to do this frame.
	enum EWave3CullFlag : std::uint32_t
	{
		Wave3CullOrthographic  = 1u << 0u, ///< The view's projection is orthographic (the CSM / LOD variant).
		Wave3CullPrecise       = 1u << 1u, ///< Exact sphere footprint + `findMSB` HZB mip (NM-13).
		Wave3CullConeBackFace  = 1u << 2u, ///< Consume `FNanoCluster::PackedNormalCone` (NM-10).
		Wave3CullLodDither     = 1u << 3u, ///< NM-20 transition dither (the resolve reads this bit too).
		Wave3CullHierarchyMask = 1u << 4u, ///< `GPUDriven.HierarchyCull` wrote the per-cluster candidate mask.
		Wave3CullSwRaster      = 1u << 5u, ///< `GPUDriven.SwRaster` owns the pixels of the micro clusters.
		Wave3CullClassify      = 1u << 6u, ///< `GPUDriven.MaterialClassify` wrote the tile bin list.

		/// @brief Alias of `Wave3CullConeBackFace` under the name the Wave-3 ABI documents
		///        (`EWave3CullFlag::NormalConeCull`). Both names denote the SAME bit, so a consumer written
		///        against either spelling reads the identical frame; the alias exists because the public
		///        contract names the mechanism, not the register it lives in.
		NormalConeCull = Wave3CullConeBackFace,

		/// @brief Alias of `Wave3CullPrecise` under the Wave-3 ABI's name (`PreciseProjection`).
		PreciseProjection = Wave3CullPrecise,
	};

	/// @brief W3-4 (NM-10 / NM-16): the SW-raster / classify / screen tuple (APPENDED, 240 B total).
	///
	/// `x` = the HW/SW split's threshold in PIXELS (`LodScaleHW`), `y` = the number of pixels one normalized
	/// screen unit spans (`max(1, Height) * 0.5`), `z`/`w` = the view's pixel extent. The kernel needs the
	/// threshold in PIXELS, not in normalized units, because the split is "a cluster whose projected radius
	/// is smaller than `LodScaleHW` pixels cannot fill one", and the CPU is the only place that knows both
	/// the view's resolution and its per-view bias.
	///
	/// Appending it moves NOTHING a pre-Wave-3 kernel reads: a shader that declares the block up to `uLod`
	/// still binds (the descriptor range is the BUFFER's, which is `>=` the block's declared size) and reads
	/// exactly the bytes it always did.
	FVec4 SwParams{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief Plan B: the NanoObject queue's placement inside this view's command buffer.
	///
	/// `x` = the queue's base in `uint32` WORDS (the command buffer is one allocation: four bucket
	/// windows, the deferred list, the optional candidate mask, the optional SW window, then the plan-B
	/// queue); `y` / `z` = the node / cluster capacities; `w` = 1 when the plan-B passes really recorded.
	/// APPENDED last for the same reason as `SwParams`: every earlier kernel keeps reading its own bytes.
	FVec4 NanoParams{};
};

/// @brief The block's byte size, GENERATED from `Shaders/Blocks/CullView.block`.
///
/// `Detail::KCullViewBlockBytes` is the end of the last field rounded up to the block's largest std140
/// alignment, produced by the SAME pass that writes the `layout(offset = N)` of the GLSL declaration every
/// cull-family kernel splices. There is no hand-computed byte count left: appending a field to the `.block`
/// moves this constant, the GLSL and the offsets below together, and a `static_assert` fails the build in
/// every translation unit until the C++ record agrees.
inline constexpr std::uint32_t KCullViewBytes = Detail::KCullViewBlockBytes;

// ── THE CPU <-> GLSL LAYOUT GUARD ────────────────────────────────────────────────────────────────
//
// `offsetof` is the CPU compiler's answer, `Detail::KCullViewOffset_<Field>` is the GPU's (from the same
// pass that emitted the GLSL `layout(offset = N)`), and a field that moves in ONE of the two places fails
// HERE -- at compile time, in every translation unit that includes this header. A `sizeof`-only guard
// cannot see a swap of two same-sized fields, which is exactly the defect class this block invites (it is
// eight consecutive 16 B rows).
static_assert(sizeof(FGPUDrivenCullView) == KCullViewBytes,
	"FGPUDrivenCullView must stay exactly the generated std140 block: the plan-B `NanoParams` vec4 is the "
	"last field of `Shaders/Blocks/CullView.block`, so every pre-plan-B offset is unchanged");
static_assert(offsetof(FGPUDrivenCullView, Planes) == Detail::KCullViewOffset_Planes,
	"Planes: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenCullView, ViewProj) == Detail::KCullViewOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenCullView, CameraPos) == Detail::KCullViewOffset_CameraPos,
	"CameraPos: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenCullView, Params) == Detail::KCullViewOffset_Params,
	"Params: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenCullView, BvhParams) == Detail::KCullViewOffset_BvhParams,
	"BvhParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenCullView, LodParams) == Detail::KCullViewOffset_LodParams,
	"LodParams: the C++ offsetof must equal the generated std140 offset (`vec4 uLod`)");
static_assert(offsetof(FGPUDrivenCullView, SwParams) == Detail::KCullViewOffset_SwParams,
	"SwParams: the C++ offsetof must equal the generated std140 offset (`vec4 uSw`)");
static_assert(offsetof(FGPUDrivenCullView, NanoParams) == Detail::KCullViewOffset_NanoParams,
	"NanoParams: the C++ offsetof must equal the generated std140 offset (`vec4 uNano`)");
static_assert(sizeof(FGPUDrivenCullView::Planes) == Detail::KCullViewSpan_Planes,
	"Planes: the C++ array's byte span must equal `vec4 Planes[6]` of the .block");

/// @brief The frame's scalar tuple: `x` = instance count, `y` = per-bucket capacity,
///        `z` = mesh range count, `w` = occlusion armed (`0` / `1`).
///
/// It is NOT a push block any more: both cull kernels read it out of `FGPUDrivenCullView::Params`, so the
/// value the Phase-1 cull tests and the value the Phase-2 re-test re-derives from are literally the same
/// bytes. This struct stays as the CPU-side packing helper (16 B, vec4-compatible).
struct FGPUDrivenCullPush
{
	FVec4 Params{};
};

/// @brief Bytes of `FGPUDrivenCullPush` -- `sizeof`, with the frozen 16 B pinned below.
inline constexpr std::uint32_t KCullPushBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenCullPush));
static_assert(KCullPushBytes == 16u,
	"the cull push block is one vec4 (`FGPUDrivenCullPush` is the CPU-side packing helper of the "
	"`FGPUDrivenCullView::Params` row)");

/// @brief The draw pipeline's block: `ViewProj` + light + camera (96 B, inside the 128 B floor).
struct FGPUDrivenDrawPush
{
	FMat4 ViewProj;
	FVec4 LightDir{ 0.35f, 0.86f, 0.36f, 0.0f };
	FVec4 CameraPos{};
};

inline constexpr std::uint32_t KDrawPushBytes = Detail::KDrawPushBlockBytes;
static_assert(sizeof(FGPUDrivenDrawPush) == KDrawPushBytes,
	"FGPUDrivenDrawPush must stay exactly 96 B (mat4 + vec4 x2): the size is now the GENERATED "
	"`DrawPush.block` byte count, i.e. the same number the shader's `Push` declaration and the "
	"`VkPushConstantRange` read");
static_assert(offsetof(FGPUDrivenDrawPush, ViewProj) == Detail::KDrawPushOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated push-constant offset (`mat4 uViewProj`)");
static_assert(offsetof(FGPUDrivenDrawPush, LightDir) == Detail::KDrawPushOffset_LightDir,
	"LightDir: the C++ offsetof must equal the generated push-constant offset (`vec4 uLightDir`)");
static_assert(offsetof(FGPUDrivenDrawPush, CameraPos) == Detail::KDrawPushOffset_CameraPos,
	"CameraPos: the C++ offsetof must equal the generated offset (`vec4 uCameraPos`)");

// ── THE STORAGE-BLOCK SLOTS ──────────────────────────────────────────────────────────────────────
//
// The three Set 0 storage blocks are generated (`buffer`, std430, literal binding), so the slot the
// SHADER declares and the slot the descriptor-set arithmetic derives are now compared here instead of
// being two literals that happened to agree. `KInstanceBinding` / `KMeshRangeBinding` /
// `KCommandBinding` are `KStorageBufferBindingBase + 0 / 1 / 2` (`IRHI.h`).
static_assert(Detail::KInstanceTableBinding == KInstanceBinding,
	"`InstanceTable.block` declares `binding 12`: the instance table must be Set 0 storage slot 0 "
	"(`KStorageBufferBindingBase + 0`), which is what `BindStorageBuffer(0, ...)` binds");
static_assert(Detail::KMeshRangesBinding == KMeshRangeBinding,
	"`MeshRanges.block` declares `binding 13`: slot 1, what `BindStorageBuffer(1, ...)` binds");
static_assert(Detail::KDrawCommandsBinding == KCommandBinding,
	"`DrawCommands.block` declares `binding 14`: slot 2, what `BindStorageBuffer(2, ...)` binds");
static_assert(Detail::KInstanceTableSet == 0u && Detail::KMeshRangesSet == 0u
		&& Detail::KDrawCommandsSet == 0u,
	"all three storage blocks sit in descriptor SET 0 -- the only set this plugin ever writes");

// The four mechanism-private storage blocks. Their slots are NOT in the `K*Binding` table above
// (`KStorageBufferBindingBase + 0..3` is the cull family's four), they are the 5th/6th .. slot of their
// own pass, so what has to hold is that the block's literal `binding` equals the index the pass's
// `BindStorageBuffer(i, ...)` uses PLUS the base -- spelled here as a `>= base` floor and an exact slot
// where a named constant exists.
static_assert(Detail::KClusteredLightCountersBinding == KStorageBufferBindingBase + 2u,
	"the froxel grid's counters are Set 0 storage slot 2 (`binding 14`) -- `BindStorageBuffer(2, ...)`");
static_assert(Detail::KCompactElementsBinding == KStorageBufferBindingBase + 3u,
	"the tile binning's compact element list is slot 3 (`binding 15`) -- `BindStorageBuffer(3, ...)`");
static_assert(Detail::KBinCountersBinding == KStorageBufferBindingBase + 4u,
	"the tile binning's counters are slot 4 (`binding 16`) -- `BindStorageBuffer(4, ...)`, which is why "
	"that pass declares `StorageBufferBindingCount = 5`");
static_assert(Detail::KHierarchyMaskBinding == KStorageBufferBindingBase + 2u,
	"the node layer's candidate mask is slot 2 (`binding 14`) -- `BindStorageBuffer(2, ...)`");
static_assert(Detail::KClusteredLightCountersSet == 0u && Detail::KCompactElementsSet == 0u
		&& Detail::KBinCountersSet == 0u && Detail::KHierarchyMaskSet == 0u,
	"set 0, like every other descriptor this plugin writes");

// ── THE SECOND STORAGE-BLOCK WAVE (the 17 declarations that were still hand-written) ─────────────
//
// Every one of these blocks used to name its slot ONCE in the `.glsl` and ONCE implicitly in the
// `BindStorageBuffer(i, ...)` call that feeds it (the C++ side only knows `KStorageBufferBindingBase + i`).
// The two were kept in step by a comment. Now the generated `K<Prefix>Binding` is the shader's number
// and these asserts compare it with the C++ group arithmetic, so a block whose slot moved fails here
// instead of binding one pass's buffer over another pass's descriptor.

// The cull family's counter block: `binding 15` == slot 3 == `KCountBinding`, and its 11 words
// (`K_BUCKETS * 2 + 3` with `K_BUCKETS == 4`) are the frozen ABI `IGPUDriven.h` pins. The size is
// asserted, not just the slot, because a word count that grew would silently read the next buffer's
// first word as a bucket counter (`DrawIndexedIndirectCount` reads word `Bucket`).
static_assert(Detail::KDrawCountBinding == KCountBinding && Detail::KDrawCountSet == 0u,
	"`DrawCount.block` declares `binding 15` == `KStorageBufferBindingBase + 3`: the per-bucket counters are"
	" Set 0 storage slot 3, which is what `BindStorageBuffer(3, ...)` binds for the cull and the re-test");
static_assert(Detail::KDrawCountBlockBytes == 44u && Detail::KDrawCountOffset_Counts == 0u
		&& Detail::KDrawCountSpan_Counts == 44u,
	"the counter block is 11 words (`K_BUCKETS * 2 + 3`), 44 B, at byte 0: `IGPUDriven.h` pins the count and"
	" `DrawIndexedIndirectCount` reads word `Bucket` at offset `Bucket * 4`, so neither may move");

// The cluster batch: ONE buffer, TWO declarations at TWO slots (the append kernel writes it at slot 1
// because its slot 0 holds the input cluster list; the trim kernel declares nothing else and reads it
// at slot 0). A `.block` bakes its binding, which is why the two are separate files.
static_assert(Detail::KClusterBatchPushBufferBinding == KStorageBufferBindingBase + 1u
		&& Detail::KClusterBatchArgsBufferBinding == KStorageBufferBindingBase + 0u,
	"the batch buffer is declared at slot 1 for the append pass and slot 0 for the trim pass -- one buffer,"
	" two descriptor positions, two `.block`s");
static_assert(Detail::KClusterBatchPushBufferBlockBytes == 0u
		&& Detail::KClusterBatchArgsBufferBlockBytes == 0u,
	"both batch declarations are ONE runtime-sized word array: the fixed header is empty (the header words"
	" are the writers' `KBatchHeaderWords`, not part of the declaration)");

// The froxel grid's assignment buffer (slot 1) -- NOT the grid's uniform block, which is
// `ClusteredLightGrid.block` (`uView`) and lives in a different descriptor group.
static_assert(Detail::KClusteredLightGridBufferBinding == KStorageBufferBindingBase + 1u,
	"the froxel grid's index lists are Set 0 storage slot 1 (`binding 13`): slot 0 is the light table at"
	" `binding 12`, which is what `BindStorageBuffer(0/1, ...)` binds");

// The tile classifier's two outputs (slots 2 / 3) and their two 16 B / 8 B records.
static_assert(Detail::KMaterialBinsBinding == KStorageBufferBindingBase + 2u
		&& Detail::KTileBinsBinding == KStorageBufferBindingBase + 3u,
	"the classifier writes its bins at slot 2 and its compact (tile, bin) list at slot 3");
static_assert(Detail::KMaterialBinsStructBytes_Bins == 16u
		&& Detail::KMaterialBinsStride_Bins == 16u,
	"`struct MaterialBin` is four `uint`s, tightly packed by std430 (16 B, stride 16) -- the GLSL mirror of"
	" `FGPUDrivenMaterialBinGpu`, whose own `static_assert` pins the same number");
static_assert(Detail::KMaterialBinsOffset_Bins_uPixelCount == 0u
		&& Detail::KMaterialBinsOffset_Bins_uRouteMask == 4u
		&& Detail::KMaterialBinsOffset_Bins_uReserved0 == 8u
		&& Detail::KMaterialBinsOffset_Bins_uReserved1 == 12u,
	"the bin record's four word offsets must stay 0 / 4 / 8 / 12: the CPU zeroes it and reads lane 0 as the"
	" pixel count, so a member inserted in front would move the count it tests");
static_assert(Detail::KTileBinsBlockBytes == 0u,
	"the (tile, bin) list is ONE runtime-sized `uvec2` array: 8 B per entry, no fixed header");

// The MegaLights reservoir / counter tables (slots 1 / 3). The 32 B stride is `sizeof(FMegaLightReservoir)`
// as `Public/GPUDriven/MegaLights.h` asserts it, and it is also the number the host passes to `FillBuffer`
// (`PixelCount * sizeof(FMegaLightReservoir)`), so a record that grew here would zero a different amount
// than the kernel reads.
static_assert(Detail::KMegaReservoirTableBinding == KStorageBufferBindingBase + 1u
		&& Detail::KMegaCounterTableBinding == KStorageBufferBindingBase + 3u,
	"the reservoir table is slot 1 and the counter table slot 3 of the MegaLights pipeline (slot 0 is the"
	" light table, slot 2 the radiance output)");
static_assert(Detail::KMegaReservoirTableStructBytes_Reservoirs == 32u
		&& Detail::KMegaReservoirTableStride_Reservoirs == 32u,
	"`MegaLightsReservoir` is eight 4-byte scalars: std430 packs them with no padding, so the record and"
	" the array stride are both 32 B, exactly like `FMegaLightReservoir`");
static_assert(Detail::KMegaReservoirTableOffset_Reservoirs_LightIndex == 0u
		&& Detail::KMegaReservoirTableOffset_Reservoirs_Flags == 28u,
	"the reservoir's first and last members must stay at bytes 0 and 28: the CPU writes `LightIndex` first"
	" and tests `Flags` last, and both read the mapped buffer by this layout");

// The plan-B queue: ONE buffer, THREE declarations at THREE slots, one per pass -- the argument probe
// declares it alone (`binding 12`), the BFS step reads it at 14 and phase A at 15. Plus the cluster-exact
// pass's bucket counters, which reuse the NAME `NanoQueue` in GLSL but are the cull's 11-word counter block
// on that pass's slot 3 -- the same shape `DrawCount.block` gives the flat cull, at a different slot.
static_assert(Detail::KNanoQueueArgsBinding == KStorageBufferBindingBase + 0u
		&& Detail::KNanoQueueBfsBinding == KStorageBufferBindingBase + 2u
		&& Detail::KNanoQueueInstanceCullBinding == KStorageBufferBindingBase + 3u
		&& Detail::KNanoQueueCountsBinding == KStorageBufferBindingBase + 3u,
	"the plan-B queue is declared at slot 0 by the argument probe (`NanoQueueArgs`), at slot 2 by the BFS"
	" step (`NanoQueueBfs`) and at slot 3 by phase A (`NanoQueueInstanceCull`); the cluster-exact pass's"
	" `NanoQueueCounts` is the cull's counter block at its own slot 3");
static_assert(Detail::KNanoQueueArgsBlockBytes == 0u && Detail::KNanoQueueBfsBlockBytes == 0u
		&& Detail::KNanoQueueInstanceCullBlockBytes == 0u && Detail::KNanoQueueCountsBlockBytes == 44u,
	"the three queue declarations are ONE runtime-sized word array each; the cluster-exact pass's counter"
	" array is the fixed eleven words (`K_BUCKETS * 2 + 3`), like `DrawCount`");

// The programmable rasteriser's counter block: slot 4, i.e. the FIFTH storage slot of a pass that also
// declares jobs / indices / vertices / the 64-bit visibility buffer.
static_assert(Detail::KRasterCountersBinding == KStorageBufferBindingBase + 4u,
	"the rasteriser's counters are Set 0 storage slot 4 (`binding 16`): that pass declares"
	" `StorageBufferBindingCount = 5`, one more than the cull family's four");
static_assert(Detail::KRasterCountersBlockBytes == 0u,
	"the counter block is ONE runtime-sized word array: the slots are `KD_COUNTER_*`'s, not this file's");

// The shade-binning pass: the bin records (slot 1) and their per-bin indirect arguments (slot 2).
static_assert(Detail::KShadingBinsBinding == KStorageBufferBindingBase + 1u
		&& Detail::KShadingBinArgsBinding == KStorageBufferBindingBase + 2u,
	"the shade-binning bins are slot 1 (`binding 13`) and their dispatch arguments slot 2 (`binding 14`);"
	" slot 0 is the pixel -> bin id list at `binding 12`");
static_assert(Detail::KShadingBinsStructBytes_Bins == 32u && Detail::KShadingBinsStride_Bins == 32u
		&& Detail::KShadingBinsOffset_Bins_A == 0u && Detail::KShadingBinsOffset_Bins_B == 16u,
	"`struct ShadingBin` is two `uvec4`s (32 B, stride 32, rows at 0 and 16) -- the GLSL twin of"
	" `FGPUDrivenShadeBinGpu`, whose counters the allocator `atomicAdd`s through these two rows");
static_assert(Detail::KShadingBinArgsBlockBytes == 0u,
	"the per-bin arguments are ONE runtime-sized `uvec4` array: 16 B per bin is what makes"
	" `DispatchIndirect(Bin * 16)` legal, so the record may not grow");

// The streaming-feedback ring: slot 2 of the feedback kernel (instances 0, ranges 1, feedback 2).
static_assert(Detail::KStreamingFeedbackBinding == KStorageBufferBindingBase + 2u,
	"the feedback ring is Set 0 storage slot 2 (`binding 14`): slot 0 is the instance table and slot 1 the"
	" mesh ranges, exactly the two records the kernel decides a page is missing from");
static_assert(Detail::KStreamingFeedbackBlockBytes == 0u,
	"the ring is ONE runtime-sized word array: its capacity is the kernel's `GD_FEEDBACK_CAPACITY`, not a"
	" fixed header this declaration could carry");

// The 64-bit VISIBILITY BUFFER (NM-10 / NM-16a), in its TWO declarations. The two writers
// (`GPUDriven.ProgrammableRaster` and `GPUDriven.SwRaster`) spend Set 0 slots 0..2 on their job / index
// / vertex buffers, so the visibility target is slot 3; the two readers (the depth BRIDGE and
// `GPUDriven.SwDepthExtract`) read it at slot 0, so their declaration is `binding 12` and `readonly`.
// A `.block` bakes both, which is why one buffer seen by four kernels is two files -- and why these two
// asserts are what keeps `BindStorageBuffer(3, ...)` and `BindStorageBuffer(0, ...)` honest.
static_assert(Detail::KVisBuffer64Binding == KStorageBufferBindingBase + 3u
		&& Detail::KVisBuffer64Set == 0u,
	"`VisBuffer64.block` declares `binding 15` == `KStorageBufferBindingBase + 3`: the 64-bit target is"
	" Set 0 storage slot 3 of the programmable / software rasteriser, which is what"
	" `BindStorageBuffer(3, ...)` binds for those two dispatches");
static_assert(Detail::KVisBuffer64RoBinding == KStorageBufferBindingBase + 0u
		&& Detail::KVisBuffer64RoSet == 0u,
	"`VisBuffer64ReadOnly.block` declares `binding 12` == `KStorageBufferBindingBase + 0`: the depth"
	" bridge and the depth-extract kernel read the SAME bytes the rasterisers write through slot 3, at"
	" their own slot 0 (which is why the bridge declares the instance table at 13)");
// Both declarations are ONE runtime-sized `uint64_t` array: no fixed header, and pixel 0's word IS byte
// 0 -- a header word or a padding member inserted in front of the array would silently shift every
// record by its size while every pipeline still validated. The element itself is 8 B
// (`sizeof(std::uint64_t)`, std430 stride 8 -- the number glslang reports as the array's `ArrayStride`),
// and the module sizes both buffers as `pixel count * sizeof(std::uint64_t)`; there is no per-element
// constant because a runtime-sized array's `Span_` is 0 by definition (its bound is not a layout fact).
static_assert(Detail::KVisBuffer64BlockBytes == 0u && Detail::KVisBuffer64RoBlockBytes == 0u
		&& Detail::KVisBuffer64Offset_VisRecords == 0u
		&& Detail::KVisBuffer64Span_VisRecords == 0u
		&& Detail::KVisBuffer64RoOffset_VisRecords == 0u
		&& Detail::KVisBuffer64RoSpan_VisRecords == 0u
		&& sizeof(std::uint64_t) == 8u,
	"both visibility-buffer declarations are ONE runtime-sized `uint64_t` array at byte 0: the fixed"
	" header is empty and the element is 8 B, so the buffer the module allocates as"
	" `Width * Height * sizeof(std::uint64_t)` is exactly the array the kernels index");

// ── THE RECORD STRIDES (the shader's hand-declared `struct` vs the C++ record) ───────────────────
//
// The two records are `external` in their `.block` (every kernel keeps its own `struct` definition),
// so the generator owns only the LAYOUT -- and these asserts are what turn "the shader's mirror and
// `FGPUDriven*Gpu` agree" from a comment into a build failure. `Stride_` is the std430 stride BETWEEN
// array elements, which is the quantity a wrong mirror corrupts silently.
static_assert(Detail::KInstanceTableStructBytes_uInstances == KInstanceBytes,
	"`Instance` (the shader's `struct`) must be 112 B, like `FGPUDrivenInstanceGpu`");
static_assert(Detail::KInstanceTableStride_uInstances == KInstanceBytes,
	"the instance table's std430 element stride must be 112 B: a wrong stride reads every instance "
	"past index 0 at the wrong offset with ZERO validation errors");
// The GLSL row stores the C++ record's four trailing `uint32`s as ONE `uvec4 Meta` (the std430 layout is
// identical), so the last member is asserted against the FIRST of those four scalars, plus the 4-byte
// spacing that makes the row equivalent to the C++ record.
static_assert(Detail::KInstanceTableOffset_uInstances_Model == offsetof(FGPUDrivenInstanceGpu, Model)
		&& Detail::KInstanceTableOffset_uInstances_Tint == offsetof(FGPUDrivenInstanceGpu, Tint)
		&& Detail::KInstanceTableOffset_uInstances_Bounds == offsetof(FGPUDrivenInstanceGpu, Bounds)
		&& Detail::KInstanceTableOffset_uInstances_Meta == offsetof(FGPUDrivenInstanceGpu, MeshRange)
		&& offsetof(FGPUDrivenInstanceGpu, UserData) == offsetof(FGPUDrivenInstanceGpu, MeshRange) + 4u
		&& offsetof(FGPUDrivenInstanceGpu, Bucket) == offsetof(FGPUDrivenInstanceGpu, MeshRange) + 8u
		&& offsetof(FGPUDrivenInstanceGpu, MaterialId) == offsetof(FGPUDrivenInstanceGpu, MeshRange) + 12u,
	"every `Instance` member offset must equal the C++ record's `offsetof` (0 / 64 / 80 / 96)");
static_assert(Detail::KMeshRangesStructBytes_uRanges == KMeshRangeBytes,
	"`MeshRange` must be 96 B, like `FGPUDrivenMeshRangeGpu` (the W3-4 material row included)");
static_assert(Detail::KMeshRangesStride_uRanges == KMeshRangeBytes,
	"the mesh-range table's std430 element stride must be 96 B: an 80 B mirror reads the previous "
	"range's tail and writes garbage into the indirect command");
static_assert(Detail::KMeshRangesOffset_uRanges_Range == offsetof(FGPUDrivenMeshRangeGpu, FirstIndex)
		&& Detail::KMeshRangesOffset_uRanges_Min == offsetof(FGPUDrivenMeshRangeGpu, Min)
		&& Detail::KMeshRangesOffset_uRanges_Extent == offsetof(FGPUDrivenMeshRangeGpu, Extent)
		&& Detail::KMeshRangesOffset_uRanges_LocalBounds == offsetof(FGPUDrivenMeshRangeGpu, LocalBounds)
		&& Detail::KMeshRangesOffset_uRanges_ParentBounds
			== offsetof(FGPUDrivenMeshRangeGpu, ParentBounds)
		&& Detail::KMeshRangesOffset_uRanges_Material
			== offsetof(FGPUDrivenMeshRangeGpu, PackedNormalCone),
	"every `MeshRange` member offset must equal the C++ record's `offsetof` (0 / 16 / 32 / 48 / 64 "
	"/ 80) -- the W3-4 material row included");
static_assert(Detail::KDrawCommandsBlockBytes == 0u,
	"`DrawCommands` is ONE runtime-sized `uint` array: it has no fixed header, so its generated byte "
	"count must be 0 (the window comes from the bound buffer, never from this declaration)");

/// @brief The Visibility-Buffer RESOLVE block (uniform buffer, binding 0 of `GPUDriven.VisResolve`).
///
/// Why the material table rides HERE and not in a storage buffer: a Set 0 descriptor set has exactly FOUR
/// storage-buffer slots (`KStorageBufferBindingBase .. +3`), and the resolve already spends all four on the
/// instance table, the mesh-range table, the index pool and the combined vertex stream. The material table
/// is small, closed and per-frame (it is rebuilt whenever a material is registered), so a bounded inline
/// array costs one 4 KB uniform block and keeps the four SSBO slots for the data that is actually unbounded.
///
/// `KVisResolveMaterialCapacity` is therefore a HARD contract: a scene with more live materials than this
/// falls back to the forward path instead of shading with a truncated table (see `IsVisibilityBufferUsable`).
inline constexpr std::uint32_t KVisResolveMaterialCapacity = 32;

/// @brief One material record INSIDE the resolve block (identical to `FGPUDrivenMaterialGpu`, 112 B).
///
/// It is spelled as its own type because the resolve block is declared before the module's material table
/// (`FGPUDrivenMaterialGpu` lives with the module), and the two are filled field by field from each other.
/// The `static_assert`s below are what keep them byte-identical: the record is `vec4 x2` + 2 floats +
/// 6 uints + `vec2` (= 64 B) followed by the two APPENDED `vec4`s of the 3A-2 shading-model surface and
/// the APPENDED `uvec4 EmissiveExtra` of the 3A-3 emissive-map channel.
///
/// 3A note: the record gained `NormalSlot` / `OrmSlot` (the optional bindless normal + ORM maps) WITHOUT
/// growing past 64 B -- the two uints took the first half of the old trailing `vec4 Reserved`, and the tail
/// is a `vec2` (8 B) instead. `AlbedoSlot` therefore stays at byte 40 and every existing shader offset is
/// preserved; the `unwrap_shared` the physical branch does is `Roughness * ORM.g`, `Metalness * ORM.b`.
///
/// 3A-2 note (the 64 B -> 96 B growth): the trailing `vec2 Reserved` became the two uints
/// `ShadingModel` / `BlendMode`, so bytes `0..63` are byte-for-byte the SAME fields at the SAME offsets,
/// and two `vec4`s (`ShadowTintAndDirect` / `SurfaceExtra`) were APPENDED at bytes 64 / 80. The GLSL
/// `struct Material` mirrors this exactly, and there are now TWO sources for it that cannot drift: the
/// forward stage's own definition (it feeds the material SSBO) and
/// `Shaders/Blocks/ResolveView.block`'s record, which the visibility resolve and the auxiliary
/// thin-normal pass splice from one `.block`.
///
/// 3A-3 / F3 note (the 96 B -> 112 B growth): `uvec4 EmissiveExtra` is APPENDED at byte 96, so every
/// pre-F3 offset is unchanged and a material with no emissive map carries `x == KInvalidBindlessIndex`,
/// which the shader treats exactly like the pre-F3 "no map".
/// @brief The GLSL `uvec4 EmissiveExtra` tail of one material record, spelled as four `uint32` words.
///
/// Four named words (not a `std::array` or a nested `uvec4` type the engine does not have) because the house
/// style pins every `std430` tail member by name: the `static_assert` below is what makes `sizeof` 16 and
/// therefore what makes the C++ offset of the NEXT record agree with the GLSL array stride.
struct FGPUDrivenMaterialExtra
{
	/// @brief `.x` -- the bindless Set 1 slot of this material's EMISSIVE map (or the invalid sentinel).
	std::uint32_t EmissiveSlot = KInvalidBindlessIndex;

	/// @brief `.y` -- the engine Material's 14-bit SHADING BIN id (`IMaterialService::GetShadingBinId`).
	///
	/// Gap #1 / 1.3: this word used to be `ReservedY`, documented as "always 0". It now carries the REAL
	/// binding to `Plugins/Rendering/Material`, which is the whole point of the bridge: the tile-binning route of that
	/// plugin can be resolved from the same record the shading stage already reads, instead of a second
	/// lookup keyed by something the GPU does not have.
	///
	/// `0` is the documented "no engine material bound" value, so a caller that registers a GPUDriven-only
	/// material (every pre-Gap-#1 caller, `Samples/RHIDemo`, `Samples/Sandbox`) produces exactly the same
	/// bytes as before.
	std::uint32_t ShadingBinId = 0;

	/// @brief `.z` -- the engine Material INSTANCE index (`IMaterialService::GetInstanceIndex`), or `0`.
	///
	/// This is the `InstanceId` a `Material`-generated shader puts into its push-constant block to resolve its
	/// parameter block; publishing it on the GPU record is what lets a future consumer shade through the
	/// engine material pipeline without a second CPU table.
	std::uint32_t MaterialInstanceIndex = 0;

	/// @brief `.w` -- the engine Material INSTANCE generation that `MaterialInstanceIndex` was valid for.
	///
	/// The generation is what turns the index into a real handle: an instance destroyed and re-created reuses
	/// the index, so a consumer that compared indexes alone would silently shade with a stranger's parameters.
	std::uint32_t MaterialInstanceGeneration = 0;
};

static_assert(sizeof(FGPUDrivenMaterialExtra) == 16u,
	"the APPENDED emissive tail is one `uvec4` (16 B): a different size moves the record stride the shader "
	"derives from its own `struct Material`");

/// @brief The GLSL `uvec4 AuxExtra` tail of one material record (Wave 2 / E3), spelled as four words.
///
/// WHY A SECOND `uvec4` AND NOT A FREE WORD IN `EmissiveExtra`: all four words of `EmissiveExtra` are
/// LOAD-BEARING (`x` = the emissive map's bindless slot, `y` = the engine material's shading bin, `z` = its
/// instance index, `w` = that instance's generation) -- `x` is read by the fragment stage and `yzw` by the
/// `Material` bridge. Squeezing the ramp slot into one of them would either lose the emissive map or lose
/// the instance handle, so the record grows by one 16 B row instead: 112 B -> 128 B, which std430 and
/// std140 both keep as a legal stride (a multiple of 16) and which the ONE `.block` generator re-derives
/// for the resolve block's inline table at the same time.
struct FGPUDrivenMaterialAuxExtra
{
	/// @brief `.x` -- the bindless Set 1 slot of this material's TOON RAMP LUT, or the invalid sentinel.
	///
	/// `0xFFFFFFFFu` is the "no ramp" answer and is exactly the arm the shader takes for the pre-ramp
	/// `smoothstep(-0.08, 0.22, NdotL)` banding, so a material that never authors one is byte-identical.
	std::uint32_t RampSlot = KInvalidBindlessIndex;

	/// @brief `.y` -- the three generic vertex-slot bindings, packed by `PackGpuDrivenSlotBindings`.
	///
	/// `[0..3]` = `TangentSlot`, `[4..7]` = `VertexTintSlot`, `[8..11]` = `OutlineNormalSlot`, each a 3-bit
	/// field whose value `>= 4` means "unbound". The AUTHORITATIVE `uint8` values stay on the CPU
	/// descriptor; this word exists so a consumer that only has the GPU record (the shading resolve, an
	/// `OutlinePass`, a debug view) can still tell which slot carries what without a second CPU table.
	std::uint32_t SlotBindingsPacked = 0;

	/// @brief `.z` -- reserved `0` (keeps the row 16 B and the record a multiple of 16).
	std::uint32_t ReservedZ = 0;

	/// @brief `.w` -- reserved `0`.
	std::uint32_t ReservedW = 0;
};

static_assert(sizeof(FGPUDrivenMaterialAuxExtra) == 16u,
	"the APPENDED aux tail is one `uvec4` (16 B): the record's stride is 128 B only while this holds");

struct FGPUDrivenVisMaterial
{
	FVec4 BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4 Emissive{ 0.0f, 0.0f, 0.0f, 0.0f };
	float Roughness = 0.5f;
	float Metalness = 0.0f;
	std::uint32_t AlbedoSlot = KInvalidBindlessIndex;
	/// @brief `EMaterialFlag*` bits (`bit 0` = has a normal map, `bit 1` = an ORM map, `bit 2` = emissive,
	///        `bit 3` = hardware-sRGB albedo, `bit 4` = hardware-sRGB emissive, `bit 5` = two-sided).
	std::uint32_t Flags = 0;
	std::uint32_t NormalSlot = KInvalidBindlessIndex;
	std::uint32_t OrmSlot = KInvalidBindlessIndex;
	/// @brief `EGPUDrivenShadingModelType` ordinal (`0` = `DefaultLit`, ... `6` = `CustomLighting`).
	std::uint32_t ShadingModel = 0;
	/// @brief `EGPUDrivenBlendModeType` ordinal (`0` = `Opaque` ... `4` = `PremultipliedAlpha`).
	std::uint32_t BlendMode = 0;

	/// @brief `rgb` = the stylised `ShadowTint`, `w` = `DirectLightScale` (byte 64).
	FVec4 ShadowTintAndDirect{ 0.32f, 0.36f, 0.46f, 1.0f };

	/// @brief `xy` = `UvTiling`, `z` = `ShadowDirectLightScale`, `w` = `AlphaCutoff` (byte 80).
	FVec4 SurfaceExtra{ 1.0f, 1.0f, 0.35f, 0.333f };

	/// @brief `x` = the bindless Set 1 slot of this material's EMISSIVE map, `yzw` reserved `0` (byte 96).
	///
	/// A `uvec4` (not a `uvec2` + padding) because std430 / std140 both round a struct's tail up to the
	/// 16 B alignment of its largest member: spelling the tail as one `uvec4` makes the C++ `sizeof` and the
	/// GLSL stride agree without a second `static_assert` on the rounding rule.
	FGPUDrivenMaterialExtra EmissiveExtra{}; ///< APPENDED at byte 96; `.EmissiveSlot` == `KInvalidBindlessIndex`.

	/// @brief `x` = the bindless slot of the toon RAMP LUT (or the sentinel), `y` = the packed slot
	///        bindings, `zw` reserved `0` (APPENDED at byte 112).
	FGPUDrivenMaterialAuxExtra AuxExtra{}; ///< APPENDED at byte 112; `.RampSlot` == `KInvalidBindlessIndex`.
};

static_assert(sizeof(FGPUDrivenVisMaterial) == Detail::KResolveStructBytes_Materials,
	"an inline resolve material must be exactly `struct Material` of `Shaders/Blocks/ResolveView.block` -- "
	"128 B, like the forward path's SSBO record");
static_assert(offsetof(FGPUDrivenVisMaterial, AuxExtra) == Detail::KResolveOffset_Materials_AuxExtra
		- Detail::KResolveOffset_Materials,
	"the APPENDED AuxExtra must sit at record offset 112 -- the first byte after the 3A-3 emissive row -- in "
	"the forward SSBO and in this inline resolve record alike");
static_assert(Detail::KResolveStride_Materials == Detail::KResolveStructBytes_Materials,
	"the resolve material array's std140 stride must equal the record size: a record that is not a multiple "
	"of 16 B would stride differently from `sizeof(FGPUDrivenVisMaterial)` and the second record would be "
	"read at the wrong byte");
// ── THE 13 RECORD MEMBERS, EACH PINNED AGAINST THE GENERATED std140 OFFSET ───────────────────────
//
// `Detail::KResolveOffset_Materials_<Member>` is the ABSOLUTE block offset of that member inside
// `uMaterials[0]`, so subtracting the array's own offset gives the RECORD-relative byte -- exactly what
// `offsetof` reports. A member that moves in the `.block` or in this struct fails the build here, in every
// translation unit that includes this header (the previous guard compared three hand-written literals and
// could not see a swap of two same-sized neighbours).
static_assert(offsetof(FGPUDrivenVisMaterial, BaseColor) == Detail::KResolveOffset_Materials_BaseColor
		- Detail::KResolveOffset_Materials,
	"BaseColor must sit at the .block's record offset 0");
static_assert(offsetof(FGPUDrivenVisMaterial, Emissive) == Detail::KResolveOffset_Materials_Emissive
		- Detail::KResolveOffset_Materials,
	"Emissive must sit at the .block's record offset 16");
static_assert(offsetof(FGPUDrivenVisMaterial, Roughness) == Detail::KResolveOffset_Materials_Roughness
		- Detail::KResolveOffset_Materials,
	"Roughness must sit at the .block's record offset 32");
static_assert(offsetof(FGPUDrivenVisMaterial, Metalness) == Detail::KResolveOffset_Materials_Metalness
		- Detail::KResolveOffset_Materials,
	"Metalness must sit at the .block's record offset 36");
static_assert(offsetof(FGPUDrivenVisMaterial, AlbedoSlot) == Detail::KResolveOffset_Materials_AlbedoSlot
		- Detail::KResolveOffset_Materials,
	"AlbedoSlot must sit at the .block's record offset 40: a shifted offset reads the Flags word (or a "
	"neighbour's slot) as a texture index");
static_assert(offsetof(FGPUDrivenVisMaterial, Flags) == Detail::KResolveOffset_Materials_Flags
		- Detail::KResolveOffset_Materials,
	"Flags must sit at the .block's record offset 44");
static_assert(offsetof(FGPUDrivenVisMaterial, NormalSlot) == Detail::KResolveOffset_Materials_NormalSlot
		- Detail::KResolveOffset_Materials,
	"NormalSlot must sit at the .block's record offset 48");
static_assert(offsetof(FGPUDrivenVisMaterial, OrmSlot) == Detail::KResolveOffset_Materials_OrmSlot
		- Detail::KResolveOffset_Materials,
	"OrmSlot must sit at the .block's record offset 52");
static_assert(offsetof(FGPUDrivenVisMaterial, ShadingModel) == Detail::KResolveOffset_Materials_ShadingModel
		- Detail::KResolveOffset_Materials,
	"ShadingModel takes the old trailing `vec2 Reserved`'s first word (record offset 56), so every pre-3A-2 "
	"field keeps its offset");
static_assert(offsetof(FGPUDrivenVisMaterial, BlendMode) == Detail::KResolveOffset_Materials_BlendMode
		- Detail::KResolveOffset_Materials,
	"BlendMode takes the old trailing `vec2 Reserved`'s second word (record offset 60)");
static_assert(offsetof(FGPUDrivenVisMaterial, ShadowTintAndDirect)
		== Detail::KResolveOffset_Materials_ShadowTintAndDirect - Detail::KResolveOffset_Materials,
	"the APPENDED ShadowTintAndDirect vec4 must sit at record offset 64: std140 requires a vec4 on a 16 B "
	"boundary and the .block declares it exactly there");
static_assert(offsetof(FGPUDrivenVisMaterial, SurfaceExtra) == Detail::KResolveOffset_Materials_SurfaceExtra
		- Detail::KResolveOffset_Materials,
	"the APPENDED SurfaceExtra vec4 must sit at record offset 80");
static_assert(offsetof(FGPUDrivenVisMaterial, EmissiveExtra) == Detail::KResolveOffset_Materials_EmissiveExtra
		- Detail::KResolveOffset_Materials,
	"the APPENDED EmissiveExtra must sit at record offset 96 -- the first byte after the 3A-2 record -- in the "
	"forward SSBO and in this inline resolve record alike");

struct FGPUDrivenVisResolveView
{
	FMat4 ViewProj;
	FVec4 LightDir{ 0.35f, 0.86f, 0.36f, 0.0f };
	FVec4 CameraPos{};

	/// @brief `xy` = viewport size in pixels, `zw` = `1 / xy`.
	FVec4 ScreenSize{};

	/// @brief Reserved tail of the matrix block (keeps the layout 16-byte aligned throughout).
	FVec4 Reserved{};

	/// @brief The material table: `x` = how many entries of `Materials` are live.
	FVec4 MaterialParams{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief NM-16a: the REAL counts the resolve validates against.
	///
	/// `x` = live instance count, `z` = live mesh range count. The resolve used to hard-code `4096` as the
	/// range-id ceiling, which both truncated a legal id above it and (because the writer packs 16 bits)
	/// accepted a corrupt id below it. There is no dynamic array in this struct either side of the field, so
	/// appending it moves NOTHING but itself: the material table starts at `160` bytes (16-byte aligned),
	/// which is the exact `std140` offset the resolve shader declares.
	FVec4 Params{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief The inline material records (`std140`-compatible: vec4 x3 + 2 float + 2 uint == 64 B).
	FGPUDrivenVisMaterial Materials[KVisResolveMaterialCapacity]{};
};

/// @brief The block's byte size, GENERATED from `Shaders/Blocks/ResolveView.block` (3 744 B).
///
/// `Detail::KResolveBlockBytes` is the end of the last field rounded up to the block's largest std140
/// alignment, produced by the SAME pass that writes the `layout(offset = N)` of the declaration BOTH
/// resolve stages splice. The hand-computed `160u + 112u * KVisResolveMaterialCapacity` is gone: appending a
/// field to the `.block` moves this constant, the GLSL and the offsets below together.
inline constexpr std::uint32_t KVisResolveViewBytes = Detail::KResolveBlockBytes;
static_assert(sizeof(FGPUDrivenVisResolveView) == KVisResolveViewBytes,
	"FGPUDrivenVisResolveView must mirror the resolve shader's block byte for byte");
static_assert(offsetof(FGPUDrivenVisResolveView, ViewProj) == Detail::KResolveOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset (`mat4 uViewProj`)");
static_assert(offsetof(FGPUDrivenVisResolveView, LightDir) == Detail::KResolveOffset_LightDir,
	"LightDir: the C++ offsetof must equal the generated std140 offset (`vec4 uLightDir`)");
static_assert(offsetof(FGPUDrivenVisResolveView, CameraPos) == Detail::KResolveOffset_CameraPos,
	"CameraPos: the C++ offsetof must equal the generated std140 offset (`vec4 uCameraPos`)");
static_assert(offsetof(FGPUDrivenVisResolveView, ScreenSize) == Detail::KResolveOffset_Screen,
	"ScreenSize: the C++ offsetof must equal the generated std140 offset (`vec4 uScreen`)");
static_assert(offsetof(FGPUDrivenVisResolveView, Reserved) == Detail::KResolveOffset_Reserved,
	"Reserved: the C++ offsetof must equal the generated std140 offset (`vec4 uReserved`)");
static_assert(offsetof(FGPUDrivenVisResolveView, MaterialParams) == Detail::KResolveOffset_MaterialParams,
	"MaterialParams: the C++ offsetof must equal the generated std140 offset (`vec4 uMaterialParams`), which "
	"sits immediately before the inline records");
static_assert(offsetof(FGPUDrivenVisResolveView, Params) == Detail::KResolveOffset_Params,
	"Params: the C++ offsetof must equal the generated std140 offset (`vec4 uParams`)");
static_assert(offsetof(FGPUDrivenVisResolveView, Materials) == Detail::KResolveOffset_Materials,
	"the inline material records start where the .block's `Material uMaterials[32]` starts: four matrix-block "
	"vec4s (0..64), ScreenSize / Reserved / MaterialParams / Params (64..160), then the records");
static_assert(sizeof(FGPUDrivenVisResolveView::Materials) == Detail::KResolveSpan_Materials,
	"the C++ material array's byte span must equal `Material Materials[32]` of the .block -- a different "
	"length would let the shader read a record the CPU never fills");
static_assert(Detail::KResolveSpan_Materials
		== Detail::KResolveStructBytes_Materials * KVisResolveMaterialCapacity,
	"`KVisResolveMaterialCapacity` must equal the `.block`'s `Materials[32]`: the capacity is the one bound "
	"`IsVisibilityBufferUsable` rejects a scene against, so the two spellings have to be the same number");

/// @brief One vertex of the COMBINED stream the visibility resolve reads (`16 B`, one SSBO).
///
/// Why a combined stream exists at all: the resolve needs position, normal and UV0 for the SAME vertex, and
/// a Set 0 layout only has four storage-buffer slots. Interleaving the three into one 16 B record turns
/// "three buffers" into one, which is what makes the whole resolve fit in its descriptor set -- at exactly
/// the same 16 B/vertex the three separate streams already cost. It is created LAZILY (the first frame a
/// view asks for the mode), so a process that never uses it pays zero bytes.
struct FGPUDrivenVisVertex
{
	FGPUDrivenQuantizedPosition Position; ///< 8 B (UNORM16 xyz inside the mesh AABB + pad)
	FGPUDrivenQuantizedNormal   Normal;   ///< 4 B (octahedral SNORM16)
	std::uint32_t               UV0 = 0;  ///< 4 B (UNORM16 x2)
};

/// @brief Bytes of ONE `FGPUDrivenVisVertex` -- `sizeof`, with the frozen 16 B pinned below.
inline constexpr std::uint32_t KVisVertexBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenVisVertex));
static_assert(KVisVertexBytes == 16u,
	"FGPUDrivenVisVertex must stay exactly 16 B (8 + 4 + 4): the resolve shader reads uvec4 strides");

// -- W3-4 / NM-10: the SOFTWARE-raster WORK ITEM (`GPUDriven.SwRaster`) --------------------------------
//
// Why a SELF-CONTAINED record: the software rasteriser needs the instance matrix, the cluster's object
// space AABB (to decode the quantized positions), the index window and the identity of the pixel it is
// about to write. Fetching those from four separate tables would need four storage buffers, and a
// visibility-buffer renderer has already spent all four Set 0 slots on the pool. The cull pass therefore
// COPIES the twelve values it already has in registers into this record, and the rasteriser reads ONE
// buffer.
//
// Layout (std430, 128 B = eight `uvec4`, which is exactly how the cull kernel writes it through its
// untyped `uint uWords[]` command buffer):
//
//   words 0..3   `Model`  -- the instance's object-to-world matrix (four `vec4` rows)
//   words 4      `Min`    -- xyz = the cluster's OBJECT-space AABB minimum (`w` unused)
//   words 5      `Extent` -- xyz = the cluster's OBJECT-space AABB extent  (`w` unused)
//   words 6      `Range`  -- x = FirstIndex, y = IndexCount, z = VertexBase, w = InstanceId + 1
//   words 7      `Extra`  -- x = the mesh range index (the VisBuffer's `g` word needs it), yzw reserved
//
// `Range.w == 0` is the "this slot is EMPTY" sentinel: the cull pass CLEARS the whole job window with one
// `FillBuffer` before its dispatch, so the rasteriser can dispatch over the full window and let the empty
// slots return immediately instead of reading a GPU-side counter it has no descriptor slot for.
struct alignas(16) FGPUDrivenSwJob
{
	FMat4         Model{};
	FVec4         Min{};
	FVec4         Extent{};
	/// @brief `x` = FirstIndex, `y` = IndexCount, `z` = VertexBase, `w` = InstanceId + 1 (`0` = empty).
	std::uint32_t Range[4]{ 0u, 0u, 0u, 0u };
	/// @brief `x` = the mesh range index, `yzw` reserved.
	std::uint32_t Extra[4]{ 0u, 0u, 0u, 0u };
};

/// @brief Bytes of ONE `FGPUDrivenSwJob` -- `sizeof`, with the frozen 128 B pinned below.
inline constexpr std::uint32_t KSwJobBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenSwJob));
/// @brief Words of one `FGPUDrivenSwJob` (`KSwJobBytes / 4`): the stride the cull kernel writes with.
inline constexpr std::uint32_t KSwJobWords = KSwJobBytes / 4u;
static_assert(KSwJobBytes == 128u, "a software-raster work item is eight uvec4 words");
static_assert(offsetof(FGPUDrivenSwJob, Min) == 64 && offsetof(FGPUDrivenSwJob, Range) == 96
		&& offsetof(FGPUDrivenSwJob, Extra) == 112,
	"FGPUDrivenSwJob is the std430 slice `GPUDriven.SwRaster` declares: a shifted field feeds the "
	"rasteriser another instance's matrix");

/// @brief Where the SW job window starts, in 4-byte words, inside the per-view command buffer.
///
/// The window is APPENDED after the four bucket windows, the shared deferred queue and the hierarchy
/// candidate mask, and the CPU always aligns it to 256 bytes (= 64 words, Vulkan's guaranteed
/// `minStorageBufferOffsetAlignment`) so `BindStorageBuffer(..., Offset, ...)` stays legal. The GLSL twin is
/// `KDSwJobBaseWord()` in `GPUDrivenShaders.h`: both sides must produce the same number, which is why the
/// arithmetic lives in ONE place per side and is spelled identically.
[[nodiscard]] constexpr std::uint32_t SwJobBaseWords(std::uint32_t BucketCapacity,
	std::uint32_t MaskWords) noexcept
{
	const std::uint32_t Unaligned = BucketCapacity * 21u + MaskWords;
	return ((Unaligned + 63u) / 64u) * 64u;
}

/// @brief A view's hierarchy candidate-mask word count for `Instances * Ranges` bits.
///
/// The mask is one BIT per `(instance, mesh range)` pair, packed into `uint32` words: a cluster is a
/// candidate when the node layer proved its leaf band survived, and the flat cull then applies the exact
/// per-cluster cut. That is what makes "the switch changes no pixel" a data property (the mask can only
/// remove provable rejects) instead of a hope.
///
/// @return `0` when the product would exceed `KMaxHierarchyMaskBytes`, in which case the pass is NOT
///         recorded and the flag bit stays clear (the cull then runs its flat path unchanged -- slower,
///         never wrong).
inline constexpr std::uint64_t KMaxHierarchyMaskBytes = 8ull * 1024ull * 1024ull;

[[nodiscard]] constexpr std::uint32_t HierarchyMaskWords(std::uint64_t InstanceCount,
	std::uint64_t RangeCount) noexcept
{
	const std::uint64_t Bits  = InstanceCount * RangeCount;
	const std::uint64_t Words = (Bits + 31ull) / 32ull;
	return (Words * 4ull > KMaxHierarchyMaskBytes) ? 0u : static_cast<std::uint32_t>(Words);
}

// -- Stage 3: the CLUSTERED LIGHT GRID block and its counter mirror ------------------------------------

/// @brief The uniform block `GPUDriven.ClusteredLightCull` reads (`set 0, binding 0`, std140, 112 B).
///
/// The kernel SCATTERS lights into froxels (one thread per light, one `atomicAdd` per froxel it touches),
/// which is the only ordering that does not need the view-projection INVERTED: the sphere's froxel span is
/// derived from the light's own `Clip.w` (the view-space depth) with the SAME log bucket function the CPU
/// reference `ClusteredLightSliceSpanOfSphere` uses. One 4x4 inverse per froxel -- 3456 of them per frame --
/// would otherwise be the most expensive thing this pass does.
struct FClusteredLightGridBlock
{
	/// @brief World -> clip of the view the grid partitions.
	FMat4 ViewProj;

	/// @brief `x` = grid X (`16`), `y` = grid Y (`9`), `z` = grid Z (`24`), `w` = per-froxel list stride.
	FVec4 Grid{ 16.0f, 9.0f, 24.0f, 32.0f };

	/// @brief `x` = near (metres), `y` = far, `z` = light count, `w` = `Z / log(Far / Near)`.
	FVec4 Range{ 0.1f, 200.0f, 0.0f, 0.0f };

	/// @brief `x` = the grid buffer's header BYTES (where the compact lists begin), `yzw` reserved.
	FVec4 Offsets{};
};

/// @brief The block's byte size, GENERATED from `Shaders/Blocks/ClusteredLightGrid.block`.
///
/// `Detail::KClusteredLightGridBlockBytes` is produced by the SAME std140 pass that writes the
/// `layout(offset = N)` of the GLSL declaration `GPUDriven.ClusteredLightCull` splices, and the module
/// sizes the upload from it, so the one `memcpy` into this record cannot over- or under-run the buffer.
inline constexpr std::uint32_t KClusteredLightGridBlockBytes = Detail::KClusteredLightGridBlockBytes;

static_assert(sizeof(FClusteredLightGridBlock) == KClusteredLightGridBlockBytes,
	"FClusteredLightGridBlock must stay exactly the generated std140 block (`mat4 + vec4 x3`)");
static_assert(offsetof(FClusteredLightGridBlock, ViewProj) == Detail::KClusteredLightGridOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FClusteredLightGridBlock, Grid) == Detail::KClusteredLightGridOffset_Grid,
	"Grid: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FClusteredLightGridBlock, Range) == Detail::KClusteredLightGridOffset_Range,
	"Range: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FClusteredLightGridBlock, Offsets) == Detail::KClusteredLightGridOffset_Offsets,
	"Offsets: the C++ offsetof must equal the generated std140 offset");
static_assert(std::is_trivially_copyable_v<FClusteredLightGridBlock>,
	"the grid block is one memcpy into a persistently mapped uniform slot");

/// @brief The `uint32` words of the grid counter mirror (`GpuToCpu`, drained with an invalidate + memcpy).
///
/// The kernel `atomicAdd`s these, so the CPU reads what the GPU really assigned -- never a re-derivation of
/// "how many lights probably overlap". Word order mirrors `FClusteredLightGridStats` and is pinned by the
/// `static_assert` below.
inline constexpr std::uint32_t KClusteredLightCounterWords = 6u;
inline constexpr std::uint32_t KClusteredLightCounterWordNonEmpty     = 1u;
inline constexpr std::uint32_t KClusteredLightCounterWordAssigned     = 2u;
inline constexpr std::uint32_t KClusteredLightCounterWordOverflow     = 3u;
inline constexpr std::uint32_t KClusteredLightCounterWordMaxPerFroxel = 4u;
static_assert(KClusteredLightCounterWordMaxPerFroxel + 2u == KClusteredLightCounterWords,
	"the mirror is: [lights, non-empty froxels, assigned indices, overflow froxels, fullest froxel, reserved]");

/// @brief The push block of `GPUDriven.MaterialClassify` (`8 x 8` tile dispatch, 48 B).
struct FGPUDrivenClassifyPush
{
	/// @brief `x` = screen width, `y` = screen height, `z` = live instance count, `w` = live range count.
	FVec4 Params;
	/// @brief The camera world position (the depth bucket's distance origin).
	FVec4 CameraPos;
	/// @brief `x` = the near plane the depth bucket starts at, `yzw` reserved.
	FVec4 Extra;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenClassifyPush>, "push blocks are memcpy'd verbatim");

/// @brief The push block of `GPUDriven.EmitDepthTargets` (`x` = width, `y` = height).
struct FGPUDrivenEmitDepthPush
{
	FVec4 Params;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenEmitDepthPush>,
	"the depth-bridge push block is one `FVec4`, memcpy'd verbatim");

// -- The stage-hook table --------------------------------------------------------------------

/// @brief The fixed-slot hook table: one `std::array` per stage, so insertion never has to sort.
///
/// The table is FRAME-STATIC by contract (register at setup, never mid-frame), which is what makes the stage
/// machine able to walk it without a lock and lets a hook's lifetime be the registering module's problem.
struct FGPUDrivenHookTable
{
	/// @brief Per-stage slot lists, in registration order (a predicate list, not a single hook).
	std::array<std::array<IGPUDrivenStageHook*, KGPUDrivenMaxHooksPerStage>, KGPUDrivenStageCount> Slots{};

	/// @brief How many slots of each stage are occupied.
	std::array<std::size_t, KGPUDrivenStageCount> Counts{};

	[[nodiscard]] std::size_t GetCount(EGPUDrivenStageType Stage) const noexcept
	{
		const auto Index = static_cast<std::size_t>(Stage);
		return (Index < KGPUDrivenStageCount) ? Counts[Index] : 0u;
	}

	[[nodiscard]] bool HasAny(EGPUDrivenStageType Stage) const noexcept { return GetCount(Stage) > 0u; }

	/// @brief `true` when another hook already owns `Name` (a duplicate would make a log ambiguous).
	[[nodiscard]] bool IsNameTaken(std::string_view Name) const noexcept
	{
		for (const auto& StageSlots : Slots)
		{
			for (IGPUDrivenStageHook* Hook : StageSlots)
			{
				if (Hook != nullptr && Hook->GetName() == Name)
				{
					return true;
				}
			}
		}
		return false;
	}

	/// @brief Total registered hooks across every stage (diagnostics / acceptance assertions).
	[[nodiscard]] std::size_t GetTotalCount() const noexcept
	{
		std::size_t Total = 0;
		for (const std::size_t Count : Counts)
		{
			Total += Count;
		}
		return Total;
	}

	/// @brief Appends `Hook` to its stage. Returns `false` when the stage is full or already contains it.
	bool Insert(IGPUDrivenStageHook& Hook) noexcept
	{
		const auto Index = static_cast<std::size_t>(Hook.GetStageType());
		if (Index >= KGPUDrivenStageCount || Counts[Index] >= KGPUDrivenMaxHooksPerStage)
		{
			return false;
		}
		Slots[Index][Counts[Index]] = &Hook;
		++Counts[Index];
		return true;
	}

	/// @brief Removes `Hook`, keeping the stage's registration order. Returns `false` when it is absent.
	bool Remove(IGPUDrivenStageHook& Hook) noexcept
	{
		const auto Index = static_cast<std::size_t>(Hook.GetStageType());
		if (Index >= KGPUDrivenStageCount)
		{
			return false;
		}
		for (std::size_t Slot = 0; Slot < Counts[Index]; ++Slot)
		{
			if (Slots[Index][Slot] == &Hook)
			{
				for (std::size_t Shift = Slot; Shift + 1u < Counts[Index]; ++Shift)
				{
					Slots[Index][Shift] = Slots[Index][Shift + 1u];
				}
				Slots[Index][Counts[Index] - 1u] = nullptr;
				--Counts[Index];
				return true;
			}
		}
		return false;
	}
};

/// @brief One scatter record: the target row plus the full instance value (std430, 128 B).
///
/// 128 B is the whole point of the layout: every member is 16-byte aligned, so a `memcpy` of the CPU array
/// is already a legal std430 buffer. The row index rides in the FIRST vec4 so the GPU never needs a parallel
/// index array.
struct FGPUDrivenScatterEntry
{
	/// @brief `x` = target row, `yzw` = reserved (keeps the struct 16-byte aligned).
	std::uint32_t Index   = 0;
	std::uint32_t Reserved0 = 0;
	std::uint32_t Reserved1 = 0;
	std::uint32_t Reserved2 = 0;

	FMat4         Model;
	FVec4         Tint{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4         Bounds;
	std::uint32_t MeshRange = KGPUDrivenInvalidMeshId;
	std::uint32_t UserData  = 0;
	std::uint32_t Bucket    = 0;
	std::uint32_t MaterialId = 0;
};

/// @brief Bytes of ONE `FGPUDrivenScatterEntry` -- `sizeof`, with the frozen 128 B pinned below.
inline constexpr std::uint32_t KScatterEntryBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenScatterEntry));
static_assert(KScatterEntryBytes == 128u,
	"FGPUDrivenScatterEntry must stay exactly 128 B (uvec4 + mat4 + vec4 x2 + uvec4)");
static_assert(std::is_trivially_copyable_v<FGPUDrivenScatterEntry>,
	"the scatter batch is one memcpy into a persistently mapped buffer");

/// @brief Push block of the scatter kernel: `x` = entry count, `y` = scene capacity.
struct FGPUDrivenScatterPush
{
	FVec4 Params;
};
// ── THE PUSH-CONSTANT RANGES: the size IS the generated byte count ───────────────────────────────
//
// A `pushconstant` `.block` emits `K<Prefix>BlockBytes`, and that number is EXACTLY the
// `VkPushConstantRange::size` the pipeline layout declares AND the byte count every
// `PushComputeConstants` call passes. The four blocks below used to be sized by a `sizeof` plus a
// hand-written `16`/`48` in a second place; now the `sizeof` of the CPU mirror is compared against the
// generated number, so a field added to the `.block` fails here instead of truncating the upload.
static_assert(sizeof(FGPUDrivenScatterPush) == Detail::KScatterPushBlockBytes,
	"the scatter push block must stay exactly the generated `ScatterPush.block` size (16 B)");
static_assert(offsetof(FGPUDrivenScatterPush, Params) == Detail::KScatterPushOffset_Params,
	"Params: the C++ offsetof must equal the generated push-constant offset (`vec4 uParams`)");

// ── B2b / W4: the GPU skinning POOL PACK range (`GPUDriven.PackSkinnedPool`) ─────────────────────
//
// The CPU mirror of `PackSkinnedPoolPush.block`. Three rows, 48 B: the four `uint` scalars the kernel
// reads (window base / count / flags / reserved), then the range's FROZEN quantization `Min` and
// `Extent` -- the SAME values `FGPUDrivenMeshRangeGpu::Min` / `Extent` carry, pushed rather than bound,
// so one pass can dispatch over many characters without a per-character uniform buffer.
//
// The `Min` / `Extent` rows are `vec4` on the GPU (`w` unused, pushed as 0) instead of `vec3`: a `vec3`
// inside a block is 12 B but aligned to 16, so a two-`vec3` block would be 32 B -- which is NOT what this
// CPU mirror is: the range record it is copied from (`FGPUDrivenMeshRangeGpu::Min` / `Extent`) is a
// `FVec4`, and a `memcpy` of those two rows has to stay a valid std430 block. The padding is therefore
// explicit, exactly like `FGpuSkinSourceVertex`'s, and the generated numbers pin it.
struct FGPUDrivenPackSkinnedPoolPush
{
	/// @brief `x` = the range's pool `VertexBase`, `y` = `VertexCount`, `z` = flags, `w` = reserved.
	///
	/// Flags: bit 0 = "the pool carries a tangent stream, write it"; bit 1 = "the pool carries the
	/// combined visibility stream, write it". A clear bit means the kernel must NOT write that slot (the
	/// pass binds a safe dummy there), which is why the flags are part of the push and not a second kernel.
	std::uint32_t VertexBase  = 0;
	std::uint32_t VertexCount = 0;
	std::uint32_t Flags       = 0;
	std::uint32_t Reserved    = 0;

	/// @brief `xyz` = the range's frozen quantization minimum, `w` = 0.
	FVec4 Min{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `xyz` = the range's frozen quantization extent, `w` = 0.
	FVec4 Extent{ 0.0f, 0.0f, 0.0f, 0.0f };
};

/// @brief `Flags` bit 0 of `FGPUDrivenPackSkinnedPoolPush`: write the pool's tangent stream.
inline constexpr std::uint32_t KPackSkinnedPoolFlagTangent = 1u << 0u;

/// @brief `Flags` bit 1: write the pool's combined 16 B visibility vertex.
inline constexpr std::uint32_t KPackSkinnedPoolFlagVisVertex = 1u << 1u;

/// @brief The six Set 0 storage-buffer slots the pack kernel declares (`bindings 12 .. 17`).
inline constexpr std::uint32_t KPackSkinnedPoolStorageBufferCount = 6u;

static_assert(sizeof(FGPUDrivenPackSkinnedPoolPush) == Detail::KPackSkinnedPoolPushBlockBytes,
	"the pack push block must stay exactly the generated `PackSkinnedPoolPush.block` size (48 B)");
static_assert(Detail::KPackSkinnedPoolPushBlockBytes == 48u
		&& Detail::KPackSkinnedPoolPushBlockBytes <= 128u,
	"48 B is the generated range and it must stay inside Vulkan's guaranteed 128 B push-constant floor");
static_assert(offsetof(FGPUDrivenPackSkinnedPoolPush, VertexBase)
		== Detail::KPackSkinnedPoolPushOffset_Params + 0u
	&& offsetof(FGPUDrivenPackSkinnedPoolPush, VertexCount)
		== Detail::KPackSkinnedPoolPushOffset_Params + 4u
	&& offsetof(FGPUDrivenPackSkinnedPoolPush, Flags)
		== Detail::KPackSkinnedPoolPushOffset_Params + 8u
	&& offsetof(FGPUDrivenPackSkinnedPoolPush, Reserved)
		== Detail::KPackSkinnedPoolPushOffset_Params + 12u,
	"the four scalars ARE the lanes of the generated `uvec4 uParams`: a reordering here would push the "
	"vertex count where the kernel reads the window base");
static_assert(offsetof(FGPUDrivenPackSkinnedPoolPush, Min) == Detail::KPackSkinnedPoolPushOffset_Min
		&& offsetof(FGPUDrivenPackSkinnedPoolPush, Extent)
			== Detail::KPackSkinnedPoolPushOffset_Extent,
	"Min / Extent must sit at the generated 16 / 32: the kernel quantizes with `pc.uMin` / `pc.uExtent`");
static_assert(KPackSkinnedPoolStorageBufferCount <= KMaxStorageBufferBindings,
	"the pack kernel's six SSBOs must fit inside the Set 0 storage-buffer group (`12 .. 19`)");
static_assert(KStorageBufferBindingBase + KPackSkinnedPoolStorageBufferCount <= KStorageImageBindingBase,
	"the pack kernel's SSBOs must END before the storage-image group starts");

static_assert(sizeof(FGPUDrivenClassifyPush) == Detail::KClassifyPushBlockBytes,
	"the classify push block must stay exactly the generated `ClassifyPush.block` size (48 B)");
static_assert(offsetof(FGPUDrivenClassifyPush, Params) == Detail::KClassifyPushOffset_Params
		&& offsetof(FGPUDrivenClassifyPush, CameraPos) == Detail::KClassifyPushOffset_CameraPos
		&& offsetof(FGPUDrivenClassifyPush, Extra) == Detail::KClassifyPushOffset_Extra,
	"Params / CameraPos / Extra: the C++ offsets must equal the generated `vec4 uParams` / `vec4 "
	"uCameraPos` / `vec4 uExtra` offsets (0 / 16 / 32)");

static_assert(sizeof(FGPUDrivenEmitDepthPush) == Detail::KEmitDepthPushBlockBytes,
	"the depth-bridge push block must stay exactly the generated `EmitDepthPush.block` size (16 B)");
static_assert(offsetof(FGPUDrivenEmitDepthPush, Params) == Detail::KEmitDepthPushOffset_Params,
	"Params: the C++ offsetof must equal the generated push-constant offset (`vec4 uParams`)");

// The DECAL range is the only 128 B one: exactly Vulkan's guaranteed push-constant floor, so the
// generated number is also the assertion that the pass still fits a device that offers only 128 B.
static_assert(Detail::KDecalPushBlockBytes == 128u,
	"the decal pass pushes `mat4 InvViewProj` + `mat4 ViewProj` = 128 B, which is Vulkan's guaranteed "
	"push-constant floor: a third field would need a uniform buffer instead");
static_assert(Detail::KDecalPushOffset_InvViewProj == 0u && Detail::KDecalPushOffset_ViewProj == 64u,
	"`InvViewProj` / `ViewProj` must sit at 0 / 64, exactly where both decal stages read them");

// The HZB / depth-bridge ranges are 16 B `uvec4` pushes of raw `uint32_t[4]`s (no CPU mirror struct).
static_assert(Detail::KHzbPushBlockBytes == 16u && Detail::KDepthToColorPushBlockBytes == 16u,
	"both kernels push one `uint32_t[4]`; a 16 B range is what `PushComputeConstants(..., Bytes, "
	"Params)` passes with `const std::uint32_t Params[4]`");

// -- The mega-pool sub-allocator -------------------------------------------------------------

/// @brief A first-fit free-list allocator over one flat element space (the vertex or the index stream).
///
/// Why not an arena: an arena can only grow, so a level unload/reload cycle (which the engine's hot-reload
/// and PIE paths do constantly) would grow the pool forever. A free list with neighbour coalescing returns
/// the pool to its initial fragmentation instead, which is what makes "register, unregister, register"
/// leave the memory footprint flat.
///
/// The list is kept SORTED by offset and never holds two adjacent blocks, so `Allocate` is a linear scan
/// over live holes (a handful in practice: meshes are registered at load, not per frame) and `Free` merges
/// with both neighbours in O(n).
class FMegaPoolAllocator
{
public:
	/// @brief Reserves `Size` elements, honouring `Alignment` (elements, a power of two).
	/// @return `false` when no hole fits (the caller grows the pool and retries).
	[[nodiscard]] bool Allocate(std::size_t Size, std::size_t Alignment, std::size_t& OutOffset) noexcept
	{
		const std::size_t Align = (Alignment == 0) ? 1 : Alignment;
		for (std::size_t Index = 0; Index < FreeBlocks.size(); ++Index)
		{
			const FFreeBlock& Block = FreeBlocks[Index];
			const std::size_t Aligned = ((Block.Offset + Align - 1u) / Align) * Align;
			const std::size_t Padding = Aligned - Block.Offset;
			if (Block.Size < Padding || Block.Size - Padding < Size)
			{
				continue;
			}

			OutOffset = Aligned;
			if (Padding > 0)
			{
				FreeBlocks[Index].Size = Padding; // the alignment sliver stays free ahead of the block
				if (Block.Size - Padding > Size)
				{
					FreeBlocks.insert(FreeBlocks.begin() + static_cast<std::ptrdiff_t>(Index) + 1,
						FFreeBlock{ Aligned + Size, Block.Size - Padding - Size });
				}
			}
			else if (Block.Size > Size)
			{
				FreeBlocks[Index].Offset = Block.Offset + Size;
				FreeBlocks[Index].Size   = Block.Size - Size;
			}
			else
			{
				FreeBlocks.erase(FreeBlocks.begin() + static_cast<std::ptrdiff_t>(Index));
			}
			AllocatedElements += Size;
			return true;
		}
		return false;
	}

	/// @brief Returns a block and merges it with its neighbours (so the pool never fragments permanently).
	void Free(std::size_t Offset, std::size_t Size) noexcept
	{
		if (Size == 0)
		{
			return;
		}
		AllocatedElements = (AllocatedElements > Size) ? (AllocatedElements - Size) : 0;

		std::size_t Index = 0;
		while (Index < FreeBlocks.size() && FreeBlocks[Index].Offset < Offset)
		{
			++Index;
		}
		FreeBlocks.insert(FreeBlocks.begin() + static_cast<std::ptrdiff_t>(Index),
			FFreeBlock{ Offset, Size });

		// Merge forward, then backward: each pass at most once, so the invariant "no two adjacent free
		// blocks" holds after any sequence of Free calls.
		if (Index + 1u < FreeBlocks.size()
			&& FreeBlocks[Index].Offset + FreeBlocks[Index].Size == FreeBlocks[Index + 1u].Offset)
		{
			FreeBlocks[Index].Size += FreeBlocks[Index + 1u].Size;
			FreeBlocks.erase(FreeBlocks.begin() + static_cast<std::ptrdiff_t>(Index) + 1);
		}
		if (Index > 0
			&& FreeBlocks[Index - 1u].Offset + FreeBlocks[Index - 1u].Size == FreeBlocks[Index].Offset)
		{
			FreeBlocks[Index - 1u].Size += FreeBlocks[Index].Size;
			FreeBlocks.erase(FreeBlocks.begin() + static_cast<std::ptrdiff_t>(Index));
		}
	}

	/// @brief Extends the space by `NewCapacity - Capacity` elements, appended as one free tail block.
	void GrowTo(std::size_t NewCapacity) noexcept
	{
		if (NewCapacity <= Capacity)
		{
			return;
		}
		const std::size_t OldCapacity = Capacity;
		Capacity = NewCapacity;
		FreeBlocks.push_back(FFreeBlock{ OldCapacity, NewCapacity - OldCapacity });
	}

	[[nodiscard]] std::size_t GetCapacity() const noexcept { return Capacity; }
	[[nodiscard]] std::size_t GetAllocatedElements() const noexcept { return AllocatedElements; }

	/// @brief Drops every hole and rewinds (a full pool rebuild starts from an empty space).
	void Reset() noexcept
	{
		FreeBlocks.clear();
		Capacity = 0;
		AllocatedElements = 0;
	}

private:
	struct FFreeBlock
	{
		std::size_t Offset = 0;
		std::size_t Size   = 0;
	};

	/// @brief Free holes, sorted by offset, never adjacent.
	std::vector<FFreeBlock> FreeBlocks;
	std::size_t             Capacity          = 0;
	std::size_t             AllocatedElements = 0;
};

/// @brief The std140 PHYSICAL environment block (`FGPUDrivenEnvironmentBlock`, defined below).
///
/// Forward declared here because `FGPUDrivenViewState` builds one from its own fields, and the record itself
/// has to be declared AFTER the shadow block it shares the descriptor set with. The definition follows the
/// view state; `MakeEnvironmentBlock` is therefore declared here and defined once the record is complete.
struct FGPUDrivenEnvironmentBlock;

/// @brief One published view: its camera state plus the targets it draws into (owned strings).
struct FGPUDrivenViewState
{
	FMat4  ViewProj;
	FVec4  Planes[KGPUDrivenFrustumPlaneCount]{};
	FVec3  LightDir{ 0.35f, 0.86f, 0.36f };
	FVec3  CameraPos{};
	std::string ColorTargetName;
	std::string DepthTargetName;
	bool        bActive = false;

	/// @brief `true` when this view is a PURE POSITION depth pass (`FGPUDrivenViewDesc::bDepthOnly`).
	///
	/// Such a view owns no colour attachment and derives its pipeline from
	/// `EVertexFactoryPassType::PositionOnly` (one 8 B/vertex stream, no fragment stage).
	bool        bDepthOnly = false;

	/// @brief `true` when Phase 1 clears its targets (`FGPUDrivenViewDesc::bClearTargets`).
	///
	/// A game pipeline that cleared the pair in its own `Setup` stage publishes `false`, so the deep
	/// blue-grey backplate survives the geometry pass instead of being replaced by opaque black.
	bool        bClearTargets = true;

	/// @brief `true` when this view renders through the two-pass Visibility-Buffer pipeline (P3.5a).
	bool        bUseVisibilityBuffer = false;

	// -- APPENDED (see `FGPUDrivenViewDesc`): the shading / depth / shadow contract of this view ----

	/// @brief Physical linear HDR output instead of the legacy `pow(1/2.2)` encoding.
	bool        bLinearOutput = false;

	/// @brief Standard `[0, 1]` depth compare (`LessOrEqual`) instead of the engine's Reverse-Z.
	bool        bStandardDepthCompare = false;

	/// @brief Bake the CSM constant / slope depth bias into the depth-only pipeline.
	bool        bDepthBias = false;

	/// @brief The OPTIONAL cascade shadow atlas this view samples (invalid = unshadowed).
	FRHITextureHandle ShadowAtlas{};

	/// @brief The persistent-target NAME `ShadowAtlas` points at (empty = a raw, graph-external atlas).
	///
	/// When it is published, the draw pass imports the atlas through `IRDGBuilder::ImportRenderTarget`
	/// and declares a `ShaderRead` on it, which is what makes the RDG record the
	/// `DepthStencilAttachment -> ShaderRead` barrier and the read-after-write edge from the cascade
	/// passes. An empty name keeps the pre-existing raw-handle behaviour verbatim.
	std::string ShadowAtlasTargetName;

	/// @brief World -> light-clip matrix per cascade.
	FMat4       ShadowViewProj[KGPUDrivenCsmCascades]{};

	/// @brief `x` = the cascade's far view distance; `yzw` reserved.
	FVec4       ShadowSplits[KGPUDrivenCsmCascades]{};

	/// @brief How many cascades are live (`0` = the view is unshadowed).
	std::uint32_t ShadowCascadeCount = 0u;

	/// @brief `0..1` multiplier on the shadow term.
	float       ShadowStrength = 1.0f;

	/// @brief How much a fully shadowed texel is lifted (so it reads as shadow, not as black).
	float       ShadowAmbient = 0.0f;

	/// @brief Top-left of the sub-viewport inside the target (see `FGPUDrivenViewDesc`).
	std::uint32_t ViewportX = 0u;
	std::uint32_t ViewportY = 0u;

	/// @brief Extent of the sub-viewport (`0` = the whole target).
	std::uint32_t ViewportWidth = 0u;
	std::uint32_t ViewportHeight = 0u;

	/// @brief `true` when this view really samples a cascade atlas (a count AND a live handle).
	[[nodiscard]] bool HasShadowAtlas() const noexcept
	{
		return ShadowCascadeCount > 0u && ShadowAtlas.IsValid();
	}

	// -- W3-4: the per-view LOD / precision contract (APPENDED; the defaults are the old behaviour) --

	/// @brief Per-view multiplier on the Cluster-LOD error budget (`FGPUDrivenViewDesc::LodScale`).
	float LodScale = 1.0f;

	/// @brief Per-view multiplier on the HW/SW raster split's edge-length threshold (`LodScaleHW`).
	float LodScaleHW = 1.0f;

	/// @brief `true` when `ViewProj` is an ORTHOGRAPHIC projection (a CSM caster, a top-down capture).
	bool bOrthographic = false;

	/// @brief The view's NEAR distance in metres (`0` = unknown, which keeps the conservative path).
	float NearPlane = 0.0f;

	/// @brief The OPTIONAL Thin Normal/Roughness target this view's resolve writes (`FGPUDrivenViewDesc`).
	///
	/// An INVALID handle means "single RT": the resolve then writes `ColorTargetName` only, which is
	/// byte-identical to the pre-Wave-3 behaviour.
	FRHITextureHandle ThinNormalRoughnessTarget{};

	/// @brief The declared format of that target (`FGPUDrivenViewDesc::ThinNormalRoughnessFormat`).
	///
	/// The auxiliary pipeline is compiled against THIS format, so the caller's declaration is what keeps the
	/// pipeline and the attachment from disagreeing (there is no "format of a handle" query in `IRHI`).
	ERHIFormat ThinNormalRoughnessFormat = ERHIFormat::R16G16B16A16_SFloat;

	// ── Stage 3 / 3A HDR: the PHYSICAL scene environment (mirrors `FGPUDrivenViewDesc`, APPENDED) ─────
	//
	// Read ONLY by the `bLinearOutput` fragment branch. Copied through both `SetView` and `SetViews` for the
	// same reason every other appended field is: a mode that only one entry point honours is a switch that
	// silently does nothing on the path a game actually uses.

	FVec3 SunColor{ 1.0f, 0.96f, 0.88f };
	float SunIntensity = 3.14f;
	FVec3 SkyColor{ 0.55f, 0.72f, 0.95f };
	float SkyIntensity = 0.55f;
	FVec3 GroundBounceColor{ 0.22f, 0.20f, 0.18f };
	FVec3 FogColor{ 0.50f, 0.54f, 0.56f };
	float FogDensity = 0.0f;
	float FogHeightFalloff = 0.2f;
	float FogStartDistance = 20.0f;
	float FogBaseHeight = 0.0f;
	bool  bEnableClusteredLights = false;

	/// @brief `true` when this view needs the physical environment block at all (the 3A branch is live).
	[[nodiscard]] bool HasEnvironment() const noexcept
	{
		return bLinearOutput;
	}

	/// @brief Fills the GPU block this view uploads (one `memcpy`, no per-field branching at the call site).
	///
	/// Declared here and DEFINED after `FGPUDrivenEnvironmentBlock`, which is declared later in this header.
	/// @param LocalLightCount Live lights in this frame's table (`Misc.y`).
	/// @param GridNear       The clustered grid's near metres (`Misc.z`; `<= 0` publishes "no grid", which is
	///                       what makes the fragment stage take its bounded flat-table loop).
	/// @param GridFar        The clustered grid's far metres (`Misc.w`).
	/// @param DebugView      The shader debug view to publish in `GroundBounce.w` (`0` == the PBR frame).
	[[nodiscard]] FGPUDrivenEnvironmentBlock MakeEnvironmentBlock(std::uint32_t LocalLightCount,
		float GridNear = 0.0f, float GridFar = 0.0f,
		EGPUDrivenDebugViewType DebugView = EGPUDrivenDebugViewType::None) const noexcept;
};

/// @brief The per-view draw-pass options that are NOT part of the push constant / cull block.
///
/// `Viewport` is the SUB-RECTANGLE the rasteriser is scissored to (`Width == 0` == the whole target), and
/// `bStandardDepthCompare` selects the depth clear (`1.0` for a standard `[0, 1]` CSM cascade, `0.0` for
/// the engine's Reverse-Z). Both are recorded state, never a runtime uniform.
struct FGPUDrivenPassOptions
{
	std::uint32_t ViewportX = 0u;
	std::uint32_t ViewportY = 0u;
	std::uint32_t ViewportWidth = 0u;
	std::uint32_t ViewportHeight = 0u;
	bool          bStandardDepthCompare = false;

	[[nodiscard]] bool HasSubViewport() const noexcept
	{
		return ViewportWidth > 0u && ViewportHeight > 0u;
	}
};

/// @brief The std140 block the CSM shadow-sampling fragment variant reads at `set 0, binding 0`.
///
/// 336 B (`4 * mat4 + 4 * vec4 + vec4`), uploaded once per view per frame into a `CpuToGpu` ring slot.
/// The 2x2 tile grid is implicit in the SHADER (tile = `(c % 2, c / 2)`), matching
/// `AtmosphereShadowAtlasUv`, so the CPU never has to publish a per-cascade uv transform.
struct FGPUDrivenShadowBlock
{
	FMat4 ViewProj[KGPUDrivenCsmCascades]{};
	FVec4 Splits[KGPUDrivenCsmCascades]{};
	/// @brief `x` = cascade count, `y` = atlas resolution (px), `z` = strength, `w` = ambient lift.
	FVec4 Params{};
};

/// @brief The block's byte size, GENERATED from `Shaders/Blocks/Shadow.block`.
///
/// `Detail::KShadowBlockBytes` is the end of the last field rounded up to the block's largest std140
/// alignment, produced by the SAME pass that writes the `layout(offset = N)` of the GLSL declaration the
/// opaque AND the decal fragment stages splice -- one description of the 336 B ABI instead of two
/// hand-written ones.
inline constexpr std::uint32_t KShadowBlockBytes = Detail::KShadowBlockBytes;

static_assert(sizeof(FGPUDrivenShadowBlock) == KShadowBlockBytes,
	"FGPUDrivenShadowBlock must stay exactly the generated std140 block (`mat4 x4 + vec4 x4 + vec4`)");
static_assert(offsetof(FGPUDrivenShadowBlock, ViewProj) == Detail::KShadowOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset (`mat4 uShadowViewProj[4]`)");
static_assert(offsetof(FGPUDrivenShadowBlock, Splits) == Detail::KShadowOffset_Splits,
	"Splits: the C++ offsetof must equal the generated std140 offset (`vec4 uShadowSplits[4]`)");
static_assert(offsetof(FGPUDrivenShadowBlock, Params) == Detail::KShadowOffset_Params,
	"Params: the C++ offsetof must equal the generated std140 offset (`vec4 uShadowParams`)");
static_assert(sizeof(FGPUDrivenShadowBlock::ViewProj) == Detail::KShadowSpan_ViewProj,
	"ViewProj: the C++ array's byte span must equal `mat4 ViewProj[4]` of the .block");
static_assert(sizeof(FGPUDrivenShadowBlock::Splits) == Detail::KShadowSpan_Splits,
	"Splits: the C++ array's byte span must equal `vec4 Splits[4]` of the .block");
static_assert(std::is_trivially_copyable_v<FGPUDrivenShadowBlock>,
	"the shadow block is one memcpy into a persistently mapped ring slot");

/// @brief One reflection probe exactly as the environment block carries it (64 B, `std140`).
///
/// Four `vec4` rows so the GLSL `struct` is a field-for-field mirror and the CPU pack is one assignment per
/// row. The `w` channels are the probe's SCALARS, which is what keeps the record at four rows:
///   row 0 `xyz` = world position, `w` = `1 / influenceRadius` (`0` == unbounded);
///   row 1 `rgb` = the upper-hemisphere radiance, `w` = `brightness`;
///   row 2 `rgb` = the horizon radiance, `w` = capture type (`0` sphere / `1` box);
///   row 3 `rgb` = the lower-hemisphere radiance, `w` = the box transition distance in metres.
struct FGPUDrivenReflectionProbeGpu
{
	FVec4 PositionRadius{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 RadianceUp{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec4 RadianceHorizon{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 RadianceDown{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FGPUDrivenReflectionProbeGpu) == 64u,
	"one probe is four std140 vec4 rows (the GLSL struct mirrors it field for field)");

/// @brief One `VoxelSDF` clipmap level as the environment block carries it (48 B, `std140`).
///
/// The GLSL side needs exactly four numbers per cascade plus its resolution, and the `WrapAnchor` (never the
/// per-frame centre -- see `FGPUDrivenVoxelSdfCascade`).
struct FGPUDrivenVoxelSdfCascadeGpu
{
	/// @brief `xyz` = the ring's current centre, `w` = the voxel size (metres).
	FVec4 OriginVoxelSize{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `xyz` = the WRAP ANCHOR of the last whole-ring capture, `w` = the ring's world half extent.
	FVec4 AnchorRadius{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief `x` = the R8 decode range, `y` = texels per axis, `z` = 1 when sampleable, `w` reserved.
	FVec4 Params{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FGPUDrivenVoxelSdfCascadeGpu) == 48u,
	"one cascade is three std140 vec4 rows (the GLSL struct mirrors it field for field)");

/// @brief The std140 block the PHYSICAL (`bLinearOutput`) fragment variant reads for its environment.
///
/// The FIELDS are this record; the LAYOUT is `Shaders/Blocks/Environment.block`, which the build turns
/// into `GeneratedUboLayout/Environment.generated.h` (offsets + the GLSL declaration, from ONE std140
/// pass). Six frozen `vec4` rows (96 B) followed by the W3-R3 probe / DFAO auxiliaries,
/// `KEnvBlockBytes` in total, uploaded once per view per frame into a `CpuToGpu` ring slot.
///
/// The binding index is NOT fixed: it is `1` when the view also samples the cascade atlas (which owns
/// `binding = 0`) and `0` otherwise, and the shader derives the very same number from its own
/// `GD_CSM_SHADOW` define -- so the CPU and the GLSL cannot disagree about which slot the block lives in.
///
/// The member order here and the field order in the `.block` are the SAME statement written twice, which
/// is exactly why every offset is `static_assert`ed against `offsetof` right below: the record can be
/// edited, but it cannot drift from the GPU layout without failing the build.
///
/// Why one block instead of six loose scalars in the push constants: a 128-byte push-constant budget is
/// already 96 B full (`uViewProj` + `uLightDir` + `uCameraPos`), so the environment has to live in a uniform
/// buffer. It is created LAZILY, on the first frame a view publishes `bLinearOutput == true`, so a process
/// that never asks for the 3A pipeline allocates zero bytes for it.
struct FGPUDrivenEnvironmentBlock
{
	/// @brief `rgb` = linear sun colour, `w` = intensity multiplier.
	FVec4 SunColorIntensity{ 1.0f, 0.96f, 0.88f, 3.14f };

	/// @brief `rgb` = linear sky radiance, `w` = intensity multiplier.
	FVec4 SkyColorIntensity{ 0.55f, 0.72f, 0.95f, 0.55f };

	/// @brief `rgb` = linear ground-bounce radiance, `w` = the shader debug view ordinal
	///        (`EGPUDrivenDebugViewType`; `0` == the PBR frame, so this lane is the view's whole transport).
	FVec4 GroundBounce{ 0.22f, 0.20f, 0.18f, 0.0f };

	/// @brief `rgb` = fog inscattering colour, `w` = sea-level density (1/m; `0` disables the fog).
	FVec4 FogColorDensity{ 0.50f, 0.54f, 0.56f, 0.0f };

	/// @brief `x` = height falloff (1/m), `y` = start distance (m), `z` = base height (m), `w` = reserved.
	FVec4 FogParams{ 0.2f, 20.0f, 0.0f, 0.0f };

	/// @brief `x` = 1 when the local-light loop is armed, `y` = the live light count.
	///
	/// `z` / `w` are the CLUSTERED GRID's near / far metres (`FClusteredLightGridRange`), published by the
	/// module together with the grid buffer. They are here, in two otherwise-reserved floats, because the
	/// froxel lookup needs the exact range the cull kernel binned with and a 128 B push-constant budget is
	/// already 96 B full. `z == 0` means "no grid this frame", which is the shading fallback trigger.
	FVec4 Misc{ 0.0f, 0.0f, 0.0f, 0.0f };

	// ── W3-R3: the probe IBL + VoxelSDF DFAO auxiliaries (APPENDED after the six frozen rows) ──────────
	//
	// WHY THEY RIDE THIS BLOCK INSTEAD OF THEIR OWN BINDINGS. A Set 0 descriptor set is exactly four uniform
	// slots, eight sampled textures and eight storage buffers, and the 3A draw variant already spends them
	// all (cascade block / environment / GI / VSM; the cascade atlas + two GI atlases + the VSM pool + the
	// screen-probe gather; instances / ranges / materials / lights / froxel grid / two GI SSBOs / the VSM
	// page table). A new binding would therefore have to steal a slot from a mechanism that needs it. The
	// environment block is already uploaded once per view per frame into a `CpuToGpu` ring slot and every
	// consumer reads it through the SAME declared layout, so growing it is the one change that costs no
	// descriptor and no pipeline-layout branch.
	//
	// The probes and the cascade metadata are STATIC-ish (a level's captures and their baked radiance), and
	// the block is a few kilobytes, so the per-frame `memcpy` is a rounding error next to the fog / shadow
	// traffic this pass already uploads. The DFAO CLIPMAP TEXTURES cannot ride a uniform block (they are 3D
	// sampled images), so those are the one thing that does need sampled slots; the module binds as many
	// cascades as the variant has room for and reports the number it managed (see
	// `FGpuDrivenDrawLayout::VoxelSdfFirstRelativeSlot` / `...CascadeCount`).

	/// @brief `x` = the published probe count, `y` = the probe blend's Fresnel floor, `zw` reserved.
	FVec4 ProbeMisc{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief The probes, `std140` (four `vec4` rows each, 64 B): position+1/radius, up+brightness,
	///        horizon+capture type, down+box transition distance.
	FGPUDrivenReflectionProbeGpu Probes[KGPUDrivenMaxReflectionProbes]{};

	/// @brief `x` = 1 when the DFAO channel is armed, `y` = the sampleable cascade count,
	///        `z` = the largest occlusion distance (metres), `w` = `OcclusionStrength`.
	FVec4 SdfParams{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `x` = cones, `y` = steps per cone, `z` = a frame-stable dither seed,
	///        `w` = the sky-visibility floor (`MinSkyVisibility`, UE's `MinOcclusion`).
	FVec4 SdfTuning{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief The cascade metadata, best first (see `FGPUDrivenVoxelSdfCascade`).
	FGPUDrivenVoxelSdfCascadeGpu SdfCascades[KGPUDrivenVoxelSdfCascadeCount]{};
};

/// @brief The block's byte size, GENERATED from `Shaders/Blocks/Environment.block`.
///
/// `KEnvBlockBytes` is the end of the last field rounded up to the block's largest std140 alignment, and
/// it is produced by the SAME pass that writes the `layout(offset = N)` of the GLSL block
/// (`cmake/MahoUboLayout.cmake` emits both halves from one arithmetic). There is no hand-computed byte
/// count left in this file: adding or growing a field moves this constant, the GLSL and the offsets below
/// together.
inline constexpr std::uint32_t KEnvironmentBlockBytes = Detail::KEnvBlockBytes;

static_assert(sizeof(FGPUDrivenEnvironmentBlock) == KEnvironmentBlockBytes,
	"FGPUDrivenEnvironmentBlock must be EXACTLY the generated std140 block: the .block file is the "
	"single source of truth for its field list, order and byte size");

// ── THE CPU <-> GLSL LAYOUT GUARD ────────────────────────────────────────────────────────────────
//
// These asserts are the whole point of the generator: `offsetof` is the CPU compiler's answer,
// `Detail::KEnvOffset_<Field>` is the GPU's (from the same pass that emitted the GLSL `layout(offset =
// N)`), and a field that moves in ONE of the two places fails HERE -- at compile time, in every
// translation unit that includes this header. Before this, the only guard was `sizeof` against a
// hand-written byte count, which cannot see a swap of two same-sized fields, and a +16 B growth once ran
// a fixed-size staging area over its end at run time with no validation error to point at it.
//
// The two `sizeof(<array member>)` asserts additionally pin the FLATTENED declarations in the `.block`
// (`vec4 Probes[192]` == 48 probe records of 4 `vec4` rows, `vec4 SdfCascades[12]` == 4 cascades of 3):
// if `KGPUDrivenMaxReflectionProbes` / `KGPUDrivenVoxelSdfCascadeCount` ever change, the `.block` must
// change with them and ONE of these fails until it does.
static_assert(offsetof(FGPUDrivenEnvironmentBlock, SunColorIntensity) == Detail::KEnvOffset_SunColorIntensity,
	"SunColorIntensity: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, SkyColorIntensity) == Detail::KEnvOffset_SkyColorIntensity,
	"SkyColorIntensity: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, GroundBounce) == Detail::KEnvOffset_GroundBounce,
	"GroundBounce: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, FogColorDensity) == Detail::KEnvOffset_FogColorDensity,
	"FogColorDensity: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, FogParams) == Detail::KEnvOffset_FogParams,
	"FogParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, Misc) == Detail::KEnvOffset_Misc,
	"Misc: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, ProbeMisc) == Detail::KEnvOffset_ProbeMisc,
	"ProbeMisc: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, Probes) == Detail::KEnvOffset_Probes,
	"Probes: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, SdfParams) == Detail::KEnvOffset_SdfParams,
	"SdfParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, SdfTuning) == Detail::KEnvOffset_SdfTuning,
	"SdfTuning: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FGPUDrivenEnvironmentBlock, SdfCascades) == Detail::KEnvOffset_SdfCascades,
	"SdfCascades: the C++ offsetof must equal the generated std140 offset");
static_assert(sizeof(FGPUDrivenEnvironmentBlock::Probes) == Detail::KEnvSpan_Probes,
	"Probes: the C++ array's byte span must equal `vec4 Probes[192]` of the .block");
static_assert(sizeof(FGPUDrivenEnvironmentBlock::SdfCascades) == Detail::KEnvSpan_SdfCascades,
	"SdfCascades: the C++ array's byte span must equal `vec4 SdfCascades[12]` of the .block");

static_assert(std::is_trivially_copyable_v<FGPUDrivenEnvironmentBlock>,
	"the environment block is one memcpy into a persistently mapped ring slot");

// -- W0.2 / M10-G1: the SurfaceCache + L2 sky SH block (a FLAT word table, not a C++ record) ----------
//
// This block deliberately has no C++ mirror struct: the CPU writes a flat `std::array<FVec4, N>` straight
// into the mapped uniform buffer, one `vec4` per field, so what has to be pinned is the WORD INDEX each
// field lands on rather than a `sizeof`. `Shaders/Blocks/SurfaceCacheGi.block` is the single source of
// truth for the field list and order; the constants below are that file's generated offsets divided by
// the `vec4` stride, and they are what the writer in `GPUDrivenModule.cpp` indexes with.
//
// Why a word index and not a byte offset: a `vec4` table is the only thing the CPU can fill without a
// second layout description, and an offset that is not a multiple of 16 is a REFUSED build here, not a
// silently misaligned upload there (the `% 16u` assert below is what makes the division exact).
inline constexpr std::uint32_t KSurfaceCacheGiWords = Detail::KSurfaceCacheGiBlockBytes / 16u;
static_assert(Detail::KSurfaceCacheGiBlockBytes % 16u == 0u,
	"every field of the GI block is a vec4: a byte size that is not a multiple of 16 would make the word "
	"index below a truncated division");

inline constexpr std::uint32_t KSurfaceCacheGiWordSkySh     = Detail::KSurfaceCacheGiOffset_SkySh / 16u;
inline constexpr std::uint32_t KSurfaceCacheGiWordGiParams  = Detail::KSurfaceCacheGiOffset_GiParams / 16u;
inline constexpr std::uint32_t KSurfaceCacheGiWordGiParams2 = Detail::KSurfaceCacheGiOffset_GiParams2 / 16u;
inline constexpr std::uint32_t KSurfaceCacheGiWordGiParams3 = Detail::KSurfaceCacheGiOffset_GiParams3 / 16u;

static_assert(KSurfaceCacheGiWordSkySh == 0u,
	"`uSkySh[9]` is the FIRST field of the GI block, so the CPU's SH words start at word 0");
static_assert(KSurfaceCacheGiWordGiParams == Detail::KSurfaceCacheGiSpan_SkySh / 16u,
	"`uGiParams` follows the nine SH words: its word index must equal the SH span in vec4s");
static_assert(KSurfaceCacheGiWordGiParams2 == KSurfaceCacheGiWordGiParams + 1u
		&& KSurfaceCacheGiWordGiParams3 == KSurfaceCacheGiWordGiParams2 + 1u,
	"`uGiParams` / `uGiParams2` / `uGiParams3` are three CONSECUTIVE vec4 words");
static_assert(KSurfaceCacheGiWordGiParams3 + 1u == KSurfaceCacheGiWords,
	"`uGiParams3` is the LAST word of the GI block: the CPU writer's `std::array<FVec4, N>` is sized by "
	"`KSurfaceCacheGiWords`, so a field appended to the .block must not land past it");

// The SIX Set 0 slot helpers that used to live here (`GPUDrivenEnvironmentBinding`,
// `GPUDrivenGiUniformSlot`, `GPUDrivenVsmUniformSlot`, `GPUDrivenVsmPoolSlot`,
// `GPUDrivenIndirectTextureSlot`, `GPUDrivenVoxelSdfTextureSlot` + `...CascadeCapacity`) are now the
// ONE `ComputeGpuDrivenDrawLayout` in `GPUDriven/DrawShaderVariants.h`, and its ONLY caller is
// `ResolveGpuDrivenDrawVariant`. They are not aliases, not a fast path and not exported: a second
// spelling of a slot formula is exactly the defect M2-A removes, so the layout, the `#define`, the
// descriptor count and the bind call read the SAME resolution field.

/// @brief Fills one view's environment block (the out-of-line definition of the member declared above).
///
/// Out of line on purpose: `FGPUDrivenEnvironmentBlock` is declared after the view state (it shares the
/// descriptor set with the cascade block, which is declared there), so the definition can only live here --
/// once the record is complete -- and the caller still gets one plain value back.
[[nodiscard]] inline FGPUDrivenEnvironmentBlock FGPUDrivenViewState::MakeEnvironmentBlock(
	std::uint32_t LocalLightCount, float GridNear, float GridFar,
	EGPUDrivenDebugViewType DebugView) const noexcept
{
	FGPUDrivenEnvironmentBlock Block{};
	Block.SunColorIntensity = FVec4{ SunColor, SunIntensity };
	Block.SkyColorIntensity = FVec4{ SkyColor, SkyIntensity };
	// `w` is the block's one RESERVED lane and is the SHADER DEBUG VIEW's channel
	// (`EGPUDrivenDebugViewType`): the fragment stage reads it before it writes `oColor` and substitutes
	// the selected channel for the shaded radiance. `0` (`None`) keeps the lane at its historical value
	// and the fragment stage's debug branch untaken, so nothing that predates the view changes.
	Block.GroundBounce = FVec4{ GroundBounceColor,
		static_cast<float>(static_cast<std::uint32_t>(DebugView)) };
	Block.FogColorDensity   = FVec4{ FogColor, FogDensity };
	Block.FogParams         = FVec4{ FogHeightFalloff, FogStartDistance, FogBaseHeight, 0.0f };
	// `z` / `w` are the grid range the froxel lookup needs. A non-positive near is "no grid this frame": the
	// fragment stage then shades from the flat table exactly as it did before W0.1.
	const float SafeNear = (GridNear > 0.0f && GridFar > GridNear) ? GridNear : 0.0f;
	const float SafeFar  = (SafeNear > 0.0f) ? GridFar : 0.0f;
	Block.Misc              = FVec4{ bEnableClusteredLights ? 1.0f : 0.0f,
		static_cast<float>(LocalLightCount), SafeNear, SafeFar };
	return Block;
}

// -- The built-in vertex factory (`IVertexFactory`) ------------------------------------------

/// @brief The pool's built-in vertex-binding policy: `Default` = every live stream, `PositionOnly` = one.
///
/// This is the object that replaces the hand-written `Bindings[3] / Attributes[3]` arrays and the
/// hand-written `BindVertexBuffer(0..2) + BindIndexBuffer` calls: the pipeline's vertex-input state is
/// DERIVED (`BuildInputLayout`) and the draw state is BOUND (`BindStreams`) from the SAME `FMeshGeometry`,
/// so the two can never disagree.
///
/// Contract details:
///   - `PositionOnly` produces exactly ONE binding (stream 0, the position stream, 8 B stride) and ONE
///     attribute (`location = 0`, the stream's own `UNorm16x4` format) -- a depth prepass reads one stream;
///   - `Default` produces `Position (loc 0)`, `Normal (loc 1)`, `UV0 (loc 2)` and, when the geometry really
///     carries them, `Tangent (loc 3)` / `Color (loc 5)` -- the canonical locations of
///     `GetVertexAttributeLocation`, so a shader that declares them agrees with every other factory;
///   - the binding slot of an attribute is its COMPACT index in that list (0, 1, 2, ...), never the
///     attribute type ordinal, which is what lets `BindStreams` bind the exact slots the PSO declared.
class FGPUDrivenVertexFactory final : public Maho::IVertexFactory
{
public:
	[[nodiscard]] const void* GetTypeId() const noexcept override;
	[[nodiscard]] std::string_view GetName() const noexcept override;
	[[nodiscard]] bool SupportsGeometry(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const noexcept override;
	[[nodiscard]] bool BuildInputLayout(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType, FVertexInputLayout& OutLayout) const override;
	bool BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const override;

	/// @brief The attribute list a pass type derives from `Geometry`, in binding-slot order.
	///
	/// Both `BuildInputLayout` and `BindStreams` walk exactly this list, which is what guarantees the
	/// pipeline's slot N and the draw's slot N name the same stream.
	/// @return How many attributes were appended (0 when a required one is missing).
	[[nodiscard]] static std::size_t CollectAttributes(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType, std::span<EVertexAttributeType> OutAttributes) noexcept;
};

// -- The module -------------------------------------------------------------------------------

/// @brief One material on the GPU (std430, 112 B).
///
/// The albedo slot is a `std::uint32_t` member, not a component of a `float` vec4: `KInvalidBindlessIndex`
/// is `0xFFFFFFFFu`, which does NOT survive a round trip through a 32-bit float (it rounds to 2^32 and the
/// shader's `uint(...)` conversion then reads `0` -- the first live texture of the table).
struct FGPUDrivenMaterialGpu
{
	/// @brief Linear RGBA base colour.
	FVec4 BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief `rgb` = linear emission, `a` = intensity.
	FVec4 Emissive{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief Roughness / metalness (carried for the shading model).
	float Roughness = 0.5f;
	float Metalness = 0.0f;

	/// @brief The bindless Set 1 slot of this material's albedo, or `KInvalidBindlessIndex` (exact uint32).
	std::uint32_t AlbedoSlot = KInvalidBindlessIndex;

	/// @brief `EMaterialFlag*` bits (`bit 0` = normal map, `bit 1` = ORM map, `bit 2` = emissive map,
	///        `bit 3` = albedo is a hardware sRGB image, `bit 4` = emissive is a hardware sRGB image,
	///        `bit 5` = two-sided).
	///
	/// The shader tests the bits AND the slots: a bit set with an invalid slot is treated as "no map", so a
	/// device without descriptor indexing degrades to the geometric normal + the scalar roughness instead of
	/// sampling whatever slot 0 happens to hold. The three high bits carry NO slot at all -- they are pure
	/// shading POLICY (an sRGB transfer function the hardware already applied, and a normal flip for a
	/// back-facing fragment), which is exactly why they live in this word instead of in a new field.
	std::uint32_t Flags = 0;

	/// @brief The bindless Set 1 slot of this material's tangent-space NORMAL map (3A PBR).
	std::uint32_t NormalSlot = KInvalidBindlessIndex;

	/// @brief The bindless Set 1 slot of this material's ORM map (`R` AO, `G` roughness, `B` metalness).
	std::uint32_t OrmSlot = KInvalidBindlessIndex;

	/// @brief `EGPUDrivenShadingModelType` ordinal (`0` = `DefaultLit`). Took the old `Reserved.xy` tail.
	std::uint32_t ShadingModel = 0;

	/// @brief `EGPUDrivenBlendModeType` ordinal (`0` = `Opaque`, `1` = `Masked`, `2` = `Translucent`,
	///        `3` = `Additive`, `4` = `PremultipliedAlpha`).
	std::uint32_t BlendMode = 0;

	/// @brief `rgb` = the stylised `ShadowTint`, `w` = `DirectLightScale` (APPENDED, byte 64).
	FVec4 ShadowTintAndDirect{ 0.32f, 0.36f, 0.46f, 1.0f };

	/// @brief `xy` = `UvTiling`, `z` = `ShadowDirectLightScale`, `w` = `AlphaCutoff` (APPENDED, byte 80).
	FVec4 SurfaceExtra{ 1.0f, 1.0f, 0.35f, 0.333f };

	/// @brief `x` = the emissive bindless slot, `yzw` reserved `0` (APPENDED, byte 96).
	FGPUDrivenMaterialExtra EmissiveExtra{};

	/// @brief `x` = the toon RAMP LUT bindless slot, `y` = the packed slot bindings, `zw` reserved
	///        `0` (APPENDED, byte 112).
	FGPUDrivenMaterialAuxExtra AuxExtra{};
};

/// @brief Bytes of ONE `FGPUDrivenMaterialGpu` -- `sizeof`, with the frozen 128 B pinned below.
///
/// The same number is the GLSL `struct Material` record size, and `ResolveView.block` carries it too: the
/// `Detail::KResolveStructBytes_Materials * KVisResolveMaterialCapacity` assert above proves the resolve
/// block's inline table uses it, so this constant is now only the CPU record's own size.
inline constexpr std::uint32_t KMaterialRecordBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenMaterialGpu));
static_assert(KMaterialRecordBytes == 128u,
	"FGPUDrivenMaterialGpu must stay exactly 128 B (vec4 x5 + 2 floats + 6 uints + vec2 + uvec4 x2): the "
	"three trailing rows are the APPENDED 3A-2 shading-model surface, the 3A-3 emissive-map slot and the "
	"Wave-2 aux tail (toon ramp LUT + the packed generic-slot bindings)");
static_assert(offsetof(FGPUDrivenMaterialGpu, AlbedoSlot) == 40,
	"the albedo slot sits at byte 40 in the GLSL `struct Material` too: a shifted offset reads Flags as a slot");
static_assert(offsetof(FGPUDrivenMaterialGpu, NormalSlot) == 48
		&& offsetof(FGPUDrivenMaterialGpu, OrmSlot) == 52,
	"the normal / ORM bindless slots sit at bytes 48 / 52: exactly where the GLSL struct declares them, and "
	"exactly where `FGPUDrivenVisMaterial` puts them");
static_assert(offsetof(FGPUDrivenMaterialGpu, ShadingModel) == 56
		&& offsetof(FGPUDrivenMaterialGpu, BlendMode) == 60,
	"the shading-model / blend-mode words took the old trailing `vec2 Reserved` at bytes 56 / 60, so every "
	"pre-3A-2 offset -- `AlbedoSlot` at 40 in particular -- is unchanged");
static_assert(offsetof(FGPUDrivenMaterialGpu, ShadowTintAndDirect) == 64
		&& offsetof(FGPUDrivenMaterialGpu, SurfaceExtra) == 80,
	"the two APPENDED vec4s must sit at bytes 64 / 80: both std430 (this SSBO) and std140 (the resolve "
	"block) require a vec4 on a 16 B boundary");
static_assert(offsetof(FGPUDrivenMaterialGpu, EmissiveExtra) == 96,
	"the APPENDED emissive `uvec4` must sit at byte 96: the first byte after the 3A-2 record, in this SSBO "
	"record, in `FGPUDrivenVisMaterial` and in both GLSL `struct Material` definitions (the forward stage's "
	"and `Shaders/Blocks/ResolveView.block`'s)");
static_assert(sizeof(FGPUDrivenMaterialGpu) == sizeof(FGPUDrivenVisMaterial),
	"the forward SSBO record and the resolve's inline record are the SAME bytes: one shader reads both");
static_assert(offsetof(FGPUDrivenMaterialGpu, AuxExtra) == 112,
	"the APPENDED aux `uvec4` must sit at byte 112: the first byte after the 3A-3 emissive row, in this "
	"SSBO record, in `FGPUDrivenVisMaterial` and in both GLSL `struct Material` definitions (the forward "
	"stage's and `Shaders/Blocks/ResolveView.block`'s)");

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 0: the material owns a bindless NORMAL map.
inline constexpr std::uint32_t KMaterialFlagNormalMap = 1u;

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 1: the material owns a bindless ORM map.
inline constexpr std::uint32_t KMaterialFlagOrmMap = 2u;

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 2: the material owns a bindless EMISSIVE map (3A-3 / F3).
///
/// Defined HERE, beside bits 0 / 1, because this is the ONE header that declares the record the bits belong
/// to and the ONE place `RegisterMaterial` sets them; a second copy in the public descriptor header would be
/// a number that could drift away from the shader it is supposed to select.
inline constexpr std::uint32_t KMaterialFlagEmissiveMap = 4u;

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 3: the ALBEDO texture is a HARDWARE `R8G8B8A8_SRGB` image.
///
/// This bit exists to delete a DOUBLE GAMMA, which is the single most visible "the imported level looks
/// washed out / too dark" defect a texture chain can produce:
///
///   * a texture uploaded as `R8G8B8A8_UNorm` holds sRGB-ENCODED bytes, so the shader must decode them
///     itself with `pow(rgb, 2.2)`;
///   * a texture uploaded as `R8G8B8A8_SRGB` is decoded BY THE HARDWARE on every sample, so the value the
///     shader receives is ALREADY linear -- `pow(rgb, 2.2)` on top of it applies the curve twice and
///     crushes the mid-tones.
///
/// The bit is therefore set by the PRODUCER (`FGPUDrivenMaterialDesc::bAlbedoSrgb`) and never inferred:
/// the fragment stage cannot know a format from a bindless slot index. A caller that never sets it keeps
/// the historical `pow(2.2)` path BYTE FOR BYTE, which is what makes the change pixel-compatible for every
/// pre-existing material (`Samples/RHIDemo`, `Samples/Sandbox`, every unit test).
inline constexpr std::uint32_t KMaterialFlagAlbedoSrgb = 8u;

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 4: the EMISSIVE texture is a HARDWARE `R8G8B8A8_SRGB` image.
///
/// The emissive half of the pair above, for exactly the same reason: a lamp's `_E` map is authored in sRGB
/// space, and decoding it twice makes every sign glow a stop and a half too dark at 50 % grey.
inline constexpr std::uint32_t KMaterialFlagEmissiveSrgb = 16u;

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 5: the material is TWO-SIDED (render both faces of a triangle).
///
/// The raster half of this flag is the caller's (`ECullMode::None` on its PSO); this bit is the SHADING
/// half, and it is what stops a two-sided surface from going black:
///
///   a back-facing fragment of a leaf / curtain / fence receives the interpolated normal of the FRONT
///   face, so `dot(N, L)` is negative, `NdotLShaded` clamps to zero and the face renders as an unlit
///   silhouette against the sky. Flipping `N` on `!gl_FrontFacing` is the standard, physically sensible
///   answer (a thin surface has two normals) and it is gated on this bit so a single-sided material keeps
///   the exact shading it always had.
///
/// Like the two sRGB bits it rides in the existing `Flags` word: no new field, no new binding, no
/// `static_assert` moved, and a caller that never sets it is byte-identical to the pre-Gap-#1 record.
inline constexpr std::uint32_t KMaterialFlagTwoSided = 32u;

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 6: the fragment stage must IGNORE the vertex-colour varying.
///
/// The derived half of `FGPUDrivenMaterialDesc::VertexTintSlot`: set exactly when the material binds NO slot
/// as its vertex tint (`VertexTintSlot == KGPUDrivenUnboundSlot`). Before this bit existed the fragment
/// stage multiplied `COLOR_0` into `BaseLinear` UNCONDITIONALLY, which is what dyed every mesh whose
/// `COLOR_0` really carried baked `[Curvature, AO, UpMask, Ground]` semantic masks: a dark crevice read as
/// near-black albedo, a flat up-facing surface read as pure white.
///
/// @note The VALUE and the derivation live in `IGPUDrivenStage.h` (next to the descriptor field a producer
///       writes); this is the record-side NAME, an alias of one constant, never a second literal.
inline constexpr std::uint32_t KMaterialFlagIgnoreVertexColor =
	KGPUDrivenMaterialFlagIgnoreVertexColor;

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 7: the toon RAMP LUT is a HARDWARE `R8G8B8A8_SRGB` image.
///
/// The ramp half of the albedo / emissive sRGB pair, for exactly the same double-gamma reason. Aliased from
/// `IGPUDrivenStage.h` like bit 6.
inline constexpr std::uint32_t KMaterialFlagRampSrgb = KGPUDrivenMaterialFlagRampSrgb;

/// @brief The bindless Set 1 slots ONE material owns (`KInvalidBindlessIndex` when unbound).
///
/// Kept beside the record rather than inside it for the reason the single albedo slot always was: this is the
/// OWNERSHIP ledger `UnregisterMaterial` hands back to the RHI, while the record is the GPU mirror that gets
/// rewritten on every upload. A material that owns five textures therefore has to hand back five slots, or
/// a register/unregister cycle leaks four of them per material -- the exact class of leak the single-slot
/// ledger was introduced to end.
struct FMaterialBindlessSlots
{
	std::uint32_t Albedo  = KInvalidBindlessIndex;
	std::uint32_t Normal  = KInvalidBindlessIndex;
	std::uint32_t Orm     = KInvalidBindlessIndex;
	std::uint32_t Emissive = KInvalidBindlessIndex;

	/// @brief Wave 2 / E3: the STYLISED TOON ramp LUT this material owns (`0xFFFFFFFF` when none).
	std::uint32_t Ramp    = KInvalidBindlessIndex;

	[[nodiscard]] bool HasAny() const noexcept
	{
		return Albedo != KInvalidBindlessIndex || Normal != KInvalidBindlessIndex
			|| Orm != KInvalidBindlessIndex || Emissive != KInvalidBindlessIndex
			|| Ramp != KInvalidBindlessIndex;
	}
};

/// @brief One material's PROGRAMMABLE RASTER surface (Wave 2B / W2B.4).
///
/// Deliberately NOT part of `FGPUDrivenMaterialGpu`: that record is a 112 B `std430` block whose byte offsets
/// are pinned by `static_assert` and by every fragment variant's `struct Material`, so growing it would move
/// the albedo / normal / ORM slots under the shading stage. The raster surface instead lives in this CPU-side
/// side table and reaches the GPU through the INSTANCE word (`KInstanceFlagMaskedAlphaClip` /
/// `KInstanceFlagWorldPositionOffset`), which is exactly how the plan-B NanoObject flag already travels: no new
/// field, no new binding, no `static_assert` moved.
struct FGPUDrivenMaterialRasterType
{
	/// @brief The `EGPUDrivenRasterFlagsType` bits this material publishes.
	EGPUDrivenRasterFlagsType Flags = EGPUDrivenRasterFlagsType::Opaque;

	/// @brief The threshold the `MaskedAlphaClip` branch compares the mask alpha against.
	///
	/// `AlphaClipThreshold` (the new name) wins when the masked bit is set; otherwise the historical
	/// `AlphaCutoff` is used, so a caller that never touches the flags keeps the shipped clipping.
	float AlphaClipThreshold = 0.333f;

	/// @brief The analytic wind field of a `WorldPositionOffset` material.
	FGPUDrivenWpoParams WorldPositionOffset{};
};

/// @brief Everything ONE view's Wave-3 GPU passes need, in a single value.
///
/// Why a context struct instead of a twelve-parameter call: `SetupPassesForFrame` is already the frame's
/// whole setup, and the four Wave-3 passes (hierarchy / SW raster / depth bridge / classify) share almost
/// the identical argument list -- the same five RDG resources, the same view block, the same extent. Passing
/// them as ONE value is what keeps a pass signature reviewable, and it makes "this pass got the wrong
/// extent" a compile-time impossibility instead of a copy/paste bug.
///
/// Setup-phase only: every handle is frame-local (a stale one resolves to `{}` inside the execute body).
struct FWave3PassContext
{
	/// @brief The resident instance table (`binding 12`).
	FRDGBufferHandle Scene{};

	/// @brief The 96 B mesh range table (`binding 13`).
	FRDGBufferHandle MeshRanges{};

	/// @brief The per-view command buffer: four bucket windows, the deferred queue, the hierarchy mask and
	///        the SW job window, in that order.
	FRDGBufferHandle Commands{};

	/// @brief The per-view counter block (`binding 15` for the cull, `IndirectRead` for the draws).
	FRDGBufferHandle Count{};

	/// @brief The view block uploaded for this view (planes / ViewProj / camera / LOD / SW tuple).
	FGPUDrivenCullView ViewBlock{};

	/// @brief The view's pixel extent.
	FRHIExtent2D Extent{};

	/// @brief The whole multi-level HZB occluder the cull samples (`{}` = test disarmed).
	FRDGTextureHandle Occluder{};

	/// @brief The colour target the resolve writes (`{}` for a depth-only view).
	FRDGTextureHandle Color{};

	/// @brief The hardware depth target (Reverse-Z, `D32_SFloat`).
	FRDGTextureHandle Depth{};

	/// @brief The `R32G32_UInt` visibility buffer (Pass 1's attachment, Pass 2's input).
	FRDGTextureHandle VisBuffer{};

	std::size_t   Slot           = 0;
	std::uint32_t ViewIndex      = 0;

	/// @brief `FGPUDrivenCullView::Params.y` -- the per-bucket command-window capacity.
	std::uint32_t BucketCapacity = 0;

	/// @brief The hierarchy candidate-mask word count (`0` = no mask, the flat path runs).
	std::uint32_t MaskWords      = 0;

	/// @brief The task every Wave-3 pass of this view must observe first.
	FTaskHandle   Dependency{};

	/// @brief `true` when the occlusion test is armed for this view (the HZB is bound, not the fallback).
	bool bOcclusion = false;

	/// @brief `true` when ANOTHER pass of this frame already uploaded the view block.
	///
	/// Exactly ONE pass per (view, slot) may memcpy the mapped view block: the passes of one frame record (and
	/// execute) on parallel workers, so two writers would publish whichever ran last. This flag is the token
	/// that makes "one writer" a data property instead of a convention.
	bool bViewBlockUploaded = false;

	/// @brief `true` when `GPUDriven.HierarchyCull` is armed (a resident node table AND a mask budget).
	bool bHierarchy = false;

	/// @brief `true` when the plan-B NanoObject passes are armed for this view (resident node pool AND at
	///        least one `bNanoObject` instance in the scene).
	bool bNano = false;

	/// @brief `true` when the SW rasteriser owns the micro clusters of this view's visibility pass.
	bool bSwRaster  = false;

	/// @brief `true` when `GPUDriven.MaterialClassify` bins this view's visibility buffer.
	bool bClassify  = false;

	/// @brief `true` when the caller wants the LOD-transition dither (`Wave3CullLodDither`).
	bool bLodDither = false;
};

class FGPUDrivenModule;

/// @brief The SurfaceCache GI channel's state for ONE draw pass (W0.2 / M10-G1).
///
/// Captured BY VALUE into the pass's execute body, exactly like the shadow / environment handles it sits
/// beside, so the bindings a pass records are the ones its PSO was compiled for -- a variant that declares
/// `binding 17` and a pass that binds nothing into it is a validation error, and this struct is what makes
/// the two decisions structurally impossible to disagree.
///
/// Declared at NAMESPACE scope (not inside the class) on purpose: the two pass-recording declarations that
/// take it appear earlier in the class body than the streaming / GI state it names.
struct FGPUDrivenSurfaceCacheGiBinding
{
	bool              bArmed = false; ///< The PSO was compiled with `GD_SURFACE_CACHE_GI`.
	FRHIBufferHandle  Block{};        ///< `binding = 2`: 9 SH `vec4`s + the tuning.
	FRHIBufferHandle  Cards{};        ///< `binding = 17`: the card table.
	FRHIBufferHandle  MeshCards{};    ///< `binding = 18`: the per-object `CardLookup[6]`.
	FRHITextureHandle Radiance{};     ///< Sampled slot `TexSlot`: the HDR radiance atlas.
	FRHITextureHandle Depth{};        ///< Sampled slot `TexSlot + 1`: the depth / anti-leak atlas.
	std::uint32_t     TexSlot = 0u;   ///< 0 when unshadowed, 1 when the CSM atlas owns slot 0.

	// ── Gap #2 / 2.2: the SPG + hybrid-reflection radiance sources ────────────────────────────────
	/// @brief The PSO was ALSO compiled with `GD_INDIRECT_LIGHTING` (two more sampled slots).
	bool              bIndirect = false;
	/// @brief Sampled slot `IndirectSlot`: the octahedral screen-probe radiance atlas.
	FRHITextureHandle ScreenProbe{};
	/// @brief Sampled slot `IndirectSlot + 1`: the hybrid-reflection colour.
	FRHITextureHandle Reflection{};
	/// @brief The RELATIVE slot the two above occupy (`FGpuDrivenDrawLayout::IndirectFirstRelativeSlot`).
	std::uint32_t     IndirectSlot = 0u;
	/// @brief `x` = octahedron resolution, `y` = pixels per probe, `zw` unused (the `uGiParams3` row).
	Maho::FVec4       IndirectParams{};
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenSurfaceCacheGiBinding>,
	"the GI binding set is captured into an RDG execute body: it must stay a POD");

// ── Wave 2A / S1..S7: the virtual-shadow-map channel's uniform block + per-pass binding ──────────

static_assert(sizeof(FGPUDrivenVsmProjectionGpu) == sizeof(FVsmLightProjectionGpu),
	"the GPUDriven mirror of the projection record must stay byte-identical to the mechanism's own: a drift "
	"would shade with a matrix the page raster never used");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, WorldToShadowUv) == offsetof(FVsmLightProjectionGpu,
				  WorldToShadowUv)
		&& offsetof(FGPUDrivenVsmProjectionGpu, ShadowViewToClip) == offsetof(FVsmLightProjectionGpu,
			   ShadowViewToClip)
		&& offsetof(FGPUDrivenVsmProjectionGpu, Meta) == offsetof(FVsmLightProjectionGpu, Meta)
		&& offsetof(FGPUDrivenVsmProjectionGpu, Params) == offsetof(FVsmLightProjectionGpu, Params)
		&& offsetof(FGPUDrivenVsmProjectionGpu, LightParams) == offsetof(FVsmLightProjectionGpu, LightParams),
	"every projection field must sit at the same byte or the two spellings of the record disagree");
static_assert(KGPUDrivenVsmMaxProjections >= KVsmClipmapLevelCount,
	"the block must be able to carry the whole 17-level directional clipmap");
static_assert(KGPUDrivenVsmMaxLocalLights == 96u,
	"`KGPUDrivenVsmLocalShadowWords` is sized from this: it must match the GLSL `KGDMaxLocalLights` loop "
	"bound or the per-light lookup would index past the array");

/// @brief The `std140` mirror of the GLSL `VsmBlock` (the VSM variant's `binding = GD_VSM_BINDING`).
///
/// Why a uniform block and not the mechanism's own projection SSBO: `binding 16` / `17` / `18` are the froxel
/// light grid and the SurfaceCache pair, and displacing either would make the channels mutually exclusive for
/// no reason. A `65 x 176 B` `std140` array is 11 440 B (+ 448 B of header rows), i.e. still inside the
/// 16 KiB every Vulkan implementation must offer, and the whole block is ONE `UploadBuffer` per view per
/// ring slot.
struct alignas(16) FGPUDrivenVsmBlock
{
	/// @brief `x` = `ProjectionCount`, `y` = `ClipmapLevelCount`, `z` = `NearLevelRadius`,
	///        `w` = 1 when the DIRECTIONAL clipmap is armed.
	FVec4 Params{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `x` = `SMRTRayLengthScale` (the directional ray length PER UNIT OF VIEW DEPTH), `y` = cones per
	///        pixel, `z` = steps per cone, `w` = the depth bias.
	///
	/// `x` holds a SCALE, not a length: the ray's far end is `x * DistanceFromViewOrigin`, computed per pixel
	/// in the shader (`VirtualShadowMapProjectionDirectional.ush:224-229`; scale default `1.5f` at
	/// `VirtualShadowMapArray.cpp:499-506`). It replaced a world-space "near end" word whose value was a
	/// full-screen constant -- a quantity UE does not have on this path at all, because the ray starts at the
	/// receiver itself (`:247-255`). Reusing the word is why the block did not grow: 4 rows x 4 words carry
	/// exactly the 16 live scalars this channel publishes.
	FVec4 RayParams{ 1.5f, 4.0f, 8.0f, 1.0e-4f };

	/// @brief `x` = the slope clamp, `y` = world size of one pixel at 1 m, `z` = SMRT on, `w` = local shadows
	///        on.
	FVec4 RayParams2{ 1.0f, 1.0e-3f, 1.0f, 0.0f };

	/// @brief `xyz` = the direction TOWARD the sun (unit), `w` = `tan(halfFovY)` -- the cotangent TERM of
	///        UE's normal bias (`VirtualShadowMapGetNormalBiasLength`, `ProjectionCommon.ush:140-145`:
	///        `NormalBias * DistanceToCamera / cot(halfFov)` == `NormalBias * Distance * tan(halfFov)`).
	///
	/// It rides this row rather than a new one on purpose: the row's `w` was the block's only unused word,
	/// and `0` there is exactly the degenerate value the shader must never see (a normal bias of zero on
	/// every receiver), so an un-published descriptor fails loudly in `IsUsable()` instead of silently
	/// switching the bias off.
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 0.0f };

	/// @brief `LocalShadow[LightIndex / 4][LightIndex % 4]` = a projection index + 1, or 0 for "no shadow".
	std::uint32_t LocalShadow[KGPUDrivenVsmLocalShadowWords][4]{};

	/// @brief The projection records, in the order the mechanism published them.
	FGPUDrivenVsmProjectionGpu Projections[KGPUDrivenVsmMaxProjections]{};
};

/// @brief The block's byte size, GENERATED from `Shaders/Blocks/VsmBlock.block` (11 888 B).
///
/// `Detail::KVsmBlockBytes` is the end of the last field rounded up to the block's largest std140 alignment,
/// produced by the SAME pass that writes the `layout(offset = N)` of the declaration the
/// `GD_VIRTUAL_SHADOW_MAP` fragment variant splices. The hand-computed
/// `4 * 16 + KGPUDrivenVsmLocalShadowWords * 16 + 65 * KGPUDrivenVsmProjectionBytes` is gone: the header rows,
/// the per-light table and the projection array now come from one arithmetic, on both sides at once.
inline constexpr std::uint32_t KGPUDrivenVsmBlockBytes = Detail::KVsmBlockBytes;

static_assert(sizeof(FGPUDrivenVsmBlock) == KGPUDrivenVsmBlockBytes,
	"the VSM block must stay four vec4 rows + 24 uvec4 words + the projection table, exactly as "
	"`Shaders/Blocks/VsmBlock.block` declares it (std140 clean, no padding)");
static_assert(offsetof(FGPUDrivenVsmBlock, Params) == Detail::KVsmOffset_Params,
	"Params: the C++ offsetof must equal the generated std140 offset (`vec4 uVsmParams`)");
static_assert(offsetof(FGPUDrivenVsmBlock, RayParams) == Detail::KVsmOffset_RayParams,
	"RayParams: the C++ offsetof must equal the generated std140 offset (`vec4 uVsmRayParams`)");
static_assert(offsetof(FGPUDrivenVsmBlock, RayParams2) == Detail::KVsmOffset_RayParams2,
	"RayParams2: the C++ offsetof must equal the generated std140 offset (`vec4 uVsmRayParams2`)");
static_assert(offsetof(FGPUDrivenVsmBlock, SunDirection) == Detail::KVsmOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset (`vec4 uVsmSunDirection`)");
static_assert(offsetof(FGPUDrivenVsmBlock, LocalShadow) == Detail::KVsmOffset_LocalShadow,
	"the per-light lookup must sit right after the four vec4 rows or every projection index reads garbage "
	"(`uvec4 uVsmLocalShadow[24]`)");
static_assert(offsetof(FGPUDrivenVsmBlock, Projections) == Detail::KVsmOffset_Projections,
	"the projection array must follow the per-light lookup with no padding the shader does not declare");
static_assert(sizeof(FGPUDrivenVsmBlock::LocalShadow) == Detail::KVsmSpan_LocalShadow,
	"the per-light table's byte span must equal `uvec4 uVsmLocalShadow[24]` of the .block: the GLSL word is "
	"one `uvec4` per four lights, while the CPU keeps a `[96 / 4][4]` table of the same bytes");
static_assert(sizeof(FGPUDrivenVsmBlock::Projections) == Detail::KVsmSpan_Projections,
	"the projection table's byte span must equal `VsmProjection uVsmProjections[65]` of the .block -- a "
	"different length would let the shader index a record the CPU never fills");
// ── THE PROJECTION RECORD, PINNED AGAINST THE .block's `struct VsmProjection` ────────────────────
//
// `Detail::KVsmOffset_Projections_<Member>` is the ABSOLUTE block offset of that member inside
// `uVsmProjections[0]`, so subtracting the array's own offset gives the RECORD-relative byte -- exactly what
// `offsetof` reports. The record itself is `external` (the VirtualShadowMap plugin DEFINES it in
// `KVsmCoreBodyGlsl.glsl`), which is why the `.block` owns only its layout: these asserts are the link
// between that layout, the mechanism's GLSL definition and this CPU mirror.
static_assert(sizeof(FGPUDrivenVsmProjectionGpu) == Detail::KVsmStructBytes_Projections,
	"a projection record must be exactly `struct VsmProjection` of `Shaders/Blocks/VsmBlock.block` -- the "
	"mechanism's 176 B `mat4 + mat4 + uvec4 + vec4 + vec4` row set");
static_assert(KGPUDrivenVsmProjectionBytes == Detail::KVsmStructBytes_Projections,
	"`KGPUDrivenVsmProjectionBytes` (the PUBLIC ABI header's constant, derived there as "
	"`sizeof(FGPUDrivenVsmProjectionGpu)` because that header must stay free of build-generated includes) must "
	"equal the record size the `.block` lays out -- this assert is the cross-check the public header cannot "
	"make itself");
static_assert(KGPUDrivenVsmMaxProjections * KGPUDrivenVsmProjectionBytes == Detail::KVsmSpan_Projections,
	"`KGPUDrivenVsmMaxProjections` must equal the `.block`'s `VsmProjection Projections[65]`: the capacity is "
	"what `IsUsable()` rejects a descriptor against, so a table that could hold more records than the shader "
	"declares would drop the extra lights' shadows silently");
static_assert(Detail::KVsmStride_Projections == Detail::KVsmStructBytes_Projections,
	"the projection array's std140 stride must equal the record size (a record that is not a multiple of "
	"16 B would stride differently from `sizeof(FGPUDrivenVsmProjectionGpu)`)");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, WorldToShadowUv) == Detail::KVsmOffset_Projections_WorldToShadowUV
		- Detail::KVsmOffset_Projections,
	"WorldToShadowUv must sit at the .block record's offset 0 (the GLSL spelling is `WorldToShadowUV`)");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, ShadowViewToClip)
		== Detail::KVsmOffset_Projections_ShadowViewToClip - Detail::KVsmOffset_Projections,
	"ShadowViewToClip must sit at the .block record's offset 64 -- the row the footprint arithmetic reads");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, Meta) == Detail::KVsmOffset_Projections_Meta
		- Detail::KVsmOffset_Projections,
	"Meta must sit at the .block record's offset 128: the page-table base / mip / texel / flag word");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, Params) == Detail::KVsmOffset_Projections_Params
		- Detail::KVsmOffset_Projections,
	"Params must sit at the .block record's offset 144: the LOD biases and the local light's SourceRadius");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, LightParams) == Detail::KVsmOffset_Projections_LightParams
		- Detail::KVsmOffset_Projections,
	"LightParams must sit at the .block record's offset 160: the clipmap origin / near radius or the local "
	"light's position / radius");
static_assert(offsetof(FGPUDrivenVsmBlock, Projections[1]) - offsetof(FGPUDrivenVsmBlock, Projections[0])
		== Detail::KVsmStride_Projections,
	"the distance between two records in the C++ array must equal the GLSL array stride: the shader reads "
	"`uVsmProjections[i]` with the .block's own stride, so a C++ element that is smaller than the declared one "
	"would make every record after the first describe a different light");
static_assert(alignof(FGPUDrivenVsmBlock) == 16, "a std140 block starts on a 16-byte boundary");
static_assert(KGPUDrivenVsmBlockBytes <= 16384u,
	"`maxUniformBufferRange` is guaranteed to be at least 16 KiB and this block is ONE descriptor: growing the "
	"projection table past it would fail to bind on the minimum-spec device instead of at build time");
static_assert(std::is_trivially_copyable_v<FGPUDrivenVsmBlock>,
	"the VSM block is one memcpy into a persistently mapped ring slot");

/// @brief The VSM channel's state for ONE draw pass (captured BY VALUE into the execute body).
///
/// Exactly the GI binding's rationale: the handles a pass binds are the ones its PSO was compiled for, so a
/// variant that declares `binding = 19` and a pass that binds nothing into it cannot happen.
struct FGPUDrivenVirtualShadowMapBinding
{
	bool              bArmed    = false; ///< The PSO was compiled with `GD_VIRTUAL_SHADOW_MAP`.
	FRHIBufferHandle  Block{};           ///< The uniform slot `FGpuDrivenDrawLayout::VsmUniformSlot`.
	FRHIBufferHandle  PageTable{};       ///< `binding = 19`: the virtual page table.
	FRHITextureHandle Pool{};            ///< Sampled slot `PoolSlot`: the `R32_UInt` physical page pool.
	std::uint32_t     PoolSlot   = 0u;   ///< 0 when nothing precedes it, 1 with the CSM atlas, +2 with GI.
	std::uint32_t     PoolWidth  = 0u;   ///< The pool's texel edge (the RDG import's descriptor).
	std::uint32_t     PoolHeight = 0u;   ///< The pool is square, but the import takes both.
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenVirtualShadowMapBinding>,
	"the VSM binding set is captured into an RDG execute body: it must stay a POD");

/// @brief The `VoxelSDF` DFAO channel's state for ONE draw pass (captured BY VALUE into the execute body).
///
/// Same rationale as the GI / VSM binding sets: the handles a pass binds are the ones its PSO was compiled
/// for. `bArmed` says the layout declared the `sampler3D` slots, `FirstSlot` is the RELATIVE Set 0 slot the
/// first cascade occupies (the `#define GD_VOXEL_SDF_TEX_BINDING` minus the group base), and `Textures` holds
/// one live handle per cascade -- the module's `1 x 1 x 1` `+MaxDistance` fallback fills any ring that is not
/// sampleable this frame, because a `sampler3D` slot bound to a 2D view is a validation error.
struct FGPUDrivenVoxelSdfBinding
{
	bool              bArmed       = false;
	std::uint32_t     FirstSlot    = 0u;
	std::uint32_t     CascadeCount = 0u;
	FRHITextureHandle Textures[KGPUDrivenVoxelSdfCascadeCount]{};
	FRHITextureHandle Fallback{};
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenVoxelSdfBinding>,
	"the DFAO binding set is captured into an RDG execute body: it must stay a POD");

// 鈹€鈹€ THE Set 0 LAYOUT TABLE (the proof, not a comment) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
//
// `KMaxUniformBindings == 4` / `KMaxSampledTextureBindings == 8` / `KMaxStorageBufferBindings == 8`, so
// the legal slots are `0..3` / `0..7` / `0..7`. Every combination of the channels must map onto a
// CONTIGUOUS prefix with no gap and no collision -- a gap is an unbound descriptor in a declared layout
// (Vulkan validation error) and a collision is two blocks fighting for one slot (the historical
// `GI + VSM` bug). The five channels' values are pinned here, from the SAME `ComputeGpuDrivenDrawLayout`
// the resolver calls, so a future variant addition fails to COMPILE instead of failing on a device.
//
// The axes are the resolver's input, not a second encoding: the record below is built field by field and
// the numbers it produces are the ones `EnsureDrawPipeline` sizes the descriptor set with and
// `AddDrawPass` binds with.
[[nodiscard]] constexpr bool ProveGpuDrivenDrawLayouts() noexcept
{
	const auto LayoutOf = [](FGpuDrivenDrawAxes Axes)
	{
		return ComputeGpuDrivenDrawLayout(Axes);
	};

	FGpuDrivenDrawAxes Env{};
	Env.Environment = EGpuDrivenDrawEnvironmentType::Physical;

	FGpuDrivenDrawAxes CsmEnv = Env;
	CsmEnv.ShadowAtlas = EGpuDrivenDrawShadowAtlasType::CascadeAtlas;

	FGpuDrivenDrawAxes EnvGi = Env;
	EnvGi.IndirectDiffuse = EGpuDrivenDrawGiType::SurfaceCache;

	FGpuDrivenDrawAxes FullStack{};
	FullStack.Environment       = EGpuDrivenDrawEnvironmentType::Physical;
	FullStack.LocalLightMode    = EGpuDrivenDrawLocalLightType::FroxelGrid;
	FullStack.ShadowAtlas       = EGpuDrivenDrawShadowAtlasType::CascadeAtlas;
	FullStack.IndirectDiffuse   = EGpuDrivenDrawGiType::SurfaceCache;
	FullStack.SunShadow         = EGpuDrivenDrawSunShadowType::VirtualShadowMap;
	FullStack.IndirectSpecular  = EGpuDrivenDrawSpecularType::ScreenProbe;
	FullStack.AmbientOcclusion  = EGpuDrivenDrawAoType::VoxelSdf;
	FullStack.Output            = EGpuDrivenDrawOutputType::LinearHdr;

	FGpuDrivenDrawAxes VsmEnvGi = EnvGi;
	VsmEnvGi.SunShadow = EGpuDrivenDrawSunShadowType::VirtualShadowMap;

	const FGpuDrivenDrawLayout Plain = LayoutOf(FGpuDrivenDrawAxes{});
	const FGpuDrivenDrawLayout EnvOnly = LayoutOf(Env);
	const FGpuDrivenDrawLayout CsmEnvOnly = LayoutOf(CsmEnv);
	const FGpuDrivenDrawLayout EnvGiOnly = LayoutOf(EnvGi);
	const FGpuDrivenDrawLayout VsmEnvGiOnly = LayoutOf(VsmEnvGi);
	const FGpuDrivenDrawLayout Full = LayoutOf(FullStack);

	return Plain.UniformBindingCount == 0u
		&& Plain.SampledTextureBindingCount == 0u
		&& Plain.StorageBufferBindingCount == 3u
		// The cascade block owns uniform slot 0 and the environment follows it.
		&& CsmEnvOnly.ShadowAtlasUniformSlot == 0u
		&& CsmEnvOnly.EnvironmentUniformSlot == 1u
		&& EnvOnly.EnvironmentUniformSlot == 0u
		// Shadow=0, Env=1, GI=1 -> Env 0, GI 1: the empty slot the hard-coded `2` used to skip.
		&& EnvGiOnly.UniformBindingCount == 2u
		&& EnvGiOnly.GiUniformSlot == 1u
		// Shadow=1, Env=1, GI=1 -> Shadow 0, Env 1, GI 2.
		&& CsmEnvOnly.GiUniformSlot == 2u
		// Shadow=0, Env=1, GI=1, VSM=1 -> Env 0, GI 1, VSM 2 (count 3).
		&& VsmEnvGiOnly.VsmUniformSlot == 2u
		&& VsmEnvGiOnly.SampledTextureBindingCount == 3u
		// Shadow=1, Env=1, GI=1, VSM=1 -> Shadow 0, Env 1, GI 2, VSM 3 (the WHOLE uniform group).
		&& Full.VsmUniformSlot == 3u
		&& Full.UniformBindingCount == 4u
		// The sampled group: atlas 0, GI pair 1/2, pool 3, SPG pair 4/5, two clipmap cascades 6/7.
		&& Full.GiTextureRelativeSlot == 1u
		&& Full.GiTextureAbsoluteBinding == KMaxUniformBindings + 1u
		&& Full.VsmPoolRelativeSlot == 3u
		&& Full.IndirectFirstRelativeSlot == 4u
		&& Full.VoxelSdfFirstRelativeSlot == 6u
		&& Full.VoxelSdfCascadeCount == 2u
		&& Full.SampledTextureBindingCount == 8u
		&& Full.StorageBufferBindingCount == KGPUDrivenVsmStorageBufferCount;
}

static_assert(ProveGpuDrivenDrawLayouts(),
	"the resolver's layout must map every channel combination onto a contiguous, collision-free Set 0 "
	"prefix: a gap is an unbound descriptor and a collision is two blocks fighting for one slot");
static_assert(KGpuDrivenDrawVoxelSdfMaxCascades == KGPUDrivenVoxelSdfCascadeCount,
	"`DrawShaderVariants.h` keeps the clipmap cascade count as its own constant (it must not include this "
	"plugin's service ABI): the two numbers are the same decision and may never drift");

/// @brief The `Scene3D`-stage feature that records the cull compute pass and the one MDI draw.
///
/// It is a thin adapter: `GetStage()` is a single value, and the renderer's per-stage walk (never the
/// module install order) is what orders this draw after the camera / scene update.
class FGPUDrivenDrawFeature final : public IRenderFeature
{
public:
	explicit FGPUDrivenDrawFeature(FGPUDrivenModule& InOwner);

	[[nodiscard]] std::string_view GetName() const noexcept override { return "GPUDriven.Draw"; }
	[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override
	{
		return ERenderFeatureStage::Scene3D;
	}

	bool InitializeResources(IRenderService& Render, IRHI& RHI) override;
	void ReleaseResources(IRHI& RHI) override;
	void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) override;

private:
	FGPUDrivenModule& Owner;
};

/// @brief The anonymous `GPUDriven` module: `IModule` lifecycle plus the whole `IGPUDrivenService`.
class FGPUDrivenModule final
	: public Maho::IModule
	, public Maho::IGPUDrivenService
	, public Maho::IGPUDrivenStageRegistry
	, public Maho::IGPUDrivenMaterialRegistry
	, public Maho::IGPUDrivenHzbProbe
	, public Maho::IGPUDrivenVertexFactoryAccess
	, public Maho::IGPUDrivenVisibilityAccess
	, public Maho::IGPUDrivenVgClosedLoopProbe
	, public Maho::IGPUDrivenMegaLightsProbe
{
public:
	FGPUDrivenModule();
	~FGPUDrivenModule() override;

	FGPUDrivenModule(const FGPUDrivenModule&)            = delete;
	FGPUDrivenModule& operator=(const FGPUDrivenModule&) = delete;

	// -- IModule ---------------------------------------------------------------------------
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// -- IGPUDrivenService -----------------------------------------------------------------
	bool Initialize(std::uint32_t InMaxInstances = 65536,
		std::uint32_t InMaxMeshRanges = 4096) override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;
	[[nodiscard]] bool IsIndirectSupported() const noexcept override;

	std::uint32_t RegisterMesh(const FGPUDrivenMeshDesc& Desc) override;
	bool          UnregisterMesh(std::uint32_t MeshId) override;
	void          ClearMeshes() override;
	[[nodiscard]] std::size_t GetMeshRangeCount() const noexcept override;
	[[nodiscard]] std::size_t GetPoolVertexCount() const noexcept override;
	[[nodiscard]] std::uint64_t GetUploadedBytesTotal() const noexcept override;

	// ---- Cluster-LOD (`INanoMeshService` assets) -----------------------------------------
	FGPUDrivenNanoMeshHandle RegisterNanoMesh(const FNanoMeshAsset& Asset) override;
	bool UnregisterNanoMesh(FGPUDrivenNanoMeshHandle Handle) override;
	void AppendNanoMeshInstances(FGPUDrivenNanoMeshHandle Handle,
		const FGPUDrivenInstanceDesc& Template,
		std::vector<FGPUDrivenInstanceDesc>& OutInstances) const override;
	void  SetLodErrorThreshold(float NormalizedScreenError) override;
	[[nodiscard]] float GetLodErrorThreshold() const noexcept override;

	void SetInstances(std::span<const FGPUDrivenInstanceDesc> Instances) override;
	void UpdateInstances(std::span<const FGPUDrivenInstanceUpdate> Updates) override;
	[[nodiscard]] std::size_t GetInstanceCount() const noexcept override;
	void SetView(const FGPUDrivenViewDesc& View) override;
	std::uint32_t SetViews(std::span<const FGPUDrivenViewDesc> Views) override;
	[[nodiscard]] std::uint32_t GetViewCount() const noexcept override;
	void SetRenderTargets(std::string_view ColorTargetName,
		std::string_view DepthTargetName) override;

	// -- Hierarchical (TLAS) instance culling --------------------------------------
	void SetHierarchicalCullingEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsHierarchicalCullingEnabled() const noexcept override;
	[[nodiscard]] FGPUDrivenBvhStats GetLastFrameBvhStats() const noexcept override;

	[[nodiscard]] FGPUDrivenFrameStats GetLastFrameStats() const noexcept override;
	bool GetGpuVisibleCount(std::uint32_t ViewIndex, std::uint32_t& OutVisible) override;
	bool GetGpuDeferredCount(std::uint32_t ViewIndex, std::uint32_t& OutDeferred) override;
	bool GetGpuBucketCounts(std::uint32_t ViewIndex,
		std::uint32_t (&OutCounts)[KGPUDrivenBucketCount]) override;

	// ---- NM-12: the per-bucket capacity knobs --------------------------------------------
	void SetBucketCapacityOverride(std::uint32_t PerBucketCapacity) override;
	[[nodiscard]] std::uint32_t GetBucketCapacity() const noexcept override;

	// -- IGPUDrivenStageRegistry -----------------------------------------------------------
	[[nodiscard]] bool IsRegistryReady() const noexcept override;
	[[nodiscard]] EGPUDrivenHookResult RegisterHook(IGPUDrivenStageHook& Hook) override;
	[[nodiscard]] EGPUDrivenHookResult UnregisterHook(IGPUDrivenStageHook& Hook) override;
	[[nodiscard]] std::size_t GetHookCount(EGPUDrivenStageType Stage) const noexcept override;
	[[nodiscard]] std::string_view GetHookName(EGPUDrivenStageType Stage,
		std::size_t Index) const noexcept override;
	[[nodiscard]] bool HasHook(EGPUDrivenStageType Stage) const noexcept override;

	// ---- IGPUDrivenMaterialRegistry -----------------------------------------------------
	[[nodiscard]] std::uint32_t RegisterMaterial(const FGPUDrivenMaterialDesc& Desc) override;
	void                        UnregisterMaterial(std::uint32_t MaterialId) override;
	[[nodiscard]] std::size_t   GetMaterialCount() const noexcept override;
	[[nodiscard]] bool          IsBindlessMaterialsSupported() const noexcept override;

	/// @brief Pushes the material table to the GPU (creating / growing the SSBO when needed).
	bool UploadMaterials();

	// -- IGPUDrivenVertexFactoryAccess (P3.4: the pool AS a standard `FMeshGeometry`) -----
	[[nodiscard]] FMeshGeometry GetPoolGeometry() const noexcept override;
	[[nodiscard]] const IVertexFactory* GetActiveVertexFactory() const noexcept override;
	void SetVertexFactory(const IVertexFactory* CustomFactory) override;

	// -- IGPUDrivenVisibilityAccess (P3.5a: the VisBuffer as a zero-coupling product) -----
	[[nodiscard]] FRHITextureHandle GetVisibilityTexture(std::uint32_t ViewIndex = 0) const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetPoolPositionBuffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetPoolNormalBuffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetPoolUV0Buffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetPoolIndexBuffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetMeshRangeBuffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetInstanceBuffer(std::size_t Slot) const noexcept override;

	/// @brief NM-16a: the range-count word the last visibility-resolve pass was handed.
	[[nodiscard]] std::uint32_t GetLastResolveRangeCount(
		std::uint32_t ViewIndex = 0) const noexcept override;

	// -- W3-4: the Wave-3 switches (every one of them defaults to the pre-Wave-3 behaviour) ---------
	//
	// The four switches are declared here (and not only in `IGPUDriven.h`) because `FGPUDrivenModule`
	// OVERRIDES them: a status that existed only on the interface would leave the class abstract, which is
	// exactly the "installed but never instantiable" failure this block removes.
	void SetTaskSystem(FTaskSystem* TaskSystem) override;
	void SetSwRasterEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsSwRasterEnabled() const noexcept override;
	void SetHierarchyTraversalEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsHierarchyTraversalEnabled() const noexcept override;
	void SetMaterialTileBinningEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsMaterialTileBinningEnabled() const noexcept override;
	void SetPreciseProjectionEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsPreciseProjectionEnabled() const noexcept override;
	void SetNormalConeCullEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsNormalConeCullEnabled() const noexcept override;
	void SetLodDitherEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsLodDitherEnabled() const noexcept override;
	[[nodiscard]] FGPUDrivenWave3Stats GetWave3Stats() const noexcept override;

	// Plan B: 1 object = 1 instance + bounded GPU BFS.
	void SetNanoObjectQueueEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsNanoObjectQueueEnabled() const noexcept override;
	[[nodiscard]] FGPUDrivenNanoObjectStats GetNanoObjectQueueStats() const noexcept override;

	// -- Stage 3: the unified Clustered Light Grid (the 3A pipeline's shared light base) -------------
	void SetSceneLights(std::span<const FClusteredLightGpu> Lights) override;
	[[nodiscard]] FRHIBufferHandle GetClusteredLightBuffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetClusteredLightGridBuffer() const noexcept override;
	[[nodiscard]] FClusteredLightGridStats GetClusteredLightStats() const noexcept override;

	// W0.2 / M10-G1: the SurfaceCache + L2 sky SH indirect channel (see `IGPUDrivenService`).
	void SetSurfaceCacheGi(const FGPUDrivenSurfaceCacheGiDesc& Desc) override;
	void SetSurfaceCacheGiEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsSurfaceCacheGiEnabled() const noexcept override;
	[[nodiscard]] bool IsSurfaceCacheGiActive() const noexcept override;
	[[nodiscard]] FGPUDrivenSurfaceCacheGiStats GetSurfaceCacheGiStats() const noexcept override;

	// Wave 2A / S1..S7: the virtual-shadow-map channel (see `IGPUDrivenService`).
	void SetVirtualShadowMap(const FGPUDrivenVirtualShadowMapDesc& Desc) override;
	void SetVirtualShadowMapEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsVirtualShadowMapEnabled() const noexcept override;
	[[nodiscard]] bool IsVirtualShadowMapActive() const noexcept override;
	[[nodiscard]] FGPUDrivenVirtualShadowMapStats GetVirtualShadowMapStats() const noexcept override;

	// ── Wave 2B / W2B.4: the virtual-geometry closed loop (see `IGPUDrivenService`) ───────────────
	void SetProgrammableRasterEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsProgrammableRasterEnabled() const noexcept override;
	void SetClusterBatchEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsClusterBatchEnabled() const noexcept override;
	void SetShadeBinningPassesEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsShadeBinningPassesEnabled() const noexcept override;
	[[nodiscard]] FGPUDrivenVgClosedLoopStats GetVgClosedLoopStats() const noexcept override;

	// ── Wave 3 / W3.2: the MegaLights stochastic light sampler (see `IGPUDrivenService`) ──────────
	void SetMegaLightsConfig(const FMegaLightsConfig& Config) override;
	[[nodiscard]] FMegaLightsConfig GetMegaLightsConfig() const noexcept override;
	void SetMegaLightsEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsMegaLightsEnabled() const noexcept override;
	[[nodiscard]] FGPUDrivenMegaLightsStats GetMegaLightsStats() const noexcept override;

	// ---- IGPUDrivenMegaLightsProbe (the sampler's two phases on a caller's command list) ----------
	[[nodiscard]] bool RecordMegaLightsSampling(IRHI& InRHI, IRHICommandList& List,
		const FGPUDrivenMegaLightsProbeDesc& Desc) override;
	[[nodiscard]] bool RecordMegaLightsReuse(IRHI& InRHI, IRHICommandList& List,
		const FGPUDrivenMegaLightsProbeDesc& Desc) override;
	void PublishMegaLightsCounters(std::span<const std::uint32_t> Counters) override;

	// ---- IGPUDrivenVgClosedLoopProbe (the frame-boundary kernels a regression drives directly) -----
	[[nodiscard]] bool RecordProgrammableRaster(IRHI& InRHI, IRHICommandList& List,
		const FGPUDrivenProgrammableRasterProbeDesc& Desc) override;
	[[nodiscard]] bool RecordClusterBatch(IRHI& InRHI, IRHICommandList& List,
		const FGPUDrivenClusterBatchProbeDesc& Desc) override;
	[[nodiscard]] bool RecordShadeBinning(IRHI& InRHI, IRHICommandList& List,
		const FGPUDrivenShadeBinningProbeDesc& Desc) override;

	// ---- W2B.4f: the deferred / depth-projected decal pass ---------------------------------------
	void SetDecals(std::span<const FGPUDrivenDecalDesc> Decals) override;
	[[nodiscard]] std::uint32_t GetDecalCount() const noexcept override;

	// ---- W3-R3: the reflection-probe IBL + VoxelSDF DFAO channels --------------------------------
	void SetReflectionProbes(std::span<const FGPUDrivenReflectionProbeDesc> Probes) override;
	void SetVoxelSdfAo(const FGPUDrivenVoxelSdfAoDesc& Desc) override;
	[[nodiscard]] FGPUDrivenIndirectRadianceStats GetIndirectRadianceStats() const noexcept override;

	// ---- THE SHADER DEBUG VIEW (`EGPUDrivenDebugViewType`) ----------------------------------------
	void SetDebugView(EGPUDrivenDebugViewType View) override;
	[[nodiscard]] EGPUDrivenDebugViewType GetDebugView() const noexcept override;

	/// @brief B2b-1: rewrites an ALREADY REGISTERED mesh's vertex window in place (a dynamic mesh).
	///
	/// Declared here because this class is the `IGPUDrivenService` implementation: an override that existed
	/// only on the interface would leave the class abstract. The quantization volume is the range's OWN
	/// frozen `(Min, Extent)`, the codec is `QuantizePosition` / `EncodeOctahedralNormal`, and the upload is
	/// the existing `UploadPoolWindow` -- there is no second quantization formula and no second upload path.
	[[nodiscard]] bool UpdateMeshVertices(std::uint32_t MeshId, std::span<const FVec3> Positions,
		std::span<const FVec3> Normals) override;

	/// @brief B2b / W4: queues ONE mesh's GPU-skinned vertices for this frame's `GPUDriven.PackSkinnedPool`
	///        compute pass (zero blocking upload, zero synchronisation -- see the interface).
	///
	/// Declared here because this class is the `IGPUDrivenService` implementation: an override that existed
	/// only on the interface would leave the class abstract. The enqueue validates EVERYTHING it can (a live
	/// range, a matching vertex count, a valid buffer) and then appends to the frame-local
	/// `PendingSkinnedPacks` queue; the pass itself is recorded by `SetupPassesForFrame`, immediately after
	/// the `Prepare` stage hooks and before any view culls or draws.
	[[nodiscard]] bool EnqueueSkinnedPoolPack(std::uint32_t MeshId,
		FRHIBufferHandle SkinnedVertexBuffer, std::uint32_t VertexCount) override;

	/// @brief Creates (once) the decal pipeline for ONE `(color format, csm armed, local lights armed,
	///        blend recipe)` quadruple. `bModulate` selects UE's `BLEND_Modulate` PSO.
	[[nodiscard]] bool EnsureDecalPipeline(ERHIFormat ColorFormat, bool bCsmShadow, bool bLocalLights,
		bool bModulate);
	[[nodiscard]] FRHIPipelineHandle FindDecalPipeline(ERHIFormat ColorFormat, bool bCsmShadow,
		bool bLocalLights, bool bModulate) const noexcept;

	/// @brief Records `GPUDriven.DeferredDecals` for the main colour view (no-op with no decals).
	[[nodiscard]] FTaskHandle AddDecalPass(IRDGBuilder& RDG, FTaskHandle Dependency);

	/// @brief Returns every GPU object the decal pass owns (buffers, bindless slots, pipelines).
	void ReleaseDecalResources(IRHI& Device);

	/// @brief One entry of the decal pipeline cache (`8` variants x however many colour formats a frame uses).
	struct FDecalPipelineEntry
	{
		ERHIFormat        ColorFormat  = ERHIFormat::Unknown;
		bool              bCsmShadow   = false;
		bool              bLocalLights = false;
		bool              bModulate    = false;
		FRHIPipelineHandle Pipeline{};
	};

	// -- Virtual-geometry streaming (P3.5b) -----------------------------------------------
	void SetGeometryPoolBudgetBytes(std::uint64_t MaxBytes) override;
	FGPUDrivenNanoMeshHandle RegisterStreamingNanoMesh(const FNanoMeshAsset& RootAndMeta,
		std::string_view VirtualPath) override;
	[[nodiscard]] FGPUDrivenStreamingStats GetStreamingStats() const noexcept override;

	/// @brief Rebuilds `FGPUDrivenGeometry`-shaped value: every LIVE pool stream + the shared index buffer.
	///
	/// Position / Normal / UV0 always; Tangent / Color only once a registration carried one (the lazy
	/// extension-stream policy: a pool that never sees a tangent reports 3 streams and uploaded 0 extra
	/// bytes, which is what keeps P1.2's exact byte-count assertion green).
	[[nodiscard]] FMeshGeometry BuildPoolGeometry() const noexcept;

	/// @brief Emits one `GPUDriven.Draw` pass. Both two-phase draws are the same call, `bClear` apart.
	///
	/// @return The pass's task handle, so the caller can chain the depth / HZB / Phase-2 passes AFTER the
	///         first draw (an unparented chain reads a pyramid the frame never ordered against the draw).
	/// @param ViewBlock The view uniform block uploaded for this pass, so the draw never re-derives it.
	/// @param Pipeline  The PSO this draw uses (derived from `Geometry` + `Variant.Axes`).
	/// @param BlendPipeline The SAME axes with `BlendMode == Alpha`: the TRANSLUCENT bucket's PSO
	///        (hardware `SrcAlpha / OneMinusSrcAlpha`, `bDepthWrite == false`). An invalid handle means "no
	///        blend PSO could be compiled" and the bucket then falls back to `Pipeline` (the pre-fix
	///        behaviour) instead of disappearing; a DEPTH-ONLY pass ignores the handle entirely and skips every
	///        blended bucket, so a glass pane never occludes the sun.
	/// @param AdditivePipeline The SAME axes with `BlendMode == Additive`: the ADDITIVE bucket's PSO
	///        (`SrcAlpha / One`). Gap #1 / 1.1.
	/// @param PremultipliedPipeline The SAME axes with `BlendMode == Premultiplied`: the
	///        PREMULTIPLIED-ALPHA bucket's PSO (`One / OneMinusSrcAlpha`). Gap #1 / 1.1.
	/// @param Geometry  The pool snapshot the factory derives the vertex bindings from.
	/// @param Factory   The vertex factory that binds the streams (never `nullptr`; the caller owns it).
	/// @param Variant   THE resolved variant (M2-A / F4a): its `Axes` decide WHICH descriptors this pass
	///        binds and its `Layout` decides WHERE. `Axes.Pass` also decides the factory pass type (and
	///        whether there is a colour attachment at all), which is why neither is a separate parameter --
	///        two spellings of "this pass is depth-only" is exactly what this batch removes.
	FTaskHandle AddDrawPass(IRDGBuilder& Rdg, FRDGTextureHandle Color, FRDGTextureHandle Depth,
		FRDGBufferHandle Scene, FRDGBufferHandle MeshRangesGraph, FRDGBufferHandle Commands,
		FRDGBufferHandle Count, FTaskHandle Dependency, const FGPUDrivenDrawPush& DrawPush,
		const FGPUDrivenCullView& ViewBlock, FRHIExtent2D Extent, bool bClear, std::string_view Name,
		FRHIPipelineHandle Pipeline, FRHIPipelineHandle BlendPipeline, FRHIPipelineHandle AdditivePipeline,
		FRHIPipelineHandle PremultipliedPipeline, const FMeshGeometry& Geometry,
		const IVertexFactory* Factory, const FGpuDrivenDrawResolution& Variant,
		const FGPUDrivenPassOptions& Options,
		FRHITextureHandle ShadowAtlas = {}, FRHIBufferHandle ShadowBlock = {},
		FRHIBufferHandle EnvironmentBlock = {}, FRHIBufferHandle LocalLights = {},
		FRDGTextureHandle ShadowAtlasGraph = {}, FRHIBufferHandle LightGrid = {},
		const FGPUDrivenSurfaceCacheGiBinding& Gi = {},
		const FGPUDrivenVirtualShadowMapBinding& Vsm = {}, FTaskHandle ExtraDependency = {},
		const FGPUDrivenVoxelSdfBinding& VoxelSdf = {});

	/// @brief The whole post-draw occlusion chain for view 0: depth->RGBA8, the HZB levels, the Phase-2
	///        re-test of the deferred queue, and the second draw that appends what it recovers.
	///
	/// One METHOD instead of an inline block: it has to sit inside a four-deep loop nest, and adding passes
	/// there by text insertion is how the Phase-2 wiring was silently lost twice.
	/// @param Draw1Task The first draw's task: the depth conversion must observe THAT draw's writes, and
	///                  every level of the chain hangs off the level before it.
	/// @param PreviousHzbGraph The pyramid Phase 1 sampled (its `OccluderGraph`): Phase 2 re-derives the
	///                  deferred set as "occluded by this one, not occluded by the current one".
	/// @return The SECOND colour draw's task handle, i.e. the LAST pass this frame that writes `Color`
	///         before the decal composite -- or an invalid handle when the chain (and with it the second
	///         draw) was not recorded.
	///
	/// @note The return value is the handle rather than a `bool` because it is a REAL ordering input: the
	///       decal pass composites ON TOP of whatever wrote `Color` last, so it has to depend on this task
	///       and not on `Draw1Task`. The two draws both claim `Color` as a writer, and a ledger that orders
	///       read-after-write (which is what the RDG's claim tracking provides) does not by itself order
	///       write-after-write; a decal pass sequenced before the Phase-2 draw would be silently overwritten
	///       by it -- "the decals are drawn but the frame shows none of them", for the second time.
	FTaskHandle AddOcclusionChainAndPhase2(IRDGBuilder& RDG, FRDGTextureHandle Color, FRDGTextureHandle Depth,
		FRDGBufferHandle Scene, FRDGBufferHandle MeshRangesGraph, FRDGBufferHandle Commands,
		FRDGBufferHandle Count, FTaskHandle Draw1Task, FRDGTextureHandle PreviousHzbGraph,
		const FGPUDrivenDrawPush& DrawPush, FRHIExtent2D Extent, const FGPUDrivenCullView& ViewBlock,
		std::uint32_t ViewIndex, std::size_t Slot, std::size_t ChainParity, bool bChainReady,
		std::string_view SecondDrawName, FRHIPipelineHandle Pipeline, FRHIPipelineHandle BlendPipeline,
		FRHIPipelineHandle AdditivePipeline, FRHIPipelineHandle PremultipliedPipeline,
		const FMeshGeometry& Geometry, const IVertexFactory* Factory,
		const FGpuDrivenDrawResolution& Variant, const FGPUDrivenPassOptions& Options,
		FRHITextureHandle ShadowAtlas = {},
		FRHIBufferHandle ShadowBlock = {}, FRHIBufferHandle EnvironmentBlock = {},
		FRHIBufferHandle LocalLights = {}, FRDGTextureHandle ShadowAtlasGraph = {},
		FRHIBufferHandle LightGrid = {}, const FGPUDrivenSurfaceCacheGiBinding& Gi = {},
		const FGPUDrivenVirtualShadowMapBinding& Vsm = {},
		const FGPUDrivenVoxelSdfBinding& VoxelSdf = {});

	/// @brief Calls the registered `IGPUDrivenStageHook::OnStageRecord` hooks of ONE stage, in the order
	///        they were registered to it.
	///
	/// The stage machine's only per-stage entry point: every one of the seven stages goes through here, so
	/// a hook's "am I called?" answer is the payload the plugin really produced and not a private copy.
	void RecordStageHooks(IRDGBuilder& RDG, EGPUDrivenStageType Stage,
		const FGPUDrivenFramePayload& Payload);

	/// @brief Creates (or re-creates on an extent change) the double-buffered depth mirror + pyramid.
	bool EnsureHzbChain(std::uint32_t Width, std::uint32_t Height);

	/// @brief Creates the depth->RGBA8 and HZB compute pipelines (idempotent).
	bool EnsureHzbPipelines();

	// ---- IGPUDrivenHzbProbe --------------------------------------------------------------
	/// @brief Builds the HZB chain from `Source` and reads every level back (blocking; debug only).
	bool BuildAndRead(FRHITextureHandle Source, std::uint32_t SourceWidth,
		std::uint32_t SourceHeight, std::uint32_t LevelCount,
		std::vector<std::vector<std::byte>>& OutLevels) override;
	void SetOcclusionSource(FRHITextureHandle HzbTexture, bool bEnabled) override;
	bool ConvertDepthAndRead(FRHITextureHandle Depth, std::uint32_t Width,
		std::uint32_t Height, std::vector<std::byte>& OutRgba8) override;
	[[nodiscard]] bool GetBuiltLevel(std::uint32_t Level, FRHITextureHandle& OutTexture,
		std::uint32_t& OutWidth, std::uint32_t& OutHeight) const noexcept override;

	// -- Called by the draw feature --------------------------------------------------------
	bool EnsureGpuResources(IRenderService& InRender, IRHI& InRHI);
	void ReleaseGpuResources(IRHI& InRHI);
	void SetupPassesForFrame(IRDGBuilder& RDG, const FFrameAdvance& Adv);

private:
	friend class FGPUDrivenDrawFeature;

	/// @brief Grows the four CPU-side pool arrays and re-creates the GPU buffers when needed.
	bool EnsurePoolCapacity(std::size_t RequiredVertices, std::size_t RequiredIndices);

	/// @brief Pushes the whole CPU pool to the GPU (`UploadBuffer`, frame boundary only).
	bool UploadPool();

	/// @brief Pushes ONE window of the pool (the append path: bytes proportional to the new mesh only).
	bool UploadPoolWindow(std::size_t VertexOffset, std::size_t VertexCount, std::size_t IndexOffset,
		std::size_t IndexCount);

	/// @brief Sub-allocates one vertex + one index window, growing (and re-uploading) the pool once on a miss.
	///
	/// Shared by `RegisterMesh` and `RegisterNanoMesh` so a NanoMesh's whole vertex / index stream really is
	/// ONE window with the same growth / retry rule a traditional mesh uses. On success the caller OWNS both
	/// windows and must hand them back to the allocators.
	[[nodiscard]] bool AcquirePoolWindow(std::size_t VertexCount, std::size_t IndexCount,
		std::size_t& OutVertexBase, std::size_t& OutIndexBase);

	/// @brief Finds a CONTIGUOUS run of `Count` dead range slots (or the append point when none is free).
	///
	/// A NanoMesh owns `ClusterCount` adjacent range slots, so `MeshId == FirstRangeId + ClusterIndex` is the
	/// cluster's range. The scan returns the first hole run that fits (so a register / unregister cycle
	/// reuses its OWN slots instead of growing the table forever), and otherwise the current end -- which is
	/// contiguous by definition. `false` when neither fits inside `MaxMeshRanges`.
	[[nodiscard]] bool FindRangeRun(std::uint32_t Count, std::uint32_t& OutFirstRangeId) const noexcept;

	/// @brief The CPU twin of the shaders' `PassesClusterLodCut`, kept as an offline reference oracle.
	[[nodiscard]] static bool PassesClusterLodCutCpu(const FGPUDrivenInstanceGpu& Instance,
		const FGPUDrivenMeshRangeGpu& Range, const FGPUDrivenCullView& View) noexcept;

	/// @brief Creates one instance buffer per ring slot (`Storage | TransferDst`).
	bool CreateSlotBuffers(std::size_t SlotCount);

	/// @brief Converts one descriptor to the GPU mirror (`MeshId` folded to a range index or the sentinel).
	[[nodiscard]] FGPUDrivenInstanceGpu MakeInstanceGpu(const FGPUDrivenInstanceDesc& Source) const noexcept;

	/// @brief Packs this frame's scatter batch from the full-rebuild flag / pending updates.
	/// @param bForceFull Scatter the WHOLE table even when only deltas are pending (a slot whose scene was
	///                   never filled, or a just-published table).
	void BuildScatterBatch(bool bForceFull);

	void ReleaseSlotBuffers();

	/// @brief `true` when at least one range and one instance are published (nothing to draw otherwise).
	[[nodiscard]] bool HasWork() const noexcept;

	/// @brief Compiles the cull / draw shaders and creates both pipelines (needs `IRenderService` up).
	bool CreatePipelines();

	/// @brief Creates (or reuses) the DRAW pipeline for one `(formats, axes, factory)` contract.
	///
	/// Keyed by the FULL input contract, not only the attachment formats: a depth-only pass and a
	/// multi-stream pass against the SAME targets must never share a handle (their vertex layouts and
	/// shader variants differ), and neither may a custom factory's layout. The PSO itself stays cached by
	/// the renderer, so a repeated frame is a cache hit with no shader work.
	///
	/// The whole variant is `Axes` (M2-A / F4a): this function derives the factory pass type, the stream
	/// mask, the PSO key's `PackedVariantAxes`, the descriptor-set counts, the two stage sources and the
	/// compiled blend / depth state from ONE `ResolveGpuDrivenDrawVariant` call -- never from a bit test.
	bool EnsureDrawPipeline(const FMeshGeometry& Geometry, ERHIFormat ColorFormat,
		ERHIFormat DepthFormat, const FGpuDrivenDrawAxes& Axes);

	/// @brief The cached PSO for exactly this input contract, or an invalid handle.
	[[nodiscard]] FRHIPipelineHandle FindDrawPipeline(ERHIFormat ColorFormat,
		ERHIFormat DepthFormat, const FGpuDrivenDrawAxes& Axes) const noexcept;

	/// @brief The stream-mask bits `MakeVertexStreamsType` folds into the `VertexStreams` axis.
	[[nodiscard]] static std::uint32_t MakeStreamMask(const FMeshGeometry& Geometry) noexcept
	{
		std::uint32_t Mask = 0;
		if (Geometry.FindElement(EVertexAttributeType::Tangent) != nullptr)
		{
			Mask |= KStreamMaskTangent;
		}
		if (Geometry.FindElement(EVertexAttributeType::Color) != nullptr)
		{
			Mask |= KStreamMaskColor;
		}
		return Mask;
	}

	/// @brief Lazily creates the auxiliary slot buffers `SlotMask` asks for and back-fills every resident
	///        vertex of each new slot with that slot's neutral default (`GetGpuDrivenAuxSlotDefault`).
	///
	/// The lazy half is a hard requirement: until the first registration that carries a slot the pool
	/// allocates nothing and uploads nothing for it, so a scene that never uses the slot layer pays ZERO
	/// bytes -- which is what keeps P1.2's exact `272 B per cube` assertion true. The back-fill half is the
	/// other requirement: enabling a slot must not change what an already-registered mesh renders.
	///
	/// `SlotMask` is expected to be already restricted to `KGPUDrivenBindableAuxSlotMask`; a bit outside it
	/// (a slot the vertex interface cannot expose yet) is IGNORED here rather than turned into a buffer
	/// nothing ever binds.
	bool EnableAuxSlots(std::uint32_t SlotMask);

	/// @brief Pushes the mesh range table to the GPU (called after a successful `RegisterMesh`).
	bool UploadMeshRanges();

	/// @brief Destroys the pipelines, the shader blobs and the range buffer.
	void ReleasePipelineResources();

	IRenderService* Render = nullptr;
	IRHI*           RHI    = nullptr;

	FGPUDrivenDrawFeature Feature;

	// -- Configuration / lifetime ---------------------------------------------------------
	std::uint32_t MaxInstances  = 0;
	std::uint32_t MaxMeshRanges = 0;
	std::size_t   SlotCount     = 0;
	bool          bResourcesReady   = false;
	bool          bIndirectSupported = false;

	// -- The mega pool (CPU mirror + the shared GPU buffers) -----------------------------
	//
	// THREE quantized streams every mesh has (Position / Normal / UV0) plus the FOUR generic auxiliary
	// `Float4` streams (`AuxSlot0..3`, bound at `location = 3..6`). The slot layer is allocated and uploaded
	// LAZILY -- only once a registration carries the slot -- so a pool that never uses it pays 0 B of memory
	// and 0 B of upload, which is exactly the shape P1.2's byte counter asserts.
	std::vector<FGPUDrivenQuantizedPosition> PoolPositions;
	std::vector<FGPUDrivenQuantizedNormal>   PoolNormals;
	std::vector<std::uint32_t>               PoolUV0;   ///< packed UNORM16 x2

	/// @brief The FOUR generic auxiliary slot mirrors: `16 B per vertex`, EMPTY until the slot is enabled.
	std::array<std::vector<FVec4>, KGPUDrivenMaxAuxSlots> PoolAuxSlots;
	std::vector<std::uint32_t>               PoolIndices;
	std::vector<FGPUDrivenMeshRangeGpu> Ranges;

	/// @brief `true` for a range that still owns its pool window (`UnregisterMesh` clears it).
	std::vector<bool> RangeLive;

	/// @brief Vertex / index element counts per range, so `UnregisterMesh` can return the exact windows.
	///
	/// A NanoMesh CLUSTER range carries `0` here: its vertices belong to the asset's ONE shared window, which
	/// only `UnregisterNanoMesh` hands back. `UnregisterMesh` reads that `0` as "nothing of my own to free"
	/// instead of returning a slice of a window another range still points into.
	std::vector<std::uint32_t> RangeVertexCount;

	/// @brief One `RegisterNanoMesh` allocation: the shared window plus the contiguous range run it owns.
	struct FNanoMeshAllocation
	{
		std::uint32_t FirstRangeId = KGPUDrivenInvalidMeshId;
		std::uint32_t ClusterCount = 0;

		/// @brief The ONE vertex window every cluster of this asset indexes into.
		std::uint32_t VertexBase  = 0;
		std::uint32_t VertexCount = 0;

		/// @brief The ONE index window; `Cluster.FirstIndex` is relative to `IndexBase`.
		std::uint32_t IndexBase  = 0;
		std::uint32_t IndexCount = 0;

		/// @brief `false` once `UnregisterNanoMesh` returned the window (the slot is recyclable).
		bool bLive = false;

		/// @brief W3-4 / NM-02: this asset's slot in the resident node pool (`KGPUDrivenInvalidMeshId` when the
		///        asset carries no node table).
		std::uint32_t HierarchySlot = KGPUDrivenInvalidMeshId;
	};

	/// @brief Live NanoMesh allocations (scanned by `UnregisterNanoMesh`, which makes it idempotent).
	std::vector<FNanoMeshAllocation> NanoMeshAllocations;

	/// @brief The Cluster-LOD normalized screen-space error budget (`FGPUDrivenCullView::CameraPos.w`).
	///
	/// `0.005` (half a percent of the screen) is the documented default of the ABI: dense enough that a
	/// cluster swap is invisible at 1080p, and it is the value `RHIDemo` restores before its remaining
	/// assertions run. `SetLodErrorThreshold` clamps every published value into `[1e-5, 1]`.
	float LodErrorThreshold = 0.005f;

	/// @brief Sub-allocators over the two flat streams (see `FMegaPoolAllocator`).
	FMegaPoolAllocator VertexAllocator;
	FMegaPoolAllocator IndexAllocator;

	/// @brief Total bytes this pool has ever pushed to the GPU (the P1.2 "delta, not whole pool" probe).
	std::uint64_t UploadedBytesTotal = 0;

	FRHIBufferHandle PositionBuffer{};
	FRHIBufferHandle NormalBuffer{};
	FRHIBufferHandle UVBuffer{};
	FRHIBufferHandle IndexBuffer{};

	// -- Visibility Buffer (the Nanite terminal form: rasterize TWO integers, shade ONCE) ----
	/// @brief Per-view `R32G32_UInt` visibility targets (`ColorAttachment | Sampled | Storage`).
	///
	/// `LiveVisibilityBufferMask` is what `GetVisibilityTexture` answers from, so a caller can never be handed
	/// a texture from a view that is not in the mode. Both die with the device in `ReleaseGpuResources`.
	std::array<FRHITextureHandle, KGPUDrivenMaxViews> VisBufferTextures{};

	/// @brief The extent each view's visibility target was created for (`0` = not created yet).
	std::array<std::uint32_t, KGPUDrivenMaxViews> VisBufferWidths{};
	std::array<std::uint32_t, KGPUDrivenMaxViews> VisBufferHeights{};

	/// @brief NM-16a: the `uResolve.uParams.z` range count each view's LAST resolve pass was given.
	std::array<std::uint32_t, KGPUDrivenMaxViews> LastResolveRangeCounts{};

	/// @brief Pass 1's PSOs: keyed by the attachment formats (the shade contract is fixed per mode).
	struct FVisBufferPipelineEntry
	{
		ERHIFormat       DepthFormat = ERHIFormat::Unknown;
		FRHIPipelineHandle Pipeline{};
	};
	std::vector<FVisBufferPipelineEntry> VisBufferPipelines;

	/// @brief Pass 2's PSOs: keyed by the destination colour format.
	struct FVisResolvePipelineEntry
	{
		ERHIFormat       ColorFormat = ERHIFormat::Unknown;
		FRHIPipelineHandle Pipeline{};
	};
	std::vector<FVisResolvePipelineEntry> VisResolvePipelines;

	/// @brief Per-view, per-slot resolve uniform block (persistently mapped, like the cull view).
	std::array<std::array<FRHIBufferHandle, KGPUDrivenRingSlots>, KGPUDrivenMaxViews> VisResolveBuffers{};

	/// @brief The COMBINED 16 B vertex stream the resolve reads (position + normal + UV0 in one SSBO).
	///
	/// Created lazily the first frame a view asks for the visibility mode, sized to the pool's vertex
	/// capacity and re-created when the pool grows. A process that never uses the mode pays zero bytes.
	FRHIBufferHandle VisVertexBuffer{};
	std::uint32_t    VisVertexCapacity = 0;

	/// @brief The IDENTITY index buffer the visibility pass draws with (`identity[i] == i`).
	///
	/// The pass needs `gl_PrimitiveID`, which Vulkan only allows with the `geometryShader` feature enabled
	/// (SPIR-V 1.3 declares the `Geometry` capability for it). Rather than depend on a device feature the RHI
	/// does not enable, the pass draws through an identity index buffer and derives the triangle index from
	/// `gl_VertexIndex` -- `corner = gl_VertexIndex - (VertexBase + FirstIndex)`, exactly the rasterizer's own
	/// ordering, with no extra capability. The real index pool is then read as an SSBO, which is the same
	/// software vertex pull a modern visibility pass performs anyway.
	FRHIBufferHandle IdentityIndexBuffer{};
	std::uint32_t    IdentityIndexCapacity = 0;

	/// @brief Creates / grows the two streams above and fills them from the pool mirrors.
	bool EnsureVisibilityStreams();

	std::vector<std::uint32_t> VisBufferVertexSpirv;
	std::vector<std::uint32_t> VisBufferFragmentSpirv;
	std::vector<std::uint32_t> VisResolveVertexSpirv;
	std::vector<std::uint32_t> VisResolveFragmentSpirv;

	/// @brief `true` when this device really executes the two-pass visibility pipeline.
	[[nodiscard]] bool IsVisibilityBufferSupported() const noexcept;

	/// @brief Creates (or re-creates on an extent change) ONE view's visibility target.
	bool EnsureVisibilityTargets(std::uint32_t Width, std::uint32_t Height, std::uint32_t ViewIndex);

	/// @brief Compiles/creates Pass 1's PSO for `DepthFormat` (idempotent).
	bool EnsureVisBufferPipeline(ERHIFormat DepthFormat);
	[[nodiscard]] FRHIPipelineHandle FindVisBufferPipeline(ERHIFormat DepthFormat) const noexcept;

	/// @brief Compiles/creates Pass 2's PSO for `ColorFormat` (idempotent).
	bool EnsureVisResolvePipeline(ERHIFormat ColorFormat);
	[[nodiscard]] FRHIPipelineHandle FindVisResolvePipeline(ERHIFormat ColorFormat) const noexcept;

	/// @brief Records Pass 1: ONE `DrawIndexedIndirectCount` per bucket into the visibility target + depth.
	FTaskHandle AddVisBufferPass(IRDGBuilder& RDG, FRDGTextureHandle VisTexture, FRDGTextureHandle Depth,
		FRDGBufferHandle Scene, FRDGBufferHandle MeshRangesGraph, FRDGBufferHandle Commands,
		FRDGBufferHandle Count, FTaskHandle Dependency, const FGPUDrivenDrawPush& DrawPush,
		FRHIExtent2D Extent, bool bClear, std::string_view Name, FRHIPipelineHandle Pipeline,
		const FMeshGeometry& Geometry, const IVertexFactory* Factory,
		std::uint32_t BucketCapacity);

	/// @brief Records Pass 2: the full-screen triangle that reads the visibility target and writes `Color`.
	FTaskHandle AddVisResolvePass(IRDGBuilder& RDG, FRDGTextureHandle VisTexture, FRDGTextureHandle Color,
		FRDGBufferHandle Scene, FTaskHandle Dependency, const FGPUDrivenVisResolveView& ResolveView,
		FRHIExtent2D Extent, std::size_t Slot, std::uint32_t ViewIndex, bool bClear,
		std::string_view Name, FRHIPipelineHandle Pipeline);

	// -- The virtual-geometry page pool (P3.5b) ---------------------------------------------
	/// @brief One page's residency record (the GPU ranges are derived from it, never the other way round).
	struct FStreamingPage
	{
		std::uint32_t PageIndex    = 0;
		std::uint32_t FirstCluster = 0; ///< Offset into the asset's cluster / range run.
		std::uint32_t ClusterCount = 0;
		std::uint32_t FirstIndex   = 0; ///< Offset of this page's index run inside the ASSET's index array.
		std::uint32_t FirstVertex  = 0; ///< Asset-global vertex span of this page.
		std::uint32_t VertexCount  = 0;
		std::uint32_t VertexBase   = 0; ///< Pool window (valid only while resident).
		std::uint32_t IndexBase    = 0;
		std::uint32_t IndexCount   = 0;
		std::uint64_t FileOffset   = 0;
		std::uint64_t ByteSize     = 0;
		std::uint64_t PoolBytes    = 0; ///< What this page costs the budget while resident.
		std::uint64_t LastUsedFrame = 0;
		bool          bResident    = false;
		bool          bIsRootPage  = false;

		// ── W0.3: the NanoMesh payload VERSION this page is written in (APPENDED, `2` == legacy) ────
		//
		// `2` (the default) is the historical form: `ByteSize` bytes at `FileOffset` are a bare u32 index
		// list and the vertices come from the asset's GLOBAL float streams. `3` is the compressed,
		// SELF-CONTAINED `"NMPG"` block: `DiskBytes` bytes at `FileOffset` carry the page's own quantized
		// page-local vertices AND its compressed indices, decoded by `DecodeNanoMeshPageV3`, and
		// `GpuBytes` is the encoder's own estimate of what installing it costs. A v2 page leaves both
		// size fields at `0`, which is why `IsCompressedPage` requires BOTH the version and the size.
		std::uint32_t PayloadVersion = 2;
		std::uint64_t DiskBytes      = 0;
		std::uint64_t GpuBytes       = 0;
	};

	/// @brief `true` when this page's payload is the compressed, self-contained v3 block.
	[[nodiscard]] static bool IsCompressedPage(const FStreamingPage& Page) noexcept
	{
		// `3` is `NanoMeshPageDecodeDetail::KNanoMeshPageVersionV3`; spelled as the payload's version number
		// because this header deliberately names no NanoMesh detail symbol (the decode itself does).
		return Page.PayloadVersion >= 3u && Page.DiskBytes > 0u;
	}

	/// @brief The exact byte count ONE page's payload occupies on disk (v3: `DiskBytes`, v2: `ByteSize`).
	///
	/// This is THE number a `VFS::ReadFileRange` / an asynchronous prefetch must ask for: asking for a v2
	/// `ByteSize` on a v3 page would read a prefix of the block (and a decode would fail loudly), while
	/// asking for `DiskBytes` on a v2 page would read past the index run.
	[[nodiscard]] static std::uint64_t PageReadBytes(const FStreamingPage& Page) noexcept
	{
		return IsCompressedPage(Page) ? Page.DiskBytes : Page.ByteSize;
	}

	/// @brief The bytes a v2 page of this shape would have cost on disk (the compression baseline).
	///
	/// A v2 page's payload is `ByteSize` index bytes PLUS the full uncompressed vertex streams it addresses
	/// (`FirstVertex`/`VertexCount` of position 12 B + normal 12 B + UV0 8 B), which is exactly what a v3
	/// page replaces with its quantized block -- so the difference is the honest "bytes saved" number the
	/// statistics report. The 12/12/8 are not literals here: they are `sizeof(FVec3)` / `sizeof(FVec2)`,
	/// i.e. the element types of `FNanoMeshAsset::Positions` / `Normals` / `UV0` themselves.
	[[nodiscard]] static std::uint64_t LegacyPageDiskBytes(const FStreamingPage& Page) noexcept
	{
		constexpr std::uint64_t KLegacyVertexBytes =
			static_cast<std::uint64_t>(2u * sizeof(FVec3) + sizeof(FVec2));
		static_assert(sizeof(FVec3) == 12u && sizeof(FVec2) == 8u,
			"a v2 vertex is the asset's global float streams: `Positions` + `Normals` (`FVec3`, 12 B each) "
			"and `UV0` (`FVec2`, 8 B) -- 32 B, which is what the compression baseline assumes");
		return Page.ByteSize + static_cast<std::uint64_t>(Page.VertexCount) * KLegacyVertexBytes;
	}

	/// @brief One `RegisterStreamingNanoMesh` asset: the CPU mirror, its plan and its residency.
	struct FStreamingAsset
	{
		FNanoMeshAsset              Meta; ///< positions / normals / UV0 / clusters (the quantization source)
		std::string                 VirtualPath;
		FGPUDrivenNanoMeshHandle    Handle{};
		std::uint32_t               AssetId = 0; ///< The 8-bit id packed into `Flags` for the feedback kernel.
		FVec3                       MeshMin{};
		FVec3                       MeshExtent{};
		std::vector<FStreamingPage> Pages;
		std::uint64_t               LastUsedFrame = 0;
		bool                        bLive = false;

		// -- W3-4 / NM-04 + NM-05: the two O(1) accelerators built ONCE at registration ------------
		//
		// Built by `RegisterStreamingNanoMesh` from the page table and NEVER rebuilt (a page table is
		// immutable for the life of an asset), which is what turns the per-frame residency scan from
		// `O(Clusters x Pages)` into one array index.
		GPUDrivenStreaming::FClusterToPageMap  ClusterToPage;

		/// @brief Per page: the page that must be resident BEFORE it (`Priority + 1` closure).
		GPUDrivenStreaming::FPageParentClosure PageParentClosure;

		/// @brief W3-4 / NM-02: this asset's slot in the resident node pool (`KGPUDrivenInvalidMeshId` when
		///        the asset carries no node table). It is released by `UnregisterNanoMesh`.
		std::uint32_t HierarchySlot = KGPUDrivenInvalidMeshId;
	};

	std::vector<FStreamingAsset> StreamingAssets;
	std::uint64_t                StreamingPoolBudgetBytes = 64ull * 1024ull * 1024ull;
	std::uint64_t                StreamingPoolUsedBytes   = 0;
	FGPUDrivenStreamingStats     StreamingStats{};
	std::array<FRHIBufferHandle, KGPUDrivenRingSlots> StreamingFeedbackBuffers{};
	std::uint64_t                StreamingFeedbackCapacityBytes = 0;
	FRHIComputePipelineHandle    StreamingFeedbackPipeline{};
	std::vector<std::uint32_t>   StreamingFeedbackSpirv;

	// -- W3-4 / NM-04 + NM-05: the shared streaming machinery, ONE instance per module ------------
	//
	// These four live on the MODULE (not per asset) because they are per FRAME: one request fold, one
	// ordered install plan, one read queue and one dirty-range list describe the whole pump's work for this
	// frame. Keeping them here is also what makes "no allocation in the steady state" true -- each is
	// cleared and refilled in place.

	/// @brief Raw feedback hits folded into unique page requests (dedupe + strongest-priority-wins).
	GPUDrivenStreaming::FStreamingRequestFold StreamFold;

	/// @brief The batch's ordered residency changes (`ALL uninstalls before ANY install`).
	GPUDrivenStreaming::FStreamingInstallPlan StreamPlan;

	/// @brief In-flight `ReadFileRange` jobs (one host task each; synchronous when no task system is set).
	GPUDrivenStreaming::FStreamingReadQueue StreamReads;

	/// @brief The range records this frame's residency change really dirtied (a DELTA upload window).
	GPUDrivenStreaming::FDirtyRangeList StreamDirtyRanges;

	/// @brief The consumption order of `StreamFold` (strongest priority first), reused across frames.
	std::vector<std::uint32_t> StreamFoldOrder;

	/// @brief Monotone bytes of range records re-uploaded by residency changes (`Wave3Stats`).
	///
	/// It is a DELTA total, not a per-frame value: the acceptance gate is "a page change must not re-upload
	/// the whole table", and a cumulative figure makes that comparison possible after any number of frames.
	std::uint64_t Wave3DirtyRangeBytes = 0u;

	/// @brief Monotone `Cluster -> Page` lookups served from the O(1) map (`NM-05`'s observable).
	std::uint32_t Wave3PageMapHits = 0u;

	/// @brief The streaming batch's per-frame observables (published through `FGPUDrivenWave3Stats`).
	std::uint32_t Wave3StreamRequestsMerged  = 0u;
	std::uint32_t Wave3StreamReadJobsQueued  = 0u;
	std::uint32_t Wave3StreamReadJobsDone    = 0u;
	std::uint32_t Wave3StreamInstallBatches  = 0u;
	std::uint32_t Wave3StreamInstalls        = 0u;
	std::uint32_t Wave3StreamUninstalls      = 0u;

	/// @brief How many pages one frame may stream in (the upload budget).
	std::uint32_t StreamingPagesPerFrame = 4;

	/// @brief `true` once at least one streaming asset is registered (the feedback pass then records).
	[[nodiscard]] bool HasStreamingWork() const noexcept;

	/// @brief Recomputes `StreamingStats` from the live residency table (never blocks, never touches the GPU).
	void RefreshStreamingStats() noexcept;

	/// @brief The page index that owns cluster `ClusterIndex` of `Asset` (`0xFFFFFFFFu` when none).
	///
	/// W3-4 / NM-05: O(1). The previous implementation scanned the whole page table for EVERY cluster AND for
	/// every member of every cluster's generating group, i.e. `O(Clusters x Groups x Pages)` on the frame
	/// thread. `FClusterToPageMap` is built once at registration, so this is one array index now.
	[[nodiscard]] static std::uint32_t FindPageOfCluster(const FStreamingAsset& Asset,
		std::uint32_t ClusterIndex) noexcept
	{
		return Asset.ClusterToPage.Find(ClusterIndex);
	}

	/// @brief Compiles the feedback kernel and creates this slot's `GpuToCpu` feedback buffer (idempotent).
	bool EnsureStreamingResources(std::size_t Slot);

	/// @brief Reads this slot's feedback WITHOUT blocking, streams pages in under the budget, evicts LRU.
	///
	/// W3-4 / NM-04 + NM-05: the pump is now a five-stage batch --
	///   1. the raw feedback hits are FOLDED (dedupe + priority + parent closure) instead of scanned twice;
	///   2. each unique page becomes a read (async via the host task system, inline otherwise);
	///   3. the finished reads become an INSTALL PLAN, which applies EVERY uninstall before ANY install and
	///      folds a repeated page to its last writer;
	///   4. only the range records the plan really touched are re-uploaded (`FDirtyRangeList`);
	///   5. every stage's counters land in `FGPUDrivenWave3Stats`, so the acceptance run can attribute a
	///      regression to a stage instead of a frame time.
	void PumpStreaming(std::size_t Slot);

	/// @brief Streams ONE page in (allocates its pool window, quantizes it, uploads it, clears its flags).
	///
	/// @param Prefetched The page's index bytes when an asynchronous read already produced them. An EMPTY
	///                   span means "read it yourself", which is the inline fallback every pre-Wave-3 caller
	///                   (and every process without a task system) still takes.
	bool StreamPageIn(FStreamingAsset& Asset, FStreamingPage& Page,
		std::span<const std::byte> Prefetched = {});

	/// @brief Returns ONE page's window and marks its clusters `NotResident`.
	void EvictPage(FStreamingAsset& Asset, FStreamingPage& Page);

	/// @brief Recomputes `KMeshRangeFlagHasUnresidentChildren` + the residency bits of one asset's ranges.
	void RefreshStreamingRangeFlags(FStreamingAsset& Asset);

	/// @brief Uploads `Count` range records starting at `FirstRangeId` (a delta, never the whole table).
	bool UploadStreamingRanges(std::uint32_t FirstRangeId, std::uint32_t Count);

	/// @brief One record of the CPU's `ReadFileRange` page cache (diagnostics: proves only pages were read).
	std::uint64_t StreamingBytesRead = 0;

	/// @brief The FOUR generic auxiliary slot streams (`Float4` each), index == `AuxSlot0..3`.
	///
	/// Created only by `EnableAuxSlots`, one buffer per slot the pool has really seen a mesh for. A pool
	/// that never carries `AuxSlot{i}` has an INVALID handle there and `AuxSlotActive[i] == false`, so it
	/// pays zero bytes of VRAM and zero bytes of bandwidth for it -- which is what keeps the "a mesh with
	/// three streams costs exactly its three streams" assertion true while the slot layer grows underneath.
	std::array<FRHIBufferHandle, KGPUDrivenMaxAuxSlots> AuxSlotBuffers{};

	/// @brief `true` once `AuxSlotBuffers[i]` exists and `PoolAuxSlots[i]` is back-filled.
	std::array<bool, KGPUDrivenMaxAuxSlots> AuxSlotActive{};

	/// @brief `true` once a registration carried a tangent / colour stream (and the buffer exists).
	bool bTangentStreamActive = false;
	bool bColorStreamActive   = false;

	std::size_t VertexCapacity = 0;
	std::size_t IndexCapacity  = 0;

	// -- The GPU scene --------------------------------------------------------------------
	static constexpr std::size_t KMaxSlots = 16;

	/// @brief The RESIDENT scene the cull pass reads (`GpuOnly`, `Storage|TransferDst`).
	///
	/// It is no longer rebuilt from the CPU every frame: `DeltaBuffers` + `GPUDriven.Scatter` fold changed
	/// rows into it, so a steady-state frame touches only the rows that moved.
	std::array<FRHIBufferHandle, KMaxSlots> SceneBuffers{};

	/// @brief Per-slot scatter input (`CpuToGpu`, mapped): `KScatterEntryBytes` records, `x` = target row.
	std::array<FRHIBufferHandle, KMaxSlots> DeltaBuffers{};

	/// @brief Bytes allocated per `DeltaBuffers` entry (`0` until the first scatter).
	std::uint64_t DeltaCapacityBytes = 0;

	/// @brief This frame's scatter batch, packed on the CPU before the upload pass runs.
	std::vector<FGPUDrivenScatterEntry> DeltaScratch;

	/// @brief The entries actually uploaded this frame (this slot's own batch plus what it had missed).
	std::vector<FGPUDrivenScatterEntry> ScatterUpload;

	/// @brief The last few batches, so a slot that was not the most recent one can CATCH UP.
	///
	/// The GPU scene is per ring slot, but a delta is produced by the frame that emitted it. A slot used
	/// again K frames later would otherwise hold a scene from K frames ago --the stale-scene bug this log
	/// exists to prevent. Each entry is one frame's batch plus the global sequence it produced.
	struct FScatterBatch
	{
		std::uint64_t                     Sequence = 0;
		std::vector<FGPUDrivenScatterEntry> Entries;
	};

	std::deque<FScatterBatch> BatchLog;

	/// @brief The global sequence the scene is at (bumped once per frame that produced a batch).
	std::uint64_t SceneSequence = 0;

	/// @brief Per slot: the sequence that slot's scene has already folded in (`0` = never filled).
	std::array<std::uint64_t, KMaxSlots> SlotSequence{};

	/// @brief Updates published by `UpdateInstances`, applied to the CPU mirror on the next frame.
	std::vector<FGPUDrivenInstanceUpdate> PendingUpdates;

	/// @brief `true` when the CPU mirror was replaced wholesale and every row must be scattered once.
	bool bFullRebuildPending = false;

	/// @brief Per-slot, per-view `uint32` draw counter the cull pass `atomicAdd`s and the draw reads.
	std::array<std::array<FRHIBufferHandle, KMaxSlots>, KGPUDrivenMaxViews> CountBuffers{};

	// -- NM-12: the counter block's host-visible mirror, drained with NO blocking readback --------
	//
	// `CountBuffers` is `GpuOnly` (it is an INDIRECT argument buffer), so `ReadbackBuffer` on it would
	// marshal a staging copy and a fence wait --exactly the stall the "a steady-state frame performs no
	// device readback" gate forbids. The cull pass therefore RECORDS a `vkCmdCopyBuffer` of the whole
	// counter block into a small `GpuToCpu` (persistently mapped) buffer, and the CPU drains that one at a
	// frame boundary with an invalidate + memcpy. The epoch gate below is the completion proof.

	/// @brief Per-(view, slot) `GpuToCpu` mirror of the counter block (`KGPUDrivenCountWordCount` words).
	std::array<std::array<FRHIBufferHandle, KMaxSlots>, KGPUDrivenMaxViews> CountDrainBuffers{};

	/// @brief One view's not-yet-drained counter block.
	struct FCountDrainPending
	{
		std::size_t   Slot  = 0;
		std::uint64_t Epoch = 0; ///< drain only once `IRHI::IsFrameEpochComplete(Epoch)`
		bool          bPending = false;
	};

	/// @brief Per view: the (slot, epoch) the last recorded drain copy belongs to.
	std::array<FCountDrainPending, KGPUDrivenMaxViews> CountDrains{};

	/// @brief The caller's per-bucket capacity pin (`SetBucketCapacityOverride`; `0` = automatic).
	std::uint32_t BucketCapacityOverride = 0;

	/// @brief The AUTOMATIC per-bucket capacity: `MaxInstances` until an observed overflow raises it.
	std::uint32_t AutoBucketCapacity = 0;

	/// @brief Epoch-gated retirement queue for every handle this module REPLACES while frames are in flight.
	///
	/// W0-1: a re-created counter block / visibility target / HZB pyramid is still referenced by the
	/// submission of an earlier ring slot, so it must not be destroyed inline. `Shutdown` flushes the queue
	/// after `WaitIdle`, which is also how "0 pending, 0 leaked handles" is provable.
	FRHIDeferredDestroyQueue DeferredDestroy;

	/// @brief The per-bucket command-window capacity the next frame publishes (`>= 1`).
	[[nodiscard]] std::uint32_t BucketCapacity() const noexcept;

	/// @brief Creates this (view, slot)'s `GpuToCpu` counter mirror (idempotent).
	bool EnsureCountDrain(std::uint32_t ViewIndex, std::size_t Slot);

	/// @brief Records the counter-block copy plus its barriers INSIDE a cull / Phase-2 pass body.
	void RecordCountDrain(IRHICommandList& List, std::uint32_t ViewIndex, std::size_t Slot,
		FRHIBufferHandle CountBuffer);

	/// @brief Drains every pending counter block whose epoch is complete (NEVER blocks).
	void DrainCountStats();

	/// @brief Raises the automatic capacity from an observed overflow (`ceil(demand * 1.25)`).
	void GrowBucketCapacity(std::uint32_t PeakDemand);

	// -- Hierarchical (TLAS) instance culling --the `SpatialAccel` bridge ---------------------
	//
	// The whole path is LATE-BOUND: `Maho::GetSpatialAccel()` is asked on the frame it is needed, so a
	// process that never installs `SpatialAccel.dll` runs the flat cull with zero cost and zero error.
	// Nothing below is created unless the plugin is present, the caller left the switch on, and a TLAS
	// really exists -- `BvhStats.bActive` is exactly that conjunction.

	/// @brief The caller's switch (`SetHierarchicalCullingEnabled`, default `true`).
	bool bHierarchicalCulling = true;

	/// @brief `true` once the "hierarchical TLAS culling ACTIVE" line has been logged (once per process).
	bool bTlasActiveLogged = false;

	/// @brief The CPU mirror of the resident TLAS (a VALUE: the plugin never owns it).
	FSpatialBvh SceneTlas;

	/// @brief The device mirrors `UploadBvhToGpu` produced (64 B nodes + 4 B primitive indices).
	FRHIBufferHandle TlasNodeBuffer{};
	FRHIBufferHandle TlasPrimBuffer{};

	/// @brief Per-instance bounds, reused across rebuilds / refits (no per-frame allocation).
	std::vector<FSpatialAabb> SceneTlasBounds;

	/// @brief `true` when the CPU TLAS changed since the last upload (a delta, never a per-frame upload).
	bool bTlasUploadPending = false;

	/// @brief The counters a caller observes (`GetLastFrameBvhStats`).
	FGPUDrivenBvhStats BvhStats{};

	/// @brief The node-parallel TLAS traversal kernel (`GPUDriven.BvhCull`).
	FRHIComputePipelineHandle BvhCullPipeline{};
	std::vector<std::uint32_t> BvhCullSpirv;

	/// @brief Per (view, slot) `R32_UInt` candidate mask, written by `GPUDriven.BvhCull`.
	///
	/// One texel per instance, laid out `width = BvhMaskWidth` (1024) so a 10^5-instance scene is a
	/// 1024 x 98 image. It is imported as an EXTERNAL texture per frame with `Undefined` initial state,
	/// because the mask pass REWRITES every texel it owns (see `KBvhCullShader`): a clear pass would be
	/// pure overhead.
	std::array<std::array<FRHITextureHandle, KMaxSlots>, KGPUDrivenMaxViews> BvhMaskTextures{};
	std::array<std::array<std::uint32_t, KMaxSlots>, KGPUDrivenMaxViews>    BvhMaskHeights{};

	/// @brief Mask texel width (a power of two, so instance -> texel is a shift + mask).
	std::uint32_t BvhMaskWidth = 1024;

	/// @brief The 1x1 all-ones mask bound when the hierarchy is NOT armed (the layout always declares it).
	FRHITextureHandle BvhMaskFallback{};

	/// @brief Rebuilds the TLAS from every published instance bound (`SetInstances`).
	void BuildSceneTlas();

	/// @brief Refits the resident TLAS in place from the published instance bounds (`UpdateInstances`).
	void RefitSceneTlas();

	/// @brief The AABB the TLAS uses for one instance (`radius <= 0` becomes a practically infinite box).
	[[nodiscard]] static FSpatialAabb MakeInstanceAabb(const FGPUDrivenInstanceGpu& Instance) noexcept;

	/// @brief Pushes the TLAS to the device when `bTlasUploadPending` (one blocking upload, never per frame).
	bool UploadSceneTlasIfPending();

	/// @brief Creates / grows ONE view's slot mask to `Height` rows (a no-op when it already fits).
	bool EnsureBvhMaskTexture(std::uint32_t ViewIndex, std::size_t Slot, std::uint32_t Height);

	/// @brief Compiles the traversal kernel through the renderer's GLSL bridge (idempotent).
	bool EnsureBvhCullPipeline();

	/// @brief Destroys every TLAS / mask / pipeline handle this section created (idempotent).
	void ReleaseBvhResources(IRHI& Device);

	/// @brief The mesh range table (80 B per entry), uploaded once per `RegisterMesh` batch.
	FRHIBufferHandle MeshRangeBuffer{};

	/// @brief Bytes actually allocated for `MeshRangeBuffer` (the growth check uses it).
	std::uint64_t MeshRangeCapacityBytes = 0;

	/// @brief This frame's indirect command list (an RDG transient: reused across frames by descriptor).
	FRDGBufferHandle FrameCommandBuffer{};

	// -- Pipelines / shader blobs ---------------------------------------------------------
	FRHIComputePipelineHandle CullPipeline{};
	FRHIComputePipelineHandle ScatterPipeline{};

	// ── B2b / W4: the GPU skinning POOL PACK channel (`GPUDriven.PackSkinnedPool`) ────────────────
	//
	// The ZERO-BLOCKING replacement for `UpdateMeshVertices` on the character path: the producer (the
	// engine's `FGpuSkinningContext`) owns a GPU-resident `FGpuSkinnedVertex` cache, this plugin owns the
	// pool window, and one compute dispatch per character adapts the former into the latter inside the
	// frame graph. Nothing here stages, waits or reads back.
	//
	// LAZY on purpose: the pipeline is created by the first frame that actually queues a pack, so a process
	// with no characters never compiles the kernel (the same "zero cost when unused" rule the extension
	// streams and the visibility pipe-line follow).

	/// @brief One queued pack: the pool window, the producer's buffer and the range's frozen volume.
	///
	/// Every value is CAPTURED AT ENQUEUE TIME (the frame thread, while the range is provably live), so the
	/// pass body needs no second lookup into `Ranges` and a range released/reused between the enqueue and
	/// the dispatch cannot redirect this write onto another mesh's window.
	struct FPendingSkinnedPack
	{
		std::uint32_t          MeshId = KGPUDrivenInvalidMeshId;
		FRHIBufferHandle       SkinnedVertexBuffer{};
		std::uint32_t          VertexCount = 0;
		std::uint32_t          VertexBase  = 0;
		FVec4                  Min{ 0.0f, 0.0f, 0.0f, 0.0f };
		FVec4                  Extent{ 0.0f, 0.0f, 0.0f, 0.0f };
		std::uint32_t          Flags = 0;
	};

	/// @brief The packs queued for THIS frame (cleared by the pass that consumes them).
	std::vector<FPendingSkinnedPack> PendingSkinnedPacks;

	/// @brief The pack kernel's pipeline (created by the first frame that queues a pack).
	FRHIComputePipelineHandle PackSkinnedPoolPipeline{};

	/// @brief Its compiled SPIR-V (kept so a device re-creation can rebuild the pipeline).
	std::vector<std::uint32_t> PackSkinnedPoolSpirv;

	/// @brief Compiles (once) and creates the `GPUDriven.PackSkinnedPool` pipeline.
	[[nodiscard]] bool EnsurePackSkinnedPoolPipeline();

	/// @brief Records this frame's pack pass: ONE compute pass for every queued character + the barriers
	///        that hand the rewired pool streams to the draws.
	///
	/// @return The pass's task handle (invalid when nothing was queued / the pipeline is unusable), which
	///         `SetupPassesForFrame` chains in front of the per-view cull so "packed before drawn" holds by
	///         construction.
	FTaskHandle AddPackSkinnedPoolPass(IRDGBuilder& RDG);

	/// @brief Every draw PSO this module has built, keyed by its FULL vertex-input contract.
	///
	/// A small vector (not a map) on purpose: the live set is a handful of entries (two pass types x the
	/// stream combinations x the attachment formats a project actually uses), so a linear scan is both
	/// faster and allocation-free in the steady state, and the cache never re-hashes a pointer key.
	std::vector<FDrawPipelineEntry> DrawPipelines;

	std::vector<std::uint32_t> CullSpirv;
	std::vector<std::uint32_t> ScatterSpirv;
	bool                       bPipelinesReady = false;

	// -- The vertex factory (P3.4) --------------------------------------------------------
	/// @brief The built-in policy: `Default` binds every live stream, `PositionOnly` binds position only.
	FGPUDrivenVertexFactory BuiltinVertexFactory;

	/// @brief A project-supplied policy (may be `nullptr`, in which case the built-in one is used).
	///
	/// A RAW pointer by contract: the registering module owns the object and must clear it before it
	/// unloads (its vtable lives in that module). The plugin never destroys it.
	const IVertexFactory* CustomVertexFactory = nullptr;

	/// @brief The ring slot whose count buffer holds the most recent cull result.
	std::size_t LastCullSlot = 0;

	/// @brief `true` once a frame actually recorded the upload / cull / draw chain.
	bool bPassesRecorded = false;

	/// @brief CPU mirror of the instance table (rebuilt by `SetInstances`).
	std::vector<FGPUDrivenInstanceGpu> InstanceTable;

	FGPUDrivenViewState Views[KGPUDrivenMaxViews]{};
	std::uint32_t       ViewCount = 0;
	FGPUDrivenFrameStats LastStats{};

	/// @brief Frames / draws / culls routed through this plugin (diagnostics for the acceptance run).
	std::uint64_t FrameCounter = 0;

	/// @brief The stage-hook table (frame-static; `RegisterHook` is a setup-time call).
	// ---- Materials (P2.1a) --------------------------------------------------------------
	std::vector<FGPUDrivenMaterialGpu> MaterialRecords;
	std::vector<bool>                  MaterialLive;

	/// @brief Per material id: the bindless Set 1 slots it owns (`KInvalidBindlessIndex` when none).
	///
	/// Kept beside the record (not inside it) because it is the ONLY thing `UnregisterMaterial` has to hand
	/// back to the RHI: the GPU mirror is rewritten on every upload, so the ownership ledger lives here.
	/// Three slots per material since the 3A PBR pass (albedo / normal / ORM).
	std::vector<FMaterialBindlessSlots> MaterialBindlessSlots;

	/// @brief Per material id: the Wave-2B programmable-raster surface (flags / clip threshold / wind field).
	///
	/// Index-aligned with `MaterialRecords`. It is consulted by `MakeInstanceGpu` (which folds the flags into
	/// the instance word) and by the programmable-raster job builder, so a masked material stops being forced
	/// into the forward pass and a WPO material's cull bound is inflated.
	std::vector<FGPUDrivenMaterialRasterType> MaterialRaster;

	FRHIBufferHandle                   MaterialBuffer{};
	std::uint64_t                      MaterialBufferCapacity = 0;

	/// @brief `true` when the device exposes the Set 1 bindless table (HighEnd / Desktop).
	bool                               bBindlessMaterials = false;

	/// @brief Per-VIEW, per-slot `FGPUDrivenCullView` (uniform buffer, persistently mapped).
	///
	/// It must be per view: several views cull the same scene in one frame, and their passes record in
	/// PARALLEL -- a shared buffer would be written by every view and the last writer would decide the
	/// frustum for all of them.
	std::array<std::array<FRHIBufferHandle, KMaxSlots>, KGPUDrivenMaxViews> CullViewBuffers{};

	/// @brief Per-VIEW, per-slot `FGPUDrivenShadowBlock` (uniform buffer, `CpuToGpu`).
	///
	/// Created LAZILY, the first frame a view publishes a cascade atlas: a process that never asks for
	/// shadows allocates not one byte for them, which is why every pre-existing test keeps its exact
	/// resource counts. Same per-view argument as `CullViewBuffers`: two views' draw passes record in
	/// parallel, so one shared block would hand both of them the last writer's matrices.
	std::array<std::array<FRHIBufferHandle, KMaxSlots>, KGPUDrivenMaxViews> ShadowBuffers{};

	/// @brief Creates (or reuses) this view/slot's shadow block buffer. `false` on a device failure.
	bool EnsureShadowBuffer(std::uint32_t ViewIndex, std::size_t Slot);

	/// @brief Per-VIEW, per-slot `FGPUDrivenEnvironmentBlock` (uniform buffer, `CpuToGpu`).
	///
	/// Created LAZILY on the first frame a view publishes `bLinearOutput == true`, so a process that never
	/// asks for the physical pipeline allocates not one byte for the environment -- the same "zero cost when
	/// unused" contract `ShadowBuffers` follows, and the reason every pre-existing resource count still holds.
	/// Per view for the same reason as the shadow block: two views' draw passes record in PARALLEL.
	std::array<std::array<FRHIBufferHandle, KMaxSlots>, KGPUDrivenMaxViews> EnvironmentBuffers{};

	/// @brief Creates (or reuses) this view/slot's environment block buffer. `false` on a device failure.
	bool EnsureEnvironmentBuffer(std::uint32_t ViewIndex, std::size_t Slot);

	// ---- HZB (P3.1) ---------------------------------------------------------------------
	static constexpr std::size_t KMaxHzbLevels = 12;
	std::array<FRHITextureHandle, KMaxHzbLevels> HzbLevels{};
	std::uint32_t                     HzbLevelCount = 0;
	std::uint32_t                     HzbWidth      = 0;
	std::uint32_t                     HzbHeight     = 0;
	/// @brief The HZB pyramids: TWO complete, MULTI-MIP textures, DOUBLE-buffered by FRAME PARITY.
	///
	/// The frame slot cannot be used: with FramesInFlight == 1 every frame reuses slot 0, so "the previous
	/// frame's pyramid" and "this frame's pyramid" would be the SAME texture -- the cull would sample it as a
	/// sampled image while the build writes it as a storage image, and the RDG tracks those as two separate
	/// state machines on two imports of one texture.
	///
	/// ONE texture per parity (not four single-mip textures, the shape this used to have): a cull kernel can
	/// only pick a GOOD level when the levels live in one image. `textureQueryLevels` reports the real top
	/// level, `textureLod` reaches any of them through the full-mip sampled view, and
	/// `BindStorageTextureMip` writes exactly one level per dispatch through the per-level storage views the
	/// RHI creates for a `Storage` texture with `MipLevels > 1`. Four separate images could only ever be
	/// sampled at one fixed level (which is why levels 2 and 3 were dead weight before).
	std::array<FRHITextureHandle, 2> HzbPyramid{};

	/// @brief Levels of `HzbPyramid[0..1]`: `floor(log2(max(W, H))) + 1`, capped at `KMaxHzbLevels` (12).
	std::uint32_t                HzbPyramidMipLevels = 0;
	std::array<bool, 2>          HzbParityBuilt{};
	std::uint32_t                HzbParity = 0;
	std::uint32_t                HzbChainWidth  = 0;
	std::uint32_t                HzbChainHeight = 0;

	/// @brief A caller armed an explicit occluder; the auto-arm must not override it.
	bool bOccluderExplicit = false;

	/// @brief The pyramid texture the cull pass samples, or an explicit caller-supplied one. The WHOLE
	///        multi-mip image is bound (never one hand-picked level): the kernel chooses its own level from
	///        the instance's screen rectangle, and `textureQueryLevels` needs the full view to do it.
	FRHITextureHandle HzbOccluder{};
	/// @brief A 1x1 all-far pyramid bound when the test is disarmed (the layout always declares the slot).
	FRHITextureHandle HzbFallback{};
	bool              bOcclusionEnabled = false;

	FRHIComputePipelineHandle         DepthToColorPipeline{};
	std::vector<std::uint32_t>        DepthToColorSpirv;
	/// @brief The RGBA8 mirror of the frame depth (recreated when the extent changes).
	FRHITextureHandle                 DepthColorTexture{};
	std::uint32_t                     DepthColorWidth  = 0;
	std::uint32_t                     DepthColorHeight = 0;

	FRHIComputePipelineHandle         Phase2Pipeline{};
	std::vector<std::uint32_t>        Phase2Spirv;

	FRHIComputePipelineHandle         HzbPipeline{};
	std::vector<std::uint32_t>        HzbSpirv;

	// ===============================================
	// W3-4 / Stage 3 -- the FOUR recordable GPU passes and their resident resources
	//
	// One section per mechanism, in the order the frame records them. Every handle here is created by an
	// `Ensure*` call at a FRAME BOUNDARY and destroyed by `ReleaseGpuResources`, which is what makes
	// "0 leaked handles after `Shutdown`" a property of the code and not of a wish.
	// ===============================================

	// -- NM-02: the resident 4-wide NODE LAYER (ONE global pool + one descriptor per ASSET SLOT) ----
	//
	// The pool is GLOBAL on purpose: a cull instance names its asset through `MeshRange::CustomFlags`
	// (bits 0..7 = slot + 1, `0` = "this range has no node table"), so ONE storage buffer serves every
	// hierarchy asset and a kernel needs no per-asset descriptor binding.
	//
	// Record 0..`KMaxHierarchyAssetSlots-1` of the buffer are the DESCRIPTORS (stored in the same 128 B
	// `HierarchyNode` shape: `Bounds = (FirstNode, NodeCount, RootCount, FirstRangeId)`, `Children.x =
	// ClusterCount`) and the node records follow. A single GLSL struct therefore covers both roles, which is
	// what keeps a descriptor read a plain array index instead of a second buffer.
	//
	// W2B.4b: raised 1024 -> 2048. The old ceiling was the SECOND half of the "objects vanish" bug: a
	// converted factory level is 522 `.glb` files that split into 757+ sub-meshes (and a bigger industrial
	// level reaches 800-1200), so a 1024-entry table was one extra white-box DataLayer away from rejecting
	// assets outright. The instance word carries the slot in TWELVE bits (`KInstanceNanoSlotMask == 0xFFFu`,
	// i.e. 1..4095), so 2048 is half the encodable range -- twice the largest level this engine has seen,
	// with the guard rail (`PackInstanceNanoSlot` refuses a slot it cannot represent) still in front of it.
	static constexpr std::uint32_t KMaxHierarchyAssetSlots = 2048;

	struct FHierarchyAsset
	{
		/// @brief The asset's node table (the CPU mirror, kept so a slot can be REBUILT on release).
		std::vector<FNanoHierarchyNode> Nodes;

		/// @brief The pool index of node 0 (recomputed by every `UploadHierarchyNodes`).
		std::uint32_t FirstNode = 0;

		/// @brief How many leading nodes are roots (`FNanoMeshAsset::HierarchyRootCount`).
		std::uint32_t RootCount = 0;

		/// @brief How many clusters the node table covers (the overflow fallback marks them all).
		std::uint32_t ClusterCount = 0;

		/// @brief The asset's first mesh range (`MeshId == FirstRangeId + ClusterIndex`).
		std::uint32_t FirstRangeId = KGPUDrivenInvalidMeshId;

		bool bLive = false;
	};

	std::array<FHierarchyAsset, KMaxHierarchyAssetSlots> HierarchyAssets{};
	FRHIBufferHandle HierarchyNodeBuffer{};
	std::uint64_t    HierarchyNodeCapacityBytes = 0;
	std::uint32_t    HierarchyNodeCount = 0;
	std::uint32_t    HierarchyAssetCount = 0;

	/// @brief `true` when THIS frame really recorded `GPUDriven.HierarchyCull` (never a switch value).
	bool          bHierarchyPassRecorded = false;

	/// @brief Threads the traverse dispatch really launched (groups x 64) and the flat equivalent.
	std::uint32_t HierarchyDispatchThreads = 0;

	FRHIComputePipelineHandle   HierarchyCullPipeline{};
	std::vector<std::uint32_t>  HierarchyCullSpirv;

	/// @brief Takes a free asset slot and copies `Nodes` into it (`KGPUDrivenInvalidMeshId` when full).
	///
	/// @param FirstRangeId The asset's first mesh range: the traversal needs it to turn a leaf band's
	///                     `FirstCluster` into the ABSOLUTE range id the candidate mask is indexed by.
	[[nodiscard]] std::uint32_t AcquireHierarchyAssetSlot(std::span<const FNanoHierarchyNode> Nodes,
		std::uint32_t RootCount, std::uint32_t ClusterCount, std::uint32_t FirstRangeId);

	/// @brief Returns one asset slot to the pool and rebuilds the descriptor table.
	void ReleaseHierarchyAssetSlot(std::uint32_t Slot);

	/// @brief Rewrites `FirstNode` for every live slot and pushes the whole pool to the GPU.
	bool UploadHierarchyNodes();

	bool EnsureHierarchyCullPipeline();
	FTaskHandle AddHierarchyCullPass(IRDGBuilder& RDG, const FWave3PassContext& Context);

	// ── Plan B: the NanoObject queue (1 object = 1 instance, bounded layer-synchronous GPU BFS) ──────
	//
	// The per-view scratch buffer is ONE storage buffer split into three regions, because the RHI's Set 0
	// layout gives a compute pass exactly FOUR storage-buffer slots (`12..15`) and a Nano pass needs the
	// instance table, the range table, the command window AND the queue at once. The probe shader
	// (`GPUDriven.NanoArgs`) binds only the work buffer, the instance cull binds nodes instead of commands,
	// and the cluster cull binds commands instead of nodes -- three pipelines, one buffer layout.
	//
	//   header words [0, KNanoHeaderWords)          counters, indirect args, level / peak feedback
	//   node queues  [KNanoNodeBase, +2*MaxNodes*2) two ping-pong `uvec2(InstanceId, NodeIndex)` arrays
	//   cluster queue[KNanoClusterBase, +2*MaxClusters) `uvec2(InstanceId, RangeIndex)` candidates
	static constexpr std::uint32_t KNanoMaxNodes    = 262144;
	static constexpr std::uint32_t KNanoMaxClusters = 1048576;
	static constexpr std::uint32_t KNanoMaxLevels   = 14;
	static constexpr std::uint32_t KNanoHeaderWords = 64;
	static constexpr std::uint32_t KNanoNodeBase    = KNanoHeaderWords;
	static constexpr std::uint32_t KNanoNodeRegionWords = KNanoMaxNodes * 2u;
	static constexpr std::uint32_t KNanoClusterBase = KNanoNodeBase + KNanoNodeRegionWords * 2u;
	static constexpr std::uint32_t KNanoClusterRegionWords = KNanoMaxClusters * 2u;
	static constexpr std::uint32_t KNanoWorkWords = KNanoClusterBase + KNanoClusterRegionWords;

	// Header word indices (the GLSL `K_NANO_*` macros mirror these exactly).
	static constexpr std::uint32_t KNanoWordNodeCount0   = 0;
	static constexpr std::uint32_t KNanoWordNodeCount1   = 1;
	static constexpr std::uint32_t KNanoWordClusterCount = 2;
	static constexpr std::uint32_t KNanoWordNodeOverflow = 3;
	static constexpr std::uint32_t KNanoWordClusterOverflow = 4;
	static constexpr std::uint32_t KNanoWordVisible      = 5;
	static constexpr std::uint32_t KNanoWordPeakNodes    = 6;
	static constexpr std::uint32_t KNanoWordPeakClusters = 7;
	static constexpr std::uint32_t KNanoWordObjects      = 8;
	static constexpr std::uint32_t KNanoWordBfsArgs      = 9;  // [9..11]
	static constexpr std::uint32_t KNanoWordBfsArgsNext  = 12; // [12..14]
	static constexpr std::uint32_t KNanoWordClusterArgs  = 15; // [15..17]
	static constexpr std::uint32_t KNanoWordLevel        = 18;
	static constexpr std::uint32_t KNanoWordLevelsDone   = 19;
	static constexpr std::uint32_t KNanoWordMaxLevel     = 20;

	std::array<FRHIBufferHandle, KGPUDrivenMaxViews> NanoStatsMirrors{};

	FRHIComputePipelineHandle  NanoInstanceCullPipeline{};
	FRHIComputePipelineHandle  NanoNodeBfsPipeline{};
	FRHIComputePipelineHandle  NanoClusterCullPipeline{};
	FRHIComputePipelineHandle  NanoArgsPipeline{};
	std::vector<std::uint32_t> NanoInstanceCullSpirv;
	std::vector<std::uint32_t> NanoNodeBfsSpirv;
	std::vector<std::uint32_t> NanoClusterCullSpirv;
	std::vector<std::uint32_t> NanoArgsSpirv;

	/// @brief The A/B switch (`SetNanoObjectQueueEnabled`; default `true`).
	bool bNanoObjectQueue = true;

	/// @brief `true` once the "a hierarchy slot does not fit the 12-bit instance window" warning was emitted.
	///
	/// One line per process on purpose: the condition is a CAPACITY fact about a level, not a per-frame event,
	/// and the guard in `MakeInstanceRecord` has to be silent on the steady-state path. `mutable` because that
	/// guard lives in a `const` accessor (the record builder is a pure query over the published state).
	mutable bool bNanoSlotOverflowLogged = false;

	/// @brief `true` when the Nano passes really recorded this frame (never the switch value).
	bool bNanoPassRecorded = false;

	/// @brief The last frame's drained plan-B counters.
	FGPUDrivenNanoObjectStats NanoStats{};

	/// @brief Creates the small `GpuToCpu` stats mirror of one view (idempotent).
	bool EnsureNanoStatsMirror(std::uint32_t ViewIndex);

	bool EnsureNanoObjectPipelines();
	FTaskHandle AddNanoObjectPasses(IRDGBuilder& RDG, const FWave3PassContext& Context,
		std::uint32_t QueueBaseWords, std::uint32_t QueueWords);
	void ReleaseNanoObjectResources(IRHI& Device);

	// -- NM-10 / NM-16a: VisBuffer64, the SW rasteriser and the depth bridge ------------------------
	//
	// One 64-bit visibility target PER VIEW (`Width * Height * sizeof(uint64_t)`, `Storage | TransferDst`).
	// It is created ONLY for a view that is in the visibility mode with the SW rasteriser armed on a device
	// that reports 64-bit storage-buffer atomics, and it is retired through `FRHIDeferredDestroyQueue` on a
	// resize -- the submission of an earlier ring slot may still be `atomicMax`-ing into it.
	std::array<FRHIBufferHandle, KGPUDrivenMaxViews> VisBuffer64Buffers{};
	std::array<std::uint32_t, KGPUDrivenMaxViews>    VisBuffer64Widths{};
	std::array<std::uint32_t, KGPUDrivenMaxViews>    VisBuffer64Heights{};

	bool EnsureVisBuffer64(std::uint32_t Width, std::uint32_t Height, std::uint32_t ViewIndex);
	void ReleaseVisBuffer64(IRHI& Device);

	FRHIComputePipelineHandle  SwRasterPipeline{};
	std::vector<std::uint32_t> SwRasterSpirv;

	/// @brief The full-screen bridge pipeline, keyed by the HARDWARE depth format (colour is always RG32UI).
	struct FEmitDepthPipelineEntry
	{
		ERHIFormat        DepthFormat = ERHIFormat::Unknown;
		FRHIPipelineHandle Pipeline{};
	};
	std::vector<FEmitDepthPipelineEntry> EmitDepthPipelines;
	std::vector<std::uint32_t>           EmitDepthVertexSpirv;
	std::vector<std::uint32_t>           EmitDepthFragmentSpirv;

	bool EnsureSwRasterPipelines(ERHIFormat DepthFormat);
	[[nodiscard]] FRHIPipelineHandle FindEmitDepthPipeline(ERHIFormat DepthFormat) const noexcept;
	FTaskHandle AddSwRasterPass(IRDGBuilder& RDG, const FWave3PassContext& Context);
	FTaskHandle AddEmitDepthTargetsPass(IRDGBuilder& RDG, const FWave3PassContext& Context);

	/// @brief `true` when THIS frame really recorded `GPUDriven.SwRaster` / `EmitDepthTargets`.
	bool bSwRasterPassRecorded = false;
	bool bEmitDepthRecorded    = false;

	/// @brief `true` when the auxiliary thin normal / roughness resolve recorded this frame.
	bool bThinNormalRecorded = false;

	/// @brief The SW-bucket / HW-bucket cluster counts the cull's counter drain reported.
	std::uint32_t LastSwClusterCount = 0;
	std::uint32_t LastHwClusterCount = 0;

	// -- NM-16b/c: material tile binning + the auxiliary thin normal / roughness resolve ------------
	//
	// BOTH bin buffers are PER RING SLOT. The classify kernel writes them every frame and the CPU drains the
	// `GpuToCpu` counter with an invalidate + memcpy, so one shared buffer would let slot N's dispatch race
	// slot N-1's read. The ring makes "the read belongs to a submission that provably finished" the ring's
	// own contract (`IRHI::BeginFrameSlot` waits that slot's fence), exactly like the streaming feedback ring.
	//
	// `MaterialBinBuffers[slot]` = `KGPUDrivenMaterialBinTotal + 1` records of 16 B, the last one holding the
	// frame's counters: `x` = active bins, `y` = tile-bin entries, `z` = classified pixels, `w` = reserved.
	std::array<FRHIBufferHandle, KMaxSlots> MaterialBinBuffers{};
	std::array<FRHIBufferHandle, KMaxSlots> MaterialTileBinBuffers{};
	std::uint64_t MaterialBinCapacityBytes = 0;
	std::uint64_t MaterialTileBinCapacityBytes = 0;

	/// @brief The capacity of ONE classify tile-bin list, in `uvec2` entries.
	///
	/// 8 bins per tile is the tile's own fan-out: an `8 x 8` tile holds at most 64 pixels, so a list shorter
	/// than eight never exists in practice -- and an entry that does not fit is COUNTED (the `TileBinEntries`
	/// counter keeps counting) instead of overwriting a neighbour.
	static constexpr std::uint32_t KMaterialTileBinEntriesPerTile = 8u;

	FGPUDrivenMaterialBinningStats MaterialBinning{};
	bool          bMaterialBinsPending = false;
	std::uint64_t MaterialBinEpoch     = 0;
	std::size_t   MaterialBinSlot      = 0;

	FRHIComputePipelineHandle  MaterialClassifyPipeline{};
	std::vector<std::uint32_t> MaterialClassifySpirv;

	struct FThinNormalPipelineEntry
	{
		ERHIFormat        ColorFormat = ERHIFormat::Unknown;
		FRHIPipelineHandle Pipeline{};
	};
	std::vector<FThinNormalPipelineEntry> ThinNormalPipelines;
	std::vector<std::uint32_t>            ThinNormalVertexSpirv;
	std::vector<std::uint32_t>            ThinNormalFragmentSpirv;

	bool EnsureMaterialClassifyPipeline();
	bool EnsureThinNormalPipeline(ERHIFormat ColorFormat);
	[[nodiscard]] FRHIPipelineHandle FindThinNormalPipeline(ERHIFormat ColorFormat) const noexcept;
	FTaskHandle AddMaterialClassifyPass(IRDGBuilder& RDG, const FWave3PassContext& Context);
	FTaskHandle AddThinNormalRoughnessPass(IRDGBuilder& RDG, const FWave3PassContext& Context,
		FRDGTextureHandle ThinTarget, const FGPUDrivenVisResolveView& ResolveView);
	void DrainMaterialBins();

	// -- Stage 3: the unified CLUSTERED LIGHT GRID -------------------------------------------------
	//
	// The light list, the block and the counter mirror are all PER RING SLOT: the CPU writes the light list
	// through its mapped pointer every frame the caller republished, and a single buffer would let slot N's
	// upload race slot N-1's dispatch. The GRID itself is one buffer (it is GPU-written only), so its two
	// halves -- the header table the `FillBuffer` clears and the compact lists the scatter fills -- live in
	// one allocation and are addressed by `FClusteredLightGridBlock::Offsets.x`.
	std::array<FRHIBufferHandle, KMaxSlots> ClusteredLightBuffers{};
	std::array<FRHIBufferHandle, KMaxSlots> ClusteredLightBlockBuffers{};
	std::array<FRHIBufferHandle, KMaxSlots> ClusteredLightCounterBuffers{};
	FRHIBufferHandle ClusteredLightGridBuffer{};
	std::uint64_t    ClusteredLightCapacityBytes = 0;
	std::uint32_t    ClusteredLightCount = 0;

	/// @brief The caller's published light list (a value copy, re-uploaded when it changes).
	std::vector<FClusteredLightGpu> ClusteredLightMirror;
	bool             bClusteredLightsDirty = false;

	FClusteredLightGridStats ClusteredLightStats{};
	bool          bClusteredLightStatsPending = false;
	std::uint64_t ClusteredLightStatsEpoch     = 0;
	std::size_t   ClusteredLightStatsSlot      = 0;

	/// @brief `true` when THIS frame really recorded `GPUDriven.ClusteredLightCull`.
	bool bClusteredLightPassRecorded = false;

	/// @brief One line per process on the first frame the froxel grid arm DECISION is made (F1).
	///
	/// The decision used to be invisible: an ordering bug fed `(0, 0)` into the environment block for the
	/// whole run and the only symptom was a darker picture. This flag makes the state self-explaining --
	/// "armed with (near, far)" or "NOT armed because ..." -- which is what the acceptance run greps for.
	bool bFroxelGridArmLogged = false;

	/// @brief The view 0 projection the grid was built for (the grid is a MAIN-VIEW structure).
	FMat4 ClusteredLightViewProj = FMat4::Identity();

	/// @brief The grid's near / far window, filled by `AddClusteredLightCullPass` from the SAME expression the
	///        cull block is built from, and republished into `FGPUDrivenEnvironmentBlock::Misc.zw` so the
	///        fragment stage's froxel lookup bins with the range the cull kernel really binned with.
	///
	/// `ClusteredLightGridNear == 0` means "no grid was built this frame" (the shading fallback trigger).
	float ClusteredLightGridNear = 0.0f;
	float ClusteredLightGridFar  = 0.0f;

	FRHIComputePipelineHandle  ClusteredLightCullPipeline{};
	std::vector<std::uint32_t> ClusteredLightCullSpirv;

	bool EnsureClusteredLightResources();
	bool EnsureClusteredLightCullPipeline();
	FTaskHandle AddClusteredLightCullPass(IRDGBuilder& RDG);
	void DrainClusteredLightStats();

	// -- W0.2 / M10-G1: the SurfaceCache + L2 sky SH INDIRECT channel ----------------------
	//
	// ONE published descriptor + ONE global switch. The per-slot `SurfaceCacheGiBlocks` are the
	// `Detail::KSurfaceCacheGiBlockBytes` uniform blocks the SH lives in (per ring slot, because the CPU
	// rewrites one while another is being read); the three handles are the producer's own buffers / atlases,
	// NEVER owned by this plugin.
	FGPUDrivenSurfaceCacheGiDesc          SurfaceCacheGi{};
	bool                                  bSurfaceCacheGiSwitch  = false;
	bool                                  bSurfaceCacheGiActive  = false;
	bool                                  bSurfaceCacheGiArmLogged = false;
	std::array<FRHIBufferHandle, KMaxSlots> SurfaceCacheGiBlocks{};
	std::vector<FGPUDrivenSurfaceCacheCardGpu>     SurfaceCacheGiCardMirror;
	std::vector<FGPUDrivenSurfaceCacheMeshCardsGpu> SurfaceCacheGiMeshCardsMirror;
	FGPUDrivenSurfaceCacheGiStats         SurfaceCacheGiStats{};
	std::uint32_t                         SurfaceCacheGiVariantCompiles = 0u;

	/// @brief Uploads the SH + tuning into `Slot`'s block (`false` when the buffer cannot be created).
	bool EnsureSurfaceCacheGiBlock(std::size_t Slot);

	/// @brief The binding set a draw pass uses right now (`bArmed == false` disarms the variant).
	[[nodiscard]] FGPUDrivenSurfaceCacheGiBinding MakeSurfaceCacheGiBinding(std::size_t Slot,
		bool bShadowed) const noexcept;

	/// @brief Recomputes `bSurfaceCacheGiActive` + the CPU-twin probe radiances of `SurfaceCacheGiStats`.
	void RefreshSurfaceCacheGiStats();

	// ── Wave 2A / S1..S7: the virtual-shadow-map channel ──────────────────────────────────────────
	//
	// ONE published descriptor + ONE global switch, exactly like the GI channel above. The per-slot
	// `VirtualShadowMapBlocks` are the 7 664 B uniform blocks the projection table lives in (per ring slot,
	// because the CPU rewrites one while another is being read); the page table and the physical pool are the
	// producer's own resources and are NEVER owned by this plugin.
	FGPUDrivenVirtualShadowMapDesc           VirtualShadowMap{};
	bool                                     bVirtualShadowMapSwitch       = false;
	bool                                     bVirtualShadowMapActive       = false;
	bool                                     bVirtualShadowMapArmLogged    = false;
	std::array<FRHIBufferHandle, KMaxSlots>  VirtualShadowMapBlocks{};
	FGPUDrivenVirtualShadowMapStats          VirtualShadowMapStats{};
	std::uint32_t                            VirtualShadowMapVariantCompiles = 0u;

	/// @brief How many DISTINCT transparent-bucket PSOs (`BlendMode == Alpha`) this device compiled.
	///
	/// It is the observable that the alpha-blend variant really went through the GLSL -> SPIR-V -> PSO path
	/// (a variant that is never compiled is a bucket that is still drawn opaque, whatever the switch reads),
	/// and it stays `0` on a frame whose only views are depth-only -- which is exactly the "the shadow pass
	/// must not compile a blend pipeline" contract.
	std::uint32_t                            AlphaBlendVariantCompiles = 0u;

	/// @brief How many DISTINCT ADDITIVE-bucket PSOs (`BlendMode == Additive`) this device compiled.
	///
	/// Gap #1 / 1.1: the same observable as `AlphaBlendVariantCompiles`, for the `SrcAlpha + One` recipe.
	/// `0` on a level that authors no additive material -- and `0` on a frame whose only views are depth-only,
	/// because a shadow cascade must never compile (or draw) a blended pipeline.
	std::uint32_t                            AdditiveBlendVariantCompiles = 0u;

	/// @brief How many DISTINCT PREMULTIPLIED-bucket PSOs (`BlendMode == Premultiplied`) were compiled.
	std::uint32_t                            PremultipliedBlendVariantCompiles = 0u;

	/// @brief `true` once the "the blend PSO could not be built" warning has been emitted.
	///
	/// The condition is deterministic (a shader / PSO failure), so reporting it once is the whole
	/// diagnostic: a per-frame warning would be the same line sixty times a second.
	bool                                     bBlendPipelineLossLogged = false;

	/// @brief `true` once the additive / premultiplied PSO loss warning has been emitted (Gap #1 / 1.1).
	bool                                     bBlendRecipeLossLogged = false;

	/// @brief Uploads the projection table + tuning into `Slot`'s block (`false` when it cannot be created).
	bool EnsureVirtualShadowMapBlock(std::size_t Slot);

	/// @brief The binding set a draw pass uses right now (`bArmed == false` disarms the variant).
	///
	/// @param VsmPoolRelativeSlot `FGpuDrivenDrawLayout::VsmPoolRelativeSlot` of the FINAL resolution --
	///        the pool follows the cascade atlas and the two GI atlases, so the slot is the resolver's
	///        decision (this function never re-derives it: a second spelling of a slot formula is the
	///        defect M2-A removes).
	[[nodiscard]] FGPUDrivenVirtualShadowMapBinding MakeVirtualShadowMapBinding(std::size_t Slot,
		std::uint32_t VsmPoolRelativeSlot) const noexcept;

	/// @brief Recomputes the observables of `VirtualShadowMapStats` from the live publication.
	void RefreshVirtualShadowMapStats() noexcept;

	FGPUDrivenHookTable Hooks;

	// ── Wave 2B / W2B.4: the push blocks the nine kernels read ────────────────────────────────────
	//
	// Push constants (not uniform buffers) on purpose: every one of them is a handful of scalars and the
	// view-projection, i.e. at most 80 B -- far below the 128 B guaranteed floor -- so a probe records without
	// creating a single per-frame uniform buffer. The structs live here (not in the public headers) because
	// the exact byte layout is a private agreement with `GPUDrivenVgClosedLoopShaders.h`, and pinning it with
	// `static_assert` is what turns a silently misaligned push block into a compile error.
	struct FGPUDrivenProgrammableRasterPush
	{
		FMat4         ViewProj;
		std::uint32_t JobCount = 0;
		std::uint32_t Width    = 0;
		std::uint32_t Height   = 0;
		std::uint32_t Reserved = 0;
	};
	static_assert(sizeof(FGPUDrivenProgrammableRasterPush) == 80u,
		"the programmable-raster push block must be `mat4 + uvec4` (80 B): the kernel declares exactly that");

	struct FGPUDrivenClusterBatchPush
	{
		std::uint32_t ClusterCount  = 0;
		std::uint32_t Capacity      = 0;
		float         EdgeThreshold = 0.0f;
		std::uint32_t Reserved      = 0;
	};

	struct FGPUDrivenClusterBatchArgsPush
	{
		std::uint32_t Capacity  = 0;
		std::uint32_t Reserved0 = 0;
		std::uint32_t Reserved1 = 0;
		std::uint32_t Reserved2 = 0;
	};

	struct FGPUDrivenSwDepthPush
	{
		std::uint32_t Width      = 0;
		std::uint32_t Height     = 0;
		std::uint32_t PixelCount = 0;
		std::uint32_t Reserved   = 0;
	};

	struct FGPUDrivenShadeBinPush
	{
		std::uint32_t Width       = 0;
		std::uint32_t Height      = 0;
		std::uint32_t BinCapacity = 0;
		std::uint32_t Reserved    = 0;
	};
	static_assert(sizeof(FGPUDrivenShadeBinPush) == 16u
			&& sizeof(FGPUDrivenClusterBatchPush) == 16u
			&& sizeof(FGPUDrivenClusterBatchArgsPush) == 16u
			&& sizeof(FGPUDrivenSwDepthPush) == 16u,
		"every one of these push blocks is one `uvec4`: the kernels declare a single `uvec4 uParams` (or four "
		"scalars) and a grown struct would silently shift every field after it");

	// ── …and every one of them is now pinned to its GENERATED range, field by field ──────────────
	//
	// Each of these five ranges is a `.block` (`RasterPush` / `ShadeBinPush` / `ClusterBatchPush` /
	// `ClusterBatchArgsPush` / `SwDepthPush`), so the size the pipeline layout declares and the offsets
	// the kernel reads come from ONE std430 pass. Two of them spell the range as a vector on the GPU
	// (`uvec4 Params`) and as four scalars here, which is why the scalars are pinned against the
	// VECTOR'S LANES (`Offset_Params + 0 / 4 / 8 / 12`) rather than against offsets of their own.
	static_assert(sizeof(FGPUDrivenProgrammableRasterPush) == Detail::KRasterPushBlockBytes,
		"the programmable-raster push block must stay exactly `RasterPush.block` (80 B = mat4 + uvec4)");
	static_assert(offsetof(FGPUDrivenProgrammableRasterPush, ViewProj) == Detail::KRasterPushOffset_ViewProj
			&& offsetof(FGPUDrivenProgrammableRasterPush, JobCount)
				== Detail::KRasterPushOffset_Params + 0u
			&& offsetof(FGPUDrivenProgrammableRasterPush, Width) == Detail::KRasterPushOffset_Params + 4u
			&& offsetof(FGPUDrivenProgrammableRasterPush, Height) == Detail::KRasterPushOffset_Params + 8u
			&& offsetof(FGPUDrivenProgrammableRasterPush, Reserved)
				== Detail::KRasterPushOffset_Params + 12u,
		"ViewProj + the four scalars that are `uvec4 uParams` on the GPU must sit at 0 and 64+0/4/8/12");
	static_assert(sizeof(FGPUDrivenShadeBinPush) == Detail::KShadeBinPushBlockBytes,
		"the shading-bin push block must stay exactly `ShadeBinPush.block` (16 B)");
	static_assert(offsetof(FGPUDrivenShadeBinPush, Width) == Detail::KShadeBinPushOffset_Params + 0u
			&& offsetof(FGPUDrivenShadeBinPush, Height) == Detail::KShadeBinPushOffset_Params + 4u
			&& offsetof(FGPUDrivenShadeBinPush, BinCapacity)
				== Detail::KShadeBinPushOffset_Params + 8u
			&& offsetof(FGPUDrivenShadeBinPush, Reserved)
				== Detail::KShadeBinPushOffset_Params + 12u,
		"the four scalars must be the lanes of the generated `uvec4 uParams`");
	static_assert(sizeof(FGPUDrivenClusterBatchPush) == Detail::KClusterBatchPushBlockBytes
			&& sizeof(FGPUDrivenClusterBatchArgsPush) == Detail::KClusterBatchArgsPushBlockBytes
			&& sizeof(FGPUDrivenSwDepthPush) == Detail::KSwDepthPushBlockBytes,
		"the three W2B.4 `uvec4` pushes must stay exactly their generated byte counts (16 B each)");
	static_assert(offsetof(FGPUDrivenClusterBatchPush, ClusterCount)
			== Detail::KClusterBatchPushOffset_ClusterCount
		&& offsetof(FGPUDrivenClusterBatchPush, Capacity) == Detail::KClusterBatchPushOffset_Capacity
		&& offsetof(FGPUDrivenClusterBatchPush, EdgeThreshold)
			== Detail::KClusterBatchPushOffset_EdgeThreshold
		&& offsetof(FGPUDrivenClusterBatchPush, Reserved) == Detail::KClusterBatchPushOffset_Reserved,
		"ClusterCount / Capacity / EdgeThreshold / Reserved must sit at the generated 0 / 4 / 8 / 12");
	static_assert(offsetof(FGPUDrivenSwDepthPush, Width) == Detail::KSwDepthPushOffset_Params + 0u
		&& offsetof(FGPUDrivenSwDepthPush, Height) == Detail::KSwDepthPushOffset_Params + 4u
		&& offsetof(FGPUDrivenSwDepthPush, PixelCount) == Detail::KSwDepthPushOffset_Params + 8u
		&& offsetof(FGPUDrivenSwDepthPush, Reserved) == Detail::KSwDepthPushOffset_Params + 12u,
		"the SW depth-extract scalars must be the lanes of the generated `uvec4 uParams`");

	// ── Wave 2B / W2B.4: the virtual-geometry closed loop's state ─────────────────────────────────
	//
	// THREE switches, THREE CPU-twin counters and NINE lazily created compute pipelines. Every pipeline is
	// created on FIRST use (the switch or the probe), never at `Initialize`, so a process that leaves the three
	// switches off pays exactly zero bytes and zero SPIR-V compilations -- which is the whole compatibility
	// story of this wave.
	bool bProgrammableRasterSwitch = false;
	bool bClusterBatchSwitch      = false;
	bool bShadeBinningSwitch      = false;

	/// @brief The last probe / frame publication's observables (`GetVgClosedLoopStats` answers this).
	mutable FGPUDrivenVgClosedLoopStats VgClosedLoopStats{};

	/// @brief `GPUDriven.ProgrammableRaster` in its two compiled variants (no mask / masked).
	FRHIComputePipelineHandle  ProgrammableRasterPipeline{};
	std::vector<std::uint32_t> ProgrammableRasterSpirv;
	FRHIComputePipelineHandle  ProgrammableRasterMaskedPipeline{};
	std::vector<std::uint32_t> ProgrammableRasterMaskedSpirv;

	/// @brief `GPUDriven.ClusterBatch` push + the 1-thread collision trim.
	FRHIComputePipelineHandle  ClusterBatchPushPipeline{};
	std::vector<std::uint32_t> ClusterBatchPushSpirv;
	FRHIComputePipelineHandle  ClusterBatchArgsPipeline{};
	std::vector<std::uint32_t> ClusterBatchArgsSpirv;

	/// @brief `GPUDriven.SwDepthExtract` (the VisBuffer64 -> `R32_SFloat` bridge's compute half).
	FRHIComputePipelineHandle  SwDepthExtractPipeline{};
	std::vector<std::uint32_t> SwDepthExtractSpirv;

	/// @brief `GPUDriven.ShadingBin*` (four lazily created pass pipelines, `0..3` == COUNT..VALIDATE).
	std::array<FRHIComputePipelineHandle, 4> ShadingBinPipelines{};
	std::vector<std::uint32_t>               ShadingBinSpirv;

	/// @brief The instance-word raster bits a material publishes (`0` for an unknown / opaque material).
	///
	/// This is what makes the flags reach the kernels WITHOUT a new binding: `MakeInstanceGpu` folds them into
	/// the high bits of the instance's material word (the same word the NanoObject flag uses), and a raster
	/// kernel masks with `KInstanceRasterFlagMask`.
	[[nodiscard]] std::uint32_t MakeInstanceRasterBits(std::uint32_t MaterialId) const noexcept;

	bool EnsureProgrammableRasterPipelines();
	bool EnsureClusterBatchPipelines();
	bool EnsureSwDepthExtractPipeline();
	bool EnsureShadingBinPipelines();

	/// @brief Retires every W2B.4 pipeline (the render service owns the compiled objects; the handles are ours).
	void ReleaseVgClosedLoopPipelines() noexcept;

	// ── Wave 3 / W3.2: the MegaLights stochastic light sampler ──────────────────────────────────────
	//
	// ONE switch, TWO lazily created compute pipelines and the twelve-word push block below. The pipelines are
	// created on FIRST use (the switch or the probe), so a process that never samples pays exactly zero bytes
	// and zero SPIR-V compilations -- the same compatibility story the W2B.4 mechanisms follow.
	struct FGPUDrivenMegaLightsPush
	{
		FVec4         PlaneOrigin{};
		FVec4         PlaneStepU{};
		FVec4         PlaneStepV{};
		FVec4         ShadingNormal{ 0.0f, 0.0f, 1.0f, 0.0f };
		FVec4         CameraPosition{ 0.0f, 0.0f, 5.0f, 0.0f };
		std::uint32_t Width       = 0;
		std::uint32_t Height      = 0;
		std::uint32_t LightCount  = 0;
		std::uint32_t Candidates  = 0;
		std::uint32_t FrameIndex  = 0;
		std::uint32_t ReuseRadius = 0;
		std::uint32_t Seed        = 0;
		std::uint32_t SpatialSamples = 0;
	};
	static_assert(sizeof(FGPUDrivenMegaLightsPush) == Detail::KMegaLightsPushBlockBytes,
		"the MegaLights push block is five `vec4`s + two `uvec4`s (112 B = the generated "
		"`MegaLightsPush.block` byte count): the kernel declares exactly that, and a grown struct would "
		"silently shift every field after it -- or, one word later, exceed Vulkan's guaranteed 128 B");
	static_assert(offsetof(FGPUDrivenMegaLightsPush, PlaneOrigin)
			== Detail::KMegaLightsPushOffset_PlaneOrigin
		&& offsetof(FGPUDrivenMegaLightsPush, CameraPosition)
			== Detail::KMegaLightsPushOffset_CameraPosition
		&& offsetof(FGPUDrivenMegaLightsPush, Width) == Detail::KMegaLightsPushOffset_Params + 0u
		&& offsetof(FGPUDrivenMegaLightsPush, Height) == Detail::KMegaLightsPushOffset_Params + 4u
		&& offsetof(FGPUDrivenMegaLightsPush, LightCount) == Detail::KMegaLightsPushOffset_Params + 8u
		&& offsetof(FGPUDrivenMegaLightsPush, Candidates) == Detail::KMegaLightsPushOffset_Params + 12u
		&& offsetof(FGPUDrivenMegaLightsPush, FrameIndex) == Detail::KMegaLightsPushOffset_Params2 + 0u
		&& offsetof(FGPUDrivenMegaLightsPush, ReuseRadius) == Detail::KMegaLightsPushOffset_Params2 + 4u
		&& offsetof(FGPUDrivenMegaLightsPush, Seed) == Detail::KMegaLightsPushOffset_Params2 + 8u
		&& offsetof(FGPUDrivenMegaLightsPush, SpatialSamples)
			== Detail::KMegaLightsPushOffset_Params2 + 12u,
		"the five `vec4` rows must equal the generated offsets (0 / 16 / 32 / 48 / 64) and the eight "
		"scalars must be the lanes of the generated `uvec4 uParams` / `uvec4 uParams2` (80 / 96)");

	/// @brief The sampler's switch (`IGPUDrivenService::SetMegaLightsEnabled`; default `false`).
	bool bMegaLightsSwitch = false;

	/// @brief The sampler's tuning (`IGPUDrivenService::SetMegaLightsConfig`).
	FMegaLightsConfig MegaLightsConfig{};

	/// @brief The last pass's observables (`GetMegaLightsStats` answers this, switches echoed live).
	mutable FGPUDrivenMegaLightsStats MegaLightsStats{};

	/// @brief `GPUDriven.MegaLightsSample` (phase 1: candidates + reservoir selection).
	FRHIComputePipelineHandle  MegaLightsSamplePipeline{};
	std::vector<std::uint32_t> MegaLightsSampleSpirv;

	/// @brief `GPUDriven.MegaLightsReuse` (phase 2: the spatial-reuse merge).
	FRHIComputePipelineHandle  MegaLightsReusePipeline{};
	std::vector<std::uint32_t> MegaLightsReuseSpirv;

	/// @brief Creates both sampler pipelines (idempotent; `false` when the device cannot compile them).
	bool EnsureMegaLightsPipelines();

	/// @brief Retires both sampler pipelines (the render service owns the compiled objects).
	void ReleaseMegaLightsPipelines() noexcept;

	/// @brief The shared recording body of the two phases (`bReuse == false` is phase 1).
	[[nodiscard]] bool RecordMegaLightsPass(IRHICommandList& List,
		const FGPUDrivenMegaLightsProbeDesc& Desc, bool bReuse);

	// ════════════════════════════════════════════════════════════════════════════════════════════════
	// W2B.4f: THE DEFERRED / DEPTH-PROJECTED DECAL PASS
	// ════════════════════════════════════════════════════════════════════════════════════════════════
	//
	// `SetDecals` is a FRAME-THREAD call that publishes an immutable CPU copy (sorted by `SortOrder`) and
	// resolves each decal's albedo texture to a bindless Set 1 slot. The slots are CLAIMED here and released
	// in `ReleaseDecalResources` / when the list is emptied, so a world unload returns the table to exactly
	// the state it found (0 leaked handles). The GPU record buffer grows geometrically and is destroyed with
	// the rest of the pass's objects.

	/// @brief The published decals, already sorted: the ALPHA-BLEND group first (each group ascending by
	///        `SortOrder`). The two groups are contiguous so each is ONE instanced draw.
	std::vector<FGPUDrivenDecalGpu> DecalRecords;

	/// @brief How many of `DecalRecords` are the alpha-blend group (the first `DecalAlphaCount` records).
	///
	/// Round 4 splits the list by blend RECIPE, not just by sort key: an alpha-blended decal LERPS the frame
	/// toward its source colour while a `BLEND_Modulate` decal MULTIPLIES it. Mixing the two in one draw
	/// would force one PSO for both, and either the puddles brighten the floor (alpha PSO) or every sign
	/// turns black (multiply PSO). Two contiguous ranges + one `Draw(36, count, 0, first)` each keeps the
	/// per-group `SortOrder` ordering and still costs two instanced draws for the whole level.
	std::uint32_t DecalAlphaCount = 0;
	std::uint32_t DecalModulateCount = 0;

	/// @brief One decal's texture -> the bindless slot this module claimed for it.
	struct FDecalBindlessEntry
	{
		std::uint64_t      TextureKey = 0; ///< `FRHITextureHandle`'s two words, packed.
		std::uint32_t      Slot       = KInvalidBindlessIndex;
		FRHITextureHandle  Texture{};
	};
	std::vector<FDecalBindlessEntry> DecalBindless;

	/// @brief The storage buffer the pass reads (`DecalRecords.size() * 176 B`, grown geometrically).
	FRHIBufferHandle DecalBuffer{};
	std::uint64_t    DecalBufferCapacityBytes = 0;

	/// @brief `true` while `DecalBuffer`'s contents do NOT yet reflect `DecalRecords`.
	///
	/// R16 (the per-frame path performs no blocking upload) is why this exists. A level's decals are
	/// STATIC authoring data, so `DecalRecords` changes only when the level really authors a different
	/// set -- `SceneRenderer::PublishDecals` already compares the published list byte for byte and calls
	/// `SetDecals` only on a real edit. `AddDecalPass` used to re-upload the whole table on EVERY frame
	/// regardless, and because the buffer was `GpuOnly` that was one `CopyThroughStaging` + `WaitFence`
	/// per frame, i.e. exactly the steady-state stall R16 forbids.
	///
	/// The pair (this flag, `ERHIMemoryUsage::CpuToGpu`) is the whole fix, and BOTH halves matter:
	///   * the flag makes a steady-state frame do ZERO work (no memcpy, no barrier, no upload), which is
	///     what makes the record table's content and its GPU copy provably the same bytes;
	///   * `CpuToGpu` makes the frame that DOES change the table a persistently mapped memcpy + flush
	///     (`VulkanResources.cpp:935-951`) instead of a staging copy + fence wait -- so a future
	///     dynamically edited decal set uploads at zero blocking cost too, and never needs this
	///     mechanism re-designed around a staging ring.
	///
	/// It is set where the contents become stale (`SetDecals` on a real publish, a (re)created buffer,
	/// which holds undefined bytes) and cleared only by a successful upload.
	bool bDecalBufferDirty = false;

	/// @brief How many bindless slots the decals own right now (the leak observable).
	std::uint32_t DecalClaimedSlots = 0;

	/// @brief The PSO cache (`FindDecalPipeline` scans it; there are at most a handful of entries).
	std::vector<FDecalPipelineEntry> DecalPipelines;

	/// @brief The compiled SPIR-V is kept so a DEFERRED PSO (a colour format seen later) can still be built.
	///
	/// W3-R3 grew the fragment ladder from two variants to four: the cascade atlas (`GD_DECAL_CSM_SHADOW`)
	/// and the LOCAL LIGHT table (`GD_DECAL_LOCAL_LIGHTS`) are independent bits, so the cache is keyed by the
	/// PAIR rather than by one of them. Round 4 added the blend recipe as a THIRD bit
	/// (`GD_DECAL_MODULATE`, UE's `BLEND_Modulate`), so there are now eight. The vertex stage is shared by
	/// all eight (it only places the OBB).
	std::vector<std::uint32_t> DecalVertexSpirv;
	struct FDecalSpirvEntry
	{
		bool                      bCsm        = false;
		bool                      bLocalLights = false;
		bool                      bModulate    = false;
		std::vector<std::uint32_t> Spirv;
	};
	std::vector<FDecalSpirvEntry> DecalFragmentSpirv;

	/// @brief The main colour view's decal target, captured by `SetupPassesForFrame`'s view loop.
	///
	/// The decal pass is recorded AFTER the per-view loop (so it is ordered behind every view that wrote the
	/// colour), which means the loop has to hand it the handles it published. The graph handles are the view's
	/// own imports, so the RDG resolves the same resources the draw used; `bDecalViewValid` is the "a colour
	/// view 0 really recorded a linear-HDR draw this frame" switch.
	bool               bDecalViewValid = false;
	FRDGTextureHandle  DecalColorGraph{};
	FRDGTextureHandle  DecalDepthGraph{};
	FRHIExtent2D       DecalExtent{};
	FMat4              DecalViewProj = FMat4::Identity();
	FRHIBufferHandle   DecalEnvBlock{};
	FRHIBufferHandle   DecalShadowBlock{};
	FRHITextureHandle  DecalShadowAtlas{};
	FRDGTextureHandle  DecalShadowAtlasGraph{};
	/// @brief The frame's clustered light TABLE (`binding = 13`, storage slot 1) the decal stage shades with.
	///
	/// An interior oil stain / safety marking would otherwise be lit by the sun plus the hemisphere alone and
	/// read as a dark smudge under a lamp, which is exactly the "the decals are invisible in the hall" report.
	FRHIBufferHandle   DecalLocalLights{};
	FTaskHandle        DecalDrawTask{};

	/// @brief One-shot diagnostics (never per frame).
	bool bDecalArmLogged   = false;
	bool bDecalLostLogged  = false;

	// ════════════════════════════════════════════════════════════════════════════════════════════════
	// W3-R3: THE REFLECTION-PROBE IBL CHANNEL + THE VoxelSDF DFAO CHANNEL
	// ════════════════════════════════════════════════════════════════════════════════════════════════
	//
	// Both channels are ONE publication (`SetReflectionProbes` / `SetVoxelSdfAo`) plus the pose of a bit in
	// the draw variant. The probes ride the environment block (see `FGPUDrivenEnvironmentBlock`), so a probe
	// costs no descriptor at all; the DFAO clipmaps are the only new Set 0 sampled bindings, and the module
	// binds as many cascades as the variant has room for (`ComputeGpuDrivenDrawLayout`'s
	// `VoxelSdfCascadeCount`).

	/// @brief The published probes, `std140` packed (the order the producer published them in).
	std::vector<FGPUDrivenReflectionProbeGpu> ReflectionProbes;

	/// @brief The published DFAO channel (its `Cascades[i].ClipmapTexture` are the producer's live handles).
	FGPUDrivenVoxelSdfAoDesc VoxelSdfAo{};

	/// @brief The `1 x 1 x 1` `+MaxDistance` R8 3D texture a cascade slot falls back to.
	///
	/// A Set 0 sampled slot whose descriptor type is `sampler3D` MUST hold a 3D view, and a cascade can go
	/// away between the frame that compiled the variant and the frame that records it (the ring resets on a
	/// teleport and answers an EMPTY handle until the clear completes). Binding such a slot to a 2D texture
	/// is a validation error; binding it to this constant "far field" image is the documented degrade.
	FRHITextureHandle SdfFallbackTexture{};

	/// @brief What `GetIndirectRadianceStats` answers (`bActive` is set only when the variant really armed).
	FGPUDrivenIndirectRadianceStats IndirectRadianceStats{};

	/// @brief One-shot diagnostics for the two channels (never per frame).
	bool bReflectionProbeLogged = false;
	bool bVoxelSdfAoLogged      = false;
	bool bVoxelSdfAoWarned      = false;
	bool bReflectionProbeArmLogged = false;

	/// @brief `true` when the last colour frame really compiled / selected `GD_VOXEL_SDF_AO`.
	bool bVoxelSdfAoActive = false;

	/// @brief Creates the fallback 3D texture (idempotent; `false` when the device refused it).
	[[nodiscard]] bool EnsureSdfFallbackTexture();

	/// @brief Packs a published reflection probe into its `std140` record.
	static FGPUDrivenReflectionProbeGpu PackReflectionProbe(
		const FGPUDrivenReflectionProbeDesc& Probe) noexcept;

	/// @brief Fills the environment block's two W3-R3 sections (identity when nothing is published).
	void FillIndirectRadianceAux(FGPUDrivenEnvironmentBlock& Block, std::uint32_t FrameIndex) const noexcept;

	// -- W3-4: the Wave-3 switches, the host task system and the counters ---------------------
	//
	// The switches default to the pre-Wave-3 behaviour and are exposed through `IGPUDrivenService`. The
	// counters below are what `GetWave3Stats` reports: `bHierarchyActive` / `bSwRaster` are set ONLY when a
	// resident table / pass really exists, so "asked for but unavailable" is a distinct, logged state instead
	// of a silent no-op (the Zero Silent Failure red line).
	bool         bSwRasterEnabled       = false;
	bool         bHierarchyTraversal    = false;
	bool         bMaterialTileBinning   = false;
	bool         bPreciseProjection     = true;
	bool         bNormalConeCull        = false;
	bool         bLodDither             = false;
	FTaskSystem* HostTasks              = nullptr;
	mutable FGPUDrivenWave3Stats Wave3Stats{};

	/// @brief Monotone total of clusters the GPU normal cone rejected (NM-10).
	///
	/// Written by `DrainCountStats` (which runs on the frame thread) and read by `RefreshWave3Stats`, so it is
	/// a plain member: the drain is the only writer and the two never run concurrently.
	std::uint64_t LastBackFaceCulledClusters = 0u;

	/// @brief Recomputed from the live tables before `GetWave3Stats` answers (never blocks).
	void RefreshWave3Stats() const noexcept;

	/// @brief Fills the per-view `FGPUDrivenCullView::LodParams` tuple from the view + the switches.
	void FillWave3LodParams(const FGPUDrivenViewState& View, FVec4& OutLodParams) const noexcept;

	/// @brief `true` between `Startup` and `Shutdown`: the registry only accepts hooks while installed.
	bool bInstalled = false;

	// ════════════════════════════════════════════════════════════════════════════════════════════════
	// THE SHADER DEBUG VIEW (`EGPUDrivenDebugViewType`)
	// ════════════════════════════════════════════════════════════════════════════════════════════════
	//
	// The view is a VIEWER property, not a material / instance / level one, so it lives on the module
	// (one per process today) and reaches the fragment stage through the environment block's reserved
	// `GroundBounce.w` lane -- no UBO growth, no std140 field shift, no per-variant shader compile.

	/// @brief The `SetDebugView` value (`None` until an explicit caller asks for a channel).
	EGPUDrivenDebugViewType DebugView = EGPUDrivenDebugViewType::None;

	/// @brief `true` once `SetDebugView` was called: an explicit API call beats the CVar from then on.
	bool bDebugViewPinned = false;

	/// @brief One-shot log (never per frame): which debug view this process really renders.
	bool bDebugViewLogged = false;
};

} // namespace Maho::GPUDriven