/// MSI1. Fixed-width LE words including booleans and enum values. A vector length
/// counts records. A UTF-8 length counts bytes. A SHA uses the four MVRS u64 words.
/// The revision supplied to the reader is the SHA-256 of the complete index.
#pragma once

#include <ProjectImporter/RenderSceneIndexFields.h>
#include <BinaryData/ByteStream.h>

namespace Maho::RenderSceneDetail
{
inline constexpr std::uint32_t KMagic = 0x3149534d; // MSI1
inline constexpr std::uint32_t KVersion = 1;

/// RFC 3629. Reject embedded NUL: IDs may cross C string interfaces.
inline bool ValidText(std::string_view S)
{
	const auto* P = reinterpret_cast<const unsigned char*>(S.data());
	for (std::size_t I = 0; I < S.size();)
	{
		const auto B = P[I++];
		if (!B) return false;
		if (B < 0x80) continue;
		if (B < 0xc2 || B > 0xf4) return false;
		const unsigned Count = B < 0xe0 ? 1 : B < 0xf0 ? 2 : 3;
		if (Count > S.size() - I || (B == 0xe0 && P[I] < 0xa0) || (B == 0xed && P[I] >= 0xa0)
			|| (B == 0xf0 && P[I] < 0x90) || (B == 0xf4 && P[I] >= 0x90)) return false;
		for (unsigned J = 0; J < Count; ++J) if ((P[I++] & 0xc0) != 0x80) return false;
	}
	return true;
}

struct FWriter
{
	std::vector<std::byte> Bytes;
	const char* InvalidField = nullptr;

	template<class T>
	void operator()(const char* Name, const T& Value)
	{
		if (InvalidField) return;
		if (!Write(Value) && !InvalidField) InvalidField = Name;
	}

	template<class T>
	bool Write(const T& V)
	{
		using namespace BinaryData;
		if (Bytes.size() > KMaxRenderSceneIndexBytes - 4) return false;
		if constexpr (std::is_same_v<T, std::string>)
		{
			if (V.size() > KMaxRenderSceneIndexBytes - Bytes.size() - 4 || !ValidText(V)) return false;
			AppendU32(Bytes, static_cast<std::uint32_t>(V.size()));
			const auto Text = std::as_bytes(std::span(V));
			Bytes.insert(Bytes.end(), Text.begin(), Text.end());
			return true;
		}
		else if constexpr (std::is_same_v<T, float>)
		{
			if (!std::isfinite(V)) return false;
			AppendF32(Bytes, V);
			return true;
		}
		else if constexpr (std::is_same_v<T, std::uint64_t>)
		{
			if (Bytes.size() > KMaxRenderSceneIndexBytes - 8) return false;
			AppendU64(Bytes, V);
			return true;
		}
		else if constexpr (std::is_enum_v<T> || std::is_same_v<T, bool> || std::is_same_v<T, std::uint32_t>
			|| std::is_same_v<T, std::uint8_t>)
		{
			AppendU32(Bytes, static_cast<std::uint32_t>(V));
			return true;
		}
		else if constexpr (std::is_same_v<T, FEntityGuid>) return Write(V.High) && Write(V.Low);
		else if constexpr (std::is_same_v<T, FContentHash256>) return Write(V.Words);
		else if constexpr (std::is_same_v<T, FVec2>) return Write(V.X) && Write(V.Y);
		else if constexpr (std::is_same_v<T, FVec3>) return Write(V.X) && Write(V.Y) && Write(V.Z);
		else if constexpr (std::is_same_v<T, FVec4>) return Write(V.X) && Write(V.Y) && Write(V.Z) && Write(V.W);
		else if constexpr (requires { V.begin(); V.end(); })
		{
			if constexpr (requires { V.capacity(); })
			{
				if (V.size() > (KMaxRenderSceneIndexBytes - Bytes.size() - 4) / 4) return false;
				AppendU32(Bytes, static_cast<std::uint32_t>(V.size()));
			}
			for (const auto& Element : V) if (!Write(Element)) return false;
			return true;
		}
		else
		{
			VisitFields(V, *this);
			return !InvalidField;
		}
	}
};

struct FReader
{
	BinaryData::FByteReader Input;
	const char* InvalidField = nullptr;

	template<class T>
	void operator()(const char* Name, T& Value)
	{
		if (InvalidField) return;
		if (!Read(Value) && !InvalidField) InvalidField = Name;
	}

	template<class T>
	bool Read(T& V)
	{
		if constexpr (std::is_same_v<T, std::string>)
		{
			std::uint32_t Length{};
			std::span<const std::byte> Text;
			if (!Input.ReadU32(Length) || !Input.ReadBytes(Length, Text)) return false;
			V.assign(reinterpret_cast<const char*>(Text.data()), Length);
			return ValidText(V);
		}
		else if constexpr (std::is_same_v<T, float>) return Input.ReadF32(V) && std::isfinite(V);
		else if constexpr (std::is_same_v<T, std::uint64_t>) return Input.ReadU64(V);
		else if constexpr (std::is_same_v<T, std::uint32_t>) return Input.ReadU32(V);
		else if constexpr (std::is_enum_v<T> || std::is_same_v<T, bool> || std::is_same_v<T, std::uint8_t>)
		{
			std::uint32_t Word{};
			if (!Input.ReadU32(Word) || Word > (std::is_same_v<T, bool> ? 1u : 255u)) return false;
			if constexpr (std::is_same_v<T, bool>) V = Word != 0;
			else V = static_cast<T>(Word);
			return true;
		}
		else if constexpr (std::is_same_v<T, FEntityGuid>) return Read(V.High) && Read(V.Low);
		else if constexpr (std::is_same_v<T, FContentHash256>) return Read(V.Words);
		else if constexpr (std::is_same_v<T, FVec2>) return Read(V.X) && Read(V.Y);
		else if constexpr (std::is_same_v<T, FVec3>) return Read(V.X) && Read(V.Y) && Read(V.Z);
		else if constexpr (std::is_same_v<T, FVec4>) return Read(V.X) && Read(V.Y) && Read(V.Z) && Read(V.W);
		else if constexpr (requires { V.emplace_back(); })
		{
			// Every element consumes at least one word. Grow only as fields are
			// actually decoded. Never allocate a full vector on the strength of a count.
			std::uint32_t Count{};
			if (!Input.ReadU32(Count) || Count > Input.Remaining() / 4) return false;
			for (std::uint32_t I = 0; I < Count; ++I) if (!Read(V.emplace_back())) return false;
			return true;
		}
		else if constexpr (requires { V.begin(); V.end(); })
		{
			for (auto& Element : V) if (!Read(Element)) return false;
			return true;
		}
		else
		{
			VisitFields(V, *this);
			return !InvalidField;
		}
	}
};
} // namespace Maho::RenderSceneDetail
