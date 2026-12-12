
// ── The page table: the ONE Set 0 storage-buffer slot reserved for the virtual shadow map ─────────
//
// GENERATED: `Shaders/Blocks/VsmPageTable.block` (`std430`, `readonly`, `binding 19`, one runtime-sized
// `uint` array). It is spliced into `KVsmSamplingGlsl` by `VsmShaders.h`, so every consumer of the
// sampling snippet -- `GPUDriven`'s `GD_VIRTUAL_SHADOW_MAP` variant included -- compiles THIS one
// generated declaration instead of a copy of it.
//@MAHO_UBO_BLOCK@

/// @brief One virtual shadow map sample.
struct VsmShadowSample
{
  float Depth;          // the stored Reverse-Z depth (1 = nearest to the light), in the BASE level's range
  uint  MipLevel;       // the mip (local) / 0 (directional) the resolve landed on
  uvec2 VirtualTexel;   // virtual texel address inside the level
  uvec2 PhysicalTexel;  // physical pool texel address
  bool  bValid;         // a resident page answered
};

VsmShadowSample VsmInitShadowSample()
{
  VsmShadowSample Result;
  Result.Depth = 0.0;
  Result.MipLevel = 0u;
  Result.VirtualTexel = uvec2(0u);
  Result.PhysicalTexel = uvec2(0u);
  Result.bValid = false;
  return Result;
}

/// @brief The page-table entry of ONE page (`ShadowGetPhysicalPage`,
///        `VirtualShadowMapPageAccessCommon.ush:267-270`). Out-of-range addresses clamp to the level's last
///        page, exactly like `CalcPageOffset` does.
VsmPageEntry VsmLookupPage(VsmProjection Projection, uint MipLevel, uvec2 Page)
{
  uint Mip = min(MipLevel, VSM_MAX_MIP_LEVELS - 1u);
  uint PageDim = max(VSM_LEVEL0_DIM_PAGES_XY >> Mip, 1u);
  uvec2 Clamped = min(Page, uvec2(PageDim - 1u));
  uint EntryIndex = Projection.Meta.x + VsmLevelPageTableOffset(Mip) + Clamped.y * PageDim + Clamped.x;
  return VsmDecodePageTable(VsmPageTable[EntryIndex]);
}

/// @brief The page an uv addresses at `MipLevel` (`uint2(ShadowMapUV * CalcLevelDimsPages)`, truncating like
///        UE's `uint2` cast).
uvec2 VsmPageFromUv(vec2 ShadowUv, uint MipLevel)
{
  uint Mip = min(MipLevel, VSM_MAX_MIP_LEVELS - 1u);
  uint PageDim = max(VSM_LEVEL0_DIM_PAGES_XY >> Mip, 1u);
  vec2 PageFloat = ShadowUv * float(PageDim);
  return uvec2(clamp(PageFloat, vec2(0.0), vec2(float(PageDim - 1u))));
}

/// @brief Samples a page that is resident AT `MipLevel` (`VirtualToPhysicalTexelForRendering` +
///        `SampleVirtualShadowMapPhysicalDepth`, `VirtualShadowMapPageAccessCommon.ush:100-110`).
///
/// A HIERARCHICAL POINTER (`LodOffset > 0`) is rejected here on purpose: it names a page that lives at a
/// different mip / level, and its intra-page address must be computed in THAT space. Following the pointer is
/// the caller's job (see the two functions below), which is exactly how UE splits the two.
/// @return `false` when no page is resident at this address (the caller answers "lit").
bool VsmSampleResidentPage(usampler2D PhysicalPool, VsmPageEntry Entry, uint MipLevel, vec2 ShadowUv,
  out VsmShadowSample OutSample)
{
  OutSample = VsmInitShadowSample();
  if (!Entry.bAnyMipValid || !Entry.bValidForRendering || Entry.LodOffset != 0u)
  {
    return false;
  }
  uint Mip = min(MipLevel, VSM_MAX_MIP_LEVELS - 1u);
  uint LevelTexels = VSM_VIRTUAL_MAX_RESOLUTION_XY >> Mip;
  vec2 AddressFloat = ShadowUv * float(LevelTexels);
  uvec2 VirtualTexel = uvec2(clamp(AddressFloat, vec2(0.0), vec2(float(LevelTexels - 1u))));
  OutSample.VirtualTexel = VirtualTexel;
  OutSample.MipLevel = Mip;
  OutSample.PhysicalTexel = Entry.PhysPage * VSM_PAGE_SIZE + (VirtualTexel & VSM_PAGE_SIZE_MASK);
  OutSample.Depth = uintBitsToFloat(texelFetch(PhysicalPool, ivec2(OutSample.PhysicalTexel), 0).r);
  OutSample.bValid = true;
  return true;
}

/// @brief A LOCAL light's sample: ONE lookup, then follow the descriptor's `LodOffset` to the coarser mip the
///        pointer names (`ShadowVirtualToPhysicalUV`, `VirtualShadowMapProjectionCommon.ush:313-330`).
///
/// UE's exact arithmetic:
/// ```hlsl
/// uint2 vPage = uint2(ShadowMapUV * VSM_LEVEL0_DIM_PAGES_XY) >> MinMipLevel;
/// FShadowPhysicalPage Entry = ShadowGetPhysicalPage(CalcPageOffset(Id, MinMipLevel, vPage));
/// Result.LODOffset = Entry.LODOffset + MinMipLevel;
/// VirtualTexelAddressFloat = ShadowMapUV * CalcLevelDimsTexels(Result.LODOffset);
/// PhysicalTexelAddress = Entry.PhysicalAddress * VSM_PAGE_SIZE + (VirtualTexelAddress & VSM_PAGE_SIZE_MASK);
/// ```
/// `bAnyLODValid == false` means "no page anywhere around this uv" and the sample is invalid, which the
/// caller turns into `1.0` (fully lit) — the documented miss behaviour, NOT a coarser "clamp to whatever is
/// resident" fallback (there is no such rule in UE).
VsmShadowSample VsmSampleVirtualShadowMapLocal(usampler2D PhysicalPool, VsmProjection Projection,
  vec2 ShadowUv, uint MinMipLevel)
{
  VsmShadowSample Result = VsmInitShadowSample();
  uint MinMip = min(MinMipLevel, VSM_MAX_MIP_LEVELS - 1u);
  VsmPageEntry Entry = VsmLookupPage(Projection, MinMip, VsmPageFromUv(ShadowUv, MinMip));
  if (!Entry.bAnyMipValid)
  {
    return Result;
  }
  uint SampledMip = min(MinMip + Entry.LodOffset, VSM_MAX_MIP_LEVELS - 1u);
  uint LevelTexels = VSM_VIRTUAL_MAX_RESOLUTION_XY >> SampledMip;
  vec2 AddressFloat = ShadowUv * float(LevelTexels);
  uvec2 VirtualTexel = uvec2(clamp(AddressFloat, vec2(0.0), vec2(float(LevelTexels - 1u))));
  Result.VirtualTexel = VirtualTexel;
  Result.MipLevel = SampledMip;
  Result.PhysicalTexel = Entry.PhysPage * VSM_PAGE_SIZE + (VirtualTexel & VSM_PAGE_SIZE_MASK);
  Result.Depth = uintBitsToFloat(texelFetch(PhysicalPool, ivec2(Result.PhysicalTexel), 0).r);
  Result.bValid = true;
  return Result;
}

/// @brief The DIRECTIONAL walk: the receiver's clipmap level plus the coarser level its page's `LodOffset`
///        names (`SampleVirtualShadowMapClipmap`, `VirtualShadowMapProjectionCommon.ush:191-230`).
///
/// Why the consumer assembles it: the level arithmetic needs `GetVirtualShadowMapProjectionData(level + k)`,
/// i.e. the projection TABLE, which this snippet deliberately does not bind (the consumer owns it). The
/// consumer resolves `Coarse` / `CoarseOffset` / `DepthScale` / `DepthBias` from the SAME entry this walk
/// starts at, so the mechanism still has exactly one lookup chain; nothing is guessed here.
struct VsmShadowSampler
{
  VsmProjection Base;     // the receiver's own level / the local light's single VSM
  VsmProjection Coarse;   // base + CoarseOffset (== Base when the page is resident at the base level)
  uint  CoarseOffset;     // the entry's `LodOffset` (0 = resident at the base level)
  uint  MinMip;           // the S5 mip the local path asks for (`max(MipLevel, ProjectionData.MinMipLevel)`)
  float DepthScale;       // `CalcClipmapRelativeTransform().Scale` = 2^-CoarseOffset
  float DepthBias;        // `CalcClipmapRelativeTransform().Bias.z`
};

/// @brief `true` when this sampler walks a directional clipmap (the record says so).
bool VsmIsClipmapSampler(VsmShadowSampler Sampler)
{
  return (Sampler.Base.Meta.w & VSM_PROJ_FLAG_CLIPMAP) != 0u;
}

/// @brief One sample through the sampler, following the pointer in whichever direction the projection needs.
VsmShadowSample VsmSampleVirtualShadowMap(usampler2D PhysicalPool, VsmShadowSampler Sampler, vec3 WorldPosition,
  vec2 BaseUv)
{
  if (!VsmIsClipmapSampler(Sampler))
  {
    return VsmSampleVirtualShadowMapLocal(PhysicalPool, Sampler.Base, BaseUv, Sampler.MinMip);
  }

  VsmPageEntry BaseEntry = VsmLookupPage(Sampler.Base, 0u, VsmPageFromUv(BaseUv, 0u));
  if (!BaseEntry.bAnyMipValid)
  {
    // No page in this level at all: UE returns an invalid sample, i.e. "lit".
    return VsmInitShadowSample();
  }
  if (Sampler.CoarseOffset == 0u)
  {
    VsmShadowSample Resident;
    if (!VsmSampleResidentPage(PhysicalPool, BaseEntry, 0u, BaseUv, Resident))
    {
      return VsmInitShadowSample();
    }
    return Resident;
  }

  // The coarser level holds the resident page: re-project the SAME world position through its own matrix
  // (`CalcClipmapRelativeTransform`'s `uvB = uvA * Scale + Bias` evaluated exactly) and clamp the intra-page
  // address into the page the pointer names (`:198-203`).
  vec4 CoarseClip = Sampler.Coarse.WorldToShadowUV * vec4(WorldPosition, 1.0);
  if (CoarseClip.w <= 0.0)
  {
    return VsmInitShadowSample();
  }
  vec2 CoarseUv = CoarseClip.xy / CoarseClip.w;
  if (any(lessThan(CoarseUv, vec2(0.0))) || any(greaterThan(CoarseUv, vec2(1.0))))
  {
    return VsmInitShadowSample();
  }
  VsmPageEntry CoarseEntry = VsmLookupPage(Sampler.Coarse, 0u, VsmPageFromUv(CoarseUv, 0u));
  VsmShadowSample Result;
  if (!VsmSampleResidentPage(PhysicalPool, CoarseEntry, 0u, CoarseUv, Result))
  {
    // The pointer named a page that is not rendered at its own mip: UE requires `bThisLODValid` here
    // (`:1205-1206` "NOTE: This really should be valid if we got here") and otherwise answers "lit".
    return VsmInitShadowSample();
  }
  // Convert the coarse level's stored depth back into the receiver's level range (`:212-213`).
  Result.Depth = (Result.Depth - Sampler.DepthBias) / Sampler.DepthScale;
  Result.MipLevel = 0u;
  return Result;
}

/// @brief `VirtualShadowMapCalcPixelFootprintLocal` (`VirtualShadowMapProjectionCommon.ush:53-57`), the GLSL
///        twin of `VsmCalcPixelFootprintLocal`.
///
/// `mul(float4(RadiusWorld, 0, ShadowUVz.w, 1), ShadowViewToClipMatrix)` — the record's REAL projection,
/// including the `* 2 * VSM_VIRTUAL_MAX_RESOLUTION_XY` that converts a clip-space radius into level-0 texels.
float VsmCalcPixelFootprintLocal(float RadiusWorld, mat4 ShadowViewToClip, float ShadowClipW)
{
  float ClipX = ShadowViewToClip[0][0] * RadiusWorld + ShadowViewToClip[2][0] * ShadowClipW
    + ShadowViewToClip[3][0];
  float ClipW = ShadowViewToClip[0][3] * RadiusWorld + ShadowViewToClip[2][3] * ShadowClipW
    + ShadowViewToClip[3][3];
  float SafeW = (abs(ClipW) > 1.0e-9) ? ClipW : 1.0e-9;
  return abs(ClipX / SafeW) * float(2u * VSM_VIRTUAL_MAX_RESOLUTION_XY);
}

/// @brief The S5 mip rule (the GLSL twin of `VsmGetMipLevelLocal` / `VsmGetMipLevelLocalFromReceiver`).
///
/// @param FootprintInLevel0Texels One primary-view pixel's size projected into level-0 shadow texels.
/// @param bUseReceiverMask       The gate: with no receiver mask the answer is mip 0, unconditionally.
uint VsmResolveMipFromFootprint(float FootprintInLevel0Texels, bool bUseReceiverMask,
  float ResolutionLodBias, float GlobalResolutionLodBias)
{
  if (!bUseReceiverMask)
  {
    return 0u;
  }
  float Biased = 0.0;
  if (FootprintInLevel0Texels > 1.0)
  {
    Biased = log2(FootprintInLevel0Texels);
  }
  Biased += ResolutionLodBias + GlobalResolutionLodBias;
  if (Biased <= 0.0)
  {
    return 0u;
  }
  return min(uint(Biased), VSM_MAX_MIP_LEVELS - 1u);
}

/// @brief One biased depth compare (the hard-shadow / debug path).
///
/// @param Bias In normalized Reverse-Z units, ADDED to the receiver's depth and therefore a lift TOWARD the
///             light (`Sample.Depth > ReferenceDepth + Bias`): the stored depth has to be that much nearer
///             before it counts as an occluder, which is what suppresses self-shadow acne without moving the
///             shadow. A NEGATIVE bias would move the comparison the other way and make acne worse. UE does
///             the same with the opposite spelling, subtracting the bias from the SAMPLED depth
///             (`VirtualShadowMapProjectionCommon.ush:428-430`); the two are the same inequality.
///
/// THE DEPTH SPACE. `ShadowUvz.z` is the SAME device depth the page raster stores
/// (`KVsmPageRasterFragmentBodyGlsl.glsl`'s `floatBitsToUint(gl_FragCoord.z)`), and that identity is a
/// property of the projection, not of this function: `VsmMakeReverseZOrtho` already emits Vulkan clip `z`
/// in `[0, 1]` (1 at the near end), `VsmMakeUvScaleBias` leaves `z` untouched, and the page raster's
/// viewport depth range is `[0, 1]` (`KVsmRasterViewportMinDepth/MaxDepth`), so the rasteriser's
/// `z_f = Min + z_ndc * (Max - Min)` is the identity. Do NOT "fix" a missing shadow by remapping `z` here:
/// `z * 0.5 + 0.5` belongs to a GL-style `[-1, 1]` clip space, and applying it on one side only is exactly
/// the divergence `Vsm.SamplingDepthSpaceContract` is written to catch. `VsmMath.h` section 1b is the
/// authoritative statement of this chain.
float VsmSampleShadowSingleTap(usampler2D PhysicalPool, VsmShadowSampler Sampler, vec3 WorldPosition,
  float Bias)
{
  vec4 ShadowClip = Sampler.Base.WorldToShadowUV * vec4(WorldPosition, 1.0);
  if (ShadowClip.w <= 0.0)
  {
    return 1.0;
  }
  vec3 ShadowUvz = ShadowClip.xyz / ShadowClip.w;
  if (any(lessThan(ShadowUvz, vec3(0.0))) || any(greaterThan(ShadowUvz, vec3(1.0))))
  {
    return 1.0;
  }
  VsmShadowSample Sample = VsmSampleVirtualShadowMap(PhysicalPool, Sampler, WorldPosition, ShadowUvz.xy);
  if (!Sample.bValid)
  {
    return 1.0;
  }
  // Reverse-Z: a SMALLER stored value is FARTHER, so the receiver is lit unless a nearer occluder exists.
  return (Sample.Depth > (ShadowUvz.z + Bias)) ? 0.0 : 1.0;
}

/// @brief `SampleTime` of SMRT step `i`: `Pow2(TimeScale * i + TimeBias)`, exactly `0` on the last step.
///
/// UE's `Pow2` is the SQUARE, not `2^x` (`Engine/Shaders/Private/Common.ush:1130-1133`), and it is the
/// function `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:55` applies to the
/// normalized time `TimeScale * i + TimeBias`. The argument is in `(0, 1]`, so squaring it makes the ladder
/// dense near the receiver (`t` near 1) and sparse at the ray's far end (`t` near 0); `2^x` rises toward `2`
/// instead and pushes every interior sample past the ray's end. This is the exact GPU mirror of the CPU
/// `VsmSmrtSampleTime` (`VsmMath.h`), including the `Step >= NumSteps` terminal case.
float VsmSmrtSampleTime(uint Step, uint NumSteps, float StepOffset)
{
  if (NumSteps == 0u || Step >= NumSteps)
  {
    return 0.0;
  }
  float TimeScale = -1.0 / float(NumSteps);
  float TimeBias = 1.0 + (1.0 - StepOffset) * TimeScale;
  float NormalizedTime = TimeScale * float(Step) + TimeBias;
  return NormalizedTime * NormalizedTime;
}

/// @brief The SMRT cone trace (`VirtualShadowMapSMRTTemplate.ush:26-137`), as a GLSL function.
///
/// @param RayOrigin    The (already surface-lifted) ray origin, in world space.
/// @param RayDirection Unit vector pointing TOWARD the light.
/// @param RayLength    The cone's far end in world units.
/// @param NumSteps     Steps per cone (`8`).
/// @param StepOffset   The dithered step offset in `[0, 1)` (`0.5` is the deterministic reference).
/// @param EpsScale     The relative compare tolerance scale (`1.05`).
/// @param SlopeClamp   The `±ExtrapolateSlope` ceiling of the depth-history slope.
/// @param Bias         A normalized Reverse-Z bias added to every depth compare.
/// @return `true` when the cone hit an occluder.
bool VsmSmrtTrace(usampler2D PhysicalPool, VsmShadowSampler Sampler, vec3 RayOrigin,
  vec3 RayDirection, float RayLength, uint NumSteps, float StepOffset, float EpsScale,
  float SlopeClamp, float Bias)
{
  const float DepthHistoryNotSet = -10000.0;
  float DepthHistory = DepthHistoryNotSet;
  float DepthHistoryTime = -1.0;
  float DepthSlope = 0.0;
  float PrevReferenceDepth = -1.0;
  float SafeSlopeClamp = (SlopeClamp > 0.0) ? SlopeClamp : 1.0;
  float SafeEpsScale = (EpsScale > 1.0) ? EpsScale : 1.0;

  for (uint Step = 0u; Step <= NumSteps; ++Step)
  {
    float SampleTime = VsmSmrtSampleTime(Step, NumSteps, StepOffset);
    vec3 SamplePosition = RayOrigin + RayDirection * (RayLength * SampleTime);
    vec4 ShadowClip = Sampler.Base.WorldToShadowUV * vec4(SamplePosition, 1.0);
    if (ShadowClip.w <= 0.0)
    {
      continue;
    }
    vec3 ShadowUvz = ShadowClip.xyz / ShadowClip.w;
    float ReferenceDepth = ShadowUvz.z;
    if (any(lessThan(ShadowUvz, vec3(0.0))) || any(greaterThan(ShadowUvz, vec3(1.0))))
    {
      continue;
    }
    VsmShadowSample Sample = VsmSampleVirtualShadowMap(PhysicalPool, Sampler, SamplePosition,
      ShadowUvz.xy);
    if (!Sample.bValid)
    {
      continue;
    }
    float SampleDepth = Sample.Depth;

    if (DepthHistory == DepthHistoryNotSet)
    {
      DepthHistory = SampleDepth;
      DepthHistoryTime = SampleTime;
      if (SampleDepth > (ReferenceDepth + Bias))
      {
        return true;
      }
      PrevReferenceDepth = ReferenceDepth;
      continue;
    }

    float DeltaReferenceDepth = ReferenceDepth - PrevReferenceDepth;
    float CompareTolerance = abs(DeltaReferenceDepth) * SafeEpsScale;
    bool  bBehind = (SampleDepth - ReferenceDepth) > CompareTolerance;
    float DepthForComparison = SampleDepth;
    float DeltaHistoryTime = SampleTime - DepthHistoryTime;

    if (bBehind)
    {
      // Predict where the ray should be from the slope it has been following (the anti-acne mechanism).
      DepthForComparison = DepthSlope * DeltaHistoryTime + DepthHistory;
    }
    else if (SampleDepth != DepthHistory)
    {
      if (DeltaHistoryTime > 1.0e-9)
      {
        float Slope = (SampleDepth - DepthHistory) / DeltaHistoryTime;
        DepthSlope = clamp(Slope, -SafeSlopeClamp, SafeSlopeClamp);
      }
      DepthHistory = SampleDepth;
      DepthHistoryTime = SampleTime;
    }

    float DepthDiff = ReferenceDepth - DepthForComparison;
    float HalfCompareTolerance = 0.5 * CompareTolerance;
    if (abs(DepthDiff + HalfCompareTolerance) < HalfCompareTolerance)
    {
      return true;
    }
    PrevReferenceDepth = ReferenceDepth;
  }
  return false;
}

/// @brief The S7 soft-shadow factor: `RayCount` cones spread over the receiver's projected footprint.
///
/// @param FootprintRadiusWorld The world radius of the receiver's pixel. The penumbra width FOLLOWS it,
///                             which is why the shadow softens with distance (and with the mip S5 picks).
/// @param Normal               The receiver normal (the ray is lifted off the surface to avoid self-hits).
/// @param LightDirectionTowardLight Unit vector from the receiver TOWARD the light.
/// @param Seed                 A per-pixel value in `[0, 1)` used as the cone's step offset, so neighbouring
///                             pixels do not band.
/// @return The shadow factor in `[0, 1]` (`1` = fully lit).
float VsmEvaluateSoftShadow(usampler2D PhysicalPool, VsmShadowSampler Sampler, vec3 WorldPosition,
  vec3 Normal, vec3 LightDirectionTowardLight, float FootprintRadiusWorld, uint RayCount,
  uint NumSteps, float MaxRayLength, float ExtrapolateSlope, float Seed, float Bias)
{
  const float GoldenAngle = 2.39996323;
  uint Rays = max(RayCount, 1u);
  float SafeRadius = max(FootprintRadiusWorld, 1.0e-4);
  vec3 Origin = WorldPosition + Normal * SafeRadius * 0.5;
  uint Hits = 0u;
  for (uint Index = 0u; Index < Rays; ++Index)
  {
    float Theta = GoldenAngle * float(Index);
    float NormalizedRadius = sqrt((float(Index) + 0.5) / float(Rays));
    vec3 Tangent = normalize(cross(Normal, abs(Normal.y) < 0.9 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0)));
    vec3 Bitangent = cross(Normal, Tangent);
    vec3 Offset = (Tangent * cos(Theta) + Bitangent * sin(Theta)) * (NormalizedRadius * SafeRadius);
    float StepOffset = fract(Seed + float(Index) * 0.6180339887);
    if (VsmSmrtTrace(PhysicalPool, Sampler, Origin + Offset, LightDirectionTowardLight, MaxRayLength,
      NumSteps, StepOffset, 1.05, ExtrapolateSlope, Bias))
    {
      Hits += 1u;
    }
  }
  return 1.0 - float(Hits) / float(Rays);
}

// ── The LOCAL light's cone: `TraceLocalLight`'s ray generation and UE's ray-distance clamp ────────
//
// `VirtualShadowMapProjectionSpot.ush:278-287` (the clamp) and `:338-388` (the cone sample, the per-ray
// direction and the per-ray ray end). The clamp exists for the reason UE writes above its own function:
// "The further afield our rays go the poorer our approximation is as the 'bend' due to our testing against
// a shadow map instead of along the ray increases. Thus we avoid going all the way to the light where the
// projection becomes extreme."

/// @brief `GetTangentBasis` (Duff et al. 2017, "Building an Orthonormal Basis, Revisited"): an orthonormal
///        frame whose `z` is `TangentZ`, branchless, continuous except at `TangentZ.z == 0`.
///
/// This is UE's own helper for exactly this call (`Engine/Shaders/Private/MonteCarlo.ush:11-23`, used by
/// `TraceLocalLight` at `ProjectionSpot.ush:338`), ported rather than replaced by a `cross` that has a
/// singularity when the cone axis happens to be vertical.
void VsmGetTangentBasis(vec3 TangentZ, out vec3 OutTangentX, out vec3 OutTangentY)
{
  const float Sign = (TangentZ.z >= 0.0) ? 1.0 : -1.0;
  const float A = -1.0 / (Sign + TangentZ.z);
  const float B = TangentZ.x * TangentZ.y * A;
  OutTangentX = vec3(1.0 + Sign * A * TangentZ.x * TangentZ.x, Sign * B, -Sign * TangentZ.x);
  OutTangentY = vec3(B, Sign + A * TangentZ.y * TangentZ.y, -TangentZ.y);
}

/// @brief The cone's sine as seen from the receiver: `SourceRadius / DistToLight`
///        (`VirtualShadowMapProjectionSpot.ush:305`).
///
/// It is the lamp's angular size, and it is what sizes the cone every local ray is drawn inside — a bigger
/// emitting sphere widens the sampler's disc and therefore shortens its rays (`:368`, `:384`). Saturated at
/// `1` because a cone cannot exceed a hemisphere. The caller guarantees a non-zero `DistToLight` (it has
/// already rejected a receiver sitting on the lamp), so the quotient is finite.
float VsmGetLocalConeSin(float SourceRadius, float DistToLight)
{
  return clamp(SourceRadius / DistToLight, 0.0, 1.0);
}

/// @brief `VirtualShadowMapGetClampedRayDistanceScaleLocal` (`ProjectionSpot.ush:278-287`), the GLSL twin
///        of `VsmGetClampedRayDistanceScaleLocal` in `VsmMath.h` (same expression, same generated
///        `VSM_SMRT_COT_MAX_RAY_ANGLE_FROM_LIGHT`).
///
/// @return The fraction of `DistToLight` a ray may travel: exactly `0.75` when the ray IS the cone axis
///         (`CosTheta == 1`), shrinking as the ray leans away from that axis.
float VsmGetClampedRayDistanceScaleLocal(float CosTheta)
{
  float SinTheta = sqrt(1.0 - CosTheta * CosTheta);
  // GLSL has no `saturate`; `clamp` is the same operation UE's `saturate` performs.
  return 0.75 * clamp(1.5 / (CosTheta + VSM_SMRT_COT_MAX_RAY_ANGLE_FROM_LIGHT * SinTheta), 0.0, 1.0);
}

/// @brief The S7 soft-shadow factor of a LOCAL light: `TraceLocalLight`'s ray generation over Maho's
///        deterministic golden-angle disc.
///
/// Every ray leaves the receiver INSIDE THE LIGHT'S CONE (`LightUV = diskSample * ConeSin`, `:367-371`), and
/// its length is `DistToLight * VsmGetClampedRayDistanceScaleLocal(CosTheta)` — where `CosTheta` is the angle
/// between THAT ray and the cone axis (`:369-370`, `:384`), never `N . L`. The receiver's normal only lifts
/// the origin off the surface, exactly as it does in the directional path.
///
/// @param ConeAxis      Unit direction from the receiver TOWARD the light (UE's `normalize(ToLight)`, `:303`).
/// @param DistToLight   The receiver-to-light distance (`length(ToLight)`, `:304`).
/// @param SourceRadius  The lamp's emitting radius, from the projection record's `Params.w`
///                      (`FVsmLocalLightDesc::SourceRadius`).
/// @note A point light (`SourceRadius == 0`) makes every cone ray coincide; UE then traces a single sample
///       per ray (`SamplesPerRay = 0` -> one iteration at `t == 0`, `:343-347`) because its answer is one
///       ray. Maho keeps the ray/step loop because its answer is the FRACTION of rays that miss, and
///       coincident rays return that same fraction.
float VsmEvaluateLocalLightSoftShadow(usampler2D PhysicalPool, VsmShadowSampler Sampler,
  vec3 WorldPosition, vec3 Normal, vec3 ConeAxis, float DistToLight, float SourceRadius,
  float FootprintRadiusWorld, uint RayCount, uint NumSteps, float ExtrapolateSlope, float Seed,
  float Bias)
{
  const float GoldenAngle = 2.39996323;
  const uint Rays = max(RayCount, 1u);
  const float SafeRadius = max(FootprintRadiusWorld, 1.0e-4);
  const float ConeSin = VsmGetLocalConeSin(SourceRadius, DistToLight);

  vec3 AxisX;
  vec3 AxisY;
  VsmGetTangentBasis(ConeAxis, AxisX, AxisY);

  // The cone starts on the receiver's own pixel, lifted along its normal (`:335-340` lifts along the
  // shading normal for the same reason: a receiver that marches from its exact surface self-shadows).
  vec3 Origin = WorldPosition + Normal * SafeRadius * 0.5;
  uint Hits = 0u;
  for (uint Index = 0u; Index < Rays; ++Index)
  {
    float Theta = GoldenAngle * float(Index);
    float NormalizedRadius = sqrt((float(Index) + 0.5) / float(Rays));
    // `UniformSampleDiskConcentricApprox(RandSample.xy) * ConeSin`: the ray's direction inside the cone.
    vec2 LightUV = vec2(cos(Theta), sin(Theta)) * (NormalizedRadius * ConeSin);
    float CosTheta = sqrt(max(0.0, 1.0 - dot(LightUV, LightUV)));
    vec3 Dir = AxisX * LightUV.x + AxisY * LightUV.y + ConeAxis * CosTheta;

    // `ClampedEnd = DistToLight * VirtualShadowMapGetClampedRayDistanceScaleLocal(CosTheta)` (`:384`) and
    // `Start = min(RayStartOffset, ClampedEnd - 1e-6f)` (`:385`). The receiver's own pixel radius is Maho's
    // `RayStartOffset`: it is the geometric uncertainty of where on the surface this receiver sits.
    float ClampedEnd = DistToLight * VsmGetClampedRayDistanceScaleLocal(CosTheta);
    float Start = min(SafeRadius, ClampedEnd - 1.0e-6);
    float StepOffset = fract(Seed + float(Index) * 0.6180339887);
    if (VsmSmrtTrace(PhysicalPool, Sampler, Origin + Dir * Start, Dir, ClampedEnd - Start, NumSteps,
        StepOffset, 1.05, ExtrapolateSlope, Bias))
    {
      Hits += 1u;
    }
  }
  return 1.0 - float(Hits) / float(Rays);
}
