/// @file
/// @brief UE `IoStore`-style BLOCK-COMPRESSED asset pack container (`.mpack`): the fixed header
///        (`FAssetPackHeader`), the guid-sorted table of contents (`FAssetPackTocEntry`), the per-block
///        descriptor with its integrity hashes (`FAssetPackChunkDesc`), the self-contained deterministic
///        `FastLz` block codec, the packer (`FAssetPackWriter`) and the read-only random-access reader
///        (`FAssetPackReader`).
///
/// Why a pack container at all (the M88 debt this closes):
///   - **One open per THOUSAND assets, not one per asset.** A `.masset` content root costs one
///     `open/read/close` per asset at scan time and one full-file read per load. A `.mpack` is a SINGLE
///     file: `MountPackContainer` parses 72 bytes + a TOC once, and every later load is a binary search
///     plus a `memcpy` out of the resident image. That is the difference between a streaming loader that
///     scales to a shipped game and one that does not.
///   - **Identity-addressed, not path-addressed.** The TOC is SORTED BY `FAssetGuid`, so
///     `FAssetPackReader::FindEntry` is a `std::lower_bound` (O(log N)); a container of ten thousand
///     assets needs fourteen comparisons, and the answer does not depend on where the asset sits.
///   - **Block compression with per-block integrity.** Payloads are split into 2^N-byte blocks
///     (default `2^16` = 64 KiB, exactly UE's `IoChunkEncoding` block granularity). Every block records
///     its stored size, its decoded size and its compression type, so a random read decompresses ONLY
///     the blocks it touches instead of the whole asset. Each block carries a CRC-32 of its DECODED
///     bytes and an FNV-1a 64 of its STORED bytes: the first catches a codec bug, the second catches
///     on-disk tampering before a single byte is trusted.
///   - **Deterministic to the byte.** `FAssetPackWriter::Build` sorts by guid, compresses blocks in
///     index order with a fixed hash function and a fixed table size, and NEVER depends on the insertion
///     order, on wall-clock time or on a thread count -- so two runs produce `memcmp`-identical images.
///     That property is what makes a shipped container diffable, cacheable and reproducible.
///   - **Zero third-party dependency.** No zlib / zstd / lz4 / oodle: the `FastLz` codec below is
///     self-contained LZ77 (an LZ4-compatible block layout: `token | literals | u16 offset | match`)
///     with a greedy hash-chain matcher over the last 64 KiB window. It is a PURE function of the bytes.
///
/// Binary layout (little endian, every field in this exact order):
/// @code
/// offset 0   Magic[4]          = "MPAK"
/// offset 4   Version (u32)     = 1
/// offset 8   BlockSizeExponent (u32)   (16 == 64 KiB)
/// offset 12  EntryCount (u32)
/// offset 16  ChunkCount (u32)
/// offset 20  Reserved (u32)    = 0
/// offset 24  TocOffset (u64)          == 72
/// offset 32  ChunkTableOffset (u64)
/// offset 40  DataOffset (u64)
/// offset 48  TotalRawBytes (u64)       (sum of every payload's decoded size)
/// offset 56  TotalEncodedBytes (u64)   (sum of every block's stored size)
/// offset 64  TocFnv1a64 (u64)          (FNV-1a 64 over the TOC region -- the index is self-checking)
/// offset 72  HeaderFnv1a64 (u64)       (FNV-1a 64 over bytes [0, 72))
/// offset 80  TOC               EntryCount x FAssetPackTocEntry   (ascending by Guid)
/// ...        Chunk table       ChunkCount x FAssetPackChunkDesc
/// ...        Data              the encoded blocks, back to back
/// @endcode
///
/// `FAssetPackTocEntry` layout: `Guid (u64 High, u64 Low)` / `TypeNameLen (u32) + TypeName` /
/// `FirstChunk (u32)` / `ChunkCount (u32)` / `RawBytes (u64)` / `EncodedBytes (u64)` /
/// `DepCount (u32) + DepCount x Guid`.
///
/// `FAssetPackChunkDesc` layout (32 bytes): `DataOffset (u64)` / `EncodedBytes (u32)` / `RawBytes (u32)` /
/// `RawCrc32 (u32)` / `CompressionType (u8)` / `Reserved (u8 x3)` / `EncodedFnv1a64 (u64)`.
///
/// @note This header is PURE MECHANISM (Core + the C++ standard library only). It knows nothing about
///       textures, meshes, codecs or the asset registry: a payload is an opaque byte run identified by a
///       guid and a type NAME, which is exactly what `Asset.dll` needs to hand it to
///       `TAssetCodec<TAsset>::Decode`.
/// @warning `FAssetPackReader::Open` keeps a NON-OWNING view of the image. The buffer passed to it must
///          outlive the reader AND must not be moved or reallocated in the meantime (this is why
///          `Asset.dll` keeps each mounted image in a `shared_ptr<const std::vector<std::byte>>` that is
///          built once and never touched again).
#pragma once

#include <Asset/AssetContainer.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Container constants and value types
// ═════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The 4-byte `"MPAK"` magic at offset 0 of every `.mpack` image.
inline constexpr std::array<std::byte, 4> KAssetPackMagic = { std::byte{ 'M' }, std::byte{ 'P' },
	std::byte{ 'A' }, std::byte{ 'K' } };

/// @brief The `.mpack` container version this build writes and the only one it reads.
inline constexpr std::uint32_t KAssetPackVersion = 1;

/// @brief Byte size of the fixed header (`Magic` .. `HeaderFnv1a64` inclusive).
/// @note 外部格式/external byte format: the `.mpack` header as WRITTEN (magic + ten fields), not a struct's `sizeof`.
inline constexpr std::uint32_t KAssetPackHeaderBytes = 80;

/// @brief How many leading header bytes the `HeaderFnv1a64` field hashes (`Magic` .. `TocFnv1a64`).
/// @note 外部格式/external byte format: a byte RANGE inside the `.mpack` file header that the FNV-1a covers.
inline constexpr std::uint32_t KAssetPackHashedHeaderBytes = 72;

/// @brief Byte size of one serialized `FAssetPackChunkDesc`.
/// @note 外部格式/external byte format: one `.mpack` chunk descriptor ON DISK (struct padding never reaches it).
inline constexpr std::uint32_t KAssetPackChunkDescBytes = 32;

/// @brief Default block granularity exponent: `2^16` == 64 KiB (the same granularity UE `IoStore` uses).
inline constexpr std::uint32_t KAssetPackDefaultBlockSizeExponent = 16;

/// @brief Smallest accepted block granularity exponent (`2^12` == 4 KiB).
inline constexpr std::uint32_t KAssetPackMinBlockSizeExponent = 12;

/// @brief Largest accepted block granularity exponent (`2^20` == 1 MiB).
inline constexpr std::uint32_t KAssetPackMaxBlockSizeExponent = 20;

/// @brief How one `FAssetPackChunkDesc`'s payload is stored.
enum class EAssetPackCompressionType : std::uint8_t
{
	None   = 0, ///< the block is stored verbatim (incompressible, or smaller than the codec's overhead)
	FastLz = 1, ///< LZ77 / LZ4-block-layout compressed by this header's own deterministic codec
};

/// @brief The `.mpack` fixed header: geometry, table offsets and the whole-container byte totals.
///
/// Every offset is ABSOLUTE from the first byte of the image, which is what lets a mounted container be
/// read straight out of its resident buffer (or, for a future streaming mount, straight out of a file
/// handle) with no rebasing arithmetic.
struct FAssetPackHeader
{
	std::uint32_t Version            = KAssetPackVersion;
	std::uint32_t BlockSizeExponent  = KAssetPackDefaultBlockSizeExponent;
	std::uint32_t EntryCount         = 0;
	std::uint32_t ChunkCount         = 0;
	std::uint64_t TocOffset          = KAssetPackHeaderBytes;
	std::uint64_t ChunkTableOffset   = 0;
	std::uint64_t DataOffset         = 0;
	std::uint64_t TotalRawBytes      = 0; ///< sum of every payload's DECODED size
	std::uint64_t TotalEncodedBytes  = 0; ///< sum of every block's STORED size (the on-disk payload cost)
	std::uint64_t TocFnv1a64         = 0; ///< FNV-1a 64 of the TOC region (a tampered index is rejected)

	/// @brief `2^BlockSizeExponent`: how many raw bytes one block holds.
	[[nodiscard]] constexpr std::uint32_t GetBlockSize() const noexcept
	{
		return (BlockSizeExponent < 32u) ? (1u << BlockSizeExponent) : 0u;
	}
};

/// @brief One asset's entry in the guid-sorted table of contents.
struct FAssetPackTocEntry
{
	FAssetGuid              Guid{};        ///< the stable identity this entry answers for
	std::string             TypeName;      ///< the asset type NAME (`TAssetCodec<TAsset>::KTypeName`)
	std::uint32_t           FirstChunk = 0; ///< index of this asset's first block in the chunk table
	std::uint32_t           ChunkCount = 0; ///< how many blocks carry this asset's payload
	std::uint64_t           RawBytes   = 0; ///< the payload's decoded size (the concatenation of its blocks)
	std::uint64_t           EncodedBytes = 0; ///< what those blocks actually cost in the image
	std::vector<FAssetGuid> Dependencies;  ///< the `.masset`-style dependency edges (streaming closure)
};

/// @brief One block's location + integrity metadata inside the image.
struct FAssetPackChunkDesc
{
	std::uint64_t             DataOffset     = 0; ///< absolute offset of the STORED bytes
	std::uint32_t             EncodedBytes   = 0; ///< stored size (compressed when `CompressionType != None`)
	std::uint32_t             RawBytes       = 0; ///< decoded size this block must produce
	std::uint32_t             RawCrc32       = 0; ///< CRC-32 (IEEE 802.3) of the DECODED bytes
	std::uint64_t             EncodedFnv1a64 = 0; ///< FNV-1a 64 of the STORED bytes (tamper detection)
	EAssetPackCompressionType CompressionType = EAssetPackCompressionType::None;
};

/// @brief `true` when `Bytes` starts with the `.mpack` magic (no size assumption beyond 4 bytes).
[[nodiscard]] inline bool IsAssetPackImage(std::span<const std::byte> Bytes) noexcept
{
	return Bytes.size() >= KAssetPackMagic.size()
		&& std::equal(KAssetPackMagic.begin(), KAssetPackMagic.end(), Bytes.begin());
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Deterministic block codec + integrity hashes (`AssetPackDetail`)
// ═════════════════════════════════════════════════════════════════════════════════════════════════

namespace AssetPackDetail
{

/// @brief `true` for a block granularity exponent a reader accepts.
[[nodiscard]] constexpr bool IsValidBlockSizeExponent(std::uint32_t Exponent) noexcept
{
	return Exponent >= KAssetPackMinBlockSizeExponent && Exponent <= KAssetPackMaxBlockSizeExponent;
}

/// @brief The compile-time CRC-32 (IEEE 802.3, reflected polynomial `0xEDB88320`) lookup table.
[[nodiscard]] constexpr std::array<std::uint32_t, 256> MakeCrc32Table() noexcept
{
	std::array<std::uint32_t, 256> Table{};
	for (std::uint32_t Index = 0; Index < 256u; ++Index)
	{
		std::uint32_t Value = Index;
		for (int Bit = 0; Bit < 8; ++Bit)
		{
			Value = ((Value & 1u) != 0u) ? ((Value >> 1) ^ 0xEDB88320u) : (Value >> 1);
		}
		Table[Index] = Value;
	}
	return Table;
}

/// @brief The one CRC table every translation unit shares.
inline constexpr std::array<std::uint32_t, 256> KCrc32Table = MakeCrc32Table();

/// @brief CRC-32 (IEEE 802.3) of a byte run -- the DECODED payload's integrity hash.
[[nodiscard]] inline std::uint32_t Crc32(std::span<const std::byte> Bytes) noexcept
{
	std::uint32_t Crc = 0xFFFFFFFFu;
	for (const std::byte Byte : Bytes)
	{
		const std::uint32_t Index = (Crc ^ static_cast<std::uint32_t>(static_cast<std::uint8_t>(Byte))) & 0xFFu;
		Crc = KCrc32Table[Index] ^ (Crc >> 8);
	}
	return Crc ^ 0xFFFFFFFFu;
}

/// @brief FNV-1a 64-bit over a byte run -- the STORED (on-disk) payload's tamper hash.
[[nodiscard]] inline std::uint64_t Fnv1a64Bytes(std::span<const std::byte> Bytes) noexcept
{
	std::uint64_t Hash = 14695981039346656037ull;
	for (const std::byte Byte : Bytes)
	{
		Hash ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(Byte));
		Hash *= 1099511628211ull;
	}
	return Hash;
}

/// @brief The smallest run the matcher will encode as a match.
inline constexpr std::size_t KFastLzMinMatch = 4;

/// @brief The largest back-reference the 16-bit offset field can spell.
inline constexpr std::size_t KFastLzMaxOffset = 65535;

/// @brief `log2` of the matcher's hash table (8192 slots == 32 KiB of stack, zero heap pressure).
inline constexpr std::size_t KFastLzHashBits = 13;

/// @brief The matcher's hash table size.
inline constexpr std::size_t KFastLzHashSize = std::size_t{ 1 } << KFastLzHashBits;

/// @brief The "no candidate yet" marker of a hash slot.
inline constexpr std::uint32_t KFastLzEmptySlot = 0xFFFFFFFFu;

/// @brief Reads 4 little-endian bytes as a word (explicit shifts: the image is byte-order independent).
[[nodiscard]] inline std::uint32_t ReadLittleU32(const std::byte* Data) noexcept
{
	return static_cast<std::uint32_t>(static_cast<std::uint8_t>(Data[0]))
		| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Data[1])) << 8)
		| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Data[2])) << 16)
		| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Data[3])) << 24);
}

/// @brief The matcher's hash: multiply-shift over a 4-byte window (fixed, so encoding is deterministic).
[[nodiscard]] inline std::uint32_t FastLzHash(const std::byte* Data) noexcept
{
	return (ReadLittleU32(Data) * 2654435761u) >> (32u - static_cast<std::uint32_t>(KFastLzHashBits));
}

/// @brief Appends the extra bytes of a length field whose nibble was saturated at 15.
/// @param Remainder The length MINUS 15 (the part the nibble could not express).
inline void FastLzAppendLength(std::vector<std::byte>& OutBytes, std::size_t Remainder)
{
	while (Remainder >= 255u)
	{
		OutBytes.push_back(std::byte{ 255 });
		Remainder -= 255u;
	}
	OutBytes.push_back(static_cast<std::byte>(Remainder));
}

/// @brief Reads the extra bytes of a length field whose nibble was saturated at 15.
/// @param InOutLength In: 15 (the saturated nibble). Out: the full length.
[[nodiscard]] inline bool FastLzReadLength(std::span<const std::byte> Source, std::size_t& Cursor,
	std::size_t& InOutLength) noexcept
{
	for (;;)
	{
		if (Cursor >= Source.size())
		{
			return false;
		}
		const std::size_t Extra = static_cast<std::size_t>(static_cast<std::uint8_t>(Source[Cursor]));
		++Cursor;
		InOutLength += Extra;
		if (Extra != 255u)
		{
			return true;
		}
	}
}

/// @brief Compresses `Source` into the FastLz block format.
///
/// Format (an LZ4-compatible block layout, every field little endian):
/// @code
/// sequence := token(u8) [literalLenExt...] literals(u8 x literalLen) [u16 offset; matchLenExt...]
/// token    := (literalLen nibble << 4) | (matchLen - 4 nibble)   -- 15 means "extended"
/// @endcode
/// The LAST sequence carries literals only (its offset field is absent), which is exactly how the
/// decoder knows the stream ended: after copying the final literals the input is exhausted.
///
/// Greedy matching over a 8192-slot hash table, window capped at the format's 64 KiB offset field.
/// It is a PURE function of `Source`: same bytes in, same bytes out, on every platform and every run.
/// @return `false` when the input is too small / too large to be worth encoding. A caller MUST then
///         store the block as `EAssetPackCompressionType::None` (the packer's automatic fallback).
[[nodiscard]] inline bool FastLzCompress(std::span<const std::byte> Source, std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();
	if (Source.size() < KFastLzMinMatch + 1u || Source.size() > 0xFFFFFFFFull)
	{
		return false;
	}

	std::array<std::uint32_t, KFastLzHashSize> Table;
	Table.fill(KFastLzEmptySlot);

	const std::size_t Size   = Source.size();
	std::size_t       Anchor = 0;
	std::size_t       Cursor = 0;

	while (Cursor + KFastLzMinMatch <= Size)
	{
		const std::uint32_t Hash      = FastLzHash(Source.data() + Cursor);
		const std::uint32_t Candidate = Table[Hash];
		Table[Hash]                   = static_cast<std::uint32_t>(Cursor);

		std::size_t MatchLength = 0;
		std::size_t Offset      = 0;
		if (Candidate != KFastLzEmptySlot)
		{
			const std::size_t Reference = static_cast<std::size_t>(Candidate);
			if (Cursor > Reference)
			{
				const std::size_t Distance = Cursor - Reference;
				if (Distance <= KFastLzMaxOffset
					&& std::memcmp(Source.data() + Reference, Source.data() + Cursor, KFastLzMinMatch) == 0)
				{
					MatchLength = KFastLzMinMatch;
					while (Cursor + MatchLength < Size
						&& Source[Reference + MatchLength] == Source[Cursor + MatchLength])
					{
						++MatchLength;
					}
					Offset = Distance;
				}
			}
		}

		if (MatchLength < KFastLzMinMatch)
		{
			++Cursor;
			continue;
		}

		// One sequence: the literal run since the last match, then the match's offset and length.
		const std::size_t LiteralLength = Cursor - Anchor;
		const std::size_t MatchCode     = MatchLength - KFastLzMinMatch;
		const std::size_t LiteralNibble = (LiteralLength < 15u) ? LiteralLength : 15u;
		const std::size_t MatchNibble   = (MatchCode < 15u) ? MatchCode : 15u;
		OutBytes.push_back(static_cast<std::byte>((LiteralNibble << 4) | MatchNibble));
		if (LiteralNibble == 15u)
		{
			FastLzAppendLength(OutBytes, LiteralLength - 15u);
		}
		OutBytes.insert(OutBytes.end(), Source.begin() + static_cast<std::ptrdiff_t>(Anchor),
			Source.begin() + static_cast<std::ptrdiff_t>(Cursor));
		OutBytes.push_back(static_cast<std::byte>(Offset & 0xFFu));
		OutBytes.push_back(static_cast<std::byte>((Offset >> 8) & 0xFFu));
		if (MatchNibble == 15u)
		{
			FastLzAppendLength(OutBytes, MatchCode - 15u);
		}

		// Keep the table fresh across the run we just consumed: every skipped position becomes a
		// candidate for the next match, which is what makes structured payloads (grids, index runs)
		// compress far better than a matcher that only probes every 4th position.
		for (std::size_t Skipped = 1; Skipped < MatchLength && Cursor + Skipped + KFastLzMinMatch <= Size;
			++Skipped)
		{
			Table[FastLzHash(Source.data() + Cursor + Skipped)] =
				static_cast<std::uint32_t>(Cursor + Skipped);
		}

		Cursor += MatchLength;
		Anchor = Cursor;
	}

	// The mandatory terminating sequence: the trailing literals (possibly none) with no offset field.
	const std::size_t Tail         = Size - Anchor;
	const std::size_t TailNibble   = (Tail < 15u) ? Tail : 15u;
	OutBytes.push_back(static_cast<std::byte>(TailNibble << 4));
	if (TailNibble == 15u)
	{
		FastLzAppendLength(OutBytes, Tail - 15u);
	}
	OutBytes.insert(OutBytes.end(), Source.begin() + static_cast<std::ptrdiff_t>(Anchor), Source.end());
	return !OutBytes.empty();
}

/// @brief Decompresses a FastLz block into exactly `ExpectedRawBytes` bytes.
///
/// Every read is bounds checked against BOTH the input view and the declared output size, so a
/// TAMPERED or truncated block fails here instead of reading out of bounds -- the hard requirement
/// behind "a corrupted pack is rejected, never silently decoded into garbage".
/// @return `false` for any malformed sequence, or when the output does not fill `ExpectedRawBytes`.
[[nodiscard]] inline bool FastLzDecompress(std::span<const std::byte> Source, std::size_t ExpectedRawBytes,
	std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();
	OutBytes.reserve(ExpectedRawBytes);

	std::size_t Cursor = 0;
	while (Cursor < Source.size())
	{
		const std::uint8_t Token =
			static_cast<std::uint8_t>(Source[Cursor]);
		++Cursor;

		std::size_t LiteralLength = static_cast<std::size_t>(Token >> 4);
		const std::size_t MatchCode = static_cast<std::size_t>(Token & 0x0Fu);

		if (LiteralLength == 15u && !FastLzReadLength(Source, Cursor, LiteralLength))
		{
			OutBytes.clear();
			return false;
		}

		if (LiteralLength > 0u)
		{
			if (Cursor + LiteralLength > Source.size())
			{
				OutBytes.clear();
				return false;
			}
			if (OutBytes.size() + LiteralLength > ExpectedRawBytes)
			{
				OutBytes.clear();
				return false;
			}
			const std::span<const std::byte> Literals = Source.subspan(Cursor, LiteralLength);
			OutBytes.insert(OutBytes.end(), Literals.begin(), Literals.end());
			Cursor += LiteralLength;
		}

		if (Cursor >= Source.size())
		{
			break; // the terminating literals-only sequence
		}

		if (Cursor + 2u > Source.size())
		{
			OutBytes.clear();
			return false;
		}
		const std::size_t Offset =
			static_cast<std::size_t>(static_cast<std::uint8_t>(Source[Cursor]))
			| (static_cast<std::size_t>(static_cast<std::uint8_t>(Source[Cursor + 1u])) << 8);
		Cursor += 2u;

		if (Offset == 0u || Offset > OutBytes.size())
		{
			OutBytes.clear();
			return false;
		}

		std::size_t MatchLength = MatchCode + KFastLzMinMatch;
		if (MatchCode == 15u)
		{
			std::size_t Extra = 0;
			if (!FastLzReadLength(Source, Cursor, Extra))
			{
				OutBytes.clear();
				return false;
			}
			MatchLength += Extra;
		}
		if (OutBytes.size() + MatchLength > ExpectedRawBytes)
		{
			OutBytes.clear();
			return false;
		}

		// Byte-wise copy: an OVERLAPPING match (offset < length) is legal LZ77 and must replicate the
		// run it is reading, which `memcpy` would corrupt and which a vector `insert` cannot express.
		const std::size_t From = OutBytes.size() - Offset;
		for (std::size_t Index = 0; Index < MatchLength; ++Index)
		{
			const std::byte Byte = OutBytes[From + Index];
			OutBytes.push_back(Byte);
		}
	}

	if (OutBytes.size() != ExpectedRawBytes)
	{
		OutBytes.clear();
		return false;
	}
	return true;
}

/// @brief Serializes one TOC entry (little endian, length-prefixed type name and dependency list).
inline void AppendTocEntry(std::vector<std::byte>& OutBytes, const FAssetPackTocEntry& Entry)
{
	AssetContainerDetail::AppendGuid(OutBytes, Entry.Guid);
	AssetContainerDetail::AppendString(OutBytes, Entry.TypeName);
	AssetContainerDetail::AppendU32(OutBytes, Entry.FirstChunk);
	AssetContainerDetail::AppendU32(OutBytes, Entry.ChunkCount);
	AssetContainerDetail::AppendU64(OutBytes, Entry.RawBytes);
	AssetContainerDetail::AppendU64(OutBytes, Entry.EncodedBytes);
	AssetContainerDetail::AppendU32(OutBytes, static_cast<std::uint32_t>(Entry.Dependencies.size()));
	for (const FAssetGuid& Dependency : Entry.Dependencies)
	{
		AssetContainerDetail::AppendGuid(OutBytes, Dependency);
	}
}

/// @brief Parses one TOC entry. `false` on any malformed / truncated field.
[[nodiscard]] inline bool ReadTocEntry(AssetContainerDetail::FByteReader& Reader,
	FAssetPackTocEntry& OutEntry)
{
	OutEntry = FAssetPackTocEntry{};
	if (!Reader.ReadGuid(OutEntry.Guid) || !Reader.ReadString(OutEntry.TypeName))
	{
		return false;
	}
	if (!Reader.ReadU32(OutEntry.FirstChunk) || !Reader.ReadU32(OutEntry.ChunkCount)
		|| !Reader.ReadU64(OutEntry.RawBytes) || !Reader.ReadU64(OutEntry.EncodedBytes))
	{
		return false;
	}

	std::uint32_t DependencyCount = 0;
	if (!Reader.ReadU32(DependencyCount) || DependencyCount > 4096u)
	{
		return false;
	}
	OutEntry.Dependencies.resize(DependencyCount);
	for (FAssetGuid& Dependency : OutEntry.Dependencies)
	{
		if (!Reader.ReadGuid(Dependency))
		{
			return false;
		}
	}
	return true;
}

/// @brief Serializes one block descriptor (exactly `KAssetPackChunkDescBytes` bytes).
inline void AppendChunkDesc(std::vector<std::byte>& OutBytes, const FAssetPackChunkDesc& Desc)
{
	AssetContainerDetail::AppendU64(OutBytes, Desc.DataOffset);
	AssetContainerDetail::AppendU32(OutBytes, Desc.EncodedBytes);
	AssetContainerDetail::AppendU32(OutBytes, Desc.RawBytes);
	AssetContainerDetail::AppendU32(OutBytes, Desc.RawCrc32);
	OutBytes.push_back(static_cast<std::byte>(Desc.CompressionType));
	OutBytes.push_back(std::byte{ 0 });
	OutBytes.push_back(std::byte{ 0 });
	OutBytes.push_back(std::byte{ 0 });
	AssetContainerDetail::AppendU64(OutBytes, Desc.EncodedFnv1a64);
}

/// @brief Parses one block descriptor. `false` on any malformed / truncated field.
[[nodiscard]] inline bool ReadChunkDesc(AssetContainerDetail::FByteReader& Reader,
	FAssetPackChunkDesc& OutDesc)
{
	OutDesc = FAssetPackChunkDesc{};
	if (!Reader.ReadU64(OutDesc.DataOffset) || !Reader.ReadU32(OutDesc.EncodedBytes)
		|| !Reader.ReadU32(OutDesc.RawBytes) || !Reader.ReadU32(OutDesc.RawCrc32))
	{
		return false;
	}

	// The type byte is stored in front of three reserved bytes; reading the word keeps the parser
	// alignment-agnostic and still compares the low byte against the enum's range.
	std::uint32_t CompressionWord = 0;
	if (!Reader.ReadU32(CompressionWord))
	{
		return false;
	}
	const std::uint32_t TypeValue = CompressionWord & 0xFFu;
	if (TypeValue > static_cast<std::uint32_t>(EAssetPackCompressionType::FastLz))
	{
		return false;
	}
	OutDesc.CompressionType = static_cast<EAssetPackCompressionType>(TypeValue);
	return Reader.ReadU64(OutDesc.EncodedFnv1a64);
}

/// @brief Serializes the fixed 80-byte header.
///
/// Two hashes: `TocFnv1a64` pins the variable-length index (a flipped type name or block range in the TOC
/// is caught before the index is trusted), and `HeaderFnv1a64` pins the 72 bytes above it.
inline void AppendPackHeader(std::vector<std::byte>& OutBytes, const FAssetPackHeader& Header)
{
	std::vector<std::byte> Fixed;
	Fixed.reserve(KAssetPackHeaderBytes);

	Fixed.insert(Fixed.end(), KAssetPackMagic.begin(), KAssetPackMagic.end());
	AssetContainerDetail::AppendU32(Fixed, KAssetPackVersion);
	AssetContainerDetail::AppendU32(Fixed, Header.BlockSizeExponent);
	AssetContainerDetail::AppendU32(Fixed, Header.EntryCount);
	AssetContainerDetail::AppendU32(Fixed, Header.ChunkCount);
	AssetContainerDetail::AppendU32(Fixed, 0u); // reserved (keeps every u64 field 8-byte aligned)
	AssetContainerDetail::AppendU64(Fixed, Header.TocOffset);
	AssetContainerDetail::AppendU64(Fixed, Header.ChunkTableOffset);
	AssetContainerDetail::AppendU64(Fixed, Header.DataOffset);
	AssetContainerDetail::AppendU64(Fixed, Header.TotalRawBytes);
	AssetContainerDetail::AppendU64(Fixed, Header.TotalEncodedBytes);
	AssetContainerDetail::AppendU64(Fixed, Header.TocFnv1a64);

	// `Fixed` is exactly `KAssetPackHashedHeaderBytes` long here: the hash covers every field above.
	AssetContainerDetail::AppendU64(Fixed, Fnv1a64Bytes(std::span<const std::byte>(Fixed.data(), Fixed.size())));
	OutBytes.insert(OutBytes.end(), Fixed.begin(), Fixed.end());
}

} // namespace AssetPackDetail

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// The packer
// ═════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds a `.mpack` image from an in-memory set of `(guid, type name, payload)` assets.
///
/// Contract:
///   - assets are added in ANY order and serialized in ascending guid order, so the resulting image
///     depends only on the SET of inputs (a byte-identical image for two runs -- `memcmp == 0`);
///   - a duplicate guid is rejected (`AddAsset` returns `false`) instead of silently shadowing, which
///     is what keeps the TOC a total order and the reader's binary search exact;
///   - every payload is split into `2^BlockSizeExponent` blocks and each block independently chooses
///     `FastLz` or `None` (the automatic incompressible fallback), so one noisy payload can never
///     inflate the container by a meaningful amount.
///
/// @code
/// Maho::FAssetPackWriter Writer;                     // 64 KiB blocks
/// Writer.AddAsset(Guid, "Wave1APackAsset", Bytes);
/// std::vector<std::byte> Image;
/// Writer.Build(Image);
/// @endcode
class FAssetPackWriter
{
public:
	/// @param BlockSizeExponent `log2` of the block size; clamped to [12, 20] (default 16 == 64 KiB).
	explicit FAssetPackWriter(std::uint32_t BlockSizeExponent = KAssetPackDefaultBlockSizeExponent)
		: BlockExponent(AssetPackDetail::IsValidBlockSizeExponent(BlockSizeExponent)
			  ? BlockSizeExponent
			  : KAssetPackDefaultBlockSizeExponent)
	{
	}

	/// @brief Adds one asset's payload. The bytes are copied, so the caller keeps its buffer.
	/// @param Guid         The asset's stable identity (must be valid, must not be added twice).
	/// @param TypeName     The asset type name a runtime codec registry resolves.
	/// @param PayloadBytes The payload; empty payloads are rejected (there would be nothing to index).
	/// @param Dependencies Optional `.masset`-style dependency edges (the streaming closure reads them).
	/// @return `false` for an invalid guid, an empty type name / payload, or a duplicate guid.
	bool AddAsset(const FAssetGuid& Guid, std::string_view TypeName,
		std::span<const std::byte> PayloadBytes, std::span<const FAssetGuid> Dependencies = {})
	{
		if (!Guid.IsValid() || TypeName.empty() || PayloadBytes.empty())
		{
			return false;
		}
		for (const FSourceAsset& Existing : Assets)
		{
			if (Existing.Entry.Guid == Guid)
			{
				return false; // duplicate identity: reject rather than shadow
			}
		}

		FSourceAsset Source;
		Source.Entry.Guid     = Guid;
		Source.Entry.TypeName = std::string(TypeName);
		Source.Entry.Dependencies.assign(Dependencies.begin(), Dependencies.end());
		Source.Bytes.assign(PayloadBytes.begin(), PayloadBytes.end());
		Assets.push_back(std::move(Source));
		return true;
	}

	/// @brief Serializes every added asset into ONE deterministic `.mpack` image.
	/// @return `false` when nothing was added or when a size exceeds the format's 32-bit fields.
	[[nodiscard]] bool Build(std::vector<std::byte>& OutImage) const
	{
		OutImage.clear();
		if (Assets.empty())
		{
			return false;
		}

		// The TOC is the reader's search index: ascending guid, no duplicates (`AddAsset` guarantees it).
		std::vector<const FSourceAsset*> Ordered;
		Ordered.reserve(Assets.size());
		for (const FSourceAsset& Source : Assets)
		{
			Ordered.push_back(&Source);
		}
		std::sort(Ordered.begin(), Ordered.end(),
			[](const FSourceAsset* Left, const FSourceAsset* Right)
			{ return Left->Entry.Guid < Right->Entry.Guid; });

		const std::size_t BlockSize = static_cast<std::size_t>(1u) << BlockExponent;

		std::vector<FAssetPackTocEntry>  Toc;
		std::vector<FAssetPackChunkDesc> Chunks;
		std::vector<std::byte>           Data;
		Toc.reserve(Ordered.size());

		for (const FSourceAsset* Source : Ordered)
		{
			FAssetPackTocEntry Entry = Source->Entry;
			Entry.FirstChunk   = static_cast<std::uint32_t>(Chunks.size());
			Entry.ChunkCount   = 0;
			Entry.RawBytes     = 0;
			Entry.EncodedBytes = 0;

			const std::size_t Size = Source->Bytes.size();
			for (std::size_t Offset = 0; Offset < Size; Offset += BlockSize)
			{
				const std::size_t Length = std::min(BlockSize, Size - Offset);
				if (Length > 0xFFFFFFFFull || Chunks.size() >= 0xFFFFFFFFull)
				{
					return false;
				}
				const std::span<const std::byte> Block(Source->Bytes.data() + Offset, Length);

				std::vector<std::byte> Encoded;
				FAssetPackChunkDesc    Desc;
				Desc.RawBytes = static_cast<std::uint32_t>(Length);
				Desc.RawCrc32 = AssetPackDetail::Crc32(Block);
				if (AssetPackDetail::FastLzCompress(Block, Encoded) && Encoded.size() < Length)
				{
					Desc.CompressionType = EAssetPackCompressionType::FastLz;
					Desc.EncodedBytes    = static_cast<std::uint32_t>(Encoded.size());
					Data.insert(Data.end(), Encoded.begin(), Encoded.end());
				}
				else
				{
					// Incompressible / too small to pay for the offset field: the automatic fallback.
					Desc.CompressionType = EAssetPackCompressionType::None;
					Desc.EncodedBytes    = static_cast<std::uint32_t>(Length);
					Data.insert(Data.end(), Block.begin(), Block.end());
				}
				Desc.DataOffset = static_cast<std::uint64_t>(Data.size())
					- static_cast<std::uint64_t>(Desc.EncodedBytes);
				Desc.EncodedFnv1a64 = AssetPackDetail::Fnv1a64Bytes(
					std::span<const std::byte>(Data.data() + static_cast<std::ptrdiff_t>(
												   static_cast<std::size_t>(Desc.DataOffset)),
						Desc.EncodedBytes));

				Entry.RawBytes += static_cast<std::uint64_t>(Desc.RawBytes);
				Entry.EncodedBytes += static_cast<std::uint64_t>(Desc.EncodedBytes);
				++Entry.ChunkCount;
				Chunks.push_back(Desc);
			}

			Toc.push_back(std::move(Entry));
		}

		std::vector<std::byte> TocBytes;
		for (const FAssetPackTocEntry& Entry : Toc)
		{
			AssetPackDetail::AppendTocEntry(TocBytes, Entry);
		}

		FAssetPackHeader Header;
		Header.Version          = KAssetPackVersion;
		Header.BlockSizeExponent = BlockExponent;
		Header.EntryCount       = static_cast<std::uint32_t>(Toc.size());
		Header.ChunkCount       = static_cast<std::uint32_t>(Chunks.size());
		Header.TocOffset        = KAssetPackHeaderBytes;
		Header.ChunkTableOffset = Header.TocOffset + static_cast<std::uint64_t>(TocBytes.size());
		Header.DataOffset       = Header.ChunkTableOffset
			+ static_cast<std::uint64_t>(Chunks.size()) * KAssetPackChunkDescBytes;
		Header.TotalEncodedBytes = static_cast<std::uint64_t>(Data.size());
		Header.TotalRawBytes     = 0;
		for (const FAssetPackTocEntry& Entry : Toc)
		{
			Header.TotalRawBytes += Entry.RawBytes;
		}
		Header.TocFnv1a64 = AssetPackDetail::Fnv1a64Bytes(
			std::span<const std::byte>(TocBytes.data(), TocBytes.size()));

		// The chunk table records ABSOLUTE offsets: rebase the relative ones collected above.
		for (FAssetPackChunkDesc& Desc : Chunks)
		{
			Desc.DataOffset += Header.DataOffset;
		}

		OutImage.reserve(static_cast<std::size_t>(Header.DataOffset + Header.TotalEncodedBytes));
		AssetPackDetail::AppendPackHeader(OutImage, Header);
		OutImage.insert(OutImage.end(), TocBytes.begin(), TocBytes.end());
		for (const FAssetPackChunkDesc& Desc : Chunks)
		{
			AssetPackDetail::AppendChunkDesc(OutImage, Desc);
		}
		OutImage.insert(OutImage.end(), Data.begin(), Data.end());

		ImageBytes = static_cast<std::uint64_t>(OutImage.size());
		return true;
	}

	[[nodiscard]] std::size_t GetEntryCount() const noexcept { return Assets.size(); }

	/// @brief `2^BlockSizeExponent`: the granularity every payload is split into.
	[[nodiscard]] std::uint32_t GetBlockSize() const noexcept { return 1u << BlockExponent; }

	/// @brief Sum of every payload's decoded size (the "before compression" number).
	[[nodiscard]] std::uint64_t GetRawBytes() const noexcept
	{
		std::uint64_t Total = 0;
		for (const FSourceAsset& Source : Assets)
		{
			Total += static_cast<std::uint64_t>(Source.Bytes.size());
		}
		return Total;
	}

	/// @brief The size of the image the LAST `Build` produced (`0` before the first build).
	[[nodiscard]] std::uint64_t GetImageBytes() const noexcept { return ImageBytes; }

private:
	struct FSourceAsset
	{
		FAssetPackTocEntry     Entry;
		std::vector<std::byte> Bytes;
	};

	std::uint32_t             BlockExponent = KAssetPackDefaultBlockSizeExponent;
	std::vector<FSourceAsset> Assets;

	/// @brief The last built image's size (`mutable` so `Build` stays a non-const-mutating predicate).
	mutable std::uint64_t ImageBytes = 0;
};

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// The reader
// ═════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Read-only random-access reader over ONE `.mpack` image (`O(log N)` guid lookup + block reads).
///
/// Every query is `const` and touches NO mutable state, so a single mounted reader can serve any number
/// of concurrent decode workers (`Asset.dll` does exactly that: N workers, one immutable image per
/// container). A corrupted block never yields bytes: `DecodeChunk` verifies the stored FNV-1a 64 BEFORE
/// decompressing and the decoded CRC-32 AFTER, and reports `false` on either mismatch.
class FAssetPackReader
{
public:
	FAssetPackReader() = default;

	/// @brief Parses the header, the TOC and the chunk table of `InImage` (no payload is touched).
	///
	/// Validation is exhaustive because everything downstream trusts it: magic, version, block-size
	/// exponent range, header FNV-1a 64, contiguous table layout, strict guid ordering, in-range chunk
	/// ranges and in-bounds block offsets. A truncated file, a tampered TOC or a re-ordered index is
	/// rejected HERE, which is what makes a corrupt `.mpack` a `false` return instead of a crash.
	/// @return `false` (leaving the reader closed) for any malformed image.
	[[nodiscard]] bool Open(std::span<const std::byte> InImage)
	{
		Close();
		if (InImage.size() < KAssetPackHeaderBytes || !IsAssetPackImage(InImage))
		{
			return false;
		}

		AssetContainerDetail::FByteReader Reader(InImage);
		if (!Reader.Skip(KAssetPackMagic.size()))
		{
			return false;
		}

		FAssetPackHeader ParsedHeader;
		if (!Reader.ReadU32(ParsedHeader.Version) || ParsedHeader.Version != KAssetPackVersion)
		{
			return false;
		}
		if (!Reader.ReadU32(ParsedHeader.BlockSizeExponent)
			|| !AssetPackDetail::IsValidBlockSizeExponent(ParsedHeader.BlockSizeExponent))
		{
			return false;
		}
		std::uint32_t Reserved = 0;
		if (!Reader.ReadU32(ParsedHeader.EntryCount) || !Reader.ReadU32(ParsedHeader.ChunkCount)
			|| !Reader.ReadU32(Reserved))
		{
			return false;
		}
		if (!Reader.ReadU64(ParsedHeader.TocOffset) || !Reader.ReadU64(ParsedHeader.ChunkTableOffset)
			|| !Reader.ReadU64(ParsedHeader.DataOffset) || !Reader.ReadU64(ParsedHeader.TotalRawBytes)
			|| !Reader.ReadU64(ParsedHeader.TotalEncodedBytes))
		{
			return false;
		}

		std::uint64_t StoredHeaderFnv = 0;
		if (!Reader.ReadU64(ParsedHeader.TocFnv1a64) || !Reader.ReadU64(StoredHeaderFnv))
		{
			return false;
		}
		const std::uint64_t ActualHeaderFnv = AssetPackDetail::Fnv1a64Bytes(
			InImage.subspan(0, KAssetPackHashedHeaderBytes));
		if (StoredHeaderFnv != ActualHeaderFnv)
		{
			return false; // the header itself was tampered with
		}

		if (ParsedHeader.EntryCount == 0 || ParsedHeader.EntryCount > 1000000u
			|| ParsedHeader.ChunkCount > 100000000u
			|| ParsedHeader.TocOffset != KAssetPackHeaderBytes)
		{
			return false;
		}

		AssetContainerDetail::FByteReader TocReader(
			InImage.subspan(static_cast<std::size_t>(ParsedHeader.TocOffset)));
		std::vector<FAssetPackTocEntry>  ParsedToc;
		std::vector<FAssetPackChunkDesc> ParsedChunks;
		ParsedToc.reserve(ParsedHeader.EntryCount);

		for (std::uint32_t Index = 0; Index < ParsedHeader.EntryCount; ++Index)
		{
			FAssetPackTocEntry Entry;
			if (!AssetPackDetail::ReadTocEntry(TocReader, Entry))
			{
				return false;
			}
			if (!Entry.Guid.IsValid() || Entry.TypeName.empty())
			{
				return false;
			}
			if (!ParsedToc.empty() && !(ParsedToc.back().Guid < Entry.Guid))
			{
				return false; // the index must be a STRICT total order for the binary search to be exact
			}
			if (static_cast<std::uint64_t>(Entry.FirstChunk) + Entry.ChunkCount > ParsedHeader.ChunkCount)
			{
				return false;
			}
			ParsedToc.push_back(std::move(Entry));
		}

		const std::uint64_t TocBytes = static_cast<std::uint64_t>(TocReader.GetCursor());
		if (ParsedHeader.TocOffset + TocBytes != ParsedHeader.ChunkTableOffset
			|| ParsedHeader.ChunkTableOffset
					+ static_cast<std::uint64_t>(ParsedHeader.ChunkCount) * KAssetPackChunkDescBytes
				!= ParsedHeader.DataOffset
			|| ParsedHeader.DataOffset > InImage.size())
		{
			return false;
		}

		// The index is hashed too: a flipped type name / chunk range / dependency edge in the TOC used to be
		// indistinguishable from a valid one, and "the codec of the wrong name ran" is exactly the silent
		// corruption this container is supposed to make impossible.
		if (AssetPackDetail::Fnv1a64Bytes(InImage.subspan(
				static_cast<std::size_t>(ParsedHeader.TocOffset), static_cast<std::size_t>(TocBytes)))
			!= ParsedHeader.TocFnv1a64)
		{
			return false;
		}

		AssetContainerDetail::FByteReader ChunkReader(
			InImage.subspan(static_cast<std::size_t>(ParsedHeader.ChunkTableOffset)));
		ParsedChunks.reserve(ParsedHeader.ChunkCount);
		for (std::uint32_t Index = 0; Index < ParsedHeader.ChunkCount; ++Index)
		{
			FAssetPackChunkDesc Desc;
			if (!AssetPackDetail::ReadChunkDesc(ChunkReader, Desc))
			{
				return false;
			}
			if (Desc.RawBytes == 0 || Desc.EncodedBytes == 0)
			{
				return false;
			}
			if (Desc.DataOffset > InImage.size()
				|| static_cast<std::uint64_t>(Desc.EncodedBytes) > InImage.size() - Desc.DataOffset)
			{
				return false;
			}
			ParsedChunks.push_back(Desc);
		}

		ImageBytes   = static_cast<std::uint64_t>(InImage.size());
		this->Image  = InImage;
		this->Header = ParsedHeader;
		this->Toc    = std::move(ParsedToc);
		this->Chunks = std::move(ParsedChunks);
		return true;
	}

	/// @brief Forgets the image (the view is not owned, so nothing is freed here).
	void Close() noexcept
	{
		Image      = {};
		ImageBytes = 0;
		Header     = FAssetPackHeader{};
		Toc.clear();
		Chunks.clear();
	}

	[[nodiscard]] bool IsOpen() const noexcept { return !Toc.empty(); }

	[[nodiscard]] const FAssetPackHeader& GetHeader() const noexcept { return Header; }
	[[nodiscard]] std::size_t             GetEntryCount() const noexcept { return Toc.size(); }
	[[nodiscard]] std::size_t             GetChunkCount() const noexcept { return Chunks.size(); }

	/// @brief `O(log N)` guid lookup over the sorted TOC.
	[[nodiscard]] bool FindEntryIndex(const FAssetGuid& Guid, std::uint32_t& OutIndex) const noexcept
	{
		if (!Guid.IsValid() || Toc.empty())
		{
			return false;
		}
		const auto Position = std::lower_bound(Toc.begin(), Toc.end(), Guid,
			[](const FAssetPackTocEntry& Entry, const FAssetGuid& Key) { return Entry.Guid < Key; });
		if (Position == Toc.end() || !(Position->Guid == Guid))
		{
			return false;
		}
		OutIndex = static_cast<std::uint32_t>(Position - Toc.begin());
		return true;
	}

	/// @brief `O(log N)` guid lookup, copying the (small) TOC entry out.
	[[nodiscard]] bool FindEntry(const FAssetGuid& Guid, FAssetPackTocEntry& OutEntry) const
	{
		std::uint32_t Index = 0;
		if (!FindEntryIndex(Guid, Index))
		{
			return false;
		}
		OutEntry = Toc[Index];
		return true;
	}

	/// @brief The entry at a TOC position (`false` when out of range).
	[[nodiscard]] bool GetEntry(std::uint32_t Index, FAssetPackTocEntry& OutEntry) const
	{
		if (Index >= Toc.size())
		{
			return false;
		}
		OutEntry = Toc[Index];
		return true;
	}

	/// @brief The block descriptor at a chunk-table position (`false` when out of range).
	[[nodiscard]] bool GetChunkDesc(std::uint32_t Index, FAssetPackChunkDesc& OutDesc) const noexcept
	{
		if (Index >= Chunks.size())
		{
			return false;
		}
		OutDesc = Chunks[Index];
		return true;
	}

	/// @brief Decompresses and VERIFIES one block.
	/// @return `false` when the stored FNV-1a 64 or the decoded CRC-32 disagrees, or the codec rejects
	///         the bytes -- i.e. a tampered block can never be handed out as payload.
	[[nodiscard]] bool DecodeChunk(std::uint32_t Index, std::vector<std::byte>& OutBytes) const
	{
		OutBytes.clear();
		if (Index >= Chunks.size())
		{
			return false;
		}
		const FAssetPackChunkDesc& Desc = Chunks[Index];
		if (Desc.DataOffset > Image.size()
			|| static_cast<std::uint64_t>(Desc.EncodedBytes) > Image.size() - Desc.DataOffset)
		{
			return false;
		}

		const std::span<const std::byte> Stored = Image.subspan(
			static_cast<std::size_t>(Desc.DataOffset), static_cast<std::size_t>(Desc.EncodedBytes));
		if (AssetPackDetail::Fnv1a64Bytes(Stored) != Desc.EncodedFnv1a64)
		{
			return false; // the bytes on disk are not the bytes that were packed
		}

		switch (Desc.CompressionType)
		{
		case EAssetPackCompressionType::None:
			if (Desc.EncodedBytes != Desc.RawBytes)
			{
				return false;
			}
			OutBytes.assign(Stored.begin(), Stored.end());
			break;
		case EAssetPackCompressionType::FastLz:
			if (!AssetPackDetail::FastLzDecompress(Stored, Desc.RawBytes, OutBytes))
			{
				return false;
			}
			break;
		default:
			return false;
		}

		if (AssetPackDetail::Crc32(std::span<const std::byte>(OutBytes.data(), OutBytes.size()))
			!= Desc.RawCrc32)
		{
			OutBytes.clear();
			return false; // the decoder agrees with the packer's length but not with its content hash
		}
		return true;
	}

	/// @brief Reads one whole asset (every block of its range, in order) through the verified path.
	[[nodiscard]] bool ReadAssetByIndex(std::uint32_t EntryIndex, std::vector<std::byte>& OutBytes) const
	{
		OutBytes.clear();
		if (EntryIndex >= Toc.size())
		{
			return false;
		}
		const FAssetPackTocEntry& Entry = Toc[EntryIndex];
		if (Entry.RawBytes > 0x7FFFFFFFull)
		{
			return false;
		}

		OutBytes.reserve(static_cast<std::size_t>(Entry.RawBytes));
		for (std::uint32_t Offset = 0; Offset < Entry.ChunkCount; ++Offset)
		{
			std::vector<std::byte> Block;
			if (!DecodeChunk(Entry.FirstChunk + Offset, Block))
			{
				OutBytes.clear();
				return false;
			}
			OutBytes.insert(OutBytes.end(), Block.begin(), Block.end());
		}
		return OutBytes.size() == static_cast<std::size_t>(Entry.RawBytes);
	}

	/// @brief Reads one whole asset by identity (`O(log N)` index + verified block decode).
	[[nodiscard]] bool ReadAsset(const FAssetGuid& Guid, std::vector<std::byte>& OutBytes) const
	{
		std::uint32_t Index = 0;
		if (!FindEntryIndex(Guid, Index))
		{
			OutBytes.clear();
			return false;
		}
		return ReadAssetByIndex(Index, OutBytes);
	}

	/// @brief The block range an asset occupies -- the read PLAN a worker pool fan-out needs.
	[[nodiscard]] bool GetAssetChunkRange(const FAssetGuid& Guid, std::uint32_t& OutFirst,
		std::uint32_t& OutCount) const noexcept
	{
		std::uint32_t Index = 0;
		if (!FindEntryIndex(Guid, Index))
		{
			return false;
		}
		OutFirst = Toc[Index].FirstChunk;
		OutCount = Toc[Index].ChunkCount;
		return true;
	}

	/// @brief Verifies every block of the container.
	/// @param OutFirstBadChunk The first failing block index for diagnostics (`nullptr` to ignore).
	[[nodiscard]] bool ValidateAllChunks(std::uint32_t* OutFirstBadChunk = nullptr) const
	{
		std::vector<std::byte> Scratch;
		for (std::uint32_t Index = 0; Index < Chunks.size(); ++Index)
		{
			if (!DecodeChunk(Index, Scratch))
			{
				if (OutFirstBadChunk != nullptr)
				{
					*OutFirstBadChunk = Index;
				}
				return false;
			}
		}
		if (OutFirstBadChunk != nullptr)
		{
			*OutFirstBadChunk = 0xFFFFFFFFu;
		}
		return true;
	}

	/// @brief The image size this reader validated (`0` when closed).
	[[nodiscard]] std::uint64_t GetImageBytes() const noexcept { return ImageBytes; }

private:
	std::span<const std::byte>       Image;     ///< NON-OWNING view of the container image
	std::uint64_t                    ImageBytes = 0; ///< the validated image's size (diagnostics)
	FAssetPackHeader                 Header;
	std::vector<FAssetPackTocEntry>  Toc;    ///< ascending by guid: the O(log N) index
	std::vector<FAssetPackChunkDesc> Chunks; ///< the block table, in payload order
};

} // namespace Maho
