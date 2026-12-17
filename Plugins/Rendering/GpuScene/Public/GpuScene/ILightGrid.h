/// Depth-aware tiled light lists. See docs/ue_distill/{RenderLightCulling,
/// RenderViewCulling,RenderSubmission}.md. One lane per concurrent view.
#pragma once

#include <GpuScene/IDepthRaster.h>
#include <GpuScene/ILightScene.h>

namespace Maho::GpuScene
{
inline constexpr U32 KLightGridVersion = 1;
inline constexpr U32 KLightTileSize = 16;
inline constexpr U32 KLightGridHeaderWords = 32;
inline constexpr U32 KLightGridEntryWords = 4;
inline constexpr U32 KLightTileWords = 10;
inline constexpr U32 KLightPixelWords = 3;

/// Grid and pixel buffers, readback lane. Reset, view, tiles, consumer,
/// capture and (only after a table capture) restore the shared read state.
[[nodiscard]] inline constexpr FRDGPlan LightGridPlan() { return {3,0,6}; }

namespace Detail::Lights { struct FGridRecording; }

struct FLightGridFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{}, ReadbackBytes{};
	U32 View{}, Width{}, Height{}, HighWater{}, Live{}, TileCapacity{};
	bool Inspect{};
	// Borrow from this graph only. Table is the same FLightFrame publication.
	FRDGBufferHandle Table, Grid, Pixels;
	PageStreaming::FTransferTicket Readback;
	std::shared_ptr<const Detail::Lights::FGridRecording> Recording;

	[[nodiscard]] bool operator==(const FLightGridFrame&) const noexcept = default;
};

struct FLightGridResult
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{};
	U32 Version{}, View{}, Width{}, Height{}, HighWater{}, Live{}, TileCapacity{}, Fault{};
	U32 Directional{}, Sky{}, Local{}, Rejected{}, ActiveTiles{}, OverflowTiles{}, Covered{}, OverflowPixels{};
	U64 TileCandidates{}, LocalTests{}, Hits{}, ShadowHits{};

	// Grid header 0..3 version, view, width, height. 4..11 three depth
	// snapshots and light revision, low word first. 12..15 HighWater,
	// Live, TileCapacity, Fault. 16..23 Directional through OverflowPixels.
	// 24..31 pairs: local tile attempts, local pixel tests (including
	// overflow rescans), direct memberships, shadow-casting memberships.
	std::array<U32,KLightGridHeaderWords> Header{};

	// Inspection only. Table has HighWater rows of KLightWords. Grid
	// includes Header and then three arrays of HighWater records each,
	// in directional, sky, local order, with the valid lengths above.
	// Record: slot, generation lo/hi, FNV-1a over table words 0..31
	// (one XOR/multiply per uint, offset 2166136261, prime 16777619).
	// Then row-major 16x16 tiles of (10+TileCapacity) words each:
	// attempted, valid, covered, absolute first index word, min.xyz,
	// max.xyz (camera-relative world space), indices into the local list.
	// Empty bounds are zero. attempted>TileCapacity invalidates the whole
	// segment. Instead iterate the complete view-local list exactly once.
	//
	// Pixels: row-major records of 3 words + ceil(HighWater/32) mask
	// words (mask only when inspecting). Background is all zero. Covered
	// fields: 1+direct count, shadow caster count, sum modulo 2^32 of
	// the FNV-1a records completed with words 32..35. Mask bit i denotes
	// accepted slot i. Sky never enters the direct list. Neither caster
	// counts nor the parameter signature are lighting or shadow factors.
	std::vector<U32> Table, Grid, Pixels;
};

class ILightGrid
{
public:
	virtual ~ILightGrid() = default;
	/// Zero TileCapacity permits only empty tile segments. Nonempty ones
	/// use the exact same rescan as every other budget overflow.
	[[nodiscard]] virtual bool Initialize(U32 MaxPixels,U32 LightCapacity,U32 TileCapacity,
		bool AllowInspection,std::string& Error) = 0;
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t Slot,const FLightFrame& Lights,
		const FView& Camera,const FDepthFrame& Depth,bool Inspect,FLightGridFrame& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Ready(const FLightGridFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Matches(const FLightGridFrame& Frame,const FRHIFrameReceipt& Receipt) const = 0;
	/// Consume once after completion. An error invalidates this submission
	/// for all dependent consumers, including streaming and depth history.
	[[nodiscard]] virtual bool Consume(const FLightGridFrame& Frame,FLightGridResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
