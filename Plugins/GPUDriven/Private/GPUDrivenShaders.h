/// @file
/// @brief The GLSL `#version 450` sources `GPUDriven.dll` renders with: the per-instance cull compute
///        kernel, and the vertex / fragment pair of the one multi-draw-indirect call.
///
/// Why a string literal instead of a `.glsl` asset: the shaders are compiled through
/// `IRenderService::CompileGlslStageToSpirv` (the renderer's shaderc), so this DLL never links a shader
/// compiler and its PE import table cannot gain one. The exact C++ mirrors of the two buffer structs live
/// in `GPUDrivenInternal.h`, with `static_assert`ed byte sizes (112 B instance / 32 B range) — nothing in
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

/// @brief Phase 2 of the two-phase cull: re-test the DEFERRED queue against THIS frame's pyramid.
///
/// Phase 1 tests against the PREVIOUS frame's depth, which is wrong for anything a camera that moved just
/// revealed. Every rejected instance was queued; this kernel walks that queue with the pyramid built from
/// the current frame and appends whatever is now provably visible back into its bucket's command window.
inline constexpr std::string_view KPhase2Shader = R"GLSL(#version 450

layout(local_size_x = 64) in;

// Both structs mirror the C++ records byte for byte: `FGPUDrivenInstanceGpu` is 112 B and
// `FGPUDrivenMeshRangeGpu` is 48 B. A short declaration here does not fail to compile -- it silently reads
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
  uvec4 Range;   // x = FirstIndex, y = IndexCount, z = VertexBase, w = UserData
  vec4  Min;     // xyz = object-space AABB minimum
  vec4  Extent;  // xyz = object-space AABB extent
};

layout(set = 0, binding = 12) readonly buffer InstanceTable { Instance uInstances[]; };
layout(set = 0, binding = 13) readonly buffer MeshRanges { MeshRange uRanges[]; };
layout(set = 0, binding = 14) buffer DrawCommands { uint uWords[]; };
#define K_BUCKETS 4
layout(set = 0, binding = 15) buffer DrawCount { uint uCounts[K_BUCKETS * 2u]; };
layout(set = 0, binding = 4) uniform sampler2D uHzb;

layout(set = 0, binding = 0) uniform CullView
{
  vec4 uPlanes[6];
  mat4 uViewProj;
  vec4 uCameraPos;
} uView;

layout(push_constant) uniform Push
{
  vec4 uParams; // x = instance count, y = per-bucket capacity, z = range count, w = unused
} pc;

void main()
{
  const uint Slot = gl_GlobalInvocationID.x;
  if (Slot >= uCounts[K_BUCKETS])
  {
    return;
  }

  const uint DeferredAt = 4u * uint(pc.uParams.y) * 5u;
  const uint Packed     = uWords[DeferredAt + Slot];
  const uint Id         = Packed >> 2u;
  if (Id >= uint(pc.uParams.x))
  {
    return;
  }

  const Instance Inst = uInstances[Id];
  const float Radius  = Inst.Bounds.w;
  const uint  Range   = Inst.Meta.x;
  if (Range >= uint(pc.uParams.z))
  {
    return;
  }

  for (uint Plane = 0; Plane < 6u; ++Plane)
  {
    if (dot(uView.uPlanes[Plane].xyz, Inst.Bounds.xyz) + uView.uPlanes[Plane].w < -Radius)
    {
      return;
    }
  }

  const vec4 Clip = uView.uViewProj * vec4(Inst.Bounds.xyz, 1.0);
  if (Clip.w > 0.0)
  {
    const vec2  Uv       = clamp(Clip.xy / Clip.w * 0.5 + 0.5, vec2(0.0), vec2(1.0));
    const vec4  OccTexel = textureLod(uHzb, Uv, 0.0);
    const uint  Occluder = uint(round(OccTexel.r * 255.0)) * 256u + uint(round(OccTexel.g * 255.0));
    const vec3  ToEye    = normalize(uView.uCameraPos.xyz - Inst.Bounds.xyz);
    const vec4  NearClip = uView.uViewProj * vec4(Inst.Bounds.xyz + ToEye * Radius, 1.0);
    const float NearZ    = clamp(NearClip.z / max(NearClip.w, 1.0e-4), 0.0, 1.0);
    if (uint(NearZ * 65535.0) > Occluder)
    {
      return; // still occluded by the CURRENT frame: drop it for good
    }
  }

  const uint Bucket = min(Inst.Meta.z, uint(K_BUCKETS - 1));
  const uint Index  = atomicAdd(uCounts[Bucket], 1u);
  if (Index >= uint(pc.uParams.y))
  {
    return;
  }
  const MeshRange RangeData = uRanges[Range];
  const uint Base = (Bucket * uint(pc.uParams.y) + Index) * 5u;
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

// Mirrors `FGPUDrivenInstanceGpu` (112 B) and `FGPUDrivenMeshRangeGpu` (32 B), byte for byte.
struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;   // xyz = world centre, w = world radius (<= 0 disables culling)
  uvec4 Meta;    // x = mesh range index, y = UserData, zw = reserved
};

// 48 B, matching `FGPUDrivenMeshRangeGpu`: `uvec4 Range` (FirstIndex / IndexCount / VertexBase /
// UserData), then the OBJECT-SPACE AABB the vertex stage decodes the quantized positions with. The stride
// is the whole contract: a 32 B declaration here reads every range past index 0 at the wrong offset and
// writes garbage into the indirect command, which is why the test publishes instances with MeshA AND MeshB.
struct MeshRange
{
  uvec4 Range;   // x = FirstIndex, y = IndexCount, z = VertexBase, w = UserData
  vec4  Min;     // xyz = object-space AABB minimum
  vec4  Extent;  // xyz = object-space AABB extent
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
  vec4 uCameraPos;
} uView;

// Level 0 of the hierarchical-Z pyramid (P3.2). Sampled, not a storage image: the cull only reads it.
layout(set = 0, binding = 4) uniform sampler2D uHzb;

layout(push_constant) uniform Push
{
  vec4 uParams; // x = count, y = per-bucket capacity, z = range count, w = occlusion enabled
} pc;

void main()
{
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(pc.uParams.x))
  {
    return;
  }

  const Instance Inst = uInstances[Id];
  const uint RangeIndex = Inst.Meta.x;
  if (RangeIndex == 0xFFFFFFFFu || RangeIndex >= uint(pc.uParams.z))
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

  // Hierarchical-Z test (P3.2). Conservative by construction: the NEAR edge of the bound is compared
  // against the occluder, so a box that merely touches the occluder stays visible.
  if (pc.uParams.w > 0.5)
  {
    const vec4 Clip = uView.uViewProj * vec4(Inst.Bounds.xyz, 1.0);
    if (Clip.w > 0.0)
    {
      const vec2  Uv       = clamp(Clip.xy / Clip.w * 0.5 + 0.5, vec2(0.0), vec2(1.0));
      const vec4  OccTexel = textureLod(uHzb, Uv, 0.0);
      const uint  Occluder = uint(round(OccTexel.r * 255.0)) * 256u + uint(round(OccTexel.g * 255.0));
      // Walk the bound TOWARD the eye by its radius and project THAT point: it is the nearest depth the
      // bound can produce, which is what makes the test conservative. A `radius / w` shortcut is wrong by
      // an order of magnitude (w is distance, not the depth gradient).
      const vec3  ToEye    = normalize(uView.uCameraPos.xyz - Inst.Bounds.xyz);
      const vec4  NearClip = uView.uViewProj * vec4(Inst.Bounds.xyz + ToEye * Radius, 1.0);
      const float NearZ    = clamp(NearClip.z / max(NearClip.w, 1.0e-4), 0.0, 1.0);
      const uint  Near16   = uint(NearZ * 65535.0);
      if (Near16 > Occluder)
      {
        // Queue it instead of dropping it: Phase 2 re-tests this list against the pyramid built from
        // THIS frame, which is the only way a newly revealed instance survives.
        // ONE shared queue, so ONE shared counter: the bucket travels inside the packed entry. Using the
        // per-bucket counter here would let bucket 0 and bucket 1 both claim slot 0 of the same list.
        const uint Bucket     = min(Inst.Meta.z, uint(K_BUCKETS - 1));
        const uint Slot       = atomicAdd(uCounts[K_BUCKETS], 1u);
        const uint DeferredAt = 4u * uint(pc.uParams.y) * 5u; // the command windows, then this list
        if (Slot < uint(pc.uParams.y))
        {
          uWords[DeferredAt + Slot] = (gl_GlobalInvocationID.x << 2u) | Bucket;
        }
        return;
      }
    }
  }

  // Bucket the instance into its render-state run. `uParams.y` is the PER-BUCKET capacity, so each bucket
  // owns a fixed window of the command table and the draw stage knows the stride without any CPU bookkeeping.
  const uint Bucket = min(Inst.Meta.z, uint(K_BUCKETS - 1));
  const uint Slot = atomicAdd(uCounts[Bucket], 1u);
  if (Slot >= uint(pc.uParams.y))
  {
    return; // that bucket's window is full: drop instead of overrunning it
  }

  const uint Base = (Bucket * uint(pc.uParams.y) + Slot) * 5u;
  uWords[Base + 0u] = Range.Range.y; // indexCount
  uWords[Base + 1u] = 1u;            // instanceCount
  uWords[Base + 2u] = Range.Range.x; // firstIndex
  uWords[Base + 3u] = Range.Range.z; // vertexOffset (bit pattern; always non-negative here)
  uWords[Base + 4u] = Id;            // firstInstance -> the instance record the VS reads
}
)GLSL";

/// @brief The vertex stage of the MDI draw: `gl_InstanceIndex` selects the instance record.
///
/// This is the whole point of the pipeline: no per-object uniform, no per-object push constant, no
/// per-object bind. The same five attributes + one storage buffer serve every draw the cull pass emits.
inline constexpr std::string_view KVertexShader = R"GLSL(#version 450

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

struct MeshRange
{
  uvec4 Range;   // x = FirstIndex, y = IndexCount, z = VertexBase, w = UserData
  vec4  Min;     // xyz = object-space AABB minimum
  vec4  Extent;  // xyz = object-space AABB extent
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
  gl_Position = pc.uViewProj * World;
}
)GLSL";

/// @brief The fragment stage: one Lambert term plus the instance tint, sRGB-encoded on write.
///
/// The colour target is `R8G8B8A8_UNorm` (a `Storage`-free target with no automatic encode), so the
/// shader writes `pow(colour, 1/2.2)` itself — the same encoding convention the PCG material bakery uses.
inline constexpr std::string_view KFragmentShader = R"GLSL(#version 450

layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vWorld;
layout(location = 2) in vec4 vTint;
layout(location = 3) in vec2 vUV;
layout(location = 4) flat in uint vMaterial;

// The material table (P2.1a): one 64 B record per registered material.
struct Material
{
  vec4 BaseColor;
  vec4 Params;    // x = roughness, y = metalness
  vec4 Emissive;  // rgb = linear emission, a = intensity
  vec4 Reserved;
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
  const vec3 Linear = Mat.BaseColor.rgb * vTint.rgb * (0.22 + 0.78 * NdotL)
                    + Mat.Emissive.rgb * Mat.Emissive.a;
  oColor = vec4(pow(clamp(Linear, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2)), clamp(vTint.a, 0.0, 1.0));
}
)GLSL";

} // namespace Maho::GPUDriven::Detail
