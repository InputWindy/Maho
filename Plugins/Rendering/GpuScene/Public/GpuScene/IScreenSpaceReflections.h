/// Hi-Z screen-space reflections with a specular IBL fallback, single-bounce
/// screen-space diffuse indirect (SSGI) and a shared temporal variance-clamp
/// filter. UE 5.6 SSRTReflections.usf, SSRTDiffuseIndirect.usf,
/// SSRTRayCast.ush, BRDF.ush and SSDTemporalAccumulation.usf. See
/// docs/ue_distill/RenderIblSsrSsgi_UE56_DISTILL.md.
///
/// The service is a pure mechanism: GpuScene owns no Atmosphere type. The
/// optional IBL handles (UE SH9 buffer, prefiltered GGX cubemap, split-sum BRDF
/// LUT) are handed in as RHI handles, so the caller may either wire the
/// Atmosphere service into them or leave them invalid and use the analytic
/// two-hemisphere fallback that is already part of the indirect contract.
#pragma once

#include <GpuScene/IIndirectLighting.h>

namespace Maho::GpuScene
{
inline constexpr U32 KScreenSpaceReflectionsVersion = 1;
inline constexpr U32 KScreenSpaceReflectionsHeaderWords = 32;
/// Final indirect specular RGBA float bits per pixel: rgb is SSR plus the
/// uncovered specular IBL, a is the SSR coverage in [0,1].
inline constexpr U32 KSsrPixelWords = 4;
/// Single-bounce diffuse indirect RGBA float bits per pixel: rgb is the
/// material-relative diffuse irradiance (E/pi, the same unit as
/// GetSkySHDiffuse), a is the screen-space AO in [0,1].
inline constexpr U32 KSsgiPixelWords = 4;
/// Source radiance publication: four words per pixel, RGB linear radiance.
inline constexpr U32 KSourceRadiancePixelWords = 4;
/// Future MaterialGBuffer SSBO: eight words per pixel (see FSsrMaterialInput).
inline constexpr U32 KMaterialPixelWords = 8;

/// Optional per-pixel material input, a forward-compatible contract for the
/// Wave 2M MaterialGBuffer. The record is eight 32-bit words per pixel:
/// 0..2 BaseColor.rgb (float), 3 Roughness, 4 Metallic, 5 MaterialAO,
/// 6 Flags, 7 Reserved. The global MaterialBufferValid switch selects the
/// record; the Flags and Reserved words are reserved for the producer and are
/// not interpreted here. A record carries no specular word, so the dielectric
/// specular stays the explicit DefaultSpecular below; no texture is ever
/// guessed. When the buffer is not bound or a record holds non-finite inputs,
/// the four explicit fallback parameters are used. Roughness therefore never
/// silently becomes zero.
struct FSsrMaterialInput
{
	FRDGBufferHandle MaterialBuffer{};
	bool MaterialBufferValid = false;
	/// When set, MaterialBuffer is the Wave 2M compact 8xU32 Material GBuffer
	/// (ISurfaceMaterial.h / KMaterialGBufferGlsl.glsl layout: sRGB8 BaseColor
	/// + AO, byte-packed Metallic/Specular/Roughness/ShadingModel, flagged
	/// coverage bit 0) instead of the legacy eight-float FSsrMaterialInput
	/// contract. The default false keeps that original contract byte for byte.
	bool PackedMaterialGBuffer = false;
	float DefaultRoughness = 0.25f;
	float DefaultMetallic = 0.0f;
	FVec3 DefaultBaseColor{0.8f, 0.8f, 0.8f};
	float DefaultSpecular = 0.5f;

	[[nodiscard]] constexpr bool operator==(const FSsrMaterialInput& Other) const noexcept
	{
		return MaterialBuffer==Other.MaterialBuffer && MaterialBufferValid==Other.MaterialBufferValid &&
			PackedMaterialGBuffer==Other.PackedMaterialGBuffer &&
			DefaultRoughness==Other.DefaultRoughness && DefaultMetallic==Other.DefaultMetallic &&
			DefaultBaseColor.X==Other.DefaultBaseColor.X &&
			DefaultBaseColor.Y==Other.DefaultBaseColor.Y &&
			DefaultBaseColor.Z==Other.DefaultBaseColor.Z &&
			DefaultSpecular==Other.DefaultSpecular;
	}
};

/// Optional IBL input. Every field is externally owned and may be invalid;
/// invalid handles fall back to an internal 1x1 dummy resource and the
/// analytic sky below (never a null descriptor). The handles must already be
/// in ShaderRead for the graph that records the reflection pass. SkyShBuffer is
/// the UE SKY_IRRADIANCE_ENVIRONMENT_MAP layout: eight float4 vectors, [0..6]
/// packed diffuse coefficients and [7] average irradiance. SpecularMipCount is
/// the cube's mip count; zero with a valid cube means a single-mip capture
/// (roughness selects mip 0).
struct FSsrIblInput
{
	FRHIBufferHandle SkyShBuffer{};
	FRHITextureHandle SpecularCubemap{};
	FRHITextureHandle BrdfLut{};
	U32 SpecularMipCount = 0;
	float Intensity = 1.0f;
	FSkySource AnalyticSky{};

	[[nodiscard]] constexpr bool operator==(const FSsrIblInput& Other) const noexcept
	{
		return SkyShBuffer==Other.SkyShBuffer && SpecularCubemap==Other.SpecularCubemap &&
			BrdfLut==Other.BrdfLut && SpecularMipCount==Other.SpecularMipCount &&
			Intensity==Other.Intensity && AnalyticSky==Other.AnalyticSky;
	}
};

struct FSsrDesc
{
	bool Enabled = false;
	U32 NumRays = 4;
	U32 NumSteps = 8;
	float MaxRoughness = 0.7f;
	float Intensity = 1.0f;
	/// UE SSRTReflections SlopeCompareToleranceScale (High = 4).
	float SlopeCompareToleranceScale = 4.0f;
	/// World-space surface thickness (metres) used as the normal bias and as
	/// the conservative depth acceptance window. UE 5.6 has no separate
	/// constant; this is the explicit Maho extension documented in the
	/// distill report section 5.3.
	float Thickness = 0.05f;
	bool TemporalFilter = true;
	float TemporalBlendWeight = 0.9f;
	U32 FrameIndex = 0;
	bool ResetHistory = false;

	[[nodiscard]] constexpr bool operator==(const FSsrDesc&) const noexcept = default;
};

struct FSsgiDesc
{
	bool Enabled = false;
	U32 NumRays = 8;
	U32 NumSteps = 8;
	float Intensity = 1.0f;
	/// UE SSGI InitScreenSpaceRay uses 2.
	float SlopeCompareToleranceScale = 2.0f;
	/// World-space surface thickness (metres) used as normal bias and depth
	/// acceptance window.
	float Thickness = 0.1f;
	/// Maximum world-space ray distance. The march also stops at the origin
	/// surface depth, as UE 5.6 does.
	float MaxRayDistance = 20.0f;
	/// Finite per-channel energy ceiling for the trace and the final bounce.
	float MaxRadiance = 16.0f;
	bool TemporalFilter = true;
	float TemporalBlendWeight = 0.9f;
	U32 FrameIndex = 0;
	bool ResetHistory = false;

	[[nodiscard]] constexpr bool operator==(const FSsgiDesc&) const noexcept = default;
};

struct FScreenSpaceReflectionsDesc
{
	FSsrDesc Ssr;
	FSsgiDesc Ssgi;
	FSsrMaterialInput Material;
	FSsrIblInput Ibl;

	[[nodiscard]] constexpr bool AnyEnabled() const noexcept
	{
		return Ssr.Enabled || Ssgi.Enabled;
	}

	[[nodiscard]] constexpr bool operator==(const FScreenSpaceReflectionsDesc&) const noexcept = default;
};

/// Reset, the enabled trace passes and their temporal filters. The report is
/// always present; the per-mechanism pixels, parameter buffers, imported
/// history buffers and internal dummy textures are counted only when enabled.
/// The readback lane import is always counted while any mechanism is enabled.
/// A disabled descriptor plans nothing at all.
[[nodiscard]] inline constexpr FRDGPlan ScreenSpaceReflectionsPlan(const FScreenSpaceReflectionsDesc& Desc)
{
	if (!Desc.AnyEnabled()) return {};
	U32 Passes = 2u; // reset + the readback transfer pass
	U32 Buffers = 2u; // report transient + the readback lane import
	U32 Textures = 0u;
	if (Desc.Ssr.Enabled)
	{
		Passes += 1u;
		Buffers += 2u; // trace parameter uniform buffer + raw output
		if (Desc.Ssr.TemporalFilter)
		{
			Passes += 1u;
			Buffers += 2u; // temporal parameter uniform buffer + filtered output
			Buffers += 4u; // history read/write and previous-depth read/write imports
		}
		Textures += Desc.Ibl.SpecularCubemap.IsValid()?0u:1u;
		Textures += Desc.Ibl.BrdfLut.IsValid()?0u:1u;
	}
	if (Desc.Ssgi.Enabled)
	{
		Passes += 1u;
		Buffers += 2u;
		if (Desc.Ssgi.TemporalFilter)
		{
			Passes += 1u;
			Buffers += 2u;
			Buffers += 4u;
		}
	}
	return {Buffers, Textures, Passes};
}

namespace Detail::Ssr { struct FSsrRecording; }

struct FScreenSpaceReflectionsFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{}, ReadbackBytes{};
	U32 View{}, Width{}, Height{};
	FScreenSpaceReflectionsDesc Desc;
	bool Inspect{};
	// Graph-local buffers. Report is the 32-word publication header and
	// statistics. SsrPixels/SsgiPixels are the final publications (temporal
	// output when the filter is enabled).
	FRDGBufferHandle Report, SsrPixels, SsgiPixels;
	PageStreaming::FTransferTicket Readback;
	std::shared_ptr<const Detail::Ssr::FSsrRecording> Recording;

	[[nodiscard]] bool operator==(const FScreenSpaceReflectionsFrame&) const noexcept = default;
};

struct FScreenSpaceReflectionsResult
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, Revision{};
	U32 Version{}, View{}, Width{}, Height{}, Fault{};
	U32 Covered{}, SsrEvaluated{}, SsrHits{}, SsgiEvaluated{}, SsgiHits{};

	// 0..3 version, view, width, height. 4..9 the three snapshot pairs (low
	// first). 10..11 the revision pair. 12 fault. 13 covered. 14 ssrEvaluated,
	// 15 ssrHits, 16 ssgiEvaluated, 17 ssgiHits. 18..31 reserved zeros.
	std::array<U32,KScreenSpaceReflectionsHeaderWords> Header{};
	// Inspection only. Row-major. SsrPixels holds final indirect specular RGB
	// and SSR coverage. SsgiPixels holds diffuse irradiance RGB and AO.
	std::vector<U32> SsrPixels, SsgiPixels;
};

/// One lane per concurrent view. The depth, surface and radiance publications
/// must be the exact graph inputs of this view. History and the internal
/// fallback resources live across frames inside this object and are released by
/// Close. The source radiance buffer is four words per pixel (RGB float bits);
/// direct-only radiance is preferred so multi-frame feedback cannot amplify.
class IScreenSpaceReflections
{
public:
	virtual ~IScreenSpaceReflections() = default;
	[[nodiscard]] virtual bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error) = 0;
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t Slot,const FView& Camera,
		const FView& PrevCamera,bool HasPrevCamera,const FDepthFrame& Depth,const FSurfaceFrame& Surface,
		FRDGBufferHandle SourceRadiancePixels,const FScreenSpaceReflectionsDesc& Desc,bool Inspect,
		FScreenSpaceReflectionsFrame& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Ready(const FScreenSpaceReflectionsFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Matches(const FScreenSpaceReflectionsFrame& Frame,
		const FRHIFrameReceipt& Receipt) const = 0;
	[[nodiscard]] virtual bool Consume(const FScreenSpaceReflectionsFrame& Frame,
		FScreenSpaceReflectionsResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
