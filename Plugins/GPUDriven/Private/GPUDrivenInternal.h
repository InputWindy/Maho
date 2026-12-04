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
/// Set 0 groups this plugin uses (fixed by `IRHI.h` 搂KMax*Bindings, never overlapping):
///   StorageBuffer  binding 12 = instances   13 = mesh ranges   14 = draw commands   15 = draw count
#pragma once

#include <Core/Module/Module.h>
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/IGPUDrivenStage.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
// The TLAS is built through the header-only `SpatialAccel.Interfaces` ABI: `FSpatialBvh` is a VALUE (its
// arrays are std::vectors the plugin fills from a pure function), so this include costs ZERO link
// dependency and `SpatialAccel.dll` stays resolved at RUN time through `Maho::GetSpatialAccel()`.
#include <SpatialAccel/ISpatialAccel.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::GPUDriven
{

// 鈹€鈹€ Set 0 storage-buffer slots (the four fixed groups of `IRHI.h`) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

inline constexpr std::uint32_t KInstanceBinding = KStorageBufferBindingBase + 0; ///< 12
inline constexpr std::uint32_t KMeshRangeBinding = KStorageBufferBindingBase + 1; ///< 13
inline constexpr std::uint32_t KCommandBinding   = KStorageBufferBindingBase + 2; ///< 14
inline constexpr std::uint32_t KCountBinding     = KStorageBufferBindingBase + 3; ///< 15

/// @brief How many Set 0 storage buffers every pipeline here declares (so one layout serves all).
inline constexpr std::uint32_t KGPUDrivenStorageBufferCount = 4;

// 鈹€鈹€ The optional multi-stream bits the draw pipeline keys on 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

/// @brief `FDrawPipelineKey::StreamMask` bit 0: the pool's geometry carries a `Tangent` element.
inline constexpr std::uint32_t KStreamMaskTangent = 1u;

/// @brief `FDrawPipelineKey::StreamMask` bit 1: the pool's geometry carries a `Color` element.
inline constexpr std::uint32_t KStreamMaskColor = 2u;

// ── The SHADING / DEPTH variant bits of one draw pipeline ─────────────────────────────────────────
//
// They live in the PSO key (not in a uniform) because every one of them changes COMPILED state: the
// fragment source (`#define GD_LINEAR_OUTPUT` / `GD_CSM_SHADOW`), the depth compare op or the depth bias.
// A variant that is not in the key would silently share a pipeline with a different contract -- which is
// exactly the class of bug that made `PositionOnly` rebind the opaque PSO before the key existed.

/// @brief `FGPUDrivenViewDesc::bLinearOutput`: physical linear HDR + hemisphere sky ambient.
inline constexpr std::uint32_t KDrawVariantLinearOutput = 1u;

/// @brief The view samples a cascade shadow atlas (`ShadowCascadeCount > 0` and a valid atlas).
inline constexpr std::uint32_t KDrawVariantCsmShadow = 2u;

/// @brief `FGPUDrivenViewDesc::bStandardDepthCompare`: `LessOrEqual` + a `1.0` depth clear.
inline constexpr std::uint32_t KDrawVariantStandardDepth = 4u;

/// @brief `FGPUDrivenViewDesc::bDepthBias`: the CSM constant / slope depth bias.
inline constexpr std::uint32_t KDrawVariantDepthBias = 8u;

/// @brief The number of cascades a shadow atlas may hold (a `2 x 2` tile grid).
inline constexpr std::uint32_t KGPUDrivenCsmCascades = 4u;

/// @brief The depth bias a CSM caster uses (the same pair `Terrain` bakes, so the two agree to the bit).
inline constexpr float KGPUDrivenDepthBiasConstant = 1.5f;
inline constexpr float KGPUDrivenDepthBiasSlope    = 2.25f;

/// @brief The bounds of the default (neutral) values the lazy extension streams are filled with.
///
/// A tangent's `w` is the handedness (+1), never 0 (a 0 handedness makes a TBN frame degenerate); a vertex
/// colour's neutral value is opaque WHITE, which is the multiplicative identity of the shading term.
inline constexpr FVec4 KDefaultTangent{ 1.0f, 0.0f, 0.0f, 1.0f };
inline constexpr FVec4 KDefaultColor{ 1.0f, 1.0f, 1.0f, 1.0f };

// 鈹€鈹€ `DrawPipeline`'s cache key 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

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

	/// @brief `KDrawVariant*` bits: linear HDR output / CSM shadow sampling / standard depth / bias.
	///
	/// It is part of the key because every bit changes COMPILED state (the fragment source, the compare op
	/// or the depth-bias state), never a runtime value.
	std::uint32_t          VariantFlags = 0;

	[[nodiscard]] bool operator==(const FDrawPipelineKey& Rhs) const noexcept
	{
		return ColorFormat == Rhs.ColorFormat && DepthFormat == Rhs.DepthFormat
			&& PassType == Rhs.PassType && StreamMask == Rhs.StreamMask
			&& FactoryTypeId == Rhs.FactoryTypeId && VariantFlags == Rhs.VariantFlags;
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

// 鈹€鈹€ `binding = 13`: one mesh range (std430, 80 B stride) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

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

	/// @brief `xyz` = the parent GROUP's joint local sphere centre, `w` = its radius.
	FVec4 ParentBounds{};
};

inline constexpr std::uint32_t KMeshRangeBytes = 80;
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
static_assert(sizeof(FGPUDrivenMeshRangeGpu) == KMeshRangeBytes,
	"FGPUDrivenMeshRangeGpu must stay exactly 80 B (uvec4 + vec4 x4)");
static_assert(offsetof(FGPUDrivenMeshRangeGpu, LocalBounds) == 48,
	"the LOD spheres must sit at byte 48: a shifted offset makes every cluster project the wrong sphere");

// 鈹€鈹€ `binding = 12`: one instance (std430, 112 B stride) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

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

inline constexpr std::uint32_t KInstanceBytes = 112;
static_assert(sizeof(FGPUDrivenInstanceGpu) == KInstanceBytes,
	"FGPUDrivenInstanceGpu must stay exactly 112 B (mat4 + vec4 x2 + uvec4)");
static_assert(std::is_trivially_copyable_v<FGPUDrivenInstanceGpu>,
	"the instance table is one raw memcpy / UploadBuffer");

/// @brief Ring slots (one per frame in flight) every per-slot GPU table is indexed by.
///
/// It is a NAMESPACE constant (not a class member) on purpose: the visibility-buffer and streaming tables are
/// declared before the class reaches its own `KMaxSlots`, and a data-member declaration cannot see a member
/// declared later.
inline constexpr std::size_t KGPUDrivenRingSlots = 16;

// 鈹€鈹€ Push constants 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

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
	/// of growing this block: `FGPUDrivenCullView` stays a fixed 208 B (the cull and the Phase-2 re-test both
	/// read it, and a grown block would have to be re-validated against both kernels' offsets).
	FVec4 CameraPos{};

	/// @brief `x` = instance count, `y` = per-bucket capacity, `z` = range count, `w` = occlusion armed.
	FVec4 Params{};

	/// @brief The TLAS hierarchy gate: `x` = armed (`0` / `1`), `y` = mask texture WIDTH in texels,
	///        `z` = TLAS node count (the dispatch bound), `w` = the mask texture HEIGHT in texels.
	///
	/// It rides at the END of this block on purpose: every existing field keeps its byte offset, so the
	/// Phase-2 / feedback kernels (which declare the same block name) keep reading identical bytes.
	FVec4 BvhParams{};
};

inline constexpr std::uint32_t KCullViewBytes = 208;
static_assert(sizeof(FGPUDrivenCullView) == KCullViewBytes,
	"FGPUDrivenCullView must stay exactly 208 B (vec4 x8 + mat4 + vec4)");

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

inline constexpr std::uint32_t KCullPushBytes = 16;
static_assert(sizeof(FGPUDrivenCullPush) == KCullPushBytes, "the cull push block is one vec4");

/// @brief The draw pipeline's block: `ViewProj` + light + camera (96 B, inside the 128 B floor).
struct FGPUDrivenDrawPush
{
	FMat4 ViewProj;
	FVec4 LightDir{ 0.35f, 0.86f, 0.36f, 0.0f };
	FVec4 CameraPos{};
};

inline constexpr std::uint32_t KDrawPushBytes = 96;
static_assert(sizeof(FGPUDrivenDrawPush) == KDrawPushBytes,
	"FGPUDrivenDrawPush must stay exactly 96 B (mat4 + vec4 x2)");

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

/// @brief One material record INSIDE the resolve block (identical to `FGPUDrivenMaterialGpu`, 64 B).
///
/// It is spelled as its own type because the resolve block is declared before the module's material table
/// (`FGPUDrivenMaterialGpu` lives with the module), and the two are filled field by field from each other.
/// The `static_assert` below is what keeps them byte-identical: a `std140` struct is `vec4 x3 + 2 float +
/// 2 uint` here, exactly like the SSBO record the forward path uploads.
struct FGPUDrivenVisMaterial
{
	FVec4 BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4 Emissive{ 0.0f, 0.0f, 0.0f, 0.0f };
	float Roughness = 0.5f;
	float Metalness = 0.0f;
	std::uint32_t AlbedoSlot = KInvalidBindlessIndex;
	std::uint32_t Flags = 0;
	FVec4 Reserved{};
};

static_assert(sizeof(FGPUDrivenVisMaterial) == 64u,
	"an inline resolve material must be exactly 64 B, like the forward path's SSBO record");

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

	/// @brief The inline material records (`std140`-compatible: vec4 x3 + 2 float + 2 uint == 64 B).
	FGPUDrivenVisMaterial Materials[KVisResolveMaterialCapacity]{};
};

inline constexpr std::uint32_t KVisResolveViewBytes = 144u + 64u * KVisResolveMaterialCapacity;
static_assert(sizeof(FGPUDrivenVisResolveView) == KVisResolveViewBytes,
	"FGPUDrivenVisResolveView must mirror the resolve shader's block byte for byte");
static_assert(offsetof(FGPUDrivenVisResolveView, MaterialParams) == 128,
	"the material count sits at byte 128, immediately before the inline records");
static_assert(offsetof(FGPUDrivenVisResolveView, Materials) == 144,
	"the inline material records start at byte 144 (16-byte aligned, like std140 demands)");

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

inline constexpr std::uint32_t KVisVertexBytes = 16;
static_assert(sizeof(FGPUDrivenVisVertex) == KVisVertexBytes,
	"FGPUDrivenVisVertex must stay exactly 16 B (8 + 4 + 4): the resolve shader reads uvec4 strides");

// 鈹€鈹€ The stage-hook table 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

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

inline constexpr std::uint32_t KScatterEntryBytes = 128;
static_assert(sizeof(FGPUDrivenScatterEntry) == KScatterEntryBytes,
	"FGPUDrivenScatterEntry must stay exactly 128 B (uvec4 + mat4 + vec4 x2 + uvec4)");
static_assert(std::is_trivially_copyable_v<FGPUDrivenScatterEntry>,
	"the scatter batch is one memcpy into a persistently mapped buffer");

/// @brief Push block of the scatter kernel: `x` = entry count, `y` = scene capacity.
struct FGPUDrivenScatterPush
{
	FVec4 Params;
};
static_assert(sizeof(FGPUDrivenScatterPush) == 16, "the scatter push block is one vec4");

// 鈹€鈹€ The mega-pool sub-allocator 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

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

	// ── APPENDED (see `FGPUDrivenViewDesc`): the shading / depth / shadow contract of this view ────

	/// @brief Physical linear HDR output instead of the legacy `pow(1/2.2)` encoding.
	bool        bLinearOutput = false;

	/// @brief Standard `[0, 1]` depth compare (`LessOrEqual`) instead of the engine's Reverse-Z.
	bool        bStandardDepthCompare = false;

	/// @brief Bake the CSM constant / slope depth bias into the depth-only pipeline.
	bool        bDepthBias = false;

	/// @brief The OPTIONAL cascade shadow atlas this view samples (invalid = unshadowed).
	FRHITextureHandle ShadowAtlas{};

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

inline constexpr std::uint32_t KShadowBlockBytes = 336;
static_assert(sizeof(FGPUDrivenShadowBlock) == KShadowBlockBytes,
	"FGPUDrivenShadowBlock must stay exactly 336 B (4 mat4 + 4 vec4 + vec4)");
static_assert(std::is_trivially_copyable_v<FGPUDrivenShadowBlock>,
	"the shadow block is one memcpy into a persistently mapped ring slot");

// 鈹€鈹€ The built-in vertex factory (`IVertexFactory`) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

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

// 鈹€鈹€ The module 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€

/// @brief One material on the GPU (std430, 64 B).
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

	/// @brief Reserved flags (`0` today); keeps the record 16-byte aligned for the trailing vec4.
	std::uint32_t Flags = 0;

	/// @brief Reserved tail (keeps the stride at exactly 64 B).
	FVec4 Reserved{};
};

inline constexpr std::uint32_t KMaterialRecordBytes = 64;
static_assert(sizeof(FGPUDrivenMaterialGpu) == KMaterialRecordBytes,
	"FGPUDrivenMaterialGpu must stay exactly 64 B (vec4 x3 + 2 floats + 2 uints)");
static_assert(offsetof(FGPUDrivenMaterialGpu, AlbedoSlot) == 40,
	"the albedo slot sits at byte 40 in the GLSL `struct Material` too: a shifted offset reads Flags as a slot");

class FGPUDrivenModule;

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
{
public:
	FGPUDrivenModule();
	~FGPUDrivenModule() override;

	FGPUDrivenModule(const FGPUDrivenModule&)            = delete;
	FGPUDrivenModule& operator=(const FGPUDrivenModule&) = delete;

	// 鈹€鈹€ IModule 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// 鈹€鈹€ IGPUDrivenService 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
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

	// 鈹€鈹€ Hierarchical (TLAS) instance culling 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	void SetHierarchicalCullingEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsHierarchicalCullingEnabled() const noexcept override;
	[[nodiscard]] FGPUDrivenBvhStats GetLastFrameBvhStats() const noexcept override;

	[[nodiscard]] FGPUDrivenFrameStats GetLastFrameStats() const noexcept override;
	bool GetGpuVisibleCount(std::uint32_t ViewIndex, std::uint32_t& OutVisible) override;
	bool GetGpuDeferredCount(std::uint32_t ViewIndex, std::uint32_t& OutDeferred) override;
	bool GetGpuBucketCounts(std::uint32_t ViewIndex,
		std::uint32_t (&OutCounts)[KGPUDrivenBucketCount]) override;

	// 鈹€鈹€ IGPUDrivenStageRegistry 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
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

	// 鈹€鈹€ IGPUDrivenVertexFactoryAccess (P3.4: the pool AS a standard `FMeshGeometry`) 鈹€鈹€鈹€鈹€鈹€
	[[nodiscard]] FMeshGeometry GetPoolGeometry() const noexcept override;
	[[nodiscard]] const IVertexFactory* GetActiveVertexFactory() const noexcept override;
	void SetVertexFactory(const IVertexFactory* CustomFactory) override;

	// 鈹€鈹€ IGPUDrivenVisibilityAccess (P3.5a: the VisBuffer as a zero-coupling product) 鈹€鈹€鈹€鈹€鈹€
	[[nodiscard]] FRHITextureHandle GetVisibilityTexture(std::uint32_t ViewIndex = 0) const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetPoolPositionBuffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetPoolNormalBuffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetPoolUV0Buffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetPoolIndexBuffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetMeshRangeBuffer() const noexcept override;
	[[nodiscard]] FRHIBufferHandle GetInstanceBuffer(std::size_t Slot) const noexcept override;

	// 鈹€鈹€ Virtual-geometry streaming (P3.5b) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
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
	/// @param ViewBlock The view uniform block: the CPU fallback (Mobile 1.1) replays the SAME frustum the
	///                  cull kernel would have tested, so it must not re-derive one.
	/// @param Pipeline  The PSO this draw uses (derived from `Geometry` + `PassType` + `StreamMask`).
	/// @param Geometry  The pool snapshot the factory derives the vertex bindings from.
	/// @param Factory   The vertex factory that binds the streams (never `nullptr`; the caller owns it).
	/// @param PassType  `Default` (all streams + fragment stage) or `PositionOnly` (depth-only pipeline).
	/// @param bDepthOnly When true the pass owns NO colour attachment (and the pipeline has no FS).
	FTaskHandle AddDrawPass(IRDGBuilder& Rdg, FRDGTextureHandle Color, FRDGTextureHandle Depth,
		FRDGBufferHandle Scene, FRDGBufferHandle MeshRangesGraph, FRDGBufferHandle Commands,
		FRDGBufferHandle Count, FTaskHandle Dependency, const FGPUDrivenDrawPush& DrawPush,
		const FGPUDrivenCullView& ViewBlock, FRHIExtent2D Extent, bool bClear, std::string_view Name,
		FRHIPipelineHandle Pipeline, const FMeshGeometry& Geometry, EVertexFactoryPassType PassType,
		const IVertexFactory* Factory, bool bDepthOnly, const FGPUDrivenPassOptions& Options,
		FRHITextureHandle ShadowAtlas = {}, FRHIBufferHandle ShadowBlock = {});

	/// @brief The whole post-draw occlusion chain for view 0: depth->RGBA8, the HZB levels, the Phase-2
	///        re-test of the deferred queue, and the second draw that appends what it recovers.
	///
	/// One METHOD instead of an inline block: it has to sit inside a four-deep loop nest, and adding passes
	/// there by text insertion is how the Phase-2 wiring was silently lost twice.
	/// @param Draw1Task The first draw's task: the depth conversion must observe THAT draw's writes, and
	///                  every level of the chain hangs off the level before it.
	/// @param PreviousHzbGraph The pyramid Phase 1 sampled (its `OccluderGraph`): Phase 2 re-derives the
	///                  deferred set as "occluded by this one, not occluded by the current one".
	/// @return `true` when the chain (and the second draw) was recorded.
	bool AddOcclusionChainAndPhase2(IRDGBuilder& RDG, FRDGTextureHandle Color, FRDGTextureHandle Depth,
		FRDGBufferHandle Scene, FRDGBufferHandle MeshRangesGraph, FRDGBufferHandle Commands,
		FRDGBufferHandle Count, FTaskHandle Draw1Task, FRDGTextureHandle PreviousHzbGraph,
		const FGPUDrivenDrawPush& DrawPush, FRHIExtent2D Extent, const FGPUDrivenCullView& ViewBlock,
		std::uint32_t ViewIndex, std::size_t Slot, std::size_t ChainParity, bool bChainReady,
		std::string_view SecondDrawName, FRHIPipelineHandle Pipeline, const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType, const IVertexFactory* Factory,
		const FGPUDrivenPassOptions& Options, FRHITextureHandle ShadowAtlas = {},
		FRHIBufferHandle ShadowBlock = {});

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

	// 鈹€鈹€ Called by the draw feature 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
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

	/// @brief The CPU twin of the shaders' `PassesClusterLodCut` (Mobile 1.1 has no indirect path).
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

	/// @brief Creates (or reuses) the DRAW pipeline for one `(formats, pass type, stream mask, factory)`.
	///
	/// Keyed by the FULL input contract, not only the attachment formats: a depth-only pass and a
	/// multi-stream pass against the SAME targets must never share a handle (their vertex layouts and
	/// shader variants differ), and neither may a custom factory's layout. The PSO itself stays cached by
	/// the renderer, so a repeated frame is a cache hit with no shader work.
	/// @param VariantFlags `KDrawVariant*` bits (linear HDR / CSM shadow / standard depth / depth bias).
	bool EnsureDrawPipeline(const FMeshGeometry& Geometry, ERHIFormat ColorFormat,
		ERHIFormat DepthFormat, EVertexFactoryPassType PassType, std::uint32_t StreamMask,
		std::uint32_t VariantFlags);

	/// @brief The cached PSO for exactly this input contract, or an invalid handle.
	[[nodiscard]] FRHIPipelineHandle FindDrawPipeline(ERHIFormat ColorFormat,
		ERHIFormat DepthFormat, EVertexFactoryPassType PassType, std::uint32_t StreamMask,
		std::uint32_t VariantFlags) const noexcept;

	/// @brief The stream-mask bits `EnsureDrawPipeline` / the shader variants key on.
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

	/// @brief Lazily creates the optional `Tangent` / `Color` pool buffers and back-fills every resident
	///        vertex with the neutral default (`Tangent = {1,0,0,1}`, `Color = {1,1,1,1}`).
	///
	/// The lazy half is a hard requirement: until the first registration that carries one of those streams
	/// the pool allocates nothing and uploads nothing for it, so a scene that never uses them pays ZERO
	/// bytes -- which is what keeps P1.2's exact `272 B per cube` assertion true. The back-fill half is the
	/// other requirement: enabling the stream must not change what an already-registered mesh renders.
	bool EnableExtensionStreams(bool bTangent, bool bColor);

	/// @brief Pushes the mesh range table to the GPU (called after a successful `RegisterMesh`).
	bool UploadMeshRanges();

	/// @brief Destroys the pipelines, the shader blobs and the range buffer.
	void ReleasePipelineResources();

	IRenderService* Render = nullptr;
	IRHI*           RHI    = nullptr;

	FGPUDrivenDrawFeature Feature;

	// 鈹€鈹€ Configuration / lifetime 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	std::uint32_t MaxInstances  = 0;
	std::uint32_t MaxMeshRanges = 0;
	std::size_t   SlotCount     = 0;
	bool          bResourcesReady   = false;
	bool          bIndirectSupported = false;

	// 鈹€鈹€ The mega pool (CPU mirror + the shared GPU buffers) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// FIVE SoA streams: the three quantized ones every mesh has (Position / Normal / UV0) and two OPTIONAL
	// float4 streams (Tangent / Color). The optional pair is allocated and uploaded LAZILY -- only once a
	// registration carries the stream -- so a pool that never uses them pays 0 B of memory and 0 B of
	// upload, which is exactly the shape P1.2's byte counter asserts.
	std::vector<FGPUDrivenQuantizedPosition> PoolPositions;
	std::vector<FGPUDrivenQuantizedNormal>   PoolNormals;
	std::vector<std::uint32_t>               PoolUV0;   ///< packed UNORM16 x2
	std::vector<FVec4>                       PoolTangents; ///< EMPTY until the tangent stream is enabled
	std::vector<FVec4>                       PoolColors;   ///< EMPTY until the colour stream is enabled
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

	// 鈹€鈹€ Visibility Buffer (the Nanite terminal form: rasterize TWO integers, shade ONCE) 鈹€鈹€鈹€鈹€
	/// @brief Per-view `R32G32_UInt` visibility targets (`ColorAttachment | Sampled | Storage`).
	///
	/// `LiveVisibilityBufferMask` is what `GetVisibilityTexture` answers from, so a caller can never be handed
	/// a texture from a view that is not in the mode. Both die with the device in `ReleaseGpuResources`.
	std::array<FRHITextureHandle, KGPUDrivenMaxViews> VisBufferTextures{};

	/// @brief The extent each view's visibility target was created for (`0` = not created yet).
	std::array<std::uint32_t, KGPUDrivenMaxViews> VisBufferWidths{};
	std::array<std::uint32_t, KGPUDrivenMaxViews> VisBufferHeights{};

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
		const FMeshGeometry& Geometry, const IVertexFactory* Factory);

	/// @brief Records Pass 2: the full-screen triangle that reads the visibility target and writes `Color`.
	FTaskHandle AddVisResolvePass(IRDGBuilder& RDG, FRDGTextureHandle VisTexture, FRDGTextureHandle Color,
		FRDGBufferHandle Scene, FTaskHandle Dependency, const FGPUDrivenVisResolveView& ResolveView,
		FRHIExtent2D Extent, std::size_t Slot, std::uint32_t ViewIndex, bool bClear,
		std::string_view Name, FRHIPipelineHandle Pipeline);

	// 鈹€鈹€ The virtual-geometry page pool (P3.5b) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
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
	};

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
	};

	std::vector<FStreamingAsset> StreamingAssets;
	std::uint64_t                StreamingPoolBudgetBytes = 64ull * 1024ull * 1024ull;
	std::uint64_t                StreamingPoolUsedBytes   = 0;
	FGPUDrivenStreamingStats     StreamingStats{};
	std::array<FRHIBufferHandle, KGPUDrivenRingSlots> StreamingFeedbackBuffers{};
	std::uint64_t                StreamingFeedbackCapacityBytes = 0;
	FRHIComputePipelineHandle    StreamingFeedbackPipeline{};
	std::vector<std::uint32_t>   StreamingFeedbackSpirv;

	/// @brief How many pages one frame may stream in (the upload budget).
	std::uint32_t StreamingPagesPerFrame = 4;

	/// @brief `true` once at least one streaming asset is registered (the feedback pass then records).
	[[nodiscard]] bool HasStreamingWork() const noexcept;

	/// @brief Recomputes `StreamingStats` from the live residency table (never blocks, never touches the GPU).
	void RefreshStreamingStats() noexcept;

	/// @brief The page index that owns cluster `ClusterIndex` of `Asset` (`0xFFFFFFFFu` when none).
	[[nodiscard]] static std::uint32_t FindPageOfCluster(const FStreamingAsset& Asset,
		std::uint32_t ClusterIndex) noexcept;

	/// @brief Compiles the feedback kernel and creates this slot's `GpuToCpu` feedback buffer (idempotent).
	bool EnsureStreamingResources(std::size_t Slot);

	/// @brief Reads this slot's feedback WITHOUT blocking, streams pages in under the budget, evicts LRU.
	void PumpStreaming(std::size_t Slot);

	/// @brief Streams ONE page in (allocates its pool window, quantizes it, uploads it, clears its flags).
	bool StreamPageIn(FStreamingAsset& Asset, FStreamingPage& Page);

	/// @brief Returns ONE page's window and marks its clusters `NotResident`.
	void EvictPage(FStreamingAsset& Asset, FStreamingPage& Page);

	/// @brief Recomputes `KMeshRangeFlagHasUnresidentChildren` + the residency bits of one asset's ranges.
	void RefreshStreamingRangeFlags(FStreamingAsset& Asset);

	/// @brief Uploads `Count` range records starting at `FirstRangeId` (a delta, never the whole table).
	bool UploadStreamingRanges(std::uint32_t FirstRangeId, std::uint32_t Count);

	/// @brief One record of the CPU's `ReadFileRange` page cache (diagnostics: proves only pages were read).
	std::uint64_t StreamingBytesRead = 0;

	/// @brief The OPTIONAL extension streams (`Float4` each). Created only by `EnableExtensionStreams`.
	FRHIBufferHandle TangentBuffer{};
	FRHIBufferHandle ColorBuffer{};

	/// @brief `true` once a registration carried a tangent / colour stream (and the buffer exists).
	bool bTangentStreamActive = false;
	bool bColorStreamActive   = false;

	std::size_t VertexCapacity = 0;
	std::size_t IndexCapacity  = 0;

	// 鈹€鈹€ The GPU scene 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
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
	/// again K frames later would otherwise hold a scene from K frames ago 鈥?the stale-scene bug this log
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

	// ── Hierarchical (TLAS) instance culling — the `SpatialAccel` bridge ─────────────────────
	//
	// The whole path is LATE-BOUND: `Maho::GetSpatialAccel()` is asked on the frame it is needed, so a
	// process that never installs `SpatialAccel.dll` runs the flat cull with zero cost and zero error.
	// Nothing below is created unless the plugin is present, the caller left the switch on, and a TLAS
	// really exists -- `BvhStats.bActive` is exactly that conjunction.

	/// @brief The caller's switch (`SetHierarchicalCullingEnabled`, default `true`).
	bool bHierarchicalCulling = true;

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

	// 鈹€鈹€ Pipelines / shader blobs 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	FRHIComputePipelineHandle CullPipeline{};
	FRHIComputePipelineHandle ScatterPipeline{};

	/// @brief Every draw PSO this module has built, keyed by its FULL vertex-input contract.
	///
	/// A small vector (not a map) on purpose: the live set is a handful of entries (two pass types x the
	/// stream combinations x the attachment formats a project actually uses), so a linear scan is both
	/// faster and allocation-free in the steady state, and the cache never re-hashes a pointer key.
	std::vector<FDrawPipelineEntry> DrawPipelines;

	std::vector<std::uint32_t> CullSpirv;
	std::vector<std::uint32_t> ScatterSpirv;
	bool                       bPipelinesReady = false;

	// 鈹€鈹€ The vertex factory (P3.4) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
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

	/// @brief Per material id: the bindless Set 1 slot it owns (`KInvalidBindlessIndex` when none).
	///
	/// Kept beside the record (not inside it) because it is the ONLY thing `UnregisterMaterial` has to hand
	/// back to the RHI: the GPU mirror is rewritten on every upload, so the ownership ledger lives here.
	std::vector<std::uint32_t>         MaterialBindlessSlots;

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

	FGPUDrivenHookTable Hooks;

	/// @brief `true` between `Startup` and `Shutdown`: the registry only accepts hooks while installed.
	bool bInstalled = false;
};

} // namespace Maho::GPUDriven
