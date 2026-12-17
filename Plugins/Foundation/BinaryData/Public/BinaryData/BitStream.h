/// @file
/// @brief Bounded LSB-first bit streams. Equivalent field order and zero padding to UE 5.6
/// Engine/Source/Developer/NaniteBuilder/Private/NaniteEncode.cpp:370-408.
/// CPU reads stop at the declared bit length, including on the last unaligned word.
#pragma once

#include <BinaryData/Checked.h>

#include <algorithm>
#include <cstddef>
#include <span>

namespace Maho::BinaryData
{

namespace Detail
{

[[nodiscard]] constexpr std::uint64_t BytesForBits(std::uint64_t Bits) noexcept
{
	return Bits / 8u + (Bits % 8u != 0u ? 1u : 0u);
}

} // namespace Detail

/// Writes one section into caller-owned storage. Failed operations preserve cursor and bytes.
class FBitWriter
{
public:
	explicit FBitWriter(std::span<std::byte> InBytes) noexcept : Bytes(InBytes) {}

	[[nodiscard]] std::uint64_t BitCount() const noexcept { return Cursor; }

	[[nodiscard]] bool WriteBits(std::uint64_t Value, std::uint32_t Width) noexcept
	{
		std::uint64_t End = 0;
		if (Sealed || Width > 64u || (Width < 64u && (Value >> Width) != 0u)
			|| !CheckedAdd(Cursor, Width, End) || Detail::BytesForBits(End) > Bytes.size())
		{
			return false;
		}
		while (Cursor < End)
		{
			const auto Index = static_cast<std::size_t>(Cursor / 8u);
			const auto Shift = static_cast<unsigned>(Cursor % 8u);
			const auto Take = (std::min)(8u - Shift, Width);
			const auto Part = static_cast<std::byte>((Value & ((1u << Take) - 1u)) << Shift);
			// First access initializes the entire byte, including its unused high bits.
			Bytes[Index] = Shift == 0 ? Part : Bytes[Index] | Part;
			Value >>= Take;
			Width -= Take;
			Cursor += Take;
		}
		return true;
	}

	/// Zero-pad to a power-of-two byte alignment. BitCount excludes the padding.
	[[nodiscard]] bool Finish(std::uint64_t Alignment, std::span<const std::byte>& Out) noexcept
	{
		const std::uint64_t Used = Detail::BytesForBits(Cursor);
		std::uint64_t Size = 0;
		if (Sealed || !CheckedAlignUp(Used, Alignment, Size) || Size > Bytes.size())
		{
			return false;
		}
		auto Padding = Bytes.subspan(static_cast<std::size_t>(Used), static_cast<std::size_t>(Size - Used));
		std::fill(Padding.begin(), Padding.end(), std::byte{});
		Out = Bytes.first(static_cast<std::size_t>(Size));
		Sealed = true;
		return true;
	}

private:
	std::span<std::byte> Bytes;
	std::uint64_t Cursor = 0;
	bool Sealed = false;
};

/// Supply exactly one section, its logical length and alignment. Padding must be canonical.
class FBitReader
{
public:
	FBitReader(std::span<const std::byte> InBytes, std::uint64_t BitCount,
		std::uint64_t Alignment = 1) noexcept : Bytes(InBytes), Limit(BitCount)
	{
		const std::uint64_t Used = Detail::BytesForBits(Limit);
		std::uint64_t Size = 0;
		if (!CheckedAlignUp(Used, Alignment, Size) || Size != Bytes.size())
		{
			return;
		}
		const auto TailBits = static_cast<unsigned>(Limit % 8u);
		if (TailBits != 0 && (std::to_integer<unsigned>(Bytes[static_cast<std::size_t>(Used - 1)])
			>> TailBits) != 0)
		{
			return;
		}
		auto Padding = Bytes.subspan(static_cast<std::size_t>(Used));
		Valid = std::all_of(Padding.begin(), Padding.end(), [](std::byte Byte) { return Byte == std::byte{}; });
	}

	[[nodiscard]] bool IsValid() const noexcept { return Valid; }
	[[nodiscard]] std::uint64_t Position() const noexcept { return Cursor; }

	[[nodiscard]] bool ReadBits(std::uint32_t Width, std::uint64_t& Out) noexcept
	{
		if (!Valid || Width > 64u || Width > Limit - Cursor)
		{
			return false;
		}
		std::uint64_t Value = 0;
		unsigned Written = 0;
		while (Written < Width)
		{
			const auto Shift = static_cast<unsigned>(Cursor % 8u);
			const auto Take = (std::min)(8u - Shift, Width - Written);
			const auto Byte = std::to_integer<std::uint64_t>(Bytes[static_cast<std::size_t>(Cursor / 8u)]);
			Value |= ((Byte >> Shift) & ((1u << Take) - 1u)) << Written;
			Written += Take;
			Cursor += Take;
		}
		Out = Value;
		return true;
	}

private:
	std::span<const std::byte> Bytes;
	std::uint64_t Limit = 0;
	std::uint64_t Cursor = 0;
	bool Valid = false;
};

} // namespace Maho::BinaryData
