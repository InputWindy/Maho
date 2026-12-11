// Maho Water: Gerstner + Vlachos flow + Beer-Lambert optics (from <Water/IWater.h>)
// The uniform block `WaterFrame` (544 B) is GENERATED from `Private/Shaders/Blocks/WaterFrame.block`
// (`maho_generate_ubo_layout`) and spliced at this marker by `Maho::BuildWaterGlsl`, so the field list,
// the std140 offsets and the `binding` live in exactly one place.
const uint  KWaterMaxWavesGLSL = 8u;
const float KWaterPiGLSL       = 3.14159265359;

//@MAHO_UBO_BLOCK@

// The Reverse-Z contract in one line: `depth` is the STORED value (1.0 near, 0.0 far), so multiplying the
// inverse projection by it is the whole reconstruction -- no near / far constants, no log trick.
vec3 WaterReconstructWorldPosition(vec2 Uv, float DepthValue)
{
  vec4 Clip  = vec4(Uv * 2.0 - 1.0, DepthValue, 1.0);
  vec4 World = uWater.uInvViewProj * Clip;
  return (abs(World.w) > 1.0e-6) ? (World.xyz / World.w) : vec3(0.0);
}

vec3 WaterGerstnerNormal(vec3 Tangent, vec3 Bitangent)
{
  return normalize(cross(Bitangent, Tangent));
}

// The multi-train Gerstner sum, expression-for-expression identical to `EvaluateGerstnerCpu`.
void WaterGerstnerSum(vec2 WorldXZ, float Time, out vec3 OutDisplacement, out vec3 OutTangent,
  out vec3 OutBitangent, out float OutJacobian)
{
  vec3  Displacement = vec3(0.0);
  vec3  Tangent      = vec3(1.0, 0.0, 0.0);
  vec3  Bitangent    = vec3(0.0, 0.0, 1.0);
  uint  Count        = uint(clamp(uWater.uSurfaceParams.y, 0.0, float(KWaterMaxWavesGLSL)));
  for (uint Index = 0u; Index < Count; ++Index)
  {
    vec2  Dir        = uWater.uWaves[Index].xy;
    float Steepness  = uWater.uWaves[Index].z;
    float WaveNumber = uWater.uWaves[Index].w;
    float Omega      = uWater.uWavePhase[Index].x;
    float Amplitude  = uWater.uWavePhase[Index].y;
    if (Steepness <= 0.0)
    {
      continue;
    }
    float Phase = WaveNumber * dot(Dir, WorldXZ) - Omega * Time;
    float C     = cos(Phase);
    float S     = sin(Phase);

    Displacement.x += Amplitude * Dir.x * C;
    Displacement.z += Amplitude * Dir.y * C;
    Displacement.y += Amplitude * S;

    Tangent.x   += -Steepness * Dir.x * Dir.x * S;
    Tangent.y   +=  Steepness * Dir.x * C;
    Tangent.z   += -Steepness * Dir.x * Dir.y * S;

    Bitangent.x += -Steepness * Dir.x * Dir.y * S;
    Bitangent.y +=  Steepness * Dir.y * C;
    Bitangent.z += -Steepness * Dir.y * Dir.y * S;
  }

  OutDisplacement = Displacement;
  OutTangent      = Tangent;
  OutBitangent    = Bitangent;
  OutJacobian     = Tangent.x * Bitangent.z - Bitangent.x * Tangent.z;
}

// Vlachos 2010: the triangle weight of the SECOND layer. The layer about to wrap is the one whose weight
// has already reached zero, so the streaming detail never pops back to its start. `OutWeight1` IS the
// blend factor (`OutWeight0 == 1 - OutWeight1`), which is why the CPU mirror calls it `Blend`.
void WaterFlowWeights(out float OutWeight0, out float OutWeight1)
{
  float Blend = clamp(abs(2.0 * uWater.uFlow.z - 1.0), 0.0, 1.0);
  OutWeight1 = Blend;
  OutWeight0 = 1.0 - Blend;
}

// The analytic gradient of a three-octave directional wavelet field; the flowmap samples it twice.
vec2 WaterDetailGradient(vec2 P)
{
  vec2  Gradient = vec2(0.0);
  vec2  DirA = vec2(0.83, 0.31);
  vec2  DirB = vec2(-0.42, 0.91);
  vec2  DirC = vec2(0.66, -0.75);
  float PhaseA = dot(P, DirA) * 6.2832 + 1.7;
  float PhaseB = dot(P, DirB) * 12.566 + 4.1;
  float PhaseC = dot(P, DirC) * 25.133 + 0.6;
  Gradient += DirA * (6.2832 * 0.0300) * cos(PhaseA);
  Gradient += DirB * (12.566 * 0.0160) * cos(PhaseB);
  Gradient += DirC * (25.133 * 0.0075) * cos(PhaseC);
  return Gradient;
}

// The dual-phase flowmap detail normal: two copies of the same field, offset by their own phase and
// cross-faded by the Vlachos weights.
vec3 WaterDetailNormal(vec2 WorldXZ)
{
  float Weight0;
  float Weight1;
  WaterFlowWeights(Weight0, Weight1);
  float Scale = max(uWater.uFlow.y, 0.01);
  vec2  FlowA = vec2(0.75, 0.35) * uWater.uFlow.z;
  vec2  FlowB = vec2(-0.62, 0.55) * uWater.uFlow.w;
  vec2  GradientA = WaterDetailGradient(WorldXZ * Scale + FlowA);
  vec2  GradientB = WaterDetailGradient(WorldXZ * Scale * 1.37 + FlowB);
  // The Vlachos cross-fade itself: `w0 + w1 == 1`, so the detail never darkens or brightens as it streams.
  vec2  Gradient  = GradientA * Weight0 + GradientB * Weight1;
  return normalize(vec3(-Gradient.x, 1.0, -Gradient.y));
}

float WaterBeerLambert(float Absorption, float Depth)
{
  return exp(-max(Absorption, 0.0) * max(Depth, 0.0));
}

vec3 WaterBeerLambertRGB(vec3 Absorption, float Depth)
{
  return exp(-max(Absorption, vec3(0.0)) * max(Depth, 0.0));
}

vec3 WaterApplyAbsorption(vec3 Bottom, vec3 Scatter, vec3 Absorption, float Depth)
{
  vec3 T = WaterBeerLambertRGB(Absorption, Depth);
  return Bottom * T + Scatter * (1.0 - T);
}

// The water body's radiance when the two optical distances DIFFER, which is the normal case for a surface
// seen at any angle: the seabed radiance is extincted over the whole SLANT path to the eye
// (`exp(-sigma_t * PathDistance)`) while the in-scattering is generated inside the water COLUMN
// (`Scatter * (1 - exp(-sigma_t * ColumnDepth))`, the single-scatter integral of a homogeneous slab).
// `WaterApplyAbsorption` above is the special case `PathDistance == ColumnDepth` (a straight-down view,
// or an underwater full-column look); a surface stage must use THIS form, because a 1.5 m lake seen at a
// grazing angle has a 20 m path and a 1.5 m column at the same time.
vec3 WaterApplyAbsorptionSplit(vec3 Bottom, vec3 Scatter, vec3 Absorption, float PathDistance,
  float ColumnDepth)
{
  vec3 Extinction = WaterBeerLambertRGB(Absorption, PathDistance);
  vec3 Column     = 1.0 - WaterBeerLambertRGB(Absorption, ColumnDepth);
  return Bottom * Extinction + Scatter * Column;
}

float WaterSchlickFresnel(float CosTheta, float F0)
{
  float SafeF0  = clamp(F0, 0.0, 1.0);
  float Cos     = clamp(CosTheta, 0.0, 1.0);
  float OneMinus = 1.0 - Cos;
  float Squared  = OneMinus * OneMinus;
  return SafeF0 + (1.0 - SafeF0) * Squared * Squared * OneMinus;
}

float WaterGgxDistribution(float NdotH, float Roughness)
{
  float Alpha   = clamp(Roughness, 0.01, 1.0);
  Alpha         = Alpha * Alpha;
  float AlphaSq = Alpha * Alpha;
  float Cos     = clamp(NdotH, 0.0, 1.0);
  float D       = Cos * Cos * (AlphaSq - 1.0) + 1.0;
  return AlphaSq / (KWaterPiGLSL * D * D);
}

float WaterGgxGeometry(float NdotV, float NdotL, float Roughness)
{
  float R = clamp(Roughness, 0.01, 1.0);
  float K = (R + 1.0) * (R + 1.0) / 8.0;
  float V = clamp(NdotV, 0.0, 1.0);
  float L = clamp(NdotL, 0.0, 1.0);
  return (V / (V * (1.0 - K) + K)) * (L / (L * (1.0 - K) + K));
}

vec2 WaterHash2(vec2 P)
{
  vec3 P3 = fract(vec3(P.x, P.y, P.x) * vec3(0.1031, 0.1030, 0.0973));
  P3 += dot(P3, vec3(P3.y, P3.z, P3.x) + 33.33);
  return fract(vec2(P3.x + P3.y, P3.x + P3.z) * vec2(P3.z, P3.y));
}

// One Voronoi web layer: 1 exactly on a cell boundary (the caustic filament), 0 deep inside a cell.
float WaterCausticLayer(vec2 P)
{
  vec2  Cell  = floor(P);
  vec2  Local = P - Cell;
  float Nearest = 8.0;
  float Second  = 8.0;
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      vec2  Neighbor = vec2(float(OffsetX), float(OffsetY));
      vec2  Jitter   = WaterHash2(Cell + Neighbor);
      vec2  Delta    = Neighbor + Jitter - Local;
      float Distance = dot(Delta, Delta);
      if (Distance < Nearest)
      {
        Second  = Nearest;
        Nearest = Distance;
      }
      else if (Distance < Second)
      {
        Second = Distance;
      }
    }
  }
  float Edge  = sqrt(Second) - sqrt(Nearest);
  float T     = clamp(Edge / 0.55, 0.0, 1.0);
  float Smooth = T * T * (3.0 - 2.0 * T);
  return 1.0 - Smooth;
}

// The double-layer, counter-flowing caustic web (identical to `WaterVoronoiCaustics`).
float WaterVoronoiCaustics(vec2 WorldXZ, float Time, float Scale)
{
  float SafeScale = max(Scale, 0.01);
  float A = WaterCausticLayer(WorldXZ * SafeScale + vec2(Time * 0.060, Time * 0.037));
  float B = WaterCausticLayer(WorldXZ * SafeScale * 1.37 - vec2(Time * 0.045, Time * 0.071));
  return clamp(A * (0.65 + 0.35 * B), 0.0, 1.0);
}

// Three-sine break-up noise for the shoreline foam (deterministic on both sides).
float WaterFoamNoise(vec2 P, float Time)
{
  float A = sin(P.x * 1.7 + P.y * 2.3 + Time * 1.1);
  float B = sin(P.x * 4.1 - P.y * 3.3 - Time * 1.7 + 0.9);
  float C = sin(P.x * 8.3 + P.y * 7.1 + Time * 2.3 + 2.1);
  return clamp(0.5 + 0.25 * A + 0.15 * B + 0.10 * C, 0.0, 1.0);
}
