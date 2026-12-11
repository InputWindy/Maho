#version 450

struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

struct MeshRange
{
  uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags
  vec4  Min;          // xyz = object-space AABB minimum, w = SelfError
  vec4  Extent;       // xyz = object-space AABB extent, w = ParentError
  vec4  LocalBounds;
  vec4  ParentBounds;
  uvec4 Material;     // W3-4: x = PackedNormalCone, y = MaterialInstanceId, z = VertexFactoryType, w = Flags
};

// GENERATED: `Shaders/Blocks/InstanceTable.block` (12) and `Shaders/Blocks/MeshRanges.block` (13).
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// The REAL index pool (read through the identity draw below) and the combined 16 B vertex stream.
layout(set = 0, binding = 14) readonly buffer IndexPool { uint uIndices[]; };
layout(set = 0, binding = 15) readonly buffer VisVertexPool { uvec4 uVertices[]; };

// GENERATED: `Shaders/Blocks/DrawPush.block` -- the same 96 B range the forward vertex stage reads, so
// the identity draw lands exactly where the forward pass would put it.
//@MAHO_UBO_BLOCK@

// FLAT on purpose: the identity of the instance, its cluster and its TRIANGLE must reach the fragment stage
// unchanged (interpolating them would be a bug, not a precision loss).
layout(location = 0) flat out uint vInstanceId;
layout(location = 1) flat out uint vRangeId;
layout(location = 2) flat out uint vTriangleId;

// `invariant gl_Position`: this stage WRITES `Scene3DDepth` for the visibility-buffer path, and the depth
// attachment it tests against is the one `GPUDriven.DepthPrepass` filled through
// `KVertexShaderPositionOnly.glsl` with the identical expression. Same contract as the forward vertex
// stage: one ULP of difference between the two programs is one opaque fragment lost or one z-fight seam.
invariant gl_Position;

vec3 DecodePosition(uvec2 Quantized, vec3 Min, vec3 Extent)
{
  const vec3 Unit = vec3(float(Quantized.x & 0xFFFFu), float(Quantized.x >> 16u),
                         float(Quantized.y & 0xFFFFu)) * (1.0 / 65535.0);
  return Min + Unit * Extent;
}

void main()
{
  const Instance Inst = uInstances[gl_InstanceIndex];
  const MeshRange Range = uRanges[Inst.Meta.x];

  // THE identity-draw trick: the draw's index buffer is `identity[i] == i`, so the rasterizer's
  // `gl_VertexIndex` is `VertexBase + FirstIndex + corner` and the corner index falls out with one
  // subtraction. `corner / 3` IS the primitive id, computed here instead of read from `gl_PrimitiveID`
  // (which Vulkan only allows with the `geometryShader` feature enabled).
  const uint Corner = uint(gl_VertexIndex) - (Range.Range.z + Range.Range.x);
  const uint Vertex = uIndices[Range.Range.x + Corner];
  const vec3 Local  = DecodePosition(uVertices[Range.Range.z + Vertex].xy, Range.Min.xyz,
                                     Range.Extent.xyz);

  vInstanceId = uint(gl_InstanceIndex);
  vRangeId    = Inst.Meta.x;
  vTriangleId = Corner / 3u;
  gl_Position = pc.uViewProj * (Inst.Model * vec4(Local, 1.0));
}
