/// @file
/// @brief The `.mvtex` on-disk format of a **streaming virtual texture** (SVT): a pure-value header, a
///        deterministic tile directory, and the two functions that build and parse it.
///
/// Why a dedicated container instead of "just a big PNG": a virtual texture is NEVER loaded as a whole
/// image. The runtime opens the archive, reads 64 bytes of header, reads the tile directory, and from
/// then on every single page is exactly ONE `IVirtualFileSystem::ReadFileRange(path, FileOffset,
/// ByteSize, Bytes)` call of `KVTTileBytes` (73 984) bytes. That is the whole streaming contract, and it
/// is only possible because the format puts every tile at a fixed, self-describing byte offset.
///
/// Layout (all integers little-endian):
///
/// @code
///   offset  size            field
///   0       4               magic 'M' 'V' 'T' 'X'
///   4       4               version (1)
///   8       4               VirtualWidth   (texels at mip 0, a multiple of PageSize)
///   12      4               VirtualHeight  (texels at mip 0, a multiple of PageSize)
///   16      4               PageSize       (KVTPageSize == 128)
///   20      4               Border         (KVTPageBorder == 4)
///   24      4               MipCount       (1 + floor(log2(max(PageCountX, PageCountY))))
///   28      4               TileCount      (sum of every mip's page count)
///   32      4               LayerCount     (1 in v1; reserved for a layered archive)
///   36      4               TileRecordBytes(KTileRecordBytes == 32)
///   40      4               HeaderBytes    (KHeaderBytes == 64)
///   44      4               reserved       (0)
///   48      8               PayloadBytes   (sum of every tile's ByteSize)
///   56      8               reserved       (0)
///   64      32 * TileCount  tile directory, in streaming order:
///                             0  u32 Mip
///                             4  u32 PageX
///                             8  u32 PageY
///                             12 u32 reserved (0)
///                             16 u64 FileOffset (absolute, inside this archive)
///                             24 u64 ByteSize   (always TileSizeWithBorder^2 * 4)
///   64 + 32*TileCount       payload: every tile's `136 x 136` RGBA8 block, in directory order
/// @endcode
///
/// @note The border is BAKED INTO the payload: a tile is `136 x 136` and its outer 4 px ring repeats the
///       edge texels (clamp) or the opposite edge (wrap). A sampler that maps the inner `128 x 128` then
///       never filters across a seam, which is what makes a pool of tiles look like one continuous image.
/// @note Everything here is header-only, allocation-light and `VFS`-agnostic: the builder writes into a
///       `std::vector<std::byte>` and the parser reads a `std::span`, so the exact same code cooks on a
///       build machine and streams in the runtime.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::VirtualTextureCodec
{

/// @brief `'M' | 'V' << 8 | 'T' << 16 | 'X' << 24` — the four bytes that identify a `.mvtex` archive.
inline constexpr std::uint32_t KMagic = 0x5854564Du;

/// @brief The format version this header implements (a different version is refused, never reinterpreted).
inline constexpr std::uint32_t KVersion = 1;

/// @brief Bytes of the fixed file header.
inline constexpr std::uint32_t KHeaderBytes = 64;

/// @brief Bytes of one tile-directory record.
inline constexpr std::uint32_t KTileRecordBytes = 32;

/// @brief Page size the format REQUIRES (`KVTPageSize`); a mismatch is a corrupt / foreign archive.
inline constexpr std::uint32_t KRequiredPageSize = 128;

/// @brief Border width the format REQUIRES (`KVTPageBorder`); a mismatch is a corrupt / foreign archive.
inline constexpr std::uint32_t KRequiredBorder = 4;

/// @brief Largest virtual edge the format accepts (16 384 texels == 128 pages).
inline constexpr std::uint32_t KMaxVirtualEdge = 16384;

/// @brief A sane ceiling on the tile directory (16384^2 fully mipped is 21 845 tiles; this is 2x that).
inline constexpr std::uint32_t KMaxTileCount = 65536;

/// @brief How a tile's 4 px protective ring is filled.
enum class EVirtualTextureBorderMode : std::uint8_t
{
	/// @brief Repeat the outermost real texel of the edge (correct for a NON-tiling texture).
	Clamp = 0,

	/// @brief Repeat the opposite edge (correct for a texture that tiles across its own boundary).
	Wrap = 1,
};

/// @brief One page of one mip, and exactly where its `136 x 136` RGBA8 payload lives.
struct FVirtualTextureTile
{
	std::uint32_t Mip        = 0;
	std::uint32_t PageX      = 0;
	std::uint32_t PageY      = 0;
	std::uint64_t FileOffset = 0; ///< Absolute byte offset of the payload inside the archive.
	std::uint64_t ByteSize   = 0; ///< Payload size (`TileSizeWithBorder^2 * 4`).
};

/// @brief A parsed `.mvtex` header plus its tile directory.
struct FVirtualTextureFileHeader
{
	std::uint32_t Version      = 0;
	std::uint32_t VirtualWidth = 0;
	std::uint32_t VirtualHeight = 0;
	std::uint32_t PageSize     = 0;
	std::uint32_t Border       = 0;
	std::uint32_t MipCount     = 0;
	std::uint32_t TileCount    = 0;
	std::uint32_t LayerCount   = 0;

	/// @brief Page count of mip 0 on each axis (`VirtualWidth / PageSize`, ...).
	std::uint32_t PageCountX = 0;
	std::uint32_t PageCountY = 0;

	/// @brief Total payload bytes the directory accounts for.
	std::uint64_t PayloadBytes = 0;

	/// @brief The tile directory, in streaming order (ascending `FileOffset`).
	std::vector<FVirtualTextureTile> Tiles;
};

/// @brief Fills `OutInterior` with one page's `PageSize x PageSize` RGBA8 interior (NO border).
///
/// The codec owns the border: it expands the interior to `136 x 136` itself, so a generator can never
/// disagree with the sampler about the layout, and a cook cannot forget the ring.
/// @param OutInterior Exactly `PageSize * PageSize * 4` bytes (the codec sizes it before calling).
/// @return `false` to abort the build (the output image is then left empty).
using FVirtualTexturePageGenerator =
	std::function<bool(std::uint32_t Mip, std::uint32_t PageX, std::uint32_t PageY,
		std::span<std::uint8_t> OutInteriorRgba8)>;

// ── Little-endian primitives (explicit, so the archive is byte-identical on any build host) ──

[[nodiscard]] inline std::uint32_t ReadU32(const std::byte* Bytes, std::size_t Offset) noexcept
{
	return static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(Bytes[Offset]))
		| (static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(Bytes[Offset + 1u])) << 8u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(Bytes[Offset + 2u])) << 16u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(Bytes[Offset + 3u])) << 24u);
}

[[nodiscard]] inline std::uint64_t ReadU64(const std::byte* Bytes, std::size_t Offset) noexcept
{
	const std::uint64_t Low  = ReadU32(Bytes, Offset);
	const std::uint64_t High = ReadU32(Bytes, Offset + 4u);
	return Low | (High << 32u);
}

inline void WriteU32(std::vector<std::byte>& Bytes, std::size_t Offset, std::uint32_t Value)
{
	Bytes[Offset + 0u] = static_cast<std::byte>(Value & 0xFFu);
	Bytes[Offset + 1u] = static_cast<std::byte>((Value >> 8u) & 0xFFu);
	Bytes[Offset + 2u] = static_cast<std::byte>((Value >> 16u) & 0xFFu);
	Bytes[Offset + 3u] = static_cast<std::byte>((Value >> 24u) & 0xFFu);
}

inline void WriteU64(std::vector<std::byte>& Bytes, std::size_t Offset, std::uint64_t Value)
{
	WriteU32(Bytes, Offset, static_cast<std::uint32_t>(Value & 0xFFFFFFFFull));
	WriteU32(Bytes, Offset + 4u, static_cast<std::uint32_t>(Value >> 32u));
}

// ── Geometry helpers (shared by the cook, the streamer and every consumer) ──────────────────

/// @brief Page count of one mip on each axis (`max(1, PageCount >> Mip)`).
inline void GetMipPageCounts(std::uint32_t PageCountX, std::uint32_t PageCountY, std::uint32_t Mip,
	std::uint32_t& OutPageCountX, std::uint32_t& OutPageCountY) noexcept
{
	const std::uint32_t Shift = (Mip > 31u) ? 31u : Mip;
	OutPageCountX = (std::max)(1u, PageCountX >> Shift);
	OutPageCountY = (std::max)(1u, PageCountY >> Shift);
}

/// @brief How many mips a virtual texture of this page size has (`1 + floor(log2(max(X, Y)))`).
inline std::uint32_t ComputeMipCount(std::uint32_t PageCountX, std::uint32_t PageCountY) noexcept
{
	std::uint32_t MaxEdge = (std::max)(PageCountX, PageCountY);
	std::uint32_t MipCount = 1;
	while (MaxEdge > 1u)
	{
		MaxEdge >>= 1u;
		++MipCount;
	}
	return MipCount;
}

/// @brief Total pages of a fully mipped virtual texture.
inline std::uint32_t ComputeTileCount(std::uint32_t PageCountX, std::uint32_t PageCountY,
	std::uint32_t MipCount) noexcept
{
	std::uint32_t Total = 0;
	for (std::uint32_t Mip = 0; Mip < MipCount; ++Mip)
	{
		std::uint32_t Width  = 0;
		std::uint32_t Height = 0;
		GetMipPageCounts(PageCountX, PageCountY, Mip, Width, Height);
		Total += Width * Height;
	}
	return Total;
}

/// @brief `true` when these bytes start with a plausible `.mvtex` magic + version.
[[nodiscard]] inline bool IsVirtualTextureBytes(std::span<const std::byte> Bytes) noexcept
{
	if (Bytes.size() < KHeaderBytes)
	{
		return false;
	}
	return ReadU32(Bytes.data(), 0) == KMagic && ReadU32(Bytes.data(), 4) == KVersion;
}

// ── The builder (cook side) ───────────────────────────────────────────────────────────────

/// @brief Builds a complete `.mvtex` archive: header + directory + every mip's `136 x 136` tiles.
///
/// The virtual image is `VirtualWidth x VirtualHeight` texels at mip 0 and is mipped down to a single
/// page; every page of every mip becomes one tile, and the border ring is filled from the page interior
/// with `BorderMode` (clamp for a standalone texture, wrap for a self-tiling one).
///
/// @param Generator Called once per tile with the interior's exact byte span. A `false` return aborts.
/// @param OutBytes  Replaced with the archive bytes (`OutBytes.empty()` on any failure).
/// @param BorderMode Clamp or wrap ring.
/// @return `false` for a null generator, a non-page-aligned / out-of-range size, an absurd tile count,
///         a generator failure, or an allocation failure — the output is cleared in every one of those
///         cases so a caller can never stream a half-built archive.
[[nodiscard]] inline bool BuildVirtualTextureBytes(std::uint32_t VirtualWidth,
	std::uint32_t VirtualHeight, const FVirtualTexturePageGenerator& Generator,
	std::vector<std::byte>& OutBytes,
	EVirtualTextureBorderMode BorderMode = EVirtualTextureBorderMode::Clamp)
{
	OutBytes.clear();
	if (!Generator)
	{
		return false;
	}
	if (VirtualWidth < KRequiredPageSize || VirtualHeight < KRequiredPageSize
		|| VirtualWidth > KMaxVirtualEdge || VirtualHeight > KMaxVirtualEdge)
	{
		return false;
	}
	if ((VirtualWidth % KRequiredPageSize) != 0u || (VirtualHeight % KRequiredPageSize) != 0u)
	{
		// A partial page would make the page table's last column address texels that do not exist.
		return false;
	}

	const std::uint32_t PageCountX = VirtualWidth / KRequiredPageSize;
	const std::uint32_t PageCountY = VirtualHeight / KRequiredPageSize;
	const std::uint32_t MipCount   = ComputeMipCount(PageCountX, PageCountY);
	const std::uint32_t TileCount  = ComputeTileCount(PageCountX, PageCountY, MipCount);
	if (TileCount == 0u || TileCount > KMaxTileCount)
	{
		return false;
	}

	constexpr std::uint32_t KTileEdge    = KRequiredPageSize + 2u * KRequiredBorder; // 136
	constexpr std::uint64_t KTileBytes   = static_cast<std::uint64_t>(KTileEdge) * KTileEdge * 4ull;
	const std::uint64_t DirectoryEnd =
		static_cast<std::uint64_t>(KHeaderBytes) + static_cast<std::uint64_t>(TileCount) * KTileRecordBytes;
	const std::uint64_t TotalBytes = DirectoryEnd + static_cast<std::uint64_t>(TileCount) * KTileBytes;
	if (TotalBytes > 0x7FFFFFFFull)
	{
		return false; // beyond anything a single VFS read / a 32-bit allocator can carry
	}

	OutBytes.assign(static_cast<std::size_t>(TotalBytes), std::byte{ 0 });

	WriteU32(OutBytes, 0, KMagic);
	WriteU32(OutBytes, 4, KVersion);
	WriteU32(OutBytes, 8, VirtualWidth);
	WriteU32(OutBytes, 12, VirtualHeight);
	WriteU32(OutBytes, 16, KRequiredPageSize);
	WriteU32(OutBytes, 20, KRequiredBorder);
	WriteU32(OutBytes, 24, MipCount);
	WriteU32(OutBytes, 28, TileCount);
	WriteU32(OutBytes, 32, 1u); // LayerCount
	WriteU32(OutBytes, 36, KTileRecordBytes);
	WriteU32(OutBytes, 40, KHeaderBytes);
	WriteU32(OutBytes, 44, 0u);
	WriteU64(OutBytes, 48, static_cast<std::uint64_t>(TileCount) * KTileBytes);
	WriteU64(OutBytes, 56, 0u);

	std::vector<std::uint8_t> Interior(static_cast<std::size_t>(KRequiredPageSize) * KRequiredPageSize * 4u,
		0u);

	std::uint32_t RecordIndex = 0;
	std::uint64_t PayloadOffset = DirectoryEnd;
	for (std::uint32_t Mip = 0; Mip < MipCount; ++Mip)
	{
		std::uint32_t MipWidth  = 0;
		std::uint32_t MipHeight = 0;
		GetMipPageCounts(PageCountX, PageCountY, Mip, MipWidth, MipHeight);

		for (std::uint32_t PageY = 0; PageY < MipHeight; ++PageY)
		{
			for (std::uint32_t PageX = 0; PageX < MipWidth; ++PageX)
			{
				std::fill(Interior.begin(), Interior.end(), std::uint8_t{ 0 });
				if (!Generator(Mip, PageX, PageY, std::span<std::uint8_t>(Interior)))
				{
					OutBytes.clear();
					return false;
				}

				// The directory record.
				const std::size_t Record = static_cast<std::size_t>(KHeaderBytes)
					+ static_cast<std::size_t>(RecordIndex) * KTileRecordBytes;
				WriteU32(OutBytes, Record + 0u, Mip);
				WriteU32(OutBytes, Record + 4u, PageX);
				WriteU32(OutBytes, Record + 8u, PageY);
				WriteU32(OutBytes, Record + 12u, 0u);
				WriteU64(OutBytes, Record + 16u, PayloadOffset);
				WriteU64(OutBytes, Record + 24u, KTileBytes);

				// The payload: expand the 128x128 interior into the 136x136 bordered tile.
				auto* const Tile = reinterpret_cast<std::uint8_t*>(OutBytes.data()
					+ static_cast<std::size_t>(PayloadOffset));
				for (std::uint32_t Ty = 0; Ty < KTileEdge; ++Ty)
				{
					for (std::uint32_t Tx = 0; Tx < KTileEdge; ++Tx)
					{
						std::int32_t SourceX = static_cast<std::int32_t>(Tx) - static_cast<std::int32_t>(KRequiredBorder);
						std::int32_t SourceY = static_cast<std::int32_t>(Ty) - static_cast<std::int32_t>(KRequiredBorder);
						std::uint32_t SampleX = 0;
						std::uint32_t SampleY = 0;
						if (BorderMode == EVirtualTextureBorderMode::Wrap)
						{
							const auto Wrap = [](std::int32_t Value, std::uint32_t Edge)
							{
								const std::int32_t Modulo = static_cast<std::int32_t>(Edge);
								std::int32_t Result = Value % Modulo;
								return static_cast<std::uint32_t>((Result < 0) ? (Result + Modulo) : Result);
							};
							SampleX = Wrap(SourceX, KRequiredPageSize);
							SampleY = Wrap(SourceY, KRequiredPageSize);
						}
						else
						{
							SampleX = static_cast<std::uint32_t>((std::clamp)(SourceX, 0,
								static_cast<std::int32_t>(KRequiredPageSize) - 1));
							SampleY = static_cast<std::uint32_t>((std::clamp)(SourceY, 0,
								static_cast<std::int32_t>(KRequiredPageSize) - 1));
						}

						const std::size_t Source =
							(static_cast<std::size_t>(SampleY) * KRequiredPageSize + SampleX) * 4u;
						const std::size_t Destination =
							(static_cast<std::size_t>(Ty) * KTileEdge + Tx) * 4u;
						Tile[Destination + 0u] = Interior[Source + 0u];
						Tile[Destination + 1u] = Interior[Source + 1u];
						Tile[Destination + 2u] = Interior[Source + 2u];
						Tile[Destination + 3u] = Interior[Source + 3u];
					}
				}

				PayloadOffset += KTileBytes;
				++RecordIndex;
			}
		}
	}

	if (RecordIndex != TileCount || PayloadOffset != TotalBytes)
	{
		OutBytes.clear();
		return false;
	}
	return true;
}

// ── The parser (runtime side) ─────────────────────────────────────────────────────────────

/// @brief Parses (and fully validates) a `.mvtex` header plus its tile directory.
///
/// This is the ONLY entry point the streamer needs before it can address a single page: after it returns
/// `true` with a directory, `Tiles` is a verified list whose every record is in range and non-overlapping,
/// so `ReadFileRange(path, Tile.FileOffset, Tile.ByteSize, Bytes)` can never be fed a hostile offset.
///
/// Two modes, so a streamer can do the natural "64 bytes, then the directory" two-read open:
///   - **header-only** (the span is SHORTER than `KHeaderBytes + TileCount * KTileRecordBytes`): the
///     header fields are validated (magic / version / page geometry / mip chain / tile count / payload
///     size) and `Tiles` is left EMPTY. `OutHeader.TileCount` still tells the caller how many records to
///     read next, which is the whole protocol.
///   - **full** (the span contains the header AND the whole directory): every record is validated too.
///
/// @param Bytes         The archive's leading bytes: at least the 64-byte header.
/// @param OutHeader     Cleared first; filled only on success (a rejected archive leaves it EMPTY even
///                      when the failure was detected in the directory rather than in the header).
/// @param ArchiveBytes  Total size of the archive on disk. `0` means "unknown / `Bytes` is all there is".
///                      Pass the real file size whenever it is known (every VFS backend reports it): it is
///                      what lets a directory-only window still detect a TRUNCATED payload.
/// @return `false` for a wrong magic / version / page geometry, a mip chain that does not reach one page,
///         a tile count that disagrees with the chain, a truncated directory, or (in full mode) a record
///         out of range, out of order, duplicated or missing.
[[nodiscard]] inline bool DecodeVirtualTextureHeader(std::span<const std::byte> Bytes,
	FVirtualTextureFileHeader& OutHeader, std::uint64_t ArchiveBytes = 0)
{
	OutHeader = FVirtualTextureFileHeader{};
	if (Bytes.size() < KHeaderBytes)
	{
		return false;
	}
	if (ReadU32(Bytes.data(), 0) != KMagic || ReadU32(Bytes.data(), 4) != KVersion)
	{
		return false;
	}

	const std::uint32_t VirtualWidth  = ReadU32(Bytes.data(), 8);
	const std::uint32_t VirtualHeight = ReadU32(Bytes.data(), 12);
	const std::uint32_t PageSize      = ReadU32(Bytes.data(), 16);
	const std::uint32_t Border        = ReadU32(Bytes.data(), 20);
	const std::uint32_t MipCount      = ReadU32(Bytes.data(), 24);
	const std::uint32_t TileCount     = ReadU32(Bytes.data(), 28);
	const std::uint32_t LayerCount    = ReadU32(Bytes.data(), 32);
	const std::uint32_t RecordBytes   = ReadU32(Bytes.data(), 36);
	const std::uint32_t HeaderBytes   = ReadU32(Bytes.data(), 40);
	const std::uint32_t Reserved0     = ReadU32(Bytes.data(), 44);
	const std::uint64_t PayloadBytes  = ReadU64(Bytes.data(), 48);
	const std::uint64_t Reserved1     = ReadU64(Bytes.data(), 56);

	if (PageSize != KRequiredPageSize || Border != KRequiredBorder || RecordBytes != KTileRecordBytes
		|| HeaderBytes != KHeaderBytes || Reserved0 != 0u || Reserved1 != 0u)
	{
		return false;
	}
	if (VirtualWidth < KRequiredPageSize || VirtualHeight < KRequiredPageSize
		|| VirtualWidth > KMaxVirtualEdge || VirtualHeight > KMaxVirtualEdge
		|| (VirtualWidth % KRequiredPageSize) != 0u || (VirtualHeight % KRequiredPageSize) != 0u)
	{
		return false;
	}
	if (LayerCount != 1u || TileCount == 0u || TileCount > KMaxTileCount)
	{
		return false;
	}

	const std::uint32_t PageCountX = VirtualWidth / KRequiredPageSize;
	const std::uint32_t PageCountY = VirtualHeight / KRequiredPageSize;
	if (MipCount != ComputeMipCount(PageCountX, PageCountY))
	{
		return false; // a chain that does not reach one page is not a streamable virtual texture
	}
	if (TileCount != ComputeTileCount(PageCountX, PageCountY, MipCount))
	{
		return false; // a hole in the directory would be an unaddressable page
	}

	constexpr std::uint64_t KTileEdge  = static_cast<std::uint64_t>(KRequiredPageSize) + 2u * KRequiredBorder;
	constexpr std::uint64_t KTileBytes = KTileEdge * KTileEdge * 4ull;
	if (PayloadBytes != static_cast<std::uint64_t>(TileCount) * KTileBytes)
	{
		return false;
	}

	const std::uint64_t DirectoryEnd =
		static_cast<std::uint64_t>(KHeaderBytes) + static_cast<std::uint64_t>(TileCount) * KTileRecordBytes;
	const std::uint64_t TotalBytes = DirectoryEnd + PayloadBytes;

	// HEADER-ONLY mode: the span holds the 64-byte header but not the directory. That is the FIRST of the
	// two reads a streamer makes (they cannot know how many records to ask for until they have parsed the
	// header), so it is a supported mode rather than a failure — `TileCount` is exactly how many records
	// the second read must fetch. Everything the header alone can prove has already been checked above.
	const bool bHeaderOnly = Bytes.size() < static_cast<std::size_t>(DirectoryEnd);

	// Truncation: a KNOWN file size is authoritative. Without one, a span that contains the directory
	// claims to be the whole archive, so it must also contain the payload.
	if (ArchiveBytes != 0u)
	{
		if (ArchiveBytes < TotalBytes)
		{
			return false;
		}
	}
	else if (!bHeaderOnly && static_cast<std::uint64_t>(Bytes.size()) < TotalBytes)
	{
		return false;
	}

	// Parsed into a LOCAL and published at the very end, so a rejected archive always leaves the caller's
	// header EMPTY instead of half-filled (a consumer that ignored the return value can never mistake a
	// rejected directory for a valid one).
	FVirtualTextureFileHeader Parsed;
	Parsed.Version       = KVersion;
	Parsed.VirtualWidth  = VirtualWidth;
	Parsed.VirtualHeight = VirtualHeight;
	Parsed.PageSize      = PageSize;
	Parsed.Border        = Border;
	Parsed.MipCount      = MipCount;
	Parsed.TileCount     = TileCount;
	Parsed.LayerCount    = LayerCount;
	Parsed.PageCountX    = PageCountX;
	Parsed.PageCountY    = PageCountY;
	Parsed.PayloadBytes  = PayloadBytes;

	if (bHeaderOnly)
	{
		OutHeader = std::move(Parsed);
		return true;
	}

	Parsed.Tiles.reserve(TileCount);

	// One byte per (mip, page) cell of the WHOLE chain — the completeness proof, not just a range check.
	std::vector<std::uint8_t> Coverage(static_cast<std::size_t>(TileCount), std::uint8_t{ 0 });

	// The directory index of a page, so a duplicate / missing page is detectable without a hash map: the
	// builder emits mips coarse-to-fine, pages (0,0)..(W-1,H-1), so a legal record's slot is computable.
	const auto PageSlot = [PageCountX, PageCountY](std::uint32_t Mip, std::uint32_t PageX,
		std::uint32_t PageY) -> std::uint32_t
	{
		std::uint32_t Offset = 0;
		for (std::uint32_t Level = 0; Level < Mip; ++Level)
		{
			std::uint32_t LevelX = 0;
			std::uint32_t LevelY = 0;
			GetMipPageCounts(PageCountX, PageCountY, Level, LevelX, LevelY);
			Offset += LevelX * LevelY;
		}
		std::uint32_t LevelX = 0;
		std::uint32_t LevelY = 0;
		GetMipPageCounts(PageCountX, PageCountY, Mip, LevelX, LevelY);
		if (PageX >= LevelX || PageY >= LevelY)
		{
			return 0xFFFFFFFFu;
		}
		return Offset + PageY * LevelX + PageX;
	};

	std::uint64_t ExpectedOffset = DirectoryEnd;
	for (std::uint32_t Index = 0; Index < TileCount; ++Index)
	{
		const std::size_t Record = static_cast<std::size_t>(KHeaderBytes)
			+ static_cast<std::size_t>(Index) * KTileRecordBytes;
		const std::uint32_t Mip          = ReadU32(Bytes.data(), Record + 0u);
		const std::uint32_t PageX        = ReadU32(Bytes.data(), Record + 4u);
		const std::uint32_t PageY        = ReadU32(Bytes.data(), Record + 8u);
		const std::uint32_t RecordReserved = ReadU32(Bytes.data(), Record + 12u);
		const std::uint64_t FileOffset   = ReadU64(Bytes.data(), Record + 16u);
		const std::uint64_t ByteSize     = ReadU64(Bytes.data(), Record + 24u);

		if (Mip >= MipCount || RecordReserved != 0u || ByteSize != KTileBytes)
		{
			return false;
		}
		const std::uint32_t Slot = PageSlot(Mip, PageX, PageY);
		if (Slot == 0xFFFFFFFFu || Coverage[Slot] != 0u)
		{
			return false; // an out-of-range or duplicated page
		}
		Coverage[Slot] = 1u;
		// Tiles are stored in directory order with no gap and no overlap: one `ReadFileRange` per page,
		// and a corrupted offset can never make two pages alias the same bytes.
		if (FileOffset != ExpectedOffset || FileOffset + ByteSize > TotalBytes)
		{
			return false;
		}
		ExpectedOffset += ByteSize;

		FVirtualTextureTile Tile{};
		Tile.Mip        = Mip;
		Tile.PageX      = PageX;
		Tile.PageY      = PageY;
		Tile.FileOffset = FileOffset;
		Tile.ByteSize   = ByteSize;
		Parsed.Tiles.push_back(Tile);
	}

	if (ExpectedOffset != TotalBytes)
	{
		return false;
	}
	for (const std::uint8_t Covered : Coverage)
	{
		if (Covered == 0u)
		{
			return false;
		}
	}
	OutHeader = std::move(Parsed);
	return true;
}

/// @brief Finds the tile of one virtual page (`nullptr` when that page is not in the directory).
[[nodiscard]] inline const FVirtualTextureTile* FindTile(const FVirtualTextureFileHeader& Header,
	std::uint32_t Mip, std::uint32_t PageX, std::uint32_t PageY) noexcept
{
	for (const FVirtualTextureTile& Tile : Header.Tiles)
	{
		if (Tile.Mip == Mip && Tile.PageX == PageX && Tile.PageY == PageY)
		{
			return &Tile;
		}
	}
	return nullptr;
}

} // namespace Maho::VirtualTextureCodec
