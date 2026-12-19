/// @file
/// @brief Wave 2A real-time sky IBL -- the private mechanism behind `IAtmosphereService::UpdateSkyIbl`.
///
/// The input is the plugin's existing `SkyViewLUT` (a 192x108 `R16G16B16A16_SFloat` horizon-dense
/// (azimuth, elevation) atlas whose +Y is the planet zenith and which already carries the sun
/// illuminance and the ground bounce; see `KSkyViewBody.glsl`). This class turns it into the three
/// products an image-based lighting path needs, every one of them a copy of the UE 5.6 mechanism:
///
///   1. **Specular cubemap** `CaptureCube` -> `PrefilterCube` (`R16G16B16A16_SFloat`, TextureCube,
///      full mip chain). `Atmosphere.Ibl.SkyCapture` writes mip 0; `Atmosphere.Ibl.DownsampleCube`
///      builds the remaining mips with UE `DownsampleCS`; `Atmosphere.Ibl.PrefilterSpecular` applies
///      UE `FilterCS` (GGX importance sampling with a roughness -> mip mapping). Consumers receive
///      `PrefilterCube` through `IAtmosphereService::GetSpecularPrefilterCubemap`.
///   2. **Diffuse irradiance SH**: `Atmosphere.Ibl.DiffuseSh` integrates the capture with the 64
///      uniform-sphere directions of UE `ComputeSkyEnvMapDiffuseIrradianceCS` and packs the same
///      7 `float4` rows `GetSkySHDiffuse` evaluates, plus a per-channel average + valid flag in `[7]`.
///      Written into the `Atmosphere.Ibl` SSBO (its first 128 bytes are the UE-compatible packing).
///   3. **Split-sum BRDF LUT**: `R16G16_SFloat` 128x32. A/B are the exact UE
///      `SystemTextures.cpp:634-735` Hammersley/GGX-Smith integral, generated ONCE on the CPU and
///      uploaded once with a `CopyBufferToTexture` on the first `UpdateSkyIbl` (no `WaitIdle`, no
///      per-frame work). The staging buffer lives until `Shutdown`.
///
/// LAYOUT CONTRACT (important -- `RHI::TransitionTexture` is a WHOLE-IMAGE layout transition):
///   `VulkanCommandList.cpp:167-186` records the barrier with `VK_REMAINING_MIP_LEVELS` /
///   `VK_REMAINING_ARRAY_LAYERS`, so one image can never be in `SHADER_READ_ONLY_OPTIMAL` and
///   `GENERAL` at the same time. Every downsample step therefore reads ONE cube and writes the OTHER:
///   capture fills mip 0 of BOTH cubes, then for each `mip = 1..NumMips-1` the pair
///   (`PrefilterCube mip m-1 -> CaptureCube mip m`) and (`CaptureCube mip m-1 -> PrefilterCube mip m`)
///   run in lockstep. The two chains stay bit-identical, `PrefilterSpecular` then reads only
///   `CaptureCube` (ShaderRead) and overwrites the whole `PrefilterCube` (StorageWrite -> ShaderRead),
///   and no dispatch ever binds the same image as a sampled texture and a storage image.
///
/// DEFAULT-OFF: when `FAtmosphereIblConfig::bEnable == false`, `Initialize` creates NOTHING (no
/// texture, no buffer, no pipeline) and `Update` returns `true` immediately.
#pragma once

#include <Atmosphere/IAtmosphere.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <cstdint>

namespace Maho
{
class IRenderService;
}

namespace Maho::AtmosphereDetail
{

/// @brief Clamps a configured specular cube size to the legal power-of-two domain `32..256`.
///
/// A value that is not a power of two is FLOORED to the next lower power of two (100 -> 64), which is
/// the only round-trippable choice for a mip chain: every level is `N >> m`, so a non-power-of-two
/// base would make `log2`-based mip addressing ambiguous.
[[nodiscard]] inline std::uint32_t NormalizeIblCubeSize(std::uint32_t Size) noexcept
{
	Size = (std::max)(32u, (std::min)(Size, 256u));
	std::uint32_t Power = 32u;
	while ((Power << 1u) <= Size)
	{
		Power <<= 1u;
	}
	return Power;
}

/// @brief `floor(log2(Size)) + 1` for a power-of-two `Size` (`64` -> `7` mips).
[[nodiscard]] inline std::uint32_t IblCubeMipCount(std::uint32_t Size) noexcept
{
	std::uint32_t Count = 0u;
	for (std::uint32_t Value = Size; Value > 0u; Value >>= 1u)
	{
		++Count;
	}
	return Count;
}

/// @brief The real-time sky IBL's GPU ownership + update chain.
///
/// One instance is owned by `FAtmosphereModule`. `Initialize` is the only place that creates GPU
/// objects; `Shutdown` is the only place that destroys them and is idempotent, so the feature
/// teardown and the module teardown may call it in either order.
class FAtmosphereIbl
{
public:
	FAtmosphereIbl() = default;
	~FAtmosphereIbl() = default;
	FAtmosphereIbl(const FAtmosphereIbl&)            = delete;
	FAtmosphereIbl& operator=(const FAtmosphereIbl&) = delete;

	/// @brief Creates every IBL resource when `InConfig.bEnable` is set; a disabled config creates
	///        NO texture, NO buffer and NO pipeline (the default-off zero-cost contract).
	[[nodiscard]] bool Initialize(IRHI& Rhi, IRenderService& Render, const FAtmosphereIblConfig& InConfig);

	/// @brief Destroys every owned GPU object and clears every handle. Idempotent.
	void Shutdown(IRHI& Rhi);

	[[nodiscard]] bool IsEnabled() const noexcept
	{
		return bEnabled;
	}

	[[nodiscard]] bool IsInitialized() const noexcept
	{
		return bInitialized;
	}

	/// @brief Records the whole capture -> downsample -> prefilter -> SH chain into `List`.
	///
	/// `SkyViewLut` must already be in `ShaderRead` (call `UpdatePrecomputedLuts` first). Returns
	/// `true` with NO work when the config is disabled.
	[[nodiscard]] bool Update(IRHI& Rhi, IRHICommandList& List, FRHITextureHandle SkyViewLut);

	[[nodiscard]] FRHIBufferHandle GetIrradianceShBuffer() const noexcept
	{
		return IblBuffer;
	}

	[[nodiscard]] FRHITextureHandle GetPrefilterCubemap() const noexcept
	{
		return PrefilterCube;
	}

	[[nodiscard]] FRHITextureHandle GetBrdfLut() const noexcept
	{
		return BrdfLut;
	}

	[[nodiscard]] std::uint32_t GetPrefilterMipCount() const noexcept
	{
		return bEnabled ? MipCount : 0u;
	}

	[[nodiscard]] FAtmosphereIblStats GetStats() const noexcept
	{
		return Stats;
	}

	/// @brief The record-time tracking that changes when `Update` records work.
	///
	/// `Update` advances `bCaptureShaderRead` / `bPrefilterShaderRead` (and the one-time BRDF
	/// upload) as it records the layout transitions that make those flags true on the GPU. A frame
	/// whose command buffers never reach the queue (a rejected graph) must roll these flags back
	/// with the rest of the Atmosphere submission state; otherwise the next frame records
	/// `ShaderRead -> StorageWrite` barriers for images the GPU still holds in `UNDEFINED`, and the
	/// first sampled cube in that command buffer fails descriptor image-layout validation.
	struct FAtmosphereIblTracking
	{
		bool bBrdfLutUploaded = false;
		bool bCaptureShaderRead = false;
		bool bPrefilterShaderRead = false;
		FAtmosphereIblStats Stats{};
	};

	[[nodiscard]] FAtmosphereIblTracking SnapshotTracking() const noexcept
	{
		return { bBrdfLutUploaded, bCaptureShaderRead, bPrefilterShaderRead, Stats };
	}

	void RestoreTracking(const FAtmosphereIblTracking& Tracking) noexcept
	{
		bBrdfLutUploaded    = Tracking.bBrdfLutUploaded;
		bCaptureShaderRead  = Tracking.bCaptureShaderRead;
		bPrefilterShaderRead = Tracking.bPrefilterShaderRead;
		Stats               = Tracking.Stats;
	}

private:
	/// @brief Acquires the four SPIR-V programs by their offline ids and asks the renderer for their
	///        compute pipelines. Fails (returning false) on the first missing program / pipeline.
	[[nodiscard]] bool EnsurePipelines();

	/// @brief Fills the CPU mirror of the `AtmosphereIblBuffer` SSBO with this config.
	void FillGpuBuffer(FAtmosphereIblGpuBuffer& OutBuffer) const noexcept;

	/// @brief One `Atmosphere.Ibl.SkyCapture` dispatch: SkyViewLut -> mip 0 of BOTH cubes.
	void RecordSkyCapture(IRHICommandList& List, FRHITextureHandle SkyViewLut);

	/// @brief The `DownsampleCube` dispatches for mip `Mip`: (Prefilter m-1 -> Capture m) and
	///        (Capture m-1 -> Prefilter m), so neither dispatch aliases its source and destination.
	void RecordDownsampleMip(IRHICommandList& List, std::uint32_t Mip);

	/// @brief All `Atmosphere.Ibl.PrefilterSpecular` dispatches: CaptureCube -> PrefilterCube.
	void RecordPrefilter(IRHICommandList& List);

	/// @brief The single-workgroup `Atmosphere.Ibl.DiffuseSh` dispatch: CaptureCube -> SH SSBO.
	void RecordDiffuseSh(IRHICommandList& List);

	IRenderService* Render = nullptr;
	FAtmosphereIblConfig Config{};
	bool bEnabled = false;
	bool bInitialized = false;

	std::uint32_t CubeSize = 0;
	std::uint32_t MipCount = 0;
	std::uint32_t BrdfWidth = 0;
	std::uint32_t BrdfHeight = 0;

	FRHITextureHandle CaptureCube{};
	FRHITextureHandle PrefilterCube{};
	FRHITextureHandle BrdfLut{};
	/// @brief 160 B `AtmosphereIblBuffer`: 8 `vec4` SH + 2 parameter rows.
	FRHIBufferHandle IblBuffer{};
	/// @brief `CpuToGpu` / `TransferSrc` source of the one-time BRDF LUT upload.
	FRHIBufferHandle BrdfStaging{};

	FRHIComputePipelineHandle SkyCapturePipeline{};
	FRHIComputePipelineHandle DownsamplePipeline{};
	FRHIComputePipelineHandle PrefilterPipeline{};
	FRHIComputePipelineHandle DiffuseShPipeline{};

	/// @brief Whole-image layout tracking. Every `Update` leaves all three textures in `ShaderRead`.
	bool bBrdfLutUploaded = false;
	bool bCaptureShaderRead = false;
	bool bPrefilterShaderRead = false;

	FAtmosphereIblStats Stats{};
};

} // namespace Maho::AtmosphereDetail
