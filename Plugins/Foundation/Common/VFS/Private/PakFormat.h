/// @file
/// @brief The `.mpak` v1 binary container: path canonicalization, FNV-1a 64 integrity hashing, the
///        table-of-contents reader and the byte-image builder.
///
/// This header is PRIVATE to `VFS.dll` (nothing under `Public/` includes it), which is what keeps the
/// archive format a build detail instead of a second, accidental public ABI.
///
/// v1 layout (little-endian, zero compression, zero third-party code):
/// @code
/// [Header, 32 bytes]
///   Magic[4]       = "MPAK"
///   Version (u32)  = 1
///   Flags   (u32)  = 0            (reserved for a future compression scheme; v1 stores raw bytes)
///   EntryCount(u32)
///   TocOffset (u64)
///   TocBytes  (u64)
///
/// [Payload Region]                 concatenated raw entry bytes, tightly packed from offset 32
///
/// [TOC Region at TocOffset]        repeated EntryCount times:
///   PathLen (u32) + UTF-8 RelativePath
///   DataOffset (u64)
///   DataSize   (u64)
///   CompressionType (u32) = 0
///   ChecksumFNV1a64 (u64)          over exactly the DataSize payload bytes
/// @endcode
///
/// The design goal is O(1) location with an integrity check: mounting parses ONLY the 32-byte header
/// and the TOC (both resident afterwards), a read seeks straight to `DataOffset`, and
/// `ReadFileRange` seeks to `DataOffset + Offset` so indexing a `.masset` header inside a 4 MB texture
/// entry costs 8 KB of IO instead of 4 MB.
#pragma once

#include <VFS/IVFS.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Maho
{
namespace VFSDetail
{

/// @brief Exactly one version: `ParsePakHeader` refuses anything else (no silent forward-compat).
inline constexpr std::uint32_t KPakVersion = 1;

/// @brief The 4-byte magic at offset 0 of every `.mpak` file.
inline constexpr std::array<std::byte, 4> KPakMagic = { std::byte{ 'M' }, std::byte{ 'P' },
	std::byte{ 'A' }, std::byte{ 'K' } };

/// @brief `Magic(4) + Version(4) + Flags(4) + EntryCount(4) + TocOffset(8) + TocBytes(8)`.
/// @note 外部格式/external byte format: the `.mpak` FILE header as written (a fixed field sequence).
inline constexpr std::size_t KPakHeaderBytes = 32u;

/// @brief The fixed part of one TOC record: `PathLen(4) + DataOffset(8) + DataSize(8) + Type(4) + Hash(8)`.
/// @note 外部格式/external byte format: one `.mpak` TOC record ON DISK, appended field by field.
inline constexpr std::size_t KPakTocFixedBytes = 32u;

/// @brief `CompressionType` value 0: the payload is stored verbatim (the only v1 value).
inline constexpr std::uint32_t KPakCompressionNone = 0;

/// @brief FNV-1a 64-bit over raw bytes (the engine's existing Asset hash uses the same basis/prime).
/// @param Basis Lets a caller derive an independent second hash from the same bytes.
[[nodiscard]] constexpr std::uint64_t Fnv1a64(std::span<const std::byte> Bytes,
	std::uint64_t Basis = 14695981039346656037ull) noexcept
{
	std::uint64_t Hash = Basis;
	for (const std::byte Byte : Bytes)
	{
		Hash ^= static_cast<std::uint64_t>(static_cast<std::uint8_t>(Byte));
		Hash *= 1099511628211ull;
	}
	return Hash;
}

// ── Path canonicalization (the ONE traversal guard both the module and the builder use) ────────

/// @brief Longest path the archive accepts, in bytes (a runaway TOC must not allocate forever).
/// @note 外部格式/预算: a FORMAT-imposed path budget (what a `.mpak` TOC may carry), not a record size.
inline constexpr std::size_t KPakMaxPathBytes = 1024u;

/// @brief Most entries one archive may declare (a corrupt header must not drive a huge allocation).
inline constexpr std::uint32_t KPakMaxEntries = 262144u;

/// @brief Splits a path into `/`-or-`\`-separated segments and rejects everything unsafe.
///
/// Rejected: an empty input, an embedded NUL, a segment that is `.` or `..` (the traversal guard),
/// a segment containing `:` (a drive letter or a Windows alternate data stream), and an absurd length.
/// Empty segments (`//`, a leading `/`) are skipped, so `/a//b/` and `a/b` split identically.
/// @return `false` (leaving `OutSegments` unspecified) when the path is unsafe.
[[nodiscard]] inline bool SplitPathSegments(std::string_view In,
	std::vector<std::string_view>& OutSegments) noexcept
{
	OutSegments.clear();
	if (In.empty() || In.size() > KPakMaxPathBytes)
	{
		return false;
	}

	std::size_t Pos = 0;
	while (Pos <= In.size())
	{
		const std::size_t      Separator = In.find_first_of("/\\", Pos);
		const std::string_view Segment   = (Separator == std::string_view::npos)
			? In.substr(Pos)
			: In.substr(Pos, Separator - Pos);

		if (!Segment.empty())
		{
			if (Segment == "." || Segment == "..")
			{
				return false; // the traversal attempt: refused before it can ever reach a backend
			}
			if (Segment.find(':') != std::string_view::npos
				|| Segment.find('\0') != std::string_view::npos)
			{
				return false;
			}
			OutSegments.push_back(Segment);
		}

		if (Separator == std::string_view::npos)
		{
			break;
		}
		Pos = Separator + 1u;
	}
	return true;
}

/// @brief Canonicalizes a VIRTUAL path to `"/a/b/c"` (no trailing slash, no empty segment).
/// @return `false` for an empty path, for `"/"` alone, and for anything `SplitPathSegments` rejects.
[[nodiscard]] inline bool TryNormalizeVirtualPath(std::string_view In, std::string& Out)
{
	Out.clear();
	std::vector<std::string_view> Segments;
	if (!SplitPathSegments(In, Segments) || Segments.empty())
	{
		return false;
	}
	for (const std::string_view Segment : Segments)
	{
		Out.push_back('/');
		Out.append(Segment);
	}
	return true;
}

/// @brief Canonicalizes a MOUNT POINT: `"/"` (the root) or `"/a/b"` (via `TryNormalizeVirtualPath`).
[[nodiscard]] inline bool TryNormalizeMountPoint(std::string_view In, std::string& Out)
{
	Out.clear();
	if (In == "/" || In == "\\")
	{
		Out = "/";
		return true;
	}
	return TryNormalizeVirtualPath(In, Out);
}

/// @brief Canonicalizes a mount-RELATIVE path to `"a/b/c"` (no leading slash, no empty segment).
///
/// This is the form every `IVFSBackend` receives, so a backend can join it to its own root without
/// re-validating it -- and a path that escaped this check can never reach a backend.
[[nodiscard]] inline bool TryNormalizeRelativePath(std::string_view In, std::string& Out)
{
	Out.clear();
	std::vector<std::string_view> Segments;
	if (!SplitPathSegments(In, Segments) || Segments.empty())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Segments.size(); ++Index)
	{
		if (Index != 0)
		{
			Out.push_back('/');
		}
		Out.append(Segments[Index]);
	}
	return true;
}

/// @brief `true` when `Child` is `Parent` itself or lives underneath it (both already canonical).
///
/// Segment-wise on purpose: `"/Game2/x"` is NOT under `"/Game"`, which a plain string prefix test
/// would get wrong and which would leak one mount's files into another's listing.
[[nodiscard]] inline bool IsSameOrUnder(std::string_view Parent, std::string_view Child) noexcept
{
	if (Child == Parent)
	{
		return true;
	}
	if (Parent == "/")
	{
		return !Child.empty() && Child.front() == '/';
	}
	if (Child.size() <= Parent.size() || Child.compare(0, Parent.size(), Parent) != 0)
	{
		return false;
	}
	return Child[Parent.size()] == '/';
}

/// @brief Joins a mount point and a backend-relative path into one canonical virtual path.
/// @return The empty string when `RelativePath` is empty or the join would not be canonical.
[[nodiscard]] inline std::string JoinVirtualPath(std::string_view MountPoint,
	std::string_view RelativePath)
{
	if (RelativePath.empty())
	{
		return {};
	}
	std::string Joined;
	if (MountPoint == "/")
	{
		Joined.reserve(RelativePath.size() + 1u);
		Joined.push_back('/');
	}
	else
	{
		Joined.reserve(MountPoint.size() + RelativePath.size() + 1u);
		Joined.append(MountPoint);
		Joined.push_back('/');
	}
	Joined.append(RelativePath);
	return Joined;
}

// ── Little-endian byte IO ──────────────────────────────────────────────────────────────────

/// @brief Appends one `u32` little-endian.
inline void AppendU32(std::vector<std::byte>& Out, std::uint32_t Value)
{
	for (int Shift = 0; Shift < 32; Shift += 8)
	{
		Out.push_back(static_cast<std::byte>((Value >> Shift) & 0xFFu));
	}
}

/// @brief Appends one `u64` little-endian.
inline void AppendU64(std::vector<std::byte>& Out, std::uint64_t Value)
{
	for (int Shift = 0; Shift < 64; Shift += 8)
	{
		Out.push_back(static_cast<std::byte>((Value >> Shift) & 0xFFu));
	}
}

/// @brief A bounds-checked cursor over a byte image (never reads past the end, never throws).
class FByteCursor
{
public:
	explicit FByteCursor(std::span<const std::byte> InBytes) noexcept
		: Bytes(InBytes)
	{
	}

	[[nodiscard]] bool ReadU32(std::uint32_t& OutValue) noexcept
	{
		if (Offset + 4u > Bytes.size())
		{
			return false;
		}
		OutValue = static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Offset + 0u]))
			| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Offset + 1u])) << 8)
			| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Offset + 2u])) << 16)
			| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Offset + 3u])) << 24);
		Offset += 4u;
		return true;
	}

	[[nodiscard]] bool ReadU64(std::uint64_t& OutValue) noexcept
	{
		if (Offset + 8u > Bytes.size())
		{
			return false;
		}
		OutValue = 0;
		for (int Index = 0; Index < 8; ++Index)
		{
			OutValue |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(Bytes[Offset
				+ static_cast<std::size_t>(Index)]))
				<< (Index * 8);
		}
		Offset += 8u;
		return true;
	}

	[[nodiscard]] bool ReadString(std::size_t Count, std::string& OutText)
	{
		if (Offset + Count > Bytes.size())
		{
			return false;
		}
		OutText.assign(reinterpret_cast<const char*>(Bytes.data()) + Offset, Count);
		Offset += Count;
		return true;
	}

	[[nodiscard]] std::size_t GetOffset() const noexcept { return Offset; }

private:
	std::span<const std::byte> Bytes;
	std::size_t                Offset = 0;
};

// ── Header / TOC model ────────────────────────────────────────────────────────────────────

/// @brief The 32-byte header of one archive.
struct FPakHeader
{
	std::uint32_t Flags      = 0;
	std::uint32_t EntryCount = 0;
	std::uint64_t TocOffset  = 0;
	std::uint64_t TocBytes   = 0;
};

/// @brief One file inside an archive: where its bytes are and what they must hash to.
struct FPakEntry
{
	std::string   Path;             ///< canonical, mount-relative (`"Meshes/SM_Cube.masset"`)
	std::uint64_t DataOffset = 0;   ///< absolute offset of the first payload byte in the archive
	std::uint64_t DataSize   = 0;
	std::uint32_t CompressionType = KPakCompressionNone;
	std::uint64_t Checksum   = 0;   ///< FNV-1a 64 over exactly `DataSize` bytes
};

/// @brief Parses the fixed 32-byte header (`false` for anything but a v1, flags-0, sane archive).
[[nodiscard]] inline bool ParsePakHeader(std::span<const std::byte> Bytes, FPakHeader& OutHeader,
	std::uint64_t TotalBytes) noexcept
{
	OutHeader = FPakHeader{};
	if (Bytes.size() < KPakHeaderBytes)
	{
		return false;
	}
	for (std::size_t Index = 0; Index < KPakMagic.size(); ++Index)
	{
		if (Bytes[Index] != KPakMagic[Index])
		{
			return false;
		}
	}

	FByteCursor                 Cursor(Bytes.subspan(KPakMagic.size()));
	std::uint32_t               Version = 0;
	if (!Cursor.ReadU32(Version) || Version != KPakVersion)
	{
		return false;
	}
	if (!Cursor.ReadU32(OutHeader.Flags) || !Cursor.ReadU32(OutHeader.EntryCount)
		|| !Cursor.ReadU64(OutHeader.TocOffset) || !Cursor.ReadU64(OutHeader.TocBytes))
	{
		return false;
	}

	// v1 stores raw bytes only, so a non-zero flags word means the writer knew something this reader
	// does not: refuse instead of silently returning compressed bytes as if they were usable.
	if (OutHeader.Flags != 0 || OutHeader.EntryCount == 0 || OutHeader.EntryCount > KPakMaxEntries)
	{
		return false;
	}
	// Bound allocation by the v1 record count and path limits, even on a very large sparse file.
	const auto Count = static_cast<std::uint64_t>(OutHeader.EntryCount);
	if (OutHeader.TocBytes < Count * (KPakTocFixedBytes + 1u)
		|| OutHeader.TocBytes > Count * (KPakTocFixedBytes + KPakMaxPathBytes)
		|| OutHeader.TocOffset < KPakHeaderBytes
		|| OutHeader.TocOffset > TotalBytes
		|| OutHeader.TocBytes > TotalBytes - OutHeader.TocOffset)
	{
		return false;
	}
	return true;
}

/// @brief Parses the TOC region into a path -> entry map, validating every offset against the file.
///
/// @param TocBytes The TOC region only (`[TocOffset, TocOffset + TocBytes)`).
/// @param TotalBytes The archive size, used to prove no entry points outside the file.
/// @param OutEntries Cleared first; a path that appears twice is a malformed archive.
[[nodiscard]] inline bool ParsePakToc(std::span<const std::byte> TocBytes, std::uint64_t TotalBytes,
	std::uint32_t EntryCount, std::unordered_map<std::string, FPakEntry>& OutEntries)
{
	OutEntries.clear();
	FByteCursor Cursor(TocBytes);

	for (std::uint32_t Index = 0; Index < EntryCount; ++Index)
	{
		std::uint32_t PathLength = 0;
		if (!Cursor.ReadU32(PathLength) || PathLength == 0 || PathLength > KPakMaxPathBytes)
		{
			return false;
		}

		std::string RawPath;
		if (!Cursor.ReadString(PathLength, RawPath))
		{
			return false;
		}

		FPakEntry Entry;
		if (!Cursor.ReadU64(Entry.DataOffset) || !Cursor.ReadU64(Entry.DataSize)
			|| !Cursor.ReadU32(Entry.CompressionType) || !Cursor.ReadU64(Entry.Checksum))
		{
			return false;
		}

		if (Entry.CompressionType != KPakCompressionNone)
		{
			return false;
		}
		if (Entry.DataOffset < KPakHeaderBytes || Entry.DataOffset > TotalBytes
			|| Entry.DataSize > TotalBytes - Entry.DataOffset)
		{
			return false;
		}
		if (!TryNormalizeRelativePath(RawPath, Entry.Path))
		{
			return false;
		}
		if (!OutEntries.emplace(Entry.Path, std::move(Entry)).second)
		{
			return false; // duplicate path: an ambiguous archive is refused, not de-duplicated
		}
	}
	return true;
}

// ── Builder ──────────────────────────────────────────────────────────────────────────────

/// @brief Packs `Entries` into one `.mpak` v1 image (header + payload + TOC).
///
/// Each entry's `RelativePath` is canonicalized (so `"a\\b"` and `"/a/b"` both land on `"a/b"`), and a
/// duplicate or unsafe path makes the whole build fail rather than produce an archive whose reads would
/// be ambiguous. `Bytes` may be empty: a zero-length file is legitimate and its checksum is the FNV
/// basis.
/// @return `false` for an empty entry list, a malformed / duplicate path, or a size that overflowed.
[[nodiscard]] inline bool BuildPakImage(std::span<const FVFSPakEntryInput> Entries,
	std::vector<std::byte>& OutImage)
{
	OutImage.clear();
	if (Entries.empty() || Entries.size() > static_cast<std::size_t>(KPakMaxEntries))
	{
		return false;
	}

	struct FLayout
	{
		std::string   Path;
		std::uint64_t DataOffset = 0;
		std::uint64_t DataSize   = 0;
		std::uint64_t Checksum   = 0;
	};

	std::vector<FLayout>   Layout;
	std::unordered_set<std::string> SeenPaths;
	Layout.reserve(Entries.size());

	std::uint64_t PayloadCursor = KPakHeaderBytes;
	for (const FVFSPakEntryInput& Entry : Entries)
	{
		FLayout Item;
		if (!TryNormalizeRelativePath(Entry.RelativePath, Item.Path) || Item.Path.size() > KPakMaxPathBytes)
		{
			return false;
		}
		if (!SeenPaths.insert(Item.Path).second)
		{
			return false;
		}
		Item.DataOffset = PayloadCursor;
		Item.DataSize   = static_cast<std::uint64_t>(Entry.Bytes.size());
		Item.Checksum   = Fnv1a64(std::span<const std::byte>(Entry.Bytes.data(), Entry.Bytes.size()));
		PayloadCursor += Item.DataSize;
		Layout.push_back(std::move(Item));
	}

	const std::uint64_t TocOffset = PayloadCursor;
	std::uint64_t       TocBytes  = 0;
	for (const FLayout& Item : Layout)
	{
		TocBytes += KPakTocFixedBytes + static_cast<std::uint64_t>(Item.Path.size());
	}

	OutImage.reserve(static_cast<std::size_t>(TocOffset + TocBytes));
	OutImage.insert(OutImage.end(), KPakMagic.begin(), KPakMagic.end());
	AppendU32(OutImage, KPakVersion);
	AppendU32(OutImage, 0); // Flags: v1 is uncompressed
	AppendU32(OutImage, static_cast<std::uint32_t>(Layout.size()));
	AppendU64(OutImage, TocOffset);
	AppendU64(OutImage, TocBytes);

	for (std::size_t Index = 0; Index < Layout.size(); ++Index)
	{
		const std::vector<std::byte>& Bytes = Entries[Index].Bytes;
		OutImage.insert(OutImage.end(), Bytes.begin(), Bytes.end());
	}

	for (const FLayout& Item : Layout)
	{
		AppendU32(OutImage, static_cast<std::uint32_t>(Item.Path.size()));
		for (const char Character : Item.Path)
		{
			OutImage.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(Character)));
		}
		AppendU64(OutImage, Item.DataOffset);
		AppendU64(OutImage, Item.DataSize);
		AppendU32(OutImage, KPakCompressionNone);
		AppendU64(OutImage, Item.Checksum);
	}

	return OutImage.size() == static_cast<std::size_t>(TocOffset + TocBytes);
}

/// @brief Parses a complete in-memory `.mpak` image (header + TOC; the payload is not copied).
[[nodiscard]] inline bool ParsePakImage(std::span<const std::byte> Image, FPakHeader& OutHeader,
	std::unordered_map<std::string, FPakEntry>& OutEntries)
{
	if (!ParsePakHeader(Image, OutHeader, static_cast<std::uint64_t>(Image.size())))
	{
		return false;
	}
	const std::span<const std::byte> Toc = Image.subspan(static_cast<std::size_t>(OutHeader.TocOffset),
		static_cast<std::size_t>(OutHeader.TocBytes));
	return ParsePakToc(Toc, static_cast<std::uint64_t>(Image.size()), OutHeader.EntryCount, OutEntries);
}

} // namespace VFSDetail
} // namespace Maho
