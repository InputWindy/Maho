
layout(location = 0) in vec3 vNormal;
layout(location = 1) in vec3 vWorld;
layout(location = 2) in vec4 vTint;
layout(location = 3) in vec2 vUV;
layout(location = 4) flat in uint vMaterial;
#ifdef GD_VERTEX_COLOR
// The vertex-colour stream (location 5) forwarded by the vertex stage. Multiplied into the lit result
// below, so a mesh whose `Color` attribute is blue produces blue pixels -- and NOTHING else in this
// shader can: the material is the white default and the instance tint is white.
layout(location = 5) in vec4 vVertexColor;
#endif
#ifdef GD_VERTEX_TANGENT
// The world-space tangent forwarded from `location = 3` (the stream the factory binds). Consumed here so
// the vertex interface is complete; the shading model is a single Lambert term today, so the frame is
// carried for the normal-mapping pass that will use it.
layout(location = 6) in vec4 vTangent;
#endif
// W2B.4b: the vertex stage's mirror sign (`-1` == `det(mat3(Model)) < 0`, i.e. a mirrored instance).
layout(location = 7) in float vMirrorSign;

struct Material
{
  vec4  BaseColor;
  vec4  Emissive;   // rgb = linear emission, a = intensity
  float Roughness;
  float Metalness;
  uint  AlbedoSlot; // bindless Set 1 slot, or 0xFFFFFFFFu when the material has no albedo map
  uint  Flags;      // bit 0 = normal map, bit 1 = ORM map, bit 2 = emissive map
  uint  NormalSlot; // bindless Set 1 slot of the tangent-space normal map (0xFFFFFFFFu = none)
  uint  OrmSlot;    // bindless Set 1 slot of the ORM map: R = AO, G = roughness, B = metalness
  uint  ShadingModel; // 0 DefaultLit 1 StylizedToon 2 SubsurfaceFoliage 3 WaterOptical 4 TranslucentGlass 5 Unlit 6 CustomLighting (mirrors `Maho::EShadingModelType`)
  uint  BlendMode;    // 0 Opaque 1 Masked (alpha clip at SurfaceExtra.w) 2 Translucent 3 Additive 4 PremultipliedAlpha (mirrors `Maho::EMaterialBlendModeType`)
  vec4  ShadowTintAndDirect; // rgb = the stylised dark-side tint, w = DirectLightScale
  vec4  SurfaceExtra;        // xy = UvTiling, z = ShadowDirectLightScale, w = AlphaCutoff
  uvec4 EmissiveExtra;      // x = bindless Set 1 slot of the emissive map (0xFFFFFFFFu = none); y = engine material shading bin; z = engine material instance index; w = its generation (all 0 == unbound)
  uvec4 AuxExtra;           // x = bindless Set 1 slot of the TOON RAMP LUT (0xFFFFFFFFu = none, i.e. keep the analytic `smoothstep` banding); y = the packed generic vertex-slot bindings (unused by this stage); zw reserved 0
};
layout(set = 0, binding = 14) readonly buffer MaterialTable { Material uMaterials[]; };

// GENERATED: `Shaders/Blocks/DrawPush.block` (96 B) -- the SAME range the vertex stage of this very
// pipeline reads, pushed once per draw from `FGPUDrivenDrawPush`. `BuildFragmentShaderSource` splices
// it here, and the cascade block's own marker follows further down this literal.
//@MAHO_UBO_BLOCK@

#ifdef GD_CSM_SHADOW
// -- The OPTIONAL cascade shadow atlas (a 2x2 tile grid: four 1024x1024 quadrants of one image) 
//
// Declared ONLY in the shadow variant, so the plain forward pipeline keeps its exact descriptor shape (no
// uniform block, no sampler beyond the bindless albedo table): a caller that never publishes an atlas pays
// neither a binding nor a descriptor, which is why every pre-existing test keeps its resource counts.
//
// `GD_CSM_SHADOW` and `GD_VIRTUAL_SHADOW_MAP` are MUTUALLY EXCLUSIVE shadow mechanisms for one light: the
// host publishes the atlas only while the VSM is not arming (`PublishViews`), and the VSM dispatch below
// never consults this atlas. They are not unioned -- see the dispatch note.
layout(set = 0, binding = 4) uniform sampler2D uShadowAtlas;

// -- The cascade block: GENERATED, not hand-written -------------------------------------------------
//
// `FGPUDrivenShadowBlock` (336 B: 4 light matrices, 4 split distances and the scalars) is declared by
// `Shaders/Blocks/Shadow.block`, and `maho_generate_ubo_layout` emits both halves (the C++ offsets and the
// `layout(offset = N)` GLSL below). `BuildFragmentShaderSource` splices the declaration at this position,
// which is the position this declaration has always occupied.
//
// Do NOT declare the members here again: the decal stage splices the SAME generated text, and the whole
// point is that one `.block` file describes the one upload rather than two stages repeating it.
//@MAHO_UBO_BLOCK@

// The SAME 9-tap Poisson disc the atmosphere's `AtmosphereSampleCsmCascade` uses, so a GPU-driven object,
// the terrain and the fog sample one cascade with ONE filter: otherwise the same shadow edge lands on two
// different texels depending on which pass drew the surface, and the seam is visible.
const vec2 KGDShadowPoisson[9] = vec2[9](
  vec2( 0.0000,  0.0000), vec2(-0.9420, -0.3990), vec2( 0.9456, -0.7682),
  vec2( 0.3449,  0.2939), vec2(-0.9150,  0.4571), vec2( 0.5148, -0.1299),
  vec2(-0.1906, -0.9100), vec2(-0.5316,  0.8539), vec2( 0.7552,  0.6977));

// The CASCADE (full-geometry) shadow factor at a world position: 1.0 = fully lit, 0.0 = fully shadowed.
//
// A receiver at view distance `d` picks the FIRST cascade with `d <= Splits[c].X` -- the ladder
// `AtmosphereSelectCascade` walks -- and the depth compare is the STANDARD `[0, 1]` convention the atlas was
// rasterised with (`bStandardDepthCompare` + `bDepthBias`), i.e. `Ndc.z <= Stored` means LIT.
//
// Named `GDCsmShadowFactor` rather than `GDShadowFactor` so the two mechanisms have two names, and so a build
// that compiles both still has exactly one DISPATCH point (the VSM owns it whenever the channel is armed).
float GDCsmShadowFactor(vec3 World, vec3 Normal)
{
  const int Count = int(uShadow.uShadowParams.x);
  if (Count <= 0)
  {
    return 1.0;
  }

  const vec3 N = normalize(Normal);

  // Cascade selection: a PROJECTED test, not a view-distance ladder.
  //
  // The old code compared the EUCLIDEAN distance `length(World - CameraPos)` against a view-space Z
  // slice and returned 1.0 past the last split. At the screen corners the euclidean distance is
  // 25-35% larger than the Z depth, so a large band of pixels fell past every split and was shaded
  // FULLY LIT -- the documented "most of the scene has no shadow" bug. Walking the cascades and taking
  // the first one whose light-space NDC really CONTAINS the point is the UE / Frostbite rule: it
  // cannot miss a receiver that a cascade can project.
  int   Cascade = -1;
  float NdotL   = 1.0;
  vec4  Clip    = vec4(0.0);
  for (int Index = 0; Index < 4; ++Index)
  {
    if (Index >= Count)
    {
      break;
    }
    // The cascade's ortho view: row 2 is its world-space +Z, i.e. the light axis. The slope-scaled
    // normal offset is applied per candidate because `1 - NdotL` is what needs the extra room on a
    // grazing surface (a fixed centimetre either leaves acne or detaches the shadow).
    const vec3  LightAxis = normalize(uShadow.uShadowViewProj[Index][2].xyz);
    const float CosTheta  = abs(dot(N, LightAxis));
    const float Offset    = (0.015 + 0.025 * float(Index)) * (1.0 + 1.5 * (1.0 - CosTheta));
    const vec4  TestClip  = uShadow.uShadowViewProj[Index] * vec4(World + N * Offset, 1.0);
    if (TestClip.w <= 1.0e-5)
    {
      continue;
    }
    const vec3 TestNdc = TestClip.xyz / TestClip.w;
    if (abs(TestNdc.x) <= 0.97 && abs(TestNdc.y) <= 0.97
      && TestNdc.z >= 0.0 && TestNdc.z <= 1.0)
    {
      Cascade = Index;
      NdotL   = CosTheta;
      Clip    = TestClip;
      break;
    }
  }
  if (Cascade < 0)
  {
    return 1.0; // no cascade can project this point: stay lit, never invent a shadow
  }

  const vec3 Ndc   = Clip.xyz / Clip.w;
  const vec2 Local = Ndc.xy * 0.5 + 0.5;
  const vec2 Tile  = vec2(float(Cascade & 1), float((Cascade >> 1) & 1));
  const vec2 Base  = (Tile + Local) * 0.5;

  // The atlas texel size comes from the IMAGE, so the CPU never has to publish a resolution.
  const float AtlasTexel = 1.0 / max(float(textureSize(uShadowAtlas, 0).x), 1.0);
  // Clamp every tap INSIDE this quadrant. Without it the 9-tap disc bleeds into the neighbouring
  // cascade's tile at the seam, which shadows a receiver with a different cascade's depth -- the
  // classic 2x2-atlas seam.
  const vec2 QuadMin = Tile * 0.5 + vec2(AtlasTexel * 0.5);
  const vec2 QuadMax = (Tile + vec2(1.0)) * 0.5 - vec2(AtlasTexel * 0.5);

  // TRUE 9-tap PCF: compare EVERY tap, then average the BOOLEAN results.
  //
  // The old code averaged the nine DEPTHS and compared once. A single tap landing on the far
  // background (depth = 1.0) raised the average above the receiver's depth and classified a lit
  // pixel as shadowed; a tap pair straddling an edge erased the whole silhouette. Averaging the
  // per-tap lit bits is the standard hardware-PCF equivalent and is what makes a thin railing keep
  // its shadow.
  float Lit = 0.0;
  for (int Tap = 0; Tap < 9; ++Tap)
  {
    const vec2  Uv       = clamp(Base + KGDShadowPoisson[Tap] * AtlasTexel, QuadMin, QuadMax);
    const float TapDepth = texture(uShadowAtlas, Uv).r;
    Lit += (Ndc.z <= TapDepth + 2.0e-4) ? 1.0 : 0.0;
  }
  Lit /= 9.0;

  // NO SHADOW FLOOR. There used to be a `Lit = max(Lit, 0.20)` here -- a 20 % "skylight fill" of the SUN
  // term, invented because a tone mapper turned a fully shadowed interior into pure black. It was a
  // LIE ABOUT THE OCCLUDER: `0.20` of the authored sun (this factory is authored at 15 lux of
  // `[1.0, 0.30, 0.08]`) is 3 lux of deep orange pushed through every roof and every wall, so each room
  // of a sealed building was lit as if it were outdoors at dusk -- the entire interior read as a rust
  // orange haze, and the sun's own cast shadows never reached black. A shadowed surface must fall to
  // ZERO direct sun; what fills it is the indirect channel (SurfaceCache cards + localised sky SH), the
  // room's own lamps and its emissive fixtures. That is the difference between "a dark room" and "a room
  // painted orange", and it is the physically correct answer: an opaque wall transmits nothing.

  // A slope-scaled strength keeps a grazing ground plane from going pitch black in a shadow it only
  // barely touches.
  const float Slope = clamp(NdotL * 1.25 + 0.25, 0.0, 1.0);
  return mix(1.0, Lit * Slope + (1.0 - Slope), clamp(uShadow.uShadowParams.z, 0.0, 1.0));
}

// How much a fully shadowed texel is lifted towards the ambient (so a shadow reads as shadow, not black).
float GDCsmShadowAmbientLift()
{
  return clamp(uShadow.uShadowParams.w, 0.0, 1.0);
}
#endif

// 閳光偓閳光偓 THE SUN-SHADOW DISPATCH: one function, three compiled shapes 閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓閳光偓
//
//   VSM armed  -> the VSM factor ALONE. The virtual shadow map IS the sun's shadow mechanism; the cascade
//                 atlas is NOT a co-published fallback for it. While this was `min(Vsm, Csm)`, two
//                 independent mechanisms each answered "how much sun reaches this point" and the darker one
//                 won, so every disagreement between them became a hard-edged artefact produced by whichever
//                 budget happened to be smaller -- and neither mechanism was individually gradeable. UE 5.6
//                 has ONE shadow mechanism per light for the same reason (`VirtualShadowMapProjection`
//                 REPLACES the cascaded path rather than being unioned with it). A missing page answers
//                 "lit" inside the VSM, exactly as the mechanism specifies: that is a VSM quality statement,
//                 not a reason to consult a second map.
//   CSM only   -> the cascade factor alone (the pre-Wave-2A path, byte-identical).
//   neither    -> `1.0` (the plain forward pipeline, unshadowed by construction).
//
// The ambient LIFT follows the same law: the VSM's SMRT already produces a physical partial penumbra, so
// a shadowed surface keeps only its sky ambient (`0.0`).
#ifdef GD_VIRTUAL_SHADOW_MAP
// -- Wave 2A / S1..S7: the VIRTUAL SHADOW MAP 
//
// It is the mechanism's own SMRT cone through the 17-level clipmap (`VsmEvaluateSoftShadow`), concatenated
// into this source right after piece 1 by `BuildFragmentShaderSource`: the pow2 cone step, the depth-history
// slope extrapolation and the 1.05 relative tolerance are the mechanism's, so a penumbra grows with the
// receiver's footprint instead of staying a fixed 1.5-texel blur, and a receiver 3 km away is still inside a
// clipmap level instead of past the last cascade split.
//
// The three helpers are DEFINED in that appended block (a GLSL 450 prototype keeps them visible here, which
// is what lets `GDShadowFactor` keep the exact call shape piece 5 and the 3A branch already use). The local
// light hook is declared unconditionally in the VSM half only, so a non-VSM variant compiles byte-identically
// to the shipped source.
float GDVsmShadowFactor(vec3 World, vec3 Normal);
float GDVsmAmbientLift();
float GDVsmLocalLightShadow(uint LightIndex, vec3 World, vec3 Normal, vec3 LightPosition);

float GDShadowFactor(vec3 World, vec3 Normal)
{
  // ONE mechanism. `GD_CSM_SHADOW` must not be armed alongside this variant (the host stops publishing the
  // cascade atlas when the VSM is armed), and even if a caller did publish both, the VSM still owns the
  // answer: a `min()` of two shadow maps is not a mechanism, it is a mask over whichever one is wrong.
  return GDVsmShadowFactor(World, Normal);
}

float GDShadowAmbientLift()
{
  return GDVsmAmbientLift();
}
#else
#ifdef GD_CSM_SHADOW
float GDShadowFactor(vec3 World, vec3 Normal)
{
  return GDCsmShadowFactor(World, Normal);
}

float GDShadowAmbientLift()
{
  return GDCsmShadowAmbientLift();
}
#else
// The unshadowed variant still CALLS the same two helpers, so the shading expression has exactly one shape
// and a caller that publishes an atlas does not have to change anything else to see the sun term modulate.
float GDShadowFactor(vec3 World, vec3 Normal)
{
  return 1.0;
}

float GDShadowAmbientLift()
{
  return 0.0;
}
#endif
#endif

#ifdef GD_ENVIRONMENT
// -- The PHYSICAL environment block (`FGPUDrivenEnvironmentBlock`, std140) is NO LONGER declared here --
//
// Its field list, its std140 offsets and its byte size live in ONE place,
// `Shaders/Blocks/Environment.block`, and `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake) turns it
// into the GLSL declaration `Detail::KEnvBlockGlsl` + the C++ offsets. `BuildFragmentShaderSource`
// splices that declaration at FILE SCOPE, right before this body, only for the variants that carry
// `KDrawVariantEnvironment` -- which is what this `#ifdef` used to sit on top of. The block is still
// `EnvironmentBlock` with the instance `uEnv`, `GD_UBO_BINDING` is still a macro emitted by the assembler
// from `GPUDrivenEnvironmentBinding()`, and every member name is unchanged, so the GLSL below is written
// against exactly the identifiers it always was (`uEnv.uSunColorIntensity`, ...).
//
// Do NOT add the block back here (or anywhere else): a second declaration would be a second source of
// truth, and the CPU/GLSL layout guard in `GPUDrivenInternal.h` only covers the generated one.
//
// The rows this region's helpers read, in declaration order: the six frozen `vec4` rows (sun / sky /
// ground bounce / fog colour+density / fog params / `uEnvMisc`), `uProbeMisc`, `uProbes[192]` (48 probes
// x 4 rows), `uSdfParams`, `uSdfTuning` and `uSdfCascades[12]` (4 cascades x 3 rows). The R3 auxiliaries
// ride THIS block instead of taking bindings of their own because a Set 0 descriptor set holds exactly
// four uniform slots and this variant already spends every one of them.
