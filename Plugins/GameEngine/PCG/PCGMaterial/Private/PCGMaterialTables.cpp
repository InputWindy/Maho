/// @file
/// @brief The two static tables `PCGMaterial.dll` registers at `Initialize`: the 29 procedural texture
///        SETS (the reference material-set table) and the 48 NAMED PBR PRESETS (the reference preset
///        table), transcribed value for value.
///
/// Why a table and not code: everything in here is DATA (a name, a kernel id, four floats of noise
/// parameters and a colour). Keeping it as a `constexpr` array means `Initialize` cannot drift from the
/// reference numbers, a new material is one row, and the whole surface is inspectable in one screen.
///
/// The preset rows use C++20 DESIGNATED initializers on purpose: a row then names only what it
/// overrides, and every omitted field falls back to the reference factory's default — exactly how the
/// reference table reads. (A positional `{}` would have zero-initialized the member instead of applying
/// its default, which is the one trap this style avoids.)

#include "PCGMaterialInternal.h"

#include <array>

namespace Maho::PCGMaterial
{

namespace
{

/// @brief The 29 procedural sets. Columns: Name, kernel, `size` (m of one UV tile), `tile` X / Y,
///        `bump` (Sobel strength), `seed`, `uP.x`.
///
/// The reference table's `tile` is a scalar for most sets and a pair for the two anisotropic ones
/// (`corrugated` 0.762 x 2.286, `tire` 0.5 x 0.3), which is why the pair is stored as two floats.
constexpr std::array<FPCGSetDesc, 29> KSetTable = { {
	{ "asphalt",      EPCGSurfType::Asphalt,    1.00f, 2.000f, 2.000f,  1.60f,  1.0f, 0.50f },
	{ "concrete",     EPCGSurfType::Concrete,   1.00f, 3.000f, 3.000f,  2.50f,  1.0f, 0.50f },
	{ "brick",        EPCGSurfType::Brick,      0.50f, 1.800f, 1.800f,  6.00f,  1.0f, 0.50f },
	{ "epoxy",        EPCGSurfType::Epoxy,      0.50f, 4.000f, 4.000f,  3.00f,  1.0f, 0.50f },
	{ "paint",        EPCGSurfType::Paint,      1.00f, 2.500f, 2.500f,  2.50f,  1.0f, 0.50f },
	{ "hull",         EPCGSurfType::Hull,       0.50f, 4.000f, 4.000f, 12.00f,  1.0f, 0.50f },
	{ "galv",         EPCGSurfType::Galv,       0.50f, 1.000f, 1.000f,  0.80f,  1.0f, 0.50f },
	{ "metal",        EPCGSurfType::Metal,      0.50f, 1.000f, 1.000f,  0.50f,  1.0f, 1.00f },
	{ "brushed",      EPCGSurfType::Brushed,    0.50f, 0.500f, 0.500f,  0.40f,  1.0f, 0.50f },
	{ "rust",         EPCGSurfType::Rust,       0.50f, 1.200f, 1.200f,  3.00f,  1.0f, 0.50f },
	{ "diamond",      EPCGSurfType::Diamond,    0.50f, 0.500f, 0.500f,  2.00f,  1.0f, 0.50f },
	{ "corrugated",   EPCGSurfType::Corrugated, 0.50f, 0.762f, 2.286f, 19.00f,  1.0f, 0.50f },
	{ "chainlink",    EPCGSurfType::Chainlink,  0.50f, 0.500f, 0.500f,  5.00f,  1.0f, 0.50f },
	{ "hazard",       EPCGSurfType::Hazard,     0.50f, 1.000f, 1.000f,  2.50f,  1.0f, 0.50f },
	{ "gunmetal",     EPCGSurfType::Gunmetal,   0.50f, 0.250f, 0.250f,  0.30f,  1.0f, 0.60f },
	{ "anodized",     EPCGSurfType::Gunmetal,   0.50f, 0.250f, 0.250f,  0.25f, 11.0f, 0.20f },
	{ "polymer",      EPCGSurfType::Polymer,    0.25f, 0.100f, 0.100f,  0.40f,  1.0f, 0.50f },
	{ "carbon",       EPCGSurfType::Carbon,     0.25f, 0.050f, 0.050f,  0.50f,  1.0f, 0.50f },
	{ "fabric",       EPCGSurfType::Fabric,     0.25f, 0.050f, 0.050f,  0.40f,  1.0f, 0.50f },
	{ "armor",        EPCGSurfType::Armor,      0.50f, 0.500f, 0.500f,  0.80f,  1.0f, 0.50f },
	{ "wood",         EPCGSurfType::Wood,       0.50f, 1.200f, 1.200f,  2.60f,  1.0f, 0.50f },
	{ "plastic",      EPCGSurfType::Plastic,    0.50f, 1.000f, 1.000f,  1.00f,  1.0f, 0.50f },
	{ "tarp",         EPCGSurfType::Tarp,       0.50f, 1.500f, 1.500f, 20.00f,  1.0f, 0.50f },
	{ "cardboard",    EPCGSurfType::Cardboard,  0.50f, 1.000f, 1.000f,  0.80f,  1.0f, 0.50f },
	{ "rope",         EPCGSurfType::Rope,       0.25f, 0.100f, 0.100f,  4.00f,  1.0f, 0.50f },
	{ "tire",         EPCGSurfType::Tire,       0.50f, 0.500f, 0.300f,  7.00f,  1.0f, 0.50f },
	{ "glass",        EPCGSurfType::Glass,      0.50f, 1.500f, 1.500f,  1.50f,  1.0f, 0.30f },
	{ "glass_dirty",  EPCGSurfType::Glass,      0.50f, 1.500f, 1.500f,  1.50f, 40.0f, 1.00f },
	{ "water",        EPCGSurfType::Water,      0.25f, 4.000f, 4.000f, 30.00f,  1.0f, 0.50f },
} };

// The reference table's shared wet / macro parameter tuples, named so a preset row reads like the
// reference: `kc` = painted steel (rain-beaded), `aa` = galvanised / bare metal, `uA` = heavy rust,
// `i1` = industrial plastic, `u3` = pallet wood, `s1` = "never wet" (glass, water), `o1` / `r1` / `a1`
// = the asphalt-like / brushed-like / glass-like macro budgets.
constexpr FVec4 KcWet{ 0.05f, 0.62f, 0.65f, 0.70f };
constexpr FVec4 KaWet{ 0.00f, 0.70f, 0.55f, 0.50f };
constexpr FVec4 KuWet{ 0.30f, 0.60f, 0.55f, 0.00f };
constexpr FVec4 KiWet{ 0.08f, 0.62f, 0.60f, 0.50f };
constexpr FVec4 Ku3Wet{ 0.40f, 0.50f, 0.60f, 0.00f };
constexpr FVec4 Ks1Wet{ 0.00f, 1.00f, 0.00f, 0.00f };
constexpr FVec4 Ko1Macro{ 0.22f, 0.12f, 0.35f, 0.35f };
constexpr FVec4 Kr1Macro{ 0.07f, 0.06f, 3.00f, 0.00f };
constexpr FVec4 Ka1Macro{ 0.00f, 0.00f, 1.00f, 0.00f };
constexpr FVec4 KPaintMacro{ 0.20f, 0.16f, 0.40f, 0.45f };
constexpr FVec4 KGunmetalWet{ 0.00f, 0.75f, 0.60f, 0.50f };
constexpr FVec4 KGunmetalMacro{ 0.08f, 0.06f, 6.00f, 0.00f };
constexpr FVec4 KPolymerWet{ 0.00f, 0.70f, 0.60f, 0.50f };
constexpr FVec4 KPolymerMacro{ 0.06f, 0.06f, 6.00f, 0.00f };

/// @brief The 48 named presets (reference `l1`), in registration order.
constexpr std::array<FPCGPresetDesc, 48> KPresetTable = { {
	{ .Name = "asphalt", .SetName = "asphalt", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = { 0.45f, 0.30f, 0.50f, 0.00f }, .MacroParams = Ko1Macro },
	{ .Name = "concrete", .SetName = "concrete", .TintType = EPCGMaterialTintType::Multiply,
		.MacroParams = Ko1Macro },
	{ .Name = "concrete_dirty", .SetName = "concrete", .TintType = EPCGMaterialTintType::Multiply,
		.BaseColorSrgb = 13616822u, .MacroParams = { 0.30f, 0.15f, 0.35f, 0.90f } },
	{ .Name = "concrete_painted", .SetName = "concrete", .TintType = EPCGMaterialTintType::ConcreteTint,
		.BaseColorSrgb = 9343638u, .RoughnessScale = 0.90f,
		.WetParams = { 0.15f, 0.55f, 0.60f, 0.30f }, .MacroParams = { 0.14f, 0.10f, 0.50f, 0.30f } },
	{ .Name = "brick", .SetName = "brick", .TintType = EPCGMaterialTintType::Multiply },
	{ .Name = "floor_epoxy", .SetName = "epoxy", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = { 0.04f, 0.75f, 0.40f, 0.00f }, .MacroParams = { 0.12f, 0.20f, 0.45f, 0.25f } },

	// paint_* : the reference factory `Xa(colour)` = tint 1 (paint overlay) + `kc` wet + a paint macro
	// budget, which is exactly what the eight colours below share.
	{ .Name = "paint_red", .SetName = "paint", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 8200729u, .WetParams = KcWet, .MacroParams = KPaintMacro },
	{ .Name = "paint_blue", .SetName = "paint", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 2047846u, .WetParams = KcWet, .MacroParams = KPaintMacro },
	{ .Name = "paint_green", .SetName = "paint", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 2906692u, .WetParams = KcWet, .MacroParams = KPaintMacro },
	{ .Name = "paint_yellow", .SetName = "paint", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 12159516u, .WetParams = KcWet, .MacroParams = KPaintMacro },
	{ .Name = "paint_orange", .SetName = "paint", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 11751962u, .WetParams = KcWet, .MacroParams = KPaintMacro },
	{ .Name = "paint_white", .SetName = "paint", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 12172214u, .WetParams = KcWet, .MacroParams = KPaintMacro },
	{ .Name = "paint_grey", .SetName = "paint", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 5922920u, .WetParams = KcWet, .MacroParams = KPaintMacro },
	{ .Name = "paint_teal", .SetName = "paint", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 2055523u, .WetParams = KcWet, .MacroParams = KPaintMacro },

	{ .Name = "steel_galv", .SetName = "galv", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = KaWet },
	{ .Name = "steel_dark", .SetName = "metal", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 4014406u, .RoughnessScale = 1.15f, .WetParams = KaWet },
	{ .Name = "steel_worn", .SetName = "metal", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 9080466u, .RoughnessScale = 0.90f, .WetParams = KaWet },
	{ .Name = "steel_bare", .SetName = "brushed", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 11843771u, .WetParams = KaWet, .MacroParams = Kr1Macro },
	{ .Name = "steel_rust", .SetName = "rust", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = KuWet },
	{ .Name = "diamond_plate", .SetName = "diamond", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = KaWet },
	{ .Name = "corrugated_roof", .SetName = "corrugated", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = KaWet },
	{ .Name = "chainlink", .SetName = "chainlink", .TintType = EPCGMaterialTintType::AlphaMask,
		.WetParams = Ks1Wet, .MacroParams = Ka1Macro, .bAlphaCut = true, .bDoubleSided = true },
	{ .Name = "aluminium", .SetName = "brushed", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 12896459u, .RoughnessScale = 1.15f, .WetParams = KaWet,
		.MacroParams = Kr1Macro },
	{ .Name = "brass", .SetName = "brushed", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 12753477u, .RoughnessScale = 0.90f, .WetParams = KaWet,
		.MacroParams = { 0.10f, 0.08f, 20.00f, 0.00f } },
	{ .Name = "hazard_stripes", .SetName = "hazard", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = KcWet },
	{ .Name = "gunmetal", .SetName = "gunmetal", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 2764081u, .WetParams = KGunmetalWet, .MacroParams = KGunmetalMacro },
	{ .Name = "anodized_black", .SetName = "anodized", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 1184790u, .RoughnessScale = 0.72f, .MetalnessScale = 0.90f,
		.WetParams = KGunmetalWet, .MacroParams = KPolymerMacro },

	{ .Name = "polymer_black", .SetName = "polymer", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 1513498u, .WetParams = KPolymerWet, .MacroParams = KPolymerMacro },
	{ .Name = "polymer_tan", .SetName = "polymer", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 7299144u, .WetParams = KPolymerWet, .MacroParams = KPolymerMacro },
	{ .Name = "rubber", .SetName = "polymer", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 1052688u, .RoughnessScale = 1.40f,
		.WetParams = { 0.05f, 0.60f, 0.60f, 0.40f }, .MacroParams = KPolymerMacro },
	{ .Name = "carbon", .SetName = "carbon", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = { 0.00f, 0.80f, 0.60f, 0.50f }, .MacroParams = KPolymerMacro },
	{ .Name = "glove_fabric", .SetName = "fabric", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 2303530u, .WetParams = { 0.30f, 0.70f, 0.60f, 0.00f },
		.MacroParams = { 0.08f, 0.04f, 8.00f, 0.00f } },
	{ .Name = "armor_white", .SetName = "armor", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 11449528u, .WetParams = KcWet, .MacroParams = { 0.08f, 0.08f, 2.50f, 0.15f } },
	{ .Name = "armor_orange", .SetName = "armor", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 12670234u, .WetParams = KcWet, .MacroParams = { 0.08f, 0.08f, 2.50f, 0.15f } },
	{ .Name = "wood_pallet", .SetName = "wood", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = Ku3Wet, .MacroParams = { 0.20f, 0.10f, 0.90f, 0.40f } },
	{ .Name = "wood_dark", .SetName = "wood", .TintType = EPCGMaterialTintType::Multiply,
		.BaseColorSrgb = 9074794u, .WetParams = Ku3Wet, .MacroParams = { 0.20f, 0.10f, 0.90f, 0.40f } },
	{ .Name = "plastic_blue", .SetName = "plastic", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 1920134u, .WetParams = KiWet },
	{ .Name = "plastic_red", .SetName = "plastic", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 9314074u, .WetParams = KiWet },
	{ .Name = "plastic_grey", .SetName = "plastic", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 4935508u, .WetParams = KiWet },
	{ .Name = "tarp", .SetName = "tarp", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 3885626u, .WetParams = KiWet, .MacroParams = { 0.10f, 0.10f, 1.20f, 0.20f } },
	{ .Name = "cardboard", .SetName = "cardboard", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = { 0.40f, 0.75f, 0.60f, 0.00f } },
	{ .Name = "rope", .SetName = "rope", .TintType = EPCGMaterialTintType::Multiply,
		.MacroParams = Kr1Macro },
	{ .Name = "tire", .SetName = "tire", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = { 0.10f, 0.60f, 0.60f, 0.30f }, .MacroParams = Kr1Macro },
	{ .Name = "glass", .SetName = "glass", .TintType = EPCGMaterialTintType::AlphaMask,
		.WetParams = Ks1Wet, .MacroParams = Ka1Macro, .bTransparent = true },
	{ .Name = "glass_dirty", .SetName = "glass_dirty", .TintType = EPCGMaterialTintType::AlphaMask,
		.WetParams = Ks1Wet, .MacroParams = Ka1Macro, .bTransparent = true },
	{ .Name = "hull_paint", .SetName = "hull", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 1778219u, .WetParams = KcWet, .MacroParams = Ko1Macro },
	{ .Name = "hull_red", .SetName = "hull", .TintType = EPCGMaterialTintType::PaintOverlay,
		.BaseColorSrgb = 6233880u, .WetParams = KcWet, .MacroParams = Ko1Macro },
	{ .Name = "water_dark", .SetName = "water", .TintType = EPCGMaterialTintType::Multiply,
		.WetParams = Ks1Wet, .MacroParams = Ka1Macro },
} };

} // namespace

std::span<const FPCGSetDesc> GetSetTable() noexcept
{
	return KSetTable;
}

std::span<const FPCGPresetDesc> GetPresetTable() noexcept
{
	return KPresetTable;
}

} // namespace Maho::PCGMaterial