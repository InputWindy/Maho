/// Parameter blocks, generated-layout mirrors and compute pipelines of the
/// reflection service. Every block is a `.block` uniform/SSBO declaration from
/// Private/Shaders/Blocks; the CPU mirrors are pinned against the generated
/// offsets with static_assert, so a reordering is a build failure.
#pragma once

#include "ScreenSpaceReflectionsPublication.h"
#include "ScenePublication.h"

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace Maho::GpuScene::Detail::Ssr
{
using namespace Vertex;

#include "SsrWork.generated.h"
#include "SsgiWork.generated.h"
#include "SsrTemporalWork.generated.h"
#include "ReflectionDepth.generated.h"
#include "ReflectionPyramid.generated.h"
#include "ReflectionSurface.generated.h"
#include "ReflectionRadiance.generated.h"
#include "ReflectionMaterial.generated.h"
#include "SsrSkySh.generated.h"
#include "SsrOutput.generated.h"
#include "SsrReport.generated.h"
#include "SsgiOutput.generated.h"
#include "SsgiReport.generated.h"
#include "SsrResetReport.generated.h"
#include "SsrTemporalCurrent.generated.h"
#include "SsrTemporalHistory.generated.h"
#include "SsrTemporalDepth.generated.h"
#include "SsrTemporalSurface.generated.h"
#include "SsrTemporalPrevDepth.generated.h"
#include "SsrTemporalHistoryOut.generated.h"
#include "SsrTemporalOutput.generated.h"
#include "SsrTemporalPrevDepthOut.generated.h"

struct FSsrWork
{
	FVec4 Right{};
	FVec4 Up{};
	FVec4 Forward{};
	FVec4 CameraPos{};
	FVec4 Projection{};
	FVec4 JitterNdc{};
	FVec4 MaterialBaseColor{};
	FVec4 MaterialDefaults{};
	FVec4 SkyUpper{};
	FVec4 SkyLower{};
	FVec4 SsrParams{};
	FVec4 SsrParams2{};
	std::array<U32,4> Extent{};
	std::array<U32,4> ViewInfo{};
	std::array<U32,4> Flags{};
	std::array<U32,4> Flags2{};
	std::array<U32,4> SnapLo{};
	std::array<U32,4> SnapHi{};
};

struct FSsgiWork
{
	FVec4 Right{};
	FVec4 Up{};
	FVec4 Forward{};
	FVec4 CameraPos{};
	FVec4 Projection{};
	FVec4 JitterNdc{};
	FVec4 SsgiParams{};
	FVec4 SsgiParams2{};
	std::array<U32,4> Extent{};
	std::array<U32,4> ViewInfo{};
	std::array<U32,4> Flags{};
	std::array<U32,4> Flags2{};
	std::array<U32,4> SnapLo{};
	std::array<U32,4> SnapHi{};
};

struct FSsrTemporalWork
{
	FVec4 PrevRight{};
	FVec4 PrevUp{};
	FVec4 PrevForward{};
	FVec4 PrevCameraPos{};
	FVec4 PrevProjection{};
	FVec4 PrevJitterNdc{};
	FVec4 CameraPos{};
	FVec4 CurrentProjection{};
	FVec4 Params{};
	std::array<U32,4> Extent{};
};

static_assert(KSsrWorkBlockBytes==sizeof(FSsrWork) &&
	KSsrWorkOffset_Right==offsetof(FSsrWork,Right) &&
	KSsrWorkOffset_Up==offsetof(FSsrWork,Up) &&
	KSsrWorkOffset_Forward==offsetof(FSsrWork,Forward) &&
	KSsrWorkOffset_CameraPos==offsetof(FSsrWork,CameraPos) &&
	KSsrWorkOffset_Projection==offsetof(FSsrWork,Projection) &&
	KSsrWorkOffset_JitterNdc==offsetof(FSsrWork,JitterNdc) &&
	KSsrWorkOffset_MaterialBaseColor==offsetof(FSsrWork,MaterialBaseColor) &&
	KSsrWorkOffset_MaterialDefaults==offsetof(FSsrWork,MaterialDefaults) &&
	KSsrWorkOffset_SkyUpper==offsetof(FSsrWork,SkyUpper) &&
	KSsrWorkOffset_SkyLower==offsetof(FSsrWork,SkyLower) &&
	KSsrWorkOffset_SsrParams==offsetof(FSsrWork,SsrParams) &&
	KSsrWorkOffset_SsrParams2==offsetof(FSsrWork,SsrParams2) &&
	KSsrWorkOffset_Extent==offsetof(FSsrWork,Extent) &&
	KSsrWorkOffset_ViewInfo==offsetof(FSsrWork,ViewInfo) &&
	KSsrWorkOffset_Flags==offsetof(FSsrWork,Flags) &&
	KSsrWorkOffset_Flags2==offsetof(FSsrWork,Flags2) &&
	KSsrWorkOffset_SnapLo==offsetof(FSsrWork,SnapLo) &&
	KSsrWorkOffset_SnapHi==offsetof(FSsrWork,SnapHi));

static_assert(KSsgiWorkBlockBytes==sizeof(FSsgiWork) &&
	KSsgiWorkOffset_Right==offsetof(FSsgiWork,Right) &&
	KSsgiWorkOffset_Up==offsetof(FSsgiWork,Up) &&
	KSsgiWorkOffset_Forward==offsetof(FSsgiWork,Forward) &&
	KSsgiWorkOffset_CameraPos==offsetof(FSsgiWork,CameraPos) &&
	KSsgiWorkOffset_Projection==offsetof(FSsgiWork,Projection) &&
	KSsgiWorkOffset_JitterNdc==offsetof(FSsgiWork,JitterNdc) &&
	KSsgiWorkOffset_SsgiParams==offsetof(FSsgiWork,SsgiParams) &&
	KSsgiWorkOffset_SsgiParams2==offsetof(FSsgiWork,SsgiParams2) &&
	KSsgiWorkOffset_Extent==offsetof(FSsgiWork,Extent) &&
	KSsgiWorkOffset_ViewInfo==offsetof(FSsgiWork,ViewInfo) &&
	KSsgiWorkOffset_Flags==offsetof(FSsgiWork,Flags) &&
	KSsgiWorkOffset_Flags2==offsetof(FSsgiWork,Flags2) &&
	KSsgiWorkOffset_SnapLo==offsetof(FSsgiWork,SnapLo) &&
	KSsgiWorkOffset_SnapHi==offsetof(FSsgiWork,SnapHi));

static_assert(KSsrTemporalWorkBlockBytes==sizeof(FSsrTemporalWork) &&
	KSsrTemporalWorkOffset_PrevRight==offsetof(FSsrTemporalWork,PrevRight) &&
	KSsrTemporalWorkOffset_PrevUp==offsetof(FSsrTemporalWork,PrevUp) &&
	KSsrTemporalWorkOffset_PrevForward==offsetof(FSsrTemporalWork,PrevForward) &&
	KSsrTemporalWorkOffset_PrevCameraPos==offsetof(FSsrTemporalWork,PrevCameraPos) &&
	KSsrTemporalWorkOffset_PrevProjection==offsetof(FSsrTemporalWork,PrevProjection) &&
	KSsrTemporalWorkOffset_PrevJitterNdc==offsetof(FSsrTemporalWork,PrevJitterNdc) &&
	KSsrTemporalWorkOffset_CameraPos==offsetof(FSsrTemporalWork,CameraPos) &&
	KSsrTemporalWorkOffset_CurrentProjection==offsetof(FSsrTemporalWork,CurrentProjection) &&
	KSsrTemporalWorkOffset_Params==offsetof(FSsrTemporalWork,Params) &&
	KSsrTemporalWorkOffset_Extent==offsetof(FSsrTemporalWork,Extent));

static_assert(KSsrWorkBinding==0u && KSsgiWorkBinding==0u && KSsrTemporalWorkBinding==0u);
static_assert(KReflectionDepthBinding==KStorageBufferBindingBase &&
	KReflectionPyramidBinding==KStorageBufferBindingBase+1 &&
	KReflectionSurfaceBinding==KStorageBufferBindingBase+2 &&
	KReflectionRadianceBinding==KStorageBufferBindingBase+3 &&
	KReflectionMaterialBinding==KStorageBufferBindingBase+4,
	"SSR/SSGI read depth, pyramid, surface, radiance and material at slots 0..4");
static_assert(KSsrSkyShBinding==KStorageBufferBindingBase+5 &&
	KSsrOutputBinding==KStorageBufferBindingBase+6 &&
	KSsrReportBinding==KStorageBufferBindingBase+7 &&
	KSsgiOutputBinding==KStorageBufferBindingBase+5 &&
	KSsgiReportBinding==KStorageBufferBindingBase+6,
	"SSR occupies slots 5..7, SSGI slots 5..6");
static_assert(KSsrResetReportBinding==KStorageBufferBindingBase);
static_assert(KSsrTemporalCurrentBinding==KStorageBufferBindingBase &&
	KSsrTemporalHistoryBinding==KStorageBufferBindingBase+1 &&
	KSsrTemporalDepthBinding==KStorageBufferBindingBase+2 &&
	KSsrTemporalSurfaceBinding==KStorageBufferBindingBase+3 &&
	KSsrTemporalPrevDepthBinding==KStorageBufferBindingBase+4 &&
	KSsrTemporalHistoryOutBinding==KStorageBufferBindingBase+5 &&
	KSsrTemporalOutputBinding==KStorageBufferBindingBase+6 &&
	KSsrTemporalPrevDepthOutBinding==KStorageBufferBindingBase+7,
	"the temporal filter uses all eight storage-buffer slots");
static_assert(KMaxStorageBufferBindings>=8);

[[nodiscard]] inline bool AcquireReflectionProgram(IRenderService& Render,
	IShaderProgramLibrary& Library,std::string_view Name,U32 Uniforms,U32 Sampled,U32 Buffers,
	FRHIComputePipelineHandle& Out,std::string& Error)
{
	FProgramKey Key;
	FWords Spirv;
	if (!Library.AcquireProgramForDevice(FProgramId::FromName(Name),EShaderStageType::Compute,{},
			Spirv,&Key,&Error) || Spirv.empty() || !Key.IsValid())
		return Fail(Error,std::format("Could not acquire {}: {}",Name,Error));
	FRHIComputePipelineDesc Desc;
	Desc.ComputeSpirv = Spirv;
	Desc.DebugName = Name;
	Desc.UniformBindingCount = Uniforms;
	Desc.SampledTextureBindingCount = Sampled;
	Desc.StorageBufferBindingCount = Buffers;
	Desc.StorageImageBindingCount = 0;
	Desc.PushConstantBytes = 0;
	Out = Render.GetOrCreateComputePipeline(Desc);
	return Out.IsValid() || Fail(Error,std::format("Could not create {}",Name));
}

struct FScreenSpaceReflectionsPasses
{
	FRHIComputePipelineHandle SsrTrace, SsgiTrace, SsrTemporal, SsrReset;

	bool Initialize(IRenderService& Render,IShaderProgramLibrary& Library,std::string& Error)
	{
		return AcquireReflectionProgram(Render,Library,"GpuScene.Ssr.Trace",1u,2u,8u,
				SsrTrace,Error) &&
			AcquireReflectionProgram(Render,Library,"GpuScene.Ssgi.Trace",1u,0u,7u,
				SsgiTrace,Error) &&
			AcquireReflectionProgram(Render,Library,"GpuScene.Ssr.Temporal",1u,0u,8u,
				SsrTemporal,Error) &&
			AcquireReflectionProgram(Render,Library,"GpuScene.Ssr.Reset",0u,0u,1u,
				SsrReset,Error);
	}
};
} // namespace Maho::GpuScene::Detail::Ssr
