/// Sub-pixel camera jitter contracts and the real-device depth/HDR frame
/// export. CPU packing is compared with GLSL unpackSnorm2x16 semantics; the
/// GPU case drives the complete GPAG -> depth -> surface -> light -> indirect
/// -> export chain and reads the two exported textures back bit by bit.
#include "DirectLightingDevice.h"

#include <GpuScene/IFrameExport.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::DirectDevice;

float HalfToFloat(std::uint16_t H)
{
	const std::uint32_t Sign = std::uint32_t(H>>15u)<<31u;
	const std::uint32_t Exponent = (H>>10u)&0x1fu;
	const std::uint32_t Mantissa = H&0x3ffu;
	if (Exponent==0u)
	{
		if (Mantissa==0u) return std::bit_cast<float>(Sign);
		const float Value = std::ldexp(float(Mantissa),-24);
		return Sign?-Value:Value;
	}
	if (Exponent==31u) return std::bit_cast<float>(Sign|0x7f800000u|(Mantissa<<13u));
	return std::bit_cast<float>(Sign|((Exponent+112u)<<23u)|(Mantissa<<13u));
}

void PackAndViewContract(Test::FCaseContext& Context)
{
	// (0,0) must encode as exactly zero so every unjittered shader takes
	// its original arithmetic path without a representation shift.
	MAHO_TEST_CHECK(Context,PackJitterPixels({0.0f,0.0f})==0u);
	const FVec2 Zero = UnpackJitterPixels(0u);
	MAHO_TEST_CHECK(Context,Zero.X==0.0f && Zero.Y==0.0f);
	MAHO_TEST_CHECK(Context,PackJitterPixels({1.0f,0.0f})==32767u);
	MAHO_TEST_CHECK(Context,PackJitterPixels({0.0f,1.0f})==(32767u<<16u));
	MAHO_TEST_CHECK(Context,(PackJitterPixels({-1.0f,0.0f})&0xffffu)==0x8001u);
	MAHO_TEST_CHECK(Context,UnpackJitterPixels(0x8001u).X==-1.0f);
	// The clamp is part of the storage contract, not an artificial range.
	const FVec2 Clamped = UnpackJitterPixels(PackJitterPixels({4.0f,-4.0f}));
	MAHO_TEST_CHECK(Context,Clamped.X==1.0f && Clamped.Y==-1.0f);
	for (const float Value : {-1.0f,-0.5f,-0.25f,-0.125f,0.0f,0.125f,0.25f,0.5f,1.0f})
	{
		const FVec2 Round = UnpackJitterPixels(PackJitterPixels({Value,-Value}));
		MAHO_TEST_CHECK(Context,std::abs(Round.X-Value)<1.0e-4f &&
			std::abs(Round.Y+Value)<1.0e-4f);
	}
	MAHO_TEST_CHECK(Context,(PackJitterPixels({std::numeric_limits<float>::infinity(),0.0f})>>16u)==0u);

	FView View{47,0,{0,0,2},{0,0,0},KPi*0.5f,1,5,8,8,0};
	FMat4 Rotation0, Projection0, Rotation1, Projection1;
	MAHO_TEST_REQUIRE(Context,View.Matrices(Rotation0,Projection0));
	View.JitterPixels = {0.5f,-0.25f};
	MAHO_TEST_REQUIRE(Context,View.Matrices(Rotation1,Projection1));
	bool Same = true;
	for (int Index = 0; Index<16; ++Index)
		Same = Same && Rotation0.M[Index]==Rotation1.M[Index] && Projection0.M[Index]==Projection1.M[Index];
	MAHO_TEST_CHECK(Context,Same);
	// NaN and infinity are rejected before they can be packed into a work block.
	View.JitterPixels = {std::numeric_limits<float>::quiet_NaN(),0.0f};
	MAHO_TEST_CHECK(Context,!View.Matrices(Rotation1,Projection1));
	View.JitterPixels = {0.0f,std::numeric_limits<float>::infinity()};
	MAHO_TEST_CHECK(Context,!View.Matrices(Rotation1,Projection1));
	// A projection change after the failed validation must not have landed.
	View.JitterPixels = {0.0f,0.0f};
	MAHO_TEST_REQUIRE(Context,View.Matrices(Rotation1,Projection1));
	for (int Index = 0; Index<16; ++Index)
		MAHO_TEST_CHECK(Context,Rotation0.M[Index]==Rotation1.M[Index] &&
			Projection0.M[Index]==Projection1.M[Index]);

	// The packed depth work still fits one 128-byte push constant range.
	static_assert(sizeof(FDepthWork)==128u && KDepthPushBytes==128u &&
		offsetof(FDepthWork,Extent)==104u && offsetof(FDepthWork,PackedJitter)==124u);
}

void JitterRasterAndReconstruct(Test::FCaseContext& Context)
{
	FDevice F;
	F.ShadowCasters = true;
	F.Sky = FSkySource{17,true,{.75f,0,.5f},{0,.25f,1},2};
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,2,Sheet(),false,1),F.Error);
	auto* Gpu = GetService<IGpuScene>();
	MAHO_TEST_REQUIRE(Context,Gpu!=nullptr);
	auto Export = Gpu->CreateFrameExport();
	MAHO_TEST_REQUIRE(Context,Export!=nullptr);
	FFrameExportDesc Wrong;
	Wrong.ColorFormat = ERHIFormat::R8G8B8A8_UNorm;
	std::string InitError;
	MAHO_TEST_CHECK(Context,!Export->Initialize(Wrong,InitError));
	MAHO_TEST_REQUIRE_MSG(Context,Export->Initialize(F.Error),F.Error);

	const U32 Pixels = Eye.Width*Eye.Height;
	const U64 HdrBytes = U64(Pixels)*8u, DepthBytes = U64(Pixels)*4u;
	const FRHIBufferDesc HdrReadDesc{HdrBytes,ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,"Export.HdrRead"};
	const FRHIBufferDesc DepthReadDesc{DepthBytes,ERHIBufferUsage::TransferDst,ERHIMemoryUsage::GpuToCpu,"Export.DepthRead"};
	const auto HdrRead = F.Rhi->CreateBuffer(HdrReadDesc);
	const auto DepthRead = F.Rhi->CreateBuffer(DepthReadDesc);
	MAHO_TEST_REQUIRE(Context,HdrRead.IsValid() && DepthRead.IsValid());
	FView Current = Eye;
	float CurrentExposure = 1.0f;
	// One export pass plus one copy pass, and the two transient outputs.
	F.ConsumerPlan.Textures += 2;
	F.ConsumerPlan.Passes += 2;
	F.AfterLighting = [&](IRDGBuilder& G,std::size_t,const FIndirectFrame& E)
	{
		FRHITextureDesc HdrDesc;
		HdrDesc.Width = Current.Width;
		HdrDesc.Height = Current.Height;
		HdrDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		HdrDesc.Usage = ERHITextureUsage::Storage|ERHITextureUsage::TransferSrc;
		HdrDesc.DebugName = "Export.Hdr";
		FRHITextureDesc DepthDesc;
		DepthDesc.Width = Current.Width;
		DepthDesc.Height = Current.Height;
		DepthDesc.Format = ERHIFormat::R32_SFloat;
		DepthDesc.Usage = ERHITextureUsage::Storage|ERHITextureUsage::TransferSrc;
		DepthDesc.DebugName = "Export.Depth";
		const auto Hdr = G.CreateTransientTexture(HdrDesc);
		const auto Depth = G.CreateTransientTexture(DepthDesc);
		if (!Hdr.IsValid() || !Depth.IsValid()) return false;
		if (!Export->Record(G,Current,F.Depth,E,Hdr,Depth,CurrentExposure,F.Error)) return false;
		const auto HdrTarget = G.ImportExternalBuffer("Export.HdrRead",HdrRead,HdrReadDesc,
			ERHIBufferState::TransferDst);
		const auto DepthTarget = G.ImportExternalBuffer("Export.DepthRead",DepthRead,DepthReadDesc,
			ERHIBufferState::TransferDst);
		if (!HdrTarget.IsValid() || !DepthTarget.IsValid()) return false;
		return G.AddPass("Frame.Export.Readback",[=](IRDGPassBuilder& B)->FRDGExecuteFn
		{
			B.ReadTexture(Hdr,ERHITextureState::TransferSrc);
			B.ReadTexture(Depth,ERHITextureState::TransferSrc);
			B.WriteBuffer(HdrTarget,ERHIBufferState::TransferDst);
			B.WriteBuffer(DepthTarget,ERHIBufferState::TransferDst);
			return [=](const FRDGPassContext& C)
			{
				C.CommandList.CopyTextureToBuffer(C.GetRHITexture(Hdr),C.GetRHIBuffer(HdrTarget));
				C.CommandList.CopyTextureToBuffer(C.GetRHITexture(Depth),C.GetRHIBuffer(DepthTarget));
			};
		}).IsValid();
	};

	auto A = Plane(0,Opaque,2);
	A.Scale = {1.0f,1.0f,1.0f};
	A.RotationEuler.Z = 0.4f;
	const FBatch Cover{Session,true,{A}};
	const FBatch Still{Session,false,{}};
	std::vector<U32> FirstHdr(Pixels*2), FirstDepth(Pixels), SecondHdr(Pixels*2), SecondDepth(Pixels);
	std::vector<U32> JitterDepth(Pixels);

	const auto Read = [&](std::vector<U32>& Hdr,std::vector<U32>& Depth)
	{
		return F.Rhi->ReadbackBuffer(HdrRead,std::as_writable_bytes(std::span(Hdr))) &&
			F.Rhi->ReadbackBuffer(DepthRead,std::as_writable_bytes(std::span(Depth)));
	};
	const auto CheckDepth = [&](const std::vector<U32>& Exported)
	{
		bool Ok = Exported.size()==F.Pixels.Depth.size();
		for (U32 I = 0; Ok && I<Pixels; ++I)
		{
			const U32 Expected = F.Pixels.Depth[I]?F.Pixels.Depth[I]-1u:0u;
			Ok = Exported[I]==Expected;
		}
		return Ok;
	};

	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Cover,Current),F.Error);
	MAHO_TEST_REQUIRE(Context,Read(FirstHdr,FirstDepth));
	MAHO_TEST_REQUIRE(Context,F.Environment.Pixels.size()==4ull*Pixels);
	U32 Covered{};
	for (const U32 Value : F.Pixels.Depth) Covered += Value!=0u;
	MAHO_TEST_CHECK(Context,CheckDepth(FirstDepth) && Covered>0 && Covered<Pixels);
	bool HdrOk = true;
	for (U32 I = 0; I<Pixels; ++I)
	{
		const U32* Source = F.Environment.Pixels.data()+4u*I;
		const U32 Low = FirstHdr[2u*I], High = FirstHdr[2u*I+1u];
		const float Actual[4]{
			HalfToFloat(static_cast<std::uint16_t>(Low&0xffffu)),
			HalfToFloat(static_cast<std::uint16_t>(Low>>16u)),
			HalfToFloat(static_cast<std::uint16_t>(High&0xffffu)),
			HalfToFloat(static_cast<std::uint16_t>(High>>16u))};
		for (U32 C = 0; C<3u; ++C)
		{
			const float Raw = std::bit_cast<float>(Source[C])*CurrentExposure;
			const float Expected = std::isfinite(Raw)?Raw:0.0f;
			if (std::abs(Actual[C]-Expected)>1.0e-2f*(std::max)(1.0f,std::abs(Expected))) HdrOk = false;
		}
		HdrOk = HdrOk && Actual[3]==1.0f;
	}
	MAHO_TEST_CHECK(Context,HdrOk);

	// A second frame with the same zero jitter must be bit-identical.
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Still,Current),F.Error);
	MAHO_TEST_REQUIRE(Context,Read(SecondHdr,SecondDepth));
	MAHO_TEST_CHECK(Context,SecondDepth==FirstDepth && SecondHdr==FirstHdr);

	// A non-zero sub-pixel offset changes the exported depth edges.
	FView Jittered = Eye;
	Jittered.JitterPixels = {0.5f,0.25f};
	Current = Jittered;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Still,Jittered),F.Error);
	MAHO_TEST_REQUIRE(Context,Read(SecondHdr,JitterDepth));
	U32 Changed{};
	for (U32 I = 0; I<Pixels; ++I) Changed += JitterDepth[I]!=FirstDepth[I];
	MAHO_TEST_CHECK(Context,CheckDepth(JitterDepth) && Changed>0u && Changed<Pixels);

	MAHO_TEST_CHECK(Context,Export->Close());
	Export.reset();
	F.Rhi->DestroyBuffer(HdrRead);
	F.Rhi->DestroyBuffer(DepthRead);
	F.Close(Context);
}
} // namespace

MAHO_TEST_CASE("GpuScene.JitterPackAndViewContract",PackAndViewContract)
MAHO_TEST_CASE("GpuScene.JitterRasterAndReconstruct",JitterRasterAndReconstruct)
