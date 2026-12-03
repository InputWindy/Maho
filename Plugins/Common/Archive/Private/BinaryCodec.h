/// @file
/// @brief The private `"MARC"` codec: a compact, self-describing, schema-evolution-safe binary stream.
///
/// Layout (all integers little-endian; a nested `Struct` field embeds a COMPLETE document of its own):
///
/// ```text
/// "MARC"                    4 B magic -- a wrong magic is rejected before anything is interpreted
/// FormatVersion   u32 = 1   the CODEC's version (a breaking layout change bumps it)
/// TypeName        u32 len + UTF-8
/// SchemaVersion   u32       the TYPE's version (what `FArchiveResult::SourceVersion` reports)
/// FieldCount      u32
/// per field:
///   FieldName     u32 len + UTF-8
///   WireFieldType u8        EReflectFieldType (advisory: a reader matches by NAME, not by this byte)
///   ValueByteSize u32       <-- the whole point: an unknown field is skipped by advancing the cursor
///   ValueBytes    [ValueByteSize]
/// ```
///
/// Why every record carries `FieldName + ValueByteSize`:
///   - an unknown / retired field is O(1) to skip -- no parsing, no guessing;
///   - a NEW field is simply absent, so the target's C++ default survives;
///   - records may be written in ANY order and are matched by name, so reordering a struct's members
///     (or the order the builder declares them in) is a non-breaking change.
///
/// Value encodings: `Bool` 1 B (0/1); `Int32/UInt32/Float` 4 B; `Int64/UInt64/Double` 8 B; `String`
/// `u32 len + UTF-8`; `Vec2/3/4` `N x f32`; `Guid` `High u64 + Low u64`; `Enum` its underlying 1/2/4/8
/// bytes verbatim; `Struct` `u32 len + nested document`; `Array` `u32 count + count x element`, where an
/// element is encoded exactly like a scalar value of `ElementType` (a `Struct` element embeds its own
/// length-prefixed nested document, so `std::vector<FPrefabNode>` -- which is NOT trivially copyable --
/// round-trips field by field).
///
/// Zero third-party, zero cross-plugin `.lib`: this header is compiled into `Archive.dll` only.
#pragma once

#include <Archive/IArchive.h>
#include <Reflect/IReflect.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::ArchiveDetail
{

/// @brief `"MARC"` -- "Maho ARChive". A wrong magic means "this is not one of our streams".
inline constexpr std::uint8_t KBinaryMagic[4] = { 'M', 'A', 'R', 'C' };

/// @brief The binary LAYOUT version (a breaking change bumps it; a schema change bumps `SchemaVersion`).
inline constexpr std::uint32_t KBinaryFormatVersion = 1;

/// @brief Nesting cap for `Struct` / `Array<Struct>` recursion (protects the stack from a hostile file).
inline constexpr std::uint32_t KBinaryMaxDepth = 32;

/// @brief Sanity cap on a record's field count (a corrupt header must not spin for 2^32 iterations).
inline constexpr std::uint32_t KBinaryMaxFieldCount = 1u << 16;

// ── Appenders ─────────────────────────────────────────────────────────────────────────────────

/// @brief Appends one byte.
inline void AppendByte(std::vector<std::byte>& Out, std::uint8_t Value)
{
	Out.push_back(static_cast<std::byte>(Value));
}

/// @brief Appends a 32-bit little-endian value.
inline void AppendU32(std::vector<std::byte>& Out, std::uint32_t Value)
{
	for (int Shift = 0; Shift < 32; Shift += 8)
	{
		AppendByte(Out, static_cast<std::uint8_t>((Value >> Shift) & 0xFFu));
	}
}

/// @brief Appends a 64-bit little-endian value.
inline void AppendU64(std::vector<std::byte>& Out, std::uint64_t Value)
{
	for (int Shift = 0; Shift < 64; Shift += 8)
	{
		AppendByte(Out, static_cast<std::uint8_t>((Value >> Shift) & 0xFFu));
	}
}

/// @brief Appends `Count` raw bytes.
inline void AppendRaw(std::vector<std::byte>& Out, const void* Data, std::size_t Count)
{
	if (Data == nullptr || Count == 0)
	{
		return;
	}
	const auto* Bytes = static_cast<const std::byte*>(Data);
	Out.insert(Out.end(), Bytes, Bytes + Count);
}

/// @brief Appends a length-prefixed UTF-8 string.
inline void AppendText(std::vector<std::byte>& Out, std::string_view Text)
{
	AppendU32(Out, static_cast<std::uint32_t>(Text.size()));
	AppendRaw(Out, Text.data(), Text.size());
}

// ── Reader ───────────────────────────────────────────────────────────────────────────────────

/// @brief A bounds-checked little-endian cursor over one span: every read either succeeds or returns
///        `false`, so a truncated / hostile stream can never walk off the buffer.
class FReader
{
public:
	/// @brief Wraps `InBytes` (borrowed; the caller keeps it alive for the lifetime of this cursor).
	explicit FReader(std::span<const std::byte> InBytes) noexcept
		: Bytes(InBytes)
	{
	}

	/// @brief Bytes not yet consumed.
	[[nodiscard]] std::size_t Remaining() const noexcept { return Bytes.size() - Cursor; }

	/// @brief Reads one byte.
	bool ReadU8(std::uint8_t& Out) noexcept
	{
		if (Remaining() < 1)
		{
			return false;
		}
		Out = static_cast<std::uint8_t>(Bytes[Cursor]);
		Cursor += 1;
		return true;
	}

	/// @brief Reads a 32-bit little-endian value.
	bool ReadU32(std::uint32_t& Out) noexcept
	{
		if (Remaining() < 4)
		{
			return false;
		}
		Out = 0;
		for (int Index = 0; Index < 4; ++Index)
		{
			Out |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Cursor + Index]))
				<< (Index * 8);
		}
		Cursor += 4;
		return true;
	}

	/// @brief Reads a 64-bit little-endian value.
	bool ReadU64(std::uint64_t& Out) noexcept
	{
		if (Remaining() < 8)
		{
			return false;
		}
		Out = 0;
		for (int Index = 0; Index < 8; ++Index)
		{
			Out |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(Bytes[Cursor + Index]))
				<< (Index * 8);
		}
		Cursor += 8;
		return true;
	}

	/// @brief Copies exactly `Count` bytes into `Out`.
	bool ReadRaw(void* Out, std::size_t Count) noexcept
	{
		if (Count > Remaining())
		{
			return false;
		}
		if (Count > 0 && Out != nullptr)
		{
			std::memcpy(Out, Bytes.data() + Cursor, Count);
		}
		Cursor += Count;
		return true;
	}

	/// @brief Reads a `u32 len + UTF-8` string.
	bool ReadText(std::string& Out)
	{
		std::uint32_t Length = 0;
		if (!ReadU32(Length) || static_cast<std::size_t>(Length) > Remaining())
		{
			return false;
		}
		Out.assign(reinterpret_cast<const char*>(Bytes.data() + Cursor),
			static_cast<std::size_t>(Length));
		Cursor += Length;
		return true;
	}

	/// @brief Hands out the next `Count` bytes and advances past them (the sub-span borrows `Bytes`).
	bool Take(std::size_t Count, std::span<const std::byte>& Out) noexcept
	{
		if (Count > Remaining())
		{
			return false;
		}
		Out = Bytes.subspan(Cursor, Count);
		Cursor += Count;
		return true;
	}

private:
	std::span<const std::byte> Bytes;
	std::size_t                Cursor = 0;
};

/// @brief Stores `Message` into `OutError` and answers `false` (one-line failure chaining).
inline bool FailBinary(std::string& OutError, std::string_view Message)
{
	OutError.assign(Message);
	return false;
}

// ── Writer ───────────────────────────────────────────────────────────────────────────────────

/// @brief Appends one `N x f32` vector (explicit little-endian, so the stream is host-independent).
inline void AppendFloatRun(std::vector<std::byte>& Out, const void* Value, std::size_t Size)
{
	const auto* Raw = static_cast<const std::byte*>(Value);
	for (std::size_t Offset = 0; Offset + 4 <= Size; Offset += 4)
	{
		float Component = 0.0f;
		std::memcpy(&Component, Raw + Offset, 4);
		std::uint32_t Bits = 0;
		std::memcpy(&Bits, &Component, 4);
		AppendU32(Out, Bits);
	}
}

/// @brief Writes ONE value (scalar, string, guid, nested struct or array) in its self-describing form.
/// @param Size        `sizeof` the member (`Vec*` / `Guid` / `Enum` need it to know their extent).
/// @param ElementSize `sizeof` one array element (ignored for non-array field types).
inline bool WriteBinaryValue(EReflectFieldType FieldType, EReflectFieldType ElementType,
	const void* SubTypeId, std::size_t Size, std::size_t ElementSize, const FReflectArrayOps& ArrayOps,
	const void* Value, IReflectRegistry* Registry, std::uint32_t Depth, std::vector<std::byte>& Out,
	std::string& OutError);

/// @brief Writes one whole document (a root object, or a nested `Struct` / `Struct` array element).
inline bool WriteBinaryDocument(const FReflectTypeDesc& Desc, const void* Instance,
	IReflectRegistry* Registry, std::uint32_t Depth, std::vector<std::byte>& Out, std::string& OutError)
{
	if (Depth > KBinaryMaxDepth)
	{
		return FailBinary(OutError, "binary: nested structs exceed the depth limit");
	}
	if (Instance == nullptr)
	{
		return FailBinary(OutError, "binary: the instance pointer is null");
	}

	AppendRaw(Out, KBinaryMagic, 4);
	AppendU32(Out, KBinaryFormatVersion);
	AppendText(Out, Desc.TypeName);
	AppendU32(Out, Desc.SchemaVersion);

	std::uint32_t FieldCount = 0;
	for (const FReflectFieldDesc& Field : Desc.Fields)
	{
		if (!Field.Meta.bTransient)
		{
			++FieldCount;
		}
	}
	AppendU32(Out, FieldCount);

	for (const FReflectFieldDesc& Field : Desc.Fields)
	{
		if (Field.Meta.bTransient)
		{
			continue; // runtime-only: never written, so a reader cannot overwrite it either
		}

		std::vector<std::byte> ValueBytes;
		const auto* Address = static_cast<const std::byte*>(Instance) + Field.Offset;
		if (!WriteBinaryValue(Field.FieldType, Field.ElementType, Field.SubTypeId, Field.Size,
				Field.ElementSize, Field.ArrayOps, Address, Registry, Depth + 1, ValueBytes, OutError))
		{
			return false;
		}

		AppendText(Out, Field.Name);
		AppendByte(Out, static_cast<std::uint8_t>(Field.FieldType));
		AppendU32(Out, static_cast<std::uint32_t>(ValueBytes.size()));
		AppendRaw(Out, ValueBytes.data(), ValueBytes.size());
	}
	return true;
}

/// @brief The implementation of `WriteBinaryValue` (see the call above).
inline bool WriteBinaryValue(EReflectFieldType FieldType, EReflectFieldType ElementType,
	const void* SubTypeId, std::size_t Size, std::size_t ElementSize, const FReflectArrayOps& ArrayOps,
	const void* Value, IReflectRegistry* Registry, std::uint32_t Depth, std::vector<std::byte>& Out,
	std::string& OutError)
{
	if (Value == nullptr)
	{
		return FailBinary(OutError, "binary: a field address is null");
	}

	switch (FieldType)
	{
	case EReflectFieldType::Bool:
	{
		std::uint8_t Raw = 0;
		std::memcpy(&Raw, Value, 1);
		AppendByte(Out, Raw == 0 ? 0 : 1);
		return true;
	}
	case EReflectFieldType::Int32:
	case EReflectFieldType::UInt32:
	{
		std::uint32_t Raw = 0;
		std::memcpy(&Raw, Value, 4);
		AppendU32(Out, Raw);
		return true;
	}
	case EReflectFieldType::Int64:
	case EReflectFieldType::UInt64:
	{
		std::uint64_t Raw = 0;
		std::memcpy(&Raw, Value, 8);
		AppendU64(Out, Raw);
		return true;
	}
	case EReflectFieldType::Float:
	{
		std::uint32_t Raw = 0;
		std::memcpy(&Raw, Value, 4);
		AppendU32(Out, Raw);
		return true;
	}
	case EReflectFieldType::Double:
	{
		std::uint64_t Raw = 0;
		std::memcpy(&Raw, Value, 8);
		AppendU64(Out, Raw);
		return true;
	}
	case EReflectFieldType::String:
	{
		AppendText(Out, *static_cast<const std::string*>(Value));
		return true;
	}
	case EReflectFieldType::Vec2:
	case EReflectFieldType::Vec3:
	case EReflectFieldType::Vec4:
	{
		const std::size_t Expected = (FieldType == EReflectFieldType::Vec2) ? 8u
			: (FieldType == EReflectFieldType::Vec3)                         ? 12u
																			: 16u;
		if (Size != Expected)
		{
			return FailBinary(OutError, "binary: a Vec2/Vec3/Vec4 field has an unexpected size");
		}
		AppendFloatRun(Out, Value, Size);
		return true;
	}
	case EReflectFieldType::Guid:
	{
		if (Size != 16)
		{
			return FailBinary(OutError, "binary: a Guid field is not 16 bytes");
		}
		const auto* Raw = static_cast<const std::byte*>(Value);
		std::uint64_t High = 0;
		std::uint64_t Low  = 0;
		std::memcpy(&High, Raw, 8);
		std::memcpy(&Low, Raw + 8, 8);
		AppendU64(Out, High);
		AppendU64(Out, Low);
		return true;
	}
	case EReflectFieldType::Enum:
	{
		if (Size == 0 || Size > 8)
		{
			return FailBinary(OutError, "binary: an Enum field is wider than 8 bytes");
		}
		AppendRaw(Out, Value, Size);
		return true;
	}
	case EReflectFieldType::Struct:
	{
		if (SubTypeId == nullptr)
		{
			return FailBinary(OutError, "binary: a nested struct field carries no SubTypeId");
		}
		FReflectTypeDesc SubDesc;
		if (Registry == nullptr || !Registry->GetTypeDesc(SubTypeId, SubDesc))
		{
			return FailBinary(OutError,
				"binary: a nested struct type is not registered (register it, or mark the field transient)");
		}
		std::vector<std::byte> Nested;
		if (!WriteBinaryDocument(SubDesc, Value, Registry, Depth, Nested, OutError))
		{
			return false;
		}
		AppendU32(Out, static_cast<std::uint32_t>(Nested.size()));
		AppendRaw(Out, Nested.data(), Nested.size());
		return true;
	}
	case EReflectFieldType::Array:
	{
		if (ArrayOps.GetSize == nullptr || ArrayOps.GetElementConst == nullptr)
		{
			return FailBinary(OutError, "binary: an array field carries no ArrayOps");
		}
		const std::size_t Count = ArrayOps.GetSize(Value);
		if (Count > 0xFFFFFFFFull)
		{
			return FailBinary(OutError, "binary: an array field has more than 2^32 elements");
		}
		AppendU32(Out, static_cast<std::uint32_t>(Count));
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const void* Element = ArrayOps.GetElementConst(Value, Index);
			if (Element == nullptr)
			{
				return FailBinary(OutError, "binary: an array element could not be addressed");
			}
			if (!WriteBinaryValue(ElementType, EReflectFieldType::Bool, SubTypeId, ElementSize,
					ElementSize, FReflectArrayOps{}, Element, Registry, Depth + 1, Out, OutError))
			{
				return false;
			}
		}
		return true;
	}
	default:
		return FailBinary(OutError, "binary: unknown field type");
	}
}

// ── Reader ───────────────────────────────────────────────────────────────────────────────────

/// @brief Reads ONE value from `Reader` (the inverse of `WriteBinaryValue`).
inline bool ReadBinaryValue(FReader& Reader, EReflectFieldType FieldType, EReflectFieldType ElementType,
	const void* SubTypeId, std::size_t Size, std::size_t ElementSize, const FReflectArrayOps& ArrayOps,
	void* Value, IReflectRegistry* Registry, std::uint32_t Depth, std::string& OutError);

/// @brief Reads one whole document into `Instance` (absent fields keep their current C++ values).
/// @param bRoot `true` at the top level: only then are `SourceVersion` / `FieldsRead` / `FieldsSkipped`
///              recorded, so a nested struct does not distort the caller's accounting.
inline bool ReadBinaryDocument(const FReflectTypeDesc& Desc, IReflectRegistry* Registry, void* Instance,
	std::span<const std::byte> Bytes, bool bRoot, std::uint32_t Depth, FArchiveResult& Result,
	std::string& OutError)
{
	if (Depth > KBinaryMaxDepth)
	{
		return FailBinary(OutError, "binary: nested structs exceed the depth limit");
	}
	if (Instance == nullptr)
	{
		return FailBinary(OutError, "binary: the instance pointer is null");
	}

	FReader Reader(Bytes);

	std::uint8_t Magic[4] = { 0, 0, 0, 0 };
	if (!Reader.ReadRaw(Magic, 4) || std::memcmp(Magic, KBinaryMagic, 4) != 0)
	{
		return FailBinary(OutError, "binary: missing the 'MARC' magic (not a Maho archive stream)");
	}

	std::uint32_t FormatVersion = 0;
	if (!Reader.ReadU32(FormatVersion))
	{
		return FailBinary(OutError, "binary: truncated format version");
	}
	if (FormatVersion != KBinaryFormatVersion)
	{
		return FailBinary(OutError, "binary: unsupported format version " + std::to_string(FormatVersion));
	}

	std::string TypeName;
	if (!Reader.ReadText(TypeName))
	{
		return FailBinary(OutError, "binary: truncated type name");
	}

	std::uint32_t SchemaVersion = 0;
	if (!Reader.ReadU32(SchemaVersion))
	{
		return FailBinary(OutError, "binary: truncated schema version");
	}
	if (bRoot)
	{
		Result.SourceVersion = SchemaVersion;
	}

	std::uint32_t FieldCount = 0;
	if (!Reader.ReadU32(FieldCount))
	{
		return FailBinary(OutError, "binary: truncated field count");
	}
	if (FieldCount > KBinaryMaxFieldCount)
	{
		return FailBinary(OutError, "binary: implausible field count");
	}

	for (std::uint32_t Index = 0; Index < FieldCount; ++Index)
	{
		std::string FieldName;
		if (!Reader.ReadText(FieldName))
		{
			return FailBinary(OutError, "binary: truncated field name");
		}

		std::uint8_t WireType = 0;
		if (!Reader.ReadU8(WireType))
		{
			return FailBinary(OutError, "binary: truncated wire field type");
		}
		(void)WireType; // advisory only: records are matched by NAME, never by their type byte

		std::uint32_t ValueSize = 0;
		if (!Reader.ReadU32(ValueSize))
		{
			return FailBinary(OutError, "binary: truncated field size");
		}

		std::span<const std::byte> ValueBytes;
		if (!Reader.Take(static_cast<std::size_t>(ValueSize), ValueBytes))
		{
			return FailBinary(OutError, "binary: truncated field value");
		}

		const FReflectFieldDesc* Target = Desc.FindField(FieldName);
		if (Target == nullptr || Target->Meta.bTransient)
		{
			if (bRoot)
			{
				++Result.FieldsSkipped; // retired / unknown / runtime-only: skipped by advancing the cursor
			}
			continue;
		}

		auto*       Destination = static_cast<std::byte*>(Instance) + Target->Offset;
		FReader     FieldReader(ValueBytes);
		if (!ReadBinaryValue(FieldReader, Target->FieldType, Target->ElementType, Target->SubTypeId,
				Target->Size, Target->ElementSize, Target->ArrayOps, Destination, Registry, Depth + 1,
				OutError))
		{
			return false;
		}
		if (FieldReader.Remaining() != 0)
		{
			return FailBinary(OutError,
				"binary: field '" + FieldName + "' carries more bytes than its type consumes");
		}
		if (bRoot)
		{
			++Result.FieldsRead;
		}
	}
	return true;
}

/// @brief The implementation of `ReadBinaryValue` (see the call above).
inline bool ReadBinaryValue(FReader& Reader, EReflectFieldType FieldType, EReflectFieldType ElementType,
	const void* SubTypeId, std::size_t Size, std::size_t ElementSize, const FReflectArrayOps& ArrayOps,
	void* Value, IReflectRegistry* Registry, std::uint32_t Depth, std::string& OutError)
{
	if (Value == nullptr)
	{
		return FailBinary(OutError, "binary: a field destination is null");
	}

	switch (FieldType)
	{
	case EReflectFieldType::Bool:
	{
		std::uint8_t Raw = 0;
		if (!Reader.ReadU8(Raw))
		{
			return FailBinary(OutError, "binary: truncated bool");
		}
		const bool Decoded = (Raw != 0);
		std::memcpy(Value, &Decoded, 1);
		return true;
	}
	case EReflectFieldType::Int32:
	case EReflectFieldType::UInt32:
	{
		std::uint32_t Raw = 0;
		if (!Reader.ReadU32(Raw))
		{
			return FailBinary(OutError, "binary: truncated 32-bit integer");
		}
		std::memcpy(Value, &Raw, 4);
		return true;
	}
	case EReflectFieldType::Int64:
	case EReflectFieldType::UInt64:
	{
		std::uint64_t Raw = 0;
		if (!Reader.ReadU64(Raw))
		{
			return FailBinary(OutError, "binary: truncated 64-bit integer");
		}
		std::memcpy(Value, &Raw, 8);
		return true;
	}
	case EReflectFieldType::Float:
	{
		std::uint32_t Raw = 0;
		if (!Reader.ReadU32(Raw))
		{
			return FailBinary(OutError, "binary: truncated float");
		}
		std::memcpy(Value, &Raw, 4);
		return true;
	}
	case EReflectFieldType::Double:
	{
		std::uint64_t Raw = 0;
		if (!Reader.ReadU64(Raw))
		{
			return FailBinary(OutError, "binary: truncated double");
		}
		std::memcpy(Value, &Raw, 8);
		return true;
	}
	case EReflectFieldType::String:
	{
		std::string Text;
		if (!Reader.ReadText(Text))
		{
			return FailBinary(OutError, "binary: truncated string");
		}
		*static_cast<std::string*>(Value) = std::move(Text);
		return true;
	}
	case EReflectFieldType::Vec2:
	case EReflectFieldType::Vec3:
	case EReflectFieldType::Vec4:
	{
		const std::size_t Expected = (FieldType == EReflectFieldType::Vec2) ? 8u
			: (FieldType == EReflectFieldType::Vec3)                         ? 12u
																			: 16u;
		if (Size != Expected)
		{
			return FailBinary(OutError, "binary: a Vec2/Vec3/Vec4 field has an unexpected size");
		}
		auto* Raw = static_cast<std::byte*>(Value);
		for (std::size_t Offset = 0; Offset < Expected; Offset += 4)
		{
			std::uint32_t Bits = 0;
			if (!Reader.ReadU32(Bits))
			{
				return FailBinary(OutError, "binary: truncated vector component");
			}
			std::memcpy(Raw + Offset, &Bits, 4);
		}
		return true;
	}
	case EReflectFieldType::Guid:
	{
		if (Size != 16)
		{
			return FailBinary(OutError, "binary: a Guid field is not 16 bytes");
		}
		std::uint64_t High = 0;
		std::uint64_t Low  = 0;
		if (!Reader.ReadU64(High) || !Reader.ReadU64(Low))
		{
			return FailBinary(OutError, "binary: truncated guid");
		}
		auto* Raw = static_cast<std::byte*>(Value);
		std::memcpy(Raw, &High, 8);
		std::memcpy(Raw + 8, &Low, 8);
		return true;
	}
	case EReflectFieldType::Enum:
	{
		if (Size == 0 || Size > 8)
		{
			return FailBinary(OutError, "binary: an Enum field is wider than 8 bytes");
		}
		return Reader.ReadRaw(Value, Size) ? true
										   : FailBinary(OutError, "binary: truncated enum");
	}
	case EReflectFieldType::Struct:
	{
		if (SubTypeId == nullptr)
		{
			return FailBinary(OutError, "binary: a nested struct field carries no SubTypeId");
		}
		std::uint32_t NestedSize = 0;
		if (!Reader.ReadU32(NestedSize))
		{
			return FailBinary(OutError, "binary: truncated nested struct size");
		}
		std::span<const std::byte> NestedBytes;
		if (!Reader.Take(NestedSize, NestedBytes))
		{
			return FailBinary(OutError, "binary: truncated nested struct");
		}
		FReflectTypeDesc SubDesc;
		if (Registry == nullptr || !Registry->GetTypeDesc(SubTypeId, SubDesc))
		{
			return FailBinary(OutError, "binary: a nested struct type is not registered");
		}
		FArchiveResult Ignored;
		return ReadBinaryDocument(SubDesc, Registry, Value, NestedBytes, false, Depth + 1, Ignored,
			OutError);
	}
	case EReflectFieldType::Array:
	{
		if (ArrayOps.Resize == nullptr || ArrayOps.GetElement == nullptr)
		{
			return FailBinary(OutError, "binary: an array field carries no ArrayOps");
		}
		std::uint32_t Count = 0;
		if (!Reader.ReadU32(Count))
		{
			return FailBinary(OutError, "binary: truncated array count");
		}
		// Every element occupies at least one byte, so a count larger than what is left is a corrupt
		// header -- rejecting it here is also what keeps `Resize` from being asked for a giant allocation.
		if (static_cast<std::size_t>(Count) > Reader.Remaining())
		{
			return FailBinary(OutError, "binary: an array count exceeds the remaining bytes");
		}
		ArrayOps.Resize(Value, Count);
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			void* Element = ArrayOps.GetElement(Value, Index);
			if (Element == nullptr)
			{
				return FailBinary(OutError, "binary: an array element could not be addressed");
			}
			if (!ReadBinaryValue(Reader, ElementType, EReflectFieldType::Bool, SubTypeId, ElementSize,
					ElementSize, FReflectArrayOps{}, Element, Registry, Depth + 1, OutError))
			{
				return false;
			}
		}
		return true;
	}
	default:
		return FailBinary(OutError, "binary: unknown field type");
	}
}

} // namespace Maho::ArchiveDetail