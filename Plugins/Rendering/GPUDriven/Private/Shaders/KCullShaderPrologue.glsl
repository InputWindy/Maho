#version 450

layout(local_size_x = 64) in;

// Mirrors `FGPUDrivenInstanceGpu` (112 B) and `FGPUDrivenMeshRangeGpu` (80 B), byte for byte.
struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;   // xyz = world centre, w = world radius (<= 0 disables culling)
  uvec4 Meta;    // x = mesh range index, y = UserData, zw = reserved
};

// 80 B, matching `FGPUDrivenMeshRangeGpu`: `uvec4 Range` (FirstIndex / IndexCount / VertexBase / Flags),
// the OBJECT-SPACE AABB the vertex stage decodes the quantized positions with (`Min.w` / `Extent.w` also
// carry the cluster's SelfError / ParentError), and the two local bounding spheres of the Cluster-LOD cut.
// The stride is the whole contract: a 48 B declaration here reads every range past index 0 at the wrong
// offset and writes garbage into the indirect command, which is why the test publishes instances with
// MeshA AND MeshB -- and now also a NanoMesh whose 80 B clusters sit AFTER those ranges.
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

// The TWO tables the cull reads, GENERATED (`std430` storage blocks, literal `binding`, LAYOUT from
// the `.block`): `Shaders/Blocks/InstanceTable.block` (112 B `Instance`, `binding 12`) and
// `Shaders/Blocks/MeshRanges.block` (96 B `MeshRange`, `binding 13`). The `struct`s above stay the
// definitions the kernels are authored against; the `.block`s are `external` records, i.e. they own
// the LAYOUT only -- and `GPUDrivenInternal.h` pins `FGPUDrivenInstanceGpu` /
// `FGPUDrivenMeshRangeGpu` against the generated `Stride` / per-member offsets, so the shader mirror
// and the C++ record are now compared by the BUILD. `BuildCullShaderSource` splices these two texts
// here, in this order, exactly where the hand-written declarations used to sit.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// The command list is written as FIVE uints per entry, which is the exact 20 B stride of
// `VkDrawIndexedIndirectCommand`; a `uvec4`-based struct could not express that stride.
//
// GENERATED: `Shaders/Blocks/DrawCommands.block` (`std430` buffer, literal `binding 14`, a flat word
// array and therefore no record type to mirror). `BuildCullShaderSource` splices it here, where this
// declaration used to sit.
//@MAHO_UBO_BLOCK@
// One counter PER BUCKET (P2.2): the cull pass compacts each render-state bucket independently, so the
// draw stage can issue one multi-draw per bucket instead of sorting the whole visible list.
#define K_BUCKETS 4
// Counters 0..3 = accepted per bucket, 4 = the shared DEFERRED queue counter, 8 / 9 = the two NM-12
// overflow counters (bucket window full / deferred queue full), 10 = the NM-10 normal-cone rejections. The
// tail words were APPENDED, so every pre-existing index -- including the one `DrawIndexedIndirectCount`
// reads -- is unchanged.
// A deferred instance is one the previous-frame pyramid rejected: it must be re-tested against THIS
// frame's pyramid before being dropped, because a camera that turned may have revealed it (Phase 2).
//
// GENERATED: `Shaders/Blocks/DrawCount.block` (`std430` buffer, literal `binding 15`, eleven words).
// `BuildCullShaderSource` splices it here, where the hand-written declaration used to sit, so the
// array length (11 = `K_BUCKETS * 2 + 3`) and the slot are the `.block`'s numbers and not a second
// copy of them. The Phase-2 re-test splices the SAME text at its own marker.
//@MAHO_UBO_BLOCK@

// -- The per-view block: GENERATED, not hand-written ------------------------------------------------
//
// The VIEW block lives in a uniform buffer (`FGPUDrivenCullView`): planes + ViewProj is 160 B, past the
// 128 B push floor, and the occlusion test needs the projection to derive each instance's screen
// rectangle. Its field list, its std140 offsets and its byte size live in ONE place,
// `Shaders/Blocks/CullView.block`; `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) turns that into
// the GLSL declaration + the C++ offsets, and the kernel builder splices the declaration HERE.
//
// The marker below is that splice point, and it is exactly where the hand-written declaration used to
// sit: the position a block is declared at is load-bearing, so the text is substituted into this file
// instead of being appended somewhere convenient. Every kernel that reads this one upload declares the
// WHOLE block (`uPlanes` .. `uNano`); a kernel that declared only a prefix would be a second layout that
// silently becomes a different ABI the moment a field is appended.
//@MAHO_UBO_BLOCK@

// -- The TLAS hierarchy gate (1B) 
//
// `GPUDriven.BvhCull` walked the resident 64 B BVH2 for this view and wrote ONE candidate bit per
// instance. A zero means "the bounding box this instance lives in is outside a frustum plane", which is a
// SUPERSET of what the sphere test below rejects (a sphere is inside its box), so reading the bit can
// only skip work -- it can never change the visible set. When `uBvh.x == 0` the bound texture is a 1x1
// all-ones fallback and the fetch is skipped entirely, which is what makes the fallback path free.
layout(set = 0, binding = 5) uniform usampler2D uBvhMask;
