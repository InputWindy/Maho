
layout(set = 0, binding = 4) uniform sampler2D uSceneColor;
layout(set = 0, binding = 5) uniform sampler2D uSceneDepth;
#if WATER_SHORE_SDF
layout(set = 0, binding = 6) uniform sampler2D uShoreSdf;
#endif
#if WATER_SKY_CUBE
  #if WATER_SHORE_SDF
layout(set = 0, binding = 7) uniform samplerCube uSkyCube;
  #else
layout(set = 0, binding = 6) uniform samplerCube uSkyCube;
  #endif
#endif

layout(location = 0) in vec3  vWorldPosition;
layout(location = 1) in vec3  vWorldNormal;
layout(location = 2) in vec2  vBaseXZ;
layout(location = 3) in float vJacobian;

layout(location = 0) out vec4 oColor;

// The reflected radiance.
//
// This plugin has NO opinion about what the sky looks like: it reflects the caller's `TextureCube` when one
// is installed (a caller bakes that cube from its own physical sky -- Atmosphere's `SkyViewLut` is exactly
// what a sky cube is for), and otherwise reports the NEUTRAL placeholder `vec3(1.0)`.
//
// Why unit radiance and NOT a procedural gradient: the retired
// `mix(vec3(0.62,0.72,0.82), vec3(0.16,0.34,0.62), pow(Up, 0.55))` plus `vec3(1.00,0.92,0.78) * Glow * 0.60`
// was an invented sky -- six authored colours, an exponent and a glow gain that belong to no atmosphere
// model and that no other project or sky producer would agree with. `1.0` is the multiplicative IDENTITY of
// a radiance ("a unit sky"): a frame rendered with no sky producer is then uniformly and visibly wrong
// instead of plausibly wrong, and `FWaterStats::SkyPlaceholderPasses` counts exactly those passes so the
// caller can see that it installed no producer.
vec3 WaterSkyRadiance(vec3 Direction)
{
#if WATER_SKY_CUBE
  return max(texture(uSkyCube, Direction).rgb, vec3(0.0));
#else
  return vec3(1.0);
#endif
}

// ── Screen-space reflection (SSR) ───────────────────────────────────────────────────────────────
//
// A lake only reads as water when it MIRRORS what stands around it: the far ridge, the tower, the tree
// line, the floating island. A sky cube alone can never show any of them, which is exactly why the surface
// used to look like a sheet of blue plastic.
//
// This marches the reflected ray in WORLD space over `uSceneColor` + `uSceneDepth` -- the two textures the
// pass already binds (bindings 4 / 5), so the whole feature costs ZERO new descriptors and works on the
// Mobile 1.1 track too. The hit test is done in METRES (the ray's travelled distance against the distance
// of the reconstructed scene point, both measured from the SAME water origin), never in the non-linear
// Reverse-Z encoding: a raw depth compare there reports a hit on anything within a hundred metres of the
// far plane and produces the classic smear.
//
// Contract: `rgb` = the scene colour at the hit, `a` = confidence (`0` = a miss, and the caller falls back
// to the sky cube). The step count and the growth are fixed constants, so the result is deterministic and a
// pixel readback is reproducible.
vec4 WaterScreenSpaceReflection(vec3 Origin, vec3 Reflected)
{
  const int KSteps = 20;

  vec3  Hit        = vec3(0.0);
  float Confidence = 0.0;
  float T          = 0.35;

  for (int Step = 0; Step < KSteps; ++Step)
  {
    // A growing stride: dense near the surface (a ripple's own reflection matters there) and coarse far
    // away (where one screen pixel already spans metres).
    const float Advance = 0.55 + float(Step) * 1.05 + float(Step) * float(Step) * 0.52;
    T += Advance;

    vec4 Clip = uWater.uViewProj * vec4(Origin + Reflected * T, 1.0);
    if (Clip.w <= 1.0e-4)
    {
      break; // behind the eye
    }
    vec2 Uv = Clip.xy / Clip.w * 0.5 + 0.5;
    if (Uv.x < 0.0 || Uv.x > 1.0 || Uv.y < 0.0 || Uv.y > 1.0)
    {
      break; // the ray left the frame: there is nothing left to sample
    }

    float SceneDepth = texture(uSceneDepth, Uv).r;
    if (SceneDepth <= 0.0)
    {
      continue; // sky at that pixel: the ray is still travelling through open air
    }
    vec3  SceneWorld    = WaterReconstructWorldPosition(Uv, SceneDepth);
    float SceneDistance = length(SceneWorld - Origin);

    // The ray reaches the surface once it has travelled at least `SceneDistance`, and it only counts as a
    // HIT while it is still within one step's thickness of it -- otherwise a distant mountain would catch a
    // reflection that belongs to a nearby rock.
    const float Delta = T - SceneDistance;
    if (Delta >= 0.0 && Delta <= max(1.0, Advance) * 1.5)
    {
      Hit = texture(uSceneColor, Uv).rgb;
      // The confidence fades at the screen border (a border-stretched texel is a smear, not a reflection)
      // and with the step index (a grazing ray at step 19 has resolved only a few pixels).
      const vec2 Edge = smoothstep(vec2(0.0), vec2(0.10), Uv)
        * smoothstep(vec2(0.0), vec2(0.10), vec2(1.0) - Uv);
      Confidence = Edge.x * Edge.y
        * (1.0 - smoothstep(0.45, 1.0, float(Step) / float(KSteps - 1)));
      break;
    }
  }
  return vec4(Hit, clamp(Confidence, 0.0, 1.0));
}

void main()
{
  vec2  Uv              = clamp(gl_FragCoord.xy * uWater.uExtent.zw, vec2(0.0), vec2(1.0));
  float SceneDepthValue = texture(uSceneDepth, Uv).r;

  // --- 0) Reverse-Z occlusion against the opaque scene depth (near == 1.0, far == 0.0) -----------
  // Any opaque geometry (mountain, shore, rock, tree, building) at or in front of this water surface
  // fragment has SceneDepthValue >= gl_FragCoord.z and MUST occlude the water. Without this compare the
  // water pass only tests its own cleared depth, so a lake would paint foam and sky reflection straight
  // over the dry hillside behind it.
  if (SceneDepthValue >= gl_FragCoord.z)
  {
    discard;
  }

  // --- 1) the Reverse-Z inverse projection ------------------------------------------------
  vec3  SceneWorld = WaterReconstructWorldPosition(Uv, SceneDepthValue);
  float WaterLevel = uWater.uSurfaceParams.x;
  float WaterDepth = clamp(WaterLevel - SceneWorld.y, 0.0, max(uWater.uAbsorption.w, 0.01));

  // The REAL optical path through the water column: the distance from the surface fragment to the seabed
  // point behind it, not the vertical height difference. A lake seen at a grazing angle has a 1.5 m depth
  // and a 20 m optical path, and treating that as 1.5 m is exactly why the water used to look like a
  // transparent sheet of plastic no matter how deep it was.
  float ViewWaterDist = length(SceneWorld - vWorldPosition);

  // --- 2) the surface normal: Gerstner base + the dual-phase flow detail --------------------
  vec3 NormalBase = normalize(vWorldNormal);
  vec3 Detail     = WaterDetailNormal(vBaseXZ);
  vec3 N          = normalize(mix(NormalBase, Detail, clamp(uWater.uScatter.w, 0.0, 1.0) * 0.5));
  vec3 ToEye      = normalize(uWater.uCameraPosition.xyz - vWorldPosition);
  float NdotV     = clamp(dot(N, ToEye), 0.0, 1.0);

  float RefractionScale = uWater.uOptics.z / max(WaterDepth + 0.35, 0.35);
  vec2  RefractedUv     = clamp(Uv + N.xz * RefractionScale, vec2(0.0015), vec2(0.9985));
  float RefractedDepth  = texture(uSceneDepth, RefractedUv).r;
  vec3  RefractedWorld  = WaterReconstructWorldPosition(RefractedUv, RefractedDepth);
  // The depth gate: geometry in FRONT of the surface (or the far plane) must not be refracted, or a
  // foreground silhouette smears its own colour across the water.
  if (RefractedDepth <= 0.0 || RefractedWorld.y > WaterLevel)
  {
    RefractedUv = Uv;
  }
  vec3 Bottom = texture(uSceneColor, RefractedUv).rgb;

  // --- 3) the seabed caustic (light landing on the bottom, BEFORE the absorption) -----------
  // Attenuated BOTH by depth (the water column scatters the focused light) and by the sun's incidence on
  // the surface (a low sun rakes the water and focuses almost nothing). Both factors are the physical
  // reasons a caustic web is a shallow-noon phenomenon.
  vec3  Sun        = normalize(uWater.uSunDirection.xyz);
  float SunIncidence = smoothstep(-0.05, 0.35, dot(NormalBase, Sun));
  float Caustic     = WaterVoronoiCaustics(SceneWorld.xz, uWater.uCaustics.z, uWater.uCaustics.y);
  float CausticMask = exp(-WaterDepth * max(uWater.uCaustics.w, 0.0)) * smoothstep(0.0, 0.35, WaterDepth)
    * SunIncidence;
  Bottom *= 1.0 + Caustic * uWater.uCaustics.x * CausticMask;

  // --- 4) Beer-Lambert extinction + in-scattering, each on ITS OWN distance -----------------
  // The medium does two different things and they do NOT happen over the same length:
  //   - EXTINCTION acts along the whole OPTICAL PATH between the surface fragment and the seabed point
  //     behind it: `T = exp(-sigma_t * ViewWaterDist)`, `sigma_t` = the caller's per-metre extinction
  //     (`uWater.uAbsorption.rgb`);
  //   - IN-SCATTERING is generated inside the water COLUMN, whose depth is `WaterDepth`: the single-scatter
  //     integral of a homogeneous slab is `Scatter * (1 - exp(-sigma_t * WaterDepth))`, with `Scatter` the
  //     caller's deep-water in-scatter colour (the asymptotic radiance of an infinitely deep body).
  // The retired `mix(WaterDepth, ViewWaterDist, 0.55)` collapsed both into ONE distance with a 55 % weight,
  // so a 1.5 m lake seen at a grazing angle was neither extincted over its 20 m path nor lit like a 1.5 m
  // column -- it was 55 % of a number that described neither. `WaterApplyAbsorptionSplit` is the standard
  // radiative-transfer split (Beer-Lambert extinction + single scattering), with no free parameter.
  vec3 WaterColor = WaterApplyAbsorptionSplit(Bottom, uWater.uScatter.rgb, uWater.uAbsorption.rgb,
    ViewWaterDist, WaterDepth);

  // --- 5) two-source shoreline foam --------------------------------------------------------
  // Foam is a VERTICAL phenomenon (waves breaking on a shelving bank), so it keeps using `WaterDepth`:
  // driving it from the optical path would paint white foam over the middle of a deep lake seen at a
  // grazing angle, which is the "white sheet" failure in the other direction.
  float FoamFromDepth = 1.0 - smoothstep(0.0, max(uWater.uOptics.w, 0.01), WaterDepth);
  float FoamFromSdf   = 0.0;
#if WATER_SHORE_SDF
  float SdfExtent = max(uWater.uFoam.w, 1.0);
  vec2  SdfUv     = clamp(SceneWorld.xz / SdfExtent + 0.5, vec2(0.0), vec2(1.0));
  float SdfMetres = texture(uShoreSdf, SdfUv).r * SdfExtent;
  FoamFromSdf     = 1.0 - smoothstep(0.0, max(uWater.uFoam.z, 0.01), SdfMetres);
#endif
  float FoamNoise = WaterFoamNoise(SceneWorld.xz * max(uWater.uFoam.y, 0.01), uWater.uCameraPosition.w);
  float Foam      = clamp(max(FoamFromDepth, FoamFromSdf) * (0.45 + 0.85 * FoamNoise), 0.0, 1.0);
  // Wave crests converge (Jacobian < 1) and that is exactly where real foam collects.
  float Convergence = smoothstep(0.95, 0.55, vJacobian);
  Foam = clamp((Foam + Convergence * 0.35 * FoamNoise) * uWater.uFoam.x, 0.0, 1.0);
  WaterColor = mix(WaterColor, vec3(0.94, 0.97, 1.00), Foam);

  // --- 6) the reflection: REAL screen-space geometry first, the sky cube as the fallback ----
  vec3  Reflected = reflect(-ToEye, N);
  vec3  Sky       = WaterSkyRadiance(Reflected);
  vec4  Ssr       = WaterScreenSpaceReflection(vWorldPosition, Reflected);
  // A seamless hand-over: where the SSR has a confident hit the water mirrors the ridge / tower / trees,
  // and everywhere else (off-screen, behind the eye, or pure sky) it is the cube it always was.
  vec3  Mirror    = mix(Sky, Ssr.rgb, Ssr.a);
  float Fresnel   = WaterSchlickFresnel(NdotV, uWater.uOptics.x);
  vec3  Color     = mix(WaterColor, Mirror, Fresnel);

  // `Sun` was normalised above, for the caustic's incidence term; the lobe reuses it.
  vec3  HalfVector          = normalize(Sun + ToEye);
  float NdotL               = max(dot(N, Sun), 0.0);
  float NdotH               = max(dot(N, HalfVector), 0.0);
  float VdotH               = max(dot(ToEye, HalfVector), 0.0);
  float D                   = WaterGgxDistribution(NdotH, uWater.uOptics.y);
  float G                   = WaterGgxGeometry(NdotV, NdotL, uWater.uOptics.y);
  float F                   = WaterSchlickFresnel(VdotH, uWater.uOptics.x);
  float Specular            = (D * G * F) / max(4.0 * NdotV * NdotL, 1.0e-4);
  // The microfacets reflect the SUN's own radiance and nothing else: `f * NdotL * E_sun`, with `E_sun` =
  // `uSunDirection.w` (the caller's directional irradiance, which a project takes from its physical sky).
  // The retired warm-white `vec3(1.00, 0.95, 0.86)` was a hand-authored sun spectrum and the `0.25` was a
  // hand-authored gain on top of it -- two constants that made the glitter disagree with the same sun that
  // lights the rest of the frame.
  Color += Specular * NdotL * max(uWater.uSunDirection.w, 0.0);

  // REAL HDR: `max(..., 0)` only. The old `clamp(0, 1)` threw away every sun-glitter value above white,
  // which is why the sparkle on the crests never reached the bloom pass. A tone-mapping caller now sees the
  // highlight, while a caller writing straight into an 8-bit target still saturates cleanly.
  oColor = vec4(max(Color, vec3(0.0)), 1.0);
}
