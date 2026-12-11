
// ── Maho W2B.1: the SurfaceReflection uniform block ───────────────────────────────────────────────
// -- The `SurfaceReflection` block: GENERATED, not hand-written ------------------------------------
//
// The field list, the std140 offsets and the byte size live in ONE place,
// `Shaders/Blocks/SurfaceReflection.block`; `maho_generate_ubo_layout`
// (cmake/MahoUboLayout.cmake) turns that into the GLSL declaration below AND the C++ constants
// `SurfaceCacheShaders.h` pins `FSurfaceReflectionUniforms` against with `offsetof`. There is no
// hand-written copy of this block left anywhere.
//
// The marker is exactly where the hand-written declaration used to be: the position a block is
// declared at is load-bearing, so `SubstituteUboBlockMarker` (SurfaceCacheShaders.h) substitutes
// the generated text HERE rather than appending it somewhere convenient.
//
// `uReflect` is a FROZEN instance name: both reflection kernels (`ReflectionTrace`,
// `ReflectionTemporal`) read `uReflect.uViewport` etc., and the generator reproduces every member
// name verbatim (`glslprefix u` in the `.block`).
//
// Only the UNIFORM BLOCK moved: `uProbeRadiance` below is a sampled texture at binding 7, not a
// std140 member, so it stays hand-written at exactly this position (a declaration must precede the
// `ReflectionFallback` that reads it).
//@MAHO_UBO_BLOCK@

// The probe radiance atlas the rough-surface fallback taps. Declared HERE (not in the trace kernel) because
// `ReflectionFallback` below is shared by both kernels and GLSL requires a declaration before its use.
layout(set = 0, binding = 7) uniform sampler2D uProbeRadiance;

float ReflectionDeviceZToLinearDepth(float DeviceZ)
{
  // `DeviceZ <= 0` is the CLEARED value ("nothing was drawn here"): it must decode to 0, not to the far
  // plane, or the SSR march reports a hit against a phantom surface at the far plane.
  if (!(DeviceZ > 0.0)) { return 0.0; }
  float Near  = max(uReflect.uProjection.z, 1.0e-4);
  float Far   = max(uReflect.uProjection.w, Near + 1.0);
  float Denom = Far - Near;
  float Scale = DeviceZ + Near / Denom;
  return (Scale > 1.0e-9) ? ((Far * Near) / (Denom * Scale)) : 0.0;
}

vec3 ReflectionPixelDirection(vec2 Pixel)
{
  vec2  Extent = max(uReflect.uViewport.xy, vec2(1.0));
  float Tan    = max(uReflect.uProjection.x, 1.0e-6);
  float Asp    = max(uReflect.uProjection.y, 1.0e-6);
  float NdcX   = 2.0 * (Pixel.x + 0.5) / Extent.x - 1.0;
  float NdcY   = 2.0 * (Pixel.y + 0.5) / Extent.y - 1.0;
  vec3  Dir    = uReflect.uCameraForward.xyz
               + uReflect.uCameraRight.xyz * (NdcX * Asp * Tan)
               + uReflect.uCameraUp.xyz * (-NdcY * Tan);
  return normalize(Dir);
}

// The world position of a pixel's surface at a LINEAR view depth (`ScreenProbePixelWorldPosition`).
vec3 ReflectionPixelWorld(vec2 Pixel, float LinearDepth)
{
  vec3  Dir = ReflectionPixelDirection(Pixel);
  float Cos = max(dot(Dir, uReflect.uCameraForward.xyz), 1.0e-6);
  return uReflect.uCameraPosition.xyz + Dir * (LinearDepth / Cos);
}

bool ReflectionWorldToUv(vec3 World, out vec2 OutUv, out float OutDepth)
{
  vec3  Rel  = World - uReflect.uCameraPosition.xyz;
  float Fwd  = dot(Rel, uReflect.uCameraForward.xyz);
  OutUv      = vec2(0.0);
  OutDepth   = 0.0;
  if (!(Fwd > 1.0e-6)) { return false; }
  float Tan  = max(uReflect.uProjection.x, 1.0e-6);
  float Asp  = max(uReflect.uProjection.y, 1.0e-6);
  float NdcX = dot(Rel, uReflect.uCameraRight.xyz) / (Asp * Tan * Fwd);
  float NdcY = -dot(Rel, uReflect.uCameraUp.xyz) / (Tan * Fwd);
  OutUv      = vec2(NdcX * 0.5 + 0.5, NdcY * 0.5 + 0.5);
  OutDepth   = Fwd;
  return true;
}

// The octahedral codec (UE 5.6 `OctahedralCommon.ush:18-34`), under `Reflection*` names.
vec2 ReflectionOctahedronEncode(vec3 N)
{
  N.xy /= max(dot(vec3(1.0), abs(N)), 1.0e-6);
  if (N.z <= 0.0)
  {
    N.xy = (1.0 - abs(N.yx)) * vec2((N.x >= 0.0) ? 1.0 : -1.0, (N.y >= 0.0) ? 1.0 : -1.0);
  }
  return N.xy;
}

vec3 ReflectionOctahedronDecode(vec2 Oct)
{
  vec3  N = vec3(Oct, 1.0 - dot(vec2(1.0), abs(Oct)));
  float T = max(-N.z, 0.0);
  N.xy += vec2((N.x >= 0.0) ? -T : T, (N.y >= 0.0) ? -T : T);
  return normalize(N);
}

vec3 ReflectionSkyRadiance(vec3 Direction)
{
  float Basis[9];
  SurfaceCacheSh9Basis(Direction, Basis);
  vec3 Accum = vec3(0.0);
  for (int Index = 0; Index < 9; ++Index) { Accum += uReflect.uSh[Index].xyz * Basis[Index]; }
  return Accum;
}

vec3 ReflectionSkyIrradiance(vec3 Normal)
{
  float Basis[9];
  SurfaceCacheSh9Basis(Normal, Basis);
  float Bands[9];
  Bands[0] = 1.0;
  Bands[1] = 2.0 / 3.0; Bands[2] = 2.0 / 3.0; Bands[3] = 2.0 / 3.0;
  Bands[4] = 0.25; Bands[5] = 0.25; Bands[6] = 0.25; Bands[7] = 0.25; Bands[8] = 0.25;
  vec3 Accum = vec3(0.0);
  for (int Index = 0; Index < 9; ++Index)
  {
    Accum += uReflect.uSh[Index].xyz * (Bands[Index] * Basis[Index]);
  }
  return Accum;
}

// `GetSpecularLobeHalfAngle` (UE 5.6 `LumenReflectionDenoiserCommon.ush:44-50`).
float ReflectionLobeHalfAngle(float Roughness)
{
  const float E = 0.75;
  float R = max(Roughness, 0.0);
  return atan((R * R * E) / (1.0 - E));
}

// `ComputeReflectionTraceWeight`: 1 inside the trace band, 0 past the fade, linear between.
float ReflectionTraceWeight(float Roughness)
{
  float Trace = uReflect.uSunColor.w;
  float Fade  = max(uReflect.uParams.x, 1.0e-4);
  if (!(Roughness > Trace)) { return 1.0; }
  if (!(Roughness < Trace + Fade)) { return 0.0; }
  return 1.0 - (Roughness - Trace) / Fade;
}

// `SampleGgxReflectionDirection`: the GGX half-vector perturbation, clamped by `GgxSamplingBias`.
//
// The parameter is the INCOMING ray direction (camera -> surface); GGX is defined on the OUTGOING view
// vector, so the body negates it. `reflect(-V, N) == -V + 2 (V . N) N` -- using `V - 2(V.N)N` instead
// reflects the lobe BELOW the surface and every rough reflection comes out black.
vec3 ReflectionGgxDirection(vec3 Normal, vec3 IncomingDirection, float Roughness, float Bias, vec2 Xi)
{
  vec3  N      = normalize(Normal);
  vec3  V      = -normalize(IncomingDirection);
  vec3  Mirror = normalize(-V + N * (2.0 * dot(V, N)));
  if (dot(Mirror, Mirror) < 1.0e-8) { return N; }
  float Alpha  = max(1.0e-3, max(Roughness, Bias) * max(Roughness, Bias));
  float U1     = clamp(Xi.x, 1.0e-4, 0.9999);
  float U2     = clamp(Xi.y, 0.0, 0.9999);
  float Phi    = 6.28318530718 * U1;
  float CosT   = sqrt((1.0 - U2) / (1.0 + (Alpha * Alpha - 1.0) * U2));
  float SinT   = sqrt(max(0.0, 1.0 - CosT * CosT));
  vec3  Helper = (abs(N.z) < 0.9) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
  vec3  Tang   = normalize(cross(Helper, N));
  vec3  Bitan  = cross(N, Tang);
  vec3  Half   = normalize(Tang * (SinT * cos(Phi)) + Bitan * (SinT * sin(Phi)) + N * CosT);
  vec3  Result = normalize(Half * (2.0 * dot(V, Half)) - V);
  return (dot(Result, Result) > 1.0e-8) ? Result : Mirror;
}

// `ReflectionHammersleySample`: the deterministic `[0, 1)^2` pair of a pixel (`MonteCarlo.ush:65-71`).
vec2 ReflectionHammersley(uint Index, uint Count)
{
  float E1 = float(Index) / float(max(Count, 1u));
  uint  Reversed = 0u;
  uint  Value    = Index;
  for (uint Bit = 0u; Bit < 16u; ++Bit) { Reversed = (Reversed << 1u) | (Value & 1u); Value >>= 1u; }
  return vec2(E1, float(Reversed) / 65536.0);
}

// `SampleReflectionFallback`: the probe radiance atlas tap + the sky radiance / irradiance blend.
//
// The probe tap is a 2x2 BILERP of the neighbouring probe cells (`CalculateUpsampleInterpolationWeights`):
// a nearest tap is blocky on the 16-pixel probe boundary, and that blockiness is high-frequency noise the
// temporal denoiser cannot remove -- i.e. exactly the "a rough surface reflects smoothly" claim failing.
vec3 ReflectionFallback(uvec2 Pixel, vec3 Normal, vec3 ReflectDirection, float Roughness)
{
  vec3  Accum     = vec3(0.0);
  float WeightSum = 0.0;
  if (uReflect.uFlags.z > 0.5)
  {
    uint  Ds      = uint(max(uReflect.uProbeGrid.z, 1.0));
    uint  Res     = uint(max(uReflect.uProbeGrid.w, 1.0));
    uvec2 Probes  = uvec2(max(uReflect.uProbeGrid.xy, vec2(0.0)));
    if (Probes.x > 0u && Probes.y > 0u)
    {
      vec2  Oct    = ReflectionOctahedronEncode(ReflectDirection) * 0.5 + 0.5;
      ivec2 Center = ivec2(min(uvec2(Oct * float(Res)), uvec2(Res - 1u)));
      // The lobe's width decides the box (`round(4 * roughness)`, clamped to 4): a mirror pixel taps one
      // texel, a fully rough one averages its whole neighbourhood, which is what removes the octahedral
      // texel noise a point tap would otherwise inject into the fallback.
      int   Last   = int(Res) - 1;
      int   Radius = int(clamp(4.0 * Roughness + 0.5, 0.0, 4.0));
      // The fractional probe coordinate of this pixel, then the 2x2 probe bilerp.
      vec2  Coord  = (vec2(Pixel) + 0.5) / float(Ds) - 0.5;
      vec2  Base   = floor(Coord);
      vec2  Frac   = Coord - Base;
      for (int OffsetY = 0; OffsetY < 2; ++OffsetY)
      {
        for (int OffsetX = 0; OffsetX < 2; ++OffsetX)
        {
          int ProbeX = int(Base.x) + OffsetX;
          int ProbeY = int(Base.y) + OffsetY;
          if (ProbeX < 0 || ProbeY < 0 || ProbeX >= int(Probes.x) || ProbeY >= int(Probes.y))
          {
            continue;
          }
          float Weight = ((OffsetX != 0) ? Frac.x : (1.0 - Frac.x))
                       * ((OffsetY != 0) ? Frac.y : (1.0 - Frac.y));
          if (!(Weight > 0.0)) { continue; }
          vec3 Tap = vec3(0.0);
          float Taps = 0.0;
          for (int BlurY = -Radius; BlurY <= Radius; ++BlurY)
          {
            for (int BlurX = -Radius; BlurX <= Radius; ++BlurX)
            {
              ivec2 Texel = clamp(Center + ivec2(BlurX, BlurY), ivec2(0), ivec2(Last));
              Tap += texelFetch(uProbeRadiance,
                ivec2(int(uint(ProbeX) * Res + uint(Texel.x)), int(uint(ProbeY) * Res + uint(Texel.y))),
                0).rgb;
              Taps += 1.0;
            }
          }
          Accum += (Tap / max(Taps, 1.0)) * Weight;
          WeightSum += Weight;
        }
      }
    }
  }
  Accum     += ReflectionSkyRadiance(ReflectDirection) * 0.5;
  Accum     += ReflectionSkyIrradiance(Normal) * 0.5;
  WeightSum += 1.0;
  return Accum / max(WeightSum, 1.0e-6);
}
