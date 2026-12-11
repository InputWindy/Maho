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
///       `Render.Interfaces` (F2: `BuildTerrainGlsl` is written in `FShaderProgramDesc` /
///       `AssembleShaderProgram`, and `Render/ShaderProgramDesc.h` is a header-only dependency on `Core`)
///       + the header-only `VirtualTexture.Interfaces`. It names no `Water` / `Foliage` / `Atmosphere` /
///       `PostProcess` / `NanoMesh` / `GPUDriven` / `Projects/*` symbol, so `Terrain.dll` imports nothing
///       but `MahoCore.dll + CRT + KERNEL32.dll` and installs in a CLI / cook process with no device at
///       all (the height field, the CDLOD selector and the surface reference are pure value math).
#pragma once

#include <Core/Base/Fatal.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Render/ShaderProgramDesc.h>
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
// 0a) THE GENERATED SOURCE OF TRUTH of the four terrain parameter blocks (+ the ONE marker splice)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// A terrain parameter block used to be declared THREE times by hand -- the C++ mirror struct below, the
// `layout(...)` declaration inside a `.glsl`, and a written-in byte count (`544` / `352` / `sizeof(...)`
// in the module). Nothing compared the three, so a field inserted in the middle of one of them shifted
// the other two silently -- and a frame block that is silently 16 B longer than the shader believes is
// exactly the class of defect that ends as a wrong world position with no validation error pointing at it.
//
// The declarative `Private/Shaders/Blocks/<Name>.block` files are the ONE source of truth now:
// `maho_generate_ubo_layout(TARGET Terrain BLOCKS ...)` (cmake/MahoUboLayout.cmake) runs ONE std140
// pass (std430 for the two push constants) at BUILD time and emits, into the build tree,
//
//   K<Prefix>BlockBytes       the whole block -- for a `pushconstant` block exactly the
//                             `VkPushConstantRange::size` / `IRHICommandList::PushConstants` SizeBytes
//   K<Prefix>Offset_<Field>   per-field byte offset
//   K<Prefix>Span_<Field>     per-field byte span
//   K<Prefix>Binding / Set    the `binding` / `set` a LITERAL declaration carries (the UBOs here)
//   K<Prefix>BlockGlsl        the GLSL declaration (records first), every member `layout(offset = N)`
//
// The `layout(offset = N)` of the GLSL text and the C++ constants below are the SAME arithmetic from the
// SAME process, so the CPU and the GPU halves cannot disagree about a byte; the `static_assert`s next to
// each mirror struct pin the compiler's own `offsetof` against them, which turns a reorder into a BUILD
// failure in every translation unit that includes this header -- instead of a scrambled frame at run time.
//
// The generated headers carry no `#include` of their own on purpose (a standard header pulled in inside
// `namespace Maho` would be namespace pollution), so the `<cstdint>` / `<cstddef>` above are what they
// need. They are reached through the build-side `GeneratedUboLayout/` directory that
// `maho_generate_ubo_layout` exports on `Terrain.Interfaces` -- exactly the mechanism the
// `Shaders/*.glsl.h` literals below already use.
//
// `TerrainDetail` is the plugin's ONE `Detail` namespace, not a new one: the CPU reference math in
// `Private/TerrainCdlod.h` opens the same namespace (that header includes THIS one first), so the
// generated offsets and the math helpers a test grades them with are named alike and live together.
namespace TerrainDetail
{
#include "TerrainFrame.generated.h"
#include "TerrainShadowBlock.generated.h"
#include "TerrainPatchPush.generated.h"
#include "TerrainBakePush.generated.h"

/// @brief The ONE line a `.glsl` leaves where it used to declare a parameter block by hand.
///
/// A block declaration is not text that may be appended "somewhere convenient": the position it is
/// declared at is load-bearing (it must sit at FILE SCOPE, before every function that reads its
/// instance), so each `.glsl` keeps this marker at exactly the position its hand-written
/// `layout(...) <Block> { ... } <instance>;` used to occupy.
///
/// WHO READS IT (after the F2 migration): `MakeMarkedProgramParts` / `AppendMarkedProgramParts`
/// (`Render/ShaderProgramDesc.h`), ONCE per source, when that source's part table is built -- at COMPILE
/// time for the embedded literals (`KTerrainSurfaceParts` below and the five stage descs in
/// `TerrainShaders.h`), at run time for a consumer body passed to `BuildTerrainGlsl`. The marker's only job
/// is therefore to name the part INDEX its declaration belongs at; no production path searches for it.
/// The one remaining runtime reader is the DIAGNOSTIC-ONLY `SubstituteBlockMarkers` oracle below.
inline constexpr std::string_view KUboBlockMarker = "//@MAHO_UBO_BLOCK@";

/// @brief How many `KUboBlockMarker` occurrences `Source` carries.
///
/// `constexpr` on purpose: the marker count of an embedded stage is a BUILD-time fact, so the
/// `static_assert`s in `TerrainShaders.h` pin it instead of leaving it to a run-time scan.
[[nodiscard]] constexpr std::size_t CountUboBlockMarkers(std::string_view Source) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Source.find(KUboBlockMarker); At != std::string_view::npos;
		At = Source.find(KUboBlockMarker, At + KUboBlockMarker.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief **DIAGNOSTIC-ONLY** -- replaces a stage's `KUboBlockMarker` lines, in source order, with
///        generated declarations.
///
/// @note **NO PRODUCTION PATH CALLS IT ANY MORE** (plan item F2). Every one of this plugin's six
///       assembly points is a `FShaderProgramDesc` whose blocks are `BlockDeclaration` parts at their
///       positions (`KTerrainSurfaceParts` below plus the five stage descs in `TerrainShaders.h`), so the
///       production path carries no marker search and no marker count check. The only caller left is the
///       DIAGNOSTIC-ONLY `BuildTerrainGlslLegacy` below -- the code the descs replaced -- which
///       `Samples/Sandbox/Private/B4_TerrainTests.h` reconciles byte for byte against the desc path.
///       Deleting this function is the closing step of F2 and is deliberately NOT in this batch: the
///       oracle is what proves the migration changed no shader text.
///
/// One marker per parameter block the stage declares, and the i-th marker receives the i-th text. Both
/// directions of a mismatch are FATAL here, at source-assembly time: a marker left over means a `.glsl`
/// declares a block no builder splices, an exhausted list means a block declaration went missing from the
/// list -- in either case the shader would otherwise fail inside `glslang` with an error that reads like
/// a GLSL bug on the first frame that needs the stage.
///
/// WHY A SEQUENCE RATHER THAN "the one text for the one marker": the five terrain stages do NOT declare
/// the same blocks -- the direct-draw and RVT fragments read the frame block ONLY, while the vertex stage
/// adds the patch push constant, the shadow variant adds the cascade block and the bake kernel adds the
/// bake push constant. The sequence is a property of each stage, and its LENGTH is pinned at build time
/// by `CountUboBlockMarkers` (see `TerrainShaders.h`), so a `.glsl` that gained or lost a marker fails the
/// build instead of splicing the wrong text. Reordering cannot move a descriptor slot either: `binding =
/// N` is baked inside each generated text and these declarations are independent file-scope globals, so
/// the only ordering constraint is "a block precedes its first use" -- true of every marker position,
/// because each marker sits exactly where the declaration used to be.
///
/// @param Source the assembled GLSL, mutated in place.
/// @param Blocks the generated `K<Prefix>BlockGlsl` texts, in marker order.
inline void SubstituteBlockMarkers(std::string& Source, std::span<const std::string_view> Blocks)
{
	std::string Replacement;
	for (const std::string_view Glsl : Blocks)
	{
		const std::size_t At = Source.find(KUboBlockMarker);
		MAHO_CHECKF(At != std::string::npos,
			"a terrain stage declares MORE parameter blocks than its generated-block list has texts: a "
			"'.glsl' carries a '//@MAHO_UBO_BLOCK@' marker that no builder splices");
		if (At == std::string::npos)
		{
			return;
		}
		Replacement.assign(Glsl.data(), Glsl.size());
		Source.replace(At, KUboBlockMarker.size(), Replacement);
	}
	MAHO_CHECKF(Source.find(KUboBlockMarker) == std::string::npos,
		"a terrain stage carries MORE '//@MAHO_UBO_BLOCK@' markers than its generated-block list splices: "
		"every marker must be matched by exactly one generated text");
}

} // namespace TerrainDetail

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
///
/// The value IS the generated `KTerrainPatchBlockBytes` (the `TerrainPatchPush.block` std430 range), not a
/// copy of it: the `PushConstants(..., SizeBytes, ...)` call and the vertex-stride constant below read
/// this ONE number, which is the same number `layout(push_constant, std430)` occupies on the GPU.
inline constexpr std::uint32_t KTerrainPatchInstanceBytes = TerrainDetail::KTerrainPatchBlockBytes;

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

static_assert(sizeof(FTerrainPatchInstance) == TerrainDetail::KTerrainPatchBlockBytes,
	"a CDLOD patch record must be exactly the generated std430 push-constant range (64 B, no padding)");
static_assert(offsetof(FTerrainPatchInstance, UvRect) == TerrainDetail::KTerrainPatchOffset_UvRect
		&& offsetof(FTerrainPatchInstance, WorldOffset) == TerrainDetail::KTerrainPatchOffset_WorldOffset
		&& offsetof(FTerrainPatchInstance, ScaleXZ) == TerrainDetail::KTerrainPatchOffset_ScaleXZ
		&& offsetof(FTerrainPatchInstance, MorphStart) == TerrainDetail::KTerrainPatchOffset_MorphStart
		&& offsetof(FTerrainPatchInstance, MorphEnd) == TerrainDetail::KTerrainPatchOffset_MorphEnd
		&& offsetof(FTerrainPatchInstance, MinHeight) == TerrainDetail::KTerrainPatchOffset_MinHeight
		&& offsetof(FTerrainPatchInstance, MaxHeight) == TerrainDetail::KTerrainPatchOffset_MaxHeight
		&& offsetof(FTerrainPatchInstance, LodLevel) == TerrainDetail::KTerrainPatchOffset_LodLevel
		&& offsetof(FTerrainPatchInstance, WorldCenter) == TerrainDetail::KTerrainPatchOffset_WorldCenter
		&& offsetof(FTerrainPatchInstance, BoundingRadius) == TerrainDetail::KTerrainPatchOffset_BoundingRadius
		&& offsetof(FTerrainPatchInstance, Flags) == TerrainDetail::KTerrainPatchOffset_Flags,
	"every FTerrainPatchInstance field: the C++ offsetof must equal the offsets `TerrainPatchPush.block` "
	"generated (the GLSL `uPatch.*` components sit at exactly these bytes)");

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

static_assert(sizeof(FTerrainGpuLayer) == TerrainDetail::KTerrainStructBytes_Layers,
	"a std140 layer row is three vec4 == 48 bytes == KTerrainStructBytes_Layers");
static_assert(TerrainDetail::KTerrainStride_Layers == sizeof(FTerrainGpuLayer),
	"the std140 array stride of `Layers` is the record size (48 B, already a multiple of 16)");
static_assert(offsetof(FTerrainGpuLayer, AlbedoRoughness) == 0
		&& offsetof(FTerrainGpuLayer, HeightParams) == 16
		&& offsetof(FTerrainGpuLayer, Slots) == 32,
	"the layer row is three tightly packed vec4 (std140 and C++ agree with no padding)");

/// @brief The whole terrain frame block (`544 B`).
struct FTerrainGpuFrame
{
	FMat4 ViewProj;
	FVec4 CameraPosition;   ///< `xyz` == eye position, `w` unused.
	/// @brief `xyz` == unit vector TOWARDS the sun, `w` == LINEAR SUN IRRADIANCE `E` (lux on a plane
	///        perpendicular to it).
	///
	/// A8: `w` used to be the literal `1.0` -- a placeholder nobody read, sitting next to the plugin's own
	/// hard-coded `3.2` sun strength. It is now the caller's integrated irradiance
	/// (`FTerrainDrawDesc::SunIrradiance`) and the fragment stage shades `Albedo * (E * NdotL)`.
	FVec4 SunDirection;
	FVec4 WorldParams;      ///< `x` == WorldSizeX, `y` == WorldSizeZ, `z` == 1/WorldSizeX, `w` == 1/WorldSizeZ.
	FVec4 BlendParams;      ///< `x` == BlendDepth, `y` == SlopeThreshold, `z` == TriplanarSharpness, `w` == RVT mip.
	FVec4 RvtParams;        ///< `x` == VtId, `y` == feedback capacity, `z` == splat resolution, `w` unused.
	std::array<FTerrainGpuLayer, KTerrainMaxMaterialLayers> Layers{};
	/// @brief `x` == live layer count, `y` == height-field resolution, `z` == 1/resolution, `w` == patch grid size.
	FVec4 LayerParams;
};

static_assert(sizeof(FTerrainGpuFrame) == TerrainDetail::KTerrainBlockBytes,
	"the terrain frame block must be the generated std140 size of `TerrainFrame.block` (544 B)");
static_assert(offsetof(FTerrainGpuFrame, ViewProj) == TerrainDetail::KTerrainOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainGpuFrame, CameraPosition) == TerrainDetail::KTerrainOffset_CameraPosition,
	"CameraPosition: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainGpuFrame, SunDirection) == TerrainDetail::KTerrainOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainGpuFrame, WorldParams) == TerrainDetail::KTerrainOffset_WorldParams,
	"WorldParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainGpuFrame, BlendParams) == TerrainDetail::KTerrainOffset_BlendParams,
	"BlendParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainGpuFrame, RvtParams) == TerrainDetail::KTerrainOffset_RvtParams,
	"RvtParams: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainGpuFrame, Layers) == TerrainDetail::KTerrainOffset_Layers,
	"Layers: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainGpuFrame, LayerParams) == TerrainDetail::KTerrainOffset_LayerParams,
	"LayerParams: the C++ offsetof must equal the generated std140 offset");
static_assert(sizeof(FTerrainGpuFrame::Layers) == TerrainDetail::KTerrainSpan_Layers,
	"Layers: the C++ span must equal the generated std140 span (8 * 48 == 384 B)");
static_assert(offsetof(FTerrainGpuFrame, Layers) + offsetof(FTerrainGpuLayer, AlbedoRoughness)
		== TerrainDetail::KTerrainOffset_Layers_AlbedoRoughness
		&& offsetof(FTerrainGpuFrame, Layers) + offsetof(FTerrainGpuLayer, HeightParams)
		== TerrainDetail::KTerrainOffset_Layers_HeightParams
		&& offsetof(FTerrainGpuFrame, Layers) + offsetof(FTerrainGpuLayer, Slots)
		== TerrainDetail::KTerrainOffset_Layers_Slots,
	"every `Layers[0].<member>`: the absolute C++ offset must equal the generated record offset");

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

	/// @brief `x` = live cascade count, `y` = shadow strength, `zw` reserved.
	///
	/// `z` used to carry the retired `ShadowAmbient` floor (`0.14`). The ambient term is now the caller's
	/// sky irradiance below, so this slot is reserved: a shader that kept reading a tuned fraction of the
	/// sun would be exactly the "plugin-local gain" the R0 remediation removes.
	FVec4 Params{};

	/// @brief `rgb` = the sky's irradiance on an up-facing horizontal surface (`FTerrainDrawDesc::SkyIrradiance`).
	///
	/// It lives in THIS block rather than in `FTerrainGpuFrame` because only the shadowed stage has an
	/// ambient term to spend it on, and the frame block is a frozen 544 B ABI (see the note above). A
	/// caller that publishes no sky leaves it zero, which is the honest "no ambient light" answer.
	FVec4 SkyIrradiance{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FTerrainShadowBlock) == TerrainDetail::KTerrainShadowBlockBytes,
	"the terrain shadow block must be the generated std140 size of `TerrainShadowBlock.block` (352 B)");
static_assert(offsetof(FTerrainShadowBlock, ViewProj) == TerrainDetail::KTerrainShadowOffset_ViewProj,
	"ViewProj: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainShadowBlock, Splits) == TerrainDetail::KTerrainShadowOffset_Splits,
	"Splits: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainShadowBlock, Params) == TerrainDetail::KTerrainShadowOffset_Params,
	"Params: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FTerrainShadowBlock, SkyIrradiance) == TerrainDetail::KTerrainShadowOffset_SkyIrradiance,
	"SkyIrradiance: the C++ offsetof must equal the generated std140 offset");
static_assert(sizeof(FTerrainShadowBlock::ViewProj) == TerrainDetail::KTerrainShadowSpan_ViewProj
		&& sizeof(FTerrainShadowBlock::Splits) == TerrainDetail::KTerrainShadowSpan_Splits,
	"a std140 `mat4[4]` / `vec4[4]` array spans 4 * its element size (256 / 64 B)");
static_assert(KTerrainMaxCascades == 4u,
	"the shadow atlas is a 2x2 tile grid: the plugin addresses the quadrants as (c % 2, c / 2)");

// ── M7 Phase 1: partial-edit / dirty-region value types (all-5-matrix ABI: appended only) ──────────
//
// WHY A TEXEL RECTANGLE AND NOT A WORLD RECTANGLE
//   A terrain edit (a sculpt brush, a splat stroke, an artist's splat stamp) is authored in the height
//   field's OWN texel grid: `[OffsetX, OffsetX + Width) x [OffsetZ, OffsetZ + Height)`. Keeping the
//   rectangle in texels means the three consumers of one edit -- the CPU `Heights` / `Splat` arrays, the
//   `vkCmdCopyBufferToImage` sub-rectangle and the CDLOD min/max tile cache -- all address the SAME integer
//   range with no float round-trip, so a rect that is valid for one of them is valid for all three.

/// @brief Default tile edge length (in heightmap texels) for spatial dirty tracking and CDLOD min/max acceleration.
inline constexpr std::uint32_t KTerrainEditTileSize = 16u;

/// @brief Maximum dirty sub-rectangles merged and uploaded in one `RecordDirtyUploads` call when no explicit limit is given.
inline constexpr std::uint32_t KTerrainDefaultMaxUploadRectsPerFrame = 64u;

/// @brief Inclusive-origin texel rectangle `[OffsetX, OffsetX + Width) x [OffsetZ, OffsetZ + Height)`.
struct FTerrainTexelRect
{
	std::uint32_t OffsetX = 0u;
	std::uint32_t OffsetZ = 0u;
	std::uint32_t Width   = 0u;
	std::uint32_t Height  = 0u;

	[[nodiscard]] constexpr bool IsEmpty() const noexcept { return Width == 0u || Height == 0u; }
};

/// @brief Which terrain channels were modified by an edit or need GPU upload (bitmask).
enum class ETerrainDirtyChannelMask : std::uint8_t
{
	None      = 0u,
	Heightmap = 1u << 0,
	Splat0    = 1u << 1, ///< ecology channels 0..3
	Splat1    = 1u << 2, ///< ecology channels 4..7
	AllSplat  = Splat0 | Splat1,
	All       = Heightmap | Splat0 | Splat1,
};

[[nodiscard]] constexpr ETerrainDirtyChannelMask operator|(ETerrainDirtyChannelMask Lhs,
	ETerrainDirtyChannelMask Rhs) noexcept
{
	return static_cast<ETerrainDirtyChannelMask>(
		static_cast<std::uint8_t>(Lhs) | static_cast<std::uint8_t>(Rhs));
}

[[nodiscard]] constexpr ETerrainDirtyChannelMask operator&(ETerrainDirtyChannelMask Lhs,
	ETerrainDirtyChannelMask Rhs) noexcept
{
	return static_cast<ETerrainDirtyChannelMask>(
		static_cast<std::uint8_t>(Lhs) & static_cast<std::uint8_t>(Rhs));
}

/// @brief `true` when EVERY bit of `Flag` is set in `Value` (`None` is never "present").
[[nodiscard]] constexpr bool HasTerrainDirtyChannel(ETerrainDirtyChannelMask Value,
	ETerrainDirtyChannelMask Flag) noexcept
{
	const std::uint8_t Bits = static_cast<std::uint8_t>(Flag);
	return Bits != 0u && (static_cast<std::uint8_t>(Value) & Bits) == Bits;
}

/// @brief One merged dirty region waiting for (or just submitted to) non-blocking GPU upload.
struct FTerrainDirtyRegion
{
	FTerrainTexelRect        Rect{};
	ETerrainDirtyChannelMask Channels = ETerrainDirtyChannelMask::None;
};

/// @brief Options controlling one frame's non-blocking dirty-region GPU upload pass.
struct FTerrainDirtyUploadDesc
{
	/// @brief Frame ring slot (`0 .. FramesInFlight - 1`) used to select a non-conflicting `CpuToGpu` staging slice.
	std::size_t   FrameSlot = 0u;

	/// @brief Maximum staging bytes uploaded in this frame (`0` == use internal per-slot staging capacity, default 4 MiB).
	std::uint64_t MaxUploadBytes = 0u;

	/// @brief State `HeightmapTexture` / `SplatTextures` are in on entry (default `ShaderRead`) and restored to on exit.
	ERHITextureState TextureState = ERHITextureState::ShaderRead;
};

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

	// ── Stage 3A counters (appended: every pre-existing field keeps its offset) ────────────────────

	/// @brief Passes recorded through the `Plugins/Rendering/Material` route (live PSO + bound instance).
	std::uint64_t MaterialPasses = 0;

	/// @brief Passes that ASKED for the material route and fell back to the native one.
	///
	/// The honest degradation counter: a non-zero value means a material instance is bound but its
	/// permutation could not be resolved (no `Material.dll`, no GPU half, a stale handle, or a
	/// `UsageFlags`-pruned `TerrainCdlod` variant). It is never an error and never changes the image
	/// quality of the fallback.
	std::uint64_t MaterialFallbacks = 0;

	/// @brief `true` == the last material PSO resolution succeeded (mirrors `IsUsingMaterialPipeline`).
	bool bUsingMaterialPipeline = false;

	// ── M7 Phase 1 partial-edit / async-upload counters (appended) ───────────────────────────────

	/// @brief Total partial height/splat edit operations applied since `Initialize`.
	std::uint64_t PartialEditCount = 0;

	/// @brief Total non-blocking dirty-rect GPU upload passes recorded (`CopyBufferToTexture`, 0 blocking uploads).
	std::uint64_t DirtyUploadPasses = 0;

	/// @brief Total sub-rectangles uploaded across all `RecordDirtyUploads` calls.
	std::uint64_t DirtyRectsUploaded = 0;

	/// @brief Total texels uploaded via non-blocking partial transfers.
	std::uint64_t DirtyTexelsUploaded = 0;

	/// @brief Current number of pending dirty regions waiting for GPU upload.
	std::uint32_t PendingDirtyRegionCount = 0;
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

	// ── A8: the sun's IRRADIANCE (appended; `0` == the caller published no sun) ────────────────────
	//
	// The terrain shader lights a surface with `E * NdotL`, where `E` is the linear irradiance the sun
	// deposits on a plane perpendicular to `SunDirection` — the same quantity this engine's BRDFs call the
	// directional light's illuminance (see `Atmosphere/IAtmosphere.h` section 0). The value is the
	// CALLER's, because only the caller knows what the scene was calibrated against:
	// a UE level authors its directional light in LUX, and the project layer converts it exactly once with
	// `Maho::AtmosphereLuxToLinearSunRadiance` (the importer already stores that result in
	// `FRenderSceneEnvironment::SunIntensity`). Terrain must not depend on the `Atmosphere` plugin, so the
	// conversion happens at the call site and this field is the finished number.
	//
	// There is deliberately NO plugin-side default strength: the old `KTerrainMaterialSunIntensity = 3.2f`
	// was a third, uncalibrated sun living next to the real one, and a plugin that invents a sun strength
	// cannot be right for any two scenes at once. A caller that publishes `0` gets a terrain lit by
	// nothing — an honest "you did not tell me the sun" instead of a plausible-looking wrong constant.
	float SunIrradiance = 0.0f;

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

	// ── APPENDED ABI: the SKY's irradiance (the ambient source; `{0,0,0}` == the caller published no sky) ─
	//
	// The retired `ShadowAmbient = 0.14f` was a plugin-local gain ("0.35 tuned down to 0.14 because the
	// shadow looked richer") standing in for light nothing in the engine was computing: a shadowed surface
	// does not become darker by a magic fraction, it stops receiving the SUN and keeps receiving the SKY.
	// The ambient term is therefore the caller's own sky irradiance multiplied by a visibility, exactly the
	// replacement the batch-E item asks for -- and it is the same field semantic `FFoliageDrawDesc::SkyIrradiance`
	// carries, so the two WorldFX surfaces are lit by one number instead of two unrelated constants.

	/// @brief The irradiance the SKY delivers to an UP-facing horizontal surface: the ambient source.
	///
	/// A real radiometric quantity a project derives from its own physical sky (Atmosphere's `SkyViewLut`
	/// integrated over the upper hemisphere, `E_sky = integral(L_sky * cos(theta) dOmega)`), passed in as a
	/// VALUE so this plugin never names the sky producer. The shadowed stage shades
	/// `Albedo * (E * NdotL * Shadow + SkyIrradiance * SkyVisibility)`:
	///   - `E` is `SunIrradiance` (the caller's directional irradiance, see above);
	///   - `Shadow` is the cascade visibility the pass already samples;
	///   - `SkyVisibility` is defined at its use site in `TerrainShaders.h` (the closed-form sky-dome form
	///     factor times that same visibility), never a tuned fraction of the sun.
	///
	/// @note `{0, 0, 0}` is the honest default: no sky producer installed means no ambient light, which is
	///       a CORRECT degradation rather than a fallback. A caller that wants ambient installs the producer
	///       and passes its irradiance.
	FVec3 SkyIrradiance{ 0.0f, 0.0f, 0.0f };

	// ── APPENDED ABI (Stage 3A): the `Plugins/Rendering/Material` frame-slot selector ─────────────────────────

	/// @brief Which frame slot of the Material service's `MaterialParamSSBO` ring this pass reads.
	///
	/// The service publishes ONE unified parameter SSBO per frame slot (a ring of `FramesInFlight`), and a
	/// shader that reads another slot's bytes shades with a previous frame's values -- the subtle, silent
	/// bug the ring exists to prevent. The terrain cannot guess the slot (the RHI exposes the ring depth
	/// but not "the slot being recorded"), so the caller states it here.
	///
	/// The default `0` is byte-for-byte the pre-existing behaviour for every caller that never binds a
	/// material at all, because the native `DirectDraw` / `RvtAtlas` path ignores this field entirely.
	std::size_t MaterialFrameSlot = 0;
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

	// ── APPENDED ABI (Stage 3A) ──────────────────────────────────────────────────────────────────

	/// @brief Which `MaterialParamSSBO` frame slot the material `DepthOnly` route reads (`0` by default).
	///
	/// Ignored entirely unless a material instance is bound (`SetMaterialInstance`); the native
	/// `PositionOnly` pipeline reads no material parameter at all.
	std::size_t MaterialFrameSlot = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The `Plugins/Rendering/Material` bridge: a PACKED 4-BYTE instance id, zero new header dependency
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHY A PACKED `uint32` AND NOT AN `FMaterialInstanceHandle`
//   The whole point of `ITerrain.h` is that a consumer can include it and link `Terrain.Interfaces` -- a
//   header-only include path -- WITHOUT ever seeing `Material/MaterialTypes.h`. If this header named
//   `FMaterialInstanceHandle`, every terrain consumer would inherit the material plugin's include tree (and
//   the temptation to link `Material.lib` next). It therefore carries the SAME two numbers the handle
//   carries -- `{Index, Generation}` -- packed into one 4-byte value with two pure functions each side of
//   the boundary understands:
//
//       id = (Generation << 16) | (Index & 0xFFFF)
//       Generation == 0  <=>  "nothing is bound" (the native `DirectDraw` / `RvtAtlas` path)
//
//   `Plugins/Rendering/Material` bounds `MaxInstances` to 64 (`KMaterialSsboMaxInstances`), so 16 bits of index is
//   three orders of magnitude of headroom and the packing can never truncate a live handle.

/// @brief How many low bits of a packed terrain material id carry the instance index (`16`).
inline constexpr std::uint32_t KTerrainMaterialInstanceIndexBits = 16u;

/// @brief The index field mask of a packed terrain material id (`0xFFFF`).
inline constexpr std::uint32_t KTerrainMaterialIndexMask = 0xFFFFu;

/// @brief The value that means "no material is bound": every legacy path keeps rendering.
inline constexpr std::uint32_t KTerrainNoMaterialInstance = 0u;

/// @brief Packs an `{Index, Generation}` pair (a `FMaterialInstanceHandle`'s two fields) into one id.
///
/// `Generation == 0` is the "unbound" sentinel, so `MakeTerrainMaterialInstanceId(7, 0)` is NOT a binding.
[[nodiscard]] constexpr std::uint32_t MakeTerrainMaterialInstanceId(std::uint32_t Index,
	std::uint32_t Generation) noexcept
{
	return ((Generation & KTerrainMaterialIndexMask) << KTerrainMaterialInstanceIndexBits)
		| (Index & KTerrainMaterialIndexMask);
}

/// @brief The instance index of a packed id (the `Index` half of `FMaterialInstanceHandle`).
[[nodiscard]] constexpr std::uint32_t TerrainMaterialInstanceIndex(std::uint32_t Id) noexcept
{
	return Id & KTerrainMaterialIndexMask;
}

/// @brief The generation of a packed id (`0` == unbound; the `Generation` half of the handle).
[[nodiscard]] constexpr std::uint32_t TerrainMaterialInstanceGeneration(std::uint32_t Id) noexcept
{
	return (Id >> KTerrainMaterialInstanceIndexBits) & KTerrainMaterialIndexMask;
}

/// @brief `true` when the id names a live binding (its generation is non-zero).
[[nodiscard]] constexpr bool IsTerrainMaterialInstanceIdBound(std::uint32_t Id) noexcept
{
	return TerrainMaterialInstanceGeneration(Id) != 0u;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) Wave 1A: the PURE-NUMERIC height-field collision export (zero physics type in this header)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHY THIS IS A SEPARATE, PHYSICS-FREE VALUE TYPE
//   `Terrain.dll` must not link `Physics.lib` (nor name any physics symbol in its public header), while
//   the physics service must not include this header either. The one thing they share is a LATTICE: a
//   float array, two resolutions, an origin, two cell sizes and a scale. This struct is exactly that, so
//   the terrain side can export its collision surface as numbers and `Terrain/TerrainCollisionBridge.h`
//   turns those numbers into an `FPhysicsHeightfieldDesc` at the ONE place that is allowed to see both.

/// @brief One terrain height-field collision surface, expressed as pure numbers.
///
/// The sample lattice is the terrain's OWN CPU height map: `Heights` points INTO `Heightfield.Heights`
/// (row-major `Z * ResolutionX + X`, metres), so exporting costs one struct copy -- no per-texel work and
/// no second copy of a 16 MB field. The caller must treat the span as borrowed and re-export after any
/// edit (`ExportHeightfieldCollisionDesc` is `const`; the data behind it changes in place).
///
/// The origin is the world position of SAMPLE `(0, 0)` (a texel CENTRE, matching the CDLOD fetch's
/// `uv * Resolution - 0.5` convention), and `CellSizeX` is `WorldSizeX / ResolutionX`: together they make
/// the lattice land exactly on the texels the shader samples.
struct FTerrainHeightfieldCollisionDesc
{
	/// @brief Borrowed `ResolutionX * ResolutionZ` heights in metres (row-major `Z * ResolutionX + X`).
	std::span<const float> Heights;

	/// @brief Samples along X (`HeightmapResolution`).
	std::uint32_t ResolutionX = 0;

	/// @brief Samples along Z (`HeightmapResolution`; the field is square).
	std::uint32_t ResolutionZ = 0;

	/// @brief World `X` / `Z` of sample `(0, 0)` plus the base `Y` every height is added onto (`0`).
	FVec3 Origin{};

	/// @brief `WorldSizeX / ResolutionX` metres per cell.
	float CellSizeX = 1.0f;

	/// @brief `WorldSizeZ / ResolutionZ` metres per cell.
	float CellSizeZ = 1.0f;

	/// @brief Multiplier folded into every sample on export (`1.0`: the array is already in metres).
	float HeightScale = 1.0f;

	/// @brief The layer mask the terrain's collision body is registered with.
	std::uint32_t LayerMask = 0xFFFFFFFFu;

	/// @brief The `ESurfaceType` ORDINAL a footstep / a bullet impact should report (`5` == `Dirt`).
	///
	/// A plain byte on purpose: this header may not include `Physics/IPhysics.h`, and the ordinal is the
	/// only thing the two sides need to agree on (the enum's order is a frozen ABI in that header).
	std::uint8_t SurfaceTypeOrdinal = 5u;

	/// @brief Opaque caller tag echoed back on a terrain hit.
	std::uint32_t UserTag = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The service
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

	// ── The `Plugins/Rendering/Material` bridge (Stage 3A; APPENDED -- no existing vtable slot moved) ────

	/// @brief Binds (or clears) the `Plugins/Rendering/Material` instance this terrain shades with.
	///
	/// This is the ONE call that turns the terrain into a standard `FTerrainCdlodVertexFactory` consumer:
	/// the CDLOD lattice is then rasterised through the material's generated stage as
	/// `EVertexFactoryType::TerrainCdlod x EMaterialPassType::VisBufferRaster` -- a `R32G32_UInt`
	/// visibility buffer of `{InstanceId + 1, MaterialFlags}`, with the height displacement coming from the
	/// material's `vertexOffsetCode` -- and the material's tile-binned COMPUTE resolve turns that
	/// visibility buffer into PURE LINEAR HDR `SceneColor` out of the unified `MaterialParamSSBO`
	/// (`MaterialShading` is a compute-only pass, so the visibility buffer is the terrain's only raster
	/// door into the material pipeline). This plugin contributes no lighting, no gamma and no tonemap, so
	/// nothing can be encoded twice.
	///
	/// Because the raster door is format-gated, a caller that renders terrain straight into a colour
	/// target (every pre-existing test, `Config::ColorFormat != R32G32_UInt`) keeps the native
	/// `DirectDraw` / `RvtAtlas` stage: there is no `TerrainCdlod` raster permutation for such a target.
	///
	/// The id is the PACKED `{Index, Generation}` pair (`MakeTerrainMaterialInstanceId`), never a
	/// `Material` type: this header stays free of any material include and of any `Material.lib` link.
	///
	/// Degradation is automatic and counted: with no `Material.dll` in the process (`GetMaterialService()`
	/// is a header-only probe), with the service not GPU-ready, with a stale generation or with a
	/// permutation the material's `UsageFlags` prune away, the pass falls straight back to the pre-existing
	/// native path and increments `FTerrainStats::MaterialFallbacks`. There is no half-bound state.
	///
	/// @param MaterialInstanceId `0` (`KTerrainNoMaterialInstance`) == unbind. A parameter whose generation
	///        is `0` is also treated as unbind, so `MakeTerrainMaterialInstanceId(Index, 0)` never binds.
	virtual void SetMaterialInstance(std::uint32_t MaterialInstanceId) = 0;

	/// @brief The packed id last handed to `SetMaterialInstance` (`0` == nothing bound).
	///
	/// Note this is the REQUESTED binding, not necessarily one that resolved: pair it with
	/// `IsUsingMaterialPipeline()` to know what the last recorded pass actually did.
	[[nodiscard]] virtual std::uint32_t GetMaterialInstanceId() const noexcept = 0;

	/// @brief `true` once a material PSO was actually resolved for the bound instance and this terrain.
	///
	/// `false` means "the last pass went down the native `DirectDraw` / `RvtAtlas` path", which is the
	/// documented, counted, zero-regression fallback -- never an error.
	[[nodiscard]] virtual bool IsUsingMaterialPipeline() const noexcept = 0;

	// ── M7 Phase 1: thread-safe disjoint partial editing + non-blocking GPU dirty uploads ───────
	//
	// Appended at the very END of this class on purpose: every method declared after an inserted virtual
	// would move its vtable slot, and every already-built consumer that holds an `ITerrainService*` would
	// then dispatch into the wrong body.
	//
	// The concurrency contract behind all three editors: `Heightfield.Heights` and `Heightfield.Splat` have
	// a FIXED capacity after `Initialize`, and two threads that edit DISJOINT rectangles touch disjoint
	// memory, so the texel writes themselves run with no lock at all. The only shared state (the pending
	// dirty list, the CDLOD tile dirty flags and the counters) is appended under a short internal mutex
	// taken AFTER the texels are written -- never while a large pixel block is being touched.

	/// @brief Adds `DeltaHeights` (row-major `Rect.Width * Rect.Height`) onto the heightmap sub-rectangle.
	///
	/// Heights are clamped to `[0, Config.HeightScale]`. Multiple threads may call this concurrently on
	/// **disjoint** `FTerrainTexelRect` regions with zero data race; overlapping rects are caller-serialized.
	/// Automatically updates local CDLOD min/max bounds and records the region dirty for `RecordDirtyUploads`.
	/// @return `false` if uninitialized, `Rect` is empty/out-of-bounds, or `DeltaHeights.size() < Width * Height`.
	[[nodiscard]] virtual bool ApplyHeightDeltaRect(
		const FTerrainTexelRect& Rect, std::span<const float> DeltaHeights) = 0;

	/// @brief Overwrites the heightmap sub-rectangle with `Heights` (row-major `Rect.Width * Rect.Height`),
	///        clamped to `[0, Config.HeightScale]`. Thread-safe for disjoint rects.
	[[nodiscard]] virtual bool SetHeightRect(
		const FTerrainTexelRect& Rect, std::span<const float> Heights) = 0;

	/// @brief Overwrites the 8-channel ecology splat weights of `Rect` (`Width * Height * 8` bytes).
	///        Thread-safe for disjoint rects. Marks `Splat0` and `Splat1` dirty for GPU upload.
	[[nodiscard]] virtual bool SetSplatRect(
		const FTerrainTexelRect& Rect, std::span<const std::uint8_t> SplatWeights8) = 0;

	/// @brief Whether at least one CPU partial edit has not yet been uploaded to GPU textures.
	[[nodiscard]] virtual bool HasPendingDirtyRegions() const noexcept = 0;

	/// @brief Copies a snapshot of pending dirty regions (for diagnostics or downstream RVT invalidation).
	/// @return Number of regions written into `OutRegions`.
	[[nodiscard]] virtual std::size_t CopyPendingDirtyRegions(
		std::span<FTerrainDirtyRegion> OutRegions) const = 0;

	/// @brief Records NON-BLOCKING `CopyBufferToTexture` transfers for pending dirty heightmap/splat rectangles.
	///
	/// Uses a per-frame-slot persistently mapped `CpuToGpu` staging ring (lazily created on first call,
	/// zero `vkDeviceWaitIdle`, zero bump to `IRHI::GetBlockingUploadCount()`). Transitions touched textures
	/// `TextureState -> TransferDst`, copies packed dirty rects, and transitions back `TransferDst -> TextureState`.
	/// Regions that do not fit `MaxUploadBytes` remain pending for the next frame.
	///
	/// @param OutUploadedRegions Optional caller buffer receiving the regions uploaded in THIS pass (e.g. so the
	///                           caller can convert them to UV rects and call `IVirtualTextureService::MarkUvRectDirty`).
	/// @param OutUploadedCount   Optional count of regions actually uploaded in THIS pass.
	/// @return `true` when at least one dirty region was recorded and uploaded into `List`.
	[[nodiscard]] virtual bool RecordDirtyUploads(IRHI& Rhi, IRHICommandList& List,
		const FTerrainDirtyUploadDesc& Desc,
		std::span<FTerrainDirtyRegion> OutUploadedRegions = {},
		std::size_t* OutUploadedCount = nullptr) = 0;

	// ── Wave 1A: terrain collision (appended after `RecordDirtyUploads`: no vtable slot moved) ──
	//
	// The terrain is now standable geometry. Everything below is a THIN, EXPLICIT bridge: this plugin
	// never links `Physics.lib` and never names a physics type in this header. The service registration
	// itself lives in `Terrain/TerrainCollisionBridge.h` (header-only) and inside the module, where the
	// anonymous `Maho::GetPhysicsService()` probe resolves the service at RUN time. A process without
	// `Physics.dll` therefore behaves exactly as before: every one of these calls answers `false`, and the
	// terrain keeps rendering and sampling.

	/// @brief Exports the current height field as a PURE-NUMERIC collision surface (zero copies).
	///
	/// `OutDesc.Heights` borrows this terrain's own CPU height map, so the export is O(1) and always
	/// current -- but it also means the span is invalidated by `Shutdown` / `GenerateFantasyHeightmap`, and
	/// its CONTENTS change under a partial edit while the pointer stays valid.
	///
	/// @return `false` when the terrain has no live height field (never initialised / shut down).
	[[nodiscard]] virtual bool ExportHeightfieldCollisionDesc(FTerrainHeightfieldCollisionDesc& OutDesc) const = 0;

	/// @brief Registers this terrain's height field into the anonymous physics service ("one click").
	///
	/// Idempotent: registering twice replaces the previous body (the resolution / origin can never go
	/// stale), and a stale handle (physics hot-reloaded) is re-added instead of failing.
	/// @return `true` when a physics service is installed AND accepted the body; `false` when there is no
	///         `Physics.dll` in the process, or the terrain has no live field (both are safe no-ops).
	[[nodiscard]] virtual bool RegisterHeightfieldCollision(std::uint32_t LayerMask = 0xFFFFFFFFu) = 0;

	/// @brief Incrementally pushes one edited texel rectangle into the registered collision body.
	///
	/// This is called AUTOMATICALLY by `ApplyHeightDeltaRect` / `SetHeightRect` once a body is registered,
	/// so a sculpt stroke is collidable on the very next frame without a manual sync. It is public so a
	/// tool that writes `Heights` through `GetHeightmap()`-adjacent paths can still push the delta.
	///
	/// @return `false` when nothing is registered, the rect is empty / out of bounds, or physics rejected
	///         the region (then the body is left exactly as it was).
	[[nodiscard]] virtual bool SyncHeightfieldCollisionRegion(const FTerrainTexelRect& Rect) = 0;

	/// @brief Withdraws the collision body from the physics service (idempotent).
	[[nodiscard]] virtual bool ReleaseHeightfieldCollision() = 0;

	/// @brief `true` while a live collision body is registered with the current physics service.
	[[nodiscard]] virtual bool IsHeightfieldCollisionRegistered() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `Terrain.dll` is not installed).
[[nodiscard]] inline ITerrainService* GetTerrain() noexcept
{
	return GetService<ITerrainService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) The standard GLSL snippet (`KTerrainSurfaceGlsl`) every consumer stage includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The terrain surface model as GLSL, expression-for-expression identical to the CPU helpers above.
///
/// What a consuming stage must declare BEFORE this snippet:
/// nothing -- the snippet carries the `//@MAHO_UBO_BLOCK@` marker of the Set 0 frame block (`binding = 0`,
/// see `FTerrainGpuFrame`), which `KTerrainSurfaceParts` below turns into a `BlockDeclaration` part (the
/// generated `TerrainFrameBlock` declaration) exactly once, at compile time, and the per-stage resources
/// it does not own (`sampler2D uHeightmap` at binding 4, `uSplat0` at 5, `uSplat1` at 6 for the direct-draw
/// path; the `VirtualTexture` snippet's own page table / atlas / feedback ring for the RVT path) stay in
/// the stage, where they always were: a sampler is an image binding, not a parameter block, so no
/// `.block` describes it.
///
/// It provides:
///   - `TerrainWorldToUv` / `TerrainFetchBilinear` / `TerrainHeightAt` / `TerrainNormalAt`;
///   - `TerrainSplatAt` (bilinear, byte-exact with the CPU's `uint8 / 255` conversion);
///   - `TerrainEffectiveWeights` (the industrial Height-Lerp);
///   - `TerrainTriplanarWeights` / `TerrainSlopeBlend` / `TerrainDetailSample`;
///   - `TerrainBlendAlbedo` / `TerrainBlendRoughness`.
#include "Shaders/KTerrainSurfaceGlsl.glsl.h"

/// @brief The parts of `KTerrainSurfaceGlsl`: `[head][FRAME BLOCK][tail]`, positions from its ONE marker.
///
/// `MakeMarkedProgramParts` (plan item F2's shared construction primitive) converts the marker into a part
/// INDEX exactly ONCE, at COMPILE time, so from here on the position of the `TerrainFrameBlock`
/// declaration IS list element 1 -- there is no `Source.find(...)` in any production path.
///
/// `BlockPart` leaves `Binding` EMPTY on purpose: every terrain `.block` bakes a LITERAL `binding` into its
/// generated declaration (`KTerrainBlockGlsl` spells `binding = 0`), and this plugin has no
/// `GD_UBO_BINDING` token at all, so the assembler emits the declaration text and NOTHING else -- not the
/// `#undef` / `#define` pair a `std140`-via-macro plugin emits. That is what makes the assembled length
/// exactly the sum of the parts' lengths, and it is byte for byte what the legacy marker splice emitted.
inline constexpr auto KTerrainSurfaceParts = MakeMarkedProgramParts(KTerrainSurfaceGlsl,
	std::array<FShaderProgramPart, 1u>{ BlockPart(TerrainDetail::KTerrainBlockGlsl) });

static_assert(TerrainDetail::CountUboBlockMarkers(KTerrainSurfaceGlsl) == 1u,
	"the public terrain snippet carries EXACTLY one block marker: the frame block's, so its part table is "
	"[head][FRAME BLOCK][tail]");
static_assert(CountVersionDirectives(KTerrainSurfaceGlsl) == 0u,
	"`KTerrainSurfaceGlsl` is a SNIPPET, not a stage: the `#version` line belongs to the `Preamble` part "
	"`BuildTerrainGlsl` prepends, never to the snippet");
static_assert(KTerrainSurfaceParts.size() == 3u
		&& KTerrainSurfaceParts[0].Type == EShaderProgramPartType::SourceText
		&& KTerrainSurfaceParts[1].Type == EShaderProgramPartType::BlockDeclaration
		&& KTerrainSurfaceParts[1].Text == std::string_view(TerrainDetail::KTerrainBlockGlsl)
		&& KTerrainSurfaceParts[1].Binding.empty()
		&& KTerrainSurfaceParts[1].BindingMacro.empty()
		&& KTerrainSurfaceParts[2].Type == EShaderProgramPartType::SourceText,
	"part 1 IS the generated `TerrainFrameBlock` declaration, with NO binding token: a terrain `.block` "
	"carries a literal `binding`, so the assembler must splice the text alone");

/// @brief `#version 450\n` + `KTerrainSurfaceParts` + `Body`, with every parameter block in its place.
///
/// The one canonical way to assemble a terrain-consuming stage: the CPU reference and every shader share
/// the snippet by text, so a kernel that calls `TerrainEffectiveWeights` and one that calls
/// `TerrainBlendAlbedo` can never disagree about the blend.
///
/// HOW IT IS ASSEMBLED (after F2): the prologue is ONE `Preamble` part, the snippet is the STATIC part
/// table above (its frame-block declaration at element 1), and `Body` is appended through
/// `AppendMarkedProgramParts`, which converts the body's own markers into `BlockDeclaration` parts IN
/// SOURCE ORDER and is FATAL on a marker/block count mismatch. `AssembleShaderProgram` then validates the
/// list (exactly one `Preamble`, first; the ONE `#version`; no duplicated text) and appends it. Nothing is
/// searched, and the caller's body is appended ONCE, at the end.
///
/// The byte order is the pre-F2 order, which is why the migration changed no shader text:
///
///     [Preamble "#version 450\n"] [snippet head] [FRAME BLOCK] [snippet tail]
///                                 [body head] [BODY BLOCK 0] ... [body tail]
///
/// `BodyBlocks` is empty for a stage that reads the frame block only, one entry for the vertex / shadow /
/// bake stages (`{ KTerrainPatchBlockGlsl }` etc.) -- see `TerrainShaders.h`, which also pins each stage's
/// marker count with a `static_assert` and describes the five static stages as descs.
///
/// @param Body        the stage body (its own markers included).
/// @param BodyBlocks  the generated blocks of `Body`'s markers, in source order.
[[nodiscard]] inline std::string BuildTerrainGlsl(std::string_view Body,
	std::span<const std::string_view> BodyBlocks = {})
{
	std::vector<FShaderProgramPart> Parts;
	Parts.reserve(1u + KTerrainSurfaceParts.size() + 2u * BodyBlocks.size() + 1u);

	// The ONE `#version`, first: glslang accepts the directive only as the first token of a stage.
	Parts.push_back(PreamblePart("#version 450\n"));

	// The shared snippet, with the frame block AT ITS POSITION (element 1 of the table).
	for (const FShaderProgramPart& Part : KTerrainSurfaceParts)
	{
		Parts.push_back(Part);
	}

	// The caller's blocks, in ITS marker order. `BlockPart` with no `Binding`: a terrain `.block` carries a
	// literal `binding`, so no `#define` line is emitted and the assembled length stays the parts' sum.
	std::vector<FShaderProgramPart> BlockParts;
	BlockParts.reserve(BodyBlocks.size());
	for (const std::string_view Glsl : BodyBlocks)
	{
		BlockParts.push_back(BlockPart(Glsl));
	}
	AppendMarkedProgramParts(Parts, Body, BlockParts);

	const FShaderProgramDesc Desc{ "Terrain.DynamicStage", EShaderStageType::Compute, Parts };
	return AssembleShaderProgram(Desc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-desc assembly of `BuildTerrainGlsl`, kept VERBATIM as the
///        byte-level ORACLE of `Samples/Sandbox/Private/B4_TerrainTests.h`.
///
/// It is the code the desc replaced, down to the `reserve`, the append order, the fixed-size block list and
/// the marker splice (`TerrainDetail::SubstituteBlockMarkers`, the plugin's last runtime marker search).
/// The Sandbox asserts that `BuildTerrainGlsl(Body, Blocks)` and this function produce the same LENGTH, the
/// same BYTES and the same SHA-256 for the same input, which is how "moving the assembly onto a
/// `FShaderProgramDesc` changed no shader text" is a CI result instead of a claim.
///
/// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes it together
/// with them, at which point there is no text to reconcile against.
/// @param Body        the same body `BuildTerrainGlsl` appends.
/// @param BodyBlocks  the same generated blocks `BuildTerrainGlsl` splices.
[[nodiscard]] inline std::string BuildTerrainGlslLegacy(std::string_view Body,
	std::span<const std::string_view> BodyBlocks = {})
{
	std::string Source;
	Source.reserve(std::strlen(KTerrainSurfaceGlsl) + Body.size()
		+ std::strlen(TerrainDetail::KTerrainBlockGlsl) + 64u);
	Source += "#version 450\n";
	Source += KTerrainSurfaceGlsl;
	Source += Body;

	// The frame block always comes first: its marker is the snippet's, i.e. it precedes every body marker
	// in the assembled text. A stage cannot declare more than one extra block today; the check keeps the
	// fixed-size list below honest if one ever does.
	std::array<std::string_view, 2> Blocks{ std::string_view{ TerrainDetail::KTerrainBlockGlsl }, {} };
	MAHO_CHECKF(BodyBlocks.size() < Blocks.size(),
		"BuildTerrainGlsl: a terrain stage may declare at most one block besides the frame block");
	for (std::size_t Index = 0; Index < BodyBlocks.size(); ++Index)
	{
		Blocks[Index + 1u] = BodyBlocks[Index];
	}
	TerrainDetail::SubstituteBlockMarkers(Source,
		std::span<const std::string_view>(Blocks.data(), 1u + BodyBlocks.size()));
	return Source;
}

} // namespace Maho
