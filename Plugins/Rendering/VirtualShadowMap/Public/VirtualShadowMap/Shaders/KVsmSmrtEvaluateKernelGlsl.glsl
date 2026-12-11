

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

// GENERATED: `Shaders/Blocks/VsmSmrtParams.block` (std140, `binding 0`, 288 B). `VsmShaders.h` splices
// it here, where the hand-written declaration used to sit, and the module pins its own
// `FVsmSmrtUniforms` row offsets against the generated ones.
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4)  uniform usampler2D VsmSceneDepth;
layout(set = 0, binding = 5)  uniform usampler2D VsmPhysicalPool;
layout(set = 0, binding = 6)  uniform sampler2D  VsmSceneNormal;
layout(set = 0, binding = 20, r32f) uniform image2D VsmShadowFactorOut;

void main()
{
  ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);
  ivec2 Extent = ivec2(uvec2(U.VsmScreenParams.xy));
  if (Pixel.x >= Extent.x || Pixel.y >= Extent.y)
  {
    return;
  }

  float Depth = uintBitsToFloat(texelFetch(VsmSceneDepth, Pixel, 0).r);
  if (!(Depth > 0.0))
  {
    imageStore(VsmShadowFactorOut, Pixel, vec4(1.0, 0.0, 0.0, 1.0));
    return;
  }

  vec2 ScreenUv = (vec2(Pixel) + vec2(0.5)) / U.VsmScreenParams.xy;
  vec4 WorldHomogeneous = U.VsmInvViewProj * vec4(vec2(ScreenUv.x * 2.0 - 1.0, ScreenUv.y * 2.0 - 1.0),
    Depth, 1.0);
  if (abs(WorldHomogeneous.w) < 1.0e-9)
  {
    imageStore(VsmShadowFactorOut, Pixel, vec4(1.0, 0.0, 0.0, 1.0));
    return;
  }
  vec3 WorldPosition = WorldHomogeneous.xyz / WorldHomogeneous.w;

  // THE PER-PIXEL NORMAL: the G-buffer's own world normal, normalized here because `R16G16B16A16_SFloat`
  // storage / an interpolated normal are not guaranteed unit length.
  vec3 ReceiverNormal = normalize(texelFetch(VsmSceneNormal, Pixel, 0).xyz);

  VsmProjection Projection;
  Projection.WorldToShadowUV = U.VsmWorldToShadowUV;
  Projection.ShadowViewToClip = U.VsmShadowViewToClip;
  Projection.Meta = uvec4(U.VsmSmrtMeta.x, 0u, VSM_VIRTUAL_MAX_RESOLUTION_XY, U.VsmSmrtMeta.w);
  Projection.Params = vec4(U.VsmProjectionParams.x, U.VsmProjectionParams.y,
    U.VsmProjectionParams.z, U.VsmLightDirection.w);
  Projection.LightParams = U.VsmLightParams;

  // The direction the cone marches along. A DIRECTIONAL record has no position to derive it from (its
  // `LightParams.xyz` is the clipmap ORIGIN, not a lamp), so it keeps the published sun direction; a LOCAL
  // record derives it from the geometry, `normalize(LightPos - WorldPos)`, which is what makes the penumbra
  // follow the lamp instead of a screen-constant vector.
  vec3 ToLight = normalize(U.VsmLightDirection.xyz);
  if ((Projection.Meta.w & VSM_PROJ_FLAG_CLIPMAP) == 0u)
  {
    vec3 ToLightVector = Projection.LightParams.xyz - WorldPosition;
    if (dot(ToLightVector, ToLightVector) <= 1.0e-12)
    {
      imageStore(VsmShadowFactorOut, Pixel, vec4(1.0, 0.0, 0.0, 1.0));
      return;
    }
    ToLight = normalize(ToLightVector);
  }

  // This reference pass evaluates ONE record, so it owns no cross-level walk: `Coarse == Base` and
  // `CoarseOffset == 0`. The production sampler (`GDVsmShadowFactor` in `GPUDriven`) holds the projection
  // TABLE and is the side that resolves `base + LodOffset` for a directional light; a local light's mip
  // pointer is followed inside `VsmSampleVirtualShadowMapLocal` either way.
  VsmShadowSampler Sampler;
  Sampler.Base = Projection;
  Sampler.Coarse = Projection;
  Sampler.CoarseOffset = 0u;
  Sampler.MinMip = 0u;
  Sampler.DepthScale = 1.0;
  Sampler.DepthBias = 0.0;

  float Seed = fract(float(Pixel.x * 7 + Pixel.y * 13) * 0.6180339887);
  float Factor = 1.0;
  if ((Projection.Meta.w & VSM_PROJ_FLAG_CLIPMAP) != 0u)
  {
    // A CLIPMAP record: one direction (the sun's), one ray length (the pass's own tuning).
    Factor = VsmEvaluateSoftShadow(VsmPhysicalPool, Sampler, WorldPosition, ReceiverNormal, ToLight,
      U.VsmRayParams.z, U.VsmSmrtMeta.y, U.VsmSmrtMeta.z, U.VsmRayParams.x, U.VsmProjectionParams.w,
      Seed, U.VsmRayParams.w);
  }
  else
  {
    // A LOCAL record: the cone is the LAMP's (its angular size comes from `SourceRadius`), and every ray's
    // end is the UE clamp of ITS angle to the cone axis (`ProjectionSpot.ush:278-287, 384`).
    Factor = VsmEvaluateLocalLightSoftShadow(VsmPhysicalPool, Sampler, WorldPosition, ReceiverNormal,
      ToLight, length(Projection.LightParams.xyz - WorldPosition), Projection.Params.w,
      U.VsmRayParams.z, U.VsmSmrtMeta.y, U.VsmSmrtMeta.z, U.VsmProjectionParams.w, Seed,
      U.VsmRayParams.w);
  }

  imageStore(VsmShadowFactorOut, Pixel, vec4(Factor, 0.0, 0.0, 1.0));
}
