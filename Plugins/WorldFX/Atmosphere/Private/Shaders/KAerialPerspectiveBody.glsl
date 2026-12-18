
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

// The `AtmosphereLutBlock` declaration is GENERATED from `Private/Shaders/Blocks/AtmosphereLut.block`
// (`maho_generate_ubo_layout`) and spliced at this marker at binding 1. The consumer prefix already
// declares the frozen `AtmosphereFrameBlock` at binding 0.
//
// The two AP parameters ride in the LUT block's FREE `.w` channels (zero ABI change):
//   uLut.uOzoneAbsorption.w  = CameraAerialPerspectiveVolumeStartDepth (km)
//   uLut.uMultiScattering.w  = CameraAerialPerspectiveVolumeDepthSliceLength (km)
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uTransmittanceLut;
layout(binding = 5) uniform sampler2D uMultiScatteringLut;
layout(binding = 20, rgba16f) uniform image3D uAerialPerspectiveLut;

vec3 AtmosphereApSunTransmittance(float RadiusKm, float CosZenith, float PlanetRadiusKm,
  float TopRadiusKm)
{
  float Altitude = RadiusKm - PlanetRadiusKm;
  return texture(uTransmittanceLut,
    AtmosphereTransmittanceUvEx(Altitude, CosZenith, PlanetRadiusKm, TopRadiusKm)).rgb;
}

// The Camera Aerial Perspective volume (Hillaire 2020 / UE 5.6 `SkyAtmosphere.usf:1465-1640`).
//
// Per voxel `(x, y, z)`:
//   - xy is the SCREEN UV of the view ray (the camera basis lives in `uAtmosphere`);
//   - z is a SQUARE-SLICE depth sample: `SliceNorm = (z+0.5)/DepthResolution`, `NonLinSlice = SliceNorm^2
//     * DepthResolution`, `tMax = NonLinSlice * DepthSliceLengthKm`;
//   - the march runs `[StartDepth, min(StartDepth + tMax, groundOrTopIntersection)]` and integrates the
//     single-scattered radiance + multi-scattering LUT + sun illuminance, with the segment-exact
//     `(S - S*T) / max(SigmaT, 1e-9)` integral;
//   - it stores `(L.rgb, average(T))`. `Ground = false` here (the volume is the air IN FRONT of the
//     surface; the ground bounce belongs to the sky / surface terms).
void main()
{
  ivec3 Size  = imageSize(uAerialPerspectiveLut);
  ivec3 Voxel = ivec3(gl_GlobalInvocationID);
  if (Voxel.x >= Size.x || Voxel.y >= Size.y || Voxel.z >= Size.z)
  {
    return;
  }

  float PlanetRadius = max(uLut.uGeometry.x, 1.0);
  float TopRadius    = max(uLut.uGeometry.y, PlanetRadius + 1.0e-3);
  float SliceLengthKm = max(uLut.uMultiScattering.w, 0.001);
  float StartDepthKm  = max(uLut.uOzoneAbsorption.w, 0.0);

  // Square slice distribution: slices are dense near the camera and stretched at 96 km.
  float SliceNorm = (float(Voxel.z) + 0.5) / float(Size.z);
  float NonLinSlice = SliceNorm * SliceNorm * float(Size.z);
  float TMaxKm = NonLinSlice * SliceLengthKm;
  float EndKm = StartDepthKm + TMaxKm;

  vec2 ScreenUv = (vec2(Voxel.xy) + 0.5) / vec2(Size.xy);
  vec3 Direction = AtmosphereViewRay(ScreenUv * 2.0 - 1.0);
  float CosZenith = clamp(Direction.y, -1.0, 1.0);

  // Camera altitude: the authored `FAtmosphereParams::CameraAltitudeKm` plus the frame's world height
  // (metres -> km). A camera above the top sphere is moved to the ray's atmosphere entry; a ray that
  // never enters the atmosphere is empty air (`L = 0`, `T = 1`).
  float CameraAltitudeKm = max(uLut.uGeometry.z + max(uAtmosphere.uAtmosphereCameraPosition.y, 0.0) * 0.001,
    0.001);
  float Radius = PlanetRadius + CameraAltitudeKm;
  if (Radius > TopRadius)
  {
    float OldCos = CosZenith;
    float NewCos = OldCos;
    if (!AtmosphereMoveToTopAtmosphereEx(Radius, NewCos, TopRadius))
    {
      imageStore(uAerialPerspectiveLut, Voxel, vec4(0.0, 0.0, 0.0, 1.0));
      return;
    }
    float OldHorizontal = sqrt(max(1.0 - OldCos * OldCos, 0.0));
    float NewHorizontal = sqrt(max(1.0 - NewCos * NewCos, 0.0));
    if (OldHorizontal > 1.0e-6)
    {
      float Scale = NewHorizontal / OldHorizontal;
      Direction = vec3(Direction.x * Scale, NewCos, Direction.z * Scale);
    }
    else
    {
      Direction = vec3(NewHorizontal, NewCos, 0.0);
    }
    CosZenith = NewCos;
  }
  Radius = clamp(Radius, PlanetRadius + 0.0005, TopRadius);

  bool  bHitGround = false;
  float PathLength = AtmosphereRayLengthEx(Radius, CosZenith, PlanetRadius, TopRadius, bHitGround);
  float MarchEndKm = min(EndKm, PathLength);
  if (!(MarchEndKm > StartDepthKm))
  {
    imageStore(uAerialPerspectiveLut, Voxel, vec4(0.0, 0.0, 0.0, 1.0));
    return;
  }

  vec3  SunDirection = normalize(uLut.uSunDirection.xyz);
  float CosSun = clamp(dot(Direction, SunDirection), -1.0, 1.0);

  // Adaptive steps per slice: the near slices are short and the far slices span kilometres.
  int   Steps = min(max(int(Voxel.z) + 2, 4), 16);
  float StepKm = (MarchEndKm - StartDepthKm) / float(Steps);

  vec3 Accumulated = vec3(0.0);
  vec3 ViewTransmittance = vec3(1.0);
  for (int Index = 0; Index < 16; ++Index)
  {
    if (Index >= Steps)
    {
      break;
    }
    float T = StartDepthKm + (float(Index) + 0.5) * StepKm;
    vec3  Position = vec3(Direction.x * T, Radius + Direction.y * T, Direction.z * T);
    float SampleRadius = sqrt(max(dot(Position, Position), 0.0));
    float Height = SampleRadius - PlanetRadius;

    vec3 SigmaR = AtmosphereRayleighDensityEx(Height, uLut.uRayleighScattering.rgb,
      uLut.uRayleighScattering.w);
    // `MieScattering` (x), NOT `MieExtinction` (y), is the scattering source; the extinction channel
    // still sets the transmittance (UE `SkyAtmosphereCommon.ush:348-352`).
    vec3 SigmaMExt  = AtmosphereMieDensityEx(Height, uLut.uMie.y, uLut.uMie.w);
    vec3 SigmaMScat = AtmosphereMieDensityEx(Height, uLut.uMie.x, uLut.uMie.w);
    vec3 SigmaO = AtmosphereOzoneDensity(Height, uLut.uOzoneAbsorption.rgb);
    vec3 SigmaT = SigmaR + SigmaMExt + SigmaO;
    vec3 SigmaS = SigmaR + SigmaMScat;

    float MuSun = dot(Position, SunDirection) / max(SampleRadius, 1.0e-6);
    vec3  SunT = AtmosphereApSunTransmittance(SampleRadius, MuSun, PlanetRadius, TopRadius);

    vec3 Phase = SigmaR * AtmosphereRayleighPhase(CosSun)
      + SigmaMScat * AtmosphereHenyeyGreenstein(CosSun, uLut.uMie.z);
    vec3 Multi = texture(uMultiScatteringLut,
      AtmosphereMultiScatteringUvEx(Height, MuSun, PlanetRadius, TopRadius)).rgb;

    vec3 Source = Phase * SunT + Multi * SigmaS;
    vec3 SampleT = exp(-SigmaT * StepKm);
    vec3 SinT = (Source - Source * SampleT) / max(SigmaT, vec3(1.0e-9));
    Accumulated += ViewTransmittance * SinT;
    ViewTransmittance *= SampleT;
  }

  // The AP volume holds a RADIANCE (like the SkyView LUT), so the sun's illuminance is applied here.
  vec3 Luminance = Accumulated * uLut.uSunIlluminance.rgb;
  if (any(isnan(Luminance)) || any(isinf(Luminance)))
  {
    Luminance = vec3(0.0);
  }
  if (any(isnan(ViewTransmittance)) || any(isinf(ViewTransmittance)))
  {
    ViewTransmittance = vec3(1.0);
  }
  float AverageTransmittance = clamp(dot(ViewTransmittance, vec3(1.0 / 3.0)), 0.0, 1.0);
  imageStore(uAerialPerspectiveLut, Voxel, vec4(max(Luminance, vec3(0.0)), AverageTransmittance));
}
