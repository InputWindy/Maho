/// Material inputs from final visibility. See docs/ue_distill/
/// {RenderWinnerSurface,RenderSurfaceResolve,RenderSubmission}.md.
#pragma once

#include <GpuScene/IDepthRaster.h>

namespace Maho::GpuScene
{
inline constexpr U32 KSurfaceVersion = 1;
inline constexpr U32 KSurfaceHeaderWords = 32;
inline constexpr U32 KSurfacePixelWords = 8;
inline constexpr U32 KSurfaceDifferentialWords = 8;
inline constexpr U32 KSurfaceScratchWords = 128;
inline constexpr U32 KSurfaceRoleWords = 24;
inline constexpr U32 KSurfaceSampleWords = KSurfaceScratchWords+KTextureRoles*KSurfaceRoleWords;
inline constexpr U32 KSurfaceBatchPixels = 65536;
inline constexpr U32 KSurfaceMaxSamples = 65536;

/// Scratch, report, pixels and the transfer lane. Reset, a resolve and
/// a consumer per batch, then one capture. Uses the original view tables.
[[nodiscard]] inline constexpr FRDGPlan SurfacePlan(U32 Width,U32 Height,bool ShadowVisibility=false)
{
	const U64 Pixels = U64(Width)*Height;
	const U64 Batches = Pixels ? 1+(Pixels-1)/KSurfaceBatchPixels : 0;
	return {4u+ShadowVisibility,0,2+2*Batches};
}

namespace Detail::Surface { struct FSurfaceRecording; }

struct FSurfaceFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, ReadbackBytes{};
	U32 View{}, Width{}, Height{}, FirstPixel{}, SampleCount{};
	bool Inspect{};
	// Borrow only during this graph. Report contains the fixed header
	// followed by SampleCount detailed records. Pixels covers the view.
	FRDGBufferHandle Report, Pixels;
	PageStreaming::FTransferTicket Readback;
	std::shared_ptr<const Detail::Surface::FSurfaceRecording> Recording;
	// ShadowCasters views also publish two world-space position derivatives
	// (dx.xyz,dy.xyz), (scene slot << 7) | cluster-local face, and cluster.
	FRDGBufferHandle Differentials;

	[[nodiscard]] bool operator==(const FSurfaceFrame&) const noexcept = default;
};

struct FSurfaceResult
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{};
	U32 Version{}, View{}, Width{}, Height{}, Fault{}, FirstPixel{}, SampleCount{};
	U32 Covered{}, Background{}, Masked{}, BackFacing{}, Mirrored{}, WithUv{}, WithNormal{}, WithTangent{};
	U32 TextureSamples{}, TextureRequests{}, TextureMisses{};
	std::array<U32,KTextureRoles> RoleSamples{};

	// 0..3 version, view, width, height. 4..9 three snapshot pairs, low
	// first. 10..23 Fault through TextureMisses. 24..31 RoleSamples in
	// ETextureRoleType order. A sample can request one or two mip levels.
	std::array<U32,KSurfaceHeaderWords> Header{};

	// Inspection only. Pixels is row-major. Camera-relative surface
	// position xyz, interpolated world normal xyz before the facing sign,
	// flags, consumer signature. Flag bits 0..6 are coverage, front,
	// masked, mirrored, valid UV, normal and tangent. Bits 8..15 indicate
	// sampled roles. Background has all words zero in both buffers.
	//
	// Samples covers [FirstPixel, FirstPixel+SampleCount) in pixel order.
	// Each starts with the 128-word reconstruction consumed by the sampler.
	// 0..4 flags before sampling, linear pixel, visibility lo/hi, task.
	// 5..20 the full vertex task. 21..28 instance GUID and entity column.
	// 29..34 GPAG face (section, source face, three indices, degenerate).
	// 35 raster-to-source corner order and dominant corner, low byte first.
	// 36..41 original slot, material, binding GUID. 42..47 source flags,
	// stream mask and four packed auxiliary layouts (component count,
	// interpolation type and transform type in ascending bytes).
	// 48..64 the scene material's first 17 words, including slot declarations.
	// 65..73 original-corner perspective weights, dx and dy. 74..88 world
	// position, relative position, position dx and dy, relative depth point.
	// 89..98 normal, tangent with sign and bitangent. 99..114 auxiliary vec4s.
	// 115..126 original UV and sampling UV, each as value, dx, dy. 127 normal,
	// tangent and UV sources and validity mask in ascending bytes.
	// Eight 24-word roles follow. Each holds resource (KInvalid if absent),
	// layer, generation pair, LOD, level count, RGBA, two six-word tuples
	// (requested page, hit page, mip, slot, slot generation pair), two zeros.
	std::vector<U32> Pixels, Samples;
};

/// One resolver per concurrent view. Record on the same graph as the depth
/// producer, before texture feedback compaction. All pixels participate in
/// production. MaxSamples bounds the optional inspection window only.
class ISurfaceResolve
{
public:
	virtual ~ISurfaceResolve() = default;
	/// MaxPixels must fit one 128 MiB pixel buffer. MaxSamples must be
	/// zero without inspection and cannot exceed KSurfaceMaxSamples.
	[[nodiscard]] virtual bool Initialize(U32 MaxPixels,bool AllowInspection,U32 MaxSamples,
		std::string& Error) = 0;
	/// A window starting outside this view has zero detailed records.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t FrameSlot,const FView& Camera,
		const FDepthFrame& Depth,bool Inspect,FSurfaceFrame& Out,std::string& Error,U32 FirstPixel=0) = 0;
	[[nodiscard]] virtual bool Ready(const FSurfaceFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Matches(const FSurfaceFrame& Frame,const FRHIFrameReceipt& Receipt) const = 0;
	/// Consume once after completion, before confirming depth history or
	/// driving either stream. A fault invalidates the entire submission.
	[[nodiscard]] virtual bool Consume(const FSurfaceFrame& Frame,FSurfaceResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
