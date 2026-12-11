
layout(location = 0) in vec3  vWorldPosition;
layout(location = 1) in vec3  vNormal;
layout(location = 2) in vec3  vRootColor;
layout(location = 3) in float vHeight;

layout(location = 0) out vec4 oColor;

// The ambient inputs. A PUSH constant (not a frame-block field) because `FFoliageGpuFrame` is a frozen
// 1408-byte ABI; see `FFoliageBladePush` in `<Foliage/IFoliage.h>`. The 32 B range (`FoliageBladePush`,
// two `vec4` rows) is GENERATED from `Private/Shaders/Blocks/FoliageBladePush.block`
// (`maho_generate_ubo_layout`) and spliced at this marker by `Maho::BuildFragmentGlsl`.
//@MAHO_UBO_BLOCK@

void main()
{
  vec3 N = normalize(vNormal);
  if (!gl_FrontFacing)
  {
    N = -N;
  }
  vec3 Sun  = normalize(uFoliage.uSunDirection.xyz);
  vec3 View = normalize(uFoliage.uCameraPosition.xyz - vWorldPosition);

  float Tip   = pow(clamp(vHeight, 0.0, 1.0), max(uFoliage.uBladeParams.z, 0.25));
  vec3  Color = mix(vRootColor, uFoliage.uTintTip.rgb, Tip);

  // THE IRRADIANCE FORM, with no artistic gain anywhere:
  //   sun    : `Albedo * (E * NdotL)`, `E` == `uSunDirection.w` -- the caller's directional irradiance;
  //   sky    : `Albedo * SkyIrradiance * (1 + N.y) / 2`. The `(1 + N.y) / 2` is not a tuned number: it is
  //            the cosine-weighted form factor of a plane with normal `N` against a UNIFORM sky dome (a
  //            vertical blade sees half the dome, an up-facing one all of it), i.e. the ambient occlusion
  //            of a blade that has no AO texture and could not have one;
  //   bounce : `Albedo * (GroundAlbedo * SkyIrradiance) * (1 - N.y) / 2`, the same dome formula for the
  //            LOWER hemisphere -- the physical reason real grass is never black on its shaded side.
  // The retired `0.45 + 0.55 * NdotL + 0.20 * max(-N.y, 0)` and `0.30 + sun * 0.35` stood in for exactly
  // these three terms with four plugin-local constants. They are gone; every factor below is either a
  // caller-authored irradiance / albedo or a closed-form geometric factor.
  float NdotL         = max(dot(N, Sun), 0.0);
  float SunIrradiance = max(uFoliage.uSunDirection.w, 0.0);
  float SkyForm       = 0.5 * (1.0 + clamp(N.y, -1.0, 1.0));
  float GroundForm    = 0.5 * (1.0 - clamp(N.y, -1.0, 1.0));

  vec3 Lit = Color * (SunIrradiance * NdotL)
    + Color * (uBlade.uSkyIrradiance.rgb * SkyForm
        + max(uBlade.uGroundParams.x, 0.0) * uBlade.uSkyIrradiance.rgb * GroundForm);

  // The back-lit transmission: strongest when the sun is BEHIND the blade relative to the eye.
  float Back = pow(clamp(dot(-View, Sun), 0.0, 1.0), max(uFoliage.uGroundBlend.z, 1.0));
  Lit += uFoliage.uTranslucency.rgb * (Back * max(uFoliage.uTintRoot.w, 0.0) * (0.35 + 0.65 * Tip));

  oColor = vec4(clamp(Lit, 0.0, 1.0), 1.0);
}
