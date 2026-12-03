/// @file
/// @brief Private image codec of `StandardAssets.dll`: `stb_image` decode (PNG / JPG / TGA / BMP / GIF / PSD /
///        HDR) into RGBA8, plus `stb_image_write` PNG encode from RGBA8.
/// @note PRIVATE to `StandardAssets.dll`. `<stb_image.h>` / `<stb_image_write.h>` never leave this module, which
///       is what keeps `Public/StandardAssets/StandardAssets.h` third-party-free and this DLL's PE import table
///       limited to `MahoCore.dll` + the CRT + `KERNEL32.dll` (no `ole32.dll`, no `windowscodecs`).
/// @note Both directions take BYTES, not a path: file IO belongs to `AssetModule.cpp`, so the same
///       codec serves an asynchronous import (bytes read on the `AssetIO` thread) and any in-memory
///       round trip a caller performs.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::Asset
{

/// @brief One decoded image, tightly packed RGBA8 (4 bytes / pixel, top row first).
struct FDecodedImage
{
	std::uint32_t          Width  = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Pixels;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return Width > 0 && Height > 0
			&& Pixels.size() == static_cast<std::size_t>(Width) * Height * 4u;
	}
};

/// @brief Decodes PNG / JPG / TGA / BMP / GIF / PSD / HDR bytes into tightly packed RGBA8.
///
/// An HDR input is tone-mapped to 8 bits by `stb_image` itself (`stbi_load_from_memory` with a
/// 4-channel request runs the library's HDR -> LDR path), which keeps the engine's ONE canonical
/// upload layout (`R8G8B8A8_UNorm`) intact for every source format.
/// @return `false` (with `OutImage` cleared) when the bytes are not a decodable image.
bool DecodeImageBytes(std::span<const std::byte> Bytes, FDecodedImage& OutImage);

/// @brief Encodes RGBA8 into a PNG byte stream (`stb_image_write`, straight into a `std::vector`).
/// @param Rgba8 Must be exactly `Width * Height * 4` bytes (the caller validates, this re-checks).
/// @return `false` when the size is wrong or the encoder fails; `OutPng` is then empty.
bool EncodePngBytes(std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Rgba8,
	std::vector<std::byte>& OutPng);

} // namespace Maho::Asset