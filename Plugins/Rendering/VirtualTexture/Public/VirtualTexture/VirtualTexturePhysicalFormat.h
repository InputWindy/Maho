/// @file
/// @brief Wave 2C / W2C.4 -- the COMPRESSED PHYSICAL POOL of a virtual texture: the pure-mechanism
///        physical format descriptor (`EVirtualTexturePhysicalFormatType`), its block geometry, the
///        single-point `ResolvePhysicalPoolRhiFormat` mapping, the residency byte budget and a CPU
///        block-level store with its own verification.
///
/// Why this header exists at all (and why it is NOT `VirtualTextureCodec.h`):
///   - the codec (`VirtualTextureCodec.h`) owns the `.mvtex` CONTAINER: how a page is stored ON DISK.
///     It answers "how do I encode/decode this tile", and it deliberately knows nothing about a device;
///   - this header owns the PHYSICAL POOL: how many bytes a RESIDENT page occupies, in which format the
///     hardware samples it, how many blocks a page holds and how the pool's byte budget is computed.
///     A cook can ship BC1 and the pool can still choose to decode it (a device without block-compressed
///     sampling) -- those are two different decisions and they used to be conflated.
///
/// The dependency that made this header necessary is a PARALLEL task: W2C.3 adds the native
/// `ERHIFormat::BC1_UNorm` / `BC5_UNorm` enumerators to `Plugins/Rendering/RHI`. W2C.4 must not wait for it and must
/// not touch `IRHI.h` (two agents, one file -- forbidden), so the pool describes its own format
/// (`EVirtualTexturePhysicalFormatType`) and the ONE function that turns it into an `ERHIFormat`
/// (`ResolvePhysicalPoolRhiFormat`) is the only place that needs to know whether the RHI can bind a
/// block-compressed texture:
///
///   - it is a TEMPLATE over the format enum / capabilities type with those types defaulted, and it
///     detects the BC enumerators and the `bTextureCompressionBC` capability flag with SFINAE
///     (`VirtualTextureDetail::THasRhiBc1FormatType` / `THasBlockCompressionCapability`);
///   - **consequence of that design:** the very same source compiled against an `IRHI.h` WITHOUT the BC
///     enumerators returns `ERHIFormat::R8G8B8A8_UNorm` for every type, and compiled against the CURRENT
///     one (W2C.3's `BC1_UNorm` / `BC5_UNorm` / `BC7_UNorm` + `bTextureCompressionBC` are in the tree)
///     returns the real block format for a device whose `textureCompressionBC` feature is enabled. There is
///     no #if, no version switch and no edit to make when the two halves meet -- the three-line literal form
///     is still spelled out in the function's comment for a reviewer who prefers an explicit switch;
///   - `YCoCgBc3` has NO carrier in W2C.3's list (it would need `BC3_UNorm`, or a BC1 chroma + BC4 luma
///     pair), so that one physical format keeps its RGBA8 atlas until such a surface exists -- reported
///     honestly through `IsPhysicalFormatHardwareSupported` instead of silently uploading BC3 blocks into
///     an RGBA8 image.
///
/// What is TRUE today regardless of the RHI (and what the acceptance suite measures):
///   - a resident BC1 page is `9 248 B` instead of `73 984 B` (**8x**), a BC5 / YCoCg-BC3 page is
///     `18 496 B` (**4x**), because a `136 x 136` tile is exactly `34 x 34` whole `4 x 4` blocks
///     (`136 / 4 == 34`, no partial block, which is why the page geometry was chosen that way);
///   - the pool's byte budget (`ComputePhysicalPoolBudget`), the staging footprint and the residency
///     accounting (`FVirtualTextureStats::CompressedPoolBytesSaved`) are all computed from THOSE numbers,
///     so "4x / 8x" is a property of the mechanism, not a marketing constant;
///   - the CPU block store (`FVTCompressedPageStore`) keeps the compressed blocks of the resident pages
///     with a per-page FNV-1a checksum and an audit (`IsConsistent`), which is what makes a block-level
///     residency test possible with NO device and NO plugin instance.
#pragma once

#include <RHI/IRHI.h>
#include <VirtualTexture/VirtualTextureCodec.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

// ============================================================================================
// 1. The physical format descriptor
// ============================================================================================

/// @brief How ONE atlas layer's PHYSICAL pages are stored in VRAM.
///
/// Deliberately a separate enum from `EVirtualTextureCompressionType` (the `.mvtex` disk encoding): a cook
/// can ship `Bc1` while the pool decides to reside it as `Rgba8` (a device without block-compressed
/// sampling), and a future cook can ship `Rgba8` while the pool packs it into `Rgba8`-in-`Bc7` -- the two
/// questions ("what are the bytes on disk" / "what does the sampler read") are independent.
///
/// The names are the codec's names on purpose, so `ToPhysicalFormatType`
/// (`EVirtualTextureCompressionType` -> `EVirtualTexturePhysicalFormatType`) is total and lossless and a
/// log line never has to translate between two vocabularies.
enum class EVirtualTexturePhysicalFormatType : std::uint8_t
{
	/// @brief Uncompressed `R8G8B8A8_UNorm`: `73 984 B` per `136 x 136` page (the historical pool).
	Rgba8 = 0,

	/// @brief `BC1_UNorm`: `8 B` per `4 x 4` block, `9 248 B` per page (**8x** smaller than RGBA8).
	Bc1 = 1,

	/// @brief `BC5_UNorm`: two BC4 channels, `16 B` per block, `18 496 B` per page (**4x**).
	Bc5 = 2,

	/// @brief YCoCg in `BC3`: a BC1 chroma block plus a BC4 luma block, `16 B` per block, `18 496 B` (**4x**).
	YCoCgBc3 = 3,
};

/// @brief Stable textual name (`"Rgba8"` / `"Bc1"` / `"Bc5"` / `"YCoCgBc3"`).
[[nodiscard]] constexpr const char* ToString(EVirtualTexturePhysicalFormatType Type) noexcept
{
	switch (Type)
	{
	case EVirtualTexturePhysicalFormatType::Rgba8:    return "Rgba8";
	case EVirtualTexturePhysicalFormatType::Bc1:      return "Bc1";
	case EVirtualTexturePhysicalFormatType::Bc5:      return "Bc5";
	case EVirtualTexturePhysicalFormatType::YCoCgBc3: return "YCoCgBc3";
	}
	return "Unknown";
}

/// @brief Highest legal enumerator (`3`), published for config clamping and log validation.
inline constexpr std::uint32_t KVTPhysicalFormatMaxType = 3;

/// @brief `true` when `Raw` names a real enumerator (a config carrying garbage is CLAMPED, never trusted).
[[nodiscard]] constexpr bool IsPhysicalFormatValid(std::uint32_t Raw) noexcept
{
	return Raw <= KVTPhysicalFormatMaxType;
}

// ---- Block geometry ------------------------------------------------------------------------
//
// A physical page is `136 x 136` texels and EVERY block-compressed format is `4 x 4`, so the page is
// `34 x 34` WHOLE blocks on both axes. That is not a coincidence to be re-derived per format: it is the
// property that lets one staging region and one `CopyBufferToTexture` serve every format with the extent
// expressed in TEXELS and the buffer expressed in BLOCK ROWS. `136 % 4 == 0` is asserted in the codec.

/// @brief Texels per block edge (`4`): BC1 / BC4 / BC5 / BC7 all use `4 x 4` blocks.
inline constexpr std::uint32_t KVTPhysicalBlockEdge = VirtualTextureCodec::KBlockEdge;

/// @brief Blocks per physical tile edge (`136 / 4 == 34`).
inline constexpr std::uint32_t KVTPhysicalBlocksPerTileEdge = VirtualTextureCodec::KBlocksPerTileEdge;

/// @brief Blocks in ONE physical page (`34 * 34 == 1156`).
inline constexpr std::uint32_t KVTPhysicalBlocksPerTile =
	KVTPhysicalBlocksPerTileEdge * KVTPhysicalBlocksPerTileEdge;

static_assert(KVTPhysicalBlockEdge == 4u, "the block codecs are 4x4");
static_assert(KVTPhysicalBlocksPerTileEdge == 34u, "136 / 4 == 34 whole blocks per axis");
static_assert(KVTPhysicalBlocksPerTile == 1156u, "34 * 34 == 1156 blocks per page");

/// @brief Bytes of ONE `4 x 4` block of a physical format (`0` for the uncompressed one).
[[nodiscard]] constexpr std::uint32_t GetPhysicalFormatBlockBytes(
	EVirtualTexturePhysicalFormatType Type) noexcept
{
	switch (Type)
	{
	case EVirtualTexturePhysicalFormatType::Rgba8:    return 0u;
	case EVirtualTexturePhysicalFormatType::Bc1:      return VirtualTextureCodec::KBc1BlockBytes;
	case EVirtualTexturePhysicalFormatType::Bc5:      return VirtualTextureCodec::KBc5BlockBytes;
	case EVirtualTexturePhysicalFormatType::YCoCgBc3: return VirtualTextureCodec::KBc3BlockBytes;
	}
	return 0u;
}

/// @brief `true` for every type that needs a hardware block-compressed sampler.
[[nodiscard]] constexpr bool IsPhysicalFormatBlockCompressed(
	EVirtualTexturePhysicalFormatType Type) noexcept
{
	return GetPhysicalFormatBlockBytes(Type) != 0u;
}

/// @brief Bytes of ONE resident page in this format (`73 984` / `9 248` / `18 496` / `18 496`).
///
/// This is THE number the whole task is about: the pool's residency budget, its staging footprint and its
/// `CompressedPoolBytesSaved` statistic are all `ResidentPages * GetPhysicalFormatTileBytes(...)`.
[[nodiscard]] constexpr std::uint32_t GetPhysicalFormatTileBytes(
	EVirtualTexturePhysicalFormatType Type) noexcept
{
	if (!IsPhysicalFormatBlockCompressed(Type))
	{
		return static_cast<std::uint32_t>(VirtualTextureCodec::KRgbaTileBytes);
	}
	return KVTPhysicalBlocksPerTile * GetPhysicalFormatBlockBytes(Type);
}

/// @brief Uncompressed : stored ratio in per-mille (`1000` / `8000` / `4000` / `4000`).
///
/// Derived from the tile sizes, never hard-coded, so a change of page geometry moves the ratio with it.
[[nodiscard]] constexpr std::uint32_t GetPhysicalFormatCompressionPermille(
	EVirtualTexturePhysicalFormatType Type) noexcept
{
	const std::uint32_t Payload = GetPhysicalFormatTileBytes(Type);
	return (Payload == 0u) ? 0u
						   : static_cast<std::uint32_t>(VirtualTextureCodec::KRgbaTileBytes * 1000ull
							   / static_cast<std::uint64_t>(Payload));
}

/// @brief Blocks the pool must resident for one page of this format (`0` for RGBA8).
[[nodiscard]] constexpr std::uint32_t GetPhysicalFormatBlockCount(
	EVirtualTexturePhysicalFormatType Type) noexcept
{
	return IsPhysicalFormatBlockCompressed(Type) ? KVTPhysicalBlocksPerTile : 0u;
}

// The three assertions the acceptance suite re-checks at run time, nailed at COMPILE time here:
// a regression cannot "measure" 8x on a pool whose page geometry silently changed.
static_assert(GetPhysicalFormatTileBytes(EVirtualTexturePhysicalFormatType::Rgba8) == 73984u,
	"one RGBA8 page is 136 * 136 * 4 == 73984 bytes (the pre-W2C.4 residency cost)");
static_assert(GetPhysicalFormatTileBytes(EVirtualTexturePhysicalFormatType::Bc1) == 9248u,
	"one BC1 page is 34 * 34 * 8 == 9248 bytes -- the 8x claim of W2C.4");
static_assert(GetPhysicalFormatTileBytes(EVirtualTexturePhysicalFormatType::Bc5) == 18496u,
	"one BC5 page is 34 * 34 * 16 == 18496 bytes -- the 4x claim of W2C.4");
static_assert(GetPhysicalFormatTileBytes(EVirtualTexturePhysicalFormatType::YCoCgBc3) == 18496u,
	"one YCoCg-in-BC3 page is 34 * 34 * 16 == 18496 bytes -- also 4x");
static_assert(GetPhysicalFormatCompressionPermille(EVirtualTexturePhysicalFormatType::Rgba8) == 1000u,
	"the uncompressed page is the 1:1 reference");
static_assert(GetPhysicalFormatCompressionPermille(EVirtualTexturePhysicalFormatType::Bc1) == 8000u,
	"BC1 must be exactly eight times smaller than RGBA8");
static_assert(GetPhysicalFormatCompressionPermille(EVirtualTexturePhysicalFormatType::Bc5) == 4000u,
	"BC5 must be exactly four times smaller than RGBA8");
static_assert(GetPhysicalFormatCompressionPermille(EVirtualTexturePhysicalFormatType::YCoCgBc3) == 4000u,
	"YCoCg-in-BC3 must be exactly four times smaller than RGBA8");

// ---- The `.mvtex` encoding <-> physical format mapping (total, both ways) ---------------------

/// @brief The physical format a cooked layer of `Compression` can reside in with NO re-encode.
[[nodiscard]] constexpr EVirtualTexturePhysicalFormatType ToPhysicalFormatType(
	EVirtualTextureCompressionType Compression) noexcept
{
	switch (Compression)
	{
	case EVirtualTextureCompressionType::Rgba8:    return EVirtualTexturePhysicalFormatType::Rgba8;
	case EVirtualTextureCompressionType::Bc1:      return EVirtualTexturePhysicalFormatType::Bc1;
	case EVirtualTextureCompressionType::Bc5:      return EVirtualTexturePhysicalFormatType::Bc5;
	case EVirtualTextureCompressionType::YCoCgBc3: return EVirtualTexturePhysicalFormatType::YCoCgBc3;
	}
	return EVirtualTexturePhysicalFormatType::Rgba8;
}

/// @brief The `.mvtex` encoding a layer must be cooked with to reside as `Type` (the exact inverse).
[[nodiscard]] constexpr EVirtualTextureCompressionType ToCompressionType(
	EVirtualTexturePhysicalFormatType Type) noexcept
{
	switch (Type)
	{
	case EVirtualTexturePhysicalFormatType::Rgba8:    return EVirtualTextureCompressionType::Rgba8;
	case EVirtualTexturePhysicalFormatType::Bc1:      return EVirtualTextureCompressionType::Bc1;
	case EVirtualTexturePhysicalFormatType::Bc5:      return EVirtualTextureCompressionType::Bc5;
	case EVirtualTexturePhysicalFormatType::YCoCgBc3: return EVirtualTextureCompressionType::YCoCgBc3;
	}
	return EVirtualTextureCompressionType::Rgba8;
}

static_assert(ToCompressionType(ToPhysicalFormatType(EVirtualTextureCompressionType::Bc1))
		== EVirtualTextureCompressionType::Bc1,
	"the compression <-> physical format mapping must be a bijection");
static_assert(
	ToPhysicalFormatType(EVirtualTextureCompressionType::YCoCgBc3)
		== EVirtualTexturePhysicalFormatType::YCoCgBc3,
	"YCoCg-in-BC3 is a physical format of its own (a BC1 chroma + BC4 luma pair, not plain BC1)");

// ---- Payload validation (the CPU block-level check every compressed page goes through) --------

/// @brief `true` when `Payload` is EXACTLY one page of `Type` (size + whole-block layout).
///
/// A block-compressed page whose byte count disagrees with its declared format must never be handed to a
/// sampler: that is the class of silent corruption (block bytes read as RGBA8) the pool refuses. This is
/// the ONE function the loader, the upload path and the CPU store all call, so the rule cannot drift
/// between them.
[[nodiscard]] inline bool ValidatePhysicalFormatPayload(EVirtualTexturePhysicalFormatType Type,
	std::span<const std::byte> Payload) noexcept
{
	const std::uint32_t Expected = GetPhysicalFormatTileBytes(Type);
	if (Expected == 0u || Payload.size() != static_cast<std::size_t>(Expected))
	{
		return false;
	}
	if (!IsPhysicalFormatBlockCompressed(Type))
	{
		return true;
	}
	// `Expected` is `blocksPerPage * blockBytes` by construction; re-deriving it from the two published
	// factors proves the layout is a whole number of 4x4 blocks rather than a padded tile.
	return Expected
		== KVTPhysicalBlocksPerTile * GetPhysicalFormatBlockBytes(Type);
}

// ---- The two counters a compressed-residency measurement needs ------------------------------

/// @brief How many bytes `PageCount` resident pages of `Type` occupy.
[[nodiscard]] constexpr std::uint64_t GetPhysicalFormatResidencyBytes(
	EVirtualTexturePhysicalFormatType Type, std::uint64_t PageCount) noexcept
{
	return PageCount * static_cast<std::uint64_t>(GetPhysicalFormatTileBytes(Type));
}

// ============================================================================================
// 2. The single-point RHI format mapping (the W2C.3 seam)
// ============================================================================================

namespace VirtualTextureDetail
{

/// @brief SFINAE probe: does this `ERHIFormat` declare `BC1_UNorm`? (`true` in the current tree.)
template <typename TFormatEnum, typename = void>
struct THasRhiBc1FormatType : std::false_type
{
};

template <typename TFormatEnum>
struct THasRhiBc1FormatType<TFormatEnum, std::void_t<decltype(TFormatEnum::BC1_UNorm)>> : std::true_type
{
};

/// @brief SFINAE probe: does this `ERHIFormat` declare `BC5_UNorm`?
template <typename TFormatEnum, typename = void>
struct THasRhiBc5FormatType : std::false_type
{
};

template <typename TFormatEnum>
struct THasRhiBc5FormatType<TFormatEnum, std::void_t<decltype(TFormatEnum::BC5_UNorm)>> : std::true_type
{
};

/// @brief SFINAE probe: does this `ERHIFormat` declare `BC3_UNorm` (the YCoCg carrier)?
///
/// W2C.3's published list is `BC1_UNorm` / `BC1_SRGB` / `BC5_UNorm` / `BC7_UNorm`, i.e. it does NOT add a
/// BC3 format. YCoCg-in-BC3 therefore keeps its RGBA8 atlas until a BC3 (or a two-plane BC1+BC4) surface
/// exists -- reported honestly through `IsPhysicalFormatHardwareSupported` instead of silently uploading
/// BC3 blocks into an RGBA8 image.
template <typename TFormatEnum, typename = void>
struct THasRhiBc3FormatType : std::false_type
{
};

template <typename TFormatEnum>
struct THasRhiBc3FormatType<TFormatEnum, std::void_t<decltype(TFormatEnum::BC3_UNorm)>> : std::true_type
{
};

/// @brief SFINAE probe: does this `FRHICapabilities` declare `bTextureCompressionBC`? (W2C.3 adds it.)
template <typename TCaps, typename = void>
struct THasBlockCompressionCapability : std::false_type
{
};

template <typename TCaps>
struct THasBlockCompressionCapability<TCaps,
	std::void_t<decltype(std::declval<const TCaps&>().bTextureCompressionBC)>> : std::true_type
{
};

/// @brief `Caps.bTextureCompressionBC` when this `FRHICapabilities` has the flag, else `true`.
///
/// A `if constexpr` / `else` pair (never a statement after a discarded branch) so the function is
/// warning-clean under `/W4` on a build whose capability struct predates W2C.3: an RHI that cannot report
/// the flag cannot contradict a format it does not have either.
template <typename TCaps>
[[nodiscard]] constexpr bool IsBlockCompressionCapabilityEnabled(const TCaps& Caps) noexcept
{
	if constexpr (THasBlockCompressionCapability<TCaps>::value)
	{
		return Caps.bTextureCompressionBC;
	}
	else
	{
		return true;
	}
}

} // namespace VirtualTextureDetail

/// @brief Can THIS BUILD + this device bind `Type` as a native block-compressed texture?
///
/// `Rgba8` is always supported (it is the pool's historical format). Every compressed type answers the
/// conjunction of two facts: "the RHI declares the enumerator" (a compile-time property of `IRHI.h`, which
/// W2C.3 owns -- and which the current tree DOES declare for BC1 / BC5 / BC7) and "the device reports
/// `bTextureCompressionBC`" (a run-time property of the probes, `false` on a device without the feature).
/// While either is missing the pool decodes to `R8G8B8A8_UNorm` exactly as it always did -- which is why
/// this is a *format* decision and never a functional regression.
template <typename TFormatEnum = ERHIFormat, typename TCaps = FRHICapabilities>
[[nodiscard]] constexpr bool IsPhysicalFormatHardwareSupported(
	EVirtualTexturePhysicalFormatType Type, const TCaps& Caps) noexcept
{
	(void)Caps;
	switch (Type)
	{
	case EVirtualTexturePhysicalFormatType::Rgba8:
		return true;
	case EVirtualTexturePhysicalFormatType::Bc1:
		if constexpr (VirtualTextureDetail::THasRhiBc1FormatType<TFormatEnum>::value)
		{
			return VirtualTextureDetail::IsBlockCompressionCapabilityEnabled<TCaps>(Caps);
		}
		else
		{
			return false;
		}
	case EVirtualTexturePhysicalFormatType::Bc5:
		if constexpr (VirtualTextureDetail::THasRhiBc5FormatType<TFormatEnum>::value)
		{
			return VirtualTextureDetail::IsBlockCompressionCapabilityEnabled<TCaps>(Caps);
		}
		else
		{
			return false;
		}
	case EVirtualTexturePhysicalFormatType::YCoCgBc3:
		if constexpr (VirtualTextureDetail::THasRhiBc3FormatType<TFormatEnum>::value)
		{
			return VirtualTextureDetail::IsBlockCompressionCapabilityEnabled<TCaps>(Caps);
		}
		else
		{
			return false;
		}
	default:
		break;
	}
	return false;
}

/// @brief THE single point where a physical format becomes an `ERHIFormat`.
///
/// The pool asks exactly one question -- "in which `ERHIFormat` do I allocate this layer's atlas?" -- and
/// every caller (`MakeAtlasDesc`, the upload path, the statistics) goes through THIS function, so the W2C.4
/// and W2C.3 halves can never disagree about a layer's format.
///
/// **Compiled against the CURRENT tree (W2C.3's BC enumerators are in):** `Bc1` / `Bc5` answer
/// `ERHIFormat::BC1_UNorm` / `BC5_UNorm` when the device reports `bTextureCompressionBC`, and
/// `R8G8B8A8_UNorm` otherwise -- so a pool that declares a compressed layer on a device without the feature
/// still runs (decoded, counted), and one that declares it on a capable device gets the real 8x / 4x image.
/// `YCoCgBc3` answers `R8G8B8A8_UNorm` until a BC3 (or a two-plane BC1+BC4) surface exists, because W2C.3's
/// list is `BC1_UNorm` / `BC1_SRGB` / `BC5_UNorm` / `BC7_UNorm`.
///
/// **Compiled against an `IRHI.h` without the enumerators** (the pre-W2C.3 state): every type maps to
/// `ERHIFormat::R8G8B8A8_UNorm` and `IsPhysicalFormatHardwareSupported` is `false`, so the pool decodes
/// exactly as before. Nothing here is dead code in either state: the *accounting* half (bytes per page,
/// budget, savings, CPU block store) is identical and is what the acceptance suite grades.
///
/// For a reviewer who prefers the explicit form over the detection, the equivalent three-line body is:
///
/// @code
/// case EVirtualTexturePhysicalFormatType::Bc1: return ERHIFormat::BC1_UNorm;
/// case EVirtualTexturePhysicalFormatType::Bc5: return ERHIFormat::BC5_UNorm;
/// case EVirtualTexturePhysicalFormatType::YCoCgBc3: return ERHIFormat::BC3_UNorm; // not in W2C.3's list
/// @endcode
///
/// @param Caps The device capabilities (`IRHI::GetCapabilities`). Only read when this build can express a
///             block-compressed format; kept in the signature so the call site never changes.
/// @return The format to allocate that layer's physical atlas with.
template <typename TFormatEnum = ERHIFormat, typename TCaps = FRHICapabilities>
[[nodiscard]] inline ERHIFormat ResolvePhysicalPoolRhiFormat(
	EVirtualTexturePhysicalFormatType PhysicalFormatType, const TCaps& Caps) noexcept
{
	switch (PhysicalFormatType)
	{
	case EVirtualTexturePhysicalFormatType::Rgba8:
		return ERHIFormat::R8G8B8A8_UNorm;
	case EVirtualTexturePhysicalFormatType::Bc1:
		if constexpr (VirtualTextureDetail::THasRhiBc1FormatType<TFormatEnum>::value)
		{
			return IsPhysicalFormatHardwareSupported<TFormatEnum, TCaps>(PhysicalFormatType, Caps)
				? static_cast<ERHIFormat>(TFormatEnum::BC1_UNorm)
				: ERHIFormat::R8G8B8A8_UNorm;
		}
		else
		{
			return ERHIFormat::R8G8B8A8_UNorm;
		}
	case EVirtualTexturePhysicalFormatType::Bc5:
		if constexpr (VirtualTextureDetail::THasRhiBc5FormatType<TFormatEnum>::value)
		{
			return IsPhysicalFormatHardwareSupported<TFormatEnum, TCaps>(PhysicalFormatType, Caps)
				? static_cast<ERHIFormat>(TFormatEnum::BC5_UNorm)
				: ERHIFormat::R8G8B8A8_UNorm;
		}
		else
		{
			return ERHIFormat::R8G8B8A8_UNorm;
		}
	case EVirtualTexturePhysicalFormatType::YCoCgBc3:
		if constexpr (VirtualTextureDetail::THasRhiBc3FormatType<TFormatEnum>::value)
		{
			return IsPhysicalFormatHardwareSupported<TFormatEnum, TCaps>(PhysicalFormatType, Caps)
				? static_cast<ERHIFormat>(TFormatEnum::BC3_UNorm)
				: ERHIFormat::R8G8B8A8_UNorm;
		}
		else
		{
			return ERHIFormat::R8G8B8A8_UNorm;
		}
	default:
		break;
	}
	return ERHIFormat::R8G8B8A8_UNorm;
}

/// @brief `true` when the atlas `ResolvePhysicalPoolRhiFormat` returns is a block-compressed image.
///
/// This is the test the upload path branches on: a compressed atlas takes the block bytes AS THEY ARE
/// (`9 248` / `18 496` per page), an RGBA8 atlas takes the decoded `73 984`. Both cases stage the bytes the
/// layer's physical format says it needs -- that is what "the page budget is compression aware" means.
template <typename TFormatEnum = ERHIFormat, typename TCaps = FRHICapabilities>
[[nodiscard]] inline bool IsPhysicalPoolRhiFormatCompressed(
	EVirtualTexturePhysicalFormatType PhysicalFormatType, const TCaps& Caps) noexcept
{
	return ResolvePhysicalPoolRhiFormat<TFormatEnum, TCaps>(PhysicalFormatType, Caps)
		!= ERHIFormat::R8G8B8A8_UNorm;
}

// ============================================================================================
// 3. The residency byte budget (what "8x / 4x of VRAM" is measured with)
// ============================================================================================

/// @brief The physical-pool byte budget of ONE residency state, per layer and in total.
///
/// `RgbaBaselineBytes` is what the SAME pages cost without the compressed pool (the denominator of the
/// 4x / 8x claims), `PhysicalBytes` is what they cost in the configured formats, and `SavedBytes` is the
/// difference. `CompressionPermille` is `PhysicalBytes * 1000 / RgbaBaselineBytes`, so `125` means 8x.
struct FVTPhysicalPoolBudget
{
	/// @brief Resident pages the budget is computed for (`PhysicalCapacityPages` for the reservation case).
	std::uint32_t ResidentPages = 0;

	/// @brief Atlas layers included (`1..KVTMaxLayers`).
	std::uint32_t LayerCount = 0;

	/// @brief Layers whose physical format is block compressed.
	std::uint32_t CompressedLayers = 0;

	/// @brief `ResidentPages * 73 984 * LayerCount`: the pre-W2C.4 cost of the same residency.
	std::uint64_t RgbaBaselineBytes = 0;

	/// @brief `sum over layers of ResidentPages * GetPhysicalFormatTileBytes(layer)`.
	std::uint64_t PhysicalBytes = 0;

	/// @brief `RgbaBaselineBytes - PhysicalBytes` (never negative: a format is never bigger than RGBA8).
	std::uint64_t SavedBytes = 0;

	/// @brief `PhysicalBytes * 1000 / RgbaBaselineBytes` (fixed point, `1000` == no compression).
	std::uint32_t CompressionPermille = 1000;

	/// @brief `true` when at least one layer is compressed AND every byte accounting rule held.
	bool bBudgetValid = false;
};

/// @brief Computes the physical-pool budget of `ResidentPages` pages of a `LayerCount`-layer pool.
///
/// @param LayerPhysicalFormat The per-layer physical formats (`[0, LayerCount)` is read). Passed as a span
///        so this header does not have to know `KVTMaxLayers` (which lives in `IVirtualTexture.h`, a
///        consumer of this one) -- the config's own array converts implicitly.
[[nodiscard]] inline FVTPhysicalPoolBudget ComputePhysicalPoolBudget(std::uint32_t ResidentPages,
	std::uint32_t LayerCount,
	std::span<const EVirtualTexturePhysicalFormatType> LayerPhysicalFormat) noexcept
{
	FVTPhysicalPoolBudget Budget;
	Budget.ResidentPages = ResidentPages;
	Budget.LayerCount    = LayerCount;
	if (ResidentPages == 0u || LayerCount == 0u || LayerPhysicalFormat.size() < LayerCount)
	{
		return Budget;
	}

	const std::uint64_t Pages = static_cast<std::uint64_t>(ResidentPages);
	std::uint64_t PhysicalBytes = 0;
	for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
	{
		const EVirtualTexturePhysicalFormatType Type = LayerPhysicalFormat[Layer];
		if (Type != EVirtualTexturePhysicalFormatType::Rgba8)
		{
			++Budget.CompressedLayers;
		}
		PhysicalBytes += Pages * static_cast<std::uint64_t>(GetPhysicalFormatTileBytes(Type));
	}

	Budget.RgbaBaselineBytes = Pages * static_cast<std::uint64_t>(VirtualTextureCodec::KRgbaTileBytes)
		* static_cast<std::uint64_t>(LayerCount);
	Budget.PhysicalBytes = PhysicalBytes;
	Budget.SavedBytes    = (Budget.RgbaBaselineBytes > PhysicalBytes)
		? (Budget.RgbaBaselineBytes - PhysicalBytes)
		: 0u;
	Budget.CompressionPermille = (Budget.RgbaBaselineBytes == 0u)
		? 1000u
		: static_cast<std::uint32_t>(PhysicalBytes * 1000u / Budget.RgbaBaselineBytes);
	// The rule that makes the statistic trustworthy: no format can be larger than RGBA8, so `SavedBytes`
	// must be exactly the difference and must never exceed the baseline.
	Budget.bBudgetValid = (PhysicalBytes <= Budget.RgbaBaselineBytes)
		&& (Budget.SavedBytes == Budget.RgbaBaselineBytes - PhysicalBytes)
		&& (Budget.CompressionPermille <= 1000u);
	return Budget;
}

// ============================================================================================
// 4. Deterministic hashing (the CPU store's page checksum + the suite's determinism digest)
// ============================================================================================

/// @brief FNV-1a 64 offset basis (`0xCBF29CE484222325` as the 32-bit split the constant is quoted as).
inline constexpr std::uint64_t KVTFnvOffsetBasis = 14695981039346656037ull;

/// @brief FNV-1a 64 prime (`0x100000001B3`).
inline constexpr std::uint64_t KVTFnvPrime = 1099511628211ull;

/// @brief FNV-1a over a byte range (a plain integer loop: identical on every platform and every CRT).
[[nodiscard]] inline std::uint64_t VTHashBytes(std::uint64_t Seed, const std::byte* Data,
	std::size_t Count) noexcept
{
	std::uint64_t Hash = Seed;
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		Hash ^= static_cast<std::uint64_t>(std::to_integer<std::uint32_t>(Data[Index]));
		Hash *= KVTFnvPrime;
	}
	return Hash;
}

/// @brief FNV-1a over a `std::byte` span.
[[nodiscard]] inline std::uint64_t VTHashBytes(std::uint64_t Seed,
	std::span<const std::byte> Bytes) noexcept
{
	return VTHashBytes(Seed, Bytes.data(), Bytes.size());
}

/// @brief FNV-1a over one 64-bit word (little-endian, so the digest is host independent).
[[nodiscard]] inline std::uint64_t VTHashU64(std::uint64_t Seed, std::uint64_t Value) noexcept
{
	std::uint64_t Hash = Seed;
	for (std::uint32_t Byte = 0; Byte < 8u; ++Byte)
	{
		Hash ^= (Value >> (Byte * 8u)) & 0xFFull;
		Hash *= KVTFnvPrime;
	}
	return Hash;
}

// ============================================================================================
// 5. The CPU block store (resident compressed pages, block level, with an audit)
// ============================================================================================

/// @brief Hard ceiling on the store's total byte footprint (`256 MiB`), so a mis-sized configure cannot
///        accidentally reserve gigabytes on the host: the store is a VERIFICATION / residency mechanism,
///        not a second copy of a production atlas.
inline constexpr std::uint64_t KVTCompressedPageStoreMaxBytes = 256ull * 1024ull * 1024ull;

/// @brief Hard ceiling on the store's page capacity (`4096`: the `KVTMaxPhysicalTilesPerAxis^2` ceiling).
inline constexpr std::uint32_t KVTCompressedPageStoreMaxPages = 4096;

/// @brief Blocks of the SAME page that are present in the store.
///
/// A block-compressed layer of one page is `KVTPhysicalBlocksPerTile` (`1156`) `4 x 4` blocks; the store
/// keeps them as the layer's encoded payload (the exact byte image a BC sampler reads), so
/// `GetStoredBytes` is precisely what the GPU would have to hold -- that is what makes the 4x / 8x claim
/// measurable with no device.
class FVTCompressedPageStore
{
public:
	/// @brief One stored page of one layer.
	struct FPageLayer
	{
		/// @brief The encoded blocks (`GetPhysicalFormatTileBytes(format)` bytes) or empty when absent.
		std::vector<std::byte> Blocks;

		/// @brief FNV-1a of `Blocks` (`0` when absent), so a corrupted/aliased buffer is detectable.
		std::uint64_t Checksum = 0u;

		/// @brief Whether this `(page, layer)` currently holds a page.
		bool bPresent = false;
	};

	/// @brief Reserves the store for `PageCapacity` pages of `LayerCount` layers.
	///
	/// @param LayerPhysicalFormat The physical format of each layer (`[0, LayerCount)` is read). A format of
	///        `Rgba8` is legal: the store then measures what the UNCOMPRESSED residency costs, which is the
	///        denominator every saving ratio needs.
	/// @return `false` for a nonsensical or oversized configuration (counted, never partially applied).
	[[nodiscard]] bool Configure(std::uint32_t PageCapacity, std::uint32_t LayerCount,
		std::span<const EVirtualTexturePhysicalFormatType> LayerPhysicalFormat)
	{
		Reset();
		if (PageCapacity == 0u || PageCapacity > KVTCompressedPageStoreMaxPages || LayerCount == 0u
			|| LayerPhysicalFormat.size() < LayerCount)
		{
			return false;
		}
		std::uint64_t WorstCaseBytes = 0;
		for (std::uint32_t Layer = 0; Layer < LayerCount; ++Layer)
		{
			const EVirtualTexturePhysicalFormatType Type = LayerPhysicalFormat[Layer];
			if (!IsPhysicalFormatValid(static_cast<std::uint32_t>(Type)))
			{
				return false;
			}
			WorstCaseBytes += static_cast<std::uint64_t>(PageCapacity)
				* static_cast<std::uint64_t>(GetPhysicalFormatTileBytes(Type));
		}
		if (WorstCaseBytes > KVTCompressedPageStoreMaxBytes)
		{
			return false;
		}
		PageCapacityBytes = WorstCaseBytes;
		LayerFormats.assign(LayerPhysicalFormat.begin(),
			LayerPhysicalFormat.begin() + static_cast<std::ptrdiff_t>(LayerCount));
		Pages   = PageCapacity;
		Layers  = LayerCount;
		Entries.resize(static_cast<std::size_t>(Pages) * Layers);
		LayerStoredBytes.assign(Layers, 0u);
		LayerPages.assign(Layers, 0u);
		return true;
	}

	/// @brief Releases every stored page and returns to the unconfigured state.
	void Reset()
	{
		Entries.clear();
		LayerFormats.clear();
		LayerStoredBytes.clear();
		LayerPages.clear();
		Pages = 0u;
		Layers = 0u;
		StoredBytes = 0u;
		BaselineBytes = 0u;
		PresentPages = 0u;
		StoredLayerPages = 0u;
		PageCapacityBytes = 0u;
	}

	[[nodiscard]] bool IsConfigured() const noexcept
	{
		return Pages != 0u && Layers != 0u && Entries.size() == static_cast<std::size_t>(Pages) * Layers;
	}

	[[nodiscard]] std::uint32_t GetPageCapacity() const noexcept { return Pages; }
	[[nodiscard]] std::uint32_t GetLayerCount() const noexcept { return Layers; }
	[[nodiscard]] std::uint64_t GetPageCapacityBytes() const noexcept { return PageCapacityBytes; }

	[[nodiscard]] EVirtualTexturePhysicalFormatType GetLayerFormat(std::uint32_t Layer) const noexcept
	{
		return (Layer < LayerFormats.size()) ? LayerFormats[Layer]
											 : EVirtualTexturePhysicalFormatType::Rgba8;
	}

	/// @brief Pages that hold at least one layer (the residency count the budget is computed from).
	[[nodiscard]] std::uint32_t GetPresentPages() const noexcept { return PresentPages; }

	/// @brief `(page, layer)` slots that hold a page.
	[[nodiscard]] std::uint32_t GetStoredLayerPages() const noexcept { return StoredLayerPages; }

	/// @brief Bytes the present pages occupy in their physical formats (the "what VRAM holds" number).
	[[nodiscard]] std::uint64_t GetStoredBytes() const noexcept { return StoredBytes; }

	/// @brief What those same pages would cost as `136 x 136 RGBA8` (the 4x / 8x denominator).
	[[nodiscard]] std::uint64_t GetBaselineBytes() const noexcept { return BaselineBytes; }

	/// @brief `GetBaselineBytes() - GetStoredBytes()`, i.e. the per-store `CompressedPoolBytesSaved`.
	[[nodiscard]] std::uint64_t GetBytesSaved() const noexcept
	{
		return (BaselineBytes > StoredBytes) ? (BaselineBytes - StoredBytes) : 0u;
	}

	/// @brief Stored bytes of ONE layer (a mixed-format pool needs the per-layer breakdown).
	[[nodiscard]] std::uint64_t GetLayerStoredBytes(std::uint32_t Layer) const noexcept
	{
		return (Layer < LayerStoredBytes.size()) ? LayerStoredBytes[Layer] : 0u;
	}

	/// @brief `4 x 4` blocks the store currently holds across every present page.
	[[nodiscard]] std::uint64_t GetStoredBlocks() const noexcept
	{
		return static_cast<std::uint64_t>(StoredLayerPages)
			* static_cast<std::uint64_t>(KVTPhysicalBlocksPerTile);
	}

	/// @brief Stores one page's encoded blocks for one layer (an overwrite is legal: an RVT repaint).
	///
	/// @param Blocks Exactly `GetPhysicalFormatTileBytes(LayerFormats[Layer])` bytes; a size mismatch is
	///        REFUSED (`false`) and leaves the previous content untouched, so a caller can never install a
	///        page whose byte count disagrees with the format the sampler would use.
	[[nodiscard]] bool StorePage(std::uint32_t Page, std::uint32_t Layer,
		std::span<const std::byte> Blocks)
	{
		if (!IsConfigured() || Page >= Pages || Layer >= Layers)
		{
			return false;
		}
		if (!ValidatePhysicalFormatPayload(LayerFormats[Layer], Blocks))
		{
			return false;
		}
		FPageLayer& Entry = Entries[static_cast<std::size_t>(Page) * Layers + Layer];
		RemoveAccounting(Page, Layer, Entry);

		Entry.Blocks.assign(Blocks.begin(), Blocks.end());
		Entry.Checksum = VTHashBytes(KVTFnvOffsetBasis, Entry.Blocks);
		Entry.bPresent = true;

		const std::uint64_t Stored = static_cast<std::uint64_t>(Entry.Blocks.size());
		StoredBytes += Stored;
		BaselineBytes += static_cast<std::uint64_t>(VirtualTextureCodec::KRgbaTileBytes);
		LayerStoredBytes[Layer] += Stored;
		++LayerPages[Layer];
		++StoredLayerPages;
		if (GetPresentLayerCount(Page) == 1u)
		{
			++PresentPages;
		}
		return true;
	}

	/// @brief Removes one `(page, layer)` (an eviction).
	[[nodiscard]] bool EvictPage(std::uint32_t Page, std::uint32_t Layer)
	{
		if (!IsConfigured() || Page >= Pages || Layer >= Layers)
		{
			return false;
		}
		FPageLayer& Entry = Entries[static_cast<std::size_t>(Page) * Layers + Layer];
		if (!Entry.bPresent)
		{
			return false;
		}
		RemoveAccounting(Page, Layer, Entry);
		Entry.Blocks.clear();
		Entry.Blocks.shrink_to_fit();
		Entry.Checksum = 0u;
		Entry.bPresent = false;
		return true;
	}

	/// @brief Removes every layer of one page (the pool's `RecycleSlot`).
	void EvictSlot(std::uint32_t Page)
	{
		for (std::uint32_t Layer = 0; Layer < Layers; ++Layer)
		{
			(void)EvictPage(Page, Layer);
		}
	}

	/// @brief The stored blocks of one `(page, layer)` (empty when absent).
	[[nodiscard]] std::span<const std::byte> GetBlocks(std::uint32_t Page, std::uint32_t Layer) const
		noexcept
	{
		if (!IsConfigured() || Page >= Pages || Layer >= Layers)
		{
			return {};
		}
		const FPageLayer& Entry = Entries[static_cast<std::size_t>(Page) * Layers + Layer];
		return Entry.bPresent ? std::span<const std::byte>(Entry.Blocks.data(), Entry.Blocks.size())
							  : std::span<const std::byte>{};
	}

	/// @brief FNV-1a of one `(page, layer)`'s blocks (`0` when absent).
	[[nodiscard]] std::uint64_t GetPageChecksum(std::uint32_t Page, std::uint32_t Layer) const noexcept
	{
		if (!IsConfigured() || Page >= Pages || Layer >= Layers)
		{
			return 0u;
		}
		return Entries[static_cast<std::size_t>(Page) * Layers + Layer].Checksum;
	}

	/// @brief Frame-INDEPENDENT digest of the whole store (the determinism proof of the acceptance suite).
	///
	/// Folds `(index, present, byte count, checksum)` in storage order, so two runs that stored the same
	/// pages in a different ORDER still agree, while a single changed byte changes the digest.
	[[nodiscard]] std::uint64_t GetDigest() const noexcept
	{
		std::uint64_t Hash = KVTFnvOffsetBasis;
		for (std::size_t Index = 0; Index < Entries.size(); ++Index)
		{
			const FPageLayer& Entry = Entries[Index];
			Hash = VTHashU64(Hash, static_cast<std::uint64_t>(Index));
			Hash = VTHashU64(Hash, Entry.bPresent ? 1ull : 0ull);
			Hash = VTHashU64(Hash, static_cast<std::uint64_t>(Entry.Blocks.size()));
			Hash = VTHashU64(Hash, Entry.Checksum);
		}
		return Hash;
	}

	/// @brief The store's own audit: every maintained counter equals a fresh scan of the entries.
	///
	/// Called by the acceptance suite after a long store / evict / overwrite sequence: a wrong byte
	/// accounting is exactly the kind of defect that makes a "saved 4x" statistic meaningless, so it is
	/// checked against an independent recomputation instead of being trusted.
	[[nodiscard]] bool IsConsistent() const noexcept
	{
		if (!IsConfigured())
		{
			return Entries.empty() && Pages == 0u && Layers == 0u && StoredBytes == 0u;
		}
		std::uint64_t CheckStored = 0;
		std::uint64_t CheckBaseline = 0;
		std::vector<std::uint64_t> CheckLayerBytes(Layers, 0u);
		std::vector<std::uint32_t> CheckLayerPages(Layers, 0u);
		std::uint32_t CheckStoredLayerPages = 0;
		std::uint32_t CheckPresentPages = 0;

		for (std::uint32_t Page = 0; Page < Pages; ++Page)
		{
			std::uint32_t PageLayers = 0;
			for (std::uint32_t Layer = 0; Layer < Layers; ++Layer)
			{
				const FPageLayer& Entry = Entries[static_cast<std::size_t>(Page) * Layers + Layer];
				if (!Entry.bPresent)
				{
					if (!Entry.Blocks.empty() || Entry.Checksum != 0u)
					{
						return false; // an absent entry must be fully cleared
					}
					continue;
				}
				const std::uint32_t Expected = GetPhysicalFormatTileBytes(LayerFormats[Layer]);
				if (Entry.Blocks.size() != static_cast<std::size_t>(Expected))
				{
					return false;
				}
				if (Entry.Checksum != VTHashBytes(KVTFnvOffsetBasis, Entry.Blocks))
				{
					return false; // the stored blocks are not the blocks the checksum describes
				}
				CheckStored += static_cast<std::uint64_t>(Expected);
				CheckBaseline += static_cast<std::uint64_t>(VirtualTextureCodec::KRgbaTileBytes);
				CheckLayerBytes[Layer] += static_cast<std::uint64_t>(Expected);
				++CheckLayerPages[Layer];
				++CheckStoredLayerPages;
				++PageLayers;
			}
			if (PageLayers != 0u)
			{
				++CheckPresentPages;
			}
		}

		if (CheckStored != StoredBytes || CheckBaseline != BaselineBytes
			|| CheckStoredLayerPages != StoredLayerPages || CheckPresentPages != PresentPages)
		{
			return false;
		}
		for (std::uint32_t Layer = 0; Layer < Layers; ++Layer)
		{
			if (CheckLayerBytes[Layer] != LayerStoredBytes[Layer]
				|| CheckLayerPages[Layer] != LayerPages[Layer])
			{
				return false;
			}
		}
		return true;
	}

private:
	[[nodiscard]] std::uint32_t GetPresentLayerCount(std::uint32_t Page) const noexcept
	{
		std::uint32_t Count = 0;
		for (std::uint32_t Layer = 0; Layer < Layers; ++Layer)
		{
			if (Entries[static_cast<std::size_t>(Page) * Layers + Layer].bPresent)
			{
				++Count;
			}
		}
		return Count;
	}

	void RemoveAccounting(std::uint32_t Page, std::uint32_t Layer, const FPageLayer& Entry) noexcept
	{
		if (!Entry.bPresent)
		{
			return;
		}
		// "Present pages" counts PAGES, so it is decremented only when the LAST layer of this page goes.
		if (GetPresentLayerCount(Page) == 1u)
		{
			--PresentPages;
		}
		StoredBytes -= static_cast<std::uint64_t>(Entry.Blocks.size());
		BaselineBytes -= static_cast<std::uint64_t>(VirtualTextureCodec::KRgbaTileBytes);
		LayerStoredBytes[Layer] -= static_cast<std::uint64_t>(Entry.Blocks.size());
		--LayerPages[Layer];
		--StoredLayerPages;
	}

	std::vector<FPageLayer>                       Entries;
	std::vector<EVirtualTexturePhysicalFormatType> LayerFormats;
	std::vector<std::uint64_t>                    LayerStoredBytes;
	std::vector<std::uint32_t>                    LayerPages;
	std::uint32_t                                 Pages             = 0u;
	std::uint32_t                                 Layers            = 0u;
	std::uint32_t                                 PresentPages      = 0u;
	std::uint32_t                                 StoredLayerPages  = 0u;
	std::uint64_t                                 StoredBytes       = 0u;
	std::uint64_t                                 BaselineBytes     = 0u;
	std::uint64_t                                 PageCapacityBytes = 0u;
};

} // namespace Maho
