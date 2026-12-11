/// @file
/// @brief `MHSL` v1 -- the Maho SHADER LIBRARY binary container: the ONE file a shipped build reads to
///        turn a `FProgramKey` into SPIR-V, and the ONE file `MahoShaderCook` writes.
///
/// ## Why a hand-written fixed-width container (and not a serialized struct)
///
/// A shader library is a multi-megabyte asset that crosses a tool boundary: C++ writes it, a cook
/// tool writes it, and an audit script (Python, per the A11 requirement) has to be able to READ it
/// without linking the engine. That rules out `memcpy` of a `struct`:
///
///   - a struct's layout depends on the compiler's padding rules, so `sizeof` is not a contract;
///   - a pointer or a `std::string` in the struct would put a heap address in the file;
///   - a field added later silently changes every offset.
///
/// Every field below is therefore written and read EXPLICITLY, byte by byte, little-endian, at a fixed
/// offset. The constants (`KShaderLibraryHeaderBytes == 64`, ...) are `static_assert`ed against the sum
/// of the field widths, so the two can never drift.
///
/// ## Layout (all offsets absolute from the start of the file)
///
/// ```text
///  +0                       Header                                    64 B
///  +64                      PlatformSection[PlatformCount]            56 B each, ascending Platform
///  +64 + 56*PlatformCount   (per platform, in the same ascending order)
///                             Catalog [CatalogCount]                 40 B each, ascending (IdHash, Stage,
///                                                                     DefinesHash)
///                             BlobEntries [EntryCount]               32 B each, ascending Key
///                             Blob bytes                             ByteSize per entry, 4-byte aligned
/// ```
///
/// ## Integrity
///
/// Two truncated SHA-256 (`SHA256_64`, see `Shader/ContentHash.h`) checks:
///
///   - `HeaderHash64` over the 56 header bytes that are not the checksum field;
///   - `SectionHash64` over the platform section's 48 non-checksum bytes **plus that platform's ENTIRE
///     blob payload region** (`[BlobOffset, BlobOffset + BlobBytes)`).
///
/// The second half is what makes a byte flip inside a SPIR-V module a LOAD ERROR rather than a
/// silently-wrong shader: the catalog and blob TABLES are covered by their range / ordering / key rules,
/// and the PAYLOAD is covered by the digest. Both checks are computed over the record with the checksum
/// field itself EXCLUDED, so a writer never has to zero its own output and a reader needs no second pass.
///
/// A truncated file cannot be read past its end either: every offset/length pair is validated against
/// `TotalBytes` before a single word is copied.
///
/// ## The catalog is 40 bytes ON PURPOSE
///
/// `docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md` §2.2 settled the F7 defect where
/// `Stage` was smuggled into the `IdHash` input: the entry stores `Stage` EXPLICITLY (40 B), and the
/// sort key is `(IdHash, Stage, DefinesHash)`. Two programs with the same id, the same defines and
/// different stages are two distinct, adjacent, printable rows.
#pragma once

#include <Shader/ContentHash.h>
#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderProgramKey.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The frozen dimensions
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `'M','H','S','L'` read as a little-endian `uint32` (`0x4C53484D`).
inline constexpr std::uint32_t KShaderLibraryMagic = 0x4C53484Du;

/// @brief The container version this header reads and writes.
inline constexpr std::uint16_t KShaderLibraryVersion = 1u;

/// @brief The header's fixed size.
inline constexpr std::uint16_t KShaderLibraryHeaderBytes = 64u;

/// @brief One platform section.
inline constexpr std::uint32_t KShaderLibrarySectionBytes = 56u;

/// @brief One catalog entry (`IdHash`, `DefinesHash`, `Key`, explicit `Stage` + reserved).
inline constexpr std::uint32_t KShaderLibraryCatalogEntryBytes = 40u;

/// @brief One blob entry (`Key`, offset, size, program type, stage + reserved).
inline constexpr std::uint32_t KShaderLibraryBlobEntryBytes = 32u;

// The field widths below are the contract. These `static_assert`s make the constants and the actual
// serialization code impossible to drift apart.
static_assert(4u + 2u + 2u + 4u + 8u + 8u + 4u + 4u + 8u + 8u + 12u == KShaderLibraryHeaderBytes,
	"the MHSL header fields must sum to exactly 64 bytes");
static_assert(1u + 7u + 4u + 4u + 8u + 8u + 8u + 8u + 8u == KShaderLibrarySectionBytes,
	"the MHSL platform section fields must sum to exactly 56 bytes");
static_assert(8u + 8u + 16u + 1u + 7u == KShaderLibraryCatalogEntryBytes,
	"the MHSL catalog entry fields must sum to exactly 40 bytes");
static_assert(16u + 8u + 4u + 1u + 1u + 2u == KShaderLibraryBlobEntryBytes,
	"the MHSL blob entry fields must sum to exactly 32 bytes");

/// @brief Bytes actually reserved in the header after `TotalBytes` (the field list sums to 52, so the
///        reservation is 12 -- `KShaderLibraryHeaderBytes` is the authoritative 64).
inline constexpr std::uint32_t KShaderLibraryHeaderReservedBytes = 12u;

/// @brief Bytes reserved in a platform section after `Reserved[7]`.
inline constexpr std::uint32_t KShaderLibrarySectionReservedBytes = 7u;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The records
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which KIND of program a blob belongs to. (Named `ProgramType`, never `Kind` -- R9.)
enum class EShaderProgramEntryType : std::uint8_t
{
	/// @brief A built-in program registered by a `ShaderCatalog` (engine or project).
	Builtin = 0,

	/// @brief A material permutation baked by `MaterialCompiler`.
	Material = 1,
};

/// @brief Human-readable program-entry type name (`"Builtin"` / `"Material"`).
[[nodiscard]] constexpr const char* ToString(EShaderProgramEntryType Type) noexcept
{
	switch (Type)
	{
	case EShaderProgramEntryType::Builtin:  return "Builtin";
	case EShaderProgramEntryType::Material: return "Material";
	}
	return "Unknown";
}

/// @brief The `MHSL` header, as a value (the file's first 64 bytes).
struct FShaderLibraryHeader
{
	std::uint32_t Magic            = KShaderLibraryMagic;
	std::uint16_t Version          = KShaderLibraryVersion;
	std::uint16_t HeaderBytes      = KShaderLibraryHeaderBytes;
	std::uint32_t PlatformCount    = 0;
	std::uint64_t ShaderRevision   = 0;
	std::uint64_t ToolchainDigest64 = 0;
	std::uint32_t CompilerAbi      = 0;
	std::uint32_t Flags            = 0;
	std::uint64_t HeaderHash64     = 0;
	std::uint64_t TotalBytes       = 0;
	std::array<std::uint8_t, KShaderLibraryHeaderReservedBytes> Reserved{};
};

/// @brief One platform's directory record (the file's per-platform 56-byte section).
struct FShaderLibraryPlatformSection
{
	EShaderPlatformType Platform = EShaderPlatformType::Vulkan11;
	std::array<std::uint8_t, KShaderLibrarySectionReservedBytes> Reserved{};
	std::uint32_t CatalogCount  = 0;
	std::uint32_t EntryCount    = 0;
	std::uint64_t CatalogOffset = 0;
	std::uint64_t EntriesOffset = 0;
	std::uint64_t BlobOffset    = 0;
	std::uint64_t BlobBytes     = 0;
	std::uint64_t SectionHash64 = 0;
};

/// @brief One `(IdHash, Stage, DefinesHash) -> Key` catalog row (40 B, `Stage` EXPLICIT).
struct FShaderLibraryCatalogEntry
{
	std::uint64_t IdHash      = 0;
	std::uint64_t DefinesHash = 0;
	FProgramKey   Key{};
	EShaderStageType Stage    = EShaderStageType::Vertex;
	std::array<std::uint8_t, 7> Reserved{};

	/// @brief The frozen sort key: `(IdHash, Stage, DefinesHash)`, strictly ascending.
	[[nodiscard]] constexpr bool operator<(const FShaderLibraryCatalogEntry& Rhs) const noexcept
	{
		if (IdHash != Rhs.IdHash)
		{
			return IdHash < Rhs.IdHash;
		}
		const std::uint8_t StageValue     = static_cast<std::uint8_t>(Stage);
		const std::uint8_t RhsStageValue  = static_cast<std::uint8_t>(Rhs.Stage);
		if (StageValue != RhsStageValue)
		{
			return StageValue < RhsStageValue;
		}
		return DefinesHash < Rhs.DefinesHash;
	}

	[[nodiscard]] constexpr bool operator==(const FShaderLibraryCatalogEntry&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FShaderLibraryCatalogEntry&) const noexcept = default;
};

/// @brief One blob row: where a key's SPIR-V words live (32 B).
struct FShaderLibraryBlobEntry
{
	FProgramKey Key{};
	std::uint64_t ByteOffset = 0;
	std::uint32_t ByteSize   = 0;
	EShaderProgramEntryType ProgramType = EShaderProgramEntryType::Builtin;
	EShaderStageType Stage   = EShaderStageType::Vertex;
	std::array<std::uint8_t, 2> Reserved{};

	[[nodiscard]] constexpr bool operator<(const FShaderLibraryBlobEntry& Rhs) const noexcept
	{
		return Key < Rhs.Key;
	}
	[[nodiscard]] constexpr bool operator==(const FShaderLibraryBlobEntry&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FShaderLibraryBlobEntry&) const noexcept = default;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The load-error vocabulary (a reader NEVER guesses; every rejection has a name)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

enum class EShaderLibraryLoadErrorType : std::uint8_t
{
	/// @brief The image is legal.
	None = 0,

	/// @brief Shorter than the 64-byte header.
	TooSmall,

	/// @brief `Magic` is not `'MHSL'`.
	BadMagic,

	/// @brief `Version` is not `KShaderLibraryVersion`.
	UnsupportedVersion,

	/// @brief `HeaderBytes` is not 64 (a layout this reader does not know).
	BadHeaderBytes,

	/// @brief `HeaderHash64` does not match the header bytes.
	HeaderHashMismatch,

	/// @brief `TotalBytes` is not the image's actual size (truncated or padded).
	TotalBytesMismatch,

	/// @brief `PlatformCount` is zero or larger than the number of known platforms.
	BadPlatformCount,

	/// @brief A section names a platform value this build does not know.
	UnsupportedPlatform,

	/// @brief Sections are not in strictly ascending platform order (or a platform repeats).
	PlatformOrder,

	/// @brief A section's catalog / blob range lies outside the image.
	SectionOutOfRange,

	/// @brief A section's `SectionHash64` does not match its bytes.
	SectionHashMismatch,

	/// @brief A catalog range lies outside the image, or its byte count is not a multiple of 40.
	CatalogOutOfRange,

	/// @brief Catalog rows are not strictly ascending by `(IdHash, Stage, DefinesHash)`.
	CatalogOrder,

	/// @brief A catalog row's `Stage` is not a known stage.
	CatalogStageInvalid,

	/// @brief A catalog row's key has no blob entry (the library would resolve to a hole).
	CatalogKeyMissing,

	/// @brief A blob range lies outside the image, or its byte count is not a multiple of 32.
	BlobOutOfRange,

	/// @brief Blob rows are not strictly ascending by `Key`.
	BlobOrder,

	/// @brief A blob row's `Stage` is not a known stage.
	BlobStageInvalid,

	/// @brief A blob row's `ProgramType` is not a known value.
	BlobTypeInvalid,

	/// @brief A blob's payload is not a whole number of 32-bit words, or its offset is not 4-aligned.
	BlobAlignment,

	/// @brief Blob payload ranges overlap or are not ascending.
	BlobOverlap,
};

/// @brief Human-readable load-error name (the label a test asserts and an operator reads).
[[nodiscard]] constexpr const char* ToString(EShaderLibraryLoadErrorType Error) noexcept
{
	switch (Error)
	{
	case EShaderLibraryLoadErrorType::None:               return "None";
	case EShaderLibraryLoadErrorType::TooSmall:           return "TooSmall";
	case EShaderLibraryLoadErrorType::BadMagic:           return "BadMagic";
	case EShaderLibraryLoadErrorType::UnsupportedVersion: return "UnsupportedVersion";
	case EShaderLibraryLoadErrorType::BadHeaderBytes:     return "BadHeaderBytes";
	case EShaderLibraryLoadErrorType::HeaderHashMismatch: return "HeaderHashMismatch";
	case EShaderLibraryLoadErrorType::TotalBytesMismatch: return "TotalBytesMismatch";
	case EShaderLibraryLoadErrorType::BadPlatformCount:   return "BadPlatformCount";
	case EShaderLibraryLoadErrorType::UnsupportedPlatform:return "UnsupportedPlatform";
	case EShaderLibraryLoadErrorType::PlatformOrder:      return "PlatformOrder";
	case EShaderLibraryLoadErrorType::SectionOutOfRange:  return "SectionOutOfRange";
	case EShaderLibraryLoadErrorType::SectionHashMismatch:return "SectionHashMismatch";
	case EShaderLibraryLoadErrorType::CatalogOutOfRange:  return "CatalogOutOfRange";
	case EShaderLibraryLoadErrorType::CatalogOrder:       return "CatalogOrder";
	case EShaderLibraryLoadErrorType::CatalogStageInvalid:return "CatalogStageInvalid";
	case EShaderLibraryLoadErrorType::CatalogKeyMissing:  return "CatalogKeyMissing";
	case EShaderLibraryLoadErrorType::BlobOutOfRange:     return "BlobOutOfRange";
	case EShaderLibraryLoadErrorType::BlobOrder:          return "BlobOrder";
	case EShaderLibraryLoadErrorType::BlobStageInvalid:   return "BlobStageInvalid";
	case EShaderLibraryLoadErrorType::BlobTypeInvalid:    return "BlobTypeInvalid";
	case EShaderLibraryLoadErrorType::BlobAlignment:      return "BlobAlignment";
	case EShaderLibraryLoadErrorType::BlobOverlap:        return "BlobOverlap";
	}
	return "Unknown";
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Explicit little-endian field access (the reason `memcpy struct` is impossible here)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace ShaderLibraryDetail
{

[[nodiscard]] inline std::uint8_t ReadU8(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return std::to_integer<std::uint8_t>(Bytes[Offset]);
}

[[nodiscard]] inline std::uint16_t ReadU16(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(Bytes[Offset]))
		| static_cast<std::uint16_t>(
			static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 1u])) << 8u);
}

[[nodiscard]] inline std::uint32_t ReadU32(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	std::uint32_t Value = 0;
	for (std::uint32_t Index = 0; Index < 4u; ++Index)
	{
		Value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + Index]))
			<< (Index * 8u);
	}
	return Value;
}

[[nodiscard]] inline std::uint64_t ReadU64(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	std::uint64_t Value = 0;
	for (std::uint32_t Index = 0; Index < 8u; ++Index)
	{
		Value |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(Bytes[Offset + Index]))
			<< (Index * 8u);
	}
	return Value;
}

inline void WriteU8(std::span<std::byte> Bytes, std::size_t Offset, std::uint8_t Value) noexcept
{
	Bytes[Offset] = static_cast<std::byte>(Value);
}

inline void WriteU16(std::span<std::byte> Bytes, std::size_t Offset, std::uint16_t Value) noexcept
{
	for (std::uint32_t Index = 0; Index < 2u; ++Index)
	{
		Bytes[Offset + Index] = static_cast<std::byte>((Value >> (Index * 8u)) & 0xFFu);
	}
}

inline void WriteU32(std::span<std::byte> Bytes, std::size_t Offset, std::uint32_t Value) noexcept
{
	for (std::uint32_t Index = 0; Index < 4u; ++Index)
	{
		Bytes[Offset + Index] = static_cast<std::byte>((Value >> (Index * 8u)) & 0xFFu);
	}
}

inline void WriteU64(std::span<std::byte> Bytes, std::size_t Offset, std::uint64_t Value) noexcept
{
	for (std::uint32_t Index = 0; Index < 8u; ++Index)
	{
		Bytes[Offset + Index] = static_cast<std::byte>((Value >> (Index * 8u)) & 0xFFu);
	}
}

inline void WriteZeros(std::span<std::byte> Bytes, std::size_t Offset, std::size_t Count) noexcept
{
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		Bytes[Offset + Index] = static_cast<std::byte>(0);
	}
}

/// @brief `SHA256_64` over `Bytes[0, ExcludedOffset)` ++ `Bytes[ExcludedOffset + 8, Size)`.
///
/// The checksum field is EXCLUDED (not zeroed in place), so the digest is a pure function of the record
/// and a writer never has to mutate its own output buffer twice.
[[nodiscard]] inline std::uint64_t Hash64Excluding(std::span<const std::byte> Bytes,
	std::size_t ExcludedOffset) noexcept
{
	FContentHasher Hasher;
	Hasher.AppendBytes(Bytes.data(), ExcludedOffset);
	const std::size_t TailBegin = ExcludedOffset + 8u;
	Hasher.AppendBytes(Bytes.data() + TailBegin, Bytes.size() - TailBegin);
	return Hasher.Finalize64();
}

/// @brief The platform section's checksum: its 48 non-checksum bytes PLUS its whole blob payload region.
///
/// Covering the payload is what turns "somebody flipped a byte in one SPIR-V module" into a load error
/// instead of a shader that renders garbage: the tables are protected by their ordering / range / key
/// rules and the payload by this digest, so every byte of a platform's data is accounted for exactly once.
[[nodiscard]] inline std::uint64_t Hash64OfSectionAndBlobs(std::span<const std::byte> Image,
	std::size_t SectionOffset, std::uint64_t BlobOffset, std::uint64_t BlobBytes) noexcept
{
	FContentHasher Hasher;
	Hasher.AppendBytes(Image.data() + SectionOffset, 48u);
	if (BlobBytes > 0u)
	{
		Hasher.AppendBytes(Image.data() + static_cast<std::size_t>(BlobOffset),
			static_cast<std::size_t>(BlobBytes));
	}
	return Hasher.Finalize64();
}

/// @brief Serializes `Header` into exactly 64 bytes (the checksum field is written from the value).
inline void SerializeHeader(const FShaderLibraryHeader& Header, std::span<std::byte> Out) noexcept
{
	std::size_t Offset = 0;
	WriteU32(Out, Offset, Header.Magic);                              Offset += 4u;
	WriteU16(Out, Offset, Header.Version);                            Offset += 2u;
	WriteU16(Out, Offset, Header.HeaderBytes);                        Offset += 2u;
	WriteU32(Out, Offset, Header.PlatformCount);                      Offset += 4u;
	WriteU64(Out, Offset, Header.ShaderRevision);                     Offset += 8u;
	WriteU64(Out, Offset, Header.ToolchainDigest64);                  Offset += 8u;
	WriteU32(Out, Offset, Header.CompilerAbi);                        Offset += 4u;
	WriteU32(Out, Offset, Header.Flags);                             Offset += 4u;
	WriteU64(Out, Offset, Header.HeaderHash64);                       Offset += 8u;
	WriteU64(Out, Offset, Header.TotalBytes);                         Offset += 8u;
	for (const std::uint8_t Byte : Header.Reserved)
	{
		WriteU8(Out, Offset, Byte);
		++Offset;
	}
}

/// @brief Reads the 64 header bytes into `OutHeader` (no validation).
inline void DeserializeHeader(std::span<const std::byte> Bytes, FShaderLibraryHeader& OutHeader) noexcept
{
	std::size_t Offset = 0;
	OutHeader.Magic            = ReadU32(Bytes, Offset); Offset += 4u;
	OutHeader.Version          = ReadU16(Bytes, Offset); Offset += 2u;
	OutHeader.HeaderBytes      = ReadU16(Bytes, Offset); Offset += 2u;
	OutHeader.PlatformCount    = ReadU32(Bytes, Offset); Offset += 4u;
	OutHeader.ShaderRevision   = ReadU64(Bytes, Offset); Offset += 8u;
	OutHeader.ToolchainDigest64 = ReadU64(Bytes, Offset); Offset += 8u;
	OutHeader.CompilerAbi      = ReadU32(Bytes, Offset); Offset += 4u;
	OutHeader.Flags            = ReadU32(Bytes, Offset); Offset += 4u;
	OutHeader.HeaderHash64     = ReadU64(Bytes, Offset); Offset += 8u;
	OutHeader.TotalBytes       = ReadU64(Bytes, Offset); Offset += 8u;
	for (std::uint32_t Index = 0; Index < KShaderLibraryHeaderReservedBytes; ++Index)
	{
		OutHeader.Reserved[Index] = ReadU8(Bytes, Offset);
		++Offset;
	}
}

/// @brief Serializes one platform section into exactly 56 bytes.
inline void SerializeSection(const FShaderLibraryPlatformSection& Section, std::span<std::byte> Out) noexcept
{
	std::size_t Offset = 0;
	WriteU8(Out, Offset, static_cast<std::uint8_t>(Section.Platform));  ++Offset;
	for (std::uint32_t Index = 0; Index < KShaderLibrarySectionReservedBytes; ++Index)
	{
		WriteU8(Out, Offset, Section.Reserved[Index]);
		++Offset;
	}
	WriteU32(Out, Offset, Section.CatalogCount);                        Offset += 4u;
	WriteU32(Out, Offset, Section.EntryCount);                          Offset += 4u;
	WriteU64(Out, Offset, Section.CatalogOffset);                       Offset += 8u;
	WriteU64(Out, Offset, Section.EntriesOffset);                       Offset += 8u;
	WriteU64(Out, Offset, Section.BlobOffset);                          Offset += 8u;
	WriteU64(Out, Offset, Section.BlobBytes);                           Offset += 8u;
	WriteU64(Out, Offset, Section.SectionHash64);                       Offset += 8u;
}

/// @brief Reads one 56-byte platform section.
inline void DeserializeSection(std::span<const std::byte> Bytes, FShaderLibraryPlatformSection& Out) noexcept
{
	std::size_t Offset = 0;
	Out.Platform = static_cast<EShaderPlatformType>(ReadU8(Bytes, Offset)); ++Offset;
	for (std::uint32_t Index = 0; Index < KShaderLibrarySectionReservedBytes; ++Index)
	{
		Out.Reserved[Index] = ReadU8(Bytes, Offset);
		++Offset;
	}
	Out.CatalogCount  = ReadU32(Bytes, Offset); Offset += 4u;
	Out.EntryCount    = ReadU32(Bytes, Offset); Offset += 4u;
	Out.CatalogOffset = ReadU64(Bytes, Offset); Offset += 8u;
	Out.EntriesOffset = ReadU64(Bytes, Offset); Offset += 8u;
	Out.BlobOffset    = ReadU64(Bytes, Offset); Offset += 8u;
	Out.BlobBytes     = ReadU64(Bytes, Offset); Offset += 8u;
	Out.SectionHash64 = ReadU64(Bytes, Offset);
}

/// @brief Serializes one catalog entry into exactly 40 bytes.
inline void SerializeCatalogEntry(const FShaderLibraryCatalogEntry& Entry,
	std::span<std::byte> Out) noexcept
{
	std::size_t Offset = 0;
	WriteU64(Out, Offset, Entry.IdHash);                                Offset += 8u;
	WriteU64(Out, Offset, Entry.DefinesHash);                           Offset += 8u;
	WriteU64(Out, Offset, Entry.Key.High);                              Offset += 8u;
	WriteU64(Out, Offset, Entry.Key.Low);                               Offset += 8u;
	WriteU8(Out, Offset, static_cast<std::uint8_t>(Entry.Stage));       ++Offset;
	for (const std::uint8_t Byte : Entry.Reserved)
	{
		WriteU8(Out, Offset, Byte);
		++Offset;
	}
}

/// @brief Reads one 40-byte catalog entry.
inline void DeserializeCatalogEntry(std::span<const std::byte> Bytes,
	FShaderLibraryCatalogEntry& Out) noexcept
{
	std::size_t Offset = 0;
	Out.IdHash      = ReadU64(Bytes, Offset); Offset += 8u;
	Out.DefinesHash = ReadU64(Bytes, Offset); Offset += 8u;
	Out.Key.High    = ReadU64(Bytes, Offset); Offset += 8u;
	Out.Key.Low     = ReadU64(Bytes, Offset); Offset += 8u;
	Out.Stage       = static_cast<EShaderStageType>(ReadU8(Bytes, Offset)); ++Offset;
	for (std::uint32_t Index = 0; Index < 7u; ++Index)
	{
		Out.Reserved[Index] = ReadU8(Bytes, Offset);
		++Offset;
	}
}

/// @brief Serializes one blob entry into exactly 32 bytes.
inline void SerializeBlobEntry(const FShaderLibraryBlobEntry& Entry, std::span<std::byte> Out) noexcept
{
	std::size_t Offset = 0;
	WriteU64(Out, Offset, Entry.Key.High);                              Offset += 8u;
	WriteU64(Out, Offset, Entry.Key.Low);                               Offset += 8u;
	WriteU64(Out, Offset, Entry.ByteOffset);                            Offset += 8u;
	WriteU32(Out, Offset, Entry.ByteSize);                              Offset += 4u;
	WriteU8(Out, Offset, static_cast<std::uint8_t>(Entry.ProgramType)); ++Offset;
	WriteU8(Out, Offset, static_cast<std::uint8_t>(Entry.Stage));       ++Offset;
	for (const std::uint8_t Byte : Entry.Reserved)
	{
		WriteU8(Out, Offset, Byte);
		++Offset;
	}
}

/// @brief Reads one 32-byte blob entry.
inline void DeserializeBlobEntry(std::span<const std::byte> Bytes, FShaderLibraryBlobEntry& Out) noexcept
{
	std::size_t Offset = 0;
	Out.Key.High    = ReadU64(Bytes, Offset); Offset += 8u;
	Out.Key.Low     = ReadU64(Bytes, Offset); Offset += 8u;
	Out.ByteOffset  = ReadU64(Bytes, Offset); Offset += 8u;
	Out.ByteSize    = ReadU32(Bytes, Offset); Offset += 4u;
	Out.ProgramType = static_cast<EShaderProgramEntryType>(ReadU8(Bytes, Offset)); ++Offset;
	Out.Stage       = static_cast<EShaderStageType>(ReadU8(Bytes, Offset)); ++Offset;
	for (std::uint32_t Index = 0; Index < 2u; ++Index)
	{
		Out.Reserved[Index] = ReadU8(Bytes, Offset);
		++Offset;
	}
}

/// @brief `ByteOffset + ByteSize` fits the image without overflowing a `uint64`.
[[nodiscard]] inline bool RangeFits(std::uint64_t Offset, std::uint64_t Size,
	std::uint64_t Total) noexcept
{
	return Offset <= Total && Size <= Total && (Offset + Size) <= Total;
}

} // namespace ShaderLibraryDetail

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The writer (deterministic, de-duplicating, byte-for-byte reproducible)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds a `MHSL` v1 image.
///
/// Three properties make the output a cache-friendly artefact rather than "some bytes":
///
///   1. **Blob de-duplication by `Key`.** Two catalog rows that resolve to the same program store ONE
///      blob; the blob table is a `std::map` keyed by `FProgramKey`, so "the same key twice" cannot even
///      be represented twice.
///   2. **Strict ordering.** Catalog rows are sorted by `(IdHash, Stage, DefinesHash)`, blob rows by
///      `Key`, platforms by `EShaderPlatformType`. Sorting happens in `Write()`, so callers never have
///      to add rows in order.
///   3. **Determinism.** The same inputs produce the same bytes -- there is no timestamp, no path, no
///      hash of an unordered container. A cook can therefore diff two runs, and a test can compare them.
class FShaderLibraryWriter
{
public:
	/// @brief The payload of one blob: the SPIR-V words plus their identity.
	struct FBlobInput
	{
		std::vector<std::uint32_t> Words;
		EShaderStageType       Stage       = EShaderStageType::Vertex;
		EShaderProgramEntryType ProgramType = EShaderProgramEntryType::Builtin;
	};

	/// @brief The empty writer (`Write` refuses until a revision / toolchain has been declared).
	FShaderLibraryWriter() = default;

	/// @brief Clears every platform and restarts with the given build identity.
	void Reset(std::uint64_t ShaderRevision, std::uint64_t ToolchainDigest64,
		std::uint32_t CompilerAbi = 0, std::uint32_t Flags = 0)
	{
		Header = FShaderLibraryHeader{};
		Header.ShaderRevision    = ShaderRevision;
		Header.ToolchainDigest64 = ToolchainDigest64;
		Header.CompilerAbi       = CompilerAbi;
		Header.Flags             = Flags;
		for (FPlatformData& Data : PlatformData)
		{
			Data.Blobs.clear();
			Data.Catalog.clear();
		}
	}

	/// @brief Adds (or keeps the first copy of) one blob. Re-adding the SAME key is a no-op.
	/// @return `false` for an empty word list (there is nothing to acquire later).
	[[nodiscard]] bool AddBlob(EShaderPlatformType Platform, const FProgramKey& Key,
		EShaderStageType Stage, EShaderProgramEntryType ProgramType,
		std::span<const std::uint32_t> Words)
	{
		if (!Key.IsValid() || Words.empty())
		{
			return false;
		}
		FPlatformData& Data = PlatformData[static_cast<std::uint8_t>(Platform)];
		if (Data.Blobs.contains(Key))
		{
			return true;
		}
		FBlobInput Input;
		Input.Words.assign(Words.begin(), Words.end());
		Input.Stage       = Stage;
		Input.ProgramType = ProgramType;
		Data.Blobs.emplace(Key, std::move(Input));
		return true;
	}

	/// @brief Adds one catalog row. Identical rows collapse; a CONFLICTING row is refused.
	///
	/// "Conflicting" means the same `(IdHash, Stage, DefinesHash)` resolving to two different keys --
	/// a hash collision or a cook bug, and either way not something a reader could disambiguate.
	/// @return `false` for an invalid key or a conflicting duplicate.
	[[nodiscard]] bool AddCatalogEntry(EShaderPlatformType Platform, std::uint64_t IdHash,
		std::uint64_t DefinesHash, const FProgramKey& Key, EShaderStageType Stage)
	{
		if (!Key.IsValid())
		{
			return false;
		}
		FPlatformData& Data = PlatformData[static_cast<std::uint8_t>(Platform)];
		FShaderLibraryCatalogEntry Entry{};
		Entry.IdHash      = IdHash;
		Entry.DefinesHash = DefinesHash;
		Entry.Key         = Key;
		Entry.Stage       = Stage;
		for (const FShaderLibraryCatalogEntry& Existing : Data.Catalog)
		{
			if (Existing.IdHash == IdHash && Existing.DefinesHash == DefinesHash
				&& Existing.Stage == Stage)
			{
				return Existing.Key == Key;
			}
		}
		Data.Catalog.push_back(Entry);
		return true;
	}

	[[nodiscard]] std::uint32_t GetBlobCount(EShaderPlatformType Platform) const
	{
		return static_cast<std::uint32_t>(PlatformData[static_cast<std::uint8_t>(Platform)].Blobs.size());
	}

	[[nodiscard]] std::uint32_t GetCatalogCount(EShaderPlatformType Platform) const
	{
		return static_cast<std::uint32_t>(PlatformData[static_cast<std::uint8_t>(Platform)].Catalog.size());
	}

	/// @brief Serializes everything into `OutBytes` (replaced).
	/// @return `false` when there is nothing to write, when a catalog row has no blob, or when two rows
	///         still collide on `(IdHash, Stage, DefinesHash)`.
	[[nodiscard]] bool Write(std::vector<std::byte>& OutBytes) const
	{
		OutBytes.clear();

		// ── 1) Assemble the per-platform tables in PLATFORM ORDER ────────────────────────────────
		struct FPrepared
		{
			FShaderLibraryPlatformSection Section;
			std::vector<FShaderLibraryCatalogEntry> Catalog;
			std::vector<FShaderLibraryBlobEntry> Blobs;
			std::vector<const FBlobInput*> BlobOrder;
		};
		std::vector<FPrepared> Prepared;

		for (std::uint32_t PlatformIndex = 0; PlatformIndex < KShaderPlatformTypeCount; ++PlatformIndex)
		{
			const FPlatformData& Data = PlatformData[PlatformIndex];
			if (Data.Blobs.empty() && Data.Catalog.empty())
			{
				continue;
			}
			FPrepared Entry{};
			Entry.Section.Platform = static_cast<EShaderPlatformType>(PlatformIndex);

			// Catalog: sorted, then a strict-adjacency check (two rows may not share the sort key).
			Entry.Catalog.assign(Data.Catalog.begin(), Data.Catalog.end());
			std::sort(Entry.Catalog.begin(), Entry.Catalog.end());
			for (std::size_t Index = 1; Index < Entry.Catalog.size(); ++Index)
			{
				const FShaderLibraryCatalogEntry& Previous = Entry.Catalog[Index - 1u];
				const FShaderLibraryCatalogEntry& Current  = Entry.Catalog[Index];
				if (Previous.IdHash == Current.IdHash && Previous.DefinesHash == Current.DefinesHash
					&& Previous.Stage == Current.Stage)
				{
					return false;
				}
			}
			// Every catalog row must resolve to a blob in this platform's table.
			for (const FShaderLibraryCatalogEntry& Row : Entry.Catalog)
			{
				if (!Data.Blobs.contains(Row.Key))
				{
					return false;
				}
			}

			// Blobs: the map is already ordered by key, so the table order IS the sort order.
			Entry.BlobOrder.reserve(Data.Blobs.size());
			for (const auto& Pair : Data.Blobs)
			{
				const FBlobInput& Input = Pair.second;
				FShaderLibraryBlobEntry Row{};
				Row.Key         = Pair.first;
				Row.ByteSize    = static_cast<std::uint32_t>(Input.Words.size() * 4u);
				Row.ProgramType = Input.ProgramType;
				Row.Stage       = Input.Stage;
				Entry.Blobs.push_back(Row);
				Entry.BlobOrder.push_back(&Input);
			}

			Prepared.push_back(std::move(Entry));
		}

		if (Prepared.empty())
		{
			return false;
		}

		// ── 2) Lay the file out: header, all sections, then per platform catalog / blobs / payload ─
		std::uint64_t Cursor = KShaderLibraryHeaderBytes
			+ static_cast<std::uint64_t>(KShaderLibrarySectionBytes) * Prepared.size();
		for (FPrepared& Entry : Prepared)
		{
			Entry.Section.CatalogCount  = static_cast<std::uint32_t>(Entry.Catalog.size());
			Entry.Section.EntryCount    = static_cast<std::uint32_t>(Entry.Blobs.size());
			Entry.Section.CatalogOffset = Cursor;
			Cursor += static_cast<std::uint64_t>(KShaderLibraryCatalogEntryBytes) * Entry.Catalog.size();
			Entry.Section.EntriesOffset = Cursor;
			Cursor += static_cast<std::uint64_t>(KShaderLibraryBlobEntryBytes) * Entry.Blobs.size();
			// Blob payload is 4-byte aligned because `Cursor` is a sum of 8/40/32-byte records.
			Entry.Section.BlobOffset = Cursor;
			std::uint64_t PayloadBytes = 0;
			for (FShaderLibraryBlobEntry& Row : Entry.Blobs)
			{
				Row.ByteOffset = Cursor + PayloadBytes;
				PayloadBytes += static_cast<std::uint64_t>(Row.ByteSize);
			}
			Entry.Section.BlobBytes = PayloadBytes;
			Cursor += PayloadBytes;
		}

		const std::uint64_t TotalBytes = Cursor;
		OutBytes.assign(static_cast<std::size_t>(TotalBytes), std::byte{ 0 });
		std::span<std::byte> Out(OutBytes.data(), OutBytes.size());

		// ── 3) Header (the checksum is computed over the record with its own field excluded) ──────
		FShaderLibraryHeader FileHeader = this->Header;
		FileHeader.Magic         = KShaderLibraryMagic;
		FileHeader.Version       = KShaderLibraryVersion;
		FileHeader.HeaderBytes   = KShaderLibraryHeaderBytes;
		FileHeader.PlatformCount = static_cast<std::uint32_t>(Prepared.size());
		FileHeader.TotalBytes    = TotalBytes;
		FileHeader.HeaderHash64  = 0;
		ShaderLibraryDetail::SerializeHeader(FileHeader, Out.first(KShaderLibraryHeaderBytes));
		FileHeader.HeaderHash64 = ShaderLibraryDetail::Hash64Excluding(
			Out.first(KShaderLibraryHeaderBytes), 36u);
		ShaderLibraryDetail::SerializeHeader(FileHeader, Out.first(KShaderLibraryHeaderBytes));

		// ── 4) Sections, then each platform's tables and payload ─────────────────────────────────
		//
		// The section table is written ONCE without its checksum (so the offsets are already final), the
		// tables and payload are written, and only then is each section's `SectionHash64` computed over
		// `section[0, 48) ‖ blob payload` and re-serialized. That ordering is what lets the payload be
		// covered by a field that lives in the section.
		for (std::size_t Index = 0; Index < Prepared.size(); ++Index)
		{
			const std::size_t SectionOffset =
				KShaderLibraryHeaderBytes + static_cast<std::size_t>(KShaderLibrarySectionBytes) * Index;
			ShaderLibraryDetail::SerializeSection(Prepared[Index].Section,
				Out.subspan(SectionOffset, KShaderLibrarySectionBytes));
		}

		for (std::size_t Index = 0; Index < Prepared.size(); ++Index)
		{
			FPrepared& Entry = Prepared[Index];
			for (std::size_t RowIndex = 0; RowIndex < Entry.Catalog.size(); ++RowIndex)
			{
				ShaderLibraryDetail::SerializeCatalogEntry(Entry.Catalog[RowIndex],
					Out.subspan(static_cast<std::size_t>(Entry.Section.CatalogOffset)
							+ RowIndex * KShaderLibraryCatalogEntryBytes,
						KShaderLibraryCatalogEntryBytes));
			}
			for (std::size_t RowIndex = 0; RowIndex < Entry.Blobs.size(); ++RowIndex)
			{
				ShaderLibraryDetail::SerializeBlobEntry(Entry.Blobs[RowIndex],
					Out.subspan(static_cast<std::size_t>(Entry.Section.EntriesOffset)
							+ RowIndex * KShaderLibraryBlobEntryBytes,
						KShaderLibraryBlobEntryBytes));
			}
			for (std::size_t RowIndex = 0; RowIndex < Entry.Blobs.size(); ++RowIndex)
			{
				const FBlobInput& Input = *Entry.BlobOrder[RowIndex];
				for (std::size_t WordIndex = 0; WordIndex < Input.Words.size(); ++WordIndex)
				{
					ShaderLibraryDetail::WriteU32(Out,
						static_cast<std::size_t>(Entry.Blobs[RowIndex].ByteOffset) + WordIndex * 4u,
						Input.Words[WordIndex]);
				}
			}
		}

		// ── 5) Each section's checksum, now that its payload is in place ────────────────────────
		for (std::size_t Index = 0; Index < Prepared.size(); ++Index)
		{
			const std::size_t SectionOffset =
				KShaderLibraryHeaderBytes + static_cast<std::size_t>(KShaderLibrarySectionBytes) * Index;
			FPrepared& Entry = Prepared[Index];
			Entry.Section.SectionHash64 = ShaderLibraryDetail::Hash64OfSectionAndBlobs(Out, SectionOffset,
				Entry.Section.BlobOffset, Entry.Section.BlobBytes);
			ShaderLibraryDetail::SerializeSection(Entry.Section,
				Out.subspan(SectionOffset, KShaderLibrarySectionBytes));
		}
		return true;
	}

private:
	/// @brief One platform's pending rows (blobs de-duplicated by key, catalog as added).
	struct FPlatformData
	{
		std::map<FProgramKey, FBlobInput> Blobs;
		std::vector<FShaderLibraryCatalogEntry> Catalog;
	};

	FShaderLibraryHeader Header{};
	std::array<FPlatformData, KShaderPlatformTypeCount> PlatformData{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The reader (every rejection has a name, and NO byte is trusted before it is range-checked)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Parses a `MHSL` v1 image into queryable tables.
///
/// The reader COPIES each platform's blob region into a `std::vector<std::uint32_t>` (a 4-byte-aligned
/// buffer it owns), so `Acquire` can hand out `std::span<const std::uint32_t>` without an alignment
/// assumption about the caller's `std::byte` buffer, and the caller's image does not have to outlive
/// the reader.
class FShaderLibraryReader
{
public:
	FShaderLibraryReader() = default;

	/// @brief Drops every table (the reader is reusable).
	void Reset()
	{
		Header = FShaderLibraryHeader{};
		Platforms.clear();
		LastError        = EShaderLibraryLoadErrorType::None;
		LastErrorMessage.clear();
	}

	/// @brief Parses `Bytes`. On failure the reader is left EMPTY and `GetLastError()` names the reason.
	[[nodiscard]] bool Load(std::span<const std::byte> Bytes, std::uint64_t ExpectedRevision)
	{
		Reset();

		// ── Header shape ──────────────────────────────────────────────────────────────────────────
		if (Bytes.size() < KShaderLibraryHeaderBytes)
		{
			return Fail(EShaderLibraryLoadErrorType::TooSmall, "the image is shorter than the 64-byte header");
		}
		ShaderLibraryDetail::DeserializeHeader(Bytes.first(KShaderLibraryHeaderBytes), Header);
		if (Header.Magic != KShaderLibraryMagic)
		{
			return Fail(EShaderLibraryLoadErrorType::BadMagic, "the image does not start with 'MHSL'");
		}
		if (Header.Version != KShaderLibraryVersion)
		{
			return Fail(EShaderLibraryLoadErrorType::UnsupportedVersion, "unsupported MHSL version");
		}
		if (Header.HeaderBytes != KShaderLibraryHeaderBytes)
		{
			return Fail(EShaderLibraryLoadErrorType::BadHeaderBytes, "HeaderBytes is not 64");
		}
		const std::uint64_t StoredHeaderHash = Header.HeaderHash64;
		const std::uint64_t ActualHeaderHash = ShaderLibraryDetail::Hash64Excluding(
			Bytes.first(KShaderLibraryHeaderBytes), 36u);
		if (StoredHeaderHash != ActualHeaderHash)
		{
			return Fail(EShaderLibraryLoadErrorType::HeaderHashMismatch,
				"the header's SHA256_64 does not match its bytes");
		}
		if (Header.TotalBytes != static_cast<std::uint64_t>(Bytes.size()))
		{
			return Fail(EShaderLibraryLoadErrorType::TotalBytesMismatch,
				"TotalBytes is not the image's actual size (truncated or padded)");
		}
		if (Header.ShaderRevision != ExpectedRevision)
		{
			return Fail(EShaderLibraryLoadErrorType::UnsupportedVersion,
				"the library was baked for a different shader revision");
		}
		if (Header.PlatformCount == 0u || Header.PlatformCount > KShaderPlatformTypeCount)
		{
			return Fail(EShaderLibraryLoadErrorType::BadPlatformCount, "PlatformCount is out of range");
		}

		const std::uint64_t SectionBytes =
			static_cast<std::uint64_t>(KShaderLibrarySectionBytes) * Header.PlatformCount;
		if (!ShaderLibraryDetail::RangeFits(KShaderLibraryHeaderBytes, SectionBytes, Header.TotalBytes))
		{
			return Fail(EShaderLibraryLoadErrorType::SectionOutOfRange,
				"the platform section table does not fit the image");
		}

		// ── Sections ──────────────────────────────────────────────────────────────────────────────
		std::vector<FShaderLibraryPlatformSection> Sections;
		Sections.resize(Header.PlatformCount);
		for (std::uint32_t Index = 0; Index < Header.PlatformCount; ++Index)
		{
			const std::size_t Offset =
				KShaderLibraryHeaderBytes + static_cast<std::size_t>(KShaderLibrarySectionBytes) * Index;
			const std::span<const std::byte> SectionSpan = Bytes.subspan(Offset, KShaderLibrarySectionBytes);
			ShaderLibraryDetail::DeserializeSection(SectionSpan, Sections[Index]);

			if (!IsValidShaderPlatformType(static_cast<std::uint8_t>(Sections[Index].Platform)))
			{
				return Fail(EShaderLibraryLoadErrorType::UnsupportedPlatform,
					"a section names a platform this build does not know");
			}
			if (Index > 0u
				&& static_cast<std::uint8_t>(Sections[Index - 1u].Platform)
					>= static_cast<std::uint8_t>(Sections[Index].Platform))
			{
				return Fail(EShaderLibraryLoadErrorType::PlatformOrder,
					"platform sections are not in strictly ascending order");
			}
			// The section checksum covers the section's own bytes AND its blob payload, so it can only be
			// verified once the payload range has been shown to lie inside the image.
			if (!ShaderLibraryDetail::RangeFits(Sections[Index].BlobOffset, Sections[Index].BlobBytes,
					Header.TotalBytes))
			{
				return Fail(EShaderLibraryLoadErrorType::SectionOutOfRange,
					"a platform's blob region lies outside the image");
			}
			if ((Sections[Index].BlobOffset % 4u) != 0u || (Sections[Index].BlobBytes % 4u) != 0u)
			{
				return Fail(EShaderLibraryLoadErrorType::BlobAlignment,
					"the blob region is not 4-byte aligned / sized");
			}
			const std::uint64_t StoredSectionHash = Sections[Index].SectionHash64;
			const std::uint64_t ActualSectionHash = ShaderLibraryDetail::Hash64OfSectionAndBlobs(Bytes,
				Offset, Sections[Index].BlobOffset, Sections[Index].BlobBytes);
			if (StoredSectionHash != ActualSectionHash)
			{
				return Fail(EShaderLibraryLoadErrorType::SectionHashMismatch,
					"a platform section's SHA256_64 (covering its blob payload) does not match");
			}
		}

		// ── Per-platform tables ───────────────────────────────────────────────────────────────────
		for (std::uint32_t Index = 0; Index < Header.PlatformCount; ++Index)
		{
			FPlatformView View{};
			View.Section = Sections[Index];

			const std::uint64_t CatalogBytes =
				static_cast<std::uint64_t>(KShaderLibraryCatalogEntryBytes) * View.Section.CatalogCount;
			if (!ShaderLibraryDetail::RangeFits(View.Section.CatalogOffset, CatalogBytes,
					Header.TotalBytes))
			{
				return Fail(EShaderLibraryLoadErrorType::CatalogOutOfRange,
					"a catalog range lies outside the image");
			}
			const std::uint64_t BlobTableBytes =
				static_cast<std::uint64_t>(KShaderLibraryBlobEntryBytes) * View.Section.EntryCount;
			if (!ShaderLibraryDetail::RangeFits(View.Section.EntriesOffset, BlobTableBytes,
					Header.TotalBytes))
			{
				return Fail(EShaderLibraryLoadErrorType::BlobOutOfRange,
					"a blob-entry range lies outside the image");
			}
			if ((View.Section.BlobOffset % 4u) != 0u || (View.Section.BlobBytes % 4u) != 0u)
			{
				return Fail(EShaderLibraryLoadErrorType::BlobAlignment,
					"the blob region is not 4-byte aligned / sized");
			}
			if (!ShaderLibraryDetail::RangeFits(View.Section.BlobOffset, View.Section.BlobBytes,
					Header.TotalBytes))
			{
				return Fail(EShaderLibraryLoadErrorType::BlobOutOfRange,
					"a blob payload range lies outside the image");
			}

			// Catalog rows.
			View.Catalog.resize(View.Section.CatalogCount);
			for (std::uint32_t Row = 0; Row < View.Section.CatalogCount; ++Row)
			{
				const std::size_t Offset = static_cast<std::size_t>(View.Section.CatalogOffset)
					+ static_cast<std::size_t>(Row) * KShaderLibraryCatalogEntryBytes;
				ShaderLibraryDetail::DeserializeCatalogEntry(
					Bytes.subspan(Offset, KShaderLibraryCatalogEntryBytes), View.Catalog[Row]);
				if (!IsValidShaderStageType(static_cast<std::uint8_t>(View.Catalog[Row].Stage)))
				{
					return Fail(EShaderLibraryLoadErrorType::CatalogStageInvalid,
						"a catalog row carries an unknown stage");
				}
				if (Row > 0u && !(View.Catalog[Row - 1u] < View.Catalog[Row]))
				{
					return Fail(EShaderLibraryLoadErrorType::CatalogOrder,
						"catalog rows are not strictly ascending by (IdHash, Stage, DefinesHash)");
				}
			}

			// Blob rows.
			View.Entries.resize(View.Section.EntryCount);
			const std::uint64_t BlobRegionBegin = View.Section.BlobOffset;
			const std::uint64_t BlobRegionEnd   = View.Section.BlobOffset + View.Section.BlobBytes;
			std::uint64_t PreviousEnd = BlobRegionBegin;
			for (std::uint32_t Row = 0; Row < View.Section.EntryCount; ++Row)
			{
				const std::size_t Offset = static_cast<std::size_t>(View.Section.EntriesOffset)
					+ static_cast<std::size_t>(Row) * KShaderLibraryBlobEntryBytes;
				ShaderLibraryDetail::DeserializeBlobEntry(
					Bytes.subspan(Offset, KShaderLibraryBlobEntryBytes), View.Entries[Row]);
				const FShaderLibraryBlobEntry& Entry = View.Entries[Row];
				if (!IsValidShaderStageType(static_cast<std::uint8_t>(Entry.Stage)))
				{
					return Fail(EShaderLibraryLoadErrorType::BlobStageInvalid,
						"a blob row carries an unknown stage");
				}
				if (static_cast<std::uint8_t>(Entry.ProgramType)
					> static_cast<std::uint8_t>(EShaderProgramEntryType::Material))
				{
					return Fail(EShaderLibraryLoadErrorType::BlobTypeInvalid,
						"a blob row carries an unknown program type");
				}
				if ((Entry.ByteSize % 4u) != 0u || (Entry.ByteOffset % 4u) != 0u)
				{
					return Fail(EShaderLibraryLoadErrorType::BlobAlignment,
						"a blob payload is not a whole number of 32-bit words");
				}
				if (Entry.ByteOffset < BlobRegionBegin
					|| !ShaderLibraryDetail::RangeFits(Entry.ByteOffset, Entry.ByteSize, BlobRegionEnd))
				{
					return Fail(EShaderLibraryLoadErrorType::BlobOutOfRange,
						"a blob payload lies outside its platform's blob region");
				}
				if (Row > 0u)
				{
					if (!(View.Entries[Row - 1u].Key < Entry.Key))
					{
						return Fail(EShaderLibraryLoadErrorType::BlobOrder,
							"blob rows are not strictly ascending by Key");
					}
					if (Entry.ByteOffset < PreviousEnd)
					{
						return Fail(EShaderLibraryLoadErrorType::BlobOverlap,
							"blob payload ranges overlap");
					}
				}
				PreviousEnd = Entry.ByteOffset + Entry.ByteSize;
			}

			// Referential integrity: a catalog row that points at a missing blob is a hole, not a miss.
			for (const FShaderLibraryCatalogEntry& CatalogRow : View.Catalog)
			{
				if (FindBlobRow(View, CatalogRow.Key) == nullptr)
				{
					return Fail(EShaderLibraryLoadErrorType::CatalogKeyMissing,
						"a catalog row's key has no blob entry");
				}
			}

			// Copy the payload into an owned, 4-byte-aligned word buffer.
			View.BlobWords.resize(static_cast<std::size_t>(View.Section.BlobBytes / 4u));
			for (std::size_t Word = 0; Word < View.BlobWords.size(); ++Word)
			{
				View.BlobWords[Word] = ShaderLibraryDetail::ReadU32(Bytes,
					static_cast<std::size_t>(View.Section.BlobOffset) + Word * 4u);
			}

			Platforms.push_back(std::move(View));
		}

		LastError = EShaderLibraryLoadErrorType::None;
		return true;
	}

	[[nodiscard]] EShaderLibraryLoadErrorType GetLastError() const noexcept { return LastError; }
	[[nodiscard]] const std::string& GetLastErrorMessage() const noexcept { return LastErrorMessage; }
	[[nodiscard]] const FShaderLibraryHeader& GetHeader() const noexcept { return Header; }
	[[nodiscard]] bool IsLoaded() const noexcept { return !Platforms.empty(); }
	[[nodiscard]] std::size_t GetPlatformCount() const noexcept { return Platforms.size(); }

	/// @brief The `(IdHash, Stage, DefinesHash) -> Key` lookup. Binary search over the sorted table.
	[[nodiscard]] bool Resolve(std::uint64_t IdHash, EShaderStageType Stage, std::uint64_t DefinesHash,
		EShaderPlatformType Platform, FProgramKey& OutKey) const
	{
		for (const FPlatformView& View : Platforms)
		{
			if (View.Section.Platform != Platform)
			{
				continue;
			}
			const FShaderLibraryCatalogEntry* Found = FindCatalogRow(View, IdHash, Stage, DefinesHash);
			if (Found == nullptr)
			{
				return false;
			}
			OutKey = Found->Key;
			return true;
		}
		return false;
	}

	/// @brief The `Key -> SPIR-V` lookup on one platform.
	[[nodiscard]] bool Acquire(const FProgramKey& Key, EShaderPlatformType Platform,
		std::span<const std::uint32_t>& OutWords) const
	{
		for (const FPlatformView& View : Platforms)
		{
			if (View.Section.Platform != Platform)
			{
				continue;
			}
			const FShaderLibraryBlobEntry* Entry = FindBlobRow(View, Key);
			if (Entry == nullptr || Entry->ByteSize == 0u)
			{
				return false;
			}
			const std::size_t FirstWord =
				static_cast<std::size_t>((Entry->ByteOffset - View.Section.BlobOffset) / 4u);
			const std::size_t WordCount = static_cast<std::size_t>(Entry->ByteSize / 4u);
			if (FirstWord + WordCount > View.BlobWords.size())
			{
				return false;
			}
			OutWords = std::span<const std::uint32_t>(View.BlobWords.data() + FirstWord, WordCount);
			return true;
		}
		return false;
	}

	/// @brief The `Key -> SPIR-V` lookup on whichever platform has it (diagnostics / cross-check).
	[[nodiscard]] bool AcquireAnyPlatform(const FProgramKey& Key,
		std::span<const std::uint32_t>& OutWords, EShaderPlatformType* OutPlatform = nullptr) const
	{
		for (const FPlatformView& View : Platforms)
		{
			if (Acquire(Key, View.Section.Platform, OutWords))
			{
				if (OutPlatform != nullptr)
				{
					*OutPlatform = View.Section.Platform;
				}
				return true;
			}
		}
		return false;
	}

	/// @brief The blob rows of one platform (an audit / test surface).
	[[nodiscard]] std::span<const FShaderLibraryBlobEntry> GetBlobEntries(
		EShaderPlatformType Platform) const
	{
		for (const FPlatformView& View : Platforms)
		{
			if (View.Section.Platform == Platform)
			{
				return std::span<const FShaderLibraryBlobEntry>(View.Entries.data(),
					View.Entries.size());
			}
		}
		return {};
	}

	/// @brief The catalog rows of one platform (an audit / test surface).
	[[nodiscard]] std::span<const FShaderLibraryCatalogEntry> GetCatalog(
		EShaderPlatformType Platform) const
	{
		for (const FPlatformView& View : Platforms)
		{
			if (View.Section.Platform == Platform)
			{
				return std::span<const FShaderLibraryCatalogEntry>(View.Catalog.data(),
					View.Catalog.size());
			}
		}
		return {};
	}

private:
	/// @brief One platform's parsed tables plus its owned, aligned payload buffer.
	struct FPlatformView
	{
		FShaderLibraryPlatformSection Section;
		std::vector<FShaderLibraryCatalogEntry> Catalog;
		std::vector<FShaderLibraryBlobEntry> Entries;
		std::vector<std::uint32_t> BlobWords;
	};

	[[nodiscard]] bool Fail(EShaderLibraryLoadErrorType Error, std::string_view Message)
	{
		Reset();
		LastError = Error;
		LastErrorMessage.assign(Message.data(), Message.size());
		return false;
	}

	[[nodiscard]] static const FShaderLibraryBlobEntry* FindBlobRow(const FPlatformView& View,
		const FProgramKey& Key) noexcept
	{
		// The table is strictly ascending by key, so a binary search is exact.
		std::size_t Low  = 0;
		std::size_t High = View.Entries.size();
		while (Low < High)
		{
			const std::size_t Mid = Low + (High - Low) / 2u;
			if (View.Entries[Mid].Key < Key)
			{
				Low = Mid + 1u;
			}
			else
			{
				High = Mid;
			}
		}
		if (Low < View.Entries.size() && View.Entries[Low].Key == Key)
		{
			return &View.Entries[Low];
		}
		return nullptr;
	}

	[[nodiscard]] static const FShaderLibraryCatalogEntry* FindCatalogRow(const FPlatformView& View,
		std::uint64_t IdHash, EShaderStageType Stage, std::uint64_t DefinesHash) noexcept
	{
		FShaderLibraryCatalogEntry Probe{};
		Probe.IdHash      = IdHash;
		Probe.Stage       = Stage;
		Probe.DefinesHash = DefinesHash;

		std::size_t Low  = 0;
		std::size_t High = View.Catalog.size();
		while (Low < High)
		{
			const std::size_t Mid = Low + (High - Low) / 2u;
			if (View.Catalog[Mid] < Probe)
			{
				Low = Mid + 1u;
			}
			else
			{
				High = Mid;
			}
		}
		if (Low < View.Catalog.size())
		{
			const FShaderLibraryCatalogEntry& Candidate = View.Catalog[Low];
			if (Candidate.IdHash == IdHash && Candidate.DefinesHash == DefinesHash
				&& Candidate.Stage == Stage)
			{
				return &Candidate;
			}
		}
		return nullptr;
	}

	FShaderLibraryHeader Header{};
	std::vector<FPlatformView> Platforms;
	EShaderLibraryLoadErrorType LastError = EShaderLibraryLoadErrorType::None;
	std::string LastErrorMessage;
};

} // namespace Maho