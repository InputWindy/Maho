/// @file
/// @brief The terrain GLSL stages: the CDLOD vertex stage (continuous morphing), the direct-draw PBR
///        fragment stage (Height-Lerp + steep-slope triplanar), the RVT-atlas fragment variant and the
///        compute kernel that bakes a page of the same surface into a virtual-texture physical tile.
///
/// Every stage is assembled from the PUBLIC snippet `KTerrainSurfaceGlsl`, so the CPU reference and the
/// GPU implementation are the same expression tree by construction. The vertex stage is shared verbatim by
/// the PBR pipeline and the `PositionOnly` depth / CSM pipeline (they differ only in the fragment stage and
/// the colour attachment), which is what guarantees the depth pass and the shading pass produce the SAME
/// geometry.
///
/// The morph itself, once more, because it is the whole CDLOD contract:
/// @code
///   Grid     = aLocalXZ * PatchGridSize;             // the vertex's own lattice coordinate
///   Snapped  = floor(Grid * 0.5 + 0.5) * 2.0;        // the PARENT lattice (even points only)
///   Morphed  = mix(Grid, Snapped, Factor) / PatchGridSize;
///   Factor   = clamp((Distance - MorphStart) / (MorphEnd - MorphStart), 0, 1);
/// @endcode
/// `Factor` depends only on the vertex's world XZ distance, so two neighbouring patches at the same level
/// compute the SAME factor on their shared edge, and a patch reaching `Factor == 1` sits exactly on its
/// parent's lattice -- which is where the parent is at `Factor == 0`. Both sides then sample the same
/// height texel with the same bilinear weights, so the seam is watertight to float precision.
#pragma once

#include <Terrain/ITerrain.h>

#include <string>
#include <string_view>

namespace Maho::TerrainShaders
{

/// @brief The CDLOD vertex stage (used by BOTH the PBR and the `PositionOnly` pipelines).
///
/// Reads `aLocalXZ` (a `Float2` patch-local position in `[0, 1]`), the per-patch 64-byte push constant and
/// the Set 0 frame block, morphs the vertex, samples the height field and writes `vWorldPosition`.
[[nodiscard]] inline std::string BuildVertexGlsl()
{
	return BuildTerrainGlsl(R"GLSL(
layout(set = 0, binding = 4) uniform sampler2D uHeightmap;

// std430 mirror of `Maho::FTerrainPatchInstance` (64 bytes; the static_asserts in ITerrain.h pin it).
layout(push_constant) uniform TerrainPatchPush
{
  vec4  uPatchUvRect;
  vec2  uPatchWorldOffset;
  float uPatchScaleXZ;
  float uPatchMorphStart;
  float uPatchMorphEnd;
  float uPatchMinHeight;
  float uPatchMaxHeight;
  uint  uPatchLodLevel;
  vec2  uPatchWorldCenter;
  float uPatchBoundingRadius;
  uint  uPatchFlags;
} uPatch;

layout(location = 0) in vec2 aLocalXZ;

layout(location = 0) out vec3 vWorldPosition;

void main()
{
  const float GridSize = max(uTerrain.uTerrainLayerParams.w, 1.0);

  // The UNMORPHED world position decides the morph factor: it is a pure function of the vertex's own
  // lattice point, so a shared edge yields the same factor on both sides.
  vec3 Unmorphed = vec3(uPatch.uPatchWorldOffset.x + aLocalXZ.x * uPatch.uPatchScaleXZ, 0.0,
                        uPatch.uPatchWorldOffset.y + aLocalXZ.y * uPatch.uPatchScaleXZ);
  float DeltaX = Unmorphed.x - uTerrain.uTerrainCameraPosition.x;
  float DeltaZ = Unmorphed.z - uTerrain.uTerrainCameraPosition.z;
  float Distance = sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);

  vec2 Grid = aLocalXZ * GridSize;
  vec2 Snapped = floor(Grid * 0.5 + 0.5) * 2.0;
  float Range = uPatch.uPatchMorphEnd - uPatch.uPatchMorphStart;
  float Factor = (Range > 1.0e-4) ? clamp((Distance - uPatch.uPatchMorphStart) / Range, 0.0, 1.0) : 0.0;
  vec2 Morphed = mix(Grid, Snapped, Factor) / GridSize;

  vec3 World;
  World.x = uPatch.uPatchWorldOffset.x + Morphed.x * uPatch.uPatchScaleXZ;
  World.z = uPatch.uPatchWorldOffset.y + Morphed.y * uPatch.uPatchScaleXZ;
  // Both sides of a seam compute the same XZ, so this fetch is the same number -> no crack, no T-junction.
  World.y = TerrainHeightAt(uHeightmap, World.xz);

  vWorldPosition = World;
  gl_Position = uTerrain.uTerrainViewProj * vec4(World, 1.0);
}
)GLSL");
}

/// @brief The direct-draw fragment stage: eight-layer Height-Lerp + steep-slope triplanar, per pixel.
///
/// The height and the normal are re-evaluated from the height field AT THE PIXEL, not interpolated from the
/// vertices, so the shading is independent of the triangle the pixel landed on -- which is also what makes
/// it comparable to `EvaluateTerrainSurfaceCpu` texel for texel.
[[nodiscard]] inline std::string BuildFragmentGlsl()
{
	return BuildTerrainGlsl(R"GLSL(
layout(set = 0, binding = 4) uniform sampler2D uHeightmap;
layout(set = 0, binding = 5) uniform sampler2D uSplat0;
layout(set = 0, binding = 6) uniform sampler2D uSplat1;

layout(location = 0) in vec3 vWorldPosition;

layout(location = 0) out vec4 oColor;

void main()
{
  float Height;
  vec3  Normal;
  TerrainNormalAt(uHeightmap, vWorldPosition.xz, Height, Normal);

  vec4 Splat0;
  vec4 Splat1;
  TerrainSplatAt(uSplat0, uSplat1, vWorldPosition.xz, Splat0, Splat1);

  vec4 Effective0;
  vec4 Effective1;
  TerrainEffectiveWeights(Splat0, Splat1, Effective0, Effective1);

  float SlopeBlend = TerrainSlopeBlend(Normal, uTerrain.uTerrainBlendParams.y);
  vec3  SurfacePos = vec3(vWorldPosition.x, Height, vWorldPosition.z);
  vec3  Albedo = TerrainBlendAlbedo(Effective0, Effective1, SurfacePos, Normal, SlopeBlend);
  float Roughness = TerrainBlendRoughness(Effective0, Effective1);

  // A deliberately small, exactly reproducible Lambert + ambient term: the demo grades the PIXEL against the
  // CPU reference, so the lighting has to be a formula both sides can evaluate identically.
  vec3  Sun = normalize(uTerrain.uTerrainSunDirection.xyz);
  float NdotL = max(dot(Normal, Sun), 0.0);
  float Luminance = 0.35 + 0.65 * NdotL;
  // A tiny view-independent gloss so a high-roughness rock and a low-roughness snow cap read differently.
  Luminance += (1.0 - Roughness) * 0.05;

  oColor = vec4(Albedo * Luminance, 1.0);
}
)GLSL");
}

/// @brief The SHADOWED direct-draw fragment stage: the same surface model, lit through a 4-cascade atlas.
///
/// It is a SEPARATE variant (not a `#define` inside the default body) so the unshadowed pipeline keeps its
/// exact three-slot descriptor set: `P4.4` compares a rendered texel against `EvaluateTerrainSurfaceCpu`
/// within a few 8-bit steps, and that comparison only stays meaningful if the lighting formula the test
/// grades is untouched. The shadow variant therefore binds TWO extra resources (`binding = 1` = the
/// `FTerrainShadowBlock`, `binding = 7` = the atlas) and changes the LIGHTING, never the surface.
///
/// The lighting contrast is the second half of the fix: the unshadowed stage uses `0.35 + 0.65 * NdotL`,
/// which lifts a back-lit slope to 35 % of full brightness -- the reason a mountain's own shadow side reads
/// as if it were sunlit. A shadowed stage uses `Ambient + (1 - Ambient) * NdotL * Shadow` with a 0.14
/// ambient floor and the atlas' 9-tap PCF, so a cast shadow is DEEP and a lit crest is untouched.
[[nodiscard]] inline std::string BuildShadowFragmentGlsl()
{
	// The same order `TerrainModule` records: 0 = frame block (from the snippet), 1 = the shadow block,
	// 4/5/6 = height map / two splat maps, 7 = the shadow atlas.
	return BuildTerrainGlsl(R"GLSL(
layout(set = 0, binding = 1) uniform TerrainShadowBlock
{
  mat4 uShadowViewProj[4];
  vec4 uShadowSplits[4];  // x = the cascade's far view distance
  vec4 uShadowParams;     // x = cascade count, y = strength, z = ambient floor
} uShadow;

layout(set = 0, binding = 4) uniform sampler2D uHeightmap;
layout(set = 0, binding = 5) uniform sampler2D uSplat0;
layout(set = 0, binding = 6) uniform sampler2D uSplat1;
layout(set = 0, binding = 7) uniform sampler2D uShadowAtlas;

layout(location = 0) in vec3 vWorldPosition;

layout(location = 0) out vec4 oColor;

// The SAME 9-tap Poisson disc `AtmosphereSampleCsmCascade` and the GPU-driven shadow variant use, so one
// shadow edge lands on ONE set of texels no matter which of the three passes shaded the surface.
const vec2 KTerrainShadowPoisson[9] = vec2[9](
  vec2( 0.0000,  0.0000), vec2(-0.9420, -0.3990), vec2( 0.9456, -0.7682),
  vec2( 0.3449,  0.2939), vec2(-0.9150,  0.4571), vec2( 0.5148, -0.1299),
  vec2(-0.1906, -0.9100), vec2(-0.5316,  0.8539), vec2( 0.7552,  0.6977));

// 1.0 = fully lit. A receiver at view distance d picks the FIRST cascade whose split it is inside (the
// `AtmosphereSelectCascade` ladder), samples its `2 x 2` quadrant, and compares in the STANDARD `[0, 1]`
// depth convention the caster's `LessOrEqual` pipeline wrote -- so `Ndc.z <= Stored` means LIT.
float TerrainCsmShadow(vec3 World, vec3 Normal)
{
  if (uShadow.uShadowParams.x <= 0.0)
  {
    return 1.0;
  }
  float ViewDistance = length(World - uTerrain.uTerrainCameraPosition.xyz);
  int Cascade = -1;
  for (int Index = 0; Index < 4; ++Index)
  {
    if (float(Index) >= uShadow.uShadowParams.x)
    {
      break;
    }
    if (ViewDistance <= uShadow.uShadowSplits[Index].x)
    {
      Cascade = Index;
      break;
    }
  }
  if (Cascade < 0)
  {
    return 1.0;
  }

  // A normal-offset receiver: a slope's own depth must not shadow it (the acne a rasterised caster leaves).
  vec4 Clip = uShadow.uShadowViewProj[Cascade] * vec4(World + Normal * 0.08, 1.0);
  if (Clip.w <= 1.0e-5)
  {
    return 1.0;
  }
  vec3 Ndc = Clip.xyz / Clip.w;
  vec2 Local = Ndc.xy * 0.5 + 0.5;
  if (Local.x < 0.0 || Local.x > 1.0 || Local.y < 0.0 || Local.y > 1.0)
  {
    return 1.0;
  }

  vec2  Tile  = vec2(float(Cascade - (Cascade / 2) * 2), float(Cascade / 2));
  vec2  Base  = (Tile + Local) * 0.5;
  float Texel = 1.0 / max(float(textureSize(uShadowAtlas, 0).x), 1.0);
  float Stored = 0.0;
  for (int Tap = 0; Tap < 9; ++Tap)
  {
    Stored += texture(uShadowAtlas, Base + KTerrainShadowPoisson[Tap] * Texel).r;
  }
  Stored /= 9.0;

  // A small bias on the COMPARE (the depth precision of a float atlas is far finer than the offset above).
  float Lit = (Ndc.z <= Stored + 2.0e-4) ? 1.0 : 0.0;
  return mix(1.0, Lit, clamp(uShadow.uShadowParams.y, 0.0, 1.0));
}

void main()
{
  float Height;
  vec3  Normal;
  TerrainNormalAt(uHeightmap, vWorldPosition.xz, Height, Normal);

  vec4 Splat0;
  vec4 Splat1;
  TerrainSplatAt(uSplat0, uSplat1, vWorldPosition.xz, Splat0, Splat1);

  vec4 Effective0;
  vec4 Effective1;
  TerrainEffectiveWeights(Splat0, Splat1, Effective0, Effective1);

  float SlopeBlend = TerrainSlopeBlend(Normal, uTerrain.uTerrainBlendParams.y);
  vec3  SurfacePos = vec3(vWorldPosition.x, Height, vWorldPosition.z);
  vec3  Albedo = TerrainBlendAlbedo(Effective0, Effective1, SurfacePos, Normal, SlopeBlend);
  float Roughness = TerrainBlendRoughness(Effective0, Effective1);

  // The SAME Lambert term the unshadowed stage grades, TIMES the cascade shadow and with the ambient floor
  // pulled down from 0.35 to `uShadowParams.z` -- that pair is what turns a ridge into a lit crest with a
  // genuinely dark shadow side instead of two nearly equal grey slopes.
  vec3  Sun = normalize(uTerrain.uTerrainSunDirection.xyz);
  float NdotL = max(dot(Normal, Sun), 0.0);
  float Shadow = TerrainCsmShadow(vWorldPosition, Normal);
  float Ambient = clamp(uShadow.uShadowParams.z, 0.0, 1.0);
  float Luminance = Ambient + (1.0 - Ambient) * NdotL * Shadow;
  // A tiny view-independent gloss so a high-roughness rock and a low-roughness snow cap read differently.
  Luminance += (1.0 - Roughness) * 0.05 * (0.25 + 0.75 * Shadow);

  // Measurably richer contrast than the 0.35-floor version: a shadowed slope keeps 14 % of the ambient and
  // NO direct sun, so the shadow reads at ~1/4 of the lit value instead of ~2/3.
  oColor = vec4(Albedo * Luminance, 1.0);
}
)GLSL");
}

/// @brief The RVT-atlas fragment stage: ONE virtual-texture sample instead of the whole layer stack.
///
/// It implements the SAME page-table decode + 4 px border mapping as `KVirtualTextureSampleGlsl`, minus the
/// GPU feedback atomic. That omission is deliberate: a FRAGMENT stage that writes an SSBO requires the
/// device's `fragmentStoresAndAtomics` feature, which this RHI does not enable on ANY tier, so the standard
/// snippet would be rejected by the Validation Layer the moment the pipeline was created. Page requests
/// therefore belong to a compute pass -- which is where an RVT's feedback lives in every industrial
/// renderer anyway (a coarse compute streamer pass, not a per-pixel atomic).
///
/// Binding layout: `4` = the height field (shared with the VERTEX stage, which needs the same set/binding
/// type), `5` = page table (`usampler2D`), `6` = physical atlas. Putting the page table at binding 4 would
/// collide with the vertex stage's `sampler2D` height map -- one Set 0 binding cannot be float-typed in one
/// stage and uint-typed in another, and the Validation Layer reports exactly that as a format mismatch.
[[nodiscard]] inline std::string BuildRvtFragmentGlsl()
{
	std::string Source;
	Source.reserve(std::strlen(KTerrainSurfaceGlsl) + 4096u);
	Source += "#version 450\n";
	Source += KTerrainSurfaceGlsl;
	Source += R"GLSL(
// The three frozen virtual-texture page constants (`Maho::KVTPageSize` / `KVTPageBorder` /
// `KVTPhysicalTileSize`, mirrored).
const int KTPageSize         = 128;
const int KTPageBorder       = 4;
const int KTPhysicalTileSize = 136;

layout(set = 0, binding = 4) uniform sampler2D  uHeightmap;
layout(set = 0, binding = 5) uniform usampler2D uPageTable;
layout(set = 0, binding = 6) uniform sampler2D  uPhysicalAtlas;

// The standard virtual-page decode: page-table fetch -> resident tile -> 4 px border -> bilinear atlas tap.
// A page that is not resident carries its nearest resident ANCESTOR's entry, so the sample is blurry but
// never a hole (which is why there is no "missing page" branch below).
vec4 TerrainSampleRvtPage(vec2 VirtualUv, uint RequestedMip)
{
  const ivec2 TableSize0 = textureSize(uPageTable, 0);
  const vec2  VirtualSize = vec2(TableSize0) * float(KTPageSize);
  const uint  MaxMip = uint(max(textureQueryLevels(uPageTable) - 1, 1));
  const uint  Mip = min(RequestedMip, MaxMip);

  const ivec2 TableSize = textureSize(uPageTable, int(Mip));
  const vec2  MipTexels = VirtualSize / exp2(float(Mip));
  const ivec2 PageCoord = clamp(ivec2(floor(VirtualUv * MipTexels / float(KTPageSize))), ivec2(0),
    max(TableSize - ivec2(1), ivec2(0)));

  const uint Entry = texelFetch(uPageTable, PageCoord, int(Mip)).r;
  const uint PhysTileX   = Entry & 0xFFFu;
  const uint PhysTileY   = (Entry >> 12u) & 0xFFFu;
  const uint ResidentMip = (Entry >> 24u) & 0x7Fu;
  const uint bValid      = (Entry >> 31u) & 1u;
  if (bValid == 0u)
  {
    return vec4(1.0);
  }

  const vec2  ResidentTexels = VirtualSize / exp2(float(ResidentMip));
  const vec2  ResidentPos    = VirtualUv * ResidentTexels;
  const ivec2 ResidentPage   = clamp(ivec2(floor(ResidentPos / float(KTPageSize))), ivec2(0),
    max(textureSize(uPageTable, int(ResidentMip)) - ivec2(1), ivec2(0)));
  const vec2  LocalTexel     = ResidentPos - vec2(ResidentPage * KTPageSize);
  const vec2  TileOrigin     = vec2(float(PhysTileX), float(PhysTileY)) * float(KTPhysicalTileSize);
  const vec2  TileTexel      = TileOrigin + vec2(float(KTPageBorder)) + LocalTexel;
  const vec2  AtlasSize      = vec2(textureSize(uPhysicalAtlas, 0));
  const vec2  PhysUV         = (TileTexel + vec2(0.5)) / AtlasSize;
  return texture(uPhysicalAtlas, PhysUV);
}

layout(location = 0) in vec3 vWorldPosition;

layout(location = 0) out vec4 oColor;

void main()
{
  float Height;
  vec3  Normal;
  TerrainNormalAt(uHeightmap, vWorldPosition.xz, Height, Normal);

  uint Mip = uint(max(uTerrain.uTerrainBlendParams.w, 0.0));
  vec4 Sample = TerrainSampleRvtPage(TerrainWorldToUv(vWorldPosition.xz), Mip);

  vec3  Sun = normalize(uTerrain.uTerrainSunDirection.xyz);
  float NdotL = max(dot(Normal, Sun), 0.0);
  float Luminance = (0.35 + 0.65 * NdotL) + (1.0 - clamp(Sample.a, 0.0, 1.0)) * 0.05;

  oColor = vec4(Sample.rgb * Luminance, 1.0);
}
)GLSL";
	return Source;
}

/// @brief The RVT bake kernel: one physical tile of the terrain surface, border included.
///
/// Contract, straight from `IVirtualTextureBakeProvider`:
///   - the destination is `TileSizeWithBorder x TileSizeWithBorder` (`136 x 136`) at `DstOffset`;
///   - the inner `128 x 128` is the page's real content, the 4 px border REPLICATES the edge texels (done by
///     clamping the local coordinate), which is what keeps a hardware bilinear tap across a page seam from
///     bleeding the neighbour's colour in;
///   - `PageX / PageY / MipLevel` name the virtual page, so the kernel derives the world rectangle itself.
///
/// Push constants (32 B): `uPage = (PageX, PageY, MipLevel, VirtualResolution)`,
/// `uTarget = (DstX, DstY, TileSize, Border)`. The world size and the whole layer stack come from the
/// terrain frame block at `binding = 0`, i.e. from the SAME data the direct-draw path shades with.
[[nodiscard]] inline std::string BuildBakeGlsl()
{
	return BuildTerrainGlsl(R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uHeightmap;
layout(set = 0, binding = 5) uniform sampler2D uSplat0;
layout(set = 0, binding = 6) uniform sampler2D uSplat1;
layout(set = 0, binding = 16, rgba8) uniform image2D uAtlas;

layout(push_constant) uniform TerrainBakePush
{
  ivec4 uPage;   // x = page X, y = page Y, z = mip level, w = virtual resolution (mip 0 texels)
  ivec4 uTarget; // x = destination X, y = destination Y, z = tile size with border, w = border
} uBake;

void main()
{
  ivec2 Local = ivec2(gl_GlobalInvocationID.xy);
  int TileSize = uBake.uTarget.z;
  if (Local.x >= TileSize || Local.y >= TileSize)
  {
    return;
  }

  int Border = max(uBake.uTarget.w, 0);
  int Inner = max(TileSize - 2 * Border, 1);
  // Border replication: clamping the local coordinate into the inner rectangle paints the 4 px guard band
  // with the page's own edge texels, exactly what a seam-free bilinear tap needs.
  ivec2 InnerCoord = clamp(Local - ivec2(Border), ivec2(0), ivec2(Inner - 1));

  float MipScale = exp2(float(uBake.uPage.z));
  float VirtualAtMip = max(float(uBake.uPage.w) / MipScale, 1.0);
  vec2  VirtualTexel = vec2(uBake.uPage.xy * Inner + InnerCoord) + vec2(0.5);
  vec2  Uv = VirtualTexel / VirtualAtMip;
  vec2  WorldXZ = (Uv - vec2(0.5)) * vec2(uTerrain.uTerrainWorldParams.x, uTerrain.uTerrainWorldParams.y);

  float Height;
  vec3  Normal;
  TerrainNormalAt(uHeightmap, WorldXZ, Height, Normal);

  vec4 Splat0;
  vec4 Splat1;
  TerrainSplatAt(uSplat0, uSplat1, WorldXZ, Splat0, Splat1);

  vec4 Effective0;
  vec4 Effective1;
  TerrainEffectiveWeights(Splat0, Splat1, Effective0, Effective1);

  float SlopeBlend = TerrainSlopeBlend(Normal, uTerrain.uTerrainBlendParams.y);
  vec3  SurfacePos = vec3(WorldXZ.x, Height, WorldXZ.y);
  vec3  Albedo = TerrainBlendAlbedo(Effective0, Effective1, SurfacePos, Normal, SlopeBlend);
  float Roughness = TerrainBlendRoughness(Effective0, Effective1);

  // The page stores the SURFACE ALBEDO (an RVT is a diffuse cache) with the roughness folded into alpha so a
  // consumer can still drive a specular lobe from one sample.
  imageStore(uAtlas, uBake.uTarget.xy + Local, vec4(clamp(Albedo, 0.0, 1.0), clamp(Roughness, 0.0, 1.0)));
}
)GLSL");
}

} // namespace Maho::TerrainShaders
