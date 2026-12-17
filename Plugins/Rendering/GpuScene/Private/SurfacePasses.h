/// UE NaniteVertexFactory.ush:834-863,915-960 and VirtualTextureCommon.ush:
/// 520-558,781-815. Separate the geometry and texture descriptor sets in
/// time. The consumer reads each reconstructed batch before it is reused.
#pragma once

#include "SurfacePublication.h"

namespace Maho::GpuScene::Detail::Surface
{
using namespace Vertex;

#include "SurfaceSource.generated.h"
#include "SurfaceScratch.generated.h"
#include "SurfaceDifferentials.generated.h"
#include "SurfaceRead.generated.h"
#include "SurfaceReport.generated.h"
#include "SurfacePixels.generated.h"

static_assert(KSurfaceSourceBinding==KStorageBufferBindingBase+5 &&
	KSurfaceScratchBinding==KStorageBufferBindingBase+6 && KSurfaceReadBinding==KStorageBufferBindingBase+1 &&
	KSurfaceDifferentialsBinding==KStorageBufferBindingBase+7 && KSurfaceDifferentialWords==KSurfacePixelWords &&
	KSurfaceReportBinding==KStorageBufferBindingBase+2 && KSurfacePixelsBinding==KStorageBufferBindingBase+3 &&
	KVertexTasksBinding==KStorageBufferBindingBase+4 && KMaxStorageBufferBindings>=8);
static_assert(KSurfaceVersion==1 && KSurfaceHeaderWords==32 && KSurfacePixelWords==8 &&
	KSurfaceScratchWords==128 && KSurfaceRoleWords==24 && KSurfaceSampleWords==320 &&
	KTextureRoles==8 && KDepthVersion==2 && KDepthHeaderWords==32 && KVisibilityWords==2 &&
	KDepthPushBytes==128 && KVertexVersion==1 && KVertexHeaderWords==16 && KVertexTaskWords==16);
static_assert(ReportBytes(KSurfaceMaxSamples)<=4ull*KMaxWords &&
	U64(KSurfaceBatchPixels)*KSurfaceScratchWords<=KMaxWords &&
	KMaxWords/KSurfacePixelWords<=UINT32_MAX/(2*KTextureRoles));

struct FSurfacePasses
{
	FRHIComputePipelineHandle Resolve, ResolveShadow, Consume, ConsumeTextures;

	bool Initialize(IRenderService& Render,IShaderProgramLibrary& Library,std::string& Error)
	{
		// DepthPasses pins every field of FDepthWork to the shared push block.
		const FComputePrograms Build{Render,Library,KDepthPushBytes,Error};
		return Build("GpuScene.Surface.Resolve",7,false,Resolve) &&
			Build("GpuScene.Surface.ResolveShadow",8,false,ResolveShadow) &&
			Build("GpuScene.Surface.Consume",6,false,Consume) &&
			Build("GpuScene.Surface.ConsumeTextures",8,true,ConsumeTextures);
	}

	bool Add(IRDGBuilder& G,const FDepthFrame& Source,FSurfaceFrame& F) const
	{
		const U32 Pixels = F.Width*F.Height;
		const U64 Rows = (std::min)(Pixels,KSurfaceBatchPixels);
		const U64 Bytes = ReportBytes(F.SampleCount);
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		const auto Scratch = G.CreateTransientBuffer({4*Rows*KSurfaceScratchWords,EUsage::Storage,
			Memory,"Surface.Scratch"});
		F.Report = G.CreateTransientBuffer({Bytes,Usage|EUsage::TransferDst,Memory,"Surface.Report"});
		F.Pixels = G.CreateTransientBuffer({PixelBytes(Pixels),Usage,Memory,"Surface.Pixels"});
		if (!Scratch.IsValid() || !F.Report.IsValid() || !F.Pixels.IsValid()) return false;
		// Reset counters and every exposed diagnostic word, including
		// background positions and absent texture levels. Each full-screen
		// output record is written by exactly one consumer invocation.
		if (!G.AddPass("Surface.Reset",[Report=F.Report,Bytes](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Report,EState::TransferDst);
				return [Report,Bytes](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Report),0,Bytes,0);
				};
			}).IsValid()) return false;

		const auto& Inputs = *Source.Recording->Inputs;
		FKernel Fetch{Resolve,{Inputs.Scene->Table,Inputs.Directory,Inputs.Table,Inputs.Pool,
			Inputs.Tasks,Source.Depth,Scratch},7,1u<<6};
		if (Inputs.Budget.ShadowCasters)
		{
			F.Differentials = G.CreateTransientBuffer({PixelBytes(Pixels),EUsage::Storage,
				Memory,"Surface.Differentials"});
			if (!F.Differentials.IsValid()) return false;
			Fetch.Pipeline = ResolveShadow;
			Fetch.Buffers[7] = F.Differentials;
			Fetch.Count = 8;
			Fetch.Writes |= 1u<<7;
		}
		FKernel Sample{Consume,{Inputs.Scene->Table,Scratch,F.Report,F.Pixels,
			Inputs.Tasks,Source.Depth},6,(1u<<2)|(1u<<3)};
		if (F.TextureSnapshot)
		{
			Sample.Pipeline = ConsumeTextures;
			Sample.Buffers[6] = Inputs.TextureTable;
			Sample.Buffers[7] = Inputs.Feedback;
			Sample.Count = 8;
			Sample.Writes |= 1u<<7;
			Sample.Atlas = Inputs.Atlas;
		}

		auto Work = Source.Recording->Work;
		Work.Base.Inspect = F.Inspect?1u:0u;
		Work.Samples = F.SampleCount;
		Work.HistoryLo = F.FirstPixel;
		Work.HistoryHi = 0;
		// The original raster phase and count fields now delimit a disjoint
		// range of the full screen. Each dependency edge is a separate pass.
		for (Work.Phase=0; Work.Phase<Pixels; Work.Phase+=Work.Base.Count)
		{
			Work.Base.Count = (std::min)(Pixels-Work.Phase,KSurfaceBatchPixels);
			Fetch.Groups = Sample.Groups = (Work.Base.Count+63u)/64u;
			if (!Fetch.Add(G,"Surface.Resolve",Work) || !Sample.Add(G,"Surface.Consume",Work)) return false;
		}
		return true;
	}
};
} // namespace Maho::GpuScene::Detail::Surface
