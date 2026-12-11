
vec3 PostProcessUpsampleTent(sampler2D Source, vec2 Uv, vec2 TexelSize)
{
  vec3 Result = texture(Source, Uv).rgb * 4.0;
  Result += (texture(Source, Uv + vec2( 0.0, -1.0) * TexelSize).rgb
           + texture(Source, Uv + vec2(-1.0,  0.0) * TexelSize).rgb
           + texture(Source, Uv + vec2( 1.0,  0.0) * TexelSize).rgb
           + texture(Source, Uv + vec2( 0.0,  1.0) * TexelSize).rgb) * 2.0;
  Result += texture(Source, Uv + vec2(-1.0, -1.0) * TexelSize).rgb
          + texture(Source, Uv + vec2( 1.0, -1.0) * TexelSize).rgb
          + texture(Source, Uv + vec2(-1.0,  1.0) * TexelSize).rgb
          + texture(Source, Uv + vec2( 1.0,  1.0) * TexelSize).rgb;
  return Result * (1.0 / 16.0);
}
