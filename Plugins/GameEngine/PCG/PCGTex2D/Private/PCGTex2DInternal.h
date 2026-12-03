/// @file
/// @brief Private plumbing shared by the `PCGTex2D` translation units: the module class declaration and
///        the small, dependency-free image / noise / colour helpers every generator uses.
///
/// Nothing here is exported (the DLL's only public surface is `PCGTex2D/IPCGTex2D.h`) and nothing here
/// names a GPU type: the whole bake happens in `float` working images that are quantized to RGBA8 once,
/// in `FImage4f::ToRgba8`, which is the only place a byte is written.
///
/// Why a float working image instead of drawing straight into bytes:
///   - The distance-field rasterizers (`GroundMarks`, `SignTexture`) want to ACCUMULATE coverage and
///     then anti-alias once, and repeated 8-bit accumulation bands.
///   - The normal-map generators (`GroundDetailPair`, `DecalAtlas`) need the height field at full
///     precision before the difference operator, or the slope terraces into visible 8-bit steps.
///   - The smoke/flipbook gradients want a smooth `0..1` density; quantizing twice would band them.
#pragma once

#include <Core/Module/Module.h>
#include <Math/IMath.h>
#include <PCGTex2D/IPCGTex2D.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace Maho::PCGTex2D::Detail
{

/// @brief `true` when `V` is a usable positive extent (finite and above zero).
[[nodiscard]] inline bool IsPositiveExtent(float V) noexcept
{
	return std::isfinite(V) && V > 0.0f;
}

/// @brief `V` clamped into `[0, 1]` (a NaN becomes `0`, never a propagating NaN).
[[nodiscard]] inline float Saturate(float V) noexcept
{
	if (!(V > 0.0f))
	{
		return 0.0f;
	}
	return (V < 1.0f) ? V : 1.0f;
}

/// @brief `V` clamped into `[Low, High]`.
[[nodiscard]] inline float Clamp(float V, float Low, float High) noexcept
{
	return (V < Low) ? Low : ((V > High) ? High : V);
}

/// @brief Linear interpolation with `T` already clamped by the caller.
[[nodiscard]] inline float Lerp(float A, float B, float T) noexcept
{
	return A + (B - A) * T;
}

/// @brief The classic Hermite smoothstep of `T` clamped into `[0, 1]`.
[[nodiscard]] inline float SmoothStep(float T) noexcept
{
	const float X = Saturate(T);
	return X * X * (3.0f - 2.0f * X);
}

/// @brief Smoothstep between two edges (`Edge0 == Edge1` becomes a hard step, never a divide by zero).
[[nodiscard]] inline float SmoothStepRange(float Edge0, float Edge1, float V) noexcept
{
	const float Span = Edge1 - Edge0;
	if (std::fabs(Span) <= 1.0e-8f)
	{
		return (V < Edge0) ? 0.0f : 1.0f;
	}
	return SmoothStep((V - Edge0) / Span);
}

/// @brief `0.5 + 0.5 * V` with `V` clamped to `[-1, 1]`: the signed-to-unorm encoding of a normal axis.
[[nodiscard]] inline float EncodeSigned(float V) noexcept
{
	return 0.5f + 0.5f * Clamp(V, -1.0f, 1.0f);
}

/// @brief A 32-bit avalanche hash (the one reusable integer primitive behind every deterministic field).
[[nodiscard]] inline std::uint32_t HashMix(std::uint32_t Value) noexcept
{
	Value ^= Value >> 16u;
	Value *= 0x7FEB352Du;
	Value ^= Value >> 15u;
	Value *= 0x846CA68Bu;
	Value ^= Value >> 16u;
	return Value;
}

/// @brief Hashes one 2D lattice corner together with the caller's seed.
[[nodiscard]] inline std::uint32_t HashLattice2D(std::int32_t X, std::int32_t Y,
	std::uint32_t Seed) noexcept
{
	std::uint32_t Hash = Seed ^ 0x9E3779B9u;
	Hash = HashMix(Hash ^ static_cast<std::uint32_t>(X) * 0x85EBCA6Bu);
	Hash = HashMix(Hash ^ static_cast<std::uint32_t>(Y) * 0xC2B2AE35u);
	return Hash;
}

/// @brief Maps the low 24 bits of a hash into `[-1, 1]` (never a full 32-bit cast).
[[nodiscard]] inline float HashToSigned(std::uint32_t Hash) noexcept
{
	const std::uint32_t Bits = Hash & 0x00FFFFFFu;
	return (static_cast<float>(Bits) / 8388607.5f) - 1.0f;
}

/// @brief A quintic fade (`6t^5 - 15t^4 + 10t^3`) for a C2-continuous lattice interpolation.
[[nodiscard]] inline float QuinticFade(float T) noexcept
{
	return T * T * T * (T * ((T * 6.0f) - 15.0f) + 10.0f);
}

/// @brief A positive modulo that folds any integer lattice coordinate into `[0, Period)`.
[[nodiscard]] inline std::int32_t WrapLattice(std::int32_t X, std::int32_t Period) noexcept
{
	if (Period <= 0)
	{
		return X;
	}
	const std::int32_t Modulo = X % Period;
	return (Modulo < 0) ? (Modulo + Period) : Modulo;
}

/// @brief Smooth 2D value noise in `[-1, 1]` (quintic fade, no table, no state).
[[nodiscard]] inline float ValueNoise2D(float X, float Y, std::uint32_t Seed) noexcept
{
	const float FloorX = std::floor(X);
	const float FloorY = std::floor(Y);
	const auto CellX = static_cast<std::int32_t>(FloorX);
	const auto CellY = static_cast<std::int32_t>(FloorY);

	const float FadeX = QuinticFade(X - FloorX);
	const float FadeY = QuinticFade(Y - FloorY);

	const float V00 = HashToSigned(HashLattice2D(CellX, CellY, Seed));
	const float V10 = HashToSigned(HashLattice2D(CellX + 1, CellY, Seed));
	const float V01 = HashToSigned(HashLattice2D(CellX, CellY + 1, Seed));
	const float V11 = HashToSigned(HashLattice2D(CellX + 1, CellY + 1, Seed));

	const float Bottom = Lerp(V00, V10, FadeX);
	const float Top    = Lerp(V01, V11, FadeX);
	return Lerp(Bottom, Top, FadeY);
}

/// @brief `Octaves` of `ValueNoise2D` at doubling frequency, normalized back into `[-1, 1]`.
[[nodiscard]] inline float Fbm2D(float X, float Y, std::uint32_t Seed, int Octaves) noexcept
{
	if (Octaves <= 0)
	{
		return 0.0f;
	}
	float Sum = 0.0f;
	float Amplitude = 1.0f;
	float Normalization = 0.0f;
	float Frequency = 1.0f;
	for (int Octave = 0; Octave < Octaves; ++Octave)
	{
		Sum += ValueNoise2D(X * Frequency, Y * Frequency,
			Seed + static_cast<std::uint32_t>(Octave) * 0x9E3779B9u) * Amplitude;
		Normalization += Amplitude;
		Amplitude *= 0.5f;
		Frequency *= 2.0f;
	}
	return (Normalization > 0.0f) ? (Sum / Normalization) : 0.0f;
}

/// @brief A SEAMLESS (periodic) value noise: the lattice wraps every `Period` cells in X and Y.
[[nodiscard]] inline float PeriodicValueNoise2D(float X, float Y, std::int32_t Period,
	std::uint32_t Seed) noexcept
{
	if (Period <= 0)
	{
		return 0.0f;
	}
	const float FloorX = std::floor(X);
	const float FloorY = std::floor(Y);
	const auto BaseX = static_cast<std::int32_t>(FloorX);
	const auto BaseY = static_cast<std::int32_t>(FloorY);

	const float FadeX = QuinticFade(X - FloorX);
	const float FadeY = QuinticFade(Y - FloorY);

	const std::int32_t X0 = WrapLattice(BaseX, Period);
	const std::int32_t Y0 = WrapLattice(BaseY, Period);
	const std::int32_t X1 = WrapLattice(BaseX + 1, Period);
	const std::int32_t Y1 = WrapLattice(BaseY + 1, Period);

	const float V00 = HashToSigned(HashLattice2D(X0, Y0, Seed));
	const float V10 = HashToSigned(HashLattice2D(X1, Y0, Seed));
	const float V01 = HashToSigned(HashLattice2D(X0, Y1, Seed));
	const float V11 = HashToSigned(HashLattice2D(X1, Y1, Seed));

	const float Bottom = Lerp(V00, V10, FadeX);
	const float Top    = Lerp(V01, V11, FadeX);
	return Lerp(Bottom, Top, FadeY);
}

/// @brief A seamless multi-octave noise whose every octave keeps the SAME tile size (`Period` cells).
[[nodiscard]] inline float PeriodicFbm2D(float X, float Y, std::int32_t BasePeriod,
	std::uint32_t Seed, int Octaves) noexcept
{
	if (BasePeriod <= 0 || Octaves <= 0)
	{
		return 0.0f;
	}
	float Sum = 0.0f;
	float Amplitude = 1.0f;
	float Normalization = 0.0f;
	std::int32_t Period = BasePeriod;
	for (int Octave = 0; Octave < Octaves; ++Octave)
	{
		// The tile is always ONE unit of `[0 .. 1)` on both axes: raising `Period` raises the frequency
		// without ever leaving that window, which is exactly what keeps every octave seamless.
		Sum += PeriodicValueNoise2D(X * static_cast<float>(Period), Y * static_cast<float>(Period),
			Period, Seed + static_cast<std::uint32_t>(Octave) * 0x85EBCA6Bu) * Amplitude;
		Normalization += Amplitude;
		Amplitude *= 0.5f;
		Period *= 2;
	}
	return (Normalization > 0.0f) ? (Sum / Normalization) : 0.0f;
}

/// @brief A ridged variant (`1 - |noise|`) that turns smooth fBm into thin crack-like crests.
[[nodiscard]] inline float RidgedFbm2D(float X, float Y, std::uint32_t Seed, int Octaves,
	float Sharpness) noexcept
{
	const float Noise = Fbm2D(X, Y, Seed, Octaves);
	const float Ridge = 1.0f - std::fabs(Noise);
	return std::pow(Saturate(Ridge), std::max(Sharpness, 0.05f));
}

/// @brief A float working image with one plane per RGBA channel.
struct FImage4f
{
	std::uint32_t      Width  = 0;
	std::uint32_t      Height = 0;
	std::vector<float> R;
	std::vector<float> G;
	std::vector<float> B;
	std::vector<float> A;

	/// @brief Allocates `InWidth x InHeight` and clears every plane to `Fill`.
	void Resize(std::uint32_t InWidth, std::uint32_t InHeight, float Fill = 0.0f)
	{
		Width  = InWidth;
		Height = InHeight;
		const std::size_t Count = static_cast<std::size_t>(InWidth) * InHeight;
		R.assign(Count, Fill);
		G.assign(Count, Fill);
		B.assign(Count, Fill);
		A.assign(Count, Fill);
	}

	/// @brief `true` when the four planes are allocated for the current extent.
	[[nodiscard]] bool IsAllocated() const noexcept
	{
		const std::size_t Count = static_cast<std::size_t>(Width) * Height;
		return Width > 0 && Height > 0 && R.size() == Count && G.size() == Count && B.size() == Count
			&& A.size() == Count;
	}

	/// @brief The flat index of pixel `(X, Y)`.
	[[nodiscard]] std::size_t Index(std::uint32_t X, std::uint32_t Y) const noexcept
	{
		return static_cast<std::size_t>(Y) * Width + X;
	}

	/// @brief Writes one RGBA float texel (the caller keeps every channel inside `[0, 1]`).
	void Set(std::uint32_t X, std::uint32_t Y, float InR, float InG, float InB, float InA) noexcept
	{
		if (X >= Width || Y >= Height)
		{
			return;
		}
		const std::size_t Slot = Index(X, Y);
		R[Slot] = InR;
		G[Slot] = InG;
		B[Slot] = InB;
		A[Slot] = InA;
	}

	/// @brief Bilinear sample of one plane with wrap-around addressing (used by the seamless normal pass).
	[[nodiscard]] float SampleWrapped(const std::vector<float>& Plane, float U, float V) const noexcept
	{
		if (!IsAllocated() || Plane.size() != R.size())
		{
			return 0.0f;
		}
		const float X = U * static_cast<float>(Width);
		const float Y = V * static_cast<float>(Height);
		const auto BaseX = static_cast<std::int32_t>(std::floor(X));
		const auto BaseY = static_cast<std::int32_t>(std::floor(Y));
		const float FracX = X - static_cast<float>(BaseX);
		const float FracY = Y - static_cast<float>(BaseY);
		const auto X0 = static_cast<std::uint32_t>(WrapLattice(BaseX, static_cast<std::int32_t>(Width)));
		const auto Y0 = static_cast<std::uint32_t>(WrapLattice(BaseY, static_cast<std::int32_t>(Height)));
		const auto X1 = static_cast<std::uint32_t>(WrapLattice(BaseX + 1, static_cast<std::int32_t>(Width)));
		const auto Y1 = static_cast<std::uint32_t>(WrapLattice(BaseY + 1, static_cast<std::int32_t>(Height)));
		const float V00 = Plane[Index(X0, Y0)];
		const float V10 = Plane[Index(X1, Y0)];
		const float V01 = Plane[Index(X0, Y1)];
		const float V11 = Plane[Index(X1, Y1)];
		return Lerp(Lerp(V00, V10, FracX), Lerp(V01, V11, FracX), FracY);
	}

	/// @brief Quantizes the four planes into the tightly packed RGBA8 value the ABI returns.
	[[nodiscard]] FPCGImage2D ToRgba8() const
	{
		FPCGImage2D Image;
		if (!IsAllocated())
		{
			return Image;
		}
		Image.Width  = Width;
		Image.Height = Height;
		Image.Rgba8.resize(static_cast<std::size_t>(Width) * Height * 4u);
		const auto ToByte = [](float Value) -> std::byte
		{
			const int Quantized = static_cast<int>(std::lround(Saturate(Value) * 255.0f));
			return static_cast<std::byte>(static_cast<unsigned char>(
				(Quantized < 0) ? 0 : ((Quantized > 255) ? 255 : Quantized)));
		};
		for (std::size_t Slot = 0; Slot < R.size(); ++Slot)
		{
			Image.Rgba8[Slot * 4u + 0u] = ToByte(R[Slot]);
			Image.Rgba8[Slot * 4u + 1u] = ToByte(G[Slot]);
			Image.Rgba8[Slot * 4u + 2u] = ToByte(B[Slot]);
			Image.Rgba8[Slot * 4u + 3u] = ToByte(A[Slot]);
		}
		return Image;
	}
};

// ---- anti-aliased coverage rasterizers -------------------------------------------------------------
//
// Every 2D generator (road markings, sign plates, stencil frames) paints through these four primitives
// into ONE float coverage plane, so the anti-aliasing rule (a half-pixel feather on an exact distance)
// lives in exactly one place and no shape is ever drawn with a second, slightly different rule.

/// @brief Max-blends one coverage value into one plane (paint never erases earlier paint).
inline void BlendMax(std::vector<float>& Plane, std::size_t Slot, float Coverage) noexcept
{
	const float Value = Saturate(Coverage);
	if (Value > Plane[Slot])
	{
		Plane[Slot] = Value;
	}
}

/// @brief The exact distance from `(PX, PY)` to the segment `A -> B` (a degenerate segment is a point).
[[nodiscard]] inline float DistanceToSegment(float PX, float PY, float Ax, float Ay, float Bx,
	float By) noexcept
{
	const float EdgeX = Bx - Ax;
	const float EdgeY = By - Ay;
	const float LengthSq = EdgeX * EdgeX + EdgeY * EdgeY;
	float T = 0.0f;
	if (LengthSq > 1.0e-12f)
	{
		T = ((PX - Ax) * EdgeX + (PY - Ay) * EdgeY) / LengthSq;
		T = Clamp(T, 0.0f, 1.0f);
	}
	const float DeltaX = PX - (Ax + EdgeX * T);
	const float DeltaY = PY - (Ay + EdgeY * T);
	return std::sqrt(DeltaX * DeltaX + DeltaY * DeltaY);
}

/// @brief Anti-aliased capsule: max-blends `Intensity` into `Plane` wherever the segment covers a pixel.
inline void RasterSegment(FImage4f& Image, std::vector<float>& Plane, float Ax, float Ay, float Bx,
	float By, float HalfWidthPixels, float Intensity) noexcept
{
	if (!Image.IsAllocated() || Plane.size() != Image.R.size() || !(Intensity > 0.0f))
	{
		return;
	}
	// A line thinner than a pixel still has to show up: a sub-pixel capsule keeps its energy.
	const float HalfWidth = std::max(HalfWidthPixels, 0.55f);
	const float Reach = HalfWidth + 1.0f;
	const auto MinX = static_cast<std::int32_t>(std::floor(std::min(Ax, Bx) - Reach));
	const auto MaxX = static_cast<std::int32_t>(std::ceil(std::max(Ax, Bx) + Reach));
	const auto MinY = static_cast<std::int32_t>(std::floor(std::min(Ay, By) - Reach));
	const auto MaxY = static_cast<std::int32_t>(std::ceil(std::max(Ay, By) + Reach));

	const auto ClampedMinX = std::max<std::int32_t>(MinX, 0);
	const auto ClampedMaxX = std::min<std::int32_t>(MaxX, static_cast<std::int32_t>(Image.Width) - 1);
	const auto ClampedMinY = std::max<std::int32_t>(MinY, 0);
	const auto ClampedMaxY = std::min<std::int32_t>(MaxY, static_cast<std::int32_t>(Image.Height) - 1);

	for (std::int32_t Y = ClampedMinY; Y <= ClampedMaxY; ++Y)
	{
		for (std::int32_t X = ClampedMinX; X <= ClampedMaxX; ++X)
		{
			const float Distance = DistanceToSegment(static_cast<float>(X) + 0.5f,
				static_cast<float>(Y) + 0.5f, Ax, Ay, Bx, By);
			const float Coverage = Clamp(HalfWidth + 0.5f - Distance, 0.0f, 1.0f);
			if (Coverage > 0.0f)
			{
				BlendMax(Plane, Image.Index(static_cast<std::uint32_t>(X),
							 static_cast<std::uint32_t>(Y)), Coverage * Intensity);
			}
		}
	}
}

/// @brief Anti-aliased dashed capsule: `OnLength` painted, `OffLength` skipped, in pixels.
inline void RasterDashedSegment(FImage4f& Image, std::vector<float>& Plane, float Ax, float Ay,
	float Bx, float By, float HalfWidthPixels, float Intensity, float OnLength,
	float OffLength) noexcept
{
	const float DeltaX = Bx - Ax;
	const float DeltaY = By - Ay;
	const float Length = std::sqrt(DeltaX * DeltaX + DeltaY * DeltaY);
	if (!(Length > 1.0e-5f) || !(OnLength > 0.0f))
	{
		RasterSegment(Image, Plane, Ax, Ay, Bx, By, HalfWidthPixels, Intensity);
		return;
	}
	const float DirX = DeltaX / Length;
	const float DirY = DeltaY / Length;
	float Cursor = 0.0f;
	while (Cursor < Length)
	{
		const float DashEnd = std::min(Cursor + OnLength, Length);
		RasterSegment(Image, Plane, Ax + DirX * Cursor, Ay + DirY * Cursor, Ax + DirX * DashEnd,
			Ay + DirY * DashEnd, HalfWidthPixels, Intensity);
		Cursor = DashEnd + OffLength;
	}
}

/// @brief Anti-aliased filled disc, max-blended into one plane.
inline void RasterDisc(FImage4f& Image, std::vector<float>& Plane, float CenterX, float CenterY,
	float Radius, float Intensity) noexcept
{
	if (!Image.IsAllocated() || Plane.size() != Image.R.size() || !(Radius > 0.0f)
		|| !(Intensity > 0.0f))
	{
		return;
	}
	const auto MinX = std::max<std::int32_t>(
		static_cast<std::int32_t>(std::floor(CenterX - Radius - 1.0f)), 0);
	const auto MaxX = std::min<std::int32_t>(
		static_cast<std::int32_t>(std::ceil(CenterX + Radius + 1.0f)),
		static_cast<std::int32_t>(Image.Width) - 1);
	const auto MinY = std::max<std::int32_t>(
		static_cast<std::int32_t>(std::floor(CenterY - Radius - 1.0f)), 0);
	const auto MaxY = std::min<std::int32_t>(
		static_cast<std::int32_t>(std::ceil(CenterY + Radius + 1.0f)),
		static_cast<std::int32_t>(Image.Height) - 1);
	for (std::int32_t Y = MinY; Y <= MaxY; ++Y)
	{
		for (std::int32_t X = MinX; X <= MaxX; ++X)
		{
			const float DeltaX = static_cast<float>(X) + 0.5f - CenterX;
			const float DeltaY = static_cast<float>(Y) + 0.5f - CenterY;
			const float Distance = std::sqrt(DeltaX * DeltaX + DeltaY * DeltaY);
			const float Coverage = Clamp(Radius + 0.5f - Distance, 0.0f, 1.0f);
			if (Coverage > 0.0f)
			{
				BlendMax(Plane, Image.Index(static_cast<std::uint32_t>(X),
							 static_cast<std::uint32_t>(Y)), Coverage * Intensity);
			}
		}
	}
}

/// @brief Anti-aliased annulus (a stroked circle) of `Radius` and `HalfWidth` pixels.
inline void RasterRing(FImage4f& Image, std::vector<float>& Plane, float CenterX, float CenterY,
	float Radius, float HalfWidthPixels, float Intensity) noexcept
{
	if (!Image.IsAllocated() || Plane.size() != Image.R.size() || !(Radius > 0.0f)
		|| !(Intensity > 0.0f))
	{
		return;
	}
	const float HalfWidth = std::max(HalfWidthPixels, 0.55f);
	const float Reach = Radius + HalfWidth + 1.0f;
	const auto MinX = std::max<std::int32_t>(
		static_cast<std::int32_t>(std::floor(CenterX - Reach)), 0);
	const auto MaxX = std::min<std::int32_t>(
		static_cast<std::int32_t>(std::ceil(CenterX + Reach)),
		static_cast<std::int32_t>(Image.Width) - 1);
	const auto MinY = std::max<std::int32_t>(
		static_cast<std::int32_t>(std::floor(CenterY - Reach)), 0);
	const auto MaxY = std::min<std::int32_t>(
		static_cast<std::int32_t>(std::ceil(CenterY + Reach)),
		static_cast<std::int32_t>(Image.Height) - 1);
	for (std::int32_t Y = MinY; Y <= MaxY; ++Y)
	{
		for (std::int32_t X = MinX; X <= MaxX; ++X)
		{
			const float DeltaX = static_cast<float>(X) + 0.5f - CenterX;
			const float DeltaY = static_cast<float>(Y) + 0.5f - CenterY;
			const float Distance = std::sqrt(DeltaX * DeltaX + DeltaY * DeltaY);
			const float Coverage = Clamp(HalfWidth + 0.5f - std::fabs(Distance - Radius), 0.0f, 1.0f);
			if (Coverage > 0.0f)
			{
				BlendMax(Plane, Image.Index(static_cast<std::uint32_t>(X),
							 static_cast<std::uint32_t>(Y)), Coverage * Intensity);
			}
		}
	}
}

} // namespace Maho::PCGTex2D::Detail

namespace Maho::PCGTex2D
{

/// @brief The anonymous `PCGTex2D` module: `IModule` lifecycle plus the whole `IPCGTex2DService`.
///
/// The service is a pure function table (no cache, no lock, no device), so it installs FIRST in any
/// batch, answers from any thread, and unloads without a teardown order to respect.
class FPCGTex2DService final
	: public Maho::IModule
	, public Maho::IPCGTex2DService
{
public:
	// ---- IModule -------------------------------------------------------------------------------
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ---- IPCGTex2DService ----------------------------------------------------------------------
	FPCGImage2D GenerateGroundMask(const FPCGGroundMaskDesc& Desc) const override;
	FPCGGroundDetailPair GenerateGroundDetailPair(std::uint32_t Resolution,
		std::uint32_t Seed) const override;
	FPCGImage2D GenerateGroundMarks(const FPCGGroundMarksDesc& Desc) const override;
	FPCGImage2D GenerateSmokeFireFlipbook(std::uint32_t CellSize, std::uint32_t Seed) const override;
	FPCGImage2D GenerateAdditiveFxAtlas(std::uint32_t CellSize, std::uint32_t Seed) const override;
	FPCGDecalAtlas GenerateDecalAtlas(std::uint32_t CellSize, std::uint32_t Seed) const override;
	FPCGImage2D GenerateSignTexture(const FPCGSignDesc& Desc) const override;
	FPCGImage2D GenerateWhiteNoise256(std::uint32_t Seed) const override;
	float SampleGroundPuddleDepth(const FPCGImage2D& Mask, const FPCGGroundMaskDesc& Desc, float WorldX,
		float WorldZ) const noexcept override;
};

} // namespace Maho::PCGTex2D