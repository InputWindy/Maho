#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : enable
#extension GL_EXT_shader_atomic_int64 : enable

layout(local_size_x = 64) in;

// The 128 B self-contained work item the cull wrote (`FGPUDrivenSwJob`). Reading it from ONE buffer is what
// keeps this pass inside the four Set 0 storage slots the visibility pipeline already spent.
struct SwJob
{
  mat4  Model;
  vec4  Min;
  vec4  Extent;
  uvec4 Range; // x = FirstIndex, y = IndexCount, z = VertexBase, w = InstanceId + 1 (`0` = EMPTY)
  uvec4 Extra; // x = the mesh range index
};

layout(set = 0, binding = 12) readonly buffer SwJobs { SwJob uJobs[]; };
layout(set = 0, binding = 13) readonly buffer IndexPool { uint uIndices[]; };
layout(set = 0, binding = 14) readonly buffer VisVertexPool { uvec4 uVertices[]; };
// GENERATED: `Shaders/Blocks/VisBuffer64.block` (`std430` buffer, literal `binding 15` -- this pass's
// 64-bit target, slot 3 of the Set 0 storage group). The member type is `uint64_t`, so the marker has to
// stay BELOW the two `#extension`s at the top of this file.
//@MAHO_UBO_BLOCK@

// -- The per-view block: GENERATED, not hand-written ------------------------------------------------
//
// The SW rasteriser splits clusters with the SAME `FGPUDrivenCullView` upload the flat cull filled in, so
// the declaration comes from `Shaders/Blocks/CullView.block` (`maho_generate_ubo_layout`) and
// `BuildSwRasterShaderSource` splices it at this position. `uSw` is the tuple this kernel actually divides
// by; the rest of the block is declared because a prefix of a layout is still a second layout.
//@MAHO_UBO_BLOCK@

#define KD_SW_SUBPIXEL 256.0
#define KD_SW_MAX_PIXELS 64
#define KD_SW_VIS_INSTANCE_BITS 20u
#define KD_SW_VIS_MAX_INSTANCE 4095u

struct RasterTri
{
  vec2  E01;
  vec2  E12;
  vec2  E20;
  float C0;
  float C1;
  float C2;
  float Scale;
  vec3  Plane;
  ivec4 Rect; // x = min X, y = min Y, z = max X, w = max Y (INCLUSIVE)
};

vec3 KDDecodePosition(uvec2 Quantized, vec3 Min, vec3 Extent)
{
  const vec3 Unit = vec3(float(Quantized.x & 0xFFFFu), float(Quantized.x >> 16u),
                         float(Quantized.y & 0xFFFFu)) * (1.0 / 65535.0);
  return Min + Unit * Extent;
}

// One covered pixel: pack and `atomicMax`. Out-of-range pixels are dropped HERE (never clamped onto a
// neighbour), which is the only place a scissor can be enforced in a compute rasteriser.
void KDStorePixel(int X, int Y, uint VisId32, float Depth)
{
  const int Width  = int(uView.uSw.z);
  const int Height = int(uView.uSw.w);
  if (X < 0 || Y < 0 || X >= Width || Y >= Height)
  {
    return;
  }
  const float D = clamp(Depth, 0.0, 1.0);
  const uint64_t Packed = (uint64_t(floatBitsToUint(D)) << uint64_t(32)) | uint64_t(VisId32);
  atomicMax(uVis64[uint(Y) * uint(Width) + uint(X)], Packed);
}

// `SetupTriangle` (`NaniteRasterizer.ush:28-130`): the bounding rect, the one-expression Top-Left fill rule
// and the depth plane. Two-sided on purpose -- the visibility pass rasterises with `CullMode::None`.
bool KDSetupTriangle(vec4 V0, vec4 V1, vec4 V2, out RasterTri T)
{
  T = RasterTri(vec2(0.0), vec2(0.0), vec2(0.0), 0.0, 0.0, 0.0, 1.0, vec3(0.0), ivec4(0));
  const vec2 P0 = V0.xy;
  const vec2 P1 = V1.xy;
  const vec2 P2 = V2.xy;
  T.E01 = P0 - P1;
  T.E12 = P1 - P2;
  T.E20 = P2 - P0;

  const float DetXY = T.E01.y * T.E20.x - T.E01.x * T.E20.y;
  if (DetXY >= 0.0)
  {
    // A back face is FLIPPED, not discarded: the hardware path is two-sided.
    T.E01 = T.E01 * -1.0;
    T.E12 = T.E12 * -1.0;
    T.E20 = T.E20 * -1.0;
  }

  const vec2 Lo = min(min(P0, P1), P2);
  const vec2 Hi = max(max(P0, P1), P2);
  ivec4 Rect;
  Rect.x = int(floor((Lo.x + KD_SW_SUBPIXEL * 0.5 - 1.0) / KD_SW_SUBPIXEL));
  Rect.y = int(floor((Lo.y + KD_SW_SUBPIXEL * 0.5 - 1.0) / KD_SW_SUBPIXEL));
  Rect.z = int(floor((Hi.x - KD_SW_SUBPIXEL * 0.5 - 1.0) / KD_SW_SUBPIXEL));
  Rect.w = int(floor((Hi.y - KD_SW_SUBPIXEL * 0.5 - 1.0) / KD_SW_SUBPIXEL));
  Rect.z = min(Rect.z, Rect.x + KD_SW_MAX_PIXELS - 1);
  Rect.w = min(Rect.w, Rect.y + KD_SW_MAX_PIXELS - 1);
  if (Rect.x > Rect.z || Rect.y > Rect.w)
  {
    return false;
  }

  const vec2 Base = vec2(float(Rect.x) * KD_SW_SUBPIXEL + KD_SW_SUBPIXEL * 0.5,
                         float(Rect.y) * KD_SW_SUBPIXEL + KD_SW_SUBPIXEL * 0.5);
  const vec2 Local0 = P0 - Base;
  const vec2 Local1 = P1 - Base;
  const vec2 Local2 = P2 - Base;

  T.C0 = T.E12.y * Local1.x - T.E12.x * Local1.y;
  T.C1 = T.E20.y * Local2.x - T.E20.x * Local2.y;
  T.C2 = T.E01.y * Local0.x - T.E01.x * Local0.y;

  const float CSum = T.C0 + T.C1 + T.C2;
  if (!(abs(CSum) > 1.0e-20))
  {
    return false;
  }
  const float ScaleToUnit = KD_SW_SUBPIXEL / CSum;

  T.C0 -= min(max(T.E12.y + min(max(1.0 - T.E12.x, 0.0), 1.0), 0.0), 1.0);
  T.C1 -= min(max(T.E20.y + min(max(1.0 - T.E20.x, 0.0), 1.0), 0.0), 1.0);
  T.C2 -= min(max(T.E01.y + min(max(1.0 - T.E01.x, 0.0), 1.0), 0.0), 1.0);
  T.C0 *= 1.0 / KD_SW_SUBPIXEL;
  T.C1 *= 1.0 / KD_SW_SUBPIXEL;
  T.C2 *= 1.0 / KD_SW_SUBPIXEL;

  T.Scale = ScaleToUnit;
  T.Plane = vec3(V0.z, (V1.z - V0.z) * ScaleToUnit, (V2.z - V0.z) * ScaleToUnit);
  T.Rect  = Rect;
  return true;
}

// The `Rect` scan strategy (`NaniteRasterizer.ush:132-200`): one early-out per ROW, then step.
void KDRasterRect(in RasterTri T, uint VisId32)
{
  float CY0 = T.C0;
  float CY1 = T.C1;
  float CY2 = T.C2;
  for (int Y = T.Rect.y; Y <= T.Rect.w; ++Y)
  {
    float CX0 = CY0;
    float CX1 = CY1;
    float CX2 = CY2;
    if (min(min(CX0, CX1), CX2) >= 0.0)
    {
      KDStorePixel(T.Rect.x, Y, VisId32, T.Plane.x + T.Plane.y * CX1 + T.Plane.z * CX2);
    }
    for (int X = T.Rect.x; X < T.Rect.z; ++X)
    {
      CX0 -= T.E12.y;
      CX1 -= T.E20.y;
      CX2 -= T.E01.y;
      if (min(min(CX0, CX1), CX2) >= 0.0)
      {
        KDStorePixel(X + 1, Y, VisId32, T.Plane.x + T.Plane.y * CX1 + T.Plane.z * CX2);
      }
    }
    CY0 += T.E12.x;
    CY1 += T.E20.x;
    CY2 += T.E01.x;
  }
}

void main()
{
  const uint JobIndex = gl_GlobalInvocationID.x;
  // The window is dispatched over the FULL instance capacity (the cull cleared it, so an empty slot answers
  // `Range.w == 0`); that is what lets this pass read no GPU-side counter at all.
  if (JobIndex >= uint(uView.uParams.x))
  {
    return;
  }
  const SwJob Job = uJobs[JobIndex];
  if (Job.Range.w == 0u)
  {
    return;
  }
  const uint InstanceId = Job.Range.w - 1u;
  if (InstanceId >= KD_SW_VIS_MAX_INSTANCE)
  {
    return; // the 12-bit id would alias another instance: the HW path owns this cluster's pixels
  }
  const int Width  = int(uView.uSw.z);
  const int Height = int(uView.uSw.w);
  if (Width <= 0 || Height <= 0)
  {
    return;
  }

  const uint TriCount = Job.Range.y / 3u;
  for (uint Tri = 0u; Tri < TriCount; ++Tri)
  {
    const uint Base = Job.Range.x + Tri * 3u;
    const uvec4 V0 = uVertices[Job.Range.z + uIndices[Base + 0u]];
    const uvec4 V1 = uVertices[Job.Range.z + uIndices[Base + 1u]];
    const uvec4 V2 = uVertices[Job.Range.z + uIndices[Base + 2u]];

    const vec4 C0 = uView.uViewProj * vec4((Job.Model * vec4(
      KDDecodePosition(V0.xy, Job.Min.xyz, Job.Extent.xyz), 1.0)).xyz, 1.0);
    const vec4 C1 = uView.uViewProj * vec4((Job.Model * vec4(
      KDDecodePosition(V1.xy, Job.Min.xyz, Job.Extent.xyz), 1.0)).xyz, 1.0);
    const vec4 C2 = uView.uViewProj * vec4((Job.Model * vec4(
      KDDecodePosition(V2.xy, Job.Min.xyz, Job.Extent.xyz), 1.0)).xyz, 1.0);
    // A vertex at or behind the eye plane has no screen position: the triangle is dropped (the hardware path
    // clips it, and a cluster this small is never the geometry that straddles the near plane).
    if (!(C0.w > 1.0e-6) || !(C1.w > 1.0e-6) || !(C2.w > 1.0e-6))
    {
      continue;
    }

    const vec2 HalfSize = vec2(float(Width), float(Height)) * 0.5;
    const vec2 S0 = vec2(C0.x / C0.w, -C0.y / C0.w) * HalfSize + HalfSize;
    const vec2 S1 = vec2(C1.x / C1.w, -C1.y / C1.w) * HalfSize + HalfSize;
    const vec2 S2 = vec2(C2.x / C2.w, -C2.y / C2.w) * HalfSize + HalfSize;

    RasterTri T;
    if (!KDSetupTriangle(vec4(S0 * KD_SW_SUBPIXEL, C0.z / C0.w, 1.0),
                         vec4(S1 * KD_SW_SUBPIXEL, C1.z / C1.w, 1.0),
                         vec4(S2 * KD_SW_SUBPIXEL, C2.z / C2.w, 1.0), T))
    {
      continue;
    }
    KDRasterRect(T, ((InstanceId + 1u) << KD_SW_VIS_INSTANCE_BITS) | (Tri & 0xFFFFFu));
  }
}
