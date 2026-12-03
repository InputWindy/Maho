/// @file
/// @brief `PCGTex2D.dll` sign half: the weathered industrial sign / stencil generator (`GenerateSignTexture`)
///        -- a built-in 5x7 stencil font, five vector layouts (hazard triangle, prohibition ring, framed
///        berth plate, bare stencil) and a deterministic chipping / scratching pass.
///
/// Zero font file, zero FreeType, zero texture atlas: the font is 42 glyphs of seven 5-bit rows, and the
/// layout is a handful of anti-aliased capsules, discs and rings painted into ONE coverage plane. That
/// keeps the whole generator deterministic (the same descriptor and seed produce the same bytes) and
/// makes the sign readable at 64 pixels as well as at 1024.
#include "PCGTex2DInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Maho::PCGTex2D
{

using namespace Maho::PCGTex2D::Detail;

namespace
{

/// @brief The largest sign this generator accepts (4096 x 4096 RGBA8 is already 64 MiB).
constexpr std::uint32_t KMaxSignExtent = 4096u;

// ---- the built-in 5x7 stencil font ---------------------------------------------------------------
//
// One glyph is seven rows; each row is a 5-bit mask whose bit 4 is the LEFTMOST column. The order is
// `0-9`, then `A-Z`, then `- . / :` and finally the blank and the fallback `?`.
constexpr std::uint8_t KGlyphRows[42][7] = {
	{ 0b01110, 0b10001, 0b10011, 0b10101, 0b11001, 0b10001, 0b01110 }, // 0
	{ 0b00100, 0b01100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110 }, // 1
	{ 0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b01000, 0b11111 }, // 2
	{ 0b11111, 0b00010, 0b00100, 0b00010, 0b00001, 0b10001, 0b01110 }, // 3
	{ 0b00010, 0b00110, 0b01010, 0b10010, 0b11111, 0b00010, 0b00010 }, // 4
	{ 0b11111, 0b10000, 0b11110, 0b00001, 0b00001, 0b10001, 0b01110 }, // 5
	{ 0b00110, 0b01000, 0b10000, 0b11110, 0b10001, 0b10001, 0b01110 }, // 6
	{ 0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b01000, 0b01000 }, // 7
	{ 0b01110, 0b10001, 0b10001, 0b01110, 0b10001, 0b10001, 0b01110 }, // 8
	{ 0b01110, 0b10001, 0b10001, 0b01111, 0b00001, 0b00010, 0b01100 }, // 9
	{ 0b01110, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001 }, // A
	{ 0b11110, 0b10001, 0b10001, 0b11110, 0b10001, 0b10001, 0b11110 }, // B
	{ 0b01110, 0b10001, 0b10000, 0b10000, 0b10000, 0b10001, 0b01110 }, // C
	{ 0b11110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b11110 }, // D
	{ 0b11111, 0b10000, 0b10000, 0b11110, 0b10000, 0b10000, 0b11111 }, // E
	{ 0b11111, 0b10000, 0b10000, 0b11110, 0b10000, 0b10000, 0b10000 }, // F
	{ 0b01110, 0b10001, 0b10000, 0b10111, 0b10001, 0b10001, 0b01111 }, // G
	{ 0b10001, 0b10001, 0b10001, 0b11111, 0b10001, 0b10001, 0b10001 }, // H
	{ 0b01110, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110 }, // I
	{ 0b00111, 0b00010, 0b00010, 0b00010, 0b00010, 0b10010, 0b01100 }, // J
	{ 0b10001, 0b10010, 0b10100, 0b11000, 0b10100, 0b10010, 0b10001 }, // K
	{ 0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b10000, 0b11111 }, // L
	{ 0b10001, 0b11011, 0b10101, 0b10101, 0b10001, 0b10001, 0b10001 }, // M
	{ 0b10001, 0b11001, 0b10101, 0b10011, 0b10001, 0b10001, 0b10001 }, // N
	{ 0b01110, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110 }, // O
	{ 0b11110, 0b10001, 0b10001, 0b11110, 0b10000, 0b10000, 0b10000 }, // P
	{ 0b01110, 0b10001, 0b10001, 0b10001, 0b10101, 0b10010, 0b01101 }, // Q
	{ 0b11110, 0b10001, 0b10001, 0b11110, 0b10100, 0b10010, 0b10001 }, // R
	{ 0b01111, 0b10000, 0b10000, 0b01110, 0b00001, 0b00001, 0b11110 }, // S
	{ 0b11111, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100 }, // T
	{ 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01110 }, // U
	{ 0b10001, 0b10001, 0b10001, 0b10001, 0b10001, 0b01010, 0b00100 }, // V
	{ 0b10001, 0b10001, 0b10001, 0b10101, 0b10101, 0b11011, 0b10001 }, // W
	{ 0b10001, 0b10001, 0b01010, 0b00100, 0b01010, 0b10001, 0b10001 }, // X
	{ 0b10001, 0b10001, 0b01010, 0b00100, 0b00100, 0b00100, 0b00100 }, // Y
	{ 0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b10000, 0b11111 }, // Z
	{ 0b00000, 0b00000, 0b00000, 0b11111, 0b00000, 0b00000, 0b00000 }, // -
	{ 0b00000, 0b00000, 0b00000, 0b00000, 0b00000, 0b00110, 0b00110 }, // .
	{ 0b00001, 0b00010, 0b00010, 0b00100, 0b01000, 0b01000, 0b10000 }, // /
	{ 0b00000, 0b00110, 0b00110, 0b00000, 0b00110, 0b00110, 0b00000 }, // :
	{ 0b00000, 0b00000, 0b00000, 0b00000, 0b00000, 0b00000, 0b00000 }, // space
	{ 0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b00000, 0b00100 }, // ?
};

/// @brief Maps an ASCII character onto the glyph table (unknown characters become the fallback glyph).
[[nodiscard]] std::size_t GlyphIndex(char Character) noexcept
{
	if (Character >= '0' && Character <= '9')
	{
		return static_cast<std::size_t>(Character - '0');
	}
	if (Character >= 'A' && Character <= 'Z')
	{
		return static_cast<std::size_t>(10 + (Character - 'A'));
	}
	switch (Character)
	{
	case '-':
		return 36u;
	case '.':
		return 37u;
	case '/':
		return 38u;
	case ':':
		return 39u;
	case ' ':
		return 40u;
	default:
		return 41u;
	}
}

/// @brief The width of `Text` in font cells (each glyph is 5 cells plus a 1 cell gap).
[[nodiscard]] float MeasureTextCells(const std::string& Text) noexcept
{
	if (Text.empty())
	{
		return 0.0f;
	}
	return static_cast<float>(Text.size()) * 6.0f - 1.0f;
}

/// @brief Upper-cases an ASCII label and drops anything outside the supported set (kept as the fallback).
[[nodiscard]] std::string NormalizeLabel(const std::string& Text)
{
	std::string Result;
	Result.reserve(Text.size());
	for (const char Character : Text)
	{
		if (Character >= 'a' && Character <= 'z')
		{
			Result.push_back(static_cast<char>(Character - 'a' + 'A'));
		}
		else
		{
			Result.push_back(Character);
		}
	}
	return Result;
}

/// @brief Anti-aliased filled axis-aligned rectangle (used by the font cells and the plate frame).
void RasterBox(FImage4f& Image, std::vector<float>& Plane, float MinX, float MinY, float MaxX,
	float MaxY, float Intensity) noexcept
{
	if (!Image.IsAllocated() || Plane.size() != Image.R.size() || !(Intensity > 0.0f))
	{
		return;
	}
	const auto LowX = std::max<std::int32_t>(static_cast<std::int32_t>(std::floor(MinX - 1.0f)), 0);
	const auto HighX = std::min<std::int32_t>(static_cast<std::int32_t>(std::ceil(MaxX + 1.0f)),
		static_cast<std::int32_t>(Image.Width) - 1);
	const auto LowY = std::max<std::int32_t>(static_cast<std::int32_t>(std::floor(MinY - 1.0f)), 0);
	const auto HighY = std::min<std::int32_t>(static_cast<std::int32_t>(std::ceil(MaxY + 1.0f)),
		static_cast<std::int32_t>(Image.Height) - 1);
	for (std::int32_t Y = LowY; Y <= HighY; ++Y)
	{
		for (std::int32_t X = LowX; X <= HighX; ++X)
		{
			const float PixelX = static_cast<float>(X) + 0.5f;
			const float PixelY = static_cast<float>(Y) + 0.5f;
			// The signed distance to the box: negative INSIDE, positive outside. A naive clamped
			// distance would report 0 in the interior and feather a filled box to 50 % coverage.
			const float DeltaX = std::max(MinX - PixelX, PixelX - MaxX);
			const float DeltaY = std::max(MinY - PixelY, PixelY - MaxY);
			const float OutsideX = std::max(DeltaX, 0.0f);
			const float OutsideY = std::max(DeltaY, 0.0f);
			const float OutsideDistance = std::sqrt(OutsideX * OutsideX + OutsideY * OutsideY);
			const float InsideDistance = std::min(std::max(DeltaX, DeltaY), 0.0f);
			const float SignedDistance = OutsideDistance + InsideDistance;
			const float Coverage = Clamp(0.5f - SignedDistance, 0.0f, 1.0f);
			if (Coverage > 0.0f)
			{
				BlendMax(Plane, Image.Index(static_cast<std::uint32_t>(X),
							 static_cast<std::uint32_t>(Y)), Coverage * Intensity);
			}
		}
	}
}

/// @brief Paints `Text` into the coverage plane, centred horizontally on `CenterX`, with its cap line at
///        `TopY` and one font cell being `CellPixels` pixels.
void DrawText(FImage4f& Image, std::vector<float>& Plane, const std::string& Text, float CenterX,
	float TopY, float CellPixels, float Intensity) noexcept
{
	if (Text.empty() || !(CellPixels > 0.0f))
	{
		return;
	}
	const float WidthPixels = MeasureTextCells(Text) * CellPixels;
	// Adjacent font cells would each lose half a pixel to the anti-aliasing feather and leave a grid of
	// seams inside a glyph, so a RUN of lit columns is rasterized as ONE box, grown by half a pixel.
	const float Grow = std::min(0.5f, CellPixels * 0.25f);
	float CursorX = CenterX - WidthPixels * 0.5f;
	for (const char Character : Text)
	{
		const std::size_t Glyph = GlyphIndex(Character);
		for (int Row = 0; Row < 7; ++Row)
		{
			const std::uint8_t Bits = KGlyphRows[Glyph][Row];
			int Column = 0;
			while (Column < 5)
			{
				if ((Bits & (0b10000u >> Column)) == 0u)
				{
					++Column;
					continue;
				}
				const int RunStart = Column;
				while (Column < 5 && (Bits & (0b10000u >> Column)) != 0u)
				{
					++Column;
				}
				const float MinX = CursorX + static_cast<float>(RunStart) * CellPixels - Grow;
				const float MaxX = CursorX + static_cast<float>(Column) * CellPixels + Grow;
				const float MinY = TopY + static_cast<float>(Row) * CellPixels - Grow;
				RasterBox(Image, Plane, MinX, MinY, MaxX, MinY + CellPixels + Grow * 2.0f, Intensity);
			}
		}
		CursorX += 6.0f * CellPixels;
	}
}

/// @brief A stroked equilateral-ish warning triangle centred on `(CenterX, CenterY)`.
void DrawWarningTriangle(FImage4f& Image, std::vector<float>& Plane, float CenterX, float CenterY,
	float HalfHeight, float StrokePixels) noexcept
{
	const float HalfBase = HalfHeight * 1.02f;
	const float ApexY = CenterY - HalfHeight;
	const float BaseY = CenterY + HalfHeight * 0.78f;
	RasterSegment(Image, Plane, CenterX, ApexY, CenterX + HalfBase, BaseY, StrokePixels, 1.0f);
	RasterSegment(Image, Plane, CenterX, ApexY, CenterX - HalfBase, BaseY, StrokePixels, 1.0f);
	RasterSegment(Image, Plane, CenterX - HalfBase, BaseY, CenterX + HalfBase, BaseY, StrokePixels,
		1.0f);
}

/// @brief A filled lightning bolt inside the warning triangle (four thick strokes).
void DrawLightningBolt(FImage4f& Image, std::vector<float>& Plane, float CenterX, float CenterY,
	float SizePixels) noexcept
{
	const float Stroke = std::max(SizePixels * 0.14f, 0.9f);
	const float X0 = CenterX + SizePixels * 0.16f;
	const float Y0 = CenterY - SizePixels * 0.58f;
	const float X1 = CenterX - SizePixels * 0.22f;
	const float Y1 = CenterY - SizePixels * 0.02f;
	const float X2 = CenterX + SizePixels * 0.10f;
	const float Y2 = CenterY - SizePixels * 0.02f;
	const float X3 = CenterX - SizePixels * 0.16f;
	const float Y3 = CenterY + SizePixels * 0.58f;
	RasterSegment(Image, Plane, X0, Y0, X1, Y1, Stroke, 1.0f);
	RasterSegment(Image, Plane, X1, Y1, X2, Y2, Stroke, 1.0f);
	RasterSegment(Image, Plane, X2, Y2, X3, Y3, Stroke, 1.0f);
	// The tail gives the bolt its crook instead of a plain zig-zag.
	RasterSegment(Image, Plane, X2, Y2, X2 - SizePixels * 0.16f, Y3 - SizePixels * 0.30f, Stroke,
		0.85f);
}

/// @brief A solid exclamation mark centred at `(CenterX, CenterY)`.
void DrawExclamation(FImage4f& Image, std::vector<float>& Plane, float CenterX, float CenterY,
	float SizePixels) noexcept
{
	const float Stroke = std::max(SizePixels * 0.12f, 0.9f);
	const float TopY = CenterY - SizePixels * 0.55f;
	const float BarBottomY = CenterY + SizePixels * 0.22f;
	RasterSegment(Image, Plane, CenterX, TopY, CenterX, BarBottomY, Stroke, 1.0f);
	const float DotRadius = std::max(SizePixels * 0.085f, 0.6f);
	RasterDisc(Image, Plane, CenterX, CenterY + SizePixels * 0.52f, DotRadius, 1.0f);
}

} // namespace

FPCGImage2D FPCGTex2DService::GenerateSignTexture(const FPCGSignDesc& Desc) const
{
	if (Desc.Width == 0u || Desc.Height == 0u || Desc.Width > KMaxSignExtent
		|| Desc.Height > KMaxSignExtent)
	{
		return FPCGImage2D{};
	}

	const std::uint32_t Width = Desc.Width;
	const std::uint32_t Height = Desc.Height;
	const float W = static_cast<float>(Width);
	const float H = static_cast<float>(Height);
	const float ShortEdge = std::min(W, H);
	const std::string Label = NormalizeLabel(Desc.Text);

	// ONE coverage plane is the whole drawing: every shape (frame, icon, text) is painted there, so the
	// composite step below is the only place foreground and background ever meet.
	FImage4f MaskImage;
	MaskImage.Resize(Width, Height);
	std::vector<float>& Mask = MaskImage.R;
	std::vector<float> ScratchPlane(static_cast<std::size_t>(Width) * Height, 0.0f);

	const float FrameStroke = std::max(ShortEdge * 0.018f, 0.8f);

	switch (Desc.SignType)
	{
	case EPCGSignType::HazardVoltage:
	case EPCGSignType::HazardWarning:
	{
		const float TriangleHalfHeight = H * 0.29f;
		const float CenterX = W * 0.5f;
		const float CenterY = H * 0.44f;
		DrawWarningTriangle(MaskImage, Mask, CenterX, CenterY, TriangleHalfHeight,
			std::max(FrameStroke * 1.35f, 1.0f));
		if (Desc.SignType == EPCGSignType::HazardVoltage)
		{
			DrawLightningBolt(MaskImage, Mask, CenterX, CenterY + TriangleHalfHeight * 0.10f,
				TriangleHalfHeight * 1.05f);
		}
		else
		{
			DrawExclamation(MaskImage, Mask, CenterX, CenterY + TriangleHalfHeight * 0.02f,
				TriangleHalfHeight * 1.05f);
		}
		if (!Label.empty())
		{
			// `CellPixels` is ONE font cell; a glyph is seven of them, so the desired glyph HEIGHT is
			// what has to be divided by seven here (a "cell size" of `H * 0.075` would be 7x too tall).
			const float TextCell = std::min(H * 0.14f / 7.0f,
				(W * 0.80f) / std::max(MeasureTextCells(Label), 1.0f));
			DrawText(MaskImage, Mask, Label, CenterX, H * 0.80f, std::max(TextCell, 0.9f), 1.0f);
		}
		break;
	}
	case EPCGSignType::BerthNumber:
	{
		// A framed plate: an outer box, four rivets, a small caption and a big number.
		const float Inset = ShortEdge * 0.045f;
		RasterBox(MaskImage, Mask, Inset, Inset, W - Inset, Inset + FrameStroke, 1.0f);
		RasterBox(MaskImage, Mask, Inset, H - Inset - FrameStroke, W - Inset, H - Inset, 1.0f);
		RasterBox(MaskImage, Mask, Inset, Inset, Inset + FrameStroke, H - Inset, 1.0f);
		RasterBox(MaskImage, Mask, W - Inset - FrameStroke, Inset, W - Inset, H - Inset, 1.0f);
		const float RivetRadius = std::max(ShortEdge * 0.016f, 0.6f);
		const float RivetInset = Inset + FrameStroke * 2.4f;
		RasterDisc(MaskImage, Mask, RivetInset, RivetInset, RivetRadius, 1.0f);
		RasterDisc(MaskImage, Mask, W - RivetInset, RivetInset, RivetRadius, 1.0f);
		RasterDisc(MaskImage, Mask, RivetInset, H - RivetInset, RivetRadius, 1.0f);
		RasterDisc(MaskImage, Mask, W - RivetInset, H - RivetInset, RivetRadius, 1.0f);
		// The caption (a 12 % cap height) sits above the big berth number (a 34 % cap height).
		const float CaptionCell = std::min(H * 0.12f / 7.0f,
			(W * 0.55f) / std::max(MeasureTextCells("BERTH"), 1.0f));
		DrawText(MaskImage, Mask, "BERTH", W * 0.5f, H * 0.15f, std::max(CaptionCell, 0.85f), 1.0f);
		if (!Label.empty())
		{
			const float BigCell = std::min(H * 0.34f / 7.0f,
				(W * 0.78f) / std::max(MeasureTextCells(Label), 1.0f));
			DrawText(MaskImage, Mask, Label, W * 0.5f, H * 0.42f, std::max(BigCell, 0.9f), 1.0f);
		}
		break;
	}
	case EPCGSignType::NoEntry:
	{
		const float RingRadius = ShortEdge * 0.28f;
		const float CenterX = W * 0.5f;
		const float CenterY = H * 0.47f;
		RasterRing(MaskImage, Mask, CenterX, CenterY, RingRadius, std::max(FrameStroke * 1.6f, 1.0f),
			1.0f);
		const float BarHalfHeight = std::max(RingRadius * 0.11f, FrameStroke * 0.6f);
		RasterBox(MaskImage, Mask, CenterX - RingRadius * 0.78f, CenterY - BarHalfHeight,
			CenterX + RingRadius * 0.78f, CenterY + BarHalfHeight, 1.0f);
		if (!Label.empty())
		{
			const float TextCell = std::min(H * 0.13f / 7.0f,
				(W * 0.82f) / std::max(MeasureTextCells(Label), 1.0f));
			DrawText(MaskImage, Mask, Label, CenterX, H * 0.83f, std::max(TextCell, 0.9f), 1.0f);
		}
		break;
	}
	default: // EPCGSignType::StencilLabel
	{
		const std::string Body = Label.empty() ? std::string("STENCIL") : Label;
		// A 40 % cap height, clamped so a long label still fits inside 88 % of the plate width.
		const float Cell = std::min(H * 0.40f / 7.0f,
			(W * 0.88f) / std::max(MeasureTextCells(Body), 1.0f));
		const float TopY = H * 0.5f - 3.5f * Cell;
		DrawText(MaskImage, Mask, Body, W * 0.5f, TopY, std::max(Cell, 1.0f), 1.0f);
		// A stencil is not painted to its border: a thin rule under the text sells the plate.
		RasterBox(MaskImage, Mask, W * 0.08f, H * 0.84f, W * 0.92f, H * 0.84f + FrameStroke * 0.8f,
			0.75f);
		break;
	}
	}

	// ---- the distress pass: chipped paint plus a few fine scratches --------------------------------
	const float Distress = Clamp(std::isfinite(Desc.Distress) ? Desc.Distress : 0.0f, 0.0f, 1.0f);
	if (Distress > 0.0f)
	{
		std::uint32_t ScratchRandom = HashMix(Desc.Seed ^ 0x5F356495u);
		const auto NextRandom = [&ScratchRandom]() -> float
		{
			ScratchRandom = HashMix(ScratchRandom + 0x9E3779B9u);
			return static_cast<float>(ScratchRandom & 0x00FFFFFFu) / 16777215.0f;
		};
		const int ScratchCount = static_cast<int>(std::lround(Distress * 9.0f));
		for (int Scratch = 0; Scratch < ScratchCount; ++Scratch)
		{
			const float StartX = NextRandom() * W;
			const float StartY = NextRandom() * H;
			const float Angle = NextRandom() * 0.9f - 0.45f;
			const float Length = (0.15f + 0.35f * NextRandom()) * ShortEdge;
			RasterSegment(MaskImage, ScratchPlane, StartX, StartY, StartX + Length * std::cos(Angle),
				StartY + Length * std::sin(Angle), std::max(0.55f, ShortEdge * 0.0022f), 1.0f);
		}
	}

	FImage4f Result;
	Result.Resize(Width, Height);
	const float InvW = 1.0f / W;
	const float InvH = 1.0f / H;
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		const float V = (static_cast<float>(Y) + 0.5f) * InvH;
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const float U = (static_cast<float>(X) + 0.5f) * InvW;
			const std::size_t Slot = Result.Index(X, Y);

			// Chipping: a sparse high-frequency field, thresholded by the requested distress amount.
			float Chip = 0.0f;
			if (Distress > 0.0f)
			{
				const float Chips = 0.5f + 0.5f * Fbm2D(U * 41.0f, V * 41.0f, Desc.Seed, 3);
				Chip = (Chips < (0.30f * Distress)) ? 1.0f : 0.0f;
			}
			const float Scratch = ScratchPlane[Slot];

			// Composite the ONE coverage plane over the background colour, then apply the weathering.
			const float Coverage = Saturate(Mask[Slot]);
			const float AlphaMask = Saturate(Coverage * (1.0f - 0.85f * Chip) * (1.0f - 0.55f * Scratch));
			const float Red = Lerp(Desc.BgColor.X, Desc.FgColor.X, Coverage) * (1.0f - 0.55f * Chip);
			const float Green = Lerp(Desc.BgColor.Y, Desc.FgColor.Y, Coverage) * (1.0f - 0.55f * Chip);
			const float Blue = Lerp(Desc.BgColor.Z, Desc.FgColor.Z, Coverage) * (1.0f - 0.55f * Chip);
			const float Alpha = Saturate(Lerp(Desc.BgColor.W, std::max(Desc.BgColor.W, Desc.FgColor.W),
				AlphaMask));
			Result.Set(X, Y, Saturate(Red), Saturate(Green), Saturate(Blue), Alpha);
		}
	}
	return Result.ToRgba8();
}

} // namespace Maho::PCGTex2D