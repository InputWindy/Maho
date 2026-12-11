
// ── the periodic lattice ─────────────────────────────────────────────────────────────────────────
uint CloudHashUint(uint X)
{
  X ^= X >> 16;
  X *= 0x7feb352du;
  X ^= X >> 15;
  X *= 0x846ca68bu;
  X ^= X >> 16;
  return X;
}

float CloudHashFloat(uint Hash)
{
  return float(Hash & 0x00ffffffu) / 16777215.0;
}

int CloudWrapCell(int Cell, int Period)
{
  int SafePeriod = max(Period, 1);
  return ((Cell % SafePeriod) + SafePeriod) % SafePeriod;
}

uint CloudCellHash(ivec3 Cell, uint Seed)
{
  return CloudHashUint(uint(Cell.x) * 0x9e3779b1u ^ uint(Cell.y) * 0x85ebca77u
    ^ uint(Cell.z) * 0xc2b2ae3du ^ Seed);
}

vec3 CloudCellJitter(ivec3 Cell, uint Seed)
{
  uint H = CloudCellHash(Cell, Seed);
  return vec3(CloudHashFloat(H), CloudHashFloat(CloudHashUint(H ^ 0x68bc21ebu)),
              CloudHashFloat(CloudHashUint(H ^ 0x02e5be93u)));
}

vec3 CloudGradient(uint Hash)
{
  const vec3 KGradients[12] = vec3[12](
    vec3( 1.0,  1.0,  0.0), vec3(-1.0,  1.0,  0.0), vec3( 1.0, -1.0,  0.0), vec3(-1.0, -1.0,  0.0),
    vec3( 1.0,  0.0,  1.0), vec3(-1.0,  0.0,  1.0), vec3( 1.0,  0.0, -1.0), vec3(-1.0,  0.0, -1.0),
    vec3( 0.0,  1.0,  1.0), vec3( 0.0, -1.0,  1.0), vec3( 0.0,  1.0, -1.0), vec3( 0.0, -1.0, -1.0));
  return KGradients[Hash % 12u];
}

// The quintic fade: C2-continuous, so the lattice leaves no crease in the baked volume.
float CloudFade(float T)
{
  return T * T * T * (T * (T * 6.0 - 15.0) + 10.0);
}

float CloudPerlin(vec3 P, int Period, uint Seed)
{
  vec3  FloorP = floor(P);
  ivec3 Base   = ivec3(FloorP);
  vec3  Frac   = P - FloorP;
  vec3  U      = vec3(CloudFade(Frac.x), CloudFade(Frac.y), CloudFade(Frac.z));

  float Sum = 0.0;
  for (int Corner = 0; Corner < 8; ++Corner)
  {
    ivec3 Offset = ivec3(Corner & 1, (Corner >> 1) & 1, (Corner >> 2) & 1);
    uint  Hash   = CloudCellHash(ivec3(CloudWrapCell(Base.x + Offset.x, Period),
                                      CloudWrapCell(Base.y + Offset.y, Period),
                                      CloudWrapCell(Base.z + Offset.z, Period)), Seed);
    vec3  Delta  = Frac - vec3(Offset);
    vec3  Weight = mix(1.0 - U, U, vec3(Offset));
    Sum += dot(CloudGradient(Hash), Delta) * (Weight.x * Weight.y * Weight.z);
  }
  return Sum;
}

float CloudWorley(vec3 P, int Period, uint Seed)
{
  vec3  FloorP = floor(P);
  ivec3 Base   = ivec3(FloorP);
  vec3  Frac   = P - FloorP;

  float Best = 1.0e9;
  for (int Oz = -1; Oz <= 1; ++Oz)
  {
    for (int Oy = -1; Oy <= 1; ++Oy)
    {
      for (int Ox = -1; Ox <= 1; ++Ox)
      {
        ivec3 Cell   = ivec3(CloudWrapCell(Base.x + Ox, Period), CloudWrapCell(Base.y + Oy, Period),
                             CloudWrapCell(Base.z + Oz, Period));
        vec3  Jitter = CloudCellJitter(Cell, Seed);
        vec3  Delta  = vec3(float(Ox), float(Oy), float(Oz)) - Frac + Jitter;
        Best         = min(Best, dot(Delta, Delta));
      }
    }
  }
  return sqrt(max(Best, 0.0));
}

float CloudWorleyBlob(vec3 P, int Period, uint Seed)
{
  return 1.0 - clamp(CloudWorley(P, Period, Seed), 0.0, 1.0);
}

float CloudValueNoise2(vec2 P, int Period, uint Seed)
{
  vec2  FloorP = floor(P);
  ivec2 Base   = ivec2(FloorP);
  vec2  Frac   = P - FloorP;
  vec2  U      = Frac * Frac * (3.0 - 2.0 * Frac);

  float V00 = CloudHashFloat(CloudCellHash(ivec3(CloudWrapCell(Base.x, Period), CloudWrapCell(Base.y, Period), 0), Seed));
  float V10 = CloudHashFloat(CloudCellHash(ivec3(CloudWrapCell(Base.x + 1, Period), CloudWrapCell(Base.y, Period), 0), Seed));
  float V01 = CloudHashFloat(CloudCellHash(ivec3(CloudWrapCell(Base.x, Period), CloudWrapCell(Base.y + 1, Period), 0), Seed));
  float V11 = CloudHashFloat(CloudCellHash(ivec3(CloudWrapCell(Base.x + 1, Period), CloudWrapCell(Base.y + 1, Period), 0), Seed));
  float Bottom = mix(V00, V10, U.x);
  float Top    = mix(V01, V11, U.x);
  return mix(Bottom, Top, U.y);
}

float CloudFbm2(vec2 Uv, int F0, uint Seed)
{
  float A = CloudValueNoise2(Uv * float(F0), F0, Seed);
  float B = CloudValueNoise2(Uv * float(F0 * 2), F0 * 2, Seed ^ 0x68bc21ebu);
  float C = CloudValueNoise2(Uv * float(F0 * 4), F0 * 4, Seed ^ 0x02e5be93u);
  return 0.5 * A + 0.25 * B + 0.125 * C;
}

// The bake stages do NOT include the public snippet (they have no frame block and no consumer), so the one
// remap they need is declared here -- `CloudNoiseRemap`, the exact mirror of `CloudRemapCpu`.
float CloudNoiseRemap(float Value, float InMin, float InMax, float OutMin, float OutMax)
{
  float Window = InMax - InMin;
  if (abs(Window) < 1.0e-6)
  {
    return mix(OutMin, OutMax, (Value > 0.0) ? 1.0 : 0.0);
  }
  float T = clamp((Value - InMin) / Window, 0.0, 1.0);
  return OutMin + (OutMax - OutMin) * T;
}
