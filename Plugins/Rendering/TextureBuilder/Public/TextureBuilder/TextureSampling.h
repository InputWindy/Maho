/// @file Synchronous, explicit diagnostic reads of a decoded TEX8 directory.
/// Runtime sampling owns its page table and operates on GPU resources.
#pragma once

#include <TextureBuilder/TextureFormat.h>

namespace Maho::TextureBuilder
{

/// Reconstruct tightly packed RGBA8 from only the requested layer and level.
/// No border or padding from a partially covered page enters the result.
[[nodiscard]] inline bool ReadMip(const FDirectory& Dir, const FVirtualResourceReader& Reader,
	std::uint32_t Layer, std::uint32_t Mip, std::vector<std::byte>& Out)
{
	if (!Reader.GetDirectory() || Reader.GetDirectory()->Identity != Dir.Identity
		|| Layer >= Dir.Layers.size() || Mip >= Dir.Mips.size()) return false;
	const auto& Level = Dir.Mips[Mip];
	std::uint64_t Size{};
	Detail::FBytes Result;
	if (!BinaryData::CheckedMultiply(std::uint64_t{ Level.Width } * Level.Height, 4, Size)
		|| Size > Result.max_size()) return false;
	Result.resize(static_cast<std::size_t>(Size));
	Detail::FBytes Bytes;
	for (const auto Offset : Level.TileOffsets)
	{
		const auto& Page = Dir.Pages[Offset + Layer];
		if (!Reader.ReadPage(Page.PageId, Bytes)
			|| Bytes.size() != 4ull * Page.PhysicalWidth * Page.PhysicalHeight) return false;
		const auto X = Dir.TileSize * Page.TileX;
		const auto Y = Dir.TileSize * Page.TileY;
		const auto W = (std::min)(Page.PhysicalWidth - 2 * Dir.BorderSize, Level.Width - X);
		const auto H = (std::min)(Page.PhysicalHeight - 2 * Dir.BorderSize, Level.Height - Y);
		for (std::uint32_t Row = 0; Row < H; ++Row)
		{
			const auto Src = static_cast<std::size_t>(Row + Dir.BorderSize) * Page.PhysicalWidth + Dir.BorderSize;
			const auto Dst = static_cast<std::size_t>(Row + Y) * Level.Width + X;
			std::copy_n(Bytes.data() + 4 * Src, W * 4, Result.data() + 4 * Dst);
		}
	}
	if (Mip == 0 && ComputeSha256(Result) != Dir.Layers[Layer].SourceHash) return false;
	Out = std::move(Result);
	return true;
}

namespace Detail
{
[[nodiscard]] inline double Fold(double UV, EAddressType Mode)
{
	if (Mode == EAddressType::Clamp) return (std::clamp)(UV, 0.0, 1.0);
	if (Mode == EAddressType::Repeat) return UV - std::floor(UV);
	const auto Wrapped = std::fmod(std::abs(UV), 2.0);
	return Wrapped <= 1.0 ? Wrapped : 2.0 - Wrapped;
}

struct FSampleAxis
{
	std::uint32_t Tile = 0;
	std::array<std::uint32_t, 2> Taps{};
	double Weight = 0;

	FSampleAxis(double UV, std::uint32_t Size, EAddressType Mode, const FDirectory& Dir)
	{
		const double Center = Fold(UV, Mode) * Size;
		const auto Left = static_cast<std::int64_t>(std::floor(Center - 0.5));
		Weight = Center - 0.5 - static_cast<double>(Left);
		if (Dir.StorageType == EStorageType::Virtual)
		{
			Tile = (std::min)(static_cast<std::uint32_t>(Center), Size - 1) / Dir.TileSize;
			Taps[0] = static_cast<std::uint32_t>(Left + Dir.BorderSize - Tile * Dir.TileSize);
			Taps[1] = Taps[0] + 1;
		}
		else Taps = { Address(Left, Size, Mode), Address(Left + 1, Size, Mode) };
	}
};
} // namespace Detail

/// Sample one physical payload, including the actual border texels when
/// straddling pages. sRGB decoding precedes filtering. Normals are returned
/// as filtered UNORM channels, before the material's signed unpack.
[[nodiscard]] inline bool SampleBilinear(const FDirectory& Dir, const FVirtualResourceReader& Reader,
	std::uint32_t Layer, std::uint32_t Mip, double U, double V, std::array<double, 4>& Out)
{
	if (!Reader.GetDirectory() || Reader.GetDirectory()->Identity != Dir.Identity
		|| Layer >= Dir.Layers.size() || Mip >= Dir.Mips.size()
		|| !std::isfinite(U) || !std::isfinite(V)) return false;
	const auto& Level = Dir.Mips[Mip];
	const Detail::FSampleAxis X(U, Level.Width, Dir.AddressU, Dir);
	const Detail::FSampleAxis Y(V, Level.Height, Dir.AddressV, Dir);
	const auto* Page = Dir.FindPage(Layer, Mip, X.Tile, Y.Tile);
	Detail::FBytes Bytes;
	if (!Page || !Reader.ReadPage(Page->PageId, Bytes)
		|| Bytes.size() != 4ull * Page->PhysicalWidth * Page->PhysicalHeight) return false;
	for (std::size_t C = 0; C < 4; ++C)
	{
		const auto Texel = [&](std::size_t I, std::size_t J)
		{
			const auto Index = static_cast<std::size_t>(Y.Taps[J]) * Page->PhysicalWidth + X.Taps[I];
			return Detail::Decode(Bytes[4 * Index + C], C < 3 && Dir.Layers[Layer].SemanticType == ESemanticType::ColorSrgb);
		};
		Out[C] = std::lerp(std::lerp(Texel(0, 0), Texel(1, 0), X.Weight),
			std::lerp(Texel(0, 1), Texel(1, 1), X.Weight), Y.Weight);
	}
	return true;
}
} // namespace Maho::TextureBuilder
