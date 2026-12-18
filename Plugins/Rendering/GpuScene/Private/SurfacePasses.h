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
#include "SurfaceArgs.generated.h"
#include "Surface2Report.generated.h"
#include "Surface2Pixels.generated.h"
#include "SurfaceRecordCompact.generated.h"
#include "SurfaceSourceAlt.generated.h"
#include "SurfaceShadowCompact.generated.h"
#include "SurfaceShadowGeometry.generated.h"
#include "SurfaceTextureTable.generated.h"
#include "SurfaceTextureFeedback.generated.h"
#include "SurfaceRecord.generated.h"

static_assert(KSurfaceSourceBinding==KStorageBufferBindingBase+5 &&
	KSurfaceScratchBinding==KStorageBufferBindingBase+6 && KSurfaceReadBinding==KStorageBufferBindingBase+1 &&
	KSurfaceDifferentialsBinding==KStorageBufferBindingBase+7 && KSurfaceDifferentialWords==KSurfacePixelWords &&
	KSurfaceReportBinding==KStorageBufferBindingBase+2 && KSurfacePixelsBinding==KStorageBufferBindingBase+3 &&
	KVertexTasksBinding==KStorageBufferBindingBase+4 && KMaxStorageBufferBindings>=8);
static_assert(KSurfaceArgsBinding==KStorageBufferBindingBase+0 &&
	KSurface2ReportBinding==KStorageBufferBindingBase+1 && KSurface2PixelsBinding==KStorageBufferBindingBase+2 &&
	KSurfaceRecordCompactBinding==KStorageBufferBindingBase+3 && KSurfaceSourceAltBinding==KStorageBufferBindingBase+4 &&
	KSurfaceTextureTableBinding==KStorageBufferBindingBase+3 &&
	KSurfaceTextureFeedbackBinding==KStorageBufferBindingBase+4 &&
	KSurfaceRecordBinding==KStorageBufferBindingBase+6 &&
	KSurfaceShadowCompactBinding==KStorageBufferBindingBase+6 &&
	KSurfaceShadowGeometryBinding==KStorageBufferBindingBase+7);
static_assert(KSurfaceVersion==1 && KSurfaceHeaderWords==32 && KSurfacePixelWords==8 &&
	KSurfaceScratchWords==128 && KSurfaceRoleWords==24 && KSurfaceSampleWords==320 &&
	KSurfaceRecordHeaderWords==16 && KSurfaceRecordWords==16 &&
	KSurfaceRecordCompactBlockBytes==4*KSurfaceRecordHeaderWords &&
	KSurfaceRecordBlockBytes==4*KSurfaceRecordHeaderWords &&
	KTextureRoles==8 && KDepthVersion==2 && KDepthHeaderWords==32 && KVisibilityWords==2 &&
	KDepthPushBytes==128 && KVertexVersion==1 && KVertexHeaderWords==16 && KVertexTaskWords==16);
static_assert(ReportBytes(KSurfaceMaxSamples)<=4ull*KMaxWords &&
	U64(KSurfaceBatchPixels)*KSurfaceScratchWords<=KMaxWords &&
	U64(KMaxWords/KSurfacePixelWords)*KSurfaceRecordWords<=UINT32_MAX &&
	KMaxWords/KSurfacePixelWords<=UINT32_MAX/(2*KTextureRoles));

/// Production compute launch. Unlike FKernel a buffer can be both read and
/// written in one pass (Geometry reads the compact header/index it fills),
/// and the same indirect argument buffer drives every covered dispatch.
struct FSurfaceKernel
{
	FRHIComputePipelineHandle Pipeline;
	std::array<FRDGBufferHandle,8> Buffers{};
	U32 Count{}, Writes{}, ReadWrites{};
	FRDGBufferHandle Indirect;
	FRDGTextureHandle Atlas;
	U32 Groups = 1;

	template<class T>
	bool Add(IRDGBuilder& G,std::string_view Name,T Work) const
	{
		return G.AddPass(Name,[*this,Work](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			for (U32 I=0; I<Count; ++I)
			{
				if (ReadWrites&(1u<<I))
				{
					P.ReadBuffer(Buffers[I],ERHIBufferState::Undefined);
					P.WriteBuffer(Buffers[I]);
				}
				else if (Writes&(1u<<I)) P.WriteBuffer(Buffers[I]);
				else P.ReadBuffer(Buffers[I]);
			}
			if (Indirect.IsValid()) P.ReadBuffer(Indirect,EState::IndirectRead);
			if (Atlas.IsValid()) P.ReadTexture(Atlas);
			return [*this,Work](const FRDGPassContext& C)
			{
				auto& L=C.CommandList;
				L.BindComputePipeline(Pipeline);
				L.PushComputeConstants(Pipeline,0,sizeof(T),&Work);
				for (U32 I=0; I<Count; ++I) L.BindStorageBuffer(I,C.GetRHIBuffer(Buffers[I]));
				if (Atlas.IsValid()) L.BindSampledTexture(0,C.GetRHITexture(Atlas),ERHISamplerType::NearestClamp);
				if (Indirect.IsValid()) L.DispatchIndirect(C.GetRHIBuffer(Indirect),0);
				else
				{
					const auto D=DispatchSize(Groups);
					L.Dispatch(D[0],D[1],D[2]);
				}
			};
		}).IsValid();
	}
};

struct FSurfacePasses
{
	FRHIComputePipelineHandle Resolve, ResolveShadow, Consume, ConsumeTextures;
	FRHIComputePipelineHandle Compact, CompactShadow, Geometry, GeometryShadow, Shade, ShadeTextures;

	bool Initialize(IRenderService& Render,IShaderProgramLibrary& Library,std::string& Error)
	{
		// DepthPasses pins every field of FDepthWork to the shared push block.
		const FComputePrograms Build{Render,Library,KDepthPushBytes,Error};
		return Build("GpuScene.Surface.Resolve",7,false,Resolve) &&
			Build("GpuScene.Surface.ResolveShadow",8,false,ResolveShadow) &&
			Build("GpuScene.Surface.Consume",6,false,Consume) &&
			Build("GpuScene.Surface.ConsumeTextures",8,true,ConsumeTextures) &&
			Build("GpuScene.Surface.Compact",6,false,Compact) &&
			Build("GpuScene.Surface.CompactShadow",7,false,CompactShadow) &&
			Build("GpuScene.Surface.Geometry",7,false,Geometry) &&
			Build("GpuScene.Surface.GeometryShadow",8,false,GeometryShadow) &&
			Build("GpuScene.Surface.Shade",5,false,Shade) &&
			Build("GpuScene.Surface.ShadeTextures",7,true,ShadeTextures);
	}

	bool Add(IRDGBuilder& G,const FDepthFrame& Source,FSurfaceFrame& F) const
	{
		const U32 Pixels = F.Width*F.Height;
		const U64 Bytes = ReportBytes(F.SampleCount);
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		F.Report = G.CreateTransientBuffer({Bytes,Usage|EUsage::TransferDst,Memory,"Surface.Report"});
		F.Pixels = G.CreateTransientBuffer({PixelBytes(Pixels),Usage,Memory,"Surface.Pixels"});
		if (!F.Report.IsValid() || !F.Pixels.IsValid()) return false;
		const auto& Inputs = *Source.Recording->Inputs;
		const bool Shadow = Inputs.Budget.ShadowCasters;
		if (Shadow)
		{
			F.Differentials = G.CreateTransientBuffer({PixelBytes(Pixels),EUsage::Storage|EUsage::TransferSrc,
				Memory,"Surface.Differentials"});
			if (!F.Differentials.IsValid()) return false;
		}
		auto Work = Source.Recording->Work;
		Work.Base.Inspect = F.Inspect?1u:0u;
		Work.Samples = F.SampleCount;
		Work.HistoryLo = F.FirstPixel;
		Work.HistoryHi = 0;

		if (F.Inspect)
		{
			const U64 Rows = (std::min)(Pixels,KSurfaceBatchPixels);
			const auto Scratch = G.CreateTransientBuffer({4*Rows*KSurfaceScratchWords,EUsage::Storage,
				Memory,"Surface.Scratch"});
			if (!Scratch.IsValid()) return false;
			if (!G.AddPass("Surface.Reset",[Report=F.Report,Bytes](IRDGPassBuilder& B)->FRDGExecuteFn
				{
					B.WriteBuffer(Report,EState::TransferDst);
					return [Report,Bytes](const FRDGPassContext& C)
					{
						C.CommandList.FillBuffer(C.GetRHIBuffer(Report),0,Bytes,0);
					};
				}).IsValid()) return false;
			FKernel Fetch{Resolve,{Inputs.Scene->Table,Inputs.Directory,Inputs.Table,Inputs.Pool,
				Inputs.Tasks,Source.Depth,Scratch},7,1u<<6};
			if (Shadow)
			{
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

		// Production: the compact list is the only per-covered-pixel state
		// shared between geometry and the texture consumer. Its capacity is
		// the view's pixel capacity, never the 65536-pixel batch limit.
		const U64 RecordWords = KSurfaceRecordHeaderWords + U64(Pixels)*KSurfaceRecordWords;
		const auto Args = G.CreateTransientBuffer({16,EUsage::Storage|EUsage::Indirect|EUsage::TransferDst,
			Memory,"Surface.Args"});
		const auto Record = G.CreateTransientBuffer({4*RecordWords,EUsage::Storage|EUsage::TransferDst,
			Memory,"Surface.Records"});
		if (!Args.IsValid() || !Record.IsValid()) return false;
		if (!G.AddPass("Surface.Reset",[Report=F.Report,Args,Record,Bytes](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Report,EState::TransferDst);
				B.WriteBuffer(Args,EState::TransferDst);
				B.WriteBuffer(Record,EState::TransferDst);
				return [Report,Args,Record,Bytes](const FRDGPassContext& C)
				{
					auto& L=C.CommandList;
					L.FillBuffer(C.GetRHIBuffer(Report),0,Bytes,0);
					L.FillBuffer(C.GetRHIBuffer(Args),0,16,0);
					L.FillBuffer(C.GetRHIBuffer(Args),8,4,1);
					L.FillBuffer(C.GetRHIBuffer(Record),0,4*KSurfaceRecordHeaderWords,0);
				};
			}).IsValid()) return false;

		Work.Base.Inspect = 0u;
		Work.Samples = 0u;
		Work.HistoryLo = 0u;
		Work.HistoryHi = 0u;
		Work.Phase = 0u;
		Work.Base.Count = Pixels;

		FSurfaceKernel CompactKernel;
		CompactKernel.Pipeline = Shadow?CompactShadow:Compact;
		CompactKernel.Buffers[0] = Args;
		CompactKernel.Buffers[1] = F.Report;
		CompactKernel.Buffers[2] = F.Pixels;
		CompactKernel.Buffers[3] = Record;
		CompactKernel.Buffers[4] = Inputs.Tasks;
		CompactKernel.Buffers[5] = Source.Depth;
		CompactKernel.Count = Shadow?7u:6u;
		if (Shadow) CompactKernel.Buffers[6] = F.Differentials;
		CompactKernel.Writes = (1u<<0)|(1u<<1)|(1u<<2)|(1u<<3)|(Shadow?(1u<<6):0u);
		CompactKernel.ReadWrites = (1u<<0)|(1u<<3);
		CompactKernel.Groups = (Pixels+63u)/64u;
		if (!CompactKernel.Add(G,"Surface.Compact",Work)) return false;

		FSurfaceKernel GeometryKernel;
		GeometryKernel.Pipeline = Shadow?GeometryShadow:Geometry;
		GeometryKernel.Buffers[0] = Inputs.Scene->Table;
		GeometryKernel.Buffers[1] = Inputs.Directory;
		GeometryKernel.Buffers[2] = Inputs.Table;
		GeometryKernel.Buffers[3] = Inputs.Pool;
		GeometryKernel.Buffers[4] = Inputs.Tasks;
		GeometryKernel.Buffers[5] = Source.Depth;
		GeometryKernel.Buffers[6] = Record;
		GeometryKernel.Count = Shadow?8u:7u;
		if (Shadow) GeometryKernel.Buffers[7] = F.Differentials;
		GeometryKernel.ReadWrites = 1u<<6;
		if (Shadow) GeometryKernel.Writes = 1u<<7;
		GeometryKernel.Indirect = Args;
		if (!GeometryKernel.Add(G,"Surface.Geometry",Work)) return false;

		FSurfaceKernel ShadeKernel;
		ShadeKernel.Buffers[0] = Inputs.Scene->Table;
		ShadeKernel.Buffers[1] = F.Report;
		ShadeKernel.Buffers[2] = F.Pixels;
		ShadeKernel.Indirect = Args;
		if (F.TextureSnapshot)
		{
			ShadeKernel.Pipeline = ShadeTextures;
			ShadeKernel.Buffers[3] = Inputs.TextureTable;
			ShadeKernel.Buffers[4] = Inputs.Feedback;
			ShadeKernel.Buffers[5] = Source.Depth;
			ShadeKernel.Buffers[6] = Record;
			ShadeKernel.Count = 7;
			ShadeKernel.Writes = (1u<<1)|(1u<<2)|(1u<<4);
			ShadeKernel.Atlas = Inputs.Atlas;
		}
		else
		{
			ShadeKernel.Pipeline = Shade;
			ShadeKernel.Buffers[3] = Record;
			ShadeKernel.Buffers[4] = Source.Depth;
			ShadeKernel.Count = 5;
			ShadeKernel.Writes = (1u<<1)|(1u<<2);
		}
		if (!ShadeKernel.Add(G,"Surface.Shade",Work)) return false;
		return true;
	}
};
} // namespace Maho::GpuScene::Detail::Surface
