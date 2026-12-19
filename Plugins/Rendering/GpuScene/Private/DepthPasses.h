/// Independent RDG operations. A draw can append to a target without
/// clearing it. Each reduction reads the preceding level after a barrier.
/// See docs/ue_distill/{RenderVisibilityOrder,RenderStorageRaster,RenderViewCulling}.md.
#pragma once

#include "DepthBins.h"

namespace Maho::GpuScene::Detail::Depth
{
using namespace Vertex;

#include "DepthTasks.generated.h"
#include "DepthProducts.generated.h"
#include "DepthIndices.generated.h"
#include "DepthCommand.generated.h"
#include "DepthPrepare.generated.h"
#include "DepthTarget.generated.h"
#include "DepthSource.generated.h"
#include "DepthPyramid.generated.h"
#include "DepthReduce.generated.h"
#include "DepthWork.generated.h"
#include "DepthHistory.generated.h"
#include "DepthArguments.generated.h"
#include "DepthSealTarget.generated.h"
#include "DepthSealArguments.generated.h"
#include "SceneTable.generated.h"
#include "DepthOrderTasks.generated.h"
#include "DepthOrderTarget.generated.h"
#include "DepthOrder.generated.h"
#include "DepthVisibility.generated.h"
#include "VertexDeformRead18.generated.h"

struct FOrder
{
	U32 Capacity{}, Pixels{}, Phase{}, Span{}, Source{}, Destination{};
};

struct FReduce
{
	U32 Width{}, Height{}, InputOffset{}, OutputOffset{}, First{};
};

static_assert(KDepthTasksBinding==KStorageBufferBindingBase && KDepthProductsBinding==KStorageBufferBindingBase+1 &&
	KDepthIndicesBinding==KStorageBufferBindingBase+2 && KDepthCommandBinding==KStorageBufferBindingBase+3 &&
	KDepthPrepareBinding==KStorageBufferBindingBase+4 && KDepthTargetBinding==KStorageBufferBindingBase+5 &&
	KDepthSourceBinding==KStorageBufferBindingBase && KDepthPyramidBinding==KStorageBufferBindingBase+1 &&
	KDepthHistoryBinding==KStorageBufferBindingBase+6 && KDepthArgumentsBinding==KStorageBufferBindingBase+7 &&
	KDepthSealTargetBinding==KStorageBufferBindingBase && KDepthSealArgumentsBinding==KStorageBufferBindingBase+1);
static_assert(KDepthVisibilityBinding==KDepthTargetBinding && KDepthVisibilityBlockBytes==0 &&
	KDepthTargetBlockBytes==0 && KVisibilityWords==2 && KDepthVersion==2);
static_assert(KVertexDeformRead18Binding==KStorageBufferBindingBase+6 &&
	KVertexDeformRead18BlockBytes==0,
	"the deformed vertex store is the seventh storage buffer (binding 18)");
static_assert(KSceneTableBinding==KStorageBufferBindingBase && KDepthOrderTasksBinding==KStorageBufferBindingBase+1 &&
	KDepthOrderTargetBinding==KStorageBufferBindingBase+2 && KDepthOrderGroup==128 &&
	KDepthOrderBlockBytes==sizeof(FOrder) &&
	KDepthOrderOffset_Capacity==offsetof(FOrder,Capacity) && KDepthOrderOffset_Pixels==offsetof(FOrder,Pixels) &&
	KDepthOrderOffset_Phase==offsetof(FOrder,Phase) && KDepthOrderOffset_Span==offsetof(FOrder,Span) &&
	KDepthOrderOffset_Source==offsetof(FOrder,Source) && KDepthOrderOffset_Destination==offsetof(FOrder,Destination));
static_assert(KDepthWorkBlockBytes==sizeof(FDepthWork) && KDepthWorkBlockBytes==KDepthPushBytes &&
	offsetof(FDepthWork,Base)==0 &&
	KDepthWorkOffset_SceneLo==offsetof(FVertexWork,SceneLo) &&
	KDepthWorkOffset_SceneHi==offsetof(FVertexWork,SceneHi) &&
	KDepthWorkOffset_GeometryLo==offsetof(FVertexWork,GeometryLo) &&
	KDepthWorkOffset_GeometryHi==offsetof(FVertexWork,GeometryHi) &&
	KDepthWorkOffset_TextureLo==offsetof(FVertexWork,TextureLo) &&
	KDepthWorkOffset_TextureHi==offsetof(FVertexWork,TextureHi) &&
	KDepthWorkOffset_Count==offsetof(FVertexWork,Count) &&
	KDepthWorkOffset_Capacity==offsetof(FVertexWork,Capacity) &&
	KDepthWorkOffset_View==offsetof(FVertexWork,View) &&
	KDepthWorkOffset_Inspect==offsetof(FVertexWork,Inspect) &&
	KDepthWorkOffset_EyeX==offsetof(FDepthWork,Eye)+offsetof(FVec3,X) &&
	KDepthWorkOffset_EyeY==offsetof(FDepthWork,Eye)+offsetof(FVec3,Y) &&
	KDepthWorkOffset_EyeZ==offsetof(FDepthWork,Eye)+offsetof(FVec3,Z) &&
	KDepthWorkOffset_RightX==offsetof(FDepthWork,Right)+offsetof(FVec3,X) &&
	KDepthWorkOffset_RightY==offsetof(FDepthWork,Right)+offsetof(FVec3,Y) &&
	KDepthWorkOffset_RightZ==offsetof(FDepthWork,Right)+offsetof(FVec3,Z) &&
	KDepthWorkOffset_UpX==offsetof(FDepthWork,Up)+offsetof(FVec3,X) &&
	KDepthWorkOffset_UpY==offsetof(FDepthWork,Up)+offsetof(FVec3,Y) &&
	KDepthWorkOffset_UpZ==offsetof(FDepthWork,Up)+offsetof(FVec3,Z) &&
	KDepthWorkOffset_ForwardX==offsetof(FDepthWork,Forward)+offsetof(FVec3,X) &&
	KDepthWorkOffset_ForwardY==offsetof(FDepthWork,Forward)+offsetof(FVec3,Y) &&
	KDepthWorkOffset_ForwardZ==offsetof(FDepthWork,Forward)+offsetof(FVec3,Z) &&
	KDepthWorkOffset_ScaleX==offsetof(FDepthWork,ScaleX) &&
	KDepthWorkOffset_ScaleY==offsetof(FDepthWork,ScaleY) &&
	KDepthWorkOffset_DepthA==offsetof(FDepthWork,DepthA) &&
	KDepthWorkOffset_DepthB==offsetof(FDepthWork,DepthB) &&
	KDepthWorkOffset_Extent==offsetof(FDepthWork,Extent) &&
	KDepthWorkOffset_Samples==offsetof(FDepthWork,Samples) &&
	KDepthWorkOffset_Phase==offsetof(FDepthWork,Phase) &&
	KDepthWorkOffset_HistoryLo==offsetof(FDepthWork,HistoryLo) &&
	KDepthWorkOffset_HistoryHi==offsetof(FDepthWork,HistoryHi) &&
	KDepthWorkOffset_PackedJitter==offsetof(FDepthWork,PackedJitter));
static_assert(KDepthReduceBlockBytes==sizeof(FReduce) &&
	KDepthReduceOffset_Width==offsetof(FReduce,Width) && KDepthReduceOffset_Height==offsetof(FReduce,Height) &&
	KDepthReduceOffset_InputOffset==offsetof(FReduce,InputOffset) &&
	KDepthReduceOffset_OutputOffset==offsetof(FReduce,OutputOffset) && KDepthReduceOffset_First==offsetof(FReduce,First));

struct FDepthPasses
{
	FRHIComputePipelineHandle Command, Order, Reduce, Classification;
	FRHIComputePipelineHandle Bin, Seal, Software, SoftwareTextures;
	FRHIComputePipelineHandle SoftwareDeformed;
	FRHIPipelineHandle Solid, Textured;
	FRHIPipelineHandle SolidDeformed;
	bool DeformedReady{};

	bool Initialize(IRenderService& Render,IShaderProgramLibrary& Library,bool Occlusion,
		bool Binned,std::string& Error)
	{
		const FComputePrograms Build{Render,Library,KDepthWorkBlockBytes,Error};
		const FComputePrograms Sort{Render,Library,KDepthOrderBlockBytes,Error};
		const FComputePrograms Hzb{Render,Library,KDepthReduceBlockBytes,Error};
		if (!Build("GpuScene.Depth.Prepare",5,false,Command) ||
			!Sort("GpuScene.Depth.Order",4,false,Order) ||
			(Occlusion && !Build("GpuScene.Depth.Classify",8,false,Classification)) ||
			!Hzb("GpuScene.Depth.Reduce",2,false,Reduce)) return false;
		if (Binned && (!Build("GpuScene.Depth.Bin",6,false,Bin) ||
			!Build("GpuScene.Depth.Seal",2,false,Seal) ||
			!Build("GpuScene.Depth.Software",6,false,Software) ||
			!Build("GpuScene.Depth.SoftwareTextures",8,true,SoftwareTextures))) return false;
		const auto Program = [&](std::string_view Name,EShaderStageType Stage,FWords& Spirv)
		{
			FProgramKey Key;
			return (Library.AcquireProgramForDevice(FProgramId::FromName(Name),Stage,{},Spirv,&Key,&Error) &&
				!Spirv.empty() && Key.IsValid()) || Fail(Error,std::format("Could not acquire {}: {}",Name,Error));
		};
		FWords VS, FS, FSTex;
		if (!Program("GpuScene.Depth.Vertex",EShaderStageType::Vertex,VS) ||
			!Program("GpuScene.Depth.Fragment",EShaderStageType::Fragment,FS) ||
			!Program("GpuScene.Depth.FragmentTextures",EShaderStageType::Fragment,FSTex)) return false;

		FRHIGraphicsPipelineDesc Desc;
		Desc.VertexSpirv = VS;
		Desc.FragmentSpirv = FS;
		Desc.ColorFormat = Desc.DepthFormat = ERHIFormat::Unknown;
		Desc.bDepthTest = Desc.bDepthWrite = false;
		Desc.DepthCompareOp = ERHICompareOp::Always;
		Desc.CullMode = ERHICullMode::None; // each face resolves its own material
		// GPAG source is CCW. After projection Y inversion, a front face
		// has a negative framebuffer determinant (positive Vulkan area).
		Desc.FrontFace = ERHIFrontFace::CounterClockwise;
		Desc.PushConstantBytes = KDepthWorkBlockBytes;
		Desc.StorageBufferBindingCount = 6;
		Desc.DebugName = "Depth.Raster";
		Solid = Render.GetOrCreateGraphicsPipeline(Desc);
		Desc.FragmentSpirv = FSTex;
		Desc.StorageBufferBindingCount = 8;
		Desc.SampledTextureBindingCount = 1;
		Desc.DebugName = "Depth.RasterTextures";
		Textured = Render.GetOrCreateGraphicsPipeline(Desc);
		return (Solid.IsValid() && Textured.IsValid()) || Fail(Error,"Storage-only graphics pipeline unavailable");
	}

	/// Lazily build the deformed variants so the non-deformed path pays no
	/// pipeline or shader-program cost. The vertex program reads the current
	/// local position from binding 18; the fragment program is unchanged.
	bool InitializeDeformed(IRenderService& Render,IShaderProgramLibrary& Library,bool Binned,std::string& Error)
	{
		if (DeformedReady) return true;
		const auto Program = [&](std::string_view Name,EShaderStageType Stage,FWords& Spirv)
		{
			FProgramKey Key;
			return (Library.AcquireProgramForDevice(FProgramId::FromName(Name),Stage,{},Spirv,&Key,&Error) &&
				!Spirv.empty() && Key.IsValid()) || Fail(Error,std::format("Could not acquire {}: {}",Name,Error));
		};
		FWords VS, FS;
		if (!Program("GpuScene.Depth.VertexDeformed",EShaderStageType::Vertex,VS) ||
			!Program("GpuScene.Depth.Fragment",EShaderStageType::Fragment,FS)) return false;
		FRHIGraphicsPipelineDesc Desc;
		Desc.VertexSpirv = VS;
		Desc.FragmentSpirv = FS;
		Desc.ColorFormat = Desc.DepthFormat = ERHIFormat::Unknown;
		Desc.bDepthTest = Desc.bDepthWrite = false;
		Desc.DepthCompareOp = ERHICompareOp::Always;
		Desc.CullMode = ERHICullMode::None; // each face resolves its own material
		Desc.FrontFace = ERHIFrontFace::CounterClockwise;
		Desc.PushConstantBytes = KDepthWorkBlockBytes;
		Desc.StorageBufferBindingCount = 7;
		Desc.DebugName = "Depth.RasterDeformed";
		SolidDeformed = Render.GetOrCreateGraphicsPipeline(Desc);
		if (!SolidDeformed.IsValid()) return Fail(Error,"Deformed storage-only graphics pipeline unavailable");
		if (Binned)
		{
			const FComputePrograms Build{Render,Library,KDepthWorkBlockBytes,Error};
			if (!Build("GpuScene.Depth.SoftwareDeformed",7,false,SoftwareDeformed)) return false;
		}
		DeformedReady = true;
		return true;
	}

	static bool Reset(IRDGBuilder& G,FRDGBufferHandle Target,U64 Bytes)
	{
		return G.AddPass("Depth.Reset",[=](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			P.WriteBuffer(Target,EState::TransferDst);
			return [=](const FRDGPassContext& C)
			{
				C.CommandList.FillBuffer(C.GetRHIBuffer(Target),0,Bytes,0);
			};
		}).IsValid();
	}

	bool Prepare(IRDGBuilder& G,const FDepthWork& Work,const FVertexFrame& V,
		FRDGBufferHandle Indices,FRDGBufferHandle Args,FRDGBufferHandle Target) const
	{
		static_assert(KDepthClusterIndices%64==0);
		const FKernel Build{Command,{V.Tasks,V.Products,Indices,Args,Target},5,0x1cu,{},{},KDepthClusterIndices/64};
		return Build.Add(G,"Depth.Prepare",Work);
	}

	// Both arrays live beyond the last pixel. Alternate source and
	// destination so that the final merge always writes rank -> task.
	// The second array becomes the inverse once sorting is complete.
	bool Rank(IRDGBuilder& G,const FSceneFrame& Scene,const FVertexFrame& V,const FDepthFrame& F) const
	{
		const U32 Groups = (F.Capacity+KDepthOrderGroup-1)/KDepthOrderGroup;
		FKernel Stage{Order,{Scene.Table,V.Tasks,F.Depth,F.Arguments},4,12u,{},{},Groups};
		const U32 Pixels = F.Width*F.Height;
		const U32 First = Lo(VisibilityOrderOffset(Pixels));
		FOrder Params{F.Capacity,Pixels,0,KDepthOrderGroup,First+F.Capacity,First};
		const U32 Merges = DepthMergeCount(F.Capacity);
		if (Merges&1u) std::swap(Params.Source,Params.Destination);
		if (!Stage.Add(G,"Depth.Order",Params)) return false;
		Params.Phase = 1;
		for (U32 I=0; I<Merges; ++I)
		{
			std::swap(Params.Source,Params.Destination);
			if (!Stage.Add(G,"Depth.Merge",Params)) return false;
			Params.Span *= 2;
		}
		std::swap(Params.Source,Params.Destination);
		Params.Phase = 2;
		if (!Stage.Add(G,"Depth.Invert",Params)) return false;
		// Only this dispatch may suppress the whole draw on a sort fault.
		Params.Phase = 3;
		Stage.Groups = 1;
		return Stage.Add(G,"Depth.OrderSeal",Params);
	}

	// One invocation per capacity slot. Both phases take their logical
	// lengths from the sealed GPU counters, including the empty case.
	bool Classify(IRDGBuilder& G,const FDepthWork& Work,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geo,const FVertexFrame& V,const FDepthFrame& F,
		FRDGBufferHandle Pyramid) const
	{
		const FKernel Stage{Classification,{Scene.Table,Geo.Directory,Geo.Table,Geo.Pool,V.Tasks,
			F.Depth,Pyramid,F.Arguments},8,0xa0u,{},{},(V.Capacity+63)/64};
		return Stage.Add(G,Work.Phase==KMain?"Depth.Predict":"Depth.Retest",Work);
	}

	// The control target inherits both permutations and the input
	// identity prefix. It keeps its own cleared counters and winners.
	static bool Snapshot(IRDGBuilder& G,FRDGBufferHandle Target,FRDGBufferHandle MainDepth,
		FRDGBufferHandle Reference,U64 PixelBytes,U32 Capacity)
	{
		return G.AddPass("Depth.Snapshot",[=](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			P.ReadBuffer(Target,EState::TransferSrc);
			P.WriteBuffer(MainDepth,EState::TransferDst);
			P.WriteBuffer(Reference,EState::TransferDst);
			return [=](const FRDGPassContext& C)
			{
				const auto Source = C.GetRHIBuffer(Target);
				const auto Control = C.GetRHIBuffer(Reference);
				const auto Tables = KStatusBytes+PixelBytes;
				C.CommandList.CopyBuffer(Source,C.GetRHIBuffer(MainDepth),PixelBytes,KStatusBytes,0);
				C.CommandList.CopyBuffer(Source,Control,12*4,0,0);
				C.CommandList.CopyBuffer(Source,Control,OrderBytes(Capacity),Tables,Tables);
			};
		}).IsValid();
	}

	// Preserve the final pyramid independently of subsequent graph users
	// and their final resource states. Never expose the persistent write slot.
	static bool Save(IRDGBuilder& G,FRDGBufferHandle Pyramid,FRDGBufferHandle Output,U64 Bytes)
	{
		return G.AddPass("Depth.Save",[=](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			P.ReadBuffer(Pyramid,EState::TransferSrc);
			P.WriteBuffer(Output,EState::TransferDst);
			return [=](const FRDGPassContext& C)
			{
				C.CommandList.CopyBuffer(C.GetRHIBuffer(Pyramid),C.GetRHIBuffer(Output),Bytes,0,0);
			};
		}).IsValid();
	}

	bool Draw(IRDGBuilder& G,FDepthWork Work,const FSceneFrame& Scene,const GeometryGpu::FGeometryFrame& Geo,
		const TextureGpu::FTextureFrame& Tex,const FVertexFrame& V,FRDGBufferHandle Indices,
		FRDGBufferHandle Args,FRDGBufferHandle Target,U32 SubPixelPrecisionBits) const
	{
		// Bin sees the complete sealed vertex dispatch, but reads only its
		// phase's compacted tasks. Seal is a separate dispatch so even an
		// empty or rejected bin replaces both indirect commands.
		const bool Binned = Work.Base.Count!=0;
		if (Binned)
		{
			const FKernel Route{Bin,{Scene.Table,Geo.Directory,Geo.Table,Geo.Pool,V.Tasks,Target},
				6,1u<<5,V.Arguments};
			const FKernel Finalize{Seal,{Target,Args},2,3};
			if (!Route.Add(G,"Depth.Bin",Work) || !Finalize.Add(G,"Depth.Seal",Work)) return false;
		}
		// HistoryLo names the previous snapshot only for Classify. In this
		// draw-local copy it carries the device grid precision. Outside the
		// fixed coordinate domain only native hardware depth is available.
		Work.HistoryLo = Work.Width()<=KBinAxisLimit && Work.Height()<=KBinAxisLimit?SubPixelPrecisionBits:0u;
		const std::array Buffers{Scene.Table,Geo.Directory,Geo.Table,Geo.Pool,V.Tasks,Target,Tex.Table,Tex.Feedback};
		const U32 Count = Tex.Snapshot?8u:6u;
		const auto Pipeline = Tex.Snapshot?Textured:Solid;
		const auto Atlas = Tex.Pool;
		const U64 Offset = Binned?BinCommandOffset(Work.Phase):
			(Work.Phase==KReference?0:KCommandBytes*Work.Phase);
		const auto Name = Work.Phase==KPost?"Depth.Post":Work.Phase==KReference?"Depth.Reference":"Depth.Draw";
		if (!G.AddPass(Name,[=](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			for (U32 I=0; I<Count; ++I)
			{
				// The shared fragment program statically declares feedback
				// writes even though the reference phase skips all updates.
				if (I==5 || I==7) P.WriteBuffer(Buffers[I]);
				else P.ReadBuffer(Buffers[I]);
			}
			if (Count==8) P.ReadTexture(Atlas);
			P.ReadBuffer(Indices,EState::IndexInput);
			P.ReadBuffer(Args,EState::IndirectRead);
			return [=](const FRDGPassContext& C)
			{
				auto& L = C.CommandList;
				L.BeginRendering({{Work.Width(),Work.Height()},{},nullptr});
				L.SetViewport(0,0,float(Work.Width()),float(Work.Height()));
				L.SetScissor(0,0,Work.Width(),Work.Height());
				L.BindPipeline(Pipeline);
				L.BindIndexBuffer(C.GetRHIBuffer(Indices));
				L.PushConstants(Pipeline,0,sizeof(Work),&Work);
				for (U32 I=0; I<Count; ++I) L.BindStorageBuffer(I,C.GetRHIBuffer(Buffers[I]));
				if (Count==8) L.BindSampledTexture(0,C.GetRHITexture(Atlas),ERHISamplerType::NearestClamp);
				L.DrawIndexedIndirect(C.GetRHIBuffer(Args),Offset,1);
				L.EndRendering();
			};
		}).IsValid()) return false;
		if (!Binned) return true;
		// Keep the same bindings and VT publication across raster paths.
		// The target needs a storage barrier before compute appends depth.
		const FKernel Raster{Tex.Snapshot?SoftwareTextures:Software,Buffers,Count,0xa0u,
			Args,Atlas,1,Offset+KCommandBytes};
		return Raster.Add(G,"Depth.Software",Work);
	}

	// Deformed visibility: same draw/software commands as Draw, but the
	// vertex and software programs read current local positions from
	// Deform.Data (binding 18, slot 6) and the storage count is seven.
	bool DrawDeformed(IRDGBuilder& G,FDepthWork Work,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geo,const FVertexFrame& V,FRDGBufferHandle Indices,
		FRDGBufferHandle Args,FRDGBufferHandle Target,FRDGBufferHandle Deform,
		U32 SubPixelPrecisionBits) const
	{
		const bool Binned = Work.Base.Count!=0;
		if (Binned)
		{
			const FKernel Route{Bin,{Scene.Table,Geo.Directory,Geo.Table,Geo.Pool,V.Tasks,Target},
				6,1u<<5,V.Arguments};
			const FKernel Finalize{Seal,{Target,Args},2,3};
			if (!Route.Add(G,"Depth.Bin",Work) || !Finalize.Add(G,"Depth.Seal",Work)) return false;
		}
		Work.HistoryLo = Work.Width()<=KBinAxisLimit && Work.Height()<=KBinAxisLimit?SubPixelPrecisionBits:0u;
		const std::array<FRDGBufferHandle,8> Buffers{Scene.Table,Geo.Directory,Geo.Table,Geo.Pool,V.Tasks,
			Target,Deform,{}};
		const U32 Count = 7u;
		const U64 Offset = Binned?BinCommandOffset(Work.Phase):
			(Work.Phase==KReference?0:KCommandBytes*Work.Phase);
		const auto Name = Work.Phase==KPost?"Depth.PostDeformed":
			Work.Phase==KReference?"Depth.ReferenceDeformed":"Depth.DrawDeformed";
		if (!G.AddPass(Name,[=](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			for (U32 I=0; I<Count; ++I)
			{
				if (I==5) P.WriteBuffer(Buffers[I]);
				else P.ReadBuffer(Buffers[I]);
			}
			P.ReadBuffer(Indices,EState::IndexInput);
			P.ReadBuffer(Args,EState::IndirectRead);
			return [=](const FRDGPassContext& C)
			{
				auto& L = C.CommandList;
				L.BeginRendering({{Work.Width(),Work.Height()},{},nullptr});
				L.SetViewport(0,0,float(Work.Width()),float(Work.Height()));
				L.SetScissor(0,0,Work.Width(),Work.Height());
				L.BindPipeline(SolidDeformed);
				L.BindIndexBuffer(C.GetRHIBuffer(Indices));
				L.PushConstants(SolidDeformed,0,sizeof(Work),&Work);
				for (U32 I=0; I<Count; ++I) L.BindStorageBuffer(I,C.GetRHIBuffer(Buffers[I]));
				L.DrawIndexedIndirect(C.GetRHIBuffer(Args),Offset,1);
				L.EndRendering();
			};
		}).IsValid()) return false;
		if (!Binned) return true;
		const FKernel Raster{SoftwareDeformed,Buffers,Count,0xa0u,Args,{},1,Offset+KCommandBytes};
		return Raster.Add(G,"Depth.SoftwareDeformed",Work);
	}

	bool BuildPyramid(IRDGBuilder& G,FRDGBufferHandle Target,FRDGBufferHandle Pyramid,U32 Width,U32 Height) const
	{
		const FDepthLayout Layout(Width,Height);
		FReduce Params{Width,Height,KDepthHeaderWords,0,1};
		for (U32 I=0; I<Layout.Count; ++I)
		{
			const auto& Level = Layout.Levels[I];
			Params.OutputOffset = Lo(Level.Offset);
			const FKernel Stage{Reduce,{Target,Pyramid},2,2,{},{},Lo((Level.Pixels()+63)/64)};
			if (!Stage.Add(G,"Depth.Reduce",Params)) return false;
			Params = {Level.Width,Level.Height,Params.OutputOffset,0,0};
		}
		return true;
	}
};
} // namespace Maho::GpuScene::Detail::Depth
