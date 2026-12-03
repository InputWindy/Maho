/// @file
/// @brief Flat RDG implementation: serial setup -> derived barriers -> one host task per pass.
/// @note Every pass runs `ExecuteFn` on a worker with an EXCLUSIVELY owned command list, so the only
///       shared state touched during recording is the (read-only) snapshot of the barrier list and the
///       resolved `FRHITextureHandle` values — no locks, no state machine on the worker side.

#include "RDGBuilder.h"

#include <Core/Base/Fatal.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace Maho::Render
{

// ── Per-pass setup view ─────────────────────────────────────────────────────────────────────

void FRDGBuilder::FPassSetup::AddBarrier(FRDGSlotResource& Resource, ERHITextureState DesiredState)
{
	if (Resource.TrackedState == DesiredState)
	{
		// Already in the requested layout: NO barrier is emitted. This is what keeps an owner's clear
		// pass's ColorAttachment from being re-transitioned by every feature that draws into it.
		return;
	}

	if (Barriers.Count >= KMaxRDGBarriersPerPass)
	{
		MAHO_LOG_ERROR("Render.RDG", "pass declared more than {} image barriers", KMaxRDGBarriersPerPass);
		return;
	}

	FRDGImageBarrier& Barrier = Barriers.Items[Barriers.Count++];
	Barrier.Texture  = Resource.RHIHandle;
	Barrier.OldState = Resource.TrackedState;
	Barrier.NewState = DesiredState;

	// The state machine advances on the SERIAL setup thread only: execute bodies replay the list.
	Resource.TrackedState = DesiredState;
}

void FRDGBuilder::FPassSetup::ReadTexture(FRDGTextureHandle Handle, ERHITextureState DesiredState)
{
	FRDGSlotResource* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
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
	// ShaderRead`, `IndirectRead -> IndirectRead`). `StorageReadWrite` is the exception: two compute
	// passes reading/writing the same SSBO (or a `FillBuffer` followed by a storage pass) MUST get an
	// explicit UAV barrier even when the tracked state does not change, otherwise the second pass can
	// observe the first one's writes out of order.
	const bool bSameState = Resource.TrackedState == DesiredState;
	if (bSameState && DesiredState != ERHIBufferState::StorageReadWrite)
	{
		return;
	}

	if (BufferBarriers.Count >= KMaxRDGBufferBarriersPerPass)
	{
		MAHO_LOG_ERROR("Render.RDG", "pass declared more than {} buffer barriers",
			KMaxRDGBufferBarriersPerPass);
		return;
	}

	FRDGBufferBarrier& Barrier = BufferBarriers.Items[BufferBarriers.Count++];
	Barrier.Buffer   = Resource.RHIHandle;
	Barrier.OldState = Resource.TrackedState;
	Barrier.NewState = DesiredState;

	// The state machine advances on the SERIAL setup thread only: execute bodies replay the list.
	Resource.TrackedState = DesiredState;
}

void FRDGBuilder::FPassSetup::ReadBuffer(FRDGBufferHandle Handle, ERHIBufferState DesiredState)
{
	FRDGSlotBuffer* Resource = State.Resolve(Handle);
	if (Resource == nullptr)
	{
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
	FrameSlotCount = (FramesInFlight == 0) ? 1 : FramesInFlight;
	if (FrameSlotCount > KMaxRDGFrameSlots)
	{
		FrameSlotCount = KMaxRDGFrameSlots;
	}
	ActiveSlot = 0;

	// GPU timestamps: the RHI answers the per-slot query budget (0 when the device cannot write
	// timestamps at all), and one pass costs TWO queries (start + end).
	TimestampQueryCapacity = RHI->GetMaxTimestampQueriesPerSlot();
	TimestampPassCapacity  = TimestampQueryCapacity / 2u;
	bTimestampsEnabled     = TimestampQueryCapacity >= 2u
		&& RHI->GetTimestampPeriodNs() > 0.0
		&& TimestampPassCapacity > 0;
	if (TimestampPassCapacity > static_cast<std::uint32_t>(KMaxRDGPassesPerFrame))
	{
		TimestampPassCapacity = static_cast<std::uint32_t>(KMaxRDGPassesPerFrame);
	}
	return true;
}

void FRDGBuilder::Shutdown()
{
	// The named persistent targets are OWNED by the render service and released by it; only the
	// transient pool belongs to this builder. Externally imported textures are owned by whoever imported
	// them, so nothing in that region is destroyed here.
	if (RHI != nullptr)
	{
		for (FRDGSlotState& State : Slots)
		{
			for (std::size_t Index = 0; Index < KMaxRDGTexturesPerSlot; ++Index)
			{
				FRDGSlotResource& Resource = State.Resources[Index];
				const bool bIsTransient = Index >= KMaxRDGNamedTexturesPerSlot
					&& Index < KMaxRDGExternalTextureBase;
				if (bIsTransient && Resource.RHIHandle.IsValid())
				{
					RHI->DestroyTexture(Resource.RHIHandle);
				}
				Resource = FRDGSlotResource{};
			}
			// The transient BUFFER pool is the buffer analogue: an imported buffer is only ever a
			// binding, so it must never be destroyed here. Use the index range (`0 .. KMaxRDGExternalBufferBase-1`)
			// rather than `bExternal`, because `BeginFrame` clears `bExternal` on every slot while an external
			// slot's `RHIHandle` may still be populated from an earlier frame.
			for (std::size_t Index = 0; Index < KMaxRDGBuffersPerSlot; ++Index)
			{
				FRDGSlotBuffer& Buffer = State.Buffers[Index];
				const bool bIsTransient = Index < KMaxRDGExternalBufferBase;
				if (bIsTransient && Buffer.RHIHandle.IsValid())
				{
					RHI->DestroyBuffer(Buffer.RHIHandle);
				}
				Buffer = FRDGSlotBuffer{};
			}
			State = FRDGSlotState{};
		}
	}
	else
	{
		for (FRDGSlotState& State : Slots)
		{
			State = FRDGSlotState{};
		}
	}

	RHI            = nullptr;
	Pool           = nullptr;
	TaskSystem     = nullptr;
	NamedTargetUserData = nullptr;
	NamedTargetResolver = nullptr;
	FrameSlotCount = 0;
	ActiveSlot     = 0;
	TimestampQueryCapacity = 0;
	TimestampPassCapacity  = 0;
	bTimestampsEnabled     = false;
}

// ── Frame opening / closing ───────────────────────────────────────────────────────────────

void FRDGBuilder::BeginFrame(FTaskSystem& System, std::size_t Slot, const FRDGFrameDesc& FrameDesc,
	FTaskHandle AdmissionHandle, std::uint64_t FrameNumber)
{
	TaskSystem = &System;
	ActiveSlot = (Slot < FrameSlotCount) ? Slot : 0;
	NamedTargetUserData = FrameDesc.NamedTargetUserData;
	NamedTargetResolver = FrameDesc.ResolveNamedTarget;

	FRDGSlotState& State = Slots[ActiveSlot];

	// Snapshot the OUTGOING round's pass list BEFORE this frame resets it: the GPU-timing readback of
	// this frame runs on a worker (gated only by the slot's admission task) and must never observe the
	// setup thread rewriting `PassNames`. Copying here — serial, before any task exists — makes the two
	// buffers disjoint by construction, with no lock in the recording path.
	State.LastPassCount = State.PassCount;
	if (State.LastPassCount > static_cast<std::uint32_t>(KMaxRDGPassesPerFrame))
	{
		State.LastPassCount = static_cast<std::uint32_t>(KMaxRDGPassesPerFrame);
	}
	for (std::uint32_t Index = 0; Index < State.LastPassCount; ++Index)
	{
		State.LastPassNames[Index] = State.PassNames[Index];
	}

	State.Extent          = FrameDesc.SwapchainExtent;
	State.FrameNumber     = FrameNumber;
	State.AdmissionHandle = AdmissionHandle;
	State.PassCount       = 0;
	State.bActive         = true;
	State.PresentSource   = FRDGTextureHandle{};
	State.PassCommandHandles.fill(FRHICommandListHandle{});
	State.PassTaskHandles.fill(FTaskHandle{});

	// Generation bump for EVERY resource: a handle captured by a previous frame can never resolve to
	// the texture that now occupies the same slot.
	for (FRDGSlotResource& Resource : State.Resources)
	{
		++Resource.Generation;
		if (Resource.Generation == 0)
		{
			Resource.Generation = 1;
		}
		Resource.TrackedState = ERHITextureState::Undefined;
		Resource.bActive      = false;
		Resource.bPersistent  = false;
	}

	// Same for the buffer ledger. A transient slot KEEPS its `RHIHandle` (that is what makes the
	// descriptor match in `CreateTransientBuffer` a zero-allocation reuse); an imported slot keeps only
	// its descriptor and is re-bound by the next `ImportExternalBuffer`.
	for (std::size_t Index = 0; Index < KMaxRDGBuffersPerSlot; ++Index)
	{
		FRDGSlotBuffer& Buffer = State.Buffers[Index];
		++Buffer.Generation;
		if (Buffer.Generation == 0)
		{
			Buffer.Generation = 1;
		}
		Buffer.TrackedState = ERHIBufferState::Undefined;
		Buffer.bActive      = false;
		Buffer.bExternal    = (Index >= KMaxRDGExternalBufferBase);
		if (Buffer.bExternal)
		{
			Buffer.RHIHandle = {};
		}
	}
	State.TransientBufferCount = 0;
	State.ExternalBufferCount  = 0;

	// Named persistent targets: the descriptor arrives from the owner (a project-side feature). They are
	// bound LAZILY by `ImportRenderTarget`, so a target nobody imports costs zero bookkeeping this frame.
	State.NamedTargetCount = 0;
	for (FRDGNamedTarget& Target : State.NamedTargets)
	{
		Target = FRDGNamedTarget{};
	}

	const std::size_t NamedCount = (FrameDesc.NamedTargets.size() > KMaxRDGNamedTexturesPerSlot)
		? KMaxRDGNamedTexturesPerSlot
		: FrameDesc.NamedTargets.size();
	for (std::size_t Index = 0; Index < NamedCount; ++Index)
	{
		State.NamedTargets[Index].Name    = FrameDesc.NamedTargets[Index].Name;
		State.NamedTargets[Index].Texture = FrameDesc.NamedTargets[Index].Texture;
		State.NamedTargets[Index].Desc    = FrameDesc.NamedTargets[Index].Desc;
		State.NamedTargets[Index].Desc.DebugName = {};
	}
	State.NamedTargetCount = static_cast<std::uint32_t>(NamedCount);
	State.ExternalCount    = 0;
	State.ResourceCount    = static_cast<std::uint32_t>(NamedCount);
}

void FRDGBuilder::EndFrame()
{
	FRDGSlotState& State = Slots[ActiveSlot];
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

	// 1) Already imported THIS frame: idempotent, same handle, tracked state untouched.
	std::size_t BoundIndex = KMaxRDGNamedTexturesPerSlot;
	for (std::uint32_t Index = 0; Index < State.NamedTargetCount; ++Index)
	{
		if (State.NamedTargets[Index].Name == Name)
		{
			BoundIndex = Index;
			if (State.Resources[Index].bActive)
			{
				return FRDGTextureHandle{ static_cast<std::uint32_t>(Index),
					State.Resources[Index].Generation };
			}
			break;
		}
	}

	// 2) Resolve the LIVE binding. The eager snapshot taken by `BeginFrame` is one frame old whenever a
	//    `Setup`-stage feature resized a target this frame, so the OWNER's resolver (when installed) is
	//    consulted first: it always answers the descriptor / texture the target has RIGHT NOW.
	FRDGNamedTarget Resolved{};
	bool            bFound = false;
	if (NamedTargetResolver != nullptr)
	{
		bFound = NamedTargetResolver(NamedTargetUserData, Name, Resolved);
	}
	if (!bFound && BoundIndex < KMaxRDGNamedTexturesPerSlot)
	{
		Resolved = State.NamedTargets[BoundIndex];
		bFound   = Resolved.Texture.IsValid();
	}

	if (!bFound || !Resolved.Texture.IsValid())
	{
		MAHO_LOG_ERROR("Render.RDG",
			"ImportRenderTarget('{}') failed: no render target of that name is registered", Name);
		return {};
	}

	// 3) Bind it at the name's index (or append a new one), then hand back this frame's handle.
	std::size_t Index = BoundIndex;
	if (Index >= KMaxRDGNamedTexturesPerSlot)
	{
		if (State.NamedTargetCount >= KMaxRDGNamedTexturesPerSlot)
		{
			MAHO_LOG_ERROR("Render.RDG", "named target budget exhausted ({}) — '{}' dropped",
				KMaxRDGNamedTexturesPerSlot, Name);
			return {};
		}
		Index = State.NamedTargetCount++;
		State.NamedTargets[Index] = Resolved;
		State.NamedTargets[Index].Desc.DebugName = {};
		State.ResourceCount       = static_cast<std::uint32_t>(State.NamedTargetCount);
	}
	else
	{
		State.NamedTargets[Index] = Resolved;
		State.NamedTargets[Index].Desc.DebugName = {};
	}

	FRDGSlotResource& Resource = State.Resources[Index];
	Resource.RHIHandle    = Resolved.Texture;
	Resource.Desc         = Resolved.Desc;
	Resource.Desc.DebugName = {};
	Resource.bPersistent  = true;
	Resource.bActive      = true;
	Resource.TrackedState = ERHITextureState::Undefined;
	return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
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
		MAHO_LOG_ERROR("Render.RDG", "ImportExternalTexture('{}') got an invalid texture handle", Name);
		return {};
	}

	// 1) The SAME texture imported twice in one frame is the same graph resource. Returning a second
	//    handle would give the ledger two tokens for one image and the tracked state would fork.
	for (std::size_t Index = KMaxRDGExternalTextureBase; Index < KMaxRDGTexturesPerSlot; ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.bActive && Resource.RHIHandle == Texture)
		{
			return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
		}
	}

	// 2) One unused slot of the external region. Nothing is ever destroyed here: the texture's lifetime
	//    belongs to the caller, so a slot only holds a binding for the duration of this frame.
	for (std::size_t Index = KMaxRDGExternalTextureBase; Index < KMaxRDGTexturesPerSlot; ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.bActive)
		{
			continue;
		}

		Resource.RHIHandle = Texture;
		Resource.Desc      = Desc;
		Resource.Desc.DebugName = {};
		// Unlike a named target (which the RDG re-derives from `Undefined` every frame), an external
		// texture arrives in a KNOWN layout — that is the whole point of asking the caller for it.
		Resource.TrackedState = InitialState;
		Resource.bPersistent  = true; // never recycled as a transient
		Resource.bActive      = true;
		++Resource.Generation;
		if (Resource.Generation == 0)
		{
			Resource.Generation = 1;
		}
		++State.ExternalCount;
		return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
	}

	MAHO_LOG_ERROR("Render.RDG", "external texture budget exhausted ({} per slot) — '{}' dropped",
		KMaxRDGExternalTexturesPerSlot, Name);
	return {};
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
		MAHO_LOG_ERROR("Render.RDG", "ImportExternalBuffer('{}') got an invalid buffer handle", Name);
		return {};
	}

	// 1) The SAME buffer imported twice in one frame is the same graph resource: two handles would give
	//    the ledger two tokens for one buffer and the tracked state would fork.
	for (std::size_t Index = KMaxRDGExternalBufferBase; Index < KMaxRDGBuffersPerSlot; ++Index)
	{
		FRDGSlotBuffer& Entry = State.Buffers[Index];
		if (Entry.bActive && Entry.RHIHandle == Buffer)
		{
			return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Entry.Generation };
		}
	}

	// 2) One unused slot of the external region. Nothing is ever destroyed here: the buffer's lifetime
	//    belongs to the caller, so a slot only holds a binding for the duration of this frame.
	for (std::size_t Index = KMaxRDGExternalBufferBase; Index < KMaxRDGBuffersPerSlot; ++Index)
	{
		FRDGSlotBuffer& Entry = State.Buffers[Index];
		if (Entry.bActive)
		{
			continue;
		}

		Entry.RHIHandle       = Buffer;
		Entry.Desc            = Desc;
		Entry.Desc.DebugName  = {};
		// Unlike a transient (which the pool re-derives from `Undefined`), an imported buffer arrives in
		// the state the caller knows about — that is the whole point of asking for `InitialState`.
		Entry.TrackedState    = InitialState;
		Entry.bExternal       = true;
		Entry.bActive         = true;
		++Entry.Generation;
		if (Entry.Generation == 0)
		{
			Entry.Generation = 1;
		}
		++State.ExternalBufferCount;
		return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Entry.Generation };
	}

	MAHO_LOG_ERROR("Render.RDG", "external buffer budget exhausted ({} per slot) — '{}' dropped",
		KMaxRDGExternalBuffersPerSlot, Name);
	return {};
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

	// 1) Exact descriptor match on a slot already allocated but unused this frame: ZERO vkCreateImage.
	for (std::size_t Index = KMaxRDGNamedTexturesPerSlot; Index < KMaxRDGExternalTextureBase; ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.bActive || !Resource.RHIHandle.IsValid())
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

	// 2) Free slot: create (an older texture with a different descriptor goes through the RHI's
	//    two-cycle deferred destroy, so releasing it here can never free memory a frame in flight uses).
	for (std::size_t Index = KMaxRDGNamedTexturesPerSlot; Index < KMaxRDGExternalTextureBase; ++Index)
	{
		FRDGSlotResource& Resource = State.Resources[Index];
		if (Resource.bActive || Resource.bPersistent)
		{
			continue;
		}
		if (Resource.RHIHandle.IsValid())
		{
			RHI->DestroyTexture(Resource.RHIHandle);
			Resource.RHIHandle = {};
		}

		Resource.RHIHandle    = RHI->CreateTexture(CleanDesc);
		Resource.Desc         = CleanDesc;
		Resource.TrackedState = ERHITextureState::Undefined;
		Resource.bActive      = Resource.RHIHandle.IsValid();
		++Resource.Generation;
		if (Resource.Generation == 0)
		{
			Resource.Generation = 1;
		}
		if (!Resource.bActive)
		{
			return {};
		}
		++TransientCreates;
		return FRDGTextureHandle{ static_cast<std::uint32_t>(Index), Resource.Generation };
	}

	MAHO_LOG_ERROR("Render.RDG", "transient texture budget exhausted ({} per slot)",
		KMaxRDGTransientTexturesPerSlot);
	return {};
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
		MAHO_LOG_ERROR("Render.RDG", "CreateTransientBuffer rejected a zero-sized descriptor");
		return {};
	}

	FRHIBufferDesc CleanDesc = Desc;
	CleanDesc.DebugName      = {}; // never keep a caller-owned `string_view` alive past the call

	// 1) Exact descriptor match on a slot already allocated but unused this frame: ZERO vkCreateBuffer.
	for (std::size_t Index = 0; Index < KMaxRDGExternalBufferBase; ++Index)
	{
		FRDGSlotBuffer& Buffer = State.Buffers[Index];
		if (Buffer.bActive || Buffer.bExternal || !Buffer.RHIHandle.IsValid())
		{
			continue;
		}
		if (!SameBufferDesc(Buffer.Desc, CleanDesc))
		{
			continue;
		}
		Buffer.bActive      = true;
		Buffer.TrackedState = ERHIBufferState::Undefined;
		++State.TransientBufferCount;
		++TransientBufferReuses;
		return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Buffer.Generation };
	}

	// 2) Free slot: create (an older buffer with a different descriptor goes through the RHI's
	//    two-cycle deferred destroy, so releasing it here can never free memory a frame in flight uses).
	for (std::size_t Index = 0; Index < KMaxRDGExternalBufferBase; ++Index)
	{
		FRDGSlotBuffer& Buffer = State.Buffers[Index];
		if (Buffer.bActive || Buffer.bExternal)
		{
			continue;
		}
		if (Buffer.RHIHandle.IsValid())
		{
			RHI->DestroyBuffer(Buffer.RHIHandle);
			Buffer.RHIHandle = {};
		}

		Buffer.RHIHandle    = RHI->CreateBuffer(CleanDesc);
		Buffer.Desc         = CleanDesc;
		Buffer.TrackedState = ERHIBufferState::Undefined;
		Buffer.bActive      = Buffer.RHIHandle.IsValid();
		++Buffer.Generation;
		if (Buffer.Generation == 0)
		{
			Buffer.Generation = 1;
		}
		if (!Buffer.bActive)
		{
			return {};
		}
		++State.TransientBufferCount;
		++TransientBufferCreates;
		return FRDGBufferHandle{ static_cast<std::uint32_t>(Index), Buffer.Generation };
	}

	MAHO_LOG_ERROR("Render.RDG", "transient buffer budget exhausted ({} per slot)",
		KMaxRDGTransientBuffersPerSlot);
	return {};
}

// ── Pass submission ───────────────────────────────────────────────────────────────────────

FTaskHandle FRDGBuilder::AddPass(std::string_view Name,
	TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn)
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
	if (State.PassCount >= KMaxRDGPassesPerFrame)
	{
		MAHO_LOG_ERROR("Render.RDG", "pass budget exhausted ({}) — '{}' dropped", KMaxRDGPassesPerFrame,
			Name);
		return KInvalidTaskHandle;
	}

	const std::uint32_t            PassIndex = State.PassCount++;
	// Observable only (never an input to the order): lets the renderer print the frame's pass order.
	State.PassNames[PassIndex].assign(Name);
	const std::size_t              Slot      = ActiveSlot;
	const std::uint64_t            Frame     = State.FrameNumber;
	const FRHIExtent2D             Extent    = State.Extent;
	const FTaskHandle              Admission = State.AdmissionHandle;
	FRDGSlotState*                 StatePtr  = &State;
	FRHICommandListHandle*         OutSlot   = &State.PassCommandHandles[PassIndex];
	IRHI*                          Rhi       = RHI;
	FWorkerPool*                   WorkerPool = Pool;

	// One query PAIR per pass: `2 * PassIndex` is the start, `2 * PassIndex + 1` the end. Passes past the
	// budget simply record no timestamps (their ticks read back as 0 and are skipped).
	const bool          bTimestamped   = bTimestampsEnabled && PassIndex < TimestampPassCapacity;
	const bool          bResetQueries  = bTimestamped && PassIndex == 0;
	const std::uint32_t StartQuery     = 2u * PassIndex;
	const std::uint32_t EndQuery       = 2u * PassIndex + 1u;
	const std::uint32_t QueryCapacity  = TimestampQueryCapacity;

	const FTaskHandle Handle = TaskSystem->AddTask(Name,
		[StatePtr, OutSlot, Slot, Frame, Extent, Admission, Rhi, WorkerPool, bTimestamped,
			bResetQueries, StartQuery, EndQuery, QueryCapacity,
			Setup = std::move(SetupFn)](FTaskBuilder& TaskBuilder) mutable
		{
			// SERIAL setup phase (the submit thread): the pass declares its reads / writes, the barrier
			// list is derived from the current `TrackedState`, and the claims are registered on THIS
			// task's builder so the host ledger can order it.
			FPassSetup PassSetup(*StatePtr, TaskBuilder);
			FRDGExecuteFn Execute = Setup(PassSetup);
			if (!Execute)
			{
				return FTaskCallable{ []() {} };
			}

			// Slot admission first: the ring position's command pools must be reset before ANY pass
			// acquires a list from them.
			TaskBuilder.DependsOn(Admission);
			// The command handle this pass will publish, consumed by the present pass.
			auto PublishedHandle = TaskBuilder.Write(*OutSlot);

			const FRDGPassBarrierList Barriers = PassSetup.GetBarriers();
			const FRDGPassBufferBarrierList BufferBarriers = PassSetup.GetBufferBarriers();
			return FTaskCallable{
				[StatePtr, OutSlot, PublishedHandle, Slot, Frame, Extent, Rhi, WorkerPool, Barriers,
					BufferBarriers,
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
					for (std::uint32_t Index = 0; Index < Barriers.Count; ++Index)
					{
						const FRDGImageBarrier& Barrier = Barriers.Items[Index];
						CommandList->TransitionTexture(Barrier.Texture, Barrier.OldState, Barrier.NewState);
					}
					// The buffer half of the same contract: an indirect-argument / SSBO dependency is
					// derived once during setup and replayed here, so a GPU-driven pass never records a
					// barrier of its own.
					for (std::uint32_t Index = 0; Index < BufferBarriers.Count; ++Index)
					{
						const FRDGBufferBarrier& Barrier = BufferBarriers.Items[Index];
						CommandList->BufferBarrier(Barrier.Buffer, Barrier.OldState, Barrier.NewState);
					}

					FRDGPassContext Context{ *CommandList, Extent, Slot, Frame,
						&FRDGBuilder::ResolveTexture, StatePtr, &FRDGBuilder::ResolveBuffer };
					Execute(Context);

					// `bottomOfPipe`: the end timestamp is written once everything this pass recorded has
					// completed, so `end - start` is the pass's real GPU residency, not a CPU guess.
					if (bTimestamped)
					{
						CommandList->WriteTimestamp(EndQuery, true);
					}

					CommandList->End();
					PublishedHandle.Get() = CommandList->GetHandle();
				} };
		});

	State.PassTaskHandles[PassIndex] = Handle;
	return Handle;
}

bool FRDGBuilder::CollectGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings)
{
	OutTimings.clear();
	if (!bTimestampsEnabled || RHI == nullptr || TimestampQueryCapacity == 0)
	{
		return false;
	}

	const FRDGSlotState& State = Active();
	if (State.LastPassCount == 0)
	{
		return false;
	}

	// A pure CPU copy: `BeginFrameSlot(Slot)` already waited this slot's fence and snapshotted the whole
	// pool, so nothing here touches the GPU or blocks on it.
	std::vector<std::uint64_t> Ticks(TimestampQueryCapacity, 0);
	const std::uint32_t        ReadCount = RHI->ReadFrameTimestamps(ActiveSlot,
		std::span<std::uint64_t>(Ticks));
	if (ReadCount == 0)
	{
		return false;
	}

	const double PeriodNs = RHI->GetTimestampPeriodNs();
	if (!(PeriodNs > 0.0))
	{
		return false;
	}

	const std::uint32_t TimedPasses = (std::min)(State.LastPassCount, TimestampPassCapacity);
	for (std::uint32_t PassIndex = 0; PassIndex < TimedPasses; ++PassIndex)
	{
		const std::uint32_t StartQuery = 2u * PassIndex;
		const std::uint32_t EndQuery   = 2u * PassIndex + 1u;
		if (EndQuery >= ReadCount)
		{
			break;
		}

		const std::uint64_t StartTicks = Ticks[StartQuery];
		const std::uint64_t EndTicks   = Ticks[EndQuery];
		// 0 == "this query was reset but never written" (the pass list was shorter than the budget, or
		// the first round of a slot whose pool had not been used yet). Skipping it instead of publishing
		// an absurd duration is what keeps the reported numbers honest.
		if (StartTicks == 0 || EndTicks <= StartTicks)
		{
			continue;
		}

		FRDGPassGpuTiming Timing{};
		Timing.PassName   = State.LastPassNames[PassIndex];
		Timing.DurationMs = static_cast<double>(EndTicks - StartTicks) * PeriodNs / 1.0e6;
		OutTimings.push_back(std::move(Timing));
	}

	return !OutTimings.empty();
}

// ── Render-internal accessors ─────────────────────────────────────────────────────────────

std::span<const FRHICommandListHandle> FRDGBuilder::GetPassCommandHandles() const noexcept
{
	const FRDGSlotState& State = Active();
	const std::size_t    Count = (State.PassCount < KMaxRDGPassesPerFrame) ? State.PassCount
																		  : KMaxRDGPassesPerFrame;
	return std::span<const FRHICommandListHandle>(State.PassCommandHandles.data(), Count);
}

std::uint32_t FRDGBuilder::GetPassCount() const noexcept
{
	return Active().PassCount;
}

std::string_view FRDGBuilder::GetPassName(std::uint32_t PassIndex) const noexcept
{
	const FRDGSlotState& State = Active();
	return (PassIndex < State.PassCount) ? std::string_view(State.PassNames[PassIndex]) : std::string_view{};
}

FTaskHandle FRDGBuilder::GetPassTaskHandle(std::uint32_t PassIndex) const noexcept
{
	const FRDGSlotState& State = Active();
	return (PassIndex < State.PassCount) ? State.PassTaskHandles[PassIndex] : KInvalidTaskHandle;
}

std::size_t FRDGBuilder::GetTransientTextureCount() const noexcept
{
	const FRDGSlotState& State       = Active();
	std::size_t          ActiveCount = 0;
	for (std::size_t Index = KMaxRDGNamedTexturesPerSlot; Index < KMaxRDGExternalTextureBase; ++Index)
	{
		if (State.Resources[Index].bActive)
		{
			++ActiveCount;
		}
	}
	return ActiveCount;
}

void FRDGBuilder::SetPresentSource(FRDGTextureHandle Handle) noexcept
{
	// Resolving here keeps the present pass from ever blitting a stale generation: a feature that names a
	// handle from a previous frame is silently ignored instead of presenting garbage.
	if (Active().Resolve(Handle) == nullptr)
	{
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