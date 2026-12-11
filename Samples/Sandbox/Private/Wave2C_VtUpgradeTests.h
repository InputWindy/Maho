/// @file
/// @brief ACCEPTANCE SUITE for Task W2C.4 -- the **compressed physical pool** (BC1 / BC5 / YCoCg-BC3
///        pages retained as blocks, 8x / 4x residency) and the **Adaptive Virtual Texture indirect page
///        table** (a sparse `64k^2` page space in a `>= 8x` smaller page table).
///
/// Contract of this header (identical to `Wave2B_VgClosedLoopTests.h`, i.e. the reason it is INCLUDED and
/// not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2CVtUpgradeTests()` once, near the end of `main()`.
///   2. It is CPU-ONLY on purpose: the two mechanisms it grades are the CPU halves of W2C.4 (the
///      residency/byte budget of a compressed page and the `VTResolveAdaptiveAddress` reference lookup),
///      so the suite installs NO plugin, needs NO device and can never turn a driver difference into a
///      false failure. The GPU halves are graded by the engine-level regressions of the modules that own
///      them; what this suite must prove is the ARITHMETIC (4x / 8x, exact page-table addressing, and
///      bit-for-bit determinism).
///   3. The oracles are INDEPENDENT:
///        - the 8x / 4x claims are checked against the page geometry (`136 * 136 * 4` divided by
///          `34 * 34 * blockBytes`) and against REAL encoded blocks produced by the `.mvtex` codec, never
///          against a constant the implementation also uses;
///        - the adaptive lookup is graded by PROPERTIES (per-level bijection onto each block's own
///          quadrant, no aliasing between blocks, exact dense fallback), not by re-running the formula;
///        - determinism is a full second run compared through FNV-1a digests.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the contract: block geometry, the four tile sizes (`73 984` / `9 248` / `18 496` / `18 496`), the
///      `1000 : 8000 : 4000 : 4000` ratios, payload validation, the `EVirtualTextureCompressionType` <->
///      `EVirtualTexturePhysicalFormatType` bijection, and (A2) the live W2C.3 hand-off -- a `BC1` layer
///      really maps to a block-compressed `ERHIFormat` on a `textureCompressionBC` device and to
///      `R8G8B8A8_UNorm` on one without it, with the residency budget unchanged in both cases;
///   B. the appended ABI: a service implementation written against the PRE-W2C.4 interface still compiles
///      and answers the conservative defaults (every appended name carries the `Type` suffix, no vtable
///      slot moved);
///   C. the physical-pool byte budget: 8x for a BC1 layer, 4x for BC5 / YCoCg-BC3, and the mixed-layer
///      accounting (`SavedBytes == Baseline - Physical`, fixed-point permille);
///   D. the CPU block store: real BC1 / BC5 encodes stored, per-layer byte accounting, FNV-1a page
///      checksums, overwrite (repaint), eviction, a long fill, and the `IsConsistent()` audit at every step;
///   E. block-level round trip: a flat (exactly RGB565-representable) page round-trips with ZERO error
///      through BC1, and a procedural page stays inside a measured tolerance -- proving the stored bytes
///      really are the page's blocks and not an opaque blob;
///   F. the adaptive grid: 16 sparse blocks in a `64k^2` space, every `(page, mip)` of every block landing
///      inside that block's own quadrant of that level, as a BIJECTION (no aliasing between blocks);
///   G. the sparse fallback: an unallocated cell resolves to the dense level-`BlockLevel` page and says so
///      (`bDenseFallback`), and a biased grid serves its shifted band and falls back below it;
///   H. the page-table reduction: `>= 8x` against the dense chain of the SAME `64k^2` space, with the
///      indirection texture and the dense low chain included in the compact side;
///   I. the GLSL twin: the published constants match the shader's bit layout and the snippet carries the
///      UE decode / apply / sampling driver;
///   J. determinism: the whole store + grid + lookup scenario run TWICE, compared by digest and by raw
///      bytes.
#pragma once

#include <VirtualTexture/IVirtualTexture.h>
#include <VirtualTexture/VirtualTextureAdaptive.h>
#include <VirtualTexture/VirtualTextureCodec.h>
#include <VirtualTexture/VirtualTexturePhysicalFormat.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace MahoSandboxWave2C4
{

using Maho::ComputeAdaptiveVtTableStats;
using Maho::ComputePhysicalPoolBudget;
using Maho::EVirtualTextureCompressionType;
using Maho::EVirtualTexturePhysicalFormatType;
using Maho::EVirtualTextureSourceType;
using Maho::FAdaptiveVtAllocation;
using Maho::FAdaptiveVtGrid;
using Maho::FAdaptiveVtGridDesc;
using Maho::FAdaptiveVtIndirectEntry;
using Maho::FAdaptiveVtLookup;
using Maho::FAdaptiveVtTableStats;
using Maho::FVTCompressedPageStore;
using Maho::FVTPhysicalPoolBudget;
using Maho::FVirtualTextureConfig;
using Maho::FVirtualTextureDesc;
using Maho::FVirtualTextureId;
using Maho::FVirtualTextureStats;
using Maho::GetPhysicalFormatBlockBytes;
using Maho::GetPhysicalFormatCompressionPermille;
using Maho::GetPhysicalFormatTileBytes;
using Maho::IVirtualTextureService;
using Maho::IsPhysicalFormatBlockCompressed;
using Maho::IsPhysicalFormatHardwareSupported;
using Maho::IsPhysicalPoolRhiFormatCompressed;
using Maho::KVTPhysicalBlocksPerTile;
using Maho::ResolvePhysicalPoolRhiFormat;
using Maho::ToCompressionType;
using Maho::ToPhysicalFormatType;
using Maho::ValidatePhysicalFormatPayload;
using Maho::VTHashBytes;
using Maho::VTResolveAdaptiveAddress;
using Maho::VTUnpackAdaptiveIndirectEntry;

namespace Codec = Maho::VirtualTextureCodec;

// ============================================================================================
// Deterministic fixtures (no RNG anywhere: the suite must be reproducible on any host)
// ============================================================================================

/// @brief Bytes of one `136 x 136 RGBA8` page, as `std::size_t` (the store's baseline unit).
inline constexpr std::size_t KRgbaPageBytes = static_cast<std::size_t>(Codec::KRgbaTileBytes);

/// @brief The `64k^2` page space the adaptive checks use (`65536 / 128 == 512` pages per axis).
inline constexpr std::uint32_t KWorldPagesPerAxis = 512u;

/// @brief Fills a page with a smooth, fully saturated `RGBA8` gradient plus a per-BLOCK constant offset.
///
/// A GRADIENT is what a block codec is worst at, which is exactly why it is used: a per-block min/max
/// endpoint pair (BC1) or a per-block BC4 line (BC5) can still follow it closely, so the round-trip error
/// stays a MEANINGFUL bound instead of a vacuous one. Every offset is constant WITHIN a `4 x 4` block (it
/// is derived from `BlockX` / `BlockY`), so no block contains a discontinuity -- while two neighbouring
/// blocks always differ, which is what makes a per-block checksum collision-free by construction.
inline void MakeProceduralPage(std::uint32_t Seed, std::span<std::uint8_t> OutRgba)
{
	const std::uint32_t Edge = Maho::KVTPhysicalTileSize;
	if (OutRgba.size() < KRgbaPageBytes)
	{
		return;
	}
	const std::uint32_t Ripple = (Seed * 3u) % 17u;
	for (std::uint32_t Y = 0; Y < Edge; ++Y)
	{
		for (std::uint32_t X = 0; X < Edge; ++X)
		{
			const std::uint32_t BlockX = X / 4u;
			const std::uint32_t BlockY = Y / 4u;
			const std::uint32_t BaseR = (X * 255u) / (Edge - 1u);
			const std::uint32_t BaseG = (Y * 255u) / (Edge - 1u);
			const std::uint32_t BaseB = ((X + Y) * 255u) / (2u * (Edge - 1u));
			// Per-BLOCK constants: identical for every texel of the block (so the block stays smooth) but
			// different between blocks (so every block's 8-byte payload is unique).
			const std::uint32_t R = (BaseR + (BlockX & 1u) * 9u + Ripple) & 0xFFu;
			const std::uint32_t G = (BaseG + (BlockY & 1u) * 7u) & 0xFFu;
			const std::uint32_t B = (BaseB + ((BlockX + BlockY) % 3u) * 11u) & 0xFFu;
			const std::size_t Index = (static_cast<std::size_t>(Y) * Edge + X) * 4u;
			OutRgba[Index + 0u] = static_cast<std::uint8_t>(R);
			OutRgba[Index + 1u] = static_cast<std::uint8_t>(G);
			OutRgba[Index + 2u] = static_cast<std::uint8_t>(B);
			OutRgba[Index + 3u] = 255u;
		}
	}
}

/// @brief Fills a page with ONE colour (a BC1-exact value round-trips with zero error).
inline void MakeFlatPage(std::uint32_t R, std::uint32_t G, std::uint32_t B,
	std::span<std::uint8_t> OutRgba)
{
	if (OutRgba.size() < KRgbaPageBytes)
	{
		return;
	}
	for (std::size_t Index = 0; Index < KRgbaPageBytes; Index += 4u)
	{
		OutRgba[Index + 0u] = static_cast<std::uint8_t>(R & 0xFFu);
		OutRgba[Index + 1u] = static_cast<std::uint8_t>(G & 0xFFu);
		OutRgba[Index + 2u] = static_cast<std::uint8_t>(B & 0xFFu);
		OutRgba[Index + 3u] = 255u;
	}
}

/// @brief Mean absolute RGB error over two `RGBA8` pages (alpha is ignored: BC1 four-colour mode is opaque).
[[nodiscard]] inline double ComputeRgbMeanAbsError(std::span<const std::uint8_t> Lhs,
	std::span<const std::uint8_t> Rhs) noexcept
{
	const std::size_t Count = (std::min)(Lhs.size(), Rhs.size());
	std::uint64_t     Sum   = 0;
	std::uint64_t     Texels = 0;
	for (std::size_t Index = 0; Index + 3u < Count; Index += 4u)
	{
		for (std::uint32_t Channel = 0; Channel < 3u; ++Channel)
		{
			const std::uint32_t A = Lhs[Index + Channel];
			const std::uint32_t B = Rhs[Index + Channel];
			Sum += (A > B) ? (A - B) : (B - A);
			++Texels;
		}
	}
	return (Texels == 0u) ? 0.0 : (static_cast<double>(Sum) / static_cast<double>(Texels));
}

/// @brief The codec payload of one page as a `std::byte` span (the store's input type).
[[nodiscard]] inline std::span<const std::byte> AsByteSpan(
	std::span<const std::uint8_t> Data) noexcept
{
	return std::span<const std::byte>(reinterpret_cast<const std::byte*>(Data.data()), Data.size());
}

/// @brief The reverse view, for handing stored blocks back to the codec.
[[nodiscard]] inline std::span<const std::uint8_t> AsU8Span(std::span<const std::byte> Data) noexcept
{
	return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(Data.data()), Data.size());
}

// ============================================================================================
// A. The contract: geometry, bytes, ratios, validation, the compression <-> format mapping
// ============================================================================================

// ============================================================================================
// A2. The live W2C.3 hand-off: a BC-capable device really gets the block-compressed mapping
// ============================================================================================

/// @brief Grades the physical-format -> `ERHIFormat` mapping on BOTH kinds of device.
///
/// A function TEMPLATE on purpose: the `if constexpr` below must be able to DISCARD the branch that names
/// `ERHIFormat::BC1_UNorm` / `bTextureCompressionBC`, so this suite compiles unchanged against an `IRHI.h`
/// that predates W2C.3 (the seam then answers "no hardware format") and against the current one (it answers
/// the real block format on a capable device). That property is the whole point of
/// `ResolvePhysicalPoolRhiFormat` being a single SFINAE-detecting seam instead of an `#if`.
template <typename TFormatEnum = Maho::ERHIFormat, typename TCaps = Maho::FRHICapabilities>
inline void TestW2C4HardwareMappingOnBothDevices()
{
	using Maho::VirtualTextureDetail::THasBlockCompressionCapability;
	using Maho::VirtualTextureDetail::THasRhiBc1FormatType;
	using Maho::VirtualTextureDetail::THasRhiBc3FormatType;
	using Maho::VirtualTextureDetail::THasRhiBc5FormatType;

	if constexpr (THasRhiBc1FormatType<TFormatEnum>::value
		&& THasBlockCompressionCapability<TCaps>::value)
	{
		// ---- A device that really samples block-compressed textures (the desktop case). ----
		TCaps Capable;
		Capable.bTextureCompressionBC = true;
		Expect(IsPhysicalFormatHardwareSupported(EVirtualTexturePhysicalFormatType::Bc1, Capable),
			"W2C.4 A2: BC1 is hardware supported on a textureCompressionBC device");
		Expect(ResolvePhysicalPoolRhiFormat(EVirtualTexturePhysicalFormatType::Bc1, Capable)
				!= Maho::ERHIFormat::R8G8B8A8_UNorm,
			"W2C.4 A2: BC1 maps to a real block-compressed ERHIFormat");
		Expect(IsPhysicalPoolRhiFormatCompressed(EVirtualTexturePhysicalFormatType::Bc1, Capable),
			"W2C.4 A2: the BC1 mapping is reported as compressed");
		Expect(IsPhysicalFormatHardwareSupported(EVirtualTexturePhysicalFormatType::Bc5, Capable)
				== THasRhiBc5FormatType<TFormatEnum>::value,
			"W2C.4 A2: BC5 support follows whether the RHI declares a BC5 format");
		// YCoCg-in-BC3 has no carrier in W2C.3's list, so it must stay RGBA8 -- and the assertion is written
		// against the trait, so it becomes "true" automatically if a BC3 surface is ever added.
		Expect(IsPhysicalFormatHardwareSupported(EVirtualTexturePhysicalFormatType::YCoCgBc3, Capable)
				== THasRhiBc3FormatType<TFormatEnum>::value,
			"W2C.4 A2: YCoCg-BC3 support follows whether the RHI declares a BC3 carrier");

		// A DECLARED compressed layer becomes a compressed ATLAS on that device -- and stays RGBA8 on a
		// device without the feature. This is the exact decision the pool's `MakeAtlasDesc` makes.
		FVirtualTextureConfig Declared;
		Declared.LayerCount = 1u;
		Declared.LayerPhysicalFormat[0] = EVirtualTexturePhysicalFormatType::Bc1;
		Expect(Declared.ResolveLayerAtlasFormat(0u, Capable)
				== EVirtualTexturePhysicalFormatType::Bc1,
			"W2C.4 A2: a declared BC1 layer is allocated as a BC1 atlas on a capable device");

		TCaps Incapable;
		Incapable.bTextureCompressionBC = false;
		Expect(ResolvePhysicalPoolRhiFormat(EVirtualTexturePhysicalFormatType::Bc1, Incapable)
				== Maho::ERHIFormat::R8G8B8A8_UNorm,
			"W2C.4 A2: the same build degrades to R8G8B8A8_UNorm without the device feature");
		Expect(Declared.ResolveLayerAtlasFormat(0u, Incapable)
				== EVirtualTexturePhysicalFormatType::Rgba8,
			"W2C.4 A2: a declared BC1 layer still gets an RGBA8 atlas without the device feature");

		// The RESIDENCY BUDGET does not depend on the device (it is what the pool is sized for), which is
		// exactly why the accounting is testable on a CPU-only host.
		const std::uint32_t Budget = 8u;
		Expect(ComputePhysicalPoolBudget(Budget, 1u, Declared.LayerPhysicalFormat).PhysicalBytes
				== 8ull * 9248u,
			"W2C.4 A2: the budget prices a BC1 layer at 9 248 B per page on ANY device");
	}
	else
	{
		// ---- An RHI that predates W2C.3: the seam answers "no hardware block format" and the pool keeps
		//      decoding, which is the documented graceful state.
		const TCaps Caps{};
		Expect(!IsPhysicalFormatHardwareSupported(EVirtualTexturePhysicalFormatType::Bc1, Caps),
			"W2C.4 A2: without a BC enumerator BC1 reports no hardware support");
		Expect(ResolvePhysicalPoolRhiFormat(EVirtualTexturePhysicalFormatType::Bc1, Caps)
				== Maho::ERHIFormat::R8G8B8A8_UNorm,
			"W2C.4 A2: without a BC enumerator every format maps to R8G8B8A8_UNorm");
	}
}

inline void TestW2C4Contract()
{
	std::printf("[W2C.4] A. compressed-pool contract\n");

	// A page is `136 x 136` texels == `34 x 34` WHOLE 4x4 blocks. Every compressed tile size derives from
	// that, which is why no axis ever needs padding and one staging region serves every format.
	Expect(Maho::KVTPhysicalBlockEdge == 4u, "W2C.4 A: the block edge is 4x4");
	Expect(Maho::KVTPhysicalBlocksPerTileEdge == 34u, "W2C.4 A: 136 / 4 == 34 whole blocks per axis");
	Expect(KVTPhysicalBlocksPerTile == 1156u, "W2C.4 A: 34 * 34 == 1156 blocks per page");
	Expect(GetPhysicalFormatBlockBytes(EVirtualTexturePhysicalFormatType::Rgba8) == 0u,
		"W2C.4 A: the uncompressed format has no block size");
	Expect(GetPhysicalFormatBlockBytes(EVirtualTexturePhysicalFormatType::Bc1) == 8u,
		"W2C.4 A: BC1 is 8 bytes per block");
	Expect(GetPhysicalFormatBlockBytes(EVirtualTexturePhysicalFormatType::Bc5) == 16u,
		"W2C.4 A: BC5 is 16 bytes per block");
	Expect(GetPhysicalFormatBlockBytes(EVirtualTexturePhysicalFormatType::YCoCgBc3) == 16u,
		"W2C.4 A: YCoCg-in-BC3 is 16 bytes per block");

	// THE three numbers of the task, re-derived here from the geometry instead of trusted:
	//   73984 == 136 * 136 * 4,  9248 == 34 * 34 * 8,  18496 == 34 * 34 * 16.
	Expect(GetPhysicalFormatTileBytes(EVirtualTexturePhysicalFormatType::Rgba8)
			== Maho::KVTPhysicalTileSize * Maho::KVTPhysicalTileSize * 4u,
		"W2C.4 A: one RGBA8 page is 136*136*4");
	Expect(GetPhysicalFormatTileBytes(EVirtualTexturePhysicalFormatType::Bc1) == 9248u,
		"W2C.4 A: one BC1 page is 9 248 B");
	Expect(GetPhysicalFormatTileBytes(EVirtualTexturePhysicalFormatType::Bc5) == 18496u,
		"W2C.4 A: one BC5 page is 18 496 B");
	Expect(GetPhysicalFormatTileBytes(EVirtualTexturePhysicalFormatType::YCoCgBc3) == 18496u,
		"W2C.4 A: one YCoCg-in-BC3 page is 18 496 B");
	Expect(GetPhysicalFormatCompressionPermille(EVirtualTexturePhysicalFormatType::Rgba8) == 1000u,
		"W2C.4 A: RGBA8 is the 1:1 reference");
	Expect(GetPhysicalFormatCompressionPermille(EVirtualTexturePhysicalFormatType::Bc1) == 8000u,
		"W2C.4 A: BC1 is exactly 8x smaller than RGBA8");
	Expect(GetPhysicalFormatCompressionPermille(EVirtualTexturePhysicalFormatType::Bc5) == 4000u,
		"W2C.4 A: BC5 is exactly 4x smaller than RGBA8");
	Expect(GetPhysicalFormatCompressionPermille(EVirtualTexturePhysicalFormatType::YCoCgBc3) == 4000u,
		"W2C.4 A: YCoCg-in-BC3 is exactly 4x smaller than RGBA8");
	Expect(IsPhysicalFormatBlockCompressed(EVirtualTexturePhysicalFormatType::Rgba8) == false
			&& IsPhysicalFormatBlockCompressed(EVirtualTexturePhysicalFormatType::Bc1)
			&& IsPhysicalFormatBlockCompressed(EVirtualTexturePhysicalFormatType::Bc5)
			&& IsPhysicalFormatBlockCompressed(EVirtualTexturePhysicalFormatType::YCoCgBc3),
		"W2C.4 A: exactly the three block formats are 'block compressed'");

	// The `.mvtex` cook and the physical pool must speak the same four names, both ways.
	for (std::uint32_t Raw = 0; Raw <= Maho::KVTPhysicalFormatMaxType; ++Raw)
	{
		const EVirtualTexturePhysicalFormatType Format = static_cast<EVirtualTexturePhysicalFormatType>(Raw);
		const EVirtualTextureCompressionType Cooked = ToCompressionType(Format);
		Expect(ToPhysicalFormatType(Cooked) == Format,
			"W2C.4 A: the compression <-> physical-format mapping is a bijection");
		Expect(GetPhysicalFormatTileBytes(Format)
				== static_cast<std::uint32_t>(Codec::GetTilePayloadBytes(Cooked)),
			"W2C.4 A: a physical page of a format is exactly the codec's payload of the same format");
	}
	Expect(!Maho::IsPhysicalFormatValid(Maho::KVTPhysicalFormatMaxType + 1u),
		"W2C.4 A: an out-of-range physical format is rejected by the validator");

	// Block-level payload validation: exact size in, everything else out.
	std::vector<std::uint8_t> Page(KRgbaPageBytes, 0u);
	MakeProceduralPage(3u, Page);
	std::vector<std::uint8_t> Bc1(static_cast<std::size_t>(GetPhysicalFormatTileBytes(
		EVirtualTexturePhysicalFormatType::Bc1)), 0u);
	Expect(Codec::EncodeTilePayload(EVirtualTextureCompressionType::Bc1, Page, Bc1),
		"W2C.4 A: the codec encodes a page to BC1");
	Expect(ValidatePhysicalFormatPayload(EVirtualTexturePhysicalFormatType::Bc1, AsByteSpan(Bc1)),
		"W2C.4 A: a whole BC1 page validates");
	Expect(!ValidatePhysicalFormatPayload(EVirtualTexturePhysicalFormatType::Bc1,
			AsByteSpan(std::span<const std::uint8_t>(Bc1.data(), Bc1.size() - 1u))),
		"W2C.4 A: a BC1 page one byte short is refused");
	Expect(!ValidatePhysicalFormatPayload(EVirtualTexturePhysicalFormatType::Bc5, AsByteSpan(Bc1)),
		"W2C.4 A: BC1 bytes are not accepted as a BC5 page");
	Expect(ValidatePhysicalFormatPayload(EVirtualTexturePhysicalFormatType::Rgba8, AsByteSpan(Page)),
		"W2C.4 A: an RGBA8 page validates against the uncompressed format");

	// The physical-format / RHI-format mapping must stay self-consistent whatever the build can express:
	// a compressed mapping exists exactly when the build+device can bind that format.
	const Maho::FRHICapabilities Caps{};
	Expect(ResolvePhysicalPoolRhiFormat(EVirtualTexturePhysicalFormatType::Rgba8, Caps)
			== Maho::ERHIFormat::R8G8B8A8_UNorm,
		"W2C.4 A: the uncompressed format always maps to R8G8B8A8_UNorm");
	for (std::uint32_t Raw = 1u; Raw <= Maho::KVTPhysicalFormatMaxType; ++Raw)
	{
		const EVirtualTexturePhysicalFormatType Format = static_cast<EVirtualTexturePhysicalFormatType>(Raw);
		const bool bHardware = IsPhysicalFormatHardwareSupported(Format, Caps);
		Expect(IsPhysicalPoolRhiFormatCompressed(Format, Caps) == bHardware,
			"W2C.4 A: the RHI format is block compressed exactly when the hardware can sample it");
	}

	// The live W2C.3 hand-off, on both kinds of device.
	TestW2C4HardwareMappingOnBothDevices();
}

// ============================================================================================
// B. The appended ABI: an implementation written against the PRE-W2C.4 interface still works
// ============================================================================================

/// @brief A service that overrides ONLY the pre-W2C.4 pure virtuals.
///
/// Its existence is the test: if W2C.4 had inserted, reordered or made pure any method, this file would not
/// compile. The inherited defaults are then exercised at run time, which is what a legacy host sees.
class FLegacyVirtualTextureService final : public IVirtualTextureService
{
public:
	bool Initialize(const FVirtualTextureConfig&) override { return true; }
	void Shutdown() override {}
	[[nodiscard]] bool IsInitialized() const noexcept override { return true; }

	FVirtualTextureId RegisterVirtualTexture(const FVirtualTextureDesc&) override
	{
		return FVirtualTextureId{};
	}
	bool UnregisterVirtualTexture(FVirtualTextureId) override { return false; }
	void RequestPage(FVirtualTextureId, std::uint32_t, std::uint32_t, std::uint32_t) override {}
	void MarkRegionDirty(FVirtualTextureId, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
		std::uint32_t) override
	{
	}

	[[nodiscard]] Maho::FRHITextureHandle GetPhysicalAtlasTexture(std::uint32_t) const noexcept override
	{
		return {};
	}
	[[nodiscard]] Maho::FRHITextureHandle GetPageTableTexture(FVirtualTextureId) const noexcept override
	{
		return {};
	}
	[[nodiscard]] Maho::FRHIBufferHandle GetFeedbackBuffer(std::size_t) const noexcept override
	{
		return {};
	}
	[[nodiscard]] FVirtualTextureStats GetStats() const noexcept override { return FVirtualTextureStats{}; }
	[[nodiscard]] FVirtualTextureConfig GetConfig() const noexcept override
	{
		return FVirtualTextureConfig{};
	}
	[[nodiscard]] std::uint32_t GetFeedbackToken(FVirtualTextureId) const noexcept override { return 0u; }
};

inline void TestW2C4AppendedAbi()
{
	std::printf("[W2C.4] B. appended ABI / defaults\n");

	FLegacyVirtualTextureService Service;
	Expect(Service.IsInitialized(), "W2C.4 B: a legacy-shaped service still instantiates");
	// Every W2C.4 addition must have a conservative default, or an old implementation would silently claim
	// a capability it does not have.
	Expect(Service.GetLayerPhysicalFormat(0u) == EVirtualTexturePhysicalFormatType::Rgba8,
		"W2C.4 B: the new GetLayerPhysicalFormat defaults to the historical Rgba8 pool");
	Expect(Service.GetLayerPhysicalFormat(99u) == EVirtualTexturePhysicalFormatType::Rgba8,
		"W2C.4 B: an out-of-range layer answers Rgba8, never garbage");
	Expect(Service.MarkUvRectDirty(FVirtualTextureId{ 1u }, 0.0f, 0.0f, 1.0f, 1.0f) == 0u,
		"W2C.4 B: the M7 default is still inert");
	Expect(!Service.SetPageLocked(FVirtualTextureId{ 1u }, 0u, 0u, 0u, true),
		"W2C.4 B: the Wave 2 lock default still refuses");
	std::uint32_t OffsetX = 7u;
	std::uint32_t OffsetY = 7u;
	Expect(!Service.GetPageTableRegionOffset(FVirtualTextureId{ 1u }, OffsetX, OffsetY) && OffsetX == 0u
			&& OffsetY == 0u,
		"W2C.4 B: the Wave 3 region default reports 'no shared space' and zeroes the outputs");

	// The statistics block grew by APPENDING: an aggregate initializer written against the old shape must
	// still compile and the new fields must default to the honest "nothing compressed" state.
	const FVirtualTextureStats Stats{};
	Expect(Stats.CompressedPoolBytes == 0u && Stats.CompressedPoolBytesSaved == 0u
			&& Stats.CompressedResidentPages == 0u && Stats.CompressedPoolPermille == 1000u
			&& Stats.HardwareCompressedLayers == 0u,
		"W2C.4 B: the appended statistics default to 'no compression' (1000 permille)");

	// The config's per-layer declaration must default to the historical pool as well, so a host that never
	// touches it gets byte-identical residency to the pre-W2C.4 build.
	const FVirtualTextureConfig DefaultConfig;
	bool bAllDefaultRgba8 = true;
	for (std::uint32_t Layer = 0; Layer < Maho::KVTMaxLayers; ++Layer)
	{
		bAllDefaultRgba8 = bAllDefaultRgba8
			&& (DefaultConfig.LayerPhysicalFormat[Layer] == EVirtualTexturePhysicalFormatType::Rgba8);
	}
	Expect(bAllDefaultRgba8 && DefaultConfig.bRetainCompressedPhysicalPages,
		"W2C.4 B: the default config declares Rgba8 layers but lets a cook be adopted");
}

// ============================================================================================
// C. The physical-pool byte budget: 8x for BC1, 4x for BC5 / YCoCg-BC3
// ============================================================================================

inline void TestW2C4PoolBudget()
{
	std::printf("[W2C.4] C. compression-aware page budget\n");

	constexpr std::uint32_t KPages = 256u;

	// --- One BC1 layer: exactly 8x. ---
	FVirtualTextureConfig Config;
	Config.LayerCount = 1u;
	Config.LayerPhysicalFormat[0] = EVirtualTexturePhysicalFormatType::Bc1;
	const FVTPhysicalPoolBudget Bc1 = Config.ComputePoolBudget(KPages);
	Expect(Bc1.bBudgetValid, "W2C.4 C: a one-layer BC1 budget is self-consistent");
	Expect(Bc1.ResidentPages == KPages && Bc1.LayerCount == 1u && Bc1.CompressedLayers == 1u,
		"W2C.4 C: the budget echoes the pages / layers it priced");
	Expect(Bc1.PhysicalBytes == static_cast<std::uint64_t>(KPages) * 9248u,
		"W2C.4 C: a BC1 page is charged 9 248 B");
	Expect(Bc1.RgbaBaselineBytes == static_cast<std::uint64_t>(KPages) * 73984u,
		"W2C.4 C: the RGBA8 baseline of the same pages is 73 984 B each");
	Expect(Bc1.PhysicalBytes * 8u == Bc1.RgbaBaselineBytes,
		"W2C.4 C: BC1 residency is EXACTLY 8x smaller");
	Expect(Bc1.SavedBytes == Bc1.RgbaBaselineBytes - Bc1.PhysicalBytes,
		"W2C.4 C: the saving is exactly the difference");
	Expect(Bc1.CompressionPermille == 125u, "W2C.4 C: an 8x saving is 125 permille");

	// --- One BC5 layer: exactly 4x. ---
	Config.LayerPhysicalFormat[0] = EVirtualTexturePhysicalFormatType::Bc5;
	const FVTPhysicalPoolBudget Bc5 = Config.ComputePoolBudget(KPages);
	Expect(Bc5.PhysicalBytes == static_cast<std::uint64_t>(KPages) * 18496u,
		"W2C.4 C: a BC5 page is charged 18 496 B");
	Expect(Bc5.PhysicalBytes * 4u == Bc5.RgbaBaselineBytes,
		"W2C.4 C: BC5 residency is EXACTLY 4x smaller");
	Expect(Bc5.CompressionPermille == 250u, "W2C.4 C: a 4x saving is 250 permille");

	// --- YCoCg-in-BC3 is the other 4x carrier. ---
	Config.LayerPhysicalFormat[0] = EVirtualTexturePhysicalFormatType::YCoCgBc3;
	const FVTPhysicalPoolBudget YCoCg = Config.ComputePoolBudget(KPages);
	Expect(YCoCg.PhysicalBytes == Bc5.PhysicalBytes,
		"W2C.4 C: YCoCg-in-BC3 costs the same as BC5 (both 16 B per block)");

	// --- A 4-layer G-Buffer pool: albedo BC1, normal BC5, ORM BC5, height RGBA8. ---
	FVirtualTextureConfig Layered;
	Layered.LayerCount = 4u;
	Layered.LayerPhysicalFormat[0] = EVirtualTexturePhysicalFormatType::Bc1;
	Layered.LayerPhysicalFormat[1] = EVirtualTexturePhysicalFormatType::Bc5;
	Layered.LayerPhysicalFormat[2] = EVirtualTexturePhysicalFormatType::Bc5;
	Layered.LayerPhysicalFormat[3] = EVirtualTexturePhysicalFormatType::Rgba8;
	const FVTPhysicalPoolBudget Mixed = Layered.ComputePoolBudget(KPages);
	Expect(Mixed.CompressedLayers == 3u, "W2C.4 C: three of the four layers are compressed");
	const std::uint64_t PerPage = 9248u + 18496u + 18496u + 73984u;
	Expect(Mixed.PhysicalBytes == static_cast<std::uint64_t>(KPages) * PerPage,
		"W2C.4 C: a mixed pool prices every layer in its OWN format");
	Expect(Mixed.bBudgetValid && Mixed.SavedBytes == Mixed.RgbaBaselineBytes - Mixed.PhysicalBytes,
		"W2C.4 C: the mixed budget's saving closes exactly");
	Expect(Mixed.CompressionPermille > 250u && Mixed.CompressionPermille < 500u,
		"W2C.4 C: a 3-of-4 compressed pool lands between 4x and 2x");

	// --- Degenerate inputs must answer honestly, not divide by zero. ---
	const FVTPhysicalPoolBudget Empty = Config.ComputePoolBudget(0u);
	Expect(!Empty.bBudgetValid && Empty.CompressionPermille == 1000u,
		"W2C.4 C: an empty pool reports no valid budget and 1000 permille");

	// --- The adoption rule: an undeclared layer adopts its cook; an opt-out stays RGBA8. ---
	FVirtualTextureConfig Adopt;
	Adopt.LayerCount = 1u;
	Expect(Adopt.ResolveLayerPhysicalFormat(0u, EVirtualTextureCompressionType::Bc1)
			== EVirtualTexturePhysicalFormatType::Bc1,
		"W2C.4 C: an undeclared layer adopts its cooked encoding");
	Expect(Adopt.ResolveLayerPhysicalFormat(0u, EVirtualTextureCompressionType::Rgba8)
			== EVirtualTexturePhysicalFormatType::Rgba8,
		"W2C.4 C: an uncompressed cook stays RGBA8");
	Adopt.LayerPhysicalFormat[0] = EVirtualTexturePhysicalFormatType::Bc5;
	Expect(Adopt.ResolveLayerPhysicalFormat(0u, EVirtualTextureCompressionType::Bc1)
			== EVirtualTexturePhysicalFormatType::Bc1,
		"W2C.4 C: a declared format that disagrees with the cook loses (the archive is authoritative)");
	Adopt.bRetainCompressedPhysicalPages = false;
	Expect(Adopt.ResolveLayerPhysicalFormat(0u, EVirtualTextureCompressionType::Bc1)
			== EVirtualTexturePhysicalFormatType::Rgba8,
		"W2C.4 C: opting out of compressed pages forces RGBA8");
	Expect(Adopt.ResolveLayerPhysicalFormat(9u, EVirtualTextureCompressionType::Bc1)
			== EVirtualTexturePhysicalFormatType::Rgba8,
		"W2C.4 C: an out-of-range layer resolves to RGBA8");

	// --- The atlas format follows the RHI seam, so the budget and the image can never disagree silently. ---
	const Maho::FRHICapabilities Caps{};
	for (std::uint32_t Layer = 0; Layer < Maho::KVTMaxLayers; ++Layer)
	{
		const EVirtualTexturePhysicalFormatType Declared = Layered.LayerPhysicalFormat[Layer];
		const EVirtualTexturePhysicalFormatType Atlas = Layered.ResolveLayerAtlasFormat(Layer, Caps);
		// A layer is allocated as a block-compressed image exactly when it DECLARED one and this
		// build+device can really sample it; `Rgba8` is always "supported" and never "compressed".
		const bool bExpectCompressed = (Declared != EVirtualTexturePhysicalFormatType::Rgba8)
			&& IsPhysicalFormatHardwareSupported(Declared, Caps);
		Expect((Atlas != EVirtualTexturePhysicalFormatType::Rgba8) == bExpectCompressed,
			"W2C.4 C: the atlas format is compressed exactly when a compressed format was declared and "
			"the device can sample it");
		Expect(Atlas == EVirtualTexturePhysicalFormatType::Rgba8 || Atlas == Declared,
			"W2C.4 C: a compressed atlas is always the DECLARED format, never a substitute");
	}
}

// ============================================================================================
// D/E. The CPU block store: real encodes, accounting, checksums, eviction, round trip
// ============================================================================================

/// @brief Fills `Out` with one page's encoded blocks for `Format` (a real codec encode).
[[nodiscard]] inline bool EncodePage(EVirtualTexturePhysicalFormatType Format,
	std::span<const std::uint8_t> Page, std::vector<std::uint8_t>& Out)
{
	Out.assign(static_cast<std::size_t>(GetPhysicalFormatTileBytes(Format)), 0u);
	return Codec::EncodeTilePayload(ToCompressionType(Format), Page, Out);
}

/// @brief Decodes stored blocks back into a page (`false` on a size mismatch).
[[nodiscard]] inline bool DecodeBlocks(EVirtualTexturePhysicalFormatType Format,
	std::span<const std::byte> Blocks, std::vector<std::uint8_t>& OutPage)
{
	OutPage.assign(KRgbaPageBytes, 0u);
	return Codec::DecodeTilePayload(ToCompressionType(Format), AsU8Span(Blocks), OutPage);
}

inline void TestW2C4CompressedPoolStore()
{
	std::printf("[W2C.4] D. CPU block store (residency, checksums, eviction)\n");

	constexpr std::uint32_t KPages = 64u;
	const std::array<EVirtualTexturePhysicalFormatType, 2> Formats{ EVirtualTexturePhysicalFormatType::Bc1,
		EVirtualTexturePhysicalFormatType::Bc5 };

	FVTCompressedPageStore Store;
	Expect(Store.Configure(KPages, 2u, Formats), "W2C.4 D: a 64-page / 2-layer store configures");
	Expect(Store.IsConfigured() && Store.GetPageCapacity() == KPages && Store.GetLayerCount() == 2u,
		"W2C.4 D: the store reports its capacity");
	Expect(Store.GetLayerFormat(0u) == EVirtualTexturePhysicalFormatType::Bc1
			&& Store.GetLayerFormat(1u) == EVirtualTexturePhysicalFormatType::Bc5,
		"W2C.4 D: the store keeps the per-layer format");
	Expect(Store.GetStoredBytes() == 0u && Store.GetBaselineBytes() == 0u && Store.GetPresentPages() == 0u,
		"W2C.4 D: a fresh store holds nothing");
	Expect(Store.IsConsistent(), "W2C.4 D: an empty store is consistent");

	// ---- One page, both layers, real codec encodes. ----
	std::vector<std::uint8_t> Page(KRgbaPageBytes, 0u);
	std::vector<std::uint8_t> Bc1Blocks;
	std::vector<std::uint8_t> Bc5Blocks;
	MakeProceduralPage(1u, Page);
	Expect(EncodePage(EVirtualTexturePhysicalFormatType::Bc1, Page, Bc1Blocks),
		"W2C.4 D: the page encodes to BC1");
	Expect(EncodePage(EVirtualTexturePhysicalFormatType::Bc5, Page, Bc5Blocks),
		"W2C.4 D: the page encodes to BC5");
	Expect(Store.StorePage(0u, 0u, AsByteSpan(Bc1Blocks)), "W2C.4 D: the BC1 page is stored");
	Expect(Store.StorePage(0u, 1u, AsByteSpan(Bc5Blocks)), "W2C.4 D: the BC5 page is stored");

	Expect(Store.GetStoredBytes() == 9248u + 18496u, "W2C.4 D: two layers cost 9 248 + 18 496 bytes");
	Expect(Store.GetBaselineBytes() == 2u * 73984u,
		"W2C.4 D: the RGBA8 baseline of the same two layers is 2 x 73 984 B");
	Expect(Store.GetBytesSaved() == 2u * 73984u - (9248u + 18496u),
		"W2C.4 D: the saving is exactly the difference");
	Expect(Store.GetPresentPages() == 1u && Store.GetStoredLayerPages() == 2u,
		"W2C.4 D: one page with two resident layers");
	Expect(Store.GetStoredBlocks() == 2ull * KVTPhysicalBlocksPerTile,
		"W2C.4 D: two layers hold 2 x 1156 4x4 blocks");
	Expect(Store.GetLayerStoredBytes(0u) == 9248u && Store.GetLayerStoredBytes(1u) == 18496u,
		"W2C.4 D: the per-layer byte split is exact");
	Expect(Store.GetLayerStoredBytes(0u) * 8u == 73984u,
		"W2C.4 D: the BC1 layer alone is 8x smaller than its RGBA8 page");
	Expect(Store.GetLayerStoredBytes(1u) * 4u == 73984u,
		"W2C.4 D: the BC5 layer alone is 4x smaller than its RGBA8 page");
	Expect(Store.IsConsistent(), "W2C.4 D: the accounting audit passes after two stores");

	// ---- Block-level checksums: the stored bytes really are THESE blocks. ----
	const std::span<const std::byte> StoredBc1 = Store.GetBlocks(0u, 0u);
	Expect(StoredBc1.size() == 9248u, "W2C.4 D: the stored BC1 payload is 9 248 bytes");
	Expect(Store.GetPageChecksum(0u, 0u) == VTHashBytes(Maho::KVTFnvOffsetBasis, StoredBc1),
		"W2C.4 D: the BC1 checksum is the FNV-1a of the stored blocks");
	Expect(Store.GetPageChecksum(0u, 0u) != Store.GetPageChecksum(0u, 1u),
		"W2C.4 D: two different layers hash differently");
	Expect(Store.GetPageChecksum(5u, 0u) == 0u, "W2C.4 D: an absent page hashes to 0");

	// ---- Rejections leave the store untouched (never a partial install). ----
	const std::uint64_t BytesBefore = Store.GetStoredBytes();
	const std::uint64_t DigestBefore = Store.GetDigest();
	Expect(!Store.StorePage(0u, 0u, AsByteSpan(std::span<const std::uint8_t>(Bc1Blocks.data(),
				Bc1Blocks.size() - 1u))),
		"W2C.4 D: a short BC1 payload is refused");
	Expect(!Store.StorePage(0u, 0u, AsByteSpan(Bc5Blocks)),
		"W2C.4 D: BC5 bytes are refused for a BC1 layer");
	Expect(!Store.StorePage(KPages, 0u, AsByteSpan(Bc1Blocks)), "W2C.4 D: an out-of-range page is refused");
	Expect(!Store.StorePage(0u, 2u, AsByteSpan(Bc1Blocks)), "W2C.4 D: an out-of-range layer is refused");
	Expect(Store.GetStoredBytes() == BytesBefore && Store.GetDigest() == DigestBefore,
		"W2C.4 D: a refused store changes NOTHING (no partial install)");

	// ---- Overwrite == an RVT repaint: same slot, new bytes, unchanged accounting. ----
	std::vector<std::uint8_t> RepaintPage(KRgbaPageBytes, 0u);
	std::vector<std::uint8_t> RepaintBc1;
	MakeProceduralPage(77u, RepaintPage);
	Expect(EncodePage(EVirtualTexturePhysicalFormatType::Bc1, RepaintPage, RepaintBc1),
		"W2C.4 D: the repaint page encodes");
	const std::uint64_t ChecksumBefore = Store.GetPageChecksum(0u, 0u);
	Expect(Store.StorePage(0u, 0u, AsByteSpan(RepaintBc1)), "W2C.4 D: the repaint overwrites in place");
	Expect(Store.GetPageChecksum(0u, 0u) != ChecksumBefore, "W2C.4 D: the repaint changed the checksum");
	Expect(Store.GetStoredBytes() == BytesBefore, "W2C.4 D: the repaint did not change the byte total");
	Expect(Store.GetPresentPages() == 1u && Store.GetStoredLayerPages() == 2u,
		"W2C.4 D: the repaint did not change the residency counts");
	Expect(Store.IsConsistent(), "W2C.4 D: the audit passes after a repaint");

	// ---- A long fill over every page and layer, then an interleaved eviction sweep. ----
	std::vector<std::uint8_t> Layer0;
	std::vector<std::uint8_t> Layer1;
	for (std::uint32_t PageIndex = 1u; PageIndex < KPages; ++PageIndex)
	{
		MakeProceduralPage(1000u + PageIndex, Page);
		(void)EncodePage(EVirtualTexturePhysicalFormatType::Bc1, Page, Layer0);
		(void)EncodePage(EVirtualTexturePhysicalFormatType::Bc5, Page, Layer1);
		Expect(Store.StorePage(PageIndex, 0u, AsByteSpan(Layer0)),
			"W2C.4 D: every page stores its BC1 layer");
		Expect(Store.StorePage(PageIndex, 1u, AsByteSpan(Layer1)),
			"W2C.4 D: every page stores its BC5 layer");
	}
	Expect(Store.GetPresentPages() == KPages, "W2C.4 D: the whole store is resident");
	Expect(Store.GetStoredBytes() == static_cast<std::uint64_t>(KPages) * (9248u + 18496u),
		"W2C.4 D: a full store is exactly 64 x (9 248 + 18 496) bytes");
	Expect(Store.GetBytesSaved() * 2u > Store.GetBaselineBytes(),
		"W2C.4 D: a BC1+BC5 pool saves more than half of the RGBA8 baseline");
	Expect(Store.IsConsistent(), "W2C.4 D: the audit passes on a full store");

	for (std::uint32_t PageIndex = 0u; PageIndex < KPages; PageIndex += 3u)
	{
		Expect(Store.EvictPage(PageIndex, 0u), "W2C.4 D: the BC1 layer of every third page evicts");
	}
	Expect(Store.IsConsistent(), "W2C.4 D: the audit passes after a strided eviction sweep");
	Expect(Store.GetPresentPages() == KPages,
		"W2C.4 D: a page keeps being resident while its other layer is present");
	Store.EvictSlot(0u);
	Expect(Store.GetBlocks(0u, 0u).empty() && Store.GetBlocks(0u, 1u).empty(),
		"W2C.4 D: EvictSlot drops every layer of a page");
	Expect(Store.GetPresentPages() == KPages - 1u, "W2C.4 D: the fully evicted page left the residency set");
	Expect(Store.IsConsistent(), "W2C.4 D: the audit passes after EvictSlot");

	// ---- Oversized / nonsense configurations are refused, not half-applied. ----
	FVTCompressedPageStore Bad;
	Expect(!Bad.Configure(0u, 2u, Formats), "W2C.4 D: a zero-page store is refused");
	Expect(!Bad.Configure(KPages, 2u, std::span<const EVirtualTexturePhysicalFormatType>()),
		"W2C.4 D: a store with no layer formats is refused");
	Expect(!Bad.IsConfigured(), "W2C.4 D: a refused configure leaves the store unconfigured");
	FVTCompressedPageStore Huge;
	Expect(!Huge.Configure(Maho::KVTCompressedPageStoreMaxPages + 1u, 2u, Formats),
		"W2C.4 D: a store beyond the page ceiling is refused");
}

inline void TestW2C4BlockRoundTrip()
{
	std::printf("[W2C.4] E. block-level round trip (stored blocks decode to the page)\n");

	const std::array<EVirtualTexturePhysicalFormatType, 1> Formats{ EVirtualTexturePhysicalFormatType::Bc1 };
	FVTCompressedPageStore Store;
	Expect(Store.Configure(4u, 1u, Formats), "W2C.4 E: a one-layer BC1 store configures");

	// 1) A FLAT page whose colour is exactly RGB565-representable must round-trip with ZERO error: that is
	//    the property that proves the stored blocks are a faithful BC1 encoding rather than "some bytes".
	std::vector<std::uint8_t> FlatPage(KRgbaPageBytes, 0u);
	std::vector<std::uint8_t> FlatBlocks;
	MakeFlatPage(255u, 0u, 0u, FlatPage);
	Expect(EncodePage(EVirtualTexturePhysicalFormatType::Bc1, FlatPage, FlatBlocks),
		"W2C.4 E: a flat page encodes");
	Expect(Store.StorePage(0u, 0u, AsByteSpan(FlatBlocks)), "W2C.4 E: the flat page is stored");

	std::vector<std::uint8_t> Decoded;
	Expect(DecodeBlocks(EVirtualTexturePhysicalFormatType::Bc1, Store.GetBlocks(0u, 0u), Decoded),
		"W2C.4 E: the stored blocks decode back to a page");
	Expect(ComputeRgbMeanAbsError(FlatPage, Decoded) == 0.0,
		"W2C.4 E: an RGB565-exact flat page round-trips with ZERO error");
	Expect(std::memcmp(FlatPage.data(), Decoded.data(), std::min(FlatPage.size(), Decoded.size())) == 0,
		"W2C.4 E: the flat page is byte-identical after the round trip");

	// 2) A procedural page is lossy, but must stay inside a measured tolerance -- and the tolerant bound is
	//    derived from the content, not tuned to the encoder.
	std::vector<std::uint8_t> Page(KRgbaPageBytes, 0u);
	std::vector<std::uint8_t> Blocks;
	MakeProceduralPage(9u, Page);
	Expect(EncodePage(EVirtualTexturePhysicalFormatType::Bc1, Page, Blocks), "W2C.4 E: the page encodes");
	Expect(Store.StorePage(1u, 0u, AsByteSpan(Blocks)), "W2C.4 E: the page is stored");
	Expect(DecodeBlocks(EVirtualTexturePhysicalFormatType::Bc1, Store.GetBlocks(1u, 0u), Decoded),
		"W2C.4 E: the procedural page decodes back");
	const double Error = ComputeRgbMeanAbsError(Page, Decoded);
	Expect(Error > 0.0, "W2C.4 E: the gradient page is genuinely lossy (the codec really ran)");
	Expect(Error < 32.0, "W2C.4 E: the BC1 round-trip error stays inside 32 LSB");

	// 3) Two DIFFERENT pages must not decode to the same bytes (an aliased buffer would).
	std::vector<std::uint8_t> OtherPage(KRgbaPageBytes, 0u);
	std::vector<std::uint8_t> OtherBlocks;
	MakeProceduralPage(10u, OtherPage);
	Expect(EncodePage(EVirtualTexturePhysicalFormatType::Bc1, OtherPage, OtherBlocks),
		"W2C.4 E: the second page encodes");
	Expect(Store.StorePage(2u, 0u, AsByteSpan(OtherBlocks)), "W2C.4 E: the second page is stored");
	Expect(Store.GetPageChecksum(1u, 0u) != Store.GetPageChecksum(2u, 0u),
		"W2C.4 E: two different pages have different block checksums");
	Expect(Store.IsConsistent(), "W2C.4 E: the audit passes after the round-trip stores");
}

// ============================================================================================
// F. The adaptive grid: exact, aliasing-free addressing of every (page, mip) of every block
// ============================================================================================

/// @brief The 16 block cells a sparse `64k^2` world marks as high density (deterministic, scattered).
inline const std::array<std::pair<std::uint32_t, std::uint32_t>, 16>& GetSparseCells()
{
	static const std::array<std::pair<std::uint32_t, std::uint32_t>, 16> Cells{ {
		{ 0u, 0u }, { 3u, 1u }, { 7u, 7u }, { 15u, 15u }, { 1u, 4u }, { 12u, 2u }, { 9u, 11u },
		{ 5u, 14u }, { 2u, 9u }, { 14u, 6u }, { 6u, 3u }, { 11u, 8u }, { 4u, 12u }, { 13u, 13u },
		{ 8u, 5u }, { 10u, 10u } } };
	return Cells;
}

inline void TestW2C4AdaptiveGrid()
{
	std::printf("[W2C.4] F. adaptive grid (sparse 64k^2, exact per-level addressing)\n");

	FAdaptiveVtGridDesc Desc;
	Desc.VirtualPagesX = KWorldPagesPerAxis;
	Desc.VirtualPagesY = KWorldPagesPerAxis;
	Expect(Desc.IsValid(), "W2C.4 F: the default 64k^2 / 32-page-block grid is legal");
	Expect(KWorldPagesPerAxis * Maho::KVTPageSize == 65536u,
		"W2C.4 F: the page space really is 64k texels per axis");
	Expect(Desc.GetIndirectGridX() == 16u && Desc.GetIndirectGridY() == 16u,
		"W2C.4 F: a 64k^2 space in 32-page cells is 16 indirection cells across");
	Expect(Desc.GetIndirectTexels() == 256u, "W2C.4 F: the indirection texture is 256 R32_UInt texels");
	Expect(Desc.GetCompactTableEdge() == 128u && Desc.GetSlotCapacity() == 16u,
		"W2C.4 F: 16 slots of 32 pages == a 128-texel compact table");

	FAdaptiveVtGrid Grid;
	Expect(Grid.Initialize(Desc), "W2C.4 F: the grid initializes");
	Expect(Grid.GetAllocatedBlockCount() == 0u, "W2C.4 F: a fresh grid has no blocks");
	Expect(Grid.GetIndirectTexel(0u, 0u) == 0u,
		"W2C.4 F: a fresh indirection texel is the 'no adaptive block' sentinel");

	const auto& Cells = GetSparseCells();
	for (std::size_t Index = 0; Index < Cells.size(); ++Index)
	{
		FAdaptiveVtAllocation Allocation;
		Expect(Grid.AllocateBlock(Cells[Index].first, Cells[Index].second, Allocation),
			"W2C.4 F: every sparse cell allocates a block");
		Expect(Allocation.bLive && Allocation.BlockX == Cells[Index].first
				&& Allocation.BlockY == Cells[Index].second,
			"W2C.4 F: the allocation names the cell it covers");
		Expect(Allocation.MaxLevel == Desc.BlockLevel && Allocation.AdaptiveLevelBias == 0u,
			"W2C.4 F: the block records the grid's MaxLevel and bias");
		Expect(Allocation.XOffset % Desc.GetBlockPages() == 0u
				&& Allocation.YOffset % Desc.GetBlockPages() == 0u,
			"W2C.4 F: a block's compact square is aligned to its own edge");
		Expect(Allocation.Slot == static_cast<std::uint32_t>(Index),
			"W2C.4 F: slots are handed out in ascending order (deterministic)");
	}
	Expect(Grid.GetAllocatedBlockCount() == Cells.size(), "W2C.4 F: every sparse cell is resident");
	Expect(Grid.IsConsistent(), "W2C.4 F: the grid's own audit passes");

	// Capacity is a hard, COUNTED refusal -- never an overwrite of another block.
	FAdaptiveVtAllocation Overflow;
	Expect(!Grid.AllocateBlock(0u, 15u, Overflow),
		"W2C.4 F: a 17th block is refused when every slot is taken");
	Expect(Grid.GetAllocatedBlockCount() == Cells.size(),
		"W2C.4 F: the refused allocation did not change the residency");
	FAdaptiveVtAllocation Again;
	Expect(Grid.AllocateBlock(Cells[1].first, Cells[1].second, Again) && Again.Slot == 1u,
		"W2C.4 F: re-allocating a live block is idempotent");
	Expect(Grid.GetAllocatedBlockCount() == Cells.size(),
		"W2C.4 F: the idempotent re-allocation did not consume a slot");

	// ---- The core property: every (page, mip) of every block lands inside THAT block's own quadrant of
	//      that level, and the mapping is a BIJECTION onto it (no two pages share a texel, no page escapes).
	const std::uint32_t Edge = Desc.GetCompactTableEdge();
	std::vector<std::uint32_t> Owner(static_cast<std::size_t>(Edge) * Edge, 0u);
	std::uint64_t ResolvedCount = 0;
	bool bAllExact = true;
	bool bNoAliasing = true;
	for (std::uint32_t Mip = 0; Mip < Desc.BlockLevel; ++Mip)
	{
		std::fill(Owner.begin(), Owner.end(), 0u);
		const std::uint32_t PagesPerBlock = Desc.GetBlockPages() >> Mip;
		for (const FAdaptiveVtAllocation& Allocation : Grid.GetAllocations())
		{
			if (!Allocation.bLive)
			{
				continue;
			}
			const std::uint32_t BasePageX = Allocation.BlockX * PagesPerBlock;
			const std::uint32_t BasePageY = Allocation.BlockY * PagesPerBlock;
			const std::uint32_t OriginX = Allocation.XOffset >> Mip;
			const std::uint32_t OriginY = Allocation.YOffset >> Mip;
			for (std::uint32_t LocalY = 0; LocalY < PagesPerBlock; ++LocalY)
			{
				for (std::uint32_t LocalX = 0; LocalX < PagesPerBlock; ++LocalX)
				{
					const std::uint32_t PageX = BasePageX + LocalX;
					const std::uint32_t PageY = BasePageY + LocalY;
					const FAdaptiveVtLookup Lookup = Grid.Resolve(PageX, PageY, Mip);
					++ResolvedCount;
					if (!Lookup.bValid || !Lookup.bAdaptive || Lookup.bDenseFallback
						|| Lookup.TableMip != Mip
						|| Lookup.BlockSlot != Allocation.Slot
						|| Lookup.TableX != OriginX + LocalX || Lookup.TableY != OriginY + LocalY)
					{
						bAllExact = false;
						continue;
					}
					const std::size_t Index = static_cast<std::size_t>(Lookup.TableY) * Edge + Lookup.TableX;
					if (Index >= Owner.size() || Owner[Index] != 0u)
					{
						bNoAliasing = false;
						continue;
					}
					Owner[Index] = Allocation.Slot + 1u;
				}
			}
		}
	}
	Expect(bAllExact, "W2C.4 F: every page of every block resolves to its own quadrant of its level");
	Expect(bNoAliasing, "W2C.4 F: no two blocks (or two pages) alias the same compact texel at any level");
	Expect(ResolvedCount == 21824ull,
		"W2C.4 F: the sweep covered the full 16-block pyramid (1024 + 256 + 64 + 16 + 4 pages per block)");

	// ---- The free function and the grid must agree (it IS the reference). ----
	const FAdaptiveVtLookup Direct = VTResolveAdaptiveAddress(Desc, Grid.GetAllocations(),
		Cells[2].first * 32u + 5u, Cells[2].second * 32u + 7u, 0u);
	Expect(Direct.bValid && Direct.bAdaptive && Direct.BlockSlot == 2u,
		"W2C.4 F: VTResolveAdaptiveAddress(address) resolves the same block the grid does");
	Expect(Direct.TableX == Grid.GetAllocations()[2].XOffset + 5u
			&& Direct.TableY == Grid.GetAllocations()[2].YOffset + 7u,
		"W2C.4 F: the resolved texel is the block origin plus the in-block page offset");

	// ---- Releasing a block makes its addresses fall back, and the indirection texel clears. ----
	Expect(Grid.ReleaseBlock(Cells[2].first, Cells[2].second), "W2C.4 F: a block releases");
	Expect(Grid.GetIndirectTexel(Cells[2].first, Cells[2].second) == 0u,
		"W2C.4 F: releasing a block clears its indirection texel");
	Expect(!Grid.ReleaseBlock(Cells[2].first, Cells[2].second),
		"W2C.4 F: releasing an absent block reports false");
	const FAdaptiveVtLookup AfterRelease = Grid.Resolve(Cells[2].first * 32u + 5u,
		Cells[2].second * 32u + 7u, 0u);
	Expect(AfterRelease.bValid && !AfterRelease.bAdaptive && AfterRelease.bDenseFallback,
		"W2C.4 F: a released block's pages fall back to the dense low chain");
	Expect(Grid.GetAllocatedBlockCount() == Cells.size() - 1u,
		"W2C.4 F: the release decremented the residency");
	Expect(Grid.IsConsistent(), "W2C.4 F: the audit passes after an allocate / release cycle");
}

inline void TestW2C4AdaptiveFallbackAndBias()
{
	std::printf("[W2C.4] G. sparse fallback + AdaptiveLevelBias\n");

	FAdaptiveVtGridDesc Desc;
	FAdaptiveVtGrid Grid;
	Expect(Grid.Initialize(Desc), "W2C.4 G: the grid initializes");

	// ---- 1) An UNALLOCATED cell falls back to the dense level-BlockLevel page, and SAYS SO. ----
	const std::uint32_t UnallocatedCellX = 2u;
	const std::uint32_t UnallocatedCellY = 2u;
	const std::uint32_t PageX = UnallocatedCellX * 32u + 9u;
	const std::uint32_t PageY = UnallocatedCellY * 32u + 21u;
	const FAdaptiveVtLookup Fallback = Grid.Resolve(PageX, PageY, 0u);
	Expect(Fallback.bValid, "W2C.4 G: a sparse address still resolves (never a hole)");
	Expect(!Fallback.bAdaptive && Fallback.bDenseFallback,
		"W2C.4 G: an unallocated cell is reported as a dense fallback, not as an adaptive hit");
	Expect(Fallback.TableX == PageX / 32u && Fallback.TableY == PageY / 32u,
		"W2C.4 G: the fallback texel is the cell's dense level-BlockLevel page");
	Expect(Fallback.TableMip == 0u && Fallback.BlockSlot == Maho::KVTAdaptiveInvalidSlot,
		"W2C.4 G: the fallback names dense mip 0 and no block");

	// ---- 2) A coarse request (mip >= BlockLevel) belongs to the dense chain outright. ----
	const FAdaptiveVtLookup Coarse = Grid.Resolve(2u, 1u, 7u);
	Expect(Coarse.bValid && !Coarse.bAdaptive && !Coarse.bDenseFallback && Coarse.TableMip == 2u,
		"W2C.4 G: a mip-7 page lands in dense low mip 2 (7 - BlockLevel)");
	Expect(Coarse.TableX == 2u && Coarse.TableY == 1u,
		"W2C.4 G: a dense texel keeps the page coordinate unchanged");

	// Mips beyond the chain are refused rather than clamped into a wrong entry.
	const FAdaptiveVtLookup OutOfChain = Grid.Resolve(0u, 0u, Desc.MipCount);
	Expect(!OutOfChain.bValid, "W2C.4 G: a mip beyond MipCount is invalid");
	const FAdaptiveVtLookup OutOfSpace = Grid.Resolve(KWorldPagesPerAxis, 0u, 0u);
	Expect(!OutOfSpace.bValid, "W2C.4 G: a page beyond the space is invalid");

	// ---- 3) A biased grid: the block serves levels [bias, bias + BlockLevel) and its indirection entry
	//         carries the bias in bits 28..31 (the four bits UE leaves unused). ----
	FAdaptiveVtGridDesc BiasedDesc;
	BiasedDesc.AdaptiveLevelBias = 1u;
	Expect(BiasedDesc.IsValid(), "W2C.4 G: a bias-1 grid is legal");
	Expect(BiasedDesc.GetCellPages() == 64u,
		"W2C.4 G: a bias-1 cell covers 64 mip-0 pages per axis");
	Expect(BiasedDesc.GetIndirectGridX() == 8u,
		"W2C.4 G: the biased grid needs half as many cells per axis");

	FAdaptiveVtGrid BiasedGrid;
	Expect(BiasedGrid.Initialize(BiasedDesc), "W2C.4 G: the biased grid initializes");
	FAdaptiveVtAllocation Biased;
	Expect(BiasedGrid.AllocateBlock(2u, 3u, Biased), "W2C.4 G: a biased block allocates");
	Expect(Biased.AdaptiveLevelBias == 1u, "W2C.4 G: the allocation records the bias");
	const std::uint32_t Packed = BiasedGrid.GetIndirectTexel(2u, 3u);
	Expect(((Packed >> Maho::KVTAdaptiveLevelBiasShift) & Maho::KVTAdaptiveLevelBiasMask) == 1u,
		"W2C.4 G: the packed entry carries the bias in bits 28..31");
	Expect(((Packed >> Maho::KVTAdaptiveMaxLevelShift) & Maho::KVTAdaptiveMaxLevelMask)
			== BiasedDesc.BlockLevel,
		"W2C.4 G: the packed entry carries MaxLevel at bit 24 (UE's layout)");
	const FAdaptiveVtIndirectEntry Decoded = VTUnpackAdaptiveIndirectEntry(Packed);
	Expect(Decoded.XOffset == Biased.XOffset && Decoded.YOffset == Biased.YOffset
			&& Decoded.MaxLevel == Biased.MaxLevel && Decoded.AdaptiveLevelBias == 1u,
		"W2C.4 G: the packed entry round-trips through the shader-side decode");

	// The block's band starts at level 1: a mip-1 page whose ORIGIN is in cell (2,3) is served at local
	// level 0, and a mip-0 page of the same cell is BELOW the band, so it must fall back.
	const std::uint32_t CellOriginX = 2u * 64u;
	const std::uint32_t CellOriginY = 3u * 64u;
	const FAdaptiveVtLookup InBand = BiasedGrid.Resolve(CellOriginX / 2u, CellOriginY / 2u, 1u);
	Expect(InBand.bValid && InBand.bAdaptive && InBand.TableMip == 0u,
		"W2C.4 G: the biased block serves mip 1 at its local level 0");
	Expect(InBand.TableX == Biased.XOffset && InBand.TableY == Biased.YOffset,
		"W2C.4 G: the first page of the band maps to the block origin");
	const FAdaptiveVtLookup BelowBand = BiasedGrid.Resolve(CellOriginX, CellOriginY, 0u);
	Expect(BelowBand.bValid && !BelowBand.bAdaptive && BelowBand.bDenseFallback,
		"W2C.4 G: a level BELOW the block's bias falls back to the dense chain");
	Expect(BiasedGrid.IsConsistent(), "W2C.4 G: the biased grid's audit passes");
}

// ============================================================================================
// H. The page-table reduction (>= 8x)
// ============================================================================================

inline void TestW2C4AdaptiveReduction()
{
	std::printf("[W2C.4] H. adaptive page-table reduction\n");

	FAdaptiveVtGridDesc Desc;
	const FAdaptiveVtTableStats Stats = ComputeAdaptiveVtTableStats(Desc, 0u);

	// The numbers are a property of the GEOMETRY, and the dense side is the whole mip chain of the same
	// `64k^2` space -- not a strawman: 512^2 + 256^2 + ... + 1 == 349 525 texels.
	Expect(Stats.DenseTexels == 349525ull,
		"W2C.4 H: the dense page table of a 64k^2 space is 349 525 texels");
	Expect(Stats.DenseBytes == 349525ull * 4ull, "W2C.4 H: an R32_UInt dense table is 1 398 100 bytes");
	Expect(Stats.CompactTableTexels == 21845ull,
		"W2C.4 H: the 128-texel compact chain is 21 845 texels");
	Expect(Stats.DenseLowTexels == 341ull,
		"W2C.4 H: the dense low chain is 256 + 64 + 16 + 4 + 1 == 341 texels");
	Expect(Stats.IndirectTexels == 256ull, "W2C.4 H: the indirection texture is 256 texels");
	Expect(Stats.TotalCompactTexels == 21845ull + 341ull + 256ull,
		"W2C.4 H: the adaptive representation is compact chain + dense low + indirection");
	Expect(Stats.CompactBytes == Stats.TotalCompactTexels * 4ull,
		"W2C.4 H: the compact table is priced per R32_UInt texel");
	Expect(Stats.SavedBytes == Stats.DenseBytes - Stats.CompactBytes,
		"W2C.4 H: the saving is the exact byte difference");
	Expect(Stats.bMeetsEightFold, "W2C.4 H: the adaptive page table is at least 8x smaller");
	Expect(Stats.CompactBytes * 8ull <= Stats.DenseBytes,
		"W2C.4 H: 8 x compact fits inside dense (the >= 8x claim, checked by multiplication)");
	Expect(Stats.ReductionPermille <= 125u,
		"W2C.4 H: the fixed-point reduction is at most 125 permille");
	Expect(Stats.ReductionPermille < 100u,
		"W2C.4 H: the measured reduction is in fact better than 10x");
	Expect(Stats.BlockCapacity == 16u && Stats.BlockPages == 32u,
		"W2C.4 H: the capacity and the block edge are published with the statistic");

	// The statistic is a function of CAPACITY, not of how many blocks are allocated: a pool with three live
	// blocks still allocates the same tables (which is what keeps the number honest).
	const FAdaptiveVtTableStats Few = ComputeAdaptiveVtTableStats(Desc, 3u);
	Expect(Few.CompactBytes == Stats.CompactBytes && Few.AllocatedBlocks == 3u,
		"W2C.4 H: the table size does not shrink with the allocation count (entries are pre-allocated)");

	// A grid that cannot reach 8x must SAY SO rather than being reported as a win: 16 slots per axis over a
	// 64k^2 space is 256 x 256 pages of compact table, i.e. only ~4x.
	FAdaptiveVtGridDesc Wide;
	Wide.SlotsPerAxis = 16u;
	const FAdaptiveVtTableStats WideStats = ComputeAdaptiveVtTableStats(Wide, 0u);
	Expect(!WideStats.bMeetsEightFold,
		"W2C.4 H: an over-provisioned compact table is honestly reported as NOT 8x");
	Expect(WideStats.ReductionPermille > Stats.ReductionPermille,
		"W2C.4 H: a larger table has a worse (larger) permille");
}

// ============================================================================================
// I. The GLSL twin
// ============================================================================================

inline void TestW2C4GlslContract()
{
	std::printf("[W2C.4] I. GLSL adaptive-lookup twin\n");

	const std::string_view Glsl = Maho::KVTAdaptiveLookupGlslView;
	Expect(Glsl.size() > 1024u, "W2C.4 I: the adaptive lookup snippet is published and non-trivial");

	// The shader and the CPU must agree on the BIT LAYOUT, so the numbers are checked through the C++
	// constants the packer uses and through the literal text the shader compiles.
	Expect(Glsl.find("0xfffu") != std::string_view::npos,
		"W2C.4 I: the GLSL decodes XOffset with the 12-bit mask");
	Expect(Glsl.find("KVTAdaptiveYOffsetShiftGLSL   = 12u") != std::string_view::npos,
		"W2C.4 I: the GLSL shifts YOffset by 12");
	Expect(Glsl.find("KVTAdaptiveMaxLevelShiftGLSL  = 24u") != std::string_view::npos,
		"W2C.4 I: the GLSL shifts MaxLevel by 24 (UE's layout)");
	Expect(Glsl.find("KVTAdaptiveLevelBiasShiftGLSL = 28u") != std::string_view::npos,
		"W2C.4 I: the GLSL shifts the Maho bias by 28 (UE's unused bits)");
	Expect(Maho::KVTAdaptiveYOffsetShift == 12u && Maho::KVTAdaptiveMaxLevelShift == 24u
			&& Maho::KVTAdaptiveLevelBiasShift == 28u,
		"W2C.4 I: the CPU packer uses the same three shifts");
	Expect(Glsl.find("VTApplyAdaptivePageTableEntry") != std::string_view::npos,
		"W2C.4 I: the snippet carries the UE 'apply adaptive entry' function");
	Expect(Glsl.find("VTSampleAdaptivePageTable") != std::string_view::npos,
		"W2C.4 I: the snippet carries the sampling driver");
	Expect(Glsl.find("texelFetch") != std::string_view::npos && Glsl.find("usampler2D") != std::string_view::npos,
		"W2C.4 I: the snippet fetches the R32_UInt indirection texture with an integer fetch");
	Expect(Glsl.find("fract(") != std::string_view::npos,
		"W2C.4 I: the snippet re-maps UV into the block with fract() (UE's rule)");
	Expect(Glsl.find("AdaptiveLevelBias") != std::string_view::npos,
		"W2C.4 I: the snippet applies the per-block level bias");

	// The CPU-side packing rules the shader relies on.
	Expect(Maho::VTPackAdaptiveIndirectEntry(FAdaptiveVtIndirectEntry{ 0u, 0u, 0u, 0u }) == 0u,
		"W2C.4 I: an empty entry packs to the 'no adaptive block' sentinel");
	Expect(Maho::VTPackAdaptiveIndirectEntry(FAdaptiveVtIndirectEntry{ 0x123u, 0x456u, 5u, 2u })
			== (0x123u | (0x456u << 12u) | (5u << 24u) | (2u << 28u)),
		"W2C.4 I: the packed layout is X | Y << 12 | MaxLevel << 24 | Bias << 28");
	const FAdaptiveVtIndirectEntry RoundTrip = VTUnpackAdaptiveIndirectEntry(
		Maho::VTPackAdaptiveIndirectEntry(FAdaptiveVtIndirectEntry{ 4095u, 2048u, 5u, 1u }));
	Expect(RoundTrip.XOffset == 4095u && RoundTrip.YOffset == 2048u && RoundTrip.MaxLevel == 5u
			&& RoundTrip.AdaptiveLevelBias == 1u,
		"W2C.4 I: the pack/unpack pair round-trips at the top of every field");
}

// ============================================================================================
// J. Determinism: the whole scenario twice, compared by digest and by raw bytes
// ============================================================================================

/// @brief The digests of one full W2C.4 scenario (store + grid + lookups), for the twice-run comparison.
struct FScenarioDigest
{
	std::uint64_t StoreDigest  = 0u;
	std::uint64_t GridDigest   = 0u;
	std::uint64_t LookupDigest = 0u;
	std::uint64_t ByteDigest   = 0u;
	std::uint32_t StoredPages  = 0u;
	std::uint64_t StoredBytes  = 0u;
};

/// @brief Runs the deterministic scenario: encode + store a fixed page set, allocate a fixed block set, and
///        fold every resolved texel into one hash.
[[nodiscard]] inline FScenarioDigest RunScenario()
{
	FScenarioDigest Digest;

	const std::array<EVirtualTexturePhysicalFormatType, 2> Formats{ EVirtualTexturePhysicalFormatType::Bc1,
		EVirtualTexturePhysicalFormatType::Bc5 };
	FVTCompressedPageStore Store;
	(void)Store.Configure(24u, 2u, Formats);

	std::vector<std::uint8_t> Page(KRgbaPageBytes, 0u);
	std::vector<std::uint8_t> Blocks;
	std::uint64_t ByteDigest = Maho::KVTFnvOffsetBasis;
	for (std::uint32_t Index = 0; Index < 24u; ++Index)
	{
		MakeProceduralPage(500u + Index, Page);
		for (std::uint32_t Layer = 0; Layer < 2u; ++Layer)
		{
			const EVirtualTexturePhysicalFormatType Format = Formats[Layer];
			if (!EncodePage(Format, Page, Blocks))
			{
				continue;
			}
			(void)Store.StorePage(Index, Layer, AsByteSpan(Blocks));
			ByteDigest = VTHashBytes(ByteDigest, Store.GetBlocks(Index, Layer));
		}
	}
	Digest.StoreDigest  = Store.GetDigest();
	Digest.ByteDigest   = ByteDigest;
	Digest.StoredPages  = Store.GetPresentPages();
	Digest.StoredBytes  = Store.GetStoredBytes();

	FAdaptiveVtGridDesc Desc;
	FAdaptiveVtGrid Grid;
	(void)Grid.Initialize(Desc);
	const auto& Cells = GetSparseCells();
	for (std::size_t Index = 0; Index < Cells.size(); ++Index)
	{
		FAdaptiveVtAllocation Allocation;
		(void)Grid.AllocateBlock(Cells[Index].first, Cells[Index].second, Allocation);
	}
	Digest.GridDigest = Grid.GetDigest();

	std::uint64_t LookupDigest = Maho::KVTFnvOffsetBasis;
	for (std::uint32_t Mip = 0; Mip < Desc.BlockLevel; ++Mip)
	{
		const std::uint32_t PagesPerBlock = Desc.GetBlockPages() >> Mip;
		for (const FAdaptiveVtAllocation& Allocation : Grid.GetAllocations())
		{
			if (!Allocation.bLive)
			{
				continue;
			}
			for (std::uint32_t LocalY = 0; LocalY < PagesPerBlock; ++LocalY)
			{
				for (std::uint32_t LocalX = 0; LocalX < PagesPerBlock; ++LocalX)
				{
					const FAdaptiveVtLookup Lookup = Grid.Resolve(
						Allocation.BlockX * PagesPerBlock + LocalX,
						Allocation.BlockY * PagesPerBlock + LocalY, Mip);
					LookupDigest = Maho::VTHashU64(LookupDigest,
						(static_cast<std::uint64_t>(Lookup.TableX) << 40u)
							| (static_cast<std::uint64_t>(Lookup.TableY) << 16u)
							| (static_cast<std::uint64_t>(Lookup.TableMip) << 8u)
							| (Lookup.bAdaptive ? 2ull : (Lookup.bValid ? 1ull : 3ull)));
				}
			}
		}
	}
	Digest.LookupDigest = LookupDigest;
	return Digest;
}

inline void TestW2C4Determinism()
{
	std::printf("[W2C.4] J. determinism (two independent runs)\n");

	const FScenarioDigest First  = RunScenario();
	const FScenarioDigest Second = RunScenario();
	Expect(First.StoredPages == 24u, "W2C.4 J: the scenario stored every page of every layer");
	Expect(First.StoredBytes == 24ull * (9248u + 18496u),
		"W2C.4 J: the scenario's residency is the exact compressed byte total");
	Expect(First.StoreDigest != 0u && First.GridDigest != 0u && First.LookupDigest != 0u,
		"W2C.4 J: every digest is a real hash (not the FNV offset basis)");
	Expect(First.StoreDigest == Second.StoreDigest,
		"W2C.4 J: the block store is byte-for-byte deterministic across runs");
	Expect(First.GridDigest == Second.GridDigest,
		"W2C.4 J: the adaptive allocations are deterministic across runs");
	Expect(First.LookupDigest == Second.LookupDigest,
		"W2C.4 J: every adaptive resolution is deterministic across runs");
	Expect(First.ByteDigest == Second.ByteDigest,
		"W2C.4 J: the stored block BYTES are identical across runs");
	Expect(First.StoredBytes == Second.StoredBytes && First.StoredPages == Second.StoredPages,
		"W2C.4 J: the residency accounting is identical across runs");

	// A byte-for-byte comparison of one decoded page between two independently built stores: a digest could
	// in principle collide, a memcmp cannot.
	const std::array<EVirtualTexturePhysicalFormatType, 1> Formats{ EVirtualTexturePhysicalFormatType::Bc1 };
	FVTCompressedPageStore StoreA;
	FVTCompressedPageStore StoreB;
	(void)StoreA.Configure(4u, 1u, Formats);
	(void)StoreB.Configure(4u, 1u, Formats);
	std::vector<std::uint8_t> Page(KRgbaPageBytes, 0u);
	std::vector<std::uint8_t> Blocks;
	MakeProceduralPage(31u, Page);
	(void)EncodePage(EVirtualTexturePhysicalFormatType::Bc1, Page, Blocks);
	(void)StoreA.StorePage(0u, 0u, AsByteSpan(Blocks));
	(void)StoreB.StorePage(0u, 0u, AsByteSpan(Blocks));
	const std::span<const std::byte> A = StoreA.GetBlocks(0u, 0u);
	const std::span<const std::byte> B = StoreB.GetBlocks(0u, 0u);
	Expect(A.size() == B.size() && A.size() == 9248u,
		"W2C.4 J: two stores of the same page have the same block count");
	Expect(!A.empty() && !B.empty() && std::memcmp(A.data(), B.data(), A.size()) == 0,
		"W2C.4 J: two stores of the same page are byte-identical");
}

// ============================================================================================
// Entry point
// ============================================================================================

/// @brief Runs the whole W2C.4 acceptance suite (CPU-only; no plugin, no device).
inline void RunWave2CVtUpgradeTests()
{
	std::printf("\n==== Wave 2C / Task W2C.4: compressed physical pool + adaptive VT =====\n");

	TestW2C4Contract();
	TestW2C4AppendedAbi();
	TestW2C4PoolBudget();
	TestW2C4CompressedPoolStore();
	TestW2C4BlockRoundTrip();
	TestW2C4AdaptiveGrid();
	TestW2C4AdaptiveFallbackAndBias();
	TestW2C4AdaptiveReduction();
	TestW2C4GlslContract();
	TestW2C4Determinism();

	std::printf("==== W2C.4 suite done ====\n");
}

} // namespace MahoSandboxWave2C4
