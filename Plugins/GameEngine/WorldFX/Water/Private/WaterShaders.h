/// @file
/// @brief The water GLSL stages: the camera-centred Gerstner mesh vertex stage and the four fragment
///        variants of the optics (core / +shoreline SDF / +sky cube / both).
///
/// Every stage is assembled from the PUBLIC snippet `KWaterGlsl`, so the CPU reference in
/// `Public/Water/IWater.h` and the GPU implementation are the same expression tree by construction. The
/// vertex stage generates its grid from `gl_VertexIndex` -- there is NO vertex buffer and NO index buffer
/// in this plugin, which is why `Initialize` costs zero uploads and a water pass costs zero bandwidth.
///
/// The four fragment variants exist because the two OPTIONAL inputs (an external shoreline distance field
/// and an external sky `TextureCube`) must be absent without a binding hole: a `sampler2D` left unbound in
/// a declared slot is a validation error, while a variant that simply does not declare it is a legal
/// pipeline. `Variant = (bSdf ? 1 : 0) | (bCube ? 2 : 0)` names them, and the module records the matching
/// `BindSampledTexture` sequence.
#pragma once

#include <Water/IWater.h>

#include <string>
#include <string_view>

namespace Maho::WaterShaders
{

/// @brief The mesh vertex stage: ONE Gerstner grid, decoded from `gl_VertexIndex`.
///
/// Six vertices per quad (no index buffer): `gl_VertexIndex / 6` selects the cell and `% 6` the corner.
/// The displacement comes from the SAME `WaterGerstnerSum` the CPU reference mirrors, so a wave crest the
/// shader draws is the crest `EvaluateGerstnerCpu` reports to a buoyancy probe.
///
/// The patch is placed from the push constant ALONE (`uMeshParams.zw == MeshCenterXZ`), never from the
/// eye: an anchored body (a lake) therefore keeps every vertex, wave crest and shoreline on a fixed world
/// position while the camera flies, and the open-ocean mode only moves by whole cells (the module does the
/// `floor`), so a vertex never swims between two frames.
///
/// The Gerstner displacement is evaluated at the UNDISPLACED world XZ -- the standard Gerstner
/// parameterisation, where the horizontal displacement is a function of the flat coordinate. That is what
/// makes the height field single-valued (and therefore what makes `sum(Steepness) < 1` the exact condition
/// for a fold-free surface).
[[nodiscard]] inline std::string BuildVertexGlsl()
{
	return BuildWaterGlsl(R"GLSL(
layout(push_constant) uniform WaterPassPush
{
  vec4 uMeshParams;   // x = quads per edge, y = world size (metres), zw = the patch's world centre
} uPush;

layout(location = 0) out vec3  vWorldPosition;
layout(location = 1) out vec3  vWorldNormal;
layout(location = 2) out vec2  vBaseXZ;
layout(location = 3) out float vJacobian;

void main()
{
  // The six corners of a quad, as two counter-clockwise triangles.
  const vec2 Corners[6] = vec2[6](vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(1.0, 1.0),
                                 vec2(0.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0));
  uint Grid   = uint(max(uPush.uMeshParams.x, 1.0));
  uint Index  = uint(gl_VertexIndex);
  uint Quad   = Index / 6u;
  uint Corner = Index % 6u;
  vec2 Cell   = vec2(float(Quad % Grid), float(Quad / Grid));
  vec2 Local  = (Cell + Corners[Corner]) / float(Grid);

  // The patch centre arrives in the push constant: an anchored lake is pinned to its own world XZ (the
  // module writes `MeshCenterXZ`), an open ocean gets the eye snapped to a whole cell. Either way this
  // line never reads the raw camera position, so no vertex can drift with the eye.
  vec2 BaseXZ = uPush.uMeshParams.zw + (Local - vec2(0.5)) * max(uPush.uMeshParams.y, 1.0);

  vec3  Displacement;
  vec3  Tangent;
  vec3  Bitangent;
  float Jacobian;
  WaterGerstnerSum(BaseXZ, uWater.uCameraPosition.w, Displacement, Tangent, Bitangent, Jacobian);

  vec3 World = vec3(BaseXZ.x + Displacement.x, uWater.uSurfaceParams.x + Displacement.y,
                    BaseXZ.y + Displacement.z);

  vWorldPosition = World;
  vWorldNormal   = WaterGerstnerNormal(Tangent, Bitangent);
  vBaseXZ        = BaseXZ;
  vJacobian      = Jacobian;
  gl_Position    = uWater.uViewProj * vec4(World, 1.0);
}
)GLSL");
}

/// @brief One fragment variant of the water optics.
///
/// The order of the steps is the physical order, and the demo grades each of them:
///   0. **occlusion**: one Reverse-Z compare against the opaque scene depth DISCARDS every fragment the
///      terrain / shore / rock / tree / building already covers. Without it the water is a sheet of foam
///      and sky reflection painted over dry land, because the water pass tests its own (cleared) depth;
///   1. reconstruct the seabed world position from the stored Reverse-Z depth (inverse projection);
///   2. `WaterDepth = max(WaterY - SceneWorldY, 0)` and the screen-space refraction, whose offset is
///      DEPTH GATED: an offset that lands on a world point ABOVE the surface is a foreground object seen
///      through the water, and falling back to the un-offset uv is what removes that ghost;
///   3. the double-layer Voronoi caustic, applied to the BOTTOM colour (it is light landing on the sand);
///   4. Beer-Lambert absorption plus the deep in-scattering;
///   5. two-source foam (water depth + the optional distance field), broken up by time-varying noise;
///   6. Schlick Fresnel into the sky (cube or the procedural fallback) and the GGX sun glitter lobe.
/// @param bShoreSdf Declare (and `#if`-gate) the external shoreline distance field at binding 6.
/// @param bSkyCube Declare the external sky `TextureCube` at binding 6 or 7 (after the SDF when both live).
[[nodiscard]] inline std::string BuildFragmentGlsl(bool bShoreSdf, bool bSkyCube)
{
	std::string Defines;
	Defines += bShoreSdf ? "#define WATER_SHORE_SDF 1\n" : "#define WATER_SHORE_SDF 0\n";
	Defines += bSkyCube ? "#define WATER_SKY_CUBE 1\n" : "#define WATER_SKY_CUBE 0\n";

	return BuildWaterGlsl(R"GLSL(
layout(set = 0, binding = 4) uniform sampler2D uSceneColor;
layout(set = 0, binding = 5) uniform sampler2D uSceneDepth;
#if WATER_SHORE_SDF
layout(set = 0, binding = 6) uniform sampler2D uShoreSdf;
#endif
#if WATER_SKY_CUBE
  #if WATER_SHORE_SDF
layout(set = 0, binding = 7) uniform samplerCube uSkyCube;
  #else
layout(set = 0, binding = 6) uniform samplerCube uSkyCube;
  #endif
#endif

layout(location = 0) in vec3  vWorldPosition;
layout(location = 1) in vec3  vWorldNormal;
layout(location = 2) in vec2  vBaseXZ;
layout(location = 3) in float vJacobian;

layout(location = 0) out vec4 oColor;

// The reflected radiance: the caller's cube when one is installed, otherwise an analytic gradient so the
// Fresnel path is never a flat grey in a process where no sky producer is running.
vec3 WaterSkyRadiance(vec3 Direction)
{
#if WATER_SKY_CUBE
  return texture(uSkyCube, Direction).rgb;
#else
  float Up = clamp(Direction.y, 0.0, 1.0);
  vec3  Sky = mix(vec3(0.62, 0.72, 0.82), vec3(0.16, 0.34, 0.62), pow(Up, 0.55));
  float Glow = pow(clamp(dot(Direction, normalize(uWater.uSunDirection.xyz)), 0.0, 1.0), 64.0);
  Sky += vec3(1.00, 0.92, 0.78) * Glow * 0.60;
  return Sky;
#endif
}

// ── Screen-space reflection (SSR) ───────────────────────────────────────────────────────────────
//
// A lake only reads as water when it MIRRORS what stands around it: the far ridge, the tower, the tree
// line, the floating island. A sky cube alone can never show any of them, which is exactly why the surface
// used to look like a sheet of blue plastic.
//
// This marches the reflected ray in WORLD space over `uSceneColor` + `uSceneDepth` -- the two textures the
// pass already binds (bindings 4 / 5), so the whole feature costs ZERO new descriptors and works on the
// Mobile 1.1 track too. The hit test is done in METRES (the ray's travelled distance against the distance
// of the reconstructed scene point, both measured from the SAME water origin), never in the non-linear
// Reverse-Z encoding: a raw depth compare there reports a hit on anything within a hundred metres of the
// far plane and produces the classic smear.
//
// Contract: `rgb` = the scene colour at the hit, `a` = confidence (`0` = a miss, and the caller falls back
// to the sky cube). The step count and the growth are fixed constants, so the result is deterministic and a
// pixel readback is reproducible.
vec4 WaterScreenSpaceReflection(vec3 Origin, vec3 Reflected)
{
  const int KSteps = 20;

  vec3  Hit        = vec3(0.0);
  float Confidence = 0.0;
  float T          = 0.35;

  for (int Step = 0; Step < KSteps; ++Step)
  {
    // A growing stride: dense near the surface (a ripple's own reflection matters there) and coarse far
    // away (where one screen pixel already spans metres).
    const float Advance = 0.55 + float(Step) * 1.05 + float(Step) * float(Step) * 0.52;
    T += Advance;

    vec4 Clip = uWater.uViewProj * vec4(Origin + Reflected * T, 1.0);
    if (Clip.w <= 1.0e-4)
    {
      break; // behind the eye
    }
    vec2 Uv = Clip.xy / Clip.w * 0.5 + 0.5;
    if (Uv.x < 0.0 || Uv.x > 1.0 || Uv.y < 0.0 || Uv.y > 1.0)
    {
      break; // the ray left the frame: there is nothing left to sample
    }

    float SceneDepth = texture(uSceneDepth, Uv).r;
    if (SceneDepth <= 0.0)
    {
      continue; // sky at that pixel: the ray is still travelling through open air
    }
    vec3  SceneWorld    = WaterReconstructWorldPosition(Uv, SceneDepth);
    float SceneDistance = length(SceneWorld - Origin);

    // The ray reaches the surface once it has travelled at least `SceneDistance`, and it only counts as a
    // HIT while it is still within one step's thickness of it -- otherwise a distant mountain would catch a
    // reflection that belongs to a nearby rock.
    const float Delta = T - SceneDistance;
    if (Delta >= 0.0 && Delta <= max(1.0, Advance) * 1.5)
    {
      Hit = texture(uSceneColor, Uv).rgb;
      // The confidence fades at the screen border (a border-stretched texel is a smear, not a reflection)
      // and with the step index (a grazing ray at step 19 has resolved only a few pixels).
      const vec2 Edge = smoothstep(vec2(0.0), vec2(0.10), Uv)
        * smoothstep(vec2(0.0), vec2(0.10), vec2(1.0) - Uv);
      Confidence = Edge.x * Edge.y
        * (1.0 - smoothstep(0.45, 1.0, float(Step) / float(KSteps - 1)));
      break;
    }
  }
  return vec4(Hit, clamp(Confidence, 0.0, 1.0));
}

void main()
{
  vec2  Uv              = clamp(gl_FragCoord.xy * uWater.uExtent.zw, vec2(0.0), vec2(1.0));
  float SceneDepthValue = texture(uSceneDepth, Uv).r;

  // --- 0) Reverse-Z occlusion against the opaque scene depth (near == 1.0, far == 0.0) -----------
  // Any opaque geometry (mountain, shore, rock, tree, building) at or in front of this water surface
  // fragment has SceneDepthValue >= gl_FragCoord.z and MUST occlude the water. Without this compare the
  // water pass only tests its own cleared depth, so a lake would paint foam and sky reflection straight
  // over the dry hillside behind it.
  if (SceneDepthValue >= gl_FragCoord.z)
  {
    discard;
  }

  // --- 1) the Reverse-Z inverse projection ------------------------------------------------
  vec3  SceneWorld = WaterReconstructWorldPosition(Uv, SceneDepthValue);
  float WaterLevel = uWater.uSurfaceParams.x;
  float WaterDepth = clamp(WaterLevel - SceneWorld.y, 0.0, max(uWater.uAbsorption.w, 0.01));

  // The REAL optical path through the water column: the distance from the surface fragment to the seabed
  // point behind it, not the vertical height difference. A lake seen at a grazing angle has a 1.5 m depth
  // and a 20 m optical path, and treating that as 1.5 m is exactly why the water used to look like a
  // transparent sheet of plastic no matter how deep it was.
  float ViewWaterDist = length(SceneWorld - vWorldPosition);
  // The 55 % mix is the turbidity model: the vertical column dominates the COLOUR (light penetrates
  // downwards) while the true slant path dominates the EXTINCTION of whatever is behind the surface.
  float EffectiveDepth = mix(WaterDepth, ViewWaterDist, 0.55);

  // --- 2) the surface normal: Gerstner base + the dual-phase flow detail --------------------
  vec3 NormalBase = normalize(vWorldNormal);
  vec3 Detail     = WaterDetailNormal(vBaseXZ);
  vec3 N          = normalize(mix(NormalBase, Detail, clamp(uWater.uScatter.w, 0.0, 1.0) * 0.5));
  vec3 ToEye      = normalize(uWater.uCameraPosition.xyz - vWorldPosition);
  float NdotV     = clamp(dot(N, ToEye), 0.0, 1.0);

  float RefractionScale = uWater.uOptics.z / max(WaterDepth + 0.35, 0.35);
  vec2  RefractedUv     = clamp(Uv + N.xz * RefractionScale, vec2(0.0015), vec2(0.9985));
  float RefractedDepth  = texture(uSceneDepth, RefractedUv).r;
  vec3  RefractedWorld  = WaterReconstructWorldPosition(RefractedUv, RefractedDepth);
  // The depth gate: geometry in FRONT of the surface (or the far plane) must not be refracted, or a
  // foreground silhouette smears its own colour across the water.
  if (RefractedDepth <= 0.0 || RefractedWorld.y > WaterLevel)
  {
    RefractedUv = Uv;
  }
  vec3 Bottom = texture(uSceneColor, RefractedUv).rgb;

  // --- 3) the seabed caustic (light landing on the bottom, BEFORE the absorption) -----------
  // Attenuated BOTH by depth (the water column scatters the focused light) and by the sun's incidence on
  // the surface (a low sun rakes the water and focuses almost nothing). Both factors are the physical
  // reasons a caustic web is a shallow-noon phenomenon.
  vec3  Sun        = normalize(uWater.uSunDirection.xyz);
  float SunIncidence = smoothstep(-0.05, 0.35, dot(NormalBase, Sun));
  float Caustic     = WaterVoronoiCaustics(SceneWorld.xz, uWater.uCaustics.z, uWater.uCaustics.y);
  float CausticMask = exp(-WaterDepth * max(uWater.uCaustics.w, 0.0)) * smoothstep(0.0, 0.35, WaterDepth)
    * SunIncidence;
  Bottom *= 1.0 + Caustic * uWater.uCaustics.x * CausticMask;

  // --- 4) Beer-Lambert absorption + in-scattering, over the OPTICAL PATH --------------------
  // `exp(-Absorption * EffectiveDepth)`: 0..1 m stays clear enough to see the sand and its caustics,
  // 2..5 m turns emerald and the rocks blur into it, and past ~8 m the bottom is gone and only the gem
  // blue-green in-scatter is left. That gradient IS the "you can see the depth" cue.
  vec3 WaterColor = WaterApplyAbsorption(Bottom, uWater.uScatter.rgb, uWater.uAbsorption.rgb, EffectiveDepth);

  // --- 5) two-source shoreline foam --------------------------------------------------------
  // Foam is a VERTICAL phenomenon (waves breaking on a shelving bank), so it keeps using `WaterDepth`:
  // driving it from the optical path would paint white foam over the middle of a deep lake seen at a
  // grazing angle, which is the "white sheet" failure in the other direction.
  float FoamFromDepth = 1.0 - smoothstep(0.0, max(uWater.uOptics.w, 0.01), WaterDepth);
  float FoamFromSdf   = 0.0;
#if WATER_SHORE_SDF
  float SdfExtent = max(uWater.uFoam.w, 1.0);
  vec2  SdfUv     = clamp(SceneWorld.xz / SdfExtent + 0.5, vec2(0.0), vec2(1.0));
  float SdfMetres = texture(uShoreSdf, SdfUv).r * SdfExtent;
  FoamFromSdf     = 1.0 - smoothstep(0.0, max(uWater.uFoam.z, 0.01), SdfMetres);
#endif
  float FoamNoise = WaterFoamNoise(SceneWorld.xz * max(uWater.uFoam.y, 0.01), uWater.uCameraPosition.w);
  float Foam      = clamp(max(FoamFromDepth, FoamFromSdf) * (0.45 + 0.85 * FoamNoise), 0.0, 1.0);
  // Wave crests converge (Jacobian < 1) and that is exactly where real foam collects.
  float Convergence = smoothstep(0.95, 0.55, vJacobian);
  Foam = clamp((Foam + Convergence * 0.35 * FoamNoise) * uWater.uFoam.x, 0.0, 1.0);
  WaterColor = mix(WaterColor, vec3(0.94, 0.97, 1.00), Foam);

  // --- 6) the reflection: REAL screen-space geometry first, the sky cube as the fallback ----
  vec3  Reflected = reflect(-ToEye, N);
  vec3  Sky       = WaterSkyRadiance(Reflected);
  vec4  Ssr       = WaterScreenSpaceReflection(vWorldPosition, Reflected);
  // A seamless hand-over: where the SSR has a confident hit the water mirrors the ridge / tower / trees,
  // and everywhere else (off-screen, behind the eye, or pure sky) it is the cube it always was.
  vec3  Mirror    = mix(Sky, Ssr.rgb, Ssr.a);
  float Fresnel   = WaterSchlickFresnel(NdotV, uWater.uOptics.x);
  vec3  Color     = mix(WaterColor, Mirror, Fresnel);

  // `Sun` was normalised above, for the caustic's incidence term; the lobe reuses it.
  vec3  HalfVector          = normalize(Sun + ToEye);
  float NdotL               = max(dot(N, Sun), 0.0);
  float NdotH               = max(dot(N, HalfVector), 0.0);
  float VdotH               = max(dot(ToEye, HalfVector), 0.0);
  float D                   = WaterGgxDistribution(NdotH, uWater.uOptics.y);
  float G                   = WaterGgxGeometry(NdotV, NdotL, uWater.uOptics.y);
  float F                   = WaterSchlickFresnel(VdotH, uWater.uOptics.x);
  float Specular            = (D * G * F) / max(4.0 * NdotV * NdotL, 1.0e-4);
  Color += vec3(1.00, 0.95, 0.86) * Specular * NdotL * max(uWater.uSunDirection.w, 0.0) * 0.25;

  // REAL HDR: `max(..., 0)` only. The old `clamp(0, 1)` threw away every sun-glitter value above white,
  // which is why the sparkle on the crests never reached the bloom pass. A tone-mapping caller now sees the
  // highlight, while a caller writing straight into an 8-bit target still saturates cleanly.
  oColor = vec4(max(Color, vec3(0.0)), 1.0);
}
)GLSL", Defines);
}

} // namespace Maho::WaterShaders
