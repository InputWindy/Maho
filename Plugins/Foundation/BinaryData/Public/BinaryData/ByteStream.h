/// @file
/// @brief Fixed-width little-endian scalars shared by containers and derived data.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::BinaryData
{

inline void AppendByte(std::vector<std::byte>& Out, std::uint8_t Value)
{
	Out.push_back(static_cast<std::byte>(Value));
}

namespace Detail
{

inline void AppendLittleEndian(std::vector<std::byte>& Out, std::uint64_t Value, std::size_t Width)
{
	const std::size_t Start = Out.size();
	Out.resize(Start + Width);
	for (std::size_t Index = 0; Index < Width; ++Index)
	{
		Out[Start + Index] = static_cast<std::byte>(Value & 0xffu);
		Value >>= 8u;
	}
}

} // namespace Detail

inline void AppendU16(std::vector<std::byte>& Out, std::uint16_t Value)
{
	Detail::AppendLittleEndian(Out, Value, sizeof(Value));
}

inline void AppendU32(std::vector<std::byte>& Out, std::uint32_t Value)
{
	Detail::AppendLittleEndian(Out, Value, sizeof(Value));
}

inline void AppendU64(std::vector<std::byte>& Out, std::uint64_t Value)
{
	Detail::AppendLittleEndian(Out, Value, sizeof(Value));
}

inline void AppendF32(std::vector<std::byte>& Out, float Value)
{
	AppendU32(Out, std::bit_cast<std::uint32_t>(Value));
}

/// The caller owns the bytes. A failed read leaves both cursor and output unchanged.
class FByteReader
{
public:
	explicit FByteReader(std::span<const std::byte> InBytes) noexcept : Bytes(InBytes) {}

	[[nodiscard]] std::size_t Position() const noexcept { return Cursor; }
	[[nodiscard]] std::size_t Remaining() const noexcept { return Bytes.size() - Cursor; }
	[[nodiscard]] bool Has(std::size_t Count) const noexcept { return Count <= Remaining(); }
	[[nodiscard]] std::span<const std::byte> Rest() const noexcept { return Bytes.subspan(Cursor); }

	[[nodiscard]] bool ReadByte(std::uint8_t& Out) noexcept { return ReadLittleEndian(Out); }
	[[nodiscard]] bool ReadU16(std::uint16_t& Out) noexcept { return ReadLittleEndian(Out); }
	[[nodiscard]] bool ReadU32(std::uint32_t& Out) noexcept { return ReadLittleEndian(Out); }
	[[nodiscard]] bool ReadU64(std::uint64_t& Out) noexcept { return ReadLittleEndian(Out); }

	[[nodiscard]] bool ReadF32(float& Out) noexcept
	{
		std::uint32_t Bits = 0;
		if (!ReadU32(Bits))
		{
			return false;
		}
		Out = std::bit_cast<float>(Bits);
		return true;
	}

	[[nodiscard]] bool ReadBytes(std::size_t Count, std::span<const std::byte>& Out) noexcept
	{
		if (!Has(Count))
		{
			return false;
		}
		Out = Bytes.subspan(Cursor, Count);
		Cursor += Count;
		return true;
	}

	[[nodiscard]] bool Skip(std::size_t Count) noexcept
	{
		if (!Has(Count))
		{
			return false;
		}
		Cursor += Count;
		return true;
	}

private:
	template <typename UInt>
	[[nodiscard]] bool ReadLittleEndian(UInt& Out) noexcept
	{
		if (!Has(sizeof(UInt)))
		{
			return false;
		}
		std::uint64_t Value = 0;
		for (std::size_t Index = 0; Index < sizeof(UInt); ++Index)
		{
			Value |= std::to_integer<std::uint64_t>(Bytes[Cursor + Index]) << (Index * 8u);
		}
		Cursor += sizeof(UInt);
		Out = static_cast<UInt>(Value);
		return true;
	}

	std::span<const std::byte> Bytes;
	std::size_t Cursor = 0;
};

} // namespace Maho::BinaryData
