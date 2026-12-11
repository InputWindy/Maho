
// ── Maho W3-2 / SC-10: L2 sky SH (UE SHCommon.ush sign convention) + cone-clipped irradiance ───────
struct SurfaceCacheSkySh9
{
  vec4 Coeff[9]; // xyz = the L2 coefficient (Maho basis), w unused
};

// The nine real L2 basis values (`Sh9EvaluateBasis`, this header's convention).
void SurfaceCacheSh9Basis(vec3 Direction, out float Basis[9])
{
  vec3  N = normalize(Direction);
  float X = N.x;
  float Y = N.y;
  float Z = N.z;
  Basis[0] = 0.282095;
  Basis[1] = 0.488603 * Y;
  Basis[2] = 0.488603 * Z;
  Basis[3] = 0.488603 * X;
  Basis[4] = 1.092548 * X * Y;
  Basis[5] = 1.092548 * Y * Z;
  Basis[6] = 0.315392 * (3.0 * Z * Z - 1.0);
  Basis[7] = 1.092548 * X * Z;
  Basis[8] = 0.546274 * (X * X - Y * Y);
}

// Ported from UE 5.6 SHCommon.ush:291-336 (EvaluateSHIrradiance), on THIS header's convention:
// the odd-m terms' signs are already carried by the basis, hence no leading minus below.
vec3 SurfaceCacheEvaluateSkyShIrradianceAoCone(SurfaceCacheSkySh9 Sh, vec3 Direction, float CosThetaAO)
{
  float T  = clamp(CosThetaAO, -1.0, 1.0);
  float T2 = T * T;
  float T3 = T2 * T;
  float T4 = T2 * T2;
  // UE's c0/c1/c2 normalized by their value at T == 0, so T == 0 is the un-coned irradiance.
  float KCone0 = max(0.0, 1.0 - T2);
  float KCone1 = max(0.0, 1.0 - T3);
  float KCone2 = max(0.0, 3.0 * (1.0 - T4) - 2.0 * (1.0 - T2));

  float Basis[9];
  SurfaceCacheSh9Basis(Direction, Basis);
  vec3 Accum = vec3(0.0);
  for (int Index = 0; Index < 9; ++Index)
  {
    float Scale = ((Index == 0) ? 1.0 : ((Index < 4) ? (2.0 / 3.0) : 0.25));
    float Cone  = ((Index == 0) ? KCone0 : ((Index < 4) ? KCone1 : KCone2));
    Accum += Sh.Coeff[Index].xyz * (Scale * Cone * Basis[Index]);
  }
  return Accum;
}

// Ported from UE 5.6 SHCommon.ush:203-210 (GetMaximumDirection): the three l == 1 coefficients ARE the
// direction of maximum radiance once the UE sign mapping is applied.
vec3 SurfaceCacheSkyShMaximumDirection(SurfaceCacheSkySh9 Sh)
{
  vec3 Luma = vec3(0.2126, 0.7152, 0.0722);
  float Cy = dot(Sh.Coeff[1].xyz, Luma);
  float Cz = dot(Sh.Coeff[2].xyz, Luma);
  float Cx = dot(Sh.Coeff[3].xyz, Luma);
  vec3  Direction = vec3(Cx, Cy, Cz);
  float LengthSq  = dot(Direction, Direction);
  return (LengthSq > 1.0e-8) ? Direction * inversesqrt(LengthSq) : vec3(0.0, 1.0, 0.0);
}
