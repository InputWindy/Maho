/// Shared persistent GPU storage and packed dirty-row uploads.
/// See docs/ue_distill/{RenderGpuScene,RenderLightScene}.md.
#pragma once

#include "ScenePublication.h"

namespace Maho::GpuScene::Detail
{
struct FSceneStorage
{
	FRHIBufferHandle Handle;
	FRHIBufferDesc Desc;
	ERHIBufferState State = ERHIBufferState::Undefined;

	bool Create(IRHI& Rhi,U64 Words,std::string_view Name)
	{
		using EUsage = ERHIBufferUsage;
		Desc = {Words*4,EUsage::Storage|EUsage::TransferSrc|EUsage::TransferDst,ERHIMemoryUsage::GpuOnly,Name};
		Handle = Rhi.CreateBuffer(Desc);
		return Handle.IsValid();
	}

	FRDGBufferHandle Import(IRDGBuilder& G) const
	{
		return G.ImportExternalBuffer(Desc.DebugName,Handle,Desc,State);
	}
};

struct FSceneWork
{
	U32 SceneLo{}, SceneHi{}, GeometryLo{}, GeometryHi{}, TextureLo{}, TextureHi{}, Count{}, SectionLimit{};
};

/// Each input row starts with the unique destination slot. The selected
/// shader maps its payload to the target layout in one invocation.
inline bool ScatterRows(IRDGBuilder& G,std::size_t Slot,FRDGBufferHandle Target,
	const FSceneStorage& Changes,PageStreaming::FPageTransferRing& Upload,const FWords& W,
	PageStreaming::FTransferTicket& Ticket,FRHIComputePipelineHandle Pipe,U32 RowWords,std::string_view Name)
{
	const auto Input = Changes.Import(G);
	U64 Position{};
	if (!Input.IsValid() || !Upload.Open(Slot,Ticket) ||
		!Upload.Stage(Ticket,G,{Input},std::as_bytes(std::span(W)),Position) ||
		!Upload.Record(Ticket,G)) return false;
	FSceneWork Work{};
	Work.Count = Num(W)/(RowWords+1);
	Work.SectionLimit = RowWords;
	return G.AddPass(Name,[=](IRDGPassBuilder& P)->FRDGExecuteFn
	{
		P.ReadBuffer(Input);
		P.WriteBuffer(Target);
		return [=](const FRDGPassContext& C)
		{
			auto& L = C.CommandList;
			L.BindComputePipeline(Pipe);
			L.BindStorageBuffer(0,C.GetRHIBuffer(Target));
			L.BindStorageBuffer(1,C.GetRHIBuffer(Input));
			L.PushComputeConstants(Pipe,0,sizeof(Work),&Work);
			L.Dispatch((Work.Count+63)/64);
		};
	}).IsValid();
}
} // namespace Maho::GpuScene::Detail
