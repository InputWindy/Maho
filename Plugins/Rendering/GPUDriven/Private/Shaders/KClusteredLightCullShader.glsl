#version 450

layout(local_size_x = 64) in;

struct ClusteredLight
{
  vec4 uWorldPositionInvRadius; // xyz = world position, w = 1 / radius (0 = no radial falloff)
  vec4 uColorFalloff;           // rgb = HDR radiance, w = falloff exponent
  vec4 uDirectionCosOuter;      // xyz = direction, w = cos(outer cone)
  uvec4 uMeta;                  // x = type, y = flags, z = spot ramp bits, w = SourceRadius (bit-cast, m)
};

layout(set = 0, binding = 12) readonly buffer ClusteredLights { ClusteredLight uLights[]; };
// Header pairs first (`ClusteredLightHeaderBytes`), then `K_LIGHT_LIST_STRIDE` indices per froxel.
//
// GENERATED: `Shaders/Blocks/ClusteredLightGridBuffer.block` (`std430` buffer, literal `binding 13`, one
// runtime-sized word array). NOT the grid's UNIFORM block -- that is `ClusteredLightGrid.block`
// (`block ClusteredLightView as uView`) and it is spliced at the marker BELOW, because a declaration's
// position is load-bearing and this one belongs exactly where it always sat.
//@MAHO_UBO_BLOCK@
// `[lights, non-empty froxels, assigned indices, overflow froxels, fullest froxel, reserved]`: a `GpuToCpu`
// mirror the CPU drains with an invalidate + memcpy, so publishing real counters never stalls the device.
//
// GENERATED: `Shaders/Blocks/ClusteredLightCounters.block` (slot 2, `binding 14`), spliced here by
// `BuildClusteredLightCullShaderSource` BEFORE the grid's uniform block, so the single-marker splice below
// still consumes the uniform marker.
//@MAHO_UBO_BLOCK@

// -- The grid's view block: GENERATED, not hand-written ---------------------------------------------
//
// `Shaders/Blocks/ClusteredLightGrid.block` is the ONE declaration of `FClusteredLightGridBlock`
// (`maho_generate_ubo_layout` emits its offsets and the GLSL), and `BuildClusteredLightCullShaderSource`
// splices it at this position. It is NOT the cull view: this kernel partitions its own froxel grid and
// carries its own near / far range, so the two blocks stay two blocks.
//@MAHO_UBO_BLOCK@

#define K_LIGHT_LIST_STRIDE 32u
#define K_LIGHT_HEADER_WORDS 2u
#define K_LIGHT_TYPE_POINT 1u
#define K_LIGHT_TYPE_SPOT 2u

// `ClusteredLightViewZToSlice` on the GPU: `floor(log(z / near) / log(far / near) * Z)`, clamped.
uint ViewZToSlice(float ViewZ)
{
  const float Near = max(uView.uRange.x, 1.0e-3);
  const float Far  = max(uView.uRange.y, Near * 1.0001);
  const float Z    = clamp(ViewZ, Near, Far);
  const float Slice = floor(log(Z / Near) * max(uView.uRange.w, 1.0e-6));
  return uint(clamp(Slice, 0.0, uView.uGrid.z - 1.0));
}

void Assign(uint Froxel, uint LightIndex)
{
  const uint HeaderBase = Froxel * K_LIGHT_HEADER_WORDS;
  const uint ListBase   = (uint(uView.uOffsets.x) >> 2u) + Froxel * K_LIGHT_LIST_STRIDE;
  const uint Slot = atomicAdd(uGrid[HeaderBase + 1u], 1u);
  if (Slot == 0u)
  {
    // The FIRST assignment of this froxel publishes its list offset. A froxel that receives nothing keeps
    // `(0, 0)` from the `FillBuffer` that opened the pass, and a consumer never dereferences an offset it
    // only reads when the count is non-zero -- so no separate "write the offset table" dispatch is needed.
    uGrid[HeaderBase + 0u] = ListBase;
    atomicAdd(uCounters[1u], 1u); // a non-empty froxel
  }
  atomicMax(uCounters[4u], Slot + 1u);
  if (Slot < K_LIGHT_LIST_STRIDE)
  {
    uGrid[ListBase + Slot] = LightIndex;
    atomicAdd(uCounters[2u], 1u);
  }
  else
  {
    // Zero Silent Failure: the light really is missing from this region, and the counter says so.
    atomicAdd(uCounters[3u], 1u);
  }
}

void main()
{
  const uint LightIndex = gl_GlobalInvocationID.x;
  const uint LightCount = uint(uView.uRange.z);
  if (LightIndex >= LightCount)
  {
    return;
  }
  const ClusteredLight Light = uLights[LightIndex];
  const uint Type = Light.uMeta.x;
  // A DIRECTIONAL light has no reach to bin: the view's own sun term shades it. Only point / spot lights are
  // scattered, which is also what keeps a grid with one sun light cheap.
  if (Type != K_LIGHT_TYPE_POINT && Type != K_LIGHT_TYPE_SPOT)
  {
    return;
  }
  const float InvRadius = Light.uWorldPositionInvRadius.w;
  if (!(InvRadius > 0.0))
  {
    return; // a radial light without a radius cannot be bounded: it would have to cover the whole grid
  }
  const float Radius = 1.0 / InvRadius;

  const vec4 Clip = uView.uViewProj * vec4(Light.uWorldPositionInvRadius.xyz, 1.0);
  // `w` is the VIEW-SPACE depth for a standard perspective matrix -- the quantity the log slices partition
  // and the exact one `ClusteredLightFroxelOfWorldPoint` uses on the CPU.
  if (!(Clip.w > 1.0e-4))
  {
    return; // behind the eye: no column of the grid can see it
  }
  const float Dist = Clip.w;
  if (Dist - Radius > uView.uRange.y)
  {
    return; // entirely past the far slice
  }

  // The slice span (`ClusteredLightSliceSpanOfSphere`): a light is NOT a point, so a grid that binned it by
  // its centre would drop it exactly where its radius still reaches.
  const uint SliceFirst = ViewZToSlice(max(Dist - Radius, uView.uRange.x));
  const uint SliceLast  = ViewZToSlice(Dist + Radius);

  // X / Y span: the projected footprint of the sphere, expanded conservatively. `uGrid.x / y` are the
  // froxel counts, so the NDC extent `radius * |P11| / distance` converts to a froxel count with one divide.
  const float ProjScale = max(abs(uView.uViewProj[1][1]), 0.1);
  const float Near = max(uView.uRange.x, 1.0e-3);
  const uint Columns = uint(uView.uGrid.x);
  const uint Rows    = uint(uView.uGrid.y);
  uint ColFirst = 0u;
  uint ColLast  = Columns - 1u;
  uint RowFirst = 0u;
  uint RowLast  = Rows - 1u;
  if (Dist - Radius > Near)
  {
    // One NDC unit of the sphere's silhouette: `radius * ProjScale / (distance - radius)`. The half extent is
    // then `0.5 * NDC` because NDC spans `[-1, 1]` (two units).
    const float HalfExtent = Radius * ProjScale / max(Dist - Radius, 1.0e-3);
    const float CenterU = clamp(Clip.x / Clip.w * 0.5 + 0.5, 0.0, 1.0);
    const float CenterV = clamp(Clip.y / Clip.w * 0.5 + 0.5, 0.0, 1.0);
    const float SpanU   = HalfExtent * 0.5;
    const float SpanV   = HalfExtent * 0.5;
    ColFirst = uint(clamp(floor((CenterU - SpanU) * float(Columns)), 0.0, float(Columns - 1u)));
    ColLast  = uint(clamp(floor((CenterU + SpanU) * float(Columns)), 0.0, float(Columns - 1u)));
    RowFirst = uint(clamp(floor((CenterV - SpanV) * float(Rows)), 0.0, float(Rows - 1u)));
    RowLast  = uint(clamp(floor((CenterV + SpanV) * float(Rows)), 0.0, float(Rows - 1u)));
  }

  for (uint Slice = SliceFirst; Slice <= SliceLast; ++Slice)
  {
    for (uint Row = RowFirst; Row <= RowLast; ++Row)
    {
      for (uint Column = ColFirst; Column <= ColLast; ++Column)
      {
        Assign((Slice * Rows + Row) * Columns + Column, LightIndex);
      }
    }
  }
  if (LightIndex == 0u)
  {
    uCounters[0u] = LightCount;
  }
}
