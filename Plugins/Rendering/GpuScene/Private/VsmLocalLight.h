/// Local Point/Spot virtual shadow map production. The directional clipmap
/// contract in VirtualShadowMap.h is not reused: local faces are independent
/// 4-mip page trees with their own persistent pool. See
/// docs/ue_distill/RenderLocalVsmTranslucent_UE56_DISTILL.md §2.1-§2.6.
#pragma once

#include "DirectPublication.h"
#include "VertexDispatch.h"

namespace Maho::GpuScene::Detail::Direct
{
#include "VsmLocalMeta.generated.h"
#include "VsmLocalShadow.generated.h"
#include "VsmLocalPageMeta.generated.h"
#include "VsmLocalDepth.generated.h"
#include "VsmLocalLights.generated.h"
#include "VsmLocalCache.generated.h"
#include "VsmLocalArgs.generated.h"
#include "VsmLocalCullTarget.generated.h"
#include "VsmLocalPool.generated.h"
#include "VsmLocalTarget.generated.h"

static_assert(KVsmLocalMetaBinding==KStorageBufferBindingBase &&
	KVsmLocalShadowBinding==KStorageBufferBindingBase+1 &&
	KVsmLocalPageMetaBinding==KStorageBufferBindingBase+1 &&
	KVsmLocalDepthBinding==KStorageBufferBindingBase+2 &&
	KVsmLocalLightsBinding==KStorageBufferBindingBase+2 &&
	KVsmLocalCacheBinding==KStorageBufferBindingBase+3 &&
	KVsmLocalArgsBinding==KStorageBufferBindingBase+1 &&
	KVsmLocalCullTargetBinding==KStorageBufferBindingBase+4 &&
	KVsmLocalPoolBinding==KStorageBufferBindingBase+4 &&
	KVsmLocalTargetBinding==KStorageBufferBindingBase+5);
static_assert(KVsmLocalTableBase==1856 && KVsmLocalTableEnd==7296 &&
	KVsmLocalFacePages==85 && KVsmLocalPoolSlices==2 &&
	KVsmLocalLightWords==16 && KVsmLocalFaceWords==24 &&
	KVsmLocalPageMetaHeaderWords==256 && KVsmLocalPageMetaPageWords==4 &&
	sizeof(FRHIDispatchIndirectCommand)==12);

/// Persistent local depth pool (two slices) and page metadata owned by
/// FDirectLighting. Both are imported into each graph with the state left by
/// the last accepted submission.
struct FVsmLocalCache
{
	FRHIBufferHandle Depth, PageMeta;
	FRHIBufferDesc DepthDesc, PageMetaDesc;
	ERHIBufferState DepthState = ERHIBufferState::ShaderRead;
	ERHIBufferState PageMetaState = ERHIBufferState::ShaderRead;

	[[nodiscard]] bool Valid() const { return Depth.IsValid() && PageMeta.IsValid(); }

	bool Initialize(IRHI& Rhi,const FVsmBudget& Budget)
	{
		using EUsage = ERHIBufferUsage;
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		DepthDesc = {4*Budget.LocalDepthWords(),Usage,ERHIMemoryUsage::GpuOnly,"VsmLocal.Depth"};
		PageMetaDesc = {4*KVsmLocalPageMetaWords(Budget.LocalPages),Usage,ERHIMemoryUsage::GpuOnly,
			"VsmLocal.PageMeta"};
		Depth = Rhi.CreateBuffer(DepthDesc);
		PageMeta = Rhi.CreateBuffer(PageMetaDesc);
		if (!Depth.IsValid() || !PageMeta.IsValid())
		{
			Release(&Rhi);
			return false;
		}
		DepthState = PageMetaState = ERHIBufferState::ShaderRead;
		return true;
	}

	void Release(IRHI* Device)
	{
		if (Device)
		{
			if (Depth.IsValid()) Device->DestroyBuffer(Depth);
			if (PageMeta.IsValid()) Device->DestroyBuffer(PageMeta);
		}
		Depth = {};
		PageMeta = {};
		DepthDesc = {};
		PageMetaDesc = {};
		DepthState = PageMetaState = ERHIBufferState::ShaderRead;
	}

	[[nodiscard]] FRDGBufferHandle ImportDepth(IRDGBuilder& G) const
	{
		return G.ImportExternalBuffer(DepthDesc.DebugName,Depth,DepthDesc,DepthState);
	}
	[[nodiscard]] FRDGBufferHandle ImportPageMeta(IRDGBuilder& G) const
	{
		return G.ImportExternalBuffer(PageMetaDesc.DebugName,PageMeta,PageMetaDesc,PageMetaState);
	}
	void Submitted(bool Inspect)
	{
		DepthState = PageMetaState = Inspect ? ERHIBufferState::TransferSrc : ERHIBufferState::ShaderRead;
	}
};

struct FVsmLocal
{
	FRHIComputePipelineHandle Setup, Mark, Allocate, Propagate, Clear, Cull, Seal, Raster,
		RasterTextures, Merge, Project;

	bool Initialize(const FComputePrograms& Build)
	{
		return Build("GpuScene.VsmLocal.Setup",4,false,Setup) &&
			Build("GpuScene.VsmLocal.Mark",2,false,Mark) &&
			Build("GpuScene.VsmLocal.Allocate",2,false,Allocate) &&
			Build("GpuScene.VsmLocal.Propagate",1,false,Propagate) &&
			Build("GpuScene.VsmLocal.Clear",3,false,Clear) &&
			Build("GpuScene.VsmLocal.Cull",5,false,Cull) &&
			Build("GpuScene.VsmLocal.Seal",2,false,Seal) &&
			Build("GpuScene.VsmLocal.Raster",6,false,Raster) &&
			Build("GpuScene.VsmLocal.RasterTextures",8,true,RasterTextures) &&
			Build("GpuScene.VsmLocal.Merge",3,false,Merge) &&
			Build("GpuScene.VsmLocal.Project",3,false,Project);
	}

	bool Add(IRDGBuilder& G,const Vertex::FViewRecording& Inputs,FRDGBufferHandle LightTable,
		const Lights::FGridWork& Work,FDirectFrame& F,const FVsmLocalCache& Cache) const
	{
		using namespace Vertex;
		auto& V = F.Vsm;
		const auto Storage = EUsage::Storage|EUsage::TransferSrc;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		V.LocalMeta = G.CreateTransientBuffer({4*V.Budget.LocalMetaWords(),
			Storage|EUsage::TransferDst,Memory,"VsmLocal.Meta"});
		V.LocalDepth = Cache.ImportDepth(G);
		V.LocalArguments = G.CreateTransientBuffer({KArgsBytes,EUsage::Storage|EUsage::Indirect,
			Memory,"VsmLocal.Arguments"});
		V.LocalPageMeta = Cache.ImportPageMeta(G);
		if (!V.LocalMeta.IsValid() || !V.LocalDepth.IsValid() || !V.LocalArguments.IsValid() ||
			!V.LocalPageMeta.IsValid() || !LightTable.IsValid())
			return false;

		const U32 CacheFlags = (V.Budget.StaticCache?1u:0u)|(V.LocalInvalidateCache?2u:0u);
		const U32 Finalize = V.Budget.Pages==0?1u:0u;
		const U32 BiasBits = std::bit_cast<U32>(V.Budget.LocalNormalBias);
		const U32 FilterType = static_cast<U32>(V.Budget.FilterType);
		const U32 SerialLo = static_cast<U32>(V.CacheSerial);
		const U32 SerialHi = static_cast<U32>(V.CacheSerial>>32);
		if (!G.AddPass("VsmLocal.Reset",[Meta=V.LocalMeta,CacheFlags,Finalize,BiasBits,FilterType,
			SerialLo,SerialHi](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Meta,EState::TransferDst);
				return [Meta,CacheFlags,Finalize,BiasBits,FilterType,SerialLo,SerialHi](
					const FRDGPassContext& C)
				{
					const auto H = C.GetRHIBuffer(Meta);
					C.CommandList.FillBuffer(H,0,4u*KVsmLocalHeaderWords,0);
					C.CommandList.FillBuffer(H,37u*4u,4u,BiasBits);
					C.CommandList.FillBuffer(H,38u*4u,4u,FilterType);
					C.CommandList.FillBuffer(H,44u*4u,4u,Finalize);
					C.CommandList.FillBuffer(H,45u*4u,4u,CacheFlags);
					C.CommandList.FillBuffer(H,50u*4u,4u,SerialLo);
					C.CommandList.FillBuffer(H,51u*4u,4u,SerialHi);
				};
			}).IsValid()) return false;

		const U32 Receivers = (F.Width*F.Height+63u)/64u;
		constexpr U32 TableGroups = (KVsmLocalMaxFaces*KVsmLocalFacePages+63u)/64u;
		const FKernel Begin{Setup,{V.LocalMeta,F.Shadow,LightTable,V.LocalPageMeta},4,
			(1u<<0)|(1u<<3)};
		const FKernel Requests{Mark,{V.LocalMeta,F.Shadow},2,1u,{},{},Receivers};
		const FKernel Map{Allocate,{V.LocalMeta,V.LocalPageMeta},2,3u};
		const FKernel Fallback{Propagate,{V.LocalMeta},1,1u,{},{},TableGroups};
		const FKernel InitializeDepth{Clear,{V.LocalMeta,V.LocalPageMeta,V.LocalDepth},3,1u<<2,
			{},{},V.Budget.LocalPages};
		const FKernel Select{Cull,{Inputs.Scene->Table,Inputs.Directory,Inputs.Table,
			Inputs.Pool,V.LocalMeta},5,1u<<4,{},{},(std::max)(1u,Inputs.Scene->HighWater)};
		const FKernel Arguments{Seal,{V.LocalMeta,V.LocalArguments},2,3u};
		FKernel Draw{Raster,{Inputs.Scene->Table,Inputs.Directory,Inputs.Table,Inputs.Pool,
			V.LocalDepth,V.LocalMeta},6,(1u<<4)|(1u<<5),V.LocalArguments};
		if (F.TextureSnapshot)
		{
			Draw.Pipeline = RasterTextures;
			Draw.Buffers[6] = Inputs.TextureTable;
			Draw.Buffers[7] = Inputs.Feedback;
			Draw.Count = 8;
			Draw.Writes |= 1u<<7;
			Draw.Atlas = Inputs.Atlas;
		}
		const FKernel MergeDepth{Merge,{V.LocalMeta,V.LocalPageMeta,V.LocalDepth},3,
			(1u<<0)|(1u<<2),{},{},V.Budget.LocalPages};
		const FKernel Sample{Project,{V.LocalMeta,F.Shadow,V.LocalDepth},3,3u,{},{},Receivers};
		return Begin.Add(G,"VsmLocal.Setup",Work) && Requests.Add(G,"VsmLocal.Mark",Work) &&
			Map.Add(G,"VsmLocal.Allocate",Work) && Fallback.Add(G,"VsmLocal.Propagate",Work) &&
			InitializeDepth.Add(G,"VsmLocal.Clear",Work) && Select.Add(G,"VsmLocal.Cull",Work) &&
			Arguments.Add(G,"VsmLocal.Seal",Work) && Draw.Add(G,"VsmLocal.Raster",Work) &&
			MergeDepth.Add(G,"VsmLocal.Merge",Work) && Sample.Add(G,"VsmLocal.Project",Work);
	}
};
} // namespace Maho::GpuScene::Detail::Direct
