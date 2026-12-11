#version 450

layout(local_size_x = 64) in;

// W3-4 / W0-6 follow-up: the request ring's capacity is a COMPILE-TIME bound, not the cull's per-bucket
// capacity. The kernel used to test `Slot >= uView.uParams.y`, which is the BUCKET capacity: on a device whose
// instance cap is 2^18 that word is 262144, so a burst of more than 256 un-resident clusters from the same
// view wrote `uFeedback[1 + 256 ..]` -- past a 257-word buffer. The check below is `min(bucket, ring)`, so a
// write can never leave the ring even when the view block carries a larger bucket window.
#define GD_FEEDBACK_CAPACITY 256u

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
  vec4  Min;
  vec4  Extent;
  vec4  LocalBounds;
  vec4  ParentBounds;
  uvec4 Material;     // W3-4: x = PackedNormalCone, y = MaterialInstanceId, z = VertexFactoryType, w = Flags
};

// GENERATED: `Shaders/Blocks/InstanceTable.block` (12) and `Shaders/Blocks/MeshRanges.block` (13),
// spliced here in this order by `BuildStreamingFeedbackShaderSource` -- one request per unresident
// cluster needs the instance's world bound and the range's `Flags` bit 1, i.e. exactly these two
// records, and the 96 B stride is the one the cull used to decide the page was missing.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// word 0 = request count, words 1.. = packed `(AssetId << 16) | PageIndex`.
//
// GENERATED: `Shaders/Blocks/StreamingFeedback.block` (`std430` buffer, literal `binding 14`, one
// runtime-sized word array). `BuildStreamingFeedbackShaderSource` splices it at this marker, above the
// per-view uniform block's own marker, exactly where the hand-written declaration used to sit.
//@MAHO_UBO_BLOCK@

// -- The per-view block: GENERATED, not hand-written ------------------------------------------------
//
// The feedback kernel reads the SAME `FGPUDrivenCullView` upload the flat cull bound, so its declaration
// is the one `Shaders/Blocks/CullView.block` describes (`maho_generate_ubo_layout`) and
// `BuildStreamingFeedbackShaderSource` splices it here. Declaring the whole 256 B block instead of the
// three members this kernel reads is what lets the upload grow without a second layout.
//@MAHO_UBO_BLOCK@

void main()
{
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(uView.uParams.x))
  {
    return;
  }

  const Instance Inst = uInstances[Id];
  const uint RangeIndex = Inst.Meta.x;
  if (RangeIndex == 0xFFFFFFFFu || RangeIndex >= uint(uView.uParams.z))
  {
    return;
  }
  const MeshRange Range = uRanges[RangeIndex];
  if ((Range.Range.w & 2u) == 0u)
  {
    return; // this cluster is resident: nothing to request
  }

  // The frustum test, exactly like the cull: a page behind the camera is not worth a disk read.
  const float Radius = Inst.Bounds.w;
  if (Radius > 0.0)
  {
    for (int Plane = 0; Plane < 6; ++Plane)
    {
      if (dot(uView.uPlanes[Plane].xyz, Inst.Bounds.xyz) + uView.uPlanes[Plane].w < -Radius)
      {
        return;
      }
    }
  }

  // Flags bits 8..23 carry the page index and bits 24..31 the asset slot, so a request is
  // `(AssetId << 16) | PageIndex` -- the exact encoding `GetStreamingStats` / the pool resolve.
  const uint AssetId   = (Range.Range.w >> 24u) & 0xFFu;
  const uint PageIndex = (Range.Range.w >> 8u) & 0xFFFFu;
  const uint Slot      = atomicAdd(uFeedback[0], 1u);
  if (Slot >= min(uint(uView.uParams.y), GD_FEEDBACK_CAPACITY))
  {
    return;
  }
  uFeedback[1u + Slot] = (AssetId << 16u) | PageIndex;
}
