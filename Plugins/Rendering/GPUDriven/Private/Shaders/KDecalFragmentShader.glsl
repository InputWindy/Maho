
layout(location = 0) flat in uint vDecalIndex;
layout(location = 0) out vec4 oColor;

layout(set = 0, binding = 4) uniform sampler2D uSceneDepth;
#ifdef GD_DECAL_CSM_SHADOW
layout(set = 0, binding = 5) uniform sampler2D uDecalShadowAtlas;

// -- The cascade block: GENERATED, not hand-written -------------------------------------------------
//
// The SAME `Shaders/Blocks/Shadow.block` the opaque stage uses: 4 light matrices, 4 split distances and
// the scalars, spliced here by `BuildDecalFragmentSource` at the position this declaration has always
// occupied. This stage used to carry its own hand-written copy of the 336 B ABI (`DecalShadowBlock`,
// spelled like the other one but declared separately); a second copy is a second source of truth, so the
// generated text replaced it instead of being re-spelled.
//@MAHO_UBO_BLOCK@
#endif

// The environment block (`FGPUDrivenEnvironmentBlock`) is NOT declared here any more: `Shaders/Blocks/
// Environment.block` is its single source of truth, and `BuildDecalFragmentSource` splices the generated
// `Detail::KEnvBlockGlsl` (full std140 declaration, every member `layout(offset = N)`) immediately before
// this literal -- the SAME text the opaque stage splices before its own body.
//
// This stage used to carry a hand-written TRUNCATED copy of it (ending at `uSdfTuning`, with `Misc` spelled
// `uMisc`), bound with `VK_WHOLE_SIZE` over the very buffer `ViewEnvironmentBlock` publishes. A prefix of a
// layout is still a second layout: any field inserted before `uSdfTuning` moved this copy without moving the
// other one, and nothing would have caught it. Declaring the full block against the same buffer is legal
// (the bound range is the whole block) and leaves exactly one declaration for both stages.

layout(set = 1, binding = 0) uniform sampler2D uAlbedo[];

// The cascade shadow factor: the SAME cascade-selection rule the opaque fragment stage uses (a projected
// containment test, not a view-distance ladder), reduced to a 4-tap disc because a decal is a flat patch
// whose penumbra nobody resolves any finer.
float DecalShadowFactor(vec3 World, vec3 Normal)
{
#ifdef GD_DECAL_CSM_SHADOW
  const int Count = int(uShadow.uShadowParams.x);
  if (Count <= 0)
  {
    return 1.0;
  }
  const vec3 N = normalize(Normal);
  for (int Index = 0; Index < 4; ++Index)
  {
    if (Index >= Count)
    {
      break;
    }
    const vec3  LightAxis = normalize(uShadow.uShadowViewProj[Index][2].xyz);
    const float Offset    = (0.02 + 0.03 * float(Index)) * (1.0 + 1.5 * (1.0 - abs(dot(N, LightAxis))));
    const vec4  Clip      = uShadow.uShadowViewProj[Index] * vec4(World + N * Offset, 1.0);
    if (Clip.w <= 1.0e-5)
    {
      continue;
    }
    const vec3 Ndc = Clip.xyz / Clip.w;
    if (!(abs(Ndc.x) <= 0.97 && abs(Ndc.y) <= 0.97 && Ndc.z >= 0.0 && Ndc.z <= 1.0))
    {
      continue;
    }
    const vec2  Local = Ndc.xy * 0.5 + 0.5;
    const vec2  Tile  = vec2(float(Index & 1), float((Index >> 1) & 1));
    const vec2  Base  = (Tile + Local) * 0.5;
    const float Texel = 1.0 / max(float(textureSize(uDecalShadowAtlas, 0).x), 1.0);
    const vec2  QuadMin = Tile * 0.5 + vec2(Texel * 0.5);
    const vec2  QuadMax = (Tile + vec2(1.0)) * 0.5 - vec2(Texel * 0.5);
    const vec2  Offsets[4] = vec2[4](vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(0.0, 1.0), vec2(0.6, 0.6));
    float Lit = 0.0;
    for (int Tap = 0; Tap < 4; ++Tap)
    {
      const vec2  Uv       = clamp(Base + Offsets[Tap] * Texel, QuadMin, QuadMax);
      const float TapDepth = texture(uDecalShadowAtlas, Uv).r;
      Lit += (Ndc.z <= TapDepth + 2.0e-4) ? 1.0 : 0.0;
    }
    Lit /= 4.0;
    const float Slope = clamp(abs(dot(N, LightAxis)) * 1.25 + 0.25, 0.0, 1.0);
    return mix(1.0, Lit * Slope + (1.0 - Slope), clamp(uShadow.uShadowParams.z, 0.0, 1.0));
  }
  return 1.0;
#else
  return 1.0;
#endif
}

// The unit vector TOWARDS the sun, read out of the cascade block instead of a constant (see step 7).
vec3 DecalSunDirection()
{
#ifdef GD_DECAL_CSM_SHADOW
  if (int(uShadow.uShadowParams.x) > 0)
  {
    return normalize(uShadow.uShadowViewProj[0][2].xyz);
  }
#endif
  return vec3(0.0, 1.0, 0.0);
}

// The reflection probes' DIFFUSE radiance at a surface point -- the EXACT estimator the opaque stage adds to
// `DiffuseIbl` at weight 1 (`GDIndirectAmbient` + `GDReflectionProbeRadiance(uEnv..., N, ...)`), restated here
// because a decal cannot call the opaque stage's function: `BuildDecalFragmentSource` concatenates the decal
// blocks only, and pulling the whole opaque fragment body in would drag the GI/VSM bindings the decal
// pipeline does not own.
//
// WHY IT IS NEEDED AT ALL: the hemisphere term is a SKY model (`GDSkyVisibility(Shadow)` collapses to 0 under
// a roof), so inside the converted factory hall a decal's ambient would be the ground-bounce constant alone
// while the floor around it is lit by 40 baked room captures. The probe rows ride the SAME environment block,
// so this costs no descriptor and no new binding, and the weights below are copied verbatim -- a decal and the
// floor it lies on must not disagree about how bright the hall is.
vec3 DecalProbeDiffuse(vec3 WorldPos, vec3 N, out float OutCoverage)
{
  OutCoverage = 0.0;
  const uint Count = uint(max(uEnv.uProbeMisc.x, 0.0));
  if (Count == 0u)
  {
    return vec3(0.0);
  }
  // A diffuse lobe is roughness 1 in the band blend: the widest seam, so the probe's own up/horizon/down rows
  // are averaged by the surface's normal instead of by a mirror vector.
  const float Seam = max(0.02, 0.10 + 0.55);
  const float SkyBlend    = smoothstep(-Seam, Seam, N.y);
  const float HorizonBand = 1.0 - smoothstep(0.0, Seam * 2.0, abs(N.y));
  vec3  Accum      = vec3(0.0);
  float WeightSum  = 0.0;
  float PeakWeight = 0.0;
  for (uint Index = 0u; Index < 48u; ++Index)
  {
    if (Index >= Count)
    {
      break;
    }
    const int  Base       = int(Index) * 4;
    const vec4 PositionRadius = uEnv.uProbes[Base + 0];
    const float InvRadius = PositionRadius.w;
    float Weight = 1.0;
    if (InvRadius > 0.0)
    {
      const float Radial = clamp(1.0 - length(WorldPos - PositionRadius.xyz) * InvRadius, 0.0, 1.0);
      Weight = Radial * Radial;
    }
    if (!(Weight > 0.0))
    {
      continue;
    }
    const float Brightness = max(uEnv.uProbes[Base + 1].w, 0.0);
    if (!(Brightness > 0.0))
    {
      continue;
    }
    const vec3 Mirror = mix(uEnv.uProbes[Base + 3].rgb, uEnv.uProbes[Base + 1].rgb, SkyBlend);
    const vec3 Bands  = mix(Mirror, uEnv.uProbes[Base + 2].rgb, HorizonBand * 0.45);
    const float W = Weight * Brightness;
    Accum      += Bands * W;
    WeightSum  += W;
    PeakWeight  = max(PeakWeight, Weight);
  }
  if (!(WeightSum > 0.0))
  {
    return vec3(0.0);
  }
  OutCoverage = clamp(PeakWeight, 0.0, 1.0);
  return Accum / WeightSum;
}
