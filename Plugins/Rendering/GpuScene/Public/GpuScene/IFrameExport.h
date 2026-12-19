/// Frame export for temporal antialiasing consumers. Publishes the final
/// reverse-Z depth and the linear HDR irradiance as sampled textures without
/// depending on any post-process plugin. The GPU pass is pure GLSL registered
/// as GpuScene.Frame.Export (see cmake/MahoOfflineShaderPack.py).
#pragma once

#include <GpuScene/IIndirectLighting.h>

namespace Maho::GpuScene
{
/// The shader writes rgba16f and r32f storage images. The format fields make
/// that contract explicit to callers; any other format is rejected by
/// Initialize rather than producing a pipeline that cannot be bound.
struct FFrameExportDesc
{
	/// Applied after the indirect irradiance is read. A scene whose linear
	/// radiance is near 10^4 needs a value such as 1/5962 to keep the result
	/// inside binary16; the pass also clamps every channel to 65000.
	float ExposureScale = 1.0f;
	ERHIFormat ColorFormat = ERHIFormat::R16G16B16A16_SFloat;
	ERHIFormat DepthFormat = ERHIFormat::R32_SFloat;
};

/// Two transient output textures and one pass are all a caller budgets.
/// Record creates no transient buffers or textures of its own; the caller
/// supplies HdrColorOut and DepthOut (each adds one texture to its FRDGPlan).
[[nodiscard]] inline constexpr FRDGPlan FrameExportPlan() { return {0,0,1}; }

/// Optional reflection inputs folded into the same FrameExport pass. The
/// handles are the graph-local publications of the same view that the caller
/// already planned: SsrPixels/SsgiPixels from ScreenSpaceReflections and
/// MaterialGBuffer from SurfaceMaterial. They add no new pass, buffer or
/// texture. `PackedMaterial` selects the Wave 2M compact 8xU32 layout (the
/// legacy eight-float FSsrMaterialInput is never read by this composite).
struct FFrameExportReflection
{
	FRDGBufferHandle SsrPixels{};
	FRDGBufferHandle SsgiPixels{};
	FRDGBufferHandle MaterialGBuffer{};
	bool SsrEnabled = false;
	bool SsgiEnabled = false;
	bool PackedMaterial = false;

	[[nodiscard]] constexpr bool AnyEnabled() const noexcept
	{
		return SsrEnabled || SsgiEnabled;
	}
};

/// One export pass over an already published depth/indirect pair. The pass
/// reads the exact graph publications and inserts no work when they do not
/// belong to the same view.
class IFrameExport
{
public:
	virtual ~IFrameExport() = default;

	/// Defaults: exposure 1, rgba16f HDR and r32f depth. The descriptor's
	/// ExposureScale is only a default for callers that want to reuse it;
	/// Record always uses its explicit argument.
	[[nodiscard]] virtual bool Initialize(const FFrameExportDesc& Desc,std::string& Error) = 0;
	[[nodiscard]] bool Initialize(std::string& Error) { return Initialize(FFrameExportDesc{},Error); }

	/// The depth target is the final visibility buffer of Depth (high word,
	/// reverse-Z, background zero). Pixels are the linear combined irradiance
	/// of Indirect, scaled and sanitized to the binary16-safe range. All reads
	/// and writes are ordered by the graph; Failure rejects the graph.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,const FView& Camera,const FDepthFrame& Depth,
		const FIndirectFrame& Indirect,FRDGTextureHandle HdrColorOut,FRDGTextureHandle DepthOut,
		float ExposureScale,std::string& Error) = 0;
	/// Same publication with the Wave 2A SSR/SSGI composite applied to the
	/// linear HDR colour before exposure. A disabled reflection descriptor is
	/// exactly Record; an enabled one requires the packed material GBuffer, the
	/// SSR/SSGI publications of the same view and the matching extent. The
	/// extra SSBOs are graph-local inputs of the same pass, not a new pass.
	[[nodiscard]] virtual bool RecordWithReflection(IRDGBuilder& Graph,const FView& Camera,
		const FDepthFrame& Depth,const FIndirectFrame& Indirect,
		const FFrameExportReflection& Reflection,FRDGTextureHandle HdrColorOut,FRDGTextureHandle DepthOut,
		float ExposureScale,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
