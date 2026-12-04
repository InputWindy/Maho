/// @file
/// @brief The INDEPENDENT terrain mechanism (`ITerrainService`): a GPU CDLOD quadtree with continuous
///        vertex morphing, an eight-layer Height-Lerp + steep-slope triplanar surface, and a native
///        `IVirtualTextureBakeProvider` that bakes those material layers into a virtual-texture atlas.
///
/// The four ideas this header has to get right, and why each one is not negotiable:
///
///   1. **CDLOD cracks are a GEOMETRY problem, never a shading one.** A chunked-LOD terrain cracks because
///      a coarse patch's edge has fewer vertices than its fine neighbour's, so the two edges interpolate
///      different heights. The fix used here (Strugar-style CDLOD) is to MORPH the fine patch's vertices
///      onto the parent lattice as the camera pulls away: `LocalMorphed = mix(Local, snap2(Local), t)`.
///      The per-level range is chosen so that `t == 1` (fully parent-snapped) happens at exactly the same
///      distance at which the parent level takes over, and `t == 0` at exactly the distance at which the
///      children hand over. Both sides of every seam therefore carry IDENTICAL world positions and sample
///      the SAME height texel -- a T-junction is impossible, not merely rare.
///
///   2. **Height-Lerp, not alpha blending.** `EffectiveWeight[i] = max(Splat[i] + HeightBias[i] *
///      HeightContrast[i] - (MaxWeight - BlendDepth), 0)` keeps the winning layer at exactly `BlendDepth`
///      and lets a neighbour contribute only when it is within `BlendDepth` of the winner. Grass therefore
///      shows rock through a seam and a sand bank meets stone on a sharp line, instead of the muddy
///      half-transparent sandwich a normalised `Splat * Color` sum produces.
///
///   3. **Triplanar above the slope threshold.** When `1 - N.y > SlopeThreshold` the UV-space detail is
///      replaced by three `pow(abs(N), sharpness)`-weighted projections, which is what removes the vertical
///      streaking a planar UV mapping produces on a cliff.
///
///   4. **The RVT baker is ONE pure interface.** `GetRvtBakeProvider()` hands out an
///      `IVirtualTextureBakeProvider`; `VirtualTexture.dll` calls it, this DLL never calls back. Without
///      that DLL the terrain still renders through its own direct-draw path, which is the whole point of
///      the independence contract.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` + the header-only
///       `VirtualTexture.Interfaces`. It names no `Water` / `Foliage` / `Atmosphere` / `PostProcess` /
///       `NanoMesh` / `GPUDriven` / `Projects/*` symbol, so `Terrain.dll` imports nothing but
///       `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process with no device at all
///       (the height field, the CDLOD selector and the surface reference are pure value math).
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <VirtualTexture/IVirtualTexture.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Frozen constants and the configuration block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many material layers one terrain surface may stack (`8`, the plan's number).
///
/// Eight is the number that fits TWO `R8G8B8A8_UNorm` splat textures exactly (4 + 4 channels), which is
/// the cheapest layout that keeps the whole layer set inside the fixed Set 0 sampled-texture budget.
inline constexpr std::uint32_t KTerrainMaxMaterialLayers = 8;

/// @brief How many frustum planes `SelectCdlodNodes` consumes (left / right / bottom / top / near / far).
inline constexpr std::uint32_t KTerrainFrustumPlaneCount = 6;

/// @brief Bytes of one GPU patch instance (`FTerrainPatchInstance`).
///
/// Exactly 64 B so a whole patch record travels as ONE push-constant block: the shader needs the world
/// offset, the world scale, the morph window, the height bounds and the UV rect, and nothing else.
inline constexpr std::uint32_t KTerrainPatchInstanceBytes = 64;

/// @brief The ecology layers the generator writes into the splat channels, in CHANNEL order.
///
/// The order is part of the ABI: channel 0 of `Splat0` is Grass, channel 1 Moss, channel 2 Rock, channel 3
/// Flowers, channel 4 of `Splat1` Sand, channel 5 Snow, channel 6 Dirt, channel 7 Gravel.
enum class ETerrainEcologyLayer : std::uint8_t
{
	Grass   = 0,
	Moss    = 1,
	Rock    = 2,
	Flowers = 3,
	Sand    = 4,
	Snow    = 5,
	Dirt    = 6,
	Gravel  = 7,
};

/// @brief How a terrain pass shades its surface.
enum class ETerrainShadingMode : std::uint8_t
{
	/// @brief **Direct draw**: samples `Heightmap (R32_SFloat)` + the two `R8G8B8A8_UNorm` splat maps and
	///        evaluates the Height-Lerp + triplanar model in the pixel stage. No add-on plugin needed.
	DirectDraw = 0,

	/// @brief **RVT accelerated**: samples ONE physical atlas texel through the virtual page table, which
	///        the terrain's own bake provider produced. Requires `VirtualTexture.dll` at RUN time only.
	RvtAtlas = 1,
};

/// @brief Human-readable shading-mode name (`"DirectDraw"` / `"RvtAtlas"`).
[[nodiscard]] constexpr const char* ToString(ETerrainShadingMode Mode) noexcept
{
	switch (Mode)
	{
	case ETerrainShadingMode::DirectDraw: return "DirectDraw";
	case ETerrainShadingMode::RvtAtlas:   return "RvtAtlas";
	}
	return "Unknown";
}

/// @brief Everything the height field, the CDLOD cut and the surface model are configured with.
///
/// The defaults are the plan's fantasy defaults: a 2 km square of mountains lifted by up to 300 m, a
/// 257 x 257 height field, six LOD levels of 16 x 16-cell patches and a morph window that starts at 70 %
/// of each level's range.
struct FTerrainConfig
{
	/// @brief World extent along X, in metres (the terrain is centred on the origin).
	float WorldSizeX = 2048.0f;

	/// @brief World extent along Z, in metres.
	float WorldSizeZ = 2048.0f;

	/// @brief Vertical extent: the generated height field is rescaled into `[0, HeightScale]`.
	float HeightScale = 300.0f;

	/// @brief Height-field texels per axis (`257` / `513` / `1025`; clamped to `[17, 2049]`).
	std::uint32_t HeightmapResolution = 257;

	/// @brief How many quadtree levels the CDLOD cut may use (clamped to `[1, 16]`).
	std::uint32_t LodLevels = 6;

	/// @brief Cells per patch edge; `16` gives a `16 x 16`-cell patch = 512 triangles.
	std::uint32_t PatchGridSize = 16;

	/// @brief Where a level's vertex morph STARTS, as a fraction of its range (`0.7` == the last 30 %).
	///
	/// A ratio of `1.0` disables morphing (and reintroduces the classic LOD pop); `0.7` starts the snap
	/// late enough that the near field keeps full detail and early enough that the hand-over is smooth.
	float MorphStartRatio = 0.7f;

	/// @brief `MorphEnd[Level] = NodeSize[Level] * LodSplitRatio`; the split radius is half of that.
	///
	/// The factor 2.0 means "a node is used until it is twice its own edge length away", which puts the
	/// projection's screen-space error at a roughly constant number of pixels for a 60-degree FOV.
	float LodSplitRatio = 2.0f;

	/// @brief Height-Lerp blend depth: the band (in splat-weight units) a neighbour may bleed into.
	float BlendDepth = 0.15f;

	/// @brief `1 - N.y` above which the triplanar projection starts replacing the planar one.
	float SlopeThreshold = 0.35f;

	/// @brief `pow(abs(N), Sharpness)` exponent of the triplanar weights (`4.0` is the industrial default).
	float TriplanarSharpness = 4.0f;

	/// @brief Vertical padding added to a node's AABB before the frustum test (metres).
	float CullBoundsPadding = 8.0f;

	/// @brief Virtual resolution the RVT the bake provider fills must be registered with.
	///
	/// Must be a multiple of `KVTPageSize` (128). `1024` gives an 8 x 8 page grid of 128-texel pages, i.e.
	/// a 2 m/texel footprint over a 2 km world -- a legitimate terrain RVT, and small enough that the
	/// whole chain is verifiable in a few frames.
	std::uint32_t RvtVirtualResolution = 1024;

	/// @brief Colour format the terrain pipelines are built for (must match the target the consumer draws to).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;

	/// @brief Depth format the terrain pipelines are built for (`Reverse-Z`: near == 1.0, far == 0.0).
	ERHIFormat DepthFormat = ERHIFormat::D32_SFloat;

	/// @brief Deterministic seed of the height generator (same seed == bit-identical height field).
	std::uint32_t RngSeed = 0x5EED1234u;
};

/// @brief One stackable surface layer (`8` of them are live at a time).
///
/// `HeightBias` / `HeightContrast` are the Height-Lerp terms, `TilingScale` is the detail frequency in
/// cycles per metre, `SlopeTriplanarStrength` is how much of the triplanar detail replaces the planar one
/// when the surface turns into a cliff. The two `Bindless*Slot` fields are the LAYER's material handle for
/// a future bindless PBR path (they are `KInvalidBindlessIndex` while the layer only carries its tint).
struct FTerrainMaterialLayer
{
	/// @brief Linear base colour of the layer.
	FVec3 BaseColor{ 0.25f, 0.40f, 0.18f };

	/// @brief Dielectric roughness the layer contributes to the surface.
	float Roughness = 0.85f;

	/// @brief Height-Lerp bias: lifts this layer above its neighbours in the blend.
	float HeightBias = 0.0f;

	/// @brief Height-Lerp contrast: scales the bias's influence (`0` == the layer never wins on bias alone).
	float HeightContrast = 1.0f;

	/// @brief Detail tiling in cycles per metre (`0.15` == a 6.7 m feature).
	float TilingScale = 0.15f;

	/// @brief How strongly the triplanar projection replaces the planar one on a cliff (`0 .. 1`).
	float SlopeTriplanarStrength = 0.7f;

	/// @brief Bindless albedo slot of the layer's material, or `KInvalidBindlessIndex`.
	std::uint32_t BindlessAlbedoSlot = KInvalidBindlessIndex;

	/// @brief Bindless normal slot of the layer's material, or `KInvalidBindlessIndex`.
	std::uint32_t BindlessNormalSlot = KInvalidBindlessIndex;
};

/// @brief The eight default fantasy-ecology layers, in `ETerrainEcologyLayer` order.
[[nodiscard]] inline std::array<FTerrainMaterialLayer, KTerrainMaxMaterialLayers>
MakeDefaultTerrainLayers() noexcept
{
	std::array<FTerrainMaterialLayer, KTerrainMaxMaterialLayers> Layers{};

	// 0 Grass: the flat, low, sunlit ground. Wins on height bias, so a grass/rock seam stays green right
	//   up to the break of the slope.
	Layers[0].BaseColor = FVec3{ 0.22f, 0.42f, 0.15f };
	Layers[0].Roughness = 0.90f;
	Layers[0].HeightBias = 0.055f;
	Layers[0].HeightContrast = 1.0f;
	Layers[0].TilingScale = 0.35f;
	Layers[0].SlopeTriplanarStrength = 0.35f;

	// 1 Moss: the damp valley floor, slightly darker and much rougher than grass.
	Layers[1].BaseColor = FVec3{ 0.14f, 0.28f, 0.11f };
	Layers[1].Roughness = 0.96f;
	Layers[1].HeightBias = 0.030f;
	Layers[1].HeightContrast = 1.0f;
	Layers[1].TilingScale = 0.55f;
	Layers[1].SlopeTriplanarStrength = 0.25f;

	// 2 Rock: the cliff. It does NOT win on bias (a slope generates its weight), and it is the layer whose
	//   triplanar strength is high, because a cliff is exactly where planar UVs stretch.
	Layers[2].BaseColor = FVec3{ 0.42f, 0.39f, 0.35f };
	Layers[2].Roughness = 0.72f;
	Layers[2].HeightBias = 0.075f;
	Layers[2].HeightContrast = 1.0f;
	Layers[2].TilingScale = 0.22f;
	Layers[2].SlopeTriplanarStrength = 0.95f;

	// 3 Flowers: the fantasy note -- a pink-violet wash in patches on the mid grass slopes.
	Layers[3].BaseColor = FVec3{ 0.72f, 0.42f, 0.66f };
	Layers[3].Roughness = 0.80f;
	Layers[3].HeightBias = 0.020f;
	Layers[3].HeightContrast = 1.0f;
	Layers[3].TilingScale = 0.65f;
	Layers[3].SlopeTriplanarStrength = 0.20f;

	// 4 Sand: the river bank / lowland sediment.
	Layers[4].BaseColor = FVec3{ 0.76f, 0.68f, 0.45f };
	Layers[4].Roughness = 0.88f;
	Layers[4].HeightBias = 0.045f;
	Layers[4].HeightContrast = 1.0f;
	Layers[4].TilingScale = 0.40f;
	Layers[4].SlopeTriplanarStrength = 0.30f;

	// 5 Snow: the high caps, and only where the surface is not too steep to hold it.
	Layers[5].BaseColor = FVec3{ 0.92f, 0.94f, 0.97f };
	Layers[5].Roughness = 0.55f;
	Layers[5].HeightBias = 0.090f;
	Layers[5].HeightContrast = 1.0f;
	Layers[5].TilingScale = 0.30f;
	Layers[5].SlopeTriplanarStrength = 0.45f;

	// 6 Dirt: the erosion scars between grass and rock.
	Layers[6].BaseColor = FVec3{ 0.34f, 0.25f, 0.17f };
	Layers[6].Roughness = 0.92f;
	Layers[6].HeightBias = 0.040f;
	Layers[6].HeightContrast = 1.0f;
	Layers[6].TilingScale = 0.45f;
	Layers[6].SlopeTriplanarStrength = 0.55f;

	// 7 Gravel: the river bed / scree.
	Layers[7].BaseColor = FVec3{ 0.48f, 0.46f, 0.42f };
	Layers[7].Roughness = 0.78f;
	Layers[7].HeightBias = 0.035f;
	Layers[7].HeightContrast = 1.0f;
	Layers[7].TilingScale = 0.50f;
	Layers[7].SlopeTriplanarStrength = 0.60f;

	return Layers;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The GPU-facing value types (frozen layouts: static_assert'ed in the .cpp AND mirrored in GLSL)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One selected CDLOD patch, as the vertex stage consumes it (`64 B`, one push-constant block).
///
/// Field order is chosen so the std430 push-constant offsets of the GLSL mirror are exactly the C++
/// offsets: the `vec4` comes first (offset 0), then everything 4-byte aligned, with the trailing `vec2`
/// at 48 (8-byte aligned). `static_assert(sizeof == 64)` pins it.
struct FTerrainPatchInstance
{
	/// @brief `(MinU, MinV, MaxU, MaxV)` of the patch inside the height-field UV space.
	FVec4 UvRect{ 0.0f, 0.0f, 1.0f, 1.0f };

	/// @brief World XZ of the patch's MINIMUM corner (the quad's origin).
	FVec2 WorldOffset{ 0.0f, 0.0f };

	/// @brief Patch edge length in metres.
	float ScaleXZ = 0.0f;

	/// @brief Distance (metres) where the vertex morph starts for this patch.
	float MorphStart = 0.0f;

	/// @brief Distance (metres) where the vertex morph reaches the parent lattice (`t == 1`).
	float MorphEnd = 0.0f;

	/// @brief Lowest height of the patch's covered texels (metres).
	float MinHeight = 0.0f;

	/// @brief Highest height of the patch's covered texels (metres) -- the AABB's top.
	float MaxHeight = 0.0f;

	/// @brief Quadtree level (`0` == the root, `LodLevels - 1` == the finest).
	std::uint32_t LodLevel = 0;

	/// @brief World XZ of the patch's centre (diagnostics / selection bookkeeping).
	FVec2 WorldCenter{ 0.0f, 0.0f };

	/// @brief Radius of the patch's bounding sphere (metres).
	float BoundingRadius = 0.0f;

	/// @brief Reserved flags (`bit 0` == "the patch's morph reaches the parent lattice inside its own
	///        footprint", i.e. the LOD hand-over is visible in its shading). Zero today; the field keeps
	///        the record 64 B without padding.
	std::uint32_t Flags = 0;
};

static_assert(sizeof(FTerrainPatchInstance) == KTerrainPatchInstanceBytes,
	"a CDLOD patch record must be exactly 64 bytes (one push-constant block, no padding)");
static_assert(offsetof(FTerrainPatchInstance, UvRect) == 0 && offsetof(FTerrainPatchInstance, WorldOffset) == 16
		&& offsetof(FTerrainPatchInstance, ScaleXZ) == 24 && offsetof(FTerrainPatchInstance, MorphEnd) == 32
		&& offsetof(FTerrainPatchInstance, LodLevel) == 44
		&& offsetof(FTerrainPatchInstance, WorldCenter) == 48
		&& offsetof(FTerrainPatchInstance, BoundingRadius) == 56,
	"the GLSL push-constant mirror declares these exact std430 offsets");

/// @brief What `EvaluateTerrainSurfaceCpu` answers for one world position.
///
/// The `EffectiveWeights` array is the Height-Lerp output AFTER normalisation, so a caller can assert on
/// the sharpness of a material boundary instead of only on the final colour.
struct FTerrainSurfaceSample
{
	/// @brief Height at the sample (metres).
	float Height = 0.0f;

	/// @brief Unit surface normal from the height field's central differences.
	FVec3 Normal{ 0.0f, 1.0f, 0.0f };

	/// @brief The blended, detail-modulated linear albedo.
	FVec3 Albedo{ 0.0f, 0.0f, 0.0f };

	/// @brief The blended dielectric roughness.
	float Roughness = 1.0f;

	/// @brief Normalised Height-Lerp weights, one per layer (sums to 1).
	std::array<float, KTerrainMaxMaterialLayers> EffectiveWeights{};

	/// @brief The eight raw splat weights the blend started from (sums to ~1 by construction).
	std::array<float, KTerrainMaxMaterialLayers> SplatWeights{};

	/// @brief `pow(abs(N), sharpness)` normalised triplanar weights (`x` == the YZ projection,
	///        `y` == the XZ projection, `z` == the XY projection).
	FVec3 TriplanarWeights{ 0.0f, 1.0f, 0.0f };

	/// @brief How much of the triplanar projection replaced the planar one (`0` flat .. `1` cliff).
	float SlopeBlend = 0.0f;

	/// @brief `true` when `1 - N.y > SlopeThreshold`, i.e. the surface is on the triplanar path.
	bool bTriplanar = false;
};

/// @brief One per-frame GPU uniform block: `mat4 + 5 vec4 + 8 * (3 vec4) + vec4` == 544 B.
///
/// The layout is std140-compatible field for field, which is why the GLSL mirror in `KTerrainSurfaceGlsl`
/// can name the same members in the same order.
struct FTerrainGpuLayer
{
	/// @brief `rgb` == linear base colour, `a` == roughness.
	FVec4 AlbedoRoughness{ 0.0f, 0.0f, 0.0f, 1.0f };

	/// @brief `x` == HeightBias, `y` == HeightContrast, `z` == TilingScale, `w` == SlopeTriplanarStrength.
	FVec4 HeightParams{ 0.0f, 1.0f, 0.15f, 0.5f };

	/// @brief `x` == BindlessAlbedoSlot, `y` == BindlessNormalSlot, `zw` reserved.
	FVec4 Slots{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FTerrainGpuLayer) == 48, "a std140 layer row is three vec4 == 48 bytes");

/// @brief The whole terrain frame block (`544 B`).
struct FTerrainGpuFrame
{
	FMat4 ViewProj;
	FVec4 CameraPosition;   ///< `xyz` == eye position, `w` unused.
	FVec4 SunDirection;     ///< `xyz` == unit vector TOWARDS the sun, `w` == intensity.
	FVec4 WorldParams;      ///< `x` == WorldSizeX, `y` == WorldSizeZ, `z` == 1/WorldSizeX, `w` == 1/WorldSizeZ.
	FVec4 BlendParams;      ///< `x` == BlendDepth, `y` == SlopeThreshold, `z` == TriplanarSharpness, `w` == RVT mip.
	FVec4 RvtParams;        ///< `x` == VtId, `y` == feedback capacity, `z` == splat resolution, `w` unused.
	std::array<FTerrainGpuLayer, KTerrainMaxMaterialLayers> Layers{};
	/// @brief `x` == live layer count, `y` == height-field resolution, `z` == 1/resolution, `w` == patch grid size.
	FVec4 LayerParams;
};

static_assert(sizeof(FTerrainGpuFrame) == 544,
	"the terrain frame block is mat4 + 5 vec4 + 8 layers * 48 + vec4 = 544 bytes");

/// @brief How many CSM cascades a shadow atlas holds (a `2 x 2` tile grid, matching `Atmosphere`).
inline constexpr std::uint32_t KTerrainMaxCascades = 4u;

/// @brief The OPTIONAL cascade-shadow block a shadowed terrain pass uploads (`set 0, binding 1`).
///
/// It is a SEPARATE uniform block on purpose: `FTerrainGpuFrame` is a frozen 544 B ABI (the RVT baker and
/// every consumer stage index it, and a `static_assert` pins the size), so growing it would break every
/// existing user. A shadowed pass therefore binds this second block at `binding = 1` and the atlas
/// `sampler2D` at `binding = 7`, which is why the NO-SHADOW pipeline keeps its exact three-slot layout and
/// `P4.4`'s GPU-vs-CPU pixel comparison stays bit-identical.
///
/// The atlas is a `2 x 2` tile grid of four cascades (matching `Atmosphere`'s `AtmosphereShadowAtlasUv`), and
/// the depth convention is the STANDARD `[0, 1]` one the caster's `LessOrEqual` pipeline writes: a receiver
/// is lit when `Ndc.z <= Stored`.
struct FTerrainShadowBlock
{
	/// @brief World -> light clip per cascade.
	FMat4 ViewProj[KTerrainMaxCascades]{};

	/// @brief `x` = the cascade's far view distance (metres); `yzw` reserved.
	FVec4 Splits[KTerrainMaxCascades]{};

	/// @brief `x` = live cascade count, `y` = shadow strength, `z` = ambient floor, `w` = reserved.
	FVec4 Params{};
};

static_assert(sizeof(FTerrainShadowBlock) == 336,
	"the terrain shadow block is 4 mat4 + 4 vec4 + vec4 = 336 bytes (std140)");
static_assert(KTerrainMaxCascades == 4u,
	"the shadow atlas is a 2x2 tile grid: the plugin addresses the quadrants as (c % 2, c / 2)");

/// @brief Live counters; every field is an observable a regression can assert on.
struct FTerrainStats
{
	/// @brief Patches the last `SelectCdlodNodes` emitted.
	std::uint32_t SelectedPatchCount = 0;

	/// @brief Distinct LOD levels the last cut used.
	std::uint32_t SelectedLodLevels = 0;

	/// @brief Patches the last `RecordTerrainPass` actually drew.
	std::uint32_t DrawnPatchCount = 0;

	/// @brief Triangles the last `RecordTerrainPass` submitted (`DrawnPatchCount * GridSize^2 * 2`).
	std::uint64_t DrawnTriangleCount = 0;

	/// @brief Total CDLOD selections performed (CPU-side cuts).
	std::uint64_t CdlodSelections = 0;

	/// @brief Total PBR terrain passes recorded.
	std::uint64_t TerrainPasses = 0;

	/// @brief Total `PositionOnly` Reverse-Z depth / CSM passes recorded.
	std::uint64_t DepthPasses = 0;

	/// @brief Total RVT pages this terrain's provider baked (`> 0` proves the bake path ran).
	std::uint64_t RvtBakedPages = 0;

	/// @brief Total `Initialize` calls that produced a live GPU half.
	std::uint64_t GpuInitializations = 0;

	/// @brief Frontier nodes the LAST cut's capacity could not hold (`0` in every normal frame).
	///
	/// The one silent failure mode of a CDLOD cut: when the node buffer fills before the quadtree frontier
	/// is exhausted, the remaining patches are simply not emitted, which reads as a HOLE in the terrain.
	/// Publishing the count is what turns "the ground disappeared out there" from a mystery into a number.
	std::uint32_t DroppedPatchCount = 0;

	/// @brief Total patches dropped by a full node buffer since `Initialize` (monotone; `0` = healthy).
	std::uint64_t DroppedPatchTotal = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Pure CPU reference helpers (the SAME expression tree as the GLSL -- the Sandbox grades them)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `a + (b - a) * t`, written in the order the GLSL `mix` expands to.
///
/// Load-bearing for CPU/GPU agreement: `a * (1 - t) + b * t` is algebraically the same and numerically
/// DIFFERENT, and a 257-texel height field amplified to 300 m turns that difference into visible metres.
[[nodiscard]] inline float TerrainMix(float A, float B, float T) noexcept
{
	return A + (B - A) * T;
}

/// @brief The deterministic detail modulation both the CPU reference and the shader evaluate.
///
/// Two sines, no texture, no hash lattice: the same 40 bytes of arithmetic on both sides, so the RVT bake
/// can be compared against the CPU reference texel by texel instead of "looks about right".
[[nodiscard]] inline float TerrainDetailSample(FVec2 Coord) noexcept
{
	const float A = std::sin(Coord.X * 0.83f + Coord.Y * 1.27f);
	const float B = std::sin(Coord.X * 2.41f - Coord.Y * 1.73f + 1.7f);
	return 0.86f + 0.09f * A + 0.05f * B;
}

/// @brief `MorphEnd[Level]` for a level of the quadtree, in metres.
///
/// A level-`L` node has an edge of `RootSize / 2^L`; its morph completes (and its parent takes over) at
/// `edge * LodSplitRatio`.
[[nodiscard]] inline float TerrainLevelMorphEnd(const FTerrainConfig& Config, std::uint32_t Level) noexcept
{
	const float RootSize = (Config.WorldSizeX > Config.WorldSizeZ) ? Config.WorldSizeX : Config.WorldSizeZ;
	const float Scale = 1.0f / static_cast<float>(1u << (Level & 31u));
	return RootSize * Config.LodSplitRatio * Scale;
}

/// @brief `MorphStart[Level]` for a level of the quadtree, in metres.
[[nodiscard]] inline float TerrainLevelMorphStart(const FTerrainConfig& Config, std::uint32_t Level) noexcept
{
	const float Ratio = (Config.MorphStartRatio > 0.0f)
		? ((Config.MorphStartRatio < 1.0f) ? Config.MorphStartRatio : 1.0f)
		: 0.0f;
	return TerrainLevelMorphEnd(Config, Level) * Ratio;
}

/// @brief How far (metres) a level-`L` node may be from the camera before it is subdivided.
///
/// Exactly `MorphEnd[Level + 1]`: the distance at which the CHILDREN complete their own morph. That single
/// equality is what makes the hand-over crack-free in both directions.
[[nodiscard]] inline float TerrainLevelSplitRadius(const FTerrainConfig& Config, std::uint32_t Level) noexcept
{
	return TerrainLevelMorphEnd(Config, Level + 1u);
}

/// @brief The continuous morph factor for one vertex at `Distance` metres, inside `[0, 1]`.
[[nodiscard]] inline float TerrainMorphFactor(float Distance, float MorphStart, float MorphEnd) noexcept
{
	const float Range = MorphEnd - MorphStart;
	if (!(Range > 1.0e-4f))
	{
		return 0.0f;
	}
	const float T = (Distance - MorphStart) / Range;
	return (T > 0.0f) ? ((T < 1.0f) ? T : 1.0f) : 0.0f;
}

/// @brief Snaps one local grid coordinate towards the PARENT lattice (the even grid points).
///
/// `mix(Local, floor(Local * 0.5 + 0.5) * 2, Factor)`: at `Factor == 1` every vertex sits on an even
/// lattice point, which is exactly where the parent patch's vertices are.
[[nodiscard]] inline float TerrainMorphLocalCoordinate(float Local, float Factor) noexcept
{
	const float Snapped = std::floor(Local * 0.5f + 0.5f) * 2.0f;
	return TerrainMix(Local, Snapped, Factor);
}

/// @brief `pow(abs(N), sharpness)` normalised triplanar weights (`x` == YZ, `y` == XZ, `z` == XY).
[[nodiscard]] inline FVec3 TerrainTriplanarWeights(FVec3 Normal, float Sharpness) noexcept
{
	const float Exponent = (Sharpness > 0.0f) ? Sharpness : 1.0f;
	const FVec3 Abs{ std::fabs(Normal.X), std::fabs(Normal.Y), std::fabs(Normal.Z) };
	FVec3 Weights{ std::pow(Abs.X, Exponent), std::pow(Abs.Y, Exponent), std::pow(Abs.Z, Exponent) };
	const float Sum = Weights.X + Weights.Y + Weights.Z;
	if (!(Sum > 1.0e-6f))
	{
		return FVec3{ 0.0f, 1.0f, 0.0f };
	}
	const float Inv = 1.0f / Sum;
	Weights.X *= Inv;
	Weights.Y *= Inv;
	Weights.Z *= Inv;
	return Weights;
}

/// @brief How much of the triplanar projection replaces the planar one (`0` flat .. `1` full cliff).
[[nodiscard]] inline float TerrainSlopeBlend(FVec3 Normal, float SlopeThreshold) noexcept
{
	const float Threshold = (SlopeThreshold > 0.0f) ? ((SlopeThreshold < 0.999f) ? SlopeThreshold : 0.999f)
												   : 0.0f;
	const float Denominator = (1.0f - Threshold > 1.0e-4f) ? (1.0f - Threshold) : 1.0e-4f;
	const float T = (1.0f - Normal.Y - Threshold) / Denominator;
	return (T > 0.0f) ? ((T < 1.0f) ? T : 1.0f) : 0.0f;
}

/// @brief The industrial Height-Lerp weights, given the eight raw splat weights and the layer stack.
///
/// `EffectiveWeight[i] = max(Splat[i] + HeightBias[i] * HeightContrast[i] - (MaxWeight - BlendDepth), 0)`,
/// then normalised. The winner keeps exactly `BlendDepth`, so the transition band is a fixed, tunable
/// width instead of "whatever the alpha happened to be".
/// @return `false` when the stack is empty (the outputs are then left untouched).
[[nodiscard]] inline bool TerrainHeightLerpWeights(
	std::span<const FTerrainMaterialLayer> Layers, std::span<const float> SplatWeights, float BlendDepth,
	std::span<float> OutWeights) noexcept
{
	const std::size_t LayerCount =
		(Layers.size() < KTerrainMaxMaterialLayers) ? Layers.size() : KTerrainMaxMaterialLayers;
	if (LayerCount == 0u || SplatWeights.size() < LayerCount || OutWeights.size() < LayerCount)
	{
		return false;
	}

	float MaxWeight = -1.0e30f;
	for (std::size_t Index = 0; Index < LayerCount; ++Index)
	{
		const float Biased = SplatWeights[Index]
			+ Layers[Index].HeightBias * Layers[Index].HeightContrast;
		if (Biased > MaxWeight)
		{
			MaxWeight = Biased;
		}
	}

	const float FloorValue = MaxWeight - BlendDepth;
	float       Sum = 0.0f;
	std::size_t Winner = 0u;
	float       WinnerWeight = -1.0f;
	for (std::size_t Index = 0; Index < LayerCount; ++Index)
	{
		const float Biased = SplatWeights[Index]
			+ Layers[Index].HeightBias * Layers[Index].HeightContrast;
		const float Effective = Biased - FloorValue;
		const float Clamped = (Effective > 0.0f) ? Effective : 0.0f;
		OutWeights[Index] = Clamped;
		Sum += Clamped;
		if (SplatWeights[Index] > WinnerWeight)
		{
			WinnerWeight = SplatWeights[Index];
			Winner = Index;
		}
	}

	if (Sum > 1.0e-6f)
	{
		const float Inv = 1.0f / Sum;
		for (std::size_t Index = 0; Index < LayerCount; ++Index)
		{
			OutWeights[Index] *= Inv;
		}
	}
	else
	{
		// Degenerate stack (every bias cancelled every weight): the dominant layer owns the surface. A
		// silent division by zero here would paint the whole terrain black.
		for (std::size_t Index = 0; Index < LayerCount; ++Index)
		{
			OutWeights[Index] = 0.0f;
		}
		OutWeights[Winner] = 1.0f;
	}
	for (std::size_t Index = LayerCount; Index < OutWeights.size(); ++Index)
	{
		OutWeights[Index] = 0.0f;
	}
	return true;
}

/// @brief Extracts the six frustum planes of a `ViewProj` matrix as `(normal.xyz, d)`.
///
/// Inside test: `dot(normal, Point) + d >= 0`. Order: left, right, bottom, top, near, far -- matching the
/// `Reverse-Z` clip volume (`0 <= z_clip <= w`, so the NEAR plane is `z_clip >= 0`).
inline void TerrainExtractFrustumPlanes(const FMat4& ViewProj, std::span<FVec4> OutPlanes) noexcept
{
	if (OutPlanes.size() < KTerrainFrustumPlaneCount)
	{
		return;
	}
	const auto Row = [&ViewProj](int Index) noexcept
	{
		return FVec4{ ViewProj.At(0, Index), ViewProj.At(1, Index), ViewProj.At(2, Index),
			ViewProj.At(3, Index) };
	};

	const FVec4 R0 = Row(0);
	const FVec4 R1 = Row(1);
	const FVec4 R2 = Row(2);
	const FVec4 R3 = Row(3);

	// `Plane[Index] = (R0 + R3, ...)` in the classic Gribb/Hartmann formulation, adapted to Vulkan's
	// `0 <= z <= w` clip volume: near == R2 (not R3 + R2), far == R3 - R2.
	OutPlanes[0] = FVec4{ R0.X + R3.X, R0.Y + R3.Y, R0.Z + R3.Z, R0.W + R3.W }; // left  ( x >= -w )
	OutPlanes[1] = FVec4{ R3.X - R0.X, R3.Y - R0.Y, R3.Z - R0.Z, R3.W - R0.W }; // right ( x <=  w )
	OutPlanes[2] = FVec4{ R1.X + R3.X, R1.Y + R3.Y, R1.Z + R3.Z, R1.W + R3.W }; // bottom( y >= -w )
	OutPlanes[3] = FVec4{ R3.X - R1.X, R3.Y - R1.Y, R3.Z - R1.Z, R3.W - R1.W }; // top   ( y <=  w )
	OutPlanes[4] = FVec4{ R2.X, R2.Y, R2.Z, R2.W };                            // near  ( z >=  0 )
	OutPlanes[5] = FVec4{ R3.X - R2.X, R3.Y - R2.Y, R3.Z - R2.Z, R3.W - R2.W }; // far   ( z <=  w )

	for (std::uint32_t Index = 0; Index < KTerrainFrustumPlaneCount; ++Index)
	{
		FVec4& Plane = OutPlanes[Index];
		const float Length = std::sqrt(Plane.X * Plane.X + Plane.Y * Plane.Y + Plane.Z * Plane.Z);
		if (Length > 1.0e-6f)
		{
			const float Inv = 1.0f / Length;
			Plane.X *= Inv;
			Plane.Y *= Inv;
			Plane.Z *= Inv;
			Plane.W *= Inv;
		}
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The GPU pass descriptions
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One PBR terrain pass into a colour + depth target pair.
///
/// The caller owns the targets' states on entry; the pass leaves them in `ColorAttachment` /
/// `DepthStencilAttachment` (the values every later pass expects), so a readback only has to transition
/// the colour target to `TransferSrc` afterwards.
struct FTerrainDrawDesc
{
	FMat4 ViewProj;
	FVec3 CameraPos{ 0.0f, 0.0f, 0.0f };
	/// @brief Unit vector TOWARDS the sun.
	FVec3 SunDirection{ 0.35f, 0.80f, 0.25f };

	FRHITextureHandle ColorTarget{};
	FRHITextureHandle DepthTarget{};
	FRHIExtent2D      Extent{ 0, 0 };

	/// @brief Colour the target is cleared to (`Reverse-Z` depth is always cleared to `ClearDepth`).
	FRHIClearColor ClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };
	/// @brief Reverse-Z clear: `0.0` == the far plane (the whole point of the contract).
	float ClearDepth = 0.0f;

	bool bClearColor = true;
	bool bClearDepth = true;

	/// @brief `DirectDraw` (samples the height + splat maps) or `RvtAtlas` (samples the baked page).
	ETerrainShadingMode Mode = ETerrainShadingMode::DirectDraw;

	/// @brief The RVT physical atlas (`RvtAtlas` mode; `VirtualTexture` owns it).
	FRHITextureHandle RvtPhysicalAtlas{};
	/// @brief The RVT page table (`RvtAtlas` mode).
	FRHITextureHandle RvtPageTable{};
	/// @brief The registered virtual-texture id (`RvtAtlas` mode; the shader packs it into its request).
	std::uint32_t RvtId = KInvalidVirtualTextureId;
	/// @brief Mip the RVT sample asks for (`0` == the finest page).
	std::uint32_t RvtMipLevel = 0;
	/// @brief Feedback-ring capacity the shader may append to (`KVTMaxFeedbackRequests`).
	std::uint32_t RvtFeedbackCapacity = KVTMaxFeedbackRequests;

	/// @brief State the colour target is in on entry.
	ERHITextureState ColorCurrentState = ERHITextureState::Undefined;
	/// @brief State the depth target is in on entry.
	ERHITextureState DepthCurrentState = ERHITextureState::Undefined;

	/// @brief Culls back faces (`false` == "draw both sides", the terrain default: a cliff shadow pass
	///        must not lose its far wall).
	bool bCullBackFaces = false;

	// ── APPENDED ABI: the OPTIONAL 4-cascade shadow input (all defaults keep `P4.4` unchanged) ────────

	/// @brief The cascade shadow atlas (`2 x 2` tiles of one image). Invalid == unshadowed.
	FRHITextureHandle ShadowAtlas{};

	/// @brief World -> light clip per cascade (only `ShadowCascadeCount` entries are read).
	FMat4 ShadowViewProj[KTerrainMaxCascades]{};

	/// @brief `x` = each cascade's far view distance (metres), matching `Atmosphere`'s split ladder.
	FVec4 ShadowSplits[KTerrainMaxCascades]{};

	/// @brief How many cascades are live. `0` selects the EXISTING unshadowed pipeline, byte for byte.
	std::uint32_t ShadowCascadeCount = 0u;

	/// @brief `0..1` multiplier on the shadow term (`1` = trust the atlas fully).
	float ShadowStrength = 1.0f;

	/// @brief The ambient floor a fully shadowed slope keeps (`0` = only the direct term is shaded).
	///
	/// A shadowed meadow still receives the sky's hemisphere light, so `0` would read as a black hole. The
	/// shadow variant uses `Ambient + (1 - Ambient) * NdotL * Shadow` and this value IS that ambient floor;
	/// the default `0.14` is what makes a cast shadow read as a real, deep, blue-ish shadow instead of a
	/// slightly darker patch (the old 0.35 floor flattened every ridge into the same value).
	float ShadowAmbient = 0.14f;
};

/// @brief One `PositionOnly` Reverse-Z depth pass (depth pre-pass or a CSM cascade).
struct FTerrainDepthPassDesc
{
	FMat4 ViewProj;
	FVec3 CameraPos{ 0.0f, 0.0f, 0.0f };

	FRHITextureHandle DepthTarget{};
	FRHIExtent2D      Extent{ 0, 0 };

	/// @brief Reverse-Z clear (`0.0` far / `1.0` near).
	float ClearDepth = 0.0f;
	bool  bClearDepth = true;

	/// @brief State the depth target is in on entry.
	ERHITextureState DepthCurrentState = ERHITextureState::Undefined;

	/// @brief Bakes the terrain's fixed CSM depth bias (constant `1.5`, slope `2.25`) into the pipeline.
	///
	/// The value is a PIPELINE state, so it is a boolean here and two constants in the plugin: a pass cannot
	/// change a bias mid-frame without a new PSO, and pretending otherwise would be a lie.
	bool bDepthBias = false;

	/// @brief Depth test the pass needs.
	///
	/// `Greater` is the Reverse-Z contract (clear `0.0`, near == 1.0). `LessOrEqual` exists for a consumer
	/// that feeds a STANDARD `[0, 1]` orthographic light matrix (a classic CSM cascade), where the depth
	/// clear must then be `1.0`.
	ERHICompareOp DepthCompareOp = ERHICompareOp::Greater;

	bool bCullBackFaces = false;

	// ── APPENDED ABI: the OPTIONAL sub-viewport of the depth target ──────────────────────────────
	//
	// Four cascades live in the four `1024 x 1024` quadrants of ONE `2048 x 2048` atlas. A pass that wrote
	// the whole texture per cascade would CLEAR the three tiles the previous cascades had just filled, so
	// the render area stays the WHOLE texture (`bClearDepth == false` then preserves them) while the
	// rasteriser is scissored to this quadrant.
	//
	// ALL FOUR ZERO == the whole target, which is exactly the pre-existing behaviour.

	/// @brief Left edge of the sub-viewport (pixels, `0` == the target's left edge).
	std::uint32_t ViewportX = 0u;
	/// @brief Top edge of the sub-viewport (pixels).
	std::uint32_t ViewportY = 0u;
	/// @brief Width of the sub-viewport (`0` == the whole target).
	std::uint32_t ViewportWidth = 0u;
	/// @brief Height of the sub-viewport (`0` == the whole target).
	std::uint32_t ViewportHeight = 0u;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The terrain mechanism (implemented by the anonymous `Terrain.dll`).
///
/// Everything in the "CPU half" works with NO device: `GenerateFantasyHeightmap`, `SampleHeightAndNormal`,
/// `SelectCdlodNodes` and `EvaluateTerrainSurfaceCpu` are pure value math, so a cook / server / headless
/// process installs the DLL and grades the whole terrain rig. The "GPU half" is explicit recording, never
/// a hidden frame hook: `RecordTerrainPass` writes into the CALLER's command list.
///
/// @note Threading: `RecordTerrainPass` / `RecordTerrainDepthPass` reuse ONE internal CDLOD scratch buffer,
///       so two terrain passes must not be recorded concurrently. Record them from one thread (or one
///       pass at a time); everything else (sampling, surface evaluation, selection) is `const` and safe.
class ITerrainService
{
public:
	virtual ~ITerrainService() = default;

	// ── CPU half ──────────────────────────────────────────────────────────────────────────────

	/// @brief Generates the deterministic height field + the eight splat channels and, when an RHI and a
	///        renderer are installed, the GPU textures / patch mesh / pipelines on top of them.
	///
	/// A cook process (no RHI) gets `true` with a fully live CPU half and `IsGpuReady() == false`.
	virtual bool Initialize(const FTerrainConfig& Config) = 0;

	/// @brief Re-generates ONLY the CPU half (the height field and the splat map) -- no GPU work.
	///
	/// This is the plan's `GenerateFantasyHeightmap`: a pure, deterministic function of the configuration
	/// (same seed == bit-identical field), so a cook / a tool / a test can produce terrain with no device.
	/// @note A live GPU half is released by this call, because its textures would no longer match the new
	///       field: call `Initialize` afterwards to upload it.
	/// @return `false` when the configuration is unusable (a non-positive world size or height scale).
	virtual bool GenerateFantasyHeightmap(const FTerrainConfig& Config) = 0;

	/// @brief Releases every GPU object (idempotent) and keeps the CPU height field alive.
	///
	/// Deliberately separate from `Shutdown`: a host may drop the device (or hot-reload the renderer) and
	/// keep querying heights / selecting nodes.
	virtual void ReleaseResources() = 0;

	/// @brief Releases everything, CPU included (idempotent).
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the GPU half (textures, mesh, pipelines) is live.
	[[nodiscard]] virtual bool IsGpuReady() const noexcept = 0;

	/// @brief The CLAMPED configuration the height field was generated with.
	[[nodiscard]] virtual FTerrainConfig GetConfig() const noexcept = 0;

	/// @brief The height field, `Resolution * Resolution` metres, row-major (`Z * Resolution + X`).
	[[nodiscard]] virtual std::span<const float> GetHeightmap() const noexcept = 0;

	/// @brief The splat map, `Resolution * Resolution * 8` bytes, channel order == `ETerrainEcologyLayer`.
	[[nodiscard]] virtual std::span<const std::uint8_t> GetSplatWeights() const noexcept = 0;

	/// @brief Replaces the eight surface layers (`Initialize` may be called afterwards to re-upload them).
	virtual void SetMaterialLayers(std::span<const FTerrainMaterialLayer> Layers) = 0;

	/// @brief The live layer stack (always `KTerrainMaxMaterialLayers` entries).
	[[nodiscard]] virtual std::span<const FTerrainMaterialLayer> GetMaterialLayers() const noexcept = 0;

	/// @brief Bilinear height at a world position (metres).
	///
	/// Outside the world rectangle the UV is clamped, so a query never returns garbage -- it answers the
	/// value of the nearest edge texel, exactly like the shader's `clamp`-addressed fetch.
	[[nodiscard]] virtual float SampleHeight(float WorldX, float WorldZ) const = 0;

	/// @brief Bilinear height + the central-difference normal at a world position.
	[[nodiscard]] virtual bool SampleHeightAndNormal(
		float WorldX, float WorldZ, float& OutHeight, FVec3& OutNormal) const = 0;

	/// @brief The whole CPU surface reference: height, normal, blended albedo, roughness and the weights.
	[[nodiscard]] virtual bool EvaluateTerrainSurfaceCpu(
		float WorldX, float WorldZ, FTerrainSurfaceSample& OutSample) const = 0;

	/// @brief The CDLOD cut for one camera: fills `OutNodes` with at most `OutNodes.size()` patches.
	/// @return The number of patches written (`0` when the camera sees nothing or the inputs are invalid).
	[[nodiscard]] virtual std::uint32_t SelectCdlodNodes(FVec3 CameraPos,
		std::span<const FVec4> FrustumPlanes, std::span<FTerrainPatchInstance> OutNodes) const = 0;

	/// @brief One patch vertex AFTER the continuous morph, exactly as the vertex stage computes it.
	///
	/// This is the CPU oracle for the crack-free property: at `morph factor == 1` a fine patch's vertex must
	/// land on the SAME world position (and therefore the same height) as the corresponding parent-lattice
	/// vertex, and at factor `0` it must not. `MahoSandbox` grades exactly that differential.
	/// @param LocalX / LocalZ The vertex's normalised patch-local position in `[0, 1]`.
	[[nodiscard]] virtual bool EvaluatePatchVertexCpu(const FTerrainPatchInstance& Patch, float LocalX,
		float LocalZ, FVec3 CameraPos, FVec3& OutPosition) const = 0;

	// ── GPU half ─────────────────────────────────────────────────────────────────────────────

	/// @brief The `R32_SFloat` height-field texture the shaders sample (`4 * Resolution^2` bytes).
	[[nodiscard]] virtual FRHITextureHandle GetHeightmapTexture() const noexcept = 0;

	/// @brief `Index == 0` -> ecology channels 0..3, `Index == 1` -> channels 4..7 (`R8G8B8A8_UNorm`).
	[[nodiscard]] virtual FRHITextureHandle GetSplatTexture(std::uint32_t Index) const noexcept = 0;

	/// @brief The virtual resolution the RVT must be registered with (`Config.RvtVirtualResolution`).
	[[nodiscard]] virtual std::uint32_t GetRvtVirtualResolution() const noexcept = 0;

	/// @brief The native RVT bake provider (`nullptr` when no device / renderer is present).
	///
	/// Hand this to `IVirtualTextureService::RegisterVirtualTexture` through
	/// `FVirtualTextureDesc::BakeProvider` with `SourceType == RuntimeBake` and
	/// `VirtualWidth == VirtualHeight == GetRvtVirtualResolution()`. That descriptor is the ENTIRE
	/// coupling between this plugin and virtual texturing.
	[[nodiscard]] virtual IVirtualTextureBakeProvider* GetRvtBakeProvider() noexcept = 0;

	/// @brief Records one PBR terrain pass into the caller's command list.
	/// @return `true` when at least one patch was drawn (the cut was non-empty and the GPU half is live).
	[[nodiscard]] virtual bool RecordTerrainPass(
		IRHI& Rhi, IRHICommandList& List, const FTerrainDrawDesc& Desc) = 0;

	/// @brief Records one `PositionOnly` Reverse-Z depth / CSM pass into the caller's command list.
	[[nodiscard]] virtual bool RecordTerrainDepthPass(
		IRHI& Rhi, IRHICommandList& List, const FTerrainDepthPassDesc& Desc) = 0;

	/// @brief Fills the std140 frame block a consumer (or the RVT baker) uploads.
	[[nodiscard]] virtual bool BuildGpuFrame(
		const FTerrainDrawDesc& Desc, FTerrainGpuFrame& OutFrame) const = 0;

	[[nodiscard]] virtual FTerrainStats GetStats() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `Terrain.dll` is not installed).
[[nodiscard]] inline ITerrainService* GetTerrain() noexcept
{
	return GetService<ITerrainService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The standard GLSL snippet (`KTerrainSurfaceGlsl`) every consumer stage includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The terrain surface model as GLSL, expression-for-expression identical to the CPU helpers above.
///
/// What a consuming stage must declare BEFORE this snippet:
/// nothing -- the snippet declares the Set 0 uniform block itself (`binding = 0`, see
/// `FTerrainGpuFrame`), and the per-stage resources it does not own (`sampler2D uHeightmap` at binding 4,
/// `uSplat0` at 5, `uSplat1` at 6 for the direct-draw path; the `VirtualTexture` snippet's own page table /
/// atlas / feedback ring for the RVT path).
///
/// It provides:
///   - `TerrainWorldToUv` / `TerrainFetchBilinear` / `TerrainHeightAt` / `TerrainNormalAt`;
///   - `TerrainSplatAt` (bilinear, byte-exact with the CPU's `uint8 / 255` conversion);
///   - `TerrainEffectiveWeights` (the industrial Height-Lerp);
///   - `TerrainTriplanarWeights` / `TerrainSlopeBlend` / `TerrainDetailSample`;
///   - `TerrainBlendAlbedo` / `TerrainBlendRoughness`.
inline constexpr const char* KTerrainSurfaceGlsl = R"GLSL(// Maho Terrain: CDLOD surface model (from <Terrain/ITerrain.h>)
// The uniform block mirrors `Maho::FTerrainGpuFrame` field for field (std140, 544 bytes).
const uint  KTerrainMaxLayersGLSL = 8u;

struct FTerrainGpuLayerGLSL
{
  vec4 AlbedoRoughness; // rgb = base colour, a = roughness
  vec4 HeightParams;    // x = HeightBias, y = HeightContrast, z = TilingScale, w = SlopeTriplanarStrength
  vec4 Slots;           // x / y = bindless albedo / normal slot
};

layout(set = 0, binding = 0) uniform TerrainFrame
{
  mat4                 uTerrainViewProj;
  vec4                 uTerrainCameraPosition;
  vec4                 uTerrainSunDirection;
  vec4                 uTerrainWorldParams;   // x,y = world size, z,w = 1 / world size
  vec4                 uTerrainBlendParams;   // x = blend depth, y = slope threshold, z = sharpness, w = rvt mip
  vec4                 uTerrainRvtParams;     // x = vt id, y = feedback capacity, z = splat resolution
  FTerrainGpuLayerGLSL uTerrainLayers[8];
  vec4                 uTerrainLayerParams;   // x = layer count, y = resolution, z = 1 / resolution, w = patch grid size
} uTerrain;

float TerrainMixGLSL(float A, float B, float T)
{
  return A + (B - A) * T;
}

vec2 TerrainWorldToUv(vec2 WorldXZ)
{
  return vec2(WorldXZ.x * uTerrain.uTerrainWorldParams.z + 0.5,
              WorldXZ.y * uTerrain.uTerrainWorldParams.w + 0.5);
}

// Bilinear fetch written as `mix(mix(a, b, fx), mix(c, d, fx), fy)` so it is the SAME expression tree the
// CPU reference evaluates -- a hardware `texture()` tap would use a different (8-bit fractional) weight.
vec4 TerrainFetchBilinear(sampler2D Texture, vec2 Uv)
{
  ivec2 Size     = textureSize(Texture, 0);
  vec2  Texel    = Uv * vec2(Size) - vec2(0.5);
  ivec2 Base     = ivec2(floor(Texel));
  vec2  F        = Texel - vec2(Base);
  ivec2 MaxCoord = max(Size - ivec2(1), ivec2(0));
  vec4  T00      = texelFetch(Texture, clamp(Base,                 ivec2(0), MaxCoord), 0);
  vec4  T10      = texelFetch(Texture, clamp(Base + ivec2(1, 0),    ivec2(0), MaxCoord), 0);
  vec4  T01      = texelFetch(Texture, clamp(Base + ivec2(0, 1),    ivec2(0), MaxCoord), 0);
  vec4  T11      = texelFetch(Texture, clamp(Base + ivec2(1, 1),    ivec2(0), MaxCoord), 0);
  return mix(mix(T00, T10, F.x), mix(T01, T11, F.x), F.y);
}

float TerrainHeightAt(sampler2D Heightmap, vec2 WorldXZ)
{
  return TerrainFetchBilinear(Heightmap, TerrainWorldToUv(WorldXZ)).r;
}

// Central differences over one height-field texel: the same stencil the CPU reference uses, so a pixel's
// normal is a function of its world position and not of the triangle it landed on.
void TerrainNormalAt(sampler2D Heightmap, vec2 WorldXZ, out float OutHeight, out vec3 OutNormal)
{
  float StepX = uTerrain.uTerrainWorldParams.x * uTerrain.uTerrainLayerParams.z;
  float StepZ = uTerrain.uTerrainWorldParams.y * uTerrain.uTerrainLayerParams.z;
  OutHeight = TerrainHeightAt(Heightmap, WorldXZ);
  float Left  = TerrainHeightAt(Heightmap, WorldXZ - vec2(StepX, 0.0));
  float Right = TerrainHeightAt(Heightmap, WorldXZ + vec2(StepX, 0.0));
  float Down  = TerrainHeightAt(Heightmap, WorldXZ - vec2(0.0, StepZ));
  float Up    = TerrainHeightAt(Heightmap, WorldXZ + vec2(0.0, StepZ));
  float DhDx  = (Right - Left) / max(2.0 * StepX, 1.0e-5);
  float DhDz  = (Up - Down) / max(2.0 * StepZ, 1.0e-5);
  OutNormal   = normalize(vec3(-DhDx, 1.0, -DhDz));
}

// The two `R8G8B8A8_UNorm` splat maps: channels 0..3 and 4..7.
void TerrainSplatAt(sampler2D Splat0, sampler2D Splat1, vec2 WorldXZ, out vec4 OutW0, out vec4 OutW1)
{
  vec2 Uv = TerrainWorldToUv(WorldXZ);
  OutW0 = TerrainFetchBilinear(Splat0, Uv);
  OutW1 = TerrainFetchBilinear(Splat1, Uv);
}

// `EffectiveWeight[i] = max(Splat[i] + bias[i] * contrast[i] - (MaxWeight - BlendDepth), 0)`, normalised.
// The winner keeps exactly BlendDepth, which is what makes the boundary sharp instead of muddy.
void TerrainEffectiveWeights(vec4 W0, vec4 W1, out vec4 Eff0, out vec4 Eff1)
{
  vec4  Bias0 = vec4(uTerrain.uTerrainLayers[0].HeightParams.x * uTerrain.uTerrainLayers[0].HeightParams.y,
                     uTerrain.uTerrainLayers[1].HeightParams.x * uTerrain.uTerrainLayers[1].HeightParams.y,
                     uTerrain.uTerrainLayers[2].HeightParams.x * uTerrain.uTerrainLayers[2].HeightParams.y,
                     uTerrain.uTerrainLayers[3].HeightParams.x * uTerrain.uTerrainLayers[3].HeightParams.y);
  vec4  Bias1 = vec4(uTerrain.uTerrainLayers[4].HeightParams.x * uTerrain.uTerrainLayers[4].HeightParams.y,
                     uTerrain.uTerrainLayers[5].HeightParams.x * uTerrain.uTerrainLayers[5].HeightParams.y,
                     uTerrain.uTerrainLayers[6].HeightParams.x * uTerrain.uTerrainLayers[6].HeightParams.y,
                     uTerrain.uTerrainLayers[7].HeightParams.x * uTerrain.uTerrainLayers[7].HeightParams.y);
  vec4  Biased0 = W0 + Bias0;
  vec4  Biased1 = W1 + Bias1;
  float MaxWeight = max(max(max(Biased0.x, Biased0.y), max(Biased0.z, Biased0.w)),
                        max(max(Biased1.x, Biased1.y), max(Biased1.z, Biased1.w)));
  float BlendDepth = max(uTerrain.uTerrainBlendParams.x, 0.0);
  float FloorValue = MaxWeight - BlendDepth;
  Eff0 = max(Biased0 - vec4(FloorValue), vec4(0.0));
  Eff1 = max(Biased1 - vec4(FloorValue), vec4(0.0));
  float Sum = dot(Eff0, vec4(1.0)) + dot(Eff1, vec4(1.0));
  if (Sum > 1.0e-6)
  {
    Eff0 /= Sum;
    Eff1 /= Sum;
  }
  else
  {
    // Degenerate stack (only reachable with BlendDepth == 0): the dominant raw layer owns the surface, so
    // the result is a real colour instead of a black hole.
    uint  Winner = 0u;
    float Best   = W0.x;
    for (uint Index = 1u; Index < KTerrainMaxLayersGLSL; ++Index)
    {
      float Candidate = (Index < 4u) ? W0[Index] : W1[Index - 4u];
      if (Candidate > Best)
      {
        Best   = Candidate;
        Winner = Index;
      }
    }
    Eff0 = vec4(0.0);
    Eff1 = vec4(0.0);
    if (Winner < 4u)
    {
      Eff0[Winner] = 1.0;
    }
    else
    {
      Eff1[Winner - 4u] = 1.0;
    }
  }
}

vec3 TerrainTriplanarWeights(vec3 Normal, float Sharpness)
{
  vec3 AbsN = abs(Normal);
  vec3 W = pow(AbsN, vec3(max(Sharpness, 1.0)));
  float Sum = W.x + W.y + W.z;
  return (Sum > 1.0e-6) ? (W / Sum) : vec3(0.0, 1.0, 0.0);
}

float TerrainSlopeBlend(vec3 Normal, float SlopeThreshold)
{
  float Threshold = clamp(SlopeThreshold, 0.0, 0.999);
  float Denominator = max(1.0 - Threshold, 1.0e-4);
  return clamp((1.0 - Normal.y - Threshold) / Denominator, 0.0, 1.0);
}

// Exactly the two-sine detail the CPU reference evaluates.
float TerrainDetailSample(vec2 Coord)
{
  float A = sin(Coord.x * 0.83 + Coord.y * 1.27);
  float B = sin(Coord.x * 2.41 - Coord.y * 1.73 + 1.7);
  return 0.86 + 0.09 * A + 0.05 * B;
}

// The XZ / YZ / XY detail projections, weighted by the triplanar weights and blended in by the slope.
float TerrainDetailBlended(vec3 WorldPos, float SlopeBlend, float Strength, float Tiling, vec3 TriW)
{
  float DetailXZ = TerrainDetailSample(WorldPos.xz * Tiling);
  float DetailYZ = TerrainDetailSample(WorldPos.zy * Tiling);
  float DetailXY = TerrainDetailSample(WorldPos.xy * Tiling);
  float Tri = TriW.y * DetailXZ + TriW.x * DetailYZ + TriW.z * DetailXY;
  return mix(DetailXZ, Tri, clamp(SlopeBlend * Strength, 0.0, 1.0));
}

vec3 TerrainBlendAlbedo(vec4 Eff0, vec4 Eff1, vec3 WorldPos, vec3 Normal, float SlopeBlend)
{
  vec3 TriW = TerrainTriplanarWeights(Normal, uTerrain.uTerrainBlendParams.z);
  vec3 Albedo = vec3(0.0);
  for (uint Index = 0u; Index < KTerrainMaxLayersGLSL; ++Index)
  {
    float Weight   = (Index < 4u) ? Eff0[Index] : Eff1[Index - 4u];
    vec3  Base     = uTerrain.uTerrainLayers[Index].AlbedoRoughness.rgb;
    float Tiling   = uTerrain.uTerrainLayers[Index].HeightParams.z;
    float Strength = uTerrain.uTerrainLayers[Index].HeightParams.w;
    float Detail = TerrainDetailBlended(WorldPos, SlopeBlend, Strength, Tiling, TriW);
    Albedo += Weight * Base * Detail;
  }
  return Albedo;
}

float TerrainBlendRoughness(vec4 Eff0, vec4 Eff1)
{
  float Roughness = 0.0;
  for (uint Index = 0u; Index < KTerrainMaxLayersGLSL; ++Index)
  {
    float Weight = (Index < 4u) ? Eff0[Index] : Eff1[Index - 4u];
    Roughness += Weight * uTerrain.uTerrainLayers[Index].AlbedoRoughness.a;
  }
  return clamp(Roughness, 0.0, 1.0);
}
)GLSL";

/// @brief `#version 450` + `KTerrainSurfaceGlsl` + `Body`, ready to compile.
///
/// The one canonical way to assemble a terrain-consuming stage: the CPU reference and every shader share
/// the snippet by text, so a kernel that calls `TerrainEffectiveWeights` and one that calls
/// `TerrainBlendAlbedo` can never disagree about the blend.
[[nodiscard]] inline std::string BuildTerrainGlsl(std::string_view Body)
{
	std::string Source;
	Source.reserve(std::strlen(KTerrainSurfaceGlsl) + Body.size() + 24u);
	Source += "#version 450\n";
	Source += KTerrainSurfaceGlsl;
	Source += Body;
	return Source;
}

} // namespace Maho
