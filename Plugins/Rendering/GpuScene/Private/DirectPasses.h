/// Per-receiver inputs from the immutable grid and full surface buffer.
/// UE DeferredLightingCommon.ush:538-580. See RenderDirectLighting.md
/// and RenderShadowRays.md for the per-light query and composition.
#pragma once

#include "DirectPublication.h"
#include "VirtualShadowMap.h"
#include "SurfaceMaterialPublication.h"
#include "VsmLocalLight.h"

namespace Maho::GpuScene::Detail::Direct
{
using namespace Vertex;

#include "DirectSurface.generated.h"
#include "LightTable.generated.h"
#include "DirectGrid.generated.h"
#include "DirectSurfaceReport.generated.h"
#include "DirectReport.generated.h"
#include "DirectTerms.generated.h"
#include "DirectRead.generated.h"
#include "DirectPixels.generated.h"
#include "DirectResult.generated.h"
#include "ShadowDifferentials.generated.h"
#include "ShadowOutput.generated.h"
#include "ShadowQueue.generated.h"
#include "ShadowTarget.generated.h"
#include "ShadowRead.generated.h"
#include "MaterialGBufferDirect.generated.h"
#include "MaterialGBufferPrepare.generated.h"
#include "MaterialGBufferShadow.generated.h"

static_assert(KDirectSurfaceBinding==KStorageBufferBindingBase &&
	KLightTableBinding==KStorageBufferBindingBase+1 && KDirectGridBinding==KStorageBufferBindingBase+2 &&
	KDirectSurfaceReportBinding==KStorageBufferBindingBase+3 && KDirectReportBinding==KStorageBufferBindingBase+4 &&
	KDirectTermsBinding==KStorageBufferBindingBase+5 && KDirectReadBinding==KStorageBufferBindingBase &&
	KDirectPixelsBinding==KStorageBufferBindingBase+1 && KDirectResultBinding==KStorageBufferBindingBase+2);
static_assert(KSurfaceVersion==1 && KSurfaceHeaderWords==32 && KSurfacePixelWords==8 &&
	KLightGridVersion==1 && KLightGridHeaderWords==32 && KLightTileSize==16 && KLightTileWords==10 &&
	KLightGridEntryWords==4 && KLightVersion==1 && KLightWords==36 && KDirectVersion==1 &&
	KDirectHeaderWords==32 && KDirectTermWords==8 && KDirectPixelWords==4 && sizeof(Lights::FGridWork)==128);

static_assert(KShadowDifferentialsBinding==KStorageBufferBindingBase+6 &&
	KShadowOutputBinding==KStorageBufferBindingBase+7 && KShadowQueueBinding==KStorageBufferBindingBase+4 &&
	KShadowTargetBinding==KStorageBufferBindingBase+5 && KShadowReadBinding==KStorageBufferBindingBase+6);
// Material-aware direct passes: EvaluateMaterial binds the compact GBuffer at
// 18 (7 SSBOs), ApplyMaterial at 19 (8 SSBOs) and PrepareMaterial reuses the
// Direct.Terms slot at 17 so it stays at the 8 SSBO ceiling.
static_assert(KMaterialGBufferDirectBinding==KStorageBufferBindingBase+6 &&
	KMaterialGBufferPrepareBinding==KStorageBufferBindingBase+5 &&
	KMaterialGBufferShadowBinding==KStorageBufferBindingBase+7 &&
	KMaxStorageBufferBindings>=8 && KMaterialGBufferWords==8);
static_assert(KShadowHeaderWords==32 && KShadowWitnessWords==32 && KShadowMaxWitnesses==1024 &&
	KShadowLightWords==12 && KShadowPixelWords==15 && KSurfaceDifferentialWords==8 &&
	KViewVersion==1 && KViewHeaderWords==32 && KViewDemandWords==12 && KMaxWords/KRow<=(1u<<25));

struct FDirectPasses
{
	FRHIComputePipelineHandle Evaluate, Consume, Prepare, Trace, TraceTextures, Apply;
	FRHIComputePipelineHandle EvaluateMaterial, PrepareMaterial, ApplyMaterial;
	FVirtualShadowMap Virtual;
	FVsmLocal Local;

	bool Initialize(IRenderService& Render,IShaderProgramLibrary& Library,bool Shadows,bool UseVsm,
		bool LocalVsm,std::string& Error)
	{
		// LightGridPasses pins every offset against the same push block.
		const FComputePrograms Build{Render,Library,sizeof(Lights::FGridWork),Error};
		if (!Build("GpuScene.Direct.Consume",3,false,Consume)) return false;
		if (!Shadows)
			return Build("GpuScene.Direct.Evaluate",6,false,Evaluate) &&
				Build("GpuScene.Direct.EvaluateMaterial",7,false,EvaluateMaterial);
		// The material shadow path evaluates the unoccluded PBR terms through
		// EvaluateMaterial before PrepareMaterial records the request bitmap.
		return Build("GpuScene.Direct.EvaluateMaterial",7,false,EvaluateMaterial) &&
			Build("GpuScene.Shadow.Prepare",8,false,Prepare) &&
			Build("GpuScene.Shadow.PrepareMaterial",8,false,PrepareMaterial) &&
			(UseVsm ? Virtual.Initialize(Build) :
				(LocalVsm || (Build("GpuScene.Shadow.Trace",6,false,Trace) &&
				 Build("GpuScene.Shadow.TraceTextures",8,true,TraceTextures)))) &&
			(!LocalVsm || Local.Initialize(Build)) &&
			Build("GpuScene.Shadow.Apply",7,false,Apply) &&
			Build("GpuScene.Shadow.ApplyMaterial",8,false,ApplyMaterial);
	}

	bool Add(IRDGBuilder& G,const FLightGridFrame& Grid,const FSurfaceFrame& Receiver,
		bool Shadows,FDirectFrame& F,const FVirtualShadowMapCache& VsmCache,
		const FVsmInvalidations& VsmInvalidations,const FVsmLocalCache& LocalCache,
		const FVertexDeformFrame* Deform=nullptr,bool Material=false,
		const FMaterialGBufferFrame* MaterialFrame=nullptr) const
	{
		const U32 Pixels = F.Width*F.Height;
		const auto& Inputs = *Grid.Recording->Source->Inputs;
		// Local-only shadow mode (no directional Pages) skips both the
		// directional VSM project and the ray trace. Neither producer exists to
		// publish the caster count in the shared visibility header, so the
		// reset pass writes the exact scene count the host already knows.
		const bool LocalOnly = F.Vsm.Budget.LocalLightShadows && F.Vsm.Budget.LocalPages!=0 &&
			!F.Vsm.Budget.Pages;
		const bool LocalVsm = F.Vsm.Budget.LocalLightShadows && F.Vsm.Budget.LocalPages!=0;
		const U32 Casters = Inputs.Scene->Casters;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		F.Report = G.CreateTransientBuffer({ReportBytes,Usage|EUsage::TransferDst,Memory,"Direct.Report"});
		F.Terms = G.CreateTransientBuffer({TermBytes(Pixels),Usage,Memory,"Direct.Terms"});
		F.Pixels = G.CreateTransientBuffer({PixelBytes(Pixels),Usage,Memory,"Direct.Pixels"});
		if (!F.Report.IsValid() || !F.Terms.IsValid() || !F.Pixels.IsValid()) return false;
		if (Shadows)
		{
			F.Shadow = G.CreateTransientBuffer({ShadowBytes(F),Usage|EUsage::TransferDst,Memory,"Shadow.Visibility"});
			F.ShadowReport = G.CreateTransientBuffer({ReportBytes,Usage|EUsage::TransferDst,Memory,"Shadow.Report"});
			F.ShadowTerms = G.CreateTransientBuffer({TermBytes(Pixels),Usage,Memory,"Shadow.Terms"});
			F.ShadowPixels = G.CreateTransientBuffer({PixelBytes(Pixels),Usage,Memory,"Shadow.Pixels"});
			if (!F.Shadow.IsValid() || !F.ShadowReport.IsValid() ||
				!F.ShadowTerms.IsValid() || !F.ShadowPixels.IsValid()) return false;
		}
		// The packed light and pixel records are fully overwritten by
		// Prepare. Reset only counters and any exposed witness window.
		const U64 Prefix = 4*ShadowWords(0,0,F.Inspect);
		const std::array Targets{F.Report,F.ShadowReport,F.Shadow};
		if (!G.AddPass("Direct.Reset",[=](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				for (auto H : Targets) if (H.IsValid()) B.WriteBuffer(H,EState::TransferDst);
				return [=](const FRDGPassContext& C)
				{
					for (auto H : Targets)
						if (H.IsValid()) C.CommandList.FillBuffer(C.GetRHIBuffer(H),0,
							H==Targets[2]?Prefix:ReportBytes,0);
					if (LocalOnly)
						C.CommandList.FillBuffer(C.GetRHIBuffer(Targets[2]),22u*4u,4u,Casters);
				};
			}).IsValid()) return false;

		// Use the exact projection constants from the producer. Inspection
		// only controls export. Both stages write every pixel on every frame.
		auto Work = Grid.Recording->Work;
		Work.Inspect = F.Inspect?1u:0u;
		const U32 Groups = (Pixels+63u)/64u;
		if (Material)
		{
			// Material path. EvaluateMaterial owns the unoccluded PBR terms and
			// the Direct report in both modes. When shadows are enabled
			// PrepareMaterial records the request bitmap from the same PBR
			// response (without touching DirectTerms/DirectReport counts) and
			// ApplyMaterial applies the per-slot 16-bit occlusion to the
			// surface term while leaving foliage transmission on its own
			// documented contract boundary.
			if (!MaterialFrame || !MaterialFrame->GBuffer.IsValid()) return false;
			const FKernel Incident{EvaluateMaterial,
				{Receiver.Pixels,Grid.Table,Grid.Grid,Receiver.Report,F.Report,F.Terms,MaterialFrame->GBuffer},
				7,(1u<<4)|(1u<<5),{},{},Groups};
			const FKernel Sum{Consume,{F.Terms,F.Pixels,F.Report},3,(1u<<1)|(1u<<2),{},{},Groups};
			if (!Shadows)
				return Incident.Add(G,"Direct.EvaluateMaterial",Work) && Sum.Add(G,"Direct.Consume",Work);
			const FKernel PrepareKernel{PrepareMaterial,
				{Receiver.Pixels,Grid.Table,Grid.Grid,Receiver.Report,F.Report,MaterialFrame->GBuffer,
				 Receiver.Differentials,F.Shadow},
				8,(1u<<4)|(1u<<7),{},{},((std::max)(Pixels,F.HighWater)+63u)/64u};
			const auto& MaterialInputs = *Grid.Recording->Source->Inputs;
			FKernel Rays{Trace,{MaterialInputs.Scene->Table,MaterialInputs.Directory,MaterialInputs.Table,
				MaterialInputs.Pool,MaterialInputs.Culling,F.Shadow},6,1u<<5,{},{},Groups};
			if (F.TextureSnapshot)
			{
				Rays.Pipeline = TraceTextures;
				Rays.Buffers[6] = MaterialInputs.TextureTable;
				Rays.Buffers[7] = MaterialInputs.Feedback;
				Rays.Count = 8;
				Rays.Writes |= 1u<<7;
				Rays.Atlas = MaterialInputs.Atlas;
			}
			const FKernel Visible{ApplyMaterial,
				{Receiver.Pixels,Grid.Table,Grid.Grid,Receiver.Report,F.ShadowReport,F.ShadowTerms,F.Shadow,
				 MaterialFrame->GBuffer},8,(1u<<4)|(1u<<5),{},{},Groups};
			const FKernel Final{Consume,{F.ShadowTerms,F.ShadowPixels,F.ShadowReport},3,(1u<<1)|(1u<<2),{},{},Groups};
			return Incident.Add(G,"Direct.EvaluateMaterial",Work) &&
				PrepareKernel.Add(G,"Shadow.PrepareMaterial",Work) && Sum.Add(G,"Direct.Consume",Work) &&
				(F.Vsm.Budget.Pages
					? Virtual.Add(G,MaterialInputs,Work,F,VsmCache,VsmInvalidations,Deform)
					: (LocalVsm || Rays.Add(G,"Shadow.Trace",Work))) &&
				// Local Point/Spot VSM runs after the directional producer and
				// before Shadow.ApplyMaterial consumes the shared visibility buffer.
				(!LocalVsm || Local.Add(G,MaterialInputs,Grid.Table,Work,F,LocalCache)) &&
				Visible.Add(G,"Shadow.ApplyMaterial",Work) && Final.Add(G,"Shadow.Consume",Work);
		}
		FKernel Incident{Evaluate,{Receiver.Pixels,Grid.Table,Grid.Grid,Receiver.Report,F.Report,F.Terms},
			6,(1u<<4)|(1u<<5),{},{},Groups};
		const FKernel Sum{Consume,{F.Terms,F.Pixels,F.Report},3,(1u<<1)|(1u<<2),{},{},Groups};
		if (!Shadows) return Incident.Add(G,"Direct.Evaluate",Work) && Sum.Add(G,"Direct.Consume",Work);

		// The two evaluations share the exact same tiled domain, light
		// publication, receiver and camera. Apply repeats the light loop
		// and uses this light's bit before adding each RGB contribution.
		FKernel Visible = Incident;
		Visible.Pipeline = Apply;
		Visible.Buffers[4] = F.ShadowReport;
		Visible.Buffers[5] = F.ShadowTerms;
		Visible.Buffers[6] = F.Shadow;
		Visible.Count = 7;
		Incident.Pipeline = Prepare;
		Incident.Buffers[6] = Receiver.Differentials;
		Incident.Buffers[7] = F.Shadow;
		Incident.Writes |= 1u<<7;
		Incident.Count = 8;
		Incident.Groups = ((std::max)(Pixels,F.HighWater)+63u)/64u;

		FKernel Rays{Trace,{Inputs.Scene->Table,Inputs.Directory,Inputs.Table,Inputs.Pool,Inputs.Culling,F.Shadow},
			6,1u<<5,{},{},Groups};
		if (F.TextureSnapshot)
		{
			Rays.Pipeline = TraceTextures;
			Rays.Buffers[6] = Inputs.TextureTable;
			Rays.Buffers[7] = Inputs.Feedback;
			Rays.Count = 8;
			Rays.Writes |= 1u<<7;
			Rays.Atlas = Inputs.Atlas;
		}
		const FKernel Final{Consume,{F.ShadowTerms,F.ShadowPixels,F.ShadowReport},3,(1u<<1)|(1u<<2),{},{},Groups};
		const auto Producer = [&]() -> bool
		{
			if (F.Vsm.Budget.Pages) return Virtual.Add(G,Inputs,Work,F,VsmCache,VsmInvalidations,Deform);
			// Local-only shadow mode must not fall back to ray tracing.
			if (LocalVsm) return true;
			return Rays.Add(G,"Shadow.Trace",Work);
		};
		return Incident.Add(G,"Shadow.Prepare",Work) && Sum.Add(G,"Direct.Consume",Work) &&
			Producer() &&
			// Local Point/Spot VSM runs after the directional producer and
			// before Shadow.Apply consumes the shared visibility buffer.
			(!LocalVsm || Local.Add(G,Inputs,Grid.Table,Work,F,LocalCache)) &&
			Visible.Add(G,"Shadow.Apply",Work) &&
			Final.Add(G,"Shadow.Consume",Work);
	}
};
} // namespace Maho::GpuScene::Detail::Direct
