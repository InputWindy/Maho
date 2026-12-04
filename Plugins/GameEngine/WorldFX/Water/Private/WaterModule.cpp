/// @file
/// @brief Anonymous `Water.dll`: the Gerstner stack, the Vlachos flowmap, the Beer-Lambert optics, the
///        depth-gated refraction, the two-source foam, the Fresnel / cube reflection, the GGX glitter and
///        the Voronoi seabed caustic.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** `WaterClampWaves`, `EvaluateGerstnerCpu`, the absorption /
///     Fresnel / caustic references and the Reverse-Z reconstruction are pure value math (`WaterMath.h` +
///     the public header), so a cook / server / headless process installs this DLL and grades a buoyancy
///     rig with no `IRHI` at all.
///   - **The GPU half owns no geometry and no texture.** The mesh is generated from `gl_VertexIndex` in the
///     vertex stage, and every external texture arrives as a plain `FRHITextureHandle` in
///     `FWaterDrawDesc`. `Initialize` therefore performs ZERO uploads, and a pass performs one `memcpy`
///     into the uniform ring -- which is why `GetBlockingUploadCount()` never moves because of water.
///   - **The pipelines are built for the formats the host declared.** `FWaterConfig::ColorFormat` /
///     `DepthFormat` are read once in `Initialize`, so a pass never builds a PSO while recording.
///   - **Four fragment variants, no unbound sampler.** The optional shoreline SDF and the optional sky cube
///     each select a compiled variant rather than leaving a declared binding empty, which is the difference
///     between a legal pipeline and a validation error on a driver that checks descriptor completeness.
///   - **Reverse-Z throughout.** The water pass depth-tests with `Greater`, clears to `0.0` and reconstructs
///     the seabed through `InvViewProj`, exactly as `FMat4::Perspective` writes it.
///   - **Zero leaked GPU handles.** Every pipeline and buffer is created in `EnsureGpuResources` and
///     destroyed in `ReleaseResources` (idempotent, callable from `Shutdown` or on its own).
#include "WaterMath.h"
#include "WaterShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <Water/IWater.h>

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

/// @brief How many `CpuToGpu` frame-block slots the uniform ring owns.
///
/// A ring (not one buffer) because a frame in flight still reads the bytes it was handed: a shallow ring
/// would let the next pass's `memcpy` rewrite a block the previous frame is still consuming.
constexpr std::size_t KWaterFrameBlockSlots = 4;

/// @brief How many fragment variants the module compiles (`shore SDF` x `sky cube`).
constexpr std::size_t KWaterShaderVariants = 4;

/// @brief The variant index of `(bShoreSdf, bSkyCube)`.
[[nodiscard]] constexpr std::size_t WaterVariantOf(bool bShoreSdf, bool bSkyCube) noexcept
{
	return (bShoreSdf ? 1u : 0u) | (bSkyCube ? 2u : 0u);
}

/// @brief The anonymous `Water` module: `IModule` lifecycle plus the whole service.
class FWaterModule final
	: public IModule
	, public IWaterService
{
public:
	FWaterModule() = default;
	~FWaterModule() override = default;

	FWaterModule(const FWaterModule&)            = delete;
	FWaterModule& operator=(const FWaterModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── The CPU half ──────────────────────────────────────────────────────────────────────────
	bool Initialize(const FWaterConfig& InConfig) override;
	void ReleaseResources() override { ReleaseGpuResources(); }
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] bool IsGpuReady() const noexcept override { return bGpuReady; }
	[[nodiscard]] FWaterConfig GetConfig() const noexcept override { return Config; }
	[[nodiscard]] std::span<const FGerstnerWave> GetWaves() const noexcept override
	{
		return std::span<const FGerstnerWave>(Resolved.Waves.data(),
			static_cast<std::size_t>(Resolved.Count));
	}
	[[nodiscard]] float GetTotalSteepness() const noexcept override { return Resolved.TotalSteepness; }
	[[nodiscard]] bool EvaluateGerstnerCpu(
		float WorldX, float WorldZ, float TimeSeconds, FWaterSurfaceSample& OutSample) const override;

	// ── The GPU half ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool BuildGpuFrame(const FWaterDrawDesc& Desc, FWaterGpuFrame& OutFrame) const override;
	[[nodiscard]] bool RecordWaterPass(
		IRHI& Rhi, IRHICommandList& List, const FWaterDrawDesc& Desc) override;
	[[nodiscard]] FWaterStats GetStats() const noexcept override { return Stats; }

private:
	/// @brief Creates (or re-creates) the four pipelines and the uniform ring.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief Releases every GPU object (idempotent).
	void ReleaseGpuResources();

	/// @brief Fills the frame block from the configuration and the draw description.
	void FillGpuFrame(const FWaterDrawDesc& Desc, FWaterGpuFrame& OutFrame) const noexcept;

	/// @brief Uploads `Frame` into the ring and hands back the slot it landed in.
	[[nodiscard]] FRHIBufferHandle UploadFrameBlock(IRHI& Rhi, const FWaterGpuFrame& Frame);

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	IRHI*           RHI    = nullptr;
	IRenderService* Render = nullptr;

	FWaterConfig             Config{};
	WaterMath::FResolvedWaves Resolved{};

	bool bInitialized = false;
	bool bGpuReady    = false;

	/// @brief `Variant = (bShoreSdf ? 1 : 0) | (bSkyCube ? 2 : 0)`, see `WaterShaders::BuildFragmentGlsl`.
	std::array<FRHIPipelineHandle, KWaterShaderVariants> Pipelines{};

	std::vector<FRHIBufferHandle> FrameBlocks;
	std::size_t                   FrameCursor = 0;

	mutable FWaterStats Stats{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FWaterModule::Startup(FModuleContext& Context)
{
	if (GetWater() != nullptr)
	{
		MAHO_LOG_ERROR("Water", "an IWaterService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a cook process installs this DLL and grades the whole CPU
	// reference surface (wave clamp, absorption, Fresnel, Reverse-Z reconstruction) with no GPU at all.
	RHI    = GetRHI();
	Render = GetRenderService();

	if (!Context.Services.Register<IWaterService>(static_cast<IWaterService*>(this)))
	{
		MAHO_LOG_ERROR("Water", "the IWaterService slot was rejected by the service registry");
		return false;
	}

	const WaterMath::FResolvedWaves Startup =
		WaterMath::ResolveWaves(WaterMath::NormalizeConfig(Config));
	MAHO_LOG_INFO("Water",
		"installed ({} Gerstner trains, steepness budget {:.3f} -> {:.3f}; Beer-Lambert {:.2f}/{:.2f}/{:.2f}; "
		"F0 {:.3f}; SDF + cube reflection variants {}; mesh {}x{} quads)",
		static_cast<unsigned long long>(Startup.Count),
		static_cast<double>(Startup.RawTotalSteepness), static_cast<double>(Startup.TotalSteepness),
		static_cast<double>(Config.AbsorptionRGB.X), static_cast<double>(Config.AbsorptionRGB.Y),
		static_cast<double>(Config.AbsorptionRGB.Z), static_cast<double>(Config.F0),
		(RHI != nullptr && Render != nullptr) ? "ready" : "CPU-only (no renderer installed)",
		static_cast<unsigned long long>(Config.MeshResolution),
		static_cast<unsigned long long>(Config.MeshResolution));
	return true;
}

void FWaterModule::Shutdown(FModuleContext& Context)
{
	ReleaseGpuResources();
	Shutdown();
	(void)Context.Services.Unregister<IWaterService>(static_cast<IWaterService*>(this));
	MAHO_LOG_INFO("Water", "shut down (every pipeline and the uniform ring released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FWaterModule::Initialize(const FWaterConfig& InConfig)
{
	// A second `Initialize` is a legal re-configuration: the GPU side is released first so a device that
	// went away (or a hot-reloaded renderer) can never leave a stale handle behind.
	ReleaseGpuResources();
	Stats = FWaterStats{};

	Config = WaterMath::NormalizeConfig(InConfig);
	Resolved = WaterMath::ResolveWaves(Config);

	Stats.LiveWaveCount = Resolved.Count;
	Stats.TotalSteepness = Resolved.TotalSteepness;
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
			MAHO_LOG_ERROR("Water", "the GPU half could not be created; the CPU half stays live");
			ReleaseGpuResources();
		}
	}

	MAHO_LOG_INFO("Water",
		"configured: {} live trains, total steepness {:.4f} (raw {:.4f}{}); level {:.2f} m; "
		"Jacobian headroom {:.4f}; gpu {}",
		static_cast<unsigned long long>(Resolved.Count), static_cast<double>(Resolved.TotalSteepness),
		static_cast<double>(Resolved.RawTotalSteepness), Resolved.bClamped ? ", CLAMPED" : "",
		static_cast<double>(Config.WaterLevelY),
		static_cast<double>(WaterMath::JacobianHeadroom(Resolved.TotalSteepness)),
		bGpuReady ? "ready" : "absent");
	return true;
}

void FWaterModule::Shutdown()
{
	ReleaseGpuResources();
	Resolved = WaterMath::FResolvedWaves{};
	Stats = FWaterStats{};
	bInitialized = false;
}

bool FWaterModule::EvaluateGerstnerCpu(
	float WorldX, float WorldZ, float TimeSeconds, FWaterSurfaceSample& OutSample) const
{
	if (!bInitialized)
	{
		return false;
	}
	OutSample = FWaterSurfaceSample{};
	// Explicit namespace qualification: unqualified `EvaluateGerstnerCpu` would find this very member.
	return Maho::EvaluateGerstnerCpu(std::span<const FGerstnerWave>(Resolved.Waves.data(),
										static_cast<std::size_t>(Resolved.Count)),
		WorldX, WorldZ, TimeSeconds, Config.WaterLevelY, OutSample);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FWaterModule::EnsureGpuResources()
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

	// ── 1) The GLSL -> SPIR-V bridge (the renderer owns it; this plugin never sees a GLSL compiler) ──
	std::vector<std::uint32_t> VertexSpirv;
	if (!Render->CompileGlslStageToSpirv(WaterShaders::BuildVertexGlsl(), EShaderStageType::Vertex,
			VertexSpirv))
	{
		MAHO_LOG_ERROR("Water", "the water vertex stage failed to compile to SPIR-V");
		return false;
	}

	// ── 2) The four fragment variants (`+SDF` x `+cube`), each with its OWN binding set ────────────
	for (std::uint32_t Variant = 0; Variant < KWaterShaderVariants; ++Variant)
	{
		const bool bShoreSdf = (Variant & 1u) != 0u;
		const bool bSkyCube  = (Variant & 2u) != 0u;

		std::vector<std::uint32_t> FragmentSpirv;
		if (!Render->CompileGlslStageToSpirv(WaterShaders::BuildFragmentGlsl(bShoreSdf, bSkyCube),
				EShaderStageType::Fragment, FragmentSpirv))
		{
			MAHO_LOG_ERROR("Water", "fragment variant {} (sdf {}, cube {}) failed to compile to SPIR-V",
				static_cast<unsigned long long>(Variant), bShoreSdf ? "on" : "off", bSkyCube ? "on" : "off");
			return false;
		}

		FRHIGraphicsPipelineDesc Desc{};
		Desc.VertexSpirv = std::span<const std::uint32_t>(VertexSpirv.data(), VertexSpirv.size());
		Desc.FragmentSpirv = std::span<const std::uint32_t>(FragmentSpirv.data(), FragmentSpirv.size());
		// NO vertex input at all: the mesh is decoded from `gl_VertexIndex`, so there is no buffer to bind
		// and no mesh to upload -- the whole geometry costs zero bytes of bandwidth.
		Desc.VertexBindings = std::span<const FRHIVertexBinding>();
		Desc.VertexAttributes = std::span<const FRHIVertexAttribute>();
		Desc.ColorFormat = Config.ColorFormat;
		Desc.DepthFormat = Config.DepthFormat;
		Desc.PushConstantBytes = static_cast<std::uint32_t>(sizeof(FWaterPassPush));
		Desc.UniformBindingCount = 1; // 0 = the water frame block
		// 4 = scene colour, 5 = scene depth, 6/7 = the optional SDF / cube.
		Desc.SampledTextureBindingCount = 2u + (bShoreSdf ? 1u : 0u) + (bSkyCube ? 1u : 0u);
		Desc.CullMode = ERHICullMode::None;
		// Reverse-Z: near == 1.0, far == 0.0, so a nearer fragment has the GREATER depth.
		Desc.DepthCompareOp = ERHICompareOp::Greater;
		Desc.bDepthTest = true;
		Desc.bDepthWrite = true;
		Desc.DebugName = "Water.Surface";
		Pipelines[Variant] = Rhi.CreateGraphicsPipeline(Desc);
		if (!Pipelines[Variant].IsValid())
		{
			MAHO_LOG_ERROR("Water", "fragment variant {} pipeline could not be created",
				static_cast<unsigned long long>(Variant));
			return false;
		}
	}

	// ── 3) The per-frame uniform ring (`CpuToGpu`: a `memcpy`, never a blocking upload) ────────────
	const std::uint64_t BlockBytes = static_cast<std::uint64_t>(sizeof(FWaterGpuFrame));
	for (std::size_t Slot = 0; Slot < KWaterFrameBlockSlots; ++Slot)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = BlockBytes;
		BlockDesc.Usage = ERHIBufferUsage::Uniform;
		BlockDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Water.FrameBlock";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("Water", "the frame-block ring could not be created");
			return false;
		}
		FrameBlocks.push_back(Block);
	}

	bGpuReady = true;
	++Stats.GpuInitializations;
	return true;
}

void FWaterModule::ReleaseGpuResources()
{
	// Idempotent at ANY point: a partially created set is released exactly like a complete one.
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		for (FRHIPipelineHandle& Pipeline : Pipelines)
		{
			if (Pipeline.IsValid())
			{
				Rhi.DestroyPipeline(Pipeline);
			}
			Pipeline = FRHIPipelineHandle{};
		}
		for (FRHIBufferHandle& Block : FrameBlocks)
		{
			if (Block.IsValid())
			{
				Rhi.DestroyBuffer(Block);
			}
		}
	}

	FrameBlocks.clear();
	FrameCursor = 0;
	bGpuReady = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FWaterModule::FillGpuFrame(const FWaterDrawDesc& Desc, FWaterGpuFrame& OutFrame) const noexcept
{
	OutFrame.ViewProj = Desc.ViewProj;
	OutFrame.InvViewProj = Desc.InvViewProj;
	OutFrame.CameraPosition = FVec4{ Desc.CameraPos.X, Desc.CameraPos.Y, Desc.CameraPos.Z, Desc.TimeSeconds };

	FVec3 Sun = Desc.SunDirection.Normalized();
	if (!(Sun.LengthSq() > 1.0e-6f))
	{
		Sun = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	OutFrame.SunDirection = FVec4{ Sun.X, Sun.Y, Sun.Z, (Desc.SunIntensity > 0.0f) ? Desc.SunIntensity : 0.0f };

	OutFrame.SurfaceParams = FVec4{ Config.WaterLevelY, static_cast<float>(Resolved.Count),
		Resolved.TotalSteepness, Config.MeshWorldSize };
	OutFrame.Absorption = FVec4{ Config.AbsorptionRGB.X, Config.AbsorptionRGB.Y, Config.AbsorptionRGB.Z,
		Config.MaxWaterDepth };
	OutFrame.Optics = FVec4{ Config.F0, Config.Roughness, Config.RefractionStrength, Config.FoamDepth };
	OutFrame.Foam = FVec4{ Config.FoamIntensity, Config.FoamNoiseScale, Desc.ShoreSdfFoamRange,
		(Desc.ShoreSdfWorldSize > 1.0f) ? Desc.ShoreSdfWorldSize : Config.MeshWorldSize };

	// The flow phases are a pure function of time, so the CPU mirror (`WaterFlowPhasesCpu`) and the shader
	// read the same two numbers instead of each deriving `fract()` from a float clock.
	const FWaterFlowPhases Phases = WaterFlowPhasesCpu(Desc.TimeSeconds, Config.FlowSpeed);
	OutFrame.Caustics = FVec4{ Config.CausticsStrength, Config.CausticsScale, Desc.TimeSeconds,
		Config.CausticsDepthFalloff };
	OutFrame.Flow = FVec4{ Config.FlowSpeed, Config.FlowScale, Phases.Phase0, Phases.Phase1 };
	OutFrame.Scatter = FVec4{ Config.ScatterColor.X, Config.ScatterColor.Y, Config.ScatterColor.Z,
		Config.FlowNormalStrength };
	OutFrame.Extent = FVec4{ static_cast<float>(Desc.Extent.Width), static_cast<float>(Desc.Extent.Height),
		(Desc.Extent.Width > 0u) ? (1.0f / static_cast<float>(Desc.Extent.Width)) : 0.0f,
		(Desc.Extent.Height > 0u) ? (1.0f / static_cast<float>(Desc.Extent.Height)) : 0.0f };

	WaterMath::FillWaveRows(Resolved, std::span<FVec4>(OutFrame.Waves.data(), OutFrame.Waves.size()),
		std::span<FVec4>(OutFrame.WavePhase.data(), OutFrame.WavePhase.size()));
}

bool FWaterModule::BuildGpuFrame(const FWaterDrawDesc& Desc, FWaterGpuFrame& OutFrame) const
{
	if (!bInitialized)
	{
		return false;
	}
	FillGpuFrame(Desc, OutFrame);
	return true;
}

FRHIBufferHandle FWaterModule::UploadFrameBlock(IRHI& Rhi, const FWaterGpuFrame& Frame)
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
	if (!Rhi.UploadBuffer(Block, std::as_bytes(std::span<const FWaterGpuFrame>(&Frame, 1))))
	{
		return FRHIBufferHandle{};
	}
	return Block;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Recording
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FWaterModule::RecordWaterPass(IRHI& Rhi, IRHICommandList& List, const FWaterDrawDesc& Desc)
{
	if (!bGpuReady || !Desc.ColorTarget.IsValid() || !Desc.DepthTarget.IsValid()
		|| Desc.Extent.Width == 0u || Desc.Extent.Height == 0u)
	{
		return false;
	}
	// Both mandatory inputs: without the opaque snapshot there is nothing to refract, and without its
	// Reverse-Z depth there is no water depth at all. The two OPTIONAL inputs select the variant instead.
	if (!Desc.SceneColorTexture.IsValid() || !Desc.SceneDepthTexture.IsValid())
	{
		return false;
	}

	const bool bShoreSdf = Desc.ShoreDistanceSdf.IsValid();
	const bool bSkyCube  = Desc.SkyReflectionCube.IsValid();
	const std::size_t Variant = WaterVariantOf(bShoreSdf, bSkyCube);
	const FRHIPipelineHandle Pipeline = Pipelines[Variant];
	if (!Pipeline.IsValid())
	{
		return false;
	}

	// 1) The frame block (`CpuToGpu`, so zero blocking uploads).
	FWaterGpuFrame Frame{};
	FillGpuFrame(Desc, Frame);
	const FRHIBufferHandle Block = UploadFrameBlock(Rhi, Frame);
	if (!Block.IsValid())
	{
		return false;
	}

	FWaterPassPush Push{};
	Push.MeshResolution = static_cast<float>(Config.MeshResolution);
	Push.MeshWorldSize = Config.MeshWorldSize;

	// The patch centre (`uMeshParams.zw`) is the WHOLE placement of the mesh:
	//   - anchored: the caller's world centre, so a lake keeps every vertex on a fixed world position;
	//   - open ocean: the eye snapped down to a whole cell, so the patch still follows the eye but a
	//     vertex offset is always a multiple of the cell -- `floor` is what removes the "swimming" that
	//     a raw camera position produces (every frame's vertices would otherwise land between two cells).
	const float CellSize = (Config.MeshWorldSize > 1.0f
			&& Config.MeshResolution > 0u)
		? (Config.MeshWorldSize / static_cast<float>(Config.MeshResolution))
		: 1.0f;
	if (Desc.bAnchorMeshToWorld)
	{
		Push.MeshCenterX = Desc.MeshCenterXZ.X;
		Push.MeshCenterZ = Desc.MeshCenterXZ.Y;
	}
	else
	{
		Push.MeshCenterX = std::floor(Desc.CameraPos.X / CellSize) * CellSize;
		Push.MeshCenterZ = std::floor(Desc.CameraPos.Z / CellSize) * CellSize;
	}

	// 2) Record: transition, clear, bind the four slots, draw the whole patch in ONE call.
	List.TransitionTexture(Desc.ColorTarget, Desc.ColorCurrentState, ERHITextureState::ColorAttachment);
	List.TransitionTexture(Desc.DepthTarget, Desc.DepthCurrentState,
		ERHITextureState::DepthStencilAttachment);

	FRHIRenderingColorAttachment ColorAttachment{};
	ColorAttachment.Texture = Desc.ColorTarget;
	ColorAttachment.LoadOp = Desc.bClearColor ? ERHILoadOp::Clear : ERHILoadOp::Load;
	ColorAttachment.StoreOp = ERHIStoreOp::Store;
	ColorAttachment.ClearValue = Desc.ClearColor;

	FRHIRenderingDepthAttachment DepthAttachment{};
	DepthAttachment.Texture = Desc.DepthTarget;
	DepthAttachment.LoadOp = Desc.bClearDepth ? ERHILoadOp::Clear : ERHILoadOp::Load;
	DepthAttachment.StoreOp = ERHIStoreOp::Store;
	DepthAttachment.ClearDepth = Desc.ClearDepth;

	FRHIRenderingInfo Info{};
	Info.RenderArea = Desc.Extent;
	Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
	Info.DepthAttachment = &DepthAttachment;

	List.BeginRendering(Info);
	List.BindPipeline(Pipeline);
	List.BindUniformBuffer(0, Block);

	// Slot order is the variant's own: 0 = scene colour, 1 = scene depth, then the optional pair. The cube
	// takes the LAST slot, which is what `BuildFragmentGlsl` declares for the `both` case.
	List.BindSampledTexture(0, Desc.SceneColorTexture, ERHISamplerType::LinearClamp);
	//
	// `NearestClamp` for the depth: a reversed-Z depth is a DISTANCE encoded in a float, and a hardware
	// bilinear tap across a silhouette would invent a seabed position that exists nowhere -- the classic
	// halo around a foreground object. One exact texel is the honest read.
	List.BindSampledTexture(1, Desc.SceneDepthTexture, ERHISamplerType::NearestClamp);
	std::uint32_t Slot = 2;
	if (bShoreSdf)
	{
		List.BindSampledTexture(Slot, Desc.ShoreDistanceSdf, ERHISamplerType::LinearClamp);
		++Slot;
	}
	if (bSkyCube)
	{
		List.BindSampledTexture(Slot, Desc.SkyReflectionCube, ERHISamplerType::LinearClamp);
	}

	List.SetViewport(0.0f, 0.0f, static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height));
	List.SetScissor(0, 0, Desc.Extent.Width, Desc.Extent.Height);
	List.PushConstants(Pipeline, 0u, static_cast<std::uint32_t>(sizeof(Push)), &Push);

	const std::uint32_t Vertices = Config.MeshResolution * Config.MeshResolution * 6u;
	List.Draw(Vertices);
	List.EndRendering();

	++Stats.WaterPasses;
	Stats.DrawnVertices = Vertices;
	Stats.DrawnTriangles = Config.MeshResolution * Config.MeshResolution * 2u;
	return true;
}

} // namespace

// No runtime dependency: the CPU reference is pure value math, every external texture arrives as a plain
// handle and every GPU object is created only when the host calls `Initialize`.
static constexpr const char* KWaterDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FWaterModule, "Water", KWaterDependencies)
