/// @file
/// @brief Exact integer interleaving. UE 5.6 Engine/Source/Runtime/Core/Public/
/// GenericPlatform/GenericPlatformMath.h:841-904, MortonCode2/3 and inverses.
/// Check domain bounds before spreading so out-of-range pages cannot alias valid pages.
#pragma once

#include <array>
#include <cstdint>

namespace Maho::BinaryData
{

namespace Detail
{

[[nodiscard]] constexpr std::uint32_t Spread2(std::uint32_t X) noexcept
{
	X = (X | (X << 8)) & 0x00ff00ffu;
	X = (X | (X << 4)) & 0x0f0f0f0fu;
	X = (X | (X << 2)) & 0x33333333u;
	return (X | (X << 1)) & 0x55555555u;
}

[[nodiscard]] constexpr std::uint32_t Compact2(std::uint32_t X) noexcept
{
	X &= 0x55555555u;
	X = (X | (X >> 1)) & 0x33333333u;
	X = (X | (X >> 2)) & 0x0f0f0f0fu;
	X = (X | (X >> 4)) & 0x00ff00ffu;
	return (X | (X >> 8)) & 0x0000ffffu;
}

[[nodiscard]] constexpr std::uint32_t Spread3(std::uint32_t X) noexcept
{
	X = (X | (X << 16)) & 0xff0000ffu;
	X = (X | (X << 8)) & 0x0300f00fu;
	X = (X | (X << 4)) & 0x030c30c3u;
	return (X | (X << 2)) & 0x09249249u;
}

[[nodiscard]] constexpr std::uint32_t Compact3(std::uint32_t X) noexcept
{
	X &= 0x09249249u;
	X = (X | (X >> 2)) & 0x030c30c3u;
	X = (X | (X >> 4)) & 0x0300f00fu;
	X = (X | (X >> 8)) & 0xff0000ffu;
	return (X | (X >> 16)) & 0x000003ffu;
}

} // namespace Detail

[[nodiscard]] constexpr bool EncodeMorton2D(std::uint32_t X, std::uint32_t Y, std::uint32_t& Out) noexcept
{
	if ((X | Y) > 0xffffu)
	{
		return false;
	}
	Out = Detail::Spread2(X) | (Detail::Spread2(Y) << 1);
	return true;
}

[[nodiscard]] constexpr std::array<std::uint32_t, 2> DecodeMorton2D(std::uint32_t Code) noexcept
{
	return { Detail::Compact2(Code), Detail::Compact2(Code >> 1) };
}

[[nodiscard]] constexpr bool EncodeMorton3D(std::uint32_t X, std::uint32_t Y, std::uint32_t Z,
	std::uint32_t& Out) noexcept
{
	if ((X | Y | Z) > 0x3ffu)
	{
		return false;
	}
	Out = Detail::Spread3(X) | (Detail::Spread3(Y) << 1) | (Detail::Spread3(Z) << 2);
	return true;
}

[[nodiscard]] constexpr bool DecodeMorton3D(std::uint32_t Code,
	std::array<std::uint32_t, 3>& Out) noexcept
{
	if (Code > 0x3fffffffu)
	{
		return false;
	}
	Out = { Detail::Compact3(Code), Detail::Compact3(Code >> 1), Detail::Compact3(Code >> 2) };
	return true;
}

} // namespace Maho::BinaryData
