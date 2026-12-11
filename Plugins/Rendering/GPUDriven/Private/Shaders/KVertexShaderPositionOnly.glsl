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
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

// THE one input this pass binds (UNORM16x4 = 8 B/vertex; the fragment stage is absent).
layout(location = 0) in vec3 aPosition;

// GENERATED: `Shaders/Blocks/DrawPush.block` -- the SAME 96 B range the opaque vertex stage reads, so
// the prepass lands at exactly the depth the opaque pass would have written.
//@MAHO_UBO_BLOCK@

// `invariant gl_Position`: THIS stage writes the depth the colour stage is then TESTED against.
//
// `GPUDriven.DepthPrepass` and `GPUDriven.Draw` evaluate the same position through two different
// programs: `pc.uViewProj * (Inst.Model * vec4(Local, 1.0))` here, `pc.uViewProj * World` there, with
// `World = Inst.Model * vec4(Local, 1.0)`. GLSL lets a compiler CONTRACT that multiplication into FMA
// differently in the two stages, which is a 1-ULP difference in clip-space `z` -- and with the
// prepass contract's `DepthCompareOp::GreaterOrEqual` a single ULP LOW is a fragment the colour pass
// loses (an opaque hole), while a ULP HIGH is a fragment that wins against its own prepass depth (a
// visible z-fight seam). `invariant` is the language's one guarantee that both stages compute the
// identical value, so the prepass and the colour pass cannot disagree about a vertex by construction.
invariant gl_Position;

void main()
{
  const Instance Inst = uInstances[gl_InstanceIndex];
  const MeshRange Range = uRanges[Inst.Meta.x];
  const vec3 Local = Range.Min.xyz + aPosition * Range.Extent.xyz;
  // The multiplication ORDER is part of the contract: the colour stage computes `Inst.Model * vec4(...)`
  // and then `pc.uViewProj *` it, so this stage must not fold the two matrices (`uViewProj * Model`) --
  // that is a different sequence of roundings even with `invariant`.
  const vec4 World = Inst.Model * vec4(Local, 1.0);
  gl_Position = pc.uViewProj * World;
}
