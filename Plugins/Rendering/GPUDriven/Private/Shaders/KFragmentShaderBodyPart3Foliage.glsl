
  else if (Mat.ShadingModel == 2u)
  {
    // -- 2 = SUBSURFACE FOLIAGE: wrap diffuse + back-lit transmission 
    //
    // A leaf is THIN: it scatters the light that passed THROUGH it towards the eye, which is why a canopy
    // edge glows when the sun is behind it. `wrap` widens the diffuse to `-0.45` so the lit side bleeds
    // around the terminator, and the `pow(dot(V, -L), 3)` lobe is the transmission.
    const float Wrap = clamp((dot(N, L) + 0.45) / 1.45, 0.0, 1.0) * Shadow;
    Linear = BaseLinear * SunRadiance * Wrap;
    DebugDirectLighting = Linear;
    // Back-lit SSS: strongest when the eye looks INTO the sun through the leaf.
    const vec3 FoliageTransmission =
      pow(clamp(dot(V, -L), 0.0, 1.0), 3.0) * BaseLinear * SunRadiance * (0.55 * Shadow);
    Linear += FoliageTransmission;
    DebugDirectLighting += FoliageTransmission;
    // The warm-green environment scatter a thicket bounces into its own interior. W0.2: with the GI channel
    // armed this is the card / SH term (the cards already carry the leaf's own bounce).
    const vec3 FoliageAmbient = GDIndirectAmbient(vWorld, N, SkyVisibility,
      mix(GroundRadiance, SkyRadiance * vec3(0.75, 1.0, 0.70), Hemisphere));
    const vec3 FoliageAmbientTerm = BaseLinear * FoliageAmbient * AmbientOcclusion;
    Linear += FoliageAmbientTerm;
    DebugIndirectLighting += FoliageAmbientTerm;
    // A soft edge highlight along the leaf silhouette.
    const vec3 FoliageRim =
      SkyRadiance * (pow(clamp(1.0 - NdotV, 0.0, 1.0), 2.0) * 0.12 * vec3(0.72, 1.0, 0.66));
    Linear += FoliageRim;
    DebugIndirectLighting += FoliageRim;
  }
  else if (Mat.ShadingModel == 3u)
  {
    // -- 3 = WATER OPTICAL: strong Fresnel reflection over a deep absorbing body 
    //
    // Water is almost a mirror at grazing angles and almost transparent straight down, which is exactly
    // what Schlick's Fresnel says. The body colour is pushed towards a deep blue-green ABSORPTION (not a
    // tint) so a lake reads as DEPTH instead of as blue paint, and the sun glint is a very tight GGX lobe
    // (`roughness <= 0.12`) because a water surface has no micro-roughness diffuse at all.
    const float WaterRough = min(Roughness, 0.12);
    const float Fresnel    = 0.02 + 0.98 * pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);
    const vec3  R          = reflect(-V, N);
    const float WaterBlend = smoothstep(-0.12, 0.12, R.y);
    const vec3  Reflection = mix(GroundRadiance, SkyRadiance, WaterBlend) * Occlusion;
    const vec3  Absorption = BaseLinear * vec3(0.06, 0.22, 0.26);
    const vec3  FWater = GDFresnelSchlick(max(dot(H, V), 0.0), vec3(0.02));
    const float DWater = GDDistributionGGX(N, H, WaterRough);
    const float GWater = GDGeometrySmith(N, V, L, WaterRough);
    const vec3  SunGlint = (DWater * GWater * FWater) / max(4.0 * NdotV * NdotLShaded, 1.0e-3);
    Linear = mix(Absorption, Reflection, clamp(Fresnel, 0.0, 1.0))
      + SunGlint * SunRadiance * (NdotLShaded * Shadow);
    // Debug split: the body + the environment reflection are the indirect budget; the sun's own glint is
    // the direct one. The two terms are the SAME expressions the `Linear` above sums.
    DebugIndirectLighting = mix(Absorption, Reflection, clamp(Fresnel, 0.0, 1.0));
    DebugDirectLighting   = SunGlint * SunRadiance * (NdotLShaded * Shadow);
  }
  else if (Mat.ShadingModel == 4u)
  {
    // -- 4 = TRANSLUCENT GLASS (Gap #1 / 1.1): physical Fresnel refraction / absorption + reflection 
    //
    // This arm exists because "glass" used to be GUESSED from the raster state: the previous shader applied
    // its Fresnel glass treatment to any `BlendMode == 2 && Roughness < 0.35 && alpha < 0.98` fragment, which
    // is a guess about the ARTIST's intent derived from three numbers. A UE material whose `shadingModelType`
    // is `MSM_TranslucentGlass` (or the converter's `TranslucentGlass`) now says so EXPLICITLY, and the arm
    // below is the physical answer:
    //
    //   1. SCHLICK FRESNEL on the DIELECTRIC F0 (`0.04`): a pane reflects 4 % of the light straight-on and up
    //      to 100 % at grazing angles, which is what makes a glazed facade read as a mirror along its length
    //      and as a window head-on.
    //   2. INTERNAL ABSORPTION: the transmitted body is multiplied by a Beer-Lambert-like tint derived from
    //      the material's own base colour, so a thick green bottle absorbs more than a thin white pane. It is
    //      a per-channel EXTINCTION, not a lerp towards the base colour -- a tint would flatten the depth cue.
    //   3. A SPECULAR REFLECTION lobe: the sky reflection tinted by the Fresnel term, plus a tight sun glint,
    //      both added as RADIANCE so the highlight survives the tone mapper instead of fighting the scene
    //      behind it.
    //
    // The roughness gate is RETIRED here: a frosted pane is a diffuser, and its own roughness now controls
    // the reflection lobe's width instead of switching the whole treatment off.
    const float GlassRough   = clamp(Roughness, 0.02, 1.0);
    const float GlassFresnel = GDFresnelSchlick(max(dot(H, V), 0.0), vec3(0.04)).x;
    const float GlassRim     = 0.04 + 0.96 * pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);
    const vec3  GlassNormal  = N;
    const vec3  GlassRefl    = reflect(-V, GlassNormal);
    const float GlassSkyBlend = smoothstep(-0.15, 0.15, GlassRefl.y);
    vec3        GlassMirror  = mix(GroundRadiance, SkyRadiance, GlassSkyBlend) * Occlusion;
    // W3-R3: the same reflection-probe term the `DefaultLit` arm adds, for the same physical reason -- a glazed
    // interior partition between two lamp-lit halls reflects those halls, not a sealed hall's zero sky.
    {
      float GlassProbeCoverage = 0.0;
      const vec3 GlassProbeRadiance =
        GDReflectionProbeRadiance(vWorld, GlassRefl, GlassRough, GlassProbeCoverage);
      GlassMirror += GlassProbeRadiance * (GlassProbeCoverage * Occlusion);
    }
    // Beer-Lambert-ish extinction from the material's own base colour: a channel the artist painted DARK is
    // absorbed STRONGLY (a green bottle kills red first), which is the exact opposite of tinting towards it.
    const vec3  GlassExtinction = exp(-max(vec3(1.0) - BaseLinear, vec3(0.0)) * 1.4);
    const vec3  GlassBody       = BaseLinear * GlassExtinction;
    const float GlassSpecPower  = max(8.0, 8.0 + 248.0 * (1.0 - GlassRough) * (1.0 - GlassRough));
    const float GlassSpec       = pow(max(dot(GlassRefl, L), 0.0), GlassSpecPower);
    // The ambient is HOISTED into a named value (a pure function of the same arguments, so the arithmetic
    // below is unchanged to the bit) because the debug view needs it as a separate budget term.
    const vec3  GlassAmbient    = GDIndirectAmbient(vWorld, N, SkyVisibility, SkyRadiance);
    Linear = GlassBody * (SunRadiance * (NdotLShaded * Shadow) * 0.35
               + GlassAmbient * AmbientOcclusion)
      + GlassMirror * clamp(GlassRim, 0.0, 1.0)
      + SunRadiance * (GlassSpec * Shadow * (0.5 + 0.5 * GlassFresnel) * mix(1.6, 0.4, GlassRough));
    DebugDirectLighting = GlassBody * (SunRadiance * (NdotLShaded * Shadow) * 0.35)
      + SunRadiance * (GlassSpec * Shadow * (0.5 + 0.5 * GlassFresnel) * mix(1.6, 0.4, GlassRough));
    DebugIndirectLighting = GlassBody * (GlassAmbient * AmbientOcclusion)
      + GlassMirror * clamp(GlassRim, 0.0, 1.0);
  }
  else
  {
    // -- 0 = DEFAULT LIT (and the `6 = CustomLighting` FALLBACK): the physical Cook-Torrance path
    //
    // `CustomLighting` (6) deliberately lands HERE: its authored `CustomLightingCode` is a `Plugins/Material`
    // sandbox product, and a material that has not been compiled by that pipeline yet must still shade as the
    // physical surface it almost always is. Falling through to `DefaultLit` is therefore not a bug, it is the
    // documented degradation -- and it is why the ladder has NO `== 6u` arm of its own yet. 
    //
    // W3.2 / M07: ONE unified lobe, `KDEvaluateUnifiedBrdfTerms` (declared in `KUnifiedBrdfGlsl`, spliced in
    // ahead of this body). It replaces the pre-Wave-3 pair of hand-rolled sums with the exact formulas
    // `MaterialShadersCommon.h` ships, plus the two terms that were missing:
    //   * the MULTI-SCATTER compensation `W = 1 + F0 (1 - E) / E` (Turquin 2019 / UE
    //     `ShadingEnergyConservationTemplate.ush:57`), which is what removes the dark rim a rough metal used
    //     to get: the single-scatter lobe loses 30-70 % of its energy to its own micro-shadowing, and `W`
    //     re-injects exactly that fraction (`E` is the measured directional albedo, NOT a guess);
    //   * the BURLEY diffuse, divided by its own EXACT directional albedo so the diffuse path carries exactly
    //     the energy budget the specular lobe did not take (`1 - luminance(E * F0)`) instead of "about 0.96,
    //     or 1.35 at grazing".
    // The sun term still receives the CSM factor and the ambient lift; the shadow removes the SUN, never the
    // sky, which is why only the direct term is modulated.
    const KDUnifiedBrdfTerms Brdf = KDEvaluateUnifiedBrdfTerms(BaseLinear, Roughness, Metalness, N, V, L);
    const vec3 DirectTerm = (Brdf.Diffuse + Brdf.Specular) * SunRadiance * Shadow
      * (1.0 - 0.5 * AmbientLift);

    // `reflect(-V, N)` is the mirror direction. When the REAL radiance sources are armed (the SPG atlas +
// the hybrid-reflection colour, `GD_INDIRECT_LIGHTING`) they answer this question and the analytic
// gradient below becomes a MISS FALLBACK with a strongly reduced weight -- it is a three-band guess
// (ground / bright horizon / sky), never a picture of the level.
    //
    // Without them (a host that ships no SurfaceCache SPG, or a frame whose producer went away) the
    // gradient is the whole answer, byte-identical to the pre-Gap-#2 source.
    const vec3  R = reflect(-V, N);
    const float SeamWidth   = max(0.02, 0.10 + Roughness * 0.55);
    const float SkyBlend    = smoothstep(-SeamWidth, SeamWidth, R.y);
    const float HorizonBand = 1.0 - smoothstep(0.0, SeamWidth * 2.0, abs(R.y));
    const vec3  HorizonRadiance = mix(GroundRadiance, SkyRadiance, 0.5) * (0.55 + 0.45 * (1.0 - Roughness));
    const vec3  MirrorEnv   = mix(GroundRadiance, SkyRadiance, SkyBlend);
    vec3        SpecularIbl = mix(MirrorEnv, HorizonRadiance, HorizonBand * 0.45);
    // ── W3-R3: the REFLECTION-PROBE specular IBL ─────────────────────────────────────────────────
    //
    // The three-band gradient above is a guess that cannot know a lamp is hanging 4 m over this point, and
    // in a sealed interior it answers ZERO for both bands -- which is exactly why every `Metalness == 1`
    // surface (the stainless truck cab, the chrome trim, the pipes, the steel ladders) rendered as a black
    // silhouette. The probe carries the LIGHT radiance the gradient cannot know, so it is ADDED (see
    // `GDReflectionProbeRadiance` for why adding, not replacing, is the correct composition).
    float ProbeCoverage = 0.0;
    const vec3 ProbeRadiance = GDReflectionProbeRadiance(vWorld, R, Roughness, ProbeCoverage);
    SpecularIbl += ProbeRadiance * ProbeCoverage;
#ifdef GD_INDIRECT_LIGHTING
    if (uGi.uGiParams3.z > 0.5)
    {
      // The two real sources, in the order the tracer's own ladder prefers them: the per-pixel hybrid
      // reflection (an SSR / card / sky hit along THIS normal) for a smooth surface, the screen-probe
      // atlas (a stable, denoised probe) as the roughness grows. The weight is the mirror-angle Fresnel
      // -- the same `FIndirect` the analytic term was multiplied by -- so the energy budget is unchanged;
      // only the RADIANCE is real now.
      const vec3  Probed     = GDScreenProbeRadiance(R);
      const vec3  Traced     = GDScreenSpaceReflection();
      const float Smoothness = 1.0 - clamp(Roughness, 0.0, 1.0);
      const vec3  RealSpecular = mix(Probed, Traced, smoothstep(0.25, 0.80, Smoothness));
      // `FIndirect` is declared a few lines BELOW this arm (the analytic path needs it there), so the
      // Fresnel is evaluated here: the SAME Schlick-with-roughness the indirect term uses, hence the same
      // energy budget -- only the RADIANCE is real now.
      const vec3  ReflectFresnel = GDFresnelSchlickRoughness(NdotV, F0, Roughness);
      const float FresnelWeight = clamp(dot(ReflectFresnel, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
      // W3-R3: a screen trace MISSES whenever the reflection points outside the frame, and a MISS is not
      // zero radiance. It used to be: the mix took `Traced == 0` at full weight for a smooth metal, so a
      // chrome part facing away from the visible geometry went black even with the hall's own radiance
      // around it. The probe answers precisely the question the trace missed, so it is added back -- the
      // trace still wins where it really hit something (a mirror image of the next machine is sharper).
      const vec3  RealWithProbe = RealSpecular + ProbeRadiance * ProbeCoverage;
      // `0.35 + 0.65 * smooth`: a rough surface still takes a third of a reflection (a polished floor's
      // blur is not zero), a mirror takes all of it. The cap keeps the term below the direct sun. The
      // analytic fallback is NO LONGER pre-multiplied by `0.35`: that factor darkened every un-traced
      // pixel by 65 % for no physical reason, which is the second half of the black-metal defect.
      SpecularIbl = mix(SpecularIbl, RealWithProbe,
        clamp(FresnelWeight * (0.35 + 0.65 * Smoothness), 0.0, 0.95));
    }
#endif
    // W0.2: the indirect diffuse is the SurfaceCache card + L2 SH channel when it is armed; without it the
    // analytic three-band hemisphere, byte-identical to the pre-W0.2 source.
    vec3  DiffuseIbl  = GDIndirectAmbient(vWorld, N, SkyVisibility,
      mix(GroundRadiance, SkyRadiance, N.y * 0.5 + 0.5));
    // W3-R3-R1: THE PROBE'S DIFFUSE AMBIENT. The three channels above are a SKY model (the card atlas
    // covers 96 of this level's 11 068 instances and the L2 SH is the SkyLight's irradiation), so a
    // lamp-lit aisle got no diffuse from the lamps' own bounce -- the measured 20-37 % mid-corridor
    // deficit. A probe's bands ARE that bounce (`rho/pi * E`, averaged over its sphere), and for an
    // enclosure `E/pi` equals the mean radiance, so it is ADDED at weight 1 with no artistic factor.
    // Blended with `N` (the cosine-weighted hemisphere of a diffuse lobe), not with the mirror `R`.
    {
      float ProbeAmbientCoverage = 0.0;
      const vec3 ProbeAmbient = GDReflectionProbeRadiance(vWorld, N, Roughness, ProbeAmbientCoverage);
      DiffuseIbl += ProbeAmbient * ProbeAmbientCoverage;
    }
    const vec3  FIndirect = GDFresnelSchlickRoughness(NdotV, F0, Roughness);
    const vec3  KDIndirect = (vec3(1.0) - FIndirect) * (1.0 - Metalness);

    // SUN GLINT: the sun's own image in the reflection. Neither the GGX lobe (sun at the shading normal)
    // nor the gradient (sky only) puts the sun's DISC into a chrome pipe, so a steel column showed a
    // smooth gradient where a photograph shows a hot streak. Roughness-widened lobe at `dot(R, L)`, tinted
    // by the mirror-angle Fresnel, gated by the CSM and by the surface's own occlusion.
    const float GlintRoughness = clamp(Roughness, 0.0, 1.0);
    const float GlintPower = 8.0 + 592.0 * (1.0 - GlintRoughness) * (1.0 - GlintRoughness);
    const float Glint = pow(max(dot(R, L), 0.0), GlintPower);
    // W3-R3 / P0: the sun's own image in the reflection is gated by the SUN's visibility, STRICTLY.
    //
    // This term used to read `(0.35 + 0.65 * Shadow)`: an even 35 % of a 15-lux deep-orange sun was painted
    // onto EVERY surface in the level, including the inside of a sealed hall where `Shadow == 0`. Multiplied
    // by the lobe's own `1.8` boost that is `0.63 x SunRadiance` of light passing straight through the roof,
    // which is the pure-white over-exposed orange band on the yellow column's left edge and the slanted fake
    // sun streak on the floor. There is no such light: a surface the sun does not see reflects no sun.
    const vec3  GlintTerm = FIndirect * (Glint * mix(1.8, 0.30, GlintRoughness))
      * SunRadiance * (Shadow * Occlusion);

    // The Fresnel RIM: at grazing angles every surface is a mirror, and without it a matte panel has a
    // flat edge against the sky -- the clearest "not a photograph" tell on a wall. `pow(1 - NdotV, 5)` is
    // Schlick's shape, i.e. the BRDF's own Fresnel at the silhouette.
    const float RimFresnel = pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);
    const vec3  RimTerm = mix(GroundRadiance, SkyRadiance, Hemisphere)
      * (RimFresnel * (0.30 + 0.70 * Metalness) * 0.60) * AmbientOcclusion;

    const vec3 AmbientTerm = (KDIndirect * BaseLinear * DiffuseIbl + FIndirect * SpecularIbl)
      * AmbientOcclusion * (1.0 + AmbientLift);

    Linear = DirectTerm + AmbientTerm + GlintTerm + RimTerm;
    // Debug split: the sun's two lobes (BRDF + its own image in the reflection) are the direct budget; the
    // ambient / probe / rim terms are the indirect one.
    DebugDirectLighting   = DirectTerm + GlintTerm;
    DebugIndirectLighting = AmbientTerm + RimTerm;
  }

