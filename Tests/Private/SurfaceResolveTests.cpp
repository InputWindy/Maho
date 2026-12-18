/// Resolve the actual winning VisBuffer record in the same graph, before
/// VT compaction. See docs/ue_distill/RenderWinnerSurface.md.
#include "DepthRasterDevice.h"

#include <GpuScene/ISurfaceResolve.h>

#include <algorithm>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::RasterSheet;
using namespace Maho::Test::DepthDevice;
using EMode = FFixture::EMode;

struct FSurfaceDevice final : FFixture
{
	std::unique_ptr<ISurfaceResolve> Resolver;
	FSurfaceFrame Work;
	FSurfaceResult Surface;
	U32 First{};
	bool AlterDepth{}, AlterCamera{}, CapturePixels{};

	bool Enable(U32 Limit=64,bool Capture=false)
	{
		Resolver = GetService<IGpuScene>()->CreateSurfaceResolve();
		if (!Resolver || !Resolver->Initialize(MaxPixels,true,Limit,Error,Capture)) return false;
		AfterDepth = [this](IRDGBuilder& G,std::size_t Slot,FView View,FDepthFrame Ticket,bool Inspect)
		{
			if (AlterDepth) ++Ticket.SceneSnapshot;
			if (AlterCamera) ++View.Width;
			return Resolver->Record(G,Slot,View,Ticket,Inspect,Work,Error,First,CapturePixels);
		};
		return true;
	}

	U64 Send(const FBatch& Batch,FView V=Camera,EMode Mode=EMode::Inspect)
	{
		ConsumerPlan = SurfacePlan(V.Width,V.Height,ShadowCasters,Mode!=EMode::Production);
		Work = {};
		return Submit(Batch,V,Mode);
	}

	bool Resolve(const FBatch& Batch,FView V=Camera,EMode Mode=EMode::Inspect)
	{
		if (!Send(Batch,V,Mode)) return false;
		const bool Upstream = Finish(Frame,Depth);
		const bool Valid = Resolver->Ready(Work) && Resolver->Matches(Work,Receipt) &&
			Resolver->Consume(Work,Surface,Error) && Upstream && Surface.SceneSnapshot==Pixels.SceneSnapshot &&
			Surface.GeometrySnapshot==Pixels.GeometrySnapshot && Surface.TextureSnapshot==Pixels.TextureSnapshot &&
			Surface.View==Pixels.View && Surface.Width==V.Width && Surface.Height==V.Height;
		if (Sequence && (!Raster->CanConfirm(Depth,Receipt) || !Raster->Confirm(Depth,Receipt,Valid))) return false;
		return Valid;
	}

	void Close(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context,Drain() && Resolver->Close());
		Resolver.reset();
		Stop(Context);
	}
};

float At(const U32* S,U32 Index) { return std::bit_cast<float>(S[Index]); }

// Recompute the consumed signature from the exported inputs. Task and
// physical slot allocation may change without changing this signature.
U32 Signature(const U32* S)
{
	U32 H = 2166136261u;
	const auto Mix = [&](U32 Word){ H = (H^Word)*16777619u; };
	for (U32 J=0; J<128; ++J)
		if (J!=1 && (J<4 || J>7) && (J<15 || J>17) && (J<25 || J>28)) Mix(S[J]);
	for (U32 I=0; I<8; ++I)
	{
		const auto* R = S+128+24*I;
		for (U32 J=0; J<=12; ++J) Mix(R[J]);
		for (U32 J=16; J<=18; ++J) Mix(R[J]);
	}
	return H;
}

bool Complete(const FSurfaceDevice& F)
{
	const auto& S = F.Surface;
	const auto& D = F.Pixels;
	const U32 Num = D.Width*D.Height;
	if (S.Version!=1 || S.Fault || S.Pixels.size()!=8ull*Num || S.Covered+S.Background!=Num ||
		D.Visibility.size()!=2ull*Num || S.Samples.size()!=320ull*S.SampleCount ||
		(S.SampleCount && S.FirstPixel+U64(S.SampleCount)>Num)) return false;
	U32 Seen{};
	for (U32 I=0; I<Num; ++I)
	{
		const auto* P = S.Pixels.data()+8*I;
		const auto Low = D.Visibility[2*I];
		if (bool(Low)!=bool(P[6]&1) || (Low && VisibilityFront(Low)!=bool(P[6]&2))) return false;
		if (!Low && !std::all_of(P,P+8,[](U32 V){ return !V; })) return false;
		Seen += P[6]&1u;
		if (I<S.FirstPixel || I-S.FirstPixel>=S.SampleCount) continue;
		const auto* R = S.Samples.data()+320*(I-S.FirstPixel);
		if (!Low)
		{
			if (!std::all_of(R,R+320,[](U32 V){ return !V; })) return false;
			continue;
		}
		const auto Task = D.RankToTask[VisibilityRank(Low)];
		if (R[0]!=(P[6]&127) || R[1]!=I || R[2]!=Low || R[3]!=D.Visibility[2*I+1] || R[4]!=Task ||
			!std::equal(R+5,R+21,F.Result.Tasks.data()+16*Task) || !std::equal(P,P+3,R+77) ||
			!std::equal(P+3,P+6,R+89) || P[7]!=Signature(R)) return false;
	}
	return Seen==S.Covered;
}

bool SameSurfaceStats(const FSurfaceResult& A,const FSurfaceResult& B)
{
	return A.Version==B.Version && A.View==B.View && A.Width==B.Width && A.Height==B.Height &&
		A.Covered==B.Covered && A.Background==B.Background && A.Masked==B.Masked &&
		A.BackFacing==B.BackFacing && A.Mirrored==B.Mirrored && A.WithUv==B.WithUv &&
		A.WithNormal==B.WithNormal && A.WithTangent==B.WithTangent &&
		A.TextureSamples==B.TextureSamples && A.TextureRequests==B.TextureRequests &&
		A.TextureMisses==B.TextureMisses && A.RoleSamples==B.RoleSamples;
}

bool SameSurfacePixels(const FSurfaceResult& A,const FSurfaceResult& B)
{
	if (A.Pixels.size()!=B.Pixels.size()) return false;
	const U64 Num = U64(A.Width)*A.Height;
	for (U64 I=0; I<Num; ++I)
		for (U32 J=0; J<7; ++J)
			if (A.Pixels[8*I+J]!=B.Pixels[8*I+J]) return false;
	return true;
}

bool SameFeedback(std::vector<TextureGpu::FFeedback> A,std::vector<TextureGpu::FFeedback> B)
{
	const auto Less = [](const TextureGpu::FFeedback& X,const TextureGpu::FFeedback& Y)
	{
		if (X.Resource!=Y.Resource) return X.Resource<Y.Resource;
		if (X.Page!=Y.Page) return X.Page<Y.Page;
		if (X.Generation!=Y.Generation) return X.Generation<Y.Generation;
		if (X.Slot!=Y.Slot) return X.Slot<Y.Slot;
		return X.SlotGeneration<Y.SlotGeneration;
	};
	const auto Same = [](const TextureGpu::FFeedback& X,const TextureGpu::FFeedback& Y)
	{
		return X.Resource==Y.Resource && X.Page==Y.Page && X.Slot==Y.Slot &&
			X.Generation==Y.Generation && X.SlotGeneration==Y.SlotGeneration &&
			X.Requests==Y.Requests && X.Misses==Y.Misses && X.Hits==Y.Hits;
	};
	std::sort(A.begin(),A.end(),Less);
	std::sort(B.begin(),B.end(),Less);
	return A.size()==B.size() && std::equal(A.begin(),A.end(),B.begin(),Same);
}

void CheckProductionParity(Test::FCaseContext& Context,FSurfaceDevice& F,const FBatch& Batch,FView V,bool Shadow)
{
	F.CapturePixels = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve(Batch,V),F.Error);
	const FSurfaceResult Reference = F.Surface;
	const auto ReferenceFeedback = F.Feedback.Feedback;
	MAHO_TEST_REQUIRE(Context,Complete(F) && Shadow==!Reference.Differentials.empty());
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,false,{}},V,EMode::Production),F.Error);
	const auto& S = F.Surface;
	MAHO_TEST_REQUIRE(Context,S.Pixels.size()==Reference.Pixels.size() &&
		S.Differentials.size()==Reference.Differentials.size());
	MAHO_TEST_CHECK(Context,S.Samples.empty());
	MAHO_TEST_CHECK(Context,SameSurfaceStats(S,Reference) && SameSurfacePixels(S,Reference) &&
		S.Differentials==Reference.Differentials && SameFeedback(F.Feedback.Feedback,ReferenceFeedback));
	bool ZeroSignature = true;
	for (U32 I=0; I<S.Width*S.Height; ++I) ZeroSignature &= S.Pixels[8*I+7]==0u;
	MAHO_TEST_CHECK(Context,ZeroSignature);
	F.CapturePixels = false;
}

void Winners(Test::FCaseContext& Context)
{
	auto C = Catalog(true);
	// The front sheet requests albedo. Only its holes expose the rear
	// emissive role. A full reference draw must not duplicate feedback.
	C.Materials[Opaque].Textures[3] = {0,0,Generation};
	FSurfaceDevice F;
	F.Sequence = 7;
	F.RasterType = ERasterType::Hybrid;
	F.ShadowCasters = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true,2,64,Quad(),&C) && F.Enable(64,true),F.Error);
	const auto& S = F.Surface;
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{Plane(0,Leaf,2),Plane(1,Opaque,4)}}),F.Error);
	MAHO_TEST_REQUIRE(Context,Complete(F) && TemporalProducts(F.Pixels) && S.Covered==64 && S.Masked==32 &&
		S.WithUv==64 && !S.WithNormal && !S.WithTangent && !S.BackFacing && !S.Mirrored &&
		S.TextureSamples==64 && S.RoleSamples[0]==32 && S.RoleSamples[3]==32 &&
		S.TextureRequests==64 && !S.TextureMisses && F.Result.TextureSamples==12 &&
		F.Pixels.TextureRequests==64 && F.Pixels.MaskRejected==32 && F.Feedback.Feedback.size()==1);
	const auto& V = F.Feedback.Feedback.front();
	MAHO_TEST_CHECK(Context,V.Requests==128 && V.Hits==128 && !V.Misses && V.Generation==Generation);
	for (U32 I=0; I<64; ++I)
	{
		const bool Front = I%8>=4;
		const auto* R = S.Samples.data()+320*I;
		const auto* T = R+128+(Front?0:3*24);
		MAHO_TEST_CHECK(Context,R[8]==U32(!Front) && R[21]==17 && R[22]==23 && R[23]==1+R[8] && !R[24] &&
			!R[29] && R[36]==7 && R[37]==(Front?Leaf:Opaque) && R[38]==33 && R[40]==R[37] &&
			R[3]+1==(Front?NearDepth:RearDepth) && S.Pixels[8*I+6]>>8==(Front?1u:8u) &&
			At(R,79)==(Front?-2.f:-4.f) && At(R,88)==At(R,79) &&
			!T[0] && !T[1] && T[2]==11 && T[3]==31 && !T[4] && T[5]==1 &&
			At(T,9)==float(Front) && T[10]==1 && T[11]==1 && !T[12] && !T[13] && T[14]==11 && T[15]==31);
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{Plane(0,Opaque,5)}}),F.Error);
	MAHO_TEST_CHECK(Context,Complete(F) && S.Covered==64 && Filled(F.Pixels.Depth,1) &&
		S.RoleSamples[3]==64 && !S.Samples[3] && At(S.Samples.data(),88)==-5.f);
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,Complete(F) && S.Background==64 && !S.TextureRequests && F.Feedback.Feedback.empty());
	CheckProductionParity(Context,F,{Session,true,{Plane(0,Leaf,2),Plane(1,Opaque,4)}},Camera,true);
	F.Close(Context);
}

void Attributes(Test::FCaseContext& Context)
{
	auto Mesh = Quad();
	auto& Section = Mesh.Leaves.Sections.front();
	Section.StreamMask = Section.SourceFlags = 7;
	using I = EStaticMeshAuxSlotInterpolationType;
	using T = EStaticMeshAuxSlotTransformType;
	Section.AuxSlots[0] = {3,I::NormalizedDirection,T::Direction};
	Section.AuxSlots[1] = {4,I::TangentVec4,T::Tangent4};
	Section.AuxSlots[2] = {1,I::Discrete,T::None};
	Section.AuxSlots[3] = {2,I::Linear,T::None};
	for (auto& V : Mesh.Clusters.front().Vertices)
	{
		V.Normal = {0,0,1};
		V.Tangent = {1,0,0,1};
		V.Aux[0] = {1,1,0,0};
		V.Aux[1] = {0,1,0,-1};
		V.Aux[2] = {float(100+V.PositionId),0,0,0};
		V.Aux[3] = {V.Uv0.X,V.Uv0.Y,0,0};
	}
	auto C = Catalog(false);
	C.Materials[TwoSided].TangentSlotAuthored = true;
	C.Materials[TwoSided].TangentSlot = 1;
	C.Materials[TwoSided].UvTiling = {2,-3};
	C.Materials[Opaque].TangentSlotAuthored = true;
	FSurfaceDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1,0,Mesh,&C) && F.Enable(),F.Error);
	const auto& S = F.Surface;
	auto A = Plane(0,TwoSided,2);
	A.Scale = {4,2,-1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{A}}),F.Error);
	MAHO_TEST_REQUIRE(Context,Complete(F) && S.BackFacing==64 && S.Mirrored==64 && S.WithTangent==64);
	for (U32 J=0; J<64; ++J)
	{
		const auto* R = S.Samples.data()+320*J;
		const float U = .25f+(float(J%8)+.5f)/16;
		const float V = (float(J/8)+.5f)/8;
		const auto D = R[35]>>24;
		MAHO_TEST_REQUIRE(Context,D<3);
		MAHO_TEST_CHECK(Context,(R[35]&0xffffff)==0x010200 && R[127]==0xf7010301 &&
			At(R,91)==-1 && At(R,93)==1 && At(R,95)==1 && At(R,96)==1 &&
			std::abs(At(R,99)-1/std::sqrt(5.f))<1.e-6f && std::abs(At(R,100)-2/std::sqrt(5.f))<1.e-6f &&
			At(R,104)==1 && At(R,106)==1 && At(R,107)==float(100+R[31+D]) &&
			At(R,111)==U && At(R,112)==V && At(R,115)==U && At(R,116)==V &&
			At(R,121)==2*U && At(R,122)==-3*V && At(R,123)==.125f && At(R,126)==-.375f);
	}
	A.BindingSet = Opaque;
	A.Scale = {-2,2,1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,false,{A}}),F.Error);
	MAHO_TEST_REQUIRE(Context,Complete(F) && !S.BackFacing && S.Mirrored==64 && S.WithTangent==64);
	MAHO_TEST_CHECK(Context,S.Samples[127]==0xf7010401 && At(S.Samples.data(),91)==1 &&
		std::abs(At(S.Samples.data(),92))==1 && std::abs(At(S.Samples.data(),95))==1);
	F.Close(Context);
}

void Perspective(Test::FCaseContext& Context)
{
	// Left at distance 2, right at 4. Define V as affine in world Y.
	// For screen fractions p,q, d=4/(2-p), U=p/(2-p), V=(2q-1)/(2-p).
	auto Mesh = Quad();
	auto& C = Mesh.Clusters[0];
	for (auto& V : C.Vertices)
	{
		auto& P = V.Position;
		const float D = P.X<0?2.f:4.f;
		P = {P.X*D,P.Y*D,2-D};
		V.Uv0.Y = -P.Y/4;
	}
	C.Bounds = GeometryBuilder::Detail::Measure(C);
	Mesh.Nodes[0].LodCenter = C.Bounds.Center;
	Mesh.Nodes[0].LodRadius = C.Bounds.Radius;
	auto Materials = Catalog(true);
	Materials.Materials[Opaque].Textures[0] = {0,0,Generation};
	FSurfaceDevice F;
	F.RasterType = ERasterType::Software;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true,1,0,Mesh,&Materials) && F.Enable(),F.Error);
	auto A = Plane(0,Opaque,2);
	A.Scale = {1,1,1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{A}}),F.Error);
	const auto& S = F.Surface;
	MAHO_TEST_REQUIRE(Context,Complete(F) && S.Covered==64 && S.TextureSamples==64 && S.TextureRequests>64 &&
		!S.Masked && !F.Pixels.TextureRequests && F.Result.TextureSamples==6);
	U32 Count{};
	for (U32 I=0; I<64; ++I)
	{
		const auto* R = S.Samples.data()+I*320;
		const double P = (I%8+.5)/8, Q = (I/8+.5)/8, H = 2-P;
		MAHO_TEST_CHECK(Context,std::abs(At(R,121)-P/H)<2.e-7 && std::abs(At(R,122)-(2*Q-1)/H)<2.e-7 &&
			std::abs(At(R,123)-2/(8*H*H))<2.e-7 && std::abs(At(R,124)-(2*Q-1)/(8*H*H))<2.e-7 &&
			std::abs(At(R,125))<2.e-7 && std::abs(At(R,126)-2/(8*H))<2.e-7 &&
			std::abs(At(R,79)+4/H)<5.e-7 && std::abs(At(R,82)+4/(8*H*H))<2.e-7 &&
			std::abs(At(R,65)+At(R,66)+At(R,67)-1)<2.e-7 &&
			std::abs(At(R,68)+At(R,69)+At(R,70))<2.e-7 && std::abs(At(R,71)+At(R,72)+At(R,73))<2.e-7);
		const auto* T = R+128;
		const double L = (std::max)(0.,std::log2((std::max)(std::hypot(2.,2*Q-1)/(H*H),2/H)));
		MAHO_TEST_CHECK(Context,std::abs(At(T,4)-L)<1.e-6 && T[5]==2 &&
			T[10]==T[11] && T[16]==T[17] && T[18]==T[12]+1);
		Count += T[5];
	}
	MAHO_TEST_CHECK(Context,Count==S.TextureRequests);
	U32 Queries{};
	for (const auto& Row : F.Feedback.Feedback)
	{
		MAHO_TEST_CHECK(Context,Row.Requests==Row.Hits && !Row.Misses);
		Queries += Row.Requests;
	}
	MAHO_TEST_CHECK(Context,Queries==Count);
	F.Close(Context);
}

void Thin(Test::FCaseContext& Context)
{
	// Continuous top and bottom Y are 4.5 + [1.5,2.5]/1024. After
	// subpixel snapping the top-left rule owns row four. This pixel is
	// outside the continuous triangle, so a clamped V is observably wrong.
	FSurfaceDevice F;
	auto C = Catalog(true);
	C.Materials[Leaf].AlphaCutoff = 0; // every sampled mip participates
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true,1,64,Quad(),&C) && F.Enable(),F.Error);
	auto A = Plane(0,Leaf,2);
	A.Position.Y = -.25f-1.f/1024;
	A.Scale.Y = 1.f/4096;
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{A}}),F.Error);
	const auto& S = F.Surface;
	MAHO_TEST_REQUIRE(Context,Complete(F) && S.Covered==8 && S.Background==56 &&
		F.Pixels.Masked==8 && F.Pixels.Samples.size()==8*KDepthSampleWords && S.TextureSamples==8);
	for (U32 J=0; J<8; ++J)
	{
		const auto* M = F.Pixels.Samples.data()+J*KDepthSampleWords;
		MAHO_TEST_REQUIRE(Context,M[0]<8 && M[1]==4);
		MAHO_TEST_CHECK(Context,At(M,9)==-1.5f && At(M,13)==1024.f);
		MAHO_TEST_CHECK(Context,(M[4]&32) && At(M,16)==3);
		const auto* R = S.Samples.data()+320*(32+M[0]);
		MAHO_TEST_CHECK(Context,std::equal(M+8,M+14,R+121) && At(R,115)==(M[0]+.5f)/8 &&
			At(R,116)==-1.5f && At(R,120)==1024.f && At(R,78)==-.25f);
	}
	F.Close(Context);
}

void Batches(Test::FCaseContext& Context)
{
	FSurfaceDevice F;
	auto V = Camera;
	V.Width = V.Height = 257;
	F.MaxPixels = V.Width*V.Height;
	MAHO_TEST_CHECK(Context,SurfacePlan(256,256,false,true).Passes==4 &&
		SurfacePlan(V.Width,V.Height,false,true).Passes==6 &&
		SurfacePlan(256,256,false,false).Passes==5 && SurfacePlan(V.Width,V.Height,false,false).Passes==5);
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1) && F.Enable(13,true),F.Error);
	F.First = 65532;
	const auto& S = F.Surface;
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{Plane(0,Opaque,2)}},V),F.Error);
	MAHO_TEST_REQUIRE(Context,Complete(F) && S.Covered==F.MaxPixels && S.FirstPixel==F.First && S.SampleCount==13 &&
		S.Samples[4*320+1]==65536 && F.Work.ReadbackBytes==128+4*(F.MaxPixels*8+13*320));
	F.First = F.MaxPixels-2;
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{}},V),F.Error);
	MAHO_TEST_CHECK(Context,Complete(F) && S.Background==F.MaxPixels && S.SampleCount==2);
	F.First = UINT32_MAX;
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{Plane(0,Opaque,2)}},V),F.Error);
	MAHO_TEST_CHECK(Context,Complete(F) && S.Covered==F.MaxPixels && S.FirstPixel==UINT32_MAX && !S.SampleCount);
	F.First = 0;
	CheckProductionParity(Context,F,{Session,false,{}},V,false);
	MAHO_TEST_CHECK(Context,F.Surface.Covered==F.MaxPixels && !F.Surface.Background &&
		F.Work.ReadbackBytes==128ull+4ull*F.MaxPixels*KSurfacePixelWords);
	F.CapturePixels = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{}},V,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,!F.Surface.Covered);
	MAHO_TEST_CHECK(Context,F.Surface.Background==F.MaxPixels);
	MAHO_TEST_CHECK(Context,F.Surface.Pixels.size()==U64(F.MaxPixels)*KSurfacePixelWords &&
		std::all_of(F.Surface.Pixels.begin(),F.Surface.Pixels.end(),[](U32 W){ return W==0u; }));
	F.CapturePixels = false;
	F.Close(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FSurfaceDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1) && F.Enable(),F.Error);
	const FBatch Initial{Session,true,{Plane(0,Opaque,2)}}, Still{Session,false,{}};
	F.AlterDepth = true;
	MAHO_TEST_CHECK(Context,!F.Send(Initial) && !F.Recorded);
	F.AlterDepth = false;
	F.AlterCamera = true;
	MAHO_TEST_CHECK(Context,!F.Send(Initial) && !F.Recorded);
	F.AlterCamera = false;
	MAHO_TEST_CHECK(Context,!F.Send(Initial,Camera,EMode::Reject) && F.Recorded);
	const auto Rejected = F.Work;
	MAHO_TEST_REQUIRE_MSG(Context,F.Send(Initial)==1,F.Error);
	const auto Frame = F.Frame;
	const auto Ticket = F.Depth;
	const auto First = F.Work;
	const auto Receipt = F.Receipt;
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,false,{Plane(0,Opaque,4)}}),F.Error);
	const auto& S = F.Surface;
	MAHO_TEST_CHECK(Context,Complete(F) && S.SceneSnapshot==2 && At(S.Samples.data(),79)==-4 &&
		!F.Resolver->Ready(Rejected) && !F.Resolver->Matches(First,F.Receipt));
	auto Wrong = First;
	++Wrong.TextureSnapshot;
	MAHO_TEST_CHECK(Context,!F.Resolver->Ready(Wrong) && !F.Resolver->Consume(Wrong,F.Surface,F.Error));
	Wrong = First;
	Wrong.Pixels = First.Report;
	MAHO_TEST_CHECK(Context,!F.Resolver->Ready(Wrong) && !F.Resolver->Matches(Wrong,Receipt));
	MAHO_TEST_REQUIRE_MSG(Context,F.Finish(Frame,Ticket) && F.Resolver->Ready(First) &&
		F.Resolver->Matches(First,Receipt) && F.Resolver->Consume(First,F.Surface,F.Error),F.Error);
	MAHO_TEST_CHECK(Context,Complete(F) && S.SceneSnapshot==1 && At(S.Samples.data(),79)==-2 &&
		!F.Resolver->Ready(First));
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve(Still,Camera,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,F.Work.ReadbackBytes==128 && S.Covered==64 && S.Pixels.empty() && S.Samples.empty());
	MAHO_TEST_CHECK(Context,!F.Resolve({Session,false,{Plane(1,Opaque,2)}}) && F.Result.Overflow==1 &&
		F.Pixels.Fault && S.Fault && !F.Resolver->Ready(F.Work));
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,Complete(F) && !S.Covered && !S.Fault);
	MAHO_TEST_REQUIRE(Context,F.Resolver->Close());
	MAHO_TEST_CHECK(Context,!F.Resolver->Initialize(0,true,0,F.Error) &&
		!F.Resolver->Initialize(64,false,1,F.Error) && !F.Resolver->Initialize(UINT32_MAX,true,0,F.Error) &&
		!F.Resolver->Initialize(64,true,65537,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolver->Initialize(64,false,0,F.Error),F.Error);
	MAHO_TEST_CHECK(Context,!F.Send(Still) && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Resolve(Still,Camera,EMode::Production),F.Error);
	F.Close(Context);
}
} // namespace

MAHO_TEST_CASE("SurfaceResolve.Winners",Winners)
MAHO_TEST_CASE("SurfaceResolve.Attributes",Attributes)
MAHO_TEST_CASE("SurfaceResolve.Perspective",Perspective)
MAHO_TEST_CASE("SurfaceResolve.Thin",Thin)
MAHO_TEST_CASE("SurfaceResolve.Batches",Batches)
MAHO_TEST_CASE("SurfaceResolve.Submission",Submission)
