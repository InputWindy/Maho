
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uSceneDepth;
layout(set = 0, binding = 5) uniform sampler2D uSceneColor;
layout(set = 0, binding = 20, rgba16f) uniform writeonly image2D uProbeTrace;
layout(set = 0, binding = 21, rgba16f) uniform writeonly image2D uProbeGeometry;

// The linear view depth of a pixel (the reverse-Z decode, clamped to the screen).
float SurfaceProbeLinearDepthAt(ivec2 Pixel)
{
  ivec2 Limit = ivec2(max(uGather.uViewport.xy, vec2(1.0))) - ivec2(1);
  return SurfaceProbeDeviceZToLinearDepth(texelFetch(uSceneDepth, clamp(Pixel, ivec2(0), Limit), 0).r);
}

// The world position of a pixel's surface (the probe's own ray, so it cannot disagree with the CPU).
vec3 SurfaceProbeWorldAt(ivec2 Pixel, out float OutDepth)
{
  OutDepth = SurfaceProbeLinearDepthAt(Pixel);
  if (!(OutDepth > 0.0)) { return uGather.uCameraPosition.xyz; }
  return SurfaceProbePixelWorld(vec2(Pixel), OutDepth);
}

// The screen rung (returns `.a == 1`) and the sky rung (`.a == 3`), exactly `ScreenProbeTraceLadder`.
//
// The CROSSING rule is mandatory, not a refinement: a depth-only comparison makes an upward ray from a
// floor point report a hit on the floor it is standing on, because that floor's depth FALLS AWAY under
// the ray. A hit therefore only counts when the previous step was IN FRONT of the surface; a ray that
// starts INTO the surface (negative dot with the probe normal) is the one exception.
vec4 SurfaceProbeTraceRung(vec3 Origin, vec3 Normal, vec3 Direction, float ProbeDepth)
{
  float MaxDistance = max(uGather.uCameraPosition.w, 0.1);
  int   Steps       = int(max(uGather.uCameraRight.w, 1.0));
  float StrideScale = max(uGather.uCameraUp.w, 1.01);
  float Thickness   = max(uGather.uSunDirection.w, 0.01);
  vec2  Extent      = max(uGather.uViewport.xy, vec2(1.0));

  // The start offset along the normal (the CPU's `max(0.01, depth * 0.002)`): a ray that starts exactly
  // on the surface immediately re-hits its own depth.
  vec3  Start  = Origin + Normal * max(0.01, ProbeDepth * 0.002);
  float Travel = max(0.05, ProbeDepth * 0.01);
  float Stride = max(0.05, Travel);
  bool  bPreviousInFront = (dot(Direction, Normal) < 0.0);
  for (int Step = 0; Step < Steps; ++Step)
  {
    if (!(Travel < MaxDistance)) { break; }
    vec3  Sample = Start + Direction * Travel;
    vec2  Uv;
    float RayDepth;
    if (!SurfaceProbeWorldToUv(Sample, Uv, RayDepth)) { break; }
    if (Uv.x < 0.0 || Uv.y < 0.0 || Uv.x >= 1.0 || Uv.y >= 1.0) { break; }
    ivec2 Pixel = ivec2(min(Uv * Extent, Extent - vec2(1.0)));
    float Surface = SurfaceProbeLinearDepthAt(Pixel);
    float Thick   = max(0.02, Stride * Thickness);
    bool  bBehind = (Surface > 0.0) && (RayDepth > Surface + Thick);
    if (bBehind && bPreviousInFront)
    {
      return vec4(texelFetch(uSceneColor, Pixel, 0).rgb, 1.0);
    }
    bPreviousInFront = !bBehind;
    Travel += Stride;
    Stride *= StrideScale;
  }
  return vec4(SurfaceProbeSkyRadiance(Direction), 3.0);
}

void main()
{
  uvec2 Probe = gl_WorkGroupID.xy;
  uvec2 Texel = gl_LocalInvocationID.xy;
  uint  Res   = uint(max(uGather.uParams.x, 1.0));
  uint  ProbesX = uint(max(uGather.uViewport.z, 0.0));
  uint  ProbesY = uint(max(uGather.uViewport.w, 0.0));
  if (Probe.x >= ProbesX || Probe.y >= ProbesY || Texel.x >= Res || Texel.y >= Res) { return; }

  uint  Ds      = uint(max(uGather.uParams.z, 1.0));
  vec2  Extent  = max(uGather.uViewport.xy, vec2(1.0));
  // The probe's pixel is the CENTRE of its `DownsampleFactor x DownsampleFactor` tile (UE's placement).
  vec2  PixelF  = min(floor(vec2(Probe) * float(Ds) + float(Ds) * 0.5), Extent - vec2(1.0));
  ivec2 Pixel   = ivec2(PixelF);
  ivec2 Atlas   = ivec2(int(Probe.x * Res + Texel.x), int(Probe.y * Res + Texel.y));

  float Depth  = SurfaceProbeLinearDepthAt(Pixel);
  vec3  Normal = vec3(0.0, 1.0, 0.0);
  vec3  World  = uGather.uCameraPosition.xyz;
  if (Depth > 0.0)
  {
    World = SurfaceProbePixelWorld(PixelF, Depth);
    int   Step = int(max(float(Ds) * 0.25, 1.0));
    float DepthL = 0.0;
    float DepthR = 0.0;
    float DepthD = 0.0;
    float DepthU = 0.0;
    vec3  Left   = SurfaceProbeWorldAt(Pixel - ivec2(Step, 0), DepthL);
    vec3  Right  = SurfaceProbeWorldAt(Pixel + ivec2(Step, 0), DepthR);
    vec3  Down   = SurfaceProbeWorldAt(Pixel - ivec2(0, Step), DepthD);
    vec3  Up     = SurfaceProbeWorldAt(Pixel + ivec2(0, Step), DepthU);
    if (DepthL > 0.0 && DepthR > 0.0 && DepthD > 0.0 && DepthU > 0.0)
    {
      vec3 Cross = cross(Right - Left, Up - Down);
      if (dot(Cross, Cross) > 1.0e-12)
      {
        Normal = normalize(Cross);
        // Face the normal TOWARDS the camera: a depth-derived normal's sign is arbitrary, and a
        // back-facing one would make the bilateral filter reject its own probe.
        if (dot(Normal, normalize(uGather.uCameraPosition.xyz - World)) < 0.0) { Normal = -Normal; }
      }
    }
  }

  vec3 Direction = OctahedronTexelToDirection(Texel, Res);
  vec4 Result    = (Depth > 0.0) ? SurfaceProbeTraceRung(World, Normal, Direction, Depth)
                                 : vec4(SurfaceProbeSkyRadiance(Direction), 3.0);
  imageStore(uProbeTrace, Atlas, Result);

  // ONE invocation publishes the probe's geometry (the whole workgroup shares it). `writeonly` makes the
  // single-writer choice explicit instead of relying on all 64 writes landing on the same value.
  if (Texel.x == 0u && Texel.y == 0u)
  {
    imageStore(uProbeGeometry, ivec2(Probe),
      (Depth > 0.0) ? SurfaceProbeEncodeGeometry(Depth, Normal) : vec4(0.0));
  }
}
