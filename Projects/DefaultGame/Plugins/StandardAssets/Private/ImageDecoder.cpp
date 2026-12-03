/// @file
/// @brief `stb_image` / `stb_image_write` codec of `Asset.dll`: bytes -> RGBA8 and RGBA8 -> PNG bytes.
///
/// Why a vendored single-header decoder instead of the OS imaging stack: WIC dragged `ole32.dll` and a
/// COM apartment into `Asset.dll`'s import table and only worked on Windows. `stb_image` is pure C++
/// with no OS dependency at all, so the SAME DLL now decodes PNG / JPG / TGA / BMP / GIF / PSD / HDR on
/// every platform, and `dumpbin /DEPENDENTS Asset.dll` stays `MahoCore.dll + CRT + KERNEL32.dll`.
///
/// Threading: `stb_image` keeps NO per-thread or global state (the only global is the failure-reason
/// string, read only after a failure), so this codec is callable from the `AssetIO` thread and from any
/// frame thread without an initialization step -- which is why `InitializeImagingApi` /
/// `ShutdownImagingApi` no longer exist.
///
/// The third-party warnings are silenced around the two `#include`s only: this project's own `/W4`
/// must keep working, and no global warning level is ever lowered.

#include "ImageDecoder.h"

// Both libraries are used purely in memory: no `FILE*` entry point is reachable from `Asset.dll`.
#define STBI_NO_STDIO
#define STBI_FAILURE_USERMSG
#define STB_IMAGE_IMPLEMENTATION
#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <stb_image.h>

#define STBI_WRITE_NO_STDIO
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include <Log/ILog.h>

#include <cstring>
#include <limits>
#include <utility>

namespace Maho::Asset
{

namespace
{

/// @brief The context a `stbi_write_png_to_func` callback receives: the vector it appends into.
struct FPngWriteContext
{
	std::vector<std::byte>* Out = nullptr;
};

/// @brief `stb_image_write` sink: appends one encoded chunk to the caller's vector.
void AppendPngChunk(void* Context, void* Data, int Size)
{
	if (Context == nullptr || Data == nullptr || Size <= 0)
	{
		return;
	}
	auto*               Sink = static_cast<FPngWriteContext*>(Context);
	const std::byte*    Bytes = static_cast<const std::byte*>(Data);
	Sink->Out->insert(Sink->Out->end(), Bytes, Bytes + Size);
}

} // namespace

bool DecodeImageBytes(std::span<const std::byte> Bytes, FDecodedImage& OutImage)
{
	OutImage = FDecodedImage{};
	if (Bytes.empty() || Bytes.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()))
	{
		return false;
	}

	int Width    = 0;
	int Height   = 0;
	int Channels = 0;

	// `req_comp = 4` makes stb normalize EVERY source layout (grey, grey+alpha, RGB, BGR, palette)
	// into the engine's single canonical RGBA8 texel, which is exactly `R8G8B8A8_UNorm`'s memory
	// layout: the renderer uploads it with no conversion at all.
	stbi_uc* Pixels = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(Bytes.data()),
		static_cast<int>(Bytes.size()), &Width, &Height, &Channels, 4);
	if (Pixels == nullptr)
	{
		// In a Shipping build `MAHO_LOG_ERROR` compiles out, so this local is intentionally
		// `[[maybe_unused]]` -- a plain local would trip C4189 and break the "0 warnings" matrix.
		[[maybe_unused]] const char* Reason = stbi_failure_reason();
		MAHO_LOG_ERROR("Asset.Image", "stb_image could not decode {} byte(s): {}", Bytes.size(),
			Reason != nullptr ? Reason : "unknown");
		return false;
	}
	if (Width <= 0 || Height <= 0)
	{
		stbi_image_free(Pixels);
		MAHO_LOG_ERROR("Asset.Image", "the decoded image reports a degenerate size");
		return false;
	}

	const std::size_t ByteCount =
		static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height) * 4u;

	FDecodedImage Image;
	Image.Width  = static_cast<std::uint32_t>(Width);
	Image.Height = static_cast<std::uint32_t>(Height);
	Image.Pixels.resize(ByteCount);
	std::memcpy(Image.Pixels.data(), Pixels, ByteCount);
	stbi_image_free(Pixels);

	OutImage = std::move(Image);
	return OutImage.IsValid();
}

bool EncodePngBytes(std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Rgba8,
	std::vector<std::byte>& OutPng)
{
	OutPng.clear();
	if (Width == 0 || Height == 0)
	{
		return false;
	}

	const std::size_t Expected = static_cast<std::size_t>(Width) * Height * 4u;
	if (Rgba8.size() != Expected || Expected > 0x7FFFFFFFu)
	{
		MAHO_LOG_ERROR("Asset.Image", "PNG encode rejected {}x{} with {} bytes (expected {})", Width,
			Height, Rgba8.size(), Expected);
		return false;
	}

	FPngWriteContext Context{ &OutPng };
	const int        Written = stbi_write_png_to_func(&AppendPngChunk, &Context,
		static_cast<int>(Width), static_cast<int>(Height), 4, Rgba8.data(),
		static_cast<int>(Width) * 4);
	if (Written == 0 || OutPng.empty())
	{
		OutPng.clear();
		MAHO_LOG_ERROR("Asset.Image", "stb_image_write produced no PNG for {}x{}", Width, Height);
		return false;
	}
	return true;
}

} // namespace Maho::Asset