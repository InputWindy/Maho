
#ifdef GD_SURFACE_CACHE_GI
// -- The GI block: GENERATED, not hand-written ------------------------------------------------------
//
// Nine L2 SH coefficients (`uSkySh[9]`) plus the three sampling words are declared by
// `Shaders/Blocks/SurfaceCacheGi.block` and emitted by `maho_generate_ubo_layout`; the assembler splices
// the declaration at this position and re-emits the generator's `GD_UBO_BINDING` macro as
// `GD_GI_BINDING`, so neither the block text nor this file names a slot number.
//
// `GD_GI_BINDING` is emitted by `BuildFragmentShaderSource` from `GPUDrivenGiUniformSlot(bShadowed,
// bEnvironment)` -- the SAME function `EnsureDrawPipeline` sizes the descriptor set with and `AddDrawPass`
// binds with. It is NOT a constant: the GI block follows the cascade block and the environment block, so
// it is `0` for a bare view, `1` for the unshadowed environment view and `2` for the shadowed one. The
// fallback below only exists so this literal still compiles if it is ever used standalone (a GLSL syntax
// check, a hand-built source); the engine path always defines it.
#ifndef GD_GI_BINDING
#define GD_GI_BINDING 2
#endif
//@MAHO_UBO_BLOCK@

// -- Gap #2 / 2.2: the SPG + HYBRID-REFLECTION radiance sources \u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500
//
// These two are the reason a metal pipe in a converted UE level stops reading as a smooth gradient:
//   * `uScreenProbeRadiance` is Lumen's Screen Probe Gather atlas -- one OCTAHEDRAL radiance map per
//     16x16-pixel probe tile, i.e. "what light arrives at this probe, per direction";
//   * `uHybridReflection` is the roughness-adaptive hybrid reflection pass's per-pixel colour, already
//     traced along the pixel's own normal (SSR -> probe -> sky).
//
// Both are sampled with ONE FRAME of latency: the producer records them after the opaque draw in the same
// submission, exactly like the card radiance atlas above. The alternative -- a second fullscreen composite
// -- would need the surface's own material to weigh anything, which is precisely what this shader has.
#ifdef GD_INDIRECT_LIGHTING
layout(set = 0, binding = GD_INDIRECT_TEX_BINDING)     uniform sampler2D uScreenProbeRadiance;
layout(set = 0, binding = GD_INDIRECT_TEX_BINDING + 1) uniform sampler2D uHybridReflection;

// `UnitVectorToOctahedron`, ported from UE 5.6 `OctahedralCommon.ush:18-26`: the SAME mapping the probe
// gather used when it WROTE the atlas, which is what makes a tap address the direction it means.
vec2 GDOctEncode(vec3 Direction)
{
  vec3 N = Direction / max(abs(Direction.x) + abs(Direction.y) + abs(Direction.z), 1.0e-6);
  vec2 Oct = N.xy;
  if (N.z < 0.0)
  {
    Oct = (1.0 - abs(N.yx)) * vec2((N.x >= 0.0) ? 1.0 : -1.0, (N.y >= 0.0) ? 1.0 : -1.0);
  }
  return Oct * 0.5 + 0.5;
}

// The probe radiance arriving from `Direction` at THIS pixel's probe tile.
vec3 GDScreenProbeRadiance(vec3 Direction)
{
  const float Octa   = max(uGi.uGiParams3.x, 2.0);
  const float Stride = max(uGi.uGiParams3.y, 4.0);
  const ivec2 Atlas  = textureSize(uScreenProbeRadiance, 0);
  if (Atlas.x <= 0 || Atlas.y <= 0)
  {
    return vec3(0.0);
  }
  const ivec2 ProbeCount = max(ivec2(vec2(Atlas) / Octa), ivec2(1));
  const ivec2 Probe      = clamp(ivec2(floor(gl_FragCoord.xy / Stride)), ivec2(0), ProbeCount - ivec2(1));
  const vec2  OctUv      = GDOctEncode(normalize(Direction));
  // The texel CENTRE of the target octahedral texel: `floor` picks the texel, `+0.5` puts the tap on it.
  const ivec2 Texel = clamp(ivec2(floor(OctUv * Octa)), ivec2(0), ivec2(int(Octa) - 1));
  const vec2  Uv    = (vec2(Probe) * Octa + vec2(Texel) + 0.5) / vec2(Atlas);
  return max(texture(uScreenProbeRadiance, Uv).rgb, vec3(0.0));
}

// The per-pixel hybrid reflection colour (already traced along this pixel's normal).
vec3 GDScreenSpaceReflection()
{
  const ivec2 Size = textureSize(uHybridReflection, 0);
  if (Size.x <= 0 || Size.y <= 0)
  {
    return vec3(0.0);
  }
  return max(texelFetch(uHybridReflection, ivec2(gl_FragCoord.xy), 0).rgb, vec3(0.0));
}
#endif

// -- The two SurfaceCache SSBOs: the card table (17) and the per-object CardLookup[6] (18) 
//
// Byte-identical to `SurfaceCache::FSurfaceCacheCardGpu` (112 B) / `FSurfaceCacheMeshCardsGpu` (80 B);
// `GPUDriven/SurfaceCacheGi.h` mirrors the same two records and `Samples/Sandbox` pins the equality.
struct GDSurfaceCacheCard
{
  vec4  CenterExtentZ;     // xyz = card centre (OBJECT local), w = Z half extent (thickness)
  vec4  WorldAxisXExtentX; // xyz = card +u axis (WORLD, unit), w = X half extent (object-local)
  vec4  WorldAxisYExtentY; // xyz = card +v axis (WORLD, unit), w = Y half extent (object-local)
  vec4  WorldAxisZ;        // xyz = card outward normal (WORLD, unit), w unused
  vec4  WorldOrigin;       // xyz = card centre (WORLD), w unused
  vec4  AtlasRect;         // xy = tile texel origin, z = tile edge X, w = tile edge Y (0 = square)
  uvec4 Meta;              // x = resolution, y = direction, z = object id, w = flags
};

struct GDSurfaceCacheMeshCards
{
  vec4  WorldBoundsCenter; // xyz = object world AABB centre, w = bounding-sphere radius
  vec4  WorldBoundsExtent; // xyz = object world AABB half extent, w unused
  uvec4 Meta;              // x = object id, y = card count, z = first card slot, w = flags
  uvec4 CardLookup0;       // directions 0..3, each (first | count << 16)
  uvec4 CardLookup1;       // directions 4..5 in xy, zw reserved
};

layout(set = 0, binding = 17) readonly buffer GDSurfaceCacheCards { GDSurfaceCacheCard uSurfaceCacheCards[]; };
layout(set = 0, binding = 18) readonly buffer GDSurfaceCacheMeshCardsTable
{
  GDSurfaceCacheMeshCards uSurfaceCacheMeshCards[];
};

// The two atlases: radiance (`R16G16B16A16_SFloat`) and the anti-leak depth (`R8/R16`). `GD_GI_TEX_BINDING`
// is emitted by the CPU, exactly like `GD_UBO_BINDING` (the generated environment block's), so the two
// slots follow the CSM atlas when one is present instead of colliding with it.
layout(set = 0, binding = GD_GI_TEX_BINDING)     uniform sampler2D uSurfaceCacheRadiance;
layout(set = 0, binding = GD_GI_TEX_BINDING + 1) uniform sampler2D uSurfaceCacheDepth;

// The nine real L2 basis values (`Sh9EvaluateBasis`'s convention, the GLSL twin in `SurfaceCacheGi.h`).
void GDSh9Basis(vec3 Direction, out float Basis[9])
{
  vec3  N = normalize(Direction);
  float X = N.x;
  float Y = N.y;
  float Z = N.z;
  Basis[0] = 0.282095;
  Basis[1] = 0.488603 * Y;
  Basis[2] = 0.488603 * Z;
  Basis[3] = 0.488603 * X;
  Basis[4] = 1.092548 * X * Y;
  Basis[5] = 1.092548 * Y * Z;
  Basis[6] = 0.315392 * (3.0 * Z * Z - 1.0);
  Basis[7] = 1.092548 * X * Z;
  Basis[8] = 0.546274 * (X * X - Y * Y);
}

// The diffuse sky irradiance / pi with UE's `CosThetaAO` cone -- the exact GLSL twin of
// `GPUDrivenEvaluateSkyShIrradiance` in `GPUDriven/SurfaceCacheGi.h`.
vec3 GDSurfaceCacheSkyIrradiance(vec3 N)
{
  float T  = clamp(uGi.uGiParams2.z, -1.0, 1.0);
  float T2 = T * T;
  float T3 = T2 * T;
  float T4 = T2 * T2;
  float KCone0 = max(0.0, 1.0 - T2);
  float KCone1 = max(0.0, 1.0 - T3);
  float KCone2 = max(0.0, 3.0 * (1.0 - T4) - 2.0 * (1.0 - T2));

  float Basis[9];
  GDSh9Basis(N, Basis);
  vec3 Accum = vec3(0.0);
  for (int Index = 0; Index < 9; ++Index)
  {
    float Scale = ((Index == 0) ? 1.0 : ((Index < 4) ? (2.0 / 3.0) : 0.25));
    float Cone  = ((Index == 0) ? KCone0 : ((Index < 4) ? KCone1 : KCone2));
    Accum += uGi.uSkySh[Index].xyz * (Scale * Cone * Basis[Index]);
  }
  return Accum;
}

// The 127/128 virtual-page atlas address of a card-local (u, v) in [-1, 1] -- the twin of
// `GPUDrivenSurfaceCacheAtlasUv`.
vec2 GDSurfaceCacheAtlasUv(GDSurfaceCacheCard Card, float U, float V)
{
  float EdgeX = max(Card.AtlasRect.z, 1.0);
  float EdgeY = (Card.AtlasRect.w > 0.5) ? Card.AtlasRect.w : EdgeX;
  float VirtualX = (EdgeX >= 127.5) ? 127.0 : EdgeX;
  float VirtualY = (EdgeY >= 127.5) ? 127.0 : EdgeY;
  vec2  Local = clamp(vec2(U, V) * 0.5 + 0.5, vec2(0.0), vec2(1.0));
  vec2  Texel = Card.AtlasRect.xy + vec2(0.5) + Local * vec2(VirtualX - 1.0, VirtualY - 1.0);
  return Texel / max(uGi.uGiParams.z, 1.0);
}

// The world-space card lookup: ONE object record, six directions, the SAME arithmetic the CPU twin runs.
//
// The world half extent of a card is NOT in its 112 B record (the record keeps the OBJECT-LOCAL extents,
// which is what the card projection divides by), so it is bounded by the object's world AABB support along
// the card's own world axes: exact for an axis-aligned card of a box-shaped object, conservative otherwise.
vec3 GDSurfaceCacheCardRadiance(vec3 WorldPos, vec3 N, out float OutWeight)
{
  OutWeight = 0.0;
  vec3  Accum = vec3(0.0);
  uint  ObjectCount = uint(max(uGi.uGiParams.y, 0.0));
  uint  CardCount   = uint(max(uGi.uGiParams.x, 0.0));
  for (uint ObjectIndex = 0u; ObjectIndex < ObjectCount; ++ObjectIndex)
  {
    GDSurfaceCacheMeshCards Mesh = uSurfaceCacheMeshCards[ObjectIndex];
    if ((Mesh.Meta.w & 1u) == 0u || Mesh.Meta.y == 0u)
    {
      continue;
    }
    vec3  Center = Mesh.WorldBoundsCenter.xyz;
    vec3  Extent = Mesh.WorldBoundsExtent.xyz;
    float Radius = max(Mesh.WorldBoundsCenter.w, length(Extent));
    if (length(WorldPos - Center) > Radius * 4.0 + max(uGi.uGiParams.z, 1.0))
    {
      continue; // far outside this object: the cheap reject
    }
    uint FirstSlot = Mesh.Meta.z;
    for (uint Direction = 0u; Direction < 6u; ++Direction)
    {
      uint Lookup = (Direction < 4u) ? Mesh.CardLookup0[Direction] : Mesh.CardLookup1[Direction - 4u];
      uint First  = Lookup & 0xFFFFu;
      uint Count  = (Lookup >> 16u) & 0xFFu;
      for (uint Entry = 0u; Entry < Count; ++Entry)
      {
        uint Slot = FirstSlot + First + Entry;
        if (Slot >= CardCount)
        {
          break;
        }
        GDSurfaceCacheCard Card = uSurfaceCacheCards[Slot];
        if ((Card.Meta.w & 3u) != 3u)
        {
          continue; // valid + uploaded
        }
        vec3  AxisX = Card.WorldAxisXExtentX.xyz;
        vec3  AxisY = Card.WorldAxisYExtentY.xyz;
        vec3  AxisZ = normalize(Card.WorldAxisZ.xyz);
        float Align = max(dot(N, AxisZ), 0.0);
        float Weight = Align * Align * Align * Align; // pow(., 4): the six-face blend
        if (Weight <= 0.0)
        {
          continue;
        }
        float HalfU = abs(AxisX.x) * Extent.x + abs(AxisX.y) * Extent.y + abs(AxisX.z) * Extent.z;
        float HalfV = abs(AxisY.x) * Extent.x + abs(AxisY.y) * Extent.y + abs(AxisY.z) * Extent.z;
        if (HalfU <= 1.0e-5 || HalfV <= 1.0e-5)
        {
          continue;
        }
        vec3  Delta = WorldPos - Card.WorldOrigin.xyz;
        float U     = dot(Delta, AxisX) / HalfU;
        float V     = dot(Delta, AxisY) / HalfV;
        if (abs(U) > 1.0 || abs(V) > 1.0)
        {
          continue; // outside this card's world rectangle
        }
        float Thickness  = max(0.25 * min(HalfU, HalfV), 1.0e-3);
        float Along      = dot(Delta, AxisZ) / Thickness;
        float LocalDepth = clamp(Along * 0.5 + 0.5, 0.0, 1.0);
        vec2  Uv         = GDSurfaceCacheAtlasUv(Card, U, V);
        float Stored     = texture(uSurfaceCacheDepth, Uv).r;
        if (Stored >= 0.999 || abs(LocalDepth - Stored) >= uGi.uGiParams.w)
        {
          continue; // the anti-leak depth gate
        }
        Accum += texture(uSurfaceCacheRadiance, Uv).rgb * Weight;
        OutWeight += Weight;
      }
    }
  }
  return (OutWeight > 0.0) ? (Accum / OutWeight) : vec3(0.0);
}
#endif
// THE indirect diffuse seam of the 3A branch, declared UNCONDITIONALLY: the shading ladder calls it in
// EVERY variant, so the `#ifdef` lives INSIDE the body.
//
// `Fallback` is passed IN -- never evaluated here -- so the un-armed variant compiles to the caller's own
// analytic expression with no extra register pressure and no runtime branch.
//
// `SkyVisibility` is the SKY's own visibility of THIS fragment -- NEVER the sun's shadow factor. The two
// quantities agree only in the open: a roof blocks both, a window's lintel blocks the sun and passes the
// sky, and the mid-field of a corridor really is lit by sky arriving through the roof trusses and the
// window band while its walls shadow the sun completely. W2B.4e established that the sky term is gated by
// OCCLUSION, not by the sun's shadow (the old `SkyVis = SunShadow` was right about a ROOF and wrong about a
// WINDOW -- a glazed interior whose walls shadow the sun got zero sky, which is why the interior read
// crushed to black); W3-R3 gave that occlusion a channel of its own, so this function now CONSUMES the
// visibility its caller resolved instead of inventing a proxy of its own. The ladder evaluates it ONCE per
// fragment with `GDSkyVisibilityAt` and hands the SAME number to this seam and to the analytic sky band, so
// the GI sky lobe and the direct-analytic sky cannot disagree. The SUN term itself stays gated by
// `GDShadowFactor` at every caller, exactly as before.
#ifdef GD_VOXEL_SDF_AO
// A PROTOTYPE, not a second implementation: the cone trace lives in `KFragmentShaderBodyVoxelSdfAo.glsl`,
// which is spliced AFTER this piece because its four clipmap `sampler3D`s must be declared at file scope
// before `main()` opens. Declaring the one signature here is what lets the accessor below sit beside the
// seam it belongs to without copying the trace; GLSL resolves the prototype against that single definition.
float GDVoxelSdfSkyVisibility(vec3 WorldPos, vec3 Normal);
#endif

// W3-R3: THE one definition of the sky's visibility, shared by the analytic sky band and by the GI sky lobe.
//
// With the VoxelSDF DFAO channel armed, the sky's occlusion is the TRACED sky visibility of what is really
// above this point instead of the sun's cascade factor -- the physical hole W2B.4e documented.
// `uEnv.uSdfParams.w` is the producer's strength, so a level can dial the channel in. Without the channel
// the result is exactly the sun-shadow proxy it has always been (`clamp(SunShadow, 0.0, 1.0)`), byte for
// byte: the `#ifdef` body is the only difference between the two builds.
float GDSkyVisibilityAt(vec3 WorldPos, vec3 N, float SunShadow)
{
  float V = clamp(SunShadow, 0.0, 1.0);
#ifdef GD_VOXEL_SDF_AO
  V = mix(V, GDVoxelSdfSkyVisibility(WorldPos, N), clamp(uEnv.uSdfParams.w, 0.0, 1.0));
  // ── UE `SkyLightComponent::MinOcclusion`, as the physical floor of the sky's visibility ─────────
  //
  // The cone trace measures GEOMETRIC visibility: "what fraction of the hemisphere is free of the
  // distance field". That is the right question for a contact shadow (a wall corner, a pillar foot, the
  // gap under a machine) and the WRONG one for a corridor's ambient, because a mid-hall pixel stands
  // inside an interior whose ceiling, walls, floor slab and 64 whole-object AABB occluders all lie within
  // the 1.5 m trace range -- the field answers "almost nothing is open" and the corridor loses the
  // MULTIPLE-BOUNCE sky light that really does arrive through the roof trusses and the window band. The
  // frame measured 20-37 % darker than the reference in exactly that band (`Mid-Center dL -0.0756`,
  // `Bot-Center dL -0.1206`).
  //
  // `uEnv.uSdfTuning.w` is that floor (UE's `Min Occlusion`, published as a VISIBILITY floor so `0` is
  // "no floor", i.e. the pre-rework behaviour byte for byte). A sealed interior cannot occlude the sky
  // *completely*: the surfaces still receive the sky's own multiple-bounce share, which is precisely the
  // fraction this floor restores. The contact term above is untouched, so a pillar foot keeps its dark
  // crease while the corridor's mid-field stops collapsing.
  V = max(V, clamp(uEnv.uSdfTuning.w, 0.0, 1.0));
#endif
  return V;
}

vec3 GDIndirectAmbient(vec3 WorldPos, vec3 N, float SkyVisibility, vec3 Fallback)
{
#ifdef GD_SURFACE_CACHE_GI
  float Weight = 0.0;
  vec3  Cards  = GDSurfaceCacheCardRadiance(WorldPos, N, Weight);
  vec3  Sky    = GDSurfaceCacheSkyIrradiance(N) * clamp(SkyVisibility, 0.0, 1.0);
  return max(Cards * uGi.uGiParams2.x + Sky * uGi.uGiParams2.y, vec3(0.0));
#else
  // Un-armed: `Fallback` already encodes its own down-tilted ground band, and the CALLER has already
  // multiplied its sky lobe by the sky visibility -- gating it again here would square it.
  // (`SkyVisibility` is deliberately unused on this path: a `(void)x;` cast is NOT legal GLSL.)
  return Fallback;
#endif
}
