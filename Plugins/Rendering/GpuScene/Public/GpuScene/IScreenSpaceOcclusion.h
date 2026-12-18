/// Screen-space ambient occlusion (GTAO with a bent normal) and screen-space
/// contact shadows. UE 5.6.1 PostProcessAmbientOcclusion.usf:697-922 and
/// ScreenSpaceShadowRayCast.ush:9-65. See
/// docs/ue_distill/RenderGtaoContactShadows_UE56_DISTILL.md.
#pragma once

#include <GpuScene/ILightGrid.h>
#include <GpuScene/ISurfaceResolve.h>

namespace Maho::GpuScene
{
inline constexpr U32 KScreenSpaceOcclusionVersion = 1;
inline constexpr U32 KScreenSpaceOcclusionHeaderWords = 32;
inline constexpr U32 KAOPixelWords = 4;      // bent normal xyz and scalar AO, float bits
inline constexpr U32 KContactPixelWords = 1; // contact visibility, float bits in [0,1]

struct FGtaoDesc
{
	bool Enabled = false;
	bool SpatialDenoise = true;
	U32 NumDirections = 2;
	U32 NumSteps = 8;
	U32 FilterRadius = 2;
	U32 FrameIndex = 0;
	float WorldRadius = 0.5f;
	/// UE r.GTAO.ThicknessBlend in [0,1). The shader uses 1 - t*t.
	float Thickness = 0.5f;
	float Power = 1.0f;
	float Intensity = 1.0f;
	float FadeDistance = 100.0f;
	float FadeRadius = 20.0f;
	float BentNormalWeight = 1.0f;
	float MaxPixelRadius = 256.0f;

	[[nodiscard]] constexpr bool operator==(const FGtaoDesc&) const noexcept = default;
};

struct FContactShadowDesc
{
	bool Enabled = false;
	U32 NumSteps = 8;
	U32 FrameIndex = 0;
	float RayLength = 0.15f;
	float CompareToleranceScale = 2.0f;
	float SurfaceBias = 0.002f;
	float Intensity = 1.0f;
	float FadeDistance = 100.0f;
	float NormalGrazingFade = 0.05f;

	[[nodiscard]] constexpr bool operator==(const FContactShadowDesc&) const noexcept = default;
};

struct FScreenSpaceOcclusionDesc
{
	FGtaoDesc Gtao;
	FContactShadowDesc ContactShadows;

	[[nodiscard]] constexpr bool AnyEnabled() const noexcept
	{
		return Gtao.Enabled || ContactShadows.Enabled;
	}

	[[nodiscard]] constexpr bool operator==(const FScreenSpaceOcclusionDesc&) const noexcept = default;
};

/// Transient report, optional AO raw/filtered pair, optional contact buffer
/// and the readback lane. Reset, the enabled producers and the transfer.
[[nodiscard]] inline constexpr FRDGPlan ScreenSpaceOcclusionPlan(const FScreenSpaceOcclusionDesc& Desc)
{
	if (!Desc.AnyEnabled()) return {};
	const U32 Gtao = Desc.Gtao.Enabled ? (Desc.Gtao.SpatialDenoise ? 2u : 1u) : 0u;
	const U32 Contact = Desc.ContactShadows.Enabled ? 1u : 0u;
	const U32 Extra = Gtao+Contact;
	return {2u+Extra,0,2u+Extra};
}

namespace Detail::Occlusion { struct FOcclusionRecording; }

struct FScreenSpaceOcclusionFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{}, ReadbackBytes{};
	U32 View{}, Width{}, Height{};
	FScreenSpaceOcclusionDesc Desc;
	bool Inspect{};
	// Graph-local buffers. AoPixels is the final filtered or unfiltered AO +
	// bent normal publication. ContactPixels holds one visibility per pixel.
	FRDGBufferHandle Report, AoPixels, ContactPixels;
	PageStreaming::FTransferTicket Readback;
	std::shared_ptr<const Detail::Occlusion::FOcclusionRecording> Recording;

	[[nodiscard]] bool operator==(const FScreenSpaceOcclusionFrame&) const noexcept = default;
};

struct FScreenSpaceOcclusionResult
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{};
	U32 Version{}, View{}, Width{}, Height{}, Fault{};
	U32 Covered{}, WithNormal{}, AoEvaluated{}, AoOccluded{}, ContactEvaluated{}, ContactOccluded{};

	// 0..3 version, view, width, height. 4..11 three snapshot pairs and the
	// light revision, low word first. 12 fault. 13..18 the counts above.
	// 19..31 reserved zeros.
	std::array<U32,KScreenSpaceOcclusionHeaderWords> Header{};
	// Inspection only. Row-major. AoPixels holds bent normal xyz then AO,
	// each as float bits. ContactPixels holds contact visibility float bits.
	// Empty pixels are (0,0,0,1) and (1) respectively.
	std::vector<U32> AoPixels, ContactPixels;
};

/// One lane per concurrent view. GTAO needs the matching depth and surface
/// publications. Contact shadows also need the matching light table and
/// grid publications. Lights and Grid may be null when only GTAO is enabled.
class IScreenSpaceOcclusion
{
public:
	virtual ~IScreenSpaceOcclusion() = default;
	[[nodiscard]] virtual bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error) = 0;
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t Slot,const FView& Camera,
		const FDepthFrame& Depth,const FLightFrame* Lights,const FLightGridFrame* Grid,
		const FSurfaceFrame& Surface,const FScreenSpaceOcclusionDesc& Desc,bool Inspect,
		FScreenSpaceOcclusionFrame& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Ready(const FScreenSpaceOcclusionFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Matches(const FScreenSpaceOcclusionFrame& Frame,
		const FRHIFrameReceipt& Receipt) const = 0;
	[[nodiscard]] virtual bool Consume(const FScreenSpaceOcclusionFrame& Frame,
		FScreenSpaceOcclusionResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
