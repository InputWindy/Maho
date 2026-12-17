/// @file Offline RGBA8 mip generation, VT tiling and MVRS serialization.
#pragma once

#include <TextureBuilder/TextureFormat.h>
#include <TextureBuilder/TextureSampling.h>

namespace Maho::TextureBuilder
{
namespace Detail
{
using FPixel = std::array<double, 4>;

// Scale the *entire* linear-light sRGB interval by the slope of the
// IEC 61966-2-1 toe in byte units. The toe then becomes an identity,
// so low-code averages at exactly n+0.5 survive both transfer functions.
inline constexpr double KSrgbWorkScale = 255.0 * 12.92;

[[nodiscard]] inline double ToWorkingValue(std::byte Byte, bool bSrgb)
{
	const auto Code = std::to_integer<unsigned>(Byte);
	return bSrgb && Code > 10 ? Decode(Byte, true) * KSrgbWorkScale : static_cast<double>(Code);
}

/// Compute exact box overlap in units of 1 / Dest, including the last odd
/// row or column. Even two-to-one levels reduce to equal 2x2 weights as
/// in UE 5.6 TextureCompressorModule.cpp:606-646,952-991,1931-1944.
struct FBoxAxis
{
	std::uint32_t First;
	std::uint32_t Count = 0;
	std::array<std::uint32_t, 3> Weights{};

	FBoxAxis(std::uint32_t Index, std::uint32_t Src, std::uint32_t Dest)
	{
		const auto Begin = std::uint64_t{ Index } * Src;
		const auto End = Begin + Src;
		First = static_cast<std::uint32_t>(Begin / Dest);
		// Src = 2*Dest or 2*Dest+1 (or both extents are one). No more
		// than three source pixels can intersect this destination pixel.
		auto Left = Begin;
		while (Left < End)
		{
			const auto Right = (std::min)(End, (Left / Dest + 1) * Dest);
			Weights[Count++] = static_cast<std::uint32_t>(Right - Left);
			Left = Right;
		}
	}
};

/// Read mip zero straight from the source. Only two reduced working levels
/// are live, independent of layer count. Coverage and normal corrections
/// apply to the packed result, never to the next level's working pixels.
inline void Reduce(const FLayer& Layer, const FMip& Src, const FMip& Dest, std::vector<FPixel>& Work)
{
	const bool bSrgb = Layer.SemanticType == ESemanticType::ColorSrgb;
	std::vector<FPixel> Next(static_cast<std::size_t>(Dest.Width) * Dest.Height);
	const double Area = static_cast<double>(Src.Width) * Src.Height;
	for (std::uint32_t Y = 0; Y < Dest.Height; ++Y)
	{
		const FBoxAxis Rows(Y, Src.Height, Dest.Height);
		for (std::uint32_t X = 0; X < Dest.Width; ++X)
		{
			const FBoxAxis Cols(X, Src.Width, Dest.Width);
			auto& Pixel = Next[static_cast<std::size_t>(Y) * Dest.Width + X];
			for (std::uint32_t J = 0; J < Rows.Count; ++J)
				for (std::uint32_t I = 0; I < Cols.Count; ++I)
				{
					const auto Offset = static_cast<std::size_t>(Rows.First + J) * Src.Width + Cols.First + I;
					const double Weight = static_cast<double>(Rows.Weights[J]) * Cols.Weights[I];
					for (std::size_t C = 0; C < 4; ++C)
					{
						// Linear channels stay in byte units to keep half-code
						// decisions exact for all dyadic averages.
						double Value{};
						if (Work.empty()) Value = ToWorkingValue(Layer.Rgba8[Offset * 4 + C], bSrgb && C < 3);
						else Value = Work[Offset][C];
						Pixel[C] += Weight * Value;
					}
				}
			for (auto& Value : Pixel) Value /= Area;
		}
	}
	Work = std::move(Next);
}

[[nodiscard]] inline std::byte Quantize(double Value, bool bSrgb)
{
	if (bSrgb && Value > 0.0031308 * KSrgbWorkScale)
		Value = 255.0 * (1.055 * std::pow(Value / KSrgbWorkScale, 1.0 / 2.4) - 0.055);
	return static_cast<std::byte>(static_cast<unsigned>((std::clamp)(Value, 0.0, 255.0) + 0.5));
}

// UE 5.6 TextureCompressorModule.cpp:3648-3684,4684-4708.
inline void Normalize(FPixel& Pixel)
{
	const auto X = (Pixel[0] - 127.5) / 127.5;
	const auto Y = (Pixel[1] - 127.5) / 127.5;
	const auto Z = (Pixel[2] - 127.5) / 127.5;
	const auto LengthSquared = X * X + Y * Y + Z * Z;
	if (LengthSquared < 1.e-8)
	{
		Pixel = { 127.5, 127.5, 255.0, Pixel[3] };
		return;
	}
	const auto Scale = 127.5 / std::sqrt(LengthSquared);
	Pixel = { X * Scale + 127.5, Y * Scale + 127.5, Z * Scale + 127.5, Pixel[3] };
}

/// UE 5.6 TextureCompressorModule.cpp:449-485,550-600,1900-1909.
/// Evaluate all attainable coverage steps of a *quantized* alpha histogram.
/// The first passing code is found using the actual float UNORM comparison.
/// Of equally accurate results, prefer the least change from unit scale.
struct FCoverage
{
	unsigned Pass = 0;
	std::size_t Passing = 0;
	std::size_t Total = 0;

	explicit FCoverage(const FLayer& Layer)
	{
		if (Layer.AlphaThreshold == 0) return;
		while (static_cast<float>(Pass) / 255.f < Layer.AlphaThreshold) ++Pass;
		Total = Layer.Rgba8.size() / 4;
		for (std::size_t I = 3; I < Layer.Rgba8.size(); I += 4)
			Passing += std::to_integer<unsigned>(Layer.Rgba8[I]) >= Pass;
	}

	void Apply(FBytes& Pixels) const
	{
		if (!Pass) return;
		std::array<std::size_t, 256> Histogram{};
		for (std::size_t I = 3; I < Pixels.size(); I += 4)
			++Histogram[std::to_integer<unsigned>(Pixels[I])];
		const auto Target = static_cast<double>(Passing) * static_cast<double>(Pixels.size() / 4);
		double BestError = (std::numeric_limits<double>::max)();
		double BestChange = BestError;
		std::size_t Covered = 0;
		unsigned Numerator = 1;
		unsigned Denominator = 1;
		bool bExclusive = false;
		// First=256 is the attainable empty set. Zero remains exactly zero.
		for (unsigned First = 256; First > 0; --First)
		{
			if (First < 256) Covered += Histogram[First];
			const bool bLower = First > Pass;
			const auto N = First == Pass ? 1u : 2 * Pass - 1;
			const auto D = First == Pass ? 1u : 2 * (bLower ? First - 1 : First);
			const auto Error = std::abs(static_cast<double>(Covered) * static_cast<double>(Total) - Target);
			const auto Change = std::abs(static_cast<double>(N) / D - 1);
			if (Error < BestError || (Error == BestError && Change < BestChange))
			{
				BestError = Error;
				BestChange = Change;
				Numerator = N;
				Denominator = D;
				bExclusive = bLower;
			}
		}
		if (Numerator == Denominator) return;
		for (std::size_t I = 3; I < Pixels.size(); I += 4)
		{
			const auto A = std::to_integer<unsigned>(Pixels[I]);
			// Exact rational rounding. Below the upper bound of a step,
			// half-way ties belong to the lower code.
			const auto Scaled = (2 * A * Numerator + Denominator - unsigned(bExclusive)) / (2 * Denominator);
			Pixels[I] = static_cast<std::byte>((std::min)(255u, Scaled));
		}
	}
};

inline void EncodeMip(const std::vector<FPixel>& Work, ESemanticType Semantic,
	const FCoverage& Coverage, FBytes& Pixels)
{
	Pixels.resize(Work.size() * 4);
	for (std::size_t I = 0; I < Work.size(); ++I)
	{
		auto Pixel = Work[I];
		if (Semantic == ESemanticType::Normal) Normalize(Pixel);
		for (std::size_t C = 0; C < 4; ++C)
			Pixels[4 * I + C] = Quantize(Pixel[C], Semantic == ESemanticType::ColorSrgb && C < 3);
	}
	Coverage.Apply(Pixels);
}

// UE 5.6 VirtualTextureDataBuilder.cpp:715-717,762-815. Coordinates
// are relative to the full mip, including at an interior tile boundary.
inline void Tile(const FDirectory& Dir, const FPage& Page, std::span<const std::byte> Pixels, FBytes& Out)
{
	const auto& Mip = Dir.Mips[Page.Mip];
	const auto X0 = std::int64_t{ Page.TileX } * Dir.TileSize - Dir.BorderSize;
	const auto Y0 = std::int64_t{ Page.TileY } * Dir.TileSize - Dir.BorderSize;
	Out.resize(static_cast<std::size_t>(Page.PhysicalWidth) * Page.PhysicalHeight * 4);
	for (std::uint32_t Y = 0; Y < Page.PhysicalHeight; ++Y)
	{
		const auto Row = static_cast<std::size_t>(Address(Y0 + Y, Mip.Height, Dir.AddressV)) * Mip.Width;
		auto* Dst = Out.data() + static_cast<std::size_t>(Y) * Page.PhysicalWidth * 4;
		for (std::uint32_t X = 0; X < Page.PhysicalWidth; ++X)
		{
			const auto Offset = Row + Address(X0 + X, Mip.Width, Dir.AddressU);
			std::copy_n(Pixels.data() + Offset * 4, 4, Dst + X * 4);
		}
	}
}

inline void EmitLayer(const FDirectory& Dir, std::uint32_t Index, const FLayer& Layer, std::vector<FBytes>& Pages)
{
	const FCoverage Coverage(Layer);
	std::vector<FPixel> Work;
	FBytes Packed;
	for (std::uint32_t Mip = 0; Mip < Dir.Mips.size(); ++Mip)
	{
		const auto& Level = Dir.Mips[Mip];
		auto Pixels = Layer.Rgba8;
		if (Mip)
		{
			Reduce(Layer, Dir.Mips[Mip - 1], Level, Work);
			EncodeMip(Work, Layer.SemanticType, Coverage, Packed);
			Pixels = Packed;
		}
		for (const auto First : Level.TileOffsets)
		{
			const auto Offset = First + Index;
			if (Dir.StorageType == EStorageType::Virtual) Tile(Dir, Dir.Pages[Offset], Pixels, Pages[Offset]);
			else if (Mip) Pages[Offset] = std::move(Packed);
			else Pages[Offset].assign(Pixels.begin(), Pixels.end());
		}
	}
}
} // namespace Detail

/// Identity hashes the actual pixels and canonical settings. Resident textures
/// do not use the virtual tile size or border and ignore both for cache reuse.
[[nodiscard]] inline bool Identity(const FInput& Input, FVirtualResourceId& Out)
{
	FDirectory Dir;
	if (!Detail::Describe(Input, Dir)) return false;
	Out = Dir.Identity;
	return true;
}

/// Deterministic offline build. The caller owns publication and cache policy.
/// Each tile's layers are contiguous. Coarse resident mips share a tail chunk,
/// split only at the storage byte limit. Every page remains independently readable.
/// MaxPayloadBytes limits the sum of decoded pages including all borders and
/// layers before allocating any pixels. Directory and compression scratch are separate.
[[nodiscard]] inline bool Build(const FInput& Input, std::vector<std::byte>& Out,
	std::uint64_t MaxPayloadBytes = UINT64_MAX)
{
	FDirectory Dir;
	constexpr FVirtualResourceLimits Limits;
	constexpr auto MaxPages = Limits.MaxDirectoryBytes / VirtualResourceDetail::KPageBytes;
	if (!Detail::Describe(Input, Dir) || !Detail::Layout(Dir, MaxPages, MaxPayloadBytes)) return false;
	Detail::FBytes Metadata;
	Detail::Encode(Dir, Metadata);
	FVirtualResourceBuild Resource;
	Resource.Identity = Dir.Identity;
	Resource.Metadata = Metadata;
	Resource.Pages.reserve(Dir.Pages.size());
	std::uint64_t Chunk = 0;
	std::uint64_t ChunkBytes = 0;
	std::uint64_t Edges = 0;
	for (const auto& Page : Dir.Pages)
	{
		const auto Bytes = 4ull * Page.PhysicalWidth * Page.PhysicalHeight;
		if (!Chunk || Bytes > Limits.MaxChunkBytes - ChunkBytes
			|| (Page.Layer == 0 && Page.Mip <= Dir.FirstResidentMip))
		{
			++Chunk;
			ChunkBytes = 0;
		}
		ChunkBytes += Bytes;
		Resource.Pages.push_back({ Page.PageId, Chunk, Bytes, {}, Detail::Dependencies(Dir, Page) });
		Edges += Resource.Pages.back().Dependencies.size();
	}
	std::uint64_t DirectoryBytes{};
	if (!VirtualResourceDetail::DirectorySize(Chunk, Dir.Pages.size(), Edges, Metadata.size(), Limits, DirectoryBytes))
		return false;
	std::vector<Detail::FBytes> Pages(Dir.Pages.size());
	for (std::uint32_t L = 0; L < Dir.Layers.size(); ++L)
		Detail::EmitLayer(Dir, L, Input.Layers[L], Pages);
	for (std::size_t I = 0; I < Pages.size(); ++I)
		Resource.Pages[I].Payload = Pages[I];
	return BuildVirtualResource(Resource, Out, Limits);
}
} // namespace Maho::TextureBuilder
