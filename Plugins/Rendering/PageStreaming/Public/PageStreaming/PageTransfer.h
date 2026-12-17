/// RDG copies between bounded, mapped lanes and producer-owned destinations.
/// See docs/ue_distill/RenderSubmission.md and RenderResidency.md. Single host
/// owner, graphics queue only. A feedback lane need not have an upload peer.
#pragma once

#include <Render/IRender.h>

#include <algorithm>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace Maho::PageStreaming
{
struct FTransferTicket
{
	std::uint32_t Index{};
	std::uint64_t Generation{};
	std::shared_ptr<const void> Owner;
	[[nodiscard]] bool operator==(const FTransferTicket&) const noexcept = default;
};

/// Track the last submitted user separately from the initial upload. Consumers
/// of multiple snapshots extend this before releasing the physical allocation.
struct FSlotUse
{
	std::uint64_t DeviceGeneration{}, LastEpoch{};

	[[nodiscard]] bool Extend(const FRHIFrameReceipt& Receipt) noexcept
	{
		if (!Receipt.Epoch || !Receipt.DeviceGeneration ||
			(DeviceGeneration && Receipt.DeviceGeneration != DeviceGeneration)) return false;
		DeviceGeneration = Receipt.DeviceGeneration;
		LastEpoch = (std::max)(LastEpoch, Receipt.Epoch);
		return true;
	}
	[[nodiscard]] bool Complete(std::uint64_t Device, std::uint64_t Completed) const noexcept
	{
		return LastEpoch && DeviceGeneration == Device && Completed >= LastEpoch;
	}
};

/// Exactly one of Buffer and Texture must be valid. Images are tightly packed
/// 32-bit texels or words, one explicit rectangle in a 2D mip. External handles
/// come from the owner's graph, so all earlier/later consumers share its state.
struct FPageTarget
{
	FRDGBufferHandle Buffer;
	std::uint64_t Offset{};
	FRDGTextureHandle Texture;
	FRHITextureCopyRegion Region;
};

enum class ETransfer : std::uint8_t { Upload, Readback };

struct FTransferBudget
{
	std::uint32_t Lanes{}, CopiesPerLane{};
	std::uint64_t BytesPerLane{};
};

class FPageTransferRing final
{
	enum class EState : std::uint8_t { Free, Open, Recorded, Submitted };
	struct FCopy
	{
		FPageTarget Target;
		std::uint64_t Position{}, Bytes{};
	};
	struct FLane
	{
		FRHIBufferHandle Buffer;
		std::vector<FCopy> Copies;
		std::uint64_t Generation{}, Bytes{}, PriorEpoch{};
		std::size_t FrameSlot{};
		EState State{};
		FSlotUse Submitted;
	};

public:
	FPageTransferRing() = default;
	FPageTransferRing(const FPageTransferRing&) = delete;
	FPageTransferRing& operator=(const FPageTransferRing&) = delete;

	/// Explicit lifetime. Close before device destruction, after retiring or
	/// explicitly discarding all tickets. This object never waits on the GPU.
	[[nodiscard]] bool Initialize(IRHI& Device, ETransfer Mode, FTransferBudget Limits)
	{
		if (Rhi || !Device.IsInitialized() || !Device.GetDeviceGeneration() || !Limits.Lanes ||
			!Limits.CopiesPerLane || !Limits.BytesPerLane || Limits.BytesPerLane % 4 ||
			Limits.BytesPerLane > UINT64_MAX/Limits.Lanes ||
			(Mode != ETransfer::Upload && Mode != ETransfer::Readback)) return false;
		Budget = Limits;
		Direction = Mode;
		Rhi = &Device;
		DeviceGeneration = Device.GetDeviceGeneration();
		const bool Up = Mode == ETransfer::Upload;
		Desc = { Limits.BytesPerLane, Up ? ERHIBufferUsage::TransferSrc : ERHIBufferUsage::TransferDst,
			Up ? ERHIMemoryUsage::CpuToGpu : ERHIMemoryUsage::GpuToCpu, Up ? "Pages.Upload" : "Pages.Readback" };
		try
		{
			Lanes.resize(Limits.Lanes);
			for (auto& Lane : Lanes)
			{
				Lane.Copies.reserve(Limits.CopiesPerLane);
				Lane.Buffer = Rhi->CreateBuffer(Desc);
				if (!Lane.Buffer.IsValid())
				{
					(void)Close();
					return false;
				}
			}
		}
		catch (...)
		{
			(void)Close();
			return false;
		}
		return true;
	}

	/// Discard unread results only at teardown. The caller must already have
	/// joined every recording/submit task, also on a rejected frame.
	[[nodiscard]] bool Close()
	{
		if (!Rhi) return true;
		if (Current())
		{
			for (const auto& Lane : Lanes)
			{
				if (Lane.State == EState::Recorded ||
					(Lane.State == EState::Submitted && !Complete(Lane))) return false;
			}
			for (const auto& Lane : Lanes)
				if (Lane.Buffer.IsValid()) Rhi->DestroyBuffer(Lane.Buffer);
		}
		Lanes.clear();
		Rhi = nullptr;
		Cursor = 0;
		return true;
	}

	/// No previously submitted or unread lane is implicitly recycled.
	[[nodiscard]] bool Open(std::size_t FrameSlot, FTransferTicket& Ticket)
	{
		Ticket = {};
		if (!Current() || Serial == UINT64_MAX || FrameSlot >= Rhi->GetFramesInFlight()) return false;
		for (std::uint32_t I=0; I<Budget.Lanes; ++I)
		{
			const auto Index = Cursor;
			if (++Cursor == Budget.Lanes) Cursor = 0;
			auto& Lane = Lanes[Index];
			if (Lane.State != EState::Free) continue;
			Lane.State = EState::Open;
			Lane.Generation = ++Serial;
			Lane.PriorEpoch = Rhi->GetCurrentFrameEpoch();
			Lane.FrameSlot = FrameSlot;
			Lane.Bytes = 0;
			Lane.Submitted = {};
			Lane.Copies.clear();
			Ticket = {Index,Lane.Generation,Owner};
			return true;
		}
		return false;
	}

	/// The position returned here also identifies the GPU bytes in a readback
	/// lane. Ranges are packed without holes. Staging is safe before ring
	/// admission because the underlying buffer has its own completion gate.
	[[nodiscard]] bool Stage(FTransferTicket Ticket, IRDGBuilder& Graph, const FPageTarget& Target,
		std::span<const std::byte> Data, std::uint64_t& Position)
	{
		if (Direction != ETransfer::Upload) return false;
		return Append(Ticket,Graph,Target,Data.size(),Data,Position);
	}

	[[nodiscard]] bool Capture(FTransferTicket Ticket, IRDGBuilder& Graph, const FPageTarget& Target,
		std::uint64_t Bytes, std::uint64_t& Position)
	{
		if (Direction != ETransfer::Readback) return false;
		return Append(Ticket,Graph,Target,Bytes,{},Position);
	}

	/// For a failed Stage/Capture the owner must reject the enclosing frame
	/// or cancel this entire lane before recording. Record takes ownership
	/// and registers the graph's acceptance boundary, including rollback.
	[[nodiscard]] bool Record(FTransferTicket Ticket, IRDGBuilder& Graph)
	{
		auto* Lane = Find(Ticket);
		if (!Lane || Lane->State != EState::Open || Lane->Copies.empty())
		{
			Graph.FailFrame();
			return false;
		}
		const bool Up = Direction == ETransfer::Upload;
		const auto Mapped = Graph.ImportExternalBuffer(Desc.DebugName,Lane->Buffer,Desc,
			Up ? ERHIBufferState::TransferSrc : ERHIBufferState::TransferDst);
		if (!Mapped.IsValid())
		{
			Graph.FailFrame();
			return false;
		}
		Lane->State = EState::Recorded;
		Graph.OnFrameSubmitted([Lane,Device = DeviceGeneration](const FRHIFrameReceipt& Receipt)
		{
			if (!Receipt.Epoch) Lane->State = EState::Free;
			else if (Receipt.DeviceGeneration == Device && Receipt.Slot == Lane->FrameSlot &&
				Receipt.Epoch > Lane->PriorEpoch && Lane->Submitted.Extend(Receipt))
				Lane->State = EState::Submitted;
		});
		const auto Task = Graph.AddPass(Desc.DebugName,[Lane,Up,Mapped](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Up) Pass.ReadBuffer(Mapped,ERHIBufferState::TransferSrc);
			else Pass.WriteBuffer(Mapped,ERHIBufferState::TransferDst);
			for (auto It = Lane->Copies.begin(); It != Lane->Copies.end(); ++It)
			{
				const auto& T = It->Target;
				if (std::any_of(Lane->Copies.begin(),It,[&](const FCopy& Prev)
					{ return SameObject(Prev.Target,T); })) continue;
				if (T.Buffer.IsValid())
				{
					if (Up) Pass.WriteBuffer(T.Buffer,ERHIBufferState::TransferDst);
					else Pass.ReadBuffer(T.Buffer,ERHIBufferState::TransferSrc);
				}
				else
				{
					if (Up) Pass.WriteTexture(T.Texture,ERHITextureState::TransferDst);
					else Pass.ReadTexture(T.Texture,ERHITextureState::TransferSrc);
				}
			}
			return [Lane,Up,Mapped](const FRDGPassContext& Context)
			{
				auto& Cmd = Context.CommandList;
				const auto Buffer = Context.GetRHIBuffer(Mapped);
				if (Context.Slot != Lane->FrameSlot || Buffer != Lane->Buffer)
				{
					Cmd.FailRecording();
					return;
				}
				for (const auto& Copy : Lane->Copies)
				{
					const auto& T = Copy.Target;
					if (T.Buffer.IsValid())
					{
						const auto Target = Context.GetRHIBuffer(T.Buffer);
						if (Up) Cmd.CopyBuffer(Buffer,Target,Copy.Bytes,Copy.Position,T.Offset);
						else Cmd.CopyBuffer(Target,Buffer,Copy.Bytes,T.Offset,Copy.Position);
					}
					else
					{
						const auto Target = Context.GetRHITexture(T.Texture);
						if (Up) Cmd.CopyBufferToTexture(Buffer,Target,T.Region,Copy.Position);
						else Cmd.CopyTextureToBuffer(Target,Buffer,T.Region,Copy.Position);
					}
				}
			};
		});
		if (!Task.IsValid()) Graph.FailFrame();
		return Task.IsValid();
	}

	/// An unrecorded lane has no queue work. Recorded lanes are resolved
	/// exclusively by their own submit callback, never by a caller's epoch.
	[[nodiscard]] bool Cancel(FTransferTicket Ticket)
	{
		auto* Lane = Find(Ticket);
		if (!Lane || Lane->State != EState::Open) return false;
		Lane->State = EState::Free;
		return true;
	}

	/// PollFrameEpochs belongs to the frame owner, once for all its rings.
	[[nodiscard]] bool Ready(FTransferTicket Ticket) const
	{
		const auto* Lane = Find(Ticket);
		return Lane && Lane->State == EState::Submitted && Complete(*Lane);
	}

	[[nodiscard]] bool Read(FTransferTicket Ticket, std::span<std::byte> Out, std::uint64_t Offset=0) const
	{
		if (Direction != ETransfer::Readback || !Ready(Ticket) || Out.empty()) return false;
		const auto& Lane = Lanes[Ticket.Index];
		return Offset <= Lane.Bytes && Out.size() <= Lane.Bytes-Offset &&
			Rhi->ReadbackBuffer(Lane.Buffer,Out,Offset);
	}

	/// Also serves as an explicit discard for completed, unread feedback.
	[[nodiscard]] bool Retire(FTransferTicket Ticket)
	{
		if (!Ready(Ticket)) return false;
		Lanes[Ticket.Index].State = EState::Free;
		return true;
	}

private:
	[[nodiscard]] bool Current() const
	{
		return Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration() == DeviceGeneration;
	}
	[[nodiscard]] bool Complete(const FLane& Lane) const
	{
		return Lane.Submitted.Complete(DeviceGeneration,Rhi->GetCompletedFrameEpoch());
	}
	[[nodiscard]] const FLane* Find(FTransferTicket Ticket) const
	{
		return Current() && Ticket.Owner == Owner && Ticket.Generation && Ticket.Index < Lanes.size() &&
			Lanes[Ticket.Index].Generation == Ticket.Generation ? &Lanes[Ticket.Index] : nullptr;
	}
	[[nodiscard]] FLane* Find(FTransferTicket Ticket)
	{
		return const_cast<FLane*>(std::as_const(*this).Find(Ticket));
	}

	[[nodiscard]] static bool Fits(const IRDGBuilder& Graph, const FPageTarget& T, std::uint64_t Bytes)
	{
		if (T.Buffer.IsValid() == T.Texture.IsValid() || !Bytes || Bytes%4) return false;
		if (T.Buffer.IsValid())
		{
			const auto Size = Graph.GetBufferSize(T.Buffer);
			return !(T.Offset%4) && T.Offset <= Size && Bytes <= Size-T.Offset;
		}
		const auto Format = Graph.GetTextureFormat(T.Texture);
		if (Format != ERHIFormat::R8G8B8A8_UNorm && Format != ERHIFormat::R8G8B8A8_SRGB &&
			Format != ERHIFormat::R32_UInt && Format != ERHIFormat::R32_SFloat) return false;
		const auto& R = T.Region;
		const auto Size = Graph.GetTextureExtent(T.Texture);
		if (!Size.Width || !Size.Height || R.MipLevel >= 32 ||
			R.BaseArrayLayer || R.LayerCount != 1 || T.Offset ||
			R.SrcOffset.X || R.SrcOffset.Y || R.SrcOffset.Z ||
			R.DstOffset.X < 0 || R.DstOffset.Y < 0 || R.DstOffset.Z ||
			!R.Extent.Width || !R.Extent.Height || R.Extent.Depth != 1) return false;
		return std::uint64_t(R.DstOffset.X)+R.Extent.Width <= (std::max)(1u,Size.Width >> R.MipLevel) &&
			std::uint64_t(R.DstOffset.Y)+R.Extent.Height <= (std::max)(1u,Size.Height >> R.MipLevel) &&
			std::uint64_t(R.Extent.Width)*R.Extent.Height == Bytes/4;
	}

	[[nodiscard]] static bool SameObject(const FPageTarget& P, const FPageTarget& T)
	{
		return T.Buffer.IsValid() ? T.Buffer == P.Buffer : T.Texture == P.Texture;
	}

	[[nodiscard]] static bool Overlaps(const FCopy& Prev, const FPageTarget& T, std::uint64_t Bytes)
	{
		const auto& P = Prev.Target;
		if (!SameObject(P,T)) return false;
		if (T.Buffer.IsValid()) return T.Offset < P.Offset+Prev.Bytes && P.Offset < T.Offset+Bytes;
		const auto& A = P.Region;
		const auto& B = T.Region;
		return A.MipLevel == B.MipLevel &&
			std::uint64_t(A.DstOffset.X) < std::uint64_t(B.DstOffset.X)+B.Extent.Width &&
			std::uint64_t(B.DstOffset.X) < std::uint64_t(A.DstOffset.X)+A.Extent.Width &&
			std::uint64_t(A.DstOffset.Y) < std::uint64_t(B.DstOffset.Y)+B.Extent.Height &&
			std::uint64_t(B.DstOffset.Y) < std::uint64_t(A.DstOffset.Y)+A.Extent.Height;
	}

	[[nodiscard]] bool Append(FTransferTicket Ticket, IRDGBuilder& Graph, const FPageTarget& Target,
		std::uint64_t Bytes, std::span<const std::byte> Data, std::uint64_t& Position)
	{
		auto* Lane = Find(Ticket);
		if (!Lane || Lane->State != EState::Open || Lane->Copies.size() >= Budget.CopiesPerLane ||
			Bytes > Budget.BytesPerLane-Lane->Bytes || !Fits(Graph,Target,Bytes)) return false;
		if (Direction == ETransfer::Upload)
		{
			for (const auto& Prev : Lane->Copies)
				if (Overlaps(Prev,Target,Bytes)) return false;
			if (!Rhi->UploadBuffer(Lane->Buffer,Data,Lane->Bytes)) return false;
		}
		Position = Lane->Bytes;
		Lane->Copies.push_back({Target,Position,Bytes});
		Lane->Bytes += Bytes;
		return true;
	}

	IRHI* Rhi{};
	const std::shared_ptr<const void> Owner = std::make_shared<std::byte>();
	std::uint64_t DeviceGeneration{}, Serial{};
	std::uint32_t Cursor{};
	ETransfer Direction{};
	FTransferBudget Budget;
	FRHIBufferDesc Desc;
	std::vector<FLane> Lanes;
};
} // namespace Maho::PageStreaming
