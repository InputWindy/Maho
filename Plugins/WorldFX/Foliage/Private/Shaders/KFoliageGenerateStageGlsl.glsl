
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uHeightmap;
layout(set = 0, binding = 5) uniform sampler2D uDensityMask;

// The compact blade list (`FoliageBlades`, Set 0 binding 12; EIGHT uint words per blade, see
// `FoliageDecodeBlade`) and the indirect arguments (`FoliageArgs`, Set 0 slot 1) are GENERATED from
// `Private/Shaders/Blocks/*.block` (`maho_generate_ubo_layout`) and spliced at these two markers by
// `Maho::BuildGenerateGlsl`, in source order.
//@MAHO_UBO_BLOCK@

// ONE `FRHIDrawIndexedIndirectCommand` (20 B) grown to a std430 row. `uInstanceCount` is the atomic
// counter the whole pass appends through; `uIndexCount` was written by the interaction pass. The slot is
// the SECOND storage buffer of this pass, so the generated declaration spells
// `binding = FOLIAGE_ARGS_BINDING` and the assembler defines it from `KStorageBufferBindingBase + 1`.
//@MAHO_UBO_BLOCK@

// The 80 B generate push constant (`FoliageGeneratePush`, five std430 rows) is GENERATED too.
//@MAHO_UBO_BLOCK@

void main()
{
  ivec2 Cell = ivec2(gl_GlobalInvocationID.xy);
  if (Cell.x >= uGen.uLayer.y || Cell.y >= uGen.uLayer.z)
  {
    return;
  }

  // 1) The world lattice centre, then the deterministic jitter. The grid ORIGIN is snapped to whole world
  //    cells (`floor(center / spacing)`) and the hash takes the WORLD cell, so every blade stays 100 %
  //    anchored to world coordinates regardless of camera motion: hashing the layer-local `Cell` (what
  //    this kernel used to do) made the whole meadow translate rigidly with the eye, jitter and all.
  //    `FoliageWorldCellOf` / `FoliageCellLattice` in `KFoliageGlsl` are the exact CPU mirrors.
  float Spacing   = max(uGen.uGrid.z, 1.0e-3);
  ivec2 WorldCell = FoliageWorldCellOf(uGen.uGrid.xy, Cell, uGen.uLayer.yz, Spacing);
  vec2  Lattice   = FoliageCellLattice(WorldCell, Spacing);
  vec3 TextureSeed = vec3(float(WorldCell.x), float(WorldCell.y), float(uGen.uLayer.w & 0xFFFF));
  vec3 JitterHash  = FoliageHash3(TextureSeed);
  vec2 WorldXZ = Lattice + (JitterHash.xy - vec2(0.5)) * 2.0 * uGen.uGrid.w * Spacing;

  // 2) The annulus: a square grid covers the layer's outer circle, the ring throws the corners away.
  vec2  Delta    = WorldXZ - uGen.uGrid.xy;
  float Distance = length(Delta);
  if (Distance < uGen.uRing.x || Distance > uGen.uRing.y)
  {
    return;
  }

  // 2b) The terrain rectangle. `FoliageTerrainHeight` clamps to the height map's edge texel, so beyond the
  //     map a cell still reads a plausible ground height and the meadow would keep growing in mid-air (or
  //     hanging over the cliff that ends the world) as soon as the camera flies past it. Rejecting here is
  //     the reason the grass stops exactly where the ground stops.
  if (!FoliageInsideWorldExtent(WorldXZ))
  {
    return;
  }

  // 3) The ground height and its slope (a cliff face grows no grass).
  float Height = FoliageTerrainHeight(uHeightmap, WorldXZ);
  vec3  Normal = FoliageTerrainNormal(uHeightmap, WorldXZ);
  if ((1.0 - Normal.y) > uFoliage.uCounts.z)
  {
    return;
  }

  // 4) The lake bed (a blade under water would be an invisible draw).
  if (Height < uFoliage.uTerrainParams.x + uFoliage.uTerrainParams.y)
  {
    return;
  }

  // 5) The density / ecology mask and the distance fade, each against its own hash channel so the two
  //    rejection patterns are independent (one hash for both would produce a visible lattice).
  vec3  DensityHash = FoliageHash3(TextureSeed + vec3(17.3, -9.1, 71.7));
  float Mask = texture(uDensityMask, FoliageWorldToUv(WorldXZ)).r;
  float Weight = clamp(Mask, 0.0, 1.0) * uGen.uBlade.x * max(uFoliage.uCounts.w, 0.0);
  if (DensityHash.x > Weight)
  {
    return;
  }
  float Fade = 1.0 - clamp((Distance - uGen.uRing.z) / max(uGen.uRing.w - uGen.uRing.z, 1.0e-4), 0.0, 1.0);
  if (DensityHash.y > Fade)
  {
    return;
  }

  // 6) The six-plane sphere test, on the blade's own bounding sphere (so a blade is culled only when no
  //    part of it -- including its swept bend -- could reach a pixel).
  float Scale  = mix(uGen.uBlade.y, uGen.uBlade.z, DensityHash.z);
  float BladeH = max(uFoliage.uBladeParams.x, 0.001) * Scale;
  vec3  Center = vec3(WorldXZ.x, Height + BladeH * 0.5, WorldXZ.y);
  if (!FoliageSphereVisible(Center, BladeH * 0.75 + uFoliage.uBladeParams.y))
  {
    return;
  }

  // 7) The compact append. The plan's capacity bound is what makes the counter safe.
  int Capacity = max(uGen.uBudget.x, 0);
  uint Slot = atomicAdd(uArgs.uInstanceCount, 1u);
  if (int(Slot) >= Capacity)
  {
    return;
  }

  float Yaw = DensityHash.y * (2.0 * KFoliagePiGLSL);
  float TintSpan = 0.18;
  float TintScale = 1.0 + (DensityHash.z - 0.5) * 2.0 * TintSpan;

  uint Base = Slot * 8u;
  uBladeBuffer.uBlades[Base + 0u] = floatBitsToUint(WorldXZ.x);
  uBladeBuffer.uBlades[Base + 1u] = floatBitsToUint(Height);
  uBladeBuffer.uBlades[Base + 2u] = floatBitsToUint(WorldXZ.y);
  uBladeBuffer.uBlades[Base + 3u] = FoliagePackYawScale(Yaw, Scale);
  uBladeBuffer.uBlades[Base + 4u] = floatBitsToUint(TintScale);
  uBladeBuffer.uBlades[Base + 5u] = floatBitsToUint(1.0 + (DensityHash.x - 0.5) * 2.0 * (TintSpan * 0.75));
  uBladeBuffer.uBlades[Base + 6u] = floatBitsToUint(1.0 - (DensityHash.z - 0.5) * 2.0 * (TintSpan * 0.55));
  uBladeBuffer.uBlades[Base + 7u] = floatBitsToUint(DensityHash.x);
}
