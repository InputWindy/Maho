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

std::array<U32,3> DispatchSize(U32 Clusters)
{
	// Mirrors VertexDispatch::DispatchSize: one group per software cluster,
	// expanded over 65,535-group axes. An empty list keeps Y at one.
	return {(std::min)(Clusters,65535u),(Clusters?1u+(Clusters-1u)/65535u:1u),1u};
}

bool Commands(const FRasterBin& B,U32 Hardware,U32 Software,U32 Clusters)
{
	return B.Draw==std::array{3u,Hardware,0u,0u,0u} && B.Dispatch==DispatchSize(Clusters) &&
		B.Header[0]==Hardware && B.Header[1]==Software && B.Header[16]==Clusters &&
		B.Header[6]==Software;
}

bool Switch(FFixture& F,ERasterType Type,U32 Capacity=1)
{
	F.RasterType = Type;
	return F.Raster->Close() && F.Raster->Initialize(F.MaxPixels,true,0,F.Error,0,Type,
		Type==ERasterType::Hardware?0u:Capacity);
}

void LargeCluster(Test::FCaseContext& Context)
{
	// One cluster spans 104 x 8 pixels, beyond the 64-pixel integer domain,
	// while every triangle edge projects below the 32-pixel policy. The
	// directory edge bound keeps the entire cluster on the compute path.
	auto Mesh = Quad();
	auto& C = Mesh.Clusters[0];
	C.Vertices.clear();
	C.Triangles.clear();
	auto& L = Mesh.Leaves;
	L.VertexCount = L.PositionCount = 8;
	L.TriangleCount = L.Sections[0].TriangleCount = 4;
	L.Sections[0].VertexCount = 8;
	U32 Source{};
	for (const float Center : {-1.5f,1.5f})
	{
		constexpr float Half = 0.125f;
		const FVec3 P[4]{{Center-Half,-Half,0},{Center+Half,-Half,0},
			{Center+Half,Half,0},{Center-Half,Half,0}};
		const U32 Base = static_cast<U32>(C.Vertices.size());
		for (U32 I=0; I<4; ++I)
		{
			auto& V = C.Vertices.emplace_back();
			V.SectionIndex = 0;
			V.SourceVertex = V.PositionId = Base+I;
			V.Position = P[I];
		}
		C.Triangles.push_back({0,Source++,{Base,Base+1,Base+2}});
		C.Triangles.push_back({0,Source++,{Base,Base+2,Base+3}});
	}
	C.Bounds = GeometryBuilder::Detail::Measure(C);
	Mesh.Nodes[0].LodCenter = C.Bounds.Center;
	Mesh.Nodes[0].LodRadius = C.Bounds.Radius;
	FFixture F;
	F.RasterType = ERasterType::Hybrid;
	F.MaxPixels = Large.Width*Large.Height;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1,0,Mesh),F.Error);
	auto A = Plane(0,Opaque,2);
	A.Scale = {1,1,1};
	for (auto Type : {ERasterType::Hybrid,ERasterType::Software})
	{
		if (F.RasterType!=Type) MAHO_TEST_REQUIRE_MSG(Context,Switch(F,Type),F.Error);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A}},Large),F.Error);
		const auto& D = F.Pixels;
		const auto& B = D.Bins[0];
		MAHO_TEST_REQUIRE(Context,Commands(B,0,4,1) && !B.Header[4] && B.Hardware.empty() &&
			B.Software.size()==1 && B.Software[0]==0 && D.Clusters==1 && D.Faces==4);
		MAHO_TEST_CHECK(Context,D.Fragments==128 && D.Accepted==128 && CorrectPyramid(D));
		for (U32 Y=0; Y<Large.Height; ++Y)
			for (U32 X=0; X<Large.Width; ++X)
			{
				const bool Covered = Y>=60 && Y<68 && ((X>=12 && X<20) || (X>=108 && X<116));
				MAHO_TEST_CHECK(Context,D.Depth[Y*Large.Width+X]==(Covered?NearDepth:0u));
			}
	}
	F.Stop(Context);
}

void TranslucentCluster(Test::FCaseContext& Context)
{
	// An all-translucent cluster fills the translucent header count and
	// writes neither a hardware face nor a compute cluster. No fragment
	// reaches the opaque/masked visibility raster.
	FFixture F;
	F.RasterType = ERasterType::Hybrid;
	F.MaxPixels = Large.Width*Large.Height;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1,0),F.Error);
	auto A = Plane(0,Translucent,2);
	for (auto Type : {ERasterType::Hybrid,ERasterType::Software})
	{
		if (F.RasterType!=Type) MAHO_TEST_REQUIRE_MSG(Context,Switch(F,Type),F.Error);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A}},Large),F.Error);
		const auto& D = F.Pixels;
		const auto& B = D.Bins[0];
		MAHO_TEST_CHECK(Context,Commands(B,0,0,0) && B.Hardware.empty() && B.Software.empty() &&
			B.Header[4]==2 && D.Clusters==1 && D.Faces==2 && D.Fragments==0 && D.Accepted==0 &&
			!D.Transparent && Filled(D.Depth,0) && CorrectPyramid(D));
	}
	F.Stop(Context);
}

void VertexCount(Test::FCaseContext& Context)
{
	// The main-view production path counts the sealed task faces instead
	// of expanding or sampling vertices. Inspection keeps the full
	// position and full passes, including vertex texture prefetch.
	FFixture F;
	F.RasterType = ERasterType::Hybrid;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true,1,0),F.Error);
	const FBatch Batch{Session,true,{Plane(0,Leaf,2)}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Batch,Camera,FFixture::EMode::Inspect),F.Error);
	U32 Faces{};
	for (U32 Task=0; Task<F.Result.Valid; ++Task)
		Faces += F.Result.Tasks[Task*KVertexTaskWords+14];
	MAHO_TEST_REQUIRE(Context,F.Result.Valid==1 && Faces==2 && F.Result.FullFaces==Faces &&
		F.Result.PositionFaces==Faces && F.Result.TextureSamples>0);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Batch,Camera,FFixture::EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,F.Result.Valid==1 && F.Result.PositionClusters==1 && F.Result.FullClusters==1 &&
		F.Result.PositionFaces==Faces && F.Result.FullFaces==Faces && !F.Result.TextureSamples &&
		!F.Result.MaskedCorners && !F.Result.RejectedCorners && F.Pixels.Faces==Faces);
	F.Stop(Context);
}

void PartitionClusters(Test::FCaseContext& Context)
{
	// Two clusters share one edge through the pixel centres x=64.5. The
	// left cluster spans 32 pixels and holds 65 narrow faces, so the
	// cluster policy keeps it on the compute path. The right cluster spans
	// 40 pixels and holds 63 broad faces, so Hybrid sends it to hardware.
	// Software keeps both clusters on the compute path, one workgroup each.
	auto Mesh = Quad();
	Mesh.Clusters.clear();
	Mesh.Nodes.clear();
	Mesh.Roots.clear();
	auto& L = Mesh.Leaves;
	L.ClusterCount = 2;
	L.TriangleCount = L.Sections[0].TriangleCount = 128;
	constexpr FVec3 P[4]{{0,-1,0},{2.5f,0,0},{0,1,0},{-1,0,0}};
	const auto Cluster = [&](std::initializer_list<U32> Source,U32 SourceBase,U32 Faces)
	{
		const U32 Id = static_cast<U32>(Mesh.Clusters.size());
		auto& C = Mesh.Clusters.emplace_back();
		for (const U32 SourceVertex : Source)
		{
			auto& V = C.Vertices.emplace_back();
			V.SectionIndex = 0;
			V.SourceVertex = V.PositionId = SourceVertex;
			V.Position = P[SourceVertex];
		}
		for (U32 Face=0; Face<Faces; ++Face)
			C.Triangles.push_back({0,SourceBase+Face,{0,1,2}});
		C.Bounds = GeometryBuilder::Detail::Measure(C);
		auto& Node = Mesh.Nodes.emplace_back();
		Node.LodCenter = C.Bounds.Center;
		Node.LodRadius = C.Bounds.Radius;
		Mesh.Roots.push_back(Id);
	};
	// The narrow triangle keeps the original {0,2,3} winding and the broad
	// triangle keeps {0,1,2}. Face indices number each cluster in order.
	Cluster({0,2,3},0,65);
	Cluster({0,1,2},65,63);
	FFixture F;
	F.MaxPixels = Large.Width*Large.Height;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,2,0,Mesh),F.Error);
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
					// The narrow cluster is rank zero with 65 faces; the
					// broad cluster is rank one with 63 faces. Larger
					// original face numbers win coincident depths.
					const U32 Rank = Wide?1u:0u, Face = Wide?62u:64u;
					Winners[2*Pixel] = (Rank+1u)*256u+2u*Face+1u;
					Winners[2*Pixel+1] = NearDepth-1;
				}
				if (Narrow) ++NarrowPixels;
				if (Wide) ++BroadPixels;
			}
		}
		for (auto Type : {ERasterType::Hardware,ERasterType::Hybrid,ERasterType::Software})
		{
			if (F.RasterType!=Type) MAHO_TEST_REQUIRE_MSG(Context,Switch(F,Type,2),F.Error);
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,!F.Installed,{A}},Large),F.Error);
			MAHO_TEST_CHECK(Context,D.RasterType==Type && D.Clusters==2 && D.Faces==128 &&
				D.Depth==Expected && D.Visibility==Winners &&
				D.Accepted==65*NarrowPixels+63*BroadPixels && D.Fragments==D.Accepted && CorrectPyramid(D));
			if (Type==ERasterType::Hardware) continue;
			const auto& B = D.Bins[0];
			const bool Mixed = Type==ERasterType::Hybrid;
			MAHO_TEST_REQUIRE(Context,Commands(B,Mixed?63:0,Mixed?65:128,Mixed?1:2) &&
				B.Header[5]==B.Header[0] && B.Header[4]==0 &&
				B.Header[8]==(Mixed?65*NarrowPixels:D.Fragments) && B.Header[9]==B.Header[8] &&
				B.Hardware.size()==B.Header[0] && B.Software.size()==B.Header[16]);
			if (Mixed)
			{
				// The narrow cluster is task zero and is the only compute
				// cluster. Every broad face is a hardware policy key.
				MAHO_TEST_CHECK(Context,B.Software.size()==1 && B.Software[0]==0);
				std::array<bool,128> Seen{};
				for (const U32 Key : B.Hardware)
				{
					const U32 Face = RasterFace(Key);
					MAHO_TEST_CHECK(Context,RasterTask(Key)==1 && RasterReason(Key)==4 &&
						Face<63 && !Seen[Face]);
					Seen[Face] = true;
				}
				MAHO_TEST_CHECK(Context,std::ranges::count(Seen,false)==128-63);
			}
			else
			{
				// Both clusters dispatch one 64-lane group each, in either
				// atomic allocation order.
				std::vector<U32> Tasks = B.Software;
				std::ranges::sort(Tasks);
				MAHO_TEST_CHECK(Context,B.Hardware.empty() && Tasks.size()==2 && Tasks[0]==0 && Tasks[1]==1);
			}
		}
	}
	F.Stop(Context);
}

void Partition(Test::FCaseContext& Context)
{
	PartitionClusters(Context);
	// The new mechanism case is not a separate CTest row (Tests/CMakeLists.txt
	// is outside this write set), so it is driven from this registered case.
	LargeCluster(Context);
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
			MAHO_TEST_CHECK(Context,Commands(B,Reason?2:0,Reason?0:2,Reason?0:1) && B.Header[1+Reason]==2 &&
				D.Fragments==Extent*Extent && D.Fragments==D.Accepted && CorrectPyramid(D));
		}
		// A half-subpixel shift no longer forces the face to hardware: the
		// rounded cluster span still fits the complete 32-pixel software
		// domain and all 1024 pixels are covered.
		auto A = Rectangle(0,2,64+1.f/512,64,32,32);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},Large),F.Error);
		MAHO_TEST_CHECK(Context,Commands(B,0,2,1) && !B.Header[4] && D.Accepted==1024);
		A = Rectangle(0,2,64,64.5f,32,2.f/256);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},Large),F.Error);
		MAHO_TEST_REQUIRE(Context,Commands(B,0,2,1) && !B.Header[7] && B.Header[8]==32 && D.Accepted==32);
		for (U32 X=48; X<80; ++X) MAHO_TEST_CHECK(Context,D.Depth[128*64+X]==NearDepth);
		A.Scale.Y /= 4;
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},Large),F.Error);
		MAHO_TEST_CHECK(Context,Commands(B,0,2,1) && B.Header[7]==2 && !D.Fragments && Filled(D.Depth,0));
		A = Plane(0,Opaque,2);
		A.Scale = {8,8,1};
		A.RotationEuler.Y = std::atan(2.f);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
		MAHO_TEST_CHECK(Context,Commands(B,2,0,0) && B.Header[2]==2 && D.Accepted==24 && CorrectPyramid(D));
		auto Tall = Camera;
		Tall.Width = 1;
		Tall.Height = 16;
		A = Plane(0,Opaque,5);
		A.Scale.X /= 16;
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},Tall),F.Error);
		MAHO_TEST_CHECK(Context,Commands(B,0,2,1) && B.Header[9]==16 && Filled(D.Depth,1) && Filled(D.Pyramid,0));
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
	// The perspective AABB is 64 pixels tall even though the sheet itself
	// projects to 32 x 32: the near corners are sampled across the full
	// depth range. The cluster therefore exceeds the Hybrid 32-pixel policy
	// and takes the hardware path, while the mask samples stay identical.
	MAHO_TEST_REQUIRE_MSG(Context,Commands(B,2,0,0) && B.Header[5]==2 && !B.Header[4] &&
		D.Masked==1024 && D.Accepted==11*32 && D.MaskRejected==21*32 &&
		D.Samples.size()==1024*KDepthSampleWords && D.Depth.size()==F.MaxPixels &&
		D.MaskDepth.size()==F.MaxPixels && CorrectPyramid(D),
		std::format("h0={} h1={} h4={} h5={} h6={} h7={} h8={} h9={} h10={} h11={} h14={} h15={} h16={} draw={} disp={},{},{}",
			B.Header[0],B.Header[1],B.Header[4],B.Header[5],B.Header[6],B.Header[7],B.Header[8],
			B.Header[9],B.Header[10],B.Header[11],B.Header[14],B.Header[15],B.Header[16],
			B.Draw[1],B.Dispatch[0],B.Dispatch[1],B.Dispatch[2]));
	MAHO_TEST_CHECK(Context,F.Feedback.Feedback.size()==1 && F.Feedback.Feedback[0].Requests==1024 &&
		F.Feedback.Feedback[0].Hits==1024);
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

void CoverageSheet(Test::FCaseContext& Context)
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
	MAHO_TEST_REQUIRE(Context,Commands(B,2,2,1) && B.Header[8]==24*16 && D.Accepted==24*64 &&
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
	MAHO_TEST_CHECK(Context,Commands(B,2,2,1) && B.Header[2]==2 && B.Header[10]==64 && B.Header[11]==64 &&
		Filled(D.Depth,RearDepth) && Filled(D.MaskDepth,NearDepth));
	A.BindingSet = Equal;
	A.Scale.X = -2;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,B.Header[9]==64 && !B.Header[11] && D.Accepted==128 && Filled(D.Depth,NearDepth));
	A.BindingSet = Translucent;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	// The translucent cluster fills the translucent header count and
	// writes neither a hardware face nor a compute cluster.
	MAHO_TEST_CHECK(Context,Commands(B,2,0,0) && B.Header[4]==2 && !B.Header[13] && !B.Header[9] &&
		!D.Transparent && D.Accepted==64 && Filled(D.Depth,RearDepth));
	A.Scale = {2,2,-1};
	A.BindingSet = Opaque;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,B.Header[12]==64 && Filled(D.BackDepth,NearDepth) && Filled(D.Depth,RearDepth));
	A.BindingSet = TwoSided;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,B.Header[9]==64 && !B.Header[12] && Filled(D.Depth,NearDepth));
	F.Stop(Context);
}

void Coverage(Test::FCaseContext& Context)
{
	CoverageSheet(Context);
	TranslucentCluster(Context);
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
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && Commands(Main,2,2,1) && Commands(Post,0,0,0) &&
		Commands(Control,2,2,1) && Filled(D.Depth,NearDepth));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.Culled==1 && Commands(Main,2,0,0) &&
		Commands(Post,0,0,0) && Commands(Control,2,2,1) && Control.Header[15]==64 &&
		F.Feedback.Feedback.empty());
	// The clipped sheet moves away. Only the post dispatch can write
	// pixels and add mip requests beyond the six vertex prefetches.
	A.Visible = false;
	Rear.Scale.X = -4;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,Rear}}),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.Deferred==1 && Commands(Main,0,0,0) &&
		Commands(Post,0,2,1) && Commands(Control,0,2,1) && Post.Header[15]==64 && Post.Header[11]==32 &&
		Filled(D.MainDepth,0) && D.Depth.size()==64 && F.Feedback.Feedback.size()==1 &&
		F.Feedback.Feedback[0].Requests==64);
	for (U32 I=0; I<64; ++I) MAHO_TEST_CHECK(Context,D.Depth[I]==(I%8<4?RearDepth:0));
	// Repeat with both passes on the same end of the packed list.
	A = Plane(0,Opaque,2);
	Rear = Plane(1,Opaque,4);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,Rear}}),F.Error);
	A.BindingSet = Leaf;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && Commands(Main,0,2,1) && Commands(Post,0,2,1) &&
		Commands(Control,0,4,2) && Main.Header[11]==32 && Post.Header[9]==64 && D.Depth.size()==64);
	for (U32 I=0; I<64; ++I) MAHO_TEST_CHECK(Context,D.Depth[I]==(I%8<4?RearDepth:NearDepth));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Camera,FFixture::EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,Commands(Main,0,4,2) && Commands(Post,0,0,0) && D.Depth.empty() &&
		Main.Software.empty() && !Control.Dispatch[1] && F.Depth.ReadbackBytes==188+2*104);
	F.Stop(Context);
}

void SubmissionFrame(Test::FCaseContext& Context)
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
	for (const auto& B : D.Bins) MAHO_TEST_CHECK(Context,Commands(B,0,0,0));
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(F.Depth,F.Receipt,false));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && F.Depth.HistoryEpoch==Good.Epoch && Filled(D.Depth,0));
	for (const auto& B : D.Bins) MAHO_TEST_CHECK(Context,Commands(B,0,0,0));
	MAHO_TEST_REQUIRE(Context,F.Raster->Close());
	MAHO_TEST_CHECK(Context,!F.Raster->Initialize(64,true,0,F.Error,0,ERasterType::Hybrid) &&
		!F.Raster->Initialize(64,true,0,F.Error,0,static_cast<ERasterType>(3),1) &&
		!F.Raster->Initialize(64,true,0,F.Error,0,ERasterType::Software,1u<<18));
	F.Sequence = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Raster->Initialize(64,false,0,F.Error,0,F.RasterType,1),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Initial,Camera,FFixture::EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,Commands(D.Bins[0],0,2,1) && D.Accepted==64 && F.Depth.ReadbackBytes==148+104 &&
		D.Depth.empty() && D.Bins[0].Software.empty());
	F.Stop(Context);
}

void Submission(Test::FCaseContext& Context)
{
	SubmissionFrame(Context);
	VertexCount(Context);
}
} // namespace

MAHO_TEST_CASE("HybridRaster.Partition",Partition)
MAHO_TEST_CASE("HybridRaster.Boundaries",Boundaries)
MAHO_TEST_CASE("HybridRaster.Perspective",Perspective)
MAHO_TEST_CASE("HybridRaster.Coverage",Coverage)
MAHO_TEST_CASE("HybridRaster.Temporal",Temporal)
MAHO_TEST_CASE("HybridRaster.Submission",Submission)
MAHO_TEST_CASE("HybridRaster.LargeCluster",LargeCluster)
MAHO_TEST_CASE("HybridRaster.TranslucentCluster",TranslucentCluster)
MAHO_TEST_CASE("HybridRaster.VertexCount",VertexCount)
