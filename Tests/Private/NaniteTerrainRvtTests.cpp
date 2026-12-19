/// @file
/// @brief Wave 3A contract cases: Nanite terrain border locking + co-sourced heightfield, the Runtime
///        Virtual Texture feedback / bake / LRU / prop-blend device path, and the disabled
///        zero-regression paths.
///
/// All three cases run in their own process. The CPU/GPU value contracts are checked against the
/// independent CPU oracles in `Terrain/TerrainHeightfield.h`, `VirtualTexture/RvtMath.h` and
/// `Material/IMaterial.h`; the device cases boot the real headless Vulkan device, load the packed
/// `ShaderLibrary.bin` (with the generated `KShaderRevision`) and assert zero validation errors /
/// warnings and zero leaked GPU handles at teardown.
#include "TestFramework.h"
#include "PlayerTestProcess.h"
#include "DirectLightingDevice.h"

#include <GeometryBuilder/GeometryBuilder.h>
#include <GeometryBuilder/GeometryHierarchy.h>
#include <GeometryBuilder/GeometryPages.h>
#include <GpuScene/IVirtualShadowMap.h>
#include <Material/IMaterial.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>
#include <Terrain/ITerrain.h>
#include <Terrain/TerrainHeightfield.h>
#include <Terrain/TerrainTileBuilder.h>
#include <Terrain/TerrainTypes.h>
#include <VirtualTexture/IRuntimeVirtualTexture.h>
#include <VirtualTexture/RvtMath.h>
#include <VirtualTexture/RvtTypes.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::PlayerProcess;
namespace GP = GeometryBuilder::Pages;
namespace GH = GeometryBuilder::Hierarchy;

constexpr std::uint32_t KQuads = 16u;
constexpr std::uint32_t KLayers = 8u;

// ── Terrain patch fixture ─────────────────────────────────────────────────────────────────────────

struct FPatchSpec
{
	float AmplitudeScale = 0.60f;
	float HeightScaleMeters = 4.0f;
	float BaseHeightMeters = 1.5f;
	FVec3 WorldOrigin{ -16.0f, 3.0f, -16.0f };
	bool bZeroWeights = true;
	std::uint32_t LayerCount = KLayers;
};

/// Deterministic height feature field: a gaussian mountain, a gaussian valley, a linear slope and a
/// low-frequency ridge. Evaluated on the GLOBAL integer grid so adjacent tiles share bitwise-equal
/// edge heights (the zero-crack precondition of the seam test).
[[nodiscard]] std::uint16_t ComputeHeightSample(const FPatchSpec& Spec, std::int32_t GX,
	std::int32_t GZ)
{
	const double X = static_cast<double>(GX);
	const double Z = static_cast<double>(GZ);
	const double DX = X - 22.0;
	const double DZ = Z - 22.0;
	const double VX = X - 9.0;
	const double VZ = Z - 23.0;
	double Value = 160.0 * std::exp(-(DX * DX + DZ * DZ) / 28.0);
	Value -= 110.0 * std::exp(-(VX * VX + VZ * VZ) / 20.0);
	Value += 0.8 * (X - 16.0) + 0.35 * (Z - 16.0);
	Value += 18.0 * std::sin(0.4 * X) * std::cos(0.3 * Z);
	Value *= static_cast<double>(Spec.AmplitudeScale);
	const double Encoded = 32768.0 + Value;
	const double Clamped = std::clamp(Encoded, 0.0, 65535.0);
	return static_cast<std::uint16_t>(std::lround(Clamped));
}

/// Eight-layer splat weights that sum to exactly 255 at every non-zero grid sample (the sample's
/// linear blend is therefore affine in the weights over that region), with a 2x2-cell all-zero
/// region around global grid (2..3, 2..3) to exercise the zero-sum guard.
[[nodiscard]] std::array<std::uint8_t, KLayers> ComputeWeights(const FPatchSpec& Spec,
	std::int32_t GX, std::int32_t GZ)
{
	std::array<std::uint8_t, KLayers> Result{};
	if (Spec.bZeroWeights && GX >= 2 && GX <= 3 && GZ >= 2 && GZ <= 3)
	{
		return Result;
	}
	std::array<double, KLayers> P{};
	double Sum = 0.0;
	for (std::uint32_t Layer = 0; Layer < KLayers; ++Layer)
	{
		const double Raw = 0.55
			+ 0.36 * std::sin(0.13 * static_cast<double>(GX) + 0.21 * static_cast<double>(GZ)
				+ 0.7 * static_cast<double>(Layer))
			+ 0.22 * std::cos(0.17 * static_cast<double>(GZ) - 0.11 * static_cast<double>(GX)
				+ 1.1 * static_cast<double>(Layer));
		P[Layer] = (std::max)(0.05, Raw);
		Sum += P[Layer];
	}
	int Total = 0;
	for (std::uint32_t Layer = 0; Layer < KLayers; ++Layer)
	{
		const int Weight = static_cast<int>((std::floor)(P[Layer] / Sum * 240.0 + 0.5)) + 1;
		Result[Layer] = static_cast<std::uint8_t>(std::clamp(Weight, 1, 255));
		Total += static_cast<int>(Result[Layer]);
	}
	int Left = 255 - Total;
	for (int Pass = 0; Pass < 2 && Left != 0; ++Pass)
	{
		for (std::uint32_t Layer = 0; Layer < KLayers && Left != 0; ++Layer)
		{
			if (Left > 0)
			{
				const int Add = (std::min)(Left, 255 - static_cast<int>(Result[Layer]));
				Result[Layer] = static_cast<std::uint8_t>(static_cast<int>(Result[Layer]) + Add);
				Left -= Add;
			}
			else
			{
				const int Take = (std::min)(-Left, static_cast<int>(Result[Layer]) - 1);
				Result[Layer] = static_cast<std::uint8_t>(static_cast<int>(Result[Layer]) - Take);
				Left += Take;
			}
		}
	}
	return Result;
}

[[nodiscard]] FTerrainTileSource MakeTileSource(const FPatchSpec& Spec, std::int32_t TileX,
	std::int32_t TileZ)
{
	FTerrainTileSource Source;
	Source.TileCoordX = TileX;
	Source.TileCoordZ = TileZ;
	Source.TileQuads = KQuads;
	Source.QuadSizeMeters = 1.0f;
	Source.HeightScaleMeters = Spec.HeightScaleMeters;
	Source.BaseHeightMeters = Spec.BaseHeightMeters;
	Source.WorldOrigin = Spec.WorldOrigin;
	Source.MaterialSlotIndex = 7u;
	Source.LayerCount = Spec.LayerCount;
	const std::uint32_t Verts = Source.TileVerts();
	const std::size_t SampleCount = static_cast<std::size_t>(Verts) * Verts;
	Source.Heights.resize(SampleCount);
	Source.LayerWeights.resize(SampleCount * Spec.LayerCount);
	for (std::uint32_t Z = 0; Z < Verts; ++Z)
	{
		for (std::uint32_t X = 0; X < Verts; ++X)
		{
			const std::int32_t GX = TileX * static_cast<std::int32_t>(KQuads)
				+ static_cast<std::int32_t>(X);
			const std::int32_t GZ = TileZ * static_cast<std::int32_t>(KQuads)
				+ static_cast<std::int32_t>(Z);
			const std::size_t At = static_cast<std::size_t>(Z) * Verts + X;
			Source.Heights[At] = ComputeHeightSample(Spec, GX, GZ);
			const std::array<std::uint8_t, KLayers> Weights = ComputeWeights(Spec, GX, GZ);
			for (std::uint32_t Layer = 0; Layer < Spec.LayerCount; ++Layer)
			{
				Source.LayerWeights[static_cast<std::size_t>(Layer) * SampleCount + At] =
					Weights[(std::min)(Layer, KLayers - 1u)];
			}
		}
	}
	return Source;
}

/// One small single-leaf terrain tile for the device path. A 4x4-quad tile has 32 triangles and
/// 16 border vertices, so its authenticated hierarchy is one leaf / one root with no reduction
/// group (the shared device fixture's fixed `FViewBudget` has zero demand slots).
[[nodiscard]] FTerrainTileSource MakeDeviceTile(const FPatchSpec& Spec)
{
	constexpr std::uint32_t Quads = 4u;
	FTerrainTileSource Source;
	Source.TileCoordX = 0;
	Source.TileCoordZ = 0;
	Source.TileQuads = Quads;
	Source.QuadSizeMeters = 1.0f;
	Source.HeightScaleMeters = Spec.HeightScaleMeters;
	Source.BaseHeightMeters = Spec.BaseHeightMeters;
	Source.WorldOrigin = FVec3{ -2.0f, 3.0f, -2.0f };
	Source.MaterialSlotIndex = 7u;
	Source.LayerCount = Spec.LayerCount;
	const std::uint32_t Verts = Source.TileVerts();
	const std::size_t SampleCount = static_cast<std::size_t>(Verts) * Verts;
	Source.Heights.resize(SampleCount);
	Source.LayerWeights.resize(SampleCount * Spec.LayerCount);
	for (std::uint32_t Z = 0; Z < Verts; ++Z)
	{
		for (std::uint32_t X = 0; X < Verts; ++X)
		{
			const std::size_t At = static_cast<std::size_t>(Z) * Verts + X;
			Source.Heights[At] = ComputeHeightSample(Spec, static_cast<std::int32_t>(X),
				static_cast<std::int32_t>(Z));
			const std::array<std::uint8_t, KLayers> Weights = ComputeWeights(Spec,
				static_cast<std::int32_t>(X), static_cast<std::int32_t>(Z));
			for (std::uint32_t Layer = 0; Layer < Spec.LayerCount; ++Layer)
			{
				Source.LayerWeights[static_cast<std::size_t>(Layer) * SampleCount + At] =
					Weights[(std::min)(Layer, KLayers - 1u)];
			}
		}
	}
	return Source;
}

[[nodiscard]] std::vector<FTerrainTileSource> MakePatch(const FPatchSpec& Spec)
{
	std::vector<FTerrainTileSource> Tiles;
	Tiles.reserve(4u);
	for (std::int32_t Z = 0; Z < 2; ++Z)
	{
		for (std::int32_t X = 0; X < 2; ++X)
		{
			Tiles.push_back(MakeTileSource(Spec, X, Z));
		}
	}
	return Tiles;
}

[[nodiscard]] std::array<FRvtLayerDesc, KLayers> MakeRvtLayers()
{
	const std::array<FVec3, KLayers> Colors{ FVec3{ 0.82f, 0.22f, 0.14f },
		FVec3{ 0.72f, 0.64f, 0.20f }, FVec3{ 0.18f, 0.62f, 0.24f }, FVec3{ 0.12f, 0.34f, 0.72f },
		FVec3{ 0.42f, 0.20f, 0.66f }, FVec3{ 0.66f, 0.28f, 0.52f }, FVec3{ 0.30f, 0.70f, 0.72f },
		FVec3{ 0.58f, 0.52f, 0.34f } };
	const std::array<float, KLayers> Roughness{ 0.92f, 0.78f, 0.64f, 0.55f, 0.46f, 0.38f, 0.30f,
		0.22f };
	const std::array<float, KLayers> Specular{ 0.18f, 0.26f, 0.34f, 0.42f, 0.50f, 0.58f, 0.66f,
		0.74f };
	const std::array<float, KLayers> HeightBias{ 0.12f, -0.08f, 0.05f, -0.03f, 0.10f, -0.06f, 0.02f,
		-0.01f };
	const std::array<float, KLayers> NormalStrength{ 1.0f, 0.8f, 1.2f, 0.6f, 1.1f, 0.9f, 0.7f, 1.3f };
	const std::array<float, KLayers> TilingScale{ 1.0f, 1.25f, 0.75f, 1.5f, 0.5f, 1.75f, 1.1f, 0.9f };
	std::array<FRvtLayerDesc, KLayers> Layers{};
	for (std::uint32_t At = 0; At < KLayers; ++At)
	{
		Layers[At].BaseColor = Colors[At];
		Layers[At].Roughness = Roughness[At];
		Layers[At].Specular = Specular[At];
		Layers[At].HeightBias = HeightBias[At];
		Layers[At].NormalStrength = NormalStrength[At];
		Layers[At].TilingScale = TilingScale[At];
	}
	return Layers;
}

// ── Independent visual-mesh sampling (for the heightfield cross-check) ────────────────────────────

struct FSurfaceFrame
{
	float MinX = 0.0f;
	float MaxX = 0.0f;
	float MinZ = 0.0f;
	float MaxZ = 0.0f;
};

[[nodiscard]] FSurfaceFrame ComputeSurfaceFrame(const std::vector<FTerrainTileSource>& Tiles)
{
	FSurfaceFrame Frame;
	bool bFirst = true;
	for (const FTerrainTileSource& Tile : Tiles)
	{
		const double MinX = static_cast<double>(Tile.WorldOrigin.X)
			+ static_cast<double>(Tile.TileCoordX) * static_cast<double>(Tile.TileQuads)
				* static_cast<double>(Tile.QuadSizeMeters);
		const double MinZ = static_cast<double>(Tile.WorldOrigin.Z)
			+ static_cast<double>(Tile.TileCoordZ) * static_cast<double>(Tile.TileQuads)
				* static_cast<double>(Tile.QuadSizeMeters);
		const double MaxX = MinX + static_cast<double>(Tile.TileQuads)
			* static_cast<double>(Tile.QuadSizeMeters);
		const double MaxZ = MinZ + static_cast<double>(Tile.TileQuads)
			* static_cast<double>(Tile.QuadSizeMeters);
		const float FMinX = static_cast<float>(MinX);
		const float FMaxX = static_cast<float>(MaxX);
		const float FMinZ = static_cast<float>(MinZ);
		const float FMaxZ = static_cast<float>(MaxZ);
		if (bFirst)
		{
			Frame = FSurfaceFrame{ FMinX, FMaxX, FMinZ, FMaxZ };
			bFirst = false;
			continue;
		}
		Frame.MinX = (std::min)(Frame.MinX, FMinX);
		Frame.MaxX = (std::max)(Frame.MaxX, FMaxX);
		Frame.MinZ = (std::min)(Frame.MinZ, FMinZ);
		Frame.MaxZ = (std::max)(Frame.MaxZ, FMaxZ);
	}
	return Frame;
}

/// Samples the visual mesh itself (its `Positions` stream and the fixed diagonal) at a world (X, Z).
/// This is intentionally NOT the heightfield's code path: the two are compared numerically.
[[nodiscard]] bool SampleVisualMesh(const std::vector<FTerrainTileSource>& Tiles,
	const std::vector<FStaticMeshAsset>& Meshes, float WorldX, float WorldZ, double& OutHeight,
	FVec3& OutFaceNormal)
{
	for (std::size_t TileIndex = 0; TileIndex < Tiles.size(); ++TileIndex)
	{
		const FTerrainTileSource& Tile = Tiles[TileIndex];
		const double MinX = static_cast<double>(Tile.WorldOrigin.X)
			+ static_cast<double>(Tile.TileCoordX) * static_cast<double>(Tile.TileQuads)
				* static_cast<double>(Tile.QuadSizeMeters);
		const double MinZ = static_cast<double>(Tile.WorldOrigin.Z)
			+ static_cast<double>(Tile.TileCoordZ) * static_cast<double>(Tile.TileQuads)
				* static_cast<double>(Tile.QuadSizeMeters);
		const float FMinX = static_cast<float>(MinX);
		const float FMaxX = static_cast<float>(MinX + static_cast<double>(Tile.TileQuads)
			* static_cast<double>(Tile.QuadSizeMeters));
		const float FMinZ = static_cast<float>(MinZ);
		const float FMaxZ = static_cast<float>(MinZ + static_cast<double>(Tile.TileQuads)
			* static_cast<double>(Tile.QuadSizeMeters));
		if (WorldX < FMinX || WorldX > FMaxX || WorldZ < FMinZ || WorldZ > FMaxZ) continue;

		const double LocalX = (static_cast<double>(WorldX) - MinX)
			/ static_cast<double>(Tile.QuadSizeMeters);
		const double LocalZ = (static_cast<double>(WorldZ) - MinZ)
			/ static_cast<double>(Tile.QuadSizeMeters);
		const double ClampedX = std::clamp(LocalX, 0.0, static_cast<double>(Tile.TileQuads));
		const double ClampedZ = std::clamp(LocalZ, 0.0, static_cast<double>(Tile.TileQuads));
		std::uint32_t IX = static_cast<std::uint32_t>((std::floor)(ClampedX));
		std::uint32_t IZ = static_cast<std::uint32_t>((std::floor)(ClampedZ));
		if (IX >= Tile.TileQuads) IX = Tile.TileQuads - 1u;
		if (IZ >= Tile.TileQuads) IZ = Tile.TileQuads - 1u;
		const double FX = std::clamp(ClampedX - static_cast<double>(IX), 0.0, 1.0);
		const double FZ = std::clamp(ClampedZ - static_cast<double>(IZ), 0.0, 1.0);

		const std::size_t Verts = static_cast<std::size_t>(Tile.TileQuads) + 1u;
		const std::size_t I00 = static_cast<std::size_t>(IZ) * Verts + IX;
		const std::size_t I10 = I00 + 1u;
		const std::size_t I01 = I00 + Verts;
		const std::size_t I11 = I01 + 1u;
		const FStaticMeshAsset& Mesh = Meshes[TileIndex];
		const FVec3& P00 = Mesh.Positions[I00];
		const FVec3& P10 = Mesh.Positions[I10];
		const FVec3& P01 = Mesh.Positions[I01];
		const FVec3& P11 = Mesh.Positions[I11];
		FVec3 A;
		FVec3 B;
		FVec3 C;
		if (FX < FZ)
		{
			OutHeight = (1.0 - FZ) * static_cast<double>(P00.Y)
				+ (FZ - FX) * static_cast<double>(P01.Y) + FX * static_cast<double>(P11.Y);
			A = P00;
			B = P01;
			C = P11;
		}
		else
		{
			OutHeight = (1.0 - FX) * static_cast<double>(P00.Y) + FZ * static_cast<double>(P11.Y)
				+ (FX - FZ) * static_cast<double>(P10.Y);
			A = P00;
			B = P11;
			C = P10;
		}
		const FVec3 AB = B - A;
		const FVec3 AC = C - A;
		const FVec3 Normal = AB.Cross(AC);
		const float LengthSq = Normal.LengthSq();
		OutFaceNormal = LengthSq > 0.0f ? Normal * (1.0f / std::sqrt(LengthSq))
			: FVec3{ 0.0f, 1.0f, 0.0f };
		return true;
	}
	return false;
}

// ── Runtime Virtual Texture CPU oracle ────────────────────────────────────────────────────────────

struct FRvtSourceSample
{
	FVec3 BaseColor{};
	float Roughness = 0.0f;
	float Specular = 0.0f;
	FVec3 Normal{ 0.0f, 1.0f, 0.0f };
	float WorldHeight = 0.0f;
	float Coverage = 0.0f;
};

/// The bake kernel's continuous source evaluation: the same fixed `(0,0)-(1,1)` diagonal, the same
/// landscape layer-blend algebra (`EvaluateRvtSplatBlend`) and `UnpackWorldHeight` for the world Y.
[[nodiscard]] FRvtSourceSample EvaluateRvtSource(const FRvtVolumeDesc& Volume,
	const FRvtConfig& Config, const FRvtSplatInput& Input, float WorldX, float WorldZ)
{
	const std::size_t Width = Input.HeightmapWidth;
	const std::size_t Height = Input.HeightmapHeight;
	const std::size_t SampleCount = Width * Height;
	const FVec2 Uv = WorldToRvtUv(Volume, Config, FVec3{ WorldX, 0.0f, WorldZ });
	const float MaxX = static_cast<float>(Width - 1u);
	const float MaxY = static_cast<float>(Height - 1u);
	const float Quad = Input.QuadSize > 0.0f ? Input.QuadSize : 1.0f;
	const FVec2 Sample{ std::clamp(Uv.X * Volume.SizeXZ.X / Quad, 0.0f, MaxX),
		std::clamp(Uv.Y * Volume.SizeXZ.Y / Quad, 0.0f, MaxY) };
	const float CX = std::clamp((std::floor)(Sample.X), 0.0f, MaxX - 1.0f);
	const float CY = std::clamp((std::floor)(Sample.Y), 0.0f, MaxY - 1.0f);
	const std::size_t CellX = static_cast<std::size_t>(CX);
	const std::size_t CellY = static_cast<std::size_t>(CY);
	const float FX = Sample.X - CX;
	const float FY = Sample.Y - CY;
	const float H00 = static_cast<float>(Input.Heightmap[CellY * Width + CellX]) / 65535.0f;
	const float H10 = static_cast<float>(Input.Heightmap[CellY * Width + CellX + 1u]) / 65535.0f;
	const float H01 = static_cast<float>(Input.Heightmap[(CellY + 1u) * Width + CellX]) / 65535.0f;
	const float H11 = static_cast<float>(Input.Heightmap[(CellY + 1u) * Width + CellX + 1u])
		/ 65535.0f;

	const float HeightRange = Volume.HeightRange();
	const FVec3 Up{ 0.0f, 1.0f, 0.0f };
	const FVec3 Ex = Volume.AxisX * Quad;
	const FVec3 Ez = Volume.AxisZ * Quad;
	const bool bTri0 = FX < FY;
	FVec3 Normal;
	float HeightNorm = 0.0f;
	if (bTri0)
	{
		const FVec3 E1 = Ez + Up * (HeightRange * (H01 - H00));
		const FVec3 E2 = Ex + Ez + Up * (HeightRange * (H11 - H00));
		Normal = E1.Cross(E2);
		HeightNorm = (1.0f - FY) * H00 + (FY - FX) * H01 + FX * H11;
	}
	else
	{
		const FVec3 E1 = Ex + Ez + Up * (HeightRange * (H11 - H00));
		const FVec3 E2 = Ex + Up * (HeightRange * (H10 - H00));
		Normal = E1.Cross(E2);
		HeightNorm = (1.0f - FX) * H00 + FY * H11 + (FX - FY) * H10;
	}
	const float NormalLength = Normal.Length();
	Normal = NormalLength > 1.0e-8f ? Normal * (1.0f / NormalLength) : Up;

	std::array<float, KRvtMaxLayers> RawWeights{};
	std::array<float, KRvtMaxLayers> HeightsByLayer{};
	float RawSum = 0.0f;
	for (std::uint32_t Layer = 0; Layer < Input.LayerCount && Layer < KRvtMaxLayers; ++Layer)
	{
		const std::size_t Base = static_cast<std::size_t>(Layer) * SampleCount;
		const auto WeightAt = [&](std::size_t X, std::size_t Y) -> float
		{
			return static_cast<float>(Input.Weightmaps[Base + Y * Width + X]) / 255.0f;
		};
		const std::size_t X0 = CellX;
		const std::size_t Y0 = CellY;
		const std::size_t X1 = (std::min)(X0 + 1u, Width - 1u);
		const std::size_t Y1 = (std::min)(Y0 + 1u, Height - 1u);
		const float W00 = WeightAt(X0, Y0);
		const float W10 = WeightAt(X1, Y0);
		const float W01 = WeightAt(X0, Y1);
		const float W11 = WeightAt(X1, Y1);
		const float Raw = (W00 * (1.0f - FX) + W10 * FX) * (1.0f - FY)
			+ (W01 * (1.0f - FX) + W11 * FX) * FY;
		RawWeights[Layer] = Raw;
		RawSum += Raw;
		HeightsByLayer[Layer] = Input.Layers[Layer].HeightBias;
	}
	const FRvtSplatBlendInfo Blend = EvaluateRvtSplatBlend(std::span<const float>(RawWeights.data(),
		KRvtMaxLayers), std::span<const float>(HeightsByLayer.data(), KRvtMaxLayers), Input.LayerCount);

	FRvtSourceSample Out;
	FVec3 Color{ 0.0f, 0.0f, 0.0f };
	FVec3 NormalSum{ 0.0f, 0.0f, 0.0f };
	float Roughness = 0.0f;
	float Specular = 0.0f;
	for (std::uint32_t Layer = 0; Layer < Input.LayerCount && Layer < KRvtMaxLayers; ++Layer)
	{
		const FRvtLayerDesc& Desc = Input.Layers[Layer];
		const float Weight = Blend.Weights[Layer];
		Color += Desc.BaseColor * Weight;
		Roughness += Desc.Roughness * Weight;
		Specular += Desc.Specular * Weight;
		const FVec3 LayerNormal = FVec3{ Normal.X * Desc.NormalStrength, Normal.Y,
			Normal.Z * Desc.NormalStrength }.Normalized();
		NormalSum += LayerNormal * Weight;
	}
	Out.BaseColor = Color;
	Out.Roughness = Roughness;
	Out.Specular = Specular;
	const float NormalSumLength = NormalSum.Length();
	Out.Normal = NormalSumLength > 1.0e-8f ? NormalSum * (1.0f / NormalSumLength) : Normal;
	Out.WorldHeight = UnpackWorldHeight(Volume, HeightNorm);
	Out.Coverage = std::clamp(RawSum, 0.0f, 1.0f);
	return Out;
}

// ── Shared RVT device fixture (raw command lists, real headless Vulkan) ───────────────────────────

[[nodiscard]] bool WaitForEpoch(IRHI& Rhi, std::uint64_t Epoch)
{
	if (Epoch == 0u) return false;
	const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	do
	{
		if (!Rhi.PollFrameEpochs()) return false;
		if (Rhi.IsFrameEpochComplete(Epoch)) return true;
		std::this_thread::yield();
	} while (std::chrono::steady_clock::now() < Deadline);
	return false;
}

struct FRvtDevice
{
	FEngineRuntime Runtime;
	IRHI* Rhi = nullptr;
	IShaderProgramLibrary* Library = nullptr;
	IRuntimeVirtualTextureService* Service = nullptr;
	ITerrainService* Terrain = nullptr;
	FRHIBufferHandle ReadOutput{};
	FRHIBufferHandle ReadFeedback{};
	std::string Error;
	std::uint32_t SlotCursor = 0u;
	std::uint64_t RecordWaitIdleDelta = 0u;
	std::uint64_t InitialWaitIdle = 0u;

	bool Start(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = { "Paths", "Config", "Log", "Platform", "ShaderProgram", "RHI",
			"Render", "VirtualTexture", "Terrain" };
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config)) return false;
		Rhi = GetRHI();
		Library = GetShaderProgramLibrary();
		Service = GetRuntimeVirtualTextureService();
		Terrain = GetTerrainService();
		auto* Pool = Runtime.GetWorkerPool();
		if (Rhi == nullptr || Library == nullptr || Service == nullptr || Terrain == nullptr
			|| Pool == nullptr) return false;
		const auto ShaderPath = GetExecutableDirectory() / "ShaderLibrary.bin";
		if (!Library->LoadLibraryFromFile(WideToUtf8(ShaderPath.wstring()), KShaderRevision, &Error))
			return false;
		if (!Rhi->InitializeForPlatform(2, Pool->GetParallelSlotCount()) || !Rhi->IsHeadless())
			return false;
		FRHIBufferDesc ReadDesc{};
		ReadDesc.SizeBytes = 1u << 16;
		ReadDesc.Usage = ERHIBufferUsage::TransferDst;
		ReadDesc.Memory = ERHIMemoryUsage::GpuToCpu;
		ReadDesc.DebugName = "NaniteTerrainRvtTest.Readback";
		ReadOutput = Rhi->CreateBuffer(ReadDesc);
		ReadFeedback = Rhi->CreateBuffer(ReadDesc);
		InitialWaitIdle = Rhi->GetWaitIdleCount();
		return ReadOutput.IsValid() && ReadFeedback.IsValid();
	}

	bool RunFrame(const std::function<bool(IRHICommandList&)>& Record)
	{
		const std::uint32_t Slot = SlotCursor % 2u;
		++SlotCursor;
		if (!Rhi->BeginFrameSlot(Slot)) return false;
		IRHICommandList* List = Rhi->AcquireCommandList(Slot, 0);
		if (List == nullptr) return false;
		List->Begin();
		const std::uint64_t WaitsBefore = Rhi->GetWaitIdleCount();
		const bool bRecorded = Record(*List);
		const std::uint64_t WaitsAfter = Rhi->GetWaitIdleCount();
		if (WaitsAfter != WaitsBefore) RecordWaitIdleDelta += WaitsAfter - WaitsBefore;
		if (!bRecorded) List->FailRecording();
		List->End();
		if (!bRecorded || !List->IsRecordingValid()) return false;
		const FRHICommandListHandle Handle = List->GetHandle();
		FRHIFrameReceipt Receipt{};
		if (!Rhi->SubmitFrameAndPresent(Slot, std::span<const FRHICommandListHandle>(&Handle, 1), {},
				&Receipt)) return false;
		return WaitForEpoch(*Rhi, Receipt.Epoch);
	}

	bool ReadBack(FRHIBufferHandle Buffer, std::size_t Bytes, std::vector<std::byte>& Out)
	{
		Out.resize(Bytes);
		return Rhi->ReadbackBuffer(Buffer, std::span<std::byte>(Out.data(), Out.size()));
	}

	void ReleaseReadBuffers()
	{
		if (Rhi != nullptr && ReadOutput.IsValid()) Rhi->DestroyBuffer(ReadOutput);
		if (Rhi != nullptr && ReadFeedback.IsValid()) Rhi->DestroyBuffer(ReadFeedback);
		ReadOutput = {};
		ReadFeedback = {};
	}
};

/// Records the two in-frame readbacks (outputs + feedback) after the sample pass. Both buffers are
/// left in `StorageReadWrite` by the session; the state is restored after the copy.
void RecordFrameReadback(IRHICommandList& List, IRuntimeVirtualTexture& Session,
	const FRvtDevice& Device, std::uint32_t SampleCount)
{
	const std::size_t OutputBytes = static_cast<std::size_t>(SampleCount)
		* sizeof(FRvtGpuSampleOutput);
	const std::size_t FeedbackBytes = (static_cast<std::size_t>(Session.GetFeedbackCapacity()) + 1u)
		* sizeof(std::uint32_t);
	List.BufferBarrier(Session.GetSampleOutputBuffer(), ERHIBufferState::StorageReadWrite,
		ERHIBufferState::TransferSrc);
	List.CopyBuffer(Session.GetSampleOutputBuffer(), Device.ReadOutput, OutputBytes, 0, 0);
	List.BufferBarrier(Session.GetSampleOutputBuffer(), ERHIBufferState::TransferSrc,
		ERHIBufferState::StorageReadWrite);
	List.BufferBarrier(Session.GetFeedbackBuffer(), ERHIBufferState::StorageReadWrite,
		ERHIBufferState::TransferSrc);
	List.CopyBuffer(Session.GetFeedbackBuffer(), Device.ReadFeedback, FeedbackBytes, 0, 0);
	List.BufferBarrier(Session.GetFeedbackBuffer(), ERHIBufferState::TransferSrc,
		ERHIBufferState::StorageReadWrite);
}

struct FFrameCapture
{
	std::vector<FRvtGpuSampleOutput> Outputs;
	std::vector<std::uint32_t> Feedback;
};

bool ReadFrameCapture(FRvtDevice& Device, IRuntimeVirtualTexture& Session,
	std::uint32_t SampleCount, FFrameCapture& Out)
{
	std::vector<std::byte> OutputBytes;
	std::vector<std::byte> FeedbackBytes;
	const std::size_t FeedbackWords = static_cast<std::size_t>(Session.GetFeedbackCapacity()) + 1u;
	if (!Device.ReadBack(Device.ReadOutput, static_cast<std::size_t>(SampleCount)
			* sizeof(FRvtGpuSampleOutput), OutputBytes)
		|| !Device.ReadBack(Device.ReadFeedback, FeedbackWords * sizeof(std::uint32_t),
			FeedbackBytes))
		return false;
	Out.Outputs.resize(SampleCount);
	std::memcpy(Out.Outputs.data(), OutputBytes.data(),
		static_cast<std::size_t>(SampleCount) * sizeof(FRvtGpuSampleOutput));
	Out.Feedback.resize(FeedbackWords);
	std::memcpy(Out.Feedback.data(), FeedbackBytes.data(),
		FeedbackWords * sizeof(std::uint32_t));
	if (Out.Feedback[0] > Session.GetFeedbackCapacity())
		Out.Feedback[0] = Session.GetFeedbackCapacity();
	return true;
}

[[nodiscard]] FRvtGpuSampleQuery MakeQuery(float X, float Y, float Z, const FVec3& PropColor,
	float PropRoughness, float PropSpecular, const FVec3& PropNormal, float BlendMask,
	std::uint32_t RequestedMip)
{
	FRvtGpuSampleQuery Query;
	Query.WorldPos = FVec3{ X, Y, Z };
	Query.PropNormal = PropNormal;
	Query.PropBaseColor = PropColor;
	Query.PropRoughness = PropRoughness;
	Query.PropSpecular = PropSpecular;
	Query.BlendMask = BlendMask;
	Query.RequestedMip = RequestedMip;
	return Query;
}

[[nodiscard]] FVec2 QueryPage(const FRvtVolumeDesc& Volume, const FRvtConfig& Config,
	const FVec3& World, std::uint32_t Mip)
{
	const std::uint32_t MipCount = RvtMipCount(Config);
	const std::uint32_t Level = (std::min)(Mip, MipCount - 1u);
	const FVec2 Uv = WorldToRvtUv(Volume, Config, World);
	const std::uint32_t PagesX = RvtLevelPagesX(Config, Level);
	const std::uint32_t PagesY = RvtLevelPagesY(Config, Level);
	const float FX = (std::floor)(Uv.X * static_cast<float>(PagesX));
	const float FY = (std::floor)(Uv.Y * static_cast<float>(PagesY));
	return FVec2{ static_cast<float>((std::min)(static_cast<std::uint32_t>(FX), PagesX - 1u)),
		static_cast<float>((std::min)(static_cast<std::uint32_t>(FY), PagesY - 1u)) };
}

[[nodiscard]] bool Near(float A, float B, float Tolerance)
{
	return std::isfinite(A) && std::isfinite(B) && std::fabs(A - B) <= Tolerance;
}

// ── Case 1: Nanite tile border locking + co-sourced heightfield + real device ─────────────────────

void NaniteTileBorderLockingAndHeightfield(Test::FCaseContext& Context)
{
	FPatchSpec Spec;
	std::vector<FTerrainTileSource> Patch = MakePatch(Spec);
	MAHO_TEST_REQUIRE_MSG(Context, PopulateNeighborBorderRings(
		std::span<FTerrainTileSource>(Patch.data(), Patch.size())),
		"PopulateNeighborBorderRings failed");
	std::uint32_t StraightRings = 0u;
	std::uint32_t CornerSamples = 0u;
	for (const FTerrainTileSource& Tile : Patch)
	{
		StraightRings += static_cast<std::uint32_t>(Tile.BorderRing.bHasNegX)
			+ static_cast<std::uint32_t>(Tile.BorderRing.bHasPosX)
			+ static_cast<std::uint32_t>(Tile.BorderRing.bHasNegZ)
			+ static_cast<std::uint32_t>(Tile.BorderRing.bHasPosZ);
		CornerSamples += static_cast<std::uint32_t>(Tile.BorderRing.bHasCornerNN)
			+ static_cast<std::uint32_t>(Tile.BorderRing.bHasCornerPN)
			+ static_cast<std::uint32_t>(Tile.BorderRing.bHasCornerNP)
			+ static_cast<std::uint32_t>(Tile.BorderRing.bHasCornerPP);
		MAHO_TEST_CHECK(Context, Tile.BorderRing.bHasNegX || Tile.BorderRing.bHasPosX);
		MAHO_TEST_CHECK(Context, Tile.BorderRing.bHasNegZ || Tile.BorderRing.bHasPosZ);
	}
	// Four adjacent pairs x two tiles per pair = eight straight rings; each 2x2 corner has one
	// diagonal neighbour that supplies its corner sample.
	MAHO_TEST_CHECK(Context, StraightRings == 8u);
	MAHO_TEST_CHECK(Context, CornerSamples == 4u);

	const FTerrainBuildOptions BuildOptions{};
	std::array<FTerrainNaniteTile, 4> Built{};
	std::vector<FStaticMeshAsset> Meshes(Patch.size());
	for (std::size_t At = 0; At < Patch.size(); ++At)
	{
		std::string Error;
		MAHO_TEST_REQUIRE_MSG(Context,
			BuildTerrainTileNanite(Patch[At], BuildOptions, Built[At], &Error),
			"BuildTerrainTileNanite failed: " + Error);
		MAHO_TEST_CHECK_MSG(Context, Built[At].RootClusterCount == 1u,
			"each 16x16 terrain tile must converge to exactly one root cluster");
		MAHO_TEST_CHECK_MSG(Context, Built[At].BorderVertexCount == 64u
			&& Built[At].LockedBorderPositionIds.size() == 64u,
			"a 16x16 tile has 64 distinct border vertices, all externally locked");

		MAHO_TEST_REQUIRE_MSG(Context,
			BuildTerrainTileMesh(Patch[At], BuildOptions, Meshes[At], nullptr, &Error),
			"BuildTerrainTileMesh failed: " + Error);
		GeometryBuilder::FSourceSection Section{ &Meshes[At] };
		Section.MaterialSlotIndex = Patch[At].MaterialSlotIndex;
		const GeometryBuilder::FSettings Settings{};
		const GeometryBuilder::FInput Input{
			std::span<const GeometryBuilder::FSourceSection>(&Section, 1), Settings };

		auto LeafReader = std::make_shared<FVirtualResourceReader>();
		MAHO_TEST_CHECK(Context, TerrainDetail::OpenTerrainResourceReader(
			std::span<const std::byte>(Built[At].GclfBytes.data(), Built[At].GclfBytes.size()),
			Built[At].LeafId, *LeafReader));
		MAHO_TEST_CHECK(Context, GeometryBuilder::Verify(Input, *LeafReader));

		GH::FBuildOptions HierarchyOptions;
		HierarchyOptions.bPreserveArea = BuildOptions.bPreserveArea;
		HierarchyOptions.ExternalLockedPositions = Built[At].LockedBorderPositionIds;
		GH::FHierarchy Hierarchy;
		auto DagReader = std::make_shared<FVirtualResourceReader>();
		MAHO_TEST_CHECK(Context, TerrainDetail::OpenTerrainResourceReader(
			std::span<const std::byte>(Built[At].GhieBytes.data(), Built[At].GhieBytes.size()),
			Built[At].DagId, *DagReader));
		MAHO_TEST_CHECK(Context, GH::Verify(*LeafReader, *DagReader, HierarchyOptions, Hierarchy));
		MAHO_TEST_CHECK(Context, Hierarchy.Roots.size() == 1u);

		auto PageReader = std::make_shared<FVirtualResourceReader>();
		MAHO_TEST_CHECK(Context, TerrainDetail::OpenTerrainResourceReader(
			std::span<const std::byte>(Built[At].GpagBytes.data(), Built[At].GpagBytes.size()),
			Built[At].PageId, *PageReader));
		GP::FDirectory Directory;
		MAHO_TEST_CHECK(Context, GP::Verify(Hierarchy, *PageReader, Directory));
	}

	// Every adjacent pair, every cut combination (leaf/leaf, leaf/root, root/leaf, root/root).
	const std::array<std::array<std::size_t, 2>, 4> Pairs{ { { 0u, 1u }, { 2u, 3u }, { 0u, 2u },
		{ 1u, 3u } } };
	const ETerrainCutType Cuts[2] = { ETerrainCutType::Leaf, ETerrainCutType::Root };
	for (const auto& Pair : Pairs)
	{
		for (const ETerrainCutType CutA : Cuts)
		{
			for (const ETerrainCutType CutB : Cuts)
			{
				FTerrainSeamReport Report;
				std::string Error;
				const bool bSeam = VerifyAdjacentTileSeam(Built[Pair[0]], CutA, Built[Pair[1]], CutB,
					&Report, &Error);
				MAHO_TEST_CHECK_MSG(Context, bSeam, "terrain seam failed: " + Error);
				MAHO_TEST_CHECK(Context, Report.bBoundarySetsMatch && Report.bEdgeSetsMatch
					&& Report.bPositionsBitwiseEqual);
				MAHO_TEST_CHECK(Context, Report.MaxPositionError == 0.0f);
				MAHO_TEST_CHECK(Context, Report.MaxNormalDelta < 1e-4f
					&& Report.bNormalsContinuous);
			}
		}
	}

	// ── Co-sourced heightfield vs the visual mesh ─────────────────────────────────────────────
	const FTerrainWorldHeightfield WorldField(
		std::span<const FTerrainTileSource>(Patch.data(), Patch.size()));
	MAHO_TEST_REQUIRE_MSG(Context, WorldField.IsValid(), "FTerrainWorldHeightfield is invalid");
	const FSurfaceFrame Frame = ComputeSurfaceFrame(Patch);

	const auto CheckSample = [&](Test::FCaseContext& Ctx, float X, float Z, bool bExpectInside)
	{
		const FTerrainHeightSample Sample = WorldField.SampleHeightAndNormal(X, Z);
		MAHO_TEST_CHECK(Ctx, std::isfinite(Sample.HeightY));
		MAHO_TEST_CHECK(Ctx, Sample.bInsideBounds == bExpectInside);
		float RefX = std::clamp(X, Frame.MinX, Frame.MaxX);
		float RefZ = std::clamp(Z, Frame.MinZ, Frame.MaxZ);
		double RefHeight = 0.0;
		FVec3 RefNormal{ 0.0f, 1.0f, 0.0f };
		const bool bFound = SampleVisualMesh(Patch, Meshes, RefX, RefZ, RefHeight, RefNormal);
		MAHO_TEST_CHECK(Ctx, bFound);
		if (!bFound) return;
		MAHO_TEST_CHECK_MSG(Ctx, std::fabs(static_cast<double>(Sample.HeightY) - RefHeight) < 1e-5,
			"heightfield height diverges from the visual mesh");
		MAHO_TEST_CHECK_MSG(Ctx, Sample.FaceNormal.Dot(RefNormal) > 0.9999f,
			"heightfield face normal diverges from the visual mesh");
		std::array<float, KLayers> Weights{};
		const std::uint32_t Written = WorldField.SampleLayerWeights(X, Z,
			std::span<float>(Weights.data(), Weights.size()));
		MAHO_TEST_CHECK(Ctx, Written == KLayers);
		float Sum = 0.0f;
		for (float W : Weights)
		{
			MAHO_TEST_CHECK(Ctx, std::isfinite(W) && W >= 0.0f);
			Sum += W;
		}
		MAHO_TEST_CHECK_MSG(Ctx, std::fabs(Sum - 1.0f) < 1e-5f,
			"the eight layer weights must be normalised");
	};

	// A deterministic lattice of hundreds of points, the explicit corners/boundaries, points on
	// both sides of the fixed (0,0)-(1,1) diagonal of every quad, and out-of-bounds probes.
	for (int I = 0; I < 26; ++I)
	{
		for (int J = 0; J < 26; ++J)
		{
			const float X = Frame.MinX + (Frame.MaxX - Frame.MinX)
				* static_cast<float>(I * 26 + J) / (26.0f * 26.0f);
			const float Z = Frame.MinZ + (Frame.MaxZ - Frame.MinZ)
				* static_cast<float>(J * 26 + ((I * 7) % 26)) / (26.0f * 26.0f);
			CheckSample(Context, X, Z, true);
		}
	}
	CheckSample(Context, Frame.MinX, Frame.MinZ, true);
	CheckSample(Context, Frame.MinX, Frame.MaxZ, true);
	CheckSample(Context, Frame.MaxX, Frame.MinZ, true);
	CheckSample(Context, Frame.MaxX, Frame.MaxZ, true);
	CheckSample(Context, 0.0f, Frame.MinZ, true);
	CheckSample(Context, 0.0f, Frame.MaxZ, true);
	CheckSample(Context, Frame.MinX, 0.0f, true);
	CheckSample(Context, Frame.MaxX, 0.0f, true);
	CheckSample(Context, Frame.MinX - 5.0f, Frame.MinZ - 5.0f, false);
	CheckSample(Context, Frame.MaxX + 5.0f, Frame.MinZ + 3.0f, false);
	CheckSample(Context, Frame.MaxX - 3.0f, Frame.MaxZ + 5.0f, false);
	for (int QZ = 0; QZ < 32; ++QZ)
	{
		for (int QX = 0; QX < 32; ++QX)
		{
			const float BaseX = Frame.MinX + static_cast<float>(QX) + 0.5f;
			const float BaseZ = Frame.MinZ + static_cast<float>(QZ) + 0.5f;
			CheckSample(Context, BaseX - 0.25f, BaseZ + 0.25f, true);
			CheckSample(Context, BaseX + 0.25f, BaseZ - 0.25f, true);
		}
	}

	// The all-zero weight cell falls back to layer 0 == 1.0 without any NaN.
	{
		const float ZeroX = Spec.WorldOrigin.X + 2.5f;
		const float ZeroZ = Spec.WorldOrigin.Z + 2.5f;
		std::array<float, KLayers> Weights{};
		const std::uint32_t Written = WorldField.SampleLayerWeights(ZeroX, ZeroZ,
			std::span<float>(Weights.data(), Weights.size()));
		MAHO_TEST_CHECK(Context, Written == KLayers);
		MAHO_TEST_CHECK(Context, Weights[0] == 1.0f);
		for (std::uint32_t At = 1; At < KLayers; ++At) MAHO_TEST_CHECK(Context, Weights[At] == 0.0f);
		for (float W : Weights) MAHO_TEST_CHECK(Context, std::isfinite(W));
	}

	// PhysX heightfield export mirrors the source 16-bit samples exactly.
	for (std::size_t At = 0; At < Patch.size(); ++At)
	{
		const FTerrainHeightfieldView View(Patch[At]);
		MAHO_TEST_REQUIRE(Context, View.IsValid());
		FTerrainPhysXHeightFieldDesc Desc;
		MAHO_TEST_CHECK(Context, View.ExportPhysXHeightFieldDesc(Desc));
		MAHO_TEST_CHECK(Context, Desc.Rows == 17u && Desc.Columns == 17u);
		MAHO_TEST_CHECK(Context, Desc.RowScale == Patch[At].QuadSizeMeters
			&& Desc.ColumnScale == Patch[At].QuadSizeMeters);
		MAHO_TEST_CHECK(Context, Desc.HeightScale == Patch[At].HeightScaleMeters / 128.0f);
		MAHO_TEST_CHECK(Context, Desc.bDiagonal00To11);
		MAHO_TEST_CHECK(Context, Desc.SignedSamples.size() == Patch[At].Heights.size());
		for (std::size_t Sample = 0; Sample < Patch[At].Heights.size(); ++Sample)
		{
			MAHO_TEST_CHECK(Context, Desc.SignedSamples[Sample]
				== static_cast<std::int16_t>(
					static_cast<std::int32_t>(Patch[At].Heights[Sample]) - 32768));
		}
	}

	// ── Real device: terrain GPAG -> GeometryGpu residency, static instance, Hybrid depth, VSM ──
	GH::FHierarchy TerrainHierarchy;
	{
		GH::FHierarchy SourceHierarchy;
		std::string Error;
		MAHO_TEST_REQUIRE_MSG(Context, DecodeTerrainTileHierarchy(Built[0], SourceHierarchy, &Error),
			"DecodeTerrainTileHierarchy failed: " + Error);
		std::vector<std::byte> RebuiltGpag;
		MAHO_TEST_REQUIRE_MSG(Context, GP::Build(SourceHierarchy, Built[0].DagId, RebuiltGpag),
			"relinking the authenticated hierarchy for the device path failed");
		MAHO_TEST_CHECK_MSG(Context, RebuiltGpag == Built[0].GpagBytes,
			"the certified hierarchy must reproduce the stored terrain GPAG bit for bit");
	}
	// The device hierarchy is a single-leaf terrain tile (see MakeDeviceTile): the shared device
	// fixture has a zero view-demand budget and therefore cannot stream a multi-group hierarchy.
	FTerrainTileSource DeviceSource = MakeDeviceTile(Spec);
	FTerrainNaniteTile DeviceTile;
	{
		std::string Error;
		MAHO_TEST_REQUIRE_MSG(Context,
			BuildTerrainTileNanite(DeviceSource, FTerrainBuildOptions{}, DeviceTile, &Error),
			"device terrain tile build failed: " + Error);
		MAHO_TEST_CHECK(Context, DeviceTile.RootClusterCount == 1u);
		MAHO_TEST_CHECK(Context, DeviceTile.BorderVertexCount == 16u);
		MAHO_TEST_CHECK_MSG(Context, DeviceTile.PageDirectory.Groups.empty(),
			"the device tile must be one leaf and one root without reduction groups");
		MAHO_TEST_REQUIRE_MSG(Context, DecodeTerrainTileHierarchy(DeviceTile, TerrainHierarchy, &Error),
			"DecodeTerrainTileHierarchy failed: " + Error);
	}

	Maho::Test::DirectDevice::FDevice Device;
	Device.ShadowCasters = true;
	FVsmBudget VsmBudget{};
	VsmBudget.Pages = 32u;
	VsmBudget.Clusters = 3u;
	VsmBudget.FilterType = EVsmFilterType::Point;
	VsmBudget.StaticCache = true;
	Device.Vsm = VsmBudget;
	FLight Sun = Maho::Test::DirectDevice::Lamp(0);
	Sun.CastShadow = true;
	Sun.Direction = FVec3{ 0.35f, -1.0f, 0.25f };
	Device.Sources = { Sun };
	// The shared fixture derives the view arena from `Instances * Nodes.size()`, while the view
	// shader reserves `Nodes.size() + Groups.size()` words per admitted instance (one node, two
	// reduction groups for this 1-root/4-leaf tile). Give the catalog generous instance headroom so
	// the view arena covers the hierarchy and the one submitted static instance still renders.
	FCatalog HeadroomCatalog = Maho::Test::RasterSheet::Catalog(false);
	for (std::uint32_t Extra = 2u; Extra < 4u; ++Extra)
	{
		HeadroomCatalog.Instances.push_back({ Maho::Test::RasterSheet::Session, Extra + 1u });
	}
	MAHO_TEST_REQUIRE_MSG(Context,
		Device.Enable(Context, 4u, TerrainHierarchy, false, 4u, &HeadroomCatalog), Device.Error);

	auto StaticChange = Maho::Test::RasterSheet::Plane(0, Maho::Test::RasterSheet::Opaque, 2);
	StaticChange.Dynamic = false;
	StaticChange.CastShadow = true;
	StaticChange.Position = FVec3{ 0.0f, -0.75f, 0.0f };
	StaticChange.Scale = FVec3{ 0.15f, 0.15f, 0.15f };
	MAHO_TEST_CHECK(Context, !StaticChange.Dynamic && StaticChange.CastShadow);
	MAHO_TEST_CHECK(Context, Device.RasterType == ERasterType::Hybrid);
	const FBatch FirstBatch{ Maho::Test::RasterSheet::Session, true, { StaticChange } };
	const bool bFirstFrame = Device.Run(FirstBatch);
	if (!bFirstFrame)
	{
		Context.Report("terrain VSM frame diagnostic: hierarchy nodes="
			+ std::to_string(DeviceTile.PageDirectory.Nodes.size()) + " groups="
			+ std::to_string(DeviceTile.PageDirectory.Groups.size()) + " parts="
			+ std::to_string(DeviceTile.PageDirectory.Parts.size()) + " vertex fault="
			+ std::to_string(Device.Result.Fault) + " vertex overflow="
			+ std::to_string(Device.Result.Overflow) + " queue14="
			+ std::to_string(Device.Result.QueueHeader[14]) + " queue15="
			+ std::to_string(Device.Result.QueueHeader[15]) + " depth fault="
			+ std::to_string(Device.Pixels.Fault) + " surface fault="
			+ std::to_string(Device.Surface.Fault) + " grid fault="
			+ std::to_string(Device.Candidates.Fault) + " direct fault="
			+ std::to_string(Device.Value.Fault) + " error=" + Device.Error);
	}
	MAHO_TEST_REQUIRE_MSG(Context, bFirstFrame, Device.Error);
	MAHO_TEST_CHECK(Context, Device.Value.Vsm.Header[0] == KVsmVersion);
	MAHO_TEST_CHECK(Context, Device.Value.Vsm.Header[2] > 0u);
	MAHO_TEST_CHECK(Context, (Device.Value.Vsm.Header[45] & 1u) != 0u);
	MAHO_TEST_CHECK_MSG(Context, Device.Value.Vsm.Header[52] > 0u,
		"the first VSM frame must write the static caster pages");
	MAHO_TEST_REQUIRE_MSG(Context, Device.Run(), Device.Error);
	MAHO_TEST_CHECK_MSG(Context, Device.Value.Vsm.Header[47] > 0u,
		"the unchanged static instance must hit the persistent VSM static cache");
	Device.Close(Context);
}

// ── Case 2: RVT feedback / bake / LRU / prop blend on the real device ────────────────────────────

void RvtFeedbackBakeLruAndBlendDevice(Test::FCaseContext& Context)
{
	FPatchSpec Spec;
	Spec.AmplitudeScale = 0.80f;
	Spec.HeightScaleMeters = 1.0f;
	Spec.BaseHeightMeters = 0.5f;
	Spec.WorldOrigin = FVec3{ 0.0f, 0.0f, 0.0f };
	std::vector<FTerrainTileSource> Patch = MakePatch(Spec);
	MAHO_TEST_REQUIRE_MSG(Context, PopulateNeighborBorderRings(
		std::span<FTerrainTileSource>(Patch.data(), Patch.size())),
		"PopulateNeighborBorderRings failed");

	FRvtDevice Device;
	MAHO_TEST_REQUIRE_MSG(Context, Device.Start(Context), Device.Error);
	MAHO_TEST_REQUIRE(Context, Device.Terrain != nullptr && Device.Service != nullptr);

	const std::array<FRvtLayerDesc, KLayers> Layers = MakeRvtLayers();
	FRvtVolumeDesc Volume;
	FRvtSplatInput Splat;
	{
		std::string Error;
		const std::array<FRvtLayerDesc, KLayers> LayerCopy = Layers;
		MAHO_TEST_REQUIRE_MSG(Context, Device.Terrain->BuildRvtSplatInput(
			std::span<const FTerrainTileSource>(Patch.data(), Patch.size()),
			std::span<const FRvtLayerDesc>(LayerCopy.data(), LayerCopy.size()), Volume, Splat, &Error),
			"BuildRvtSplatInput failed: " + Error);
	}
	MAHO_TEST_CHECK(Context, Splat.LayerCount == KLayers && Volume.IsValid());
	MAHO_TEST_CHECK(Context, Volume.SizeXZ.X == 32.0f && Volume.SizeXZ.Y == 32.0f);

	const FRvtConfig ConfigBase = [&]()
	{
		FRvtConfig C;
		C.VirtualPagesX = 8u;
		C.VirtualPagesY = 8u;
		C.TileSize = 64u;
		C.BorderSize = 4u;
		C.PhysicalPoolPages = 6u;
		C.FallbackBaseColor = FVec3{ 0.40f, 0.50f, 0.60f };
		C.FallbackRoughness = 0.70f;
		C.FallbackSpecular = 0.30f;
		C.FallbackWorldY = 2.0f;
		C.bEnableRvt = true;
		C.bEnableRvtBlend = false;
		return C;
	}();

	std::vector<FRvtGpuSampleQuery> Queries;
	Queries.push_back(MakeQuery(1.37f, 0.0f, 1.71f, FVec3{ 0.8f, 0.1f, 0.1f }, 0.3f, 0.6f,
		FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // page (0,0)
	Queries.push_back(MakeQuery(5.13f, 0.0f, 1.83f, FVec3{ 0.1f, 0.8f, 0.1f }, 0.4f, 0.5f,
		FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // page (1,0)
	Queries.push_back(MakeQuery(1.47f, 0.0f, 5.29f, FVec3{ 0.1f, 0.1f, 0.8f }, 0.5f, 0.4f,
		FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // page (0,1)
	Queries.push_back(MakeQuery(5.41f, 0.0f, 5.63f, FVec3{ 0.6f, 0.5f, 0.2f }, 0.6f, 0.3f,
		FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // page (1,1)
	Queries.push_back(MakeQuery(2.50f, 0.0f, 2.50f, FVec3{ 0.5f, 0.5f, 0.5f }, 0.5f, 0.5f,
		FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // all-zero-weight cell, page (0,0)
	// Each virtual page border gets its two straddling queries adjacent, at half a mip-0 texel
	// from the boundary (0.5 * 4 m / 64 = 0.03125 m).
	for (int Boundary = 0; Boundary < 2; ++Boundary)
	{
		for (int Side = 0; Side < 2; ++Side)
		{
			const float Offset = Side == 0 ? -0.03125f : 0.03125f;
			if (Boundary == 0)
			{
				Queries.push_back(MakeQuery(4.0f + Offset, 0.0f, 1.5f, FVec3{ 0.2f, 0.4f, 0.6f },
					0.5f, 0.5f, FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u));
			}
			else
			{
				Queries.push_back(MakeQuery(1.5f, 0.0f, 4.0f + Offset, FVec3{ 0.6f, 0.4f, 0.2f },
					0.5f, 0.5f, FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u));
			}
		}
	}
	const std::uint32_t SampleCount = static_cast<std::uint32_t>(Queries.size());

	// ── Session A: bEnableRvtBlend = false (pure splat sampling + feedback + LRU) ─────────────
	std::unique_ptr<IRuntimeVirtualTexture> Session = Device.Service->CreateSession();
	MAHO_TEST_REQUIRE(Context, Session != nullptr);
	{
		std::string Error;
		MAHO_TEST_REQUIRE_MSG(Context, Session->Initialize(*Device.Rhi, *Device.Library, ConfigBase,
			Volume, &Error), "RVT session initialize failed: " + Error);
		MAHO_TEST_REQUIRE_MSG(Context, Session->SetSplatSource(Splat, &Error),
			"RVT SetSplatSource failed: " + Error);
	}
	MAHO_TEST_CHECK(Context, Session->GetStats().PinnedPages == 1u);

	// Frame 1: cold page table -> deterministic fallback + GPU feedback requests.
	FFrameCapture Capture;
	{
		MAHO_TEST_REQUIRE_MSG(Context, Session->SetSampleQueries(Queries), Device.Error);
		const bool bRan = Device.RunFrame([&](IRHICommandList& List)
		{
			if (!Session->FlushPageTableUpload(List)) return false;
			if (!Session->RecordSampleAndFeedback(List, SampleCount)) return false;
			RecordFrameReadback(List, *Session, Device, SampleCount);
			return true;
		});
		MAHO_TEST_REQUIRE_MSG(Context, bRan, "RVT frame 1 failed");
		MAHO_TEST_REQUIRE_MSG(Context, ReadFrameCapture(Device, *Session, SampleCount, Capture),
			"RVT frame 1 readback failed");
	}
	for (const FRvtGpuSampleOutput& Output : Capture.Outputs)
	{
		MAHO_TEST_CHECK(Context, Near(Output.BaseColor.X, ConfigBase.FallbackBaseColor.X, 1e-5f)
			&& Near(Output.BaseColor.Y, ConfigBase.FallbackBaseColor.Y, 1e-5f)
			&& Near(Output.BaseColor.Z, ConfigBase.FallbackBaseColor.Z, 1e-5f));
		MAHO_TEST_CHECK(Context, Near(Output.Roughness, ConfigBase.FallbackRoughness, 1e-5f));
		MAHO_TEST_CHECK(Context, Near(Output.Specular, ConfigBase.FallbackSpecular, 1e-5f));
		MAHO_TEST_CHECK(Context, Near(Output.WorldHeight, ConfigBase.FallbackWorldY, 1e-5f));
		MAHO_TEST_CHECK(Context, Output.WorldNormal.Dot(FVec3{ 0.0f, 1.0f, 0.0f }) > 0.9999f);
		MAHO_TEST_CHECK(Context, Output.PageStatus == ERvtPageStatus::Fallback);
		MAHO_TEST_CHECK(Context, Output.BlendWeight == 1.0f);
		MAHO_TEST_CHECK(Context, std::isfinite(Output.BaseColor.X) && std::isfinite(Output.Roughness));
	}
	MAHO_TEST_REQUIRE_MSG(Context, Capture.Feedback[0] > 0u,
		"the sample pass must atomically emit feedback requests");
	std::vector<std::uint32_t> FrameOneRequests(Capture.Feedback.begin() + 1,
		Capture.Feedback.begin() + 1 + static_cast<std::ptrdiff_t>(Capture.Feedback[0]));
	{
		std::vector<std::pair<std::uint32_t, std::uint32_t>> ExpectedPages;
		ExpectedPages.reserve(Queries.size());
		for (const FRvtGpuSampleQuery& Query : Queries)
		{
			const FVec2 Page = QueryPage(Volume, ConfigBase, Query.WorldPos, Query.RequestedMip);
			ExpectedPages.emplace_back(static_cast<std::uint32_t>(Page.X),
				static_cast<std::uint32_t>(Page.Y));
		}
		std::sort(ExpectedPages.begin(), ExpectedPages.end());
		ExpectedPages.erase(std::unique(ExpectedPages.begin(), ExpectedPages.end()),
			ExpectedPages.end());
		std::vector<std::pair<std::uint32_t, std::uint32_t>> Observed;
		for (const std::uint32_t Packed : FrameOneRequests)
		{
			const FRvtFeedbackRequest Request = UnpackFeedbackRequest(Packed);
			MAHO_TEST_CHECK(Context, Request.SpaceId == ConfigBase.SpaceId);
			MAHO_TEST_CHECK(Context, Request.Level == 0);
			Observed.emplace_back(Request.PageX, Request.PageY);
		}
		std::sort(Observed.begin(), Observed.end());
		Observed.erase(std::unique(Observed.begin(), Observed.end()), Observed.end());
		MAHO_TEST_CHECK(Context, Observed == ExpectedPages);
		MAHO_TEST_CHECK(Context, ExpectedPages.size() == 4u);
	}

	// Frame 2: consume feedback -> on-demand GPU bakes -> resident page table -> oracle comparison.
	FRvtStats Before = Session->GetStats();
	Session->ConsumeFeedbackRequests(FrameOneRequests, 2u);
	FRvtStats Mid = Session->GetStats();
	MAHO_TEST_CHECK(Context, Mid.CacheMisses > Before.CacheMisses);
	std::uint32_t FrameTwoBakes = 0u;
	{
		MAHO_TEST_REQUIRE_MSG(Context, Session->SetSampleQueries(Queries), Device.Error);
		const bool bRan = Device.RunFrame([&](IRHICommandList& List)
		{
			FrameTwoBakes = Session->RecordBakePendingPages(List, 32u);
			if (!Session->FlushPageTableUpload(List)) return false;
			if (!Session->RecordSampleAndFeedback(List, SampleCount)) return false;
			RecordFrameReadback(List, *Session, Device, SampleCount);
			return true;
		});
		MAHO_TEST_REQUIRE_MSG(Context, bRan, "RVT frame 2 failed");
		MAHO_TEST_REQUIRE_MSG(Context, ReadFrameCapture(Device, *Session, SampleCount, Capture),
			"RVT frame 2 readback failed");
	}
	FRvtStats AfterTwo = Session->GetStats();
	MAHO_TEST_CHECK_MSG(Context, FrameTwoBakes > 0u, "the pending page queue must have been baked");
	MAHO_TEST_CHECK(Context, AfterTwo.TotalBakes == Before.TotalBakes + FrameTwoBakes);
	MAHO_TEST_CHECK(Context, AfterTwo.PinnedPages == 1u);
	MAHO_TEST_CHECK(Context, AfterTwo.ResidentPages == 5u);
	{
		const float HeightStep = Volume.HeightRange() / 65535.0f;
		for (std::uint32_t At = 0; At < SampleCount; ++At)
		{
			const FRvtSourceSample Expect = EvaluateRvtSource(Volume, ConfigBase, Splat,
				Queries[At].WorldPos.X, Queries[At].WorldPos.Z);
			const FRvtGpuSampleOutput& Output = Capture.Outputs[At];
			MAHO_TEST_CHECK(Context, Output.PageStatus == ERvtPageStatus::Resident);
			MAHO_TEST_CHECK(Context, Output.BlendWeight == 1.0f);
			MAHO_TEST_CHECK_MSG(Context, Near(Output.BaseColor.X, Expect.BaseColor.X, 0.02f)
				&& Near(Output.BaseColor.Y, Expect.BaseColor.Y, 0.02f)
				&& Near(Output.BaseColor.Z, Expect.BaseColor.Z, 0.02f),
				"RVT baked BaseColor diverges from the 8-layer CPU oracle");
			MAHO_TEST_CHECK(Context, Near(Output.Roughness, Expect.Roughness, 0.02f));
			MAHO_TEST_CHECK(Context, Near(Output.Specular, Expect.Specular, 0.02f));
			MAHO_TEST_CHECK(Context, Output.WorldNormal.Dot(Expect.Normal) > 0.99f);
			MAHO_TEST_CHECK(Context, std::fabs(Output.WorldNormal.Length() - 1.0f) < 0.02f);
			MAHO_TEST_CHECK_MSG(Context,
				std::fabs(Output.WorldHeight - Expect.WorldHeight) <= HeightStep + 0.02f,
				"RVT WorldHeight diverges from UnpackWorldHeight");
			MAHO_TEST_CHECK(Context, std::isfinite(Output.BaseColor.X)
				&& std::isfinite(Output.WorldHeight) && std::isfinite(Output.BlendWeight));
		}
		// Continuity across the two virtual page borders (x == 4 and z == 4).
		for (std::uint32_t Pair = 0; Pair < 2u; ++Pair)
		{
			const std::uint32_t Left = 5u + Pair * 2u;
			const std::uint32_t Right = Left + 1u;
			const FRvtGpuSampleOutput& A = Capture.Outputs[Left];
			const FRvtGpuSampleOutput& B = Capture.Outputs[Right];
			MAHO_TEST_CHECK(Context, std::fabs(A.BaseColor.X - B.BaseColor.X) < 0.03f
				&& std::fabs(A.BaseColor.Y - B.BaseColor.Y) < 0.03f
				&& std::fabs(A.BaseColor.Z - B.BaseColor.Z) < 0.03f);
			MAHO_TEST_CHECK(Context, std::fabs(A.Roughness - B.Roughness) < 0.03f);
			MAHO_TEST_CHECK(Context, std::fabs(A.Specular - B.Specular) < 0.03f);
			MAHO_TEST_CHECK(Context, std::fabs(A.WorldHeight - B.WorldHeight) < 0.03f);
			MAHO_TEST_CHECK(Context, A.WorldNormal.Dot(B.WorldNormal) > 0.999f);
		}
	}

	// Frame 3: repeated requests hit the cache; TotalBakes must not move.
	{
		std::vector<std::uint32_t> FrameTwoRequests(Capture.Feedback.begin() + 1,
			Capture.Feedback.begin() + 1 + static_cast<std::ptrdiff_t>(Capture.Feedback[0]));
		FRvtStats BeforeThree = Session->GetStats();
		Session->ConsumeFeedbackRequests(FrameTwoRequests, 3u);
		FRvtStats ConsumedThree = Session->GetStats();
		MAHO_TEST_CHECK(Context, ConsumedThree.CacheHits > BeforeThree.CacheHits);
		MAHO_TEST_CHECK(Context, ConsumedThree.CacheMisses == BeforeThree.CacheMisses);
		MAHO_TEST_CHECK(Context, ConsumedThree.TotalBakes == BeforeThree.TotalBakes);
		std::uint32_t FrameThreeBakes = 0u;
		MAHO_TEST_REQUIRE_MSG(Context, Session->SetSampleQueries(Queries), Device.Error);
		const bool bRan = Device.RunFrame([&](IRHICommandList& List)
		{
			FrameThreeBakes = Session->RecordBakePendingPages(List, 32u);
			if (!Session->FlushPageTableUpload(List)) return false;
			if (!Session->RecordSampleAndFeedback(List, SampleCount)) return false;
			RecordFrameReadback(List, *Session, Device, SampleCount);
			return true;
		});
		MAHO_TEST_REQUIRE_MSG(Context, bRan, "RVT frame 3 failed");
		MAHO_TEST_REQUIRE_MSG(Context, ReadFrameCapture(Device, *Session, SampleCount, Capture),
			"RVT frame 3 readback failed");
		FRvtStats AfterThree = Session->GetStats();
		MAHO_TEST_CHECK_MSG(Context, FrameThreeBakes == 0u,
			"a cache-hit frame must record zero bake dispatches");
		MAHO_TEST_CHECK(Context, AfterThree.TotalBakes == BeforeThree.TotalBakes);
		MAHO_TEST_CHECK(Context, AfterThree.CacheHits > BeforeThree.CacheHits);
		for (const FRvtGpuSampleOutput& Output : Capture.Outputs)
			MAHO_TEST_CHECK(Context, Output.PageStatus == ERvtPageStatus::Resident);
	}

	// Frame 4: request more new pages than the pool has free slots -> LRU evictions, and the evicted
	// page must fall back to the resident root mip before it is baked again.
	{
		const std::array<std::pair<std::uint32_t, std::uint32_t>, 4> NewPages{ {
			{ 2u, 0u }, { 3u, 0u }, { 2u, 1u }, { 3u, 1u } } };
		std::array<std::uint32_t, 4> Requests{};
		for (std::size_t At = 0; At < NewPages.size(); ++At)
		{
			Requests[At] = PackFeedbackRequest(NewPages[At].first, NewPages[At].second, 0u,
				ConfigBase.SpaceId);
		}
		FRvtStats BeforeFour = Session->GetStats();
		Session->ConsumeFeedbackRequests(std::span<const std::uint32_t>(Requests.data(),
			Requests.size()), 4u);
		FRvtStats ConsumedFour = Session->GetStats();
		MAHO_TEST_CHECK(Context, ConsumedFour.CacheMisses == BeforeFour.CacheMisses + 4u);
		MAHO_TEST_CHECK_MSG(Context, ConsumedFour.Evictions == BeforeFour.Evictions + 4u,
			"accessing four new mip-0 pages must evict four resident pages");
		MAHO_TEST_CHECK(Context, ConsumedFour.PinnedPages == 1u);

		std::vector<FRvtGpuSampleQuery> FrameFourQueries;
		FrameFourQueries.push_back(MakeQuery(9.30f, 0.0f, 1.70f, FVec3{ 0.3f, 0.3f, 0.3f }, 0.5f,
			0.5f, FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // page (2,0)
		FrameFourQueries.push_back(MakeQuery(13.33f, 0.0f, 1.70f, FVec3{ 0.3f, 0.3f, 0.3f }, 0.5f,
			0.5f, FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // page (3,0)
		FrameFourQueries.push_back(MakeQuery(9.30f, 0.0f, 5.70f, FVec3{ 0.3f, 0.3f, 0.3f }, 0.5f,
			0.5f, FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // page (2,1)
		FrameFourQueries.push_back(MakeQuery(13.33f, 0.0f, 5.70f, FVec3{ 0.3f, 0.3f, 0.3f }, 0.5f,
			0.5f, FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // page (3,1)
		FrameFourQueries.push_back(MakeQuery(1.37f, 0.0f, 1.71f, FVec3{ 0.8f, 0.1f, 0.1f }, 0.3f,
			0.6f, FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f, 0u)); // evicted page (0,0)
		const std::uint32_t FrameFourCount = static_cast<std::uint32_t>(FrameFourQueries.size());
		MAHO_TEST_REQUIRE_MSG(Context, Session->SetSampleQueries(FrameFourQueries), Device.Error);
		std::uint32_t FrameFourBakes = 0u;
		const bool bRan = Device.RunFrame([&](IRHICommandList& List)
		{
			FrameFourBakes = Session->RecordBakePendingPages(List, 32u);
			if (!Session->FlushPageTableUpload(List)) return false;
			if (!Session->RecordSampleAndFeedback(List, FrameFourCount)) return false;
			RecordFrameReadback(List, *Session, Device, FrameFourCount);
			return true;
		});
		MAHO_TEST_REQUIRE_MSG(Context, bRan, "RVT frame 4 failed");
		MAHO_TEST_REQUIRE_MSG(Context, ReadFrameCapture(Device, *Session, FrameFourCount, Capture),
			"RVT frame 4 readback failed");
		FRvtStats AfterFour = Session->GetStats();
		MAHO_TEST_CHECK(Context, FrameFourBakes == 4u);
		MAHO_TEST_CHECK(Context, AfterFour.TotalBakes == ConsumedFour.TotalBakes + 4u);
		MAHO_TEST_CHECK(Context, AfterFour.PinnedPages == 1u);
		MAHO_TEST_CHECK(Context, AfterFour.ResidentPages == 5u);
		const float HeightStep = Volume.HeightRange() / 65535.0f;
		for (std::uint32_t At = 0; At < 4u; ++At)
		{
			const FRvtGpuSampleOutput& Output = Capture.Outputs[At];
			const FRvtSourceSample Expect = EvaluateRvtSource(Volume, ConfigBase, Splat,
				FrameFourQueries[At].WorldPos.X, FrameFourQueries[At].WorldPos.Z);
			MAHO_TEST_CHECK(Context, Output.PageStatus == ERvtPageStatus::Resident);
			MAHO_TEST_CHECK(Context, Near(Output.BaseColor.X, Expect.BaseColor.X, 0.02f)
				&& Near(Output.BaseColor.Y, Expect.BaseColor.Y, 0.02f)
				&& Near(Output.BaseColor.Z, Expect.BaseColor.Z, 0.02f));
			MAHO_TEST_CHECK(Context, Near(Output.Roughness, Expect.Roughness, 0.02f));
			MAHO_TEST_CHECK(Context, std::fabs(Output.WorldHeight - Expect.WorldHeight)
				<= HeightStep + 0.02f);
		}
		const FRvtGpuSampleOutput& Evicted = Capture.Outputs[4];
		const FRvtSourceSample EvictedOracle = EvaluateRvtSource(Volume, ConfigBase, Splat, 1.37f, 1.71f);
		MAHO_TEST_CHECK_MSG(Context, Evicted.PageStatus == ERvtPageStatus::Coarse,
			"an evicted page must resolve to the resident coarse mip, not an invalid page");
		MAHO_TEST_CHECK(Context, std::isfinite(Evicted.BaseColor.X)
			&& std::isfinite(Evicted.WorldHeight));
		MAHO_TEST_CHECK(Context, Near(Evicted.BaseColor.X, EvictedOracle.BaseColor.X, 0.08f)
			&& Near(Evicted.BaseColor.Y, EvictedOracle.BaseColor.Y, 0.08f)
			&& Near(Evicted.BaseColor.Z, EvictedOracle.BaseColor.Z, 0.08f));
		MAHO_TEST_CHECK(Context, std::fabs(Evicted.WorldHeight - EvictedOracle.WorldHeight) < 0.2f);
	}

	MAHO_TEST_CHECK_MSG(Context, Device.RecordWaitIdleDelta == 0u,
		"the session's normal recording path must not call WaitIdle");
	MAHO_TEST_CHECK_MSG(Context, Device.Rhi->GetWaitIdleCount() == Device.InitialWaitIdle,
		"the RVT frame path must not wait the device idle");
	Session->Shutdown();
	Session.reset();

	// ── Session B: prop-terrain RvtBlend vs IMaterial.h::EvaluateMaterialHeightBlend ───────────
	FRvtConfig BlendConfig = ConfigBase;
	BlendConfig.bEnableRvtBlend = true;
	BlendConfig.BlendWidth = 2.0f;
	BlendConfig.BlendContrast = 1.0f;

	std::unique_ptr<IRuntimeVirtualTexture> BlendSession = Device.Service->CreateSession();
	MAHO_TEST_REQUIRE(Context, BlendSession != nullptr);
	{
		std::string Error;
		MAHO_TEST_REQUIRE_MSG(Context, BlendSession->Initialize(*Device.Rhi, *Device.Library,
			BlendConfig, Volume, &Error), "blend RVT session initialize failed: " + Error);
		MAHO_TEST_REQUIRE_MSG(Context, BlendSession->SetSplatSource(Splat, &Error),
			"blend RVT SetSplatSource failed: " + Error);
	}

	const auto TerrainHeightAt = [&](float X, float Z)
	{
		return EvaluateRvtSource(Volume, BlendConfig, Splat, X, Z).WorldHeight;
	};
	const float DeepX = 5.0f;
	const float DeepZ = 6.0f;
	const float MidX = 5.5f;
	const float MidZ = 6.2f;
	const float HighX = 6.0f;
	const float HighZ = 6.5f;
	const float WallX = 6.5f;
	const float WallZ = 6.8f;
	const float DeepY = TerrainHeightAt(DeepX, DeepZ) - 2.5f;
	const float MidY = TerrainHeightAt(MidX, MidZ);
	const float HighY = TerrainHeightAt(HighX, HighZ) + 2.5f;
	const float WallY = TerrainHeightAt(WallX, WallZ);
	const FVec3 UpNormal{ 0.0f, 1.0f, 0.0f };
	const FVec3 WallNormal{ 1.0f, 0.0f, 0.0f };
	std::vector<FRvtGpuSampleQuery> BlendQueries;
	BlendQueries.push_back(MakeQuery(DeepX, DeepY, DeepZ, FVec3{ 0.80f, 0.15f, 0.10f }, 0.25f,
		0.80f, UpNormal, 1.0f, 0u)); // Δh < -BlendWidth -> terrain
	BlendQueries.push_back(MakeQuery(MidX, MidY, MidZ, FVec3{ 0.15f, 0.75f, 0.20f }, 0.45f,
		0.55f, UpNormal, 1.0f, 0u)); // Δh ~ 0 -> 50/50 blend
	BlendQueries.push_back(MakeQuery(HighX, HighY, HighZ, FVec3{ 0.20f, 0.25f, 0.80f }, 0.65f,
		0.35f, UpNormal, 1.0f, 0u)); // Δh > BlendWidth -> prop
	BlendQueries.push_back(MakeQuery(WallX, WallY, WallZ, FVec3{ 0.70f, 0.60f, 0.20f }, 0.35f,
		0.70f, WallNormal, 1.0f, 0u)); // steep wall -> saturate(N.y) == 0 -> prop
	BlendQueries.push_back(MakeQuery(40.0f, 1.0f, 40.0f, FVec3{ 0.90f, 0.10f, 0.90f }, 0.20f,
		0.90f, UpNormal, 1.0f, 0u)); // outside the volume / unmapped page -> prop
	const std::uint32_t BlendCount = static_cast<std::uint32_t>(BlendQueries.size());

	// B1: all pages cold -> prop passthrough with BlendWeight == 0.
	FFrameCapture BlendCapture;
	{
		MAHO_TEST_REQUIRE_MSG(Context, BlendSession->SetSampleQueries(BlendQueries), Device.Error);
		const bool bRan = Device.RunFrame([&](IRHICommandList& List)
		{
			if (!BlendSession->FlushPageTableUpload(List)) return false;
			if (!BlendSession->RecordSampleAndFeedback(List, BlendCount)) return false;
			RecordFrameReadback(List, *BlendSession, Device, BlendCount);
			return true;
		});
		MAHO_TEST_REQUIRE_MSG(Context, bRan, "RVT blend frame 1 failed");
		MAHO_TEST_REQUIRE_MSG(Context, ReadFrameCapture(Device, *BlendSession, BlendCount,
			BlendCapture), "RVT blend frame 1 readback failed");
	}
	for (std::uint32_t At = 0; At < BlendCount; ++At)
	{
		const FRvtGpuSampleOutput& Output = BlendCapture.Outputs[At];
		const FRvtGpuSampleQuery& Query = BlendQueries[At];
		MAHO_TEST_CHECK(Context, Output.PageStatus == ERvtPageStatus::Fallback);
		MAHO_TEST_CHECK_MSG(Context, Output.BlendWeight == 0.0f,
			"an unmapped RVT page must force BlendWeight to zero");
		MAHO_TEST_CHECK(Context, Near(Output.BaseColor.X, Query.PropBaseColor.X, 1e-5f)
			&& Near(Output.BaseColor.Y, Query.PropBaseColor.Y, 1e-5f)
			&& Near(Output.BaseColor.Z, Query.PropBaseColor.Z, 1e-5f));
		MAHO_TEST_CHECK(Context, Near(Output.Roughness, Query.PropRoughness, 1e-5f));
		MAHO_TEST_CHECK(Context, Near(Output.Specular, Query.PropSpecular, 1e-5f));
		MAHO_TEST_CHECK(Context, Near(Output.WorldHeight, Query.WorldPos.Y, 1e-5f));
		MAHO_TEST_CHECK(Context, std::isfinite(Output.BaseColor.X));
	}
	// Consume only the page that owns the four on-volume queries; the page at (7,7) stays unmapped.
	{
		std::vector<std::uint32_t> Filtered;
		for (std::uint32_t At = 1; At <= BlendCapture.Feedback[0]; ++At)
		{
			const FRvtFeedbackRequest Request = UnpackFeedbackRequest(BlendCapture.Feedback[At]);
			if (Request.PageX == 7u && Request.PageY == 7u) continue;
			Filtered.push_back(BlendCapture.Feedback[At]);
		}
		BlendSession->ConsumeFeedbackRequests(Filtered, 2u);
	}
	// B2: bake the root + the single requested page, then sample the five blend regimes.
	{
		MAHO_TEST_REQUIRE_MSG(Context, BlendSession->SetSampleQueries(BlendQueries), Device.Error);
		std::uint32_t Bakes = 0u;
		const bool bRan = Device.RunFrame([&](IRHICommandList& List)
		{
			Bakes = BlendSession->RecordBakePendingPages(List, 32u);
			if (!BlendSession->FlushPageTableUpload(List)) return false;
			if (!BlendSession->RecordSampleAndFeedback(List, BlendCount)) return false;
			RecordFrameReadback(List, *BlendSession, Device, BlendCount);
			return true;
		});
		MAHO_TEST_REQUIRE_MSG(Context, bRan, "RVT blend frame 2 failed");
		MAHO_TEST_REQUIRE_MSG(Context, ReadFrameCapture(Device, *BlendSession, BlendCount,
			BlendCapture), "RVT blend frame 2 readback failed");
		MAHO_TEST_CHECK(Context, Bakes == 2u);
	}
	const auto CheckBlend = [&](Test::FCaseContext& Ctx, std::uint32_t At, bool bExpectValid)
	{
		const FRvtGpuSampleQuery& Query = BlendQueries[At];
		const FRvtGpuSampleOutput& Output = BlendCapture.Outputs[At];
		const FRvtSourceSample Terrain = EvaluateRvtSource(Volume, BlendConfig, Splat, Query.WorldPos.X,
			Query.WorldPos.Z);
		MAHO_TEST_CHECK(Ctx, std::isfinite(Output.BaseColor.X)
			&& std::isfinite(Output.WorldHeight) && std::isfinite(Output.BlendWeight));
		FVec3 ExpectedColor = Query.PropBaseColor;
		float ExpectedRoughness = Query.PropRoughness;
		float ExpectedSpecular = Query.PropSpecular;
		FVec3 ExpectedNormal = Query.PropNormal.Normalized();
		float ExpectedHeight = Query.WorldPos.Y;
		float ExpectedKTerrain = 0.0f;
		MAHO_TEST_CHECK(Ctx, !bExpectValid || Output.PageStatus == ERvtPageStatus::Resident);
		if (bExpectValid)
		{
			const float NormalUp = RvtSaturate(Query.PropNormal.Y);
			const FMaterialHeightBlendInfo Base = EvaluateMaterialHeightBlend(Query.WorldPos.Y,
				Terrain.WorldHeight, BlendConfig.BlendWidth, BlendConfig.BlendContrast,
				Query.BlendMask, Terrain.Coverage * NormalUp);
			ExpectedColor = Query.PropBaseColor * Base.KObject + Terrain.BaseColor * Base.KTerrain;
			ExpectedRoughness = Query.PropRoughness * Base.KObject + Terrain.Roughness * Base.KTerrain;
			ExpectedSpecular = Query.PropSpecular * Base.KObject + Terrain.Specular * Base.KTerrain;
			ExpectedNormal = (Query.PropNormal.Normalized() * Base.KObject + Terrain.Normal
				* Base.KTerrain).Normalized();
			ExpectedHeight = Query.WorldPos.Y * Base.KObject + Terrain.WorldHeight * Base.KTerrain;
			ExpectedKTerrain = Base.KTerrain;
		}
		MAHO_TEST_CHECK_MSG(Ctx, Near(Output.BaseColor.X, ExpectedColor.X, 0.02f)
			&& Near(Output.BaseColor.Y, ExpectedColor.Y, 0.02f)
			&& Near(Output.BaseColor.Z, ExpectedColor.Z, 0.02f),
			"GPU RvtBlend BaseColor differs from EvaluateMaterialHeightBlend");
		MAHO_TEST_CHECK(Ctx, Near(Output.Roughness, ExpectedRoughness, 0.02f));
		MAHO_TEST_CHECK(Ctx, Near(Output.Specular, ExpectedSpecular, 0.02f));
		MAHO_TEST_CHECK(Ctx, Near(Output.WorldNormal.X, ExpectedNormal.X, 0.02f)
			&& Near(Output.WorldNormal.Y, ExpectedNormal.Y, 0.02f)
			&& Near(Output.WorldNormal.Z, ExpectedNormal.Z, 0.02f));
		MAHO_TEST_CHECK(Ctx, Near(Output.WorldHeight, ExpectedHeight, 0.03f));
		MAHO_TEST_CHECK_MSG(Ctx, Near(Output.BlendWeight, ExpectedKTerrain, 0.01f),
			"GPU RvtBlend BlendWeight differs from the KTerrain oracle");
		if (!bExpectValid)
		{
			MAHO_TEST_CHECK(Ctx, Output.PageStatus == ERvtPageStatus::Fallback);
			MAHO_TEST_CHECK(Ctx, Output.BlendWeight == 0.0f);
		}
	};
	CheckBlend(Context, 0u, true); // deep below
	CheckBlend(Context, 1u, true); // transition midpoint
	CheckBlend(Context, 2u, true); // above
	CheckBlend(Context, 3u, true); // vertical wall
	CheckBlend(Context, 4u, false); // unmapped / outside
	MAHO_TEST_CHECK(Context, BlendCapture.Outputs[0].BlendWeight > 0.99f);
	MAHO_TEST_CHECK(Context, Near(BlendCapture.Outputs[1].BlendWeight, 0.5f, 0.02f));
	MAHO_TEST_CHECK(Context, BlendCapture.Outputs[2].BlendWeight < 0.01f);
	MAHO_TEST_CHECK(Context, BlendCapture.Outputs[3].BlendWeight < 0.01f);
	MAHO_TEST_CHECK_MSG(Context, Device.RecordWaitIdleDelta == 0u,
		"the blend session recording path must not call WaitIdle");

	BlendSession->Shutdown();
	BlendSession.reset();

	Device.ReleaseReadBuffers();
	MAHO_TEST_CHECK(Context, Device.Rhi->GetLiveResourceCount() == 0u);
	Device.Rhi->ShutdownDevice();
	MAHO_TEST_CHECK(Context, Device.Rhi->GetLastReclaimedLeakCount() == 0u);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationErrorCount() == 0u);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationWarningCount() == 0u);
}

// ── Case 3: disabled zero-regression ─────────────────────────────────────────────────────────────

void DisabledZeroRegression(Test::FCaseContext& Context)
{
	FPatchSpec Spec;
	std::vector<FTerrainTileSource> Patch = MakePatch(Spec);
	MAHO_TEST_REQUIRE_MSG(Context, PopulateNeighborBorderRings(
		std::span<FTerrainTileSource>(Patch.data(), Patch.size())),
		"PopulateNeighborBorderRings failed");

	// ── Default FBuildOptions{} identity / bytes / verification ───────────────────────────────
	FStaticMeshAsset Mesh;
	MAHO_TEST_REQUIRE_MSG(Context, BuildTerrainTileMesh(Patch[0], FTerrainBuildOptions{}, Mesh),
		"BuildTerrainTileMesh failed");
	GeometryBuilder::FSourceSection Section{ &Mesh };
	Section.MaterialSlotIndex = Patch[0].MaterialSlotIndex;
	const GeometryBuilder::FSettings Settings{};
	const GeometryBuilder::FInput Input{
		std::span<const GeometryBuilder::FSourceSection>(&Section, 1), Settings };
	FVirtualResourceId LeafId;
	std::vector<std::byte> LeafBytes;
	MAHO_TEST_REQUIRE(Context, GeometryBuilder::Identity(Input, LeafId));
	MAHO_TEST_REQUIRE(Context, GeometryBuilder::Build(Input, LeafBytes));
	auto LeafReader = std::make_shared<FVirtualResourceReader>();
	MAHO_TEST_REQUIRE(Context, TerrainDetail::OpenTerrainResourceReader(
		std::span<const std::byte>(LeafBytes.data(), LeafBytes.size()), LeafId, *LeafReader));
	MAHO_TEST_CHECK(Context, GeometryBuilder::Verify(Input, *LeafReader));

	const GH::FBuildOptions OptionsDefault{};
	GH::FBuildOptions OptionsEmpty;
	OptionsEmpty.ExternalLockedPositions.clear();
	FVirtualResourceId DagA;
	FVirtualResourceId DagB;
	FVirtualResourceId DagLegacy;
	std::vector<std::byte> BytesA;
	std::vector<std::byte> BytesB;
	std::vector<std::byte> BytesLegacy;
	MAHO_TEST_REQUIRE(Context, GH::Identity(LeafId, OptionsDefault, DagA));
	MAHO_TEST_REQUIRE(Context, GH::Identity(LeafId, OptionsEmpty, DagB));
	MAHO_TEST_REQUIRE(Context, GH::Identity(LeafId, DagLegacy));
	MAHO_TEST_CHECK(Context, DagA == DagB && DagA == DagLegacy);
	MAHO_TEST_REQUIRE(Context, GH::Build(*LeafReader, OptionsDefault, BytesA));
	MAHO_TEST_REQUIRE(Context, GH::Build(*LeafReader, OptionsEmpty, BytesB));
	MAHO_TEST_REQUIRE(Context, GH::Build(*LeafReader, BytesLegacy));
	MAHO_TEST_CHECK(Context, BytesA == BytesB && BytesA == BytesLegacy);
	MAHO_TEST_CHECK(Context, !BytesA.empty());

	auto DagReader = std::make_shared<FVirtualResourceReader>();
	MAHO_TEST_REQUIRE(Context, TerrainDetail::OpenTerrainResourceReader(
		std::span<const std::byte>(BytesA.data(), BytesA.size()), DagA, *DagReader));
	GH::FHierarchy Hierarchy;
	MAHO_TEST_CHECK(Context, GH::Verify(*LeafReader, *DagReader, OptionsDefault, Hierarchy));
	MAHO_TEST_CHECK(Context, !Hierarchy.Roots.empty());

	// A non-empty external-lock list must produce a distinct identity and bytes.
	FTerrainNaniteTile LockedTile;
	{
		std::string Error;
		MAHO_TEST_REQUIRE_MSG(Context, BuildTerrainTileNanite(Patch[0], FTerrainBuildOptions{},
			LockedTile, &Error), "locked terrain tile build failed: " + Error);
	}
	MAHO_TEST_REQUIRE(Context, !LockedTile.LockedBorderPositionIds.empty());
	GH::FBuildOptions OptionsLocked;
	OptionsLocked.ExternalLockedPositions = LockedTile.LockedBorderPositionIds;
	FVirtualResourceId DagLocked;
	std::vector<std::byte> BytesLocked;
	MAHO_TEST_REQUIRE(Context, GH::Identity(LeafId, OptionsLocked, DagLocked));
	MAHO_TEST_REQUIRE(Context, GH::Build(*LeafReader, OptionsLocked, BytesLocked));
	MAHO_TEST_CHECK(Context, DagLocked != DagA);
	MAHO_TEST_CHECK(Context, BytesLocked != BytesA);
	MAHO_TEST_CHECK(Context, BytesLocked == LockedTile.GhieBytes);

	// ── Device: disabled RVT / disabled prop-terrain blend short-circuit paths ────────────────
	FRvtDevice Device;
	MAHO_TEST_REQUIRE_MSG(Context, Device.Start(Context), Device.Error);

	FRvtVolumeDesc Volume;
	Volume.Origin = FVec3{ 0.0f, 0.0f, 0.0f };
	Volume.AxisX = FVec3{ 1.0f, 0.0f, 0.0f };
	Volume.AxisZ = FVec3{ 0.0f, 0.0f, 1.0f };
	Volume.SizeXZ = FVec2{ 2.0f, 2.0f };
	Volume.MinY = 0.0f;
	Volume.MaxY = 1.0f;
	FRvtSplatInput Splat;
	Splat.HeightmapWidth = 2u;
	Splat.HeightmapHeight = 2u;
	Splat.LayerCount = 1u;
	Splat.Heightmap = { 1000u, 2000u, 3000u, 4000u };
	Splat.Weightmaps = { 255u, 200u, 150u, 100u };
	Splat.QuadSize = 1.0f;
	Splat.Layers[0].BaseColor = FVec3{ 0.25f, 0.5f, 0.75f };
	Splat.Layers[0].Roughness = 0.4f;
	Splat.Layers[0].Specular = 0.6f;

	std::vector<FRvtGpuSampleQuery> Queries;
	Queries.push_back(MakeQuery(0.5f, 1.25f, 0.75f, FVec3{ 0.123f, 0.456f, 0.789f }, 0.321f,
		0.654f, FVec3{ 0.3f, 0.4f, 0.5f }, 1.0f, 0u));
	Queries.push_back(MakeQuery(1.25f, 2.5f, 1.5f, FVec3{ 0.9f, 0.2f, 0.4f }, 0.8f, 0.1f,
		FVec3{ -0.2f, 0.9f, 0.3f }, 1.0f, 0u));
	const std::uint32_t SampleCount = static_cast<std::uint32_t>(Queries.size());

	// C1: bEnableRvt = false is the exact prop passthrough with no feedback.
	{
		FRvtConfig Config;
		Config.VirtualPagesX = 4u;
		Config.VirtualPagesY = 4u;
		Config.TileSize = 16u;
		Config.BorderSize = 2u;
		Config.PhysicalPoolPages = 4u;
		Config.bEnableRvt = false;
		Config.bEnableRvtBlend = false;
		std::unique_ptr<IRuntimeVirtualTexture> Session = Device.Service->CreateSession();
		MAHO_TEST_REQUIRE(Context, Session != nullptr);
		{
			std::string Error;
			MAHO_TEST_REQUIRE_MSG(Context, Session->Initialize(*Device.Rhi, *Device.Library, Config,
				Volume, &Error), "disabled RVT session initialize failed: " + Error);
			MAHO_TEST_REQUIRE_MSG(Context, Session->SetSplatSource(Splat, &Error),
				"disabled RVT SetSplatSource failed: " + Error);
		}
		MAHO_TEST_REQUIRE_MSG(Context, Session->SetSampleQueries(Queries), Device.Error);
		const bool bRan = Device.RunFrame([&](IRHICommandList& List)
		{
			if (!Session->FlushPageTableUpload(List)) return false;
			if (!Session->RecordSampleAndFeedback(List, SampleCount)) return false;
			RecordFrameReadback(List, *Session, Device, SampleCount);
			return true;
		});
		MAHO_TEST_REQUIRE_MSG(Context, bRan, "disabled RVT frame failed");
		FFrameCapture Capture;
		MAHO_TEST_REQUIRE_MSG(Context, ReadFrameCapture(Device, *Session, SampleCount, Capture),
			"disabled RVT readback failed");
		for (std::uint32_t At = 0; At < SampleCount; ++At)
		{
			const FRvtGpuSampleOutput& Output = Capture.Outputs[At];
			const FRvtGpuSampleQuery& Query = Queries[At];
			MAHO_TEST_CHECK(Context, Output.PageStatus == ERvtPageStatus::Disabled);
			MAHO_TEST_CHECK(Context, Output.BlendWeight == 0.0f);
			MAHO_TEST_CHECK(Context, Output.BaseColor.X == Query.PropBaseColor.X
				&& Output.BaseColor.Y == Query.PropBaseColor.Y
				&& Output.BaseColor.Z == Query.PropBaseColor.Z);
			MAHO_TEST_CHECK(Context, Output.Roughness == Query.PropRoughness);
			MAHO_TEST_CHECK(Context, Output.Specular == Query.PropSpecular);
			MAHO_TEST_CHECK(Context, Output.WorldHeight == Query.WorldPos.Y);
			MAHO_TEST_CHECK(Context,
				Output.WorldNormal.Dot(Query.PropNormal.Normalized()) > 0.9999f);
		}
		MAHO_TEST_CHECK_MSG(Context, Capture.Feedback[0] == 0u,
			"bEnableRvt == false must not emit any feedback request");
		MAHO_TEST_CHECK(Context, Session->GetStats().TotalBakes == 0u);
		Session->Shutdown();
		Session.reset();
	}

	// C2: bEnableRvt = true, bEnableRvtBlend = false. The prop-terrain blend is disabled, so the
	// output is the deterministic RVT fallback (never the prop material); sampling still emits
	// feedback because the page-table driven path is active.
	{
		FRvtConfig Config;
		Config.VirtualPagesX = 4u;
		Config.VirtualPagesY = 4u;
		Config.TileSize = 16u;
		Config.BorderSize = 2u;
		Config.PhysicalPoolPages = 4u;
		Config.FallbackBaseColor = FVec3{ 0.11f, 0.22f, 0.33f };
		Config.FallbackRoughness = 0.44f;
		Config.FallbackSpecular = 0.55f;
		Config.FallbackWorldY = -3.5f;
		Config.bEnableRvt = true;
		Config.bEnableRvtBlend = false;
		std::unique_ptr<IRuntimeVirtualTexture> Session = Device.Service->CreateSession();
		MAHO_TEST_REQUIRE(Context, Session != nullptr);
		{
			std::string Error;
			MAHO_TEST_REQUIRE_MSG(Context, Session->Initialize(*Device.Rhi, *Device.Library, Config,
				Volume, &Error), "blend-disabled RVT session initialize failed: " + Error);
			MAHO_TEST_REQUIRE_MSG(Context, Session->SetSplatSource(Splat, &Error),
				"blend-disabled RVT SetSplatSource failed: " + Error);
		}
		MAHO_TEST_REQUIRE_MSG(Context, Session->SetSampleQueries(Queries), Device.Error);
		const bool bRan = Device.RunFrame([&](IRHICommandList& List)
		{
			if (!Session->FlushPageTableUpload(List)) return false;
			if (!Session->RecordSampleAndFeedback(List, SampleCount)) return false;
			RecordFrameReadback(List, *Session, Device, SampleCount);
			return true;
		});
		MAHO_TEST_REQUIRE_MSG(Context, bRan, "blend-disabled RVT frame failed");
		FFrameCapture Capture;
		MAHO_TEST_REQUIRE_MSG(Context, ReadFrameCapture(Device, *Session, SampleCount, Capture),
			"blend-disabled RVT readback failed");
		FRvtStats Stats = Session->GetStats();
		MAHO_TEST_CHECK(Context, Stats.TotalBakes == 0u);
		for (std::uint32_t At = 0; At < SampleCount; ++At)
		{
			const FRvtGpuSampleOutput& Output = Capture.Outputs[At];
			MAHO_TEST_CHECK(Context, Output.PageStatus == ERvtPageStatus::Fallback);
			MAHO_TEST_CHECK(Context, Output.BlendWeight == 1.0f);
			MAHO_TEST_CHECK(Context, Output.BaseColor.X == Config.FallbackBaseColor.X
				&& Output.BaseColor.Y == Config.FallbackBaseColor.Y
				&& Output.BaseColor.Z == Config.FallbackBaseColor.Z);
			MAHO_TEST_CHECK(Context, Output.Roughness == Config.FallbackRoughness);
			MAHO_TEST_CHECK(Context, Output.Specular == Config.FallbackSpecular);
			MAHO_TEST_CHECK(Context, Output.WorldHeight == Config.FallbackWorldY);
			MAHO_TEST_CHECK(Context, Output.WorldNormal.Dot(FVec3{ 0.0f, 1.0f, 0.0f }) > 0.9999f);
		}
		MAHO_TEST_CHECK_MSG(Context, Capture.Feedback[0] > 0u,
			"the page-table driven path must still emit feedback while the prop blend is off");
		MAHO_TEST_CHECK_MSG(Context, Device.RecordWaitIdleDelta == 0u,
			"the disabled-path recording must not call WaitIdle");
		Session->Shutdown();
		Session.reset();
	}

	Device.ReleaseReadBuffers();
	MAHO_TEST_CHECK(Context, Device.Rhi->GetLiveResourceCount() == 0u);
	Device.Rhi->ShutdownDevice();
	MAHO_TEST_CHECK(Context, Device.Rhi->GetLastReclaimedLeakCount() == 0u);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationErrorCount() == 0u);
	MAHO_TEST_CHECK(Context, Device.Rhi->GetValidationWarningCount() == 0u);
}

} // namespace

MAHO_TEST_CASE("Terrain.NaniteTileBorderLockingAndHeightfield", NaniteTileBorderLockingAndHeightfield)
MAHO_TEST_CASE("VirtualTexture.RvtFeedbackBakeLruAndBlendDevice", RvtFeedbackBakeLruAndBlendDevice)
MAHO_TEST_CASE("Terrain.DisabledZeroRegression", DisabledZeroRegression)
