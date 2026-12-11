
  const vec3  H = normalize(V + L);
  const float NdotLShaded = max(dot(N, L), 0.0);
  const float NdotV = max(dot(N, V), 0.0);
  const float Shadow = GDShadowFactor(vWorld, N);
  const float AmbientLift = GDShadowAmbientLift();

  const vec3 SunRadiance    = uEnv.uSunColorIntensity.rgb * uEnv.uSunColorIntensity.w;
  // The sky is an outdoor light, and its visibility is the SKY's -- never the sun's shadow factor. The ONE
  // evaluation below feeds both the analytic sky band (`SkyRadiance`) and the GI sky lobe
  // (`GDIndirectAmbient`, further down this ladder), so the two cannot disagree. `GDSkyVisibilityAt` holds
  // the whole argument: the DFAO cone trace, the strength dial and UE's `MinOcclusion` floor.
  const float SkyVisibility = GDSkyVisibilityAt(vWorld, N, Shadow);
  const vec3 SkyRadiance = uEnv.uSkyColorIntensity.rgb * uEnv.uSkyColorIntensity.w * SkyVisibility;
  const vec3 GroundRadiance = uEnv.uGroundBounce.rgb;
  const vec3 F0 = mix(vec3(0.04), BaseLinear, Metalness);

  // -- AMBIENT OCCLUSION: the surface's OWN occlusion, and nothing invented 
  //
  // This used to be `Occlusion * mix(0.62, 1.0, Hemisphere) * mix(0.58, 1.0, NdotV)`: two hand-tuned
  // ramps that darkened a downward face to 62 % and a grazing one to 58 %, on top of the material's
  // ORM.r occlusion. They were a cheap stand-in for the DIRECTIONAL visibility a real GI solve produces
  // -- and now that the solve exists (`GDIndirectAmbient` samples the SurfaceCache cards + the L2 sky
  // SH, and `GDScreenProbeRadiance` samples the screen-probe atlas), the stand-in is not just redundant
  // but WRONG: it multiply-darkened the very hemisphere the cube map / probes already darkened, which is
  // why a ceiling read as a grey plate and a floor as a lit one regardless of what the GI said.
  //
  // What remains is the only occlusion the MATERIAL authored: `Occlusion` (`ORM.r`). Directional
  // visibility is the indirect term's own job now.
  // The geometric sky/ground weight the stylised / foliage / rim arms still lerp with (a pure function of
// the normal, so it is a SHAPE, not an occlusion guess).
  const float Hemisphere = clamp(N.y * 0.5 + 0.5, 0.0, 1.0);
  const float AmbientOcclusion = Occlusion;

  // -- 2. THE SEVEN SHADING MODELS (Gap #1 / 1.1: the ordinals now MIRROR `Maho::EShadingModelType`) 
  //
  // ONE ladder dispatching on the material's own `ShadingModel` word; the FINAL arm is `0` (`DefaultLit`),
  // so a material that never set the field takes the physical path, bit for bit.
  //
  // The ordinals are NOT this plugin's private numbering any more: `Private/GPUDrivenMaterialBridge.h`
  // `static_assert`s every value against `Plugins/Material`'s authority. Before Gap #1 this file said
  // `3 = Unlit, 4 = Water` while the authority said `3 = WaterOptical, 4 = TranslucentGlass`: every water
  // surface rendered as an unlit emissive plate and every unlit surface as water.
  //
  //   0 DefaultLit            physical Cook-Torrance GGX + three-band IBL + local lights
  //   1 StylizedToon          banded `NdotL` ramp x CSM, the material's own `ShadowTint` on the dark side
  //   2 SubsurfaceFoliage     wrap diffuse + back-lit transmission (SSS)
  //   3 WaterOptical          Fresnel reflection over a deep absorbing body + a very tight GGX sun glint
  //   4 TranslucentGlass      physical Fresnel refraction / internal absorption + a specular reflection lobe
  //   5 Unlit                 base colour + emission, NO shadow, NO diffuse falloff, NO ambient
  //   6 CustomLighting        falls back to the physical arm (see the note on the final `else`)
  vec3 Linear;

  // ── THE SHADER DEBUG VIEW'S TWO LIGHTING BUDGETS (see `EGPUDrivenDebugViewType`) ───────────────
  //
  // "Direct" and "indirect" are a property of HOW an arm produced a term, not something that can be
  // re-derived from the final radiance, so each arm publishes its own split as it shades. The three
  // accumulators are written BESIDE the arm's own math and never feed back into it: the `Linear` a
  // `DebugView == 0` frame writes is the same expression tree it always was, so the PBR picture is
  // bit-identical with the view off (the whole feature is one coherent branch on a uniform at the end of
  // the body).
  //
  // `DebugLocalLights` is the local-light heat map of THIS pixel: `x` = lights that really reached it
  // (after the radius / cone / shadow tests) over `KGDMaxLocalLightsU`, `y` = the froxel cell's candidate
  // count over `KGDGridStride`, `z` = `1` when the cell lookup answered (the grid path) and `0` when the
  // pixel fell back to the bounded flat table.
  vec3 DebugDirectLighting   = vec3(0.0);
  vec3 DebugIndirectLighting = vec3(0.0);
  vec3 DebugLocalLights      = vec3(0.0);
  if (Mat.ShadingModel == 5u)
  {
    // -- 5 = UNLIT: emissive / sky / FX. No shadow, no diffuse falloff, no ambient: the authored colour
    //    IS the radiance, which is what keeps a neon sign, a lamp shade or a sky card at full strength.
    Linear = BaseLinear + EmissiveRadiance;
  }
  else if (Mat.ShadingModel == 1u)
  {
    // -- 1 = STYLIZED TOON (the source project's `StylizeUnlit` look) 
    //
    // A THREE-colour construction, never a grey multiply: `NdotLRaw` is the REAL light term, `LitFactor`
    // bands it through `smoothstep(-0.08, 0.22, ...)` (the hard-but-not-aliased terminator) and the CSM
    // multiplies it, and `DarkColor` is the material's own `ShadowTint` -- which is what makes two
    // stylised buildings read as two materials under one sun.
    const float NdotLRaw = dot(N, L);
    const float ToonLit  = smoothstep(-0.08, 0.22, NdotLRaw);
    const float LitFactor = ToonLit * Shadow;
    const vec3  Tint = Mat.ShadowTintAndDirect.rgb;
    const float DirectScale = max(Mat.ShadowTintAndDirect.w, 0.0);
    const float ShadowScale = clamp(Mat.SurfaceExtra.z, 0.0, 1.0);

    // ── THE RAMP LUT (Wave 2 / E3) ────────────────────────────────────────────────────────────────
    //
    // A stylised look is a RAMP, and a ramp authored by a look-dev pipeline is a TEXTURE, not a shader
    // constant: two materials of the same `StylizedToon` model but different ramp LUTs must shade
    // differently, which is expressible only if the ramp travels with the material. `Mat.AuxExtra.x` is that
    // LUT's bindless slot, and `0xFFFFFFFFu` is the "no ramp authored" answer.
    //
    // The lookup is the standard one-dimensional ramp read: the light term is remapped into `[0, 1]` and
    // sampled at the MIDDLE row, clamped a hair inside the border so a `LinearClamp` sampler never blends a
    // wrap-around texel into the two ends (which is what turns a two-tone ramp into a three-tone one).
    // The shadowed side scales the sampled colour instead of replacing it, so a ramp keeps owning the
    // COLOUR while the CSM keeps owning WHERE the terminator falls -- the two mechanisms stay separable.
    vec3 RampColor = vec3(0.0);
    bool bHasRamp   = false;
#ifdef GD_BINDLESS_MATERIALS
    if (Mat.AuxExtra.x != 0xFFFFFFFFu)
    {
      const float RampU = clamp(NdotLRaw * 0.5 + 0.5, 0.01, 0.99);
      const vec3  Raw   = clamp(texture(uAlbedo[nonuniformEXT(Mat.AuxExtra.x)], vec2(RampU, 0.5)).rgb,
        0.0, 1.0);
      // The same DOUBLE-GAMMA rule as the albedo / emissive / ramp-LUT samples: an `R8G8B8A8_SRGB` image is
      // decoded by the sampler, a `..._UNorm` one holds sRGB-encoded bytes this shader must decode itself.
      RampColor = ((Mat.Flags & 128u) != 0u) ? Raw : pow(Raw, vec3(2.2));
      bHasRamp  = true;
    }
#endif

    // The two ends of the analytic arm, composed exactly as they always were, so a bound ramp changes the
    // BANDING while every other term (specular, rim, indirect) keeps its meaning.
    const vec3 BrightColor = BaseLinear * SunRadiance * DirectScale
      * (0.65 + 0.35 * max(NdotLRaw, 0.0));
    const vec3 DarkColor = BaseLinear * Tint * (0.28 + 0.32 * Hemisphere);

    // The RAMPED end: the LUT's sampled colour IS the ramp, so the lit side becomes
    // `BaseLinear * sun * DirectScale * RampColor` -- a two-tone ramp with dark end `(1, 0, 0)` and lit end
    // `(0, 1, 0)` therefore renders a genuinely different picture from one with `(0, 0, 1)` / `(1, 1, 1)`,
    // which is the observable the acceptance test grades.
    const vec3 RampBright = BaseLinear * SunRadiance * DirectScale * RampColor;

    // ONE composition, two shapes, and the shape is decided by whether a LUT is BOUND:
    //   * `bHasRamp` -- the LUT owns the terminator (`RampColor` is the band weight) and the CSM still owns
    //     whether the pixel is lit at all (`Shadow`), so the two mechanisms stay separable;
    //   * otherwise  -- the exact pre-ramp `smoothstep` arm, byte for byte.
    if (bHasRamp)
    {
      const vec3 ToonShadowBandRamp = RampBright * ShadowScale * (1.0 - Shadow);
      Linear = mix(DarkColor, RampBright, Shadow) + ToonShadowBandRamp;
      DebugDirectLighting   = RampBright * Shadow + ToonShadowBandRamp;
      DebugIndirectLighting = DarkColor * (1.0 - Shadow);
    }
    else
    {
      Linear = mix(DarkColor, BrightColor, LitFactor);
      // Debug split: `mix` is a PARTIAL assignment, so each budget takes the share the band gives it.
      DebugDirectLighting   = BrightColor * LitFactor;
      DebugIndirectLighting = DarkColor * (1.0 - LitFactor);
    }
    // The shadowed-but-facing band keeps `ShadowDirectLightScale` of its lit colour, so a toon shadow
    // reads as a DARKER VERSION of the same surface instead of a hole cut out of it.
    //
    // ONLY on the analytic arm: the ramped composition above already adds its own `ToonShadowBandRamp`, and
    // adding both would double-count the shadow lift exactly where a ramp is bound.
    if (!bHasRamp)
    {
      const vec3 ToonShadowBand = BrightColor * ShadowScale * (1.0 - Shadow) * ToonLit;
      Linear += ToonShadowBand;
      DebugDirectLighting += ToonShadowBand;
    }
    // The dark side still receives the ambient the GI channel resolves, so a cellar corner is filled by its
    // neighbours instead of by a constant sky colour.
    //
    // Gap #2 / 2.2 removed the `* 0.15` that used to scale it. That constant was a CARTOON DEAD VALUE: at
    // 15 % the stylised arm received a tenth of the indirect light every other arm receives, so a
    // converted level's toon surfaces stayed flat plates in exactly the rooms the SurfaceCache had just
    // solved. `GDIndirectAmbient` already returns a RADIANCE (the cards' bounce plus the SH
    // irradiance), and the `ShadowTint` is what owns the COLOUR of the shade -- so the physically
    // consistent weight is `1`, the same one the foliage / DefaultLit arms apply.
    const vec3 ToonAmbient = BaseLinear * GDIndirectAmbient(vWorld, N, SkyVisibility, SkyRadiance)
      * AmbientOcclusion;
    Linear += ToonAmbient;
    DebugIndirectLighting += ToonAmbient;

    // A soft, roughness-controlled stylised highlight: a glazed roof tile or a metal fin catches a tight
    // low-saturation glint, a rough stone wall keeps almost none.
    const float SpecPower = mix(8.0, 96.0, 1.0 - Roughness);
    const float ToonSpec  = pow(max(dot(N, H), 0.0), SpecPower) * (1.0 - 0.7 * Roughness);
    const vec3  ToonSpecTerm = SunRadiance * (ToonSpec * Shadow * mix(0.18, 0.85, Metalness) * 0.35);
    Linear += ToonSpecTerm;
    DebugDirectLighting += ToonSpecTerm;

    // A rim term, which is what separates a stylised silhouette from the sky behind it.
    const float Rim = pow(clamp(1.0 - NdotV, 0.0, 1.0), 3.0);
    const vec3  ToonRim = SkyRadiance * (Rim * Shadow * (0.22 + 0.45 * Metalness) * 0.35);
    Linear += ToonRim;
    DebugIndirectLighting += ToonRim;
  }
