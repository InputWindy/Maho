/// @file
/// @brief Runtime Virtual Texture pure CPU reference math.
///
/// Every formula here is a direct port of the UE 5.6 RVT shader / renderer pair named in the comment
/// at each function (`VirtualTextureCommon.ush`, `RuntimeVirtualTexture.cpp`,
/// `RuntimeVirtualTextureRender.cpp` and `MaterialExpressionLandscapeLayerBlend.cpp`). The GPU
/// kernels implement the SAME arithmetic, so a test can compare a readback against this header.
#pragma once

#include <VirtualTexture/RvtTypes.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho
{

[[nodiscard]] inline float RvtSaturate(float Value) noexcept
{
	return std::clamp(Value, 0.0f, 1.0f);
}

/// Number of virtual texture pixels along one axis (the half-texel snap reference).
[[nodiscard]] inline FVec2 RvtVirtualTextureSizePixels(const FRvtConfig& Config) noexcept
{
	return FVec2{ static_cast<float>(Config.VirtualPagesX) * static_cast<float>(Config.TileSize),
		static_cast<float>(Config.VirtualPagesY) * static_cast<float>(Config.TileSize) };
}

/// Physical page side in texels, including the border on both sides.
[[nodiscard]] inline std::uint32_t RvtPageSize(const FRvtConfig& Config) noexcept
{
	return Config.TileSize + 2u * Config.BorderSize;
}

/// Full power-of-two page-table chain length for a page count (`16 -> 5`: levels `0..4`).
[[nodiscard]] inline std::uint32_t RvtFullMipChain(std::uint32_t Pages) noexcept
{
	std::uint32_t Levels = 1;
	while (Levels < 32u && (Pages >> Levels)) ++Levels;
	return Levels;
}

/// Effective page-table mip count, clamped to the full chain so the root level is what the config
/// can represent. The shipped default chain ends at a single `1x1` root page.
[[nodiscard]] inline std::uint32_t RvtMipCount(const FRvtConfig& Config) noexcept
{
	const std::uint32_t Full = (std::max)(RvtFullMipChain(Config.VirtualPagesX),
		RvtFullMipChain(Config.VirtualPagesY));
	std::uint32_t Levels = Config.MaxMipLevels;
	if (Levels == 0u || Levels > Full) Levels = Full;
	return (std::max)(Levels, 1u);
}

[[nodiscard]] inline std::uint32_t RvtLevelPagesX(const FRvtConfig& Config, std::uint32_t Level) noexcept
{
	const std::uint32_t Shifted = (Level >= 31u) ? 0u : (Config.VirtualPagesX >> Level);
	return Shifted ? Shifted : 1u;
}

[[nodiscard]] inline std::uint32_t RvtLevelPagesY(const FRvtConfig& Config, std::uint32_t Level) noexcept
{
	const std::uint32_t Shifted = (Level >= 31u) ? 0u : (Config.VirtualPagesY >> Level);
	return Shifted ? Shifted : 1u;
}

/// Flat page-table word count, including the fixed header of per-mip start offsets.
[[nodiscard]] inline std::uint64_t RvtPageTableWordCount(const FRvtConfig& Config) noexcept
{
	std::uint64_t Words = KRvtPageTableHeaderWords;
	const std::uint32_t Levels = RvtMipCount(Config);
	for (std::uint32_t Level = 0; Level < Levels; ++Level)
	{
		Words += static_cast<std::uint64_t>(RvtLevelPagesX(Config, Level))
			* static_cast<std::uint64_t>(RvtLevelPagesY(Config, Level));
	}
	return Words;
}

/// Square-ish physical atlas layout: smallest page width whose square covers every slot.
[[nodiscard]] inline std::uint32_t RvtAtlasPagesX(const FRvtConfig& Config) noexcept
{
	std::uint32_t Pages = 1;
	while (Pages * Pages < Config.PhysicalPoolPages) ++Pages;
	return Pages;
}

[[nodiscard]] inline std::uint32_t RvtAtlasPagesY(const FRvtConfig& Config) noexcept
{
	const std::uint32_t X = RvtAtlasPagesX(Config);
	return (std::max)(1u, (Config.PhysicalPoolPages + X - 1u) / X);
}

[[nodiscard]] inline FVec2 RvtAtlasPixelSize(const FRvtConfig& Config) noexcept
{
	const float PageSize = static_cast<float>(RvtPageSize(Config));
	return FVec2{ static_cast<float>(RvtAtlasPagesX(Config)) * PageSize,
		static_cast<float>(RvtAtlasPagesY(Config)) * PageSize };
}

[[nodiscard]] inline std::uint32_t RvtAtlasPageX(const FRvtConfig& Config, std::uint32_t Slot) noexcept
{
	return Slot % RvtAtlasPagesX(Config);
}

[[nodiscard]] inline std::uint32_t RvtAtlasPageY(const FRvtConfig& Config, std::uint32_t Slot) noexcept
{
	return Slot / RvtAtlasPagesX(Config);
}

/// World -> normalised RVT UV. UE `RuntimeVirtualTexture.cpp:735-737`:
/// `UV = (dot(P, AxisX) / SizeX, dot(P, AxisZ) / SizeZ)`.
///
/// `VirtualSizePixels` is the full virtual texture resolution (`VirtualPages * TileSize`). When
/// `bSnapHalfTexel` is set the `-0.5 / Size` offset of UE `RuntimeVirtualTextureComponent.cpp:334-343`
/// is applied before the address clamp of `VirtualTextureCommon.ush:113-124`.
[[nodiscard]] inline FVec2 WorldToRvtUv(const FRvtVolumeDesc& Volume, FVec3 World,
	FVec2 VirtualSizePixels) noexcept
{
	const FVec3 Offset = World - Volume.Origin;
	FVec2 Uv{ Offset.Dot(Volume.AxisX) / Volume.SizeXZ.X,
		Offset.Dot(Volume.AxisZ) / Volume.SizeXZ.Y };
	if (Volume.bSnapHalfTexel)
	{
		Uv.X -= 0.5f / (std::max)(VirtualSizePixels.X, 1.0f);
		Uv.Y -= 0.5f / (std::max)(VirtualSizePixels.Y, 1.0f);
	}
	Uv.X = std::clamp(Uv.X, 0.0f, KRvtUvMax);
	Uv.Y = std::clamp(Uv.Y, 0.0f, KRvtUvMax);
	return Uv;
}

[[nodiscard]] inline FVec2 WorldToRvtUv(const FRvtVolumeDesc& Volume, const FRvtConfig& Config,
	FVec3 World) noexcept
{
	return WorldToRvtUv(Volume, World, RvtVirtualTextureSizePixels(Config));
}

/// Linear 16-bit world-height packing (`RuntimeVirtualTextureRender.cpp:2429-2431`,
/// `VirtualTextureMaterial.usf:58-63`). The returned float is already quantised to the
/// `HeightRange / 65535` step, matching an `R16_UNorm` physical layer.
[[nodiscard]] inline float PackWorldHeight(const FRvtVolumeDesc& Volume, float WorldY) noexcept
{
	const float Normalised = RvtSaturate((WorldY - Volume.MinY) / Volume.HeightRange());
	return std::floor(Normalised * 65535.0f + 0.5f) / 65535.0f;
}

/// Inverse of `PackWorldHeight` (`VirtualTextureCommon.ush:975-979`).
[[nodiscard]] inline float UnpackWorldHeight(const FRvtVolumeDesc& Volume, float Packed) noexcept
{
	return Volume.MinY + RvtSaturate(Packed) * Volume.HeightRange();
}

/// Integer carriers for the same 16-bit range (the GPU stores this in an `R32_UInt` physical layer).
[[nodiscard]] inline std::uint16_t PackWorldHeight16(const FRvtVolumeDesc& Volume, float WorldY) noexcept
{
	const float Normalised = RvtSaturate((WorldY - Volume.MinY) / Volume.HeightRange());
	const float Quantised = std::floor(Normalised * 65535.0f + 0.5f);
	return static_cast<std::uint16_t>(std::clamp(Quantised, 0.0f, 65535.0f));
}

[[nodiscard]] inline float UnpackWorldHeight16(const FRvtVolumeDesc& Volume, std::uint16_t Packed) noexcept
{
	return Volume.MinY + (static_cast<float>(Packed) / 65535.0f) * Volume.HeightRange();
}

/// Page-table word packing (UE `PageTableUpdate.usf:79-83`, `VirtualTextureCommon.ush:786-812`).
[[nodiscard]] inline std::uint32_t PackPageTableEntry(std::uint32_t Level, std::uint32_t PageX,
	std::uint32_t PageY) noexcept
{
	return (Level & 0xFu) | ((PageX & 0xFFu) << 4) | ((PageY & 0xFFu) << 12);
}

[[nodiscard]] inline FRvtPageTableEntry UnpackPageTableEntry(std::uint32_t Packed) noexcept
{
	return FRvtPageTableEntry{ Packed };
}

/// Feedback request packing (UE `VirtualTextureCommon.ush:365-373`). The shader stores `vLevel + 1`
/// so a request for a negative mip remains distinguishable from a request for mip 0.
[[nodiscard]] inline std::uint32_t PackFeedbackRequest(std::uint32_t PageX, std::uint32_t PageY,
	std::uint32_t Level, std::uint32_t SpaceId) noexcept
{
	return (PageX & 0xFFFu) | ((PageY & 0xFFFu) << 12) | (((Level + 1u) & 0xFu) << 24)
		| ((SpaceId & 0xFu) << 28);
}

[[nodiscard]] inline FRvtFeedbackRequest UnpackFeedbackRequest(std::uint32_t Packed) noexcept
{
	FRvtFeedbackRequest Request;
	Request.PageX = Packed & 0xFFFu;
	Request.PageY = (Packed >> 12) & 0xFFFu;
	Request.Level = static_cast<std::int32_t>((Packed >> 24) & 0xFu) - 1;
	Request.SpaceId = (Packed >> 28) & 0xFu;
	return Request;
}

/// Physical atlas UV (UE `VirtualTextureCommon.ush:793-812`). `FracUv` is the fraction inside the
/// page at the level the physical page was baked for:
/// `pPage * pPageSize + frac(uv) * vPageSize + borderSize`, expressed in atlas UV.
[[nodiscard]] inline FVec2 ComputePhysicalUv(FVec2 FracUv, std::uint32_t PageX, std::uint32_t PageY,
	std::uint32_t TileSize, std::uint32_t BorderSize, FVec2 AtlasSizePixels) noexcept
{
	const float PageSize = static_cast<float>(TileSize + 2u * BorderSize);
	const float X = static_cast<float>(PageX) * PageSize + FracUv.X * static_cast<float>(TileSize)
		+ static_cast<float>(BorderSize);
	const float Y = static_cast<float>(PageY) * PageSize + FracUv.Y * static_cast<float>(TileSize)
		+ static_cast<float>(BorderSize);
	const float SizeX = (std::max)(AtlasSizePixels.X, 1.0f);
	const float SizeY = (std::max)(AtlasSizePixels.Y, 1.0f);
	return FVec2{ X / SizeX, Y / SizeY };
}

[[nodiscard]] inline FVec2 ComputePhysicalUv(const FRvtConfig& Config, FVec2 FracUv,
	std::uint32_t PageX, std::uint32_t PageY) noexcept
{
	return ComputePhysicalUv(FracUv, PageX, PageY, Config.TileSize, Config.BorderSize,
		RvtAtlasPixelSize(Config));
}

/// Result of the multi-layer splat blend.
struct FRvtSplatBlendInfo
{
	std::array<float, KRvtMaxLayers> Weights{};
	/// `max(1e-4, sum)` used as the normaliser (never a raw division by zero).
	float Sum = 1e-4f;
};

/// Landscape layer-blend kernel (UE `MaterialExpressionLandscapeLayerBlend.cpp:188-201,239-243`
/// and the zero-sum guard at `:556-565`):
/// `w' = clamp(lerp(-1, 1, w) + H, 1e-4, 1)` then `w_normalised = w' / max(1e-4, sum)`.
[[nodiscard]] inline FRvtSplatBlendInfo EvaluateRvtSplatBlend(std::span<const float> RawWeights,
	std::span<const float> LayerHeights, std::uint32_t LayerCount) noexcept
{
	FRvtSplatBlendInfo Info;
	const std::uint32_t Count = (std::min)({ LayerCount, KRvtMaxLayers,
		static_cast<std::uint32_t>(RawWeights.size()),
		static_cast<std::uint32_t>(LayerHeights.size()) });
	float Sum = 0.0f;
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		const float Blended = std::clamp((2.0f * RawWeights[I] - 1.0f) + LayerHeights[I], 1e-4f, 1.0f);
		Info.Weights[I] = Blended;
		Sum += Blended;
	}
	Info.Sum = (std::max)(Sum, 1e-4f);
	for (std::uint32_t I = 0; I < Count; ++I) Info.Weights[I] /= Info.Sum;
	return Info;
}

[[nodiscard]] inline FRvtSplatBlendInfo EvaluateRvtSplatBlend(std::span<const float> RawWeights,
	std::span<const FRvtLayerDesc> Layers, std::uint32_t LayerCount) noexcept
{
	std::array<float, KRvtMaxLayers> Heights{};
	const std::uint32_t Count = (std::min)(LayerCount, KRvtMaxLayers);
	for (std::uint32_t I = 0; I < Count && I < Layers.size(); ++I) Heights[I] = Layers[I].HeightBias;
	return EvaluateRvtSplatBlend(RawWeights, std::span<const float>(Heights.data(), KRvtMaxLayers),
		LayerCount);
}

/// Prop-terrain height blend (`IMaterial.h:426-455` `EvaluateMaterialHeightBlend` algebra).
struct FRvtPropBlendInfo
{
	float KObject = 0.0f;
	float KTerrain = 0.0f;
	float Coverage = 0.0f;
};

/// Height difference + `BlendWidth` + `Contrast` + `Mask` + the normal-up weight `saturate(N.y)`.
/// The terrain share is gated by `saturate(TerrainCoverage * saturate(PropNormal.Y))`; everything
/// else is the EXACT `EvaluateMaterialHeightBlend` algebra, including the `1e-4` coverage early-out.
/// An unmapped RVT page (`bRvtValid == false`) never fabricates a height delta from fallback values:
/// it returns `KObject = 1`, `KTerrain = 0` (`w = 0`).
[[nodiscard]] inline FRvtPropBlendInfo EvaluateRvtPropBlend(float ObjectHeight, float TerrainHeight,
	float BlendWidth, float Contrast, float Mask, float TerrainCoverage, FVec3 PropNormal,
	bool bRvtValid) noexcept
{
	FRvtPropBlendInfo Info;
	if (!bRvtValid)
	{
		Info.KObject = 1.0f;
		Info.KTerrain = 0.0f;
		Info.Coverage = 1.0f;
		return Info;
	}
	const float NormalUp = RvtSaturate(PropNormal.Y);
	const float SafeBlend = BlendWidth > 1e-4f ? BlendWidth : 1e-4f;
	const float SafeContrast = Contrast > 1e-3f ? Contrast : 1e-3f;

	const float Difference = (ObjectHeight - TerrainHeight) / SafeBlend;
	float ObjectCoverage = RvtSaturate(Difference * SafeContrast * 0.5f + 0.5f);
	ObjectCoverage = RvtSaturate(ObjectCoverage * RvtSaturate(Mask));

	const float TerrainCov = RvtSaturate(TerrainCoverage * NormalUp);
	const float Both = ObjectCoverage * TerrainCov;
	const float OnlyObject = ObjectCoverage * (1.0f - TerrainCov);
	const float OnlyTerrain = (1.0f - ObjectCoverage) * TerrainCov;
	const float Coverage = RvtSaturate(ObjectCoverage + OnlyTerrain);
	Info.Coverage = Coverage;
	if (Coverage < 1e-4f)
	{
		Info.KObject = 0.0f;
		Info.KTerrain = 0.0f;
		return Info;
	}
	const float Denominator = Coverage > 1e-10f ? Coverage : 1e-10f;
	Info.KObject = RvtSaturate((OnlyObject + Both) / Denominator);
	Info.KTerrain = RvtSaturate(OnlyTerrain / Denominator);
	return Info;
}

/// Convenience façade for tests and tools: one name for every CPU reference entry point.
struct FRvtCpuOracle
{
	[[nodiscard]] static FVec2 WorldToUv(const FRvtVolumeDesc& Volume, const FRvtConfig& Config,
		FVec3 World) noexcept
	{
		return WorldToRvtUv(Volume, Config, World);
	}

	[[nodiscard]] static std::uint16_t PackHeight(const FRvtVolumeDesc& Volume, float WorldY) noexcept
	{
		return PackWorldHeight16(Volume, WorldY);
	}

	[[nodiscard]] static float UnpackHeight(const FRvtVolumeDesc& Volume, std::uint16_t Packed) noexcept
	{
		return UnpackWorldHeight16(Volume, Packed);
	}

	[[nodiscard]] static FVec2 PhysicalUv(const FRvtConfig& Config, FVec2 FracUv,
		std::uint32_t PageX, std::uint32_t PageY) noexcept
	{
		return ComputePhysicalUv(Config, FracUv, PageX, PageY);
	}

	[[nodiscard]] static FRvtSplatBlendInfo SplatBlend(std::span<const float> RawWeights,
		std::span<const FRvtLayerDesc> Layers, std::uint32_t LayerCount) noexcept
	{
		return EvaluateRvtSplatBlend(RawWeights, Layers, LayerCount);
	}

	[[nodiscard]] static FRvtPropBlendInfo PropBlend(float ObjectHeight, float TerrainHeight,
		float BlendWidth, float Contrast, float Mask, float TerrainCoverage, FVec3 PropNormal,
		bool bRvtValid) noexcept
	{
		return EvaluateRvtPropBlend(ObjectHeight, TerrainHeight, BlendWidth, Contrast, Mask,
			TerrainCoverage, PropNormal, bRvtValid);
	}
};

} // namespace Maho
