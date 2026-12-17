/// Single graphics queue. A submitted copy is a candidate until the owner
/// confirms all consumers. See docs/ue_distill/RenderTemporalOcclusion.md.
#pragma once

#include "DepthPasses.h"

namespace Maho::GpuScene::Detail::Depth
{
struct FHistoryKey
{
	// Only the registration outlives submission. Never use the single
	// graph lease itself as the cross-frame history key.
	std::shared_ptr<const FSceneIdentity> Scene;
	U64 Session{}, Sequence{};
	U32 View{}, Width{}, Height{};

	[[nodiscard]] bool operator==(const FHistoryKey&) const noexcept = default;
};

struct FHistoryDraft
{
	FHistoryKey Key;
	FDepthWork Camera;
	FRHIFrameReceipt Receipt;
	bool Continuous{}, Consumed{}, Valid{};
};

class FDepthHistory
{
	struct FSlot
	{
		FRHIBufferHandle Buffer;
		EState State = EState::Undefined;
		FSlotUse LastUse;
		U64 Epoch{}, Snapshot{};
		FDepthWork Camera;
		bool Candidate{};
	};
	std::vector<FSlot> Slots;
	FRHIBufferDesc Desc;
	FHistoryKey Stream;
	U64 LastSnapshot{}, StartEpoch{};
	U32 Published = KInvalid;

public:
	bool Initialize(IRHI& Rhi,U32 Frames,U64 Bytes)
	{
		// A new readback ticket implies at most Frames-1 other unconsumed
		// graphs, each pinning a reader and writer. Keep the latest confirmed
		// result as well, even when recording a prospective camera cut.
		if (Frames>UINT32_MAX/2) return false;
		Slots.resize(2*Frames);
		Desc = {Bytes,EUsage::Storage|EUsage::TransferDst|EUsage::TransferSrc,
			ERHIMemoryUsage::GpuOnly,"Depth.History"};
		for (auto& S : Slots)
		{
			S.Buffer = Rhi.CreateBuffer(Desc);
			if (!S.Buffer.IsValid()) return false;
		}
		return true;
	}

	void Release(IRHI* CurrentDevice)
	{
		// The transfer ring has already verified completion of all readers
		// and writers, including candidates discarded on shutdown.
		if (CurrentDevice)
			for (const auto& S : Slots)
				if (S.Buffer.IsValid()) CurrentDevice->DestroyBuffer(S.Buffer);
		*this = {};
	}

	bool Select(IRHI& Rhi,const FSceneFrame& Scene,const FDepthWork& Work,FHistoryDraft& Draft,
		FDepthFrame& Frame) const
	{
		Draft.Key = {Scene.Recording->Identity,Scene.Session,Frame.Sequence,Frame.View,Frame.Width,Frame.Height};
		Draft.Camera = Work;
		Draft.Continuous = Draft.Key==Stream && Frame.SceneSnapshot-1==LastSnapshot;
		if (Draft.Continuous && Published!=KInvalid)
		{
			const auto& S = Slots[Published];
			Frame.HistorySlot = Published;
			Frame.HistorySnapshot = S.Snapshot;
			Frame.HistoryEpoch = S.Epoch;
		}
		const auto Completed = Rhi.GetCompletedFrameEpoch();
		const auto Device = Rhi.GetDeviceGeneration();
		for (U32 I=0; I<Slots.size(); ++I)
		{
			const auto& S = Slots[I];
			if (I==Published || S.Candidate || (S.LastUse.LastEpoch && !S.LastUse.Complete(Device,Completed))) continue;
			Frame.OutputSlot = I;
			return true;
		}
		return false;
	}

	FRDGBufferHandle Import(IRDGBuilder& Graph,U32 Index) const
	{
		const auto& S = Slots[Index];
		return Graph.ImportExternalBuffer(Desc.DebugName,S.Buffer,Desc,S.State);
	}

	FDepthWork Predict(const FDepthFrame& Frame,const FDepthWork& Current) const
	{
		if (Frame.HistorySlot==KInvalid) return Current;
		// Camera and projection belong to the completed history. All queue,
		// instance and page accesses still address the current publication.
		auto Work = Slots[Frame.HistorySlot].Camera;
		Work.Base = Current.Base;
		Work.Samples = Current.Samples;
		Work.HistoryLo = Lo(Frame.HistorySnapshot);
		Work.HistoryHi = Hi(Frame.HistorySnapshot);
		return Work;
	}

	void Submit(const FDepthFrame& Frame,FHistoryDraft& Draft,const FRHIFrameReceipt& Receipt)
	{
		if (!Receipt.Epoch) return;
		Draft.Receipt = Receipt;
		if (!Draft.Continuous)
		{
			StartEpoch = Receipt.Epoch;
			Stream = Draft.Key;
			Published = KInvalid;
		}
		LastSnapshot = Frame.SceneSnapshot;
		if (Frame.HistorySlot!=KInvalid)
		{
			auto& Reader = Slots[Frame.HistorySlot];
			Reader.State = Frame.Inspect?EState::TransferSrc:EState::ShaderRead;
			(void)Reader.LastUse.Extend(Receipt);
		}
		auto& S = Slots[Frame.OutputSlot];
		S.State = EState::TransferDst;
		(void)S.LastUse.Extend(Receipt);
		S.Candidate = true;
		S.Epoch = Receipt.Epoch;
		S.Snapshot = Frame.SceneSnapshot;
		S.Camera = Draft.Camera;
	}

	bool Matches(const FDepthFrame& Frame,const FHistoryDraft& Draft,const FRHIFrameReceipt& Receipt) const
	{
		return Draft.Consumed && Receipt.Epoch && Draft.Receipt.DeviceGeneration==Receipt.DeviceGeneration &&
			Draft.Receipt.Epoch==Receipt.Epoch && Draft.Receipt.Slot==Receipt.Slot &&
			Frame.OutputSlot<Slots.size() && Slots[Frame.OutputSlot].Candidate &&
			Slots[Frame.OutputSlot].Epoch==Receipt.Epoch;
	}

	void Resolve(const FDepthFrame& Frame,bool Accepted)
	{
		auto& Candidate = Slots[Frame.OutputSlot];
		Candidate.Candidate = false;
		// An older confirmation can retire its slot but cannot revive an
		// abandoned sequence or displace a newer completed view.
		if (Accepted && Candidate.Epoch>=StartEpoch &&
			(Published==KInvalid || Candidate.Epoch>Slots[Published].Epoch))
			Published = Frame.OutputSlot;
	}
};
} // namespace Maho::GpuScene::Detail::Depth
