/// @file
/// @brief The `.mvtex` on-disk format of a **streaming virtual texture** (SVT): a pure-value header, a
///        deterministic tile directory, the two functions that build and parse it, and — since
///        Wave 2 / W2-4 (VT-09 / VT-11) — the **format abstraction layer** plus the self-contained
///        **BC1 / BC5 / YCoCg-BC3 block codecs** a multi-layer compressed archive (`.mvtex v2`) is made
///        of.
///
/// Why a dedicated container instead of "just a big PNG": a virtual texture is NEVER loaded as a whole
/// image. The runtime opens the archive, reads the header, reads the tile directory, and from then on
/// every single page is exactly ONE `IVirtualFileSystem::ReadFileRange(path, FileOffset, ByteSize,
/// Bytes)` call — `KVTTileBytes` (73 984) bytes for an uncompressed v1 tile, `9 248` (BC1) /
/// `18 496` (BC5, YCoCg-BC3) bytes for a v2 one. That is the whole streaming contract, and it is only
/// possible because the format puts every tile at a fixed, self-describing byte offset.
///
/// ── Version 1 (legacy, byte-for-byte frozen) ─────────────────────────────────────────────────
///
/// @code
///   offset  size            field
///   0       4               magic 'M' 'V' 'T' 'X'
///   4       4               version (1)
///   8       4               VirtualWidth   (texels at mip 0, a multiple of PageSize)
///   12      4               VirtualHeight  (texels at mip 0, a multiple of PageSize)
///   16      4               PageSize       (KVTPageSize == 128)
///   20      4               Border         (KVTPageBorder == 4)
///   24      4               MipCount       (1 + floor(log2(max(PageCountX, PageCountY))))
///   28      4               TileCount      (sum of every mip's page count)
///   32      4               LayerCount     (1 in v1)
///   36      4               TileRecordBytes(KTileRecordBytes == 32)
///   40      4               HeaderBytes    (KHeaderBytes == 64)
///   44      4               reserved       (0)
///   48      8               PayloadBytes   (sum of every tile's ByteSize)
///   56      8               reserved       (0)
///   64      32 * TileCount  tile directory, in streaming order:
///                             0  u32 Mip
///                             4  u32 PageX
///                             8  u32 PageY
///                             12 u32 reserved (0)
///                             16 u64 FileOffset (absolute, inside this archive)
///                             24 u64 ByteSize   (always TileSizeWithBorder^2 * 4)
///   64 + 32*TileCount       payload: every tile's `136 x 136` RGBA8 block, in directory order
/// @endcode
///
/// ── Version 2 (multi-layer + block compression, VT-09 / VT-11) ───────────────────────────────
///
/// @code
///   offset  size            field
///   0       4               magic 'M' 'V' 'T' 'X'
///   4       4               version (2)
///   8       4               VirtualWidth
///   12      4               VirtualHeight
///   16      4               PageSize       (128)
///   20      4               Border         (4)
///   24      4               MipCount
///   28      4               TileCount      (records: PagesPerLayer * LayerCount)
///   32      4               LayerCount     (1..4: Albedo / Normal / ORM / Height)
///   36      4               TileRecordBytes(KTileRecordBytesV2 == 48)
///   40      4               HeaderBytes    (KHeaderBytesV2 == 128)
///   44      4               reserved       (0)
///   48      8               PayloadBytes   (sum of every record's ByteSize)
///   56      8               reserved       (0)
///   64      4 * 4           LayerCompression[4] (EVirtualTextureCompressionType, 0 beyond LayerCount)
///   80      4 * 4           LayerTileBytes[4]   (payload bytes of ONE tile of that layer; 0 beyond)
///   96      4 * 4           reserved           (0)
///   112     4 * 4           reserved           (0)
///   128     48 * TileCount  tile directory, in streaming order (layer major, then coarse-to-fine):
///                             0  u32 Mip
///                             4  u32 PageX
///                             8  u32 PageY
///                             12 u32 LayerIndex
///                             16 u64 FileOffset (absolute)
///                             24 u64 ByteSize   (LayerTileBytes[LayerIndex])
///                             32 u32 CompressionType (must equal LayerCompression[LayerIndex])
///                             36 u32 reserved (0)
///                             40 u64 reserved (0)
///   128 + 48*TileCount      payload: every record's block-compressed (or RGBA8) 136 x 136 tile
/// @endcode
///
/// The two header sizes differ ON PURPOSE: a v1 archive whose version word is tampered to `2` can never
/// be reinterpreted as a v2 archive (the `HeaderBytes == 64` field fails the v2 contract), so the
/// "a future / mismatched version is refused, never guessed at" property of the original parser is
/// preserved exactly.
///
/// @note The border is BAKED INTO the payload before compression: a tile is `136 x 136` and its outer
///       4 px ring repeats the edge texels (clamp) or the opposite edge (wrap). A sampler that maps the
///       inner `128 x 128` then never filters across a seam, which is what makes a pool of tiles look
///       like one continuous image. `136 == 34 * 4`, so block compression has NO partial block.
/// @note Everything here is header-only, allocation-light and `VFS`-agnostic: the builder writes into a
///       `std::vector<std::byte>` and the parser reads a `std::span`, so the exact same code cooks on a
///       build machine and streams in the runtime. The BC codecs are **self-contained integer math**:
///       zero third-party dependency, zero floating point in the encode/decode path that decides a byte.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief How ONE layer's tile payload is stored inside a `.mvtex v2` archive.
///
/// This is the format abstraction layer the pool consumes: a layer declares the encoding it was cooked
/// with, the archive stores exactly that, and the loader either hands the blocks straight to a BC-capable
/// RHI or decodes them to `R8G8B8A8_UNorm` for a device without block-compressed sampling. The enum lives
/// here (not in `IVirtualTexture.h`) so a CPU-only cook / unit test can use it with no RHI in sight.
enum class EVirtualTextureCompressionType : std::uint8_t
{
	/// @brief Uncompressed `R8G8B8A8` — the v1 payload, and the format every device can sample.
	Rgba8 = 0,

	/// @brief BC1 / DXT1: RGB565 endpoints + 4x4 2-bit indices, 8 bytes per block (**8:1** of RGBA8).
	Bc1 = 1,

	/// @brief BC5 / ATI2: two BC4 channels, 16 bytes per block (**4:1** of RGBA8) — Normal XY.
	Bc5 = 2,

	/// @brief YCoCg-in-BC3: a BC1 chroma block plus a BC4 luma block, 16 bytes per block (**4:1**).
	///
	/// Ported from UE 5.6 `Engine/Shaders/Private/VirtualTextureCommon.ush:932-940`
	/// (`VirtualTextureUnpackBaseColorYCoCg`): alpha carries luma, RG carry the two chroma channels and B
	/// carries the range scale. The decoder is the UE formula verbatim; the encoder is its exact inverse
	/// for chroma within `±127/255` (see `EncodeYCoCgBc3Block`), which is the domain UE's own packing can
	/// represent.
	YCoCgBc3 = 3,
};

/// @brief Stable textual name of a compression type (`"Rgba8"` / `"Bc1"` / `"Bc5"` / `"YCoCgBc3"`).
[[nodiscard]] constexpr const char* ToString(EVirtualTextureCompressionType Type) noexcept
{
	switch (Type)
	{
	case EVirtualTextureCompressionType::Rgba8:    return "Rgba8";
	case EVirtualTextureCompressionType::Bc1:      return "Bc1";
	case EVirtualTextureCompressionType::Bc5:      return "Bc5";
	case EVirtualTextureCompressionType::YCoCgBc3: return "YCoCgBc3";
	}
	return "Unknown";
}

} // namespace Maho

namespace Maho::VirtualTextureCodec
{

using Maho::EVirtualTextureCompressionType;
using Maho::ToString;

/// @brief `'M' | 'V' << 8 | 'T' << 16 | 'X' << 24` — the four bytes that identify a `.mvtex` archive.
inline constexpr std::uint32_t KMagic = 0x5854564Du;

/// @brief The legacy format version (the frozen, uncompressed, single-layer RGBA8 container).
inline constexpr std::uint32_t KVersionLegacy = 1;

/// @brief The format version this header implements and WRITES through `BuildVirtualTextureBytesV2`.
inline constexpr std::uint32_t KVersion = 2;

/// @brief Bytes of the fixed v1 file header.
inline constexpr std::uint32_t KHeaderBytes = 64;

/// @brief Bytes of the fixed v2 file header (layer table included).
inline constexpr std::uint32_t KHeaderBytesV2 = 128;

/// @brief Bytes of one v1 tile-directory record.
inline constexpr std::uint32_t KTileRecordBytes = 32;

/// @brief Bytes of one v2 tile-directory record (adds the layer + compression fields).
inline constexpr std::uint32_t KTileRecordBytesV2 = 48;

/// @brief How many layers a v2 archive may carry (`Albedo / Normal / ORM / Height`).
inline constexpr std::uint32_t KMaxLayersV2 = 4;

/// @brief Page size the format REQUIRES (`KVTPageSize`); a mismatch is a corrupt / foreign archive.
inline constexpr std::uint32_t KRequiredPageSize = 128;

/// @brief Border width the format REQUIRES (`KVTPageBorder`); a mismatch is a corrupt / foreign archive.
inline constexpr std::uint32_t KRequiredBorder = 4;

/// @brief Largest virtual edge the format accepts (16 384 texels == 128 pages).
inline constexpr std::uint32_t KMaxVirtualEdge = 16384;

/// @brief A sane ceiling on the v1 tile directory (16384^2 fully mipped is 21 845 tiles; this is 2x).
inline constexpr std::uint32_t KMaxTileCount = 65536;

/// @brief The v2 ceiling: `KMaxTileCount` times the four layers a v2 archive may hold.
inline constexpr std::uint32_t KMaxTileCountV2 = KMaxTileCount * KMaxLayersV2;

/// @brief Texels per physical tile edge (`PageSize + 2 * Border` == `136`).
inline constexpr std::uint32_t KRequiredTileEdge = KRequiredPageSize + 2u * KRequiredBorder;

/// @brief Bytes of ONE uncompressed v1 tile (`136 * 136 * 4` == 73 984).
inline constexpr std::uint64_t KRgbaTileBytes =
	static_cast<std::uint64_t>(KRequiredTileEdge) * KRequiredTileEdge * 4ull;

/// @brief Blocks per tile edge (`136 / 4 == 34`): a physical tile has NO partial block.
inline constexpr std::uint32_t KBlocksPerTileEdge = KRequiredTileEdge / 4u;

/// @brief Texels per block edge (BC1 / BC4 / BC5 all use `4 x 4`).
inline constexpr std::uint32_t KBlockEdge = 4;

/// @brief Bytes of one BC1 block (`RGB565 + RGB565 + 16 * 2` bits).
inline constexpr std::uint32_t KBc1BlockBytes = 8;

/// @brief Bytes of one BC4 / BC5 block (`2 + 16 * 3` bits per channel).
inline constexpr std::uint32_t KBc4BlockBytes = 8;

/// @brief Bytes of one BC5 block (two BC4 channels).
inline constexpr std::uint32_t KBc5BlockBytes = 16;

/// @brief Bytes of one BC3 block (a BC1 colour block plus a BC4 alpha block) — the YCoCg carrier.
inline constexpr std::uint32_t KBc3BlockBytes = 16;

static_assert(KRequiredTileEdge == 136u, "the physical tile edge is page + 2 border");
static_assert(KRequiredTileEdge % KBlockEdge == 0u,
	"a physical tile must be a whole number of 4x4 blocks, or a block codec would need padding");
static_assert(KBlocksPerTileEdge == 34u, "136 / 4 == 34 blocks per axis");

/// @brief How a tile's 4 px protective ring is filled.
enum class EVirtualTextureBorderMode : std::uint8_t
{
	/// @brief Repeat the outermost real texel of the edge (correct for a NON-tiling texture).
	Clamp = 0,

	/// @brief Repeat the opposite edge (correct for a texture that tiles across its own boundary).
	Wrap = 1,
};

/// @brief Bytes of ONE tile payload for a given compression type (all derived, never stored blindly).
[[nodiscard]] constexpr std::uint32_t GetTilePayloadBytes(
	EVirtualTextureCompressionType Compression) noexcept
{
	switch (Compression)
	{
	case EVirtualTextureCompressionType::Rgba8:
		return static_cast<std::uint32_t>(KRgbaTileBytes);
	case EVirtualTextureCompressionType::Bc1:
		return KBlocksPerTileEdge * KBlocksPerTileEdge * KBc1BlockBytes;
	case EVirtualTextureCompressionType::Bc5:
		return KBlocksPerTileEdge * KBlocksPerTileEdge * KBc5BlockBytes;
	case EVirtualTextureCompressionType::YCoCgBc3:
		return KBlocksPerTileEdge * KBlocksPerTileEdge * KBc3BlockBytes;
	}
	return 0u;
}

/// @brief `true` when this type is a block-compressed encoding (i.e. needs a decode before RGBA8 use).
[[nodiscard]] constexpr bool IsBlockCompressed(EVirtualTextureCompressionType Compression) noexcept
{
	return Compression != EVirtualTextureCompressionType::Rgba8;
}

/// @brief The uncompressed : stored ratio, in per-mille (the `.mvtex v2` size assertion).
///
/// `GetCompressionRatioPermille(Bc1)` == 8000 (8:1), `Bc5` / `YCoCgBc3` == 4000 (4:1),
/// `Rgba8` == 1000 (1:1). Derived from the real tile sizes, never hard-coded.
[[nodiscard]] constexpr std::uint32_t GetCompressionRatioPermille(
	EVirtualTextureCompressionType Compression) noexcept
{
	const std::uint32_t Payload = GetTilePayloadBytes(Compression);
	return (Payload == 0u) ? 0u
						   : static_cast<std::uint32_t>(KRgbaTileBytes * 1000ull / Payload);
}

static_assert(GetCompressionRatioPermille(EVirtualTextureCompressionType::Rgba8) == 1000u,
	"the uncompressed tile is the 1:1 reference");
static_assert(GetCompressionRatioPermille(EVirtualTextureCompressionType::Bc1) == 8000u,
	"BC1 must store one eighth of the RGBA8 tile bytes");
static_assert(GetCompressionRatioPermille(EVirtualTextureCompressionType::Bc5) == 4000u,
	"BC5 must store one quarter of the RGBA8 tile bytes -- the `>= 4x` disk assertion");
static_assert(GetCompressionRatioPermille(EVirtualTextureCompressionType::YCoCgBc3) == 4000u,
	"YCoCg-in-BC3 must store one quarter of the RGBA8 tile bytes");

/// @brief One page of one mip of one layer, and exactly where its payload lives.
struct FVirtualTextureTile
{
	std::uint32_t Mip        = 0;
	std::uint32_t PageX      = 0;
	std::uint32_t PageY      = 0;

	/// @brief Which atlas layer this payload feeds (`0` for every record of a v1 archive).
	std::uint32_t LayerIndex = 0;

	/// @brief Absolute byte offset of the payload inside the archive.
	std::uint64_t FileOffset = 0;

	/// @brief Payload size (`GetTilePayloadBytes(Compression)`; `73 984` for v1).
	std::uint64_t ByteSize   = 0;

	/// @brief How the payload is encoded (`Rgba8` for v1; per-layer for v2).
	EVirtualTextureCompressionType Compression = EVirtualTextureCompressionType::Rgba8;
};

/// @brief A parsed `.mvtex` header plus its tile directory.
struct FVirtualTextureFileHeader
{
	std::uint32_t Version      = 0;
	std::uint32_t VirtualWidth = 0;
	std::uint32_t VirtualHeight = 0;
	std::uint32_t PageSize     = 0;
	std::uint32_t Border       = 0;
	std::uint32_t MipCount     = 0;
	std::uint32_t TileCount    = 0;
	std::uint32_t LayerCount   = 0;

	/// @brief Page count of mip 0 on each axis (`VirtualWidth / PageSize`, ...).
	std::uint32_t PageCountX = 0;
	std::uint32_t PageCountY = 0;

	/// @brief Total payload bytes the directory accounts for.
	std::uint64_t PayloadBytes = 0;

	/// @brief Page slots of ONE layer (`ComputeTileCount`), i.e. the count before `LayerCount` is applied.
	std::uint32_t PagesPerLayer = 0;

	/// @brief Per-layer encoding (v2; `Rgba8` for v1 and for every unused layer slot).
	std::array<EVirtualTextureCompressionType, KMaxLayersV2> LayerCompression{};

	/// @brief Per-layer payload bytes of ONE tile (v2; `0` beyond `LayerCount`).
	std::array<std::uint32_t, KMaxLayersV2> LayerTileBytes{};

	/// @brief The tile directory, in streaming order (ascending `FileOffset`).
	std::vector<FVirtualTextureTile> Tiles;

	[[nodiscard]] bool IsCompressed() const noexcept
	{
		for (std::uint32_t Layer = 0; Layer < LayerCount && Layer < KMaxLayersV2; ++Layer)
		{
			if (IsBlockCompressed(LayerCompression[Layer]))
			{
				return true;
			}
		}
		return false;
	}
};

/// @brief Fills `OutInterior` with one page's `PageSize x PageSize` RGBA8 interior (NO border).
///
/// The codec owns the border: it expands the interior to `136 x 136` itself, so a generator can never
/// disagree with the sampler about the layout, and a cook cannot forget the ring.
/// @param OutInterior Exactly `PageSize * PageSize * 4` bytes (the codec sizes it before calling).
/// @return `false` to abort the build (the output image is then left empty).
using FVirtualTexturePageGenerator =
	std::function<bool(std::uint32_t Mip, std::uint32_t PageX, std::uint32_t PageY,
		std::span<std::uint8_t> OutInteriorRgba8)>;

/// @brief The multi-layer generator a v2 cook implements (one call per page PER LAYER).
using FVirtualTexturePageGeneratorV2 = std::function<bool(std::uint32_t Mip, std::uint32_t PageX,
	std::uint32_t PageY, std::uint32_t LayerIndex, std::span<std::uint8_t> OutInteriorRgba8)>;

/// @brief Everything a v2 cook declares about the archive it is about to build.
struct FVirtualTextureBuildDescV2
{
	std::uint32_t VirtualWidth  = 0;
	std::uint32_t VirtualHeight = 0;

	/// @brief `1..KMaxLayersV2` (`Albedo`, `Normal`, `ORM`, `Height`).
	std::uint32_t LayerCount = 1;

	/// @brief Per-layer storage encoding; the slot beyond `LayerCount` is ignored.
	std::array<EVirtualTextureCompressionType, KMaxLayersV2> LayerCompression{
		EVirtualTextureCompressionType::Rgba8, EVirtualTextureCompressionType::Rgba8,
		EVirtualTextureCompressionType::Rgba8, EVirtualTextureCompressionType::Rgba8 };

	/// @brief Clamp for a standalone texture, wrap for a self-tiling one.
	EVirtualTextureBorderMode BorderMode = EVirtualTextureBorderMode::Clamp;
};

// ── Little-endian primitives (explicit, so the archive is byte-identical on any build host) ──

[[nodiscard]] inline std::uint32_t ReadU32(const std::byte* Bytes, std::size_t Offset) noexcept
{
	return static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(Bytes[Offset]))
		| (static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(Bytes[Offset + 1u])) << 8u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(Bytes[Offset + 2u])) << 16u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint32_t>(Bytes[Offset + 3u])) << 24u);
}

[[nodiscard]] inline std::uint64_t ReadU64(const std::byte* Bytes, std::size_t Offset) noexcept
{
	const std::uint64_t Low  = ReadU32(Bytes, Offset);
	const std::uint64_t High = ReadU32(Bytes, Offset + 4u);
	return Low | (High << 32u);
}

inline void WriteU32(std::vector<std::byte>& Bytes, std::size_t Offset, std::uint32_t Value)
{
	Bytes[Offset + 0u] = static_cast<std::byte>(Value & 0xFFu);
	Bytes[Offset + 1u] = static_cast<std::byte>((Value >> 8u) & 0xFFu);
	Bytes[Offset + 2u] = static_cast<std::byte>((Value >> 16u) & 0xFFu);
	Bytes[Offset + 3u] = static_cast<std::byte>((Value >> 24u) & 0xFFu);
}

inline void WriteU64(std::vector<std::byte>& Bytes, std::size_t Offset, std::uint64_t Value)
{
	WriteU32(Bytes, Offset, static_cast<std::uint32_t>(Value & 0xFFFFFFFFull));
	WriteU32(Bytes, Offset + 4u, static_cast<std::uint32_t>(Value >> 32u));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// 1) The self-contained block codecs (zero third-party dependency, deterministic integer math)
// ══════════════════════════════════════════════════════════════════════════════════════════════
//
// WHY HAND-ROLLED BC: the Wave 2 red line forbids a third-party BC encoder, and the RHI exposes no BC
// format (`ERHIFormat` has no BC1/BC5 today), so the cook side has to be pure integer C++ that produces
// bytes identical on every host and the load side has to be able to reproduce texels exactly. Everything
// below is:
//   - **integer only** (no float in any encode path that selects a stored byte),
//   - **branch-light** (a nearest-palette search over 4 / 8 candidates),
//   - **deterministic** (identical inputs => identical bytes, on any compiler), and
//   - **its own inverse within the format's documented quantisation** (`EncodeX` then `DecodeX` is
//     asserted block-by-block by the codec's own `ValidateBlockCodecs`).

/// @brief `V8 * 31 / 255` rounded to nearest (the RGB565 red/blue quantiser).
[[nodiscard]] constexpr std::uint32_t QuantizeTo5(std::uint32_t Value8) noexcept
{
	return (Value8 * 31u + 127u) / 255u;
}

/// @brief `V8 * 63 / 255` rounded to nearest (the RGB565 green quantiser).
[[nodiscard]] constexpr std::uint32_t QuantizeTo6(std::uint32_t Value8) noexcept
{
	return (Value8 * 63u + 127u) / 255u;
}

/// @brief 5-bit -> 8-bit expansion by bit replication (exactly what the hardware does).
[[nodiscard]] constexpr std::uint32_t Expand5(std::uint32_t Value5) noexcept
{
	return (Value5 << 3u) | (Value5 >> 2u);
}

/// @brief 6-bit -> 8-bit expansion by bit replication.
[[nodiscard]] constexpr std::uint32_t Expand6(std::uint32_t Value6) noexcept
{
	return (Value6 << 2u) | (Value6 >> 4u);
}

/// @brief Packs an RGB565 endpoint from three 8-bit channels.
[[nodiscard]] constexpr std::uint16_t PackRgb565(std::uint32_t R8, std::uint32_t G8,
	std::uint32_t B8) noexcept
{
	return static_cast<std::uint16_t>((QuantizeTo5(R8) << 11u) | (QuantizeTo6(G8) << 5u)
		| QuantizeTo5(B8));
}

/// @brief Unpacks an RGB565 endpoint into three 8-bit channels.
inline void UnpackRgb565(std::uint16_t Packed, std::uint32_t& OutR, std::uint32_t& OutG,
	std::uint32_t& OutB) noexcept
{
	OutR = Expand5((static_cast<std::uint32_t>(Packed) >> 11u) & 0x1Fu);
	OutG = Expand6((static_cast<std::uint32_t>(Packed) >> 5u) & 0x3Fu);
	OutB = Expand5(static_cast<std::uint32_t>(Packed) & 0x1Fu);
}

/// @brief Squared distance between two 8-bit RGB triples (the nearest-palette metric).
[[nodiscard]] constexpr std::uint32_t RgbDistanceSquared(const std::uint32_t* Lhs,
	const std::uint32_t* Rhs) noexcept
{
	const std::uint32_t Dr = (Lhs[0] > Rhs[0]) ? (Lhs[0] - Rhs[0]) : (Rhs[0] - Lhs[0]);
	const std::uint32_t Dg = (Lhs[1] > Rhs[1]) ? (Lhs[1] - Rhs[1]) : (Rhs[1] - Lhs[1]);
	const std::uint32_t Db = (Lhs[2] > Rhs[2]) ? (Lhs[2] - Rhs[2]) : (Rhs[2] - Lhs[2]);
	return Dr * Dr + Dg * Dg + Db * Db;
}

/// @brief Encodes ONE `4 x 4` RGBA8 block into 8 bytes of BC1 (RGB565 endpoints + 2-bit indices).
///
/// The block is encoded in **four-colour mode** (`C0 > C1`), so alpha is implicitly opaque — the correct
/// choice for an albedo / ORM layer, and the reason a BC1 layer needs no alpha plane. Endpoints are the
/// block's per-channel min / max, ordered by their PACKED value (never by "max first"), which is what
/// makes the mode selection a pure integer decision.
/// @param Rgba4x4 64 bytes: 16 texels, row major, `RGBA8`.
/// @param OutBlock8 Exactly 8 bytes.
inline void EncodeBc1Block(const std::uint8_t* Rgba4x4, std::uint8_t* OutBlock8) noexcept
{
	std::uint32_t MinR = 255u;
	std::uint32_t MinG = 255u;
	std::uint32_t MinB = 255u;
	std::uint32_t MaxR = 0u;
	std::uint32_t MaxG = 0u;
	std::uint32_t MaxB = 0u;
	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		const std::uint32_t R = Rgba4x4[Texel * 4u + 0u];
		const std::uint32_t G = Rgba4x4[Texel * 4u + 1u];
		const std::uint32_t B = Rgba4x4[Texel * 4u + 2u];
		MinR = (std::min)(MinR, R);
		MinG = (std::min)(MinG, G);
		MinB = (std::min)(MinB, B);
		MaxR = (std::max)(MaxR, R);
		MaxG = (std::max)(MaxG, G);
		MaxB = (std::max)(MaxB, B);
	}

	const std::uint16_t High = PackRgb565(MaxR, MaxG, MaxB);
	const std::uint16_t Low  = PackRgb565(MinR, MinG, MinB);
	// Four-colour mode requires `C0 > C1`; ordering by the PACKED value (not by "max first") keeps the
	// decision exact even when quantisation collapses two channels onto the same code.
	const std::uint16_t C0 = (High > Low) ? High : Low;
	const std::uint16_t C1 = (High > Low) ? Low : High;

	std::uint32_t Palette[4][3] = {};
	UnpackRgb565(C0, Palette[0][0], Palette[0][1], Palette[0][2]);
	UnpackRgb565(C1, Palette[1][0], Palette[1][1], Palette[1][2]);
	for (std::uint32_t Channel = 0; Channel < 3u; ++Channel)
	{
		Palette[2][Channel] = (2u * Palette[0][Channel] + Palette[1][Channel] + 1u) / 3u;
		Palette[3][Channel] = (Palette[0][Channel] + 2u * Palette[1][Channel] + 1u) / 3u;
	}

	std::uint32_t Indices = 0u;
	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		const std::uint32_t TexelColor[3] = { Rgba4x4[Texel * 4u + 0u], Rgba4x4[Texel * 4u + 1u],
			Rgba4x4[Texel * 4u + 2u] };
		std::uint32_t BestIndex    = 0u;
		std::uint32_t BestDistance = RgbDistanceSquared(TexelColor, Palette[0]);
		for (std::uint32_t Candidate = 1u; Candidate < 4u; ++Candidate)
		{
			const std::uint32_t Distance = RgbDistanceSquared(TexelColor, Palette[Candidate]);
			if (Distance < BestDistance)
			{
				BestDistance = Distance;
				BestIndex    = Candidate;
			}
		}
		Indices |= (BestIndex & 0x3u) << (2u * Texel);
	}

	OutBlock8[0] = static_cast<std::uint8_t>(C0 & 0xFFu);
	OutBlock8[1] = static_cast<std::uint8_t>(C0 >> 8u);
	OutBlock8[2] = static_cast<std::uint8_t>(C1 & 0xFFu);
	OutBlock8[3] = static_cast<std::uint8_t>(C1 >> 8u);
	OutBlock8[4] = static_cast<std::uint8_t>(Indices & 0xFFu);
	OutBlock8[5] = static_cast<std::uint8_t>((Indices >> 8u) & 0xFFu);
	OutBlock8[6] = static_cast<std::uint8_t>((Indices >> 16u) & 0xFFu);
	OutBlock8[7] = static_cast<std::uint8_t>((Indices >> 24u) & 0xFFu);
}

/// @brief Decodes ONE 8-byte BC1 block into 16 RGBA8 texels (the CPU-side validator).
///
/// Implements the hardware rule exactly: `C0 > C1` is the opaque four-colour mode; `C0 <= C1` is the
/// three-colour mode plus a transparent index, and `bForceOpaque` decides whether that index decodes to
/// opaque black (what a BC1 albedo layer needs, since it never authored transparency).
/// @param InBlock8 Exactly 8 bytes.
/// @param OutRgba4x4 64 bytes.
inline void DecodeBc1Block(const std::uint8_t* InBlock8, std::uint8_t* OutRgba4x4,
	bool bForceOpaque = true) noexcept
{
	const std::uint16_t C0 = static_cast<std::uint16_t>(InBlock8[0] | (InBlock8[1] << 8u));
	const std::uint16_t C1 = static_cast<std::uint16_t>(InBlock8[2] | (InBlock8[3] << 8u));
	const std::uint32_t Indices = static_cast<std::uint32_t>(InBlock8[4])
		| (static_cast<std::uint32_t>(InBlock8[5]) << 8u)
		| (static_cast<std::uint32_t>(InBlock8[6]) << 16u)
		| (static_cast<std::uint32_t>(InBlock8[7]) << 24u);

	std::uint32_t Palette[4][4] = {};
	UnpackRgb565(C0, Palette[0][0], Palette[0][1], Palette[0][2]);
	UnpackRgb565(C1, Palette[1][0], Palette[1][1], Palette[1][2]);
	Palette[0][3] = 255u;
	Palette[1][3] = 255u;
	if (C0 > C1)
	{
		for (std::uint32_t Channel = 0; Channel < 3u; ++Channel)
		{
			Palette[2][Channel] = (2u * Palette[0][Channel] + Palette[1][Channel] + 1u) / 3u;
			Palette[3][Channel] = (Palette[0][Channel] + 2u * Palette[1][Channel] + 1u) / 3u;
			Palette[2][3] = 255u;
			Palette[3][3] = 255u;
		}
	}
	else
	{
		for (std::uint32_t Channel = 0; Channel < 3u; ++Channel)
		{
			Palette[2][Channel] = (Palette[0][Channel] + Palette[1][Channel] + 1u) / 2u;
		}
		Palette[2][3] = 255u;
		Palette[3][0] = 0u;
		Palette[3][1] = 0u;
		Palette[3][2] = 0u;
		Palette[3][3] = bForceOpaque ? 255u : 0u;
	}

	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		const std::uint32_t Index = (Indices >> (2u * Texel)) & 0x3u;
		for (std::uint32_t Channel = 0; Channel < 4u; ++Channel)
		{
			OutRgba4x4[Texel * 4u + Channel] = static_cast<std::uint8_t>(Palette[Index][Channel]);
		}
	}
}

/// @brief Encodes ONE `4 x 4` block of a SINGLE 8-bit channel into 8 bytes of BC4.
///
/// The eight-value mode (`A0 > A1`) is used whenever the block is not flat; a flat block degenerates to
/// `A0 = value, A1 = value - 1` (still eight-value mode), so index 0 is always EXACT — a flat block
/// round-trips losslessly, which is what makes a constant-colour page assertable to ±0 LSB.
/// @param Values16 16 bytes, row major.
/// @param OutBlock8 Exactly 8 bytes.
inline void EncodeBc4ChannelBlock(const std::uint8_t* Values16, std::uint8_t* OutBlock8) noexcept
{
	std::uint32_t MinValue = 255u;
	std::uint32_t MaxValue = 0u;
	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		const std::uint32_t Value = Values16[Texel];
		MinValue = (std::min)(MinValue, Value);
		MaxValue = (std::max)(MaxValue, Value);
	}

	std::uint32_t A0 = MaxValue;
	std::uint32_t A1 = MinValue;
	if (A0 == A1)
	{
		// Flat block: keep the eight-value mode by stepping the second endpoint down. Index 0 then
		// reproduces `A0` exactly instead of landing in the six-value mode.
		A1 = (A0 > 0u) ? (A0 - 1u) : 0u;
	}

	std::uint32_t Palette[8] = {};
	Palette[0] = A0;
	Palette[1] = A1;
	if (A0 > A1)
	{
		for (std::uint32_t Step = 1u; Step <= 6u; ++Step)
		{
			Palette[1u + Step] = ((7u - Step) * A0 + Step * A1 + 3u) / 7u;
		}
	}
	else
	{
		// `A0 <= A1`: the six-value palette (only reachable for the `A0 == A1 == 0` flat case).
		for (std::uint32_t Step = 1u; Step <= 4u; ++Step)
		{
			Palette[1u + Step] = ((5u - Step) * A0 + Step * A1 + 2u) / 5u;
		}
		Palette[6] = 0u;
		Palette[7] = 255u;
	}

	std::uint64_t Bits = 0u;
	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		const std::uint32_t Value = Values16[Texel];
		std::uint32_t BestIndex    = 0u;
		std::uint32_t BestDistance = 256u;
		for (std::uint32_t Candidate = 0; Candidate < 8u; ++Candidate)
		{
			const std::uint32_t Delta = (Value > Palette[Candidate]) ? (Value - Palette[Candidate])
																	: (Palette[Candidate] - Value);
			if (Delta < BestDistance)
			{
				BestDistance = Delta;
				BestIndex    = Candidate;
			}
		}
		Bits |= static_cast<std::uint64_t>(BestIndex & 0x7u) << (3u * Texel);
	}

	OutBlock8[0] = static_cast<std::uint8_t>(A0 & 0xFFu);
	OutBlock8[1] = static_cast<std::uint8_t>(A1 & 0xFFu);
	for (std::uint32_t Byte = 0; Byte < 6u; ++Byte)
	{
		OutBlock8[2u + Byte] = static_cast<std::uint8_t>((Bits >> (8u * Byte)) & 0xFFu);
	}
}

/// @brief Decodes ONE 8-byte BC4 block into 16 single-channel values.
inline void DecodeBc4ChannelBlock(const std::uint8_t* InBlock8, std::uint8_t* OutValues16) noexcept
{
	const std::uint32_t A0 = InBlock8[0];
	const std::uint32_t A1 = InBlock8[1];
	std::uint64_t       Bits = 0u;
	for (std::uint32_t Byte = 0; Byte < 6u; ++Byte)
	{
		Bits |= static_cast<std::uint64_t>(InBlock8[2u + Byte]) << (8u * Byte);
	}

	std::uint32_t Palette[8] = {};
	Palette[0] = A0;
	Palette[1] = A1;
	if (A0 > A1)
	{
		for (std::uint32_t Step = 1u; Step <= 6u; ++Step)
		{
			Palette[1u + Step] = ((7u - Step) * A0 + Step * A1 + 3u) / 7u;
		}
	}
	else
	{
		for (std::uint32_t Step = 1u; Step <= 4u; ++Step)
		{
			Palette[1u + Step] = ((5u - Step) * A0 + Step * A1 + 2u) / 5u;
		}
		Palette[6] = 0u;
		Palette[7] = 255u;
	}

	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		const std::uint32_t Index = static_cast<std::uint32_t>((Bits >> (3u * Texel)) & 0x7u);
		OutValues16[Texel] = static_cast<std::uint8_t>(Palette[Index]);
	}
}

/// @brief Encodes ONE `4 x 4` RGBA8 block into 16 bytes of BC5 (red + green channels, two BC4 halves).
///
/// BC5 is the canonical Normal-XY carrier: the encoder stores the block's R and G channels verbatim in
/// the two BC4 planes, and `DecodeBc5Block(..., bReconstructNormal = true)` rebuilds Z on the CPU with the
/// same formula the shader uses (`VirtualTextureUnpackNormalBC5`).
inline void EncodeBc5Block(const std::uint8_t* Rgba4x4, std::uint8_t* OutBlock16) noexcept
{
	std::uint8_t Red[16]   = {};
	std::uint8_t Green[16] = {};
	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		Red[Texel]   = Rgba4x4[Texel * 4u + 0u];
		Green[Texel] = Rgba4x4[Texel * 4u + 1u];
	}
	EncodeBc4ChannelBlock(Red, OutBlock16);
	EncodeBc4ChannelBlock(Green, OutBlock16 + KBc4BlockBytes);
}

/// @brief Decodes ONE 16-byte BC5 block into 16 RGBA8 texels.
///
/// @param bReconstructNormal `true` produces the UNPACKED normal in RGB (what the physical Normal atlas
///        needs); `false` reproduces the raw R/G channels in R/G with `B = 0, A = 255` (what a
///        data-preserving validator needs).
inline void DecodeBc5Block(const std::uint8_t* InBlock16, std::uint8_t* OutRgba4x4,
	bool bReconstructNormal = true) noexcept
{
	std::uint8_t Red[16]   = {};
	std::uint8_t Green[16] = {};
	DecodeBc4ChannelBlock(InBlock16, Red);
	DecodeBc4ChannelBlock(InBlock16 + KBc4BlockBytes, Green);

	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		if (!bReconstructNormal)
		{
			OutRgba4x4[Texel * 4u + 0u] = Red[Texel];
			OutRgba4x4[Texel * 4u + 1u] = Green[Texel];
			OutRgba4x4[Texel * 4u + 2u] = 0u;
			OutRgba4x4[Texel * 4u + 3u] = 255u;
			continue;
		}
		// Ported from UE 5.6 `VirtualTextureCommon.ush:963-967` (`VirtualTextureUnpackNormalBC5`) plus
		// `:943-949` (`VirtualTextureUnpackNormal`): `xy = packed * (255/127) - 1`, `z = sqrt(1 - xy*xy)`.
		// Integer/float hybrid on purpose: the two stored channels are exact 8-bit values, and only the
		// reconstruction uses the UE constant `255/127`.
		const std::uint32_t TexelX = static_cast<std::uint32_t>(Red[Texel]);
		const std::uint32_t TexelY = static_cast<std::uint32_t>(Green[Texel]);
		// `round((packed * 255 / 127) - 1)` mapped back into `0..255` for storage: `(packed * 2) - 255`.
		const std::int32_t Nx = static_cast<std::int32_t>(TexelX * 2u) - 255;
		const std::int32_t Ny = static_cast<std::int32_t>(TexelY * 2u) - 255;
		const std::int32_t NxClamped = (std::max)(-255, (std::min)(255, Nx));
		const std::int32_t NyClamped = (std::max)(-255, (std::min)(255, Ny));
		// z^2 = 255^2 - x^2 - y^2 in the same 8-bit-scaled space; an INTEGER square root (8-step binary
		// search over 0..255) keeps this deterministic with no libm rounding difference across hosts.
		const std::int32_t Remaining =
			255 * 255 - NxClamped * NxClamped - NyClamped * NyClamped;
		std::int32_t Nz = 0;
		if (Remaining > 0)
		{
			std::int32_t Low  = 0;
			std::int32_t High = 255;
			while (Low < High)
			{
				const std::int32_t Middle = (Low + High + 1) / 2;
				if (Middle * Middle <= Remaining)
				{
					Low = Middle;
				}
				else
				{
					High = Middle - 1;
				}
			}
			Nz = Low;
		}
		OutRgba4x4[Texel * 4u + 0u] = static_cast<std::uint8_t>((NxClamped + 255) / 2);
		OutRgba4x4[Texel * 4u + 1u] = static_cast<std::uint8_t>((NyClamped + 255) / 2);
		OutRgba4x4[Texel * 4u + 2u] = static_cast<std::uint8_t>(Nz);
		OutRgba4x4[Texel * 4u + 3u] = 255u;
	}
}

/// @brief Encodes ONE `4 x 4` RGBA8 block into 16 bytes of YCoCg-in-BC3.
///
/// The transform is the exact inverse of UE 5.6 `VirtualTextureUnpackBaseColorYCoCg`
/// (`VirtualTextureCommon.ush:932-940`) inside the chroma domain that formula can represent
/// (`|Co|, |Cg| <= 127/255`), which is where a base-colour layer lives:
///   `Y = (R + 2G + B) / 4`, `Co = R - B`, `Cg = G - (R + B) / 2`,
///   stored as `a = Y`, `r = 128/255 + Co`, `g = 128/255 + Cg`, `b = 0` (range scale == 1).
/// Alpha goes in BC4, RG in BC1's endpoint pair, `B == 0` so the decoder's `Scale` is exactly `1`.
inline void EncodeYCoCgBc3Block(const std::uint8_t* Rgba4x4, std::uint8_t* OutBlock16) noexcept
{
	std::uint8_t ChromaBlock[64] = {};
	std::uint8_t Luma[16]        = {};
	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		const std::uint32_t R = Rgba4x4[Texel * 4u + 0u];
		const std::uint32_t G = Rgba4x4[Texel * 4u + 1u];
		const std::uint32_t B = Rgba4x4[Texel * 4u + 2u];
		// Y in 0..255 with the 1/4-1/2-1/4 kernel, Co / Cg centred on 128 (== 128/255).
		const std::uint32_t LumaY = (R + 2u * G + B + 2u) / 4u;
		const std::int32_t  Co    = static_cast<std::int32_t>(R) - static_cast<std::int32_t>(B);
		const std::int32_t  Cg    = static_cast<std::int32_t>(G)
			- (static_cast<std::int32_t>(R) + static_cast<std::int32_t>(B)) / 2;
		// Clamp into the representable chroma window (`127/255` either side of neutral, exactly the range
		// the 8-bit endpoint offset can carry).
		const std::int32_t CoClamped = (std::max)(-127, (std::min)(127, Co));
		const std::int32_t CgClamped = (std::max)(-127, (std::min)(127, Cg));
		ChromaBlock[Texel * 4u + 0u] = static_cast<std::uint8_t>(128 + CoClamped);
		ChromaBlock[Texel * 4u + 1u] = static_cast<std::uint8_t>(128 + CgClamped);
		ChromaBlock[Texel * 4u + 2u] = 0u;
		ChromaBlock[Texel * 4u + 3u] = 255u;
		Luma[Texel] = static_cast<std::uint8_t>(LumaY);
	}
	EncodeBc1Block(ChromaBlock, OutBlock16);
	EncodeBc4ChannelBlock(Luma, OutBlock16 + KBc1BlockBytes);
}

/// @brief Decodes ONE 16-byte YCoCg-in-BC3 block into 16 RGBA8 texels.
inline void DecodeYCoCgBc3Block(const std::uint8_t* InBlock16, std::uint8_t* OutRgba4x4) noexcept
{
	std::uint8_t Chroma[64] = {};
	std::uint8_t Luma[16]   = {};
	DecodeBc1Block(InBlock16, Chroma, true);
	DecodeBc4ChannelBlock(InBlock16 + KBc1BlockBytes, Luma);
	for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
	{
		const float Y  = static_cast<float>(Luma[Texel]) / 255.0f;
		const float R  = static_cast<float>(Chroma[Texel * 4u + 0u]) / 255.0f;
		const float G  = static_cast<float>(Chroma[Texel * 4u + 1u]) / 255.0f;
		const float B  = static_cast<float>(Chroma[Texel * 4u + 2u]) / 255.0f;
		// UE 5.6 `VirtualTextureUnpackBaseColorYCoCg`, verbatim:
		//   Scale = 1 / ((255/8) * b + 1); Co = (r - 128/255) * Scale; Cg = (g - 128/255) * Scale;
		// The inverse of the ENCODER's definitions (`Co = R - B`, `Cg = G - (R + B) / 2`,
		// `Y = (R + 2G + B) / 4`) carries HALF the chroma on every channel:
		//   t = Y - Cg / 2;  G = t + Cg;  R = t + Co / 2;  B = t - Co / 2
		// which is `(Y + Co/2 - Cg/2, Y + Cg/2, Y - Co/2 - Cg/2)`. Using the full chroma (the previous
		// form) doubled every colour difference -- a solid (96, 160, 32) came back ~47 LSB off.
		const float Scale  = 1.0f / ((255.0f / 8.0f) * B + 1.0f);
		const float Co     = (R - 128.0f / 255.0f) * Scale;
		const float Cg     = (G - 128.0f / 255.0f) * Scale;
		const float HalfCo = Co * 0.5f;
		const float HalfCg = Cg * 0.5f;
		const auto  Store = [](float Value) -> std::uint8_t
		{
			const float Scaled = (std::max)(0.0f, (std::min)(1.0f, Value)) * 255.0f;
			return static_cast<std::uint8_t>(Scaled + 0.5f);
		};
		OutRgba4x4[Texel * 4u + 0u] = Store(Y + HalfCo - HalfCg);
		OutRgba4x4[Texel * 4u + 1u] = Store(Y + HalfCg);
		OutRgba4x4[Texel * 4u + 2u] = Store(Y - HalfCo - HalfCg);
		OutRgba4x4[Texel * 4u + 3u] = 255u;
	}
}

/// @brief Compresses ONE `136 x 136` RGBA8 tile into its block-compressed payload.
/// @param Compression `Rgba8` performs a plain copy (so a caller can use ONE path for every type).
/// @param RgbaTile    Exactly `KRgbaTileBytes` (73 984) bytes.
/// @param OutPayload  Exactly `GetTilePayloadBytes(Compression)` bytes.
/// @return `false` on a size mismatch (never a silent partial block).
[[nodiscard]] inline bool EncodeTilePayload(EVirtualTextureCompressionType Compression,
	std::span<const std::uint8_t> RgbaTile, std::span<std::uint8_t> OutPayload) noexcept
{
	if (RgbaTile.size() != static_cast<std::size_t>(KRgbaTileBytes)
		|| OutPayload.size() != static_cast<std::size_t>(GetTilePayloadBytes(Compression)))
	{
		return false;
	}
	if (Compression == EVirtualTextureCompressionType::Rgba8)
	{
		std::copy(RgbaTile.begin(), RgbaTile.end(), OutPayload.begin());
		return true;
	}

	const std::uint32_t TileRowBytes = KRequiredTileEdge * 4u;
	std::size_t         WriteOffset  = 0;
	std::uint8_t        Block[64]    = {};
	for (std::uint32_t BlockY = 0; BlockY < KBlocksPerTileEdge; ++BlockY)
	{
		for (std::uint32_t BlockX = 0; BlockX < KBlocksPerTileEdge; ++BlockX)
		{
			for (std::uint32_t Row = 0; Row < KBlockEdge; ++Row)
			{
				const std::uint32_t SourceY = BlockY * KBlockEdge + Row;
				const std::uint32_t SourceX = BlockX * KBlockEdge;
				std::copy_n(RgbaTile.data() + static_cast<std::size_t>(SourceY) * TileRowBytes
						+ static_cast<std::size_t>(SourceX) * 4u,
					static_cast<std::size_t>(KBlockEdge) * 4u, Block + Row * 16u);
			}
			switch (Compression)
			{
			case EVirtualTextureCompressionType::Bc1:
				EncodeBc1Block(Block, OutPayload.data() + WriteOffset);
				WriteOffset += KBc1BlockBytes;
				break;
			case EVirtualTextureCompressionType::Bc5:
				EncodeBc5Block(Block, OutPayload.data() + WriteOffset);
				WriteOffset += KBc5BlockBytes;
				break;
			case EVirtualTextureCompressionType::YCoCgBc3:
				EncodeYCoCgBc3Block(Block, OutPayload.data() + WriteOffset);
				WriteOffset += KBc3BlockBytes;
				break;
			case EVirtualTextureCompressionType::Rgba8:
			default:
				return false;
			}
		}
	}
	return WriteOffset == OutPayload.size();
}

/// @brief Decompresses ONE tile payload back into a `136 x 136` RGBA8 tile (the load / fallback path).
///
/// This is what makes "no BC on this device" a *format* decision and not a functional one: the pool
/// decodes here and uploads RGBA8, so a `.mvtex v2` archive samples identically on every device.
[[nodiscard]] inline bool DecodeTilePayload(EVirtualTextureCompressionType Compression,
	std::span<const std::uint8_t> Payload, std::span<std::uint8_t> OutRgbaTile) noexcept
{
	if (OutRgbaTile.size() != static_cast<std::size_t>(KRgbaTileBytes)
		|| Payload.size() != static_cast<std::size_t>(GetTilePayloadBytes(Compression)))
	{
		return false;
	}
	if (Compression == EVirtualTextureCompressionType::Rgba8)
	{
		std::copy(Payload.begin(), Payload.end(), OutRgbaTile.begin());
		return true;
	}

	const std::uint32_t TileRowBytes = KRequiredTileEdge * 4u;
	std::size_t         ReadOffset   = 0;
	std::uint8_t        Block[64]    = {};
	for (std::uint32_t BlockY = 0; BlockY < KBlocksPerTileEdge; ++BlockY)
	{
		for (std::uint32_t BlockX = 0; BlockX < KBlocksPerTileEdge; ++BlockX)
		{
			switch (Compression)
			{
			case EVirtualTextureCompressionType::Bc1:
				DecodeBc1Block(Payload.data() + ReadOffset, Block, true);
				ReadOffset += KBc1BlockBytes;
				break;
			case EVirtualTextureCompressionType::Bc5:
				DecodeBc5Block(Payload.data() + ReadOffset, Block, true);
				ReadOffset += KBc5BlockBytes;
				break;
			case EVirtualTextureCompressionType::YCoCgBc3:
				DecodeYCoCgBc3Block(Payload.data() + ReadOffset, Block);
				ReadOffset += KBc3BlockBytes;
				break;
			case EVirtualTextureCompressionType::Rgba8:
			default:
				return false;
			}
			for (std::uint32_t Row = 0; Row < KBlockEdge; ++Row)
			{
				const std::uint32_t DestinationY = BlockY * KBlockEdge + Row;
				const std::uint32_t DestinationX = BlockX * KBlockEdge;
				std::copy_n(Block + Row * 16u, static_cast<std::size_t>(KBlockEdge) * 4u,
					OutRgbaTile.data() + static_cast<std::size_t>(DestinationY) * TileRowBytes
						+ static_cast<std::size_t>(DestinationX) * 4u);
			}
		}
	}
	return ReadOffset == Payload.size();
}

/// @brief Self-check of the three block codecs on deterministic, analytically-known blocks.
///
/// A cook / unit test calls this once: a flat block must round-trip EXACTLY (index 0 of a flat palette is
/// the endpoint itself), an RGB565-representable block must round-trip exactly through BC1, and a
/// `YCoCgBc3` block inside the representable chroma window must round-trip within a small tolerance.
/// @return `true` when every property holds (a regression asserts on this, not on eyeballing pixels).
[[nodiscard]] inline bool ValidateBlockCodecs() noexcept
{
	// 1) BC1: a FLAT block whose colour is exactly RGB565-representable round-trips losslessly.
	{
		std::uint8_t Source[64] = {};
		for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
		{
			// (255, 0, 0) is exactly `0xF800` in RGB565, so a flat block must decode back bit-exactly.
			Source[Texel * 4u + 0u] = 255u;
			Source[Texel * 4u + 1u] = 0u;
			Source[Texel * 4u + 2u] = 0u;
			Source[Texel * 4u + 3u] = 255u;
		}
		std::uint8_t Compressed[KBc1BlockBytes] = {};
		std::uint8_t Decoded[64]                = {};
		EncodeBc1Block(Source, Compressed);
		DecodeBc1Block(Compressed, Decoded, true);
		for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
		{
			if (Decoded[Texel * 4u + 0u] != 255u || Decoded[Texel * 4u + 1u] != 0u
				|| Decoded[Texel * 4u + 2u] != 0u || Decoded[Texel * 4u + 3u] != 255u)
			{
				return false;
			}
		}
	}

	// 2) BC4: a flat block round-trips EXACTLY (the eight-value-mode trick).
	{
		std::uint8_t Values[16] = {};
		for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
		{
			Values[Texel] = static_cast<std::uint8_t>(37u);
		}
		std::uint8_t Compressed[KBc4BlockBytes] = {};
		std::uint8_t Decoded[16]                = {};
		EncodeBc4ChannelBlock(Values, Compressed);
		DecodeBc4ChannelBlock(Compressed, Decoded);
		for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
		{
			if (Decoded[Texel] != 37u)
			{
				return false;
			}
		}
	}

	// 3) YCoCg: a low-chroma block (inside the representable window) round-trips within 12/255 per channel.
	//
	// The tolerance is not hand-waving: chroma lives in BC1's 5-bit RED endpoints (a step of 8/255), so the
	// reconstruction error of `Co` is bounded by half of that step plus the luma plane's own 1-2 LSB. A
	// tighter bound would be asserting something the format cannot deliver; a looser one would stop
	// catching a genuinely wrong transform (which is off by tens of LSB).
	{
		std::uint8_t Source[64] = {};
		for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
		{
			Source[Texel * 4u + 0u] = static_cast<std::uint8_t>(96u + (Texel & 0x3u) * 4u);
			Source[Texel * 4u + 1u] = static_cast<std::uint8_t>(112u + (Texel & 0x7u) * 2u);
			Source[Texel * 4u + 2u] = static_cast<std::uint8_t>(104u + (Texel & 0x1u) * 4u);
			Source[Texel * 4u + 3u] = 255u;
		}
		std::uint8_t Compressed[KBc3BlockBytes] = {};
		std::uint8_t Decoded[64]                = {};
		EncodeYCoCgBc3Block(Source, Compressed);
		DecodeYCoCgBc3Block(Compressed, Decoded);
		for (std::uint32_t Texel = 0; Texel < 16u; ++Texel)
		{
			for (std::uint32_t Channel = 0; Channel < 3u; ++Channel)
			{
				const std::int32_t Delta = static_cast<std::int32_t>(Decoded[Texel * 4u + Channel])
					- static_cast<std::int32_t>(Source[Texel * 4u + Channel]);
				if (Delta > 12 || Delta < -12)
				{
					return false;
				}
			}
		}
	}

	// 4) Every codec's payload size is exactly the derived tile size, and BC1 / BC5 hit the >= 4x target.
	if (GetTilePayloadBytes(EVirtualTextureCompressionType::Rgba8) != KRgbaTileBytes
		|| GetTilePayloadBytes(EVirtualTextureCompressionType::Bc1) != 9248u
		|| GetTilePayloadBytes(EVirtualTextureCompressionType::Bc5) != 18496u
		|| GetTilePayloadBytes(EVirtualTextureCompressionType::YCoCgBc3) != 18496u)
	{
		return false;
	}
	return true;
}

// ── Geometry helpers (shared by the cook, the streamer and every consumer) ──────────────────

/// @brief Page count of one mip on each axis (`max(1, PageCount >> Mip)`).
inline void GetMipPageCounts(std::uint32_t PageCountX, std::uint32_t PageCountY, std::uint32_t Mip,
	std::uint32_t& OutPageCountX, std::uint32_t& OutPageCountY) noexcept
{
	const std::uint32_t Shift = (Mip > 31u) ? 31u : Mip;
	OutPageCountX = (std::max)(1u, PageCountX >> Shift);
	OutPageCountY = (std::max)(1u, PageCountY >> Shift);
}

/// @brief How many mips a virtual texture of this page size has (`1 + floor(log2(max(X, Y)))`).
inline std::uint32_t ComputeMipCount(std::uint32_t PageCountX, std::uint32_t PageCountY) noexcept
{
	std::uint32_t MaxEdge = (std::max)(PageCountX, PageCountY);
	std::uint32_t MipCount = 1;
	while (MaxEdge > 1u)
	{
		MaxEdge >>= 1u;
		++MipCount;
	}
	return MipCount;
}

/// @brief Total pages of a fully mipped virtual texture (ONE layer).
inline std::uint32_t ComputeTileCount(std::uint32_t PageCountX, std::uint32_t PageCountY,
	std::uint32_t MipCount) noexcept
{
	std::uint32_t Total = 0;
	for (std::uint32_t Mip = 0; Mip < MipCount; ++Mip)
	{
		std::uint32_t Width  = 0;
		std::uint32_t Height = 0;
		GetMipPageCounts(PageCountX, PageCountY, Mip, Width, Height);
		Total += Width * Height;
	}
	return Total;
}

/// @brief Bytes of the fixed header of one format version (`0` for an unknown version).
[[nodiscard]] constexpr std::uint32_t GetHeaderBytes(std::uint32_t Version) noexcept
{
	return (Version == KVersionLegacy) ? KHeaderBytes : ((Version == KVersion) ? KHeaderBytesV2 : 0u);
}

/// @brief Bytes of one directory record of one format version (`0` for an unknown version).
[[nodiscard]] constexpr std::uint32_t GetTileRecordBytes(std::uint32_t Version) noexcept
{
	return (Version == KVersionLegacy) ? KTileRecordBytes
									   : ((Version == KVersion) ? KTileRecordBytesV2 : 0u);
}

/// @brief `true` when these bytes start with a plausible `.mvtex` magic + a version this header knows.
[[nodiscard]] inline bool IsVirtualTextureBytes(std::span<const std::byte> Bytes) noexcept
{
	if (Bytes.size() < KHeaderBytes)
	{
		return false;
	}
	const std::uint32_t Version = ReadU32(Bytes.data(), 4);
	return ReadU32(Bytes.data(), 0) == KMagic
		&& (Version == KVersionLegacy || Version == KVersion);
}

/// @brief Expands ONE `PageSize x PageSize` RGBA8 interior into its bordered `136 x 136` tile.
///
/// The v1 and v2 builders both route through here, so the two versions cannot disagree about the ring —
/// and the v1 build stays byte-identical to what the frozen format produced.
/// @param Interior Exactly `PageSize * PageSize * 4` bytes.
/// @param OutTile  Exactly `136 * 136 * 4` bytes.
inline void ExpandBorderedTile(std::span<const std::uint8_t> Interior,
	EVirtualTextureBorderMode BorderMode, std::span<std::uint8_t> OutTile) noexcept
{
	for (std::uint32_t Ty = 0; Ty < KRequiredTileEdge; ++Ty)
	{
		for (std::uint32_t Tx = 0; Tx < KRequiredTileEdge; ++Tx)
		{
			const std::int32_t SourceX = static_cast<std::int32_t>(Tx)
				- static_cast<std::int32_t>(KRequiredBorder);
			const std::int32_t SourceY = static_cast<std::int32_t>(Ty)
				- static_cast<std::int32_t>(KRequiredBorder);
			std::uint32_t SampleX = 0;
			std::uint32_t SampleY = 0;
			if (BorderMode == EVirtualTextureBorderMode::Wrap)
			{
				const auto Wrap = [](std::int32_t Value, std::uint32_t Edge)
				{
					const std::int32_t Modulo = static_cast<std::int32_t>(Edge);
					const std::int32_t Result = Value % Modulo;
					return static_cast<std::uint32_t>((Result < 0) ? (Result + Modulo) : Result);
				};
				SampleX = Wrap(SourceX, KRequiredPageSize);
				SampleY = Wrap(SourceY, KRequiredPageSize);
			}
			else
			{
				SampleX = static_cast<std::uint32_t>((std::clamp)(SourceX, 0,
					static_cast<std::int32_t>(KRequiredPageSize) - 1));
				SampleY = static_cast<std::uint32_t>((std::clamp)(SourceY, 0,
					static_cast<std::int32_t>(KRequiredPageSize) - 1));
			}

			const std::size_t Source =
				(static_cast<std::size_t>(SampleY) * KRequiredPageSize + SampleX) * 4u;
			const std::size_t Destination =
				(static_cast<std::size_t>(Ty) * KRequiredTileEdge + Tx) * 4u;
			OutTile[Destination + 0u] = Interior[Source + 0u];
			OutTile[Destination + 1u] = Interior[Source + 1u];
			OutTile[Destination + 2u] = Interior[Source + 2u];
			OutTile[Destination + 3u] = Interior[Source + 3u];
		}
	}
}

// ── The v1 builder (cook side, byte-for-byte frozen) ──────────────────────────────────────

/// @brief Builds a complete **v1** `.mvtex` archive: header + directory + every mip's RGBA8 tiles.
///
/// The virtual image is `VirtualWidth x VirtualHeight` texels at mip 0 and is mipped down to a single
/// page; every page of every mip becomes one tile, and the border ring is filled from the page interior
/// with `BorderMode` (clamp for a standalone texture, wrap for a self-tiling one).
///
/// @note Kept byte-for-byte identical on purpose (Wave 2 / VT-09): every existing archive, every existing
///       test and every consumer of the frozen v1 layout keeps working, and cross-version compatibility
///       is proven by the v1 -> v2 decoder path rather than by rewriting old data.
///
/// @param Generator Called once per tile with the interior's exact byte span. A `false` return aborts.
/// @param OutBytes  Replaced with the archive bytes (`OutBytes.empty()` on any failure).
/// @param BorderMode Clamp or wrap ring.
/// @return `false` for a null generator, a non-page-aligned / out-of-range size, an absurd tile count,
///         a generator failure, or an allocation failure — the output is cleared in every one of those
///         cases so a caller can never stream a half-built archive.
[[nodiscard]] inline bool BuildVirtualTextureBytes(std::uint32_t VirtualWidth,
	std::uint32_t VirtualHeight, const FVirtualTexturePageGenerator& Generator,
	std::vector<std::byte>& OutBytes,
	EVirtualTextureBorderMode BorderMode = EVirtualTextureBorderMode::Clamp)
{
	OutBytes.clear();
	if (!Generator)
	{
		return false;
	}
	if (VirtualWidth < KRequiredPageSize || VirtualHeight < KRequiredPageSize
		|| VirtualWidth > KMaxVirtualEdge || VirtualHeight > KMaxVirtualEdge)
	{
		return false;
	}
	if ((VirtualWidth % KRequiredPageSize) != 0u || (VirtualHeight % KRequiredPageSize) != 0u)
	{
		// A partial page would make the page table's last column address texels that do not exist.
		return false;
	}

	const std::uint32_t PageCountX = VirtualWidth / KRequiredPageSize;
	const std::uint32_t PageCountY = VirtualHeight / KRequiredPageSize;
	const std::uint32_t MipCount   = ComputeMipCount(PageCountX, PageCountY);
	const std::uint32_t TileCount  = ComputeTileCount(PageCountX, PageCountY, MipCount);
	if (TileCount == 0u || TileCount > KMaxTileCount)
	{
		return false;
	}

	const std::uint64_t DirectoryEnd =
		static_cast<std::uint64_t>(KHeaderBytes) + static_cast<std::uint64_t>(TileCount) * KTileRecordBytes;
	const std::uint64_t TotalBytes = DirectoryEnd + static_cast<std::uint64_t>(TileCount) * KRgbaTileBytes;
	if (TotalBytes > 0x7FFFFFFFull)
	{
		return false; // beyond anything a single VFS read / a 32-bit allocator can carry
	}

	OutBytes.assign(static_cast<std::size_t>(TotalBytes), std::byte{ 0 });

	WriteU32(OutBytes, 0, KMagic);
	WriteU32(OutBytes, 4, KVersionLegacy);
	WriteU32(OutBytes, 8, VirtualWidth);
	WriteU32(OutBytes, 12, VirtualHeight);
	WriteU32(OutBytes, 16, KRequiredPageSize);
	WriteU32(OutBytes, 20, KRequiredBorder);
	WriteU32(OutBytes, 24, MipCount);
	WriteU32(OutBytes, 28, TileCount);
	WriteU32(OutBytes, 32, 1u); // LayerCount
	WriteU32(OutBytes, 36, KTileRecordBytes);
	WriteU32(OutBytes, 40, KHeaderBytes);
	WriteU32(OutBytes, 44, 0u);
	WriteU64(OutBytes, 48, static_cast<std::uint64_t>(TileCount) * KRgbaTileBytes);
	WriteU64(OutBytes, 56, 0u);

	std::vector<std::uint8_t> Interior(static_cast<std::size_t>(KRequiredPageSize) * KRequiredPageSize * 4u,
		0u);
	std::vector<std::uint8_t> Tile(static_cast<std::size_t>(KRgbaTileBytes), 0u);

	std::uint32_t RecordIndex = 0;
	std::uint64_t PayloadOffset = DirectoryEnd;
	for (std::uint32_t Mip = 0; Mip < MipCount; ++Mip)
	{
		std::uint32_t MipWidth  = 0;
		std::uint32_t MipHeight = 0;
		GetMipPageCounts(PageCountX, PageCountY, Mip, MipWidth, MipHeight);

		for (std::uint32_t PageY = 0; PageY < MipHeight; ++PageY)
		{
			for (std::uint32_t PageX = 0; PageX < MipWidth; ++PageX)
			{
				std::fill(Interior.begin(), Interior.end(), std::uint8_t{ 0 });
				if (!Generator(Mip, PageX, PageY, std::span<std::uint8_t>(Interior)))
				{
					OutBytes.clear();
					return false;
				}

				// The directory record.
				const std::size_t Record = static_cast<std::size_t>(KHeaderBytes)
					+ static_cast<std::size_t>(RecordIndex) * KTileRecordBytes;
				WriteU32(OutBytes, Record + 0u, Mip);
				WriteU32(OutBytes, Record + 4u, PageX);
				WriteU32(OutBytes, Record + 8u, PageY);
				WriteU32(OutBytes, Record + 12u, 0u);
				WriteU64(OutBytes, Record + 16u, PayloadOffset);
				WriteU64(OutBytes, Record + 24u, KRgbaTileBytes);

				// The payload: expand the 128x128 interior into the 136x136 bordered tile.
				ExpandBorderedTile(std::span<const std::uint8_t>(Interior), BorderMode,
					std::span<std::uint8_t>(Tile));
				// `std::byte` has no implicit conversion from an integer, so the destination is viewed as
				// the raw bytes it is (the archive is a byte container, not a typed one).
				std::uint8_t* const Payload =
					reinterpret_cast<std::uint8_t*>(OutBytes.data()
						+ static_cast<std::size_t>(PayloadOffset));
				std::copy(Tile.begin(), Tile.end(), Payload);

				PayloadOffset += KRgbaTileBytes;
				++RecordIndex;
			}
		}
	}

	if (RecordIndex != TileCount || PayloadOffset != TotalBytes)
	{
		OutBytes.clear();
		return false;
	}
	return true;
}

// ── The v2 builder (multi-layer + block compression, cook side) ────────────────────────────

/// @brief Builds a complete **v2** `.mvtex` archive: a 128-byte header, a per-(layer, page) directory
///        and block-compressed payloads.
///
/// Directory order is **layer major, then coarse-to-fine** (`layer 0`'s whole mip chain, then `layer 1`'s,
/// ...), so a streamer that only samples `layer 0` (albedo) can warm it without touching the rest, and the
/// per-layer payload sizes stay contiguous (`GetTilePayloadBytes`), which keeps `ReadFileRange` one call
/// per tile.
///
/// @param Desc      Geometry + per-layer encoding.
/// @param Generator Called once per (mip, page, layer) with the interior's exact byte span.
/// @param OutBytes  Replaced with the archive bytes (`OutBytes.empty()` on any failure).
/// @return `false` on a null generator, a bad geometry / layer count / encoding, an absurd record count,
///         a generator failure or an allocation failure — the output is cleared in every case.
[[nodiscard]] inline bool BuildVirtualTextureBytesV2(const FVirtualTextureBuildDescV2& Desc,
	const FVirtualTexturePageGeneratorV2& Generator, std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();
	if (!Generator)
	{
		return false;
	}
	if (Desc.LayerCount == 0u || Desc.LayerCount > KMaxLayersV2)
	{
		return false;
	}
	const std::uint32_t VirtualWidth  = Desc.VirtualWidth;
	const std::uint32_t VirtualHeight = Desc.VirtualHeight;
	if (VirtualWidth < KRequiredPageSize || VirtualHeight < KRequiredPageSize
		|| VirtualWidth > KMaxVirtualEdge || VirtualHeight > KMaxVirtualEdge
		|| (VirtualWidth % KRequiredPageSize) != 0u || (VirtualHeight % KRequiredPageSize) != 0u)
	{
		return false;
	}

	const std::uint32_t PageCountX = VirtualWidth / KRequiredPageSize;
	const std::uint32_t PageCountY = VirtualHeight / KRequiredPageSize;
	const std::uint32_t MipCount   = ComputeMipCount(PageCountX, PageCountY);
	const std::uint32_t PagesPerLayer = ComputeTileCount(PageCountX, PageCountY, MipCount);
	if (PagesPerLayer == 0u)
	{
		return false;
	}
	const std::uint64_t TileCount = static_cast<std::uint64_t>(PagesPerLayer) * Desc.LayerCount;
	if (TileCount == 0u || TileCount > KMaxTileCountV2)
	{
		return false;
	}

	std::array<std::uint32_t, KMaxLayersV2> LayerTileBytes{};
	std::uint64_t                           PayloadBytes = 0;
	for (std::uint32_t Layer = 0; Layer < KMaxLayersV2; ++Layer)
	{
		if (Layer >= Desc.LayerCount)
		{
			continue;
		}
		const std::uint32_t Bytes = GetTilePayloadBytes(Desc.LayerCompression[Layer]);
		if (Bytes == 0u)
		{
			return false;
		}
		LayerTileBytes[Layer]  = Bytes;
		PayloadBytes          += static_cast<std::uint64_t>(Bytes) * PagesPerLayer;
	}

	const std::uint64_t DirectoryEnd = static_cast<std::uint64_t>(KHeaderBytesV2)
		+ TileCount * KTileRecordBytesV2;
	const std::uint64_t TotalBytes = DirectoryEnd + PayloadBytes;
	if (TotalBytes > 0x7FFFFFFFull)
	{
		return false;
	}

	OutBytes.assign(static_cast<std::size_t>(TotalBytes), std::byte{ 0 });

	WriteU32(OutBytes, 0, KMagic);
	WriteU32(OutBytes, 4, KVersion);
	WriteU32(OutBytes, 8, VirtualWidth);
	WriteU32(OutBytes, 12, VirtualHeight);
	WriteU32(OutBytes, 16, KRequiredPageSize);
	WriteU32(OutBytes, 20, KRequiredBorder);
	WriteU32(OutBytes, 24, MipCount);
	WriteU32(OutBytes, 28, static_cast<std::uint32_t>(TileCount));
	WriteU32(OutBytes, 32, Desc.LayerCount);
	WriteU32(OutBytes, 36, KTileRecordBytesV2);
	WriteU32(OutBytes, 40, KHeaderBytesV2);
	WriteU32(OutBytes, 44, 0u);
	WriteU64(OutBytes, 48, PayloadBytes);
	WriteU64(OutBytes, 56, 0u);
	for (std::uint32_t Layer = 0; Layer < KMaxLayersV2; ++Layer)
	{
		// An UNUSED layer slot is written as zero in BOTH tables: the parser refuses a "ghost layer"
		// (a non-zero encoding with a zero tile size), and a caller that left a stale value in an unused
		// slot of `FVirtualTextureBuildDescV2` must not produce an unreadable archive because of it.
		const bool          bUsed = (Layer < Desc.LayerCount);
		const std::uint32_t CompressionWord = bUsed
			? static_cast<std::uint32_t>(Desc.LayerCompression[Layer])
			: 0u;
		WriteU32(OutBytes, 64u + static_cast<std::size_t>(Layer) * 4u, CompressionWord);
		WriteU32(OutBytes, 80u + static_cast<std::size_t>(Layer) * 4u, LayerTileBytes[Layer]);
	}

	std::vector<std::uint8_t> Interior(static_cast<std::size_t>(KRequiredPageSize) * KRequiredPageSize * 4u,
		0u);
	std::vector<std::uint8_t> Tile(static_cast<std::size_t>(KRgbaTileBytes), 0u);

	std::uint32_t RecordIndex  = 0;
	std::uint64_t PayloadOffset = DirectoryEnd;
	for (std::uint32_t Layer = 0; Layer < Desc.LayerCount; ++Layer)
	{
		const EVirtualTextureCompressionType Compression = Desc.LayerCompression[Layer];
		const std::uint32_t                  TileBytes   = LayerTileBytes[Layer];
		for (std::uint32_t Mip = 0; Mip < MipCount; ++Mip)
		{
			std::uint32_t MipWidth  = 0;
			std::uint32_t MipHeight = 0;
			GetMipPageCounts(PageCountX, PageCountY, Mip, MipWidth, MipHeight);
			for (std::uint32_t PageY = 0; PageY < MipHeight; ++PageY)
			{
				for (std::uint32_t PageX = 0; PageX < MipWidth; ++PageX)
				{
					std::fill(Interior.begin(), Interior.end(), std::uint8_t{ 0 });
					if (!Generator(Mip, PageX, PageY, Layer, std::span<std::uint8_t>(Interior)))
					{
						OutBytes.clear();
						return false;
					}

					const std::size_t Record = static_cast<std::size_t>(KHeaderBytesV2)
						+ static_cast<std::size_t>(RecordIndex) * KTileRecordBytesV2;
					WriteU32(OutBytes, Record + 0u, Mip);
					WriteU32(OutBytes, Record + 4u, PageX);
					WriteU32(OutBytes, Record + 8u, PageY);
					WriteU32(OutBytes, Record + 12u, Layer);
					WriteU64(OutBytes, Record + 16u, PayloadOffset);
					WriteU64(OutBytes, Record + 24u, TileBytes);
					WriteU32(OutBytes, Record + 32u, static_cast<std::uint32_t>(Compression));
					WriteU32(OutBytes, Record + 36u, 0u);
					WriteU64(OutBytes, Record + 40u, 0u);

					ExpandBorderedTile(std::span<const std::uint8_t>(Interior), Desc.BorderMode,
						std::span<std::uint8_t>(Tile));
					if (!EncodeTilePayload(Compression, std::span<const std::uint8_t>(Tile),
							std::span<std::uint8_t>(
								reinterpret_cast<std::uint8_t*>(OutBytes.data()
									+ static_cast<std::size_t>(PayloadOffset)),
								TileBytes)))
					{
						OutBytes.clear();
						return false;
					}

					PayloadOffset += TileBytes;
					++RecordIndex;
				}
			}
		}
	}

	if (RecordIndex != TileCount || PayloadOffset != TotalBytes)
	{
		OutBytes.clear();
		return false;
	}
	return true;
}

// ── The parser (runtime side) ─────────────────────────────────────────────────────────────

/// @brief Parses (and fully validates) a `.mvtex` header plus its tile directory — **v1 and v2**.
///
/// This is the ONLY entry point the streamer needs before it can address a single page: after it returns
/// `true` with a directory, `Tiles` is a verified list whose every record is in range and non-overlapping,
/// so `ReadFileRange(path, Tile.FileOffset, Tile.ByteSize, Bytes)` can never be fed a hostile offset.
///
/// Two modes, so a streamer can do the natural "header, then the directory" two-read open:
///   - **header-only** (the span is SHORTER than `HeaderBytes + TileCount * TileRecordBytes`): the
///     header fields are validated (magic / version / page geometry / mip chain / tile count / payload
///     size / per-layer encodings) and `Tiles` is left EMPTY. `OutHeader.TileCount` still tells the caller
///     how many records to read next, which is the whole protocol.
///   - **full** (the span contains the header AND the whole directory): every record is validated too.
///
/// A v2 archive must be handed at least `KHeaderBytesV2` bytes for even the header-only mode: the v2
/// header layout is a strict superset of v1's, and reading it through a 64-byte window would be exactly
/// the kind of silent reinterpretation this parser exists to refuse.
///
/// @param Bytes         The archive's leading bytes.
/// @param OutHeader     Cleared first; filled only on success (a rejected archive leaves it EMPTY even
///                      when the failure was detected in the directory rather than in the header).
/// @param ArchiveBytes  Total size of the archive on disk. `0` means "unknown / `Bytes` is all there is".
///                      Pass the real file size whenever it is known (every VFS backend reports it): it is
///                      what lets a directory-only window still detect a TRUNCATED payload.
/// @return `false` for a wrong magic / version / page geometry / layer encoding, a mip chain that does not
///         reach one page, a tile count that disagrees with the chain, a truncated directory, or (in full
///         mode) a record out of range, out of order, duplicated or missing.
[[nodiscard]] inline bool DecodeVirtualTextureHeader(std::span<const std::byte> Bytes,
	FVirtualTextureFileHeader& OutHeader, std::uint64_t ArchiveBytes = 0)
{
	OutHeader = FVirtualTextureFileHeader{};
	if (Bytes.size() < KHeaderBytes)
	{
		return false;
	}
	if (ReadU32(Bytes.data(), 0) != KMagic)
	{
		return false;
	}
	const std::uint32_t Version = ReadU32(Bytes.data(), 4);
	if (Version != KVersionLegacy && Version != KVersion)
	{
		return false;
	}
	if (Version == KVersion && Bytes.size() < KHeaderBytesV2)
	{
		return false; // a v2 header cannot be judged from a 64-byte window
	}

	const std::uint32_t VirtualWidth  = ReadU32(Bytes.data(), 8);
	const std::uint32_t VirtualHeight = ReadU32(Bytes.data(), 12);
	const std::uint32_t PageSize      = ReadU32(Bytes.data(), 16);
	const std::uint32_t Border        = ReadU32(Bytes.data(), 20);
	const std::uint32_t MipCount      = ReadU32(Bytes.data(), 24);
	const std::uint32_t TileCount     = ReadU32(Bytes.data(), 28);
	const std::uint32_t LayerCount    = ReadU32(Bytes.data(), 32);
	const std::uint32_t RecordBytes   = ReadU32(Bytes.data(), 36);
	const std::uint32_t HeaderBytes   = ReadU32(Bytes.data(), 40);
	const std::uint32_t Reserved0     = ReadU32(Bytes.data(), 44);
	const std::uint64_t PayloadBytes  = ReadU64(Bytes.data(), 48);
	const std::uint64_t Reserved1     = ReadU64(Bytes.data(), 56);

	if (PageSize != KRequiredPageSize || Border != KRequiredBorder
		|| RecordBytes != GetTileRecordBytes(Version) || HeaderBytes != GetHeaderBytes(Version)
		|| Reserved0 != 0u || Reserved1 != 0u)
	{
		return false;
	}
	if (VirtualWidth < KRequiredPageSize || VirtualHeight < KRequiredPageSize
		|| VirtualWidth > KMaxVirtualEdge || VirtualHeight > KMaxVirtualEdge
		|| (VirtualWidth % KRequiredPageSize) != 0u || (VirtualHeight % KRequiredPageSize) != 0u)
	{
		return false;
	}
	if (TileCount == 0u)
	{
		return false;
	}

	const std::uint32_t PageCountX = VirtualWidth / KRequiredPageSize;
	const std::uint32_t PageCountY = VirtualHeight / KRequiredPageSize;
	if (MipCount != ComputeMipCount(PageCountX, PageCountY))
	{
		return false; // a chain that does not reach one page is not a streamable virtual texture
	}
	const std::uint32_t PagesPerLayer = ComputeTileCount(PageCountX, PageCountY, MipCount);
	if (PagesPerLayer != 0u && TileCount % PagesPerLayer != 0u)
	{
		return false;
	}
	if (PagesPerLayer == 0u || TileCount != PagesPerLayer * LayerCount)
	{
		return false; // a hole in the directory would be an unaddressable page
	}

	std::array<EVirtualTextureCompressionType, KMaxLayersV2> LayerCompression{};
	std::array<std::uint32_t, KMaxLayersV2>                  LayerTileBytes{};
	if (Version == KVersionLegacy)
	{
		if (LayerCount != 1u || TileCount != PagesPerLayer || TileCount > KMaxTileCount)
		{
			return false;
		}
		LayerCompression[0] = EVirtualTextureCompressionType::Rgba8;
		LayerTileBytes[0]   = static_cast<std::uint32_t>(KRgbaTileBytes);
		if (PayloadBytes != static_cast<std::uint64_t>(TileCount) * KRgbaTileBytes)
		{
			return false;
		}
	}
	else
	{
		if (LayerCount == 0u || LayerCount > KMaxLayersV2 || TileCount > KMaxTileCountV2)
		{
			return false;
		}
		std::uint64_t ExpectedPayload = 0;
		for (std::uint32_t Layer = 0; Layer < KMaxLayersV2; ++Layer)
		{
			const std::uint32_t RawCompression = ReadU32(Bytes.data(), 64u
				+ static_cast<std::size_t>(Layer) * 4u);
			const std::uint32_t DeclaredTileBytes = ReadU32(Bytes.data(), 80u
				+ static_cast<std::size_t>(Layer) * 4u);
			if (Layer >= LayerCount)
			{
				// Unused layer slots must be zeroed: a non-zero "ghost layer" is a corrupt archive, not a
				// hint about a future one.
				if (RawCompression != 0u || DeclaredTileBytes != 0u)
				{
					return false;
				}
				continue;
			}
			if (RawCompression > static_cast<std::uint32_t>(
					EVirtualTextureCompressionType::YCoCgBc3))
			{
				return false;
			}
			const EVirtualTextureCompressionType Compression =
				static_cast<EVirtualTextureCompressionType>(RawCompression);
			const std::uint32_t TileBytes = GetTilePayloadBytes(Compression);
			if (TileBytes == 0u || DeclaredTileBytes != TileBytes)
			{
				return false;
			}
			LayerCompression[Layer] = Compression;
			LayerTileBytes[Layer]   = TileBytes;
			ExpectedPayload += static_cast<std::uint64_t>(TileBytes) * PagesPerLayer;
		}
		if (PayloadBytes != ExpectedPayload)
		{
			return false;
		}
	}

	const std::uint64_t DirectoryEnd = static_cast<std::uint64_t>(HeaderBytes)
		+ static_cast<std::uint64_t>(TileCount) * RecordBytes;
	const std::uint64_t TotalBytes = DirectoryEnd + PayloadBytes;

	// HEADER-ONLY mode: the span holds the header but not the directory. That is the FIRST of the two
	// reads a streamer makes (they cannot know how many records to ask for until they have parsed the
	// header), so it is a supported mode rather than a failure — `TileCount` is exactly how many records
	// the second read must fetch. Everything the header alone can prove has already been checked above.
	const bool bHeaderOnly = Bytes.size() < static_cast<std::size_t>(DirectoryEnd);

	// Truncation: a KNOWN file size is authoritative. Without one, a span that contains the directory
	// claims to be the whole archive, so it must also contain the payload.
	if (ArchiveBytes != 0u)
	{
		if (ArchiveBytes < TotalBytes)
		{
			return false;
		}
	}
	else if (!bHeaderOnly && static_cast<std::uint64_t>(Bytes.size()) < TotalBytes)
	{
		return false;
	}

	// Parsed into a LOCAL and published at the very end, so a rejected archive always leaves the caller's
	// header EMPTY instead of half-filled (a consumer that ignored the return value can never mistake a
	// rejected directory for a valid one).
	FVirtualTextureFileHeader Parsed;
	Parsed.Version        = Version;
	Parsed.VirtualWidth   = VirtualWidth;
	Parsed.VirtualHeight  = VirtualHeight;
	Parsed.PageSize       = PageSize;
	Parsed.Border         = Border;
	Parsed.MipCount       = MipCount;
	Parsed.TileCount      = TileCount;
	Parsed.LayerCount     = LayerCount;
	Parsed.PageCountX     = PageCountX;
	Parsed.PageCountY     = PageCountY;
	Parsed.PayloadBytes   = PayloadBytes;
	Parsed.PagesPerLayer  = PagesPerLayer;
	Parsed.LayerCompression = LayerCompression;
	Parsed.LayerTileBytes   = LayerTileBytes;

	if (bHeaderOnly)
	{
		OutHeader = std::move(Parsed);
		return true;
	}

	Parsed.Tiles.reserve(TileCount);

	// One byte per (layer, mip, page) cell of the WHOLE chain — the completeness proof, not a range check.
	std::vector<std::uint8_t> Coverage(static_cast<std::size_t>(TileCount), std::uint8_t{ 0 });

	// The directory index of a page, so a duplicate / missing page is detectable without a hash map: the
	// builder emits layer major, then mips coarse-to-fine, pages (0,0)..(W-1,H-1), so a legal record's
	// slot is computable.
	const auto PageSlot = [PageCountX, PageCountY, PagesPerLayer](std::uint32_t Layer,
		std::uint32_t Mip, std::uint32_t PageX, std::uint32_t PageY) -> std::uint32_t
	{
		std::uint32_t Offset = 0;
		for (std::uint32_t Level = 0; Level < Mip; ++Level)
		{
			std::uint32_t LevelX = 0;
			std::uint32_t LevelY = 0;
			GetMipPageCounts(PageCountX, PageCountY, Level, LevelX, LevelY);
			Offset += LevelX * LevelY;
		}
		std::uint32_t LevelX = 0;
		std::uint32_t LevelY = 0;
		GetMipPageCounts(PageCountX, PageCountY, Mip, LevelX, LevelY);
		if (PageX >= LevelX || PageY >= LevelY)
		{
			return 0xFFFFFFFFu;
		}
		const std::uint32_t Local = Offset + PageY * LevelX + PageX;
		return Layer * PagesPerLayer + Local;
	};

	std::uint64_t ExpectedOffset = DirectoryEnd;
	for (std::uint32_t Index = 0; Index < TileCount; ++Index)
	{
		const std::size_t Record = static_cast<std::size_t>(HeaderBytes)
			+ static_cast<std::size_t>(Index) * RecordBytes;
		const std::uint32_t Mip          = ReadU32(Bytes.data(), Record + 0u);
		const std::uint32_t PageX        = ReadU32(Bytes.data(), Record + 4u);
		const std::uint32_t PageY        = ReadU32(Bytes.data(), Record + 8u);

		std::uint32_t                   LayerIndex   = 0u;
		std::uint64_t                   FileOffset   = 0;
		std::uint64_t                   ByteSize     = 0;
		EVirtualTextureCompressionType  Compression  = EVirtualTextureCompressionType::Rgba8;
		if (Version == KVersionLegacy)
		{
			const std::uint32_t RecordReserved = ReadU32(Bytes.data(), Record + 12u);
			FileOffset = ReadU64(Bytes.data(), Record + 16u);
			ByteSize   = ReadU64(Bytes.data(), Record + 24u);
			if (RecordReserved != 0u)
			{
				return false;
			}
		}
		else
		{
			LayerIndex = ReadU32(Bytes.data(), Record + 12u);
			FileOffset = ReadU64(Bytes.data(), Record + 16u);
			ByteSize   = ReadU64(Bytes.data(), Record + 24u);
			const std::uint32_t RawCompression = ReadU32(Bytes.data(), Record + 32u);
			const std::uint32_t RecordReserved = ReadU32(Bytes.data(), Record + 36u);
			const std::uint64_t RecordReserved64 = ReadU64(Bytes.data(), Record + 40u);
			if (LayerIndex >= LayerCount || RecordReserved != 0u || RecordReserved64 != 0u
				|| RawCompression > static_cast<std::uint32_t>(
					   EVirtualTextureCompressionType::YCoCgBc3))
			{
				return false;
			}
			Compression = static_cast<EVirtualTextureCompressionType>(RawCompression);
			if (Compression != LayerCompression[LayerIndex])
			{
				return false; // a record may not disagree with the layer table
			}
		}

		if (Mip >= MipCount || ByteSize != LayerTileBytes[LayerIndex])
		{
			return false;
		}
		const std::uint32_t Slot = PageSlot(LayerIndex, Mip, PageX, PageY);
		if (Slot == 0xFFFFFFFFu || Slot >= TileCount || Coverage[Slot] != 0u)
		{
			return false; // an out-of-range or duplicated page
		}
		Coverage[Slot] = 1u;
		// Tiles are stored in directory order with no gap and no overlap: one `ReadFileRange` per page,
		// and a corrupted offset can never make two pages alias the same bytes.
		if (FileOffset != ExpectedOffset || FileOffset + ByteSize > TotalBytes)
		{
			return false;
		}
		ExpectedOffset += ByteSize;

		FVirtualTextureTile Tile{};
		Tile.Mip         = Mip;
		Tile.PageX       = PageX;
		Tile.PageY       = PageY;
		Tile.LayerIndex  = LayerIndex;
		Tile.FileOffset  = FileOffset;
		Tile.ByteSize    = ByteSize;
		Tile.Compression = Compression;
		Parsed.Tiles.push_back(Tile);
	}

	if (ExpectedOffset != TotalBytes)
	{
		return false;
	}
	for (const std::uint8_t Covered : Coverage)
	{
		if (Covered == 0u)
		{
			return false;
		}
	}
	OutHeader = std::move(Parsed);
	return true;
}

/// @brief Finds the tile of one virtual page (`nullptr` when that page is not in the directory).
///
/// `LayerIndex` defaults to `0`, which is every record of a v1 archive and the albedo layer of a v2 one, so
/// every pre-existing single-layer call site keeps its exact meaning.
[[nodiscard]] inline const FVirtualTextureTile* FindTile(const FVirtualTextureFileHeader& Header,
	std::uint32_t Mip, std::uint32_t PageX, std::uint32_t PageY, std::uint32_t LayerIndex = 0) noexcept
{
	for (const FVirtualTextureTile& Tile : Header.Tiles)
	{
		if (Tile.Mip == Mip && Tile.PageX == PageX && Tile.PageY == PageY
			&& Tile.LayerIndex == LayerIndex)
		{
			return &Tile;
		}
	}
	return nullptr;
}

} // namespace Maho::VirtualTextureCodec
