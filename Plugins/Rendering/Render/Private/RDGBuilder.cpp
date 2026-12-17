/// @file
/// @brief Flat RDG implementation: serial setup -> derived barriers -> one host task per pass.
/// @note Every pass runs `ExecuteFn` on a worker with an EXCLUSIVELY owned command list, so the only
///       shared state touched during recording is the (read-only) snapshot of the barrier list and the
///       resolved `FRHITextureHandle` values — no locks, no state machine on the worker side.

#include "RDGBuilder.h"

#include <Core/Base/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Maho::Render
{

namespace
{

/// Pool sizes retain each slot's high water mark. Never add cached transients to the forecast,
/// since an idle entry is replaceable. A refused declaration triggers growth on the next visit.
/// Return zero for an unrepresentable number of records, including the renderer's own additions.
[[nodiscard]] std::size_t NextPoolCapacity(std::size_t Capacity, std::size_t GrowthStep,
	bool bExhausted, std::uint64_t Forecast, std::size_t Extra, std::size_t VectorLimit) noexcept
{
	const std::size_t Limit = std::min<std::size_t>(VectorLimit, UINT32_MAX);
	if (Extra > Limit || Forecast > Limit - Extra || GrowthStep > Limit) return 0;
	const std::size_t Demand = static_cast<std::size_t>(Forecast) + Extra;
	std::size_t Target = std::min(std::max(Capacity, GrowthStep), Limit);
	while (bExhausted || Target < Demand)
	{
		Target = Target > Limit / 2 ? Limit : Target * 2;
		bExhausted = false;
	}
	return Target;
}

// Unlike UE's append-only payloads, all command cells of this graph have a stable upper
// bound before the first worker records. Reserve pairs for that entire range at once.
// See docs/ue_distill/RenderTimestampQueries.md.
[[nodiscard]] std::uint32_t ReserveQueries(IRHI* Device, std::size_t Slot, std::size_t PassCapacity)
try
{
	auto* Service = GetRHITimestamps();
	if (!Service) return 0;
	// A deliberately large forecast can exceed the command handle address space.
	// It must not disable timing for smaller graphs reusing that same array.
	const auto MaxPasses = Service->TimestampQueryLimit(Device) / 2u;
	if (!MaxPasses) return 0;
	std::uint32_t Required{};
	if (TimestampQueryCount(std::min<std::size_t>(PassCapacity, MaxPasses), Required))
	{
		const auto Reserved = Service->ReserveTimestampQueries(Device, Slot, Required);
		if (Reserved >= Required) return Reserved;
	}
	MAHO_LOG_WARN("Render.RDG", "GPU timing unavailable for slot {} ({} pass records)", Slot, PassCapacity);
	return 0;
}
catch (...)
{
	MAHO_LOG_WARN("Render.RDG", "GPU timing reservation failed for slot {}", Slot);
	return 0;
}

/// Prefer free records, then reclaim one idle allocation owned by this slot after slot admission.
/// Named reservations (even inactive ones) and external bindings are never eviction candidates.
/// Keep this graph's generation and ledger anchor when changing ownership.
template <typename TEntry, typename THandle>
[[nodiscard]] std::size_t AcquireEntry(std::vector<TEntry>& Pool, IRHI& Driver,
	void (IRHI::*Destroy)(THandle))
{
	std::size_t Idle = Pool.size();
	for (std::size_t Index = 0; Index < Pool.size(); ++Index)
	{
		const auto& Entry = Pool[Index];
		if (Entry.bActive) continue;
		if (Entry.Type == ERDGResourceType::Free) return Index;
		if (Entry.Type == ERDGResourceType::Transient && Idle == Pool.size()) Idle = Index;
	}
	if (Idle != Pool.size())
	{
		auto& Entry = Pool[Idle];
		if (Entry.RHIHandle.IsValid()) (Driver.*Destroy)(Entry.RHIHandle);
		Entry.RHIHandle = {};
		Entry.Desc = {};
		Entry.Type = ERDGResourceType::Free;
	}
	return Idle;
}

} // namespace

// ── Per-pass setup view ─────────────────────────────────────────────────────────────────────

void FRDGBuilder::FPassSetup::AddBarrier(FRDGSlotResource& Resource, ERHITextureState DesiredState)
{
	// Unchanged layouts still carry RAW and WAW dependencies. Whole image
	// tracking is conservative. See docs/ue_distill/RenderSubmission.md.
	const bool bWritable = DesiredState == ERHITextureState::StorageWrite
		|| DesiredState == ERHITextureState::TransferDst
		|| DesiredState == ERHITextureState::ColorAttachment
		|| DesiredState == ERHITextureState::DepthStencilAttachment;
	if (Resource.TrackedState == DesiredState && !bWritable)
	{
		return;
	}

	// The list is exactly as long as the pass declared: there is no per-pass cap, so nothing can be
	// dropped and `TrackedState` is ALWAYS advanced below. The old fixed 24 returned early here, which
	// left the state machine behind: the next pass then believed the image was already in a layout this
	// pass never reached — a missing barrier, i.e. a GPU race. Capacity is not this mechanism's business
	// (UE sizes `FRDGPass::Transitions` from the pass itself,
	// `Engine/Source/Runtime/RenderCore/Public/RenderGraphPass.h:137,150`); an allocation failure is
	// fatal, which is the only failure mode left.
	Barriers.Items.push_back(FRDGImageBarrier{ Resource.RHIHandle, Resource.TrackedState, DesiredState });

	// The state machine advances on the SERIAL setup thread only: execute bodies replay the list.
	Resource.TrackedState = DesiredState;
}

void FRDGBuilder::FPassSetup::ReadTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState)
{
	FRDGSlotResource* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
		State.bSetupFailed = true;
		MAHO_LOG_ERROR("Render.RDG", "ReadTexture got a stale RDG handle ({}/{})", Handle.Index,
			Handle.Generation);
		return;
	}

	// The claim is what makes the host ledger order this pass against every other pass touching the
	// SAME resource — one byte of anchor, zero heap, no manual dependency macros.
	(void)TaskBuilderRef.Read(Resource->LedgerToken);

	if (DesiredState == ERHITextureState::Undefined)
	{
		return; // "I do not care" reads add no layout transition
	}
	AddBarrier(*Resource, DesiredState);
}

void FRDGBuilder::FPassSetup::WriteTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState)
{
	FRDGSlotResource* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
		State.bSetupFailed = true;
		MAHO_LOG_ERROR("Render.RDG", "WriteTexture got a stale RDG handle ({}/{})", Handle.Index,
			Handle.Generation);
		return;
	}

	(void)TaskBuilderRef.Write(Resource->LedgerToken);

	const ERHITextureState Resolved = (DesiredState == ERHITextureState::Undefined)
		? (IsDepthTextureFormat(Resource->Desc.Format) ? ERHITextureState::DepthStencilAttachment
													  : ERHITextureState::ColorAttachment)
		: DesiredState;
	AddBarrier(*Resource, Resolved);
}

// ── Buffer declarations ────────────────────────────────────────────────────────────────────

void FRDGBuilder::FPassSetup::AddBufferBarrier(FRDGSlotBuffer& Resource, ERHIBufferState DesiredState)
{
	// A buffer has no layout, so an IDENTICAL read-only state needs no dependency (`ShaderRead ->
	// ShaderRead`, `IndirectRead -> IndirectRead`). `StorageReadWrite` and transfer writes need dependencies: two compute
	// passes reading/writing the same SSBO (or a `FillBuffer` followed by a storage pass) MUST get an
	// explicit UAV barrier even when the tracked state does not change, otherwise the second pass can
	// observe the first one's writes out of order.
	const bool bSameState = Resource.TrackedState == DesiredState;
	if (bSameState && DesiredState != ERHIBufferState::StorageReadWrite
		&& DesiredState != ERHIBufferState::TransferDst)
	{
		return;
	}

	// Same rule as `AddBarrier`: the declaration defines the length, `TrackedState` is always advanced,
	// and a UAV / indirect dependency can never be dropped for want of an array slot.
	BufferBarriers.Items.push_back(
		FRDGBufferBarrier{ Resource.RHIHandle, Resource.TrackedState, DesiredState });

	// The state machine advances on the SERIAL setup thread only: execute bodies replay the list.
	Resource.TrackedState = DesiredState;
}

void FRDGBuilder::FPassSetup::ReadBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState)
{
	FRDGSlotBuffer* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
		State.bSetupFailed = true;
		MAHO_LOG_ERROR("Render.RDG", "ReadBuffer got a stale RDG buffer handle ({}/{})", Handle.Index,
			Handle.Generation);
		return;
	}

	// The claim is what makes the host ledger order this pass against every other pass touching the
	// SAME buffer (the indirect-argument producer/consumer pair in particular).
	(void)TaskBuilderRef.Read(Resource->LedgerToken);

	if (DesiredState == ERHIBufferState::Undefined)
	{
		return; // "I do not care" reads add no dependency
	}
	AddBufferBarrier(*Resource, DesiredState);
}

void FRDGBuilder::FPassSetup::WriteBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState)
{
	FRDGSlotBuffer* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
		State.bSetupFailed = true;
		MAHO_LOG_ERROR("Render.RDG", "WriteBuffer got a stale RDG buffer handle ({}/{})", Handle.Index,
			Handle.Generation);
		return;
	}

	(void)TaskBuilderRef.Write(Resource->LedgerToken);

	// `Undefined` means "derive it": a written buffer is a UAV unless the caller says otherwise.
	const ERHIBufferState Resolved = (DesiredState == ERHIBufferState::Undefined)
		? ERHIBufferState::StorageReadWrite
		: DesiredState;
	AddBufferBarrier(*Resource, Resolved);
}

// ── Lifetime ───────────────────────────────────────────────────────────────────────────────

bool FRDGBuilder::Initialize(IRHI& InRHI, FWorkerPool& InPool, std::size_t FramesInFlight)
{
	Shutdown();

	RHI            = &InRHI;
	Pool           = &InPool;

	// ── The ring depth is the DEVICE's K, single-sourced ────────────────────────────────────────────
	//
	// `IRHI::GetFramesInFlight()` is the value the device was created with (`IRHI.h:1448-1452`: "a feature
	// that sizes its own per-slot bookkeeping must use THIS value ... so the RHI ring and the feature's
	// ring can never drift"). A caller that resolved a DIFFERENT K, or a device that reports none, is
	// refused outright: the previous code clamped to a private 16, which silently made the RDG's ring
	// shallower than the RHI's — the same input the RHI itself rejects (`VulkanRHIModule.cpp:516-521`).
	const std::size_t DeviceRing = InRHI.GetFramesInFlight();
	if (DeviceRing == 0)
	{
		MAHO_LOG_ERROR("Render.RDG", "Initialize refused: the device reports a ring depth of 0 (not created "
			"yet)");
		RHI  = nullptr;
		Pool = nullptr;
		return false;
	}
	if (FramesInFlight != DeviceRing)
	{
		MAHO_LOG_ERROR("Render.RDG", "Initialize refused: the caller's ring depth {} disagrees with the "
			"device's {}", FramesInFlight, DeviceRing);
		RHI  = nullptr;
		Pool = nullptr;
		return false;
	}

	FrameSlotCount = DeviceRing;
	Slots.assign(FrameSlotCount, FRDGSlotState{});
	ActiveSlot = 0;

	return true;
}

void FRDGBuilder::Shutdown()
{
	// The named persistent targets are OWNED by the render service and released by it; only the
	// transient pool belongs to this builder. Externally imported textures / buffers are owned by
	// whoever imported them, so nothing in that region is destroyed here.
	for (FRDGSlotState& State : Slots)
	{
		if (RHI != nullptr)
		{
			for (FRDGSlotResource& Resource : State.Resources)
			{
				if (Resource.Type == ERDGResourceType::Transient && Resource.RHIHandle.IsValid())
				{
					RHI->DestroyTexture(Resource.RHIHandle);
				}
			}
			for (FRDGSlotBuffer& Buffer : State.Buffers)
			{
				if (Buffer.Type == ERDGResourceType::Transient && Buffer.RHIHandle.IsValid())
				{
					RHI->DestroyBuffer(Buffer.RHIHandle);
				}
			}
		}
		// The pool capacity itself is released with the storage: it is re-derived from the first frame
		// of the next session, never carried as stale state.
		State = FRDGSlotState{};
	}

	// Back to the single inert entry (see `Slots`): the next `Initialize` sizes the ring again from the
	// device's K, and a frame entry point called in between is refused by the closed slot state.
	Slots.assign(1, FRDGSlotState{});

#if MAHO_DO_CHECK
	// The contract's published sequence belongs to a SESSION: a shutdown that kept it would let the next
	// session answer "the last frame recorded these passes" for a frame it never recorded.
	LastCompletedPassOrder.clear();
	FirstFrameOrderViolation   = EFrameOrderViolation::None;
	FrameOrderViolationCount   = 0;
	bFrameOrderViolationLogged = false;
#endif

	RHI            = nullptr;
	Pool           = nullptr;
	TaskSystem     = nullptr;
	NamedTargetUserData = nullptr;
	NamedTargetResolver = nullptr;
	FrameSlotCount = 0;
	ActiveSlot     = 0;
}

// ── Frame opening / closing ───────────────────────────────────────────────────────────────

bool FRDGBuilder::BeginFrame(FTaskSystem& System, std::size_t Slot, const FRDGFrameDesc& FrameDesc,
	FTaskHandle AdmissionHandle, std::uint64_t FrameNumber)
{
	if (FrameSlotCount == 0 || Slot >= FrameSlotCount)
	{
		// Out of range is a REFUSAL, never a fold onto slot 0 (the previous `? Slot : 0` silently made a
		// stale K render into another frame's ring position). This mirrors `IRHI.h:1444`: an out-of-range
		// slot gets a rejection, never UB and never a rewrite of the caller's input.
		MAHO_LOG_ERROR("Render.RDG", "BeginFrame refused ring slot {} (this builder serves {} slots): the "
			"frame is not opened", Slot, FrameSlotCount);
		return false;
	}

	TaskSystem = &System;
	ActiveSlot = Slot;
	NamedTargetUserData = FrameDesc.NamedTargetUserData;
	NamedTargetResolver = FrameDesc.ResolveNamedTarget;

	FRDGSlotState& State = Slots[ActiveSlot];

	// ── Capacity: raised HERE and only here ────────────────────────────────────────────────────────
	//
	// Ledger anchors and the contiguous command span become address claims during setup. Size
	// all records before publishing the first one. See docs/ue_distill/RenderGraphCapacity.md.
	const FRDGPlan& Plan = FrameDesc.Plan;
	const auto TextureCapacity = NextPoolCapacity(State.Resources.size(), KRDGPoolGrowthStep,
		State.bTexturePoolExhausted, Plan.Textures, FrameDesc.NamedTargets.size(), State.Resources.max_size());
	const auto BufferCapacity = NextPoolCapacity(State.Buffers.size(), KRDGPoolGrowthStep,
		State.bBufferPoolExhausted, Plan.Buffers, 0, State.Buffers.max_size());
	const auto PassLimit = std::min({State.PassCommandHandles.max_size(), State.PassTaskHandles.max_size(),
		State.Passes.max_size()
#if MAHO_DO_CHECK
		, State.PassIds.max_size()
#endif
	});
	const auto PassCapacity = NextPoolCapacity(State.PassCommandHandles.capacity(), KRDGPassGrowthStep,
		State.bPassArrayExhausted, Plan.Passes, 1, PassLimit);
	if (!TextureCapacity || !BufferCapacity || !PassCapacity)
	{
		MAHO_LOG_ERROR("Render.RDG",
			"unrepresentable graph plan (buffers={}, textures={}, named={}, passes={})",
			Plan.Buffers, Plan.Textures, FrameDesc.NamedTargets.size(), Plan.Passes);
		return false;
	}
	State.Resources.resize(TextureCapacity);
	State.Buffers.resize(BufferCapacity);
	State.PassCommandHandles.reserve(PassCapacity);
	State.PassTaskHandles.reserve(PassCapacity);
	State.Passes.reserve(PassCapacity);
#if MAHO_DO_CHECK
	State.PassIds.reserve(PassCapacity);
#endif
	// The refusals of the outgoing round have now been paid for.
	State.bTexturePoolExhausted = false;
	State.bBufferPoolExhausted  = false;
	State.bPassArrayExhausted   = false;

	// The admission task retired the previous receipt before this slot opened.
	State.Receipt = {};
	State.TimingView = 0;
	State.QueryCapacity = ReserveQueries(RHI, Slot, State.PassCommandHandles.capacity());
	State.bSetupFailed = false;
	// One generation per graph, shared across all ring positions. A handle from
	// the previous frame cannot alias a live entry in a different ring slot.
	if (Generation == UINT64_MAX) return false;
	++Generation;

	State.Extent          = FrameDesc.SwapchainExtent;
	State.FrameNumber     = FrameNumber;
	State.AdmissionHandle = AdmissionHandle;
	State.bActive         = true;
	State.PresentSource   = FRDGTextureHandle{};
	State.PassCommandHandles.clear();
	State.PassTaskHandles.clear();
	State.Passes.clear();
#if MAHO_DO_CHECK
	// A ring slot is a SLOT: its contract sequence is the one THIS round records. Clearing here (serial,
	// before any task of this frame exists) is what makes the ring's depth the device's K -- there is no
	// separate cursor and no second ring to drift from it.
	State.PassIds.clear();
#endif

	// New graph generation for EVERY entry: a handle captured by a previous frame can never resolve to the
	// texture that now occupies the same slot. A TRANSIENT entry keeps its `RHIHandle`, which is what
	// makes the descriptor match in `CreateTransientTexture` a zero-allocation reuse; every other region
	// holds no GPU object of its own (the owner keeps the lifetime), so it returns to the FREE pool.
	for (FRDGSlotResource& Resource : State.Resources)
	{
		Resource.Generation   = Generation;
		Resource.InitialState = ERHITextureState::Undefined;
		Resource.TrackedState = ERHITextureState::Undefined;
		Resource.bActive      = false;
		Resource.Name.clear();
		if (Resource.Type != ERDGResourceType::Transient)
		{
			Resource.Type      = ERDGResourceType::Free;
			Resource.RHIHandle = {};
			Resource.Desc      = {};
		}
	}

	// Same rule for the buffer ledger.
	for (FRDGSlotBuffer& Buffer : State.Buffers)
	{
		Buffer.Generation   = Generation;
		Buffer.InitialState = ERHIBufferState::Undefined;
		Buffer.TrackedState = ERHIBufferState::Undefined;
		Buffer.bActive      = false;
		if (Buffer.Type != ERDGResourceType::Transient)
		{
			Buffer.Type      = ERDGResourceType::Free;
			Buffer.RHIHandle = {};
			Buffer.Desc      = {};
		}
	}

	// Named persistent targets: each snapshot name RESERVES one entry (inactive, no tracked state) so a
	// target nobody imports costs zero bookkeeping this frame, and `ImportRenderTarget` only ever binds
	// into an entry that already carries the name. The eager binding is stored on the entry as the
	// fallback for when the owner's lazy resolver has no answer.
	for (const FRDGNamedTarget& Target : FrameDesc.NamedTargets)
	{
		const auto FreeIndex = AcquireEntry(State.Resources, *RHI, &IRHI::DestroyTexture);
		if (FreeIndex >= State.Resources.size())
		{
			// The growth above folds the snapshot size in, so this can only mean the pool was capped by
			// an unexpected extra demand this same frame: refuse loudly, never bind a wrong entry.
			State.bSetupFailed = true;
			State.bTexturePoolExhausted = true;
			MAHO_LOG_ERROR("Render.RDG",
				"named target pool exhausted ({} entries) — '{}' not reserved this frame",
				State.Resources.size(), Target.Name);
			break;
		}

		FRDGSlotResource& Entry = State.Resources[FreeIndex];
		Entry.Type              = ERDGResourceType::Named;
		Entry.Name              = Target.Name;
		Entry.RHIHandle         = Target.Texture;
		Entry.Desc              = Target.Desc;
		Entry.Desc.DebugName    = {};
	}
	return true;
}

void FRDGBuilder::OnFrameSubmitted(TUniqueFunction<void(const FRHIFrameReceipt&)> Callback)
{
	if (!Active().bActive || !Callback)
	{
		FailFrame();
		return;
	}
	SubmissionCallbacks.push_back(std::move(Callback));
}

void FRDGBuilder::ResolveSubmission(const FRHIFrameReceipt& Receipt)
{
	auto& State = Active();
	State.bActive = false;
	State.Receipt = Receipt;
	auto Notify = [&Receipt](auto& Callback)
	{
		try
		{
			Callback(Receipt);
		}
		catch (...)
		{
			// One observer must never strand another producer's staging ring.
			MAHO_LOG_ERROR("Render.RDG", "submission observer threw (epoch={})", Receipt.Epoch);
		}
	};
	if (Receipt.Epoch)
	{
		for (auto& Callback : SubmissionCallbacks) Notify(Callback);
	}
	else
	{
		for (auto& Resource : State.Resources) Resource.TrackedState = Resource.InitialState;
		for (auto& Buffer : State.Buffers) Buffer.TrackedState = Buffer.InitialState;
		for (auto It = SubmissionCallbacks.rbegin(); It != SubmissionCallbacks.rend(); ++It)
		{
			Notify(*It);
		}
	}
	SubmissionCallbacks.clear();
}

void FRDGBuilder::EndFrame()
{
	FRDGSlotState& State = Slots[ActiveSlot];

#if MAHO_DO_CHECK
	// ── THE FRAME-END ASSERTION: the frame-order contract's runtime witness ────────────────────────
	//
	// The sequence is COMPLETE here (a feature contributes passes only during setup, and the present
	// pass is added before this call), so this is the one place the whole frame's roles are known. The
	// check is the SAME pure function the Sandbox grades (`IsFrameOrderLegal`), not a second copy of the
	// rules -- one contract, two witnesses.
	//
	// It runs in CHECK builds only (the frozen scope: "only under MAHO_DO_CHECK"), costs one linear pass
	// over 1-byte ids per frame, and NEVER aborts: it publishes the violation (sticky) and logs exactly
	// one line per session. The HARD gate lives in `Samples/Sandbox` (`B1_FrameOrderContractTests.h`),
	// whose failure count is the process exit code CI reads; a real-machine run must instead SAY SO once
	// and stay countable, so a third-party plugin that tagged its own pass with the wrong role cannot turn
	// a debug session into a crash loop.
	const std::span<const ERenderPassId> Sequence(State.PassIds.data(), State.PassIds.size());
	const FFrameOrderCheck              Check = CheckFrameOrder(Sequence);

	// The published copy is what `IRenderService::GetExecutedPassOrder` hands out. It is a COPY rather than
	// a reference into the ring because the same slot is reopened a few frames later, and because the
	// render service may be asked for it at any moment.
	LastCompletedPassOrder = State.PassIds;

	if (!Check.IsLegal())
	{
		++FrameOrderViolationCount;
		if (FirstFrameOrderViolation == EFrameOrderViolation::None)
		{
			FirstFrameOrderViolation = Check.Violation;
		}
		if (!bFrameOrderViolationLogged)
		{
			bFrameOrderViolationLogged = true;
			// The two offending entries are named with their ROLE AND their index, so the line identifies
			// the call site that mis-recorded (the frame-1 pass-order line printed by the renderer gives
			// the name at that index).
			const auto RoleAt = [&State](std::size_t Index) -> std::string_view
			{
				return (Index < State.Passes.size()) ? std::string_view(State.Passes[Index].PassName)
														: std::string_view("<out of range>");
			};
			MAHO_LOG_ERROR("Render.RDG",
				"frame-order contract violated in frame {}: {} (pass #{} '{}' contradicts pass #{} '{}'; "
				"passes={} violations={})",
				State.FrameNumber, ToString(Check.Violation), Check.Offender, RoleAt(Check.Offender),
				Check.Peer, RoleAt(Check.Peer), State.PassIds.size(), FrameOrderViolationCount);
		}
	}
#endif

	State.bActive        = false;
}

// ── Named persistent targets ─────────────────────────────────────────────────────────────

FRDGTextureHandle FRDGBuilder::ImportRenderTarget(std::string_view Name)
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("Render.RDG", "ImportRenderTarget('{}') outside an open frame", Name);
		return {};
	}

	// 1) A name this frame's snapshot already reserved. `bActive` means "already imported", which is
	//    idempotent: same handle, tracked state untouched.
	std::size_t BoundIndex = State.Resources.size();
	for (std::size_t Index = 0; Index < State.Resources.size(); ++Index)
	{
		FRDGSlotResource& Entry = State.Resources[Index];
		if (Entry.Type != ERDGResourceType::Named || Entry.Name != Name)
		{
			continue;
		}
		BoundIndex = Index;
		if (Entry.bActive)
		{
			return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Entry.Generation };
		}
		break;
	}

	// 2) Resolve the LIVE binding. The entry's eager binding is one frame old whenever a `Setup`-stage
	//    feature resized the target this frame, so the OWNER's resolver (when installed) is consulted
	//    first: it always answers the descriptor / texture the target has RIGHT NOW.
	FRDGNamedTarget Resolved{};
	bool            bFound = false;
	if (NamedTargetResolver != nullptr)
	{
		bFound = NamedTargetResolver(NamedTargetUserData, Name, Resolved);
	}
	if (!bFound && BoundIndex < State.Resources.size())
	{
		// Fall back to the reserved entry's own binding (the eager snapshot of `BeginFrame`).
		Resolved.Name    = State.Resources[BoundIndex].Name;
		Resolved.Texture = State.Resources[BoundIndex].RHIHandle;
		Resolved.Desc    = State.Resources[BoundIndex].Desc;
		bFound           = Resolved.Texture.IsValid();
	}

	if (!bFound || !Resolved.Texture.IsValid())
	{
		State.bSetupFailed = true;
		MAHO_LOG_ERROR("Render.RDG",
			"ImportRenderTarget('{}') failed: no render target of that name is registered", Name);
		return {};
	}

	// Even when a target is also imported externally, keep exactly one token.
	for (std::size_t Index = 0; Index < State.Resources.size(); ++Index)
	{
		const auto& Existing = State.Resources[Index];
		if (Existing.bActive && Existing.RHIHandle == Resolved.Texture)
		{
			if (!SameTextureDesc(Existing.Desc, Resolved.Desc)
				|| Existing.InitialState != ERHITextureState::Undefined)
			{
				State.bSetupFailed = true;
				return {};
			}
			return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Existing.Generation };
		}
	}

	// 3) A name the snapshot did not have (a target created DURING this frame, which is the whole point
	//    of the `Setup` stage) takes a FREE pool entry. Growth happened at `BeginFrame`, so running out
	//    here is an explicit refusal, never a silent rebinding onto somebody else's entry.
	if (BoundIndex >= State.Resources.size())
	{
		BoundIndex = AcquireEntry(State.Resources, *RHI, &IRHI::DestroyTexture);
		if (BoundIndex >= State.Resources.size())
		{
			State.bSetupFailed = true;
			State.bTexturePoolExhausted = true;
			MAHO_LOG_ERROR("Render.RDG", "named target pool exhausted ({} entries) — '{}' refused",
				State.Resources.size(), Name);
			return {};
		}
	}

	FRDGSlotResource& Resource = State.Resources[BoundIndex];
	Resource.Type              = ERDGResourceType::Named;
	Resource.Name.assign(Name.data(), Name.size());
	Resource.RHIHandle         = Resolved.Texture;
	Resource.Desc              = Resolved.Desc;
	Resource.Desc.DebugName    = {};
	Resource.bActive           = true;
	Resource.TrackedState      = ERHITextureState::Undefined;
	return FRDGTextureHandle{ static_cast<std::uint32_t>(BoundIndex), Resource.Generation };
}

FRDGTextureHandle FRDGBuilder::ImportExternalTexture(std::string_view Name,
	FRHITextureHandle Texture, const FRHITextureDesc& Desc, ERHITextureState InitialState)
{
	// `Name` only ever feeds the diagnostic lines below, and those compile out in a `Shipping` build
	// (`MAHO_WITH_LOGGING == 0`), so it is explicitly marked used to stay warning-free in all 5 cells.
	(void)Name;

	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("Render.RDG", "ImportExternalTexture('{}') outside an open frame", Name);
		return {};
	}
	if (!Texture.IsValid())
	{
		State.bSetupFailed = true;
		MAHO_LOG_ERROR("Render.RDG", "ImportExternalTexture('{}') got an invalid texture handle", Name);
		return {};
	}

	// 1) The SAME texture imported twice in one frame is the same graph resource. Returning a second
	//    handle would give the ledger two tokens for one image and the tracked state would fork.
	for (std::size_t Index = 0; Index < State.Resources.size(); ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.bActive && Resource.RHIHandle == Texture)
		{
			if (!SameTextureDesc(Resource.Desc, Desc) || Resource.InitialState != InitialState)
			{
				State.bSetupFailed = true;
				MAHO_LOG_ERROR("Render.RDG", "conflicting Texture import '{}'", Name);
				return {};
			}
			return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
		}
	}

	// External ownership ends only at the caller. An idle transient can yield its record here.
	const auto FreeIndex = AcquireEntry(State.Resources, *RHI, &IRHI::DestroyTexture);
	if (FreeIndex >= State.Resources.size())
	{
		State.bSetupFailed = true;
		State.bTexturePoolExhausted = true;
		MAHO_LOG_ERROR("Render.RDG", "external texture pool exhausted ({} entries) — '{}' refused",
			State.Resources.size(), Name);
		return {};
	}

	FRDGSlotResource& Resource = State.Resources[FreeIndex];
	Resource.Type              = ERDGResourceType::External;
	Resource.RHIHandle         = Texture;
	Resource.Desc              = Desc;
	Resource.Desc.DebugName    = {};
	// Unlike a named target (which the RDG re-derives from `Undefined` every frame), an external
	// texture arrives in a KNOWN layout — that is the whole point of asking the caller for it.
	Resource.InitialState = InitialState;
	Resource.TrackedState      = InitialState;
	Resource.bActive           = true;
	return FRDGTextureHandle{ static_cast<std::uint32_t>(FreeIndex), Resource.Generation };
}

FRHIExtent2D FRDGBuilder::GetTextureExtent(FRDGTextureHandle Handle) const noexcept
{
	const FRDGSlotResource* Resource = Active().Resolve(Handle);
	if (Resource == nullptr)
	{
		return FRHIExtent2D{};
	}
	return FRHIExtent2D{ Resource->Desc.Width, Resource->Desc.Height };
}

ERHIFormat FRDGBuilder::GetTextureFormat(FRDGTextureHandle Handle) const noexcept
{
	const FRDGSlotResource* Resource = Active().Resolve(Handle);
	return (Resource != nullptr) ? Resource->Desc.Format : ERHIFormat::Unknown;
}

// ── Externally owned buffers ──────────────────────────────────────────────────────────────

FRDGBufferHandle FRDGBuilder::ImportExternalBuffer(std::string_view Name,
	FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc, ERHIBufferState InitialState)
{
	// `Name` only ever feeds the diagnostic lines below, and those compile out in a `Shipping` build
	// (`MAHO_WITH_LOGGING == 0`), so it is explicitly marked used to stay warning-free in all 5 cells.
	(void)Name;

	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("Render.RDG", "ImportExternalBuffer('{}') outside an open frame", Name);
		return {};
	}
	if (!Buffer.IsValid())
	{
		State.bSetupFailed = true;
		MAHO_LOG_ERROR("Render.RDG", "ImportExternalBuffer('{}') got an invalid buffer handle", Name);
		return {};
	}

	// 1) The SAME buffer imported twice in one frame is the same graph resource: two handles would give
	//    the ledger two tokens for one buffer and the tracked state would fork.
	for (std::size_t Index = 0; Index < State.Buffers.size(); ++Index)
	{
		FRDGSlotBuffer& Entry = State.Buffers[Index];
		if (Entry.bActive && Entry.RHIHandle == Buffer)
		{
			if (!SameBufferDesc(Entry.Desc, Desc) || Entry.InitialState != InitialState)
			{
				State.bSetupFailed = true;
				MAHO_LOG_ERROR("Render.RDG", "conflicting Buffer import '{}'", Name);
				return {};
			}
			return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Entry.Generation };
		}
	}

	// External ownership ends only at the caller. An idle transient can yield its record here.
	const auto FreeIndex = AcquireEntry(State.Buffers, *RHI, &IRHI::DestroyBuffer);
	if (FreeIndex >= State.Buffers.size())
	{
		State.bSetupFailed = true;
		State.bBufferPoolExhausted = true;
		MAHO_LOG_ERROR("Render.RDG", "external buffer pool exhausted ({} entries) — '{}' refused",
			State.Buffers.size(), Name);
		return {};
	}

	FRDGSlotBuffer& Entry = State.Buffers[FreeIndex];
	Entry.Type            = ERDGResourceType::External;
	Entry.RHIHandle       = Buffer;
	Entry.Desc            = Desc;
	Entry.Desc.DebugName  = {};
	// Unlike a transient (which the pool re-derives from `Undefined`), an imported buffer arrives in
	// the state the caller knows about — that is the whole point of asking for `InitialState`.
	Entry.InitialState = InitialState;
	Entry.TrackedState    = InitialState;
	Entry.bActive         = true;
	return FRDGBufferHandle{ static_cast<std::uint32_t>(FreeIndex), Entry.Generation };
}

std::uint64_t FRDGBuilder::GetBufferSize(FRDGBufferHandle Handle) const noexcept
{
	const FRDGSlotBuffer* Buffer = Active().Resolve(Handle);
	return (Buffer != nullptr) ? Buffer->Desc.SizeBytes : 0;
}

// ── Transient pool ────────────────────────────────────────────────────────────────────────

bool FRDGBuilder::SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept
{
	return Lhs.Width == Rhs.Width && Lhs.Height == Rhs.Height && Lhs.MipLevels == Rhs.MipLevels
		&& Lhs.Depth == Rhs.Depth && Lhs.Dimension == Rhs.Dimension
		&& Lhs.Format == Rhs.Format && Lhs.Usage == Rhs.Usage;
}

bool FRDGBuilder::SameBufferDesc(const FRHIBufferDesc& Lhs, const FRHIBufferDesc& Rhs) noexcept
{
	// `DebugName` is a caller-owned diagnostic string and never part of the identity, exactly like the
	// texture descriptor above.
	return Lhs.SizeBytes == Rhs.SizeBytes && Lhs.Usage == Rhs.Usage && Lhs.Memory == Rhs.Memory;
}

FRDGTextureHandle FRDGBuilder::CreateTransientTexture(const FRHITextureDesc& Desc)
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("Render.RDG", "CreateTransientTexture outside an open frame");
		return {};
	}

	FRHITextureDesc CleanDesc = Desc;
	CleanDesc.DebugName       = {}; // never keep a caller-owned `string_view` alive past the call

	// 1) Exact descriptor match on an entry already allocated but unused this frame: ZERO vkCreateImage.
	//    This is the cross-frame reuse that keeps a steady-state frame allocation free.
	for (std::size_t Index = 0; Index < State.Resources.size(); ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.Type != ERDGResourceType::Transient || Resource.bActive
			|| !Resource.RHIHandle.IsValid())
		{
			continue;
		}
		if (!SameTextureDesc(Resource.Desc, CleanDesc))
		{
			continue;
		}
		Resource.bActive      = true;
		Resource.TrackedState = ERHITextureState::Undefined;
		++TransientReuses;
		return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
	}

	const auto Index = AcquireEntry(State.Resources, *RHI, &IRHI::DestroyTexture);
	if (Index >= State.Resources.size())
	{
		State.bSetupFailed = true;
		State.bTexturePoolExhausted = true;
		MAHO_LOG_ERROR("Render.RDG",
			"transient texture pool exhausted ({} entries) — declaration refused, capacity doubles next "
			"frame",
			State.Resources.size());
		return {};
	}

	FRDGSlotResource& Resource = State.Resources[Index];
	Resource.Type         = ERDGResourceType::Transient;
	Resource.RHIHandle    = RHI->CreateTexture(CleanDesc);
	Resource.Desc         = CleanDesc;
	Resource.Name.clear();
	Resource.TrackedState = ERHITextureState::Undefined;
	Resource.bActive      = Resource.RHIHandle.IsValid();
	if (!Resource.bActive)
	{
		State.bSetupFailed = true;
		return {};
	}
	++TransientCreates;
	return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
}

FRDGBufferHandle FRDGBuilder::CreateTransientBuffer(const FRHIBufferDesc& Desc)
{
	FRDGSlotState& State = Slots[ActiveSlot];
	if (RHI == nullptr || !State.bActive)
	{
		MAHO_LOG_ERROR("Render.RDG", "CreateTransientBuffer outside an open frame");
		return {};
	}
	if (Desc.SizeBytes == 0)
	{
		State.bSetupFailed = true;
		MAHO_LOG_ERROR("Render.RDG", "CreateTransientBuffer rejected a zero-sized descriptor");
		return {};
	}

	FRHIBufferDesc CleanDesc = Desc;
	CleanDesc.DebugName      = {}; // never keep a caller-owned `string_view` alive past the call

	// 1) Exact descriptor match on an entry already allocated but unused this frame: ZERO vkCreateBuffer.
	for (std::size_t Index = 0; Index < State.Buffers.size(); ++Index)
	{
		FRDGSlotBuffer& Buffer = State.Buffers[Index];
		if (Buffer.Type != ERDGResourceType::Transient || Buffer.bActive
			|| !Buffer.RHIHandle.IsValid())
		{
			continue;
		}
		if (!SameBufferDesc(Buffer.Desc, CleanDesc))
		{
			continue;
		}
		Buffer.bActive      = true;
		Buffer.TrackedState = ERHIBufferState::Undefined;
		++TransientBufferReuses;
		return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Buffer.Generation };
	}

	const auto Index = AcquireEntry(State.Buffers, *RHI, &IRHI::DestroyBuffer);
	if (Index >= State.Buffers.size())
	{
		State.bSetupFailed = true;
		State.bBufferPoolExhausted = true;
		MAHO_LOG_ERROR("Render.RDG",
			"transient buffer pool exhausted ({} entries) — declaration refused, capacity doubles next "
			"frame",
			State.Buffers.size());
		return {};
	}

	FRDGSlotBuffer& Buffer = State.Buffers[Index];
	Buffer.Type         = ERDGResourceType::Transient;
	Buffer.RHIHandle    = RHI->CreateBuffer(CleanDesc);
	Buffer.Desc         = CleanDesc;
	Buffer.TrackedState = ERHIBufferState::Undefined;
	Buffer.bActive      = Buffer.RHIHandle.IsValid();
	if (!Buffer.bActive)
	{
		State.bSetupFailed = true;
		return {};
	}
	++TransientBufferCreates;
	return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Buffer.Generation };
}

// ── Pass submission ───────────────────────────────────────────────────────────────────────

FTaskHandle FRDGBuilder::AddPass(std::string_view Name,
	TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn, ERenderPassId PassId)
{
	if (TaskSystem == nullptr || RHI == nullptr || Pool == nullptr)
	{
		MAHO_LOG_ERROR("Render.RDG", "AddPass('{}') outside an open frame", Name);
		return KInvalidTaskHandle;
	}

	FRDGSlotState& State = Slots[ActiveSlot];
	if (!State.bActive)
	{
		MAHO_LOG_ERROR("Render.RDG", "AddPass('{}') outside an open frame", Name);
		return KInvalidTaskHandle;
	}
	if (!SetupFn)
	{
		FailFrame();
		return KInvalidTaskHandle;
	}
	// The pass records must be CONTIGUOUS and STATIONARY for the whole frame: `PassCommandHandles` is
	// handed to the submit pass as a `ReadSpan` claim (an address INTERVAL) and every pass holds the
	// address of its own cell. Only BeginFrame can grow this array.
	if (State.PassCommandHandles.size() >= State.PassCommandHandles.capacity()
		|| State.PassCommandHandles.size() >= UINT32_MAX)
	{
		State.bSetupFailed = true;
		State.bPassArrayExhausted = true;
		MAHO_LOG_ERROR("Render.RDG",
			"pass record capacity exhausted ({} passes) — '{}' refused, capacity doubles next frame",
			State.PassCommandHandles.size(), Name);
		return KInvalidTaskHandle;
	}

	// A successful reservation covers every command list the RHI can address or
	// every cell of this graph, whichever is smaller. Never record a partial range.
	if (State.QueryCapacity && State.PassCommandHandles.size() >= State.QueryCapacity / 2u)
	{
		FailFrame();
		MAHO_LOG_ERROR("Render.RDG", "pass '{}' exceeds the command handle address space", Name);
		return KInvalidTaskHandle;
	}

	State.PassCommandHandles.emplace_back();
	State.PassTaskHandles.emplace_back(KInvalidTaskHandle);
	State.Passes.push_back({std::string(Name), State.TimingView});
#if MAHO_DO_CHECK
	// The frame-order contract's recording half: the ROLE goes into this ring slot's sequence, in exactly
	// the order the passes were added (which is the order they are submitted in). `Unknown` is recorded
	// too, on purpose -- "this pass is not part of the contract" is a statement the witness keeps, not a
	// hole it hides. Nothing below reads this value: it changes no pass, no binding and no ordering.
	State.PassIds.push_back(PassId);
#else
	// Shipping: the recording is compiled OUT -- no vector, no append. The parameter stays in the
	// signature so every present and future preset calls `AddPass` identically.
	(void)PassId;
#endif

	const std::uint32_t            PassIndex =
		static_cast<std::uint32_t>(State.PassCommandHandles.size() - 1);
	const std::size_t              Slot      = ActiveSlot;
	const std::uint64_t            Frame     = State.FrameNumber;
	const FRHIExtent2D             Extent    = State.Extent;
	const FTaskHandle              Admission = State.AdmissionHandle;
	FRDGSlotState*                 StatePtr  = &State;
	FRHICommandListHandle*         OutSlot   = &State.PassCommandHandles[PassIndex];
	IRHI*                          Rhi       = RHI;
	FWorkerPool*                   WorkerPool = Pool;

	// Pair addressing was checked against both slot capacities before adding this pass.
	const std::uint32_t QueryCapacity  = State.QueryCapacity;
	const bool          bTimestamped   = QueryCapacity != 0;
	const bool          bResetQueries  = bTimestamped && PassIndex == 0;
	const std::uint32_t StartQuery     = bTimestamped ? 2u * PassIndex : 0u;
	const std::uint32_t EndQuery       = StartQuery + 1u;

	const FTaskHandle Handle = TaskSystem->AddTask(Name,
		[StatePtr, OutSlot, Slot, Frame, Extent, Admission, Rhi, WorkerPool, bTimestamped,
			bResetQueries, StartQuery, EndQuery, QueryCapacity,
			Setup = std::move(SetupFn)](FTaskBuilder& TaskBuilder) mutable
		{
			// SERIAL setup phase (the submit thread): the pass declares its reads / writes, the barrier
			// list is derived from the current `TrackedState`, and the claims are registered on THIS
			// task's builder so the host ledger can order it.
			FPassSetup PassSetup(*StatePtr, TaskBuilder);
			FRDGExecuteFn Execute;
			try
			{
				Execute = Setup(PassSetup);
			}
			catch (...)
			{
				StatePtr->bSetupFailed = true;
			}

			// Slot admission first: the ring position's command pools must be reset before ANY pass
			// acquires a list from them.
			TaskBuilder.DependsOn(Admission);
			// The command handle this pass will publish, consumed by the present pass.
			auto PublishedHandle = TaskBuilder.Write(*OutSlot);
			if (!Execute)
			{
				StatePtr->bSetupFailed = true;
				return FTaskCallable{ []() {} };
			}

			FRDGPassBarrierList Barriers = PassSetup.TakeBarriers();
			FRDGPassBufferBarrierList BufferBarriers = PassSetup.TakeBufferBarriers();
			return FTaskCallable{
				[StatePtr, PublishedHandle, Slot, Frame, Extent, Rhi, WorkerPool,
					Barriers = std::move(Barriers), BufferBarriers = std::move(BufferBarriers),
					bTimestamped, bResetQueries, StartQuery, EndQuery, QueryCapacity,
					Execute = std::move(Execute)]() mutable
				{
					IRHICommandList* CommandList =
						Rhi->AcquireCommandList(Slot, WorkerPool->GetCurrentParallelSlot());
					if (CommandList == nullptr)
					{
						MAHO_LOG_ERROR("Render.RDG",
							"AcquireCommandList returned no list (slot={}, worker={})", Slot,
							WorkerPool->GetCurrentParallelSlot());
						return;
					}

					CommandList->Begin();
					if (!CommandList->IsRecordingValid()) return;

					// The slot's query pool is recycled HERE, at the head of the frame's FIRST command
					// list, and never on the host: `vkResetQueryPool` is a Vulkan 1.2 entry point that
					// needs `hostQueryReset`, so the Mobile (1.1) track can only reset from INSIDE the
					// command stream. Being first in submission order is also what guarantees the reset
					// executes before every timestamp this frame writes.
					if (bResetQueries)
					{
						CommandList->ResetTimestampQueries(0, QueryCapacity);
					}
					if (bTimestamped)
					{
						CommandList->WriteTimestamp(StartQuery, false);
					}

					// The EXACT barriers derived at setup time — this is the whole "features never write
					// TransitionTexture" contract, and it is race free because the list is read-only here.
					for (const FRDGImageBarrier& Barrier : Barriers.Items)
					{
						CommandList->TransitionTexture(Barrier.Texture, Barrier.OldState, Barrier.NewState);
					}
					// The buffer half of the same contract: an indirect-argument / SSBO dependency is
					// derived once during setup and replayed here, so a GPU-driven pass never records a
					// barrier of its own.
					for (const FRDGBufferBarrier& Barrier : BufferBarriers.Items)
					{
						CommandList->BufferBarrier(Barrier.Buffer, Barrier.OldState, Barrier.NewState);
					}

					FRDGPassContext Context{ *CommandList, Extent, Slot, Frame,
						&FRDGBuilder::ResolveTexture, StatePtr, &FRDGBuilder::ResolveBuffer };
					try
					{
						if (CommandList->IsRecordingValid()) Execute(Context);
					}
					catch (...)
					{
						CommandList->FailRecording();
					}

					// `bottomOfPipe`: the end timestamp is written once everything this pass recorded has
					// completed, so `end - start` is the pass's real GPU residency, not a CPU guess.
					if (bTimestamped)
					{
						CommandList->WriteTimestamp(EndQuery, true);
					}

					CommandList->End();
					if (CommandList->IsRecordingValid())
					{
						PublishedHandle.Get() = CommandList->GetHandle();
					}
				} };
		});

	if (!Handle.IsValid()) FailFrame();
	State.PassTaskHandles[PassIndex] = Handle;
	return Handle;
}

bool FRDGBuilder::GetLastCompletedPassOrder(std::vector<ERenderPassId>& OutOrder) const
{
#if MAHO_DO_CHECK
	// The published copy of the most recently closed frame. A plain copy under no lock: `EndFrame` and
	// this accessor both run on the frame thread (the render service copies it again under its own lock
	// before any other thread can ask), exactly like `GetPassName`.
	OutOrder = LastCompletedPassOrder;
	return !OutOrder.empty();
#else
	// Shipping: nothing is recorded, so there is nothing to report -- a REFUSAL, never an empty success
	// that a caller could mistake for "the frame recorded no pass".
	OutOrder.clear();
	return false;
#endif
}

bool FRDGBuilder::SetTimingView(IRDGBuilder& Graph, std::uint32_t View) noexcept
{
	if (&Graph != this || ActiveSlot >= FrameSlotCount || !Active().bActive) return false;
	Active().TimingView = View;
	return true;
}

bool FRDGBuilder::ReadTimingQueries(const FRDGSlotState& State, bool Retired, FRHITimestampSnapshot& Out) const
{
	const auto& Receipt = State.Receipt;
	if (!RHI || !Receipt.Epoch || !State.QueryCapacity) return false;
	auto* Service = GetRHITimestamps();
	if (!Service) return false;
	const bool Read = Retired ? Service->ReadRetiredTimestampSnapshot(RHI, Receipt, Out)
		: Service->ReadTimestampSnapshot(RHI, Receipt, Out);

	// The written prefix is dense in AddPass order. A truncated range must never yield
	// a plausible partial result. Availability is independent of each tick's numeric value.
	std::uint32_t Count{};
	return Read && Out.Receipt.DeviceGeneration == Receipt.DeviceGeneration &&
		Out.Receipt.Slot == Receipt.Slot && Out.Receipt.Epoch == Receipt.Epoch &&
		Out.ValidBits && Out.ValidBits <= 64u && Out.PeriodNs > 0 && std::isfinite(Out.PeriodNs) &&
		TimestampQueryCount(State.Passes.size(), Count) && Out.Capacity == State.QueryCapacity &&
		Count <= Out.Capacity && Out.Ticks.size() == Count && Out.Available.size() == Count;
}

bool FRDGBuilder::ReadGpuTimings(const FRHIFrameReceipt& Receipt, FRDGTimingSnapshot& Out) const
try
{
	const auto Requested = Receipt;
	Out = {};
	if (!Requested.Epoch || Requested.Slot >= FrameSlotCount) return false;
	const auto& State = Slots[Requested.Slot];
	if (State.Receipt.DeviceGeneration != Requested.DeviceGeneration || State.Receipt.Slot != Requested.Slot ||
		State.Receipt.Epoch != Requested.Epoch) return false;
	FRHITimestampSnapshot Queries;
	if (!ReadTimingQueries(State, false, Queries)) return false;
	Out.Passes = State.Passes;
	Out.FrameNumber = State.FrameNumber;
	Out.Queries = std::move(Queries);
	return true;
}
catch (...)
{
	Out = {};
	return false;
}

std::vector<FRDGPassGpuTiming> FRDGBuilder::RetiredGpuTimings(std::size_t Slot) const
try
{
	const auto& State = Slots[Slot];
	FRHITimestampSnapshot Queries;
	if (State.Passes.empty() || !ReadTimingQueries(State, true, Queries)) return {};

	std::vector<FRDGPassGpuTiming> Timings;
	Timings.reserve(State.Passes.size());
	for (std::size_t Pass = 0; Pass < State.Passes.size(); ++Pass)
	{
		const auto Begin = 2 * Pass;
		const auto End = Begin + 1;
		std::uint64_t Delta{};
		if (Queries.Available[Begin] && Queries.Available[End] &&
			TimestampDelta(Queries.Ticks[Begin], Queries.Ticks[End], Queries.ValidBits, Delta))
		{
			Timings.push_back({State.Passes[Pass].PassName,
				static_cast<double>(Delta) * Queries.PeriodNs / 1.0e6, State.FrameNumber});
		}
	}
	return Timings;
}
catch (...)
{
	// Profiler allocation or readback failures do not change slot admission.
	MAHO_LOG_WARN("Render.RDG", "GPU timing read failed for retired slot {}", Slot);
	return {};
}

// ── Render-internal accessors ─────────────────────────────────────────────────────────────

std::span<const FRHICommandListHandle> FRDGBuilder::GetPassCommandHandles() const noexcept
{
	// The storage itself, never a copy: the submit pass claims exactly these addresses, which is what
	// orders it after every pass that publishes into them.
	const FRDGSlotState& State = Active();
	return std::span<const FRHICommandListHandle>(State.PassCommandHandles.data(),
		State.PassCommandHandles.size());
}

std::uint32_t FRDGBuilder::GetPassCount() const noexcept
{
	return static_cast<std::uint32_t>(Active().PassCommandHandles.size());
}

std::string_view FRDGBuilder::GetPassName(std::uint32_t PassIndex) const noexcept
{
	const FRDGSlotState& State = Active();
	return (PassIndex < State.Passes.size()) ? std::string_view(State.Passes[PassIndex].PassName)
												: std::string_view{};
}

FTaskHandle FRDGBuilder::GetPassTaskHandle(std::uint32_t PassIndex) const noexcept
{
	const FRDGSlotState& State = Active();
	return (PassIndex < State.PassTaskHandles.size()) ? State.PassTaskHandles[PassIndex]
													  : KInvalidTaskHandle;
}

std::size_t FRDGBuilder::GetTransientTextureCount() const noexcept
{
	const FRDGSlotState& State       = Active();
	std::size_t          ActiveCount = 0;
	for (const FRDGSlotResource& Resource : State.Resources)
	{
		if (Resource.Type == ERDGResourceType::Transient && Resource.bActive)
		{
			++ActiveCount;
		}
	}
	return ActiveCount;
}

void FRDGBuilder::SetPresentSource(FRDGTextureHandle Handle) noexcept
{
	// Resolving here keeps the present pass from ever blitting a stale generation: a feature that names a
	// handle from a previous frame invalidates the batch.
	if (Active().Resolve(Handle) == nullptr)
	{
		FailFrame();
		return;
	}
	Active().PresentSource = Handle;
}

FRDGTextureHandle FRDGBuilder::GetPresentSource() const noexcept
{
	return Active().PresentSource;
}

FRHIExtent2D FRDGBuilder::GetSwapchainExtent() const noexcept
{
	return Active().Extent;
}

FRHITextureHandle FRDGBuilder::ResolveActiveTexture(FRDGTextureHandle Handle) const noexcept
{
	const FRDGSlotResource* Resource = Active().Resolve(Handle);
	return (Resource != nullptr) ? Resource->RHIHandle : FRHITextureHandle{};
}

FRHIBufferHandle FRDGBuilder::ResolveActiveBuffer(FRDGBufferHandle Handle) const noexcept
{
	const FRDGSlotBuffer* Buffer = Active().Resolve(Handle);
	return (Buffer != nullptr) ? Buffer->RHIHandle : FRHIBufferHandle{};
}

FRHITextureHandle FRDGBuilder::ResolveTexture(const void* UserData, FRDGTextureHandle Handle) noexcept
{
	const auto* State = static_cast<const FRDGSlotState*>(UserData);
	if (State == nullptr)
	{
		return {};
	}
	const FRDGSlotResource* Resource = State->Resolve(Handle);
	return (Resource != nullptr) ? Resource->RHIHandle : FRHITextureHandle{};
}

FRHIBufferHandle FRDGBuilder::ResolveBuffer(const void* UserData, FRDGBufferHandle Handle) noexcept
{
	const auto* State = static_cast<const FRDGSlotState*>(UserData);
	if (State == nullptr)
	{
		return {};
	}
	const FRDGSlotBuffer* Buffer = State->Resolve(Handle);
	return (Buffer != nullptr) ? Buffer->RHIHandle : FRHIBufferHandle{};
}

FRDGSlotState& FRDGBuilder::Active()
{
	return Slots[ActiveSlot];
}

const FRDGSlotState& FRDGBuilder::Active() const
{
	return Slots[ActiveSlot];
}

} // namespace Maho::Render
