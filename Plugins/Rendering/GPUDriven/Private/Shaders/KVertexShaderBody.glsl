
struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

// QUANTIZED inputs (P1.3): UNORM16 xyz inside the mesh AABB, octahedral SNORM16 normal, UNORM16 UVs.
layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec2 aNormal;
layout(location = 2) in vec2 aUV;
#ifdef GD_VERTEX_TANGENT
layout(location = 3) in vec4 aTangent;
#endif
#ifdef GD_VERTEX_COLOR
layout(location = 5) in vec4 aColor;
#endif

struct MeshRange
{
  uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags (bit 0 = ClusterLOD)
  vec4  Min;          // xyz = object-space AABB minimum, w = SelfError
  vec4  Extent;       // xyz = object-space AABB extent, w = ParentError
  vec4  LocalBounds;  // xyz = cluster local sphere centre, w = radius
  vec4  ParentBounds; // xyz = parent group local sphere centre, w = radius
  // W3-4: the APPENDED material / normal-cone row (record 80 -> 96 B, `FGPUDrivenMeshRangeGpu`). It is
  // declared in EVERY mirror of this struct on purpose: the stride is the whole contract, so a shader that
  // skipped this row would read every range past index 0 at the wrong offset.
  //   .x = PackedNormalCone (octahedral axis + cos(halfAngle), `NanoPackNormalCone`)
  //   .y = MaterialInstanceId, .z = VertexFactoryType, .w = CustomFlags
  uvec4 Material;
};

// GENERATED: `Shaders/Blocks/InstanceTable.block` (12) and `Shaders/Blocks/MeshRanges.block` (13).
// The two `struct`s above stay the definitions this stage is authored against; the `.block`s own the
// LAYOUT and `BuildVertexShaderSource` splices their texts here, in this order.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

// The inverse of `EncodeOctahedralNormal` in `IGPUDriven.h` (same fold, same normalize).
vec3 DecodeOctahedral(vec2 Encoded)
{
  vec3 N = vec3(Encoded, 1.0 - abs(Encoded.x) - abs(Encoded.y));
  if (N.z < 0.0)
  {
    N.x = (1.0 - abs(Encoded.y)) * (Encoded.x >= 0.0 ? 1.0 : -1.0);
    N.y = (1.0 - abs(Encoded.x)) * (Encoded.y >= 0.0 ? 1.0 : -1.0);
  }
  return normalize(N);
}

// GENERATED: `Shaders/Blocks/DrawPush.block` (96 B, the `FGPUDrivenDrawPush` range the fragment stage
// pushes too -- ONE upload, two stages). `BuildVertexShaderSource` splices it here.
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec3 vNormal;
layout(location = 1) out vec3 vWorld;
layout(location = 2) out vec4 vTint;
layout(location = 3) out vec2 vUV;
// Flat: a material id must never be interpolated across a triangle.
layout(location = 4) flat out uint vMaterial;
#ifdef GD_VERTEX_COLOR
// The interpolated vertex colour (location 5, the canonical `Color` location). The fragment stage
// multiplies it in, so a blue vertex stream is visible in a pixel readback.
layout(location = 5) out vec4 vVertexColor;
#endif
#ifdef GD_VERTEX_TANGENT
// The world-space tangent frame axis (`location = 3` in, `location = 6` out). It is forwarded to the
// fragment stage so the stream is CONSUMED by the interface: a vertex attribute the shader never reads
// is dead code that glslang removes, and the validation layer then reports the pipeline's unused
// `location = 3` binding as a warning.
layout(location = 6) out vec4 vTangent;
#endif
// W2B.4b: THE MIRROR SIGN (`location = 7`), and why it is a separate varying instead of a fragment-side
// `determinant(mat3(...))`: a converted level carries 629 MIRRORED instances (`isMirrored: true`, e.g.
// `SM_ControlRoom*` built as `(-1, 1, 1)`), and a negative-determinant transform REVERSES the winding the
// rasteriser sees. The hardware's `gl_FrontFacing` therefore reports `false` for what is really the mesh's
// FRONT face -- and the back-face normal flip below then negated a correct normal, pushing all 629 of those
// surfaces' normals INSIDE the wall (`N.L < 0` everywhere) and rendering them black. The vertex stage is
// the only place that holds `Inst.Model`, so it publishes the sign of the basis determinant and the
// fragment stage converts `gl_FrontFacing` into a REAL front-face test with it.
layout(location = 7) out float vMirrorSign;

// `invariant gl_Position`: the colour pass is depth-TESTED against the image `GPUDriven.DepthPrepass`
// wrote with `KVertexShaderPositionOnly.glsl` for the SAME frame and the SAME view. Both stages evaluate
// `pc.uViewProj * (Inst.Model * vec4(Local, 1.0))`; `invariant` forbids the compiler from contracting one
// of them into FMA and not the other, which is what keeps the colour fragment's depth bit-identical to
// the depth the prepass stored -- the precondition the `GreaterOrEqual` compare (UE's
// `CF_DepthNearOrEqual`) exists for.
invariant gl_Position;

void main()
{
  const Instance Inst = uInstances[gl_InstanceIndex];
  const MeshRange Range = uRanges[Inst.Meta.x];
  // Dequantize: the UNORM16 attribute arrives normalized in [0, 1], so `Min + t * Extent` reconstructs the
  // object-space position at sub-millimetre precision.
  const vec3 Local = Range.Min.xyz + aPosition * Range.Extent.xyz;
  const vec4 World = Inst.Model * vec4(Local, 1.0);
  // THE normal matrix, not `mat3(Model)`: under a NON-UNIFORM scale (a tree squashed to (1, 2, 1), a rock
  // stretched to (3, 1, 1)) the model basis shears a normal off the surface, and the lighting then reports
  // a face as sun-lit that is really facing away. `transpose(inverse(B))` is the cofactor matrix the normal
  // transform is DEFINED as, so the reconstructed normal stays perpendicular to the transformed surface for
  // ANY affine transform. The determinant guard keeps a degenerate (zero-scale) instance from producing
  // NaNs: falling back to the basis there is what the old code did, so a degenerate instance renders the
  // same rather than poisoning every pixel of its triangle with NaN.
  const mat3 Basis  = mat3(Inst.Model);
  const float Det   = determinant(Basis);
  const mat3 NormalMatrix = (abs(Det) > 1.0e-12) ? transpose(inverse(Basis)) : Basis;
  vNormal = NormalMatrix * DecodeOctahedral(aNormal);
  vWorld  = World.xyz;
  vTint   = Inst.Tint;
  vUV       = aUV;
  vMaterial = (Inst.Meta.w & 0xFFFFu);
#ifdef GD_VERTEX_COLOR
  vVertexColor = aColor;
#endif
#ifdef GD_VERTEX_TANGENT
  vTangent = vec4(normalize(NormalMatrix * aTangent.xyz), aTangent.w);
#endif
  // `Det < 0` == an ODD number of negative scale axes == the winding is mirrored, i.e. the rasteriser's
  // `gl_FrontFacing` is INVERTED for this whole instance. `-1` is the one bit of information the fragment
  // stage cannot recover (it has no model matrix), so it travels as a smooth varying: the sign is constant
  // across the triangle, so interpolation reproduces it exactly.
  vMirrorSign = (Det < 0.0) ? -1.0 : 1.0;
  gl_Position = pc.uViewProj * World;
}
