/// @file
/// @brief The WHOLE public contract of the `VirtualTexture` plugin: a unified **SVT + RVT** virtual
///        texturing engine behind one pure interface, plus the standard GLSL sampling snippet every
///        consumer compiles into its own shader.
///
/// What lives here (and what deliberately does NOT):
///   - **Value types only.** Page geometry constants, the pool configuration, the texture descriptor,
///     the statistics block and the two interfaces. No Vulkan, no `Windows.h`, no third-party header, no
///     owning pointer that could cross a DLL boundary.
///   - **RHI handles, never RHI objects.** `GetPhysicalAtlasTexture` / `GetPageTableTexture` /
///     `GetFeedbackBuffer` hand out the engine's 8-byte value handles, so a foreign shading pass can
///     sample the atlas and dispatch feedback without linking (or even naming) a single engine type
///     beyond `IRHI.h`.
///   - **Zero awareness of virtual GEOMETRY.** Nothing in this header names `NanoMesh` or `GPUDriven`:
///     the two streaming mechanisms are independent modules that happen to share the engine's
///     low-level mechanisms (`RHI` / `Render` / `VFS` / `Log`), never each other.
///
/// The architecture in one paragraph: a virtual texture is an arbitrarily large (up to 16384^2) RGBA8
/// image whose texels live on disk (SVT: a `.mvtex` tile archive read through
/// `IVirtualFileSystem::ReadFileRange`) or are produced on demand by a GPU bake callback (RVT). VRAM
/// holds a small fixed pool of `136 x 136` physical tiles (128 useful texels + a 4 px border that makes
/// hardware bilinear filtering seamless) laid out as one atlas, plus a per-texture multi-mip `R32_UInt`
/// page table that maps a virtual page to (physical tile, resident mip). Shaders sample through the page
/// table and append a request for the finer page they wanted to a persistently mapped feedback ring; the
/// plugin reads that ring at the NEXT frame boundary with zero staging and zero `WaitIdle`, streams the
/// missing tiles in under a per-frame budget, evicts the least recently used non-root tile when the pool
/// is full, and rewrites the page table so an evicted page immediately falls back to its nearest resident
/// ancestor — which is why a virtual texture is never a black hole, not even on frame one.
#pragma once

#include <Core/Module/ServiceRegistry.h>
// `MAHO_CHECKF`: the assembly primitives at the bottom of this header report a `.glsl` that lost (or
// duplicated) its `//@MAHO_UBO_BLOCK@` marker through it (`AppendMarkedProgramParts`), and the retained
// `DIAGNOSTIC-ONLY` oracles still use it directly. Core is header-only plus `MahoCore.dll`, which this
// plugin already links, so this adds no dependency and no new include directory.
#include <Core/Base/Fatal.h>
#include <RHI/IRHI.h>
// F2: the renderer's ONE shader-assembly contract -- `FShaderProgramDesc`, `AssembleShaderProgram` /
// `AssembleShaderFragment` and the shared part-construction primitives (`MakeMarkedProgramParts` /
// `AppendMarkedProgramParts`) the two splices at the bottom of this header are written with.
// `Render.Interfaces` is ALREADY an `INTERFACE_DEPS` entry of this target (see
// `Plugins/Rendering/VirtualTexture/CMakeLists.txt`), so this is a header-only include path: `dumpbin /DEPENDENTS
// VirtualTexture.dll` stays MahoCore + CRT + KERNEL32, with no `Render.dll` on the link line.
#include <Render/ShaderProgramDesc.h>
#include <VirtualTexture/VirtualTextureCodec.h>

// Wave 2C / W2C.4. Both are header-only and value-only (no Vulkan, no owning pointer that could cross a
// DLL boundary), and both are included HERE so a consumer reaches them through the one public contract it
// already includes:
//   - `VirtualTexturePhysicalFormat.h`: `EVirtualTexturePhysicalFormatType`, the per-page block geometry,
//     `ResolvePhysicalPoolRhiFormat` (the single W2C.3 seam), the residency byte budget and the CPU
//     block-level store;
//   - `VirtualTextureAdaptive.h`: the adaptive-VT indirect page table (`FAdaptiveVtGridDesc` /
//     `FAdaptiveVtAllocation` / `FAdaptiveVtIndirectEntry`), the deterministic CPU lookup
//     (`VTResolveAdaptiveAddress`) and the GLSL twin (`KVTAdaptiveLookupGlsl`).
#include <VirtualTexture/VirtualTextureAdaptive.h>
#include <VirtualTexture/VirtualTexturePhysicalFormat.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
// The two run-time assembly entry points build their part list at RUN time (`AppendMarkedProgramParts`),
// because their text is the CALLER's (a custom kernel / a custom snippet), not an embedded literal.
#include <vector>

namespace Maho
{

/// @brief The host's single flat task system (`Engine/Core/Public/Core/Task/TaskSystem.h`).
///
/// Forward-declared on purpose: `SetTaskSystem` only stores the pointer, so this header keeps zero
/// third-party / engine-include weight and a CPU-only unit test can include it without a task framework.
class FTaskSystem;

// ── Page geometry (the three numbers every consumer, cook and shader agrees on) ──────────────

/// @brief Texels of USEFUL content per physical page (`128 x 128`).
///
/// A power of two on purpose: the page table stores one entry per page, so virtual page coordinates are
/// a shift, and a consumer's `floor(UV * pageCount)` never has a rounding edge.
inline constexpr std::uint32_t KVTPageSize = 128;

/// @brief The 4 px protective border replicated around every page.
///
/// Without it, a bilinear tap at a page seam would read the neighbouring page's texel (or zero) and
/// produce the classic virtual-texture grid artifact. With it, the tile is `136 x 136` and the shader's
/// physical UV maps the inner `128 x 128`, so the filter kernel always has real data on both sides.
inline constexpr std::uint32_t KVTPageBorder = 4;

/// @brief Size of one physical tile in the atlas (`KVTPageSize + 2 * KVTPageBorder` == `136`).
inline constexpr std::uint32_t KVTPhysicalTileSize = KVTPageSize + 2u * KVTPageBorder;

/// @brief Bytes of one `.mvtex` tile payload (`136 * 136 * 4` == 73 984).
inline constexpr std::uint32_t KVTTileBytes = KVTPhysicalTileSize * KVTPhysicalTileSize * 4u;

// W2C.4: the compressed physical pool derives its per-page block counts from the CONTAINER's tile edge
// (`VirtualTextureCodec::KRequiredTileEdge`), so the two must be the same number or a resident BC page would
// be a different size than the archive says it is.
static_assert(KVTPhysicalTileSize == VirtualTextureCodec::KRequiredTileEdge,
	"the pool's physical tile edge and the .mvtex container's tile edge must be identical");
static_assert(KVTTileBytes == VirtualTextureCodec::KRgbaTileBytes,
	"one RGBA8 page is 73 984 bytes in the pool and in the archive -- the 4x/8x denominator");

/// @brief How many virtual textures ONE process may have registered at once.
///
/// **8 is an ABI constant, not a capacity policy** (Wave 0 / VT-04): a feedback request word spends a
/// 3-bit `VtSlotIndex` field on the registration slot (`KVTFeedbackSlotBits`, `static_assert`ed against
/// this constant below), so no request word can name more than eight of them.
///
/// The RDG side no longer sizes this: the per-layer atlas and the per-registration page table are imported
/// as long-resident external textures, and the frame graph's per-ring-slot texture pool is carried ACROSS
/// frames -- sized from the outgoing round's own demand and doubled only when a frame outgrows it
/// (`RDGBuilder.cpp` `BeginFrame`, `KRDGPoolGrowthStep`) -- so a long-resident texture re-imported every
/// frame costs no allocation and there is no fixed per-slot external-texture budget to fit. A registration
/// past these eight slots is refused with a log line, never packed into another slot.
inline constexpr std::uint32_t KVTMaxVirtualTextures = 8;

/// @brief How many atlas layers one pool may own (albedo / normal / ORM / height share one slot index).
///
/// **4, not 3** (Wave 2 / W2-4, VT-09). Three layers cover the classic G-Buffer trio, but a terrain RVT
/// also needs a HEIGHT layer for its own splat blending, and the whole point of a multi-layer pool is that
/// a page's four payloads share ONE residency decision and ONE page-table entry. The layer index is also
/// the shader's `LayerIndex` (see `VTSampleVirtualTextureLayer`), so the limit is published as a constant
/// the snippet and the cook both agree on.
inline constexpr std::uint32_t KVTMaxLayers = 4;

// The container and the pool must agree about how many layers exist: the `.mvtex v2` header reserves
// exactly `KMaxLayersV2` layer slots, and the page table packs exactly `KVTMaxLayers` entries.
static_assert(KVTMaxLayers == VirtualTextureCodec::KMaxLayersV2,
	"the pool's layer count and the `.mvtex v2` container's layer slots must be the same number");

/// @brief How many physical tiles one pool may own on each axis (`32 * 32 == 1024` tiles).
///
/// The page-table entry packs the tile coordinate into 12 bits per axis, so this is the hard ceiling the
/// bit layout itself implies — not a policy choice.
inline constexpr std::uint32_t KVTMaxPhysicalTilesPerAxis = 32;

/// @brief Capacity of the GPU feedback ring per frame slot (one entry = one page request).
///
/// **4096, not 256** (Wave 0 / VT-01). The old 256-entry ring saturated within a few frames of a camera
/// cut -- exactly when prefetch matters most -- and then dropped every further request *silently*.
///
/// The number is not arbitrary: UE sizes the ring as
/// `RoundUpToPowerOfTwo(Clamp(ceil(Viewport / FeedbackTileSize)^2 * OverdrawFactor, 16, 16 * 1024))`
/// (`VirtualTextureFeedbackResource.cpp:1085-1102`), i.e. with a 16x16 feedback tile
/// (`VirtualTextureCommon.ush:61-78`) and `OverdrawFactor == 2` a 1920x1080 view needs
/// `ceil(1920/16) * ceil(1080/16) * 2 == 16 256` words in the worst case, and the *compacted* unique-page
/// form of that is a small fraction of it. 4096 is the largest power of two that still fits one
/// `CpuToGpu` ring per slot with a 16-ring (4096 * 4 B == 16 KiB per slot, 256 KiB for 16 slots).
///
/// Overflow is NOT silent any more: the sampling snippet's `atomicAdd` keeps counting past the capacity,
/// so the CPU derives `Dropped == Count - Capacity` from word 0 alone (no extra binding, no ABI break) and
/// reports it as `FVirtualTextureStats::FeedbackOverflow` +
/// `MahoDiagAdd("VirtualTexture", EDiagCounterType::Overflow)`.
inline constexpr std::uint32_t KVTMaxFeedbackRequests = 4096;

/// @brief Sentinel returned by `RegisterVirtualTexture` when the registration was refused.
inline constexpr std::uint32_t KInvalidVirtualTextureId = 0;

// ── Feedback request bit budget (Wave 0 / VT-04: the 8-bit `VtId` must not wrap) ────────────
//
// One request word is 32 bits and carries FIVE fields. The previous layout spent bits 24..31 on an
// 8-bit *truncation* of a 32-bit monotonically increasing `VtId`, so the 256th registration packed as `0`
// (read as "empty slot") and every later one packed as a value that matched no live texture: GPU feedback
// died permanently and silently.
//
// The layout below spends the same 8 bits on `VtSlotIndex (3 bits) + Generation (5 bits)`, which is
// stable for the process lifetime because there are only `KVTMaxVirtualTextures == 8` registration slots.
// Every field carries a `static_assert` proving the constant it is derived from actually fits, so a future
// increase of `KVTPageSize`-relative limits (or of the slot count) is a COMPILE error, never a silent
// truncation at run time.
inline constexpr std::uint32_t KVTFeedbackPageXBits      = 10;
inline constexpr std::uint32_t KVTFeedbackPageYBits      = 10;
inline constexpr std::uint32_t KVTFeedbackMipBits        = 4;
inline constexpr std::uint32_t KVTFeedbackSlotBits       = 3;
inline constexpr std::uint32_t KVTFeedbackGenerationBits = 5;

/// @brief Largest number of virtual pages one feedback word can address on each axis (`1024`).
inline constexpr std::uint32_t KVTFeedbackMaxPagesPerAxis = 1u << KVTFeedbackPageXBits;

/// @brief Largest mip count one feedback word can address (`16`).
inline constexpr std::uint32_t KVTFeedbackMaxMipLevels = 1u << KVTFeedbackMipBits;

/// @brief How many distinct generations one slot can cycle through (`32`, of which 31 are usable).
inline constexpr std::uint32_t KVTFeedbackMaxGenerations = 1u << KVTFeedbackGenerationBits;

/// @brief Generation value that is never a LIVE generation: the "unversioned / legacy token" escape hatch.
///
/// A shader that still passes a raw `FVirtualTextureId::Id` packs generation `0`, and the CPU resolves
/// that word the OLD way (8-bit `VtId` match) so an existing consumer keeps working. Every consumer that
/// calls `GetFeedbackToken()` gets a real generation and therefore real staleness detection.
inline constexpr std::uint32_t KVTFeedbackGenerationWildcard = 0;

static_assert(KVTFeedbackPageXBits + KVTFeedbackPageYBits + KVTFeedbackMipBits + KVTFeedbackSlotBits
		+ KVTFeedbackGenerationBits
	== 32,
	"the feedback request word must be filled exactly -- a spare bit means a field silently truncates");
static_assert(KVTMaxVirtualTextures <= (1u << KVTFeedbackSlotBits),
	"KVTMaxVirtualTextures must fit the 3-bit VtSlotIndex field");
static_assert(KVTFeedbackMaxGenerations > 1u,
	"generation 0 is reserved, so at least two generations must exist");
static_assert(KVTMaxFeedbackRequests > 0u && (KVTMaxFeedbackRequests & (KVTMaxFeedbackRequests - 1u)) == 0u,
	"the feedback ring capacity is a power of two so the overflow derivation is a mask, not a branch");

// ── The feedback TOKEN bitfield (VT-04), as one pack + two unpack entry points ────────────────
//
// The token is the 8-bit value a shader passes to `VTSampleVirtualTextureJittered` (and the value
// `GetFeedbackToken` answers). It is `Generation << 3 | VtSlotIndex`, which is the SAME pair of fields the
// CPU decodes out of a feedback word's bits 24..31, so the two sides of the ABI are one packing rule
// instead of two copies of a shift chain. `IVirtualTextureModule.cpp` packs and unpacks THROUGH these
// functions, and the W0-4 / VT-04 acceptance test walks every (slot, generation) pair through them.
//
// What the layout buys: the old 8-bit field was a *truncation* of a monotonic 32-bit id, so registration
// 256 packed as `0` (read as "empty slot") and every later one collapsed onto an unrelated live texture --
// GPU feedback died permanently and silently. A 3-bit slot + 5-bit generation cannot wrap within 8
// registrations x 31 generations, and a generation mismatch is a REPORTED `StaleFeedback`, not a silent
// wrong-texture request.

/// @brief Packs the `(VtSlotIndex, Generation)` pair into the 8-bit feedback token.
///
/// Both fields are masked, so an out-of-range argument is CLAMPED into the field instead of corrupting a
/// neighbouring one -- the same discipline `ComputeSahBin` gives the SAH bins (no silent truncation into
/// another field). @return `(Generation & 31) << 3 | (Slot & 7)`.
[[nodiscard]] constexpr std::uint32_t VTPackFeedbackToken(std::uint32_t SlotIndex,
	std::uint32_t Generation) noexcept
{
	const std::uint32_t SlotMask = (1u << KVTFeedbackSlotBits) - 1u;
	const std::uint32_t GenMask  = (1u << KVTFeedbackGenerationBits) - 1u;
	return ((Generation & GenMask) << KVTFeedbackSlotBits) | (SlotIndex & SlotMask);
}

/// @brief The registration slot of a feedback token (`bits 0..2`).
[[nodiscard]] constexpr std::uint32_t VTFeedbackTokenSlot(std::uint32_t Token) noexcept
{
	return Token & ((1u << KVTFeedbackSlotBits) - 1u);
}

/// @brief The generation of a feedback token (`bits 3..7`; `0` == the unversioned / legacy escape hatch).
[[nodiscard]] constexpr std::uint32_t VTFeedbackTokenGeneration(std::uint32_t Token) noexcept
{
	return (Token >> KVTFeedbackSlotBits) & ((1u << KVTFeedbackGenerationBits) - 1u);
}

static_assert(VTPackFeedbackToken(0u, 1u) == 8u && VTPackFeedbackToken(7u, 31u) == 255u,
	"the token must tile all 8 bits: slot 0 / generation 1 is 8, slot 7 / generation 31 is 255");
static_assert(VTFeedbackTokenSlot(255u) == 7u && VTFeedbackTokenGeneration(255u) == 31u,
	"the unpack must be the exact inverse of the pack at the top of both fields");
static_assert(VTPackFeedbackToken(0u, KVTFeedbackGenerationWildcard) == 0u,
	"the wildcard generation must produce token 0 for slot 0 (the 'unversioned' encoding)");

// ── The PAGE-TABLE entry layout (Wave 2 / W2-4, VT-07 / VT-R05) ────────────────────────────────
//
// Two layouts coexist on purpose, selected by the pool's layer count:
//
//   * `LayerCount == 1` keeps the FROZEN `R32_UInt` layout the plugin has always published
//     (`PhysTileX:12 | PhysTileY:12 | ResidentMip:7 | Valid:1`), so every existing consumer, every
//     existing regression and every existing material keeps sampling the same bits.
//   * `LayerCount > 1` uses `R32G32_UInt` and packs each layer into a 15-bit UE-style field,
//     `vLevel | (pPageX << 4) | (pPageY << (4 + Log2PhysX)) | (Valid << 14)`, two layers per 32-bit
//     component (`r` = layers 0/1, `g` = layers 2/3). That is the UE 5.6 layout
//     (`Engine/Shaders/Private/PageTableUpdate.usf:67-84`,
//      `VirtualTextureCommon.ush:159-208, 786-812`) adapted to this pool's 32-tile-per-axis ceiling, and
//     it is what makes ONE texture hold all four layers.
//
// Why the UE bit order matters (and is not cosmetic): `vLevel` occupies the LOW nibble, so `Packed >> 4`
// is simultaneously "the physical tile address" and "mapped or not" — UE's validity rule is
// `(Packed >> 4) != 0`, with physical address 0 reserved as the "unmapped" sentinel. This header keeps an
// EXPLICIT valid bit as well (bit 14) because the Maho pool's structural invariant is stronger than UE's:
// no entry is ever unmapped (a page that is not resident carries its nearest resident ancestor), so a
// shader never needs the `>>4` test at all — but a consumer that ports a UE snippet can still use it.
inline constexpr std::uint32_t KVTUEPageCoordinateBits = 5; ///< `log2(KVTMaxPhysicalTilesPerAxis)`
inline constexpr std::uint32_t KVTUEPageLevelBits      = 4; ///< `[0, MipCount)` fits 4 bits
inline constexpr std::uint32_t KVTUEPageXShift         = KVTUEPageLevelBits;
inline constexpr std::uint32_t KVTUEPageYShift         = KVTUEPageXShift + KVTUEPageCoordinateBits;
inline constexpr std::uint32_t KVTUEPageValidShift     = KVTUEPageYShift + KVTUEPageCoordinateBits;
inline constexpr std::uint32_t KVTUEPageEntryBits      = KVTUEPageValidShift + 1u;

/// @brief Entries packed into ONE 32-bit word of the multi-layer page table (2 x 15 bits).
inline constexpr std::uint32_t KVTMultiLayerEntriesPerWord = 2;

/// @brief `Log2PhysX` of the UE packing: the tile-coordinate width is `log2(KVTMaxPhysicalTilesPerAxis)`.
///
/// Published as its own constant because `KVTUEPageCoordinateBits` must equal it and a shader hard-codes
/// the resulting shift (`pPageY << 9`); the `static_assert` below is what keeps the two in step.
inline constexpr std::uint32_t KVTUEPageCoordinateScale = 5u;

static_assert((1u << KVTUEPageCoordinateScale) == KVTMaxPhysicalTilesPerAxis,
	"the UE page packing's Log2PhysX must be exactly log2 of the pool's tiles per axis");
static_assert(KVTUEPageCoordinateBits == KVTUEPageCoordinateScale,
	"the published coordinate width and Log2PhysX must be the same number");

static_assert(KVTUEPageEntryBits * KVTMultiLayerEntriesPerWord <= 32u,
	"two UE page entries must fit one 32-bit word, or the multi-layer table needs a wider format");
static_assert((1u << KVTUEPageCoordinateBits) >= KVTMaxPhysicalTilesPerAxis,
	"the UE page-coordinate field must be able to address every physical tile of the pool");
static_assert(KVTUEPageEntryBits == 15u,
	"the GLSL snippet hard-codes the 15-bit field width (`VTPackUEPageEntry`)");

/// @brief One decoded UE-style page-table entry (`R32G32_UInt`, `LayerCount > 1`).
struct FVTUEPageAddress
{
	/// @brief The mip the PHYSICAL tile actually holds (the "resident mip", UE's `vLevel`).
	std::uint32_t ResidentMip = 0;
	std::uint32_t PhysTileX   = 0;
	std::uint32_t PhysTileY   = 0;
	bool          bValid      = false;
};

/// @brief Packs one UE-style page-table entry (`vLevel | pPageX << 4 | pPageY << 9 | Valid << 14`).
///
/// Both coordinates are MASKED into their field, so an out-of-range tile index can never corrupt a
/// neighbouring field — the same discipline the feedback token and the SAH bins follow.
[[nodiscard]] constexpr std::uint32_t VTPackUEPageEntry(std::uint32_t ResidentMip,
	std::uint32_t PhysTileX, std::uint32_t PhysTileY, bool bValid) noexcept
{
	return ((ResidentMip & ((1u << KVTUEPageLevelBits) - 1u)) << 0u)
		| ((PhysTileX & ((1u << KVTUEPageCoordinateBits) - 1u)) << KVTUEPageXShift)
		| ((PhysTileY & ((1u << KVTUEPageCoordinateBits) - 1u)) << KVTUEPageYShift)
		| (bValid ? (1u << KVTUEPageValidShift) : 0u);
}

/// @brief The exact inverse of `VTPackUEPageEntry`.
[[nodiscard]] constexpr FVTUEPageAddress VTUnpackUEPageEntry(std::uint32_t Packed) noexcept
{
	FVTUEPageAddress Address;
	Address.ResidentMip = Packed & ((1u << KVTUEPageLevelBits) - 1u);
	Address.PhysTileX   = (Packed >> KVTUEPageXShift) & ((1u << KVTUEPageCoordinateBits) - 1u);
	Address.PhysTileY   = (Packed >> KVTUEPageYShift) & ((1u << KVTUEPageCoordinateBits) - 1u);
	Address.bValid      = ((Packed >> KVTUEPageValidShift) & 1u) != 0u;
	return Address;
}

static_assert(VTPackUEPageEntry(0u, 0u, 0u, false) == 0u,
	"tile (0,0) of the coarsest mip with no valid bit must pack to 0 (UE's 'unmapped' sentinel)");
static_assert(VTPackUEPageEntry(1u, 0u, 0u, false) == 1u,
	"vLevel must sit in the LOW nibble so `Packed >> 4` is the tile address");
static_assert(VTPackUEPageEntry(3u, 7u, 9u, true) == (3u | (7u << 4u) | (9u << 9u) | (1u << 14u)),
	"the UE layout is `vLevel | pPageX << 4 | pPageY << (4 + 5) | Valid << 14`");
static_assert(VTUnpackUEPageEntry(VTPackUEPageEntry(5u, 17u, 31u, true)).PhysTileY == 31u,
	"a full-width tile coordinate must survive the round trip");

/// @brief Selects ONE layer's 15-bit entry out of a multi-layer page-table texel (`r` = layers 0/1,
///        `g` = layers 2/3) — the CPU twin of the snippet's `VTSelectLayerEntry`.
///
/// This is what makes a multi-layer page table *queryable* from a test: pack a texel with
/// `VTPackUEPageEntry`, select a layer, decode it, and compare against the pool's own state without a GPU.
[[nodiscard]] constexpr std::uint32_t VTSelectLayerPageEntry(std::uint32_t Word0, std::uint32_t Word1,
	std::uint32_t LayerIndex) noexcept
{
	const std::uint32_t Word  = (LayerIndex < 2u) ? Word0 : Word1;
	const std::uint32_t Shift = ((LayerIndex & 1u) == 0u) ? 0u : KVTUEPageEntryBits;
	return (Word >> Shift) & ((1u << KVTUEPageEntryBits) - 1u);
}

static_assert(VTSelectLayerPageEntry(0x2468ACE0u, 0x13579BDFu, 0u)
		== (0x2468ACE0u & ((1u << 15u) - 1u)),
	"layer 0 is the LOW 15 bits of the first word");
static_assert(VTSelectLayerPageEntry(0x2468ACE0u, 0x13579BDFu, 3u)
		== ((0x13579BDFu >> 15u) & ((1u << 15u) - 1u)),
	"layer 3 is the HIGH 15 bits of the second word");

/// @brief The multi-layer page table keeps `KVTMaxLayers` entries in `KVTMaxLayers / 2` words per texel.
inline constexpr std::uint32_t KVTMultiLayerPageTableWords =
	(KVTMaxLayers + KVTMultiLayerEntriesPerWord - 1u) / KVTMultiLayerEntriesPerWord;

static_assert(KVTMultiLayerPageTableWords == 2u,
	"4 layers / 2 entries per word == an `R32G32_UInt` page table (the widest uint format the RHI has)");

// ── Address modes (Wave 2 / W2-4, VT-11 / VT-15) ────────────────────────────────────────────

/// @brief How a virtual UV is folded into `[0, 1)` before the page table is addressed.
///
/// Ported from UE 5.6 `VirtualTextureCommon.ush:103-129`. The CLAMP upper bound is `1 - 1/65536`, NOT
/// `1.0`, and that detail is load-bearing: `uint(UV * SizeInPages)` at exactly `1.0` addresses page
/// `SizeInPages`, i.e. one past the last valid entry. Every consumer that clamps to `1.0` reseeds the very
/// page-table overflow this mode exists to prevent.
enum class EVirtualTextureAddressType : std::uint8_t
{
	Clamp  = 0,
	Wrap   = 1,
	Mirror = 2,
};

/// @brief Stable textual name (`"Clamp"` / `"Wrap"` / `"Mirror"`).
[[nodiscard]] constexpr const char* ToString(EVirtualTextureAddressType Type) noexcept
{
	switch (Type)
	{
	case EVirtualTextureAddressType::Clamp:  return "Clamp";
	case EVirtualTextureAddressType::Wrap:   return "Wrap";
	case EVirtualTextureAddressType::Mirror: return "Mirror";
	}
	return "Unknown";
}

// ── CPU twins of the shading snippet (VT-06 / VT-11) ─────────────────────────────────────────
//
// Every function below is the CPU twin of a function in `KVirtualTextureSampleGlsl`, and the two are meant
// to be read side by side: the plugin's own regressions call the C++ half to prove the math (monotone
// requested mip over distance, NaN-free at zero area, wrap seam continuity) without a GPU, and a material
// compiles the GLSL half. They are deliberately header-only `inline` free functions over plain floats —
// no engine vector type, so a cook / CLI test can use them with no RHI in sight.

/// @brief Two-component float vector (deliberately not an engine type: this header stays pure value).
struct FVTVector2
{
	float X = 0.0f;
	float Y = 0.0f;
};

/// @brief Three-component float vector.
struct FVTVector3
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
};

/// @brief Four-component float vector.
struct FVTVector4
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
	float W = 0.0f;
};

/// @brief `Epsilon` of UE 5.6 `MipLevelAniso2D` (`VirtualTextureCommon.ush:147`), the `log2(0)` NaN fix.
inline constexpr float KVTMipLevelEpsilon = 1e-20f;

/// @brief Upper clamp of the address-mode fold (`1 - 1/65536`, UE `VirtualTextureCommon.ush:119`).
inline constexpr float KVTAddressModeClampUpper = 1.0f - (1.0f / 65536.0f);

/// @brief Non-anisotropic mip level (UE 5.6 `MipLevel2D`, `VirtualTextureCommon.ush:131-137`).
[[nodiscard]] inline float VTMipLevel2D(const FVTVector2& Ddx, const FVTVector2& Ddy) noexcept
{
	const float Px = Ddx.X * Ddx.X + Ddx.Y * Ddx.Y;
	const float Py = Ddy.X * Ddy.X + Ddy.Y * Ddy.Y;
	return 0.5f * std::log2((std::max)(Px, Py));
}

/// @brief Anisotropic mip level (UE 5.6 `MipLevelAniso2D`, `VirtualTextureCommon.ush:139-156`).
///
/// `px = |dUV/dx|^2`, `py = |dUV/dy|^2`, `MinLevel = 0.5*log2(max(min(px,py), 1e-20))`,
/// `MaxLevel = 0.5*log2(max(max(px,py), 1e-20))`, `Level = MaxLevel - min(MaxLevel - MinLevel, MaxAniso)`.
/// Both `log2` calls carry the `1e-20` epsilon (UE's own "Fx VT Sample Nan Error" patch): without it a
/// degenerate UV derivative (`px == py == 0`, e.g. a single-pixel quad or a NaN-safe compute fallback)
/// makes `log2(0) == -inf`, and every downstream mip request is NaN. An isotropic footprint degenerates to
/// the classic `0.5 * log2(max(px, py))`.
[[nodiscard]] inline float VTMipLevelAniso2D(const FVTVector2& Ddx, const FVTVector2& Ddy,
	float MaxAnisoLog2) noexcept
{
	const float Px = Ddx.X * Ddx.X + Ddx.Y * Ddx.Y;
	const float Py = Ddy.X * Ddy.X + Ddy.Y * Ddy.Y;
	const float MinLevel = 0.5f * std::log2((std::max)((std::min)(Px, Py), KVTMipLevelEpsilon));
	const float MaxLevel = 0.5f * std::log2((std::max)((std::max)(Px, Py), KVTMipLevelEpsilon));
	const float AnisoBias = (std::min)(MaxLevel - MinLevel, MaxAnisoLog2);
	return MaxLevel - AnisoBias;
}

/// @brief Interleaved-gradient noise (`InterleavedGradientNoise`, UE `RandomInterleavedGradientNoise.ush:11`).
///
/// `uv += FrameId * (47, 17) * 0.695; return frac(52.9829189 * frac(dot(uv, (0.06711056, 0.00583715))))`.
/// Used as the sub-mip dither of the automatic LOD: without it, a trilinear band boundary shows up as a
/// hard line across a large flat surface; with it the transition is 1-LSB noise.
[[nodiscard]] inline float VTInterleavedGradientNoise(float U, float V, float FrameId) noexcept
{
	const float ShiftedU = U + FrameId * (47.0f * 0.695f);
	const float ShiftedV = V + FrameId * (17.0f * 0.695f);
	const float Dot      = ShiftedU * 0.06711056f + ShiftedV * 0.00583715f;
	const float Inner    = Dot - std::floor(Dot);
	const float Scaled   = 52.9829189f * Inner;
	return Scaled - std::floor(Scaled);
}

/// @brief Mirror fold of one coordinate (`ApplyAddressModeMirror`, UE `:107-111`).
[[nodiscard]] inline float VTApplyAddressModeMirror(float Value) noexcept
{
	const float Folded = (Value * 0.5f) - std::floor(Value * 0.5f);
	const float T      = Folded * 2.0f;
	return 1.0f - std::fabs(T - 1.0f);
}

/// @brief Folds one virtual coordinate into the addressable range (UE `ApplyAddressMode`, `:113-124`).
[[nodiscard]] inline float VTApplyAddressMode(float Value, EVirtualTextureAddressType AddressType) noexcept
{
	switch (AddressType)
	{
	case EVirtualTextureAddressType::Wrap:
		return Value - std::floor(Value);
	case EVirtualTextureAddressType::Mirror:
		return VTApplyAddressModeMirror(Value);
	case EVirtualTextureAddressType::Clamp:
	default:
		return (std::max)(0.0f, (std::min)(KVTAddressModeClampUpper, Value));
	}
}

/// @brief Folds both virtual coordinates (`ApplyAddressMode(float2, uint, uint)`, UE `:126-129`).
[[nodiscard]] inline FVTVector2 VTApplyAddressMode(const FVTVector2& UV,
	EVirtualTextureAddressType AddressU, EVirtualTextureAddressType AddressV) noexcept
{
	return FVTVector2{ VTApplyAddressMode(UV.X, AddressU), VTApplyAddressMode(UV.Y, AddressV) };
}

/// @brief The result of the automatic LOD selection: an integer level plus the trilinear fraction.
struct FVTMipLevelSelection
{
	/// @brief The level whose page table entry is fetched (clamped into `[0, MaxMip]`).
	std::uint32_t MipLevel = 0;

	/// @brief The unclamped, continuous level (`Computed + MipBias + GlobalMipBias + Noise`).
	float RawLevel = 0.0f;

	/// @brief The trilinear blend weight of `MipLevel + 1` (`frac(RawLevel)`, rescaled when clamped).
	float LevelFraction = 0.0f;
};

/// @brief The full automatic LOD selection (UE `TextureComputeVirtualMipLevel`, `VirtualTextureCommon.ush:262-291`).
///
/// `Raw = MipLevelAniso2D(ddx, ddy, MaxAnisoLog2) + MipBias + GlobalMipBias + Noise`, then the integer part
/// is clamped into the texture's own chain and the fraction is taken from the CLAMPED level (so the
/// trilinear pair never steps outside `[0, MaxMip]`, which would read a mip the page table does not have).
[[nodiscard]] inline FVTMipLevelSelection VTComputeVirtualMipLevel(const FVTVector2& Ddx,
	const FVTVector2& Ddy, float MipBias, float GlobalMipBias, float MaxAnisoLog2, float Noise,
	std::uint32_t MaxMip) noexcept
{
	FVTMipLevelSelection Selection;
	const float Computed = VTMipLevelAniso2D(Ddx, Ddy, MaxAnisoLog2);
	Selection.RawLevel   = Computed + MipBias + GlobalMipBias + Noise;

	const float Upper = static_cast<float>((std::max)(MaxMip, 1u));
	const float Clamped = (std::max)(0.0f, (std::min)(Upper, Selection.RawLevel));
	const float FloorValue = std::floor(Clamped);
	Selection.MipLevel = static_cast<std::uint32_t>(FloorValue);
	Selection.LevelFraction = Clamped - FloorValue;
	return Selection;
}

// ── Anisotropic multi-tap sampling (W0.4 / M29) ────────────────────────────────────────────────────
//
// WHY A MANUAL TAP LADDER AND NOT A HARDWARE ANISOTROPIC SAMPLER
//   The physical atlas packs 136-texel tiles next to each other, and a hardware anisotropic footprint is
//   free to walk out of the tile it started in -- it would average a road tile with whatever physical page
//   happens to sit beside it (a wall, a roof, a debug colour). UE 5.6's `TextureVirtualSampleAniso`
//   (`Engine/Shaders/Private/VirtualTextureCommon.ush:815-820`) can hand the gradient to the sampler because
//   its pools are laid out for it; here the tap positions have to be CLAMPED into the page's own 128-texel
//   window, which is only possible with an explicit ladder. The ladder is UE's rule
//   `NumTaps = clamp(ceil(AnisoRatio), 1, MaxAniso)` with the footprint's LONG axis as the tap direction.
//
// The CPU half below is the reference the GLSL mirrors (`VTAnisoTapCount` / `VTAnisoTapTexel`), so a test can
// assert the tap geometry without a device -- and the isotropic case degenerates to ONE tap on the centre,
// i.e. exactly the bilinear sample this code replaced.

/// @brief The hardware ceiling of the anisotropic tap ladder (`8`, Vulkan's `maxSamplerAnisotropy` default).
inline constexpr std::uint32_t KVTMipAnisoMaxTaps = 8;

/// @brief The tap count an anisotropy ratio implies: `clamp(ceil(Ratio), 1, MaxTaps)`.
///
/// A ratio of `<= 1` (isotropic, or a degenerate footprint) is ONE tap: the isotropic case must not pay for
/// a ladder it cannot use, and `ceil` of exactly 1 is 1 anyway.
[[nodiscard]] inline std::uint32_t VTAnisotropicTapCount(float AnisoRatio,
	std::uint32_t MaxTaps) noexcept
{
	const std::uint32_t Ceiling = (std::max)(1u, (std::min)(MaxTaps, KVTMipAnisoMaxTaps));
	if (!(AnisoRatio > 1.0f) || !std::isfinite(AnisoRatio))
	{
		return 1u;
	}
	const float Taps = std::ceil(AnisoRatio);
	if (!(Taps > 1.0f))
	{
		return 1u;
	}
	return (Taps >= static_cast<float>(Ceiling)) ? Ceiling : static_cast<std::uint32_t>(Taps);
}

/// @brief One anisotropic tap, in PAGE-LOCAL texel space (`[0, PageSize)` on both axes, guaranteed).
struct FVTAnisoTap
{
	FVTVector2 LocalTexel{};
};

/// @brief The full tap plan of ONE anisotropic sample: tap count, ratio and every clamped tap position.
struct FVTAnisoTapPlan
{
	/// @brief How many taps this footprint needs (`1 .. KVTMipAnisoMaxTaps`).
	std::uint32_t TapCount = 1u;

	/// @brief The measured anisotropy ratio (`max(len(dx), len(dy)) / min(...)`, `1` when degenerate).
	float AnisoRatio = 1.0f;

	/// @brief `true` when the LONG axis is `dUV/dx` (the direction the ladder walks along).
	bool bMajorIsX = true;

	/// @brief The taps, in order. Only the first `TapCount` entries are meaningful.
	FVTAnisoTap Taps[KVTMipAnisoMaxTaps]{};
};

/// @brief Plans the anisotropic ladder for one footprint (`TextureVirtualSampleAniso` on the CPU).
///
/// @param LocalTexel The footprint centre inside the RESIDENT page, in page texels.
/// @param DdxTexels  `dUV/dx` expressed in page texels of that same resident mip.
/// @param DdyTexels  `dUV/dy`, same units.
/// @param MaxTaps    The quality ceiling (clamped to `KVTMipAnisoMaxTaps`).
/// @param PageSize   The page's inner texel size (`KVTPageSize`).
///
/// Every tap is clamped into `[0.5, PageSize - 0.5]`, which is the half-texel inset that keeps a bilinear
/// fetch from reading the neighbouring physical page: the 4-texel border is there to absorb a *slightly*
/// out-of-range coordinate, not to be sampled as if it were content.
[[nodiscard]] inline FVTAnisoTapPlan VTPlanAnisotropicTaps(const FVTVector2& LocalTexel,
	const FVTVector2& DdxTexels, const FVTVector2& DdyTexels, std::uint32_t MaxTaps,
	float PageSize) noexcept
{
	FVTAnisoTapPlan Plan;
	const float LenX = std::sqrt(DdxTexels.X * DdxTexels.X + DdxTexels.Y * DdxTexels.Y);
	const float LenY = std::sqrt(DdyTexels.X * DdyTexels.X + DdyTexels.Y * DdyTexels.Y);
	const float MaxLen = (std::max)(LenX, LenY);
	const float MinLen = (std::min)(LenX, LenY);

	Plan.bMajorIsX = (LenX >= LenY);
	const FVTVector2 MajorDelta = Plan.bMajorIsX ? DdxTexels : DdyTexels;

	// A footprint with one DEGENERATE direction (`MinLen == 0`) is infinitely anisotropic; reporting the
	// ladder's ceiling is the honest answer (and `VTAnisotropicTapCount` clamps it there anyway).
	if (MinLen > 1.0e-6f)
	{
		Plan.AnisoRatio = MaxLen / MinLen;
	}
	else
	{
		Plan.AnisoRatio = (MaxLen > 1.0e-6f) ? static_cast<float>(KVTMipAnisoMaxTaps) : 1.0f;
	}
	Plan.TapCount = VTAnisotropicTapCount(Plan.AnisoRatio, MaxTaps);

	const float SafePage = (std::max)(PageSize, 1.0f);
	const float Lower    = 0.5f;
	const float Upper    = (std::max)(SafePage - 0.5f, Lower);
	for (std::uint32_t Tap = 0; Tap < Plan.TapCount; ++Tap)
	{
		// Centred ladder: for `N` taps the weights sit at `(i + 0.5) / N - 0.5` of the footprint, so an
		// isotropic-to-4:1 transition grows four taps AROUND the original sample instead of shifting it.
		const float T = ((static_cast<float>(Tap) + 0.5f) / static_cast<float>(Plan.TapCount)) - 0.5f;
		const float X = LocalTexel.X + MajorDelta.X * T;
		const float Y = LocalTexel.Y + MajorDelta.Y * T;
		Plan.Taps[Tap].LocalTexel = FVTVector2{ (std::max)(Lower, (std::min)(Upper, X)),
			(std::max)(Lower, (std::min)(Upper, Y)) };
	}
	return Plan;
}

/// @brief A page sampler for `VTSampleAnisotropicReference` (bilinear, in page-local texel coordinates).
using FVTPageSampleFn = FVTVector4 (*)(const void* UserData, float TexelX, float TexelY);

/// @brief The reference anisotropic average: the plain mean of the plan's taps.
///
/// The mean (not a weighted sum) is what the GLSL does and what UE's hardware ladder does: with the taps
/// spread evenly over the footprint, equal weights integrate the footprint's box filter along the long axis.
[[nodiscard]] inline FVTVector4 VTSampleAnisotropicReference(const FVTAnisoTapPlan& Plan,
	FVTPageSampleFn Sample, const void* UserData) noexcept
{
	if (Sample == nullptr || Plan.TapCount == 0u)
	{
		return FVTVector4{};
	}
	float SumX = 0.0f;
	float SumY = 0.0f;
	float SumZ = 0.0f;
	float SumW = 0.0f;
	for (std::uint32_t Tap = 0; Tap < Plan.TapCount; ++Tap)
	{
		const FVTVector4 Value = Sample(UserData, Plan.Taps[Tap].LocalTexel.X,
			Plan.Taps[Tap].LocalTexel.Y);
		SumX += Value.X;
		SumY += Value.Y;
		SumZ += Value.Z;
		SumW += Value.W;
	}
	const float Inv = 1.0f / static_cast<float>(Plan.TapCount);
	return FVTVector4{ SumX * Inv, SumY * Inv, SumZ * Inv, SumW * Inv };
}

/// @brief Unpacks a YCoCg-in-BC3 value (UE `VirtualTextureUnpackBaseColorYCoCg`, `:932-940`).
[[nodiscard]] inline FVTVector3 VTUnpackYCoCg(const FVTVector4& Packed) noexcept
{
	const float Y     = Packed.W;
	const float Scale = 1.0f / ((255.0f / 8.0f) * Packed.Z + 1.0f);
	const float Co    = (Packed.X - 128.0f / 255.0f) * Scale;
	const float Cg    = (Packed.Y - 128.0f / 255.0f) * Scale;
	return FVTVector3{ Y + Co - Cg, Y + Cg, Y - Co - Cg };
}

/// @brief Generic normal unpack (UE `VirtualTextureUnpackNormal`, `:942-949`).
[[nodiscard]] inline FVTVector3 VTUnpackNormal(float PackedX, float PackedY, float PackedSignZ) noexcept
{
	const float NormalX = PackedX * (255.0f / 127.0f) - 1.0f;
	const float NormalY = PackedY * (255.0f / 127.0f) - 1.0f;
	const float SignZ   = PackedSignZ * 2.0f - 1.0f;
	const float Squared = 1.0f - (NormalX * NormalX + NormalY * NormalY);
	const float NormalZ = std::sqrt((std::max)(0.0f, Squared)) * SignZ;
	return FVTVector3{ NormalX, NormalY, NormalZ };
}

/// @brief Normal from a BC5 payload (UE `VirtualTextureUnpackNormalBC5`, `:963-967`).
[[nodiscard]] inline FVTVector3 VTUnpackNormalBC5(const FVTVector2& PackedXY) noexcept
{
	return VTUnpackNormal(PackedXY.X, PackedXY.Y, 1.0f);
}

/// @brief 16-bit height from the R/G channels of a payload (a data-preserving `R8G8` height layer).
///
/// `Packed16 = round(r * 255) * 256 + round(g * 255)`, then `Packed16 / 65535 * Scale + Bias`. UE's own
/// `VirtualTextureUnpackHeight` (`:975-979`) is the single-channel `r * scale + bias` form; this variant is
/// the two-channel one a height RVT needs, and both appear in the snippet.
[[nodiscard]] inline float VTUnpackHeight16(const FVTVector2& PackedHiLo, float Scale, float Bias) noexcept
{
	const float High = std::floor((std::max)(0.0f, (std::min)(1.0f, PackedHiLo.X)) * 255.0f + 0.5f);
	const float Low  = std::floor((std::max)(0.0f, (std::min)(1.0f, PackedHiLo.Y)) * 255.0f + 0.5f);
	const float Packed16 = High * 256.0f + Low;
	return (Packed16 / 65535.0f) * Scale + Bias;
}

/// @brief Single-channel height unpack (UE `VirtualTextureUnpackHeight`, `:975-979`).
[[nodiscard]] inline float VTUnpackHeight(float Packed, float Scale, float Bias) noexcept
{
	return Packed * Scale + Bias;
}


/// @brief Bit-reversal of a 32-bit word (ported from UE 5.6 `FMath::ReverseBits`, a pure integer op).
///
/// First half of the low-discrepancy feedback sequence: a frame counter is bit-reversed so consecutive
/// frames land in OPPOSITE halves / quadrants / ... of the tile, instead of slowly walking one axis.
[[nodiscard]] constexpr std::uint32_t VTReverseFeedbackBits(std::uint32_t Bits) noexcept
{
	Bits = (Bits << 16u) | (Bits >> 16u);
	Bits = ((Bits & 0x00FF00FFu) << 8u) | ((Bits & 0xFF00FF00u) >> 8u);
	Bits = ((Bits & 0x0F0F0F0Fu) << 4u) | ((Bits & 0xF0F0F0F0u) >> 4u);
	Bits = ((Bits & 0x33333333u) << 2u) | ((Bits & 0xCCCCCCCCu) >> 2u);
	Bits = ((Bits & 0x55555555u) << 1u) | ((Bits & 0xAAAAAAAAu) >> 1u);
	return Bits;
}

/// @brief Reversal of a 2D Morton code's two interleaved axes (UE 5.6 `FMath::ReverseMortonCode2`).
[[nodiscard]] constexpr std::uint32_t VTReverseFeedbackMorton2(std::uint32_t Bits) noexcept
{
	Bits &= 0x55555555u;
	Bits = (Bits | (Bits >> 1u)) & 0x33333333u;
	Bits = (Bits | (Bits >> 2u)) & 0x0F0F0F0Fu;
	Bits = (Bits | (Bits >> 4u)) & 0x00FF00FFu;
	Bits = (Bits | (Bits >> 8u)) & 0x0000FFFFu;
	return Bits;
}

/// @brief The feedback-tile position one frame samples (UE 5.6 `SampleVirtualTextureFeedbackSequence`).
///
/// `VirtualTextureFeedbackResource.cpp:1112-1126`, ported verbatim minus the UE container types:
/// `SequenceSize = TileSize^2`, `PixelIndex = Frame % SequenceSize`, bit-reverse it, split the two Morton
/// axes and re-interleave them into a linear tile index. Feeding this into the sampling snippet as a push
/// constant is the whole CPU side of the 1/256 decimation, and `N^2` frames cover an `N x N` tile exactly
/// once -- the property a naive `Frame % 256` counter does not have.
/// @param TileSize Feedback tile edge in samples (`16` == 1/256 decimation); rounded UP to a power of two,
///                 and clamped to `1` so the shift below can never be a shift by 32 (undefined behaviour).
[[nodiscard]] constexpr std::uint32_t VTComputeFeedbackJitterOffset(std::uint64_t FrameIndex,
	std::uint32_t TileSize = 16u) noexcept
{
	if (TileSize < 1u)
	{
		TileSize = 1u;
	}
	std::uint32_t TileSizeLog2 = 0;
	while ((1u << TileSizeLog2) < TileSize)
	{
		++TileSizeLog2;
	}
	TileSize = 1u << TileSizeLog2;
	const std::uint32_t SequenceSize = TileSize * TileSize;
	const std::uint32_t PixelIndex   = static_cast<std::uint32_t>(FrameIndex % SequenceSize);
	// A 1-sample tile has nothing to spread, and shifting by 32 would be undefined behaviour.
	const std::uint32_t ReversedBits = VTReverseFeedbackBits(PixelIndex);
	const std::uint32_t AddressShift = 32u - 2u * TileSizeLog2;
	const std::uint32_t PixelAddress = (AddressShift < 32u) ? (ReversedBits >> AddressShift) : 0u;
	const std::uint32_t X            = VTReverseFeedbackMorton2(PixelAddress);
	const std::uint32_t Y            = VTReverseFeedbackMorton2(PixelAddress >> 1u);
	return (X + Y * TileSize) & (SequenceSize - 1u);
}

/// @brief Opaque, copyable identity of one registered virtual texture (`Id == 0` == invalid).
///
/// Ids are never reused, so a handle retained across an unregister can only ever answer "gone", never
/// alias a texture that was registered later.
struct FVirtualTextureId
{
	std::uint32_t Id = KInvalidVirtualTextureId;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != KInvalidVirtualTextureId; }
	[[nodiscard]] constexpr bool operator==(const FVirtualTextureId&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FVirtualTextureId&) const noexcept = default;
};

// ── Configuration / descriptor / statistics ────────────────────────────────────────────────

/// @brief Where a virtual texture's texels come from.
enum class EVirtualTextureSourceType : std::uint8_t
{
	/// @brief **SVT**: a `.mvtex` tile archive on disk, read one tile at a time through the VFS.
	StreamingFile = 0,

	/// @brief **RVT**: produced on the GPU by an `IVirtualTextureBakeProvider` callback on demand.
	RuntimeBake = 1,
};

/// @brief Human-readable source-type name (`"StreamingFile"` / `"RuntimeBake"`).
[[nodiscard]] constexpr const char* ToString(EVirtualTextureSourceType Type) noexcept
{
	switch (Type)
	{
	case EVirtualTextureSourceType::StreamingFile: return "StreamingFile";
	case EVirtualTextureSourceType::RuntimeBake:   return "RuntimeBake";
	}
	return "Unknown";
}

// ── The separated per-frame page budgets (Wave 3 / W3-3, VT-12) ─────────────────────────────
//
// Published BEFORE `FVirtualTextureConfig` because `ResolvePageBudgets` (an in-class member function) uses
// them: a namespace-scope entity must already be declared at that point, not merely declared later in the
// file. Every number is UE 5.6's, quoted from `VirtualTextureScalability.cpp:12-41`.

/// @brief `FVirtualTextureConfig::MaxSvtPagesPerFrame` default when the separated budget is in force (`32`).
///
/// UE's `r.VT.MaxUploadsPerFrame.Streaming = 32`: an SVT page is a bounded read plus a buffer-to-image copy,
/// and issuing it EARLY is exactly what makes a 16K texture reach 90% coverage inside 40 frames.
inline constexpr std::uint32_t KVirtualTextureDefaultSvtPagesPerFrame = 32;

/// @brief `FVirtualTextureConfig::MaxRvtBakePagesPerFrame` default (`2`, UE's in-game `r.VT.MaxUploadsPerFrame`).
///
/// One new RVT page is a whole scene render into a tile, so UE only allows two per frame in game.
inline constexpr std::uint32_t KVirtualTextureDefaultRvtBakePagesPerFrame = 2;

/// @brief `FVirtualTextureConfig::MaxRvtRepaintPagesPerFrame` default (`8`, UE's Editor produce limit).
///
/// Re-baking a RESIDENT page costs no allocation and no page-table entry, only the render; it is the
/// `continuous update` channel and the one a brush edit travels on.
inline constexpr std::uint32_t KVirtualTextureDefaultRvtRepaintPagesPerFrame = 8;

/// @brief The physical pool one process configures once (`IVirtualTextureService::Initialize`).
///
/// The pool is a hard VRAM budget, not a hint: `PhysicalTilesX * PhysicalTilesY` tiles of
/// `136 x 136 x 4` bytes per layer are allocated up front and NEVER grow. A virtual texture may address
/// thousands of pages; at most this many of them are resident at any instant. That asymmetry is the whole
/// point of virtual texturing.
struct FVirtualTextureConfig
{
	/// @brief Physical tiles across the atlas (clamped to `[1, KVTMaxPhysicalTilesPerAxis]`).
	std::uint32_t PhysicalTilesX = 16;

	/// @brief Physical tiles down the atlas (clamped to `[1, KVTMaxPhysicalTilesPerAxis]`).
	std::uint32_t PhysicalTilesY = 16;

	/// @brief The LEGACY single per-frame budget: how many PHYSICAL TILE payloads ONE frame may upload.
	///
	/// The budget exists so a camera cut cannot turn into a thousand-tile hitch: it caps the per-frame
	/// transfer AND bake volume, and everything above it stays requested and simply arrives a frame later.
	///
	/// **Since W2-4 it counts TILE payloads, not pages**: a 3-layer page consumes three units (one staged
	/// `136 x 136 x 4` block per layer), which is exactly what the staging region is sized for. A
	/// single-layer pool therefore behaves exactly as before.
	///
	/// **Since W3-3 (VT-12) it is the COMPATIBILITY fallback only.** The three separated budgets below are the
	/// real contract; when all three are left at `0` the pool derives them from THIS field, which reproduces
	/// the pre-W3-3 behaviour byte for byte (a single combined limit, exactly UE's `bUseCombinedLimit`
	/// compatibility special case at `VirtualTextureSystem.cpp:2324-2342`). See `ResolvePageBudgets`.
	std::uint32_t MaxPagesUploadedPerFrame = 8;

	/// @brief Pages of a STREAMING (SVT) texture one frame may admit (`0` == derive from the legacy field).
	///
	/// SVT and RVT have completely different cost models, which is why one number cannot serve both (VT-12):
	/// an SVT page is a bounded `ReadFileRange` + a `CopyBufferToTexture` (cheap, and issuing it EARLY is what
	/// makes a big texture converge), while an RVT page is a whole scene render into a tile (expensive). UE
	/// therefore publishes `r.VT.MaxUploadsPerFrame.Streaming = 32` next to `r.VT.MaxUploadsPerFrame = 2`
	/// (`VirtualTextureScalability.cpp:20-41`) and states the reason at
	/// `VirtualTextureSystem.cpp:2324-2342`. `KVirtualTextureDefaultSvtPagesPerFrame` is that 32.
	std::uint32_t MaxSvtPagesPerFrame = 0;

	/// @brief NEW RVT pages one frame may bake (`0` == derive from the legacy field).
	///
	/// A new RVT page is a first-time render of a tile; UE's in-game default is `2`
	/// (`r.VT.MaxUploadsPerFrame`), because one page can already cost a full scene pass.
	std::uint32_t MaxRvtBakePagesPerFrame = 0;

	/// @brief RESIDENT RVT pages one frame may RE-BAKE (`0` == derive from the legacy field).
	///
	/// The third channel (UE's "continuous update", `MaxPagesProducedPerFrame = 32` in the Editor, `1` in
	/// game). A resident dirty page re-bakes IN PLACE -- it costs no allocation, no page-table entry and no
	/// residency decision, only the render -- so it is budgeted separately from a first-time bake and always
	/// served BEFORE the fresh-page tiers (a visible edit must never be starved).
	std::uint32_t MaxRvtRepaintPagesPerFrame = 0;

	/// @brief Atlas layers to allocate (`1..KVTMaxLayers`); every layer shares the same slot index.
	std::uint32_t LayerCount = 1;

	/// @brief Eviction hysteresis in frames (`KVTMaxLayers`-independent; UE's `r.VT.PageFreeThreshold`).
	///
	/// A page touched within this many frames is NOT evictable, which is what stops the thrash loop
	/// (evict -> immediately needed -> evict) a pure LRU falls into when the working set is a little larger
	/// than the pool. `15` is UE's default (`VirtualTextureScalability.cpp:74-80`); `0` disables the band
	/// and reproduces a strict LRU (useful for a regression that wants an eviction on the very next frame).
	std::uint32_t PageFreeThreshold = 15;

	/// @brief The STORAGE encoding each layer's `.mvtex v2` payload is authored with (`Rgba8` = no change).
	///
	/// This is a *cook-time* declaration, not a VRAM format: the RHI in this engine exposes no
	/// block-compressed `ERHIFormat`, so the pool always materialises `R8G8B8A8_UNorm` atlases and decodes a
	/// compressed payload once, on load. The declaration is still load-bearing — it is what lets the loader
	/// validate the archive against the pool and what the VRAM/disk budget statistics are derived from.
	std::array<EVirtualTextureCompressionType, KVTMaxLayers> LayerCompression{
		EVirtualTextureCompressionType::Rgba8, EVirtualTextureCompressionType::Rgba8,
		EVirtualTextureCompressionType::Rgba8, EVirtualTextureCompressionType::Rgba8 };

	// ── Wave 3 / W3-3 (VT-10 / VT-03) scheduling and raster switches ────────────────────────

	/// @brief Runs the RVT bake in a SECOND feature at `ERenderFeatureStage::PostProcess` instead of in `Setup`.
	///
	/// `false` (the default) keeps the historical single-feature shape: `VirtualTexture.Update`,
	/// `.Bake` and `.Publish` all schedule at `Setup`, which is what every pre-W3-3 regression measures and
	/// what a provider that produces PROCEDURAL pages wants (no scene dependency, so no reason to wait).
	///
	/// `true` splits the frame the way UE 5.6 does with its `EUpdatePhase::Begin/End` pair
	/// (`VirtualTextureSystem.h:225-232`): the page-table update and the SVT tile copies stay in `Setup` (this
	/// frame's sampling must already see them), while the RVT bake and the `Publish` barriers move to a
	/// dedicated feature that renders AFTER every `Scene3D` pass -- so a provider that reads this frame's
	/// GBuffer / height / GPU-Scene data finally sees THIS frame instead of the previous one (VT-10).
	///
	/// The second feature is only registered when this is `true`, so the default single-feature path is
	/// untouched bit for bit (the P3.6b / W2-4 regressions keep measuring exactly what they measured before).
	bool bScenePostRvtBake = false;

	/// @brief Writes the page table with the `VirtualTexture.PageTableRaster` GPU update pass (W3-3, VT-03).
	///
	/// `true` (the default) is the ported UE 5.6 page-table update: the painter rectangles of this frame are
	/// packed into ONE `CpuToGpu` update list per pool and consumed by a compute kernel that mirrors
	/// `PageTableUpdate.usf:21-110`, so the page table is written by the GPU instead of by a buffer-to-image
	/// copy per rectangle. This is safe to leave on because the kernel is a PURE projection of the CPU shadow:
	/// every rectangle already carries the exact packed page-table words the shadow holds, so the GPU and the
	/// CPU cannot disagree.
	///
	/// `false` forces the CPU path (`CopyBufferToTexture` of the same rectangles). The pool also falls back to
	/// it automatically when the kernel cannot be compiled (a device without a usable compute format, a
	/// headless CLI that never initialized a device, ...) and counts that once through
	/// `FVirtualTextureStats::PageTableRasterFallbacks`, so "the GPU path is silently dead" is an observable.
	bool bEnablePageTableRaster = true;

	/// @brief Places every registration inside ONE shared virtual page-table address space (W3-3, VT-13).
	///
	/// `false` (the default) keeps one page-table texture per registration -- the historical shape, which every
	/// existing consumer and regression samples through `GetPageTableTexture(Vt)` with no region offset.
	///
	/// `true` creates ONE consolidated page table of `SharedPageTablePagesPerAxis` squared pages and lets the
	/// quadtree allocator hand each registration an aligned block inside it, so the frame graph imports ONE
	/// page-table texture instead of one per registration (`KVTMaxVirtualTextures` is a 3-bit ABI field, so the
	/// number of TEXTURES -- not the number of registrations -- is what had to stop scaling).
	///
	/// A consumer that samples a region-addressed page table must call
	/// `IVirtualTextureService::GetPageTableRegionOffset` and pass it to
	/// `VTSampleVirtualTextureRegion`, because the page table's own size is now the space size, not the
	/// texture's. Nothing on the default path changes.
	bool bSharedPageTableAddressSpace = false;

	/// @brief Page edge of the shared address space (`0` == derive from the largest legal virtual texture).
	///
	/// Rounded up to a power of two and clamped to `4096` pages (`KVTPageMapMaxAxis`). Ignored unless
	/// `bSharedPageTableAddressSpace` is set.
	std::uint32_t SharedPageTablePagesPerAxis = 0;

	// ── Wave 2C / W2C.4: the COMPRESSED PHYSICAL POOL (closes M28) ─────────────────────────
	//
	// Before W2C.4 the pool had exactly ONE residency format: `136 x 136 x 4` == 73 984 B per page per
	// layer. A `.mvtex v2` archive could be cooked BC1 / BC5 / YCoCg-BC3 (4x-8x smaller on disk) and the
	// loader DECODED it straight back into that RGBA8 page, so the compression was a disk-only win and
	// every resident page still cost 73 984 B of VRAM.
	//
	// Now each layer declares a PHYSICAL format (below) and the pool's whole residency budget follows it:
	// a BC1 page is 9 248 B (8x), a BC5 / YCoCg-BC3 page is 18 496 B (4x). Whether the DEVICE can sample
	// that format is a separate question, answered once per layer by `ResolvePhysicalPoolRhiFormat` (the
	// single seam onto W2C.3's `ERHIFormat` enumerators). When it answers "yes" the atlas really is a
	// block-compressed image and the upload stages the cooked blocks as they are; when it answers "no" (a
	// device without `textureCompressionBC`, or the YCoCg-BC3 carrier W2C.3 does not add) the atlas stays
	// `R8G8B8A8_UNorm` and every page is decoded on the way in -- but the residency accounting, the staging
	// footprint and the per-frame byte budget are the compressed ones in BOTH cases, which is exactly what
	// makes the device-support question a format switch rather than a re-architecture.

	/// @brief The PHYSICAL format each atlas layer resides in (`Rgba8` == the historical pool).
	///
	/// This declaration drives TWO things at once, and that is deliberate:
	///   - the RESIDENCY BUDGET of that layer (what a resident page is charged and reports), which is what
	///     `CompressedPoolBytesSaved` measures;
	///   - the `ERHIFormat` the layer's atlas is ALLOCATED with (`ResolveLayerAtlasFormat`), i.e. whether
	///     the cooked blocks are copied straight in or decoded first. The atlas follows THIS DECLARATION,
	///     never the archive's cook: a pool whose layers are left at `Rgba8` keeps handing every existing
	///     shader an `R8G8B8A8_UNorm` image no matter what the archives were cooked with.
	///
	/// A layer whose `.mvtex` payload was cooked block-compressed can reside in its own format with NO
	/// re-encode, so `Bc1` here means "keep the cooked BC1 blocks", not "compress it now". An explicit
	/// non-`Rgba8` declaration that DISAGREES with the archive's own encoding is refused (a warning + the
	/// archive wins; see `ResolveLayerPhysicalFormat`), because the pool cannot invent blocks the cook never
	/// wrote.
	std::array<EVirtualTexturePhysicalFormatType, KVTMaxLayers> LayerPhysicalFormat{
		EVirtualTexturePhysicalFormatType::Rgba8, EVirtualTexturePhysicalFormatType::Rgba8,
		EVirtualTexturePhysicalFormatType::Rgba8, EVirtualTexturePhysicalFormatType::Rgba8 };

	/// @brief `false` forces every layer back to `Rgba8` (the pre-W2C.4 residency, e.g. for a host that wants
	///        the exact historical staging profile and no compressed pages at all).
	///
	/// `true` (the default) lets a layer ADOPT its cooked encoding as its physical format, which is what
	/// makes an already-cooked BC1 archive stream without being inflated to 73 984 B per page.
	bool bRetainCompressedPhysicalPages = true;

	/// @brief The physical format ONE layer of one texture must actually reside in.
	///
	/// The rule, in order (and it is the ONLY place the rule lives, so the loader, the upload path and the
	/// statistics cannot disagree):
	///   1. `bRetainCompressedPhysicalPages == false` -> `Rgba8` (explicit opt-out);
	///   2. the archive layer is `Rgba8` -> `Rgba8` (there are no blocks to keep);
	///   3. `LayerPhysicalFormat[Layer]` declares a compressed format that MATCHES the archive -> it;
	///   4. `LayerPhysicalFormat[Layer]` is `Rgba8` (undeclared) -> the archive's own encoding;
	///   5. `LayerPhysicalFormat[Layer]` declares a DIFFERENT compressed format -> the archive wins (a
	///      conversion is a re-cook, never something the streaming path may silently do).
	///
	/// @param Layer             The atlas layer (`>= KVTMaxLayers` answers `Rgba8`).
	/// @param ArchiveCompression How the `.mvtex` layer was cooked (`Rgba8` for an RVT / v1 archive).
	[[nodiscard]] EVirtualTexturePhysicalFormatType ResolveLayerPhysicalFormat(std::uint32_t Layer,
		EVirtualTextureCompressionType ArchiveCompression) const noexcept
	{
		if (Layer >= KVTMaxLayers || !bRetainCompressedPhysicalPages
			|| ArchiveCompression == EVirtualTextureCompressionType::Rgba8)
		{
			return EVirtualTexturePhysicalFormatType::Rgba8;
		}
		const EVirtualTexturePhysicalFormatType Cooked = ToPhysicalFormatType(ArchiveCompression);
		const EVirtualTexturePhysicalFormatType Declared = LayerPhysicalFormat[Layer];
		if (Declared == EVirtualTexturePhysicalFormatType::Rgba8)
		{
			return Cooked; // undeclared: adopt the cook
		}
		return (Declared == Cooked) ? Declared : Cooked; // a mismatch is the archive's call
	}

	/// @brief The physical format ONE atlas layer is ALLOCATED with (after the W2C.3 RHI mapping).
	///
	/// This is the format the atlas texture really has, which is `Rgba8` whenever the device cannot sample
	/// the layer's physical format (`ResolvePhysicalPoolRhiFormat` answers `R8G8B8A8_UNorm`). The two
	/// questions -- "what does a resident page cost" (physical format) and "what format is the image"
	/// (this) -- are deliberately separate: a compressed physical format with an RGBA8 image is the
	/// graceful state, and `FVirtualTextureStats::HardwareCompressedLayers` reports it honestly.
	[[nodiscard]] EVirtualTexturePhysicalFormatType ResolveLayerAtlasFormat(std::uint32_t Layer,
		const FRHICapabilities& Caps) const noexcept
	{
		const EVirtualTexturePhysicalFormatType Physical = (Layer < KVTMaxLayers)
			? LayerPhysicalFormat[Layer]
			: EVirtualTexturePhysicalFormatType::Rgba8;
		return IsPhysicalPoolRhiFormatCompressed(Physical, Caps) ? Physical
																 : EVirtualTexturePhysicalFormatType::Rgba8;
	}

	/// @brief The physical-pool byte budget of `ResidentPages` resident pages of THIS configuration.
	///
	/// The number a regression asserts on for the 4x / 8x claim, without a device and without a plugin
	/// instance: `ComputePhysicalPoolBudget` is pure arithmetic over the per-layer formats.
	[[nodiscard]] FVTPhysicalPoolBudget ComputePoolBudget(std::uint32_t ResidentPages) const noexcept
	{
		const std::uint32_t Layers = (std::max)(1u, (std::min)(LayerCount, KVTMaxLayers));
		return ComputePhysicalPoolBudget(ResidentPages, Layers,
			std::span<const EVirtualTexturePhysicalFormatType>(LayerPhysicalFormat.data(), Layers));
	}

	/// @brief The three EFFECTIVE per-frame page budgets, after the legacy compatibility rule is applied.
	///
	/// This is the ONLY place the derivation lives, so a test can assert it without initializing a device:
	///   - all three separated fields `0` -> the legacy `MaxPagesUploadedPerFrame` is used for all three
	///     (pre-W3-3 behaviour, including its `tile payload` accounting);
	///   - otherwise every `0` field falls back to its own documented default
	///     (`KVirtualTextureDefault{Svt,RvtBake,RvtRepaint}PagesPerFrame`), which is UE's split.
	struct FPageBudget
	{
		/// @brief Pages of a streaming (SVT) texture admitted per frame.
		std::uint32_t SvtPages = 0;

		/// @brief NEW RVT pages baked per frame.
		std::uint32_t RvtBakePages = 0;

		/// @brief RESIDENT RVT pages re-baked per frame.
		std::uint32_t RvtRepaintPages = 0;

		/// @brief `true` while the legacy combined limit is in force (the compatibility special case).
		bool bCombinedLegacyLimit = false;
	};

	/// @brief Resolves `MaxSvt/RvtBake/RvtRepaintPagesPerFrame` (see `FPageBudget` for the rule).
	[[nodiscard]] FPageBudget ResolvePageBudgets() const noexcept
	{
		FPageBudget Budget;
		const bool bAnySeparated = (MaxSvtPagesPerFrame != 0u) || (MaxRvtBakePagesPerFrame != 0u)
			|| (MaxRvtRepaintPagesPerFrame != 0u);
		if (!bAnySeparated)
		{
			Budget.SvtPages             = (MaxPagesUploadedPerFrame == 0u) ? 1u : MaxPagesUploadedPerFrame;
			Budget.RvtBakePages         = Budget.SvtPages;
			Budget.RvtRepaintPages      = Budget.SvtPages;
			Budget.bCombinedLegacyLimit = true;
			return Budget;
		}
		Budget.SvtPages        = (MaxSvtPagesPerFrame != 0u) ? MaxSvtPagesPerFrame
															 : KVirtualTextureDefaultSvtPagesPerFrame;
		Budget.RvtBakePages    = (MaxRvtBakePagesPerFrame != 0u) ? MaxRvtBakePagesPerFrame
																 : KVirtualTextureDefaultRvtBakePagesPerFrame;
		Budget.RvtRepaintPages = (MaxRvtRepaintPagesPerFrame != 0u) ? MaxRvtRepaintPagesPerFrame
																	 : KVirtualTextureDefaultRvtRepaintPagesPerFrame;
		return Budget;
	}
};

class IVirtualTextureBakeProvider;

/// @brief One virtual texture to register.
struct FVirtualTextureDesc
{
	/// @brief Virtual resolution in texels (mip 0). Must be a non-zero multiple of `KVTPageSize`.
	std::uint32_t VirtualWidth = 0;

	/// @brief Virtual resolution in texels (mip 0). Must be a non-zero multiple of `KVTPageSize`.
	std::uint32_t VirtualHeight = 0;

	/// @brief SVT (stream a `.mvtex` archive) or RVT (bake on demand).
	EVirtualTextureSourceType SourceType = EVirtualTextureSourceType::StreamingFile;

	/// @brief Canonical VFS path of the `.mvtex` archive (`StreamingFile` only).
	std::string VirtualFilePath;

	/// @brief The runtime bake callback (`RuntimeBake` only; ignored for SVT).
	/// @note NOT owned: the caller keeps it alive for the registration's whole lifetime.
	IVirtualTextureBakeProvider* BakeProvider = nullptr;

	/// @brief Diagnostics only (`"Terrain"`, `"RockDiffuse"`); never a lookup key.
	std::string DebugName;
};

/// @brief Live pool statistics — every field is an observable a regression can assert on.
struct FVirtualTextureStats
{
	/// @brief How many physical tiles the pool owns (`PhysicalTilesX * PhysicalTilesY`).
	std::uint32_t PhysicalCapacityPages = 0;

	/// @brief How many of them currently hold a resident page (including every root page).
	std::uint32_t ResidentPages = 0;

	/// @brief Total pages streamed in / baked since the pool was created (`> 0` proves real streaming).
	std::uint64_t StreamedInPages = 0;

	/// @brief Total pages evicted by the LRU when the pool ran out of room (`> 0` proves real eviction).
	std::uint64_t EvictedPages = 0;

	/// @brief Total RVT pages baked by a provider (`> 0` proves the runtime bake path ran).
	std::uint64_t RvtBakedPages = 0;

	/// @brief Total page requests the GPU feedback ring delivered (CPU requests are not counted here).
	std::uint64_t FeedbackRequests = 0;

	// ── Wave 0 (VT-01 / VT-03 / VT-04 / VT-05) observables ────────────────────────────────
	//
	// Appended after the original six fields so an aggregate initializer written against the old shape
	// still compiles. Every one of them is here because the matching code path used to fail SILENTLY,
	// and a regression has to be able to assert on it.

	/// @brief Feedback requests the ring could not hold (`Count - Capacity`, derived on the CPU).
	///
	/// Never silently dropped again: the snippet's `atomicAdd` keeps counting past `RequestCapacity`, so
	/// the ring's own word 0 reports the exact number of lost requests. A 1080p miss-heavy frame is
	/// expected to read `0` here once the sampling snippet decimates 1/256.
	std::uint64_t FeedbackOverflow = 0;

	/// @brief Feedback words naming a registration slot whose generation no longer matches (VT-04).
	///
	/// The observable that proves the 8-bit `VtId` wrap is closed: a long register / unregister session
	/// must keep `StaleFeedback` at `0` for requests it did not originate, and `FeedbackRequests` must keep
	/// growing instead of dying at the 256th registration.
	std::uint64_t StaleFeedback = 0;

	/// @brief Requests the cross-frame queue could not hold (`> MaxUniquePages` pending at once).
	///
	/// The ONLY way a request is dropped now (VT-05): the queue survives frames, `MarkRegionDirty` pages
	/// outrank GPU feedback, and a page leaves it only when it becomes resident.
	std::uint64_t LostPages = 0;

	/// @brief Feedback ring reads REFUSED because the writing frame's GPU work was not provably done.
	///
	/// `IRHI::IsFrameEpochComplete` is the gate (VT-16 / VT-05): a read of an unfinished ring would be
	/// either `0` requests or a half-written word, so the drain is deferred instead -- never a `WaitIdle`.
	std::uint64_t DeferredDrains = 0;

	/// @brief How many page-table entries the LAST incremental rebuild rewrote (`O(affected)`, not O(all)).
	///
	/// The VT-03 observable: streaming one fine page must move this by a single-digit number, not by
	/// `MipCount x Y x X` (which is what the old full rebuild cost every frame).
	std::uint64_t DirtyPageUpdates = 0;

	/// @brief How many times a rebuild had to fall back to the whole chain (a coarser mip changed).
	///
	/// Bounded and counted instead of hidden: evicting a mip-0 page touches one entry, but a root page
	/// arriving legitimately re-derives its whole subtree, and past a threshold a full rebuild is cheaper.
	std::uint64_t FullTableRebuilds = 0;

	/// @brief Requests still queued for a later frame (a GAUGE, sampled at the end of the last frame).
	std::uint64_t DeferredPages = 0;

	/// @brief `.mvtex` tile reads currently in flight on the host `FTaskSystem` (`0` without one).
	std::uint64_t AsyncReadsPending = 0;

	/// @brief Total tile reads that completed ASYNCHRONOUSLY (`> 0` proves the RDG execute path is clean).
	///
	/// The Setup-phase fallback read is deliberately NOT counted: this gauge exists so a regression can
	/// prove the worker-thread path really ran once a `FTaskSystem` is attached (`SetTaskSystem`).
	std::uint64_t AsyncReadsCompleted = 0;

	/// @brief The 1/256 feedback-tile position the last frame asked its shaders to sample.
	///
	/// `VTComputeFeedbackJitterOffset(FrameCounter)`: a consumer pushes it into its own constant block and
	/// calls `VTSampleVirtualTextureJittered` with it, so a test can prove the sequence really advances.
	std::uint32_t FeedbackJitterOffset = 0;

	// ── Wave 2 / W2-4 (VT-06 / VT-07 / VT-09 / VT-11) observables ────────────────────────
	//
	// Appended after the Wave 0 block for the same reason: an aggregate initializer written against the
	// older shape still compiles, and every field here exists because the matching mechanism used to be
	// absent (a pool with no closed loop, a format with no compression, a sampler with no LOD).

	/// @brief The CLOSED-LOOP mip bias the residency regulator currently asks every sampler to add.
	///
	/// `FResidencyRegulator::GetGlobalMipBias()` (`VirtualTexturePhysicalSpace.cpp:259-303`), in
	/// `[0, 4]`: `0` means "the working set fits", `1` means "request one mip coarser". A consumer pushes
	/// this into its sampling call (`VTSampleVirtualTextureAutoLOD(..., GlobalMipBias, ...)`), which is what
	/// turns "the pool is over-subscribed" from a stutter into a controlled resolution reduction.
	/// It is the ONE number that must converge instead of oscillating, so it is published here rather than
	/// hidden behind a service method.
	float GlobalMipBias = 0.0f;

	/// @brief Pages touched inside the eviction hysteresis band last frame (`GetVisiblePageCount`).
	std::uint32_t VisiblePages = 0;

	/// @brief Pages pinned by `SetPageLocked` (never evictable while locked).
	std::uint32_t LockedPages = 0;

	/// @brief The hysteresis band actually in force (`FVirtualTextureConfig::PageFreeThreshold`).
	std::uint32_t PageFreeThreshold = 0;

	/// @brief Times the regulator forced the bias to `0` because too much of the pool was locked.
	///
	/// The `LockedUpperBound == 0.65` branch of the UE controller: when most of the pool is pinned, raising
	/// the bias would only blur everything for a problem the bias cannot solve, so it is zeroed instead.
	/// A non-zero value here is not an error, but a *growing* one while `GlobalMipBias` stays `0` means the
	/// pool is pinned rather than busy — exactly the situation a budget assertion should catch.
	std::uint64_t MipBiasLockedResets = 0;

	/// @brief VRAM committed by the physical atlases (`tiles * 136 * 136 * 4 * layers`).
	std::uint64_t PhysicalAtlasBytes = 0;

	/// @brief Bytes the registered `.mvtex` archives occupy ON DISK (`0` for RVT registrations).
	std::uint64_t ArchiveBytesOnDisk = 0;

	/// @brief What those archives would occupy UNCOMPRESSED (the `.mvtex v2` >= 4x ratio denominator).
	std::uint64_t ArchiveBytesUncompressed = 0;

	/// @brief How many registered layers are stored block-compressed (`Bc1` / `Bc5` / `YCoCgBc3`).
	std::uint32_t CompressedLayers = 0;

	/// @brief Tiles the loader decoded from a block-compressed payload into the RGBA8 pool.
	///
	/// `> 0` proves the graceful-fallback path ran; `0` on a compressed archive would mean the pool sampled
	/// block bytes as if they were RGBA8, which is the class of silent corruption this counter exists to
	/// make impossible to miss.
	std::uint64_t BlockDecodedTiles = 0;

	// ── Wave 3 / W3-3 (VT-03 / VT-10 / VT-12 / VT-13) observables ────────────────────────
	//
	// Appended after the Wave 2 block for the same reason every earlier block was appended: an aggregate
	// initializer (or a consumer built against the older shape) still compiles.

	/// @brief Painter rectangles the page-table expansion emitted last frame (VT-03).
	///
	/// The headline number of the decoupling: `DirtyPageUpdates` counts the page-table TEXELS rewritten, this
	/// counts the RECTANGLES that describe them. For the steady state (a handful of mip-0 pages arriving)
	/// both stay in single digits no matter how many pages the virtual texture has -- which is what makes the
	/// "16K texture, 8 changed pages, `< 1/50` of a full rebuild" assertion measuring something real.
	std::uint64_t PainterRects = 0;

	/// @brief Page-table TEXELS the painter rectangles covered last frame (`>= PainterRects`).
	std::uint64_t PainterTexels = 0;

	/// @brief Page-table entries a WHOLE-chain rebuild would have rewritten last frame (the denominator).
	///
	/// Published so a regression can compute the ratio it asserts on without knowing the registration's
	/// geometry: `PainterTexels / FullRebuildTexels` is the decoupling factor, and the W3-3 gate is
	/// `PainterTexels * 50 < FullRebuildTexels` for a frame that changed 8 pages of a 16K texture.
	std::uint64_t FullRebuildTexels = 0;

	/// @brief `VirtualTexture.PageTableRaster` passes recorded since the pool was created (VT-03).
	///
	/// The per-frame assertion is `PageTableRasterPasses` moving by AT MOST the number of live page tables:
	/// one GPU update pass writes every affected mip and every layer of a page table, so the count can never
	/// be `mips x tables`.
	std::uint64_t PageTableRasterPasses = 0;

	/// @brief Compute dispatches inside those passes (one per dirty mip, the GPU's per-mip storage view).
	std::uint64_t PageTableRasterDispatches = 0;

	/// @brief Frames the raster path could not run and the CPU rectangle copy took over (must stay `0`).
	std::uint64_t PageTableRasterFallbacks = 0;

	/// @brief RVT pages DEFERRED because the provider answered `Pending` (VT-10; never a lost request).
	std::uint64_t RvtPendingPages = 0;

	/// @brief RVT pages DEFERRED because the provider answered `Saturated` (VT-10).
	///
	/// A non-zero, non-decreasing value while the pool is in the DEFAULT (`bScenePostRvtBake == false`)
	/// single-feature mode is the signal that the RVT bake is scheduled before the scene it reads -- exactly
	/// the VT-10 defect, now observable instead of invisible.
	std::uint64_t RvtSaturatedPages = 0;

	/// @brief RVT pages RETIRED because the provider answered `Invalid` (VT-10; counted, never retried).
	std::uint64_t RvtInvalidPages = 0;

	/// @brief Resident RVT pages re-baked IN PLACE last frame (the third, separate budget channel).
	std::uint64_t RvtRepaintPages = 0;

	/// @brief Streaming pages admitted last frame (the SVT budget channel).
	std::uint64_t SvtPagesAdmitted = 0;

	/// @brief Page tables the frame graph imported last frame (VT-13: `O(1)` in shared-address-space mode).
	std::uint64_t PageTableImports = 0;

	/// @brief Pages of the shared virtual page-table address space currently handed out (VT-13).
	std::uint64_t SharedAddressSpacePages = 0;

	/// @brief Registrations admitted INTO the shared address space (VT-13; `0` when the mode is off).
	std::uint32_t SharedAddressSpaceAllocations = 0;

	/// @brief `false` when the quadtree allocator's own `IsConsistent()` audit failed at least once (VT-13).
	///
	/// A one-way latch: the audit runs once per registration and once per frame in a debug build, and a `false`
	/// here means the shared space is corrupt and the pool refuses every further shared allocation. It is never
	/// a silent state -- `MahoDiag` counts it and the log says so.
	bool bSharedAddressSpaceConsistent = true;

	// ── Wave 2C / W2C.4 observables (the compressed physical pool, M28) ────────────────────
	//
	// Appended after every earlier block for the same reason all of them were: an aggregate initializer (or
	// a consumer built against the older shape) still compiles.
	//
	// READ `CompressedPoolBytes` / `CompressedPoolBytesSaved` AS A BUDGET, NOT AS AN IMAGE FORMAT:
	// they are computed from each registration's resolved `LayerPhysicalFormat` (what each layer's pages
	// COST in their physical format), which is exactly the accounting the per-frame page budget and the
	// staging region are sized with. Whether the ATLAS IMAGE is really block compressed is a different
	// question, answered by `ResolvePhysicalPoolRhiFormat` / `FVirtualTextureConfig::ResolveLayerAtlasFormat`
	// and reported by `HardwareCompressedLayers` + `PhysicalAtlasBytes` below. The two agree whenever the
	// device can sample the declared format (the normal case on desktop); they differ on a device without
	// `textureCompressionBC`, where the budget is compressed and the image is RGBA8 -- and that difference is
	// published instead of being hidden.

	/// @brief Bytes the RESIDENT pages are charged at, in their configured physical formats.
	///
	/// `sum over resident pages of sum over layers of GetPhysicalFormatTileBytes(layer format)`. This is the
	/// number the pool's residency decision is made against and the one the 4x / 8x claim is about:
	/// a pool whose layers are `Bc1` / `Bc5` charges `9 248` / `18 496` bytes per resident page instead of
	/// `73 984`.
	std::uint64_t CompressedPoolBytes = 0;

	/// @brief What those same resident pages would cost as `136 x 136 RGBA8`, minus `CompressedPoolBytes`.
	///
	/// The headline W2C.4 statistic (**8x** for a BC1 layer, **4x** for BC5 / YCoCg-BC3). It is `0` for a
	/// pool whose layers are all `Rgba8`, which is the correct answer -- the number is measured from the
	/// per-layer formats, never hard-coded.
	std::uint64_t CompressedPoolBytesSaved = 0;

	/// @brief Resident pages charged to a compressed physical format (the `CompressedPoolBytes` population).
	std::uint32_t CompressedResidentPages = 0;

	/// @brief Atlas layers whose CONFIGURED physical format is block compressed.
	std::uint32_t CompressedPhysicalLayers = 0;

	/// @brief Atlas layers whose IMAGE really is a hardware block-compressed format (`0` on an RGBA8 pool).
	///
	/// The honest counterpart of `CompressedPhysicalLayers`: a compressed BUDGET with an RGBA8 image is the
	/// declared-but-not-bindable state (a device without `textureCompressionBC`, or the YCoCg-BC3 carrier
	/// W2C.3 does not add), and it must never be invisible.
	std::uint32_t HardwareCompressedLayers = 0;

	/// @brief `CompressedPoolBytes * 1000 / RgbaBaselineBytes` (`1000` == nothing compressed, `125` == 8x).
	std::uint32_t CompressedPoolPermille = 1000;

	/// @brief Block-compressed payloads that PASSED the block-level CPU validation and were admitted.
	///
	/// The CPU half of "a page is resident at block granularity": every compressed layer payload the loader
	/// accepts is checked against its physical format (`ValidatePhysicalFormatPayload`) before a byte of it
	/// is staged, so a truncated / foreign payload can never be sampled as if it were blocks.
	std::uint64_t CompressedPayloadsAdmitted = 0;

	/// @brief Block-compressed payloads REFUSED by that validation (a corrupt / mis-declared archive).
	std::uint64_t CompressedPayloadRejects = 0;

	/// @brief Tiles the loader ENCODED into a compressed atlas layer from an uncompressed cook.
	///
	/// The rollover counterpart of `BlockDecodedTiles`: a pool that declares a compressed physical format
	/// while an archive for that layer was cooked `Rgba8` is a cook/run disagreement, and the pool recovers
	/// by encoding ONCE at upload instead of dropping the page. `0` on a pool whose cooks all match.
	std::uint64_t BlockEncodedTiles = 0;
};

// ── The RVT bake transform (Wave 2 / W2-4, VT-09 / VT-R16) ─────────────────────────────────
//
// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureProducer.cpp:185-203`:
// a producer renders ONE page into `DestRect` of each layer's atlas, and it needs `UVRange` — the page's UV
// footprint EXPANDED by `UVBorder` — so the tile's 4 px protective ring is filled with real neighbouring
// data instead of a clamped copy. Every provider used to derive this itself (and a border bug is invisible
// until the seams show), so the engine now computes it once, for all providers, from the page address.

/// @brief Everything a multi-layer bake needs: the UV footprint (border included) and the destination rect.
///
/// Pure POD (`std::is_trivially_copyable_v`), so a provider can memcpy it into a constant block as-is.
struct FVTPageBakeTransform
{
	/// @brief The virtual page being produced.
	std::uint32_t PageX    = 0;
	std::uint32_t PageY    = 0;
	std::uint32_t MipLevel = 0;

	/// @brief How many atlas layers this page owns (`1..KVTMaxLayers`).
	std::uint32_t LayerCount = 1;

	/// @brief `PageSize + 2 * Border` (`136`): the block every provider must fill.
	std::uint32_t TileSizeWithBorder = KVTPhysicalTileSize;

	/// @brief The protective border width (`4`).
	std::uint32_t TileBorder = KVTPageBorder;

	/// @brief The page's UV footprint WITHOUT the border (`UVSize` == `1 / Divisor`).
	float UVSizeX = 1.0f;
	float UVSizeY = 1.0f;

	/// @brief `UVSize * (Border / PageSize)`: how far `UVRange` extends past the page on each axis.
	float UVBorderX = 0.0f;
	float UVBorderY = 0.0f;

	/// @brief `[UV - UVBorder, UV + UVSize + UVBorder]` — what the provider must rasterise.
	float UVRangeMinX = 0.0f;
	float UVRangeMinY = 0.0f;
	float UVRangeMaxX = 1.0f;
	float UVRangeMaxY = 1.0f;

	/// @brief Top-left texel of the destination block in EACH layer's atlas.
	///
	/// One entry per layer (only `[0, LayerCount)` is meaningful). Today every layer's atlas has the same
	/// tile grid, so the four entries are equal — publishing them per layer is what lets a future
	/// per-layer physical pool offset a layer without changing this ABI.
	std::int32_t DestRectX[KVTMaxLayers] = { 0, 0, 0, 0 };
	std::int32_t DestRectY[KVTMaxLayers] = { 0, 0, 0, 0 };

	/// @brief Edge of the destination block (`TileSizeWithBorder`; kept as its own word for clarity).
	std::uint32_t DestRectSize = KVTPhysicalTileSize;
};

static_assert(std::is_trivially_copyable_v<FVTPageBakeTransform>,
	"a bake transform is memcpy'd into a push-constant block: it must stay a POD");
static_assert(sizeof(FVTPageBakeTransform) == 92u,
	"the bake transform's layout is part of the provider ABI (6 u32 + 8 floats + 2 x KVTMaxLayers rects "
	"+ DestRectSize)");

/// @brief Computes the transform of one virtual page (UE `RuntimeVirtualTextureProducer.cpp:185-203`).
///
/// `DivisorX = PageCountX >> MipLevel` (the number of pages across at that mip),
/// `UV = (PageX / DivisorX, PageY / DivisorY)`, `UVSize = (1 / DivisorX, 1 / DivisorY)`,
/// `UVBorder = UVSize * (Border / PageSize)`, `UVRange = [UV - UVBorder, UV + UVSize + UVBorder]`,
/// `DestRect = (SlotIndex % TilesX, SlotIndex / TilesX) * TileSizeWithBorder`.
///
/// The `>= 1` clamps are the non-square / deepest-mip guard: a `16 384 x 4 096` texture's coarse mips have
/// fewer pages on one axis than `>> MipLevel` would suggest, and a divisor of `0` would produce an infinite
/// UV range (the exact class of bug VT-R16 exists to remove).
/// @param SlotIndex Physical tile (page) index inside the pool; it decides `DestRect`.
[[nodiscard]] inline FVTPageBakeTransform VTComputePageBakeTransform(std::uint32_t PageX,
	std::uint32_t PageY, std::uint32_t MipLevel, std::uint32_t PageCountX, std::uint32_t PageCountY,
	std::uint32_t PhysicalTilesX, std::uint32_t SlotIndex, std::uint32_t LayerCount,
	std::uint32_t TileSizeWithBorder = KVTPhysicalTileSize,
	std::uint32_t TileBorder = KVTPageBorder) noexcept
{
	FVTPageBakeTransform Transform;
	Transform.PageX    = PageX;
	Transform.PageY    = PageY;
	Transform.MipLevel = MipLevel;
	Transform.LayerCount = (std::max)(1u, (std::min)(LayerCount, KVTMaxLayers));
	Transform.TileSizeWithBorder = TileSizeWithBorder;
	Transform.TileBorder         = TileBorder;
	Transform.DestRectSize       = TileSizeWithBorder;

	const std::uint32_t Shift = (MipLevel > 31u) ? 31u : MipLevel;
	const std::uint32_t DivisorX = (std::max)(1u, PageCountX >> Shift);
	const std::uint32_t DivisorY = (std::max)(1u, PageCountY >> Shift);

	const float DivisorXFloat = static_cast<float>(DivisorX);
	const float DivisorYFloat = static_cast<float>(DivisorY);
	const float PageXFloat    = static_cast<float>(PageX);
	const float PageYFloat    = static_cast<float>(PageY);

	Transform.UVSizeX = 1.0f / DivisorXFloat;
	Transform.UVSizeY = 1.0f / DivisorYFloat;
	// UE's `UVBorder = UVSize * (TileBorderSize / TileSize)` where `TileSize` is the CONTENT size
	// (`TileSizeWithBorder - 2 * TileBorder` == 128), not the bordered one.
	const float BorderFraction = (TileSizeWithBorder > 2u * TileBorder)
		? (static_cast<float>(TileBorder) / static_cast<float>(TileSizeWithBorder - 2u * TileBorder))
		: 0.0f;
	Transform.UVBorderX = Transform.UVSizeX * BorderFraction;
	Transform.UVBorderY = Transform.UVSizeY * BorderFraction;

	const float UVX = PageXFloat / DivisorXFloat;
	const float UVY = PageYFloat / DivisorYFloat;
	Transform.UVRangeMinX = UVX - Transform.UVBorderX;
	Transform.UVRangeMinY = UVY - Transform.UVBorderY;
	Transform.UVRangeMaxX = UVX + Transform.UVSizeX + Transform.UVBorderX;
	Transform.UVRangeMaxY = UVY + Transform.UVSizeY + Transform.UVBorderY;

	const std::uint32_t TilesX = (std::max)(1u, PhysicalTilesX);
	const std::uint32_t DestX  = (SlotIndex % TilesX) * TileSizeWithBorder;
	const std::uint32_t DestY  = (SlotIndex / TilesX) * TileSizeWithBorder;
	for (std::uint32_t Layer = 0; Layer < KVTMaxLayers; ++Layer)
	{
		Transform.DestRectX[Layer] = static_cast<std::int32_t>(DestX);
		Transform.DestRectY[Layer] = static_cast<std::int32_t>(DestY);
	}
	return Transform;
}

// ── The RVT bake callback ──────────────────────────────────────────────────────────────────

// ── The RVT bake provider's readiness state machine (Wave 3 / W3-3, VT-10) ─────────────────

/// @brief What an RVT provider can answer when the pool asks it whether it can produce a page RIGHT NOW.
///
/// Ported from UE 5.6 `VirtualTextureProducer.h`'s `EVTRequestPageStatus` as used by
/// `RuntimeVirtualTextureProducer.cpp:273-289`, where `RequestPageData` returns `Saturated` while the RVT
/// finalizer is not ready -- "the RVT can't render at this time (because we require the GPU Scene to be up to
/// date)". The four states mean genuinely different things and the pool reacts differently to each:
///
///   - `Available`: produce the page this frame (the only state that consumes budget).
///   - `Pending`:   the data this page needs is still in flight (an asynchronous read, a streamed height
///                  field, a producer-side encode). The page goes BACK on the persistent queue and is retried
///                  next frame; no budget is consumed, no physical tile is allocated, and NOTHING is dropped.
///   - `Saturated`: the producer cannot work at all right now (the scene is not up to date, the producer is
///                  outside its render window, a first frame, a PIE transition). Same treatment as `Pending`,
///                  but it is reported separately because "saturated" is the signal that the pool's RVT bake
///                  phase is mis-scheduled rather than merely early -- which is exactly what the post-scene
///                  feature hook (`FVirtualTextureConfig::bScenePostRvtBake`) exists to fix.
///   - `Invalid`:   the producer will never produce this page (a layer it does not implement, a page outside
///                  its coverage, a provider that was torn down without unregistering). The request is retired
///                  and COUNTED, because retrying it forever would be a silent budget sink.
enum class EVTBakeProviderStatusType : std::uint8_t
{
	Available = 0,
	Pending   = 1,
	Saturated = 2,
	Invalid   = 3,
};

/// @brief Stable textual name (`"Available"` / `"Pending"` / `"Saturated"` / `"Invalid"`).
[[nodiscard]] constexpr const char* ToString(EVTBakeProviderStatusType Type) noexcept
{
	switch (Type)
	{
	case EVTBakeProviderStatusType::Available: return "Available";
	case EVTBakeProviderStatusType::Pending:   return "Pending";
	case EVTBakeProviderStatusType::Saturated: return "Saturated";
	case EVTBakeProviderStatusType::Invalid:   return "Invalid";
	}
	return "Unknown";
}

/// @brief What an RVT source implements so the pool can produce a physical page on demand.
///
/// This is the ENTIRE coupling between a virtual-texture consumer (a terrain plugin, a material graph, a
/// procedural splat baker) and this engine: implement the one callback, register a `RuntimeBake`
/// descriptor, and every page the renderer asks for is produced by YOUR compute / draw code into the
/// pool's own atlas. Nothing else about your data model crosses the boundary.
///
/// Contract:
///   - the `List` is already inside the frame that needs the page, and the atlas has ALREADY been
///     transitioned to `ERHITextureState::StorageWrite` (`VK_IMAGE_LAYOUT_GENERAL`), so
///     `BindStorageTexture(0, PhysicalAtlas)` + a dispatch is all a compute bake needs;
///   - write EXACTLY the `TileSizeWithBorder x TileSizeWithBorder` block at `DstOffset`, border included
///     (replicate the page's edge texels into the 4 px border, or the seams will show);
///   - `PageX / PageY / MipLevel` identify which virtual page this is: a terrain baker uses them to
///     derive the world-space footprint of the tile it is producing;
///   - the callback runs on a recording worker thread and must not block.
class IVirtualTextureBakeProvider
{
public:
	virtual ~IVirtualTextureBakeProvider() = default;

	/// @brief Produces ONE physical page of an RVT into the pool's atlas.
	/// @param List             The frame's command list (recording; outside any render pass).
	/// @param PhysicalAtlas    Layer 0 of the pool's atlas, in `ERHITextureState::StorageWrite`.
	/// @param DstOffset        Top-left texel of the destination tile inside that atlas.
	/// @param TileSizeWithBorder `KVTPhysicalTileSize` (136): the block the callback must fill.
	/// @param PageX / PageY / MipLevel The virtual page being produced.
	virtual void OnBakeVirtualPage(IRHICommandList& List, FRHITextureHandle PhysicalAtlas,
		const FRHIOffset3D& DstOffset, std::uint32_t TileSizeWithBorder, std::uint32_t PageX,
		std::uint32_t PageY, std::uint32_t MipLevel) = 0;

	/// @brief Produces ONE physical page of ONE layer of an RVT (Wave 2 / W2-4, VT-09).
	///
	/// This is the multi-layer entry. The pool calls it ONCE PER LAYER, and it is the ONLY bake entry the
	/// pool calls — a provider that overrides it fully controls all four layers. The DEFAULT
	/// implementation forwards `LayerIndex == 0` to the original `OnBakeVirtualPage`, so every pre-existing
	/// single-layer baker (the terrain plugin, the demo, a test's lambda) keeps working with no source
	/// change; a provider that ignores the new layers simply leaves them at their initialised content,
	/// which is the honest behaviour (the old code copied the albedo bytes into every layer, which is the
	/// VT-09 bug this signature exists to remove).
	///
	/// @param List             The frame's command list (recording; outside any render pass).
	/// @param PhysicalAtlas    THIS layer's atlas, in `ERHITextureState::StorageWrite`.
	/// @param LayerIndex       Which atlas layer to produce (`0..LayerCount-1`).
	/// @param Transform        The page's UV footprint (border included) and its `DestRect` — the engine
	///                         computed it (`VTComputePageBakeTransform`), so every provider derives the
	///                         same footprint and the same 4 px ring.
	virtual void OnBakeVirtualPageLayer(IRHICommandList& List, FRHITextureHandle PhysicalAtlas,
		std::uint32_t LayerIndex, const FVTPageBakeTransform& Transform)
	{
		if (LayerIndex != 0u || !PhysicalAtlas.IsValid())
		{
			// A single-layer provider has nothing to say about layers 1..3: leaving them alone is correct
			// (their atlases keep whatever the pool initialised), and it is strictly better than copying
			// the albedo bytes into them, which is what the pre-W2-4 code did (VT-09).
			return;
		}
		const FRHIOffset3D DstOffset{ Transform.DestRectX[0], Transform.DestRectY[0], 0 };
		OnBakeVirtualPage(List, PhysicalAtlas, DstOffset, Transform.TileSizeWithBorder, Transform.PageX,
			Transform.PageY, Transform.MipLevel);
	}

	/// @brief Can this provider produce pages RIGHT NOW? (Wave 3 / W3-3, VT-10)
	///
	/// Ported from `RuntimeVirtualTextureProducer.cpp:273-289`: UE asks its finalizer `IsReady()` and answers
	/// `Saturated` when the answer is no, because an RVT that needs the current GPU Scene cannot be rendered
	/// before the scene exists. Maho asks the same question one frame earlier, before it allocates a physical
	/// tile, because a `Saturated` page must NOT consume a slot or a page-table entry -- it must simply wait.
	///
	/// The DEFAULT returns `Available`, which is the correct answer for every existing provider (a procedural
	/// baker, the terrain splat baker, a test lambda) and keeps this addition source-compatible: a provider
	/// that has nothing to say about readiness never has to override anything.
	///
	/// Contract: this is called at most ONCE PER FRAME PER CANDIDATE PAGE from the frame thread (`Setup`), it
	/// must be cheap and non-blocking, and it must not touch the GPU. Returning a non-`Available` state can
	/// never lose a request -- the page is re-queued, and the pool counts it
	/// (`FVirtualTextureStats::RvtPendingPages` / `RvtSaturatedPages` / `RvtInvalidPages`).
	/// @param PageX / PageY / MipLevel The virtual page the pool is about to ask for.
	[[nodiscard]] virtual EVTBakeProviderStatusType GetStatus(std::uint32_t PageX, std::uint32_t PageY,
		std::uint32_t MipLevel) const noexcept
	{
		(void)PageX;
		(void)PageY;
		(void)MipLevel;
		return EVTBakeProviderStatusType::Available;
	}
};

// ── The service ───────────────────────────────────────────────────────────────────────────

/// @brief The unified SVT + RVT virtual-texture engine (implemented by `VirtualTexture.dll`).
///
/// Threading / lifetime contract:
///   - `Initialize` / `Shutdown` / `RegisterVirtualTexture` / `UnregisterVirtualTexture` are FRAME-THREAD
///     calls made at a frame boundary (they create and destroy GPU objects);
///   - `RequestPage` and `MarkRegionDirty` are thin, lock-free enqueues that may be called from any
///     thread (a streaming manager, a gameplay system, an editor brush);
///   - the frame pump (`VirtualTexture.Update`, an `IRenderFeature` at `ERenderFeatureStage::Setup`)
///     inserts itself into the render graph, so the plugin needs no `Tick` of its own.
class IVirtualTextureService
{
public:
	virtual ~IVirtualTextureService() = default;

	/// @brief Creates the physical atlas(es), the ring buffers and the page-table machinery.
	/// @param Config Clamped pool configuration (see `FVirtualTextureConfig`).
	/// @return `false` when the RHI / renderer is absent, already initialized, or a GPU object failed.
	virtual bool Initialize(const FVirtualTextureConfig& Config) = 0;

	/// @brief Releases every GPU object and every registration (idempotent).
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief Registers one virtual texture and its page table.
	///
	/// The page table is created here and the **root page** (the coarsest mip, `Mip == MipCount - 1`) is
	/// queued for immediate upload, so the very first frame that renders this texture already has a
	/// legitimate coarse colour to fall back to — a virtual texture never shows an uninitialised hole.
	/// @return A live id, or `KInvalidVirtualTextureId` for a bad descriptor (non-multiple-of-page size,
	///         missing / unreadable `.mvtex`, a mismatched mip chain, a full registration table, ...).
	virtual FVirtualTextureId RegisterVirtualTexture(const FVirtualTextureDesc& Desc) = 0;

	/// @brief Forgets a virtual texture and frees every physical tile it held.
	/// @return `false` for an unknown / already released id.
	virtual bool UnregisterVirtualTexture(FVirtualTextureId Vt) = 0;

	/// @brief Explicitly requests one page (a CPU-side hint / a pre-warm / a manual push).
	///
	/// The GPU feedback ring is the normal path; this is the escape hatch a streaming manager or a
	/// tool uses to warm a page the shader has not looked at yet. Requests are coalesced with the GPU ones
	/// and obey the same per-frame budget.
	virtual void RequestPage(FVirtualTextureId Vt, std::uint32_t PageX, std::uint32_t PageY,
		std::uint32_t MipLevel) = 0;

	/// @brief Marks an inclusive rectangle of RVT pages at one mip as dirty, forcing a re-bake.
	///
	/// The RVT contract for "the splat map / the terrain layer edit / the weather mask changed": only the
	/// pages a brush actually touched are re-produced. A dirty page that is not resident is simply
	/// re-queued, so the call is always safe.
	virtual void MarkRegionDirty(FVirtualTextureId Vt, std::uint32_t MinPageX, std::uint32_t MinPageY,
		std::uint32_t MaxPageX, std::uint32_t MaxPageY, std::uint32_t MipLevel) = 0;

	/// @brief The physical atlas of one layer (`Layer` in `[0, LayerCount)`), or an invalid handle.
	[[nodiscard]] virtual FRHITextureHandle GetPhysicalAtlasTexture(std::uint32_t Layer = 0) const
		noexcept = 0;

	/// @brief The multi-mip page table of one virtual texture (invalid when unregistered).
	///
	/// **Format depends on the pool's layer count** (Wave 2 / W2-4, VT-07):
	///   - `LayerCount == 1`: `R32_UInt`, mip `m` has one texel per page of mip `m`, each entry packing
	///     `PhysTileX | PhysTileY << 12 | ResidentMip << 24 | Valid << 31` — the frozen legacy layout every
	///     existing consumer and regression samples.
	///   - `LayerCount > 1`: `R32G32_UInt`, the same geometry, each 32-bit component carrying TWO 15-bit
	///     UE-style entries (`vLevel | pPageX << 4 | pPageY << 9 | Valid << 14`): `r` = layers 0/1,
	///     `g` = layers 2/3. `VTSampleVirtualTextureLayer` decodes it; `VTPackUEPageEntry` is the CPU half.
	///
	/// Either way a page that is not resident carries its nearest resident ancestor's entry, so a shader
	/// can always trust `Valid` and never needs a fallback branch.
	[[nodiscard]] virtual FRHITextureHandle GetPageTableTexture(FVirtualTextureId Vt) const noexcept = 0;

	/// @brief The `GpuToCpu`-style feedback ring of one ring slot (`KVTMaxFeedbackRequests + 1` words).
	///
	/// Word 0 is the request count (`atomicAdd`), words `1..N` are packed requests:
	/// `PageX | PageY << 10 | MipLevel << 20 | VtToken << 24` (see the bit-budget constants above).
	/// Bind it as a Set 0 storage buffer and let the sampling snippet append to it; the plugin reads and
	/// clears it at the next frame boundary with a mapped invalidate and a mapped memcpy, i.e. with zero
	/// staging and zero `WaitIdle`.
	///
	/// A count above `KVTMaxFeedbackRequests` IS the overflow report: the snippet keeps counting past the
	/// capacity (it only skips the *write*), so `Count - Capacity` is the exact number of requests the
	/// hardware had to drop this frame, and the plugin surfaces it as `FeedbackOverflow`.
	[[nodiscard]] virtual FRHIBufferHandle GetFeedbackBuffer(std::size_t Slot) const noexcept = 0;

	/// @brief Snapshot of the pool counters (cheap; a copy of a plain struct).
	[[nodiscard]] virtual FVirtualTextureStats GetStats() const noexcept = 0;

	/// @brief The CLAMPED configuration the pool was initialized with.
	[[nodiscard]] virtual FVirtualTextureConfig GetConfig() const noexcept = 0;

	// ── Wave 0 additions (appended at the END: no vtable slot is moved) ────────────────────

	/// @brief The 8-bit feedback token a shader passes as `VtToken` to the sampling snippet (VT-04).
	///
	/// `(Generation << 3) | VtSlotIndex`, where the slot is the registration slot in `[0,
	/// KVTMaxVirtualTextures)` and the generation is a per-slot counter in `[1, KVTFeedbackMaxGenerations)`
	/// that is bumped at every (re)registration and SKIPS `0` (`0` is the "unversioned" escape hatch a
	/// legacy caller produces by passing a raw `FVirtualTextureId::Id`).
	///
	/// Why a token and not the id: the id is a 32-bit handle that is never reused, so it cannot be packed
	/// into 8 bits; the token is stable for the process lifetime, so the 256th registration no longer
	/// invalidates every in-flight feedback word. A word whose generation does not match the slot's live
	/// generation is DISCARDED and counted as `StaleFeedback` instead of silently requesting the wrong
	/// texture.
	/// @return The token, or `0` when `Vt` is not a live registration.
	[[nodiscard]] virtual std::uint32_t GetFeedbackToken(FVirtualTextureId Vt) const noexcept = 0;

	/// @brief Attaches the HOST's single `FTaskSystem` so `.mvtex` tile reads leave the frame thread (VT-02).
	///
	/// Optional, and the default is a no-op: a host that never calls this keeps the previous behaviour --
	/// the pool reads its tiles during `Setup` (a frame PREPARATION phase, before any pass is recorded)
	/// instead of inside an RDG execute callback, which is already the P0 fix. With a task system attached
	/// the reads for the NEXT frame's candidate pages run on its worker threads while this frame records,
	/// so the steady state issues no synchronous IO at all.
	///
	/// Contract: never a private thread pool. `Tasks` must outlive the attachment (or be detached with
	/// `SetTaskSystem(nullptr)` before it dies); the pool only ever calls `AddTask`.
	virtual void SetTaskSystem(FTaskSystem* Tasks) noexcept { (void)Tasks; }

	// ── Wave 2 additions (appended at the END: no vtable slot is moved) ───────────────────

	/// @brief Pins / unpins one virtual page so it is never chosen as an eviction victim (VT-07).
	///
	/// The page pool's LRU is a `FBinaryHeapPageAllocator`: `LockPage` removes a page from the eviction
	/// heap and `UnlockPage` re-inserts it with the CURRENT frame (so it is not evicted the very next frame
	/// either). Root pages are pinned by the pool itself and cannot be unlocked — this is for the pages a
	/// consumer knows it needs: a UI surface, an always-on ground layer, the area under the player.
	///
	/// @return `true` when the page exists and its latch state changed; `false` for an unknown texture, a
	///         page that is not resident (there is nothing to pin yet), or a redundant call. A refusal is
	///         counted (`MahoDiagAdd(...LostPages)`), never silent.
	virtual bool SetPageLocked(FVirtualTextureId Vt, std::uint32_t PageX, std::uint32_t PageY,
		std::uint32_t MipLevel, bool bLocked)
	{
		(void)Vt;
		(void)PageX;
		(void)PageY;
		(void)MipLevel;
		(void)bLocked;
		return false;
	}

	// ── Wave 3 additions (appended at the END: no vtable slot is moved) ───────────────────

	/// @brief The page offset of one registration's block inside the SHARED page-table address space (VT-13).
	///
	/// Only meaningful when `FVirtualTextureConfig::bSharedPageTableAddressSpace` is set. In that mode
	/// `GetPageTableTexture(Vt)` returns ONE consolidated page table shared by every registration, and this
	/// offset says where this registration's own mip-0 pages start inside it; at mip `m` the offset is
	/// `(OffsetX >> m, OffsetY >> m)`, which the allocator's alignment rule makes an exact integer shift.
	///
	/// A consumer that samples a region-addressed page table calls `VTSampleVirtualTextureRegion` with this
	/// offset. In the DEFAULT (one texture per registration) mode there is nothing to add: the default
	/// implementation reports `false` and every existing consumer keeps calling `VTSampleVirtualTexture`.
	/// @return `true` when `Vt` is a live registration in shared mode (the offsets are then written).
	virtual bool GetPageTableRegionOffset(FVirtualTextureId Vt, std::uint32_t& OutOffsetX,
		std::uint32_t& OutOffsetY) const noexcept
	{
		(void)Vt;
		OutOffsetX = 0u;
		OutOffsetY = 0u;
		return false;
	}

	// ── M7 Phase 1 addition (appended at the END: no vtable slot is moved) ────────────────

	/// @brief Marks every RVT page intersecting the normalised UV rectangle `[MinU, MaxU] x [MinV, MaxV]`
	///        dirty across all mip levels (`0 .. MipCount - 1`), so both close and distant views re-bake.
	///
	/// Pure convenience / mechanism bridge over `MarkRegionDirty`: thread-safe (same RCU snapshot +
	/// `RequestLock`), clamps UV into `[0, 1]`, and returns the total number of `(page, mip)` dirty
	/// requests enqueued (`0` for an invalid / StreamingFile / empty rect).
	///
	/// @note WHY ALL MIPS. A terrain edit is authored in world space, but a distant view samples a COARSE
	///       mip: invalidating only mip 0 leaves the mountain range a refactor away unchanged on screen, and
	///       the RVT's whole promise ("only the touched pages re-bake") still holds because each mip has
	///       only `4x4`, `2x2`, `1x1`, ... pages to touch.
	/// @note The DEFAULT implementation is a no-op returning `0`, so a provider that has no bake path (a
	///       streaming-only pool, a test double) stays source-compatible and never has to override it.
	virtual std::uint32_t MarkUvRectDirty(FVirtualTextureId Vt, float MinU, float MinV,
		float MaxU, float MaxV)
	{
		(void)Vt;
		(void)MinU;
		(void)MinV;
		(void)MaxU;
		(void)MaxV;
		return 0u;
	}

	// ── Wave 2C / W2C.4 addition (appended at the END: no vtable slot is moved) ──────────

	/// @brief The PHYSICAL format one atlas layer currently resides in (M28).
	///
	/// `GetPhysicalAtlasTexture(Layer)` returns the image; this returns what its pages COST and how a
	/// consumer must sample it:
	///   - `Rgba8`     -- an `R8G8B8A8_UNorm` atlas. Every consumer's `sampler2D` works unchanged.
	///   - `Bc1` / `Bc5` / `YCoCgBc3` -- a block-compressed atlas (`9 248` / `18 496` bytes per page). A
	///     consumer that hard-codes an RGBA8 fetch would read garbage, which is why this is published
	///     rather than inferred: the shader picks the sampler (and the `VTUnpackNormalBC5` /
	///     `VTUnpackYCoCg` decoder) from it.
	///
	/// The default implementation answers `Rgba8`, i.e. "the historical pool", so a host that never
	/// configures `FVirtualTextureConfig::LayerPhysicalFormat` -- or a service implementation that predates
	/// W2C.4 -- stays source- and behaviour-compatible. The answer follows
	/// `ResolvePhysicalPoolRhiFormat` over that layer's DECLARED format: it is the compressed format only
	/// when a layer declared one AND the device reports `bTextureCompressionBC`, and `Rgba8` otherwise --
	/// which `FVirtualTextureStats::HardwareCompressedLayers` reports for the whole pool.
	/// @param Layer `[0, LayerCount)`.
	[[nodiscard]] virtual EVirtualTexturePhysicalFormatType GetLayerPhysicalFormat(
		std::uint32_t Layer) const noexcept
	{
		(void)Layer;
		return EVirtualTexturePhysicalFormatType::Rgba8;
	}
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `VirtualTexture.dll` is not installed).
[[nodiscard]] inline IVirtualTextureService* GetVirtualTexture() noexcept
{
	return GetService<IVirtualTextureService>();
}

// ── The standard GLSL sampling snippet ────────────────────────────────────────────────────
//
/// Drop this into a compute (or fragment) shader AFTER declaring the two resources it reads:
///
/// @code
/// layout(set = 0, binding = 4)  uniform usampler2D uPageTable;      // GetPageTableTexture(Vt)
/// layout(set = 0, binding = 5)  uniform sampler2D  uPhysicalAtlas;  // GetPhysicalAtlasTexture(0)
/// @endcode
///
/// Its OWN `VTFeedbackRing` SSBO is GENERATED from `Private/Shaders/Blocks/VTFeedbackRing.block`
/// (`layout(std430, set = 0, binding = 12) buffer VTFeedbackRing { uint uFeedback[]; };`), so the snippet
/// carries ONE marker where that hand-written declaration used to sit and a consumer assembles the text
/// instead of appending it raw -- a raw marker would reach `glslang` as a comment where the ring is
/// required:
///
/// @code
///   Source += Maho::SpliceVTSampleBlocks(Maho::KVirtualTextureSampleGlsl);
/// @endcode
///
/// The ring is bound at Set 0 storage slot 0 (`KVTFeedbackRingSlot`, `binding == KStorageBufferBindingBase`),
/// which is the slot `StorageBufferBindingCount = 1` + `BindStorageBuffer(0, ...)` fills.
///
/// Then call one of the three sampling entries. All three perform the ENTIRE standard dance:
///   1. `texelFetch` the page table at `(mip, page)` — an integer fetch, so no sampler state can
///      interfere and no filtering can blur a page-table entry into nonsense;
///   2. decode `PhysTileX / PhysTileY / ResidentMip / Valid`;
///   3. when the resident mip is COARSER than the requested one (the page has not arrived yet), the entry
///      already names the nearest resident ancestor, so the function recomputes the position inside that
///      coarser tile and samples real (blurry) data — NEVER black, never a hole;
///   4. convert the virtual position into a physical UV inside the `136 x 136` tile, offset by the
///      4 px border so bilinear filtering never bleeds across a seam;
///   5. record a request for the page the shader actually wanted into `uFeedback`.
///
/// **Which entry to call (Wave 0 / VT-01).** A miss-heavy 1080p frame used to issue ~2 000 000
/// `atomicAdd`s against ONE word — one cacheline, serialized across every VT-sampling thread — and the
/// 256-entry ring then dropped most of the results. The two `Jittered` / `VirtualTile` entries port the UE
/// 5.6 fix (`VirtualTextureCommon.ush:61-78` + `VirtualTextureFeedbackResource.cpp:1112-1126`): only 1
/// sample out of every 16x16 tile writes, rotated every frame by a bit-reversed Morton sequence
/// (`VTComputeFeedbackJitterOffset`), so the atomic count drops by 256x and the ring sees one request per
/// unique page instead of one per pixel:
///   - `VTSampleVirtualTextureJittered(UV, Mip, Token, Capacity, SvPosition, JitterOffset)` — the
///     RECOMMENDED entry. `SvPosition` is `gl_FragCoord.xy` in a fragment stage or
///     `vec2(gl_GlobalInvocationID.xy)` in a compute streamer; `JitterOffset` is the per-frame value from
///     `VTComputeFeedbackJitterOffset(Frame)`. This is the faithful 1/256 decimation.
///   - `VTSampleVirtualTextureVirtualTile(UV, Mip, Token, Capacity, JitterOffset)` — the same decimation
///     for a kernel with no screen position, applied in the REQUESTED mip's virtual-texel space (1:1 with
///     the invocation grid whenever the requested mip is the correct one; a page is 128 texels, so all 256
///     survivors of a 16x16 texel block belong to the SAME page and write the same request).
///   - `VTSampleVirtualTexture(UV, Mip, VtId, Capacity)` — the ORIGINAL exact entry: one request per
///     missing-page sample, no decimation. Kept because a tiny probe / single-pixel unit test whose sample
///     grid is sparser than 1:1 (or a caller that wants the old byte-for-byte behaviour) must not have its
///     requests decimated away. A shipped material should not call it.
#include "Shaders/KVirtualTextureSampleGlsl.glsl.h"

// ── The page-table update kernel (Wave 3 / W3-3, VT-03 深化 / VT-R11) ────────────────────────
//
// The GPU half of the painter algorithm. It is the direct equivalent of UE 5.6
// `Engine/Shaders/Private/PageTableUpdate.usf:21-110`:
//
//   * `PageTableUpdateVS` computes, per update, `vSize = 1u << vLogSize`, `CornerOffset =
//     (VertexID & 1, (VertexID >> 1) & 1)` and `vCorner = vPage + vSize * CornerOffset`, then packs
//     `Page = vLevel | pPageX << 4 | pPageY << (4 + PageCoordinateBitCount)`. Here one COMPUTE invocation
//     owns one update rectangle and fills it with two nested loops, which is the same projection with the
//     rasterizer removed -- and it is what makes the write ORDER irrelevant, because the rectangle list this
//     kernel consumes is DISJOINT by construction (see `VirtualTexturePageMap.h`).
//   * `PageTableUpdatePS_1/2/4` splat one entry into the layer's channel and let the pipeline's
//     `colorWriteMask` (CW_RED / CW_GREEN / CW_BLUE / CW_ALPHA) select which layer of a `uint4` page table
//     gets written. Maho's page-table texel already carries ALL layers: `TableWords == 1` is the legacy
//     `R32_UInt` layout and `TableWords == 2` the two-word one (two 15-bit UE entries per word, four layers
//     per texel), so "write one layer" is expressed by the ENTRY ITSELF -- `VTPackUEPageEntry` already put
//     every layer's 15 bits where they belong, and the kernel writes the whole texel in one `imageStore`.
//     That is strictly stronger than a per-layer write mask: the four layers can never disagree.
//
// Two SPIR-V variants are compiled from this ONE source by prefixing `#define KVT_TABLE_WORDS 1` or `2`, the
// exact analogue of UE instantiating `TPageTableUpdatePS<PF_R32_UINT>` vs `<PF_R32G32_UINT>`.
//
// Bindings (Set 0, the engine's fixed slot layout): binding 12 = the update-list SSBO, binding 20 = the page
// table's storage image for the mip being written (`BindStorageTextureMip`, `KStorageImageBindingBase + 0`).
//
// Both DESCRIPTOR-BACKED parts of that table are GENERATED now:
//   - the update-list SSBO      -> `Private/Shaders/Blocks/VTUpdateList.block`
//   - the push-constant range   -> `Private/Shaders/Blocks/VTPageTableRasterPush.block`
// `SpliceVTPageTableRasterBlocks` (right below) puts the two generated declarations back at the
// `//@MAHO_UBO_BLOCK@` markers the `.glsl` keeps where its hand-written declarations used to sit, and
// the CPU reads the SAME numbers: `KVTPageTableRasterUpdateListSlot` for `BindStorageBuffer` and
// `KVTRasterPushBlockBytes` for `PushConstantBytes` / the payload size.
//
// `VTFeedbackRing.block` is the THIRD generated block of this plugin and the first one that belongs to the
// sampling SNIPPET above rather than to a kernel here: its marker is spliced by `SpliceVTSampleBlocks`
// (further down), which is what every consumer of the snippet must call. Its constants are the CPU half
// of the ring the streaming probe already binds -- `KVTFeedbackRingBinding` (12) / `KVTFeedbackRingSlot`
// (0) / `KVTFeedbackRingBlockBytes` (0) -- instead of a third hand-written copy of the number 12.
//
// The generated headers are reached by a quoted include from the BUILD tree
// (`<build>/Plugins/VirtualTexture/GeneratedUboLayout`), the directory
// `maho_generate_ubo_layout(TARGET VirtualTexture ...)` adds PRIVATE and exports through
// `VirtualTexture.Interfaces` -- which is what lets `MahoSandbox` / `RHIDemo` include THIS header
// unchanged. They `#include` nothing themselves, so they are expanded here, inside `namespace Maho`.
#include "VTFeedbackRing.generated.h"
#include "VTPageTableRasterPush.generated.h"
#include "VTUpdateList.generated.h"
#include "Shaders/KVTPageTableRasterGlsl.glsl.h"

/// @brief `KVTPageTableRasterGlsl` viewed as a sized string, so the C2026 budget is a COMPILE-time proof.
///
/// `sizeof` of a `const char*` is the pointer width, not the literal's length -- wrapping the literal in a
/// `std::string_view` (whose constexpr constructor runs `char_traits::length`) is what actually measures the
/// text, and a future edit that pushes the kernel past MSVC's 16 380-character single-literal cap (the reason
/// the sampling snippet is already split into adjacent literals) fails the build instead of a co-worker's.
inline constexpr std::string_view KVTPageTableRasterGlslView{ KVTPageTableRasterGlsl };

static_assert(KVTPageTableRasterGlslView.size() < 12000u,
	"the page-table raster kernel must stay under 12000 characters (MSVC C2026 headroom, project red line)");

// ── The page-table raster push constants: the CPU mirror of `VTPageTableRasterPush.block` ────────

/// @brief `VTPageTableRasterPush`'s four words, as the CPU fills and uploads them.
///
/// `KVTRasterPushBlockBytes` -- generated from the `.block` by the SAME std430 pass that wrote the GLSL
/// `layout(offset = N)`s -- is what `Desc.PushConstantBytes` declares and what
/// `IRHICommandList::PushComputeConstants` uploads, so a fifth word added to the block cannot leave the
/// pipeline one word short. Every offset is `static_assert`ed against the generated value, which turns a
/// reordering of the `.block` into a BUILD failure rather than a kernel reading `OriginX` out of
/// `NumUpdates`.
struct FVTPageTableRasterPushConstants
{
	std::uint32_t FirstUpdate = 0u; ///< the first update rectangle of this dispatch's window
	std::uint32_t NumUpdates  = 0u; ///< how many rectangles the window holds
	std::uint32_t OriginX     = 0u; ///< the registration's block origin (shared page-table mode; 0 otherwise)
	std::uint32_t OriginY     = 0u;
};

static_assert(sizeof(FVTPageTableRasterPushConstants) == KVTRasterPushBlockBytes,
	"FVTPageTableRasterPushConstants must be EXACTLY the generated push-constant range: "
	"Private/Shaders/Blocks/VTPageTableRasterPush.block is the single source of truth for its field list, "
	"order and byte size");
static_assert(offsetof(FVTPageTableRasterPushConstants, FirstUpdate) == KVTRasterPushOffset_FirstUpdate,
	"FirstUpdate: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FVTPageTableRasterPushConstants, NumUpdates) == KVTRasterPushOffset_NumUpdates,
	"NumUpdates: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FVTPageTableRasterPushConstants, OriginX) == KVTRasterPushOffset_OriginX,
	"OriginX: the C++ offsetof must equal the generated std430 offset");
static_assert(offsetof(FVTPageTableRasterPushConstants, OriginY) == KVTRasterPushOffset_OriginY,
	"OriginY: the C++ offsetof must equal the generated std430 offset");
static_assert(KVTRasterPushBlockBytes <= 128u,
	"Vulkan 1.3's guaranteed push-constant budget is 128 B; this range must fit it with no extension");

/// @brief The Set 0 STORAGE-BUFFER slot of the update list, DERIVED from the generated binding.
///
/// The `.block` declares `binding 12` and `KStorageBufferBindingBase` is `12`, so the slot
/// `BindStorageBuffer` takes is `12 - 12 == 0` -- the same arithmetic, not a second copy of the number.
/// `KVTUpdateListOffset_Updates == 0` is asserted too: it is what makes the staging bind offset
/// (`FirstUpdate * sizeof(FVTPageTableGpuUpdate)`) a byte offset of the array's first element.
inline constexpr std::uint32_t KVTPageTableRasterUpdateListSlot =
	KVTUpdateListBinding - KStorageBufferBindingBase;

static_assert(KVTPageTableRasterUpdateListSlot < KMaxStorageBufferBindings,
	"the update-list binding must fall inside the Set 0 storage-buffer group, or no pipeline layout can "
	"bind it");
static_assert(KVTPageTableRasterUpdateListSlot == 0u,
	"the raster pipeline declares ONE storage buffer, and it must be slot 0 (the storage-image group is "
	"declared separately, so a moved update list would silently take the page table's slot)");
static_assert(KVTUpdateListOffset_Updates == 0u,
	"the runtime-sized array IS the update list: its first element must start at byte 0, which is what "
	"the shader's `uUpdates[UpdateIndex]` indexing and the CPU's staging byte offset assume");

// ── The F2 assembly of this plugin's two marker-carrying snippets ───────────────────────────────
//
// TWO snippets of this plugin keep a block marker: `KVTPageTableRasterGlsl` (TWO generated blocks,
// assembled by `SpliceVTPageTableRasterBlocks`) and `KVirtualTextureSampleGlsl` (ONE, assembled by
// `SpliceVTSampleBlocks`). Before F2 each was spliced by a `Source.find("//@MAHO_UBO_BLOCK@")` loop -- this
// plugin's last two run-time text searches, i.e. plan item **G4**. They are `FShaderProgramDesc` part lists
// now, composed with the shared primitives of `Render/ShaderProgramDesc.h`:
//
//   | text                                 | form     | checker                   | assembler                |
//   |--------------------------------------|----------|---------------------------|--------------------------|
//   | `KVTPageTableRasterProgramDesc`      | Complete | `CheckShaderProgramDesc`  | `AssembleShaderProgram`  |
//   | `KVirtualTextureSampleFragmentDesc`  | Fragment | `CheckShaderFragmentDesc` | `AssembleShaderFragment` |
//   | both PRODUCTION splices              | Fragment | `CheckShaderFragmentDesc` | `AssembleShaderFragment` |
//
// The marker scan happens ONCE per list -- at COMPILE time for an embedded literal
// (`MakeMarkedProgramParts`) and at RUN time for a caller's own text (`AppendMarkedProgramParts`) -- and the
// assembler itself has no `find`, no `replace` and no count anymore: it walks the parts in order.
//
// WHY THE TWO PRODUCTION ENTRY POINTS ARE **FRAGMENT**-FORM AND NOT COMPLETE-FORM (the one design decision
// this migration had to make, and the reason the old signatures are unchanged):
//
//   - NEITHER literal carries a `#version` line. `KVTPageTableRasterGlsl.glsl:1` is a comment, and
//     `KVirtualTextureSampleGlsl.glsl:1` is a comment; the directive is the CONSUMER's:
//
//         // VirtualTextureModule.cpp -- the variant define must sit between `#version` and the kernel
//         std::string("#version 450\n#define KVT_TABLE_WORDS ") + std::to_string(TableWords) + "\n"
//             + SpliceVTPageTableRasterBlocks(KVTPageTableRasterGlsl);
//         // Samples/RHIDemo/Main.cpp -- the snippet joins a kernel that already has its prologue
//         Source += Maho::SpliceVTSampleBlocks(Maho::KVirtualTextureSampleGlsl);
//
//   - so a `Preamble` emitted HERE would be a SECOND `#version` in the middle of a stage, which is exactly
//     the defect F2 exists to kill. `AssembleShaderFragment` is therefore the correct entry point: it
//     PROVES the bytes carry no directive, and it appends through the same loop as
//     `AssembleShaderProgram`, so "one assembler, two prologue rules" is still one code path;
//   - the COMPLETE-program form of the same kernel still exists and is a `constexpr` desc
//     (`KVTPageTableRasterProgramDesc`, `BuildVTPageTableRasterSource`), where the directive has a TYPE --
//     `Preamble` -- instead of being a string prefix in a caller.
//
// The marker token itself is spelled ONCE in the engine: `KVTUboBlockMarker` below is an ALIAS of
// `KShaderBlockMarker`, not a second copy, so a marker the shared primitives do not recognise cannot exist.

/// @brief The line a `.glsl` keeps where it used to declare a GPU parameter block by hand.
///
/// The SAME token as `Render/ShaderProgramDesc.h`'s `KShaderBlockMarker` (`//@MAHO_UBO_BLOCK@`): one
/// spelling, one owner. The name stays because this header published it (and `CountVTUboBlockMarkers`
/// below with it).
inline constexpr std::string_view KVTUboBlockMarker = KShaderBlockMarker;

/// @brief How many `KVTUboBlockMarker` occurrences `Source` carries (2 in the raster kernel, 1 in the
///        sampling snippet).
///
/// `constexpr` on purpose: the marker count of an embedded kernel is a BUILD-time fact, so the
/// `static_assert`s below prove it instead of leaving it to a run-time scan on the frame that first needs
/// the pipeline. The counting itself is the shared primitive's -- there is no second marker scanner in this
/// plugin.
[[nodiscard]] constexpr std::size_t CountVTUboBlockMarkers(std::string_view Source) noexcept
{
	return CountShaderBlockMarkers(Source);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The page-table raster kernel: ONE complete program, TWO generated declarations
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `#version 450\n` -- the ONE prologue of the raster kernel's COMPLETE program.
///
/// The kernel literal is a BODY and carries no directive ON PURPOSE: `VirtualTextureModule.cpp` prefixes
/// `#version 450\n#define KVT_TABLE_WORDS <1|2>\n` to select the `R32_UInt` / `R32G32_UInt` SPIR-V variant,
/// so a directive inside the literal would be a second one. The `Preamble` part of a COMPLETE desc has to
/// OWN the directive, so the prologue is this 13-byte literal: one place, one type, and
/// `CheckShaderProgramDesc` proves it is the first line of the first part.
inline constexpr std::string_view KVTPageTableRasterVersionLine = "#version 450\n";

/// @brief The kernel's TWO generated declarations, IN MARKER ORDER (the update list, then the push range).
///
/// A marker carries no name -- the POSITION is the whole identity of a block declaration (the update list
/// must be declared before `uUpdates` is indexed; the push block before `uRasterPush` is read), and here the
/// position IS the index in this table. `BlockPart` leaves `Binding` EMPTY on purpose: `VTUpdateList.block`
/// bakes a LITERAL `binding = 12` into its generated text and `VTPageTableRasterPush.block` is a push
/// constant (no binding at all), so the assembler emits the declaration and NO `#undef` / `#define` pair --
/// byte for byte what the pre-F2 `Source.replace` emitted.
inline constexpr std::array<FShaderProgramPart, 2u> KVTPageTableRasterBlockParts = { {
	BlockPart(KVTUpdateListBlockGlsl),
	BlockPart(KVTRasterPushBlockGlsl),
} };

// The marker count is a COMPILE-TIME property of the kernel: a `.glsl` whose two declarations were deleted
// without leaving a marker (or whose markers were duplicated) fails the build of every consumer, not the
// first frame that needs the pipeline. `MakeMarkedProgramParts` deduces its block count from the table, so
// this is the assertion that keeps the table and the literal in agreement.
static_assert(CountVTUboBlockMarkers(KVTPageTableRasterGlsl) == KVTPageTableRasterBlockParts.size(),
	"the page-table raster kernel declares EXACTLY two generated blocks (the update-list SSBO and the "
	"push-constant range), so it must carry EXACTLY two '//@MAHO_UBO_BLOCK@' markers");

// ... and the literal is a BODY: the directive belongs to the `Preamble` part above, never to the kernel.
// A `#version` here would be reported as `VersionInFragment` by the fragment checker AND as
// `MultipleVersionDirectives` by the complete one -- both are build failures of every consumer.
static_assert(CountVersionDirectives(KVTPageTableRasterGlsl) == 0u,
	"`KVTPageTableRasterGlsl` is a KERNEL BODY: the ONE `#version` line of its program is the `Preamble` "
	"part (`KVTPageTableRasterVersionLine`) that `VirtualTextureModule.cpp` replaces with its own "
	"`#version` + `#define KVT_TABLE_WORDS <n>` header");

/// @brief The kernel's own parts: `[head][UPDATE LIST][slice][PUSH RANGE][tail]` -- FIVE parts.
///
/// `MakeMarkedProgramParts` converts each marker into the INDEX of a `BlockDeclaration` exactly ONCE, at
/// COMPILE time, so from here on the position of a declaration IS a list element: no production path
/// searches this text again. `bFirstSliceIsPreamble` stays `false` -- the kernel's head is a comment block,
/// so promoting it to a `Preamble` would emit a `#version`-less preamble
/// (`MissingVersionDirective`) instead of a body.
inline constexpr auto KVTPageTableRasterKernelParts =
	MakeMarkedProgramParts(KVTPageTableRasterGlsl, KVTPageTableRasterBlockParts);

static_assert(KVTPageTableRasterKernelParts.size() == 2u * KVTPageTableRasterBlockParts.size() + 1u,
	"`MakeMarkedProgramParts` is `2 * blocks + 1` parts by construction: [head][block][slice][block][tail]"
	" -- the identity that proves no slice of the kernel was dropped");

/// @brief The COMPLETE program's parts: the `Preamble`, then the kernel's five.
///
/// `JoinProgramParts` sizes the result as the SUM of its inputs, so the six-part shape is arithmetic and the
/// desc's part count cannot drift from the tables it is composed of.
inline constexpr auto KVTPageTableRasterProgramParts = JoinProgramParts(
	MakePreambleParts(KVTPageTableRasterVersionLine), KVTPageTableRasterKernelParts);

/// @brief THE description of the page-table raster compute program (`VirtualTexture.PageTableRaster`).
///
/// The COMPLETE form: one `Preamble` (`KVTPageTableRasterVersionLine`, first), both generated declarations
/// at their positions, and the kernel between them. `CheckShaderProgramDesc` is `constexpr`, so the
/// `static_assert` below makes a desc that would emit a second `#version`, lose a block or duplicate a
/// fragment a BUILD failure of every consumer of this header.
inline constexpr FShaderProgramDesc KVTPageTableRasterProgramDesc = {
	"VirtualTexture.PageTableRaster",
	EShaderStageType::Compute,
	KVTPageTableRasterProgramParts,
};

static_assert(CheckShaderProgramDesc(KVTPageTableRasterProgramDesc).IsLegal(),
	"`KVTPageTableRasterProgramDesc` must satisfy the assembly contract at BUILD time: one `#version` in "
	"the FIRST part, the update list and the push range as `BlockDeclaration` parts in source order");
static_assert(KVTPageTableRasterProgramParts.size() == 6u,
	"the complete raster program is [Preamble][head][UPDATE LIST][slice][PUSH RANGE][tail] -- six parts");

/// @brief The complete raster kernel source, through the renderer's ONE assembler.
///
/// `#version 450\n` + the kernel with both generated declarations at their markers. This is the assembler
/// call that replaces the module's `std::string("#version 450\n") + Splice(...)` concatenation for a caller
/// that needs no `KVT_TABLE_WORDS` variant (the kernel's own `#ifndef` defaults it to `1`).
/// @return the assembled GLSL, ready for `IRenderService::CompileGlslStageToSpirv` as a Compute stage.
[[nodiscard]] inline std::string BuildVTPageTableRasterSource()
{
	return AssembleShaderProgram(KVTPageTableRasterProgramDesc);
}

/// @brief Splices `KVTPageTableRasterGlsl`'s two `//@MAHO_UBO_BLOCK@` markers, IN THE ORDER the blocks
///        are declared in the kernel -- the PRODUCTION entry point, prologue-free.
///
/// The FIRST marker becomes `KVTUpdateListBlockGlsl` (`layout(std430, set = 0, binding = 12) readonly
/// buffer VTUpdateList`), the SECOND `KVTRasterPushBlockGlsl` (`layout(push_constant, std430) uniform
/// VTPageTableRasterPush`). Neither generated text carries a macro binding, so no `#undef` / `#define` line
/// is emitted and the assembled length is exactly the parts' byte sum.
///
/// HOW IT IS ASSEMBLED (after F2): the caller's text goes through `AppendMarkedProgramParts`, which answers
/// "where does a declaration go" with the marker POSITIONS -- into `BlockDeclaration` parts, in source order
/// -- and is FATAL on a marker/block count mismatch (the same defense the old `MAHO_CHECKF` provided). The
/// list is then walked by `AssembleShaderFragment`, which validates it (no `#version`, no `Preamble`, a
/// block only with text, no text twice) and appends it. There is no `find` and no `replace` left, and the
/// bytes are identical to `SpliceVTPageTableRasterBlocksLegacy` for every input -- including a caller's OWN
/// kernel, which is why the parameter stays open and the canonical literal is only the DEFAULT.
///
/// FRAGMENT, not program: this text is spliced AFTER the caller's prologue (see the section header above),
/// so a `Preamble` part here would violate its contract. `BuildVTPageTableRasterSource` is the
/// complete-program form of the same kernel.
///
/// @param Kernel the `.glsl` bytes with both markers intact (`KVTPageTableRasterGlsl` by default).
/// @return the spliced source, ready for `IRenderService::CompileGlslStageToSpirv` once the caller has
///         prefixed its `#version` (and, for a variant, its `#define`).
[[nodiscard]] inline std::string SpliceVTPageTableRasterBlocks(
	std::string_view Kernel = KVTPageTableRasterGlsl)
{
	std::vector<FShaderProgramPart> Parts;
	AppendMarkedProgramParts(Parts, Kernel, KVTPageTableRasterBlockParts);

	const FShaderProgramDesc Desc{ "VirtualTexture.PageTableRaster.Splice", EShaderStageType::Compute,
		Parts };
	return AssembleShaderFragment(Desc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 splice of the raster kernel, kept VERBATIM as the byte-level
///        ORACLE of `Samples/Sandbox/Private/B5_VirtualTextureTests.h`.
///
/// It keeps the `find` / `replace` loop ON PURPOSE: that is the code the desc replaced, so the
/// reconciliation in the Sandbox compares two PATHS and not two spellings of one. Not a production path.
/// Removal criterion: the batch that deletes the `//@MAHO_UBO_BLOCK@` marker lines deletes it with them.
/// @param Kernel the embedded `.glsl` bytes, with both markers intact.
/// @return the spliced source (the pre-F2 result).
[[nodiscard]] inline std::string SpliceVTPageTableRasterBlocksLegacy(std::string_view Kernel)
{
	// Declaration order of `Public/VirtualTexture/Shaders/KVTPageTableRasterGlsl.glsl`. The two entries
	// are the ONLY blocks of that kernel.
	const std::string_view Blocks[2] = { KVTUpdateListBlockGlsl, KVTRasterPushBlockGlsl };

	std::string Source{ Kernel };
	for (const std::string_view Block : Blocks)
	{
		const std::size_t At = Source.find(KVTUboBlockMarker);
		MAHO_CHECKF(At != std::string::npos,
			"the page-table raster kernel must carry one '//@MAHO_UBO_BLOCK@' marker per generated block "
			"(the update list, then the push range): a missing marker means the .glsl lost the position "
			"of a declaration");
		if (At == std::string::npos)
		{
			// Unreachable: the `static_assert` above proves the count, and `MAHO_CHECKF` terminates in a
			// checked build. Returning the partly spliced source keeps this a total function in a
			// shipping build -- the shader then fails to compile, loudly, instead of a half-built string.
			return Source;
		}
		Source.replace(At, KVTUboBlockMarker.size(), Block);
	}
	MAHO_CHECKF(Source.find(KVTUboBlockMarker) == std::string::npos,
		"the page-table raster kernel carries MORE '//@MAHO_UBO_BLOCK@' markers than it has generated "
		"blocks: the extra one would reach glslang as a comment where a declaration is required");
	return Source;
}

// ── The ONE block of the PUBLISHED sampling snippet ─────────────────────────────────────────────

/// @brief The Set 0 STORAGE-BUFFER slot of the feedback ring, DERIVED from the generated binding.
///
/// `VTFeedbackRing.block` declares `binding 12` and `KStorageBufferBindingBase` is `12`, so the slot
/// `BindStorageBuffer` takes is `12 - 12 == 0` -- the arithmetic the streaming probe in
/// `Samples/RHIDemo` already performs (`StorageBufferBindingCount = 1`, `BindStorageBuffer(0, ...)`),
/// instead of a second copy of the number.
inline constexpr std::uint32_t KVTFeedbackRingSlot = KVTFeedbackRingBinding - KStorageBufferBindingBase;

static_assert(KVTFeedbackRingSlot < KMaxStorageBufferBindings,
	"the feedback ring must fall inside the Set 0 storage-buffer group, or no pipeline layout can bind "
	"it");
static_assert(KVTFeedbackRingOffset_Feedback == 0u && KVTFeedbackRingBlockBytes == 0u,
	"the ring IS one runtime-sized `uint` array with no fixed header: `uFeedback[0]` is the atomic request "
	"counter and `uFeedback[1 + i]` request `i`, the very word indices the CPU decodes and the sampling "
	"entries write");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The PUBLISHED sampling snippet: ONE fragment, ONE generated declaration
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The snippet's ONE generated declaration: `VTFeedbackRing` (`binding = 12`), in marker order.
///
/// No `Binding` token, for the same reason as the kernel's two: `VTFeedbackRing.block` spells its slot as a
/// literal, so the assembler emits the declaration alone.
inline constexpr std::array<FShaderProgramPart, 1u> KVirtualTextureSampleBlockParts = { {
	BlockPart(KVTFeedbackRingBlockGlsl),
} };

// ONE, not two: the snippet declares the feedback ring and nothing else. A `.glsl` whose ring was restored
// by hand (no marker) or duplicated (two markers) fails the build of every consumer of this header --
// `MahoSandbox`, `RHIDemo`, the terrain consumer -- instead of the first frame that streams. The count is
// a `constexpr` fact of the embedded literal (`inline constexpr const char*`, whose `string_view` view is
// itself a constant expression: `KVTPageTableRasterGlslView` above is the same proof for the kernel).
static_assert(CountVTUboBlockMarkers(KVirtualTextureSampleGlsl) == KVirtualTextureSampleBlockParts.size(),
	"the VT sampling snippet declares EXACTLY one generated block (the feedback ring), so it must carry "
	"EXACTLY one '//@MAHO_UBO_BLOCK@' marker");

// ... and the snippet is a FRAGMENT: it is spliced into a consumer's stage AFTER that stage's prologue, so
// it must carry no directive of its own.
static_assert(CountVersionDirectives(KVirtualTextureSampleGlsl) == 0u,
	"`KVirtualTextureSampleGlsl` is a FRAGMENT a consumer prepends its own `#version` to: a directive here "
	"would be a `#version` in the MIDDLE of that consumer's stage");

/// @brief The snippet's parts: `[head][FEEDBACK RING][tail]` -- THREE parts, from its ONE marker.
inline constexpr auto KVirtualTextureSampleFragmentParts =
	MakeMarkedProgramParts(KVirtualTextureSampleGlsl, KVirtualTextureSampleBlockParts);

static_assert(KVirtualTextureSampleFragmentParts.size()
		== 2u * KVirtualTextureSampleBlockParts.size() + 1u,
	"`MakeMarkedProgramParts` is `2 * blocks + 1` parts by construction: [head][FEEDBACK RING][tail]");

/// @brief THE description of the published sampling FRAGMENT (`VirtualTexture.SampleSnippet`).
///
/// FRAGMENT form: no `Preamble`, no `#version`, validated by `CheckShaderFragmentDesc` and assembled by
/// `AssembleShaderFragment`. `Stage` names the stage whose bytes this text becomes (a fragment compiles as
/// nothing by itself; the field exists so F3 can hash a stable value).
inline constexpr FShaderProgramDesc KVirtualTextureSampleFragmentDesc = {
	"VirtualTexture.SampleSnippet",
	EShaderStageType::Compute,
	KVirtualTextureSampleFragmentParts,
};

static_assert(CheckShaderFragmentDesc(KVirtualTextureSampleFragmentDesc).IsLegal(),
	"`KVirtualTextureSampleFragmentDesc` must satisfy the FRAGMENT contract at BUILD time: one feedback-ring "
	"declaration at its position, and no `#version` / no `Preamble` anywhere");
static_assert(!CheckShaderProgramDesc(KVirtualTextureSampleFragmentDesc).IsLegal()
		&& CheckShaderProgramDesc(KVirtualTextureSampleFragmentDesc).Violation
			== EShaderProgramAssemblyViolation::MissingPreamble,
	"the SAME desc is a named violation for the COMPLETE form: a snippet is not a stage, and the checker "
	"says so instead of assembling a program without a `#version`");

/// @brief The canonical sampling snippet, through the renderer's ONE fragment assembler.
///
/// The declaration lands at its marker's position, i.e. ABOVE every function of the snippet, which is what
/// makes `uFeedback` visible to all three sampling entry points.
/// @return the assembled snippet (`VirtualTexture.SampleSnippet`), prologue-free by contract.
[[nodiscard]] inline std::string BuildVTSampleSnippet()
{
	return AssembleShaderFragment(KVirtualTextureSampleFragmentDesc);
}

/// @brief Splices `KVirtualTextureSampleGlsl`'s ONE `//@MAHO_UBO_BLOCK@` marker with the generated
///        `VTFeedbackRing` declaration -- the PRODUCTION entry point, prologue-free.
///
/// The sampling snippet is PUBLISHED (a material stage, `Samples/RHIDemo`), so its ring is generated exactly
/// like the raster kernel's two blocks and this is the ONE replacement. Appending the snippet verbatim would
/// leave a `//@MAHO_UBO_BLOCK@` comment where the declaration belongs, and every use of `uFeedback` -- the
/// `atomicAdd` in all three sampling entries -- would then be a `glslang` error on the first frame that
/// shaded anything.
///
/// HOW IT IS ASSEMBLED (after F2): `AppendMarkedProgramParts` turns the caller's marker into a
/// `BlockDeclaration` part at its position (FATAL on a marker/block count mismatch), and
/// `AssembleShaderFragment` validates and appends the list through the SAME loop a complete program uses.
/// No `find`, no `replace` -- and the bytes are identical to `SpliceVTSampleBlocksLegacy` for every input,
/// including a caller's own snippet, which is why the canonical literal is only the DEFAULT.
///
/// @param Snippet the snippet bytes with its marker intact (`KVirtualTextureSampleGlsl` by default).
/// @return the spliced snippet (a `std::string`, because the declaration is spliced INTO the text).
[[nodiscard]] inline std::string SpliceVTSampleBlocks(
	std::string_view Snippet = KVirtualTextureSampleGlsl)
{
	std::vector<FShaderProgramPart> Parts;
	AppendMarkedProgramParts(Parts, Snippet, KVirtualTextureSampleBlockParts);

	const FShaderProgramDesc Desc{ "VirtualTexture.SampleSnippet.Splice", EShaderStageType::Compute,
		Parts };
	return AssembleShaderFragment(Desc);
}

/// @brief **DIAGNOSTIC-ONLY** -- the pre-F2 splice of the sampling snippet, kept VERBATIM as the byte-level
///        ORACLE of `Samples/Sandbox/Private/B5_VirtualTextureTests.h`.
///
/// The `find` / `replace` here is the code the desc replaced, kept so the Sandbox compares two PATHS. Not a
/// production path. Removal criterion: the batch that deletes the marker lines deletes it with them.
/// @param Snippet the embedded snippet bytes, marker intact.
/// @return the spliced snippet (the pre-F2 result).
[[nodiscard]] inline std::string SpliceVTSampleBlocksLegacy(std::string_view Snippet)
{
	std::string Source{ Snippet };
	const std::size_t At = Source.find(KVTUboBlockMarker);
	MAHO_CHECKF(At != std::string::npos,
		"the VT sampling snippet must carry its '//@MAHO_UBO_BLOCK@' marker: without it the snippet "
		"declares no feedback ring and every sampling entry writes an undeclared `uFeedback`");
	if (At == std::string::npos)
	{
		// Unreachable: the `static_assert` above proves the count, and `MAHO_CHECKF` terminates in a
		// checked build. Returning the snippet un-spliced keeps this total in a shipping build, where the
		// shader then fails to compile loudly instead of sampling through a half-built string.
		return Source;
	}
	Source.replace(At, KVTUboBlockMarker.size(), KVTFeedbackRingBlockGlsl);
	MAHO_CHECKF(Source.find(KVTUboBlockMarker) == std::string::npos,
		"the VT sampling snippet carries MORE '//@MAHO_UBO_BLOCK@' markers than the ONE generated block it "
		"declares: the extra one would reach glslang as a comment where a declaration is required");
	return Source;
}

} // namespace Maho
