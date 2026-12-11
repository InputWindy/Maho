#version 450
layout(local_size_x = 64) in;

struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;   // xyz = world centre, w = world radius (<= 0 disables culling)
  uvec4 Meta;    // x = first mesh range, y = UserData, z = bucket, w = material | slot | flag
};

struct MeshRange
{
  uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags
  vec4  Min;
  vec4  Extent;
  vec4  LocalBounds;
  vec4  ParentBounds;
  uvec4 Material;
};

// The 128 B node record (`FNanoHierarchyNode`), field by field (see `KHierarchyCullShaderPrologue`).
struct HierNode
{
  vec4  uLodBounds[4];
  vec4  uNodeBounds;   // xyz = node sphere (object space), w = radius
  uvec4 uChildren;     // x = ChildrenStartIndex, y = NumChildren, z = FirstCluster, w = ClusterCount
  uvec4 uErrors0;      // x / y = MinLODError / MaxParentLODError (bit casts), z / w = child errors 0/1
  uvec4 uErrors1;
};

// -- The per-view block: GENERATED, not hand-written ------------------------------------------------
//
// Every plan-B kernel shares ONE `FGPUDrivenCullView` upload with the flat cull, so its declaration comes
// from `Shaders/Blocks/CullView.block` (`maho_generate_ubo_layout`) and each of the four builders splices
// it at this position. The block is 256 B with `uNano` last: this file used to spell all eight members by
// hand, which is eight members that could drift from the upload.
//@MAHO_UBO_BLOCK@

#define K_NANO_HEADER_WORDS 64u
#define K_NANO_MAX_NODES 262144u
#define K_NANO_MAX_CLUSTERS 1048576u
#define K_NANO_NODE_BASE 64u
#define K_NANO_NODE_REGION_WORDS (K_NANO_MAX_NODES * 2u)
#define K_NANO_NODE_REGION0 K_NANO_NODE_BASE
#define K_NANO_NODE_REGION1 (K_NANO_NODE_BASE + K_NANO_NODE_REGION_WORDS)
#define K_NANO_CLUSTER_BASE (K_NANO_NODE_BASE + 2u * K_NANO_NODE_REGION_WORDS)
#define K_NANO_FLAG 0x40000000u
// -- W2B.4b: the instance word's NanoSlot window is TWELVE bits, not eight -------------------------
//
// The CPU packs `NanoSlot + 1` at bit 16 (`PackInstanceNanoSlot`) and this is the READER half of the same
// contract. The old `0xFFu` here truncated every slot from 255 up: slot 255 came back as `0` (and the
// `Slot == 0` guard below dropped the object), every slot from 256 up wrapped onto another asset's node
// table (the object was drawn with a stranger's geometry). `K_NANO_MAX_ASSETS` mirrors
// `FGPUDrivenModule::KMaxHierarchyAssetSlots`, and `K_NANO_SLOT_MASK` is `KInstanceNanoSlotMask`.
// The three constants are also published by `KClusterLodCutGlsl` (every flat kernel reads them), so this
// block only defines what that snippet has not already defined.
#ifndef K_NANO_SLOT_SHIFT
#define K_NANO_SLOT_SHIFT 16u
#endif
#ifndef K_NANO_SLOT_MASK
#define K_NANO_SLOT_MASK 0xFFFu
#endif
#ifndef K_NANO_MAX_ASSETS
#define K_NANO_MAX_ASSETS 2048u
#endif

// Queue-relative header words -- the C++ `KNanoWord*` constants mirror these exactly.
#define K_NANO_W_COUNT0 0u
#define K_NANO_W_COUNT1 1u
#define K_NANO_W_CLUSTERS 2u
#define K_NANO_W_NODE_OVERFLOW 3u
#define K_NANO_W_CLUSTER_OVERFLOW 4u
#define K_NANO_W_VISIBLE 5u
#define K_NANO_W_PEAK_NODES 6u
#define K_NANO_W_PEAK_CLUSTERS 7u
#define K_NANO_W_OBJECTS 8u
#define K_NANO_W_ARGS 9u
#define K_NANO_W_CLUSTER_ARGS 15u
#define K_NANO_W_LEVEL_OUT 18u
#define K_NANO_W_LEVELS_DONE 19u
#define K_NANO_W_MAX_LEVEL 20u
#define K_NANO_W_LEVEL_IN 21u

