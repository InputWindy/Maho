
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 oHistory;

// The view ray of one pixel. `InvViewProj` at the NEAR plane (1.0 under Reverse-Z) is the most accurate
// direction the projection offers, and it needs no near / far constants.
vec3 CloudViewRay(vec2 Uv)
{
  vec4 NearClip = uCloud.uInvViewProj * vec4(Uv * 2.0 - 1.0, 1.0, 1.0);
  if (abs(NearClip.w) < 1.0e-9)
  {
    return vec3(0.0, 0.0, -1.0);
  }
  return normalize(NearClip.xyz / NearClip.w - uCloud.uCameraPosition.xyz);
}

// The ray parameter of the world point a pixel's cloud actually lives at: the MIDDLE of the shell, where a
// cloud's mass is.
//
// The previous code used a hard-coded 4000 m. Reprojecting a point that is nowhere near the cloud turns a
// camera ROTATION into a translation of the sample point, so `PrevViewProj * World` lands on the wrong
// screen position and the history is fetched from a different patch of sky -- the "the clouds slide and
// smear when I look around" bug. This derives the distance from the ray / layer intersection instead, so a
// stationary camera and a pure rotation both reproject EXACTLY onto the same pixel.
float CloudHistoryDistance(vec2 Uv)
{
  vec3  Origin = uCloud.uCameraPosition.xyz;
  vec3  Ray    = CloudViewRay(Uv);
  float T0     = 0.0;
  float T1     = 0.0;
  if (CloudShellInterval(Origin, Ray, T0, T1))
  {
    return 0.5 * (T0 + T1);
  }
  // The ray misses the shell entirely (the camera looks above / below the layer): intersect the layer's MID
  // RADIUS instead, so the reprojection still uses a real world point rather than a constant.
  const float MidRadius = 0.5 * (uCloud.uPlanetParams.y + uCloud.uPlanetParams.z);
  float Near = 0.0;
  float Far  = 0.0;
  if (CloudRaySphere(Origin, Ray, CloudPlanetCenter(), MidRadius, Near, Far))
  {
    const float T = (Near > 0.0) ? Near : Far;
    if (T > 0.0)
    {
      return T;
    }
  }
  return max(uCloud.uMarchParams.z, 1.0) * 0.5;
}

// The whole physical march for one pixel: premultiplied radiance + coverage.
vec4 CloudMarch(vec2 Uv, ivec2 Pixel, uint FrameIndex)
{
  vec3 Origin = uCloud.uCameraPosition.xyz;
  vec3 Ray    = CloudViewRay(Uv);

  // --- the Reverse-Z gate: never march past the opaque scene -------------------------------
  float MaxDistance = uCloud.uMarchParams.z;
  float SceneDepthValue = texture(uSceneDepth, Uv).r;
  if (SceneDepthValue > 0.0)
  {
    vec3  SceneWorld = CloudReconstructWorldPosition(Uv, SceneDepthValue);
    float SceneDistance = length(SceneWorld - Origin);
    MaxDistance = min(MaxDistance, max(SceneDistance, 0.0));
  }

  float T0 = 0.0;
  float T1 = 0.0;
  if (!CloudShellInterval(Origin, Ray, T0, T1))
  {
    return vec4(0.0);
  }
  T1 = min(T1, MaxDistance);
  if (T1 <= T0)
  {
    return vec4(0.0);
  }

  uint  Steps    = uint(clamp(uCloud.uMarchParams.x, 16.0, 256.0));
  float BaseStep = (T1 - T0) / float(Steps);
  // A golden-ratio dither per pixel and frame: the banding of a fixed step disappears, and the pattern is
  // identical for a given (pixel, frame) pair, so a regression is still byte-for-byte reproducible.
  float Jitter = fract(float(CloudBayerRank(Pixel)) * 0.6180339887 + float(FrameIndex) * 0.7548776662);

  float SunCos   = dot(Ray, uCloud.uSunDirection.xyz);
  vec3  SunLight = uCloud.uScatterParams.rgb * max(uCloud.uSunDirection.w, 0.0);
  // The ambient term is the SKY's contribution and nothing else: `uAmbientParams.rgb` is the caller's
  // sky-light colour and `uCloud.uMarchParams.w` is the strength that belongs to it (both are public
  // parameters: `FVolumetricCloudConfig::AmbientColor` / `AmbientStrength`). The retired
  // `* max(uCloud.uSunDirection.w, 0.0) * 0.35` was the same defect twice -- it multiplied a sky term by the
  // SUN's intensity (a directional light is not the sky dome) and then by a plugin-local `0.35` whose only
  // justification was that one project had authored its `AmbientStrength` against it.
  vec3  Ambient  = uCloud.uAmbientParams.rgb * max(uCloud.uMarchParams.w, 0.0);

  vec3  Scattered     = vec3(0.0);
  float Transmittance = 1.0;
  float T             = T0 + Jitter * BaseStep;
  float StepSize      = BaseStep;
  uint  MaxIterations = Steps * 2u;

  for (uint Iteration = 0u; Iteration < MaxIterations && T < T1; ++Iteration)
  {
    float HeightFraction = 0.0;
    float ShapeDensity   = 0.0;
    float Density        = CloudDensityAt(Origin + Ray * T, HeightFraction, ShapeDensity);

    if (Density <= 1.0e-5)
    {
      // The plan's empty-space skip: up to 6x the fine step while nothing is hit, and the moment a sample
      // hits, the step snaps back so the surface is resolved at full precision.
      StepSize = min(StepSize * 1.6, BaseStep * 6.0);
      T += StepSize;
      continue;
    }
    StepSize = BaseStep;

    float SliceTransmittance = exp(-Density * StepSize);
    float LightDepth         = CloudLightOpticalDepth(Origin + Ray * T);
    float Multi              = CloudMultiScattering(LightDepth, SunCos);
    // The Schneider powder curve (`CloudBeerPowder`, `2*exp(-d)*(1-exp(-2d))`, zero at `d == 0` and peaking
    // at `d == ln(3)/2`) evaluated on the REAL shape density. The retired `ShapeDensity * 1.8` input warp
    // plus the `Powder * 1.30` output rescale were two plugin-local constants that happened to cancel over
    // ONE density range; a caller that wants a "more powdery" cloud now says it with the interpolation
    // weight `uCloud.uPhaseParams.w` (0 = no powder, 1 = the full curve), which is a real, authored
    // parameter rather than a hidden gain.
    float Powder             = CloudBeerPowder(ShapeDensity, 1.0);
    float SunEnergy          = mix(1.0, clamp(Powder, 0.0, 1.0), uCloud.uPhaseParams.w);

    Scattered += Transmittance * (1.0 - SliceTransmittance)
      * (SunLight * (Multi * SunEnergy) + Ambient);
    Transmittance *= SliceTransmittance;
    T += StepSize;

    if (Transmittance < 0.01)
    {
      break;
    }
  }

  return vec4(Scattered, clamp(1.0 - Transmittance, 0.0, 1.0));
}

// The 15/16 of the pixels that do not march this frame: reproject the previous history through
// `PrevViewProj` and clamp it to its own 3x3 neighbourhood (Neighborhood Clamping), which is what keeps a
// moving cloud from dragging a trail of stale colour.
//
// @param OutValid `1` when a real previous-frame sample exists for this pixel, `0` on a DISOCCLUSION (the
//        projected point is behind the previous camera or off its screen). The caller must then march this
//        frame: clamping a screen-edge texel is a smear, never a history.
vec4 CloudReproject(vec2 Uv, out float OutValid)
{
  OutValid = 0.0;

  // The real world point this pixel's cloud occupies, not a fixed 4000 m constant.
  vec3  World    = uCloud.uCameraPosition.xyz + CloudViewRay(Uv) * CloudHistoryDistance(Uv);
  vec4  PrevClip = uCloud.uPrevViewProj * vec4(World, 1.0);
  if (PrevClip.w <= 1.0e-6)
  {
    return vec4(0.0); // behind the previous camera: there is no history for this point
  }
  vec2 PrevUv = PrevClip.xy / PrevClip.w * 0.5 + 0.5;
  if (PrevUv.x < 0.0 || PrevUv.x > 1.0 || PrevUv.y < 0.0 || PrevUv.y > 1.0)
  {
    // DISOCCLUSION REJECTION: the point was off-screen last frame, so the texels at the border belong to
    // other pixels. Answering "invalid" (instead of clamping) is what stops the whole history from being
    // stretched out of the screen edge, which is the long smear a fast camera turn used to leave behind.
    return vec4(0.0);
  }
  OutValid = 1.0;

  vec2 HalfTexel  = 0.5 / max(uCloud.uScreenParams.xy, vec2(1.0));
  PrevUv          = clamp(PrevUv, HalfTexel, vec2(1.0) - HalfTexel);

  vec2 Texel = 1.0 / max(uCloud.uScreenParams.xy, vec2(1.0));
  vec4 MinColor = vec4(1.0e9);
  vec4 MaxColor = vec4(-1.0e9);
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      vec2 SampleUv = clamp(PrevUv + vec2(float(OffsetX), float(OffsetY)) * Texel, HalfTexel,
                            vec2(1.0) - HalfTexel);
      vec4 Neighbour = texture(uPrevHistory, SampleUv);
      MinColor = min(MinColor, Neighbour);
      MaxColor = max(MaxColor, Neighbour);
    }
  }

  vec4 History = texture(uPrevHistory, PrevUv);
  // `uReprojectParams.w` is the clamp strength: 1 means the reprojected value can NEVER leave its own 3x3
  // colour box, which is the anti-ghost guarantee the plan asks for.
  return mix(History, clamp(History, MinColor, MaxColor), clamp(uCloud.uReprojectParams.w, 0.0, 1.0));
}

void main()
{
  ivec2 Pixel  = ivec2(gl_FragCoord.xy);
  vec2  Uv     = (vec2(Pixel) + vec2(0.5)) * uCloud.uScreenParams.zw;
  uint  Frame  = uint(uCloud.uReprojectParams.x);
  bool  bMarch = (uCloud.uReprojectParams.z > 0.5)
    || (CloudBayerRank(Pixel) == (Frame % KCloudBayerTilesGLSL));

  const float SceneDepthValue = texture(uSceneDepth, Uv).r;
  const bool  bSky = !(SceneDepthValue > 0.0);
  const vec3  Origin = uCloud.uCameraPosition.xyz;

  // ── The invariant that makes a moving camera safe: a reprojected history is only ever shown on a pixel
  //    whose geometry did NOT move under it.
  //
  //    A pixel the opaque scene already covers at a depth NEARER than the cloud layer's entry has no cloud
  //    to composite at all: the march could only return zero there. Reprojecting a history onto it is
  //    exactly the trail a mountain used to drag behind itself when the camera panned past it, so the exact
  //    answer (zero coverage) is written instead of a stale one.
  if (!bMarch && !bSky)
  {
    float T0 = 0.0;
    float T1 = 0.0;
    const float SceneDistance = length(CloudReconstructWorldPosition(Uv, SceneDepthValue) - Origin);
    if (!CloudShellInterval(Origin, CloudViewRay(Uv), T0, T1) || SceneDistance <= T0)
    {
      oHistory = vec4(0.0);
      return;
    }
  }

  if (!bMarch)
  {
    float Valid = 0.0;
    const vec4 History = CloudReproject(Uv, Valid);
    if (Valid > 0.5)
    {
      oHistory = History;
      return;
    }
    // The reprojection was rejected as a disocclusion: compute THIS pixel now instead of stretching the
    // screen edge, so a camera turn reveals the real sky immediately rather than a 16-frame smear.
  }
  oHistory = CloudMarch(Uv, Pixel, Frame);
}
