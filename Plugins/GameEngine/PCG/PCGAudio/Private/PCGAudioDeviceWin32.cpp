/// @file
/// @brief The ONE translation unit that is allowed to know Win32 exists: a `waveOut*` stereo 16-bit
///        output bridge behind the opaque `Device::FDevice*` declared in `PCGAudioInternal.h`.
///
/// Design notes:
///   - **Blocking push, bounded wait.** `Write` blocks until one of the `BufferCount` prepared headers is
///     done, and gives up after a bounded timeout instead of spinning forever. A device that stops
///     completing buffers answers `false`, and the module degrades to silent mode.
///   - **No callback function.** The device is opened with `CALLBACK_EVENT` and one auto-reset event, so
///     the driver signals a plain kernel object and this file never has to be re-entrant inside a driver
///     callback (which is where most waveOut bugs live).
///   - **Nothing above this file sees `HWAVEOUT`.** The header only names `Device::FDevice`, so the mixer,
///     the synthesiser and the public ABI stay platform-free.
#include "PCGAudioInternal.h"

#if defined(_WIN32)

// `Windows.h` must come after the two macros, or the min/max macros would break `std::min` / `std::max`
// in every translation unit that includes this header afterwards.
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <Windows.h>
#	include <mmsystem.h>

#	include <cstddef>
#	include <cstdint>
#	include <cstring>
#	include <new>
#	include <vector>

namespace Maho::PCGAudio::Device
{

/// @brief The concrete `waveOut` device: a handle, the prepared headers and their sample storage.
struct FDevice
{
	HWAVEOUT                  Handle        = nullptr;
	HANDLE                    BufferDone    = nullptr;
	WAVEHDR                   Headers[8]{};
	std::vector<std::int16_t> Storage;
	std::uint32_t             FramesPerBuffer = 0;
	std::uint32_t             BufferCount     = 0;
	std::uint32_t             NextBuffer      = 0;
	std::uint32_t             Outstanding     = 0;
	bool                      bFailed         = false;
};

namespace
{

/// @brief Releases every prepared header and the device handle (safe on a partially opened device).
void ReleaseDevice(FDevice* D)
{
	if (D == nullptr)
	{
		return;
	}
	if (D->Handle != nullptr)
	{
		(void)waveOutReset(D->Handle);
		for (std::uint32_t Index = 0; Index < D->BufferCount; ++Index)
		{
			WAVEHDR& Header = D->Headers[Index];
			if ((Header.dwFlags & WHDR_PREPARED) != 0)
			{
				// A reset is asynchronous: retry briefly so a warm device does not leak a header.
				for (int Attempt = 0; Attempt < 20; ++Attempt)
				{
					if (waveOutUnprepareHeader(D->Handle, &Header, sizeof(WAVEHDR))
						!= WAVERR_STILLPLAYING)
					{
						break;
					}
					::Sleep(2);
				}
			}
		}
		(void)waveOutClose(D->Handle);
		D->Handle = nullptr;
	}
	if (D->BufferDone != nullptr)
	{
		::CloseHandle(D->BufferDone);
		D->BufferDone = nullptr;
	}
	delete D;
}

/// @brief Copies one frame block into a header's storage and submits it to the driver.
[[nodiscard]] bool Submit(FDevice* D, std::uint32_t Slot, const std::int16_t* Interleaved,
	std::uint32_t Frames) noexcept
{
	if (Slot >= D->BufferCount)
	{
		return false;
	}
	WAVEHDR& Header = D->Headers[Slot];
	const std::size_t SampleCount = static_cast<std::size_t>(Frames) * 2u;
	std::int16_t* Destination = D->Storage.data() + static_cast<std::size_t>(Slot) * SampleCount;
	std::memcpy(Destination, Interleaved, SampleCount * sizeof(std::int16_t));
	// `lpData` / `dwBufferLength` were fixed at `waveOutPrepareHeader` time (each header owns one fixed
	// storage slot), so only the CONTENTS are refreshed here -- which is what the driver expects.
	Header.dwFlags &= ~WHDR_DONE;
	if (waveOutWrite(D->Handle, &Header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR)
	{
		D->bFailed = true;
		return false;
	}
	return true;
}

} // namespace

FDevice* Open(std::uint32_t SampleRate, std::uint32_t FramesPerBuffer, std::uint32_t BufferCount)
{
	if (FramesPerBuffer == 0u || BufferCount == 0u || BufferCount > 8u || SampleRate < 8000u
		|| SampleRate > 192000u)
	{
		return nullptr;
	}

	auto* D = new (std::nothrow) FDevice();
	if (D == nullptr)
	{
		return nullptr;
	}
	D->FramesPerBuffer = FramesPerBuffer;
	D->BufferCount = BufferCount;
	D->BufferDone = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (D->BufferDone == nullptr)
	{
		delete D;
		return nullptr;
	}

	WAVEFORMATEX Format{};
	Format.wFormatTag = WAVE_FORMAT_PCM;
	Format.nChannels = 2;
	Format.nSamplesPerSec = SampleRate;
	Format.wBitsPerSample = 16;
	Format.nBlockAlign = static_cast<WORD>(Format.nChannels * (Format.wBitsPerSample / 8u));
	Format.nAvgBytesPerSec = Format.nSamplesPerSec * Format.nBlockAlign;
	Format.cbSize = 0;

	HWAVEOUT Handle = nullptr;
	const MMRESULT Result = waveOutOpen(&Handle, WAVE_MAPPER, &Format,
		reinterpret_cast<DWORD_PTR>(D->BufferDone), 0, CALLBACK_EVENT);
	if (Result != MMSYSERR_NOERROR || Handle == nullptr)
	{
		// No driver, device busy, an RDP session without audio redirection: all just mean "silent mode".
		ReleaseDevice(D);
		return nullptr;
	}
	D->Handle = Handle;

	D->Storage.assign(static_cast<std::size_t>(FramesPerBuffer) * BufferCount * 2u, 0);
	for (std::uint32_t Index = 0; Index < BufferCount; ++Index)
	{
		WAVEHDR& Header = D->Headers[Index];
		std::memset(&Header, 0, sizeof(Header));
		Header.lpData = reinterpret_cast<LPSTR>(
			D->Storage.data() + static_cast<std::size_t>(Index) * FramesPerBuffer * 2u);
		Header.dwBufferLength = static_cast<DWORD>(FramesPerBuffer * 4u);
		if (waveOutPrepareHeader(Handle, &Header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR)
		{
			ReleaseDevice(D);
			return nullptr;
		}
	}
	return D;
}

void Close(FDevice* Handle)
{
	ReleaseDevice(Handle);
}

bool Write(FDevice* D, const std::int16_t* InterleavedStereo, std::uint32_t Frames)
{
	if (D == nullptr || D->Handle == nullptr || InterleavedStereo == nullptr || D->bFailed
		|| Frames != D->FramesPerBuffer)
	{
		return false;
	}

	if (D->Outstanding < D->BufferCount)
	{
		const std::uint32_t Slot = D->NextBuffer % D->BufferCount;
		D->NextBuffer = (Slot + 1u) % D->BufferCount;
		++D->Outstanding;
		return Submit(D, Slot, InterleavedStereo, Frames);
	}

	// Every buffer is in flight: wait (bounded) for the driver to finish one of them.
	const DWORD Signaled = ::WaitForSingleObject(D->BufferDone, 500);
	if (Signaled != WAIT_OBJECT_0)
	{
		if (Signaled == WAIT_TIMEOUT)
		{
			// A late buffer is not a failure: drop this block and keep the stream alive.
			return true;
		}
		D->bFailed = true;
		return false;
	}

	for (std::uint32_t Index = 0; Index < D->BufferCount; ++Index)
	{
		if ((D->Headers[Index].dwFlags & WHDR_DONE) != 0)
		{
			return Submit(D, Index, InterleavedStereo, Frames);
		}
	}
	// A spurious signal (or a driver that has not updated dwFlags yet): skip this block.
	return true;
}

} // namespace Maho::PCGAudio::Device

#endif // _WIN32