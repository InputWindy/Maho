/// Material-independent incident energy. Evaluate the sky against the
/// winning surface, then add its irradiance to the post-visibility RGB.
/// See docs/ue_distill/RenderSkyIrradiance.md.
#pragma once

#include "IndirectPublication.h"
#include <GpuScene/IScreenSpaceOcclusion.h>
#include "SurfaceMaterialPublication.h"

namespace Maho::GpuScene::Detail::Indirect
{
using namespace Vertex;

#include "IndirectWork.generated.h"
#include "IndirectSurface.generated.h"
#include "IndirectSurfaceReport.generated.h"
#include "IndirectReport.generated.h"
#include "IndirectIrradiance.generated.h"
#include "IndirectRead.generated.h"
#include "IndirectShadow.generated.h"
#include "IndirectShadowReport.generated.h"
#include "IndirectResult.generated.h"
#include "IndirectPixels.generated.h"
#include "IndirectOcclusionWork.generated.h"
#include "IndirectAo.generated.h"
#include "IndirectShadowTerms.generated.h"
#include "IndirectContact.generated.h"
#include "MaterialGBufferIndirect.generated.h"
#include "MaterialGBufferIndirectAo.generated.h"
#include "MaterialGBufferCompose.generated.h"
#include "MaterialGBufferComposeOcclusion.generated.h"

struct FIndirectWork
{
	U32 SceneLo, SceneHi, GeometryLo, GeometryHi, TextureLo, TextureHi, RevisionLo, RevisionHi;
	U32 View, Width, Height, SkyLo, SkyHi, Present;
	U32 Red, Green, Blue, LowerRed, LowerGreen, LowerBlue, Intensity;
};

static_assert(KIndirectWorkBlockBytes==sizeof(FIndirectWork) && KIndirectWorkBlockBytes==84 &&
	KIndirectWorkOffset_SceneLo==offsetof(FIndirectWork,SceneLo) &&
	KIndirectWorkOffset_SceneHi==offsetof(FIndirectWork,SceneHi) &&
	KIndirectWorkOffset_GeometryLo==offsetof(FIndirectWork,GeometryLo) &&
	KIndirectWorkOffset_GeometryHi==offsetof(FIndirectWork,GeometryHi) &&
	KIndirectWorkOffset_TextureLo==offsetof(FIndirectWork,TextureLo) &&
	KIndirectWorkOffset_TextureHi==offsetof(FIndirectWork,TextureHi) &&
	KIndirectWorkOffset_RevisionLo==offsetof(FIndirectWork,RevisionLo) &&
	KIndirectWorkOffset_RevisionHi==offsetof(FIndirectWork,RevisionHi) &&
	KIndirectWorkOffset_View==offsetof(FIndirectWork,View) &&
	KIndirectWorkOffset_Width==offsetof(FIndirectWork,Width) &&
	KIndirectWorkOffset_Height==offsetof(FIndirectWork,Height) &&
	KIndirectWorkOffset_SkyLo==offsetof(FIndirectWork,SkyLo) &&
	KIndirectWorkOffset_SkyHi==offsetof(FIndirectWork,SkyHi) &&
	KIndirectWorkOffset_Present==offsetof(FIndirectWork,Present) &&
	KIndirectWorkOffset_Red==offsetof(FIndirectWork,Red) &&
	KIndirectWorkOffset_Green==offsetof(FIndirectWork,Green) &&
	KIndirectWorkOffset_Blue==offsetof(FIndirectWork,Blue) &&
	KIndirectWorkOffset_LowerRed==offsetof(FIndirectWork,LowerRed) &&
	KIndirectWorkOffset_LowerGreen==offsetof(FIndirectWork,LowerGreen) &&
	KIndirectWorkOffset_LowerBlue==offsetof(FIndirectWork,LowerBlue) &&
	KIndirectWorkOffset_Intensity==offsetof(FIndirectWork,Intensity));

/// The occlusion-aware push block extends the original prefix with the two
/// enable bits and the bent normal weight. No existing IndirectWork field
/// moves.
struct FIndirectOcclusionWork
{
	FIndirectWork Prefix;
	U32 AoEnabled{}, ContactEnabled{}, BentNormalWeightBits{}, Reserved{};
};

static_assert(KIndirectOcclusionWorkBlockBytes==sizeof(FIndirectOcclusionWork) &&
	KIndirectOcclusionWorkBlockBytes==100 &&
	offsetof(FIndirectOcclusionWork,Prefix)==0 &&
	KIndirectOcclusionWorkOffset_SceneLo==offsetof(FIndirectWork,SceneLo) &&
	KIndirectOcclusionWorkOffset_GeometryLo==offsetof(FIndirectWork,GeometryLo) &&
	KIndirectOcclusionWorkOffset_TextureLo==offsetof(FIndirectWork,TextureLo) &&
	KIndirectOcclusionWorkOffset_RevisionLo==offsetof(FIndirectWork,RevisionLo) &&
	KIndirectOcclusionWorkOffset_View==offsetof(FIndirectWork,View) &&
	KIndirectOcclusionWorkOffset_Width==offsetof(FIndirectWork,Width) &&
	KIndirectOcclusionWorkOffset_Height==offsetof(FIndirectWork,Height) &&
	KIndirectOcclusionWorkOffset_SkyLo==offsetof(FIndirectWork,SkyLo) &&
	KIndirectOcclusionWorkOffset_Present==offsetof(FIndirectWork,Present) &&
	KIndirectOcclusionWorkOffset_Red==offsetof(FIndirectWork,Red) &&
	KIndirectOcclusionWorkOffset_Intensity==offsetof(FIndirectWork,Intensity) &&
	KIndirectOcclusionWorkOffset_AoEnabled==offsetof(FIndirectOcclusionWork,AoEnabled) &&
	KIndirectOcclusionWorkOffset_ContactEnabled==offsetof(FIndirectOcclusionWork,ContactEnabled) &&
	KIndirectOcclusionWorkOffset_BentNormalWeightBits==offsetof(FIndirectOcclusionWork,BentNormalWeightBits) &&
	KIndirectOcclusionWorkOffset_Reserved==offsetof(FIndirectOcclusionWork,Reserved));

static_assert(KIndirectSurfaceBinding==KStorageBufferBindingBase &&
	KIndirectSurfaceReportBinding==KStorageBufferBindingBase+1 && KIndirectReportBinding==KStorageBufferBindingBase+2 &&
	KIndirectIrradianceBinding==KStorageBufferBindingBase+3 && KIndirectReadBinding==KStorageBufferBindingBase &&
	KIndirectShadowBinding==KStorageBufferBindingBase+1 && KIndirectShadowReportBinding==KStorageBufferBindingBase+2 &&
	KIndirectResultBinding==KStorageBufferBindingBase+3 && KIndirectPixelsBinding==KStorageBufferBindingBase+4);
static_assert(KIndirectAoBinding==KStorageBufferBindingBase+4 &&
	KIndirectShadowTermsBinding==KStorageBufferBindingBase+5 &&
	KIndirectContactBinding==KStorageBufferBindingBase+6);
// Material-aware indirect variants keep every pass at or below 8 SSBOs:
// EvaluateMaterial 5, EvaluateMaterialOcclusion 6, ComposeMaterial 6 and
// ComposeMaterialOcclusion 8.
static_assert(KMaterialGBufferIndirectBinding==KStorageBufferBindingBase+4 &&
	KMaterialGBufferIndirectAoBinding==KStorageBufferBindingBase+5 &&
	KMaterialGBufferComposeBinding==KStorageBufferBindingBase+5 &&
	KMaterialGBufferComposeOcclusionBinding==KStorageBufferBindingBase+7 &&
	KMaxStorageBufferBindings>=8 && KMaterialGBufferWords==8);
static_assert(KSurfaceVersion==1 && KSurfaceHeaderWords==32 && KSurfacePixelWords==8 &&
	KDirectVersion==1 && KDirectHeaderWords==32 && KDirectPixelWords==4 &&
	KIndirectVersion==1 && KIndirectHeaderWords==32 && KIndirectPixelWords==4);

struct FIndirectPasses
{
	FRHIComputePipelineHandle Evaluate, Compose, EvaluateOcclusion, ComposeOcclusion;
	FRHIComputePipelineHandle EvaluateMaterial, ComposeMaterial, EvaluateMaterialOcclusion,
		ComposeMaterialOcclusion;

	bool Initialize(IRenderService& Render,IShaderProgramLibrary& Library,std::string& Error)
	{
		const FComputePrograms Build{Render,Library,KIndirectWorkBlockBytes,Error};
		if (!Build("GpuScene.Indirect.Evaluate",4,false,Evaluate) ||
			!Build("GpuScene.Indirect.Compose",5,false,Compose) ||
			!Build("GpuScene.Indirect.EvaluateMaterial",5,false,EvaluateMaterial) ||
			!Build("GpuScene.Indirect.ComposeMaterial",6,false,ComposeMaterial)) return false;
		const FComputePrograms BuildOcclusion{Render,Library,KIndirectOcclusionWorkBlockBytes,Error};
		return BuildOcclusion("GpuScene.Indirect.EvaluateOcclusion",5,false,EvaluateOcclusion) &&
			BuildOcclusion("GpuScene.Indirect.ComposeOcclusion",7,false,ComposeOcclusion) &&
			BuildOcclusion("GpuScene.Indirect.EvaluateMaterialOcclusion",6,false,EvaluateMaterialOcclusion) &&
			BuildOcclusion("GpuScene.Indirect.ComposeMaterialOcclusion",8,false,ComposeMaterialOcclusion);
	}

	bool Add(IRDGBuilder& G,const FSurfaceFrame& Receiver,const FDirectFrame& Visible,
		FIndirectFrame& F) const
	{
		return AddInternal(G,Receiver,Visible,F,nullptr,nullptr);
	}

	bool AddWithOcclusion(IRDGBuilder& G,const FSurfaceFrame& Receiver,const FDirectFrame& Visible,
		const FScreenSpaceOcclusionFrame& Occlusion,FIndirectFrame& F) const
	{
		return AddInternal(G,Receiver,Visible,F,&Occlusion,nullptr);
	}

	bool AddWithMaterial(IRDGBuilder& G,const FSurfaceFrame& Receiver,const FDirectFrame& Visible,
		const FMaterialGBufferFrame& Material,FIndirectFrame& F) const
	{
		return AddInternal(G,Receiver,Visible,F,nullptr,&Material);
	}

	bool AddWithMaterialOcclusion(IRDGBuilder& G,const FSurfaceFrame& Receiver,const FDirectFrame& Visible,
		const FScreenSpaceOcclusionFrame& Occlusion,const FMaterialGBufferFrame& Material,
		FIndirectFrame& F) const
	{
		return AddInternal(G,Receiver,Visible,F,&Occlusion,&Material);
	}

private:
	bool AddInternal(IRDGBuilder& G,const FSurfaceFrame& Receiver,const FDirectFrame& Visible,
		FIndirectFrame& F,const FScreenSpaceOcclusionFrame* Occlusion,
		const FMaterialGBufferFrame* Material) const
	{
		const bool UseAo = Occlusion && Occlusion->Desc.Gtao.Enabled;
		const bool UseContact = Occlusion && Occlusion->Desc.ContactShadows.Enabled;
		const U32 Pixels = F.Width*F.Height;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		F.Report = G.CreateTransientBuffer({ReportBytes,Usage|EUsage::TransferDst,Memory,"Indirect.Report"});
		F.Irradiance = G.CreateTransientBuffer({PixelBytes(Pixels),Usage,Memory,"Indirect.Irradiance"});
		F.Pixels = G.CreateTransientBuffer({PixelBytes(Pixels),Usage,Memory,"Indirect.Pixels"});
		if (!F.Report.IsValid() || !F.Irradiance.IsValid() || !F.Pixels.IsValid()) return false;
		// Both full-size buffers are overwritten, including uncovered pixels.
		if (!G.AddPass("Indirect.Reset",[Report=F.Report](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Report,EState::TransferDst);
				return [Report](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Report),0,ReportBytes,0);
				};
			}).IsValid()) return false;

		const auto P = F.Sky.Parameters();
		const FIndirectWork Work{Lo(F.SceneSnapshot),Hi(F.SceneSnapshot),Lo(F.GeometrySnapshot),Hi(F.GeometrySnapshot),
			Lo(F.TextureSnapshot),Hi(F.TextureSnapshot),Lo(F.Revision),Hi(F.Revision),
			F.View,F.Width,F.Height,Lo(F.Sky.Revision),Hi(F.Sky.Revision),F.Sky.Present?1u:0u,
			P[0],P[1],P[2],P[3],P[4],P[5],P[6]};
		const FIndirectOcclusionWork OcclusionWork{Work,UseAo?1u:0u,UseContact?1u:0u,
			Bits(Occlusion?Occlusion->Desc.Gtao.BentNormalWeight:0.0f),0u};
		const U32 Groups = (Pixels+63u)/64u;
		if (Material)
		{
			if (!Material->GBuffer.IsValid()) return false;
			if (UseAo)
			{
				const FKernel Sky{EvaluateMaterialOcclusion,
					{Receiver.Pixels,Receiver.Report,F.Report,F.Irradiance,Occlusion->AoPixels,Material->GBuffer},
					6,(1u<<2)|(1u<<3),{},{},Groups};
				if (!Sky.Add(G,"Indirect.EvaluateMaterial",OcclusionWork)) return false;
			}
			else
			{
				const FKernel Sky{EvaluateMaterial,
					{Receiver.Pixels,Receiver.Report,F.Report,F.Irradiance,Material->GBuffer},
					5,(1u<<2)|(1u<<3),{},{},Groups};
				if (!Sky.Add(G,"Indirect.EvaluateMaterial",Work)) return false;
			}
			if (UseContact)
			{
				const FKernel Sum{ComposeMaterialOcclusion,
					{F.Irradiance,Visible.ShadowPixels,Visible.ShadowReport,F.Report,F.Pixels,
					 Visible.ShadowTerms,Occlusion->ContactPixels,Material->GBuffer},
					8,(1u<<3)|(1u<<4),{},{},Groups};
				return Sum.Add(G,"Indirect.ComposeMaterial",OcclusionWork);
			}
			const FKernel Sum{ComposeMaterial,
				{F.Irradiance,Visible.ShadowPixels,Visible.ShadowReport,F.Report,F.Pixels,Material->GBuffer},
				6,(1u<<3)|(1u<<4),{},{},Groups};
			return Sum.Add(G,"Indirect.ComposeMaterial",Work);
		}
		if (UseAo)
		{
			const FKernel Sky{EvaluateOcclusion,
				{Receiver.Pixels,Receiver.Report,F.Report,F.Irradiance,Occlusion->AoPixels},
				5,(1u<<2)|(1u<<3),{},{},Groups};
			if (!Sky.Add(G,"Indirect.Evaluate",OcclusionWork)) return false;
		}
		else
		{
			const FKernel Sky{Evaluate,{Receiver.Pixels,Receiver.Report,F.Report,F.Irradiance},
				4,(1u<<2)|(1u<<3),{},{},Groups};
			if (!Sky.Add(G,"Indirect.Evaluate",Work)) return false;
		}
		if (UseContact)
		{
			const FKernel Sum{ComposeOcclusion,
				{F.Irradiance,Visible.ShadowPixels,Visible.ShadowReport,F.Report,F.Pixels,
				 Visible.ShadowTerms,Occlusion->ContactPixels},
				7,(1u<<3)|(1u<<4),{},{},Groups};
			return Sum.Add(G,"Indirect.Compose",OcclusionWork);
		}
		const FKernel Sum{Compose,{F.Irradiance,Visible.ShadowPixels,Visible.ShadowReport,F.Report,F.Pixels},
			5,(1u<<3)|(1u<<4),{},{},Groups};
		return Sum.Add(G,"Indirect.Compose",Work);
	}
};
} // namespace Maho::GpuScene::Detail::Indirect
