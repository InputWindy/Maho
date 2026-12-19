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
#include "VsmPageMeta.generated.h"
#include "VsmCache.generated.h"
#include "VsmInvalidations.generated.h"
#include "VsmInvalidateMeta.generated.h"

static_assert(KVsmMetaBinding==KStorageBufferBindingBase && KVsmTargetBinding==KStorageBufferBindingBase+5 &&
	KVsmShadowBinding==KStorageBufferBindingBase+1 && KVsmDepthBinding==KStorageBufferBindingBase+2 &&
	KVsmClearBinding==KStorageBufferBindingBase+2 && KVsmPoolBinding==KStorageBufferBindingBase+4 &&
	KVsmArgsBinding==KStorageBufferBindingBase+1 &&
	KVsmPageMetaBinding==KStorageBufferBindingBase+1 && KVsmCacheBinding==KStorageBufferBindingBase+3);
// Vsm.Invalidate binds 12 invalidations, 13 GeometryDirectory, 14
// GeometryTable, 15 VsmCache and 16 VsmInvalidateMeta. The GPAG directory and
// table blocks are owned by GeometryGpu, whose generated headers are private:
// pin their absolute slots here so the pack's block order cannot drift.
static_assert(KVsmInvalidationsBinding==KStorageBufferBindingBase);
static_assert(KVsmInvalidateMetaBinding==KStorageBufferBindingBase+4);
static_assert(KStorageBufferBindingBase==12 && KStorageBufferBindingBase+1==13 &&
	KStorageBufferBindingBase+2==14 && KStorageBufferBindingBase+3==15);
static_assert(KVsmVersion==2 && KVsmTableBase==576 && KVsmTableEnd==524864 && KVsmPageWords==16384 &&
	KVsmTaskWords==5 && KVsmLevels==32 && sizeof(FRHIDispatchIndirectCommand)==12 &&
	KVsmPageMetaHeaderWords==256 && KVsmPageMetaPageWords==4);
static_assert(KVsmPoolSlices==2 && KVsmHeaderStaticDirtyPages==53 &&
	KVsmHeaderDynamicDirtyPages==57 && KVsmHeaderStaticHitPages==58 &&
	KVsmHeaderLocalInvalidations==59 && KVsmHeaderMergedPages==60 &&
	KVsmMaxInvalidations==4096 && KVsmInvalidationRecordWords==16);

/// Persistent physical pool and page metadata owned by FDirectLighting.
/// The depth buffer keeps cached texels across frames; PageMeta owns the
/// physical ownership, request age and eviction list. Both are imported
/// into each graph with the state left by the last accepted submission.
struct FVirtualShadowMapCache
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
		DepthDesc = {4*Budget.DepthWords(),Usage,ERHIMemoryUsage::GpuOnly,"Vsm.Depth"};
		PageMetaDesc = {4*KVsmPageMetaWords(Budget.Pages),Usage,ERHIMemoryUsage::GpuOnly,"Vsm.PageMeta"};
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
	/// Only an accepted submission advances the states the pool ends in.
	void Submitted(bool Inspect)
	{
		DepthState = PageMetaState = Inspect ? ERHIBufferState::TransferSrc : ERHIBufferState::ShaderRead;
	}
};

/// Per-frame per-bounds invalidation input. Buffer is the persistent
/// Vsm.Invalidations storage; Count is the number of uploaded old/new caster
/// records (zero selects the FillBuffer header path with no upload copy).
struct FVsmInvalidations
{
	FRDGBufferHandle Buffer;
	U32 Count{};
};

struct FVirtualShadowMap
{
	FRHIComputePipelineHandle Setup, Mark, PageUpdate, Count, PageList, Allocate, Propagate,
		Clear, Cull, Seal, Raster, RasterTextures, Merge, Project, Invalidate;
	FRHIComputePipelineHandle CullDeformed, RasterDeformed;
	bool DeformedReady{};

	bool Initialize(const FComputePrograms& Build)
	{
		return Build("GpuScene.Vsm.Setup",4,false,Setup) &&
			Build("GpuScene.Vsm.Mark",2,false,Mark) &&
			Build("GpuScene.Vsm.PageUpdate",2,false,PageUpdate) &&
			Build("GpuScene.Vsm.Count",2,false,Count) &&
			Build("GpuScene.Vsm.PageList",2,false,PageList) &&
			Build("GpuScene.Vsm.Allocate",2,false,Allocate) &&
			Build("GpuScene.Vsm.Propagate",1,false,Propagate) &&
			Build("GpuScene.Vsm.Clear",3,false,Clear) &&
			Build("GpuScene.Vsm.Cull",6,false,Cull) &&
			Build("GpuScene.Vsm.Seal",2,false,Seal) &&
			Build("GpuScene.Vsm.Raster",6,false,Raster) &&
			Build("GpuScene.Vsm.RasterTextures",8,true,RasterTextures) &&
			Build("GpuScene.Vsm.Project",3,false,Project) &&
			Build("GpuScene.Vsm.Invalidate",5,false,Invalidate) &&
			Build("GpuScene.Vsm.Merge",3,false,Merge);
	}

	/// Build the deformed caster pipelines lazily: an instance without
	/// deformation never pays for them. Both bind the deformation store as the
	/// seventh storage buffer (binding 18).
	bool InitializeDeformed(const FComputePrograms& Build)
	{
		if (DeformedReady) return true;
		if (!Build("GpuScene.Vsm.CullDeformed",7,false,CullDeformed) ||
			!Build("GpuScene.Vsm.RasterDeformed",7,false,RasterDeformed)) return false;
		DeformedReady = true;
		return true;
	}

	bool Add(IRDGBuilder& G,const Vertex::FViewRecording& Inputs,const Lights::FGridWork& Work,
		FDirectFrame& F,const FVirtualShadowMapCache& Cache,const FVsmInvalidations& Upload,
		const FVertexDeformFrame* Deform = nullptr) const
	{
		using namespace Vertex;
		auto& V = F.Vsm;
		const auto Storage = EUsage::Storage|EUsage::TransferSrc;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		V.Meta = G.CreateTransientBuffer({4*V.Budget.MetaWords(),Storage|EUsage::TransferDst,Memory,"Vsm.Meta"});
		V.Depth = Cache.ImportDepth(G);
		V.PageMeta = Cache.ImportPageMeta(G);
		V.Arguments = G.CreateTransientBuffer({KArgsBytes,EUsage::Storage|EUsage::Indirect,Memory,"Vsm.Arguments"});
		if (!V.Meta.IsValid() || !V.Depth.IsValid() || !V.PageMeta.IsValid() || !V.Arguments.IsValid() ||
			!Upload.Buffer.IsValid())
			return false;
		const U32 CacheFlags = (V.Budget.StaticCache?1u:0u)|(V.InvalidateCache?2u:0u)|
			(V.Budget.LocalLightShadows?4u:0u);
		const U32 SerialLo = static_cast<U32>(V.CacheSerial);
		const U32 SerialHi = static_cast<U32>(V.CacheSerial>>32);
		const bool FillInvalidations = Upload.Count==0;
		// Reset the per-frame report, level records and page table. Tasks are
		// overwritten by Cull; the persistent physical pool is never touched.
		// Without a local invalidation list the count word is zeroed here, so
		// Vsm.Invalidate costs one early-out workgroup and no upload pass.
		if (!G.AddPass("Vsm.Reset",[Meta=V.Meta,Bias=V.Budget.ResolutionLodBias,
			NormalBias=V.Budget.NormalBias,FilterType=V.Budget.FilterType,
			RayCount=V.Budget.SmrtRayCount,Samples=V.Budget.SmrtSamplesPerRay,
			RayLengthScale=V.Budget.SmrtRayLengthScale,Extrapolate=V.Budget.SmrtExtrapolateMaxSlope,
			TexelDither=V.Budget.SmrtTexelDitherScale,SourceAngle=V.Budget.SmrtSourceAngleDegrees,
			CacheFlags,SerialLo,SerialHi,Inv=Upload.Buffer,Fill=FillInvalidations](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Meta,EState::TransferDst);
				if (Fill) B.WriteBuffer(Inv,EState::TransferDst);
				return [Meta,Bias,NormalBias,FilterType,RayCount,Samples,RayLengthScale,Extrapolate,
					TexelDither,SourceAngle,CacheFlags,SerialLo,SerialHi,Inv,Fill](const FRDGPassContext& C)
				{
					const auto H = C.GetRHIBuffer(Meta);
					C.CommandList.FillBuffer(H,0,4*KVsmTableEnd,0);
					if (Fill) C.CommandList.FillBuffer(C.GetRHIBuffer(Inv),0,4,0);
					C.CommandList.FillBuffer(H,36*4,4,std::bit_cast<U32>(Bias));
					C.CommandList.FillBuffer(H,37*4,4,std::bit_cast<U32>(NormalBias));
					C.CommandList.FillBuffer(H,38*4,4,static_cast<U32>(FilterType));
					C.CommandList.FillBuffer(H,39*4,4,RayCount);
					C.CommandList.FillBuffer(H,40*4,4,Samples);
					C.CommandList.FillBuffer(H,41*4,4,std::bit_cast<U32>(RayLengthScale));
					C.CommandList.FillBuffer(H,42*4,4,std::bit_cast<U32>(Extrapolate));
					C.CommandList.FillBuffer(H,43*4,4,std::bit_cast<U32>(TexelDither));
					C.CommandList.FillBuffer(H,44*4,4,std::bit_cast<U32>(SourceAngle));
					C.CommandList.FillBuffer(H,45*4,4,CacheFlags);
					C.CommandList.FillBuffer(H,50*4,4,SerialLo);
					C.CommandList.FillBuffer(H,51*4,4,SerialHi);
				};
			}).IsValid()) return false;

		const U32 Receivers = (F.Width*F.Height+63u)/64u;
		constexpr U32 TableGroups = (KVsmTableEnd-KVsmTableBase)/64;
		const U32 PageGroups = (V.Budget.Pages+63u)/64u;
		const FKernel Begin{Setup,{V.Meta,F.Shadow,V.Depth,V.PageMeta},4,15};
		const FKernel Requests{Mark,{V.Meta,F.Shadow},2,1,{},{},Receivers};
		const FKernel Update{PageUpdate,{V.Meta,V.PageMeta},2,3,{},{},PageGroups};
		// Every uploaded old/new caster record: one workgroup, one level per lane.
		const FKernel Local{Invalidate,{Upload.Buffer,Inputs.Directory,Inputs.Table,V.PageMeta,V.Meta},
			5,(1u<<3)|(1u<<4),{},{},(std::max)(1u,Upload.Count)};
		const FKernel Counts{Count,{V.Meta,V.PageMeta},2,3,{},{},TableGroups};
		const FKernel List{PageList,{V.Meta,V.PageMeta},2,3,{},{},1};
		const FKernel Map{Allocate,{V.Meta,V.PageMeta},2,3,{},{},TableGroups};
		const FKernel Fallback{Propagate,{V.Meta},1,1,{},{},TableGroups};
		const FKernel InitializeDepth{Clear,{V.Meta,V.PageMeta,V.Depth},3,1u<<2,{},{},V.Budget.Pages};
		const bool Deformed = Deform && Deform->ActiveInstances != 0u;
		if (Deformed && F.TextureSnapshot) return false;
		FKernel Select{Cull,{Inputs.Scene->Table,Inputs.Directory,Inputs.Table,Inputs.Pool,Inputs.Culling,V.Meta},
			6,1u<<5,{},{},(std::max)(1u,Inputs.Scene->HighWater)};
		const FKernel Arguments{Seal,{V.Meta,V.Arguments},2,3};
		FKernel Draw{Raster,{Inputs.Scene->Table,Inputs.Directory,Inputs.Table,Inputs.Pool,V.Depth,V.Meta},
			6,(1u<<4)|(1u<<5),V.Arguments};
		if (Deformed)
		{
			Select.Pipeline = CullDeformed;
			Select.Buffers[6] = Deform->Data;
			Select.Count = 7;
			Draw.Pipeline = RasterDeformed;
			Draw.Buffers[6] = Deform->Data;
			Draw.Count = 7;
		}
		if (F.TextureSnapshot)
		{
			Draw.Pipeline = RasterTextures;
			Draw.Buffers[6] = Inputs.TextureTable;
			Draw.Buffers[7] = Inputs.Feedback;
			Draw.Count = 8;
			Draw.Writes |= 1u<<7;
			Draw.Atlas = Inputs.Atlas;
		}
		// Merge the cached static slice into the dynamic slice after Raster
		// and before Project samples the final depth.
		const FKernel MergeDepth{Merge,{V.Meta,V.PageMeta,V.Depth},3,(1u<<0)|(1u<<2),{},{},V.Budget.Pages};
		const FKernel Sample{Project,{V.Meta,F.Shadow,V.Depth},3,3,{},{},Receivers};
		return Begin.Add(G,"Vsm.Setup",Work) && Requests.Add(G,"Vsm.Mark",Work) &&
			Update.Add(G,"Vsm.PageUpdate",Work) && Local.Add(G,"Vsm.Invalidate",Work) &&
			Counts.Add(G,"Vsm.Count",Work) &&
			List.Add(G,"Vsm.PageList",Work) && Map.Add(G,"Vsm.Allocate",Work) &&
			Fallback.Add(G,"Vsm.Propagate",Work) &&
			InitializeDepth.Add(G,"Vsm.Clear",Work) && Select.Add(G,"Vsm.Cull",Work) &&
			Arguments.Add(G,"Vsm.Seal",Work) && Draw.Add(G,"Vsm.Raster",Work) &&
			MergeDepth.Add(G,"Vsm.Merge",Work) && Sample.Add(G,"Vsm.Project",Work);
	}
};
} // namespace Maho::GpuScene::Detail::Direct
