/// Publish the final depth and linear HDR irradiance as sampled textures.
/// One compute pass reads the exact graph publications of the view and writes
/// two storage images; no post-process plugin type is referenced from here.
/// UE 5.6 NaniteDepthExport.usf:180-206 and SceneDepth publish the same final
/// reverse-Z surface depth for temporal consumers.
#include "IndirectPublication.h"

#include <GpuScene/IFrameExport.h>
#include <GpuScene/IScreenSpaceReflections.h>
#include <GpuScene/ISurfaceMaterial.h>

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace PageStreaming;

#include "FrameExportDepth.generated.h"
#include "FrameExportPixels.generated.h"
#include "FrameExportWork.generated.h"
#include "FrameExportReflectionSsr.generated.h"
#include "FrameExportReflectionSsgi.generated.h"
#include "FrameExportReflectionMaterial.generated.h"
#include "FrameExportReflectionWork.generated.h"

/// The generated push block numbers; the mirror is only the CPU staging
/// struct for PushComputeConstants and is pinned member by member below.
struct FFrameExportWork
{
	U32 Width{}, Height{};
	float ExposureScale{};
};

/// The composite export push block; Flags bit 0 is SSR, bit 1 SSGI and bit 2
/// the Wave 2M packed material codec.
struct FFrameExportReflectionWork
{
	U32 Width{}, Height{};
	float ExposureScale{};
	U32 Flags{};
};

static_assert(KFrameExportDepthBinding==KStorageBufferBindingBase &&
	KFrameExportPixelsBinding==KStorageBufferBindingBase+1,
	"Frame export reads the depth and irradiance publications at slots 0 and 1");
static_assert(KFrameExportReflectionSsrBinding==KStorageBufferBindingBase+2 &&
	KFrameExportReflectionSsgiBinding==KStorageBufferBindingBase+3 &&
	KFrameExportReflectionMaterialBinding==KStorageBufferBindingBase+4,
	"Frame export reflection reads the SSR, SSGI and material publications at slots 2..4");
static_assert(KFrameExportWorkBlockBytes==sizeof(FFrameExportWork) &&
	KFrameExportWorkBlockBytes<=128 &&
	KFrameExportWorkOffset_Width==offsetof(FFrameExportWork,Width) &&
	KFrameExportWorkOffset_Height==offsetof(FFrameExportWork,Height) &&
	KFrameExportWorkOffset_ExposureScale==offsetof(FFrameExportWork,ExposureScale));
static_assert(KFrameExportReflectionWorkBlockBytes==sizeof(FFrameExportReflectionWork) &&
	KFrameExportReflectionWorkBlockBytes<=128 &&
	KFrameExportReflectionWorkOffset_Width==offsetof(FFrameExportReflectionWork,Width) &&
	KFrameExportReflectionWorkOffset_Height==offsetof(FFrameExportReflectionWork,Height) &&
	KFrameExportReflectionWorkOffset_ExposureScale==offsetof(FFrameExportReflectionWork,ExposureScale) &&
	KFrameExportReflectionWorkOffset_Flags==offsetof(FFrameExportReflectionWork,Flags));

class FFrameExport final : public IFrameExport
{
	IRHI* Rhi{};
	U64 Device{};
	bool Recording{};
	FFrameExportDesc Desc{};
	FRHIComputePipelineHandle Pipeline;
	FRHIComputePipelineHandle ReflectionPipeline;

	bool Current() const
	{
		return Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

	bool EnsureReflectionPipeline(std::string& Error)
	{
		if (ReflectionPipeline.IsValid()) return true;
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		if (!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Frame export reflection requires renderer and shader library");
		FProgramKey Key;
		FWords Spirv;
		if (!Library->AcquireProgramForDevice(FProgramId::FromName("GpuScene.Frame.ExportReflection"),
				EShaderStageType::Compute,{},Spirv,&Key,&Error) || Spirv.empty() || !Key.IsValid())
			return Fail(Error,std::format("Could not acquire GpuScene.Frame.ExportReflection: {}",Error));
		FRHIComputePipelineDesc P;
		P.ComputeSpirv = Spirv;
		P.PushConstantBytes = KFrameExportReflectionWorkBlockBytes;
		P.StorageBufferBindingCount = 5;
		P.StorageImageBindingCount = 2;
		P.DebugName = "GpuScene.Frame.ExportReflection";
		ReflectionPipeline = Render->GetOrCreateComputePipeline(P);
		if (!ReflectionPipeline.IsValid())
			return Fail(Error,"Could not create GpuScene.Frame.ExportReflection pipeline");
		return true;
	}

public:
	bool Initialize(const FFrameExportDesc& InDesc,std::string& Error) override
	{
		Error.clear();
		if (Rhi) return Fail(Error,"Frame export already open");
		if (!std::isfinite(InDesc.ExposureScale) || InDesc.ExposureScale<0.0f ||
			InDesc.ColorFormat!=ERHIFormat::R16G16B16A16_SFloat ||
			InDesc.DepthFormat!=ERHIFormat::R32_SFloat)
			return Fail(Error,"Frame export requires rgba16f colour, r32f depth and finite non-negative exposure");
		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized()?Hardware->GetDeviceGeneration():0;
		if (!Generation || !Hardware->GetFramesInFlight() || Hardware->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Frame export requires device, renderer and shader library");
		FProgramKey Key;
		FWords Spirv;
		if (!Library->AcquireProgramForDevice(FProgramId::FromName("GpuScene.Frame.Export"),
				EShaderStageType::Compute,{},Spirv,&Key,&Error) || Spirv.empty() || !Key.IsValid())
			return Fail(Error,std::format("Could not acquire GpuScene.Frame.Export: {}",Error));
		FRHIComputePipelineDesc P;
		P.ComputeSpirv = Spirv;
		P.PushConstantBytes = KFrameExportWorkBlockBytes;
		P.StorageBufferBindingCount = 2;
		P.StorageImageBindingCount = 2;
		P.DebugName = "GpuScene.Frame.Export";
		Pipeline = Render->GetOrCreateComputePipeline(P);
		if (!Pipeline.IsValid()) return Fail(Error,"Could not create GpuScene.Frame.Export pipeline");
		Rhi = Hardware;
		Device = Generation;
		Desc = InDesc;
		return true;
	}

	bool Close() override
	{
		if (Recording) return false;
		Pipeline = {};
		ReflectionPipeline = {};
		Desc = {};
		Rhi = nullptr;
		return true;
	}

	bool Record(IRDGBuilder& Graph,const FView& Camera,const FDepthFrame& Depth,
		const FIndirectFrame& Indirect,FRDGTextureHandle HdrColorOut,FRDGTextureHandle DepthOut,
		float ExposureScale,std::string& Error) override
	{
		return RecordWithReflection(Graph,Camera,Depth,Indirect,FFrameExportReflection{},
			HdrColorOut,DepthOut,ExposureScale,Error);
	}

	bool RecordWithReflection(IRDGBuilder& Graph,const FView& Camera,const FDepthFrame& Depth,
		const FIndirectFrame& Indirect,const FFrameExportReflection& Reflection,
		FRDGTextureHandle HdrColorOut,FRDGTextureHandle DepthOut,float ExposureScale,
		std::string& Error) override
	{
		Error.clear();
		const auto Reject = [&](const char* Reason)
		{
			Graph.FailFrame();
			return Fail(Error,Reason);
		};
		FMat4 R, P;
		if (!Current() || Recording) return Reject("Frame export unavailable or busy");
		if (!std::isfinite(ExposureScale) || ExposureScale<0.0f)
			return Reject("Frame export exposure must be finite and non-negative");
		if (!Camera.Matrices(R,P) || !Camera.Width || !Camera.Height)
			return Reject("Frame export requires a valid camera");
		// Both inputs must be the publications of exactly this camera and
		// graph. The indirect chain retains the depth producer handle, which
		// is the lease that distinguishes equal numeric view identifiers.
		if (!Depth.Recording || !Indirect.Recording) return Reject("Frame export requires frame publications");
		const auto& Inputs = Depth.Recording->Inputs;
		if (!Inputs || !Inputs->Scene || Inputs->Scene->Graph!=&Graph ||
			!Indirect.Recording->Lighting || !Indirect.Recording->Lighting->Grid ||
			Indirect.Recording->Lighting->Grid->Source!=Depth.Recording)
			return Reject("Frame export requires this graph's depth and indirect publications");
		FDepthFrame PublishedDepth = Depth;
		PublishedDepth.Recording.reset();
		FIndirectFrame PublishedIndirect = Indirect;
		PublishedIndirect.Recording.reset();
		if (Depth.Recording->Published!=PublishedDepth ||
			Indirect.Recording->Published!=PublishedIndirect)
			return Reject("Frame export input frame identity mismatch");
		if (Indirect.View!=Depth.View || Indirect.Width!=Depth.Width || Indirect.Height!=Depth.Height ||
			Indirect.SceneSnapshot!=Depth.SceneSnapshot || Indirect.GeometrySnapshot!=Depth.GeometrySnapshot ||
			Indirect.TextureSnapshot!=Depth.TextureSnapshot ||
			Depth.View!=Camera.View || Depth.Width!=Camera.Width || Depth.Height!=Camera.Height)
			return Reject("Frame export depth and indirect domains differ");
		const auto Same = [](FVec3 A,FVec3 B){ return A.X==B.X && A.Y==B.Y && A.Z==B.Z; };
		const auto& C = Inputs->Camera;
		if (C.View!=Camera.View || C.TextureView!=Camera.TextureView ||
			!Same(C.Position,Camera.Position) || !Same(C.Target,Camera.Target) ||
			C.FovYRadians!=Camera.FovYRadians || C.NearZ!=Camera.NearZ || C.FarZ!=Camera.FarZ ||
			C.Width!=Camera.Width || C.Height!=Camera.Height || C.PixelError!=Camera.PixelError ||
			C.JitterPixels.X!=Camera.JitterPixels.X || C.JitterPixels.Y!=Camera.JitterPixels.Y)
			return Reject("Frame export camera differs from the depth publisher");
		const U32 Pixels = Camera.Width*Camera.Height;
		if (!Pixels || Graph.GetBufferSize(Depth.Depth)<4*VisibilityOrderOffset(Pixels) ||
			Graph.GetBufferSize(Indirect.Pixels)!=4ull*Pixels*KIndirectPixelWords)
			return Reject("Frame export depth or irradiance buffer size mismatch");
		if (!HdrColorOut.IsValid() || !DepthOut.IsValid() || HdrColorOut==DepthOut)
			return Reject("Frame export requires two distinct output textures");
		const auto HdrExtent = Graph.GetTextureExtent(HdrColorOut);
		const auto DepthExtent = Graph.GetTextureExtent(DepthOut);
		if (HdrExtent.Width!=Camera.Width || HdrExtent.Height!=Camera.Height ||
			DepthExtent.Width!=Camera.Width || DepthExtent.Height!=Camera.Height ||
			Graph.GetTextureFormat(HdrColorOut)!=Desc.ColorFormat ||
			Graph.GetTextureFormat(DepthOut)!=Desc.DepthFormat)
			return Reject("Frame export output texture extent or format mismatch");

		// The composite is an opt-in variant of this same pass. A disabled
		// descriptor takes the exact pre-existing path, with no acquisition,
		// binding or shader change.
		const bool Composite = Reflection.AnyEnabled();
		if (Composite && !Reflection.PackedMaterial)
			return Reject("Frame export reflection requires the compact material GBuffer");
		FRDGBufferHandle SsrBuffer = Indirect.Pixels;
		FRDGBufferHandle SsgiBuffer = Indirect.Pixels;
		FRDGBufferHandle MaterialBuffer = Indirect.Pixels;
		if (Composite)
		{
			if (Reflection.SsrEnabled &&
				(!Reflection.SsrPixels.IsValid() ||
				 Graph.GetBufferSize(Reflection.SsrPixels)<4ull*Pixels*KSsrPixelWords))
				return Reject("Frame export SSR publication is missing or too small");
			if (Reflection.SsgiEnabled &&
				(!Reflection.SsgiPixels.IsValid() ||
				 Graph.GetBufferSize(Reflection.SsgiPixels)<4ull*Pixels*KSsgiPixelWords))
				return Reject("Frame export SSGI publication is missing or too small");
			if (!Reflection.MaterialGBuffer.IsValid() ||
				Graph.GetBufferSize(Reflection.MaterialGBuffer)<4ull*Pixels*KMaterialGBufferWords)
				return Reject("Frame export material GBuffer is missing or too small");
			if (Reflection.SsrEnabled) SsrBuffer = Reflection.SsrPixels;
			if (Reflection.SsgiEnabled) SsgiBuffer = Reflection.SsgiPixels;
			MaterialBuffer = Reflection.MaterialGBuffer;
			if (!EnsureReflectionPipeline(Error)) return Reject("Frame export reflection pipeline unavailable");
		}

		const FFrameExportWork Work{Camera.Width,Camera.Height,ExposureScale};
		const U32 ReflectionFlags = (Reflection.SsrEnabled?1u:0u)|(Reflection.SsgiEnabled?2u:0u)|
			(Composite?4u:0u);
		const FFrameExportReflectionWork ReflectionWork{Camera.Width,Camera.Height,ExposureScale,
			ReflectionFlags};
		const auto DepthBuffer = Depth.Depth;
		const auto PixelBuffer = Indirect.Pixels;
		const auto PipelineValue = Pipeline;
		const auto ReflectionPipelineValue = ReflectionPipeline;
		if (!Graph.AddPass(Composite?"Frame.ExportReflection":"Frame.Export",
			[=](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.ReadBuffer(DepthBuffer,ERHIBufferState::ShaderRead);
				B.ReadBuffer(PixelBuffer,ERHIBufferState::ShaderRead);
				if (Composite)
				{
					if (Reflection.SsrEnabled) B.ReadBuffer(SsrBuffer,ERHIBufferState::ShaderRead);
					if (Reflection.SsgiEnabled) B.ReadBuffer(SsgiBuffer,ERHIBufferState::ShaderRead);
					B.ReadBuffer(MaterialBuffer,ERHIBufferState::ShaderRead);
				}
				B.WriteTexture(HdrColorOut,ERHITextureState::StorageWrite);
				B.WriteTexture(DepthOut,ERHITextureState::StorageWrite);
				return [=](const FRDGPassContext& Ctx)
				{
					auto& L = Ctx.CommandList;
					L.BindComputePipeline(Composite?ReflectionPipelineValue:PipelineValue);
					if (Composite)
					{
						L.PushComputeConstants(ReflectionPipelineValue,0,
							sizeof(FFrameExportReflectionWork),&ReflectionWork);
						L.BindStorageBuffer(0,Ctx.GetRHIBuffer(DepthBuffer));
						L.BindStorageBuffer(1,Ctx.GetRHIBuffer(PixelBuffer));
						L.BindStorageBuffer(2,Ctx.GetRHIBuffer(SsrBuffer));
						L.BindStorageBuffer(3,Ctx.GetRHIBuffer(SsgiBuffer));
						L.BindStorageBuffer(4,Ctx.GetRHIBuffer(MaterialBuffer));
					}
					else
					{
						L.PushComputeConstants(PipelineValue,0,sizeof(FFrameExportWork),&Work);
						L.BindStorageBuffer(0,Ctx.GetRHIBuffer(DepthBuffer));
						L.BindStorageBuffer(1,Ctx.GetRHIBuffer(PixelBuffer));
					}
					// Shader binding 20 is the depth image, 21 the colour image.
					L.BindStorageTexture(0,Ctx.GetRHITexture(DepthOut));
					L.BindStorageTexture(1,Ctx.GetRHITexture(HdrColorOut));
					L.Dispatch((Pixels+63u)/64u,1u,1u);
				};
			}).IsValid())
			return Reject("Frame export pass recording failed");
		Recording = true;
		Graph.OnFrameSubmitted([this](const FRHIFrameReceipt&)
		{
			Recording = false;
		});
		return true;
	}
};
} // namespace

std::unique_ptr<IFrameExport> MakeFrameExport()
{
	return std::make_unique<FFrameExport>();
}
} // namespace Maho::GpuScene
