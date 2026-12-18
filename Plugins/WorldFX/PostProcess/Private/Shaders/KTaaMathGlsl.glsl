
// The reversible RGB <-> YCoCg lifting transform. Y is luma, Co / Cg are the two chroma axes, and the
// transform is exactly invertible (no matrix inverse, no precision loss), which is what makes it safe to
// do the variance statistics here and convert straight back.
vec3 TaaYCoCgFromRgb(vec3 Color)
{
  return vec3(0.25 * Color.r + 0.5 * Color.g + 0.25 * Color.b,
              0.5  * Color.r - 0.5 * Color.b,
             -0.25 * Color.r + 0.5 * Color.g - 0.25 * Color.b);
}

vec3 TaaRgbFromYCoCg(vec3 Color)
{
  float T = Color.x - Color.z;
  return max(vec3(T + Color.y, Color.x + Color.z, T - Color.y), vec3(0.0));
}

// ── The reversible Karis HDR compression (UE 5.6 TemporalAA.usf:624-635, 2286-2292) ─────────────
//
// `TaaKarisLuma` is the YCoCg luma (`YCoCg.x`), so the compression uses the same quantity the variance
// clip already works in. `TaaTonemapKaris(C) = C / (1 + max(Y, 0))` has the exact inverse
// `TaaUntonemapKaris(M) = M / max(1 - max(Y_mapped, 0), 1e-4)`, because
// `Y_mapped = Y / (1 + Y)  =>  1 - Y_mapped = 1 / (1 + Y)`. Running the history clip and the blend in
// this domain bounds a bright sample without changing any constant colour on the way back.
float TaaKarisLuma(vec3 Color)
{
  return 0.25 * Color.r + 0.5 * Color.g + 0.25 * Color.b;
}

vec3 TaaTonemapKaris(vec3 LinearRgb)
{
  return LinearRgb / (1.0 + max(TaaKarisLuma(LinearRgb), 0.0));
}

vec3 TaaUntonemapKaris(vec3 Mapped)
{
  return Mapped / max(1.0 - max(TaaKarisLuma(Mapped), 0.0), 1.0e-4);
}

// The Karis per-sample brightness weight (the reference's `HdrWeight`): a 1000-nit pixel contributes no
// more than a 1-nit one, so a sub-pixel specular cannot dominate the temporal average.
float TaaHdrWeight(vec3 Color)
{
  return 1.0 / (1.0 + max(TaaKarisLuma(Color), 0.0));
}

// The FIVE-tap Catmull-Rom history tap (the FidelityFX / UE shape). Four taps along each axis collapse
// into five bilinear fetches whose positions carry the `W2 / (W1 + W2)` split, and the weights sum to
// exactly 1 per axis -- so a static reprojection is the identity and a 0.5-texel shift is a proper
// cubic interpolation instead of the box a bilinear fetch would give.
vec3 TaaCatmullRom5(sampler2D Source, vec2 Uv, vec2 Size)
{
  vec2 SamplePosition = Uv * Size;
  vec2 Texel1 = floor(SamplePosition - 0.5) + 0.5;
  vec2 Fraction = SamplePosition - Texel1;

  vec2 W0 = Fraction * (-0.5 + Fraction * (1.0 - 0.5 * Fraction));
  vec2 W1 = 1.0 + Fraction * Fraction * (-2.5 + 1.5 * Fraction);
  vec2 W2 = Fraction * (0.5 + Fraction * (2.0 - 1.5 * Fraction));
  vec2 W3 = Fraction * Fraction * (-0.5 + 0.5 * Fraction);

  vec2 W12 = W1 + W2;
  vec2 Texel0 = (Texel1 - 1.0) / Size;
  vec2 Texel3 = (Texel1 + 2.0) / Size;
  vec2 Texel12 = (Texel1 + W2 / max(W12, vec2(1.0e-5))) / Size;

  vec3 Result  = texture(Source, vec2(Texel0.x, Texel12.y)).rgb * (W0.x * W12.y);
  Result += texture(Source, vec2(Texel12.x, Texel0.y)).rgb * (W12.x * W0.y);
  Result += texture(Source, Texel12).rgb * (W12.x * W12.y);
  Result += texture(Source, vec2(Texel3.x, Texel12.y)).rgb * (W3.x * W12.y);
  Result += texture(Source, vec2(Texel12.x, Texel3.y)).rgb * (W12.x * W3.y);
  return max(Result, vec3(0.0));
}

// Reverse-Z depth -> a world position. `Ndc = (Uv * 2 - 1, Depth)`: Vulkan's NDC is Y-DOWN and the UV
// convention is Y-down as well, so there is deliberately no flip here.
vec3 TaaUnproject(mat4 InvViewProj, vec2 Uv, float Depth)
{
  vec4 Clip = InvViewProj * vec4(Uv * 2.0 - 1.0, Depth, 1.0);
  float W = (abs(Clip.w) < 1.0e-8) ? 1.0 : Clip.w;
  return Clip.xyz / W;
}

// The linear view depth (metres in front of the camera) of one depth-buffer texel.
//
// `Inverse(Projection * View) * vec4(ndc, depth, 1)` is a HOMOGENEOUS point whose `w` is exactly
// `1 / viewDepth` for any perspective matrix (`w = ((far - near) * depth + near) / (far * near)`), so the
// depth test costs one division and needs NO camera position. Deriving the eye point instead from
// `Inverse * vec4(0, 0, 0, 1)` would answer the FAR-PLANE centre -- which makes every relative depth
// comparison collapse and silently disables the whole disocclusion path.
float TaaViewDepth(mat4 InvViewProj, vec2 Uv, float Depth)
{
  vec4 Clip = InvViewProj * vec4(Uv * 2.0 - 1.0, Depth, 1.0);
  return (Clip.w > 1.0e-8) ? (1.0 / Clip.w) : 0.0;
}

vec2 TaaProject(mat4 ViewProj, vec3 World)
{
  vec4 Clip = ViewProj * vec4(World, 1.0);
  float W = (abs(Clip.w) < 1.0e-8) ? 1.0 : Clip.w;
  return (Clip.xy / W) * 0.5 + 0.5;
}
