/// @file
/// @brief Wave 2B / W2B.4: the virtual-geometry CLOSED LOOP's module half -- the three switches, the nine
///        lazily created compute pipelines and the probe entry points that drive them on a caller's command
///        list.
///
/// Why this is a SEPARATE translation unit instead of more lines in `GPUDrivenModule.cpp` (10 417 lines):
/// the mechanisms of this wave are additive by construction (their own switches, their own pipelines, their
/// own kernels), and keeping them in one file means "did this wave touch the shipped frame" is answered by
/// looking at one path. Nothing here is called by `SetupPassesForFrame`: the frame path is untouched until a
/// caller flips a switch, and even then the switch only arms the probe surface -- the frame-graph integration
/// of the three mechanisms belongs to the renderer's own stage order, not to a mechanism plugin.
///
/// The CPU twins these kernels are graded against live in the public headers
/// (`<GPUDriven/ProgrammableRaster.h>`, `<GPUDriven/ClusterBatch.h>`, `<GPUDriven/ShadeBinning.h>`): the
/// acceptance suite compiles the SAME GLSL on a real headless Vulkan device and diffs the two.
#include "GPUDrivenInternal.h"
#include "GPUDrivenShaders.h"
#include "GPUDrivenVgClosedLoopShaders.h"

#include <Log/ILog.h>
// M1: the shader entry point of every Runtime system is `Maho::GetShaderProgramLibrary()`, NOT the
// renderer's device-owning service. `<Render/IRender.h>` already re-exports this header through
// `Render.Interfaces`' `INTERFACE_DEPS ShaderProgram.Interfaces`, so naming it here is a documented
// dependency and NOT a new one; nothing from `ShaderCompiler/*` is included and
// `ShaderProgramCompiler.Interfaces` is never linked.
#include <Shader/IShaderProgramLibrary.h>

#include <array>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho::GPUDriven
{

namespace
{

/// @brief The ONE bridge from this translation unit's six compile points to the shader-program library.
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
/// The SAME bridge lives in `GPUDrivenModule.cpp` and `GPUDrivenMegaLights.cpp`: an anonymous-namespace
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

// ── The assembly contract (F2) ──────────────────────────────────────────────────────────────────
//
// Every kernel this translation unit compiles is ONE `FShaderProgramDesc` declared in
// `GPUDrivenVgClosedLoopShaders.h`, assembled by the renderer's ONE assembler
// (`Maho::AssembleShaderProgram`, `Render/ShaderProgramDesc.h`). That header owns the four STATIC descs of the
// switch-free kernels (`KClusterBatchPushProgramDesc`, `KClusterBatchArgsProgramDesc`,
// `KSwDepthExtractProgramDesc` plus the pre-migration pins), the TWO declarative variant domains (F4b) and
// their production builders:
//
//   * `GPUDriven.ProgrammableRaster` — one axis `AlphaMask { Opaque, Masked }`, resolved by
//     `Detail::ResolveProgrammableRasterVariant` into `FShaderProgramDesc::Defines` and assembled by
//     `Detail::BuildProgrammableRasterShaderSource(bool)`;
//   * `GPUDriven.ShadingBin` — one axis `PassIndex { 0, 1, 2, 3 }`, resolved by
//     `Detail::ResolveVgShadingBinVariant` into the pass selector and its derived workgroup width, assembled
//     by `Detail::BuildVgClosedLoopShadingBinProgram(Pass)`.
//
// There is therefore NO `BuildVgClosedLoopShader` here any more: this file neither composes text nor
// splices a `//@MAHO_UBO_BLOCK@` marker, and it never builds a `#define` string either (the assembler emits
// the resolved list). The pre-F2 splice survives only as the `DIAGNOSTIC-ONLY`
// `Detail::BuildVgClosedLoopShaderLegacy` oracle that `Samples/Sandbox` reconciles against, byte for byte,
// for all nine variants. The six compile points below are the ONLY places these kernels are handed to
// `IShaderProgramLibrary::AcquireGlslStage` (through the `CompileGpuDrivenStage` bridge below).

// ── The switches ────────────────────────────────────────────────────────────────────────────────

void FGPUDrivenModule::SetProgrammableRasterEnabled(bool bEnabled)
{
	bProgrammableRasterSwitch = bEnabled;
	VgClosedLoopStats.bProgrammableRaster = bEnabled;
	if (!bEnabled)
	{
		VgClosedLoopStats.bProgrammableRasterActive = false;
	}
}

bool FGPUDrivenModule::IsProgrammableRasterEnabled() const noexcept
{
	return bProgrammableRasterSwitch;
}

void FGPUDrivenModule::SetClusterBatchEnabled(bool bEnabled)
{
	bClusterBatchSwitch = bEnabled;
	VgClosedLoopStats.bClusterBatch = bEnabled;
	if (!bEnabled)
	{
		VgClosedLoopStats.bClusterBatchActive = false;
	}
}

bool FGPUDrivenModule::IsClusterBatchEnabled() const noexcept
{
	return bClusterBatchSwitch;
}

void FGPUDrivenModule::SetShadeBinningPassesEnabled(bool bEnabled)
{
	bShadeBinningSwitch = bEnabled;
	VgClosedLoopStats.bShadeBinning = bEnabled;
	if (!bEnabled)
	{
		VgClosedLoopStats.bShadeBinningActive = false;
	}
}

bool FGPUDrivenModule::IsShadeBinningPassesEnabled() const noexcept
{
	return bShadeBinningSwitch;
}

FGPUDrivenVgClosedLoopStats FGPUDrivenModule::GetVgClosedLoopStats() const noexcept
{
	// The three switch words are echoed from the live state (never from the cached struct), so a caller that
	// flipped a switch and never ran a pass still reads the truth about the switch.
	VgClosedLoopStats.bProgrammableRaster = bProgrammableRasterSwitch;
	VgClosedLoopStats.bClusterBatch       = bClusterBatchSwitch;
	VgClosedLoopStats.bShadeBinning       = bShadeBinningSwitch;
	return VgClosedLoopStats;
}

// ── The pipelines ───────────────────────────────────────────────────────────────────────────────

bool FGPUDrivenModule::EnsureProgrammableRasterPipelines()
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	if (ProgrammableRasterPipeline.IsValid() && ProgrammableRasterMaskedPipeline.IsValid())
	{
		return true;
	}

	FRHIComputePipelineDesc Desc{};
	Desc.PushConstantBytes         = Detail::KRasterPushBlockBytes;
	Desc.UniformBindingCount       = 0u;
	Desc.SampledTextureBindingCount = 0u;
	Desc.StorageBufferBindingCount = 5u; // 12 jobs, 13 indices, 14 vertices, 15 the 64-bit target, 16 counters
	Desc.StorageImageBindingCount  = 0u;

	if (!ProgrammableRasterPipeline.IsValid())
	{
		// Compile point 1 of 6: the OPAQUE variant of the `AlphaMask` axis (no macro at all).
		const std::string Source = Detail::BuildProgrammableRasterShaderSource(false);
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.ProgrammableRaster",
				ProgrammableRasterSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven",
				"the programmable-raster stage failed to compile (64-bit storage atomics are required)");
			return false;
		}
		Desc.ComputeSpirv = std::span<const std::uint32_t>(ProgrammableRasterSpirv);
		Desc.DebugName    = "GPUDriven.ProgrammableRaster";
		ProgrammableRasterPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!ProgrammableRasterPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the programmable-raster pipeline could not be created");
			return false;
		}
	}

	if (!ProgrammableRasterMaskedPipeline.IsValid())
	{
		// Compile point 2 of 6: the MASKED value of the SAME `AlphaMask` axis -- the SAME body and blocks and
		// ONE macro more (`GD_ALPHA_MASK`, read by the body's `#ifdef`). The macro is the desc's `Defines`
		// entry, so the ONE assembler emits it below the `#version` line and the directive stays the FIRST
		// token of the stage.
		const std::string Source = Detail::BuildProgrammableRasterShaderSource(true);
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute,
				"GPUDriven.ProgrammableRaster.Masked", ProgrammableRasterMaskedSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the MASKED programmable-raster stage failed to compile");
			return false;
		}
		Desc.ComputeSpirv               = std::span<const std::uint32_t>(ProgrammableRasterMaskedSpirv);
		Desc.SampledTextureBindingCount = 1u; // sampled slot 0 == `set 0, binding 4`: the alpha mask
		Desc.DebugName                  = "GPUDriven.ProgrammableRaster.Masked";
		ProgrammableRasterMaskedPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!ProgrammableRasterMaskedPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the MASKED programmable-raster pipeline could not be created");
			return false;
		}
	}
	return true;
}

bool FGPUDrivenModule::EnsureClusterBatchPipelines()
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	FRHIComputePipelineDesc Desc{};
	Desc.PushConstantBytes         = Detail::KClusterBatchPushBlockBytes;
	Desc.StorageBufferBindingCount = 2u; // 12 the cluster records, 13 the one bidirectional buffer

	if (!ClusterBatchPushPipeline.IsValid())
	{
		// Compile point 3 of 6: the PUSH pass (one invocation per visible cluster, no prologue).
		const std::string Source = AssembleShaderProgram(Detail::KClusterBatchPushProgramDesc);
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.ClusterBatch",
				ClusterBatchPushSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the cluster-batch push stage failed to compile");
			return false;
		}
		Desc.ComputeSpirv    = std::span<const std::uint32_t>(ClusterBatchPushSpirv);
		Desc.DebugName       = "GPUDriven.ClusterBatch";
		ClusterBatchPushPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!ClusterBatchPushPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the cluster-batch push pipeline could not be created");
			return false;
		}
	}

	if (!ClusterBatchArgsPipeline.IsValid())
	{
		// Compile point 4 of 6: the TRIM pass (`CalculateSafeRasterizerArgs`'s collision trim, no prologue).
		const std::string Source = AssembleShaderProgram(Detail::KClusterBatchArgsProgramDesc);
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.ClusterBatch.Args",
				ClusterBatchArgsSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the cluster-batch trim stage failed to compile");
			return false;
		}
		FRHIComputePipelineDesc ArgsDesc{};
		ArgsDesc.ComputeSpirv           = std::span<const std::uint32_t>(ClusterBatchArgsSpirv);
		ArgsDesc.PushConstantBytes      = Detail::KClusterBatchArgsPushBlockBytes;
		ArgsDesc.StorageBufferBindingCount = 1u; // 12 the one bidirectional buffer
		ArgsDesc.DebugName              = "GPUDriven.ClusterBatch.Args";
		ClusterBatchArgsPipeline = Render->GetOrCreateComputePipeline(ArgsDesc);
		if (!ClusterBatchArgsPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the cluster-batch trim pipeline could not be created");
			return false;
		}
	}
	return true;
}

bool FGPUDrivenModule::EnsureSwDepthExtractPipeline()
{
	if (Render == nullptr || RHI == nullptr || SwDepthExtractPipeline.IsValid())
	{
		return SwDepthExtractPipeline.IsValid();
	}
	// Compile point 5 of 6: the SW depth extract (one invocation per pixel, no prologue).
	const std::string Source = AssembleShaderProgram(Detail::KSwDepthExtractProgramDesc);
	if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.SwDepthExtract",
			SwDepthExtractSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the SW depth-extract stage failed to compile");
		return false;
	}
	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv              = std::span<const std::uint32_t>(SwDepthExtractSpirv);
	Desc.PushConstantBytes         = Detail::KSwDepthPushBlockBytes;
	Desc.StorageBufferBindingCount = 1u; // 12 the VisBuffer64
	Desc.StorageImageBindingCount  = 1u; // 20 the `R32_SFloat` depth target
	Desc.DebugName                 = "GPUDriven.SwDepthExtract";
	SwDepthExtractPipeline = Render->GetOrCreateComputePipeline(Desc);
	if (!SwDepthExtractPipeline.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the SW depth-extract pipeline could not be created");
		return false;
	}
	return true;
}

bool FGPUDrivenModule::EnsureShadingBinPipelines()
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	bool bAllValid = true;
	for (const FRHIComputePipelineHandle& Pipeline : ShadingBinPipelines)
	{
		bAllValid = bAllValid && Pipeline.IsValid();
	}
	if (bAllValid)
	{
		return true;
	}

	for (std::uint32_t Pass = 0u; Pass < static_cast<std::uint32_t>(ShadingBinPipelines.size()); ++Pass)
	{
		if (ShadingBinPipelines[Pass].IsValid())
		{
			continue;
		}
		// RESERVE (1) and VALIDATE (3) run ONE 256-thread workgroup so their prefix sum is deterministic;
		// COUNT (0) walks one 2x2 quad per thread and SCATTER (2) one pixel per thread, both at 64. That
		// width is `Detail::VgClosedLoopShadingBinGroupSize` -- the ONE definition of the rule, written into
		// the kernel by the prologue below.
		//
		// Compile point 6 of 6: the pass's variant -- the ONLY kernel here whose prologue carries a RUN-TIME
		// number, so it goes through the run-time builder (which pushes the `Preamble` part and hands the
		// parts to the SAME assembler every static desc uses).
		const std::string Source = Detail::BuildVgClosedLoopShadingBinProgram(Pass);
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.ShadingBin",
				ShadingBinSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the shading-bin pass {} failed to compile", Pass);
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv              = std::span<const std::uint32_t>(ShadingBinSpirv);
		Desc.PushConstantBytes         = Detail::KShadeBinPushBlockBytes;
		Desc.StorageBufferBindingCount = 5u; // 12 pixels, 13 bins, 14 args, 15 elements, 16 counters
		Desc.DebugName                 = "GPUDriven.ShadingBin";
		ShadingBinPipelines[Pass]      = Render->GetOrCreateComputePipeline(Desc);
		if (!ShadingBinPipelines[Pass].IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the shading-bin pass {} pipeline could not be created", Pass);
			return false;
		}
	}
	return true;
}

void FGPUDrivenModule::ReleaseVgClosedLoopPipelines() noexcept
{
	ProgrammableRasterPipeline = {};
	ProgrammableRasterSpirv.clear();
	ProgrammableRasterMaskedPipeline = {};
	ProgrammableRasterMaskedSpirv.clear();
	ClusterBatchPushPipeline = {};
	ClusterBatchPushSpirv.clear();
	ClusterBatchArgsPipeline = {};
	ClusterBatchArgsSpirv.clear();
	SwDepthExtractPipeline = {};
	SwDepthExtractSpirv.clear();
	for (FRHIComputePipelineHandle& Pipeline : ShadingBinPipelines)
	{
		Pipeline = {};
	}
	ShadingBinSpirv.clear();
}

// ── The probe: the programmable raster ──────────────────────────────────────────────────────────

bool FGPUDrivenModule::RecordProgrammableRaster(IRHI& InRHI, IRHICommandList& List,
	const FGPUDrivenProgrammableRasterProbeDesc& Desc)
{
	(void)InRHI;
	if (Render == nullptr || RHI == nullptr || Desc.JobCount == 0u || Desc.Width == 0u || Desc.Height == 0u
		|| !Desc.Jobs.IsValid() || !Desc.Vertices.IsValid() || !Desc.Indices.IsValid()
		|| !Desc.VisBuffer64.IsValid() || !Desc.Counters.IsValid())
	{
		return false;
	}
	if (!EnsureProgrammableRasterPipelines())
	{
		return false;
	}
	const bool bMasked = Desc.AlphaMask.IsValid();
	const FRHIComputePipelineHandle Pipeline =
		bMasked ? ProgrammableRasterMaskedPipeline : ProgrammableRasterPipeline;
	if (!Pipeline.IsValid())
	{
		return false;
	}

	if (Desc.bClearVisBuffer)
	{
		List.BufferBarrier(Desc.VisBuffer64, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		List.FillBuffer(Desc.VisBuffer64, 0u, 0u, 0u);
		List.BufferBarrier(Desc.VisBuffer64, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
	}
	// The counters are zeroed every frame: they are `atomicAdd`-only, so a stale value would be read as this
	// frame's work (the exact "counters that never reset" defect the drains exist to avoid).
	List.BufferBarrier(Desc.Counters, ERHIBufferState::StorageReadWrite, ERHIBufferState::TransferDst);
	List.FillBuffer(Desc.Counters, 0u, 0u, 0u);
	List.BufferBarrier(Desc.Counters, ERHIBufferState::TransferDst, ERHIBufferState::StorageReadWrite);

	FGPUDrivenProgrammableRasterPush Push{};
	Push.ViewProj = Desc.ViewProj;
	Push.JobCount = Desc.JobCount;
	Push.Width    = Desc.Width;
	Push.Height   = Desc.Height;

	List.BindComputePipeline(Pipeline);
	List.BindStorageBuffer(0u, Desc.Jobs);
	List.BindStorageBuffer(1u, Desc.Indices);
	List.BindStorageBuffer(2u, Desc.Vertices);
	List.BindStorageBuffer(3u, Desc.VisBuffer64);
	List.BindStorageBuffer(4u, Desc.Counters);
	if (bMasked)
	{
		List.BindSampledTexture(0u, Desc.AlphaMask, ERHISamplerType::NearestClamp);
	}
	List.PushComputeConstants(Pipeline, 0u, static_cast<std::uint32_t>(sizeof(Push)), &Push);
	List.Dispatch((Desc.JobCount + 63u) / 64u, 1u, 1u);

	VgClosedLoopStats.bProgrammableRasterActive = true;
	return true;
}

// ── The probe: the cluster batch (+ the optional SW depth extraction) ───────────────────────────

bool FGPUDrivenModule::RecordClusterBatch(IRHI& InRHI, IRHICommandList& List,
	const FGPUDrivenClusterBatchProbeDesc& Desc)
{
	(void)InRHI;
	if (Render == nullptr || RHI == nullptr || Desc.ClusterCount == 0u || Desc.Capacity == 0u
		|| !Desc.Clusters.IsValid() || !Desc.Batch.IsValid())
	{
		return false;
	}
	if (!EnsureClusterBatchPipelines())
	{
		return false;
	}

	if (Desc.bClearBatch)
	{
		List.BufferBarrier(Desc.Batch, ERHIBufferState::StorageReadWrite, ERHIBufferState::TransferDst);
		List.FillBuffer(Desc.Batch, 0u,
			static_cast<std::uint64_t>(ClusterBatchWordCount(Desc.Capacity)) * sizeof(std::uint32_t), 0u);
		List.BufferBarrier(Desc.Batch, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
	}

	FGPUDrivenClusterBatchPush Push{};
	Push.ClusterCount  = Desc.ClusterCount;
	Push.Capacity      = Desc.Capacity;
	Push.EdgeThreshold = Desc.EdgeThresholdPixels;

	List.BindComputePipeline(ClusterBatchPushPipeline);
	List.BindStorageBuffer(0u, Desc.Clusters);
	List.BindStorageBuffer(1u, Desc.Batch);
	List.PushComputeConstants(ClusterBatchPushPipeline, 0u,
		static_cast<std::uint32_t>(sizeof(Push)), &Push);
	List.Dispatch((Desc.ClusterCount + 63u) / 64u, 1u, 1u);

	// The push writes the two cursors with atomics; the trim READS them, so it needs a real dependency.
	List.BufferBarrier(Desc.Batch, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::StorageReadWrite);

	FGPUDrivenClusterBatchArgsPush ArgsPush{};
	ArgsPush.Capacity = Desc.Capacity;
	List.BindComputePipeline(ClusterBatchArgsPipeline);
	List.BindStorageBuffer(0u, Desc.Batch);
	List.PushComputeConstants(ClusterBatchArgsPipeline, 0u,
		static_cast<std::uint32_t>(sizeof(ArgsPush)), &ArgsPush);
	List.Dispatch(1u, 1u, 1u);

	if (Desc.VisBuffer64.IsValid() && Desc.SwDepth.IsValid() && Desc.Width > 0u && Desc.Height > 0u
		&& EnsureSwDepthExtractPipeline())
	{
		// The extract READS the 64-bit records the rasteriser's `atomicMax` wrote (possibly in the SAME command
		// list, as the probe's composition does), so the compute -> compute dependency is explicit here.
		List.BufferBarrier(Desc.VisBuffer64, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::StorageReadWrite);
		FGPUDrivenSwDepthPush DepthPush{};
		DepthPush.Width      = Desc.Width;
		DepthPush.Height     = Desc.Height;
		DepthPush.PixelCount = Desc.Width * Desc.Height;
		List.BindComputePipeline(SwDepthExtractPipeline);
		List.BindStorageBuffer(0u, Desc.VisBuffer64);
		List.BindStorageTexture(0u, Desc.SwDepth);
		List.PushComputeConstants(SwDepthExtractPipeline, 0u,
			static_cast<std::uint32_t>(sizeof(DepthPush)), &DepthPush);
		List.Dispatch(((Desc.Width * Desc.Height) + 63u) / 64u, 1u, 1u);
	}

	VgClosedLoopStats.bClusterBatchActive = true;
	return true;
}

// ── The probe: the four-pass shading binning ───────────────────────────────────────────────────

bool FGPUDrivenModule::RecordShadeBinning(IRHI& InRHI, IRHICommandList& List,
	const FGPUDrivenShadeBinningProbeDesc& Desc)
{
	(void)InRHI;
	if (Render == nullptr || RHI == nullptr || Desc.Width == 0u || Desc.Height == 0u
		|| Desc.BinCapacity == 0u || Desc.BinCapacity > KGPUDrivenShadeBinCapacity
		|| !Desc.PixelBins.IsValid() || !Desc.Bins.IsValid() || !Desc.BinArgs.IsValid()
		|| !Desc.CompactElements.IsValid() || !Desc.Counters.IsValid())
	{
		return false;
	}
	if (!EnsureShadingBinPipelines())
	{
		return false;
	}

	if (Desc.bClear)
	{
		// The bins and the per-bin arguments are plain stores in the kernels (not atomics), so a stale record
		// from the previous frame would be read as this frame's count; the counters are `atomicAdd`-only.
		List.BufferBarrier(Desc.Bins, ERHIBufferState::StorageReadWrite, ERHIBufferState::TransferDst);
		List.FillBuffer(Desc.Bins, 0u,
			static_cast<std::uint64_t>(ShadeBinningBinWordCount(Desc.BinCapacity)) * sizeof(std::uint32_t),
			0u);
		List.BufferBarrier(Desc.Bins, ERHIBufferState::TransferDst, ERHIBufferState::StorageReadWrite);
		List.BufferBarrier(Desc.BinArgs, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		List.FillBuffer(Desc.BinArgs, 0u,
			static_cast<std::uint64_t>(ShadeBinningArgsWordCount(Desc.BinCapacity)) * sizeof(std::uint32_t),
			0u);
		List.BufferBarrier(Desc.BinArgs, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
		List.BufferBarrier(Desc.Counters, ERHIBufferState::StorageReadWrite,
			ERHIBufferState::TransferDst);
		List.FillBuffer(Desc.Counters, 0u,
			static_cast<std::uint64_t>(KGPUDrivenShadeBinCounterWords) * sizeof(std::uint32_t), 0u);
		List.BufferBarrier(Desc.Counters, ERHIBufferState::TransferDst,
			ERHIBufferState::StorageReadWrite);
	}

	FGPUDrivenShadeBinPush Push{};
	Push.Width       = Desc.Width;
	Push.Height      = Desc.Height;
	Push.BinCapacity = Desc.BinCapacity;

	const std::uint32_t QuadCount = ((Desc.Width + 1u) / 2u) * ((Desc.Height + 1u) / 2u);
	const std::uint32_t PixelCount = Desc.Width * Desc.Height;
	const std::array<std::uint32_t, 4> GroupCounts{
		(QuadCount + 63u) / 64u, // COUNT: one thread per 2x2 quad
		1u,                      // RESERVE: ONE 256-thread workgroup
		(PixelCount + 63u) / 64u, // SCATTER: one thread per pixel
		1u };                     // VALIDATE: ONE 256-thread workgroup

	for (std::uint32_t Pass = 0u; Pass < static_cast<std::uint32_t>(ShadingBinPipelines.size()); ++Pass)
	{
		if (Pass > 0u)
		{
			// COUNT -> RESERVE -> SCATTER -> VALIDATE: every pass reads what the previous one wrote.
			List.BufferBarrier(Desc.Bins, ERHIBufferState::StorageReadWrite,
				ERHIBufferState::StorageReadWrite);
			List.BufferBarrier(Desc.Counters, ERHIBufferState::StorageReadWrite,
				ERHIBufferState::StorageReadWrite);
		}
		List.BindComputePipeline(ShadingBinPipelines[Pass]);
		List.BindStorageBuffer(0u, Desc.PixelBins);
		List.BindStorageBuffer(1u, Desc.Bins);
		List.BindStorageBuffer(2u, Desc.BinArgs);
		List.BindStorageBuffer(3u, Desc.CompactElements);
		List.BindStorageBuffer(4u, Desc.Counters);
		List.PushComputeConstants(ShadingBinPipelines[Pass], 0u,
			static_cast<std::uint32_t>(sizeof(Push)), &Push);
		List.Dispatch(GroupCounts[Pass], 1u, 1u);
	}
	List.BufferBarrier(Desc.BinArgs, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::StorageReadWrite);

	VgClosedLoopStats.bShadeBinningActive = true;
	VgClosedLoopStats.ShadeBinPassesRecorded += 4u;
	return true;
}

} // namespace Maho::GPUDriven
