/// @file
/// @brief Wave 1A / Task W1A.2 acceptance suite: the REAL audio device backend of `Audio.dll`
///        (independent render thread + lock-free SPSC command queue + lock-free SPSC sample ring +
///        WASAPI shared-mode output with a `NullSilent` fallback), graded on the mechanisms that make
///        it safe -- not on a smoke test.
///
/// Contract of this file (the same one `GameplayS2S4Tests.h` follows):
///   1. **Install for real.** `Audio.dll` is loaded by the anonymous `Maho::FModuleManager` from its own
///      DLL, never linked and never stubbed, and every suite asserts that it resolved with NO window, NO
///      GPU and NO sibling plugin -- the device backend must not need a rendering host.
///   2. **Grade the mechanism.** Each assertion below answers one of the five questions this task exists
///      to settle, and each is measured, not assumed:
///        - does the render thread actually produce frames with the host pumping nothing (`OutputFramesRendered`)?
///        - does a real render-ahead ring ever starve (`UnderrunCount == 0`)?
///        - can the audio thread and a main thread hammering `Play3D` / `SetListener` / `Stop` coexist
///          without deadlock, and does a 100 ms main-thread stall leave the output running?
///        - is `StopAudioDevice` / `Shutdown` bounded (`< 100 ms`) and does it leave zero orphan threads?
///        - is the offline `MixBlock` byte-for-byte unchanged before and after a device session?
///   3. **Safe on a machine with no sound card.** The WASAPI suite accepts a real endpoint OR the
///      documented `NullSilent` fallback, and both are then graded identically -- a headless CI box must
///      pass, and it must still pass for the right reason (`ActiveBackendType` is asserted to be exactly
///      one of the two legal values, never `None` while the service claims to be running).
///   4. **No `#pragma warning`, no swallowing helper.** `Expect(...)` from `Main.cpp` is the only
///      reporting primitive.
///
/// Entry point: `MahoSandboxWave1AAudio::RunWave1AAudioDeviceTests()` -- call it once from `main()`
/// after `RunGameplayS2S4Tests()` (or anywhere after `Expect` is defined). The file is `#include`d by
/// `Samples/Sandbox/Private/Main.cpp`; it declares no global object and owns no static state, so
/// including it twice is harmless and it never runs unless called.
#pragma once

#include <Audio/IAudio.h>
#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

namespace MahoSandboxWave1AAudio
{

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Shared helpers. Deliberately tiny and explicit: a test that needs a tolerance says so, a test that
// needs byte equality uses `W1aSameBytes`, and a test that needs a deadline says how long it waits.
// ═════════════════════════════════════════════════════════════════════════════════════════════════

namespace Detail
{

/// @brief Interleaved stereo scratch block, so no test has to hand-compute `2 * frames` sizes.
class FW1aStereoBlock
{
public:
	explicit FW1aStereoBlock(std::uint32_t InFrameCount)
		: FrameCount(InFrameCount)
		, Samples(static_cast<std::size_t>(InFrameCount) * 2u, 0.0f)
	{
	}

	[[nodiscard]] float* Data() noexcept { return Samples.data(); }
	[[nodiscard]] const float* Data() const noexcept { return Samples.data(); }
	[[nodiscard]] std::uint32_t Frames() const noexcept { return FrameCount; }
	[[nodiscard]] std::size_t FloatCount() const noexcept { return Samples.size(); }

	/// @brief Sum of squares over one channel (0 = the mixer produced nothing at all).
	[[nodiscard]] double ChannelEnergy(std::uint32_t Channel) const noexcept
	{
		double Energy = 0.0;
		for (std::size_t Frame = 0; Frame < FrameCount; ++Frame)
		{
			const double Sample = static_cast<double>(
				Samples[Frame * 2u + std::min<std::size_t>(Channel, 1u)]);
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

private:
	std::uint32_t      FrameCount = 0;
	std::vector<float> Samples;
};

[[nodiscard]] inline bool W1aNear(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool W1aSameBytes(const void* Left, const void* Right,
	std::size_t ByteCount) noexcept
{
	return ByteCount == 0u || std::memcmp(Left, Right, ByteCount) == 0;
}

/// @brief Installs exactly one plugin and proves it came up on its own.
[[nodiscard]] inline bool W1aInstallOne(Maho::FModuleManager& Modules, std::string_view Name)
{
	const std::array<std::string_view, 1> Batch{ Name };
	return Modules.InstallBatch(Batch) && Modules.IsInstalled(Name);
}

/// @brief Uninstalls exactly one plugin and proves the manager is empty afterwards.
[[nodiscard]] inline bool W1aUninstallOne(Maho::FModuleManager& Modules, std::string_view Name)
{
	return Modules.Uninstall(Name) && Modules.InstalledCount() == 0u;
}

/// @brief Polls `Predicate` once per millisecond until it holds or `TimeoutMs` elapses.
///
/// Used instead of a fixed sleep so the suite is neither slow on a fast box nor flaky on a loaded one:
/// the assertion says "this must eventually happen", and the timeout only bounds how long we wait.
template <typename TPredicate>
[[nodiscard]] inline bool W1aWaitUntil(std::uint32_t TimeoutMs, TPredicate Predicate)
{
	const std::chrono::steady_clock::time_point Deadline =
		std::chrono::steady_clock::now() + std::chrono::milliseconds(TimeoutMs);
	for (;;)
	{
		if (Predicate())
		{
			return true;
		}
		if (std::chrono::steady_clock::now() >= Deadline)
		{
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

/// @brief Wall-clock milliseconds between two steady-clock samples, as a double.
[[nodiscard]] inline double W1aMillisecondsSince(
	const std::chrono::steady_clock::time_point& Start) noexcept
{
	const std::chrono::duration<double, std::milli> Elapsed =
		std::chrono::steady_clock::now() - Start;
	return Elapsed.count();
}

/// @brief A deterministic 48 kHz / 0.05 s sine, so two runs of a test compare equal byte for byte.
inline constexpr std::uint32_t KProbeClipId  = 1u;
inline constexpr std::uint32_t KNoiseClipId  = 2u;
inline constexpr std::uint32_t KProbeFrames  = 512u;
inline constexpr float         KProbeSeconds = 512.0f / 48000.0f;

/// @brief Registers the two clips every suite uses (a tone to hear, noise to exercise the filter path).
[[nodiscard]] inline bool W1aRegisterProbeClips(Maho::IAudioService& Audio)
{
	return Audio.GenerateSineClip(KProbeClipId, 48000u, 440.0f, 0.05f, 0.8f)
		&& Audio.GenerateNoiseClip(KNoiseClipId, 48000u, 0.10f, 0.5f, 1234u);
}

/// @brief A device configuration with explicit values (every suite states its own buffer/ring shape).
[[nodiscard]] inline Maho::FAudioDeviceConfig W1aDeviceConfig(
	Maho::EAudioDeviceBackendType BackendType, std::uint32_t BufferFrames,
	std::uint32_t RingBufferFrames)
{
	Maho::FAudioDeviceConfig Config;
	Config.BackendType      = BackendType;
	Config.SampleRate       = 48000;
	Config.BufferFrames     = BufferFrames;
	Config.RingBufferFrames = RingBufferFrames;
	return Config;
}

} // namespace Detail

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Lifecycle -- start / refuse / re-start / bounded stop / clamp / clean uninstall
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestWave1AAudioDeviceLifecycle()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetAudioService() == nullptr,
		"Wave1AAudio: no IAudioService exists before Audio.dll is installed");
	Expect(Detail::W1aInstallOne(Modules, "Audio"),
		"Wave1AAudio: InstallBatch loaded Audio.dll on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr,
		"Wave1AAudio: the device backend needs NO window and NO GPU");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	Expect(Audio != nullptr, "Wave1AAudio: GetAudioService() resolved across the DLL boundary");
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// -- a fresh service owns no device and reports a zeroed snapshot ------------------------------
	Expect(Audio->IsStarted(), "Wave1AAudio: the mixer reports itself started");
	Expect(!Audio->IsAudioDeviceRunning(),
		"Wave1AAudio: no device thread exists until StartAudioDevice is called");
	const Maho::FAudioDeviceStats Idle = Audio->GetDeviceStats();
	Expect(!Idle.bDeviceRunning && Idle.ActiveBackendType == Maho::EAudioDeviceBackendType::None
			&& Idle.OutputFramesRendered == 0u && Idle.UnderrunCount == 0u
			&& Idle.CommandsProcessed == 0u && Idle.CallbackCount == 0u,
		"Wave1AAudio: an idle service reports a zeroed, device-less snapshot");

	// -- `None` is a refusal, never a silent success ----------------------------------------------
	Maho::FAudioDeviceConfig NoneConfig = Detail::W1aDeviceConfig(
		Maho::EAudioDeviceBackendType::None, 512u, 4096u);
	Expect(!Audio->StartAudioDevice(NoneConfig) && !Audio->IsAudioDeviceRunning(),
		"Wave1AAudio: BackendType::None is refused (an offline host keeps calling MixBlock)");

	// -- NullSilent: explicit, idempotent refusal of a second start, real-time frames --------------
	const Maho::FAudioDeviceConfig Config = Detail::W1aDeviceConfig(
		Maho::EAudioDeviceBackendType::NullSilent, 512u, 4096u);
	Expect(Audio->StartAudioDevice(Config), "Wave1AAudio: the NullSilent render pump started");
	Expect(Audio->IsAudioDeviceRunning(), "Wave1AAudio: IsAudioDeviceRunning() agrees with Start");
	Expect(Audio->GetDeviceStats().ActiveBackendType == Maho::EAudioDeviceBackendType::NullSilent,
		"Wave1AAudio: an explicit NullSilent request is honoured exactly (no device probing)");
	Expect(!Audio->StartAudioDevice(Config) && Audio->IsAudioDeviceRunning(),
		"Wave1AAudio: a second Start is refused and leaves the running device untouched");

	Expect(Detail::W1aWaitUntil(1000u, [Audio]()
			{ return Audio->GetDeviceStats().OutputFramesRendered > 0u; }),
		"Wave1AAudio: HARD: the render thread produced frames with the host pumping NOTHING");
	const Maho::FAudioDeviceStats Running = Audio->GetDeviceStats();
	Expect(Running.bDeviceRunning && Running.CallbackCount > 0u
			&& Running.OutputFramesRendered >= 512u,
		"Wave1AAudio: a whole block reached the sink (>= 512 frames through the ring)");
	Expect(Running.UnderrunCount == 0u,
		"Wave1AAudio: HARD: the render-ahead ring never starved (UnderrunCount == 0)");

	// -- stop is bounded, idempotent, and keeps the counters as diagnostics ------------------------
	const std::chrono::steady_clock::time_point StopStart = std::chrono::steady_clock::now();
	Audio->StopAudioDevice();
	const double StopMs = Detail::W1aMillisecondsSince(StopStart);
	Expect(StopMs < 100.0,
		"Wave1AAudio: HARD: StopAudioDevice joined the render thread in < 100 ms");
	const Maho::FAudioDeviceStats Stopped = Audio->GetDeviceStats();
	Expect(!Stopped.bDeviceRunning && Stopped.ActiveBackendType == Maho::EAudioDeviceBackendType::None,
		"Wave1AAudio: a stopped device reports no backend and no running state");
	Expect(Stopped.OutputFramesRendered >= Running.OutputFramesRendered,
		"Wave1AAudio: the delivered-frame counter survives the stop (it is the session's record)");
	Audio->StopAudioDevice();
	Expect(!Audio->IsAudioDeviceRunning(),
		"Wave1AAudio: StopAudioDevice is idempotent (a second call is a no-op)");

	// -- a degenerate configuration is CLAMPED, never refused -------------------------------------
	Maho::FAudioDeviceConfig Degenerate = Detail::W1aDeviceConfig(
		Maho::EAudioDeviceBackendType::NullSilent, 0u, 0u);
	Degenerate.SampleRate = 0u;
	Expect(Audio->StartAudioDevice(Degenerate),
		"Wave1AAudio: HARD: a degenerate config is clamped into a runnable one, not rejected");
	Expect(Audio->IsAudioDeviceRunning()
			&& Detail::W1aWaitUntil(1000u, [Audio]()
				{ return Audio->GetDeviceStats().OutputFramesRendered > 0u; }),
		"Wave1AAudio: the clamped device runs and renders");
	Audio->StopAudioDevice();
	Expect(!Audio->IsAudioDeviceRunning(), "Wave1AAudio: the clamped device stopped cleanly");

	// -- and the module still uninstalls with no thread behind it ---------------------------------
	Expect(Detail::W1aUninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Wave1AAudio: the module uninstalled cleanly after two device sessions (zero orphan threads)");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 2) WASAPI: a real endpoint when the machine has one, the documented fallback when it does not
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestWave1AAudioDeviceWasapiOrSafeFallback()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	Expect(Detail::W1aInstallOne(Modules, "Audio"),
		"Wave1AAudio: Audio.dll installed for the WASAPI gate");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	Expect(Audio != nullptr, "Wave1AAudio: GetAudioService() resolved for the WASAPI gate");
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Detail::W1aRegisterProbeClips(*Audio),
		"Wave1AAudio: the sine and noise probe clips were synthesised");
	Audio->SetConcurrencyRule(Maho::EAudioBusType::SFX,
		Maho::FAudioConcurrencyDesc{ Maho::EAudioConcurrencyRuleType::StopOldest, 16u });
	Expect(Audio->GetConcurrencyRule(Maho::EAudioBusType::SFX).MaxVoices == 16u,
		"Wave1AAudio: (setup) the SFX budget accepts 16 voices");

	Maho::FAudioListenerState Listener;
	Listener.Position = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Listener.Forward  = Maho::FVec3{ 0.0f, 0.0f, -1.0f };
	Listener.Right    = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
	Listener.Up       = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Audio->SetListenerState(Listener);

	// -- the request always yields a RUNNING backend ----------------------------------------------
	const Maho::FAudioDeviceConfig Config = Detail::W1aDeviceConfig(
		Maho::EAudioDeviceBackendType::Wasapi, 480u, 8192u);
	Expect(Audio->StartAudioDevice(Config),
		"Wave1AAudio: HARD: a Wasapi request starts a backend on THIS machine (device or safe fallback)");
	const Maho::FAudioDeviceStats Started = Audio->GetDeviceStats();
	Expect(Started.bDeviceRunning && Started.ActiveBackendType != Maho::EAudioDeviceBackendType::None,
		"Wave1AAudio: a running device reports a concrete backend, never None");
	Expect(Started.ActiveBackendType == Maho::EAudioDeviceBackendType::Wasapi
			|| Started.ActiveBackendType == Maho::EAudioDeviceBackendType::NullSilent,
		"Wave1AAudio: the active backend is exactly Wasapi (real endpoint) or NullSilent (fallback)");
	std::printf("[W1A.2] WASAPI request resolved to: %s\n",
		Started.ActiveBackendType == Maho::EAudioDeviceBackendType::Wasapi
			? "WASAPI shared-mode endpoint (real hardware)"
			: "NullSilent pump (safe fallback: no usable endpoint on this machine)");
	std::fflush(stdout);

	// -- play through the device and check the counters --------------------------------------------
	Maho::FAudioPlayDesc Play;
	Play.BusType     = Maho::EAudioBusType::SFX;
	Play.Volume      = 0.8f;
	Play.bLooping    = true;
	Play.Position    = Maho::FVec3{ 1.5f, 0.0f, -2.0f };
	Play.Attenuation = Maho::FAudioAttenuationDesc{ 1.0f, 40.0f, 1.0f };
	const Maho::FAudioVoiceHandle DeviceVoice = Audio->Play3D(Detail::KProbeClipId, Play);
	Expect(DeviceVoice.IsValid(),
		"Wave1AAudio: a 3D voice started while the device thread owns the mixer");
	Audio->SetBusGain(Maho::EAudioBusType::SFX, 0.9f);

	Expect(Detail::W1aWaitUntil(1500u, [Audio]()
			{ return Audio->GetDeviceStats().OutputFramesRendered > 0u; }),
		"Wave1AAudio: HARD: the device sink received frames while the host did nothing");
	std::this_thread::sleep_for(std::chrono::milliseconds(60));
	const Maho::FAudioDeviceStats AfterPlay = Audio->GetDeviceStats();
	Expect(AfterPlay.OutputFramesRendered > 0u && AfterPlay.CallbackCount > 0u,
		"Wave1AAudio: the render callback count and the delivered-frame count both advanced");
	// `GetStats()` is the MIXER's telemetry for the last block it mixed -- which the audio thread rendered.
	// Non-zero peak therefore proves real PCM (not silence) reached the device stream.
	const Maho::FAudioMixStats DeviceMix = Audio->GetStats();
	Expect(DeviceMix.NumFramesMixed == Config.BufferFrames,
		"Wave1AAudio: HARD: the audio thread mixes exactly BufferFrames per callback");
	Expect(DeviceMix.PeakLeft > 0.0f || DeviceMix.PeakRight > 0.0f,
		"Wave1AAudio: HARD: the render thread mixed REAL non-silent PCM into the device stream");
	Expect(AfterPlay.UnderrunCount == 0u,
		"Wave1AAudio: HARD: no underrun while a real device (or its fallback) consumed the ring");
	Expect(Audio->GetBusGain(Maho::EAudioBusType::SFX) < 1.0f,
		"Wave1AAudio: a parameter submitted during device playback is visible to the caller at once");
	Expect(Audio->GetVoiceGain(DeviceVoice) >= 0.0f,
		"Wave1AAudio: the live voice reports a finite gain while the audio thread renders it");
	Expect(Audio->StopVoice(DeviceVoice),
		"Wave1AAudio: the voice stopped from the main thread during device playback");

	// -- bounded stop ------------------------------------------------------------------------------
	const std::chrono::steady_clock::time_point StopStart = std::chrono::steady_clock::now();
	Audio->StopAudioDevice();
	const double StopMs = Detail::W1aMillisecondsSince(StopStart);
	Expect(StopMs < 100.0,
		"Wave1AAudio: HARD: the WASAPI/fallback backend stopped and joined in < 100 ms");
	std::printf("[W1A.2] device stop latency: %.3f ms (contract: < 100 ms)\n", StopMs);
	std::fflush(stdout);
	Expect(!Audio->IsAudioDeviceRunning()
			&& Audio->GetDeviceStats().ActiveBackendType == Maho::EAudioDeviceBackendType::None,
		"Wave1AAudio: the WASAPI session left no running backend behind");

	// -- the offline path is untouched by the session ----------------------------------------------
	Detail::FW1aStereoBlock Block(Detail::KProbeFrames);
	(void)Audio->Play2D(Detail::KProbeClipId, Maho::EAudioBusType::SFX, 0.8f, true, 1.0f);
	Audio->MixBlock(Block.Data(), Block.Frames(), Detail::KProbeSeconds, nullptr, nullptr);
	Expect(Block.ChannelEnergy(0u) > 0.0 && Block.ChannelEnergy(1u) > 0.0,
		"Wave1AAudio: HARD: the offline MixBlock still renders real PCM after a device session");
	Audio->StopAll();

	Expect(Detail::W1aUninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Wave1AAudio: the module uninstalled cleanly after the WASAPI gate");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The deadlock / starvation gate: a command storm AND a 100 ms main-thread stall at the same time
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestWave1AAudioDeviceCommandStormAndStall()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	Expect(Detail::W1aInstallOne(Modules, "Audio"),
		"Wave1AAudio: Audio.dll installed for the command-storm gate");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	Expect(Audio != nullptr, "Wave1AAudio: GetAudioService() resolved for the command-storm gate");
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Detail::W1aRegisterProbeClips(*Audio),
		"Wave1AAudio: the probe clips were synthesised for the storm");
	Audio->SetConcurrencyRule(Maho::EAudioBusType::SFX,
		Maho::FAudioConcurrencyDesc{ Maho::EAudioConcurrencyRuleType::StopOldest, 16u });
	Expect(Audio->GetConcurrencyRule(Maho::EAudioBusType::SFX).MaxVoices == 16u,
		"Wave1AAudio: (setup) the SFX budget accepts 16 voices");

	Expect(Audio->StartAudioDevice(Detail::W1aDeviceConfig(
			Maho::EAudioDeviceBackendType::NullSilent, 512u, 4096u)),
		"Wave1AAudio: the NullSilent pump started for the storm");

	// -- the storm: 2000 rounds of Play3D / SetListener / Stop / bus automation on the MAIN thread ----
	std::uint32_t                Plays     = 0u;
	std::uint32_t                Stops     = 0u;
	std::uint32_t                StopAlls  = 0u;
	Maho::FAudioVoiceHandle      PreviousVoice{};
	for (std::uint32_t Iteration = 0u; Iteration < 2000u; ++Iteration)
	{
		// A moving listener, exactly the 60 Hz..1 kHz traffic a camera rig generates.
		const float Angle = static_cast<float>(Iteration) * 0.017f;
		Maho::FAudioListenerState MovingListener;
		MovingListener.Position = Maho::FVec3{
			std::cos(Angle) * 4.0f, 1.5f, std::sin(Angle) * 4.0f };
		MovingListener.Forward = Maho::FVec3{ -std::cos(Angle), 0.0f, -std::sin(Angle) };
		MovingListener.Right   = Maho::FVec3{ std::sin(Angle), 0.0f, -std::cos(Angle) };
		MovingListener.Up      = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		Audio->SetListenerState(MovingListener);

		// Bus automation at the same rate (gain ramps AND a mute toggle).
		Audio->SetBusGain(Maho::EAudioBusType::SFX,
			(Iteration % 2u) == 0u ? 0.9f : 0.35f);
		Audio->SetBusMuted(Maho::EAudioBusType::Ambience, (Iteration % 3u) == 0u);

		// Play / stop churn: the object plane is synchronous and must stay bounded under this load.
		if ((Iteration % 4u) == 0u)
		{
			Maho::FAudioPlayDesc Play;
			Play.BusType     = Maho::EAudioBusType::SFX;
			Play.Volume      = 0.7f;
			Play.bLooping    = false;
			Play.Position    = Maho::FVec3{
				static_cast<float>(Iteration % 17u) - 8.0f, 0.0f, -3.0f };
			Play.Attenuation = Maho::FAudioAttenuationDesc{ 1.0f, 30.0f, 1.0f };
			const Maho::FAudioVoiceHandle Voice = Audio->Play3D(Detail::KProbeClipId, Play);
			if (Voice.IsValid())
			{
				++Plays;
			}
			if (PreviousVoice.IsValid() && Audio->StopVoice(PreviousVoice))
			{
				++Stops;
			}
			PreviousVoice = Voice;
		}
		// Ducking churn (posted through the same lock-free command queue).
		if ((Iteration % 17u) == 0u)
		{
			Maho::FAudioDuckingDesc Ducking;
			Ducking.TriggerBusType = Maho::EAudioBusType::Voice;
			Ducking.TargetBusType  = Maho::EAudioBusType::Music;
			Ducking.DuckGain       = 0.35f;
			Ducking.AttackSeconds  = 0.05f;
			Ducking.ReleaseSeconds = 0.25f;
			Audio->SetDucking(Ducking);
		}
		if ((Iteration % 29u) == 0u)
		{
			Audio->ClearDucking();
		}
		if ((Iteration % 61u) == 0u)
		{
			Audio->StopAll();
			PreviousVoice = Maho::FAudioVoiceHandle{};
			++StopAlls;
		}
		// A lock-free read of the effective gain, i.e. the query a HUD does every frame.
		(void)Audio->GetBusEffectiveGain(Maho::EAudioBusType::Music);
	}
	Expect(Plays >= 400u && Stops >= 300u && StopAlls >= 30u,
		"Wave1AAudio: HARD: the storm really issued hundreds of Play/Stop/StopAll calls");
	Expect(Audio->IsAudioDeviceRunning(),
		"Wave1AAudio: HARD: the audio thread survived 2000 rounds of concurrent main-thread commands");

	// -- the stall: the main thread lies down for 100 ms --------------------------------------------
	const Maho::FAudioDeviceStats BeforeStall = Audio->GetDeviceStats();
	const std::chrono::steady_clock::time_point StallStart = std::chrono::steady_clock::now();
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	const double StallMs = Detail::W1aMillisecondsSince(StallStart);
	const Maho::FAudioDeviceStats AfterStall = Audio->GetDeviceStats();
	Expect(StallMs >= 90.0, "Wave1AAudio: (setup) the main thread really was blocked for ~100 ms");
	Expect(AfterStall.OutputFramesRendered > BeforeStall.OutputFramesRendered
			&& AfterStall.OutputFramesRendered - BeforeStall.OutputFramesRendered >= 2000u,
		"Wave1AAudio: HARD: the audio thread kept rendering during a 100 ms main-thread stall");
	Expect(AfterStall.CallbackCount > BeforeStall.CallbackCount,
		"Wave1AAudio: the render callback ran independently of the blocked main thread");
	Expect(AfterStall.UnderrunCount == 0u,
		"Wave1AAudio: HARD: no underrun across the whole storm AND the 100 ms stall");
	Expect(Audio->IsAudioDeviceRunning(),
		"Wave1AAudio: the device is still running after the stall (nothing deadlocked)");
	Expect(AfterStall.CommandsProcessed > 0u,
		"Wave1AAudio: HARD: the lock-free command queue was consumed by the render thread");
	Expect(AfterStall.CommandsProcessed <= 2000u * 4u,
		"Wave1AAudio: no command was invented (processed <= the number actually posted)");

	// -- the object plane still works after the storm ----------------------------------------------
	const Maho::FAudioVoiceHandle AfterStorm = Audio->Play2D(
		Detail::KProbeClipId, Maho::EAudioBusType::SFX, 1.0f, true, 1.0f);
	Expect(AfterStorm.IsValid() && Audio->StopVoice(AfterStorm),
		"Wave1AAudio: play/stop still works after 2000 rounds of concurrent traffic");

	// -- bounded, clean stop -----------------------------------------------------------------------
	const std::chrono::steady_clock::time_point StopStart = std::chrono::steady_clock::now();
	Audio->StopAudioDevice();
	const double StopMs = Detail::W1aMillisecondsSince(StopStart);
	Expect(StopMs < 100.0,
		"Wave1AAudio: HARD: the storm-loaded device stopped and joined in < 100 ms");
	Expect(!Audio->IsAudioDeviceRunning()
			&& Audio->GetDeviceStats().ActiveBackendType == Maho::EAudioDeviceBackendType::None,
		"Wave1AAudio: the storm-loaded device reports no backend after the stop");

	// -- and the offline mixer is intact ------------------------------------------------------------
	Audio->SetBusGain(Maho::EAudioBusType::SFX, 1.0f);
	Audio->SetBusMuted(Maho::EAudioBusType::Ambience, false);
	Detail::FW1aStereoBlock Block(Detail::KProbeFrames);
	(void)Audio->Play2D(Detail::KProbeClipId, Maho::EAudioBusType::SFX, 0.8f, true, 1.0f);
	Audio->MixBlock(Block.Data(), Block.Frames(), Detail::KProbeSeconds, nullptr, nullptr);
	Expect(Block.Peak() > 0.05f,
		"Wave1AAudio: HARD: the offline mixer still produces audible PCM after the storm");
	Audio->StopAll();

	Expect(Detail::W1aUninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Wave1AAudio: the module uninstalled cleanly after the storm gate");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Shutdown() with a live device: the join must happen BEFORE the mixer lock is taken
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestWave1AAudioDeviceShutdownJoin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	Expect(Detail::W1aInstallOne(Modules, "Audio"),
		"Wave1AAudio: Audio.dll installed for the Shutdown-join gate");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	Expect(Audio != nullptr, "Wave1AAudio: GetAudioService() resolved for the Shutdown-join gate");
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Detail::W1aRegisterProbeClips(*Audio),
		"Wave1AAudio: the probe clips were synthesised for the Shutdown-join gate");
	Expect(Audio->StartAudioDevice(Detail::W1aDeviceConfig(
			Maho::EAudioDeviceBackendType::NullSilent, 256u, 2048u)),
		"Wave1AAudio: a device runs before Shutdown");
	Expect(Audio->Play2D(Detail::KProbeClipId, Maho::EAudioBusType::SFX, 0.9f, true, 1.0f).IsValid(),
		"Wave1AAudio: a voice is live on the render thread when Shutdown begins");
	Expect(Detail::W1aWaitUntil(1000u, [Audio]()
			{ return Audio->GetDeviceStats().OutputFramesRendered > 0u; }),
		"Wave1AAudio: the render thread delivered frames before Shutdown");

	const std::chrono::steady_clock::time_point ShutdownStart = std::chrono::steady_clock::now();
	Audio->Shutdown();
	const double ShutdownMs = Detail::W1aMillisecondsSince(ShutdownStart);
	Expect(ShutdownMs < 200.0,
		"Wave1AAudio: HARD: Shutdown() with a live device joined the render thread without hanging");
	Expect(!Audio->IsAudioDeviceRunning()
			&& Audio->GetDeviceStats().ActiveBackendType == Maho::EAudioDeviceBackendType::None,
		"Wave1AAudio: Shutdown left no running device behind");
	Expect(!Audio->IsStarted() && Audio->GetClipCount() == 0u && Audio->GetActiveVoiceCount() == 0u,
		"Wave1AAudio: Shutdown cleared the mixer as it always did");

	// -- and everything can come back up, which is only possible if the thread was really joined ----
	Expect(Audio->Startup(), "Wave1AAudio: the module restarted after a device-backed Shutdown");
	Expect(Audio->StartAudioDevice(Detail::W1aDeviceConfig(
			Maho::EAudioDeviceBackendType::NullSilent, 512u, 4096u)),
		"Wave1AAudio: HARD: a device started again (the previous render thread was joined, not leaked)");
	Expect(Detail::W1aWaitUntil(1000u, [Audio]()
			{ return Audio->GetDeviceStats().OutputFramesRendered > 0u; }),
		"Wave1AAudio: the restarted device renders");
	Audio->StopAudioDevice();
	Expect(!Audio->IsAudioDeviceRunning(), "Wave1AAudio: the restarted device stopped cleanly");

	Expect(Detail::W1aUninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Wave1AAudio: the module uninstalled cleanly after the Shutdown-join gate");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The offline determinism red line: a device session must leave NO residue in `MixBlock`
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestWave1AAudioDeviceOfflineDeterminism()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	Expect(Detail::W1aInstallOne(Modules, "Audio"),
		"Wave1AAudio: Audio.dll installed for the offline-determinism gate");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	Expect(Audio != nullptr,
		"Wave1AAudio: GetAudioService() resolved for the offline-determinism gate");
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// Renders one identical probe: a fixed clip, a fixed voice, a fixed block. Anything that differs
	// between two of these calls is a state leak from the previous phase.
	const auto RenderProbe = [Audio](Detail::FW1aStereoBlock& Block)
	{
		Audio->StopAll();
		(void)Audio->Play2D(Detail::KProbeClipId, Maho::EAudioBusType::SFX, 0.75f, false, 1.0f);
		Audio->MixBlock(Block.Data(), Block.Frames(), Detail::KProbeSeconds, nullptr, nullptr);
	};

	// -- baseline: no device has ever run in this process -----------------------------------------
	Expect(!Audio->IsAudioDeviceRunning(),
		"Wave1AAudio: the determinism baseline runs with no device thread at all");
	Expect(Detail::W1aRegisterProbeClips(*Audio), "Wave1AAudio: the probe clips were synthesised");
	Detail::FW1aStereoBlock BaselineFirst(Detail::KProbeFrames);
	Detail::FW1aStereoBlock BaselineSecond(Detail::KProbeFrames);
	RenderProbe(BaselineFirst);
	RenderProbe(BaselineSecond);
	Expect(BaselineFirst.Peak() > 0.05f,
		"Wave1AAudio: the determinism probe is audibly non-silent (an all-zero comparison would prove "
		"nothing)");
	Expect(Detail::W1aSameBytes(BaselineFirst.Data(), BaselineSecond.Data(),
			BaselineFirst.FloatCount() * sizeof(float)),
		"Wave1AAudio: HARD: the offline MixBlock is BYTE-IDENTICAL on replay (unchanged determinism)");

	// -- a full device session in between, with real traffic --------------------------------------
	Expect(Audio->StartAudioDevice(Detail::W1aDeviceConfig(
			Maho::EAudioDeviceBackendType::NullSilent, 512u, 4096u)),
		"Wave1AAudio: a device session runs between the two determinism probes");
	Maho::FAudioListenerState MovedListener;
	MovedListener.Position = Maho::FVec3{ 9.0f, 2.0f, -4.0f };
	MovedListener.Forward  = Maho::FVec3{ 0.0f, 0.0f, -1.0f };
	MovedListener.Right    = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
	MovedListener.Up       = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Audio->SetListenerState(MovedListener);
	Audio->SetBusGain(Maho::EAudioBusType::SFX, 0.2f);
	Audio->SetBusMuted(Maho::EAudioBusType::Music, true);
	Maho::FAudioPlayDesc DevicePlay;
	DevicePlay.BusType     = Maho::EAudioBusType::SFX;
	DevicePlay.Volume      = 0.6f;
	DevicePlay.bLooping    = true;
	DevicePlay.Position    = Maho::FVec3{ 3.0f, 0.0f, -1.0f };
	DevicePlay.Attenuation = Maho::FAudioAttenuationDesc{ 1.0f, 20.0f, 1.0f };
	(void)Audio->Play3D(Detail::KProbeClipId, DevicePlay);
	(void)Audio->PlaySurface3D(0u, Maho::FVec3{ 0.0f, 0.0f, -2.0f });
	std::this_thread::sleep_for(std::chrono::milliseconds(40));
	Expect(Audio->GetDeviceStats().OutputFramesRendered > 0u,
		"Wave1AAudio: the session really rendered through the device thread");
	Audio->StopAudioDevice();
	Expect(!Audio->IsAudioDeviceRunning(),
		"Wave1AAudio: the determinism session stopped its device before the second probe");

	// -- after: Clear() + the same probe must reproduce the pre-device bytes exactly ---------------
	Audio->Clear();
	Maho::FAudioListenerState DefaultListener;
	Audio->SetListenerState(DefaultListener);
	Expect(Detail::W1aRegisterProbeClips(*Audio),
		"Wave1AAudio: the probe clips were re-registered after Clear()");
	Detail::FW1aStereoBlock AfterFirst(Detail::KProbeFrames);
	Detail::FW1aStereoBlock AfterSecond(Detail::KProbeFrames);
	RenderProbe(AfterFirst);
	RenderProbe(AfterSecond);
	Expect(Detail::W1aSameBytes(AfterFirst.Data(), AfterSecond.Data(),
			AfterFirst.FloatCount() * sizeof(float)),
		"Wave1AAudio: HARD: determinism is intact after a device session (two replays are equal)");
	Expect(AfterFirst.FloatCount() == BaselineFirst.FloatCount()
			&& Detail::W1aSameBytes(AfterFirst.Data(), BaselineFirst.Data(),
				BaselineFirst.FloatCount() * sizeof(float)),
		"Wave1AAudio: HARD: a device session leaves NO residue -- the offline mix is byte-identical "
		"before and after it");
	Expect(Detail::W1aNear(Audio->GetBusGain(Maho::EAudioBusType::SFX), 1.0f, 1.0e-6f)
			&& !Audio->IsBusMuted(Maho::EAudioBusType::Music),
		"Wave1AAudio: Clear() restored the parameter plane the device session had changed");
	Audio->StopAll();

	Expect(Detail::W1aUninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Wave1AAudio: the module uninstalled cleanly after the determinism gate");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point -- `Main.cpp` calls this once, after `RunGameplayS2S4Tests()`.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void RunWave1AAudioDeviceTests()
{
	std::printf("[W1A.2] audio device backend acceptance suite starting (previous checks=%d "
				"failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);

	TestWave1AAudioDeviceLifecycle();
	TestWave1AAudioDeviceWasapiOrSafeFallback();
	TestWave1AAudioDeviceCommandStormAndStall();
	TestWave1AAudioDeviceShutdownJoin();
	TestWave1AAudioDeviceOfflineDeterminism();

	std::printf("[W1A.2] audio device backend acceptance suite finished (checks=%d failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave1AAudio
