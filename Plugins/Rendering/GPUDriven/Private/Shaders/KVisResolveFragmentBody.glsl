
struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

struct MeshRange
{
  uvec4 Range;
  vec4  Min;
  vec4  Extent;
  vec4  LocalBounds;
  vec4  ParentBounds;
  uvec4 Material;     // W3-4: x = PackedNormalCone, y = MaterialInstanceId, z = VertexFactoryType, w = Flags
};

// The FOUR Set 0 storage-buffer slots, all of them read-only: instances (12), ranges (13), the index pool
// (14) and the COMBINED 16 B vertex stream (15, position + normal + UV0 interleaved).
// GENERATED: `Shaders/Blocks/InstanceTable.block` (12) and `Shaders/Blocks/MeshRanges.block` (13), in
// this order; the index pool (14) and the combined vertex stream (15) below are still declared by hand
// because their two siblings in the auxiliary thin-normal pass sit at DIFFERENT slots, so they are not
// one shared block yet. `BuildVisResolveFragmentSource` splices these two, then the resolve block.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(set = 0, binding = 14) readonly buffer IndexPool { uint uIndices[]; };
layout(set = 0, binding = 15) readonly buffer VisVertexPool { uvec4 uVertices[]; };

// THE RESOLVE BLOCK: GENERATED (`Shaders/Blocks/ResolveView.block`, 3 744 B = 160 B of view rows + 32 x
// 112 B inline material records), spliced by `BuildVisResolveFragmentSource` at the marker below -- the
// exact lexical position this stage used to declare it in, together with its own `struct Material`. The
// generator emits the record definition BEFORE the block, and `struct Material` is deliberately NOT
// written above any more: this source has no other `Material` (the forward stage's belongs to
// `KFragmentShaderBodyPart1.glsl`, which is a DIFFERENT assembled source), so one definition from one
// `.block` serves both this stage and `GPUDriven.EmitThinNormalRoughness`.
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec4 oColor;

vec3 DecodePosition(uvec2 Quantized, vec3 Min, vec3 Extent)
{
  const vec3 Unit = vec3(float(Quantized.x & 0xFFFFu), float(Quantized.x >> 16u),
                         float(Quantized.y & 0xFFFFu)) * (1.0 / 65535.0);
  return Min + Unit * Extent;
}

vec3 DecodeOctahedral(uint Packed)
{
  int RawX = int(Packed & 0xFFFFu);
  int RawY = int(Packed >> 16u);
  RawX = (RawX >= 32768) ? (RawX - 65536) : RawX;
  RawY = (RawY >= 32768) ? (RawY - 65536) : RawY;
  const vec2 Encoded = vec2(float(RawX), float(RawY)) * (1.0 / 32767.0);
  vec3 N = vec3(Encoded, 1.0 - abs(Encoded.x) - abs(Encoded.y));
  if (N.z < 0.0)
  {
    N.x = (1.0 - abs(Encoded.y)) * (Encoded.x >= 0.0 ? 1.0 : -1.0);
    N.y = (1.0 - abs(Encoded.x)) * (Encoded.y >= 0.0 ? 1.0 : -1.0);
  }
  return normalize(N);
}

vec2 DecodeUV(uint Packed)
{
  // IEEE binary16 x2 (`VK_FORMAT_R16G16_SFLOAT`): the UV stream may TILE (a floor spans [-3.98, +4.46]
  // on the factory level), which the old UNORM16 decode could not represent -- it clamped to [0, 1] and
  // every tiling surface sampled the border texel. `unpackHalf2x16` is the exact inverse of `PackUV`.
  return unpackHalf2x16(Packed);
}

// Clip -> FRAMEBUFFER pixel coordinates, i.e. the same mapping `gl_FragCoord` uses (Vulkan's Y points down).
vec2 ToScreen(vec4 Clip)
{
  const vec2 Ndc = Clip.xy / max(Clip.w, 1.0e-7);
  return vec2((Ndc.x * 0.5 + 0.5) * uResolve.uScreen.x, (0.5 - Ndc.y * 0.5) * uResolve.uScreen.y);
}

void main()
{
  const ivec2 Pixel = ivec2(gl_FragCoord.xy);
  const uvec2 Vis = texelFetch(uVisBuffer, Pixel, 0).rg;
  if (Vis.x == 0u)
  {
    discard; // sky / background: the cleared colour target is the answer
  }

  const uint InstId  = Vis.x - 1u;
  const uint RangeId = Vis.y >> 16u;
  const uint TriId   = Vis.y & 0xFFFFu;

  // NM-16a: the ceiling is the range count the CPU REALLY uploaded (`uView.uParams.z`), not a hard-coded
  // 4096. The writer packs the range id into 16 bits, so the old constant silently dropped every cluster
  // above it while still dereferencing a corrupt id below it.
  //
  // An id that still does not fit can only come from a stale / corrupt visibility buffer, and it is NOT
  // swallowed: the pixel is shaded the diagnostic MAGENTA (`1,0,1`) so a capture shows exactly which
  // pixels were rejected, instead of them quietly keeping the cleared background.
  if (InstId >= uint(uResolve.uParams.x) || RangeId >= uint(uResolve.uParams.z))
  {
    oColor = vec4(1.0, 0.0, 1.0, 1.0);
    return;
  }

  const Instance  Inst  = uInstances[InstId];
  const MeshRange Range = uRanges[RangeId];
  const uint      Base  = Range.Range.x + TriId * 3u;
  const uint      VertexBase = Range.Range.z;
  const uint      Index0 = uIndices[Base + 0u];
  const uint      Index1 = uIndices[Base + 1u];
  const uint      Index2 = uIndices[Base + 2u];

  const uvec4 V0 = uVertices[VertexBase + Index0];
  const uvec4 V1 = uVertices[VertexBase + Index1];
  const uvec4 V2 = uVertices[VertexBase + Index2];

  const vec3 P0 = (Inst.Model * vec4(DecodePosition(V0.xy, Range.Min.xyz, Range.Extent.xyz), 1.0)).xyz;
  const vec3 P1 = (Inst.Model * vec4(DecodePosition(V1.xy, Range.Min.xyz, Range.Extent.xyz), 1.0)).xyz;
  const vec3 P2 = (Inst.Model * vec4(DecodePosition(V2.xy, Range.Min.xyz, Range.Extent.xyz), 1.0)).xyz;

  const mat3 NormalBasis = mat3(Inst.Model);
  // The SAME normal matrix the forward vertex stage uses (see `KVertexShaderBody`): the cofactor matrix
  // `transpose(inverse(B))`, with the degenerate-determinant fallback. Without it a non-uniformly scaled
  // instance shades with a normal that is no longer perpendicular to its own surface, and the per-triangle
  // normals below would disagree with the ones the rasteriser interpolated.
  const float NormalDet = determinant(NormalBasis);
  const mat3  NormalMatrix = (abs(NormalDet) > 1.0e-12) ? transpose(inverse(NormalBasis)) : NormalBasis;
  const vec3 N0 = normalize(NormalMatrix * DecodeOctahedral(V0.z));
  const vec3 N1 = normalize(NormalMatrix * DecodeOctahedral(V1.z));
  const vec3 N2 = normalize(NormalMatrix * DecodeOctahedral(V2.z));

  const vec2 UV0 = DecodeUV(V0.w);
  const vec2 UV1 = DecodeUV(V1.w);
  const vec2 UV2 = DecodeUV(V2.w);

  const vec4 Clip0 = uResolve.uViewProj * vec4(P0, 1.0);
  const vec4 Clip1 = uResolve.uViewProj * vec4(P1, 1.0);
  const vec4 Clip2 = uResolve.uViewProj * vec4(P2, 1.0);

  const vec2 S0 = ToScreen(Clip0);
  const vec2 S1 = ToScreen(Clip1);
  const vec2 S2 = ToScreen(Clip2);
  const vec2 P  = gl_FragCoord.xy;

  // Screen-space barycentrics of this pixel: `D` is twice the signed area, so it is the exact inverse of the
  // affine map from the triangle to the barycentric simplex.
  const float D = (S1.y - S2.y) * (S0.x - S2.x) + (S2.x - S1.x) * (S0.y - S2.y);
  if (abs(D) < 1.0e-9)
  {
    discard; // a degenerate triangle covers no pixel; never divide by it
  }
  const vec2  G0 = vec2(S1.y - S2.y, S2.x - S1.x) / D;
  const vec2  G1 = vec2(S2.y - S0.y, S0.x - S2.x) / D;
  const vec2  G2 = -G0 - G1;
  const float B0 = dot(G0, P - S2);
  const float B1 = dot(G1, P - S2);
  const float B2 = 1.0 - B0 - B1;

  // Perspective correction: `b_i / w_i` normalized by their sum is the exact 1/w-weighted interpolation.
  const float W0 = 1.0 / max(Clip0.w, 1.0e-7);
  const float W1 = 1.0 / max(Clip1.w, 1.0e-7);
  const float W2 = 1.0 / max(Clip2.w, 1.0e-7);
  const float Sum = B0 * W0 + B1 * W1 + B2 * W2;
  if (Sum <= 0.0)
  {
    discard;
  }
  const float A0 = B0 * W0 / Sum;
  const float A1 = B1 * W1 / Sum;
  const float A2 = B2 * W2 / Sum;

  const vec3 N     = normalize(N0 * A0 + N1 * A1 + N2 * A2);
  const vec2 UV    = UV0 * A0 + UV1 * A1 + UV2 * A2;

  // ANALYTICAL screen-space derivatives. For A(p) = n(p) / d(p) with n = sum(b_i a_i), d = sum(b_i w_i):
  //   dA/dp = (dn * d - n * dd) / d^2,  dn = sum(g_i a_i),  dd = sum(g_i w_i)
  // where `g_i` are the CONSTANT gradients of the screen-space barycentrics. This is exact for the
  // perspective-correct interpolation, which a `dFdx(UV)` in a full-screen pass can never be.
  const vec2  GradientN = G0 * (UV0.x * W0) + G1 * (UV1.x * W1) + G2 * (UV2.x * W2);
  const vec2  GradientD = G0 * W0 + G1 * W1 + G2 * W2;
  const float Nx        = UV0.x * W0 * B0 + UV1.x * W1 * B1 + UV2.x * W2 * B2;
  const vec2  DuvDx     = (GradientN * Sum - Nx * GradientD) / (Sum * Sum);
  const vec2  GradientNy = G0 * (UV0.y * W0) + G1 * (UV1.y * W1) + G2 * (UV2.y * W2);
  const float Ny        = UV0.y * W0 * B0 + UV1.y * W1 * B1 + UV2.y * W2 * B2;
  const vec2  DuvDy     = (GradientNy * Sum - Ny * GradientD) / (Sum * Sum);

  // The inline material table: `Inst.Meta.w` is the registered `MaterialId`, and the CPU uploads only the
  // live prefix (a scene with more materials than the block holds never reaches this pass).
  const uint MaterialIndex = min(Inst.Meta.w & 0xFFFFu, uint(31));
  const Material Mat = uResolve.uMaterials[MaterialIndex];
  vec3 Albedo = vec3(1.0);
#ifdef GD_BINDLESS_MATERIALS
  // EXACT unsigned compare: the "no texture" sentinel is 0xFFFFFFFFu, which a float could not carry.
  if (Mat.AlbedoSlot != 0xFFFFFFFFu)
  {
    Albedo = textureGrad(uAlbedo[nonuniformEXT(Mat.AlbedoSlot)], UV, DuvDx, DuvDy).rgb;
  }
#endif

  // F3 / 3A-3: the SAME emission the forward fragment stage computes, so a visibility-buffer frame and a
  // forward frame agree pixel for pixel (the two tracks must not diverge on the level's dominant light
  // source). Gate: flag bit 2 AND a live slot, exactly like the normal / ORM samples below.
  vec3 EmissiveRadiance = Mat.Emissive.rgb * Mat.Emissive.a;
#ifdef GD_BINDLESS_MATERIALS
  if ((Mat.Flags & 4u) != 0u && Mat.EmissiveExtra.x != 0xFFFFFFFFu)
  {
    const vec3 EmissiveSample = pow(clamp(
      textureGrad(uAlbedo[nonuniformEXT(Mat.EmissiveExtra.x)], UV, DuvDx, DuvDy).rgb, 0.0, 1.0),
      vec3(2.2));
    const vec3 EmissiveTint = (dot(Mat.Emissive.rgb, Mat.Emissive.rgb) > 1.0e-6)
      ? Mat.Emissive.rgb : vec3(1.0);
    EmissiveRadiance = EmissiveSample * EmissiveTint * Mat.Emissive.a;
  }
#endif

  const vec3 L = normalize(uResolve.uLightDir.xyz);
  const float NdotL = max(dot(N, L), 0.0);
  vec3 Linear = vec3(0.0);
  if (uResolve.uReserved.x > 0.5)
  {
    // `bLinearOutput`: the SAME physical linear HDR the forward path emits -- sRGB-decode the albedo
    // (it is authored gamma-encoded), light with the hemisphere sky ambient instead of the 0.22 wash, and
    // write the un-clamped value so the caller's tone mapper is the ONLY transfer function applied.
    vec3 AlbedoLinear = Albedo;
#ifdef GD_BINDLESS_MATERIALS
    AlbedoLinear = pow(clamp(Albedo, 0.0, 1.0), vec3(2.2));
#endif
    const vec3 LinearAlbedo = Mat.BaseColor.rgb * Inst.Tint.rgb * AlbedoLinear;
    const vec3 GroundSky = mix(vec3(0.10, 0.09, 0.075), vec3(0.12, 0.14, 0.18), N.y * 0.5 + 0.5);
    Linear = LinearAlbedo * (NdotL + GroundSky) + EmissiveRadiance;
    oColor = vec4(max(Linear, vec3(0.0)), clamp(Inst.Tint.a, 0.0, 1.0));
    return;
  }
  Linear = Mat.BaseColor.rgb * Albedo * Inst.Tint.rgb * (0.22 + 0.78 * NdotL)
         + EmissiveRadiance;
  oColor = vec4(pow(clamp(Linear, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2)),
    clamp(Inst.Tint.a, 0.0, 1.0));
}
