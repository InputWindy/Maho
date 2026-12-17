/// GPU visibility contract. Exercise a cross-group reduction whose children
/// straddle the pinned/streamed page boundary in one authenticated GPAG.
#include "VertexFactoryDevice.h"

namespace
{
using namespace Maho::Test::VertexDevice;
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::PlayerProcess;
namespace GP = GeometryBuilder::Pages;
namespace GH = GeometryBuilder::Hierarchy;
constexpr U64 Session = (23ull<<32)+7, Generation = (13ull<<32)+5;
constexpr U32 FarPoints = 122, First = FarPoints+1, Leaves = First+6;
constexpr FView Camera{44,0,{0,0,8},{0,0,0},KPi*0.5f,1,16,256,256,0};

FChange Row(U32 Id=0)
{
	FChange R;
	R.EntityIndex = Id+2;
	R.EntityGeneration = 1;
	R.Instance = Id;
	return R;
}

// Root part: 122 points outside the horizontal FOV, a triangle spanning
// the eye in the close-up view and two level-2 parents. The level-1 pair
// shares one generator but is split between two independent consumers.
GH::FHierarchy Mesh()
{
	GH::FHierarchy H;
	auto& L = H.Leaves;
	L.VertexCount = L.PositionCount = 5;
	L.TriangleCount = L.ClusterCount = Leaves;
	auto& S = L.Sections.emplace_back();
	S.TriangleCount = Leaves;
	S.VertexCount = 5;
	for (U32 I=0; I<Leaves+4; ++I)
	{
		auto& C = H.Clusters.emplace_back();
		auto& T = C.Triangles.emplace_back();
		T.SourceTriangle = I<Leaves?I:0;
		if (I==FarPoints)
		{
			constexpr FVec3 Triangle[3]{{0,1,1},{-1,-1,-1},{1,-1,-1}};
			for (U32 J=0; J<3; ++J) C.Vertices.push_back({0,J+2,J+2,Triangle[J]});
			T.Indices = {0,1,2};
		}
		else
		{
			if (I<FarPoints) C.Vertices.push_back({0,1,1,{1024,0,0}});
			else C.Vertices.emplace_back();
			T.bDegenerate = true;
		}
		C.Bounds = GeometryBuilder::Detail::Measure(C);
		auto& N = H.Nodes.emplace_back();
		N.LodCenter = C.Bounds.Center;
		N.LodRadius = C.Bounds.Radius;
		if (I<First || I>=Leaves+2) H.Roots.push_back(I);
	}
	auto Group = [&](std::vector<U32> Children,std::vector<U32> Parents,U32 Level)
	{
		const auto Id = static_cast<U32>(H.Groups.size());
		for (auto I : Children) H.Nodes[I].ConsumingGroup = Id;
		for (auto I : Parents)
		{
			H.Nodes[I].GeneratingGroup = Id;
			H.Nodes[I].Level = Level;
			H.Nodes[I].Error = Level;
		}
		H.Groups.push_back({std::move(Children),std::move(Parents)});
	};
	Group({First,First+1,First+2,First+3},{Leaves,Leaves+1},1);
	Group({First+4,Leaves},{Leaves+2},2);
	Group({First+5,Leaves+1},{Leaves+3},2);
	return H;
}

struct FFixture : FVertexDevice
{
	FViewBudget Budget{};
	bool Start(Test::FCaseContext& Context,U32 Count=2)
	{
		const FVirtualResourceId Dag{GH::KProducerType,GH::KVersion,ComputeSha256(std::as_bytes(std::span(&Leaves,1)))};
		if (!Open(Context,Mesh(),Dag,Generation,2)) return false;
		FCatalog C;
		for (U32 I=0; I<Count; ++I) C.Instances.push_back({Session,I+1});
		C.Geometries.push_back({Generation,{0}});
		C.BindingSets.push_back({0,{{0,0,{1,2}}}});
		C.Materials.resize(1);
		const auto& D = *Directory;
		Budget = {Count,Count*static_cast<U32>(D.Parts.size()),Count*static_cast<U32>(D.Groups.size()),
			Count*static_cast<U32>(D.Groups.size()+D.Nodes.size())};
		return D.Groups.size()==3 && D.Groups[2].PartCount==2 && Scene->Initialize(C,Count,0,Error);
	}

	enum class EMode { Check, Production, Reject, WrongGeometry };
	U64 Submit(FView V,const FBatch& Batch,bool Load=false,EMode Mode=EMode::Check)
	{
		Frame = {};
		Recorded = false;
		Feature.Setup = [&](IRDGBuilder& G,const FFrameAdvance& Adv)
		{
			std::vector<GeometryGpu::FPageChange> Changes;
			if (!Installed) Changes.push_back({0,0,0,Generation,Root});
			if (Load) Changes.push_back({0,1,1,Generation,Fine});
			if (!Residency->Record(G,Adv.Slot,Changes,{},false,Frame.Geometry,Error) ||
				!Scene->Record(G,Adv.Slot,Batch,Frame.Scene,Error)) return;
			auto Geometry = Frame.Geometry;
			if (Mode==EMode::WrongGeometry) ++Geometry.Snapshot;
			Recorded = Factory->RecordView(G,Adv.Slot,Frame.Scene,Geometry,{},V,
				Mode!=EMode::Production,Frame.Vertices,Error);
			if (Mode==EMode::Reject) G.FailFrame();
		};
		return Execute();
	}

	bool Matches(U32 Id,std::vector<U32> Expected) const
	{
		std::vector<U32> Found;
		for (U32 N=0; N<Result.Valid; ++N)
		{
			const auto* T = Result.Tasks.data()+N*KVertexTaskWords;
			if (T[3]==Id) Found.push_back(T[8]);
		}
		std::sort(Found.begin(),Found.end());
		return Found==Expected;
	}
};

const std::vector<U32> FineIds{FarPoints,First,First+1,First+2,First+3,First+4,First+5};
const std::vector<U32> RootIds{FarPoints,Leaves+2,Leaves+3};
const std::vector<U32> MiddleIds{FarPoints,First+4,First+5,Leaves,Leaves+1};

void Projection(Test::FCaseContext& Context)
{
	FMat4 R,P;
	auto V = Camera;
	MAHO_TEST_REQUIRE(Context,V.Matrices(R,P));
	MAHO_TEST_CHECK(Context,P.At(0,0)==1 && P.At(1,1)==-1 && R.At(2,2)==1);
	V.Target = V.Position;
	MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
	V.Target.Y = 1;
	MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
	V = Camera;
	V.Width = 0;
	MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
	V.Width = 1;
	V.Height = 4097;
	MAHO_TEST_REQUIRE(Context,V.Matrices(R,P));
	MAHO_TEST_CHECK(Context,P.At(0,0)==4097 && P.At(1,1)==-1);
	V.Height = 0;
	MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
	for (float Bad : {-1.f,std::numeric_limits<float>::infinity(),std::numeric_limits<float>::quiet_NaN()})
	{
		V = Camera; V.NearZ = Bad;
		MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
		V = Camera; V.FarZ = Bad;
		MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
		V = Camera; V.FovYRadians = Bad;
		MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
		V = Camera; V.PixelError = Bad;
		MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
	}
	V = Camera; V.FarZ = V.NearZ;
	MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
	V = Camera; V.FovYRadians = std::nextafter(0.01f,0.f);
	MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
	V.FovYRadians = KPi;
	MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
	V = Camera; V.Position.X = std::numeric_limits<float>::infinity();
	MAHO_TEST_CHECK(Context,!V.Matrices(R,P));
}

void Levels(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context) && F.Factory->InitializeView(14,true,F.Budget,F.Error),F.Error);
	const auto& R = F.Result;
	const auto& C = R.Culling;
	const auto& H = C.Header;
	auto V = Camera;
	auto B = Row(1);
	B.Scale = {-2,0.5f,1};
	const FBatch Initial{Session,true,{Row(),B}}, Still{Session,false,{}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Initial)==1,F.Error);
	const auto FirstFrame = F.Frame;
	++V.View;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still,true)==2 && F.Read(F.Frame),F.Error);
	MAHO_TEST_REQUIRE(Context,H[0]==2 && H[1]==2 && H[10]==6 && C.Demands.size()==6 &&
		H[12]==6 && H[13]==6 && H[16]==FarPoints*2 && H[20]==2 && R.View==V.View);
	MAHO_TEST_CHECK(Context,F.Matches(0,FineIds) && F.Matches(1,FineIds) &&
		R.FullFaces==14 && R.PositionFaces==14 && R.Arguments[0]==14 && R.Products.size()==14*KVertexBoundsWords);
	for (const auto& A : C.Demands)
		MAHO_TEST_CHECK(Context,A.Expanded && A.Demand.Resource==0 && A.Demand.Generation==Generation &&
			A.Demand.Priority==0x7f7fffff && A.DirectPriority==A.Demand.Priority && A.Demand.Group<3);
	MAHO_TEST_REQUIRE_MSG(Context,F.Read(FirstFrame),F.Error);
	// The two level-1 parents can only be replaced together. Page zero
	// installs group 1; group 2 is missing one of its two parts.
	const std::vector<U32> Partial{FarPoints,First+4,Leaves,Leaves+3};
	MAHO_TEST_CHECK(Context,R.View==Camera.View && F.Matches(0,Partial) && F.Matches(1,Partial) &&
		H[12]==2 && H[10]==6 && H[14]==4 && !F.Factory->Ready(FirstFrame.Vertices));
	// At depth eight, unit error projects to exactly 16 pixels. Mirroring
	// with X scale -2 doubles this threshold, independent of smaller Y.
	V.PixelError = 16;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Matches(0,FineIds) && F.Matches(1,FineIds) && H[12]==6);
	for (const auto& A : C.Demands)
	{
		const U32 Power = A.Instance+(A.Demand.Group?1u:0u);
		MAHO_TEST_CHECK(Context,A.DirectPriority==std::bit_cast<U32>(float(1u<<Power)));
	}
	V.PixelError = std::nextafter(16.f,17.f);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Matches(0,MiddleIds) && F.Matches(1,FineIds) && H[12]==5);
	V.PixelError = std::nextafter(32.f,33.f);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Matches(0,RootIds) && F.Matches(1,MiddleIds) && H[12]==2);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still,false,FFixture::EMode::Production) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,R.Valid==8 && R.Products.empty() && R.Tasks.empty() && C.Demands.size()==2 &&
		F.Frame.Vertices.ReadbackBytes==140+24+4*(KViewHeaderWords+KViewDemandWords*F.Budget.Demands));
	F.Stop(Context);
}

void Frustum(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context) && F.Factory->InitializeView(14,true,F.Budget,F.Error),F.Error);
	auto V = Camera;
	V.Width = 513;
	V.Height = 515;
	const auto& H = F.Result.Culling.Header;
	const FBatch Initial{Session,true,{Row()}}, Still{Session,false,{}};
	V.Position.Z = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Initial,true) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,H[17]==7 && H[19]==1 && F.Matches(0,FineIds));
	V.Position.Z = 16;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,H[18]==7 && !H[17] && F.Matches(0,FineIds));
	V.Position.Z = 16.5f;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,H[18]==1 && H[7] && F.Matches(0,{FarPoints}));
	V.Position.Z = 18;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,H[0]==1 && !H[1] && !H[5] && !H[8] && !H[10] &&
		!F.Result.Arguments[0] && !F.Result.Culling.PartArguments[0] && !F.Result.Culling.TreeArguments[0]);
	V.Position.Z = 0;
	V.Target.Z = -1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,H[17]==1 && H[19]==1 && F.Matches(0,{FarPoints}));
	V.Target.Z = 1;
	V.Position.Z = 0.5f;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,!H[1] && !F.Result.Valid);
	V = Camera;
	V.Position.X = V.Target.X = -8;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Matches(0,FineIds));
	V.Position.X = V.Target.X = -8.1f;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,H[1]==1 && F.Matches(0,{FarPoints}));
	V.Position.X = V.Target.X = 32;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,H[1]==1 && H[8]==1 && !F.Result.Valid && !H[20]);
	F.Stop(Context);
}

void Reject(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	auto Limits = F.Budget;
	Limits.ScratchWords = UINT32_MAX;
	MAHO_TEST_CHECK(Context,!F.Factory->InitializeView(14,true,Limits,F.Error) &&
		!F.Factory->InitializeView(0,true,F.Budget,F.Error) && !F.Factory->InitializeView(1,false,{},F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Factory->InitializeView(14,true,F.Budget,F.Error),F.Error);
	auto V = Camera;
	const FBatch Initial{Session,true,{Row(),Row(1)}}, Still{Session,false,{}};
	V.Width = 0;
	MAHO_TEST_CHECK(Context,!F.Submit(V,Initial,true) && !F.Recorded);
	V = Camera;
	MAHO_TEST_CHECK(Context,!F.Submit(V,Initial,true,FFixture::EMode::Reject) && F.Recorded);
	const auto Rejected = F.Frame.Vertices;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Initial,true)==1 && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,F.Result.Valid==14 && !F.Factory->Ready(Rejected));
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,Still,false,FFixture::EMode::WrongGeometry),F.Error);
	const auto& R = F.Result;
	const auto& C = R.Culling;
	MAHO_TEST_CHECK(Context,!F.Read(F.Frame) && R.Fault==1 && !R.Valid && !R.Arguments[0]);
	for (U32 I=0; I<5; ++I)
	{
		MAHO_TEST_REQUIRE(Context,F.Factory->Close());
		Limits = F.Budget;
		if (I==0) --Limits.Instances;
		if (I==1) --Limits.ScratchWords;
		if (I==2) --Limits.Parts;
		if (I==3) --Limits.Demands;
		MAHO_TEST_REQUIRE_MSG(Context,F.Factory->InitializeView(I==4?13:14,true,Limits,F.Error) &&
			F.Submit(V,Still),F.Error);
		MAHO_TEST_CHECK(Context,!F.Read(F.Frame) && !R.Valid && !R.Arguments[0] &&
			!R.PositionClusters && !R.FullClusters && R.Tasks.empty() && R.Products.empty() && C.Demands.empty());
		if (I==4) MAHO_TEST_CHECK(Context,!R.Fault && R.Attempted==14 && R.Overflow==1);
		else
		{
			constexpr U32 Overflows[]{2,4,9,11};
			MAHO_TEST_CHECK(Context,R.Fault==30+I && C.Header[Overflows[I]]==1 &&
				C.TreeArguments[0]==(I<2?0u:2u) && !C.PartArguments[0]);
		}
		auto Away = Camera;
		Away.Target.Z = 10;
		MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Away,Still) && F.Read(F.Frame),F.Error);
		MAHO_TEST_CHECK(Context,!R.Valid && !R.Fault && !R.Overflow && !R.Arguments[0] && !C.Header[1]);
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(V,{Session,true,{}}) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,!R.Visible && !R.Valid && !R.Fault && !C.Header[0]);
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("ViewCulling.Projection",Projection)
MAHO_TEST_CASE("ViewCulling.Levels",Levels)
MAHO_TEST_CASE("ViewCulling.Frustum",Frustum)
MAHO_TEST_CASE("ViewCulling.Reject",Reject)
