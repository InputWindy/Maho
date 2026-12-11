

// ── W3-R3: the REFLECTION-PROBE specular IBL ────────────────────────────────────────────────────────
//
// THE HOLE THIS CLOSES. In PBR a `Metalness == 1` surface has `KDIndirect = (1 - F) * (1 - Metalness) == 0`:
// no diffuse ambient at all, so 100 % of its reflected energy comes from `SpecularIbl`. An interior the sun
// never reaches (`Shadow == 0`) used to answer `SkyRadiance == 0` AND `GroundRadiance == 0`, so
// `MirrorEnv == 0` and every chrome part, every stainless truck cab, every pipe and every steel ladder
// rendered as a BLACK SILHOUETTE. The analytic three-band gradient has no way to know a lamp is hanging 4 m
// above the point -- the probe does, because the producer BAKED it from this level's own lights.
//
// WHAT THE PROBE CONTAINS, and why the caller ADDS it instead of replacing the gradient: the producer bakes
// the radiance the level's discrete POINT / SPOT lights put at the probe (split into upper / horizon / lower
// by each light's elevation). It deliberately does NOT bake the sun, the sky or the ground bounce -- those
// are exactly what the analytic gradient already evaluates per pixel, and baking them a second time would
// either double-count outdoor light or, if the roof were assumed to block them, darken an outdoor probe to
// black. Adding the two estimates is therefore the correct composition: outdoors the probe bakes ~0 and the
// result IS the gradient; indoors the gradient is ~0 and the result IS the lamps.
//
// The blend is the UE `ReflectionCapture` rule in its cheap form: the covering probes are averaged by a
// smooth radial weight (`(1 - d / r)^2`, so a probe fades out instead of switching), each contributes its
// bands blended by the reflection vector's `R.y` with the SAME seam shape the analytic gradient uses, and the
// result comes back with a COVERAGE in `[0, 1]`. An unbounded probe (`1/radius == 0`) covers at weight 1.
vec3 GDReflectionProbeRadiance(vec3 WorldPos, vec3 R, float Roughness, out float OutCoverage)
{
  OutCoverage = 0.0;
  const uint Count = uint(max(uEnv.uProbeMisc.x, 0.0));
  if (Count == 0u)
  {
    return vec3(0.0);
  }
  const float Seam = max(0.02, 0.10 + Roughness * 0.55);
  const float SkyBlend    = smoothstep(-Seam, Seam, R.y);
  const float HorizonBand = 1.0 - smoothstep(0.0, Seam * 2.0, abs(R.y));
  vec3  Accum    = vec3(0.0);
  float WeightSum = 0.0;
  float PeakWeight = 0.0;
  for (uint Index = 0u; Index < 48u; ++Index)
  {
    if (Index >= Count)
    {
      break;
    }
    const int Base = int(Index) * 4;
    const vec4 PositionRadius = uEnv.uProbes[Base + 0];
    const float InvRadius = PositionRadius.w;
    // THE WEIGHT IS THE UE SPHERE-CAPTURE FALLOFF: `(1 - d / r)^2`, clamped at `0` outside the influence
    // radius. The smooth radial shape is what makes the blend between two captures invisible, and the WINDOW
    // is what keeps a probe LOCAL: a capture describes the light of its own room, and a level's 40 probes must
    // not average into one global grey ambient. Both alternatives were rendered and measured against the
    // reference frame (`meanLuma 65.4 / sat 0.384`):
    //   * `1 / (1 + (d/r)^2)` -- never fades enough, every pixel accumulates all 40 captures and the frame
    //     washes out to `meanLuma 89.0 / sat 0.237`;
    //   * `1 / (1 + (d/r)^4)` -- the same washout (`90.1 / 0.242`), because coverage stops being a WINDOW at
    //     all: one probe 3 r away still contributes, so forty of them still add up.
    // With the window the same scene measures `59.6 / 0.316`, and a point outside every capture falls back to
    // the analytic three-band gradient exactly as it did before this channel existed.
    float Weight = 1.0;
    if (InvRadius > 0.0)
    {
      const float Radial = clamp(1.0 - length(WorldPos - PositionRadius.xyz) * InvRadius, 0.0, 1.0);
      Weight = Radial * Radial;
    }
    if (!(Weight > 0.0))
    {
      continue;
    }
    const vec4 Up      = uEnv.uProbes[Base + 1];
    const vec4 Horizon = uEnv.uProbes[Base + 2];
    const vec4 Down    = uEnv.uProbes[Base + 3];
    const float Brightness = max(Up.w, 0.0);
    if (!(Brightness > 0.0))
    {
      continue;
    }
    const vec3 Mirror  = mix(Down.rgb, Up.rgb, SkyBlend);
    const vec3 Bands   = mix(Mirror, Horizon.rgb, HorizonBand * 0.45);
    const float W      = Weight * Brightness;
    Accum     += Bands * W;
    WeightSum += W;
    PeakWeight = max(PeakWeight, Weight);
  }
  if (!(WeightSum > 0.0))
  {
    return vec3(0.0);
  }
  // The coverage is the BEST single probe's radial weight, not the sum: a point inside one probe is fully
  // covered (1), a point in the fringe of one is partially covered, and a point inside two is still 1 --
  // which is exactly what "how much can I trust this measurement vs the analytic gradient" means.
  OutCoverage = clamp(PeakWeight, 0.0, 1.0);
  return Accum / WeightSum;
}
