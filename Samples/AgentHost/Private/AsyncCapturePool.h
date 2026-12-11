/// @file
/// @brief The host-private Phase 3 "AI EYES": `FAsyncCapturePool` + `FSwarmWorldRenderFeature`.
///
/// WHY THIS FILE EXISTS
///   `IRenderKitService::CaptureFrameToPng` is the right primitive for a ONE-OFF picture of the main
///   camera: it reads the visible frame back through `IRHI::ReadbackTexture`, which is a BLOCKING one-shot
///   (`vkDeviceWaitIdle` + transient staging + fence wait). That is fine for a human pressing "capture",
///   and fatal for the M7 target: 100 concurrent art agents asking for their own viewpoint every second
///   would serialize the whole device behind 100 `vkDeviceWaitIdle` calls, and each one would also have to
///   hijack the main preview camera to get its picture.
///
/// THE PIPELINE THIS FILE IMPLEMENTS (zero `vkDeviceWaitIdle`, zero blocking upload, zero blocking readback)
///
///   1. FIXED, PRE-ALLOCATED OFFSCREEN SLOTS. `FramesInFlight x CaptureBudget` independent
///      `R8G8B8A8_UNorm` colour targets (`ColorAttachment | TransferSrc`), `D32_SFloat` depth targets and
///      persistently mapped `GpuToCpu` readback buffers are created ONCE in `Initialize`. A steady-state
///      frame therefore creates and destroys NOTHING -- no `VkImage`, no `VkBuffer`, no allocation on the
///      capture path.
///   2. ONE PARALLEL-FREE RECORDING PASS PAIR (owned by `FSwarmWorldRenderFeature`, registered ONLY in
///      `--bus-port` / `--test-swarm` / `--terrain-world` mode):
///        - `SwarmWorld.TerrainDirtyUpload` records `ITerrainService::RecordDirtyUploads` for this frame
///          slot, i.e. the 100 agents' height/splat edits reach the GPU through
///          `CopyBufferToTexture` from a `CpuToGpu` staging ring (`GetBlockingUploadCount()` does not
///          move);
///        - `SwarmWorld.CaptureViews` renders at most `CaptureBudget` requested camera poses into their
///          own offscreen slot with `ITerrainService::RecordTerrainPass`, transitions the colour target
///          `ColorAttachment -> TransferSrc` and records `CopyTextureToBuffer` into that slot's mapped
///          buffer. The pass records into THIS frame's command list, so the copy is submitted with the
///          frame -- nobody ever waits.
///      The two passes are ordered by a real RDG edge (a frame-local 4-byte buffer the first pass writes
///      and the second reads), never by "registration order happens to be parallel-safe".
///   3. DEFERRED HARVEST. The host calls `Harvest()` at its frame safety point (after `Tasks->Wait`).
///      An in-flight capture is picked up only once `IRHI::IsFrameEpochComplete(SubmitEpoch)` says its
///      submission finished; the bytes are then copied out through `IRHI::ReadbackBuffer`, which hits the
///      `GpuToCpu` persistent-map path (`memcpy`; `GetReadbackCount()` does not move).
///   4. WORKER-THREAD PNG ENCODE + ASYNC REPLY. The harvest hands the pixels to `FWorkerPool`; the worker
///      encodes a real PNG through `IStandardAssetCodecService::EncodePngBytes` and pushes the answer back
///      through the thread-safe `IAgentBusService::SendAsyncReply` -- out of order, a couple of frames after
///      the request. `PendingEncodeJobs` is the atomic counter the host drains before it stops the bus, so
///      a worker can never touch a dangling service pointer.
///
/// THE REPLY BODY CONTRACT (shared by the C++ swarm matrix, the Node gateway and the Python SDK):
///     `[u32 width][u32 height][u8 format (0 = PNG, 1 = RGBA8)][u8 pad[3]][u32 dataBytes][dataBytes...]`
#pragma once

#include <MahoAgentBus/IAgentBus.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <StandardAssets/StandardAssets.h>
#include <Terrain/ITerrain.h>
// A8: the ONE lux -> linear-irradiance calibration (`Maho::AtmosphereLuxToLinearSunRadiance`). Header-only
// `Atmosphere.Interfaces` (inline math, no service and no `.lib`), so the capture eye can convert its
// authored sun without the host having to install `Atmosphere.dll`.
#include <Atmosphere/IAtmosphere.h>

#include <Core/Task/TaskSystem.h>
#include <Core/Task/WorkerPool.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

namespace MahoAgentHostSwarm
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Frozen limits (the same numbers `MahoAgentBus.dll` validates a `CaptureViewReq` against)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Widest offscreen slot the pool allocates (`CaptureViewReq` above this is a `BadRequest`).
inline constexpr std::uint32_t KSwarmCaptureMaxWidth = 512u;

/// @brief Tallest offscreen slot the pool allocates.
inline constexpr std::uint32_t KSwarmCaptureMaxHeight = 288u;

/// @brief Largest per-frame capture budget (`--capture-budget` clamp).
inline constexpr std::uint32_t KSwarmCaptureMaxBudget = 8u;

/// @brief How many captures may wait in the queue before the bus answers `BusyBackpressure`.
inline constexpr std::uint32_t KSwarmCaptureQueueCapacity = 1024u;

/// @brief Vertical field of view of every capture camera (degrees) -- the request carries no lens.
inline constexpr float KSwarmCaptureFovDegrees = 60.0f;

/// @brief Near / far planes of a capture camera (metres). The far plane covers the whole 2 km world.
inline constexpr float KSwarmCaptureNearZ = 0.5f;
inline constexpr float KSwarmCaptureFarZ  = 8000.0f;

/// @brief The capture rig's authored key light, in LUX (A8).
///
/// The capture eye has no scene environment of its own -- it renders the terrain the matrix sculpts for a
/// swarm request -- so it authors its sun like any other caller and passes it through the engine's ONE
/// lux -> irradiance calibration (`Maho::AtmosphereLuxToLinearSunRadiance`). `1` lux keeps the LINEAR
/// terrain output readable in the 8-bit capture target; the value is HOST scene data, never an engine
/// constant (the retired `KTerrainMaterialSunIntensity = 3.2f` lived inside the plugin and no scene could
/// author it).
inline constexpr float KSwarmCaptureSunLux = 1.0f;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Value types
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One decoded `CaptureViewReq`, waiting for a free offscreen slot.
struct FSwarmCaptureRequest
{
	std::uint32_t            SessionId   = 0;
	std::uint64_t            RequestId   = 0;
	float                    CameraPos[3]    = { 0.0f, 0.0f, 0.0f };
	float                    CameraTarget[3] = { 0.0f, 0.0f, 0.0f };
	std::uint32_t            Width       = 0;
	std::uint32_t            Height      = 0;
	std::uint8_t             Format      = 0; ///< `0 == PNG`, `1 == RGBA8`
};

/// @brief Pool configuration (the host's `--capture-budget` / `--terrain-res`).
struct FAsyncCapturePoolConfig
{
	std::uint32_t Budget   = 4u;
	std::uint32_t MaxWidth = KSwarmCaptureMaxWidth;
	std::uint32_t MaxHeight = KSwarmCaptureMaxHeight;
	std::uint32_t QueueCapacity = KSwarmCaptureQueueCapacity;
};

/// @brief Observables the `--test-swarm` gate reports (all monotonic).
struct FAsyncCapturePoolStats
{
	std::uint64_t RequestsAccepted   = 0;
	std::uint64_t RequestsRejected   = 0;
	std::uint64_t CapturesRendered   = 0;
	std::uint64_t CapturesHarvested  = 0;
	std::uint64_t PngEncodes         = 0;
	std::uint64_t EncodeFailures     = 0;
	std::uint64_t RepliesSent        = 0;
	std::uint32_t MaxInFlight        = 0;
	std::uint32_t MaxQueueDepth      = 0;
};

/// @brief The pool's own atomic counters (the snapshot `GetStats` publishes).
struct FAsyncCapturePoolCounters
{
	std::atomic<std::uint64_t> RequestsAccepted{ 0 };
	std::atomic<std::uint64_t> RequestsRejected{ 0 };
	std::atomic<std::uint64_t> CapturesRendered{ 0 };
	std::atomic<std::uint64_t> CapturesHarvested{ 0 };
	std::atomic<std::uint64_t> PngEncodes{ 0 };
	std::atomic<std::uint64_t> EncodeFailures{ 0 };
	std::atomic<std::uint64_t> RepliesSent{ 0 };
	std::atomic<std::uint32_t> MaxInFlight{ 0 };
	std::atomic<std::uint32_t> MaxQueueDepth{ 0 };
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// FAsyncCapturePool
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The asynchronous multi-viewport capture pool described in the file header.
///
/// Threading: `Enqueue` is called on the FRAME THREAD (from `IAgentBusService::PumpFrame`), the recording
/// methods run on an RDG worker thread inside this frame's pass, `Harvest` runs on the frame thread at the
/// safety point and `ExecuteEncodeJob` runs on a pool worker. The shared state is one short-lived mutex;
/// no GPU call and no PNG encode is ever made while holding it.
class FAsyncCapturePool
{
public:
	FAsyncCapturePool() = default;
	~FAsyncCapturePool() = default;

	FAsyncCapturePool(const FAsyncCapturePool&)            = delete;
	FAsyncCapturePool& operator=(const FAsyncCapturePool&) = delete;

	/// @brief Creates every GPU object ONCE (RTs, depth targets, mapped readback buffers).
	/// @return `false` on a stale device, a zero budget or a budget above `KSwarmCaptureMaxBudget`.
	[[nodiscard]] bool Initialize(Maho::IRHI& Rhi, Maho::ITerrainService* InTerrain,
		Maho::IAgentBusService* InBus, Maho::FWorkerPool* InPool, const FAsyncCapturePoolConfig& Config)
	{
		if (bInitialized)
		{
			return true;
		}
		if (InTerrain == nullptr || InBus == nullptr || InPool == nullptr)
		{
			return false;
		}
		if (Config.Budget == 0u || Config.Budget > KSwarmCaptureMaxBudget)
		{
			return false;
		}

		RhiPtr   = &Rhi;
		Terrain  = InTerrain;
		Bus      = InBus;
		Pool     = InPool;
		Settings = Config;
		// The width / height a slot is ALLOCATED at is the protocol maximum: a request may ask for a
		// smaller image, and the copy then covers only that region. Growing the pool at request time
		// would be exactly the "dynamic resource creation in steady state" this design forbids.
		Settings.MaxWidth  = (std::min)(Config.MaxWidth, KSwarmCaptureMaxWidth);
		Settings.MaxHeight = (std::min)(Config.MaxHeight, KSwarmCaptureMaxHeight);

		const std::size_t SlotCount = (std::max)(std::size_t{ 1 }, Rhi.GetFramesInFlight());
		const std::size_t PerSlot   = static_cast<std::size_t>(Settings.Budget);
		SlotCountValue              = SlotCount;
		BudgetValue                 = Settings.Budget;

		ColorTargets.assign(SlotCount * PerSlot, Maho::FRHITextureHandle{});
		DepthTargets.assign(SlotCount * PerSlot, Maho::FRHITextureHandle{});
		ReadbackBuffers.assign(SlotCount * PerSlot, Maho::FRHIBufferHandle{});
		ColorFirstUse.assign(SlotCount * PerSlot, true);
		DepthFirstUse.assign(SlotCount * PerSlot, true);
		FreeMask.assign(SlotCount, 0u);
		for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
		{
			FreeMask[Slot] = (Settings.Budget >= 32u)
				? 0xFFFFFFFFu
				: ((1u << Settings.Budget) - 1u);
		}

		const std::uint32_t BufferBytes = Settings.MaxWidth * Settings.MaxHeight * 4u;
		for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
		{
			for (std::uint32_t Index = 0; Index < Settings.Budget; ++Index)
			{
				const std::size_t At = Slot * PerSlot + Index;

				Maho::FRHITextureDesc ColorDesc{};
				ColorDesc.Width     = Settings.MaxWidth;
				ColorDesc.Height    = Settings.MaxHeight;
				ColorDesc.MipLevels = 1;
				ColorDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
				ColorDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment
					| Maho::ERHITextureUsage::TransferSrc;
				ColorDesc.DebugName = "Swarm.CaptureColor";
				ColorTargets[At]    = Rhi.CreateTexture(ColorDesc);

				Maho::FRHITextureDesc DepthDesc{};
				DepthDesc.Width     = Settings.MaxWidth;
				DepthDesc.Height    = Settings.MaxHeight;
				DepthDesc.MipLevels = 1;
				DepthDesc.Format    = Maho::ERHIFormat::D32_SFloat;
				DepthDesc.Usage     = Maho::ERHITextureUsage::DepthStencilAttachment;
				DepthDesc.DebugName = "Swarm.CaptureDepth";
				DepthTargets[At]    = Rhi.CreateTexture(DepthDesc);

				Maho::FRHIBufferDesc BufferDesc{};
				BufferDesc.SizeBytes = BufferBytes;
				BufferDesc.Usage     = Maho::ERHIBufferUsage::TransferDst;
				BufferDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
				BufferDesc.DebugName = "Swarm.CaptureReadback";
				ReadbackBuffers[At]  = Rhi.CreateBuffer(BufferDesc);

				if (!ColorTargets[At].IsValid() || !DepthTargets[At].IsValid()
					|| !ReadbackBuffers[At].IsValid())
				{
					ReleaseGpuObjects(Rhi);
					return false;
				}
			}
		}

		bInitialized = true;
		return true;
	}

	/// @brief Destroys every GPU object (idempotent). The caller drains `PendingEncodeJobs` FIRST.
	void Shutdown(Maho::IRHI& Rhi)
	{
		if (!bInitialized)
		{
			return;
		}
		bShuttingDown.store(true, std::memory_order_release);
		{
			const std::lock_guard<std::mutex> Guard(StateMutex);
			PendingQueue.clear();
			InFlight.clear();
		}
		ReleaseGpuObjects(Rhi);
		Bus      = nullptr;
		Terrain  = nullptr;
		RhiPtr   = nullptr;
		bInitialized = false;
	}

	[[nodiscard]] bool IsInitialized() const noexcept { return bInitialized; }
	[[nodiscard]] std::uint32_t GetBudget() const noexcept { return BudgetValue; }
	[[nodiscard]] Maho::IRHI* GetRhi() const noexcept { return RhiPtr; }

	/// @brief `IAgentBusService::PumpFrame` hook: queue one capture. Never blocks, never touches the GPU.
	/// @return `false` when the queue is full (the bus then replies `BusyBackpressure`).
	[[nodiscard]] bool Enqueue(std::uint32_t SessionId, std::uint64_t RequestId,
		const float CameraPos[3], const float CameraTarget[3], std::uint32_t Width,
		std::uint32_t Height, std::uint8_t Format)
	{
		if (!bInitialized || bShuttingDown.load(std::memory_order_acquire))
		{
			return false;
		}
		if (Width == 0u || Height == 0u || Width > Settings.MaxWidth || Height > Settings.MaxHeight)
		{
			return false;
		}

		FSwarmCaptureRequest Request;
		Request.SessionId = SessionId;
		Request.RequestId = RequestId;
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			Request.CameraPos[Axis]    = CameraPos[Axis];
			Request.CameraTarget[Axis] = CameraTarget[Axis];
		}
		Request.Width  = Width;
		Request.Height = Height;
		Request.Format = Format;

		const std::lock_guard<std::mutex> Guard(StateMutex);
		if (PendingQueue.size() >= static_cast<std::size_t>((std::max)(1u, Settings.QueueCapacity)))
		{
			Counters.RequestsRejected.fetch_add(1u, std::memory_order_relaxed);
			return false;
		}
		PendingQueue.push_back(Request);
		Counters.RequestsAccepted.fetch_add(1u, std::memory_order_relaxed);
		AgentHostCaptureMax32(Counters.MaxQueueDepth, static_cast<std::uint32_t>(PendingQueue.size()));
		return true;
	}

	/// @brief Frame-safety-point harvest: copies finished readbacks out and hands them to the worker pool.
	void Harvest(Maho::IRHI& Rhi)
	{
		std::vector<FInFlightCapture> Finished;
		{
			const std::lock_guard<std::mutex> Guard(StateMutex);
			for (auto It = InFlight.begin(); It != InFlight.end();)
			{
				if (Rhi.IsFrameEpochComplete(It->SubmitEpoch))
				{
					Finished.push_back(*It);
					if (It->Index < 32u && It->Slot < FreeMask.size())
					{
						FreeMask[It->Slot] |= (1u << It->Index);
					}
					It = InFlight.erase(It);
				}
				else
				{
					++It;
				}
			}
		}

		for (const FInFlightCapture& Item : Finished)
		{
			const std::uint64_t Bytes =
				static_cast<std::uint64_t>(Item.Width) * Item.Height * 4u;
			auto Job = std::make_unique<FEncodeJob>();
			Job->Owner      = this;
			Job->SessionId  = Item.SessionId;
			Job->RequestId  = Item.RequestId;
			Job->Width      = Item.Width;
			Job->Height     = Item.Height;
			Job->Format     = Item.Format;
			Job->Pixels.resize(static_cast<std::size_t>(Bytes));

			const std::span<std::byte> Target(Job->Pixels.data(), Job->Pixels.size());
			if (!Rhi.ReadbackBuffer(Item.ReadbackBuffer, Target, 0u))
			{
				Counters.EncodeFailures.fetch_add(1u, std::memory_order_relaxed);
				if (Bus != nullptr)
				{
					Bus->SendAsyncReply(Item.SessionId, Item.RequestId,
						Maho::AgentBus::EMaspStatusType::InternalError,
						Maho::AgentBus::EMaspMessageType::CaptureViewReq, {});
				}
				continue;
			}
			Counters.CapturesHarvested.fetch_add(1u, std::memory_order_relaxed);

			PendingEncodeJobs.fetch_add(1u, std::memory_order_acq_rel);
			FEncodeJob* Raw = Job.release();
			Maho::FWorkItem WorkItem;
			WorkItem.Execute = &FAsyncCapturePool::ExecuteEncodeJob;
			WorkItem.Context = Raw;
			Pool->Enqueue(WorkItem);
		}
	}

	/// @brief Spins (briefly) until every dispatched encode job finished, so the bus may be stopped.
	/// @return `true` when the counter reached zero inside `TimeoutMs`.
	[[nodiscard]] bool WaitForPendingEncodes(int TimeoutMs)
	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(TimeoutMs);
		while (PendingEncodeJobs.load(std::memory_order_acquire) != 0u)
		{
			if (std::chrono::steady_clock::now() >= Deadline)
			{
				return false;
			}
			std::this_thread::yield();
		}
		return true;
	}

	[[nodiscard]] std::uint32_t GetPendingEncodeJobs() const noexcept
	{
		return PendingEncodeJobs.load(std::memory_order_acquire);
	}

	[[nodiscard]] std::size_t GetPendingRequestCount() const
	{
		const std::lock_guard<std::mutex> Guard(StateMutex);
		return PendingQueue.size();
	}

	[[nodiscard]] std::size_t GetInFlightCount() const
	{
		const std::lock_guard<std::mutex> Guard(StateMutex);
		return InFlight.size();
	}

	[[nodiscard]] FAsyncCapturePoolStats GetStats() const
	{
		FAsyncCapturePoolStats Copy;
		Copy.RequestsAccepted  = Counters.RequestsAccepted.load(std::memory_order_relaxed);
		Copy.RequestsRejected  = Counters.RequestsRejected.load(std::memory_order_relaxed);
		Copy.CapturesRendered  = Counters.CapturesRendered.load(std::memory_order_relaxed);
		Copy.CapturesHarvested = Counters.CapturesHarvested.load(std::memory_order_relaxed);
		Copy.PngEncodes        = Counters.PngEncodes.load(std::memory_order_relaxed);
		Copy.EncodeFailures    = Counters.EncodeFailures.load(std::memory_order_relaxed);
		Copy.RepliesSent       = Counters.RepliesSent.load(std::memory_order_relaxed);
		Copy.MaxInFlight       = Counters.MaxInFlight.load(std::memory_order_relaxed);
		Copy.MaxQueueDepth     = Counters.MaxQueueDepth.load(std::memory_order_relaxed);
		return Copy;
	}

	// ── The two recording entry points (called from the RDG pass bodies) ─────────────────────────

	/// @brief Records this frame slot's non-blocking terrain dirty upload.
	/// @return `true` when at least one sub-rectangle was recorded.
	bool RecordDirtyUploads(Maho::IRHI& Rhi, Maho::IRHICommandList& List, std::size_t FrameSlot)
	{
		if (Terrain == nullptr || !Terrain->IsGpuReady() || !Terrain->HasPendingDirtyRegions())
		{
			return false;
		}
		Maho::FTerrainDirtyUploadDesc Desc{};
		Desc.FrameSlot    = FrameSlot;
		Desc.TextureState = Maho::ERHITextureState::ShaderRead;
		return Terrain->RecordDirtyUploads(Rhi, List, Desc);
	}

	/// @brief Renders up to `CaptureBudget` queued requests into their own slots and records the copies.
	void RecordCaptureViews(Maho::IRHI& Rhi, Maho::IRHICommandList& List, std::size_t FrameSlot)
	{
		if (!bInitialized || bShuttingDown.load(std::memory_order_acquire))
		{
			return;
		}
		if (FrameSlot >= SlotCountValue)
		{
			return;
		}

		// The terrain half must exist: a host that mounted the pool without a GPU-ready terrain can still
		// answer HONESTLY instead of leaving the client hanging on a reply that will never come.
		if (Terrain == nullptr || !Terrain->IsGpuReady())
		{
			std::deque<FSwarmCaptureRequest> Doomed;
			{
				const std::lock_guard<std::mutex> Guard(StateMutex);
				Doomed.swap(PendingQueue);
			}
			for (const FSwarmCaptureRequest& Request : Doomed)
			{
				if (Bus != nullptr)
				{
					Bus->SendAsyncReply(Request.SessionId, Request.RequestId,
						Maho::AgentBus::EMaspStatusType::Unsupported,
						Maho::AgentBus::EMaspMessageType::CaptureViewReq, {});
				}
			}
			return;
		}

		const std::size_t PerSlot = static_cast<std::size_t>(BudgetValue);
		for (std::uint32_t Rendered = 0; Rendered < BudgetValue; ++Rendered)
		{
			FSwarmCaptureRequest Request;
			std::uint32_t        Index = 0u;
			{
				const std::lock_guard<std::mutex> Guard(StateMutex);
				if (PendingQueue.empty() || FreeMask[FrameSlot] == 0u)
				{
					return;
				}
				// The lowest free bit is the slot index: deterministic, so a rerun reproduces the same
				// slot assignment and the same per-slot history.
				for (std::uint32_t Bit = 0; Bit < 32u; ++Bit)
				{
					if ((FreeMask[FrameSlot] & (1u << Bit)) != 0u)
					{
						Index = Bit;
						break;
					}
				}
				FreeMask[FrameSlot] &= ~(1u << Index);
				Request = PendingQueue.front();
				PendingQueue.pop_front();
			}

			const std::size_t At = FrameSlot * PerSlot + static_cast<std::size_t>(Index);
			const bool bRendered = RecordOneCapture(Rhi, List, At, Request);
			if (!bRendered)
			{
				// The pose produced no patch (or the pass was rejected): put the slot back and answer
				// `InternalError` rather than silently reusing a stale image.
				const std::lock_guard<std::mutex> Guard(StateMutex);
				FreeMask[FrameSlot] |= (1u << Index);
				if (Bus != nullptr)
				{
					Bus->SendAsyncReply(Request.SessionId, Request.RequestId,
						Maho::AgentBus::EMaspStatusType::InternalError,
						Maho::AgentBus::EMaspMessageType::CaptureViewReq, {});
				}
				continue;
			}

			FInFlightCapture InFlightRecord;
			InFlightRecord.SessionId      = Request.SessionId;
			InFlightRecord.RequestId      = Request.RequestId;
			InFlightRecord.Width          = Request.Width;
			InFlightRecord.Height         = Request.Height;
			InFlightRecord.Format         = Request.Format;
			InFlightRecord.Slot           = FrameSlot;
			InFlightRecord.Index          = Index;
			InFlightRecord.ReadbackBuffer = ReadbackBuffers[At];
			InFlightRecord.SubmitEpoch    = Rhi.GetCurrentFrameEpoch() + 1u;
			{
				const std::lock_guard<std::mutex> Guard(StateMutex);
				InFlight.push_back(InFlightRecord);
				AgentHostCaptureMax32(Counters.MaxInFlight,
					static_cast<std::uint32_t>(InFlight.size()));
			}
			Counters.CapturesRendered.fetch_add(1u, std::memory_order_relaxed);
		}
	}

private:
	/// @brief One capture currently on the GPU (its bytes are valid once `SubmitEpoch` completes).
	struct FInFlightCapture
	{
		std::uint32_t          SessionId      = 0;
		std::uint64_t          RequestId      = 0;
		std::uint32_t          Width          = 0;
		std::uint32_t          Height         = 0;
		std::uint8_t           Format         = 0;
		std::size_t            Slot           = 0;
		std::uint32_t          Index          = 0;
		Maho::FRHIBufferHandle ReadbackBuffer{};
		std::uint64_t          SubmitEpoch    = 0;
	};

	/// @brief One finished capture waiting for its worker-thread PNG encode + reply.
	struct FEncodeJob
	{
		FAsyncCapturePool*     Owner      = nullptr;
		std::uint32_t          SessionId  = 0;
		std::uint64_t          RequestId  = 0;
		std::uint32_t          Width      = 0;
		std::uint32_t          Height     = 0;
		std::uint8_t           Format     = 0;
		std::vector<std::byte> Pixels;
	};

	/// @brief Atomic max on a `std::atomic<std::uint32_t>` (no plain read-modify-write).
	static void AgentHostCaptureMax32(std::atomic<std::uint32_t>& Target, std::uint32_t Value)
	{
		std::uint32_t Current = Target.load(std::memory_order_relaxed);
		while (Value > Current
			&& !Target.compare_exchange_weak(Current, Value, std::memory_order_acq_rel))
		{
		}
	}

	/// @brief Records one terrain draw + transition + copy for `Request` into slot `(FrameSlot, Index)`.
	[[nodiscard]] bool RecordOneCapture(Maho::IRHI& Rhi, Maho::IRHICommandList& List,
		std::size_t At, const FSwarmCaptureRequest& Request)
	{
		const Maho::FRHITextureHandle Color = ColorTargets[At];
		const Maho::FRHITextureHandle Depth = DepthTargets[At];
		const Maho::FRHIBufferHandle  Target = ReadbackBuffers[At];
		if (!Color.IsValid() || !Depth.IsValid() || !Target.IsValid())
		{
			return false;
		}

		Maho::FVec3 Eye{ Request.CameraPos[0], Request.CameraPos[1], Request.CameraPos[2] };
		Maho::FVec3 Center{ Request.CameraTarget[0], Request.CameraTarget[1],
			Request.CameraTarget[2] };
		Maho::FVec3 Direction = Center - Eye;
		if (Direction.LengthSq() < 1.0e-4f)
		{
			return false;
		}
		Maho::FVec3 Up{ 0.0f, 1.0f, 0.0f };
		// A pose looking straight down has no distinguishable up vector; tilt the reference so the basis
		// stays well-conditioned instead of producing a degenerate view matrix.
		const float AbsoluteY = std::fabs(Direction.Normalized().Y);
		if (AbsoluteY > 0.995f)
		{
			Up = Maho::FVec3{ 0.0f, 0.0f, 1.0f };
		}

		Maho::FTerrainDrawDesc Desc{};
		const float Aspect = (Request.Height == 0u)
			? 1.0f
			: (static_cast<float>(Request.Width) / static_cast<float>(Request.Height));
		Desc.ViewProj = Maho::FMat4::Perspective(KSwarmCaptureFovDegrees * Maho::KDegToRad, Aspect,
							KSwarmCaptureNearZ, KSwarmCaptureFarZ)
			* Maho::FMat4::LookAt(Eye, Center, Up);
		Desc.CameraPos            = Eye;
		Desc.SunDirection          = Maho::FVec3{ 0.35f, 0.80f, 0.25f };
		// A8: the capture rig authors its own key light, in LUX, and converts it through the engine's ONE
		// lux -> irradiance calibration -- exactly what a project does with a UE level's directional-light
		// intensity. `Terrain` itself carries no sun strength any more (`KTerrainMaterialSunIntensity` is
		// retired), so this is the only place the strength of the capture rig's sun is decided. `1` lux keeps
		// the LINEAR terrain output inside the 8-bit capture range (a physical daylight value would clip the
		// whole terrain to white in an `R8G8B8A8` target).
		Desc.SunIrradiance         = Maho::AtmosphereLuxToLinearSunRadiance(KSwarmCaptureSunLux);
		Desc.ColorTarget           = Color;
		Desc.DepthTarget           = Depth;
		Desc.Extent                = Maho::FRHIExtent2D{ Request.Width, Request.Height };
		Desc.ClearColor            = Maho::FRHIClearColor{ 0.02f, 0.03f, 0.05f, 1.0f };
		Desc.ClearDepth            = 0.0f;
		Desc.bClearColor           = true;
		Desc.bClearDepth           = true;
		Desc.Mode                  = Maho::ETerrainShadingMode::DirectDraw;
		Desc.ColorCurrentState     = ColorFirstUse[At] ? Maho::ERHITextureState::Undefined
													  : Maho::ERHITextureState::TransferSrc;
		Desc.DepthCurrentState     = DepthFirstUse[At] ? Maho::ERHITextureState::Undefined
													  : Maho::ERHITextureState::DepthStencilAttachment;
		Desc.bCullBackFaces        = false;

		if (!Terrain->RecordTerrainPass(Rhi, List, Desc))
		{
			return false;
		}
		ColorFirstUse[At] = false;
		DepthFirstUse[At] = false;

		// The pass leaves the colour target in `ColorAttachment`; the copy needs `TransferSrc`.
		List.TransitionTexture(Color, Maho::ERHITextureState::ColorAttachment,
			Maho::ERHITextureState::TransferSrc);

		Maho::FRHITextureCopyRegion Region{};
		Region.MipLevel       = 0u;
		Region.BaseArrayLayer = 0u;
		Region.LayerCount     = 1u;
		Region.SrcOffset      = Maho::FRHIOffset3D{ 0, 0, 0 };
		Region.Extent         = Maho::FRHIExtent3D{ Request.Width, Request.Height, 1u };
		List.CopyTextureToBuffer(Color, Target, Region, 0u);
		return true;
	}

	/// @brief The `FWorkerPool` entry point: encode + `SendAsyncReply`, then release the job.
	static void ExecuteEncodeJob(void* Context)
	{
		std::unique_ptr<FEncodeJob> Job(static_cast<FEncodeJob*>(Context));
		if (!Job || Job->Owner == nullptr)
		{
			return;
		}
		FAsyncCapturePool& Owner = *Job->Owner;

		std::vector<std::byte> Body;
		bool                   bEncoded = false;
		if (Job->Format == 0u)
		{
			if (const Maho::IStandardAssetCodecService* Codecs = Maho::GetStandardAssetCodecs())
			{
				bEncoded = Codecs->EncodePngBytes(Job->Width, Job->Height,
					std::span<const std::byte>(Job->Pixels.data(), Job->Pixels.size()), Body);
				if (bEncoded)
				{
					Owner.Counters.PngEncodes.fetch_add(1u, std::memory_order_relaxed);
				}
			}
		}
		else
		{
			Body = std::move(Job->Pixels);
			bEncoded = true;
		}

		if (!bEncoded)
		{
			Owner.Counters.EncodeFailures.fetch_add(1u, std::memory_order_relaxed);
			if (Owner.Bus != nullptr)
			{
				Owner.Bus->SendAsyncReply(Job->SessionId, Job->RequestId,
					Maho::AgentBus::EMaspStatusType::InternalError,
					Maho::AgentBus::EMaspMessageType::CaptureViewReq, {});
			}
			Owner.PendingEncodeJobs.fetch_sub(1u, std::memory_order_acq_rel);
			return;
		}

		// The frozen reply body: `[u32 w][u32 h][u8 format][u8 pad3][u32 dataBytes][data]`.
		std::vector<std::byte> Reply;
		Reply.reserve(Body.size() + 16u);
		Maho::AgentBus::FMaspWriter Writer(Reply);
		Writer.U32(Job->Width);
		Writer.U32(Job->Height);
		Writer.U8(Job->Format);
		Writer.U8(0u);
		Writer.U8(0u);
		Writer.U8(0u);
		Writer.U32(static_cast<std::uint32_t>(Body.size()));
		if (!Body.empty())
		{
			Writer.Raw(Body.data(), Body.size());
		}

		if (Owner.Bus != nullptr)
		{
			Owner.Bus->SendAsyncReply(Job->SessionId, Job->RequestId,
				Maho::AgentBus::EMaspStatusType::Ok,
				Maho::AgentBus::EMaspMessageType::CaptureViewReq, Reply);
			Owner.Counters.RepliesSent.fetch_add(1u, std::memory_order_relaxed);
		}
		Owner.PendingEncodeJobs.fetch_sub(1u, std::memory_order_acq_rel);
	}

	void ReleaseGpuObjects(Maho::IRHI& Rhi)
	{
		for (Maho::FRHITextureHandle& Handle : ColorTargets)
		{
			if (Handle.IsValid())
			{
				Rhi.DestroyTexture(Handle);
			}
			Handle = Maho::FRHITextureHandle{};
		}
		for (Maho::FRHITextureHandle& Handle : DepthTargets)
		{
			if (Handle.IsValid())
			{
				Rhi.DestroyTexture(Handle);
			}
			Handle = Maho::FRHITextureHandle{};
		}
		for (Maho::FRHIBufferHandle& Handle : ReadbackBuffers)
		{
			if (Handle.IsValid())
			{
				Rhi.DestroyBuffer(Handle);
			}
			Handle = Maho::FRHIBufferHandle{};
		}
		ColorTargets.clear();
		DepthTargets.clear();
		ReadbackBuffers.clear();
		ColorFirstUse.clear();
		DepthFirstUse.clear();
		FreeMask.clear();
	}

	// ── Immutable after `Initialize` ─────────────────────────────────────────────────────────────
	Maho::IRHI*              RhiPtr   = nullptr;
	Maho::ITerrainService*   Terrain  = nullptr;
	Maho::IAgentBusService*  Bus      = nullptr;
	Maho::FWorkerPool*       Pool     = nullptr;
	FAsyncCapturePoolConfig  Settings{};
	std::size_t              SlotCountValue = 1;
	std::uint32_t            BudgetValue    = 0;
	bool                     bInitialized   = false;

	// ── GPU objects (one set per `(frame slot, capture index)`) ──────────────────────────────────
	std::vector<Maho::FRHITextureHandle> ColorTargets;
	std::vector<Maho::FRHITextureHandle> DepthTargets;
	std::vector<Maho::FRHIBufferHandle>  ReadbackBuffers;
	std::vector<bool>                    ColorFirstUse;
	std::vector<bool>                    DepthFirstUse;

	// ── Shared mutable state ─────────────────────────────────────────────────────────────────────
	mutable std::mutex                  StateMutex;
	std::deque<FSwarmCaptureRequest>    PendingQueue;
	std::vector<FInFlightCapture>       InFlight;
	std::vector<std::uint32_t>          FreeMask;
	std::atomic<std::uint32_t>          PendingEncodeJobs{ 0 };
	std::atomic<bool>                   bShuttingDown{ false };
	mutable FAsyncCapturePoolCounters   Counters{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// FSwarmWorldRenderFeature
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The RDG feature that owns the pool's two passes (registered ONLY in swarm mode).
///
/// Registering it unconditionally would move `IRenderService::GetFeatureCount()` off the frozen `4` the
/// default matrix asserts, which is why the host mounts it exclusively for
/// `--bus-port` / `--test-swarm` / `--terrain-world`.
class FSwarmWorldRenderFeature final : public Maho::IRenderFeature
{
public:
	explicit FSwarmWorldRenderFeature(FAsyncCapturePool& InPool) noexcept
		: Pool(InPool)
	{
	}

	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "SwarmWorld.TerrainAndCapture";
	}

	/// @brief `Scene3D`: the terrain passes must run AFTER the renderer's `Setup` sizing and before the
	///        UI composite. Nothing here samples the main scene, so no ordering vs. the 3D features is
	///        needed beyond that.
	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::Scene3D;
	}

	bool InitializeResources(Maho::IRenderService& Render, Maho::IRHI& Rhi) override
	{
		(void)Render;
		(void)Rhi;
		return true;
	}

	void ReleaseResources(Maho::IRHI& Rhi) override { (void)Rhi; }

	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override
	{
		FAsyncCapturePool* const PoolPtr = &Pool;
		Maho::IRHI* const        Rhi     = Pool.GetRhi();
		if (PoolPtr == nullptr || Rhi == nullptr || !Pool.IsInitialized())
		{
			return;
		}
		const std::size_t Slot = Adv.Slot;

		// The ORDERING EDGE between the two passes: a frame-local 4-byte buffer that pass 1 writes and
		// pass 2 reads. The RDG turns that into a real dependency, so "the dirty upload was recorded
		// before anything sampled the height field" is a property of the graph, not of execution order.
		Maho::FRHIBufferDesc OrderDesc{};
		OrderDesc.SizeBytes = 16u;
		OrderDesc.Usage     = Maho::ERHIBufferUsage::Storage;
		OrderDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
		OrderDesc.DebugName = "SwarmWorld.PassOrder";
		const Maho::FRDGBufferHandle Order = RDG.CreateTransientBuffer(OrderDesc);

		(void)RDG.AddPass("SwarmWorld.TerrainDirtyUpload",
			[PoolPtr, Rhi, Slot, Order](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
			{
				if (Order.IsValid())
				{
					Builder.WriteBuffer(Order, Maho::ERHIBufferState::StorageReadWrite);
				}
				return Maho::FRDGExecuteFn(
					[PoolPtr, Rhi, Slot](const Maho::FRDGPassContext& Ctx)
					{ (void)PoolPtr->RecordDirtyUploads(*Rhi, Ctx.CommandList, Slot); });
			});

		(void)RDG.AddPass("SwarmWorld.CaptureViews",
			[PoolPtr, Rhi, Slot, Order](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
			{
				if (Order.IsValid())
				{
					Builder.ReadBuffer(Order, Maho::ERHIBufferState::ShaderRead);
				}
				return Maho::FRDGExecuteFn(
					[PoolPtr, Rhi, Slot](const Maho::FRDGPassContext& Ctx)
					{ PoolPtr->RecordCaptureViews(*Rhi, Ctx.CommandList, Slot); });
			});
	}

private:
	FAsyncCapturePool& Pool;
};

} // namespace MahoAgentHostSwarm