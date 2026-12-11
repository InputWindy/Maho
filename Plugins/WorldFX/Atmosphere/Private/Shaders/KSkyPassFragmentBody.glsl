
layout(location = 0) out vec4 OutColor;
layout(binding = 4) uniform sampler2D uSkyViewLut;

void main()
{
  vec2 Uv  = gl_FragCoord.xy * uAtmosphere.uAtmosphereViewport.zw;
  vec3 Dir = AtmosphereViewRay(Uv * 2.0 - 1.0);
  vec3 Sky = texture(uSkyViewLut, AtmosphereSkyViewUv(Dir)).rgb;
  OutColor = vec4(max(Sky, vec3(0.0)), 1.0);
}
