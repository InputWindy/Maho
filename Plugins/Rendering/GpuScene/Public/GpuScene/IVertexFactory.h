/// GPAG manual vertex fetch. The factory owns no fixed vertex streams.
/// See docs/ue_distill/{RenderGpuScene,GeometryGpuFetch,RenderSurfaceResolve}.md.
#pragma once

#include <GpuScene/IGpuScene.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Maho::GpuScene
{
inline constexpr U32 KVertexVersion = 1;
inline constexpr U32 KVertexHeaderWords = 16;
inline constexpr U32 KVertexTaskWords = 16;
inline constexpr U32 KVertexBoundsWords = 16;
inline constexpr U32 KVertexFaceHeaderWords = 80;
inline constexpr U32 KVertexCornerWords = 160;
inline constexpr U32 KVertexFaceWords = KVertexFaceHeaderWords + 3*KVertexCornerWords;
inline constexpr U32 KVertexInspectionWords = KVertexBoundsWords + 3*KVertexFaceWords;
inline constexpr U32 KVertexInspectionCapacity = ((128u<<20)/4-KVertexHeaderWords)/KVertexInspectionWords;
// One atomic sample counter per view. A cluster contains at most 128 faces.
inline constexpr U32 KVertexCapacity = UINT32_MAX/(128*3*KTextureRoles);

inline constexpr U32 KViewVersion = 1;
inline constexpr U32 KViewHeaderWords = 32;
inline constexpr U32 KViewDemandWords = 12;

// One workgroup orders a fixed range of scene slots spatially. The ray
// restores the original slot order from the leaf ordinals in this block.
inline constexpr U32 KViewBlockSlots = 64;
inline constexpr U32 KViewBlockNodes = 1+4+16+KViewBlockSlots;
inline constexpr U32 KViewNodeWords = 8;
inline constexpr U32 KViewBlockWords = KViewNodeWords*KViewBlockNodes;
[[nodiscard]] constexpr U32 ViewBlockCount(U32 HighWater)
{
	return HighWater ? 1+(HighWater-1)/KViewBlockSlots : 0;
}

/// Per Record / RecordView including the transfer ring. Reset, producer,
/// arguments, position, full fetch, capture. The view path replaces the
/// single scan with reset, instance, two argument passes, tree, optional
/// caster hierarchy and parts. Main-view production frames replace the
/// position and full fetch with the count-only Vertex.Count consumer; the
/// no-camera and inspection paths keep the full bounds and witness records.
inline constexpr FRDGPlan KVertexPlan{4,0,6};
inline constexpr FRDGPlan KVertexViewPlan{7,0,12};

/// Common task prefix for vertex, view and raster push constants. Each
/// consumer verifies offsets against its generated shader declaration.
struct FVertexWork
{
	U32 SceneLo{}, SceneHi{}, GeometryLo{}, GeometryHi{}, TextureLo{}, TextureHi{};
	U32 Count{}, Capacity{}, View{}, Inspect{};
};

/// Sub-pixel camera jitter in viewport pixels, positive towards +X/+Y.
/// The push constants carry it as snorm16x2 so the zero value is exactly
/// zero. UE 5.6 SceneVisibility.cpp:5240-5243 and SceneView.h:592-610
/// express the same offset as +2 * Pixels / ViewSize in NDC; it is added
/// to the projection only, never to the output history pixel grid.
[[nodiscard]] inline U32 PackJitterPixels(FVec2 Pixels) noexcept
{
	const auto Encode = [](float Value) -> U32
	{
		if (!std::isfinite(Value)) return 0u;
		const float Clamped = std::clamp(Value,-1.0f,1.0f);
		// GLSL unpackSnorm2x16 divides by 32767, so (0,0) -> 0u -> exactly 0.
		const auto Signed = static_cast<std::int32_t>(std::round(Clamped*32767.0f));
		return static_cast<U32>(Signed) & 0xffffu;
	};
	return Encode(Pixels.X) | (Encode(Pixels.Y)<<16);
}

/// Bit-exact CPU mirror of GLSL unpackSnorm2x16. Returns values in [-1, 1].
[[nodiscard]] inline FVec2 UnpackJitterPixels(U32 Packed) noexcept
{
	const auto Decode = [](U32 Bits) -> float
	{
		const auto Signed = static_cast<std::int32_t>(static_cast<std::int16_t>(Bits & 0xffffu));
		return std::clamp(float(Signed)/32767.0f,-1.0f,1.0f);
	};
	return {Decode(Packed),Decode(Packed>>16)};
}

/// Each camera has an independent View. TextureView identifies the shared
/// feedback batch, which may include several cameras in the same graph.
/// +Y up, finite perspective, FovYRadians in [0.01, KPi-0.01] as supported
/// by FMat4::Perspective. PixelError=0 requests source detail even for
/// exact reductions. Otherwise refine on reaching the pixel threshold.
struct FView
{
	U32 View{}, TextureView{};
	FVec3 Position{}, Target{};
	float FovYRadians{}, NearZ{}, FarZ{};
	U32 Width{}, Height{};
	float PixelError{};
	/// Appended so every existing header keeps its field order. It is not
	/// folded into Matrices: raster shaders apply it to the clip position,
	/// while reconstruction and TAA keep the unjittered matrix domain.
	FVec2 JitterPixels{};

	/// Reuse the same camera-relative convention for raster and occlusion.
	/// Subtract Position before applying Rotation. Reject LookAt degeneracy
	/// and Perspective's defensive parameter changes before they take effect.
	[[nodiscard]] bool Matrices(FMat4& Rotation,FMat4& Projection) const
	{
		if (!Width || !Height || !(FovYRadians>=0.01f && FovYRadians<=KPi-0.01f) ||
			!(NearZ>0 && std::isnormal(NearZ) && FarZ>NearZ && std::isfinite(FarZ)) ||
			!(PixelError>=0 && std::isfinite(PixelError)) ||
			!std::isfinite(JitterPixels.X) || !std::isfinite(JitterPixels.Y)) return false;
		constexpr FVec3 Up{0,1,0};
		const auto Delta = Target-Position;
		if (!std::isfinite(Delta.LengthSq()) ||
			!(Delta.Normalized().Cross(Up).LengthSq()>KMathEpsilonSq)) return false;
		Rotation = FMat4::LookAt({},Delta,Up);
		Projection = FMat4::Perspective(FovYRadians,float(Width)/float(Height),NearZ,FarZ);
		return std::isnormal(Projection.At(2,2)) && std::isnormal(Projection.At(3,2));
	}
};

/// Per view. The GPU reserves Nodes.size()+Groups.size() scratch words per
/// admitted instance. With ShadowCasters this includes scene-visible
/// casters outside the frustum. The block trees follow the full scratch
/// arena. A slot map at the end orders the candidates by
/// scene slot, independent of queue allocation order. Demands may be
/// zero for ungrouped inputs.
struct FViewBudget
{
	U32 Instances{}, Parts{}, Demands{}, ScratchWords{};
	bool ShadowCasters{};
	bool VirtualShadowMap{}; // full cut and slot map without the ray hierarchy

	/// Pass the scene's high-water mark, or its capacity for an upper bound.
	[[nodiscard]] constexpr U64 Words(U32 HighWater=0) const
	{
		return KViewHeaderWords + U64(KViewDemandWords)*Demands + 4ull*Instances + 2ull*Parts + ScratchWords
			+ (ShadowCasters?U64(HighWater)+1:0)
			+ (ShadowCasters && !VirtualShadowMap?U64(KViewBlockWords)*ViewBlockCount(HighWater):0);
	}
};

/// One request per admitted instance and group. Priority is the maximum
/// over the direct request and dependencies, ordered as positive IEEE float
/// bits. DirectPriority=0 means the group is needed solely by finer groups.
/// Expanded means all dependencies and all pages in the group were ready.
struct FViewDemand
{
	U32 Slot{};
	U64 Generation{};
	U32 Instance{};
	GeometryGpu::FDemand Demand;
	U32 Expanded{}, DirectPriority{}, Level{};
};

struct FViewResult
{
	// Words 0..4: visible rows, instance attempts/overflow, scratch words
	// attempted/overflow. 5..9: nodes, slots, rejected slots, part attempts/
	// overflow. 10..13: demand attempts/overflow, expanded, direct. 14..20:
	// selected parts, tested clusters, rejected clusters, near/far/eye
	// crossings, instances emitting work. 21..26: both dispatches. 27..31:
	// version, view, instance/part/demand limits.
	std::array<U32,KViewHeaderWords> Header{};
	std::array<U32,3> TreeArguments{}, PartArguments{};
	std::vector<FViewDemand> Demands;
};

namespace Detail::Vertex { struct FViewRecording; }

/// Read-only graph handles. Queue and product records start after their
/// respective 16-word headers. Arguments is one FRHIDispatchIndirectCommand.
/// Shader consumers must check the latched faults before using products.
struct FVertexFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, ReadbackBytes{};
	U32 View{}, Capacity{};
	bool Inspect{};
	FRDGBufferHandle Tasks, Arguments, Products;
	// Only for RecordView. Header and demands precede transient traversal
	// storage in Culling. Arguments below are the actual intermediate buffers.
	FRDGBufferHandle Culling, TreeArguments, PartArguments;
	PageStreaming::FTransferTicket Readback;
	std::shared_ptr<const Detail::Vertex::FViewRecording> Recording;
};

/// Raw words are little endian. Each 64-bit pair is low first. Task fields:
/// scene slot, slot generation (2), instance, binding set, geometry, geometry
/// generation (2), cluster, page, pool slot, pool generation (2), level, face
/// count, instance flags. Product prefix: world box (6), history valid, entity
/// index and generation, instance GUID (4), all/any valid attributes and
/// sampled role mask. Diagnostics append up to three faces in GPAG corner
/// order at indices [0, count/2, count-1] without duplicates. See the GLSL
/// writers for the face, corner, attribute origin and texture sample records.
struct FVertexResult
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{};
	U32 View{}, Version{}, Capacity{}, Visible{}, Attempted{}, Valid{}, Overflow{}, Fault{};
	U32 PositionClusters{}, PositionFaces{}, FullClusters{}, FullFaces{};
	U32 TextureSamples{}, MaskedCorners{}, RejectedCorners{};
	std::array<U32,3> Arguments{};
	std::array<U32,KVertexHeaderWords> QueueHeader{}, OutputHeader{};
	FViewResult Culling;
	// Inspection only. Exclude both headers and all unused task capacity.
	std::vector<U32> Tasks, Products;
};

/// One instance per view in a graph. The queue, arguments and products live
/// in the RDG frame pool. Only the completion ring persists across graphs.
class IVertexFactory
{
public:
	virtual ~IVertexFactory() = default;
	[[nodiscard]] virtual bool Initialize(U32 Capacity,bool EnableInspection,std::string& Error) = 0;
	[[nodiscard]] virtual bool InitializeView(U32 Capacity,bool EnableInspection,FViewBudget Budget,
		std::string& Error) = 0;

	/// Record in the same graph after scene and geometry publication, inside
	/// the texture consumer callback if textured. Supply the unmodified frames
	/// from those producers, for one immutable registration. Failure rejects
	/// the graph.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t FrameSlot,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geometry,const TextureGpu::FTextureFrame& Texture,
		U32 View,bool Inspect,FVertexFrame& Out,std::string& Error) = 0;

	/// Pair only with InitializeView. Visible counts scene-visible rows
	/// before the frustum. Inspect adds task and 16-word bounds readback,
	/// without the full corner witnesses of Record. The demand stream is
	/// always returned on success, including on non-inspection frames.
	[[nodiscard]] virtual bool RecordView(IRDGBuilder& Graph,std::size_t FrameSlot,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geometry,const TextureGpu::FTextureFrame& Texture,
		const FView& Camera,bool Inspect,FVertexFrame& Out,std::string& Error) = 0;

	/// Poll completion externally and consume each submitted frame once. The
	/// small status transfer is required even with inspection turned off.
	/// On overflow or fault discard the entire result, including VT feedback.
	[[nodiscard]] virtual bool Ready(const FVertexFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Consume(const FVertexFrame& Frame,FVertexResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
