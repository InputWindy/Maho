/// @file
/// @brief `PCGTex2D.dll` core: the module lifecycle plus the GROUND half of `IPCGTex2DService` -- the
///        four-channel ground mask, the seamless detail/normal pair, the anti-aliased road markings, the
///        white-noise tile and the CPU puddle-depth query the footstep audio asks.
///
/// Everything is a pure function of the descriptor and its seed: there is no cache, no lock, no device
/// and no allocation that outlives the returned value, so two threads may bake at the same time and the
/// DLL unloads with nothing to tear down.
#include "PCGTex2DInternal.h"

#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::PCGTex2D
{

using namespace Maho::PCGTex2D::Detail;

namespace
{

/// @brief The largest bake this service accepts.
///
/// 4096^2 RGBA8 is already a 64 MiB result, and the float working image behind it is four times that;
/// a larger request is far more likely to be a bug than an art asset, so it is refused as invalid.
constexpr std::uint32_t KMaxResolution = 4096u;

/// @brief A descriptor extent that is safe to divide by (0 / negative / NaN answers `false`).
[[nodiscard]] bool IsUsableResolution(std::uint32_t Resolution) noexcept
{
	return Resolution > 0u && Resolution <= KMaxResolution;
}

} // namespace

// ---- IModule ---------------------------------------------------------------------------------------

bool FPCGTex2DService::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetPCGTex2DService() != nullptr)
	{
		MAHO_LOG_ERROR("PCGTex2D", "an IPCGTex2DService is already registered; refusing a second one");
		return false;
	}
	if (!Context.Services.Register<Maho::IPCGTex2DService>(this))
	{
		MAHO_LOG_ERROR("PCGTex2D", "the IPCGTex2DService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("PCGTex2D", "CPU procedural 2D-texture service installed (masks + atlases + signs)");
	return true;
}

void FPCGTex2DService::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IPCGTex2DService>(this);
	MAHO_LOG_INFO("PCGTex2D", "procedural 2D-texture service shut down (it owns no state to release)");
}

// ---- 1) the four-channel ground mask ----------------------------------------------------------------

FPCGImage2D FPCGTex2DService::GenerateGroundMask(const FPCGGroundMaskDesc& Desc) const
{
	if (!IsUsableResolution(Desc.Resolution) || !IsPositiveExtent(Desc.WorldSize))
	{
		return FPCGImage2D{};
	}

	const std::uint32_t Resolution = Desc.Resolution;
	FImage4f Image;
	Image.Resize(Resolution, Resolution);

	const float InvResolution = 1.0f / static_cast<float>(Resolution);
	const float WorldSize = Desc.WorldSize;
	const float WaterLevel = std::isfinite(Desc.WaterLevel) ? Desc.WaterLevel : 0.385f;
	const std::uint32_t Seed = Desc.Seed;

	// The puddle set is copied into a bounded local list so a hostile descriptor (a million entries)
	// costs a predictable amount of time; the reference scene never has more than a few dozen puddles.
	const std::size_t PuddleCount = std::min<std::size_t>(Desc.Puddles.size(), 4096u);

	for (std::uint32_t Y = 0; Y < Resolution; ++Y)
	{
		const float V = (static_cast<float>(Y) + 0.5f) * InvResolution;
		const float WorldZ = Desc.OriginZ + V * WorldSize;
		for (std::uint32_t X = 0; X < Resolution; ++X)
		{
			const float U = (static_cast<float>(X) + 0.5f) * InvResolution;
			const float WorldX = Desc.OriginX + U * WorldSize;

			// --- terrain: a low, broken concrete slab that always sits BELOW the water plane ---------
			const float Broad = Fbm2D(WorldX * 0.22f, WorldZ * 0.22f, Seed, 3);
			const float Fine = Fbm2D(WorldX * 1.6f, WorldZ * 1.6f, Seed + 31u, 2);
			float Height = 0.175f + 0.090f * Broad + 0.018f * Fine;

			// --- wetness: a broad damp halo plus a light drizzly film ---------------------------------
			float Wetness = 0.10f + 0.16f * (0.5f + 0.5f * Fbm2D(WorldX * 0.30f, WorldZ * 0.30f,
				Seed + 5u, 2));

			for (std::size_t Puddle = 0; Puddle < PuddleCount; ++Puddle)
			{
				const FPCGPuddleDesc& Pool = Desc.Puddles[Puddle];
				if (!(Pool.RadiusX > 1.0e-3f) || !(Pool.RadiusZ > 1.0e-3f))
				{
					continue; // a zero-radius puddle has no footprint and must never divide by zero
				}
				const float LocalX = (WorldX - Pool.CenterX) / Pool.RadiusX;
				const float LocalZ = (WorldZ - Pool.CenterZ) / Pool.RadiusZ;
				// A low-frequency radial warp keeps the shoreline organic instead of elliptical.
				const float Warp = 1.0f + 0.22f * Fbm2D(WorldX * 1.1f + static_cast<float>(Puddle) * 7.0f,
					WorldZ * 1.1f, Seed + 101u + static_cast<std::uint32_t>(Puddle), 2);
				const float Distance = std::sqrt(LocalX * LocalX + LocalZ * LocalZ) * Warp;

				// The pool body: full depth inside 55 % of the radius, feathered out to the rim.
				const float Body = 1.0f - SmoothStepRange(0.55f, 1.0f, Distance);
				// The damp shore reaches further than the water itself.
				const float Shore = 1.0f - SmoothStepRange(0.70f, 1.55f, Distance);
				if (Body > 0.0f)
				{
					const float PoolDepth = std::max(Pool.Depth, 0.0f)
						* Body * (0.88f + 0.12f * Fbm2D(WorldX * 2.4f, WorldZ * 2.4f,
							Seed + 211u + static_cast<std::uint32_t>(Puddle), 2));
					// Standing water: the surface is a plane at `WaterLevel + depth`, so the channel is
					// never BELOW the water level inside a pool (a caller can trust a positive depth).
					Height = std::max(Height, WaterLevel + PoolDepth);
				}
				if (Shore > 0.0f)
				{
					Wetness = std::max(Wetness, 0.30f + 0.70f * Shore);
				}
			}

			// --- oil / fuel staining: sparse low-frequency blotches with a harder core ---------------
			const float OilField = 0.5f + 0.5f * Fbm2D(WorldX * 0.13f, WorldZ * 0.13f, Seed + 17u, 3);
			const float OilCore = SmoothStepRange(0.62f, 0.84f, OilField);
			const float Oil = OilCore * (0.45f + 0.35f * (0.5f + 0.5f * Fbm2D(WorldX * 2.7f,
				WorldZ * 2.7f, Seed + 23u, 2)));

			// --- traffic wear: two polished wheel lanes plus a scuffed pedestrian flow ---------------
			const auto Lane = [&](float CenterZ, float HalfWidth) -> float
			{
				const float Offset = (WorldZ - CenterZ) / HalfWidth;
				return 1.0f - SmoothStepRange(0.35f, 1.0f, std::fabs(Offset));
			};
			const float Lanes = std::max(Lane(-3.1f, 0.90f), Lane(-0.5f, 0.90f));
			const float LaneNoise = 0.55f + 0.45f * (0.5f + 0.5f * Fbm2D(WorldX * 0.9f,
				WorldZ * 2.2f, Seed + 41u, 2));
			const float Pedestrian = (1.0f - SmoothStepRange(0.0f, 1.0f,
				std::fabs(WorldZ - 6.4f) / 1.7f))
				* (0.5f + 0.5f * (0.5f + 0.5f * Fbm2D(WorldX * 3.1f, WorldZ * 0.8f, Seed + 43u, 2)));
			const float Wear = Saturate(std::max(Lanes * LaneNoise, Pedestrian * 0.7f));

			Image.Set(X, Y, Saturate(Height), Saturate(Wetness), Saturate(Oil), Wear);
		}
	}

	return Image.ToRgba8();
}

// ---- 2) the seamless detail + slope-normal pair ------------------------------------------------------

FPCGGroundDetailPair FPCGTex2DService::GenerateGroundDetailPair(std::uint32_t Resolution,
	std::uint32_t Seed) const
{
	FPCGGroundDetailPair Pair;
	if (!IsUsableResolution(Resolution))
	{
		return Pair;
	}

	FImage4f Detail;
	Detail.Resize(Resolution, Resolution);
	const float InvResolution = 1.0f / static_cast<float>(Resolution);

	for (std::uint32_t Y = 0; Y < Resolution; ++Y)
	{
		const float V = (static_cast<float>(Y) + 0.5f) * InvResolution;
		for (std::uint32_t X = 0; X < Resolution; ++X)
		{
			const float U = (static_cast<float>(X) + 0.5f) * InvResolution;

			// Every octave tiles over the SAME [0..1) window, so the whole image is seamless.
			const float Grain  = 0.5f + 0.5f * PeriodicFbm2D(U, V, 24, Seed, 4);
			const float Mottle = 0.5f + 0.5f * PeriodicFbm2D(U, V, 4, Seed + 71u, 3);
			// A CRACK is the zero-crossing of a low-frequency field, thresholded so only the thin
			// crest survives: an unthresholded `1 - |noise|` would paint a dense net over everything.
			const float CrackField = 1.0f - std::fabs(PeriodicFbm2D(U, V, 6, Seed + 131u, 2));
			const float Ridge = SmoothStepRange(0.90f, 1.0f, CrackField);
			const float Mid    = 0.5f + 0.5f * PeriodicFbm2D(U, V, 12, Seed + 197u, 2);

			Detail.Set(X, Y, Grain, Mottle, Ridge, Mid);
		}
	}

	// The normal pair is derived from the SAME fields, with a wrapped central difference so the
	// derivative is seamless too (a one-sided difference would leave a visible seam on the border).
	FImage4f Normal;
	Normal.Resize(Resolution, Resolution);
	const float StepU = 1.0f / static_cast<float>(Resolution);
	const float SlopeScale = 0.55f;
	for (std::uint32_t Y = 0; Y < Resolution; ++Y)
	{
		const float V = (static_cast<float>(Y) + 0.5f) * InvResolution;
		for (std::uint32_t X = 0; X < Resolution; ++X)
		{
			const float U = (static_cast<float>(X) + 0.5f) * InvResolution;

			const float FineDx = (Detail.SampleWrapped(Detail.R, U + StepU, V)
				- Detail.SampleWrapped(Detail.R, U - StepU, V)) * 0.5f;
			const float FineDy = (Detail.SampleWrapped(Detail.R, U, V + StepU)
				- Detail.SampleWrapped(Detail.R, U, V - StepU)) * 0.5f;
			const float BroadDx = (Detail.SampleWrapped(Detail.G, U + StepU, V)
				- Detail.SampleWrapped(Detail.G, U - StepU, V)) * 0.5f;
			const float BroadDy = (Detail.SampleWrapped(Detail.G, U, V + StepU)
				- Detail.SampleWrapped(Detail.G, U, V - StepU)) * 0.5f;

			// `dh/du` is a per-UV-unit slope; the scale keeps the tilt inside the visible band while
			// leaving `z` strongly positive (a caller re-normalizes the two channels it reads).
			const float FineX = -FineDx * SlopeScale * 32.0f;
			const float FineY = -FineDy * SlopeScale * 32.0f;
			const float BroadX = -BroadDx * SlopeScale * 12.0f;
			const float BroadY = -BroadDy * SlopeScale * 12.0f;

			Normal.Set(X, Y, EncodeSigned(FineX), EncodeSigned(FineY), EncodeSigned(BroadX),
				EncodeSigned(BroadY));
		}
	}

	Pair.Detail = Detail.ToRgba8();
	Pair.Normal = Normal.ToRgba8();
	return Pair;
}

// ---- 3) the anti-aliased road markings ---------------------------------------------------------------

FPCGImage2D FPCGTex2DService::GenerateGroundMarks(const FPCGGroundMarksDesc& Desc) const
{
	if (!IsUsableResolution(Desc.Resolution) || !IsPositiveExtent(Desc.WorldW)
		|| !IsPositiveExtent(Desc.WorldH))
	{
		return FPCGImage2D{};
	}

	const std::uint32_t Resolution = Desc.Resolution;
	FImage4f Image;
	Image.Resize(Resolution, Resolution);

	const float InvW = static_cast<float>(Resolution) / Desc.WorldW;
	const float InvH = static_cast<float>(Resolution) / Desc.WorldH;
	// One metre expressed in pixels, averaged over both axes: line widths are authored in metres.
	const float MetresToPixels = 0.5f * (InvW + InvH);

	const auto PX = [&](float WorldX) -> float { return (WorldX - Desc.OriginX) * InvW; };
	const auto PY = [&](float WorldZ) -> float { return (WorldZ - Desc.OriginZ) * InvH; };
	const auto HalfWidth = [&](float Metres) -> float
	{ return std::max(Metres * MetresToPixels * 0.5f, 0.5f); };

	// (a) YELLOW: the berth edge, its tick marks and the hatched hazard frame.
	RasterDashedSegment(Image, Image.R, PX(-34.0f), PY(6.0f), PX(14.0f), PY(6.0f), HalfWidth(0.34f),
		1.0f, 3.4f * MetresToPixels, 1.6f * MetresToPixels);
	for (int Tick = 0; Tick < 9; ++Tick)
	{
		const float TickX = -33.0f + static_cast<float>(Tick) * 5.5f;
		RasterSegment(Image, Image.R, PX(TickX), PY(5.4f), PX(TickX), PY(6.6f), HalfWidth(0.22f), 0.85f);
	}
	{
		// The hazard frame around the crane lay-down area: four border lines + 45-degree hatching.
		// It is authored INSIDE the world rectangle on purpose (a frame that runs off the mask edge
		// would be clipped by the rasterizer and read as a painting bug).
		const float Left = 14.0f;
		const float Right = 26.0f;
		const float Top = 14.0f;
		const float Bottom = 26.0f;
		RasterSegment(Image, Image.R, PX(Left), PY(Top), PX(Right), PY(Top), HalfWidth(0.28f), 0.95f);
		RasterSegment(Image, Image.R, PX(Left), PY(Bottom), PX(Right), PY(Bottom), HalfWidth(0.28f), 0.95f);
		RasterSegment(Image, Image.R, PX(Left), PY(Top), PX(Left), PY(Bottom), HalfWidth(0.28f), 0.95f);
		RasterSegment(Image, Image.R, PX(Right), PY(Top), PX(Right), PY(Bottom), HalfWidth(0.28f), 0.95f);
		for (int Hatch = 0; Hatch < 14; ++Hatch)
		{
			// A 45-degree hatch stroke that starts on the bottom border and stops at the first border
			// it reaches (top or right), so every stroke stays inside the frame.
			const float StrokeX = Left + static_cast<float>(Hatch) * 1.15f;
			const float StrokeLength = std::min(Right - StrokeX, Bottom - Top);
			if (StrokeLength > 0.0f)
			{
				RasterSegment(Image, Image.R, PX(StrokeX), PY(Bottom), PX(StrokeX + StrokeLength),
					PY(Bottom - StrokeLength), HalfWidth(0.16f), 0.9f);
			}
		}
	}

	// (b) WHITE: the parking grid, the safety aisle, the crosswalk and the direction arrows.
	for (int Bay = 0; Bay <= 8; ++Bay)
	{
		const float BayX = -32.0f + static_cast<float>(Bay) * 4.0f;
		RasterDashedSegment(Image, Image.G, PX(BayX), PY(-24.0f), PX(BayX), PY(-12.0f),
			HalfWidth(0.26f), 0.95f, 2.6f * MetresToPixels, 0.7f * MetresToPixels);
	}
	RasterSegment(Image, Image.G, PX(-32.0f), PY(-24.0f), PX(0.0f), PY(-24.0f), HalfWidth(0.26f), 0.95f);
	RasterSegment(Image, Image.G, PX(-32.0f), PY(-12.0f), PX(0.0f), PY(-12.0f), HalfWidth(0.26f), 0.95f);

	RasterDashedSegment(Image, Image.G, PX(-34.0f), PY(-4.0f), PX(30.0f), PY(-4.0f),
		HalfWidth(0.30f), 1.0f, 4.0f * MetresToPixels, 1.2f * MetresToPixels);
	RasterDashedSegment(Image, Image.G, PX(-34.0f), PY(0.0f), PX(30.0f), PY(0.0f),
		HalfWidth(0.30f), 1.0f, 4.0f * MetresToPixels, 1.2f * MetresToPixels);
	for (int Stripe = 0; Stripe < 9; ++Stripe)
	{
		const float StripeX = -20.0f + static_cast<float>(Stripe) * 1.6f;
		RasterSegment(Image, Image.G, PX(StripeX), PY(-3.5f), PX(StripeX), PY(-0.5f),
			HalfWidth(0.36f), 0.98f);
	}

	const auto DrawArrow = [&](float BaseX, float BaseZ, float Length)
	{
		const float TipX = BaseX + Length;
		RasterSegment(Image, Image.G, PX(BaseX), PY(BaseZ), PX(TipX - 1.1f), PY(BaseZ),
			HalfWidth(0.42f), 1.0f);
		RasterSegment(Image, Image.G, PX(TipX), PY(BaseZ), PX(TipX - 1.1f), PY(BaseZ - 0.75f),
			HalfWidth(0.36f), 1.0f);
		RasterSegment(Image, Image.G, PX(TipX), PY(BaseZ), PX(TipX - 1.1f), PY(BaseZ + 0.75f),
			HalfWidth(0.36f), 1.0f);
	};
	DrawArrow(2.0f, -2.0f, 3.2f);
	DrawArrow(10.0f, -2.0f, 3.2f);
	DrawArrow(18.0f, -2.0f, 3.2f);

	// (c) BLUE (rubber): two tyre tracks and one skid arc, all welded to the same lane as the arrows.
	for (int Track = 0; Track < 2; ++Track)
	{
		const float TrackZ = -2.0f + ((Track == 0) ? 0.85f : -0.85f);
		RasterDashedSegment(Image, Image.B, PX(-30.0f), PY(TrackZ), PX(28.0f), PY(TrackZ),
			HalfWidth(0.42f), 0.80f, 5.5f * MetresToPixels, 1.4f * MetresToPixels);
	}
	{
		// A curved hand-brake arc: a polyline of short segments from the lane into the aisle.
		float PreviousX = 4.0f;
		float PreviousZ = -2.0f;
		for (int Piece = 1; Piece <= 18; ++Piece)
		{
			const float T = static_cast<float>(Piece) / 18.0f;
			const float CurveX = 4.0f + T * 13.0f;
			const float CurveZ = -2.0f + std::sin(T * 2.3f) * 4.6f;
			RasterSegment(Image, Image.B, PX(PreviousX), PY(PreviousZ), PX(CurveX), PY(CurveZ),
				HalfWidth(0.26f), 0.55f + 0.35f * (1.0f - T));
			PreviousX = CurveX;
			PreviousZ = CurveZ;
		}
	}

	// (d) A per-pixel paint age: the marking is worn, never a flat 1.0 slab, and the coverage channel
	//     is the maximum of the three paint layers so one overlay pass can sample this image alone.
	for (std::uint32_t Y = 0; Y < Resolution; ++Y)
	{
		const float WorldZ = Desc.OriginZ + (static_cast<float>(Y) + 0.5f) / InvH;
		for (std::uint32_t X = 0; X < Resolution; ++X)
		{
			const float WorldX = Desc.OriginX + (static_cast<float>(X) + 0.5f) / InvW;
			const std::size_t Slot = Image.Index(X, Y);
			const float Age = 0.72f + 0.28f * (0.5f + 0.5f * Fbm2D(WorldX * 1.7f, WorldZ * 1.7f,
				Desc.Seed, 3));
			// A rare chip: a speckle of missing paint where the surface has failed. The threshold sits in
			// the HIGH tail of the noise field on purpose -- paint wears at its edges, it does not
			// dissolve into confetti across the whole marking.
			const float ChipNoise = 0.5f + 0.5f * Fbm2D(WorldX * 3.1f, WorldZ * 3.1f,
				Desc.Seed + 61u, 3);
			const float Keep = (ChipNoise > 0.72f) ? 0.0f : 1.0f;
			const float R = Saturate(Image.R[Slot] * Age * Keep);
			const float G = Saturate(Image.G[Slot] * Age * Keep);
			const float B = Saturate(Image.B[Slot] * (0.85f + 0.15f * Age) * Keep);
			Image.R[Slot] = R;
			Image.G[Slot] = G;
			Image.B[Slot] = B;
			Image.A[Slot] = std::max(std::max(R, G), B);
		}
	}

	return Image.ToRgba8();
}

// ---- 8) the white-noise tile -------------------------------------------------------------------------

FPCGImage2D FPCGTex2DService::GenerateWhiteNoise256(std::uint32_t Seed) const
{
	constexpr std::uint32_t KSize = 256u;
	FImage4f Image;
	Image.Resize(KSize, KSize);
	for (std::uint32_t Y = 0; Y < KSize; ++Y)
	{
		for (std::uint32_t X = 0; X < KSize; ++X)
		{
			// Three independent hashes per texel: an un-correlated RGB white field with a full alpha.
			const std::uint32_t Base = HashLattice2D(static_cast<std::int32_t>(X),
				static_cast<std::int32_t>(Y), Seed);
			const auto Channel = [](std::uint32_t Bits) -> float
			{ return static_cast<float>(Bits & 0x00FFFFFFu) / 16777215.0f; };
			Image.Set(X, Y, Channel(Base), Channel(HashMix(Base ^ 0x68E31DA4u)),
				Channel(HashMix(Base ^ 0xB5297A4Du)), 1.0f);
		}
	}
	return Image.ToRgba8();
}

// ---- 9) the CPU puddle probe -------------------------------------------------------------------------

float FPCGTex2DService::SampleGroundPuddleDepth(const FPCGImage2D& Mask, const FPCGGroundMaskDesc& Desc,
	float WorldX, float WorldZ) const noexcept
{
	const float WaterLevel = std::isfinite(Desc.WaterLevel) ? Desc.WaterLevel : 0.385f;
	if (!Mask.IsValid() || !IsPositiveExtent(Desc.WorldSize) || !std::isfinite(WorldX)
		|| !std::isfinite(WorldZ))
	{
		return -WaterLevel; // dry by definition: an unusable mask can never report standing water
	}

	// Normalized mask coordinates, clamped to the border so a probe outside the mask reads its edge.
	const float U = Clamp((WorldX - Desc.OriginX) / Desc.WorldSize, 0.0f, 1.0f);
	const float V = Clamp((WorldZ - Desc.OriginZ) / Desc.WorldSize, 0.0f, 1.0f);

	const float PixelX = U * static_cast<float>(Mask.Width) - 0.5f;
	const float PixelY = V * static_cast<float>(Mask.Height) - 0.5f;
	const float FloorX = std::floor(PixelX);
	const float FloorY = std::floor(PixelY);
	const float FracX = PixelX - FloorX;
	const float FracY = PixelY - FloorY;

	const auto ClampedX = [&](float X) -> std::uint32_t
	{
		const auto Rounded = static_cast<std::int32_t>(X);
		if (Rounded < 0)
		{
			return 0u;
		}
		const auto Limit = static_cast<std::int32_t>(Mask.Width) - 1;
		return static_cast<std::uint32_t>(std::min(Rounded, Limit));
	};
	const auto ClampedY = [&](float Y) -> std::uint32_t
	{
		const auto Rounded = static_cast<std::int32_t>(Y);
		if (Rounded < 0)
		{
			return 0u;
		}
		const auto Limit = static_cast<std::int32_t>(Mask.Height) - 1;
		return static_cast<std::uint32_t>(std::min(Rounded, Limit));
	};

	const std::uint32_t X0 = ClampedX(FloorX);
	const std::uint32_t X1 = ClampedX(FloorX + 1.0f);
	const std::uint32_t Y0 = ClampedY(FloorY);
	const std::uint32_t Y1 = ClampedY(FloorY + 1.0f);

	const auto Red = [&](std::uint32_t X, std::uint32_t Y) -> float
	{
		const std::size_t Slot = (static_cast<std::size_t>(Y) * Mask.Width + X) * 4u;
		return static_cast<float>(std::to_integer<unsigned int>(Mask.Rgba8[Slot])) / 255.0f;
	};

	const float Bottom = Lerp(Red(X0, Y0), Red(X1, Y0), FracX);
	const float Top    = Lerp(Red(X0, Y1), Red(X1, Y1), FracX);
	const float Height = Lerp(Bottom, Top, FracY);
	return Height - WaterLevel;
}

} // namespace Maho::PCGTex2D

// No runtime dependency: the service is pure value plumbing, so it installs FIRST in any batch and works
// in a process that never installed Log (the log macros are null-service safe).
static constexpr const char* KPCGTex2DDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(Maho::PCGTex2D::FPCGTex2DService, "PCGTex2D", KPCGTex2DDependencies)