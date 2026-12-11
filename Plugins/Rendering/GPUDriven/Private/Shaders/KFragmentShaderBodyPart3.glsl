
  // This branch is what makes the engine's `R16G16B16A16_SFloat` scene target actually mean something:
  //
  //   1. SURFACE  -- UV-TILED albedo / normal / ORM sampling, the `Masked` alpha clip, the sRGB transfer
  //      (applied ONCE: hardware-decoded for an `R8G8B8A8_SRGB` map, `pow(2.2)` for a `..._UNorm` one), the
  //      two-sided back-face normal flip, and the directional micro-occlusion (hemisphere + facing) that
  //      keeps a large flat quad alive.
  //   2. MODEL    -- `Mat.ShadingModel` dispatches SEVEN genuinely different shading models (the ordinals
  //                  MIRROR `Maho::EShadingModelType`, pinned by `Private/GPUDrivenMaterialBridge.h`):
  //         0 DefaultLit        physical Cook-Torrance GGX + three-band IBL (sky / horizon / ground) +
  //                             a roughness-widened sun glint + a Fresnel silhouette rim + GGX lights
  //         1 StylizedToon      banded `NdotL` ramp x CSM shadow, the material's OWN `ShadowTint` on the
  //                             dark side, a roughness-driven soft specular, UE's five-tier banded
  //                             local-light falloff
  //         2 SubsurfaceFoliage wrap diffuse + back-lit transmission (SSS) + a green environment scatter
  //         3 WaterOptical      strong Fresnel reflection over a deep absorbing body + a GGX sun glint
  //         4 TranslucentGlass  Fresnel refraction / Beer-Lambert internal absorption + a specular lobe
  //         5 Unlit             base colour + emission, NO shadow, NO diffuse falloff, NO ambient
  //         6 CustomLighting    falls back to the physical arm (its authored code is a `Material` product)
  //   3. SHADOW   -- the 9-tap Poisson PCF cascade factor modulates every LIT model; `Unlit` ignores it.
  //   4. EMISSIVE -- added in linear radiance, so a glowing surface survives the tone mapper.
  //   5. FOG      -- the analytic exponential height fog is applied LAST, in linear radiance.
  //
  // NOTHING here applies a gamma or clamps to `[0, 1]`: the value is real HDR and `PostProcess` owns the
  // single legal transfer function (AgX / ACES-fitted + sRGB).
  // -- 1. SURFACE: UV tiling, alpha clip, albedo, ORM, tangent-space normal 
  //
  // The UV TILING is applied to EVERY surface sample of this branch (albedo / alpha / normal / ORM), so a
  // material that authors `UvTiling = (4, 4)` tiles a brick wall four times without a second texture.
  // `max(..., 1e-3)` keeps a zero authored tiling from collapsing every texel onto one point.
  const vec2  TiledUV = vUV * max(Mat.SurfaceExtra.xy, vec2(1.0e-3));
  vec3  AlbedoSample = Albedo;   // the `vUV` sample the shared prologue already took
  float AlbedoAlpha  = 1.0;
#ifdef GD_BINDLESS_MATERIALS
  if (Mat.AlbedoSlot != 0xFFFFFFFFu)
  {
    const vec4 Tiled = texture(uAlbedo[nonuniformEXT(Mat.AlbedoSlot)], TiledUV);
    AlbedoSample = Tiled.rgb;
    AlbedoAlpha  = Tiled.a;
  }
#endif
  // THE SURFACE ALPHA -- the ONE alpha value every blend mode of this branch reads, and the ONE place the
  // three independent factors are multiplied:
  //   * `AlbedoAlpha`     -- the texture's own alpha (a Masked grate's baked holes, a decal's coverage, a
  //                          window pane's per-texel tint);
  //   * `Mat.BaseColor.a` -- the material's opacity factor (`FGPUDrivenMaterialDesc::BaseColor.w`);
  //   * `vTint.a`         -- the INSTANCE's opacity (`FRenderPrimitive::BaseColor.w`, i.e. the manifest's
  //                          `baseColorFactor[3]`).
  //
  // Each factor enters EXACTLY ONCE. `MeshFeature::ResolveSurfaceMaterial` publishes
  // `Desc.BaseColor = {1, 1, 1, 1}` and carries the primitive's alpha in `Template.Tint`, so a
  // `baseColorFactor[3] == 0.30` glass pane evaluates to `1.0 texture * 1.0 material * 0.30 tint == 0.30`
  // and never to `0.09`: multiplying the same authored opacity into BOTH the material and the instance is
  // the classic "every window goes nearly black" bug, and the shader cannot tell the two apart afterwards.
  const float SurfaceAlpha = clamp(AlbedoAlpha * Mat.BaseColor.a * vTint.a, 0.0, 1.0);
  // BlendMode 1 == Masked: the REAL alpha test that cuts a leaf, a grate or a lacework balustrade out of
  // an otherwise opaque quad. `discard` (not a colour multiply) so the depth write, the tile bin and every
  // later pass agree about which fragments exist at all.
  //
  // The cutoff is clamped into `[0.01, 0.99]` so a material that never authored one still cuts the fully
  // transparent texels, and one that authored `1` cannot silently delete the whole surface.
  if (Mat.BlendMode == 1u && SurfaceAlpha < clamp(Mat.SurfaceExtra.w, 0.01, 0.99))
  {
    discard;
  }

  // 閳光偓閳光偓 THE sRGB TRANSFER (Gap #1 / 1.2): applied ONCE, by whoever really applied it 閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓
  //
  // `AlbedoSample` is a RAW sampler read, so what it carries depends on the FORMAT the caller uploaded:
  //   * `R8G8B8A8_SRGB` -- the SAMPLER decoded it, the value is already linear, and `pow(2.2)` must NOT run
  //     (`pow` on top of the hardware's decode is the classic DOUBLE GAMMA: washed-out mid-tones and a
  //     crushed toe on every imported map);
  //   * `R8G8B8A8_UNorm` -- the sample is sRGB-ENCODED, so this shader decodes it exactly as it always did.
  // `Mat.Flags` bit 3 (`KMaterialFlagAlbedoSrgb`) is the producer's statement of which one it created; a
  // caller that never sets it takes the `pow(2.2)` branch, i.e. byte-identical to the pre-fix picture.
  const vec3 AlbedoLinear = ((Mat.Flags & 8u) != 0u)
    ? clamp(AlbedoSample, 0.0, 1.0)
    : pow(clamp(AlbedoSample, 0.0, 1.0), vec3(2.2));
  // `EffectiveVertexColor` (defined once, in the shading prologue) is the SLOT-DRIVEN vertex tint: the
  // identity when the material binds no tint slot (`Mat.Flags & 64u`), the interpolated `COLOR_0` otherwise.
  const vec3 BaseLinear = Mat.BaseColor.rgb * vTint.rgb * EffectiveVertexColor * AlbedoLinear;

  // The ORM map is the Unreal packing (`R` = AO, `G` = roughness, `B` = metalness), so an imported UE
  // material feeds straight in with no channel swizzle. Both scalars MULTIPLY the map, so `1.0` is the
  // pass-through value and the map alone owns the surface: the host raises them to `1.0` for a material
  // that ships a real ORM map but never authored the scalar (`FWorldPlayMode::BuildMaterials`).
  float Roughness = clamp(Mat.Roughness, 0.04, 1.0);
  float Metalness = clamp(Mat.Metalness, 0.0, 1.0);
  float Occlusion = 1.0;
#ifdef GD_BINDLESS_MATERIALS
  if ((Mat.Flags & 2u) != 0u && Mat.OrmSlot != 0xFFFFFFFFu)
  {
    const vec3 Orm = texture(uAlbedo[nonuniformEXT(Mat.OrmSlot)], TiledUV).rgb;
    Occlusion = clamp(Orm.r, 0.0, 1.0);
    Roughness = clamp(Roughness * clamp(Orm.g, 0.0, 1.0), 0.04, 1.0);
    Metalness = clamp(Metalness * clamp(Orm.b, 0.0, 1.0), 0.0, 1.0);
  }
#endif

  // The TANGENT-SPACE normal perturbation. The frame is built from the interpolated tangent when the pool
  // carries that stream and from the screen-space cotangent frame otherwise, which is why a normal map on an
  // imported tangent-less mesh is still correct instead of silently ignored.
#ifdef GD_BINDLESS_MATERIALS
  if ((Mat.Flags & 1u) != 0u && Mat.NormalSlot != 0xFFFFFFFFu)
  {
#ifdef GD_VERTEX_TANGENT
    const vec3 TangentAxis = normalize(vTangent.xyz - N * dot(N, vTangent.xyz));
    const vec3 BitangentAxis = cross(N, TangentAxis) * ((vTangent.w >= 0.0) ? 1.0 : -1.0);
    const mat3 TangentFrame = mat3(TangentAxis, BitangentAxis, N);
#else
    const mat3 TangentFrame = GDBuildTangentFrame(N, vWorld, TiledUV);
#endif
    const vec3 SampledNormal = texture(uAlbedo[nonuniformEXT(Mat.NormalSlot)], TiledUV).xyz * 2.0 - 1.0;
    const vec3 Perturbed = TangentFrame * SampledNormal;
    // A degenerate sample (a flat 0,0,0 texel, an unbound mip) must never produce a NaN normal: the
    // geometric one is the safe answer and the `dot > 0` test is the cheapest way to say so.
    if (dot(Perturbed, Perturbed) > 1.0e-8)
    {
      N = normalize(Perturbed);
    }
  }
#endif

  // -- W3-R3 / P1: SPECULAR AA (screen-space normal variance) 
  //
  // A normal-mapped surface really covers a FOOTPRINT of normals per pixel, and the GGX lobe built from the
  // CENTRE normal ignores it. Where the map's frequency approaches the pixel rate -- a painted concrete
  // pillar 4 m away, a concrete floor running to the horizon in perspective -- the highlight aliases into a
  // shimmer of hot pixels: the "grain" on the yellow column and the broken glitter on the floor. Widening the
  // lobe by the variance the footprint covers is the standard fix (Kaplanyan 2016's stable fit; UE's own
  // `NormalCurvatureToRoughness`, `MaterialTemplate.ush:4113`):
  //
  //     alpha' = sqrt(alpha^2 + variance),   variance = 1/4 * (|dNdx|^2 + |dNdy|^2)
  //
  // The variance is CLAMPED at `0.25` (i.e. at most `+0.5` roughness) because a silhouette edge has a huge
  // `dFdx(N)` by construction, and an unclamped term would turn every car body's rim into matte plastic.
  {
    const vec3  Ndx      = dFdx(N);
    const vec3  Ndy      = dFdy(N);
    const float Variance = min(0.25 * (dot(Ndx, Ndx) + dot(Ndy, Ndy)), 0.25);
    Roughness = clamp(sqrt(Roughness * Roughness + Variance), 0.04, 1.0);
  }

  // 閳光偓閳光偓 1B. EMISSION: the authored factor, or the EMISSIVE MAP when the material owns one 閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓
  //
  // F3 / 3A-3. The pre-F3 branch emitted `Mat.Emissive.rgb * Mat.Emissive.a` and nothing else, which is
  // why 62 of the imported level's materials (1828 of its 8717 instances) were dark: their brightness lives
  // ENTIRELY in the emissive texture and 42 of them author `emissiveFactor == [0,0,0]`, so "factor only"
  // emits exactly nothing. The map is sampled with the SAME `TiledUV` as every other surface channel, and
  // the two factors are:
  //   * `Mat.Emissive.a`      -- the intensity (`emissiveIntensity`, default 1) and ALWAYS applied;
  //   * `Mat.Emissive.rgb`    -- a TINT, applied only when it is non-zero: a zero factor means "the map IS
  //                              the colour", not "multiply the map by black".
  // The gate is the SAME defensive pair the normal / ORM samples use (flag bit AND a live slot): a material
  // with the bit but no slot, or a device without descriptor indexing, emits the factor exactly as before.
  vec3 EmissiveRadiance = Mat.Emissive.rgb * Mat.Emissive.a;
#ifdef GD_BINDLESS_MATERIALS
  if ((Mat.Flags & 4u) != 0u && Mat.EmissiveExtra.x != 0xFFFFFFFFu)
  {
    // The same DOUBLE-GAMMA rule as the albedo sample above, on flag bit 4: a `R8G8B8A8_SRGB` emissive map
    // arrives already decoded and must not be decoded again, or every sign in the level glows a stop and a
    // half too dark at 50 % grey.
    const vec3 EmissiveRaw = clamp(
      texture(uAlbedo[nonuniformEXT(Mat.EmissiveExtra.x)], TiledUV).rgb, 0.0, 1.0);
    const vec3 EmissiveSample = ((Mat.Flags & 16u) != 0u) ? EmissiveRaw : pow(EmissiveRaw, vec3(2.2));
    const vec3 EmissiveTint = (dot(Mat.Emissive.rgb, Mat.Emissive.rgb) > 1.0e-6)
      ? Mat.Emissive.rgb : vec3(1.0);
    EmissiveRadiance = EmissiveSample * EmissiveTint * Mat.Emissive.a;
  }
#endif

  const vec3  V = normalize(pc.uCameraPos.xyz - vWorld);
