
layout(location = 0) out vec4 OutColor;
layout(binding = 4) uniform sampler2D uSceneColor;
layout(binding = 5) uniform sampler2D uDepthTexture;
layout(binding = 6) uniform sampler3D uFroxelIntegrated;

void main()
{
  vec2 Uv = gl_FragCoord.xy * uAtmosphere.uAtmosphereViewport.zw;
  vec3 SceneColor = texture(uSceneColor, Uv).rgb;
  float RawDepth  = texture(uDepthTexture, Uv).r;

  // Reverse-Z: 0.0 IS the far plane, i.e. the sky. A sky pixel keeps the aerial perspective the sky pass
  // already baked in, so the foreground fog must NOT be applied on top of it.
  if (!(RawDepth > 0.0))
  {
    OutColor = vec4(SceneColor, 1.0);
    return;
  }

  float ViewDepth = AtmosphereLinearizeDepth(RawDepth, uAtmosphere.uAtmosphereDepthParams.x,
    uAtmosphere.uAtmosphereDepthParams.y);
  vec3  Ray   = AtmosphereViewRay(Uv * 2.0 - 1.0);
  vec3  World = uAtmosphere.uAtmosphereCameraPosition.xyz + Ray * max(ViewDepth, 0.0);
  vec4  Froxel = AtmosphereSampleFroxelIntegrated(uFroxelIntegrated, World);
  OutColor = vec4(AtmosphereCompositeFog(SceneColor, World, Froxel, RawDepth), 1.0);
}
