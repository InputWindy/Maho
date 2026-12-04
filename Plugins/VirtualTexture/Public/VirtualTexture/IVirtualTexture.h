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
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Maho
{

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

/// @brief How many virtual textures ONE process may have registered at once.
///
/// Not an arbitrary number: the frame graph tracks at most 16 externally owned textures per ring slot
/// (`KMaxRDGExternalTexturesPerSlot`), and this plugin imports the physical atlas (per layer) plus one
/// multi-mip page table per virtual texture every frame. 8 leaves room for 3 atlas layers + 8 tables and
/// still fits with margin, so a registration beyond this is refused with a log line instead of silently
/// starving the RDG.
inline constexpr std::uint32_t KVTMaxVirtualTextures = 8;

/// @brief How many atlas layers one pool may own (albedo / normal / ORM share one slot index).
inline constexpr std::uint32_t KVTMaxLayers = 3;

/// @brief How many physical tiles one pool may own on each axis (`32 * 32 == 1024` tiles).
///
/// The page-table entry packs the tile coordinate into 12 bits per axis, so this is the hard ceiling the
/// bit layout itself implies — not a policy choice.
inline constexpr std::uint32_t KVTMaxPhysicalTilesPerAxis = 32;

/// @brief Capacity of the GPU feedback ring per frame slot (one entry = one page request).
inline constexpr std::uint32_t KVTMaxFeedbackRequests = 256;

/// @brief Sentinel returned by `RegisterVirtualTexture` when the registration was refused.
inline constexpr std::uint32_t KInvalidVirtualTextureId = 0;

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

	/// @brief Streaming budget: how many pages ONE frame may upload (SVT tiles + RVT bakes together).
	///
	/// The budget exists so a camera cut cannot turn into a thousand-tile hitch: it caps the per-frame
	/// transfer AND bake volume, and everything above it stays requested and simply arrives a frame later.
	std::uint32_t MaxPagesUploadedPerFrame = 8;

	/// @brief Atlas layers to allocate (`1..KVTMaxLayers`); every layer shares the same slot index.
	std::uint32_t LayerCount = 1;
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
};

// ── The RVT bake callback ──────────────────────────────────────────────────────────────────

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

	/// @brief The `R32_UInt` multi-mip page table of one virtual texture (invalid when unregistered).
	///
	/// Mip `m` has one texel per page of mip `m`; each entry packs `PhysTileX | PhysTileY << 12 |
	/// ResidentMip << 24 | Valid << 31`. A page that is not resident carries its nearest resident
	/// ancestor's entry, so a shader can always trust `Valid` and never needs a fallback branch.
	[[nodiscard]] virtual FRHITextureHandle GetPageTableTexture(FVirtualTextureId Vt) const noexcept = 0;

	/// @brief The `GpuToCpu`-style feedback ring of one ring slot (`KVTMaxFeedbackRequests + 1` words).
	///
	/// Word 0 is the request count (`atomicAdd`), words `1..N` are packed requests:
	/// `PageX | PageY << 10 | MipLevel << 20 | VtId << 24`. Bind it as a Set 0 storage buffer and let the
	/// sampling snippet append to it; the plugin reads and clears it at the next frame boundary with a
	/// mapped invalidate and a mapped memcpy, i.e. with zero staging and zero `WaitIdle`.
	[[nodiscard]] virtual FRHIBufferHandle GetFeedbackBuffer(std::size_t Slot) const noexcept = 0;

	/// @brief Snapshot of the pool counters (cheap; a copy of a plain struct).
	[[nodiscard]] virtual FVirtualTextureStats GetStats() const noexcept = 0;

	/// @brief The CLAMPED configuration the pool was initialized with.
	[[nodiscard]] virtual FVirtualTextureConfig GetConfig() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `VirtualTexture.dll` is not installed).
[[nodiscard]] inline IVirtualTextureService* GetVirtualTexture() noexcept
{
	return GetService<IVirtualTextureService>();
}

// ── The standard GLSL sampling snippet ────────────────────────────────────────────────────
//
/// Drop this into a compute (or fragment) shader AFTER declaring the three resources it reads:
///
/// @code
/// layout(set = 0, binding = 4)  uniform usampler2D uPageTable;      // GetPageTableTexture(Vt)
/// layout(set = 0, binding = 5)  uniform sampler2D  uPhysicalAtlas;  // GetPhysicalAtlasTexture(0)
/// #include-analogue: the snippet itself declares
/// layout(set = 0, binding = 12) buffer VTFeedbackRing { uint uFeedback[]; };
/// @endcode
///
/// and call `VTSampleVirtualTexture(UV, MipLevel, VtId, RequestCapacity)`. It performs the ENTIRE
/// standard dance in one call:
///   1. `texelFetch` the page table at `(mip, page)` — an integer fetch, so no sampler state can
///      interfere and no filtering can blur a page-table entry into nonsense;
///   2. decode `PhysTileX / PhysTileY / ResidentMip / Valid`;
///   3. when the resident mip is COARSER than the requested one (the page has not arrived yet), the entry
///      already names the nearest resident ancestor, so the function recomputes the position inside that
///      coarser tile and samples real (blurry) data — NEVER black, never a hole;
///   4. convert the virtual position into a physical UV inside the `136 x 136` tile, offset by the
///      4 px border so bilinear filtering never bleeds across a seam;
///   5. `atomicAdd` a request for the page the shader actually wanted into `uFeedback`.
inline constexpr const char* KVirtualTextureSampleGlsl = R"GLSL(// Maho VirtualTexture: standard SVT/RVT sampling (from <VirtualTexture/IVirtualTexture.h>)
// Requires upstream: layout(set = 0, binding = 4) uniform usampler2D uPageTable;
//                    layout(set = 0, binding = 5) uniform sampler2D  uPhysicalAtlas;
const int KVTPageSizeGLSL         = 128;
const int KVTPageBorderGLSL       = 4;
const int KVTPhysicalTileSizeGLSL = 136;

layout(set = 0, binding = 12) buffer VTFeedbackRing { uint uFeedback[]; };

struct FVTAddress
{
	uint PhysTileX;
	uint PhysTileY;
	uint ResidentMip;
	uint bValid;
};

// bits 0..11 = PhysTileX, 12..23 = PhysTileY, 24..30 = ResidentMip, 31 = Valid.
FVTAddress VTDecodePageEntry(uint Entry)
{
	FVTAddress Address;
	Address.PhysTileX   = Entry & 0xFFFu;
	Address.PhysTileY   = (Entry >> 12u) & 0xFFFu;
	Address.ResidentMip = (Entry >> 24u) & 0x7Fu;
	Address.bValid      = (Entry >> 31u) & 1u;
	return Address;
}

// bits 0..9 = PageX, 10..19 = PageY, 20..23 = MipLevel, 24..31 = VtId.
uint VTPackPageRequest(uint VtId, uint PageX, uint PageY, uint MipLevel)
{
	return (PageX & 0x3FFu) | ((PageY & 0x3FFu) << 10u) | ((MipLevel & 0xFu) << 20u)
		| ((VtId & 0xFFu) << 24u);
}

vec4 VTSampleVirtualTexture(vec2 VirtualUV, uint RequestedMip, uint VtId, uint RequestCapacity)
{
	const ivec2 TableSize0 = textureSize(uPageTable, 0);
	const vec2  VirtualSize = vec2(TableSize0) * float(KVTPageSizeGLSL);

	// The page table's own mip chain length is the authoritative coarse-mip count: no caller can ask for
	// a level the texture does not have, and a 1-page texture simply clamps to mip 0.
	const uint MaxMip = uint(max(textureQueryLevels(uPageTable) - 1, 1));
	const uint Mip    = min(RequestedMip, MaxMip);

	const ivec2 TableSize = textureSize(uPageTable, int(Mip));
	const vec2  MipTexels = VirtualSize / exp2(float(Mip));
	const ivec2 PageCoord = clamp(ivec2(floor(VirtualUV * MipTexels / float(KVTPageSizeGLSL))),
		ivec2(0), max(TableSize - ivec2(1), ivec2(0)));

	const FVTAddress Address = VTDecodePageEntry(texelFetch(uPageTable, PageCoord, int(Mip)).r);
	if (Address.bValid == 0u)
	{
		// Only reachable before the first upload of a brand-new texture (the root page arrives in the
		// very first frame): a neutral white is strictly better than a black hole while that happens.
		return vec4(1.0);
	}

	// Re-derive the position inside the RESIDENT mip's texel space: when the entry fell back to a
	// coarser ancestor this is what turns "missing page" into "a blurry but correct sample".
	const vec2  ResidentTexels = VirtualSize / exp2(float(Address.ResidentMip));
	const vec2  ResidentPos    = VirtualUV * ResidentTexels;
	const ivec2 ResidentPage   = clamp(ivec2(floor(ResidentPos / float(KVTPageSizeGLSL))), ivec2(0),
		max(textureSize(uPageTable, int(Address.ResidentMip)) - ivec2(1), ivec2(0)));
	const vec2  LocalTexel     = ResidentPos - vec2(ResidentPage * KVTPageSizeGLSL);

	// The tile's inner 128x128 starts KVTPageBorder texels into the 136x136 slot.
	const vec2 TileOrigin = vec2(float(Address.PhysTileX), float(Address.PhysTileY))
		* float(KVTPhysicalTileSizeGLSL);
	const vec2 TileTexel = TileOrigin + vec2(float(KVTPageBorderGLSL)) + LocalTexel;
	const vec2 AtlasSize = vec2(textureSize(uPhysicalAtlas, 0));
	const vec2 PhysUV    = (TileTexel + vec2(0.5)) / AtlasSize;
	const vec4 Color     = texture(uPhysicalAtlas, PhysUV);

	// GPU feedback: the shader wanted `Mip` and got something coarser, so ask for the real page.
	if (Address.ResidentMip > Mip)
	{
		const uint Slot = atomicAdd(uFeedback[0], 1u);
		if (Slot < RequestCapacity)
		{
			uFeedback[1u + Slot] =
				VTPackPageRequest(VtId, uint(PageCoord.x), uint(PageCoord.y), Mip);
		}
	}
	return Color;
}
)GLSL";

} // namespace Maho
