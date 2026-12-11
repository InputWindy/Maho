/// @file
/// @brief The `SceneRenderer` plugin's SHARED internals: every constant, POD record and pure helper
///        the plugin's translation units agree on, plus the ONE declaration of
///        `FSceneRendererModule` (`IModule` + `IRenderFeature` + the two `IGPUDrivenStageHook`s).
///
/// ## Why this header exists
///
/// The plugin used to be ONE 6,932-line translation unit. It is now SIX (.cpp) files, each owning one
/// render responsibility -- module lifecycle / geometry feeding / lighting + views / GI + SDF /
/// virtual shadow maps -- the same way a deferred renderer splits its per-pass work. Splitting by
/// MEMBER FUNCTION keeps the runtime free of any new indirection (no virtual dispatch, no callback, no
/// cross-object hop): the compiler still sees one class, and the split is a source-layout decision only.
///
/// ## What is DIFFERENT from an anonymous namespace (and why every free function is `inline`)
///
/// In the single-TU form everything below lived in an anonymous namespace, which gives internal linkage
/// for free. A header that six TUs include cannot do that: a non-`inline` function defined in a header
/// is a multiple-definition error, and a `static` mutable object would give every TU its OWN copy
/// (silently forking state that must be one). Therefore:
///   * every free function here is `inline` (several definitions, ONE entity -- ODR-legal);
///   * every constant is `inline constexpr` (one entity, usable in constant expressions);
///   * no mutable global exists in this header at all: all state lives in `FSceneRendererModule`.
/// The named namespace `Maho::SceneRendererInternal` (instead of an anonymous one) is what makes those
/// external-linkage-but-inline entities legal, and each `.cpp` pulls it in with ONE
/// `using namespace Maho::SceneRendererInternal;`, so the moved bodies read exactly as they did.
///
/// ## The GPU parameter blocks
///
/// `SceneRendererShaders.h` includes the three `GeneratedUboLayout/<Name>.generated.h` headers inside
/// `Maho::SceneRendererDetail`, so the `offsetof` / `sizeof` `static_assert`s below pin the C++ records
/// against the very same layout pass that wrote the spliced GLSL -- the build fails on either side of a
/// reordering, never a silently shifted GPU buffer.
#pragma once

#include <Core/Base/TypeToken.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
// W1B.3: `Maho::PostProcessApplyProjectionJitter` / `Maho::PostProcessHaltonJitter` are INLINE functions in
// this header. `PostProcess.Interfaces` is a HEADER-ONLY include path, so this costs no link edge and the
// plugin's import table gains nothing: a process without `PostProcess.dll` still publishes a zero jitter.
#include <PostProcess/IPostProcess.h>
// Stage 3 / 3A: the ENGINE's 4-cascade sun CSM (`IAtmosphereService::ComputeCsmCascades`), probed
// anonymously through `Maho::GetAtmosphere()`. HEADER-ONLY (`Atmosphere.Interfaces` is an include path), so
// `Atmosphere.dll` never enters this DLL's import table and a process without it publishes no cascades.
#include <Atmosphere/IAtmosphere.h>
#include <RHI/IRHI.h>
#include <Config/IConfig.h>

#include <cstdlib>
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/IGPUDrivenStage.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <SceneMirror/ISceneMirror.h>
// F3-F7 / M1: the process's ONE GLSL -> SPIR-V funnel. `Render` still owns the pipelines, but a STAGE is
// compiled by `IShaderProgramLibrary` (content key over the assembled bytes + memory LRU + in-flight
// de-duplication + the disk ShaderDDC), reached anonymously through `Maho::GetShaderProgramLibrary()`.
// HEADER-ONLY: it arrives through `Render.Interfaces`' own `ShaderProgram.Interfaces`, so this include
// costs no link edge and `dumpbin /DEPENDENTS SceneRenderer.dll` gains nothing.
#include <Shader/IShaderProgramLibrary.h>
// The `FStaticMeshAsset` the Whole-Mesh path registers. `StandardAssets.Interfaces` is a HEADER-ONLY
// target (an include path and NO `.lib`), and it arrives here transitively through
// `RenderKit.Interfaces` -- the same route `IRenderKit.h` itself uses -- so this adds no dependency
// and no import: `StandardAssets.dll` is never linked, and `SceneRenderer` keeps its
// `MahoCore.dll + CRT + KERNEL32.dll` import table.
#include <StandardAssets/StandardAssets.h>
// W0.2 / M10-G1: the SurfaceCache service this feature drives (six-face mesh cards + the time-sliced
// relight + the baked L2 sky SH). HEADER-ONLY (`SurfaceCache.Interfaces` is an include path), so
// `SurfaceCache.dll` is resolved through `Maho::GetSurfaceCache()` at run time and NOT ONE BYTE of its
// `.lib` is linked -- a process without it simply never arms the channel.
#include <SurfaceCache/ISurfaceCache.h>
// Wave B2b-2: the CPU producer of a DYNAMIC skinned mesh (`ISkeletalRuntime::GetInstanceView` /
// `EvaluateSkinnedVertices` / `GetMeshDrawData`). HEADER-ONLY (`SkeletalRuntime.Interfaces` is an
// include path), and the service is reached through `Maho::GetSkeletalRuntime()` at run time, so
// `SkeletalRuntime.dll` stays out of `dumpbin /DEPENDENTS SceneRenderer.dll` and a process without the
// plugin simply draws no character.
#include <SkeletalRuntime/ISkeletalRuntime.h>
// Wave B2b / W4: the ENGINE's real GPU skinning mechanism (`FGpuSkinningContext`), reused verbatim instead
// of a private compute pass: four Set 0 SSBOs, one 32-byte push-constant descriptor, one dispatch and one
// barrier, driven entirely through `IRHI` virtual calls (the header is `inline` and acquires its kernel
// from the anonymous `IShaderProgramLibrary` by program id), so naming it adds an include path and NOT a
// single byte to `SceneRenderer.dll`'s import table.
#include <Render/GpuSkinning.h>
// Wave 2A / S1..S7: the virtual-shadow-map service this feature drives (the 17-level directional clipmap,
// the page cache, the physical page raster and the SMRT tuning). HEADER-ONLY
// (`VirtualShadowMap.Interfaces` is an include path), so `VirtualShadowMap.dll` is resolved through
// `Maho::GetVirtualShadowMap()` at run time and NOT ONE BYTE of its `.lib` is linked -- a process without it
// keeps the shipped four-cascade CSM PCF, which is what keeps the default matrix zero-regression.
#include <VirtualShadowMap/IVirtualShadowMap.h>
// Gap #1 / 1.3: the ENGINE material service this feature now drives every frame (the async permutation pump,
// the dirty-parameter flush and the real `MaterialInstanceIndex` / `ShadingBinId` of a surface).
// HEADER-ONLY (`Material.Interfaces` is an include path and its transitive `*.Interfaces`), so
// `Material.dll` is resolved through `Maho::GetMaterialService()` at run time and NOT ONE BYTE of its `.lib`
// is linked -- a process without it simply never arms the bridge, which is what keeps the default matrix
// zero-regression and `dumpbin /DEPENDENTS SceneRenderer.dll` unchanged.
#include <Material/IMaterial.h>
// Gap #2 / 2.1: the global distance field `SurfaceCache` traces for its shadow masks (SC-07). HEADER-ONLY
// (`VoxelSDF.Interfaces` is an include path), so `VoxelSDF.dll` is resolved through `Maho::GetVoxelSDF()`
// at run time and NOT ONE BYTE of its `.lib` is linked. This feature is the OWNER of the lazy
// initialization (a process that never asks for card GI never pays for a clipmap) and of the shutdown
// (before the device goes away), exactly like `RenderKit` owns `Atmosphere`.
#include <VoxelSDF/IVoxelSDF.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// ── The GPU parameter blocks AND the four GLSL stages: ONE description table, in `SceneRendererShaders.h`
//
// This translation unit used to own both halves by hand: it included the generated block headers
// (`maho_generate_ubo_layout` -> `GeneratedUboLayout/<Name>.generated.h`, holding `K<Prefix>BlockBytes`,
// the per-field `Offset_` / `Span_` constants and the `K<Prefix>BlockGlsl` declaration) and it spliced
// those declarations into the embedded `.glsl` stages with the pre-F2 `SpliceBlockMarkers`, i.e. one
// `find("//@MAHO_UBO_BLOCK@")` plus a `replace` per declaration, at RUN time (plan item G4).
//
// Both halves now live in `Private/SceneRendererShaders.h`, which
//   * includes the three generated block headers (inside `Maho::SceneRendererDetail`, the namespace below)
//     and the four embedded `Shaders/KMeshFeature*.glsl.h` stages, so ONE inclusion point feeds both the
//     C++ records and the shader descriptions;
//   * declares the FOUR `constexpr FShaderProgramDesc`s (`KVertexProgramDesc` / `KFragmentProgramDesc` /
//     `KThinNormalVertexProgramDesc` / `KThinNormalFragmentProgramDesc`) and pins every marker count,
//     every `#version` position and every assembled byte with a `static_assert`;
//   * exposes the production builders (`BuildSceneRenderer*Source()`), which are one
//     `AssembleShaderProgram` call each -- the renderer's ONLY assembler, which walks the part LIST and
//     never searches text.
//
// This file therefore reads the generated NUMBERS for its `offsetof` asserts exactly as before and calls
// the builders when it creates a pipeline; there is no shader string in it at all. The stages are
// PRIVATE to this plugin (no `Public/`, hence no `SceneRenderer.Interfaces`), which is why the description
// table lives here and not in a header a consumer could include.
#include "SceneRendererShaders.h"

namespace Maho::SceneRendererInternal
{


/// @brief Per-feature ring ceiling; mirrors `KMaxRDGFrameSlots` without depending on Render internals.
inline constexpr std::size_t KMaxFeatureSlots = 16;

/// @brief `mat4 ViewProj` + `vec4 CameraPos` + `vec4 LightDirectionAndAmbient` == 96 bytes.
///
/// GENERATED, never hand-computed: `MeshSceneUniform.block` is the single source of the field list,
/// the order and this byte count, and the `offsetof` asserts next to `FSceneUniform` pin the C++
/// record against the very same layout pass that wrote the spliced GLSL.
inline constexpr std::uint32_t KSceneUniformBytes = Maho::SceneRendererDetail::KMeshSceneBlockBytes;

/// @brief `mat4 Model` + `vec4 BaseColor` == 80 bytes (well inside the 128-byte Mobile floor).
///
/// GENERATED by `MeshObjectPush.block`: this constant IS `Desc.PushConstantBytes` and the number of
/// bytes `Commands.PushConstants` uploads, so the pipeline range and the shader declaration cannot
/// disagree.
inline constexpr std::uint32_t KObjectPushConstantBytes =
	Maho::SceneRendererDetail::KMeshObjectPushBlockBytes;

/// @brief Set 0 sampled-texture slot 0 the shader reads as `uAlbedoMap` (GLSL `binding = 4`).
inline constexpr std::uint32_t KAlbedoTextureSlot = 0;

/// @brief Below this alpha a primitive is drawn in the alpha-blended pass instead of the opaque one.
inline constexpr float KAlphaBlendThreshold = 0.999f;

/// @brief The buckets a BLENDED instance is classified into (`FGPUDrivenInstanceDesc::Bucket`).
///
/// A bucket is a RENDER STATE, not a material, so "translucent" is exactly what it is for: the plugin's
/// draw stage issues one `DrawIndexedIndirectCount` per bucket, which is the seam a per-bucket blend
/// pipeline plugs into without the CPU sorting the visible list.
///
/// Gap #1 / 1.1 gave the four windows their final meaning (they mirror `KGPUDrivenTransparentBucket` /
/// `KGPUDrivenAdditiveBucket` / `KGPUDrivenPremultipliedBucket` in `Plugins/Rendering/GPUDriven`):
///   * `0` opaque + masked, `1` translucent, `2` additive, `3` premultiplied.
/// Before the split every blended recipe shared window 1, which meant an additive glow card was drawn with
/// the straight-alpha PSO and DARKENED the frame behind it (`SrcAlpha / OneMinusSrcAlpha` multiplies the
/// destination by `1 - a` instead of leaving it untouched).
inline constexpr std::uint32_t KTransparentBucket     = 1u;
inline constexpr std::uint32_t KAdditiveBucket        = 2u;
inline constexpr std::uint32_t KPremultipliedBucket   = 3u;

/// @brief The bucket a primitive's BLEND MODE routes it into (`0` == the opaque window).
///
/// One function instead of three `if`s in the publisher, so the incremental path and the full path cannot
/// disagree about which window a surface belongs to. `Masked` stays in `0` on purpose: `discard` is a
/// depth-writing, opaque-bucket operation (a fence post must still cast its own shadow), so it must not be
/// routed to a blend pass.
[[nodiscard]] inline std::uint32_t BucketForBlendMode(std::uint32_t BlendModeType) noexcept
{
	switch (static_cast<Maho::EGPUDrivenBlendModeType>(BlendModeType))
	{
	case Maho::EGPUDrivenBlendModeType::Translucent:        return KTransparentBucket;
	case Maho::EGPUDrivenBlendModeType::Additive:           return KAdditiveBucket;
	case Maho::EGPUDrivenBlendModeType::PremultipliedAlpha: return KPremultipliedBucket;
	case Maho::EGPUDrivenBlendModeType::Masked:
	case Maho::EGPUDrivenBlendModeType::Opaque:
	default:                                                return 0u;
	}
}

/// @brief `true` when a primitive belongs in one of the three BLENDED buckets.
///
/// TWO independent reasons -- and BOTH are required, because either one alone leaves a class of glass
/// drawn as a solid brick:
///
///   1. the material's BLEND MODE is one of `Translucent / Additive / PremultipliedAlpha` -- it was authored
///      as blended. Its opacity may live in the TEXTURE's alpha (a decal's coverage, a bottle's mask) or in
///      the manifest's `Opacity` scalar, so `BaseColor.W` can legitimately read `1.0` while the surface is
///      30% opaque. Keying on the alpha alone (the pre-fix behaviour) put every such window in bucket 0.
///   2. `BaseColor.W < KAlphaBlendThreshold` -- the instance itself is per-object faded (a ghosted actor, a
///      fading transition), which no material-level flag can express.
///
/// A `Masked` material stays in bucket 0 on purpose: see `BucketForBlendMode`.
[[nodiscard]] inline bool IsTranslucentPrimitive(const Maho::FRenderPrimitive& Primitive) noexcept
{
	return (BucketForBlendMode(Primitive.BlendModeType) != 0u)
		|| (Primitive.BaseColor.W < KAlphaBlendThreshold);
}

/// @brief The GPU-Driven instance ceiling the default game asks the plugin for.
///
/// A cluster-LOD asset expands to ONE INSTANCE PER CLUSTER, so the ceiling has to cover the clusters of a
/// whole level rather than its object count: 262k clusters covers thousands of complex AAA meshes.
/// @brief The GPU-Driven instance ceiling the default game asks the plugin for.
///
/// `524288` (512k clusters: ~58 MiB Scene + ~64 MiB Delta per slot on RTX 5070) covers both stylized
/// open worlds (133k clusters) and dense multi-slot industrial factories without GPU OOM.
inline constexpr std::uint32_t KProjectGPUDrivenInstances = 524288u;

/// @brief The GPU-Driven mesh-range ceiling (one range per CLUSTER, so this is a cluster budget).
///
/// Raised to `131072` so a full AAA industrial level (750+ multi-slot sub-meshes / ~70k+ NanoMesh clusters)
/// never runs out of range-table slots and never triggers per-frame retry storms.
inline constexpr std::uint32_t KProjectGPUDrivenRanges = 262144u;

/// @brief The normalized screen-space error the Cluster-LOD cut is asked for.
///
/// `0.005` is the plugin's own default and the value the mechanism was tuned at: near geometry stays
/// dense, far geometry halves away, and the cut is continuous (no popping) because the DAG's errors are
/// monotone by construction.
inline constexpr float KDefaultLodErrorThreshold = 0.005f;

/// @brief Set 0 binding 0: the per-slot scene uniform block shared by every draw in the frame.
struct FSceneUniform
{
	Maho::FMat4 ViewProj;
	Maho::FVec4 CameraPos;
	Maho::FVec4 LightDirectionAndAmbient; // xyz = unit vector TOWARDS the light, w = ambient strength
};

/// @brief Per-draw push constants.
struct FObjectPushConstants
{
	Maho::FMat4 Model;
	Maho::FVec4 BaseColor;
};

static_assert(sizeof(FSceneUniform) == KSceneUniformBytes,
	"FSceneUniform must be EXACTLY the generated std140 block: Shaders/Blocks/MeshSceneUniform.block "
	"is the single source of truth for its field list, order and byte size");
static_assert(offsetof(FSceneUniform, ViewProj) == Maho::SceneRendererDetail::KMeshSceneOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSceneUniform, CameraPos) == Maho::SceneRendererDetail::KMeshSceneOffset_CameraPos,
	"CameraPos: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FSceneUniform, LightDirectionAndAmbient)
		== Maho::SceneRendererDetail::KMeshSceneOffset_LightDirectionAndAmbient,
	"LightDirectionAndAmbient: the C++ offsetof must equal the generated std140 offset");
static_assert(sizeof(FObjectPushConstants) == KObjectPushConstantBytes,
	"FObjectPushConstants must be EXACTLY the generated std430 push range (Mobile guarantees only 128)");
static_assert(offsetof(FObjectPushConstants, Model) == Maho::SceneRendererDetail::KMeshObjectPushOffset_Model,
	"Model: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FObjectPushConstants, BaseColor)
		== Maho::SceneRendererDetail::KMeshObjectPushOffset_BaseColor,
	"BaseColor: the C++ offsetof must equal the generated std430 offset");
static_assert(std::is_trivially_copyable_v<FSceneUniform>
		&& std::is_trivially_copyable_v<FObjectPushConstants>,
	"uniform / push-constant payloads must be POD for a raw memcpy upload");

/// @brief Gribb-Hartmann frustum extraction for `FMat4`'s column-major `M * v` convention.
///
/// `FMat4::Perspective` maps `-Z` view space onto Vulkan's `z in [0, 1]`, so the `z_clip >= 0` plane is row 2
/// itself (not `row3 + row2`, which is the OpenGL `[-1, 1]` form) and the `z_clip <= w` plane is `row3 - row2`.
/// Under Reverse-Z those two are the FAR and NEAR planes respectively (the roles swap, the half-spaces do not),
/// which is why the same six planes remain exactly correct without a single arithmetic change. Every plane is
/// normalized to `{xyz = unit normal, w = d}` with "inside" being `dot(n, p) + d >= 0`, which is exactly the
/// convention `FGPUDrivenViewDesc::FrustumPlanes` documents.
///
/// The plugin's cull kernel tests `dot(plane.xyz, center) + plane.w < -radius` per plane, so publishing SIX
/// ZERO planes would silently disable frustum culling for every device: a plane of all zeros admits
/// everything.
inline void ExtractFrustumPlanes(const Maho::FMat4& Matrix,
	Maho::FVec4 (&OutPlanes)[Maho::KGPUDrivenFrustumPlaneCount]) noexcept
{
	const auto Row = [&Matrix](int Index)
	{
		return Maho::FVec4{ Matrix.At(0, Index), Matrix.At(1, Index), Matrix.At(2, Index),
			Matrix.At(3, Index) };
	};
	const Maho::FVec4 R0 = Row(0);
	const Maho::FVec4 R1 = Row(1);
	const Maho::FVec4 R2 = Row(2);
	const Maho::FVec4 R3 = Row(3);

	const auto Normalize = [](const Maho::FVec4& Plane)
	{
		const float Length = std::sqrt(Plane.X * Plane.X + Plane.Y * Plane.Y + Plane.Z * Plane.Z);
		if (!(Length > 1.0e-6f))
		{
			return Maho::FVec4{ 0.0f, 0.0f, 0.0f, 1.0f }; // admits everything, never a NaN plane
		}
		return Maho::FVec4{ Plane.X / Length, Plane.Y / Length, Plane.Z / Length, Plane.W / Length };
	};

	OutPlanes[0] = Normalize(Maho::FVec4{ R3.X + R0.X, R3.Y + R0.Y, R3.Z + R0.Z, R3.W + R0.W });
	OutPlanes[1] = Normalize(Maho::FVec4{ R3.X - R0.X, R3.Y - R0.Y, R3.Z - R0.Z, R3.W - R0.W });
	OutPlanes[2] = Normalize(Maho::FVec4{ R3.X + R1.X, R3.Y + R1.Y, R3.Z + R1.Z, R3.W + R1.W });
	OutPlanes[3] = Normalize(Maho::FVec4{ R3.X - R1.X, R3.Y - R1.Y, R3.Z - R1.Z, R3.W - R1.W });
	OutPlanes[4] = Normalize(R2);
	OutPlanes[5] = Normalize(Maho::FVec4{ R3.X - R2.X, R3.Y - R2.Y, R3.Z - R2.Z, R3.W - R2.W });
}

/// @brief The LONGEST of the three basis-vector lengths of `Matrix` (the uniform-scale magnitude).
///
/// A bound that ignores the transform's scale is wrong in both directions: a 10x-scaled prop is culled while
/// it still covers the screen, and a shrunk one keeps a bound far larger than its geometry.
[[nodiscard]] inline float MaxBasisLength(const Maho::FMat4& Matrix) noexcept
{
	const auto ColumnLength = [&Matrix](int Column)
	{
		const float X = Matrix.At(Column, 0);
		const float Y = Matrix.At(Column, 1);
		const float Z = Matrix.At(Column, 2);
		return std::sqrt(X * X + Y * Y + Z * Z);
	};
	return (std::max)(ColumnLength(0), (std::max)(ColumnLength(1), ColumnLength(2)));
}

/// @brief `true` when two published instances are IDENTICAL (the "nothing moved this frame" test).
///
/// Bit-exact on purpose: a transform that did not change is bit-identical, and an epsilon compare would let
/// a genuinely moving object be skipped once it drifted by less than the threshold.
[[nodiscard]] inline bool SameInstance(const Maho::FGPUDrivenInstanceDesc& A,
	const Maho::FGPUDrivenInstanceDesc& B) noexcept
{
	if (A.Tint.X != B.Tint.X || A.Tint.Y != B.Tint.Y || A.Tint.Z != B.Tint.Z || A.Tint.W != B.Tint.W
		|| A.BoundsCenter.X != B.BoundsCenter.X || A.BoundsCenter.Y != B.BoundsCenter.Y
		|| A.BoundsCenter.Z != B.BoundsCenter.Z || A.BoundsRadius != B.BoundsRadius
		|| A.MeshId != B.MeshId || A.UserData != B.UserData || A.Bucket != B.Bucket
		|| A.MaterialId != B.MaterialId)
	{
		return false;
	}
	for (int Column = 0; Column < 4; ++Column)
	{
		for (int Row = 0; Row < 4; ++Row)
		{
			if (A.Model.At(Column, Row) != B.Model.At(Column, Row))
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief The packed cache key of an RHI texture handle (`Generation << 32 | Index`).
///
/// The generation is part of the key on purpose: a destroyed-and-recreated texture reuses the index but
/// bumps the generation, so a stale material can never be handed to the new texture.
[[nodiscard]] inline std::uint64_t TextureCacheKey(Maho::FRHITextureHandle Texture) noexcept
{
	return (static_cast<std::uint64_t>(Texture.Generation) << 32)
		| static_cast<std::uint64_t>(Texture.Index);
}

// ── Stage 3 / 3A: the PHYSICAL surface key of one material ──────────────────────────────────────
//
// A material is no longer "one albedo texture": the physical pipeline shades from a normal map, an ORM map
// and a scalar roughness / metalness / emission triple, and two objects that share an albedo while differing
// in roughness are two DIFFERENT surfaces. The key is therefore the whole surface, compared EXACTLY (an
// ordered map, never a hash): a hash collision would silently hand one object another object's roughness,
// which is a class of bug a picture cannot reveal.
//
// 3A-2: the key ALSO carries the shading-model surface (`ShadingModelType`, `BlendModeType`, `AlphaCutoff`,
// `ShadowTint`, `DirectLightScale`, `ShadowDirectLightScale`, `ToonRampHardness`, `UvTiling`). Two
// materials that share every texture and every scalar but shade with a different model (a stylised roof
// and a physical lantern post, say) are two DIFFERENT materials, and collapsing them onto one id would
// silently re-shade one of the two -- exactly the "every building looks the same" defect.
struct FMaterialSurfaceKey
{
	std::uint64_t Albedo = 0;
	std::uint64_t Normal = 0;
	std::uint64_t Orm    = 0;
	/// @brief The EMISSIVE map of this surface (`0` == none), 3A-3 / F3.
	///
	/// Without it in the key, two materials that share the albedo / normal / ORM triple but differ only in
	/// their emissive map would merge onto ONE registry entry and share ONE emissive slot -- so half the
	/// level's lamps would glow with a neighbour's texture. `0` is the invalid-handle encoding
	/// (`TextureCacheKey` of a default handle), which is what a pre-F3 caller produces.
	std::uint64_t EmissiveMap = 0;
	float         Roughness = 0.0f;
	float         Metalness = 0.0f;
	Maho::FVec4   Emissive{};

	/// @brief `EGPUDrivenShadingModelType` ordinal of this surface (see `StandardComponents.h`).
	std::uint32_t ShadingModel = 0u;

	/// @brief `EGPUDrivenBlendModeType` ordinal of this surface.
	std::uint32_t BlendMode = 0u;

	/// @brief The alpha-test threshold a `Masked` surface compares the albedo alpha against.
	float AlphaCutoff = 0.333f;

	/// @brief The stylised dark-side tint (`StylizedToon` / `SubsurfaceFoliage` only).
	Maho::FVec3 ShadowTint{ 0.32f, 0.36f, 0.46f };

	/// @brief Multiplier on the sun's radiance for the LIT side of a stylised surface.
	float DirectLightScale = 1.0f;

	/// @brief How much of the direct term survives inside a CSM shadow (the stylised lift).
	float ShadowDirectLightScale = 0.35f;

	/// @brief Width of the banded `NdotL` transition (the stylised ramp hardness).
	float ToonRampHardness = 1.0f;

	/// @brief UV scale applied to every surface sample of the 3A branch.
	Maho::FVec2 UvTiling{ 1.0f, 1.0f };

	// ── Gap #1 / 1.2: the sRGB transfer + the two-sided surface (part of the IDENTITY) ────────────
	//
	// Both flags change the FRAGMENT SOURCE PATH (a `pow(2.2)` that does or does not run, a `N = -N` that does
	// or does not happen), so two surfaces that differ only in one of them are two DIFFERENT materials. Leaving
	// them out of the key would let the ordered map hand one object another object's decode -- a class of bug a
	// picture can only show as "some walls are washed out".
	bool AlbedoSrgb   = false;
	bool EmissiveSrgb = false;
	bool TwoSided     = false;

	/// @brief The packed `IMaterialService` instance identity of this surface (Gap #1 / 1.3), `0` == unbound.
	///
	/// Part of the IDENTITY because it is written into the GPU material record's `EmissiveExtra.z/w`: two
	/// surfaces that agree about every texture and scalar but resolve to two different ENGINE material
	/// instances would otherwise share one record, and one of them would shade with the other's parameter
	/// block. In the importer path this value is per MATERIAAL (one `.mmatinst` per material), so it does not
	/// multiply the registry.
	std::uint32_t MaterialInstanceId = 0u;

	// ── Wave 2 / E3: the TOON RAMP LUT + the GENERIC VERTEX-SLOT bindings (part of the IDENTITY) ─────
	//
	// The ramp LUT is a TEXTURE whose sampled colour IS the stylised ramp, and the three slot bindings
	// decide whether `COLOR_0` tints the albedo at all -- so two surfaces that agree about every other field
	// but differ in one of these are two DIFFERENT materials. Leaving them out of the key would let the
	// ordered map hand the stylised roofs ONE ramp LUT (the "all the toon surfaces share one ramp" defect) or
	// silently re-admit the multiply a MahoStudio material explicitly refused.
	std::uint64_t RampTextureKey = 0;
	std::uint8_t  VertexTintSlot = 0xFFu;
	std::uint8_t  TangentSlot = 0u;
	std::uint8_t  OutlineNormalSlot = 0xFFu;
	bool          RampSrgb = false;

	[[nodiscard]] bool operator<(const FMaterialSurfaceKey& Rhs) const noexcept
	{
		if (Albedo != Rhs.Albedo)
		{
			return Albedo < Rhs.Albedo;
		}
		if (Normal != Rhs.Normal)
		{
			return Normal < Rhs.Normal;
		}
		if (Orm != Rhs.Orm)
		{
			return Orm < Rhs.Orm;
		}
		if (EmissiveMap != Rhs.EmissiveMap)
		{
			return EmissiveMap < Rhs.EmissiveMap;
		}
		if (Roughness != Rhs.Roughness)
		{
			return Roughness < Rhs.Roughness;
		}
		if (Metalness != Rhs.Metalness)
		{
			return Metalness < Rhs.Metalness;
		}
		if (Emissive.X != Rhs.Emissive.X)
		{
			return Emissive.X < Rhs.Emissive.X;
		}
		if (Emissive.Y != Rhs.Emissive.Y)
		{
			return Emissive.Y < Rhs.Emissive.Y;
		}
		if (Emissive.Z != Rhs.Emissive.Z)
		{
			return Emissive.Z < Rhs.Emissive.Z;
		}
		if (Emissive.W != Rhs.Emissive.W)
		{
			return Emissive.W < Rhs.Emissive.W;
		}
		return ShadingSurfaceLess(Rhs);
	}

private:
	/// @brief The 3A-2 half of the ordering: the shading-model surface, field by field and EXACTLY.
	/// @note A `std::tie` over the scalar members keeps the comparison total: a tuple `<` is lexicographic,
	///       which is precisely the same rule the explicit ladder above follows.
	[[nodiscard]] bool ShadingSurfaceLess(const FMaterialSurfaceKey& Rhs) const noexcept
	{
		return std::tie(ShadingModel, BlendMode, AlphaCutoff, ShadowTint.X, ShadowTint.Y, ShadowTint.Z,
				   DirectLightScale, ShadowDirectLightScale, ToonRampHardness, UvTiling.X, UvTiling.Y,
				   AlbedoSrgb, EmissiveSrgb, TwoSided, MaterialInstanceId, RampTextureKey, VertexTintSlot,
				   TangentSlot, OutlineNormalSlot, RampSrgb)
			< std::tie(Rhs.ShadingModel, Rhs.BlendMode, Rhs.AlphaCutoff, Rhs.ShadowTint.X,
				Rhs.ShadowTint.Y, Rhs.ShadowTint.Z, Rhs.DirectLightScale, Rhs.ShadowDirectLightScale,
				Rhs.ToonRampHardness, Rhs.UvTiling.X, Rhs.UvTiling.Y, Rhs.AlbedoSrgb, Rhs.EmissiveSrgb,
				Rhs.TwoSided, Rhs.MaterialInstanceId, Rhs.RampTextureKey, Rhs.VertexTintSlot,
				Rhs.TangentSlot, Rhs.OutlineNormalSlot, Rhs.RampSrgb);
	}
};

// ── Stage 3 / 3A: the 4-cascade sun CSM, OWNED BY THE ENGINE ───────────────────────────────────
//
// This feature used to carry its own 260-line copy of `FCascadeData` / `FCascadeConfig` /
// `BuildCascadeMatrix` / `ComputeSunCascades` -- a literal re-implementation of
// `IAtmosphereService::ComputeCsmCascades` (log-linear PSSM splits, a light-space orthographic fit and
// LIGHT-SPACE TEXEL SNAPPING), with a comment admitting it was copied. Two copies of a shadow fit is
// exactly how the atlas and the fog's shadow sampling drift apart, so the copy is DELETED and this file
// now calls the engine: `Plugins/WorldFX/Atmosphere` is the ONE owner of the CSM math.
//
// The contract `PublishViews` depends on, and `FCsmCascadeData` provides:
//   - `LightViewProj`: world -> `[0, 1]` light clip with the STANDARD `Less` compare (the atlas is
//     rasterised with `bStandardDepthCompare` / `bDepthBias`, so `Ndc.z <= Stored` means LIT);
//   - `SplitNearFar.x / .y`: this cascade's near / far VIEW distance, i.e. the ladder
//     `AtmosphereSelectCascade` walks and the receiver picks its cascade by;
//   - `SplitNearFar.z`: the world size of one shadow texel, which is the number a normal-offset bias wants.
//
// The two knobs the project genuinely owns stay here, because they are a LOOK, not a fit:
//   - `ShadowStrength` `0.92`: a `1.0` strength makes the PCF's own 9-tap average read as a hard binary step
//     at the cascade boundary, which a filmic tone mapper turns into a visible seam;
//   - `ShadowAmbient` `0.0`: the shadow's darkness belongs to the PHYSICAL IBL (and, on a stylised
//     material, to its own `ShadowTint`). Lifting every shadow by a constant is what turned the whole image
//     into a grey plate.

/// @brief How much of the sun term a fully shadowed texel keeps (the PCF's own strength factor).
inline constexpr float KShadowStrength = 0.92f;
/// @brief The constant lift applied to a shadowed pixel (`0` = the IBL owns the fill light).
inline constexpr float KShadowAmbient = 0.0f;

/// @brief Vertex stage: object transform + scene view-projection, world normal / tangent / colour
///        forwarded.
///
/// The four `in` locations are the `FLocalVertexFactory::Default` contract, 1:1 and in this exact
/// order -- position 0, normal 1, uv0 2, tangent 3 -- because the factory derives the pipeline's
/// attributes from `GetVertexAttributeLocation`. ALL FOUR are consumed (the tangent reaches the
/// fragment stage and re-orthogonalizes the shading normal), so no vertex input is declared and
/// dropped, which is what keeps the validation layer silent.
//
// The stage's BYTES are `Maho::SceneRendererShaders::KVertexProgramDesc` (`SceneRendererShaders.h`): `#version
// 450` at byte 0, the two generated declarations at their marker positions. Nothing is assembled here --
// `BuildSceneRendererVertexSource()` is ONE `AssembleShaderProgram` call -- and the desc's shape, marker
// count and assembled length are pinned there by `static_assert`s.

/// @brief Fragment stage — the SAME lit model, now modulated by an optional albedo texture.
///
/// `uAlbedoMap` lives at `set = 0, binding = KMaxUniformBindings (4) + 0`, the Set 0 convention
/// `FRHIGraphicsPipelineDesc::SampledTextureBindingCount` + `IRHICommandList::BindSampledTexture` use.
/// Every draw binds SOMETHING here: a primitive without a texture gets the feature's 1x1 white texture,
/// so `Albedo == 1` and the lit result is bit-identical to the pre-texture shader.
//
// Its desc is `Maho::SceneRendererShaders::KFragmentProgramDesc`; it declares the SAME `MeshSceneUniform`
// block the vertex stage does (one 96 B upload, one generated declaration, two stages).

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Gap #4 / 4.3: the THIN normal + roughness G-buffer producer
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// What it is: ONE full-screen pass that reconstructs, per pixel, the WORLD normal of the surface the
// primary view's depth buffer holds, and writes `vec4(normal, roughness)` into `RenderKit`'s
// `"Scene3DNormalRoughness"` (`R16G16B16A16_SFloat`). That is the exact shape
// `SurfaceCache::RecordHybridReflections` decodes (`vec4 Material = texelFetch(uNormalRoughness, ...)`,
// `vec3 N = normalize(Material.xyz)`, `float Roughness = Material.a`), so this pass is the ONLY missing
// input of the engine's roughness-adaptive hybrid reflection.
//
// Why depth-reconstructed and not a deferred G-buffer: this engine's pipeline is a FORWARD one, so there is
// no per-pixel normal to read. Reconstructing it from depth is what UE's own "thin" Lumen G-buffer does
// when a view has no deferred pass, and it costs one 8-byte target and one triangle instead of a second
// geometry pass. The tangent pair is taken from the +/-1 neighbours whose LINEAR DEPTH agrees with the
// centre pixel's (a fixed relative tolerance), so a silhouette does not produce a cross between the wall
// and the sky behind it -- the classic "black seam" a naive `dFdx` normal leaves on every silhouette.
//
// Roughness is the ONE material property depth cannot recover, so it is a documented CONSTANT
// (`KThinNormalRoughness`): a value below the tracer's `MaxRoughnessToTrace` (0.6) makes every pixel trace,
// and the CONSUMER (`GPUDriven`'s `FIndirect * SpecularIbl`, weighted by ITS OWN material roughness) decides
// how much of that traced radiance the surface really takes. Publishing a mid roughness here therefore
// cannot over-brighten a rough wall: it only gives the tracer the sharpest ray it can march.

/// @brief The roughness this depth-only G-buffer publishes (see the note above: it must stay < 0.6).
inline constexpr float KThinNormalRoughness = 0.18f;

/// @brief Roughness the pass writes for a SKY pixel (the tracer early-outs on `depth == 0` anyway).
inline constexpr float KThinNormalSkyRoughness = 1.0f;

/// @brief The thin G-buffer pass's `std140` block (five `vec4` rows, 80 B).
struct FThinNormalUniforms
{
	/// @brief `xyz` = the camera's world position, `w` = `tan(fovY / 2)`.
	Maho::FVec4 CameraPosition{ 0.0f, 0.0f, 0.0f, 0.7f };

	/// @brief `xyz` = the camera's forward axis (unit), `w` = the viewport aspect ratio.
	Maho::FVec4 CameraForward{ 0.0f, 0.0f, -1.0f, 1.0f };

	/// @brief `xyz` = the camera's right axis (unit), `w` = the near plane.
	Maho::FVec4 CameraRight{ 1.0f, 0.0f, 0.0f, 0.1f };

	/// @brief `xyz` = the camera's up axis (unit), `w` = the far plane.
	Maho::FVec4 CameraUp{ 0.0f, 1.0f, 0.0f, 1000.0f };

	/// @brief `xy` = the viewport extent, `z` = the roughness to write, `w` = the sky roughness.
	Maho::FVec4 Viewport{ 1.0f, 1.0f, KThinNormalRoughness, KThinNormalSkyRoughness };
};

static_assert(sizeof(FThinNormalUniforms) == Maho::SceneRendererDetail::KThinNormalBlockBytes,
	"the thin G-buffer block must be EXACTLY the generated std140 block: Shaders/Blocks/ThinNormal.block "
	"is the single source of truth for its five rows (a sixth row would silently shift every field)");
static_assert(offsetof(FThinNormalUniforms, CameraPosition)
		== Maho::SceneRendererDetail::KThinNormalOffset_CameraPosition,
	"CameraPosition: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FThinNormalUniforms, CameraForward)
		== Maho::SceneRendererDetail::KThinNormalOffset_CameraForward,
	"CameraForward: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FThinNormalUniforms, CameraRight)
		== Maho::SceneRendererDetail::KThinNormalOffset_CameraRight,
	"CameraRight: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FThinNormalUniforms, CameraUp) == Maho::SceneRendererDetail::KThinNormalOffset_CameraUp,
	"CameraUp: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FThinNormalUniforms, Viewport) == Maho::SceneRendererDetail::KThinNormalOffset_Viewport,
	"Viewport: the C++ offsetof must equal the generated std140 offset");

/// @brief The thin G-buffer's vertex stage: one full-screen triangle, no vertex buffer at all.
//
// Its desc is `Maho::SceneRendererShaders::KThinNormalVertexProgramDesc` -- ONE `Preamble` part holding the
// whole `.glsl` (no marker, no block, and therefore no pushed line feed either).

/// @brief The thin G-buffer's fragment stage: depth -> world position -> world normal + roughness.
//
// Its desc is `Maho::SceneRendererShaders::KThinNormalFragmentProgramDesc`: the camera block lands at its ONE
// marker, followed by the line feed the pre-F2 splice pushed.
//
// THE MARKER LISTS THEMSELVES ARE NOT HERE ANYMORE (`SceneRendererShaders.h`, where the descs are): a bare
// `//@MAHO_UBO_BLOCK@` carries no name, so the Nth marker of a stage receives the Nth entry of that stage's
// table, and the descs pin that table -- plus every marker count -- with `static_assert`s in the one header
// that can see both the generated bytes and the `.glsl`.


// ── The MAIN view's view -> clip matrix, SHARED by the view builder and the VSM page marker ──────
//
// It lives here (and not in `SceneLightingAndViews.cpp`) because the shadow TU needs the SAME matrix:
// `PublishViews` composes it and `RecordVirtualShadowMapPass` reprojects the depth through its exact
// inverse, so a second copy in either TU is how the marker ends up one jitter phase away from the
// depth it samples.
/// @brief The MAIN view's view -> clip matrix for THIS frame: the ONE matrix the scene depth, the page
///        marker and the draw all have to agree on.
///
/// It is a function (not two copies of the same five lines) because the VSM page marker reprojects every
/// sample through the EXACT inverse of the matrix the depth was rendered with
/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:403-422`): a second,
/// hand-rolled copy of this computation is how the marker ends up one TAA phase away from the depth it
/// samples, which reads as pages marked for a receiver that is not at that pixel.
///
/// ── W1B.3: the TAA projection jitter ─────────────────────────────────────────────────────────────
/// The phase was decided by `RenderKit::SetupFrame` in the `Setup` stage, i.e. BEFORE this `Scene3D`
/// stage, so `GetTaaJitterPixels()` really is THIS frame's Halton offset -- the same value
/// `RenderKit.HdrPostProcess` hands to the temporal resolve. Baking it into the projection here is what
/// makes the two halves agree: without it the geometry is rasterised through an UNJITTERED matrix while
/// the resolve reprojects with a jitter, which shifts every pixel by a sub-pixel amount and turns an
/// anti-aliased image into a permanently soft one. The CSM cascade views deliberately keep the
/// UNJITTERED camera: a shadow atlas must not inherit the jitter, or the cascade texel grid would crawl
/// every frame and the CSM PCF taps would pick up the whole atlas' pixel noise as temporal shimmer.
[[nodiscard]] inline Maho::FMat4 ResolveVsmMainViewToClip(const Maho::FRenderCamera& Camera,
	const Maho::FRHIExtent2D& Extent, bool bHdr, const Maho::IRenderKitService* Kit)
{
	// The aspect ratio belongs to the RENDER TARGET, never to the game camera: in a game it is the window,
	// in an editor it is the viewport panel's own size (the extent the 3D target was sized with).
	const float Aspect = (Extent.Height == 0u)
		? 1.0f
		: static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);
	Maho::FMat4 Projection =
		Maho::FMat4::Perspective(Camera.FovYRadians, Aspect, Camera.NearZ, Camera.FarZ);
	if (bHdr && Kit != nullptr && Kit->IsTaaEnabled() && Extent.Width > 0u && Extent.Height > 0u)
	{
		Projection = Maho::PostProcessApplyProjectionJitter(
			Projection, Kit->GetTaaJitterPixels(), Extent.Width, Extent.Height);
	}
	return Projection * Camera.ViewMatrix;
}

} // namespace Maho::SceneRendererInternal

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// FSceneRendererModule: ONE class declaration, SIX translation units
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
//   SceneRendererModule.cpp        Startup / Shutdown / InitializeResources / CreatePipelines /
//                                  ReleaseResources / GPUDriven binding / DriveMaterialService /
//                                  SetupPasses (incl. the classic fallback draw) + the module entry point
//   SceneGeometryFeeder.cpp        NanoMesh / WholeMesh / fallback registration, instance unpacking,
//                                  material + binding resolution, PublishInstances
//   SceneLightingAndViews.cpp      local lights, decals, reflection probes, DFAO, views, frame publish
//   SceneGiAndSdfFeeder.cpp        SurfaceCache cards + sky SH + VoxelSDF clipmap, thin-normal pass,
//                                  the SPG / hybrid-reflection indirect channel
//   SceneShadowFeeder.cpp          the 17-level VSM clipmap, receiver marking, page raster, publication
//
// A member is DEFINED in exactly one of them; nothing else changes. The class is at global scope (the
// module entry macro names it unqualified), which is why the two shared names it uses in its data
// members below are spelled with their namespace.

/// @brief The anonymous `SceneRenderer` module: `IModule` + `IRenderFeature` + THREE `IGPUDrivenStageHook`s
///        (`Gather`: the scene hand-off; `Prepare`: the GPU compute skinning pass; `Draw`: the virtual shadow
///        map's page chain + page raster).
class FSceneRendererModule final : public Maho::IModule, public Maho::IRenderFeature
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IRenderFeature ─────────────────────────────────────────────────────────────────────

	[[nodiscard]] std::string_view GetName() const noexcept override { return "SceneRenderer"; }

	bool InitializeResources(Maho::IRenderService& InRender, Maho::IRHI& InRHI) override;
	void ReleaseResources(Maho::IRHI& InRHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

	/// @brief The `Gather` specialization: it publishes the frame's real scene into `GPUDriven`.
	///
	/// It runs at the TOP of `GPUDriven::SetupPassesForFrame`, i.e. BEFORE the plugin decides whether it
	/// has any work. That is what makes the hand-off same-frame and install-order independent: this hook
	/// may take the scene from empty to drawable and the plugin draws it immediately afterwards.
	///
	/// The class holds a REFERENCE (not an owning pointer) to its module, and the module unregisters it
	/// before unloading: the vtable of this object lives in the DLL that is about to be unmapped.
	class FGatherHook final : public Maho::IGPUDrivenStageHook
	{
	public:
		explicit FGatherHook(FSceneRendererModule& InOwner) : Owner(InOwner) {}

		[[nodiscard]] Maho::EGPUDrivenStageType GetStageType() const noexcept override
		{
			return Maho::EGPUDrivenStageType::Gather;
		}

		[[nodiscard]] std::string_view GetName() const noexcept override
		{
			return "SceneRenderer.Gather";
		}

		bool OnStageResources(Maho::IRenderService&, Maho::IRHI&) override { return true; }
		void OnStageRelease(Maho::IRHI&) override {}

		void OnStageRecord(Maho::IRDGBuilder&, const Maho::FGPUDrivenFramePayload& Payload) override
		{
			// Round 5 / U2: the VSM STATE half -- light sync, page-input preparation and the
			// `bVsmEffectiveEnabled` decision -- runs HERE, on the frame thread, immediately BEFORE the main
			// view is built (`PublishFrameToGPUDriven` -> `PublishViews`). That order is the whole point:
			// `PublishViews` is what turns `bVsmEffectiveEnabled` into `MainView.ShadowCascadeCount == 0`,
			// so a state update that happened after the build would leave the sun shadow on the four CSM
			// cascades for one more frame (the lag this stage removes).
			//
			// The update is idempotent per frame (`VsmStateFrame`), so the ordinary `SetupPasses` call site
			// and this one cannot run it twice in the same frame: whichever the renderer reaches first does
			// the work, and the OTHER one is a no-op. That is what makes the state update land before the
			// view for every possible `Scene3D` feature registration order.
			Owner.UpdateVirtualShadowMapState(Payload.Frame);
			// `Payload.Slot` -- the DEVICE ring slot this frame records into -- is what the skinned palette
			// upload writes: exactly the slot whose fence `BeginFrameSlot` just waited, so no in-flight
			// frame's palette can be overwritten (`Render/GpuSkinning.h` documents the ring).
			Owner.PublishFrameToGPUDriven(Payload.Slot);
		}

	private:
		FSceneRendererModule& Owner;
	};

	/// @brief The `Draw` specialization: records `SceneRenderer.VirtualShadowMap` -- the frame's GPU page
	///        chain (marking -> allocation -> work items) and the physical page raster.
	///
	/// WHY `Draw`, and why that slot is the ONLY legal one. `GPUDriven` fires this stage from inside its
	/// per-view record loop, at exactly one point in the frame
	/// (`FGPUDrivenModule::SetupPassesForFrame` -> `RecordStageHooks(RDG, EGPUDrivenStageType::Draw, ...)`):
	/// AFTER it has recorded the frame's `GPUDriven.DepthPrepass` (the colour view's first, position-only
	/// depth writer) and BEFORE it sets up the colour draw that shades the image. That is exactly the window
	/// this mechanism needs:
	///   * the page marker reprojects THIS frame's `Scene3DDepth`
	///     (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:403-422`), so a pass
	///     recorded any earlier -- e.g. from `SetupPasses` -- reads a depth target the frame has not drawn
	///     yet, i.e. the previous frame's camera. That one-frame lag is what made the sun shadow trail the
	///     view;
	///   * the pass claims the physical page pool as a WRITER and the colour pass claims the same pool as a
	///     sampler, which is the graph edge that orders the page raster before the shading that samples it
	///     (`GPUDriven` binds the published raw handle outside the graph, so this claim is the only edge).
	/// A `Gather`-time recording would predate the depth writer and lose both properties; a
	/// `SetupPasses`-time one is either before the prepass (stale depth) or after the colour pass (stale
	/// pool) depending on the feature order, which is the order-dependent bug this stage removes.
	class FVirtualShadowMapHook final : public Maho::IGPUDrivenStageHook
	{
	public:
		explicit FVirtualShadowMapHook(FSceneRendererModule& InOwner) : Owner(InOwner) {}

		[[nodiscard]] Maho::EGPUDrivenStageType GetStageType() const noexcept override
		{
			return Maho::EGPUDrivenStageType::Draw;
		}

		[[nodiscard]] std::string_view GetName() const noexcept override
		{
			return "SceneRenderer.VirtualShadowMap";
		}

		bool OnStageResources(Maho::IRenderService&, Maho::IRHI&) override { return true; }
		void OnStageRelease(Maho::IRHI&) override {}

		void OnStageRecord(Maho::IRDGBuilder& RDG, const Maho::FGPUDrivenFramePayload&) override
		{
			Owner.RecordVirtualShadowMapPass(RDG);
		}

	private:
		FSceneRendererModule& Owner;
	};

	/// @brief Static lifetime on purpose (the same rule `GatherHook` follows): the plugin's hook table holds
	///        a RAW pointer to this object and its vtable lives in this DLL, so it must outlive every frame
	///        and be unregistered before the module unloads.
	FGatherHook           GatherHook{ *this };
	FVirtualShadowMapHook VirtualShadowMapHook{ *this };

	/// @brief The `Prepare` specialization: records `SceneRenderer.GpuSkinning` -- the REAL GPU compute
	///        skinning of every character whose pose changed this frame.
	///
	/// WHY `Prepare`, and why that slot is the ONLY legal one. `GPUDriven` fires this stage exactly once per
	/// frame from `FGPUDrivenModule::SetupPassesForFrame`, immediately AFTER it has recorded the frame's
	/// upload / scatter work and BEFORE it records `GPUDriven.PackSkinnedPool` and any view's
	/// `Cull` / `DepthPrepass` / `Draw`. That gives this mechanism the two properties it cannot do without:
	///   * the skinned vertex buffer is written BEFORE the pack kernel that quantizes it into the pool
	///     window, and the RDG derives that edge from the two imports (write here, read there) rather than
	///     from a hand-kept pass order;
	///   * the pool window is packed before ANY view's cull / draw consumes it, which is what makes "the
	///     character drawn this frame has this frame's pose" a structural property.
	/// A `Gather`-time recording would predate the pose upload; a `SetupPasses`-time one is
	/// order-dependent against `GPUDriven`'s own recording, which is the class of bug this stage removes.
	///
	/// It records ONE pass for the WHOLE frame (every pending character in one command list), so the cost
	/// is one pass per frame regardless of the character count.
	class FSkinnedComputeHook final : public Maho::IGPUDrivenStageHook
	{
	public:
		explicit FSkinnedComputeHook(FSceneRendererModule& InOwner) : Owner(InOwner) {}

		[[nodiscard]] Maho::EGPUDrivenStageType GetStageType() const noexcept override
		{
			return Maho::EGPUDrivenStageType::Prepare;
		}

		[[nodiscard]] std::string_view GetName() const noexcept override
		{
			return "SceneRenderer.GpuSkinning";
		}

		bool OnStageResources(Maho::IRenderService&, Maho::IRHI&) override { return true; }
		void OnStageRelease(Maho::IRHI&) override {}

		void OnStageRecord(Maho::IRDGBuilder& RDG, const Maho::FGPUDrivenFramePayload&) override
		{
			Owner.RecordGpuSkinningPass(RDG);
		}

	private:
		FSceneRendererModule& Owner;
	};

	/// @brief Static lifetime, same contract as the two hooks above.
	FSkinnedComputeHook   SkinnedComputeHook{ *this };

private:
	/// @brief `true` when the CVar / environment says this project renders through `GPUDriven`.
	///
	/// Precedence: `MAHO_GPU_DRIVEN` (a CI hook: `0` forces the classic path, anything else forces the
	/// plugin) over `r.GPUDriven.Instances` (the shipping switch, default `true`).
	[[nodiscard]] bool IsGPUDrivenRequested() const;

	/// @brief Resolves the plugin, brings it up and installs the `Gather` / `GpuSkinning` `Prepare` / VSM
	///        `Draw` hooks (idempotent).
	/// @return `true` when the plugin is ready AND this feature's hook occupies its `Gather` stage.
	[[nodiscard]] bool EnsureGPUDriven();

	/// @brief `true` while the cached service pointers still belong to the LIVE `GPUDriven` module.
	///
	/// `GPUDriven` is not one of this module's declared dependencies, so a host may unload it while this
	/// DLL stays installed. The service registry then answers `nullptr`; the cached pointers (and the
	/// hook registration they mirror) are stale and MUST be dropped without being dereferenced.
	[[nodiscard]] bool IsGPUDrivenAlive() const;

	/// @brief Removes the hook, clears the plugin's instance table and releases every nano mesh / material.
	///
	/// Order is a corollary of the hot-reload contract: the HOOK goes first (its vtable dies with this
	/// DLL), then `SetInstances({})` (the plugin must not keep drawing geometry nobody publishes), then
	/// the mesh ranges and the material ids.
	void ReleaseGPUDriven();

	/// @brief The `Gather` body: snapshot -> nano meshes -> materials -> instances -> view.
	///
	/// @param FrameSlot The frame ring slot (`FGPUDrivenFramePayload::Slot`). It is threaded down to the
	///        skinned-mesh producer, whose palette upload writes `${FrameSlot % SlotCount}` of the
	///        mechanism's palette ring -- i.e. exactly the slot whose fence the RHI just waited, so no
	///        still-in-flight frame's palette is ever rewritten (`Render/GpuSkinning.h`).
	void PublishFrameToGPUDriven(std::size_t FrameSlot);

	/// @brief Publishes `Snapshot`'s primitives (incremental when the layout is unchanged).
	/// @param FrameSlot The frame ring slot the skinned palettes are written into (see above).
	/// @return `false` when nothing could be published (no snapshot / no plugin / no mesh at all).
	bool PublishInstances(const Maho::FRenderSceneSnapshot& Snapshot, std::size_t FrameSlot);

	/// @brief Stage 3: publishes the WHOLE view set (the main view + up to 4 CSM cascade views).
	///
	/// With the 3A HDR pipeline OFF this is byte-for-byte the old `SetView` call (one view, the LDR target,
	/// no shadows). With it ON, view 0 is the main HDR colour view and views `1..N` are depth-only caster
	/// views of the 4 atlas quadrants -- view 0 stays the main one because `GPUDriven`'s occlusion chain and
	/// its clustered-light view matrix are both hard-wired to index 0.
	void PublishViews(const Maho::FRenderSceneSnapshot& Snapshot);

	/// @brief Stage 3: packs the scene environment's point / spot lights into `IGPUDrivenService::SetSceneLights`.
	void PublishSceneLights(const Maho::FRenderSceneEnvironment& Environment);

	/// @brief Forwards the environment's decals to `GPUDriven::SetDecals` (W2B.4f).
	///
	/// A pure passthrough with ONE piece of state: a byte comparison against the previous publish. A level's
	/// decals are STATIC (1704 of them on the converted factory), so re-packing 300 KB of records every frame
	/// would be pure waste; the guard turns the steady-state cost into one `memcmp` of the published vector.
	void PublishDecals(const Maho::FRenderSceneEnvironment& Environment);

	// ── W3-R3: the reflection-probe IBL + the VoxelSDF DFAO channels ────────────────────────────────
	//
	// The two channels are what stops an interior's `Metalness == 1` surfaces from being black silhouettes
	// and what gives an interior real sky occlusion. Neither bakes a COLOUR: the probe bake integrates the
	// level's own published lights (and nothing else -- the sun / sky / ground gradient is already evaluated
	// per pixel by the shader, so baking it here would double-count it), and the DFAO channel publishes the
	// `VoxelSDF` clipmap handles the mechanism already owns.
	//
	// Both are CHANGE-DETECTED: the probe bake only re-runs when the lights or the probes move, and the DFAO
	// publish only when a clipmap handle or cascade really changed.
	void PublishReflectionProbes(const Maho::FRenderSceneEnvironment& Environment);

	/// @brief Publishes (or withdraws) the `VoxelSDF` DFAO channel from the live clipmap.
	void PublishVoxelSdfAo();

	// ── W0.2 / M10-G1: the SurfaceCache + L2 sky SH indirect channel ────────────────────────────
	//
	// Three responsibilities, each on its OWN cadence so nothing here is per-frame work:
	//   1. SYNC      -- register a changed static primitive's AABB as SurfaceCache mesh cards (an
	//                   incremental, deduplicated pass; a static frame does zero work);
	//   2. LIGHTING  -- push the sun / sky of `FRenderSceneEnvironment` into the cache and bake its L2
	//                   `FSkySh9` (only when the sun or the sky really changed);
	//   3. PUBLISH   -- hand the cache's card table, its two atlases and the SH to `GPUDriven`, which is
	//                   what makes the `GD_SURFACE_CACHE_GI` fragment variant arm.
	//
	// The time-sliced relight itself is recorded by the SurfaceCache plugin's OWN `IRenderFeature` (it
	// registers itself into the renderer when a device appears), so this feature never duplicates that
	// dispatch: it owns the SCENE half and the plugin owns the GATHER half, which is exactly the split the
	// two services' contracts describe.

	/// @brief Drives the channel for this frame (registration, lighting, bake and publication).
	void DriveSurfaceCacheGi(Maho::IRDGBuilder& RDG);

	/// @brief Registers / updates the static primitives of `Snapshot` as SurfaceCache card objects.
	void SyncSurfaceCacheGiObjects(const Maho::FRenderSceneSnapshot& Snapshot);

	/// @brief Packs one primitive's object-space AABB into the box mesh the card capture rasterises.
	void BuildSurfaceCacheGiBoxMesh(const Maho::FNanoMeshAsset& Asset, bool& bOutValid);

	/// @brief Bakes the current sky dome into the nine L2 SH coefficients (the `FSkySh9` the shader reads).
	void BakeSurfaceCacheSkySh(const Maho::FRenderSceneEnvironment& Environment);

	/// @brief Publishes the card table / atlases / SH to `IGPUDrivenService` (and the A-B switch).
	void PublishSurfaceCacheGi();

	/// @brief Records the pending card G-buffer uploads into this frame's graph.
	void RecordSurfaceCacheGiUploads(Maho::IRDGBuilder& RDG);

	/// @brief Records the **sky cube + L2 SH** bake into the CACHE (`ISurfaceCacheService::BakeSkyCubeAndSH`).
	///
	/// This is what closes the "graphical half of the sky" gap: the cards' relight kernel takes its ambient
	/// from the cache's OWN `SkySh` (`uSkyAmbient.w == 1` selects the L2 branch), and that tensor is only
	/// ever written by a bake. Publishing the CPU SH to `GPUDriven` alone therefore lit the MAIN view from a
	/// real sky while the CARDS fell back to the flat hemisphere constant -- an object could be shaded by a
	/// sky it did not receive any indirect light from.
	///
	/// The bake writes into the caller's command list (the service's documented contract: never a
	/// `WaitIdle`), so it is recorded as its own RDG pass. It declares no graph resources because the
	/// service owns the `TextureCube` and leaves it `ShaderRead`; the pass therefore has no edge to any
	/// other pass and simply runs in parallel with them, which is exactly the non-blocking behaviour the
	/// `UploadCardGBuffer` pass beside it already relies on.
	void RecordSurfaceCacheSkyBake(Maho::IRDGBuilder& RDG,
		const Maho::FRenderSceneEnvironment& Environment);

	// ── Gap #2 / 2.1: the VoxelSDF global distance field ────────────────────────────────────────────
	//
	// The producer half of `SurfaceCache`'s SDF occlusion. It is LATE-BOUND and LAZY for the same reason
	// every other optional producer here is: a process without `VoxelSDF.dll` (or one that never arms
	// card GI) must cost nothing, and the clipmap is four 3D textures plus two compute pipelines that
	// only a shadow-mask consumer has any use for.

	/// @brief Makes sure the anonymous `VoxelSDF` service is initialized (idempotent, one-time).
	///
	/// The default `FVoxelSdfConfig` is the plugin's documented industrial one (4 nested cascades at
	/// `16 / 64 / 256 / 1024 m`, `0.25 m` voxels, an 8^3 brick pool), which is what a 100 m factory hall
	/// and a 48-object default scene both fit inside. Nothing scene-specific is frozen in: the ring is
	/// re-centred on the camera every frame by `SyncVoxelSdfClipmap`.
	///
	/// @return `true` when a usable clipmap exists after the call.
	[[nodiscard]] bool EnsureVoxelSdfInitialized();

	/// @brief Advances the clipmap to the camera and publishes one SDF instance per GI object.
	///
	/// The instances are what make the field DESCRIBE the scene: a clipmap with no composed object is a
	/// valid but empty `+MaxDistance` field, which would arm the occlusion path and then cast no shadow.
	/// Each instance reuses ONE baked unit-cube block, transformed by the object's own matrix (see
	/// `SdfUnitCubeAssetId`), and registration is budgeted by `KVoxelSdfMaxInstances` (256).
	void SyncVoxelSdfInstances(const Maho::FVec3& CameraPosition);

	/// @brief Shuts the clipmap down IF this feature initialized it (idempotent, `0`-leak contract).
	void ReleaseOwnedVoxelSdf();

	// ── Gap #2 / 2.2: Lumen SPG + roughness-adaptive hybrid reflections ────────────────────────────
	//
	// The two radiance sources the forward pass now samples for a metal / smooth surface instead of the
	// analytic three-band gradient. Both live in `SurfaceCache` (it owns the images and their layouts),
	// so this feature's job is: create them at the viewport's extent, record them AFTER the scene is
	// shaded, rebuild them when the viewport changes, and publish the handles so the draw can bind them.
	//
	// The occlusion / release contract is the service's own: its `ReleaseResources` destroys the images
	// (`InitializeScreenProbes` / `InitializeHybridReflections` also destroy-and-recreate them on a
	// rebuild), so this feature never owns a raw handle and cannot leak one.

	/// @brief Records this frame's SPG + hybrid-reflection passes (after the scene colour exists).
	void DriveSurfaceCacheIndirect(Maho::IRDGBuilder& RDG, const Maho::FRHIExtent2D& Extent);

	/// @brief Publishes the two texture handles into the GI descriptor (`PublishSurfaceCacheGi`'s tail).
	void PublishSurfaceCacheIndirect();

	/// @brief `true` once the SPG atlas / reflection colour were published and the draw can bind them.
	bool bGiIndirectArmed = false;

	/// @brief The viewport extent the two sources were created at (`0x0` = never).
	Maho::FRHIExtent2D GiIndirectExtent{};

	/// @brief `true` once the "SPG + HybridReflections armed" line has been logged.
	bool bGiIndirectLogged = false;

	/// @brief `true` once the "the producer refused" line has been logged.
	bool bGiIndirectWarned = false;

	/// @brief The octahedron edge / pixels-per-probe the SPG was created with (the shader's constants).
	std::uint32_t GiScreenProbeOctahedron = 8u;
	std::uint32_t GiScreenProbeStride     = Maho::KScreenProbeDownsampleFactor;

	/// @brief The WORLD-NORMAL + ROUGHNESS G-buffer the reflection tracer reads (`{}` = not published).
	///
	/// `GPUDriven` already implements the resolve (`GPUDriven.EmitThinNormalRoughness`: one compute pass
	/// over the visible buffer that writes the interpolated world normal and the material roughness), and
	/// it arms itself the moment a view publishes the target -- so the ONLY thing missing before Gap #2
	/// was a caller that creates it. This feature does, because it is the caller that needs it.
	Maho::FRHITextureHandle GiNormalRoughnessTarget{};

	/// @brief The previous frame's world -> clip, for the SPG's and the reflections' temporal reprojection.
	Maho::FMat4 GiIndirectPrevViewProj = Maho::FMat4::Identity();
	bool        bGiIndirectHistoryValid = false;
	std::uint64_t GiIndirectFrameIndex  = 0u;

	// ── Wave 2A / S1..S7: the virtual-shadow-map channel ────────────────────────────────────────
	//
	// The producer half of the handoff `GPUDriven`'s `GD_VIRTUAL_SHADOW_MAP` variant consumes. Four steps,
	// each on its own cadence so nothing here is per-frame work a static frame pays for:
	//   1. LIGHT    -- the sun becomes the 17-level clipmap (its origin follows the camera) and every
	//                  `bCastShadow` point / spot light becomes 6 / 1 projection records;
	//   2. MARK     -- the scene's visible receivers are sampled and the mechanism's CPU page-marking
	//                  reference resolves them to virtual pages, which the page cache turns into the list of
	//                  pages that really need re-rasterising this frame;
	//   3. RASTER   -- those pages are drawn into the `R32_UInt` physical pool by the mechanism's own pass;
	//   4. PUBLISH  -- the page table + the pool + the projection table go to `GPUDriven`, which is what arms
	//                  the fragment variant.
	//
	// A/B: `MAHO_VSM=0` forces the shipped CSM PCF on the SAME scene (and `=1` forces VSM on when the plugin
	// is installed), so an acceptance run compares the two paths without rebuilding.

	/// @brief The per-frame VSM **state** half: the A/B switch, the light sync (sun clipmap + local
	///        projections), the page-input preparation and the `bVsmEffectiveEnabled` decision.
	///
	/// Records NOTHING into the graph. It must complete BEFORE `GPUDriven` builds the frame's main view,
	/// because that build is what turns `bVsmEffectiveEnabled` into `ShadowCascadeCount == 0`; hence its
	/// two call sites (this feature's own `SetupPasses`, and the `Gather` hook, which `GPUDriven` runs
	/// before it builds any view) and the `Frame` stamp that makes the pair idempotent.
	void UpdateVirtualShadowMapState(std::uint64_t Frame);

	/// @brief The per-frame VSM **pass** half: the ONE `SceneRenderer.VirtualShadowMap` pass (GPU page chain
	///        -> physical page raster, plus the CPU page fallback branch).
	///
	/// Recorded from the `Draw` stage hook (`FVirtualShadowMapHook::OnStageRecord`), never from
	/// `SetupPasses`: `Draw` is the only stage that is provably after this frame's depth prepass and before
	/// the colour pass that samples the page pool.
	void RecordVirtualShadowMapPass(Maho::IRDGBuilder& RDG);

	/// @brief The per-frame GPU **pass** half of the skinned-mesh feature: ONE
	///        `SceneRenderer.GpuSkinning` RDG pass that dispatches every character whose pose changed.
	///
	/// Recorded from the `Prepare` stage hook (`FSkinnedComputeHook::OnStageRecord`), never from
	/// `SetupPasses`: `Prepare` is the only stage that is provably after this frame's pose upload and
	/// before `GPUDriven.PackSkinnedPool` and every view's cull / draw.
	void RecordGpuSkinningPass(Maho::IRDGBuilder& RDG);

	/// @brief One character whose skinned vertex buffer must be recomputed by THIS frame's pass.
	///
	/// A raw pointer to the entry's context plus the values the RDG import needs. The pointer is valid
	/// for the whole frame: the entries live in `DynamicSkinnedMeshes`, which is only mutated from the
	/// `Gather` stage (before this list is built) and from the prune, which runs in that same `Gather` --
	/// i.e. never between the recording of the pass and its execution on a worker thread.
	struct FPendingGpuSkinDispatch
	{
		Maho::FGpuSkinningContext* Context = nullptr;
		Maho::FRHIBufferHandle     SkinnedVertexBuffer{};
		std::uint32_t              VertexCount = 0;
		/// @brief The frame ring slot whose PALETTE this dispatch must read.
		///
		/// Captured at `Gather` time from the same `FGPUDrivenFramePayload::Slot` the palette upload used
		/// (`UploadBonesForSlot(..., Slot)`), so the pair can never cross: the dispatch reads the palette
		/// bytes this frame wrote, and no other in-flight frame's palette is touched (`Render/GpuSkinning.h`
		/// documents the ring contract).
		std::size_t                Slot = 0;
	};

	/// @brief The characters this frame's `Prepare` pass must skin (cleared by the pass that consumes it).
	std::vector<FPendingGpuSkinDispatch> PendingGpuSkinDispatches;

	/// @brief `true` while `SkinnedComputeHook` really occupies the plugin's `Prepare` stage.
	bool bSkinnedHookRegistered = false;

	/// @brief Publishes (or WITHDRAWS) the channel to `IGPUDrivenService` from the current state.
	void PublishVirtualShadowMap();

	/// @brief (Re)builds the receiver samples and the caster lists from the live snapshot.
	///
	/// Gap #4 / 4.2 changed what this produces, not what it is for. Receivers are the scene's own surfaces
	/// (a lattice on every contributing primitive's WORLD AABB, nearest-to-camera first, plus a ground grid
	/// under the camera), and the casters are now the REAL meshes: each record names the already-uploaded
	/// position stream + index buffer of a `RenderKit` `MeshId` and that instance's own model matrix, so the
	/// pool receives the level's real triangles instead of sixteen flattened boxes. The flattened box list
	/// survives as the FALLBACK for a host with no resident mesh geometry.
	void BuildVirtualShadowMapScene(const Maho::FRenderSceneSnapshot& Snapshot);

	/// @brief Publishes (or WITHDRAWS) the thin normal + roughness G-buffer for this frame.
	///
	/// Records one full-screen pass that reconstructs the world normal from the primary view's depth and
	/// writes `{normal, roughness}` into `RenderKit`'s `"Scene3DNormalRoughness"` target. The result is what
	/// `DriveSurfaceCacheIndirect` hands `RecordHybridReflections`, i.e. what turns
	/// `reflections off (no normal/roughness G-buffer)` into a real trace.
	void RecordThinNormalRoughness(Maho::IRDGBuilder& RDG, const Maho::FRHIExtent2D& Extent,
		const Maho::FRenderSceneSnapshot& Snapshot);

	/// @brief Lazily compiles the thin G-buffer's full-screen pass (`true` when it is usable).
	[[nodiscard]] bool EnsureThinNormalPipeline();

	/// @brief Maps a `RenderKit` `MeshId` to a `GPUDriven` nano mesh handle, registering it on first use.
	///
	/// @return An INVALID handle when the kit has no Cluster-LOD asset for it (e.g. `NanoMesh.dll` is not
	///         installed), in which case the caller falls back to the built-in cube so no object is lost.
	[[nodiscard]] Maho::FGPUDrivenNanoMeshHandle ResolveNanoMesh(std::uint32_t MeshId);

	/// @brief Maps a `RenderKit` `MeshId` to a `GPUDriven` WHOLE-MESH range (`1` range == `1` instance).
	///
	/// This is the path that makes a large level load in seconds and lose nothing: the kit skipped the
	/// CPU cluster split on purpose (`UploadStaticMeshRaw(..., bBuildNanoMesh = false)`), and instead of
	/// expanding a 10k-cluster mesh into 10k instances (which is what overflowed the range table, got 171
	/// meshes REJECTED and truncated 60% of the scene), the mesh is registered ONCE straight from the CPU
	/// geometry the kit retained.
	///
	/// It also carries the *precise* world bound: many converted UE meshes have their local origin far
	/// from their geometry (a wall authored in `[-8 m .. 0 m]`), so a bound centred on the model matrix's
	/// translation is several metres off and the GPU frustum cull throws the object away while it still
	/// covers half the screen -- the "geometry-hole" symptom. See `MakeInstanceBounds`.
	///
	/// @return The range id, or `KGPUDrivenInvalidMeshId` when the kit has no CPU geometry for it (in which
	///         case the caller still has the built-in cube as its last resort).
	[[nodiscard]] std::uint32_t ResolveWholeMesh(std::uint32_t MeshId);

	/// @brief `true` when `MeshId` is drawn as ONE whole-mesh instance (the sticky per-mesh decision).
	///
	/// The decision is per MESH and sticky on purpose: the per-frame incremental publisher re-derives each
	/// moved object's instances and compares their COUNT against the span it published last time, so a
	/// decision that flipped between frames would read as a topology change every frame.
	[[nodiscard]] bool IsWholeMesh(std::uint32_t MeshId) const;

	/// @brief Forces `MeshId` onto the whole-mesh path (no-op when it already is there).
	void ForceWholeMesh(std::uint32_t MeshId);

	/// @brief Writes the EXACT world-space cull bound of `Primitive` into `Template`.
	///
	/// `LocalCenter = (BoundsMin + BoundsMax) * 0.5`, `LocalRadius = 0.5 * |BoundsMax - BoundsMin|`, then
	/// `WorldCenter = Model * LocalCenter` and `BoundsRadius = LocalRadius * MaxBasisLength(Model)`. A
	/// degenerate / unfilled AABB is measured from the position stream instead, so the bound is never a
	/// point at the model origin (which is exactly how a偏心 wall gets culled while it is on screen).
	void MakeInstanceBounds(const Maho::FRenderPrimitive& Primitive,
		const Maho::FStaticMeshAsset& Geometry, Maho::FGPUDrivenInstanceDesc& Template) const;

	/// @brief Expands ONE primitive into the instance(s) it draws, whatever geometry path it needs.
	///
	/// The ONE place that decides between the three representations, so the incremental publisher and the
	/// full publisher can never disagree about which one a given object uses:
	///   1. the Cluster-LOD DAG (1 instance per cluster) -- only while its expansion still fits the budget;
	///   2. the WHOLE-MESH range (1 range, 1 instance) -- the real geometry, no CPU cook, no truncation;
	///   3. the neutral cube -- reachable ONLY for a `MeshId` that has neither a DAG nor CPU geometry.
	///
	/// @param InstanceBudget How many more instances the caller can still publish (`KBudget - Out.size()`).
	/// @param bOutUsedWhole Set when the whole-mesh path was taken (the caller counts these).
	/// @param bOutUsedFallback Set when the cube was used (a non-zero count in a healthy scene is a defect).
	/// @param bOutUsedSkeletal Set when the Wave B2b-2 SKINNED branch owned this primitive.
	/// @param FrameSlot The frame ring slot the skinned palette upload must target.
	void AppendPrimitiveInstances(const Maho::FRenderPrimitive& Primitive,
		Maho::FGPUDrivenInstanceDesc Template, std::vector<Maho::FGPUDrivenInstanceDesc>& Out,
		std::size_t InstanceBudget, bool& bOutUsedWhole, bool& bOutUsedFallback,
		bool& bOutUsedSkeletal, std::size_t FrameSlot);

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Wave B2b-2: the DYNAMIC SKINNED MESH half of this feature
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	//
	// The design is §10.1's: `GPUDriven`'s vertex pool is a per-mesh quantized window and the draw stage is
	// blind to where a vertex came from, so "a skinned mesh" in the renderer's terms IS "a mesh whose
	// vertex window is rewritten every frame". What rewrites it is the ENGINE's GPU skinner
	// (`FGpuSkinningContext`, `Render/GpuSkinning.h`) plus `GPUDriven.PackSkinnedPool` -- NOT the CPU.
	// The CPU producer (`ISkeletalRuntime::EvaluateSkinnedVertices` + `UpdateMeshVertices`) survives as the
	// REFERENCE implementation the sandbox grades the GPU kernel against; it is never called from this
	// frame path.
	//
	// The two caches below are keyed by `(InstanceIndex << 32) | InstanceGeneration` -- the SAME pair
	// `FRenderPrimitive` carries -- because a recycled instance must never inherit a dead character's
	// mesh window. (The asset's STATIC draw data -- UV0 / indices / bind AABB / the bind-pose source
	// stream -- is NOT cached here: it is read from `ISkeletalRuntime::GetMeshDrawData`, the component
	// that owns it, on the one frame the window is registered. Nothing in this file picks mesh author
	// data out of a scene snapshot.)

	/// @brief The per-instance DYNAMIC state: one registered mesh window plus its GPU skinning context.
	///
	/// Wave B2b / W4 replaced the CPU producer with the ENGINE's GPU one: the per-frame
	/// `EvaluateSkinnedVertices` + blocking `UpdateMeshVertices` path is GONE, and what remains is
	///   * `SkinningContext` -- `Render/GpuSkinning.h`'s four SSBOs + compute pipeline, whose OUTPUT buffer
	///     (`GetSkinnedVertexBuffer()`, 64 B `FGpuSkinnedVertex`) is what `GPUDriven.PackSkinnedPool`
	///     quantizes into this mesh's pool window, and
	///   * the FROZEN quantization volume, which the cull bound is derived from.
	/// The CPU holds NO per-frame vertex stream any more: the only CPU-side write a steady-state frame
	/// performs is `UploadBones` (a `memcpy` into a persistently mapped `CpuToGpu` palette), which is
	/// exactly the property `IRHI::GetBlockingUploadCount()` must report as +0.
	struct FDynamicSkinnedMesh
	{
		/// @brief The window `RegisterMesh` answered (`KGPUDrivenInvalidMeshId` == not registered yet).
		std::uint32_t MeshId = Maho::KGPUDrivenInvalidMeshId;

		/// @brief The `FSkeletalInstanceView::BoneMatrixRevision` the GPU palette currently holds.
		///
		/// The ONLY re-skin gate: an unchanged revision means "this frame's pose is already on the GPU",
		/// so a paused character costs one integer compare per frame, zero uploads and zero dispatches.
		std::uint32_t BoneMatrixRevision = 0;

		/// @brief The FROZEN quantization volume the window was registered with.
		///
		/// It is declared to `IGPUDrivenService::RegisterMesh` as explicit bounds
		/// (`FGPUDrivenMeshDesc::bHasExplicitBounds`), which is what the window is decoded with for the
		/// rest of its life, so it is kept here for the cull bound only.
		Maho::FVec3 BoxMin{ 0.0f, 0.0f, 0.0f };
		Maho::FVec3 BoxMax{ 0.0f, 0.0f, 0.0f };

		/// @brief The mesh's vertex count: exactly the asset's, i.e. the stream the pack kernel writes.
		std::size_t VertexCount = 0;

		/// @brief The GPU skinning context of THIS character (its source / palette / output SSBOs).
		///
		/// A `unique_ptr` because every handle it owns is released explicitly before the window goes back
		/// to the pool (`Release()`), which is the R14 "0 leaked GPU handle" contract: the destructor would
		/// also do it, but only at a time this module no longer has the device pointer to prove it.
		std::unique_ptr<Maho::FGpuSkinningContext> SkinningContext;

		/// @brief The bone count the context was initialized for (the palette size its SSBOs are sized to).
		std::uint32_t BoneCount = 0;

		/// @brief `true` until the FIRST successful `UploadBones` + enqueue of this entry.
		///
		/// A freshly registered character must be skinned + packed exactly once even though its
		/// `BoneMatrixRevision` may legitimately equal the value it was created with: without this flag a
		/// `Revision == 0` pose would leave the pool window holding the BIND pose it was registered with.
		bool bNeedsFirstSkin = true;
	};

	/// @brief The Wave B2b-2 branch of `AppendPrimitiveInstances`: register / re-skin / emit ONE character.
	///
	/// Contract (§11.3, rewritten for the GPU producer):
	///   1. no runtime, an unknown instance, or `!view.bPoseValid` -> the primitive is SKIPPED this frame
	///      (one frame of a missing character is honest; drawing last frame's pose -- or a T-pose -- is
	///      not);
	///   2. the first frame creates the GPU skinning context, uploads the BIND-POSE source stream ONCE
	///      (a `GpuOnly` upload that never repeats) and registers the dynamic mesh window with a volume
	///      DECLARED explicitly: the bind AABB grown per axis by `max(0.5 m, 0.25 * extent)` -- the P0
	///      approximation of the skeleton-reach box, which §10.1's V5 finding makes mandatory (the box is
	///      FROZEN at registration, so a pose that leaves it would be clamped flat). `RegisterMesh`
	///      validates the declaration against the stream and REFUSES a box that does not contain it, so the
	///      two can never disagree silently. The registration stream is the BIND pose, which is a legal
	///      pose inside that box, so nothing is CPU-skinned to bootstrap the window;
	///   3. every later frame enqueues a GPU skin + pool pack ONLY when `BoneMatrixRevision` moved (or on
	///      the very first skin, see `FDynamicSkinnedMesh::bNeedsFirstSkin`);
	///   4. a failure SKIPS the primitive and logs ONCE. It never degrades to the built-in cube: a cube
	///      where a character should be is worse than an absent character, because it looks like geometry.
	///
	/// @param bOutUsedSkeletal set when this branch owned the primitive (whether or not it emitted).
	/// @param FrameSlot the frame ring slot this frame's palette upload targets (`UploadBonesForSlot`).
	void AppendSkeletalInstance(const Maho::FRenderPrimitive& Primitive,
		Maho::FGPUDrivenInstanceDesc& Template, std::vector<Maho::FGPUDrivenInstanceDesc>& Out,
		bool& bOutUsedSkeletal, std::size_t FrameSlot);

	/// @brief Unregisters and forgets every dynamic skinned mesh whose instance is no longer published.
	///
	/// Called on BOTH exits of `PublishInstances` (the incremental one and the full one): the pool window
	/// belongs to this feature, so a character that disappeared -- hidden, destroyed, or its entity
	/// recycled -- must hand its window back or the pool grows by one window per lifetime.
	void PruneDynamicSkinnedMeshes(const std::unordered_set<std::uint64_t>& LiveKeys);

	/// @brief The key both skinned caches use: `(Index << 32) | Generation`.
	[[nodiscard]] static constexpr std::uint64_t SkeletalInstanceKey(std::uint32_t Index,
		std::uint32_t Generation) noexcept
	{
		return (static_cast<std::uint64_t>(Index) << 32u) | static_cast<std::uint64_t>(Generation);
	}

	/// @brief The sticky whole-mesh decision per `RenderKit` `MeshId` -> the registered range id.
	///
	/// A key whose value is `KGPUDrivenInvalidMeshId` means "this mesh is whole-mesh, but the kit had no
	/// CPU geometry for it": the decision is remembered so the object is not retried (and re-logged) every
	/// frame. Presence of the key IS the decision -- see `IsWholeMesh`.
	std::unordered_map<std::uint32_t, std::uint32_t> RegisteredWholeMeshes;

	// ── Wave B2b-2: the dynamic skinned meshes (see the block above `AppendSkeletalInstance`) ────────

	/// @brief `(Index << 32) | Generation` -> the instance's registered DYNAMIC mesh window.
	std::unordered_map<std::uint64_t, FDynamicSkinnedMesh> DynamicSkinnedMeshes;

	/// @brief One-shot diagnostics, so a missing character is explained once instead of every frame.
	bool bSkeletalNoRuntimeLogged      = false;
	bool bSkeletalNoSourceLogged       = false;
	bool bSkeletalRegisterFailedLogged = false;
	bool bSkeletalUpdateFailedLogged   = false;
	bool bSkeletalHandoffLogged        = false;

	/// @brief The built-in cube the fallback path draws when a `MeshId` has no Cluster-LOD asset.
	[[nodiscard]] std::uint32_t ResolveFallbackMesh();

	/// @brief Maps an albedo texture to a bindless material id (`0` = the plugin's default material).
	/// @note The legacy (non-physical) key: albedo alone, exactly the pre-3A behaviour.
	[[nodiscard]] std::uint32_t ResolveMaterial(Maho::FRHITextureHandle Albedo);

	/// @brief Stage 3: maps a WHOLE physical surface to a bindless material id.
	///
	/// Used only while the 3A HDR pipeline is enabled, where the albedo alone is no longer the identity of a
	/// material: the normal map, the ORM map, the roughness / metalness scalars and the emission all change
	/// the shaded result. The cache is keyed on the exact surface (an ordered map, no hash collisions).
	[[nodiscard]] std::uint32_t ResolveSurfaceMaterial(const Maho::FRenderPrimitive& Primitive);

	/// @brief Drives the engine material service for THIS frame (Gap #1 / 1.3).
	///
	/// Three ordered steps, all of them required for an imported level to shade through `Plugins/Rendering/Material`:
	///   1. resolve the service anonymously (`GetMaterialService()`), so a process without `Material.dll` keeps
	///      the pre-Gap-#1 behaviour instead of a null dereference;
	///   2. `PumpAsyncCompilations(FrameSlot)` -- advance the pending SPIR-V jobs, bounded by the service's own
	///      `MaxCompilesPerPump`, so a 453-material level compiles over a few frames instead of stalling one;
	///   3. `FlushDirtyParameters(FrameSlot)` -- upload ONLY the parameter ranges an instance really changed.
	///
	/// The order is not cosmetic: a permutation that is still compiling has no pipeline, and a parameter upload
	/// for a permutation that does not exist yet has nowhere to go.
	///
	/// @param FrameSlot The frame ring slot (`FFrameAdvance::Slot`), i.e. the `MaterialParamSSBO` slot this
	///                  frame's draws read. Passing another slot's index would flush into a buffer the frame
	///                  is not sampling (a one-frame-late parameter edit, or a torn read).
	void DriveMaterialService(std::size_t FrameSlot);

	/// @brief Creates the two graphics pipelines from the compiled SPIR-V + the standard factory.
	///
	/// Called lazily from `SetupPasses` on the FALLBACK path: a feature is initialized while the renderer
	/// starts, which is BEFORE `RenderKit::Initialize` uploads the built-in meshes / registers the standard
	/// factory. A missing geometry therefore DEFERS the pipeline instead of failing the feature.
	[[nodiscard]] bool CreatePipelines();

	Maho::IRenderService*                     Render = nullptr;
	Maho::IRHI*                               RHI    = nullptr;
	/// @brief Opaque pipeline (`bAlphaBlend = false`) and its alpha-blended twin (depth write off).
	Maho::FRHIPipelineHandle                  Pipeline{};
	Maho::FRHIPipelineHandle                  BlendPipeline{};
	/// @brief 1x1 white `R8G8B8A8_UNorm` fallback, so every draw binds a real sampler.
	Maho::FRHITextureHandle                   WhiteTexture{};
	/// @brief The vertex-binding policy of this feature (`GetRenderKit()->GetLocalVertexFactory()`;
	///        owned by `RenderKit.dll`, so it outlives every feature and is never destroyed here).
	const Maho::IVertexFactory*               VertexFactoryPtr = nullptr;
	/// @brief The compiled shader modules, kept so a DEFERRED pipeline can still be created later.
	std::vector<std::uint32_t>                VertexSpirv;
	std::vector<std::uint32_t>                FragmentSpirv;
	std::array<Maho::FRHIBufferHandle, Maho::SceneRendererInternal::KMaxFeatureSlots> SceneUniformBuffers{};
	std::size_t                               SlotCount = 0;
	bool                                      bResourcesReady = false;

	// ── The GPU-Driven hand-off ────────────────────────────────────────────────────────────

	/// @brief The plugin's service surface (`nullptr` while the classic path owns the frame).
	Maho::IGPUDrivenService*                Driven    = nullptr;
	Maho::IGPUDrivenStageRegistry*          Stages    = nullptr;
	Maho::IGPUDrivenMaterialRegistry*       Materials = nullptr;

	/// @brief `true` while `GatherHook` really occupies the plugin's `Gather` stage.
	bool                                    bHookRegistered = false;

	/// @brief `RenderKit` `MeshId` -> the plugin's cluster-run handle (one range per cluster).
	std::unordered_map<std::uint32_t, Maho::FGPUDrivenNanoMeshHandle> RegisteredNanoMeshes;

	/// @brief Packed albedo texture handle -> bindless material id (one material per distinct texture).
	std::unordered_map<std::uint64_t, std::uint32_t> TextureMaterialCache;

	/// @brief Stage 3: the exact PHYSICAL surface -> bindless material id (only used while HDR is enabled).
	std::map<Maho::SceneRendererInternal::FMaterialSurfaceKey, std::uint32_t> SurfaceMaterialCache;

	/// @brief Stage 3: the local lights last pushed through `SetSceneLights` (the delta comparison baseline).
	std::vector<Maho::FClusteredLightGpu> LastPublishedLights;

	/// @brief W2B.4f: the decals last pushed through `SetDecals` (the `memcmp` baseline).
	std::vector<Maho::FRenderDecal> LastPublishedDecals;

	// ── W3-R3: the two indirect-radiance channels' one-shot diagnostics ─────────────────────────────
	bool bReflectionProbeBakeLogged = false;
	bool bVoxelSdfAoPublishLogged   = false;

	/// @brief Stage 3: `true` once the HDR hand-off has been logged (one line per process, not per frame).
	bool bHdrHandoffLogged = false;

	/// @brief The plain-pool cube a mesh without a Cluster-LOD asset falls back to.
	std::uint32_t                           FallbackMeshId   = Maho::KGPUDrivenInvalidMeshId;
	bool                                    bFallbackRegistered = false;

	/// @brief Last frame's published instance list (the incremental-publish comparison baseline).
	std::vector<Maho::FGPUDrivenInstanceDesc> LastPublishedInstances;

	/// @brief Last frame's primitive snapshot + per-primitive cluster range, so static frames skip
	///        re-expanding 1M+ clusters on the CPU every frame (100x faster interactive FPS).
	struct FPrimitiveClusterSpan
	{
		std::uint32_t Offset = 0;
		std::uint32_t Count  = 0;
	};
	std::vector<Maho::FRenderPrimitive>   LastPublishedPrimitives;
	std::vector<FPrimitiveClusterSpan>    LastPrimitiveSpans;
	bool                                  bLastPhysicalSurface = false;

	/// @brief One-shot diagnostics, so a headless run can prove which renderer really took the frame.
	bool                                    bGPUDrivenHandoffLogged = false;
	bool                                    bFallbackLogged        = false;

	// ── W0.2 / M10-G1: the SurfaceCache GI channel's state ───────────────────────────────────────

	/// @brief One registered scene object: the entity it came from, its card set and its upload state.
	struct FGiObject
	{
		std::uint32_t      EntityIndex = 0;
		std::uint32_t      MeshId      = Maho::KInvalidMeshId;
		std::uint32_t      ObjectId    = Maho::KSurfaceCacheInvalidIndex;
		Maho::FMat4        LastMatrix  = Maho::FMat4::Identity();
		Maho::FVec3        BaseColor{ 0.8f, 0.8f, 0.8f };
		std::uint32_t      CardCount   = 0;
		bool               bUploadQueued = false;
		bool               bUploaded     = false;
		/// @brief Gap #2 / 2.1: this object's LOCAL AABB, i.e. exactly the box its cards were projected
		///        from. The `VoxelSDF` instance is composed from the SAME extents, so the field and the
		///        cards describe one surface instead of two approximations of it.
		Maho::FVec3        LocalBoundsMin{ -0.5f, -0.5f, -0.5f };
		Maho::FVec3        LocalBoundsMax{ 0.5f, 0.5f, 0.5f };
		/// @brief `true` once this object's occluder instance is in the `VoxelSDF` instance table.
		bool               bSdfInstanceRegistered = false;
		/// @brief The object as `RegisterObject` returned it (its atlas rects are what an upload addresses).
		Maho::FSurfaceCacheObject Registered{};
	};

	/// @brief The service probe (re-resolved every frame, so a hot-plugged plugin is picked up).
	Maho::ISurfaceCacheService* SurfaceCache = nullptr;

	// ── Gap #1 / 1.3: the ENGINE material service bridge ─────────────────────────────────────────────
	//
	// `Material.dll` is resolved ANONYMOUSLY every frame (`GetMaterialService()` is a header-only probe), so a
	// process that never installs it keeps exactly the pre-Gap-#1 behaviour and this feature still draws.
	//
	// The bridge has three jobs, and none of them is optional once the plugin IS installed:
	//   1. PUMP the asynchronous permutations (`PumpAsyncCompilations`), or a material that was enqueued at
	//      registration would never leave the checkerboard proxy;
	//   2. FLUSH the dirty parameter ranges (`FlushDirtyParameters`), or an instance's overrides would never
	//      reach the `MaterialParamSSBO` the shader reads;
	//   3. publish the REAL `MaterialInstanceIndex` / `Generation` / `ShadingBinId` of every surface, so the
	//      bindings `ResolveSurfaceMaterial` writes into the GPU record describe a live instance.
	Maho::IMaterialService* MaterialProvider = nullptr;

	/// @brief `true` once the one-shot `MaterialService bridge` statistics line has been printed.
	bool bMaterialBridgeLogged = false;

	/// @brief The service's own counters as of the LAST frame (the delta is what the log line reports).
	std::uint32_t MaterialBridgeLastMaterials = 0u;
	std::uint32_t MaterialBridgeLastInstances = 0u;

	/// @brief The A/B switch (`MAHO_SURFACE_CACHE_GI` overrides it: `0` forces the pre-W0.2 ambient).
	bool bSurfaceCacheGiSwitch = true;

	/// @brief `true` once the environment variable was read (once per process).
	bool bSurfaceCacheGiEnvRead = false;

	/// @brief The registered objects (bounded by `KMaxGiObjects`; the card budget is the real ceiling).
	std::vector<FGiObject> GiObjects;

	/// @brief The card G-buffer uploads this frame's pass must record (index into `GiObjects` + the card).
	struct FGiPendingUpload
	{
		std::uint32_t ObjectSlot = 0;
		std::uint32_t CardIndex  = 0;
	};
	std::vector<FGiPendingUpload> GiPendingUploads;
	std::vector<Maho::FMeshCardGBuffer> GiPendingBuffers;

	/// @brief The card resolution the box projection asks for (`16` == the cheapest legal tile).
	std::uint32_t GiCardResolution = Maho::KSurfaceCardMinResolution;

	/// @brief The baked L2 sky SH the GPUDriven fragment stage reads (`FSkySh9`'s 9 RGB coefficients).
	Maho::FSkySh9 GiSkySh{};

	/// @brief `true` when `GiSkySh` needs a re-bake (the sun / the sky changed, or nothing baked yet).
	bool bGiSkyShDirty = true;

	/// @brief `true` while the CACHE's own `SkyCube` + `SkySh` still have to be (re-)baked for this dome.
	///
	/// A separate flag from `bGiSkyShDirty` on purpose: the CPU SH and the cache's bake are two different
	/// outputs of the SAME dome, and the cache half additionally retries until it has baked at least once
	/// (`Stats.SkyBakes == 0`), so a first-frame failure cannot leave the cards on the flat hemisphere for
	/// the rest of the process.
	bool bGiSkyCubeBakePending = true;

	/// @brief The sky / sun inputs the last bake used (the change detection).
	Maho::FVec3 GiLastSunDirection{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 GiLastSkyColor{ 0.0f, 0.0f, 0.0f };
	float       GiLastSkyIntensity = -1.0f;
	float       GiLastSunIntensity = -1.0f;

	/// @brief One-shot diagnostics for the channel's arming (one line per process, never per frame).
	bool bSurfaceCacheGiLogged   = false;
	bool bSurfaceCacheGiWarned   = false;

	// ── Gap #2 / 2.1: the VoxelSDF clipmap this feature owns ─────────────────────────────────────────
	//
	// `SurfaceCache`'s shadow masks sphere-trace the global distance field through
	// `Maho::GetVoxelSDF()`, and until this block existed NOTHING in the process ever initialized that
	// service -- so `ResolveSdfClipmap` found a valid pointer with no sampleable cascade and every
	// relight logged `SDF occlusion unavailable (no VoxelSDF service)`.
	//
	// The ownership rule is `RenderKit`'s `bOwnedAtmosphereInit` one, for the same reason: the
	// initializer must be the one that shuts it down, and it must happen while the device is still
	// alive (a 3D clipmap, its staging buffers and two compute pipelines are GPU objects).

	/// @brief The anonymous probe (re-resolved every frame: a hot-plugged DLL is picked up).
	Maho::IVoxelSDFService* VoxelSdf = nullptr;

	/// @brief `true` when THIS feature called `Initialize` and therefore owes the `Shutdown`.
	bool bOwnedVoxelSdfInit = false;

	/// @brief `true` once the "clipmap armed" line has been logged.
	bool bVoxelSdfLogged = false;

	/// @brief `true` once the "SDF instances published" line has been logged.
	bool bSdfInstancesLogged = false;

	/// @brief The `VoxelSDF` occluder count the last "occlusion armed" line reported (`0` == never logged).
	///
	/// The registration runs at `KMaxGiObjectRegistrationsPerFrame` new objects per frame, so the count climbs
	/// over the first frames of a level load; reporting it on every CHANGE is what makes the last line of a
	/// run the real number instead of the first frame's slice.
	std::uint32_t SdfInstancesReported = 0u;

	/// @brief The one shared unit-cube SDF block every GI object's instance reuses (`KSdfInvalidAssetId` = none).
	///
	/// One asset for every box is not a shortcut: the compose kernel transforms the block through the
	/// instance's `LocalToWorld`, so a unit cube scaled/translated/rotated by the object's own matrix IS
	/// that object's oriented box. Baking one block per object would spend `N` arena slots to produce
	/// the same field.
	std::uint32_t SdfUnitCubeAssetId = Maho::KSdfInvalidAssetId;

	/// @brief How many `RegisterSdfInstance` calls this feature has made (the engine's budget is 256).
	std::uint32_t SdfInstancesRegistered = 0u;

	/// @brief The script position of the last clipmap update (the ring only scrolls when the camera moved).
	Maho::FVec3 VoxelSdfLastCamera{ 0.0f, 0.0f, 0.0f };
	bool         bVoxelSdfCameraValid = false;

	/// @brief The usability of the LAST published descriptor (the transition logger's baseline).
	bool bGiLastPublishedUsable  = false;

	/// @brief The box mesh one card capture rasterises (`CaptureCardGBuffer` needs triangles).
	std::vector<Maho::FVec3>         GiBoxPositions;
	std::vector<Maho::FVec3>         GiBoxNormals;
	std::vector<std::uint32_t>       GiBoxIndices;

	// ── Wave 2A / S1..S7: the virtual-shadow-map channel's state ─────────────────────────────────

	/// @brief The service probe (re-resolved every frame, so a hot-plugged plugin is picked up).
	Maho::IVirtualShadowMapService* VirtualShadowMap = nullptr;

	/// @brief The A/B switch (`MAHO_VSM` overrides it: `0` forces the shipped CSM PCF).
	bool bVirtualShadowMapSwitch = true;

	/// @brief `true` when `MAHO_VSM=1` was set EXPLICITLY: VSM then replaces CSM on any scene size.
	bool bVirtualShadowMapForceOn = false;

	/// @brief The switch the CURRENT frame really ran with (`false` = the CSM owns the sun shadow).
	///
	/// This is the value the draw path must be armed from, and it is NOT the same thing as
	/// `bVirtualShadowMapSwitch`: it stays `false` on a process with no `VirtualShadowMap.dll`, on a frame
	/// whose device refused the mechanism, and while `MAHO_VSM=0` asks for the shipped CSM. Gap #4 removed
	/// the last reason it could differ for a LARGE world (the 128-primitive scene-scale gate), so a converted
	/// level now arms the VSM like any other scene.
	bool bVsmEffectiveEnabled = false;

	/// @brief `true` once the environment variable was read (once per process).
	bool bVirtualShadowMapEnvRead = false;

	/// @brief One-shot line naming the LOCAL shadow-light budget this frame published (F2).
	///
	/// The number is the observable behind "the manifest's castShadow bit really reaches the projector":
	/// before F2 the importer forced every local `bCastShadow` to `false`, so this count was structurally
	/// `0` no matter what the level authored.
	bool bVsmLocalLightsLogged = false;

	/// @brief One-shot diagnostics: the "armed" line and the "refused" warning.
	bool bVirtualShadowMapLogged = false;
	bool bVirtualShadowMapWarned = false;

	/// @brief How many frames the channel has been armed (the one-shot report's fallback trigger).
	std::uint32_t VsmArmedFrameCount = 0u;

	/// @brief The caster list (world-space `vec3` triangles) and the resident GPU copy of it.
	///
	/// This is the ANALYTIC FALLBACK: the flattened-triangle path a host with no resident mesh geometry
	/// still needs (a kit whose CPU geometry was dropped by a cook, a `--test-vsm` fixture). The real
	/// geometry path below is what a converted level uses.
	Maho::FRHIBufferHandle            VsmCasterBuffer{};
	std::uint32_t                     VsmCasterCapacity = 0u;
	std::vector<float>                VsmCasterPositions;
	std::uint32_t                     VsmCasterVertexCount = 0u;

	// ── Gap #4 / 4.2: the REAL-MESH caster list (the path a converted level uses) ────────────────
	//
	// Each record names an ALREADY-UPLOADED position stream + index buffer (`Render->GetMeshGeometry`,
	// i.e. the very buffers the opaque pass draws), so adopting the real-geometry page raster costs no
	// VRAM, no upload and no CPU copy of a single vertex. Rebuilt only when the scene or the camera really
	// changed, and truncated to `KVsmMeshCasterBudget` BIGGEST-FIRST casters (walls / roofs / beams / the
	// ground before the props), which is the documented budget the per-page cull then works inside.
	std::vector<Maho::FVsmMeshCasterDraw> VsmMeshCasters;
	std::uint32_t                        VsmMeshCasterTriangles = 0u;
	std::uint32_t                        VsmMeshCasterCandidates = 0u;

	/// @brief `true` when the caster list changed since the last upload (a static frame uploads nothing).
	bool bVsmCastersDirty = true;

	/// @brief The receiver samples the CPU page-marking reference consumes.
	std::vector<Maho::FVsmReceiverSample> VsmReceivers;

	/// @brief An IMMUTABLE view of `VsmReceivers`, published once per rebuild.
	///
	/// The GPU page chain's desc cannot carry it (M4-A marks the primary view's PIXELS, not world points),
	/// so the receiver list is the CPU page path's input only. The list is captured by the page pass, which
	/// records on a worker long after this frame's setup body returned, so the capture must own an
	/// immutable copy: a raw pointer into `VsmReceivers` would alias the NEXT frame's rebuild. It is
	/// rebuilt with the list (never per frame), which is what keeps a static scene's marking cost at zero.
	std::shared_ptr<const std::vector<Maho::FVsmReceiverSample>> VsmReceiverView;

	/// @brief `true` once the mechanism left the pool in `ShaderRead` and this feature must restore it.
	///
	/// The mechanism's own layout cursor never leaves `ColorAttachment` (its raster pass "ensures" that state
	/// and early-returns), so the ONE transition it cannot know about is the one that hands the pool to the
	/// sampler. This flag is the other half of that contract: the frame's pass restores the pool to
	/// `ColorAttachment` BEFORE calling into the mechanism and leaves it in `ShaderRead` after, which keeps
	/// the two cursors in agreement at every call and the validation layer silent.
	bool bVsmPoolInShaderRead = false;

	/// @brief The per-light projection lookup published to `GPUDriven` (index + 1, `0` = no shadow).
	std::array<std::uint32_t, Maho::KGPUDrivenVsmMaxLocalLights> VsmLocalShadowProjection{};

	/// @brief The scene the caster/receiver lists were built from (the change detector).
	Maho::FVec3  VsmLastViewOrigin{ 0.0f, 0.0f, 0.0f };
	std::uint64_t VsmLastSceneHash = 0u;
	bool          bVsmSceneBuilt   = false;

	// ── Round 5 / U2: the state/pass split's bookkeeping ────────────────────────────────────────────

	/// @brief The frame number `UpdateVirtualShadowMapState` last ran for (`~0` = never).
	///
	/// The stamp is what makes the two call sites (this feature's `SetupPasses` and the `Gather` hook)
	/// ONE per-frame update instead of two: the renderer may reach either first depending on how its
	/// topological sort ordered the `Scene3D` features, and re-running the ranking / publication inside
	/// the same frame would re-shuffle the projection records after the view was built from them.
	std::uint64_t VsmStateFrame = ~std::uint64_t{ 0 };

	/// @brief `true` while THIS frame still owes its VSM pass to the `Draw` hook.
	///
	/// Cleared by `RecordVirtualShadowMapPass`, so the hook records exactly one pass per frame even
	/// though `GPUDriven` fires `Draw` once per VIEW.
	bool bVsmPassPending = false;

	/// @brief The snapshot the state half ran on. The record half uses the SAME one, so the page table and
	///        the page marker's projection matrix can never come from two different frames.
	std::shared_ptr<const Maho::FRenderSceneSnapshot> VsmFrameSnapshot;

	/// @brief `true` while `VirtualShadowMapHook` really occupies the plugin's `Draw` stage.
	///
	/// The channel is armed ONLY while its recorder is installed: withdrawing the CSM with no `Draw` hook
	/// in the table would leave the sun with no shadow at all.
	bool bVsmHookRegistered = false;

	/// @brief `true` once the one-shot "the Draw hook was rejected" warning was printed.
	bool bVsmHookWarned = false;

	/// @brief `true` once the one-shot "the GpuSkinning Prepare hook was rejected" warning was printed.
	bool bSkinnedHookWarned = false;

	// ── Gap #4 / 4.3: the THIN normal + roughness G-buffer producer ───────────────────────────────
	//
	// `RenderKit` owns the image (`"Scene3DNormalRoughness"`); this feature is the PRODUCER, exactly like
	// the sky is the producer of the HDR colour. The pass records into that target every frame while the
	// 3A pipeline is live, and `DriveSurfaceCacheIndirect` hands the same handle to the reflection tracer.
	Maho::FRHIPipelineHandle       ThinNormalPipeline{};
	std::vector<std::uint32_t>     ThinNormalVertexSpirv;
	std::vector<std::uint32_t>     ThinNormalFragmentSpirv;
	/// @brief Per-ring-slot uniform block the pass reads (camera basis + the projection terms).
	std::array<Maho::FRHIBufferHandle, Maho::SceneRendererInternal::KMaxFeatureSlots> ThinNormalUniformBuffers{};
	bool                           bThinNormalLogged = false;
};
