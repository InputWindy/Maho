/// Publish one view's per-pixel screen velocity as an rg16f texture.
/// One compute pass reads the exact graph publications of the view (scene table,
/// vertex task queue, visibility depth) and writes the storage image; no
/// post-process plugin type is referenced from here. UE 5.6
/// VelocityCommon.ush:9-21 / VelocityShader.usf:73-97 project the current and
/// previous world position with the two unjittered view-projection matrices and
/// subtract the current jitter once.
#include "DepthPublication.h"
#include "VertexDispatch.h"

#include <GpuScene/IMotionVectorExport.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <span>

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using EState = ERHIBufferState;

#include "MotionVectorParams.generated.h"
#include "MotionVectorScene.generated.h"
#include "MotionVectorTasks.generated.h"
#include "MotionVectorDepth.generated.h"

/// The generated block layout, mirrored member by member. The two matrices are
/// the only inputs that cannot live in a push constant range (they are 128 B on
/// their own), so the pass uploads them through a transient uniform buffer.
struct FMotionVectorParams
{
	FMat4 CurrInvViewProj{};
	FMat4 PrevViewProj{};
	FVec4 ExtentAndJitter{};
	std::array<U32,4> Meta{};
};

static_assert(KMotionVectorParamsBinding==0,
	"the motion vector parameter block is the only uniform slot of its pipeline");
static_assert(KMotionVectorParamsBlockBytes==sizeof(FMotionVectorParams) &&
	KMotionVectorParamsOffset_CurrInvViewProj==offsetof(FMotionVectorParams,CurrInvViewProj) &&
	KMotionVectorParamsOffset_PrevViewProj==offsetof(FMotionVectorParams,PrevViewProj) &&
	KMotionVectorParamsOffset_ExtentAndJitter==offsetof(FMotionVectorParams,ExtentAndJitter) &&
	KMotionVectorParamsOffset_Meta==offsetof(FMotionVectorParams,Meta),
	"the CPU mirror must match the generated std140 block byte for byte");
static_assert(KMotionVectorSceneBinding==KStorageBufferBindingBase &&
	KMotionVectorTasksBinding==KStorageBufferBindingBase+1 &&
	KMotionVectorDepthBinding==KStorageBufferBindingBase+2,
	"the scene table, task queue and visibility depth occupy storage-buffer slots 0..2");
static_assert(KMaxStorageBufferBindings>=3 && KMaxStorageImageBindings>=1);

[[nodiscard]] bool FiniteMatrix(const FMat4& Matrix)
{
	for (int Index=0; Index<16; ++Index)
	{
		if (!std::isfinite(Matrix.M[Index]))
		{
			return false;
		}
	}
	return true;
}

class FMotionVectorExport final : public IMotionVectorExport
{
	IRHI* Rhi{};
	U64 Device{};
	FMotionVectorDesc Desc{};
	FRHIComputePipelineHandle Pipeline;
	// One graph may contain several views; each call adds its own pass and its
	// own transient parameter buffer, so only a DIFFERENT graph while one is in
	// flight is "busy". `OnFrameSubmitted` clears the lease on every resolution.
	IRDGBuilder* ActiveGraph{};
	bool Recording{};

	[[nodiscard]] bool Current() const
	{
		return Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(const FMotionVectorDesc& InDesc,std::string& Error) override
	{
		Error.clear();
		if (Rhi) return Fail(Error,"Motion vector export already open");
		if (InDesc.VelocityFormat!=ERHIFormat::R16G16_SFloat)
			return Fail(Error,"Motion vector export requires rg16f velocity");
		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized()?Hardware->GetDeviceGeneration():0;
		if (!Generation || !Hardware->GetFramesInFlight() || Hardware->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Motion vector export requires device, renderer and shader library");
		FProgramKey Key;
		FWords Spirv;
		if (!Library->AcquireProgramForDevice(FProgramId::FromName("GpuScene.MotionVector.Export"),
				EShaderStageType::Compute,{},Spirv,&Key,&Error) || Spirv.empty() || !Key.IsValid())
			return Fail(Error,std::format("Could not acquire GpuScene.MotionVector.Export: {}",Error));
		FRHIComputePipelineDesc P;
		P.ComputeSpirv = Spirv;
		P.PushConstantBytes = 0;
		P.UniformBindingCount = 1;
		P.SampledTextureBindingCount = 0;
		P.StorageBufferBindingCount = 3;
		P.StorageImageBindingCount = 1;
		P.DebugName = "GpuScene.MotionVector.Export";
		Pipeline = Render->GetOrCreateComputePipeline(P);
		if (!Pipeline.IsValid()) return Fail(Error,"Could not create GpuScene.MotionVector.Export pipeline");
		Rhi = Hardware;
		Device = Generation;
		Desc = InDesc;
		return true;
	}

	bool Close() override
	{
		if (Recording) return false;
		Pipeline = {};
		Desc = {};
		Rhi = nullptr;
		ActiveGraph = nullptr;
		return true;
	}

	bool Record(IRDGBuilder& Graph,const FView& Camera,const FSceneFrame& Scene,
		const FVertexFrame& Vertex,const FDepthFrame& Depth,const FMotionVectorCamera& MotionCamera,
		FRDGTextureHandle VelocityOut,std::string& Error) override
	{
		Error.clear();
		const auto Reject = [&](const char* Reason)
		{
			Graph.FailFrame();
			return Fail(Error,Reason);
		};
		FMat4 R, P;
		if (!Current() || (Recording && ActiveGraph!=&Graph))
			return Reject("Motion vector export unavailable or busy");
		if (!std::isfinite(MotionCamera.JitterPixels.X) || !std::isfinite(MotionCamera.JitterPixels.Y) ||
			!FiniteMatrix(MotionCamera.CurrInvViewProj) || !FiniteMatrix(MotionCamera.PrevViewProj))
			return Reject("Motion vector camera must carry finite matrices and jitter");
		if (!Camera.Matrices(R,P) || !Camera.Width || !Camera.Height)
			return Reject("Motion vector export requires a valid camera");
		// All three inputs must be the publications of exactly this camera and
		// graph. The depth recording retains the vertex recording, which retains
		// the scene recording: that chain is the lease that distinguishes equal
		// numeric view identifiers.
		if (!Scene.Recording || !Vertex.Recording || !Depth.Recording)
			return Reject("Motion vector export requires frame publications");
		const auto& SceneLease = *Scene.Recording;
		if (SceneLease.Graph!=&Graph)
			return Reject("Motion vector export requires this graph's scene publication");
		if (SceneLease.Table!=Scene.Table || SceneLease.Snapshot!=Scene.Snapshot ||
			SceneLease.Session!=Scene.Session || !Scene.Table.IsValid())
			return Reject("Motion vector export scene publication identity mismatch");
		if (Vertex.Recording->Scene!=Scene.Recording || Vertex.Recording->Tasks!=Vertex.Tasks ||
			Vertex.SceneSnapshot!=Scene.Snapshot || Vertex.View!=Camera.View)
			return Reject("Motion vector export requires this graph's vertex publication");
		if (Depth.Recording->Inputs!=Vertex.Recording)
			return Reject("Motion vector export depth does not belong to this vertex publication");
		FDepthFrame DepthCopy = Depth;
		if (!Detail::Depth::MatchesDepth(Graph,SceneLease.FrameSlot,Camera,DepthCopy))
			return Reject("Motion vector export requires this graph's depth publication");
		if (Depth.View!=Camera.View || Depth.Width!=Camera.Width || Depth.Height!=Camera.Height ||
			Vertex.View!=Camera.View || Depth.SceneSnapshot!=Scene.Snapshot)
			return Reject("Motion vector export view domains differ");
		const U64 Pixels64 = U64(Camera.Width)*Camera.Height;
		if (!Pixels64 || Pixels64>UINT32_MAX)
			return Reject("Motion vector export extent is not representable");
		if (!VelocityOut.IsValid())
			return Reject("Motion vector export requires an output texture");
		const auto Extent = Graph.GetTextureExtent(VelocityOut);
		if (Extent.Width!=Camera.Width || Extent.Height!=Camera.Height ||
			Graph.GetTextureFormat(VelocityOut)!=Desc.VelocityFormat)
			return Reject("Motion vector export output texture extent or format mismatch");

		FMotionVectorParams Work;
		Work.CurrInvViewProj = MotionCamera.CurrInvViewProj;
		Work.PrevViewProj = MotionCamera.PrevViewProj;
		Work.ExtentAndJitter = FVec4{ static_cast<float>(Camera.Width),static_cast<float>(Camera.Height),
			MotionCamera.JitterPixels.X,MotionCamera.JitterPixels.Y };
		Work.Meta = { static_cast<U32>(Scene.Snapshot),static_cast<U32>(Scene.Snapshot>>32),
			MotionCamera.bCameraCut?1u:0u,0u };

		// The parameter buffer is frame-local: the RDG's per-slot transient pool
		// recycles it across frames (zero persistent handles to close) and a second
		// view of the same graph simply receives a second entry.
		FRHIBufferDesc ParamsDesc{};
		ParamsDesc.SizeBytes = sizeof(FMotionVectorParams);
		ParamsDesc.Usage = ERHIBufferUsage::Uniform;
		ParamsDesc.Memory = ERHIMemoryUsage::CpuToGpu;
		ParamsDesc.DebugName = "MotionVector.Params";
		const FRDGBufferHandle Params = Graph.CreateTransientBuffer(ParamsDesc);
		if (!Params.IsValid()) return Reject("Motion vector parameter buffer budget exhausted");

		const FRDGBufferHandle Table = Scene.Table;
		const FRDGBufferHandle Tasks = Vertex.Tasks;
		const FRDGBufferHandle DepthTarget = Depth.Depth;
		const FRDGTextureHandle Output = VelocityOut;
		const FRHIComputePipelineHandle PipelineValue = Pipeline;
		const U32 Pixels = static_cast<U32>(Pixels64);
		const U32 Groups = (Pixels+63u)/64u;
		IRHI* const DevicePtr = Rhi;
		if (!Graph.AddPass("MotionVector.Export",[=](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.ReadBuffer(Params,EState::ShaderRead);
				B.ReadBuffer(Table,EState::ShaderRead);
				B.ReadBuffer(Tasks,EState::ShaderRead);
				B.ReadBuffer(DepthTarget,EState::ShaderRead);
				B.WriteTexture(Output,ERHITextureState::StorageWrite);
				return [=](const FRDGPassContext& Ctx)
				{
					auto& L = Ctx.CommandList;
					const FRHIBufferHandle ParamsHandle = Ctx.GetRHIBuffer(Params);
					if (!ParamsHandle.IsValid() ||
						!DevicePtr->UploadBuffer(ParamsHandle,
							std::as_bytes(std::span<const FMotionVectorParams>(&Work,1))))
					{
						L.FailRecording();
						return;
					}
					L.BindComputePipeline(PipelineValue);
					L.BindUniformBuffer(0u,ParamsHandle);
					L.BindStorageBuffer(0u,Ctx.GetRHIBuffer(Table));
					L.BindStorageBuffer(1u,Ctx.GetRHIBuffer(Tasks));
					L.BindStorageBuffer(2u,Ctx.GetRHIBuffer(DepthTarget));
					L.BindStorageTexture(0u,Ctx.GetRHITexture(Output));
					L.Dispatch(Groups,1u,1u);
				};
			}).IsValid())
			return Reject("Motion vector export pass recording failed");
		Recording = true;
		ActiveGraph = &Graph;
		Graph.OnFrameSubmitted([this](const FRHIFrameReceipt&)
		{
			Recording = false;
			ActiveGraph = nullptr;
		});
		return true;
	}
};
} // namespace

std::unique_ptr<IMotionVectorExport> MakeMotionVectorExport()
{
	return std::make_unique<FMotionVectorExport>();
}
} // namespace Maho::GpuScene
