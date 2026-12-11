
vec3 PostProcessDownsample13(sampler2D Source, vec2 Uv, vec2 TexelSize)
{
  vec3 A = texture(Source, Uv + TexelSize * vec2(-1.0, -1.0)).rgb;
  vec3 B = texture(Source, Uv + TexelSize * vec2( 0.0, -1.0)).rgb;
  vec3 C = texture(Source, Uv + TexelSize * vec2( 1.0, -1.0)).rgb;
  vec3 D = texture(Source, Uv + TexelSize * vec2(-0.5, -0.5)).rgb;
  vec3 E = texture(Source, Uv + TexelSize * vec2( 0.5, -0.5)).rgb;
  vec3 F = texture(Source, Uv + TexelSize * vec2(-1.0,  0.0)).rgb;
  vec3 G = texture(Source, Uv).rgb;
  vec3 H = texture(Source, Uv + TexelSize * vec2( 1.0,  0.0)).rgb;
  vec3 I = texture(Source, Uv + TexelSize * vec2(-0.5,  0.5)).rgb;
  vec3 J = texture(Source, Uv + TexelSize * vec2( 0.5,  0.5)).rgb;
  vec3 K = texture(Source, Uv + TexelSize * vec2(-1.0,  1.0)).rgb;
  vec3 L = texture(Source, Uv + TexelSize * vec2( 0.0,  1.0)).rgb;
  vec3 M = texture(Source, Uv + TexelSize * vec2( 1.0,  1.0)).rgb;

  vec3 Result = (D + E + I + J) * 0.125;
  Result += (A + B + G + F) * 0.03125;
  Result += (B + C + H + G) * 0.03125;
  Result += (F + G + L + K) * 0.03125;
  Result += (G + H + M + L) * 0.03125;
  return Result;
}
