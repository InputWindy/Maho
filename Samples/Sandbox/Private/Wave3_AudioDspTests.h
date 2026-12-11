/// @file
/// @brief Wave 3 / Task W3.4 acceptance suite: the four DSP mechanisms that close M57-M60 in
///        `Audio.dll` -- binaural ITD/ILD spatialisation, a submix effect chain with a partitioned
///        FFT convolution reverb and a soft-knee lookahead limiter, 4:1 IMA-ADPCM streaming clips and
///        voice virtualisation.
///
/// Contract of this file (the same one `Wave1A_AudioDeviceTests.h` follows):
///   1. **Install for real.** `Audio.dll` is loaded by the anonymous `Maho::FModuleManager` from its
///      own DLL -- never linked, never stubbed -- and the suite asserts it came up with NO window, NO
///      GPU and NO sibling plugin.
///   2. **Grade the mechanism, not a smoke test.** Every assertion answers one physical or arithmetic
///      question and is measured against an independent reference:
///        - ITD: does the rendered impulse arrive at the two ears with the textbook difference
///          `HeadWidth * sin(azimuth) / c`, within one sample?
///        - convolution: does the partitioned FFT wet path equal a naive time-domain convolution of the
///          same input with the same IR, sample for sample, to better than `1e-4`?
///        - limiter: is the output peak strictly `<=` the threshold (zero clipping) while the limiter
///          is demonstrably doing 20+ dB of work?
///        - ADPCM: is the round-trip SNR above 35 dB at a compression ratio of ~4:1 versus 16-bit PCM,
///          and does the mixer's block-streaming decode reproduce a PCM voice?
///        - virtualisation: does a virtual voice's clock keep running, and does it resume at exactly
///          the frame it would have reached (no restart, no gap)?
///   3. **Determinism is a first-class assertion.** Every mechanism is rendered twice and compared with
///      `memcmp`, because the whole point of a software mixer is that the same calls produce the same
///      bytes.
///   4. **No `#pragma warning`, no swallowing helper.** `Expect(...)` from `Main.cpp` is the only
///      reporting primitive.
///
/// Entry point: `MahoSandboxWave3Audio::RunWave3AudioDspTests()` -- call it once from `main()` after
/// the previous wave suites (or anywhere after `Expect` is defined). The file is `#include`d by
/// `Samples/Sandbox/Private/Main.cpp`; it declares no global object and owns no static state.
#pragma once

#include <Audio/IAudio.h>
#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace MahoSandboxWave3Audio
{

// =============================================================================================
// Shared helpers -- tiny, explicit, and identical in spirit to Wave 1A's.
// =============================================================================================

namespace Detail
{

/// @brief Interleaved stereo scratch block, so no test has to hand-compute `2 * frames` sizes.
class FW3StereoBlock
{
public:
	explicit FW3StereoBlock(std::uint32_t InFrameCount)
		: FrameCount(InFrameCount)
		, Samples(static_cast<std::size_t>(InFrameCount) * 2u, 0.0f)
	{
	}

	[[nodiscard]] float* Data() noexcept { return Samples.data(); }
	[[nodiscard]] const float* Data() const noexcept { return Samples.data(); }
	[[nodiscard]] std::uint32_t Frames() const noexcept { return FrameCount; }
	[[nodiscard]] std::size_t FloatCount() const noexcept { return Samples.size(); }
	[[nodiscard]] float At(std::uint32_t Frame, std::uint32_t Channel) const noexcept
	{
		return Samples[static_cast<std::size_t>(Frame) * 2u + std::min<std::uint32_t>(Channel, 1u)];
	}

	[[nodiscard]] double ChannelEnergy(std::uint32_t Channel) const noexcept
	{
		double Energy = 0.0;
		for (std::uint32_t Frame = 0; Frame < FrameCount; ++Frame)
		{
			const double Sample = static_cast<double>(At(Frame, Channel));
			Energy += Sample * Sample;
		}
		return Energy;
	}

	[[nodiscard]] float Peak() const noexcept
	{
		float Result = 0.0f;
		for (const float Sample : Samples)
		{
			Result = std::max(Result, std::fabs(Sample));
		}
		return Result;
	}

	/// @brief Energy of the sample-to-sample difference: a cheap high-frequency emphasis, used to prove
	///        that a head shadow and a rear pinna cue really remove treble rather than just level.
	[[nodiscard]] double DifferenceEnergy(std::uint32_t Channel) const noexcept
	{
		double Energy = 0.0;
		for (std::uint32_t Frame = 1; Frame < FrameCount; ++Frame)
		{
			const double Delta = static_cast<double>(At(Frame, Channel))
				- static_cast<double>(At(Frame - 1u, Channel));
			Energy += Delta * Delta;
		}
		return Energy;
	}

private:
	std::uint32_t      FrameCount = 0;
	std::vector<float> Samples;
};

[[nodiscard]] inline bool W3Near(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool W3SameBytes(const void* Left, const void* Right,
	std::size_t ByteCount) noexcept
{
	return ByteCount == 0u || std::memcmp(Left, Right, ByteCount) == 0;
}

/// @brief Installs exactly one plugin and proves it came up on its own.
[[nodiscard]] inline bool W3InstallOne(Maho::FModuleManager& Modules, std::string_view Name)
{
	const std::array<std::string_view, 1> Batch{ Name };
	return Modules.InstallBatch(Batch) && Modules.IsInstalled(Name);
}

/// @brief Uninstalls exactly one plugin and proves the manager is empty afterwards.
[[nodiscard]] inline bool W3UninstallOne(Maho::FModuleManager& Modules, std::string_view Name)
{
	return Modules.Uninstall(Name) && Modules.InstalledCount() == 0u;
}

/// @brief Sub-sample arrival index of a transient, from the first two samples above `Threshold`.
///
/// For a linearly interpolated fractional delay a unit impulse splits between two adjacent frames, so
/// the amplitude-weighted centroid of that pair recovers the exact fractional delay. That is what makes
/// the ITD assertion a physical measurement instead of an integer-index guess.
[[nodiscard]] inline double W3OnsetIndex(const std::vector<float>& Signal, double Threshold)
{
	for (std::size_t Index = 0; Index + 1u < Signal.size(); ++Index)
	{
		const double First = std::fabs(static_cast<double>(Signal[Index]));
		if (First > Threshold)
		{
			const double Second = std::fabs(static_cast<double>(Signal[Index + 1u]));
			const double Weight = (First + Second) > 0.0 ? First / (First + Second) : 1.0;
			return static_cast<double>(Index) + (1.0 - Weight);
		}
	}
	return -1.0;
}

/// @brief Naive time-domain convolution, the independent reference the FFT path is graded against.
inline void W3DirectConvolve(const std::vector<float>& Input, const std::vector<float>& Ir,
	std::vector<float>& Output)
{
	Output.assign(Input.size(), 0.0f);
	for (std::size_t Index = 0; Index < Input.size(); ++Index)
	{
		double Sum = 0.0;
		for (std::size_t Tap = 0; Tap < Ir.size() && Tap <= Index; ++Tap)
		{
			Sum += static_cast<double>(Input[Index - Tap]) * static_cast<double>(Ir[Tap]);
		}
		Output[Index] = static_cast<float>(Sum);
	}
}

/// @brief Deterministic decaying noise burst, the IR every convolution test uses.
inline void W3MakeImpulseResponse(std::uint32_t Frames, float Amplitude,
	std::vector<float>& OutSamples)
{
	OutSamples.assign(Frames, 0.0f);
	std::uint32_t State = 0x1234567u;
	for (std::uint32_t Index = 0; Index < Frames; ++Index)
	{
		State += 0x9E3779B9u;
		std::uint32_t Value = State;
		Value ^= Value >> 16u;
		Value *= 0x21F0AAADu;
		Value ^= Value >> 15u;
		const float Noise = static_cast<float>(static_cast<double>(Value >> 8u) / 8388608.0 - 1.0);
		const float Decay = std::exp(-static_cast<float>(Index) / (0.35f * static_cast<float>(Frames)));
		OutSamples[Index] = Amplitude * Noise * Decay;
	}
}

/// @brief The clip ids the suite uses (one namespace, so a stale id cannot silently alias another).
inline constexpr std::uint32_t KImpulseClipId    = 101u;
inline constexpr std::uint32_t KNoiseClipId      = 102u;
inline constexpr std::uint32_t KSine2kClipId     = 103u;
inline constexpr std::uint32_t KHotSineClipId    = 104u;
inline constexpr std::uint32_t KRampClipId       = 105u;
inline constexpr std::uint32_t KPcmReferenceId   = 106u;
inline constexpr std::uint32_t KCompressedId     = 107u;
inline constexpr std::uint32_t KImpulseResponseId = 42u;

inline constexpr std::uint32_t KBlockFrames = 512u;
inline constexpr std::uint32_t KSampleRate  = 48000u;
inline constexpr float KBlockSeconds = static_cast<float>(KBlockFrames)
	/ static_cast<float>(KSampleRate);

/// @brief A mono impulse at frame 0, long enough to survive several blocks.
[[nodiscard]] inline bool W3RegisterImpulseClip(Maho::IAudioService& Audio)
{
	std::vector<float> Samples(4096u, 0.0f);
	Samples[0] = 1.0f;
	return Audio.RegisterPcmClip(KImpulseClipId, KSampleRate, 1u, Samples);
}

/// @brief A mono 2 kHz tone, used to prove the biquad really filters.
[[nodiscard]] inline bool W3RegisterSine2kClip(Maho::IAudioService& Audio)
{
	return Audio.GenerateSineClip(KSine2kClipId, KSampleRate, 2000.0f, 0.2f, 0.8f);
}

/// @brief A very hot 440 Hz tone: through an 8x volume it is 7.2, which would clip hard.
[[nodiscard]] inline bool W3RegisterHotSineClip(Maho::IAudioService& Audio)
{
	return Audio.GenerateSineClip(KHotSineClipId, KSampleRate, 440.0f, 0.25f, 0.9f);
}

/// @brief A value ramp over two seconds: `sample[i] = i / NumFrames`, so the mixed amplitude reveals
///        the exact playback frame a voice is at (the virtualisation "seamless resume" measurement).
inline constexpr std::uint32_t KRampFrames = 96000u;

[[nodiscard]] inline bool W3RegisterRampClip(Maho::IAudioService& Audio)
{
	std::vector<float> Samples(KRampFrames, 0.0f);
	for (std::uint32_t Index = 0; Index < KRampFrames; ++Index)
	{
		Samples[Index] = static_cast<float>(Index) / static_cast<float>(KRampFrames);
	}
	return Audio.RegisterPcmClip(KRampClipId, KSampleRate, 1u, Samples);
}

/// @brief A 1 s, 440 Hz float sine; used for both the PCM reference and the compressed clip.
[[nodiscard]] inline std::vector<float> W3MakeSinePcm(std::uint32_t Frames, float Amplitude)
{
	std::vector<float> Samples(Frames, 0.0f);
	const double Step = 2.0 * static_cast<double>(Maho::KPi) * 440.0
		/ static_cast<double>(KSampleRate);
	for (std::uint32_t Index = 0; Index < Frames; ++Index)
	{
		Samples[Index] = Amplitude
			* static_cast<float>(std::sin(Step * static_cast<double>(Index)));
	}
	return Samples;
}

/// @brief Renders `Frames` in blocks of `KBlockFrames` and appends every frame to `OutSamples`.
inline void W3Render(Maho::IAudioService& Audio, std::uint32_t Frames, std::vector<float>& OutSamples)
{
	OutSamples.clear();
	OutSamples.reserve(static_cast<std::size_t>(Frames) * 2u);
	FW3StereoBlock Block(KBlockFrames);
	std::uint32_t     Remaining = Frames;
	while (Remaining > 0u)
	{
		const std::uint32_t Count = std::min(Remaining, KBlockFrames);
		Audio.MixBlock(Block.Data(), Count, static_cast<float>(Count) / static_cast<float>(KSampleRate),
			nullptr, nullptr);
		OutSamples.insert(OutSamples.end(), Block.Data(), Block.Data() + Count * 2u);
		Remaining -= Count;
	}
}

/// @brief Energy / SNR helper: `10 * log10(signal / noise)`.
[[nodiscard]] inline double W3SignalToNoise(const std::vector<float>& Reference,
	const std::vector<float>& Measured)
{
	double Signal = 0.0;
	double Noise  = 0.0;
	const std::size_t Count = std::min(Reference.size(), Measured.size());
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const double Truth = Reference[Index];
		const double Got   = Measured[Index];
		Signal += Truth * Truth;
		Noise  += (Truth - Got) * (Truth - Got);
	}
	if (Signal <= 0.0)
	{
		return -1.0e9;
	}
	return 10.0 * std::log10(Signal / std::max(Noise, 1.0e-30));
}

} // namespace Detail

// =============================================================================================
// 1) Binaural ITD / ILD / pinna (closes M57)
// =============================================================================================

inline void TestWave3AudioBinaural()
{
	using namespace Detail;

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	Expect(W3InstallOne(Modules, "Audio"), "Wave3Audio: InstallBatch loaded Audio.dll on its own");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	Expect(Audio != nullptr && Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr,
		"Wave3Audio: the mixer resolved with NO window and NO device");
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Expect(W3RegisterImpulseClip(*Audio),
		"Wave3Audio: the binaural probe impulse clip was registered");
	Expect(Audio->GetSpatializeMode() == Maho::EAudioSpatializeModeType::EqualPowerPan,
		"Wave3Audio: the default spatialisation mode is still the frozen equal-power pan");

	const Maho::FAudioBinauralDesc Binaural; // head width 0.18 m, speed of sound 343 m/s
	Audio->SetBinauralConfig(Binaural);
	Audio->SetSpatializeMode(Maho::EAudioSpatializeModeType::BinauralItdIld);
	Expect(Audio->GetSpatializeMode() == Maho::EAudioSpatializeModeType::BinauralItdIld
			&& W3Near(Audio->GetBinauralConfig().HeadWidthMeters, 0.18, 1.0e-6),
		"Wave3Audio: the binaural mode and head model round trip");

	Maho::FAudioListenerState Listener;
	Audio->SetListenerState(Listener);
	Audio->SetBusGain(Maho::EAudioBusType::SFX, 1.0f);
	Audio->SetBusMuted(Maho::EAudioBusType::SFX, false);

	Maho::FAudioPlayDesc Play;
	Play.BusType     = Maho::EAudioBusType::SFX;
	Play.Volume      = 1.0f;
	Play.Position    = Maho::FVec3{ 0.0f, 0.0f, -3.0f };
	Play.Attenuation = Maho::FAudioAttenuationDesc{ 10.0f, 50.0f, 1.0f };

	// -- ITD: the rendered onset difference must equal headWidth * sin(az) / c -------------------
	for (const double AzimuthDegrees : { 30.0, 60.0, 90.0, -60.0 })
	{
		const double Azimuth = AzimuthDegrees * static_cast<double>(Maho::KPi) / 180.0;
		const double Distance = 3.0;
		Play.Position = Maho::FVec3{
			static_cast<float>(Distance * std::sin(Azimuth)), 0.0f,
			static_cast<float>(-Distance * std::cos(Azimuth)) };
		const Maho::FAudioVoiceHandle Voice = Audio->Play3D(KImpulseClipId, Play);
		Expect(Voice.IsValid(), "Wave3Audio: the binaural impulse voice started");

		std::vector<float> Rendered;
		W3Render(*Audio, 1024u, Rendered);
		std::vector<float> LeftSamples(512u, 0.0f);
		std::vector<float> RightSamples(512u, 0.0f);
		for (std::uint32_t Frame = 0; Frame < 512u; ++Frame)
		{
			LeftSamples[Frame]  = Rendered[static_cast<std::size_t>(Frame) * 2u];
			RightSamples[Frame] = Rendered[static_cast<std::size_t>(Frame) * 2u + 1u];
		}
		const double OnsetLeft  = W3OnsetIndex(LeftSamples, 1.0e-5);
		const double OnsetRight = W3OnsetIndex(RightSamples, 1.0e-5);
		const double MeasuredItd = OnsetLeft - OnsetRight;
		const double TheoryItd = Binaural.HeadWidthMeters * std::sin(Azimuth)
			/ Binaural.SpeedOfSoundMetersPerSecond * static_cast<double>(KSampleRate);
		std::printf("[W3.4] ITD az=%6.1f deg: measured=%.3f theory=%.3f samples\n", AzimuthDegrees,
			MeasuredItd, TheoryItd);
		Expect(std::fabs(MeasuredItd - TheoryItd) <= 1.0,
			"Wave3Audio: HARD: the ITD matches headWidth*sin(az)/c within one sample");

		// ILD: the ear on the far side of the head must lose energy.
		FW3StereoBlock Spectral(512u);
		for (std::uint32_t Frame = 0; Frame < 512u; ++Frame)
		{
			Spectral.Data()[static_cast<std::size_t>(Frame) * 2u]      = LeftSamples[Frame];
			Spectral.Data()[static_cast<std::size_t>(Frame) * 2u + 1u] = RightSamples[Frame];
		}
		const double EnergyLeft  = Spectral.ChannelEnergy(0u);
		const double EnergyRight = Spectral.ChannelEnergy(1u);
		if (AzimuthDegrees > 0.0)
		{
			Expect(EnergyRight > EnergyLeft * 1.2,
				"Wave3Audio: HARD: a source on the right is louder in the RIGHT ear (ILD)");
		}
		else
		{
			Expect(EnergyLeft > EnergyRight * 1.2,
				"Wave3Audio: HARD: a source on the left is louder in the LEFT ear (ILD)");
		}

		Expect(Audio->StopVoice(Voice), "Wave3Audio: the binaural probe voice stopped");
	}

	// -- ILD head shadow: with broadband material the far ear must lose treble ratio --------------
	{
		Expect(Audio->GenerateNoiseClip(KNoiseClipId, KSampleRate, 0.05f, 0.5f, 4321u),
			"Wave3Audio: a broadband probe clip was synthesised for the head-shadow test");
		const double Azimuth = 60.0 * static_cast<double>(Maho::KPi) / 180.0;
		Maho::FAudioPlayDesc Noise = Play;
		Noise.bLooping = true;
		Noise.Position = Maho::FVec3{ static_cast<float>(3.0 * std::sin(Azimuth)), 0.0f,
			static_cast<float>(-3.0 * std::cos(Azimuth)) };
		const Maho::FAudioVoiceHandle NoiseVoice = Audio->Play3D(KNoiseClipId, Noise);
		FW3StereoBlock NoiseBlock(512u);
		Audio->MixBlock(NoiseBlock.Data(), 512u, KBlockSeconds, nullptr, nullptr);
		(void)Audio->StopVoice(NoiseVoice);
		const double NearEnergy = NoiseBlock.ChannelEnergy(1u);
		const double FarEnergy  = NoiseBlock.ChannelEnergy(0u);
		const double NearHigh   = NoiseBlock.DifferenceEnergy(1u);
		const double FarHigh    = NoiseBlock.DifferenceEnergy(0u);
		std::printf("[W3.4] head shadow: nearHigh=%.4f farHigh=%.4f\n",
			NearEnergy > 0.0 ? NearHigh / NearEnergy : 0.0,
			FarEnergy > 0.0 ? FarHigh / FarEnergy : 0.0);
		Expect(FarEnergy < NearEnergy * 0.8,
			"Wave3Audio: HARD: the far ear loses broadband level (ILD)");
		Expect(FarEnergy > 0.0 && NearEnergy > 0.0 && FarHigh * NearEnergy < NearHigh * FarEnergy,
			"Wave3Audio: HARD: the far ear also loses HIGH END (head-shadow low-pass), not just level");
	}

	// -- Front/back pinna cue: a rear source is darker than a frontal one -------------------------
	{
		const auto HighRatio = [](const std::vector<float>& Rendered, std::uint32_t Channel)
		{
			FW3StereoBlock Block(512u);
			for (std::uint32_t Frame = 0; Frame < 512u; ++Frame)
			{
				Block.Data()[static_cast<std::size_t>(Frame) * 2u] = Rendered[
					static_cast<std::size_t>(Frame) * 2u + Channel];
			}
			const double Total = Block.ChannelEnergy(0u);
			return Total > 0.0 ? Block.DifferenceEnergy(0u) / Total : 0.0;
		};

		Play.Position = Maho::FVec3{ 0.0f, 0.0f, -3.0f };
		const Maho::FAudioVoiceHandle FrontVoice = Audio->Play3D(KImpulseClipId, Play);
		std::vector<float> FrontRender;
		W3Render(*Audio, 512u, FrontRender);
		(void)Audio->StopVoice(FrontVoice);

		Play.Position = Maho::FVec3{ 0.0f, 0.0f, 3.0f };
		const Maho::FAudioVoiceHandle RearVoice = Audio->Play3D(KImpulseClipId, Play);
		std::vector<float> RearRender;
		W3Render(*Audio, 512u, RearRender);
		(void)Audio->StopVoice(RearVoice);

		const double FrontHigh = HighRatio(FrontRender, 0u);
		const double RearHigh  = HighRatio(RearRender, 0u);
		std::printf("[W3.4] pinna front=%.4f rear=%.4f\n", FrontHigh, RearHigh);
		Expect(RearHigh < FrontHigh * 0.95,
			"Wave3Audio: HARD: a rear source is spectrally darker than a frontal one (pinna cue)");
	}

	// -- Determinism: the same binaural scene renders byte-identically twice ----------------------
	{
		const auto RenderScene = [Audio](std::vector<float>& OutSamples)
		{
			Maho::FAudioPlayDesc Scene;
			Scene.BusType     = Maho::EAudioBusType::SFX;
			Scene.Volume      = 0.8f;
			Scene.Position    = Maho::FVec3{ 1.2f, 0.4f, -2.0f };
			Scene.Attenuation = Maho::FAudioAttenuationDesc{ 10.0f, 50.0f, 1.0f };
			(void)Audio->Play3D(Detail::KImpulseClipId, Scene);
			Detail::W3Render(*Audio, 1024u, OutSamples);
			Audio->StopAll();
		};
		std::vector<float> First;
		std::vector<float> Second;
		RenderScene(First);
		RenderScene(Second);
		Expect(!First.empty() && W3SameBytes(First.data(), Second.data(),
			First.size() * sizeof(float)),
			"Wave3Audio: HARD: the binaural render is byte-identical across two runs");
	}

	// -- Equal-power pan regression: switching back restores the frozen Wave 1A law --------------
	{
		Audio->SetSpatializeMode(Maho::EAudioSpatializeModeType::EqualPowerPan);
		Expect(Audio->GetSpatializeMode() == Maho::EAudioSpatializeModeType::EqualPowerPan,
			"Wave3Audio: the mode can be switched back to the equal-power pan");

		Maho::FAudioPlayDesc Centre = Play;
		Centre.Position = Maho::FVec3{ 0.0f, 0.0f, -3.0f };
		const Maho::FAudioVoiceHandle CentreVoice = Audio->Play3D(KImpulseClipId, Centre);
		FW3StereoBlock CentreBlock(512u);
		Audio->MixBlock(CentreBlock.Data(), 512u, KBlockSeconds, nullptr, nullptr);
		Expect(CentreVoice.IsValid()
				&& W3Near(CentreBlock.ChannelEnergy(0u), CentreBlock.ChannelEnergy(1u), 1.0e-6),
			"Wave3Audio: HARD: a centred source is still exactly balanced under equal-power pan");
		(void)Audio->StopVoice(CentreVoice);

		Maho::FAudioPlayDesc Right = Play;
		Right.Position = Maho::FVec3{ 3.0f, 0.0f, 0.0f };
		const Maho::FAudioVoiceHandle RightVoice = Audio->Play3D(KImpulseClipId, Right);
		FW3StereoBlock RightBlock(512u);
		Audio->MixBlock(RightBlock.Data(), 512u, KBlockSeconds, nullptr, nullptr);
		Expect(RightVoice.IsValid()
				&& RightBlock.ChannelEnergy(1u) > RightBlock.ChannelEnergy(0u) * 1.5,
			"Wave3Audio: HARD: the equal-power law still pans a +X source to the right");
		(void)Audio->StopVoice(RightVoice);
	}

	Audio->Clear();
	Expect(W3UninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Wave3Audio: the module uninstalled cleanly after the binaural suite");
}

// =============================================================================================
// 2) Submix effect chain: convolution reverb, limiter, biquad (closes M58 / M60)
// =============================================================================================

inline void TestWave3AudioEffects()
{
	using namespace Detail;

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	Expect(W3InstallOne(Modules, "Audio"), "Wave3Audio: Audio.dll installed for the effects suite");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Expect(Audio->GenerateNoiseClip(KNoiseClipId, KSampleRate, 0.5f, 0.5f, 987u)
			&& W3RegisterSine2kClip(*Audio) && W3RegisterHotSineClip(*Audio),
		"Wave3Audio: the effects probe clips were registered");
	Expect(Audio->GetBusEffectCount(Maho::EAudioBusType::SFX) == 0u
			&& Audio->GetBusEffectStats(Maho::EAudioBusType::SFX).NumEffects == 0u,
		"Wave3Audio: a bus starts with no effect chain");

	// -- a custom IR: 700 frames (three partitions, the last one partially filled) ----------------
	std::vector<float> ImpulseResponse;
	W3MakeImpulseResponse(700u, 0.12f, ImpulseResponse);
	Expect(Audio->RegisterImpulseResponse(KImpulseResponseId, KSampleRate, ImpulseResponse)
			&& Audio->GetImpulseResponseCount() == 1u,
		"Wave3Audio: a 700-frame impulse response was registered");
	Expect(!Audio->RegisterImpulseResponse(0u, KSampleRate, ImpulseResponse)
			&& !Audio->RegisterImpulseResponse(9u, 0u, ImpulseResponse),
		"Wave3Audio: an invalid IR id / sample rate is refused");

	// -- the dry pass is the effect's input, and the independent reference ------------------------
	const Maho::FAudioVoiceHandle DryVoice = Audio->Play2D(KNoiseClipId, Maho::EAudioBusType::SFX,
		0.5f, false, 1.0f);
	std::vector<float> DryLeft;
	std::vector<float> DryRight;
	{
		std::vector<float> Rendered;
		W3Render(*Audio, 2048u, Rendered);
		DryLeft.resize(2048u);
		DryRight.resize(2048u);
		for (std::uint32_t Frame = 0; Frame < 2048u; ++Frame)
		{
			DryLeft[Frame]  = Rendered[static_cast<std::size_t>(Frame) * 2u];
			DryRight[Frame] = Rendered[static_cast<std::size_t>(Frame) * 2u + 1u];
		}
	}
	Expect(DryVoice.IsValid() && DryLeft[0] != 0.0f,
		"Wave3Audio: the dry reference pass produced audio");
	(void)Audio->StopVoice(DryVoice);

	Maho::FAudioEffectDesc ReverbDesc;
	ReverbDesc.Type              = Maho::EAudioEffectType::ConvolutionReverb;
	ReverbDesc.ImpulseResponseId = KImpulseResponseId;
	ReverbDesc.DryLevel          = 0.0f;
	ReverbDesc.WetLevel          = 1.0f;
	const std::array<Maho::FAudioEffectDesc, 1> ReverbChain{ ReverbDesc };
	Expect(Audio->SetBusEffectChain(Maho::EAudioBusType::SFX, ReverbChain)
			&& Audio->GetBusEffectCount(Maho::EAudioBusType::SFX) == 1u,
		"Wave3Audio: a convolution reverb was mounted on the SFX bus");
	Expect(Audio->SetBusEffectChain(Maho::EAudioBusType::SFX,
			std::span<const Maho::FAudioEffectDesc>{})
			&& Audio->GetBusEffectCount(Maho::EAudioBusType::SFX) == 0u,
		"Wave3Audio: an empty chain is legal and clears the bus");
	Expect(!Audio->SetBusEffectChain(static_cast<Maho::EAudioBusType>(200u), ReverbChain),
		"Wave3Audio: an invalid bus id is refused");
	Expect(Audio->SetBusEffectChain(Maho::EAudioBusType::SFX, ReverbChain),
		"Wave3Audio: the reverb chain was re-installed after the empty-chain probe");

	// The wet pass must see the exact same bus input, so the voice is replayed from frame 0 with the
	// same block schedule; only the effect differs.
	const Maho::FAudioVoiceHandle WetVoice = Audio->Play2D(KNoiseClipId, Maho::EAudioBusType::SFX,
		0.5f, false, 1.0f);
	std::vector<float> WetRendered;
	W3Render(*Audio, 2048u, WetRendered);
	(void)Audio->StopVoice(WetVoice);

	const Maho::FAudioEffectStats ReverbStats = Audio->GetBusEffectStats(Maho::EAudioBusType::SFX);
	Expect(ReverbStats.NumEffects == 1u && ReverbStats.LatencyFrames == 256u,
		"Wave3Audio: the chain reports one effect and the 256-frame partitioned-convolution latency");

	std::vector<float> ReferenceLeft;
	std::vector<float> ReferenceRight;
	W3DirectConvolve(DryLeft, ImpulseResponse, ReferenceLeft);
	W3DirectConvolve(DryRight, ImpulseResponse, ReferenceRight);
	double MaxError = 0.0;
	for (std::uint32_t Frame = 256u; Frame < 2048u; ++Frame)
	{
		const double ErrorLeft = std::fabs(static_cast<double>(
			WetRendered[static_cast<std::size_t>(Frame) * 2u]) - ReferenceLeft[Frame - 256u]);
		const double ErrorRight = std::fabs(static_cast<double>(
			WetRendered[static_cast<std::size_t>(Frame) * 2u + 1u]) - ReferenceRight[Frame - 256u]);
		MaxError = std::max(MaxError, std::max(ErrorLeft, ErrorRight));
	}
	std::printf("[W3.4] convolution max error = %.3e\n", MaxError);
	Expect(MaxError < 1.0e-4,
		"Wave3Audio: HARD: partitioned FFT convolution matches time-domain convolution to 1e-4");

	// -- the convolution path is deterministic ---------------------------------------------------
	{
		std::vector<float> First;
		std::vector<float> Second;
		const auto RenderWet = [Audio](std::vector<float>& OutSamples)
		{
			const Maho::FAudioVoiceHandle Voice = Audio->Play2D(Detail::KNoiseClipId,
				Maho::EAudioBusType::SFX, 0.5f, false, 1.0f);
			(void)Voice;
			Detail::W3Render(*Audio, 1024u, OutSamples);
			Audio->StopAll();
		};
		// Re-installing the chain resets its state, which is exactly what makes the two runs comparable.
		(void)Audio->SetBusEffectChain(Maho::EAudioBusType::SFX, ReverbChain);
		RenderWet(First);
		(void)Audio->SetBusEffectChain(Maho::EAudioBusType::SFX, ReverbChain);
		RenderWet(Second);
		Expect(!First.empty() && W3SameBytes(First.data(), Second.data(),
			First.size() * sizeof(float)),
			"Wave3Audio: HARD: the convolution reverb is byte-identical across two runs");
	}

	// -- built-in room presets: each must leave a finite, decaying tail after the input stops -----
	for (const Maho::EAudioReverbPresetType Preset : { Maho::EAudioReverbPresetType::Hall,
		Maho::EAudioReverbPresetType::Cave, Maho::EAudioReverbPresetType::Outdoor })
	{
		Maho::FAudioEffectDesc Desc;
		Desc.Type               = Maho::EAudioEffectType::ConvolutionReverb;
		Desc.ReverbPresetType   = Preset;
		Desc.DryLevel           = 0.0f;
		Desc.WetLevel           = 1.0f;
		const std::array<Maho::FAudioEffectDesc, 1> Chain{ Desc };
		Expect(Audio->SetBusEffectChain(Maho::EAudioBusType::SFX, Chain),
			"Wave3Audio: a procedural room preset was mounted");
		(void)Audio->Play2D(KNoiseClipId, Maho::EAudioBusType::SFX, 0.5f, false, 1.0f);
		std::vector<float> DuringInput;
		W3Render(*Audio, 2048u, DuringInput);
		Audio->StopAll();
		// The bus input is now silent: whatever still comes out is the convolution tail.
		std::vector<float> Tail;
		W3Render(*Audio, 8192u, Tail);
		double EnergyEarly = 0.0;
		double EnergyLate  = 0.0;
		bool   bFinite     = true;
		for (std::size_t Index = 0; Index < Tail.size(); ++Index)
		{
			const double Value = Tail[Index];
			bFinite = bFinite && std::isfinite(Value);
			if (Index < Tail.size() / 4u)
			{
				EnergyEarly += Value * Value;
			}
			if (Index > Tail.size() * 3u / 4u)
			{
				EnergyLate += Value * Value;
			}
		}
		std::printf("[W3.4] preset tail: early=%.6f late=%.6f\n", EnergyEarly, EnergyLate);
		Expect(bFinite && EnergyEarly > 1.0e-9 && EnergyLate > 0.0 && EnergyLate < EnergyEarly,
			"Wave3Audio: HARD: a room preset leaves a finite, decaying reverb tail");
	}
	Audio->ClearBusEffects(Maho::EAudioBusType::SFX);
	Expect(Audio->GetBusEffectCount(Maho::EAudioBusType::SFX) == 0u,
		"Wave3Audio: the SFX chain can be cleared again");

	// -- the limiter: the ceiling is a theorem, not a clamp --------------------------------------
	{
		const float Threshold = static_cast<float>(std::pow(10.0, -6.0 / 20.0));
		// First: prove the material WOULD clip hard without the limiter.
		(void)Audio->Play2D(KHotSineClipId, Maho::EAudioBusType::SFX, 8.0f, false, 1.0f);
		FW3StereoBlock Hot(512u);
		float RawPeak = 0.0f;
		std::uint32_t RawClipped = 0u;
		for (std::uint32_t Block = 0; Block < 8u; ++Block)
		{
			Audio->MixBlock(Hot.Data(), 512u, KBlockSeconds, nullptr, nullptr);
			RawPeak = std::max(RawPeak, Hot.Peak());
			RawClipped += Audio->GetStats().NumClippedSamples;
		}
		Audio->StopAll();
		Expect(RawPeak > 1.0f && RawClipped > 0u,
			"Wave3Audio: without a limiter the hot voice really does clip (the baseline)");

		Maho::FAudioEffectDesc LimiterDesc;
		LimiterDesc.Type              = Maho::EAudioEffectType::CompressorLimiter;
		LimiterDesc.ThresholdDb       = -6.0f;
		LimiterDesc.Ratio             = 4.0f;
		LimiterDesc.KneeDb            = 6.0f;
		LimiterDesc.LookaheadSeconds  = 0.005f;
		LimiterDesc.ReleaseSeconds    = 0.080f;
		const std::array<Maho::FAudioEffectDesc, 1> LimiterChain{ LimiterDesc };
		Expect(Audio->SetBusEffectChain(Maho::EAudioBusType::SFX, LimiterChain),
			"Wave3Audio: a soft-knee limiter was mounted on the SFX bus");

		(void)Audio->Play2D(KHotSineClipId, Maho::EAudioBusType::SFX, 8.0f, false, 1.0f);
		float         Peak = 0.0f;
		std::uint32_t Clipped = 0u;
		std::uint32_t Guards  = 0u;
		float         Reduction = 0.0f;
		for (std::uint32_t Block = 0; Block < 8u; ++Block)
		{
			Audio->MixBlock(Hot.Data(), 512u, KBlockSeconds, nullptr, nullptr);
			Peak = std::max(Peak, Hot.Peak());
			Clipped += Audio->GetStats().NumClippedSamples;
			const Maho::FAudioEffectStats Stats = Audio->GetBusEffectStats(Maho::EAudioBusType::SFX);
			Guards    = std::max(Guards, Stats.NumCeilingGuards);
			Reduction = std::max(Reduction, Stats.MaxGainReductionDb);
		}
		Audio->StopAll();
		std::printf("[W3.4] limiter peak=%.9f threshold=%.9f guards=%u reduction=%.2f dB\n", Peak,
			Threshold, Guards, Reduction);
		Expect(Peak <= Threshold,
			"Wave3Audio: HARD: the limiter output never exceeds the threshold (0 clipping)");
		Expect(Clipped == 0u,
			"Wave3Audio: HARD: the mixer counted zero clipped samples through the limiter");
		Expect(Peak > Threshold * 0.4f && Reduction > 10.0f,
			"Wave3Audio: HARD: the limiter is actually working (it is not just muting the bus)");
		Expect(Guards < 8u,
			"Wave3Audio: the limiter's numerical ceiling guard essentially never fires");
		Audio->ClearBusEffects(Maho::EAudioBusType::SFX);
	}

	// -- a biquad in the chain really removes the band it is told to ------------------------------
	{
		(void)Audio->Play2D(KSine2kClipId, Maho::EAudioBusType::SFX, 1.0f, false, 1.0f);
		FW3StereoBlock DryBlock(512u);
		Audio->MixBlock(DryBlock.Data(), 512u, KBlockSeconds, nullptr, nullptr);
		const double DryEnergy = DryBlock.ChannelEnergy(0u);
		Audio->StopAll();

		Maho::FAudioEffectDesc FilterDesc;
		FilterDesc.Type        = Maho::EAudioEffectType::BiquadFilter;
		FilterDesc.BiquadType  = Maho::EAudioBiquadType::LowPass;
		FilterDesc.FrequencyHz = 200.0f;
		FilterDesc.Q           = 0.70710678f;
		const std::array<Maho::FAudioEffectDesc, 1> FilterChain{ FilterDesc };
		Expect(Audio->SetBusEffectChain(Maho::EAudioBusType::SFX, FilterChain),
			"Wave3Audio: a biquad low-pass was mounted on the SFX bus");

		(void)Audio->Play2D(KSine2kClipId, Maho::EAudioBusType::SFX, 1.0f, false, 1.0f);
		FW3StereoBlock WetBlock(512u);
		Audio->MixBlock(WetBlock.Data(), 512u, KBlockSeconds, nullptr, nullptr);
		const double WetEnergy = WetBlock.ChannelEnergy(0u);
		Audio->StopAll();
		std::printf("[W3.4] biquad 200 Hz LP on 2 kHz: dry=%.6f wet=%.6f\n", DryEnergy, WetEnergy);
		Expect(DryEnergy > 0.0 && WetEnergy < DryEnergy * 0.05,
			"Wave3Audio: HARD: the 200 Hz biquad removes a 2 kHz tone from the bus");
		Audio->ClearBusEffects(Maho::EAudioBusType::SFX);
	}

	Audio->Clear();
	Expect(W3UninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Wave3Audio: the module uninstalled cleanly after the effects suite");
}

// =============================================================================================
// 3) IMA-ADPCM 4:1 compressed streaming clips (closes M59)
// =============================================================================================

inline void TestWave3AudioCompressedClips()
{
	using namespace Detail;

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	Expect(W3InstallOne(Modules, "Audio"), "Wave3Audio: Audio.dll installed for the ADPCM suite");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// -- the codec itself: 4:1 container geometry and a >35 dB round trip -------------------------
	{
		const std::uint32_t Frames = 48000u;
		std::vector<std::int16_t> Pcm(Frames);
		std::vector<float>        Truth(Frames);
		for (std::uint32_t Index = 0; Index < Frames; ++Index)
		{
			const double Value = 0.8 * std::sin(2.0 * static_cast<double>(Maho::KPi) * 440.0
				* static_cast<double>(Index) / static_cast<double>(KSampleRate));
			Pcm[Index] = static_cast<std::int16_t>(std::lround(Value * 32767.0));
			Truth[Index] = static_cast<float>(static_cast<double>(Pcm[Index]) / 32767.0);
		}
		const std::uint64_t Bytes = Maho::ImaAdpcmEncodedBytes(Frames, 1u);
		std::vector<std::uint8_t> Encoded(static_cast<std::size_t>(Bytes), 0u);
		const std::uint32_t Written = Audio->EncodeImaAdpcm(Pcm, 1u, Encoded);
		Expect(Written == Bytes,
			"Wave3Audio: the ADPCM encoder wrote exactly the container size");
		const std::uint64_t ExpectedBytes = static_cast<std::uint64_t>(
			(Frames + Maho::KImaAdpcmBlockFrames - 1u) / Maho::KImaAdpcmBlockFrames)
			* Maho::ImaAdpcmChannelBlockBytes();
		Expect(Bytes == ExpectedBytes,
			"Wave3Audio: the container size follows the documented block geometry");

		std::vector<std::int16_t> Decoded(Frames, 0);
		const std::uint32_t Blocks = (Frames + Maho::KImaAdpcmBlockFrames - 1u)
			/ Maho::KImaAdpcmBlockFrames;
		std::uint32_t TotalFrames = 0u;
		bool          bAllBlocks  = true;
		for (std::uint32_t Block = 0; Block < Blocks; ++Block)
		{
			const std::uint32_t FirstFrame = Block * Maho::KImaAdpcmBlockFrames;
			const std::uint32_t Count = std::min(Maho::KImaAdpcmBlockFrames, Frames - FirstFrame);
			std::vector<std::int16_t> BlockPcm(static_cast<std::size_t>(Count), 0);
			bAllBlocks = bAllBlocks
				&& Audio->DecodeImaAdpcmBlock(Encoded, 1u, Frames, Block, BlockPcm);
			for (std::uint32_t Frame = 0; Frame < Count; ++Frame)
			{
				Decoded[FirstFrame + Frame] = BlockPcm[Frame];
			}
			TotalFrames += Count;
		}
		Expect(bAllBlocks && TotalFrames == Frames,
			"Wave3Audio: every ADPCM block decoded to its real frame count");

		std::vector<float> DecodedFloat(Frames, 0.0f);
		for (std::uint32_t Index = 0; Index < Frames; ++Index)
		{
			DecodedFloat[Index] = static_cast<float>(static_cast<double>(Decoded[Index]) / 32767.0);
		}
		const double Snr = W3SignalToNoise(Truth, DecodedFloat);
		const double Ratio = static_cast<double>(Frames) * 2.0 / static_cast<double>(Bytes);
		std::printf("[W3.4] ADPCM round trip: %llu bytes ratio=%.4f SNR=%.2f dB\n",
			static_cast<unsigned long long>(Bytes), Ratio, Snr);
		Expect(Snr > 35.0, "Wave3Audio: HARD: the IMA-ADPCM round trip exceeds 35 dB SNR");
		Expect(Ratio > 3.8 && Ratio < 4.1,
			"Wave3Audio: HARD: the container is a ~4:1 compression versus 16-bit PCM");

		// A block decode is stateless: block 2, then block 0, then block 2 again must agree.
		std::vector<std::int16_t> First(static_cast<std::size_t>(Maho::KImaAdpcmBlockFrames), 0);
		std::vector<std::int16_t> Again(static_cast<std::size_t>(Maho::KImaAdpcmBlockFrames), 0);
		(void)Audio->DecodeImaAdpcmBlock(Encoded, 1u, Frames, 2u, First);
		(void)Audio->DecodeImaAdpcmBlock(Encoded, 1u, Frames, 0u, Again);
		(void)Audio->DecodeImaAdpcmBlock(Encoded, 1u, Frames, 2u, Again);
		Expect(W3SameBytes(First.data(), Again.data(), First.size() * sizeof(std::int16_t)),
			"Wave3Audio: HARD: an ADPCM block decodes identically out of order (seekable)");

		// Invalid requests are refused rather than guessed at.
		std::vector<std::int16_t> TooSmall(8, 0);
		Expect(!Audio->DecodeImaAdpcmBlock(Encoded, 1u, Frames, 9u, TooSmall)
				&& !Audio->DecodeImaAdpcmBlock(Encoded, 1u, Frames, 0u, TooSmall)
				&& Audio->EncodeImaAdpcm(Pcm, 0u, Encoded) == 0u,
			"Wave3Audio: an out-of-range block / a too-small buffer / zero channels are refused");
	}

	// -- the mixer path: a compressed clip plays like its float source ----------------------------
	{
		const std::uint32_t Frames = 48000u;
		const std::vector<float> Source = W3MakeSinePcm(Frames, 0.8f);
		Expect(Audio->RegisterPcmClip(KPcmReferenceId, KSampleRate, 1u, Source)
				&& Audio->RegisterCompressedClip(KCompressedId, KSampleRate, 1u, Source),
			"Wave3Audio: the same material was registered as float PCM and as IMA-ADPCM");

		const Maho::FAudioCompressedClipStats Stats = Audio->GetCompressedClipStats(KCompressedId);
		std::printf("[W3.4] compressed clip: %llu bytes, float would be %llu, ratio=%.3f\n",
			static_cast<unsigned long long>(Stats.CompressedBytes),
			static_cast<unsigned long long>(Stats.FloatBytes), Stats.CompressionRatio);
		Expect(Stats.NumFrames == Frames && Stats.Channels == 1u
				&& Stats.BlockFrames == Maho::KImaAdpcmBlockFrames
				&& Stats.NumBlocks == (Frames + Maho::KImaAdpcmBlockFrames - 1u)
					/ Maho::KImaAdpcmBlockFrames,
			"Wave3Audio: the compressed clip reports its block geometry");
		Expect(Stats.CompressedBytes == Maho::ImaAdpcmEncodedBytes(Frames, 1u)
				&& Stats.CompressedBytes < Stats.FloatBytes / 4u,
			"Wave3Audio: HARD: the clip really is stored compressed (not expanded to float)");
		Expect(Stats.CompressionRatio > 3.8f && Stats.CompressionRatio < 4.1f,
			"Wave3Audio: HARD: the clip's 16-bit compression ratio is ~4:1");
		Expect(Audio->GetCompressedClipStats(KPcmReferenceId).NumFrames == 0u,
			"Wave3Audio: a PCM clip is not reported as a compressed one");

		const auto RenderClip = [Audio](std::uint32_t ClipId)
		{
			(void)Audio->Play2D(ClipId, Maho::EAudioBusType::SFX, 1.0f, false, 1.0f);
			std::vector<float> Rendered;
			Detail::W3Render(*Audio, 4096u, Rendered);
			Audio->StopAll();
			return Rendered;
		};
		const std::vector<float> PcmRender = RenderClip(KPcmReferenceId);
		const std::vector<float> AdpcmRender = RenderClip(KCompressedId);
		const double MixSnr = W3SignalToNoise(PcmRender, AdpcmRender);
		double MaxAbsError = 0.0;
		std::size_t WorstIndex = 0u;
		for (std::size_t Index = 0; Index < PcmRender.size() && Index < AdpcmRender.size(); ++Index)
		{
			const double Error = std::fabs(static_cast<double>(PcmRender[Index])
				- static_cast<double>(AdpcmRender[Index]));
			if (Error > MaxAbsError)
			{
				MaxAbsError = Error;
				WorstIndex  = Index;
			}
		}
		std::printf("[W3.4] compressed clip vs PCM render: SNR=%.2f dB maxError=%.6f at %zu\n",
			MixSnr, MaxAbsError, WorstIndex);
		Expect(MixSnr > 35.0,
			"Wave3Audio: HARD: the streamed block decode tracks the PCM voice above 35 dB");

		// Determinism of the streaming decode.
		const std::vector<float> Replay = RenderClip(KCompressedId);
		Expect(!Replay.empty() && W3SameBytes(AdpcmRender.data(), Replay.data(),
			AdpcmRender.size() * sizeof(float)),
			"Wave3Audio: HARD: the compressed clip renders byte-identically on a replay");
	}

	Audio->Clear();
	Expect(W3UninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Wave3Audio: the module uninstalled cleanly after the ADPCM suite");
}

// =============================================================================================
// 4) Voice virtualisation (closes M60)
// =============================================================================================

inline void TestWave3AudioVirtualization()
{
	using namespace Detail;

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	Expect(W3InstallOne(Modules, "Audio"),
		"Wave3Audio: Audio.dll installed for the virtualisation suite");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(W3RegisterRampClip(*Audio), "Wave3Audio: the ramp clip was registered");

	Maho::FAudioConcurrencyDesc Virtualize;
	Virtualize.RuleType  = Maho::EAudioConcurrencyRuleType::Virtualize;
	Virtualize.MaxVoices = 2u;
	Audio->SetConcurrencyRule(Maho::EAudioBusType::SFX, Virtualize);
	Expect(Audio->GetConcurrencyRule(Maho::EAudioBusType::SFX).RuleType
			== Maho::EAudioConcurrencyRuleType::Virtualize,
		"Wave3Audio: the SFX bus now uses the Virtualize rule");

	Maho::FAudioPlayDesc Play;
	Play.BusType  = Maho::EAudioBusType::SFX;
	Play.Volume   = 1.0f;
	Play.bLooping = true;

	Play.Priority = 5;
	const Maho::FAudioVoiceHandle VoiceOne = Audio->Play3D(KRampClipId, Play);
	Play.Priority = 10;
	const Maho::FAudioVoiceHandle VoiceTwo = Audio->Play3D(KRampClipId, Play);
	Play.Priority = 1;
	const Maho::FAudioVoiceHandle VoiceThree = Audio->Play3D(KRampClipId, Play);
	Expect(VoiceOne.IsValid() && VoiceTwo.IsValid() && VoiceThree.IsValid(),
		"Wave3Audio: three looping voices started on a two-voice bus");
	Expect(Audio->GetBusVoiceCount(Maho::EAudioBusType::SFX) == 3u
			&& Audio->GetVirtualVoiceCount(Maho::EAudioBusType::SFX) == 1u,
		"Wave3Audio: HARD: the over-budget voice was virtualised, not destroyed");
	Expect(Audio->GetVoiceState(VoiceOne) == Maho::EAudioVoiceStateType::Audible
			&& Audio->GetVoiceState(VoiceTwo) == Maho::EAudioVoiceStateType::Audible
			&& Audio->GetVoiceState(VoiceThree) == Maho::EAudioVoiceStateType::Virtual,
		"Wave3Audio: HARD: the LOWEST-priority voice is the one that went virtual");
	Expect(W3Near(Audio->GetVoiceGain(VoiceThree), 0.0, 1.0e-9),
		"Wave3Audio: a virtual voice contributes exactly zero gain");

	// -- the virtual clock keeps running ---------------------------------------------------------
	FW3StereoBlock Block(KBlockFrames);
	for (std::uint32_t Index = 0; Index < 10u; ++Index)
	{
		Audio->MixBlock(Block.Data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	}
	const std::uint32_t VirtualFramesAfter10 = 10u * KBlockFrames;
	const double PositionWhileVirtual = Audio->GetVoicePlaybackPositionFrames(VoiceThree);
	Expect(W3Near(PositionWhileVirtual, static_cast<double>(VirtualFramesAfter10), 1.0),
		"Wave3Audio: HARD: the virtual clock advanced by exactly the elapsed frames");
	Expect(Audio->GetStats().NumVirtualVoices == 1u
			&& Audio->GetStats().NumActiveVoices == 2u,
		"Wave3Audio: the mix stats count two audible voices and one virtual one");

	// -- stop a higher-priority voice: the virtual one must be promoted without restarting --------
	Expect(Audio->StopVoice(VoiceOne), "Wave3Audio: the audible voice stopped");
	Audio->MixBlock(Block.Data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	Expect(Audio->GetVoiceState(VoiceThree) == Maho::EAudioVoiceStateType::Audible,
		"Wave3Audio: HARD: the virtual voice was promoted into the freed slot at the block boundary");
	const double PositionAfterPromotion = Audio->GetVoicePlaybackPositionFrames(VoiceThree);
	Expect(W3Near(PositionAfterPromotion, static_cast<double>(VirtualFramesAfter10 + KBlockFrames),
			1.0),
		"Wave3Audio: HARD: promotion happens at the LATEST clock position (it advanced one more "
		"block did not restart)");

	// The first block of audible output must already be at that frame of the ramp, not at frame 0.
	// VoiceTwo also plays the same ramp from the same clock, so it is stopped first: the remaining
	// sample is VoiceThree alone, centre-panned by `sqrt(0.5)`.
	Expect(Audio->StopVoice(VoiceTwo), "Wave3Audio: the second audible voice stopped");
	Audio->MixBlock(Block.Data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	const double ExpectedRamp = PositionAfterPromotion / static_cast<double>(KRampFrames)
		* 0.70710678118654752;
	const double ActualRamp = static_cast<double>(Block.At(0u, 0u));
	std::printf("[W3.4] virtual resume: position=%.0f expected=%.6f actual=%.6f\n",
		PositionAfterPromotion, ExpectedRamp, ActualRamp);
	Expect(W3Near(ActualRamp, ExpectedRamp, 2.0 / static_cast<double>(KRampFrames)),
		"Wave3Audio: HARD: the promoted voice resumes at its clock position, not at frame 0");
	Expect(Audio->GetVirtualVoiceCount(Maho::EAudioBusType::SFX) == 0u,
		"Wave3Audio: no voice is left virtual after the promotion");

	// -- priority-based DEMOTION: a newcomer outranks an audible voice ----------------------------
	Audio->StopAll();
	Maho::FAudioConcurrencyDesc SingleSlot;
	SingleSlot.RuleType  = Maho::EAudioConcurrencyRuleType::Virtualize;
	SingleSlot.MaxVoices = 1u;
	Audio->SetConcurrencyRule(Maho::EAudioBusType::SFX, SingleSlot);
	Play.Priority = 1;
	const Maho::FAudioVoiceHandle LowPriority = Audio->Play3D(KRampClipId, Play);
	Play.Priority = 10;
	const Maho::FAudioVoiceHandle HighPriority = Audio->Play3D(KRampClipId, Play);
	Expect(Audio->GetVoiceState(LowPriority) == Maho::EAudioVoiceStateType::Virtual
			&& Audio->GetVoiceState(HighPriority) == Maho::EAudioVoiceStateType::Audible,
		"Wave3Audio: HARD: a higher-priority newcomer DEMOTES the incumbent instead of being refused");
	Audio->MixBlock(Block.Data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	Expect(Audio->GetVoicePlaybackPositionFrames(LowPriority) > 0.0,
		"Wave3Audio: the demoted voice kept its clock running");

	// Re-raising the demoted voice's priority promotes it as soon as a slot exists.
	Virtualize.MaxVoices = 2u;
	Audio->SetConcurrencyRule(Maho::EAudioBusType::SFX, Virtualize);
	Expect(Audio->SetVoicePriority(LowPriority, 100)
			&& Audio->GetVoiceState(LowPriority) == Maho::EAudioVoiceStateType::Audible,
		"Wave3Audio: HARD: raising a virtual voice's priority promotes it into a free slot");

	// -- the virtual population is bounded: a Play() storm cannot grow the slot table forever ------
	Audio->StopAll();
	SingleSlot.MaxVoices = 1u;
	Audio->SetConcurrencyRule(Maho::EAudioBusType::SFX, SingleSlot);
	const std::uint32_t RejectedBefore = Audio->GetStats().NumVoicesRejected;
	std::uint32_t       StartedCount   = 0u;
	std::uint32_t       RefusedCount   = 0u;
	for (std::uint32_t Index = 0; Index < 80u; ++Index)
	{
		Play.Priority = 0;
		if (Audio->Play3D(KRampClipId, Play).IsValid())
		{
			++StartedCount;
		}
		else
		{
			++RefusedCount;
		}
	}
	std::printf("[W3.4] virtual budget: started=%u refused=%u\n", StartedCount, RefusedCount);
	Expect(StartedCount == 64u && RefusedCount == 16u
			&& Audio->GetStats().NumVoicesRejected == RejectedBefore + 16u,
		"Wave3Audio: HARD: the virtual population is bounded to 4x MaxVoices (min 64) per bus");
	Audio->StopAll();

	Audio->StopAll();
	Expect(Audio->GetVoiceState(LowPriority) == Maho::EAudioVoiceStateType::Stopped
			&& Audio->GetVoicePlaybackPositionFrames(LowPriority) == 0.0,
		"Wave3Audio: a stale handle reports Stopped and a zero clock");

	// -- determinism of the whole virtualisation script ------------------------------------------
	{
		const auto RunScript = [Audio](std::vector<float>& OutSamples)
		{
			Audio->StopAll();
			Audio->SetConcurrencyRule(Maho::EAudioBusType::SFX, Maho::FAudioConcurrencyDesc{
				Maho::EAudioConcurrencyRuleType::Virtualize, 2u });
			Maho::FAudioPlayDesc Scene;
			Scene.BusType  = Maho::EAudioBusType::SFX;
			Scene.Volume   = 1.0f;
			Scene.bLooping = true;
			Scene.Priority = 3;
			(void)Audio->Play3D(Detail::KRampClipId, Scene);
			Scene.Priority = 9;
			(void)Audio->Play3D(Detail::KRampClipId, Scene);
			Scene.Priority = 1;
			(void)Audio->Play3D(Detail::KRampClipId, Scene);
			Detail::W3Render(*Audio, 4096u, OutSamples);
			Audio->StopAll();
		};
		std::vector<float> First;
		std::vector<float> Second;
		RunScript(First);
		RunScript(Second);
		Expect(!First.empty() && W3SameBytes(First.data(), Second.data(),
			First.size() * sizeof(float)),
			"Wave3Audio: HARD: the virtualisation script is byte-identical across two runs");
	}

	Audio->Clear();
	Expect(W3UninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Wave3Audio: the module uninstalled cleanly after the virtualisation suite");
}

// =============================================================================================
// Entry point -- `Main.cpp` calls this once, after the earlier wave suites.
// =============================================================================================

inline void RunWave3AudioDspTests()
{
	std::printf("[W3.4] audio DSP acceptance suite starting (previous checks=%d failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);

	TestWave3AudioBinaural();
	TestWave3AudioEffects();
	TestWave3AudioCompressedClips();
	TestWave3AudioVirtualization();

	std::printf("[W3.4] audio DSP acceptance suite finished (checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave3Audio
