

// -- The Cook-Torrance GGX micro-facet BRDF (the industrial PBR reference) 
//
// Every term below is the textbook form, not an approximation:
//   * `GDDistributionGGX` is Trowbridge-Reitz: the roughness^2 denominator is what makes a glossy surface
//     narrow its highlight instead of blooming into a plastic smear;
//   * `GDGeometrySchlickGGX` is the Smith height-correlated shadowing term in its Schlick fit, with the
//     `k = (r + 1)^2 / 8` DIRECT-LIGHT remap (the `k = r^2 / 2` form is the IBL one);
//   * `GDFresnelSchlick` is the Schlick approximation of the Fresnel reflectance;
//   * energy conservation is enforced by `kD = (1 - F) * (1 - Metalness)`, which is why a metal has no
//     diffuse lobe at all and a dielectric keeps one.
const float KGDPi = 3.14159265359;

float GDDistributionGGX(vec3 N, vec3 H, float Roughness)
{
  const float A  = max(Roughness * Roughness, 1.0e-4);
  const float A2 = A * A;
  const float NdotH = max(dot(N, H), 0.0);
  const float D = NdotH * NdotH * (A2 - 1.0) + 1.0;
  return A2 / max(KGDPi * D * D, 1.0e-7);
}

float GDGeometrySchlickGGX(float NdotV, float Roughness)
{
  const float R = Roughness + 1.0;
  const float K = (R * R) / 8.0;
  return NdotV / max(NdotV * (1.0 - K) + K, 1.0e-6);
}

float GDGeometrySmith(vec3 N, vec3 V, vec3 L, float Roughness)
{
  return GDGeometrySchlickGGX(max(dot(N, V), 0.0), Roughness)
       * GDGeometrySchlickGGX(max(dot(N, L), 0.0), Roughness);
}

vec3 GDFresnelSchlick(float CosTheta, vec3 F0)
{
  return F0 + (vec3(1.0) - F0) * pow(clamp(1.0 - CosTheta, 0.0, 1.0), 5.0);
}

// The IBL variant: a rough surface cannot mirror at grazing angles either, so the Schlick term is faded by
// roughness (the Sbastien Lagarde fit). Without it a rough metal rim glows like a mirror.
vec3 GDFresnelSchlickRoughness(float CosTheta, vec3 F0, float Roughness)
{
  const vec3 Peak = max(vec3(1.0 - Roughness) - F0, vec3(0.0));
  return F0 + Peak * pow(clamp(1.0 - CosTheta, 0.0, 1.0), 5.0);
}

