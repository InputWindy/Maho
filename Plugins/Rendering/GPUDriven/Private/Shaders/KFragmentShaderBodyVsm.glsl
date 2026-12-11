
// -- The VSM uniform block: the projection table + the SMRT tuning 
//
// GENERATED, not hand-written: `Detail::KVsmBlockGlsl` comes from `Shaders/Blocks/VsmBlock.block` (through
// `maho_generate_ubo_layout`) and lands at the marker below -- the exact lexical position this stage used to
// declare the 11 888 B block in by hand. The generated text spells the binding `GD_UBO_BINDING`, and
// `BuildFragmentShaderSource` re-defines that macro to the slot `GPUDrivenVsmUniformSlot` returns for the
// variant, so the text is identical for every variant and the three spellings (layout / bind / descriptor
// set) come from one function instead of agreeing by convention.
//
// `struct VsmProjection` is NOT declared here: the record belongs to the mechanism
// (`KVsmCoreBodyGlsl.glsl:35`), whose `KVsmCoreGlsl` the assembler splices AHEAD of this literal, so
// `VsmBlock.block` marks it `external` and owns only its layout.
//
// The projection records ride the UNIFORM group rather than a fourth SSBO: `binding 16` / `17` / `18` are the
// froxel light grid and the SurfaceCache card pair, and displacing either would make the channels mutually
// exclusive. 65 x 176 B is 11 440 B (+ the 448 B of header rows) of a 16 KiB-minimum uniform block, which
// is the largest std140 array this channel can afford -- and exactly what eight local lights need.
//@MAHO_UBO_BLOCK@

// The `R32_UInt` physical page pool the mechanism's page raster wrote this frame. It is the SECOND half of
// the sampling contract: the page table names a physical page, this image holds its values.
layout(set = 0, binding = GD_VSM_POOL_BINDING) uniform usampler2D uVsmPool;

// The projection index a local light resolves to, or 0 for "this light casts no virtual shadow". A dynamic
// vector-component index is illegal in GLSL 450, so the four lanes are selected explicitly.
uint GDVsmLightProjection(uint LightIndex)
{
  if (LightIndex >= 96u)
  {
    return 0u;
  }
  const uvec4 Packed = uVsm.uVsmLocalShadow[LightIndex >> 2u];
  const uint  Lane   = LightIndex & 3u;
  if (Lane == 0u) { return Packed.x; }
  if (Lane == 1u) { return Packed.y; }
  if (Lane == 2u) { return Packed.z; }
  return Packed.w;
}

// The directional clipmap level a receiver at `World` selects: `log2(distance / nearRadius)` biased by the
// clipmap's own resolution biases, CLAMPED into the resident table.
//
// The absolute level is `0`-based exactly like `VsmCalcAbsoluteClipmapLevel`'s `Level - FirstLevel` and like
// `Record.Params[2]`, which is the value the page-marking kernel compared against: a 0-based ladder here and
// an absolute one there would silently select a level nobody ever marked (the classic "shadow disappears"
// bug), so the two are pinned to the same arithmetic.
int GDVsmClipmapLevel(vec3 World)
{
  const int Count = int(uVsm.uVsmParams.y);
  if (Count <= 0)
  {
    return -1;
  }
  const float Near   = max(uVsm.uVsmParams.z, 1.0e-3);
  const vec3  Origin = uVsm.uVsmProjections[0].LightParams.xyz;
  const float Distance = length(World - Origin);
  const float Base = max(Distance, Near) / Near;
  const float Biased = floor(log2(Base) + uVsm.uVsmProjections[0].Params.x
    + uVsm.uVsmProjections[0].Params.y);
  return clamp(int(Biased), 0, Count - 1);
}

// The receiver's pixel size in WORLD units: `distanceToCamera * (2 * tan(fovY/2) / viewportHeight)`, the exact
// perspective footprint of one primary-view pixel at the receiver's depth. Derived analytically instead of
// through `fwidth` because `GDShadowFactor` is called from inside a shading-model branch, and a derivative in
// divergent control flow is undefined.
//
// The distance is the CAMERA's (`pc.uCameraPos`), which is what the projection's pixels are measured at. The
// previous body measured it to the clipmap ORIGIN instead -- a different point, and one that makes the
// footprint wrong by the receiver's offset from the camera, i.e. wrong exactly where the penumbra matters.
float GDVsmPixelRadiusWorld(vec3 World)
{
  const float Scale = max(uVsm.uVsmRayParams2.y, 1.0e-6);
  return max(length(World - pc.uCameraPos.xyz) * Scale, 1.0e-4);
}

// UE's normal bias (`VirtualShadowMapGetNormalBiasLength`, `VirtualShadowMapProjectionCommon.ush:140-145`):
// `max(0.02, NormalBias * DistanceToCamera / cot(halfFov))`, with UE's own `NormalBias = 0.0005`
// (`VirtualShadowMapArray.cpp:406-412`) and its `0.02` floor converted to Maho's metric world (`2.0e-4` m).
// `uVsm.uVsmSunDirection.w` is `tan(halfFov)`, i.e. `1 / cot(halfFov)`.
//
// It is applied to the SHADED POINT, along its own G-buffer normal, before that point is projected into the
// shadow map (`VirtualShadowMapProjection.usf:249`). A fixed offset in centimetres is not the same mechanism:
// it is either nothing at grazing angles or a shadow detaching from its caster up close.
float GDVsmNormalBiasLength(vec3 World)
{
  const float DistanceToCamera = length(World - pc.uCameraPos.xyz);
  return max(2.0e-4, 0.0005 * DistanceToCamera * max(uVsm.uVsmSunDirection.w, 0.0));
}

// The per-pixel cone seed: neighbouring pixels take different step offsets, which is what stops the cone's
// banding from reading as rings around the caster.
float GDVsmSeed()
{
  return fract(dot(gl_FragCoord.xy, vec2(0.7548776662, 0.5698402910)));
}

// -- S2 + S7: the DIRECTIONAL sun term through the 17-level clipmap 
//
// `1.0` = fully lit. This is `GDShadowFactor`'s replacement body, and its contract is identical (a factor in
// `[0, 1]` that multiplies the sun's `NdotL`), which is why the 3A branch and the two legacy branches did not
// change by a single character.
float GDVsmShadowFactor(vec3 World, vec3 Normal)
{
  if ((uint(uVsm.uVsmParams.w) & 1u) == 0u)
  {
    return 1.0;
  }
  const int Level = GDVsmClipmapLevel(World);
  if (Level < 0)
  {
    return 1.0;
  }
  const vec3  N = normalize(Normal);
  const vec3  BiasedWorld = World + N * GDVsmNormalBiasLength(World);
  const float Bias = uVsm.uVsmRayParams.w;

  // ── The RECEIVER'S LEVEL plus the COARSER level its page's `LodOffset` names ──────────────
  //
  // UE `SampleVirtualShadowMapClipmap` (`ProjectionCommon.ush:191-230`): a directional page that is not
  // resident at mip 0 answers through a descriptor whose `LodOffset` is a CLIPMAP LEVEL offset. This code
  // holds the projection TABLE, so it is the side that resolves `level + LodOffset` and the depth scale of
  // that jump (`CalcClipmapRelativeTransform`, `:157-189`); the mechanism's sampler then does ONE lookup per
  // level. The `2^-k` depth scale comes from the two records' own `ShadowViewToClip`, so no constant is
  // invented here.
  VsmShadowSampler Sampler;
  Sampler.Base = uVsm.uVsmProjections[Level];
  Sampler.Coarse = Sampler.Base;
  Sampler.CoarseOffset = 0u;
  Sampler.MinMip = 0u;
  Sampler.DepthScale = 1.0;
  Sampler.DepthBias = 0.0;
  {
    const vec4 BaseClip = Sampler.Base.WorldToShadowUV * vec4(BiasedWorld, 1.0);
    if (BaseClip.w > 0.0)
    {
      const vec2 BaseUv = BaseClip.xy / BaseClip.w;
      if (all(greaterThanEqual(BaseUv, vec2(0.0))) && all(lessThanEqual(BaseUv, vec2(1.0))))
      {
        const VsmPageEntry Entry = VsmLookupPage(Sampler.Base, 0u, VsmPageFromUv(BaseUv, 0u));
        if (Entry.bAnyMipValid && Entry.LodOffset != 0u)
        {
          const int CoarseLevel = Level + int(Entry.LodOffset);
          if (CoarseLevel < int(uVsm.uVsmParams.y))
          {
            Sampler.Coarse = uVsm.uVsmProjections[CoarseLevel];
            Sampler.CoarseOffset = Entry.LodOffset;
            // `Result.Scale = rcp(1 << LevelOffset)` and `Bias.z = OffsetZB - Scale * OffsetZA`
            // (`ProjectionCommon.ush:157-189`), read off the two records instead of from a constant.
            const float BaseZScale = Sampler.Base.ShadowViewToClip[2][2];
            Sampler.DepthScale = (abs(BaseZScale) > 1.0e-30)
              ? (Sampler.Coarse.ShadowViewToClip[2][2] / BaseZScale) : 1.0;
            Sampler.DepthBias = Sampler.Coarse.ShadowViewToClip[3][2]
              - Sampler.DepthScale * Sampler.Base.ShadowViewToClip[3][2];
          }
        }
      }
    }
  }

  if (uVsm.uVsmRayParams2.z < 0.5)
  {
    // The hard path: ONE biased compare. It is the debug / A-B mode of the same projection table, and it is
    // what proves the page table is the thing producing the shadow rather than the cone's tolerance.
    return VsmSampleShadowSingleTap(uVsmPool, Sampler, BiasedWorld, Bias);
  }
  const vec3  ToLight     = normalize(uVsm.uVsmSunDirection.xyz);
  const float Footprint   = GDVsmPixelRadiusWorld(World);
  const uint  Rays        = uint(max(uVsm.uVsmRayParams.y, 1.0));
  const uint  Steps       = uint(max(uVsm.uVsmRayParams.z, 1.0));
  // ── The directional ray length: `SMRTRayLengthScale * DistanceFromViewOrigin` ─────────────────────
  //
  // `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:224-229`:
  //   `float RayLength = VirtualShadowMap.SMRTRayLengthScale * DistanceFromViewOrigin;`
  // with the scale's default `1.5f` at
  // `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:499-506` and the
  // scale's uniform declaration at `VirtualShadowMapArray.h:196`.
  //
  // `DistanceFromViewOrigin` is UE's `length(ViewPosition)` (`:186-187`): the EUCLIDEAN distance from the
  // view origin to the shaded point, i.e. `length(World - camera)` here -- the same quantity
  // `GDVsmPixelRadiusWorld` already takes. It is deliberately NOT `clip.w`: `w` is the AXIS-projected view
  // depth, so at a 60 deg vertical fov it under-reports the corner of the frame by ~15 % and the penumbra
  // would shrink toward the frame edges for no physical reason.
  //
  // `uVsm.uVsmRayParams.x` IS that scale (see the block comment on the uniform row): the word used to carry a
  // full-screen world-space "near end" constant, which UE does not have on this path at all -- the ray starts
  // at the receiver itself (`:247-255`). There is therefore no `max(...)` floor here either: a `0` scale means
  // a `0`-length ray, which is exactly what UE's unclamped cvar produces.
  const float SMRTRayLengthScale      = uVsm.uVsmRayParams.x;
  const float DistanceFromViewOrigin  = length(World - pc.uCameraPos.xyz);
  const float RayLength               = SMRTRayLengthScale * DistanceFromViewOrigin;
  return VsmEvaluateSoftShadow(uVsmPool, Sampler, BiasedWorld, N, ToLight, Footprint, Rays, Steps,
    RayLength, uVsm.uVsmRayParams2.x, GDVsmSeed(), Bias);
}

// The 3A branch's shadow-ambient lift. The VSM path has no cascade block to read it from, and the mechanism's
// own SMRT already produces a physical partial penumbra, so there is nothing to lift: `0` is the honest
// answer and it is what makes a shadowed surface keep its sky ambient only.
float GDVsmAmbientLift()
{
  return 0.0;
}

// -- S5 + S7: a LOCAL point / spot light's virtual shadow factor 
//
// `1.0` = fully lit. A light whose `CastShadow` bit is set gets its own projection record (a point light's six
// cube faces, a spot's single perspective face), so the cone is traced through THAT light's map -- which is
// the whole reason a ceiling lamp stops lighting the far side of its own wall.
float GDVsmLocalLightShadow(uint LightIndex, vec3 World, vec3 Normal, vec3 LightPosition)
{
  if (uVsm.uVsmRayParams2.w < 0.5)
  {
    return 1.0;
  }
  const uint Packed = GDVsmLightProjection(LightIndex);
  if (Packed == 0u || Packed > uint(uVsm.uVsmParams.x))
  {
    return 1.0;
  }
  const VsmProjection Projection = uVsm.uVsmProjections[Packed - 1u];
  const vec3  ToLightVector = LightPosition - World;
  const float Distance      = length(ToLightVector);
  if (Distance <= 1.0e-5)
  {
    return 1.0;
  }
  const float Bias        = uVsm.uVsmRayParams.w;
  const vec3  N           = normalize(Normal);
  const vec3  ToLight     = ToLightVector / Distance;
  const vec3  BiasedWorld = World + N * GDVsmNormalBiasLength(World);
  const float Footprint   = GDVsmPixelRadiusWorld(World);
  // The ray end is NOT a fraction of the separation any more. A local shadow ray ends where UE ends it:
  // `DistToLight * VirtualShadowMapGetClampedRayDistanceScaleLocal(CosTheta)`
  // (`VirtualShadowMapProjectionSpot.ush:384`), with `CosTheta` the angle between THAT ray and the light's
  // cone axis (`:369-370`) and the cone's angular size coming from the lamp's own `SourceRadius`
  // (`:305`). `VsmEvaluateLocalLightSoftShadow` (in `KVsmSamplingGlsl`) owns the whole per-ray expression,
  // including the `0.75 * saturate(1.5 / (cos + cot(0.03) * sin))` clamp (`:278-287`).
  const float SourceRadius = Projection.Params.w;

  // The S5 mip: `VirtualShadowMapCalcPixelFootprintLocal` through the record's OWN `ShadowViewToClip`
  // (`ProjectionCommon.ush:53-57`, including the `* 2 * 16384`), then `GetMipLevelLocal`'s
  // `floor(log2(footprint)) + biases` with the receiver-mask gate that forces mip 0 when there is no mask
  // (`:57-72`). Handing the sampler mip 0 unconditionally would rasterise the whole cone at full resolution,
  // i.e. the page budget the mask exists to control.
  const vec4 ReceiverClip = Projection.WorldToShadowUV * vec4(BiasedWorld, 1.0);
  const float FootprintTexels = (ReceiverClip.w > 0.0)
    ? VsmCalcPixelFootprintLocal(Footprint, Projection.ShadowViewToClip, ReceiverClip.w) : 0.0;
  const bool bUseReceiverMask = (Projection.Meta.w & VSM_PROJ_FLAG_RECEIVER_MASK) != 0u;

  VsmShadowSampler Sampler;
  Sampler.Base = Projection;
  Sampler.Coarse = Projection;
  Sampler.CoarseOffset = 0u;
  Sampler.MinMip = VsmResolveMipFromFootprint(FootprintTexels, bUseReceiverMask, Projection.Params.x,
    Projection.Params.y);
  Sampler.DepthScale = 1.0;
  Sampler.DepthBias = 0.0;

  if (uVsm.uVsmRayParams2.z < 0.5)
  {
    return VsmSampleShadowSingleTap(uVsmPool, Sampler, BiasedWorld, Bias);
  }
  const uint Rays  = uint(max(uVsm.uVsmRayParams.y, 1.0));
  const uint Steps = uint(max(uVsm.uVsmRayParams.z, 1.0));
  return VsmEvaluateLocalLightSoftShadow(uVsmPool, Sampler, BiasedWorld, N, ToLight, Distance,
    SourceRadius, Footprint, Rays, Steps, uVsm.uVsmRayParams2.x, GDVsmSeed(), Bias);
}
