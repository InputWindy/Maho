/// @file
/// @brief Private plumbing shared by the `PCGAudio` translation units: the module class declaration, the
///        voice slot, the Schroeder reverb state and the opaque Win32 device bridge.
///
/// Nothing here is exported (the DLL's only public surface is `PCGAudio/IPCGAudio.h`). In particular the
/// `Windows.h` world never reaches this header either: the device bridge is four plain functions over an
/// OPAQUE `Device::FDevice*`, so the mixer and the service do not know -- and cannot be made to depend on
/// -- a Win32 type.
#pragma once

#include <Core/Module/Module.h>
#include <Math/IMath.h>
#include <PCGAudio/IPCGAudio.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Maho::PCGAudio::Detail
{

/// @brief The fixed voice pool. A full pool steals its oldest voice instead of refusing to play.
inline constexpr std::size_t KMaxVoices = 64;

/// @brief The device period (frames per buffer) and the buffer count: 4 x 1024 @ 44.1 kHz ~ 93 ms total.
inline constexpr std::uint32_t KFramesPerBuffer = 1024;
inline constexpr std::uint32_t KDeviceBufferCount = 4;

/// @brief `V` clamped into `[Low, High]`.
[[nodiscard]] inline float Clamp(float V, float Low, float High) noexcept
{
	return (V < Low) ? Low : ((V > High) ? High : V);
}

/// @brief A 32-bit avalanche hash (the one deterministic primitive the synthesiser and mixer share).
[[nodiscard]] inline std::uint32_t HashMix(std::uint32_t Value) noexcept
{
	Value ^= Value >> 16u;
	Value *= 0x7FEB352Du;
	Value ^= Value >> 15u;
	Value *= 0x846CA68Bu;
	Value ^= Value >> 16u;
	return Value;
}

/// @brief A small deterministic xorshift PRNG (no `<random>` state, no platform variance).
class FRng
{
public:
	explicit FRng(std::uint32_t Seed = 0x9E3779B9u) noexcept
		: State(Seed == 0u ? 0x9E3779B9u : Seed)
	{
	}

	/// @brief The next raw 32-bit value.
	[[nodiscard]] std::uint32_t Next() noexcept
	{
		State ^= State << 13u;
		State ^= State >> 17u;
		State ^= State << 5u;
		return State;
	}

	/// @brief A uniform value in `[0, 1)`.
	[[nodiscard]] float NextUnit() noexcept
	{
		return static_cast<float>(Next() & 0x00FFFFFFu) / 16777216.0f;
	}

	/// @brief A uniform value in `[-1, 1)`.
	[[nodiscard]] float NextSigned() noexcept
	{
		return NextUnit() * 2.0f - 1.0f;
	}

private:
	std::uint32_t State;
};

/// @brief A one-pole low-pass section (the interior muffle and the reverb damping both use one).
struct FOnePole
{
	float State = 0.0f;

	/// @brief Runs one sample through the section with coefficient `A` (0 = bypass, 1 = hold).
	[[nodiscard]] float Process(float Input, float A) noexcept
	{
		State = Input + A * (State - Input);
		return State;
	}
};

/// @brief A Schroeder comb section with a one-pole damping tap in its feedback path.
struct FCombFilter
{
	std::vector<float> Buffer;
	std::size_t        Index    = 0;
	float              Feedback = 0.80f;
	float              Damp     = 0.28f;
	float              Store    = 0.0f;

	void Resize(std::size_t Length)
	{
		Buffer.assign(std::max<std::size_t>(Length, 1u), 0.0f);
		Index = 0;
		Store = 0.0f;
	}

	[[nodiscard]] float Process(float Input) noexcept
	{
		const float Output = Buffer[Index];
		Store = Output + Damp * (Store - Output);
		Buffer[Index] = Input + Store * Feedback;
		Index = (Index + 1u >= Buffer.size()) ? 0u : (Index + 1u);
		return Output;
	}
};

/// @brief A Schroeder all-pass section (diffuses the comb bank into a tail).
struct FAllpassFilter
{
	std::vector<float> Buffer;
	std::size_t        Index    = 0;
	float              Feedback = 0.5f;

	void Resize(std::size_t Length)
	{
		Buffer.assign(std::max<std::size_t>(Length, 1u), 0.0f);
		Index = 0;
	}

	[[nodiscard]] float Process(float Input) noexcept
	{
		const float Buffered = Buffer[Index];
		const float Output = Buffered - Input;
		Buffer[Index] = Input + Buffered * Feedback;
		Index = (Index + 1u >= Buffer.size()) ? 0u : (Index + 1u);
		return Output;
	}
};

/// @brief A small stereo Schroeder reverb: four damped combs then two all-passes per channel.
struct FReverbState
{
	FCombFilter    CombLeft[4];
	FCombFilter    CombRight[4];
	FAllpassFilter AllpassLeft[2];
	FAllpassFilter AllpassRight[2];

	/// @brief (Re)allocates the delay lines for `SampleRate` (the classic 44.1 kHz lengths, scaled).
	void Reset(std::uint32_t SampleRate)
	{
		constexpr std::size_t KCombLeft[4] = { 1557u, 1617u, 1491u, 1422u };
		constexpr std::size_t KCombRight[4] = { 1580u, 1640u, 1514u, 1445u };
		constexpr std::size_t KAllpassLeft[2] = { 225u, 556u };
		constexpr std::size_t KAllpassRight[2] = { 240u, 579u };
		const double Scale = static_cast<double>(SampleRate) / 44100.0;
		for (int Section = 0; Section < 4; ++Section)
		{
			CombLeft[Section].Resize(static_cast<std::size_t>(
				static_cast<double>(KCombLeft[Section]) * Scale) + 1u);
			CombRight[Section].Resize(static_cast<std::size_t>(
				static_cast<double>(KCombRight[Section]) * Scale) + 1u);
			CombLeft[Section].Feedback = 0.80f;
			CombRight[Section].Feedback = 0.80f;
			CombLeft[Section].Damp = 0.28f;
			CombRight[Section].Damp = 0.30f;
		}
		for (int Section = 0; Section < 2; ++Section)
		{
			AllpassLeft[Section].Resize(static_cast<std::size_t>(
				static_cast<double>(KAllpassLeft[Section]) * Scale) + 1u);
			AllpassRight[Section].Resize(static_cast<std::size_t>(
				static_cast<double>(KAllpassRight[Section]) * Scale) + 1u);
			AllpassLeft[Section].Feedback = 0.5f;
			AllpassRight[Section].Feedback = 0.5f;
		}
	}

	/// @brief Runs one mono sample through the tail and answers the stereo wet signal.
	void Process(float Input, float& OutLeft, float& OutRight) noexcept
	{
		float Left = 0.0f;
		float Right = 0.0f;
		for (int Section = 0; Section < 4; ++Section)
		{
			Left += CombLeft[Section].Process(Input);
			Right += CombRight[Section].Process(Input);
		}
		Left *= 0.25f;
		Right *= 0.25f;
		for (int Section = 0; Section < 2; ++Section)
		{
			Left = AllpassLeft[Section].Process(Left);
			Right = AllpassRight[Section].Process(Right);
		}
		OutLeft = Left;
		OutRight = Right;
	}
};

/// @brief One mixer voice: a clip cursor plus its gain / pitch / spatial state.
struct FVoice
{
	bool                                bActive = false;
	std::shared_ptr<const FPCGAudioClip> Clip;
	double                              Position = 0.0; ///< in FRAMES (fractional for pitch)
	double                              Elapsed = 0.0;  ///< frames rendered so far (declick envelope)
	float                               Gain = 1.0f;
	float                               Pitch = 1.0f;
	bool                                bLoop = false;
	bool                                bSpatial = false;
	FVec3                               WorldPos{};
	float                               RefDistance = 3.0f;
	float                               MaxDistance = 60.0f;
	float                               LeftGain = 1.0f;
	float                               RightGain = 1.0f;
	std::uint32_t                       HandleIndex = 0;
	std::uint32_t                       HandleGeneration = 0;
	std::uint64_t                       PlayOrder = 0;
	bool                                bMusic = false;
};

} // namespace Maho::PCGAudio::Detail

// ---- the opaque system-audio device bridge ----------------------------------------------------------
//
// The whole Win32 surface (`waveOutOpen` / `waveOutPrepareHeader` / `waveOutWrite` / `waveOutClose`) is
// behind these four functions, implemented ONLY in `PCGAudioDeviceWin32.cpp`. Every translation unit that
// includes this header -- the mixer, the synthesiser, the module -- stays completely platform-neutral.
namespace Maho::PCGAudio::Device
{

/// @brief An opaque device instance (a Win32 `waveOut` handle set, a platform stub, or nothing).
struct FDevice;

#if defined(_WIN32)

/// @brief Opens the default wave-out device; answers `nullptr` when no device is usable.
[[nodiscard]] FDevice* Open(std::uint32_t SampleRate, std::uint32_t FramesPerBuffer,
	std::uint32_t BufferCount);

/// @brief Stops and closes the device (safe on `nullptr` and idempotent).
void Close(FDevice* Handle);

/// @brief Blocks until one buffer slot is free, then submits `Frames` stereo frames.
/// @return `false` when the device has failed (the caller then degrades to silent mode).
[[nodiscard]] bool Write(FDevice* Handle, const std::int16_t* InterleavedStereo,
	std::uint32_t Frames);

#else

struct FDevice
{
	int Unused = 0;
};

[[nodiscard]] inline FDevice* Open(std::uint32_t, std::uint32_t, std::uint32_t) { return nullptr; }
inline void                  Close(FDevice*) {}
[[nodiscard]] inline bool    Write(FDevice*, const std::int16_t*, std::uint32_t) { return false; }

#endif

} // namespace Maho::PCGAudio::Device

namespace Maho::PCGAudio
{

/// @brief The anonymous `PCGAudio` module: `IModule` lifecycle plus the whole `IPCGAudioService`.
class FPCGAudioService final
	: public Maho::IModule
	, public Maho::IPCGAudioService
{
public:
	FPCGAudioService() = default;
	~FPCGAudioService() override;

	FPCGAudioService(const FPCGAudioService&) = delete;
	FPCGAudioService& operator=(const FPCGAudioService&) = delete;

	// ---- IModule -------------------------------------------------------------------------------
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ---- IPCGAudioService ----------------------------------------------------------------------
	bool Initialize(bool bSilentMode, std::uint32_t SampleRate) override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;
	[[nodiscard]] bool IsSilentMode() const noexcept override;
	FPCGAudioClip SynthesizeClip(EPCGSoundType SoundType, std::uint32_t Variation) const override;
	FPCGAudioVoiceHandle Play(const FPCGAudioPlayDesc& Desc) override;
	bool Stop(FPCGAudioVoiceHandle Voice) override;
	void StopAll() override;
	bool UpdateVoice(FPCGAudioVoiceHandle Voice, const FVec3& Position, float Gain,
		float Pitch) override;
	void SetListener(const FVec3& Position, const FVec3& Forward, const FVec3& Up) override;
	void SetMasterVolume(float Volume) override;
	[[nodiscard]] float GetMasterVolume() const noexcept override;
	void SetInteriorBlend(float Interior01) override;
	void SetCombatIntensity(float Intensity01) override;
	[[nodiscard]] std::size_t GetActiveVoiceCount() const noexcept override;
	void MixFramesForTest(std::span<float> OutStereoInterleaved) override;

private:
	/// @brief Returns the cached clip for `(SoundType, Variation)`, synthesizing it on first use.
	[[nodiscard]] std::shared_ptr<const FPCGAudioClip> AcquireClip(EPCGSoundType SoundType,
		std::uint32_t Variation);

	/// @brief Mixes `Frames` stereo frames into `OutStereo` (caller holds `Mutex`).
	void MixInternal(float* OutStereo, std::size_t Frames);

	/// @brief Recomputes every spatial voice's attenuation / pan from the current listener (holds `Mutex`).
	void RefreshSpatialGains();

	/// @brief Opens the device and starts the mixing thread; answers `false` to request silent mode.
	bool StartDevice();

	/// @brief Stops the mixing thread and closes the device (safe to call twice).
	void StopDevice();

	/// @brief The device thread body: mix -> quantize -> push, degrading to silence on any failure.
	static void DeviceThreadMain(FPCGAudioService* Self);

	/// @brief Every mutable field below is guarded by `Mutex` unless it is explicitly atomic.
	mutable std::mutex Mutex;

	std::vector<Detail::FVoice>                                 Voices;
	std::unordered_map<std::uint64_t, std::shared_ptr<const FPCGAudioClip>> ClipCache;
	std::uint32_t                                               Generations[Detail::KMaxVoices]{};
	std::uint64_t                                               PlayCounter = 0;

	FVec3  ListenerPosition{ 0.0f, 0.0f, 0.0f };
	FVec3  ListenerForward{ 0.0f, 0.0f, -1.0f };
	FVec3  ListenerUp{ 0.0f, 1.0f, 0.0f };
	FVec3  ListenerRight{ 1.0f, 0.0f, 0.0f };

	Detail::FReverbState Reverb;
	Detail::FOnePole     InteriorLeft;
	Detail::FOnePole     InteriorRight;

	std::atomic<bool>          bInitialized{ false };
	std::atomic<bool>          bSilentMode{ true };
	std::atomic<std::uint32_t> OutputSampleRate{ 44100u };
	std::atomic<float>         MasterVolume{ 1.0f };
	std::atomic<float>         InteriorBlend{ 0.0f };
	std::atomic<float>         CombatIntensity{ 0.0f };

	std::thread          MixThread;
	std::atomic<bool>    bThreadRunning{ false };
	Device::FDevice*     DeviceHandle = nullptr;
};

} // namespace Maho::PCGAudio