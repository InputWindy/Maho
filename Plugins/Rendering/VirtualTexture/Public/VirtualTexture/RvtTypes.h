/// @file
/// @brief Runtime Virtual Texture CPU/GPU data contracts (UE 5.6 `VT/RuntimeVirtualTexture.h`,
///        `VirtualTextureCommon.ush` and `RuntimeVirtualTextureComponent.cpp` equivalents).
///
/// The value types in this file are dependency-free: `Math` plus the C++ standard library. GPU
/// resources, the service and the session live in `IRuntimeVirtualTexture.h`; this header is safe to
/// include from a tool, a cook or a test with no device installed.
///
/// Coordinate convention (docs: `Plugins/Foundation/Math/Public/Math/IMath.h`): right-handed Y-up,
/// horizontal plane `(X, Z)` and height axis `+Y`. A volume's `AxisX` / `AxisZ` are horizontal unit
/// vectors; the default `{1,0,0}` / `{0,0,1}` matches the terrain `(X, Z)` plane.
#pragma once

#include <Math/IMath.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho
{

// The GPU records below are mirrored by the seven storage-buffer `.block` files under
// `Private/Shaders/Blocks/`; `maho_generate_ubo_layout` emits those generated headers from the
// SAME std430 pass that produces the GLSL declarations, so these constants and the shader's
// `layout(offset = N)` cannot disagree. The `GeneratedUboLayout/` directory is exported on
// `VirtualTexture.Interfaces`, so every consumer of this public header can resolve them. The
// `static_assert`s beside each record pin the compiler's own `offsetof` against them: a reorder
// of a `.block` becomes a build failure instead of a scrambled GPU record.
#include "RvtHeightmap.generated.h"
#include "RvtWeightmap.generated.h"
#include "RvtLayerParams.generated.h"
#include "RvtPageTable.generated.h"
#include "RvtQueries.generated.h"
#include "RvtOutputs.generated.h"
#include "RvtFeedback.generated.h"

/// Frozen maximum number of splat layers a bake / sample pass may read.
inline constexpr std::uint32_t KRvtMaxLayers = 16;

/// Maximum page-table mip levels. `256x256` virtual pages need levels `0..8` (9 levels).
inline constexpr std::uint32_t KRvtMaxMipLevels = 9;

/// Page-table storage is a flat `uint32_t[]`: the first `KRvtMaxMipLevels` words are the per-mip
/// start offsets (in words), followed by the row-major entries of every mip.
inline constexpr std::uint32_t KRvtPageTableHeaderWords = KRvtMaxMipLevels;

/// Upper clamp of the normalised virtual UV (UE 5.6 `VirtualTextureCommon.ush:113-124`): clamping to
/// `1.0` would let `uint(UV * SizeInPages)` select one page past the end.
inline constexpr float KRvtUvMax = 1.0f - 1.0f / 65536.0f;

/// The RVT volume: an oriented horizontal rectangle swept between `MinY` and `MaxY`.
///
/// Unlike UE's `Z`-up landscape, Maho stores the height range in Y (`FVec3::Y`) and keeps the world
/// horizontal plane in `(X, Z)`. Every consumer must derive `MinY` / `MaxY` from the SAME bounds the
/// volume is built from; the 16-bit quantisation step is `HeightRange / 65535`.
struct FRvtVolumeDesc
{
	FVec3 Origin{};
	FVec3 AxisX{ 1.0f, 0.0f, 0.0f };
	FVec3 AxisZ{ 0.0f, 0.0f, 1.0f };
	FVec2 SizeXZ{ 1.0f, 1.0f };
	float MinY = 0.0f;
	float MaxY = 1.0f;

	/// UE `RuntimeVirtualTextureComponent.cpp:334-343`: shift the volume by half a virtual texel so
	/// the virtual texel grid snaps onto the authored world grid. Both the CPU oracle and the shader
	/// apply exactly this offset before the address clamp.
	bool bSnapHalfTexel = false;

	/// Linear height range; `1e-3` matches UE's `max(Bounds.Max.Z - Bounds.Min.Z, 1)` guard, expressed
	/// in the metre units this engine uses (`RuntimeVirtualTextureRender.cpp:2429-2431`).
	[[nodiscard]] float HeightRange() const noexcept
	{
		const float Range = MaxY - MinY;
		return Range > 1e-3f ? Range : 1e-3f;
	}

	[[nodiscard]] bool IsValid() const noexcept
	{
		const bool bFinite = std::isfinite(Origin.X) && std::isfinite(Origin.Y)
			&& std::isfinite(Origin.Z) && std::isfinite(AxisX.X) && std::isfinite(AxisX.Y)
			&& std::isfinite(AxisX.Z) && std::isfinite(AxisZ.X) && std::isfinite(AxisZ.Y)
			&& std::isfinite(AxisZ.Z) && std::isfinite(SizeXZ.X) && std::isfinite(SizeXZ.Y)
			&& std::isfinite(MinY) && std::isfinite(MaxY);
		return bFinite && AxisX.LengthSq() > 0.0f && AxisZ.LengthSq() > 0.0f && SizeXZ.X > 0.0f
			&& SizeXZ.Y > 0.0f && MaxY > MinY;
	}
};

/// RVT description (`URuntimeVirtualTexture` producer description + page pool settings).
struct FRvtConfig
{
	/// Power-of-two virtual page grid (the tests use small grids; the shipped default is 16x16).
	std::uint32_t VirtualPagesX = 16;
	std::uint32_t VirtualPagesY = 16;

	/// Interior tile resolution per physical page (UE default 128 or 256) and the border texel count
	/// for the bilinear footprint (UE default 4, `RuntimeVirtualTexture.h:129-132`).
	std::uint32_t TileSize = 128;
	std::uint32_t BorderSize = 4;

	/// Physical page cache slots, INCLUDING slot 0 which is reserved as the "no physical page"
	/// sentinel (UE `TexturePagePool.cpp:10`). Usable slots are `1 .. PhysicalPoolPages - 1`.
	std::uint32_t PhysicalPoolPages = 16;

	/// Maximum page-table mip levels; the session derives the full power-of-two chain from the
	/// virtual page grid and clamps this value to that chain.
	std::uint32_t MaxMipLevels = KRvtMaxMipLevels;

	/// Feedback ring capacity in 32-bit requests (the GPU buffer is `1 + capacity` words).
	std::uint32_t FeedbackCapacity = 4096;

	/// Query / output array capacity of one sample pass.
	std::uint32_t SampleCapacity = 1024;

	/// 4-bit page-table space identifier carried in feedback bits 28..31.
	std::uint32_t SpaceId = 0;

	/// Deterministic fallback attributes used while a page is not mapped. Never black / white noise.
	FVec3 FallbackBaseColor{ 0.5f, 0.5f, 0.5f };
	float FallbackRoughness = 0.5f;
	float FallbackSpecular = 0.5f;
	float FallbackWorldY = 0.0f;

	/// `bEnableRvt == false` short-circuits the sample shader to the prop passthrough (zero regression).
	bool bEnableRvt = true;
	bool bEnableRvtBlend = false;
	/// Prop-terrain height blend controls (`IMaterial.h:426-455` semantics; see `EvaluateRvtPropBlend`).
	float BlendWidth = 0.25f;
	float BlendContrast = 1.0f;
};

/// One splat layer. `BaseColor` is linear RGB; `HeightBias` is the per-layer `H` term of UE's
/// height-blend kernel (`MaterialExpressionLandscapeLayerBlend.cpp:556-565`).
struct FRvtLayerDesc
{
	FVec3 BaseColor{ 0.5f, 0.5f, 0.5f };
	float Roughness = 0.5f;
	float Specular = 0.5f;
	float HeightBias = 0.0f;
	float NormalStrength = 1.0f;
	float TilingScale = 1.0f;
};

/// CPU splat source uploaded to the three GPU storage buffers of `VirtualTexture.BakePage`.
struct FRvtSplatInput
{
	std::uint32_t HeightmapWidth = 0;
	std::uint32_t HeightmapHeight = 0;
	std::uint32_t LayerCount = 0;

	/// Row-major `HeightmapHeight * HeightmapWidth` uint16 samples. `0 .. 65535` maps linearly to
	/// `[MinY, MaxY]` through the volume's `HeightRange`, the same scale the RVT WorldHeight layer uses.
	std::vector<std::uint16_t> Heightmap;

	/// `LayerCount * HeightmapWidth * HeightmapHeight` uint8 weights, layer-major and row-major.
	std::vector<std::uint8_t> Weightmaps;

	/// World size of one heightmap cell. `0` derives it from the RVT volume's `SizeXZ.X` and the
	/// heightmap width, which is the common case (a square terrain tile whose heightmap spans the
	/// volume exactly). The bake kernel maps UV to heightmap sample index as `UV * SizeXZ / QuadSize`,
	/// matching the terrain's `(0,0)-(1,1)` quad grid.
	float QuadSize = 0.0f;

	std::array<FRvtLayerDesc, KRvtMaxLayers> Layers{};
};

/// Decoded page-table entry. The packed word is UE `PageTableUpdate.usf:79-83` /
/// `VirtualTextureCommon.ush:786-812`: `bit0..3 = vLevel`, `bit4..11 = pPageX`,
/// `bit12..19 = pPageY`, `bit20..31` reserved. Physical page 0 is the sentinel, which makes
/// `IsValid = ((Packed >> 4) != 0)` exact.
struct FRvtPageTableEntry
{
	std::uint32_t Packed = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return (Packed >> 4) != 0; }
	[[nodiscard]] constexpr std::uint32_t Level() const noexcept { return Packed & 0xFu; }
	[[nodiscard]] constexpr std::uint32_t PageX() const noexcept { return (Packed >> 4) & 0xFFu; }
	[[nodiscard]] constexpr std::uint32_t PageY() const noexcept { return (Packed >> 12) & 0xFFu; }
};

/// Decoded 32-bit feedback request. The packed form is UE `VirtualTextureCommon.ush:365-373`:
/// `vPageX(12) | vPageY<<12 | (vLevel+1)<<24 | SpaceId<<28`. A stored `vLevel+1 == 0` means the
/// shader requested a negative mip; the CPU clamps it to level 0, matching `VirtualTextureSystem.cpp`.
struct FRvtFeedbackRequest
{
	std::uint32_t PageX = 0;
	std::uint32_t PageY = 0;
	std::int32_t Level = -1;
	std::uint32_t SpaceId = 0;
};

/// Counters reported by `IRuntimeVirtualTexture::GetStats()`.
struct FRvtStats
{
	std::uint64_t ResidentPages = 0;
	std::uint64_t PinnedPages = 0;
	std::uint64_t TotalBakes = 0;
	std::uint64_t CacheHits = 0;
	std::uint64_t CacheMisses = 0;
	std::uint64_t Evictions = 0;
	std::uint64_t CoarseFallbacks = 0;
	std::uint64_t FallbackMisses = 0;
};

/// GPU layer record (`VirtualTexture.BakePage` SSBO binding 14, 16 records, std430). The layout is
/// 32 bytes: `vec3` at offset 0 then five floats. `RvtLayerParams.block` owns the layout; the
/// generated `KRvtLayerParams*` constants below are the single source both the shader and this
/// mirror are pinned to.
struct alignas(16) FRvtGpuLayerParam
{
	FVec3 BaseColor{ 0.5f, 0.5f, 0.5f };
	float Roughness = 0.5f;
	float Specular = 0.5f;
	float HeightBias = 0.0f;
	float NormalStrength = 1.0f;
	float TilingScale = 1.0f;
};

static_assert(sizeof(FRvtGpuLayerParam) == KRvtLayerParamsStructBytes_Layers,
	"FRvtGpuLayerParam must match the std430 record of RvtLayerParams.block");
static_assert(offsetof(FRvtGpuLayerParam, BaseColor) == KRvtLayerParamsOffset_Layers_BaseColor,
	"FRvtGpuLayerParam.BaseColor offset");
static_assert(offsetof(FRvtGpuLayerParam, Roughness) == KRvtLayerParamsOffset_Layers_Roughness,
	"FRvtGpuLayerParam.Roughness offset");
static_assert(offsetof(FRvtGpuLayerParam, Specular) == KRvtLayerParamsOffset_Layers_Specular,
	"FRvtGpuLayerParam.Specular offset");
static_assert(offsetof(FRvtGpuLayerParam, HeightBias) == KRvtLayerParamsOffset_Layers_HeightBias,
	"FRvtGpuLayerParam.HeightBias offset");
static_assert(offsetof(FRvtGpuLayerParam, NormalStrength) == KRvtLayerParamsOffset_Layers_NormalStrength,
	"FRvtGpuLayerParam.NormalStrength offset");
static_assert(offsetof(FRvtGpuLayerParam, TilingScale) == KRvtLayerParamsOffset_Layers_TilingScale,
	"FRvtGpuLayerParam.TilingScale offset");
static_assert(KRvtLayerParamsStride_Layers == KRvtLayerParamsStructBytes_Layers
		&& sizeof(FRvtGpuLayerParam) * KRvtMaxLayers == KRvtLayerParamsSpan_Layers,
	"RvtLayerParams.block must store KRvtMaxLayers tightly packed FRvtGpuLayerParam records");

/// GPU sample query (`VirtualTexture.SampleAndFeedback` SSBO binding 13, std430). Padding fields are
/// explicit so the C++ and GLSL views share the same 64-byte record on every compiler.
/// `RvtQueries.block` owns the layout; the generated `KRvtQueries*` constants pin this mirror.
struct alignas(16) FRvtGpuSampleQuery
{
	FVec3 WorldPos{};
	float Pad0 = 0.0f;
	FVec3 PropNormal{ 0.0f, 1.0f, 0.0f };
	float Pad1 = 0.0f;
	FVec3 PropBaseColor{ 0.5f, 0.5f, 0.5f };
	float PropRoughness = 0.5f;
	float PropSpecular = 0.5f;
	float BlendMask = 1.0f;
	std::uint32_t RequestedMip = 0;
	std::uint32_t Pad2 = 0;
};

static_assert(sizeof(FRvtGpuSampleQuery) == KRvtQueriesStructBytes_Queries,
	"FRvtGpuSampleQuery must match the std430 record of RvtQueries.block");
static_assert(offsetof(FRvtGpuSampleQuery, WorldPos) == KRvtQueriesOffset_Queries_WorldPos,
	"FRvtGpuSampleQuery.WorldPos offset");
static_assert(offsetof(FRvtGpuSampleQuery, Pad0) == KRvtQueriesOffset_Queries_Pad0,
	"FRvtGpuSampleQuery.Pad0 offset");
static_assert(offsetof(FRvtGpuSampleQuery, PropNormal) == KRvtQueriesOffset_Queries_PropNormal,
	"FRvtGpuSampleQuery.PropNormal offset");
static_assert(offsetof(FRvtGpuSampleQuery, Pad1) == KRvtQueriesOffset_Queries_Pad1,
	"FRvtGpuSampleQuery.Pad1 offset");
static_assert(offsetof(FRvtGpuSampleQuery, PropBaseColor) == KRvtQueriesOffset_Queries_PropBaseColor,
	"FRvtGpuSampleQuery.PropBaseColor offset");
static_assert(offsetof(FRvtGpuSampleQuery, PropRoughness) == KRvtQueriesOffset_Queries_PropRoughness,
	"FRvtGpuSampleQuery.PropRoughness offset");
static_assert(offsetof(FRvtGpuSampleQuery, PropSpecular) == KRvtQueriesOffset_Queries_PropSpecular,
	"FRvtGpuSampleQuery.PropSpecular offset");
static_assert(offsetof(FRvtGpuSampleQuery, BlendMask) == KRvtQueriesOffset_Queries_BlendMask,
	"FRvtGpuSampleQuery.BlendMask offset");
static_assert(offsetof(FRvtGpuSampleQuery, RequestedMip) == KRvtQueriesOffset_Queries_RequestedMip,
	"FRvtGpuSampleQuery.RequestedMip offset");
static_assert(offsetof(FRvtGpuSampleQuery, Pad2) == KRvtQueriesOffset_Queries_Pad2,
	"FRvtGpuSampleQuery.Pad2 offset");
static_assert(KRvtQueriesStride_Queries == KRvtQueriesStructBytes_Queries,
	"RvtQueries.block arrays must stride by exactly one FRvtGpuSampleQuery");

/// `PageStatus` written by the sample shader. `Disabled` is the `bEnableRvt == false` passthrough;
/// `Resident` is an exact requested-mip hit; `Coarse` is a mapped coarser page; `Fallback` is an
/// unmapped page answered with `FRvtConfig` fallback values.
enum class ERvtPageStatus : std::uint32_t
{
	Disabled = 0,
	Resident = 1,
	Coarse = 2,
	Fallback = 3,
};

/// GPU sample output (`VirtualTexture.SampleAndFeedback` SSBO binding 14, std430, 48 bytes).
/// `RvtOutputs.block` owns the layout; the generated `KRvtOutputs*` constants pin this mirror.
struct alignas(16) FRvtGpuSampleOutput
{
	FVec3 BaseColor{};
	float Roughness = 0.0f;
	FVec3 WorldNormal{ 0.0f, 1.0f, 0.0f };
	float Specular = 0.0f;
	float WorldHeight = 0.0f;
	float BlendWeight = 0.0f;
	ERvtPageStatus PageStatus = ERvtPageStatus::Disabled;
	std::uint32_t Pad = 0;
};

static_assert(sizeof(FRvtGpuSampleOutput) == KRvtOutputsStructBytes_Outputs,
	"FRvtGpuSampleOutput must match the std430 record of RvtOutputs.block");
static_assert(offsetof(FRvtGpuSampleOutput, BaseColor) == KRvtOutputsOffset_Outputs_BaseColor,
	"FRvtGpuSampleOutput.BaseColor offset");
static_assert(offsetof(FRvtGpuSampleOutput, Roughness) == KRvtOutputsOffset_Outputs_Roughness,
	"FRvtGpuSampleOutput.Roughness offset");
static_assert(offsetof(FRvtGpuSampleOutput, WorldNormal) == KRvtOutputsOffset_Outputs_WorldNormal,
	"FRvtGpuSampleOutput.WorldNormal offset");
static_assert(offsetof(FRvtGpuSampleOutput, Specular) == KRvtOutputsOffset_Outputs_Specular,
	"FRvtGpuSampleOutput.Specular offset");
static_assert(offsetof(FRvtGpuSampleOutput, WorldHeight) == KRvtOutputsOffset_Outputs_WorldHeight,
	"FRvtGpuSampleOutput.WorldHeight offset");
static_assert(offsetof(FRvtGpuSampleOutput, BlendWeight) == KRvtOutputsOffset_Outputs_BlendWeight,
	"FRvtGpuSampleOutput.BlendWeight offset");
static_assert(offsetof(FRvtGpuSampleOutput, PageStatus) == KRvtOutputsOffset_Outputs_PageStatus,
	"FRvtGpuSampleOutput.PageStatus offset");
static_assert(offsetof(FRvtGpuSampleOutput, Pad) == KRvtOutputsOffset_Outputs_Pad,
	"FRvtGpuSampleOutput.Pad offset");
static_assert(KRvtOutputsStride_Outputs == KRvtOutputsStructBytes_Outputs,
	"RvtOutputs.block arrays must stride by exactly one FRvtGpuSampleOutput");

} // namespace Maho
