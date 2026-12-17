/// Real GPAG traversal with a screen-filling receiver and a second sheet
/// outside the camera. The oracle intersects each lamp line in metres.
#include "DirectLightingDevice.h"

namespace
{
using namespace Maho::Test::DirectDevice;

constexpr U32 LightBase = 32+1024*32;

FLight Sun()
{
	auto L = Lamp(0);
	L.CastShadow = true;
	L.Direction = {-3,0,-1};
	L.Intensity = std::sqrt(10.f);
	L.Color = {1,0,0};
	return L;
}

FLight Bulb()
{
	auto L = Lamp(1,2);
	L.CastShadow = true;
	L.Position = {6,0,2};
	L.Radius = 10;
	L.Intensity = 20;
	L.Color = {0,0,1};
	return L;
}

FChange Caster(EBindingType Type=Opaque)
{
	auto C = Plane(1,Type,1);
	C.Scale = {.81f,2.4f,1};
	C.Position.X = 3.12f;
	return C;
}

FBatch Setup(const FChange& C=Caster()) { return {Session,true,{Plane(0,Opaque,2),C}}; }

double X(U32 I) { return 4.*(int(I%17)-8)/17; }
double Y(U32 I) { return 4.*(8-int(I/17))/17; }

bool Enable(FDevice& F,Test::FCaseContext& Context,bool Textured=false,U32 Limit=4,U32 Instances=2)
{
	F.ShadowCasters = true;
	auto C = Catalog(Textured);
	if (Instances>2) C.Instances.push_back({Session,3});
	return F.Enable(Context,Limit,Sheet(),Textured,Instances,&C);
}

bool Captured(const FDirectResult& D)
{
	const auto& H = D.ShadowHeader;
	const auto& R = D.ShadowReport;
	const U32 N = D.Width*D.Height;
	return !H[15] && !R[15] && H[23]==N && R[25]==D.Covered &&
		H[16]<=D.Contributions && H[17]<=H[16] && U64(H[17])+R[30]+(U64(R[31])<<32)==D.Contributions &&
		std::equal(D.Header.begin(),D.Header.begin()+15,H.begin()) &&
		std::equal(D.Header.begin(),D.Header.begin()+15,R.begin()) &&
		D.ShadowTerms.size()==8ull*N && D.ShadowPixels.size()==4ull*N &&
		D.Shadow.size()==LightBase+12ull*D.HighWater+
			(KShadowPixelWords+ShadowMaskWords(D.HighWater)+ShadowFactorWords(D.HighWater))*N &&
		std::equal(H.begin(),H.end(),D.Shadow.begin());
}

const U32* Receiver(const FDirectResult& D,U32 I)
{
	const U32 Stride=KShadowPixelWords+ShadowMaskWords(D.HighWater)+ShadowFactorWords(D.HighWater);
	return D.Shadow.data()+LightBase+12*D.HighWater+Stride*I;
}

U32 Occlusion(const FDirectResult& D,const U32* P,U32 Slot)
{
	const U32* Factors=P+KShadowPixelWords+ShadowMaskWords(D.HighWater);
	return (Factors[Slot/2]>>(16u*(Slot%2)))&0xffffu;
}

void Directional(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	F.Sources = {Sun(),Lamp(0,2)};
	F.Sources[1].CastShadow = true;
	F.Sources[1].Color = {0,2,0};
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	MAHO_TEST_REQUIRE(Context,Captured(D) && D.Covered==Area && D.ShadowHeader[16]==2*Area &&
		D.ShadowHeader[22]==2 && F.Result.Valid==1 && F.Pixels.Faces==2);
	U32 Blocked{};
	for (U32 I=0; I<Area; ++I)
	{
		// At z=1 the oblique ray has moved three metres in x. The
		// vertical lamp reaches neither the caster nor the starting plane.
		const bool Hit = std::abs(X(I)-.12)<.81;
		const auto* P = Receiver(D,I);
		const auto* Sum = D.ShadowPixels.data()+4*I;
		MAHO_TEST_CHECK(Context,Near(P[0],X(I)) && Near(P[1],Y(I)) && Near(P[2],-2) &&
			Near(P[3],4./17) && Near(P[7],-4./17) && P[KShadowPixelWords]==3 &&
			Occlusion(D,P,0)==(Hit?65535u:0u) && Occlusion(D,P,1)==0u &&
			Near(D.Pixels[4*I],1) && Near(D.Pixels[4*I+1],2) &&
			Near(Sum[0],Hit?0:1) && Near(Sum[1],2) && !Sum[2] &&
			D.ShadowTerms[8*I+7]==(Hit?1u:2u));
		Blocked += Hit;
	}
	MAHO_TEST_CHECK(Context,Blocked>0 && Blocked<Area && D.ShadowHeader[17]==Blocked && D.ShadowReport[24]==Area);
	F.Close(Context);
}

void Local(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,false,0),F.Error);
	F.Sources = {Sun(),Bulb()};
	const auto& D = F.Value;
	auto C = Caster();
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(C)),F.Error);
	MAHO_TEST_REQUIRE(Context,Captured(D) && D.Overflow && D.ShadowHeader[16]==2*Area);
	std::array<U32,4> Counts{};
	for (U32 I=0; I<Area; ++I)
	{
		// Local ray reaches z=1 halfway to the source. The two tests
		// deliberately differ even though both rays agree at the center.
		const bool A = std::abs(X(I)-.12)<.81;
		const bool B = std::abs(X(I)*.5-.12)<.81;
		const U32 Mask = U32(A)+2u*U32(B);
		++Counts[Mask];
		const double R2 = 4+Square(6-X(I))+Square(Y(I));
		const double E = 40*Square(1-Square(R2/100))/(R2*std::sqrt(R2));
		const auto* P = Receiver(D,I);
		MAHO_TEST_CHECK(Context,P[KShadowPixelWords]==3 &&
			Occlusion(D,P,0)==(A?65535u:0u) && Occlusion(D,P,1)==(B?65535u:0u) &&
			Near(D.Pixels[4*I+2],E) &&
			Near(D.ShadowPixels[4*I],A?0:1) && Near(D.ShadowPixels[4*I+2],B?0:E));
	}
	MAHO_TEST_CHECK(Context,Counts[0] && Counts[2] && Counts[3] &&
		D.ShadowHeader[17]==Counts[2]+2*Counts[3]);
	// At the source plane and beyond it, even an otherwise complete
	// occluder cannot block a local light. The sun has no such endpoint.
	for (float Z : {2.f,3.f})
	{
		C.Position = {3*Z,0,Z};
		C.Scale = {4,4,1};
		MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{C}}),F.Error);
		MAHO_TEST_REQUIRE(Context,Captured(D) && D.ShadowHeader[17]==Area);
		for (U32 I=0; I<Area; ++I)
			MAHO_TEST_CHECK(Context,Occlusion(D,Receiver(D,I),0)==65535u && !D.ShadowPixels[4*I] &&
				D.Pixels[4*I+2] && D.Pixels[4*I+2]==D.ShadowPixels[4*I+2]);
	}
	F.Close(Context);
}

void Movement(Test::FCaseContext& Context)
{
	FDevice F;
	F.Sequence = 28;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	F.Sources = {Sun()};
	const auto& D = F.Value;
	auto C = Caster();
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(C)),F.Error);
	MAHO_TEST_REQUIRE(Context,Captured(D) && TemporalProducts(F.Pixels) && F.Raster->Confirm(F.Depth,F.Receipt,true));
	const auto InitialVisibility = F.Pixels.Visibility, Direct = D.Pixels, Before = D.ShadowPixels;
	const auto Revision = D.Revision;
	for (U32 Step=0; Step<4; ++Step)
	{
		C.Position.X = Step==0?4.6f:3.12f;
		C.CastShadow = Step!=1;
		C.Visible = Step!=2;
		MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{C}}),F.Error);
		MAHO_TEST_REQUIRE(Context,Captured(D) && TemporalProducts(F.Pixels) && F.Raster->Confirm(F.Depth,F.Receipt,true));
		MAHO_TEST_CHECK(Context,D.Pixels==Direct && D.Revision==Revision && F.Pixels.Visibility==InitialVisibility &&
			D.ShadowHeader[22]==(C.CastShadow && C.Visible?2u:1u));
		if (!Step)
			MAHO_TEST_CHECK(Context,!Before[4*Center] && D.ShadowPixels[4*Center] &&
				Before[4*(Center+7)] && !D.ShadowPixels[4*(Center+7)]);
		else if (Step<3) MAHO_TEST_CHECK(Context,D.ShadowPixels==Direct && !D.ShadowHeader[17]);
		else MAHO_TEST_CHECK(Context,D.ShadowPixels==Before);
	}
	F.Sources[0].CastShadow = false;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_REQUIRE(Context,Captured(D) && F.Raster->Confirm(F.Depth,F.Receipt,true));
	MAHO_TEST_CHECK(Context,D.Revision>Revision && D.Pixels==Direct && D.ShadowPixels==Direct && !D.ShadowHeader[16]);
	F.Close(Context);
}

void Facing(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	F.Sources = {Sun()};
	const auto& D = F.Value;
	for (auto Type : {Opaque,TwoSided,Translucent,Equal,Below})
		for (float XSign : {1.f,-1.f})
			for (float ZSign : {1.f,-1.f})
			{
				auto C = Caster(Type);
				C.Scale.X *= XSign;
				C.Scale.Z *= ZSign;
				MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(C)),F.Error);
				MAHO_TEST_REQUIRE(Context,Captured(D));
				const bool Blocks = Type==TwoSided || ((Type==Opaque || Type==Equal) && ZSign>0);
				MAHO_TEST_CHECK(Context,(D.ShadowHeader[17]>0)==Blocks &&
					(Occlusion(D,Receiver(D,Center),0)!=0)==Blocks);
				if (ZSign>0 && (Type==Equal || Type==Below))
					MAHO_TEST_CHECK(Context,D.ShadowHeader[18]>0 &&
						D.ShadowHeader[19]==(Type==Below?D.ShadowHeader[18]:0u) && !D.ShadowHeader[21]);
			}
	F.Close(Context);
}

void Mask(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,true,4,3),F.Error);
	F.Sources = {Sun()};
	auto C = Caster(Leaf);
	C.Scale = {1,2,1};
	C.Position.X = 3.125f;
	const auto& D = F.Value;
	const auto& H = D.ShadowHeader;
	for (float Sign : {1.f,-1.f})
	{
		C.Scale.X = Sign;
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(C)),F.Error);
		MAHO_TEST_REQUIRE(Context,Captured(D) && H[18]>0 && H[18]<=Area && H[19]>0 && H[19]<H[18] &&
			H[18]==H[20] && H[18]==H[21] && H[17]==H[18]-H[19]);
		// A single 8x8 resident image. Texel columns 0..3 are transparent.
		// No camera-visible geometry samples it and the footprint is <1.
		MAHO_TEST_CHECK(Context,!F.Result.TextureSamples && !F.Pixels.TextureRequests && !F.Surface.TextureRequests &&
			F.Feedback.Feedback.size()==1 && F.Feedback.Feedback[0].Requests==H[21] &&
			F.Feedback.Feedback[0].Hits==H[21] && !F.Feedback.Feedback[0].Misses);
		std::array<bool,Area> Seen{};
		for (U32 J=0; J<H[18]; ++J)
		{
			const auto* W = D.Shadow.data()+32+J*32;
			const auto I = W[0];
			MAHO_TEST_REQUIRE(Context,I<Area && !Seen[I]);
			Seen[I] = true;
			const auto U = .5+.5*Sign*(X(I)-.125);
			const auto V = .5-.25*Y(I);
			const auto Alpha = std::clamp(8*U-3.5,0.,1.);
			// ApplyRayBias moves the z origin toward the source. At this
			// scale its floor dominates, translating U by 1.5*bias.
			const auto Offset = -Sign*1.5/25600;
			MAHO_TEST_CHECK(Context,W[1]==0 && W[3]==0 && W[4]<2 && W[6]==Leaf &&
				(W[7]&31)==29 && bool(W[7]&64)==(Sign<0) && bool(W[7]&32)==(Alpha>=.5) &&
				Near(W[8],U+Offset) && Near(W[9],V) && Near(W[10],Sign*2./17) && Near(W[11],0) &&
				Near(W[12],0) && Near(W[13],1./17) && Near(W[15],.5) && !W[16] &&
				W[17]==0 && W[18] && W[18]==W[19] && !W[20] && W[31]==1);
			const auto Filtered = std::clamp(8*(U+Offset)-3.5,0.,1.);
			MAHO_TEST_CHECK(Context,std::abs(std::bit_cast<float>(W[14])-Filtered)<4e-6);
		}
		for (U32 I=0; I<Area; ++I)
		{
			MAHO_TEST_CHECK(Context,Seen[I]==(std::abs(X(I)-.125)<1) &&
				Occlusion(D,Receiver(D,I),0)==(Seen[I] && Sign*(X(I)-.125)>0?65535u:0u));
		}
	}
	// After the transparent intersections a further opaque sheet blocks
	// the whole image. This is a different instance of the same GPAG.
	auto Back = Plane(2,Opaque,.5f);
	Back.Position.X = 4.5f;
	Back.Scale = {2.25f,2.25f,1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{Back}}),F.Error);
	MAHO_TEST_CHECK(Context,Captured(D) && H[17]==Area && H[19]>0 && H[22]==3 && !D.ShadowReport[24]);
	F.Close(Context);
}

void MaskWords(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,false,0),F.Error);
	// Reserve three words and more lamps than the single-pixel run.
	for (U32 I=0; I<65; ++I)
	{
		auto L = I==32?Bulb():Sun();
		L.Id = I+1;
		L.CastShadow = I!=31 && I!=63;
		if (I==64) L.Direction = {0,0,-1};
		F.Sources.push_back(L);
	}
	auto V = Eye;
	V.Width = V.Height = 1;
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(),V),F.Error);
	MAHO_TEST_REQUIRE(Context,Captured(D) && D.HighWater==65 && D.ShadowHeader[16]==63 &&
		D.ShadowHeader[17]==62 && D.ShadowTerms[7]==3);
	const auto* P = Receiver(D,0);
	const U32 W = ShadowMaskWords(D.HighWater), FactorWords = ShadowFactorWords(D.HighWater);
	const auto* Request = P+KShadowPixelWords;
	const auto* Factor = Request+W;
	MAHO_TEST_CHECK(Context,W==3 && FactorWords==33 &&
		Request[0]==0x7fffffffu && Request[1]==0x7fffffffu && Request[2]==1u &&
		std::all_of(Factor,Factor+15,[](U32 V){ return V==0xffffffffu; }) &&
		Factor[15]==0x0000ffffu &&
		std::all_of(Factor+16,Factor+31,[](U32 V){ return V==0xffffffffu; }) &&
		Factor[31]==0x0000ffffu && !Factor[32] &&
		Near(D.ShadowPixels[0],2+std::sqrt(10.)) && D.Pixels[2] && !D.ShadowPixels[2]);
	F.Sources.clear();
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{}},V),F.Error);
	MAHO_TEST_CHECK(Context,Captured(D) && !D.Live && !D.ShadowHeader[16] && !D.ShadowReport[24]);
	F.Close(Context);
}

void Reuse(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	MAHO_TEST_REQUIRE(Context,Captured(D) && !D.HighWater && !D.ShadowHeader[16]);
	F.Sources = {Sun()};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_REQUIRE(Context,Captured(D) && D.HighWater==1 && D.ShadowHeader[17] && D.Shadow[LightBase+4]==1);
	const auto Revision = D.Revision;
	F.Sources.clear();
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_REQUIRE(Context,Captured(D) && D.HighWater==1 && !D.Live && !D.ShadowHeader[16] &&
		std::all_of(D.Shadow.begin()+LightBase,D.Shadow.begin()+LightBase+12,[](U32 W){ return W==0; }));
	auto New = Lamp(0,(5ull<<32)+3);
	New.CastShadow = true;
	F.Sources = {New};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_REQUIRE(Context,Captured(D) && D.HighWater==1 && D.Live==1 && F.Work.Lights.Reused==1);
	const auto* L = D.Shadow.data()+LightBase;
	MAHO_TEST_CHECK(Context,L[2]==3 && L[3]==5 && L[4]==2 && !L[5] && L[6]==Revision+2 &&
		L[6]==D.Revision && D.ShadowHeader[16]==Area && !D.ShadowHeader[17] && D.ShadowPixels==D.Pixels);
	F.Close(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	F.Sources = {Sun()};
	const auto& D = F.Value;
	for (auto A : {EAlter::Depth,EAlter::Grid,EAlter::Surface,EAlter::Light,EAlter::Camera,EAlter::Differentials})
	{
		F.Alter = A;
		MAHO_TEST_CHECK(Context,!F.Submit(Setup(),Eye) && !F.Recorded);
	}
	F.Alter = EAlter::None;
	MAHO_TEST_CHECK(Context,!F.Submit(Setup(),Eye,EMode::Reject) && F.Recorded);
	const auto Rejected = F.Work.Direct;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Setup(),Eye),F.Error);
	const auto Old = F.Work;
	const auto First = F.Frame;
	const auto Ticket = F.Depth;
	const auto Receipt = F.Receipt;
	F.Sources[0].CastShadow = false;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!F.Direct->Ready(Rejected) && !F.Direct->Matches(Old.Direct,F.Receipt) &&
		Captured(D) && !D.ShadowHeader[16] && D.Revision==Old.Direct.Revision+1);
	auto Invalid = Old.Direct;
	Invalid.ShadowPixels = Invalid.Pixels;
	MAHO_TEST_CHECK(Context,!F.Direct->Ready(Invalid) && !F.Direct->Matches(Invalid,Receipt) &&
		!F.Direct->Consume(Invalid,F.Value,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.ReadAll(First,Ticket,Old,Receipt),F.Error);
	MAHO_TEST_CHECK(Context,Captured(D) && D.ShadowHeader[17] && D.Revision==Rejected.Revision &&
		!F.Direct->Ready(Old.Direct) && !F.Direct->Consume(Old.Direct,F.Value,F.Error));
	F.Sources = {Sun()};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(),Eye,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,F.Work.Direct.ReadbackBytes==384 && D.Shadow.empty() && D.ShadowPixels.empty() &&
		D.ShadowTerms.empty() && D.ShadowHeader[17] && D.ShadowReport[25]==Area);
	MAHO_TEST_REQUIRE(Context,F.Direct->Close());
	MAHO_TEST_CHECK(Context,!F.Direct->Initialize(4194304,true,F.Error,1));
	MAHO_TEST_REQUIRE_MSG(Context,F.Direct->Initialize(Area,true,F.Error,MaxLights),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,Captured(D) && D.ShadowHeader[16]==Area && D.ShadowHeader[17]);
	F.Close(Context);
}
} // namespace

MAHO_TEST_CASE("ShadowVisibility.Directional",Directional)
MAHO_TEST_CASE("ShadowVisibility.Local",Local)
MAHO_TEST_CASE("ShadowVisibility.Movement",Movement)
MAHO_TEST_CASE("ShadowVisibility.Facing",Facing)
MAHO_TEST_CASE("ShadowVisibility.Mask",Mask)
MAHO_TEST_CASE("ShadowVisibility.MaskWords",MaskWords)
MAHO_TEST_CASE("ShadowVisibility.Reuse",Reuse)
MAHO_TEST_CASE("ShadowVisibility.Submission",Submission)
