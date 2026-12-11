// Maho Foliage: GPU grass-sea model (from <Foliage/IFoliage.h>)
// The uniform block `FoliageFrame` (1408 B) is GENERATED from `Private/Shaders/Blocks/FoliageFrame.block`
// (`maho_generate_ubo_layout`) and spliced at this marker by `Maho::BuildFoliageGlsl`, so the field list,
// the std140 offsets and the `binding` live in exactly one place.
const uint  KFoliageMaxInteractorsGLSL = 32u;
const float KFoliagePiGLSL             = 3.14159265358979323846;
const float KFoliageMaxBladeScaleGLSL  = 4.0;

//@MAHO_UBO_BLOCK@

float FoliageFract(float Value)
{
  return Value - floor(Value);
}

// Dave Hoskins' `hash33`: pure fract / add / multiply, so the CPU mirror in <Foliage/IFoliage.h> agrees
// bit for bit (a `sin`-based hash would differ in the last bits between vendors).
vec3 FoliageHash3(vec3 P)
{
  float X = FoliageFract(P.x * 0.1031);
  float Y = FoliageFract(P.y * 0.1030);
  float Z = FoliageFract(P.z * 0.0973);
  float D = X * (Y + 33.33) + Y * (Z + 33.33) + Z * (X + 33.33);
  float Hx = X + D;
  float Hy = Y + D;
  float Hz = Z + D;
  return vec3(FoliageFract((Hx + Hy) * Hz), FoliageFract((Hx + Hz) * Hy),
    FoliageFract((Hy + Hz) * Hx));
}

// The integer WORLD lattice cell of one layer cell -- the CPU mirror is `FoliageWorldCellOf`.
//
// `floor(center / spacing)` only changes when the eye crosses a whole cell, so the world lattice a camera
// sees is a STABLE set of world points: a blade's jitter / yaw / scale / tint / density decision is hashed
// from these integers, so it can never slide or pop as the camera moves. Hashing the layer-LOCAL cell
// index instead would make the whole meadow translate rigidly with the eye -- the exact bug this fixes.
ivec2 FoliageWorldCellOf(vec2 CenterXZ, ivec2 Cell, ivec2 Count, float Spacing)
{
  float SafeSpacing = max(Spacing, 1.0e-3);
  ivec2 CenterCell  = ivec2(floor(CenterXZ / SafeSpacing));
  return CenterCell + Cell - (Count / 2);
}

// The world position of a world cell's lattice centre (`(worldCell + 0.5) * spacing`), the CPU mirror of
// `FoliageCellCenter`.
vec2 FoliageCellLattice(ivec2 WorldCell, float Spacing)
{
  return (vec2(WorldCell) + vec2(0.5)) * max(Spacing, 1.0e-3);
}

// The 32 B blade record, decoded from its EIGHT uint words.
//
// The buffer is shared by two shaders -- the generate kernel writes it, the vertex stage reads it -- and it
// is declared as integers rather than `vec4` rows on purpose: with a `vec4` declaration the packed
// yaw/scale word would travel as a float bit pattern, and a driver is free to canonicalise a signalling
// NaN on the way through a float register. Integers are never canonicalised, so the packing survives every
// vendor, and `uintBitsToFloat` is exact for the three real floats in the record.
struct FoliageBlade
{
  vec3  WorldPos;      // root position (world)
  float Yaw;           // radians
  float Scale;         // height multiplier
  vec3  Tint;          // per-blade colour multiplier
  float BendFactor;    // per-blade phase
};

uint FoliagePackYawScale(float Yaw, float Scale)
{
  float Yaw01 = FoliageFract(Yaw / (2.0 * KFoliagePiGLSL));
  Yaw01 = clamp(Yaw01, 0.0, 0.99999);
  float Scale01 = clamp(Scale / KFoliageMaxBladeScaleGLSL, 0.0, 1.0);
  uint YawBits   = uint(Yaw01 * 65535.0 + 0.5);
  uint ScaleBits = uint(Scale01 * 65535.0 + 0.5);
  return (YawBits << 16u) | (ScaleBits & 0xFFFFu);
}

float FoliageUnpackYaw(uint Packed)
{
  return (float((Packed >> 16u) & 0xFFFFu) / 65535.0) * (2.0 * KFoliagePiGLSL);
}

float FoliageUnpackScale(uint Packed)
{
  return (float(Packed & 0xFFFFu) / 65535.0) * KFoliageMaxBladeScaleGLSL;
}

FoliageBlade FoliageDecodeBlade(uint W0, uint W1, uint W2, uint W3, uint W4, uint W5, uint W6, uint W7)
{
  FoliageBlade Blade;
  Blade.WorldPos   = vec3(uintBitsToFloat(W0), uintBitsToFloat(W1), uintBitsToFloat(W2));
  Blade.Yaw        = FoliageUnpackYaw(W3);
  Blade.Scale      = FoliageUnpackScale(W3);
  Blade.Tint       = vec3(uintBitsToFloat(W4), uintBitsToFloat(W5), uintBitsToFloat(W6));
  Blade.BendFactor = uintBitsToFloat(W7);
  return Blade;
}

// `Uv = worldXZ / extent + 0.5`, the mapping the caller's height map was built with.
vec2 FoliageWorldToUv(vec2 WorldXZ)
{
  return vec2(WorldXZ.x * uFoliage.uWorldParams.z, WorldXZ.y * uFoliage.uWorldParams.w) + vec2(0.5);
}

// `true` when `WorldXZ` is inside the caller's terrain rectangle -- the CPU mirror is
// `FoliageInsideWorldRect`. `uWorldParams.xy` IS that rectangle's extent (the height map's world size), and
// a NON-POSITIVE one disables the test; the boundary itself is inclusive.
//
// Why it exists: the height sample below CLAMPS to the edge texel, so past the terrain's edge the kernel
// still gets a plausible "ground" height and happily grows blades in mid-air / over the cliff that ends the
// world. Rejecting here is what stops a meadow from spilling past the ground.
bool FoliageInsideWorldExtent(vec2 WorldXZ)
{
  vec2 HalfExtent = uFoliage.uWorldParams.xy * 0.5;
  if (HalfExtent.x <= 0.0 || HalfExtent.y <= 0.0)
  {
    return true;
  }
  return abs(WorldXZ.x) <= HalfExtent.x && abs(WorldXZ.y) <= HalfExtent.y;
}

float FoliageTerrainHeight(sampler2D Heightmap, vec2 WorldXZ)
{
  return texture(Heightmap, FoliageWorldToUv(WorldXZ)).r;
}

// The central-difference normal around the blade's XZ, so the slope measure is scale-free: sampling the
// four neighbours one height-map texel away and dividing by the world step is the same estimate the
// caller's own terrain shader makes.
vec3 FoliageTerrainNormal(sampler2D Heightmap, vec2 WorldXZ)
{
  float Step = max(uFoliage.uTerrainParams.z, 1.0e-4);
  float Left   = FoliageTerrainHeight(Heightmap, WorldXZ - vec2(Step, 0.0));
  float Right  = FoliageTerrainHeight(Heightmap, WorldXZ + vec2(Step, 0.0));
  float Down   = FoliageTerrainHeight(Heightmap, WorldXZ - vec2(0.0, Step));
  float Up     = FoliageTerrainHeight(Heightmap, WorldXZ + vec2(0.0, Step));
  return normalize(vec3(Left - Right, 2.0 * Step, Down - Up));
}

// The travelling gust wave + the flutter octave + the lateral sway, finally multiplied by h*h so the
// root is pinned to the ground. Identical to `FoliageWindBendCpu`.
vec3 FoliageWindBend(vec2 WorldXZ, float HeightFraction, float Time)
{
  vec2 Dir = uFoliage.uWindDirection.xy;
  float DirLengthSq = dot(Dir, Dir);
  Dir = (DirLengthSq > 1.0e-12) ? (Dir / sqrt(DirLengthSq)) : vec2(1.0, 0.0);
  vec2 Perp = vec2(-Dir.y, Dir.x);

  float Phase = dot(Dir, WorldXZ) * uFoliage.uWindParams.y - Time * uFoliage.uWindParams.z;
  float Gust  = 0.5 + 0.5 * sin(Phase);
  float Oct   = 0.5 + 0.5 * sin(Phase * 0.37 + 1.7);
  Gust *= 0.60 + 0.40 * Oct;

  float SwayPhase = dot(Perp, WorldXZ) * uFoliage.uWindDirection.z + Time * uFoliage.uWindDirection.w;
  float Sway      = 0.5 + 0.5 * sin(SwayPhase);

  float Amplitude = uFoliage.uWindParams.x * Gust + uFoliage.uWindParams.w * Sway;
  float Lateral   = 0.35 * uFoliage.uWindParams.w * Sway;

  float H2 = HeightFraction * HeightFraction;
  return vec3((Dir.x * Amplitude + Perp.x * Lateral) * H2, (-Amplitude * uFoliage.uTintTip.w) * H2,
    (Dir.y * Amplitude + Perp.y * Lateral) * H2);
}

// The bilinear interaction-field tap. Outside the square the field is zero (a footprint must not leak
// past the edge of the world square it belongs to).
vec2 FoliageSampleBendField(sampler2D Field, vec2 WorldXZ)
{
  vec2 Half = vec2(uFoliage.uFieldParams.z * 0.5);
  vec2 Uv   = (WorldXZ - uFoliage.uFieldParams.xy + Half) / max(uFoliage.uFieldParams.z, 1.0e-3);
  if (Uv.x < 0.0 || Uv.x > 1.0 || Uv.y < 0.0 || Uv.y > 1.0)
  {
    return vec2(0.0);
  }
  return texture(Field, Uv).rg;
}

bool FoliageSphereVisible(vec3 Center, float Radius)
{
  for (uint Index = 0u; Index < 6u; ++Index)
  {
    vec4 Plane = uFoliage.uFrustumPlanes[Index];
    if (dot(Plane.xyz, Center) + Plane.w < -Radius)
    {
      return false;
    }
  }
  return true;
}
