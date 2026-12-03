# Anonymous PROCEDURAL AUDIO plugin (`PCGAudio.dll`): a zero-third-party synthesiser for every
# `EPCGSoundType` (weapon mechanics, movement surfaces, impacts, robot/drone voices, ambience loops,
# narrative cues and two dynamic-music layers), a software stereo mix bus with 3D distance attenuation +
# constant-power pan, a light interior low-pass / Schroeder reverb, a tanh soft limiter, and an optional
# real-time Win32 `waveOut` output.
#
# Zero third-party: there is no OpenAL / FMOD / XAudio2 / miniaudio / SoLoud include path and no such
# source anywhere in this target. The ONLY OS dependency is the system `winmm.lib` (`waveOut*`), and it is
# confined to `Private/PCGAudioDeviceWin32.cpp` -- the public header never includes `<Windows.h>`, so this
# plugin's interface compiles unchanged in a cross-platform consumer.
#
# `INTERFACE_DEPS Math` because the public header names `FVec3`; `PRIVATE_DEPS Log.Interfaces` because the
# sources log (header-only macros, zero link dependency). A missing audio device is NOT a failure: the
# service degrades to silent mode and every call keeps working, which is what makes it unit-testable.
maho_add_plugin(
	NAME PCGAudio
	TYPE Runtime
	HEADERS
		Public/PCGAudio/IPCGAudio.h
	SOURCES
		Private/PCGAudioInternal.h
		Private/PCGAudioModule.cpp
		Private/PCGAudioSynth.cpp
		Private/PCGAudioMixer.cpp
		Private/PCGAudioDeviceWin32.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)

# The system wave-out library: an OS component of Windows, not a third-party package. `PCGAudio.dll`
# therefore imports `MahoCore.dll + the CRT + KERNEL32.dll (+ WINMM.dll)` and nothing else.
if(WIN32)
	target_link_libraries(PCGAudio PRIVATE winmm)
endif()