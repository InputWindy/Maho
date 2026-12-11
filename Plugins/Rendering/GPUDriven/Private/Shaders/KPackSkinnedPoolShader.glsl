#version 450

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPUDriven.PackSkinnedPool -- the ZERO-BLOCKING tail of the GPU skinning pipeline.
//
// The producer (`Render/GpuSkinning.h`, `FGpuSkinningContext`) writes ONE 64 B `FGpuSkinnedVertex` per
// vertex into its own GPU-resident cache. This kernel turns that cache into the MEGA POOL's streams:
// UNORM16 position inside the mesh range's FROZEN `Min`/`Extent`, octahedral SNORM16 normal, and -- when
// the pool carries them -- the tangent and the combined visibility vertex.
//
// Why a SEPARATE kernel instead of "let the skinner write the pool directly": the pool's codec is this
// plugin's private ABI (`QuantizePosition` / `EncodeOctahedralNormal`, mirrored by every vertex / resolve
// stage here). A skinner that re-implemented it would be a second authority on the quantization, and the
// first thing that drifts would be a character's normals. The skinner therefore stays in its own units
// and this kernel is the ONE adapter.
//
// One thread per vertex (`local_size_x = 64`), one dispatch per character. Nothing here reads back to the
// CPU, allocates, or synchronises: the whole mechanism is a compute pass inside the frame graph.
// ══════════════════════════════════════════════════════════════════════════════════════════════════

layout(local_size_x = 64) in;

// The producer's cache record: `Animation::FGpuSkinnedVertex`, four `vec4` (64 B stride). Declared here
// as `vec4` members exactly like the mechanism's own kernel does, so the std430 stride is 64 in both.
struct GpuSkinnedVertex
{
  vec4 CurrPosition;
  vec4 PrevPosition;
  vec4 CurrNormal;
  vec4 CurrTangent;
};

// Set 0 storage-buffer slots 0..5 (`binding = 12 + slot`, the engine-wide base).
//
//   slot 0 / binding 12 : the producer's skinned cache            readonly  (64 B stride)
//   slot 1 / binding 13 : the pool's quantized POSITIONS          writeonly (uvec2, 8 B)
//   slot 2 / binding 14 : the pool's octahedral NORMALS           writeonly (uint, 4 B)
//   slot 3 / binding 15 : the pool's TANGENTS (optional)          writeonly (vec4, 16 B)
//   slot 4 / binding 16 : the pool's packed UV0                   readonly  (uint, 4 B)
//   slot 5 / binding 17 : the combined VISIBILITY vertex (opt.)   writeonly (uvec4, 16 B)
//
// A stream the pool does not carry has its FLAG BIT clear AND a safely-bound dummy descriptor at its
// slot, so the pipeline layout is always the same six slots and the kernel can never write a buffer it
// was not meant to touch (an unbound descriptor is a validation error, a conditional write is not).
//
// EVERY one of the six is a GENERATED declaration (`Shaders/Blocks/SkinnedPool*.block`), spliced here
// at its own marker: the binding, the access qualifier and the record stride come from ONE std430 pass
// per block, and the C++ records are `static_assert`ed against those numbers in `GPUDrivenInternal.h`.
// `struct GpuSkinnedVertex` above stays the kernel's own definition -- its `.block` declares it
// `external` and owns only its layout (the producer's 64 B stride).
// GENERATED: `Shaders/Blocks/SkinnedPoolSrc.block` (slot 0, readonly, 64 B stride).
//@MAHO_UBO_BLOCK@
// GENERATED: `Shaders/Blocks/SkinnedPoolPos.block` (slot 1, writeonly, `uvec2` = 4 x UNORM16).
//@MAHO_UBO_BLOCK@
// GENERATED: `Shaders/Blocks/SkinnedPoolNorm.block` (slot 2, writeonly, one octahedral `uint`).
//@MAHO_UBO_BLOCK@
// GENERATED: `Shaders/Blocks/SkinnedPoolTan.block` (slot 3, writeonly, `vec4` tangent + handedness).
//@MAHO_UBO_BLOCK@
// GENERATED: `Shaders/Blocks/SkinnedPoolUv.block` (slot 4, readonly, two packed UNORM16 lanes).
//@MAHO_UBO_BLOCK@
// GENERATED: `Shaders/Blocks/SkinnedPoolVis.block` (slot 5, writeonly, one combined visibility vertex).
//@MAHO_UBO_BLOCK@

// GENERATED: `Shaders/Blocks/PackSkinnedPoolPush.block` (48 B: `uvec4 uParams` + `vec4 uMin` +
// `vec4 uExtent`). `BuildPackSkinnedPoolShaderSource` splices the declaration here, and
// `FGPUDrivenPackSkinnedPoolPush` is the CPU mirror pinned against the same generated offsets.
//@MAHO_UBO_BLOCK@

// ── THE POSITION CODEC: bit-for-bit `Maho::QuantizePosition` (`IGPUDriven.h`) ──────────────────────
//
// A `UNORM16` component is `clamp01((Local - Min) / Extent) * 65535`, truncated after `+ 0.5`. Both edge
// cases are the C++ function's own: an axis whose `Extent` is 0 quantizes to 0 (never a divide by zero),
// and the clamp happens BEFORE the multiply, so an out-of-volume value can never wrap.
uint QuantizeUnit(float Local, float Min, float Extent)
{
  const float Unit = (Extent > 0.0) ? ((Local - Min) / Extent) : 0.0;
  const float Clamped = (Unit < 0.0) ? 0.0 : ((Unit > 1.0) ? 1.0 : Unit);
  return uint(Clamped * 65535.0 + 0.5);
}

// `x = qx | (qy << 16)`, `y = qz | (pad << 16)` -- exactly `FGPUDrivenQuantizedPosition` (4 x u16).
uvec2 QuantizePosition(vec3 Local)
{
  const uint X = QuantizeUnit(Local.x, pc.uMin.x, pc.uExtent.x);
  const uint Y = QuantizeUnit(Local.y, pc.uMin.y, pc.uExtent.y);
  const uint Z = QuantizeUnit(Local.z, pc.uMin.z, pc.uExtent.z);
  return uvec2(X | (Y << 16u), Z);
}

// ── THE NORMAL CODEC: bit-for-bit `Maho::EncodeOctahedralNormal` (`IGPUDriven.h`) ────────────────
//
// `FVec3::Normalized()` returns {0,0,0} below `KMathEpsilon` (1e-6), so the shader's normalisation must
// reproduce that guard: `normalize()` alone would turn a degenerate normal into a unit vector and
// silently shade a limb with a direction nobody authored.
vec3 SafeNormalized(vec3 Value)
{
  const float Length = length(Value);
  if (!(Length > 1.0e-6))
  {
    return vec3(0.0);
  }
  return Value / Length;
}

// `SNORM16`: `clamp(v, -1, 1) * 32767`, rounded HALF AWAY FROM ZERO (`+/-0.5`), then truncated -- the
// C++ expression's own order, which is why the two sign-symmetric halves agree.
int SnapSnorm16(float Value)
{
  const float Clamped = (Value < -1.0) ? -1.0 : ((Value > 1.0) ? 1.0 : Value);
  return int(Clamped * 32767.0 + ((Clamped >= 0.0) ? 0.5 : -0.5));
}

// `x` = the first signed component, `y` = the second, both in the LOW/HIGH 16 bits of one `uint` -- the
// packing `FGPUDrivenVisVertex::Normal` and the vertex stage's `DecodeOctahedral(uint)` already share.
uint EncodeOctahedralNormal(vec3 Normal)
{
  vec3 Unit = SafeNormalized(Normal);
  const float Length = abs(Unit.x) + abs(Unit.y) + abs(Unit.z);
  if (!(Length > 1.0e-8))
  {
    return 0u; // a degenerate / non-finite normal encodes to "straight up +X +Y == 0", never a NaN
  }
  Unit = Unit / Length;

  // The lower-hemisphere fold: mirror the octahedron's back half onto its front half, keeping the sign
  // of each axis so the decode can unfold it back. `DecodeOctahedralNormal` is the exact inverse.
  if (Unit.z < 0.0)
  {
    const float SignX = (Unit.x >= 0.0) ? 1.0 : -1.0;
    const float SignY = (Unit.y >= 0.0) ? 1.0 : -1.0;
    Unit = vec3((1.0 - abs(Unit.y)) * SignX, (1.0 - abs(Unit.x)) * SignY, Unit.z);
  }

  const int X = SnapSnorm16(Unit.x);
  const int Y = SnapSnorm16(Unit.y);
  return (uint(X) & 0xFFFFu) | ((uint(Y) & 0xFFFFu) << 16u);
}

void main()
{
  const uint LocalIndex = gl_GlobalInvocationID.x;
  const uint VertexCount = pc.uParams.y;
  if (LocalIndex >= VertexCount)
  {
    return; // the workgroup is 64-wide, so the tail lanes of the last group exit here
  }

  // The pool index is the range's window base PLUS this vertex: `VertexBase` is the `FGPUDrivenMeshRangeGpu`
  // value the CPU pushed, i.e. the same base the draw's `VertexOffset` uses. There is no per-vertex
  // indirection and no index-list rewrite -- the mesh keeps the topology it was registered with.
  const uint PoolIndex = pc.uParams.x + LocalIndex;
  const GpuSkinnedVertex Skinned = uSkinned[LocalIndex];

  const uvec2 PackedPosition = QuantizePosition(Skinned.CurrPosition.xyz);
  const uint PackedNormal = EncodeOctahedralNormal(Skinned.CurrNormal.xyz);

  uPoolPos[PoolIndex] = PackedPosition;
  uPoolNorm[PoolIndex] = PackedNormal;

  // `Flags` bit 0: the pool carries a TANGENT stream. The value is written VERBATIM -- the skinned
  // tangent is already `xyz` = unit tangent, `w` = handedness, exactly the layout `UploadPoolWindow`
  // uploads -- so a re-normalisation here would be a second, disagreeing basis.
  if ((pc.uParams.z & 1u) != 0u)
  {
    uPoolTan[PoolIndex] = Skinned.CurrTangent;
  }

  // `Flags` bit 1: the pool carries the COMBINED visibility stream (`FGPUDrivenVisVertex`, one `uvec4` =
  // { position, normal, UV0 }), which `GPUDriven.VisResolve` fetches by pool index. Its UV0 is the
  // REGISTERED one -- a skinned vertex keeps the author's UV, so this is a copy, not an interpolation.
  if ((pc.uParams.z & 2u) != 0u)
  {
    uVisVert[PoolIndex] = uvec4(PackedPosition, PackedNormal, uPoolUV[PoolIndex]);
  }
}