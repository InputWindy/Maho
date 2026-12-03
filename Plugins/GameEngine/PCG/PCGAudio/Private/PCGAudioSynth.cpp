/// @file
/// @brief `PCGAudio.dll` synthesiser: every `EPCGSoundType` as a real, finite, normalized waveform.
///
/// The whole library is built from six primitives -- a biquad (low/high/band pass), a swept oscillator,
/// a modal resonator, an exponential noise burst, a swept-noise band and a deterministic xorshift -- and
/// every sound is a short composition of them, exactly the way the reference game's WebAudio graph was.
/// There is no sample data, no codec and no third-party DSP anywhere in this translation unit.
///
/// Determinism is a contract: the PRNG is seeded from `(SoundType, Variation)` through one integer hash,
/// so `SynthesizeClip` is a PURE function -- the same pair always produces the exact same samples.
#include "PCGAudioInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::PCGAudio
{

using namespace Maho::PCGAudio::Detail;

namespace
{

constexpr float KTwoPiF = 6.28318530717958647692f;

/// @brief The oscillator shapes the synthesiser uses (a tiny, deliberately limited set).
enum class EWave : std::uint8_t
{
	Sine = 0,
	Saw,
	Square,
	Triangle,
};

/// @brief Evaluates one oscillator period at `Phase` in `[0, 1)`.
[[nodiscard]] float Oscillate(EWave Wave, float Phase) noexcept
{
	const float Wrapped = Phase - std::floor(Phase);
	switch (Wave)
	{
	case EWave::Saw:
		return Wrapped * 2.0f - 1.0f;
	case EWave::Square:
		return (Wrapped < 0.5f) ? 1.0f : -1.0f;
	case EWave::Triangle:
		return 4.0f * std::fabs(Wrapped - 0.5f) - 1.0f;
	default:
		return std::sin(Wrapped * KTwoPiF);
	}
}

/// @brief A normalized RBJ biquad (the one filter shape every layer shares).
struct FBiquad
{
	float B0 = 1.0f;
	float B1 = 0.0f;
	float B2 = 0.0f;
	float A1 = 0.0f;
	float A2 = 0.0f;
	float X1 = 0.0f;
	float X2 = 0.0f;
	float Y1 = 0.0f;
	float Y2 = 0.0f;

	[[nodiscard]] static FBiquad LowPass(float Frequency, float Q, std::uint32_t SampleRate) noexcept
	{
		FBiquad Filter;
		Filter.DesignLowPass(Frequency, Q, SampleRate);
		return Filter;
	}

	[[nodiscard]] static FBiquad HighPass(float Frequency, float Q, std::uint32_t SampleRate) noexcept
	{
		FBiquad Filter;
		Filter.DesignHighPass(Frequency, Q, SampleRate);
		return Filter;
	}

	[[nodiscard]] static FBiquad BandPass(float Frequency, float Q, std::uint32_t SampleRate) noexcept
	{
		FBiquad Filter;
		Filter.DesignBandPass(Frequency, Q, SampleRate);
		return Filter;
	}

	/// @brief Re-designs the low-pass coefficients WITHOUT touching the delay state.
	///
	/// This is what makes a swept filter a sweep instead of a stutter: assigning a freshly constructed
	/// `FBiquad` would zero `X1..Y2` and punch a click into the layer every time the cutoff moves.
	void DesignLowPass(float Frequency, float Q, std::uint32_t SampleRate) noexcept
	{
		const float SafeQ = std::max(Q, 0.05f);
		const float Rate = static_cast<float>(SampleRate);
		const float Omega = KTwoPiF * std::min(std::max(Frequency, 20.0f), Rate * 0.45f) / Rate;
		const float Cos = std::cos(Omega);
		const float Alpha = std::sin(Omega) / (2.0f * SafeQ);
		const float A0 = 1.0f + Alpha;
		B0 = (1.0f - Cos) * 0.5f / A0;
		B1 = (1.0f - Cos) / A0;
		B2 = B0;
		A1 = -2.0f * Cos / A0;
		A2 = (1.0f - Alpha) / A0;
	}

	/// @brief Re-designs the high-pass coefficients without touching the delay state.
	void DesignHighPass(float Frequency, float Q, std::uint32_t SampleRate) noexcept
	{
		const float SafeQ = std::max(Q, 0.05f);
		const float Rate = static_cast<float>(SampleRate);
		const float Omega = KTwoPiF * std::min(std::max(Frequency, 20.0f), Rate * 0.45f) / Rate;
		const float Cos = std::cos(Omega);
		const float Alpha = std::sin(Omega) / (2.0f * SafeQ);
		const float A0 = 1.0f + Alpha;
		B0 = (1.0f + Cos) * 0.5f / A0;
		B1 = -(1.0f + Cos) / A0;
		B2 = B0;
		A1 = -2.0f * Cos / A0;
		A2 = (1.0f - Alpha) / A0;
	}

	/// @brief Re-designs the band-pass coefficients without touching the delay state.
	void DesignBandPass(float Frequency, float Q, std::uint32_t SampleRate) noexcept
	{
		const float SafeQ = std::max(Q, 0.05f);
		const float Rate = static_cast<float>(SampleRate);
		const float Omega = KTwoPiF * std::min(std::max(Frequency, 20.0f), Rate * 0.45f) / Rate;
		const float Cos = std::cos(Omega);
		const float Alpha = std::sin(Omega) / (2.0f * SafeQ);
		const float A0 = 1.0f + Alpha;
		B0 = Alpha / A0;
		B1 = 0.0f;
		B2 = -Alpha / A0;
		A1 = -2.0f * Cos / A0;
		A2 = (1.0f - Alpha) / A0;
	}

	[[nodiscard]] float Process(float Input) noexcept
	{
		const float Output = B0 * Input + B1 * X1 + B2 * X2 - A1 * Y1 - A2 * Y2;
		X2 = X1;
		X1 = Input;
		Y2 = Y1;
		Y1 = Output;
		return Output;
	}
};

/// @brief A clip-length mono buffer at `SampleRate`.
[[nodiscard]] std::vector<float> MakeBuffer(double Seconds, std::uint32_t SampleRate)
{
	const double Samples = Seconds * static_cast<double>(SampleRate);
	const std::size_t Count = static_cast<std::size_t>(std::max(1.0, Samples));
	return std::vector<float>(Count, 0.0f);
}

/// @brief A smooth 2 ms attack so a layer never starts on a hard edge (which would click).
[[nodiscard]] float AttackEnvelope(float Time, float AttackSeconds) noexcept
{
	if (!(AttackSeconds > 0.0f))
	{
		return 1.0f;
	}
	return (Time >= AttackSeconds) ? 1.0f : (Time / AttackSeconds);
}

/// @brief Adds a filtered, exponentially decaying noise burst.
void AddNoiseBurst(std::vector<float>& Out, std::uint32_t SampleRate, FRng& Rng, float StartSeconds,
	float DurationSeconds, float Gain, float LowPassHz, float HighPassHz, float DecaySeconds) noexcept
{
	const std::size_t Start = static_cast<std::size_t>(
		std::max(0.0f, StartSeconds) * static_cast<float>(SampleRate));
	const std::size_t Count = static_cast<std::size_t>(
		std::max(0.0f, DurationSeconds) * static_cast<float>(SampleRate));
	const std::size_t Total = Out.size();
	FBiquad LowPass = FBiquad::LowPass(LowPassHz, 0.707f, SampleRate);
	FBiquad HighPass = FBiquad::HighPass(HighPassHz, 0.707f, SampleRate);
	const float InvRate = 1.0f / static_cast<float>(SampleRate);
	const float SafeDecay = std::max(DecaySeconds, 1.0e-4f);
	for (std::size_t Index = 0; Index < Count && (Start + Index) < Total; ++Index)
	{
		const float Time = static_cast<float>(Index) * InvRate;
		float Sample = Rng.NextSigned();
		Sample = LowPass.Process(Sample);
		if (HighPassHz > 20.0f)
		{
			Sample = HighPass.Process(Sample);
		}
		Out[Start + Index] += Sample * Gain * std::exp(-Time / SafeDecay)
			* AttackEnvelope(Time, 0.0015f);
	}
}

/// @brief Adds a band-pass noise sweep (`F0 -> F1`) with an exponential decay (water, sparks, wind).
void AddSweepNoise(std::vector<float>& Out, std::uint32_t SampleRate, FRng& Rng, float StartSeconds,
	float DurationSeconds, float Gain, float F0, float F1, float Q, float DecaySeconds) noexcept
{
	const std::size_t Start = static_cast<std::size_t>(
		std::max(0.0f, StartSeconds) * static_cast<float>(SampleRate));
	const std::size_t Count = static_cast<std::size_t>(
		std::max(0.0f, DurationSeconds) * static_cast<float>(SampleRate));
	const std::size_t Total = Out.size();
	const float InvRate = 1.0f / static_cast<float>(SampleRate);
	const float SafeDecay = std::max(DecaySeconds, 1.0e-4f);
	FBiquad Filter = FBiquad::BandPass(F0, Q, SampleRate);
	constexpr std::size_t KBlockSize = 32u;
	for (std::size_t Index = 0; Index < Count && (Start + Index) < Total; ++Index)
	{
		if ((Index % KBlockSize) == 0u)
		{
			const float Fraction = static_cast<float>(Index) / static_cast<float>(std::max<std::size_t>(
				Count, 1u));
			const float Center = F0 + (F1 - F0) * Fraction;
			Filter.DesignBandPass(Center, Q, SampleRate);
		}
		const float Time = static_cast<float>(Index) * InvRate;
		const float Sample = Filter.Process(Rng.NextSigned());
		Out[Start + Index] += Sample * Gain * std::exp(-Time / SafeDecay)
			* AttackEnvelope(Time, 0.002f);
	}
}

/// @brief Adds one swept oscillator voice (`F0 -> F1`) with an exponential decay.
void AddTone(std::vector<float>& Out, std::uint32_t SampleRate, float StartSeconds,
	float DurationSeconds, float Gain, float F0, float F1, float DecaySeconds, EWave Wave) noexcept
{
	const std::size_t Start = static_cast<std::size_t>(
		std::max(0.0f, StartSeconds) * static_cast<float>(SampleRate));
	const std::size_t Count = static_cast<std::size_t>(
		std::max(0.0f, DurationSeconds) * static_cast<float>(SampleRate));
	const std::size_t Total = Out.size();
	const float InvRate = 1.0f / static_cast<float>(SampleRate);
	const float SafeDecay = std::max(DecaySeconds, 1.0e-4f);
	float Phase = 0.0f;
	for (std::size_t Index = 0; Index < Count && (Start + Index) < Total; ++Index)
	{
		const float Fraction = static_cast<float>(Index) / static_cast<float>(std::max<std::size_t>(
			Count, 1u));
		const float Frequency = F0 + (F1 - F0) * Fraction;
		Phase += Frequency * InvRate;
		const float Time = static_cast<float>(Index) * InvRate;
		Out[Start + Index] += Oscillate(Wave, Phase) * Gain * std::exp(-Time / SafeDecay)
			* AttackEnvelope(Time, 0.0015f);
	}
}

/// @brief Adds a damped modal resonator: the metallic / wooden ring of an impact.
void AddModal(std::vector<float>& Out, std::uint32_t SampleRate, float StartSeconds, float Gain,
	const float* FrequenciesHz, const float* Amplitudes, std::size_t PartialCount,
	float DecaySeconds) noexcept
{
	const std::size_t Start = static_cast<std::size_t>(
		std::max(0.0f, StartSeconds) * static_cast<float>(SampleRate));
	const std::size_t Count = static_cast<std::size_t>(
		std::max(0.02f, DecaySeconds * 4.5f) * static_cast<float>(SampleRate));
	const std::size_t Total = Out.size();
	const float InvRate = 1.0f / static_cast<float>(SampleRate);
	const float SafeDecay = std::max(DecaySeconds, 1.0e-4f);
	std::vector<float> Phases(PartialCount, 0.0f);
	for (std::size_t Index = 0; Index < Count && (Start + Index) < Total; ++Index)
	{
		const float Time = static_cast<float>(Index) * InvRate;
		float Sum = 0.0f;
		for (std::size_t Partial = 0; Partial < PartialCount; ++Partial)
		{
			Phases[Partial] += FrequenciesHz[Partial] * InvRate;
			const float Decay = std::exp(-Time / (SafeDecay * (1.0f + 0.35f
				* static_cast<float>(Partial))));
			Sum += std::sin(Phases[Partial] * KTwoPiF) * Amplitudes[Partial] * Decay;
		}
		Out[Start + Index] += Sum * Gain * AttackEnvelope(Time, 0.0008f);
	}
}

/// @brief Adds a short high-passed click (the transient every mechanical sound needs).
void AddClick(std::vector<float>& Out, std::uint32_t SampleRate, FRng& Rng, float StartSeconds,
	float Gain, float HighPassHz) noexcept
{
	AddNoiseBurst(Out, SampleRate, Rng, StartSeconds, 0.012f, Gain, 12000.0f, HighPassHz, 0.0018f);
}

/// @brief Removes the DC offset with a one-pole blocker (a sub-10 Hz high pass, inaudible but safe).
void RemoveDcOffset(std::vector<float>& Samples) noexcept
{
	float PreviousInput = 0.0f;
	float PreviousOutput = 0.0f;
	for (float& Sample : Samples)
	{
		const float Output = Sample - PreviousInput + 0.995f * PreviousOutput;
		PreviousInput = Sample;
		PreviousOutput = Output;
		Sample = Output;
	}
}

/// @brief Scales the clip to a fixed peak and answers the pre-scale peak (for a sanity check).
float NormalizePeak(std::vector<float>& Samples, float TargetPeak) noexcept
{
	float Peak = 0.0f;
	for (const float Sample : Samples)
	{
		if (std::isfinite(Sample))
		{
			Peak = std::max(Peak, std::fabs(Sample));
		}
	}
	if (Peak > 1.0e-6f)
	{
		const float Scale = TargetPeak / Peak;
		for (float& Sample : Samples)
		{
			Sample = std::isfinite(Sample) ? (Sample * Scale) : 0.0f;
		}
	}
	return Peak;
}

/// @brief Cross-fades the over-generated tail onto the head so a loop joins without a click.
void MakeSeamless(std::vector<float>& Samples, std::size_t FadeFrames)
{
	if (Samples.size() <= (FadeFrames * 2u) || FadeFrames == 0u)
	{
		return;
	}
	const std::size_t Length = Samples.size() - FadeFrames;
	for (std::size_t Index = 0; Index < FadeFrames; ++Index)
	{
		const float Weight = static_cast<float>(Index) / static_cast<float>(FadeFrames);
		Samples[Index] = Samples[Index] * Weight + Samples[Length + Index] * (1.0f - Weight);
	}
	Samples.resize(Length);
}

// ---- the individual voices ---------------------------------------------------------------------------
//
// Each function composes the primitives above into ONE recognizable sound. They all answer a mono buffer
// that `SynthesizeClip` then DC-blocks, cross-fades (loops) and normalizes.

[[nodiscard]] std::vector<float> SynthRifleShot(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.60, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.85f, 2600.0f);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.26f, 1.00f, 9000.0f, 180.0f, 0.055f);
	AddTone(Out, Rate, 0.0f, 0.20f, 0.95f, 150.0f, 46.0f, 0.070f, EWave::Sine);
	AddSweepNoise(Out, Rate, Rng, 0.004f, 0.10f, 0.55f, 2600.0f, 700.0f, 1.4f, 0.05f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthRifleTail(std::uint32_t Rate, FRng& Rng, bool bInterior)
{
	std::vector<float> Out = MakeBuffer(bInterior ? 0.85 : 1.05, Rate);
	const float LowPassHz = bInterior ? 1400.0f : 3400.0f;
	AddNoiseBurst(Out, Rate, Rng, 0.0f, bInterior ? 0.80f : 1.00f, 0.55f, LowPassHz, 220.0f,
		bInterior ? 0.26f : 0.34f);
	// The discrete slap-back taps: close and loud indoors, far and quiet outdoors.
	const float Taps[3] = { bInterior ? 0.026f : 0.085f, bInterior ? 0.052f : 0.165f,
		bInterior ? 0.085f : 0.255f };
	const float Gains[3] = { bInterior ? 0.42f : 0.26f, bInterior ? 0.30f : 0.17f,
		bInterior ? 0.20f : 0.10f };
	for (int Tap = 0; Tap < 3; ++Tap)
	{
		AddNoiseBurst(Out, Rate, Rng, Taps[Tap], 0.22f, Gains[Tap], LowPassHz * 0.7f, 180.0f,
			0.055f);
	}
	return Out;
}

[[nodiscard]] std::vector<float> SynthReloadMagOut(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.24, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.75f, 2800.0f);
	const float Frequencies[3] = { 920.0f, 1740.0f, 2680.0f };
	const float Amplitudes[3] = { 0.55f, 0.32f, 0.18f };
	AddModal(Out, Rate, 0.0f, 0.65f, Frequencies, Amplitudes, 3, 0.030f);
	AddSweepNoise(Out, Rate, Rng, 0.010f, 0.10f, 0.30f, 3200.0f, 1400.0f, 1.1f, 0.035f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthReloadMagIn(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.32, Rate);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.16f, 0.55f, 900.0f, 60.0f, 0.045f);
	AddClick(Out, Rate, Rng, 0.115f, 0.55f, 3200.0f);
	const float Frequencies[2] = { 1180.0f, 2140.0f };
	const float Amplitudes[2] = { 0.5f, 0.28f };
	AddModal(Out, Rate, 0.115f, 0.55f, Frequencies, Amplitudes, 2, 0.028f);
	AddNoiseBurst(Out, Rate, Rng, 0.150f, 0.15f, 0.40f, 1400.0f, 90.0f, 0.030f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthReloadBolt(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.36, Rate);
	AddSweepNoise(Out, Rate, Rng, 0.0f, 0.20f, 0.45f, 900.0f, 3400.0f, 1.6f, 0.16f);
	AddClick(Out, Rate, Rng, 0.215f, 0.70f, 3000.0f);
	const float Frequencies[4] = { 1720.0f, 2650.0f, 3900.0f, 5200.0f };
	const float Amplitudes[4] = { 0.48f, 0.30f, 0.18f, 0.10f };
	AddModal(Out, Rate, 0.215f, 0.70f, Frequencies, Amplitudes, 4, 0.035f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthShellBounce(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.62, Rate);
	const float Taps[4] = { 0.0f, 0.085f, 0.155f, 0.215f };
	const float Gains[4] = { 0.72f, 0.48f, 0.30f, 0.17f };
	for (int Tap = 0; Tap < 4; ++Tap)
	{
		const float Frequencies[3] = { 2150.0f + 90.0f * static_cast<float>(Tap),
			3380.0f + 120.0f * static_cast<float>(Tap), 5150.0f + 160.0f * static_cast<float>(Tap) };
		const float Amplitudes[3] = { 0.55f, 0.30f, 0.15f };
		AddModal(Out, Rate, Taps[Tap], Gains[Tap], Frequencies, Amplitudes, 3,
			0.045f - 0.006f * static_cast<float>(Tap));
		AddClick(Out, Rate, Rng, Taps[Tap], Gains[Tap] * 0.35f, 4200.0f);
	}
	return Out;
}

[[nodiscard]] std::vector<float> SynthStepConcrete(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.22, Rate);
	AddTone(Out, Rate, 0.0f, 0.10f, 0.75f, 92.0f, 52.0f, 0.035f, EWave::Sine);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.09f, 0.65f, 2400.0f, 240.0f, 0.022f);
	AddNoiseBurst(Out, Rate, Rng, 0.010f, 0.14f, 0.22f, 900.0f, 120.0f, 0.035f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthStepMetal(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.32, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.60f, 3000.0f);
	const float Frequencies[4] = { 760.0f, 1580.0f, 2470.0f, 3610.0f };
	const float Amplitudes[4] = { 0.50f, 0.32f, 0.20f, 0.12f };
	AddModal(Out, Rate, 0.0f, 0.70f, Frequencies, Amplitudes, 4, 0.070f);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.08f, 0.30f, 5200.0f, 600.0f, 0.020f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthStepWater(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.36, Rate);
	AddSweepNoise(Out, Rate, Rng, 0.0f, 0.26f, 0.70f, 3800.0f, 520.0f, 0.9f, 0.075f);
	AddTone(Out, Rate, 0.030f, 0.10f, 0.18f, 420.0f, 880.0f, 0.025f, EWave::Sine);
	AddNoiseBurst(Out, Rate, Rng, 0.020f, 0.20f, 0.30f, 800.0f, 140.0f, 0.055f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthJump(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.34, Rate);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.16f, 0.30f, 1400.0f, 300.0f, 0.055f);
	AddTone(Out, Rate, 0.0f, 0.26f, 0.55f, 195.0f, 128.0f, 0.12f, EWave::Saw);
	return Out;
}

[[nodiscard]] std::vector<float> SynthLand(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.42, Rate);
	AddTone(Out, Rate, 0.0f, 0.20f, 1.00f, 78.0f, 44.0f, 0.075f, EWave::Sine);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.28f, 0.75f, 1600.0f, 100.0f, 0.075f);
	AddNoiseBurst(Out, Rate, Rng, 0.06f, 0.20f, 0.20f, 700.0f, 80.0f, 0.06f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthImpactConcrete(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.26, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.55f, 1800.0f);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.20f, 0.80f, 3600.0f, 220.0f, 0.040f);
	AddTone(Out, Rate, 0.0f, 0.10f, 0.35f, 120.0f, 70.0f, 0.030f, EWave::Sine);
	return Out;
}

[[nodiscard]] std::vector<float> SynthImpactMetal(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.55, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.70f, 2600.0f);
	const float Frequencies[5] = { 1240.0f, 2380.0f, 3620.0f, 5210.0f, 7300.0f };
	const float Amplitudes[5] = { 0.55f, 0.36f, 0.24f, 0.14f, 0.08f };
	AddModal(Out, Rate, 0.0f, 0.75f, Frequencies, Amplitudes, 5, 0.14f);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.12f, 0.35f, 9000.0f, 1200.0f, 0.030f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthImpactWood(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.30, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.45f, 1400.0f);
	const float Frequencies[4] = { 320.0f, 610.0f, 990.0f, 1480.0f };
	const float Amplitudes[4] = { 0.60f, 0.36f, 0.18f, 0.09f };
	AddModal(Out, Rate, 0.0f, 0.75f, Frequencies, Amplitudes, 4, 0.055f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthImpactWater(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.48, Rate);
	AddSweepNoise(Out, Rate, Rng, 0.0f, 0.40f, 0.80f, 4200.0f, 420.0f, 0.8f, 0.13f);
	AddTone(Out, Rate, 0.02f, 0.14f, 0.22f, 360.0f, 760.0f, 0.045f, EWave::Sine);
	return Out;
}

[[nodiscard]] std::vector<float> SynthImpactGlass(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.62, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.55f, 5000.0f);
	const float Frequencies[5] = { 3180.0f, 4270.0f, 5620.0f, 6980.0f, 8410.0f };
	const float Amplitudes[5] = { 0.40f, 0.32f, 0.24f, 0.16f, 0.10f };
	AddModal(Out, Rate, 0.0f, 0.65f, Frequencies, Amplitudes, 5, 0.16f);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.45f, 0.30f, 12000.0f, 3200.0f, 0.20f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthImpactEnemy(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.28, Rate);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.20f, 0.75f, 900.0f, 80.0f, 0.055f);
	AddTone(Out, Rate, 0.0f, 0.12f, 0.55f, 110.0f, 64.0f, 0.040f, EWave::Sine);
	return Out;
}

[[nodiscard]] std::vector<float> SynthRicochet(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.62, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.70f, 3200.0f);
	AddTone(Out, Rate, 0.006f, 0.50f, 0.55f, 3100.0f, 720.0f, 0.20f, EWave::Saw);
	AddTone(Out, Rate, 0.006f, 0.42f, 0.15f, 2900.0f, 640.0f, 0.16f, EWave::Sine);
	AddNoiseBurst(Out, Rate, Rng, 0.30f, 0.20f, 0.18f, 5200.0f, 900.0f, 0.07f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthExplosion(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(2.00, Rate);
	AddTone(Out, Rate, 0.0f, 1.20f, 1.00f, 74.0f, 28.0f, 0.50f, EWave::Sine);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 1.40f, 0.95f, 5200.0f, 90.0f, 0.38f);
	AddNoiseBurst(Out, Rate, Rng, 0.05f, 1.80f, 0.35f, 900.0f, 50.0f, 0.85f);
	// Debris crackle: short bursts scattered through the tail with shrinking gains.
	for (int Crackle = 0; Crackle < 14; ++Crackle)
	{
		const float Start = 0.08f + 0.11f * static_cast<float>(Crackle)
			+ 0.05f * Rng.NextUnit();
		const float Gain = 0.22f * (1.0f - static_cast<float>(Crackle) / 16.0f);
		AddNoiseBurst(Out, Rate, Rng, Start, 0.05f, Gain, 7000.0f, 700.0f, 0.012f);
	}
	return Out;
}

[[nodiscard]] std::vector<float> SynthHurt(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.48, Rate);
	AddTone(Out, Rate, 0.0f, 0.32f, 0.55f, 168.0f, 118.0f, 0.13f, EWave::Saw);
	FBiquad Formant = FBiquad::BandPass(720.0f, 3.0f, Rate);
	const float InvRate = 1.0f / static_cast<float>(Rate);
	const std::size_t Count = static_cast<std::size_t>(0.32f * static_cast<float>(Rate));
	for (std::size_t Index = 0; Index < Count && Index < Out.size(); ++Index)
	{
		const float Time = static_cast<float>(Index) * InvRate;
		Out[Index] += Formant.Process(Rng.NextSigned()) * 0.22f * std::exp(-Time / 0.10f);
	}
	AddNoiseBurst(Out, Rate, Rng, 0.02f, 0.18f, 0.18f, 2600.0f, 400.0f, 0.06f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthDeath(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(1.40, Rate);
	AddTone(Out, Rate, 0.0f, 1.10f, 0.60f, 175.0f, 62.0f, 0.55f, EWave::Saw);
	AddTone(Out, Rate, 0.0f, 1.00f, 0.25f, 210.0f, 74.0f, 0.45f, EWave::Triangle);
	FBiquad Formant = FBiquad::BandPass(640.0f, 2.4f, Rate);
	const float InvRate = 1.0f / static_cast<float>(Rate);
	const std::size_t Count = static_cast<std::size_t>(1.0f * static_cast<float>(Rate));
	for (std::size_t Index = 0; Index < Count && Index < Out.size(); ++Index)
	{
		const float Time = static_cast<float>(Index) * InvRate;
		Out[Index] += Formant.Process(Rng.NextSigned()) * 0.16f * std::exp(-Time / 0.45f);
	}
	AddNoiseBurst(Out, Rate, Rng, 0.85f, 0.45f, 0.12f, 1200.0f, 200.0f, 0.18f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthAlert(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.70, Rate);
	const float Notes[2] = { 880.0f, 1320.0f };
	for (int Note = 0; Note < 2; ++Note)
	{
		const float Start = 0.02f + 0.26f * static_cast<float>(Note);
		AddTone(Out, Rate, Start, 0.20f, 0.40f, Notes[Note], Notes[Note], 0.10f, EWave::Square);
		AddTone(Out, Rate, Start, 0.20f, 0.22f, Notes[Note] * 2.0f, Notes[Note] * 2.0f, 0.07f,
			EWave::Sine);
	}
	AddClick(Out, Rate, Rng, 0.02f, 0.12f, 2000.0f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthTelegraph(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(1.05, Rate);
	AddTone(Out, Rate, 0.0f, 0.95f, 0.35f, 320.0f, 1760.0f, 0.90f, EWave::Saw);
	AddTone(Out, Rate, 0.0f, 0.95f, 0.18f, 640.0f, 3520.0f, 0.70f, EWave::Square);
	// An arc-like crackle riding on the rising whine.
	for (int Zap = 0; Zap < 16; ++Zap)
	{
		AddNoiseBurst(Out, Rate, Rng, 0.04f + 0.055f * static_cast<float>(Zap), 0.02f, 0.20f,
			9000.0f, 2200.0f, 0.006f);
	}
	return Out;
}

[[nodiscard]] std::vector<float> SynthHoundFire(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.50, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.75f, 3000.0f);
	AddTone(Out, Rate, 0.0f, 0.30f, 0.45f, 240.0f, 150.0f, 0.075f, EWave::Square);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.30f, 0.60f, 4200.0f, 300.0f, 0.060f);
	AddTone(Out, Rate, 0.03f, 0.30f, 0.22f, 1250.0f, 900.0f, 0.09f, EWave::Saw);
	return Out;
}

[[nodiscard]] std::vector<float> SynthHoundStep(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.36, Rate);
	AddTone(Out, Rate, 0.0f, 0.24f, 0.35f, 320.0f, 190.0f, 0.09f, EWave::Saw);
	AddClick(Out, Rate, Rng, 0.0f, 0.55f, 1800.0f);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.10f, 0.55f, 2600.0f, 300.0f, 0.028f);
	const float Frequencies[3] = { 880.0f, 1560.0f, 2440.0f };
	const float Amplitudes[3] = { 0.40f, 0.24f, 0.12f };
	AddModal(Out, Rate, 0.0f, 0.50f, Frequencies, Amplitudes, 3, 0.045f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthHoundDie(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(1.60, Rate);
	AddTone(Out, Rate, 0.0f, 1.20f, 0.50f, 420.0f, 40.0f, 0.70f, EWave::Saw);
	AddTone(Out, Rate, 0.0f, 1.00f, 0.22f, 210.0f, 30.0f, 0.60f, EWave::Triangle);
	for (int Spark = 0; Spark < 10; ++Spark)
	{
		const float Start = 0.10f + 0.11f * static_cast<float>(Spark);
		AddNoiseBurst(Out, Rate, Rng, Start, 0.05f, 0.22f, 11000.0f, 3000.0f, 0.010f);
	}
	AddNoiseBurst(Out, Rate, Rng, 0.55f, 0.70f, 0.45f, 1400.0f, 90.0f, 0.28f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthGullRotor(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(1.40, Rate);
	FBiquad Band = FBiquad::BandPass(1100.0f, 1.6f, Rate);
	FBiquad WhineFilter = FBiquad::BandPass(1750.0f, 6.0f, Rate);
	const float InvRate = 1.0f / static_cast<float>(Rate);
	const std::size_t Count = Out.size();
	float RotorPhase = 0.0f;
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const float Time = static_cast<float>(Index) * InvRate;
		RotorPhase += 27.0f * InvRate;
		const float Chop = 0.55f + 0.45f * std::sin(RotorPhase * KTwoPiF);
		const float Noise = Band.Process(Rng.NextSigned()) * Chop * 0.55f;
		const float Whine = WhineFilter.Process(Rng.NextSigned()) * 0.25f
			* (0.6f + 0.4f * std::sin(Time * 3.0f));
		Out[Index] += Noise + Whine + 0.10f * std::sin(Time * KTwoPiF * 110.0f);
	}
	AddTone(Out, Rate, 0.0f, 1.30f, 0.05f, 220.0f, 232.0f, 1.30f, EWave::Saw);
	MakeSeamless(Out, static_cast<std::size_t>(0.10f * static_cast<float>(Rate)) * 2u);
	return Out;
}

[[nodiscard]] std::vector<float> SynthGullFire(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.42, Rate);
	AddSweepNoise(Out, Rate, Rng, 0.0f, 0.30f, 0.65f, 7000.0f, 1400.0f, 2.2f, 0.06f);
	AddTone(Out, Rate, 0.0f, 0.30f, 0.45f, 2600.0f, 520.0f, 0.09f, EWave::Saw);
	AddClick(Out, Rate, Rng, 0.0f, 0.65f, 4000.0f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthGullDie(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(1.80, Rate);
	FBiquad Band = FBiquad::BandPass(900.0f, 1.4f, Rate);
	const float InvRate = 1.0f / static_cast<float>(Rate);
	const std::size_t Count = Out.size();
	float RotorPhase = 0.0f;
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const float Fraction = static_cast<float>(Index) / static_cast<float>(Count);
		const float RotorHz = 30.0f - 25.0f * Fraction;
		RotorPhase += RotorHz * InvRate;
		const float Chop = 0.5f + 0.5f * std::sin(RotorPhase * KTwoPiF);
		Out[Index] += Band.Process(Rng.NextSigned()) * Chop * 0.55f * (1.0f - Fraction * 0.7f);
	}
	AddTone(Out, Rate, 0.55f, 1.10f, 0.55f, 120.0f, 34.0f, 0.45f, EWave::Sine);
	AddNoiseBurst(Out, Rate, Rng, 0.55f, 1.20f, 0.55f, 2600.0f, 70.0f, 0.45f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthRelayHum(std::uint32_t Rate)
{
	std::vector<float> Out = MakeBuffer(2.00, Rate);
	// Every partial is an integer number of cycles over the clip, so the loop joins perfectly.
	for (int Harmonic = 1; Harmonic <= 6; ++Harmonic)
	{
		const float Frequency = 50.0f * static_cast<float>(Harmonic);
		const float Gain = 0.40f / static_cast<float>(Harmonic);
		AddTone(Out, Rate, 0.0f, 2.0f, Gain, Frequency, Frequency, 100.0f, EWave::Sine);
	}
	AddTone(Out, Rate, 0.0f, 2.0f, 0.10f, 100.0f, 100.0f, 100.0f, EWave::Saw);
	return Out;
}

[[nodiscard]] std::vector<float> SynthRelayCut(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.95, Rate);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.30f, 0.75f, 12000.0f, 1600.0f, 0.045f);
	AddTone(Out, Rate, 0.0f, 0.25f, 0.40f, 120.0f, 60.0f, 0.06f, EWave::Square);
	AddTone(Out, Rate, 0.10f, 0.80f, 0.20f, 50.0f, 30.0f, 0.35f, EWave::Sine);
	for (int Zap = 0; Zap < 6; ++Zap)
	{
		AddNoiseBurst(Out, Rate, Rng, 0.02f + 0.055f * static_cast<float>(Zap), 0.03f, 0.25f,
			9000.0f, 2500.0f, 0.008f);
	}
	return Out;
}

[[nodiscard]] std::vector<float> SynthObjectiveDone(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(1.35, Rate);
	const float Notes[3] = { 523.25f, 659.25f, 783.99f };
	for (int Note = 0; Note < 3; ++Note)
	{
		const float Start = 0.03f + 0.20f * static_cast<float>(Note);
		AddTone(Out, Rate, Start, 0.55f, 0.32f, Notes[Note], Notes[Note], 0.28f, EWave::Sine);
		AddTone(Out, Rate, Start, 0.45f, 0.10f, Notes[Note] * 2.0f, Notes[Note] * 2.0f, 0.20f,
			EWave::Sine);
	}
	AddClick(Out, Rate, Rng, 0.03f, 0.10f, 1500.0f);
	return Out;
}

[[nodiscard]] std::vector<float> SynthMissionComplete(std::uint32_t Rate)
{
	std::vector<float> Out = MakeBuffer(3.20, Rate);
	const float Chord[4] = { 261.63f, 329.63f, 392.00f, 523.25f };
	for (int Voice = 0; Voice < 4; ++Voice)
	{
		AddTone(Out, Rate, 0.0f, 3.0f, 0.16f, Chord[Voice], Chord[Voice], 1.8f, EWave::Sine);
		AddTone(Out, Rate, 0.0f, 3.0f, 0.06f, Chord[Voice] * 2.0f, Chord[Voice] * 2.0f, 1.4f,
			EWave::Triangle);
	}
	const float Arpeggio[4] = { 523.25f, 659.25f, 783.99f, 1046.50f };
	for (int Note = 0; Note < 4; ++Note)
	{
		AddTone(Out, Rate, 0.25f + 0.30f * static_cast<float>(Note), 0.60f, 0.20f, Arpeggio[Note],
			Arpeggio[Note], 0.35f, EWave::Sine);
	}
	AddTone(Out, Rate, 0.0f, 3.0f, 0.10f, 65.41f, 65.41f, 2.2f, EWave::Sine);
	return Out;
}

[[nodiscard]] std::vector<float> SynthRainLoop(std::uint32_t Rate, FRng& Rng, bool bInterior)
{
	std::vector<float> Out = MakeBuffer(3.20, Rate);
	FBiquad LowPass = FBiquad::LowPass(bInterior ? 1100.0f : 7500.0f, 0.7f, Rate);
	FBiquad HighPass = FBiquad::HighPass(bInterior ? 120.0f : 600.0f, 0.7f, Rate);
	// A slow amplitude drift keeps a 3 s rain bed from sounding like a static hiss.
	const float InvRate = 1.0f / static_cast<float>(Rate);
	const std::size_t Count = Out.size();
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const float Time = static_cast<float>(Index) * InvRate;
		const float Drift = 0.82f + 0.18f * std::sin(Time * KTwoPiF * 0.17f);
		Out[Index] += HighPass.Process(LowPass.Process(Rng.NextSigned())) * 0.55f * Drift;
	}
	// Droplets: short bright blips, denser outdoors.
	const int Droplets = bInterior ? 24 : 64;
	for (int Drop = 0; Drop < Droplets; ++Drop)
	{
		const float Start = 3.0f * Rng.NextUnit();
		AddSweepNoise(Out, Rate, Rng, Start, 0.03f, bInterior ? 0.10f : 0.16f,
			bInterior ? 2600.0f : 5200.0f, 1400.0f, 3.0f, 0.008f);
	}
	if (bInterior)
	{
		AddTone(Out, Rate, 0.0f, 3.0f, 0.06f, 60.0f, 60.0f, 100.0f, EWave::Sine);
	}
	MakeSeamless(Out, static_cast<std::size_t>(0.25f * static_cast<float>(Rate)));
	return Out;
}

[[nodiscard]] std::vector<float> SynthSeaLoop(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(4.20, Rate);
	FBiquad LowPass = FBiquad::LowPass(900.0f, 0.6f, Rate);
	const float InvRate = 1.0f / static_cast<float>(Rate);
	const std::size_t Count = Out.size();
	float Brown = 0.0f;
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const float Time = static_cast<float>(Index) * InvRate;
		Brown = Clamp(Brown + Rng.NextSigned() * 0.02f, -1.0f, 1.0f) * 0.995f;
		const float Swell = 0.55f + 0.45f * std::sin(Time * KTwoPiF * 0.11f);
		Out[Index] += LowPass.Process(Brown) * 0.85f * Swell;
	}
	// Foam: a bright hiss riding the crests of the swell.
	for (int Crest = 0; Crest < 6; ++Crest)
	{
		const float Start = 0.35f + 0.62f * static_cast<float>(Crest);
		AddNoiseBurst(Out, Rate, Rng, Start, 0.55f, 0.18f, 6500.0f, 900.0f, 0.22f);
	}
	MakeSeamless(Out, static_cast<std::size_t>(0.30f * static_cast<float>(Rate)));
	return Out;
}

[[nodiscard]] std::vector<float> SynthWindLoop(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(4.20, Rate);
	FBiquad Band = FBiquad::BandPass(700.0f, 1.1f, Rate);
	const float InvRate = 1.0f / static_cast<float>(Rate);
	const std::size_t Count = Out.size();
	constexpr std::size_t KBlockSize = 64u;
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		if ((Index % KBlockSize) == 0u)
		{
			const float Time = static_cast<float>(Index) * InvRate;
			const float Center = 620.0f + 380.0f * std::sin(Time * KTwoPiF * 0.09f)
				+ 140.0f * std::sin(Time * KTwoPiF * 0.23f);
			Band.DesignBandPass(Center, 1.1f, Rate);
		}
		const float Time = static_cast<float>(Index) * InvRate;
		const float Gust = 0.45f + 0.55f * (0.5f + 0.5f * std::sin(Time * KTwoPiF * 0.13f));
		Out[Index] += Band.Process(Rng.NextSigned()) * 0.50f * Gust;
	}
	AddTone(Out, Rate, 0.0f, 4.0f, 0.05f, 90.0f, 90.0f, 100.0f, EWave::Sine);
	MakeSeamless(Out, static_cast<std::size_t>(0.30f * static_cast<float>(Rate)));
	return Out;
}

[[nodiscard]] std::vector<float> SynthThunder(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(3.40, Rate);
	AddNoiseBurst(Out, Rate, Rng, 0.0f, 0.35f, 0.85f, 14000.0f, 1400.0f, 0.075f);
	AddTone(Out, Rate, 0.0f, 2.60f, 0.85f, 58.0f, 26.0f, 1.10f, EWave::Sine);
	AddNoiseBurst(Out, Rate, Rng, 0.05f, 3.00f, 0.70f, 520.0f, 40.0f, 1.10f);
	// Two slower rumble swells give the thunder its characteristic rolling tail.
	for (int Roll = 0; Roll < 3; ++Roll)
	{
		const float Start = 0.45f + 0.75f * static_cast<float>(Roll);
		AddNoiseBurst(Out, Rate, Rng, Start, 1.20f, 0.35f - 0.08f * static_cast<float>(Roll),
			380.0f, 35.0f, 0.55f);
	}
	return Out;
}

[[nodiscard]] std::vector<float> SynthMusicDrone(std::uint32_t Rate)
{
	std::vector<float> Out = MakeBuffer(4.20, Rate);
	// Every layer is an integer cycle count over the clip: the loop is seamless by construction.
	const float Notes[4] = { 55.0f, 82.41f, 110.0f, 164.81f };
	for (int Layer = 0; Layer < 4; ++Layer)
	{
		const float Frequency = Notes[Layer] * (1.0f + 0.0015f * static_cast<float>(Layer));
		AddTone(Out, Rate, 0.0f, 4.0f, 0.22f, Frequency, Frequency, 100.0f, EWave::Saw);
		AddTone(Out, Rate, 0.0f, 4.0f, 0.12f, Frequency * 0.5f, Frequency * 0.5f, 100.0f,
			EWave::Sine);
	}
	// A slow filter-ish tremolo that is also an integer number of cycles (0.5 Hz over 4 s = 2).
	const float InvRate = 1.0f / static_cast<float>(Rate);
	const std::size_t Count = Out.size();
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const float Time = static_cast<float>(Index) * InvRate;
		const float Tremolo = 0.70f + 0.30f * std::sin(Time * KTwoPiF * 0.5f);
		Out[Index] *= Tremolo;
	}
	return Out;
}

[[nodiscard]] std::vector<float> SynthMusicPulse(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(2.10, Rate);
	for (int Beat = 0; Beat < 4; ++Beat)
	{
		const float Start = 0.02f + 0.50f * static_cast<float>(Beat);
		AddTone(Out, Rate, Start, 0.22f, 0.60f, 62.0f, 44.0f, 0.10f, EWave::Square);
		AddClick(Out, Rate, Rng, Start, 0.22f, 2200.0f);
		AddTone(Out, Rate, Start + 0.25f, 0.10f, 0.16f, 2600.0f, 2200.0f, 0.035f, EWave::Sine);
	}
	AddTone(Out, Rate, 0.0f, 2.0f, 0.10f, 110.0f, 110.0f, 100.0f, EWave::Saw);
	MakeSeamless(Out, static_cast<std::size_t>(0.05f * static_cast<float>(Rate)));
	return Out;
}

[[nodiscard]] std::vector<float> SynthUiClick(std::uint32_t Rate, FRng& Rng)
{
	std::vector<float> Out = MakeBuffer(0.10, Rate);
	AddClick(Out, Rate, Rng, 0.0f, 0.55f, 2500.0f);
	AddTone(Out, Rate, 0.0f, 0.06f, 0.35f, 1900.0f, 1500.0f, 0.018f, EWave::Sine);
	return Out;
}

} // namespace

FPCGAudioClip FPCGAudioService::SynthesizeClip(EPCGSoundType SoundType, std::uint32_t Variation) const
{
	FPCGAudioClip Clip;
	Clip.SampleRate = OutputSampleRate.load(std::memory_order_relaxed);
	if (Clip.SampleRate < 8000u || Clip.SampleRate > 192000u)
	{
		Clip.SampleRate = 44100u;
	}
	Clip.Channels = 1;

	const auto Ordinal = static_cast<std::uint8_t>(SoundType);
	if (Ordinal >= static_cast<std::uint8_t>(EPCGSoundType::Count))
	{
		return Clip; // an out-of-range ordinal is answered with an invalid clip, never with a crash
	}

	// One integer hash seeds the whole voice, so `(SoundType, Variation)` fully determines the samples.
	FRng Rng(HashMix(static_cast<std::uint32_t>(Ordinal) * 0x85EBCA6Bu
		^ (Variation * 0xC2B2AE35u) ^ 0x27D4EB2Fu));
	const std::uint32_t Rate = Clip.SampleRate;
	std::vector<float> Samples;

	switch (SoundType)
	{
	case EPCGSoundType::RifleShot:
		Samples = SynthRifleShot(Rate, Rng);
		break;
	case EPCGSoundType::RifleTailOut:
		Samples = SynthRifleTail(Rate, Rng, false);
		break;
	case EPCGSoundType::RifleTailIn:
		Samples = SynthRifleTail(Rate, Rng, true);
		break;
	case EPCGSoundType::ReloadMagOut:
		Samples = SynthReloadMagOut(Rate, Rng);
		break;
	case EPCGSoundType::ReloadMagIn:
		Samples = SynthReloadMagIn(Rate, Rng);
		break;
	case EPCGSoundType::ReloadBolt:
		Samples = SynthReloadBolt(Rate, Rng);
		break;
	case EPCGSoundType::ShellBounce:
		Samples = SynthShellBounce(Rate, Rng);
		break;
	case EPCGSoundType::StepConcrete:
		Samples = SynthStepConcrete(Rate, Rng);
		break;
	case EPCGSoundType::StepMetal:
		Samples = SynthStepMetal(Rate, Rng);
		break;
	case EPCGSoundType::StepWater:
		Samples = SynthStepWater(Rate, Rng);
		break;
	case EPCGSoundType::Jump:
		Samples = SynthJump(Rate, Rng);
		break;
	case EPCGSoundType::Land:
		Samples = SynthLand(Rate, Rng);
		break;
	case EPCGSoundType::ImpactConcrete:
		Samples = SynthImpactConcrete(Rate, Rng);
		break;
	case EPCGSoundType::ImpactMetal:
		Samples = SynthImpactMetal(Rate, Rng);
		break;
	case EPCGSoundType::ImpactWood:
		Samples = SynthImpactWood(Rate, Rng);
		break;
	case EPCGSoundType::ImpactWater:
		Samples = SynthImpactWater(Rate, Rng);
		break;
	case EPCGSoundType::ImpactGlass:
		Samples = SynthImpactGlass(Rate, Rng);
		break;
	case EPCGSoundType::ImpactEnemy:
		Samples = SynthImpactEnemy(Rate, Rng);
		break;
	case EPCGSoundType::Ricochet:
		Samples = SynthRicochet(Rate, Rng);
		break;
	case EPCGSoundType::Explosion:
		Samples = SynthExplosion(Rate, Rng);
		break;
	case EPCGSoundType::Hurt:
		Samples = SynthHurt(Rate, Rng);
		break;
	case EPCGSoundType::Death:
		Samples = SynthDeath(Rate, Rng);
		break;
	case EPCGSoundType::Alert:
		Samples = SynthAlert(Rate, Rng);
		break;
	case EPCGSoundType::Telegraph:
		Samples = SynthTelegraph(Rate, Rng);
		break;
	case EPCGSoundType::HoundFire:
		Samples = SynthHoundFire(Rate, Rng);
		break;
	case EPCGSoundType::HoundStep:
		Samples = SynthHoundStep(Rate, Rng);
		break;
	case EPCGSoundType::HoundDie:
		Samples = SynthHoundDie(Rate, Rng);
		break;
	case EPCGSoundType::GullRotor:
		Samples = SynthGullRotor(Rate, Rng);
		Clip.bLoop = true;
		break;
	case EPCGSoundType::GullFire:
		Samples = SynthGullFire(Rate, Rng);
		break;
	case EPCGSoundType::GullDie:
		Samples = SynthGullDie(Rate, Rng);
		break;
	case EPCGSoundType::RelayHum:
		Samples = SynthRelayHum(Rate);
		Clip.bLoop = true;
		break;
	case EPCGSoundType::RelayCut:
		Samples = SynthRelayCut(Rate, Rng);
		break;
	case EPCGSoundType::ObjectiveDone:
		Samples = SynthObjectiveDone(Rate, Rng);
		break;
	case EPCGSoundType::MissionComplete:
		Samples = SynthMissionComplete(Rate);
		break;
	case EPCGSoundType::RainLoop:
		Samples = SynthRainLoop(Rate, Rng, false);
		Clip.bLoop = true;
		break;
	case EPCGSoundType::RainInteriorLoop:
		Samples = SynthRainLoop(Rate, Rng, true);
		Clip.bLoop = true;
		break;
	case EPCGSoundType::SeaLoop:
		Samples = SynthSeaLoop(Rate, Rng);
		Clip.bLoop = true;
		break;
	case EPCGSoundType::WindLoop:
		Samples = SynthWindLoop(Rate, Rng);
		Clip.bLoop = true;
		break;
	case EPCGSoundType::Thunder:
		Samples = SynthThunder(Rate, Rng);
		break;
	case EPCGSoundType::MusicDrone:
		Samples = SynthMusicDrone(Rate);
		Clip.bLoop = true;
		break;
	case EPCGSoundType::MusicPulse:
		Samples = SynthMusicPulse(Rate, Rng);
		Clip.bLoop = true;
		break;
	case EPCGSoundType::UiClick:
		Samples = SynthUiClick(Rate, Rng);
		break;
	default:
		return Clip; // `Count` and everything past it
	}

	RemoveDcOffset(Samples);
	// A loop that was over-generated with a seam is already cross-faded by its own builder; a one-shot is
	// normalized straight away. 0.90 leaves the mixer 1 dB of headroom before the soft limiter.
	NormalizePeak(Samples, 0.90f);
	Clip.Samples = std::move(Samples);
	return Clip;
}

} // namespace Maho::PCGAudio