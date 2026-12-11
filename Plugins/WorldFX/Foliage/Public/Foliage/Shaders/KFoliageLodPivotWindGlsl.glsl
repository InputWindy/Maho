// Maho Foliage: LOD ladder + octahedral impostor + PivotPainter two-level wind
// (from <Foliage/IFoliage.h>; declares no binding of its own)
const float KFoliageLodPiGLSL = 3.14159265358979323846;
const int   KFoliageLodLevelLod0GLSL     = 0;
const int   KFoliageLodLevelLod1GLSL     = 1;
const int   KFoliageLodLevelImpostorGLSL = 2;
const int   KFoliageLodLevelCulledGLSL   = 3;

float FoliageLodSmoothStep(float Edge0, float Edge1, float Value)
{
  if (!(Edge1 > Edge0))
  {
    return (Value >= Edge1) ? 1.0 : 0.0;
  }
  float T = clamp((Value - Edge0) / (Edge1 - Edge0), 0.0, 1.0);
  return T * T * (3.0 - 2.0 * T);
}

// Octahedral (Crano) sphere -> unit square encode: no pole singularity, so a tree seen from directly
// above is an ordinary texel instead of a degenerate longitude row.
vec2 FoliageOctahedralEncode(vec3 Direction)
{
  float LengthSq = dot(Direction, Direction);
  vec3  Unit     = (LengthSq > 1.0e-12) ? (Direction * inversesqrt(LengthSq)) : vec3(0.0, 1.0, 0.0);
  float Sum      = abs(Unit.x) + abs(Unit.y) + abs(Unit.z);
  float Inv      = (Sum > 1.0e-9) ? (1.0 / Sum) : 0.0;
  vec2  Oct      = vec2(Unit.x * Inv, Unit.z * Inv);
  if (Unit.y < 0.0)
  {
    float SignX = (Oct.x >= 0.0) ? 1.0 : -1.0;
    float SignZ = (Oct.y >= 0.0) ? 1.0 : -1.0;
    Oct = vec2((1.0 - abs(Oct.y)) * SignX, (1.0 - abs(Oct.x)) * SignZ);
  }
  return Oct;
}

vec3 FoliageOctahedralDecode(vec2 Oct)
{
  float AbsX = abs(Oct.x);
  float AbsZ = abs(Oct.y);
  vec3  Unit = vec3(Oct.x, 1.0 - AbsX - AbsZ, Oct.y);
  if (Unit.y < 0.0)
  {
    float SignX = (Oct.x >= 0.0) ? 1.0 : -1.0;
    float SignZ = (Oct.y >= 0.0) ? 1.0 : -1.0;
    Unit.x = (1.0 - AbsZ) * SignX;
    Unit.z = (1.0 - AbsX) * SignZ;
  }
  float LengthSq = dot(Unit, Unit);
  return (LengthSq > 1.0e-12) ? (Unit * inversesqrt(LengthSq)) : vec3(0.0, 1.0, 0.0);
}

// The atlas tile a view direction selects (`0 .. N*N-1`), and its centre UV.
uint FoliageImpostorFrameIndex(vec3 ViewDirection, uint FramesPerAxis)
{
  uint  Axis  = clamp(FramesPerAxis, 1u, 32u);
  vec2  Oct   = FoliageOctahedralEncode(ViewDirection);
  float Scale = float(Axis);
  uint  CellX = min(Axis - 1u, uint(clamp(Oct.x * 0.5 + 0.5, 0.0, 1.0) * Scale));
  uint  CellZ = min(Axis - 1u, uint(clamp(Oct.y * 0.5 + 0.5, 0.0, 1.0) * Scale));
  return CellZ * Axis + CellX;
}

vec2 FoliageImpostorFrameUv(uint FrameIndex, uint FramesPerAxis)
{
  uint  Axis  = clamp(FramesPerAxis, 1u, 32u);
  uint  Index = FrameIndex % (Axis * Axis);
  float Scale = float(Axis);
  return vec2((float(Index % Axis) + 0.5) / Scale, (float(Index / Axis) + 0.5) / Scale);
}

vec3 FoliageImpostorFrameDirection(uint FrameIndex, uint FramesPerAxis)
{
  vec2 Uv = FoliageImpostorFrameUv(FrameIndex, FramesPerAxis);
  return FoliageOctahedralDecode(Uv * 2.0 - 1.0);
}

// The four-way ladder. `UseCoverage` may only PROMOTE (a big asset keeps a finer level further out).
int FoliageSelectLodLevel(vec3 InstancePos, vec3 CameraPos, float BoundingRadius, float CullDistance,
  float Lod0MaxDistance, float Lod1MaxDistance, bool UseCoverage, float Lod0MinCoverage,
  float Lod1MinCoverage)
{
  float Distance = length(InstancePos - CameraPos);
  if (!(Distance <= CullDistance))
  {
    return KFoliageLodLevelCulledGLSL;
  }
  int Level = (Distance <= Lod0MaxDistance) ? KFoliageLodLevelLod0GLSL
    : ((Distance <= Lod1MaxDistance) ? KFoliageLodLevelLod1GLSL : KFoliageLodLevelImpostorGLSL);
  if (UseCoverage && BoundingRadius > 0.0 && Distance > 1.0e-3)
  {
    float Coverage = BoundingRadius / Distance;
    if (Coverage >= Lod0MinCoverage)
    {
      Level = KFoliageLodLevelLod0GLSL;
    }
    else if (Coverage >= Lod1MinCoverage && Level > KFoliageLodLevelLod1GLSL)
    {
      Level = KFoliageLodLevelLod1GLSL;
    }
  }
  return Level;
}

// Position inside the level's fade band (`0` == just entered, `1` == leaving); `EndDistance` is that
// level's own far threshold (`CullDistance` for the impostor).
float FoliageLodFade01(int Level, float Distance, float EndDistance, float StartRatio)
{
  if (Level == KFoliageLodLevelCulledGLSL)
  {
    return 1.0;
  }
  float Start = max(EndDistance * StartRatio, 0.0);
  float End   = max(EndDistance, Start);
  if (!(End > Start))
  {
    return (Distance > End) ? 1.0 : 0.0;
  }
  return clamp((Distance - Start) / (End - Start), 0.0, 1.0);
}

// The per-instance dither threshold: uint arithmetic, which wraps exactly like the C++ mirror.
float FoliageLodDitherThreshold(uint SeedHash)
{
  uint Hash = SeedHash * 0x9E3779B9u + 0x85EBCA6Bu;
  Hash ^= Hash >> 15u;
  Hash *= 0x2545F491u;
  Hash ^= Hash >> 13u;
  Hash *= 0x9E3779B1u;
  Hash ^= Hash >> 16u;
  return float(Hash >> 8u) * (1.0 / 16777216.0);
}

bool FoliageLodDitherVisible(float Fade01, float DitherThreshold, float DitherStrength)
{
  return (Fade01 * clamp(DitherStrength, 0.0, 1.0)) <= DitherThreshold;
}

// The PivotPainter wind parameters (`FFoliagePivotWindConfig`, field for field).
struct FoliagePivotWindParams
{
  vec2  Direction;
  float TrunkAmplitude;
  float TrunkFrequency;
  float TrunkSpeed;
  float TrunkDroop;
  float BranchAmplitude;
  float BranchFrequency;
  float BranchSpeed;
  float BranchPhaseScale;
  float BranchHeightStart;
};

// Level 1 trunk sway (a slow travelling gust) + level 2 branch rocking around the LOCAL PIVOT. The
// `h * h` factor is applied LAST and the zero-height case returns immediately, so a root vertex is pinned
// to the ground to the last bit -- the same contract as `FoliageEvaluatePivotWindCpu`.
vec3 FoliagePivotWind(vec2 InstanceWorldXZ, vec3 LocalPosition, float HeightFraction, float Time,
  vec3 LocalPivot, float PivotPhase, uint PivotDepth, FoliagePivotWindParams P)
{
  float Height = clamp(HeightFraction, 0.0, 1.0);
  if (!(Height > 0.0))
  {
    return vec3(0.0);
  }

  vec2  Direction = P.Direction;
  float LengthSq  = dot(Direction, Direction);
  Direction = (LengthSq > 1.0e-12) ? (Direction / sqrt(LengthSq)) : vec2(1.0, 0.0);
  vec2  Perpendicular = vec2(-Direction.y, Direction.x);

  float Phase     = dot(Direction, InstanceWorldXZ) * P.TrunkFrequency - Time * P.TrunkSpeed;
  float Gust      = 0.5 + 0.5 * sin(Phase);
  float Octave    = 0.5 + 0.5 * sin(Phase * 0.37 + 1.7);
  float TrunkSway = P.TrunkAmplitude * (Gust * (0.60 + 0.40 * Octave));

  float H2 = Height * Height;
  vec3  Displacement = vec3(Direction.x * TrunkSway * H2, -TrunkSway * P.TrunkDroop * H2,
    Direction.y * TrunkSway * H2);

  if (PivotDepth >= 2u)
  {
    float Engage = FoliageLodSmoothStep(P.BranchHeightStart, 1.0, Height);
    if (Engage > 0.0)
    {
      float BranchPhase = dot(Direction, InstanceWorldXZ) * P.BranchFrequency + Time * P.BranchSpeed
        + PivotPhase * P.BranchPhaseScale + LocalPivot.y * P.BranchPhaseScale
        + dot(Perpendicular, LocalPivot.xz);
      float Rock  = 0.5 * sin(BranchPhase) + 0.5 * sin(BranchPhase * 0.53 + 2.1);
      float Angle = P.BranchAmplitude * Rock * Engage * H2;

      vec3  Arm    = LocalPosition - LocalPivot;
      vec3  AxisRaw = vec3(Direction.y, 0.0, -Direction.x);
      vec3  Axis   = (dot(AxisRaw, AxisRaw) > 1.0e-12) ? normalize(AxisRaw) : vec3(0.0, 0.0, 1.0);
      float CosA   = cos(Angle);
      float SinA   = sin(Angle);
      vec3  Rotated = Arm * CosA + cross(Axis, Arm) * SinA + Axis * (dot(Axis, Arm) * (1.0 - CosA));
      Displacement += Rotated - Arm;
    }
  }
  return Displacement;
}
