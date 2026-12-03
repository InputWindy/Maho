/// @file
/// @brief `PCGAudio.dll` mixer: the voice pool, the 3D attenuation/pan law, the interior low-pass, the
///        Schroeder reverb tail, the soft limiter and the `MixFramesForTest` tap.
///
/// The mixer is the ONLY stateful part of the mechanism, and every entry point shares one mutex, so the
/// device thread and a test thread can never observe a half-updated voice. The math is deliberately
/// simple and explicit: a constant-power pan, an inverse-distance attenuation that reaches zero at
/// `MaxDistance`, a one-pole interior muffle and four damped combs + two all-passes per channel.
#include "PCGAudioInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace Maho::PCGAudio
{

using namespace Maho::PCGAudio::Detail;

namespace
{

/// @brief The constant-power pan law: `Pan` in `[-1, 1]` maps onto `(Left, Right)` on the unit circle.
void ConstantPowerPan(float Pan, float& OutLeft, float& OutRight) noexcept
{
	const float Clamped = Clamp(Pan, -1.0f, 1.0f);
	const float Angle = (Clamped + 1.0f) * 0.25f * 3.14159265358979323846f;
	OutLeft = std::cos(Angle);
	OutRight = std::sin(Angle);
}

/// @brief `true` when this sound belongs to the dynamic-music layer (it follows combat intensity).
[[nodiscard]] bool IsMusicLayer(EPCGSoundType SoundType) noexcept
{
	return SoundType == EPCGSoundType::MusicDrone || SoundType == EPCGSoundType::MusicPulse;
}

/// @brief The distance attenuation: unity inside `RefDistance`, zero at `MaxDistance`.
[[nodiscard]] float DistanceAttenuation(float Distance, float RefDistance, float MaxDistance) noexcept
{
	const float Ref = std::max(RefDistance, 0.01f);
	const float Max = std::max(MaxDistance, Ref + 0.01f);
	if (!(Distance > Ref))
	{
		return 1.0f;
	}
	if (Distance >= Max)
	{
		return 0.0f;
	}
	const float Inverse = Ref / Distance;
	const float T = (Distance - Ref) / (Max - Ref);
	const float Fade = 1.0f - (T * T * (3.0f - 2.0f * T));
	return Inverse * Fade;
}

} // namespace

std::shared_ptr<const FPCGAudioClip> FPCGAudioService::AcquireClip(EPCGSoundType SoundType,
	std::uint32_t Variation)
{
	// The caller holds `Mutex`; `SynthesizeClip` is a pure function and takes no lock.
	const std::uint64_t Key = (static_cast<std::uint64_t>(static_cast<std::uint8_t>(SoundType)) << 32u)
		| static_cast<std::uint64_t>(Variation);
	const auto Existing = ClipCache.find(Key);
	if (Existing != ClipCache.end())
	{
		return Existing->second;
	}
	auto Synthesized = std::make_shared<FPCGAudioClip>(SynthesizeClip(SoundType, Variation));
	if (!Synthesized->IsValid())
	{
		return nullptr;
	}
	ClipCache.emplace(Key, Synthesized);
	return Synthesized;
}

FPCGAudioVoiceHandle FPCGAudioService::Play(const FPCGAudioPlayDesc& Desc)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return FPCGAudioVoiceHandle{};
	}

	std::lock_guard<std::mutex> Guard(Mutex);
	if (Voices.size() != KMaxVoices)
	{
		Voices.assign(KMaxVoices, FVoice{});
	}

	const auto Clip = AcquireClip(Desc.SoundType, Desc.Variation);
	if (!Clip)
	{
		return FPCGAudioVoiceHandle{};
	}

	// Find a free slot; when the pool is full, steal the OLDEST voice (a shot must never be silent just
	// because sixty footsteps are still ringing).
	std::size_t Slot = KMaxVoices;
	for (std::size_t Index = 0; Index < Voices.size(); ++Index)
	{
		if (!Voices[Index].bActive)
		{
			Slot = Index;
			break;
		}
	}
	if (Slot == KMaxVoices)
	{
		std::uint64_t OldestOrder = ~static_cast<std::uint64_t>(0);
		for (std::size_t Index = 0; Index < Voices.size(); ++Index)
		{
			if (Voices[Index].PlayOrder < OldestOrder)
			{
				OldestOrder = Voices[Index].PlayOrder;
				Slot = Index;
			}
		}
		if (Slot == KMaxVoices)
		{
			Slot = 0; // mathematically unreachable, but a null answer is never allowed here
		}
	}

	++Generations[Slot];
	if (Generations[Slot] == 0u)
	{
		Generations[Slot] = 1u; // generation 0 is reserved for "null handle"
	}

	FVoice& Voice = Voices[Slot];
	Voice = FVoice{};
	Voice.bActive = true;
	Voice.Clip = Clip;
	Voice.Position = 0.0;
	Voice.Elapsed = 0.0;
	Voice.Gain = Clamp(Desc.Gain, 0.0f, 4.0f);
	Voice.Pitch = Clamp(Desc.Pitch, 0.25f, 4.0f);
	Voice.bLoop = Desc.bLoop || Clip->bLoop;
	Voice.bSpatial = Desc.bSpatial;
	Voice.WorldPos = Desc.Position;
	Voice.RefDistance = std::max(Desc.RefDistance, 0.01f);
	Voice.MaxDistance = std::max(Desc.MaxDistance, Voice.RefDistance + 0.01f);
	Voice.HandleIndex = static_cast<std::uint32_t>(Slot) + 1u;
	Voice.HandleGeneration = Generations[Slot];
	Voice.PlayOrder = ++PlayCounter;
	Voice.bMusic = IsMusicLayer(Desc.SoundType);
	Voice.LeftGain = 1.0f;
	Voice.RightGain = 1.0f;
	RefreshSpatialGains();

	FPCGAudioVoiceHandle Handle;
	Handle.Index = Voice.HandleIndex;
	Handle.Generation = Voice.HandleGeneration;
	return Handle;
}

bool FPCGAudioService::Stop(FPCGAudioVoiceHandle Voice)
{
	if (!Voice.IsValid())
	{
		return false;
	}
	std::lock_guard<std::mutex> Guard(Mutex);
	const std::size_t Slot = static_cast<std::size_t>(Voice.Index) - 1u;
	if (Slot >= Voices.size())
	{
		return false;
	}
	FVoice& Target = Voices[Slot];
	if (!Target.bActive || Target.HandleGeneration != Voice.Generation)
	{
		return false;
	}
	Target.bActive = false;
	Target.Clip.reset();
	return true;
}

void FPCGAudioService::StopAll()
{
	std::lock_guard<std::mutex> Guard(Mutex);
	for (FVoice& Voice : Voices)
	{
		Voice.bActive = false;
		Voice.Clip.reset();
	}
}

bool FPCGAudioService::UpdateVoice(FPCGAudioVoiceHandle Voice, const FVec3& Position, float Gain,
	float Pitch)
{
	if (!Voice.IsValid())
	{
		return false;
	}
	std::lock_guard<std::mutex> Guard(Mutex);
	const std::size_t Slot = static_cast<std::size_t>(Voice.Index) - 1u;
	if (Slot >= Voices.size())
	{
		return false;
	}
	FVoice& Target = Voices[Slot];
	if (!Target.bActive || Target.HandleGeneration != Voice.Generation)
	{
		return false;
	}
	Target.WorldPos = Position;
	Target.Gain = Clamp(Gain, 0.0f, 4.0f);
	Target.Pitch = Clamp(Pitch, 0.25f, 4.0f);
	RefreshSpatialGains();
	return true;
}

void FPCGAudioService::SetListener(const FVec3& Position, const FVec3& Forward, const FVec3& Up)
{
	std::lock_guard<std::mutex> Guard(Mutex);
	ListenerPosition = Position;

	const auto SafeUnit = [](const FVec3& Value, const FVec3& Fallback) -> FVec3
	{
		const float LengthSq = Value.LengthSq();
		if (!(LengthSq > 1.0e-8f) || !std::isfinite(LengthSq))
		{
			return Fallback;
		}
		return Value / std::sqrt(LengthSq);
	};

	ListenerForward = SafeUnit(Forward, FVec3{ 0.0f, 0.0f, -1.0f });
	ListenerUp = SafeUnit(Up, FVec3{ 0.0f, 1.0f, 0.0f });
	// Right = Forward x Up (a right-handed basis): with Forward = -Z and Up = +Y this is +X.
	ListenerRight = SafeUnit(ListenerForward.Cross(ListenerUp), FVec3{ 1.0f, 0.0f, 0.0f });
	RefreshSpatialGains();
}

void FPCGAudioService::SetMasterVolume(float Volume)
{
	MasterVolume.store(Clamp(Volume, 0.0f, 4.0f), std::memory_order_relaxed);
}

float FPCGAudioService::GetMasterVolume() const noexcept
{
	return MasterVolume.load(std::memory_order_relaxed);
}

void FPCGAudioService::SetInteriorBlend(float Interior01)
{
	InteriorBlend.store(Clamp(Interior01, 0.0f, 1.0f), std::memory_order_relaxed);
}

void FPCGAudioService::SetCombatIntensity(float Intensity01)
{
	CombatIntensity.store(Clamp(Intensity01, 0.0f, 1.0f), std::memory_order_relaxed);
}

std::size_t FPCGAudioService::GetActiveVoiceCount() const noexcept
{
	std::lock_guard<std::mutex> Guard(Mutex);
	std::size_t Count = 0;
	for (const FVoice& Voice : Voices)
	{
		if (Voice.bActive)
		{
			++Count;
		}
	}
	return Count;
}

void FPCGAudioService::MixFramesForTest(std::span<float> OutStereoInterleaved)
{
	if (OutStereoInterleaved.empty())
	{
		return;
	}
	std::lock_guard<std::mutex> Guard(Mutex);
	const std::size_t Frames = OutStereoInterleaved.size() / 2u;
	if (Frames == 0u)
	{
		OutStereoInterleaved[0] = 0.0f;
		return;
	}
	MixInternal(OutStereoInterleaved.data(), Frames);
	if ((OutStereoInterleaved.size() % 2u) != 0u)
	{
		OutStereoInterleaved.back() = 0.0f;
	}
}

void FPCGAudioService::RefreshSpatialGains()
{
	for (FVoice& Voice : Voices)
	{
		if (!Voice.bActive)
		{
			continue;
		}
		if (!Voice.bSpatial)
		{
			Voice.LeftGain = 1.0f;
			Voice.RightGain = 1.0f;
			continue;
		}
		const FVec3 Offset = Voice.WorldPos - ListenerPosition;
		const float Distance = Offset.Length();
		const float Attenuation = DistanceAttenuation(Distance, Voice.RefDistance,
			Voice.MaxDistance);
		float Pan = 0.0f;
		if (Distance > 1.0e-4f)
		{
			Pan = Clamp((Offset / Distance).Dot(ListenerRight), -1.0f, 1.0f);
		}
		float Left = 1.0f;
		float Right = 1.0f;
		ConstantPowerPan(Pan, Left, Right);
		Voice.LeftGain = Left * Attenuation;
		Voice.RightGain = Right * Attenuation;
	}
}

void FPCGAudioService::MixInternal(float* OutStereo, std::size_t Frames)
{
	if (OutStereo == nullptr || Frames == 0u)
	{
		return;
	}
	std::fill(OutStereo, OutStereo + Frames * 2u, 0.0f);
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return;
	}

	RefreshSpatialGains();

	const float Combat = CombatIntensity.load(std::memory_order_relaxed);
	const std::uint32_t Rate = OutputSampleRate.load(std::memory_order_relaxed);
	const float AttackFrames = std::max(1.0f, 0.003f * static_cast<float>(Rate));
	const float ReleaseFrames = std::max(1.0f, 0.010f * static_cast<float>(Rate));

	// ---- 1) every voice into the dry stereo bus ------------------------------------------------
	for (FVoice& Voice : Voices)
	{
		if (!Voice.bActive || !Voice.Clip)
		{
			continue;
		}
		const FPCGAudioClip& Clip = *Voice.Clip;
		const std::size_t ChannelCount = Clip.Channels;
		const std::size_t FrameCount = Clip.Samples.size() / ChannelCount;
		if (FrameCount == 0u)
		{
			Voice.bActive = false;
			continue;
		}

		const float MusicGain = Voice.bMusic ? (0.55f + 0.45f * Combat) : 1.0f;
		const float Gain = Voice.Gain * MusicGain;
		// A music stem is a stereo bed; a mono one-shots is panned by the spatial law.
		const float LeftGain = Gain * Voice.LeftGain;
		const float RightGain = Gain * Voice.RightGain;
		const bool bLoop = Voice.bLoop;
		double Position = Voice.Position;
		bool bFinished = false;

		for (std::size_t Frame = 0; Frame < Frames; ++Frame)
		{
			if (Position >= static_cast<double>(FrameCount))
			{
				if (!bLoop)
				{
					bFinished = true;
					break;
				}
				Position -= static_cast<double>(FrameCount) * std::floor(
					Position / static_cast<double>(FrameCount));
			}
			const auto Index = static_cast<std::size_t>(Position);
			const float Fraction = static_cast<float>(Position - static_cast<double>(Index));
			const std::size_t NextIndex = std::min(Index + 1u, FrameCount - 1u);

			float SampleLeft = 0.0f;
			float SampleRight = 0.0f;
			if (ChannelCount == 1u)
			{
				const float Sample = Clip.Samples[Index]
					+ (Clip.Samples[NextIndex] - Clip.Samples[Index]) * Fraction;
				SampleLeft = Sample;
				SampleRight = Sample;
			}
			else
			{
				SampleLeft = Clip.Samples[Index * 2u]
					+ (Clip.Samples[NextIndex * 2u] - Clip.Samples[Index * 2u]) * Fraction;
				SampleRight = Clip.Samples[Index * 2u + 1u]
					+ (Clip.Samples[NextIndex * 2u + 1u] - Clip.Samples[Index * 2u + 1u]) * Fraction;
			}

			// A 3 ms attack and a 10 ms release keep every voice from clicking on its edges.
			float Envelope = Clamp(static_cast<float>(Voice.Elapsed) / AttackFrames, 0.0f, 1.0f);
			if (!bLoop)
			{
				const double Remaining = static_cast<double>(FrameCount) - Position;
				if (Remaining < static_cast<double>(ReleaseFrames))
				{
					Envelope *= Clamp(static_cast<float>(Remaining) / ReleaseFrames, 0.0f, 1.0f);
				}
			}
			Voice.Elapsed += 1.0;

			OutStereo[Frame * 2u] += SampleLeft * LeftGain * Envelope;
			OutStereo[Frame * 2u + 1u] += SampleRight * RightGain * Envelope;
			Position += static_cast<double>(Voice.Pitch);
		}

		Voice.Position = Position;
		if (bFinished)
		{
			Voice.bActive = false;
			Voice.Clip.reset();
		}
	}

	// ---- 2) the master bus: interior muffle -> reverb -> master gain -> soft limiter ------------
	const float Interior = InteriorBlend.load(std::memory_order_relaxed);
	// The cutoff follows a LOG interpolation from 19 kHz (outside) to 900 Hz (inside).
	const float Cutoff = 19000.0f * std::pow(0.0473684f, Interior);
	const float OnePoleCoefficient = std::exp(-6.28318530717958647692f * Cutoff
		/ static_cast<float>(Rate));
	const float Wet = 0.05f + 0.35f * Interior;
	const float Master = MasterVolume.load(std::memory_order_relaxed);

	for (std::size_t Frame = 0; Frame < Frames; ++Frame)
	{
		float Left = OutStereo[Frame * 2u];
		float Right = OutStereo[Frame * 2u + 1u];
		Left = InteriorLeft.Process(Left, OnePoleCoefficient);
		Right = InteriorRight.Process(Right, OnePoleCoefficient);

		float WetLeft = 0.0f;
		float WetRight = 0.0f;
		Reverb.Process((Left + Right) * 0.5f, WetLeft, WetRight);

		Left = Left * (1.0f - Wet * 0.5f) + WetLeft * Wet;
		Right = Right * (1.0f - Wet * 0.5f) + WetRight * Wet;

		// A tanh limiter makes an over-hot stack saturate instead of wrapping around.
		OutStereo[Frame * 2u] = std::tanh(Left * Master);
		OutStereo[Frame * 2u + 1u] = std::tanh(Right * Master);
	}
}

} // namespace Maho::PCGAudio