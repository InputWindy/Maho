/// @file
/// @brief Maho audio: a deterministic multi-bus software mixer with 3D spatialisation, occlusion
///        filtering and voice concurrency, behind the anonymous `IAudioService` -- plus an optional
///        real device backend (Windows WASAPI shared mode, or a `NullSilent` pump) that consumes it.
///
/// Design red lines (each is a build-level guarantee, not a convention):
///   - **Zero third-party audio.** No OpenAL, no FMOD, no Wwise, no miniaudio: the mixer is a plain
///     double loop over float samples, so `Audio.dll` cannot gain an audio import even by accident.
///     A platform backend, when one exists, only CONSUMES `MixBlock`'s output.
///   - **Offline and testable.** `MixBlock` fills a caller-owned interleaved stereo buffer; nothing
///     here opens a device, waits on a clock or spawns a thread. The same call sequence produces the
///     same bytes, so RMS / stereo balance / occlusion loss are all directly assertable.
///   - **The device backend is additive.** `StartAudioDevice` is the ONLY thing that creates a thread;
///     until it is called, `Audio.dll` is exactly the offline mixer it always was, and every byte of
///     `MixBlock` output is unchanged. `ole32.dll` is loaded with `LoadLibraryW` at run time, so the
///     DLL's static import table stays `MahoCore + CRT + KERNEL32` even with WASAPI support compiled in.
///   - **Every classification enum and field ends in `Type`.**
///   - **Handles are 8-byte generational values**, so a stopped voice's handle can never address the
///     voice that reused its slot.
///   - **The occlusion test is a plain C function pointer**, not an interface: the mixer must not know
///     anything about physics, SDF volumes or ray queries, and a caller must not have to implement an
///     abstraction to answer "how blocked is this line of sight".
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstdint>
#include <span>
#include <type_traits>

namespace Maho
{

// =============================================================================================
// 1. Bus topology
// =============================================================================================

/// @brief The mixing buses. Every voice feeds exactly one, and every bus feeds `Master`.
///
/// The order is frozen: it is also the ducking evaluation order (a bus may duck a later one).
enum class EAudioBusType : std::uint8_t
{
	Master   = 0, ///< the final sum; `Master` gain is applied last, after ducking
	SFX      = 1,
	Ambience = 2,
	Music    = 3,
	Voice    = 4,
	Count    = 5,
};

/// @brief Number of buses, as a size type (`static_cast`-free loop bounds).
inline constexpr std::uint32_t KAudioBusCount = static_cast<std::uint32_t>(EAudioBusType::Count);

/// @brief The bus a voice is rendered into; `Master` is not a legal sender.
[[nodiscard]] inline bool IsSenderBusType(EAudioBusType BusType) noexcept
{
	return BusType != EAudioBusType::Master && BusType < EAudioBusType::Count;
}

// =============================================================================================
// 2. Listener and attenuation
// =============================================================================================

/// @brief The listener's world pose. `Forward`/`Right`/`Up` are expected unit and orthogonal; the
///        mixer re-orthonormalises them once per block so a sloppy camera cannot invert the pan.
struct FAudioListenerState
{
	FVec3 Position{ 0.0f, 0.0f, 0.0f };
	FVec3 Forward{ 0.0f, 0.0f, -1.0f };
	FVec3 Right{ 1.0f, 0.0f, 0.0f };
	FVec3 Up{ 0.0f, 1.0f, 0.0f };
};

/// @brief Distance attenuation. `InnerRadius` is the fully-loud sphere, `MaxDistance` the cut-off.
struct FAudioAttenuationDesc
{
	float InnerRadius = 1.0f;   ///< metres; inside this the source is at full gain
	float MaxDistance = 50.0f;  ///< metres; beyond this the source is silent
	/// @brief Inverse-distance exponent. 1 = physical, > 1 = faster fall-off near the listener.
	float RolloffFactor = 1.0f;
};

/// @brief Occlusion probe: returns the blocked fraction in `[0, 1]` for one listener/source pair.
///
/// `0` is a clear line of sight, `1` is fully blocked. The mixer turns that into a one-pole low-pass
/// corner frequency, so a wall does not just attenuate a sound, it removes its high end -- which is
/// what makes an occluded source sound "behind something" rather than merely quiet.
using FAudioOcclusionFn = float (*)(void* UserData, const FVec3& ListenerPos, const FVec3& SourcePos);

// =============================================================================================
// 3. Voice concurrency
// =============================================================================================

/// @brief What to do when a bus is already at `MaxVoices` and a new voice starts.
enum class EAudioConcurrencyRuleType : std::uint8_t
{
	StopOldest   = 0, ///< steal the longest-running voice (the classic "newest wins" policy)
	StopQuietest = 1, ///< steal the voice with the smallest current contribution
	RejectNew    = 2, ///< refuse the new voice (used for ambient beds that must never be cut)
	/// @brief Virtualise instead of destroying: the lowest-priority voice stops being mixed but keeps
	///        its playback clock running, and is promoted back the moment a slot frees.
	///
	/// This is the Wave 3 rule. It is appended (value 3), so every existing rule keeps its value and
	/// its behaviour, and a bus that never selects it is bit-identical to the Wave 1A mixer. The
	/// virtual population is bounded to `4 * MaxVoices` (at least 64) voices per bus; past that a new
	/// voice is rejected and counted in `FAudioMixStats::NumVoicesRejected`.
	Virtualize   = 3,
};

/// @brief One bus's voice budget and eviction policy.
struct FAudioConcurrencyDesc
{
	EAudioConcurrencyRuleType RuleType  = EAudioConcurrencyRuleType::StopOldest;
	std::uint32_t             MaxVoices = 32;
};

/// @brief Sidechain ducking: while `TriggerBusType` has any active voice, `TargetBusType` is scaled
///        towards `DuckGain`.
struct FAudioDuckingDesc
{
	EAudioBusType TriggerBusType = EAudioBusType::Voice;
	EAudioBusType TargetBusType  = EAudioBusType::Music;
	float         DuckGain        = 0.35f; ///< 1.0 = no ducking, 0.0 = fully muted
	float         AttackSeconds   = 0.05f;
	float         ReleaseSeconds  = 0.25f;
};

// =============================================================================================
// 4. Voices, clips and telemetry
// =============================================================================================

/// @brief 8-byte generational handle to one playing voice (0 / 0 is the invalid handle).
struct FAudioVoiceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0u && Generation != 0u; }
	[[nodiscard]] constexpr bool operator==(const FAudioVoiceHandle&) const noexcept = default;
};

/// @brief Where a voice is played and how it is placed.
struct FAudioPlayDesc
{
	EAudioBusType        BusType = EAudioBusType::SFX;
	float                Volume  = 1.0f;
	float                Pitch   = 1.0f;
	bool                 bLooping = false;
	/// @brief A 3D voice's source position; ignored by `Play2D`.
	FVec3                Position{ 0.0f, 0.0f, 0.0f };
	FAudioAttenuationDesc Attenuation{};
	/// @brief Wave 3: higher wins when the bus must choose its audible voices under `Virtualize`.
	///
	/// Appended, so the field order every existing caller relies on is untouched. 0 is the default and
	/// makes "newest wins" and "oldest wins" fall back to start order, exactly as before.
	std::int32_t         Priority = 0;
};

/// @brief Result of one `MixBlock` call, for measurement and for tests.
struct FAudioMixStats
{
	float PeakLeft  = 0.0f;
	float PeakRight = 0.0f;
	float RmsLeft   = 0.0f;
	float RmsRight  = 0.0f;
	std::uint32_t NumFramesMixed    = 0;
	/// @brief Voices actually MIXED into this block (a virtual voice is not mixed).
	std::uint32_t NumActiveVoices   = 0;
	std::uint32_t NumVoicesStolen   = 0;
	std::uint32_t NumVoicesRejected = 0;
	std::uint32_t NumClippedSamples = 0;
	float         MasterGain        = 1.0f;
	/// @brief Wave 3: voices that are advancing their clock but contributing no samples.
	std::uint32_t NumVirtualVoices  = 0;
};

// =============================================================================================
// 5. Device backend (online playback)
// =============================================================================================
//
// Everything above this line is the OFFLINE mixer: `MixBlock` renders into a caller-owned buffer and
// the plugin owns no thread. The types below add the ONLINE half -- a real device backend driven by an
// independent audio render thread -- without changing one byte of the offline path.
//
// The split is deliberate and is the whole point of the task:
//   - **The object plane** (clips, voices) stays synchronous. `Play3D` / `StopVoice` / `Clear` apply
//     immediately, because a caller needs the handle it just asked for. The audio thread never holds
//     the mixer lock while it waits on the device, sleeps or joins anything, so the caller's worst case
//     is one bounded block render -- never a deadlock.
//   - **The parameter plane** (listener pose, bus gain, bus mute, ducking) is posted through a LOCK-FREE
//     single-producer/single-consumer command queue and applied by the audio thread at a block
//     boundary. A caller therefore never waits on the audio callback to change a parameter, which is
//     what keeps a 100 ms game-thread hitch from stuttering the output.
//   - **The sample plane** is a lock-free SPSC ring buffer: the render thread produces blocks into it and
//     the device consumer drains them, so a scheduling hiccup cannot tear a block in half.

/// @brief Which platform backend `StartAudioDevice` should drive.
///
/// `None` means "no device": `StartAudioDevice` refuses it (an offline host keeps calling `MixBlock`).
/// `Wasapi` is a *request*, not a guarantee: a machine with no physical endpoint (headless CI, no sound
/// card, an exclusive-mode hog) falls back to `NullSilent` and reports it through
/// `FAudioDeviceStats::ActiveBackendType`, so the public API never fails because of a missing device.
enum class EAudioDeviceBackendType : std::uint8_t
{
	None       = 0, ///< no device at all; `StartAudioDevice` rejects this
	NullSilent = 1, ///< a real-time pump thread that renders and discards (also the fallback)
	Wasapi     = 2, ///< Windows WASAPI shared-mode output, loaded at run time from `ole32.dll`
};

/// @brief How `StartAudioDevice` should shape the device and its buffers.
///
/// Every field is clamped into a legal range before it is used (`SampleRate` 8 kHz..192 kHz,
/// `BufferFrames` 64..16384, `RingBufferFrames` up to 2^20 and at least `2 * BufferFrames`), so a host
/// cannot ask for a configuration that would make the engine underrun by construction.
struct FAudioDeviceConfig
{
	EAudioDeviceBackendType BackendType = EAudioDeviceBackendType::NullSilent;
	std::uint32_t           SampleRate  = 48000; ///< engine rate of the rendered blocks (Hz)
	std::uint32_t           BufferFrames = 512;  ///< frames per render callback / device period
	std::uint32_t           RingBufferFrames = 4096; ///< render-ahead ring capacity (frames, stereo)
};

/// @brief A snapshot of the device backend, safe to read from any thread at any time.
///
/// The counters are cumulative for the CURRENT device session: `StartAudioDevice` zeroes them and
/// `StopAudioDevice` freezes them (so a diagnostic can still read what the last session rendered),
/// while `bDeviceRunning` / `ActiveBackendType` describe the state right now.
struct FAudioDeviceStats
{
	bool                    bDeviceRunning      = false;
	EAudioDeviceBackendType ActiveBackendType   = EAudioDeviceBackendType::None;
	std::uint64_t           OutputFramesRendered = 0; ///< stereo frames actually delivered to the sink
	std::uint64_t           UnderrunCount        = 0; ///< blocks the ring could not supply in time
	std::uint64_t           CommandsProcessed    = 0; ///< queued parameter commands applied
	std::uint64_t           CallbackCount        = 0; ///< `MixBlock` calls the audio thread issued
};

// =============================================================================================
// 6. Wave 3 DSP surface: binaural spatialisation, submix effect chains, compressed streaming clips
//    and voice virtualisation.
//
// Everything in this section is ADDITIVE. The four Wave 1A / Wave 1B mechanisms (equal-power pan,
// occlusion low-pass, ducking, device backend) keep their exact behaviour and their exact bytes when
// no Wave 3 feature is enabled, and every new virtual is appended to `IAudioService` AFTER the device
// block, so no existing vtable slot moves.
// =============================================================================================

/// @brief How a 3D voice is placed across the two output channels.
///
/// `EqualPowerPan` is the frozen Wave 1A law (`cos/sin` of a quarter turn, 0.707 at centre): a caller
/// that never touches this enum renders bit-identical audio to the pre-Wave-3 mixer.
///
/// `BinauralItdIld` replaces the amplitude-only pan with a physical two-ear model:
///   - **ITD** -- each ear reads a fractional-delay tap of the voice's mono signal. The tap offsets
///     are `+/- 0.5 * HeadWidth * sin(azimuth) / SpeedOfSound` seconds around a common base delay, so
///     the inter-aural time difference is exactly `HeadWidth * sin(azimuth) / c` (the textbook Woodworth
///     formula), sampled at the engine rate and read with linear interpolation.
///   - **ILD** -- the ear on the far side of the head loses level and high end; the shadow is a
///     one-pole low-pass whose corner sweeps from `IldMaxCutoffHz` (frontal) to `IldMinCutoffHz`
///     (fully lateral), which is what makes a hard-panned source sound *outside* the head instead of
///     merely louder on one side.
///   - **Pinna cue** -- a short contralateral-independent reflection plus a rear low-pass driven by the
///     front/back component of the source direction, so a source behind the listener is darker and
///     comb-coloured rather than a mirrored front source.
///
/// The mode is a service-wide configuration (not a per-voice one) because it is a property of the
/// listener's head, not of a sound: switching it never changes a voice's identity or its timeline.
enum class EAudioSpatializeModeType : std::uint8_t
{
	EqualPowerPan = 0, ///< the frozen Wave 1A constant-power pan law
	BinauralItdIld = 1, ///< physical ITD + head-shadow ILD + pinna front/back cue
};

/// @brief The head model `EAudioSpatializeModeType::BinauralItdIld` evaluates.
///
/// Every field is clamped when it is stored (`HeadWidthMeters` 0.01..2.0 m, `SpeedOfSound` 100..2000
/// m/s, `IldDepth` 0..1, cutoffs 200..Nyquist, `PinnaReflectionGain` 0..1, reflection delay 1..8
/// samples), so a host cannot ask for a delay line longer than the internal one or for a negative
/// shadow depth. The defaults are a human adult head in dry air.
struct FAudioBinauralDesc
{
	float HeadWidthMeters           = 0.18f;  ///< ear-to-ear distance (m): ITD = width * sin(az) / c
	float SpeedOfSoundMetersPerSecond = 343.0f; ///< dry air at 20 degrees C (m/s)
	/// @brief Far-ear level loss at a fully lateral source (`0` = ITD only, `1` = full shadow).
	float IldDepth                  = 0.55f;
	/// @brief Far-ear low-pass corner at a fully lateral source, and the open (frontal) corner.
	float IldMinCutoffHz            = 2200.0f;
	float IldMaxCutoffHz            = 18000.0f;
	/// @brief Strength of the pinna reflection that colours a source behind the listener.
	float PinnaReflectionGain       = 0.20f;
	/// @brief Delay of that reflection, in samples at the engine rate (1..8).
	std::uint32_t PinnaReflectionSamples = 2u;
	/// @brief Rear low-pass corner at a fully rearward source (`IldMaxCutoffHz` = no darkening).
	float RearCutoffHz              = 6000.0f;
};

/// @brief The effect kinds a bus effect chain can hold.
///
/// The chain is evaluated in array order, once per `MixBlock`, after the bus sum and before `Master`.
/// All three are pure C++20: no plugin format, no external DSP, and no per-sample allocation (the DSP
/// state is sized once per chain install, when the engine rate is first known).
enum class EAudioEffectType : std::uint8_t
{
	BiquadFilter      = 0, ///< RBJ cookbook biquad (low/high pass, band pass, notch, peak, shelves)
	CompressorLimiter = 1, ///< soft-knee compressor + lookahead brickwall limiter (stereo linked)
	ConvolutionReverb = 2, ///< partitioned FFT overlap-add convolution with an IR or a room preset
};

/// @brief The biquad responses `EAudioEffectType::BiquadFilter` can realise (RBJ audio EQ cookbook).
enum class EAudioBiquadType : std::uint8_t
{
	LowPass   = 0,
	HighPass  = 1,
	BandPass  = 2,
	Notch     = 3,
	Peak      = 4,
	LowShelf  = 5,
	HighShelf = 6,
};

/// @brief The procedural room impulse responses `EAudioEffectType::ConvolutionReverb` can synthesise
///        when `FAudioEffectDesc::ImpulseResponseId` is 0.
///
/// They are generated deterministically (SplitMix32 noise, an explicit early-reflection table, an
/// exponential RT60 envelope and a one-pole air damping) at the engine rate, so the same preset is
/// byte-identical on every machine and in every run.
enum class EAudioReverbPresetType : std::uint8_t
{
	Hall    = 0, ///< 1.8 s, dense tail, RT60 ~2.4 s, warm
	Cave    = 1, ///< 2.4 s, sparse but long early reflections, dark
	Outdoor = 2, ///< 0.7 s, a handful of short reflections, bright and quiet
};

/// @brief One entry of a bus effect chain. A flat value type: one struct, one `EAudioEffectType`
///        discriminator, and every parameter the three effects need (each effect reads its own
///        subset and clamps it when the chain is installed).
struct FAudioEffectDesc
{
	EAudioEffectType Type      = EAudioEffectType::BiquadFilter;
	bool             bEnabled  = true;

	// -- EAudioEffectType::BiquadFilter ----------------------------------------------------------
	EAudioBiquadType BiquadType  = EAudioBiquadType::LowPass;
	float            FrequencyHz = 1000.0f;
	float            Q           = 0.70710678f;
	/// @brief Shelf/peak gain (dB); ignored by the pass/notch responses.
	float            GainDb      = 0.0f;

	// -- EAudioEffectType::CompressorLimiter ------------------------------------------------------
	float ThresholdDb     = -6.0f;  ///< knee point / brickwall ceiling
	float Ratio           = 4.0f;   ///< compression ratio above the knee (1 = no compression)
	float AttackSeconds   = 0.001f; ///< detector attack (the lookahead makes it non-overshooting)
	float ReleaseSeconds  = 0.080f; ///< detector release
	float KneeDb          = 6.0f;   ///< soft-knee width (0 = hard knee)
	float LookaheadSeconds = 0.005f; ///< brickwall lookahead (0 = no lookahead, still no overshoot)
	float MakeupGainDb    = 0.0f;   ///< input gain applied before the detector

	// -- EAudioEffectType::ConvolutionReverb ------------------------------------------------------
	EAudioReverbPresetType ReverbPresetType = EAudioReverbPresetType::Hall;
	/// @brief A registered IR (`RegisterImpulseResponse`); 0 means "synthesise `ReverbPresetType`".
	std::uint32_t          ImpulseResponseId = 0;
	float                  DryLevel = 1.0f;
	float                  WetLevel = 0.8f;
};

/// @brief Live telemetry for one bus's effect chain (safe to read under the mixer lock).
struct FAudioEffectStats
{
	std::uint32_t NumEffects        = 0; ///< enabled effects in the chain
	std::uint32_t LatencyFrames     = 0; ///< samples of latency the chain adds (block convolution)
	float         PeakInput         = 0.0f;
	float         PeakOutput        = 0.0f;
	/// @brief Largest gain reduction the chain applied on the last block (dB, >= 0).
	float         MaxGainReductionDb = 0.0f;
	/// @brief Samples where the limiter's numerical ceiling guard had to shave a float rounding step.
	std::uint32_t NumCeilingGuards  = 0;
};

/// @brief What a voice is doing right now.
///
/// `Virtual` is the Wave 3 state: the voice is NOT mixed (zero DSP cost) but its playback clock keeps
/// advancing, so it can be promoted back to `Audible` at the position it would have reached.
enum class EAudioVoiceStateType : std::uint8_t
{
	Stopped = 0,
	Audible = 1,
	Virtual = 2,
};

/// @brief Block shape of the built-in IMA-ADPCM container.
///
/// One block holds `KImaAdpcmBlockFrames` frames of EVERY channel, and every channel gets its own
/// 4-byte header (int16 predictor + uint8 step index + uint8 reserved) followed by
/// `KImaAdpcmBlockFrames / 2` bytes of 4-bit nibbles. The last block is padded to the full nibble
/// run, which keeps a block's byte offset a pure function of its index -- that is what makes
/// `DecodeImaAdpcmBlock` seekable without scanning.
inline constexpr std::uint32_t KImaAdpcmBlockFrames = 1024u;
/// @note 外部格式/external byte format: four bytes of the ENCODED IMA-ADPCM stream, not a struct.
inline constexpr std::uint32_t KImaAdpcmHeaderBytes = 4u;

/// @brief Bytes one encoded channel block occupies (header + nibbles).
[[nodiscard]] inline constexpr std::uint64_t ImaAdpcmChannelBlockBytes() noexcept
{
	return static_cast<std::uint64_t>(KImaAdpcmHeaderBytes)
		+ static_cast<std::uint64_t>(KImaAdpcmBlockFrames) / 2u;
}

/// @brief Total encoded size of `NumFrames` interleaved frames of `Channels` channels.
///
/// Compared with 16-bit PCM this is a ratio of very slightly less than 4:1 (the per-block header is
/// the overhead); compared with the float32 samples the mixer otherwise keeps resident it is ~8:1.
[[nodiscard]] inline constexpr std::uint64_t ImaAdpcmEncodedBytes(
	std::uint32_t NumFrames, std::uint32_t Channels) noexcept
{
	const std::uint64_t Blocks = (static_cast<std::uint64_t>(NumFrames)
		+ static_cast<std::uint64_t>(KImaAdpcmBlockFrames) - 1u)
		/ static_cast<std::uint64_t>(KImaAdpcmBlockFrames);
	return Blocks * ImaAdpcmChannelBlockBytes() * static_cast<std::uint64_t>(Channels);
}

/// @brief Storage and quality telemetry of a registered IMA-ADPCM clip.
struct FAudioCompressedClipStats
{
	std::uint32_t NumFrames        = 0;
	std::uint32_t Channels         = 0;
	std::uint32_t BlockFrames      = KImaAdpcmBlockFrames;
	std::uint32_t NumBlocks        = 0;
	std::uint64_t CompressedBytes  = 0; ///< what the clip actually occupies
	std::uint64_t Pcm16Bytes       = 0; ///< `2 * NumFrames * Channels` (the 4:1 reference)
	std::uint64_t FloatBytes       = 0; ///< `4 * NumFrames * Channels` (what a PCM clip would occupy)
	/// @brief `Pcm16Bytes / CompressedBytes` -- ~4.0 for a long clip.
	float         CompressionRatio = 0.0f;
};

// =============================================================================================
// 7. The service
// =============================================================================================

/// @brief The audio service (implemented by the anonymous `Audio.dll`).
class IAudioService
{
public:
	virtual ~IAudioService() = default;

	// -- Lifecycle -------------------------------------------------------------------------------
	virtual bool Startup()  = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsStarted() const noexcept = 0;

	// -- Clips -----------------------------------------------------------------------------------
	/// @brief Registers (or replaces) a PCM clip. `Samples` is interleaved when `Channels > 1`.
	///
	/// A mono clip is duplicated to both channels; a clip with more than two channels keeps the first
	/// two. The data is copied, so the caller may free its buffer immediately.
	virtual bool RegisterPcmClip(std::uint32_t ClipId, std::uint32_t SampleRate,
		std::uint32_t Channels, std::span<const float> Samples) = 0;
	virtual bool UnregisterClip(std::uint32_t ClipId) = 0;
	[[nodiscard]] virtual std::uint32_t GetClipCount() const = 0;

	/// @brief Synthesises a deterministic sine clip (a self-contained test / placeholder tone).
	///        The phase starts at 0 and advances by `2*pi*f/fs` per sample, so two calls with the same
	///        arguments produce bit-identical samples.
	virtual bool GenerateSineClip(std::uint32_t ClipId, std::uint32_t SampleRate,
		float FrequencyHz, float DurationSeconds, float Amplitude) = 0;
	/// @brief Synthesises a deterministic white-noise clip from a SplitMix32 stream (same seed, same
	///        bytes). Useful to prove the occlusion filter removes high frequency energy.
	virtual bool GenerateNoiseClip(std::uint32_t ClipId, std::uint32_t SampleRate,
		float DurationSeconds, float Amplitude, std::uint32_t Seed) = 0;

	// -- Surface routing -------------------------------------------------------------------------
	/// @brief Routes a physical surface tag to a clip (footstep-on-grass, bullet-on-metal, ...).
	virtual bool RegisterSurfaceSound(std::uint8_t SurfaceType, std::uint32_t ClipId) = 0;
	[[nodiscard]] virtual std::uint32_t ResolveSurfaceClip(std::uint8_t SurfaceType) const = 0;
	/// @brief Plays the clip routed for `SurfaceType`, if any. Returns an invalid handle otherwise.
	virtual FAudioVoiceHandle PlaySurface3D(std::uint8_t SurfaceType, const FVec3& Position,
		float Volume = 1.0f, const FAudioAttenuationDesc& Attenuation = {}) = 0;

	// -- Listener and buses ----------------------------------------------------------------------
	virtual void                     SetListenerState(const FAudioListenerState& State) = 0;
	[[nodiscard]] virtual FAudioListenerState GetListenerState() const = 0;

	virtual void  SetBusGain(EAudioBusType BusType, float Gain) = 0;
	[[nodiscard]] virtual float GetBusGain(EAudioBusType BusType) const = 0;
	virtual void  SetBusMuted(EAudioBusType BusType, bool bMuted) = 0;
	[[nodiscard]] virtual bool IsBusMuted(EAudioBusType BusType) const = 0;
	/// @brief The gain a bus is actually rendering with right now (`Gain * Ducking`, 0 when muted).
	virtual float GetBusEffectiveGain(EAudioBusType BusType) const = 0;

	virtual void SetDucking(const FAudioDuckingDesc& Desc) = 0;
	virtual void ClearDucking() = 0;

	virtual void SetConcurrencyRule(EAudioBusType BusType, const FAudioConcurrencyDesc& Desc) = 0;
	[[nodiscard]] virtual FAudioConcurrencyDesc GetConcurrencyRule(EAudioBusType BusType) const = 0;
	[[nodiscard]] virtual std::uint32_t GetBusVoiceCount(EAudioBusType BusType) const = 0;

	// -- Playback --------------------------------------------------------------------------------
	virtual FAudioVoiceHandle Play3D(std::uint32_t ClipId, const FAudioPlayDesc& Desc) = 0;
	virtual FAudioVoiceHandle Play2D(std::uint32_t ClipId, EAudioBusType BusType, float Volume = 1.0f,
		bool bLooping = false, float Pitch = 1.0f) = 0;
	virtual bool StopVoice(FAudioVoiceHandle Voice) = 0;
	/// @brief Repositions a live 3D voice (a moving emitter), without restarting it.
	virtual bool SetVoicePosition(FAudioVoiceHandle Voice, const FVec3& Position) = 0;
	virtual void StopAll() = 0;
	/// @brief Every LIVE voice, audible and virtual alike (a virtual voice is still playing time).
	[[nodiscard]] virtual std::uint32_t GetActiveVoiceCount() const = 0;
	/// @brief The current linear gain of a voice (`0` for a stopped or fully occluded voice).
	[[nodiscard]] virtual float GetVoiceGain(FAudioVoiceHandle Voice) const = 0;

	// -- Mixing ----------------------------------------------------------------------------------
	/// @brief Renders `FrameCount` stereo interleaved frames into `OutStereoInterleaved`.
	///
	/// `Dt` is the wall time the block covers, so the sample advance per frame is
	/// `Pitch * ClipSampleRate * (Dt / FrameCount)` -- a caller that passes `Dt == FrameCount / 48000`
	/// gets exactly one sample per frame at pitch 1. When `Dt` is zero or negative the block is
	/// assumed to be 48 kHz, which keeps a paused host from producing silence of the wrong length.
	///
	/// `OcclusionFn` is optional: a null pointer means "everything is visible", and the per-voice
	/// occlusion value then stays 0 (no low-pass).
	///
	/// @warning The callback runs while the mixer holds its own lock. It must be a pure query that
	///          touches nothing in this service -- calling back into `IAudioService` from inside it
	///          deadlocks, by design, because the mixer must not re-enter while a voice table is being
	///          walked.
	virtual void MixBlock(float* OutStereoInterleaved, std::uint32_t FrameCount, float Dt,
		FAudioOcclusionFn OcclusionFn, void* UserData) = 0;

	// -- Diagnostics -----------------------------------------------------------------------------
	[[nodiscard]] virtual FAudioMixStats GetStats() const = 0;
	/// @brief Drops every clip, voice and route. The instance stays usable.
	virtual void Clear() = 0;

	// -- Device backend --------------------------------------------------------------------------
	//
	// These four are APPENDED to the interface: every existing vtable slot keeps its index, so an
	// implementation and a caller built from different revisions stay binary compatible for the whole
	// offline path (the device methods are simply never reached by an offline host).
	//
	// Threading contract, in one place:
	//   * `StartAudioDevice` / `StopAudioDevice` are MAIN-THREAD calls. Both are bounded: start joins
	//     nothing, stop joins the render thread and returns in well under one block period because the
	//     thread only ever sleeps in slices of `BufferFrames / SampleRate` (<= ~11 ms at 512/48 kHz).
	//   * While a device runs, the audio thread is the only thread that calls `MixBlock`. A host that
	//     ALSO renders offline must stop the device first -- the same rule every real engine states.
	//   * `Play3D` / `Play2D` / `StopVoice` / `SetVoicePosition` / `StopAll` stay synchronous (a handle
	//     must be usable the instant it is returned) and take the mixer lock for a bounded time.
	//   * `SetListenerState` / `SetBusGain` / `SetBusMuted` / `SetDucking` / `ClearDucking` are posted
	//     through the lock-free command queue while a device runs: they neither block on the audio
	//     callback nor wait for a block boundary on the caller side. Their getters report the value the
	//     caller just submitted, so a round trip is exact even though the renderer applies it later.

	/// @brief Starts the device backend and the independent audio render thread.
	///
	/// @param Config Backend, engine rate and buffer/ring shape (clamped; see `FAudioDeviceConfig`).
	/// @return `true` when a backend is running. A `Wasapi` request that cannot open a device (no
	///         endpoint, no `ole32.dll`, a format the engine refuses) still returns `true` after falling
	///         back to `NullSilent`: check `GetDeviceStats().ActiveBackendType` to see what you got.
	///         Returns `false` when a device is already running, when `BackendType` is `None`, or when
	///         the service is not started.
	virtual bool StartAudioDevice(const FAudioDeviceConfig& Config) = 0;

	/// @brief Stops the backend and JOINS the audio thread (no orphan thread survives this call).
	///
	/// Idempotent and safe to call when no device is running. Never called with the mixer lock held, so
	/// it cannot deadlock against a rendering callback.
	virtual void StopAudioDevice() = 0;

	[[nodiscard]] virtual bool IsAudioDeviceRunning() const = 0;
	[[nodiscard]] virtual FAudioDeviceStats GetDeviceStats() const = 0;

	// ---------------------------------------------------------------------------------------------
	// Wave 3 DSP surface -- APPENDED after the device block.
	//
	// The vtable order below is this file's ABI contract: slots 0..N-1 are exactly the pre-Wave-3
	// service, so a caller built against the Wave 1A header keeps working against this DLL for the
	// whole offline path. Nothing here is posted through the device command queue: like `Play3D`, a
	// configuration call applies synchronously under the mixer lock and is visible to the very next
	// `MixBlock`, which is what makes an offline test's byte comparison meaningful.
	// ---------------------------------------------------------------------------------------------

	// -- Binaural spatialisation (closes M57) ----------------------------------------------------
	/// @brief Selects the 3D placement law. Affects only 3D voices; 2D voices stay centre-panned.
	virtual void SetSpatializeMode(EAudioSpatializeModeType Mode) = 0;
	[[nodiscard]] virtual EAudioSpatializeModeType GetSpatializeMode() const = 0;
	/// @brief Stores the head model (clamped field by field). Takes effect on the next block; a live
	///        voice keeps its position and its timeline, and the new delays are ramped in over the
	///        block so a head change does not click.
	virtual void SetBinauralConfig(const FAudioBinauralDesc& Desc) = 0;
	[[nodiscard]] virtual FAudioBinauralDesc GetBinauralConfig() const = 0;

	// -- Submix effect chains, convolution reverb and limiter (closes M58 / M60) ------------------
	/// @brief Installs (or replaces) one bus's effect chain. `Master` is a legal bus.
	///
	/// The descriptors are copied and clamped; invalid entries (a zero/negative frequency, a ratio
	/// below 1) are refused as a whole call rather than silently half-applied. The DSP state itself is
	/// sized on the next `MixBlock`, because only then is the engine's output rate known; sizing is
	/// per chain install (and per block-shape change), never per sample, so the render path stays
	/// allocation-free in steady state. Returns `false` for an invalid bus or chain.
	virtual bool SetBusEffectChain(EAudioBusType BusType,
		std::span<const FAudioEffectDesc> Effects) = 0;
	/// @brief Removes every effect from a bus (its dry sum is then bit-identical to Wave 1A).
	virtual void ClearBusEffects(EAudioBusType BusType) = 0;
	[[nodiscard]] virtual std::uint32_t GetBusEffectCount(EAudioBusType BusType) const = 0;
	[[nodiscard]] virtual FAudioEffectStats GetBusEffectStats(EAudioBusType BusType) const = 0;

	/// @brief Registers a mono impulse response for `EAudioEffectType::ConvolutionReverb`.
	///
	/// `Samples` is copied; it is resampled (linearly) to the engine rate when the effect is installed,
	/// so an IR captured at 44.1 kHz works on a 48 kHz mixer. Replaces an existing id. The IR must be
	/// finite, 1..4 seconds at its own rate and no longer than 131072 frames once resampled.
	virtual bool RegisterImpulseResponse(std::uint32_t ImpulseResponseId, std::uint32_t SampleRate,
		std::span<const float> Samples) = 0;
	virtual bool UnregisterImpulseResponse(std::uint32_t ImpulseResponseId) = 0;
	[[nodiscard]] virtual std::uint32_t GetImpulseResponseCount() const = 0;

	// -- IMA-ADPCM 4:1 compressed streaming clips (closes M59) -----------------------------------
	/// @brief Registers a clip as IMA-ADPCM instead of raw float.
	///
	/// The float input is quantised to int16, encoded to 4-bit IMA blocks and the float samples are
	/// then DROPPED: the clip occupies ~1/8 of the memory of `RegisterPcmClip` and ~1/4 of the 16-bit
	/// PCM it represents. Playback decodes exactly one 1024-frame block per voice at a time, so a
	/// ten-minute bed never becomes a 100 MB float array.
	///
	/// The same validation as `RegisterPcmClip` applies (rate, channel count, non-empty, finite).
	virtual bool RegisterCompressedClip(std::uint32_t ClipId, std::uint32_t SampleRate,
		std::uint32_t Channels, std::span<const float> Samples) = 0;

	/// @brief Encodes interleaved int16 PCM into the container `RegisterCompressedClip` stores.
	///
	/// Deterministic and exact: the same PCM always produces the same bytes. `OutEncoded` must hold at
	/// least `ImaAdpcmEncodedBytes(Pcm.size() / Channels, Channels)` bytes. Returns the number of
	/// bytes written, or 0 when the arguments are invalid (channel count 1..8, a non-multiple size, a
	/// too-small output buffer).
	[[nodiscard]] virtual std::uint32_t EncodeImaAdpcm(std::span<const std::int16_t> Pcm,
		std::uint32_t Channels, std::span<std::uint8_t> OutEncoded) const = 0;

	/// @brief Decodes ONE block (`BlockIndex`) of a container built by `EncodeImaAdpcm`.
	///
	/// `TotalFrames` is the clip length the container was encoded from, so the last (short) block is
	/// written with its real frame count and the tail is not invented. `OutPcm` receives
	/// `min(KImaAdpcmBlockFrames, TotalFrames - BlockIndex * KImaAdpcmBlockFrames)` interleaved frames.
	/// Returns `false` when the container is too short for the requested block or the output is small.
	[[nodiscard]] virtual bool DecodeImaAdpcmBlock(std::span<const std::uint8_t> Encoded,
		std::uint32_t Channels, std::uint32_t TotalFrames, std::uint32_t BlockIndex,
		std::span<std::int16_t> OutPcm) const = 0;

	/// @brief Storage telemetry for a compressed clip (all zero when the id is not one).
	[[nodiscard]] virtual FAudioCompressedClipStats GetCompressedClipStats(
		std::uint32_t ClipId) const = 0;

	// -- Voice virtualisation (closes M60) -------------------------------------------------------
	/// @brief Voices on a bus that are currently `Virtual` (clock running, zero mixing cost).
	[[nodiscard]] virtual std::uint32_t GetVirtualVoiceCount(EAudioBusType BusType) const = 0;
	/// @brief The state of one voice: `Stopped` for a stale handle, otherwise `Audible` or `Virtual`.
	[[nodiscard]] virtual EAudioVoiceStateType GetVoiceState(FAudioVoiceHandle Voice) const = 0;
	/// @brief Changes a live voice's importance. Unlike position, this can change which voices are
	///        audible: a raised virtual voice is promoted at the next block if a slot is free.
	virtual bool SetVoicePriority(FAudioVoiceHandle Voice, std::int32_t Priority) = 0;
	/// @brief The voice's playback clock in CLIP frames, whether it is audible or virtual.
	///
	/// This is the number a virtualization test asserts on: a virtual voice's position must keep
	/// advancing at exactly `Pitch * ClipSampleRate * elapsedSeconds` and must NOT restart when it is
	/// promoted back to audible.
	[[nodiscard]] virtual double GetVoicePlaybackPositionFrames(FAudioVoiceHandle Voice) const = 0;
};

/// @brief Anonymous cross-DLL lookup; `nullptr` when the plugin is not installed.
[[nodiscard]] inline IAudioService* GetAudioService() noexcept
{
	return GetService<IAudioService>();
}

} // namespace Maho

static_assert(sizeof(Maho::FAudioVoiceHandle) == 8
		&& std::is_trivially_copyable_v<Maho::FAudioVoiceHandle>,
	"A voice handle must stay an 8-byte {Index, Generation} value");
static_assert(std::is_trivially_copyable_v<Maho::FAudioListenerState>
		&& std::is_trivially_copyable_v<Maho::FAudioAttenuationDesc>
		&& std::is_trivially_copyable_v<Maho::FAudioPlayDesc>
		&& std::is_trivially_copyable_v<Maho::FAudioDuckingDesc>
		&& std::is_trivially_copyable_v<Maho::FAudioMixStats>,
	"Every audio value that crosses the DLL boundary must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<Maho::FAudioDeviceConfig>
		&& std::is_trivially_copyable_v<Maho::FAudioDeviceStats>,
	"The device config/stats cross the DLL boundary by value, so they must stay trivially copyable");
static_assert(sizeof(Maho::EAudioDeviceBackendType) == 1
		&& static_cast<std::uint8_t>(Maho::EAudioDeviceBackendType::None) == 0
		&& static_cast<std::uint8_t>(Maho::EAudioDeviceBackendType::NullSilent) == 1
		&& static_cast<std::uint8_t>(Maho::EAudioDeviceBackendType::Wasapi) == 2,
	"The backend enum values are part of the reported ABI telemetry; keep them frozen");

static_assert(std::is_trivially_copyable_v<Maho::FAudioBinauralDesc>
		&& std::is_trivially_copyable_v<Maho::FAudioEffectDesc>
		&& std::is_trivially_copyable_v<Maho::FAudioEffectStats>
		&& std::is_trivially_copyable_v<Maho::FAudioCompressedClipStats>,
	"Every Wave 3 descriptor/telemetry value crosses the DLL boundary by value");
static_assert(sizeof(Maho::EAudioSpatializeModeType) == 1
		&& sizeof(Maho::EAudioEffectType) == 1
		&& sizeof(Maho::EAudioBiquadType) == 1
		&& sizeof(Maho::EAudioReverbPresetType) == 1
		&& sizeof(Maho::EAudioVoiceStateType) == 1,
	"Wave 3 classification enums stay one byte so a descriptor's layout is stable");
static_assert(static_cast<std::uint8_t>(Maho::EAudioSpatializeModeType::EqualPowerPan) == 0
		&& static_cast<std::uint8_t>(Maho::EAudioSpatializeModeType::BinauralItdIld) == 1,
	"The default spatialisation mode must stay `EqualPowerPan` (value 0): Wave 1A bytes are frozen");
static_assert(static_cast<std::uint8_t>(Maho::EAudioConcurrencyRuleType::StopOldest) == 0
		&& static_cast<std::uint8_t>(Maho::EAudioConcurrencyRuleType::StopQuietest) == 1
		&& static_cast<std::uint8_t>(Maho::EAudioConcurrencyRuleType::RejectNew) == 2
		&& static_cast<std::uint8_t>(Maho::EAudioConcurrencyRuleType::Virtualize) == 3,
	"`Virtualize` is APPENDED; the three Wave 1A rules keep their values");
static_assert(Maho::ImaAdpcmEncodedBytes(1024u, 1u) == 516u
		&& Maho::ImaAdpcmEncodedBytes(2048u, 2u) == 2064u,
	"The IMA-ADPCM block geometry is part of the container format (516 bytes per mono block)");
