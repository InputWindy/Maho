/// @file
/// @brief The water mechanism's private arithmetic: configuration clamping, the resolved Gerstner stack
///        (with the per-train constants BOTH the CPU reference and the shader consume) and the std140 row
///        packing the frame block is built from.
///
/// Kept separate from `Public/Water/IWater.h` on purpose: the public header carries the value math a
/// consumer needs (surface evaluation, absorption, Fresnel, caustics, the Reverse-Z inverse projection),
/// while everything here is bookkeeping the MODULE owns -- which bounds and which defaults a configuration
/// is normalised with, and exactly which numbers travel to the GPU. A consumer therefore cannot depend on
/// the clamp details, and the module can tighten them without breaking an ABI.
#pragma once

#include <Water/IWater.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho::WaterMath
{

/// @brief The resolved, clamped wave stack plus every derived constant the frame block ships.
///
/// `RawTotalSteepness` is what the caller ASKED for and `TotalSteepness` is what survived the clamp: the
/// pair is what lets a regression prove the anti-knot clamp actually fired instead of merely being present.
struct FResolvedWaves
{
	std::array<FGerstnerWave, KWaterMaxGerstnerWaves> Waves{};
	std::array<FWaterWaveConstants, KWaterMaxGerstnerWaves> Constants{};
	std::uint32_t Count = 0;
	float         TotalSteepness = 0.0f;
	float         RawTotalSteepness = 0.0f;
	bool          bClamped = false;
};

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
///
/// The absorption triple is clamped to `[0, 8]` per metre: an absorption of 0 would make the water
/// perfectly clear (and `1 - T` exactly 0, i.e. no in-scattering at all), while an unbounded one would
/// turn `exp(-A * depth)` into a NaN-free but useless black hole, so both ends are worth pinning.
[[nodiscard]] inline FWaterConfig NormalizeConfig(const FWaterConfig& In) noexcept
{
	FWaterConfig Out = In;

	Out.WaterLevelY = ClampFloat(Out.WaterLevelY, -100000.0f, 100000.0f);
	Out.WaveCount = (In.WaveCount < 1u) ? 1u
		: ((In.WaveCount > KWaterMaxGerstnerWaves) ? KWaterMaxGerstnerWaves : In.WaveCount);
	Out.MaxTotalSteepness = ClampFloat(In.MaxTotalSteepness, 0.01f, KWaterMaxTotalSteepness);

	Out.AbsorptionRGB = FVec3{ ClampFloat(In.AbsorptionRGB.X, 0.0f, 8.0f),
		ClampFloat(In.AbsorptionRGB.Y, 0.0f, 8.0f), ClampFloat(In.AbsorptionRGB.Z, 0.0f, 8.0f) };
	Out.ScatterColor = FVec3{ ClampFloat(In.ScatterColor.X, 0.0f, 1.0f),
		ClampFloat(In.ScatterColor.Y, 0.0f, 1.0f), ClampFloat(In.ScatterColor.Z, 0.0f, 1.0f) };

	Out.F0 = ClampFloat(In.F0, 0.0f, 1.0f);
	Out.Roughness = ClampFloat(In.Roughness, 0.01f, 1.0f);
	Out.RefractionStrength = ClampFloat(In.RefractionStrength, 0.0f, 0.25f);
	Out.FoamDepth = ClampFloat(In.FoamDepth, 0.01f, 256.0f);
	Out.FoamIntensity = ClampFloat(In.FoamIntensity, 0.0f, 4.0f);
	Out.FoamNoiseScale = ClampFloat(In.FoamNoiseScale, 0.0f, 64.0f);

	Out.CausticsStrength = ClampFloat(In.CausticsStrength, 0.0f, 8.0f);
	Out.CausticsScale = ClampFloat(In.CausticsScale, 0.01f, 64.0f);
	Out.CausticsDepthFalloff = ClampFloat(In.CausticsDepthFalloff, 0.0f, 4.0f);

	Out.FlowSpeed = ClampFloat(In.FlowSpeed, 0.0f, 16.0f);
	Out.FlowScale = ClampFloat(In.FlowScale, 0.001f, 64.0f);
	Out.FlowNormalStrength = ClampFloat(In.FlowNormalStrength, 0.0f, 1.0f);
	Out.MaxWaterDepth = ClampFloat(In.MaxWaterDepth, 1.0f, 10000.0f);

	Out.MeshResolution = (In.MeshResolution < 2u) ? 2u : ((In.MeshResolution > 512u) ? 512u : In.MeshResolution);
	Out.MeshWorldSize = ClampFloat(In.MeshWorldSize, 4.0f, 65536.0f);
	return Out;
}

/// @brief Clamps the live wave count and resolves every train into its constants.
[[nodiscard]] inline FResolvedWaves ResolveWaves(const FWaterConfig& Config) noexcept
{
	FResolvedWaves Out{};

	const std::size_t Live = (Config.WaveCount < KWaterMaxGerstnerWaves)
		? static_cast<std::size_t>(Config.WaveCount)
		: static_cast<std::size_t>(KWaterMaxGerstnerWaves);

	Out.RawTotalSteepness = WaterTotalSteepness(
		std::span<const FGerstnerWave>(Config.Waves.data(), Live));

	Out.Count = WaterClampWaves(std::span<const FGerstnerWave>(Config.Waves.data(), Live),
		Config.MaxTotalSteepness, std::span<FGerstnerWave>(Out.Waves.data(), Out.Waves.size()));

	for (std::size_t Index = 0; Index < Out.Waves.size(); ++Index)
	{
		Out.Constants[Index] = WaterResolveWave(Out.Waves[Index]);
		Out.TotalSteepness += (Index < Out.Count) ? Out.Waves[Index].Steepness : 0.0f;
	}
	Out.bClamped = (Out.RawTotalSteepness > Out.TotalSteepness + 1.0e-6f);
	return Out;
}

/// @brief Fills the two `vec4[8]` rows the frame block ships (`x/y/z/w` documented in `FWaterGpuFrame`).
inline void FillWaveRows(const FResolvedWaves& Resolved, std::span<FVec4> OutWaves,
	std::span<FVec4> OutPhase) noexcept
{
	for (std::size_t Index = 0; Index < KWaterMaxGerstnerWaves; ++Index)
	{
		const FWaterWaveConstants& Constants = Resolved.Constants[Index];
		const bool bLive = Index < Resolved.Count && Constants.Steepness > 0.0f;
		const FVec4 Direction = bLive ? FVec4{ Constants.Direction.X, Constants.Direction.Y, 0.0f, 0.0f }
									  : FVec4{ 1.0f, 0.0f, 0.0f, 0.0f };
		if (Index < OutWaves.size())
		{
			OutWaves[Index] = FVec4{ Direction.X, Direction.Y, bLive ? Constants.Steepness : 0.0f,
				Constants.WaveNumber };
		}
		if (Index < OutPhase.size())
		{
			OutPhase[Index] = FVec4{ Constants.Omega, bLive ? Constants.Amplitude : 0.0f,
				(Constants.WaveNumber > 0.0f) ? ((2.0f * KPi) / Constants.WaveNumber) : 0.0f, 0.0f };
		}
	}
}

/// @brief The horizontal Jacobian bound a clamped stack guarantees, as a diagnostic string value.
///
/// `sum(Steepness) < 1` is the loop-closing condition of a Gerstner stack: the horizontal map's Jacobian
/// never reaches zero, so no crest can knot. Returning the budget itself (rather than a boolean) lets a
/// test print how much headroom a configuration leaves.
[[nodiscard]] inline float JacobianHeadroom(float TotalSteepness) noexcept
{
	return 1.0f - ((TotalSteepness > 0.0f) ? TotalSteepness : 0.0f);
}

} // namespace Maho::WaterMath
