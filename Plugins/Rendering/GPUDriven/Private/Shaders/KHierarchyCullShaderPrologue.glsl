#version 450

layout(local_size_x = 64) in;

// The 112 B instance / 96 B mesh range records, byte for byte (`FGPUDrivenInstanceGpu` /
// `FGPUDrivenMeshRangeGpu`). The stride IS the contract, so this file repeats them verbatim.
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
  uvec4 Material;     // x = PackedNormalCone, y = MaterialInstanceId, z = VertexFactoryType, w = CustomFlags
};

// The 128 B node record (`FNanoHierarchyNode`), field by field. A shifted field would make the traversal
// read another node's children -- a wrong picture with ZERO validation errors.
struct HierNode
{
  vec4  uLodBounds[4]; // 0..64   per-child LOD sphere (object space)
  vec4  uNodeBounds;   // 64..80  this node's own conservative sphere
  uvec4 uChildren;     // 80..96  x = ChildrenStartIndex, y = NumChildren, z = FirstCluster, w = ClusterCount
  uvec4 uErrors0;      // 96..112 x/y = MinLODError / MaxParentLODError (bit casts), z/w = child errors 0/1
  uvec4 uErrors1;      // 112..128 x/y = child errors 2/3, z/w = reserved
};

// GENERATED: `Shaders/Blocks/InstanceTable.block` (12) and `Shaders/Blocks/MeshRanges.block` (13), the
// same two storage blocks the flat cull reads, spliced here in this order by
// `BuildHierarchyCullShaderSource`. The node layer resolves an instance's range from the SAME tables,
// so a stride change must move both kernels at once -- which is what one `.block` guarantees.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// The candidate mask lives INSIDE the per-view command buffer the cull pass already owns, at word
// `bucketCapacity * 21`: no extra descriptor, no extra allocation, and the RDG's UAV barrier between this
// pass and the cull orders the write against the read.
//
// GENERATED: `Shaders/Blocks/HierarchyMask.block` (slot 2, `binding 14`), spliced here by
// `BuildHierarchyCullShaderSource` -- the third of the three blocks this prologue declares.
//@MAHO_UBO_BLOCK@
// Record `[0, 64)` = ONE descriptor per ASSET SLOT (`uNodeBounds = (FirstNode, NodeCount, RootCount,
// FirstRangeId)`, `uChildren.x = ClusterCount`); every node record follows. ONE struct covers both roles,
// which is what keeps a descriptor read a plain array index instead of a second buffer.
layout(set = 0, binding = 15) readonly buffer HierarchyNodes { HierNode uNodes[]; };

// -- The per-view block: GENERATED, not hand-written ------------------------------------------------
//
// `Shaders/Blocks/CullView.block` is the ONE declaration of `FGPUDrivenCullView`; `maho_generate_ubo_layout`
// turns it into the offsets + the GLSL declaration, and `BuildHierarchyCullShaderSource` splices the
// declaration at this position. The node layer prunes against the very bytes the flat cull reads, so it
// declares the WHOLE block rather than the seven members it happens to touch.
//@MAHO_UBO_BLOCK@

// The WHOLE multi-level HZB the traversal prunes against (the all-far 1x1 fallback when disarmed).
layout(set = 0, binding = 4) uniform sampler2D uHzb;
