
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
//
// Every tap is clamped to the half-texel-safe history range (`[0.5/Size, 1 - 0.5/Size]`, UE 5.6
// `TextureSampling.ush:148-186` / `TSRUpdateHistory.usf:962-975`) and the weighted sum is divided by
// the ACTUAL weight sum (the 2D fold's weights do not sum to 1 away from a texel centre). Catmull-Rom
// has negative lobes: a strong HDR specular can ring a channel below zero, in which case the whole
// pixel falls back to the centre bilinear tap and is finally clamped at 0 (UE 5.6
// `TSRUpdateHistory.usf:1029-1055`).
vec3 TaaCatmullRom5(sampler2D Source, vec2 Uv, vec2 Size)
{
  vec2 SafeSize = max(Size, vec2(1.0));
  vec2 SamplePosition = Uv * SafeSize;
  vec2 Texel1 = floor(SamplePosition - 0.5) + 0.5;
  vec2 Fraction = SamplePosition - Texel1;

  vec2 W0 = Fraction * (-0.5 + Fraction * (1.0 - 0.5 * Fraction));
  vec2 W1 = 1.0 + Fraction * Fraction * (-2.5 + 1.5 * Fraction);
  vec2 W2 = Fraction * (0.5 + Fraction * (2.0 - 1.5 * Fraction));
  vec2 W3 = Fraction * Fraction * (-0.5 + 0.5 * Fraction);

  vec2 W12 = max(W1 + W2, vec2(1.0e-5));
  vec2 UvMin = 0.5 / SafeSize;
  vec2 UvMax = 1.0 - UvMin;
  vec2 Texel0 = clamp((Texel1 - 1.0) / SafeSize, UvMin, UvMax);
  vec2 Texel3 = clamp((Texel1 + 2.0) / SafeSize, UvMin, UvMax);
  vec2 Texel12 = clamp((Texel1 + W2 / W12) / SafeSize, UvMin, UvMax);

  float Weight0 = W0.x * W12.y;
  float Weight1 = W12.x * W0.y;
  float Weight2 = W12.x * W12.y;
  float Weight3 = W3.x * W12.y;
  float Weight4 = W12.x * W3.y;
  float WeightSum = Weight0 + Weight1 + Weight2 + Weight3 + Weight4;

  vec3 Result  = texture(Source, vec2(Texel0.x, Texel12.y)).rgb * Weight0;
  Result += texture(Source, vec2(Texel12.x, Texel0.y)).rgb * Weight1;
  Result += texture(Source, Texel12).rgb * Weight2;
  Result += texture(Source, vec2(Texel3.x, Texel12.y)).rgb * Weight3;
  Result += texture(Source, vec2(Texel12.x, Texel3.y)).rgb * Weight4;
  Result /= max(WeightSum, 1.0e-5);

  if (any(lessThan(Result, vec3(0.0))))
  {
    Result = texture(Source, clamp(Uv, UvMin, UvMax)).rgb;
  }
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

// The AABB ray clip of UE 5.6 `TemporalAA.usf:644-682`. It walks the segment History -> Current and
// stops where it first enters the box, so a clipped history keeps the HUE of the current pixels instead
// of being pulled to the box corner by a per-channel clamp. The direction is protected against a zero
// component while keeping its SIGN: `1.0 / 0.0` is inf and the saturate would poison the pixel.
vec3 TaaClipAabb(vec3 BoxMin, vec3 BoxMax, vec3 History, vec3 Current)
{
  vec3 Direction = Current - History;
  // GLSL has no portable `copysign` here; select the sign explicitly so a killed component keeps its
  // direction (both a +0.0 and a -0.0 direction resolve to +1e-5, exactly like the CPU mirror).
  vec3 SafeDirection = vec3(
    abs(Direction.x) < 1.0e-5 ? ((Direction.x < 0.0) ? -1.0e-5 : 1.0e-5) : Direction.x,
    abs(Direction.y) < 1.0e-5 ? ((Direction.y < 0.0) ? -1.0e-5 : 1.0e-5) : Direction.y,
    abs(Direction.z) < 1.0e-5 ? ((Direction.z < 0.0) ? -1.0e-5 : 1.0e-5) : Direction.z);
  vec3 InverseDirection = 1.0 / SafeDirection;
  vec3 Enter = min((BoxMin - History) * InverseDirection, (BoxMax - History) * InverseDirection);
  float ClipBlend = max(max(Enter.x, Enter.y), Enter.z);
  return mix(History, Current, clamp(ClipBlend, 0.0, 1.0));
}

// The largest screen-space velocity disagreement, in PIXELS, between `Texel` and its 3x3 neighbourhood.
// UE 5.6 `TSRDepthVelocityAnalysis.ush:541-600` measures the same reprojection edge and rejects a
// history lookup that crosses a motion boundary. A coherent (or zero) field returns exactly 0.
float TaaVelocityDiscontinuity(sampler2D Velocity, ivec2 Texel, vec2 Size)
{
  ivec2 SafeSize = ivec2(max(Size, vec2(1.0)));
  ivec2 Hi = SafeSize - 1;
  ivec2 CenterTexel = clamp(Texel, ivec2(0), Hi);
  vec2 Center = texelFetch(Velocity, CenterTexel, 0).rg;
  float Largest = 0.0;
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      ivec2 SampleTexel = clamp(CenterTexel + ivec2(OffsetX, OffsetY), ivec2(0), Hi);
      vec2 Neighbour = texelFetch(Velocity, SampleTexel, 0).rg;
      Largest = max(Largest, length((Neighbour - Center) * max(Size, vec2(1.0))));
    }
  }
  return Largest;
}
