
// Builds the tangent frame a normal map needs WITHOUT a tangent vertex stream.
//
// The frame is derived from the screen-space derivatives of the world position and of UV0 (Christian
// Schler's cotangent frame), which is exact for a surface whose UV mapping is affine in screen space and is
// the standard fallback every engine carries for geometry whose tangents were never generated -- exactly the
// case for an imported mesh whose `.glb` carried none. `GD_VERTEX_TANGENT` (when the pool has the stream)
// overrides it with the interpolated, higher-quality basis.
mat3 GDBuildTangentFrame(vec3 N, vec3 WorldPos, vec2 UV)
{
  const vec3 Dpx  = dFdx(WorldPos);
  const vec3 Dpy  = dFdy(WorldPos);
  const vec2 Duvx = dFdx(UV);
  const vec2 Duvy = dFdy(UV);
  const vec3 Dp2perp = cross(Dpy, N);
  const vec3 Dp1perp = cross(N, Dpx);
  vec3 T = Dp2perp * Duvx.x + Dp1perp * Duvy.x;
  vec3 B = Dp2perp * Duvx.y + Dp1perp * Duvy.y;
  const float InvMax = inversesqrt(max(max(dot(T, T), dot(B, B)), 1.0e-12));
  T *= InvMax;
  B *= InvMax;
  return mat3(T, B, N);
}

// The exponential height fog (Unreal's `ExponentialHeightFog` integral), evaluated analytically.
//
// Density at world height `y` is `D0 * exp(-k * (y - BaseHeight))`, so the optical depth along a ray of
// length `d` whose height changes by `dy` is
//
//   tau = D0 * exp(-k * h0) * d * (1 - exp(-k*dy)) / (k*dy),      h0 = eyeY - BaseHeight
//
// The `k*dy -> 0` limit (a perfectly HORIZONTAL ray, the only point where the expression is ill-defined) is
// evaluated with its Taylor series `1 - x/2 + x^2/6`, which is what keeps a horizon-looking camera from
// producing a 0/0 NaN that would poison every pixel below the sky. This is the SAME branch
// `IAtmosphereService::ComputeHeightFogCpu` takes, so the CPU reference and the GPU pixel agree.
vec3 GDApplyHeightFog(vec3 LinearColor, vec3 WorldPos)
{
  const float Density = uEnv.uFogColorDensity.w;
  if (!(Density > 0.0))
  {
    return LinearColor;
  }
  const vec3  ToEye    = pc.uCameraPos.xyz - WorldPos;
  const float Distance = length(ToEye);
  if (!(Distance > 1.0e-4))
  {
    return LinearColor;
  }
  const float Falloff = max(uEnv.uFogParams.x, 1.0e-5);
  const float Start   = max(uEnv.uFogParams.y, 0.0);
  // The fog only integrates the part of the ray BEYOND `StartDistance`. Scaling the whole-ray optical depth
  // by `(d - start) / d` is the standard cheap form of that cut: it is exact for a homogeneous medium and
  // errs on the side of LESS fog near the camera, which is the safe direction.
  const float RayLength = Distance - Start;
  if (!(RayLength > 0.0))
  {
    return LinearColor;
  }
  const float Fraction = RayLength / Distance;
  const float H0 = pc.uCameraPos.y - uEnv.uFogParams.z;
  const float Dy = WorldPos.y - pc.uCameraPos.y;
  const float KDy = Falloff * Dy;
  // Taylor branch for the horizontal-ray limit; the exact branch everywhere else.
  const float Shape = (abs(KDy) < 1.0e-4)
    ? (1.0 - 0.5 * KDy + (KDy * KDy) * (1.0 / 6.0))
    : ((1.0 - exp(-KDy)) / KDy);
  const float OpticalDepth = Density * exp(-Falloff * H0) * Distance * Fraction * Shape;
  const float Transmittance = exp(-max(OpticalDepth, 0.0));

  // Inscattering: the fog's own ambient colour. There is NO directional sun lobe here any more.
  //
  // The removed term was `InscatterColor * (1 + pow(dot(ToCamera, SunL), 8) * 1.5 * SunColor)`: a
  // hand-rolled forward-scatter halo with a made-up `pow(x, 8)` phase and a made-up `1.5x` gain. It is
  // not Rayleigh, not Mie, not Henyey-Greenstein -- it is a curve chosen because it looked like a halo on
  // one scene, and it double-counted the sun the DIRECTIONAL light already puts into `LinearColor`
  // (the same surface receives the sun twice: once through the BRDF, once through the fog's lobe).
  //
  // A real forward lobe belongs to a real phase function: `IAtmosphereService`'s Froxel volume evaluates
  // Henyey-Greenstein per voxel from the authored Mie anisotropy, and `Atmosphere.ApplyFog` composites
  // it. This analytic fallback therefore keeps exactly the physics an exponential height fog has -- an
  // isotropic in-scatter of the authored colour -- and defers the directionality to the mechanism that
  // owns a phase function.
  const vec3  InscatterColor = uEnv.uFogColorDensity.rgb;
  return LinearColor * Transmittance + InscatterColor * (1.0 - Transmittance);
}
#endif

#ifdef GD_CLUSTERED_LIGHTS
// -- The shared LOCAL light table (`IGPUDrivenService::GetClusteredLightBuffer`) 
//
// 64 B `std430` record, byte-identical to `FClusteredLightGpu`:
//   row 0 xyz = world position, w = 1/radius (0 = no radial falloff)
//   row 1 rgb = HDR radiance (intensity folded in), w = falloff exponent (0 = physical inverse-square)
//   row 2 xyz = the direction the light TRAVELS, w = cos(outer cone) (spot only)
//   row 3 x = EClusteredLightType, y = EClusteredLightFlags, z = spot ramp, w = SourceRadius (bit-cast, m)
//
// It is Set 0 storage slot 3 (`binding = 15`), which keeps every historical assignment of the forward draw
// (instance table 12 / mesh ranges 13 / material table 14) untouched.
//
// THE FROXEL GRID IS BOUND AT `binding = 16` WHEN `GD_FROXEL_LIGHT_GRID` IS SET
//   Wave 0 (W0.1) grew the Set 0 storage-buffer group from four slots to eight (12..19), so the forward draw
//   no longer has to choose between the light TABLE and the light GRID: the grid
//   (`IGPUDrivenService::GetClusteredLightGridBuffer`, headers + compact per-froxel index lists) rides
//   `KStorageBufferExtensionBindingBase + 0 == 16` and the shading path becomes
//   `O(lights in this froxel)` instead of `O(96)`. The variant is a COMPILED one (`#define`), so a device /
//   frame without a ready grid keeps the exact previous four-slot pipeline and the bounded table loop.
struct GDClusteredLight
{
  vec4  WorldPositionInvRadius;
  vec4  ColorFalloff;
  vec4  DirectionCosOuter;
  uvec4 Meta;
};
layout(set = 0, binding = 15) readonly buffer GDClusteredLights { GDClusteredLight uLights[]; };

// A hard bound on the per-pixel loop. The loop is a `for` with a constant trip count and an early `break`, so
// a driver unrolls it and a scene with fewer live lights costs exactly the iterations it has.
//
// `96` (up from `64`) is the indoor-industrial number: a factory hall / a machine room publishes its ceiling
// lamps, its work lamps and its spotlights as ONE table, and a pixel in the middle of the hall is genuinely
// inside the reach of a few dozen of them. At `64` the 65th-nearest lamp simply did not exist, so the far end
// of a hall was lit by the ambient only. The table itself is far bigger (`KMaxClusteredLightCapacity`
// == 1024), and the per-pixel loop still breaks on the live count, so the cost only materialises in a scene
// that really has 96 active lights near the surface.
//
// With `GD_FROXEL_LIGHT_GRID` this bound is NO LONGER the scene's light ceiling: the froxel list is bounded by
// `KGDGridStride` (32) per cell and the grid itself holds every live light (`KMaxClusteredLightCapacity`), so
// light 97..1024 is shaded by the froxels it really reaches instead of being silently dropped.
const int KGDMaxLocalLights = 96;
const uint KGDMaxLocalLightsU = 96u;

// THE EMITTER RADIUS IS THE AUTHOR'S, AND IT ARRIVES IN THE RECORD -- BUT IT IS NOT IN THE FALLOFF.
//
// UE 5.6's `PointLight` / `SpotLight` carry a `SourceRadius` (`ULightComponent::SourceRadius`,
// `Engine/Source/Runtime/Engine/Classes/Components/PointLightComponent.h:38-44`): their emitter is a small
// SPHERE, drawn as a soft area light. What that radius does in the shading integral is ONE thing -- the
// terminator wrap `SphereHorizonCosWrap` (`Engine/Shaders/Private/CapsuleLight.ush:95-128`, called from
// `CapsuleLightIntegrate.ush:65-70`) -- and NOT the distance falloff. The falloff is
// `IntegrateLight` (`CapsuleLightIntegrate.ush:14-35`): `rcp(d^2 + Capsule.DistBiasSqr)` for a point
// light, i.e. **`1 / (d^2 + 1)`**, because `Capsule.DistBiasSqr = 1`
// (`DeferredLightingCommon.ush:320`). `:512`'s own comment says why that `+1` exists: "Sphere falloff
// (technically just 1/d2 but this avoids inf)". It is a dimensional sentinel, NOT a fixture size.
//
// This file previously wrote `1 / (d^2 + SourceRadius^2)`. That makes the delivered energy of a lamp a
// function of the authored fixture radius, which UE's model never does, and it contradicts the VSM side's
// capsule semantics (`Capsule.Radius` sizes the cone, `Capsule.Length` picks the tube arm). The radius now
// reaches the shader exactly where UE puts it: `SinAlphaSqr = saturate(Radius^2 * Falloff)`.
//
// `Meta.w` is that radius (`FRenderSceneLight::SourceRadius`, i.e. the manifest's `sourceRadiusMeters`), and
// the CPU twin (`MegaLights.h`), the decal arm below and the SurfaceCache gather (`ISurfaceCache.h`) read the
// SAME word, so the oracle and the kernels cannot disagree about a lamp.


// The froxel grid declarations + helpers live in `KFragmentShaderBodyPart2FroxelGrid`, spliced in right
// after this literal by `BuildFragmentShaderSource`: one more MSVC C2026 split point, not a semantic
// boundary -- Part 2 still opens the `#ifdef GD_CLUSTERED_LIGHTS` region that Part 4 closes.

// The UE `StylizeLightingCommon.ush` FIVE-TIER banded falloff, as a pure scalar.
//
// The stylised shading model deliberately does NOT use a smooth `1 / d^2`: a torch or a lantern in a
// stylised game reads as 5 discrete pools of light whose inner core is a hard, saturated disc, which is
// what makes the dark side of a toon building legible instead of a soft gradient nobody can see. The
// input is a NORMALISED reach (`1` at the light centre, `0` at its radius), the ladder is UE's five
// thresholds, and the `(sum / 5)^2` shape keeps the tiers non-linear (the outer ring is dim, the inner
// one is bright) exactly like the reference implementation.
float GDToonFalloff(float Reach01)
{
  const float R = clamp(Reach01, 0.0, 1.0);
  const float Tiers = step(0.1, R) + step(0.2, R) + step(0.4, R) + step(0.6, R) + step(0.9, R);
  const float Normalised = Tiers / 5.0;
  return Normalised * Normalised;
}

// ── THE CAPSULE LIGHT MODEL is spliced in from `KCapsuleLightCommonGlsl` (one definition, three arms) ──
// `GDCapsuleTerms` / `GDSphereHorizonCosWrap` / `GDLineIrradianceFalloff` / `KGDCapsuleDistBiasSqr`.

// The radiance a local light contributes at `WorldPos`, or `vec3(0)` when it does not reach the point.
//
// `bBanded` selects the stylised five-tier falloff (`GDToonFalloff`) instead of the physical capsule
// integral. Everything else -- the radius reject, the spot cone -- is IDENTICAL on both paths, so a light
// that does not reach a surface cannot become "reached" just because the surface switched shading model.
//
// `OutNoL` is the cosine the caller must feed the BRDF: the capsule integral's `saturate(NoL)` (`:72`),
// INCLUDING the sphere terminator when `SourceRadius > 0` (`:65-70`). UE passes it separately from the light
// direction (`:122`); recomputing `dot(N, L)` at the call site would discard the terminator.
vec3 GDLocalLightRadiance(GDClusteredLight Light, vec3 WorldPos, vec3 N, bool bBanded, out float OutNoL)
{
  OutNoL = 0.0;
  const uint LightType = Light.Meta.x;
  // 0 = directional (the view's own sun term owns it), 1 = point, 2 = spot. Anything else is an unknown
  // record the kernel skipped too, so the shader skips it instead of inventing a type.
  if (LightType > 2u)
  {
    return vec3(0.0);
  }
  const vec3  ToLight  = Light.WorldPositionInvRadius.xyz - WorldPos;
  const float InvRadius = Light.WorldPositionInvRadius.w;
  // THE FAST REJECT, BEFORE THE SQUARE ROOT. `dot(ToLight, ToLight) * invR^2 >= 1` is exactly
  // `distance >= radius`, costs one DP3 and one multiply, and no `sqrt` at all. It is the test that
  // actually fires for a dense indoor rig: with up to `KGDMaxLocalLights` (96) lamps live per frame and a
  // hall whose lamps are metres apart, a pixel is inside the reach of a small fraction of them, and every
  // other iteration now dies here instead of after a `length()`.
  if (InvRadius > 0.0 && dot(ToLight, ToLight) * InvRadius * InvRadius >= 1.0)
  {
    return vec3(0.0);
  }
  const float Distance = length(ToLight);
  // The same test again on the length itself: the squared form above can round a point that is a fraction
  // of a millimetre inside the shell OUT, and the shading must agree with the culling kernel about the
  // boundary. Keeping both means the fast path is an optimisation, never a semantic change.
  if (InvRadius > 0.0 && Distance * InvRadius >= 1.0)
  {
    return vec3(0.0);
  }
  const vec3 L = (Distance > 1.0e-5) ? (ToLight / Distance) : vec3(0.0, 1.0, 0.0);
  // Spot cone: the record carries the direction the light travels, so the emitted direction is `-L`.
  float Cone = 1.0;
  if (LightType == 2u)
  {
    const vec3  Axis = normalize(Light.DirectionCosOuter.xyz);
    const float CosAngle = dot(-L, Axis);
    const float CosOuter = Light.DirectionCosOuter.w;
    // `Meta.z` is the bit-cast `1 / (cosInner - cosOuter)` ramp the culling kernel also uses.
    const float InvRamp = uintBitsToFloat(Light.Meta.z);
    Cone = clamp((CosAngle - CosOuter) * InvRamp, 0.0, 1.0);
    Cone *= Cone;
    if (Cone <= 0.0)
    {
      return vec3(0.0);
    }
  }
  float Attenuation = 1.0;
  if (bBanded)
  {
    // Normalised reach: `1` at the centre, `0` at the radius. A radius-less (infinite) light has no
    // reach to band, so a documented 30 m reference radius keeps the ladder meaningful.
    const float Reach = (InvRadius > 0.0) ? (1.0 - Distance * InvRadius) : (1.0 - Distance / 30.0);
    // The banded ladder replaces the SMOOTH WINDOW, never the inverse-square: a stylised torch still has
    // to get dimmer with distance, or a lantern 20 m away would paint the wall it faces pure white (the
    // record's radiance already carries the whole authored intensity). The `max(d^2, 1)` floor keeps the
    // near field punchy instead of diverging at the light's own surface.
    Attenuation = GDToonFalloff(Reach) / max(Distance * Distance, 1.0);
    // A stylised light is a scalar POOL, not a physical emitter: its cosine stays the geometric one (the
    // terminator wrap exists to model a sphere's silhouette, which a five-tier ladder has no room for).
    OutNoL = max(dot(N, L), 0.0);
  }
  else
  {
    // The UNIQUE distance falloff of a non-rect local light: `IntegrateLight` (`CapsuleLightIntegrate.ush
    // :14-35`). For a point light that is `rcp(d^2 + Capsule.DistBiasSqr)` = `1 / (d^2 + 1)` (`:28`,
    // `DeferredLightingCommon.ush:320`) -- NOT `1 / (d^2 + SourceRadius^2)`: the radius never enters the
    // denominator, it only widens the terminator (`:65-70`), so the energy of a lamp does not drift when the
    // level changes its authored fixture size.
    GDCapsuleTerms(N, ToLight, KGDCapsuleLength, Light.DirectionCosOuter.xyz, uintBitsToFloat(Light.Meta.w),
      Attenuation, OutNoL);
  }
  // `NoL = saturate(NoL)` (`CapsuleLightIntegrate.ush:72`): a receiver at or below the horizon takes nothing.
  // This is also the pre-port behaviour for an un-sized light, where the old back-face reject was the same
  // test written against `dot(N, L)`.
  if (!(OutNoL > 0.0))
  {
    return vec3(0.0);
  }
  if (!bBanded)
  {
    // The `(1 - (d/r)^4)^2` window to zero the record's radius implies, so a light never cuts to black at
    // its own boundary (`DeferredLightingCommon.ush:270`).
    if (InvRadius > 0.0)
    {
      const float Ratio = clamp(1.0 - pow(Distance * InvRadius, 4.0), 0.0, 1.0);
      Attenuation *= Ratio * Ratio;
    }
  }
  return Light.ColorFalloff.rgb * (Attenuation * Cone);
}
#endif
