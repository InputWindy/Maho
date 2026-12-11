/// @file
/// @brief Wave 3 / W3.2 (closes **M06**): the MegaLights stochastic light sampler's module half — one switch,
///        two lazily created compute pipelines and the probe entry points that drive them on a caller's
///        command list.
///
/// Why this is a SEPARATE translation unit: the mechanism is additive by construction (its own switch, its own
/// pipelines, its own kernels), so keeping it in one file means "did this wave touch the shipped frame" is
/// answered by looking at one path. Nothing here is called by `SetupPassesForFrame`: the frame path is
/// untouched until a caller flips the switch, and even then the switch only arms the probe surface — the
/// frame-graph integration of the sampler belongs to the renderer's own stage order, not to a mechanism plugin.
///
/// The CPU kernels these pipelines are graded against live in the public header
/// (`<GPUDriven/MegaLights.h>`): the acceptance suite compiles the SAME GLSL on a real headless Vulkan device
/// and diffs the two selections, reservoir for reservoir.
#include "GPUDrivenInternal.h"
// ORDER MATTERS (F2): `GPUDrivenMegaLightsShaders.h` describes the two phases by composing the generated
// block literals and the shared fragments `GPUDrivenShaders.h` owns, and its `DIAGNOSTIC-ONLY` oracle calls
// `Detail::SpliceBlockMarkers` with `Detail::KMegaLightsShaderBodyBlocks`. `GPUDrivenShaders.h` is therefore
// included FIRST -- the requirement is stated in that header's own file header, and this is the one place the
// order is chosen.
#include "GPUDrivenShaders.h"
#include "GPUDrivenMegaLightsShaders.h"

#include <Log/ILog.h>
// M1: the shader entry point of every Runtime system is `Maho::GetShaderProgramLibrary()`, NOT the
// renderer's device-owning service. `<Render/IRender.h>` already re-exports this header through
// `Render.Interfaces`' `INTERFACE_DEPS ShaderProgram.Interfaces`, so naming it here is a documented
// dependency and NOT a new one; nothing from `ShaderCompiler/*` is included and
// `ShaderProgramCompiler.Interfaces` is never linked.
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::GPUDriven
{

namespace
{

/// @brief The ONE bridge from this translation unit's two kernels to the shader-program library.
///
/// F3-F7 / M1: the `shaderc` stack no longer sits behind `IRenderService`. A kernel is handed to
/// `IShaderProgramLibrary::AcquireGlslStage`, which resolves the DEVICE's shader platform, keys the
/// source, answers from the memory LRU / `/Saved/ShaderDDC` when it can and only THEN invokes the
/// reverse-registered fallback compiler. `Render` keeps owning the device and the pipelines; this module
/// keeps owning the GLSL text it assembles.
///
/// The three refusals a call site has to be able to tell apart all come back as `false` with a log line: no
/// `ShaderProgram.dll` at all (the service pointer is `nullptr`), no device to derive a platform from, and a
/// stage that did not compile. `OutSpirv` is empty in every one of them -- a pipeline is never created from a
/// half-filled word list (the Zero Silent Failure rule).
///
/// The SAME bridge lives in `GPUDrivenModule.cpp` and `GPUDrivenVgClosedLoop.cpp`: an anonymous-namespace
/// helper cannot be shared across translation units, and a header for it would be a third place to keep in
/// step with the two call conventions it wraps.
[[nodiscard]] bool CompileGpuDrivenStage(std::string_view Source, EShaderStageType Stage,
	std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv)
{
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		OutSpirv.clear();
		MAHO_LOG_ERROR("GPUDriven", "{}: no IShaderProgramLibrary is installed -- "
			"ShaderProgram.dll must be installed before a kernel can be acquired", DebugName);
		return false;
	}
	std::string Diagnostic;
	if (!ShaderLib->AcquireGlslStage(Source, Stage, DebugName, OutSpirv, &Diagnostic))
	{
		if (Diagnostic.empty())
		{
			Diagnostic = "the shader library produced no diagnostic";
		}
		MAHO_LOG_ERROR("GPUDriven", "{} could not be acquired: {}", DebugName, Diagnostic);
		return false;
	}
	return true;
}

} // namespace

// The two phases used to be assembled HERE, by one hand-written `BuildMegaLightsShader(Prologue)` that
// appended the snippets and then spliced the three generated parameter blocks with
// `Detail::SpliceBlockMarkers` -- a `Source.find("//@MAHO_UBO_BLOCK@")` per block. As of F2 the program is a
// DESCRIPTION (`KMegaLightsSampleProgramDesc` / `KMegaLightsReuseProgramDesc`), so this translation unit holds
// no assembly sequence at all: it names `Detail::BuildMegaLightsSampleShaderSource()` /
// `Detail::BuildMegaLightsReuseShaderSource()`, which are exactly `AssembleShaderProgram` of the desc, and the
// pre-F2 body survives ONLY as the `DIAGNOSTIC-ONLY` oracle those descs are graded against
// (`Detail::BuildMegaLightsShaderLegacy`, called by `Samples/Sandbox`'s B7 suite and by nothing here).
//
// The marker count of the ONE body both phases assemble is pinned next to the block list in
// `GPUDrivenMegaLightsShaders.h`, where the desc that consumes it lives.

// ── The switch + the tuning ──────────────────────────────────────────────────────────────────────

void FGPUDrivenModule::SetMegaLightsConfig(const FMegaLightsConfig& Config)
{
	MegaLightsConfig = Config;
}

FMegaLightsConfig FGPUDrivenModule::GetMegaLightsConfig() const noexcept
{
	return MegaLightsConfig;
}

void FGPUDrivenModule::SetMegaLightsEnabled(bool bEnabled)
{
	bMegaLightsSwitch                   = bEnabled;
	MegaLightsStats.bEnabled            = bEnabled;
	if (!bEnabled)
	{
		MegaLightsStats.bActive = false;
	}
}

bool FGPUDrivenModule::IsMegaLightsEnabled() const noexcept
{
	return bMegaLightsSwitch;
}

FGPUDrivenMegaLightsStats FGPUDrivenModule::GetMegaLightsStats() const noexcept
{
	// The switch is echoed from the LIVE state (never from the cached struct), so a caller that flipped it and
	// never ran a pass still reads the truth about the switch -- the Zero Silent Failure rule.
	MegaLightsStats.bEnabled = bMegaLightsSwitch;
	return MegaLightsStats;
}

// ── The pipelines ───────────────────────────────────────────────────────────────────────────────

bool FGPUDrivenModule::EnsureMegaLightsPipelines()
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	if (MegaLightsSamplePipeline.IsValid() && MegaLightsReusePipeline.IsValid())
	{
		return true;
	}

	FRHIComputePipelineDesc Desc{};
	Desc.PushConstantBytes          = Detail::KMegaLightsPushBlockBytes;
	Desc.UniformBindingCount        = 0u;
	Desc.SampledTextureBindingCount = 0u;
	Desc.StorageImageBindingCount   = 0u;

	if (!MegaLightsSamplePipeline.IsValid())
	{
		// The phase-0 program: its description's `Defines` supply `GD_MEGALIGHTS_PHASE 0`, which the ONE
		// assembler emits directly after `#version`, so the ONE body compiles the sampling kernel.
		const std::string Source = Detail::BuildMegaLightsSampleShaderSource();
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.MegaLightsSample",
				MegaLightsSampleSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the MegaLights sampling stage failed to compile");
			return false;
		}
		Desc.ComputeSpirv           = std::span<const std::uint32_t>(MegaLightsSampleSpirv);
		Desc.StorageBufferBindingCount = 4u; // 12 lights, 13 reservoirs, 14 radiance, 15 counters
		Desc.DebugName              = "GPUDriven.MegaLightsSample";
		MegaLightsSamplePipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!MegaLightsSamplePipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the MegaLights sampling pipeline could not be created");
			return false;
		}
	}

	if (!MegaLightsReusePipeline.IsValid())
	{
		// The phase-1 program: the SAME parts as phase 0, resolved to a different `Defines` list
		// (`GD_MEGALIGHTS_PHASE 1` + `GD_MEGALIGHTS_REUSE 1`), so the two descs cannot drift into two
		// different bodies.
		const std::string Source = Detail::BuildMegaLightsReuseShaderSource();
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.MegaLightsReuse",
				MegaLightsReuseSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the MegaLights spatial-reuse stage failed to compile");
			return false;
		}
		FRHIComputePipelineDesc ReuseDesc{};
		ReuseDesc.ComputeSpirv              = std::span<const std::uint32_t>(MegaLightsReuseSpirv);
		ReuseDesc.PushConstantBytes         = Detail::KMegaLightsPushBlockBytes;
		// 12 lights, 13 the merged output, 14 radiance, 15 counters, 16 the phase-1 source reservoirs.
		ReuseDesc.StorageBufferBindingCount = 5u;
		ReuseDesc.DebugName                 = "GPUDriven.MegaLightsReuse";
		MegaLightsReusePipeline = Render->GetOrCreateComputePipeline(ReuseDesc);
		if (!MegaLightsReusePipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the MegaLights spatial-reuse pipeline could not be created");
			return false;
		}
	}
	return true;
}

void FGPUDrivenModule::ReleaseMegaLightsPipelines() noexcept
{
	MegaLightsSamplePipeline = {};
	MegaLightsSampleSpirv.clear();
	MegaLightsReusePipeline = {};
	MegaLightsReuseSpirv.clear();
}

// ── The probe ───────────────────────────────────────────────────────────────────────────────────

bool FGPUDrivenModule::RecordMegaLightsPass(IRHICommandList& List,
	const FGPUDrivenMegaLightsProbeDesc& Desc, bool bReuse)
{
	if (Render == nullptr || RHI == nullptr || Desc.Width == 0u || Desc.Height == 0u
		|| Desc.SceneLightCount == 0u || !Desc.Lights.IsValid() || !Desc.Reservoirs.IsValid()
		|| !Desc.Radiance.IsValid() || !Desc.Counters.IsValid())
	{
		return false;
	}
	if (bReuse && !Desc.SourceReservoirs.IsValid())
	{
		return false;
	}
	if (!EnsureMegaLightsPipelines())
	{
		return false;
	}
	const FRHIComputePipelineHandle Pipeline = bReuse ? MegaLightsReusePipeline : MegaLightsSamplePipeline;
	if (!Pipeline.IsValid())
	{
		return false;
	}

	const std::uint64_t PixelCount = static_cast<std::uint64_t>(Desc.Width) * Desc.Height;
	if (Desc.bClear)
	{
		// The reservoirs are plain stores in the kernel (not atomics), so a stale record from the previous pass
		// would be read as this pass's selection; the counters are `atomicAdd`-only and need the same reset.
		List.BufferBarrier(Desc.Reservoirs, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		List.FillBuffer(Desc.Reservoirs, 0u, PixelCount * sizeof(FMegaLightReservoir), 0u);
		List.BufferBarrier(Desc.Reservoirs, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
		List.BufferBarrier(Desc.Radiance, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		List.FillBuffer(Desc.Radiance, 0u, PixelCount * 4ull * sizeof(float), 0u);
		List.BufferBarrier(Desc.Radiance, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
		List.BufferBarrier(Desc.Counters, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		List.FillBuffer(Desc.Counters, 0u,
			static_cast<std::uint64_t>(KMegaLightsCounterWords) * sizeof(std::uint32_t), 0u);
		List.BufferBarrier(Desc.Counters, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
	}
	if (bReuse)
	{
		// Phase 1 wrote the source table; phase 2 reads it. The caller may have recorded the two phases into ONE
		// command list, so the dependency is explicit here rather than assumed from the submission order.
		List.BufferBarrier(Desc.SourceReservoirs, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::StorageReadWrite);
	}

	FGPUDrivenMegaLightsPush Push{};
	Push.PlaneOrigin    = Desc.PlaneOrigin;
	Push.PlaneStepU     = Desc.PlaneStepU;
	Push.PlaneStepV     = Desc.PlaneStepV;
	Push.ShadingNormal  = Desc.ShadingNormal;
	Push.CameraPosition = Desc.CameraPosition;
	Push.Width          = Desc.Width;
	Push.Height         = Desc.Height;
	Push.LightCount     = static_cast<std::uint32_t>(
		(std::min)(Desc.SceneLightCount, KMegaLightMaxSceneLights));
	Push.Candidates     = Desc.Config.GetCandidateCount();
	Push.FrameIndex     = Desc.Config.FrameIndex;
	Push.ReuseRadius    = Desc.Config.SpatialRadius;
	Push.Seed           = Desc.Config.RandomSeed;
	Push.SpatialSamples = Desc.Config.GetSpatialSampleCount();

	List.BindComputePipeline(Pipeline);
	List.BindStorageBuffer(0u, Desc.Lights);
	List.BindStorageBuffer(1u, Desc.Reservoirs);
	List.BindStorageBuffer(2u, Desc.Radiance);
	List.BindStorageBuffer(3u, Desc.Counters);
	if (bReuse)
	{
		List.BindStorageBuffer(4u, Desc.SourceReservoirs);
	}
	List.PushComputeConstants(Pipeline, 0u, Detail::KMegaLightsPushBlockBytes, &Push);
	List.Dispatch(static_cast<std::uint32_t>((PixelCount + 63ull) / 64ull), 1u, 1u);

	MegaLightsStats.bActive          = true;
	MegaLightsStats.CandidateCount   = Push.Candidates;
	MegaLightsStats.SceneLightCount  = Push.LightCount;
	MegaLightsStats.ShadedPixels     = static_cast<std::uint32_t>(PixelCount);
	MegaLightsStats.PassesRecorded += 1ull;
	// The COUNTER fields (`CandidatesEvaluated` / `ValidReservoirs` / ...) are NOT filled here: only the
	// kernel's own `atomicAdd`s are an authority on how many candidates were really evaluated, and this
	// function has not read them back. `PublishMegaLightsCounters` is the one place that fills them.
	return true;
}

void FGPUDrivenModule::PublishMegaLightsCounters(std::span<const std::uint32_t> Counters)
{
	if (Counters.size() < KMegaLightsCounterWords)
	{
		return;
	}
	const auto Word = [&Counters](EMegaLightsCounterType Slot) noexcept
	{
		return Counters[static_cast<std::size_t>(Slot)];
	};
	MegaLightsStats.ShadedPixels         = Word(EMegaLightsCounterType::Pixels);
	MegaLightsStats.CandidatesEvaluated  = Word(EMegaLightsCounterType::CandidatesEvaluated);
	MegaLightsStats.ValidReservoirs      = Word(EMegaLightsCounterType::ValidReservoirs);
	MegaLightsStats.TargetMissPixels     = Word(EMegaLightsCounterType::ZeroTargetPixels);
	MegaLightsStats.SpatialMerges        = Word(EMegaLightsCounterType::SpatialMerges);
	MegaLightsStats.MaxReservoirSamples  = Word(EMegaLightsCounterType::MaxSamples);
	MegaLightsStats.bActive              = MegaLightsStats.ShadedPixels > 0u;
}

bool FGPUDrivenModule::RecordMegaLightsSampling(IRHI& InRHI, IRHICommandList& List,
	const FGPUDrivenMegaLightsProbeDesc& Desc)
{
	(void)InRHI;
	return RecordMegaLightsPass(List, Desc, false);
}

bool FGPUDrivenModule::RecordMegaLightsReuse(IRHI& InRHI, IRHICommandList& List,
	const FGPUDrivenMegaLightsProbeDesc& Desc)
{
	(void)InRHI;
	return RecordMegaLightsPass(List, Desc, true);
}

} // namespace Maho::GPUDriven
