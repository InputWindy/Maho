// Maho Water: underwater optics + the shared WaterInfoTexture (from <Water/IWater.h>)
// Every entry point is parameter-driven: NO binding, NO uniform block is declared here.

struct WaterUnderwaterState
{
  float bUnderwater;          // 1.0 == the eye is below the wave surface
  float SubmersionDepth;      // SIGNED: > 0 under the surface (metres)
  vec3  Transmittance;        // exp(-Absorption * depth), per channel
  vec3  FogColor;             // the radiance the underwater fog converges to
  float FogDensity;           // 1 - exp(-Extinction * depth)
  float CausticAttenuation;   // exp(-Falloff * depth)
  float WaterlineBand;        // 1 exactly at the surface, 0 beyond the band
  float RefractionStrength;   // band * the configured screen-space scale
  float SunTransmittance;     // exp(-Attenuation * depth / 10)
};

float WaterUnderwaterFogDensity(float Depth, float Extinction)
{
  return 1.0 - exp(-max(Extinction, 0.0) * max(Depth, 0.0));
}

float WaterUnderwaterCaustics(float Depth, float Falloff)
{
  return exp(-max(Falloff, 0.0) * max(Depth, 0.0));
}

// The waterline band: 1 AT the surface and 0 one band-height away, on BOTH sides of it (the meniscus the
// refraction pass fades in as the eye crosses the plane).
float WaterUnderwaterBand(float Depth, float BandHeight)
{
  float Range = max(BandHeight, 1.0e-3);
  float T     = clamp(abs(Depth) / Range, 0.0, 1.0);
  return 1.0 - T * T * (3.0 - 2.0 * T);
}

float WaterUnderwaterSun(float Depth, float Attenuation)
{
  return exp(-max(Attenuation, 0.0) * max(Depth, 0.0) / 10.0);
}

vec3 WaterUnderwaterTransmittanceRGB(vec3 Absorption, float Depth)
{
  return exp(-max(Absorption, vec3(0.0)) * max(Depth, 0.0));
}

// The exponential absorption fog over an OPTICAL PATH (the distance the view ray travels through the
// medium), not over the vertical column: that is what makes a grazing shoreline shot read as deep water
// instead of a 20 cm sheet, and it is the same distinction the surface stage makes with
// `WaterApplyAbsorptionSplit(Bottom, Scatter, Absorption, ViewWaterDist, WaterDepth)`: the EXTINCTION
// follows the slant optical path while the in-scattering follows the vertical column.
vec3 WaterUnderwaterApply(vec3 SceneColor, float OpticalPath, vec3 Absorption, vec3 InScatter,
  float Extinction)
{
  vec3  T   = WaterUnderwaterTransmittanceRGB(Absorption, OpticalPath);
  float Fog = WaterUnderwaterFogDensity(OpticalPath, Extinction);
  return SceneColor * T + InScatter * Fog;
}

// Identical to `Maho::EvaluateUnderwaterStateCpu`, field for field (`SurfaceHeight` is the DISPLACED wave
// height at the eye's own XZ, so a crest passing over the eye flips the state exactly when it should).
WaterUnderwaterState WaterEvaluateUnderwater(vec3 CameraPosition, float SurfaceHeight, vec3 Absorption,
  vec3 InScatter, float Extinction, float CausticFalloff, float BandHeight, float RefractionScale,
  float SunAttenuation, float Threshold)
{
  WaterUnderwaterState State;
  State.SubmersionDepth    = SurfaceHeight - CameraPosition.y;
  float Depth              = max(State.SubmersionDepth, 0.0);
  State.bUnderwater        = (State.SubmersionDepth > Threshold) ? 1.0 : 0.0;
  State.Transmittance      = WaterUnderwaterTransmittanceRGB(Absorption, Depth);
  State.FogColor           = InScatter;
  State.FogDensity         = WaterUnderwaterFogDensity(Depth, Extinction);
  State.CausticAttenuation = WaterUnderwaterCaustics(Depth, CausticFalloff);
  State.WaterlineBand      = WaterUnderwaterBand(State.SubmersionDepth, BandHeight);
  State.RefractionStrength = max(RefractionScale, 0.0) * State.WaterlineBand;
  State.SunTransmittance   = WaterUnderwaterSun(Depth, SunAttenuation);
  return State;
}

// ── The shared WaterInfoTexture fetch ───────────────────────────────────────────────────────────
//
// `OriginXZ` is the world XZ of texel (0,0)'s CENTRE and `WorldSize` spans `Resolution` texels, i.e. the
// `Maho::FWaterInfoDesc` contract. The sampler must be `LinearClamp`. The four channels are
// `R` = water surface height, `G` = water depth, `BA` = the 2D flow -- the mirror of `FWaterInfoSample`.
vec4 WaterInfoFetch(sampler2D WaterInfoTexture, vec2 WorldXZ, vec2 OriginXZ, float WorldSize,
  float Resolution)
{
  float TexelSize = max(WorldSize, 1.0e-3) / max(Resolution, 1.0);
  vec2  Texel     = (WorldXZ - OriginXZ) / TexelSize;
  vec2  Uv        = (Texel + 0.5) / max(Resolution, 1.0);
  return textureLod(WaterInfoTexture, Uv, 0.0);
}

float WaterInfoSurfaceHeight(sampler2D WaterInfoTexture, vec2 WorldXZ, vec2 OriginXZ,
  float WorldSize, float Resolution)
{
  return WaterInfoFetch(WaterInfoTexture, WorldXZ, OriginXZ, WorldSize, Resolution).r;
}

float WaterInfoDepth(sampler2D WaterInfoTexture, vec2 WorldXZ, vec2 OriginXZ, float WorldSize,
  float Resolution)
{
  return WaterInfoFetch(WaterInfoTexture, WorldXZ, OriginXZ, WorldSize, Resolution).g;
}

vec2 WaterInfoFlow(sampler2D WaterInfoTexture, vec2 WorldXZ, vec2 OriginXZ, float WorldSize,
  float Resolution)
{
  return WaterInfoFetch(WaterInfoTexture, WorldXZ, OriginXZ, WorldSize, Resolution).ba;
}
