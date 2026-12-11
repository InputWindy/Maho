
float CloudDensityAt(vec3 P, out float OutHeightFraction, out float OutShapeDensity)
{
  OutHeightFraction = CloudHeightFraction(P);
  OutShapeDensity   = 0.0;

  vec2 WeatherUv = P.xz / max(uCloud.uLayerParams.z, 1.0) + uCloud.uWindParams.xy;
  if (OutHeightFraction <= 0.0 || OutHeightFraction >= 1.0)
  {
    return 0.0;
  }

  vec4 Weather = texture(uWeatherMap, WeatherUv);
  float Profile = CloudHeightProfile(OutHeightFraction, Weather.b);
  if (Profile <= 0.0)
  {
    return 0.0;
  }

  vec4  Base     = texture(uBaseShape, P / max(uCloud.uNoiseParams.x, 1.0));
  float ShapeFbm = Base.g * 0.625 + Base.b * 0.25 + Base.a * 0.125;
  float Shape    = CloudRemap(Base.r, ShapeFbm - 1.0, 1.0, 0.0, 1.0);
  float Coverage = clamp(Weather.r + uCloud.uNoiseParams.w, 0.0, 1.0);

  float Density = CloudThresholdRemap(Shape * Profile, 1.0 - Coverage);
  if (Density <= 0.0)
  {
    return 0.0;
  }

  float Erosion     = texture(uDetailNoise, P / max(uCloud.uNoiseParams.y, 1.0)).r;
  float ErosionMod  = mix(Erosion, 1.0 - Erosion, clamp(OutHeightFraction * 4.0, 0.0, 1.0));
  Density = CloudThresholdRemap(Density, ErosionMod * uCloud.uNoiseParams.z);
  if (Density <= 0.0)
  {
    return 0.0;
  }

  OutShapeDensity = Density;
  return Density * uCloud.uLayerParams.w * (1.0 + Weather.g * 1.6);
}

// The dimensionless optical depth along the sun ray from `P`. This is what the Wrenninge octaves consume:
// `exp(-depth * b^n)` needs the DEPTH, not the transmittance. `CloudDensityAt` already returns an EXTINCTION
// per metre, so the integral is the optical depth directly -- multiplying by an absorption again would
// double-count it and turn every cloud black.
float CloudLightOpticalDepth(vec3 P)
{
  float T0 = 0.0;
  float T1 = 0.0;
  if (!CloudShellInterval(P, uCloud.uSunDirection.xyz, T0, T1))
  {
    return 0.0;
  }
  uint  Steps      = uint(clamp(uCloud.uMarchParams.y, 2.0, 16.0));
  float StepLength = (T1 - T0) / float(Steps);
  float Depth = 0.0;
  for (uint Step = 0u; Step < Steps; ++Step)
  {
    float T = T0 + (float(Step) + 0.5) * StepLength;
    float H = 0.0;
    float S = 0.0;
    Depth += CloudDensityAt(P + uCloud.uSunDirection.xyz * T, H, S) * StepLength;
  }
  return Depth;
}
