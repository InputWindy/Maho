
// ── Maho VoxelSDF: sparse 2-level brick volume + toroidal clipmap + global sphere trace ────────────
const int  KVS_BRICK_USABLE   = 6;
const int  KVS_BRICK_BORDER   = 1;
const int  KVS_BRICK_PHYSICAL = 8;

struct VoxelSdfVolume
{
  ivec3 IndirectionDim; // bricks per axis (the L1 3D texture's extent)
  ivec3 PoolDim;        // texels per axis of the L2 pool (IndirectionDim * 8)
  vec3  WorldOrigin;    // world position of usable voxel (0,0,0)
  vec3  GridDim;        // usable voxels per axis
  float VoxelSize;      // world size of one usable voxel
  float MaxDistance;    // the R8 decode range
};

uint  VoxelSdfBrickState(uint Entry) { return (Entry >> 30u) & 3u; }
ivec3 VoxelSdfBrickCoord(uint Entry)
{
  return ivec3(int(Entry & 1023u), int((Entry >> 10u) & 1023u), int((Entry >> 20u) & 1023u));
}
uint  VoxelSdfEncodeBrick(ivec3 Brick, uint State)
{
  return (uint(Brick.x) & 1023u) | ((uint(Brick.y) & 1023u) << 10u)
    | ((uint(Brick.z) & 1023u) << 20u) | ((State & 3u) << 30u);
}
float VoxelSdfDecodeDistance(float Norm, float MaxDistance) { return (Norm * 2.0 - 1.0) * MaxDistance; }

// The brick a world position lands in + its continuous IN-BRICK texel coordinate (border included).
// Usable voxel `j` is stored at integer texel `j + 1`, and its world centre is at continuous voxel
// coordinate `Brick * 6 + j + 0.5`, so the texel-lattice coordinate of that centre is exactly `j + 1`.
// In-brick coordinates therefore span `[0.5, 6.5]`: the fetch taps BOTH protective borders (0 and 7).
void VoxelSdfBrickOf(VoxelSdfVolume V, vec3 WorldPos, out ivec3 OutBrick, out vec3 OutTexel)
{
  vec3 Local   = (WorldPos - V.WorldOrigin) / V.VoxelSize;
  vec3 MaxLocal = max(V.GridDim - vec3(1.0e-3), vec3(0.0));
  vec3 Clamped = clamp(Local, vec3(0.0), MaxLocal);
  vec3 BrickF  = floor(Clamped / float(KVS_BRICK_USABLE));
  ivec3 Brick  = ivec3(clamp(BrickF, vec3(0.0), vec3(V.IndirectionDim - ivec3(1))));
  OutBrick = Brick;
  OutTexel = (Clamped - vec3(Brick) * float(KVS_BRICK_USABLE)) + vec3(0.5);
}

uint VoxelSdfBrickEntry(usampler3D Indirection, ivec3 Brick)
{
  return texelFetch(Indirection, Brick, 0).r;
}

// One sparse sample. OutState: 0 = Empty (air), 1 = Solid (interior), 2 = Allocated.
// Empty / Solid short-circuit BEFORE any pool fetch: that is the 80%-air win.
float VoxelSdfSampleSparse(usampler3D Indirection, sampler3D BrickPool, VoxelSdfVolume V,
  vec3 WorldPos, out uint OutState)
{
  ivec3 Brick; vec3 Texel;
  VoxelSdfBrickOf(V, WorldPos, Brick, Texel);
  uint Entry = VoxelSdfBrickEntry(Indirection, Brick);
  OutState   = VoxelSdfBrickState(Entry);
  if (OutState == 0u) { return V.MaxDistance; }
  if (OutState == 1u) { return -V.MaxDistance; }
  ivec3 PoolBase = VoxelSdfBrickCoord(Entry) * KVS_BRICK_PHYSICAL;
  vec3  TexelPos = vec3(PoolBase) + Texel;
  vec3  Uv       = (TexelPos + vec3(0.5)) / vec3(V.PoolDim);
  return VoxelSdfDecodeDistance(texture(BrickPool, Uv).r, V.MaxDistance);
}

// ── Toroidal 3D clipmap: the ring is addressed modulo its resolution ──────────────────────────────
// Ported from UE 5.6: Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush:193-200
// (`ComputeGlobalUV`) — "wraparound addressing" with `frac` applied TWICE, because `frac(-1e-9)` can
// round to exactly `1.0` and would then sample the FAR end of the torus instead of the near end.
//
// `WrapAnchor` MUST be the anchor of the last WHOLE-RING capture (`FVoxelClipmapCascade::
// GetWrapAnchor()`, i.e. `FullBakeOriginVoxels * VoxelSize`), never the per-frame ring centre:
// the entering slabs are written at their torus address *relative to that anchor*, so addressing
// against a moving origin shifts every already-written texel by the camera delta — the VX-02 bug
// where the field visually slides with the camera. UE expresses the same rule through
// `Clipmap.ScrollOffset` when it fills `GlobalVolumeTranslatedWorldToUVAddAndMul`
// (`GlobalDistanceField.cpp:595, 2209`), which resolves to the FULL-update origin.
//
// This is a square wave of period `Resolution * VoxelSize` per axis; the CPU twin is
// `ComputeVoxelClipmapUv` / `ComputeVoxelClipmapSampleCoord` in this same header, so a regression can
// assert that the shader and the CPU derive the identical texel + weights.
vec3 VoxelSdfClipmapUv(vec3 WorldPos, vec3 WrapAnchor, float VoxelSize, ivec3 Resolution)
{
  vec3 Uv = (WorldPos - WrapAnchor) / VoxelSize / vec3(Resolution);
  Uv = fract(Uv);
  Uv = fract(Uv);                      // second fract: kills the `frac(-1e-9) == 1.0` case
  return clamp(Uv, vec3(0.0), vec3(0.99999994)); // never floor() up to Resolution
}

// Nearest (one fetch) — used by a coarse pass that only needs the sign / a large step.
float VoxelSdfSampleClipmap(sampler3D Cascade, vec3 WorldPos, vec3 WrapAnchor, float VoxelSize,
  float MaxDistance, ivec3 Resolution)
{
  vec3  Uv      = VoxelSdfClipmapUv(WorldPos, WrapAnchor, VoxelSize, Resolution);
  ivec3 Texel   = ivec3(floor(Uv * vec3(Resolution)));
  ivec3 Wrapped = ((Texel % Resolution) + Resolution) % Resolution;
  return VoxelSdfDecodeDistance(texelFetch(Cascade, Wrapped, 0).r, MaxDistance);
}

// Trilinear, wrap-aware: 8 taps whose coordinates wrap INDEPENDENTLY, which is what makes the seam
// between the two ends of the ring interpolate instead of clamping.
float VoxelSdfSampleClipmapTrilinear(sampler3D Cascade, vec3 WorldPos, vec3 WrapAnchor,
  float VoxelSize, float MaxDistance, ivec3 Resolution)
{
  vec3  Local = VoxelSdfClipmapUv(WorldPos, WrapAnchor, VoxelSize, Resolution) * vec3(Resolution);
  vec3  Base  = floor(Local);
  vec3  Frac  = Local - Base;
  ivec3 B     = ivec3(Base);
  float Accum = 0.0;
  for (int Z = 0; Z < 2; ++Z)
  for (int Y = 0; Y < 2; ++Y)
  for (int X = 0; X < 2; ++X)
  {
    ivec3 Offset  = ivec3(X, Y, Z);
    ivec3 Wrapped = (((B + Offset) % Resolution) + Resolution) % Resolution;
    float Weight  = ((X == 0) ? (1.0 - Frac.x) : Frac.x)
                  * ((Y == 0) ? (1.0 - Frac.y) : Frac.y)
                  * ((Z == 0) ? (1.0 - Frac.z) : Frac.z);
    Accum += Weight * texelFetch(Cascade, Wrapped, 0).r;
  }
  return VoxelSdfDecodeDistance(Accum, MaxDistance);
}

// ── Narrow band + conservative mip chain (Wave 2 / VX-06, VX-09) ─────────────────────────────────
//
// The asset's own block layout (NOT the sparse brick pool): a plain `R8_UNorm` 3D texture covering
// `BoundsMin .. BoundsMax`, trilinear + clamped, one texture per mip level. `VoxelSdfSampleBlockTrilinear`
// is the exact GPU twin of the CPU `SampleVoxelBlockTrilinear`, so an acceptance test can compare the
// two on the same bytes.
//
// Nothing here declares a binding: the sampler and the per-level dimensions are FUNCTION PARAMETERS, so
// appending this snippet to a consumer's shader can never steal a Set 0 slot or a texture unit.
float VoxelSdfSampleBlockTrilinear(sampler3D Block, vec3 LocalPos, vec3 BoundsMin, vec3 BoundsMax,
  ivec3 Resolution, float MaxDistance)
{
  if (any(lessThanEqual(Resolution, ivec3(0)))) { return MaxDistance; }
  vec3 Cell = (BoundsMax - BoundsMin) / vec3(Resolution);
  vec3 Continuous = (LocalPos - BoundsMin) / Cell - vec3(0.5);
  vec3 MaxIndex = vec3(Resolution - ivec3(1));
  vec3 Voxel = clamp(Continuous, vec3(0.0), MaxIndex);
  ivec3 Base = ivec3(floor(Voxel));
  vec3  Frac = Voxel - vec3(Base);
  float Accum = 0.0;
  for (int Z = 0; Z < 2; ++Z)
  for (int Y = 0; Y < 2; ++Y)
  for (int X = 0; X < 2; ++X)
  {
    ivec3 Tap = min(Base + ivec3(X, Y, Z), Resolution - ivec3(1));
    float Weight = ((X == 0) ? (1.0 - Frac.x) : Frac.x)
                 * ((Y == 0) ? (1.0 - Frac.y) : Frac.y)
                 * ((Z == 0) ? (1.0 - Frac.z) : Frac.z);
    Accum += Weight * texelFetch(Block, Tap, 0).r;
  }
  return VoxelSdfDecodeDistance(Accum, MaxDistance);
}

// The self-coarse-to-fine early-out predicate (VX-09).
// Ported from UE 5.6: Engine/Shaders/Private/DistanceFieldLightingShared.ush:452-472
// (`DistanceToMeshSurfaceStandalone`: `if (abs(DistanceField) > .25 * MaxEncodedDistance) break;`).
//
// `Level` is the level just sampled (`Level == 0` is the finest, so the chain must stop). The chain is
// safe because a coarse level is a 2x2x2 box MIN of the finer ones, so `abs(d_coarse) <= abs(d_fine)`:
// when the coarse answer is already a quarter range away from the surface, every finer answer under it
// has a SMALLER magnitude, and a smaller distance is exactly the conservative direction for a sphere
// trace or a cull test (it can shorten a step, never lengthen one past a surface).
//
// Usage (the caller owns the samplers, so this stays binding-free):
//   float Distance = 0.0;
//   for (int Level = uVoxelSdfMipCount - 1; Level >= 0; --Level)
//   {
//     float MaxEnc = uVoxelSdfMipMax[Level];
//     Distance = VoxelSdfSampleBlockTrilinear(uVoxelSdfMip[Level], LocalPos, BoundsMin, BoundsMax,
//                                             uVoxelSdfMipDim[Level], MaxEnc);
//     if (!VoxelSdfMipChainWantsFiner(Distance, MaxEnc, Level)) { break; }
//   }
bool VoxelSdfMipChainWantsFiner(float Distance, float MaxEncodedDistance, int Level)
{
  if (Level <= 0) { return false; }
  if (!(MaxEncodedDistance > 0.0)) { return false; }
  return abs(Distance) <= 0.25 * MaxEncodedDistance;   // `0.25` == KVoxelSdfMipEarlyOutFactor
}

// The band predicate: `true` for a voxel that carries NO data (the narrow-band encoder writes `255`
// beyond the band, and `255` decodes to exactly `+MaxEncodedDistance`).
//
// The threshold is the MIDPOINT between the decode values of the bytes `254` and `255`
// (`Max * (1 - 2/255)` and `Max`), so it separates "saturated" from "the last representable value"
// exactly once and never classifies a real in-band sample as no-data.
bool VoxelSdfIsOutsideBand(float Distance, float MaxEncodedDistance)
{
  if (!(MaxEncodedDistance > 0.0)) { return true; }
  return Distance >= MaxEncodedDistance * (1.0 - 1.0 / 255.0);
}

// ── Global sphere trace ───────────────────────────────────────────────────────────────────────────
struct VoxelSdfTraceHit
{
  bool  Hit;
  float T;
  uint  Steps;
  uint  EmptySkips;
  vec3  Position;
};

// A ray component that keeps its SIGN when it is too small to divide by (a slab test must not flip).
float VoxelSdfSafeComponent(float Value)
{
  if (abs(Value) >= 1.0e-6) { return Value; }
  return (Value < 0.0) ? -1.0e-6 : 1.0e-6;
}

// Distance along the ray at which it leaves `Brick`'s world AABB (the empty-brick skip length).
float VoxelSdfBrickExitT(VoxelSdfVolume V, ivec3 Brick, vec3 Ro, vec3 Rd)
{
  vec3 BrickMin = V.WorldOrigin + vec3(Brick) * float(KVS_BRICK_USABLE) * V.VoxelSize;
  vec3 BrickMax = BrickMin + vec3(float(KVS_BRICK_USABLE)) * V.VoxelSize;
  vec3 SafeDir  = vec3(VoxelSdfSafeComponent(Rd.x), VoxelSdfSafeComponent(Rd.y),
                       VoxelSdfSafeComponent(Rd.z));
  vec3 Inv  = 1.0 / SafeDir;
  vec3 T0   = (BrickMin - Ro) * Inv;
  vec3 T1   = (BrickMax - Ro) * Inv;
  vec3 TMax = max(T0, T1);
  return min(min(TMax.x, TMax.y), TMax.z);
}

VoxelSdfTraceHit VoxelSdfTraceSparse(usampler3D Indirection, sampler3D BrickPool, VoxelSdfVolume V,
  vec3 Ro, vec3 Rd, float TMax, uint MaxSteps)
{
  VoxelSdfTraceHit Result;
  Result.Hit = false; Result.T = TMax; Result.Steps = 0u; Result.EmptySkips = 0u;
  Result.Position = Ro;

  vec3  Dir     = normalize(Rd);
  float MinStep = max(V.VoxelSize * 0.25, 1.0e-4);
  float HitEps  = V.VoxelSize * 0.5;
  float T       = 0.0;

  for (uint Step = 0u; Step < MaxSteps; ++Step)
  {
    if (T > TMax) { break; }
    Result.Steps = Step + 1u;
    vec3 P = Ro + Dir * T;
    uint State = 0u;
    float D    = VoxelSdfSampleSparse(Indirection, BrickPool, V, P, State);
    if (D < HitEps)
    {
      Result.Hit = true; Result.T = T; Result.Position = P;
      return Result;
    }
    if (State == 0u)
    {
      // Air brick: one fetch decided it, and the whole brick AABB is crossed in one step.
      ivec3 Brick; vec3 Texel;
      VoxelSdfBrickOf(V, P, Brick, Texel);
      float TExit = VoxelSdfBrickExitT(V, Brick, Ro, Dir);
      T += max(TExit - T, MinStep);
      Result.EmptySkips += 1u;
    }
    else
    {
      T += max(D, MinStep);
    }
  }
  return Result;
}
