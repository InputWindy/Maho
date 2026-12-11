
#ifdef GD_CLUSTERED_LIGHTS
  // -- The LOCAL point / spot lights, from the shared record 
  //
  // `0` (DefaultLit) / `2` (foliage) / `3` (water) / `4` (glass) shade a local light with the same GGX lobe
  // the sun uses; `1` (StylizedToon) uses UE's five-tier banded falloff instead, so a torch reads as a hard
  // stylised pool of warm light; `5` (Unlit) is skipped because an unlit surface takes no light.
  //
  // Gap #1 / 1.1: this predicate said `!= 3u` when `3` meant Unlit. After the ordinal alignment `5` is the
  // unlit model, so the same test has to name `5u` -- leaving it at `3u` would have made WATER skip every
  // local light (a lamp-lit pool goes black) and would have lit every UNLIT surface with the whole cluster
  // table (a neon sign picks up the street's bounce).
  if (uEnv.uEnvMisc.x > 0.5 && Mat.ShadingModel != 5u)
  {
    const bool bBanded = (Mat.ShadingModel == 1u);
    const uint LiveLights = uint(max(uEnv.uEnvMisc.y, 0.0));
    // W0.1: prefer the FROXEL grid. The cull kernel bins the very same light table this pass would walk, so
    // a grid-ready frame shades exactly the lights that reach this pixel's cell -- `O(cell count)`, and the
    // grid holds all `KMaxClusteredLightCapacity == 1024` lights, which is what removes the 96-light ceiling
    // (light 97..1024 used to be silently unshaded). A frame whose grid is not ready (no range published, an
    // empty cell, an offset outside the buffer) takes the historical bounded table loop below, unchanged.
    uint FirstWord = 0u;
    uint FroxelCount = 0u;
    // `GDFroxelLightRange` is declared on BOTH variants (a degenerate "no cell" one without the grid define),
    // so the loop below is ONE implementation and the two paths cannot drift.
    const bool bFromGrid = GDFroxelLightRange(GDFroxelIndexFromWorld(vWorld), FirstWord, FroxelCount);
    const uint IterationBound = bFromGrid ? KGDGridStride : KGDMaxLocalLightsU;
    const uint Iterations = bFromGrid ? min(FroxelCount, KGDGridStride)
                                      : min(LiveLights, KGDMaxLocalLightsU);
    // The debug view's heat map: how many lights REALLY reached this pixel, and how many the cell holds.
    uint DebugLightHits = 0u;
    for (uint Iter = 0u; Iter < IterationBound; ++Iter)
    {
      if (Iter >= Iterations)
      {
        break;
      }
      uint LightIndex = Iter;
      if (bFromGrid)
      {
        LightIndex = GDFroxelLightIndex(FirstWord, Iter);
        if (LightIndex >= LiveLights)
        {
          continue; // a stale / zeroed list slot: never read a record the table does not own
        }
      }
      const GDClusteredLight Light = uLights[LightIndex];
      // `Radiance` is the light's contribution WITHOUT its cosine; the cosine comes back in `LightNoL`,
      // which is the capsule integral's `saturate(NoL)` after `SphereHorizonCosWrap`
      // (`CapsuleLightIntegrate.ush:65-72`) -- not `max(dot(N, L), 0)`, which would throw the sphere
      // terminator away. UE hands the two to `IntegrateBxDF` separately (`:122`).
      float LightNoL = 0.0;
      vec3 Radiance = GDLocalLightRadiance(Light, vWorld, N, bBanded, LightNoL);
      if (dot(Radiance, Radiance) <= 0.0)
      {
        continue; // out of radius / behind the surface / outside the spot cone
      }
#ifdef GD_VIRTUAL_SHADOW_MAP
      // -- Wave 2A / S5 + S7: the LOCAL light's own virtual shadow factor 
      //
      // `Meta.y` bit 0 is `EClusteredLightFlags::CastShadow`, the SAME bit the froxel cull kernel reads. A
      // point light's six cube faces and a spot's single perspective face were projected and rasterised into
      // the mechanism's physical page pool this frame, so this multiplies the light's radiance by the SMRT
      // cone traced through ITS OWN projection -- which is what finally stops a ceiling lamp from lighting the
      // far side of the wall it hangs behind. A light without the bit costs one branch, and a light whose
      // projection index is 0 (the producer published no VSM entry for it) returns exactly 1.0.
      if ((Light.Meta.y & 1u) != 0u)
      {
        Radiance *= GDVsmLocalLightShadow(LightIndex, vWorld, N, Light.WorldPositionInvRadius.xyz);
        if (dot(Radiance, Radiance) <= 0.0)
        {
          continue; // fully shadowed: skip the whole BRDF
        }
      }
#endif
      const vec3  LLocal = normalize(Light.WorldPositionInvRadius.xyz - vWorld);
      const float NdotLLocal = LightNoL;
      ++DebugLightHits;
      if (bBanded)
      {
        // A toon local light keeps the material's base colour as its base, so a lantern in a stylised
        // courtyard paints the wall it reaches instead of washing it out towards white.
        const vec3 BandedLocal = Radiance * BaseLinear * (0.55 + 0.45 * NdotLLocal)
          * (0.65 + 0.35 * Hemisphere);
        Linear += BandedLocal;
        DebugDirectLighting += BandedLocal;
        continue;
      }
      // W3.2 / M07: the SAME unified lobe the sun uses (`KDEvaluateUnifiedBrdfTerms`), so a lamp and the sun
      // can no longer disagree about the surface they light. The terms already carry `* NoL`, and `NoL` is
      // the capsule integral's own cosine (`NdotLLocal`), passed beside the direction exactly like UE's
      // `IntegrateBxDF(..., Context.L, Context.Falloff, Context.NoL, ...)` (`CapsuleLightIntegrate.ush:122`).
      const KDUnifiedBrdfTerms LocalBrdf = KDEvaluateUnifiedBrdfTerms(BaseLinear, Roughness, Metalness, N, V,
        LLocal, NdotLLocal);
      const vec3 LocalContribution = (LocalBrdf.Diffuse + LocalBrdf.Specular) * Radiance;
      Linear += LocalContribution;
      DebugDirectLighting += LocalContribution;
    }
    // `x` counts the lights this pixel really shaded (a full cell is `KGDMaxLocalLightsU`), `y` the cell's
    // candidate count (`KGDGridStride` when the grid path answered), `z` the path itself: `1` = the froxel
    // grid, `0` = the bounded flat-table fallback. A black `x` under a lamp is then a light that never
    // reached the pixel, not a light that shaded it to black.
    DebugLocalLights = vec3(float(min(DebugLightHits, KGDMaxLocalLightsU))
        / float(KGDMaxLocalLightsU),
      float(min(FroxelCount, KGDGridStride)) / float(KGDGridStride), bFromGrid ? 1.0 : 0.0);
  }
#endif

  // `Unlit` already carries its emission (that IS its model); every other model adds it on top.
  // Gap #1 / 1.1: `5` is Unlit after the ordinal alignment (`3` was Unlit before, and is now `WaterOptical`
  // -- adding emission on top of a water body would double-count it and, worse, would REMOVE the emission
  // from every genuinely unlit surface).
  if (Mat.ShadingModel != 5u)
  {
    Linear += EmissiveRadiance;
  }
  // 閳光偓閳光偓 THE BLENDED SURFACES: `Translucent` / `Additive` / `PremultipliedAlpha` 閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓
  //
  // `SurfaceAlpha` (piece 3) already carries `texture alpha * Mat.BaseColor.a * vTint.a`, so a shop
  // window authored at `Opacity = 0.30` really leaves 70% of what is behind it. What a plain lerp misses
  // is the two things that make a pane read as GLASS instead of as a tinted hole:
  //
  //   1. SCHLICK FRESNEL. A dielectric reflects `0.04` of the light straight-on and up to `1.0` at
  //      grazing angles. The SAME curve therefore has to modulate the pane's OPACITY: looking through a
  //      window you see the interior, looking along the facade you see the sky. `mix(alpha, 1, F * 0.85)`
  //      keeps the authored transparency at normal incidence while the silhouette goes nearly solid,
  //      which is exactly how a real glazed wall reads.
  //   2. A REAL REFLECTION. The sky lobe plus a tight `pow(..., 64)` sun glint are added as RADIANCE, so
  //      the highlight survives the tone mapper instead of fighting the scene behind it.
  //
  // Gap #1 / 1.1: this treatment is now authored EXPLICITLY -- either by the `TranslucentGlass` SHADING
  // MODEL (which owns its own, fuller version of it in the ladder above) or, for compatibility, by the
  // historical `Translucent && Roughness < 0.35` heuristic. Both are kept: an imported level whose glass is
  // still just `blendModeType: "Translucent"` must not regress, and a material that SAYS it is glass gets
  // the physical treatment even at a high roughness. The `< 0.98` bound leaves an already-opaque
  // translucent material (a decal, a lamp lens) untouched.
  //
  // The gate is `BlendMode >= 2u`, which is exactly `Translucent | Additive | PremultipliedAlpha` given the
  // frozen `Opaque == 0 / Masked == 1` prefix: one predicate instead of three `||`s that could drift.
  const bool bBlendedSurface = (Mat.BlendMode >= 2u);
  const bool bGlassSurface   = (Mat.ShadingModel == 4u)
    || (Mat.BlendMode == 2u && Roughness < 0.35);
  float OutAlpha = SurfaceAlpha;
  if (bBlendedSurface && bGlassSurface && OutAlpha < 0.98)
  {
    const float GlassFresnel = 0.04 + 0.96 * pow(clamp(1.0 - NdotV, 0.0, 1.0), 5.0);
    const vec3  GlassReflect = SkyRadiance * 0.45
      + SunRadiance * pow(max(dot(reflect(-V, N), L), 0.0), 64.0) * 1.2;
    Linear  += GlassReflect * GlassFresnel;
    OutAlpha = clamp(mix(OutAlpha, 1.0, GlassFresnel * 0.85), 0.06, 0.98);
  }
  // A fragment the author made fully transparent (a decal's surrounding, a mask's hole inside a
  // translucent material) is DISCARDED rather than blended: a `0`-alpha blend still costs a rasterised
  // pixel and still dirties the destination it multiplies by `1.0` -- the classic dirty-edge halo.
  if (bBlendedSurface && OutAlpha < 0.01)
  {
    discard;
  }
  // LAST, and in linear radiance: the aerial perspective scatters the light the surface already emitted.
  Linear = GDApplyHeightFog(Linear, vWorld);

  // ── THE SHADER DEBUG VIEW (see `EGPUDrivenDebugViewType`) ──────────────────────────────────────
  //
  // The mode is ONE ordinal carried in `uEnv.uGroundBounce.w`, the environment block's reserved lane, so
  // switching it costs no descriptor, no UBO byte and no shader variant. `0` (`None`) takes the `else`
  // branch below, which is the SAME `oColor` statement the pre-view source had -- so a PBR frame is
  // byte-identical and the whole feature is one coherent branch on a uniform.
  //
  // The values written here are RAW (linear HDR, pre-fog for every channel except the radiance fallback):
  // a debug view is read as a measurement, so it must not be tone-mapped, exposure-scaled or fogged. The
  // reprojection happens ONCE, after `PostProcess`, exactly as it does for the shaded radiance.
  const uint DebugView = uint(uEnv.uGroundBounce.w + 0.5);
  if (DebugView != 0u)
  {
    vec3 DebugColor = Linear;
    if (DebugView == 1u)
    {
      DebugColor = BaseLinear;                                        // albedo, after every factor
    }
    else if (DebugView == 2u)
    {
      DebugColor = N * 0.5 + 0.5;                                     // world normal, `[-1,1] -> [0,1]`
    }
    else if (DebugView == 3u)
    {
      DebugColor = vec3(Roughness, Metalness, AmbientOcclusion);      // UE's ORM packing order
    }
    else if (DebugView == 4u)
    {
      DebugColor = DebugDirectLighting;                               // sun + glint + local lights
    }
    else if (DebugView == 5u)
    {
      DebugColor = DebugIndirectLighting;                             // diffuse / specular IBL + probes
    }
    else if (DebugView == 6u)
    {
      DebugColor = vec3(Shadow, SkyVisibility, 0.0);                  // R = sun, G = sky visibility
    }
    else if (DebugView == 7u)
    {
      DebugColor = EmissiveRadiance;                                  // the material's own emission
    }
    else if (DebugView == 8u)
    {
      DebugColor = DebugLocalLights;                                  // the local-light heat map
    }
    // A debug view is OPAQUE by construction: an alpha-blended fragment must not hide the very channel
    // being measured behind the surface it belongs to.
    oColor = vec4(max(DebugColor, vec3(0.0)), 1.0);
  }
  else
  {
    // The ALPHA the hardware blend consumes. `Translucent` and `Additive` publish their computed opacity (an
    // additive card uses it as its `SrcAlpha` weight), `PremultipliedAlpha` publishes the opacity of an
    // already-multiplied colour -- i.e. the SAME number. Every non-blended mode keeps the historical `vTint.a`
    // exactly, so an Opaque / Masked frame is byte-identical to the pre-Gap-#1 one.
    oColor = vec4(max(Linear, vec3(0.0)), bBlendedSurface ? OutAlpha : clamp(vTint.a, 0.0, 1.0));
  }
