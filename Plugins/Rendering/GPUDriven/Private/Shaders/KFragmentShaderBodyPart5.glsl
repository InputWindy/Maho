
#else
  // -- PHYSICAL LINEAR HDR without an environment block (the pre-3A linear path) 
  //
  // Kept verbatim so a caller that publishes `bLinearOutput` on a build that did not emit
  // `GD_ENVIRONMENT` still gets EXACTLY the pixels it always got (a fixed physical hemisphere, no fog, no
  // local lights). This is a compile-time fallback, never a runtime branch.
  vec3 AlbedoLinear = Albedo;
#ifdef GD_BINDLESS_MATERIALS
  AlbedoLinear = pow(clamp(Albedo, 0.0, 1.0), vec3(2.2));
#endif
  vec3 LinearAlbedo = Mat.BaseColor.rgb * vTint.rgb * EffectiveVertexColor * AlbedoLinear;
  const float Shadow = GDShadowFactor(vWorld, N);
  const float AmbientLift = GDShadowAmbientLift();
  const vec3 GroundSky = mix(vec3(0.10, 0.09, 0.075), vec3(0.12, 0.14, 0.18), N.y * 0.5 + 0.5);
  const vec3 Direct   = LinearAlbedo * (NdotL * Shadow) * (1.0 - 0.5 * AmbientLift);
  const vec3 Ambient  = LinearAlbedo * GroundSky * (1.0 + AmbientLift);
  const vec3 Linear   = Direct + Ambient + Mat.Emissive.rgb * Mat.Emissive.a;
  oColor = vec4(max(Linear, vec3(0.0)), clamp(vTint.a, 0.0, 1.0));
#endif
#else
  // The legacy `[0, 1]`-encoded path. It honours the cascade atlas too (`Shadow == 1` when none is
  // published, so a caller that never asks for shadows is bit-identical), but keeps its exact formula,
  // gamma and clamp: every existing demo is graded on these pixels.
  const float Shadow = GDShadowFactor(vWorld, N);
  const vec3 Linear = Mat.BaseColor.rgb * Albedo * vTint.rgb * EffectiveVertexColor
                    * (0.22 + 0.78 * NdotL * Shadow)
                    + Mat.Emissive.rgb * Mat.Emissive.a;
  oColor = vec4(pow(clamp(Linear, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2)), clamp(vTint.a, 0.0, 1.0));
#endif
}
