/// @file
/// @brief The foliage GLSL stages: the `Foliage.Generate` placement kernel, the `Foliage.Interaction`
///        elastic-field kernel, the blade vertex stage and the blade pixel stage.
///
/// Every stage is assembled from the PUBLIC snippet `KFoliageGlsl`, so the CPU reference in
/// `Public/Foliage/IFoliage.h` (and the CPU fallback generator in `FoliageMath.h`) and the GPU
/// implementation are the same expression tree by construction.
///
/// The blade geometry is a static 10-vertex / 24-index strip uploaded ONCE in `Initialize`; every blade in
/// the meadow is one instance of it, and its world transform comes from the 32 B record the instance index
/// addresses. That is why a million blades cost zero bytes of per-frame vertex bandwidth.
///
/// Two things are worth spelling out because they are load-bearing:
///   - **The blade buffer is declared as `uint` words** on both sides. A `vec4` declaration would carry the
///     packed yaw/scale word as a float bit pattern through a float register, and a driver is free to
///     canonicalise a signalling NaN on the way -- integers are never canonicalised.
///   - **The wind displacement already contains `h * h`** (`FoliageWindBend` applies it). The interaction
///     field does not, so the vertex stage multiplies the FIELD offset by `h * h` itself. Multiplying the
///     wind again would pin the tip instead of the root and flatten the meadow into a carpet.
#pragma once

#include <Foliage/IFoliage.h>

#include <string>
#include <string_view>

namespace Maho::FoliageShaders
{

/// @brief `Foliage.Generate`: one invocation per density cell, `atomicAdd` into the compact blade list.
///
/// The pass exists to make the plan a GPU-side one. Per cell it
///   1. snaps the layer grid to whole WORLD lattice cells, derives the cell's world lattice centre and a
///      deterministic hash jitter from the WORLD cell (`FoliageHash3`, sin-free) -- never from the
///      layer-local thread index, so no blade can follow the camera,
///   2. rejects the annulus' outside (`InnerRadius` / `OuterRadius`),
///   3. samples the caller's height map for the ground height AND the central-difference normal (a steep
///      slope grows no grass),
///   4. rejects the lake bed (`Height < WaterLevel + WaterClearance`),
///   5. compares a second hash against the density mask and the distance fade,
///   6. sphere-tests the six frustum planes,
///   7. `atomicAdd`s the shared instance counter and, if there is room, writes the 8-word record.
///
/// The dispatch bound (`sum(CountX * CountZ) <= MaxVisibleBlades`, enforced by `PlanLayers`) is what makes
/// step 7 safe without a clamping pass: the counter can never run past the buffer.
///
/// Bindings: `0` = the frame block, `4` = the height map, `5` = the density mask, `12` = the blade buffer,
/// `13` = the indirect arguments. Push constants: `FFoliageGeneratePush` (80 B).
[[nodiscard]] inline std::string BuildGenerateGlsl()
{
	return BuildFoliageGlsl(R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uHeightmap;
layout(set = 0, binding = 5) uniform sampler2D uDensityMask;

// The compact blade list: EIGHT uint words per blade, see `FoliageDecodeBlade`.
layout(set = 0, binding = 12, std430) writeonly buffer FoliageBlades
{
  uint uBlades[];
} uBladeBuffer;

// ONE `FRHIDrawIndexedIndirectCommand` (20 B) grown to a std430 row. `uInstanceCount` is the atomic
// counter the whole pass appends through; `uIndexCount` was written by the interaction pass.
layout(set = 0, binding = 13, std430) buffer FoliageArgs
{
  uint uIndexCount;
  uint uInstanceCount;
  uint uFirstIndex;
  int  uVertexOffset;
  uint uFirstInstance;
} uArgs;

layout(push_constant) uniform FoliageGeneratePush
{
  ivec4 uLayer;  // x = layer index, y / z = cell counts, w = seed
  vec4  uGrid;   // x / y = centre, z = spacing, w = jitter
  vec4  uRing;   // x / y = annulus, z / w = the fade window
  vec4  uBlade;  // x = layer density, y / z = the per-cell scale range, w unused
  ivec4 uBudget; // x = blade capacity
} uGen;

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
)GLSL");
}

/// @brief `Foliage.Interaction`: the elastic bend field, its whole-texel re-projection and the arg reset.
///
/// Per texel: re-project the previous value through the frame's integer scroll, decay it by
/// `exp(-dt * RecoverySpeed)`, add every interactor's radial push, clamp the magnitude and store. Invocation
/// `(0, 0)` additionally resets the indirect arguments -- this pass is the frame's FIRST meadow dispatch, so
/// the reset is ordered before the atomic append by construction.
///
/// Bindings: `0` = the frame block (the interactor table), `16` = the `R16G16_SFloat` field (storage image),
/// `12` = the indirect arguments. Push constants: `FFoliageInteractionPush` (64 B).
[[nodiscard]] inline std::string BuildInteractionGlsl()
{
	return BuildFoliageGlsl(R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;

// `rg16f` is a storage-image format only with `shaderStorageImageExtendedFormats`; the module checks the
// capability before it builds this pipeline, so the qualifier is always matched by the device here.
layout(set = 0, binding = 16, rg16f) uniform image2D uField;

layout(set = 0, binding = 12, std430) buffer FoliageArgs
{
  uint uIndexCount;
  uint uInstanceCount;
  uint uFirstIndex;
  int  uVertexOffset;
  uint uFirstInstance;
} uArgs;

layout(push_constant) uniform FoliageInteractionPush
{
  ivec4 uState; // x = resolution, y = interactor count, z = reset args, w unused
  vec4  uStep;  // x = dt, y = recovery speed, z = field edge, w = magnitude clamp
  vec4  uGrid;  // x / y = centre, z / w = the whole-texel scroll
  vec4  uMisc;  // x = strength multiplier
} uInteract;

const uint KFoliageBladeIndexCountGLSL = 24u;

void main()
{
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  int   Resolution = max(uInteract.uState.x, 1);

  // The frame's first dispatch owns the reset: a reset inside the appending dispatch would race the
  // `atomicAdd`s it is supposed to precede.
  if (uInteract.uState.z != 0 && Texel.x == 0 && Texel.y == 0)
  {
    uArgs.uIndexCount    = KFoliageBladeIndexCountGLSL;
    uArgs.uInstanceCount = 0u;
    uArgs.uFirstIndex    = 0u;
    uArgs.uVertexOffset  = 0;
    uArgs.uFirstInstance = 0u;
  }

  if (Texel.x >= Resolution || Texel.y >= Resolution)
  {
    return;
  }

  // The re-projection: the previous field is read at the texel PLUS the frame's integer scroll, so a
  // footprint keeps its WORLD position while the square follows the camera (a fixed world point sits at a
  // SMALLER local index once the square has moved towards it).
  ivec2 Source = Texel + ivec2(int(uInteract.uGrid.z), int(uInteract.uGrid.w));
  vec2  Bend   = vec2(0.0);
  if (Source.x >= 0 && Source.y >= 0 && Source.x < Resolution && Source.y < Resolution)
  {
    vec2 Previous = imageLoad(uField, Source).rg;
    Bend = Previous * exp(-max(uInteract.uStep.x, 0.0) * max(uInteract.uStep.y, 0.0));
  }

  float TexelSize = max(uInteract.uStep.z, 1.0e-3) / float(Resolution);
  vec2  WorldXZ = uInteract.uGrid.xy
    + (vec2(Texel) + vec2(0.5) - vec2(float(Resolution) * 0.5)) * TexelSize;

  int Interactors = clamp(uInteract.uState.y, 0, int(KFoliageMaxInteractorsGLSL));
  for (int Index = 0; Index < Interactors; ++Index)
  {
    vec4  Position = uFoliage.uInteractorPositions[Index];
    float Radius   = Position.w;
    float Strength = uFoliage.uInteractorStrengths[Index].x;
    if (Radius <= 1.0e-4 || Strength <= 0.0)
    {
      continue;
    }
    vec2  Delta    = WorldXZ - Position.xz;
    float Distance = length(Delta);
    if (Distance >= Radius)
    {
      continue;
    }
    float T      = Distance / Radius;
    float Weight = (1.0 - T * T * (3.0 - 2.0 * T)) * Strength;
    float Inv    = (Distance > 1.0e-4) ? (1.0 / Distance) : 0.0;
    vec2  Dir    = (Distance > 1.0e-4) ? (Delta * Inv) : vec2(1.0, 0.0);
    Bend += Dir * Weight;
  }

  Bend *= max(uInteract.uMisc.x, 0.0);
  float Length  = length(Bend);
  float MaxBend = max(uInteract.uStep.w, 0.0);
  if (Length > MaxBend && Length > 1.0e-6)
  {
    Bend *= MaxBend / Length;
  }
  imageStore(uField, Texel, vec4(Bend, 0.0, 1.0));
}
)GLSL");
}

/// @brief The blade vertex stage: the static strip, the packed record, the wind, the field and the seam.
///
/// `aBladeCorner` is `(side, height fraction)`: `side` is `-1` / `+1` and the height fraction runs `0` at
/// the root to `1` at the tip, so the strip's four segments are enough for `h * h` to read as an arc.
///
/// The root is PINNED: at `h == 0` the local position is `WorldPos + Right * side * Width * 0.5` with a
/// ZERO bend term, because both the wind and the field are multiplied by `h * h`.
[[nodiscard]] inline std::string BuildVertexGlsl(bool bGroundColor)
{
	std::string Defines;
	Defines += bGroundColor ? "#define FOLIAGE_GROUND_COLOR 1\n" : "#define FOLIAGE_GROUND_COLOR 0\n";

	return BuildFoliageGlsl(R"GLSL(
layout(set = 0, binding = 4) uniform sampler2D uField;
#if FOLIAGE_GROUND_COLOR
layout(set = 0, binding = 5) uniform sampler2D uGroundColor;
#endif

layout(set = 0, binding = 12, std430) readonly buffer FoliageBlades
{
  uint uBlades[];
} uBladeBuffer;

layout(location = 0) in vec2 aBladeCorner;

layout(location = 0) out vec3  vWorldPosition;
layout(location = 1) out vec3  vNormal;
layout(location = 2) out vec3  vRootColor;
layout(location = 3) out float vHeight;

void main()
{
  uint Base = uint(gl_InstanceIndex) * 8u;
  FoliageBlade Blade = FoliageDecodeBlade(uBladeBuffer.uBlades[Base + 0u],
    uBladeBuffer.uBlades[Base + 1u], uBladeBuffer.uBlades[Base + 2u], uBladeBuffer.uBlades[Base + 3u],
    uBladeBuffer.uBlades[Base + 4u], uBladeBuffer.uBlades[Base + 5u], uBladeBuffer.uBlades[Base + 6u],
    uBladeBuffer.uBlades[Base + 7u]);

  float H    = clamp(aBladeCorner.y, 0.0, 1.0);
  float Side = aBladeCorner.x;
  float H2   = H * H;

  float Height = max(uFoliage.uBladeParams.x, 0.001) * Blade.Scale;
  float Width  = max(uFoliage.uBladeParams.y, 0.0005);

  // The blade's own frame: it grows along +Y and its width axis is rotated by the packed yaw, so a meadow
  // is not a wall of parallel cards.
  vec2 Right = vec2(cos(Blade.Yaw), sin(Blade.Yaw));
  float Taper = 1.0 - 0.7 * H;
  vec3 Local  = vec3(Right.x * Side * Width * 0.5 * Taper, Height * H,
    Right.y * Side * Width * 0.5 * Taper);

  // The rolling wind. `FoliageWindBend` already carries the `h * h` factor; the per-blade `BendFactor`
  // offsets the time so a field of blades is not one rigid sheet.
  vec3 Wind = FoliageWindBend(Blade.WorldPos.xz, H, uFoliage.uCameraPosition.w + Blade.BendFactor * 2.7);

  // The footprint field does NOT: the `h * h` is applied here (and the droop term makes the tip arc down
  // instead of shearing sideways).
  vec2 Field      = FoliageSampleBendField(uField, Blade.WorldPos.xz);
  vec3 FieldBend  = vec3(Field.x, -length(Field) * 0.25, Field.y) * (H2 * max(uFoliage.uBladeParams.w, 0.0));

  float BendScale = max(uFoliage.uTerrainParams.w, 0.0);
  vec3  World     = Blade.WorldPos + Local + (Wind + FieldBend) * BendScale;

  // The second half of the world-rectangle rule (the generator is the first): a blade already in the buffer
  // when the camera crosses the edge is collapsed to a clipped position this frame instead of standing in
  // mid-air. A vertex stage cannot `discard`, so the whole strip is pushed outside the guard band and the
  // clipper removes it before rasterisation.
  if (!FoliageInsideWorldExtent(World.xz))
  {
    gl_Position = vec4(2.0, 2.0, 2.0, 1.0); // x > w and y > w: clipped on both axes
    vNormal        = vec3(0.0, 1.0, 0.0);
    vWorldPosition = World;
    vHeight        = H;
    vRootColor     = uFoliage.uTintRoot.rgb;
    return;
  }

  // The face normal is perpendicular to the strip's own plane; the pixel stage flips it for back faces.
  vNormal = vec3(Right.y, 0.0, -Right.x);

  vWorldPosition = World;
  vHeight        = H;

  // The root -> ground seam: the blade's root colour mixes towards the sampled ground colour, which is what
  // stops a meadow reading as thousands of stickers standing on the soil.
  vec3 RootTint = uFoliage.uTintRoot.rgb * Blade.Tint;
  vec3 Ground   = RootTint;
#if FOLIAGE_GROUND_COLOR
  vec2 GroundUv = FoliageWorldToUv(Blade.WorldPos.xz * max(uFoliage.uGroundBlend.y, 0.001));
  Ground = texture(uGroundColor, GroundUv).rgb;
#endif
  vRootColor   = mix(Ground, RootTint, 1.0 - clamp(uFoliage.uGroundBlend.x, 0.0, 1.0));
  gl_Position = uFoliage.uViewProj * vec4(World, 1.0);
}
)GLSL", Defines);
}

/// @brief The blade pixel stage: two-sided diffuse, the root -> tip ramp and the back-lit translucency.
///
/// The last term is the plan's `pow(max(dot(-ViewDir, SunDir), 0), 4) * TranslucencyColor`: a blade is a
/// thin translucent sheet, so the light that passes THROUGH it is strongest when the sun is behind it and
/// the eye is looking into it -- the "逆光通透" glow of a back-lit meadow.
[[nodiscard]] inline std::string BuildFragmentGlsl()
{
	return BuildFoliageGlsl(R"GLSL(
layout(location = 0) in vec3  vWorldPosition;
layout(location = 1) in vec3  vNormal;
layout(location = 2) in vec3  vRootColor;
layout(location = 3) in float vHeight;

layout(location = 0) out vec4 oColor;

void main()
{
  vec3 N = normalize(vNormal);
  if (!gl_FrontFacing)
  {
    N = -N;
  }
  vec3 Sun  = normalize(uFoliage.uSunDirection.xyz);
  vec3 View = normalize(uFoliage.uCameraPosition.xyz - vWorldPosition);

  float Tip   = pow(clamp(vHeight, 0.0, 1.0), max(uFoliage.uBladeParams.z, 0.25));
  vec3  Color = mix(vRootColor, uFoliage.uTintTip.rgb, Tip);

  // A two-sided leaf: the diffuse of whichever side faces the sun, plus the bounce a meadow receives from
  // the ground (which is why real grass is never black in the shadow of its own blade).
  float NdotL   = max(dot(N, Sun), 0.0);
  float Diffuse = 0.45 + 0.55 * NdotL + 0.20 * max(-N.y, 0.0);
  float SunGain = max(uFoliage.uSunDirection.w, 0.0) * 0.35;

  vec3 Lit = Color * Diffuse * (0.30 + SunGain);

  // The back-lit transmission: strongest when the sun is BEHIND the blade relative to the eye.
  float Back = pow(clamp(dot(-View, Sun), 0.0, 1.0), max(uFoliage.uGroundBlend.z, 1.0));
  Lit += uFoliage.uTranslucency.rgb * (Back * max(uFoliage.uTintRoot.w, 0.0) * (0.35 + 0.65 * Tip));

  oColor = vec4(clamp(Lit, 0.0, 1.0), 1.0);
}
)GLSL");
}

} // namespace Maho::FoliageShaders
