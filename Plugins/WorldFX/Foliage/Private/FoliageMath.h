/// @file
/// @brief The meadow mechanism's private arithmetic: configuration clamping, the resolved density-layer
///        plan and the CPU placement reference generator.
///
/// Kept separate from `Public/Foliage/IFoliage.h` on purpose: the public header carries the value math a
/// consumer needs (the placement kernel, the wind, the interaction stepper, the packing, the frustum), while
/// everything here is bookkeeping the MODULE owns -- which bounds a configuration is normalised with, how a
/// layer turns into a concrete grid, and how the CPU walks that grid. A consumer therefore cannot depend on
/// the clamp details, and the module can tighten them without breaking an ABI.
#pragma once

#include <Foliage/IFoliage.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::FoliageDetail
{

/// @brief Clamps one float into `[Low, High]`, mapping a NaN to `Low`.
[[nodiscard]] inline float ClampFloat(float Value, float Low, float High) noexcept
{
	if (!(Value == Value))
	{
		return Low;
	}
	return (Value < Low) ? Low : ((Value > High) ? High : Value);
}

/// @brief Normalises every field of a configuration into its documented bound.
[[nodiscard]] inline FFoliageConfig NormalizeConfig(const FFoliageConfig& In) noexcept
{
	FFoliageConfig Out = In;

	Out.LayerCount = (In.LayerCount < 1u) ? 1u
		: ((In.LayerCount > KFoliageMaxLayers) ? KFoliageMaxLayers : In.LayerCount);

	Out.MaxVisibleBlades = (In.MaxVisibleBlades < 16u) ? 16u
		: ((In.MaxVisibleBlades > KFoliageMaxBladeCapacity) ? KFoliageMaxBladeCapacity
														   : In.MaxVisibleBlades);

	Out.WorldSizeX = ClampFloat(In.WorldSizeX, 1.0f, 65536.0f);
	Out.WorldSizeZ = ClampFloat(In.WorldSizeZ, 1.0f, 65536.0f);
	Out.BladeHeight = ClampFloat(In.BladeHeight, 0.01f, 8.0f);
	Out.BladeWidth = ClampFloat(In.BladeWidth, 0.001f, 1.0f);
	Out.BendStrength = ClampFloat(In.BendStrength, 0.0f, 8.0f);
	Out.TipSharpness = ClampFloat(In.TipSharpness, 0.25f, 8.0f);
	Out.TranslucencyStrength = ClampFloat(In.TranslucencyStrength, 0.0f, 8.0f);
	Out.TranslucencyPower = ClampFloat(In.TranslucencyPower, 1.0f, 32.0f);
	Out.GroundColorBlend = ClampFloat(In.GroundColorBlend, 0.0f, 1.0f);
	Out.GroundColorUvScale = ClampFloat(In.GroundColorUvScale, 0.001f, 64.0f);
	Out.SlopeThreshold = ClampFloat(In.SlopeThreshold, 0.0f, 0.99f);
	Out.WaterLevel = ClampFloat(In.WaterLevel, -1.0e7f, 1.0e7f);
	Out.WaterClearance = ClampFloat(In.WaterClearance, 0.0f, 1024.0f);
	Out.DensityScale = ClampFloat(In.DensityScale, 0.0f, 1.0f);
	Out.Jitter = ClampFloat(In.Jitter, 0.0f, 0.95f);
	Out.BladeScaleMin = ClampFloat(In.BladeScaleMin, 0.05f, 4.0f);
	Out.BladeScaleMax = ClampFloat(In.BladeScaleMax, Out.BladeScaleMin, 4.0f);

	Out.RootTint = FVec3{ ClampFloat(In.RootTint.X, 0.0f, 1.0f), ClampFloat(In.RootTint.Y, 0.0f, 1.0f),
		ClampFloat(In.RootTint.Z, 0.0f, 1.0f) };
	Out.TipTint = FVec3{ ClampFloat(In.TipTint.X, 0.0f, 1.0f), ClampFloat(In.TipTint.Y, 0.0f, 1.0f),
		ClampFloat(In.TipTint.Z, 0.0f, 1.0f) };
	Out.TranslucencyColor = FVec3{ ClampFloat(In.TranslucencyColor.X, 0.0f, 1.0f),
		ClampFloat(In.TranslucencyColor.Y, 0.0f, 1.0f),
		ClampFloat(In.TranslucencyColor.Z, 0.0f, 1.0f) };

	Out.Wind.GustAmplitude = ClampFloat(In.Wind.GustAmplitude, 0.0f, 4.0f);
	Out.Wind.GustFrequency = ClampFloat(In.Wind.GustFrequency, 0.0f, 16.0f);
	Out.Wind.GustSpeed = ClampFloat(In.Wind.GustSpeed, 0.0f, 64.0f);
	Out.Wind.SwayAmplitude = ClampFloat(In.Wind.SwayAmplitude, 0.0f, 2.0f);
	Out.Wind.SwayFrequency = ClampFloat(In.Wind.SwayFrequency, 0.0f, 32.0f);
	Out.Wind.SwaySpeed = ClampFloat(In.Wind.SwaySpeed, 0.0f, 128.0f);
	Out.Wind.Droop = ClampFloat(In.Wind.Droop, 0.0f, 2.0f);

	Out.Interaction.Resolution = (In.Interaction.Resolution < 8u) ? 8u
		: ((In.Interaction.Resolution > KFoliageInteractionResolution) ? KFoliageInteractionResolution
																	   : In.Interaction.Resolution);
	Out.Interaction.WorldSize = ClampFloat(In.Interaction.WorldSize, 1.0f, 65536.0f);
	Out.Interaction.RecoverySpeed = ClampFloat(In.Interaction.RecoverySpeed, 0.0f, 64.0f);
	Out.Interaction.Strength = ClampFloat(In.Interaction.Strength, 0.0f, 8.0f);
	Out.Interaction.MaxBend = ClampFloat(In.Interaction.MaxBend, 0.01f, 8.0f);

	for (std::uint32_t Index = 0; Index < KFoliageMaxLayers; ++Index)
	{
		FFoliageLayer& Layer = Out.Layers[Index];
		Layer.Spacing = ClampFloat(Layer.Spacing, 0.02f, 64.0f);
		Layer.InnerRadius = ClampFloat(Layer.InnerRadius, 0.0f, 65536.0f);
		Layer.OuterRadius = ClampFloat(Layer.OuterRadius, 0.0f, 65536.0f);
		if (Layer.OuterRadius < Layer.InnerRadius + Layer.Spacing)
		{
			Layer.OuterRadius = Layer.InnerRadius + Layer.Spacing;
		}
		Layer.FadeStartRatio = ClampFloat(Layer.FadeStartRatio, 0.05f, 1.0f);
		Layer.DensityScale = ClampFloat(Layer.DensityScale, 0.0f, 1.0f);
	}
	return Out;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The W3.3 configuration clamps: the LOD ladder and the PivotPainter wind
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Normalises the per-instance LOD ladder into its documented, MONOTONIC form.
///
/// The ordering it enforces is the whole contract: `Lod0MaxDistance <= Lod1MaxDistance <=
/// ImpostorMaxDistance` (a ladder that went backwards would make a level unreachable, which reads as a
/// "the impostor never appears" bug rather than a configuration mistake), fade ratios in `[0.05, 1]`
/// (`0` would make the dither band collapse to a single distance and divide by zero), and a negative
/// per-archetype cull distance is normalised to `0` == "inherit `ImpostorMaxDistance`". NaN is mapped to
/// the low bound everywhere, so a hostile `.ini` can never produce a ladder that culls the world.
[[nodiscard]] inline FFoliageLodConfig NormalizeLodConfig(const FFoliageLodConfig& In) noexcept
{
	FFoliageLodConfig Out = In;

	Out.Lod0MaxDistance = ClampFloat(In.Lod0MaxDistance, 0.0f, 65536.0f);
	Out.Lod1MaxDistance = ClampFloat(In.Lod1MaxDistance, Out.Lod0MaxDistance, 65536.0f);
	Out.ImpostorMaxDistance = ClampFloat(In.ImpostorMaxDistance, Out.Lod1MaxDistance, 131072.0f);

	Out.Lod0FadeStartRatio = ClampFloat(In.Lod0FadeStartRatio, 0.05f, 1.0f);
	Out.Lod1FadeStartRatio = ClampFloat(In.Lod1FadeStartRatio, 0.05f, 1.0f);
	Out.ImpostorFadeStartRatio = ClampFloat(In.ImpostorFadeStartRatio, 0.05f, 1.0f);
	Out.DitherStrength = ClampFloat(In.DitherStrength, 0.0f, 1.0f);

	Out.Lod0MinCoverage = ClampFloat(In.Lod0MinCoverage, 0.0f, 1024.0f);
	Out.Lod1MinCoverage = ClampFloat(In.Lod1MinCoverage, 0.0f, 1024.0f);
	if (Out.Lod1MinCoverage > Out.Lod0MinCoverage)
	{
		Out.Lod1MinCoverage = Out.Lod0MinCoverage;
	}

	for (std::uint32_t Index = 0; Index < KFoliageLodMaxArchetypes; ++Index)
	{
		const float Value = In.ArchetypeCullDistances[Index];
		Out.ArchetypeCullDistances[Index] = (Value > 0.0f) ? ClampFloat(Value, 0.0f, 131072.0f) : 0.0f;
	}
	return Out;
}

/// @brief Normalises the PivotPainter wind into its documented bounds (a NaN is never propagated).
[[nodiscard]] inline FFoliagePivotWindConfig NormalizePivotWindConfig(
	const FFoliagePivotWindConfig& In) noexcept
{
	FFoliagePivotWindConfig Out = In;

	Out.TrunkAmplitude = ClampFloat(In.TrunkAmplitude, 0.0f, 8.0f);
	Out.TrunkFrequency = ClampFloat(In.TrunkFrequency, 0.0f, 16.0f);
	Out.TrunkSpeed = ClampFloat(In.TrunkSpeed, 0.0f, 64.0f);
	Out.TrunkDroop = ClampFloat(In.TrunkDroop, 0.0f, 2.0f);

	Out.BranchAmplitude = ClampFloat(In.BranchAmplitude, 0.0f, 1.5f);
	Out.BranchFrequency = ClampFloat(In.BranchFrequency, 0.0f, 64.0f);
	Out.BranchSpeed = ClampFloat(In.BranchSpeed, 0.0f, 256.0f);
	Out.BranchPhaseScale = ClampFloat(In.BranchPhaseScale, 0.0f, 64.0f);
	Out.BranchHeightStart = ClampFloat(In.BranchHeightStart, 0.0f, 1.0f);

	const float DirectionLengthSq = In.Direction.X * In.Direction.X + In.Direction.Y * In.Direction.Y;
	if (!(DirectionLengthSq > 1.0e-12f))
	{
		Out.Direction = FVec2{ 1.0f, 0.0f };
	}
	else
	{
		const float Inv = 1.0f / std::sqrt(DirectionLengthSq);
		Out.Direction = FVec2{ In.Direction.X * Inv, In.Direction.Y * Inv };
	}
	return Out;
}

/// @brief Resolves `LayerCount` layers into concrete grids centred on `CameraXZ`.
///
/// `Plan.CenterX / CenterZ` is the eye (the ring / fade / density window), NOT the lattice origin: the
/// lattice itself is snapped to whole WORLD cells by `FoliageWorldCellOf`, which is what keeps every blade
/// pinned to a world position instead of sliding along with the camera.
///
/// A layer's square grid has to COVER its outer circle, so `Count = ceil(2 * OuterRadius / Spacing)`; the
/// annulus rejection then throws away the corners it does not need. That keeps the dispatch a plain 2D
/// grid (no per-layer offset table, no scatter list) while the cells themselves are still a disc.
///
/// @note The total cell budget is enforced HERE, not by the generator: `sum(CountX * CountZ)` is clamped
///       down to `MaxVisibleBlades`, which is exactly what makes the GPU's `atomicAdd` safe without a
///       second clamping pass. Cells are removed from the LARGEST layer first, so a tight budget costs
///       the distant layers (where a blade is a few pixels) and never the ones at the player's feet.
/// @return The number of plans written (`0` when the output span is empty).
[[nodiscard]] inline std::uint32_t PlanLayers(const FFoliageConfig& Config, FVec2 CameraXZ,
	std::span<FFoliageLayerPlan> OutPlans) noexcept
{
	if (OutPlans.empty())
	{
		return 0u;
	}
	const std::uint32_t Count = (Config.LayerCount < KFoliageMaxLayers) ? Config.LayerCount
																	   : KFoliageMaxLayers;
	const std::uint32_t Live = (Count < OutPlans.size()) ? Count : static_cast<std::uint32_t>(OutPlans.size());

	for (std::uint32_t Index = 0; Index < Live; ++Index)
	{
		const FFoliageLayer& Layer = Config.Layers[Index];
		FFoliageLayerPlan&   Plan = OutPlans[Index];
		Plan = FFoliageLayerPlan{};
		Plan.Layer = Index;
		Plan.CenterX = CameraXZ.X;
		Plan.CenterZ = CameraXZ.Y;
		Plan.Spacing = Layer.Spacing;
		Plan.InnerRadius = Layer.InnerRadius;
		Plan.OuterRadius = Layer.OuterRadius;
		Plan.FadeStart = Layer.OuterRadius * Layer.FadeStartRatio;
		Plan.FadeEnd = Layer.OuterRadius;
		Plan.DensityScale = Layer.DensityScale;
		Plan.Seed = Layer.Seed;

		const float Span = 2.0f * Layer.OuterRadius / ((Layer.Spacing > 0.0f) ? Layer.Spacing : 0.25f);
		std::uint32_t Cells = static_cast<std::uint32_t>(std::ceil(Span));
		Cells = (Cells < 1u) ? 1u : ((Cells > 1024u) ? 1024u : Cells);
		Plan.CountX = Cells;
		Plan.CountZ = Cells;
	}

	// The capacity budget: shrink the largest layer until the plan fits.
	const std::uint64_t Capacity = Config.MaxVisibleBlades;
	std::uint64_t       Total = 0;
	for (std::uint32_t Index = 0; Index < Live; ++Index)
	{
		Total += static_cast<std::uint64_t>(OutPlans[Index].CountX) * OutPlans[Index].CountZ;
	}
	if (Total > Capacity && Total > 0u)
	{
		const float Scale = std::sqrt(static_cast<float>(Capacity) / static_cast<float>(Total)) * 0.995f;
		for (std::uint32_t Index = 0; Index < Live; ++Index)
		{
			const std::uint32_t X = static_cast<std::uint32_t>(
				static_cast<float>(OutPlans[Index].CountX) * Scale);
			const std::uint32_t Z = static_cast<std::uint32_t>(
				static_cast<float>(OutPlans[Index].CountZ) * Scale);
			OutPlans[Index].CountX = (X < 1u) ? 1u : X;
			OutPlans[Index].CountZ = (Z < 1u) ? 1u : Z;
		}
		// A bounded fix-up: the float scaling above is exact enough that this loop runs a handful of
		// times at most, and the guard makes the bound unconditional.
		for (std::uint32_t Pass = 0; Pass < 4096u; ++Pass)
		{
			Total = 0;
			for (std::uint32_t Index = 0; Index < Live; ++Index)
			{
				Total += static_cast<std::uint64_t>(OutPlans[Index].CountX) * OutPlans[Index].CountZ;
			}
			if (Total <= Capacity)
			{
				break;
			}
			std::uint32_t Largest = 0u;
			for (std::uint32_t Index = 1; Index < Live; ++Index)
			{
				if (OutPlans[Index].CountX * OutPlans[Index].CountZ
					> OutPlans[Largest].CountX * OutPlans[Largest].CountZ)
				{
					Largest = Index;
				}
			}
			if (OutPlans[Largest].CountX <= 1u && OutPlans[Largest].CountZ <= 1u)
			{
				break; // every layer is a single cell: one blade per layer is the smallest meadow possible
			}
			if (OutPlans[Largest].CountX > 1u)
			{
				--OutPlans[Largest].CountX;
			}
			if (OutPlans[Largest].CountZ > 1u)
			{
				--OutPlans[Largest].CountZ;
			}
		}
	}
	return Live;
}

/// @brief One bilinear height sample of a host-side height field (`Uv = world / extent + 0.5`).
///
/// `Spacing` in the height map is the world edge divided by the resolution; out-of-range samples clamp to
/// the edge texel, exactly like the `LinearClamp` sampler the GPU path uses.
[[nodiscard]] inline bool SampleHeightCpu(std::span<const float> Heights, std::uint32_t Resolution,
	float WorldSizeX, float WorldSizeZ, float WorldX, float WorldZ, float& OutHeight) noexcept
{
	const std::size_t Texels = static_cast<std::size_t>(Resolution) * Resolution;
	if (Resolution == 0u || Heights.size() < Texels || !(WorldSizeX > 0.0f) || !(WorldSizeZ > 0.0f))
	{
		return false;
	}
	const float U = WorldX / WorldSizeX + 0.5f;
	const float V = WorldZ / WorldSizeZ + 0.5f;
	const float Resf = static_cast<float>(Resolution);
	const float X = std::fmin(std::fmax(U * Resf - 0.5f, 0.0f), Resf - 1.0f);
	const float Y = std::fmin(std::fmax(V * Resf - 0.5f, 0.0f), Resf - 1.0f);
	const std::uint32_t X0 = static_cast<std::uint32_t>(X);
	const std::uint32_t Y0 = static_cast<std::uint32_t>(Y);
	const std::uint32_t X1 = (X0 + 1u < Resolution) ? (X0 + 1u) : X0;
	const std::uint32_t Y1 = (Y0 + 1u < Resolution) ? (Y0 + 1u) : Y0;
	const float Fx = X - static_cast<float>(X0);
	const float Fy = Y - static_cast<float>(Y0);

	const auto At = [&Heights, Resolution](std::uint32_t Ix, std::uint32_t Iy) noexcept
	{ return Heights[static_cast<std::size_t>(Iy) * Resolution + Ix]; };

	const float Top = At(X0, Y0) + (At(X1, Y0) - At(X0, Y0)) * Fx;
	const float Bottom = At(X0, Y1) + (At(X1, Y1) - At(X0, Y1)) * Fx;
	OutHeight = Top + (Bottom - Top) * Fy;
	return true;
}

/// @brief The central-difference normal of a host-side height field (the GLSL `FoliageTerrainNormal`).
[[nodiscard]] inline bool SampleNormalCpu(std::span<const float> Heights, std::uint32_t Resolution,
	float WorldSizeX, float WorldSizeZ, float WorldX, float WorldZ, FVec3& OutNormal) noexcept
{
	if (Resolution == 0u)
	{
		return false;
	}
	const float Step = WorldSizeX / static_cast<float>(Resolution);
	float       Left = 0.0f;
	float       Right = 0.0f;
	float       Down = 0.0f;
	float       Up = 0.0f;
	if (!SampleHeightCpu(Heights, Resolution, WorldSizeX, WorldSizeZ, WorldX - Step, WorldZ, Left)
		|| !SampleHeightCpu(Heights, Resolution, WorldSizeX, WorldSizeZ, WorldX + Step, WorldZ, Right)
		|| !SampleHeightCpu(Heights, Resolution, WorldSizeX, WorldSizeZ, WorldX, WorldZ - Step, Down)
		|| !SampleHeightCpu(Heights, Resolution, WorldSizeX, WorldSizeZ, WorldX, WorldZ + Step, Up))
	{
		return false;
	}
	OutNormal = FVec3{ Left - Right, 2.0f * Step, Down - Up }.Normalized();
	return true;
}

/// @brief One bilinear density-mask sample (`R8` host copy; an empty mask reads as fully dense).
[[nodiscard]] inline float SampleDensityCpu(std::span<const std::uint8_t> Density, std::uint32_t Resolution,
	float WorldSizeX, float WorldSizeZ, float WorldX, float WorldZ) noexcept
{
	const std::size_t Texels = static_cast<std::size_t>(Resolution) * Resolution;
	if (Resolution == 0u || Density.size() < Texels)
	{
		return 1.0f;
	}
	const float U = std::fmin(std::fmax(WorldX / WorldSizeX + 0.5f, 0.0f), 1.0f);
	const float V = std::fmin(std::fmax(WorldZ / WorldSizeZ + 0.5f, 0.0f), 1.0f);
	const float Resf = static_cast<float>(Resolution);
	const std::uint32_t X = static_cast<std::uint32_t>(
		std::fmin(U * Resf, Resf - 1.0f));
	const std::uint32_t Y = static_cast<std::uint32_t>(
		std::fmin(V * Resf, Resf - 1.0f));
	return static_cast<float>(Density[static_cast<std::size_t>(Y) * Resolution + X]) / 255.0f;
}

/// @brief Walks the whole layer plan on the CPU and appends the surviving blades to `Out`.
///
/// This is the CPU reference generator AND the oracle the GPU path is cross-checked against: it
/// calls `FoliageEvaluateBladePlacementCpu` cell for cell, so the only difference to `Foliage.Generate` is
/// where the arithmetic runs.
/// @return The number of blades written (`<= Out.size()`).
[[nodiscard]] inline std::uint32_t GenerateBladesCpu(const FFoliageConfig& Config,
	std::span<const FFoliageLayerPlan> Plans, std::span<const float> Heights,
	std::span<const std::uint8_t> Density, std::uint32_t Resolution, std::span<const FVec4> FrustumPlanes,
	FVec3 CameraPos, std::span<FFoliageBladeGpu> Out) noexcept
{
	if (Out.empty())
	{
		return 0u;
	}
	std::uint32_t Written = 0u;
	const FVec2   CameraXZ{ CameraPos.X, CameraPos.Z };

	for (const FFoliageLayerPlan& Plan : Plans)
	{
		if (!(Plan.DensityScale > 0.0f))
		{
			continue;
		}
		for (std::uint32_t CellZ = 0; CellZ < Plan.CountZ; ++CellZ)
		{
			for (std::uint32_t CellX = 0; CellX < Plan.CountX; ++CellX)
			{
				if (Written >= Out.size())
				{
					return Written;
				}

				// The jitter is recomputed here only to know WHERE to sample: the placement kernel below
				// derives the identical position from the identical hash, so there is no second source of
				// truth for a cell's world position. The hash input is the WORLD cell (not the layer-local
				// index): that is what keeps the CPU fallback's meadow anchored to the ground exactly like
				// the GPU `Foliage.Generate` kernel.
				const FVec2 PlanCenter{ Plan.CenterX, Plan.CenterZ };
				const FVec3 Cell = FoliageCellSeed(FoliageWorldCellOf(PlanCenter, CellX, CellZ,
					Plan.CountX, Plan.CountZ, Plan.Spacing), Plan.Seed);
				const FVec3 JitterHash = FoliageHash3(Cell);
				const FVec2 Lattice = FoliageCellCenter(PlanCenter, CellX, CellZ,
					Plan.CountX, Plan.CountZ, Plan.Spacing);
				const float SampleX = Lattice.X
					+ (JitterHash.X - 0.5f) * 2.0f * Config.Jitter * Plan.Spacing;
				const float SampleZ = Lattice.Y
					+ (JitterHash.Y - 0.5f) * 2.0f * Config.Jitter * Plan.Spacing;

				FFoliagePlacementInput Input{};
				if (!SampleHeightCpu(Heights, Resolution, Config.WorldSizeX, Config.WorldSizeZ, SampleX,
						SampleZ, Input.Height)
					|| !SampleNormalCpu(Heights, Resolution, Config.WorldSizeX, Config.WorldSizeZ,
						SampleX, SampleZ, Input.Normal))
				{
					// No host-side height field: the fallback cannot know the ground, so it grows nothing.
					// `Stats::CpuGeneratedBlades == 0` is the honest report of that state.
					return Written;
				}
				Input.Density = SampleDensityCpu(Density, Resolution, Config.WorldSizeX, Config.WorldSizeZ,
					SampleX, SampleZ);

				const FFoliageBladeCpu Placed = FoliageEvaluateBladePlacementCpu(Config, Plan, CellX, CellZ,
					Input, FrustumPlanes, CameraXZ);
				if (!Placed.bValid)
				{
					continue;
				}
				Out[Written] = Placed.Blade;
				++Written;
			}
		}
	}
	return Written;
}

} // namespace Maho::FoliageDetail
