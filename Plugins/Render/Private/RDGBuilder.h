/// @file
/// @brief The FLAT frame graph of `Render.dll`: one fixed, address-stable resource ledger per ring
///        slot, a serial setup phase that derives every image barrier, and one task per pass submitted
///        straight to the HOST's single `FTaskSystem`.
/// @note Architecture red line: this builder owns NO `FTaskGraph` and NO `FWorkerPool`. `AddPass` calls
///       `FTaskSystem::AddTask` directly; pass ordering is derived by the host's `FMemoryAccessLedger`
///       from `TRead` / `TWrite` claims on each resource's 1-byte ledger token, so multi-core recording
///       never needs a lock and never races.
/// @note Why the state is mutated ONLY during setup: `TrackedState` is advanced on the submitting
///       thread while the pass declares what it wants. The execute body merely replays the barrier list
///       it was handed, so no worker ever writes shared graph state — that is what makes "N passes on
///       N workers" safe without a single mutex in the recording path.
/// @note The arrays are FIXED (`std::array`) and sized once at `Initialize`: a `FTaskBuilder` claim
///       records the ADDRESS of a resource's ledger token, so a container that could reallocate would
///       hand the ledger a dangling address. Fixed arrays make that impossible by construction.
/// @note Named persistent targets occupy the FIRST `KMaxRDGNamedTexturesPerSlot` slots (bound lazily
///       through `ImportRenderTarget(Name)`), transients the remaining ones. A name never renumbers the
///       transient pool, so a handle captured by a feature keeps exactly one meaning per frame.
#pragma once

#include <Render/IRender.h>

#include <Core/Task/TaskSystem.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::Render
{

/// @brief Hard ceiling for the ring depth (`r.FramesInFlight`); keeps the per-slot bookkeeping a
///        compile-time-sized fixed array with zero heap churn.
inline constexpr std::size_t KMaxRDGFrameSlots = 16;

/// @brief How many named persistent targets one frame may import (`"Scene3DColor"`, ...).
inline constexpr std::size_t KMaxRDGNamedTexturesPerSlot = 32;

/// @brief How many transient textures one frame may declare.
///
/// 32 (not 16) because a modern deferred/post chain is texture-hungry: depthHalf + aoA/aoB + volA/volB +
/// six bloom downs + five bloom ups + streakA/streakB + motion + LDR is already ~20 live transients in
/// ONE frame, and a feature that then adds an SSAO history or a TAA ping-pong would silently lose its
/// last few declarations.
inline constexpr std::size_t KMaxRDGTransientTexturesPerSlot = 32;

/// @brief How many EXTERNAL textures one frame may import (`ImportExternalTexture`).
///
/// They live in their own index range and are never destroyed by this builder: the owner keeps the
/// lifetime, the graph only orders and barriers them.
inline constexpr std::size_t KMaxRDGExternalTexturesPerSlot = 16;

/// @brief First index of the EXTERNAL region (named and transient ranges precede it).
inline constexpr std::size_t KMaxRDGExternalTextureBase =
	KMaxRDGNamedTexturesPerSlot + KMaxRDGTransientTexturesPerSlot;

/// @brief Per-slot texture budget (named persistent + transient + externally owned).
inline constexpr std::size_t KMaxRDGTexturesPerSlot =
	KMaxRDGExternalTextureBase + KMaxRDGExternalTexturesPerSlot;

/// @brief Per-frame pass budget.
inline constexpr std::size_t KMaxRDGPassesPerFrame = 64;

/// @brief Per-pass image-barrier budget.
///
/// 24 (not 16): one post-processing pass legitimately declares a read on every input plus a write on its
/// output — e.g. a composite reading depth, AO, volumetrics, three bloom levels and a streak buffer while
/// writing LDR — and a silent overflow there is a MISSING barrier (a race), not a cosmetic truncation.
inline constexpr std::size_t KMaxRDGBarriersPerPass = 24;

/// @brief How many TRANSIENT buffers one frame may declare (`CreateTransientBuffer`).
///
/// Like the transient TEXTURE pool these slots own their `FRHIBuffer` and are reused ACROSS frames by
/// descriptor, so a steady-state frame issues zero `vkCreateBuffer`.
inline constexpr std::size_t KMaxRDGTransientBuffersPerSlot = 32;

/// @brief How many EXTERNAL buffers one frame may import (`ImportExternalBuffer`).
///
/// An imported buffer belongs to its caller (a persistent GPU buffer an upper layer owns, an indirect
/// argument list, a readback target, ...): the graph only tracks and barriers it and NEVER destroys it.
inline constexpr std::size_t KMaxRDGExternalBuffersPerSlot = 32;

/// @brief First index of the EXTERNAL buffer region (transient buffers precede it).
inline constexpr std::size_t KMaxRDGExternalBufferBase = KMaxRDGTransientBuffersPerSlot;

/// @brief Per-slot buffer budget (transient + externally owned).
inline constexpr std::size_t KMaxRDGBuffersPerSlot =
	KMaxRDGExternalBufferBase + KMaxRDGExternalBuffersPerSlot;

/// @brief Per-pass BUFFER-barrier budget.
///
/// The buffer analogue of `KMaxRDGBarriersPerPass`: a GPU-driven pass legitimately declares an indirect
/// argument read, a count read and several SSBO reads/writes, and dropping one of those is a missing
/// UAV / indirect dependency — a data race on the GPU, not a cosmetic truncation.
inline constexpr std::size_t KMaxRDGBufferBarriersPerPass = 24;

/// @brief One named persistent target handed to `BeginFrame` for THIS ring slot.
///
/// The RDG copies the name + descriptor and binds the texture at the name's INDEX (the order the owner
/// handed them in), so `ImportRenderTarget(Name)` is a linear name compare and never a hash of a
/// caller-owned string.
struct FRDGNamedTarget
{
	std::string       Name;
	FRHITextureHandle Texture{};
	FRHITextureDesc   Desc{};
};

/// @brief Lazy resolver the OWNER installs so a target created DURING a frame can still be imported.
///
/// A `Setup`-stage feature creates / resizes its named targets while the frame is already open (that is
/// the whole point of the stage), so the eager snapshot taken by `BeginFrame` cannot contain them yet.
/// The resolver lets `ImportRenderTarget(Name)` ask the owner for a name the snapshot did not have.
using FRDGNamedTargetResolver = bool (*)(const void* UserData, std::string_view Name,
	FRDGNamedTarget& OutTarget);

/// @brief The per-frame inputs of the flat RDG (swapchain size + this slot's named targets).
struct FRDGFrameDesc
{
	FRHIExtent2D                    SwapchainExtent{};
	std::span<const FRDGNamedTarget> NamedTargets;
	/// @brief Optional lazy lookup for names created during THIS frame (see `FRDGNamedTargetResolver`).
	const void*              NamedTargetUserData     = nullptr;
	FRDGNamedTargetResolver  ResolveNamedTarget      = nullptr;
};

/// @brief One RDG texture tracked by one ring slot.
struct FRDGSlotResource
{
	/// @brief The ledger anchor: a STABLE 1-byte object whose address `FTaskBuilder::Read/Write` claims.
	std::uint8_t      LedgerToken  = 0;
	FRHITextureHandle RHIHandle{};
	FRHITextureDesc   Desc{};
	std::uint32_t     Generation   = 1;
	ERHITextureState  TrackedState = ERHITextureState::Undefined;
	bool              bPersistent  = false;
	bool              bActive      = false;
};

/// @brief One exact `OldState -> NewState` image transition recorded at the head of a pass.
struct FRDGImageBarrier
{
	FRHITextureHandle Texture{};
	ERHITextureState  OldState = ERHITextureState::Undefined;
	ERHITextureState  NewState = ERHITextureState::Undefined;
};

/// @brief Copyable barrier list handed from the setup phase to the pass's execute body.
struct FRDGPassBarrierList
{
	std::array<FRDGImageBarrier, KMaxRDGBarriersPerPass> Items{};
	std::uint32_t                                        Count = 0;
};

/// @brief One RDG buffer tracked by one ring slot (transient OR externally owned).
struct FRDGSlotBuffer
{
	/// @brief The ledger anchor: a STABLE 1-byte object whose address `FTaskBuilder::Read/Write` claims.
	std::uint8_t      LedgerToken  = 0;
	FRHIBufferHandle  RHIHandle{};
	FRHIBufferDesc    Desc{};
	std::uint32_t     Generation   = 1;
	ERHIBufferState   TrackedState = ERHIBufferState::Undefined;
	/// @brief `true` for an imported buffer: never destroyed by the pool, never recycled as a transient.
	bool              bExternal    = false;
	bool              bActive      = false;
};

/// @brief One exact `OldState -> NewState` buffer dependency recorded at the head of a pass.
struct FRDGBufferBarrier
{
	FRHIBufferHandle Buffer{};
	ERHIBufferState  OldState = ERHIBufferState::Undefined;
	ERHIBufferState  NewState = ERHIBufferState::Undefined;
};

/// @brief Copyable buffer-barrier list handed from the setup phase to the pass's execute body.
struct FRDGPassBufferBarrierList
{
	std::array<FRDGBufferBarrier, KMaxRDGBufferBarriersPerPass> Items{};
	std::uint32_t                                               Count = 0;
};

/// @brief Per-ring-slot frame graph state (allocated once, never resized).
struct FRDGSlotState
{
	std::array<FRDGSlotResource, KMaxRDGTexturesPerSlot>  Resources{};
	/// @brief The buffer ledger. Fixed-size and address-stable for exactly the same reason as `Resources`:
	///        a claim records the ADDRESS of `LedgerToken`.
	std::array<FRDGSlotBuffer, KMaxRDGBuffersPerSlot>     Buffers{};
	std::array<FRDGNamedTarget, KMaxRDGNamedTexturesPerSlot> NamedTargets{};
	std::array<FRHICommandListHandle, KMaxRDGPassesPerFrame> PassCommandHandles{};
	std::array<FTaskHandle, KMaxRDGPassesPerFrame>           PassTaskHandles{};
	/// @brief The name of each pass, in SUBMISSION order (`AddPass` order).
	///
	/// Kept purely as an observable: the renderer prints the submission order of the first frame so a
	/// human can verify "3D before UI" at a glance, and after a stage-ordering regression the log line
	/// itself names the offending pass. It is never consulted to derive an order.
	std::array<std::string, KMaxRDGPassesPerFrame> PassNames{};

	/// @brief The pass names of the PREVIOUS round of this slot, snapshotted by `BeginFrame`.
	///
	/// The GPU-timing readback runs on a worker while the setup thread is still adding this frame's
	/// passes, so it must read a buffer the setup thread is NOT touching. `BeginFrame` (serial, before
	/// any task exists) copies the outgoing names here, which makes the readback race-free by
	/// construction instead of by a lock.
	std::array<std::string, KMaxRDGPassesPerFrame> LastPassNames{};
	std::uint32_t                                  LastPassCount = 0;

	std::uint32_t                                  NamedTargetCount = 0;
	/// @brief How many `ImportExternalTexture` slots are live this frame (they are never destroyed here).
	std::uint32_t                                  ExternalCount    = 0;
	/// @brief How many TRANSIENT buffer slots are live this frame (reused by descriptor next frame).
	std::uint32_t                                  TransientBufferCount = 0;
	/// @brief How many `ImportExternalBuffer` slots are live this frame (never destroyed here).
	std::uint32_t                                  ExternalBufferCount  = 0;
	std::uint32_t                                  ResourceCount    = 0;
	std::uint32_t                                  PassCount        = 0;
	FRHIExtent2D                                   Extent{};
	std::uint64_t                                  FrameNumber      = 0;
	FTaskHandle                                    AdmissionHandle{};
	bool                                           bActive          = false;
	/// @brief The texture this frame's present pass blits (`{}` unless a feature names one).
	FRDGTextureHandle                              PresentSource{};

	/// @brief Resolves a handle to its live resource (`nullptr` for a stale generation).
	[[nodiscard]] FRDGSlotResource* Resolve(FRDGTextureHandle Handle) noexcept
	{
		if (Handle.Index >= KMaxRDGTexturesPerSlot)
		{
			return nullptr;
		}
		FRDGSlotResource& Resource = Resources[Handle.Index];
		if (Resource.Generation != Handle.Generation || !Resource.RHIHandle.IsValid())
		{
			return nullptr;
		}
		return &Resource;
	}

	/// @brief Read-only overload.
	[[nodiscard]] const FRDGSlotResource* Resolve(FRDGTextureHandle Handle) const noexcept
	{
		return const_cast<FRDGSlotState*>(this)->Resolve(Handle);
	}

	/// @brief Resolves a BUFFER handle to its live ledger entry (`nullptr` for a stale generation).
	[[nodiscard]] FRDGSlotBuffer* Resolve(FRDGBufferHandle Handle) noexcept
	{
		if (Handle.Index >= KMaxRDGBuffersPerSlot)
		{
			return nullptr;
		}
		FRDGSlotBuffer& Buffer = Buffers[Handle.Index];
		if (Buffer.Generation != Handle.Generation || !Buffer.RHIHandle.IsValid())
		{
			return nullptr;
		}
		return &Buffer;
	}

	/// @brief Read-only overload.
	[[nodiscard]] const FRDGSlotBuffer* Resolve(FRDGBufferHandle Handle) const noexcept
	{
		return const_cast<FRDGSlotState*>(this)->Resolve(Handle);
	}
};

/// @brief True for the two depth formats the RHI exposes (a write defaults to the depth attachment).
[[nodiscard]] constexpr bool IsDepthTextureFormat(ERHIFormat Format) noexcept
{
	return Format == ERHIFormat::D32_SFloat || Format == ERHIFormat::D24_UNorm_S8_UInt;
}

/// @brief The flat RDG builder used by `IRenderService::BuildFrame`.
class FRDGBuilder final : public IRDGBuilder
{
public:
	FRDGBuilder()           = default;
	~FRDGBuilder() override = default;

	FRDGBuilder(const FRDGBuilder&)            = delete;
	FRDGBuilder& operator=(const FRDGBuilder&) = delete;

	/// @brief Binds the host task system / pool / RHI and sizes the ring.
	bool Initialize(IRHI& InRHI, FWorkerPool& InPool, std::size_t FramesInFlight);
	/// @brief Releases every texture still held by the pools (the caller already fenced the GPU).
	void Shutdown();

	/// @brief Opens `Slot` for a new frame: rebinds the named targets, retires every transient.
	void BeginFrame(FTaskSystem& System, std::size_t Slot, const FRDGFrameDesc& FrameDesc,
		FTaskHandle AdmissionHandle, std::uint64_t FrameNumber);
	/// @brief Closes the frame opened by `BeginFrame`.
	void EndFrame();

	// ── IRDGBuilder ────────────────────────────────────────────────────────────────────────

	FTaskHandle AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn) override;
	FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) override;

	[[nodiscard]] FRDGTextureHandle ImportRenderTarget(std::string_view Name) override;
	[[nodiscard]] FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState = ERHITextureState::ShaderRead) override;
	[[nodiscard]] FRHIExtent2D      GetTextureExtent(FRDGTextureHandle Handle) const noexcept override;
	[[nodiscard]] ERHIFormat        GetTextureFormat(FRDGTextureHandle Handle) const noexcept override;

	FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc) override;
	[[nodiscard]] FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState = ERHIBufferState::ShaderRead) override;
	[[nodiscard]] std::uint64_t    GetBufferSize(FRDGBufferHandle Handle) const noexcept override;

	void SetPresentSource(FRDGTextureHandle Handle) noexcept override;
	[[nodiscard]] FRDGTextureHandle GetPresentSource() const noexcept override;

	[[nodiscard]] FRHIExtent2D GetSwapchainExtent() const noexcept override;

	// ── Render-internal accessors (used by the present pass) ───────────────────────────────

	/// @brief The pass command handles recorded SO FAR this frame (`[0, GetPassCount())`).
	[[nodiscard]] std::span<const FRHICommandListHandle> GetPassCommandHandles() const noexcept;
	[[nodiscard]] std::uint32_t                          GetPassCount() const noexcept;
	/// @brief The name of pass `PassIndex` of the OPEN frame (empty when out of range).
	[[nodiscard]] std::string_view                       GetPassName(std::uint32_t PassIndex) const noexcept;
	[[nodiscard]] FTaskHandle     GetPassTaskHandle(std::uint32_t PassIndex) const noexcept;
	[[nodiscard]] std::size_t     GetTransientTextureCount() const noexcept;
	/// @brief How many `vkCreateImage` the pool had to issue (0 in steady state after the first ring).
	[[nodiscard]] std::size_t     GetTransientCreateCount() const noexcept { return TransientCreates; }
	/// @brief How many `CreateTransientTexture` calls were served by an EXISTING allocation.
	[[nodiscard]] std::size_t     GetTransientReuseCount() const noexcept { return TransientReuses; }

	/// @brief `FRDGPassContext::ResolveTexture` for one slot state (never touches shared graph state).
	static FRHITextureHandle ResolveTexture(const void* UserData, FRDGTextureHandle Handle) noexcept;

	/// @brief `FRDGPassContext::ResolveBuffer` for one slot state (never touches shared graph state).
	static FRHIBufferHandle ResolveBuffer(const void* UserData, FRDGBufferHandle Handle) noexcept;

	/// @brief Resolves a handle against the OPEN frame's slot (setup-thread accessor for built-in
	///        passes, which need the RHI handle outside an execute body).
	[[nodiscard]] FRHITextureHandle ResolveActiveTexture(FRDGTextureHandle Handle) const noexcept;

	/// @brief The BUFFER counterpart of `ResolveActiveTexture`.
	[[nodiscard]] FRHIBufferHandle ResolveActiveBuffer(FRDGBufferHandle Handle) const noexcept;

	/// @brief How many `vkCreateBuffer` the transient buffer pool had to issue.
	[[nodiscard]] std::size_t GetTransientBufferCreateCount() const noexcept
	{
		return TransientBufferCreates;
	}

	/// @brief How many `CreateTransientBuffer` calls were served by an EXISTING allocation.
	[[nodiscard]] std::size_t GetTransientBufferReuseCount() const noexcept
	{
		return TransientBufferReuses;
	}

	// ── GPU timestamps (per-pass profiling) ────────────────────────────────────────────────

	/// @brief Whether this builder records start/end timestamps around every pass.
	[[nodiscard]] bool IsGpuTimingEnabled() const noexcept { return bTimestampsEnabled; }

	/// @brief How many passes per frame can be timed (`GetTimestampQueryCapacity() / 2`).
	[[nodiscard]] std::uint32_t GetTimestampPassCapacity() const noexcept
	{
		return TimestampPassCapacity;
	}

	/// @brief Converts the ticks captured from the PREVIOUS round of the open slot into pass timings.
	///
	/// Call from a task that depends on the frame's admission task (`BeginFrameSlot`): that task waits
	/// the slot fence, which is what makes the previous round's timestamps readable without a
	/// `vkDeviceWaitIdle`. A pass whose pair is missing / out of order is simply skipped, so a frame
	/// that used more passes than the timestamp budget still publishes the ones it could time.
	/// @param OutTimings Cleared first; one `FRDGPassGpuTiming` per measurable pass, in submission order.
	/// @return `true` when at least one timing was produced.
	bool CollectGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings);

private:
	/// @brief The per-pass setup view handed to a pass's setup callback.
	class FPassSetup final : public IRDGPassBuilder
	{
	public:
		FPassSetup(FRDGSlotState& InState, FTaskBuilder& InTaskBuilder)
			: State(InState)
			, TaskBuilderRef(InTaskBuilder)
		{
		}

		void                                   ReadTexture(FRDGTextureHandle Handle,
												  ERHITextureState DesiredState) override;
		void                                   WriteTexture(FRDGTextureHandle Handle,
												  ERHITextureState DesiredState) override;
		void                                   ReadBuffer(FRDGBufferHandle Handle,
												  ERHIBufferState DesiredState) override;
		void                                   WriteBuffer(FRDGBufferHandle Handle,
												  ERHIBufferState DesiredState) override;
		[[nodiscard]] FTaskBuilder&            GetTaskBuilder() noexcept override
		{
			return TaskBuilderRef;
		}

		[[nodiscard]] const FRDGPassBarrierList& GetBarriers() const noexcept { return Barriers; }
		[[nodiscard]] const FRDGPassBufferBarrierList& GetBufferBarriers() const noexcept
		{
			return BufferBarriers;
		}

	private:
		void AddBarrier(FRDGSlotResource& Resource, ERHITextureState DesiredState);
		void AddBufferBarrier(FRDGSlotBuffer& Resource, ERHIBufferState DesiredState);

		FRDGSlotState&    State;
		FTaskBuilder&     TaskBuilderRef;
		FRDGPassBarrierList Barriers{};
		FRDGPassBufferBarrierList BufferBarriers{};
	};

	[[nodiscard]] static bool SameTextureDesc(const FRHITextureDesc& Lhs,
		const FRHITextureDesc& Rhs) noexcept;
	[[nodiscard]] static bool SameBufferDesc(const FRHIBufferDesc& Lhs,
		const FRHIBufferDesc& Rhs) noexcept;

	[[nodiscard]] FRDGSlotState&       Active();
	[[nodiscard]] const FRDGSlotState& Active() const;

	IRHI*                       RHI            = nullptr;
	FWorkerPool*                Pool           = nullptr;
	FTaskSystem*                TaskSystem     = nullptr;
	/// @brief The owner's lazy name resolver for the OPEN frame (nullptr when it installed none).
	const void*                 NamedTargetUserData = nullptr;
	FRDGNamedTargetResolver     NamedTargetResolver = nullptr;
	std::size_t                 FrameSlotCount = 0;
	std::size_t                 ActiveSlot     = 0;
	std::size_t                 TransientCreates = 0;
	std::size_t                 TransientReuses  = 0;
	std::size_t                 TransientBufferCreates = 0;
	std::size_t                 TransientBufferReuses  = 0;

	/// @brief Timestamp queries per ring slot (`IRHI::GetMaxTimestampQueriesPerSlot()`), `0` = off.
	std::uint32_t               TimestampQueryCapacity = 0;
	/// @brief Timed passes per frame (`TimestampQueryCapacity / 2`).
	std::uint32_t               TimestampPassCapacity  = 0;
	/// @brief `TimestampQueryCapacity > 0` AND the device reports a usable period.
	bool                        bTimestampsEnabled     = false;

	std::array<FRDGSlotState, KMaxRDGFrameSlots> Slots{};
};

} // namespace Maho::Render