
layout(location = 0) out vec4 OutColor;
layout(binding = 4) uniform sampler2D uSceneColor;
layout(binding = 5) uniform sampler2D uDepthTexture;
layout(binding = 6) uniform sampler3D uFroxelIntegrated;
layout(binding = 7) uniform sampler3D uAerialPerspectiveLut;
layout(binding = 8) uniform sampler2D uSkyViewLut;

void main()
{
  vec2 Uv = gl_FragCoord.xy * uAtmosphere.uAtmosphereViewport.zw;
  vec3 SceneColor = texture(uSceneColor, Uv).rgb;
  float RawDepth  = texture(uDepthTexture, Uv).r;

  vec2 Ndc = Uv * 2.0 - 1.0;
  vec3 Ray = AtmosphereViewRay(Ndc);

  // Reverse-Z: 0.0 IS the far plane, i.e. the sky. By default a sky pixel keeps the aerial perspective
  // the sky pass already baked in, so the foreground fog must NOT be applied on top of it. A host that
  // exports an R32_SFloat depth (the GPU-driven path) never ran `Atmosphere.SkyPass`, so
  // `uAtmosphereCameraPosition.w > 0.5` asks this pass to composite the SkyViewLut into those pixels.
  if (!(RawDepth > 0.0))
  {
    if (uAtmosphere.uAtmosphereCameraPosition.w > 0.5)
    {
      vec3 Sky = texture(uSkyViewLut, AtmosphereSkyViewUv(Ray)).rgb;
      if (any(isnan(Sky)) || any(isinf(Sky)))
      {
        Sky = vec3(0.0);
      }
      OutColor = vec4(max(Sky, vec3(0.0)), 1.0);
      return;
    }
    OutColor = vec4(SceneColor, 1.0);
    return;
  }

  // `ViewDepth` is the forward depth the Reverse-Z projection stores; the view ray is a UNIT vector, so
  // the distance along the ray to the same surface point is `ViewDepth / dot(Ray, forward)`. (The old
  // code used `ViewDepth` directly, which put every off-axis pixel at the wrong world position and
  // therefore sampled the Froxel volume / the AP volume at the wrong ray distance.)
  float ViewDepth = AtmosphereLinearizeDepth(RawDepth, uAtmosphere.uAtmosphereDepthParams.x,
    uAtmosphere.uAtmosphereDepthParams.y);
  vec3  Forward = normalize(uAtmosphere.uAtmosphereCameraForward.xyz);
  float ForwardDot = max(dot(Ray, Forward), 1.0e-4);
  float RayDistance = max(ViewDepth, 0.0) / ForwardDot;
  vec3  World = uAtmosphere.uAtmosphereCameraPosition.xyz + Ray * RayDistance;

  // The analytic height fog / Froxel volume owns its own medium; the AP volume is a DIFFERENT medium
  // (Rayleigh + Mie + ozone) and is composited on top of it, never instead of it.
  vec4  Froxel = AtmosphereSampleFroxelIntegrated(uFroxelIntegrated, World);
  vec3  Color  = AtmosphereCompositeFog(SceneColor, World, Froxel, RawDepth);

  float AerialPerspectiveDepthResolution = uAtmosphere.uAtmosphereFroxelGrid.w;
  if (AerialPerspectiveDepthResolution > 0.0)
  {
    vec4 AP = AtmosphereSampleAerialPerspective(uAerialPerspectiveLut, Uv, RayDistance,
      uAtmosphere.uAtmosphereCameraForward.w, uAtmosphere.uAtmosphereDepthParams.w,
      AerialPerspectiveDepthResolution);
    Color = Color * AP.a + AP.rgb;
  }

  OutColor = vec4(Color, 1.0);
}
