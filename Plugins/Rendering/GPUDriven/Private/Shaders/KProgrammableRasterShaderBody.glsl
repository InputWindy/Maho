
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : enable
#extension GL_EXT_shader_atomic_int64 : enable

layout(local_size_x = 64) in;

// 160 B: the `FGPUDrivenProgrammableRasterJob` mirror (`mat4` + six `vec4`).
struct RasterJob
{
  mat4 Model;
  vec4 Min;           // xyz = the quantization origin
  vec4 Extent;        // xyz = the quantization extent
  vec4 Wind;          // x = amplitude, y = frequency, z = speed, w = phase
  vec4 WindDirection; // xyz = the wind direction, w = the bounds-padding scale
  vec4 Range;         // x = FirstIndex, y = IndexCount, z = VertexBase, w = InstanceId + 1
  vec4 Flags;         // x = the raster flag bits, y = the alpha threshold, z = time, w = the triangle base
};

layout(set = 0, binding = 12) readonly buffer RasterJobs { RasterJob uJobs[]; };
layout(set = 0, binding = 13) readonly buffer IndexPool { uint uIndices[]; };
layout(set = 0, binding = 14) readonly buffer VertexPool { uvec4 uVertices[]; };
// GENERATED: `Shaders/Blocks/VisBuffer64.block` (`std430` buffer, literal `binding 15` -- this pass's
// 64-bit target, slot 3 of the Set 0 storage group). The member type is `uint64_t`, so the marker has to
// stay BELOW the two `#extension`s above: an `#extension` after the declaration is too late.
//@MAHO_UBO_BLOCK@
// GENERATED: `Shaders/Blocks/RasterCounters.block` (`std430` buffer, literal `binding 16` -- this pass's
// FIFTH storage slot, one more than the cull family's four).
//@MAHO_UBO_BLOCK@

#ifdef GD_ALPHA_MASK
// Sampled slot 0 maps to `set 0, binding 4` (the `KMaxSampledTextureBindings` group).
layout(set = 0, binding = 4) uniform sampler2D uAlphaMask;
#endif

// GENERATED: `Shaders/Blocks/RasterPush.block` (80 B = `mat4` + `uvec4`). The CPU record spells the
// vector as four scalars (`JobCount` / `Width` / `Height` / `Reserved`); `GPUDrivenInternal.h` pins
// each of them against the generated lanes.
//@MAHO_UBO_BLOCK@

// `EGPUDrivenRasterFlagsType` bits (the material / instance ABI).
#define KD_RASTER_FLAG_MASKED 1u
#define KD_RASTER_FLAG_WPO    2u

// Counter slots (`FGPUDrivenProgrammableRasterStats` order, see the public header).
#define KD_COUNTER_CLUSTERS      0u
#define KD_COUNTER_TRIANGLES     1u
#define KD_COUNTER_WPO_CLUSTERS  2u
#define KD_COUNTER_WPO_VERTICES  3u
#define KD_COUNTER_CULLED        4u
#define KD_COUNTER_FRAGMENTS     5u
#define KD_COUNTER_MASKED_PIXELS 6u
#define KD_COUNTER_MASKED_CLUSTERS 7u

#define KD_SUBPIXEL 256.0
#define KD_MAX_PIXELS 64
#define KD_VIS_INSTANCE_BITS 20u
#define KD_VIS_MAX_INSTANCE 4095u

vec3 KDDecodeProgPosition(uvec4 V, vec3 Min, vec3 Extent)
{
  const vec3 Unit = vec3(float(V.x & 0xFFFFu), float(V.x >> 16u), float(V.y & 0xFFFFu))
    * (1.0 / 65535.0);
  return Min + Unit * Extent;
}

// The wind model, expression for expression the one `EvaluateWpoDisplacement` evaluates on the CPU.
vec3 KDWindDisplacement(vec4 Wind, vec4 WindDirection, vec3 LocalPosition, float TimeSeconds)
{
  const float Amplitude = Wind.x;
  if (!(Amplitude != 0.0))
  {
    return vec3(0.0);
  }
  vec3 Direction = WindDirection.xyz;
  const float DirectionLength = length(Direction);
  Direction = (DirectionLength > 1.0e-8) ? (Direction / DirectionLength) : vec3(1.0, 0.0, 0.0);

  const float Phase = dot(LocalPosition, Direction) * Wind.y + Wind.w + TimeSeconds * Wind.z;
  const float Primary = Amplitude * sin(Phase);
  const float Secondary = Amplitude * 0.5 * sin(Phase * 2.0);
  return Direction * Primary + vec3(0.0, Secondary, 0.0);
}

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
  ivec4 Rect;  // x = min X, y = min Y, z = max X, w = max Y (INCLUSIVE)
};

void KDStorePixel(int X, int Y, uint VisId32, float Depth)
{
  // `uParams` is `(job count, width, height, reserved)`: the extent is `y` / `z`, NOT `z` / `w`
  // (`w` is reserved and therefore always 0 -- reading it as the height would silently reject every
  // pixel, which is exactly what a "the kernel ran but wrote nothing" report looks like).
  const int Width  = int(uPush.uParams.y);
  const int Height = int(uPush.uParams.z);
  if (X < 0 || Y < 0 || X >= Width || Y >= Height)
  {
    return;
  }
  const float D = clamp(Depth, 0.0, 1.0);
  const uint64_t Packed = (uint64_t(floatBitsToUint(D)) << uint64_t(32)) | uint64_t(VisId32);
  atomicMax(uVis64[uint(Y) * uint(Width) + uint(X)], Packed);
  atomicAdd(uCounters[KD_COUNTER_FRAGMENTS], 1u);
}

// `SetupTriangle` (`NaniteRasterizer.ush:28-130`) on the WPO-displaced corners: the bounding rect, the
// one-expression Top-Left fill rule and the depth plane. Two-sided, exactly like the SW rasteriser.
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
    T.E01 = T.E01 * -1.0;
    T.E12 = T.E12 * -1.0;
    T.E20 = T.E20 * -1.0;
  }

  const vec2 Lo = min(min(P0, P1), P2);
  const vec2 Hi = max(max(P0, P1), P2);
  ivec4 Rect;
  Rect.x = int(floor((Lo.x + KD_SUBPIXEL * 0.5 - 1.0) / KD_SUBPIXEL));
  Rect.y = int(floor((Lo.y + KD_SUBPIXEL * 0.5 - 1.0) / KD_SUBPIXEL));
  Rect.z = int(floor((Hi.x - KD_SUBPIXEL * 0.5 - 1.0) / KD_SUBPIXEL));
  Rect.w = int(floor((Hi.y - KD_SUBPIXEL * 0.5 - 1.0) / KD_SUBPIXEL));
  Rect.z = min(Rect.z, Rect.x + KD_MAX_PIXELS - 1);
  Rect.w = min(Rect.w, Rect.y + KD_MAX_PIXELS - 1);
  if (Rect.x > Rect.z || Rect.y > Rect.w)
  {
    return false;
  }

  const vec2 Base = vec2(float(Rect.x) * KD_SUBPIXEL + KD_SUBPIXEL * 0.5,
                         float(Rect.y) * KD_SUBPIXEL + KD_SUBPIXEL * 0.5);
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
  const float ScaleToUnit = KD_SUBPIXEL / CSum;

  T.C0 -= min(max(T.E12.y + min(max(1.0 - T.E12.x, 0.0), 1.0), 0.0), 1.0);
  T.C1 -= min(max(T.E20.y + min(max(1.0 - T.E20.x, 0.0), 1.0), 0.0), 1.0);
  T.C2 -= min(max(T.E01.y + min(max(1.0 - T.E01.x, 0.0), 1.0), 0.0), 1.0);
  T.C0 *= 1.0 / KD_SUBPIXEL;
  T.C1 *= 1.0 / KD_SUBPIXEL;
  T.C2 *= 1.0 / KD_SUBPIXEL;

  T.Scale = ScaleToUnit;
  T.Plane = vec3(V0.z, (V1.z - V0.z) * ScaleToUnit, (V2.z - V0.z) * ScaleToUnit);
  T.Rect  = Rect;
  return true;
}

// The masked test: `alpha < threshold` discards, `texelFetch` with the SAME nearest-clamped index the CPU
// twin computes (`SampleProgrammableAlphaMask`).
bool KDMaskedDiscard(vec2 UV, float Threshold)
{
#ifdef GD_ALPHA_MASK
  const ivec2 Size = textureSize(uAlphaMask, 0);
  if (Size.x <= 0 || Size.y <= 0)
  {
    return false;
  }
  const vec2 Clamped = clamp(UV, vec2(0.0), vec2(1.0));
  uint X = uint(Clamped.x * float(Size.x));
  uint Y = uint(Clamped.y * float(Size.y));
  X = min(X, uint(Size.x - 1));
  Y = min(Y, uint(Size.y - 1));
  const float Alpha = texelFetch(uAlphaMask, ivec2(int(X), int(Y)), 0).r;
  if (Alpha < clamp(Threshold, 0.0, 1.0))
  {
    atomicAdd(uCounters[KD_COUNTER_MASKED_PIXELS], 1u);
    return true;
  }
#else
  // No mask bound: nothing can be clipped, so the parameters are simply unused (GLSL has no unused-parameter
  // warning, and inventing a `(void)` cast is not legal GLSL).
#endif
  return false;
}

void KDRasterRect(in RasterTri T, uint VisId32, vec2 Uv0, vec2 Uv1, vec2 Uv2, bool bMasked,
                  float Threshold)
{
  float CY0 = T.C0;
  float CY1 = T.C1;
  float CY2 = T.C2;
  ivec4 Rect = T.Rect;
  for (int Y = Rect.y; Y <= Rect.w; ++Y)
  {
    float CX0 = CY0;
    float CX1 = CY1;
    float CX2 = CY2;
    for (int X = Rect.x; X <= Rect.z; ++X)
    {
      if (X > Rect.x)
      {
        CX0 -= T.E12.y;
        CX1 -= T.E20.y;
        CX2 -= T.E01.y;
      }
      if (min(min(CX0, CX1), CX2) < 0.0)
      {
        continue;
      }
      if (bMasked)
      {
        // The SAME barycentric expression `ComputeRasterBarycentrics` evaluates on the CPU.
        const vec3 Bary = vec3(CX0, CX1, CX2) * T.Scale;
        const vec2 UV = Uv0 * Bary.x + Uv1 * Bary.y + Uv2 * Bary.z;
        if (KDMaskedDiscard(UV, Threshold))
        {
          continue;
        }
      }
      KDStorePixel(X, Y, VisId32, T.Plane.x + T.Plane.y * CX1 + T.Plane.z * CX2);
    }
    CY0 += T.E12.x;
    CY1 += T.E20.x;
    CY2 += T.E01.x;
  }
}

void main()
{
  const uint JobIndex = gl_GlobalInvocationID.x;
  if (JobIndex >= uPush.uParams.x)
  {
    return;
  }
  const RasterJob Job = uJobs[JobIndex];
  atomicAdd(uCounters[KD_COUNTER_CLUSTERS], 1u);

  const uint Encoded = uint(Job.Range.w);
  if (Encoded == 0u)
  {
    return;
  }
  const uint InstanceId = Encoded - 1u;
  if (InstanceId >= KD_VIS_MAX_INSTANCE)
  {
    return;
  }

  const uint Flags = uint(Job.Flags.x);
  const bool bWpo    = (Flags & KD_RASTER_FLAG_WPO) != 0u;
  const bool bMasked = (Flags & KD_RASTER_FLAG_MASKED) != 0u;
  if (bWpo)
  {
    atomicAdd(uCounters[KD_COUNTER_WPO_CLUSTERS], 1u);
  }
  if (bMasked)
  {
    atomicAdd(uCounters[KD_COUNTER_MASKED_CLUSTERS], 1u);
  }

  const float TimeSeconds  = Job.Flags.z;
  const float Threshold    = Job.Flags.y;
  const uint  TriIdBase    = uint(Job.Flags.w);
  const uint  FirstIndex   = uint(Job.Range.x);
  const uint  IndexCount   = uint(Job.Range.y);
  const uint  VertexBase   = uint(Job.Range.z);
  const vec3  UnitMin      = Job.Min.xyz;
  const vec3  UnitExtent   = Job.Extent.xyz;
  const int   Width        = int(uPush.uParams.y);
  const int   Height       = int(uPush.uParams.z);
  if (Width <= 0 || Height <= 0)
  {
    return;
  }
  const vec2 HalfSize = vec2(float(Width), float(Height)) * 0.5;

  const uint TriCount = IndexCount / 3u;
  for (uint Tri = 0u; Tri < TriCount; ++Tri)
  {
    const uint Base = FirstIndex + Tri * 3u;
    const uvec4 V0 = uVertices[VertexBase + uIndices[Base + 0u]];
    const uvec4 V1 = uVertices[VertexBase + uIndices[Base + 1u]];
    const uvec4 V2 = uVertices[VertexBase + uIndices[Base + 2u]];
    atomicAdd(uCounters[KD_COUNTER_TRIANGLES], 1u);

    vec3 Local0 = KDDecodeProgPosition(V0, UnitMin, UnitExtent);
    vec3 Local1 = KDDecodeProgPosition(V1, UnitMin, UnitExtent);
    vec3 Local2 = KDDecodeProgPosition(V2, UnitMin, UnitExtent);
    const vec2 Uv0 = unpackHalf2x16(V0.z);
    const vec2 Uv1 = unpackHalf2x16(V1.z);
    const vec2 Uv2 = unpackHalf2x16(V2.z);
    if (bWpo)
    {
      Local0 += KDWindDisplacement(Job.Wind, Job.WindDirection, Local0, TimeSeconds);
      Local1 += KDWindDisplacement(Job.Wind, Job.WindDirection, Local1, TimeSeconds);
      Local2 += KDWindDisplacement(Job.Wind, Job.WindDirection, Local2, TimeSeconds);
      atomicAdd(uCounters[KD_COUNTER_WPO_VERTICES], 3u);
    }

    const vec4 C0 = uPush.uViewProj * (Job.Model * vec4(Local0, 1.0));
    const vec4 C1 = uPush.uViewProj * (Job.Model * vec4(Local1, 1.0));
    const vec4 C2 = uPush.uViewProj * (Job.Model * vec4(Local2, 1.0));
    if (!(C0.w > 1.0e-6) || !(C1.w > 1.0e-6) || !(C2.w > 1.0e-6))
    {
      atomicAdd(uCounters[KD_COUNTER_CULLED], 1u);
      continue;
    }

    const vec2 S0 = vec2(C0.x / C0.w, -C0.y / C0.w) * HalfSize + HalfSize;
    const vec2 S1 = vec2(C1.x / C1.w, -C1.y / C1.w) * HalfSize + HalfSize;
    const vec2 S2 = vec2(C2.x / C2.w, -C2.y / C2.w) * HalfSize + HalfSize;

    RasterTri T;
    if (!KDSetupTriangle(vec4(S0 * KD_SUBPIXEL, C0.z / C0.w, 1.0),
                         vec4(S1 * KD_SUBPIXEL, C1.z / C1.w, 1.0),
                         vec4(S2 * KD_SUBPIXEL, C2.z / C2.w, 1.0), T))
    {
      continue;
    }
    const uint VisId = ((InstanceId + 1u) << KD_VIS_INSTANCE_BITS) | ((TriIdBase + Tri) & 0xFFFFFu);
    KDRasterRect(T, VisId, Uv0, Uv1, Uv2, bMasked, Threshold);
  }
}
