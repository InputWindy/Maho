#version 450

layout(local_size_x = 64) in;

// Both structs mirror the C++ records byte for byte: `FGPUDrivenInstanceGpu` is 112 B and
// `FGPUDrivenMeshRangeGpu` is 80 B. A short declaration here does not fail to compile -- it silently reads
// the previous record's tail, which is exactly how a "closed" two-phase loop stays broken.
struct Instance
{
  mat4  Model;
  vec4  Tint;
  vec4  Bounds;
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

// The THREE storage tables, GENERATED (`std430` blocks with literal bindings, LAYOUT from the
// `.block`s): `InstanceTable` (12), `MeshRanges` (13) and `DrawCommands` (14). The two `struct`s above
// stay the definitions the kernels read; the `.block`s own the layout and `GPUDrivenInternal.h` pins
// the C++ records against it. `BuildPhase2ShaderSource` splices the three texts here, in this order,
// exactly where the hand-written declarations used to sit -- so the Phase-1 cull and this re-test read
// the SAME buffer at the SAME slot by construction, not by two matching literals.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
#define K_BUCKETS 4
// 0..3 = accepted per bucket, 4 = the shared deferred queue counter, 8 / 9 = the NM-12 overflow counters and
// 10 = the NM-10 normal-cone rejection counter (all APPENDED, so `DrawIndexedIndirectCount`'s per-bucket
// offsets and the deferred counter are unchanged).
//
// GENERATED: `Shaders/Blocks/DrawCount.block` (`std430` buffer, literal `binding 15`) -- the SAME text the
// Phase-1 cull splices, so the re-test reads the very words the rejection wrote. `BuildPhase2ShaderSource`
// splices it here, where this declaration used to sit.
//@MAHO_UBO_BLOCK@
// Two sampled pyramids: slot 0 is the one Phase 1 used (the PREVIOUS frame), slot 1 is the one this frame's
// depth produced. `Set 0 sampled slot i` maps to `binding = KMaxUniformBindings + i`, i.e. 4 and 5.
layout(set = 0, binding = 4) uniform sampler2D uHzbPrevious;
layout(set = 0, binding = 5) uniform sampler2D uHzbCurrent;

// -- The per-view block: GENERATED, not hand-written ------------------------------------------------
//
// `Shaders/Blocks/CullView.block` is the ONE declaration of `FGPUDrivenCullView`: its fields, their
// std140 offsets and its 256 B size are produced by `maho_generate_ubo_layout` at build time and spliced
// into this exact position by `BuildPhase2ShaderSource`. The re-test reads the SAME bytes the Phase-1
// cull does, so a field this kernel does not use (`uBvh`, the plan-B `uNano`) is still declared here:
// declaring a prefix of a layout is how `uLod` would silently land on `BvhParams`' offset instead of its
// own, and a whole-block declaration cannot make that mistake.
//@MAHO_UBO_BLOCK@
