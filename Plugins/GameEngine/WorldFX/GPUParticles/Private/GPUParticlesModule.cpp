/// @file
/// @brief Anonymous `GPUParticles.dll`: the pure-GPU `Emit -> Simulate -> Compact -> DrawIndexedIndirect`
///        loop (curl-noise turbulence + gravity / wind / drag + full-scene VoxelSDF collision + a
///        `GroundPlaneY` fallback) and its deterministic CPU mirror for the Vulkan 1.1 / Mobile track.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** The curl field, the SDF resolve, the Reverse-Z
///     linearisation, the spawn kernel and the whole host frame are pure value math
///     (`Public/GPUParticles/IGPUParticles.h` + `GPUParticlesMath.h`), so a cook / server / headless
///     process installs this DLL and grades the turbulence, the lifetime recycling and both collision
///     paths with no `IRHI` at all.
///   - **The GPU half owns NO scene resource.** The two SDF volumes, the billboard's colour / depth
///     targets and the soft-particle scene depth all arrive as bare `FRHITextureHandle`s in
///     `FParticlesFrameDesc`, which is what keeps this DLL independent of `VoxelSDF` (and of every other
///     WorldFX sibling) at link time: `dumpbin /DEPENDENTS` shows `MahoCore.dll + CRT + KERNEL32.dll`.
///   - **Nothing on the frame path blocks.** The per-frame block is `CpuToGpu` (a `memcpy`), the particles
///     are produced by compute dispatches, the alive count is produced on the device and consumed by
///     `DrawIndexedIndirect`, and the fallback's `memcpy` into the mapped record buffer is not a blocking
///     upload either. No host ever learns a particle count from the device.
///   - **The parity schedule is what makes the atomic append safe.** `Emit` reads the dead list of parity
///     `p ^ 1` and zeroes the counters of parity `p`; `Compact` appends into parity `p`; `Draw` reads
///     parity `p`. No dispatch therefore resets a counter another thread of the same dispatch appends to,
///     and the frame that follows is guaranteed to start from a list the previous frame finished.
///   - **Zero leaked GPU handles.** Every buffer, texture and pipeline is created in `EnsureGpuResources`
///     and destroyed in `ReleaseGpuResources` (idempotent, callable from `Shutdown` or on its own).
#include "GPUParticlesMath.h"
#include "GPUParticlesShaders.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <GPUParticles/IGPUParticles.h>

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
using namespace Maho::GPUParticlesDetail;

/// @brief How many `CpuToGpu` frame-block slots the uniform ring owns.
///
/// A ring (not one buffer) because a frame in flight still reads the bytes it was handed: a shallow ring
/// would let the next pass's `memcpy` rewrite a block the previous frame is still consuming.
constexpr std::size_t KParticlesFrameBlockSlots = 4;

/// @brief Bytes of the args + counters block (`FRHIDrawIndexedIndirectCommand` + eight counters).
constexpr std::uint64_t KParticlesArgsBytes = 64u;

/// @brief Bytes of the constant quad index buffer (`{0,1,2, 0,2,3}`).
constexpr std::uint64_t KParticlesQuadIndexBytes =
	static_cast<std::uint64_t>(KGPUParticlesIndexCount) * sizeof(std::uint32_t);

/// @brief How many blend variants the draw pass builds (Additive / AlphaBlend).
constexpr std::size_t KParticlesDrawVariants = 2;

/// @brief The variant index of `EParticleBlendMode`.
[[nodiscard]] constexpr std::size_t ParticleVariantOf(EParticleBlendMode Mode) noexcept
{
	return (Mode == EParticleBlendMode::AlphaBlend) ? 1u : 0u;
}

/// @brief The anonymous `GPUParticles` module: `IModule` lifecycle plus the whole service.
class FGPUParticlesModule final
	: public IModule
	, public IGPUParticlesService
{
public:
	FGPUParticlesModule() = default;
	~FGPUParticlesModule() override = default;

	FGPUParticlesModule(const FGPUParticlesModule&)            = delete;
	FGPUParticlesModule& operator=(const FGPUParticlesModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── The CPU half ──────────────────────────────────────────────────────────────────────────
	bool Initialize(const FParticlesConfig& InConfig) override;
	void ReleaseResources() override { ReleaseGpuResources(); }
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] bool IsGpuReady() const noexcept override { return bGpuReady; }
	[[nodiscard]] bool IsGpuSimulationActive() const noexcept override { return bGpuSimulation; }
	[[nodiscard]] FParticlesConfig GetConfig() const noexcept override { return Config; }
	[[nodiscard]] EParticleSimulationPath GetSimulationPath() const noexcept override
	{
		return bGpuSimulation ? EParticleSimulationPath::GpuCompute
							  : EParticleSimulationPath::CpuFallback;
	}
	[[nodiscard]] bool BuildGpuFrame(const FParticlesFrameDesc& Desc,
		FParticleGpuFrame& OutFrame) override;
	std::uint32_t SimulateFrameCpu(const FParticlesFrameDesc& Desc) override;
	[[nodiscard]] std::span<const FGpuParticle> GetCpuParticles() const noexcept override
	{
		return std::span<const FGpuParticle>(CpuState.Particles.data(), CpuState.Particles.size());
	}

	// ── The GPU half ──────────────────────────────────────────────────────────────────────────
	[[nodiscard]] bool RecordEmitPass(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) override;
	[[nodiscard]] bool RecordSimulatePass(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) override;
	[[nodiscard]] bool RecordCompactPass(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) override;
	[[nodiscard]] bool RecordDrawPass(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) override;
	[[nodiscard]] bool RecordFrame(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) override;

	[[nodiscard]] FRHIBufferHandle GetParticleBuffer() const noexcept override { return ParticleBuffer; }
	[[nodiscard]] FRHIBufferHandle GetIndirectArgsBuffer() const noexcept override { return ArgsBuffer; }
	[[nodiscard]] FRHIBufferHandle GetIndexListBuffer() const noexcept override { return IndexListBuffer; }
	[[nodiscard]] std::uint32_t GetParticleCapacity() const noexcept override { return Capacity; }
	[[nodiscard]] std::uint32_t GetCurrentParity() const noexcept override { return ActiveParity; }
	[[nodiscard]] FParticlesStats GetStats() const noexcept override { return Stats; }

private:
	/// @brief Creates (or re-creates) every buffer, the fallback textures, the pipelines and the ring.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief Releases every GPU object (idempotent).
	void ReleaseGpuResources();

	/// @brief Uploads `Frame` into the ring and hands back the slot it landed in.
	[[nodiscard]] FRHIBufferHandle UploadFrameBlock(IRHI& Rhi, const FParticleGpuFrame& Frame);

	/// @brief The clamped emitter count of one frame description.
	[[nodiscard]] std::uint32_t FrameEmitterCount(const FParticlesFrameDesc& Desc) const noexcept;

	/// @brief Advances (optionally) and caches this frame's sixteen spawn counts + the spawn bound.
	void PrepareEmitCounts(const FParticlesFrameDesc& Desc, bool bAdvance);

	/// @brief Builds and uploads this sequence's frame block (the four passes share ONE block).
	[[nodiscard]] FRHIBufferHandle PrepareFrameBlock(IRHI& Rhi, const FParticlesFrameDesc& Desc);

	/// @brief Records the host frame and uploads its two buffers (the Vulkan 1.1 / Mobile path).
	[[nodiscard]] bool RecordCpuFrame(IRHI& Rhi, const FParticlesFrameDesc& Desc);

	/// @brief Records `Tracked -> Target` on `Buffer` unless it is already in `Target`.
	void EnsureBufferState(IRHICommandList& List, FRHIBufferHandle Buffer, ERHIBufferState& Tracked,
		ERHIBufferState Target);

	/// @brief Primes the 1x1 fallback depth to `0.0` (sky) once, through a recorded clear.
	void PrimeFallbackDepth(IRHICommandList& List);

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	IRHI*           RHI    = nullptr;
	IRenderService* Render = nullptr;

	FParticlesConfig Config{};
	std::uint32_t    Capacity      = 0;

	bool bInitialized   = false;
	bool bGpuReady      = false;
	bool bGpuSimulation = false;
	bool bFramePending  = false;
	bool bFallbackDepthPrimed = false;
	bool bEmitCountsValid     = false;
	bool bEmitCountsWarned    = false;

	// Buffers.
	FRHIBufferHandle ParticleBuffer{};
	FRHIBufferHandle ArgsBuffer{};
	FRHIBufferHandle IndexListBuffer{};
	FRHIBufferHandle QuadIndices{};

	// The 1x1x1 fallback SDF pair (so the Simulate pipeline's two samplers are ALWAYS bound) and the 1x1
	// fallback scene depth (so the Draw pipeline's sampler is always bound).
	FRHITextureHandle FallbackSdfIndirection{};
	FRHITextureHandle FallbackSdfPool{};
	FRHITextureHandle FallbackSceneDepth{};

	// Pipelines.
	FRHIComputePipelineHandle EmitPipeline{};
	FRHIComputePipelineHandle SimulatePipeline{};
	FRHIComputePipelineHandle CompactPipeline{};
	std::array<FRHIPipelineHandle, KParticlesDrawVariants> DrawPipelines{};

	// The uniform ring.
	std::vector<FRHIBufferHandle> FrameBlocks;
	std::size_t                   FrameCursor = 0;

	// The states the three storage buffers were last left in (so every barrier names a real pair).
	ERHIBufferState ParticleState  = ERHIBufferState::Undefined;
	ERHIBufferState ArgsState      = ERHIBufferState::Undefined;
	ERHIBufferState IndexListState = ERHIBufferState::Undefined;

	// The parity schedule: `ActiveParity` is this frame's (what Compact writes / Draw reads), and
	// `NextParity` is the one the following frame will write.
	std::uint32_t ActiveParity = 0u;
	std::uint32_t NextParity   = 0u;

	// This frame's spawn counts + bound (the accumulator lives on the GPU path here, and inside
	// `CpuState` on the fallback path -- exactly one of the two is ever live).
	FEmitterAccumulators GpuAccumulators{};
	float                EmitCounts[KGPUParticlesMaxEmitters] = {};
	std::uint32_t        SpawnBound = 0u;
	std::uint32_t        EmitterCount = 0u;

	// The frame block the current pass sequence uploaded (so the four passes share ONE memcpy).
	FRHIBufferHandle ActiveFrameBlock{};

	// The host mirror (the fallback path's authority; empty on the GPU path until it is asked for).
	FCpuParticlesState CpuState{};
	std::vector<std::byte> ScratchUpload;

	mutable FParticlesStats Stats{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FGPUParticlesModule::Startup(FModuleContext& Context)
{
	if (GetGPUParticles() != nullptr)
	{
		MAHO_LOG_ERROR("GPUParticles", "an IGPUParticlesService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL: a cook process installs this DLL and grades the whole CPU
	// reference surface (curl field, spawn kernel, lifetime recycling, both collision paths) with no GPU.
	RHI    = GetRHI();
	Render = GetRenderService();

	if (!Context.Services.Register<IGPUParticlesService>(static_cast<IGPUParticlesService*>(this)))
	{
		MAHO_LOG_ERROR("GPUParticles", "the IGPUParticlesService slot was rejected by the registry");
		return false;
	}

	MAHO_LOG_INFO("GPUParticles",
		"installed ({} B per particle, up to {} particles / {} emitters, curl step {:.2f}, SDF collision "
		"via two bare 3D textures, {} blend modes)",
		static_cast<unsigned long long>(KGPUParticlesParticleBytes),
		static_cast<unsigned long long>(KGPUParticlesMaxCapacity),
		static_cast<unsigned long long>(KGPUParticlesMaxEmitters),
		static_cast<double>(KGPUParticlesCurlStep), 2);
	return true;
}

void FGPUParticlesModule::Shutdown(FModuleContext& Context)
{
	ReleaseGpuResources();
	Shutdown();
	(void)Context.Services.Unregister<IGPUParticlesService>(static_cast<IGPUParticlesService*>(this));
	MAHO_LOG_INFO("GPUParticles",
		"shut down (the record / args / index buffers, the fallback textures and all five pipelines released)");
}

bool FGPUParticlesModule::Initialize(const FParticlesConfig& InConfig)
{
	// A second `Initialize` is a legal re-configuration: the GPU side is released first so a device that
	// went away (or a hot-reloaded renderer) can never leave a stale handle behind.
	ReleaseGpuResources();
	Stats = FParticlesStats{};

	Config     = ResolveConfig(InConfig);
	Capacity   = Config.MaxParticles;
	bInitialized = true;

	// The parity schedule restarts with the system: parity 0 writes first (and therefore reads the primed
	// parity-1 dead list).
	ActiveParity      = 0u;
	NextParity        = 0u;
	bFramePending     = false;
	bEmitCountsValid  = false;
	SpawnBound        = 0u;
	EmitterCount      = 0u;
	GpuAccumulators   = FEmitterAccumulators{};
	for (float& Count : EmitCounts)
	{
		Count = 0.0f;
	}

	CpuState = FCpuParticlesState{};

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
			MAHO_LOG_ERROR("GPUParticles", "the GPU half could not be created; the CPU half stays live");
			ReleaseGpuResources();
		}
	}

	MAHO_LOG_INFO("GPUParticles",
		"configured: capacity {}, up to {} emitters, soft distance {:.2f} m, near/far {:.2f}/{:.0f}, "
		"{} collision sub-steps; {}, gpu {}",
		static_cast<unsigned long long>(Capacity),
		static_cast<unsigned long long>(Config.MaxEmitters),
		static_cast<double>(Config.SoftParticleDistance), static_cast<double>(Config.NearZ),
		static_cast<double>(Config.FarZ), static_cast<unsigned long long>(Config.CollisionSubSteps),
		bGpuSimulation ? "GPU compute + DrawIndexedIndirect" : "CPU fallback + DrawIndexed",
		bGpuReady ? "ready" : "absent");
	return true;
}

void FGPUParticlesModule::Shutdown()
{
	ReleaseGpuResources();
	CpuState = FCpuParticlesState{};
	ScratchUpload.clear();
	bInitialized = false;
	bEmitCountsValid = false;
	SpawnBound = 0u;
	EmitterCount = 0u;
	ActiveFrameBlock = FRHIBufferHandle{};
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FGPUParticlesModule::EnsureGpuResources()
{
	if (bGpuReady)
	{
		return true;
	}
	if (RHI == nullptr || Render == nullptr || !Render->IsInitialized() || Capacity == 0u)
	{
		return false;
	}
	IRHI& Rhi = *RHI;

	// ── 0) Which path is available? ───────────────────────────────────────────────────────────────
	// `IRHICommandList::DrawIndexedIndirect` is a documented no-op stub on the Vulkan 1.1 / Mobile track,
	// so the device-side loop is only the authority when the device is NOT on that track. The fallback
	// draws the SAME particles through ONE `DrawIndexed`, so the API is identical either way.
	const FRHICapabilities& Caps = Rhi.GetCapabilities();
	bGpuSimulation = (Caps.FeatureLevel != ERHIFeatureLevel::Mobile);

	// ── 1) The 64 B record buffer ────────────────────────────────────────────────────────────────
	// On the GPU path it is device-local and only the dispatches touch it; on the CPU path it has to be
	// host-visible because the fallback memcpy's the identical records into it (a mapped write, so
	// `GetBlockingUploadCount()` does not move either way).
	const std::uint64_t ParticleBytes =
		static_cast<std::uint64_t>(Capacity) * KGPUParticlesParticleBytes;
	FRHIBufferDesc ParticleDesc{};
	ParticleDesc.SizeBytes = ParticleBytes;
	ParticleDesc.Usage = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	ParticleDesc.Memory = bGpuSimulation ? ERHIMemoryUsage::GpuOnly : ERHIMemoryUsage::CpuToGpu;
	ParticleDesc.DebugName = "Particles.Records";
	ParticleBuffer = Rhi.CreateBuffer(ParticleDesc);
	if (!ParticleBuffer.IsValid())
	{
		MAHO_LOG_ERROR("GPUParticles", "the {} byte particle buffer could not be created",
			static_cast<unsigned long long>(ParticleBytes));
		return false;
	}
	{
		// A dead record is `VelocityAndLife.W <= 0`, so an uninitialised slot could otherwise be
		// classified as ALIVE and hand NaN physics to the first Simulate pass. One zero-fill at INIT
		// (never on the frame path) makes "nothing has spawned yet" a defined state on both paths.
		ScratchUpload.assign(static_cast<std::size_t>(ParticleBytes), std::byte{ 0 });
		if (!Rhi.UploadBuffer(ParticleBuffer,
				std::as_bytes(std::span<const std::byte>(ScratchUpload))))
		{
			MAHO_LOG_ERROR("GPUParticles", "the particle buffer could not be initialised");
			return false;
		}
		ScratchUpload.clear();
	}

	// ── 2) The indirect arguments + the parity-paired counters ───────────────────────────────────
	FRHIBufferDesc ArgsDesc{};
	ArgsDesc.SizeBytes = KParticlesArgsBytes;
	ArgsDesc.Usage = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
		| ERHIBufferUsage::TransferDst;
	ArgsDesc.Memory = ERHIMemoryUsage::GpuOnly;
	ArgsDesc.DebugName = "Particles.IndirectArgs";
	ArgsBuffer = Rhi.CreateBuffer(ArgsDesc);
	if (!ArgsBuffer.IsValid())
	{
		MAHO_LOG_ERROR("GPUParticles", "the indirect argument buffer could not be created");
		return false;
	}
	{
		// A valid, EMPTY command: `indexCount == 6`, `instanceCount == 0`. The emit dispatch rewrites it
		// every frame, but the first frame's draw is well formed even if a host skips the emit.
		std::array<std::byte, KParticlesArgsBytes> Empty{};
		FRHIDrawIndexedIndirectCommand Command{};
		Command.IndexCount = KGPUParticlesIndexCount;
		Command.InstanceCount = 0u;
		std::memcpy(Empty.data(), &Command, sizeof(Command));
		if (!Rhi.UploadBuffer(ArgsBuffer, std::as_bytes(std::span<const std::byte>(Empty))))
		{
			MAHO_LOG_ERROR("GPUParticles", "the indirect argument buffer could not be initialised");
			return false;
		}
	}

	// ── 3) The dead / alive index lists (`KGPUParticlesParities` parities each) ─────────────────
	const std::uint64_t IndexBytes = static_cast<std::uint64_t>(KGPUParticlesParities) * Capacity * 2u
		* sizeof(std::uint32_t);
	FRHIBufferDesc IndexDesc{};
	IndexDesc.SizeBytes = IndexBytes;
	IndexDesc.Usage = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	IndexDesc.Memory = bGpuSimulation ? ERHIMemoryUsage::GpuOnly : ERHIMemoryUsage::CpuToGpu;
	IndexDesc.DebugName = "Particles.IndexLists";
	IndexListBuffer = Rhi.CreateBuffer(IndexDesc);
	if (!IndexListBuffer.IsValid())
	{
		MAHO_LOG_ERROR("GPUParticles", "the {} byte index-list buffer could not be created",
			static_cast<unsigned long long>(IndexBytes));
		return false;
	}
	{
		// The FIRST frame reads parity `0 ^ 1 == 1`, so the primed dead list lives there: every slot is
		// free exactly once, which is what makes the atomic pop well defined on frame 0.
		std::vector<std::uint32_t> Lists(static_cast<std::size_t>(IndexBytes / sizeof(std::uint32_t)), 0u);
		for (std::uint32_t Slot = 0u; Slot < Capacity; ++Slot)
		{
			Lists[static_cast<std::size_t>(Capacity) + Slot] = Slot;
		}
		if (!Rhi.UploadBuffer(IndexListBuffer,
				std::as_bytes(std::span<const std::uint32_t>(Lists.data(), Lists.size()))))
		{
			MAHO_LOG_ERROR("GPUParticles", "the index-list buffer could not be initialised");
			return false;
		}
	}

	// ── 4) The constant quad index buffer (six indices, no vertex buffer at all) ────────────────
	{
		const std::array<std::uint32_t, KGPUParticlesIndexCount> Indices{ 0u, 1u, 2u, 0u, 2u, 3u };
		FRHIBufferDesc QuadDesc{};
		QuadDesc.SizeBytes = KParticlesQuadIndexBytes;
		QuadDesc.Usage = ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst;
		QuadDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		QuadDesc.DebugName = "Particles.QuadIndices";
		QuadIndices = Rhi.CreateBuffer(QuadDesc);
		if (!QuadIndices.IsValid()
			|| !Rhi.UploadBuffer(QuadIndices,
				std::as_bytes(std::span<const std::uint32_t>(Indices.data(), Indices.size()))))
		{
			MAHO_LOG_ERROR("GPUParticles", "the quad index buffer could not be created");
			return false;
		}
	}

	// ── 5) The fallback SDF pair + the fallback scene depth ─────────────────────────────────────
	// The Simulate pipeline declares two samplers and the Draw pipeline declares one, and a declared
	// binding MUST be written. Rather than build a pipeline variant per configuration, the module owns a
	// 1x1x1 "nothing here" volume and a 1x1 "sky" depth; the frame block's flag bits decide whether the
	// shaders read them. A 1x1x1 R32_UInt whose texel is `Empty` answers `+MaxDistance` for ever.
	{
		FRHITextureDesc IndirectionDesc{};
		IndirectionDesc.Width = 1;
		IndirectionDesc.Height = 1;
		IndirectionDesc.Depth = 1;
		IndirectionDesc.MipLevels = 1;
		IndirectionDesc.Format = ERHIFormat::R32_UInt;
		IndirectionDesc.Usage = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
		IndirectionDesc.Dimension = ERHITextureDimension::Texture3D;
		IndirectionDesc.DebugName = "Particles.FallbackSdfL1";
		FallbackSdfIndirection = Rhi.CreateTexture(IndirectionDesc);

		FRHITextureDesc PoolDesc = IndirectionDesc;
		PoolDesc.Format = ERHIFormat::R8_UNorm;
		PoolDesc.DebugName = "Particles.FallbackSdfL2";
		FallbackSdfPool = Rhi.CreateTexture(PoolDesc);

		FRHITextureDesc DepthDesc{};
		DepthDesc.Width = 1;
		DepthDesc.Height = 1;
		DepthDesc.MipLevels = 1;
		DepthDesc.Format = Config.DepthFormat;
		DepthDesc.Usage = ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Sampled;
		DepthDesc.DebugName = "Particles.FallbackSceneDepth";
		FallbackSceneDepth = Rhi.CreateTexture(DepthDesc);

		if (!FallbackSdfIndirection.IsValid() || !FallbackSdfPool.IsValid()
			|| !FallbackSceneDepth.IsValid())
		{
			MAHO_LOG_ERROR("GPUParticles", "the 1x1 fallback volumes could not be created");
			return false;
		}

		// `State == Empty (0)` with every other bit zero is exactly "pure air": the shader's sparse sampler
		// short-circuits to `+MaxDistance` after ONE fetch, so the fallback costs nothing.
		const std::uint32_t EmptyBrick = 0u;
		const std::uint8_t  AirTexel = 255u;
		if (!Rhi.UploadTexture(FallbackSdfIndirection,
				std::as_bytes(std::span<const std::uint32_t>(&EmptyBrick, 1)))
			|| !Rhi.UploadTexture(FallbackSdfPool,
				std::as_bytes(std::span<const std::uint8_t>(&AirTexel, 1))))
		{
			MAHO_LOG_ERROR("GPUParticles", "the fallback SDF volumes could not be initialised");
			return false;
		}
		bFallbackDepthPrimed = false;
	}

	// ── 6) The per-frame block ring (`CpuToGpu`: a `memcpy`, never a blocking upload) ─────────────
	for (std::size_t Slot = 0; Slot < KParticlesFrameBlockSlots; ++Slot)
	{
		FRHIBufferDesc BlockDesc{};
		BlockDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FParticleGpuFrame));
		BlockDesc.Usage = ERHIBufferUsage::Uniform;
		BlockDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		BlockDesc.DebugName = "Particles.FrameBlock";
		const FRHIBufferHandle Block = Rhi.CreateBuffer(BlockDesc);
		if (!Block.IsValid())
		{
			MAHO_LOG_ERROR("GPUParticles", "the frame-block ring could not be created");
			return false;
		}
		FrameBlocks.push_back(Block);
	}

	// ── 7) The GLSL -> SPIR-V bridge (the renderer owns it; this module never sees a compiler) ────
	std::vector<std::uint32_t> EmitSpirv;
	std::vector<std::uint32_t> SimulateSpirv;
	std::vector<std::uint32_t> CompactSpirv;
	std::vector<std::uint32_t> VertexSpirv;
	std::array<std::vector<std::uint32_t>, KParticlesDrawVariants> FragmentSpirv{};

	if (!Render->CompileGlslStageToSpirv(GPUParticlesShaders::BuildEmitGlsl(), EShaderStageType::Compute,
			EmitSpirv)
		|| !Render->CompileGlslStageToSpirv(GPUParticlesShaders::BuildSimulateGlsl(),
			EShaderStageType::Compute, SimulateSpirv)
		|| !Render->CompileGlslStageToSpirv(GPUParticlesShaders::BuildCompactGlsl(),
			EShaderStageType::Compute, CompactSpirv)
		|| !Render->CompileGlslStageToSpirv(GPUParticlesShaders::BuildDrawVertexGlsl(),
			EShaderStageType::Vertex, VertexSpirv))
	{
		MAHO_LOG_ERROR("GPUParticles", "one of the four particle stages failed to compile to SPIR-V");
		return false;
	}
	for (std::uint32_t Variant = 0u; Variant < KParticlesDrawVariants; ++Variant)
	{
		if (!Render->CompileGlslStageToSpirv(GPUParticlesShaders::BuildDrawFragmentGlsl(Variant == 0u),
				EShaderStageType::Fragment, FragmentSpirv[Variant]))
		{
			MAHO_LOG_ERROR("GPUParticles", "the {} billboard pixel stage failed to compile",
				(Variant == 0u) ? "Additive" : "AlphaBlend");
			return false;
		}
	}

	// ── 8) The three compute pipelines ──────────────────────────────────────────────────────────
	FRHIComputePipelineDesc EmitDesc{};
	EmitDesc.ComputeSpirv = std::span<const std::uint32_t>(EmitSpirv.data(), EmitSpirv.size());
	EmitDesc.UniformBindingCount = 1;        // 0 = the frame block
	EmitDesc.StorageBufferBindingCount = 3;  // 12 / 13 / 14 = records / args / index lists
	EmitDesc.DebugName = "Particles.Emit";
	EmitPipeline = Rhi.CreateComputePipeline(EmitDesc);

	FRHIComputePipelineDesc SimulateDesc{};
	SimulateDesc.ComputeSpirv = std::span<const std::uint32_t>(SimulateSpirv.data(),
		SimulateSpirv.size());
	SimulateDesc.UniformBindingCount = 1;        // 0 = the frame block
	SimulateDesc.SampledTextureBindingCount = 2; // 4 = SDF L1, 5 = SDF L2 (or the fallbacks)
	SimulateDesc.StorageBufferBindingCount = 3;
	SimulateDesc.DebugName = "Particles.Simulate";
	SimulatePipeline = Rhi.CreateComputePipeline(SimulateDesc);

	FRHIComputePipelineDesc CompactDesc{};
	CompactDesc.ComputeSpirv = std::span<const std::uint32_t>(CompactSpirv.data(),
		CompactSpirv.size());
	CompactDesc.UniformBindingCount = 1;
	CompactDesc.StorageBufferBindingCount = 3;
	CompactDesc.DebugName = "Particles.Compact";
	CompactPipeline = Rhi.CreateComputePipeline(CompactDesc);

	if (!EmitPipeline.IsValid() || !SimulatePipeline.IsValid() || !CompactPipeline.IsValid())
	{
		MAHO_LOG_ERROR("GPUParticles", "one of the three particle compute pipelines could not be created");
		return false;
	}

	// ── 9) The two billboard pipelines (Additive / AlphaBlend) ─────────────────────────────────
	for (std::uint32_t Variant = 0u; Variant < KParticlesDrawVariants; ++Variant)
	{
		const bool bAdditive = (Variant == 0u);
		FRHIGraphicsPipelineDesc DrawDesc{};
		DrawDesc.VertexSpirv = std::span<const std::uint32_t>(VertexSpirv.data(), VertexSpirv.size());
		DrawDesc.FragmentSpirv = std::span<const std::uint32_t>(FragmentSpirv[Variant].data(),
			FragmentSpirv[Variant].size());
		// NO vertex input at all: the quad corner is decoded from `gl_VertexIndex`.
		DrawDesc.VertexBindings = std::span<const FRHIVertexBinding>();
		DrawDesc.VertexAttributes = std::span<const FRHIVertexAttribute>();
		DrawDesc.ColorFormat = Config.ColorFormat;
		DrawDesc.DepthFormat = Config.DepthFormat;
		DrawDesc.PushConstantBytes = 0u;
		DrawDesc.UniformBindingCount = 1;        // 0 = the frame block
		DrawDesc.SampledTextureBindingCount = 1; // 4 = the opaque scene's Reverse-Z depth
		DrawDesc.StorageBufferBindingCount = 2;  // 12 = the records, 13 = the alive list
		DrawDesc.BlendMode = bAdditive ? ERHIBlendModeType::Additive : ERHIBlendModeType::AlphaBlend;
		DrawDesc.CullMode = ERHICullMode::None;
		// Reverse-Z: near == 1.0, far == 0.0, so a nearer fragment has the GREATER depth. A sprite never
		// writes depth (transparency), it only tests against the opaque scene.
		DrawDesc.DepthCompareOp = ERHICompareOp::Greater;
		DrawDesc.bDepthTest = true;
		DrawDesc.bDepthWrite = false;
		DrawDesc.DebugName = bAdditive ? "Particles.Draw.Additive" : "Particles.Draw.AlphaBlend";
		DrawPipelines[Variant] = Rhi.CreateGraphicsPipeline(DrawDesc);
		if (!DrawPipelines[Variant].IsValid())
		{
			MAHO_LOG_ERROR("GPUParticles", "the {} billboard pipeline could not be created",
				bAdditive ? "Additive" : "AlphaBlend");
			return false;
		}
	}

	ParticleState  = ERHIBufferState::Undefined;
	ArgsState      = ERHIBufferState::Undefined;
	IndexListState = ERHIBufferState::Undefined;

	Stats.MaxParticles = Capacity;
	Stats.bGpuSimulation = bGpuSimulation;
	bGpuReady = true;
	++Stats.GpuInitializations;
	return true;
}

void FGPUParticlesModule::ReleaseGpuResources()
{
	// Idempotent at ANY point: a partially created set is released exactly like a complete one.
	if (RHI != nullptr)
	{
		IRHI& Rhi = *RHI;
		if (EmitPipeline.IsValid())
		{
			Rhi.DestroyComputePipeline(EmitPipeline);
		}
		if (SimulatePipeline.IsValid())
		{
			Rhi.DestroyComputePipeline(SimulatePipeline);
		}
		if (CompactPipeline.IsValid())
		{
			Rhi.DestroyComputePipeline(CompactPipeline);
		}
		for (FRHIPipelineHandle& Pipeline : DrawPipelines)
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
		if (ParticleBuffer.IsValid())
		{
			Rhi.DestroyBuffer(ParticleBuffer);
		}
		if (ArgsBuffer.IsValid())
		{
			Rhi.DestroyBuffer(ArgsBuffer);
		}
		if (IndexListBuffer.IsValid())
		{
			Rhi.DestroyBuffer(IndexListBuffer);
		}
		if (QuadIndices.IsValid())
		{
			Rhi.DestroyBuffer(QuadIndices);
		}
		if (FallbackSdfIndirection.IsValid())
		{
			Rhi.DestroyTexture(FallbackSdfIndirection);
		}
		if (FallbackSdfPool.IsValid())
		{
			Rhi.DestroyTexture(FallbackSdfPool);
		}
		if (FallbackSceneDepth.IsValid())
		{
			Rhi.DestroyTexture(FallbackSceneDepth);
		}
	}

	EmitPipeline = FRHIComputePipelineHandle{};
	SimulatePipeline = FRHIComputePipelineHandle{};
	CompactPipeline = FRHIComputePipelineHandle{};
	FrameBlocks.clear();
	FrameCursor = 0;
	ParticleBuffer = FRHIBufferHandle{};
	ArgsBuffer = FRHIBufferHandle{};
	IndexListBuffer = FRHIBufferHandle{};
	QuadIndices = FRHIBufferHandle{};
	FallbackSdfIndirection = FRHITextureHandle{};
	FallbackSdfPool = FRHITextureHandle{};
	FallbackSceneDepth = FRHITextureHandle{};
	ActiveFrameBlock = FRHIBufferHandle{};
	ParticleState  = ERHIBufferState::Undefined;
	ArgsState      = ERHIBufferState::Undefined;
	IndexListState = ERHIBufferState::Undefined;
	bFallbackDepthPrimed = false;
	bGpuSimulation = false;
	bFramePending = false;
	bGpuReady = false;
	Stats.bGpuSimulation = false;
	Stats.bSdfBound = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame block / the spawn counts
// ══════════════════════════════════════════════════════════════════════════════════════════════════

std::uint32_t FGPUParticlesModule::FrameEmitterCount(const FParticlesFrameDesc& Desc) const noexcept
{
	const std::size_t Count = (Desc.Emitters.size() < Config.MaxEmitters) ? Desc.Emitters.size()
																		 : Config.MaxEmitters;
	return static_cast<std::uint32_t>(Count);
}

void FGPUParticlesModule::PrepareEmitCounts(const FParticlesFrameDesc& Desc, bool bAdvance)
{
	EmitterCount = FrameEmitterCount(Desc);
	if (!bAdvance && bEmitCountsValid)
	{
		return;
	}
	if (!bAdvance && !bEmitCountsValid && !bEmitCountsWarned)
	{
		bEmitCountsWarned = true;
		MAHO_LOG_WARN("GPUParticles",
			"a pass ran before RecordEmitPass: this frame spawns nothing (RecordEmitPass owns the spawn "
			"accumulator)");
	}

	FEmitterAccumulators& Accumulators = bGpuSimulation ? GpuAccumulators : CpuState.Accumulators;
	SpawnBound = AdvanceEmitCounts(Desc, EmitterCount, (bAdvance ? Desc.DeltaSeconds : 0.0f),
		Accumulators, std::span<float>(EmitCounts, KGPUParticlesMaxEmitters));
	if (SpawnBound > Capacity)
	{
		// The dispatch is bounded by the capacity (the dead list bounds it again on the device), so a
		// pathological rate can never ask for more threads than there are records.
		SpawnBound = Capacity;
	}
	Stats.LastEmitCount = SpawnBound;
	if (bAdvance)
	{
		Stats.TotalEmitted += SpawnBound;
		bEmitCountsValid = true;
	}
}

FRHIBufferHandle FGPUParticlesModule::UploadFrameBlock(IRHI& Rhi, const FParticleGpuFrame& Frame)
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
	if (!Rhi.UploadBuffer(Block, std::as_bytes(std::span<const FParticleGpuFrame>(&Frame, 1))))
	{
		return FRHIBufferHandle{};
	}
	ActiveFrameBlock = Block;
	return Block;
}

FRHIBufferHandle FGPUParticlesModule::PrepareFrameBlock(IRHI& Rhi, const FParticlesFrameDesc& Desc)
{
	PrepareEmitCounts(Desc, false);

	FParticleGpuFrame Frame{};
	FillGpuFrame(Frame, Desc, Config, std::span<const float>(EmitCounts, KGPUParticlesMaxEmitters),
		EmitterCount, Capacity, ActiveParity, SpawnBound);
	return UploadFrameBlock(Rhi, Frame);
}

bool FGPUParticlesModule::BuildGpuFrame(const FParticlesFrameDesc& Desc, FParticleGpuFrame& OutFrame)
{
	if (!bInitialized)
	{
		return false;
	}
	// A consumer that fills the block itself keeps the accumulator untouched (`bAdvance == false`): only
	// `RecordEmitPass` / `SimulateFrameCpu` own the spawn debt.
	PrepareEmitCounts(Desc, false);
	FillGpuFrame(OutFrame, Desc, Config, std::span<const float>(EmitCounts, KGPUParticlesMaxEmitters),
		EmitterCount, Capacity, ActiveParity, SpawnBound);
	return true;
}

void FGPUParticlesModule::EnsureBufferState(IRHICommandList& List, FRHIBufferHandle Buffer,
	ERHIBufferState& Tracked, ERHIBufferState Target)
{
	if (!Buffer.IsValid())
	{
		return;
	}
	if (Tracked == Target)
	{
		return;
	}
	List.BufferBarrier(Buffer, Tracked, Target);
	Tracked = Target;
}

void FGPUParticlesModule::PrimeFallbackDepth(IRHICommandList& List)
{
	if (bFallbackDepthPrimed || !FallbackSceneDepth.IsValid())
	{
		return;
	}
	// A depth-only scope that only clears: `0.0` is the FAR plane under Reverse-Z, i.e. "sky", which is
	// exactly what a soft-particle tap must read when the caller supplied no scene depth.
	List.TransitionTexture(FallbackSceneDepth, ERHITextureState::Undefined,
		ERHITextureState::DepthStencilAttachment);
	FRHIRenderingDepthAttachment Attachment{};
	Attachment.Texture = FallbackSceneDepth;
	Attachment.LoadOp = ERHILoadOp::Clear;
	Attachment.StoreOp = ERHIStoreOp::Store;
	Attachment.ClearDepth = 0.0f;
	FRHIRenderingInfo Info{};
	Info.RenderArea = FRHIExtent2D{ 1u, 1u };
	Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>();
	Info.DepthAttachment = &Attachment;
	List.BeginRendering(Info);
	List.EndRendering();
	List.TransitionTexture(FallbackSceneDepth, ERHITextureState::DepthStencilAttachment,
		ERHITextureState::ShaderRead);
	bFallbackDepthPrimed = true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half: the deterministic host frame
// ══════════════════════════════════════════════════════════════════════════════════════════════════

std::uint32_t FGPUParticlesModule::SimulateFrameCpu(const FParticlesFrameDesc& Desc)
{
	if (!bInitialized)
	{
		return 0u;
	}
	if (!CpuState.bPrimed || CpuState.Particles.size() != Capacity)
	{
		PrimeCpuState(CpuState, Capacity);
	}

	const FCpuFrameStats Frame = SimulateCpuFrame(CpuState, Desc, Capacity, FrameEmitterCount(Desc),
		Config.CollisionSubSteps);

	Stats.LastAliveCount = Frame.Alive;
	Stats.LastEmitCount = Frame.Emitted;
	Stats.TotalEmitted += Frame.Emitted;
	Stats.TotalExpired += Frame.Expired;
	Stats.SdfCollisions += Frame.SdfContacts;
	Stats.GroundCollisions += Frame.GroundContacts;
	Stats.bSdfBound = Desc.Sdf.IsCpuBound() || Desc.Sdf.IsGpuBound();
	++Stats.EmitPasses;
	++Stats.SimulatePasses;
	++Stats.CompactPasses;
	return Frame.Alive;
}

bool FGPUParticlesModule::RecordCpuFrame(IRHI& Rhi, const FParticlesFrameDesc& Desc)
{
	// The fallback runs the WHOLE host frame here (emit + integrate + compact) and uploads its two buffers
	// through the mapped path: `UploadBuffer` on a `CpuToGpu` buffer is a `memcpy`, so the fallback costs
	// zero blocking uploads and zero readbacks exactly like the GPU path.
	const std::uint32_t Alive = SimulateFrameCpu(Desc);
	ActiveParity = CpuState.WrittenParity;
	NextParity = 1u - ActiveParity;
	EmitterCount = FrameEmitterCount(Desc);
	for (std::uint32_t Emitter = 0u; Emitter < KGPUParticlesMaxEmitters; ++Emitter)
	{
		EmitCounts[Emitter] = CpuState.EmitCounts[Emitter];
	}
	SpawnBound = Stats.LastEmitCount;
	bEmitCountsValid = true;

	if (ParticleBuffer.IsValid() && !CpuState.Particles.empty())
	{
		if (!Rhi.UploadBuffer(ParticleBuffer,
				std::as_bytes(std::span<const FGpuParticle>(CpuState.Particles.data(),
					CpuState.Particles.size()))))
		{
			MAHO_LOG_ERROR("GPUParticles", "the fallback could not upload its particle records");
			return false;
		}
	}
	const std::span<const std::uint32_t> AliveIndices = CpuAliveIndices(CpuState, Capacity);
	if (IndexListBuffer.IsValid() && !AliveIndices.empty())
	{
		const std::uint64_t Offset = static_cast<std::uint64_t>(
			(static_cast<std::size_t>(ActiveParity) * Capacity) + 2u * Capacity)
			* sizeof(std::uint32_t);
		if (!Rhi.UploadBuffer(IndexListBuffer,
				std::as_bytes(std::span<const std::uint32_t>(AliveIndices.data(),
					AliveIndices.size())),
				Offset))
		{
			MAHO_LOG_ERROR("GPUParticles", "the fallback could not upload its alive list");
			return false;
		}
	}
	Stats.LastAliveCount = Alive;
	Stats.bSdfBound = Desc.Sdf.IsCpuBound();
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Recording
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FGPUParticlesModule::RecordEmitPass(IRHI& Rhi, IRHICommandList& List,
	const FParticlesFrameDesc& Desc)
{
	if (!bGpuReady)
	{
		return false;
	}
	if (bFramePending)
	{
		// The parity schedule is only sound when a frame that emitted also compacts: the next frame reads
		// the list THIS frame's compact produces.
		MAHO_LOG_ERROR("GPUParticles",
			"RecordEmitPass was called while the previous frame had not compacted; refusing to corrupt the "
			"alive / dead lists (pair every Emit with a Simulate + Compact)");
		return false;
	}

	if (!bGpuSimulation)
	{
		return RecordCpuFrame(Rhi, Desc);
	}

	ActiveParity = NextParity;
	NextParity = 1u - ActiveParity;
	PrepareEmitCounts(Desc, true);

	const FRHIBufferHandle Block = PrepareFrameBlock(Rhi, Desc);
	if (!Block.IsValid())
	{
		return false;
	}

	EnsureBufferState(List, ParticleBuffer, ParticleState, ERHIBufferState::StorageReadWrite);
	EnsureBufferState(List, ArgsBuffer, ArgsState, ERHIBufferState::StorageReadWrite);
	EnsureBufferState(List, IndexListBuffer, IndexListState, ERHIBufferState::StorageReadWrite);

	List.BindComputePipeline(EmitPipeline);
	List.BindUniformBuffer(0, Block);
	List.BindStorageBuffer(0, ParticleBuffer);
	List.BindStorageBuffer(1, ArgsBuffer);
	List.BindStorageBuffer(2, IndexListBuffer);

	// At least ONE group always runs: invocation 0 owns the counter / argument reset, and a frame with no
	// spawns still has to advance the parity and zero the draw's instance count.
	const std::uint32_t Threads = (SpawnBound > 0u) ? SpawnBound : 1u;
	const std::uint32_t Groups =
		(Threads + KGPUParticlesGroupSize - 1u) / KGPUParticlesGroupSize;
	List.Dispatch((Groups > 0u) ? Groups : 1u, 1u, 1u);

	bFramePending = true;
	++Stats.EmitPasses;
	Stats.bSdfBound = Desc.Sdf.IsGpuBound();
	return true;
}

bool FGPUParticlesModule::RecordSimulatePass(IRHI& Rhi, IRHICommandList& List,
	const FParticlesFrameDesc& Desc)
{
	if (!bGpuReady)
	{
		return false;
	}
	if (!bGpuSimulation)
	{
		// The host frame already ran (emit + integrate + compact) inside `RecordEmitPass`, which counted all
		// three passes: there is no dispatch to record, and the caller's sequence stays identical on both
		// tiers without double-counting.
		return true;
	}
	if (!bFramePending)
	{
		return false;
	}

	const FRHIBufferHandle Block = PrepareFrameBlock(Rhi, Desc);
	if (!Block.IsValid())
	{
		return false;
	}

	// Write-after-write / read-after-write between the emit dispatch and this one: consecutive dispatches
	// have NO implicit memory dependency in Vulkan.
	List.BufferBarrier(ParticleBuffer, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::StorageReadWrite);
	ParticleState = ERHIBufferState::StorageReadWrite;

	List.BindComputePipeline(SimulatePipeline);
	List.BindUniformBuffer(0, Block);
	// A bound SDF volume, or the module's 1x1x1 "pure air" fallback: a declared binding is ALWAYS written.
	const FRHITextureHandle Indirection = Desc.Sdf.IsGpuBound() ? Desc.Sdf.IndirectionTexture
																: FallbackSdfIndirection;
	const FRHITextureHandle Pool = Desc.Sdf.IsGpuBound() ? Desc.Sdf.BrickPoolTexture
														 : FallbackSdfPool;
	List.BindSampledTexture(0, Indirection, ERHISamplerType::NearestClamp);
	List.BindSampledTexture(1, Pool, ERHISamplerType::LinearClamp);
	List.BindStorageBuffer(0, ParticleBuffer);
	List.BindStorageBuffer(1, ArgsBuffer);
	List.BindStorageBuffer(2, IndexListBuffer);
	List.Dispatch((Capacity + KGPUParticlesGroupSize - 1u) / KGPUParticlesGroupSize, 1u, 1u);

	++Stats.SimulatePasses;
	return true;
}

bool FGPUParticlesModule::RecordCompactPass(IRHI& Rhi, IRHICommandList& List,
	const FParticlesFrameDesc& Desc)
{
	if (!bGpuReady)
	{
		return false;
	}
	if (!bGpuSimulation)
	{
		// Counted by the host frame inside `RecordEmitPass` (see `RecordSimulatePass`).
		bFramePending = false;
		return true;
	}
	if (!bFramePending)
	{
		return false;
	}

	const FRHIBufferHandle Block = PrepareFrameBlock(Rhi, Desc);
	if (!Block.IsValid())
	{
		return false;
	}

	// The compact pass only READS the records, so the buffer becomes a read-only resource here.
	EnsureBufferState(List, ParticleBuffer, ParticleState, ERHIBufferState::ShaderRead);
	List.BufferBarrier(ArgsBuffer, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::StorageReadWrite);
	ArgsState = ERHIBufferState::StorageReadWrite;
	List.BufferBarrier(IndexListBuffer, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::StorageReadWrite);
	IndexListState = ERHIBufferState::StorageReadWrite;

	List.BindComputePipeline(CompactPipeline);
	List.BindUniformBuffer(0, Block);
	List.BindStorageBuffer(0, ParticleBuffer);
	List.BindStorageBuffer(1, ArgsBuffer);
	List.BindStorageBuffer(2, IndexListBuffer);
	List.Dispatch((Capacity + KGPUParticlesGroupSize - 1u) / KGPUParticlesGroupSize, 1u, 1u);

	++Stats.CompactPasses;
	bFramePending = false;
	return true;
}

bool FGPUParticlesModule::RecordDrawPass(IRHI& Rhi, IRHICommandList& List,
	const FParticlesFrameDesc& Desc)
{
	if (!bGpuReady || !Desc.ColorTarget.IsValid() || !Desc.DepthTarget.IsValid()
		|| Desc.Extent.Width == 0u || Desc.Extent.Height == 0u)
	{
		return false;
	}

	const FRHIBufferHandle Block = PrepareFrameBlock(Rhi, Desc);
	if (!Block.IsValid())
	{
		return false;
	}

	const std::uint32_t PipelineIndex =
		static_cast<std::uint32_t>(ParticleVariantOf(Desc.BlendMode));
	const FRHIPipelineHandle Pipeline = DrawPipelines[PipelineIndex];
	if (!Pipeline.IsValid())
	{
		return false;
	}

	// The GPU path consumed the arguments with `DrawIndexedIndirect`; the fallback counted on the CPU.
	if (bGpuSimulation)
	{
		EnsureBufferState(List, ArgsBuffer, ArgsState, ERHIBufferState::IndirectRead);
	}
	EnsureBufferState(List, IndexListBuffer, IndexListState, ERHIBufferState::ShaderRead);
	EnsureBufferState(List, ParticleBuffer, ParticleState, ERHIBufferState::ShaderRead);

	const FRHITextureHandle SceneDepth = Desc.SceneDepthTexture.IsValid() ? Desc.SceneDepthTexture
																		 : FallbackSceneDepth;
	if (!Desc.SceneDepthTexture.IsValid())
	{
		PrimeFallbackDepth(List);
	}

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
	// `NearestClamp` for the depth: a bilinear tap across a silhouette would invent a distance that exists
	// nowhere and the soft edge would cut a sprite that is nowhere near geometry.
	List.BindSampledTexture(0, SceneDepth, ERHISamplerType::NearestClamp);
	List.BindStorageBuffer(0, ParticleBuffer);
	List.BindStorageBuffer(1, IndexListBuffer);
	List.BindIndexBuffer(QuadIndices, 0u, true);
	List.SetViewport(0.0f, 0.0f, static_cast<float>(Desc.Extent.Width),
		static_cast<float>(Desc.Extent.Height));
	List.SetScissor(0, 0, Desc.Extent.Width, Desc.Extent.Height);

	if (bGpuSimulation)
	{
		// ONE draw for the whole system: the instance count was decided on the device.
		List.DrawIndexedIndirect(ArgsBuffer, 0ull, 1u);
		++Stats.IndirectDraws;
	}
	else
	{
		// ONE draw for the whole system, counted on the host. Same shaders, same records, same pixels.
		const std::uint32_t Alive = Stats.LastAliveCount;
		if (Alive > 0u)
		{
			List.DrawIndexed(KGPUParticlesIndexCount, Alive);
			++Stats.CpuDraws;
		}
	}
	List.EndRendering();

	++Stats.DrawPasses;
	return true;
}

bool FGPUParticlesModule::RecordFrame(IRHI& Rhi, IRHICommandList& List,
	const FParticlesFrameDesc& Desc)
{
	if (!Desc.bSimulate)
	{
		// A draw-only frame re-draws the previous state: the record buffer and the alive list are already
		// in the state the last frame left them in.
		return RecordDrawPass(Rhi, List, Desc);
	}
	if (!RecordEmitPass(Rhi, List, Desc))
	{
		return false;
	}
	if (!RecordSimulatePass(Rhi, List, Desc))
	{
		return false;
	}
	if (!RecordCompactPass(Rhi, List, Desc))
	{
		return false;
	}
	return RecordDrawPass(Rhi, List, Desc);
}

} // namespace

// No runtime dependency: the CPU reference is pure value math, the optional SDF arrives as two bare
// `FRHITextureHandle`s plus a plain function pointer, and every GPU object is created only when the host
// calls `Initialize`. `VoxelSDF.dll` (or any other plugin) may be absent.
static constexpr const char* KGPUParticlesDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FGPUParticlesModule, "GPUParticles", KGPUParticlesDependencies)
