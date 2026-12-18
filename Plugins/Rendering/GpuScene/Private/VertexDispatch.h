/// Shared graph bindings for selection and indirect vertex consumers.
#pragma once

#include <GpuScene/IVertexFactory.h>
#include "ScenePublication.h"

namespace Maho::GpuScene::Detail::Vertex
{
#include "VertexQueue.generated.h"
#include "VertexBuild.generated.h"
#include "VertexArgs.generated.h"
#include "VertexTasks.generated.h"
#include "VertexResults.generated.h"
#include "VertexWork.generated.h"

using namespace PageStreaming;
using EState = ERHIBufferState;
using EUsage = ERHIBufferUsage;
constexpr U32 KMaxGroups = 65535; // Vulkan minimum maxComputeWorkGroupCount per dimension
constexpr U64 KHeaderBytes = 4*KVertexHeaderWords;
constexpr U64 KArgsBytes = sizeof(FRHIDispatchIndirectCommand);

using FWork = FVertexWork;
static_assert(KVertexWorkBlockBytes==sizeof(FWork) &&
	KVertexWorkOffset_SceneLo==offsetof(FWork,SceneLo) && KVertexWorkOffset_SceneHi==offsetof(FWork,SceneHi) &&
	KVertexWorkOffset_GeometryLo==offsetof(FWork,GeometryLo) && KVertexWorkOffset_GeometryHi==offsetof(FWork,GeometryHi) &&
	KVertexWorkOffset_TextureLo==offsetof(FWork,TextureLo) && KVertexWorkOffset_TextureHi==offsetof(FWork,TextureHi) &&
	KVertexWorkOffset_Count==offsetof(FWork,Count) && KVertexWorkOffset_Capacity==offsetof(FWork,Capacity) &&
	KVertexWorkOffset_View==offsetof(FWork,View) && KVertexWorkOffset_Inspect==offsetof(FWork,Inspect));
static_assert(KVertexQueueBinding==KStorageBufferBindingBase+6 && KVertexBuildBinding==KStorageBufferBindingBase &&
	KVertexArgsBinding==KStorageBufferBindingBase+1 && KVertexTasksBinding==KStorageBufferBindingBase+4 &&
	KVertexResultsBinding==KStorageBufferBindingBase+5 && KMaxStorageBufferBindings>=8);
static_assert(KVertexHeaderWords+KVertexCapacity*KVertexTaskWords<=KMaxWords &&
	KVertexHeaderWords+KVertexCapacity*KVertexBoundsWords<=KMaxWords &&
	KVertexHeaderWords+KVertexInspectionCapacity*KVertexInspectionWords<=KMaxWords);

constexpr U64 QueueBytes(U32 Tasks) { return KHeaderBytes+4ull*Tasks*KVertexTaskWords; }
constexpr U64 ProductBytes(U32 Tasks,bool Inspect)
{
	return KHeaderBytes+4ull*Tasks*(Inspect?KVertexInspectionWords:KVertexBoundsWords);
}


/// The same submission can contain multiple cameras and even multiple
/// scene publications. Bind the actual camera and all view inputs to one
/// immutable record so downstream passes cannot mix matching numeric IDs.
struct FViewRecording
{
	std::shared_ptr<const FRecording> Scene;
	FView Camera;
	FRDGBufferHandle Directory, Table, Pool, TextureTable, Feedback;
	FRDGTextureHandle Atlas;
	FRDGBufferHandle Tasks, Products, Arguments;
	U64 GeometrySnapshot{}, TextureSnapshot{};
	U32 Capacity{};
	FRDGBufferHandle Culling;
	FViewBudget Budget;
};

inline bool MatchView(IRDGBuilder& G,std::size_t Slot,const FSceneFrame& S,
	const GeometryGpu::FGeometryFrame& Geo,const TextureGpu::FTextureFrame& Tex,
	const FView& Camera,const FVertexFrame& V)
{
	const auto& R = V.Recording;
	if (!R || !S.Recording || S.Recording!=R->Scene || S.Recording->Graph!=&G ||
		S.Recording->FrameSlot!=Slot || S.Recording->Snapshot!=S.Snapshot ||
		S.Recording->Table!=S.Table || S.Recording->HighWater!=S.HighWater ||
		S.Recording->Session!=S.Session || V.SceneSnapshot!=S.Snapshot ||
		R->Directory!=Geo.Directory || R->Table!=Geo.Table || R->Pool!=Geo.Pool ||
		R->GeometrySnapshot!=Geo.Snapshot || V.GeometrySnapshot!=Geo.Snapshot ||
		R->TextureTable!=Tex.Table || R->Feedback!=Tex.Feedback || R->Atlas!=Tex.Pool ||
		R->TextureSnapshot!=Tex.Snapshot || V.TextureSnapshot!=Tex.Snapshot ||
		(Tex.Snapshot && Tex.View!=Camera.TextureView) ||
		R->Tasks!=V.Tasks || R->Products!=V.Products || R->Arguments!=V.Arguments ||
		R->Capacity!=V.Capacity || R->Culling!=V.Culling ||
		G.GetBufferSize(V.Culling)!=4*R->Budget.Words(S.HighWater) || G.GetBufferSize(V.Arguments)!=KArgsBytes ||
		G.GetBufferSize(V.Tasks)!=QueueBytes(V.Capacity) ||
		G.GetBufferSize(V.Products)!=ProductBytes(V.Capacity,false)) return false;
	const auto Same = [](FVec3 A,FVec3 B){ return A.X==B.X && A.Y==B.Y && A.Z==B.Z; };
	const auto& C = R->Camera;
	return V.View==Camera.View && C.View==Camera.View && C.TextureView==Camera.TextureView &&
		Same(C.Position,Camera.Position) && Same(C.Target,Camera.Target) && C.FovYRadians==Camera.FovYRadians &&
		C.NearZ==Camera.NearZ && C.FarZ==Camera.FarZ && C.Width==Camera.Width && C.Height==Camera.Height &&
		C.PixelError==Camera.PixelError &&
		C.JitterPixels.X==Camera.JitterPixels.X && C.JitterPixels.Y==Camera.JitterPixels.Y;
}

inline std::array<U32,3> DispatchSize(U32 Groups)
{
	// Must agree with VertexArgs. X=0 clears an empty list or a rejected batch.
	return {(std::min)(Groups,KMaxGroups),Groups?1+(Groups-1)/KMaxGroups:1u,1u};
}

struct FKernel
{
	FRHIComputePipelineHandle Pipeline;
	std::array<FRDGBufferHandle,8> Buffers;
	U32 Count{}, Writes{};
	FRDGBufferHandle Indirect;
	FRDGTextureHandle Atlas;
	U32 Groups = 1;
	U64 IndirectOffset{};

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
			if (Indirect.IsValid()) P.ReadBuffer(Indirect,EState::IndirectRead);
			if (Atlas.IsValid()) P.ReadTexture(Atlas);
			return [*this,Work](const FRDGPassContext& C)
			{
				auto& L = C.CommandList;
				L.BindComputePipeline(Pipeline);
				L.PushComputeConstants(Pipeline,0,sizeof(T),&Work);
				for (U32 I=0; I<Count; ++I) L.BindStorageBuffer(I,C.GetRHIBuffer(Buffers[I]));
				if (Atlas.IsValid()) L.BindSampledTexture(0,C.GetRHITexture(Atlas),ERHISamplerType::NearestClamp);
				if (Indirect.IsValid()) L.DispatchIndirect(C.GetRHIBuffer(Indirect),IndirectOffset);
				else
				{
					const auto D = DispatchSize(Groups);
					L.Dispatch(D[0],D[1],D[2]);
				}
			};
		}).IsValid();
	}
};
} // namespace Maho::GpuScene::Detail::Vertex
