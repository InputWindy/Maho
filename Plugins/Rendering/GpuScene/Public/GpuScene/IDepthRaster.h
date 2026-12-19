/// Hardware and compute visibility rasterization. Graph handles are valid for one graph.
/// UE 5.6 NaniteWritePixel.ush:11-35,79-95, HZB.usf:103-162,183-212.
/// See docs/ue_distill/{RenderVisibilityOrder,RenderHybridRaster,RenderStorageRaster,RenderTemporalOcclusion}.md.
#pragma once

#include <GpuScene/IVertexFactory.h>
#include <GpuScene/IVertexDeform.h>

namespace Maho::GpuScene
{
/// Hardware keeps the direct cluster draw. Both binned modes require
/// eight subpixel bits and preserve hardware clipping. Software requests
/// every numerically eligible face, Hybrid also applies the size policy.
enum class ERasterType : U32 { Hardware=0, Hybrid=1, Software=2 };

/// Storage-only raster pipeline and prewarm ABI. Pinned against the
/// generated DepthWork push block in DepthPasses.h.
struct FDepthWork
{
	FVertexWork Base; // Depth only: Base.Count carries ERasterType
	FVec3 Eye, Right, Up, Forward;
	float ScaleX{}, ScaleY{}, DepthA{}, DepthB{};
	/// Width is the low half and Height the high half. Both are validated
	/// against 65535 at Record so the packed block still carries the camera
	/// jitter without exceeding the 128-byte push constant limit.
	U32 Extent{}, Samples{};
	U32 Phase{}, HistoryLo{}, HistoryHi{};
	/// snorm16x2 sub-pixel camera jitter. The previous frame's work (and so
	/// its jitter) is the history record; classification predictions keep it.
	U32 PackedJitter{};

	[[nodiscard]] constexpr U32 Width() const noexcept { return Extent&0xffffu; }
	[[nodiscard]] constexpr U32 Height() const noexcept { return Extent>>16u; }
};

inline constexpr U32 KDepthPushBytes = sizeof(FDepthWork);
inline constexpr U32 KDepthVersion = 2;
inline constexpr U32 KDepthHeaderWords = 32;
inline constexpr U32 KVisibilityWords = 2;
inline constexpr U32 KDepthOrderGroup = 128;
inline constexpr U32 KDepthSampleWords = 24;
inline constexpr U32 KDepthClusterIndices = 3*128;
inline constexpr U32 KDepthWitnessWords = 16;
inline constexpr U32 KDepthBinWords = 18;
inline constexpr U32 KDepthBinCommands = 8;
inline constexpr U32 KDepthBinCount = 3;

/// Header words: 0 hardware faces, 1 software faces, 2 clip, 3 extent,
/// 4 translucent culled before rasterization, 5 policy. 6..15: executed
/// software faces, degenerate faces, fragments, accepted, masked,
/// mask rejected, back rejected, transparent, samples, requests.
/// 16: software clusters, 17: reserved. Binned hardware draws three
/// indices per instance. Software dispatches one 64-thread group per
/// software cluster. Both commands come from Seal. Software list entries
/// are task indices, one word per cluster.
struct FRasterBin
{
	std::array<U32,KDepthBinWords> Header{};
	std::array<U32,5> Draw{};
	std::array<U32,3> Dispatch{};
	// Inspection only, in execution-list order. Hardware keys use bits
	// 0..6 original face, 7..28 original task, 29..31 reason 1..4.
	// Software entries are the original task index of each cluster.
	std::vector<U32> Hardware, Software;
};

// Original cluster and face encoding follows NaniteRasterizer.usf:2610-2616.
// A route key is local to one queue, not a persistent visibility identity.
static_assert(KVertexCapacity<=(1u<<22));
[[nodiscard]] inline constexpr U32 RasterTask(U32 Key) { return (Key>>7)&0x3fffffu; }
[[nodiscard]] inline constexpr U32 RasterFace(U32 Key) { return Key&127u; }
[[nodiscard]] inline constexpr U32 RasterReason(U32 Key) { return Key>>29; }

/// NaniteDataDecode.ush:813-847 adapted to carry raster facing. One
/// unsigned 64-bit maximum selects both words. High is the raw reverse-Z
/// float, low is (rank+1, original face, front). Only (0,0) is empty.
/// Rank is zero-based within this complete view cut, ordered by instance
/// GUID then resource-local cluster. Equal depths prefer the greater key.
static_assert(KVertexCapacity<(1u<<24) && KDepthHeaderWords%KVisibilityWords==0);
[[nodiscard]] inline constexpr U32 VisibilityRank(U32 Low) { return (Low>>8)-1u; }
[[nodiscard]] inline constexpr U32 VisibilityFace(U32 Low) { return (Low>>1)&127u; }
[[nodiscard]] inline constexpr bool VisibilityFront(U32 Low) { return (Low&1u)!=0; }
[[nodiscard]] inline constexpr U64 VisibilityOrderOffset(U32 Pixels)
{
	return KDepthHeaderWords+U64(Pixels)*KVisibilityWords;
}

struct FDepthLevel
{
	U32 Width{}, Height{};
	U64 Offset{}; // words in the tightly packed furthest pyramid
	[[nodiscard]] constexpr U64 Pixels() const { return U64(Width)*Height; }
};

/// A clipped 2x2 footprint per output texel. Level 0 already reduces depth.
/// A 1x1 source has a single 1x1 level. Zero dimensions are invalid.
struct FDepthLayout
{
	std::array<FDepthLevel,32> Levels{};
	U32 Count{};
	U64 Words{};

	constexpr FDepthLayout(U32 Width,U32 Height)
	{
		if (!Width || !Height) return;
		do
		{
			Width -= Width/2;
			Height -= Height/2;
			auto& Level = Levels[Count++];
			Level = {Width,Height,Words};
			Words += Level.Pixels();
		}
		while (Width>1 || Height>1);
	}
};

/// Merge pairs of sorted runs until all capacity slots are covered.
/// The GPU takes the actual task count from its sealed queue.
[[nodiscard]] inline constexpr U32 DepthMergeCount(U32 Capacity)
{
	U32 Count = 0;
	for (U64 Span=KDepthOrderGroup; Span<Capacity; Span*=2) ++Count;
	return Count;
}

/// Transient target, command, corner indices, pyramid, readback lane.
/// Sort tiles, merge, invert and seal once for the whole view.
/// Two passes add up to two external histories, two classifications, a
/// second draw and reduction, and the final history copy. Inspection adds
/// first depth and pyramid, full control, snapshot, clear and control draw.
/// Binned modes add Bin, Seal and Software per raster phase. Reuse the
/// same storage targets and argument buffer, including for inspection.
[[nodiscard]] inline constexpr FRDGPlan DepthPlan(U32 Width,U32 Height,bool Occlusion,bool Inspect,
	ERasterType RasterType,U32 Capacity)
{
	const auto Levels = FDepthLayout(Width,Height).Count;
	const U32 Order = 3u+DepthMergeCount(Capacity);
	const U32 ExtraPasses = RasterType==ERasterType::Hardware?0u:3u;
	if (!Occlusion) return {5,0,4u+Levels+ExtraPasses+Order};
	const U32 Extra = Inspect?3u:0u;
	return {7u+Extra,0,8u+2u*Levels+Extra+ExtraPasses*(Inspect?3u:2u)+Order};
}

namespace Detail::Depth { struct FDepthRecording; }

struct FDepthFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, ReadbackBytes{};
	// Real content revisions: advance only when the producer publishes
	// actual instance, page or texture content work, never every frame.
	U64 SceneContentRevision{}, GeometryContentRevision{}, TextureContentRevision{};
	U32 View{}, Width{}, Height{};
	bool Inspect{};
	ERasterType RasterType{};
	// Depth holds KDepthHeaderWords then low/high pairs in pixel order.
	// VisibilityOrderOffset(Width*Height) and that offset + Capacity
	// (words) index RankToTask and TaskToRank. Both permutations refer
	// to the original vertex tasks, before any temporal or route split.
	// Pyramid starts at offset 0. Arguments starts with the unculled
	// indexed indirect command. With a nonzero Sequence the main and
	// post commands follow at words 5 and 10. Their original task indices
	// are in Depth at TaskOffset and TaskOffset + 2*Capacity (in words).
	// Deferred indices occupy the middle range. Binned modes keep these
	// cluster commands as counts. KDepthBinCommands words per phase
	// follow the cluster commands (word 5 full, or 15,23 and optionally
	// 31 for temporal). Each pair is Draw followed by Dispatch. Depth
	// appends two headers after the existing pixels, samples, lists and
	// witnesses, then 128*Capacity words. Hardware face keys grow from
	// the front, software cluster task indices from the back. Post appends
	// to both ends after main.
	FRDGBufferHandle Depth, Pyramid, Arguments;
	PageStreaming::FTransferTicket Readback;
	U64 Sequence{}, HistoryEpoch{}, HistorySnapshot{}, TaskOffset{};
	U32 HistorySlot = KInvalid, OutputSlot = KInvalid, Capacity{};
	// Sealed record of the actual camera, inputs and issued depth target.
	// The referenced graph resources are usable only during construction.
	std::shared_ptr<const Detail::Depth::FDepthRecording> Recording;

	/// Content revisions are invalidation hints for consumers, not part of
	/// the immutable depth publication identity (snapshot + recording).
	[[nodiscard]] bool operator==(const FDepthFrame& O) const noexcept
	{
		return SceneSnapshot==O.SceneSnapshot && GeometrySnapshot==O.GeometrySnapshot &&
			TextureSnapshot==O.TextureSnapshot && ReadbackBytes==O.ReadbackBytes &&
			View==O.View && Width==O.Width && Height==O.Height && Inspect==O.Inspect &&
			RasterType==O.RasterType && Depth==O.Depth && Pyramid==O.Pyramid &&
			Arguments==O.Arguments && Readback==O.Readback && Sequence==O.Sequence &&
			HistoryEpoch==O.HistoryEpoch && HistorySnapshot==O.HistorySnapshot &&
			TaskOffset==O.TaskOffset && HistorySlot==O.HistorySlot && OutputSlot==O.OutputSlot &&
			Capacity==O.Capacity && Recording==O.Recording;
	}
};

struct FDepthResult
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{};
	U32 View{}, Width{}, Height{}, Version{}, Fault{}, Clusters{}, Faces{}, Fragments{};
	U32 BackRejected{}, Transparent{}, Masked{}, MaskRejected{}, Accepted{};
	U32 TextureSamples{}, TextureRequests{}, SampleLimit{};
	std::array<U32,5> Arguments{};
	// 0..3 version, view, width, height. 4..9 three snapshot pairs (low
	// first). 10..13 clusters, faces, sample limit, fault. 14..16 fault
	// task, face, corner. 17..24 fragment counts in the order above.
	std::array<U32,KDepthHeaderWords> Header{};
	// 25..31 in a two-pass submission. Clusters and Faces always report
	// the complete input. Fragment counters count both production draws.
	U32 Deferred{}, Retested{}, Culled{}, Matched{}, MainFaces{}, PostFaces{}, CulledFaces{};
	std::array<U32,5> MainArguments{}, PostArguments{};
	ERasterType RasterType{};
	// Full or main, post, inspection control. Unused slots stay empty.
	std::array<FRasterBin,KDepthBinCount> Bins{};

	// Inspection only. Visibility is the actual interleaved low/high
	// buffer. The two permutations are trimmed to Clusters entries.
	// Depth is decoded from Visibility for comparison with rejection
	// planes. Each stores 0 for background, otherwise float bits + 1.
	// Pyramid uses unmodified float bits, including 0 for background.
	std::vector<U32> Visibility, RankToTask, TaskToRank;
	std::vector<U32> Depth, BackDepth, MaskDepth, Pyramid;
	// First min(Masked,SampleLimit) mask evaluations, in invocation order.
	// x,y,task,face,flags,deviceZ,section,material,uv.xy,dx.xy,dy.xy,
	// alpha,cutoff,lod,resource and two tuples (requested,page,mip).
	// Flags from bit 0: front,two-sided,UV,albedo,sampled,passed,mirrored.
	// Missing albedo uses KInvalid. A missing tuple has page zero.
	std::vector<U32> Samples;

	// Two-pass inspection only. Reference uses the same tasks and texture
	// tables, without touching production feedback. HistoryPyramid is
	// empty on a cold start. Lists contain indices in the original queue.
	std::array<U32,KDepthHeaderWords> ReferenceHeader{};
	std::vector<U32> MainVisibility, ReferenceVisibility;
	std::vector<U32> MainDepth, MainPyramid, ReferenceDepth, HistoryPyramid;
	std::vector<U32> MainTasks, DeferredTasks, PostTasks;
	// Per original task, two 8-word records: status, level, x0, y0, x1,
	// y1, nearest and furthest depth bits. Status 0 unused, 1 cold,
	// 2 unmatched instance, 3 conservative, 4 visible, 5 occluded.
	// Only 4 and 5 carry an inclusive level rectangle and depth pair.
	std::vector<U32> Witnesses;
};

/// One rasterizer per concurrent view, single graphics queue. Use positive
/// OcclusionCapacity (tasks) to enable temporal classification. Keep the
/// same rasterizer and nonzero Sequence for continuous camera motion, and
/// change Sequence on cuts and restarts. Zero capacity selects full draws.
/// RasterCapacity budgets both permutations for every path and bins
/// when enabled. It must cover the submitted vertex capacity. Only
/// Hardware permits zero, using OcclusionCapacity or KVertexCapacity.
/// Binned modes support axes up to 32768 pixels, subject to device and
/// storage budgets. All modes require enabled 64-bit buffer atomics.
class IDepthRaster
{
public:
	virtual ~IDepthRaster() = default;
	[[nodiscard]] virtual bool Initialize(U32 MaxPixels,bool EnableInspection,U32 MaxSamples,
		std::string& Error,U32 OcclusionCapacity=0,ERasterType RasterType=ERasterType::Hardware,
		U32 RasterCapacity=0) = 0;
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t FrameSlot,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geometry,const TextureGpu::FTextureFrame& Texture,
		const FView& Camera,const FVertexFrame& Vertices,bool Inspect,FDepthFrame& Out,std::string& Error,
		U64 Sequence=0) = 0;
	/// Deformed variant. When Deform.ActiveInstances is zero this behaves as
	/// Record. Otherwise the vertex fetch reads the current local position from
	/// Deform.Data at binding 18 (slot 6). The existing Record path is never
	/// touched and remains zero-overhead when no deformation is supplied.
	[[nodiscard]] virtual bool RecordDeformed(IRDGBuilder& Graph,std::size_t FrameSlot,
		const FSceneFrame& Scene,const GeometryGpu::FGeometryFrame& Geometry,
		const TextureGpu::FTextureFrame& Texture,const FView& Camera,const FVertexFrame& Vertices,
		const FVertexDeformFrame& Deform,bool Inspect,FDepthFrame& Out,std::string& Error,
		U64 Sequence=0) = 0;
	[[nodiscard]] virtual bool Ready(const FDepthFrame& Frame) const = 0;
	/// Consume once after actual completion. A failed consumer invalidates
	/// this submission's feedback and depth, even if other consumers succeeded.
	[[nodiscard]] virtual bool Consume(const FDepthFrame& Frame,FDepthResult& Out,std::string& Error) = 0;
	/// Two-pass only. Check every consumed candidate before advancing
	/// feedback. Confirm once per consumed ticket before recording again.
	/// Accepted must be false if any consumer of this submission failed.
	[[nodiscard]] virtual bool CanConfirm(const FDepthFrame& Frame,const FRHIFrameReceipt& Receipt) const = 0;
	[[nodiscard]] virtual bool Confirm(const FDepthFrame& Frame,const FRHIFrameReceipt& Receipt,bool Accepted) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
