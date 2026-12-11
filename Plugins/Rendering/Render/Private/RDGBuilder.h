/// @file
/// @brief The FLAT frame graph of `Render.dll`: one address-stable resource ledger per ring slot, a
///        serial setup phase that derives every image barrier, and one task per pass submitted
///        straight to the HOST's single `FTaskSystem`.
/// @note Architecture red line: this builder owns NO `FTaskGraph` and NO `FWorkerPool`. `AddPass` calls
///       `FTaskSystem::AddTask` directly; pass ordering is derived by the host's `FMemoryAccessLedger`
///       from `TRead` / `TWrite` claims on each resource's 1-byte ledger token, so multi-core recording
///       never needs a lock and never races.
/// @note Why the state is mutated ONLY during setup: `TrackedState` is advanced on the submitting
///       thread while the pass declares what it wants. The execute body merely replays the barrier list
///       it was handed, so no worker ever writes shared graph state — that is what makes "N passes on
///       N workers" safe without a single mutex in the recording path.
/// @note A `FTaskBuilder` claim records the ADDRESS of a resource's ledger token (`Core/Task/Access.h`:
///       `Begin = &value`, `End = Begin + sizeof(value)`), so the per-slot pools may not reallocate while
///       the frame they belong to is open. They are therefore GROWN AT THE FRAME BOUNDARY only
///       (`BeginFrame`, serial, after the host waited that ring slot's fence) and REUSED across frames;
///       a frame that outgrows its pool fails fast instead of silently dropping a declaration.
/// @note An entry carries its own region (`ERDGResourceType`), never a fixed index range: a range needs a
///       per-region CAPACITY, and a capacity is exactly what this mechanism must not own (UE's RDG
///       grows its pass/transition arrays on demand — `Engine/Source/Runtime/RenderCore/Private/`
///       `RenderGraphBuilder.cpp:21`, `Public/RenderGraphPass.h:137,150`).
#pragma once

#include <Render/IRender.h>

#include <Core/Task/TaskSystem.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::Render
{

// R0 single-source note (frame ring depth): this file declares NO ring ceiling. The ONE source of the
// ring depth is `IRHI::GetFramesInFlight()` — the value the DEVICE was actually created with — and
// `Initialize` below either accepts exactly that value or refuses with an error. It never truncates a
// larger K down to a constant of its own (a private 16 used to silently fold `K > 16` onto slot 0, which
// is the same input the RHI rejects at `VulkanRHIModule.cpp:516-521`).

/// @brief First-reservation granule of a per-slot resource pool (named / transient / external entries).
///
/// This is a CAPACITY HINT, not a limit. UE's RDG sizes its per-pass transition array exactly this way —
/// an inline bucket plus an unbounded array behind it (`Engine/Source/Runtime/RenderCore/Private/`
/// `RenderGraphBuilder.cpp:1425` `TInlineAllocator<32, FRDGArrayAllocator>` over `TArray`): the bucket
/// only decides how much is reserved up front, never how much fits. Here the pool is reserved to this
/// granule on the first frame, doubles whenever a frame fills it, and keeps its capacity otherwise
/// (`NextPoolCapacity`), so "steady state" costs zero allocation and no declaration is ever dropped for
/// want of a slot.
inline constexpr std::size_t KRDGPoolGrowthStep = 32;

/// @brief First-reservation granule of the per-frame PASS record array.
///
/// Same rule, and 64 is taken from UE's own bucket for "a realistic number of passes in one graph"
/// (`Engine/Source/Runtime/RenderCore/Private/RenderGraphBuilder.cpp:3129`
/// `TInlineAllocator<64, FRDGArrayAllocator>`). It is a hint: a frame that needs more than this grows the
/// array at the NEXT frame boundary and is explicitly REFUSED (fail-fast, logged) until then — it is
/// never silently truncated, because a dropped pass is a missing barrier and a missing submit.
inline constexpr std::size_t KRDGPassGrowthStep = 64;

/// @brief Which region of a per-slot pool an entry belongs to.
///
/// Carried ON the entry instead of being derived from a fixed index range: a range needs a per-region
/// CAPACITY, and a capacity is what turned "one transient too many" into a silently dropped declaration
/// (the pass then read an image nobody had declared). `Free` marks an entry that no region owns this
/// frame — it is what a transient, an import or a named target is allocated FROM.
enum class ERDGResourceType : std::uint8_t
{
	Free = 0,
	/// @brief A persistent target the owner handed in (`ImportRenderTarget`); textures only.
	Named,
	/// @brief Owned by the pool, reused ACROSS frames by descriptor (zero `vkCreate*` in steady state).
	Transient,
	/// @brief Owned by the caller; this builder only orders and barriers it, and NEVER destroys it.
	External,
};

/// @brief One named persistent target handed to `BeginFrame` for THIS ring slot.
///
/// `BeginFrame` reserves one pool entry per name and stores the name + descriptor ON that entry, so
/// `ImportRenderTarget(Name)` is a linear name compare over the pool and never a hash of a caller-owned
/// string. A name the snapshot does not have (a target created during the frame) is resolved through the
/// owner's resolver and appended the same way.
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
	/// @brief Which region owns this entry this frame (`Free` == reusable by any of them).
	ERDGResourceType  Type         = ERDGResourceType::Free;
	bool              bActive      = false;
	/// @brief The name a `Named` entry was bound under this frame (empty for every other region).
	std::string       Name;
};

/// @brief One exact `OldState -> NewState` image transition recorded at the head of a pass.
struct FRDGImageBarrier
{
	FRHITextureHandle Texture{};
	ERHITextureState  OldState = ERHITextureState::Undefined;
	ERHITextureState  NewState = ERHITextureState::Undefined;
};

/// @brief Copyable barrier list handed from the setup phase to the pass's execute body.
///
/// A `std::vector` on purpose: the count is the pass's own declaration, which this mechanism has no
/// business capping. UE does the same — `RenderGraphPass.h:137,150` (`Transitions.Reserve(...)` over an
/// unbounded `TArray<FRDGTransitionInfo>`). The old fixed 24 silently DROPPED the overflow while leaving
/// `TrackedState` unadvanced, i.e. it turned "a wide post pass" into a missing barrier (a GPU race).
/// Pure mechanism rule: capacity is not this mechanism's concern, and an overflow must be OBSERVABLE
/// (refuse, never silently rewrite) — with a growable list there is no overflow left to hide.
struct FRDGPassBarrierList
{
	std::vector<FRDGImageBarrier> Items;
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
	/// @brief `Transient` (pool-owned, recycled by descriptor) or `External` (never destroyed here).
	///        Buffers never carry `Named`; `Free` marks an entry no region owns this frame.
	ERDGResourceType  Type         = ERDGResourceType::Free;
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
///
/// The buffer analogue of `FRDGPassBarrierList`, for the same reason: dropping a declared UAV / indirect
/// dependency is a GPU data race, so the list grows to whatever the pass declared.
struct FRDGPassBufferBarrierList
{
	std::vector<FRDGBufferBarrier> Items;
};

/// @brief Per-ring-slot frame graph state (its pools grow at the frame boundary, never mid-frame).
struct FRDGSlotState
{
	/// @brief The texture pool: named persistent targets, transients and external bindings.
	///
	/// One pool with a per-entry region, sized at `BeginFrame` from the demand of the PREVIOUS round
	/// (`NextPoolCapacity`): transients keep their `FRHITextureHandle` across frames, so a steady-state
	/// frame issues zero `vkCreateImage`. It may not be resized while the frame is open — a claim records
	/// the ADDRESS of `LedgerToken` and the workers index these entries concurrently.
	std::vector<FRDGSlotResource> Resources;
	/// @brief The buffer ledger, grown and reused exactly like `Resources`.
	std::vector<FRDGSlotBuffer>   Buffers;

	/// @brief The published command list of each pass, in SUBMISSION order (`AddPass` order).
	///
	/// Contiguous AND stationary for the whole frame: the submit pass claims this memory as a
	/// `ReadSpan` (`Begin = data()`, `End = Begin + size * sizeof`) and every pass claims its own cell
	/// (`TWrite`) before it publishes. Its CAPACITY is therefore raised only in `BeginFrame`, from the
	/// demand of the previous round; a frame that outgrows it is refused loudly, never truncated.
	std::vector<FRHICommandListHandle> PassCommandHandles;
	std::vector<FTaskHandle>           PassTaskHandles;
	/// @brief The name of each pass, in SUBMISSION order (`AddPass` order).
	///
	/// Kept purely as an observable: the renderer prints the submission order of the first frame so a
	/// human can verify "3D before UI" at a glance, and after a stage-ordering regression the log line
	/// itself names the offending pass. It is never consulted to derive an order.
	std::vector<std::string>           PassNames;

#if MAHO_DO_CHECK
	/// @brief The CONTRACT ROLE of each pass, in SUBMISSION order (`AddPass` order) -- the ring entry of
	///        the frame-order contract's runtime half.
	///
	/// One vector per ring slot, so the ring IS `Slots` (depth = the device's K): a slot's entry is
	/// cleared by `BeginFrame` and completed by `EndFrame`, which validates it and publishes the copy
	/// `IRenderService::GetExecutedPassOrder` hands out. Compiled out entirely in a Shipping build
	/// (`MAHO_DO_CHECK == 0`): no vector, no append, no validation -- zero cost, not "cheap".
	///
	/// It never influences anything: the RDG does not consult it to order passes (the host ledger and
	/// the explicit `DependsOn` calls do that), it is written by the setup thread only, and it holds
	/// 1-byte ids rather than copies of the pass names.
	std::vector<ERenderPassId>         PassIds;
#endif

	/// @brief The pass names of the PREVIOUS round of this slot, snapshotted by `BeginFrame`.
	///
	/// The GPU-timing readback runs on a worker while the setup thread is still adding this frame's
	/// passes, so it must read a buffer the setup thread is NOT touching. `BeginFrame` (serial, before
	/// any task exists) copies the outgoing names here, which makes the readback race-free by
	/// construction instead of by a lock.
	std::vector<std::string>           LastPassNames;

	/// @brief The frame number the PREVIOUS round of this slot was submitted with.
	///
	/// Snapshotted by `BeginFrame` next to `LastPassNames` for exactly the same reason: the GPU-timing
	/// readback runs on a worker and reports WHICH frame its numbers belong to, so it must read a value the
	/// setup thread is not rewriting while it runs.
	std::uint64_t                                  LastFrameNumber = 0;

	FRHIExtent2D                                   Extent{};
	std::uint64_t                                  FrameNumber      = 0;
	FTaskHandle                                    AdmissionHandle{};
	bool                                           bActive          = false;
	/// @brief The texture this frame's present pass blits (`{}` unless a feature names one).
	FRDGTextureHandle                              PresentSource{};

	/// @brief The OUTGOING round asked for an entry the pool did not have (it was refused, loudly).
	///
	/// This is the demand signal `BeginFrame` doubles on: a refusal must cost exactly one frame, and the
	/// refused declaration is never part of the pool, so counting entries alone could never see it.
	bool                                           bTexturePoolExhausted = false;
	bool                                           bBufferPoolExhausted  = false;
	/// @brief The OUTGOING round added a pass the array had no room for (it was refused, loudly).
	bool                                           bPassArrayExhausted   = false;

	/// @brief Resolves a handle to its live resource (`nullptr` for a stale generation).
	[[nodiscard]] FRDGSlotResource* Resolve(FRDGTextureHandle Handle) noexcept
	{
		if (Handle.Index >= Resources.size())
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
		if (Handle.Index >= Buffers.size())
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

	/// @brief Binds the host task system / pool / RHI and sizes the ring from the DEVICE's K.
	///
	/// @param FramesInFlight The K the caller resolved. It must equal `InRHI.GetFramesInFlight()`; a
	///        disagreement (or a device that reports `0`) is REFUSED with an error, never reconciled by
	///        truncating one of the two values.
	/// @return `false` when the ring could not be sized; the builder then stays inert (no slot state is
	///         ever indexed) and every frame entry point refuses.
	bool Initialize(IRHI& InRHI, FWorkerPool& InPool, std::size_t FramesInFlight);
	/// @brief Releases every texture still held by the pools (the caller already fenced the GPU).
	void Shutdown();

	/// @brief Opens `Slot` for a new frame: grows the pools from the previous round's demand, returns every
	///        non-transient entry to the FREE pool, re-reserves the named targets and keeps the transient
	///        allocations for descriptor reuse.
	/// @return `false` when `Slot` is outside the device's ring (`IRHI::GetFramesInFlight()`), or before
	///         `Initialize`: the frame is NOT opened, one error line names the rejected slot, and every
	///         later entry point of this frame refuses through the closed `bActive` state.
	bool BeginFrame(FTaskSystem& System, std::size_t Slot, const FRDGFrameDesc& FrameDesc,
		FTaskHandle AdmissionHandle, std::uint64_t FrameNumber);
	/// @brief Closes the frame opened by `BeginFrame`.
	void EndFrame();

	// ── IRDGBuilder ────────────────────────────────────────────────────────────────────────

	FTaskHandle AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn,
		ERenderPassId PassId = ERenderPassId::Unknown) override;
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

	// ── Frame order contract (the runtime witness; check builds only) ─────────────────────

	/// @brief Copies the pass-role sequence of the most recently COMPLETED frame, in submission order.
	///
	/// `EndFrame` publishes the sequence of the slot it closes, so this answers "what did the frame that
	/// just finished record, and in what order" -- the read-only view `IRenderService` forwards.
	/// @param OutOrder Cleared first.
	/// @return `false` when the recording is compiled out (`MAHO_DO_CHECK == 0`) or before the first frame
	///         has completed.
	bool GetLastCompletedPassOrder(std::vector<ERenderPassId>& OutOrder) const;

	/// @brief The FIRST contract violation this builder's runtime witness ever saw (`None` when clean).
	///
	/// Sticky on purpose: a real-machine run must report the defect even if it takes a thousand frames to
	/// reproduce, and the value names the rule that broke (`ToString(EFrameOrderViolation)`).
	[[nodiscard]] EFrameOrderViolation GetFirstFrameOrderViolation() const noexcept
	{
#if MAHO_DO_CHECK
		return FirstFrameOrderViolation;
#else
		return EFrameOrderViolation::None;
#endif
	}

	/// @brief How many frames the runtime witness rejected (always `0` in a Shipping build).
	[[nodiscard]] std::size_t GetFrameOrderViolationCount() const noexcept
	{
#if MAHO_DO_CHECK
		return FrameOrderViolationCount;
#else
		return 0;
#endif
	}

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

		/// @brief Hands the derived barrier list to the pass's execute body (moved, never copied).
		[[nodiscard]] FRDGPassBarrierList TakeBarriers() noexcept { return std::move(Barriers); }
		[[nodiscard]] FRDGPassBufferBarrierList TakeBufferBarriers() noexcept
		{
			return std::move(BufferBarriers);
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

#if MAHO_DO_CHECK
	/// @brief The pass-role sequence of the most recently COMPLETED frame.
	///
	/// Published by `EndFrame`, read by `GetLastCompletedPassOrder`. It is a COPY, not a reference into
	/// the ring: the render service may ask for it at any time, including after the same ring slot has
	/// been reopened for the next frame.
	std::vector<ERenderPassId>  LastCompletedPassOrder;
	/// @brief The FIRST contract violation the runtime witness ever saw (`None` while clean). The frame
	///        number it belongs to is in the one log line that reports it.
	EFrameOrderViolation        FirstFrameOrderViolation         = EFrameOrderViolation::None;
	/// @brief How many frames the runtime witness rejected.
	std::size_t                 FrameOrderViolationCount         = 0;
	/// @brief `true` once the first violation has been logged (one line per session, never per frame).
	bool                        bFrameOrderViolationLogged       = false;
#endif

	/// @brief One state per ring position of the DEVICE: sized from `IRHI::GetFramesInFlight()` at
	///        `Initialize`, never from a compile-time ceiling of this builder's own.
	///
	/// Invariant: `Slots.size() == 1` before `Initialize` (one inert, closed entry) and
	/// `Slots.size() == FrameSlotCount` afterwards. The single entry guarantees that `Active()` is always a
	/// valid reference, so a call made before `Initialize` is REFUSED by the closed-frame check instead of
	/// indexing past the end of an empty vector.
	std::vector<FRDGSlotState> Slots{ FRDGSlotState{} };
};

} // namespace Maho::Render