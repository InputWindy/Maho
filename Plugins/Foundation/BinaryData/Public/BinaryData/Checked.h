/// @file
/// @brief Checked arithmetic for byte ranges, pitches and storage alignment.
#pragma once

#include <bit>
#include <cstdint>

namespace Maho::BinaryData
{

/// All operations leave Out unchanged on failure. Out may alias an operand.
[[nodiscard]] constexpr bool CheckedAdd(std::uint64_t A, std::uint64_t B, std::uint64_t& Out) noexcept
{
	if (B > UINT64_MAX - A)
	{
		return false;
	}
	Out = A + B;
	return true;
}

[[nodiscard]] constexpr bool CheckedMultiply(std::uint64_t A, std::uint64_t B, std::uint64_t& Out) noexcept
{
	if (A != 0 && B > UINT64_MAX / A)
	{
		return false;
	}
	Out = A * B;
	return true;
}

/// Alignment is a power of two expressed in the same units as Value.
[[nodiscard]] constexpr bool CheckedAlignUp(std::uint64_t Value, std::uint64_t Alignment,
	std::uint64_t& Out) noexcept
{
	if (!std::has_single_bit(Alignment))
	{
		return false;
	}
	const std::uint64_t Mask = Alignment - 1;
	std::uint64_t Sum = 0;
	if (!CheckedAdd(Value, Mask, Sum))
	{
		return false;
	}
	Out = Sum & ~Mask;
	return true;
}

} // namespace Maho::BinaryData
