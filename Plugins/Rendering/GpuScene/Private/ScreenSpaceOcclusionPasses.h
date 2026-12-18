/// Graph bindings for GTAO, spatial denoise and contact shadows. The camera
/// basis, projection and jitter come from the depth publication that produced
/// the consumed visibility, never from a second camera transform.
#pragma once

#include "ScreenSpaceOcclusionPublication.h"
#include "VertexDispatch.h"

#include <algorithm>

namespace Maho::GpuScene::Detail::Occlusion
{
using namespace Vertex;

#include "GtaoWork.generated.h"
#include "ContactShadowWork.generated.h"
#include "OcclusionDepth.generated.h"
#include "OcclusionPyramid.generated.h"
#include "OcclusionSurface.generated.h"
#include "OcclusionReport.generated.h"
#include "OcclusionAoOut.generated.h"
#include "OcclusionDenoiseSurface.generated.h"
#include "OcclusionDenoiseIn.generated.h"
#include "OcclusionContactOut.generated.h"
#include "OcclusionLightGrid.generated.h"
#include "LightTable.generated.h"

struct FGtaoWork
{
	U32 Width{}, Height{}, PyramidLevels{}, NumDirections{};
	U32 NumSteps{}, FilterRadius{}, FrameIndex{}, Flags{};
	float RightX{}, RightY{}, RightZ{}, ScaleX{};
	float UpX{}, UpY{}, UpZ{}, ScaleY{};
	float ForwardX{}, ForwardY{}, ForwardZ{};
	U32 PackedJitter{};
	float DepthA{}, DepthB{}, WorldRadius{}, Thickness{};
	float Power{}, Intensity{}, InvFadeRadius{}, FadeBias{};
	float FadeDistance{}, MaxPixelRadius{}, BentNormalWeight{};
	U32 View{};
};

struct FContactShadowWork
{
	U32 Width{}, Height{}, NumSteps{}, FrameIndex{};
	U32 HighWater{}, Live{}, TileCapacity{}, View{};
	float RightX{}, RightY{}, RightZ{}, ScaleX{};
	float UpX{}, UpY{}, UpZ{}, ScaleY{};
	float ForwardX{}, ForwardY{}, ForwardZ{};
	U32 PackedJitter{};
	float DepthA{}, DepthB{}, RayLength{}, CompareToleranceScale{};
	float SurfaceBias{}, Intensity{}, FadeDistance{}, NormalGrazingFade{};
	float EyeX{}, EyeY{}, EyeZ{};
	U32 Reserved{};
};

static_assert(KGtaoWorkBlockBytes==sizeof(FGtaoWork) && KGtaoWorkBlockBytes==128 &&
	KGtaoWorkOffset_Width==offsetof(FGtaoWork,Width) &&
	KGtaoWorkOffset_Height==offsetof(FGtaoWork,Height) &&
	KGtaoWorkOffset_PyramidLevels==offsetof(FGtaoWork,PyramidLevels) &&
	KGtaoWorkOffset_NumDirections==offsetof(FGtaoWork,NumDirections) &&
	KGtaoWorkOffset_NumSteps==offsetof(FGtaoWork,NumSteps) &&
	KGtaoWorkOffset_FilterRadius==offsetof(FGtaoWork,FilterRadius) &&
	KGtaoWorkOffset_FrameIndex==offsetof(FGtaoWork,FrameIndex) &&
	KGtaoWorkOffset_Flags==offsetof(FGtaoWork,Flags) &&
	KGtaoWorkOffset_RightX==offsetof(FGtaoWork,RightX) &&
	KGtaoWorkOffset_RightY==offsetof(FGtaoWork,RightY) &&
	KGtaoWorkOffset_RightZ==offsetof(FGtaoWork,RightZ) &&
	KGtaoWorkOffset_ScaleX==offsetof(FGtaoWork,ScaleX) &&
	KGtaoWorkOffset_UpX==offsetof(FGtaoWork,UpX) &&
	KGtaoWorkOffset_UpY==offsetof(FGtaoWork,UpY) &&
	KGtaoWorkOffset_UpZ==offsetof(FGtaoWork,UpZ) &&
	KGtaoWorkOffset_ScaleY==offsetof(FGtaoWork,ScaleY) &&
	KGtaoWorkOffset_ForwardX==offsetof(FGtaoWork,ForwardX) &&
	KGtaoWorkOffset_ForwardY==offsetof(FGtaoWork,ForwardY) &&
	KGtaoWorkOffset_ForwardZ==offsetof(FGtaoWork,ForwardZ) &&
	KGtaoWorkOffset_PackedJitter==offsetof(FGtaoWork,PackedJitter) &&
	KGtaoWorkOffset_DepthA==offsetof(FGtaoWork,DepthA) &&
	KGtaoWorkOffset_DepthB==offsetof(FGtaoWork,DepthB) &&
	KGtaoWorkOffset_WorldRadius==offsetof(FGtaoWork,WorldRadius) &&
	KGtaoWorkOffset_Thickness==offsetof(FGtaoWork,Thickness) &&
	KGtaoWorkOffset_Power==offsetof(FGtaoWork,Power) &&
	KGtaoWorkOffset_Intensity==offsetof(FGtaoWork,Intensity) &&
	KGtaoWorkOffset_InvFadeRadius==offsetof(FGtaoWork,InvFadeRadius) &&
	KGtaoWorkOffset_FadeBias==offsetof(FGtaoWork,FadeBias) &&
	KGtaoWorkOffset_FadeDistance==offsetof(FGtaoWork,FadeDistance) &&
	KGtaoWorkOffset_MaxPixelRadius==offsetof(FGtaoWork,MaxPixelRadius) &&
	KGtaoWorkOffset_BentNormalWeight==offsetof(FGtaoWork,BentNormalWeight) &&
	KGtaoWorkOffset_View==offsetof(FGtaoWork,View));

static_assert(KContactShadowWorkBlockBytes==sizeof(FContactShadowWork) &&
	KContactShadowWorkBlockBytes==128 &&
	KContactShadowWorkOffset_Width==offsetof(FContactShadowWork,Width) &&
	KContactShadowWorkOffset_Height==offsetof(FContactShadowWork,Height) &&
	KContactShadowWorkOffset_NumSteps==offsetof(FContactShadowWork,NumSteps) &&
	KContactShadowWorkOffset_FrameIndex==offsetof(FContactShadowWork,FrameIndex) &&
	KContactShadowWorkOffset_HighWater==offsetof(FContactShadowWork,HighWater) &&
	KContactShadowWorkOffset_Live==offsetof(FContactShadowWork,Live) &&
	KContactShadowWorkOffset_TileCapacity==offsetof(FContactShadowWork,TileCapacity) &&
	KContactShadowWorkOffset_View==offsetof(FContactShadowWork,View) &&
	KContactShadowWorkOffset_RightX==offsetof(FContactShadowWork,RightX) &&
	KContactShadowWorkOffset_RightY==offsetof(FContactShadowWork,RightY) &&
	KContactShadowWorkOffset_RightZ==offsetof(FContactShadowWork,RightZ) &&
	KContactShadowWorkOffset_ScaleX==offsetof(FContactShadowWork,ScaleX) &&
	KContactShadowWorkOffset_UpX==offsetof(FContactShadowWork,UpX) &&
	KContactShadowWorkOffset_UpY==offsetof(FContactShadowWork,UpY) &&
	KContactShadowWorkOffset_UpZ==offsetof(FContactShadowWork,UpZ) &&
	KContactShadowWorkOffset_ScaleY==offsetof(FContactShadowWork,ScaleY) &&
	KContactShadowWorkOffset_ForwardX==offsetof(FContactShadowWork,ForwardX) &&
	KContactShadowWorkOffset_ForwardY==offsetof(FContactShadowWork,ForwardY) &&
	KContactShadowWorkOffset_ForwardZ==offsetof(FContactShadowWork,ForwardZ) &&
	KContactShadowWorkOffset_PackedJitter==offsetof(FContactShadowWork,PackedJitter) &&
	KContactShadowWorkOffset_DepthA==offsetof(FContactShadowWork,DepthA) &&
	KContactShadowWorkOffset_DepthB==offsetof(FContactShadowWork,DepthB) &&
	KContactShadowWorkOffset_RayLength==offsetof(FContactShadowWork,RayLength) &&
	KContactShadowWorkOffset_CompareToleranceScale==offsetof(FContactShadowWork,CompareToleranceScale) &&
	KContactShadowWorkOffset_SurfaceBias==offsetof(FContactShadowWork,SurfaceBias) &&
	KContactShadowWorkOffset_Intensity==offsetof(FContactShadowWork,Intensity) &&
	KContactShadowWorkOffset_FadeDistance==offsetof(FContactShadowWork,FadeDistance) &&
	KContactShadowWorkOffset_NormalGrazingFade==offsetof(FContactShadowWork,NormalGrazingFade) &&
	KContactShadowWorkOffset_EyeX==offsetof(FContactShadowWork,EyeX) &&
	KContactShadowWorkOffset_EyeY==offsetof(FContactShadowWork,EyeY) &&
	KContactShadowWorkOffset_EyeZ==offsetof(FContactShadowWork,EyeZ) &&
	KContactShadowWorkOffset_Reserved==offsetof(FContactShadowWork,Reserved));

static_assert(KOcclusionDepthBinding==KStorageBufferBindingBase &&
	KOcclusionPyramidBinding==KStorageBufferBindingBase+1 &&
	KOcclusionSurfaceBinding==KStorageBufferBindingBase+2 &&
	KOcclusionReportBinding==KStorageBufferBindingBase+3 &&
	KOcclusionAoOutBinding==KStorageBufferBindingBase+4 &&
	KOcclusionDenoiseSurfaceBinding==KStorageBufferBindingBase+1 &&
	KOcclusionDenoiseInBinding==KStorageBufferBindingBase+2 &&
	KOcclusionContactOutBinding==KStorageBufferBindingBase+4 &&
	KOcclusionLightGridBinding==KStorageBufferBindingBase+5 &&
	KLightTableBinding==KStorageBufferBindingBase+1);

struct FScreenSpaceOcclusionPasses
{
	FRHIComputePipelineHandle Integrate, Denoise, Contact;

	bool Initialize(IRenderService& Render,IShaderProgramLibrary& Library,std::string& Error)
	{
		const FComputePrograms Build{Render,Library,KGtaoWorkBlockBytes,Error};
		return Build("GpuScene.Occlusion.GtaoIntegrate",5,false,Integrate) &&
			Build("GpuScene.Occlusion.GtaoDenoise",5,false,Denoise) &&
			Build("GpuScene.Occlusion.ContactShadow",6,false,Contact);
	}

	bool Add(IRDGBuilder& G,const FDepthFrame& Depth,const FLightFrame* Lights,
		const FLightGridFrame* Grid,const FSurfaceFrame& Surface,FScreenSpaceOcclusionFrame& F) const
	{
		const U32 Pixels = F.Width*F.Height;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		F.Report = G.CreateTransientBuffer({ReportBytes,Usage|EUsage::TransferDst,Memory,
			"Occlusion.Report"});
		if (!F.Report.IsValid()) return false;

		FRDGBufferHandle AoRaw, AoFinal;
		if (F.Desc.Gtao.Enabled)
		{
			AoRaw = G.CreateTransientBuffer({AoBytes(Pixels),Usage,Memory,"Occlusion.AoRaw"});
			if (!AoRaw.IsValid()) return false;
			if (F.Desc.Gtao.SpatialDenoise)
			{
				AoFinal = G.CreateTransientBuffer({AoBytes(Pixels),Usage,Memory,"Occlusion.AoFiltered"});
				if (!AoFinal.IsValid()) return false;
				F.AoPixels = AoFinal;
			}
			else F.AoPixels = AoRaw;
		}
		if (F.Desc.ContactShadows.Enabled)
		{
			F.ContactPixels = G.CreateTransientBuffer({ContactBytes(Pixels),Usage,Memory,
				"Occlusion.Contact"});
			if (!F.ContactPixels.IsValid()) return false;
		}

		if (!G.AddPass("Occlusion.Reset",[Report=F.Report](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Report,EState::TransferDst);
				return [Report](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Report),0,ReportBytes,0);
				};
			}).IsValid()) return false;

		const auto& W = Depth.Recording->Work;
		const U32 Groups = (Pixels+63u)/64u;

		if (F.Desc.Gtao.Enabled)
		{
			const float FadeRadius = F.Desc.Gtao.FadeRadius;
			const float InvFadeRadius = 1.0f/(std::max)(1.0f,FadeRadius);
			const float FadeBias = -(F.Desc.Gtao.FadeDistance-FadeRadius)*InvFadeRadius;
			const float ThicknessBlend = F.Desc.Gtao.Thickness;
			const float Thickness = std::clamp(1.0f-ThicknessBlend*ThicknessBlend,0.0f,0.99f);
			const FGtaoWork Work{
				F.Width,F.Height,FDepthLayout(F.Width,F.Height).Count,F.Desc.Gtao.NumDirections,
				F.Desc.Gtao.NumSteps,F.Desc.Gtao.FilterRadius,F.Desc.Gtao.FrameIndex,
				(F.Desc.Gtao.SpatialDenoise?1u:0u)|(F.Inspect?2u:0u),
				W.Right.X,W.Right.Y,W.Right.Z,W.ScaleX,
				W.Up.X,W.Up.Y,W.Up.Z,W.ScaleY,
				W.Forward.X,W.Forward.Y,W.Forward.Z,W.PackedJitter,
				W.DepthA,W.DepthB,F.Desc.Gtao.WorldRadius,Thickness,
				F.Desc.Gtao.Power,F.Desc.Gtao.Intensity,InvFadeRadius,FadeBias,
				F.Desc.Gtao.FadeDistance,F.Desc.Gtao.MaxPixelRadius,F.Desc.Gtao.BentNormalWeight,
				W.Base.View};
			const FKernel Sky{Integrate,{Depth.Depth,Depth.Pyramid,Surface.Pixels,F.Report,AoRaw},
				5,(1u<<3)|(1u<<4),{},{},Groups};
			if (!Sky.Add(G,"Occlusion.GtaoIntegrate",Work)) return false;
			if (F.Desc.Gtao.SpatialDenoise)
			{
				const FKernel Filter{Denoise,
					{Depth.Depth,Surface.Pixels,AoRaw,F.Report,AoFinal},
					5,(1u<<3)|(1u<<4),{},{},Groups};
				if (!Filter.Add(G,"Occlusion.GtaoDenoise",Work)) return false;
			}
		}

		if (F.Desc.ContactShadows.Enabled)
		{
			const FContactShadowWork Work{
				F.Width,F.Height,F.Desc.ContactShadows.NumSteps,F.Desc.ContactShadows.FrameIndex,
				Grid->HighWater,Grid->Live,Grid->TileCapacity,W.Base.View,
				W.Right.X,W.Right.Y,W.Right.Z,W.ScaleX,
				W.Up.X,W.Up.Y,W.Up.Z,W.ScaleY,
				W.Forward.X,W.Forward.Y,W.Forward.Z,W.PackedJitter,
				W.DepthA,W.DepthB,F.Desc.ContactShadows.RayLength,
				F.Desc.ContactShadows.CompareToleranceScale,F.Desc.ContactShadows.SurfaceBias,
				F.Desc.ContactShadows.Intensity,F.Desc.ContactShadows.FadeDistance,
				F.Desc.ContactShadows.NormalGrazingFade,
				W.Eye.X,W.Eye.Y,W.Eye.Z,F.Desc.Gtao.Enabled?1u:0u};
			const FKernel Shadow{Contact,
				{Depth.Depth,Lights->Table,Surface.Pixels,F.Report,F.ContactPixels,Grid->Grid},
				6,(1u<<3)|(1u<<4),{},{},Groups};
			if (!Shadow.Add(G,"Occlusion.ContactShadow",Work)) return false;
		}
		return true;
	}
};
} // namespace Maho::GpuScene::Detail::Occlusion
