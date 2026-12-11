/// @file
/// @brief The COMPILE-TIME CONTRACT between `GPUDriven`'s shading ABI and `Plugins/Rendering/Material`'s material ABI.
///
/// Why this file exists (and why it is the only one allowed to include a `Material` header):
///
///   `GPUDriven` speaks an ordinal ABI. `FGPUDrivenMaterialGpu` stores the shading model and the blend mode
///   as two plain `uint`s, and the fragment stage dispatches on those two words with `if` ladders in GLSL.
///   `Plugins/Rendering/Material` owns the AUTHORITY for those numbers (`EShadingModelType` /
///   `EMaterialBlendModeType`, `MaterialTypes.h:96-116`), but it is a separate plugin and `GPUDriven`'s
///   `Public/` headers must not pull it in -- a geometry plugin has no business dragging a material
///   schema into every consumer's translation unit.
///
///   So the two enumerators are a deliberate, documented MIRROR. A mirror is only safe when it cannot
///   drift, and that is exactly what this header buys: one `static_assert` per value, on BOTH sides, so a
///   re-order / insertion / renumber on either side is a COMPILE ERROR here instead of a level that
///   silently re-shades itself. Before Gap #1 the mirror was 5-values-vs-7-values (`GPUDriven` said
///   `Unlit == 3`, the authority said `WaterOptical == 3`), i.e. every water surface rendered as an
///   unlit emissive plate and every unlit surface as water -- a drift no `static_assert` was watching.
///
/// Cost of including this header: an include path (`Material.Interfaces` is HEADER-ONLY) plus the standard
/// library. NOT ONE BYTE of `Material.lib` is linked, so `dumpbin /DEPENDENTS GPUDriven.dll` still reads
/// `MahoCore.dll + CRT + KERNEL32.dll`.
///
/// @note `Private/` on purpose: no consumer of `GPUDriven` may name these asserts, and nothing in
///       `Public/` may include this header.
#pragma once

#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/MaterialTileBinning.h>

// The authority's headers. HEADER-ONLY (`Material.Interfaces`), never `Material.lib`. Only
// `MaterialTypes.h` is needed: it is self-contained (core / math / RHI value headers) and it is the file
// that actually OWNS the two enumerators this bridge pins.
#include <Material/MaterialTypes.h>

#include <cstdint>

namespace Maho
{
namespace GPUDrivenMaterialBridgeDetail
{

/// @brief `true` when the two ordinals are the same number (used to keep the asserts readable).
template <typename TLhs, typename TRhs>
[[nodiscard]] constexpr bool SameOrdinal(TLhs Lhs, TRhs Rhs) noexcept
{
	return static_cast<std::uint32_t>(Lhs) == static_cast<std::uint32_t>(Rhs);
}

} // namespace GPUDrivenMaterialBridgeDetail

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The SHADING MODEL: 7 values, `EGPUDrivenShadingModelType` === `Maho::EShadingModelType`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// One assert per value (never a loop, never a runtime test): the message NAMES the model, so a failure
// reads as "WaterOptical moved", not as "some ordinal changed".

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenShadingModelType::DefaultLit,
				  EShadingModelType::DefaultLit),
	"SHADING-MODEL ABI DRIFT: `EGPUDrivenShadingModelType::DefaultLit` must stay equal to "
	"`Maho::EShadingModelType::DefaultLit` (0)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenShadingModelType::StylizedToon,
				  EShadingModelType::StylizedToon),
	"SHADING-MODEL ABI DRIFT: `EGPUDrivenShadingModelType::StylizedToon` must stay equal to "
	"`Maho::EShadingModelType::StylizedToon` (1)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenShadingModelType::SubsurfaceFoliage,
				  EShadingModelType::SubsurfaceFoliage),
	"SHADING-MODEL ABI DRIFT: `EGPUDrivenShadingModelType::SubsurfaceFoliage` must stay equal to "
	"`Maho::EShadingModelType::SubsurfaceFoliage` (2)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenShadingModelType::WaterOptical,
				  EShadingModelType::WaterOptical),
	"SHADING-MODEL ABI DRIFT: `EGPUDrivenShadingModelType::WaterOptical` must stay equal to "
	"`Maho::EShadingModelType::WaterOptical` (3)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenShadingModelType::TranslucentGlass,
				  EShadingModelType::TranslucentGlass),
	"SHADING-MODEL ABI DRIFT: `EGPUDrivenShadingModelType::TranslucentGlass` must stay equal to "
	"`Maho::EShadingModelType::TranslucentGlass` (4)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenShadingModelType::Unlit,
				  EShadingModelType::Unlit),
	"SHADING-MODEL ABI DRIFT: `EGPUDrivenShadingModelType::Unlit` must stay equal to "
	"`Maho::EShadingModelType::Unlit` (5). It was `3` before Gap #1, which is exactly the drift this "
	"assert exists to make impossible");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenShadingModelType::CustomLighting,
				  EShadingModelType::CustomLighting),
	"SHADING-MODEL ABI DRIFT: `EGPUDrivenShadingModelType::CustomLighting` must stay equal to "
	"`Maho::EShadingModelType::CustomLighting` (6)");

/// @brief The two enumerators must also agree about how MANY values they have.
static_assert(KGPUDrivenShadingModelCount == static_cast<std::uint32_t>(EShadingModelType::Count),
	"SHADING-MODEL ABI DRIFT: `KGPUDrivenShadingModelCount` must equal "
	"`static_cast<std::uint32_t>(Maho::EShadingModelType::Count)` (7)");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The BLEND MODE: 5 values, `EGPUDrivenBlendModeType` === `Maho::EMaterialBlendModeType`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The TWO new values (`Additive`, `PremultipliedAlpha`) are not cosmetic: `ERHIBlendModeType` already
// ships both recipes, so a material authored as an additive glow card must reach the additive PSO rather
// than being folded onto `Translucent` (which is what the pre-Gap-#1 parser did).

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenBlendModeType::Opaque,
				  EMaterialBlendModeType::Opaque),
	"BLEND-MODE ABI DRIFT: `EGPUDrivenBlendModeType::Opaque` must stay equal to "
	"`Maho::EMaterialBlendModeType::Opaque` (0)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenBlendModeType::Masked,
				  EMaterialBlendModeType::Masked),
	"BLEND-MODE ABI DRIFT: `EGPUDrivenBlendModeType::Masked` must stay equal to "
	"`Maho::EMaterialBlendModeType::Masked` (1)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenBlendModeType::Translucent,
				  EMaterialBlendModeType::Translucent),
	"BLEND-MODE ABI DRIFT: `EGPUDrivenBlendModeType::Translucent` must stay equal to "
	"`Maho::EMaterialBlendModeType::Translucent` (2)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenBlendModeType::Additive,
				  EMaterialBlendModeType::Additive),
	"BLEND-MODE ABI DRIFT: `EGPUDrivenBlendModeType::Additive` must stay equal to "
	"`Maho::EMaterialBlendModeType::Additive` (3)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenBlendModeType::PremultipliedAlpha,
				  EMaterialBlendModeType::PremultipliedAlpha),
	"BLEND-MODE ABI DRIFT: `EGPUDrivenBlendModeType::PremultipliedAlpha` must stay equal to "
	"`Maho::EMaterialBlendModeType::PremultipliedAlpha` (4)");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The VERTEX FACTORY route: `EGPUDrivenVertexFactoryRoute` === `Maho::EVertexFactoryType`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `MaterialTileBinning.h` mirrors these as plain constants (a `.ush` cannot see a C++ enum, and the
// classify kernel compares a route bit). The mirror is checked HERE, once, for all six values.

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenVertexFactoryRoute::LocalMesh,
				  EVertexFactoryType::LocalMesh),
	"VERTEX-FACTORY ABI DRIFT: `EGPUDrivenVertexFactoryRoute::LocalMesh` must equal "
	"`Maho::EVertexFactoryType::LocalMesh` (0)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenVertexFactoryRoute::GpuDrivenCluster,
				  EVertexFactoryType::GpuDrivenCluster),
	"VERTEX-FACTORY ABI DRIFT: `EGPUDrivenVertexFactoryRoute::GpuDrivenCluster` must equal "
	"`Maho::EVertexFactoryType::GpuDrivenCluster` (1)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenVertexFactoryRoute::TerrainCdlod,
				  EVertexFactoryType::TerrainCdlod),
	"VERTEX-FACTORY ABI DRIFT: `EGPUDrivenVertexFactoryRoute::TerrainCdlod` must equal "
	"`Maho::EVertexFactoryType::TerrainCdlod` (2)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenVertexFactoryRoute::FoliageInstanced,
				  EVertexFactoryType::FoliageInstanced),
	"VERTEX-FACTORY ABI DRIFT: `EGPUDrivenVertexFactoryRoute::FoliageInstanced` must equal "
	"`Maho::EVertexFactoryType::FoliageInstanced` (3)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenVertexFactoryRoute::WaterGerstner,
				  EVertexFactoryType::WaterGerstner),
	"VERTEX-FACTORY ABI DRIFT: `EGPUDrivenVertexFactoryRoute::WaterGerstner` must equal "
	"`Maho::EVertexFactoryType::WaterGerstner` (4)");

static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenVertexFactoryRoute::SkinnedMesh,
				  EVertexFactoryType::SkinnedMesh),
	"VERTEX-FACTORY ABI DRIFT: `EGPUDrivenVertexFactoryRoute::SkinnedMesh` must equal "
	"`Maho::EVertexFactoryType::SkinnedMesh` (5)");

/// @brief How many routes / factories the two sides agree on.
static_assert(GPUDrivenMaterialBridgeDetail::SameOrdinal(EGPUDrivenVertexFactoryRoute::Count,
				  EVertexFactoryType::Count),
	"VERTEX-FACTORY ABI DRIFT: `EGPUDrivenVertexFactoryRoute::Count` must equal "
	"`static_cast<std::uint32_t>(Maho::EVertexFactoryType::Count)` (6)");

} // namespace Maho