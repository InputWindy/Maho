/// @file
/// @brief Implementation of the Wave 3 DSP kernels (see `AudioDsp.h` for the design rationale).
///
/// This translation unit is deliberately dependency-free: `<cmath>`, `<cstring>`, `<algorithm>`,
/// `<vector>` and the public audio enums. Every loop is written so its iteration order is fixed and
/// every buffer is sized before the first render, which is what makes the output a pure function of
/// the input bytes.
#include "AudioDsp.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <type_traits>

namespace Maho::AudioDsp
{
namespace
{

/// @brief `2 * pi` in double: the twiddle generator must not inherit the float constant's rounding.
inline constexpr double KTwoPi = 6.283185307179586476925286766559;

/// @brief IMA-ADPCM step-size table (89 entries, the standard one).
inline constexpr std::int32_t KImaStepTable[89] = {
	7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,
	28,    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,
	107,   118,   130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,
	408,   449,   494,   544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,
	1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
	5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
	22385, 24623, 27086, 29794, 32767,
};

/// @brief IMA-ADPCM step-index delta table (indexed by the 4-bit nibble).
inline constexpr std::int32_t KImaIndexTable[16] = {
	-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8,
};

/// @brief Encoder state for one channel: the running predictor and step index.
struct FAdpcmState
{
	std::int32_t Predictor = 0;
	std::int32_t Index     = 0;
};

/// @brief Quantises one sample to a nibble and advances the predictor. Pure integer arithmetic.
[[nodiscard]] inline std::uint8_t EncodeImaNibble(FAdpcmState& State, std::int32_t Sample) noexcept
{
	const std::int32_t Step = KImaStepTable[State.Index];
	std::int32_t       Diff = Sample - State.Predictor;
	std::uint8_t       Nibble = 0u;
	if (Diff < 0)
	{
		Nibble = 8u;
		Diff   = -Diff;
	}
	std::int32_t Delta = Step >> 3;
	if (Diff >= Step)
	{
		Nibble |= 4u;
		Diff   -= Step;
		Delta  += Step;
	}
	if (Diff >= (Step >> 1))
	{
		Nibble |= 2u;
		Diff   -= Step >> 1;
		Delta  += Step >> 1;
	}
	if (Diff >= (Step >> 2))
	{
		Nibble |= 1u;
		Delta  += Step >> 2;
	}
	State.Predictor += ((Nibble & 8u) != 0u) ? -Delta : Delta;
	State.Predictor = std::clamp(State.Predictor, -32768, 32767);
	State.Index     = std::clamp(State.Index + KImaIndexTable[Nibble], 0, 88);
	return Nibble;
}

/// @brief Reconstructs one sample from a nibble. The exact mirror of `EncodeImaNibble`.
[[nodiscard]] inline std::int32_t DecodeImaNibble(FAdpcmState& State, std::uint8_t Nibble) noexcept
{
	const std::int32_t Step  = KImaStepTable[State.Index];
	std::int32_t       Delta = Step >> 3;
	if ((Nibble & 1u) != 0u)
	{
		Delta += Step >> 2;
	}
	if ((Nibble & 2u) != 0u)
	{
		Delta += Step >> 1;
	}
	if ((Nibble & 4u) != 0u)
	{
		Delta += Step;
	}
	State.Predictor += ((Nibble & 8u) != 0u) ? -Delta : Delta;
	State.Predictor = std::clamp(State.Predictor, -32768, 32767);
	State.Index     = std::clamp(State.Index + KImaIndexTable[Nibble & 0x0Fu], 0, 88);
	return State.Predictor;
}

/// @brief Reads a little-endian-ish header field (only used for the predictor / index pair).
///
/// The predictor is a SIGNED 16-bit value; sign extension is not optional here -- reading it as an
/// unsigned value turns every negative predictor into ~+65000 and destroys the first block.
[[nodiscard]] inline std::int32_t ReadHeaderPredictor(const std::uint8_t* Header) noexcept
{
	const std::uint16_t Raw = static_cast<std::uint16_t>(
		static_cast<std::uint16_t>(Header[0]) | (static_cast<std::uint16_t>(Header[1]) << 8u));
	return static_cast<std::int32_t>(static_cast<std::int16_t>(Raw));
}

/// @brief One channel's byte range inside block `BlockIndex`.
[[nodiscard]] inline std::uint64_t ChannelBlockOffset(
	std::uint32_t BlockIndex, std::uint32_t Channel, std::uint32_t Channels) noexcept
{
	return (static_cast<std::uint64_t>(BlockIndex) * Channels + Channel)
		* ImaAdpcmChannelBlockBytes();
}

/// @brief Frame count of the (possibly short) last block.
[[nodiscard]] inline std::uint32_t BlockFrameCount(
	std::uint32_t TotalFrames, std::uint32_t BlockIndex) noexcept
{
	const std::uint64_t Start = static_cast<std::uint64_t>(BlockIndex) * KImaAdpcmBlockFrames;
	if (Start >= TotalFrames)
	{
		return 0u;
	}
	const std::uint64_t Remaining = static_cast<std::uint64_t>(TotalFrames) - Start;
	return static_cast<std::uint32_t>(std::min<std::uint64_t>(Remaining, KImaAdpcmBlockFrames));
}

/// @brief Deterministic exponential-decay IR seed, per preset.
[[nodiscard]] inline std::uint32_t ReverbSeed(Maho::EAudioReverbPresetType Preset) noexcept
{
	std::uint32_t State = 0x9E3779B9u
		^ (static_cast<std::uint32_t>(Preset) * 0x85EBCA6Bu + 0x1234567u);
	// One SplitMix32 step folds the preset into the seed, so the three tails cannot share a phase.
	State += 0x9E3779B9u;
	State ^= State >> 16u;
	State *= 0x21F0AAADu;
	State ^= State >> 15u;
	return State;
}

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

/// @brief One-pole coefficient for a corner, guarded against the Nyquist edge.
[[nodiscard]] inline float OnePoleCoefficient(double CutoffHz, double SampleRate) noexcept
{
	const double Nyquist = 0.5 * std::max(SampleRate, 2.0);
	const double Safe    = std::clamp(CutoffHz, 10.0, Nyquist * 0.98);
	const double Omega   = KTwoPi * Safe / std::max(SampleRate, 2.0);
	return static_cast<float>(std::clamp(1.0 - std::exp(-Omega), 1.0e-6, 1.0));
}

/// @brief An early-reflection tap (time in seconds, signed gain).
struct FEarlyReflection
{
	double TimeSeconds;
	double Gain;
};

/// @brief The fixed early-reflection tables. Hand-authored, not randomised: the *diffuse* tail is the
///        deterministic noise burst, so the early taps are what give each preset its identity.
inline constexpr FEarlyReflection KHallEarly[] = {
	{ 0.013, 0.55 }, { 0.021, -0.42 }, { 0.029, 0.34 }, { 0.041, -0.28 }, { 0.055, 0.22 },
	{ 0.071, -0.18 }, { 0.089, 0.14 }, { 0.112, -0.11 },
};
inline constexpr FEarlyReflection KCaveEarly[] = {
	{ 0.031, 0.70 }, { 0.047, -0.58 }, { 0.068, 0.44 }, { 0.092, -0.36 }, { 0.121, 0.30 },
	{ 0.156, -0.26 }, { 0.198, 0.21 }, { 0.247, -0.17 }, { 0.302, 0.13 }, { 0.371, -0.10 },
};
inline constexpr FEarlyReflection KOutdoorEarly[] = {
	{ 0.006, 0.35 }, { 0.011, -0.22 }, { 0.019, 0.14 }, { 0.031, -0.09 },
};

} // namespace

// =============================================================================================
// 1. Radix-2 Cooley-Tukey FFT
// =============================================================================================

void FRealFft::Init(std::uint32_t Size)
{
	N = 0;
	TwiddleRe.clear();
	TwiddleIm.clear();
	BitReverse.clear();

	if (Size < 2u || (Size & (Size - 1u)) != 0u)
	{
		return; // refuse to guess: a non-power-of-two FFT is a programming error, not a clamp
	}

	N = Size;
	TwiddleRe.resize(N);
	TwiddleIm.resize(N);
	BitReverse.resize(N);
	for (std::uint32_t Index = 0; Index < N; ++Index)
	{
		const double Angle = -KTwoPi * static_cast<double>(Index) / static_cast<double>(N);
		TwiddleRe[Index]   = std::cos(Angle);
		TwiddleIm[Index]   = std::sin(Angle);
	}

	std::uint32_t Bits = 0;
	while ((1u << Bits) < N)
	{
		++Bits;
	}
	for (std::uint32_t Index = 0; Index < N; ++Index)
	{
		std::uint32_t Reversed = 0;
		for (std::uint32_t Bit = 0; Bit < Bits; ++Bit)
		{
			if ((Index & (1u << Bit)) != 0u)
			{
				Reversed |= 1u << (Bits - 1u - Bit);
			}
		}
		BitReverse[Index] = Reversed;
	}
}

void FRealFft::Transform(double* Re, double* Im, bool bInverse) const
{
	if (!IsValid())
	{
		return;
	}
	for (std::uint32_t Index = 0; Index < N; ++Index)
	{
		const std::uint32_t Reversed = BitReverse[Index];
		if (Reversed > Index)
		{
			std::swap(Re[Index], Re[Reversed]);
			std::swap(Im[Index], Im[Reversed]);
		}
	}

	for (std::uint32_t Length = 2u; Length <= N; Length <<= 1u)
	{
		const std::uint32_t Half = Length >> 1u;
		const std::uint32_t Step = N / Length;
		for (std::uint32_t Base = 0; Base < N; Base += Length)
		{
			for (std::uint32_t Tap = 0; Tap < Half; ++Tap)
			{
				const std::uint32_t Twiddle = Tap * Step;
				const double        Wr      = TwiddleRe[Twiddle];
				const double        Wi      = bInverse ? -TwiddleIm[Twiddle] : TwiddleIm[Twiddle];
				const std::uint32_t Even    = Base + Tap;
				const std::uint32_t Odd     = Even + Half;
				const double OddRe = Re[Odd] * Wr - Im[Odd] * Wi;
				const double OddIm = Re[Odd] * Wi + Im[Odd] * Wr;
				Re[Odd] = Re[Even] - OddRe;
				Im[Odd] = Im[Even] - OddIm;
				Re[Even] += OddRe;
				Im[Even] += OddIm;
			}
		}
	}

	if (bInverse)
	{
		const double Scale = 1.0 / static_cast<double>(N);
		for (std::uint32_t Index = 0; Index < N; ++Index)
		{
			Re[Index] *= Scale;
			Im[Index] *= Scale;
		}
	}
}

void FRealFft::Forward(const float* In, double* OutRe, double* OutIm) const
{
	if (!IsValid() || In == nullptr || OutRe == nullptr || OutIm == nullptr)
	{
		return;
	}
	for (std::uint32_t Index = 0; Index < N; ++Index)
	{
		OutRe[Index] = static_cast<double>(In[Index]);
		OutIm[Index] = 0.0;
	}
	Transform(OutRe, OutIm, false);
}

void FRealFft::Inverse(const double* InRe, const double* InIm, float* Out) const
{
	if (!IsValid() || InRe == nullptr || InIm == nullptr || Out == nullptr)
	{
		return;
	}
	// The transform is in place, and the caller's spectrum may be read-only, so copy first.
	std::vector<double> Re(InRe, InRe + N);
	std::vector<double> Im(InIm, InIm + N);
	Transform(Re.data(), Im.data(), true);
	for (std::uint32_t Index = 0; Index < N; ++Index)
	{
		Out[Index] = static_cast<float>(Re[Index]);
	}
}

// =============================================================================================
// 2. Partitioned overlap-add convolution
// =============================================================================================

void FPartitionedConvolver::Configure(const float* IrSamples, std::uint32_t IrFrames,
	std::uint32_t InBlockFrames)
{
	Reset();
	if (IrSamples == nullptr || IrFrames == 0u || InBlockFrames < 16u
		|| InBlockFrames > 4096u || (InBlockFrames & (InBlockFrames - 1u)) != 0u)
	{
		return;
	}

	BlockFrames = InBlockFrames;
	FftFrames   = 2u * BlockFrames;
	Fft.Init(FftFrames);
	if (!Fft.IsValid())
	{
		return;
	}

	const std::uint32_t MaxPartitions = KMaxImpulseResponseFrames / BlockFrames;
	Partitions = (IrFrames + BlockFrames - 1u) / BlockFrames;
	Partitions = std::clamp(Partitions, 1u, std::max(MaxPartitions, 1u));

	const std::size_t SpectrumFloats = static_cast<std::size_t>(Partitions) * FftFrames;
	IrRe.assign(SpectrumFloats, 0.0);
	IrIm.assign(SpectrumFloats, 0.0);
	FdlReL.assign(SpectrumFloats, 0.0);
	FdlImL.assign(SpectrumFloats, 0.0);
	FdlReR.assign(SpectrumFloats, 0.0);
	FdlImR.assign(SpectrumFloats, 0.0);
	WorkReL.assign(FftFrames, 0.0);
	WorkImL.assign(FftFrames, 0.0);
	WorkReR.assign(FftFrames, 0.0);
	WorkImR.assign(FftFrames, 0.0);
	AccReL.assign(FftFrames, 0.0);
	AccImL.assign(FftFrames, 0.0);
	AccReR.assign(FftFrames, 0.0);
	AccImR.assign(FftFrames, 0.0);
	TimeL.assign(FftFrames, 0.0f);
	TimeR.assign(FftFrames, 0.0f);
	TailL.assign(BlockFrames, 0.0f);
	TailR.assign(BlockFrames, 0.0f);
	QueueL.assign(static_cast<std::size_t>(BlockFrames) * 2u, 0.0f);
	QueueR.assign(static_cast<std::size_t>(BlockFrames) * 2u, 0.0f);
	// The FFT reads `FftFrames` input samples, so the staging block is zero-padded once: the upper
	// half is never written again, which is exactly the "zero pad each partition" precondition.
	InputL.assign(FftFrames, 0.0f);
	InputR.assign(FftFrames, 0.0f);

	std::vector<float> Block(FftFrames, 0.0f);
	for (std::uint32_t Partition = 0; Partition < Partitions; ++Partition)
	{
		std::fill(Block.begin(), Block.end(), 0.0f);
		const std::uint32_t Start = Partition * BlockFrames;
		const std::uint32_t Count = std::min(BlockFrames, IrFrames - std::min(Start, IrFrames));
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			Block[Index] = IrSamples[Start + Index];
		}
		const std::size_t Base = static_cast<std::size_t>(Partition) * FftFrames;
		Fft.Forward(Block.data(), IrRe.data() + Base, IrIm.data() + Base);
	}

	InputFill = 0u;
	FdlWrite  = 0u;
}

void FPartitionedConvolver::Reset()
{
	Partitions = 0u;
	FdlWrite   = 0u;
	InputFill  = 0u;
	QueueRead  = 0u;
	QueueWrite = 0u;
	QueueCount = 0u;
	std::fill(TailL.begin(), TailL.end(), 0.0f);
	std::fill(TailR.begin(), TailR.end(), 0.0f);
	std::fill(InputL.begin(), InputL.end(), 0.0f);
	std::fill(InputR.begin(), InputR.end(), 0.0f);
	std::fill(FdlReL.begin(), FdlReL.end(), 0.0);
	std::fill(FdlImL.begin(), FdlImL.end(), 0.0);
	std::fill(FdlReR.begin(), FdlReR.end(), 0.0);
	std::fill(FdlImR.begin(), FdlImR.end(), 0.0);
}

void FPartitionedConvolver::FlushBlock()
{
	// -- forward transforms of the two input blocks -----------------------------------------------
	Fft.Forward(InputL.data(), WorkReL.data(), WorkImL.data());
	Fft.Forward(InputR.data(), WorkReR.data(), WorkImR.data());

	// -- publish them into the frequency-domain delay line ----------------------------------------
	const std::size_t WriteBase = static_cast<std::size_t>(FdlWrite) * FftFrames;
	std::memcpy(FdlReL.data() + WriteBase, WorkReL.data(), FftFrames * sizeof(double));
	std::memcpy(FdlImL.data() + WriteBase, WorkImL.data(), FftFrames * sizeof(double));
	std::memcpy(FdlReR.data() + WriteBase, WorkReR.data(), FftFrames * sizeof(double));
	std::memcpy(FdlImR.data() + WriteBase, WorkImR.data(), FftFrames * sizeof(double));

	// -- accumulate H_p * X_{m-p} over every partition --------------------------------------------
	std::fill(AccReL.begin(), AccReL.end(), 0.0);
	std::fill(AccImL.begin(), AccImL.end(), 0.0);
	std::fill(AccReR.begin(), AccReR.end(), 0.0);
	std::fill(AccImR.begin(), AccImR.end(), 0.0);
	for (std::uint32_t Partition = 0; Partition < Partitions; ++Partition)
	{
		// Partition 0 multiplies the block just written; partition p multiplies p blocks ago.
		const std::uint32_t Slot = (FdlWrite + Partitions - Partition) % Partitions;
		const std::size_t   IrBase = static_cast<std::size_t>(Partition) * FftFrames;
		const std::size_t   XBase  = static_cast<std::size_t>(Slot) * FftFrames;
		for (std::uint32_t Bin = 0; Bin < FftFrames; ++Bin)
		{
			const double Hr = IrRe[IrBase + Bin];
			const double Hi = IrIm[IrBase + Bin];
			const double XlR = FdlReL[XBase + Bin];
			const double XlI = FdlImL[XBase + Bin];
			const double XrR = FdlReR[XBase + Bin];
			const double XrI = FdlImR[XBase + Bin];
			AccReL[Bin] += XlR * Hr - XlI * Hi;
			AccImL[Bin] += XlR * Hi + XlI * Hr;
			AccReR[Bin] += XrR * Hr - XrI * Hi;
			AccImR[Bin] += XrR * Hi + XrI * Hr;
		}
	}

	// -- back to time, overlap-add the previous tail, publish the new tail -------------------------
	Fft.Inverse(AccReL.data(), AccImL.data(), TimeL.data());
	Fft.Inverse(AccReR.data(), AccImR.data(), TimeR.data());
	for (std::uint32_t Index = 0; Index < BlockFrames; ++Index)
	{
		const std::uint32_t Slot = (QueueWrite + Index) % (BlockFrames * 2u);
		QueueL[Slot] = TimeL[Index] + TailL[Index];
		QueueR[Slot] = TimeR[Index] + TailR[Index];
		TailL[Index] = TimeL[BlockFrames + Index];
		TailR[Index] = TimeR[BlockFrames + Index];
	}
	QueueWrite = (QueueWrite + BlockFrames) % (BlockFrames * 2u);
	QueueCount += BlockFrames;

	FdlWrite = (FdlWrite + 1u) % Partitions;
}

void FPartitionedConvolver::ProcessSample(float InL, float InR, float& OutL, float& OutR) noexcept
{
	OutL = 0.0f;
	OutR = 0.0f;
	if (Partitions == 0u || QueueL.empty())
	{
		return;
	}

	// Pop the oldest produced frame FIRST: the queue is what carries the `B`-frame latency.
	if (QueueCount > 0u)
	{
		OutL = QueueL[QueueRead];
		OutR = QueueR[QueueRead];
		QueueRead = (QueueRead + 1u) % (BlockFrames * 2u);
		--QueueCount;
	}

	InputL[InputFill] = InL;
	InputR[InputFill] = InR;
	++InputFill;
	if (InputFill == BlockFrames)
	{
		InputFill = 0u;
		FlushBlock();
	}
}

// =============================================================================================
// 3. Biquad, compressor/limiter, convolution reverb, effect dispatch
// =============================================================================================

FBiquadCoefficients MakeBiquadCoefficients(Maho::EAudioBiquadType Type, double FrequencyHz, double Q,
	double GainDb, double SampleRate) noexcept
{
	FBiquadCoefficients Identity{};
	if (!(SampleRate > 0.0) || !(FrequencyHz > 0.0) || !(Q > 0.0))
	{
		return Identity;
	}

	const double Nyquist = 0.5 * SampleRate;
	const double SafeFrequency = std::clamp(FrequencyHz, 1.0, Nyquist * 0.999);
	const double SafeQ         = std::clamp(Q, 0.05, 40.0);
	const double Omega         = KTwoPi * SafeFrequency / SampleRate;
	const double CosOmega      = std::cos(Omega);
	const double SinOmega      = std::sin(Omega);
	const double Alpha         = SinOmega / (2.0 * SafeQ);
	const double Amplitude     = std::pow(10.0, std::clamp(GainDb, -40.0, 40.0) / 40.0);
	const double SqrtA         = std::sqrt(Amplitude);

	double B0 = 1.0;
	double B1 = 0.0;
	double B2 = 0.0;
	double A0 = 1.0;
	double A1 = 0.0;
	double A2 = 0.0;
	switch (Type)
	{
	case Maho::EAudioBiquadType::LowPass:
		B0 = (1.0 - CosOmega) * 0.5;
		B1 = 1.0 - CosOmega;
		B2 = B0;
		A0 = 1.0 + Alpha;
		A1 = -2.0 * CosOmega;
		A2 = 1.0 - Alpha;
		break;
	case Maho::EAudioBiquadType::HighPass:
		B0 = (1.0 + CosOmega) * 0.5;
		B1 = -(1.0 + CosOmega);
		B2 = B0;
		A0 = 1.0 + Alpha;
		A1 = -2.0 * CosOmega;
		A2 = 1.0 - Alpha;
		break;
	case Maho::EAudioBiquadType::BandPass:
		B0 = Alpha;
		B1 = 0.0;
		B2 = -Alpha;
		A0 = 1.0 + Alpha;
		A1 = -2.0 * CosOmega;
		A2 = 1.0 - Alpha;
		break;
	case Maho::EAudioBiquadType::Notch:
		B0 = 1.0;
		B1 = -2.0 * CosOmega;
		B2 = 1.0;
		A0 = 1.0 + Alpha;
		A1 = -2.0 * CosOmega;
		A2 = 1.0 - Alpha;
		break;
	case Maho::EAudioBiquadType::Peak:
		B0 = 1.0 + Alpha * Amplitude;
		B1 = -2.0 * CosOmega;
		B2 = 1.0 - Alpha * Amplitude;
		A0 = 1.0 + Alpha / Amplitude;
		A1 = -2.0 * CosOmega;
		A2 = 1.0 - Alpha / Amplitude;
		break;
	case Maho::EAudioBiquadType::LowShelf:
		B0 = Amplitude * ((Amplitude + 1.0) - (Amplitude - 1.0) * CosOmega
			+ 2.0 * SqrtA * Alpha);
		B1 = 2.0 * Amplitude * ((Amplitude - 1.0) - (Amplitude + 1.0) * CosOmega);
		B2 = Amplitude * ((Amplitude + 1.0) - (Amplitude - 1.0) * CosOmega
			- 2.0 * SqrtA * Alpha);
		A0 = (Amplitude + 1.0) + (Amplitude - 1.0) * CosOmega + 2.0 * SqrtA * Alpha;
		A1 = -2.0 * ((Amplitude - 1.0) + (Amplitude + 1.0) * CosOmega);
		A2 = (Amplitude + 1.0) + (Amplitude - 1.0) * CosOmega - 2.0 * SqrtA * Alpha;
		break;
	case Maho::EAudioBiquadType::HighShelf:
		B0 = Amplitude * ((Amplitude + 1.0) + (Amplitude - 1.0) * CosOmega
			+ 2.0 * SqrtA * Alpha);
		B1 = -2.0 * Amplitude * ((Amplitude - 1.0) + (Amplitude + 1.0) * CosOmega);
		B2 = Amplitude * ((Amplitude + 1.0) + (Amplitude - 1.0) * CosOmega
			- 2.0 * SqrtA * Alpha);
		A0 = (Amplitude + 1.0) - (Amplitude - 1.0) * CosOmega + 2.0 * SqrtA * Alpha;
		A1 = 2.0 * ((Amplitude - 1.0) - (Amplitude + 1.0) * CosOmega);
		A2 = (Amplitude + 1.0) - (Amplitude - 1.0) * CosOmega - 2.0 * SqrtA * Alpha;
		break;
	default:
		return Identity;
	}

	if (!(std::fabs(A0) > 1.0e-12))
	{
		return Identity;
	}
	FBiquadCoefficients Result{};
	Result.B0 = B0 / A0;
	Result.B1 = B1 / A0;
	Result.B2 = B2 / A0;
	Result.A1 = A1 / A0;
	Result.A2 = A2 / A0;
	return Result;
}

void FBiquadEffect::Configure(Maho::EAudioBiquadType Type, double FrequencyHz, double Q,
	double GainDb, double SampleRate)
{
	Coeff = MakeBiquadCoefficients(Type, FrequencyHz, Q, GainDb, SampleRate);
	Reset();
}

void FBiquadEffect::Reset() noexcept
{
	X1L = 0.0;
	X2L = 0.0;
	Y1L = 0.0;
	Y2L = 0.0;
	X1R = 0.0;
	X2R = 0.0;
	Y1R = 0.0;
	Y2R = 0.0;
}

void FBiquadEffect::Process(float& Left, float& Right) noexcept
{
	const double InL = static_cast<double>(Left);
	const double OutL = Coeff.B0 * InL + Coeff.B1 * X1L + Coeff.B2 * X2L
		- Coeff.A1 * Y1L - Coeff.A2 * Y2L;
	X2L = X1L;
	X1L = InL;
	Y2L = Y1L;
	Y1L = OutL;
	Left = static_cast<float>(OutL);

	const double InR = static_cast<double>(Right);
	const double OutR = Coeff.B0 * InR + Coeff.B1 * X1R + Coeff.B2 * X2R
		- Coeff.A1 * Y1R - Coeff.A2 * Y2R;
	X2R = X1R;
	X1R = InR;
	Y2R = Y1R;
	Y1R = OutR;
	Right = static_cast<float>(OutR);
}

void FCompressorLimiterEffect::Configure(const Maho::FAudioEffectDesc& Desc, double SampleRate)
{
	Reset();
	if (!(SampleRate > 0.0))
	{
		return;
	}
	ThresholdDb     = std::clamp(static_cast<double>(Desc.ThresholdDb), -60.0, 0.0);
	ThresholdLinear = std::pow(10.0, ThresholdDb / 20.0);
	Ratio           = std::clamp(static_cast<double>(Desc.Ratio), 1.0, 1000.0);
	KneeDb          = std::clamp(static_cast<double>(Desc.KneeDb), 0.0, 24.0);
	MakeupGain      = std::pow(10.0,
		std::clamp(static_cast<double>(Desc.MakeupGainDb), -24.0, 24.0) / 20.0);

	const double ReleaseSeconds = std::clamp(static_cast<double>(Desc.ReleaseSeconds), 0.001, 4.0);
	ReleaseCoeff = std::exp(-1.0 / (ReleaseSeconds * SampleRate));

	const double LookaheadSeconds = std::clamp(static_cast<double>(Desc.LookaheadSeconds), 0.0, 0.2);
	LookaheadFrames = static_cast<std::uint32_t>(
		std::lround(LookaheadSeconds * SampleRate));
	LookaheadFrames = std::clamp<std::uint32_t>(LookaheadFrames, 0u, 8192u);

	// The signal is delayed by `Lookahead + 1` frames; the detector window is one frame LONGER, so
	// it always covers the frame that is about to be emitted. That is the whole overshoot argument.
	const std::uint32_t DelayLength  = LookaheadFrames + 1u;
	const std::uint32_t WindowLength = LookaheadFrames + 2u;
	DelayLeft.assign(DelayLength, 0.0f);
	DelayRight.assign(DelayLength, 0.0f);
	WindowRing.assign(WindowLength, 0.0f);
	DequeIndex.assign(static_cast<std::size_t>(WindowLength) + 1u, 0u);
	DelayIndex  = 0u;
	SampleIndex = 0u;
	DequeHead   = 0u;
	DequeTail   = 0u;
	DequeCount  = 0u;
	bConfigured = true;
}

void FCompressorLimiterEffect::Reset() noexcept
{
	std::fill(DelayLeft.begin(), DelayLeft.end(), 0.0f);
	std::fill(DelayRight.begin(), DelayRight.end(), 0.0f);
	std::fill(WindowRing.begin(), WindowRing.end(), 0.0f);
	DelayIndex    = 0u;
	SampleIndex   = 0u;
	DequeHead     = 0u;
	DequeTail     = 0u;
	DequeCount    = 0u;
	PeakHold      = 0.0f;
	MaxReductionDb = 0.0f;
	CeilingGuards = 0u;
}

float FCompressorLimiterEffect::EvaluateKneeGain(float Level) const noexcept
{
	if (!(Level > 0.0f))
	{
		return 1.0f;
	}
	const double LevelDb = 20.0 * std::log10(static_cast<double>(Level));
	const double Over    = LevelDb - ThresholdDb;
	const double Slope   = 1.0 - 1.0 / Ratio;

	if (Ratio <= 1.0 || KneeDb <= 0.0)
	{
		return Over <= 0.0 ? 1.0f : static_cast<float>(std::pow(10.0, -(Over * Slope) / 20.0));
	}

	const double HalfKnee = 0.5 * KneeDb;
	if (Over <= -HalfKnee)
	{
		return 1.0f;
	}
	double GainDb = 0.0;
	if (Over >= HalfKnee)
	{
		GainDb = -(Over * Slope);
	}
	else
	{
		const double T = Over + HalfKnee;
		GainDb = -Slope * T * T / (2.0 * KneeDb);
	}
	return static_cast<float>(std::pow(10.0, GainDb / 20.0));
}

void FCompressorLimiterEffect::Process(float& Left, float& Right) noexcept
{
	if (!bConfigured || DelayLeft.empty())
	{
		return;
	}

	// -- makeup gain first: the ceiling then applies to what is actually emitted ------------------
	float InL = Left * static_cast<float>(MakeupGain);
	float InR = Right * static_cast<float>(MakeupGain);

	const std::uint32_t DelayLength  = static_cast<std::uint32_t>(DelayLeft.size());
	const std::uint32_t WindowLength = static_cast<std::uint32_t>(WindowRing.size());
	const float         Level        = std::max(std::fabs(InL), std::fabs(InR));

	// -- sliding maximum over the lookahead window (monotone deque, amortised O(1)) ---------------
	const std::uint32_t Capacity = static_cast<std::uint32_t>(DequeIndex.size());
	while (DequeCount > 0u)
	{
		const std::uint32_t BackSlot  = (DequeHead + DequeCount - 1u) % Capacity;
		const std::uint64_t BackIndex = DequeIndex[BackSlot];
		if (WindowRing[static_cast<std::size_t>(BackIndex % WindowLength)] > Level)
		{
			break;
		}
		--DequeCount;
	}
	WindowRing[static_cast<std::size_t>(SampleIndex % WindowLength)] = Level;
	DequeIndex[(DequeHead + DequeCount) % Capacity] = SampleIndex;
	++DequeCount;
	while (DequeCount > 0u && DequeIndex[DequeHead] + WindowLength <= SampleIndex)
	{
		DequeHead = (DequeHead + 1u) % Capacity;
		--DequeCount;
	}
	const float WindowPeak = WindowRing[
		static_cast<std::size_t>(DequeIndex[DequeHead] % WindowLength)];

	// -- decaying peak hold: the release, and the reason the gain never steps up -------------------
	PeakHold = std::max(Level, static_cast<float>(static_cast<double>(PeakHold) * ReleaseCoeff));
	const float Detector = std::max(WindowPeak, PeakHold);

	// -- ceiling + soft knee ---------------------------------------------------------------------
	const float BrickwallGain = static_cast<float>(ThresholdLinear)
		/ std::max(Detector, 1.0e-9f);
	const float KneeGain      = EvaluateKneeGain(Detector);
	float       Gain          = std::min(1.0f, std::min(BrickwallGain, KneeGain));
	Gain                      = std::max(Gain, 0.0f);

	const float ReductionDb = -20.0f * std::log10(std::max(Gain, 1.0e-6f));
	MaxReductionDb = std::max(MaxReductionDb, ReductionDb);

	// -- emit the delayed frame, then store the current one ---------------------------------------
	const std::uint32_t Slot = DelayIndex;
	float               OutL = DelayLeft[Slot] * Gain;
	float               OutR = DelayRight[Slot] * Gain;
	DelayLeft[Slot]  = InL;
	DelayRight[Slot] = InR;
	DelayIndex = (DelayIndex + 1u) % DelayLength;
	++SampleIndex;

	// One-ULP guard: `Gain <= threshold / |x|` holds in real arithmetic, but the product can round
	// up. This branch is counted so a test can prove it stays at (almost) zero.
	if (std::fabs(OutL) > static_cast<float>(ThresholdLinear))
	{
		OutL = std::copysign(static_cast<float>(ThresholdLinear), OutL);
		++CeilingGuards;
	}
	if (std::fabs(OutR) > static_cast<float>(ThresholdLinear))
	{
		OutR = std::copysign(static_cast<float>(ThresholdLinear), OutR);
		++CeilingGuards;
	}

	Left  = OutL;
	Right = OutR;
}

void FConvolutionReverbEffect::Configure(const float* IrSamples, std::uint32_t IrFrames,
	double IrSampleRate, double OutputSampleRate, float DryLevel, float WetLevel)
{
	Convolver.Reset();
	ResampledIr.clear();
	Dry = std::clamp(DryLevel, 0.0f, 4.0f);
	Wet = std::clamp(WetLevel, 0.0f, 8.0f);
	if (IrSamples == nullptr || IrFrames == 0u || !(IrSampleRate > 0.0) || !(OutputSampleRate > 0.0))
	{
		return;
	}

	if (std::fabs(IrSampleRate - OutputSampleRate) > 1.0)
	{
		ResampleImpulse(IrSamples, IrFrames, IrSampleRate, OutputSampleRate, ResampledIr);
	}
	else
	{
		ResampledIr.assign(IrSamples, IrSamples + IrFrames);
	}
	if (ResampledIr.size() > KMaxImpulseResponseFrames)
	{
		ResampledIr.resize(KMaxImpulseResponseFrames);
	}
	if (ResampledIr.empty())
	{
		return;
	}
	Convolver.Configure(ResampledIr.data(), static_cast<std::uint32_t>(ResampledIr.size()),
		KConvolutionBlockFrames);
}

void FConvolutionReverbEffect::Reset() noexcept
{
	Convolver.Reset();
}

void FConvolutionReverbEffect::Process(float& Left, float& Right) noexcept
{
	if (!Convolver.IsConfigured())
	{
		return;
	}
	float WetLeft  = 0.0f;
	float WetRight = 0.0f;
	Convolver.ProcessSample(Left, Right, WetLeft, WetRight);
	Left  = Left * Dry + WetLeft * Wet;
	Right = Right * Dry + WetRight * Wet;
}

void FEffectProcessor::Configure(const Maho::FAudioEffectDesc& Desc, double SampleRate,
	const float* IrSamples, std::uint32_t IrFrames, double IrSampleRate)
{
	EffectType  = Desc.Type;
	bConfigured = false;

	if (Desc.Type == Maho::EAudioEffectType::BiquadFilter)
	{
		Biquad.Configure(Desc.BiquadType, static_cast<double>(Desc.FrequencyHz),
			static_cast<double>(Desc.Q), static_cast<double>(Desc.GainDb), SampleRate);
		bConfigured = true;
	}
	else if (Desc.Type == Maho::EAudioEffectType::CompressorLimiter)
	{
		Limiter.Configure(Desc, SampleRate);
		bConfigured = Limiter.IsConfigured();
	}
	else if (Desc.Type == Maho::EAudioEffectType::ConvolutionReverb)
	{
		Reverb.Configure(IrSamples, IrFrames, IrSampleRate, SampleRate, Desc.DryLevel, Desc.WetLevel);
		bConfigured = Reverb.IsConfigured();
	}
}

void FEffectProcessor::Reset() noexcept
{
	Biquad.Reset();
	Limiter.Reset();
	Reverb.Reset();
}

void FEffectProcessor::Process(float& Left, float& Right) noexcept
{
	if (!bConfigured)
	{
		return;
	}
	switch (EffectType)
	{
	case Maho::EAudioEffectType::BiquadFilter:
		Biquad.Process(Left, Right);
		break;
	case Maho::EAudioEffectType::CompressorLimiter:
		Limiter.Process(Left, Right);
		break;
	case Maho::EAudioEffectType::ConvolutionReverb:
		Reverb.Process(Left, Right);
		break;
	default:
		break;
	}
}

std::uint32_t FEffectProcessor::LatencyFrames() const noexcept
{
	if (!bConfigured)
	{
		return 0u;
	}
	return EffectType == Maho::EAudioEffectType::ConvolutionReverb ? Reverb.LatencyFrames() : 0u;
}

float FEffectProcessor::MaxGainReductionDb() const noexcept
{
	if (!bConfigured || EffectType != Maho::EAudioEffectType::CompressorLimiter)
	{
		return 0.0f;
	}
	return Limiter.MaxGainReductionDb();
}

std::uint32_t FEffectProcessor::NumCeilingGuards() const noexcept
{
	if (!bConfigured || EffectType != Maho::EAudioEffectType::CompressorLimiter)
	{
		return 0u;
	}
	return Limiter.NumCeilingGuards();
}

void FEffectProcessor::ResetMeters() noexcept
{
	if (EffectType == Maho::EAudioEffectType::CompressorLimiter)
	{
		Limiter.ResetMeters();
	}
}

// =============================================================================================
// 4. Binaural state
// =============================================================================================

FBinauralTargets MakeBinauralTargets(const Maho::FAudioBinauralDesc& Desc, float Lateral,
	float Front, double SampleRate) noexcept
{
	FBinauralTargets Targets{};

	const double Rate      = std::max(SampleRate, 1000.0);
	const double HeadWidth = std::clamp(static_cast<double>(Desc.HeadWidthMeters), 0.01, 2.0);
	const double Speed     = std::clamp(static_cast<double>(Desc.SpeedOfSoundMetersPerSecond),
		100.0, 2000.0);
	const double HalfItd   = 0.5 * HeadWidth / Speed * Rate;
	const double BaseDelay = HalfItd + 1.0; // keeps the near-ear tap at least one sample old

	const float Side = std::clamp(Lateral, -1.0f, 1.0f);
	const float Lift = std::clamp(Front, -1.0f, 1.0f);
	Targets.DelayLeftSamples  = static_cast<float>(BaseDelay + HalfItd * static_cast<double>(Side));
	Targets.DelayRightSamples = static_cast<float>(BaseDelay - HalfItd * static_cast<double>(Side));

	const float AbsSide = std::fabs(Side);
	const float Depth   = std::clamp(Desc.IldDepth, 0.0f, 1.0f);
	const float FarGain = 1.0f - Depth * AbsSide;
	const bool  bSourceRight = Side >= 0.0f;
	Targets.GainLeft  = bSourceRight ? FarGain : 1.0f;
	Targets.GainRight = bSourceRight ? 1.0f : FarGain;

	const double MaxCutoff = std::clamp(static_cast<double>(Desc.IldMaxCutoffHz), 200.0, Rate * 0.49);
	const double MinCutoff = std::clamp(static_cast<double>(Desc.IldMinCutoffHz), 200.0, MaxCutoff);
	const double FarCutoff = MinCutoff + (MaxCutoff - MinCutoff) * (1.0 - static_cast<double>(AbsSide));
	const float  FarCoefficient  = OnePoleCoefficient(FarCutoff, Rate);
	const float  NearCoefficient = OnePoleCoefficient(MaxCutoff, Rate);
	Targets.LowPassLeft  = bSourceRight ? FarCoefficient : NearCoefficient;
	Targets.LowPassRight = bSourceRight ? NearCoefficient : FarCoefficient;

	// Front/back pinna cue: only a source behind the listener is darkened and comb-coloured.
	const float Rear = std::clamp(-Lift, 0.0f, 1.0f);
	const double RearCutoff = std::clamp(static_cast<double>(Desc.RearCutoffHz), 200.0, MaxCutoff);
	Targets.RearLowPass = OnePoleCoefficient(
		MaxCutoff + (RearCutoff - MaxCutoff) * static_cast<double>(Rear), Rate);
	Targets.PinnaGain   = std::clamp(Desc.PinnaReflectionGain, 0.0f, 1.0f) * Rear;
	Targets.PinnaDelay  = std::clamp<std::uint32_t>(Desc.PinnaReflectionSamples, 1u,
		KMaxPinnaDelaySamples - 1u);
	return Targets;
}

void FBinauralState::Reset() noexcept
{
	std::fill(std::begin(DelayLine), std::end(DelayLine), 0.0f);
	std::fill(std::begin(PinnaLine), std::end(PinnaLine), 0.0f);
	WriteIndex      = 0u;
	PinnaWrite      = 0u;
	ShadowLeft      = 0.0f;
	ShadowRight     = 0.0f;
	RearLeft        = 0.0f;
	RearRight       = 0.0f;
	Current         = FBinauralTargets{};
	Step            = FBinauralTargets{};
	FramesRemaining = 0u;
	bPrimed         = false;
}

void FBinauralState::BeginBlock(const FBinauralTargets& Targets, std::uint32_t FrameCount) noexcept
{
	if (FrameCount == 0u)
	{
		return;
	}
	if (!bPrimed)
	{
		// A voice that starts at a position must already be THERE on its first sample; ramping in
		// from the centre would smear the onset and make a deterministic impulse test meaningless.
		Current  = Targets;
		Step     = FBinauralTargets{};
		bPrimed  = true;
	}
	else
	{
		const float Inverse = 1.0f / static_cast<float>(FrameCount);
		Step.DelayLeftSamples  = (Targets.DelayLeftSamples - Current.DelayLeftSamples) * Inverse;
		Step.DelayRightSamples = (Targets.DelayRightSamples - Current.DelayRightSamples) * Inverse;
		Step.GainLeft          = (Targets.GainLeft - Current.GainLeft) * Inverse;
		Step.GainRight         = (Targets.GainRight - Current.GainRight) * Inverse;
		Step.LowPassLeft       = (Targets.LowPassLeft - Current.LowPassLeft) * Inverse;
		Step.LowPassRight      = (Targets.LowPassRight - Current.LowPassRight) * Inverse;
		Step.RearLowPass       = (Targets.RearLowPass - Current.RearLowPass) * Inverse;
		Step.PinnaGain         = (Targets.PinnaGain - Current.PinnaGain) * Inverse;
		Current.PinnaDelay     = Targets.PinnaDelay; // a discrete tap cannot be interpolated
		Step.PinnaDelay        = 0u;
	}
	FramesRemaining = FrameCount;
}

void FBinauralState::ProcessSample(float Input, float& OutLeft, float& OutRight) noexcept
{
	constexpr std::uint32_t DelayMask = KMaxBinauralDelaySamples - 1u;
	constexpr std::uint32_t PinnaMask = KMaxPinnaDelaySamples - 1u;

	DelayLine[WriteIndex] = Input;
	PinnaLine[PinnaWrite] = Input;

	const float DelayLeft  = std::clamp(Current.DelayLeftSamples, 1.0f,
		static_cast<float>(KMaxBinauralDelaySamples - 2u));
	const float DelayRight = std::clamp(Current.DelayRightSamples, 1.0f,
		static_cast<float>(KMaxBinauralDelaySamples - 2u));

	const auto ReadDelayed = [this](float DelaySamples) noexcept
	{
		const std::uint32_t Whole = static_cast<std::uint32_t>(DelaySamples);
		const float         Frac  = DelaySamples - static_cast<float>(Whole);
		const std::uint32_t Base  = WriteIndex + KMaxBinauralDelaySamples;
		const float         S0    = DelayLine[(Base - Whole) & (KMaxBinauralDelaySamples - 1u)];
		const float         S1    = DelayLine[(Base - Whole - 1u) & (KMaxBinauralDelaySamples - 1u)];
		return S0 + (S1 - S0) * Frac;
	};

	float Left  = ReadDelayed(DelayLeft);
	float Right = ReadDelayed(DelayRight);

	ShadowLeft  += Current.LowPassLeft * (Left - ShadowLeft);
	ShadowRight += Current.LowPassRight * (Right - ShadowRight);

	const std::uint32_t PinnaDelay = std::clamp(Current.PinnaDelay, 1u, KMaxPinnaDelaySamples - 1u);
	const float Pinna = PinnaLine[(PinnaWrite + KMaxPinnaDelaySamples - PinnaDelay) & PinnaMask];

	Left  = (ShadowLeft + Current.PinnaGain * Pinna) * Current.GainLeft;
	Right = (ShadowRight + Current.PinnaGain * Pinna) * Current.GainRight;

	RearLeft  += Current.RearLowPass * (Left - RearLeft);
	RearRight += Current.RearLowPass * (Right - RearRight);
	OutLeft  = RearLeft;
	OutRight = RearRight;

	WriteIndex = (WriteIndex + 1u) & DelayMask;
	PinnaWrite = (PinnaWrite + 1u) & PinnaMask;

	if (FramesRemaining > 0u)
	{
		Current.DelayLeftSamples  += Step.DelayLeftSamples;
		Current.DelayRightSamples += Step.DelayRightSamples;
		Current.GainLeft          += Step.GainLeft;
		Current.GainRight         += Step.GainRight;
		Current.LowPassLeft       += Step.LowPassLeft;
		Current.LowPassRight      += Step.LowPassRight;
		Current.RearLowPass       += Step.RearLowPass;
		Current.PinnaGain         += Step.PinnaGain;
		--FramesRemaining;
	}
}

// =============================================================================================
// 5. IMA-ADPCM container
// =============================================================================================

namespace
{

/// @brief Quantises one source sample to the 16-bit domain the ADPCM predictor works in.
template <typename TSample>
[[nodiscard]] inline std::int32_t ToPcm16(TSample Sample) noexcept;

template <>
[[nodiscard]] inline std::int32_t ToPcm16<std::int16_t>(std::int16_t Sample) noexcept
{
	return static_cast<std::int32_t>(Sample);
}

template <>
[[nodiscard]] inline std::int32_t ToPcm16<float>(float Sample) noexcept
{
	const double Clamped = std::clamp(static_cast<double>(Sample), -1.0, 1.0);
	return static_cast<std::int32_t>(std::lround(Clamped * 32767.0));
}

/// @brief The container encoder, generic over the source sample type.
///
/// `ToPcm16` is applied per sample, so `RegisterCompressedClip` never has to materialise a second
/// full-length int16 copy of a long music bed -- the float source is quantised as it is consumed.
template <typename TSource>
[[nodiscard]] std::uint32_t EncodeContainer(const TSource* Source, std::uint32_t NumFrames,
	std::uint32_t Channels, std::uint8_t* OutEncoded, std::uint64_t OutBytes) noexcept
{
	if (Source == nullptr || OutEncoded == nullptr || NumFrames == 0u || Channels == 0u
		|| Channels > 8u)
	{
		return 0u;
	}
	const std::uint64_t Required = ImaAdpcmEncodedBytes(NumFrames, Channels);
	if (OutBytes < Required)
	{
		return 0u;
	}

	// One running state per channel, carried across blocks: the block header stores whatever the
	// encoder was in when the block started, which is exactly what makes a block seekable.
	//
	// Block 0 needs a seed. Starting it at predictor 0 / index 0 makes the first ~20 samples of a
	// signal that begins on a steep slope (a 440 Hz tone at full scale has a ~1500 LSB/sample slope)
	// badly quantised while the step size climbs out of the floor -- a real, measurable SNR loss on
	// short clips, and the reason the seed is taken from the material itself rather than from a
	// constant. Both values travel in the block header, so the decoder reproduces them exactly.
	FAdpcmState States[8]{};
	for (std::uint32_t Channel = 0; Channel < Channels; ++Channel)
	{
		States[Channel].Predictor = ToPcm16<TSource>(Source[Channel]);
		const std::uint32_t Probe = NumFrames > 1u
			? std::min<std::uint32_t>(8u, NumFrames - 1u)
			: 0u;
		double DeltaSum = 0.0;
		for (std::uint32_t Frame = 0; Frame < Probe; ++Frame)
		{
			const std::int32_t Current = ToPcm16<TSource>(
				Source[static_cast<std::size_t>(Frame) * Channels + Channel]);
			const std::int32_t Next = ToPcm16<TSource>(
				Source[static_cast<std::size_t>(Frame + 1u) * Channels + Channel]);
			DeltaSum += std::fabs(static_cast<double>(Next - Current));
		}
		const double MeanDelta = Probe > 0u ? DeltaSum / static_cast<double>(Probe) : 0.0;
		// Pick the table entry whose step is about half the mean slope: the quantiser then sits in its
		// well-behaved middle range (nibble ~4-6) from the very first sample.
		std::int32_t Seed = 0;
		while (Seed < 88 && static_cast<double>(KImaStepTable[Seed]) < MeanDelta * 0.5)
		{
			++Seed;
		}
		States[Channel].Index = Seed;
	}
	const std::uint32_t NumBlocks =
		(NumFrames + KImaAdpcmBlockFrames - 1u) / KImaAdpcmBlockFrames;
	for (std::uint32_t Block = 0; Block < NumBlocks; ++Block)
	{
		const std::uint32_t FirstFrame = Block * KImaAdpcmBlockFrames;
		const std::uint32_t Frames     = BlockFrameCount(NumFrames, Block);
		for (std::uint32_t Channel = 0; Channel < Channels; ++Channel)
		{
			const std::uint64_t Offset = ChannelBlockOffset(Block, Channel, Channels);
			std::uint8_t* const Bytes  = OutEncoded + Offset;
			std::memset(Bytes, 0, static_cast<std::size_t>(ImaAdpcmChannelBlockBytes()));
			const std::uint32_t Predictor =
				static_cast<std::uint32_t>(static_cast<std::uint16_t>(States[Channel].Predictor));
			Bytes[0] = static_cast<std::uint8_t>(Predictor & 0xFFu);
			Bytes[1] = static_cast<std::uint8_t>((Predictor >> 8u) & 0xFFu);
			Bytes[2] = static_cast<std::uint8_t>(States[Channel].Index & 0x7Fu);
			Bytes[3] = 0u;

			for (std::uint32_t Frame = 0; Frame < KImaAdpcmBlockFrames; ++Frame)
			{
				const std::int32_t Sample = Frame < Frames
					? ToPcm16<TSource>(
						Source[static_cast<std::size_t>(FirstFrame + Frame) * Channels + Channel])
					: 0;
				const std::uint8_t Nibble = EncodeImaNibble(States[Channel], Sample);
				std::uint8_t&      Byte   = Bytes[KImaAdpcmHeaderBytes + Frame / 2u];
				if ((Frame & 1u) == 0u)
				{
					Byte = static_cast<std::uint8_t>(Byte | (Nibble & 0x0Fu));
				}
				else
				{
					Byte = static_cast<std::uint8_t>(Byte | ((Nibble & 0x0Fu) << 4u));
				}
			}
		}
	}
	return static_cast<std::uint32_t>(Required);
}

} // namespace

std::uint32_t EncodeImaAdpcm(const std::int16_t* Pcm, std::uint32_t NumFrames,
	std::uint32_t Channels, std::uint8_t* OutEncoded, std::uint64_t OutBytes) noexcept
{
	return EncodeContainer<std::int16_t>(Pcm, NumFrames, Channels, OutEncoded, OutBytes);
}

std::uint32_t EncodeImaAdpcmFloat(const float* Interleaved, std::uint32_t NumFrames,
	std::uint32_t Channels, std::uint8_t* OutEncoded, std::uint64_t OutBytes) noexcept
{
	return EncodeContainer<float>(Interleaved, NumFrames, Channels, OutEncoded, OutBytes);
}

template <typename TSample>
[[nodiscard]] bool DecodeBlockImpl(const std::uint8_t* Encoded, std::uint64_t EncodedBytes,
	std::uint32_t Channels, std::uint32_t TotalFrames, std::uint32_t BlockIndex, TSample* OutPcm,
	std::uint32_t& OutFrames) noexcept
{
	OutFrames = 0u;
	if (Encoded == nullptr || OutPcm == nullptr || Channels == 0u || Channels > 8u)
	{
		return false;
	}
	const std::uint32_t Frames = BlockFrameCount(TotalFrames, BlockIndex);
	if (Frames == 0u)
	{
		return false;
	}
	const std::uint64_t Required = ImaAdpcmEncodedBytes(TotalFrames, Channels);
	if (EncodedBytes < Required)
	{
		return false;
	}

	for (std::uint32_t Channel = 0; Channel < Channels; ++Channel)
	{
		const std::uint64_t Offset =
			ChannelBlockOffset(BlockIndex, Channel, Channels);
		const std::uint8_t* Header = Encoded + Offset;
		FAdpcmState State{};
		State.Predictor = ReadHeaderPredictor(Header);
		State.Index     = static_cast<std::int32_t>(Header[2] & 0x7Fu);
		if (State.Index > 88)
		{
			State.Index = 88;
		}
		const std::uint8_t* Nibbles = Header + KImaAdpcmHeaderBytes;
		for (std::uint32_t Frame = 0; Frame < Frames; ++Frame)
		{
			const std::uint8_t Byte = Nibbles[Frame / 2u];
			const std::uint8_t Nibble = ((Frame & 1u) == 0u)
				? static_cast<std::uint8_t>(Byte & 0x0Fu)
				: static_cast<std::uint8_t>((Byte >> 4u) & 0x0Fu);
			const std::int32_t Sample = DecodeImaNibble(State, Nibble);
			const std::size_t  Index =
				(static_cast<std::size_t>(Frame) * Channels) + Channel;
			if constexpr (std::is_same_v<TSample, float>)
			{
				OutPcm[Index] = static_cast<float>(
					static_cast<double>(Sample) / 32767.0);
			}
			else
			{
				OutPcm[Index] = static_cast<TSample>(Sample);
			}
		}
	}
	OutFrames = Frames;
	return true;
}

bool DecodeImaAdpcmBlock(const std::uint8_t* Encoded, std::uint64_t EncodedBytes,
	std::uint32_t Channels, std::uint32_t TotalFrames, std::uint32_t BlockIndex,
	std::int16_t* OutPcm, std::uint32_t& OutFrames) noexcept
{
	return DecodeBlockImpl(Encoded, EncodedBytes, Channels, TotalFrames, BlockIndex, OutPcm,
		OutFrames);
}

bool DecodeImaAdpcmBlockFloat(const std::uint8_t* Encoded, std::uint64_t EncodedBytes,
	std::uint32_t Channels, std::uint32_t TotalFrames, std::uint32_t BlockIndex, float* OutSamples,
	std::uint32_t& OutFrames) noexcept
{
	return DecodeBlockImpl(Encoded, EncodedBytes, Channels, TotalFrames, BlockIndex, OutSamples,
		OutFrames);
}

// =============================================================================================
// 6. Procedural room impulses
// =============================================================================================

void ResampleImpulse(const float* Samples, std::uint32_t Frames, double SourceRate,
	double TargetRate, std::vector<float>& OutSamples)
{
	OutSamples.clear();
	if (Samples == nullptr || Frames == 0u || !(SourceRate > 0.0) || !(TargetRate > 0.0))
	{
		return;
	}
	const double Ratio = SourceRate / TargetRate;
	double       TargetFrames = std::ceil(static_cast<double>(Frames) / Ratio);
	if (TargetFrames < 1.0)
	{
		TargetFrames = 1.0;
	}
	if (TargetFrames > static_cast<double>(KMaxImpulseResponseFrames))
	{
		TargetFrames = static_cast<double>(KMaxImpulseResponseFrames);
	}
	const std::uint32_t Count = static_cast<std::uint32_t>(TargetFrames);
	OutSamples.resize(Count);
	const double LastSource = static_cast<double>(Frames - 1u);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const double Position = std::min(static_cast<double>(Index) * Ratio, LastSource);
		const std::uint32_t Index0 = static_cast<std::uint32_t>(Position);
		const std::uint32_t Index1 = std::min(Index0 + 1u, Frames - 1u);
		const float         Frac   = static_cast<float>(Position - static_cast<double>(Index0));
		OutSamples[Index] = Samples[Index0] + (Samples[Index1] - Samples[Index0]) * Frac;
	}
}

void GenerateReverbImpulse(Maho::EAudioReverbPresetType Preset, double SampleRate,
	std::vector<float>& OutSamples)
{
	OutSamples.clear();
	if (!(SampleRate > 0.0) || SampleRate > 384000.0)
	{
		return;
	}

	double Seconds      = 1.8;
	double Rt60         = 2.4;
	double PreDelay     = 0.012;
	double DampingHigh  = 11000.0;
	double DampingLow   = 3000.0;
	double TailLevel    = 1.0;
	double SparseMask   = 1.0;
	const FEarlyReflection* Early = KHallEarly;
	std::size_t EarlyCount = sizeof(KHallEarly) / sizeof(KHallEarly[0]);

	switch (Preset)
	{
	case Maho::EAudioReverbPresetType::Cave:
		Seconds     = 2.4;
		Rt60        = 3.6;
		PreDelay    = 0.025;
		DampingHigh = 6000.0;
		DampingLow  = 1500.0;
		TailLevel   = 1.0;
		Early       = KCaveEarly;
		EarlyCount  = sizeof(KCaveEarly) / sizeof(KCaveEarly[0]);
		break;
	case Maho::EAudioReverbPresetType::Outdoor:
		Seconds     = 0.7;
		Rt60        = 0.8;
		PreDelay    = 0.004;
		DampingHigh = 16000.0;
		DampingLow  = 6000.0;
		TailLevel   = 0.55;
		SparseMask  = 0.18;
		Early       = KOutdoorEarly;
		EarlyCount  = sizeof(KOutdoorEarly) / sizeof(KOutdoorEarly[0]);
		break;
	case Maho::EAudioReverbPresetType::Hall:
	default:
		break;
	}

	const std::uint32_t TotalFrames = static_cast<std::uint32_t>(
		std::max(1.0, std::round(Seconds * SampleRate)));
	const std::uint32_t PreDelayFrames = static_cast<std::uint32_t>(
		std::max(0.0, std::round(PreDelay * SampleRate)));
	OutSamples.assign(TotalFrames, 0.0f);

	// -- diffuse tail: deterministic noise under an exponential RT60 envelope ---------------------
	std::uint32_t State = ReverbSeed(Preset);
	float         LowPass = 0.0f;
	const std::uint32_t TailFrames = TotalFrames > PreDelayFrames
		? TotalFrames - PreDelayFrames
		: 0u;
	for (std::uint32_t Frame = 0; Frame < TailFrames; ++Frame)
	{
		const double Time = static_cast<double>(Frame) / SampleRate;
		const double Envelope = std::exp(-6.907755278982137 * Time / Rt60);
		const double Blend = std::min(1.0, Time / std::max(Seconds, 1.0e-6));
		const double Cutoff = DampingHigh + (DampingLow - DampingHigh) * Blend;
		const float  Coefficient = OnePoleCoefficient(Cutoff, SampleRate);

		// Sparse presets keep a deterministic subset of the noise, then scale it up: an outdoor IR
		// is a handful of reflections, not a dense hall tail.
		std::uint32_t Raw = SplitMix32(State);
		float Noise = static_cast<float>(
			static_cast<double>(Raw >> 8u) / 8388608.0 - 1.0);
		if (SparseMask < 1.0)
		{
			Noise = ((Raw % 1000u) < static_cast<std::uint32_t>(SparseMask * 1000.0))
				? Noise / static_cast<float>(SparseMask)
				: 0.0f;
		}
		LowPass += Coefficient * (Noise - LowPass);
		OutSamples[PreDelayFrames + Frame] = static_cast<float>(
			static_cast<double>(LowPass) * Envelope * TailLevel);
	}

	// -- explicit early reflections ----------------------------------------------------------------
	for (std::size_t Tap = 0; Tap < EarlyCount; ++Tap)
	{
		const double DelayFrames = Early[Tap].TimeSeconds * SampleRate;
		const std::uint32_t Index = static_cast<std::uint32_t>(
			std::min<double>(std::round(DelayFrames), static_cast<double>(TotalFrames - 1u)));
		OutSamples[Index] += static_cast<float>(Early[Tap].Gain);
	}

	// -- normalise the peak to 1.0: the wet level is then a real mix control, not a fudge factor ---
	float Peak = 0.0f;
	for (const float Sample : OutSamples)
	{
		Peak = std::max(Peak, std::fabs(Sample));
	}
	if (Peak > 1.0e-9f)
	{
		const float Scale = 1.0f / Peak;
		for (float& Sample : OutSamples)
		{
			Sample *= Scale;
		}
	}
}

} // namespace Maho::AudioDsp
