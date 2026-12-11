/// @file
/// @brief Anonymous `GameplaySave.dll`: the versioned save container mechanism behind
///        `IGameplaySaveService` (canonical little-endian payload + SHA-256 integrity + migrations).
///
/// Structure (why it is shaped this way):
///   - **SHA-256 is implemented here.** FIPS 180-4 in ~120 lines with no dependency at all: the
///     alternative (BCrypt / OpenSSL) would add a DLL to the import table of a plugin that must stay at
///     "MahoCore + CRT + KERNEL32", and an external library's digest could change under us.
///   - **One canonical byte form.** `BuildPayload` sorts sections / entries / cell deltas by a total order
///     before writing, so the bytes -- and therefore the digest -- depend on the document CONTENT, never
///     on the order a caller happened to fill the vectors in.
///   - **Validation before allocation.** The reader checks every length against the bytes that actually
///     remain before it reserves anything, so a corrupted 4 GiB length field is an error string rather
///     than an allocation attempt.
///   - **Migrations run outside the lock.** `DeserializeFromBytes` snapshots the migration table, then
///     replays it with no lock held, so a migration function may call back into the service (or into
///     another plugin) without a self-deadlock.
///   - **Fail closed.** A digest mismatch, a short blob, an unknown format version, a missing migration
///     edge or a failing migration step all answer `false` with a specific error, and `OutDoc` is only
///     written after the whole pipeline succeeded.
#include <Core/Module/Module.h>
#include <GameplaySave/IGameplaySave.h>
#include <Log/ILog.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <numeric>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using Maho::FSaveCellDelta;
using Maho::FSaveDocument;
using Maho::FSaveEntry;
using Maho::FSaveMigrationFn;
using Maho::FSaveSection;
using Maho::IGameplaySaveService;

/// @brief The 4-byte container magic, spelled as bytes so no character-set question can change it.
inline constexpr std::array<std::uint8_t, 4> KSaveMagic{ 0x4Du, 0x53u, 0x41u, 0x56u };

/// @brief Byte offset of the SHA-256 digest inside the fixed header (after magic + format + schema).
inline constexpr std::size_t KDigestOffset = 12;

/// @brief Longest length / count a `u32` length field can describe (nothing is silently truncated).
inline constexpr std::size_t KMaxSerializedLength = 0xFFFFFFFFu;

/// @brief Hard bound on one migration chain (a cyclic registration can never spin here).
inline constexpr std::size_t KMaxMigrationSteps = 256;

/// @brief Size of a SHA-256 digest in bytes (mirrors the public header constant).
/// @note 外部格式/external byte format: the SHA-256 (FIPS 180-4) digest width the `.msav` header stores.
inline constexpr std::size_t KDigestBytes = 32;

static_assert(KDigestBytes == Maho::KGameplaySaveDigestBytes,
	"the implementation digest size must mirror the documented header constant");

/// @brief One migration edge: `From -> To`.
using FMigrationEdge = std::pair<std::uint32_t, std::uint32_t>;

/// @brief The registered migration table (ordered, so the chain choice is a pure function of the edges).
using FMigrationTable = std::map<FMigrationEdge, FSaveMigrationFn>;

// ── SHA-256 (FIPS 180-4) ─────────────────────────────────────────────────────────────────────────

/// @brief The SHA-256 round constants `K[0..63]`.
inline constexpr std::uint32_t KSha256RoundConstants[64] = {
	0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
	0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
	0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
	0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
	0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
	0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
	0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
	0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
	0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
	0xc67178f2u,
};

/// @brief A streaming SHA-256 (FIPS 180-4) with no third-party code and no allocation.
class FSha256
{
public:
	FSha256() noexcept { Reset(); }

	void Reset() noexcept
	{
		State = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu,
			0x1f83d9abu, 0x5be0cd19u };
		Buffer = {};
		BufferLength = 0;
		TotalBytes   = 0;
	}

	void Update(const void* Data, std::size_t Length) noexcept
	{
		if (Length == 0)
		{
			return;
		}

		const auto* Source = static_cast<const std::uint8_t*>(Data);
		TotalBytes += static_cast<std::uint64_t>(Length);

		std::size_t Offset = 0;
		if (BufferLength > 0)
		{
			const std::size_t Needed = 64 - BufferLength;
			const std::size_t Take   = Length < Needed ? Length : Needed;
			for (std::size_t Index = 0; Index < Take; ++Index)
			{
				Buffer[BufferLength + Index] = Source[Offset + Index];
			}
			BufferLength += Take;
			Offset += Take;
			if (BufferLength == 64)
			{
				ProcessBlock(Buffer.data());
				BufferLength = 0;
			}
		}

		while (Length - Offset >= 64)
		{
			ProcessBlock(Source + Offset);
			Offset += 64;
		}

		for (; Offset < Length; ++Offset)
		{
			Buffer[BufferLength++] = Source[Offset];
		}
	}

	void Final(std::array<std::uint8_t, KDigestBytes>& OutDigest) noexcept
	{
		const std::uint64_t BitCount = TotalBytes * 8u;

		Buffer[BufferLength++] = static_cast<std::uint8_t>(0x80);
		if (BufferLength > 56)
		{
			while (BufferLength < 64)
			{
				Buffer[BufferLength++] = 0;
			}
			ProcessBlock(Buffer.data());
			BufferLength = 0;
		}
		while (BufferLength < 56)
		{
			Buffer[BufferLength++] = 0;
		}
		for (unsigned Index = 0; Index < 8; ++Index)
		{
			Buffer[56 + Index] = static_cast<std::uint8_t>((BitCount >> (56u - 8u * Index)) & 0xFFu);
		}
		ProcessBlock(Buffer.data());

		for (std::size_t Word = 0; Word < State.size(); ++Word)
		{
			OutDigest[Word * 4 + 0] = static_cast<std::uint8_t>((State[Word] >> 24) & 0xFFu);
			OutDigest[Word * 4 + 1] = static_cast<std::uint8_t>((State[Word] >> 16) & 0xFFu);
			OutDigest[Word * 4 + 2] = static_cast<std::uint8_t>((State[Word] >> 8) & 0xFFu);
			OutDigest[Word * 4 + 3] = static_cast<std::uint8_t>(State[Word] & 0xFFu);
		}
	}

private:
	/// @brief `(Value >> Shift) | (Value << (32 - Shift))`; every call site passes `1 <= Shift <= 31`.
	[[nodiscard]] static std::uint32_t RotateRight(std::uint32_t Value, unsigned Shift) noexcept
	{
		return (Value >> Shift) | (Value << (32u - Shift));
	}

	void ProcessBlock(const std::uint8_t* Block) noexcept
	{
		std::uint32_t Schedule[64];

		for (std::size_t Index = 0; Index < 16; ++Index)
		{
			Schedule[Index] = (static_cast<std::uint32_t>(Block[Index * 4 + 0]) << 24)
				| (static_cast<std::uint32_t>(Block[Index * 4 + 1]) << 16)
				| (static_cast<std::uint32_t>(Block[Index * 4 + 2]) << 8)
				| static_cast<std::uint32_t>(Block[Index * 4 + 3]);
		}
		for (std::size_t Index = 16; Index < 64; ++Index)
		{
			const std::uint32_t Low16 = RotateRight(Schedule[Index - 15], 7)
				^ RotateRight(Schedule[Index - 15], 18) ^ (Schedule[Index - 15] >> 3);
			const std::uint32_t Low2 = RotateRight(Schedule[Index - 2], 17)
				^ RotateRight(Schedule[Index - 2], 19) ^ (Schedule[Index - 2] >> 10);
			Schedule[Index] = Schedule[Index - 16] + Low16 + Schedule[Index - 7] + Low2;
		}

		std::uint32_t A = State[0];
		std::uint32_t B = State[1];
		std::uint32_t C = State[2];
		std::uint32_t D = State[3];
		std::uint32_t E = State[4];
		std::uint32_t F = State[5];
		std::uint32_t G = State[6];
		std::uint32_t H = State[7];

		for (std::size_t Index = 0; Index < 64; ++Index)
		{
			const std::uint32_t Sum1 = RotateRight(E, 6) ^ RotateRight(E, 11) ^ RotateRight(E, 25);
			const std::uint32_t Choose = (E & F) ^ (~E & G);
			const std::uint32_t Temp1 = H + Sum1 + Choose + KSha256RoundConstants[Index]
				+ Schedule[Index];
			const std::uint32_t Sum0 = RotateRight(A, 2) ^ RotateRight(A, 13) ^ RotateRight(A, 22);
			const std::uint32_t Majority = (A & B) ^ (A & C) ^ (B & C);
			const std::uint32_t Temp2 = Sum0 + Majority;

			H = G;
			G = F;
			F = E;
			E = D + Temp1;
			D = C;
			C = B;
			B = A;
			A = Temp1 + Temp2;
		}

		State[0] += A;
		State[1] += B;
		State[2] += C;
		State[3] += D;
		State[4] += E;
		State[5] += F;
		State[6] += G;
		State[7] += H;
	}

	std::array<std::uint32_t, 8> State{};
	std::array<std::uint8_t, 64>  Buffer{};
	std::size_t                   BufferLength = 0;
	std::uint64_t                 TotalBytes   = 0;
};

// ── byte writer / reader ─────────────────────────────────────────────────────────────────────────

/// @brief Little-endian writer over a caller-owned byte vector.
class FSaveByteWriter
{
public:
	explicit FSaveByteWriter(std::vector<std::byte>& InOutBytes) noexcept
		: Bytes(InOutBytes)
	{
	}

	void WriteU32(std::uint32_t Value)
	{
		for (unsigned Index = 0; Index < 4; ++Index)
		{
			Bytes.push_back(static_cast<std::byte>((Value >> (8u * Index)) & 0xFFu));
		}
	}

	void WriteI32(std::int32_t Value) { WriteU32(std::bit_cast<std::uint32_t>(Value)); }

	void WriteU64(std::uint64_t Value)
	{
		for (unsigned Index = 0; Index < 8; ++Index)
		{
			Bytes.push_back(static_cast<std::byte>((Value >> (8u * Index)) & 0xFFu));
		}
	}

	void WriteF64(double Value) { WriteU64(std::bit_cast<std::uint64_t>(Value)); }

	/// @brief `u32` length prefix followed by the raw characters (no terminator).
	void WriteString(std::string_view Text)
	{
		WriteU32(static_cast<std::uint32_t>(Text.size()));
		for (const char Character : Text)
		{
			Bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(Character)));
		}
	}

	/// @brief `u32` length prefix followed by the raw bytes.
	void WriteBlob(std::span<const std::byte> Data)
	{
		WriteU32(static_cast<std::uint32_t>(Data.size()));
		WriteRawBytes(Data);
	}

	/// @brief Raw bytes with no length prefix.
	void WriteRawBytes(std::span<const std::byte> Data)
	{
		Bytes.insert(Bytes.end(), Data.begin(), Data.end());
	}

	/// @brief Raw bytes with no length prefix (used for the magic and the digest).
	void WriteRaw(std::span<const std::uint8_t> Data)
	{
		for (const std::uint8_t Value : Data)
		{
			Bytes.push_back(static_cast<std::byte>(Value));
		}
	}

private:
	std::vector<std::byte>& Bytes;
};

/// @brief Bounds-checked little-endian reader over an immutable byte range.
class FSaveByteReader
{
public:
	explicit FSaveByteReader(std::span<const std::byte> InBytes) noexcept
		: Bytes(InBytes)
	{
	}

	[[nodiscard]] std::size_t Remaining() const noexcept { return bFailed ? 0 : Bytes.size() - Cursor; }
	[[nodiscard]] bool        AtEnd() const noexcept { return Remaining() == 0; }

	[[nodiscard]] bool ReadU32(std::uint32_t& OutValue)
	{
		if (!Ensure(4))
		{
			return false;
		}

		std::uint32_t Value = 0;
		for (unsigned Index = 0; Index < 4; ++Index)
		{
			Value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Cursor + Index]))
				<< (8u * Index);
		}
		Cursor += 4;
		OutValue = Value;
		return true;
	}

	[[nodiscard]] bool ReadI32(std::int32_t& OutValue)
	{
		std::uint32_t RawValue = 0;
		if (!ReadU32(RawValue))
		{
			return false;
		}
		OutValue = std::bit_cast<std::int32_t>(RawValue);
		return true;
	}

	[[nodiscard]] bool ReadU64(std::uint64_t& OutValue)
	{
		if (!Ensure(8))
		{
			return false;
		}

		std::uint64_t Value = 0;
		for (unsigned Index = 0; Index < 8; ++Index)
		{
			Value |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(Bytes[Cursor + Index]))
				<< (8u * Index);
		}
		Cursor += 8;
		OutValue = Value;
		return true;
	}

	[[nodiscard]] bool ReadF64(double& OutValue)
	{
		std::uint64_t RawValue = 0;
		if (!ReadU64(RawValue))
		{
			return false;
		}
		OutValue = std::bit_cast<double>(RawValue);
		return true;
	}

	[[nodiscard]] bool ReadString(std::string& OutText)
	{
		std::uint32_t Length = 0;
		if (!ReadU32(Length) || !Ensure(static_cast<std::size_t>(Length)))
		{
			return false;
		}

		OutText.clear();
		OutText.reserve(static_cast<std::size_t>(Length));
		for (std::uint32_t Index = 0; Index < Length; ++Index)
		{
			OutText.push_back(static_cast<char>(std::to_integer<std::uint8_t>(Bytes[Cursor + Index])));
		}
		Cursor += static_cast<std::size_t>(Length);
		return true;
	}

	[[nodiscard]] bool ReadBlob(std::vector<std::byte>& OutBlob)
	{
		std::uint32_t Length = 0;
		if (!ReadU32(Length) || !Ensure(static_cast<std::size_t>(Length)))
		{
			return false;
		}

		const std::span<const std::byte> Slice = Bytes.subspan(Cursor, static_cast<std::size_t>(Length));
		OutBlob.assign(Slice.begin(), Slice.end());
		Cursor += static_cast<std::size_t>(Length);
		return true;
	}

private:
	[[nodiscard]] bool Ensure(std::size_t Count) noexcept
	{
		if (bFailed || Count > Bytes.size() - Cursor)
		{
			bFailed = true;
			return false;
		}
		return true;
	}

	std::span<const std::byte> Bytes;
	std::size_t                Cursor  = 0;
	bool                       bFailed = false;
};

// ── digests ──────────────────────────────────────────────────────────────────────────────────────

/// @brief The digest the container stores: SHA-256 over `u32 SchemaVersion || payload`.
void ComputeDigest(std::uint32_t SchemaVersion, std::span<const std::byte> Payload,
	std::array<std::uint8_t, KDigestBytes>& OutDigest) noexcept
{
	const std::uint8_t SchemaBytes[4] = {
		static_cast<std::uint8_t>(SchemaVersion & 0xFFu),
		static_cast<std::uint8_t>((SchemaVersion >> 8) & 0xFFu),
		static_cast<std::uint8_t>((SchemaVersion >> 16) & 0xFFu),
		static_cast<std::uint8_t>((SchemaVersion >> 24) & 0xFFu),
	};

	FSha256 Hasher;
	Hasher.Update(SchemaBytes, sizeof(SchemaBytes));
	Hasher.Update(Payload.data(), Payload.size());
	Hasher.Final(OutDigest);
}

[[nodiscard]] std::string ToHexString(const std::array<std::uint8_t, KDigestBytes>& Digest)
{
	constexpr char KHexDigits[] = "0123456789abcdef";

	std::string Text;
	Text.reserve(Digest.size() * 2);
	for (const std::uint8_t Value : Digest)
	{
		Text.push_back(KHexDigits[Value >> 4]);
		Text.push_back(KHexDigits[Value & 0x0Fu]);
	}
	return Text;
}

// ── canonical payload ────────────────────────────────────────────────────────────────────────────

[[nodiscard]] bool IsLengthRepresentable(std::size_t Length) noexcept
{
	return Length <= KMaxSerializedLength;
}

/// @brief Every string / blob / count must fit its `u32` length field (nothing is silently truncated).
[[nodiscard]] bool IsDocumentRepresentable(const FSaveDocument& Doc) noexcept
{
	if (!IsLengthRepresentable(Doc.WorldName.size()))
	{
		return false;
	}
	if (!IsLengthRepresentable(Doc.Sections.size()) || !IsLengthRepresentable(Doc.CellDeltas.size()))
	{
		return false;
	}

	for (const FSaveSection& Section : Doc.Sections)
	{
		if (!IsLengthRepresentable(Section.SectionName.size())
			|| !IsLengthRepresentable(Section.Entries.size())
			|| !IsLengthRepresentable(Section.RawBlob.size()))
		{
			return false;
		}
		for (const FSaveEntry& Entry : Section.Entries)
		{
			if (!IsLengthRepresentable(Entry.Key.size()) || !IsLengthRepresentable(Entry.Value.size()))
			{
				return false;
			}
		}
	}

	for (const FSaveCellDelta& Delta : Doc.CellDeltas)
	{
		if (!IsLengthRepresentable(Delta.GridName.size()) || !IsLengthRepresentable(Delta.Payload.size()))
		{
			return false;
		}
	}
	return true;
}

/// @brief Builds the canonical payload bytes (see the header's documented field order).
///
/// @return `false` for a non-finite play time, a duplicate section name, a duplicate entry key inside one
///         section, or a duplicate cell triple -- a document that has no unique canonical form.
[[nodiscard]] bool BuildPayload(const FSaveDocument& Doc, std::vector<std::byte>& OutPayload)
{
	OutPayload.clear();
	if (!std::isfinite(Doc.PlayTimeSeconds) || !IsDocumentRepresentable(Doc))
	{
		return false;
	}

	std::vector<std::size_t> SectionOrder(Doc.Sections.size());
	std::iota(SectionOrder.begin(), SectionOrder.end(), std::size_t{ 0 });
	std::sort(SectionOrder.begin(), SectionOrder.end(),
		[&Doc](std::size_t Left, std::size_t Right) noexcept
		{ return Doc.Sections[Left].SectionName < Doc.Sections[Right].SectionName; });
	for (std::size_t Index = 1; Index < SectionOrder.size(); ++Index)
	{
		if (Doc.Sections[SectionOrder[Index - 1]].SectionName
			== Doc.Sections[SectionOrder[Index]].SectionName)
		{
			return false;
		}
	}

	FSaveByteWriter Writer(OutPayload);
	Writer.WriteString(Doc.WorldName);
	Writer.WriteF64(Doc.PlayTimeSeconds);
	Writer.WriteU32(static_cast<std::uint32_t>(Doc.Sections.size()));

	for (const std::size_t SectionIndex : SectionOrder)
	{
		const FSaveSection& Section = Doc.Sections[SectionIndex];
		Writer.WriteString(Section.SectionName);

		std::vector<std::size_t> EntryOrder(Section.Entries.size());
		std::iota(EntryOrder.begin(), EntryOrder.end(), std::size_t{ 0 });
		std::sort(EntryOrder.begin(), EntryOrder.end(),
			[&Section](std::size_t Left, std::size_t Right) noexcept
			{ return Section.Entries[Left].Key < Section.Entries[Right].Key; });
		for (std::size_t Index = 1; Index < EntryOrder.size(); ++Index)
		{
			if (Section.Entries[EntryOrder[Index - 1]].Key == Section.Entries[EntryOrder[Index]].Key)
			{
				return false;
			}
		}

		Writer.WriteU32(static_cast<std::uint32_t>(Section.Entries.size()));
		for (const std::size_t EntryIndex : EntryOrder)
		{
			Writer.WriteString(Section.Entries[EntryIndex].Key);
			Writer.WriteString(Section.Entries[EntryIndex].Value);
		}
		Writer.WriteBlob(Section.RawBlob);
	}

	std::vector<std::size_t> DeltaOrder(Doc.CellDeltas.size());
	std::iota(DeltaOrder.begin(), DeltaOrder.end(), std::size_t{ 0 });
	std::sort(DeltaOrder.begin(), DeltaOrder.end(),
		[&Doc](std::size_t Left, std::size_t Right) noexcept
		{
			const FSaveCellDelta& LeftDelta  = Doc.CellDeltas[Left];
			const FSaveCellDelta& RightDelta = Doc.CellDeltas[Right];
			if (LeftDelta.GridName != RightDelta.GridName)
			{
				return LeftDelta.GridName < RightDelta.GridName;
			}
			if (LeftDelta.CellX != RightDelta.CellX)
			{
				return LeftDelta.CellX < RightDelta.CellX;
			}
			return LeftDelta.CellY < RightDelta.CellY;
		});
	for (std::size_t Index = 1; Index < DeltaOrder.size(); ++Index)
	{
		const FSaveCellDelta& Previous = Doc.CellDeltas[DeltaOrder[Index - 1]];
		const FSaveCellDelta& Current  = Doc.CellDeltas[DeltaOrder[Index]];
		if (Previous.GridName == Current.GridName && Previous.CellX == Current.CellX
			&& Previous.CellY == Current.CellY)
		{
			return false;
		}
	}

	Writer.WriteU32(static_cast<std::uint32_t>(Doc.CellDeltas.size()));
	for (const std::size_t DeltaIndex : DeltaOrder)
	{
		const FSaveCellDelta& Delta = Doc.CellDeltas[DeltaIndex];
		Writer.WriteString(Delta.GridName);
		Writer.WriteI32(Delta.CellX);
		Writer.WriteI32(Delta.CellY);
		Writer.WriteU32(Delta.Revision);
		Writer.WriteBlob(Delta.Payload);
	}

	return true;
}

/// @brief Parses a canonical payload; every step is bounds checked against the remaining bytes.
[[nodiscard]] bool ParsePayload(std::span<const std::byte> Payload, std::uint32_t SchemaVersion,
	FSaveDocument& OutDoc, std::string& OutError)
{
	FSaveByteReader Reader(Payload);
	FSaveDocument   Parsed;
	Parsed.SchemaVersion = SchemaVersion;

	if (!Reader.ReadString(Parsed.WorldName) || !Reader.ReadF64(Parsed.PlayTimeSeconds))
	{
		OutError = "the save payload is truncated inside the document header";
		return false;
	}
	if (!std::isfinite(Parsed.PlayTimeSeconds))
	{
		OutError = "the save payload carries a non-finite play time";
		return false;
	}

	std::uint32_t SectionCount = 0;
	if (!Reader.ReadU32(SectionCount))
	{
		OutError = "the save payload is truncated before the section count";
		return false;
	}
	if (static_cast<std::size_t>(SectionCount) > Reader.Remaining())
	{
		OutError = "the save payload declares more sections than it can possibly carry";
		return false;
	}

	Parsed.Sections.resize(static_cast<std::size_t>(SectionCount));
	for (FSaveSection& Section : Parsed.Sections)
	{
		if (!Reader.ReadString(Section.SectionName))
		{
			OutError = "a save section name is truncated";
			return false;
		}

		std::uint32_t EntryCount = 0;
		if (!Reader.ReadU32(EntryCount))
		{
			OutError = "a save section is truncated before its entry count";
			return false;
		}
		if (static_cast<std::size_t>(EntryCount) > Reader.Remaining())
		{
			OutError = "a save section declares more entries than it can possibly carry";
			return false;
		}

		Section.Entries.resize(static_cast<std::size_t>(EntryCount));
		for (FSaveEntry& Entry : Section.Entries)
		{
			if (!Reader.ReadString(Entry.Key) || !Reader.ReadString(Entry.Value))
			{
				OutError = "a save section entry is truncated";
				return false;
			}
		}

		if (!Reader.ReadBlob(Section.RawBlob))
		{
			OutError = "a save section blob is truncated";
			return false;
		}
	}

	std::uint32_t DeltaCount = 0;
	if (!Reader.ReadU32(DeltaCount))
	{
		OutError = "the save payload is truncated before the cell delta count";
		return false;
	}
	if (static_cast<std::size_t>(DeltaCount) > Reader.Remaining())
	{
		OutError = "the save payload declares more cell deltas than it can possibly carry";
		return false;
	}

	Parsed.CellDeltas.resize(static_cast<std::size_t>(DeltaCount));
	for (FSaveCellDelta& Delta : Parsed.CellDeltas)
	{
		if (!Reader.ReadString(Delta.GridName) || !Reader.ReadI32(Delta.CellX)
			|| !Reader.ReadI32(Delta.CellY) || !Reader.ReadU32(Delta.Revision)
			|| !Reader.ReadBlob(Delta.Payload))
		{
			OutError = "a save cell delta is truncated";
			return false;
		}
	}

	if (!Reader.AtEnd())
	{
		OutError = "the save payload carries trailing bytes after the last cell delta";
		return false;
	}

	OutDoc = std::move(Parsed);
	return true;
}

// ── migration pipeline ───────────────────────────────────────────────────────────────────────────

/// @brief Replays the registered ascending edges from `Doc.SchemaVersion` to `TargetSchemaVersion`.
///
/// The next edge is always the one with the SMALLEST `ToVersion` above the current version, so the chain
/// is a pure function of the registered edges (never of registration order).
[[nodiscard]] bool RunMigrations(FSaveDocument& Doc, std::uint32_t TargetSchemaVersion,
	std::string& OutError, const FMigrationTable& Migrations)
{
	if (Doc.SchemaVersion == TargetSchemaVersion)
	{
		return true;
	}
	if (Doc.SchemaVersion > TargetSchemaVersion)
	{
		OutError = "the save carries schema version " + std::to_string(Doc.SchemaVersion)
			+ " which is newer than the requested target " + std::to_string(TargetSchemaVersion)
			+ " (there is no downgrade path)";
		return false;
	}

	std::size_t Steps = 0;
	while (Doc.SchemaVersion < TargetSchemaVersion)
	{
		if (++Steps > KMaxMigrationSteps)
		{
			OutError = "the migration chain exceeded the step limit";
			return false;
		}

		FSaveMigrationFn NextStep    = nullptr;
		std::uint32_t    NextVersion = 0;
		for (const auto& Edge : Migrations)
		{
			if (Edge.first.first != Doc.SchemaVersion)
			{
				continue;
			}
			if (NextStep == nullptr || Edge.first.second < NextVersion)
			{
				NextStep    = Edge.second;
				NextVersion = Edge.first.second;
			}
		}

		if (NextStep == nullptr)
		{
			OutError = "no migration is registered from schema version "
				+ std::to_string(Doc.SchemaVersion);
			return false;
		}

		const std::uint32_t FromVersion = Doc.SchemaVersion;
		std::string         StepError;
		if (!NextStep(Doc, StepError))
		{
			OutError = "the migration from schema version " + std::to_string(FromVersion) + " to "
				+ std::to_string(NextVersion) + " failed";
			if (!StepError.empty())
			{
				OutError += ": " + StepError;
			}
			return false;
		}

		Doc.SchemaVersion = NextVersion;
		if (Doc.SchemaVersion > TargetSchemaVersion)
		{
			OutError = "the migration chain overshot the requested target schema version";
			return false;
		}
	}

	return true;
}

/// @brief The anonymous `GameplaySave` module: `IModule` + `IGameplaySaveService`.
class FGameplaySaveModule final
	: public Maho::IModule
	, public Maho::IGameplaySaveService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IGameplaySaveService ──────────────────────────────────────────────────────────────────
	bool RegisterMigration(std::uint32_t FromVersion, std::uint32_t ToVersion,
		FSaveMigrationFn Fn) override;
	void                      ClearMigrations() override;
	[[nodiscard]] std::size_t GetMigrationCount() const override;

	[[nodiscard]] bool SerializeToBytes(const FSaveDocument& Doc,
		std::vector<std::byte>& OutBytes) const override;

	bool DeserializeFromBytes(std::span<const std::byte> Bytes, FSaveDocument& OutDoc,
		std::uint32_t TargetSchemaVersion, std::string& OutError) override;

	[[nodiscard]] std::string ComputeDocumentHash(const FSaveDocument& Doc) const override;

private:
	mutable std::shared_mutex MigrationMutex;
	FMigrationTable           Migrations;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FGameplaySaveModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetGameplaySaveService() != nullptr)
	{
		MAHO_LOG_ERROR("GameplaySave", "an IGameplaySaveService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IGameplaySaveService>(this))
	{
		MAHO_LOG_ERROR("GameplaySave", "the IGameplaySaveService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("GameplaySave", "versioned save container installed (MSAV + SHA-256 + migrations)");
	return true;
}

void FGameplaySaveModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IGameplaySaveService>(this);

	const std::unique_lock Lock(MigrationMutex);
	Migrations.clear();

	MAHO_LOG_INFO("GameplaySave", "save container shut down (every migration edge released)");
}

// ── migrations ───────────────────────────────────────────────────────────────────────────────────

bool FGameplaySaveModule::RegisterMigration(std::uint32_t FromVersion, std::uint32_t ToVersion,
	FSaveMigrationFn Fn)
{
	if (Fn == nullptr || FromVersion >= ToVersion)
	{
		MAHO_LOG_ERROR("GameplaySave", "the migration was rejected: it must be ascending and carry a function");
		return false;
	}

	const FMigrationEdge Edge{ FromVersion, ToVersion };
	const std::unique_lock Lock(MigrationMutex);
	if (Migrations.find(Edge) != Migrations.end())
	{
		MAHO_LOG_ERROR("GameplaySave", "the migration edge is already registered");
		return false;
	}
	Migrations.emplace(Edge, Fn);
	return true;
}

void FGameplaySaveModule::ClearMigrations()
{
	const std::unique_lock Lock(MigrationMutex);
	Migrations.clear();
}

std::size_t FGameplaySaveModule::GetMigrationCount() const
{
	const std::shared_lock Lock(MigrationMutex);
	return Migrations.size();
}

// ── encoding ─────────────────────────────────────────────────────────────────────────────────────

bool FGameplaySaveModule::SerializeToBytes(const FSaveDocument& Doc,
	std::vector<std::byte>& OutBytes) const
{
	OutBytes.clear();

	std::vector<std::byte> Payload;
	if (!BuildPayload(Doc, Payload))
	{
		MAHO_LOG_ERROR("GameplaySave", "the save document was rejected: duplicate names or a non-finite value");
		return false;
	}

	std::array<std::uint8_t, KDigestBytes> Digest{};
	ComputeDigest(Doc.SchemaVersion, Payload, Digest);

	FSaveByteWriter Writer(OutBytes);
	Writer.WriteRaw(KSaveMagic);
	Writer.WriteU32(Maho::KGameplaySaveFormatVersion);
	Writer.WriteU32(Doc.SchemaVersion);
	Writer.WriteRaw(Digest);
	Writer.WriteRawBytes(Payload);
	return true;
}

bool FGameplaySaveModule::DeserializeFromBytes(std::span<const std::byte> Bytes, FSaveDocument& OutDoc,
	std::uint32_t TargetSchemaVersion, std::string& OutError)
{
	OutError.clear();

	if (Bytes.size() < Maho::KGameplaySaveHeaderBytes)
	{
		OutError = "the save blob is shorter than the fixed container header";
		return false;
	}

	for (std::size_t Index = 0; Index < KSaveMagic.size(); ++Index)
	{
		if (std::to_integer<std::uint8_t>(Bytes[Index]) != KSaveMagic[Index])
		{
			OutError = "the save blob does not start with the MSAV magic";
			return false;
		}
	}

	FSaveByteReader HeaderReader(Bytes.subspan(KSaveMagic.size()));
	std::uint32_t   FormatVersion       = 0;
	std::uint32_t   HeaderSchemaVersion = 0;
	if (!HeaderReader.ReadU32(FormatVersion) || !HeaderReader.ReadU32(HeaderSchemaVersion))
	{
		OutError = "the save container header is truncated";
		return false;
	}
	if (FormatVersion != Maho::KGameplaySaveFormatVersion)
	{
		OutError = "unsupported save format version " + std::to_string(FormatVersion);
		return false;
	}

	const std::span<const std::byte> Payload      = Bytes.subspan(Maho::KGameplaySaveHeaderBytes);
	const std::span<const std::byte> StoredDigest = Bytes.subspan(KDigestOffset, KDigestBytes);

	std::array<std::uint8_t, KDigestBytes> Computed{};
	ComputeDigest(HeaderSchemaVersion, Payload, Computed);
	for (std::size_t Index = 0; Index < Computed.size(); ++Index)
	{
		if (std::to_integer<std::uint8_t>(StoredDigest[Index]) != Computed[Index])
		{
			OutError = "SHA-256 digest mismatch: the save blob was modified or truncated";
			return false;
		}
	}

	FSaveDocument Parsed;
	if (!ParsePayload(Payload, HeaderSchemaVersion, Parsed, OutError))
	{
		return false;
	}

	// The table is snapshotted, then replayed with NO lock held: a migration function is free to call
	// back into this service (or register a new edge) without deadlocking on the mutex.
	FMigrationTable Snapshot;
	{
		const std::shared_lock Lock(MigrationMutex);
		Snapshot = Migrations;
	}
	if (!RunMigrations(Parsed, TargetSchemaVersion, OutError, Snapshot))
	{
		return false;
	}

	OutDoc = std::move(Parsed);
	return true;
}

std::string FGameplaySaveModule::ComputeDocumentHash(const FSaveDocument& Doc) const
{
	std::vector<std::byte> Payload;
	if (!BuildPayload(Doc, Payload))
	{
		return std::string();
	}

	std::array<std::uint8_t, KDigestBytes> Digest{};
	ComputeDigest(Doc.SchemaVersion, Payload, Digest);
	return ToHexString(Digest);
}

} // namespace

// No runtime dependency: the container is pure value plumbing plus an in-file digest, so it installs
// FIRST in any batch and works in a process that never installed Log (the log macros are null-service
// safe).
static constexpr const char* KGameplaySaveDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FGameplaySaveModule, "GameplaySave", KGameplaySaveDependencies)
