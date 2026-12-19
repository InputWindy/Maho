/// Per-pixel incident irradiance before material response. See
/// docs/ue_distill/{RenderDirectLighting,RenderShadowRays,RenderSubmission}.md.
#pragma once

#include <GpuScene/ILightGrid.h>
#include <GpuScene/ISurfaceResolve.h>
#include <GpuScene/ISurfaceMaterial.h>
#include <GpuScene/IVirtualShadowMap.h>
#include <GpuScene/IVertexDeform.h>

namespace Maho::GpuScene
{
inline constexpr U32 KDirectVersion = 1;
inline constexpr U32 KDirectHeaderWords = 32;
inline constexpr U32 KDirectTermWords = 8;
inline constexpr U32 KDirectPixelWords = 4;

inline constexpr U32 KShadowHeaderWords = 32;
inline constexpr U32 KShadowWitnessWords = 32;
inline constexpr U32 KShadowMaxWitnesses = 1024;
inline constexpr U32 KShadowLightWords = 12;
inline constexpr U32 KShadowPixelWords = 15; // followed by requested bitsets and occlusion words

[[nodiscard]] inline constexpr U32 ShadowMaskWords(U32 HighWater)
{
	return HighWater/32u + (HighWater%32u!=0);
}

// Each slot is a 16-bit linear UNORM occlusion in [0,65535], two slots per word.
[[nodiscard]] inline constexpr U32 ShadowFactorWords(U32 HighWater)
{
	return (HighWater+1u)/2u;
}

[[nodiscard]] inline constexpr U64 ShadowWords(U32 Pixels,U32 HighWater,bool Inspect)
{
	return KShadowHeaderWords + (Inspect?KShadowMaxWitnesses*KShadowWitnessWords:0)
		+ U64(KShadowLightWords)*HighWater
		+ U64(Pixels)*(KShadowPixelWords+ShadowMaskWords(HighWater)+ShadowFactorWords(HighWater));
}

/// One shared reset and transfer lane. Shadows add the packed ray data,
/// a second report and two outputs, plus trace, apply and accumulate.
/// VSM adds its per-frame report/depth/page metadata, the persistent
/// invalidation buffer and its upload staging, plus the invalidation copy,
/// Vsm.Invalidate and Vsm.Merge passes.
[[nodiscard]] inline constexpr FRDGPlan DirectPlan(bool ShadowVisibility=false,FVsmBudget Vsm={})
{
	// Reset, prepare and consume plus the persistent VSM cache passes.
	FRDGPlan Plan = (ShadowVisibility && Vsm.Pages) ? FRDGPlan{14,0,22}
		: (ShadowVisibility ? FRDGPlan{8,0,7} : FRDGPlan{4,0,4});
	// Local Point/Spot VSM is opt-in and adds only its own buffers/passes.
	if (Vsm.LocalLightShadows && Vsm.LocalPages)
	{
		Plan.Buffers += 6;
		Plan.Passes += 12;
	}
	return Plan;
}

/// Shadowed material lighting evaluates the unoccluded PBR terms once more (so
/// the per-light shadow request bitmap, visibility split and report counters
/// all come from the same material response) and therefore adds one pass.
/// All buffers are the existing publications; the material GBuffer is an
/// input owned by the material pass.
[[nodiscard]] inline constexpr FRDGPlan DirectMaterialPlan(bool ShadowVisibility=false,FVsmBudget Vsm={})
{
	FRDGPlan Plan = DirectPlan(ShadowVisibility,Vsm);
	if (ShadowVisibility) ++Plan.Passes;
	return Plan;
}

namespace Detail::Direct { struct FDirectRecording; }

struct FDirectFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{}, ReadbackBytes{};
	U64 SceneContentRevision{}, GeometryContentRevision{}, TextureContentRevision{};
	U32 View{}, Width{}, Height{}, HighWater{}, Live{}, TileCapacity{};
	bool Inspect{};
	// Borrow only within this graph. All pixels participate even when
	// only the header is copied out.
	FRDGBufferHandle Report, Terms, Pixels;
	PageStreaming::FTransferTicket Readback;
	std::shared_ptr<const Detail::Direct::FDirectRecording> Recording;
	// Present together when shadow slots were reserved. ShadowPixels is
	// the sum after per-light visibility. Pixels remains unoccluded.
	FRDGBufferHandle Shadow, ShadowTerms, ShadowPixels, ShadowReport;
	FVsmFrame Vsm;

	[[nodiscard]] bool operator==(const FDirectFrame&) const noexcept = default;
};

struct FDirectResult
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{};
	U64 SceneContentRevision{}, GeometryContentRevision{}, TextureContentRevision{};
	U32 Version{}, View{}, Width{}, Height{}, HighWater{}, Live{}, TileCapacity{}, Fault{};
	U32 Covered{}, WithNormal{}, BackFacing{}, Mirrored{}, Outside{}, Overflow{}, Unresolved{}, Coincident{};
	U32 Lit{}, Consumed{};
	U64 DirectionalTests{}, LocalTests{}, Contributions{};

	// Words 0..15 follow the grid header with this stage's version and
	// fault. 16..25 pixel counts Covered through Consumed. 26..31 light
	// counts DirectionalTests through Contributions (pairs, low first).
	std::array<U32,KDirectHeaderWords> Header{};

	// Inspection only, row-major. Terms holds directional RGB, flags,
	// local RGB and count of lights with any positive channel. Pixels
	// holds their summed RGB and flags. No material, exposure, visibility
	// or indirect contribution is applied. RGB channels are float bits.
	// Flags 1 covered, 2 front, 4 masked, 8 mirrored, 32 normal valid,
	// 256 outside grid domain (full source scan), 512 overflowing tile
	// (view scan), 1024 unresolved input, 2048 coincident light.
	// Empty pixels are zero. A covered pixel without a normal keeps
	// only the surface flags and is counted as consumed but unlit.
	std::vector<U32> Terms, Pixels;

	// ShadowHeader mirrors words 0..14 of Header. 15..23 are fault,
	// requests, blocked, masked, rejected, texture samples, texture requests,
	// caster instances and completed pixels. VSM counts mask fragments,
	// leaves 24..31 and the ray witness window zero, and supplies its
	// own report and page readback. For rays 24..25 count top-level
	// node probes (including empty nodes) and 26..27 count actual GPAG
	// caster visits, both low word first. 28..31 are reserved zeros.
	// ShadowReport, ShadowTerms and ShadowPixels use the original layouts
	// with counts and irradiance after visibility has been applied.
	std::array<U32,KShadowHeaderWords> ShadowHeader{};
	std::array<U32,KDirectHeaderWords> ShadowReport{};
	// Inspection only. Shadow includes the header, fixed witness window,
	// one light record per slot and one variable-stride record per pixel.
	// Pixel record: position xyz, surface differentials (8 words), flags,
	// faced unit shading normal, requested bitsets then 16-bit linear
	// occlusion words (two slots per word). Each bitset or occlusion array
	// uses ShadowMaskWords(HighWater) or ShadowFactorWords(HighWater) words,
	// addressed by light slot. The witness window never limits tracing.
	std::vector<U32> Shadow, ShadowTerms, ShadowPixels;
	FVsmReport Vsm;
};

/// One lane per concurrent camera. Use only the matching final surface
/// and light grid from this submission, before feedback compaction.
class IDirectLighting
{
public:
	virtual ~IDirectLighting() = default;
	/// Reserve at least one shadow slot even for an empty light set to
	/// enable visibility. Requires ShadowCasters and surface differentials.
	[[nodiscard]] virtual bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error,
		U32 ShadowLightSlots=0,FVsmBudget Vsm={}) = 0;
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t Slot,const FView& Camera,
		const FDepthFrame& Depth,const FLightFrame& Lights,const FLightGridFrame& Grid,
		const FSurfaceFrame& Surface,bool Inspect,FDirectFrame& Out,std::string& Error) = 0;
	/// Deformed variant. When Deform.ActiveInstances is zero this behaves as
	/// Record. Otherwise the deformed casters also enter the per-bounds
	/// invalidation list as dynamic-only records, and VSM cull/raster use the
	/// deformed vertex store. The existing Record path is untouched.
	[[nodiscard]] virtual bool RecordWithDeform(IRDGBuilder& Graph,std::size_t Slot,
		const FView& Camera,const FDepthFrame& Depth,const FLightFrame& Lights,
		const FLightGridFrame& Grid,const FSurfaceFrame& Surface,
		const FVertexDeformFrame& Deform,bool Inspect,FDirectFrame& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Ready(const FDirectFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Matches(const FDirectFrame& Frame,const FRHIFrameReceipt& Receipt) const = 0;
	/// Consume exactly once before publishing history and stream decisions.
	[[nodiscard]] virtual bool Consume(const FDirectFrame& Frame,FDirectResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
	/// Material-aware direct lighting. Null material or a disabled descriptor
	/// delegates to the unchanged Record above. Otherwise every per-light term
	/// is the full UE 5.6 BxDF response evaluated from the compact material
	/// GBuffer; Surface and Material must be the untouched publications of the
	/// same camera and graph. Appended after every existing virtual so old
	/// vtable positions are preserved.
	[[nodiscard]] virtual bool RecordWithMaterial(IRDGBuilder& Graph,std::size_t Slot,const FView& Camera,
		const FDepthFrame& Depth,const FLightFrame& Lights,const FLightGridFrame& Grid,
		const FSurfaceFrame& Surface,const FMaterialGBufferFrame* Material,
		const FPbrShadingDesc& Shading,bool Inspect,FDirectFrame& Out,std::string& Error) = 0;
};
} // namespace Maho::GpuScene
