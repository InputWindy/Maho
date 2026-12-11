
layout(local_size_x = 1, local_size_y = 1) in;

layout(binding = 4)  uniform sampler2D uTransmittanceLut;
layout(binding = 5)  uniform sampler2D uSkyViewLut;
layout(binding = 6)  uniform sampler2D uMultiScatteringLut;
layout(binding = 7)  uniform sampler3D uFroxelIntegrated;
layout(binding = 8)  uniform sampler2D uShadowWhite;
layout(binding = 9)  uniform sampler2D uShadowBlack;

//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

void main()
{
  int Index = 0;
  for (int Slot = 0; Slot < 4; ++Slot)
  {
    vec3 Direction = uProbeIn[Slot].xyz;
    uProbeOut[Index++] = vec4(texture(uSkyViewLut, AtmosphereSkyViewUv(Direction)).rgb, 1.0);
  }
  for (int Slot = 4; Slot < 6; ++Slot)
  {
    uProbeOut[Index++] = vec4(texture(uTransmittanceLut, uProbeIn[Slot].xy).rgb, 1.0);
  }
  for (int Slot = 6; Slot < 8; ++Slot)
  {
    uProbeOut[Index++] = AtmosphereSampleFroxelIntegrated(uFroxelIntegrated, uProbeIn[Slot].xyz);
  }
  {
    vec3  Point = uProbeIn[8].xyz;
    float Depth = uProbeIn[8].w;
    vec3  Normal = vec3(0.0, 1.0, 0.0);
    uProbeOut[Index++] = vec4(AtmosphereCsmShadow(uShadowWhite, Point, Normal, Depth), 0.0, 0.0, 1.0);
    uProbeOut[Index++] = vec4(AtmosphereCsmShadow(uShadowBlack, Point, Normal, Depth), 0.0, 0.0, 1.0);
    float Blend = 0.0;
    int   Cascade = AtmosphereSelectCascade(Depth, Blend);
    uProbeOut[Index++] = vec4(float(Cascade), Blend, Depth, 0.0);
  }
}
