
  // 8) W3-R3: THE LOCAL LIGHTS. A decal is a surface like any other, so a floor stain 3 m under a ceiling
  //    lamp must be lit by that lamp. Without this arm every indoor decal was shaded by the sun (which does
  //    not reach it) plus the hemisphere, i.e. a near-black smudge -- the "the decals are STILL missing"
  //    report that survives even a correct projection. `uEnv.uEnvMisc.y` is the frame's live light count, so
  //    the loop is bounded by the real table like the opaque one is.
  //
  //    THE `#ifdef` IS NOT OPTIONAL. `uDecalLights` (Set 0 storage slot 1, `binding = 13`) is DECLARED only
  //    by the `GD_DECAL_LOCAL_LIGHTS` variant, exactly like the declaration block at the top of this stage,
  //    because a declared-but-unbound descriptor and a bound-but-undeclared one are both validation errors.
  //    This arm therefore has to be compiled OUT of the other variants. The round-3 revision opened the
  //    block unconditionally and closed it with a bare `#endif` at the end: the preprocessor reported an
  //    unmatched `#endif` and ALL FOUR variants failed to compile, so `EnsureDecalPipeline` returned
  //    `false` for every colour format and 1 704 decals were skipped for 25 frames without drawing one
  //    pixel. Keeping the guard pair around the WHOLE arm (declaration and use in the same file section) is
  //    what makes that class of defect unrepresentable.
#ifdef GD_DECAL_LOCAL_LIGHTS
  {
    const uint LiveLights = uint(max(uEnv.uEnvMisc.y, 0.0));
    // `256`: the factory publishes 256 active local lights, and a 64-light bound silently dropped the
    // ceiling lamps of every bay past the fourth. The table itself holds `KMaxClusteredLightCapacity`
    // (1024) records and `uEnv.uEnvMisc.y` is the live count, so this is a real bound, not an invented one.
    const uint KGDDecalMaxLights = 256u;
    for (uint Index = 0u; Index < KGDDecalMaxLights; ++Index)
    {
      if (Index >= LiveLights)
      {
        break;
      }
      const DecalLight Light = uDecalLights[Index];
      const uint LightType = Light.Meta.x;
      if (LightType > 2u)
      {
        continue;
      }
      const vec3  ToLight   = Light.WorldPositionInvRadius.xyz - WorldPos;
      const float InvRadius = Light.WorldPositionInvRadius.w;
      if (InvRadius > 0.0 && dot(ToLight, ToLight) * InvRadius * InvRadius >= 1.0)
      {
        continue;
      }
      const float Distance = length(ToLight);
      if (InvRadius > 0.0 && Distance * InvRadius >= 1.0)
      {
        continue;
      }
      const vec3  L = (Distance > 1.0e-5) ? (ToLight / Distance) : vec3(0.0, 1.0, 0.0);
      float Cone = 1.0;
      if (LightType == 2u)
      {
        const vec3  Axis     = normalize(Light.DirectionCosOuter.xyz);
        const float CosAngle = dot(-L, Axis);
        Cone = clamp((CosAngle - Light.DirectionCosOuter.w) * uintBitsToFloat(Light.Meta.z), 0.0, 1.0);
        Cone *= Cone;
        if (Cone <= 0.0)
        {
          continue;
        }
      }
      // The UNIQUE distance falloff of a non-rect local light -- `IntegrateLight` /
      // `CreateCapsuleIntegrateContext` (`CapsuleLightIntegrate.ush:14-35` / `:51-73`) -- evaluated against
      // the record's own emitting shape. For a point light that is `1 / (d^2 + 1)` (`:28`, with
      // `Capsule.DistBiasSqr = 1` at `DeferredLightingCommon.ush:320`), NOT `1 / (d^2 + SourceRadius^2)`:
      // the authored radius never enters the denominator, it only widens the terminator (`:65-70`), so a
      // lamp's delivered energy does not drift when the level changes its fixture size. This arm reads the
      // SAME `Meta.w` the opaque arm and both CPU oracles read.
      float Attenuation = 0.0;
      float LightNoL = 0.0;
      GDCapsuleTerms(N, ToLight, KGDCapsuleLength, Light.DirectionCosOuter.xyz,
        uintBitsToFloat(Light.Meta.w), Attenuation, LightNoL);
      if (!(LightNoL > 0.0))
      {
        // `NoL = saturate(NoL)` (`CapsuleLightIntegrate.ush:72`) -- the pre-port back-face reject, written
        // against the CAPSULE's cosine so a sized emitter still wraps past its own terminator.
        continue;
      }
      if (InvRadius > 0.0)
      {
        const float Ratio = clamp(1.0 - pow(Distance * InvRadius, 4.0), 0.0, 1.0);
        Attenuation *= Ratio * Ratio;
      }
      DirectLight += Light.ColorFalloff.rgb * (Attenuation * Cone * LightNoL);
    }
  }
#endif
  // THE `1 / pi` NORMALISATION, and it applies to `DirectLight` ONLY (see step 7).
  //
  // The direct half of the sum below is RADIANCE (`Li * attenuation * NdotL`) with no BRDF factor, so it needs
  // the Lambertian `1 / pi` -- without it every decal was exactly `pi` times too bright, which is what a
  // puddle looked like once the projection axis was finally correct and it drew at all: a pure-white blob
  // instead of a wet grey patch.
  //
  // The AMBIENT half must NOT carry it. The opaque stage's own ambient is `KDIndirect * BaseLinear *
  // DiffuseIbl`, and `DiffuseIbl` (the hemisphere gradient, the surface-cache cards and the reflection
  // probes) is ALREADY an irradiance/pi -> radiance quantity. The round-4 revision multiplied the summed
  // `Lighting` by `KGDDecalInvPi`, which darkened every decal's ambient by `1 / pi = 0.3183` -- a 1.65 EV
  // deficit against the very floor the decal lies on, and precisely what "the markings are still barely
  // visible" looks like in an interior. Direct: `1 / pi`, once. Ambient: the floor's own units, unchanged.
#ifdef GD_DECAL_DEBUG_STAGE
#if GD_DECAL_DEBUG_STAGE == 7
  oColor = vec4(min(Albedo.rgb * 8.0, vec3(1.0)), 1.0);
  return;
#endif
#endif
  const float KGDDecalInvPi = 0.3183098861837907;
  const vec3  Lighting = Ambient + DirectLight * KGDDecalInvPi;
#ifdef GD_DECAL_DEBUG_STAGE
#if GD_DECAL_DEBUG_STAGE == 8
  oColor = vec4(min(Lighting * 8.0, vec3(1.0)), 1.0);
  return;
#endif
#endif
#ifdef GD_DECAL_MODULATE
  // ── UE `BLEND_Modulate`, bit for bit ────────────────────────────────────────────────────────────────
  //
  // A modulating decal (`M_DecalMap_Puddles`) is an ABSORPTION, not a colour: its authored
  // `Color = 0.7` means "multiply whatever is behind me by 0.7", and its alpha texture is the
  // COVERAGE of that absorption (a puddle edge is 0, the middle is 1). The pipeline for this variant
  // is `DstColor / Zero` (`ERHIBlendModeType::Modulate`), so `oColor` here is the MULTIPLIER:
  //   * `Opacity == 0`  -> `mix(1, Albedo, 0) == 1` -> `dst * 1`  -> the pixel is untouched;
  //   * `Opacity == 1`  -> `mix(1, Albedo, 1) == Albedo.rgb` (0.7) -> the floor is 30 % darker.
  // The lighting is deliberately NOT applied: UE's modulate blend multiplies the frame by the material's
  // emissive/colour term, and adding a sun + ambient radiance here would multiply the floor by a value
  // that can exceed 1 and brighten it -- the exact "the puddle turned the floor into snow" defect. The
  // `1.0` alpha is equally deliberate: this decal owns no destination-alpha write (see the PSO state).
  oColor = vec4(mix(vec3(1.0), Albedo.rgb, Opacity), 1.0);
#else
  oColor = vec4(Albedo.rgb * max(Lighting, vec3(0.0)), Opacity);
#endif
}
