#version 450

layout(set = 0, binding = 4) uniform usampler2D uVisBuffer;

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
  uvec4 Material;
};

// GENERATED: `Shaders/Blocks/InstanceTable.block` (12) and `Shaders/Blocks/MeshRanges.block` (13).
// `BuildThinNormalFragmentSource` splices these two, then the resolve block at its own marker.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(set = 0, binding = 14) readonly buffer IndexPool { uint uIndices[]; };
layout(set = 0, binding = 15) readonly buffer VisVertexPool { uvec4 uVertices[]; };

// The SAME block `GPUDriven.VisResolve` binds (it is already uploaded once per view per frame), declared up
// to the inline material table: the auxiliary pass reads the roughness out of it.
//
// GENERATED: `Detail::KResolveBlockGlsl` from `Shaders/Blocks/ResolveView.block` -- the SAME 3 744 B text
// `KVisResolveFragmentBody.glsl` splices, record definition included, so the two stages cannot disagree
// about a byte. This file used to carry its own `struct Material` plus a truncated-looking copy of the
// block; both are gone.
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec4 oThin;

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
    discard; // background: the auxiliary target keeps whatever the caller cleared it to
    return;
  }
  const uint InstId  = Vis.x - 1u;
  const uint RangeId = Vis.y >> 16u;
  const uint TriId   = Vis.y & 0xFFFFu;
  if (InstId >= uint(uResolve.uParams.x) || RangeId >= uint(uResolve.uParams.z))
  {
    discard;
    return;
  }

  const Instance  Inst  = uInstances[InstId];
  const MeshRange Range = uRanges[RangeId];
  const uint Base = Range.Range.x + TriId * 3u;
  const uint VertexBase = Range.Range.z;
  const uvec4 V0 = uVertices[VertexBase + uIndices[Base + 0u]];
  const uvec4 V1 = uVertices[VertexBase + uIndices[Base + 1u]];
  const uvec4 V2 = uVertices[VertexBase + uIndices[Base + 2u]];

  const vec3 P0 = (Inst.Model * vec4(DecodePosition(V0.xy, Range.Min.xyz, Range.Extent.xyz), 1.0)).xyz;
  const vec3 P1 = (Inst.Model * vec4(DecodePosition(V1.xy, Range.Min.xyz, Range.Extent.xyz), 1.0)).xyz;
  const vec3 P2 = (Inst.Model * vec4(DecodePosition(V2.xy, Range.Min.xyz, Range.Extent.xyz), 1.0)).xyz;

  const mat3 Basis = mat3(Inst.Model);
  const float Det = determinant(Basis);
  const mat3 NormalMatrix = (abs(Det) > 1.0e-12) ? transpose(inverse(Basis)) : Basis;
  const vec3 N0 = normalize(NormalMatrix * DecodeOctahedral(V0.z));
  const vec3 N1 = normalize(NormalMatrix * DecodeOctahedral(V1.z));
  const vec3 N2 = normalize(NormalMatrix * DecodeOctahedral(V2.z));

  const vec4 Clip0 = uResolve.uViewProj * vec4(P0, 1.0);
  const vec4 Clip1 = uResolve.uViewProj * vec4(P1, 1.0);
  const vec4 Clip2 = uResolve.uViewProj * vec4(P2, 1.0);
  const vec2 S0 = ToScreen(Clip0);
  const vec2 S1 = ToScreen(Clip1);
  const vec2 S2 = ToScreen(Clip2);
  const vec2 P  = gl_FragCoord.xy;

  const float D = (S1.y - S2.y) * (S0.x - S2.x) + (S2.x - S1.x) * (S0.y - S2.y);
  if (abs(D) < 1.0e-9)
  {
    discard;
  }
  const vec2 G0 = vec2(S1.y - S2.y, S2.x - S1.x) / D;
  const vec2 G1 = vec2(S2.y - S0.y, S0.x - S2.x) / D;
  const float B0 = dot(G0, P - S2);
  const float B1 = dot(G1, P - S2);
  const float B2 = 1.0 - B0 - B1;

  const float W0 = 1.0 / max(Clip0.w, 1.0e-7);
  const float W1 = 1.0 / max(Clip1.w, 1.0e-7);
  const float W2 = 1.0 / max(Clip2.w, 1.0e-7);
  const float Sum = B0 * W0 + B1 * W1 + B2 * W2;
  if (Sum <= 0.0)
  {
    discard;
  }
  const vec3 N = normalize(N0 * (B0 * W0 / Sum) + N1 * (B1 * W1 / Sum) + N2 * (B2 * W2 / Sum));

  // The inline material table is the SAME one the resolve shades with, so the roughness the auxiliary target
  // publishes can never disagree with the colour the resolve wrote.
  const Material Mat = uResolve.uMaterials[min(Inst.Meta.w & 0xFFFFu, uint(31))];
  oThin = vec4(N * 0.5 + 0.5, clamp(Mat.Roughness, 0.0, 1.0));
}
