/// Hi-Z screen-space reflections, single-bounce screen-space diffuse indirect
/// and their shared temporal filter. See
/// docs/ue_distill/RenderIblSsrSsgi_UE56_DISTILL.md and
/// docs/ue_distill/RenderGtaoContactShadows_UE56_DISTILL.md (the screen-space
/// publication pattern this service follows).
#include "ScreenSpaceReflectionsPasses.h"

#include <cmath>
#include <format>
#include <span>
#include <utility>

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace Detail::Ssr;
using namespace PageStreaming;
using EState = ERHIBufferState;
using EUsage = ERHIBufferUsage;

/// Relative linear-depth tolerance for the temporal disocclusion test. The
/// previous depth is stored as a linear view depth, so this is a world-unit
/// ratio and not a near/far-dependent reverse-Z value.
constexpr float KTemporalDepthThreshold = 0.05f;

struct FReflectionPending
{
	FScreenSpaceReflectionsFrame Frame;
	FRHIFrameReceipt Receipt;
	U64 SsrOffset{}, SsgiOffset{};
};

struct FHistoryCommit
{
	U32 Width{}, Height{}, View{};
	U32 SsrWrite{}, SsgiWrite{};
	bool SsrTemporal{}, SsgiTemporal{};
};

struct FHistorySet
{
	FRHIBufferHandle Pixels[2]{};
	FRHIBufferHandle Depth[2]{};
	FRHIBufferDesc PixelDesc{};
	FRHIBufferDesc DepthDesc{};
	U32 Current{};
	U32 Width{}, Height{}, View{};
	bool Valid{};
};

bool ValidDesc(const FScreenSpaceReflectionsDesc& D)
{
	if (D.Ssr.Enabled)
	{
		const auto& S = D.Ssr;
		if (S.NumRays<1 || S.NumRays>32 || S.NumSteps<1 || S.NumSteps>32 ||
			!std::isfinite(S.MaxRoughness) || !(S.MaxRoughness>0.0f) || S.MaxRoughness>1.0f ||
			!std::isfinite(S.Intensity) || S.Intensity<0.0f ||
			!std::isfinite(S.SlopeCompareToleranceScale) || !(S.SlopeCompareToleranceScale>0.0f))
			return false;
		if (!std::isfinite(S.Thickness) || !(S.Thickness>0.0f) ||
			!std::isfinite(S.TemporalBlendWeight) || S.TemporalBlendWeight<0.0f ||
			S.TemporalBlendWeight>1.0f)
			return false;
	}
	if (D.Ssgi.Enabled)
	{
		const auto& S = D.Ssgi;
		if (S.NumRays<1 || S.NumRays>32 || S.NumSteps<1 || S.NumSteps>32 ||
			!std::isfinite(S.Intensity) || S.Intensity<0.0f ||
			!std::isfinite(S.SlopeCompareToleranceScale) || !(S.SlopeCompareToleranceScale>0.0f) ||
			!std::isfinite(S.Thickness) || !(S.Thickness>0.0f) ||
			!std::isfinite(S.MaxRayDistance) || !(S.MaxRayDistance>0.0f) ||
			!std::isfinite(S.MaxRadiance) || !(S.MaxRadiance>0.0f) ||
			!std::isfinite(S.TemporalBlendWeight) || S.TemporalBlendWeight<0.0f ||
			S.TemporalBlendWeight>1.0f)
			return false;
	}
	const auto& M = D.Material;
	if (!std::isfinite(M.DefaultRoughness) || M.DefaultRoughness<0.0f || M.DefaultRoughness>1.0f ||
		!std::isfinite(M.DefaultMetallic) || M.DefaultMetallic<0.0f || M.DefaultMetallic>1.0f ||
		!std::isfinite(M.DefaultSpecular) || M.DefaultSpecular<0.0f || M.DefaultSpecular>1.0f)
		return false;
	for (const float Component : {M.DefaultBaseColor.X,M.DefaultBaseColor.Y,M.DefaultBaseColor.Z})
		if (!std::isfinite(Component) || Component<0.0f || Component>1.0f) return false;
	if (M.MaterialBufferValid && !M.MaterialBuffer.IsValid()) return false;

	const auto& I = D.Ibl;
	if (!std::isfinite(I.Intensity) || I.Intensity<0.0f) return false;
	if (I.SpecularMipCount>32) return false;
	if (I.AnalyticSky.Present)
	{
		const auto& Sky = I.AnalyticSky;
		for (const float Component : {Sky.Color.X,Sky.Color.Y,Sky.Color.Z,
			Sky.Lower.X,Sky.Lower.Y,Sky.Lower.Z,Sky.Intensity})
			if (!std::isfinite(Component) || Component<0.0f) return false;
	}
	return true;
}

/// The depth publication was rasterized from FDepthWork's camera basis and
/// reverse-Z projection coefficients; the trace uses those exact values rather
/// than a second camera transform (KScreenSpaceOcclusionCommonGlsl does the
/// same for GTAO).
void CurrentCamera(const FDepthWork& W,U32 Width,U32 Height,FVec4& Right,FVec4& Up,
	FVec4& Forward,FVec4& CameraPos,FVec4& Projection,FVec4& JitterNdc)
{
	Right = {W.Right.X,W.Right.Y,W.Right.Z,0.0f};
	Up = {W.Up.X,W.Up.Y,W.Up.Z,0.0f};
	Forward = {W.Forward.X,W.Forward.Y,W.Forward.Z,0.0f};
	CameraPos = {W.Eye.X,W.Eye.Y,W.Eye.Z,1.0f};
	Projection = {W.ScaleX,W.ScaleY,W.DepthA,W.DepthB};
	const FVec2 Jitter = UnpackJitterPixels(W.PackedJitter);
	JitterNdc = {2.0f*Jitter.X/static_cast<float>(Width),
		2.0f*Jitter.Y/static_cast<float>(Height),0.0f,0.0f};
}

bool PreviousCamera(const FView& Camera,FVec4& Right,FVec4& Up,FVec4& Forward,
	FVec4& CameraPos,FVec4& Projection,FVec4& JitterNdc)
{
	FMat4 R,P;
	if (!Camera.Matrices(R,P)) return false;
	Right = {R.At(0,0),R.At(1,0),R.At(2,0),0.0f};
	Up = {R.At(0,1),R.At(1,1),R.At(2,1),0.0f};
	Forward = {-R.At(0,2),-R.At(1,2),-R.At(2,2),0.0f};
	CameraPos = {Camera.Position.X,Camera.Position.Y,Camera.Position.Z,1.0f};
	Projection = {P.At(0,0),P.At(1,1),P.At(2,2),P.At(3,2)};
	const FVec2 Jitter = UnpackJitterPixels(PackJitterPixels(Camera.JitterPixels));
	JitterNdc = {2.0f*Jitter.X/static_cast<float>(Camera.Width),
		2.0f*Jitter.Y/static_cast<float>(Camera.Height),0.0f,0.0f};
	return std::isfinite(Projection.X) && std::isfinite(Projection.Y) &&
		std::isfinite(Projection.Z) && std::isfinite(Projection.W);
}

bool DecodeHeader(const FScreenSpaceReflectionsFrame& F,FScreenSpaceReflectionsResult& R,
	std::string& Error)
{
	const auto& H = R.Header;
	R.Version = H[0];
	R.View = H[1];
	R.Width = H[2];
	R.Height = H[3];
	R.SceneSnapshot = Pair(H[4],H[5]);
	R.GeometrySnapshot = Pair(H[6],H[7]);
	R.TextureSnapshot = Pair(H[8],H[9]);
	R.Revision = Pair(H[10],H[11]);
	R.Fault = H[12];
	R.Covered = H[13];
	R.SsrEvaluated = H[14];
	R.SsrHits = H[15];
	R.SsgiEvaluated = H[16];
	R.SsgiHits = H[17];
	if (R.Fault) return Fail(Error,std::format("Screen-space reflections fault {} in view {}",
		R.Fault,F.View));
	if (R.Version!=KScreenSpaceReflectionsVersion || R.View!=F.View || R.Width!=F.Width ||
		R.Height!=F.Height || R.SceneSnapshot!=F.SceneSnapshot ||
		R.GeometrySnapshot!=F.GeometrySnapshot || R.TextureSnapshot!=F.TextureSnapshot ||
		R.Revision!=F.Revision)
		return Fail(Error,"Screen-space reflections publication mismatch");
	for (U32 I=18; I<KScreenSpaceReflectionsHeaderWords; ++I)
		if (H[I]) return Fail(Error,"Screen-space reflections reserved header word nonzero");
	const U32 Pixels = F.Width*F.Height;
	if (R.Covered>Pixels || R.SsrEvaluated>R.Covered || R.SsrHits>R.SsrEvaluated ||
		R.SsgiEvaluated>R.Covered || R.SsgiHits>R.SsgiEvaluated ||
		(!F.Desc.Ssr.Enabled && (R.SsrEvaluated || R.SsrHits)) ||
		(!F.Desc.Ssgi.Enabled && (R.SsgiEvaluated || R.SsgiHits)) ||
		(!F.Desc.Ssr.Enabled && !F.Desc.Ssgi.Enabled))
		return Fail(Error,"Screen-space reflections receiver or mechanism counts invalid");
	return true;
}

bool CheckSsrPixels(const FScreenSpaceReflectionsResult& R)
{
	const U32 Pixels = R.Width*R.Height;
	if (R.SsrPixels.size()!=U64(Pixels)*KSsrPixelWords) return false;
	for (U32 I=0; I<Pixels; ++I)
	{
		const auto* P = R.SsrPixels.data()+U64(I)*KSsrPixelWords;
		const float X = Float(P[0]), Y = Float(P[1]), Z = Float(P[2]), A = Float(P[3]);
		if (!std::isfinite(X) || !std::isfinite(Y) || !std::isfinite(Z) || !std::isfinite(A))
			return false;
		if (X<0.0f || Y<0.0f || Z<0.0f || A<0.0f || A>1.0f) return false;
	}
	return true;
}

bool CheckSsgiPixels(const FScreenSpaceReflectionsResult& R,float MaxRadiance)
{
	const U32 Pixels = R.Width*R.Height;
	if (R.SsgiPixels.size()!=U64(Pixels)*KSsgiPixelWords) return false;
	const float Limit = MaxRadiance*1.001f+1.0e-4f;
	for (U32 I=0; I<Pixels; ++I)
	{
		const auto* P = R.SsgiPixels.data()+U64(I)*KSsgiPixelWords;
		const float X = Float(P[0]), Y = Float(P[1]), Z = Float(P[2]), A = Float(P[3]);
		if (!std::isfinite(X) || !std::isfinite(Y) || !std::isfinite(Z) || !std::isfinite(A))
			return false;
		if (X<0.0f || Y<0.0f || Z<0.0f || X>Limit || Y>Limit || Z>Limit || A<0.0f || A>1.0f)
			return false;
	}
	return true;
}

class FScreenSpaceReflections final : public IScreenSpaceReflections
{
	IRHI* Rhi{};
	U64 Device{};
	U32 Limit{};
	bool Inspection{}, Recording{};
	FScreenSpaceReflectionsPasses Passes;
	FPageTransferRing Ring;
	std::vector<FReflectionPending> Pending;
	FHistorySet SsrHistory, SsgiHistory;
	// Internal fallback resources. Invalid external handles bind these instead
	// of a null descriptor; the shader's flags guarantee they are never read.
	FRHIBufferHandle DummyBuffer;
	FRHITextureHandle DummyCube, DummyBrdf;
	FRHITextureDesc DummyCubeDesc, DummyBrdfDesc;

	bool Current() const
	{
		return Limit && Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

	void DestroyBuffer(IRHI& Hardware,FRHIBufferHandle& Buffer)
	{
		if (Buffer.IsValid()) Hardware.DestroyBuffer(Buffer);
		Buffer = {};
	}

	void DestroyResourceSet(IRHI& Hardware,FHistorySet& Set)
	{
		for (auto& Buffer : Set.Pixels) DestroyBuffer(Hardware,Buffer);
		for (auto& Buffer : Set.Depth) DestroyBuffer(Hardware,Buffer);
		Set = {};
	}

	void DestroyDeviceResources(IRHI& Hardware)
	{
		DestroyResourceSet(Hardware,SsrHistory);
		DestroyResourceSet(Hardware,SsgiHistory);
		DestroyBuffer(Hardware,DummyBuffer);
		if (DummyCube.IsValid()) Hardware.DestroyTexture(DummyCube);
		if (DummyBrdf.IsValid()) Hardware.DestroyTexture(DummyBrdf);
		DummyCube = {};
		DummyBrdf = {};
		DummyCubeDesc = {};
		DummyBrdfDesc = {};
	}

	bool CreateResourceSet(IRHI& Hardware,U32 MaxPixels,const char* PixelName,const char* DepthName,
		FHistorySet& Set)
	{
		Set = {};
		Set.PixelDesc = {SsrBytes(MaxPixels),EUsage::Storage,ERHIMemoryUsage::GpuOnly,PixelName};
		Set.DepthDesc = {PrevDepthBytes(MaxPixels),EUsage::Storage,ERHIMemoryUsage::GpuOnly,DepthName};
		for (auto& Buffer : Set.Pixels)
		{
			Buffer = Hardware.CreateBuffer(Set.PixelDesc);
			if (!Buffer.IsValid()) { DestroyResourceSet(Hardware,Set); return false; }
		}
		for (auto& Buffer : Set.Depth)
		{
			Buffer = Hardware.CreateBuffer(Set.DepthDesc);
			if (!Buffer.IsValid()) { DestroyResourceSet(Hardware,Set); return false; }
		}
		return true;
	}

	bool CreateDummyResources(IRHI& Hardware)
	{
		FRHIBufferDesc BufferDesc{};
		BufferDesc.SizeBytes = 128;
		BufferDesc.Usage = EUsage::Storage;
		BufferDesc.Memory = ERHIMemoryUsage::GpuOnly;
		BufferDesc.DebugName = "Ssr.Dummy";
		DummyBuffer = Hardware.CreateBuffer(BufferDesc);
		if (!DummyBuffer.IsValid()) return false;

		FRHITextureDesc CubeDesc{};
		CubeDesc.Width = 1;
		CubeDesc.Height = 1;
		CubeDesc.MipLevels = 1;
		CubeDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		CubeDesc.Usage = ERHITextureUsage::Sampled;
		CubeDesc.Dimension = ERHITextureDimension::TextureCube;
		CubeDesc.DebugName = "Ssr.DummyCube";
		DummyCube = Hardware.CreateTexture(CubeDesc);
		if (!DummyCube.IsValid())
		{
			DestroyDeviceResources(Hardware);
			return false;
		}
		DummyCubeDesc = CubeDesc;
		DummyCubeDesc.DebugName = {};

		FRHITextureDesc LutDesc{};
		LutDesc.Width = 1;
		LutDesc.Height = 1;
		LutDesc.MipLevels = 1;
		LutDesc.Format = ERHIFormat::R16G16_SFloat;
		LutDesc.Usage = ERHITextureUsage::Sampled;
		LutDesc.Dimension = ERHITextureDimension::Texture2D;
		LutDesc.DebugName = "Ssr.DummyBrdf";
		DummyBrdf = Hardware.CreateTexture(LutDesc);
		if (!DummyBrdf.IsValid())
		{
			DestroyDeviceResources(Hardware);
			return false;
		}
		DummyBrdfDesc = LutDesc;
		DummyBrdfDesc.DebugName = {};
		return true;
	}

public:
	bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error) override
	{
		Error.clear();
		if (Rhi || !MaxPixels || MaxPixels>KMaxWords/KSsrPixelWords)
			return Fail(Error,"Invalid screen-space reflections lifetime or pixel capacity");
		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized()?Hardware->GetDeviceGeneration():0;
		if (!Generation || !Hardware->GetFramesInFlight() ||
			Hardware->GetFramesInFlight()>=UINT32_MAX || !Render || !Library ||
			!Library->IsLibraryLoaded())
			return Fail(Error,"Screen-space reflections requires device, renderer and shader library");
		if (!Passes.Initialize(*Render,*Library,Error)) return false;
		if (!CreateDummyResources(*Hardware)) return Fail(Error,"Screen-space reflections dummy allocation failed");
		if (!CreateResourceSet(*Hardware,MaxPixels,"Ssr.History","Ssr.PrevDepth",SsrHistory) ||
			!CreateResourceSet(*Hardware,MaxPixels,"Ssgi.History","Ssgi.PrevDepth",SsgiHistory))
		{
			DestroyDeviceResources(*Hardware);
			return Fail(Error,"Screen-space reflections history allocation failed");
		}
		const U32 Frames = Lo(Hardware->GetFramesInFlight());
		Pending.resize(Frames);
		if (!Ring.Initialize(*Hardware,ETransfer::Readback,
			{Frames,3,MaxFeedbackBytes(MaxPixels,AllowInspection)}))
		{
			DestroyDeviceResources(*Hardware);
			return Fail(Error,"Screen-space reflections readback allocation failed");
		}
		Rhi = Hardware;
		Device = Generation;
		Limit = MaxPixels;
		Inspection = AllowInspection;
		return true;
	}

	bool Close() override
	{
		if (Recording || !Ring.Close()) return false;
		Pending.clear();
		if (Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device)
			DestroyDeviceResources(*Rhi);
		Passes = {};
		Limit = 0;
		Rhi = nullptr;
		Device = 0;
		Inspection = false;
		return true;
	}

private:
	[[nodiscard]] bool HistoryContinuous(const FHistorySet& History,const FView& Camera,U32 Width,
		U32 Height) const
	{
		return History.Valid && History.Width==Width && History.Height==Height &&
			History.View==Camera.View;
	}

	bool Capture(IRDGBuilder& G,FReflectionPending& P)
	{
		auto& F = P.Frame;
		const U32 Pixels = F.Width*F.Height;
		F.ReadbackBytes = FeedbackBytes(F.Desc,Pixels,F.Inspect);
		U64 Offset{};
		if (!Ring.Capture(F.Readback,G,{F.Report},ReportBytes,Offset)) return false;
		if (F.Inspect && F.Desc.Ssr.Enabled)
		{
			if (!Ring.Capture(F.Readback,G,{F.SsrPixels},SsrBytes(Pixels),P.SsrOffset)) return false;
		}
		if (F.Inspect && F.Desc.Ssgi.Enabled)
		{
			if (!Ring.Capture(F.Readback,G,{F.SsgiPixels},SsgiBytes(Pixels),P.SsgiOffset)) return false;
		}
		return Ring.Record(F.Readback,G);
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FView& PrevCamera,
		bool HasPrevCamera,const FDepthFrame& Depth,const FSurfaceFrame& Surface,
		FRDGBufferHandle SourceRadiancePixels,const FScreenSpaceReflectionsDesc& Desc,bool Inspect,
		FScreenSpaceReflectionsFrame& Out,std::string& Error) override
	{
		Out = {};
		Error.clear();
		FReflectionPending P;
		auto& F = P.Frame;
		const auto Reject = [&](const char* Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			return Fail(Error,Reason);
		};
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection) ||
			!Camera.Width || !Camera.Height || U64(Camera.Width)*Camera.Height>Limit)
			return Reject("Invalid screen-space reflections device, slot, inspection mode or extent");
		if (!Desc.AnyEnabled() || !ValidDesc(Desc))
			return Reject("Invalid screen-space reflections descriptor");
		if (!Depth::MatchesDepth(G,Slot,Camera,Depth) ||
			!Surface::MatchesSurface(G,Slot,Camera,Depth,Surface) ||
			!Depth.Pyramid.IsValid() ||
			G.GetBufferSize(Depth.Pyramid)!=4ull*FDepthLayout(Depth.Width,Depth.Height).Words)
			return Reject("Screen-space reflections requires matching depth and surface publications");
		const U32 Width = Depth.Width, Height = Depth.Height, Pixels = Width*Height;
		if (!SourceRadiancePixels.IsValid() ||
			G.GetBufferSize(SourceRadiancePixels)<4ull*Pixels*KSourceRadiancePixelWords)
			return Reject("Screen-space reflections requires a matching source radiance publication");
		if (Desc.Material.MaterialBufferValid &&
			(!Desc.Material.MaterialBuffer.IsValid() ||
			 G.GetBufferSize(Desc.Material.MaterialBuffer)<4ull*Pixels*KMaterialPixelWords))
			return Reject("Screen-space reflections material buffer does not cover the view");
		if (HasPrevCamera)
		{
			if (PrevCamera.Width!=Width || PrevCamera.Height!=Height)
				return Reject("Screen-space reflections previous camera extent differs");
			FVec4 Right,Up,Forward,Position,Projection,Jitter;
			if (!PreviousCamera(PrevCamera,Right,Up,Forward,Position,Projection,Jitter))
				return Reject("Screen-space reflections previous camera is invalid");
		}

		F.SceneSnapshot = Depth.SceneSnapshot;
		F.GeometrySnapshot = Depth.GeometrySnapshot;
		F.TextureSnapshot = Depth.TextureSnapshot;
		F.Revision = 0;
		F.View = Depth.View;
		F.Width = Width;
		F.Height = Height;
		F.Desc = Desc;
		F.Inspect = Inspect;
		if (!Ring.Open(Slot,F.Readback)) return Reject("Screen-space reflections readback ring full");

		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto StorageTransfer = EUsage::Storage|EUsage::TransferSrc;
		F.Report = G.CreateTransientBuffer({ReportBytes,StorageTransfer,Memory,
			"ScreenSpaceReflections.Report"});
		if (!F.Report.IsValid()) return Reject("Screen-space reflections report allocation failed");

		const bool SsrEnabled = Desc.Ssr.Enabled;
		const bool SsgiEnabled = Desc.Ssgi.Enabled;
		const bool SsrTemporal = SsrEnabled && Desc.Ssr.TemporalFilter;
		const bool SsgiTemporal = SsgiEnabled && Desc.Ssgi.TemporalFilter;
		FRDGBufferHandle SsrRaw, SsrOutput, SsgiRaw, SsgiOutput;
		if (SsrEnabled)
		{
			SsrRaw = G.CreateTransientBuffer({SsrBytes(Pixels),StorageTransfer,Memory,"Ssr.Trace"});
			if (!SsrRaw.IsValid()) return Reject("Screen-space reflections SSR trace allocation failed");
			if (SsrTemporal)
			{
				SsrOutput = G.CreateTransientBuffer({SsrBytes(Pixels),StorageTransfer,Memory,
					"Ssr.Temporal"});
				if (!SsrOutput.IsValid()) return Reject("Screen-space reflections SSR output allocation failed");
				F.SsrPixels = SsrOutput;
			}
			else F.SsrPixels = SsrRaw;
		}
		if (SsgiEnabled)
		{
			SsgiRaw = G.CreateTransientBuffer({SsgiBytes(Pixels),StorageTransfer,Memory,"Ssgi.Trace"});
			if (!SsgiRaw.IsValid()) return Reject("Screen-space reflections SSGI trace allocation failed");
			if (SsgiTemporal)
			{
				SsgiOutput = G.CreateTransientBuffer({SsgiBytes(Pixels),StorageTransfer,Memory,
					"Ssgi.Temporal"});
				if (!SsgiOutput.IsValid()) return Reject("Screen-space reflections SSGI output allocation failed");
				F.SsgiPixels = SsgiOutput;
			}
			else F.SsgiPixels = SsgiRaw;
		}

		const auto& W = Depth.Recording->Work;
		FVec4 Right,Up,Forward,CameraPos,Projection,JitterNdc;
		CurrentCamera(W,Width,Height,Right,Up,Forward,CameraPos,Projection,JitterNdc);
		const U32 PyramidLevels = FDepthLayout(Width,Height).Count;
		const U32 RevisionLo = 0;

		if (!G.AddPass("Ssr.Reset",[Report=F.Report,Pipeline=Passes.SsrReset](
			IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Report,EState::StorageReadWrite);
				return [Report,Pipeline](const FRDGPassContext& C)
				{
					auto& L = C.CommandList;
					L.BindComputePipeline(Pipeline);
					L.BindStorageBuffer(0u,C.GetRHIBuffer(Report));
					L.Dispatch(1u,1u,1u);
				};
			}).IsValid())
			return Reject("Screen-space reflections reset pass recording failed");

		IRHI* const DevicePtr = Rhi;
		const bool HasCube = Desc.Ibl.SpecularCubemap.IsValid();
		const bool HasBrdf = Desc.Ibl.BrdfLut.IsValid();
		const bool HasSkySh = Desc.Ibl.SkyShBuffer.IsValid();
		const bool Analytic = Desc.Ibl.AnalyticSky.Present;
		const U32 MaterialValidFlag = Desc.Material.MaterialBufferValid?1u:0u;
		const FVec4 SkyUpper{Desc.Ibl.AnalyticSky.Color.X*Desc.Ibl.AnalyticSky.Intensity,
			Desc.Ibl.AnalyticSky.Color.Y*Desc.Ibl.AnalyticSky.Intensity,
			Desc.Ibl.AnalyticSky.Color.Z*Desc.Ibl.AnalyticSky.Intensity,0.0f};
		const FVec4 SkyLower{Desc.Ibl.AnalyticSky.Lower.X,Desc.Ibl.AnalyticSky.Lower.Y,
			Desc.Ibl.AnalyticSky.Lower.Z,0.0f};
		const FVec4 MaterialBaseColor{Desc.Material.DefaultBaseColor.X,Desc.Material.DefaultBaseColor.Y,
			Desc.Material.DefaultBaseColor.Z,0.0f};
		const FVec4 MaterialDefaults{Desc.Material.DefaultRoughness,Desc.Material.DefaultMetallic,
			Desc.Material.DefaultSpecular,Desc.Ssr.Thickness};
		const float IblIntensity = Desc.Ibl.Intensity;

		if (SsrEnabled)
		{
			FRHIBufferDesc ParamsDesc{};
			ParamsDesc.SizeBytes = sizeof(FSsrWork);
			ParamsDesc.Usage = EUsage::Uniform;
			ParamsDesc.Memory = ERHIMemoryUsage::CpuToGpu;
			ParamsDesc.DebugName = "Ssr.Params";
			const FRDGBufferHandle Params = G.CreateTransientBuffer(ParamsDesc);
			if (!Params.IsValid()) return Reject("Screen-space reflections SSR parameter allocation failed");
			const U32 MaxMip = Desc.Ibl.SpecularMipCount>0 ? Desc.Ibl.SpecularMipCount-1u : 0u;
			FSsrWork Work;
			Work.Right = Right;
			Work.Up = Up;
			Work.Forward = Forward;
			Work.CameraPos = CameraPos;
			Work.Projection = Projection;
			Work.JitterNdc = JitterNdc;
			Work.MaterialBaseColor = MaterialBaseColor;
			Work.MaterialDefaults = MaterialDefaults;
			Work.SkyUpper = SkyUpper;
			Work.SkyLower = SkyLower;
			Work.SsrParams = {Desc.Ssr.MaxRoughness,Desc.Ssr.Intensity,Desc.Ssr.Thickness,
				Desc.Ssr.SlopeCompareToleranceScale};
			Work.SsrParams2 = {static_cast<float>(MaxMip),IblIntensity,0.0f,0.0f};
			Work.Extent = {Width,Height,Desc.Ssr.NumRays,Desc.Ssr.NumSteps};
			Work.ViewInfo = {Depth.View,PyramidLevels,Desc.Ssr.FrameIndex,1u};
			Work.Flags = {MaterialValidFlag,HasCube?1u:0u,HasBrdf?1u:0u,HasSkySh?1u:0u};
			// Flags2.y selects the Wave 2M compact Material GBuffer codec for
			// the material record instead of the legacy eight-float contract.
			Work.Flags2 = {Analytic?1u:0u,Desc.Material.PackedMaterialGBuffer?1u:0u,0u,0u};
			Work.SnapLo = {Lo(Depth.SceneSnapshot),Lo(Depth.GeometrySnapshot),Lo(Depth.TextureSnapshot),
				RevisionLo};
			Work.SnapHi = {Hi(Depth.SceneSnapshot),Hi(Depth.GeometrySnapshot),Hi(Depth.TextureSnapshot),0u};

			FRDGTextureHandle DummyCubeGraph, DummyBrdfGraph;
			if (!HasCube)
			{
				DummyCubeGraph = G.ImportExternalTexture("Ssr.DummyCube",DummyCube,DummyCubeDesc,
					ERHITextureState::Undefined);
				if (!DummyCubeGraph.IsValid()) return Reject("Screen-space reflections dummy cubemap import failed");
			}
			if (!HasBrdf)
			{
				DummyBrdfGraph = G.ImportExternalTexture("Ssr.DummyBrdf",DummyBrdf,DummyBrdfDesc,
					ERHITextureState::Undefined);
				if (!DummyBrdfGraph.IsValid()) return Reject("Screen-space reflections dummy BRDF import failed");
			}

			const FRDGBufferHandle DepthBuffer = Depth.Depth;
			const FRDGBufferHandle PyramidBuffer = Depth.Pyramid;
			const FRDGBufferHandle SurfaceBuffer = Surface.Pixels;
			const FRDGBufferHandle RadianceBuffer = SourceRadiancePixels;
			const FRDGBufferHandle MaterialGraph = Desc.Material.MaterialBufferValid?
				Desc.Material.MaterialBuffer:FRDGBufferHandle{};
			const FRHIBufferHandle MaterialRaw = Desc.Material.MaterialBufferValid?
				FRHIBufferHandle{}:DummyBuffer;
			const FRHIBufferHandle SkyRaw = HasSkySh?Desc.Ibl.SkyShBuffer:DummyBuffer;
			const FRHITextureHandle CubeRhi = HasCube?Desc.Ibl.SpecularCubemap:FRHITextureHandle{};
			const FRHITextureHandle BrdfRhi = HasBrdf?Desc.Ibl.BrdfLut:FRHITextureHandle{};
			const FRDGBufferHandle ReportBuffer = F.Report;
			const FRDGBufferHandle OutputBuffer = SsrRaw;
			const FRHIComputePipelineHandle Pipeline = Passes.SsrTrace;
			const U32 Groups = (Pixels+63u)/64u;
			if (!G.AddPass("Ssr.Trace",[=](IRDGPassBuilder& B)->FRDGExecuteFn
				{
					B.ReadBuffer(DepthBuffer,EState::ShaderRead);
					B.ReadBuffer(PyramidBuffer,EState::ShaderRead);
					B.ReadBuffer(SurfaceBuffer,EState::ShaderRead);
					B.ReadBuffer(RadianceBuffer,EState::ShaderRead);
					if (MaterialGraph.IsValid()) B.ReadBuffer(MaterialGraph,EState::ShaderRead);
					B.ReadBuffer(Params,EState::ShaderRead);
					if (DummyCubeGraph.IsValid()) B.ReadTexture(DummyCubeGraph,ERHITextureState::ShaderRead);
					if (DummyBrdfGraph.IsValid()) B.ReadTexture(DummyBrdfGraph,ERHITextureState::ShaderRead);
					B.WriteBuffer(OutputBuffer,EState::StorageReadWrite);
					B.WriteBuffer(ReportBuffer,EState::StorageReadWrite);
					return [=](const FRDGPassContext& C)
					{
						auto& L = C.CommandList;
						const FRHIBufferHandle ParamsHandle = C.GetRHIBuffer(Params);
						if (!DevicePtr->UploadBuffer(ParamsHandle,
								std::as_bytes(std::span<const FSsrWork>(&Work,1))))
						{
							L.FailRecording();
							return;
						}
						L.BindComputePipeline(Pipeline);
						L.BindUniformBuffer(0u,ParamsHandle);
						L.BindStorageBuffer(0u,C.GetRHIBuffer(DepthBuffer));
						L.BindStorageBuffer(1u,C.GetRHIBuffer(PyramidBuffer));
						L.BindStorageBuffer(2u,C.GetRHIBuffer(SurfaceBuffer));
						L.BindStorageBuffer(3u,C.GetRHIBuffer(RadianceBuffer));
						L.BindStorageBuffer(4u,MaterialGraph.IsValid()?
							C.GetRHIBuffer(MaterialGraph):MaterialRaw);
						L.BindStorageBuffer(5u,SkyRaw);
						L.BindStorageBuffer(6u,C.GetRHIBuffer(OutputBuffer));
						L.BindStorageBuffer(7u,C.GetRHIBuffer(ReportBuffer));
						const FRHITextureHandle CubeHandle = HasCube?CubeRhi:C.GetRHITexture(DummyCubeGraph);
						const FRHITextureHandle BrdfHandle = HasBrdf?BrdfRhi:C.GetRHITexture(DummyBrdfGraph);
						L.BindSampledTexture(0u,CubeHandle,ERHISamplerType::LinearClamp);
						L.BindSampledTexture(1u,BrdfHandle,ERHISamplerType::LinearClamp);
						L.Dispatch(Groups,1u,1u);
					};
				}).IsValid())
				return Reject("Screen-space reflections SSR trace pass recording failed");
		}

		if (SsgiEnabled)
		{
			FRHIBufferDesc ParamsDesc{};
			ParamsDesc.SizeBytes = sizeof(FSsgiWork);
			ParamsDesc.Usage = EUsage::Uniform;
			ParamsDesc.Memory = ERHIMemoryUsage::CpuToGpu;
			ParamsDesc.DebugName = "Ssgi.Params";
			const FRDGBufferHandle Params = G.CreateTransientBuffer(ParamsDesc);
			if (!Params.IsValid()) return Reject("Screen-space reflections SSGI parameter allocation failed");
			FSsgiWork Work;
			Work.Right = Right;
			Work.Up = Up;
			Work.Forward = Forward;
			Work.CameraPos = CameraPos;
			Work.Projection = Projection;
			Work.JitterNdc = JitterNdc;
			Work.SsgiParams = {Desc.Ssgi.Intensity,Desc.Ssgi.Thickness,
				Desc.Ssgi.SlopeCompareToleranceScale,Desc.Ssgi.MaxRayDistance};
			Work.SsgiParams2 = {Desc.Ssgi.MaxRadiance,Desc.Ssgi.Thickness,0.0f,0.0f};
			Work.Extent = {Width,Height,Desc.Ssgi.NumRays,Desc.Ssgi.NumSteps};
			Work.ViewInfo = {Depth.View,PyramidLevels,Desc.Ssgi.FrameIndex,SsrEnabled?0u:1u};
			Work.Flags = {MaterialValidFlag,0u,0u,0u};
			Work.Flags2 = {0u,Desc.Material.PackedMaterialGBuffer?1u:0u,0u,0u};
			Work.SnapLo = {Lo(Depth.SceneSnapshot),Lo(Depth.GeometrySnapshot),Lo(Depth.TextureSnapshot),
				RevisionLo};
			Work.SnapHi = {Hi(Depth.SceneSnapshot),Hi(Depth.GeometrySnapshot),Hi(Depth.TextureSnapshot),0u};

			const FRDGBufferHandle DepthBuffer = Depth.Depth;
			const FRDGBufferHandle PyramidBuffer = Depth.Pyramid;
			const FRDGBufferHandle SurfaceBuffer = Surface.Pixels;
			const FRDGBufferHandle RadianceBuffer = SourceRadiancePixels;
			const FRDGBufferHandle MaterialGraph = Desc.Material.MaterialBufferValid?
				Desc.Material.MaterialBuffer:FRDGBufferHandle{};
			const FRHIBufferHandle MaterialRaw = Desc.Material.MaterialBufferValid?
				FRHIBufferHandle{}:DummyBuffer;
			const FRDGBufferHandle ReportBuffer = F.Report;
			const FRDGBufferHandle OutputBuffer = SsgiRaw;
			const FRHIComputePipelineHandle Pipeline = Passes.SsgiTrace;
			const U32 Groups = (Pixels+63u)/64u;
			if (!G.AddPass("Ssgi.Trace",[=](IRDGPassBuilder& B)->FRDGExecuteFn
				{
					B.ReadBuffer(DepthBuffer,EState::ShaderRead);
					B.ReadBuffer(PyramidBuffer,EState::ShaderRead);
					B.ReadBuffer(SurfaceBuffer,EState::ShaderRead);
					B.ReadBuffer(RadianceBuffer,EState::ShaderRead);
					if (MaterialGraph.IsValid()) B.ReadBuffer(MaterialGraph,EState::ShaderRead);
					B.ReadBuffer(Params,EState::ShaderRead);
					B.WriteBuffer(OutputBuffer,EState::StorageReadWrite);
					B.WriteBuffer(ReportBuffer,EState::StorageReadWrite);
					return [=](const FRDGPassContext& C)
					{
						auto& L = C.CommandList;
						const FRHIBufferHandle ParamsHandle = C.GetRHIBuffer(Params);
						if (!DevicePtr->UploadBuffer(ParamsHandle,
								std::as_bytes(std::span<const FSsgiWork>(&Work,1))))
						{
							L.FailRecording();
							return;
						}
						L.BindComputePipeline(Pipeline);
						L.BindUniformBuffer(0u,ParamsHandle);
						L.BindStorageBuffer(0u,C.GetRHIBuffer(DepthBuffer));
						L.BindStorageBuffer(1u,C.GetRHIBuffer(PyramidBuffer));
						L.BindStorageBuffer(2u,C.GetRHIBuffer(SurfaceBuffer));
						L.BindStorageBuffer(3u,C.GetRHIBuffer(RadianceBuffer));
						L.BindStorageBuffer(4u,MaterialGraph.IsValid()?
							C.GetRHIBuffer(MaterialGraph):MaterialRaw);
						L.BindStorageBuffer(5u,C.GetRHIBuffer(OutputBuffer));
						L.BindStorageBuffer(6u,C.GetRHIBuffer(ReportBuffer));
						L.Dispatch(Groups,1u,1u);
					};
				}).IsValid())
				return Reject("Screen-space reflections SSGI trace pass recording failed");
		}

		// One shared temporal program for both signals. Ping-pong history and
		// previous-depth buffers are persistent; each frame writes the other
		// half and publishes a transient output.
		FVec4 PrevRight,PrevUp,PrevForward,PrevPosition,PrevProjection,PrevJitter;
		if (HasPrevCamera)
		{
			if (!PreviousCamera(PrevCamera,PrevRight,PrevUp,PrevForward,PrevPosition,PrevProjection,
					PrevJitter))
				return Reject("Screen-space reflections previous camera derivation failed");
		}
		else
		{
			PrevRight = Right;
			PrevUp = Up;
			PrevForward = Forward;
			PrevPosition = CameraPos;
			PrevProjection = Projection;
			PrevJitter = {0.0f,0.0f,0.0f,0.0f};
		}

		FHistoryCommit Commit;
		Commit.Width = Width;
		Commit.Height = Height;
		Commit.View = Depth.View;
		Commit.SsrTemporal = SsrTemporal;
		Commit.SsgiTemporal = SsgiTemporal;

		const auto AddTemporal = [&](const char* Name,const FHistorySet& History,bool Temporal,
			U32 Write,FRDGBufferHandle CurrentPixels,FRDGBufferHandle OutputPixels,
			const FVec4& BlendParams,const char* HistoryReadName,const char* HistoryWriteName,
			const char* DepthReadName,const char* DepthWriteName) -> bool
		{
			if (!Temporal) return true;
			const FRDGBufferHandle HistoryRead = G.ImportExternalBuffer(HistoryReadName,
				History.Pixels[History.Current],History.PixelDesc,EState::StorageReadWrite);
			const FRDGBufferHandle HistoryWrite = G.ImportExternalBuffer(HistoryWriteName,
				History.Pixels[Write],History.PixelDesc,EState::StorageReadWrite);
			const FRDGBufferHandle DepthRead = G.ImportExternalBuffer(DepthReadName,
				History.Depth[History.Current],History.DepthDesc,EState::StorageReadWrite);
			const FRDGBufferHandle DepthWrite = G.ImportExternalBuffer(DepthWriteName,
				History.Depth[Write],History.DepthDesc,EState::StorageReadWrite);
			if (!HistoryRead.IsValid() || !HistoryWrite.IsValid() || !DepthRead.IsValid() ||
				!DepthWrite.IsValid()) return false;
			FRHIBufferDesc ParamsDesc{};
			ParamsDesc.SizeBytes = sizeof(FSsrTemporalWork);
			ParamsDesc.Usage = EUsage::Uniform;
			ParamsDesc.Memory = ERHIMemoryUsage::CpuToGpu;
			ParamsDesc.DebugName = Name;
			const FRDGBufferHandle Params = G.CreateTransientBuffer(ParamsDesc);
			if (!Params.IsValid()) return false;
			FSsrTemporalWork Work;
			Work.PrevRight = PrevRight;
			Work.PrevUp = PrevUp;
			Work.PrevForward = PrevForward;
			Work.PrevCameraPos = PrevPosition;
			Work.PrevProjection = PrevProjection;
			Work.PrevJitterNdc = PrevJitter;
			Work.CameraPos = CameraPos;
			Work.CurrentProjection = Projection;
			Work.Params = BlendParams;
			Work.Extent = {Width,Height,Depth.View,0u};
			const FRDGBufferHandle DepthBuffer = Depth.Depth;
			const FRDGBufferHandle SurfaceBuffer = Surface.Pixels;
			const FRHIComputePipelineHandle Pipeline = Passes.SsrTemporal;
			const U32 Groups = (Pixels+63u)/64u;
			if (!G.AddPass(Name,[=](IRDGPassBuilder& B)->FRDGExecuteFn
				{
					B.ReadBuffer(CurrentPixels,EState::ShaderRead);
					B.ReadBuffer(HistoryRead,EState::ShaderRead);
					B.ReadBuffer(DepthBuffer,EState::ShaderRead);
					B.ReadBuffer(SurfaceBuffer,EState::ShaderRead);
					B.ReadBuffer(DepthRead,EState::ShaderRead);
					B.ReadBuffer(Params,EState::ShaderRead);
					B.WriteBuffer(HistoryWrite,EState::StorageReadWrite);
					B.WriteBuffer(OutputPixels,EState::StorageReadWrite);
					B.WriteBuffer(DepthWrite,EState::StorageReadWrite);
					return [=](const FRDGPassContext& C)
					{
						auto& L = C.CommandList;
						const FRHIBufferHandle ParamsHandle = C.GetRHIBuffer(Params);
						if (!DevicePtr->UploadBuffer(ParamsHandle,
								std::as_bytes(std::span<const FSsrTemporalWork>(&Work,1))))
						{
							L.FailRecording();
							return;
						}
						L.BindComputePipeline(Pipeline);
						L.BindUniformBuffer(0u,ParamsHandle);
						L.BindStorageBuffer(0u,C.GetRHIBuffer(CurrentPixels));
						L.BindStorageBuffer(1u,C.GetRHIBuffer(HistoryRead));
						L.BindStorageBuffer(2u,C.GetRHIBuffer(DepthBuffer));
						L.BindStorageBuffer(3u,C.GetRHIBuffer(SurfaceBuffer));
						L.BindStorageBuffer(4u,C.GetRHIBuffer(DepthRead));
						L.BindStorageBuffer(5u,C.GetRHIBuffer(HistoryWrite));
						L.BindStorageBuffer(6u,C.GetRHIBuffer(OutputPixels));
						L.BindStorageBuffer(7u,C.GetRHIBuffer(DepthWrite));
						L.Dispatch(Groups,1u,1u);
					};
				}).IsValid())
				return false;
			return true;
		};

		if (SsrTemporal)
		{
			const bool HistoryValid = HasPrevCamera && !Desc.Ssr.ResetHistory &&
				HistoryContinuous(SsrHistory,Camera,Width,Height);
			const FVec4 BlendParams{Desc.Ssr.TemporalBlendWeight,KTemporalDepthThreshold,
				Desc.Ssr.ResetHistory?1.0f:0.0f,HistoryValid?1.0f:0.0f};
			if (!AddTemporal("Ssr.Temporal",SsrHistory,SsrTemporal,
					1u-SsrHistory.Current,SsrRaw,SsrOutput,
					BlendParams,"Ssr.HistoryRead","Ssr.HistoryWrite","Ssr.PrevDepthRead",
					"Ssr.PrevDepthWrite"))
				return Reject("Screen-space reflections SSR temporal pass recording failed");
			Commit.SsrWrite = 1u-SsrHistory.Current;
		}
		if (SsgiTemporal)
		{
			const bool HistoryValid = HasPrevCamera && !Desc.Ssgi.ResetHistory &&
				HistoryContinuous(SsgiHistory,Camera,Width,Height);
			const FVec4 BlendParams{Desc.Ssgi.TemporalBlendWeight,KTemporalDepthThreshold,
				Desc.Ssgi.ResetHistory?1.0f:0.0f,HistoryValid?1.0f:0.0f};
			if (!AddTemporal("Ssgi.Temporal",SsgiHistory,SsgiTemporal,
					1u-SsgiHistory.Current,SsgiRaw,SsgiOutput,
					BlendParams,"Ssgi.HistoryRead","Ssgi.HistoryWrite","Ssgi.PrevDepthRead",
					"Ssgi.PrevDepthWrite"))
				return Reject("Screen-space reflections SSGI temporal pass recording failed");
			Commit.SsgiWrite = 1u-SsgiHistory.Current;
		}

		if (!Capture(G,P)) return Reject("Screen-space reflections graph or readback recording failed");
		F.Recording = std::make_shared<const FSsrRecording>(FSsrRecording{Surface.Recording,F});
		Pending[F.Readback.Index] = P;
		Out = F;
		Recording = true;
		G.OnFrameSubmitted([this,Index=F.Readback.Index,Commit](const FRHIFrameReceipt& Receipt)
		{
			Recording = false;
			if (Receipt.Epoch)
			{
				Pending[Index].Receipt = Receipt;
				if (Commit.SsrTemporal)
				{
					SsrHistory.Current = Commit.SsrWrite;
					SsrHistory.Valid = true;
					SsrHistory.Width = Commit.Width;
					SsrHistory.Height = Commit.Height;
					SsrHistory.View = Commit.View;
				}
				else SsrHistory.Valid = false;
				if (Commit.SsgiTemporal)
				{
					SsgiHistory.Current = Commit.SsgiWrite;
					SsgiHistory.Valid = true;
					SsgiHistory.Width = Commit.Width;
					SsgiHistory.Height = Commit.Height;
					SsgiHistory.View = Commit.View;
				}
				else SsgiHistory.Valid = false;
			}
			else Pending[Index] = {};
		});
		return true;
	}

	bool Ready(const FScreenSpaceReflectionsFrame& F) const override
	{
		return Current() && F.Readback.Index<Pending.size() && Ring.Ready(F.Readback) &&
			Pending[F.Readback.Index].Frame==F;
	}

	bool Matches(const FScreenSpaceReflectionsFrame& F,const FRHIFrameReceipt& Receipt) const override
	{
		if (!Current() || Recording || F.Readback.Index>=Pending.size()) return false;
		const auto& P = Pending[F.Readback.Index];
		return Receipt.Epoch && P.Frame==F && P.Receipt.DeviceGeneration==Receipt.DeviceGeneration &&
			P.Receipt.Epoch==Receipt.Epoch && P.Receipt.Slot==Receipt.Slot;
	}

private:
	bool Decode(const FReflectionPending& P,FScreenSpaceReflectionsResult& R,std::string& Error) const
	{
		const auto& F = P.Frame;
		const auto Read = [&](auto& Data,U64 Offset)
		{
			return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Data)),Offset);
		};
		if (!Read(R.Header,0)) return Fail(Error,"Screen-space reflections header readback failed");
		if (!DecodeHeader(F,R,Error)) return false;
		if (!F.Inspect) return true;
		const U32 Pixels = F.Width*F.Height;
		if (F.Desc.Ssr.Enabled)
		{
			R.SsrPixels.resize(U64(Pixels)*KSsrPixelWords);
			if (!Read(R.SsrPixels,P.SsrOffset) || !CheckSsrPixels(R))
				return Fail(Error,"Screen-space reflections SSR inspection readback or records invalid");
		}
		if (F.Desc.Ssgi.Enabled)
		{
			R.SsgiPixels.resize(U64(Pixels)*KSsgiPixelWords);
			if (!Read(R.SsgiPixels,P.SsgiOffset) || !CheckSsgiPixels(R,F.Desc.Ssgi.MaxRadiance))
				return Fail(Error,"Screen-space reflections SSGI inspection readback or records invalid");
		}
		return true;
	}

public:
	bool Consume(const FScreenSpaceReflectionsFrame& F,FScreenSpaceReflectionsResult& Out,
		std::string& Error) override
	{
		Error.clear();
		if (!Ready(F)) return Fail(Error,"Screen-space reflections feedback stale or pending");
		FScreenSpaceReflectionsResult R;
		auto& P = Pending[F.Readback.Index];
		const bool Ok = Decode(P,R,Error);
		if (!Ring.Retire(F.Readback)) return Fail(Error,"Screen-space reflections feedback retirement failed");
		P = {};
		if (!Ok)
		{
			R.SsrPixels.clear();
			R.SsgiPixels.clear();
		}
		Out = std::move(R);
		return Ok;
	}
};
} // namespace

std::unique_ptr<IScreenSpaceReflections> MakeScreenSpaceReflections()
{
	return std::make_unique<FScreenSpaceReflections>();
}
} // namespace Maho::GpuScene
