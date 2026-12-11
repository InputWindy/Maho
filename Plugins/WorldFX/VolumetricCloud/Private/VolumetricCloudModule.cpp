/// @file
/// @brief Anonymous `VolumetricCloud.dll`: the native `Texture3D` Perlin-Worley / Worley-FBM noise bake, the
///        Beer-Powder + multi-octave multiple-scattering light model, the dual-lobe silver lining, the 4x4
///        Bayer amortized raymarch with a reprojected history and the ground cloud-shadow map.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** The periodic noise kernels, the Beer-Powder / HG / multiple
///     scattering references, the height envelope, the shell intersection, the Bayer schedule and the
///     `ViewProj` inverse are pure value math (`VolumetricCloudMath.h` + the public header), so a cook /
///     server / headless process installs this DLL and grades the whole physical model with no `IRHI`.
///   - **The GPU half owns exactly three noise assets, one shadow map, two history targets and its
///     pipelines.** Every external texture it consumes -- the opaque scene's Reverse-Z depth -- arrives as a
///     bare `FRHITextureHandle` in `FCloudRenderDesc`. There is no hidden frame hook: the three recorders
///     write into the CALLER's command list.
///   - **Nothing on the steady-state path uploads.** The noise is produced by compute dispatches, the only
///     host-to-device traffic in the whole module is the 400-byte frame block (`CpuToGpu`, i.e. a `memcpy`
///     into mapped memory) and the history / shadow targets are PRIMED by a recorded clear rather than an
///     upload -- which is why `GetBlockingUploadCount()` never moves because of the clouds.
///   - **The 8-bit shadow map is written by a compute dispatch, and only where the device allows it.**
///     `R8_UNorm` is a storage-image format only with `shaderStorageImageExtendedFormats`; the module probes
///     `FRHICapabilities::bExtendedStorageImageFormats` in `EnsureGpuResources` and, when it is absent,
///     simply never records the shadow pass (the map keeps its primed "full sun" value) instead of creating
///     an illegal pipeline. Both device tracks on a normal desktop GPU support it.
///   - **Zero leaked GPU handles.** Every texture, buffer and pipeline is created in `EnsureGpuResources` /
///     `EnsureHistoryTargets` and destroyed in `ReleaseGpuResources` (idempotent, callable from `Shutdown`
///     or on its own).
#include "VolumetricCloudMath.h"
#include "VolumetricCloudShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <VolumetricCloud/IVolumetricCloud.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace
{

using namespace Maho;
using namespace Maho::CloudDetail;

/// @brief How many `CpuToGpu` frame-block slots the uniform ring owns.
///
/// A ring (not one buffer) because a frame in flight still reads the bytes it was handed: a shallow ring
/// would let the next pass's `memcpy` rewrite a block the previous frame is still consuming.
constexpr std::size_t KCloudFrameBlockSlots = 4;

/// @brief How many ping-pong history targets the temporal reconstruction owns.
constexpr std::size_t KCloudHistoryCount = 2;

/// @brief The dispatch group edge of the volume bake (`local_size = 4 x 4 x 4`).
constexpr std::uint32_t KCloudBakeGroupSize = 4u;

/// @brief The dispatch group edge of the weather / shadow kernels (`local_size = 8 x 8`).
constexpr std::uint32_t KCloudFlatGroupSize = 8u;

/// @brief The anonymous `VolumetricCloud` module: `IModule` lifecycle plus the whole service.
class FVolumetricCloudModule final
	: public IModule
	, public IVolumetricCloudService
{
public:
	FVolumetricCloudModule() = default;
	~FVolumetricCloudModule() override = default;

	FVolumetricCloudModule(const FVolumetricCloudModule&)            = delete;
	FVolumetricCloudModule& operator=(const FVolumetricCloudModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── The CPU half ──────────────────────────────────────────────────────────────────────────
	bool Initialize(const FCloudConfig& InConfig) override;
	void ReleaseResources() override { ReleaseGpuResources(); }
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] bool IsGpuReady() const noexcept override { return bGpuReady; }
	[[nodiscard]] bool IsNoiseBaked() const noexcept override { return bNoiseBaked; }
	[[nodiscard]] FCloudConfig GetConfig() const noexcept override { return Resolved.Config; }
	[[nodiscard]] FVec4 EvaluateNoiseTexelCpu(std::uint32_t Asset, std::uint32_t X, std::uint32_t Y,
		std::uint32_t Z) const override;
	[[nodiscard]] FVec4 EvaluateNoiseFieldCpu(std::uint32_t Asset, FVec3 TileUv) const override;
	[[nodiscard]] bool BakeNoiseCpu(std::uint32_t Asset, std::span<std::uint8_t> Out) const override;
	[[nodiscard]] float EvaluateDensityCpu(FVec3 WorldPos, float TimeSeconds = 0.0f) const override;

	// ── The GPU half ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool RecordNoiseBake(IRHI& Rhi, IRHICommandList& List) override;
	[[nodiscard]] bool RecordCloudShadowPass(IRHI& Rhi, IRHICommandList& List,
		const FCloudRenderDesc& Desc) override;
	[[nodiscard]] bool RecordCloudPass(IRHI& Rhi, IRHICommandList& List,
		const FCloudRenderDesc& Desc) override;

	[[nodiscard]] FRHITextureHandle GetBaseShapeTexture() const noexcept override
	{
		return BaseShapeTexture;
	}
	[[nodiscard]] FRHITextureHandle GetDetailErosionTexture() const noexcept override
	{
		return DetailTexture;
	}
	[[nodiscard]] FRHITextureHandle GetWeatherMapTexture() const noexcept override
	{
		return WeatherTexture;
	}
	[[nodiscard]] FRHITextureHandle GetCloudShadowTexture() const noexcept override
	{
		return ShadowTexture;
	}
	[[nodiscard]] FVec2 GetShadowCenter() const noexcept override { return ShadowCenter; }
	[[nodiscard]] float GetShadowWorldSize() const noexcept override { return ShadowWorldSize; }
	[[nodiscard]] FRHITextureHandle GetCloudHistoryTexture() const noexcept override
	{
		return (HistoryLast < HistoryTextures.size()) ? HistoryTextures[HistoryLast]
													 : FRHITextureHandle{};
	}
	[[nodiscard]] bool BuildGpuFrame(const FCloudRenderDesc& Desc,
		FCloudGpuFrame& OutFrame) const override;
	[[nodiscard]] FCloudStats GetStats() const noexcept override { return Stats; }

private:
	/// @brief Creates (or re-creates) the three noise volumes, the shadow map, the pipelines and the ring.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief Creates (or re-creates at a new extent) the two `R16G16B16A16_SFloat` history targets.
	[[nodiscard]] bool EnsureHistoryTargets(IRHI& Rhi, FRHIExtent2D Extent);

	/// @brief Releases every GPU object (idempotent).
	void ReleaseGpuResources();

	/// @brief Transitions a texture `Undefined -> ColorAttachment`, clears it and leaves it `ShaderRead`.
	void PrimeTexture(IRHICommandList& List, FRHITextureHandle Texture, FRHIExtent2D Extent,
		FRHIClearColor ClearValue);

	/// @brief Fills the frame block from the resolved configuration and the pass description.
	void FillGpuFrame(const FCloudRenderDesc& Desc, FCloudGpuFrame& OutFrame) const noexcept;

	/// @brief Uploads `Frame` into the ring and hands back the slot it landed in.
	[[nodiscard]] FRHIBufferHandle UploadFrameBlock(IRHI& Rhi, const FCloudGpuFrame& Frame);

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	IRHI*           RHI    = nullptr;
	IRenderService* Render = nullptr;

	FResolvedCloudParams Resolved{};

	bool bInitialized     = false;
	bool bGpuReady        = false;
	bool bNoiseBaked      = false;
	bool bShadowSupported = false;
	bool bShadowPrimed    = false;
	bool bHistoryPrimed   = false;
	bool bNoiseWarned     = false;

	// The three noise assets + the ground shadow map.
	FRHITextureHandle BaseShapeTexture{};
	FRHITextureHandle DetailTexture{};
	FRHITextureHandle WeatherTexture{};
	FRHITextureHandle ShadowTexture{};

	// The ping-pong history pair.
	std::array<FRHITextureHandle, KCloudHistoryCount> HistoryTextures{};
	std::array<ERHITextureState, KCloudHistoryCount>  HistoryStates{};
	std::size_t                                       HistoryWrite = 0;
	std::size_t                                       HistoryLast  = 1;
	FRHIExtent2D                                      HistoryExtent{};

	// Pipelines.
	FRHIComputePipelineHandle BakeVolumePipeline{};
	FRHIComputePipelineHandle BakeWeatherPipeline{};
	FRHIComputePipelineHandle ShadowPipeline{};
	FRHIPipelineHandle        RaymarchPipeline{};
	FRHIPipelineHandle        CompositePipeline{};

	std::vector<FRHIBufferHandle> FrameBlocks;
	std::size_t                   FrameCursor = 0;

	// The ground square the shadow map covers (what a terrain / water shader needs to sample it).
	FVec2  ShadowCenter{ 0.0f, 0.0f };
	float  ShadowWorldSize = 9000.0f;

	mutable FCloudStats Stats{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVolumetricCloudModule::Startup(FModuleContext& Context)
{
	if (GetVolumetricCloud() != nullptr)
	{
		MAHO_LOG_ERROR("VolumetricCloud",
			"an IVolumetricCloudService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a cook process installs this DLL and grades the whole CPU
	// reference surface (Beer-Powder, HG, multiple scattering, the envelope, the shell, the Bayer schedule)
	// with no GPU at all.
	RHI    = GetRHI();
	Render = GetRenderService();

	if (!Context.Services.Register<IVolumetricCloudService>(static_cast<IVolumetricCloudService*>(this)))
	{
		MAHO_LOG_ERROR("VolumetricCloud", "the IVolumetricCloudService slot was rejected by the registry");
		return false;
	}

	const FResolvedCloudParams Startup = ResolveConfig(Resolved.Config);
	MAHO_LOG_INFO("VolumetricCloud",
		"installed (shell {:.0f}..{:.0f} m over a {:.0f} km planet, base tile {:.0f} m, detail tile {:.0f} m, "
		"{}^3 + {}^3 + {}^2 noise, shadow {}^2 over {:.0f} m; {} march steps + {} light steps)",
		static_cast<double>(Startup.Config.LayerBottomY), static_cast<double>(Startup.Config.LayerTopY),
		static_cast<double>(Startup.Config.PlanetRadius / 1000.0f),
		static_cast<double>(Startup.Config.BaseShapeTileMetres),
		static_cast<double>(Startup.Config.DetailTileMetres),
		static_cast<unsigned long long>(KCloudBaseShapeResolution),
		static_cast<unsigned long long>(KCloudDetailResolution),
		static_cast<unsigned long long>(KCloudWeatherMapResolution),
		static_cast<unsigned long long>(KCloudShadowMapResolution),
		static_cast<double>(Startup.Config.ShadowWorldSize),
		static_cast<unsigned long long>(Startup.Config.StepCount),
		static_cast<unsigned long long>(Startup.Config.LightStepCount));
	return true;
}

void FVolumetricCloudModule::Shutdown(FModuleContext& Context)
{
	ReleaseGpuResources();
	Shutdown();
	(void)Context.Services.Unregister<IVolumetricCloudService>(static_cast<IVolumetricCloudService*>(this));
	MAHO_LOG_INFO("VolumetricCloud",
		"shut down (three noise volumes, the shadow map, both history targets and every pipeline released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVolumetricCloudModule::Initialize(const FCloudConfig& InConfig)
{
	// A second `Initialize` is a legal re-configuration: the GPU side is released first so a device that
	// went away (or a hot-reloaded renderer) can never leave a stale handle behind.
	ReleaseGpuResources();
	Stats = FCloudStats{};

	Resolved = ResolveConfig(InConfig);
	ShadowCenter = FVec2{ 0.0f, 0.0f };
	ShadowWorldSize = Resolved.Config.ShadowWorldSize;
	bInitialized = true;

	if (RHI == nullptr)
	{
		RHI = GetRHI();
	}
	if (Render == nullptr)
	{
		Render = GetRenderService();
	}
	if (RHI != nullptr && Render != nullptr && Render->IsInitialized())
	{
		if (!EnsureGpuResources())
		{
			MAHO_LOG_ERROR("VolumetricCloud", "the GPU half could not be created; the CPU half stays live");
			ReleaseGpuResources();
		}
	}

	MAHO_LOG_INFO("VolumetricCloud",
		"configured: shell {:.0f}..{:.0f} m ({:.0f} m thick), coverage bias {:+.2f}, extinction {:.4f} /m, "
		"{:.2f} octave multiple scattering (A {:.2f} B {:.2f} C {:.2f}), HG {:.2f}/{:.2f} @ {:.2f}, powder "
		"{:.2f}; gpu {}",
		static_cast<double>(Resolved.Config.LayerBottomY), static_cast<double>(Resolved.Config.LayerTopY),
		static_cast<double>(Resolved.Thickness), static_cast<double>(Resolved.Config.CoverageBias),
		static_cast<double>(Resolved.Config.DensityScale),
		static_cast<double>(Resolved.Config.MultiScatter.Octaves),
		static_cast<double>(Resolved.Config.MultiScatter.A),
		static_cast<double>(Resolved.Config.MultiScatter.B),
		static_cast<double>(Resolved.Config.MultiScatter.C),
		static_cast<double>(Resolved.Config.MultiScatter.ForwardG),
		static_cast<double>(Resolved.Config.MultiScatter.BackG),
		static_cast<double>(Resolved.Config.MultiScatter.ForwardWeight),
		static_cast<double>(Resolved.Config.PowderStrength), bGpuReady ? "ready" : "absent");
	return true;
}

void FVolumetricCloudModule::Shutdown()
{
	ReleaseGpuResources();
	bInitialized = false;
	bNoiseBaked = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU oracle of the bake (what makes a GPU texel comparable instead of merely "not crashing")
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FVec4 FVolumetricCloudModule::EvaluateNoiseTexelCpu(std::uint32_t Asset, std::uint32_t X, std::uint32_t Y,
	std::uint32_t Z) const
{
	switch (Asset)
	{
	case 0u:
		return (X < KCloudBaseShapeResolution && Y < KCloudBaseShapeResolution
				   && Z < KCloudBaseShapeResolution)
			? CloudBaseShapeTexelCpu(X, Y, Z)
			: FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	case 1u:
		return (X < KCloudDetailResolution && Y < KCloudDetailResolution && Z < KCloudDetailResolution)
			? CloudDetailTexelCpu(X, Y, Z)
			: FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	case 2u:
		return (X < KCloudWeatherMapResolution && Y < KCloudWeatherMapResolution)
			? CloudWeatherTexelCpu(X, Y)
			: FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	default:
		return FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	}
}

FVec4 FVolumetricCloudModule::EvaluateNoiseFieldCpu(std::uint32_t Asset, FVec3 TileUv) const
{
	const auto Wrap = [](float Value) noexcept
	{
		const float Frac = Value - std::floor(Value);
		return (Frac < 0.0f) ? (Frac + 1.0f) : Frac;
	};

	switch (Asset)
	{
	case 0u:
		return CloudBaseShapeAtUvCpu(FVec3{ Wrap(TileUv.X), Wrap(TileUv.Y), Wrap(TileUv.Z) });
	case 1u:
		return CloudDetailAtUvCpu(FVec3{ Wrap(TileUv.X), Wrap(TileUv.Y), Wrap(TileUv.Z) });
	case 2u:
		return CloudWeatherAtUvCpu(FVec2{ Wrap(TileUv.X), Wrap(TileUv.Y) });
	default:
		return FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
	}
}

bool FVolumetricCloudModule::BakeNoiseCpu(std::uint32_t Asset, std::span<std::uint8_t> Out) const
{
	switch (Asset)
	{
	case 0u:
		return BuildBaseShapeNoiseCpu(Out);
	case 1u:
		return BuildDetailNoiseCpu(Out);
	case 2u:
		return BuildWeatherMapCpu(Out);
	default:
		return false;
	}
}

float FVolumetricCloudModule::EvaluateDensityCpu(FVec3 WorldPos, float TimeSeconds) const
{
	// The height fraction is a RADIUS through the shell, not a plain Y: the layer is a spherical shell, so a
	// point 40 km away is very slightly lower in it than a point directly overhead.
	const FVec3 Center{ 0.0f, Resolved.PlanetCenterY, 0.0f };
	const FVec3 Radial{ WorldPos.X - Center.X, WorldPos.Y - Center.Y, WorldPos.Z - Center.Z };
	const float HeightFraction = CloudSaturate((Radial.Length() - Resolved.InnerRadius)
		* Resolved.InvThickness);
	if (!(HeightFraction > 0.0f) || !(HeightFraction < 1.0f))
	{
		return 0.0f;
	}

	// The wind advection the shader applies to the weather map, in tile units.
	const float Tile = (Resolved.Config.WeatherTileMetres > 1.0f) ? Resolved.Config.WeatherTileMetres
																 : 1.0f;
	const FVec2 WeatherOffset{ (Resolved.WindDirection.X * Resolved.Config.WindSpeed * TimeSeconds) / Tile,
		(Resolved.WindDirection.Y * Resolved.Config.WindSpeed * TimeSeconds) / Tile };

	const FCloudNoiseValues Noise = CloudSampleNoiseValuesCpu(Resolved, WorldPos, WeatherOffset);
	return CloudDensityAtCpu(Resolved, Noise, HeightFraction);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVolumetricCloudModule::EnsureGpuResources()
{
	if (bGpuReady)
	{
		return true;
	}
	if (RHI == nullptr || Render == nullptr || !Render->IsInitialized())
	{
		return false;
	}
	IRHI& Rhi = *RHI;

	// ── 0) Which shadow path is legal on this device? ─────────────────────────────────────────────
	// `R8_UNorm` is a storage-image format only with `shaderStorageImageExtendedFormats`. Without it the
	// map is still created (and primed to "full sun"), the dispatch is simply never recorded -- a legal
	// pipeline is better than an illegal one plus a validation error.
	const FRHICapabilities& Caps = Rhi.GetCapabilities();
	bShadowSupported = Caps.bExtendedStorageImageFormats && Resolved.Config.bEnableShadowMap;

	// ── 1) The three noise assets ────────────────────────────────────────────────────────────────
	FRHITextureDesc BaseDesc{};
	BaseDesc.Width = KCloudBaseShapeResolution;
	BaseDesc.Height = KCloudBaseShapeResolution;
	BaseDesc.Depth = KCloudBaseShapeResolution;
	BaseDesc.MipLevels = 1;
	BaseDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
	BaseDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::Storage
		| ERHITextureUsage::TransferDst;
	BaseDesc.Dimension = ERHITextureDimension::Texture3D;
	BaseDesc.DebugName = "Cloud.BaseShapeNoise3D";
	BaseShapeTexture = Rhi.CreateTexture(BaseDesc);

	FRHITextureDesc DetailDesc = BaseDesc;
	DetailDesc.Width = KCloudDetailResolution;
	DetailDesc.Height = KCloudDetailResolution;
	DetailDesc.Depth = KCloudDetailResolution;
	DetailDesc.DebugName = "Cloud.DetailErosionNoise3D";
	DetailTexture = Rhi.CreateTexture(DetailDesc);

	FRHITextureDesc WeatherDesc{};
	WeatherDesc.Width = KCloudWeatherMapResolution;
	WeatherDesc.Height = KCloudWeatherMapResolution;
	WeatherDesc.MipLevels = 1;
	WeatherDesc.Format = ERHIFormat::R8G8B8A8_UNorm;
	WeatherDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::Storage
		| ERHITextureUsage::TransferDst;
	WeatherDesc.DebugName = "Cloud.WeatherMap2D";
	WeatherTexture = Rhi.CreateTexture(WeatherDesc);

	if (!BaseShapeTexture.IsValid() || !DetailTexture.IsValid() || !WeatherTexture.IsValid())
	{
		MAHO_LOG_ERROR("VolumetricCloud",
			"the {}^3 / {}^3 / {}^2 noise assets could not be created",
			static_cast<unsigned long long>(KCloudBaseShapeResolution),
			static_cast<unsigned long long>(KCloudDetailResolution),
			static_cast<unsigned long long>(KCloudWeatherMapResolution));
		return false;
	}

	// ── 2) The ground shadow map (`R8_UNorm`) ────────────────────────────────────────────────────
	// `ColorAttachment` is what lets the module PRIME the map with a recorded clear instead of an init-time
	// upload: `1.0` == the sun reaches the ground, which is the correct value before the first dispatch.
	FRHITextureDesc ShadowDesc{};
	ShadowDesc.Width = KCloudShadowMapResolution;
	ShadowDesc.Height = KCloudShadowMapResolution;
	ShadowDesc.MipLevels = 1;
	ShadowDesc.Format = ERHIFormat::R8_UNorm;
	ShadowDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::ColorAttachment
		| ERHITextureUsage::TransferDst
		| (bShadowSupported ? ERHITextureUsage::Storage : ERHITextureUsage::None);
	ShadowDesc.DebugName = "Cloud.ShadowMap";
	ShadowTexture = Rhi.CreateTexture(ShadowDesc);
	if (!ShadowTexture.IsValid())
	{
		MAHO_LOG_ERROR("VolumetricCloud", "the {}x{} R8 shadow map could not be created",
			static_cast<unsigned long long>(KCloudShadowMapResolution),
			static_cast<unsigned long long>(KCloudShadowMapResolution));
		return false;
	}
	bShadowPrimed = false;

	// ── 3) The per-frame uniform ring (`CpuToGpu`: a `memcpy`, never a blocking upload) ───────────
	// The generated size, not sizeof: the ring stride IS the block the shader declares.
	const std::uint64_t BlockBytes = static_cast<std::uint64_t>(KCloudFrameBlockBytes);
	for (std::size_t Slot = 0; Slot < KCloudFrameBlockSlots; ++Slot)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = BlockBytes;
		BlockDesc.Usage = ERHIBufferUsage::Uniform;
		BlockDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Cloud.FrameBlock";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("VolumetricCloud", "the frame-block ring could not be created");
			return false;
		}
		FrameBlocks.push_back(Block);
	}

	// ── 4) The GLSL -> SPIR-V bridge (the shader-program library owns it; this plugin never sees a
	//       GLSL compiler) ───────────────────────────────────────────────────────────────────────────
	std::vector<std::uint32_t> BakeVolumeSpirv;
	std::vector<std::uint32_t> BakeWeatherSpirv;
	std::vector<std::uint32_t> ShadowSpirv;
	std::vector<std::uint32_t> FullscreenVertexSpirv;
	std::vector<std::uint32_t> RaymarchSpirv;
	std::vector<std::uint32_t> CompositeSpirv;
	IShaderProgramLibrary* ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR("VolumetricCloud",
			"the cloud stages cannot be acquired: no IShaderProgramLibrary is installed");
		return false;
	}
	if (!ShaderLib->AcquireGlslStage(VolumetricCloudShaders::BuildBakeVolumeGlsl(),
			EShaderStageType::Compute, "Cloud.BakeVolume", BakeVolumeSpirv)
		|| !ShaderLib->AcquireGlslStage(VolumetricCloudShaders::BuildWeatherGlsl(),
			EShaderStageType::Compute, "Cloud.BakeWeather", BakeWeatherSpirv)
		|| !ShaderLib->AcquireGlslStage(VolumetricCloudShaders::KCloudFullscreenVertexGlsl,
			EShaderStageType::Vertex, "Cloud.FullscreenVertex", FullscreenVertexSpirv)
		|| !ShaderLib->AcquireGlslStage(VolumetricCloudShaders::BuildRaymarchGlsl(),
			EShaderStageType::Fragment, "Cloud.Raymarch", RaymarchSpirv)
		|| !ShaderLib->AcquireGlslStage(VolumetricCloudShaders::BuildCompositeGlsl(),
			EShaderStageType::Fragment, "Cloud.Composite", CompositeSpirv))
	{
		MAHO_LOG_ERROR("VolumetricCloud", "one of the four cloud stages failed to compile to SPIR-V");
		return false;
	}
	if (bShadowSupported
		&& !ShaderLib->AcquireGlslStage(VolumetricCloudShaders::BuildShadowGlsl(),
			EShaderStageType::Compute, "Cloud.CloudShadow", ShadowSpirv))
	{
		MAHO_LOG_ERROR("VolumetricCloud", "the ground cloud-shadow kernel failed to compile to SPIR-V");
		return false;
	}

	// ── 5) The two bake kernels ──────────────────────────────────────────────────────────────────
	FRHIComputePipelineDesc BakeVolumeDesc{};
	BakeVolumeDesc.ComputeSpirv = std::span<const std::uint32_t>(BakeVolumeSpirv.data(),
		BakeVolumeSpirv.size());
	BakeVolumeDesc.PushConstantBytes = KCloudBakePushConstantBytes;
	BakeVolumeDesc.StorageImageBindingCount = 1; // 16 = the volume
	BakeVolumeDesc.DebugName = "Cloud.BakeVolume";
	BakeVolumePipeline = Rhi.CreateComputePipeline(BakeVolumeDesc);

	FRHIComputePipelineDesc BakeWeatherDesc{};
	BakeWeatherDesc.ComputeSpirv = std::span<const std::uint32_t>(BakeWeatherSpirv.data(),
		BakeWeatherSpirv.size());
	BakeWeatherDesc.PushConstantBytes = KCloudWeatherPushConstantBytes;
	BakeWeatherDesc.StorageImageBindingCount = 1; // 16 = the weather map
	BakeWeatherDesc.DebugName = "Cloud.BakeWeather";
	BakeWeatherPipeline = Rhi.CreateComputePipeline(BakeWeatherDesc);

	// ── 6) The ground shadow kernel ─────────────────────────────────────────────────────────────
	if (bShadowSupported)
	{
		FRHIComputePipelineDesc ShadowPassDesc{};
		ShadowPassDesc.ComputeSpirv = std::span<const std::uint32_t>(ShadowSpirv.data(),
			ShadowSpirv.size());
		ShadowPassDesc.PushConstantBytes = KCloudShadowPushConstantBytes;
		ShadowPassDesc.UniformBindingCount = KCloudFrameUniformBindingCount; // 0 = the frame block
		ShadowPassDesc.SampledTextureBindingCount = 3; // 4 / 5 / 6 = the three noise assets
		ShadowPassDesc.StorageImageBindingCount = 1;   // 16 = the R8 shadow map
		ShadowPassDesc.DebugName = "Cloud.CloudShadow";
		ShadowPipeline = Rhi.CreateComputePipeline(ShadowPassDesc);
		if (!ShadowPipeline.IsValid())
		{
			MAHO_LOG_ERROR("VolumetricCloud", "the ground cloud-shadow pipeline could not be created");
			return false;
		}
	}

	// ── 7) The raymarch stage (into the history, no depth attachment of its own) ────────────────
	FRHIGraphicsPipelineDesc RaymarchDesc{};
	RaymarchDesc.VertexSpirv = std::span<const std::uint32_t>(FullscreenVertexSpirv.data(),
		FullscreenVertexSpirv.size());
	RaymarchDesc.FragmentSpirv = std::span<const std::uint32_t>(RaymarchSpirv.data(),
		RaymarchSpirv.size());
	// NO vertex input at all: the fullscreen triangle is decoded from `gl_VertexIndex`.
	RaymarchDesc.VertexBindings = std::span<const FRHIVertexBinding>();
	RaymarchDesc.VertexAttributes = std::span<const FRHIVertexAttribute>();
	RaymarchDesc.ColorFormat = ERHIFormat::R16G16B16A16_SFloat;
	// No depth attachment: the Reverse-Z gate is a SAMPLED read of the caller's depth, never a test, because
	// a volume has no surface to test against -- the march simply stops at the scene distance.
	RaymarchDesc.DepthFormat = ERHIFormat::Unknown;
	RaymarchDesc.PushConstantBytes = 0u;
	RaymarchDesc.UniformBindingCount = KCloudFrameUniformBindingCount; // 0 = the frame block
	RaymarchDesc.SampledTextureBindingCount = 5; // 4..8 = base / detail / weather / depth / history
	RaymarchDesc.CullMode = ERHICullMode::None;
	RaymarchDesc.bDepthTest = false;
	RaymarchDesc.bDepthWrite = false;
	RaymarchDesc.DebugName = "Cloud.Raymarch";
	RaymarchPipeline = Rhi.CreateGraphicsPipeline(RaymarchDesc);

	// ── 8) The composite stage (history -> the caller's colour target) ──────────────────────────
	FRHIGraphicsPipelineDesc CompositeDesc{};
	CompositeDesc.VertexSpirv = std::span<const std::uint32_t>(FullscreenVertexSpirv.data(),
		FullscreenVertexSpirv.size());
	CompositeDesc.FragmentSpirv = std::span<const std::uint32_t>(CompositeSpirv.data(),
		CompositeSpirv.size());
	CompositeDesc.VertexBindings = std::span<const FRHIVertexBinding>();
	CompositeDesc.VertexAttributes = std::span<const FRHIVertexAttribute>();
	CompositeDesc.ColorFormat = Resolved.Config.ColorFormat;
	CompositeDesc.DepthFormat = ERHIFormat::Unknown;
	CompositeDesc.PushConstantBytes = 0u;
	CompositeDesc.UniformBindingCount = KCloudFrameUniformBindingCount; // 0 = the frame block
	CompositeDesc.SampledTextureBindingCount = 1; // 4 = the history
	CompositeDesc.CullMode = ERHICullMode::None;
	CompositeDesc.bDepthTest = false;
	CompositeDesc.bDepthWrite = false;
	// The history is PREMULTIPLIED (radiance already weighted by coverage), so `One / OneMinusSrcAlpha` is
	// the only blend that composes it over the caller's target without double-multiplying the alpha.
	CompositeDesc.BlendMode = ERHIBlendModeType::PremultipliedAlpha;
	CompositeDesc.DebugName = "Cloud.Composite";
	CompositePipeline = Rhi.CreateGraphicsPipeline(CompositeDesc);

	if (!BakeVolumePipeline.IsValid() || !BakeWeatherPipeline.IsValid()
		|| !RaymarchPipeline.IsValid() || !CompositePipeline.IsValid())
	{
		MAHO_LOG_ERROR("VolumetricCloud", "one of the cloud pipelines could not be created");
		return false;
	}

	Stats.bShadowMapSupported = bShadowSupported;
	Stats.NoiseBytes = static_cast<std::uint64_t>(KCloudBaseShapeResolution) * KCloudBaseShapeResolution
			* KCloudBaseShapeResolution * KCloudNoiseTexelBytes
		+ static_cast<std::uint64_t>(KCloudDetailResolution) * KCloudDetailResolution
			* KCloudDetailResolution * KCloudNoiseTexelBytes
		+ static_cast<std::uint64_t>(KCloudWeatherMapResolution) * KCloudWeatherMapResolution
			* KCloudNoiseTexelBytes;
	bGpuReady = true;
	++Stats.GpuInitializations;
	return true;
}

bool FVolumetricCloudModule::EnsureHistoryTargets(IRHI& Rhi, FRHIExtent2D Extent)
{
	if (Extent.Width == 0u || Extent.Height == 0u)
	{
		return false;
	}
	if (HistoryExtent.Width == Extent.Width && HistoryExtent.Height == Extent.Height
		&& HistoryTextures[0].IsValid() && HistoryTextures[1].IsValid())
	{
		return true;
	}

	// A resolution change invalidates the whole history: releasing the pair first means the old extent can
	// never be sampled through a new UV scale (which would be a silent ghost, not a visible bug).
	for (FRHITextureHandle& History : HistoryTextures)
	{
		if (History.IsValid())
		{
			Rhi.DestroyTexture(History);
		}
		History = FRHITextureHandle{};
	}

	FRHITextureDesc HistoryDesc{};
	HistoryDesc.Width = Extent.Width;
	HistoryDesc.Height = Extent.Height;
	HistoryDesc.MipLevels = 1;
	// Linear radiance + coverage at half precision: 8 B per pixel is what makes the ping-pong affordable,
	// and every band of the final image comes out of the composite's soft shoulder rather than out of the
	// history's precision.
	HistoryDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
	HistoryDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::ColorAttachment
		| ERHITextureUsage::TransferDst;
	HistoryDesc.DebugName = "Cloud.History";
	HistoryTextures[0] = Rhi.CreateTexture(HistoryDesc);
	HistoryTextures[1] = Rhi.CreateTexture(HistoryDesc);
	if (!HistoryTextures[0].IsValid() || !HistoryTextures[1].IsValid())
	{
		MAHO_LOG_ERROR("VolumetricCloud", "the {}x{} history pair could not be created",
			static_cast<unsigned long long>(Extent.Width),
			static_cast<unsigned long long>(Extent.Height));
		return false;
	}

	for (ERHITextureState& State : HistoryStates)
	{
		State = ERHITextureState::Undefined;
	}
	HistoryExtent = Extent;
	HistoryWrite = 0;
	HistoryLast = 1;
	bHistoryPrimed = false;
	return true;
}

void FVolumetricCloudModule::ReleaseGpuResources()
{
	// Idempotent at ANY point: a partially created set is released exactly like a complete one.
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		if (BakeVolumePipeline.IsValid())
		{
			Rhi.DestroyComputePipeline(BakeVolumePipeline);
		}
		if (BakeWeatherPipeline.IsValid())
		{
			Rhi.DestroyComputePipeline(BakeWeatherPipeline);
		}
		if (ShadowPipeline.IsValid())
		{
			Rhi.DestroyComputePipeline(ShadowPipeline);
		}
		if (RaymarchPipeline.IsValid())
		{
			Rhi.DestroyPipeline(RaymarchPipeline);
		}
		if (CompositePipeline.IsValid())
		{
			Rhi.DestroyPipeline(CompositePipeline);
		}
		for (FRHIBufferHandle& Block : FrameBlocks)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
		}
		for (FRHITextureHandle& History : HistoryTextures)
		{
			if (History.IsValid())
			{
				Rhi.DestroyTexture(History);
			}
			History = FRHITextureHandle{};
		}
		if (BaseShapeTexture.IsValid())
		{
			Rhi.DestroyTexture(BaseShapeTexture);
		}
		if (DetailTexture.IsValid())
		{
			Rhi.DestroyTexture(DetailTexture);
		}
		if (WeatherTexture.IsValid())
		{
			Rhi.DestroyTexture(WeatherTexture);
		}
		if (ShadowTexture.IsValid())
		{
			Rhi.DestroyTexture(ShadowTexture);
		}
	}

	BakeVolumePipeline = FRHIComputePipelineHandle{};
	BakeWeatherPipeline = FRHIComputePipelineHandle{};
	ShadowPipeline = FRHIComputePipelineHandle{};
	RaymarchPipeline = FRHIPipelineHandle{};
	CompositePipeline = FRHIPipelineHandle{};
	BaseShapeTexture = FRHITextureHandle{};
	DetailTexture = FRHITextureHandle{};
	WeatherTexture = FRHITextureHandle{};
	ShadowTexture = FRHITextureHandle{};
	FrameBlocks.clear();
	FrameCursor = 0;
	HistoryExtent = FRHIExtent2D{};
	for (ERHITextureState& State : HistoryStates)
	{
		State = ERHITextureState::Undefined;
	}
	HistoryWrite = 0;
	HistoryLast = 1;
	bNoiseBaked = false;
	bShadowPrimed = false;
	bHistoryPrimed = false;
	bGpuReady = false;
	Stats.bNoiseBaked = false;
	Stats.bShadowMapSupported = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FVolumetricCloudModule::FillGpuFrame(const FCloudRenderDesc& Desc,
	FCloudGpuFrame& OutFrame) const noexcept
{
	const FCloudConfig& Config = Resolved.Config;

	OutFrame.ViewProj = Desc.ViewProj;
	OutFrame.InvViewProj = Desc.InvViewProj;
	OutFrame.PrevViewProj = Desc.PrevViewProj;
	OutFrame.CameraPosition = FVec4{ Desc.CameraPos.X, Desc.CameraPos.Y, Desc.CameraPos.Z,
		Desc.TimeSeconds };

	FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 1.0e-6f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	OutFrame.SunDirection = FVec4{ Sun.X, Sun.Y, Sun.Z,
		(Desc.SunIntensity > 0.0f) ? Desc.SunIntensity : 0.0f };

	OutFrame.LayerParams = FVec4{ Config.LayerBottomY, Config.LayerTopY, Config.WeatherTileMetres,
		Config.DensityScale };
	OutFrame.PlanetParams = FVec4{ Resolved.PlanetCenterY, Resolved.InnerRadius, Resolved.OuterRadius,
		Resolved.InvThickness };
	OutFrame.NoiseParams = FVec4{ Config.BaseShapeTileMetres, Config.DetailTileMetres,
		Config.DetailErosionStrength, Config.CoverageBias };
	OutFrame.ScatterParams = FVec4{ Config.ScatterColor.X, Config.ScatterColor.Y, Config.ScatterColor.Z,
		Config.Absorption };
	OutFrame.MultiScatter = FVec4{ Config.MultiScatter.A, Config.MultiScatter.B, Config.MultiScatter.C,
		static_cast<float>(Config.MultiScatter.Octaves) };
	OutFrame.PhaseParams = FVec4{ Config.MultiScatter.ForwardG, Config.MultiScatter.BackG,
		Config.MultiScatter.ForwardWeight, Config.PowderStrength };
	OutFrame.MarchParams = FVec4{ static_cast<float>(Config.StepCount),
		static_cast<float>(Config.LightStepCount), Config.MaxMarchDistance, Config.AmbientStrength };
	OutFrame.ScreenParams = FVec4{ static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height),
		(Desc.Extent.Width > 0u) ? (1.0f / static_cast<float>(Desc.Extent.Width)) : 0.0f,
		(Desc.Extent.Height > 0u) ? (1.0f / static_cast<float>(Desc.Extent.Height)) : 0.0f };
	OutFrame.ReprojectParams = FVec4{ static_cast<float>(Desc.FrameIndex % KCloudBayerTiles),
		static_cast<float>(KCloudBayerTiles),
		(Desc.bFullResolutionThisFrame || !Config.bTemporalReconstruction) ? 1.0f : 0.0f,
		Config.HistoryClampStrength };
	OutFrame.AmbientParams = FVec4{ Config.AmbientColor.X, Config.AmbientColor.Y, Config.AmbientColor.Z,
		Config.Exposure };
	// The weather map is advected by the wind: the offset is in TILE units, so one full lap costs
	// `WeatherTileMetres / WindSpeed` seconds and the periodic map wraps with no seam.
	const float WindU = (Resolved.WindDirection.X * Config.WindSpeed * Desc.TimeSeconds)
		/ ((Config.WeatherTileMetres > 1.0f) ? Config.WeatherTileMetres : 1.0f);
	const float WindV = (Resolved.WindDirection.Y * Config.WindSpeed * Desc.TimeSeconds)
		/ ((Config.WeatherTileMetres > 1.0f) ? Config.WeatherTileMetres : 1.0f);
	OutFrame.WindParams = FVec4{ WindU, WindV, Config.WindSpeed, Config.bEnableShadowMap ? 1.0f : 0.0f };
}

bool FVolumetricCloudModule::BuildGpuFrame(const FCloudRenderDesc& Desc,
	FCloudGpuFrame& OutFrame) const
{
	if (!bInitialized)
	{
		return false;
	}
	FillGpuFrame(Desc, OutFrame);
	return true;
}

FRHIBufferHandle FVolumetricCloudModule::UploadFrameBlock(IRHI& Rhi, const FCloudGpuFrame& Frame)
{
	if (FrameBlocks.empty())
	{
		return FRHIBufferHandle{};
	}
	const std::size_t Slot = FrameCursor % FrameBlocks.size();
	++FrameCursor;
	const FRHIBufferHandle Block = FrameBlocks[Slot];
	// `CpuToGpu` + `UploadBuffer` is a plain `memcpy` into persistently mapped memory: it never increments
	// the RHI's blocking-upload counter and never waits for the device.
	if (!Rhi.UploadBuffer(Block, std::as_bytes(std::span<const FCloudGpuFrame>(&Frame, 1))))
	{
		return FRHIBufferHandle{};
	}
	return Block;
}

void FVolumetricCloudModule::PrimeTexture(IRHICommandList& List, FRHITextureHandle Texture,
	FRHIExtent2D Extent, FRHIClearColor ClearValue)
{
	// A recorded clear, not an upload: `Undefined -> ColorAttachment` is a legal discard-and-write, so a
	// fresh target costs ZERO host-to-device bytes and the blocking-upload counter never moves.
	List.TransitionTexture(Texture, ERHITextureState::Undefined, ERHITextureState::ColorAttachment);

	FRHIRenderingColorAttachment Attachment{};
	Attachment.Texture = Texture;
	Attachment.LoadOp = ERHILoadOp::Clear;
	Attachment.StoreOp = ERHIStoreOp::Store;
	Attachment.ClearValue = ClearValue;

	FRHIRenderingInfo Info{};
	Info.RenderArea = Extent;
	Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Attachment, 1);
	Info.DepthAttachment = nullptr;

	List.BeginRendering(Info);
	List.EndRendering();

	List.TransitionTexture(Texture, ERHITextureState::ColorAttachment, ERHITextureState::ShaderRead);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Recording
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVolumetricCloudModule::RecordNoiseBake(IRHI& Rhi, IRHICommandList& List)
{
	(void)Rhi;
	if (!bGpuReady || !BakeVolumePipeline.IsValid() || !BakeWeatherPipeline.IsValid())
	{
		return false;
	}

	// ── 1) The 64^3 base shape ───────────────────────────────────────────────────────────────────
	const ERHITextureState BaseState = bNoiseBaked ? ERHITextureState::ShaderRead
												  : ERHITextureState::Undefined;
	List.TransitionTexture(BaseShapeTexture, BaseState, ERHITextureState::StorageWrite);
	List.BindComputePipeline(BakeVolumePipeline);
	List.BindStorageTexture(0, BaseShapeTexture);
	FCloudBakePush BasePush{};
	BasePush.Resolution = KCloudBaseShapeResolution;
	BasePush.Mode = 0u;
	BasePush.BaseFrequency = static_cast<float>(KCloudBaseShapeFrequency);
	List.PushComputeConstants(BakeVolumePipeline, KCloudBakePushOffset_Resolution,
		KCloudBakePushConstantBytes, &BasePush);
	List.Dispatch((KCloudBaseShapeResolution + KCloudBakeGroupSize - 1u) / KCloudBakeGroupSize,
		(KCloudBaseShapeResolution + KCloudBakeGroupSize - 1u) / KCloudBakeGroupSize,
		(KCloudBaseShapeResolution + KCloudBakeGroupSize - 1u) / KCloudBakeGroupSize);
	List.TransitionTexture(BaseShapeTexture, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);

	// ── 2) The 32^3 detail erosion ──────────────────────────────────────────────────────────────
	List.TransitionTexture(DetailTexture, BaseState, ERHITextureState::StorageWrite);
	List.BindComputePipeline(BakeVolumePipeline);
	List.BindStorageTexture(0, DetailTexture);
	FCloudBakePush DetailPush{};
	DetailPush.Resolution = KCloudDetailResolution;
	DetailPush.Mode = 1u;
	DetailPush.BaseFrequency = static_cast<float>(KCloudDetailFrequency);
	List.PushComputeConstants(BakeVolumePipeline, KCloudBakePushOffset_Resolution,
		KCloudBakePushConstantBytes, &DetailPush);
	List.Dispatch((KCloudDetailResolution + KCloudBakeGroupSize - 1u) / KCloudBakeGroupSize,
		(KCloudDetailResolution + KCloudBakeGroupSize - 1u) / KCloudBakeGroupSize,
		(KCloudDetailResolution + KCloudBakeGroupSize - 1u) / KCloudBakeGroupSize);
	List.TransitionTexture(DetailTexture, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);

	// ── 3) The 256^2 weather map ────────────────────────────────────────────────────────────────
	List.TransitionTexture(WeatherTexture, BaseState, ERHITextureState::StorageWrite);
	List.BindComputePipeline(BakeWeatherPipeline);
	List.BindStorageTexture(0, WeatherTexture);
	FCloudWeatherPush WeatherPush{};
	WeatherPush.Resolution = KCloudWeatherMapResolution;
	WeatherPush.Seed = KCloudWeatherSeed;
	List.PushComputeConstants(BakeWeatherPipeline, KCloudWeatherPushOffset_Resolution,
		KCloudWeatherPushConstantBytes, &WeatherPush);
	List.Dispatch((KCloudWeatherMapResolution + KCloudFlatGroupSize - 1u) / KCloudFlatGroupSize,
		(KCloudWeatherMapResolution + KCloudFlatGroupSize - 1u) / KCloudFlatGroupSize, 1u);
	List.TransitionTexture(WeatherTexture, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);

	bNoiseBaked = true;
	Stats.bNoiseBaked = true;
	++Stats.NoiseBakes;
	return true;
}

bool FVolumetricCloudModule::RecordCloudShadowPass(IRHI& Rhi, IRHICommandList& List,
	const FCloudRenderDesc& Desc)
{
	if (!bGpuReady || !bShadowSupported || !ShadowPipeline.IsValid() || !bNoiseBaked)
	{
		return false;
	}

	// The shadow map is PRIMED with a recorded clear (full sun) the first time it is used, so a consumer
	// that samples it before the first dispatch sees `1.0` instead of uninitialised memory.
	const FRHIExtent2D ShadowExtent{ KCloudShadowMapResolution, KCloudShadowMapResolution };
	if (!bShadowPrimed)
	{
		PrimeTexture(List, ShadowTexture, ShadowExtent, FRHIClearColor{ 1.0f, 1.0f, 1.0f, 1.0f });
		bShadowPrimed = true;
	}

	ShadowWorldSize = (Desc.ShadowWorldSize > 0.0f) ? Desc.ShadowWorldSize
													: Resolved.Config.ShadowWorldSize;
	ShadowCenter = FVec2{ (Desc.ShadowCenter.X != 0.0f) ? Desc.ShadowCenter.X : Desc.CameraPos.X,
		(Desc.ShadowCenter.Y != 0.0f) ? Desc.ShadowCenter.Y : Desc.CameraPos.Z };

	FCloudGpuFrame Frame{};
	FillGpuFrame(Desc, Frame);
	const FRHIBufferHandle Block = UploadFrameBlock(Rhi, Frame);
	if (!Block.IsValid())
	{
		return false;
	}

	List.TransitionTexture(ShadowTexture, ERHITextureState::ShaderRead, ERHITextureState::StorageWrite);

	FCloudShadowPush Push{};
	Push.Center = ShadowCenter;
	Push.WorldSize = (ShadowWorldSize > 1.0f) ? ShadowWorldSize : 1.0f;
	Push.StepCount = Resolved.Config.ShadowStepCount;
	Push.Resolution = KCloudShadowMapResolution;

	List.BindComputePipeline(ShadowPipeline);
	List.BindUniformBuffer(KCloudFrameUniformBinding, Block);
	List.BindSampledTexture(0, BaseShapeTexture, ERHISamplerType::LinearRepeat);
	List.BindSampledTexture(1, DetailTexture, ERHISamplerType::LinearRepeat);
	List.BindSampledTexture(2, WeatherTexture, ERHISamplerType::LinearRepeat);
	List.BindStorageTexture(0, ShadowTexture);
	List.PushComputeConstants(ShadowPipeline, KCloudShadowPushOffset_Square, KCloudShadowPushConstantBytes,
		&Push);
	List.Dispatch((KCloudShadowMapResolution + KCloudFlatGroupSize - 1u) / KCloudFlatGroupSize,
		(KCloudShadowMapResolution + KCloudFlatGroupSize - 1u) / KCloudFlatGroupSize, 1u);

	List.TransitionTexture(ShadowTexture, ERHITextureState::StorageWrite, ERHITextureState::ShaderRead);

	++Stats.ShadowPasses;
	return true;
}

bool FVolumetricCloudModule::RecordCloudPass(IRHI& Rhi, IRHICommandList& List,
	const FCloudRenderDesc& Desc)
{
	if (!bGpuReady || !RaymarchPipeline.IsValid() || !CompositePipeline.IsValid())
	{
		return false;
	}
	if (!Desc.ColorTarget.IsValid() || Desc.Extent.Width == 0u || Desc.Extent.Height == 0u)
	{
		return false;
	}
	// The noise bake is what the whole march reads: a pass before it would march an uninitialised volume.
	if (!bNoiseBaked)
	{
		if (!bNoiseWarned)
		{
			bNoiseWarned = true;
			MAHO_LOG_WARN("VolumetricCloud",
				"RecordCloudPass was called before RecordNoiseBake: the noise volumes are still in their "
				"initial layout, so this pass is skipped (bake once at scene load)");
		}
		return false;
	}
	if (!EnsureHistoryTargets(Rhi, Desc.Extent))
	{
		return false;
	}
	if (!Desc.SceneDepthTexture.IsValid())
	{
		return false;
	}

	const FRHIExtent2D Extent = Desc.Extent;
	if (!bHistoryPrimed)
	{
		for (std::size_t Index = 0; Index < HistoryTextures.size(); ++Index)
		{
			PrimeTexture(List, HistoryTextures[Index], Extent, FRHIClearColor{ 0.0f, 0.0f, 0.0f, 0.0f });
			HistoryStates[Index] = ERHITextureState::ShaderRead;
		}
		bHistoryPrimed = true;
	}

	FCloudGpuFrame Frame{};
	FillGpuFrame(Desc, Frame);
	// The scene depth is sampled by the raymarch, so it must be readable while the pass records.
	const FRHIBufferHandle Block = UploadFrameBlock(Rhi, Frame);
	if (!Block.IsValid())
	{
		return false;
	}

	const std::size_t WriteIndex = HistoryWrite;
	const std::size_t ReadIndex  = HistoryLast;

	// ── 1) The raymarch into the write history ──────────────────────────────────────────────────
	List.TransitionTexture(HistoryTextures[WriteIndex], HistoryStates[WriteIndex],
		ERHITextureState::ColorAttachment);
	HistoryStates[WriteIndex] = ERHITextureState::ColorAttachment;

	FRHIRenderingColorAttachment HistoryAttachment{};
	HistoryAttachment.Texture = HistoryTextures[WriteIndex];
	HistoryAttachment.LoadOp = ERHILoadOp::DontCare;
	HistoryAttachment.StoreOp = ERHIStoreOp::Store;
	HistoryAttachment.ClearValue = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 0.0f };

	FRHIRenderingInfo RaymarchInfo{};
	RaymarchInfo.RenderArea = Extent;
	RaymarchInfo.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&HistoryAttachment, 1);
	RaymarchInfo.DepthAttachment = nullptr;

	List.BeginRendering(RaymarchInfo);
	List.BindPipeline(RaymarchPipeline);
	List.BindUniformBuffer(KCloudFrameUniformBinding, Block);
	List.BindSampledTexture(0, BaseShapeTexture, ERHISamplerType::LinearRepeat);
	List.BindSampledTexture(1, DetailTexture, ERHISamplerType::LinearRepeat);
	List.BindSampledTexture(2, WeatherTexture, ERHISamplerType::LinearRepeat);
	// `NearestClamp` for the depth: a hardware bilinear tap across a silhouette would invent a distance that
	// exists nowhere, and the march would stop in mid air. One exact texel is the honest read.
	List.BindSampledTexture(3, Desc.SceneDepthTexture, ERHISamplerType::NearestClamp);
	List.BindSampledTexture(4, HistoryTextures[ReadIndex], ERHISamplerType::LinearClamp);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width), static_cast<float>(Extent.Height));
	List.SetScissor(0, 0, Extent.Width, Extent.Height);
	List.Draw(3u);
	List.EndRendering();

	List.TransitionTexture(HistoryTextures[WriteIndex], ERHITextureState::ColorAttachment,
		ERHITextureState::ShaderRead);
	HistoryStates[WriteIndex] = ERHITextureState::ShaderRead;

	// ── 2) The composite into the caller's target ───────────────────────────────────────────────
	List.TransitionTexture(Desc.ColorTarget, Desc.ColorCurrentState,
		ERHITextureState::ColorAttachment);

	FRHIRenderingColorAttachment ColorAttachment{};
	ColorAttachment.Texture = Desc.ColorTarget;
	ColorAttachment.LoadOp = Desc.bClearColor ? ERHILoadOp::Clear : ERHILoadOp::Load;
	ColorAttachment.StoreOp = ERHIStoreOp::Store;
	ColorAttachment.ClearValue = Desc.ClearColor;

	FRHIRenderingInfo CompositeInfo{};
	CompositeInfo.RenderArea = Extent;
	CompositeInfo.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
	CompositeInfo.DepthAttachment = nullptr;

	List.BeginRendering(CompositeInfo);
	List.BindPipeline(CompositePipeline);
	List.BindUniformBuffer(KCloudFrameUniformBinding, Block);
	List.BindSampledTexture(0, HistoryTextures[WriteIndex], ERHISamplerType::LinearClamp);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width), static_cast<float>(Extent.Height));
	List.SetScissor(0, 0, Extent.Width, Extent.Height);
	List.Draw(3u);
	List.EndRendering();

	// ── 3) The ping-pong swap: next frame writes what this frame read ───────────────────────────
	HistoryLast = WriteIndex;
	HistoryWrite = ReadIndex;

	++Stats.CloudPasses;
	if (Desc.bFullResolutionThisFrame || !Resolved.Config.bTemporalReconstruction)
	{
		++Stats.FullResolutionFrames;
		Stats.MarchPixelsLastFrame = static_cast<std::uint64_t>(Extent.Width) * Extent.Height;
	}
	else
	{
		++Stats.AmortizedFrames;
		Stats.MarchPixelsLastFrame = static_cast<std::uint64_t>(Extent.Width) * Extent.Height
			/ KCloudBayerTiles;
	}
	return true;
}

} // namespace

// No runtime dependency: the CPU reference is pure value math, every external texture arrives as a plain
// handle and every GPU object is created only when the host calls `Initialize`.
static constexpr const char* KVolumetricCloudDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FVolumetricCloudModule, "VolumetricCloud", KVolumetricCloudDependencies)
