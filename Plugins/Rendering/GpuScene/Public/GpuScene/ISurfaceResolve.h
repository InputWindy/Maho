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
/// Production records are one compact row per covered pixel. The fixed
/// header is one 64 B GPU cache line, so every record starts on a cache-line
/// boundary and is itself exactly one cache line (16 words, moved as four
/// uvec4 vectors). A record carries only the fields the texture consumer
/// needs plus a lightweight publication tag. Inspection keeps the 128-word
/// reconstruction row in Surface.Scratch.
inline constexpr U32 KSurfaceRecordHeaderWords = 16;
inline constexpr U32 KSurfaceRecordWords = 16;

/// Inspection: reset, a resolve and a consumer per batch, then one capture.
/// Production: reset, one full-screen compact, one indirect geometry decode,
/// one indirect texture consume, then one capture. The compact and global
/// indirect dispatch remove the 65536-pixel serial slicing entirely.
[[nodiscard]] inline constexpr FRDGPlan SurfacePlan(U32 Width,U32 Height,bool ShadowVisibility,bool Inspect)
{
	const U64 Pixels = U64(Width)*Height;
	if (Inspect)
	{
		const U64 Batches = Pixels ? 1+(Pixels-1)/KSurfaceBatchPixels : 0;
		return {4u+ShadowVisibility,0,2+2*Batches};
	}
	return {5u+ShadowVisibility,0,Pixels?5u:2u};
}

/// Callers that do not know the frame mode reserve the larger of both.
[[nodiscard]] inline constexpr FRDGPlan SurfacePlan(U32 Width,U32 Height,bool ShadowVisibility=false)
{
	const FRDGPlan Inspection = SurfacePlan(Width,Height,ShadowVisibility,true);
	const FRDGPlan Production = SurfacePlan(Width,Height,ShadowVisibility,false);
	return {Inspection.Buffers>Production.Buffers?Inspection.Buffers:Production.Buffers,0,
		Inspection.Passes>Production.Passes?Inspection.Passes:Production.Passes};
}

namespace Detail::Surface { struct FSurfaceRecording; }

struct FSurfaceFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, ReadbackBytes{};
	U32 View{}, Width{}, Height{}, FirstPixel{}, SampleCount{};
	bool Inspect{};
	/// Diagnostic readback of the published pixel/differential buffers
	/// without the 128-word witness. Never set by the production pipeline.
	bool CaptureOutputs{};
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

	// Inspection or diagnostic capture only. Pixels is row-major. Camera-relative surface
	// position xyz, interpolated world normal xyz before the facing sign,
	// flags, consumer signature. Flag bits 0..6 are coverage, front,
	// masked, mirrored, valid UV, normal and tangent. Bits 8..15 indicate
	// sampled roles. Background has all words zero in both buffers. The
	// consumer signature is the 128-word witness FNV only in inspection;
	// production writes zero because no production consumer reads it.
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
	// Diagnostic capture of the shadow-caster differential buffer; the
	// published layout is unchanged: position dx/dy xyz, (slot<<7)|face,
	// and cluster. Production consumers read the buffer, never this copy.
	std::vector<U32> Differentials;
};

/// One resolver per concurrent view. Record on the same graph as the depth
/// producer, before texture feedback compaction. Production only processes
/// covered pixels through a compact list; empty pixels never enter geometry
/// or texture decoding. Inspection keeps the full 128-word witness.
/// MaxSamples bounds the optional inspection window only.
class ISurfaceResolve
{
public:
	virtual ~ISurfaceResolve() = default;
	/// MaxPixels must fit one 128 MiB pixel buffer. MaxSamples must be
	/// zero without inspection and cannot exceed KSurfaceMaxSamples.
	/// AllowOutputCapture reserves readback for diagnostic Pixels and
	/// Differentials captures; production does not enable it.
	[[nodiscard]] virtual bool Initialize(U32 MaxPixels,bool AllowInspection,U32 MaxSamples,
		std::string& Error,bool AllowOutputCapture=false) = 0;
	/// A window starting outside this view has zero detailed records.
	/// CaptureOutputs requests diagnostic Pixels/Differentials readback
	/// without enabling the 128-word witness; it requires AllowOutputCapture.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t FrameSlot,const FView& Camera,
		const FDepthFrame& Depth,bool Inspect,FSurfaceFrame& Out,std::string& Error,U32 FirstPixel=0,
		bool CaptureOutputs=false) = 0;
	[[nodiscard]] virtual bool Ready(const FSurfaceFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Matches(const FSurfaceFrame& Frame,const FRHIFrameReceipt& Receipt) const = 0;
	/// Consume once after completion, before confirming depth history or
	/// driving either stream. A fault invalidates the entire submission.
	[[nodiscard]] virtual bool Consume(const FSurfaceFrame& Frame,FSurfaceResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
