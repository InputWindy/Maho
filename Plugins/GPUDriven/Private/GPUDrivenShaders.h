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

#include <SpatialAccel/ISpatialAccel.h>

#include <string>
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
/// depth attachment is `D32_SFloat`. This pass samples the depth buffer and writes the Reverse-Z depth value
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

  // A cluster whose finer pages are not resident yet is the FINEST representation available: its own error
  // bound must not exclude it, or that region would simply vanish (a hole). The PARENT's bound still
  // applies, so the fallback stops exactly at the level the budget asks for -- and the moment the missing
  // page streams in the flag clears and the normal cut resumes.
  if ((Range.Range.w & 4u) != 0u)
  {
    return ParentProj > Threshold;
  }

  return (SelfProj <= Threshold) && (ParentProj > Threshold);
}

// CONSERVATIVE hierarchical-Z test (P3.2), on an ADAPTIVE pyramid level (P3.2g).
//
// Projecting the sphere's CENTRE to a single texel under-estimates its footprint: an object can sit behind a
// narrow occluder at its centre while its silhouette pokes out on both sides, and a single-texel answer then
// culls something that is visibly on screen. This walks the bound's 8-corner AABB in CLIP space, keeps the
// union of the projected corners (a rectangle that CONTAINS the whole bound for any camera pose), samples the
// pyramid at its four corners plus the centre, and compares the bound's NEAR depth against the MINIMUM of the
// five occluders. The engine is Reverse-Z (near == 1, far == 0), so the MINIMUM is the FARTHEST occluder and
// `NearZ < min(occluders)` is exactly "every texel this bound covers has an occluder in front of it".
//
// The five fetches happen at the mip level whose texel is as large as half the rectangle (see the level
// selection below), which is what makes those five points cover the WHOLE rectangle instead of five isolated
// texels: a full-screen bound reads a coarse, conservatively MIN-reduced level, so a single far pixel buried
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

  uint MinOccluder = 65535u;
  for (int Index = 0; Index < 5; ++Index)
  {
    const vec4 Texel = textureLod(Pyramid, Samples[Index], MipLevel);
    MinOccluder = min(MinOccluder,
      uint(round(Texel.r * 255.0)) * 256u + uint(round(Texel.g * 255.0)));
  }
  // Reverse-Z: a smaller depth is FARTHER, so the MIN over the block is the farthest occluder and the
  // bound is hidden only when its NEAREST depth (`Near16`) is still strictly smaller than it.
  return Near16 < MinOccluder;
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

  // A page that is not resident has NO geometry in the physical pool: never draw it. Its parent cluster
  // carries the fallback (see `PassesClusterLodCut`), and the feedback kernel is what requests the page.
  if ((RangeData.Range.w & 2u) != 0u)
  {
    return;
  }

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

/// @brief The HZB downsample kernel: one level per dispatch, 2x2 MIN, clamp-to-edge on odd extents.
///
/// Mirrors `Hzb::BuildPyramid` exactly -- Reverse-Z means the parent is the MINIMUM (farthest) child, and a
/// partially covered block IGNORES its missing children (clamp-to-edge) instead of treating them as `0.0`,
/// which would saturate every odd level (all-far) and silently disable culling there. RGBA8 with the value
/// in R is deliberate: `ReadbackTexture` only accepts RGBA8, and that is what lets the regression compare
/// this kernel against the CPU reference.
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

  // `65535u` is the near end (the identity of MIN), so a block whose children are all missing would still
  // answer "near / never an occluder" instead of turning into an all-far hole.
  uint Minimum = 65535u;
  for (int OffsetY = 0; OffsetY < 2; ++OffsetY)
  {
    for (int OffsetX = 0; OffsetX < 2; ++OffsetX)
    {
      const ivec2 Src = Dst * 2 + ivec2(OffsetX, OffsetY);
      if (Src.x < int(pc.uParams.z) && Src.y < int(pc.uParams.w))
      {
        const vec4 Texel = imageLoad(uSrc, Src);
        const uint Depth16 = uint(round(Texel.r * 255.0)) * 256u + uint(round(Texel.g * 255.0));
        Minimum = min(Minimum, Depth16);
      }
    }
  }
  imageStore(uDst, Dst, vec4(float(Minimum >> 8u) / 255.0, float(Minimum & 255u) / 255.0, 0.0, 1.0));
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
  vec4 uBvh;       // x = hierarchy armed, y = mask width, z = TLAS node count, w = mask height
} uView;

// ── The TLAS hierarchy gate (1B) ────────────────────────────────────────────────────────────
//
// `GPUDriven.BvhCull` walked the resident 64 B BVH2 for this view and wrote ONE candidate bit per
// instance. A zero means "the bounding box this instance lives in is outside a frustum plane", which is a
// SUPERSET of what the sphere test below rejects (a sphere is inside its box), so reading the bit can
// only skip work -- it can never change the visible set. When `uBvh.x == 0` the bound texture is a 1x1
// all-ones fallback and the fetch is skipped entirely, which is what makes the fallback path free.
layout(set = 0, binding = 5) uniform usampler2D uBvhMask;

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

  // Residency fallback: while this cluster's finer pages are still being streamed, IT is the finest
  // representation that exists, so its own error bound must not exclude it (that would be a visible hole
  // exactly where the budget asked for more detail). The parent's bound still applies, so the fallback is
  // bounded by the same budget and disappears the frame the page arrives.
  if ((Range.Range.w & 4u) != 0u)
  {
    return ParentProj > Threshold;
  }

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
// rectangle's four corners plus its centre, and keeps the MINIMUM of the five occluders. The engine is Reverse-Z
// (near == 1, far == 0), so the conservative answer is the MINIMUM: `NearZ < min(occluders)` means "every texel
// this bound covers has an occluder strictly in front of it".
//
// The level is chosen from the rectangle's pixel size (P3.2g): at level ceil(log2(MaxDim / 2)) one texel spans
// half the rectangle, so the five fetches cover it entirely -- a full-screen bound reads a coarse, MIN-reduced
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

  uint MinOccluder = 65535u;
  for (int Index = 0; Index < 5; ++Index)
  {
    const vec4 Texel = textureLod(Pyramid, Samples[Index], MipLevel);
    MinOccluder = min(MinOccluder,
      uint(round(Texel.r * 255.0)) * 256u + uint(round(Texel.g * 255.0)));
  }
  // Reverse-Z: a smaller depth is FARTHER, so the MIN over the block is the farthest occluder and the
  // bound is hidden only when its NEAREST depth (`Near16`) is still strictly smaller than it.
  return Near16 < MinOccluder;
}

void main()
{
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(uView.uParams.x))
  {
    return;
  }

  // The hierarchy gate: the TLAS walk ALREADY decided whether this instance's bounding box touches the
  // view's frustum. A zero bit is a provable reject, so every fetch / projection / HZB tap below is
  // skipped -- which is exactly the work the hierarchy exists to save.
  if (uView.uBvh.x > 0.5)
  {
    const uint  MaskWidth = uint(uView.uBvh.y);
    const ivec2 Texel     = ivec2(int(Id % MaskWidth), int(Id / MaskWidth));
    if (texelFetch(uBvhMask, Texel, 0).r == 0u)
    {
      return;
    }
  }

  const Instance Inst = uInstances[Id];
  const uint RangeIndex = Inst.Meta.x;
  if (RangeIndex == 0xFFFFFFFFu || RangeIndex >= uint(uView.uParams.z))
  {
    return; // a stale MeshId: never draw it with another mesh's range
  }
  const MeshRange Range = uRanges[RangeIndex];

  // A page that is not resident has no geometry in the physical pool: the cull must skip it (never emit a
  // draw against a window that was evicted) and let its parent cluster cover the region.
  if ((Range.Range.w & 2u) != 0u)
  {
    return;
  }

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
  // against the MINIMUM (farthest) occluder its whole screen rectangle covers, so a box that merely
  // touches the occluder stays visible.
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
  // THE normal matrix, not `mat3(Model)`: under a NON-UNIFORM scale (a tree squashed to (1, 2, 1), a rock
  // stretched to (3, 1, 1)) the model basis shears a normal off the surface, and the lighting then reports
  // a face as sun-lit that is really facing away. `transpose(inverse(B))` is the cofactor matrix the normal
  // transform is DEFINED as, so the reconstructed normal stays perpendicular to the transformed surface for
  // ANY affine transform. The determinant guard keeps a degenerate (zero-scale) instance from producing
  // NaNs: falling back to the basis there is what the old code did, so a degenerate instance renders the
  // same rather than poisoning every pixel of its triangle with NaN.
  const mat3 Basis  = mat3(Inst.Model);
  const float Det   = determinant(Basis);
  const mat3 NormalMatrix = (abs(Det) > 1.0e-12) ? transpose(inverse(Basis)) : Basis;
  vNormal = NormalMatrix * DecodeOctahedral(aNormal);
  vWorld  = World.xyz;
  vTint   = Inst.Tint;
  vUV       = aUV;
  vMaterial = Inst.Meta.w;
#ifdef GD_VERTEX_COLOR
  vVertexColor = aColor;
#endif
#ifdef GD_VERTEX_TANGENT
  vTangent = vec4(normalize(NormalMatrix * aTangent.xyz), aTangent.w);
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

#ifdef GD_CSM_SHADOW
// ── The OPTIONAL cascade shadow atlas (a 2x2 tile grid: four 1024x1024 quadrants of one image) ───────
//
// Declared ONLY in the shadow variant, so the plain forward pipeline keeps its exact descriptor shape (no
// uniform block, no sampler beyond the bindless albedo table): a caller that never publishes an atlas pays
// neither a binding nor a descriptor, which is why every pre-existing test keeps its resource counts.
layout(set = 0, binding = 4) uniform sampler2D uShadowAtlas;

// Mirrors `FGPUDrivenShadowBlock` (336 B): 4 light matrices, 4 split distances and the scalars.
layout(set = 0, binding = 0) uniform ShadowBlock
{
  mat4 uShadowViewProj[4];
  vec4 uShadowSplits[4];   // x = the cascade's far view distance
  vec4 uShadowParams;      // x = cascade count, y = reserved, z = strength, w = ambient lift
} uShadow;

// The SAME 9-tap Poisson disc the atmosphere's `AtmosphereSampleCsmCascade` uses, so a GPU-driven object,
// the terrain and the fog sample one cascade with ONE filter: otherwise the same shadow edge lands on two
// different texels depending on which pass drew the surface, and the seam is visible.
const vec2 KGDShadowPoisson[9] = vec2[9](
  vec2( 0.0000,  0.0000), vec2(-0.9420, -0.3990), vec2( 0.9456, -0.7682),
  vec2( 0.3449,  0.2939), vec2(-0.9150,  0.4571), vec2( 0.5148, -0.1299),
  vec2(-0.1906, -0.9100), vec2(-0.5316,  0.8539), vec2( 0.7552,  0.6977));

// The cascade shadow factor at a world position: 1.0 = fully lit, 0.0 = fully shadowed.
//
// A receiver at view distance `d` picks the FIRST cascade with `d <= Splits[c].X` -- the ladder
// `AtmosphereSelectCascade` walks -- and the depth compare is the STANDARD `[0, 1]` convention the atlas was
// rasterised with (`bStandardDepthCompare` + `bDepthBias`), i.e. `Ndc.z <= Stored` means LIT.
float GDShadowFactor(vec3 World, vec3 Normal)
{
  const float Count = uShadow.uShadowParams.x;
  if (Count <= 0.5)
  {
    return 1.0;
  }
  const float ViewDistance = length(World - pc.uCameraPos.xyz);
  int Cascade = -1;
  for (int Index = 0; Index < 4; ++Index)
  {
    if (float(Index) >= Count)
    {
      break;
    }
    if (ViewDistance <= uShadow.uShadowSplits[Index].x)
    {
      Cascade = Index;
      break;
    }
  }
  if (Cascade < 0)
  {
    return 1.0; // past the last split: the caster range ended, never an invented shadow
  }

  // A normal-offset receiver: the sample point is pushed along the surface normal so the caster's own
  // depth cannot shadow the surface that produced it. The offset is a centimetre, far below a cascade
  // texel, so it removes acne without detaching a shadow from its caster.
  const vec4 Clip = uShadow.uShadowViewProj[Cascade] * vec4(World + Normal * 0.05, 1.0);
  if (Clip.w <= 1.0e-5)
  {
    return 1.0;
  }
  const vec3 Ndc = Clip.xyz / Clip.w;
  const vec2 Local = Ndc.xy * 0.5 + 0.5;
  if (Local.x < 0.0 || Local.x > 1.0 || Local.y < 0.0 || Local.y > 1.0)
  {
    return 1.0; // outside this cascade's tile: stay lit instead of sampling a neighbour's depth
  }

  const vec2  Tile  = vec2(float(Cascade & 1), float((Cascade >> 1) & 1));
  const vec2  Base  = (Tile + Local) * 0.5;
  // The atlas texel size comes from the IMAGE, so the CPU never has to publish a resolution and a caller
  // may pick any 2x2 atlas size. One atlas texel is what the 9-tap disc spans (a soft, film-grade PCF
  // width, never a hand-tuned constant that silently changes with the atlas).
  const float Texel = 1.0 / max(float(textureSize(uShadowAtlas, 0).x), 1.0);
  float Stored = 0.0;
  for (int Tap = 0; Tap < 9; ++Tap)
  {
    Stored += texture(uShadowAtlas, Base + KGDShadowPoisson[Tap] * Texel).r;
  }
  Stored /= 9.0;

  const float Lit = (Ndc.z <= Stored + 1.0e-4) ? 1.0 : 0.0;
  return mix(1.0, Lit, clamp(uShadow.uShadowParams.z, 0.0, 1.0));
}

// How much a fully shadowed texel is lifted towards the ambient (so a shadow reads as shadow, not black).
float GDShadowAmbientLift()
{
  return clamp(uShadow.uShadowParams.w, 0.0, 1.0);
}
#else
// The unshadowed variant still CALLS the same two helpers, so the shading expression has exactly one shape
// and a caller that publishes an atlas does not have to change anything else to see the sun term modulate.
float GDShadowFactor(vec3 World, vec3 Normal)
{
  return 1.0;
}

float GDShadowAmbientLift()
{
  return 0.0;
}
#endif

layout(location = 0) out vec4 oColor;

void main()
{
  vec3 N = normalize(vNormal);
#ifdef GD_LINEAR_OUTPUT
  // `CullMode::None` draws both faces, so a back-facing triangle MUST flip its normal or it reports its own
  // interior as sun-lit -- the missing half of "the back of every object is also lit by the sun". Gated on
  // the physical mode on purpose: the legacy path is graded pixel-for-pixel by the existing demos, and a
  // silent normal flip would move those pixels.
  if (!gl_FrontFacing)
  {
    N = -N;
  }
#endif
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

#ifdef GD_LINEAR_OUTPUT
  // ── PHYSICAL LINEAR HDR (the mode a tone-mapping caller asks for) ────────────────────────────
  //
  // Three things differ from the legacy path, and each one is a root cause of the grey-film frame:
  //   1. a bindless albedo is sRGB-GAMMA ENCODED (the material ABI says so), so treating it as linear
  //      multiplies in a value that was already tone-mapped once; `pow(x, 2.2)` decodes it;
  //   2. the ambient is a PHYSICAL HEMISPHERE (a 0.10 ground bounce blended into a 0.12..0.14 sky), i.e.
  //      8-10x darker than the direct sun, instead of a flat 0.22 that lights a back-facing wall to a
  //      quarter of the sun's brightness;
  //   3. NO `pow(1/2.2)` and NO `[0, 1]` clamp: the value is real HDR and the caller's tone mapper applies
  //      the transfer function exactly once.
  vec3 AlbedoLinear = Albedo;
#ifdef GD_BINDLESS_MATERIALS
  // The sRGB -> LINEAR decode. The material ABI states that an albedo texture is authored gamma-encoded,
  // so feeding it straight into a linear BRDF multiplies in an already-brightened value.
  AlbedoLinear = pow(clamp(Albedo, 0.0, 1.0), vec3(2.2));
#endif
  vec3 LinearAlbedo = Mat.BaseColor.rgb * vTint.rgb * VertexColor * AlbedoLinear;
  const float Shadow = GDShadowFactor(vWorld, N);
  const float AmbientLift = GDShadowAmbientLift();
  // A hemisphere sky: the ground below the normal contributes a warm bounce, the sky above a cool one.
  // Its luminance lives in 0.10 .. 0.14 -- never the legacy 0.22 floor, which is what made a sunless face
  // read as if the sun were shining on it.
  const vec3 GroundSky = mix(vec3(0.10, 0.09, 0.075), vec3(0.12, 0.14, 0.18), N.y * 0.5 + 0.5);
  const vec3 Direct   = LinearAlbedo * (NdotL * Shadow) * (1.0 - 0.5 * AmbientLift);
  const vec3 Ambient  = LinearAlbedo * GroundSky * (1.0 + AmbientLift);
  const vec3 Linear   = Direct + Ambient + Mat.Emissive.rgb * Mat.Emissive.a;
  oColor = vec4(max(Linear, vec3(0.0)), clamp(vTint.a, 0.0, 1.0));
#else
  // The legacy `[0, 1]`-encoded path. It honours the cascade atlas too (`Shadow == 1` when none is
  // published, so a caller that never asks for shadows is bit-identical), but keeps its exact formula,
  // gamma and clamp: every existing demo is graded on these pixels.
  const float Shadow = GDShadowFactor(vWorld, N);
  const vec3 Linear = Mat.BaseColor.rgb * Albedo * vTint.rgb * VertexColor
                    * (0.22 + 0.78 * NdotL * Shadow)
                    + Mat.Emissive.rgb * Mat.Emissive.a;
  oColor = vec4(pow(clamp(Linear, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2)), clamp(vTint.a, 0.0, 1.0));
#endif
}
)GLSL";

/// @brief The non-bindless fragment source (a `Desktop` device without descriptor indexing).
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// NANITE-TERMINAL VISIBILITY BUFFER (Pass 1: rasterize, Pass 2: full-screen resolve)
// ══════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Pass 1's VERTEX stage: the `PositionOnly` 8 B stream, the instance transform, nothing else.
///
/// This is the whole thesis of a visibility buffer: rasterization writes TWO integers and no material,
/// texture or lighting term ever runs per fragment. The vertex stage is the SAME dequantization the forward
/// pass uses (`Min + unorm16 * Extent`, then `Model`, then `ViewProj`), so Pass 2 can reconstruct the exact
/// triangle that the rasterizer saw.
///
/// It consumes ONE vertex input (`location = 0`), the `FGPUDrivenVertexFactory`'s `PositionOnly` layout, and
/// the same two SSBOs the forward vertex stage reads (instances / mesh ranges).
inline constexpr std::string_view KVisBufferVertexShader = R"GLSL(#version 450

struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

struct MeshRange
{
  uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags
  vec4  Min;          // xyz = object-space AABB minimum, w = SelfError
  vec4  Extent;       // xyz = object-space AABB extent, w = ParentError
  vec4  LocalBounds;
  vec4  ParentBounds;
};

layout(set = 0, binding = 12) readonly buffer InstanceTable { Instance uInstances[]; };
layout(set = 0, binding = 13) readonly buffer MeshRanges { MeshRange uRanges[]; };
// The REAL index pool (read through the identity draw below) and the combined 16 B vertex stream.
layout(set = 0, binding = 14) readonly buffer IndexPool { uint uIndices[]; };
layout(set = 0, binding = 15) readonly buffer VisVertexPool { uvec4 uVertices[]; };

layout(push_constant) uniform Push
{
  mat4 uViewProj;
  vec4 uLightDir;
  vec4 uCameraPos;
} pc;

// FLAT on purpose: the identity of the instance, its cluster and its TRIANGLE must reach the fragment stage
// unchanged (interpolating them would be a bug, not a precision loss).
layout(location = 0) flat out uint vInstanceId;
layout(location = 1) flat out uint vRangeId;
layout(location = 2) flat out uint vTriangleId;

vec3 DecodePosition(uvec2 Quantized, vec3 Min, vec3 Extent)
{
  const vec3 Unit = vec3(float(Quantized.x & 0xFFFFu), float(Quantized.x >> 16u),
                         float(Quantized.y & 0xFFFFu)) * (1.0 / 65535.0);
  return Min + Unit * Extent;
}

void main()
{
  const Instance Inst = uInstances[gl_InstanceIndex];
  const MeshRange Range = uRanges[Inst.Meta.x];

  // THE identity-draw trick: the draw's index buffer is `identity[i] == i`, so the rasterizer's
  // `gl_VertexIndex` is `VertexBase + FirstIndex + corner` and the corner index falls out with one
  // subtraction. `corner / 3` IS the primitive id, computed here instead of read from `gl_PrimitiveID`
  // (which Vulkan only allows with the `geometryShader` feature enabled).
  const uint Corner = uint(gl_VertexIndex) - (Range.Range.z + Range.Range.x);
  const uint Vertex = uIndices[Range.Range.x + Corner];
  const vec3 Local  = DecodePosition(uVertices[Range.Range.z + Vertex].xy, Range.Min.xyz,
                                     Range.Extent.xyz);

  vInstanceId = uint(gl_InstanceIndex);
  vRangeId    = Inst.Meta.x;
  vTriangleId = Corner / 3u;
  gl_Position = pc.uViewProj * (Inst.Model * vec4(Local, 1.0));
}
)GLSL";

/// @brief Pass 1's FRAGMENT stage: write `{InstanceId + 1, (RangeId << 16) | PrimitiveId}` and NOTHING else.
///
/// `r == 0` is the reserved "no geometry" value, which is what a full-screen resolve tests before shading, so
/// the background is preserved with a `discard` instead of a special-case colour. `g` packs the mesh range
/// (the cluster) in the high half and the triangle index in the low half, which is exactly what Pass 2 needs
/// to fetch three indices and three vertices with no depth reverse-lookup at all.
inline constexpr std::string_view KVisBufferFragmentShader = R"GLSL(#version 450

layout(location = 0) flat in uint vInstanceId;
layout(location = 1) flat in uint vRangeId;
layout(location = 2) flat in uint vTriangleId;

// R32G32_UInt: `uvec2` is the ONLY legal fragment output for a two-channel unsigned-integer attachment.
layout(location = 0) out uvec2 oVis;

void main()
{
  oVis = uvec2(vInstanceId + 1u, ((vRangeId & 0xFFFFu) << 16u) | (vTriangleId & 0xFFFFu));
}
)GLSL";

/// @brief Pass 2's VERTEX stage: a single full-screen triangle with NO vertex buffer at all.
///
/// Three vertices, no attributes, no instance table: `gl_VertexIndex` 0/1/2 maps to (-1,-1) / (3,-1) /
/// (-1,3), which covers the whole viewport with ONE triangle (no diagonal seam, no quad overdraw at the edge).
inline constexpr std::string_view KVisResolveVertexShader = R"GLSL(#version 450

void main()
{
  const vec2 Corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
  gl_Position = vec4(Corner * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

/// @brief Pass 2's FRAGMENT header: the bindless albedo table and the `usampler2D` visibility buffer.
///
/// `GL_EXT_nonuniform_qualifier` is what the descriptor-indexing path needs (and what the shader compiler
/// recognises for its Vulkan 1.2 retry). The resolve deliberately consumes its data through FOUR Set 0
/// storage buffers + one inline material block instead of buffer-device-address pointers: this device does
/// not enable `shaderInt64` (VUID-VkShaderModuleCreateInfo-pCode-08740), so a `buffer_reference` stage would
/// be rejected by the validation layer, and the four storage slots are exactly enough once the vertex
/// streams are interleaved.
inline constexpr std::string_view KVisResolveFragmentHeader = R"GLSL(#version 450
#extension GL_EXT_nonuniform_qualifier : enable
#define GD_BINDLESS_MATERIALS 1
layout(set = 1, binding = 0) uniform sampler2D uAlbedo[];

layout(set = 0, binding = 4) uniform usampler2D uVisBuffer;
)GLSL";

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
inline constexpr std::string_view KVisResolveFragmentBody = R"GLSL(
struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

struct MeshRange
{
  uvec4 Range;
  vec4  Min;
  vec4  Extent;
  vec4  LocalBounds;
  vec4  ParentBounds;
};

struct Material
{
  vec4  BaseColor;
  vec4  Emissive;
  float Roughness;
  float Metalness;
  uint  AlbedoSlot;
  uint  Flags;
  vec4  Reserved;
};

// The FOUR Set 0 storage-buffer slots, all of them read-only: instances (12), ranges (13), the index pool
// (14) and the COMBINED 16 B vertex stream (15, position + normal + UV0 interleaved).
layout(set = 0, binding = 12) readonly buffer InstanceTable { Instance uInstances[]; };
layout(set = 0, binding = 13) readonly buffer MeshRanges { MeshRange uRanges[]; };
layout(set = 0, binding = 14) readonly buffer IndexPool { uint uIndices[]; };
layout(set = 0, binding = 15) readonly buffer VisVertexPool { uvec4 uVertices[]; };

layout(set = 0, binding = 0) uniform ResolveView
{
  mat4 uViewProj;
  vec4 uLightDir;
  vec4 uCameraPos;
  vec4 uScreen;          // xy = viewport size in pixels, zw = 1 / size
  vec4 uReserved;
  vec4 uMaterialParams;  // x = live material count
  Material uMaterials[32];
} uResolve;

layout(location = 0) out vec4 oColor;

vec3 DecodePosition(uvec2 Quantized, vec3 Min, vec3 Extent)
{
  const vec3 Unit = vec3(float(Quantized.x & 0xFFFFu), float(Quantized.x >> 16u),
                         float(Quantized.y & 0xFFFFu)) * (1.0 / 65535.0);
  return Min + Unit * Extent;
}

vec3 DecodeOctahedral(uint Packed)
{
  int RawX = int(Packed & 0xFFFFu);
  int RawY = int(Packed >> 16u);
  RawX = (RawX >= 32768) ? (RawX - 65536) : RawX;
  RawY = (RawY >= 32768) ? (RawY - 65536) : RawY;
  const vec2 Encoded = vec2(float(RawX), float(RawY)) * (1.0 / 32767.0);
  vec3 N = vec3(Encoded, 1.0 - abs(Encoded.x) - abs(Encoded.y));
  if (N.z < 0.0)
  {
    N.x = (1.0 - abs(Encoded.y)) * (Encoded.x >= 0.0 ? 1.0 : -1.0);
    N.y = (1.0 - abs(Encoded.x)) * (Encoded.y >= 0.0 ? 1.0 : -1.0);
  }
  return normalize(N);
}

vec2 DecodeUV(uint Packed)
{
  return vec2(float(Packed & 0xFFFFu), float(Packed >> 16u)) * (1.0 / 65535.0);
}

// Clip -> FRAMEBUFFER pixel coordinates, i.e. the same mapping `gl_FragCoord` uses (Vulkan's Y points down).
vec2 ToScreen(vec4 Clip)
{
  const vec2 Ndc = Clip.xy / max(Clip.w, 1.0e-7);
  return vec2((Ndc.x * 0.5 + 0.5) * uResolve.uScreen.x, (0.5 - Ndc.y * 0.5) * uResolve.uScreen.y);
}

void main()
{
  const ivec2 Pixel = ivec2(gl_FragCoord.xy);
  const uvec2 Vis = texelFetch(uVisBuffer, Pixel, 0).rg;
  if (Vis.x == 0u)
  {
    discard; // sky / background: the cleared colour target is the answer
  }

  const uint InstId  = Vis.x - 1u;
  const uint RangeId = Vis.y >> 16u;
  const uint TriId   = Vis.y & 0xFFFFu;
  if (RangeId >= 4096u)
  {
    discard; // a corrupt range id is never dereferenced
  }

  const Instance  Inst  = uInstances[InstId];
  const MeshRange Range = uRanges[RangeId];
  const uint      Base  = Range.Range.x + TriId * 3u;
  const uint      VertexBase = Range.Range.z;
  const uint      Index0 = uIndices[Base + 0u];
  const uint      Index1 = uIndices[Base + 1u];
  const uint      Index2 = uIndices[Base + 2u];

  const uvec4 V0 = uVertices[VertexBase + Index0];
  const uvec4 V1 = uVertices[VertexBase + Index1];
  const uvec4 V2 = uVertices[VertexBase + Index2];

  const vec3 P0 = (Inst.Model * vec4(DecodePosition(V0.xy, Range.Min.xyz, Range.Extent.xyz), 1.0)).xyz;
  const vec3 P1 = (Inst.Model * vec4(DecodePosition(V1.xy, Range.Min.xyz, Range.Extent.xyz), 1.0)).xyz;
  const vec3 P2 = (Inst.Model * vec4(DecodePosition(V2.xy, Range.Min.xyz, Range.Extent.xyz), 1.0)).xyz;

  const mat3 NormalBasis = mat3(Inst.Model);
  // The SAME normal matrix the forward vertex stage uses (see `KVertexShaderBody`): the cofactor matrix
  // `transpose(inverse(B))`, with the degenerate-determinant fallback. Without it a non-uniformly scaled
  // instance shades with a normal that is no longer perpendicular to its own surface, and the per-triangle
  // normals below would disagree with the ones the rasteriser interpolated.
  const float NormalDet = determinant(NormalBasis);
  const mat3  NormalMatrix = (abs(NormalDet) > 1.0e-12) ? transpose(inverse(NormalBasis)) : NormalBasis;
  const vec3 N0 = normalize(NormalMatrix * DecodeOctahedral(V0.z));
  const vec3 N1 = normalize(NormalMatrix * DecodeOctahedral(V1.z));
  const vec3 N2 = normalize(NormalMatrix * DecodeOctahedral(V2.z));

  const vec2 UV0 = DecodeUV(V0.w);
  const vec2 UV1 = DecodeUV(V1.w);
  const vec2 UV2 = DecodeUV(V2.w);

  const vec4 Clip0 = uResolve.uViewProj * vec4(P0, 1.0);
  const vec4 Clip1 = uResolve.uViewProj * vec4(P1, 1.0);
  const vec4 Clip2 = uResolve.uViewProj * vec4(P2, 1.0);

  const vec2 S0 = ToScreen(Clip0);
  const vec2 S1 = ToScreen(Clip1);
  const vec2 S2 = ToScreen(Clip2);
  const vec2 P  = gl_FragCoord.xy;

  // Screen-space barycentrics of this pixel: `D` is twice the signed area, so it is the exact inverse of the
  // affine map from the triangle to the barycentric simplex.
  const float D = (S1.y - S2.y) * (S0.x - S2.x) + (S2.x - S1.x) * (S0.y - S2.y);
  if (abs(D) < 1.0e-9)
  {
    discard; // a degenerate triangle covers no pixel; never divide by it
  }
  const vec2  G0 = vec2(S1.y - S2.y, S2.x - S1.x) / D;
  const vec2  G1 = vec2(S2.y - S0.y, S0.x - S2.x) / D;
  const vec2  G2 = -G0 - G1;
  const float B0 = dot(G0, P - S2);
  const float B1 = dot(G1, P - S2);
  const float B2 = 1.0 - B0 - B1;

  // Perspective correction: `b_i / w_i` normalized by their sum is the exact 1/w-weighted interpolation.
  const float W0 = 1.0 / max(Clip0.w, 1.0e-7);
  const float W1 = 1.0 / max(Clip1.w, 1.0e-7);
  const float W2 = 1.0 / max(Clip2.w, 1.0e-7);
  const float Sum = B0 * W0 + B1 * W1 + B2 * W2;
  if (Sum <= 0.0)
  {
    discard;
  }
  const float A0 = B0 * W0 / Sum;
  const float A1 = B1 * W1 / Sum;
  const float A2 = B2 * W2 / Sum;

  const vec3 N     = normalize(N0 * A0 + N1 * A1 + N2 * A2);
  const vec2 UV    = UV0 * A0 + UV1 * A1 + UV2 * A2;

  // ANALYTICAL screen-space derivatives. For A(p) = n(p) / d(p) with n = sum(b_i a_i), d = sum(b_i w_i):
  //   dA/dp = (dn * d - n * dd) / d^2,  dn = sum(g_i a_i),  dd = sum(g_i w_i)
  // where `g_i` are the CONSTANT gradients of the screen-space barycentrics. This is exact for the
  // perspective-correct interpolation, which a `dFdx(UV)` in a full-screen pass can never be.
  const vec2  GradientN = G0 * (UV0.x * W0) + G1 * (UV1.x * W1) + G2 * (UV2.x * W2);
  const vec2  GradientD = G0 * W0 + G1 * W1 + G2 * W2;
  const float Nx        = UV0.x * W0 * B0 + UV1.x * W1 * B1 + UV2.x * W2 * B2;
  const vec2  DuvDx     = (GradientN * Sum - Nx * GradientD) / (Sum * Sum);
  const vec2  GradientNy = G0 * (UV0.y * W0) + G1 * (UV1.y * W1) + G2 * (UV2.y * W2);
  const float Ny        = UV0.y * W0 * B0 + UV1.y * W1 * B1 + UV2.y * W2 * B2;
  const vec2  DuvDy     = (GradientNy * Sum - Ny * GradientD) / (Sum * Sum);

  // The inline material table: `Inst.Meta.w` is the registered `MaterialId`, and the CPU uploads only the
  // live prefix (a scene with more materials than the block holds never reaches this pass).
  const uint MaterialIndex = min(Inst.Meta.w, uint(31));
  const Material Mat = uResolve.uMaterials[MaterialIndex];
  vec3 Albedo = vec3(1.0);
#ifdef GD_BINDLESS_MATERIALS
  // EXACT unsigned compare: the "no texture" sentinel is 0xFFFFFFFFu, which a float could not carry.
  if (Mat.AlbedoSlot != 0xFFFFFFFFu)
  {
    Albedo = textureGrad(uAlbedo[nonuniformEXT(Mat.AlbedoSlot)], UV, DuvDx, DuvDy).rgb;
  }
#endif

  const vec3 L = normalize(uResolve.uLightDir.xyz);
  const float NdotL = max(dot(N, L), 0.0);
  vec3 Linear = vec3(0.0);
  if (uResolve.uReserved.x > 0.5)
  {
    // `bLinearOutput`: the SAME physical linear HDR the forward path emits -- sRGB-decode the albedo
    // (it is authored gamma-encoded), light with the hemisphere sky ambient instead of the 0.22 wash, and
    // write the un-clamped value so the caller's tone mapper is the ONLY transfer function applied.
    vec3 AlbedoLinear = Albedo;
#ifdef GD_BINDLESS_MATERIALS
    AlbedoLinear = pow(clamp(Albedo, 0.0, 1.0), vec3(2.2));
#endif
    const vec3 LinearAlbedo = Mat.BaseColor.rgb * Inst.Tint.rgb * AlbedoLinear;
    const vec3 GroundSky = mix(vec3(0.10, 0.09, 0.075), vec3(0.12, 0.14, 0.18), N.y * 0.5 + 0.5);
    Linear = LinearAlbedo * (NdotL + GroundSky) + Mat.Emissive.rgb * Mat.Emissive.a;
    oColor = vec4(max(Linear, vec3(0.0)), clamp(Inst.Tint.a, 0.0, 1.0));
    return;
  }
  Linear = Mat.BaseColor.rgb * Albedo * Inst.Tint.rgb * (0.22 + 0.78 * NdotL)
         + Mat.Emissive.rgb * Mat.Emissive.a;
  oColor = vec4(pow(clamp(Linear, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2)),
    clamp(Inst.Tint.a, 0.0, 1.0));
}
)GLSL";

/// @brief The virtual-geometry FEEDBACK kernel: one lane per instance, one request per unresident cluster.
///
/// It is a SEPARATE pass (not a branch inside the cull) on purpose: the cull already uses all four Set 0
/// storage-buffer slots, and a feedback write is not a cull decision -- it is a residency REQUEST. One lane
/// per instance means the frustum test uses that instance's real world bound, so a page is only requested
/// when the object that owns it is actually on screen.
///
/// The buffer is `GpuToCpu | Storage` and persistently mapped, so the CPU reads it next frame with an
/// invalidate + memcpy: zero `vkDeviceWaitIdle`, zero blocking readback, zero staging transfer.
inline constexpr std::string_view KStreamingFeedbackShader = R"GLSL(#version 450

layout(local_size_x = 64) in;

struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

struct MeshRange
{
  uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags
  vec4  Min;
  vec4  Extent;
  vec4  LocalBounds;
  vec4  ParentBounds;
};

layout(set = 0, binding = 12) readonly buffer InstanceTable { Instance uInstances[]; };
layout(set = 0, binding = 13) readonly buffer MeshRanges { MeshRange uRanges[]; };
// word 0 = request count, words 1.. = packed `(AssetId << 16) | PageIndex`.
layout(set = 0, binding = 14) buffer StreamingFeedback { uint uFeedback[]; };

layout(set = 0, binding = 0) uniform FeedbackView
{
  vec4 uPlanes[6];
  mat4 uViewProj;
  vec4 uCameraPos;
  vec4 uParams; // x = instance count, y = request capacity, z = range count, w = reserved
} uView;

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
    return;
  }
  const MeshRange Range = uRanges[RangeIndex];
  if ((Range.Range.w & 2u) == 0u)
  {
    return; // this cluster is resident: nothing to request
  }

  // The frustum test, exactly like the cull: a page behind the camera is not worth a disk read.
  const float Radius = Inst.Bounds.w;
  if (Radius > 0.0)
  {
    for (int Plane = 0; Plane < 6; ++Plane)
    {
      if (dot(uView.uPlanes[Plane].xyz, Inst.Bounds.xyz) + uView.uPlanes[Plane].w < -Radius)
      {
        return;
      }
    }
  }

  // Flags bits 8..23 carry the page index and bits 24..31 the asset slot, so a request is
  // `(AssetId << 16) | PageIndex` -- the exact encoding `GetStreamingStats` / the pool resolve.
  const uint AssetId   = (Range.Range.w >> 24u) & 0xFFu;
  const uint PageIndex = (Range.Range.w >> 8u) & 0xFFFFu;
  const uint Slot      = atomicAdd(uFeedback[0], 1u);
  if (Slot >= uint(uView.uParams.y))
  {
    return;
  }
  uFeedback[1u + Slot] = (AssetId << 16u) | PageIndex;
}
)GLSL";

// ── 1B: the TLAS hierarchy prune (`GPUDriven.BvhCull`) ──────────────────────────────────────────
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
inline constexpr std::string_view KBvhCullShaderBody = R"GLSL(
layout(local_size_x = 64) in;

// The six planes are all this pass needs; the rest of the block keeps the ONE `FGPUDrivenCullView`
// upload valid for both kernels (the cull reads the same bytes).
layout(set = 0, binding = 0) uniform BvhCullView
{
  vec4 uPlanes[6];
  mat4 uViewProj;
  vec4 uCameraPos;
  vec4 uParams; // x = node count, y = mask width, z = mask height, w = instance count
  vec4 uBvh;    // x = armed, y = mask width, z = node count, w = mask height
} uView;

layout(set = 0, binding = 16, r32ui) uniform uimage2D uBvhMask;

void main()
{
  const uint NodeIndex = gl_GlobalInvocationID.x;
  // `uBvh.z` = the resident node count (the dispatch bound); `uBvh.y` = the mask texel WIDTH. `uParams`
  // carries the CULL's scalars (instance count / bucket capacity), which are NOT this pass's geometry --
  // reading them here is how the mask would be written at the wrong stride.
  if (NodeIndex >= uint(uView.uBvh.z))
  {
    return;
  }
  if (NodeIndex >= uBvhNodes.length())
  {
    return;
  }

  const SpatialBvhNode Node = uBvhNodes[NodeIndex];
  const uint MaskWidth = max(uint(uView.uBvh.y), 1u);

  for (int Side = 0; Side < 2; ++Side)
  {
    const vec3 BoxMin = (Side == 0) ? Node.LeftMin_LeftChild.xyz : Node.RightMin_Counts.xyz;
    const vec3 BoxMax = (Side == 0) ? Node.LeftMax_RightChild.xyz : Node.RightMax_MissLink.xyz;
    const uint First  = (Side == 0) ? SpatialBvhLeftChild(Node) : SpatialBvhRightChild(Node);
    const uint Count  = (Side == 0) ? SpatialBvhLeftLeafCount(Node) : SpatialBvhRightLeafCount(Node);

    // A count of 0 is an INTERNAL child: its own thread owns it (see the file header). Test only bands.
    if (Count == 0u)
    {
      continue;
    }
    const bool bInside = SpatialBvhAabbInsideFrustum(BoxMin, BoxMax, uView.uPlanes);
    for (uint Slot = 0u; Slot < Count; ++Slot)
    {
      const uint PrimSlot = First + Slot;
      if (PrimSlot >= uBvhPrims.length())
      {
        break;
      }
      const uint   Primitive = uBvhPrims[PrimSlot];
      const ivec2  Texel     = ivec2(int(Primitive % MaskWidth), int(Primitive / MaskWidth));
      imageStore(uBvhMask, Texel, uvec4(bInside ? 1u : 0u, 0u, 0u, 0u));
    }
  }
}
)GLSL";

/// @brief Assembles the traversal kernel: `#version`, then the STANDARD `SpatialAccel` GLSL snippet (which
///        declares the 64 B node at Set 0 slot 0 / binding 12 and the primitive list at slot 1 / binding
///        13), then this plugin's own `main`.
///
/// Why the snippet is CONCATENATED instead of copied: `KSpatialBvhGlsl` is the single source of truth for
/// the node layout and the two tests, so a change to the 64 B format (or to the slab / frustum arithmetic)
/// can never leave the CPU builder, this kernel and a project's own probe three different opinions.
[[nodiscard]] inline std::string BuildBvhCullShaderSource()
{
	std::string Source;
	Source.reserve(KSpatialBvhGlsl.size() + KBvhCullShaderBody.size() + 64u);
	Source.append("#version 450\n");
	Source.append(KSpatialBvhGlsl);
	Source.append(KBvhCullShaderBody);
	return Source;
}

} // namespace Maho::GPUDriven::Detail
