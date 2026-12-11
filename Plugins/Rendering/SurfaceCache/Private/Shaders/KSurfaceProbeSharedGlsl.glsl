
// ── Maho W2B.1: the SurfaceProbeGather uniform block ──────────────────────────────────────────────
// -- The `SurfaceProbeGather` block: GENERATED, not hand-written -----------------------------------
//
// The field list, the std140 offsets and the byte size live in ONE place,
// `Shaders/Blocks/SurfaceProbeGather.block`; `maho_generate_ubo_layout`
// (cmake/MahoUboLayout.cmake) turns that into the GLSL declaration below AND the C++ constants
// `SurfaceCacheShaders.h` pins `FScreenProbeUniforms` against with `offsetof`. There is no
// hand-written copy of this block left anywhere.
//
// The marker is exactly where the hand-written declaration used to be: the position a block is
// declared at is load-bearing, so `SubstituteUboBlockMarker` (SurfaceCacheShaders.h) substitutes
// the generated text HERE rather than appending it somewhere convenient.
//
// `uGather` is a FROZEN instance name: both SPG kernels (`ScreenProbeTrace`, `ScreenProbeFilter`)
// read `uGather.uViewport` etc., and the generator reproduces every member name verbatim
// (`glslprefix u` in the `.block`).
//@MAHO_UBO_BLOCK@

// The reverse-Z device Z -> LINEAR view depth (`ScreenProbeDeviceZToLinearDepth`'s GLSL twin).
//
// `DeviceZ <= 0` is the CLEARED value, i.e. "nothing was drawn here" -- it must decode to `0`, not to the
// far plane. Decoding it to the far plane (which is what the bare formula does, since reverse-Z puts the
// far plane AT 0) turns every sky texel into a surface 120 m away, so a probe over the sky builds a
// geometry at the far plane and the ladder never reaches its sky rung.
float SurfaceProbeDeviceZToLinearDepth(float DeviceZ)
{
  if (!(DeviceZ > 0.0)) { return 0.0; }
  float Near  = max(uGather.uProjection.z, 1.0e-4);
  float Far   = max(uGather.uProjection.w, Near + 1.0);
  float Denom = Far - Near;
  float Scale = DeviceZ + Near / Denom;
  return (Scale > 1.0e-9) ? ((Far * Near) / (Denom * Scale)) : 0.0;
}

// The WORLD direction of the ray through pixel CENTRE (`ScreenProbePixelDirection`'s GLSL twin).
vec3 SurfaceProbePixelDirection(vec2 Pixel)
{
  float W    = max(uGather.uViewport.x, 1.0);
  float H    = max(uGather.uViewport.y, 1.0);
  float Tan  = max(uGather.uProjection.x, 1.0e-6);
  float Asp  = max(uGather.uProjection.y, 1.0e-6);
  float NdcX = 2.0 * (Pixel.x + 0.5) / W - 1.0;
  float NdcY = 2.0 * (Pixel.y + 0.5) / H - 1.0;
  vec3  Dir  = uGather.uCameraForward.xyz
             + uGather.uCameraRight.xyz * (NdcX * Asp * Tan)
             + uGather.uCameraUp.xyz * (-NdcY * Tan);
  return normalize(Dir);
}

// The world position of a pixel's surface at a LINEAR view depth (`ScreenProbePixelWorldPosition`):
// the ray is UNIT length, so the forward depth needs the `1 / dot(Dir, Forward)` cosine correction.
vec3 SurfaceProbePixelWorld(vec2 Pixel, float LinearDepth)
{
  vec3  Dir = SurfaceProbePixelDirection(Pixel);
  float Cos = max(dot(Dir, uGather.uCameraForward.xyz), 1.0e-6);
  return uGather.uCameraPosition.xyz + Dir * (LinearDepth / Cos);
}

// The world -> `[0,1]` screen UV + linear depth (`ScreenProbeWorldToUv`'s GLSL twin).
bool SurfaceProbeWorldToUv(vec3 World, out vec2 OutUv, out float OutDepth)
{
  vec3  Rel  = World - uGather.uCameraPosition.xyz;
  float Fwd  = dot(Rel, uGather.uCameraForward.xyz);
  OutUv    = vec2(0.0);
  OutDepth = 0.0;
  if (!(Fwd > 1.0e-6)) { return false; }
  float Tan  = max(uGather.uProjection.x, 1.0e-6);
  float Asp  = max(uGather.uProjection.y, 1.0e-6);
  float NdcX = dot(Rel, uGather.uCameraRight.xyz) / (Asp * Tan * Fwd);
  float NdcY = -dot(Rel, uGather.uCameraUp.xyz) / (Tan * Fwd);
  OutUv    = vec2(NdcX * 0.5 + 0.5, NdcY * 0.5 + 0.5);
  OutDepth = Fwd;
  return true;
}

// The L2 sky radiance in a direction + the analytic sun disk (`ScreenProbeSkyRadiance`'s GLSL twin).
vec3 SurfaceProbeSkyRadiance(vec3 Direction)
{
  float Basis[9];
  SurfaceCacheSh9Basis(Direction, Basis);
  vec3  Accum = vec3(0.0);
  if (uGather.uFlags.z > 0.5)
  {
    for (int Index = 0; Index < 9; ++Index) { Accum += uGather.uSh[Index].xyz * Basis[Index]; }
  }
  vec3  SunDir = normalize(uGather.uSunDirection.xyz);
  float Cosine = max(0.0, dot(normalize(Direction), SunDir));
  float Lobe   = pow(Cosine, max(1.0, uGather.uCameraForward.w));
  return Accum + uGather.uSunColor.rgb * Lobe;
}

// The octahedral codec, ported from UE 5.6 `OctahedralCommon.ush:18-34` (`UnitVectorToOctahedron` /
// `OctahedronToUnitVector`). It is repeated here (rather than included from a shared file) because the
// public snippet's `OctEncodeDirection` is a CPU function: a consumer's GLSL needs the pair TEXT.
// Declared FIRST because GLSL requires a declaration to precede every use.
vec2 OctahedronEncode(vec3 N)
{
  N.xy /= max(dot(vec3(1.0), abs(N)), 1.0e-6);
  if (N.z <= 0.0)
  {
    N.xy = (1.0 - abs(N.yx)) * vec2((N.x >= 0.0) ? 1.0 : -1.0, (N.y >= 0.0) ? 1.0 : -1.0);
  }
  return N.xy;
}

vec3 OctahedronDecode(vec2 Oct)
{
  vec3  N = vec3(Oct, 1.0 - dot(vec2(1.0), abs(Oct)));
  float T = max(-N.z, 0.0);
  N.xy += vec2((N.x >= 0.0) ? -T : T, (N.y >= 0.0) ? -T : T);
  return normalize(N);
}

// The direction of texel CENTRE (x, y) of a Resolution x Resolution octahedral map
// (`OctTexelToDirection`'s GLSL twin: `(x + .5) / Res * 2 - 1`).
vec3 OctahedronTexelToDirection(uvec2 Texel, uint Resolution)
{
  vec2 Uv = (vec2(Texel) + vec2(0.5)) / vec2(float(max(Resolution, 1u)));
  return OctahedronDecode(Uv * 2.0 - 1.0);
}

// One probe's surface as the atlas stores it: `r` = linear view depth, `gb` = the octahedral normal.
vec4 SurfaceProbeEncodeGeometry(float Depth, vec3 Normal)
{
  return vec4(Depth, OctahedronEncode(Normal) * 0.5 + 0.5, 0.0);
}

float SurfaceProbeDecodeDepth(vec4 Geometry) { return Geometry.r; }
vec3  SurfaceProbeDecodeNormal(vec4 Geometry)
{
  return OctahedronDecode(Geometry.gb * 2.0 - 1.0);
}
