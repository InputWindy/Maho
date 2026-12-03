/// @file
/// @brief `PCGAudio.dll` lifecycle: the module registration, `Initialize` / `Shutdown`, the optional
///        `waveOut` device thread, and the graceful silent fallback when no device can be opened.
///
/// The rule this file exists to enforce: **a missing, busy or broken audio device is never an error.**
/// `StartDevice` answers `false`, `Initialize` flips `bSilentMode`, and every other entry point keeps
/// working exactly as it does on a machine with a sound card -- which is what lets the sandbox assert on
/// the mixer's real output in CI.
#include "PCGAudioInternal.h"

#include <Log/ILog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::PCGAudio
{

using namespace Maho::PCGAudio::Detail;

FPCGAudioService::~FPCGAudioService()
{
	// A module that is destroyed without an explicit Shutdown (a crashed host, an early unload) must not
	// leak the device thread: joining here is the last line of defence.
	Shutdown();
}

bool FPCGAudioService::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetPCGAudioService() != nullptr)
	{
		MAHO_LOG_ERROR("PCGAudio", "an IPCGAudioService is already registered; refusing a second one");
		return false;
	}
	if (!Context.Services.Register<Maho::IPCGAudioService>(this))
	{
		MAHO_LOG_ERROR("PCGAudio", "the IPCGAudioService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("PCGAudio", "procedural audio service installed (synthesis + software mixer)");
	return true;
}

void FPCGAudioService::Shutdown(Maho::FModuleContext& Context)
{
	Shutdown();
	(void)Context.Services.Unregister<Maho::IPCGAudioService>(this);
}

bool FPCGAudioService::Initialize(bool bRequestedSilent, std::uint32_t SampleRate)
{
	if (bInitialized.load(std::memory_order_acquire))
	{
		return true;
	}

	const std::uint32_t Rate = std::min(std::max(SampleRate, 8000u), 192000u);
	OutputSampleRate.store(Rate, std::memory_order_relaxed);

	{
		std::lock_guard<std::mutex> Guard(Mutex);
		Voices.assign(KMaxVoices, FVoice{});
		for (std::uint32_t& Generation : Generations)
		{
			Generation = 0u;
		}
		ClipCache.clear();
		PlayCounter = 0;
		ListenerPosition = FVec3{ 0.0f, 0.0f, 0.0f };
		ListenerForward = FVec3{ 0.0f, 0.0f, -1.0f };
		ListenerUp = FVec3{ 0.0f, 1.0f, 0.0f };
		ListenerRight = FVec3{ 1.0f, 0.0f, 0.0f };
		Reverb.Reset(Rate);
		InteriorLeft = FOnePole{};
		InteriorRight = FOnePole{};
	}

	MasterVolume.store(1.0f, std::memory_order_relaxed);
	InteriorBlend.store(0.0f, std::memory_order_relaxed);
	CombatIntensity.store(0.0f, std::memory_order_relaxed);

	bSilentMode.store(true, std::memory_order_relaxed);
	if (!bRequestedSilent && StartDevice())
	{
		bSilentMode.store(false, std::memory_order_relaxed);
	}
	// Either no device was requested, or no device exists: both end in the fully functional silent mode.
	if (bSilentMode.load(std::memory_order_relaxed))
	{
		MAHO_LOG_INFO("PCGAudio", "running in silent mode (software mixing, no hardware output)");
	}

	bInitialized.store(true, std::memory_order_release);
	return true;
}

void FPCGAudioService::Shutdown()
{
	StopDevice();

	std::lock_guard<std::mutex> Guard(Mutex);
	for (FVoice& Voice : Voices)
	{
		Voice.bActive = false;
		Voice.Clip.reset();
	}
	ClipCache.clear();
	Voices.clear();

	bInitialized.store(false, std::memory_order_release);
	bSilentMode.store(true, std::memory_order_relaxed);
}

bool FPCGAudioService::IsInitialized() const noexcept
{
	return bInitialized.load(std::memory_order_acquire);
}

bool FPCGAudioService::IsSilentMode() const noexcept
{
	return bSilentMode.load(std::memory_order_relaxed);
}

bool FPCGAudioService::StartDevice()
{
	DeviceHandle = Device::Open(OutputSampleRate.load(std::memory_order_relaxed), KFramesPerBuffer,
		KDeviceBufferCount);
	if (DeviceHandle == nullptr)
	{
		return false;
	}
	bThreadRunning.store(true, std::memory_order_release);
	try
	{
		MixThread = std::thread(&FPCGAudioService::DeviceThreadMain, this);
	}
	catch (...)
	{
		// A thread that cannot be created is another "no device" case, never a crash.
		bThreadRunning.store(false, std::memory_order_release);
		Device::Close(DeviceHandle);
		DeviceHandle = nullptr;
		return false;
	}
	return true;
}

void FPCGAudioService::StopDevice()
{
	bThreadRunning.store(false, std::memory_order_release);
	if (MixThread.joinable())
	{
		MixThread.join();
	}
	if (DeviceHandle != nullptr)
	{
		Device::Close(DeviceHandle);
		DeviceHandle = nullptr;
	}
}

void FPCGAudioService::DeviceThreadMain(FPCGAudioService* Self)
{
	if (Self == nullptr)
	{
		return;
	}
	std::vector<float> FloatBuffer(static_cast<std::size_t>(KFramesPerBuffer) * 2u, 0.0f);
	std::vector<std::int16_t> PcmBuffer(static_cast<std::size_t>(KFramesPerBuffer) * 2u, 0);

	while (Self->bThreadRunning.load(std::memory_order_acquire))
	{
		{
			std::lock_guard<std::mutex> Guard(Self->Mutex);
			Self->MixInternal(FloatBuffer.data(), KFramesPerBuffer);
		}

		for (std::size_t Index = 0; Index < FloatBuffer.size(); ++Index)
		{
			const float Sample = Clamp(FloatBuffer[Index], -1.0f, 1.0f);
			PcmBuffer[Index] = static_cast<std::int16_t>(std::lround(Sample * 32767.0f));
		}

		if (!Device::Write(Self->DeviceHandle, PcmBuffer.data(), KFramesPerBuffer))
		{
			// The device disappeared mid-run (an unplugged USB headset, an RDP session ending): degrade
			// to silent mode instead of spinning on a dead handle.
			Self->bSilentMode.store(true, std::memory_order_relaxed);
			Self->bThreadRunning.store(false, std::memory_order_release);
			break;
		}
	}
}

} // namespace Maho::PCGAudio

// No runtime dependency: the service needs neither Log, nor Platform, nor RHI, so it installs FIRST in
// any batch (the log macros are null-service safe).
static constexpr const char* KPCGAudioDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(Maho::PCGAudio::FPCGAudioService, "PCGAudio", KPCGAudioDependencies)