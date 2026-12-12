/// @file
/// @brief The FROZEN value contract of the virtual-shadow-map mechanism: the S1 virtual address space
///        (page / mip / page-table entry ABI), the S5 receiver mask, the light projection record, the
///        configuration / statistics value types and every GPU record the compute / raster passes
///        consume.
///
/// Why this file is separate from `IVirtualShadowMap.h`: a consumer (`GPUDriven`, `MeshFeature`) needs
/// the RECORD LAYOUTS to build a uniform buffer and the CONSTANTS to hard-code a slot count, but it must
/// never need the service class. Splitting them also keeps the GLSL mirror of each record next to the
/// C++ one (`VsmShaders.h` includes the matching `static_assert`s), which is the only way a byte-offset
/// drift between the two halves can be caught at build time instead of as a black shadow map.
///
/// Contract of this header (each clause is load-bearing):
///   1. **Pure value types.** No Vulkan, no Win32, no allocation. `Math`'s `FVec3` / `FMat4` and the
///      header-only `RHI.Interfaces` value handles (`FRHIBufferHandle`, an 8-byte POD with no Vulkan type
///      behind it) are the only engine types named, and every struct here is trivially copyable so a
///      `memcpy` upload is legal. The handles appear in exactly one place -- the real-mesh caster record
///      of section 10 -- because that record's whole point is naming buffers the CALLER already owns.
///   2. **100% deterministic.** Every function is a pure function of its arguments: no `rand`, no time,
///      no hash containers, no floating-point reduction whose order depends on the build. Two runs of the
///      same input produce `memcmp == 0` output (the S1..S7 regression is asserted on exactly that).
///   3. **`Type` suffix only.** Every type / enum / field ends in `Type` (naming red line), and no
///      identifier in this mechanism uses a `K`-prefixed four-letter synonym for "category".
///   4. **Wave 0 Set 0 slots.** The four groups are `Uniform 0..3`, `SampledTexture 4..11`,
///      `StorageBuffer 12..19`, `StorageImage 20..23`; every shader in `VsmShaders.h` declares its
///      bindings through those bases only (never a literal 20/23 written out by hand).
#pragma once

#include <Math/IMath.h>
// The header-only value handles (`FRHIBufferHandle`) section 10's real-mesh caster record names. This is
// an INCLUDE PATH only (`RHI.Interfaces`), never a link edge: `VirtualShadowMap.dll` still imports nothing
// but `MahoCore.dll + CRT + KERNEL32.dll`.
#include <RHI/IRHI.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) S1 — the virtual address space (the UE 5.6 `FVirtualShadowMap` constants, restated)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Texels along one edge of a physical / virtual shadow page (`128`).
///
/// The shadow map's address space is quantised into pages, and a page is the unit of allocation, of
/// caching and of culling. UE's `VSM_PAGE_SIZE` is 128 too, and the number is not arbitrary: 128 = 2^7
/// means every level of the HZB inside a page is a power-of-two shift, and a `2x2 x 8x8` receiver mask
/// subdivides it exactly (`128 / 8 / 2 = 8` texels per mask cell).
inline constexpr std::uint32_t KVsmPageSize = 128;

/// @brief `log2(KVsmPageSize)` (`7`): the shift that turns a virtual texel into a virtual page address.
inline constexpr std::uint32_t KVsmLog2PageSize = 7;

/// @brief `KVsmPageSize - 1` (`127`): the intra-page texel mask.
inline constexpr std::uint32_t KVsmPageSizeMask = KVsmPageSize - 1u;

/// @brief Virtual pages per edge at mip 0 (`128`) — the level-0 page table is 128 x 128 entries.
inline constexpr std::uint32_t KVsmLevel0DimPagesXY = 128;

/// @brief `log2(KVsmLevel0DimPagesXY)` (`7`): the shift a page address travels per mip level.
inline constexpr std::uint32_t KVsmLog2Level0DimPagesXY = 7;

/// @brief `KVsmPageSize * KVsmLevel0DimPagesXY` = **16 384**: the mip-0 virtual resolution per edge.
inline constexpr std::uint32_t KVsmVirtualMaxResolutionXY = KVsmPageSize * KVsmLevel0DimPagesXY;

/// @brief Levels in the page-table mip chain (`8`: 16 384 -> 8192 -> ... -> 128).
///
/// The chain is what makes "the page I need is not resident, give me the coarser one" a bounded loop:
/// a lookup that misses at mip L walks to `L + 1` and the coarsest level (`8 x 8` pages = a single 128
/// texel page) is always small enough to stay resident.
inline constexpr std::uint32_t KVsmMaxMipLevels = 8;

/// @brief HZB levels inside ONE page (`7`): 128 -> 64 -> ... -> 1.
inline constexpr std::uint32_t KVsmNumHzbLevels = KVsmLog2PageSize;

// ── S5: the receiver mask ───────────────────────────────────────────────────────────────────────

/// @brief Receiver-mask quadrants along one edge (`2`, i.e. a `2x2` grid of quadrants per page).
inline constexpr std::uint32_t KVsmReceiverMaskQuadrants = 2;

/// @brief Receiver-mask cells along one edge of the PAGE (`8`, i.e. an `8x8` cell grid over the page).
///
/// The page therefore carries `8 x 8 = 64` cells, each `128 / 8 = 16` texels on a side. They live in `4`
/// `uint32` words: ONE word per `2x2` quadrant, holding that quadrant's `4x4` sub-grid in bits `0..15`.
/// `2 quadrants x 2 quadrants x 8 cells x 8 cells = 4 x uint32` is exactly the shape the mechanism is
/// specified with, and it is a strict superset of UE's layout: UE keeps two words with the same
/// `1u << (y * 4 + x)` bit expression (`VirtualShadowMapPageMarking.usf:80-84`), Maho keeps four and
/// therefore resolves both axes of the quadrant instead of only the X half.
///
/// A shading point asks "did the primary view actually cover THIS 16x16-texel cell of THIS page?" before
/// it dares to drop a mip — which is what makes S5 correct rather than merely fast.
inline constexpr std::uint32_t KVsmReceiverMaskSize = 8;

/// @brief `log2(KVsmReceiverMaskSize)` (`3`).
inline constexpr std::uint32_t KVsmLog2ReceiverMaskSize = 3;

/// @brief Cells along one edge of a QUADRANT (`8 / 2 = 4`), i.e. a `4x4` sub-grid in bits `0..15`.
inline constexpr std::uint32_t KVsmReceiverMaskQuadrantCells = KVsmReceiverMaskSize / KVsmReceiverMaskQuadrants;

/// @brief `log2(KVsmReceiverMaskQuadrantCells)` (`2`).
inline constexpr std::uint32_t KVsmLog2ReceiverMaskQuadrantCells = 2;

/// @brief Texels per receiver-mask cell along one edge (`128 / 8 = 16`).
inline constexpr std::uint32_t KVsmReceiverMaskCellTexels = KVsmPageSize / KVsmReceiverMaskSize;

/// @brief `uint32` words per page of receiver mask (`4`, one per `2x2` quadrant).
inline constexpr std::uint32_t KVsmReceiverMaskWordsPerPage = KVsmReceiverMaskQuadrants
	* KVsmReceiverMaskQuadrants;

// ── S2: the directional-light clipmap ──────────────────────────────────────────────────────────

/// @brief The first absolute clipmap level (`6`) — UE 5.6's `CVarFirstLevel` default.
inline constexpr std::uint32_t KVsmClipmapFirstLevel = 6;

/// @brief The last absolute clipmap level (`22`).
inline constexpr std::uint32_t KVsmClipmapLastLevel = 22;

/// @brief `22 - 6 + 1` = **17** levels (vs the 4 a CSM has: that is the generational difference).
inline constexpr std::uint32_t KVsmClipmapLevelCount =
	KVsmClipmapLastLevel - KVsmClipmapFirstLevel + 1u;

/// @brief Radius multipliers per level in UE's clipmap: `4` radii of coverage per level edge.
inline constexpr std::uint32_t KVsmClipmapRadiiPerLevel = 4;

/// @brief The absolute clipmap levels whose **mip-0** pages are the DIRECTIONAL light's coarse pages.
///
/// Port of UE 5.6 `VirtualShadowMapClipmap.cpp:57-69` (`FirstCoarseLevel = 15`, `LastCoarseLevel = 18`)
/// plus its hard rule at `:548-556`: the LAST level of the ladder is ALWAYS coarse ("Always mark coarse
/// pages in the last level for clouds/skyatmosphere"). Maho keeps UE's absolute level numbering
/// (`KVsmClipmapFirstLevel = 6` .. `KVsmClipmapLastLevel = 22`), so the two numbers port verbatim.
///
/// The semantic is *not* "a coarser mip of the level a receiver sits in": a directional coarse page is
/// **mip 0 of a coarser clipmap level** (`VirtualShadowMapPageMarking.usf:974-997`). Mip 7 is reserved for
/// local lights / single-page virtual shadow maps (`:999-1010`). This distinction is the whole reason the
/// removed "mark mip 7 for every projection" backstop was wrong.
inline constexpr std::uint32_t KVsmCoarseFirstLevel = 15;

/// @brief The last absolute clipmap level whose mip-0 pages are coarse (`18`); see
///        `KVsmCoarseFirstLevel`.
inline constexpr std::uint32_t KVsmCoarseLastLevel = 18;

/// @brief The default world-space radius of the FIRST clipmap level, in Maho world units (metres).
///
/// Maho's world is metric, UE's is centimetric, so the absolute UE level numbers cannot be used
/// verbatim: `Radius(Level) = NearLevelRadius * 2^(Level - FirstLevel)` puts level 6 at a 4 m radius
/// (a 16 m span across 16 384 texels, i.e. a ~1 mm texel) and level 22 at a 262 km radius. The level
/// ladder therefore covers "centimetre-scale contact shadows" through "shadowed mountains 2000 m out"
/// with one continuous structure instead of a 400 m cut.
inline constexpr float KVsmDefaultNearLevelRadius = 4.0f;

// ── Local lights ───────────────────────────────────────────────────────────────────────────────

/// @brief Cube faces a point light owns (`6`). A spot light owns `1` (a perspective projection).
inline constexpr std::uint32_t KVsmPointLightFaceCount = 6;

/// @brief Faces a spot light owns (`1`).
inline constexpr std::uint32_t KVsmSpotLightFaceCount = 1;

// ── Page flags (both the request flags and the extended / state flags) ─────────────────────────

/// @brief This page was requested by the primary view this frame (the flag page marking writes).
inline constexpr std::uint32_t KVsmPageFlagAllocated = 1u << 0;

/// @brief The page holds geometry that can move, so it may not be promoted to a static cached page.
inline constexpr std::uint32_t KVsmPageFlagDynamicUncached = 1u << 1;

/// @brief The page is rendered every frame because it holds static-cached content that was invalidated.
inline constexpr std::uint32_t KVsmPageFlagStaticUncached = 1u << 2;

/// @brief The page needs the FULL geometry, not just the distance-field / impostor geometry.
inline constexpr std::uint32_t KVsmPageFlagDetailGeometry = 1u << 3;

/// @brief Page marking asked for the page and the cache should re-render its dynamic content.
inline constexpr std::uint32_t KVsmExtFlagInvalidateDynamic = 1u << 4;

/// @brief `InvalidatePrimitive` touched a static caster, so a cached page must be re-rendered.
inline constexpr std::uint32_t KVsmExtFlagInvalidateStatic = 1u << 5;

/// @brief The page's physical content no longer matches the virtual address (a scrolled clipmap ring).
inline constexpr std::uint32_t KVsmExtFlagDirty = 1u << 7;

/// @brief `InvalidatePrimitive` decided this page must stay cached even though its owner is dynamic.
inline constexpr std::uint32_t KVsmExtFlagForceCached = 1u << 9;

// ── The `R32_UInt` page-table entry ABI ────────────────────────────────────────────────────────

/// @brief Bits of physical page X (`0..9`).
inline constexpr std::uint32_t KVsmPageTablePhysXBits = 10;

/// @brief Shift of physical page Y (`10`), i.e. bits `10..19`.
inline constexpr std::uint32_t KVsmPageTablePhysYShift = 10;

/// @brief Mask of one physical page axis (`0x3FF`, 1024 pages = 131 072 texels of pool).
inline constexpr std::uint32_t KVsmPageTablePhysMask = (1u << KVsmPageTablePhysXBits) - 1u;

/// @brief Shift of the `LODOffset` field (`20`): how many mips COARSER the resident page is.
inline constexpr std::uint32_t KVsmPageTableLodShift = 20;

/// @brief Bits of `LODOffset` (`6`).
inline constexpr std::uint32_t KVsmPageTableLodBits = 6;

/// @brief Mask of `LODOffset`.
inline constexpr std::uint32_t KVsmPageTableLodMask = (1u << KVsmPageTableLodBits) - 1u;

/// @brief Bit 26: the resident page was promoted to the STATIC cached pool (S6).
///
/// Bits 26..29 are the only free bits left once UE's `0x40000000` / `0x80000000` flags and the
/// 10 + 10 + 6 address fields are honoured, so the two cache-state bits live here and the GPU decode in
/// `KVsmSamplingGlsl` reads exactly these constants.
inline constexpr std::uint32_t KVsmPageTableFlagStaticCached = 1u << 26;

/// @brief Bit 27: the page is allocated (mapped) at this mip level.
inline constexpr std::uint32_t KVsmPageTableFlagAllocated = 1u << 27;

/// @brief Bit 30 (`0x40000000`, UE's `VSM_PHYSICAL_PAGE_VALID_FOR_RENDERING_FLAG`).
///
/// A page that is valid for rendering has real depth written into it at THIS mip; a page that is only
/// "any mip valid" is a hierarchical pointer to a coarser resident page and must never be rasterized
/// into.
inline constexpr std::uint32_t KVsmPageTableFlagValidForRendering = 0x40000000u;

/// @brief Bit 31 (`0x80000000`, UE's `VSM_PHYSICAL_PAGE_ANY_MIP_VALID_FLAG`).
inline constexpr std::uint32_t KVsmPageTableFlagAnyMipValid = 0x80000000u;

/// @brief Every bit the entry ABI defines; a decode may assert `Packed & ~KVsmPageTableDefinedMask == 0`.
inline constexpr std::uint32_t KVsmPageTableDefinedMask = 0xFFFFFFFFu;

/// @brief Page-table entries for ONE virtual shadow map (the whole 8-level chain): `21 845`.
///
/// `sum_{k=0..7} (128 >> k)^2 = 16384 + 4096 + 1024 + 256 + 64 + 16 + 4 + 1`.
inline constexpr std::uint32_t KVsmPageTableEntriesPerVsm = []() constexpr
{
	std::uint32_t Total = 0;
	for (std::uint32_t Mip = 0; Mip < KVsmMaxMipLevels; ++Mip)
	{
		const std::uint32_t PageDim = KVsmLevel0DimPagesXY >> Mip;
		Total += PageDim * PageDim;
	}
	return Total;
}();

/// @brief Virtual pages along one edge at `MipLevel` (`128 >> MipLevel`).
[[nodiscard]] constexpr std::uint32_t VsmGetLevelPageDim(std::uint32_t MipLevel) noexcept
{
	return (MipLevel < 31u) ? (KVsmLevel0DimPagesXY >> MipLevel) : 1u;
}

/// @brief Virtual texels along one edge at `MipLevel` (`16 384 >> MipLevel`).
[[nodiscard]] constexpr std::uint32_t VsmGetLevelDimsTexels(std::uint32_t MipLevel) noexcept
{
	return VsmGetLevelPageDim(MipLevel) * KVsmPageSize;
}

/// @brief Page-table entry offset of the FIRST page of `MipLevel` inside one VSM's chain.
[[nodiscard]] constexpr std::uint32_t VsmGetLevelPageTableOffset(std::uint32_t MipLevel) noexcept
{
	std::uint32_t Offset = 0;
	for (std::uint32_t Mip = 0; Mip < MipLevel && Mip < KVsmMaxMipLevels; ++Mip)
	{
		const std::uint32_t PageDim = VsmGetLevelPageDim(Mip);
		Offset += PageDim * PageDim;
	}
	return Offset;
}

/// @brief The flat page-table index of one virtual page.
///
/// `VsmBase` is the VSM's base entry in the global page table (`VsmIndex * KVsmPageTableEntriesPerVsm`).
[[nodiscard]] constexpr std::uint32_t VsmCalcPageTableIndex(std::uint32_t VsmBase,
	std::uint32_t MipLevel, std::uint32_t PageX, std::uint32_t PageY) noexcept
{
	const std::uint32_t PageDim = VsmGetLevelPageDim(MipLevel);
	const std::uint32_t ClampedX = (PageX < PageDim) ? PageX : (PageDim - 1u);
	const std::uint32_t ClampedY = (PageY < PageDim) ? PageY : (PageDim - 1u);
	return VsmBase + VsmGetLevelPageTableOffset(MipLevel) + ClampedY * PageDim + ClampedX;
}

/// @brief Coarsens a page address by one mip level (the "step to the parent page" of a mip-chain walk).
[[nodiscard]] constexpr void VsmCoarsenPageAddress(std::uint32_t& InOutPageX,
	std::uint32_t& InOutPageY) noexcept
{
	InOutPageX >>= 1u;
	InOutPageY >>= 1u;
}

/// @brief Upper bound on the number of virtual shadow maps one service instance owns.
///
/// A directional light owns ONE VSM per clipmap level (`17`), plus `4` local lights x `6` cube faces
/// (`24`) = **41**. Every GPU buffer is sized from this at `Initialize`, so a host that needs more local
/// lights raises `FVsmConfig::MaxLocalLights` and pays for it once, at initialization, instead of
/// reallocating per frame.
inline constexpr std::uint32_t KVsmMaxLocalLightsDefault = 4;

/// @brief `KVsmClipmapLevelCount + KVsmMaxLocalLightsDefault * 6` (`17 + 24 = 41`).
inline constexpr std::uint32_t KVsmMaxVsmCountDefault =
	KVsmClipmapLevelCount + (KVsmMaxLocalLightsDefault * KVsmPointLightFaceCount);

/// @brief The projection record's `Meta[3]` flag bits (mirrored by `VSM_PROJ_FLAG_*` in the GLSL core).
inline constexpr std::uint32_t KVsmProjectionFlagReceiverMask = 1u << 0;
inline constexpr std::uint32_t KVsmProjectionFlagClipmap      = 1u << 1;
inline constexpr std::uint32_t KVsmProjectionFlagCubeFace     = 1u << 2;
inline constexpr std::uint32_t KVsmProjectionFlagSpot         = 1u << 3;

/// @brief This clipmap level is a COARSE level, so it owns the directional light's coarse pages.
///
/// The GPU twin of `VSM_PROJ_FLAG_IS_COARSE_CLIP_LEVEL` (`VirtualShadowMapClipmap.cpp:548-556`): set for
/// every level in `KVsmCoarseFirstLevel .. KVsmCoarseLastLevel` and for the LAST level of the ladder.
inline constexpr std::uint32_t KVsmProjectionFlagCoarseClipLevel = 1u << 4;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) CPU-side POD value carriers — the unsigned texel-coordinate vector and the 64-bit double matrix
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A two-component UNSIGNED 32-bit vector — the CPU carrier of every `uint2` this mechanism names.
///
/// `Math/IMath.h` publishes `FVec2` / `FVec3` / `FVec4` (all `float`) and no integer counterpart, while the
/// frozen M4 contract spells two quantities as a `uint2`:
///   - `FVsmGpuPageMarkerConfig::PixelStride`, the per-axis stride the page-marking dispatch walks the screen
///     with: `uint2 PixelStride;` at
///     `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:386`, set from
///     `r.Shadow.Virtual.PageMarkingPixelStrideX/Y` and clamped to `[1, 128]` at
///     `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:383-396, 2191-2193`;
///   - the primary view's INTEGRAL pixel extent: UE's kernel narrows the extent with
///     `uint2(View.ViewRectMin.xy + View.ViewSizeAndInvSize.xy)` in its own viewport rejection
///     (`VirtualShadowMapPageMarking.usf:467-473`), i.e. the integer form of that float4 row is a `uint2`
///     too. Maho's marker desc keeps size and reciprocal in ONE `FVec4 ScreenParams` (`xy` = extent,
///     `zw` = `1/extent`), so this vector is the shared integer form of the size alone.
///
/// It lives in this public value contract rather than in one stage's private header because a stride and an
/// extent are the same four bytes in every stage that marks, allocates or rasters pages: a struct declared
/// twice is two distinct types that cannot cross one interface, which is the exact drift this header exists
/// to prevent. It is deliberately NOT promoted to `Math`'s public interface — that would be an engine-wide
/// type change for one plugin's records, and `Math` owns float geometry, not texel bookkeeping.
///
/// Unsigned is load-bearing: a negative pixel stride and a negative texel offset are both meaningless, and a
/// `uint2` makes the kernel's `PixelPos >= uint2(extent)` rejection (`VirtualShadowMapPageMarking.usf:467-473`)
/// an unsigned compare.
struct FVec2U32
{
	std::uint32_t X = 0;
	std::uint32_t Y = 0;

	[[nodiscard]] constexpr bool operator==(const FVec2U32&) const noexcept = default;
};

static_assert(sizeof(FVec2U32) == 8 && std::is_trivially_copyable_v<FVec2U32>,
	"FVec2U32 must stay 8 tightly packed bytes: it is the CPU mirror of a GLSL `uvec2` (std430 alignment 8)");

/// @brief A 4x4 DOUBLE matrix, column-major, column-vector convention (`M * v`).
///
/// Why `double` and not `FMat4`: a level-22 clipmap has a 262 km radius, and a `float` only has 24 bits
/// of mantissa — at that scale one ULP is 16 mm, which is larger than the whole level-6 page. The
/// clipmap matrices are therefore built and composed in double and only the final GPU upload narrows to
/// `float` (where the shader's own precision is the only thing left to blame). Determinism is unaffected:
/// `double` arithmetic is IEEE-754 exact-order like `float`, and no operation here depends on a
/// reduction order the compiler may reassociate.
struct FVsmMat4D
{
	double M[16] = {
		1.0, 0.0, 0.0, 0.0,
		0.0, 1.0, 0.0, 0.0,
		0.0, 0.0, 1.0, 0.0,
		0.0, 0.0, 0.0, 1.0 };

	[[nodiscard]] static constexpr FVsmMat4D Identity() noexcept
	{
		return FVsmMat4D{};
	}

	[[nodiscard]] constexpr double At(int Col, int Row) const noexcept
	{
		return M[Col * 4 + Row];
	}

	constexpr void Set(int Col, int Row, double Value) noexcept
	{
		M[Col * 4 + Row] = Value;
	}

	[[nodiscard]] FVsmMat4D operator*(const FVsmMat4D& Rhs) const noexcept
	{
		FVsmMat4D Result{};
		for (int Col = 0; Col < 4; ++Col)
		{
			for (int Row = 0; Row < 4; ++Row)
			{
				double Sum = 0.0;
				for (int K = 0; K < 4; ++K)
				{
					Sum += At(K, Row) * Rhs.At(Col, K);
				}
				Result.Set(Col, Row, Sum);
			}
		}
		return Result;
	}

	/// @brief `M * (X, Y, Z, 1)`, four components (the caller divides by `W` when it needs NDC).
	[[nodiscard]] std::array<double, 4> TransformPoint(double X, double Y, double Z) const noexcept
	{
		std::array<double, 4> Result{};
		for (int Row = 0; Row < 4; ++Row)
		{
			Result[static_cast<std::size_t>(Row)] =
				At(0, Row) * X + At(1, Row) * Y + At(2, Row) * Z + At(3, Row);
		}
		return Result;
	}

	/// @brief Narrows to the upload format. `double` -> `float` is a deliberate, documented loss.
	[[nodiscard]] FMat4 ToFloat() const noexcept
	{
		FMat4 Result{};
		for (int Index = 0; Index < 16; ++Index)
		{
			Result.M[Index] = static_cast<float>(M[Index]);
		}
		return Result;
	}
};

static_assert(sizeof(FVsmMat4D) == 128 && std::is_trivially_copyable_v<FVsmMat4D>,
	"FVsmMat4D must stay 16 packed doubles (a CPU-only carrier: it is never uploaded)");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Enums — every one appended-only, every one spelled `Type`
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which projection a virtual shadow map uses (S2 / S5).
enum class EVsmLightType : std::uint32_t
{
	Directional = 0, ///< a 17-level Reverse-Z orthographic clipmap
	Point       = 1, ///< a 6-face cube, each face its own perspective VSM
	Spot        = 2, ///< a single perspective VSM over the cone
};

/// @brief How a page's mip level is chosen when sampling (the S5 `MipModeLocal` contract).
enum class EVsmMipModeType : std::uint32_t
{
	/// @brief `floor(log2(pixel footprint in level-0 texels))` — the sampling default.
	FromFootprint = 0,
	/// @brief Always mip 0 (a receiver mask is unavailable, so dropping a mip would be unsafe).
	Fixed         = 1,
};

/// @brief Why a primitive invalidated pages (the S6 `InvalidatePrimitive` reason).
///
/// The three values are UE's (`Added` / `Updated` / `Removed`) because each maps to a different physical
/// page treatment: `Added` and `Updated` must re-render every intersecting page, while `Removed` must
/// re-render only the pages whose content the primitive was the LAST occupant of (a page with other
/// casters still standing keeps its depth).
enum class EVsmInvalidationReasonType : std::uint32_t
{
	Added   = 0,
	Updated = 1,
	Removed = 2,
};

/// @brief The cache state of one physical page (S6).
enum class EVsmPageStateType : std::uint32_t
{
	Free     = 0, ///< the pool slot holds no page
	Dynamic  = 1, ///< rendered every frame the page is requested
	Static   = 2, ///< promoted after `FramesStaticThreshold` unchanged frames; reused with no re-render
	Retired  = 3, ///< still resident but no longer requested (an eviction candidate)
};

/// @brief How a shading point samples a virtual shadow map (S7).
enum class EVsmSamplingModeType : std::uint32_t
{
	SingleTap = 0, ///< one depth compare at the receiver's own texel (the hard / debug path)
	Smrt      = 1, ///< the SMRT cone trace (soft shadows)
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) S1 — the page-table entry and the receiver mask
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One `R32_UInt` page-table entry, decoded.
///
/// The encode / decode pair is the single source of truth for the 32-bit ABI, and the GLSL mirror in
/// `KVsmSamplingGlsl` reads the same bit positions. `static_assert`s below pin the arithmetic; the
/// round-trip test pins the behaviour.
struct FVsmPageTableEntry
{
	std::uint32_t PhysPageX          = 0;     ///< bits  0..9
	std::uint32_t PhysPageY          = 0;     ///< bits 10..19
	std::uint32_t LodOffset          = 0;     ///< bits 20..25
	bool          bStaticCached      = false; ///< bit  26
	bool          bAllocated         = false; ///< bit  27
	bool          bAnyMipValid       = false; ///< bit  31
	bool          bValidForRendering = false; ///< bit  30

	/// @brief `true` when a page is resident AT THIS mip (any-mip valid AND no coarser offset).
	[[nodiscard]] constexpr bool IsResidentAtThisMip() const noexcept
	{
		return bAnyMipValid && LodOffset == 0u;
	}

	[[nodiscard]] constexpr bool operator==(const FVsmPageTableEntry&) const noexcept = default;
};

/// @brief The 32-bit `R32_UInt` page-table payload (one value per virtual page per mip level).
struct FVsmPackedPageTableEntry
{
	std::uint32_t Packed = 0;

	[[nodiscard]] constexpr bool operator==(const FVsmPackedPageTableEntry&) const noexcept = default;
};

static_assert(KVsmPageTablePhysYShift == KVsmPageTablePhysXBits,
	"the two physical page axes must be adjacent so one shift expresses the ABI");
static_assert(KVsmPageTableLodShift == KVsmPageTablePhysYShift + KVsmPageTablePhysXBits,
	"LODOffset must sit immediately above the physical page address");
static_assert(KVsmPageTableLodShift + KVsmPageTableLodBits == 26,
	"the cache-state bits must start exactly at bit 26 (bits 26..29 are the only free ones)");
static_assert((KVsmPageTableFlagValidForRendering & KVsmPageTableFlagAnyMipValid) == 0,
	"the two top flags must not alias");
static_assert(KVsmPageTableFlagAllocated < KVsmPageTableFlagValidForRendering,
	"the cache-state bits must stay below UE's top flags");
static_assert(KVsmVirtualMaxResolutionXY == 16384u,
	"S1 is specified as a 16 384 x 16 384 virtual shadow resolution");
static_assert(KVsmPageTableEntriesPerVsm == 21845u,
	"the 8-level page-table chain is 21 845 entries per virtual shadow map");
static_assert(KVsmClipmapLevelCount == 17u, "S2 is specified as a 17-level directional clipmap");
static_assert(KVsmReceiverMaskWordsPerPage == 4u, "S5 is specified as 2x2 quadrants x 8x8 cells = 4 x uint32");
static_assert(KVsmReceiverMaskCellTexels == 16u && KVsmReceiverMaskQuadrantCells == 4u,
	"a mask cell is 16 texels: 8 cells of 16 texels span a 128-texel page, and 4 cells of 16 texels span a "
	"64-texel quadrant (4x4 bits in the low half of each word, exactly like UE's `y * 4 + x`)");
static_assert(KVsmReceiverMaskQuadrantCells * KVsmReceiverMaskQuadrantCells <= 32u,
	"a quadrant's sub-grid must fit in ONE uint32 (4x4 = 16 bits)");
static_assert(KVsmReceiverMaskQuadrants * KVsmReceiverMaskQuadrantCells == KVsmReceiverMaskSize,
	"the 2x2 quadrants of 4x4 cells must tile the page's 8x8 cell grid exactly");

/// @brief Encodes one page-table entry into its `R32_UInt` payload.
///
/// Out-of-range fields are clamped, never wrapped: a physical page address that silently wrapped would
/// point at ANOTHER page's depth, which reads as a plausible but wrong shadow — the worst possible
/// failure mode.
[[nodiscard]] constexpr FVsmPackedPageTableEntry VsmEncodePageTableEntry(
	const FVsmPageTableEntry& Entry) noexcept
{
	std::uint32_t Packed = 0;
	Packed |= static_cast<std::uint32_t>(
		std::min<std::uint32_t>(Entry.PhysPageX, KVsmPageTablePhysMask));
	Packed |= static_cast<std::uint32_t>(
		std::min<std::uint32_t>(Entry.PhysPageY, KVsmPageTablePhysMask)) << KVsmPageTablePhysYShift;
	Packed |= static_cast<std::uint32_t>(
		std::min<std::uint32_t>(Entry.LodOffset, KVsmPageTableLodMask)) << KVsmPageTableLodShift;
	if (Entry.bStaticCached)
	{
		Packed |= KVsmPageTableFlagStaticCached;
	}
	if (Entry.bAllocated)
	{
		Packed |= KVsmPageTableFlagAllocated;
	}
	if (Entry.bValidForRendering)
	{
		Packed |= KVsmPageTableFlagValidForRendering;
	}
	if (Entry.bAnyMipValid || Entry.bValidForRendering)
	{
		// A page that is valid for rendering is by definition also "any mip valid": that is the
		// invariant UE's `ShadowEncodePageTable` maintains, and the one the S1 round-trip test pins.
		Packed |= KVsmPageTableFlagAnyMipValid;
	}
	return FVsmPackedPageTableEntry{ Packed };
}

/// @brief Decodes a `R32_UInt` page-table payload back into its fields (exact inverse of the encoder).
[[nodiscard]] constexpr FVsmPageTableEntry VsmDecodePageTableEntry(
	const FVsmPackedPageTableEntry& Payload) noexcept
{
	FVsmPageTableEntry Entry;
	Entry.PhysPageX = Payload.Packed & KVsmPageTablePhysMask;
	Entry.PhysPageY = (Payload.Packed >> KVsmPageTablePhysYShift) & KVsmPageTablePhysMask;
	Entry.LodOffset = (Payload.Packed >> KVsmPageTableLodShift) & KVsmPageTableLodMask;
	Entry.bStaticCached      = (Payload.Packed & KVsmPageTableFlagStaticCached) != 0u;
	Entry.bAllocated         = (Payload.Packed & KVsmPageTableFlagAllocated) != 0u;
	Entry.bValidForRendering = (Payload.Packed & KVsmPageTableFlagValidForRendering) != 0u;
	Entry.bAnyMipValid       = (Payload.Packed & KVsmPageTableFlagAnyMipValid) != 0u;
	return Entry;
}

/// @brief One page's `2x2 x 8x8` receiver mask (`4 x uint32`, `256` bits).
///
/// A bit is set when at least one PRIMARY VIEW pixel that is shaded by this page landed inside that
/// 8x8-texel cell of that quadrant. It is the only information that distinguishes "this page is
/// resident" from "this page is resident AND some of it is actually on screen", which is what makes
/// dropping a mip safe (S5) and what makes a local light's VSM correct instead of shadow-acne soup.
struct FVsmReceiverMask
{
	std::uint32_t Word[KVsmReceiverMaskWordsPerPage] = { 0u, 0u, 0u, 0u };

	[[nodiscard]] constexpr bool operator==(const FVsmReceiverMask&) const noexcept = default;

	/// @brief Sets the bit for virtual texel `(VirtualX, VirtualY)` inside a 128-texel page.
	///
	/// Out-of-page coordinates are ignored (a caller that clamped its address already never produces one,
	/// and silently wrapping into another quadrant would mark a page that is not on screen).
	constexpr void Mark(std::uint32_t VirtualX, std::uint32_t VirtualY) noexcept
	{
		if (VirtualX >= KVsmPageSize || VirtualY >= KVsmPageSize)
		{
			return;
		}
		const std::uint32_t QuadrantTexels = KVsmPageSize / KVsmReceiverMaskQuadrants; // 64
		const std::uint32_t QuadrantX = VirtualX / QuadrantTexels;
		const std::uint32_t QuadrantY = VirtualY / QuadrantTexels;
		const std::uint32_t CellX = (VirtualX % QuadrantTexels) / KVsmReceiverMaskCellTexels;
		const std::uint32_t CellY = (VirtualY % QuadrantTexels) / KVsmReceiverMaskCellTexels;
		// The word is the quadrant; the bit is the quadrant-local cell. `y * 4 + x` is UE's exact bit
		// expression (`VirtualShadowMapPageMarking.usf:84`), so a reader who knows UE's kernel knows this.
		Word[(QuadrantY * KVsmReceiverMaskQuadrants) + QuadrantX] |=
			1u << ((CellY * KVsmReceiverMaskQuadrantCells) + CellX);
	}

	/// @brief Reads the bit for virtual texel `(VirtualX, VirtualY)` (never sets anything).
	[[nodiscard]] constexpr bool Test(std::uint32_t VirtualX, std::uint32_t VirtualY) const noexcept
	{
		if (VirtualX >= KVsmPageSize || VirtualY >= KVsmPageSize)
		{
			return false;
		}
		const std::uint32_t QuadrantTexels = KVsmPageSize / KVsmReceiverMaskQuadrants;
		const std::uint32_t QuadrantX = VirtualX / QuadrantTexels;
		const std::uint32_t QuadrantY = VirtualY / QuadrantTexels;
		const std::uint32_t CellX = (VirtualX % QuadrantTexels) / KVsmReceiverMaskCellTexels;
		const std::uint32_t CellY = (VirtualY % QuadrantTexels) / KVsmReceiverMaskCellTexels;
		return (Word[(QuadrantY * KVsmReceiverMaskQuadrants) + QuadrantX]
			& (1u << ((CellY * KVsmReceiverMaskQuadrantCells) + CellX))) != 0u;
	}

	/// @brief Unions `Rhs` into this mask (the page-marking accumulate).
	constexpr void Merge(const FVsmReceiverMask& Rhs) noexcept
	{
		for (std::uint32_t Index = 0; Index < KVsmReceiverMaskWordsPerPage; ++Index)
		{
			Word[Index] |= Rhs.Word[Index];
		}
	}

	/// @brief `true` when every bit `Rhs` sets is also set here (a strict superset test).
	[[nodiscard]] constexpr bool Contains(const FVsmReceiverMask& Rhs) const noexcept
	{
		for (std::uint32_t Index = 0; Index < KVsmReceiverMaskWordsPerPage; ++Index)
		{
			if ((Word[Index] & Rhs.Word[Index]) != Rhs.Word[Index])
			{
				return false;
			}
		}
		return true;
	}

	/// @brief `true` when the two masks share at least one cell — the S5 intersection test.
	///
	/// This is exactly `IntersectMask8x8` in `VirtualShadowMapPageOverlap.ush:108-140`: only a page whose
	/// mask actually intersects the screen rectangle counts as "overlapping this rectangle", which is what
	/// keeps a page that merely happens to be inside the rectangle's bounding box from being marked as a
	/// receiver it never was.
	[[nodiscard]] constexpr bool Intersects(const FVsmReceiverMask& Rhs) const noexcept
	{
		for (std::uint32_t Index = 0; Index < KVsmReceiverMaskWordsPerPage; ++Index)
		{
			if ((Word[Index] & Rhs.Word[Index]) != 0u)
			{
				return true;
			}
		}
		return false;
	}

	/// @brief Population count over all four words.
	[[nodiscard]] constexpr std::uint32_t CountBits() const noexcept
	{
		std::uint32_t Total = 0;
		for (std::uint32_t Index = 0; Index < KVsmReceiverMaskWordsPerPage; ++Index)
		{
			Total += static_cast<std::uint32_t>(std::popcount(Word[Index]));
		}
		return Total;
	}

	[[nodiscard]] constexpr bool IsEmpty() const noexcept
	{
		return Word[0] == 0u && Word[1] == 0u && Word[2] == 0u && Word[3] == 0u;
	}

	/// @brief Every cell set: "this whole page may be sampled".
	///
	/// This is `MarkFullPageReceiverMask` (`VirtualShadowMapPageMarking.usf:929-936`), which stores
	/// `0xFFFF` into all four mask words of a COARSE page. The reason it must be FULL: a coarse page is the
	/// lowest-resolution data available everywhere (`r.Shadow.Virtual.MarkCoarsePagesDirectional`'s own
	/// description), so any 16-texel cell of it can be sampled by a consumer that has no screen pixel of
	/// its own (volumetric fog, translucent light volumes). A partial mask would make the instance cull
	/// skip geometry in the "unused" cells and the coarse page would sample an unwritten (far) texel --
	/// i.e. it would leak light exactly where it was supposed to be the backstop.
	[[nodiscard]] static constexpr FVsmReceiverMask Full() noexcept
	{
		FVsmReceiverMask Result;
		for (std::uint32_t& Value : Result.Word)
		{
			Value = 0xFFFFu;
		}
		return Result;
	}
};

static_assert(sizeof(FVsmReceiverMask) == 16 && std::is_trivially_copyable_v<FVsmReceiverMask>,
	"the receiver mask must stay 16 tightly packed bytes (4 x uint32, std430-friendly)");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) S2 — the clipmap level and the scroll bookkeeping
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One level of the directional clipmap: its projection plus the page grid derived from it.
struct FVsmClipmapLevel
{
	/// @brief The ABSOLUTE level index (`FirstLevel .. LastLevel`, e.g. `6 .. 22`).
	std::uint32_t Level = 0;

	/// @brief `NearLevelRadius * 2^(Level - FirstLevel)` — UE's `GetLevelRadius` with a metric basis.
	double LevelRadius = 0.0;

	/// @brief `2 * LevelRadius` — the orthographic half extent (UE's `HalfLevelDim`).
	double HalfLevelDim = 0.0;

	/// @brief Full world span of the level: `2 * HalfLevelDim` = `4 * LevelRadius`.
	double LevelWorldSpan = 0.0;

	/// @brief World size of ONE page: `LevelWorldSpan / KVsmLevel0DimPagesXY`.
	double PageWorldSize = 0.0;

	/// @brief World size of ONE texel at mip 0: `PageWorldSize / KVsmPageSize`.
	double TexelWorldSize = 0.0;

	/// @brief The snapped level centre, in LIGHT VIEW space (`x`, `y`) and world `z`.
	double CenterX = 0.0;
	double CenterY = 0.0;
	double CenterZ = 0.0;

	/// @brief The snapped centre, back in WORLD space (what the culler and the marker use).
	double WorldCenterX = 0.0;
	double WorldCenterY = 0.0;
	double WorldCenterZ = 0.0;

	/// @brief `-CenterX / PageWorldSize`, `-CenterY / PageWorldSize` — the toroidal page origin.
	///
	/// The clipmap is TOROIDAL: a page address is `(PageX mod 128, PageY mod 128)`, so when the centre
	/// scrolls by one page only the ring of pages that wrapped has to be re-rendered. These two integers
	/// are the scroll state the page cache keys on (`FVsmClipmapScroll`).
	std::int64_t PageOriginX = 0;
	std::int64_t PageOriginY = 0;

	/// @brief `ZScale` of the Reverse-Z orthographic projection.
	double ZScale = 0.0;

	/// @brief `ZOffset` of the Reverse-Z orthographic projection.
	double ZOffset = 0.0;

	/// @brief The level's own Reverse-Z orthographic `view -> clip` (light view space to NDC).
	FVsmMat4D ViewToClip = FVsmMat4D::Identity();

	/// @brief `ViewToClip * WorldToLightView` — the matrix a page raster and the marker both use.
	FVsmMat4D WorldToClip = FVsmMat4D::Identity();

	/// @brief `WorldToClip` narrowed for the GPU upload (the only `float` in this struct).
	FMat4 WorldToClipFloat = FMat4::Identity();

	[[nodiscard]] bool IsValid() const noexcept
	{
		return LevelWorldSpan > 0.0 && PageWorldSize > 0.0 && LevelRadius > 0.0;
	}
};

static_assert(std::is_trivially_copyable_v<FVsmClipmapLevel>,
	"a clipmap level must be memcpy-able (the CPU mirror is snapshotted for the determinism check)");

/// @brief How far a clipmap level's page grid scrolled between two frames (S6 invalidation input).
///
/// `DeltaPages*` is the number of WHOLE pages the snapped centre moved; every page whose toroidal address
/// fell inside the wrapped ring is invalidated, which is `|DeltaPagesX| * 128 + |DeltaPagesY| * 128`
/// pages at worst — 1.6% of a level for a one-page scroll, not 100%.
struct FVsmClipmapScroll
{
	std::int64_t DeltaPagesX = 0;
	std::int64_t DeltaPagesY = 0;
	std::uint32_t InvalidatedPages = 0;
	std::uint32_t TotalPages = 0;

	/// @brief The fraction of the level's pages that did NOT have to be re-rendered.
	[[nodiscard]] double GetReuseFraction() const noexcept
	{
		if (TotalPages == 0u)
		{
			return 0.0;
		}
		const std::uint32_t Reused = (InvalidatedPages < TotalPages)
			? (TotalPages - InvalidatedPages) : 0u;
		return static_cast<double>(Reused) / static_cast<double>(TotalPages);
	}
};

/// @brief The full 17-level clipmap a directional light owns, plus the scroll bookkeeping.
struct FVsmDirectionalClipmap
{
	std::vector<FVsmClipmapLevel> Levels;
	std::uint32_t                 FirstLevel = KVsmClipmapFirstLevel;
	std::uint32_t                 LastLevel  = KVsmClipmapLastLevel;
	std::uint32_t                 ResolutionLodBias = 0;
	std::uint32_t                 VsmIndexBase = 0;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return !Levels.empty() && Levels[0].IsValid();
	}

	[[nodiscard]] std::uint32_t GetLevelCount() const noexcept
	{
		return static_cast<std::uint32_t>(Levels.size());
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) S4 — the HZB (the conservative MIN Reverse-Z contract, restated locally)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One level of a conservative MIN Reverse-Z HZB pyramid (row-major floats).
struct FVsmHzbLevel
{
	std::uint32_t      Width  = 0;
	std::uint32_t      Height = 0;
	std::vector<float> Depth;
};

/// @brief The whole pyramid; level 0 is the source depth (copied, never referenced).
///
/// **CPU verification only.** `VsmBuildHzbPyramid` / `VsmSetupPageHzbRect` / `VsmIsPageVisibleHzb` are the
/// S4 mathematics, and the S4 acceptance block in the Sandbox is their only caller. The PRODUCTION path
/// marks no HZB: a page can only be culled against its real SCREEN rectangle
/// (`VirtualShadowMapPageOverlap.ush:214-253` evaluates exactly that rectangle), and this plugin never
/// receives the primary view's view-projection, so no rectangle exists and `FVsmStats` carries no cull
/// counter. There is therefore no `SetHzbPyramid` / `GetHzbPyramid` on the service: publishing a
/// pyramid nobody can consume was a second truth source with no producer.
///
/// The contract is `GPUDriven/Hzb.h`'s, restated here so `VirtualShadowMap.dll` has no compile-time or
/// run-time dependency on the virtual-geometry plugin:
///   - Reverse-Z (`1` = near, `0` = far): a parent texel is the **MIN** of its children, i.e. the FARTHEST
///     occluder in that block. MIN is the conservative reduction under Reverse-Z (`MAX` is the
///     standard-depth rule and is NOT interchangeable).
///   - An odd extent's missing children are IGNORED (clamp-to-edge), which can only make the parent
///     NEARER and therefore the test STRICTER — the safe direction. Filling them with `0.0` would
///     saturate every odd level to all-far and silently disable culling there.
///   - Level count is `floor(log2(max(W, H))) + 1`, so the top level is a single texel.
struct FVsmHzbPyramid
{
	std::vector<FVsmHzbLevel> Levels;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return !Levels.empty() && Levels[0].Width > 0u && Levels[0].Height > 0u;
	}

	[[nodiscard]] std::uint32_t GetLevelCount() const noexcept
	{
		return static_cast<std::uint32_t>(Levels.size());
	}
};

/// @brief An INCLUSIVE screen-space pixel rectangle (the HZB page test's input).
struct FVsmScreenRect
{
	std::int32_t  MinX   = 0;
	std::int32_t  MinY   = 0;
	std::int32_t  MaxX   = -1;
	std::int32_t  MaxY   = -1;
	std::uint32_t HzbLevel = 0;

	[[nodiscard]] constexpr bool IsEmpty() const noexcept
	{
		return MaxX < MinX || MaxY < MinY;
	}

	[[nodiscard]] constexpr std::int32_t GetWidth() const noexcept
	{
		return (MaxX >= MinX) ? (MaxX - MinX + 1) : 0;
	}

	[[nodiscard]] constexpr std::int32_t GetHeight() const noexcept
	{
		return (MaxY >= MinY) ? (MaxY - MinY + 1) : 0;
	}
};

/// @brief The pre-computed state of ONE page-rect HZB test (`SetupPageHZBRect`, S4).
struct FVsmPageHzbRect
{
	FVsmScreenRect ScreenRect{};

	/// @brief `KVsmLog2PageSize - 1 - ScreenRect.HzbLevel`: shift from a virtual page index to an HZB texel.
	std::uint32_t HzbLevelPageSizeShift = 0;

	/// @brief `(1 << HzbLevelPageSizeShift) - 1`: the inclusive in-page HZB texel mask.
	std::uint32_t HzbLevelPageSizeInclusive = 0;

	/// @brief The page rectangle the rect covers (inclusive), after clamping to the mapped region.
	std::int32_t RectPagesMinX = 0;
	std::int32_t RectPagesMinY = 0;
	std::int32_t RectPagesMaxX = -1;
	std::int32_t RectPagesMaxY = -1;

	/// @brief `true` when clamping actually reduced the rect (unmapped pages exist → treat as visible).
	bool bWasPageRectClipped = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) S5 / S7 — the light projection record and the SMRT sample contract
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One virtual shadow map's projection, as the GPU sees it (the SSBO / uniform record).
///
/// 176 bytes, std430-compatible (`mat4` + `mat4` + three 16-byte rows). The `Meta` / `Params` /
/// `LightParams` rows carry everything else so a shader never has to guess a level's configuration, and
/// so the page-marking kernel can be driven purely by iterating the projection table.
struct alignas(16) FVsmLightProjectionGpu
{
	/// @brief world -> shadow UV (`xy` in `[0,1]`, `z` = Reverse-Z depth, `w` = 1 for an ortho).
	FMat4 WorldToShadowUv = FMat4::Identity();

	/// @brief shadow view -> clip (the perspective / ortho projection the face or level uses).
	FMat4 ShadowViewToClip = FMat4::Identity();

	/// @brief `x` = page-table base entry, `y` = mip level this map is sampled at, `z` = level texel
	///        dimension, `w` = packed flags (`1` = receiver mask on, `2` = clipmap, `4` = cube face,
	///        `8` = spot light).
	std::uint32_t Meta[4] = { 0u, 0u, 0u, 0u };

	/// @brief `x` = `ResolutionLodBias`, `y` = `GlobalResolutionLodBias`,
	///        `z` = absolute clipmap level (clipmap record) / `MinMipLevel` (local light),
	///        `w` = the light's **`SourceRadius` in metres** for a local light, `0` for a clipmap.
	///
	/// `w` is UE's `FLightShaderParameters::SourceRadius` (`Engine/Source/Runtime/Engine/Public/
	/// SceneManagement.h:1238`, filled from `ULightComponent`'s own `SourceRadius` at
	/// `Engine/Source/Runtime/Engine/Private/Components/PointLightComponent.cpp:49`). The S7 local-light
	/// trace turns it into the light's cone: `ConeSin = SourceRadius / DistToLight`
	/// (`VirtualShadowMapProjectionSpot.ush:305`) — the answer the ray-distance clamp is a function of
	/// (`:278-287`, `:367-384`). Not `LightParams.w`: that is the light's REACH (the attenuation radius the
	/// perspective face spans), a different quantity by three orders of magnitude.
	///
	/// A clipmap record carries `0` because the cone clamp is local-light only (`...Local`, UE calls it
	/// from `TraceLocalLight` alone); the ray length a clipmap trace uses is the pass's own tuning, never a
	/// per-record copy.
	float Params[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief Clipmap record: `xyz` = the clipmap's world origin, `w` = `NearLevelRadius`.
	///        Local light: `xyz` = the light position, `w` = the light radius.
	float LightParams[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FVsmLightProjectionGpu) == 176,
	"FVsmLightProjectionGpu must stay 176 B so the GLSL `mat4 + mat4 + uvec4 + vec4 + vec4` mirror is exact");
static_assert(std::is_trivially_copyable_v<FVsmLightProjectionGpu>,
	"a GPU record must be memcpy-able");

/// @brief One SMRT sample along a shadow ray (the `FSMRTSample` of `SMRTTemplate.ush`).
struct FVsmSmrtSample
{
	/// @brief The depth the RAY itself has reached at this sample time (Reverse-Z, near == 1).
	float ReferenceDepth = 0.0f;

	/// @brief The depth stored in the shadow map at the sample's texel (Reverse-Z, near == 1).
	float SampleDepth = 0.0f;

	/// @brief `false` when the sample landed on an unmapped page / outside the map.
	bool bValid = false;

	/// @brief `true` when the caller wants the slope re-seeded (a clipmap level change).
	bool bResetExtrapolation = false;

	/// @brief The slope clamp this sample's level allows (`±ExtrapolateSlope`).
	float ExtrapolateSlope = 1.0f;
};

/// @brief One SMRT trace's outcome.
struct FVsmSmrtResult
{
	bool  bValidHit = false;
	float HitDepth  = -1.0f;
	/// @brief How many samples the trace consumed (the cost observable, and a determinism witness).
	std::uint32_t SampleCount = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) Configuration, primitive bounds, statistics
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The maximum angle (RADIANS) a local-light shadow ray may span from the light's own point of
///        view: UE's `r.Shadow.Virtual.SMRT.MaxRayAngleFromLight` default
///        (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:435-442`).
///
/// The VSM ray marches against a SHADOW MAP rather than along the ray, so the "bend" of the approximation
/// grows the further afield a ray goes; this angle is the mechanism's own statement of how far it may
/// stray, and `1 / tan(angle)` is the coefficient the clamp is built from
/// (`VirtualShadowMapArray.cpp:649`: `UniformParameters.SMRTCotMaxRayAngleFromLight =
/// 1.0f / FMath::Tan(CVarSMRTMaxRayAngleFromLight.GetValueOnRenderThread())`).
///
/// It is a mechanism CONSTANT, not a config field: the consumer shader receives it as a literal generated
/// from this ONE constant (`VsmShaders.h` builds `VSM_SMRT_COT_MAX_RAY_ANGLE_FROM_LIGHT` with
/// `std::to_string`), so there is no second copy that could disagree with the CPU reference.
inline constexpr float KVsmSmrtMaxRayAngleFromLight = 0.03f;

/// @brief Everything a host may configure before `Initialize` (every field has a working default).
struct FVsmConfig
{
	/// @brief Pages in the physical pool (`256` = a 16 x 16 page grid = a 2048 x 2048 texture).
	///
	/// The pool is the ONLY physical storage: `pool pages * 128 * 128` texels of `R32_UInt`
	/// (`floatBitsToUint` of the Reverse-Z depth), holding both the static and the dynamic pages.
	std::uint32_t PhysicalPoolPages = 256;

	/// @brief Local lights the pool reserves capacity for (`4` → `1 + 24 = 25` virtual shadow maps).
	std::uint32_t MaxLocalLights = KVsmMaxLocalLightsDefault;

	/// @brief First / last absolute clipmap level (`6` / `22` → 17 levels).
	std::uint32_t ClipmapFirstLevel = KVsmClipmapFirstLevel;
	std::uint32_t ClipmapLastLevel  = KVsmClipmapLastLevel;

	/// @brief World-space radius of the FIRST clipmap level, in metres.
	float NearLevelRadius = KVsmDefaultNearLevelRadius;

	/// @brief Page-dilation BORDER, as a FRACTION OF ONE PAGE, for the directional clipmap.
	///
	/// `0.05` is UE's `r.Shadow.Virtual.PageDilationBorderSizeDirectional` default
	/// (`VirtualShadowMapArray.cpp:118-124`). The semantics are UE's, verbatim
	/// (`VirtualShadowMapPageMarking.usf:117-141`): the border is added to the **float page address** along
	/// ONE diagonal, so a receiver that falls inside the outer 5 % of a page also marks the neighbouring
	/// (diagonal) page, and a receiver in the middle of a page marks nothing extra. `0` disables it.
	///
	/// Why it is not a "ring of N pages": adding `±0.05` to a page address only crosses an integer page
	/// boundary when the receiver is already within `0.05` of it, so the value is a *border width*, not a
	/// page count. Treating `0.5`/`1.0` as "half a page / one page of extra ring" (the previous reading)
	/// multiplied the page count by five and exhausted the pool.
	float PageDilationBorderSizeDirectional = 0.05f;

	/// @brief Page-dilation border for a local light: `r.Shadow.Virtual.PageDilationBorderSizeLocal`
	///        default `0.05` (`VirtualShadowMapArray.cpp:151-157`).
	float PageDilationBorderSizeLocal = 0.05f;

	/// @brief Added to the `log2(distance)` level selection (a positive value prefers coarser levels).
	float ResolutionLodBias = 0.0f;

	/// @brief A global quality knob added to every level selection (the scalability dial).
	float GlobalResolutionLodBias = 0.0f;

	/// @brief Enables the S5 receiver mask (disabling it forces mip 0 for every local light).
	bool bEnableReceiverMasks = true;

	/// @brief Enables the S6 static / dynamic page cache.
	bool bEnablePageCache = true;

	/// @brief Frames a page must stay unchanged before it is promoted to `Static` (`4`).
	std::uint32_t FramesStaticThreshold = 4;

	/// @brief Frames a page may stay unrequested before it is retired (`1000`, UE's value).
	std::uint32_t MaxPageAgeSinceLastRequest = 1000;

	/// @brief SMRT steps per ray (`8`; UE's dynamic path uses the same order).
	std::uint32_t SmrtNumSteps = 8;

	/// @brief The S7 screen-space short-ray sample count (`4`, `SCREEN_RAY_SAMPLES`).
	std::uint32_t ScreenRaySampleCount = 4;

	/// @brief The SMRT slope extrapolation clamp, in depth units per unit of sample time (`1.0`).
	float SmrtExtrapolateSlope = 1.0f;

	/// @brief The S7 relative compare tolerance scale (`1.05`, UE's `EpsScale`).
	float SmrtEpsScale = 1.05f;

	/// @brief The DIRECTIONAL SMRT ray length per unit of view depth (`1.5`).
	///
	/// This is UE's `r.Shadow.Virtual.SMRT.RayLengthScaleDirectional` default `1.5f`
	/// (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:499-506`), and the
	/// one expression that consumes it is
	/// `float RayLength = VirtualShadowMap.SMRTRayLengthScale * DistanceFromViewOrigin;`
	/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:224-229`, where
	/// `DistanceFromViewOrigin = length(ViewPosition)` is taken at `:186-187`).
	///
	/// It REPLACES the deleted `MaxShadowRayLength` (a 2000 m world-space constant) because UE has no such
	/// constant anywhere on the directional path: the ray length is a FUNCTION of the receiver's own view
	/// depth, so a 1 m receiver and a 50 m receiver trace rays whose lengths differ by the same ratio. A
	/// world-space constant instead makes every near receiver trace through the whole level (shadows detach
	/// from their contact points -- the very failure UE's comment above `:224-229` names) and every far one
	/// stop short.
	///
	/// `0` is legal and means "trace nothing": UE's cvar is not clamped either, and the acceptance criterion
	/// for this field is precisely that a `0` scale produces a `0` ray length instead of falling back to a
	/// constant.
	float SmrtRayLengthScale = 1.5f;

	/// @brief The depth bias a single-tap sample applies (in normalized Reverse-Z units).
	float DepthBias = 1.0e-4f;

	/// @brief Enables the S7 SMRT soft-shadow path (off → a single-tap hard shadow).
	bool bEnableSmrt = true;
};

/// @brief One primitive's world-space AABB plus the pages it may invalidate (S6).
struct FVsmPrimitiveBounds
{
	std::uint32_t PrimitiveId = 0;
	FVec3         Min = { 0.0f, 0.0f, 0.0f };
	FVec3         Max = { 0.0f, 0.0f, 0.0f };

	/// @brief `true` when the primitive can move (a static caster is never re-invalidated by time alone).
	bool bDynamic = true;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return Min.X <= Max.X && Min.Y <= Max.Y && Min.Z <= Max.Z;
	}
};

/// @brief One page a frame must render (the page-marking output, also the raster input list).
struct FVsmPageMark
{
	std::uint32_t VsmIndex  = 0;
	std::uint32_t MipLevel  = 0;
	std::uint32_t PageX     = 0;
	std::uint32_t PageY     = 0;
	std::uint32_t Flags     = 0;
	FVsmReceiverMask ReceiverMask{};

	/// @brief Stable ordering key, so a `memcmp` of the whole vector is deterministic.
	[[nodiscard]] constexpr std::uint64_t GetSortKey() const noexcept
	{
		return (static_cast<std::uint64_t>(VsmIndex) << 40)
			| (static_cast<std::uint64_t>(MipLevel) << 32)
			| (static_cast<std::uint64_t>(PageY) << 16)
			| static_cast<std::uint64_t>(PageX);
	}

	[[nodiscard]] constexpr bool operator<(const FVsmPageMark& Rhs) const noexcept
	{
		return GetSortKey() < Rhs.GetSortKey();
	}
};

static_assert(sizeof(FVsmPageMark) == 36,
	"FVsmPageMark must stay 36 tightly packed bytes (the raster list is uploaded verbatim)");

/// @brief The S6 page-cache bookkeeping (destructive; the stats snapshot below is the read-only view).
struct FVsmPageCacheStats
{
	std::uint64_t FrameIndex            = 0;
	std::uint32_t ResidentPages         = 0;
	std::uint32_t StaticPages           = 0;
	std::uint32_t DynamicPages          = 0;
	std::uint32_t RenderedPages         = 0;
	std::uint32_t ReusedPages           = 0;
	std::uint32_t Promotions            = 0;
	std::uint32_t Invalidations         = 0;
	std::uint32_t InvalidatedPages      = 0;
	std::uint32_t ScrolledPages         = 0;
	std::uint32_t EvictedPages          = 0;
	/// @brief `RenderedPages / (RenderedPages + ReusedPages)`; the "60 frames steady state" observable.
	[[nodiscard]] double GetRedrawFraction() const noexcept
	{
		const std::uint64_t Total = static_cast<std::uint64_t>(RenderedPages) + ReusedPages;
		if (Total == 0u)
		{
			return 0.0;
		}
		return static_cast<double>(RenderedPages) / static_cast<double>(Total);
	}
};

/// @brief The public, read-only statistics snapshot (`FVsmStats`).
struct FVsmStats
{
	std::uint64_t FrameIndex     = 0;
	std::uint64_t FramesRendered = 0;

	std::uint32_t VsmCount                 = 0;
	std::uint32_t ClipmapLevelCount        = 0;
	std::uint32_t LocalLightCount          = 0;
	std::uint32_t PageTableEntries         = 0;
	std::uint32_t PhysicalPoolPages        = 0;
	std::uint32_t ResidentPages            = 0;
	std::uint32_t StaticPages              = 0;
	std::uint32_t DynamicPages             = 0;

	std::uint32_t MarkedPages              = 0;
	std::uint32_t MarkedPagesWithMask      = 0;
	/// @note There is no `HzbCulledPages` counter. A page can only be culled against its REAL screen
	///       rectangle (`VirtualShadowMapPageOverlap.ush:214-253` evaluates the page's 4x4 HZB block at
	///       exactly that rectangle) and the marking entry point never receives the primary view's
	///       view-projection, so no rectangle exists and the mechanism has no producer at all. A counter
	///       that could only ever report `0` would imply a cull that does not happen.
	std::uint32_t RenderedPages            = 0;
	std::uint32_t ReusedPages              = 0;
	std::uint32_t ReceiverMaskBits         = 0;

	std::uint64_t InvalidationCount        = 0;
	std::uint64_t StaticPromotions         = 0;
	std::uint64_t SmrtRaysTraced           = 0;
	std::uint64_t SmrtSamplesTaken         = 0;
	std::uint64_t ScreenRayHits            = 0;

	bool bInitialized  = false;
	bool bGpuInitialized = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 9) The light descriptors (the CPU half's inputs)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One directional light's clipmap request (S2).
struct FVsmDirectionalLightDesc
{
	/// @brief The direction light TRAVELS, unit length (a sun straight down is `(0, -1, 0)`).
	///
	/// A receiver's shadow ray marches along `-LightDirection` (toward the light). The convention is
	/// stated once, here, because getting it backwards produces a shadow map that is uniformly lit — the
	/// failure mode that looks like "shadows are off" rather than like a bug.
	FVec3 LightDirection = { 0.0f, -1.0f, 0.0f };

	/// @brief The primary view origin the clipmap is centred on (the camera position, in metres).
	FVec3 ViewOrigin = { 0.0f, 0.0f, 0.0f };

	/// @brief The light's stable id (the page cache keys a light's entries on it).
	std::uint32_t LightId = 0;

	/// @brief The first VSM index this light's level 0 owns (`VsmIndexBase + LevelIndex`).
	std::uint32_t VsmIndexBase = 0;

	/// @brief Added to the level selection for this light only (`0` = use the config's bias).
	float ResolutionLodBias = 0.0f;

	/// @brief The fraction of the level radius used as the Reverse-Z half range (`1.0` = the full radius).
	float ZRangeScale = 1.0f;

	/// @brief `0` = use the config's `ClipmapFirstLevel` / `ClipmapLastLevel`.
	std::uint32_t FirstLevel = 0;
	std::uint32_t LastLevel  = 0;

	/// @brief `0` = use the config's `NearLevelRadius`.
	float NearLevelRadius = 0.0f;
};

/// @brief One local light's VSM request (S5): a point light owns 6 cube faces, a spot light 1.
struct FVsmLocalLightDesc
{
	EVsmLightType Type = EVsmLightType::Point;

	/// @brief Position in world space (metres).
	FVec3 Position = { 0.0f, 0.0f, 0.0f };

	/// @brief The axis light travels along (a spot light's cone axis; unused for a point light).
	FVec3 Direction = { 0.0f, -1.0f, 0.0f };

	/// @brief The radius the light reaches (metres) — the VSM's projection near/far span.
	float Radius = 10.0f;

	/// @brief The radius of the light's EMITTING SHAPE in metres (UE's `SourceRadius`), `0` = a point.
	///
	/// UE's `ULightComponent` `SourceRadius` (`Engine/Source/Runtime/Engine/Classes/Components/
	/// PointLightComponent.h:39-44`, published to the shader as `FLightShaderParameters::SourceRadius` at
	/// `PointLightComponent.cpp:49`, default `0` at `:111`) — the sphere the light really emits from, as
	/// opposed to `Radius` above, which is how far it reaches. UE's SMRT uses it for exactly one thing: the
	/// angular size of the light as seen from the receiver, `ConeSin = SourceRadius / DistToLight`
	/// (`VirtualShadowMapProjectionSpot.ush:305`), which then sizes every ray of the local cone (`:368`)
	/// and the per-ray distance clamp (`:384`, `:278-287`).
	///
	/// Maho's world is metric, so the value is in metres; UE's is centimetric.
	///
	/// @note `0` is a MEANINGFUL value, not "unset": a point light with no emitting area has a cone of
	///       zero half-angle, and UE's own `ConeSin == 0` branch (`:343-347`) is what makes every ray of
	///       that cone identical. The clamp then returns `0.75 * DistToLight` for every ray, which is the
	///       degenerate-but-correct end of the same expression, not a fallback.
	float SourceRadius = 0.0f;

	/// @brief The spot cone's half angle in RADIANS (`0` for a point light).
	float SpotHalfAngleRadians = 0.0f;

	std::uint32_t LightId = 0;

	/// @brief The first VSM index of this light's face 0.
	std::uint32_t VsmIndexBase = 0;

	/// @brief `true` when the light casts a shadow at all (a shadowless light allocates nothing).
	bool bCastShadow = true;

	/// @brief The number of faces: `6` for a point light, `1` for a spot light.
	[[nodiscard]] std::uint32_t GetFaceCount() const noexcept
	{
		return (Type == EVsmLightType::Point) ? KVsmPointLightFaceCount : KVsmSpotLightFaceCount;
	}
};

/// @brief One page's raster work: which physical page and which projection to draw it with (S3 → pool).
struct FVsmPageRasterItem
{
	std::uint32_t VsmIndex = 0;
	std::uint32_t MipLevel = 0;
	std::uint32_t PageX    = 0;
	std::uint32_t PageY    = 0;
	/// @brief The physical pool page this virtual page is mapped to.
	std::uint32_t PhysPageX = 0;
	std::uint32_t PhysPageY = 0;
	/// @brief `WorldToClip` of the page's own projection, already scaled so the page fills NDC.
	FMat4 WorldToPageClip = FMat4::Identity();
};

/// @brief One receiver sample the CPU page-marking reference consumes (S3).
struct FVsmReceiverSample
{
	/// @brief The receiver's world position (metres).
	FVec3 WorldPosition = { 0.0f, 0.0f, 0.0f };

	/// @brief The reverse-Z scene depth of the sample (`1` = near, `0` = far).
	///
	/// Carried because it is what a receiver IS (the GPU marker's domain is `(depth, uv)` pairs); the S5
	/// footprint itself is taken from `PixelRadiusWorld` below, which is the same quantity already projected
	/// into world space -- one derivation, at the one site that owns the camera.
	float SceneDepth = 1.0f;

	/// @brief The WORLD radius of one primary-view pixel at this receiver: UE's `RadiusWorld`
	///        (`VirtualShadowMapProjectionCommon.ush:42-46`).
	///
	/// `RadiusScreen * DepthScale`, derived by the caller from the LIVE camera and render extent, and the
	/// exact quantity the consumer uses to pick the mip it samples with
	/// (`KFragmentShaderBodyVsm.glsl`'s `GDVsmPixelRadiusWorld`). Page marking reads THIS, so the page a
	/// receiver marks and the mip it samples come from one number -- the D2 contract. A `0` (a caller that
	/// has no camera, e.g. a CPU-only fixture) selects `MinMipLevel`, which is UE's behaviour for an
	/// infinitely distant receiver and never a surprise mip.
	float PixelRadiusWorld = 0.0f;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 10) The REAL-MESH page raster: the indexed / per-caster contract (Gap #4 / 4.1)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bytes per vertex of the position stream the indexed page raster consumes (`FVec3`, 12 B).
///
/// This is not a tuning knob: it is the ENGINE's own geometry contract. `RenderKit` uploads every mesh as
/// four SoA streams whose first stream is a tightly packed `std::span<const FVec3>` (`UploadMeshGeometry`
/// with `Stride == sizeof(FVec3)`), and `FLocalVertexFactory::PositionOnly` declares the matching
/// `Float3 @ 0` attribute. A caster that published any other layout would be rasterised from mis-strided
/// memory, so `RecordMeshPhysicalPageRaster` REJECTS such a caster instead of reading garbage.
///
/// The number is therefore `sizeof(FVec3)` and not a literal `12`: the contract is "the engine's `Float3`",
/// so a changed `FVec3` must move this constant with it (the pin below keeps the 12 B the attribute
/// description spells).
inline constexpr std::uint32_t KVsmMeshCasterVertexStrideBytes =
	static_cast<std::uint32_t>(sizeof(FVec3));
static_assert(KVsmMeshCasterVertexStrideBytes == 12u,
	"the `Float3 @ 0` attribute of `FLocalVertexFactory::PositionOnly` is 12 B: three packed floats");

/// @brief Draw calls one page may record before it stops scanning casters (`512`).
///
/// The budget is what keeps a 11 002-instance converted level from turning one page into ten thousand
/// draws: a page is 128 x 128 texels under ONE projection, so a few hundred of its nearest occluders fill
/// it, and a caster that a page's clip rectangle does not touch is dropped by the AABB test before it ever
/// reaches the command list.
inline constexpr std::uint32_t KVsmMeshRasterMaxDrawsPerPage = 512;

/// @brief Pages one call may rasterise (`4096`; the largest pool this mechanism can hold).
inline constexpr std::uint32_t KVsmMeshRasterMaxPagesPerFrame = 4096;

/// @brief Casters one call may consume (`8192`); beyond it the list is truncated deterministically.
inline constexpr std::uint32_t KVsmMeshRasterMaxCasters = 8192;

/// @brief ONE real mesh caster: an ALREADY-UPLOADED position stream + index buffer plus its transform.
///
/// The whole point of this record is ZERO geometry duplication: `VertexBuffer` / `IndexBuffer` are the
/// caller's own resident GPU buffers (for this engine: the mirrors `IRenderService::GetMeshGeometry`
/// hands out, i.e. the very triangles the opaque pass draws), so adopting the real-geometry page raster
/// costs no extra VRAM, no upload and no CPU copy of a single vertex.
///
/// `LocalToWorld` is applied by the RECORDER (it folds `WorldToPageClip * LocalToWorld` into the pass's
/// one push constant), which is why the vertex stage of the analytic path is reused byte for byte.
///
/// `WorldBoundsMin` / `WorldBoundsMax` are the caster's WORLD-space AABB: the per-page clip-rectangle test
/// and the per-projection coverage-sphere test both read them, and they are the only thing that keeps the
/// per-frame culling cost linear in *visible* casters instead of in (casters x pages).
struct FVsmMeshCasterDraw
{
	/// @brief The caster's position stream (`Float3`, stride `KVsmMeshCasterVertexStrideBytes`).
	FRHIBufferHandle VertexBuffer{};

	/// @brief Byte offset of vertex 0 inside `VertexBuffer` (the stream's own offset; usually `0`).
	std::uint64_t VertexBufferOffset = 0;

	/// @brief The caster's index buffer (`R16_UInt` or `R32_UInt`, see `bIndex32`).
	FRHIBufferHandle IndexBuffer{};

	/// @brief Indices this caster draws (`>= 3`; a non-multiple of 3 is legal and drawn as-is).
	std::uint32_t IndexCount = 0;

	/// @brief First index of the range inside `IndexBuffer`.
	std::uint32_t FirstIndex = 0;

	/// @brief Added to every index the range fetches (`vkCmdDrawIndexed`'s `vertexOffset`).
	std::int32_t VertexOffset = 0;

	/// @brief `true` when `IndexBuffer` is 32-bit (the engine's meshes are; a 16-bit range is accepted too).
	bool bIndex32 = true;

	/// @brief Local -> world (the instance's model matrix).
	FMat4 LocalToWorld = FMat4::Identity();

	/// @brief World-space AABB minimum (metres) -- the culling key.
	FVec3 WorldBoundsMin = { 0.0f, 0.0f, 0.0f };

	/// @brief World-space AABB maximum (metres) -- the culling key.
	FVec3 WorldBoundsMax = { 0.0f, 0.0f, 0.0f };

	/// @brief `false` for a receiver that must not occlude (kept in the list so a caller can be uniform).
	bool bCastShadow = true;

	[[nodiscard]] bool IsDrawable() const noexcept
	{
		return VertexBuffer.IsValid() && IndexBuffer.IsValid() && IndexCount >= 3u && bCastShadow
			&& WorldBoundsMin.X <= WorldBoundsMax.X && WorldBoundsMin.Y <= WorldBoundsMax.Y
			&& WorldBoundsMin.Z <= WorldBoundsMax.Z;
	}

	/// @brief The AABB centre (metres).
	[[nodiscard]] FVec3 GetWorldCenter() const noexcept
	{
		return FVec3{ (WorldBoundsMin.X + WorldBoundsMax.X) * 0.5f,
			(WorldBoundsMin.Y + WorldBoundsMax.Y) * 0.5f,
			(WorldBoundsMin.Z + WorldBoundsMax.Z) * 0.5f };
	}

	/// @brief The radius of the sphere that encloses the AABB (metres).
	[[nodiscard]] float GetWorldRadius() const noexcept
	{
		const float X = (WorldBoundsMax.X - WorldBoundsMin.X) * 0.5f;
		const float Y = (WorldBoundsMax.Y - WorldBoundsMin.Y) * 0.5f;
		const float Z = (WorldBoundsMax.Z - WorldBoundsMin.Z) * 0.5f;
		return std::sqrt(X * X + Y * Y + Z * Z);
	}
};

static_assert(std::is_trivially_copyable_v<FVsmMeshCasterDraw>,
	"a caster record crosses a DLL boundary by value: it must stay trivially copyable");

/// @brief One REAL-MESH page raster pass's inputs (the indexed twin of `FVsmPageRasterDesc`).
struct FVsmMeshPageRasterDesc
{
	/// @brief The casters to consider. Each is drawn ONCE per page it can reach, with its own transform.
	std::span<const FVsmMeshCasterDraw> Casters{};

	/// @brief Initialise each page of `Pages` to the far plane before rasterising it (the per-page init draw).
	///
	/// Not a whole-pool clear: the pages this call draws start at the far plane and every cached page keeps its
	/// depth, which is what makes the page cache — and therefore a frame's shadow — independent of how many
	/// frames were rendered before it. See the matching field in `IVirtualShadowMap.h`.
	bool bClearPool = true;

	/// @brief The pages to render; `nullptr` means "the pages this frame marked" (`GetRasterItems()`).
	const std::vector<FVsmPageRasterItem>* Pages = nullptr;

	/// @brief Draw-call budget of ONE page (`0` = `KVsmMeshRasterMaxDrawsPerPage`).
	std::uint32_t MaxDrawsPerPage = KVsmMeshRasterMaxDrawsPerPage;

	/// @brief Page budget of ONE call (`0` = `KVsmMeshRasterMaxPagesPerFrame`).
	std::uint32_t MaxPagesPerFrame = KVsmMeshRasterMaxPagesPerFrame;

	/// @brief Casters the call may consume (`0` = `KVsmMeshRasterMaxCasters`).
	std::uint32_t MaxCasters = KVsmMeshRasterMaxCasters;

	/// @brief Vertex stride of every caster's position stream; MUST be
	///        `KVsmMeshCasterVertexStrideBytes` (the engine's `Float3` contract).
	std::uint32_t VertexStrideBytes = KVsmMeshCasterVertexStrideBytes;
};

/// @brief What one `RecordMeshPhysicalPageRaster` call really did (the acceptance observable).
struct FVsmMeshRasterStats
{
	/// @brief Calls that recorded a pass (a rejected call does not count).
	std::uint32_t FramesRasterised = 0;

	/// @brief Casters offered by the last call, after the `MaxCasters` truncation.
	std::uint32_t CastersOffered = 0;

	/// @brief Casters the coverage-sphere test rejected for EVERY projection (a true no-op caster).
	std::uint32_t CastersFullyCulled = 0;

	/// @brief `(caster, projection)` rectangles the page test kept (the candidate count).
	std::uint32_t PageCandidates = 0;

	/// @brief Pages this call drew into.
	std::uint32_t PagesRasterised = 0;

	/// @brief `DrawIndexed` calls this call recorded (the real cost of the pass).
	std::uint32_t DrawsRecorded = 0;

	/// @brief Pages skipped because the page budget was already spent.
	std::uint32_t PagesOverBudget = 0;

	/// @brief Pages whose caster scan was cut short by `MaxDrawsPerPage`.
	std::uint32_t PagesDrawCapped = 0;

	/// @brief Casters rejected because their position stride was not the engine's `Float3` contract.
	std::uint32_t CastersRejectedStride = 0;
};

} // namespace Maho
