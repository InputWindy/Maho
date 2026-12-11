/// @file
/// @brief The pure-C++20 DSP kernels behind the Wave 3 audio features -- kept in their own translation
///        unit so `AudioModule.cpp` stays the mixer and this file stays the maths.
///
/// Nothing here includes a platform header, allocates in a render path, or touches any Maho service:
/// every class is a plain value type sized by `Configure`, processed by `Process`, and byte-for-byte
/// deterministic (integer ADPCM, double-precision FFT, fixed loop order, no `rand`, no time, no
/// threads). That is what lets `Wave3_AudioDspTests.h` compare two runs with `memcmp`.
///
/// The four kernels, and the one design decision each is built around:
///   - **`FRealFft`**: iterative radix-2 Cooley-Tukey in double precision, twiddles and the bit-reversal
///     permutation precomputed per instance (never `static`, so two mixers in one process cannot share
///     mutable state).
///   - **`FPartitionedConvolver`**: uniformly partitioned overlap-add convolution, `B = 256` frames per
///     partition (`N = 512` FFT), frequency-domain delay line of the last `P` input spectra. That is
///     the classic Scheirer / Wefers formulation: every `H_p * X_{m-p}` product lands on output block
///     `m`, the first half is emitted and the second half is the overlap tail added to the next block,
///     so the result is EXACT linear convolution with exactly `B` samples of latency.
///   - **`FCompressorLimiterEffect`**: a soft-knee compressor feeding a brickwall stage whose detector
///     peak is `max(slidingMax(|x|, lookahead), decayingPeakHold)`. The sliding max covers the sample
///     about to leave the delay line, so the applied gain is algebraically `<= threshold / |x_out|`;
///     the decaying hold supplies the release. The ceiling is therefore a theorem, not a clamp -- the
///     one remaining `min` only absorbs one-ULP float rounding and counts itself in telemetry.
///   - **`FBinauralState`**: one mono delay line per voice read by two fractional taps at
///     `base +/- 0.5 * headWidth * sin(azimuth) / c`, each followed by its own head-shadow one-pole,
///     a common pinna reflection and a common rear low-pass. Delay and gains are ramped across the
///     block (and snapped on the first block) so a moving source never zippers.
#pragma once

#include <Audio/IAudio.h>

#include <cstdint>
#include <vector>

namespace Maho::AudioDsp
{

// =============================================================================================
// Geometry
// =============================================================================================

/// @brief Frames per convolution partition (`B`).
///
/// 256 is the sweet spot: a 2 s IR at 48 kHz needs 375 partitions (about 3 MB of double-precision
/// spectra), a 10 ms engine block is two internal blocks, and the 256-frame latency (5.3 ms) is under
/// the threshold where a reverb tail's onset becomes audible as "late".
inline constexpr std::uint32_t KConvolutionBlockFrames = 256u;
/// @brief FFT size (`N = 2B`): a 50% zero-padded block, which is what makes the tail split exact.
inline constexpr std::uint32_t KConvolutionFftFrames = 2u * KConvolutionBlockFrames;
/// @brief Hard cap on a resampled IR (2.7 s at 48 kHz, 0.68 s at 192 kHz).
inline constexpr std::uint32_t KMaxImpulseResponseFrames = 512u * KConvolutionBlockFrames;
/// @brief Capacity of a voice's binaural delay line (about 5 ms at 48 kHz).
inline constexpr std::uint32_t KMaxBinauralDelaySamples = 256u;
/// @brief Capacity of the pinna reflection line (the desc clamps its delay to 1..8).
inline constexpr std::uint32_t KMaxPinnaDelaySamples = 16u;

// =============================================================================================
// 1. Radix-2 Cooley-Tukey FFT (double precision, instance-local twiddles)
// =============================================================================================

/// @brief An in-place, iterative radix-2 complex FFT with a real-valued wrapper.
///
/// `Forward` takes a real input block and produces the (unscaled) complex spectrum; `Inverse` takes a
/// conjugate-symmetric spectrum and produces the real time block scaled by `1/N`. Both are O(N log N)
/// with a per-instance bit-reversal table, so a 512-point block costs 9 butterfly passes.
class FRealFft
{
public:
	FRealFft() = default;

	/// @brief Sizes the tables. `Size` must be a power of two and at least 2; a non-power-of-two
	///        request leaves the object unconfigured (`Size() == 0`) instead of silently rounding.
	void Init(std::uint32_t Size);

	[[nodiscard]] std::uint32_t Size() const noexcept { return N; }
	[[nodiscard]] bool IsValid() const noexcept { return N >= 2u && TwiddleRe.size() == N; }

	/// @brief `OutRe`/`OutIm` are written in place (size `Size()`); `In` may alias `OutRe`.
	void Forward(const float* In, double* OutRe, double* OutIm) const;

	/// @brief Real inverse: writes `Size()` floats, discarding the (zero) imaginary residue.
	void Inverse(const double* InRe, const double* InIm, float* Out) const;

private:
	/// @brief The in-place complex transform shared by both directions (`bInverse` conjugates the
	///        twiddles and applies `1/N`).
	void Transform(double* Re, double* Im, bool bInverse) const;

	std::uint32_t              N = 0;
	std::vector<double>        TwiddleRe;
	std::vector<double>        TwiddleIm;
	std::vector<std::uint32_t> BitReverse;
};

// =============================================================================================
// 2. Uniformly partitioned overlap-add convolution
// =============================================================================================

/// @brief Streaming convolution of a stereo signal with one mono impulse response.
///
/// The input is buffered into `B`-frame blocks; each completed block is transformed, pushed into the
/// frequency-domain delay line, multiplied against every IR partition and inverse-transformed. The
/// first half of the inverse is added to the previous block's tail and queued; the second half becomes
/// the new tail. Latency is exactly `B` frames -- the tests subtract it explicitly.
///
/// The IR is resampled by the caller to the engine rate and truncated to `KMaxImpulseResponseFrames`.
class FPartitionedConvolver
{
public:
	FPartitionedConvolver() = default;

	/// @brief Sizes every buffer and pre-computes the IR spectra. `BlockFrames` must be a power of two.
	void Configure(const float* IrSamples, std::uint32_t IrFrames,
		std::uint32_t BlockFrames = KConvolutionBlockFrames);
	void Reset();

	[[nodiscard]] bool          IsConfigured() const noexcept { return Partitions > 0u; }
	[[nodiscard]] std::uint32_t LatencyFrames() const noexcept { return BlockFrames; }
	[[nodiscard]] std::uint32_t NumPartitions() const noexcept { return Partitions; }

	/// @brief Feeds one stereo frame; `OutL`/`OutR` receive the wet convolution (delayed by `B`).
	void ProcessSample(float InL, float InR, float& OutL, float& OutR) noexcept;

private:
	/// @brief Transforms one full input block, multiplies against the FDL and queues `B` outputs.
	void FlushBlock();

	FRealFft           Fft;
	std::uint32_t      BlockFrames = KConvolutionBlockFrames;
	std::uint32_t      FftFrames   = KConvolutionFftFrames;
	std::uint32_t      Partitions  = 0;
	std::uint32_t      FdlWrite    = 0;

	std::vector<double> IrRe;   ///< `Partitions * FftFrames`
	std::vector<double> IrIm;
	std::vector<double> FdlReL; ///< the last `Partitions` input spectra, per channel
	std::vector<double> FdlImL;
	std::vector<double> FdlReR;
	std::vector<double> FdlImR;
	std::vector<double> WorkReL; ///< `FftFrames` scratch: current input spectrum
	std::vector<double> WorkImL;
	std::vector<double> WorkReR;
	std::vector<double> WorkImR;
	std::vector<double> AccReL;  ///< `FftFrames` scratch: partitioned sum
	std::vector<double> AccImL;
	std::vector<double> AccReR;
	std::vector<double> AccImR;

	std::vector<float>  InputL;  ///< `FftFrames`, zero-padded above `BlockFrames`
	std::vector<float>  InputR;
	std::uint32_t       InputFill = 0;
	std::vector<float>  TimeL;   ///< `FftFrames` inverse-transform output
	std::vector<float>  TimeR;
	std::vector<float>  TailL;   ///< overlap-add tail, `BlockFrames`
	std::vector<float>  TailR;

	std::vector<float>  QueueL;  ///< ring of produced-but-not-yet-consumed frames
	std::vector<float>  QueueR;
	std::uint32_t       QueueRead  = 0;
	std::uint32_t       QueueWrite = 0;
	std::uint32_t       QueueCount = 0;
};

// =============================================================================================
// 3. Biquad, compressor/limiter and convolution reverb effects
// =============================================================================================

/// @brief Normalised `(b0, b1, b2, a1, a2)` coefficients (`a0` is folded in).
struct FBiquadCoefficients
{
	double B0 = 1.0;
	double B1 = 0.0;
	double B2 = 0.0;
	double A1 = 0.0;
	double A2 = 0.0;
};

/// @brief RBJ cookbook coefficient computation. Returns the identity for an invalid request.
[[nodiscard]] FBiquadCoefficients MakeBiquadCoefficients(Maho::EAudioBiquadType Type,
	double FrequencyHz, double Q, double GainDb, double SampleRate) noexcept;

/// @brief Direct-form-I biquad with double-precision state, two channels.
class FBiquadEffect
{
public:
	void Configure(Maho::EAudioBiquadType Type, double FrequencyHz, double Q, double GainDb,
		double SampleRate);
	void Reset() noexcept;
	void Process(float& Left, float& Right) noexcept;

private:
	FBiquadCoefficients Coeff{};
	double X1L = 0.0;
	double X2L = 0.0;
	double Y1L = 0.0;
	double Y2L = 0.0;
	double X1R = 0.0;
	double X2R = 0.0;
	double Y1R = 0.0;
	double Y2R = 0.0;
};

/// @brief Soft-knee compressor with a lookahead brickwall ceiling, stereo linked.
///
/// The detector state is one number: `Peak = max(slidingMax(|x|, W), decayingHold(|x|))`, where `W`
/// is the lookahead window. The emitted frame is `x[n - W]`, and the sliding max covers `[n-W, n]`,
/// so `Threshold / Peak <= Threshold / |x[n-W]|`: the output can never exceed the ceiling, with the
/// decaying hold providing a smooth release instead of a stepped one.
class FCompressorLimiterEffect
{
public:
	void Configure(const Maho::FAudioEffectDesc& Desc, double SampleRate);
	void Reset() noexcept;
	void Process(float& Left, float& Right) noexcept;

	[[nodiscard]] float         MaxGainReductionDb() const noexcept { return MaxReductionDb; }
	[[nodiscard]] std::uint32_t NumCeilingGuards() const noexcept { return CeilingGuards; }
	[[nodiscard]] bool          IsConfigured() const noexcept { return bConfigured; }
	/// @brief Clears the per-block meters (reduction / guard count) without touching the audio state.
	void ResetMeters() noexcept
	{
		MaxReductionDb = 0.0f;
		CeilingGuards  = 0u;
	}

private:
	/// @brief The knee curve mapped to a linear gain (`1` below the knee).
	[[nodiscard]] float EvaluateKneeGain(float Level) const noexcept;

	bool          bConfigured    = false;
	double        ThresholdLinear = 1.0;
	double        ThresholdDb    = -6.0;
	double        Ratio          = 4.0;
	double        KneeDb         = 6.0;
	double        MakeupGain     = 1.0;
	double        ReleaseCoeff   = 0.0;
	std::uint32_t LookaheadFrames = 0;

	std::vector<float> DelayLeft;
	std::vector<float> DelayRight;
	std::uint32_t      DelayIndex = 0;

	/// @brief Sliding max over the lookahead window (monotone deque of absolute sample indices).
	std::vector<float>         WindowRing;
	std::vector<std::uint64_t> DequeIndex;
	std::uint32_t              DequeHead  = 0;
	std::uint32_t              DequeTail  = 0;
	std::uint32_t              DequeCount = 0;
	std::uint64_t              SampleIndex = 0;

	float         PeakHold        = 0.0f;
	float         MaxReductionDb  = 0.0f;
	std::uint32_t CeilingGuards   = 0;
};

/// @brief Dry/wet partitioned convolution with a mono IR.
class FConvolutionReverbEffect
{
public:
	/// @brief Installs `IrSamples` (at `IrSampleRate`), resampling to `OutputSampleRate` if needed.
	void Configure(const float* IrSamples, std::uint32_t IrFrames, double IrSampleRate,
		double OutputSampleRate, float DryLevel, float WetLevel);
	void Reset() noexcept;
	void Process(float& Left, float& Right) noexcept;

	[[nodiscard]] std::uint32_t LatencyFrames() const noexcept { return Convolver.LatencyFrames(); }
	[[nodiscard]] bool          IsConfigured() const noexcept { return Convolver.IsConfigured(); }
	[[nodiscard]] std::uint32_t IrFrames() const noexcept
	{
		return static_cast<std::uint32_t>(ResampledIr.size());
	}

private:
	FPartitionedConvolver Convolver;
	std::vector<float>    ResampledIr;
	float                 Dry = 1.0f;
	float                 Wet = 0.0f;
};

/// @brief One configured chain entry: exactly one of the three kernels is live (`Type`).
class FEffectProcessor
{
public:
	void Configure(const Maho::FAudioEffectDesc& Desc, double SampleRate, const float* IrSamples,
		std::uint32_t IrFrames, double IrSampleRate);
	void Reset() noexcept;
	void Process(float& Left, float& Right) noexcept;

	[[nodiscard]] Maho::EAudioEffectType Type() const noexcept { return EffectType; }
	[[nodiscard]] bool          IsConfigured() const noexcept { return bConfigured; }
	[[nodiscard]] std::uint32_t LatencyFrames() const noexcept;
	[[nodiscard]] float         MaxGainReductionDb() const noexcept;
	[[nodiscard]] std::uint32_t NumCeilingGuards() const noexcept;
	/// @brief Clears the per-block meters of the live kernel (no audio state is touched).
	void ResetMeters() noexcept;

private:
	Maho::EAudioEffectType    EffectType   = Maho::EAudioEffectType::BiquadFilter;
	bool                      bConfigured  = false;
	FBiquadEffect             Biquad;
	FCompressorLimiterEffect  Limiter;
	FConvolutionReverbEffect  Reverb;
};

// =============================================================================================
// 4. Binaural (ITD / ILD / pinna) voice state
// =============================================================================================

/// @brief The per-block head targets one voice evaluates: two delays, two shadow filters, a pinna tap.
///
/// Every field defaults to zero so a *step* (`Targets{}`) is the identity; `Reset`/`BeginBlock` set
/// the live values explicitly. (Defaulting the delays to a plausible-looking 14 samples would turn a
/// zero step into a 14-sample-per-sample drift -- a bug that only a rendered impulse can show.)
struct FBinauralTargets
{
	float DelayLeftSamples  = 0.0f;
	float DelayRightSamples = 0.0f;
	float GainLeft          = 0.0f;
	float GainRight         = 0.0f;
	/// @brief One-pole coefficients for the head-shadow filter, per ear.
	float LowPassLeft       = 0.0f;
	float LowPassRight      = 0.0f;
	/// @brief Common rear low-pass (front/back cue) and the pinna reflection gain.
	float RearLowPass       = 0.0f;
	float PinnaGain         = 0.0f;
	std::uint32_t PinnaDelay = 2u;
};

/// @brief Evaluates the head model for one source direction.
///
/// `Lateral` is `dot(direction, listenerRight)` and `Front` is `dot(direction, listenerForward)`, both
/// in `[-1, 1]`. The returned delays are in samples at `SampleRate`, relative to the delay line's
/// write head, and satisfy `DelayLeft - DelayRight == headWidth * Lateral / c * SampleRate` -- the
/// exact quantity `Wave3_AudioDspTests.h` compares against the closed form.
///
/// This lives beside the state (not in the mixer) so the physics has exactly one implementation.
[[nodiscard]] FBinauralTargets MakeBinauralTargets(const Maho::FAudioBinauralDesc& Desc,
	float Lateral, float Front, double SampleRate) noexcept;

/// @brief One voice's binaural delay line, shadow filters and block ramp.
///
/// `BeginBlock` sets the destination and derives a per-sample increment; `ProcessSample` walks them.
/// The very first block SNAPS to its target (a voice that starts at 30 degrees must already be 30
/// degrees on its first sample), while every later block ramps, so a moving source is continuous.
class FBinauralState
{
public:
	void Reset() noexcept;
	void BeginBlock(const FBinauralTargets& Targets, std::uint32_t FrameCount) noexcept;
	void ProcessSample(float Input, float& OutLeft, float& OutRight) noexcept;
	[[nodiscard]] bool IsPrimed() const noexcept { return bPrimed; }

private:
	float             DelayLine[KMaxBinauralDelaySamples]{};
	std::uint32_t     WriteIndex = 0;
	float             PinnaLine[KMaxPinnaDelaySamples]{};
	std::uint32_t     PinnaWrite = 0;

	float             ShadowLeft  = 0.0f;
	float             ShadowRight = 0.0f;
	float             RearLeft    = 0.0f;
	float             RearRight   = 0.0f;

	FBinauralTargets  Current{};
	FBinauralTargets  Step{};
	std::uint32_t     FramesRemaining = 0;
	bool              bPrimed         = false;
};

// =============================================================================================
// 5. IMA-ADPCM 4:1 block codec
// =============================================================================================

/// @brief Encodes interleaved int16 PCM into the 1024-frame IMA-ADPCM container.
///
/// Layout per block and channel: `[int16 predictor][uint8 index][uint8 reserved]` then 512 nibble
/// bytes (low nibble first). Every block is independently decodable because its header carries the
/// predictor/index the encoder was in when the block started. Returns 0 on invalid arguments.
[[nodiscard]] std::uint32_t EncodeImaAdpcm(const std::int16_t* Pcm, std::uint32_t NumFrames,
	std::uint32_t Channels, std::uint8_t* OutEncoded, std::uint64_t OutBytes) noexcept;

/// @brief The same encoder from float samples (quantised per sample, never copied to a full int16
///        staging buffer) -- this is what `RegisterCompressedClip` uses.
[[nodiscard]] std::uint32_t EncodeImaAdpcmFloat(const float* Interleaved, std::uint32_t NumFrames,
	std::uint32_t Channels, std::uint8_t* OutEncoded, std::uint64_t OutBytes) noexcept;

/// @brief Decodes one block into interleaved int16. `OutFrames` receives the real (last-block) count.
[[nodiscard]] bool DecodeImaAdpcmBlock(const std::uint8_t* Encoded, std::uint64_t EncodedBytes,
	std::uint32_t Channels, std::uint32_t TotalFrames, std::uint32_t BlockIndex,
	std::int16_t* OutPcm, std::uint32_t& OutFrames) noexcept;

/// @brief Same decode, but scaled to `[-1, 1)` floats for the mixer's per-voice block cache.
[[nodiscard]] bool DecodeImaAdpcmBlockFloat(const std::uint8_t* Encoded, std::uint64_t EncodedBytes,
	std::uint32_t Channels, std::uint32_t TotalFrames, std::uint32_t BlockIndex,
	float* OutSamples, std::uint32_t& OutFrames) noexcept;

// =============================================================================================
// 6. Procedural room impulse responses
// =============================================================================================

/// @brief Synthesises a deterministic room IR at `SampleRate` (frames chosen from the preset's time).
///
/// The recipe is fixed: a pre-delay of zeros, an explicit early-reflection table (time in seconds,
/// gain, polarity), a SplitMix32 diffuse tail under an exponential RT60 envelope, a one-pole air
/// damping that darkens the tail, and a final peak normalisation to 1.0. No time, no allocator state,
/// no floating-point `rand`: the same preset at the same rate is byte-identical everywhere.
void GenerateReverbImpulse(Maho::EAudioReverbPresetType Preset, double SampleRate,
	std::vector<float>& OutSamples);

/// @brief Linear resampling of a mono IR, used when an IR's rate differs from the engine rate.
void ResampleImpulse(const float* Samples, std::uint32_t Frames, double SourceRate,
	double TargetRate, std::vector<float>& OutSamples);

} // namespace Maho::AudioDsp
