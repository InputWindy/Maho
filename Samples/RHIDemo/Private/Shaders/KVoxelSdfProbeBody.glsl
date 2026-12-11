
layout(local_size_x = 64) in;

//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4) uniform usampler3D uIndirection;
layout(set = 0, binding = 5) uniform sampler3D  uBrickPool;
//@MAHO_UBO_BLOCK@

// x = mode (0 sample / 1 trace), y = output word base, z = probe dimension, w = unused;
// `uProbe` = the lattice origin + step, so ONE pipeline serves a dense near-surface lattice AND a
// coarse whole-volume one.
//@MAHO_UBO_BLOCK@

VoxelSdfVolume VoxelSdfMakeVolume()
{
  VoxelSdfVolume V;
  V.IndirectionDim = ivec3(uView.uVolume2.xyz);
  V.PoolDim        = V.IndirectionDim * KVS_BRICK_PHYSICAL;
  V.WorldOrigin    = uView.uVolume0.xyz;
  V.VoxelSize      = uView.uVolume0.w;
  V.GridDim        = uView.uVolume1.yzw;
  V.MaxDistance    = uView.uVolume1.x;
  return V;
}

uint VoxelSdfQuantize(float Distance, float MaxDistance)
{
  const float Norm = clamp(Distance / MaxDistance * 0.5 + 0.5, 0.0, 1.0);
  return uint(Norm * 255.0 + 0.5);
}

void main()
{
  const VoxelSdfVolume V = VoxelSdfMakeVolume();

  if (uPush.uMode.x == 0u)
  {
    // ── mode 0: one sparse sample per lane over an N^3 lattice of EXACT voxel centres ────────────
    const uint Dim   = uPush.uMode.z;
    const uint Count = Dim * Dim * Dim;
    const uint Index = gl_GlobalInvocationID.x;
    if (Index >= Count) { return; }
    const uint X = Index % Dim;
    const uint Y = (Index / Dim) % Dim;
    const uint Z = Index / (Dim * Dim);
    const vec3 P = uPush.uProbe.xyz + vec3(float(X), float(Y), float(Z)) * uPush.uProbe.w;
    uint State = 0u;
    const float D = VoxelSdfSampleSparse(uIndirection, uBrickPool, V, P, State);
    uOut[uPush.uMode.y + Index] = (VoxelSdfQuantize(D, V.MaxDistance) & 0xFFu) | (State << 8u);
    if (Index == 0u) { uOut[0] = Count; }
    return;
  }

  // ── mode 1: ONE lane sphere-traces every ray with the plugin's own `VoxelSdfTraceSparse` ──────
  if (gl_GlobalInvocationID.x != 0u) { return; }
  const uint RayCount = uint(uView.uCounts.y);
  const uint TraceBase = uPush.uMode.y;
  uint Hits = 0u;
  for (uint Ray = 0u; Ray < RayCount; ++Ray)
  {
    const vec3  Ro   = uView.uRays[Ray * 2u].xyz;
    const float TMax = uView.uRays[Ray * 2u].w;
    const vec3  Rd   = uView.uRays[Ray * 2u + 1u].xyz;
    const VoxelSdfTraceHit Hit = VoxelSdfTraceSparse(uIndirection, uBrickPool, V, Ro, Rd, TMax, 256u);
    const uint Base = TraceBase + Ray * 5u;
    uOut[Base + 0u] = Hit.Hit ? 1u : 0u;
    uOut[Base + 1u] = floatBitsToUint(Hit.T);
    uOut[Base + 2u] = Hit.Steps;
    uOut[Base + 3u] = Hit.EmptySkips;
    uOut[Base + 4u] = Hit.Hit ? floatBitsToUint(dot(Hit.Position, Hit.Position)) : 0u;
    Hits += Hit.Hit ? 1u : 0u;
  }
  uOut[7] = Hits;
}
