# `Audio.dll` -- pure-CPU deterministic multi-bus software mixer with 3D spatialisation, occlusion
# low-pass filtering, sidechain ducking and voice concurrency, behind `IAudioService` -- plus the
# platform device backend (independent render thread + lock-free SPSC command queue + lock-free SPSC
# sample ring + Windows WASAPI shared-mode output with a silent-pump fallback).
#
# Zero third-party `.lib` / `.dll` (verified with `dumpbin /DEPENDENTS Audio.dll`): there is no
# OpenAL / FMOD / Wwise / miniaudio include path and no such source in this target, so its import
# table cannot gain an audio library even by accident.
#   INTERFACE_DEPS  Math            (`FVec3` listener/source positions in the public signatures)
#   PRIVATE_DEPS    Log.Interfaces  (log macros resolve through the service registry: header only)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# The device backend deliberately adds NO link dependency either: `ole32.dll` is resolved with
# `LoadLibraryW` + `GetProcAddress` at run time, the COM interfaces are declared locally (identical
# vtable order / IIDs to the SDK's), and the only Win32 entry points the backend calls are
# `LoadLibraryW`, `GetProcAddress`, `CreateEventW`, `SetEvent`, `WaitForSingleObject` and
# `CloseHandle` -- all of them KERNEL32, which every module already imports. A machine with no sound
# card therefore falls back to the `NullSilent` pump instead of failing to load or to start.
#
# `MixBlock` still renders into a caller-owned buffer and stays byte-for-byte deterministic; the
# device thread is the ONLY thing that ever owns a device or a thread, and only after
# `StartAudioDevice` is called.
maho_add_plugin(
	NAME Audio
	TYPE Runtime
	HEADERS
		Public/Audio/IAudio.h
		Private/AudioDsp.h
	SOURCES
		Private/AudioModule.cpp
		Private/AudioDsp.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
