/// Device allocation, fixed-point coverage and indirect consumption.
/// See docs/ue_distill/{RenderHybridRaster,RenderSurfaceResolve}.md.
#include "DepthRasterDevice.h"

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::RasterSheet;
using namespace Maho::Test::DepthDevice;

constexpr auto Large = []{ auto V = Camera; V.Width = V.Height = 128; return V; }();

// Exact half-open screen rectangles for Large's 90-degree frustum.
FChange Rectangle(U32 Id,float Depth,float X,float Y,float W,float H)
{
	auto A = Plane(Id,Opaque,Depth);
	A.Scale = {W*Depth/128,H*Depth/128,1};
	A.Position.X = (X-64)*Depth/64;
	A.Position.Y = (64-Y)*Depth/64;
	return A;
}

void Measure(GH::FHierarchy& Mesh)
{
	auto& C = Mesh.Clusters.front();
	C.Bounds = GeometryBuilder::Detail::Measure(C);
	Mesh.Nodes[0].LodCenter = C.Bounds.Center;
	Mesh.Nodes[0].LodRadius = C.Bounds.Radius;
}

bool Commands(const FRasterBin& B,U32 Hardware,U32 Software)
{
	return B.Draw==std::array{3u,Hardware,0u,0u,0u} && B.Dispatch==std::array{(Software+63)/64,1u,1u} &&
		B.Header[0]==Hardware && B.Header[1]==Software && B.Header[6]==Software;
}

bool Switch(FFixture& F,ERasterType Type)
{
	F.RasterType = Type;
	return F.Raster->Close() && F.Raster->Initialize(F.MaxPixels,true,0,F.Error,0,Type,
		Type==ERasterType::Hardware?0u:1u);
}

void Partition(Test::FCaseContext& Context)
{
	// A single cluster with a common edge through the centres x=64.5.
	// 63 coincident broad faces and 65 narrow ones fill the shared list
	// *exactly*, split across a workgroup boundary at software face 64.
	auto Mesh = Quad();
	auto& C = Mesh.Clusters[0];
	C.Vertices[0].Position = {0,-1,0};
	C.Vertices[1].Position = {2.5f,0,0};
	C.Vertices[2].Position = {0,1,0};
	C.Vertices[3].Position = {-1,0,0};
	Mesh.Leaves.TriangleCount = Mesh.Leaves.Sections[0].TriangleCount = 128;
	const auto Broad = [](U32 I){ return I<126 && I%2==0; };
	for (U32 I=2; I<128; ++I)
	{
		auto T = C.Triangles[Broad(I)?0:1];
		T.SourceTriangle = I;
		C.Triangles.push_back(T);
	}
	Measure(Mesh);
	FFixture F;
	F.MaxPixels = Large.Width*Large.Height;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1,0,Mesh),F.Error);
	auto A = Rectangle(0,2,64.5f,64.5f,32,32);
	const auto& D = F.Pixels;
	for (const bool Mirror : {false,true})
	{
		A.Scale.X = Mirror?-0.5f:0.5f;
		std::vector<U32> Expected(F.MaxPixels), Winners(2*F.MaxPixels);
		U32 NarrowPixels{}, BroadPixels{};
		for (int Y=48; Y<=80; ++Y)
		{
			const int Half = 16-std::abs(Y-64);
			for (int X=0; X<128; ++X)
			{
				const int Delta = X-64;
				// The polygon owns the left edge, never the right edge.
				const bool Narrow = Mirror ? Delta>=0 && Delta<Half : Delta>=-Half && Delta<0;
				const bool Wide = Mirror ? Delta<0 && 2*Delta>=-5*Half : Delta>=0 && 2*Delta<5*Half;
				if (Narrow || Wide)
				{
					const U32 Pixel = 128*Y+X;
					Expected[Pixel] = NearDepth;
					// Within one rank, larger original face numbers win.
					// Broad faces are even up through 124, narrow end at 127.
					Winners[2*Pixel] = 256+2*(Wide?124u:127u)+1;
					Winners[2*Pixel+1] = NearDepth-1;
				}
				if (Narrow) ++NarrowPixels;
				if (Wide) ++BroadPixels;
			}
		}
		for (auto Type : {ERasterType::Hardware,ERasterType::Hybrid,ERasterType::Software})
		{
			if (F.RasterType!=Type) MAHO_TEST_REQUIRE_MSG(Context,Switch(F,Type),F.Error);
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,!F.Installed,{A}},Large),F.Error);
			MAHO_TEST_CHECK(Context,D.RasterType==Type && D.Clusters==1 && D.Faces==128 && D.Depth==Expected &&
				D.Visibility==Winners && D.Accepted==65*NarrowPixels+63*BroadPixels && D.Fragments==D.Accepted && CorrectPyramid(D));
			if (Type==ERasterType::Hardware) continue;
			const auto& B = D.Bins[0];
			const bool Mixed = Type==ERasterType::Hybrid;
			MAHO_TEST_REQUIRE(Context,Commands(B,Mixed?63:0,Mixed?65:128) && B.Header[5]==B.Header[0] &&
				B.Header[8]==(Mixed?65*NarrowPixels:D.Fragments) && B.Header[9]==B.Header[8] &&
				B.Hardware.size()==B.Header[0] && B.Software.size()==B.Header[1]);
			std::array<bool,128> Seen{};
			for (const auto* List : {&B.Hardware,&B.Software})
				for (const U32 Key : *List)
				{
					const U32 Face = RasterFace(Key);
					const bool Hard = Mixed && Broad(Face);
					MAHO_TEST_CHECK(Context,!Seen[Face] && !RasterTask(Key) && Hard==(List==&B.Hardware) &&
						RasterReason(Key)==(Hard?4u:0u));
					Seen[Face] = true;
				}
		}
	}
	F.Stop(Context);
}

void Boundaries(Test::FCaseContext& Context)
{
	FFixture F;
	F.MaxPixels = Large.Width*Large.Height;
	F.RasterType = ERasterType::Hybrid;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1,0),F.Error);
	const auto& D = F.Pixels;
	const auto& B = D.Bins[0];
	for (auto Type : {ERasterType::Hybrid,ERasterType::Software})
	{
		if (Type!=F.RasterType) MAHO_TEST_REQUIRE_MSG(Context,Switch(F,Type),F.Error);
		// Pairs straddle the workload policy and the integer domain respectively.
		for (const U32 Extent : {32u,33u,64u,65u})
		{
			const auto A = Rectangle(0,2,64,64,float(Extent),float(Extent));
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,!F.Installed,{A}},Large),F.Error);
			const U32 Reason = Extent>64?2u:(Extent>32 && Type==ERasterType::Hybrid?4u:0u);
			MAHO_TEST_CHECK(Context,Commands(B,Reason?2:0,Reason?0:2) && B.Header[1+Reason]==2 &&
				D.Fragments==Extent*Extent && D.Fragments==D.Accepted && CorrectPyramid(D));
		}
		// Half a subpixel risks opposite rounding on either side of a seam.
		auto A = Rectangle(0,2,64+1.f/512,64,32,32);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},Large),F.Error);
		MAHO_TEST_CHECK(Context,Commands(B,2,0) && B.Header[4]==2 && D.Accepted==1024);
		A = Rectangle(0,2,64,64.5f,32,2.f/256);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},Large),F.Error);
		MAHO_TEST_REQUIRE(Context,Commands(B,0,2) && !B.Header[7] && B.Header[8]==32 && D.Accepted==32);
		for (U32 X=48; X<80; ++X) MAHO_TEST_CHECK(Context,D.Depth[128*64+X]==NearDepth);
		A.Scale.Y /= 4;
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},Large),F.Error);
		MAHO_TEST_CHECK(Context,Commands(B,0,2) && B.Header[7]==2 && !D.Fragments && Filled(D.Depth,0));
		A = Plane(0,Opaque,2);
		A.Scale = {8,8,1};
		A.RotationEuler.Y = std::atan(2.f);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
		MAHO_TEST_CHECK(Context,Commands(B,2,0) && B.Header[2]==2 && D.Accepted==24 && CorrectPyramid(D));
		auto Tall = Camera;
		Tall.Width = 1;
		Tall.Height = 16;
		A = Plane(0,Opaque,5);
		A.Scale.X /= 16;
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},Tall),F.Error);
		MAHO_TEST_CHECK(Context,Commands(B,0,2) && B.Header[9]==16 && Filled(D.Depth,1) && Filled(D.Pyramid,0));
	}
	F.Stop(Context);
}
void Perspective(Test::FCaseContext& Context)
{
	// A tilted sheet with an exact 32 x 32 projection. Left corners are
	// at distance 2, right corners at 4. Reverse Z is affine in screen X,
	// whereas the original U is perspective corrected.
	auto Mesh = Quad();
	for (auto& Vertex : Mesh.Clusters[0].Vertices)
	{
		auto& P = Vertex.Position;
		const float Distance = P.X<0?2.f:4.f;
		P = {P.X*Distance/4,P.Y*Distance/4,2-Distance};
	}
	Measure(Mesh);
	FFixture F;
	F.RasterType = ERasterType::Hybrid;
	F.MaxPixels = Large.Width*Large.Height;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true,1,1024,Mesh),F.Error);
	auto A = Plane(0,Leaf,2);
	A.Scale = {1,1,1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A}},Large),F.Error);
	const auto& D = F.Pixels;
	const auto& B = D.Bins[0];
	MAHO_TEST_REQUIRE(Context,Commands(B,0,2) && B.Header[8]==1024 && B.Header[10]==1024 &&
		B.Header[9]==11*32 && B.Header[11]==21*32 && B.Header[14]==1024 && B.Header[15]==1024 &&
		D.Samples.size()==1024*KDepthSampleWords && D.Depth.size()==F.MaxPixels &&
		D.MaskDepth.size()==F.MaxPixels && CorrectPyramid(D));
	MAHO_TEST_CHECK(Context,F.Feedback.Feedback.size()==1 && F.Feedback.Feedback[0].Requests==1030 &&
		F.Feedback.Feedback[0].Hits==1030);
	std::array<bool,1024> Seen{};
	for (U32 I=0; I<1024; ++I)
	{
		const auto* S = D.Samples.data()+I*KDepthSampleWords;
		const auto X = S[0]-48, Y = S[1]-48;
		MAHO_TEST_REQUIRE(Context,X<32 && Y<32);
		const U32 Pixel = S[1]*Large.Width+S[0];
		const auto Value = [S](U32 K){ return std::bit_cast<float>(S[K]); };
		const double P = (X+0.5)/32, Q = (Y+0.5)/32, W = 2-P;
		const double U = P/W;
		// The left edge is half as tall in world units as the right.
		// Both use V=[0,1], so the rational V plane changes across
		// the diagonal. The lower-right face owns the shared samples.
		// Its screen weights at the two V=1 corners are 1-P and
		// P+Q-1. The upper-left face has just one such weight Q.
		// The relative reciprocal distances on left/right are 2:1.
		const bool Lower = P+Q>=1;
		const double V = (Lower?1-P+Q:2*Q)/W;
		const double Dvdx = (Lower?Q-1:2*Q)/(32*W*W);
		const double Dvdy = (Lower?1:2)/(32*W);
		const bool Pass = U>=0.5;
		MAHO_TEST_CHECK(Context,!Seen[32*Y+X] && !S[2] && S[3]==(Lower?0u:1u) && S[4]==(Pass?61u:29u) &&
			std::abs(Value(5)-(0.375-0.3125*P))<2.e-7 &&
			D.Depth[Pixel]==(Pass?S[5]+1:0) && D.MaskDepth[Pixel]==(Pass?0:S[5]+1));
		MAHO_TEST_CHECK_MSG(Context,std::abs(Value(8)-U)<2.e-7 && std::abs(Value(9)-V)<2.e-7 &&
			std::abs(Value(10)-2/(32*W*W))<2.e-7 && std::abs(Value(11)-Dvdx)<2.e-7 &&
			std::abs(Value(12))<2.e-7 && std::abs(Value(13)-Dvdy)<2.e-7,
			std::format("Sample ({},{}) got uv=({},{}) dx=({},{}) dy=({},{})",X,Y,
				Value(8),Value(9),Value(10),Value(11),Value(12),Value(13)));
		Seen[32*Y+X] = true;
	}
	F.Stop(Context);
}

void Coverage(Test::FCaseContext& Context)
{
	FFixture F;
	F.RasterType = ERasterType::Hybrid;
	F.MaxPixels = Large.Width*Large.Height;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	const auto& D = F.Pixels;
	const auto& B = D.Bins[0];
	// Horizontal shared edge through pixel centres. The upper sheet
	// ends at 64.5, which belongs to the lower, hardware-rasterized one.
	auto A = Rectangle(0,2,64.5f,56.5f,24,16);
	auto Rear = Rectangle(1,4,64.5f,88.5f,24,48);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A,Rear}},Large),F.Error);
	MAHO_TEST_REQUIRE(Context,Commands(B,2,2) && B.Header[8]==24*16 && D.Accepted==24*64 &&
		D.Depth.size()==F.MaxPixels && CorrectPyramid(D));
	for (U32 Y=48; Y<112; ++Y)
		for (U32 X=52; X<76; ++X)
			MAHO_TEST_CHECK(Context,D.Depth[Y*128+X]==(Y<64?NearDepth:RearDepth));
	// Both paths compete at all 64 pixels. Exercise the software
	// decisions with an opaque hardware sheet behind the foreground.
	A = Plane(0,Below,2);
	Rear = Plane(1,Opaque,4);
	Rear.Scale.X = 8;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,Rear}}),F.Error);
	MAHO_TEST_CHECK(Context,Commands(B,2,2) && B.Header[2]==2 && B.Header[10]==64 && B.Header[11]==64 &&
		Filled(D.Depth,RearDepth) && Filled(D.MaskDepth,NearDepth));
	A.BindingSet = Equal;
	A.Scale.X = -2;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,B.Header[9]==64 && !B.Header[11] && D.Accepted==128 && Filled(D.Depth,NearDepth));
	A.BindingSet = Translucent;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,B.Header[13]==64 && !B.Header[9] && Filled(D.Depth,RearDepth));
	A.Scale = {2,2,-1};
	A.BindingSet = Opaque;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,B.Header[12]==64 && Filled(D.BackDepth,NearDepth) && Filled(D.Depth,RearDepth));
	A.BindingSet = TwoSided;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,B.Header[9]==64 && !B.Header[12] && Filled(D.Depth,NearDepth));
	F.Stop(Context);
}

void Temporal(Test::FCaseContext& Context)
{
	FFixture F;
	F.RasterType = ERasterType::Hybrid;
	F.Sequence = Generation;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true),F.Error);
	const auto& D = F.Pixels;
	const auto& Main = D.Bins[0];
	const auto& Post = D.Bins[1];
	const auto& Control = D.Bins[2];
	auto A = Plane(0,Opaque,2), Rear = Plane(1,Leaf,4);
	A.Scale.X = 4;
	const FBatch Still{Session,false,{}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A,Rear}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && Commands(Main,2,2) && Commands(Post,0,0) &&
		Commands(Control,2,2) && Filled(D.Depth,NearDepth));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.Culled==1 && Commands(Main,2,0) &&
		Commands(Post,0,0) && Commands(Control,2,2) && Control.Header[15]==64 &&
		F.Feedback.Feedback.size()==1 && F.Feedback.Feedback[0].Requests==6);
	// The clipped sheet moves away. Only the post dispatch can write
	// pixels and add mip requests beyond the six vertex prefetches.
	A.Visible = false;
	Rear.Scale.X = -4;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,Rear}}),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.Deferred==1 && Commands(Main,0,0) &&
		Commands(Post,0,2) && Commands(Control,0,2) && Post.Header[15]==64 && Post.Header[11]==32 &&
		Filled(D.MainDepth,0) && D.Depth.size()==64 && F.Feedback.Feedback.size()==1 &&
		F.Feedback.Feedback[0].Requests==70);
	for (U32 I=0; I<64; ++I) MAHO_TEST_CHECK(Context,D.Depth[I]==(I%8<4?RearDepth:0));
	// Repeat with both passes on the same end of the packed list.
	A = Plane(0,Opaque,2);
	Rear = Plane(1,Opaque,4);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,Rear}}),F.Error);
	A.BindingSet = Leaf;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && Commands(Main,0,2) && Commands(Post,0,2) &&
		Commands(Control,0,4) && Main.Header[11]==32 && Post.Header[9]==64 && D.Depth.size()==64);
	for (U32 I=0; I<64; ++I) MAHO_TEST_CHECK(Context,D.Depth[I]==(I%8<4?RearDepth:NearDepth));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Camera,FFixture::EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,Commands(Main,0,4) && Commands(Post,0,0) && D.Depth.empty() &&
		Main.Software.empty() && !Control.Dispatch[1] && F.Depth.ReadbackBytes==188+2*96);
	F.Stop(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FFixture F;
	F.Sequence = 1;
	F.RasterType = ERasterType::Software;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1),F.Error);
	const FBatch Initial{Session,true,{Plane(0,Opaque,2)}};
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,Camera,FFixture::EMode::WrongArguments) && !F.Recorded);
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,Camera,FFixture::EMode::Reject) && F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Initial),F.Error);
	const auto Good = F.Receipt;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Plane(1,Opaque,4)}}),F.Error);
	auto Forged = F.Depth;
	Forged.RasterType = ERasterType::Hybrid;
	MAHO_TEST_REQUIRE(Context,F.Drain() && !F.Raster->Ready(Forged));
	const auto& D = F.Pixels;
	MAHO_TEST_REQUIRE(Context,!F.Finish(F.Frame,F.Depth) && F.Result.Overflow==1 && D.Fault==1 &&
		!D.Fragments && D.Depth.empty() && !F.Raster->CanConfirm(F.Depth,F.Receipt));
	for (const auto& B : D.Bins) MAHO_TEST_CHECK(Context,Commands(B,0,0));
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(F.Depth,F.Receipt,false));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && F.Depth.HistoryEpoch==Good.Epoch && Filled(D.Depth,0));
	for (const auto& B : D.Bins) MAHO_TEST_CHECK(Context,Commands(B,0,0));
	MAHO_TEST_REQUIRE(Context,F.Raster->Close());
	MAHO_TEST_CHECK(Context,!F.Raster->Initialize(64,true,0,F.Error,0,ERasterType::Hybrid) &&
		!F.Raster->Initialize(64,true,0,F.Error,0,static_cast<ERasterType>(3),1) &&
		!F.Raster->Initialize(64,true,0,F.Error,0,ERasterType::Software,1u<<18));
	F.Sequence = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Raster->Initialize(64,false,0,F.Error,0,F.RasterType,1),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Initial,Camera,FFixture::EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,Commands(D.Bins[0],0,2) && D.Accepted==64 && F.Depth.ReadbackBytes==148+96 &&
		D.Depth.empty() && D.Bins[0].Software.empty());
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("HybridRaster.Partition",Partition)
MAHO_TEST_CASE("HybridRaster.Boundaries",Boundaries)
MAHO_TEST_CASE("HybridRaster.Perspective",Perspective)
MAHO_TEST_CASE("HybridRaster.Coverage",Coverage)
MAHO_TEST_CASE("HybridRaster.Temporal",Temporal)
MAHO_TEST_CASE("HybridRaster.Submission",Submission)
