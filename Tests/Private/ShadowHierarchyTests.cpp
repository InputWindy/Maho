/// Trace the original GPAG sheet through the view-local caster hierarchy.
/// Only the receiver is visible to the camera. Every asserted ray is real.
#include "DirectLightingDevice.h"

namespace
{
using namespace Maho::Test::DirectDevice;

bool Start(FDevice& F,Test::FCaseContext& Context,U32 Slots,bool Textured=false)
{
	auto C = Catalog(Textured);
	C.Instances.clear();
	for (U32 I=0; I<Slots; ++I) C.Instances.push_back({Session,I+1});
	auto L = Lamp(0);
	L.CastShadow = true;
	F.Sources = {L};
	F.ShadowCasters = true;
	return F.Enable(Context,4,Sheet(),Textured,Slots,&C);
}

FChange Receiver()
{
	auto Surface = Plane(0,Opaque,2);
	Surface.CastShadow = false;
	return Surface;
}

FChange SheetBehindEye(U32 Id,EBindingType Type=Opaque)
{
	auto Row = Plane(Id,Type,1);
	Row.Position.Z = 3;
	Row.Scale = {2,2,1};
	return Row;
}

U64 Probes(const FDirectResult& D) { return D.ShadowHeader[24]+(U64(D.ShadowHeader[25])<<32); }
U64 Visits(const FDirectResult& D) { return D.ShadowHeader[26]+(U64(D.ShadowHeader[27])<<32); }

bool Trace(const FDevice& F,U32 Slots,U32 Casters,U32 Blocked)
{
	const auto& D = F.Value;
	const auto& H = D.ShadowHeader;
	const U32 N = D.Width*D.Height;
	const U64 Blocks = (U64(Slots)+63)/64;
	return F.Frame.Scene.HighWater==Slots && F.Result.Valid==1 && F.Pixels.Faces==2 &&
		D.Live==1 && D.HighWater==1 && D.Covered==N && D.Contributions==N &&
		!H[15] && H[16]==N && H[17]==Blocked && H[22]==Casters && H[23]==N &&
		D.ShadowReport[24]==N-Blocked && Probes(D)>=N && Probes(D)<=N*Blocks*85 &&
		Visits(D)>=Blocked && Visits(D)<=U64(N)*Casters && Visits(D)<=Probes(D) &&
		!H[28] && !H[29] && !H[30] && !H[31];
}

bool MaskAt(const FDirectResult& D,U32 Pixel,bool Blocked)
{
	const U32 W = ShadowMaskWords(1), FactorWords = ShadowFactorWords(1);
	const U32 Stride = KShadowPixelWords+W+FactorWords;
	const auto Base = ShadowWords(0,1,true)+U64(Stride)*Pixel;
	return Base+Stride<=D.Shadow.size() && D.Shadow[Base+KShadowPixelWords]==1 &&
		((D.Shadow[Base+KShadowPixelWords+W]&0xffffu)==(Blocked?65535u:0u)) &&
		D.Pixels[4*Pixel] && D.ShadowPixels[4*Pixel]==(Blocked?0u:D.Pixels[4*Pixel]);
}

void Capacity(Test::FCaseContext& Context)
{
	constexpr FViewBudget Plain{1,1,0,1,false}, With{1,1,0,1,true};
	MAHO_TEST_CHECK(Context,KVertexViewPlan.Passes==12 && KViewBlockSlots==64 &&
		KViewBlockNodes==85 && KViewNodeWords==8 && KViewBlockWords==680);
	for (const U32 N : {0u,1u,31u,32u,63u,64u,65u,127u,128u,129u,UINT32_MAX})
	{
		const U64 Blocks = (U64(N)+63)/64;
		MAHO_TEST_CHECK(Context,ViewBlockCount(N)==Blocks && Plain.Words(N)==39 &&
			With.Words(N)==40+U64(N)+680*Blocks);
	}
	// Exercise the actual graph admission check: one word too many at
	// H=1 even though the fixed workspace at H=0 is representable.
	constexpr U32 WordLimit = (128u<<20)/4;
	FViewBudget Edge = With;
	Edge.ScratchWords += WordLimit-static_cast<U32>(With.Words(1));
	MAHO_TEST_CHECK(Context,Edge.Words(1)==WordLimit && Edge.Words(0)<WordLimit);
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Start(F,Context,1),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Factory->Close());
	++Edge.ScratchWords;
	MAHO_TEST_REQUIRE_MSG(Context,F.Factory->InitializeView(1,true,Edge,F.Error),F.Error);
	const FBatch InitialRows{Session,true,{Receiver()}};
	MAHO_TEST_CHECK(Context,!F.Submit(InitialRows,Eye) && !F.Recorded && !F.Installed && !F.Error.empty());
	MAHO_TEST_REQUIRE(Context,F.Factory->Close());
	Edge.ScratchWords = WordLimit;
	MAHO_TEST_CHECK(Context,!F.Factory->InitializeView(1,true,Edge,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Factory->InitializeView(1,true,With,F.Error),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(InitialRows),F.Error);
	MAHO_TEST_CHECK(Context,Trace(F,1,0,0) && !Visits(F.Value) && F.Value.SceneSnapshot==1);
	F.Close(Context);
}

void Sparse(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Start(F,Context,129),F.Error);
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,!F.Frame.Scene.HighWater && !D.Covered && !D.ShadowHeader[16] &&
		!D.ShadowHeader[22] && !Probes(D) && !Visits(D));
	// The sheets occupy only the right side of the world. All parallel
	// rays miss every root, including roots of partial blocks.
	FBatch Added{Session,false,{Receiver()}};
	U32 First = 1;
	for (const U32 End : {64u,65u,128u,129u})
	{
		for (U32 I=First; I<End; ++I)
		{
			auto C = SheetBehindEye(I);
			C.Position.X = 16;
			Added.Changes.push_back(C);
		}
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(Added),F.Error);
		MAHO_TEST_CHECK(Context,Trace(F,End,End-1,0) && !Visits(D) &&
			Probes(D)==Area*((End+63)/64) && D.Pixels==D.ShadowPixels);
		Added.Changes.clear();
		First = End;
	}
	// Interleave both sides. The first two roots must now intersect
	// every ray. Spatial ordering lets whole subtrees miss even though
	// each run of four consecutive original slots straddles the ray.
	for (U32 I=1; I<128; I+=2)
	{
		auto C = SheetBehindEye(I);
		C.Position.X = -16;
		Added.Changes.push_back(C);
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Added),F.Error);
	MAHO_TEST_CHECK(Context,Trace(F,129,128,0) && !Visits(D) &&
		Probes(D)>3*Area && Probes(D)<(2*85+1)*Area && D.Pixels==D.ShadowPixels);
	// Empty middle block. Both classes of non-caster would block the
	// entire receiver if mistaken for an eligible leaf.
	FBatch Holes{Session,false,{}};
	for (U32 I=1; I<128; ++I)
	{
		auto C = SheetBehindEye(I);
		if (I==31) C.CastShadow = false;
		else if (I==32) C.Visible = false;
		else C.Removed = true;
		Holes.Changes.push_back(C);
	}
	Holes.Changes.push_back(SheetBehindEye(128));
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Holes),F.Error);
	MAHO_TEST_CHECK(Context,Trace(F,129,1,Area) && Visits(D)==Area && F.Frame.Scene.Live==4);
	for (U32 I=0; I<Area; ++I) MAHO_TEST_CHECK(Context,MaskAt(D,I,true));
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{}},Eye,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,Trace(F,129,1,Area) && Visits(D)==Area && !F.Frame.Scene.InstanceBytes &&
		F.Work.Direct.ReadbackBytes==384 && D.Shadow.empty() && D.ShadowPixels.empty());
	F.Close(Context);
}

void Overlap(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Start(F,Context,129),F.Error);
	const auto& D = F.Value;
	// Duplicate Morton codes must not collapse different identities.
	// A translucent sheet passes all rays without accepting any hit.
	FBatch All{Session,true,{Receiver()}};
	for (U32 I=1; I<=128; ++I) All.Changes.push_back(SheetBehindEye(I,Translucent));
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(All),F.Error);
	MAHO_TEST_CHECK(Context,Trace(F,129,128,0) && Visits(D)==128*Area && D.Pixels==D.ShadowPixels);
	for (const U32 Slot : {128u,64u,63u,32u,31u,1u})
	{
		// Keep all higher slots opaque. Early exit must still occur
		// exactly at the lowest opaque slot.
		MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{SheetBehindEye(Slot)}}),F.Error);
		MAHO_TEST_CHECK(Context,Trace(F,129,128,Area) && Visits(D)==Area*Slot);
	}
	F.Close(Context);
}

void Order(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Start(F,Context,129,true),F.Error);
	F.Sources[0].Direction = {-3,0,-1};
	const auto& D = F.Value;
	const auto& H = D.ShadowHeader;
	// The higher-numbered opaque sheet is closer to the receiver and
	// sorts before the mask in both X and Z. Only slot order is valid.
	for (const U32 Slot : {31u,63u,127u})
		for (const float Sign : {1.f,-1.f})
		{
			FBatch Rows{Session,true,{Receiver()}};
			for (U32 I=1; I<=128; ++I)
			{
				auto C = Plane(I,Leaf,.5f);
				C.Position.X = 4.625f;
				C.Scale = {Sign*2.5f,2.5f,1};
				if (I==Slot+1)
				{
					C.BindingSet = Opaque;
					C.Position = {3.75f,0,1.25f};
					C.Scale = {2.25f,2.25f,1};
				}
				else C.Visible = I==Slot || I==128;
				Rows.Changes.push_back(C);
			}
			MAHO_TEST_REQUIRE_MSG(Context,F.Run(Rows),F.Error);
			MAHO_TEST_REQUIRE(Context,Trace(F,129,Slot==127?2u:3u,Area) && H[18]==Area &&
				H[19]==(Sign>0?9u:8u)*17 && H[20]==Area && H[21]==Area && Visits(D)==Area+H[19]);
			MAHO_TEST_CHECK(Context,!F.Result.TextureSamples && !F.Pixels.TextureRequests && !F.Surface.TextureRequests &&
				F.Feedback.Feedback.size()==1 && F.Feedback.Feedback[0].Requests==Area &&
				F.Feedback.Feedback[0].Hits==Area && !F.Feedback.Feedback[0].Misses);
			std::array<bool,Area> Seen{};
			for (U32 I=0; I<Area; ++I)
			{
				const auto* W = D.Shadow.data()+KShadowHeaderWords+I*KShadowWitnessWords;
				const U32 Pixel = W[0];
				MAHO_TEST_REQUIRE(Context,Pixel<Area && !Seen[Pixel]);
				Seen[Pixel] = true;
				const double X = 4.*(int(Pixel%17)-8)/17;
				MAHO_TEST_CHECK(Context,W[2]==Slot && W[6]==Leaf && (W[7]&31)==29 &&
					bool(W[7]&32)==(Sign*(X-.125)>0) && bool(W[7]&64)==(Sign<0) && MaskAt(D,Pixel,true));
			}
		}
	F.Close(Context);
}

void Boundary(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Start(F,Context,2),F.Error);
	const auto& D = F.Value;
	// The parallel x slab includes its closed left edge. Move the world
	// far from the origin and mirror a zero-thickness sheet behind the eye.
	for (const float Origin : {0.f,-1048576.f,1048576.f})
		for (const float Radius : {1.f,-1.f})
			for (const float Offset : {1.f,1.25f})
			{
				auto V = Eye;
				V.Target.X = V.Position.X = Origin;
				auto Base = Receiver();
				Base.Position.X = Origin;
				auto C = SheetBehindEye(1);
				C.Scale.X = Radius;
				C.Position.X = Origin+Offset;
				MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Base,C}},V),F.Error);
				const U32 Expected = 17*(Offset==1?9u:7u);
				MAHO_TEST_REQUIRE(Context,Trace(F,2,1,Expected) && Visits(D)==Expected);
				for (U32 I=0; I<Area; ++I)
					MAHO_TEST_CHECK(Context,MaskAt(D,I,4.*(int(I%17)-8)/17>=Offset-1));
			}
	// An extreme but finite translation is outside the safe arithmetic
	// envelope. Keep the candidate so the original GPAG test decides.
	auto Far = SheetBehindEye(1);
	Far.Position.X = (std::numeric_limits<float>::max)()/2;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Receiver(),Far}}),F.Error);
	MAHO_TEST_CHECK(Context,Trace(F,2,1,0) && Visits(D)==Area && D.Pixels==D.ShadowPixels);
	F.Close(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Start(F,Context,65),F.Error);
	const auto& D = F.Value;
	FBatch Rows{Session,true,{Receiver()}};
	for (U32 I=1; I<=64; ++I)
	{
		auto C = SheetBehindEye(I);
		C.Visible = I==64;
		Rows.Changes.push_back(C);
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Rows,Eye),F.Error);
	const auto Old = F.Work;
	const auto Before = F.Frame;
	const auto Depth = F.Depth;
	const auto Ticket = F.Receipt;
	auto Last = Rows.Changes.back();
	Last.Removed = true;
	const FBatch Remove{Session,false,{Last}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Remove),F.Error);
	MAHO_TEST_CHECK(Context,Trace(F,65,0,0) && !Visits(D) && F.Frame.Scene.Retiring==1 &&
		D.SceneSnapshot==Before.Scene.Snapshot+1 && D.Pixels==D.ShadowPixels);
	const auto Released = F.Receipt.Epoch;
	MAHO_TEST_REQUIRE_MSG(Context,F.ReadAll(Before,Depth,Old,Ticket),F.Error);
	MAHO_TEST_CHECK(Context,Trace(F,65,1,Area) && Visits(D)==Area && D.SceneSnapshot==Before.Scene.Snapshot &&
		!F.Direct->Ready(Old.Direct));
	Last.Removed = false;
	++Last.EntityGeneration;
	Last.Position.X = 16;
	const FBatch Reuse{Session,false,{Last}};
	MAHO_TEST_CHECK(Context,!F.Submit(Reuse,Eye,EMode::Reject) && F.Recorded);
	const auto Rejected = F.Work.Direct;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Reuse),F.Error);
	MAHO_TEST_REQUIRE(Context,Trace(F,65,1,0) && !Visits(D) && D.SceneSnapshot==Rejected.SceneSnapshot &&
		!F.Direct->Ready(Rejected) && F.Frame.Scene.Reused==1 && F.Frame.Scene.Writes.size()==1);
	const auto& Write = F.Frame.Scene.Writes.front();
	MAHO_TEST_CHECK(Context,Write.Slot==64 && Write.Generation==2 && Write.LastUse==Released &&
		Write.RetiredAt>=Write.LastUse);
	Last.Position.X = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{Last}}),F.Error);
	MAHO_TEST_CHECK(Context,Trace(F,65,1,Area) && Visits(D)==Area && F.Frame.Scene.Writes.size()==1 &&
		F.Frame.Scene.Writes.front().Generation==2 && !F.Direct->Matches(Old.Direct,F.Receipt));
	F.Close(Context);
}
} // namespace

MAHO_TEST_CASE("ShadowHierarchy.Capacity",Capacity)
MAHO_TEST_CASE("ShadowHierarchy.Sparse",Sparse)
MAHO_TEST_CASE("ShadowHierarchy.Overlap",Overlap)
MAHO_TEST_CASE("ShadowHierarchy.Order",Order)
MAHO_TEST_CASE("ShadowHierarchy.Boundary",Boundary)
MAHO_TEST_CASE("ShadowHierarchy.Submission",Submission)
