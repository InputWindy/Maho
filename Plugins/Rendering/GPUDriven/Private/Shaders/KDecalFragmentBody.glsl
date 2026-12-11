
void main()
{
  const DecalGpu Decal = uDecals[vDecalIndex];
#ifdef GD_DECAL_DEBUG_STAGE
  // ── THE STAGE PROBE, and the reason it exists ─────────────────────────────────────────────────────
  //
  // A depth-projected decal stage can discard a pixel at FIVE different points, and every one of them
  // produces the identical symptom on screen: the marking is simply not there. `MAHO_DECAL_DEBUG_STAGE=<N>`
  // turns the stage into a cumulative probe, so a capture says WHICH test is throwing the pixels away
  // instead of guessing between "the proxy covers nothing" and "the proxy covers everything and the
  // fragment stage is discarding":
  //
  //   1  opaque magenta, before ANY read or discard      -> the OBB proxy's screen coverage
  //   2  grey = the sampled Reverse-Z depth              -> `uSceneDepth` is bound and readable
  //   3  green, after the box containment test           -> `WorldToLocal` + `HalfExtent` agree
  //   4  yellow, after the rim / side-wall fade          -> the edge planes admit the pixel
  //   5  cyan, after the opacity test                    -> the albedo's alpha is non-zero
  //
  // Development only: the block is compiled in ONLY when the variable is set, and it is read once per
  // assembled source, so a shipping build cannot enter it.
#if GD_DECAL_DEBUG_STAGE == 1
  oColor = vec4(1.0, 0.0, 1.0, 1.0);
  return;
#endif
#endif

  // 1) The covered pixel's world position, rebuilt from THIS frame's Reverse-Z depth.
  const ivec2 Size = textureSize(uSceneDepth, 0);
  const vec2  Uv   = gl_FragCoord.xy / vec2(max(Size.x, 1), max(Size.y, 1));
  const float RawDepth = texture(uSceneDepth, Uv).r;
#ifdef GD_DECAL_DEBUG_STAGE
#if GD_DECAL_DEBUG_STAGE == 2
  oColor = vec4(vec3(RawDepth), 1.0);
  return;
#endif
#endif
  if (!(RawDepth > 0.0))
  {
    discard; // Reverse-Z: 0 is the far plane, i.e. the sky -- a decal has no surface to lie on
  }
  const vec4 WorldH = pc.InvViewProj * vec4(Uv * 2.0 - 1.0, RawDepth, 1.0);
  if (!(abs(WorldH.w) > 1.0e-9))
  {
    discard;
  }
  const vec3 WorldPos = WorldH.xyz / WorldH.w;

  // 2) Into the box's local space; a pixel outside the authored volume does not belong to this decal.
  const vec3 HalfExtent = max(Decal.HalfExtentSort.xyz, vec3(1.0e-5));
  const vec3 LocalPos   = (Decal.WorldToLocal * vec4(WorldPos, 1.0)).xyz;
  const vec3 AbsLocal   = abs(LocalPos);
#ifdef GD_DECAL_DEBUG_STAGE
#if GD_DECAL_DEBUG_STAGE == 3
  oColor = vec4(vec3(0.0, 1.0, 0.0), 1.0);
  return;
#endif
#endif
  if (AbsLocal.x > HalfExtent.x || AbsLocal.y > HalfExtent.y || AbsLocal.z > HalfExtent.z)
  {
    discard;
  }

  // 3) The geometric surface normal, from the screen-space derivatives of the reconstructed position --
  //    the decal pass owns no G-buffer, so this IS the normal it has. The sign is chosen to agree with the
  //    box's projection axis: a volume decal shades whichever side of the surface faces OUT of the box.
  //
  //    THE PROJECTION AXIS IS LOCAL `Z` (`LocalToWorld[2]`), and the projection PLANE is local `(X, Y)`.
  //    This is the statement the previous revision got wrong: it used the UE-local `X` role
  //    (`LocalToWorld[0]`), but the converter's axis permutation (`(x, y, z) -> (y, z, x)`, applied to the
  //    rotation AND to `DecalSize` alike) moves the UE depth axis onto Maho's `Z`. For a floor decal
  //    (`rotationEuler == {-1.571, 0, 0}`, its local `Z` pointing straight at the floor) `LocalToWorld[0]`
  //    is a HORIZONTAL axis, so `|dot(GeoNormal, ProjAxis)|` was `0`, `SideFade` collapsed to `0` and the
  //    rim test below `discard`-ed every oil stain, puddle, safety marking and floor line in the level.
  const vec3  GeoNormal = normalize(cross(dFdx(WorldPos), dFdy(WorldPos)));
  const vec3  ProjAxis  = normalize(Decal.LocalToWorld[2].xyz);
  const vec3  N         = (dot(GeoNormal, ProjAxis) < 0.0) ? -GeoNormal : GeoNormal;

  // 4) The rim fades. `xy` is the projection plane's border, `z` the depth border; and a surface that is
  //    nearly PARALLEL to the projection axis would smear its whole texel column over one pixel, so it is
  //    faded by `|dot(N, ProjAxis)|` -- exactly the side-wall artefact a box projection is famous for.
  //
  //    `0.97 .. 1.0` on the PLANE, not `0.90 .. 1.0`: a decal's authored extent is its whole image, so a 10 %
  //    border fade eats a tenth of every sign, and a `MI_Signs01_12` warning plate loses the yellow/black
  //    frame that IS its content. Two classes of decal are hit hardest and both are load-bearing here:
  //      * a bordered plate (the yellow-black triangle on the right-hand column), whose border is exactly
  //        the outermost ~8 % of its UV square;
  //      * a floor line (`MI_DecalLine17`) whose segments are authored END TO END, so two neighbours meet at
  //        `|Local.x| == HalfExtent.x` -- the previous 10 % fade put a soft gap at every joint.
  //    The DEPTH border keeps a genuine fade (`0.85 .. 1.0`): it is the "the surface left the box" term, not
  //    part of the image, and a hard cut there would draw a visible seam where a decal box ends.
  const vec2  EdgePlane = 1.0 - smoothstep(vec2(0.97), vec2(1.0), AbsLocal.xy / HalfExtent.xy);
  const float EdgeDepth = 1.0 - smoothstep(0.85, 1.0, AbsLocal.z / HalfExtent.z);
  const float Facing   = abs(dot(GeoNormal, ProjAxis));
  const float SideFade = smoothstep(0.15, 0.55, Facing);
  const float Rim      = EdgePlane.x * EdgePlane.y * EdgeDepth * SideFade;
#ifdef GD_DECAL_DEBUG_STAGE
#if GD_DECAL_DEBUG_STAGE == 4
  oColor = vec4(vec3(1.0, 1.0, 0.0), 1.0);
  return;
#endif
#endif
  if (Rim <= 0.0)
  {
    discard;
  }

  // 5) The decal UV, and WHY THE AXES ARE SWAPPED -- the derivation against UE 5.6's own source, because
  //    "the sign reads sideways" is the kind of defect that is invisible to every assertion except this one.
  //
  //    UE 5.6 `Engine/Shaders/Private/DeferredDecal.usf:157-163` is the authority:
  //        float3 DecalVector = OSPosition * 0.5f + 0.5f;
  //        // Swizzle so that DecalVector.xy are perpendicular to the projection direction
  //        float3 SwizzlePos  = DecalVector.zyx;
  //        float2 DecalUVs    = SwizzlePos.xy;      // U = UE-local Z, V = UE-local Y!
  //    i.e. `u = 0.5 + LocalUE.z / (2 * SizeUE.z)` and `v = 0.5 + LocalUE.y / (2 * SizeUE.y)`. The previous
  //    revision read UE's OLDER `float2(0.5, -0.5) * yz` convention, which produced `U = LocalUE.y` and
  //    `V = 0.5 - LocalUE.z`: both axes were wrong (a 90 degree ROLL plus a V flip), which is exactly the
  //    "the warning triangle points sideways" report on every wall sign of the converted factory.
  //
  //    The converter's permutation is `positionToMaho(ue) = (ue.y, ue.z, -ue.x)`, applied to the ROTATION
  //    and to `DecalSize` alike, so `LocalMaho = (ue.y, ue.z, -ue.x)` and `SizeMaho = (SizeUE.y,
  //    SizeUE.z, SizeUE.x)`. Substituting:
  //        LocalUE.z == LocalMaho.y  and  SizeUE.z == HalfExtent.y   ->  U axis is Maho-local Y
  //        LocalUE.y == LocalMaho.x  and  SizeUE.y == HalfExtent.x   ->  V axis is Maho-local X
  //    which is exactly the two expressions below. NO Euler-angle fix is needed: for the right-hand
  //    column's `MI_Signs01_12` (`rotationEuler = [0, 0, -90deg]`) the Maho-local `+Y` points at world
  //    `+X` (screen RIGHT) and the local `+X` points at world `-Y` (screen DOWN), so `U` runs left to
  //    right `0 -> 1` and `V` runs top to bottom `0 -> 1` -- UE 5.6's real orientation, unmirrored and
  //    upright. The depth axis is Maho-local `Z` (`ProjAxis = LocalToWorld[2]`), unchanged by the swap.
  //
  //    The two `UvRect` mirror terms the importer folds in (a negative `zw` = a mirrored SAMPLE of the
  //    same cell) are what keeps this a bijection when a component was authored with a negative scale;
  //    they never move the cell, only which end of it `Uv = 0` addresses. Because `U` now samples the
  //    Maho-local `Y` axis and `V` the `X` axis, the importer's mirror compensation is keyed the same way
  //    (`MirrorU` <- `ScaleY`, `MirrorV` <- `ScaleX`; see `WorldEnvironment.cpp`).
  //
  //    NO V FLIP. UE's V is already "0 at the top" relative to the decal image because the sampled
  //    texture's own row order is top-down, and the `+0.5` (not `0.5 - ...`) above is what preserves it.
  const vec2 DecalUv = vec2(LocalPos.y / (2.0 * HalfExtent.y) + 0.5,
                            LocalPos.x / (2.0 * HalfExtent.x) + 0.5);
  const vec2 AtlasUv = Decal.UvRect.xy + DecalUv * Decal.UvRect.zw;

  // 6) The albedo (alpha = opacity), through the SAME bindless table the materials sample.
  vec4 Albedo = Decal.BaseColor;
  const uint AlbedoSlot = Decal.Meta.x;
  if (AlbedoSlot != 0xFFFFFFFFu)
  {
    vec4 Texel = texture(uAlbedo[nonuniformEXT(AlbedoSlot)], AtlasUv);
    if ((Decal.Meta.y & 1u) == 0u)
    {
      Texel.rgb = pow(max(Texel.rgb, vec3(0.0)), vec3(2.2)); // a UNORM upload needs the manual decode
    }
    Albedo *= Texel;
  }
#ifdef GD_DECAL_DEBUG_STAGE
#if GD_DECAL_DEBUG_STAGE == 6
  oColor = vec4(vec3(Albedo.a), 1.0);
  return;
#endif
#endif
  // `OpacityLevel` is UE's decal STRENGTH (`MI_Decal_DirtStains1 = 1.3`, `MI_Decal_FloorTraces1 = 2.0`):
  // a multiplier on the authored coverage, not an alpha of its own.
  const float OpacityScale = max(Decal.OpacityMisc.x, 0.0);
  const float Opacity = clamp(Albedo.a * OpacityScale, 0.0, 1.0) * Rim;
#ifdef GD_DECAL_DEBUG_STAGE
#if GD_DECAL_DEBUG_STAGE == 5
  oColor = vec4(vec3(0.0, 1.0, 1.0), 1.0);
  return;
#endif
#endif
  if (Opacity <= 0.0)
  {
    discard;
  }

  // 7) The surface's light, in the SAME TWO UNIT SYSTEMS the opaque stage uses -- and this step used to
  //    collapse them into one, which is the "every indoor decal is 3.14x too dark" defect.
  //
  //    THE TWO SYSTEMS (see `KFragmentShaderBodyPart3`: `DirectTerm` vs `AmbientTerm`):
  //      * DIRECT light is a BRDF evaluation: `f_d * NdotL * Li` with the Lambertian `f_d = albedo / pi`.
  //        So the sun and every local light must be multiplied by `1 / pi` -- once, here.
  //      * AMBIENT/INDIRECT arrives as `DiffuseIbl` (the hemisphere gradient + the surface-cache cards + the
  //        reflection probes) and enters the same summation as `KDIndirect * BaseLinear * DiffuseIbl`, i.e.
  //        with NO `1 / pi`: the `1 / pi` is already inside the irradiance -> radiance conversion that
  //        produced those bands. The round-4 revision multiplied the WHOLE `Lighting` sum by
  //        `KGDDecalInvPi (0.3183)`, so a decal's ambient was `1 / pi` of the floor's own ambient -- an
  //        1.65 EV hole that reads as "the markings are dark grey on a bright floor" in exactly the rooms
  //        this level is made of. The `1 / pi` now applies to `DirectLight` ONLY.
  //
  //    The sun DIRECTION comes from the cascade block itself, never from a constant: a light's view matrix
  //    column 2 is `-Forward` (see `FMat4::LookAt`), i.e. the unit vector TOWARDS the light, and cascade 0
  //    is the sun's. A frame with no cascade atlas has no directional data at all, so its decals are lit by
  //    the ambient alone rather than by an invented direction.
  const vec3  SunColor = uEnv.uSunColorIntensity.rgb * max(uEnv.uSunColorIntensity.w, 0.0);
  const vec3  SkyColor = uEnv.uSkyColorIntensity.rgb * max(uEnv.uSkyColorIntensity.w, 0.0);
  const vec3  SunDirection = DecalSunDirection();
  const float NdotL    = max(dot(N, SunDirection), 0.0);
  const float Shadow   = DecalShadowFactor(WorldPos, N);
  // THE SKY IS AN OUTDOOR LIGHT, exactly as `GDSkyVisibility` states for the opaque stage: under a roof the
  // sun's cascade factor is the visibility proxy that turns it off. Multiplying the sky band by the full
  // intensity indoors (which the previous revision did) was the mirror-image error of the `1 / pi` one: a
  // sealed hall's decals received the whole sky while its floor received none.
  //
  // The `uSdfTuning.w` floor is UE's `SkyLightComponent::MinOcclusion` half of the DFAO arm -- the TRACED
  // half needs the clipmap textures this pass does not bind, so the decal takes the floor only, which is the
  // part that matters indoors (a sealed interior cannot occlude the sky's multiple-bounce share entirely).
  float SkyVisibility = clamp(Shadow, 0.0, 1.0);
  if (uEnv.uSdfParams.x > 0.5)
  {
    SkyVisibility = max(SkyVisibility, clamp(uEnv.uSdfTuning.w, 0.0, 1.0));
  }
  const vec3 SkyRadiance    = SkyColor * SkyVisibility;
  const vec3 GroundRadiance = max(uEnv.uGroundBounce.rgb, vec3(0.0));
  // The probe's diffuse ambient, at weight 1 and gated by its own coverage -- the same composition the
  // opaque arm uses (`DiffuseIbl += ProbeAmbient * ProbeCoverage`).
  float      ProbeCoverage = 0.0;
  const vec3 ProbeAmbient  = DecalProbeDiffuse(WorldPos, N, ProbeCoverage);
  const vec3 Ambient = mix(GroundRadiance, SkyRadiance, N.y * 0.5 + 0.5)
    + ProbeAmbient * ProbeCoverage;
  // DIRECT light only: the sun (gated by the cascade shadow) and, below, the clustered local lights.
  vec3 DirectLight = SunColor * (NdotL * Shadow);
