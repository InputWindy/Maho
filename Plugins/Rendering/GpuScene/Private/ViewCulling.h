/// Per-view front end. The draw stream and VF consumers remain the same
/// when a view selects a coarser cut than the installation makes available.
/// See docs/ue_distill/{RenderViewCulling,GeometryGpuInstall}.md.
#pragma once

#include "VertexDispatch.h"

namespace Maho::GpuScene::Detail::Vertex
{
#include "ViewScratch.generated.h"
#include "ViewFeedback.generated.h"
#include "ViewWork.generated.h"

/// IEEE binary16 round-to-nearest-even, matching GLSL unpackHalf2x16.
/// The view push block carries the jitter NDC as half2x16 because it has
/// no viewport extent; the depth block keeps the full snorm pixel pair.
inline U32 HalfBits(float Value) noexcept
{
	const U32 Bits = std::bit_cast<U32>(Value);
	const U32 Sign = (Bits>>16)&0x8000u;
	const U32 Exponent = (Bits>>23)&0xffu;
	U32 Mantissa = Bits&0x7fffffu;
	if (Exponent==0xffu) return Sign|0x7c00u|(Mantissa?0x200u:0u);
	const int HalfExponent = static_cast<int>(Exponent)-127+15;
	if (HalfExponent>=31) return Sign|0x7c00u;
	if (HalfExponent<=0)
	{
		if (HalfExponent<-10) return Sign;
		Mantissa |= 0x800000u;
		const U32 Shift = static_cast<U32>(14-HalfExponent);
		U32 Half = Mantissa>>Shift;
		const U32 Remainder = Mantissa&((1u<<Shift)-1u);
		const U32 Halfway = 1u<<(Shift-1u);
		if (Remainder>Halfway || (Remainder==Halfway && (Half&1u))) ++Half;
		return Sign|Half;
	}
	U32 Half = (static_cast<U32>(HalfExponent)<<10)|(Mantissa>>13);
	const U32 Remainder = Mantissa&0x1fffu;
	if (Remainder>0x1000u || (Remainder==0x1000u && (Half&1u))) ++Half;
	return Sign|Half;
}

inline U32 PackHalf2x16(FVec2 Value) noexcept
{
	return HalfBits(Value.X)|(HalfBits(Value.Y)<<16);
}

struct FViewWork
{
	U32 SceneLo{}, SceneHi{}, GeometryLo{}, GeometryHi{}, TextureLo{}, TextureHi{};
	U32 Count{}, Capacity{}, View{}, PackedJitterNdc{};
	FVec3 Eye, Right, Up, Forward;
	float NearZ{}, FarZ{}, ScaleX{}, ScaleY{}, PixelScale{}, PixelError{};
	U32 InstanceLimit{}, PartLimit{}, DemandLimit{}, Phase{};
};

static_assert(KViewScratchBinding==KStorageBufferBindingBase+7 && KViewFeedbackBinding==KStorageBufferBindingBase+2);
static_assert(sizeof(FViewWork)==KViewWorkBlockBytes && KViewWorkBlockBytes<=128 &&
	KViewWorkOffset_SceneLo==offsetof(FViewWork,SceneLo) &&
	KViewWorkOffset_SceneHi==offsetof(FViewWork,SceneHi) &&
	KViewWorkOffset_GeometryLo==offsetof(FViewWork,GeometryLo) &&
	KViewWorkOffset_GeometryHi==offsetof(FViewWork,GeometryHi) &&
	KViewWorkOffset_TextureLo==offsetof(FViewWork,TextureLo) &&
	KViewWorkOffset_TextureHi==offsetof(FViewWork,TextureHi) &&
	KViewWorkOffset_Count==offsetof(FViewWork,Count) &&
	KViewWorkOffset_Capacity==offsetof(FViewWork,Capacity) &&
	KViewWorkOffset_View==offsetof(FViewWork,View) &&
	KViewWorkOffset_PackedJitterNdc==offsetof(FViewWork,PackedJitterNdc) &&
	KViewWorkOffset_EyeX==offsetof(FViewWork,Eye)+offsetof(FVec3,X) &&
	KViewWorkOffset_EyeY==offsetof(FViewWork,Eye)+offsetof(FVec3,Y) &&
	KViewWorkOffset_EyeZ==offsetof(FViewWork,Eye)+offsetof(FVec3,Z) &&
	KViewWorkOffset_RightX==offsetof(FViewWork,Right)+offsetof(FVec3,X) &&
	KViewWorkOffset_RightY==offsetof(FViewWork,Right)+offsetof(FVec3,Y) &&
	KViewWorkOffset_RightZ==offsetof(FViewWork,Right)+offsetof(FVec3,Z) &&
	KViewWorkOffset_UpX==offsetof(FViewWork,Up)+offsetof(FVec3,X) &&
	KViewWorkOffset_UpY==offsetof(FViewWork,Up)+offsetof(FVec3,Y) &&
	KViewWorkOffset_UpZ==offsetof(FViewWork,Up)+offsetof(FVec3,Z) &&
	KViewWorkOffset_ForwardX==offsetof(FViewWork,Forward)+offsetof(FVec3,X) &&
	KViewWorkOffset_ForwardY==offsetof(FViewWork,Forward)+offsetof(FVec3,Y) &&
	KViewWorkOffset_ForwardZ==offsetof(FViewWork,Forward)+offsetof(FVec3,Z) &&
	KViewWorkOffset_NearZ==offsetof(FViewWork,NearZ) &&
	KViewWorkOffset_FarZ==offsetof(FViewWork,FarZ) &&
	KViewWorkOffset_ScaleX==offsetof(FViewWork,ScaleX) &&
	KViewWorkOffset_ScaleY==offsetof(FViewWork,ScaleY) &&
	KViewWorkOffset_PixelScale==offsetof(FViewWork,PixelScale) &&
	KViewWorkOffset_PixelError==offsetof(FViewWork,PixelError) &&
	KViewWorkOffset_InstanceLimit==offsetof(FViewWork,InstanceLimit) &&
	KViewWorkOffset_PartLimit==offsetof(FViewWork,PartLimit) &&
	KViewWorkOffset_DemandLimit==offsetof(FViewWork,DemandLimit) &&
	KViewWorkOffset_Phase==offsetof(FViewWork,Phase));

struct FViewCapture
{
	U64 Offset{}, TreeOffset{}, PartOffset{};
};

struct FViewCulling
{
	FViewBudget Budget;
	FRHIComputePipelineHandle Instance, Tree, Casters, Part, Args;

	bool Active() const { return Budget.Instances!=0; }

	bool Initialize(const FComputePrograms& Programs,FViewBudget Limits)
	{
		Budget = Limits;
		return Programs("GpuScene.ViewInstance",8,false,Instance) &&
			Programs("GpuScene.ViewArgs",3,false,Args) &&
			Programs("GpuScene.ViewTree",8,false,Tree) &&
			(!Budget.ShadowCasters || Budget.VirtualShadowMap || Programs("GpuScene.ViewCasters",8,false,Casters)) &&
			Programs("GpuScene.ViewPart",8,false,Part);
	}

	bool Dispatch(IRDGBuilder& G,const FSceneFrame& Scene,const GeometryGpu::FGeometryFrame& Geo,
		const FWork& Base,const FView& Camera,FVertexFrame& F) const
	{
		FMat4 R, P;
		if (!Camera.Matrices(R,P)) return false;
		// View space faces -Z. The frustum is symmetric in Y. Culling uses
		// positive projection magnitudes and positive camera-forward depth.
		// The view block carries only the jitter NDC as half2x16; the depth
		// path keeps the snorm16 pixel pair. The half rounding error is
		// bounded by vcBox's explicit jitter representation margin.
		const FVec2 Jitter = UnpackJitterPixels(PackJitterPixels(Camera.JitterPixels));
		const FVec2 JitterNdc{2.0f*Jitter.X/float(Camera.Width),2.0f*Jitter.Y/float(Camera.Height)};
		FViewWork Work{};
		Work.SceneLo = Base.SceneLo; Work.SceneHi = Base.SceneHi;
		Work.GeometryLo = Base.GeometryLo; Work.GeometryHi = Base.GeometryHi;
		Work.TextureLo = Base.TextureLo; Work.TextureHi = Base.TextureHi;
		Work.Count = Base.Count; Work.Capacity = Base.Capacity; Work.View = Base.View;
		Work.PackedJitterNdc = PackHalf2x16(JitterNdc);
		Work.Eye = Camera.Position;
		Work.Right = {R.At(0,0),R.At(1,0),R.At(2,0)};
		Work.Up = {R.At(0,1),R.At(1,1),R.At(2,1)};
		Work.Forward = {-R.At(0,2),-R.At(1,2),-R.At(2,2)};
		Work.NearZ = Camera.NearZ; Work.FarZ = Camera.FarZ;
		Work.ScaleX = P.At(0,0); Work.ScaleY = -P.At(1,1);
		Work.PixelScale = -P.At(1,1)*(0.5f*float(Camera.Height));
		Work.PixelError = Camera.PixelError;
		Work.InstanceLimit = Budget.Instances; Work.PartLimit = Budget.Parts; Work.DemandLimit = Budget.Demands;
		Work.Phase = Budget.VirtualShadowMap?6u:Budget.ShadowCasters?2u:0u;

		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const U64 Words = Budget.Words(Scene.HighWater);
		if (Words>KMaxWords) return false;
		F.Culling = G.CreateTransientBuffer({4*Words,Usage|EUsage::TransferDst,Memory,"View.Scratch"});
		F.TreeArguments = G.CreateTransientBuffer({KArgsBytes,Usage|EUsage::Indirect,Memory,"View.TreeArgs"});
		F.PartArguments = G.CreateTransientBuffer({KArgsBytes,Usage|EUsage::Indirect,Memory,"View.PartArgs"});
		if (!F.Culling.IsValid() || !F.TreeArguments.IsValid() || !F.PartArguments.IsValid()) return false;
		const auto Scratch = F.Culling;
		if (!G.AddPass("View.Reset",[Scratch](IRDGPassBuilder& B)->FRDGExecuteFn
			{
				B.WriteBuffer(Scratch,EState::TransferDst);
				return [Scratch](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Scratch),0,KViewHeaderWords*4,0);
				};
			}).IsValid()) return false;
		// The queue and workspace carry all status. Neither aliases either
		// indirect buffer. RDG establishes write-to-read and UAV dependencies.
		FKernel Stage{Instance,{Scene.Table,Geo.Directory,Geo.Table,Geo.Pool,Geo.Links,Geo.State,F.Tasks,Scratch},
			8,(1u<<6)|(1u<<7),{},{},(std::max)(1u,ViewBlockCount(Scene.HighWater))};
		FKernel Build{Args,{F.Tasks,F.TreeArguments,Scratch},3,7};
		if (!Stage.Add(G,"View.Instance",Work) || !Build.Add(G,"View.TreeArgs",Work)) return false;
		Stage.Pipeline = Tree;
		Stage.Indirect = F.TreeArguments;
		if (!Stage.Add(G,"View.Tree",Work)) return false;
		if (Budget.ShadowCasters && !Budget.VirtualShadowMap)
		{
			// The tree has published the complete slot map. Direct dispatch
			// includes sparse slots. PartArgs observes the same fault latch.
			Stage.Pipeline = Casters;
			Stage.Indirect = {};
			if (!Stage.Add(G,"View.Casters",Work)) return false;
		}
		Work.Phase |= 1u;
		Build.Buffers[1] = F.PartArguments;
		Stage.Pipeline = Part;
		Stage.Indirect = F.PartArguments;
		return Build.Add(G,"View.PartArgs",Work) && Stage.Add(G,"View.Part",Work);
	}

	U64 FeedbackBytes() const { return 4*(KViewHeaderWords+U64(Budget.Demands)*KViewDemandWords); }

	bool Capture(FPageTransferRing& Ring,IRDGBuilder& G,const FVertexFrame& F,FViewCapture& C) const
	{
		return Ring.Capture(F.Readback,G,{F.Culling},FeedbackBytes(),C.Offset) &&
			Ring.Capture(F.Readback,G,{F.TreeArguments},KArgsBytes,C.TreeOffset) &&
			Ring.Capture(F.Readback,G,{F.PartArguments},KArgsBytes,C.PartOffset);
	}

	bool Decode(const FPageTransferRing& Ring,const FVertexFrame& F,const FViewCapture& C,
		U32 HighWater,FVertexResult& Result,std::string& Error) const
	{
		auto& V = Result.Culling;
		auto& H = V.Header;
		const auto Load = [&](auto& Target,U64 At)
		{
			return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Target)),At);
		};
		if (!Load(H,C.Offset) || !Load(V.TreeArguments,C.TreeOffset) || !Load(V.PartArguments,C.PartOffset))
			return Fail(Error,"View status readback failed");
		if (H[27]!=KViewVersion || H[28]!=F.View || H[29]!=Budget.Instances || H[30]!=Budget.Parts ||
			H[31]!=Budget.Demands || !std::equal(V.TreeArguments.begin(),V.TreeArguments.end(),H.begin()+21) ||
			!std::equal(V.PartArguments.begin(),V.PartArguments.end(),H.begin()+24))
			return Fail(Error,"View queue or indirect arguments mismatch");
		// A failed producer or consumer invalidates this batch. Preserve its
		// counters and actual commands but never publish partial demands.
		if (Result.Fault || Result.Overflow) return true;
		if (H[0]!=Result.Visible || H[1]>H[0] || H[1]>Budget.Instances || H[2] ||
			H[3]>Budget.ScratchWords || H[4] || H[5]<H[1] || H[5]>H[3] || H[6]>H[5]*4 || H[7]>H[6] ||
			H[8]>Budget.Parts || H[8]>H[6] || H[9] || H[10]>Budget.Demands || H[11] ||
			H[12]>H[10] || H[13]>H[10] || H[14]>H[8] || H[15]>H[14]*128 || H[16]>H[15] ||
			H[15]-H[16]!=Result.Valid || H[17]>Result.Valid || H[18]>Result.Valid || H[19]>H[17] ||
			H[20]>H[1] || DispatchSize(H[1])!=V.TreeArguments || DispatchSize(H[8])!=V.PartArguments)
			return Fail(Error,"View traversal totals mismatch");

		FWords Words(H[10]*KViewDemandWords);
		if (!Words.empty() && !Load(Words,C.Offset+KViewHeaderWords*4)) return Fail(Error,"View feedback read failed");
		V.Demands.reserve(H[10]);
		U32 Expanded{}, Direct{};
		for (U32 N=0; N<H[10]; ++N)
		{
			const auto* D = Words.data()+N*KViewDemandWords;
			if (D[0]>=HighWater || !Pair(D[1],D[2]) || !Pair(D[5],D[6]) || !D[8] ||
				!std::isfinite(Float(D[8])) || Float(D[8])<0 || D[9]>1 || D[10]>D[8] || !D[11])
				return Fail(Error,"Malformed view demand");
			V.Demands.push_back({D[0],Pair(D[1],D[2]),D[3],{D[4],D[7],D[8],Pair(D[5],D[6])},D[9],D[10],D[11]});
			Expanded += D[9];
			Direct += D[10]?1u:0u;
		}
		return (Expanded==H[12] && Direct==H[13]) || Fail(Error,"View demand totals mismatch");
	}
};
} // namespace Maho::GpuScene::Detail::Vertex
