/// Directional page production for the same-graph visibility consumer.
/// See docs/ue_distill/RenderVsm{Clipmap,Pages,Raster,Projection,Cache}.md.
#pragma once

#include "DirectPublication.h"

namespace Maho::GpuScene::Detail::Direct
{
#include "VsmMeta.generated.h"
#include "VsmTarget.generated.h"
#include "VsmShadow.generated.h"
#include "VsmDepth.generated.h"
#include "VsmClear.generated.h"
#include "VsmPool.generated.h"
#include "VsmArgs.generated.h"

static_assert(KVsmMetaBinding==KStorageBufferBindingBase && KVsmTargetBinding==KStorageBufferBindingBase+5 &&
	KVsmShadowBinding==KStorageBufferBindingBase+1 && KVsmDepthBinding==KStorageBufferBindingBase+2 &&
	KVsmClearBinding==KStorageBufferBindingBase+1 && KVsmPoolBinding==KStorageBufferBindingBase+4 &&
	KVsmArgsBinding==KStorageBufferBindingBase+1);
static_assert(KVsmVersion==1 && KVsmTableBase==576 && KVsmTableEnd==524864 && KVsmPageWords==16384 &&
	KVsmTaskWords==5 && KVsmLevels==32 && sizeof(FRHIDispatchIndirectCommand)==12);

struct FVirtualShadowMap
{
	FRHIComputePipelineHandle Setup, Mark, Allocate, Propagate, Clear, Cull, Seal, Raster, RasterTextures, Project;

	bool Initialize(const FComputePrograms& Build)
	{
		return Build("GpuScene.Vsm.Setup",3,false,Setup) &&
			Build("GpuScene.Vsm.Mark",2,false,Mark) &&
			Build("GpuScene.Vsm.Allocate",1,false,Allocate) &&
			Build("GpuScene.Vsm.Propagate",1,false,Propagate) &&
			Build("GpuScene.Vsm.Clear",2,false,Clear) &&
			Build("GpuScene.Vsm.Cull",6,false,Cull) &&
			Build("GpuScene.Vsm.Seal",2,false,Seal) &&
			Build("GpuScene.Vsm.Raster",6,false,Raster) &&
			Build("GpuScene.Vsm.RasterTextures",8,true,RasterTextures) &&
			Build("GpuScene.Vsm.Project",3,false,Project);
	}

	bool Add(IRDGBuilder& G,const Vertex::FViewRecording& Inputs,const Lights::FGridWork& Work,FDirectFrame& F) const
	{
		using namespace Vertex;
		auto& V = F.Vsm;
		const auto Storage = EUsage::Storage|EUsage::TransferSrc;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		V.Meta = G.CreateTransientBuffer({4*V.Budget.MetaWords(),Storage|EUsage::TransferDst,Memory,"Vsm.Meta"});
		V.Depth = G.CreateTransientBuffer({4*V.Budget.DepthWords(),Storage,Memory,"Vsm.Depth"});
		V.Arguments = G.CreateTransientBuffer({KArgsBytes,EUsage::Storage|EUsage::Indirect,Memory,"Vsm.Arguments"});
		if (!V.Meta.IsValid() || !V.Depth.IsValid() || !V.Arguments.IsValid()) return false;
		// Disjoint fills. Task records become visible only after Cull and Seal.
		if (!G.AddPass("Vsm.Reset",[Meta=V.Meta,Bias=V.Budget.ResolutionLodBias,
			NormalBias=V.Budget.NormalBias,FilterType=V.Budget.FilterType,
			RayCount=V.Budget.SmrtRayCount,Samples=V.Budget.SmrtSamplesPerRay,
			RayLengthScale=V.Budget.SmrtRayLengthScale,Extrapolate=V.Budget.SmrtExtrapolateMaxSlope,
			TexelDither=V.Budget.SmrtTexelDitherScale,SourceAngle=V.Budget.SmrtSourceAngleDegrees](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Meta,EState::TransferDst);
				return [Meta,Bias,NormalBias,FilterType,RayCount,Samples,RayLengthScale,Extrapolate,
					TexelDither,SourceAngle](const FRDGPassContext& C)
				{
					const auto H = C.GetRHIBuffer(Meta);
					C.CommandList.FillBuffer(H,0,36*4,0);
					C.CommandList.FillBuffer(H,36*4,4,std::bit_cast<U32>(Bias));
					C.CommandList.FillBuffer(H,37*4,4,std::bit_cast<U32>(NormalBias));
					C.CommandList.FillBuffer(H,38*4,4,static_cast<U32>(FilterType));
					C.CommandList.FillBuffer(H,39*4,4,RayCount);
					C.CommandList.FillBuffer(H,40*4,4,Samples);
					C.CommandList.FillBuffer(H,41*4,4,std::bit_cast<U32>(RayLengthScale));
					C.CommandList.FillBuffer(H,42*4,4,std::bit_cast<U32>(Extrapolate));
					C.CommandList.FillBuffer(H,43*4,4,std::bit_cast<U32>(TexelDither));
					C.CommandList.FillBuffer(H,44*4,4,std::bit_cast<U32>(SourceAngle));
					C.CommandList.FillBuffer(H,45*4,4*(KVsmTableEnd-45),0);
				};
			}).IsValid()) return false;

		const U32 Receivers = (F.Width*F.Height+63u)/64u;
		constexpr U32 TableGroups = (KVsmTableEnd-KVsmTableBase)/64;
		const FKernel Begin{Setup,{V.Meta,F.Shadow,V.Depth},3,7};
		const FKernel Requests{Mark,{V.Meta,F.Shadow},2,1,{},{},Receivers};
		const FKernel Map{Allocate,{V.Meta},1,1,{},{},TableGroups};
		const FKernel Fallback{Propagate,{V.Meta},1,1,{},{},TableGroups};
		const FKernel InitializeDepth{Clear,{V.Meta,V.Depth},2,3,{},{},V.Budget.Pages};
		const FKernel Select{Cull,{Inputs.Scene->Table,Inputs.Directory,Inputs.Table,Inputs.Pool,Inputs.Culling,V.Meta},
			6,1u<<5,{},{},(std::max)(1u,Inputs.Scene->HighWater)};
		const FKernel Arguments{Seal,{V.Meta,V.Arguments},2,3};
		FKernel Draw{Raster,{Inputs.Scene->Table,Inputs.Directory,Inputs.Table,Inputs.Pool,V.Depth,V.Meta},
			6,(1u<<4)|(1u<<5),V.Arguments};
		if (F.TextureSnapshot)
		{
			Draw.Pipeline = RasterTextures;
			Draw.Buffers[6] = Inputs.TextureTable;
			Draw.Buffers[7] = Inputs.Feedback;
			Draw.Count = 8;
			Draw.Writes |= 1u<<7;
			Draw.Atlas = Inputs.Atlas;
		}
		const FKernel Sample{Project,{V.Meta,F.Shadow,V.Depth},3,3,{},{},Receivers};
		return Begin.Add(G,"Vsm.Setup",Work) && Requests.Add(G,"Vsm.Mark",Work) &&
			Map.Add(G,"Vsm.Allocate",Work) && Fallback.Add(G,"Vsm.Propagate",Work) &&
			InitializeDepth.Add(G,"Vsm.Clear",Work) && Select.Add(G,"Vsm.Cull",Work) &&
			Arguments.Add(G,"Vsm.Seal",Work) && Draw.Add(G,"Vsm.Raster",Work) && Sample.Add(G,"Vsm.Project",Work);
	}
};
} // namespace Maho::GpuScene::Detail::Direct
