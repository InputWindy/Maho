
// ── Maho Atmosphere: local light injection (point / spot) ────────────────────────────────────────

// The distance window `(1 - (d/R)^4)^2 / max(d^2, 1e-4)`:
//   - `1/d^2` is the physical inverse-square falloff (a light twice as far is a quarter as bright);
//   - `(1 - (d/R)^4)^2` is the influence-radius window, which reaches EXACTLY zero in value AND slope at
//     `d == R`, so a light that leaves its own radius cannot pop, and 64 lights stay finite-range.
float AtmosphereLocalLightWindow(vec3 Delta, float Radius)
{
  float Squared = dot(Delta, Delta);
  float SafeRadius = max(Radius, 1.0e-4);
  float Normalized = Squared / (SafeRadius * SafeRadius);
  float Window = max(1.0 - Normalized * Normalized, 0.0);
  return (Window * Window) / max(Squared, 1.0e-4);
}

// The cone mask: 1 inside the inner half angle, 0 outside the outer one, linear in between.
// A point light (bSpot < 0.5) is omnidirectional and always answers 1.
float AtmosphereLocalLightCone(vec3 Delta, vec3 Direction, float CosInner, float CosOuter, float bSpot)
{
  if (bSpot < 0.5)
  {
    return 1.0;
  }
  float Length2 = dot(Delta, Delta);
  if (!(Length2 > 1.0e-8))
  {
    return 1.0;
  }
  vec3 Unit = Delta * inversesqrt(Length2);
  float CosTheta = dot(Unit, normalize(Direction));
  return clamp((CosTheta - CosOuter) / max(CosInner - CosOuter, 1.0e-4), 0.0, 1.0);
}

// ONE light's in-scattered radiance at `WorldPosition`, seen along `ViewRay` (camera -> voxel, a
// direction). The four `vec4` rows are exactly `FAtmosphereLocalLightGpu`'s std430 layout, so the froxel
// kernel passes `Lights[Index]`'s fields straight through.
vec3 AtmosphereLocalLightInscatter(vec4 PositionRadius, vec4 ColorIntensity, vec4 DirectionCosOuter,
  vec4 ConeParams, vec3 WorldPosition, vec3 ViewRay, float AnisotropyG)
{
  vec3 Delta = WorldPosition - PositionRadius.xyz;
  float Squared = dot(Delta, Delta);
  float Radius = max(PositionRadius.w, 1.0e-4);
  if (!(Squared < Radius * Radius))
  {
    return vec3(0.0); // outside the influence radius: EXACTLY zero, never a clamped border
  }
  float Window = AtmosphereLocalLightWindow(Delta, Radius);
  float Cone = AtmosphereLocalLightCone(Delta, DirectionCosOuter.xyz, ConeParams.x,
    DirectionCosOuter.w, ConeParams.y);
  if (!(Cone > 0.0) || !(Window > 0.0))
  {
    return vec3(0.0);
  }
  // Towards the light from the sample, normalised: the phase's reference direction.
  vec3 ToLight = -Delta * inversesqrt(max(Squared, 1.0e-8));
  float CosTheta = dot(normalize(ViewRay), ToLight);
  float Phase = AtmosphereHenyeyGreenstein(CosTheta, AnisotropyG);
  return ColorIntensity.rgb * (ColorIntensity.w * ConeParams.z * (Window * Cone * Phase));
}
