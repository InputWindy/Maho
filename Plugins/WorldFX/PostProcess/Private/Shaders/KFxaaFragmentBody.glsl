
layout(location = 0) out vec4 OutColor;

layout(binding = 4) uniform sampler2D uLdrColor;

void main()
{
  vec2 Uv = gl_FragCoord.xy * uPost.uPostViewport.zw;
  OutColor = vec4(PostProcessFxaa(uLdrColor, Uv, uPost.uPostViewport.zw), 1.0);
}
