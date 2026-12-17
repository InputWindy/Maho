/// @file TEX8 v1 layout, cache identity and independently readable directory.
/// See docs/ue_distill/TextureDerivation.md. No project, RHI or device state.
#pragma once

#include <BinaryData/DerivedKey.h>
#include <BinaryData/Morton.h>
#include <VirtualResource/VirtualResource.h>

#include <array>
#include <cmath>

namespace Maho::TextureBuilder
{

enum class EStorageType : std::uint32_t { Resident = 1, Virtual };
enum class EAddressType : std::uint32_t { Repeat = 1, Clamp, Mirror };
enum class ESemanticType : std::uint32_t { ColorSrgb = 1, ColorLinear, Data, Normal };

/// Layer order identifies shader bindings. All layers share the logical extent.
struct FLayer
{
	ESemanticType SemanticType{};
	float AlphaThreshold = 0; ///< Zero disables coverage preservation. Positive tests use >=.
	std::span<const std::byte> Rgba8; ///< Top row first, tight, unpremultiplied.
};

struct FInput
{
	std::uint32_t Width = 0;
	std::uint32_t Height = 0;
	EStorageType StorageType{};
	std::uint32_t TileSize = 128;
	std::uint32_t BorderSize = 4;
	EAddressType AddressU = EAddressType::Repeat;
	EAddressType AddressV = EAddressType::Repeat;
	std::vector<FLayer> Layers;
};

struct FLayerDesc
{
	ESemanticType SemanticType{};
	float AlphaThreshold = 0;
	FContentHash256 SourceHash;
};

struct FMip
{
	std::uint32_t Width = 0;
	std::uint32_t Height = 0;
	std::uint32_t TilesX = 0;
	std::uint32_t TilesY = 0;
	/// Row-major tile to first layer index in Pages, compact even for very narrow rectangles.
	std::vector<std::uint32_t> TileOffsets;
};

struct FPage
{
	std::uint64_t PageId = 0;
	std::uint32_t Layer = 0;
	std::uint32_t Mip = 0;
	std::uint32_t TileX = 0;
	std::uint32_t TileY = 0;
	std::uint32_t Morton = 0;
	std::uint32_t PhysicalWidth = 0;
	std::uint32_t PhysicalHeight = 0;
};

/// One MVRS page per (mip, tile, layer), in mip order then ascending valid Morton
/// codes then layer order. Logical and GPU payloads are identical tight RGBA8.
struct FDirectory
{
	FVirtualResourceId Identity;
	std::uint32_t Width = 0;
	std::uint32_t Height = 0;
	EStorageType StorageType{};
	std::uint32_t TileSize = 0;   ///< Zero for resident images.
	std::uint32_t BorderSize = 0; ///< A virtual tile stores this many pixels on each side.
	EAddressType AddressU{};
	EAddressType AddressV{};
	std::uint32_t FirstResidentMip = 0; ///< All mips from here to 1x1 are required at installation.
	std::vector<FLayerDesc> Layers;
	std::vector<FMip> Mips;
	std::vector<FPage> Pages;

	[[nodiscard]] const FPage* FindPage(std::uint32_t Layer, std::uint32_t Mip,
		std::uint32_t TileX, std::uint32_t TileY) const noexcept
	{
		if (Layer >= Layers.size() || Mip >= Mips.size()) return nullptr;
		const auto& Level = Mips[Mip];
		if (TileX >= Level.TilesX || TileY >= Level.TilesY) return nullptr;
		return &Pages[Level.TileOffsets[TileY * Level.TilesX + TileX] + Layer];
	}
};

namespace Detail
{
inline constexpr std::uint32_t KProducer = 0x38584554; // TEX8
inline constexpr std::uint32_t KVersion = 1;
using FBytes = std::vector<std::byte>;

[[nodiscard]] inline bool ValidHeader(const FDirectory& Dir)
{
	if (!Dir.Width || !Dir.Height || Dir.AddressU < EAddressType::Repeat || Dir.AddressU > EAddressType::Mirror
		|| Dir.AddressV < EAddressType::Repeat || Dir.AddressV > EAddressType::Mirror) return false;
	if (Dir.StorageType == EStorageType::Resident)
		return !Dir.TileSize && !Dir.BorderSize;
	// Bilinear sampling reads one tap on either side of a page boundary.
	if (Dir.StorageType != EStorageType::Virtual || !Dir.TileSize || !Dir.BorderSize) return false;
	const auto Side = Dir.TileSize + 2ull * Dir.BorderSize;
	return Side <= UINT32_MAX && Side * Side <= FVirtualResourceLimits{}.MaxPageBytes / 4
		&& (Dir.Width - 1) / Dir.TileSize <= 0xffffu && (Dir.Height - 1) / Dir.TileSize <= 0xffffu;
}

[[nodiscard]] inline bool ValidLayer(ESemanticType Type, float Threshold)
{
	return Type >= ESemanticType::ColorSrgb && Type <= ESemanticType::Normal
		&& Threshold >= 0 && Threshold <= 1;
}

/// Metadata consists of eight LE u32 words, then each layer's semantic word,
/// IEEE float coverage threshold and four LE u64 words of the source SHA-256.
inline void Encode(const FDirectory& Dir, FBytes& Out)
{
	using namespace BinaryData;
	for (auto Word : { Dir.Width, Dir.Height, static_cast<std::uint32_t>(Dir.StorageType),
		Dir.TileSize, Dir.BorderSize, static_cast<std::uint32_t>(Dir.AddressU),
		static_cast<std::uint32_t>(Dir.AddressV), static_cast<std::uint32_t>(Dir.Layers.size()) })
		AppendU32(Out, Word);
	for (const auto& Layer : Dir.Layers)
	{
		AppendU32(Out, static_cast<std::uint32_t>(Layer.SemanticType));
		AppendF32(Out, Layer.AlphaThreshold);
		for (const auto Word : Layer.SourceHash.Words) AppendU64(Out, Word);
	}
}

[[nodiscard]] inline bool Key(FDirectory& Dir)
{
	FContentHasher Source;
	for (const auto& Layer : Dir.Layers)
		for (const auto Word : Layer.SourceHash.Words) Source.AppendU64(Word);
	FBytes Description;
	Encode(Dir, Description);
	Dir.Identity.ProducerType = KProducer;
	Dir.Identity.ProducerVersion = KVersion;
	return BinaryData::BuildDerivedKey({ "Maho.Texture", KVersion, "Area.Srgb.Normal.Coverage8.Bilinear.v2",
		"RGBA8.LE", Source.Finalize256(), ComputeSha256(Description), {} }, Dir.Identity.BuildKey);
}

[[nodiscard]] inline bool Describe(const FInput& Input, FDirectory& Dir)
{
	Dir.Width = Input.Width;
	Dir.Height = Input.Height;
	Dir.StorageType = Input.StorageType;
	if (Dir.StorageType == EStorageType::Virtual)
	{
		Dir.TileSize = Input.TileSize;
		Dir.BorderSize = Input.BorderSize;
	}
	Dir.AddressU = Input.AddressU;
	Dir.AddressV = Input.AddressV;
	std::uint64_t Bytes{};
	if (!ValidHeader(Dir) || Input.Layers.empty() || Input.Layers.size() > UINT32_MAX
		|| !BinaryData::CheckedMultiply(std::uint64_t{ Dir.Width } * Dir.Height, 4, Bytes)) return false;
	for (const auto& Layer : Input.Layers)
	{
		if (Layer.Rgba8.size() != Bytes || !ValidLayer(Layer.SemanticType, Layer.AlphaThreshold)) return false;
		Dir.Layers.push_back({ Layer.SemanticType, Layer.AlphaThreshold == 0 ? 0.f : Layer.AlphaThreshold,
			ComputeSha256(Layer.Rgba8) });
	}
	return Key(Dir);
}

[[nodiscard]] inline bool Layout(FDirectory& Dir, std::uint64_t PageBudget, std::uint64_t PayloadBudget)
{
	const bool bVirtual = Dir.StorageType == EStorageType::Virtual;
	const auto Side = Dir.TileSize + 2 * Dir.BorderSize;
	auto W = Dir.Width;
	auto H = Dir.Height;
	for (std::uint32_t Index = 0; ; ++Index)
	{
		auto& Level = Dir.Mips.emplace_back();
		Level.Width = W;
		Level.Height = H;
		Level.TilesX = bVirtual ? 1 + (W - 1) / Dir.TileSize : 1;
		Level.TilesY = bVirtual ? 1 + (H - 1) / Dir.TileSize : 1;
		const auto Count = std::uint64_t{ Level.TilesX } * Level.TilesY;
		const auto PhysicalWidth = bVirtual ? Side : W;
		const auto PhysicalHeight = bVirtual ? Side : H;
		std::uint64_t PageBytes{};
		std::uint64_t LevelBytes{};
		if (Count > (PageBudget - Dir.Pages.size()) / Dir.Layers.size()
			|| !BinaryData::CheckedMultiply(std::uint64_t{ PhysicalWidth } * PhysicalHeight, 4, PageBytes)
			|| PageBytes > FVirtualResourceLimits{}.MaxPageBytes
			|| !BinaryData::CheckedMultiply(Count * Dir.Layers.size(), PageBytes, LevelBytes)
			|| LevelBytes > PayloadBudget)
			return false;
		PayloadBudget -= LevelBytes;

		if (Count > 1) Dir.FirstResidentMip = Index + 1;
		Level.TileOffsets.resize(static_cast<std::size_t>(Count));
		std::vector<std::uint32_t> Addresses;
		Addresses.reserve(Level.TileOffsets.size());
		for (std::uint32_t Y = 0; Y < Level.TilesY; ++Y)
			for (std::uint32_t X = 0; X < Level.TilesX; ++X)
			{
				std::uint32_t Code{};
				if (!BinaryData::EncodeMorton2D(X, Y, Code)) return false;
				Addresses.push_back(Code);
			}
		std::sort(Addresses.begin(), Addresses.end());
		for (const auto Code : Addresses)
		{
			const auto [X, Y] = BinaryData::DecodeMorton2D(Code);
			Level.TileOffsets[Y * Level.TilesX + X] = static_cast<std::uint32_t>(Dir.Pages.size());
			for (std::uint32_t L = 0; L < Dir.Layers.size(); ++L)
				Dir.Pages.push_back({ Dir.Pages.size() + 1, L, Index, X, Y, Code, PhysicalWidth, PhysicalHeight });
		}
		if (W == 1 && H == 1) return true;
		W = (std::max)(1u, W / 2);
		H = (std::max)(1u, H / 2);
	}
}

/// A tile covers the half-open interval [xT/W, min((x+1)T,W)/W).
/// Its footprint in the next level can straddle a tile edge for odd dimensions.
[[nodiscard]] inline std::pair<std::uint32_t, std::uint32_t> ParentTiles(
	std::uint32_t Coord, std::uint32_t Size, std::uint32_t ParentSize, std::uint32_t Tile)
{
	const std::uint64_t Begin = std::uint64_t{ Coord } * Tile;
	const auto End = (std::min<std::uint64_t>)(Begin + Tile, Size);
	const std::uint64_t Denominator = std::uint64_t{ Size } * Tile;
	return { static_cast<std::uint32_t>(Begin * ParentSize / Denominator),
		static_cast<std::uint32_t>((End * ParentSize - 1) / Denominator) };
}

[[nodiscard]] inline std::vector<std::uint64_t> Dependencies(const FDirectory& Dir, const FPage& Page)
{
	std::vector<std::uint64_t> Parents;
	if (Page.Mip < Dir.FirstResidentMip)
	{
		const auto& Level = Dir.Mips[Page.Mip];
		const auto& Parent = Dir.Mips[Page.Mip + 1];
		const auto [X0, X1] = ParentTiles(Page.TileX, Level.Width, Parent.Width, Dir.TileSize);
		const auto [Y0, Y1] = ParentTiles(Page.TileY, Level.Height, Parent.Height, Dir.TileSize);
		for (auto Y = Y0; Y <= Y1; ++Y)
			for (auto X = X0; X <= X1; ++X)
				Parents.push_back(Dir.FindPage(Page.Layer, Page.Mip + 1, X, Y)->PageId);
		std::sort(Parents.begin(), Parents.end());
	}
	return Parents;
}

// UE 5.6 VirtualTextureDataBuilder.cpp:99-122. Wide signed coordinates cover
// negative borders, partial tiles and many wraps around a one-pixel tail.
[[nodiscard]] inline std::uint32_t Address(std::int64_t I, std::uint32_t Size, EAddressType Mode)
{
	if (Mode == EAddressType::Clamp)
		return static_cast<std::uint32_t>((std::clamp<std::int64_t>)(I, 0, Size - 1));
	const auto Period = Mode == EAddressType::Repeat ? std::int64_t{ Size } : 2 * std::int64_t{ Size };
	I %= Period;
	if (I < 0) I += Period;
	return static_cast<std::uint32_t>(I < Size ? I : Period - I - 1);
}

// IEC 61966-2-1. See UE 5.6 Core/Private/Math/Color.cpp:656-670.
[[nodiscard]] inline double Decode(std::byte Byte, bool bSrgb)
{
	const auto Code = std::to_integer<unsigned>(Byte);
	if (!bSrgb) return static_cast<double>(Code) / 255;
	static const auto Table = []
	{
		std::array<double, 256> Values{};
		for (std::size_t I = 0; I < Values.size(); ++I)
		{
			const double V = static_cast<double>(I) / 255;
			Values[I] = V <= 0.04045 ? V / 12.92 : std::pow((V + 0.055) / 1.055, 2.4);
		}
		return Values;
	}();
	return Table[Code];
}
} // namespace Detail

/// Reads the producer metadata and checks the entire logical page map without
/// fetching payloads. The storage reader already authenticated directory bytes.
[[nodiscard]] inline bool DecodeDirectory(const FVirtualResourceDirectory& Stored, FDirectory& Out)
{
	if (Stored.Identity.ProducerType != Detail::KProducer || Stored.Identity.ProducerVersion != Detail::KVersion
		|| Stored.Pages.size() > UINT32_MAX) return false;
	FDirectory Dir;
	BinaryData::FByteReader Reader(Stored.Metadata);
	std::uint32_t Storage{}, U{}, V{}, Count{};
	if (!Reader.ReadU32(Dir.Width) || !Reader.ReadU32(Dir.Height) || !Reader.ReadU32(Storage)
		|| !Reader.ReadU32(Dir.TileSize) || !Reader.ReadU32(Dir.BorderSize)
		|| !Reader.ReadU32(U) || !Reader.ReadU32(V) || !Reader.ReadU32(Count)
		|| !Count || Count > Stored.Pages.size() || Reader.Remaining() != 40ull * Count) return false;
	Dir.StorageType = static_cast<EStorageType>(Storage);
	Dir.AddressU = static_cast<EAddressType>(U);
	Dir.AddressV = static_cast<EAddressType>(V);
	if (!Detail::ValidHeader(Dir)) return false;
	Dir.Layers.resize(Count);
	for (auto& Layer : Dir.Layers)
	{
		std::uint32_t Semantic{};
		if (!Reader.ReadU32(Semantic) || !Reader.ReadF32(Layer.AlphaThreshold)) return false;
		Layer.SemanticType = static_cast<ESemanticType>(Semantic);
		if (!Detail::ValidLayer(Layer.SemanticType, Layer.AlphaThreshold)
			|| std::signbit(Layer.AlphaThreshold)) return false;
		for (auto& Word : Layer.SourceHash.Words) if (!Reader.ReadU64(Word)) return false;
		if (!Layer.SourceHash.IsValid()) return false;
	}
	if (!Detail::Key(Dir) || Dir.Identity != Stored.Identity || !Detail::Layout(Dir, Stored.Pages.size(), UINT64_MAX)
		|| Dir.Pages.size() != Stored.Pages.size()) return false;
	for (std::size_t I = 0; I < Dir.Pages.size(); ++I)
	{
		const auto& Page = Dir.Pages[I];
		const auto& Packed = Stored.Pages[I];
		if (Page.PageId != Packed.Id || Packed.LogicalBytes != 4ull * Page.PhysicalWidth * Page.PhysicalHeight
			|| Packed.LogicalBytes != Packed.GpuBytes || Detail::Dependencies(Dir, Page) != Packed.Dependencies)
			return false;
	}
	Out = std::move(Dir);
	return true;
}
} // namespace Maho::TextureBuilder
