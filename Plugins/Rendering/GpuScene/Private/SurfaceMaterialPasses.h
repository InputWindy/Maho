/// Material.Resolve / Material.Shade pipelines and their descriptor bindings.
/// The pass count stays at or below KMaxStorageBufferBindings == 8:
///   Resolve       Scene.Table(12) Geometry.Directory(13) Geometry.Table(14)
///                 Geometry.Pool(15) Vertex.Tasks(16) Depth.Depth(17)
///                 Surface.Pixels(18) Material.Temp(19)
///   Shade         Scene.Table(12) Material.Temp(13) Material.Report(14)
///                 Material.GBuffer(15) Depth.Depth(16)
///   ShadeTextures the same five plus TextureTable(17) Feedback(18) and the
///                 virtual texture atlas at sampled slot 0.
#pragma once

#include "SurfaceMaterialPublication.h"
#include "ScenePublication.h"

#include <cstddef>

namespace Maho::GpuScene::Detail::Material
{
using namespace Vertex;

#include "MaterialGBufferWork.generated.h"
#include "MaterialGBufferPixels.generated.h"
#include "MaterialGBufferTemp.generated.h"
#include "MaterialGBufferTempRead.generated.h"
#include "MaterialGBufferReport.generated.h"
#include "MaterialGBufferOutput.generated.h"
#include "MaterialGBufferTextureTable.generated.h"
#include "MaterialGBufferTextureFeedback.generated.h"

/// 128 B camera push block. Identical prefix to FDepthWork so every shared
/// vertex/scene/surface-gradient helper compiles unchanged; the three
/// depth-only history fields become the two runtime material descriptors.
struct FMaterialWork
{
	FVertexWork Base;
	FVec3 Eye, Right, Up, Forward;
	float ScaleX{}, ScaleY{}, DepthA{}, DepthB{};
	U32 Extent{}, Phase{}, PackedJitter{};
	float NormalMapStrength{1.0f}, MaxEmissiveValue{512.0f};
	U32 Reserved{};
};

static_assert(KMaterialGBufferWorkBlockBytes==sizeof(FMaterialWork) &&
	KMaterialGBufferWorkBlockBytes==KDepthPushBytes && KDepthPushBytes==128);
static_assert(KMaterialGBufferWorkOffset_SceneLo==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,SceneLo) &&
	KMaterialGBufferWorkOffset_SceneHi==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,SceneHi) &&
	KMaterialGBufferWorkOffset_GeometryLo==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,GeometryLo) &&
	KMaterialGBufferWorkOffset_GeometryHi==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,GeometryHi) &&
	KMaterialGBufferWorkOffset_TextureLo==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,TextureLo) &&
	KMaterialGBufferWorkOffset_TextureHi==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,TextureHi) &&
	KMaterialGBufferWorkOffset_Count==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,Count) &&
	KMaterialGBufferWorkOffset_Capacity==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,Capacity) &&
	KMaterialGBufferWorkOffset_View==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,View) &&
	KMaterialGBufferWorkOffset_Inspect==offsetof(FMaterialWork,Base)+offsetof(FVertexWork,Inspect));
static_assert(KMaterialGBufferWorkOffset_EyeX==offsetof(FMaterialWork,Eye)+offsetof(FVec3,X) &&
	KMaterialGBufferWorkOffset_EyeY==offsetof(FMaterialWork,Eye)+offsetof(FVec3,Y) &&
	KMaterialGBufferWorkOffset_EyeZ==offsetof(FMaterialWork,Eye)+offsetof(FVec3,Z) &&
	KMaterialGBufferWorkOffset_RightX==offsetof(FMaterialWork,Right)+offsetof(FVec3,X) &&
	KMaterialGBufferWorkOffset_RightY==offsetof(FMaterialWork,Right)+offsetof(FVec3,Y) &&
	KMaterialGBufferWorkOffset_RightZ==offsetof(FMaterialWork,Right)+offsetof(FVec3,Z) &&
	KMaterialGBufferWorkOffset_UpX==offsetof(FMaterialWork,Up)+offsetof(FVec3,X) &&
	KMaterialGBufferWorkOffset_UpY==offsetof(FMaterialWork,Up)+offsetof(FVec3,Y) &&
	KMaterialGBufferWorkOffset_UpZ==offsetof(FMaterialWork,Up)+offsetof(FVec3,Z) &&
	KMaterialGBufferWorkOffset_ForwardX==offsetof(FMaterialWork,Forward)+offsetof(FVec3,X) &&
	KMaterialGBufferWorkOffset_ForwardY==offsetof(FMaterialWork,Forward)+offsetof(FVec3,Y) &&
	KMaterialGBufferWorkOffset_ForwardZ==offsetof(FMaterialWork,Forward)+offsetof(FVec3,Z));
static_assert(KMaterialGBufferWorkOffset_ScaleX==offsetof(FMaterialWork,ScaleX) &&
	KMaterialGBufferWorkOffset_ScaleY==offsetof(FMaterialWork,ScaleY) &&
	KMaterialGBufferWorkOffset_DepthA==offsetof(FMaterialWork,DepthA) &&
	KMaterialGBufferWorkOffset_DepthB==offsetof(FMaterialWork,DepthB) &&
	KMaterialGBufferWorkOffset_Extent==offsetof(FMaterialWork,Extent) &&
	KMaterialGBufferWorkOffset_Phase==offsetof(FMaterialWork,Phase) &&
	KMaterialGBufferWorkOffset_PackedJitter==offsetof(FMaterialWork,PackedJitter) &&
	KMaterialGBufferWorkOffset_NormalMapStrength==offsetof(FMaterialWork,NormalMapStrength) &&
	KMaterialGBufferWorkOffset_MaxEmissiveValue==offsetof(FMaterialWork,MaxEmissiveValue) &&
	KMaterialGBufferWorkOffset_Reserved==offsetof(FMaterialWork,Reserved));

static_assert(KMaterialGBufferVersion==1 && KMaterialHeaderWords==32 && KMaterialGBufferWords==8 &&
	KMaterialTempWords==20 && KMaterialGBufferPixelsBinding==KStorageBufferBindingBase+6 &&
	KMaterialGBufferTempBinding==KStorageBufferBindingBase+7 &&
	KMaterialGBufferTempReadBinding==KStorageBufferBindingBase+1 &&
	KMaterialGBufferReportBinding==KStorageBufferBindingBase+2 &&
	KMaterialGBufferOutputBinding==KStorageBufferBindingBase+3 &&
	KMaterialGBufferTextureTableBinding==KStorageBufferBindingBase+5 &&
	KMaterialGBufferTextureFeedbackBinding==KStorageBufferBindingBase+6 &&
	KMaxStorageBufferBindings>=8 && KDepthPushBytes==128);

struct FMaterialKernel
{
	FRHIComputePipelineHandle Pipeline;
	std::array<FRDGBufferHandle,8> Buffers{};
	U32 Count{}, Writes{};
	FRDGTextureHandle Atlas;
	U32 Groups = 1;

	template<class T>
	bool Add(IRDGBuilder& G,std::string_view Name,T Work) const
	{
		return G.AddPass(Name,[*this,Work](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			for (U32 I=0; I<Count; ++I)
			{
				if (Writes&(1u<<I)) P.WriteBuffer(Buffers[I]);
				else P.ReadBuffer(Buffers[I]);
			}
			if (Atlas.IsValid()) P.ReadTexture(Atlas);
			return [*this,Work](const FRDGPassContext& C)
			{
				auto& L=C.CommandList;
				L.BindComputePipeline(Pipeline);
				L.PushComputeConstants(Pipeline,0,sizeof(T),&Work);
				for (U32 I=0; I<Count; ++I) L.BindStorageBuffer(I,C.GetRHIBuffer(Buffers[I]));
				if (Atlas.IsValid()) L.BindSampledTexture(0,C.GetRHITexture(Atlas),ERHISamplerType::NearestClamp);
				const auto D=DispatchSize(Groups);
				L.Dispatch(D[0],D[1],D[2]);
			};
		}).IsValid();
	}
};

struct FMaterialPasses
{
	FRHIComputePipelineHandle Resolve, Shade, ShadeTextures;

	bool Initialize(IRenderService& Render,IShaderProgramLibrary& Library,std::string& Error)
	{
		const FComputePrograms Build{Render,Library,KDepthPushBytes,Error};
		return Build("GpuScene.Material.Resolve",8,false,Resolve) &&
			Build("GpuScene.Material.Shade",5,false,Shade) &&
			Build("GpuScene.Material.ShadeTextures",7,true,ShadeTextures);
	}

	bool Add(IRDGBuilder& G,const FDepthFrame& Source,const FSurfaceFrame& Surface,FMaterialGBufferFrame& F) const
	{
		const U32 Pixels = F.Width*F.Height;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		F.Report = G.CreateTransientBuffer({MaterialReportBytes(),
			EUsage::Storage|EUsage::TransferSrc|EUsage::TransferDst,Memory,"Material.Report"});
		F.GBuffer = G.CreateTransientBuffer({MaterialGBufferBytes(Pixels),Usage,Memory,"Material.GBuffer"});
		if (!F.Report.IsValid() || !F.GBuffer.IsValid()) return false;
		const auto Temp = G.CreateTransientBuffer({MaterialTempBytes(Pixels),EUsage::Storage,
			Memory,"Material.Temp"});
		if (!Temp.IsValid()) return false;

		if (!G.AddPass("Material.Reset",[Report=F.Report,Bytes=MaterialReportBytes()](IRDGPassBuilder& P)->FRDGExecuteFn
			{
				P.WriteBuffer(Report,EState::TransferDst);
				return [Report,Bytes](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Report),0,Bytes,0);
				};
			}).IsValid()) return false;

		const auto& Inputs = *Source.Recording->Inputs;
		const auto& Depth = Source.Recording->Work;
		FMaterialWork Work{};
		Work.Base = Depth.Base;
		Work.Eye = Depth.Eye;
		Work.Right = Depth.Right;
		Work.Up = Depth.Up;
		Work.Forward = Depth.Forward;
		Work.ScaleX = Depth.ScaleX;
		Work.ScaleY = Depth.ScaleY;
		Work.DepthA = Depth.DepthA;
		Work.DepthB = Depth.DepthB;
		Work.Extent = Depth.Extent;
		Work.PackedJitter = Depth.PackedJitter;
		Work.Phase = 0u;
		Work.NormalMapStrength = F.Desc.NormalMapStrength;
		Work.MaxEmissiveValue = F.Desc.MaxEmissiveValue;
		Work.Reserved = F.Desc.EnergyConservation ? 1u : 0u;
		Work.Base.Inspect = 0u;
		Work.Base.Count = Pixels;

		FMaterialKernel ResolveKernel;
		ResolveKernel.Pipeline = Resolve;
		ResolveKernel.Buffers[0] = Inputs.Scene->Table;
		ResolveKernel.Buffers[1] = Inputs.Directory;
		ResolveKernel.Buffers[2] = Inputs.Table;
		ResolveKernel.Buffers[3] = Inputs.Pool;
		ResolveKernel.Buffers[4] = Inputs.Tasks;
		ResolveKernel.Buffers[5] = Source.Depth;
		ResolveKernel.Buffers[6] = Surface.Pixels;
		ResolveKernel.Buffers[7] = Temp;
		ResolveKernel.Count = 8;
		ResolveKernel.Writes = 1u<<7;
		ResolveKernel.Groups = (Pixels+63u)/64u;
		if (!ResolveKernel.Add(G,"Material.Resolve",Work)) return false;

		FMaterialKernel ShadeKernel;
		ShadeKernel.Buffers[0] = Inputs.Scene->Table;
		ShadeKernel.Buffers[1] = Temp;
		ShadeKernel.Buffers[2] = F.Report;
		ShadeKernel.Buffers[3] = F.GBuffer;
		ShadeKernel.Buffers[4] = Source.Depth;
		if (F.TextureSnapshot)
		{
			ShadeKernel.Pipeline = ShadeTextures;
			ShadeKernel.Buffers[5] = Inputs.TextureTable;
			ShadeKernel.Buffers[6] = Inputs.Feedback;
			ShadeKernel.Count = 7;
			ShadeKernel.Writes = (1u<<2)|(1u<<3)|(1u<<6);
			ShadeKernel.Atlas = Inputs.Atlas;
		}
		else
		{
			ShadeKernel.Pipeline = Shade;
			ShadeKernel.Count = 5;
			ShadeKernel.Writes = (1u<<2)|(1u<<3);
		}
		ShadeKernel.Groups = (Pixels+63u)/64u;
		return ShadeKernel.Add(G,"Material.Shade",Work);
	}
};
} // namespace Maho::GpuScene::Detail::Material
