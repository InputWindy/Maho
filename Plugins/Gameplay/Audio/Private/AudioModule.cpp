/// @file
/// @brief Anonymous `Audio.dll`: a deterministic multi-bus software mixer with 3D spatialisation,
///        occlusion low-pass filtering and voice concurrency, behind `IAudioService` -- plus the
///        platform device backend that renders it into a real (or silently discarded) output stream.
///
/// Structure, and the reasons it is shaped this way:
///   - **One pass per block, one state per voice.** Every per-block constant (distance gain, pan,
///     low-pass coefficient, bus gain after ducking) is computed once before the sample loop, so the
///     inner loop is a multiply-accumulate instead of a branch farm. That is also what makes the
///     output a function of `(voice state, clip bytes, block arguments)` only.
///   - **Clips are shared, not pointed at.** A voice holds a `shared_ptr` to its clip, so replacing or
///     unregistering a clip while it plays cannot leave a voice reading freed memory -- it keeps
///     playing the bytes it started with, which is the only defensible behaviour for a hot-reload.
///   - **The mixer owns no thread and no device until it is asked to.** `MixBlock` fills a caller buffer
///     and returns; `StartAudioDevice` is the only entry point that creates the audio render thread.
///   - **Deterministic noise.** The built-in noise synthesiser is a SplitMix32 stream, not `rand()`.
///     Same seed, same bytes, on every run and every machine.
///
/// The device half, and why each piece exists:
///   - **`TSpscQueue` (command plane).** The main thread posts parameter changes (listener pose, bus
///     gain/mute, ducking) and never waits for the audio callback: one relaxed store plus one release
///     store, no lock, no allocation. The audio thread applies them at a block boundary, in order.
///     A full queue degrades to a direct, lock-protected apply -- correct, just not ordered -- so a
///     command is never silently lost.
///   - **`FAudioPcmRing` (sample plane).** The render thread produces whole blocks into the ring and the
///     device consumer drains them, so a preempted render cannot half-fill a device buffer. `Underrun`
///     is counted exactly when the consumer cannot be served, which is why a test can assert it is 0.
///   - **The audio thread never holds the mixer lock while it waits.** It takes the exclusive mixer lock
///     for "apply queued commands + render one block" and releases it BEFORE touching the device, so no
///     lock-order cycle with `StopAudioDevice`'s join is possible. That is the deadlock-freedom argument,
///     and it is structural: the sleep/wait/join sites are all outside the locked region.
///   - **WASAPI is loaded, never imported.** `ole32.dll` is resolved with `LoadLibraryW` +
///     `GetProcAddress`, and the COM interfaces are declared locally (identical vtable order and IIDs to
///     the SDK's), so `Audio.dll`'s import table gains nothing and a headless box without a sound card
///     falls back to `NullSilent` instead of failing to start.
#include <Audio/IAudio.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include "AudioDsp.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

using Maho::EAudioBusType;
using Maho::FAudioConcurrencyDesc;
using Maho::EAudioConcurrencyRuleType;
using Maho::FAudioDuckingDesc;
using Maho::FAudioAttenuationDesc;
using Maho::FAudioDuckingDesc;
using Maho::FAudioListenerState;
using Maho::FAudioMixStats;
using Maho::FAudioOcclusionFn;
using Maho::FAudioPlayDesc;
using Maho::FAudioVoiceHandle;
using Maho::FVec3;
using Maho::FAudioDeviceConfig;
using Maho::FAudioDeviceStats;
using Maho::EAudioDeviceBackendType;
using Maho::EAudioSpatializeModeType;
using Maho::EAudioEffectType;
using Maho::EAudioVoiceStateType;
using Maho::FAudioBinauralDesc;
using Maho::FAudioEffectDesc;
using Maho::FAudioEffectStats;
using Maho::FAudioCompressedClipStats;

namespace AudioDsp = Maho::AudioDsp;

/// @brief Lowest and highest clip sample rate the mixer accepts (Hz).
inline constexpr std::uint32_t KMinSampleRate = 1000u;
inline constexpr std::uint32_t KMaxSampleRate = 384000u;
/// @brief Highest channel count a clip may declare (up-mixed/down-mixed to stereo on read).
inline constexpr std::uint32_t KMaxClipChannels = 8u;
/// @brief Hard bound on a single clip's frame count (about 20 minutes at 48 kHz).
inline constexpr std::uint32_t KMaxClipFrames = 48000u * 1200u;
/// @brief Assumed output rate when the host passes a non-positive `Dt`.
inline constexpr float KDefaultOutputRate = 48000.0f;
/// @brief Occlusion is a low-pass: 0 -> fully open, 1 -> this corner frequency.
inline constexpr float KOcclusionOpenCutoffHz = 20000.0f;
inline constexpr float KOcclusionClosedCutoffHz = 500.0f;
/// @brief How much of the level a fully occluded source also loses (0 = none, 1 = silent).
inline constexpr float KOcclusionAttenuation = 0.65f;
/// @brief A bus with more voices than this is clamped; a sanity bound, not a design budget.
inline constexpr std::uint32_t KMaxVoicesPerBus = 4096u;
/// @brief Maximum entries one bus effect chain may hold.
inline constexpr std::uint32_t KMaxEffectsPerBus = 16u;
/// @brief Constant-power pan centre gain (`sqrt(0.5)`).
inline constexpr float KPanCenterGain = 0.70710678f;

// =============================================================================================
// Device backend primitives
// =============================================================================================

/// @brief Legal bounds for a device configuration. Every one is a CLAMP, never a rejection: a host that
///        asks for a 1-frame buffer gets the smallest one that can actually run, not a failure.
inline constexpr std::uint32_t KMinDeviceSampleRate   = 8000u;
inline constexpr std::uint32_t KMaxDeviceSampleRate   = 192000u;
inline constexpr std::uint32_t KMinDeviceBufferFrames = 64u;
inline constexpr std::uint32_t KMaxDeviceBufferFrames = 16384u;
inline constexpr std::uint32_t KMinDeviceRingFrames   = 1024u;
inline constexpr std::uint32_t KMaxDeviceRingFrames   = 1u << 20;
/// @brief Command queue capacity (power of two, frames of slack do not apply: this is a record count).
inline constexpr std::uint32_t KDeviceCommandCapacity = 4096u;
/// @brief How many queued commands one block may drain. Bounded so a flood cannot stretch a callback.
inline constexpr std::uint32_t KMaxCommandsPerBlock = 512u;
/// @brief How long `StartAudioDevice` waits for the backend to report what it actually opened.
inline constexpr std::uint32_t KDeviceBackendResolveTimeoutMs = 2000u;

/// @brief Rounds up to the next power of two (a ring/queue index must be maskable).
[[nodiscard]] inline std::uint32_t RoundUpPowerOfTwo(std::uint32_t Value) noexcept
{
	std::uint32_t Result = 1u;
	while (Result < Value && Result < (1u << 30))
	{
		Result <<= 1u;
	}
	return Result;
}

/// @brief Clamps a caller's device request into a shape that can actually run.
///
/// The ring is forced to hold at least two full blocks: a one-block ring would underrun the first time
/// the render thread lost the CPU for a single tick, which is exactly what this task must not do.
[[nodiscard]] inline Maho::FAudioDeviceConfig SanitizeDeviceConfig(
	const Maho::FAudioDeviceConfig& Config) noexcept
{
	Maho::FAudioDeviceConfig Result = Config;
	Result.SampleRate = std::clamp(Config.SampleRate, KMinDeviceSampleRate, KMaxDeviceSampleRate);
	Result.BufferFrames = std::clamp(Config.BufferFrames, KMinDeviceBufferFrames,
		KMaxDeviceBufferFrames);
	const std::uint32_t MinRing = std::min(2u * Result.BufferFrames, KMaxDeviceRingFrames);
	Result.RingBufferFrames = std::clamp(Config.RingBufferFrames, MinRing, KMaxDeviceRingFrames);
	return Result;
}

/// @brief A fixed-capacity, allocation-free SPSC FIFO of POD records (`std::atomic` head/tail indices).
///
/// One producer (`Push`) and one consumer (`Pop`); the release/acquire pairs publish the payload slot
/// before the index that makes it visible. No CAS is needed because there is exactly one writer per
/// index, which is what makes the main thread's post wait-free.
template <typename TValue>
class TSpscQueue
{
public:
	void Reset(std::uint32_t CapacityPow2)
	{
		const std::uint32_t Capacity = RoundUpPowerOfTwo(std::max(CapacityPow2, 2u));
		Storage.assign(static_cast<std::size_t>(Capacity), TValue{});
		Mask = static_cast<std::uint64_t>(Capacity) - 1u;
		Head.store(0u, std::memory_order_relaxed);
		Tail.store(0u, std::memory_order_relaxed);
	}

	/// @brief Producer side. Returns `false` only when the queue is full (the caller falls back).
	[[nodiscard]] bool Push(const TValue& Value) noexcept
	{
		if (Storage.empty())
		{
			return false;
		}
		const std::uint64_t TailIndex = Tail.load(std::memory_order_relaxed);
		const std::uint64_t HeadIndex = Head.load(std::memory_order_acquire);
		if (TailIndex - HeadIndex >= static_cast<std::uint64_t>(Storage.size()))
		{
			return false;
		}
		Storage[static_cast<std::size_t>(TailIndex & Mask)] = Value;
		Tail.store(TailIndex + 1u, std::memory_order_release);
		return true;
	}

	/// @brief Consumer side. Returns `false` when empty.
	[[nodiscard]] bool Pop(TValue& OutValue) noexcept
	{
		if (Storage.empty())
		{
			return false;
		}
		const std::uint64_t HeadIndex = Head.load(std::memory_order_relaxed);
		const std::uint64_t TailIndex = Tail.load(std::memory_order_acquire);
		if (HeadIndex == TailIndex)
		{
			return false;
		}
		OutValue = Storage[static_cast<std::size_t>(HeadIndex & Mask)];
		Head.store(HeadIndex + 1u, std::memory_order_release);
		return true;
	}

private:
	std::vector<TValue>    Storage;
	std::uint64_t          Mask = 0;
	std::atomic<std::uint64_t> Head{ 0 };
	std::atomic<std::uint64_t> Tail{ 0 };
};

/// @brief The lock-free SPSC ring between the render thread and the device consumer.
///
/// Stored as interleaved stereo floats and indexed in FRAMES, so the ring can never split a left/right
/// pair. `PushFrames` is all-or-nothing and `PopFrames` zero-fills a shortfall (a device buffer is never
/// allowed to contain uninitialised garbage, whatever happens upstream).
class FAudioPcmRing
{
public:
	void Reset(std::uint32_t FrameCapacityPow2)
	{
		CapacityFrames = RoundUpPowerOfTwo(std::max(FrameCapacityPow2, 2u));
		Samples.assign(static_cast<std::size_t>(CapacityFrames) * 2u, 0.0f);
		ReadFrame.store(0u, std::memory_order_relaxed);
		WriteFrame.store(0u, std::memory_order_relaxed);
	}

	[[nodiscard]] std::uint32_t FrameCapacity() const noexcept { return CapacityFrames; }

	[[nodiscard]] std::uint32_t FrameCount() const noexcept
	{
		const std::uint64_t WriteIndex = WriteFrame.load(std::memory_order_acquire);
		const std::uint64_t ReadIndex  = ReadFrame.load(std::memory_order_acquire);
		return static_cast<std::uint32_t>(WriteIndex - ReadIndex);
	}

	/// @brief Producer side. Copies `FrameCount` stereo frames or nothing at all.
	[[nodiscard]] bool PushFrames(const float* Source, std::uint32_t FrameCount) noexcept
	{
		if (Source == nullptr || FrameCount == 0u || FrameCount > CapacityFrames)
		{
			return false;
		}
		const std::uint64_t WriteIndex = WriteFrame.load(std::memory_order_relaxed);
		const std::uint64_t ReadIndex  = ReadFrame.load(std::memory_order_acquire);
		if (static_cast<std::uint32_t>(WriteIndex - ReadIndex) + FrameCount > CapacityFrames)
		{
			return false;
		}
		const std::uint32_t StartFrame = static_cast<std::uint32_t>(WriteIndex)
			& (CapacityFrames - 1u);
		const std::uint32_t FirstRun = std::min(FrameCount, CapacityFrames - StartFrame);
		std::memcpy(&Samples[static_cast<std::size_t>(StartFrame) * 2u], Source,
			static_cast<std::size_t>(FirstRun) * 2u * sizeof(float));
		if (FirstRun < FrameCount)
		{
			std::memcpy(Samples.data(),
				Source + static_cast<std::size_t>(FirstRun) * 2u,
				static_cast<std::size_t>(FrameCount - FirstRun) * 2u * sizeof(float));
		}
		WriteFrame.store(WriteIndex + FrameCount, std::memory_order_release);
		return true;
	}

	/// @brief Consumer side. Always fills `FrameCount` frames; the return value is how many were real.
	[[nodiscard]] std::uint32_t PopFrames(float* Destination, std::uint32_t FrameCount) noexcept
	{
		if (Destination == nullptr || FrameCount == 0u)
		{
			return 0u;
		}
		const std::uint64_t ReadIndex  = ReadFrame.load(std::memory_order_relaxed);
		const std::uint64_t WriteIndex = WriteFrame.load(std::memory_order_acquire);
		const std::uint32_t Available = std::min(FrameCount,
			static_cast<std::uint32_t>(WriteIndex - ReadIndex));

		std::uint32_t Remaining = Available;
		std::uint32_t Cursor = static_cast<std::uint32_t>(ReadIndex) & (CapacityFrames - 1u);
		float*        Out    = Destination;
		while (Remaining > 0u)
		{
			const std::uint32_t Run = std::min(Remaining, CapacityFrames - Cursor);
			std::memcpy(Out, &Samples[static_cast<std::size_t>(Cursor) * 2u],
				static_cast<std::size_t>(Run) * 2u * sizeof(float));
			Out       += static_cast<std::size_t>(Run) * 2u;
			Cursor     = (Cursor + Run) & (CapacityFrames - 1u);
			Remaining -= Run;
		}
		if (Available < FrameCount)
		{
			std::memset(Out, 0,
				static_cast<std::size_t>(FrameCount - Available) * 2u * sizeof(float));
		}
		ReadFrame.store(ReadIndex + Available, std::memory_order_release);
		return Available;
	}

private:
	std::vector<float>       Samples;
	std::uint32_t            CapacityFrames = 0;
	std::atomic<std::uint64_t> WriteFrame{ 0 };
	std::atomic<std::uint64_t> ReadFrame{ 0 };
};

/// @brief One parameter-plane command. A plain POD record: the queue must never allocate.
enum class EAudioDeviceCommandType : std::uint8_t
{
	None = 0,
	Listener,     ///< `SetListenerState` -- the renderer publishes it for the next block
	BusGain,      ///< `SetBusGain` (`BusType` + `Value`)
	BusMute,      ///< `SetBusMuted` (`BusType` + `bFlag`)
	Ducking,      ///< `SetDucking`
	ClearDucking, ///< `ClearDucking`
};

struct FAudioDeviceCommand
{
	EAudioDeviceCommandType Type    = EAudioDeviceCommandType::None;
	EAudioBusType           BusType = EAudioBusType::Master;
	bool                    bFlag   = false;
	float                   Value   = 0.0f;
	FAudioListenerState     Listener{};
	FAudioDuckingDesc       Ducking{};
};

// Forward declaration: the runtime lives after `FAudioModule` (it calls back into it) but the module
// owns it, so the definition order is: primitives -> module -> runtime -> module's device methods.
struct FAudioDeviceRuntime;

#if defined(_WIN32)

// =============================================================================================
// WASAPI: declared here, LOADED at run time.
// =============================================================================================
//
// Why the SDK is not included and the interfaces are re-declared:
//   - The requirement is a pristine static PE import table. `ole32.lib` is therefore never linked -- the
//     four entry points the backend needs are resolved from `ole32.dll` with `LoadLibraryW`, and only
//     `KERNEL32.dll` (already imported by every module) gains anything.
//   - `mmdeviceapi.h` / `audioclient.h` / `ksmedia.h` are pure interface declarations, but they drag in
//     `windows.h`, `objidl.h` and the whole SAL surface for two dozen types this file does not use.
//     Declaring exactly the five vtables below keeps the "zero third-party audio" audit readable: every
//     symbol the backend touches is visible in this file.
//   - The declarations are byte-for-byte equivalent to the SDK's (verified against
//     `Windows Kits\10\Include\10.0.26100.0\um\mmdeviceapi.h` and `Audioclient.h`): same IIDs, same
//     method order, same `__stdcall`. A single mismatched slot would silently corrupt the stack, so the
//     `static_assert`s below pin the sizes that matter.

struct HINSTANCE__; // `HMODULE`'s pointee; identical to the SDK's `DECLARE_HANDLE(HINSTANCE)`.

/// @brief `FARPROC`'s exact type. A function pointer is not a `void*`, and these declarations must match
///        `windows.h` byte-for-byte in case it ever reaches this translation unit.
using FAudioFarProc = std::intptr_t(__stdcall*)();

extern "C" __declspec(dllimport) struct HINSTANCE__* __stdcall LoadLibraryW(
	const wchar_t* ModuleName);
extern "C" __declspec(dllimport) FAudioFarProc __stdcall GetProcAddress(
	struct HINSTANCE__* Module, const char* ProcedureName);
extern "C" __declspec(dllimport) void* __stdcall CreateEventW(
	struct _SECURITY_ATTRIBUTES* Attributes, int bManualReset, int bInitialState, const wchar_t* Name);
extern "C" __declspec(dllimport) int __stdcall SetEvent(void* EventHandle);
extern "C" __declspec(dllimport) unsigned long __stdcall WaitForSingleObject(
	void* Handle, unsigned long Milliseconds);
extern "C" __declspec(dllimport) int __stdcall CloseHandle(void* Handle);

/// @brief `GUID`'s layout (`{unsigned long, unsigned short, unsigned short, unsigned char[8]}`).
struct FAudioComGuid
{
	std::uint32_t Data1 = 0;
	std::uint16_t Data2 = 0;
	std::uint16_t Data3 = 0;
	std::uint8_t  Data4[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
};

/// @brief The enumerator CLSID and the four IIDs this backend uses (values copied from the SDK).
inline constexpr FAudioComGuid KComClassMmDeviceEnumerator{
	0xBCDE0395u, 0xE52Fu, 0x467Cu, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
inline constexpr FAudioComGuid KComInterfaceMmDeviceEnumerator{
	0xA95664D2u, 0x9614u, 0x4F35u, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
inline constexpr FAudioComGuid KComInterfaceAudioClient{
	0x1CB9AD4Cu, 0xDBFAu, 0x4C32u, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
inline constexpr FAudioComGuid KComInterfaceAudioRenderClient{
	0xF294ACFCu, 0x3146u, 0x4483u, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };
/// @brief `KSDATAFORMAT_SUBTYPE_IEEE_FLOAT` (00…03 / 0000 / 0010 / 8000-00AA00389B71).
inline constexpr FAudioComGuid KComSubFormatIeeeFloat{
	0x00000003u, 0x0000u, 0x0010u, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };

/// @brief `@`-constants from `audioclient.h` / `mmdeviceapi.h` / `objbase.h`.
inline constexpr unsigned long KComClassContextAll            = 0x17u;
inline constexpr unsigned long KComInitMultithreaded          = 0x0u;
inline constexpr int           KAudioDataFlowRender           = 0; ///< `eRender`
inline constexpr int           KAudioRoleConsole              = 0; ///< `eConsole`
inline constexpr int           KAudioShareModeShared          = 0; ///< `AUDCLNT_SHAREMODE_SHARED`
inline constexpr unsigned long KAudioStreamFlagEventCallback  = 0x00040000u;
inline constexpr unsigned long KAudioStreamFlagAutoConvert    = 0x80000000u;
inline constexpr unsigned long KAudioStreamFlagSrcQuality     = 0x08000000u;
inline constexpr unsigned long KAudioWaitObject0              = 0u;
inline constexpr std::uint32_t KAudioFormatExtensible         = 0xFFFEu;
inline constexpr std::uint32_t KAudioFormatIeeeFloat          = 0x0003u;

/// @brief `IUnknown`'s three slots, which every interface below inherits.
struct FAudioComUnknown
{
	virtual long __stdcall QueryInterface(const FAudioComGuid& InterfaceId, void** OutInterface) = 0;
	virtual unsigned long __stdcall AddRef() = 0;
	virtual unsigned long __stdcall Release() = 0;
};

/// @brief `IMMDevice` (5 slots).
struct FAudioIMMDevice : public FAudioComUnknown
{
	virtual long __stdcall Activate(const FAudioComGuid& InterfaceId, unsigned long ClassContext,
		void* ActivationParams, void** OutInterface) = 0;
	virtual long __stdcall OpenPropertyStore(unsigned long StorageAccess, void** OutProperties) = 0;
	virtual long __stdcall GetId(wchar_t** OutId) = 0;
	virtual long __stdcall GetState(unsigned long* OutState) = 0;
};

/// @brief `IMMDeviceEnumerator` (8 slots).
struct FAudioIMMDeviceEnumerator : public FAudioComUnknown
{
	virtual long __stdcall EnumAudioEndpoints(int DataFlow, unsigned long StateMask,
		void** OutDevices) = 0;
	virtual long __stdcall GetDefaultAudioEndpoint(int DataFlow, int Role,
		FAudioIMMDevice** OutDevice) = 0;
	virtual long __stdcall GetDevice(const wchar_t* DeviceId, FAudioIMMDevice** OutDevice) = 0;
	virtual long __stdcall RegisterEndpointNotificationCallback(void* Client) = 0;
	virtual long __stdcall UnregisterEndpointNotificationCallback(void* Client) = 0;
};

/// @brief `WAVEFORMATEX` (18 bytes; `mmreg.h` declares it inside `pshpack2.h`, so the packing matters).
#pragma pack(push, 2)
struct FAudioWaveFormat
{
	std::uint16_t FormatTag      = 0;
	std::uint16_t Channels       = 0;
	std::uint32_t SamplesPerSec  = 0;
	std::uint32_t AvgBytesPerSec = 0;
	std::uint16_t BlockAlign     = 0;
	std::uint16_t BitsPerSample  = 0;
	std::uint16_t ExtraSize      = 0;
};

/// @brief `WAVEFORMATEXTENSIBLE` (40 bytes: 18 + 2 + 4 + 16, also inside `pshpack2.h`).
struct FAudioWaveFormatExtensible
{
	FAudioWaveFormat Format{};
	std::uint16_t    ValidBitsPerSample = 0;
	std::uint32_t    ChannelMask        = 0;
	FAudioComGuid    SubFormat{};
};
#pragma pack(pop)

/// @brief `IAudioClient` (15 slots).
struct FAudioIAudioClient : public FAudioComUnknown
{
	virtual long __stdcall Initialize(int ShareMode, unsigned long StreamFlags,
		long long BufferDuration, long long Periodicity, const FAudioWaveFormat* Format,
		const FAudioComGuid* SessionId) = 0;
	virtual long __stdcall GetBufferSize(std::uint32_t* OutBufferFrames) = 0;
	virtual long __stdcall GetStreamLatency(long long* OutLatency) = 0;
	virtual long __stdcall GetCurrentPadding(std::uint32_t* OutPaddingFrames) = 0;
	virtual long __stdcall IsFormatSupported(int ShareMode, const FAudioWaveFormat* Format,
		FAudioWaveFormat** OutClosestMatch) = 0;
	virtual long __stdcall GetMixFormat(FAudioWaveFormat** OutFormat) = 0;
	virtual long __stdcall GetDevicePeriod(long long* OutDefaultPeriod,
		long long* OutMinimumPeriod) = 0;
	virtual long __stdcall Start() = 0;
	virtual long __stdcall Stop() = 0;
	virtual long __stdcall Reset() = 0;
	virtual long __stdcall SetEventHandle(void* EventHandle) = 0;
	virtual long __stdcall GetService(const FAudioComGuid& InterfaceId, void** OutInterface) = 0;
};

/// @brief `IAudioRenderClient` (5 slots).
struct FAudioIAudioRenderClient : public FAudioComUnknown
{
	virtual long __stdcall GetBuffer(std::uint32_t FramesRequested, unsigned char** OutData) = 0;
	virtual long __stdcall ReleaseBuffer(std::uint32_t FramesWritten, unsigned long Flags) = 0;
};

static_assert(sizeof(FAudioComGuid) == 16, "a GUID is 16 bytes; the COM ABI depends on it");
static_assert(sizeof(FAudioWaveFormat) == 18, "WAVEFORMATEX is 18 bytes");
static_assert(sizeof(FAudioWaveFormatExtensible) == 40, "WAVEFORMATEXTENSIBLE is 40 bytes");

/// @brief Resolves one procedure out of a loaded module without an "unsafe cast" warning.
///
/// `GetProcAddress` returns `FARPROC`; converting that to a differently typed function pointer with a
/// cast is exactly what C4191 exists to complain about. Copying the bits is both warning-free and free
/// of the C++ rule that a function-pointer cast between incompatible types is undefined.
template <typename TFunction>
[[nodiscard]] TFunction ResolveProcedure(struct HINSTANCE__* Module, const char* Name) noexcept
{
	const FAudioFarProc Raw = GetProcAddress(Module, Name);
	TFunction           Function = nullptr;
	static_assert(sizeof(TFunction) == sizeof(Raw), "a resolved procedure must fit into FARPROC");
	std::memcpy(&Function, &Raw, sizeof(Function));
	return Function;
}

/// @brief The four `ole32.dll` entry points, resolved once per device session.
///
/// `ole32.dll` is deliberately never freed: it is process-lifetime infrastructure, and a `FreeLibrary`
/// on it can tear COM down underneath another component that is still mid-call. Every COM object this
/// backend created IS released, which is the part that actually matters.
struct FAudioOle32Api
{
	using FCoInitializeExFn    = long(__stdcall*)(void* Reserved, unsigned long CoInitFlags);
	using FCoUninitializeFn    = void(__stdcall*)();
	using FCoCreateInstanceFn  = long(__stdcall*)(const FAudioComGuid& ClassId, void* OuterUnknown,
		unsigned long ClassContext, const FAudioComGuid& InterfaceId, void** OutInterface);
	using FCoTaskMemFreeFn     = void(__stdcall*)(void* Memory);

	FCoInitializeExFn   CoInitializeEx   = nullptr;
	FCoUninitializeFn   CoUninitialize   = nullptr;
	FCoCreateInstanceFn CoCreateInstance = nullptr;
	FCoTaskMemFreeFn    CoTaskMemFree    = nullptr;
	struct HINSTANCE__* Library          = nullptr;

	[[nodiscard]] bool Load() noexcept
	{
		if (Library != nullptr)
		{
			return CoCreateInstance != nullptr;
		}
		Library = LoadLibraryW(L"ole32.dll");
		if (Library == nullptr)
		{
			return false;
		}
		CoInitializeEx   = ResolveProcedure<FCoInitializeExFn>(Library, "CoInitializeEx");
		CoUninitialize   = ResolveProcedure<FCoUninitializeFn>(Library, "CoUninitialize");
		CoCreateInstance = ResolveProcedure<FCoCreateInstanceFn>(Library, "CoCreateInstance");
		CoTaskMemFree    = ResolveProcedure<FCoTaskMemFreeFn>(Library, "CoTaskMemFree");
		if (CoInitializeEx == nullptr || CoUninitialize == nullptr || CoCreateInstance == nullptr
			|| CoTaskMemFree == nullptr)
		{
			Library          = nullptr;
			CoInitializeEx   = nullptr;
			CoUninitialize   = nullptr;
			CoCreateInstance = nullptr;
			CoTaskMemFree    = nullptr;
			return false;
		}
		return true;
	}

	[[nodiscard]] bool IsReady() const noexcept
	{
		return Library != nullptr && CoInitializeEx != nullptr && CoUninitialize != nullptr
			&& CoCreateInstance != nullptr && CoTaskMemFree != nullptr;
	}
};

/// @brief One WASAPI shared-mode output stream, opened and driven entirely on the audio thread.
///
/// Every method returns `false` on any COM failure instead of aborting: the caller then degrades to the
/// `NullSilent` pump, which is why "no sound card" is a supported configuration rather than a crash.
struct FAudioWasapiClient
{
	FAudioOle32Api            Api;
	FAudioIMMDeviceEnumerator* Enumerator      = nullptr;
	FAudioIMMDevice*          Device          = nullptr;
	FAudioIAudioClient*       Client          = nullptr;
	FAudioIAudioRenderClient* Render          = nullptr;
	void*                     EventHandle     = nullptr;
	std::uint32_t             DeviceBufferFrames = 0;
	std::uint32_t             SampleRate      = 48000;
	bool                      bComInitialized = false;

	/// @brief Opens the default render endpoint in shared mode, event-driven, at `InSampleRate` Hz.
	///
	/// The requested format is 32-bit float / 2 channels / `InSampleRate`, submitted as
	/// `WAVEFORMATEXTENSIBLE` with `AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | SRC_DEFAULT_QUALITY` so the
	/// audio engine converts for a device whose own mix format differs (44.1 kHz hardware, for one).
	[[nodiscard]] bool Open(std::uint32_t InSampleRate, std::uint32_t RequestedBufferFrames) noexcept
	{
		SampleRate = InSampleRate;
		if (!Api.Load())
		{
			return false; // no ole32.dll at all
		}
		if (Api.CoInitializeEx(nullptr, KComInitMultithreaded) < 0)
		{
			return false;
		}
		bComInitialized = true;

		if (Api.CoCreateInstance(KComClassMmDeviceEnumerator, nullptr, KComClassContextAll,
				KComInterfaceMmDeviceEnumerator,
				reinterpret_cast<void**>(&Enumerator)) < 0
			|| Enumerator == nullptr)
		{
			return false;
		}
		if (Enumerator->GetDefaultAudioEndpoint(KAudioDataFlowRender, KAudioRoleConsole, &Device) < 0
			|| Device == nullptr)
		{
			return false; // no physical endpoint: headless CI, no sound card, all devices disabled
		}
		if (Device->Activate(KComInterfaceAudioClient, KComClassContextAll, nullptr,
				reinterpret_cast<void**>(&Client)) < 0
			|| Client == nullptr)
		{
			return false;
		}

		FAudioWaveFormatExtensible Format{};
		Format.Format.FormatTag      = static_cast<std::uint16_t>(KAudioFormatExtensible);
		Format.Format.Channels       = 2;
		Format.Format.SamplesPerSec  = InSampleRate;
		Format.Format.AvgBytesPerSec = InSampleRate * 8u;
		Format.Format.BlockAlign     = 8;
		Format.Format.BitsPerSample  = 32;
		Format.Format.ExtraSize      = 22;
		Format.ValidBitsPerSample    = 32;
		Format.ChannelMask           = 3; // SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT
		Format.SubFormat             = KComSubFormatIeeeFloat;

		const long long BufferDuration = static_cast<long long>(
			(static_cast<double>(RequestedBufferFrames) * 10000000.0)
			/ static_cast<double>(InSampleRate));

		if (Client->Initialize(KAudioShareModeShared,
				KAudioStreamFlagEventCallback | KAudioStreamFlagAutoConvert | KAudioStreamFlagSrcQuality,
				BufferDuration, 0, &Format.Format, nullptr) < 0)
		{
			return false;
		}
		if (Client->GetBufferSize(&DeviceBufferFrames) < 0 || DeviceBufferFrames == 0u)
		{
			return false;
		}

		EventHandle = CreateEventW(nullptr, 0, 0, nullptr);
		if (EventHandle == nullptr)
		{
			return false;
		}
		if (Client->SetEventHandle(EventHandle) < 0)
		{
			return false;
		}
		if (Client->GetService(KComInterfaceAudioRenderClient,
				reinterpret_cast<void**>(&Render)) < 0
			|| Render == nullptr)
		{
			return false;
		}
		if (Client->Start() < 0)
		{
			return false;
		}
		return true;
	}

	/// @brief Stops the stream and releases every COM reference this client holds.
	void Close() noexcept
	{
		if (Client != nullptr)
		{
			(void)Client->Stop();
		}
		if (Render != nullptr)
		{
			(void)Render->Release();
			Render = nullptr;
		}
		if (Client != nullptr)
		{
			(void)Client->Release();
			Client = nullptr;
		}
		if (Device != nullptr)
		{
			(void)Device->Release();
			Device = nullptr;
		}
		if (Enumerator != nullptr)
		{
			(void)Enumerator->Release();
			Enumerator = nullptr;
		}
		if (EventHandle != nullptr)
		{
			(void)CloseHandle(EventHandle);
			EventHandle = nullptr;
		}
		if (bComInitialized)
		{
			Api.CoUninitialize();
			bComInitialized = false;
		}
	}

	/// @brief Blocks until the device has space (or `TimeoutMs` elapses). `false` means "nothing to do".
	[[nodiscard]] bool WaitForSpace(unsigned long TimeoutMs) const noexcept
	{
		return EventHandle != nullptr
			&& WaitForSingleObject(EventHandle, TimeoutMs) == KAudioWaitObject0;
	}

	[[nodiscard]] bool GetPaddingFrames(std::uint32_t& OutPadding) const noexcept
	{
		OutPadding = 0;
		return Client != nullptr && Client->GetCurrentPadding(&OutPadding) >= 0;
	}

	[[nodiscard]] bool AcquireBuffer(std::uint32_t Frames, unsigned char** OutData) const noexcept
	{
		if (OutData == nullptr)
		{
			return false;
		}
		*OutData = nullptr;
		return Render != nullptr && Render->GetBuffer(Frames, OutData) >= 0 && *OutData != nullptr;
	}

	[[nodiscard]] bool ReleaseBuffer(std::uint32_t Frames) const noexcept
	{
		return Render != nullptr && Render->ReleaseBuffer(Frames, 0) >= 0;
	}
};

#endif // _WIN32

/// @brief One registered clip: either resident float PCM or an IMA-ADPCM block container.
///
/// A compressed clip owns `~1/8` of the bytes a float clip of the same material would, and exactly
/// one 1024-frame block is decoded at a time per voice (see `ReadCompressedClipSample`). `Samples` is
/// empty in that case -- that emptiness IS the memory saving, so nothing may "helpfully" expand it.
struct FStoredClip
{
	std::uint32_t      SampleRate = 48000;
	std::uint32_t      Channels   = 1;
	std::uint32_t      NumFrames  = 0;
	std::vector<float> Samples; ///< interleaved, `NumFrames * Channels`; empty when compressed
	bool               bCompressed = false;
	std::vector<std::uint8_t> Encoded; ///< IMA-ADPCM blocks (see `KImaAdpcmBlockFrames`)
	std::uint32_t      NumBlocks   = 0;
};

/// @brief One registered impulse response (mono, float, at its own sample rate).
struct FStoredImpulseResponse
{
	std::uint32_t      SampleRate = 48000;
	std::vector<float> Samples;
};

/// @brief Sentinel for "this voice's decode cache holds no block yet".
inline constexpr std::uint32_t KInvalidDecodeBlock = 0xFFFFFFFFu;

/// @brief Reads one frame of a compressed clip, decoding at most one 1024-frame block per change.
///
/// The cache lives in the VOICE, not the clip: two voices playing the same compressed music bed at
/// different offsets must not evict each other's block, and a stopped voice's cache is simply dropped
/// with its slot.
[[nodiscard]] inline float ReadCompressedClipSample(const FStoredClip& Clip, std::uint32_t FrameIndex,
	std::uint32_t Channel, std::vector<float>& Cache, std::uint32_t& CachedBlock)
{
	const std::uint32_t Block = FrameIndex / Maho::KImaAdpcmBlockFrames;
	if (Block != CachedBlock)
	{
		const std::size_t Needed = static_cast<std::size_t>(Maho::KImaAdpcmBlockFrames)
			* Clip.Channels;
		if (Cache.size() < Needed)
		{
			Cache.assign(Needed, 0.0f);
		}
		std::uint32_t Decoded = 0;
		if (!AudioDsp::DecodeImaAdpcmBlockFloat(Clip.Encoded.data(),
				static_cast<std::uint64_t>(Clip.Encoded.size()), Clip.Channels, Clip.NumFrames, Block,
				Cache.data(), Decoded))
		{
			std::fill(Cache.begin(), Cache.end(), 0.0f);
		}
		CachedBlock = Block;
	}
	const std::uint32_t Local = FrameIndex - Block * Maho::KImaAdpcmBlockFrames;
	const std::uint32_t SafeChannel = std::min(Channel, Clip.Channels - 1u);
	return Cache[static_cast<std::size_t>(Local) * Clip.Channels + SafeChannel];
}

/// @brief One voice slot. `Generation` is bumped whenever the slot is recycled.
struct FVoiceSlot
{
	std::shared_ptr<const FStoredClip> Clip;
	EAudioBusType BusType = EAudioBusType::SFX;

	float Volume   = 1.0f;
	float Pitch    = 1.0f;
	bool  bLooping = false;
	bool  b3D      = false;

	FVec3                 Position{ 0.0f, 0.0f, 0.0f };
	FAudioAttenuationDesc Attenuation{};

	/// @brief Playback position in clip frames, kept in double so a long bed does not lose resolution.
	double FramePosition = 0.0;
	/// @brief Monotonic start order, used by the `StopOldest` eviction rule.
	std::uint64_t StartOrder = 0;
	/// @brief Wave 3: importance under `EAudioConcurrencyRuleType::Virtualize` (higher wins).
	std::int32_t Priority = 0;

	/// @brief Wave 3: not mixed, but the clock below keeps running.
	bool   bVirtual = false;
	/// @brief The playback clock of a virtualised voice, in clip frames.
	double VirtualFramePosition = 0.0;

	/// @brief One-pole low-pass state (centre channel, before panning).
	float LowPassState = 0.0f;
	/// @brief The gain this voice rendered with on the last block (0 when stopped or virtual).
	float LastGain = 0.0f;

	/// @brief Wave 3: per-voice IMA-ADPCM block cache (empty for a PCM clip).
	std::vector<float> DecodeCache;
	std::uint32_t      DecodeCacheBlock = KInvalidDecodeBlock;

	/// @brief Wave 3: ITD/ILD delay line and shadow filters (used only in binaural mode).
	AudioDsp::FBinauralState Binaural;

	std::uint32_t Generation = 1;
	bool          bUsed      = false;
};

/// @brief Per-bus mixer state.
struct FBusState
{
	float                 Gain      = 1.0f;
	bool                  bMuted    = false;
	/// @brief Current ducking multiplier, ramped towards its target once per block.
	float                 DuckLevel = 1.0f;
	FAudioConcurrencyDesc Concurrency{};

	/// @brief Wave 3: the installed effect chain, in evaluation order.
	std::vector<FAudioEffectDesc>                 EffectDescs;
	std::vector<AudioDsp::FEffectProcessor>       Effects;
	/// @brief The engine rate the chain was configured at (a rate change rebuilds it).
	double                                        EffectSampleRate = 0.0;
	FAudioEffectStats                             EffectStats{};
	bool                                          bEffectsDirty = false;
};

/// @brief SplitMix32. Small, fast, and -- the only property that matters here -- reproducible.
[[nodiscard]] inline std::uint32_t SplitMix32(std::uint32_t& State) noexcept
{
	State += 0x9E3779B9u;
	std::uint32_t Value = State;
	Value ^= Value >> 16u;
	Value *= 0x21F0AAADu;
	Value ^= Value >> 15u;
	Value *= 0x735A2D97u;
	Value ^= Value >> 15u;
	return Value;
}

/// @brief One-pole low-pass coefficient for a corner frequency, a sample rate and a guard band.
[[nodiscard]] inline float LowPassCoefficient(float CutoffHz, float SampleRateHz) noexcept
{
	const float Nyquist = 0.5f * SampleRateHz;
	const float SafeCutoff = std::clamp(CutoffHz, 20.0f, Nyquist > 40.0f ? Nyquist : 40.0f);
	const float Omega = 2.0f * Maho::KPi * SafeCutoff / SampleRateHz;
	const float Coefficient = 1.0f - std::exp(-Omega);
	return std::clamp(Coefficient, 0.0f, 1.0f);
}

[[nodiscard]] inline bool IsSenderBus(EAudioBusType BusType) noexcept
{
	return Maho::IsSenderBusType(BusType);
}

} // namespace

/// @brief The anonymous `Audio` module: `IModule` + `IAudioService`.
class FAudioModule final
	: public Maho::IModule
	, public Maho::IAudioService
{
public:
	FAudioModule();
	~FAudioModule() override;

	FAudioModule(const FAudioModule&) = delete;
	FAudioModule& operator=(const FAudioModule&) = delete;

	// -- IModule ---------------------------------------------------------------------------------
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// -- lifecycle -------------------------------------------------------------------------------
	bool Startup() override;
	void Shutdown() override;
	[[nodiscard]] bool IsStarted() const noexcept override { return bStarted; }

	// -- clips -----------------------------------------------------------------------------------
	bool RegisterPcmClip(std::uint32_t ClipId, std::uint32_t SampleRate, std::uint32_t Channels,
		std::span<const float> Samples) override;
	bool UnregisterClip(std::uint32_t ClipId) override;
	[[nodiscard]] std::uint32_t GetClipCount() const override;
	bool GenerateSineClip(std::uint32_t ClipId, std::uint32_t SampleRate, float FrequencyHz,
		float DurationSeconds, float Amplitude) override;
	bool GenerateNoiseClip(std::uint32_t ClipId, std::uint32_t SampleRate, float DurationSeconds,
		float Amplitude, std::uint32_t Seed) override;

	// -- surface routing -------------------------------------------------------------------------
	bool RegisterSurfaceSound(std::uint8_t SurfaceType, std::uint32_t ClipId) override;
	[[nodiscard]] std::uint32_t ResolveSurfaceClip(std::uint8_t SurfaceType) const override;
	FAudioVoiceHandle PlaySurface3D(std::uint8_t SurfaceType, const FVec3& Position, float Volume,
		const FAudioAttenuationDesc& Attenuation) override;

	// -- listener and buses ----------------------------------------------------------------------
	void SetListenerState(const FAudioListenerState& State) override;
	[[nodiscard]] FAudioListenerState GetListenerState() const override;
	void SetBusGain(EAudioBusType BusType, float Gain) override;
	[[nodiscard]] float GetBusGain(EAudioBusType BusType) const override;
	void SetBusMuted(EAudioBusType BusType, bool bMuted) override;
	[[nodiscard]] bool IsBusMuted(EAudioBusType BusType) const override;
	float GetBusEffectiveGain(EAudioBusType BusType) const override;
	void SetDucking(const FAudioDuckingDesc& Desc) override;
	void ClearDucking() override;
	void SetConcurrencyRule(EAudioBusType BusType, const FAudioConcurrencyDesc& Desc) override;
	[[nodiscard]] FAudioConcurrencyDesc GetConcurrencyRule(EAudioBusType BusType) const override;
	[[nodiscard]] std::uint32_t GetBusVoiceCount(EAudioBusType BusType) const override;

	// -- playback --------------------------------------------------------------------------------
	FAudioVoiceHandle Play3D(std::uint32_t ClipId, const FAudioPlayDesc& Desc) override;
	FAudioVoiceHandle Play2D(std::uint32_t ClipId, EAudioBusType BusType, float Volume,
		bool bLooping, float Pitch) override;
	bool StopVoice(FAudioVoiceHandle Voice) override;
	bool SetVoicePosition(FAudioVoiceHandle Voice, const FVec3& Position) override;
	void StopAll() override;
	[[nodiscard]] std::uint32_t GetActiveVoiceCount() const override;
	[[nodiscard]] float GetVoiceGain(FAudioVoiceHandle Voice) const override;

	// -- mixing ----------------------------------------------------------------------------------
	void MixBlock(float* OutStereoInterleaved, std::uint32_t FrameCount, float Dt,
		FAudioOcclusionFn OcclusionFn, void* UserData) override;

	// -- diagnostics -----------------------------------------------------------------------------
	[[nodiscard]] FAudioMixStats GetStats() const override;
	void Clear() override;

	// -- device backend --------------------------------------------------------------------------
	bool StartAudioDevice(const Maho::FAudioDeviceConfig& Config) override;
	void StopAudioDevice() override;
	[[nodiscard]] bool IsAudioDeviceRunning() const override;
	[[nodiscard]] FAudioDeviceStats GetDeviceStats() const override;

	// -- Wave 3: binaural spatialisation ---------------------------------------------------------
	void SetSpatializeMode(EAudioSpatializeModeType Mode) override;
	[[nodiscard]] EAudioSpatializeModeType GetSpatializeMode() const override;
	void SetBinauralConfig(const FAudioBinauralDesc& Desc) override;
	[[nodiscard]] FAudioBinauralDesc GetBinauralConfig() const override;

	// -- Wave 3: submix effect chains ------------------------------------------------------------
	bool SetBusEffectChain(EAudioBusType BusType,
		std::span<const FAudioEffectDesc> Effects) override;
	void ClearBusEffects(EAudioBusType BusType) override;
	[[nodiscard]] std::uint32_t GetBusEffectCount(EAudioBusType BusType) const override;
	[[nodiscard]] FAudioEffectStats GetBusEffectStats(EAudioBusType BusType) const override;
	bool RegisterImpulseResponse(std::uint32_t ImpulseResponseId, std::uint32_t SampleRate,
		std::span<const float> Samples) override;
	bool UnregisterImpulseResponse(std::uint32_t ImpulseResponseId) override;
	[[nodiscard]] std::uint32_t GetImpulseResponseCount() const override;

	// -- Wave 3: compressed streaming clips ------------------------------------------------------
	bool RegisterCompressedClip(std::uint32_t ClipId, std::uint32_t SampleRate,
		std::uint32_t Channels, std::span<const float> Samples) override;
	[[nodiscard]] std::uint32_t EncodeImaAdpcm(std::span<const std::int16_t> Pcm,
		std::uint32_t Channels, std::span<std::uint8_t> OutEncoded) const override;
	[[nodiscard]] bool DecodeImaAdpcmBlock(std::span<const std::uint8_t> Encoded,
		std::uint32_t Channels, std::uint32_t TotalFrames, std::uint32_t BlockIndex,
		std::span<std::int16_t> OutPcm) const override;
	[[nodiscard]] FAudioCompressedClipStats GetCompressedClipStats(
		std::uint32_t ClipId) const override;

	// -- Wave 3: voice virtualisation ------------------------------------------------------------
	[[nodiscard]] std::uint32_t GetVirtualVoiceCount(EAudioBusType BusType) const override;
	[[nodiscard]] EAudioVoiceStateType GetVoiceState(FAudioVoiceHandle Voice) const override;
	bool SetVoicePriority(FAudioVoiceHandle Voice, std::int32_t Priority) override;
	[[nodiscard]] double GetVoicePlaybackPositionFrames(FAudioVoiceHandle Voice) const override;

	// -- audio-thread entry points ---------------------------------------------------------------
	//
	// Called ONLY from the render thread (`FAudioDeviceRuntime`), never by a host. They exist as public
	// members because the runtime lives in this translation unit; nothing here is exported.
	void ApplyDeviceCommand(const FAudioDeviceCommand& Command);
	void AddDeviceRenderCallback() noexcept;
	void AddDeviceOutputFrames(std::uint64_t FrameCount) noexcept;
	void AddDeviceUnderrun() noexcept;
	void SetActiveDeviceBackend(Maho::EAudioDeviceBackendType BackendType) noexcept;

private:
	// -- helpers (all assume the lock is held) ---------------------------------------------------
	[[nodiscard]] std::shared_ptr<const FStoredClip> FindClipUnlocked(std::uint32_t ClipId) const;
	[[nodiscard]] FVoiceSlot* VoiceAtUnlocked(FAudioVoiceHandle Voice);
	[[nodiscard]] const FVoiceSlot* VoiceAtUnlocked(FAudioVoiceHandle Voice) const;
	[[nodiscard]] std::uint32_t CountBusVoicesUnlocked(EAudioBusType BusType) const;
	/// @brief Distance gain for a 3D voice (1 inside the inner radius, exactly 0 at `MaxDistance`).
	[[nodiscard]] static float ComputeDistanceGain(const FAudioAttenuationDesc& Attenuation,
		float DistanceMeters) noexcept;
	/// @brief Linear gain of one voice right now, ignoring ducking (used by `StopQuietest`).
	[[nodiscard]] float ComputeVoiceGainUnlocked(const FVoiceSlot& Voice,
		const FAudioListenerState& Listener) const noexcept;
	/// @brief Enforces the bus budget, returning `false` when the new voice must be refused.
	///
	/// `bOutStartVirtual` is only ever set by `EAudioConcurrencyRuleType::Virtualize`: the newcomer is
	/// accepted but starts with its clock running and no mixing cost.
	[[nodiscard]] bool ReserveBusSlotUnlocked(EAudioBusType BusType, std::int32_t Priority,
		bool& bOutStartVirtual);
	[[nodiscard]] FAudioVoiceHandle StartVoiceUnlocked(std::shared_ptr<const FStoredClip> Clip,
		EAudioBusType BusType, float Volume, float Pitch, bool bLooping, bool b3D,
		const FVec3& Position, const FAudioAttenuationDesc& Attenuation, std::int32_t Priority);
	void StopVoiceUnlocked(FVoiceSlot& Voice, std::uint32_t SlotIndex);
	[[nodiscard]] static bool IsBusIndexValid(EAudioBusType BusType) noexcept
	{
		return static_cast<std::uint32_t>(BusType) < Maho::KAudioBusCount;
	}

	// -- Wave 3 helpers (all assume the lock is held) ---------------------------------------------
	[[nodiscard]] std::uint32_t CountAudibleVoicesUnlocked(EAudioBusType BusType) const;
	[[nodiscard]] std::uint32_t CountVirtualVoicesUnlocked(EAudioBusType BusType) const;
	/// @brief Promotes the highest-priority virtual voices of a bus into free audible slots.
	void PromoteVirtualVoicesUnlocked(EAudioBusType BusType);
	/// @brief Advances every virtual voice's clock by one block and ends the ones that ran out.
	void AdvanceVirtualVoicesUnlocked(std::uint32_t FrameCount, float FrameSeconds);
	/// @brief (Re)configures a bus's effect chain for `OutputRate`, resolving IRs and presets.
	void RefreshBusEffectsUnlocked(std::size_t BusIndex, double OutputRate);
	/// @brief Runs one bus's chain over a planar block and refreshes its `FAudioEffectStats`.
	void ProcessBusEffectsUnlocked(float* Left, float* Right, std::uint32_t FrameCount,
		FBusState& Bus);
	/// @brief Grows the per-bus block scratch so `FrameCount` frames fit (never per-sample allocation).
	void EnsureBusScratchUnlocked(std::uint32_t FrameCount);

	// -- device helpers --------------------------------------------------------------------------
	/// @brief Posts a parameter command to the render thread. `false` means "no device running" (or the
	///        queue is full), in which case the caller applies the change directly under `Mutex`.
	[[nodiscard]] bool PostDeviceCommand(const FAudioDeviceCommand& Command);
	/// @brief Copies the submitted parameter plane into the render-side state (device start / stop).
	void SyncSubmittedStateIntoRenderState();
	/// @brief Applies a submitted ducking description without taking the lock.
	void ApplyDuckingUnlocked(const FAudioDuckingDesc& Desc);
	/// @brief Republishes the render thread's ducking levels for the lock-free getters.
	void PublishDuckingLevels() noexcept;

	mutable std::shared_mutex Mutex;

	std::unordered_map<std::uint32_t, std::shared_ptr<const FStoredClip>> Clips;
	std::unordered_map<std::uint8_t, std::uint32_t>                       SurfaceRoutes;

	std::vector<FVoiceSlot>     Voices;
	std::vector<std::uint32_t>  FreeVoiceSlots;
	std::vector<FBusState>      Buses;
	std::vector<FAudioDuckingDesc> Duckings;

	FAudioListenerState Listener{};
	FAudioMixStats      Stats{};
	std::uint64_t       StartCounter = 0;
	bool                bStarted     = false;

	// -- Wave 3 configuration --------------------------------------------------------------------
	EAudioSpatializeModeType    SpatializeMode = EAudioSpatializeModeType::EqualPowerPan;
	FAudioBinauralDesc          BinauralDesc{};
	std::unordered_map<std::uint32_t, FStoredImpulseResponse> ImpulseResponses;
	/// @brief Per-bus planar block scratch (`KAudioBusCount * BusScratchFrames`), grown on demand.
	std::vector<float>          BusScratchLeft;
	std::vector<float>          BusScratchRight;
	std::uint32_t               BusScratchFrames = 0;

	// -- the parameter plane ---------------------------------------------------------------------
	//
	// `ControlMutex` is taken by main-thread callers and NEVER by the audio thread, which is what makes
	// "a parameter change cannot be delayed by the audio callback" a structural property instead of a
	// hope. Lock order everywhere in this file: `Mutex` first, then `ControlMutex`.
	mutable std::mutex                      ControlMutex;
	FAudioListenerState                     SubmittedListener{};
	std::array<float, Maho::KAudioBusCount> SubmittedBusGains{};
	std::array<bool, Maho::KAudioBusCount>  SubmittedBusMuted{};
	/// @brief Written by the render thread at the end of every block, read by the getters.
	std::array<std::atomic<float>, Maho::KAudioBusCount> RenderedDuckLevels;

	// -- the device plane ------------------------------------------------------------------------
	//
	// `DeviceMutex` guards the RUNTIME POINTER and the running flag only: it is never held across a
	// render, a sleep or a join, so a concurrent command post can never deadlock against `Stop`.
	mutable std::mutex                   DeviceMutex;
	std::unique_ptr<FAudioDeviceRuntime> DeviceRuntime;
	std::atomic<bool>                    bDeviceRunning{ false };
	std::atomic<Maho::EAudioDeviceBackendType> ActiveDeviceBackendType{
		Maho::EAudioDeviceBackendType::None };
	std::atomic<std::uint64_t> DeviceOutputFrames{ 0 };
	std::atomic<std::uint64_t> DeviceUnderruns{ 0 };
	std::atomic<std::uint64_t> DeviceCommandsProcessed{ 0 };
	std::atomic<std::uint64_t> DeviceCallbacks{ 0 };
};

// ---------------------------------------------------------------------------------------------
// construction
// ---------------------------------------------------------------------------------------------

FAudioModule::FAudioModule()
{
	// `std::atomic` has no value initialiser, so the ducking mirror is seeded explicitly: a getter that
	// ran before the first block must answer "no ducking", not an indeterminate float.
	for (std::atomic<float>& Level : RenderedDuckLevels)
	{
		Level.store(1.0f, std::memory_order_relaxed);
	}
	SubmittedBusGains.fill(1.0f);
	SubmittedBusMuted.fill(false);
}

// `~FAudioModule` is defined at the bottom of this file, next to the device runtime: destroying the
// `unique_ptr<FAudioDeviceRuntime>` member requires that type to be complete.

// ---------------------------------------------------------------------------------------------
// IModule
// ---------------------------------------------------------------------------------------------

bool FAudioModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetAudioService() != nullptr)
	{
		MAHO_LOG_ERROR("Audio", "an IAudioService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IAudioService>(this))
	{
		MAHO_LOG_ERROR("Audio", "the IAudioService slot was rejected by the service registry");
		return false;
	}
	Startup();
	MAHO_LOG_INFO("Audio", "software mixer installed (5 buses, 3D panning, occlusion low-pass, ducking)");
	return true;
}

void FAudioModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IAudioService>(this);
	Shutdown();
	MAHO_LOG_INFO("Audio", "software mixer shut down (every clip, route and voice released)");
}

// ---------------------------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------------------------

bool FAudioModule::Startup()
{
	const std::unique_lock Lock(Mutex);
	if (bStarted)
	{
		return true;
	}
	Buses.assign(Maho::KAudioBusCount, FBusState{});
	// Per-bus defaults: `Master` and `SFX` are unbounded in spirit, the voice bus is deliberately
	// narrow so a line of dialogue cannot be drowned by 60 stacked barks.
	Buses[static_cast<std::size_t>(EAudioBusType::Voice)].Concurrency.MaxVoices = 8u;
	Buses[static_cast<std::size_t>(EAudioBusType::Music)].Concurrency.MaxVoices = 4u;
	Listener = FAudioListenerState{};
	Stats    = FAudioMixStats{};

	// Wave 3 defaults are the Wave 1A behaviour: equal-power pan and no effect chain anywhere.
	SpatializeMode = EAudioSpatializeModeType::EqualPowerPan;
	BinauralDesc   = FAudioBinauralDesc{};
	ImpulseResponses.clear();
	bStarted = true;

	// The submitted (parameter-plane) copy must describe the same world, or the first device block after
	// a restart would replay a stale listener pose.
	{
		const std::lock_guard ControlLock(ControlMutex);
		SubmittedListener = Listener;
		SubmittedBusGains.fill(1.0f);
		SubmittedBusMuted.fill(false);
	}
	PublishDuckingLevels();
	return true;
}

void FAudioModule::Shutdown()
{
	// Ordering matters: the render thread is joined FIRST, and `StopAudioDevice` is called without the
	// mixer lock held. Taking `Mutex` first and then joining would deadlock against a callback that is
	// waiting for that very lock -- which is exactly the failure mode this task exists to rule out.
	StopAudioDevice();

	const std::unique_lock Lock(Mutex);
	Clips.clear();
	SurfaceRoutes.clear();
	Voices.clear();
	FreeVoiceSlots.clear();
	Buses.clear();
	Duckings.clear();
	ImpulseResponses.clear();
	BusScratchLeft.clear();
	BusScratchRight.clear();
	BusScratchFrames = 0;
	SpatializeMode   = EAudioSpatializeModeType::EqualPowerPan;
	BinauralDesc     = FAudioBinauralDesc{};
	StartCounter = 0;
	Stats        = FAudioMixStats{};
	bStarted     = false;
	{
		const std::lock_guard ControlLock(ControlMutex);
		SubmittedListener = FAudioListenerState{};
		SubmittedBusGains.fill(1.0f);
		SubmittedBusMuted.fill(false);
	}
	PublishDuckingLevels();
}

void FAudioModule::Clear()
{
	const std::unique_lock Lock(Mutex);
	const bool             bWasStarted = bStarted;
	Clips.clear();
	SurfaceRoutes.clear();
	Voices.clear();
	FreeVoiceSlots.clear();
	Duckings.clear();
	ImpulseResponses.clear();
	BusScratchFrames = 0;
	BusScratchLeft.clear();
	BusScratchRight.clear();
	SpatializeMode = EAudioSpatializeModeType::EqualPowerPan;
	BinauralDesc   = FAudioBinauralDesc{};
	StartCounter = 0;
	Stats        = FAudioMixStats{};
	if (bWasStarted)
	{
		Buses.assign(Maho::KAudioBusCount, FBusState{});
		Buses[static_cast<std::size_t>(EAudioBusType::Voice)].Concurrency.MaxVoices = 8u;
		Buses[static_cast<std::size_t>(EAudioBusType::Music)].Concurrency.MaxVoices = 4u;
	}
	{
		const std::lock_guard ControlLock(ControlMutex);
		if (bWasStarted)
		{
			// `Buses` was just rebuilt from its defaults, so the submitted mirror must be reset with it:
			// a getter that disagreed with the renderer would be worse than no getter at all.
			SubmittedBusGains.fill(1.0f);
		}
		SubmittedBusMuted.fill(false);
	}
	PublishDuckingLevels();
}

// ---------------------------------------------------------------------------------------------
// clip helpers
// ---------------------------------------------------------------------------------------------

std::shared_ptr<const FStoredClip> FAudioModule::FindClipUnlocked(std::uint32_t ClipId) const
{
	const auto Found = Clips.find(ClipId);
	return Found == Clips.end() ? nullptr : Found->second;
}

// ---------------------------------------------------------------------------------------------
// clips
// ---------------------------------------------------------------------------------------------

bool FAudioModule::RegisterPcmClip(std::uint32_t ClipId, std::uint32_t SampleRate,
	std::uint32_t Channels, std::span<const float> Samples)
{
	if (SampleRate < KMinSampleRate || SampleRate > KMaxSampleRate)
	{
		return false;
	}
	if (Channels == 0u || Channels > KMaxClipChannels)
	{
		return false;
	}
	if (Samples.empty() || (Samples.size() % Channels) != 0u)
	{
		return false;
	}
	const std::size_t NumFrames = Samples.size() / Channels;
	if (NumFrames == 0u || NumFrames > KMaxClipFrames)
	{
		return false;
	}
	for (float Sample : Samples)
	{
		if (!std::isfinite(Sample))
		{
			return false; // one NaN sample would spread through the whole mix bus
		}
	}

	auto Stored      = std::make_shared<FStoredClip>();
	Stored->SampleRate = SampleRate;
	Stored->Channels   = Channels;
	Stored->NumFrames  = static_cast<std::uint32_t>(NumFrames);
	Stored->Samples.assign(Samples.begin(), Samples.end());

	const std::unique_lock Lock(Mutex);
	Clips[ClipId] = std::move(Stored);
	return true;
}

bool FAudioModule::UnregisterClip(std::uint32_t ClipId)
{
	const std::unique_lock Lock(Mutex);
	// Voices keep their `shared_ptr`, so a playing clip drains naturally instead of clicking out.
	return Clips.erase(ClipId) > 0u;
}

std::uint32_t FAudioModule::GetClipCount() const
{
	const std::shared_lock Lock(Mutex);
	return static_cast<std::uint32_t>(Clips.size());
}

bool FAudioModule::GenerateSineClip(std::uint32_t ClipId, std::uint32_t SampleRate,
	float FrequencyHz, float DurationSeconds, float Amplitude)
{
	if (SampleRate < KMinSampleRate || SampleRate > KMaxSampleRate)
	{
		return false;
	}
	if (!(DurationSeconds > 0.0f) || !std::isfinite(FrequencyHz) || !std::isfinite(Amplitude))
	{
		return false;
	}

	double Frames = std::ceil(static_cast<double>(DurationSeconds) * SampleRate);
	if (Frames < 1.0)
	{
		Frames = 1.0;
	}
	if (Frames > static_cast<double>(KMaxClipFrames))
	{
		return false;
	}

	const std::uint32_t NumFrames = static_cast<std::uint32_t>(Frames);
	auto                Stored    = std::make_shared<FStoredClip>();
	Stored->SampleRate            = SampleRate;
	Stored->Channels              = 1;
	Stored->NumFrames             = NumFrames;
	Stored->Samples.resize(NumFrames);

	// Clamp the tone to below Nyquist first: an author-supplied frequency above it would both alias and
	// make the phase wrap below spin for a very long time.
	const float SafeFrequency = std::clamp(FrequencyHz, 0.0f, 0.49f * static_cast<float>(SampleRate));
	const double PhaseStep = 2.0 * static_cast<double>(Maho::KPi)
		* static_cast<double>(SafeFrequency) / static_cast<double>(SampleRate);
	double Phase = 0.0;
	for (std::uint32_t Frame = 0; Frame < NumFrames; ++Frame)
	{
		Stored->Samples[Frame] =
			Amplitude * static_cast<float>(std::sin(Phase));
		// `fmod` is O(1): a `while (Phase >= 2*pi) Phase -= 2*pi` would be O(frequency) per sample.
		Phase = std::fmod(Phase + PhaseStep, 2.0 * static_cast<double>(Maho::KPi));
	}

	const std::unique_lock Lock(Mutex);
	Clips[ClipId] = std::move(Stored);
	return true;
}

bool FAudioModule::GenerateNoiseClip(std::uint32_t ClipId, std::uint32_t SampleRate,
	float DurationSeconds, float Amplitude, std::uint32_t Seed)
{
	if (SampleRate < KMinSampleRate || SampleRate > KMaxSampleRate)
	{
		return false;
	}
	if (!(DurationSeconds > 0.0f) || !std::isfinite(Amplitude))
	{
		return false;
	}

	double Frames = std::ceil(static_cast<double>(DurationSeconds) * SampleRate);
	if (Frames < 1.0)
	{
		Frames = 1.0;
	}
	if (Frames > static_cast<double>(KMaxClipFrames))
	{
		return false;
	}

	const std::uint32_t NumFrames = static_cast<std::uint32_t>(Frames);
	auto                Stored    = std::make_shared<FStoredClip>();
	Stored->SampleRate            = SampleRate;
	Stored->Channels              = 1;
	Stored->NumFrames             = NumFrames;
	Stored->Samples.resize(NumFrames);

	std::uint32_t State = Seed;
	for (std::uint32_t Frame = 0; Frame < NumFrames; ++Frame)
	{
		// 24 significant bits mapped to [-1, 1): the same trick a dithering stage uses.
		const std::int32_t Signed = static_cast<std::int32_t>(SplitMix32(State) >> 8u) - 0x800000;
		Stored->Samples[Frame] = Amplitude * (static_cast<float>(Signed) / 8388608.0f);
	}

	const std::unique_lock Lock(Mutex);
	Clips[ClipId] = std::move(Stored);
	return true;
}

// ---------------------------------------------------------------------------------------------
// surface routing
// ---------------------------------------------------------------------------------------------

bool FAudioModule::RegisterSurfaceSound(std::uint8_t SurfaceType, std::uint32_t ClipId)
{
	const std::unique_lock Lock(Mutex);
	const auto             Found = Clips.find(ClipId);
	if (Found == Clips.end())
	{
		return false; // routing to a clip that does not exist is an authoring error, not a warning
	}
	SurfaceRoutes[SurfaceType] = ClipId;
	return true;
}

std::uint32_t FAudioModule::ResolveSurfaceClip(std::uint8_t SurfaceType) const
{
	const std::shared_lock Lock(Mutex);
	const auto             Found = SurfaceRoutes.find(SurfaceType);
	return Found == SurfaceRoutes.end() ? 0u : Found->second;
}

FAudioVoiceHandle FAudioModule::PlaySurface3D(std::uint8_t SurfaceType, const FVec3& Position,
	float Volume, const FAudioAttenuationDesc& Attenuation)
{
	std::uint32_t ClipId = 0u;
	{
		const std::shared_lock Lock(Mutex);
		const auto             Found = SurfaceRoutes.find(SurfaceType);
		if (Found == SurfaceRoutes.end())
		{
			return FAudioVoiceHandle{};
		}
		ClipId = Found->second;
	}

	// `Play3D` takes the exclusive lock itself; releasing the shared one first is what keeps this
	// from deadlocking against a queued writer.
	FAudioPlayDesc Desc{};
	Desc.BusType     = EAudioBusType::SFX;
	Desc.Volume      = Volume;
	Desc.Position    = Position;
	Desc.Attenuation = Attenuation;
	return Play3D(ClipId, Desc);
}

// ---------------------------------------------------------------------------------------------
// listener and buses
// ---------------------------------------------------------------------------------------------

void FAudioModule::SetListenerState(const FAudioListenerState& State)
{
	// The submitted copy is what `GetListenerState` answers, so the round trip is exact even though the
	// renderer applies the pose at the next block boundary.
	{
		const std::lock_guard ControlLock(ControlMutex);
		SubmittedListener = State;
	}
	FAudioDeviceCommand Command{};
	Command.Type     = EAudioDeviceCommandType::Listener;
	Command.Listener = State;
	if (!PostDeviceCommand(Command))
	{
		const std::unique_lock Lock(Mutex);
		Listener = State;
	}
}

FAudioListenerState FAudioModule::GetListenerState() const
{
	const std::lock_guard ControlLock(ControlMutex);
	return SubmittedListener;
}

void FAudioModule::SetBusGain(EAudioBusType BusType, float Gain)
{
	if (!IsBusIndexValid(BusType))
	{
		return;
	}
	const std::size_t Index   = static_cast<std::size_t>(BusType);
	const float       Clamped = std::clamp(Gain, 0.0f, 16.0f);
	{
		const std::lock_guard ControlLock(ControlMutex);
		SubmittedBusGains[Index] = Clamped;
	}
	FAudioDeviceCommand Command{};
	Command.Type    = EAudioDeviceCommandType::BusGain;
	Command.BusType = BusType;
	Command.Value   = Clamped;
	if (!PostDeviceCommand(Command))
	{
		const std::unique_lock Lock(Mutex);
		if (Buses.size() > Index)
		{
			Buses[Index].Gain = Clamped;
		}
	}
}

float FAudioModule::GetBusGain(EAudioBusType BusType) const
{
	if (!IsBusIndexValid(BusType))
	{
		return 0.0f;
	}
	const std::lock_guard ControlLock(ControlMutex);
	return SubmittedBusGains[static_cast<std::size_t>(BusType)];
}

void FAudioModule::SetBusMuted(EAudioBusType BusType, bool bMuted)
{
	if (!IsBusIndexValid(BusType))
	{
		return;
	}
	const std::size_t Index = static_cast<std::size_t>(BusType);
	{
		const std::lock_guard ControlLock(ControlMutex);
		SubmittedBusMuted[Index] = bMuted;
	}
	FAudioDeviceCommand Command{};
	Command.Type    = EAudioDeviceCommandType::BusMute;
	Command.BusType = BusType;
	Command.bFlag   = bMuted;
	if (!PostDeviceCommand(Command))
	{
		const std::unique_lock Lock(Mutex);
		if (Buses.size() > Index)
		{
			Buses[Index].bMuted = bMuted;
		}
	}
}

bool FAudioModule::IsBusMuted(EAudioBusType BusType) const
{
	if (!IsBusIndexValid(BusType))
	{
		return true;
	}
	const std::lock_guard ControlLock(ControlMutex);
	return SubmittedBusMuted[static_cast<std::size_t>(BusType)];
}

float FAudioModule::GetBusEffectiveGain(EAudioBusType BusType) const
{
	if (!IsBusIndexValid(BusType))
	{
		return 0.0f;
	}
	const std::size_t Index = static_cast<std::size_t>(BusType);
	// No mixer lock here: the submitted plane is guarded by `ControlMutex` (never taken by the audio
	// thread) and the ducking levels are atomics published once per block. A caller can therefore read
	// the effective gain of a live mix without ever waiting on a rendering callback.
	float             Gain  = 0.0f;
	bool              bMuted = false;
	float             MasterGain = 1.0f;
	bool              bMasterMuted = false;
	{
		const std::lock_guard ControlLock(ControlMutex);
		Gain       = SubmittedBusGains[Index];
		bMuted     = SubmittedBusMuted[Index];
		MasterGain = SubmittedBusGains[static_cast<std::size_t>(EAudioBusType::Master)];
		bMasterMuted = SubmittedBusMuted[static_cast<std::size_t>(EAudioBusType::Master)];
	}
	if (bMuted)
	{
		return 0.0f;
	}
	const float DuckLevel = RenderedDuckLevels[Index].load(std::memory_order_relaxed);
	if (BusType == EAudioBusType::Master)
	{
		return Gain * DuckLevel;
	}
	if (bMasterMuted)
	{
		return 0.0f;
	}
	// A sender bus also passes through `Master`, exactly as the mixer sums it.
	const float MasterDuck =
		RenderedDuckLevels[static_cast<std::size_t>(EAudioBusType::Master)]
			.load(std::memory_order_relaxed);
	return Gain * DuckLevel * MasterGain * MasterDuck;
}

void FAudioModule::ApplyDuckingUnlocked(const FAudioDuckingDesc& Desc)
{
	if (!IsBusIndexValid(Desc.TriggerBusType) || !IsBusIndexValid(Desc.TargetBusType)
		|| Desc.TriggerBusType == Desc.TargetBusType)
	{
		return;
	}
	for (FAudioDuckingDesc& Existing : Duckings)
	{
		if (Existing.TriggerBusType == Desc.TriggerBusType
			&& Existing.TargetBusType == Desc.TargetBusType)
		{
			Existing = Desc;
			return;
		}
	}
	Duckings.push_back(Desc);
}

void FAudioModule::SetDucking(const FAudioDuckingDesc& Desc)
{
	FAudioDeviceCommand Command{};
	Command.Type    = EAudioDeviceCommandType::Ducking;
	Command.Ducking = Desc;
	if (PostDeviceCommand(Command))
	{
		return;
	}
	const std::unique_lock Lock(Mutex);
	ApplyDuckingUnlocked(Desc);
}

void FAudioModule::ClearDucking()
{
	FAudioDeviceCommand Command{};
	Command.Type = EAudioDeviceCommandType::ClearDucking;
	if (!PostDeviceCommand(Command))
	{
		const std::unique_lock Lock(Mutex);
		Duckings.clear();
		for (FBusState& Bus : Buses)
		{
			Bus.DuckLevel = 1.0f;
		}
		PublishDuckingLevels();
	}
}

void FAudioModule::SetConcurrencyRule(EAudioBusType BusType, const FAudioConcurrencyDesc& Desc)
{
	const std::unique_lock Lock(Mutex);
	if (!IsBusIndexValid(BusType) || Buses.size() <= static_cast<std::size_t>(BusType))
	{
		return;
	}
	FAudioConcurrencyDesc Clamped = Desc;
	Clamped.MaxVoices = std::min(Desc.MaxVoices, KMaxVoicesPerBus);
	Buses[static_cast<std::size_t>(BusType)].Concurrency = Clamped;
}

FAudioConcurrencyDesc FAudioModule::GetConcurrencyRule(EAudioBusType BusType) const
{
	const std::shared_lock Lock(Mutex);
	if (!IsBusIndexValid(BusType) || Buses.size() <= static_cast<std::size_t>(BusType))
	{
		return FAudioConcurrencyDesc{};
	}
	return Buses[static_cast<std::size_t>(BusType)].Concurrency;
}

std::uint32_t FAudioModule::GetBusVoiceCount(EAudioBusType BusType) const
{
	const std::shared_lock Lock(Mutex);
	return CountBusVoicesUnlocked(BusType);
}

std::uint32_t FAudioModule::CountBusVoicesUnlocked(EAudioBusType BusType) const
{
	std::uint32_t Count = 0;
	for (const FVoiceSlot& Voice : Voices)
	{
		if (Voice.bUsed && Voice.BusType == BusType)
		{
			++Count;
		}
	}
	return Count;
}

std::uint32_t FAudioModule::CountAudibleVoicesUnlocked(EAudioBusType BusType) const
{
	std::uint32_t Count = 0;
	for (const FVoiceSlot& Voice : Voices)
	{
		if (Voice.bUsed && !Voice.bVirtual && Voice.BusType == BusType)
		{
			++Count;
		}
	}
	return Count;
}

std::uint32_t FAudioModule::CountVirtualVoicesUnlocked(EAudioBusType BusType) const
{
	std::uint32_t Count = 0;
	for (const FVoiceSlot& Voice : Voices)
	{
		if (Voice.bUsed && Voice.bVirtual && Voice.BusType == BusType)
		{
			++Count;
		}
	}
	return Count;
}

// ---------------------------------------------------------------------------------------------
// playback
// ---------------------------------------------------------------------------------------------

FVoiceSlot* FAudioModule::VoiceAtUnlocked(FAudioVoiceHandle Voice)
{
	if (!Voice.IsValid() || Voice.Index > Voices.size())
	{
		return nullptr;
	}
	FVoiceSlot& Slot = Voices[Voice.Index - 1u];
	if (!Slot.bUsed || Slot.Generation != Voice.Generation)
	{
		return nullptr;
	}
	return &Slot;
}

const FVoiceSlot* FAudioModule::VoiceAtUnlocked(FAudioVoiceHandle Voice) const
{
	return const_cast<FAudioModule*>(this)->VoiceAtUnlocked(Voice);
}

float FAudioModule::ComputeDistanceGain(const FAudioAttenuationDesc& Attenuation,
	float DistanceMeters) noexcept
{
	const float Inner = std::max(Attenuation.InnerRadius, 0.0f);
	const float Outer = std::max(Attenuation.MaxDistance, Inner + 1.0e-3f);
	const float Rolloff = std::max(Attenuation.RolloffFactor, 0.0f);

	if (!(DistanceMeters > Inner))
	{
		return 1.0f;
	}
	if (DistanceMeters >= Outer)
	{
		return 0.0f;
	}

	// Inverse-distance fall-off (physical) times a linear taper (guarantees true silence at the
	// boundary instead of an audible step when the source crosses it).
	const float Inverse = Inner / std::max(Inner + Rolloff * (DistanceMeters - Inner), 1.0e-4f);
	const float Taper   = 1.0f - (DistanceMeters - Inner) / (Outer - Inner);
	return std::clamp(Inverse * Taper, 0.0f, 1.0f);
}

float FAudioModule::ComputeVoiceGainUnlocked(const FVoiceSlot& Voice,
	const FAudioListenerState& ListenerState) const noexcept
{
	float Gain = std::clamp(Voice.Volume, 0.0f, 16.0f);
	if (Voice.b3D)
	{
		const float Distance = (Voice.Position - ListenerState.Position).Length();
		Gain *= ComputeDistanceGain(Voice.Attenuation, Distance);
	}
	return Gain;
}

bool FAudioModule::ReserveBusSlotUnlocked(EAudioBusType BusType, std::int32_t Priority,
	bool& bOutStartVirtual)
{
	bOutStartVirtual = false;
	if (!IsBusIndexValid(BusType) || Buses.size() <= static_cast<std::size_t>(BusType))
	{
		return false;
	}
	FBusState&          Bus        = Buses[static_cast<std::size_t>(BusType)];
	const std::uint32_t MaxVoices  = Bus.Concurrency.MaxVoices;
	const std::uint32_t AudibleNow = CountAudibleVoicesUnlocked(BusType);
	if (MaxVoices == 0u || AudibleNow < MaxVoices)
	{
		return true;
	}

	switch (Bus.Concurrency.RuleType)
	{
	case EAudioConcurrencyRuleType::RejectNew:
		++Stats.NumVoicesRejected;
		return false;

	case EAudioConcurrencyRuleType::Virtualize:
	{
		// Bound the virtual population: a host that calls Play() in a loop must not grow the slot table
		// without limit. Four times the audible budget (at least 64) is far more than any real scene
		// needs for off-screen ambience, and beyond it the classic RejectNew policy applies.
		const std::uint32_t VirtualBudget =
			std::max<std::uint32_t>(MaxVoices * 4u, 64u);
		if (CountBusVoicesUnlocked(BusType) >= VirtualBudget)
		{
			++Stats.NumVoicesRejected;
			return false;
		}

		// Find the least important AUDIBLE voice: lowest priority, oldest start order on a tie.
		std::uint32_t VictimIndex    = 0u;
		bool          bFound         = false;
		std::int32_t  VictimPriority = 0;
		std::uint64_t VictimOrder    = 0u;
		for (std::size_t Index = 0; Index < Voices.size(); ++Index)
		{
			const FVoiceSlot& Voice = Voices[Index];
			if (!Voice.bUsed || Voice.bVirtual || Voice.BusType != BusType)
			{
				continue;
			}
			if (!bFound || Voice.Priority < VictimPriority
				|| (Voice.Priority == VictimPriority && Voice.StartOrder < VictimOrder))
			{
				VictimIndex    = static_cast<std::uint32_t>(Index);
				VictimPriority = Voice.Priority;
				VictimOrder    = Voice.StartOrder;
				bFound         = true;
			}
		}
		if (bFound && Priority > VictimPriority)
		{
			// The newcomer outranks an existing sound: demote that one instead of either dying.
			FVoiceSlot& Victim = Voices[VictimIndex];
			Victim.bVirtual    = true;
			Victim.VirtualFramePosition = Victim.FramePosition;
			Victim.LastGain    = 0.0f;
			return true;
		}
		// The newcomer is the least important sound on the bus: accept it as a virtual voice.
		bOutStartVirtual = true;
		return true;
	}

	case EAudioConcurrencyRuleType::StopOldest:
	case EAudioConcurrencyRuleType::StopQuietest:
	default:
		break;
	}

	// Pick the victim: the oldest start order, or the smallest current gain (ties broken by the older
	// voice, so the choice never depends on how many voices were compared). Virtual voices are NOT
	// candidate victims here: they already cost nothing, and stealing an audible slot for a virtual
	// voice would make the rule depend on population rather than on what the listener hears.
	std::uint32_t VictimIndex = 0u;
	bool          bFound      = false;
	std::uint64_t VictimOrder = 0u;
	float         VictimGain  = 0.0f;

	for (std::size_t Index = 0; Index < Voices.size(); ++Index)
	{
		const FVoiceSlot& Voice = Voices[Index];
		if (!Voice.bUsed || Voice.bVirtual || Voice.BusType != BusType)
		{
			continue;
		}
		const float Gain = ComputeVoiceGainUnlocked(Voice, Listener);
		if (!bFound)
		{
			VictimIndex = static_cast<std::uint32_t>(Index);
			VictimOrder = Voice.StartOrder;
			VictimGain  = Gain;
			bFound      = true;
			continue;
		}

		const bool bBetter = (Bus.Concurrency.RuleType == EAudioConcurrencyRuleType::StopOldest)
			? (Voice.StartOrder < VictimOrder)
			: ((Gain < VictimGain)
				|| (Gain == VictimGain && Voice.StartOrder < VictimOrder));
		if (bBetter)
		{
			VictimIndex = static_cast<std::uint32_t>(Index);
			VictimOrder = Voice.StartOrder;
			VictimGain  = Gain;
		}
	}

	if (!bFound)
	{
		return true;
	}

	StopVoiceUnlocked(Voices[VictimIndex], VictimIndex);
	++Stats.NumVoicesStolen;
	return true;
}

void FAudioModule::StopVoiceUnlocked(FVoiceSlot& Voice, std::uint32_t SlotIndex)
{
	++Voice.Generation;
	Voice.bUsed = false;
	Voice.bVirtual = false;
	Voice.Clip.reset();
	Voice.LastGain = 0.0f;
	Voice.LowPassState = 0.0f;
	Voice.VirtualFramePosition = 0.0;
	Voice.DecodeCacheBlock = KInvalidDecodeBlock;
	Voice.Binaural.Reset();
	FreeVoiceSlots.push_back(SlotIndex);
}

FAudioVoiceHandle FAudioModule::StartVoiceUnlocked(std::shared_ptr<const FStoredClip> Clip,
	EAudioBusType BusType, float Volume, float Pitch, bool bLooping, bool b3D, const FVec3& Position,
	const FAudioAttenuationDesc& Attenuation, std::int32_t Priority)
{
	if (Clip == nullptr || !IsSenderBus(BusType))
	{
		return FAudioVoiceHandle{};
	}
	bool bStartVirtual = false;
	if (!ReserveBusSlotUnlocked(BusType, Priority, bStartVirtual))
	{
		return FAudioVoiceHandle{};
	}

	std::uint32_t SlotIndex = 0u;
	if (!FreeVoiceSlots.empty())
	{
		SlotIndex = FreeVoiceSlots.back();
		FreeVoiceSlots.pop_back();
	}
	else
	{
		Voices.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Voices.size() - 1u);
	}

	FVoiceSlot& Voice = Voices[SlotIndex];
	Voice.Clip         = std::move(Clip);
	Voice.BusType      = BusType;
	Voice.Volume       = std::clamp(Volume, 0.0f, 16.0f);
	Voice.Pitch        = std::clamp(Pitch, 0.01f, 16.0f);
	Voice.bLooping     = bLooping;
	Voice.b3D          = b3D;
	Voice.Position     = Position;
	Voice.Attenuation  = Attenuation;
	Voice.Priority     = Priority;
	Voice.FramePosition = 0.0;
	Voice.VirtualFramePosition = 0.0;
	Voice.StartOrder    = ++StartCounter;
	Voice.LowPassState  = 0.0f;
	Voice.LastGain      = 0.0f;
	Voice.bVirtual      = bStartVirtual;
	Voice.DecodeCacheBlock = KInvalidDecodeBlock;
	Voice.Binaural.Reset();
	if (Voice.Clip->bCompressed)
	{
		Voice.DecodeCache.assign(static_cast<std::size_t>(Maho::KImaAdpcmBlockFrames)
			* Voice.Clip->Channels, 0.0f);
	}
	else
	{
		Voice.DecodeCache.clear();
	}
	Voice.bUsed         = true;

	return FAudioVoiceHandle{ SlotIndex + 1u, Voice.Generation };
}

FAudioVoiceHandle FAudioModule::Play3D(std::uint32_t ClipId, const FAudioPlayDesc& Desc)
{
	const std::unique_lock Lock(Mutex);
	return StartVoiceUnlocked(FindClipUnlocked(ClipId), Desc.BusType, Desc.Volume, Desc.Pitch,
		Desc.bLooping, true, Desc.Position, Desc.Attenuation, Desc.Priority);
}

FAudioVoiceHandle FAudioModule::Play2D(std::uint32_t ClipId, EAudioBusType BusType, float Volume,
	bool bLooping, float Pitch)
{
	const std::unique_lock Lock(Mutex);
	return StartVoiceUnlocked(FindClipUnlocked(ClipId), BusType, Volume, Pitch, bLooping, false,
		FVec3{}, FAudioAttenuationDesc{}, 0);
}

bool FAudioModule::StopVoice(FAudioVoiceHandle Voice)
{
	const std::unique_lock Lock(Mutex);
	if (VoiceAtUnlocked(Voice) == nullptr)
	{
		return false;
	}
	StopVoiceUnlocked(Voices[Voice.Index - 1u], Voice.Index - 1u);
	return true;
}

bool FAudioModule::SetVoicePosition(FAudioVoiceHandle Voice, const FVec3& Position)
{
	const std::unique_lock Lock(Mutex);
	FVoiceSlot*            Slot = VoiceAtUnlocked(Voice);
	if (Slot == nullptr)
	{
		return false;
	}
	Slot->Position = Position;
	return true;
}

void FAudioModule::StopAll()
{
	const std::unique_lock Lock(Mutex);
	for (std::size_t Index = 0; Index < Voices.size(); ++Index)
	{
		if (Voices[Index].bUsed)
		{
			StopVoiceUnlocked(Voices[Index], static_cast<std::uint32_t>(Index));
		}
	}
}

std::uint32_t FAudioModule::GetActiveVoiceCount() const
{
	const std::shared_lock Lock(Mutex);
	std::uint32_t          Count = 0;
	for (const FVoiceSlot& Voice : Voices)
	{
		if (Voice.bUsed)
		{
			++Count;
		}
	}
	return Count;
}

float FAudioModule::GetVoiceGain(FAudioVoiceHandle Voice) const
{
	const std::shared_lock Lock(Mutex);
	const FVoiceSlot*      Slot = VoiceAtUnlocked(Voice);
	if (Slot == nullptr || Slot->bVirtual)
	{
		// A virtual voice contributes no samples, so its live gain is exactly zero -- that is also what
		// makes "virtualisation is free" measurable from the outside.
		return 0.0f;
	}
	if (Slot->LastGain > 0.0f)
	{
		return Slot->LastGain;
	}

	// The gain is derived from the RENDER-SIDE bus state (which this function already holds the lock for),
	// not from `GetBusEffectiveGain`: the getter answers the parameter PLANE, and a voice's gain must
	// match what the last block actually multiplied by.
	if (Buses.size() < Maho::KAudioBusCount)
	{
		return 0.0f;
	}
	const FBusState& Bus = Buses[static_cast<std::size_t>(Slot->BusType)];
	if (Bus.bMuted)
	{
		return 0.0f;
	}
	const FBusState& Master = Buses[static_cast<std::size_t>(EAudioBusType::Master)];
	if (Master.bMuted)
	{
		return 0.0f;
	}
	return ComputeVoiceGainUnlocked(*Slot, Listener)
		* (Bus.Gain * Bus.DuckLevel * Master.Gain * Master.DuckLevel);
}

// ---------------------------------------------------------------------------------------------
// mixing
// ---------------------------------------------------------------------------------------------

void FAudioModule::MixBlock(float* OutStereoInterleaved, std::uint32_t FrameCount, float Dt,
	FAudioOcclusionFn OcclusionFn, void* UserData)
{
	if (OutStereoInterleaved == nullptr || FrameCount == 0u)
	{
		return;
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted || Buses.size() < Maho::KAudioBusCount)
	{
		for (std::uint32_t Index = 0; Index < FrameCount * 2u; ++Index)
		{
			OutStereoInterleaved[Index] = 0.0f;
		}
		Stats = FAudioMixStats{};
		return;
	}

	// -- block time base -------------------------------------------------------------------------
	const float FrameSeconds = (Dt > 0.0f && std::isfinite(Dt))
		? (Dt / static_cast<float>(FrameCount))
		: (1.0f / KDefaultOutputRate);
	const float OutputRate = 1.0f / FrameSeconds;

	// -- orthonormalise the listener basis -------------------------------------------------------
	FVec3 Forward = Listener.Forward.Normalized();
	if (!(Forward.LengthSq() > 0.0f))
	{
		Forward = FVec3{ 0.0f, 0.0f, -1.0f };
	}
	FVec3 Right = Listener.Right.Normalized();
	if (!(Right.LengthSq() > 0.0f))
	{
		Right = Forward.Cross(FVec3{ 0.0f, 1.0f, 0.0f });
		if (!(Right.LengthSq() > 0.0f))
		{
			Right = FVec3{ 1.0f, 0.0f, 0.0f };
		}
		Right = Right.Normalized();
	}
	// Re-derive `Right` from `Forward` so a camera roll cannot make the pan law asymmetric.
	FVec3 Up = Right.Cross(Forward).Normalized();
	if (!(Up.LengthSq() > 0.0f))
	{
		Up = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	Right = Forward.Cross(Up).Normalized();
	if (!(Right.LengthSq() > 0.0f))
	{
		Right = FVec3{ 1.0f, 0.0f, 0.0f };
	}

	// -- ducking (advanced once per block, before any gain is read) -------------------------------
	for (FAudioDuckingDesc& Ducking : Duckings)
	{
		if (!IsBusIndexValid(Ducking.TargetBusType))
		{
			continue;
		}
		FBusState&      Target = Buses[static_cast<std::size_t>(Ducking.TargetBusType)];
		// A virtual voice contributes no samples, so it must not duck anything either.
		const std::uint32_t TriggerCount = CountAudibleVoicesUnlocked(Ducking.TriggerBusType);
		const bool      bTriggered = TriggerCount > 0u;
		const float TargetLevel = bTriggered ? std::clamp(Ducking.DuckGain, 0.0f, 1.0f) : 1.0f;
		const float Ramp = bTriggered
			? ((Ducking.AttackSeconds > 0.0f) ? FrameSeconds * static_cast<float>(FrameCount)
				/ Ducking.AttackSeconds : 1.0f)
			: ((Ducking.ReleaseSeconds > 0.0f) ? FrameSeconds * static_cast<float>(FrameCount)
				/ Ducking.ReleaseSeconds : 1.0f);
		const float Step = std::clamp(Ramp, 0.0f, 1.0f);
		Target.DuckLevel += (TargetLevel - Target.DuckLevel) * Step;
		Target.DuckLevel = std::clamp(Target.DuckLevel, 0.0f, 1.0f);
	}

	// -- Wave 3: advance the virtual clocks BEFORE anything is mixed ------------------------------
	// A voice promoted at the end of this block therefore already carries this block's elapsed time,
	// which is what makes "no audible gap, no restart" a property of the arithmetic and not a hope.
	AdvanceVirtualVoicesUnlocked(FrameCount, FrameSeconds);

	// -- per-voice block constants ---------------------------------------------------------------
	struct FVoiceBlock
	{
		FVoiceSlot* Slot        = nullptr;
		float       Gain        = 0.0f;
		float       PanLeft     = KPanCenterGain;
		float       PanRight    = KPanCenterGain;
		float       LowPass     = 1.0f;
		double      Advance     = 1.0;
		std::uint32_t NumFrames = 0;
		bool        bStopAtEnd  = false;
		/// @brief Wave 3: this block is rendered through the voice's ITD/ILD delay line.
		bool        bBinaural   = false;
	};

	std::vector<FVoiceBlock> Blocks;
	Blocks.reserve(Voices.size());

	const FBusState& Master = Buses[static_cast<std::size_t>(EAudioBusType::Master)];
	const float      MasterGain = Master.bMuted ? 0.0f : Master.Gain * Master.DuckLevel;
	const bool       bBinauralMode = SpatializeMode == EAudioSpatializeModeType::BinauralItdIld;

	for (FVoiceSlot& Voice : Voices)
	{
		if (!Voice.bUsed || Voice.bVirtual || Voice.Clip == nullptr || Voice.Clip->NumFrames == 0u)
		{
			continue;
		}
		if (!IsSenderBus(Voice.BusType))
		{
			continue;
		}
		const FBusState& Bus = Buses[static_cast<std::size_t>(Voice.BusType)];
		if (Bus.bMuted)
		{
			Voice.LastGain = 0.0f;
			continue;
		}

		FVoiceBlock Block{};
		Block.Slot = &Voice;

		float Occlusion = 0.0f;
		if (Voice.b3D)
		{
			const FVec3 ToSource = Voice.Position - Listener.Position;
			const float Distance = ToSource.Length();
			const float DistanceGain = ComputeDistanceGain(Voice.Attenuation, Distance);

			FVec3 Direction = FVec3{ 0.0f, 0.0f, -1.0f };
			if (Distance > 1.0e-5f)
			{
				Direction = ToSource * (1.0f / Distance);
			}
			const float Pan = std::clamp(Direction.Dot(Right), -1.0f, 1.0f);
			if (bBinauralMode)
			{
				// ITD/ILD: the ear gains already carry the level difference, so the block only has to
				// hand the physical model a direction. `KPanCenterGain` keeps a centred source at the
				// same level it has under the equal-power law, so switching modes cannot jump loudness.
				Block.bBinaural = true;
				const float Front = std::clamp(Direction.Dot(Forward), -1.0f, 1.0f);
				Voice.Binaural.BeginBlock(
					AudioDsp::MakeBinauralTargets(BinauralDesc, Pan, Front,
						static_cast<double>(OutputRate)),
					FrameCount);
			}
			else
			{
				// Constant-power pan: `cos/sin` of a quarter turn, so the centre is 0.707 on both sides
				// and the total power stays constant as a source sweeps past the listener.
				const float Angle = (Pan * 0.5f + 0.5f) * (0.5f * Maho::KPi);
				Block.PanLeft  = std::cos(Angle);
				Block.PanRight = std::sin(Angle);
			}

			Block.Gain = std::clamp(Voice.Volume, 0.0f, 16.0f) * DistanceGain
				* Bus.Gain * Bus.DuckLevel;

			if (OcclusionFn != nullptr)
			{
				const float Raw = OcclusionFn(UserData, Listener.Position, Voice.Position);
				Occlusion = std::isfinite(Raw) ? std::clamp(Raw, 0.0f, 1.0f) : 1.0f;
			}
			if (Occlusion > 0.0f)
			{
				// A blocked path loses level AND high end. Attenuating alone makes a source behind a
				// wall sound like a quiet source in the room; the low-pass is what places it behind.
				Block.Gain *= (1.0f - KOcclusionAttenuation * Occlusion);
				const float Cutoff = KOcclusionOpenCutoffHz
					* std::pow(KOcclusionClosedCutoffHz / KOcclusionOpenCutoffHz, Occlusion);
				Block.LowPass = LowPassCoefficient(Cutoff, OutputRate);
			}
			else
			{
				Block.LowPass = 1.0f;
			}
			if (Block.bBinaural)
			{
				Block.Gain *= KPanCenterGain;
			}
		}
		else
		{
			Block.PanLeft  = KPanCenterGain;
			Block.PanRight = KPanCenterGain;
			Block.LowPass  = 1.0f;
			Block.Gain = std::clamp(Voice.Volume, 0.0f, 16.0f) * Bus.Gain * Bus.DuckLevel;
		}

		Block.NumFrames = Voice.Clip->NumFrames;
		Block.Advance   = static_cast<double>(Voice.Pitch)
			* static_cast<double>(Voice.Clip->SampleRate) * static_cast<double>(FrameSeconds);

		// What the voice is actually contributing to the listener, master gain included: this is the
		// number `StopQuietest` and `GetVoiceGain` report, so it must match what comes out.
		Voice.LastGain = Block.Gain * MasterGain;
		Blocks.push_back(Block);
	}

	// -- the sample loop, into per-bus planar scratch ---------------------------------------------
	EnsureBusScratchUnlocked(FrameCount);
	std::fill(BusScratchLeft.begin(), BusScratchLeft.end(), 0.0f);
	std::fill(BusScratchRight.begin(), BusScratchRight.end(), 0.0f);

	const std::size_t BusCount = Buses.size();
	const auto BusLeftAt = [this, FrameCount](std::size_t BusIndex) noexcept
	{
		return BusScratchLeft.data() + BusIndex * static_cast<std::size_t>(FrameCount);
	};
	const auto BusRightAt = [this, FrameCount](std::size_t BusIndex) noexcept
	{
		return BusScratchRight.data() + BusIndex * static_cast<std::size_t>(FrameCount);
	};

	for (std::uint32_t Frame = 0; Frame < FrameCount; ++Frame)
	{
		for (FVoiceBlock& Block : Blocks)
		{
			FVoiceSlot& Voice = *Block.Slot;
			if (!Voice.bUsed)
			{
				continue;
			}

			const FStoredClip& Clip = *Voice.Clip;
			if (Block.NumFrames == 0u)
			{
				continue;
			}

			if (Voice.FramePosition >= static_cast<double>(Block.NumFrames))
			{
				if (Voice.bLooping)
				{
					Voice.FramePosition = std::fmod(Voice.FramePosition,
						static_cast<double>(Block.NumFrames));
				}
				else
				{
					Block.bStopAtEnd = true;
					continue;
				}
			}

			// Linear interpolation between adjacent frames: without it a pitched voice buzzes, and
			// with it the resampler stays a two-tap FIR that any reviewer can verify by hand.
			const std::uint32_t Index0 = static_cast<std::uint32_t>(Voice.FramePosition);
			const std::uint32_t Index1 = std::min(Index0 + 1u, Block.NumFrames - 1u);
			const float Fraction = static_cast<float>(Voice.FramePosition
				- static_cast<double>(Index0));

			// One read path for both storage forms: a PCM clip indexes its float array, a compressed
			// clip decodes (at most) one 1024-frame block into the VOICE's cache. The planar sum is
			// bit-identical to the pre-Wave-3 mixer for a PCM clip because the arithmetic order is.
			const auto FrameSample = [&Clip, &Voice](std::uint32_t FrameIndex,
				std::uint32_t Channel)
			{
				if (!Clip.bCompressed)
				{
					const std::size_t Offset = static_cast<std::size_t>(FrameIndex) * Clip.Channels
						+ std::min(Channel, Clip.Channels - 1u);
					return Clip.Samples[Offset];
				}
				return ReadCompressedClipSample(Clip, FrameIndex, Channel, Voice.DecodeCache,
					Voice.DecodeCacheBlock);
			};

			float Center = 0.0f;
			if (Clip.Channels == 1u)
			{
				Center = FrameSample(Index0, 0u)
					+ (FrameSample(Index1, 0u) - FrameSample(Index0, 0u)) * Fraction;
			}
			else
			{
				Center = 0.5f * (
					(FrameSample(Index0, 0u) + (FrameSample(Index1, 0u) - FrameSample(Index0, 0u)) * Fraction)
					+ (FrameSample(Index0, 1u) + (FrameSample(Index1, 1u) - FrameSample(Index0, 1u)) * Fraction));
			}

			// One-pole low-pass, state carried across blocks so the filter never restarts.
			Voice.LowPassState += Block.LowPass * (Center - Voice.LowPassState);

			const std::size_t BusIndex = static_cast<std::size_t>(Voice.BusType);
			if (BusIndex < BusCount)
			{
				const float Sample = Voice.LowPassState * Block.Gain;
				float*      LeftOut  = BusLeftAt(BusIndex);
				float*      RightOut = BusRightAt(BusIndex);
				if (Block.bBinaural)
				{
					float EarLeft  = 0.0f;
					float EarRight = 0.0f;
					Voice.Binaural.ProcessSample(Sample, EarLeft, EarRight);
					LeftOut[Frame]  += EarLeft;
					RightOut[Frame] += EarRight;
				}
				else
				{
					LeftOut[Frame]  += Sample * Block.PanLeft;
					RightOut[Frame] += Sample * Block.PanRight;
				}
			}

			Voice.FramePosition += Block.Advance;
		}
	}

	// -- sender-bus effect chains ----------------------------------------------------------------
	for (std::size_t BusIndex = 1; BusIndex < BusCount; ++BusIndex)
	{
		FBusState& Bus = Buses[BusIndex];
		if (Bus.EffectDescs.empty())
		{
			Bus.EffectStats = FAudioEffectStats{};
			continue;
		}
		RefreshBusEffectsUnlocked(BusIndex, static_cast<double>(OutputRate));
		ProcessBusEffectsUnlocked(BusLeftAt(BusIndex), BusRightAt(BusIndex), FrameCount, Bus);
	}

	// -- master sum, master chain, output --------------------------------------------------------
	// `BusScratch` row 0 is free (no voice feeds `Master`), so the master mix gets the same planar
	// treatment as a sender bus and therefore the same effect-chain code path.
	float* MasterLeft  = BusLeftAt(0);
	float* MasterRight = BusRightAt(0);
	for (std::uint32_t Frame = 0; Frame < FrameCount; ++Frame)
	{
		float MixedLeft  = 0.0f;
		float MixedRight = 0.0f;
		for (std::size_t BusIndex = 1; BusIndex < BusCount; ++BusIndex)
		{
			MixedLeft  += BusLeftAt(BusIndex)[Frame];
			MixedRight += BusRightAt(BusIndex)[Frame];
		}
		MasterLeft[Frame]  = MixedLeft * MasterGain;
		MasterRight[Frame] = MixedRight * MasterGain;
	}
	if (!Buses[0].EffectDescs.empty())
	{
		RefreshBusEffectsUnlocked(0, static_cast<double>(OutputRate));
		ProcessBusEffectsUnlocked(MasterLeft, MasterRight, FrameCount, Buses[0]);
	}
	else
	{
		Buses[0].EffectStats = FAudioEffectStats{};
	}

	// -- telemetry, measured on the FINAL output (after the master limiter) -----------------------
	float PeakLeft  = 0.0f;
	float PeakRight = 0.0f;
	double EnergyLeft  = 0.0;
	double EnergyRight = 0.0;
	std::uint32_t NumClipped = 0;
	for (std::uint32_t Frame = 0; Frame < FrameCount; ++Frame)
	{
		const float MixedLeft  = MasterLeft[Frame];
		const float MixedRight = MasterRight[Frame];
		const float AbsLeft  = std::fabs(MixedLeft);
		const float AbsRight = std::fabs(MixedRight);
		PeakLeft  = std::max(PeakLeft, AbsLeft);
		PeakRight = std::max(PeakRight, AbsRight);
		EnergyLeft  += static_cast<double>(MixedLeft) * MixedLeft;
		EnergyRight += static_cast<double>(MixedRight) * MixedRight;
		if (AbsLeft > 1.0f || AbsRight > 1.0f)
		{
			++NumClipped;
		}
		OutStereoInterleaved[static_cast<std::size_t>(Frame) * 2u]      = MixedLeft;
		OutStereoInterleaved[static_cast<std::size_t>(Frame) * 2u + 1u] = MixedRight;
	}

	// -- retire finished voices, then promote the virtual ones -----------------------------------
	for (const FVoiceBlock& Block : Blocks)
	{
		if (!Block.bStopAtEnd || Block.Slot == nullptr)
		{
			continue;
		}
		const std::uint32_t SlotIndex = static_cast<std::uint32_t>(Block.Slot - Voices.data());
		StopVoiceUnlocked(*Block.Slot, SlotIndex);
	}
	for (std::size_t BusIndex = 1; BusIndex < BusCount; ++BusIndex)
	{
		PromoteVirtualVoicesUnlocked(static_cast<EAudioBusType>(BusIndex));
	}

	std::uint32_t VirtualCount = 0;
	for (std::size_t BusIndex = 1; BusIndex < BusCount; ++BusIndex)
	{
		VirtualCount += CountVirtualVoicesUnlocked(static_cast<EAudioBusType>(BusIndex));
	}

	const float InverseFrames = 1.0f / static_cast<float>(FrameCount);
	Stats.PeakLeft            = PeakLeft;
	Stats.PeakRight           = PeakRight;
	Stats.RmsLeft             = static_cast<float>(std::sqrt(EnergyLeft * InverseFrames));
	Stats.RmsRight            = static_cast<float>(std::sqrt(EnergyRight * InverseFrames));
	Stats.NumFramesMixed      = FrameCount;
	Stats.NumActiveVoices     = static_cast<std::uint32_t>(Blocks.size());
	Stats.NumVirtualVoices    = VirtualCount;
	Stats.NumClippedSamples   = NumClipped;
	Stats.MasterGain          = MasterGain;

	// Published last, so a lock-free reader never observes a ducking level from a half-rendered block.
	PublishDuckingLevels();
}

FAudioMixStats FAudioModule::GetStats() const
{
	const std::shared_lock Lock(Mutex);
	return Stats;
}

// =============================================================================================
// Wave 3: binaural spatialisation, submix effects, compressed clips, virtualisation
// =============================================================================================

// ---------------------------------------------------------------------------------------------
// binaural spatialisation
// ---------------------------------------------------------------------------------------------

void FAudioModule::SetSpatializeMode(EAudioSpatializeModeType Mode)
{
	if (Mode != EAudioSpatializeModeType::EqualPowerPan
		&& Mode != EAudioSpatializeModeType::BinauralItdIld)
	{
		return; // an out-of-range value is ignored, never guessed at
	}
	const std::unique_lock Lock(Mutex);
	if (SpatializeMode == Mode)
	{
		return;
	}
	SpatializeMode = Mode;
	// Leaving binaural invalidates every voice's delay line, so the next entry re-primes instead of
	// ramping away from a stale head position.
	for (FVoiceSlot& Voice : Voices)
	{
		Voice.Binaural.Reset();
	}
}

EAudioSpatializeModeType FAudioModule::GetSpatializeMode() const
{
	const std::shared_lock Lock(Mutex);
	return SpatializeMode;
}

void FAudioModule::SetBinauralConfig(const FAudioBinauralDesc& Desc)
{
	FAudioBinauralDesc Clamped = Desc;
	Clamped.HeadWidthMeters = std::clamp(Desc.HeadWidthMeters, 0.01f, 2.0f);
	Clamped.SpeedOfSoundMetersPerSecond = std::clamp(Desc.SpeedOfSoundMetersPerSecond, 100.0f,
		2000.0f);
	Clamped.IldDepth = std::clamp(Desc.IldDepth, 0.0f, 1.0f);
	Clamped.IldMaxCutoffHz = std::clamp(Desc.IldMaxCutoffHz, 200.0f, 20000.0f);
	Clamped.IldMinCutoffHz = std::clamp(Desc.IldMinCutoffHz, 200.0f, Clamped.IldMaxCutoffHz);
	Clamped.RearCutoffHz   = std::clamp(Desc.RearCutoffHz, 200.0f, Clamped.IldMaxCutoffHz);
	Clamped.PinnaReflectionGain = std::clamp(Desc.PinnaReflectionGain, 0.0f, 1.0f);
	Clamped.PinnaReflectionSamples = std::clamp<std::uint32_t>(Desc.PinnaReflectionSamples, 1u,
		8u);

	const std::unique_lock Lock(Mutex);
	BinauralDesc = Clamped;
}

FAudioBinauralDesc FAudioModule::GetBinauralConfig() const
{
	const std::shared_lock Lock(Mutex);
	return BinauralDesc;
}

// ---------------------------------------------------------------------------------------------
// submix effect chains, convolution reverb and limiter
// ---------------------------------------------------------------------------------------------

bool FAudioModule::SetBusEffectChain(EAudioBusType BusType, std::span<const FAudioEffectDesc> Effects)
{
	if (!IsBusIndexValid(BusType) || Effects.size() > KMaxEffectsPerBus)
	{
		return false;
	}

	std::vector<FAudioEffectDesc> Copy(Effects.begin(), Effects.end());
	for (const FAudioEffectDesc& Desc : Copy)
	{
		switch (Desc.Type)
		{
		case EAudioEffectType::BiquadFilter:
			if (!std::isfinite(Desc.FrequencyHz) || !(Desc.FrequencyHz > 0.0f)
				|| !std::isfinite(Desc.Q) || !(Desc.Q > 0.0f)
				|| !std::isfinite(Desc.GainDb))
			{
				return false;
			}
			break;
		case EAudioEffectType::CompressorLimiter:
			if (!std::isfinite(Desc.ThresholdDb) || Desc.ThresholdDb > 0.0f
				|| !std::isfinite(Desc.Ratio) || !(Desc.Ratio >= 1.0f)
				|| !std::isfinite(Desc.KneeDb) || Desc.KneeDb < 0.0f
				|| !std::isfinite(Desc.LookaheadSeconds) || Desc.LookaheadSeconds < 0.0f
				|| !std::isfinite(Desc.ReleaseSeconds) || !(Desc.ReleaseSeconds > 0.0f)
				|| !std::isfinite(Desc.AttackSeconds) || Desc.AttackSeconds < 0.0f
				|| !std::isfinite(Desc.MakeupGainDb))
			{
				return false;
			}
			break;
		case EAudioEffectType::ConvolutionReverb:
			if (!std::isfinite(Desc.DryLevel) || Desc.DryLevel < 0.0f
				|| !std::isfinite(Desc.WetLevel) || Desc.WetLevel < 0.0f)
			{
				return false;
			}
			break;
		default:
			return false;
		}
	}

	const std::unique_lock Lock(Mutex);
	if (Buses.size() <= static_cast<std::size_t>(BusType))
	{
		return false;
	}
	for (const FAudioEffectDesc& Desc : Copy)
	{
		if (Desc.Type == EAudioEffectType::ConvolutionReverb && Desc.ImpulseResponseId != 0u
			&& ImpulseResponses.find(Desc.ImpulseResponseId) == ImpulseResponses.end())
		{
			return false; // a chain may not reference an IR that does not exist yet
		}
	}

	FBusState& Bus = Buses[static_cast<std::size_t>(BusType)];
	Bus.EffectDescs       = std::move(Copy);
	Bus.Effects.clear();
	Bus.EffectSampleRate  = 0.0;
	Bus.EffectStats       = FAudioEffectStats{};
	Bus.bEffectsDirty     = true;
	return true;
}

void FAudioModule::ClearBusEffects(EAudioBusType BusType)
{
	if (!IsBusIndexValid(BusType))
	{
		return;
	}
	const std::unique_lock Lock(Mutex);
	if (Buses.size() <= static_cast<std::size_t>(BusType))
	{
		return;
	}
	FBusState& Bus = Buses[static_cast<std::size_t>(BusType)];
	Bus.EffectDescs.clear();
	Bus.Effects.clear();
	Bus.EffectSampleRate = 0.0;
	Bus.EffectStats      = FAudioEffectStats{};
	Bus.bEffectsDirty    = false;
}

std::uint32_t FAudioModule::GetBusEffectCount(EAudioBusType BusType) const
{
	if (!IsBusIndexValid(BusType))
	{
		return 0u;
	}
	const std::shared_lock Lock(Mutex);
	if (Buses.size() <= static_cast<std::size_t>(BusType))
	{
		return 0u;
	}
	return static_cast<std::uint32_t>(Buses[static_cast<std::size_t>(BusType)].EffectDescs.size());
}

FAudioEffectStats FAudioModule::GetBusEffectStats(EAudioBusType BusType) const
{
	if (!IsBusIndexValid(BusType))
	{
		return FAudioEffectStats{};
	}
	const std::shared_lock Lock(Mutex);
	if (Buses.size() <= static_cast<std::size_t>(BusType))
	{
		return FAudioEffectStats{};
	}
	return Buses[static_cast<std::size_t>(BusType)].EffectStats;
}

bool FAudioModule::RegisterImpulseResponse(std::uint32_t ImpulseResponseId, std::uint32_t SampleRate,
	std::span<const float> Samples)
{
	if (ImpulseResponseId == 0u || SampleRate < KMinSampleRate || SampleRate > KMaxSampleRate
		|| Samples.empty())
	{
		return false;
	}
	// At most four seconds of IR, and never more raw samples than the DSP unit can partition.
	if (static_cast<double>(Samples.size()) > 4.0 * static_cast<double>(SampleRate)
		|| Samples.size() > static_cast<std::size_t>(Maho::AudioDsp::KMaxImpulseResponseFrames) * 4u)
	{
		return false;
	}
	for (const float Sample : Samples)
	{
		if (!std::isfinite(Sample))
		{
			return false;
		}
	}

	FStoredImpulseResponse Stored;
	Stored.SampleRate = SampleRate;
	Stored.Samples.assign(Samples.begin(), Samples.end());

	const std::unique_lock Lock(Mutex);
	ImpulseResponses[ImpulseResponseId] = std::move(Stored);
	return true;
}

bool FAudioModule::UnregisterImpulseResponse(std::uint32_t ImpulseResponseId)
{
	const std::unique_lock Lock(Mutex);
	// Chains that still reference the id keep the processor they already built; a rebuild (rate change)
	// falls back to the preset, which is the documented behaviour of a missing IR.
	return ImpulseResponses.erase(ImpulseResponseId) > 0u;
}

std::uint32_t FAudioModule::GetImpulseResponseCount() const
{
	const std::shared_lock Lock(Mutex);
	return static_cast<std::uint32_t>(ImpulseResponses.size());
}

// ---------------------------------------------------------------------------------------------
// IMA-ADPCM compressed streaming clips
// ---------------------------------------------------------------------------------------------

bool FAudioModule::RegisterCompressedClip(std::uint32_t ClipId, std::uint32_t SampleRate,
	std::uint32_t Channels, std::span<const float> Samples)
{
	if (SampleRate < KMinSampleRate || SampleRate > KMaxSampleRate)
	{
		return false;
	}
	if (Channels == 0u || Channels > KMaxClipChannels)
	{
		return false;
	}
	if (Samples.empty() || (Samples.size() % Channels) != 0u)
	{
		return false;
	}
	const std::size_t NumFrames = Samples.size() / Channels;
	if (NumFrames == 0u || NumFrames > KMaxClipFrames)
	{
		return false;
	}
	for (const float Sample : Samples)
	{
		if (!std::isfinite(Sample))
		{
			return false; // one NaN sample would poison the predictor chain for the whole block
		}
	}

	auto Stored = std::make_shared<FStoredClip>();
	Stored->SampleRate = SampleRate;
	Stored->Channels   = Channels;
	Stored->NumFrames  = static_cast<std::uint32_t>(NumFrames);
	Stored->bCompressed = true;
	Stored->NumBlocks = (static_cast<std::uint32_t>(NumFrames) + Maho::KImaAdpcmBlockFrames - 1u)
		/ Maho::KImaAdpcmBlockFrames;

	const std::uint64_t EncodedBytes =
		Maho::ImaAdpcmEncodedBytes(static_cast<std::uint32_t>(NumFrames), Channels);
	if (EncodedBytes == 0u || EncodedBytes > 0x7FFFFFFFull)
	{
		return false;
	}
	Stored->Encoded.assign(static_cast<std::size_t>(EncodedBytes), 0u);
	if (AudioDsp::EncodeImaAdpcmFloat(Samples.data(), static_cast<std::uint32_t>(NumFrames), Channels,
			Stored->Encoded.data(), EncodedBytes)
		!= EncodedBytes)
	{
		return false;
	}
	// `Stored->Samples` is deliberately left empty: the float expansion never happens.

	const std::unique_lock Lock(Mutex);
	Clips[ClipId] = std::move(Stored);
	return true;
}

std::uint32_t FAudioModule::EncodeImaAdpcm(std::span<const std::int16_t> Pcm,
	std::uint32_t Channels, std::span<std::uint8_t> OutEncoded) const
{
	if (Channels == 0u || Channels > KMaxClipChannels || Pcm.empty()
		|| (Pcm.size() % Channels) != 0u || OutEncoded.empty())
	{
		return 0u;
	}
	const std::size_t NumFrames = Pcm.size() / Channels;
	if (NumFrames > KMaxClipFrames)
	{
		return 0u;
	}
	return AudioDsp::EncodeImaAdpcm(Pcm.data(), static_cast<std::uint32_t>(NumFrames), Channels,
		OutEncoded.data(), static_cast<std::uint64_t>(OutEncoded.size()));
}

bool FAudioModule::DecodeImaAdpcmBlock(std::span<const std::uint8_t> Encoded, std::uint32_t Channels,
	std::uint32_t TotalFrames, std::uint32_t BlockIndex, std::span<std::int16_t> OutPcm) const
{
	if (Channels == 0u || Channels > KMaxClipChannels || Encoded.empty() || OutPcm.empty())
	{
		return false;
	}
	const std::uint64_t Required = Maho::ImaAdpcmEncodedBytes(TotalFrames, Channels);
	if (static_cast<std::uint64_t>(Encoded.size()) < Required)
	{
		return false;
	}
	const std::uint64_t Start = static_cast<std::uint64_t>(BlockIndex)
		* Maho::KImaAdpcmBlockFrames;
	if (Start >= TotalFrames)
	{
		return false;
	}
	const std::uint32_t Frames = static_cast<std::uint32_t>(
		std::min<std::uint64_t>(Maho::KImaAdpcmBlockFrames,
			static_cast<std::uint64_t>(TotalFrames) - Start));
	if (OutPcm.size() < static_cast<std::size_t>(Frames) * Channels)
	{
		return false;
	}
	std::uint32_t Decoded = 0;
	return AudioDsp::DecodeImaAdpcmBlock(Encoded.data(),
			static_cast<std::uint64_t>(Encoded.size()), Channels, TotalFrames, BlockIndex,
			OutPcm.data(), Decoded)
		&& Decoded == Frames;
}

FAudioCompressedClipStats FAudioModule::GetCompressedClipStats(std::uint32_t ClipId) const
{
	FAudioCompressedClipStats Result{};
	const std::shared_lock Lock(Mutex);
	const auto             Found = Clips.find(ClipId);
	if (Found == Clips.end() || Found->second == nullptr || !Found->second->bCompressed)
	{
		return Result;
	}
	const FStoredClip& Clip = *Found->second;
	Result.NumFrames       = Clip.NumFrames;
	Result.Channels        = Clip.Channels;
	Result.BlockFrames     = Maho::KImaAdpcmBlockFrames;
	Result.NumBlocks       = Clip.NumBlocks;
	Result.CompressedBytes = static_cast<std::uint64_t>(Clip.Encoded.size());
	Result.Pcm16Bytes      = static_cast<std::uint64_t>(Clip.NumFrames) * Clip.Channels * 2u;
	Result.FloatBytes      = static_cast<std::uint64_t>(Clip.NumFrames) * Clip.Channels * 4u;
	Result.CompressionRatio = Result.CompressedBytes > 0u
		? static_cast<float>(static_cast<double>(Result.Pcm16Bytes)
			/ static_cast<double>(Result.CompressedBytes))
		: 0.0f;
	return Result;
}

// ---------------------------------------------------------------------------------------------
// voice virtualisation
// ---------------------------------------------------------------------------------------------

std::uint32_t FAudioModule::GetVirtualVoiceCount(EAudioBusType BusType) const
{
	if (!IsBusIndexValid(BusType))
	{
		return 0u;
	}
	const std::shared_lock Lock(Mutex);
	return CountVirtualVoicesUnlocked(BusType);
}

EAudioVoiceStateType FAudioModule::GetVoiceState(FAudioVoiceHandle Voice) const
{
	const std::shared_lock Lock(Mutex);
	const FVoiceSlot*      Slot = VoiceAtUnlocked(Voice);
	if (Slot == nullptr)
	{
		return EAudioVoiceStateType::Stopped;
	}
	return Slot->bVirtual ? EAudioVoiceStateType::Virtual : EAudioVoiceStateType::Audible;
}

bool FAudioModule::SetVoicePriority(FAudioVoiceHandle Voice, std::int32_t Priority)
{
	const std::unique_lock Lock(Mutex);
	FVoiceSlot*            Slot = VoiceAtUnlocked(Voice);
	if (Slot == nullptr)
	{
		return false;
	}
	Slot->Priority = Priority;
	// A raised virtual voice may now be the most important one waiting, so re-run the promotion pass
	// for its bus. This only ever fills a FREE audible slot; it never evicts a playing sound.
	PromoteVirtualVoicesUnlocked(Slot->BusType);
	return true;
}

double FAudioModule::GetVoicePlaybackPositionFrames(FAudioVoiceHandle Voice) const
{
	const std::shared_lock Lock(Mutex);
	const FVoiceSlot*      Slot = VoiceAtUnlocked(Voice);
	if (Slot == nullptr)
	{
		return 0.0;
	}
	return Slot->bVirtual ? Slot->VirtualFramePosition : Slot->FramePosition;
}

// ---------------------------------------------------------------------------------------------
// Wave 3 internals
// ---------------------------------------------------------------------------------------------

void FAudioModule::EnsureBusScratchUnlocked(std::uint32_t FrameCount)
{
	const std::size_t Needed = static_cast<std::size_t>(Maho::KAudioBusCount) * FrameCount;
	if (BusScratchFrames == FrameCount && BusScratchLeft.size() == Needed
		&& BusScratchRight.size() == Needed)
	{
		return;
	}
	BusScratchFrames = FrameCount;
	BusScratchLeft.assign(Needed, 0.0f);
	BusScratchRight.assign(Needed, 0.0f);
}

void FAudioModule::PromoteVirtualVoicesUnlocked(EAudioBusType BusType)
{
	if (!IsBusIndexValid(BusType) || Buses.size() <= static_cast<std::size_t>(BusType))
	{
		return;
	}
	const std::uint32_t MaxVoices = Buses[static_cast<std::size_t>(BusType)].Concurrency.MaxVoices;
	if (MaxVoices == 0u)
	{
		return;
	}
	for (;;)
	{
		if (CountAudibleVoicesUnlocked(BusType) >= MaxVoices)
		{
			return;
		}
		// Highest priority first; an older start order wins a tie, so the choice is deterministic.
		std::size_t   BestIndex    = 0u;
		bool          bFound       = false;
		std::int32_t  BestPriority = 0;
		std::uint64_t BestOrder    = 0u;
		for (std::size_t Index = 0; Index < Voices.size(); ++Index)
		{
			const FVoiceSlot& Voice = Voices[Index];
			if (!Voice.bUsed || !Voice.bVirtual || Voice.BusType != BusType)
			{
				continue;
			}
			if (!bFound || Voice.Priority > BestPriority
				|| (Voice.Priority == BestPriority && Voice.StartOrder < BestOrder))
			{
				BestIndex    = Index;
				BestPriority = Voice.Priority;
				BestOrder    = Voice.StartOrder;
				bFound       = true;
			}
		}
		if (!bFound)
		{
			return;
		}
		FVoiceSlot& Voice = Voices[BestIndex];
		Voice.bVirtual    = false;
		// The clock is the truth: the voice resumes at exactly where it would have been, which is what
		// "seamless" means -- it neither restarts nor skips a beat.
		Voice.FramePosition = Voice.VirtualFramePosition;
		Voice.LowPassState  = 0.0f;
		Voice.LastGain      = 0.0f;
		Voice.Binaural.Reset();
	}
}

void FAudioModule::AdvanceVirtualVoicesUnlocked(std::uint32_t FrameCount, float FrameSeconds)
{
	for (std::size_t Index = 0; Index < Voices.size(); ++Index)
	{
		FVoiceSlot& Voice = Voices[Index];
		if (!Voice.bUsed || !Voice.bVirtual || Voice.Clip == nullptr)
		{
			continue;
		}
		const std::uint32_t NumFrames = Voice.Clip->NumFrames;
		if (NumFrames == 0u)
		{
			continue;
		}
		const double Advance = static_cast<double>(Voice.Pitch)
			* static_cast<double>(Voice.Clip->SampleRate) * static_cast<double>(FrameSeconds)
			* static_cast<double>(FrameCount);
		Voice.VirtualFramePosition += Advance;
		if (Voice.VirtualFramePosition >= static_cast<double>(NumFrames))
		{
			if (Voice.bLooping)
			{
				Voice.VirtualFramePosition = std::fmod(Voice.VirtualFramePosition,
					static_cast<double>(NumFrames));
			}
			else
			{
				// A one-shot that ends while virtual ends exactly as it would have while audible.
				StopVoiceUnlocked(Voice, static_cast<std::uint32_t>(Index));
			}
		}
	}
}

void FAudioModule::RefreshBusEffectsUnlocked(std::size_t BusIndex, double OutputRate)
{
	if (Buses.size() <= BusIndex)
	{
		return;
	}
	FBusState&  Bus          = Buses[BusIndex];
	const bool  bRateChanged = std::fabs(Bus.EffectSampleRate - OutputRate) > 0.5;
	if (!Bus.bEffectsDirty && !bRateChanged)
	{
		return;
	}

	Bus.Effects.clear();
	Bus.EffectSampleRate = OutputRate;
	Bus.EffectStats      = FAudioEffectStats{};
	Bus.bEffectsDirty    = false;
	if (Bus.EffectDescs.empty())
	{
		return;
	}

	Bus.Effects.resize(Bus.EffectDescs.size());
	std::vector<float> PresetImpulse;
	std::uint32_t      Enabled  = 0u;
	std::uint32_t      Latency  = 0u;
	for (std::size_t Index = 0; Index < Bus.EffectDescs.size(); ++Index)
	{
		const FAudioEffectDesc& Desc = Bus.EffectDescs[Index];
		if (!Desc.bEnabled)
		{
			continue;
		}
		const float*  IrSamples = nullptr;
		std::uint32_t IrFrames  = 0u;
		double        IrRate    = OutputRate;
		if (Desc.Type == EAudioEffectType::ConvolutionReverb)
		{
			if (Desc.ImpulseResponseId != 0u)
			{
				const auto Found = ImpulseResponses.find(Desc.ImpulseResponseId);
				if (Found != ImpulseResponses.end() && !Found->second.Samples.empty())
				{
					IrSamples = Found->second.Samples.data();
					IrFrames  = static_cast<std::uint32_t>(Found->second.Samples.size());
					IrRate    = static_cast<double>(Found->second.SampleRate);
				}
			}
			if (IrSamples == nullptr)
			{
				// No (or a since-unregistered) IR: the built-in room is the documented fallback.
				AudioDsp::GenerateReverbImpulse(Desc.ReverbPresetType, OutputRate, PresetImpulse);
				IrSamples = PresetImpulse.data();
				IrFrames  = static_cast<std::uint32_t>(PresetImpulse.size());
				IrRate    = OutputRate;
			}
		}
		Bus.Effects[Index].Configure(Desc, OutputRate, IrSamples, IrFrames, IrRate);
		if (Bus.Effects[Index].IsConfigured())
		{
			++Enabled;
			Latency += Bus.Effects[Index].LatencyFrames();
		}
	}
	Bus.EffectStats.NumEffects    = Enabled;
	Bus.EffectStats.LatencyFrames = Latency;
}

void FAudioModule::ProcessBusEffectsUnlocked(float* Left, float* Right, std::uint32_t FrameCount,
	FBusState& Bus)
{
	FAudioEffectStats NewStats{};
	std::uint32_t     Latency = 0u;
	for (AudioDsp::FEffectProcessor& Effect : Bus.Effects)
	{
		Effect.ResetMeters();
		Latency += Effect.LatencyFrames();
		if (Effect.IsConfigured())
		{
			++NewStats.NumEffects;
		}
	}
	NewStats.LatencyFrames = Latency;

	float PeakInput = 0.0f;
	for (std::uint32_t Frame = 0; Frame < FrameCount; ++Frame)
	{
		PeakInput = std::max(PeakInput,
			std::max(std::fabs(Left[Frame]), std::fabs(Right[Frame])));
	}
	NewStats.PeakInput = PeakInput;

	for (std::uint32_t Frame = 0; Frame < FrameCount; ++Frame)
	{
		float SampleLeft  = Left[Frame];
		float SampleRight = Right[Frame];
		for (AudioDsp::FEffectProcessor& Effect : Bus.Effects)
		{
			if (Effect.IsConfigured())
			{
				Effect.Process(SampleLeft, SampleRight);
			}
		}
		Left[Frame]  = SampleLeft;
		Right[Frame] = SampleRight;
	}

	float PeakOutput = 0.0f;
	for (std::uint32_t Frame = 0; Frame < FrameCount; ++Frame)
	{
		PeakOutput = std::max(PeakOutput,
			std::max(std::fabs(Left[Frame]), std::fabs(Right[Frame])));
	}
	NewStats.PeakOutput = PeakOutput;

	float         Reduction = 0.0f;
	std::uint32_t Guards    = 0u;
	for (const AudioDsp::FEffectProcessor& Effect : Bus.Effects)
	{
		Reduction = std::max(Reduction, Effect.MaxGainReductionDb());
		Guards += Effect.NumCeilingGuards();
	}
	NewStats.MaxGainReductionDb = Reduction;
	NewStats.NumCeilingGuards   = Guards;
	Bus.EffectStats             = NewStats;
}

// =============================================================================================
// Device backend: the runtime, the render thread, and the four public entry points
// =============================================================================================

namespace
{

/// @brief Everything one device session owns, in one object with one lifetime.
///
/// The module holds it through a `unique_ptr` guarded by `DeviceMutex`, so `StopAudioDevice` can detach
/// it (making every later `PostDeviceCommand` a no-op) and then join without holding the mixer lock.
struct FAudioDeviceRuntime
{
	Maho::FAudioDeviceConfig        Config{};
	std::uint32_t                   BufferFrames = 512;
	std::uint32_t                   SampleRate   = 48000;
	TSpscQueue<FAudioDeviceCommand> Commands;
	FAudioPcmRing                   PcmRing;
	/// @brief Scratch block the mixer writes into before it is published to the ring.
	std::vector<float>              Staging;
	std::thread                     Thread;
	std::atomic<bool>               bStopRequested{ false };
	std::atomic<bool>               bBackendReady{ false };
#if defined(_WIN32)
	/// @brief Signalled by `RequestStop`, so the silent pump wakes in microseconds instead of waiting out
	///        an OS timer tick. This is what keeps the stop latency well under the 100 ms contract.
	void* StopEvent = nullptr;

	~FAudioDeviceRuntime()
	{
		if (StopEvent != nullptr)
		{
			(void)CloseHandle(StopEvent);
			StopEvent = nullptr;
		}
	}
#endif

	void RequestStop() noexcept
	{
		bStopRequested.store(true, std::memory_order_release);
#if defined(_WIN32)
		if (StopEvent != nullptr)
		{
			(void)SetEvent(StopEvent);
		}
#endif
	}

	/// @brief True when the CALLER is the render thread itself (which can only happen by misuse).
	[[nodiscard]] bool IsRenderThread() const noexcept
	{
		return Thread.joinable() && Thread.get_id() == std::this_thread::get_id();
	}

	/// @brief Joins the render thread. Returns `false` if the caller IS the render thread.
	///
	/// Self-joining would throw `std::system_error`, and detaching would let the runtime be destroyed
	/// under a thread that is still executing inside it. Neither can happen in this file (the render
	/// thread never calls `StopAudioDevice`), so the caller responds by leaking the runtime instead of
	/// freeing a stack that is still in use.
	[[nodiscard]] bool Join() noexcept
	{
		if (!Thread.joinable())
		{
			return true;
		}
		if (IsRenderThread())
		{
			return false;
		}
		Thread.join();
		return true;
	}
};

/// @brief Mixes exactly one block through the DETERMINISTIC offline path and publishes it to the ring.
///
/// This is the whole reason the device path cannot drift from the offline path: the audio thread calls
/// the very same `MixBlock` a test calls, with `Dt == BufferFrames / SampleRate` (one sample per frame
/// at pitch 1). `false` means the ring refused the block, which the caller counts as an underrun.
[[nodiscard]] bool RenderOneBlockIntoRing(FAudioModule& Audio, FAudioDeviceRuntime& Runtime)
{
	const float Dt = static_cast<float>(static_cast<double>(Runtime.BufferFrames)
		/ static_cast<double>(Runtime.SampleRate));
	Audio.MixBlock(Runtime.Staging.data(), Runtime.BufferFrames, Dt, nullptr, nullptr);
	Audio.AddDeviceRenderCallback();
	return Runtime.PcmRing.PushFrames(Runtime.Staging.data(), Runtime.BufferFrames);
}

#if defined(_WIN32)

/// @brief Fills the device's free space from the ring. Returns `false` when the stream is gone.
///
/// The device buffer is drained in chunks no larger than half the ring: a 10 ms device buffer can be
/// bigger than a deliberately small render ring, and `GetBuffer`/`ReleaseBuffer` pairs are cheap.
[[nodiscard]] bool FeedWasapiDevice(FAudioModule& Audio, FAudioDeviceRuntime& Runtime,
	FAudioWasapiClient& Wasapi)
{
	// The event is the clock. A timeout only means "the device did not ask for data", which is normal
	// when the host is paused -- it is never an error and never an underrun. The timeout also bounds how
	// long `StopAudioDevice` can wait for the join, so it is kept around one block period.
	if (!Wasapi.WaitForSpace(10u))
	{
		return true;
	}
	std::uint32_t Padding = 0;
	if (!Wasapi.GetPaddingFrames(Padding))
	{
		return false;
	}
	if (Padding >= Wasapi.DeviceBufferFrames)
	{
		return true;
	}
	std::uint32_t       Remaining = Wasapi.DeviceBufferFrames - Padding;
	const std::uint32_t MaxChunk  = std::max(2u, Runtime.PcmRing.FrameCapacity() / 2u);
	while (Remaining > 0u)
	{
		const std::uint32_t Chunk = std::min(Remaining, MaxChunk);
		while (Runtime.PcmRing.FrameCount() < Chunk)
		{
			if (!RenderOneBlockIntoRing(Audio, Runtime))
			{
				Audio.AddDeviceUnderrun();
				break;
			}
		}
		unsigned char* Data = nullptr;
		if (!Wasapi.AcquireBuffer(Chunk, &Data))
		{
			return false;
		}
		const std::uint32_t Real = Runtime.PcmRing.PopFrames(reinterpret_cast<float*>(Data), Chunk);
		if (Real < Chunk)
		{
			Audio.AddDeviceUnderrun();
		}
		if (!Wasapi.ReleaseBuffer(Chunk))
		{
			return false;
		}
		Audio.AddDeviceOutputFrames(Chunk);
		Remaining -= Chunk;
	}
	return true;
}

#endif // _WIN32

/// @brief The independent audio render thread: apply commands, render ahead, feed the sink, pace.
void RunAudioDeviceThread(FAudioModule& Audio, FAudioDeviceRuntime& Runtime)
{
	bool bWasapiAlive = false;
#if defined(_WIN32)
	FAudioWasapiClient Wasapi;
	if (Runtime.Config.BackendType == Maho::EAudioDeviceBackendType::Wasapi)
	{
		bWasapiAlive = Wasapi.Open(Runtime.SampleRate, Runtime.BufferFrames);
		if (!bWasapiAlive)
		{
			// A partially opened stream (COM objects, an event handle) must be released even though we
			// never reached `Start`, or every failed probe would pin a COM reference for the session.
			Wasapi.Close();
			// A headless box, a disabled endpoint or an exclusive-mode hog: this is a supported
			// configuration, not a failure to start.
			MAHO_LOG_WARN("Audio",
				"WASAPI device unavailable; falling back to the NullSilent render pump (rate {} Hz, "
				"block {} frames)",
				Runtime.SampleRate, Runtime.BufferFrames);
		}
	}
	Audio.SetActiveDeviceBackend(bWasapiAlive ? Maho::EAudioDeviceBackendType::Wasapi
											  : Maho::EAudioDeviceBackendType::NullSilent);
#else
	Audio.SetActiveDeviceBackend(Maho::EAudioDeviceBackendType::NullSilent);
#endif
	Runtime.bBackendReady.store(true, std::memory_order_release);

	// The silent pump's clock: one block per `BufferFrames / SampleRate` seconds, anchored to a monotonic
	// deadline so a coarse OS timer cannot make the pump drift (it catches up instead of slowing down).
	const std::chrono::steady_clock::duration Period =
		std::chrono::duration_cast<std::chrono::steady_clock::duration>(
			std::chrono::duration<double>(static_cast<double>(Runtime.BufferFrames)
				/ static_cast<double>(Runtime.SampleRate)));
	std::chrono::steady_clock::time_point NextDeadline = std::chrono::steady_clock::now();

	while (!Runtime.bStopRequested.load(std::memory_order_acquire))
	{
		// -- 1) apply the parameter plane, bounded so a flood cannot stretch a callback ------------
		std::uint32_t       Drained = 0;
		FAudioDeviceCommand Command{};
		while (Drained < KMaxCommandsPerBlock && Runtime.Commands.Pop(Command))
		{
			Audio.ApplyDeviceCommand(Command);
			++Drained;
		}

		// -- 2) render AHEAD: the ring must already hold a full block before the sink asks for one.
		//       This is what makes an underrun a reportable anomaly instead of an audible click.
		while (Runtime.PcmRing.FrameCount() < Runtime.BufferFrames)
		{
			if (!RenderOneBlockIntoRing(Audio, Runtime))
			{
				Audio.AddDeviceUnderrun();
				break;
			}
		}

		// -- 3) hand one block to the sink ---------------------------------------------------------
#if defined(_WIN32)
		if (bWasapiAlive)
		{
			if (!FeedWasapiDevice(Audio, Runtime, Wasapi))
			{
				// The endpoint was invalidated (unplugged, format change, driver reset). Degrade to the
				// silent pump and keep the engine alive: a hot-unplug must never kill the process.
				MAHO_LOG_WARN("Audio", "WASAPI stream lost; continuing on the NullSilent render pump");
				Wasapi.Close();
				bWasapiAlive = false;
				Audio.SetActiveDeviceBackend(Maho::EAudioDeviceBackendType::NullSilent);
			}
			continue; // the device event IS the clock: no sleep on this path
		}
#endif
		{
			const std::uint32_t Consumed =
				Runtime.PcmRing.PopFrames(Runtime.Staging.data(), Runtime.BufferFrames);
			if (Consumed < Runtime.BufferFrames)
			{
				Audio.AddDeviceUnderrun();
			}
			Audio.AddDeviceOutputFrames(Consumed);
		}

		// -- 4) pace the silent pump ---------------------------------------------------------------
		NextDeadline += Period;
		const std::chrono::steady_clock::time_point Now = std::chrono::steady_clock::now();
		if (Now < NextDeadline)
		{
			// Sleeping on the STOP EVENT (rather than on the clock) is what makes `StopAudioDevice`
			// return in microseconds: the wait ends the instant `RequestStop` signals, and the timeout is
			// only there to release us at the next block boundary.
#if defined(_WIN32)
			if (Runtime.StopEvent != nullptr)
			{
				const long long RemainingMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					NextDeadline - Now).count();
				(void)WaitForSingleObject(Runtime.StopEvent,
					static_cast<unsigned long>(std::max(1ll, RemainingMs)));
			}
			else
#endif
			{
				std::this_thread::sleep_until(NextDeadline);
			}
		}
		else if (Now - NextDeadline > 4 * Period)
		{
			// A long stall (debugger, hibernation) must not produce a burst of catch-up blocks.
			NextDeadline = Now;
		}
	}

#if defined(_WIN32)
	if (bWasapiAlive)
	{
		Wasapi.Close();
	}
#else
	(void)bWasapiAlive;
#endif
}

} // namespace

// ---------------------------------------------------------------------------------------------
// device backend -- public entry points
// ---------------------------------------------------------------------------------------------

FAudioModule::~FAudioModule()
{
	// A host that unloads the DLL without calling `Shutdown` (or a test that forgets to) must still not
	// leak a render thread: this join is the last line of defence, and it is why `Shutdown` and the
	// destructor both route through `StopAudioDevice`.
	StopAudioDevice();
}

bool FAudioModule::StartAudioDevice(const Maho::FAudioDeviceConfig& Config)
{
	if (!IsStarted())
	{
		MAHO_LOG_ERROR("Audio", "StartAudioDevice was called before Startup; no mixer to render");
		return false;
	}
	if (Config.BackendType == Maho::EAudioDeviceBackendType::None)
	{
		MAHO_LOG_WARN("Audio", "StartAudioDevice(BackendType = None) is a no-op; use MixBlock offline");
		return false;
	}
	{
		const std::lock_guard DeviceLock(DeviceMutex);
		if (bDeviceRunning.load(std::memory_order_relaxed) || DeviceRuntime != nullptr)
		{
			MAHO_LOG_WARN("Audio", "a device is already running; StopAudioDevice must precede a restart");
			return false;
		}
	}

	const Maho::FAudioDeviceConfig Sanitized = SanitizeDeviceConfig(Config);
	auto                           Runtime   = std::make_unique<FAudioDeviceRuntime>();
	Runtime->Config            = Sanitized;
	Runtime->BufferFrames      = Sanitized.BufferFrames;
	Runtime->SampleRate        = Sanitized.SampleRate;
	Runtime->Commands.Reset(KDeviceCommandCapacity);
	Runtime->PcmRing.Reset(Sanitized.RingBufferFrames);
	Runtime->Staging.assign(static_cast<std::size_t>(Runtime->BufferFrames) * 2u, 0.0f);
#if defined(_WIN32)
	// A manual-reset, initially-unsignalled event: creation failure is not fatal (the pump then falls
	// back to a plain clock sleep, which costs latency but never correctness).
	Runtime->StopEvent = CreateEventW(nullptr, 1, 0, nullptr);
#endif

	// The render thread must start from the caller's parameter plane (a listener posed while the host was
	// offline is still the listener), and every counter belongs to THIS session.
	SyncSubmittedStateIntoRenderState();
	DeviceOutputFrames.store(0, std::memory_order_relaxed);
	DeviceUnderruns.store(0, std::memory_order_relaxed);
	DeviceCommandsProcessed.store(0, std::memory_order_relaxed);
	DeviceCallbacks.store(0, std::memory_order_relaxed);
	ActiveDeviceBackendType.store(Maho::EAudioDeviceBackendType::NullSilent,
		std::memory_order_release);

	FAudioDeviceRuntime* RawRuntime = Runtime.get();
	{
		const std::lock_guard DeviceLock(DeviceMutex);
		DeviceRuntime = std::move(Runtime);
		try
		{
			RawRuntime->Thread = std::thread(
				[this, RawRuntime]() { RunAudioDeviceThread(*this, *RawRuntime); });
		}
		catch (...)
		{
			// `std::thread` can fail on an exhausted process; leave the module exactly as it was.
			DeviceRuntime.reset();
			ActiveDeviceBackendType.store(Maho::EAudioDeviceBackendType::None);
			MAHO_LOG_ERROR("Audio", "the audio render thread could not be created");
			return false;
		}
		bDeviceRunning.store(true, std::memory_order_release);
	}

	// Wait for the backend to say what it actually opened, so `GetDeviceStats().ActiveBackendType` is
	// already final when this returns (a test asserting "Wasapi or a safe fallback" needs that).
	for (std::uint32_t Waited = 0; Waited < KDeviceBackendResolveTimeoutMs; ++Waited)
	{
		if (RawRuntime->bBackendReady.load(std::memory_order_acquire))
		{
			MAHO_LOG_INFO("Audio",
				"audio device running on {} (rate {} Hz, block {} frames, ring {} frames)",
				ActiveDeviceBackendType.load(std::memory_order_acquire)
						== Maho::EAudioDeviceBackendType::Wasapi
					? "WASAPI shared mode"
					: "the NullSilent pump",
				Sanitized.SampleRate, Sanitized.BufferFrames, Sanitized.RingBufferFrames);
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}

	MAHO_LOG_ERROR("Audio", "the audio render thread did not report a backend within {} ms",
		KDeviceBackendResolveTimeoutMs);
	StopAudioDevice();
	return false;
}

void FAudioModule::StopAudioDevice()
{
	std::unique_ptr<FAudioDeviceRuntime> Detached;
	{
		const std::lock_guard DeviceLock(DeviceMutex);
		// Detach first: from this instant every `PostDeviceCommand` is a no-op, so a concurrent parameter
		// change can neither touch a destroyed queue nor resurrect the session being torn down.
		Detached = std::move(DeviceRuntime);
		bDeviceRunning.store(false, std::memory_order_release);
	}
	if (Detached == nullptr)
	{
		ActiveDeviceBackendType.store(Maho::EAudioDeviceBackendType::None,
			std::memory_order_release);
		return;
	}

	// Join WITHOUT the mixer lock: the callback may be waiting for that lock right now.
	Detached->RequestStop();
	if (!Detached->Join())
	{
		// Misuse (StopAudioDevice reached from inside the render callback). Let the thread exit on its
		// own and deliberately leak the runtime: destroying it here would free the stack we are on.
		MAHO_LOG_ERROR("Audio",
			"StopAudioDevice was called from the audio render thread; the runtime is left to exit alone");
		(void)Detached.release();
		ActiveDeviceBackendType.store(Maho::EAudioDeviceBackendType::None,
			std::memory_order_release);
		return;
	}
	Detached.reset();
	ActiveDeviceBackendType.store(Maho::EAudioDeviceBackendType::None, std::memory_order_release);

	// A device session must leave no residue: the offline mixer continues from exactly the parameter
	// values the host last submitted, not from whatever the renderer's last block happened to hold.
	SyncSubmittedStateIntoRenderState();

	MAHO_LOG_INFO("Audio", "audio device stopped (render thread joined, {} frame(s) delivered)",
		DeviceOutputFrames.load(std::memory_order_relaxed));
}

bool FAudioModule::IsAudioDeviceRunning() const
{
	return bDeviceRunning.load(std::memory_order_acquire);
}

FAudioDeviceStats FAudioModule::GetDeviceStats() const
{
	FAudioDeviceStats Result{};
	Result.bDeviceRunning = bDeviceRunning.load(std::memory_order_acquire);
	Result.ActiveBackendType = Result.bDeviceRunning
		? ActiveDeviceBackendType.load(std::memory_order_acquire)
		: Maho::EAudioDeviceBackendType::None;
	Result.OutputFramesRendered = DeviceOutputFrames.load(std::memory_order_relaxed);
	Result.UnderrunCount        = DeviceUnderruns.load(std::memory_order_relaxed);
	Result.CommandsProcessed    = DeviceCommandsProcessed.load(std::memory_order_relaxed);
	Result.CallbackCount        = DeviceCallbacks.load(std::memory_order_relaxed);
	return Result;
}

// ---------------------------------------------------------------------------------------------
// device backend -- internals
// ---------------------------------------------------------------------------------------------

bool FAudioModule::PostDeviceCommand(const FAudioDeviceCommand& Command)
{
	const std::lock_guard DeviceLock(DeviceMutex);
	if (!bDeviceRunning.load(std::memory_order_acquire) || DeviceRuntime == nullptr)
	{
		return false;
	}
	// Wait-free on the common path: one acquire load of the consumer index and one release store of the
	// producer index. A full queue returns false, and the caller applies the change under `Mutex` instead
	// -- a bounded reorder, never a lost parameter.
	return DeviceRuntime->Commands.Push(Command);
}

void FAudioModule::ApplyDeviceCommand(const FAudioDeviceCommand& Command)
{
	DeviceCommandsProcessed.fetch_add(1, std::memory_order_relaxed);
	switch (Command.Type)
	{
	case EAudioDeviceCommandType::Listener:
	{
		const std::unique_lock Lock(Mutex);
		Listener = Command.Listener;
		break;
	}
	case EAudioDeviceCommandType::BusGain:
	{
		const std::unique_lock Lock(Mutex);
		if (IsBusIndexValid(Command.BusType) && Buses.size() > static_cast<std::size_t>(Command.BusType))
		{
			Buses[static_cast<std::size_t>(Command.BusType)].Gain =
				std::clamp(Command.Value, 0.0f, 16.0f);
		}
		break;
	}
	case EAudioDeviceCommandType::BusMute:
	{
		const std::unique_lock Lock(Mutex);
		if (IsBusIndexValid(Command.BusType) && Buses.size() > static_cast<std::size_t>(Command.BusType))
		{
			Buses[static_cast<std::size_t>(Command.BusType)].bMuted = Command.bFlag;
		}
		break;
	}
	case EAudioDeviceCommandType::Ducking:
	{
		const std::unique_lock Lock(Mutex);
		ApplyDuckingUnlocked(Command.Ducking);
		break;
	}
	case EAudioDeviceCommandType::ClearDucking:
	{
		const std::unique_lock Lock(Mutex);
		Duckings.clear();
		for (FBusState& Bus : Buses)
		{
			Bus.DuckLevel = 1.0f;
		}
		PublishDuckingLevels();
		break;
	}
	case EAudioDeviceCommandType::None:
	default:
		break;
	}
}

void FAudioModule::AddDeviceRenderCallback() noexcept
{
	DeviceCallbacks.fetch_add(1, std::memory_order_relaxed);
}

void FAudioModule::AddDeviceOutputFrames(std::uint64_t FrameCount) noexcept
{
	DeviceOutputFrames.fetch_add(FrameCount, std::memory_order_relaxed);
}

void FAudioModule::AddDeviceUnderrun() noexcept
{
	DeviceUnderruns.fetch_add(1, std::memory_order_relaxed);
}

void FAudioModule::SetActiveDeviceBackend(Maho::EAudioDeviceBackendType BackendType) noexcept
{
	ActiveDeviceBackendType.store(BackendType, std::memory_order_release);
}

void FAudioModule::SyncSubmittedStateIntoRenderState()
{
	FAudioListenerState                     ListenerCopy{};
	std::array<float, Maho::KAudioBusCount> Gains{};
	std::array<bool, Maho::KAudioBusCount>  Muted{};
	{
		const std::lock_guard ControlLock(ControlMutex);
		ListenerCopy = SubmittedListener;
		Gains        = SubmittedBusGains;
		Muted        = SubmittedBusMuted;
	}
	const std::unique_lock Lock(Mutex);
	Listener = ListenerCopy;
	for (std::size_t Index = 0; Index < Buses.size() && Index < Maho::KAudioBusCount; ++Index)
	{
		Buses[Index].Gain   = Gains[Index];
		Buses[Index].bMuted = Muted[Index];
	}
}

void FAudioModule::PublishDuckingLevels() noexcept
{
	for (std::size_t Index = 0; Index < Maho::KAudioBusCount && Index < Buses.size(); ++Index)
	{
		RenderedDuckLevels[Index].store(Buses[Index].DuckLevel, std::memory_order_relaxed);
	}
}

// No cross-plugin dependency: clips are copied bytes and the mixer is a plain loop, so the plugin
// installs first in any batch and works in a process that never installed Log.
static constexpr const char* KAudioDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FAudioModule, "Audio", KAudioDependencies)
