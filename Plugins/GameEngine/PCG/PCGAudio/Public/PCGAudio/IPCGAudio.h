/// @file
/// @brief Pure interface for the PROCEDURAL AUDIO mechanism (`IPCGAudioService`): a zero-third-party
///        software synthesiser + software mix bus + 3D attenuation/pan + a light interior reverb, with an
///        optional Win32 `waveOut` real-time output that is entirely implemented behind this header.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO third-party audio.** There is no OpenAL / FMOD / XAudio2 / miniaudio / SoLoud include
///     anywhere in this target: every waveform is synthesized here, in plain C++20, from filters,
///     oscillators and deterministic noise. The only optional OS dependency is the system `winmm.dll`
///     `waveOut*` surface, and it lives strictly inside `Private/` -- **no `<Windows.h>` ever reaches a
///     Public header**, so this header compiles in a cross-platform consumer unchanged.
///   - **Silent mode is a first-class mode, not an error path.** `Initialize(true)` runs the complete
///     synthesiser and mixer with NO hardware at all: `Play` / `PlayLoop` / `MixFramesForTest` all work,
///     which is what makes the whole audio library unit-testable on a CI box with no sound card.
///   - **A missing device NEVER fails.** If `waveOutOpen` is refused (no driver / device busy / RDP), the
///     service silently degrades to silent mode and keeps answering every call; it never throws, never
///     blocks and never pops a dialog.
///   - **Every field that names a category is called `Type`** (`EPCGSoundType`, `SoundType`), never
///     `Kind`, and the enum is a frozen `std::uint8_t` ordinal because a script binding packs the ordinal
///     into a number (so `Count` must stay last and no ordinal may ever be reordered).
///
/// @note Signal conventions, uniform across the whole API:
///       - **Float samples in `[-1, 1]`**, mono or stereo-interleaved, row-major in time.
///       - **44.1 kHz by default**; `Initialize` accepts any rate in `[8000 .. 192000]`.
///       - **Synthesis is a pure function of `(SoundType, Variation)`**: the same pair always produces
///         the exact same samples, on every run and every machine (a fixed integer hash, no `<random>`).
///       - **The mixer is the only stateful part**, and it is what `MixFramesForTest` pulls from.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief Every procedural sound the mechanism can synthesize.
///
/// The order is a frozen ABI: a script packs the ordinal into a number, so entries may only ever be
/// APPENDED before `Count`. The list mirrors the reference game's audio design one for one: weapon
/// mechanics, movement surfaces, impacts, enemy/robot voices, ambience loops, relay narrative cues and
/// the two dynamic-music layers.
enum class EPCGSoundType : std::uint8_t
{
	RifleShot = 0,
	RifleTailOut,
	RifleTailIn,
	ReloadMagOut,
	ReloadMagIn,
	ReloadBolt,
	ShellBounce,
	StepConcrete,
	StepMetal,
	StepWater,
	Jump,
	Land,
	ImpactConcrete,
	ImpactMetal,
	ImpactWood,
	ImpactWater,
	ImpactGlass,
	ImpactEnemy,
	Ricochet,
	Explosion,
	Hurt,
	Death,
	Alert,
	Telegraph,
	HoundFire,
	HoundStep,
	HoundDie,
	GullRotor,
	GullFire,
	GullDie,
	RelayHum,
	RelayCut,
	ObjectiveDone,
	MissionComplete,
	RainLoop,
	RainInteriorLoop,
	SeaLoop,
	WindLoop,
	Thunder,
	MusicDrone,
	MusicPulse,
	UiClick,
	Count,
};

/// @brief One synthesized audio clip: floating-point samples plus the format the mixer needs.
struct FPCGAudioClip
{
	std::uint32_t      SampleRate = 44100;
	std::uint32_t      Channels   = 1;     ///< 1 = mono, 2 = stereo interleaved
	bool               bLoop      = false;
	std::vector<float> Samples;            ///< normalized [-1, 1]

	/// @brief `true` when the format is usable and the sample count is a whole number of frames.
	[[nodiscard]] bool IsValid() const noexcept
	{
		return SampleRate > 0 && (Channels == 1 || Channels == 2) && !Samples.empty()
			&& (Samples.size() % Channels) == 0;
	}

	/// @brief The clip length in seconds (`0` for an invalid clip).
	[[nodiscard]] double GetDurationSeconds() const noexcept
	{
		if (!IsValid())
		{
			return 0.0;
		}
		const std::size_t Frames = Samples.size() / Channels;
		return static_cast<double>(Frames) / static_cast<double>(SampleRate);
	}
};

/// @brief One playback request: what to play, how loud, how pitched and where it is in the world.
///
/// `bSpatial == false` plays the clip straight into the master bus (UI, music, the listener's own
/// weapon). `bSpatial == true` attenuates it by `RefDistance` / `MaxDistance` around the listener and
/// pans it with a constant-power law, which is the whole 3D model this mechanism needs.
struct FPCGAudioPlayDesc
{
	EPCGSoundType SoundType    = EPCGSoundType::RifleShot;
	float         Gain         = 1.0f;
	float         Pitch        = 1.0f;
	bool          bSpatial     = false;
	FVec3         Position{};
	float         RefDistance  = 3.0f;
	float         MaxDistance  = 60.0f;
	bool          bLoop        = false;
	std::uint32_t Variation    = 0;
};

/// @brief A generational voice handle: `{0, 0}` is the null handle, and a stale generation is rejected.
struct FPCGAudioVoiceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;
	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
};

/// @brief The procedural audio mechanism.
///
/// Threading model: `Play` / `Stop` / `UpdateVoice` / the setters and `MixFramesForTest` are all safe to
/// call while the (optional) device thread is mixing -- they share ONE mutex around the voice list, and
/// `SynthesizeClip` is a pure function that takes no lock at all.
class IPCGAudioService
{
public:
	virtual ~IPCGAudioService() = default;

	/// @brief Brings the mechanism up: synthesizes on demand and, when `bSilentMode` is false AND a
	///        device is available, starts the `waveOut` mixing thread.
	/// @param bSilentMode Run the full synthesiser/mixer with NO hardware output (CI / headless / tests).
	/// @param SampleRate  Requested output rate; clamped into `[8000 .. 192000]`.
	/// @return `true` once the service is usable. A missing device is NOT a failure: the service falls
	///         back to silent mode and still answers `true`.
	virtual bool Initialize(bool bSilentMode = false, std::uint32_t SampleRate = 44100) = 0;

	/// @brief Stops the device thread, closes the device and releases every voice and cached clip.
	virtual void Shutdown() = 0;

	/// @brief `true` between a successful `Initialize` and `Shutdown` (idempotent and cheap).
	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the service is mixing with no hardware output (requested or auto-fallback).
	[[nodiscard]] virtual bool IsSilentMode() const noexcept = 0;

	/// @brief Synthesizes ONE clip offline. A pure function: no cache, no lock, no service state.
	///
	/// Every `EPCGSoundType` before `Count` answers a valid, finite, normalized waveform; an ordinal at or
	/// beyond `Count` answers an invalid clip (never a crash). `Variation` selects a deterministic variant
	/// (a different seed), which is how repeated footsteps avoid the machine-gun effect.
	virtual FPCGAudioClip SynthesizeClip(EPCGSoundType SoundType,
		std::uint32_t Variation = 0) const = 0;

	/// @brief Starts one voice and returns its generational handle (the null handle when it cannot play).
	virtual FPCGAudioVoiceHandle Play(const FPCGAudioPlayDesc& Desc) = 0;

	/// @brief Stops one voice. A stale handle is rejected with `false`, never with a crash.
	virtual bool Stop(FPCGAudioVoiceHandle Voice) = 0;

	/// @brief Stops every voice (the loop rack and the one-shots alike).
	virtual void StopAll() = 0;

	/// @brief Moves / re-gains / re-pitches a LIVE voice (a stale handle is rejected with `false`).
	virtual bool UpdateVoice(FPCGAudioVoiceHandle Voice, const FVec3& Position, float Gain,
		float Pitch = 1.0f) = 0;

	/// @brief Sets the listener transform the spatial voices are evaluated against.
	/// @note `Forward` and `Up` are normalized internally; a degenerate vector falls back to `-Z` / `+Y`.
	virtual void SetListener(const FVec3& Position, const FVec3& Forward, const FVec3& Up) = 0;

	/// @brief Master gain, clamped into `[0 .. 4]` (`1` is unity).
	virtual void SetMasterVolume(float Volume) = 0;

	/// @brief The current master gain.
	[[nodiscard]] virtual float GetMasterVolume() const noexcept = 0;

	/// @brief `0` = an open outdoor space, `1` = a muffled interior with a longer, stronger reverb.
	virtual void SetInteriorBlend(float Interior01) = 0;

	/// @brief Drives the dynamic-music layer gain (`0` = exploration, `1` = full combat).
	virtual void SetCombatIntensity(float Intensity01) = 0;

	/// @brief How many voices are currently sounding.
	[[nodiscard]] virtual std::size_t GetActiveVoiceCount() const noexcept = 0;

	/// @brief Pulls mixed stereo-interleaved frames out of the software mixer (silent mode's test tap).
	///
	/// The span length must be even; the mixer advances exactly `size() / 2` frames, so a test can assert
	/// on the very samples the device thread would have written. This is also what makes the spatial-pan
	/// assertion in the sandbox a real measurement instead of a mock.
	virtual void MixFramesForTest(std::span<float> OutStereoInterleaved) = 0;
};

/// @brief Anonymous cross-DLL lookup of the procedural audio service (`nullptr` when absent).
[[nodiscard]] inline IPCGAudioService* GetPCGAudioService() noexcept
{
	return GetService<IPCGAudioService>();
}

static_assert(sizeof(EPCGSoundType) == 1, "EPCGSoundType is a frozen std::uint8_t ordinal (script ABI)");
static_assert(static_cast<std::uint8_t>(EPCGSoundType::Count) == 42u,
	"EPCGSoundType::Count is 42 (41 sounds): appending a sound is an ABI change, reordering one is a bug");
static_assert(std::is_trivially_copyable_v<FPCGAudioPlayDesc>
		&& std::is_trivially_copyable_v<FPCGAudioVoiceHandle>,
	"Every value that crosses the DLL boundary must stay trivially copyable");
static_assert(!std::is_polymorphic_v<FPCGAudioClip> && std::is_default_constructible_v<FPCGAudioClip>,
	"FPCGAudioClip must stay a vtable-free value (a caller memcpys its samples into its own buffer)");

} // namespace Maho