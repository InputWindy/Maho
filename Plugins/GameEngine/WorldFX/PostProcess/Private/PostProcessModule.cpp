/// @file
/// @brief Anonymous `PostProcess.dll`: the 5-level Jimenez Bloom, the GPU 64-bin histogram auto
///        exposure, the AgX / ACES / Reinhard tone mappers, the fantasy Lift/Gamma/Gain grade, the IGN
///        dither and FXAA 3.11 Quality.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** `EvaluateAgxCpu`, `EvaluateAcesCpu`,
///     `EvaluateBloomSoftKneeCpu`, `ComputeLogLuminanceBinCpu`, `ComputeAverageLogLuminanceCpu` and
///     `ComputeExposureFromHistogramCpu` are pure value math, so a cook / server / headless process
///     installs this DLL and grades the whole colour pipeline with no `IRHI` at all.
///   - **The GPU chain is explicit recording, not a hidden frame hook.** `RecordPostProcess` records
///     into the CALLER's command list. The `PostProcess`-stage feature (`PostProcess.Chain`) is a thin
///     adapter over the SAME record function, so the frame-graph path and the explicit path cannot
///     drift -- which is exactly the `Atmosphere.ApplyFog` contract.
///   - **Nothing on this path ever blocks.** The parameter ring is `CpuToGpu` (a `memcpy`), the Bloom
///     pyramid and the two buffers are written by compute dispatches, and the exposure is read by the
///     tone-map draw in the SAME command list. The two blocking uploads in the whole module are the
///     zeroed histogram and the 1x1 black fallback, both at `Initialize`.
///   - **Zero leaked GPU handles.** Every texture and buffer is created in `Initialize` /
///     `EnsureGpuResources` and destroyed in `ReleaseGpuResources` (idempotent, callable from either the
///     feature's teardown or `Shutdown`). The pipelines come out of the RENDERER's PSO cache, so they are
///     cleared here and released there.
#include "PostProcessMath.h"
#include "PostProcessShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <PostProcess/IPostProcess.h>
#include <Render/IRender.h>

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

/// @brief How many `CpuToGpu` parameter slots the uniform ring owns.
///
/// A ring (not one buffer) because a frame in flight still reads the bytes it was handed: the GPU sees
/// the block at submit time, so a shallow ring would let the next frame's `memcpy` rewrite a block the
/// previous frame is still consuming.
constexpr std::size_t KPostProcessParamSlots = 8;

/// @brief The byte size of one parameter block, rounded to a comfortable UBO alignment.
constexpr std::uint64_t KPostProcessParamBytes = 256u;

/// @brief How many distinct LDR output formats the lazy graphics pipelines cache.
constexpr std::size_t KPipelineVariants = 4;

/// @brief How many of the five pyramid levels get a progressive-upsample texture.
///
/// `Mip 4` is the coarsest downsample and becomes the BASE of the up chain, so it needs no accumulated
/// peer: 4 upsample steps is exactly the `Pass 6..9` the plan specifies.
constexpr std::uint32_t KUpsampleMipCount = Maho::KBloomMipCount - 1u;

/// @brief One lazily created fullscreen graphics pipeline keyed by its color format.
struct FFullscreenPipeline
{
	Maho::ERHIFormat         ColorFormat = Maho::ERHIFormat::Unknown;
	Maho::FRHIPipelineHandle Pipeline{};
};

/// @brief The `PostProcess`-stage adapter: the whole chain, recorded from a frame-graph pass.
class FPostProcessModule;

class FPostProcessFeature final : public Maho::IRenderFeature
{
public:
	explicit FPostProcessFeature(FPostProcessModule& InOwner) noexcept;

	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "PostProcess.Chain";
	}

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::PostProcess;
	}

	bool InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI) override;
	void ReleaseResources(Maho::IRHI& RHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FPostProcessModule& Owner;
};

/// @brief The anonymous `PostProcess` module: `IModule` lifecycle plus the whole service.
class FPostProcessModule final
	: public Maho::IModule
	, public Maho::IPostProcessService
{
public:
	FPostProcessModule();
	~FPostProcessModule() override;

	FPostProcessModule(const FPostProcessModule&)            = delete;
	FPostProcessModule& operator=(const FPostProcessModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── The CPU reference half ────────────────────────────────────────────────────────────────
	[[nodiscard]] Maho::FVec3 EvaluateAgxCpu(const Maho::FVec3& LinearColor) const override;
	[[nodiscard]] Maho::FVec3 EvaluateAcesCpu(const Maho::FVec3& LinearColor) const override;
	[[nodiscard]] Maho::FVec3 EvaluateReinhardCpu(const Maho::FVec3& LinearColor,
		float WhitePoint) const override;
	[[nodiscard]] Maho::FVec3 EvaluateBloomSoftKneeCpu(const Maho::FVec3& HdrColor, float Threshold,
		float Knee) const override;
	[[nodiscard]] std::uint32_t ComputeLogLuminanceBinCpu(float Luminance, float MinLogLuminance,
		float MaxLogLuminance, std::uint32_t BinCount) const override;
	[[nodiscard]] bool ComputeAverageLogLuminanceCpu(std::span<const std::uint32_t> Bins,
		float MinLogLuminance, float MaxLogLuminance, float LowPercent, float HighPercent,
		float& OutAverageLogLuminance) const override;
	[[nodiscard]] float ComputeExposureFromHistogramCpu(std::span<const std::uint32_t> Bins,
		const Maho::FPostProcessParams& InParams) const override;
	[[nodiscard]] Maho::FVec3 ComputeWhiteBalanceCpu(float Kelvin, float Tint) const override;

	// ── The GPU half ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool Initialize(const Maho::FPostProcessConfig& InConfig) override;
	void               Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	void SetParams(const Maho::FPostProcessParams& InParams) override
	{
		Params = InParams;
	}
	[[nodiscard]] Maho::FPostProcessParams GetParams() const noexcept override
	{
		return Params;
	}

	[[nodiscard]] bool RecordPostProcess(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
		const Maho::FPostProcessFrameDesc& Desc) override;

	void SetFrameDesc(const Maho::FPostProcessFrameDesc& Frame) override
	{
		CurrentFrame = Frame;
		bFrameValid  = true;
	}

	[[nodiscard]] Maho::FRHITextureHandle GetBloomMip(std::uint32_t Mip) const noexcept override
	{
		return (Mip < Maho::KBloomMipCount) ? BloomDown[Mip] : Maho::FRHITextureHandle{};
	}
	[[nodiscard]] Maho::FRHITextureHandle GetBloomUpsampleMip(std::uint32_t Mip) const noexcept override
	{
		return (Mip < KUpsampleMipCount) ? BloomUp[Mip] : Maho::FRHITextureHandle{};
	}
	[[nodiscard]] Maho::FRHIBufferHandle GetHistogramBuffer() const noexcept override
	{
		return HistogramBuffer;
	}
	[[nodiscard]] Maho::FRHIBufferHandle GetExposureBuffer() const noexcept override
	{
		return ExposureBuffer;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetLdrIntermediate() const noexcept override
	{
		return LdrIntermediate;
	}
	[[nodiscard]] std::uint32_t GetBloomWidth(std::uint32_t Mip) const noexcept override
	{
		return (Mip < Maho::KBloomMipCount) ? BloomWidth[Mip] : 0u;
	}
	[[nodiscard]] std::uint32_t GetBloomHeight(std::uint32_t Mip) const noexcept override
	{
		return (Mip < Maho::KBloomMipCount) ? BloomHeight[Mip] : 0u;
	}
	[[nodiscard]] std::uint32_t GetWidth() const noexcept override
	{
		return Width;
	}
	[[nodiscard]] std::uint32_t GetHeight() const noexcept override
	{
		return Height;
	}
	[[nodiscard]] Maho::FPostProcessStats GetStats() const noexcept override
	{
		return Stats;
	}
	[[nodiscard]] Maho::FPostProcessConfig GetConfig() const noexcept override
	{
		return Config;
	}

	/// @brief The SAME teardown the feature performs; idempotent and safe at any time.
	void ReleaseGpuResources(Maho::IRHI& Rhi);

	/// @brief The feature's `PostProcess` contribution (the whole chain, in one RDG pass).
	void SetupFramePasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv);

private:
	/// @brief Clamps `Config` into every documented hardware / format bound.
	void NormalizeConfig(const Maho::FPostProcessConfig& InConfig);

	/// @brief Re-probes `GetRHI()` / `GetRenderService()` and registers the feature when one appears.
	void RebindOptionalServices();

	/// @brief Creates the pyramid / intermediate for `InWidth` x `InHeight` (re-creating on resize).
	[[nodiscard]] bool EnsureGpuResources(std::uint32_t InWidth, std::uint32_t InHeight);

	/// @brief Creates the size-independent half: the two buffers, the fallback and the pipelines.
	[[nodiscard]] bool EnsureStaticResources();

	/// @brief Fills `Out` from `Params` and this frame's `Desc`.
	void FillGpuParams(const Maho::FPostProcessFrameDesc& Desc,
		Maho::FPostProcessGpuParams& Out) const noexcept;

	/// @brief Uploads the parameter block into the ring and returns the slot it landed in.
	[[nodiscard]] Maho::FRHIBufferHandle AcquireParamBlock(const Maho::FPostProcessFrameDesc& Desc,
		bool bInitializeExposure);

	/// @brief Lazily creates the fullscreen graphics pipeline for `(ColorFormat, FragmentBody)`.
	[[nodiscard]] Maho::FRHIPipelineHandle EnsureFullscreenPipeline(std::span<FFullscreenPipeline> Cache,
		Maho::ERHIFormat ColorFormat, const std::string& FragmentSource, std::uint32_t SampledCount,
		std::uint32_t StorageBufferCount, const char* DebugName);

	/// @brief Records the whole chain; requires `EnsureGpuResources` to have succeeded.
	bool RecordChain(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		const Maho::FPostProcessFrameDesc& Desc);

	/// @brief Records the 1 + 4 + 4 Bloom passes.
	void RecordBloom(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block);
	/// @brief Records the histogram + the adaptation (the exposure buffer ends up `ShaderRead`).
	void RecordExposure(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block);
	/// @brief Records the tone-map draw into `Target`.
	void RecordToneMap(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat, Maho::FRHITextureHandle Bloom);
	/// @brief Records the FXAA draw from `Source` into `Target`.
	void RecordFxaa(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
		Maho::FRHITextureHandle Source, Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat);

	/// @brief Destroys the size-dependent textures only (the pyramid + the intermediate).
	void ReleaseSizeDependent(Maho::IRHI& Rhi);

	/// @brief `BufferBarrier` only when the state actually changes (and remembers the new one).
	static void TransitionBuffer(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Buffer,
		Maho::ERHIBufferState& Cursor, Maho::ERHIBufferState NewState);

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	Maho::IRHI*           RHI    = nullptr;
	Maho::IRenderService* Render = nullptr;
	Maho::FPostProcessConfig Config{};
	Maho::FPostProcessParams Params{};

	bool bInitialized       = false;
	bool bFeatureRegistered = false;
	bool bFrameValid        = false;
	bool bExposureNeedsInit = true;

	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;

	Maho::FRHITextureHandle BloomDown[Maho::KBloomMipCount]{};
	Maho::FRHITextureHandle BloomUp[KUpsampleMipCount]{};
	std::uint32_t           BloomWidth[Maho::KBloomMipCount]{};
	std::uint32_t           BloomHeight[Maho::KBloomMipCount]{};
	bool                    bBloomDownRead[Maho::KBloomMipCount]{};
	bool                    bBloomUpRead[KUpsampleMipCount]{};

	Maho::FRHITextureHandle LdrIntermediate{};
	Maho::ERHITextureState  IntermediateState = Maho::ERHITextureState::Undefined;
	Maho::FRHITextureHandle BlackFallback{};

	Maho::FRHIBufferHandle HistogramBuffer{};
	Maho::FRHIBufferHandle ExposureBuffer{};
	Maho::ERHIBufferState  HistogramState = Maho::ERHIBufferState::Undefined;
	Maho::ERHIBufferState  ExposureState  = Maho::ERHIBufferState::Undefined;

	std::vector<Maho::FRHIBufferHandle> ParamBlocks;
	std::size_t                         ParamCursor = 0;

	Maho::FRHIComputePipelineHandle PrefilterPipeline{};
	Maho::FRHIComputePipelineHandle DownsamplePipeline{};
	Maho::FRHIComputePipelineHandle UpsamplePipeline{};
	Maho::FRHIComputePipelineHandle HistogramPipeline{};
	Maho::FRHIComputePipelineHandle AdaptPipeline{};

	std::array<FFullscreenPipeline, KPipelineVariants> ToneMapVariants{};
	std::array<FFullscreenPipeline, KPipelineVariants> FxaaVariants{};

	Maho::FPostProcessStats     Stats{};
	Maho::FPostProcessFrameDesc CurrentFrame{};

	FPostProcessFeature Feature;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The feature adapter
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FPostProcessFeature::FPostProcessFeature(FPostProcessModule& InOwner) noexcept
	: Owner(InOwner)
{
}

bool FPostProcessFeature::InitializeResources(Maho::IRenderService& Render, Maho::IRHI& Rhi)
{
	// The module owns every GPU object and creates them in `Initialize`, so the feature itself has
	// nothing to allocate here.
	(void)Render;
	(void)Rhi;
	return true;
}

void FPostProcessFeature::ReleaseResources(Maho::IRHI& Rhi)
{
	// Idempotent: the renderer calls this BEFORE the device goes away, which is the only window in
	// which the pyramid and the buffers can be destroyed without leaking a GPU handle.
	Owner.ReleaseGpuResources(Rhi);
}

void FPostProcessFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	Owner.SetupFramePasses(RDG, Adv);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FPostProcessModule::FPostProcessModule()
	: Feature(*this)
{
	ParamBlocks.reserve(KPostProcessParamSlots);
}

FPostProcessModule::~FPostProcessModule() = default;

bool FPostProcessModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetPostProcess() != nullptr)
	{
		MAHO_LOG_ERROR("PostProcess", "an IPostProcessService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a cook process installs this DLL and grades the whole CPU
	// reference surface (the three tone curves, the soft knee, the histogram reduction) with no GPU.
	RebindOptionalServices();

	if (!Context.Services.Register<Maho::IPostProcessService>(
			static_cast<Maho::IPostProcessService*>(this)))
	{
		MAHO_LOG_ERROR("PostProcess", "the IPostProcessService slot was rejected by the service registry");
		return false;
	}

	MAHO_LOG_INFO("PostProcess",
		"installed ({}x{} Bloom pyramid: Karis prefilter + 13-tap downsample + 9-tap tent upsample; "
		"{}x{} log-luminance histogram auto exposure; AgX / ACES / Reinhard tone maps; Lift/Gamma/Gain "
		"+ white balance + vignette + IGN dither; FXAA 3.11); features {}",
		Maho::KBloomMipCount, Maho::KBloomMipCount,
		Maho::KPostProcessHistogramBins, Maho::KPostProcessHistogramBins,
		bFeatureRegistered ? "registered (PostProcess)" : "not registered (no renderer installed)");
	return true;
}

void FPostProcessModule::RebindOptionalServices()
{
	if (RHI == nullptr)
	{
		RHI = Maho::GetRHI();
	}
	if (Render == nullptr)
	{
		Render = Maho::GetRenderService();
	}
	if (Render != nullptr && !bFeatureRegistered)
	{
		bFeatureRegistered = Render->RegisterFeature(&Feature);
		if (!bFeatureRegistered)
		{
			MAHO_LOG_ERROR("PostProcess", "RegisterFeature('{}') was rejected", Feature.GetName());
		}
	}
}

void FPostProcessModule::Shutdown(Maho::FModuleContext& Context)
{
	// ORDER: the GPU objects, then the hosted feature registration, then the service slot itself.
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}

	if (Maho::IRenderService* RenderService = Maho::GetRenderService())
	{
		if (bFeatureRegistered)
		{
			(void)RenderService->UnregisterFeature(&Feature);
		}
	}
	bFeatureRegistered = false;

	(void)Context.Services.Unregister<Maho::IPostProcessService>(
		static_cast<Maho::IPostProcessService*>(this));
	MAHO_LOG_INFO("PostProcess", "shut down (the Bloom pyramid, both buffers and the ring released)");
}

void FPostProcessModule::Shutdown()
{
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	bInitialized = false;
}

bool FPostProcessModule::IsInitialized() const noexcept
{
	return bInitialized;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU reference half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

Maho::FVec3 FPostProcessModule::EvaluateAgxCpu(const Maho::FVec3& LinearColor) const
{
	return Maho::PostProcessDetail::EvaluateAgx(LinearColor);
}

Maho::FVec3 FPostProcessModule::EvaluateAcesCpu(const Maho::FVec3& LinearColor) const
{
	return Maho::PostProcessDetail::EvaluateAces(LinearColor);
}

Maho::FVec3 FPostProcessModule::EvaluateReinhardCpu(const Maho::FVec3& LinearColor,
	float WhitePoint) const
{
	return Maho::PostProcessDetail::EvaluateReinhard(LinearColor, WhitePoint);
}

Maho::FVec3 FPostProcessModule::EvaluateBloomSoftKneeCpu(const Maho::FVec3& HdrColor,
	float Threshold, float Knee) const
{
	return Maho::PostProcessDetail::BloomSoftKnee(HdrColor, Threshold, Knee);
}

std::uint32_t FPostProcessModule::ComputeLogLuminanceBinCpu(float Luminance, float MinLogLuminance,
	float MaxLogLuminance, std::uint32_t BinCount) const
{
	return Maho::PostProcessDetail::LogLuminanceBin(Luminance, MinLogLuminance, MaxLogLuminance,
		BinCount);
}

bool FPostProcessModule::ComputeAverageLogLuminanceCpu(std::span<const std::uint32_t> Bins,
	float MinLogLuminance, float MaxLogLuminance, float LowPercent, float HighPercent,
	float& OutAverageLogLuminance) const
{
	return Maho::PostProcessDetail::AverageLogLuminance(Bins, MinLogLuminance, MaxLogLuminance,
		LowPercent, HighPercent, OutAverageLogLuminance);
}

float FPostProcessModule::ComputeExposureFromHistogramCpu(std::span<const std::uint32_t> Bins,
	const Maho::FPostProcessParams& InParams) const
{
	return Maho::PostProcessDetail::ExposureFromHistogram(Bins, InParams);
}

Maho::FVec3 FPostProcessModule::ComputeWhiteBalanceCpu(float Kelvin, float Tint) const
{
	return Maho::PostProcessDetail::WhiteBalance(Kelvin, Tint);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPostProcessModule::NormalizeConfig(const Maho::FPostProcessConfig& InConfig)
{
	Config = InConfig;
	Config.Params.BloomThreshold = (std::max)(0.0f, Config.Params.BloomThreshold);
	Config.Params.BloomKnee      = (std::max)(0.0f, Config.Params.BloomKnee);
	Config.Params.BloomIntensity = (std::max)(0.0f, Config.Params.BloomIntensity);
	Config.Params.BloomRadius    = (std::max)(0.0f, (std::min)(Config.Params.BloomRadius, 8.0f));
	Config.Params.KeyValue       = (std::max)(Config.Params.KeyValue, 1.0e-4f);
	Config.Params.LowPercent     = (std::max)(0.0f, (std::min)(Config.Params.LowPercent, 0.99f));
	Config.Params.HighPercent    = (std::max)(Config.Params.LowPercent + 1.0e-4f,
		(std::min)(Config.Params.HighPercent, 1.0f));
	Config.Params.MinLogLuminance = (std::max)(-40.0f, (std::min)(Config.Params.MinLogLuminance, 40.0f));
	Config.Params.MaxLogLuminance = (std::max)(Config.Params.MinLogLuminance + 1.0f,
		(std::min)(Config.Params.MaxLogLuminance, 40.0f));
	Config.Params.AdaptSpeedUp    = (std::max)(0.0f, Config.Params.AdaptSpeedUp);
	Config.Params.AdaptSpeedDown  = (std::max)(0.0f, Config.Params.AdaptSpeedDown);
	Config.Params.ExposureCompensation = (std::max)(0.0f, Config.Params.ExposureCompensation);
	Config.Params.WhitePoint      = (std::max)(1.0e-3f, Config.Params.WhitePoint);
	Config.Params.Contrast        = (std::max)(0.0f, Config.Params.Contrast);
	Config.Params.Saturation      = (std::max)(0.0f, Config.Params.Saturation);
	Config.Params.VignetteIntensity = (std::max)(0.0f, (std::min)(Config.Params.VignetteIntensity, 1.0f));
	Config.Params.VignetteStart   = (std::max)(0.0f, (std::min)(Config.Params.VignetteStart, 1.0f));
	Config.Params.DitherStrength  = (std::max)(0.0f, Config.Params.DitherStrength);
	Config.Params.FxaaSubpixel    = (std::max)(0.0f, (std::min)(Config.Params.FxaaSubpixel, 1.0f));
	Config.Params.FxaaEdgeThreshold = (std::max)(0.0f, Config.Params.FxaaEdgeThreshold);
	Config.Params.FxaaEdgeThresholdMin = (std::max)(0.0f, Config.Params.FxaaEdgeThresholdMin);
	Params = Config.Params;
}

bool FPostProcessModule::EnsureStaticResources()
{
	if (RHI == nullptr || Render == nullptr)
	{
		return false;
	}

	// ── The 1x1 black fallback (a valid descriptor for the tone map when Bloom is off) ────────────
	if (!BlackFallback.IsValid())
	{
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = 1;
		Desc.Height    = 1;
		Desc.MipLevels = 1;
		Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
		Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
		Desc.DebugName = "PostProcess.BlackFallback";
		BlackFallback  = RHI->CreateTexture(Desc);
		if (!BlackFallback.IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the 1x1 black fallback creation failed");
			return false;
		}
		const std::array<std::byte, 8> ZeroHalf{};
		if (!RHI->UploadTexture(BlackFallback, std::span<const std::byte>(ZeroHalf.data(),
				ZeroHalf.size())))
		{
			MAHO_LOG_ERROR("PostProcess", "the 1x1 black fallback upload failed");
			return false;
		}
	}

	// ── The histogram: 64 uint bins, ZEROED once here and re-zeroed by the adapt pass every frame ──
	if (!HistogramBuffer.IsValid())
	{
		Maho::FRHIBufferDesc Desc{};
		Desc.SizeBytes = Maho::KPostProcessHistogramBins * sizeof(std::uint32_t);
		Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
			| Maho::ERHIBufferUsage::TransferSrc;
		Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "PostProcess.LuminanceHistogram";
		HistogramBuffer = RHI->CreateBuffer(Desc);
		if (!HistogramBuffer.IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the luminance histogram creation failed");
			return false;
		}
		const std::array<std::uint32_t, Maho::KPostProcessHistogramBins> Empty{};
		if (!RHI->UploadBuffer(HistogramBuffer, std::as_bytes(std::span<const std::uint32_t>(
				Empty.data(), Empty.size()))))
		{
			MAHO_LOG_ERROR("PostProcess", "the luminance histogram could not be zeroed");
			return false;
		}
		HistogramState = Maho::ERHIBufferState::ShaderRead;
	}

	// ── The persistent exposure buffer the tone mapper reads (one 16-byte row) ───────────────────
	if (!ExposureBuffer.IsValid())
	{
		Maho::FRHIBufferDesc Desc{};
		Desc.SizeBytes = sizeof(Maho::FPostProcessExposureState);
		Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
			| Maho::ERHIBufferUsage::TransferSrc;
		Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "PostProcess.Exposure";
		ExposureBuffer = RHI->CreateBuffer(Desc);
		if (!ExposureBuffer.IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the exposure buffer creation failed");
			return false;
		}
	}

	// ── The parameter ring ────────────────────────────────────────────────────────────────────────
	if (ParamBlocks.empty())
	{
		for (std::size_t Slot = 0; Slot < KPostProcessParamSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = KPostProcessParamBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "PostProcess.ParamBlock";
			ParamBlocks.push_back(RHI->CreateBuffer(Desc));
			if (!ParamBlocks.back().IsValid())
			{
				MAHO_LOG_ERROR("PostProcess", "parameter slot {} creation failed", Slot);
				return false;
			}
		}
	}

	// ── The five compute kernels (the plugin's OWN GLSL through the renderer's bridge) ────────────
	const auto Compile = [this](const std::string& Source, const char* DebugName,
								std::uint32_t SampledCount, std::uint32_t StorageBufferCount,
								std::uint32_t StorageImageCount, std::uint32_t PushConstantBytes)
		-> Maho::FRHIComputePipelineHandle
	{
		std::vector<std::uint32_t> Spirv;
		if (!Render->CompileGlslStageToSpirv(Source, Maho::EShaderStageType::Compute, Spirv)
			|| Spirv.empty())
		{
			MAHO_LOG_ERROR("PostProcess", "the {} kernel failed to compile", DebugName);
			return {};
		}
		Maho::FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv               = Spirv;
		Desc.PushConstantBytes          = PushConstantBytes;
		Desc.UniformBindingCount        = 1;
		Desc.SampledTextureBindingCount = SampledCount;
		Desc.StorageBufferBindingCount  = StorageBufferCount;
		Desc.StorageImageBindingCount   = StorageImageCount;
		Desc.DebugName                  = DebugName;
		const Maho::FRHIComputePipelineHandle Pipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!Pipeline.IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the {} pipeline creation failed", DebugName);
		}
		return Pipeline;
	};

	if (!PrefilterPipeline.IsValid())
	{
		PrefilterPipeline = Compile(Maho::PostProcessShaders::BuildBloomPrefilterSource(),
			"PostProcess.BloomPrefilter", 1u, 0u, 1u, 0u);
		if (!PrefilterPipeline.IsValid())
		{
			return false;
		}
	}
	if (!DownsamplePipeline.IsValid())
	{
		DownsamplePipeline = Compile(Maho::PostProcessShaders::BuildBloomDownsampleSource(),
			"PostProcess.BloomDownsample", 1u, 0u, 1u, 0u);
		if (!DownsamplePipeline.IsValid())
		{
			return false;
		}
	}
	if (!UpsamplePipeline.IsValid())
	{
		UpsamplePipeline = Compile(Maho::PostProcessShaders::BuildBloomUpsampleSource(),
			"PostProcess.BloomUpsample", 2u, 0u, 1u, static_cast<std::uint32_t>(sizeof(float)));
		if (!UpsamplePipeline.IsValid())
		{
			return false;
		}
	}
	if (!HistogramPipeline.IsValid())
	{
		HistogramPipeline = Compile(Maho::PostProcessShaders::BuildHistogramSource(),
			"PostProcess.LumHistogram", 1u, 1u, 0u, 0u);
		if (!HistogramPipeline.IsValid())
		{
			return false;
		}
	}
	if (!AdaptPipeline.IsValid())
	{
		AdaptPipeline = Compile(Maho::PostProcessShaders::BuildExposureAdaptSource(),
			"PostProcess.ExposureAdapt", 0u, 2u, 0u, 0u);
		if (!AdaptPipeline.IsValid())
		{
			return false;
		}
	}
	return true;
}

Maho::FRHITextureDesc MakeBloomDesc(std::uint32_t InWidth, std::uint32_t InHeight,
	const char* DebugName)
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = (std::max)(InWidth, 1u);
	Desc.Height    = (std::max)(InHeight, 1u);
	Desc.MipLevels = 1;
	Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage;
	Desc.Dimension = Maho::ERHITextureDimension::Texture2D;
	Desc.DebugName = DebugName;
	return Desc;
}

void FPostProcessModule::ReleaseSizeDependent(Maho::IRHI& Rhi)
{
	for (std::uint32_t Mip = 0; Mip < Maho::KBloomMipCount; ++Mip)
	{
		if (BloomDown[Mip].IsValid())
		{
			Rhi.DestroyTexture(BloomDown[Mip]);
		}
		BloomDown[Mip] = {};
		bBloomDownRead[Mip] = false;
		BloomWidth[Mip]     = 0;
		BloomHeight[Mip]    = 0;
	}
	for (std::uint32_t Mip = 0; Mip < KUpsampleMipCount; ++Mip)
	{
		if (BloomUp[Mip].IsValid())
		{
			Rhi.DestroyTexture(BloomUp[Mip]);
		}
		BloomUp[Mip] = {};
		bBloomUpRead[Mip] = false;
	}
	if (LdrIntermediate.IsValid())
	{
		Rhi.DestroyTexture(LdrIntermediate);
	}
	LdrIntermediate   = {};
	IntermediateState = Maho::ERHITextureState::Undefined;
}

bool FPostProcessModule::EnsureGpuResources(std::uint32_t InWidth, std::uint32_t InHeight)
{
	if (RHI == nullptr || Render == nullptr)
	{
		return false;
	}
	if (InWidth == 0u || InHeight == 0u)
	{
		if (Width == 0u || Height == 0u)
		{
			return false;
		}
		InWidth  = Width;
		InHeight = Height;
	}

	if (!EnsureStaticResources())
	{
		return false;
	}

	if (InWidth == Width && InHeight == Height && BloomDown[0].IsValid())
	{
		return true;
	}

	// A resize re-creates every size-dependent texture. Documented contract: call it at a frame
	// boundary, the same contract every texture-creating render API has.
	if (RHI != nullptr)
	{
		ReleaseSizeDependent(*RHI);
	}
	Width  = InWidth;
	Height = InHeight;

	std::uint32_t LevelWidth  = (std::max)(Width / 2u, 1u);
	std::uint32_t LevelHeight = (std::max)(Height / 2u, 1u);
	for (std::uint32_t Mip = 0; Mip < Maho::KBloomMipCount; ++Mip)
	{
		BloomWidth[Mip]  = LevelWidth;
		BloomHeight[Mip] = LevelHeight;
		BloomDown[Mip]   = RHI->CreateTexture(MakeBloomDesc(LevelWidth, LevelHeight,
			"PostProcess.BloomDown"));
		if (!BloomDown[Mip].IsValid())
		{
			MAHO_LOG_ERROR("PostProcess", "the Bloom downsample level {} creation failed", Mip);
			ReleaseSizeDependent(*RHI);
			return false;
		}
		if (Mip < KUpsampleMipCount)
		{
			BloomUp[Mip] = RHI->CreateTexture(MakeBloomDesc(LevelWidth, LevelHeight,
				"PostProcess.BloomUp"));
			if (!BloomUp[Mip].IsValid())
			{
				MAHO_LOG_ERROR("PostProcess", "the Bloom upsample level {} creation failed", Mip);
				ReleaseSizeDependent(*RHI);
				return false;
			}
		}
		LevelWidth  = (std::max)(LevelWidth / 2u, 1u);
		LevelHeight = (std::max)(LevelHeight / 2u, 1u);
	}

	Maho::FRHITextureDesc Intermediate{};
	Intermediate.Width     = Width;
	Intermediate.Height    = Height;
	Intermediate.MipLevels = 1;
	Intermediate.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	Intermediate.Usage     = Maho::ERHITextureUsage::ColorAttachment
		| Maho::ERHITextureUsage::Sampled;
	Intermediate.DebugName = "PostProcess.LdrIntermediate";
	LdrIntermediate = RHI->CreateTexture(Intermediate);
	if (!LdrIntermediate.IsValid())
	{
		MAHO_LOG_ERROR("PostProcess", "the graded-LDR intermediate creation failed");
		ReleaseSizeDependent(*RHI);
		return false;
	}

	Stats.BloomMipCount = Maho::KBloomMipCount;
	Stats.HistogramBins = Maho::KPostProcessHistogramBins;
	MAHO_LOG_INFO("PostProcess", "GPU resources fitted to {}x{} (Bloom {}x{} .. {}x{})", Width, Height,
		BloomWidth[0], BloomHeight[0], BloomWidth[Maho::KBloomMipCount - 1u],
		BloomHeight[Maho::KBloomMipCount - 1u]);
	return true;
}

bool FPostProcessModule::Initialize(const Maho::FPostProcessConfig& InConfig)
{
	if (bInitialized)
	{
		return true;
	}
	// The host creates its DEVICE after the module batch is installed, so this is where an `IRHI` /
	// `IRenderService` that appeared in the meantime is picked up.
	RebindOptionalServices();
	if (RHI == nullptr || Render == nullptr)
	{
		MAHO_LOG_ERROR("PostProcess",
			"Initialize needs an IRHI and an IRenderService (the CPU reference needs neither)");
		return false;
	}

	NormalizeConfig(InConfig);
	bExposureNeedsInit = true;
	bFrameValid        = false;
	Stats              = Maho::FPostProcessStats{};
	ParamCursor        = 0;
	HistogramState     = Maho::ERHIBufferState::Undefined;
	ExposureState      = Maho::ERHIBufferState::Undefined;
	Width              = 0;
	Height             = 0;

	if (!EnsureGpuResources(InConfig.InitialWidth, InConfig.InitialHeight))
	{
		ReleaseGpuResources(*RHI);
		return false;
	}
	bInitialized = true;

	MAHO_LOG_INFO("PostProcess",
		"GPU initialized: {}x{} -> Bloom pyramid {} levels + {}x{} log histogram + persistent exposure "
		"buffer + FXAA 3.11",
		Width, Height, Maho::KBloomMipCount, Maho::KPostProcessHistogramBins,
		Maho::KPostProcessHistogramBins);
	return true;
}

void FPostProcessModule::ReleaseGpuResources(Maho::IRHI& Rhi)
{
	// IDEMPOTENT: every handle is checked, destroyed once and cleared, so the feature's
	// `ReleaseResources` and this module's `Shutdown` can both call it in either order.
	ReleaseSizeDependent(Rhi);

	if (BlackFallback.IsValid())
	{
		Rhi.DestroyTexture(BlackFallback);
	}
	BlackFallback = {};

	for (Maho::FRHIBufferHandle& Block : ParamBlocks)
	{
		if (Block.IsValid())
		{
			Rhi.DestroyBuffer(Block);
		}
		Block = {};
	}
	ParamBlocks.clear();
	if (HistogramBuffer.IsValid())
	{
		Rhi.DestroyBuffer(HistogramBuffer);
	}
	HistogramBuffer = {};
	if (ExposureBuffer.IsValid())
	{
		Rhi.DestroyBuffer(ExposureBuffer);
	}
	ExposureBuffer = {};

	// The compute / graphics pipelines came out of the RENDERER's PSO cache
	// (`GetOrCreate*Pipeline`), so they are NOT destroyed here: the renderer owns them and releases
	// them in its own shutdown. Clearing the handles keeps this module from binding a stale one.
	PrefilterPipeline  = {};
	DownsamplePipeline = {};
	UpsamplePipeline   = {};
	HistogramPipeline  = {};
	AdaptPipeline      = {};
	for (FFullscreenPipeline& Variant : ToneMapVariants)
	{
		Variant = FFullscreenPipeline{};
	}
	for (FFullscreenPipeline& Variant : FxaaVariants)
	{
		Variant = FFullscreenPipeline{};
	}

	Stats             = Maho::FPostProcessStats{};
	HistogramState    = Maho::ERHIBufferState::Undefined;
	ExposureState     = Maho::ERHIBufferState::Undefined;
	IntermediateState = Maho::ERHITextureState::Undefined;
	Width             = 0;
	Height            = 0;
	ParamCursor       = 0;
	bFrameValid       = false;
	bInitialized      = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The uniform block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPostProcessModule::FillGpuParams(const Maho::FPostProcessFrameDesc& Desc,
	Maho::FPostProcessGpuParams& Out) const noexcept
{
	const float ViewWidth  = static_cast<float>((std::max)(Width, 1u));
	const float ViewHeight = static_cast<float>((std::max)(Height, 1u));
	const Maho::FVec3 WhiteBalance =
		Maho::PostProcessDetail::WhiteBalance(Params.WhiteBalanceKelvin, Params.WhiteBalanceTint);

	Out.Bloom = Maho::FVec4{ Params.BloomThreshold, Params.BloomKnee,
		Params.bEnableBloom ? Params.BloomIntensity : 0.0f, Params.BloomRadius };
	Out.Exposure = Maho::FVec4{ Params.bAutoExposure ? 1.0f : 0.0f, Params.MinLogLuminance,
		Params.MaxLogLuminance, static_cast<float>(Maho::KPostProcessHistogramBins) };
	Out.Adaptation = Maho::FVec4{ Params.LowPercent, Params.HighPercent, Params.AdaptSpeedUp,
		Params.AdaptSpeedDown };
	Out.Timing = Maho::FVec4{ (std::max)(Desc.DeltaTimeSeconds, 0.0f),
		bExposureNeedsInit ? 1.0f : 0.0f, Params.ManualEV100, Params.ExposureCompensation };
	Out.Tone = Maho::FVec4{ static_cast<float>(static_cast<std::uint32_t>(Params.ToneMapper)),
		Params.WhitePoint, Params.Contrast, Params.Saturation };
	Out.WhiteBalance = Maho::FVec4{ WhiteBalance, Params.VignetteIntensity };
	Out.Lift         = Maho::FVec4{ Params.Lift, Params.VignetteStart };
	Out.Gamma        = Maho::FVec4{ Params.Gamma, Params.DitherStrength };
	Out.Gain         = Maho::FVec4{ Params.Gain, Params.FxaaSubpixel };
	Out.Post = Maho::FVec4{ Params.bEnableFxaa ? 1.0f : 0.0f, Params.FxaaEdgeThreshold,
		Params.FxaaEdgeThresholdMin, 0.0f };
	Out.Viewport = Maho::FVec4{ ViewWidth, ViewHeight, 1.0f / ViewWidth, 1.0f / ViewHeight };
	Out.Misc     = Maho::FVec4{ static_cast<float>(Maho::KBloomMipCount), Params.KeyValue, 0.0f, 0.0f };
}

Maho::FRHIBufferHandle FPostProcessModule::AcquireParamBlock(
	const Maho::FPostProcessFrameDesc& Desc, bool bInitializeExposure)
{
	if (ParamBlocks.empty() || RHI == nullptr)
	{
		return {};
	}
	const Maho::FRHIBufferHandle Block = ParamBlocks[ParamCursor % ParamBlocks.size()];
	++ParamCursor;
	if (!Block.IsValid())
	{
		return {};
	}
	Maho::FPostProcessGpuParams ParamsBlock{};
	FillGpuParams(Desc, ParamsBlock);
	if (bInitializeExposure)
	{
		ParamsBlock.Timing.Y = 1.0f;
	}
	if (!RHI->UploadBuffer(Block,
			std::as_bytes(std::span<const Maho::FPostProcessGpuParams>(&ParamsBlock, 1))))
	{
		MAHO_LOG_ERROR("PostProcess", "the parameter block upload failed");
		return {};
	}
	return Block;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The passes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPostProcessModule::TransitionBuffer(Maho::IRHICommandList& List,
	Maho::FRHIBufferHandle Buffer, Maho::ERHIBufferState& Cursor, Maho::ERHIBufferState NewState)
{
	if (!Buffer.IsValid() || Cursor == NewState)
	{
		return;
	}
	List.BufferBarrier(Buffer, Cursor, NewState);
	Cursor = NewState;
}

void FPostProcessModule::RecordBloom(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block)
{
	// ── Pass 1: prefilter (soft knee + Karis average), full resolution -> half resolution ───────
	{
		const Maho::ERHITextureState Old = bBloomDownRead[0] ? Maho::ERHITextureState::ShaderRead
															: Maho::ERHITextureState::Undefined;
		List.TransitionTexture(BloomDown[0], Old, Maho::ERHITextureState::StorageWrite);
		List.BindComputePipeline(PrefilterPipeline);
		List.BindUniformBuffer(0, Block);
		List.BindSampledTexture(0, CurrentFrame.SceneColor, Maho::ERHISamplerType::LinearClamp);
		List.BindStorageTexture(0, BloomDown[0]);
		List.Dispatch((BloomWidth[0] + 7u) / 8u, (BloomHeight[0] + 7u) / 8u, 1u);
		List.TransitionTexture(BloomDown[0], Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		bBloomDownRead[0] = true;
		++Stats.BloomPrefilters;
	}

	// ── Passes 2..5: the 13-tap dual-filter downsample, down to 1/32 ────────────────────────────
	for (std::uint32_t Mip = 1; Mip < Maho::KBloomMipCount; ++Mip)
	{
		const Maho::ERHITextureState Old = bBloomDownRead[Mip] ? Maho::ERHITextureState::ShaderRead
															  : Maho::ERHITextureState::Undefined;
		List.TransitionTexture(BloomDown[Mip], Old, Maho::ERHITextureState::StorageWrite);
		List.BindComputePipeline(DownsamplePipeline);
		List.BindUniformBuffer(0, Block);
		List.BindSampledTexture(0, BloomDown[Mip - 1u], Maho::ERHISamplerType::LinearClamp);
		List.BindStorageTexture(0, BloomDown[Mip]);
		List.Dispatch((BloomWidth[Mip] + 7u) / 8u, (BloomHeight[Mip] + 7u) / 8u, 1u);
		List.TransitionTexture(BloomDown[Mip], Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		bBloomDownRead[Mip] = true;
		++Stats.BloomDownsamples;
	}

	// ── Passes 6..9: the 9-tap tent progressive upsample, accumulating onto every finer level ───
	for (std::uint32_t Step = 0; Step < KUpsampleMipCount; ++Step)
	{
		const std::uint32_t         Mip    = KUpsampleMipCount - 1u - Step;
		const Maho::FRHITextureHandle Coarse = (Mip + 1u < KUpsampleMipCount) ? BloomUp[Mip + 1u]
																			: BloomDown[Mip + 1u];
		const float Weight = Params.BloomMipWeights[(std::min)(Mip, Maho::KBloomMipCount - 1u)];

		const Maho::ERHITextureState Old = bBloomUpRead[Mip] ? Maho::ERHITextureState::ShaderRead
															: Maho::ERHITextureState::Undefined;
		List.TransitionTexture(BloomUp[Mip], Old, Maho::ERHITextureState::StorageWrite);
		List.BindComputePipeline(UpsamplePipeline);
		List.BindUniformBuffer(0, Block);
		List.BindSampledTexture(0, Coarse, Maho::ERHISamplerType::LinearClamp);
		List.BindSampledTexture(1, BloomDown[Mip], Maho::ERHISamplerType::LinearClamp);
		List.BindStorageTexture(0, BloomUp[Mip]);
		List.PushComputeConstants(UpsamplePipeline, 0u, static_cast<std::uint32_t>(sizeof(float)),
			&Weight);
		List.Dispatch((BloomWidth[Mip] + 7u) / 8u, (BloomHeight[Mip] + 7u) / 8u, 1u);
		List.TransitionTexture(BloomUp[Mip], Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		bBloomUpRead[Mip] = true;
		++Stats.BloomUpsamples;
	}
}

void FPostProcessModule::RecordExposure(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block)
{
	// ── The histogram: one shared-memory tile per 16x16 pixels ──────────────────────────────────
	if (Params.bAutoExposure)
	{
		TransitionBuffer(List, HistogramBuffer, HistogramState, Maho::ERHIBufferState::StorageReadWrite);
		List.BindComputePipeline(HistogramPipeline);
		List.BindUniformBuffer(0, Block);
		List.BindSampledTexture(0, CurrentFrame.SceneColor, Maho::ERHISamplerType::NearestClamp);
		List.BindStorageBuffer(0, HistogramBuffer);
		List.Dispatch((Width + 15u) / 16u, (Height + 15u) / 16u, 1u);
		TransitionBuffer(List, HistogramBuffer, HistogramState, Maho::ERHIBufferState::ShaderRead);
		++Stats.HistogramPasses;
	}

	// ── The adaptation: percentile rejection -> target exposure -> log-space eye adaptation ─────
	TransitionBuffer(List, HistogramBuffer, HistogramState, Maho::ERHIBufferState::StorageReadWrite);
	TransitionBuffer(List, ExposureBuffer, ExposureState, Maho::ERHIBufferState::StorageReadWrite);
	List.BindComputePipeline(AdaptPipeline);
	List.BindUniformBuffer(0, Block);
	List.BindStorageBuffer(0, HistogramBuffer);
	List.BindStorageBuffer(1, ExposureBuffer);
	List.Dispatch(1, 1, 1);
	TransitionBuffer(List, HistogramBuffer, HistogramState, Maho::ERHIBufferState::ShaderRead);
	TransitionBuffer(List, ExposureBuffer, ExposureState, Maho::ERHIBufferState::ShaderRead);
	++Stats.ExposureAdapts;

	// The buffer now holds this frame's exposure, so the NEXT frame must adapt (not snap).
	bExposureNeedsInit = false;
}

Maho::FRHIPipelineHandle FPostProcessModule::EnsureFullscreenPipeline(
	std::span<FFullscreenPipeline> Cache, Maho::ERHIFormat ColorFormat, const std::string& FragmentSource,
	std::uint32_t SampledCount, std::uint32_t StorageBufferCount, const char* DebugName)
{
	for (const FFullscreenPipeline& Variant : Cache)
	{
		if (Variant.Pipeline.IsValid() && Variant.ColorFormat == ColorFormat)
		{
			return Variant.Pipeline;
		}
	}
	FFullscreenPipeline* Slot = nullptr;
	for (FFullscreenPipeline& Variant : Cache)
	{
		if (!Variant.Pipeline.IsValid())
		{
			Slot = &Variant;
			break;
		}
	}
	if (Slot == nullptr || Render == nullptr)
	{
		return {};
	}

	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	const bool bVertex = Render->CompileGlslStageToSpirv(
		Maho::PostProcessShaders::BuildFullscreenVertexSource(), Maho::EShaderStageType::Vertex,
		VertexSpirv);
	const bool bFragment = Render->CompileGlslStageToSpirv(FragmentSource,
		Maho::EShaderStageType::Fragment, FragmentSpirv);
	if (!bVertex || !bFragment || VertexSpirv.empty() || FragmentSpirv.empty())
	{
		MAHO_LOG_ERROR("PostProcess", "the {} fullscreen stages failed to compile", DebugName);
		return {};
	}

	Maho::FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv                = VertexSpirv;
	Desc.FragmentSpirv              = FragmentSpirv;
	Desc.ColorFormat                = ColorFormat;
	Desc.DepthFormat                = Maho::ERHIFormat::Unknown;
	Desc.PushConstantBytes          = 0;
	Desc.UniformBindingCount        = 1;
	Desc.SampledTextureBindingCount = SampledCount;
	Desc.StorageBufferBindingCount  = StorageBufferCount;
	Desc.bDepthTest                 = false;
	Desc.bDepthWrite                = false;
	Desc.CullMode                   = Maho::ERHICullMode::None;
	Desc.DebugName                  = DebugName;

	const Maho::FRHIPipelineHandle Pipeline = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_ERROR("PostProcess", "the {} pipeline creation failed", DebugName);
		return {};
	}
	Slot->ColorFormat = ColorFormat;
	Slot->Pipeline    = Pipeline;
	return Pipeline;
}

void FPostProcessModule::RecordToneMap(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
	Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat, Maho::FRHITextureHandle Bloom)
{
	const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline>(ToneMapVariants), TargetFormat,
		Maho::PostProcessShaders::BuildToneMapFragmentSource(), 2u, 1u, "PostProcess.ToneMap");
	if (!Pipeline.IsValid())
	{
		return;
	}

	const Maho::ERHITextureState Old = (Target == LdrIntermediate) ? IntermediateState
																  : Maho::ERHITextureState::ColorAttachment;
	// The intermediate is OURS (we track its layout); the caller's LDR target is not, and its contract
	// is "already in ColorAttachment", so it is never re-transitioned from a guessed state.
	if (Target == LdrIntermediate)
	{
		List.TransitionTexture(Target, Old, Maho::ERHITextureState::ColorAttachment);
	}

	Maho::FRHIRenderingColorAttachment Color{};
	Color.Texture    = Target;
	Color.LoadOp     = Maho::ERHILoadOp::Clear;
	Color.StoreOp    = Maho::ERHIStoreOp::Store;
	Color.ClearValue = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

	Maho::FRHIRenderingInfo Info{};
	Info.RenderArea       = Maho::FRHIExtent2D{ Width, Height };
	Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>(&Color, 1);
	List.BeginRendering(Info);
	List.BindPipeline(Pipeline);
	List.BindUniformBuffer(0, Block);
	List.BindSampledTexture(0, CurrentFrame.SceneColor, Maho::ERHISamplerType::LinearClamp);
	List.BindSampledTexture(1, Bloom, Maho::ERHISamplerType::LinearClamp);
	List.BindStorageBuffer(0, ExposureBuffer);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
	List.SetScissor(0, 0, Width, Height);
	List.Draw(3);
	List.EndRendering();

	if (Target == LdrIntermediate)
	{
		List.TransitionTexture(Target, Maho::ERHITextureState::ColorAttachment,
			Maho::ERHITextureState::ShaderRead);
		IntermediateState = Maho::ERHITextureState::ShaderRead;
	}
	++Stats.ToneMapPasses;
}

void FPostProcessModule::RecordFxaa(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
	Maho::FRHITextureHandle Source, Maho::FRHITextureHandle Target, Maho::ERHIFormat TargetFormat)
{
	const Maho::FRHIPipelineHandle Pipeline = EnsureFullscreenPipeline(
		std::span<FFullscreenPipeline>(FxaaVariants), TargetFormat,
		Maho::PostProcessShaders::BuildFxaaFragmentSource(), 1u, 0u, "PostProcess.FXAA");
	if (!Pipeline.IsValid())
	{
		return;
	}

	Maho::FRHIRenderingColorAttachment Color{};
	Color.Texture    = Target;
	Color.LoadOp     = Maho::ERHILoadOp::Clear;
	Color.StoreOp    = Maho::ERHIStoreOp::Store;
	Color.ClearValue = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

	Maho::FRHIRenderingInfo Info{};
	Info.RenderArea       = Maho::FRHIExtent2D{ Width, Height };
	Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>(&Color, 1);
	List.BeginRendering(Info);
	List.BindPipeline(Pipeline);
	List.BindUniformBuffer(0, Block);
	List.BindSampledTexture(0, Source, Maho::ERHISamplerType::LinearClamp);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
	List.SetScissor(0, 0, Width, Height);
	List.Draw(3);
	List.EndRendering();
	++Stats.FxaaPasses;
}

bool FPostProcessModule::RecordChain(Maho::IRHICommandList& List, Maho::FRHIBufferHandle Block,
	const Maho::FPostProcessFrameDesc& Desc)
{
	const bool bBloom = Params.bEnableBloom;
	const bool bFxaa  = Params.bEnableFxaa;

	// 1) Bloom: prefilter -> 4 downsamples -> 4 tent upsamples (9 dispatches).
	if (bBloom)
	{
		RecordBloom(List, Block);
	}

	// 2) Auto exposure: histogram -> adaptation (the exposure ends up `ShaderRead` for the draw).
	RecordExposure(List, Block);

	// 3) Tone map: the composite + grade + sRGB into the intermediate (or straight into the target).
	const Maho::FRHITextureHandle Bloom = bBloom ? BloomUp[0] : BlackFallback;
	if (bFxaa)
	{
		RecordToneMap(List, Block, LdrIntermediate, Maho::ERHIFormat::R8G8B8A8_UNorm, Bloom);
		// 4) FXAA over the graded LDR image.
		RecordFxaa(List, Block, LdrIntermediate, Desc.LdrColor, Desc.LdrFormat);
	}
	else
	{
		RecordToneMap(List, Block, Desc.LdrColor, Desc.LdrFormat, Bloom);
	}
	++Stats.Frames;
	return true;
}

bool FPostProcessModule::RecordPostProcess(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
	const Maho::FPostProcessFrameDesc& Desc)
{
	if (!bInitialized || !Desc.SceneColor.IsValid() || !Desc.LdrColor.IsValid())
	{
		return false;
	}
	if (Desc.Width == 0u || Desc.Height == 0u)
	{
		return false;
	}
	if (!EnsureGpuResources(Desc.Width, Desc.Height))
	{
		return false;
	}
	if (!PrefilterPipeline.IsValid() || !HistogramPipeline.IsValid() || !AdaptPipeline.IsValid()
		|| !ExposureBuffer.IsValid())
	{
		return false;
	}
	// `bResetExposure` is the caller asking for a snap (a scene cut / a camera teleport), so it is ORed
	// with the module's own "the buffer has never been written" flag.
	const Maho::FRHIBufferHandle Block = AcquireParamBlock(Desc,
		bExposureNeedsInit || Desc.bResetExposure);
	if (!Block.IsValid())
	{
		return false;
	}
	CurrentFrame = Desc;
	bFrameValid  = true;
	(void)Rhi;
	return RecordChain(List, Block, Desc);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame-graph path (the feature's contribution)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPostProcessModule::SetupFramePasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	if (!bInitialized || !bFrameValid)
	{
		return;
	}
	(void)Adv;
	++Stats.FeatureFrames;

	if (Config.SceneColorTargetName == nullptr || Config.LdrColorTargetName == nullptr)
	{
		return;
	}
	const Maho::FRDGTextureHandle SceneGraph = RDG.ImportRenderTarget(Config.SceneColorTargetName);
	const Maho::FRDGTextureHandle LdrGraph   = RDG.ImportRenderTarget(Config.LdrColorTargetName);
	if (!SceneGraph.IsValid() || !LdrGraph.IsValid())
	{
		return;
	}

	const Maho::FRHIExtent2D Extent = RDG.GetTextureExtent(LdrGraph);
	Maho::FPostProcessFrameDesc Desc = CurrentFrame;
	Desc.Width     = Extent.Width;
	Desc.Height    = Extent.Height;
	Desc.LdrFormat = RDG.GetTextureFormat(LdrGraph);
	// The two RHI handles below are only placeholders: the pass lambda resolves the REAL textures from
	// the graph context (the RDG has not resolved them yet at setup time).
	Desc.SceneColor = {};
	Desc.LdrColor   = {};
	if (!EnsureGpuResources(Desc.Width, Desc.Height))
	{
		return;
	}
	const Maho::FRHIBufferHandle Block = AcquireParamBlock(Desc,
		bExposureNeedsInit || Desc.bResetExposure);
	if (!Block.IsValid())
	{
		return;
	}

	// ONE pass: the chain is a single unit from the graph's point of view (it owns every internal
	// transition of its own pyramid, exactly like the explicit path does).
	(void)RDG.AddPass("PostProcess.Chain",
		[SceneGraph, LdrGraph, Block, Desc, this](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			Pass.ReadTexture(SceneGraph, Maho::ERHITextureState::ShaderRead);
			Pass.WriteTexture(LdrGraph, Maho::ERHITextureState::ColorAttachment);
			return [SceneGraph, LdrGraph, Block, Desc, this](const Maho::FRDGPassContext& Context)
			{
				const Maho::FRHITextureHandle Scene = Context.GetRHITexture(SceneGraph);
				const Maho::FRHITextureHandle Ldr   = Context.GetRHITexture(LdrGraph);
				if (!Scene.IsValid() || !Ldr.IsValid())
				{
					return;
				}
				Maho::FPostProcessFrameDesc Frame = Desc;
				Frame.SceneColor = Scene;
				Frame.LdrColor   = Ldr;
				CurrentFrame     = Frame;
				(void)RecordChain(Context.CommandList, Block, Frame);
			};
		});
}

} // namespace

// No runtime dependency: the CPU reference is pure value math and every GPU object is created only when
// the host calls `Initialize`, so nothing here needs `RHI` / `Render` to be installed.
static constexpr const char* KPostProcessDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FPostProcessModule, "PostProcess", KPostProcessDependencies)
