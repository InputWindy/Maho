/// Material-independent diffuse sky irradiance and its composition with
/// visible direct light. See docs/ue_distill/RenderSkyIrradiance.md.
#pragma once

#include <GpuScene/IDirectLighting.h>
#include <bit>

namespace Maho::GpuScene
{
inline constexpr U32 KIndirectVersion = 1;
inline constexpr U32 KIndirectHeaderWords = 32;
inline constexpr U32 KIndirectPixelWords = 4;

/// Three transient outputs plus one readback lane. Reset, evaluate,
/// compose and transfer. Inspection changes byte counts only.
[[nodiscard]] inline constexpr FRDGPlan IndirectPlan() { return {4,0,4}; }

/// The scene owner versions resolved radiance inputs independently of
/// the light table. Upper radiance is Color * Intensity, lower is Lower.
/// Absence has its own revision and all-zero parameters.
struct FSkySource
{
	U64 Revision{};
	bool Present{};
	FVec3 Color{}, Lower{};
	float Intensity{};

	[[nodiscard]] constexpr std::array<U32,7> Parameters() const noexcept
	{
		return std::bit_cast<std::array<U32,7>>(
			std::array{Color.X,Color.Y,Color.Z,Lower.X,Lower.Y,Lower.Z,Intensity});
	}

	[[nodiscard]] constexpr bool operator==(const FSkySource& Other) const noexcept
	{
		return Revision==Other.Revision && Present==Other.Present && Parameters()==Other.Parameters();
	}
};

namespace Detail::Indirect { struct FIndirectRecording; }
struct FScreenSpaceOcclusionFrame;

struct FIndirectFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{}, ReadbackBytes{};
	U32 View{}, Width{}, Height{};
	FSkySource Sky;
	bool Inspect{};
	// Graph-local buffers. Irradiance and Pixels are populated even on
	// frames that transfer just the completion report.
	FRDGBufferHandle Report, Irradiance, Pixels;
	PageStreaming::FTransferTicket Readback;
	std::shared_ptr<const Detail::Indirect::FIndirectRecording> Recording;

	[[nodiscard]] bool operator==(const FIndirectFrame&) const noexcept = default;
};

struct FIndirectResult
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{};
	U32 Version{}, View{}, Width{}, Height{}, Fault{};
	FSkySource Sky;
	U32 Covered{}, WithNormal{}, IndirectLit{}, Consumed{}, CombinedLit{}, DirectLit{};
	U32 EvaluatedPixels{}, ComposedPixels{};

	// 0..11: version, view, width, height, scene/geometry/texture snapshots
	// and light revision (low word first). 12..15: sky revision, presence,
	// fault. 16..22: sky parameters. 23..30: counts above. 31: reserved.
	std::array<U32,KIndirectHeaderWords> Header{};
	// Inspection only. Row-major RGB float bits and a flag word. Irradiance
	// retains surface bits 1,2,4,8,32. Pixels adds ShadowPixels' RGB and
	// carries its complete flags. Background records are zero throughout.
	std::vector<U32> Irradiance, Pixels;
};

/// One lane per concurrently recorded camera. All graph inputs must
/// come from the exact depth and shadow publications of this view.
class IIndirectLighting
{
public:
	virtual ~IIndirectLighting() = default;
	[[nodiscard]] virtual bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error) = 0;
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t Slot,const FView& Camera,
		const FDepthFrame& Depth,const FLightFrame& Lights,const FLightGridFrame& Grid,
		const FSurfaceFrame& Surface,const FDirectFrame& Direct,const FSkySource& Sky,
		bool Inspect,FIndirectFrame& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Ready(const FIndirectFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Matches(const FIndirectFrame& Frame,const FRHIFrameReceipt& Receipt) const = 0;
	/// Retire the exact completed submission once, before confirming
	/// depth history or using feedback to drive the next selection.
	[[nodiscard]] virtual bool Consume(const FIndirectFrame& Frame,FIndirectResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
	/// Occlusion-aware composition. Null or a frame with no enabled
	/// mechanism is exactly Record. With GTAO the sky term consumes the bent
	/// normal and AO; with contact shadows the directional sun term in
	/// ShadowTerms is scaled by the contact visibility while local lights are
	/// left unchanged. Existing vtable positions are preserved.
	[[nodiscard]] virtual bool RecordWithOcclusion(IRDGBuilder& Graph,std::size_t Slot,const FView& Camera,
		const FDepthFrame& Depth,const FLightFrame& Lights,const FLightGridFrame& Grid,
		const FSurfaceFrame& Surface,const FDirectFrame& Direct,const FSkySource& Sky,
		const FScreenSpaceOcclusionFrame* Occlusion,bool Inspect,FIndirectFrame& Out,
		std::string& Error) = 0;
	/// Material-aware indirect lighting. Null material or a disabled descriptor
	/// delegates to RecordWithOcclusion above. Otherwise the sky irradiance and
	/// the hemisphere environment radiance are multiplied by the UE 5.6
	/// diffuse/multi-bounce and EnvBRDF response of the compact material
	/// GBuffer, and the compose pass adds that material's emissive after
	/// lighting. Appended after every existing virtual so old vtable positions
	/// are preserved.
	[[nodiscard]] virtual bool RecordWithMaterial(IRDGBuilder& Graph,std::size_t Slot,const FView& Camera,
		const FDepthFrame& Depth,const FLightFrame& Lights,const FLightGridFrame& Grid,
		const FSurfaceFrame& Surface,const FDirectFrame& Direct,const FSkySource& Sky,
		const FScreenSpaceOcclusionFrame* Occlusion,const FMaterialGBufferFrame* Material,
		const FPbrShadingDesc& Shading,bool Inspect,FIndirectFrame& Out,std::string& Error) = 0;
};
} // namespace Maho::GpuScene
