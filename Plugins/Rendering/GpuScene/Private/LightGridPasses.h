/// One RDG operation per producer/consumer barrier. All compute dispatches
/// reuse the vertex stage's two-dimensional group decomposition.
#pragma once

#include "LightGridPublication.h"

namespace Maho::GpuScene::Detail::Lights
{
using namespace Vertex;

#include "DepthSource.generated.h"
#include "LightTable.generated.h"
#include "LightGrid.generated.h"
#include "LightPixels.generated.h"
#include "LightWork.generated.h"

static_assert(KDepthSourceBinding==KStorageBufferBindingBase && KLightTableBinding==KStorageBufferBindingBase+1 &&
	KLightGridBinding==KStorageBufferBindingBase+2 && KLightPixelsBinding==KStorageBufferBindingBase+3 &&
	KVertexTasksBinding==KStorageBufferBindingBase+4);
static_assert(KLightWorkBlockBytes==sizeof(FGridWork) && KLightWorkBlockBytes<=128 &&
	KLightWorkOffset_SceneLo==offsetof(FGridWork,SceneLo) && KLightWorkOffset_SceneHi==offsetof(FGridWork,SceneHi) &&
	KLightWorkOffset_GeometryLo==offsetof(FGridWork,GeometryLo) &&
	KLightWorkOffset_GeometryHi==offsetof(FGridWork,GeometryHi) &&
	KLightWorkOffset_TextureLo==offsetof(FGridWork,TextureLo) &&
	KLightWorkOffset_TextureHi==offsetof(FGridWork,TextureHi) &&
	KLightWorkOffset_RevisionLo==offsetof(FGridWork,RevisionLo) &&
	KLightWorkOffset_RevisionHi==offsetof(FGridWork,RevisionHi) &&
	KLightWorkOffset_View==offsetof(FGridWork,View) && KLightWorkOffset_Width==offsetof(FGridWork,Width) &&
	KLightWorkOffset_Height==offsetof(FGridWork,Height) && KLightWorkOffset_HighWater==offsetof(FGridWork,HighWater) &&
	KLightWorkOffset_Live==offsetof(FGridWork,Live) && KLightWorkOffset_TileCapacity==offsetof(FGridWork,TileCapacity) &&
	KLightWorkOffset_Inspect==offsetof(FGridWork,Inspect) &&
	KLightWorkOffset_EyeX==offsetof(FGridWork,Eye)+offsetof(FVec3,X) &&
	KLightWorkOffset_EyeY==offsetof(FGridWork,Eye)+offsetof(FVec3,Y) &&
	KLightWorkOffset_EyeZ==offsetof(FGridWork,Eye)+offsetof(FVec3,Z) &&
	KLightWorkOffset_RightX==offsetof(FGridWork,Right)+offsetof(FVec3,X) &&
	KLightWorkOffset_RightY==offsetof(FGridWork,Right)+offsetof(FVec3,Y) &&
	KLightWorkOffset_RightZ==offsetof(FGridWork,Right)+offsetof(FVec3,Z) &&
	KLightWorkOffset_UpX==offsetof(FGridWork,Up)+offsetof(FVec3,X) &&
	KLightWorkOffset_UpY==offsetof(FGridWork,Up)+offsetof(FVec3,Y) &&
	KLightWorkOffset_UpZ==offsetof(FGridWork,Up)+offsetof(FVec3,Z) &&
	KLightWorkOffset_ForwardX==offsetof(FGridWork,Forward)+offsetof(FVec3,X) &&
	KLightWorkOffset_ForwardY==offsetof(FGridWork,Forward)+offsetof(FVec3,Y) &&
	KLightWorkOffset_ForwardZ==offsetof(FGridWork,Forward)+offsetof(FVec3,Z) &&
	KLightWorkOffset_ScaleX==offsetof(FGridWork,ScaleX) && KLightWorkOffset_ScaleY==offsetof(FGridWork,ScaleY) &&
	KLightWorkOffset_DepthA==offsetof(FGridWork,DepthA) && KLightWorkOffset_DepthB==offsetof(FGridWork,DepthB) &&
	KLightWorkOffset_PackedJitter==offsetof(FGridWork,PackedJitter));

static_assert(KLightWords==36 && KLightVersion==1 && KDepthHeaderWords==32 && KDepthVersion==2 &&
	KVisibilityWords==2 && KVertexHeaderWords==16 && KVertexTaskWords==16 &&
	KLightGridVersion==1 && KLightTileSize==16 && KLightGridHeaderWords==32 && KLightGridEntryWords==4 &&
	KLightTileWords==10 && KLightPixelWords==3 && KMaxWords/KLightWords<=UINT32_MAX/(KLightTileSize*KLightTileSize));

struct FGridPasses
{
	FRHIComputePipelineHandle View, Assign, Consume;

	bool Initialize(IRenderService& Render,IShaderProgramLibrary& Library,std::string& Error)
	{
		const FComputePrograms Build{Render,Library,KLightWorkBlockBytes,Error};
		return Build("GpuScene.Light.View",3,false,View) && Build("GpuScene.Light.Tiles",3,false,Assign) &&
			Build("GpuScene.Light.Consume",5,false,Consume);
	}

	bool Add(IRDGBuilder& G,const FView& Camera,const FDepthFrame& Depth,const FGridSize& N,
		FLightGridFrame& F,FGridWork& Work) const
	{
		FMat4 R, P;
		if (!Camera.Matrices(R,P)) return false;
		Work = {Lo(F.SceneSnapshot),Hi(F.SceneSnapshot),Lo(F.GeometrySnapshot),Hi(F.GeometrySnapshot),
			Lo(F.TextureSnapshot),Hi(F.TextureSnapshot),Lo(F.Revision),Hi(F.Revision),
			F.View,F.Width,F.Height,F.HighWater,F.Live,F.TileCapacity,F.Inspect?1u:0u,
			Camera.Position,{R.At(0,0),R.At(1,0),R.At(2,0)},{R.At(0,1),R.At(1,1),R.At(2,1)},
			{-R.At(0,2),-R.At(1,2),-R.At(2,2)},P.At(0,0),P.At(1,1),P.At(2,2),P.At(3,2),
			PackJitterPixels(Camera.JitterPixels)};
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		F.Grid = G.CreateTransientBuffer({4*N.Grid,Usage|EUsage::TransferDst,Memory,"Light.Grid"});
		F.Pixels = G.CreateTransientBuffer({4*N.Pixels,Usage,Memory,"Light.Pixels"});
		if (!F.Grid.IsValid() || !F.Pixels.IsValid()) return false;
		// Initialize padding for diagnostic export too. Pixel records are
		// fully replaced by the consumer, including every background sample.
		if (!G.AddPass("Light.Reset",[Grid=F.Grid,Bytes=4*N.Grid](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Grid,EState::TransferDst);
				return [Grid,Bytes](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Grid),0,Bytes,0);
				};
			}).IsValid()) return false;
		FKernel Stage{View,{Depth.Depth,F.Table,F.Grid},3,4u,{},{},(std::max)(1u,(F.HighWater+63u)/64u)};
		if (!Stage.Add(G,"Light.View",Work)) return false;
		Stage.Pipeline = Assign;
		Stage.Groups = N.Groups;
		if (!Stage.Add(G,"Light.Tiles",Work)) return false;
		Stage.Pipeline = Consume;
		Stage.Count = 5;
		Stage.Writes = 12u;
		Stage.Buffers[3] = F.Pixels;
		// Resolve the winner against the original queue from this depth
		// publication, including any clusters restored by the post pass.
		Stage.Buffers[4] = Depth.Recording->Inputs->Tasks;
		return Stage.Add(G,"Light.Consume",Work);
	}
};
} // namespace Maho::GpuScene::Detail::Lights
