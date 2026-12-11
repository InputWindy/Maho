
// `Capsule.DistBiasSqr` (`DeferredLightingCommon.ush:320`) -- the `1` of `1 / (d^2 + 1)`.
const float KGDCapsuleDistBiasSqr = 1.0;

// `Capsule.Length` -- UE's `FLightShaderParameters::SourceLength` (`DeferredLightingCommon.ush:317`). Maho's
// 64 B light record has no such word and its manifest authors no tube, so every lamp is a POINT or a SPOT and
// UE itself sets `Length = 0` for both (`SourceLength` exists only as an optional tube on
// `PointLightComponent.h:44/58`). Named rather than inlined at the call sites so the day a record carries a
// length this is the one place that changes, and so the reason is greppable.
const float KGDCapsuleLength = 0.0;

// `SphereHorizonCosWrap` (`CapsuleLight.ush:95-128`), the `#if 1` Hermite-spline branch.
//
// `SinAlphaSqr` is the squared sine of half the sphere's subtended angle; below `SinAlpha` the shaded point is
// inside the emitter's own terminator and UE ramps `0` at `-SinAlpha` to `SinAlpha` at `+SinAlpha` with unit
// slope (`:102`, `:120`). `SinAlphaSqr` MUST be `> 0` -- the caller gates on `SourceRadius > 0`
// (`CapsuleLightIntegrate.ush:65`), so `4 * SinAlpha` is never zero.
float GDSphereHorizonCosWrap(float NoL, float SinAlphaSqr)
{
  const float SinAlpha = sqrt(SinAlphaSqr);
  if (NoL < SinAlpha)
  {
    NoL = max(NoL, -SinAlpha);
    NoL = (SinAlpha + NoL) * (SinAlpha + NoL) / (4.0 * SinAlpha);
  }
  return NoL;
}

// `LineIrradiance`'s `BaseIrradiance` (`CapsuleLight.ush:78-92`), the TUBE arm: `:84-87` line for line, i.e.
// `1 / (|L0||L1|(1 + cos)/2 + DistanceBiasSqr)` after multiplying numerator and denominator by `|L0||L1|`.
// With `L0 == L1 == ToLight` (`Length == 0`) it collapses to `1 / (d^2 + DistBiasSqr)`, the point branch of
// `IntegrateLight` (`CapsuleLightIntegrate.ush:28`) -- the self-check this port is graded against.
float GDLineIrradianceFalloff(vec3 Line0, vec3 Line1, float DistanceBiasSqr)
{
  // `1.0 / sqrt(x)` rather than `inversesqrt(x)`: this is the CPU oracle's own expression
  // (`ClusteredLightLineIrradianceFalloff`), and the two halves are diffed to 1e-6.
  const float InvLength0  = 1.0 / sqrt(dot(Line0, Line0));
  const float InvLength1  = 1.0 / sqrt(dot(Line1, Line1));
  const float InvLength01 = InvLength0 * InvLength1;
  const float CosSubtended = dot(Line0, Line1) * InvLength01;
  return InvLength01 / (CosSubtended * 0.5 + 0.5 + DistanceBiasSqr * InvLength01);
}

// `CreateCapsuleIntegrateContext`'s falloff + cosine half (`CapsuleLightIntegrate.ush:51-73`).
//
// `CapsuleLength` is UE's `Capsule.Length`. Every Maho lamp is `Length == 0` (see above), which is UE's own
// definition of a POINT light; the `> 0` arm is the SAME function's other branch (`LineIrradiance`), kept
// verbatim so a record that starts carrying a length enters it with no change to any caller.
void GDCapsuleTerms(vec3 N, vec3 ToLight, float CapsuleLength, vec3 CapsuleTangent, float SourceRadius,
                    out float OutFalloff, out float OutNoL)
{
  if (CapsuleLength > 0.0)
  {
    // `Capsule.LightPos[0/1] = ToLight -/+ 0.5 * Length * Tangent` (`DeferredLightingCommon.ush:321-322`).
    const vec3  HalfAxis = (0.5 * CapsuleLength) * CapsuleTangent;
    const vec3  Line0    = ToLight - HalfAxis;
    const vec3  Line1    = ToLight + HalfAxis;
    const float InvLength0 = 1.0 / sqrt(dot(Line0, Line0));
    const float InvLength1 = 1.0 / sqrt(dot(Line1, Line1));
    OutFalloff = GDLineIrradianceFalloff(Line0, Line1, KGDCapsuleDistBiasSqr);
    // `NoL = 0.5 * (dot(N, L0) / |L0| + dot(N, L1) / |L1|)` (`CapsuleLight.ush:88`).
    OutNoL = 0.5 * (dot(N, Line0) * InvLength0 + dot(N, Line1) * InvLength1);
  }
  else
  {
    // `Falloff = rcp(DistSqr + DistBiasSqr)` and `NoL = dot(N, LightPos[0] * rsqrt(DistSqr))`
    // (`CapsuleLightIntegrate.ush:58-62`).
    const float DistSqr = dot(ToLight, ToLight);
    OutFalloff = 1.0 / (DistSqr + KGDCapsuleDistBiasSqr);
    OutNoL     = dot(N, ToLight * (1.0 / sqrt(DistSqr)));
  }
  if (SourceRadius > 0.0)
  {
    // `SinAlphaSqr = saturate(Pow2(Capsule.Radius) * Falloff)` (`:68`), then the wrap (`:69`).
    const float SinAlphaSqr = clamp(SourceRadius * SourceRadius * OutFalloff, 0.0, 1.0);
    OutNoL = GDSphereHorizonCosWrap(OutNoL, SinAlphaSqr);
  }
  // `NoL = saturate(NoL)` (`:72`).
  OutNoL = clamp(OutNoL, 0.0, 1.0);
}
