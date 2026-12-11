
layout(set = 0, binding = 4) uniform sampler2D uHistory;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 oColor;

void main()
{
  vec4  History  = texture(uHistory, vUv);
  float Alpha    = clamp(History.a, 0.0, 1.0);
  vec3  Radiance = max(History.rgb, vec3(0.0)) * max(uCloud.uAmbientParams.w, 0.0);
  oColor = vec4(1.0 - exp(-Radiance), Alpha);
}
