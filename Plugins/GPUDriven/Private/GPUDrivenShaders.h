/// @file
/// @brief The GLSL `#version 450` sources `GPUDriven.dll` renders with: the per-instance cull compute
///        kernel, and the vertex / fragment pair of the one multi-draw-indirect call.
///
/// Why a string literal instead of a `.glsl` asset: the shaders are compiled through
/// `IRenderService::CompileGlslStageToSpirv` (the renderer's shaderc), so this DLL never links a shader
/// compiler and its PE import table cannot gain one. The exact C++ mirrors of the two buffer structs live
/// in `GPUDrivenInternal.h`, with `static_assert`ed byte sizes (112 B instance / 80 B range) — nothing in
/// the compiler checks a GLSL layout, so those assertions are the only guard against a silent misalignment.
#pragma once

#include <string_view>

namespace Maho::GPUDriven::Detail
{

/// @brief The GPU-scene SCATTER kernel (`local_size_x = 64`: one lane per changed row).
///
/// The steady-state counterpart of a full instance upload: `DeltaTable` holds one 128 B record per row that
/// actually moved this frame (`x` = target row), and this kernel folds each record into the RESIDENT scene.
/// The scene buffer is `GpuOnly`, so the CPU never maps it — which is what lets the table live across a
/// level load without a single blocking transfer.
inline constexpr std::string_view KScatterShader = R"GLSL(#version 450

layout(local_size_x = 64) in;

// Mirrors `FGPUDrivenInstanceGpu` (112 B) and `FGPUDrivenScatterEntry` (128 B), byte for byte.
struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

struct Entry
{
  uvec4 IndexPad;   // x = target row, yzw = reserved
  mat4  Model;
  vec4  Tint;
  vec4  Bounds;
  uvec4 Meta;       // x = mesh range, y = UserData
};

layout(set = 0, binding = 12) readonly buffer DeltaTable { Entry uEntries[]; };
layout(set = 0, binding = 13) writeonly buffer SceneTable { Instance uInstances[]; };

layout(push_constant) uniform Push
{
  vec4 uParams; // x = entry count, y = scene capacity, zw = reserved
} pc;

void main()
{
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(pc.uParams.x))
  {
    return;
  }

  const Entry Source = uEntries[Id];
  const uint Target = Source.IndexPad.x;
  if (Target >= uint(pc.uParams.y))
  {
    return; // a stale row index is dropped, never folded onto another object
  }

  Instance Folded;
  Folded.Model  = Source.Model;
  Folded.Tint   = Source.Tint;
  Folded.Bounds = Source.Bounds;
  Folded.Meta   = Source.Meta;
  uInstances[Target] = Folded;
}
)GLSL";

/// @brief Depth -> RGBA8 conversion (the bridge from a depth attachment to the HZB input).
///
/// The HZB chain and its readback both work on RGBA8 (`ReadbackTexture` accepts nothing else), while the
/// depth attachment is `D32_SFloat`. This pass samples the depth buffer and writes the standard-depth value
/// into R, so the pyramid built from it is byte-comparable and the occlusion test reads the SAME encoding.
inline constexpr std::string_view KDepthToColorShader = R"GLSL(#version 450

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uDepth;
layout(set = 0, binding = 16, rgba8) uniform writeonly image2D uOut;

layout(push_constant) uniform Push
{
  uvec4 uParams; // x = width, y = height
} pc;

void main()
{
  const ivec2 Pix = ivec2(gl_GlobalInvocationID.xy);
  if (Pix.x >= int(pc.uParams.x) || Pix.y >= int(pc.uParams.y))
  {
    return;
  }
  const vec2  Uv      = (vec2(Pix) + 0.5) / vec2(float(pc.uParams.x), float(pc.uParams.y));
  // 16-bit fixed point in R (high) / G (low): an 8-bit value cannot separate 4 m from 6 m under a
  // 0.1..100 perspective projection (both land on 249/255), which silently disables occlusion culling.
  const uint  Depth16 = uint(clamp(textureLod(uDepth, Uv, 0.0).r, 0.0, 1.0) * 65535.0 + 0.5);
  imageStore(uOut, Pix, vec4(float(Depth16 >> 8u) / 255.0, float(Depth16 & 255u) / 255.0, 0.0, 1.0));
}
)GLSL";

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
inline constexpr std::string_view KPhase2Shader = R"GLSL(#version 450

layout(local_size_x = 64) in;

// Both structs mirror the C++ records byte for byte: `FGPUDrivenInstanceGpu` is 112 B and
// `FGPUDrivenMeshRangeGpu` is 80 B. A short declaration here does not fail to compile -- it silently reads
// the previous record's tail, which is exactly how a "closed" two-phase loop stays broken.
struct Instance
{
  mat4  Model;
  vec4  Tint;
  vec4  Bounds;
  uvec4 Meta;
};
struct MeshRange
{
  uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags (bit 0 = ClusterLOD)
  vec4  Min;          // xyz = object-space AABB minimum, w = SelfError
  vec4  Extent;       // xyz = object-space AABB extent, w = ParentError
  vec4  LocalBounds;  // xyz = cluster local sphere centre, w = radius
  vec4  ParentBounds; // xyz = parent group local sphere centre, w = radius
};

layout(set = 0, binding = 12) readonly buffer InstanceTable { Instance uInstances[]; };
layout(set = 0, binding = 13) readonly buffer MeshRanges { MeshRange uRanges[]; };
layout(set = 0, binding = 14) buffer DrawCommands { uint uWords[]; };
#define K_BUCKETS 4
layout(set = 0, binding = 15) buffer DrawCount { uint uCounts[K_BUCKETS * 2u]; };
// Two sampled pyramids: slot 0 is the one Phase 1 used (the PREVIOUS frame), slot 1 is the one this frame's
// depth produced. `Set 0 sampled slot i` maps to `binding = KMaxUniformBindings + i`, i.e. 4 and 5.
layout(set = 0, binding = 4) uniform sampler2D uHzbPrevious;
layout(set = 0, binding = 5) uniform sampler2D uHzbCurrent;

layout(set = 0, binding = 0) uniform CullView
{
  vec4 uPlanes[6];
  mat4 uViewProj;
  vec4 uCameraPos;  // xyz = eye, w = the Cluster-LOD normalized screen-space error threshold
  vec4 uParams;     // x = instance count, y = per-bucket capacity, z = range count, w = occlusion armed
} uView;

// ── Cluster-LOD cut (NanoMesh cluster ranges only) ───────────────────────────────────────────
//
// `Flags` bit 0 marks a NanoMesh cluster; every other range short-circuits to `true`, so this cannot change
// the behaviour of a traditional whole-mesh registration.
//
// Both errors are OBJECT-SPACE metres, projected into the SAME normalized screen-space metric the caller
// publishes in `uCameraPos.w`:
//   * `SelfProj`   -- how far THIS cluster's triangles are from the exact surface (small == faithful);
//   * `ParentProj` -- how far its PARENT GROUP's representation is (the coarser alternative).
// Keeping the cluster iff `SelfProj <= T && ParentProj > T` selects ONE cut of the DAG for budget T: the
// finest representation the budget can still afford, never a cluster whose parent would be indistinguishable
// from it (that parent is drawn instead). A cluster's `ParentError` IS its parent level's `SelfError`, so
// adjacent levels test complementary halves of the same inequality -- at any distance the budget is crossed
// at exactly ONE level -- and a root's `ParentError` of `1e30` (`ParentProj == 1e30`) closes the coarse end,
// which is why the cut never collapses to nothing.
//
// `ProjScale = cot(fovY / 2)` is read back out of the view-projection (`abs(uViewProj[1][1])`, with a 0.1
// floor for a degenerate matrix), and the distance is measured to the sphere's NEAR surface, clamped to 1 mm
// so a camera INSIDE a cluster sphere cannot divide by zero. `MaxScale` is the largest basis-vector length of
// the instance matrix, so a scaled object's error scales with its pixels.
bool PassesClusterLodCut(Instance Inst, MeshRange Range)
{
  if ((Range.Range.w & 1u) == 0u)
  {
    return true; // a traditional whole-mesh range
  }

  const float Threshold = max(uView.uCameraPos.w, 1.0e-5);
  const float MaxScale  = max(max(length(Inst.Model[0].xyz), length(Inst.Model[1].xyz)),
                              length(Inst.Model[2].xyz));
  const float ProjScale = max(abs(uView.uViewProj[1][1]), 0.1);

  const vec3  SelfCenter = (Inst.Model * vec4(Range.LocalBounds.xyz, 1.0)).xyz;
  const float SelfRadius = Range.LocalBounds.w * MaxScale;
  const float SelfDist   = max(length(SelfCenter - uView.uCameraPos.xyz) - SelfRadius, 1.0e-3);
  const float SelfProj   = (Range.Min.w <= 0.0)
    ? 0.0
    : (Range.Min.w * MaxScale * ProjScale) / SelfDist;

  const vec3  ParentCenter = (Inst.Model * vec4(Range.ParentBounds.xyz, 1.0)).xyz;
  const float ParentRadius = Range.ParentBounds.w * MaxScale;
  const float ParentDist   = max(length(ParentCenter - uView.uCameraPos.xyz) - ParentRadius, 1.0e-3);
  const float ParentProj   = (Range.Extent.w >= 1.0e29)
    ? 1.0e30
    : (Range.Extent.w * MaxScale * ProjScale) / ParentDist;

  return (SelfProj <= Threshold) && (ParentProj > Threshold);
}

// CONSERVATIVE hierarchical-Z test (P3.2), on an ADAPTIVE pyramid level (P3.2g).
//
// Projecting the sphere's CENTRE to a single texel under-estimates its footprint: an object can sit behind a
// narrow occluder at its centre while its silhouette pokes out on both sides, and a single-texel answer then
// culls something that is visibly on screen. This walks the bound's 8-corner AABB in CLIP space, keeps the
// union of the projected corners (a rectangle that CONTAINS the whole bound for any camera pose), samples the
// pyramid at its four corners plus the centre, and compares the bound's NEAR depth against the MAXIMUM of the
// five occluders. Taking the maximum is the only conservative reduction for a standard (larger == farther)
// depth encoding: `NearZ > max(occluders)` is the exact statement "every texel this bound covers is in front".
//
// The five fetches happen at the mip level whose texel is as large as half the rectangle (see the level
// selection below), which is what makes those five points cover the WHOLE rectangle instead of five isolated
// texels: a full-screen bound reads a coarse, conservatively MAX-reduced level, so a single far pixel buried
// anywhere under it survives the reduction and keeps the bound visible.
//
// A corner at or behind the eye plane (`w <= 0`) means the bound straddles the camera, where no screen-space
// rectangle means anything: report "not occluded" and keep it.
bool OccludedByPyramid(sampler2D Pyramid, vec3 Center, float Radius, uint Near16)
{
  vec2 MinUv = vec2(2.0);
  vec2 MaxUv = vec2(-2.0);
  for (int Corner = 0; Corner < 8; ++Corner)
  {
    const float OffsetX = ((Corner & 1) != 0) ? Radius : -Radius;
    const float OffsetY = ((Corner & 2) != 0) ? Radius : -Radius;
    const float OffsetZ = ((Corner & 4) != 0) ? Radius : -Radius;
    const vec4  Clip    = uView.uViewProj * vec4(Center + vec3(OffsetX, OffsetY, OffsetZ), 1.0);
    if (Clip.w <= 1.0e-4)
    {
      return false;
    }
    const vec2 Uv = Clip.xy / Clip.w * 0.5 + 0.5;
    MinUv = min(MinUv, Uv);
    MaxUv = max(MaxUv, Uv);
  }

  const vec2 Lo = clamp(MinUv, vec2(0.0), vec2(1.0));
  const vec2 Hi = clamp(MaxUv, vec2(0.0), vec2(1.0));

  // ADAPTIVE LEVEL SELECTION (P3.2g): the pyramid is ONE multi-mip image, so the level is a real choice
  // instead of a hard-coded `0.0`. A level-L texel covers 2^L mip-0 texels, so the level whose texel spans
  // at least half the rectangle's longest side makes the four corner samples + the centre cover the WHOLE
  // rectangle -- a finer level would walk a huge rectangle with 5 fetches (and miss whatever hides between
  // them), a coarser one would let one texel straddle more than the object itself.
  //
  //   MaxDim px -> level ceil(log2(MaxDim * 0.5))  (0 for a sub-2-pixel rectangle)
  //
  // Clamped to `textureQueryLevels - 1`, and a single-mip pyramid (a 1x1 / 8x1 unit-test occluder) reports
  // MaxMip == 0, so its behaviour is EXACTLY the fixed level 0 the earlier tests pinned.
  const ivec2 BaseSize = textureSize(Pyramid, 0);
  const int   MaxMip   = max(textureQueryLevels(Pyramid) - 1, 0);
  const vec2  RectPx   = (Hi - Lo) * vec2(BaseSize);
  const float MaxDim   = max(RectPx.x, RectPx.y);
  const float RawMip   = (MaxDim > 1.0) ? ceil(log2(max(MaxDim * 0.5, 1.0))) : 0.0;
  const float MipLevel = clamp(RawMip, 0.0, float(MaxMip));

  vec2 Samples[5];
  Samples[0] = Lo;
  Samples[1] = vec2(Lo.x, Hi.y);
  Samples[2] = vec2(Hi.x, Lo.y);
  Samples[3] = Hi;
  Samples[4] = (Lo + Hi) * 0.5;

  uint MaxOccluder = 0u;
  for (int Index = 0; Index < 5; ++Index)
  {
    const vec4 Texel = textureLod(Pyramid, Samples[Index], MipLevel);
    MaxOccluder = max(MaxOccluder,
      uint(round(Texel.r * 255.0)) * 256u + uint(round(Texel.g * 255.0)));
  }
  return Near16 > MaxOccluder;
}

void main()
{
  // ONE lane per instance (not per queue entry): the deferred set is re-derived from the two pyramids, so
  // this kernel is independent of what the Phase-1 dispatch wrote.
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(uView.uParams.x))
  {
    return;
  }
  if (uView.uParams.w < 0.5)
  {
    return; // Phase 1 ran with the occlusion test DISARMED: nothing can have been deferred
  }

  const Instance Inst = uInstances[Id];
  const float Radius  = Inst.Bounds.w;
  const uint  RangeIndex = Inst.Meta.x;
  if (RangeIndex == 0xFFFFFFFFu || RangeIndex >= uint(uView.uParams.z) || Radius <= 0.0)
  {
    return;
  }

  // Phase 1 only ever DEFERS an instance that passed the frustum, so a frustum rejection here is a
  // rejection there too.
  for (uint Plane = 0; Plane < 6u; ++Plane)
  {
    if (dot(uView.uPlanes[Plane].xyz, Inst.Bounds.xyz) + uView.uPlanes[Plane].w < -Radius)
    {
      return;
    }
  }

  const MeshRange RangeData = uRanges[RangeIndex];

  // The Cluster-LOD cut sits BETWEEN the frustum and the occlusion test, in the SAME order Phase 1
  // evaluates it: a cluster outside the current LOD cut was never a Phase-1 candidate, so it can never be a
  // Phase-2 recovery either (and recovering a coarse cluster while its children are on screen is exactly
  // the double-draw the cut exists to prevent).
  if (!PassesClusterLodCut(Inst, RangeData))
  {
    return;
  }

  // Walk the bound TOWARD the eye by its radius and project THAT point: it is the nearest depth the bound
  // can produce, which is what makes the test conservative. `normalize(vec3(0))` is a NaN, so the
  // degenerate "camera inside the bound" case falls back to a fixed axis instead of poisoning the compare.
  const vec3  ToEye     = uView.uCameraPos.xyz - Inst.Bounds.xyz;
  const float ToEyeDist = length(ToEye);
  const vec3  ToEyeUnit = (ToEyeDist > 1.0e-4) ? (ToEye / ToEyeDist) : vec3(0.0, 0.0, 1.0);
  const vec4  NearClip  = uView.uViewProj * vec4(Inst.Bounds.xyz + ToEyeUnit * Radius, 1.0);
  const float NearZ     = clamp(NearClip.z / max(NearClip.w, 1.0e-4), 0.0, 1.0);
  const uint  Near16    = uint(NearZ * 65535.0);

  // The queue's definition, evaluated in one lane: "the PREVIOUS pyramid occluded it" (Phase 1 deferred it)
  // AND "the CURRENT pyramid does not" (this frame the occluder is gone). The first half also keeps the
  // instances Phase 1 already appended out of this list -- appending them again would draw them twice.
  const bool bPreviousOccluded = OccludedByPyramid(uHzbPrevious, Inst.Bounds.xyz, Radius, Near16);
  const bool bCurrentOccluded  = OccludedByPyramid(uHzbCurrent, Inst.Bounds.xyz, Radius, Near16);
  if (!bPreviousOccluded)
  {
    return;
  }
  if (bCurrentOccluded)
  {
    return; // still occluded by THIS frame: drop it for good
  }

  const uint Bucket = min(Inst.Meta.z, uint(K_BUCKETS - 1));
  const uint Index  = atomicAdd(uCounts[Bucket], 1u);
  if (Index >= uint(uView.uParams.y))
  {
    return;
  }
  const uint Base = (Bucket * uint(uView.uParams.y) + Index) * 5u;
  uWords[Base + 0u] = RangeData.Range.y; // indexCount
  uWords[Base + 1u] = 1u;                // instanceCount
  uWords[Base + 2u] = RangeData.Range.x; // firstIndex
  uWords[Base + 3u] = RangeData.Range.z; // vertexOffset
  uWords[Base + 4u] = Id;                // firstInstance
}
)GLSL";

/// @brief The HZB downsample kernel: one level per dispatch, 2x2 MAX, clamp-to-edge on odd extents.
///
/// Mirrors `Hzb::BuildPyramid` exactly -- including the rule that a partially covered block IGNORES its
/// missing children (clamp-to-edge) instead of treating them as `1.0`, which would saturate every odd level
/// and silently disable culling there. RGBA8 with the value in R is deliberate: `ReadbackTexture` only
/// accepts RGBA8, and that is what lets the regression compare this kernel against the CPU reference.
inline constexpr std::string_view KHzbShader = R"GLSL(#version 450

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 16, rgba8) uniform readonly image2D uSrc;
layout(set = 0, binding = 17, rgba8) uniform writeonly image2D uDst;

layout(push_constant) uniform Push
{
  uvec4 uParams; // x = dst width, y = dst height, z = src width, w = src height
} pc;

void main()
{
  const ivec2 Dst = ivec2(gl_GlobalInvocationID.xy);
  if (Dst.x >= int(pc.uParams.x) || Dst.y >= int(pc.uParams.y))
  {
    return;
  }

  uint Maximum = 0u;
  for (int OffsetY = 0; OffsetY < 2; ++OffsetY)
  {
    for (int OffsetX = 0; OffsetX < 2; ++OffsetX)
    {
      const ivec2 Src = Dst * 2 + ivec2(OffsetX, OffsetY);
      if (Src.x < int(pc.uParams.z) && Src.y < int(pc.uParams.w))
      {
        const vec4 Texel = imageLoad(uSrc, Src);
        const uint Depth16 = uint(round(Texel.r * 255.0)) * 256u + uint(round(Texel.g * 255.0));
        Maximum = max(Maximum, Depth16);
      }
    }
  }
  imageStore(uDst, Dst, vec4(float(Maximum >> 8u) / 255.0, float(Maximum & 255u) / 255.0, 0.0, 1.0));
}
)GLSL";

/// @brief The per-instance cull kernel (`local_size_x = 64`: one lane per instance).
///
/// Contract: an instance whose `MeshRange` is the invalid sentinel or out of range is SKIPPED (never drawn
/// with a stale range). A non-positive `Bounds.w` disables the frustum test for that instance (it is kept),
/// which is the safe default for a caller that published no bound. A kept instance claims a command slot
/// with `atomicAdd` and writes the five words of a `VkDrawIndexedIndirectCommand` verbatim, so the host
/// uploads nothing per object.
inline constexpr std::string_view KCullShader = R"GLSL(#version 450

layout(local_size_x = 64) in;

// Mirrors `FGPUDrivenInstanceGpu` (112 B) and `FGPUDrivenMeshRangeGpu` (80 B), byte for byte.
struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;   // xyz = world centre, w = world radius (<= 0 disables culling)
  uvec4 Meta;    // x = mesh range index, y = UserData, zw = reserved
};

// 80 B, matching `FGPUDrivenMeshRangeGpu`: `uvec4 Range` (FirstIndex / IndexCount / VertexBase / Flags),
// the OBJECT-SPACE AABB the vertex stage decodes the quantized positions with (`Min.w` / `Extent.w` also
// carry the cluster's SelfError / ParentError), and the two local bounding spheres of the Cluster-LOD cut.
// The stride is the whole contract: a 48 B declaration here reads every range past index 0 at the wrong
// offset and writes garbage into the indirect command, which is why the test publishes instances with
// MeshA AND MeshB -- and now also a NanoMesh whose 80 B clusters sit AFTER those ranges.
struct MeshRange
{
  uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags (bit 0 = ClusterLOD)
  vec4  Min;          // xyz = object-space AABB minimum, w = SelfError
  vec4  Extent;       // xyz = object-space AABB extent, w = ParentError
  vec4  LocalBounds;  // xyz = cluster local sphere centre, w = radius
  vec4  ParentBounds; // xyz = parent group local sphere centre, w = radius
};

layout(set = 0, binding = 12) readonly buffer InstanceTable { Instance uInstances[]; };
layout(set = 0, binding = 13) readonly buffer MeshRanges { MeshRange uRanges[]; };
// The command list is written as FIVE uints per entry, which is the exact 20 B stride of
// `VkDrawIndexedIndirectCommand`; a `uvec4`-based struct could not express that stride.
layout(set = 0, binding = 14) writeonly buffer DrawCommands { uint uWords[]; };
// One counter PER BUCKET (P2.2): the cull pass compacts each render-state bucket independently, so the
// draw stage can issue one multi-draw per bucket instead of sorting the whole visible list.
#define K_BUCKETS 4
// Counters 0..3 = accepted per bucket, 4..7 = DEFERRED per bucket. A deferred instance is one the
// previous-frame pyramid rejected: it must be re-tested against THIS frame's pyramid before being
// dropped, because a camera that turned may have revealed it (the Phase-2 half of "two-phase").
layout(set = 0, binding = 15) buffer DrawCount { uint uCounts[K_BUCKETS * 2u]; };

// The VIEW block lives in a uniform buffer: planes + ViewProj is 160 B, past the 128 B push floor, and
// the occlusion test needs the projection to derive each instance s screen rectangle.
layout(set = 0, binding = 0) uniform CullView
{
  vec4 uPlanes[6]; // xyz = unit inward normal, w = d (inside when dot(n, p) + d >= 0)
  mat4 uViewProj;
  vec4 uCameraPos; // xyz = eye, w = the Cluster-LOD normalized screen-space error threshold
  vec4 uParams;    // x = count, y = per-bucket capacity, z = range count, w = occlusion armed
} uView;

// ── Cluster-LOD cut (NanoMesh cluster ranges only) ───────────────────────────────────────────
//
// IDENTICAL arithmetic to `KPhase2Shader` (a Phase-2 recovery must agree with the Phase-1 rejection it
// re-tests). `Flags` bit 0 marks a NanoMesh cluster; every other range short-circuits to `true`, so a
// traditional whole-mesh registration keeps exactly its old behaviour.
//
// Both errors are OBJECT-SPACE metres projected into the normalized screen-space metric the caller
// publishes in `uCameraPos.w`. Keeping a cluster iff `SelfProj <= T && ParentProj > T` selects ONE cut of
// the DAG for budget T: the finest representation the budget can still afford, never a cluster whose parent
// would be indistinguishable from it. A cluster's `ParentError` IS its parent level's `SelfError`, so
// adjacent levels test complementary halves of the same inequality -- at any distance the budget is crossed
// at exactly ONE level -- and a root's `ParentError` of `1e30` (`ParentProj == 1e30`) closes the coarse end,
// which is why the cut never collapses to nothing.
//
// `ProjScale = cot(fovY / 2)` comes out of the view-projection (`abs(uViewProj[1][1])`, floored at 0.1 for a
// degenerate matrix); the distance is measured to the sphere's NEAR surface, clamped to 1 mm so a camera
// INSIDE a cluster sphere cannot divide by zero; `MaxScale` is the largest basis-vector length of the
// instance matrix, so a scaled object's error scales with its pixels.
bool PassesClusterLodCut(Instance Inst, MeshRange Range)
{
  if ((Range.Range.w & 1u) == 0u)
  {
    return true; // a traditional whole-mesh range
  }

  const float Threshold = max(uView.uCameraPos.w, 1.0e-5);
  const float MaxScale  = max(max(length(Inst.Model[0].xyz), length(Inst.Model[1].xyz)),
                              length(Inst.Model[2].xyz));
  const float ProjScale = max(abs(uView.uViewProj[1][1]), 0.1);

  const vec3  SelfCenter = (Inst.Model * vec4(Range.LocalBounds.xyz, 1.0)).xyz;
  const float SelfRadius = Range.LocalBounds.w * MaxScale;
  const float SelfDist   = max(length(SelfCenter - uView.uCameraPos.xyz) - SelfRadius, 1.0e-3);
  const float SelfProj   = (Range.Min.w <= 0.0)
    ? 0.0
    : (Range.Min.w * MaxScale * ProjScale) / SelfDist;

  const vec3  ParentCenter = (Inst.Model * vec4(Range.ParentBounds.xyz, 1.0)).xyz;
  const float ParentRadius = Range.ParentBounds.w * MaxScale;
  const float ParentDist   = max(length(ParentCenter - uView.uCameraPos.xyz) - ParentRadius, 1.0e-3);
  const float ParentProj   = (Range.Extent.w >= 1.0e29)
    ? 1.0e30
    : (Range.Extent.w * MaxScale * ProjScale) / ParentDist;

  return (SelfProj <= Threshold) && (ParentProj > Threshold);
}

// The WHOLE hierarchical-Z pyramid (P3.2 / P3.2g), as a sampled image: the cull only reads it, and it must
// be the full-mip view -- `textureQueryLevels` reports ONE level for a single-level view, which would silently
// pin every instance to mip 0.
layout(set = 0, binding = 4) uniform sampler2D uHzb;

// CONSERVATIVE hierarchical-Z test (P3.2): see `KPhase2Shader` -- both kernels share the SAME arithmetic, so
// a Phase-2 recovery always agrees with the Phase-1 rejection it is re-testing.
//
// A sphere's CENTRE projected to one texel under-estimates its footprint: an object can hide behind a narrow
// occluder at its centre while its silhouette pokes out on both sides. This projects the bound's 8-corner AABB
// in CLIP space (the union of the corners CONTAINS the bound for any camera pose), samples the pyramid at the
// rectangle's four corners plus its centre, and keeps the MAXIMUM of the five occluders. Under a standard
// depth encoding that maximum is the conservative one: `NearZ > max(occluders)` means "every texel this
// bound covers is strictly in front of the deepest occluder behind it".
//
// The level is chosen from the rectangle's pixel size (P3.2g): at level ceil(log2(MaxDim / 2)) one texel spans
// half the rectangle, so the five fetches cover it entirely -- a full-screen bound reads a coarse, MAX-reduced
// level and a single far pixel under it keeps the bound, while a small bound still reads the full-res mip 0.
//
// A corner at or behind the eye plane (`w <= 0`) means the bound straddles the camera, where no screen-space
// rectangle is meaningful: report "not occluded" so it is kept.
bool OccludedByPyramid(sampler2D Pyramid, vec3 Center, float Radius, uint Near16)
{
  vec2 MinUv = vec2(2.0);
  vec2 MaxUv = vec2(-2.0);
  for (int Corner = 0; Corner < 8; ++Corner)
  {
    const float OffsetX = ((Corner & 1) != 0) ? Radius : -Radius;
    const float OffsetY = ((Corner & 2) != 0) ? Radius : -Radius;
    const float OffsetZ = ((Corner & 4) != 0) ? Radius : -Radius;
    const vec4  Clip    = uView.uViewProj * vec4(Center + vec3(OffsetX, OffsetY, OffsetZ), 1.0);
    if (Clip.w <= 1.0e-4)
    {
      return false;
    }
    const vec2 Uv = Clip.xy / Clip.w * 0.5 + 0.5;
    MinUv = min(MinUv, Uv);
    MaxUv = max(MaxUv, Uv);
  }

  const vec2 Lo = clamp(MinUv, vec2(0.0), vec2(1.0));
  const vec2 Hi = clamp(MaxUv, vec2(0.0), vec2(1.0));

  // ADAPTIVE LEVEL SELECTION: identical arithmetic to `KPhase2Shader` (a Phase-2 recovery must agree with
  // the Phase-1 rejection it re-tests). The pyramid is ONE multi-mip image, so a level-L texel covers 2^L
  // mip-0 texels and the level whose texel spans at least half the rectangle's longest side makes the four
  // corner samples + the centre cover the WHOLE rectangle. A fixed level 0 would fetch 5 isolated texels in
  // a large rectangle and miss anything hiding between them (that is the false cull `P3.2g` pins); a coarser
  // level would let one texel straddle more than the object itself.
  //
  //   MaxDim px -> level ceil(log2(MaxDim * 0.5))  (0 for a sub-2-pixel rectangle)
  //
  // Clamped to `textureQueryLevels - 1`: a single-mip pyramid reports MaxMip == 0, so the 1x1 / 8x1 unit-test
  // occluders keep exactly the fixed-level-0 behaviour the earlier assertions pinned.
  const ivec2 BaseSize = textureSize(Pyramid, 0);
  const int   MaxMip   = max(textureQueryLevels(Pyramid) - 1, 0);
  const vec2  RectPx   = (Hi - Lo) * vec2(BaseSize);
  const float MaxDim   = max(RectPx.x, RectPx.y);
  const float RawMip   = (MaxDim > 1.0) ? ceil(log2(max(MaxDim * 0.5, 1.0))) : 0.0;
  const float MipLevel = clamp(RawMip, 0.0, float(MaxMip));

  vec2 Samples[5];
  Samples[0] = Lo;
  Samples[1] = vec2(Lo.x, Hi.y);
  Samples[2] = vec2(Hi.x, Lo.y);
  Samples[3] = Hi;
  Samples[4] = (Lo + Hi) * 0.5;

  uint MaxOccluder = 0u;
  for (int Index = 0; Index < 5; ++Index)
  {
    const vec4 Texel = textureLod(Pyramid, Samples[Index], MipLevel);
    MaxOccluder = max(MaxOccluder,
      uint(round(Texel.r * 255.0)) * 256u + uint(round(Texel.g * 255.0)));
  }
  return Near16 > MaxOccluder;
}

void main()
{
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(uView.uParams.x))
  {
    return;
  }

  const Instance Inst = uInstances[Id];
  const uint RangeIndex = Inst.Meta.x;
  if (RangeIndex == 0xFFFFFFFFu || RangeIndex >= uint(uView.uParams.z))
  {
    return; // a stale MeshId: never draw it with another mesh's range
  }
  const MeshRange Range = uRanges[RangeIndex];

  const float Radius = Inst.Bounds.w;
  if (Radius > 0.0)
  {
    for (int Plane = 0; Plane < 6; ++Plane)
    {
      if (dot(uView.uPlanes[Plane].xyz, Inst.Bounds.xyz) + uView.uPlanes[Plane].w < -Radius)
      {
        return; // fully outside this plane
      }
    }
  }

  // ── Cluster-LOD cut: AFTER the frustum, BEFORE the occlusion test ────────────────────────────
  //
  // Order matters twice over: a cluster outside the current cut is not drawn AND is not queued for Phase 2
  // (the queue is "occluded, re-test me", never "not in this LOD"), and the cut is cheaper than the five
  // HZB fetches it saves. One object therefore costs one resident GPU scene whose visible cluster count
  // follows the camera instead of its triangle count.
  if (!PassesClusterLodCut(Inst, Range))
  {
    return;
  }

  // Hierarchical-Z test (P3.2). Conservative by construction: the NEAR edge of the bound is compared
  // against the MAXIMUM occluder its whole screen rectangle covers, so a box that merely touches the
  // occluder stays visible.
  if (uView.uParams.w > 0.5 && Radius > 0.0)
  {
    // Walk the bound TOWARD the eye by its radius and project THAT point: it is the nearest depth the
    // bound can produce, which is what makes the test conservative. A `radius / w` shortcut is wrong by
    // an order of magnitude (w is distance, not the depth gradient). The length guard keeps a degenerate
    // "camera at the bound centre" from reaching `normalize(vec3(0))`, whose NaN would make the compare
    // unpredictable instead of merely conservative.
    const vec3  ToEye     = uView.uCameraPos.xyz - Inst.Bounds.xyz;
    const float ToEyeDist = length(ToEye);
    const vec3  ToEyeUnit = (ToEyeDist > 1.0e-4) ? (ToEye / ToEyeDist) : vec3(0.0, 0.0, 1.0);
    const vec4  NearClip  = uView.uViewProj * vec4(Inst.Bounds.xyz + ToEyeUnit * Radius, 1.0);
    const float NearZ     = clamp(NearClip.z / max(NearClip.w, 1.0e-4), 0.0, 1.0);
    const uint  Near16    = uint(NearZ * 65535.0);
    if (OccludedByPyramid(uHzb, Inst.Bounds.xyz, Radius, Near16))
    {
      // Queue it instead of dropping it: Phase 2 re-tests this list against the pyramid built from
      // THIS frame, which is the only way a newly revealed instance survives.
      // ONE shared queue, so ONE shared counter: the bucket travels inside the packed entry. Using the
      // per-bucket counter here would let bucket 0 and bucket 1 both claim slot 0 of the same list.
      const uint Bucket     = min(Inst.Meta.z, uint(K_BUCKETS - 1));
      const uint Slot       = atomicAdd(uCounts[K_BUCKETS], 1u);
      const uint DeferredAt = 4u * uint(uView.uParams.y) * 5u; // the command windows, then this list
      if (Slot < uint(uView.uParams.y))
      {
        uWords[DeferredAt + Slot] = (Id << 2u) | Bucket;
      }
      return;
    }
  }

  // Bucket the instance into its render-state run. `uParams.y` is the PER-BUCKET capacity, so each bucket
  // owns a fixed window of the command table and the draw stage knows the stride without any CPU bookkeeping.
  const uint Bucket = min(Inst.Meta.z, uint(K_BUCKETS - 1));
  const uint Slot = atomicAdd(uCounts[Bucket], 1u);
  if (Slot >= uint(uView.uParams.y))
  {
    return; // that bucket's window is full: drop instead of overrunning it
  }

  const uint Base = (Bucket * uint(uView.uParams.y) + Slot) * 5u;
  uWords[Base + 0u] = Range.Range.y; // indexCount
  uWords[Base + 1u] = 1u;            // instanceCount
  uWords[Base + 2u] = Range.Range.x; // firstIndex
  uWords[Base + 3u] = Range.Range.z; // vertexOffset (bit pattern; always non-negative here)
  uWords[Base + 4u] = Id;            // firstInstance -> the instance record the VS reads
}
)GLSL";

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
inline constexpr std::string_view KVertexShaderHeader = R"GLSL(#version 450
)GLSL";

/// @brief The DEFAULT vertex body: instance transform + the quantized position / normal / UV decode.
///
/// This is the whole point of the pipeline: no per-object uniform, no per-object push constant, no
/// per-object bind. The same attributes + one storage buffer serve every draw the cull pass emits.
inline constexpr std::string_view KVertexShaderBody = R"GLSL(
struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

// QUANTIZED inputs (P1.3): UNORM16 xyz inside the mesh AABB, octahedral SNORM16 normal, UNORM16 UVs.
layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec2 aNormal;
layout(location = 2) in vec2 aUV;
#ifdef GD_VERTEX_TANGENT
layout(location = 3) in vec4 aTangent;
#endif
#ifdef GD_VERTEX_COLOR
layout(location = 5) in vec4 aColor;
#endif

struct MeshRange
{
  uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags (bit 0 = ClusterLOD)
  vec4  Min;          // xyz = object-space AABB minimum, w = SelfError
  vec4  Extent;       // xyz = object-space AABB extent, w = ParentError
  vec4  LocalBounds;  // xyz = cluster local sphere centre, w = radius
  vec4  ParentBounds; // xyz = parent group local sphere centre, w = radius
};

layout(set = 0, binding = 12) readonly buffer InstanceTable { Instance uInstances[]; };
layout(set = 0, binding = 13) readonly buffer MeshRanges { MeshRange uRanges[]; };

// The inverse of `EncodeOctahedralNormal` in `IGPUDriven.h` (same fold, same normalize).
vec3 DecodeOctahedral(vec2 Encoded)
{
  vec3 N = vec3(Encoded, 1.0 - abs(Encoded.x) - abs(Encoded.y));
  if (N.z < 0.0)
  {
    N.x = (1.0 - abs(Encoded.y)) * (Encoded.x >= 0.0 ? 1.0 : -1.0);
    N.y = (1.0 - abs(Encoded.x)) * (Encoded.y >= 0.0 ? 1.0 : -1.0);
  }
  return normalize(N);
}

layout(push_constant) uniform Push
{
  mat4 uViewProj;
  vec4 uLightDir;
  vec4 uCameraPos;
} pc;

layout(location = 0) out vec3 vNormal;
layout(location = 1) out vec3 vWorld;
layout(location = 2) out vec4 vTint;
layout(location = 3) out vec2 vUV;
// Flat: a material id must never be interpolated across a triangle.
layout(location = 4) flat out uint vMaterial;
#ifdef GD_VERTEX_COLOR
// The interpolated vertex colour (location 5, the canonical `Color` location). The fragment stage
// multiplies it in, so a blue vertex stream is visible in a pixel readback.
layout(location = 5) out vec4 vVertexColor;
#endif
#ifdef GD_VERTEX_TANGENT
// The world-space tangent frame axis (`location = 3` in, `location = 6` out). It is forwarded to the
// fragment stage so the stream is CONSUMED by the interface: a vertex attribute the shader never reads
// is dead code that glslang removes, and the validation layer then reports the pipeline's unused
// `location = 3` binding as a warning.
layout(location = 6) out vec4 vTangent;
#endif

void main()
{
  const Instance Inst = uInstances[gl_InstanceIndex];
  const MeshRange Range = uRanges[Inst.Meta.x];
  // Dequantize: the UNORM16 attribute arrives normalized in [0, 1], so `Min + t * Extent` reconstructs the
  // object-space position at sub-millimetre precision.
  const vec3 Local = Range.Min.xyz + aPosition * Range.Extent.xyz;
  const vec4 World = Inst.Model * vec4(Local, 1.0);
  vNormal = mat3(Inst.Model) * DecodeOctahedral(aNormal);
  vWorld  = World.xyz;
  vTint   = Inst.Tint;
  vUV       = aUV;
  vMaterial = Inst.Meta.w;
#ifdef GD_VERTEX_COLOR
  vVertexColor = aColor;
#endif
#ifdef GD_VERTEX_TANGENT
  vTangent = vec4(normalize(mat3(Inst.Model) * aTangent.xyz), aTangent.w);
#endif
  gl_Position = pc.uViewProj * World;
}
)GLSL";

/// @brief The POSITION-ONLY vertex stage (depth prepass / shadow map): ONE stream, 8 B per vertex.
///
/// It declares exactly one input (`location = 0`) and writes exactly `gl_Position`: no normal, no UV, no
/// tangent, no colour. The pipeline it feeds owns NO colour attachment and NO fragment stage at all, so a
/// depth-only pass pays for one 8 B/vertex stream and one depth write instead of five streams and a
/// fragment shader. The instance transform / range decode are the SAME arithmetic as the default body --
/// an object drawn by the prepass lands at exactly the depth the opaque pass would have written.
inline constexpr std::string_view KVertexShaderPositionOnly = R"GLSL(#version 450

struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

struct MeshRange
{
  uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags (bit 0 = ClusterLOD)
  vec4  Min;          // xyz = object-space AABB minimum, w = SelfError
  vec4  Extent;       // xyz = object-space AABB extent, w = ParentError
  vec4  LocalBounds;  // xyz = cluster local sphere centre, w = radius
  vec4  ParentBounds; // xyz = parent group local sphere centre, w = radius
};

layout(set = 0, binding = 12) readonly buffer InstanceTable { Instance uInstances[]; };
layout(set = 0, binding = 13) readonly buffer MeshRanges { MeshRange uRanges[]; };

// THE one input this pass binds (UNORM16x4 = 8 B/vertex; the fragment stage is absent).
layout(location = 0) in vec3 aPosition;

layout(push_constant) uniform Push
{
  mat4 uViewProj;
  vec4 uLightDir;
  vec4 uCameraPos;
} pc;

void main()
{
  const Instance Inst = uInstances[gl_InstanceIndex];
  const MeshRange Range = uRanges[Inst.Meta.x];
  const vec3 Local = Range.Min.xyz + aPosition * Range.Extent.xyz;
  gl_Position = pc.uViewProj * (Inst.Model * vec4(Local, 1.0));
}
)GLSL";

/// @brief The fragment stage's FIXED body: one Lambert term, the instance tint and the material table.
///
/// Kept separate from its header because the bindless variant needs `#extension` / `#define` lines that are
/// ONLY legal AFTER `#version` (glslang rejects a `#version` that is not the first token, and rejects an
/// `#extension` that follows a non-preprocessor token). `CreatePipelines` assembles
/// `header + body` per device, so both variants share this one copy of the shading model.
///
/// The material table (P2.1a/P2.1b): one 64 B record per registered material, matching
/// `FGPUDrivenMaterialGpu` byte for byte -- `AlbedoSlot` in particular is a `uint`, never a float component.
inline constexpr std::string_view KFragmentShaderBody = R"GLSL(
layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vWorld;
layout(location = 2) in vec4 vTint;
layout(location = 3) in vec2 vUV;
layout(location = 4) flat in uint vMaterial;
#ifdef GD_VERTEX_COLOR
// The vertex-colour stream (location 5) forwarded by the vertex stage. Multiplied into the lit result
// below, so a mesh whose `Color` attribute is blue produces blue pixels -- and NOTHING else in this
// shader can: the material is the white default and the instance tint is white.
layout(location = 5) in vec4 vVertexColor;
#endif
#ifdef GD_VERTEX_TANGENT
// The world-space tangent forwarded from `location = 3` (the stream the factory binds). Consumed here so
// the vertex interface is complete; the shading model is a single Lambert term today, so the frame is
// carried for the normal-mapping pass that will use it.
layout(location = 6) in vec4 vTangent;
#endif

struct Material
{
  vec4  BaseColor;
  vec4  Emissive;   // rgb = linear emission, a = intensity
  float Roughness;
  float Metalness;
  uint  AlbedoSlot; // bindless Set 1 slot, or 0xFFFFFFFFu when the material has no albedo map
  uint  Flags;
  vec4  Reserved;
};
layout(set = 0, binding = 14) readonly buffer MaterialTable { Material uMaterials[]; };

layout(push_constant) uniform Push
{
  mat4 uViewProj;
  vec4 uLightDir;
  vec4 uCameraPos;
} pc;

layout(location = 0) out vec4 oColor;

void main()
{
  const vec3 N = normalize(vNormal);
  const vec3 L = normalize(pc.uLightDir.xyz);
  const float NdotL = max(dot(N, L), 0.0);
  // A constant ambient keeps a back-facing triangle visible, so "the draw landed" is testable from any
  // camera pose instead of only from a lit one.
  // Per-instance material: the base colour comes from the table, the instance tint still multiplies on top,
  // so a per-object colour never costs another material.
  const Material Mat = uMaterials[vMaterial];
  vec3 Albedo = vec3(1.0);
#ifdef GD_BINDLESS_MATERIALS
  // EXACT unsigned compare: the "no texture" sentinel is 0xFFFFFFFFu, which a float could not carry.
  if (Mat.AlbedoSlot != 0xFFFFFFFFu)
  {
    Albedo = texture(uAlbedo[nonuniformEXT(Mat.AlbedoSlot)], vUV).rgb;
  }
#endif
#ifdef GD_VERTEX_COLOR
  // The ONE non-neutral factor this frame may carry: a vertex-colour stream bound through
  // `IVertexFactory` (`location = 5`). Multiplying by exactly 1.0 for a stream-less mesh is exact, so every
  // pre-existing assertion keeps its byte-exact colour.
  const vec3 VertexColor = clamp(vVertexColor.rgb, 0.0, 1.0);
#else
  const vec3 VertexColor = vec3(1.0);
#endif
  const vec3 Linear = Mat.BaseColor.rgb * Albedo * vTint.rgb * VertexColor
                    * (0.22 + 0.78 * NdotL)
                    + Mat.Emissive.rgb * Mat.Emissive.a;
  oColor = vec4(pow(clamp(Linear, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2)), clamp(vTint.a, 0.0, 1.0));
}
)GLSL";

/// @brief The non-bindless fragment source (Mobile 1.1 / a device without descriptor indexing).
///
/// `#version 450` is the FIRST line by construction: the header is a separate literal, so no caller can
/// prepend anything to it.
inline constexpr std::string_view KFragmentShaderHeaderPlain = R"GLSL(#version 450
)GLSL";

/// @brief The Set 1 bindless header: `#version` first, then the extension, then the runtime sampler array.
///
/// `GL_EXT_nonuniform_qualifier` is what `ShaderCompiler::UsesDescriptorIndexing` looks for, so this
/// variant is the one that gets the Vulkan 1.2 target retry (and it is only ever compiled on a device whose
/// `bBindless` capability is true).
inline constexpr std::string_view KFragmentShaderHeaderBindless = R"GLSL(#version 450
#extension GL_EXT_nonuniform_qualifier : enable
#define GD_BINDLESS_MATERIALS 1
layout(set = 1, binding = 0) uniform sampler2D uAlbedo[];
)GLSL";

} // namespace Maho::GPUDriven::Detail
