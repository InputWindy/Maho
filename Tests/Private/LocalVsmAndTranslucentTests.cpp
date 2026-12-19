/// Wave 2B Part C: real-device contracts for local (Point/Spot) virtual shadow
/// maps and the sorted forward translucent / Single Layer Water pass.
///
/// Every case runs on the actual Vulkan device through the same graph and
/// shader library a shipped frame uses, and the fixtures assert zero validation
/// messages and zero leaked RHI resources on teardown.
#include "DirectLightingDevice.h"

#include <GpuScene/ITranslucentPass.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace Maho::Test::DirectDevice;
using namespace Maho::Test::PlayerProcess;

// ── Local VSM budgets ─────────────────────────────────────────────────────────────────────────────

/// Local shadows only. The directional clipmap is deliberately absent so the
/// report, the cache and the depth pool are entirely the local producer's.
FVsmBudget LocalOnlyBudget(bool Cache,bool FilterSmrt=false)
{
	FVsmBudget B{};
	B.Pages = 0;
	B.Clusters = 0;
	B.ResolutionLodBias = 0.0f;
	B.NormalBias = 0.0f;
	B.FilterType = FilterSmrt?EVsmFilterType::Smrt:EVsmFilterType::Point;
	B.StaticCache = Cache;
	B.LocalLightShadows = true;
	B.LocalPages = 32;
	B.LocalClusters = 3;
	B.LocalNormalBias = 0.0f;
	return B;
}

/// Directional clipmap plus local shadows. Used to prove the two producers
/// coexist without one changing the other's visibility words.
FVsmBudget CoexistBudget()
{
	FVsmBudget B{};
	B.Pages = 32;
	B.Clusters = 3;
	B.ResolutionLodBias = 0.0f;
	B.NormalBias = 0.0f;
	B.FilterType = EVsmFilterType::Point;
	B.StaticCache = false;
	B.LocalLightShadows = true;
	B.LocalPages = 32;
	B.LocalClusters = 3;
	B.LocalNormalBias = 0.0f;
	return B;
}

/// The pre-existing directional clipmap configuration with the local switch
/// left at its default (off).
FVsmBudget DirectionalBudget()
{
	FVsmBudget B{};
	B.Pages = 32;
	B.Clusters = 3;
	B.ResolutionLodBias = 0.0f;
	B.NormalBias = 0.0f;
	B.FilterType = EVsmFilterType::Point;
	B.StaticCache = true;
	return B;
}

FLight PointBulb()
{
	auto L = Lamp(1, 2);
	L.Position = { 0.0f, 0.0f, 3.0f };
	L.Radius = 10.0f;
	L.Intensity = 20.0f;
	L.Color = { 1.0f, 1.0f, 1.0f };
	L.CastShadow = true;
	return L;
}

FLight SpotLamp()
{
	auto L = Lamp(2, 2);
	L.Position = { 0.0f, 0.0f, 3.0f };
	L.Direction = { 0.0f, 0.0f, -1.0f };
	L.Radius = 10.0f;
	L.Intensity = 20.0f;
	L.InnerConeDegrees = 20.0f;
	L.OuterConeDegrees = 30.0f;
	L.Color = { 1.0f, 1.0f, 1.0f };
	L.CastShadow = true;
	return L;
}

/// A blocker behind the camera that sits between the lamp and the receiver.
/// The camera never sees it, so the receiver stays the visible surface while
/// the local (and directional) light still has to occlude it.
FChange HiddenBlocker(float X = 0.0f)
{
	auto C = Plane(1, Opaque, 1);
	C.Position = { X, 0.0f, 2.5f };
	C.Scale = { 0.2f, 0.2f, 1.0f };
	return C;
}

/// Directional sun travelling along -Z (Lamp's emission axis) with a caster
/// behind the camera. The shadow lands on the receiver around x = 0.
FLight VerticalSun()
{
	auto L = Lamp(0, 1);
	L.Direction = { 0.0f, 0.0f, -5.0f };
	L.CastShadow = true;
	L.Intensity = 1.0f;
	L.Color = { 1.0f, 1.0f, 1.0f };
	return L;
}

FChange SunBlocker()
{
	auto C = Plane(1, Opaque, 1);
	C.Position = { 0.0f, 0.0f, 3.0f };
	C.Scale = { 1.0f, 3.0f, 1.0f };
	return C;
}

FBatch InitialBatch(const FChange& Blocker)
{
	return { Session, true, { Plane(0, Opaque, 2), Blocker } };
}

float PixelLuminance(const std::vector<U32>& Pixels,U32 Index)
{
	const float R = std::bit_cast<float>(Pixels[4ull*Index+0]);
	const float G = std::bit_cast<float>(Pixels[4ull*Index+1]);
	const float B = std::bit_cast<float>(Pixels[4ull*Index+2]);
	return R+G+B;
}

bool PixelEqual(const std::vector<U32>& A,const std::vector<U32>& B,U32 Index)
{
	return A[4ull*Index+0]==B[4ull*Index+0] && A[4ull*Index+1]==B[4ull*Index+1] &&
		A[4ull*Index+2]==B[4ull*Index+2] && A[4ull*Index+3]==B[4ull*Index+3];
}

const U32* PixelRecord(const FDirectResult& D,U32 Pixel)
{
	const U32 Stride = KShadowPixelWords+ShadowMaskWords(D.HighWater)+ShadowFactorWords(D.HighWater);
	return D.Shadow.data()+ShadowWords(0,D.HighWater,true)+U64(Pixel)*Stride;
}

/// Occlusion factor word for one light slot of one pixel, from the inspection
/// shadow buffer. Two 16-bit linear UNORM values share each word.
U32 OcclusionAt(const FDirectResult& D,U32 Pixel,U32 LightSlot)
{
	const U32* P = PixelRecord(D,Pixel);
	const U32 Words = ShadowMaskWords(D.HighWater);
	return (P[KShadowPixelWords+Words+LightSlot/2] >> (16u*(LightSlot%2u)))&0xffffu;
}

bool LocalHeaderValid(const FDirectResult& D,U32 ExpectedFaces)
{
	const auto& H = D.Vsm.Local.Header;
	return H[KVsmLocalHeaderVersion]==KVsmLocalVersion && H[KVsmLocalHeaderFault]==0 &&
		H[KVsmLocalHeaderLights]>=1 && H[KVsmLocalHeaderFaces]==ExpectedFaces &&
		H[KVsmLocalHeaderMapped]>0;
}

// ── HDR half-float encoding for the translucent device frames ──────────────────────────────────────

[[nodiscard]] std::uint16_t FloatToHalf(float Value)
{
	const std::uint32_t Bits = std::bit_cast<std::uint32_t>(Value);
	const std::uint32_t Sign = (Bits>>16)&0x8000u;
	const std::uint32_t AbsBits = Bits&0x7FFFFFFFu;
	if (AbsBits==0u) return static_cast<std::uint16_t>(Sign);
	const std::int32_t Exponent = static_cast<std::int32_t>((AbsBits>>23)&0xFFu)-127;
	const std::uint32_t Mantissa = AbsBits&0x7FFFFFu;
	if (Exponent>15) return static_cast<std::uint16_t>(Sign|0x7C00u);
	if (Exponent<-14)
	{
		const long Magnitude = std::lround(std::ldexp(std::fabs(Value),24));
		if (Magnitude<=0) return static_cast<std::uint16_t>(Sign);
		if (Magnitude>=1024) return static_cast<std::uint16_t>(Sign|0x0400u);
		return static_cast<std::uint16_t>(Sign|static_cast<std::uint32_t>(Magnitude));
	}
	std::uint32_t Half = (static_cast<std::uint32_t>(Exponent+15)<<10)|(Mantissa>>13);
	const std::uint32_t Remainder = Mantissa&0x1FFFu;
	if (Remainder>0x1000u || (Remainder==0x1000u && (Half&1u)!=0u)) ++Half;
	return static_cast<std::uint16_t>(Sign|Half);
}

[[nodiscard]] float HalfToFloat(std::uint16_t Half)
{
	const std::uint32_t Sign = static_cast<std::uint32_t>(Half&0x8000u)<<16;
	const std::uint32_t Exponent = static_cast<std::uint32_t>((Half>>10)&0x1Fu);
	const std::uint32_t Mantissa = static_cast<std::uint32_t>(Half&0x3FFu);
	if (Exponent==0u)
	{
		if (Mantissa==0u) return std::bit_cast<float>(Sign);
		const float Subnormal = static_cast<float>(std::ldexp(static_cast<float>(Mantissa),-24));
		return Sign!=0u?-Subnormal:Subnormal;
	}
	const std::uint32_t Bits = (Exponent==0x1Fu)
		?(Sign|0x7F800000u|(Mantissa<<13))
		:(Sign|((Exponent+112u)<<23)|(Mantissa<<13));
	return std::bit_cast<float>(Bits);
}

[[nodiscard]] float LoadHalf(const std::byte* Bytes)
{
	std::uint16_t Value = 0;
	std::memcpy(&Value,Bytes,sizeof(Value));
	return HalfToFloat(Value);
}

[[nodiscard]] std::vector<std::byte> EncodeHdrColors(std::span<const FVec3> Colors)
{
	std::vector<std::byte> Bytes(Colors.size()*8u);
	for (std::size_t I=0; I<Colors.size(); ++I)
	{
		const std::uint16_t Half[4] = { FloatToHalf(Colors[I].X),FloatToHalf(Colors[I].Y),
			FloatToHalf(Colors[I].Z),FloatToHalf(1.0f) };
		std::memcpy(Bytes.data()+I*8u,Half,sizeof(Half));
	}
	return Bytes;
}

[[nodiscard]] FVec3 DecodeHdrColor(std::span<const std::byte> Bytes,U32 Index)
{
	const std::byte* P = Bytes.data()+std::size_t(Index)*8u;
	return FVec3{ LoadHalf(P),LoadHalf(P+2u),LoadHalf(P+4u) };
}

[[nodiscard]] FVec3 Mul(const FVec3& A,const FVec3& B) noexcept
{
	return FVec3{ A.X*B.X,A.Y*B.Y,A.Z*B.Z };
}

[[nodiscard]] bool NearColor(const FVec3& Actual,const FVec3& Expected,float Tolerance=2.0e-3f)
{
	return std::abs(Actual.X-Expected.X)<=Tolerance && std::abs(Actual.Y-Expected.Y)<=Tolerance &&
		std::abs(Actual.Z-Expected.Z)<=Tolerance;
}

// ── Translucent pass device fixture ───────────────────────────────────────────────────────────────

struct FTranslucentFeature final : IRenderFeature
{
	TUniqueFunction<void(IRDGBuilder&,const FFrameAdvance&)> Setup;
	std::string_view GetName() const noexcept override { return "TranslucentContract"; }
	bool InitializeResources(IRenderService&,IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}
	void SetupPasses(IRDGBuilder& G,const FFrameAdvance& Adv) override { Setup(G,Adv); }
};

struct FTranslucentFixture
{
	FEngineRuntime Runtime;
	FTranslucentFeature Feature;
	IRHI* Rhi{};
	IRenderService* Render{};
	FTaskSystem* Tasks{};
	std::unique_ptr<ITranslucentPass> Pass;
	std::string Error;

	bool Start(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 2;
		Config.FramesInFlight = 2;
		Config.StartupModules = { "Paths","Config","Log","Platform","ShaderProgram","RHI","Render","GpuScene" };
		if (!Runtime.Initialize(Context.GetArgc(),Context.GetArgv(),Config)) return false;
		auto* Gpu = GetService<IGpuScene>();
		Tasks = Runtime.GetTaskSystem();
		Rhi = GetRHI();
		Render = GetRenderService();
		auto* Pool = Runtime.GetWorkerPool();
		auto* Library = GetShaderProgramLibrary();
		const auto ShaderPath = GetExecutableDirectory()/"ShaderLibrary.bin";
		if (!Gpu || !Render || !Rhi || !Tasks || !Pool || !Library ||
			!Library->LoadLibraryFromFile(WideToUtf8(ShaderPath.wstring()),KShaderRevision,&Error) ||
			!Rhi->InitializeForPlatform(2,Pool->GetParallelSlotCount()) || !Rhi->IsHeadless() ||
			!Render->Initialize(*Pool,2) || !Render->RegisterFeature(&Feature)) return false;
		Pass = Gpu->CreateTranslucentPass();
		return Pass && Pass->Initialize(FTranslucentPassConfig{},Error);
	}

	U64 Execute()
	{
		if (!Tasks || !Render) return 0;
		Render->BuildFrame(*Tasks,Tasks->Advance(Tasks->Frame()+1));
		const auto Task = Render->GetLastSubmitTaskHandle();
		if (Task.IsValid()) Tasks->Wait(Task);
		return Render->GetLastFrameReceipt().Epoch;
	}

	bool Poll(U64 Epoch)
	{
		if (!Epoch) return false;
		const auto Deadline = std::chrono::steady_clock::now()+std::chrono::seconds(10);
		do
		{
			if (!Rhi->PollFrameEpochs()) return false;
			if (Rhi->IsFrameEpochComplete(Epoch)) return true;
			std::this_thread::yield();
		} while (std::chrono::steady_clock::now()<Deadline);
		return false;
	}

	/// Records one translucent frame into real RGBA16F / R32F textures and
	/// reads the results back. The caller's `Colors`/`Depths` are row-major.
	bool RunFrame(const FView& View,std::span<const FVec3> Colors,std::span<const float> Depths,
		const FTranslucentSceneInput& Input,bool bCopyDepth,std::vector<std::byte>& OutColor,
		std::vector<std::byte>& OutDepth,FTranslucentPassFrame* PassFrameOut,std::string& LocalError)
	{
		const U32 Width = View.Width, Height = View.Height;
		const std::size_t Count = std::size_t(Width)*Height;
		if (!Width || !Height || Colors.size()!=Count || Depths.size()!=Count)
		{
			LocalError = "translucent test frame extent or input size mismatch";
			return false;
		}
		FRHITextureDesc ColorDesc{};
		ColorDesc.Width = Width;
		ColorDesc.Height = Height;
		ColorDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		ColorDesc.Usage = ERHITextureUsage::Sampled|ERHITextureUsage::TransferDst;
		ColorDesc.DebugName = "Translucent.Test.SceneColor";
		FRHITextureDesc DepthDesc{};
		DepthDesc.Width = Width;
		DepthDesc.Height = Height;
		DepthDesc.Format = ERHIFormat::R32_SFloat;
		DepthDesc.Usage = ERHITextureUsage::Sampled|ERHITextureUsage::TransferDst|ERHITextureUsage::TransferSrc;
		DepthDesc.DebugName = "Translucent.Test.SceneDepth";
		FRHITextureDesc OutDesc{};
		OutDesc.Width = Width;
		OutDesc.Height = Height;
		OutDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		OutDesc.Usage = ERHITextureUsage::Storage|ERHITextureUsage::ColorAttachment|ERHITextureUsage::TransferSrc;
		OutDesc.DebugName = "Translucent.Test.OutColor";
		const FRHITextureHandle SceneColor = Rhi->CreateTexture(ColorDesc);
		const FRHITextureHandle SceneDepth = Rhi->CreateTexture(DepthDesc);
		const FRHITextureHandle Out = Rhi->CreateTexture(OutDesc);
		const FRHIBufferDesc OutReadDesc{ Count*8u,ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,
			"Translucent.Test.OutRead" };
		const FRHIBufferDesc DepthReadDesc{ Count*4u,ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,
			"Translucent.Test.DepthRead" };
		const FRHIBufferHandle OutRead = Rhi->CreateBuffer(OutReadDesc);
		const FRHIBufferHandle DepthRead = bCopyDepth?Rhi->CreateBuffer(DepthReadDesc):FRHIBufferHandle{};
		bool Ok = SceneColor.IsValid() && SceneDepth.IsValid() && Out.IsValid() && OutRead.IsValid() &&
			(!bCopyDepth || DepthRead.IsValid());
		std::vector<std::byte> ColorBytes;
		if (Ok)
		{
			ColorBytes = EncodeHdrColors(Colors);
			Ok = Rhi->UploadTexture(SceneColor,ColorBytes) &&
				Rhi->UploadTexture(SceneDepth,std::as_bytes(Depths));
		}
		bool bCompleted = false;
		if (Ok)
		{
			Feature.Setup = [&](IRDGBuilder& G,const FFrameAdvance& Adv)
			{
				const auto ColorGraph = G.ImportExternalTexture("Translucent.Test.SceneColor",
					SceneColor,ColorDesc,ERHITextureState::ShaderRead);
				const auto DepthGraph = G.ImportExternalTexture("Translucent.Test.SceneDepth",
					SceneDepth,DepthDesc,ERHITextureState::ShaderRead);
				const auto OutGraph = G.ImportExternalTexture("Translucent.Test.OutColor",
					Out,OutDesc,ERHITextureState::Undefined);
				if (!ColorGraph.IsValid() || !DepthGraph.IsValid() || !OutGraph.IsValid())
				{
					G.FailFrame();
					return;
				}
				FTranslucentPassFrame Frame{};
				if (!Pass->Record(G,Adv.Slot,View,ColorGraph,DepthGraph,OutGraph,Input,Frame,LocalError))
					return;
				if (PassFrameOut) *PassFrameOut = Frame;
				const auto OutReadGraph = G.ImportExternalBuffer("Translucent.Test.OutRead",
					OutRead,OutReadDesc,ERHIBufferState::TransferDst);
				FRDGBufferHandle DepthReadGraph{};
				if (bCopyDepth)
					DepthReadGraph = G.ImportExternalBuffer("Translucent.Test.DepthRead",
						DepthRead,DepthReadDesc,ERHIBufferState::TransferDst);
				if (!OutReadGraph.IsValid() || (bCopyDepth && !DepthReadGraph.IsValid()))
				{
					G.FailFrame();
					return;
				}
				if (!G.AddPass("Translucent.Test.Read",[=](IRDGPassBuilder& B)->FRDGExecuteFn
					{
						B.ReadTexture(OutGraph,ERHITextureState::TransferSrc);
						B.WriteBuffer(OutReadGraph,ERHIBufferState::TransferDst);
						if (DepthReadGraph.IsValid())
						{
							B.ReadTexture(DepthGraph,ERHITextureState::TransferSrc);
							B.WriteBuffer(DepthReadGraph,ERHIBufferState::TransferDst);
						}
						return [=](const FRDGPassContext& C)
						{
							C.CommandList.CopyTextureToBuffer(C.GetRHITexture(OutGraph),
								C.GetRHIBuffer(OutReadGraph));
							if (DepthReadGraph.IsValid())
								C.CommandList.CopyTextureToBuffer(C.GetRHITexture(DepthGraph),
									C.GetRHIBuffer(DepthReadGraph));
						};
					}).IsValid())
					G.FailFrame();
			};
			const U64 Epoch = Execute();
			bCompleted = Epoch && Poll(Epoch);
			if (!bCompleted && LocalError.empty()) LocalError = "translucent test frame did not complete";
		}
		if (bCompleted)
		{
			OutColor.resize(Count*8u);
			bCompleted = Rhi->ReadbackBuffer(OutRead,std::span<std::byte>(OutColor));
			if (bCompleted && bCopyDepth)
			{
				OutDepth.resize(Count*4u);
				bCompleted = Rhi->ReadbackBuffer(DepthRead,std::span<std::byte>(OutDepth));
			}
		}
		if (Out.IsValid()) Rhi->DestroyTexture(Out);
		if (SceneDepth.IsValid()) Rhi->DestroyTexture(SceneDepth);
		if (SceneColor.IsValid()) Rhi->DestroyTexture(SceneColor);
		if (DepthRead.IsValid()) Rhi->DestroyBuffer(DepthRead);
		if (OutRead.IsValid()) Rhi->DestroyBuffer(OutRead);
		return bCompleted;
	}

	void Close(Test::FCaseContext& Context)
	{
		if (Pass)
		{
			MAHO_TEST_CHECK(Context,Pass->Close());
			Pass.reset();
		}
		if (Render) Render->Shutdown();
		MAHO_TEST_CHECK(Context,Rhi && Rhi->GetLiveResourceCount()==0);
		if (Rhi) Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context,Rhi && Rhi->GetLastReclaimedLeakCount()==0 &&
			Rhi->GetValidationErrorCount()==0 && Rhi->GetValidationWarningCount()==0);
	}
};

/// Appends a camera-facing quad (two triangles) whose index range references
/// the vertices appended here. `Indices` are absolute vertex indices because
/// the vertex shader pulls `Vertices[gl_VertexIndex]`.
void AppendTranslucentQuad(std::vector<FTranslucentVertex>& Vertices,std::vector<U32>& Indices,
	float Z,float HalfExtent,const FVec3& Normal,const FVec3& Color)
{
	const U32 Base = static_cast<U32>(Vertices.size());
	const FVec3 Corners[4] = {
		{ -HalfExtent,-HalfExtent,Z }, { HalfExtent,-HalfExtent,Z },
		{ HalfExtent,HalfExtent,Z }, { -HalfExtent,HalfExtent,Z } };
	for (U32 I=0; I<4; ++I)
	{
		FTranslucentVertex V;
		V.Position = Corners[I];
		V.Normal = Normal;
		V.Uv = { (Corners[I].X+HalfExtent)/(2.0f*HalfExtent),
			(HalfExtent-Corners[I].Y)/(2.0f*HalfExtent) };
		V.Color = { Color.X,Color.Y,Color.Z,1.0f };
		Vertices.push_back(V);
	}
	Indices.insert(Indices.end(),{ Base,Base+1u,Base+2u,Base,Base+2u,Base+3u });
}

// ── CPU translucent ordering contract ─────────────────────────────────────────────────────────────

FTranslucentSurfaceItem SortItem(const FVec3& Position,ETranslucentSurfaceType Type,
	S16 Priority,U16 Mesh)
{
	FTranslucentSurfaceItem Item;
	Item.BoundsOrigin = Position;
	Item.SurfaceType = Type;
	Item.SortPriority = Priority;
	Item.MeshId = Mesh;
	return Item;
}

void CheckTranslucentSort(Test::FCaseContext& Context)
{
	// Exact 64-bit key layout: priority high 16 bits, bit-inverted distance
	// middle 32 bits, MeshId low 16 bits.
	MAHO_TEST_CHECK(Context,(ComputeTranslucentSortKey(17,1.0f,9)&0xFFFFu)==9u);
	MAHO_TEST_CHECK(Context,(ComputeTranslucentSortKey(17,1.0f,9)>>48)==17u);
	MAHO_TEST_CHECK(Context,(ComputeTranslucentSortKey(-2,1.0f,0)>>48)==0xFFFEu);
	MAHO_TEST_CHECK(Context,ComputeTranslucentSortKey(0,10.0f,0)<ComputeTranslucentSortKey(0,5.0f,0));
	MAHO_TEST_CHECK(Context,ComputeTranslucentSortKey(0,1.0f,2)<ComputeTranslucentSortKey(0,1.0f,5));
	MAHO_TEST_CHECK(Context,ComputeTranslucentSortKey(0,0.001f,0)<
		ComputeTranslucentSortKey(1,1000.0f,0));

	const FView View{ 1,0,{ 0,0,0 },{ 0,0,-1 },KPi*0.5f,1,100,1,1,0 };
	{
		// Water is always drawn before standard translucency.
		const std::vector<FTranslucentSurfaceItem> Items{
			SortItem({ 0,0,-1 },ETranslucentSurfaceType::Standard,0,0),
			SortItem({ 0,0,-10 },ETranslucentSurfaceType::Water,0,0),
			SortItem({ 0,0,-5 },ETranslucentSurfaceType::Standard,0,0) };
		const auto Sorted = SortTranslucentItems(Items,View);
		MAHO_TEST_REQUIRE(Context,Sorted.size()==3);
		MAHO_TEST_CHECK(Context,Sorted[0].ItemIndex==1 && Sorted[1].ItemIndex==2 &&
			Sorted[2].ItemIndex==0);
	}
	{
		// SortPriority is major over distance: the low-priority far item is
		// issued before the high-priority near item (= drawn later/on top).
		const std::vector<FTranslucentSurfaceItem> Items{
			SortItem({ 0,0,-1 },ETranslucentSurfaceType::Standard,5,0),
			SortItem({ 0,0,-10 },ETranslucentSurfaceType::Standard,0,0) };
		const auto Sorted = SortTranslucentItems(Items,View);
		MAHO_TEST_REQUIRE(Context,Sorted.size()==2);
		MAHO_TEST_CHECK(Context,Sorted[0].ItemIndex==1 && Sorted[1].ItemIndex==0);
	}
	{
		// Same priority: far-to-near, MeshId tie-break, stable equal-key order.
		const std::vector<FTranslucentSurfaceItem> Items{
			SortItem({ 0,0,-5 },ETranslucentSurfaceType::Standard,0,7),
			SortItem({ 0,0,-10 },ETranslucentSurfaceType::Standard,0,7),
			SortItem({ 0,0,-5 },ETranslucentSurfaceType::Standard,0,2),
			SortItem({ 0,0,-5 },ETranslucentSurfaceType::Standard,0,7) };
		const auto Sorted = SortTranslucentItems(Items,View);
		MAHO_TEST_REQUIRE(Context,Sorted.size()==4);
		// Far item first; then the two MeshId=2/7 at distance 5; the identical
		// keys (MeshId 7) keep their submission order (0 before 3).
		MAHO_TEST_CHECK(Context,Sorted[0].ItemIndex==1);
		MAHO_TEST_CHECK(Context,Sorted[1].ItemIndex==2);
		MAHO_TEST_CHECK(Context,Sorted[2].ItemIndex==0);
		MAHO_TEST_CHECK(Context,Sorted[3].ItemIndex==3);
	}
	{
		// SortDistanceOffset participates in the distance term.
		auto Near = SortItem({ 0,0,-1 },ETranslucentSurfaceType::Standard,0,0);
		Near.SortDistanceOffset = 100.0f;
		const std::vector<FTranslucentSurfaceItem> Items{
			Near,SortItem({ 0,0,-10 },ETranslucentSurfaceType::Standard,0,0) };
		const auto Sorted = SortTranslucentItems(Items,View);
		MAHO_TEST_REQUIRE(Context,Sorted.size()==2);
		// +100 makes the near item effectively farther, so it is issued first.
		MAHO_TEST_CHECK(Context,Sorted[0].ItemIndex==0 && Sorted[1].ItemIndex==1);
	}
}

[[nodiscard]] FTranslucentSurfaceItem StandardItem(U32 FirstIndex,const FVec3& Bounds,
	ETranslucentBlendType Blend,const FVec3& Color,float Opacity,S16 Priority=0,U16 Mesh=0)
{
	FTranslucentSurfaceItem Item;
	Item.FirstIndex = FirstIndex;
	Item.IndexCount = 6;
	Item.BoundsOrigin = Bounds;
	Item.SurfaceType = ETranslucentSurfaceType::Standard;
	Item.BlendType = Blend;
	Item.BaseColor = Color;
	Item.Opacity = Opacity;
	Item.SortPriority = Priority;
	Item.MeshId = Mesh;
	Item.TwoSided = true;
	return Item;
}

[[nodiscard]] FTranslucentSurfaceItem WaterItem(U32 FirstIndex,const FVec3& Bounds,
	const FTranslucentWaterParams& Water)
{
	FTranslucentSurfaceItem Item;
	Item.FirstIndex = FirstIndex;
	Item.IndexCount = 6;
	Item.BoundsOrigin = Bounds;
	Item.SurfaceType = ETranslucentSurfaceType::Water;
	Item.BlendType = ETranslucentBlendType::PremultipliedAlpha;
	Item.BaseColor = { 1.0f,1.0f,1.0f };
	Item.Opacity = 1.0f;
	Item.Water = Water;
	Item.TwoSided = true;
	return Item;
}

[[nodiscard]] FTranslucentSceneInput MakeTranslucentInput(std::vector<FTranslucentVertex>& Vertices,
	std::vector<U32>& Indices,std::vector<FTranslucentSurfaceItem>& Items,const FVec3& Ambient,
	float SunIntensity,const FTranslucentFogParams& Fog = FTranslucentFogParams{})
{
	FTranslucentSceneInput Input;
	Input.Vertices = Vertices;
	Input.Indices = Indices;
	Input.Items = Items;
	Input.AmbientColor = Ambient;
	Input.SunColor = { 1.0f,1.0f,1.0f };
	Input.SunIntensity = SunIntensity;
	Input.Fog = Fog;
	return Input;
}

[[nodiscard]] U32 ColorMismatches(std::span<const std::byte> Bytes,U32 Pixels,const FVec3& Expected,
	float Tolerance=2.0e-3f)
{
	U32 Mismatches = 0;
	for (U32 P=0; P<Pixels; ++P)
		if (!NearColor(DecodeHdrColor(Bytes,P),Expected,Tolerance)) ++Mismatches;
	return Mismatches;
}

/// Maho reverse-Z at the published camera constants (near 1, far 5).
[[nodiscard]] float ReverseZDepth(float ViewDepth)
{
	constexpr float A = 1.0f/(5.0f-1.0f);
	constexpr float B = 5.0f*1.0f/(5.0f-1.0f);
	return B/ViewDepth - A;
}

/// World position of a pixel on a camera-facing plane at world Z. The test
/// camera looks down -Z with +Y up and no rotation.
[[nodiscard]] FVec3 WorldAtPlane(const FView& View,float Z,U32 X,U32 Y,U32 Width,U32 Height)
{
	const float Depth = View.Position.Z-Z;
	const float HalfHeight = Depth*std::tan(0.5f*View.FovYRadians);
	const float HalfWidth = HalfHeight*(float(Width)/float(Height));
	const float U = (float(X)+0.5f)/float(Width);
	const float V = (float(Y)+0.5f)/float(Height);
	return FVec3{ View.Position.X+(2.0f*U-1.0f)*HalfWidth,
		View.Position.Y-(2.0f*V-1.0f)*HalfHeight,Z };
}

/// Analytic Single Layer Water colour before fog. Mirrors the shader's
/// Schlick Fresnel + Beer-Lambert transmittance + in-scattering energy split.
[[nodiscard]] FVec3 ExpectedWaterColor(const FView& View,const FVec3& World,const FVec3& Background,
	float WaterDepth,const FTranslucentWaterParams& Water,const FVec3& Ambient)
{
	const FVec3 V = (View.Position-World).Normalized();
	const float NoV = std::clamp(V.Dot(FVec3{ 0,0,1 }),0.0f,1.0f);
	FVec3 Transmittance,ScatterFactor;
	EvaluateWaterBeerLambert(WaterDepth,Water,Transmittance,ScatterFactor);
	const float Fresnel = Water.SpecularF0+(1.0f-Water.SpecularF0)*std::pow(1.0f-NoV,5.0f);
	return Mul(Background,Transmittance)*(1.0f-Fresnel)+Mul(Ambient,ScatterFactor)*(1.0f-Fresnel)+
		Ambient*Fresnel;
}

/// UE `over` layer for analytic height fog and analytic aerial perspective.
[[nodiscard]] FVec4 FogLayer(const FView& View,const FVec3& World,const FTranslucentFogParams& Fog)
{
	FVec3 Color{ 0,0,0 };
	float Alpha = 1.0f;
	if (Fog.bApplyHeightFog)
	{
		const FTranslucentFogSample Sample = EvaluateTranslucentHeightFog(View.Position,World,Fog);
		Color = Sample.Color;
		Alpha = Sample.Transmittance;
	}
	if (Fog.bApplyAerialPerspective)
	{
		const float Distance = (World-View.Position).Length();
		const float Scale = (std::max)(Fog.AerialPerspectiveDistanceScale,0.0f);
		const FVec3 T{ std::exp(-Fog.AerialPerspectiveExtinction.X*Distance*Scale),
			std::exp(-Fog.AerialPerspectiveExtinction.Y*Distance*Scale),
			std::exp(-Fog.AerialPerspectiveExtinction.Z*Distance*Scale) };
		const FVec3 ApColor{ Fog.AerialPerspectiveColor.X*(1.0f-T.X),
			Fog.AerialPerspectiveColor.Y*(1.0f-T.Y), Fog.AerialPerspectiveColor.Z*(1.0f-T.Z) };
		const float ApAlpha = (T.X+T.Y+T.Z)/3.0f;
		Color = Color+ApColor*Alpha;
		Alpha *= ApAlpha;
	}
	return FVec4{ Color.X,Color.Y,Color.Z,Alpha };
}

/// Premultiplied fog coupling with coverage 1.
[[nodiscard]] FVec3 ExpectedFoggedWater(const FView& View,const FVec3& World,const FVec3& Base,
	const FTranslucentFogParams& Fog)
{
	if (!Fog.bApplyHeightFog && !Fog.bApplyAerialPerspective) return Base;
	const FVec4 Layer = FogLayer(View,World,Fog);
	return Base*Layer.W+FVec3{ Layer.X,Layer.Y,Layer.Z };
}

[[nodiscard]] float MaxRelativeError(const FVec3& Actual,const FVec3& Expected)
{
	const auto One = [](float A,float E)
	{
		return std::abs(A-E)/(std::max)(std::abs(E),1.0e-5f);
	};
	return (std::max)(One(Actual.X,Expected.X),(std::max)(One(Actual.Y,Expected.Y),
		One(Actual.Z,Expected.Z)));
}

[[nodiscard]] bool AllFiniteColor(std::span<const std::byte> Bytes,U32 Pixels)
{
	for (U32 P=0; P<Pixels; ++P)
	{
		const FVec3 Color = DecodeHdrColor(Bytes,P);
		if (!std::isfinite(Color.X) || !std::isfinite(Color.Y) || !std::isfinite(Color.Z)) return false;
	}
	return true;
}

// ── Point light: face selection closed loop ────────────────────────────────────────────────────────

void CheckPointFaces(Test::FCaseContext& Context)
{
	const std::array<FVec3,6> Axes{ FVec3{ 1,0,0 }, FVec3{ -1,0,0 }, FVec3{ 0,1,0 },
		FVec3{ 0,-1,0 }, FVec3{ 0,0,1 }, FVec3{ 0,0,-1 } };
	for (U32 Face=0; Face<6; ++Face)
	{
		MAHO_TEST_CHECK(Context,VsmLocalCubeFaceIndex(Axes[Face])==Face);
		FVec3 U,V,W;
		VsmLocalCubeFaceBasis(Face,U,V,W);
		// Right-handed orthonormal basis: U x V == W, and the face axis is W.
		const FVec3 Cross = U.Cross(V);
		MAHO_TEST_CHECK(Context,std::abs(Cross.X-W.X)<1.0e-6f &&
			std::abs(Cross.Y-W.Y)<1.0e-6f && std::abs(Cross.Z-W.Z)<1.0e-6f);
		MAHO_TEST_CHECK(Context,std::abs(U.LengthSq()-1.0f)<1.0e-6f &&
			std::abs(V.LengthSq()-1.0f)<1.0e-6f && std::abs(W.LengthSq()-1.0f)<1.0e-6f);
		MAHO_TEST_CHECK(Context,std::abs(U.Dot(V))<1.0e-6f && std::abs(U.Dot(W))<1.0e-6f &&
			std::abs(V.Dot(W))<1.0e-6f);
		MAHO_TEST_CHECK(Context,Axes[Face].Dot(W)>0.999999f &&
			std::abs(Axes[Face].Dot(U))<1.0e-5f && std::abs(Axes[Face].Dot(V))<1.0e-5f);
	}
	// The eight cube diagonals exercise the absolute-dominant-axis tie break
	// (X before Y before Z) and must lie inside the chosen face's 90-degree
	// pyramid, i.e. |u.d| and |v.d| never exceed w.d.
	for (int SX : { -1,1 })
		for (int SY : { -1,1 })
			for (int SZ : { -1,1 })
			{
				const FVec3 D{ float(SX),float(SY),float(SZ) };
				const U32 Face = VsmLocalCubeFaceIndex(D);
				MAHO_TEST_CHECK(Context,Face<6);
				FVec3 U,V,W;
				VsmLocalCubeFaceBasis(Face,U,V,W);
				const float Forward = D.Dot(W);
				MAHO_TEST_CHECK(Context,Forward>0.0f);
				MAHO_TEST_CHECK(Context,std::abs(D.Dot(U))<=Forward+1.0e-5f);
				MAHO_TEST_CHECK(Context,std::abs(D.Dot(V))<=Forward+1.0e-5f);
				const FVec3 A{ std::abs(D.X),std::abs(D.Y),std::abs(D.Z) };
				U32 Expected{};
				if (A.X>=A.Y && A.X>=A.Z) Expected = D.X>=0.0f?0u:1u;
				else if (A.Y>=A.Z) Expected = D.Y>=0.0f?2u:3u;
				else Expected = D.Z>=0.0f?4u:5u;
				MAHO_TEST_CHECK(Context,Face==Expected);
			}
}

// ── LocalVsm.PointLightShadow ────────────────────────────────────────────────────────────────────

void PointLightShadow(Test::FCaseContext& Context)
{
	CheckPointFaces(Context);

	// Each device owns one engine runtime, so the sequential controls live in
	// their own scopes: a second runtime must not be started while one is live.
	std::vector<U32> Reference;
	{
		FDevice F;
		F.ShadowCasters = true;
		F.Vsm = LocalOnlyBudget(true);
		F.Sources = { PointBulb() };
		MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context),F.Error);
		const auto& D = F.Value;
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(InitialBatch(HiddenBlocker())),F.Error);
		Context.Report(std::format("LocalVsm point: fault={} lights={} faces={} mapped={} requests={} tasks={} writes={} rejects={}",
			D.Vsm.Local.Header[1],D.Vsm.Local.Header[4],D.Vsm.Local.Header[5],
			D.Vsm.Local.Header[7],D.Vsm.Local.Header[6],D.Vsm.Local.Header[12],
			D.Vsm.Local.Header[16],D.Vsm.Local.Header[17]));
		MAHO_TEST_REQUIRE_MSG(Context,LocalHeaderValid(D,6),F.Error);

		// The receiver fills the view; the blocker is behind the camera. The
		// center is inside the local shadow, the left edge is fully lit.
		constexpr U32 CenterPixel = 8u*17u+8u;
		constexpr U32 LeftPixel = 8u*17u+0u;
		constexpr U32 RightPixel = 8u*17u+11u;
		MAHO_TEST_CHECK(Context,D.Covered==Area && D.WithNormal==Area);
		MAHO_TEST_CHECK(Context,PixelLuminance(D.Pixels,CenterPixel)>0.0f);
		MAHO_TEST_CHECK(Context,PixelLuminance(D.ShadowPixels,CenterPixel)<
			0.001f*PixelLuminance(D.Pixels,CenterPixel));
		MAHO_TEST_CHECK(Context,PixelEqual(D.Pixels,D.ShadowPixels,LeftPixel));
		MAHO_TEST_CHECK(Context,PixelLuminance(D.ShadowPixels,RightPixel)<
			0.001f*PixelLuminance(D.Pixels,RightPixel));
		// The local VSM wrote at least one occluded receiver sample, and the
		// point light's six faces are all accounted for.
		const auto& H = D.Vsm.Local.Header;
		MAHO_TEST_CHECK(Context,H[KVsmLocalHeaderFault]==0 && H[KVsmLocalHeaderLights]>=1 &&
			H[KVsmLocalHeaderFaces]==6u && H[KVsmLocalHeaderMapped]>0 &&
			H[KVsmLocalHeaderRasterWrites]>0);
		MAHO_TEST_CHECK(Context,F.Work.Direct.Vsm.LocalMeta.IsValid() &&
			F.Work.Direct.Vsm.LocalDepth.IsValid() && F.Work.Direct.Vsm.LocalArguments.IsValid() &&
			F.Work.Direct.Vsm.LocalPageMeta.IsValid());

		// A still second frame must reuse the static local cache: no new pages,
		// no redraw and a positive static hit count.
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
		MAHO_TEST_CHECK(Context,H[KVsmLocalHeaderStaticHits]>0 &&
			H[KVsmLocalHeaderNewPages]==0 && H[KVsmLocalHeaderStaticDirty]==0 &&
			H[KVsmLocalHeaderDynamicDirty]==0 && H[KVsmLocalHeaderMapped]>0);

		// Moving the (dynamic) blocker must invalidate the local pages and move
		// the shadow: the right sample becomes lit, the left sample shadowed.
		auto Moved = HiddenBlocker(-0.2f);
		MAHO_TEST_REQUIRE_MSG(Context,F.Run({ Session,false,{ Moved } }),F.Error);
		MAHO_TEST_CHECK(Context,H[KVsmLocalHeaderStaticDirty]>0 || H[KVsmLocalHeaderDynamicDirty]>0);
		MAHO_TEST_CHECK(Context,PixelEqual(D.Pixels,D.ShadowPixels,RightPixel));
		MAHO_TEST_CHECK(Context,PixelLuminance(D.ShadowPixels,8u*17u+5u)<
			0.001f*PixelLuminance(D.Pixels,8u*17u+5u));
		F.Close(Context);
	}

	// Directional and local producers coexist: the directional clipmap's
	// occlusion words for the sun slot must be identical to the local-off run.
	{
		FDevice Control;
		Control.ShadowCasters = true;
		auto Budget = CoexistBudget();
		Budget.LocalLightShadows = false;
		Budget.LocalPages = 0;
		Budget.LocalClusters = 0;
		Control.Vsm = Budget;
		Control.Sources = { VerticalSun() };
		MAHO_TEST_REQUIRE_MSG(Context,Control.Enable(Context),Control.Error);
		MAHO_TEST_REQUIRE_MSG(Context,Control.Run(InitialBatch(SunBlocker())),Control.Error);
		const std::array<U32,KVsmLocalHeaderWords> NoLocal{};
		MAHO_TEST_CHECK(Context,Control.Value.Vsm.Local.Header==NoLocal);
		MAHO_TEST_CHECK(Context,!Control.Work.Direct.Vsm.LocalMeta.IsValid() &&
			!Control.Work.Direct.Vsm.LocalDepth.IsValid() &&
			!Control.Work.Direct.Vsm.LocalArguments.IsValid() &&
			!Control.Work.Direct.Vsm.LocalPageMeta.IsValid());
		Reference.resize(Area);
		for (U32 I=0; I<Area; ++I) Reference[I] = OcclusionAt(Control.Value,I,0);
		Control.Close(Context);
	}
	{
		FDevice Both;
		Both.ShadowCasters = true;
		Both.Vsm = CoexistBudget();
		Both.Sources = { VerticalSun(),PointBulb() };
		MAHO_TEST_REQUIRE_MSG(Context,Both.Enable(Context),Both.Error);
		MAHO_TEST_REQUIRE_MSG(Context,Both.Run(InitialBatch(SunBlocker())),Both.Error);
		const auto& R = Both.Value;
		MAHO_TEST_REQUIRE_MSG(Context,LocalHeaderValid(R,6),Both.Error);
		MAHO_TEST_CHECK(Context,(R.Vsm.Header[45]&4u)!=0u);
		U32 Occluded{};
		for (U32 I=0; I<Area; ++I)
		{
			MAHO_TEST_CHECK(Context,OcclusionAt(R,I,0)==Reference[I]);
			Occluded += Reference[I]!=0u?1u:0u;
		}
		MAHO_TEST_CHECK(Context,Occluded>0u && Occluded<Area);
		Both.Close(Context);
	}
}

// ── LocalVsm.SpotLightShadow ─────────────────────────────────────────────────────────────────────

void SpotLightShadow(Test::FCaseContext& Context)
{
	FDevice F;
	F.ShadowCasters = true;
	F.Vsm = LocalOnlyBudget(false);
	F.Sources = { SpotLamp() };
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context),F.Error);
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(InitialBatch(HiddenBlocker())),F.Error);
	Context.Report(std::format("LocalVsm spot: fault={} lights={} faces={} mapped={} requests={} tasks={} writes={} rejects={}",
		D.Vsm.Local.Header[1],D.Vsm.Local.Header[4],D.Vsm.Local.Header[5],
		D.Vsm.Local.Header[7],D.Vsm.Local.Header[6],D.Vsm.Local.Header[12],
		D.Vsm.Local.Header[16],D.Vsm.Local.Header[17]));
	MAHO_TEST_REQUIRE_MSG(Context,LocalHeaderValid(D,1),F.Error);

	constexpr U32 CenterPixel = 8u*17u+8u;
	constexpr U32 ConeLitPixel = 8u*17u+14u;  // x ~ 1.41: inside the cone, outside the shadow
	constexpr U32 CornerPixel = 0u;           // outside the 30-degree cone
	const auto& H = D.Vsm.Local.Header;
	MAHO_TEST_CHECK(Context,H[KVsmLocalHeaderLights]>=1 && H[KVsmLocalHeaderFaces]==1u &&
		H[KVsmLocalHeaderMapped]>0 && H[KVsmLocalHeaderFault]==0);
	Context.Report(std::format("LocalVsm spot center: P={} S={} occ={}",
		PixelLuminance(D.Pixels,CenterPixel),PixelLuminance(D.ShadowPixels,CenterPixel),
		OcclusionAt(D,CenterPixel,0)));
	MAHO_TEST_CHECK(Context,PixelLuminance(D.Pixels,CenterPixel)>0.0f);
	MAHO_TEST_CHECK(Context,PixelLuminance(D.ShadowPixels,CenterPixel)<
		0.001f*PixelLuminance(D.Pixels,CenterPixel));
	MAHO_TEST_CHECK(Context,PixelLuminance(D.Pixels,ConeLitPixel)>0.0f);
	MAHO_TEST_CHECK(Context,PixelEqual(D.Pixels,D.ShadowPixels,ConeLitPixel));
	MAHO_TEST_CHECK(Context,PixelLuminance(D.Pixels,CornerPixel)==0.0f &&
		PixelLuminance(D.ShadowPixels,CornerPixel)==0.0f);
	F.Close(Context);
}
// ── Translucent.DepthSortBlendRefract ────────────────────────────────────────────────────────────

void DepthSortBlendRefract(Test::FCaseContext& Context)
{
	CheckTranslucentSort(Context);

	FTranslucentFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	constexpr U32 W = 16, H = 16, Pixels = W*H;
	const FView View{ 1,0,{ 0,0,2 },{ 0,0,0 },KPi*0.5f,1,5,W,H,0 };
	const std::vector<FVec3> Black(Pixels,FVec3{ 0,0,0 });
	const std::vector<float> NoDepth(Pixels,0.0f);

	// Back-to-front compositing of two overlapping full-view quads, submitted
	// near-first so only the UE 64-bit key can put them in the right order.
	for (const ETranslucentBlendType Blend : { ETranslucentBlendType::PremultipliedAlpha,
		ETranslucentBlendType::AlphaBlend })
	{
		std::vector<FTranslucentVertex> V;
		std::vector<U32> I;
		std::vector<FTranslucentSurfaceItem> Items;
		AppendTranslucentQuad(V,I,-1.0f,3.0f,FVec3{ 0,0,1 },FVec3{ 1,1,1 });
		AppendTranslucentQuad(V,I,0.0f,2.0f,FVec3{ 0,0,1 },FVec3{ 1,1,1 });
		const FTranslucentSurfaceItem Far = StandardItem(0,{ 0,0,-1 },Blend,{ 1,0,0 },0.5f);
		const FTranslucentSurfaceItem Near = StandardItem(6,{ 0,0,0 },Blend,{ 0,0,1 },0.5f);
		Items = { Near,Far };
		const FTranslucentSceneInput Input = MakeTranslucentInput(V,I,Items,{ 1,1,1 },0.0f);
		std::vector<std::byte> Out,Depth;
		FTranslucentPassFrame PF{};
		MAHO_TEST_REQUIRE_MSG(Context,F.RunFrame(View,Black,NoDepth,Input,false,Out,Depth,&PF,F.Error),
			F.Error);
		MAHO_TEST_CHECK(Context,PF.Result.SortedItems==2 && PF.Result.StandardCount==2 &&
			PF.Result.WaterCount==0 && PF.Result.DrawnItems==2 && PF.Result.bForwardRan);
		// far*0.5 (drawn first) then near*0.5 over it = near*0.5 + far*0.25.
		const FVec3 Expected{ 0.25f,0.0f,0.5f };
		MAHO_TEST_CHECK_MSG(Context,ColorMismatches(Out,Pixels,Expected)==0,
			std::format("back-to-front blend mismatch: {} pixels",ColorMismatches(Out,Pixels,Expected)));
	}

	// SortPriority major over distance: the deliberately higher-priority far
	// quad is drawn last and therefore covers the near quad.
	{
		std::vector<FTranslucentVertex> V;
		std::vector<U32> I;
		std::vector<FTranslucentSurfaceItem> Items;
		AppendTranslucentQuad(V,I,-1.0f,3.0f,FVec3{ 0,0,1 },FVec3{ 1,1,1 });
		AppendTranslucentQuad(V,I,0.0f,2.0f,FVec3{ 0,0,1 },FVec3{ 1,1,1 });
		const FTranslucentSurfaceItem Far = StandardItem(0,{ 0,0,-1 },
			ETranslucentBlendType::PremultipliedAlpha,{ 1,0,0 },0.5f,1);
		const FTranslucentSurfaceItem Near = StandardItem(6,{ 0,0,0 },
			ETranslucentBlendType::PremultipliedAlpha,{ 0,0,1 },0.5f,0);
		Items = { Far,Near };
		const FTranslucentSceneInput Input = MakeTranslucentInput(V,I,Items,{ 1,1,1 },0.0f);
		std::vector<std::byte> Out,Depth;
		FTranslucentPassFrame PF{};
		MAHO_TEST_REQUIRE_MSG(Context,F.RunFrame(View,Black,NoDepth,Input,false,Out,Depth,&PF,F.Error),
			F.Error);
		const FVec3 Expected{ 0.5f,0.0f,0.25f };
		MAHO_TEST_CHECK_MSG(Context,ColorMismatches(Out,Pixels,Expected)==0,
			std::format("sort-priority reversal mismatch: {} pixels",ColorMismatches(Out,Pixels,Expected)));
	}

	// Read-only reverse-Z depth test: the left half has a nearer opaque value
	// (larger reverse-Z) so the translucent fragment must be discarded and the
	// original scene colour preserved; the depth texels must be untouched.
	{
		std::vector<FVec3> SceneColor(Pixels,FVec3{ 0.8f,0.2f,0.1f });
		std::vector<float> Depths(Pixels);
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
				Depths[Y*W+X] = X<W/2u?ReverseZDepth(1.5f):ReverseZDepth(3.0f);
		std::vector<FTranslucentVertex> V;
		std::vector<U32> I;
		std::vector<FTranslucentSurfaceItem> Items;
		AppendTranslucentQuad(V,I,0.0f,2.0f,FVec3{ 0,0,1 },FVec3{ 1,1,1 });
		FTranslucentSurfaceItem Item = StandardItem(0,{ 0,0,0 },
			ETranslucentBlendType::PremultipliedAlpha,{ 0,0,1 },0.5f);
		Item.IndexOfRefraction = 1.0f;
		Item.RefractionStrength = 0.0f;
		Items = { Item };
		const FTranslucentSceneInput Input = MakeTranslucentInput(V,I,Items,{ 1,1,1 },0.0f);
		std::vector<std::byte> Out,DepthOut;
		FTranslucentPassFrame PF{};
		MAHO_TEST_REQUIRE_MSG(Context,F.RunFrame(View,SceneColor,Depths,Input,true,Out,DepthOut,&PF,
			F.Error),F.Error);
		const std::vector<std::byte> InColor = EncodeHdrColors(SceneColor);
		U32 LeftExact = 0,LeftBlended = 0,RightMismatch = 0;
		const FVec3 Blended{ 0.4f,0.1f,0.55f };
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
			{
				const std::size_t Offset = std::size_t(Y*W+X)*8u;
				const FVec3 Actual = DecodeHdrColor(Out,Y*W+X);
				if (X<W/2u)
				{
					if (std::equal(Out.begin()+Offset,Out.begin()+Offset+8u,InColor.begin()+Offset))
						++LeftExact;
					if (NearColor(Actual,Blended)) ++LeftBlended;
				}
				else if (!NearColor(Actual,Blended)) ++RightMismatch;
			}
		MAHO_TEST_CHECK(Context,LeftExact==U32(W/2u)*H);
		MAHO_TEST_CHECK(Context,LeftBlended==0 && RightMismatch==0);
		const std::span<const std::byte> DepthBytes = std::as_bytes(
			std::span<const float>(Depths.data(),Depths.size()));
		MAHO_TEST_CHECK(Context,DepthOut.size()==DepthBytes.size() &&
			std::memcmp(DepthOut.data(),DepthBytes.data(),DepthBytes.size())==0);
	}

	// Refraction foreground protection: the distorted UV lands on a region
	// whose depth is nearer than the translucent surface, so the shader must
	// fall back to the un-offset UV and never pull the bright green foreground
	// colour into the blue background.
	const auto MakeRefractionQuad = [](std::vector<FTranslucentVertex>& V,std::vector<U32>& I,
		std::vector<FTranslucentSurfaceItem>& Items,FVec3 BaseColor,float Opacity)
	{
		AppendTranslucentQuad(V,I,0.0f,2.0f,FVec3{ 0.6f,0.0f,0.8f },FVec3{ 1,1,1 });
		FTranslucentSurfaceItem Item = StandardItem(0,{ 0,0,0 },
			ETranslucentBlendType::PremultipliedAlpha,BaseColor,Opacity);
		// ViewNormal.xy = 0.6, so (0.6 * 0.5 * 0.8333333) = +0.25 viewport U.
		Item.IndexOfRefraction = 1.5f;
		Item.RefractionStrength = 0.8333333f;
		Items = { Item };
	};
	{
		std::vector<FVec3> SceneColor(Pixels);
		std::vector<float> Depths(Pixels);
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
			{
				const bool Foreground = X>=W/2u;
				SceneColor[Y*W+X] = Foreground?FVec3{ 0,1,0 }:FVec3{ 0.1f,0.1f,0.6f };
				Depths[Y*W+X] = Foreground?ReverseZDepth(1.5f):ReverseZDepth(4.0f);
			}
		std::vector<FTranslucentVertex> V;
		std::vector<U32> I;
		std::vector<FTranslucentSurfaceItem> Items;
		MakeRefractionQuad(V,I,Items,{ 0,0,0 },0.5f);
		const FTranslucentSceneInput Input = MakeTranslucentInput(V,I,Items,{ 0,0,0 },0.0f);
		std::vector<std::byte> Out,Depth;
		FTranslucentPassFrame PF{};
		MAHO_TEST_REQUIRE_MSG(Context,F.RunFrame(View,SceneColor,Depths,Input,false,Out,Depth,&PF,
			F.Error),F.Error);
		U32 Bad = 0;
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=4; X<8; ++X)
				if (!NearColor(DecodeHdrColor(Out,Y*W+X),FVec3{ 0.05f,0.05f,0.3f })) ++Bad;
		MAHO_TEST_CHECK_MSG(Context,Bad==0,
			std::format("foreground refraction protection failed: {} pixels",Bad));
	}
	{
		// Same offset with no foreground depth: refraction must sample the
		// green region at U+0.25, proving the offset itself is live.
		std::vector<FVec3> SceneColor(Pixels);
		const std::vector<float> Depths(Pixels,ReverseZDepth(4.0f));
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
				SceneColor[Y*W+X] = X>=W/2u?FVec3{ 0,1,0 }:FVec3{ 0.1f,0.1f,0.6f };
		std::vector<FTranslucentVertex> V;
		std::vector<U32> I;
		std::vector<FTranslucentSurfaceItem> Items;
		MakeRefractionQuad(V,I,Items,{ 0,0,0 },0.5f);
		const FTranslucentSceneInput Input = MakeTranslucentInput(V,I,Items,{ 0,0,0 },0.0f);
		std::vector<std::byte> Out,Depth;
		FTranslucentPassFrame PF{};
		MAHO_TEST_REQUIRE_MSG(Context,F.RunFrame(View,SceneColor,Depths,Input,false,Out,Depth,&PF,
			F.Error),F.Error);
		U32 Bad = 0;
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=4; X<8; ++X)
				if (!NearColor(DecodeHdrColor(Out,Y*W+X),FVec3{ 0.0f,0.5f,0.0f })) ++Bad;
		MAHO_TEST_CHECK_MSG(Context,Bad==0,
			std::format("open-background refraction failed: {} pixels",Bad));
	}
	F.Close(Context);
}

// ── Translucent.WaterBeerLambertAndFog ───────────────────────────────────────────────────────────

void WaterBeerLambertAndFog(Test::FCaseContext& Context)
{
	FTranslucentWaterParams Water;
	Water.AbsorptionCoeff = { 0.45f,0.12f,0.06f };
	Water.ScatteringCoeff = { 0.05f,0.14f,0.18f };
	Water.IndexOfRefraction = 1.333f;
	Water.RefractionStrength = 0.0f;
	Water.Roughness = 0.08f;
	Water.SpecularF0 = 0.02f;

	// CPU analytic Beer-Lambert solution and the two saturating bounds.
	{
		FVec3 T,Factor;
		EvaluateWaterBeerLambert(0.5f,Water,T,Factor);
		const FVec3 Ext = Water.AbsorptionCoeff+Water.ScatteringCoeff;
		const FVec3 ExpectedT{ std::exp(-Ext.X*0.5f),std::exp(-Ext.Y*0.5f),std::exp(-Ext.Z*0.5f) };
		const auto Scatter = [&](float S,float E,float Tr)
		{
			return std::clamp(S*(1.0f-Tr)/(std::max)(E,1.0e-5f),0.0f,1.0f);
		};
		const FVec3 ExpectedF{ Scatter(Water.ScatteringCoeff.X,Ext.X,ExpectedT.X),
			Scatter(Water.ScatteringCoeff.Y,Ext.Y,ExpectedT.Y),
			Scatter(Water.ScatteringCoeff.Z,Ext.Z,ExpectedT.Z) };
		MAHO_TEST_CHECK(Context,NearColor(T,ExpectedT,1.0e-6f));
		MAHO_TEST_CHECK(Context,NearColor(Factor,ExpectedF,1.0e-6f));
		FVec3 T0,F0;
		EvaluateWaterBeerLambert(0.0f,Water,T0,F0);
		MAHO_TEST_CHECK(Context,NearColor(T0,FVec3{ 1,1,1 },1.0e-6f) &&
			NearColor(F0,FVec3{ 0,0,0 },1.0e-6f));
		FVec3 TN,FN;
		EvaluateWaterBeerLambert(-3.0f,Water,TN,FN);
		MAHO_TEST_CHECK(Context,NearColor(TN,T0,1.0e-6f) && NearColor(FN,F0,1.0e-6f));
		FVec3 T2,F2;
		EvaluateWaterBeerLambert(1.0f,Water,T2,F2);
		MAHO_TEST_CHECK(Context,T2.X<T.X && T2.Y<T.Y && T2.Z<T.Z);
	}

	FTranslucentFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	constexpr U32 W = 16, H = 16, Pixels = W*H;
	const FView View{ 1,0,{ 0,0,2 },{ 0,0,0 },KPi*0.5f,1,5,W,H,0 };
	const FVec3 BackgroundColor{ 0.25f,0.5f,0.75f };
	const std::vector<FVec3> Background(Pixels,BackgroundColor);

	// Shallow (left) vs deep (right) water over a fixed background. Both
	// SceneDepth and the geometry are known, so Beer-Lambert is quantitative.
	{
		std::vector<float> Depths(Pixels);
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
				Depths[Y*W+X] = X<W/2u?ReverseZDepth(2.5f):ReverseZDepth(4.5f);
		std::vector<FTranslucentVertex> V;
		std::vector<U32> I;
		std::vector<FTranslucentSurfaceItem> Items;
		AppendTranslucentQuad(V,I,0.0f,2.0f,FVec3{ 0,0,1 },FVec3{ 1,1,1 });
		Items = { WaterItem(0,{ 0,0,0 },Water) };
		const FTranslucentSceneInput Input = MakeTranslucentInput(V,I,Items,{ 0,0,0 },0.0f);
		std::vector<std::byte> Out,Depth;
		FTranslucentPassFrame PF{};
		MAHO_TEST_REQUIRE_MSG(Context,F.RunFrame(View,Background,Depths,Input,false,Out,Depth,&PF,
			F.Error),F.Error);
		MAHO_TEST_CHECK(Context,PF.Result.WaterCount==1 && PF.Result.StandardCount==0 &&
			PF.Result.DrawnItems==1 && PF.Result.bForwardRan);
		const float ShallowDepth = 1.25f/(ReverseZDepth(2.5f)+0.25f)-2.0f;
		const float DeepDepth = 1.25f/(ReverseZDepth(4.5f)+0.25f)-2.0f;
		U32 Bad = 0;
		float MaxRel = 0.0f;
		FVec3 ShallowSum{ 0,0,0 },DeepSum{ 0,0,0 };
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
			{
				const bool Shallow = X<W/2u;
				const FVec3 World = WorldAtPlane(View,0.0f,X,Y,W,H);
				const FVec3 Expected = ExpectedWaterColor(View,World,BackgroundColor,
					Shallow?ShallowDepth:DeepDepth,Water,{ 0,0,0 });
				const FVec3 Actual = DecodeHdrColor(Out,Y*W+X);
				if (!NearColor(Actual,Expected,3.0e-3f)) ++Bad;
				MaxRel = (std::max)(MaxRel,MaxRelativeError(Actual,Expected));
				(Shallow?ShallowSum:DeepSum) = (Shallow?ShallowSum:DeepSum)+Actual;
			}
		MAHO_TEST_CHECK_MSG(Context,Bad==0,
			std::format("water Beer-Lambert pixels mismatched: {}",Bad));
		MAHO_TEST_CHECK(Context,MaxRel<0.01f);
		const FVec3 ShallowMean = ShallowSum*(1.0f/float(U32(W/2u)*H));
		const FVec3 DeepMean = DeepSum*(1.0f/float(U32(W/2u)*H));
		MAHO_TEST_CHECK(Context,DeepMean.X<ShallowMean.X*0.7f &&
			DeepMean.Y<ShallowMean.Y*0.7f && DeepMean.Z<ShallowMean.Z*0.7f);
	};

	// Analytic in-scattering: ambient light enters through the scattering
	// coefficient and the saturating (1 - T)/extinction factor.
	{
		std::vector<float> Depths(Pixels);
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
				Depths[Y*W+X] = X<W/2u?ReverseZDepth(2.5f):ReverseZDepth(4.5f);
		std::vector<FTranslucentVertex> V;
		std::vector<U32> I;
		std::vector<FTranslucentSurfaceItem> Items;
		AppendTranslucentQuad(V,I,0.0f,2.0f,FVec3{ 0,0,1 },FVec3{ 1,1,1 });
		Items = { WaterItem(0,{ 0,0,0 },Water) };
		const FVec3 Ambient{ 0.2f,0.3f,0.4f };
		const FTranslucentSceneInput Input = MakeTranslucentInput(V,I,Items,Ambient,0.0f);
		std::vector<std::byte> Out,Depth;
		FTranslucentPassFrame PF{};
		MAHO_TEST_REQUIRE_MSG(Context,F.RunFrame(View,Background,Depths,Input,false,Out,Depth,&PF,
			F.Error),F.Error);
		const float ShallowDepth = 1.25f/(ReverseZDepth(2.5f)+0.25f)-2.0f;
		const float DeepDepth = 1.25f/(ReverseZDepth(4.5f)+0.25f)-2.0f;
		U32 Bad = 0;
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
			{
				const bool Shallow = X<W/2u;
				const FVec3 World = WorldAtPlane(View,0.0f,X,Y,W,H);
				const FVec3 Expected = ExpectedWaterColor(View,World,BackgroundColor,
					Shallow?ShallowDepth:DeepDepth,Water,Ambient);
				if (!NearColor(DecodeHdrColor(Out,Y*W+X),Expected,3.0e-3f)) ++Bad;
			}
		MAHO_TEST_CHECK_MSG(Context,Bad==0,
			std::format("water in-scattering pixels mismatched: {}",Bad));
		MAHO_TEST_CHECK(Context,AllFiniteColor(Out,Pixels));
	};

	FTranslucentFogParams Fog;
	Fog.bApplyHeightFog = true;
	Fog.bApplyAerialPerspective = true;
	Fog.FogDensity = 0.3f;
	Fog.FogHeightFalloff = 0.1f;
	Fog.FogBaseHeight = 0.0f;
	Fog.FogInscatteringColor = { 0.1f,0.2f,0.3f };
	Fog.SunDirection = { 0.0f,-1.0f,0.0f };
	Fog.SunInscatteringColor = { 0.4f,0.3f,0.2f };
	Fog.SunInscatteringExponent = 8.0f;
	Fog.StartDistance = 0.0f;
	Fog.MaxOpacity = 1.0f;
	Fog.AerialPerspectiveColor = { 0.25f,0.4f,0.6f };
	Fog.AerialPerspectiveExtinction = { 0.05f,0.06f,0.07f };
	Fog.AerialPerspectiveDistanceScale = 1.0f;

	const float FogFrameDepth = ReverseZDepth(4.5f);
	const auto RunFogFrame = [&](float Z,float HalfExtent,float& MeanAlpha)
	{
		std::vector<float> Depths(Pixels,FogFrameDepth);
		std::vector<FTranslucentVertex> V;
		std::vector<U32> I;
		std::vector<FTranslucentSurfaceItem> Items;
		AppendTranslucentQuad(V,I,Z,HalfExtent,FVec3{ 0,0,1 },FVec3{ 1,1,1 });
		Items = { WaterItem(0,{ 0,0,Z },Water) };
		const FTranslucentSceneInput Input = MakeTranslucentInput(V,I,Items,{ 0,0,0 },0.0f,Fog);
		std::vector<std::byte> Out,Depth;
		FTranslucentPassFrame PF{};
		const bool Ran = F.RunFrame(View,Background,Depths,Input,false,Out,Depth,&PF,F.Error);
		if (!Ran)
		{
			MAHO_TEST_CHECK(Context,false);
			MeanAlpha = 0.0f;
			return;
		}
		const float WaterDepth = 1.25f/(FogFrameDepth+0.25f)-(2.0f-Z);
		U32 Bad = 0;
		float AlphaSum = 0.0f;
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
			{
				const FVec3 World = WorldAtPlane(View,Z,X,Y,W,H);
				const FVec3 Base = ExpectedWaterColor(View,World,BackgroundColor,WaterDepth,Water,
					{ 0,0,0 });
				const FVec3 Expected = ExpectedFoggedWater(View,World,Base,Fog);
				if (!NearColor(DecodeHdrColor(Out,Y*W+X),Expected,5.0e-3f)) ++Bad;
				AlphaSum += FogLayer(View,World,Fog).W;
			}
		MeanAlpha = AlphaSum/float(Pixels);
		MAHO_TEST_CHECK_MSG(Context,Bad==0,
			std::format("water fog pixels mismatched at z={}: {}",Z,Bad));
		MAHO_TEST_CHECK(Context,AllFiniteColor(Out,Pixels));
	};
	float NearAlpha = 0.0f,FarAlpha = 0.0f;
	RunFogFrame(0.0f,2.0f,NearAlpha);
	RunFogFrame(-1.0f,3.0f,FarAlpha);
	MAHO_TEST_CHECK(Context,NearAlpha>0.0f && FarAlpha>0.0f && FarAlpha<NearAlpha);
	F.Close(Context);
}

// ── Wave2B.OffSwitchByteEquivalence ─────────────────────────────────────────────────────────────

void OffSwitchByteEquivalence(Test::FCaseContext& Context)
{
	// Defaults and published plans.
	const FVsmBudget DefaultBudget{};
	MAHO_TEST_CHECK(Context,!DefaultBudget.LocalLightShadows && DefaultBudget.LocalPages==0);
	const FVsmBudget ReferenceBudget{ 32,3 };
	const FRDGPlan Baseline = DirectPlan(true,ReferenceBudget);
	MAHO_TEST_CHECK(Context,Baseline.Buffers==14 && Baseline.Textures==0 && Baseline.Passes==22);
	const FVsmBudget OffBudget{ 32,3 };
	const FRDGPlan OffPlan = DirectPlan(true,OffBudget);
	MAHO_TEST_CHECK(Context,OffPlan.Buffers==Baseline.Buffers && OffPlan.Textures==Baseline.Textures &&
		OffPlan.Passes==Baseline.Passes);
	const FRDGPlan OffTranslucent = TranslucentPlan(false);
	MAHO_TEST_CHECK(Context,OffTranslucent.Buffers==0 && OffTranslucent.Textures==0 &&
		OffTranslucent.Passes==0);

	// Directional VSM with local shadows off: two identical frames must be
	// byte-identical and allocate no local resources/report.
	std::vector<U32> Terms,DirectPixels,ShadowTerms,ShadowPixels,ShadowRecord;
	const std::array<U32,KVsmLocalHeaderWords> NoLocal{};
	{
		FDevice F;
		F.ShadowCasters = true;
		F.Vsm = DirectionalBudget();
		F.Sources = { VerticalSun() };
		MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context),F.Error);
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(InitialBatch(SunBlocker())),F.Error);
		const auto& D1 = F.Value;
		MAHO_TEST_CHECK(Context,(D1.Vsm.Header[45]&4u)==0u);
		MAHO_TEST_CHECK(Context,D1.Vsm.Local.Header==NoLocal && D1.Vsm.Local.Meta.empty() &&
			D1.Vsm.Local.Depth.empty() && D1.Vsm.Local.PageMeta.empty());
		MAHO_TEST_CHECK(Context,D1.Vsm.Local.Fault==0 && D1.Vsm.Local.LocalLights==0 &&
			D1.Vsm.Local.LocalFaces==0 && D1.Vsm.Local.MappedPages==0 &&
			D1.Vsm.Local.OverflowPages==0 && D1.Vsm.Local.RequestedPages==0 &&
			D1.Vsm.Local.CacheHits==0 && D1.Vsm.Local.StaticDirtyPages==0 &&
			D1.Vsm.Local.DynamicDirtyPages==0 && D1.Vsm.Local.MergedPages==0 &&
			D1.Vsm.Local.SkippedLights==0 && D1.Vsm.Local.Tasks==0);
		MAHO_TEST_CHECK(Context,!F.Work.Direct.Vsm.LocalMeta.IsValid() &&
			!F.Work.Direct.Vsm.LocalDepth.IsValid() &&
			!F.Work.Direct.Vsm.LocalArguments.IsValid() &&
			!F.Work.Direct.Vsm.LocalPageMeta.IsValid());
		Terms = D1.Terms;
		DirectPixels = D1.Pixels;
		ShadowTerms = D1.ShadowTerms;
		ShadowPixels = D1.ShadowPixels;
		ShadowRecord = D1.Shadow;

		MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
		const auto& D2 = F.Value;
		MAHO_TEST_CHECK(Context,D2.Terms==Terms && D2.Pixels==DirectPixels &&
			D2.ShadowTerms==ShadowTerms && D2.ShadowPixels==ShadowPixels);
		// The per-receiver VSM records (position, normal, request bitsets and
		// the 16-bit occlusion words) are the shared directional visibility
		// output. The header carries per-frame snapshots, so compare from the
		// first pixel record onward: this is the visibility publication bytes.
		const U64 PixelStart = ShadowWords(0,D2.HighWater,true);
		const bool SameVisibility = ShadowRecord.size()==D2.Shadow.size() &&
			PixelStart<=ShadowRecord.size() &&
			std::equal(ShadowRecord.begin()+static_cast<std::ptrdiff_t>(PixelStart),
				ShadowRecord.end(),D2.Shadow.begin()+static_cast<std::ptrdiff_t>(PixelStart));
		MAHO_TEST_CHECK(Context,SameVisibility);
		MAHO_TEST_CHECK(Context,D2.Vsm.Local.Header==NoLocal &&
			D2.Vsm.Local.Meta.empty() && D2.Vsm.Local.Depth.empty() &&
			D2.Vsm.Local.PageMeta.empty());
		MAHO_TEST_CHECK(Context,(D2.Vsm.Header[45]&4u)==0u &&
			!F.Work.Direct.Vsm.LocalMeta.IsValid() &&
			!F.Work.Direct.Vsm.LocalDepth.IsValid() &&
			!F.Work.Direct.Vsm.LocalArguments.IsValid() &&
			!F.Work.Direct.Vsm.LocalPageMeta.IsValid());
		F.Close(Context);
	}

	// Empty translucent input: the copy pass alone must republish SceneColorIn
	// byte-for-byte and the depth texture must remain untouched.
	{
		FTranslucentFixture T;
		MAHO_TEST_REQUIRE_MSG(Context,T.Start(Context),T.Error);
		constexpr U32 W = 16, H = 16, Pixels = W*H;
		const FView View{ 1,0,{ 0,0,2 },{ 0,0,0 },KPi*0.5f,1,5,W,H,0 };
		std::vector<FVec3> SceneColor(Pixels);
		for (U32 Y=0; Y<H; ++Y)
			for (U32 X=0; X<W; ++X)
				SceneColor[Y*W+X] = FVec3{ 0.125f*float(X),0.25f*float(Y%3u),0.5f };
		const std::vector<float> Depths(Pixels,ReverseZDepth(2.5f));
		std::vector<FTranslucentVertex> EmptyVertices;
		std::vector<U32> EmptyIndices;
		std::vector<FTranslucentSurfaceItem> EmptyItems;
		FTranslucentSceneInput Input;
		Input.Vertices = EmptyVertices;
		Input.Indices = EmptyIndices;
		Input.Items = EmptyItems;
		std::vector<std::byte> Out,DepthOut;
		FTranslucentPassFrame PF{};
		MAHO_TEST_REQUIRE_MSG(Context,T.RunFrame(View,SceneColor,Depths,Input,true,Out,DepthOut,&PF,
			T.Error),T.Error);
		const std::vector<std::byte> InColor = EncodeHdrColors(SceneColor);
		MAHO_TEST_CHECK(Context,Out.size()==InColor.size() &&
			std::memcmp(Out.data(),InColor.data(),InColor.size())==0);
		MAHO_TEST_CHECK(Context,PF.Result.SortedItems==0 && PF.Result.StandardCount==0 &&
			PF.Result.WaterCount==0 && PF.Result.DrawnItems==0 && PF.Result.CopyPasses==1 &&
			PF.Result.ForwardPasses==0 && !PF.Result.bForwardRan);
		const std::span<const std::byte> DepthBytes = std::as_bytes(
			std::span<const float>(Depths.data(),Depths.size()));
		MAHO_TEST_CHECK(Context,DepthOut.size()==DepthBytes.size() &&
			std::memcmp(DepthOut.data(),DepthBytes.data(),DepthBytes.size())==0);
		T.Close(Context);
	}
}
} // namespace

MAHO_TEST_CASE("LocalVsm.PointLightShadow",PointLightShadow)
MAHO_TEST_CASE("LocalVsm.SpotLightShadow",SpotLightShadow)
MAHO_TEST_CASE("Translucent.DepthSortBlendRefract",DepthSortBlendRefract)
MAHO_TEST_CASE("Translucent.WaterBeerLambertAndFog",WaterBeerLambertAndFog)
MAHO_TEST_CASE("Wave2B.OffSwitchByteEquivalence",OffSwitchByteEquivalence)
