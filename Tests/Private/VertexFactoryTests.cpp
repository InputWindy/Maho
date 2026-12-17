/// Device contract: one graph publishes a real GPAG, visible identity and
/// arbitrary bindings, then consumes both indirect vertex paths.
#include "VertexFactoryDevice.h"

namespace
{
using namespace Maho::Test::VertexDevice;
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::PlayerProcess;
namespace GP = GeometryBuilder::Pages;
namespace GH = GeometryBuilder::Hierarchy;
constexpr U64 Session = (13ull<<32)+17, Generation = (19ull<<32)+23;
constexpr U32 Sections = 5, Faces = 1+2+3+4+5, View = 71;
constexpr U32 Slots[Sections]{7,1,8,0,12};

FCatalog Catalog()
{
	FCatalog C;
	C.Instances = {{Session,41},{Session,42}};
	C.Geometries.push_back({Generation,{7,1,8,0,12}});
	C.BindingSets.push_back({0,{{0,3,{3,4}},{1,1,{1,2}},{7,0,{0,1}},{8,2,{2,3}},{12,4,{4,5}}}});
	C.Materials.resize(Sections);
	auto& Explicit = C.Materials[0];
	Explicit.TangentSlotAuthored = true;
	Explicit.TangentSlot = 1;
	Explicit.UvTiling = {2,-3};
	for (U32 I=0; I<2; ++I)
	{
		auto& M = C.Materials[I];
		M.BlendModeType = 1;
		M.BaseColor.W = I?std::nextafter(0.5f,0.f):0.5f;
		M.AlphaCutoff = 0.5f;
	}
	C.Materials[3].TangentSlotAuthored = true;
	C.Materials[3].TangentSlot = 255;
	return C;
}

FChange Row(U32 Id=0)
{
	FChange C;
	C.EntityIndex = 35+Id;
	C.EntityGeneration = 5;
	C.Instance = Id;
	C.Position = {10,4,8};
	C.Scale = {-2,4,0.5f};
	return C;
}

GH::FHierarchy Mesh()
{
	GH::FHierarchy H;
	H.Leaves.PositionCount = 3;
	H.Leaves.VertexCount = 3*Sections;
	H.Leaves.TriangleCount = Faces;
	H.Leaves.ClusterCount = Sections;
	// The five sections share the exact same position keys. One cluster
	// per section gives short and repeated first/middle/last witnesses.
	for (U32 I=0; I<Sections; ++I)
	{
		auto& S = H.Leaves.Sections.emplace_back();
		S.VertexCount = 3;
		S.TriangleCount = I+1;
		S.MaterialSlotIndex = Slots[I];
		S.PrimitiveIndex = I;
		constexpr U32 Source[Sections]{39,4,0,3,7};
		S.SourceFlags = Source[I];
		S.StreamMask = I==2?0u:7u;
		if (I==0)
		{
			using Interp = EStaticMeshAuxSlotInterpolationType;
			using Transform = EStaticMeshAuxSlotTransformType;
			S.AuxSlots[0] = {3,Interp::NormalizedDirection,Transform::Direction};
			S.AuxSlots[1] = {4,Interp::TangentVec4,Transform::Tangent4};
			S.AuxSlots[2] = {1,Interp::Discrete,Transform::None};
		}
		auto& C = H.Clusters.emplace_back();
		for (U32 J=0; J<3; ++J)
		{
			auto& V = C.Vertices.emplace_back();
			V.SectionIndex = I;
			V.SourceVertex = V.PositionId = J;
			if (J==1) V.Position = {1,-1,0};
			if (J==2) V.Position = {0,0,-1};
			if (S.StreamMask)
			{
				V.Normal = {1,1,0};
				V.Tangent = {1,-1,0,1};
				if (S.SourceFlags&4) V.Uv0 = {-0.25f,0.5f};
			}
			if (I==0)
			{
				V.Aux[0] = {1,1,0,0};
				V.Aux[1] = {0,0,1,-1};
				V.Aux[2] = {float(J+10),0,0,0};
			}
		}
		for (U32 Face=0; Face<S.TriangleCount; ++Face)
			C.Triangles.push_back({I,Face,{0,1,2}});
		C.Bounds = GeometryBuilder::Detail::Measure(C);
		auto& Node = H.Nodes.emplace_back();
		Node.LodCenter = C.Bounds.Center;
		Node.LodRadius = C.Bounds.Radius;
		H.Roots.push_back(I);
	}
	return H;
}

struct FFixture : FVertexDevice
{
	bool Start(Test::FCaseContext& Context)
	{
		const FVirtualResourceId Dag{GH::KProducerType,GH::KVersion,ComputeSha256(std::as_bytes(std::span(Slots)))};
		return Open(Context,Mesh(),Dag,Generation,1);
	}

	enum class EMode { Inspect, Production, Reject, WrongScene, WrongGeometry, Aliased };

	U64 Submit(const FBatch& Batch,EMode Mode=EMode::Inspect)
	{
		Frame = {};
		Recorded = false;
		Feature.Setup = [&](IRDGBuilder& G,const FFrameAdvance& Adv)
		{
			const GeometryGpu::FPageChange Pin{0,0,0,Generation,Root};
			if (!Residency->Record(G,Adv.Slot,std::span(&Pin,Installed?0:1),{},false,Frame.Geometry,Error) ||
				!Scene->Record(G,Adv.Slot,Batch,Frame.Scene,Error)) return;
			auto Geometry = Frame.Geometry;
			auto Instances = Frame.Scene;
			if (Mode==EMode::WrongScene) ++Instances.Snapshot;
			if (Mode==EMode::Aliased) Geometry.Table = Geometry.Directory;
			if (Mode==EMode::WrongGeometry) Geometry.Snapshot += 1ull<<32;
			Recorded = Factory->Record(G,Adv.Slot,Instances,Geometry,{},View,Mode!=EMode::Production,Frame.Vertices,Error);
			if (Mode==EMode::Reject) G.FailFrame();
		};
		return Execute();
	}
};

float Float(U32 Bits) { return std::bit_cast<float>(Bits); }

bool Near(U32 Value,float Expected)
{
	return std::abs(Float(Value)-Expected)<=4*std::numeric_limits<float>::epsilon();
}

void Attributes(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(Catalog(),2,0,F.Error) &&
		F.Factory->Initialize(Sections,true,F.Error),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,true,{Row()}}) && F.Read(F.Frame),F.Error);
	const auto& R = F.Result;
	MAHO_TEST_REQUIRE(Context,R.Valid==Sections && R.Visible==1 && R.PositionFaces==Faces &&
		R.FullFaces==Faces && R.MaskedCorners==9 && R.RejectedCorners==6 && !R.TextureSamples &&
		R.Arguments[0]==Sections && R.Arguments[1]==1 && R.Arguments[2]==1 &&
		R.Tasks.size()==Sections*KVertexTaskWords && R.Products.size()==Sections*KVertexInspectionWords);
	const float Q = 1.f/std::sqrt(5.f);
	constexpr U32 Normals[Sections]{1,2,0,1,1}, Tangents[Sections]{3,2,0,4,1};
	constexpr U32 Uvs[Sections]{1,1,0,2,1}, Masks[Sections]{127,15,8,9,15};
	for (U32 N=0; N<R.Valid; ++N)
	{
		const U32* Task = R.Tasks.data()+N*KVertexTaskWords;
		const U32* Box = R.Products.data()+N*KVertexInspectionWords;
		const U32 Id = Task[8];
		MAHO_TEST_REQUIRE(Context,Id<Sections && Task[14]==Id+1);
		MAHO_TEST_CHECK(Context,Task[0]==0 && Task[1]==1 && Task[2]==0 && Task[3]==0 &&
			Task[6]==23 && Task[7]==19 && Task[11]==23 && Task[12]==19 && (Task[15]&8));
		MAHO_TEST_CHECK(Context,Float(Box[0])==8 && Float(Box[1])==0 && Float(Box[2])==7.5f &&
			Float(Box[3])==10 && Float(Box[4])==4 && Float(Box[5])==8);
		MAHO_TEST_CHECK(Context,!Box[6] && Box[7]==35 && Box[8]==5 && Box[9]==17 && Box[10]==13 &&
			Box[11]==41 && Box[12]==0 && Box[13]==Masks[Id] && Box[14]==Masks[Id] && !Box[15]);
		for (U32 J=0; J<3; ++J)
		{
			const U32* Face = Box+KVertexBoundsWords+J*KVertexFaceWords;
			if (J>=Task[14])
			{
				MAHO_TEST_CHECK(Context,std::all_of(Face,Face+KVertexFaceWords,[](U32 V){return V==0;}));
				continue;
			}
			const U32 Index = J==0?0:J==1?Task[14]/2:Task[14]-1;
			MAHO_TEST_CHECK(Context,Face[0]==Index && Face[1]==Id && Face[2]==Index &&
				Face[7]==Slots[Id] && Face[8]==Id && Face[39]==0 && Face[40]==2 && Face[41]==1);
			for (U32 K=0; K<3; ++K)
			{
				const U32* V = Face+KVertexFaceHeaderWords+K*KVertexCornerWords;
				MAHO_TEST_CHECK(Context,Face[3+K]==K && V[0]==Id && V[1]==K && V[2]==K &&
					std::equal(V+3,V+6,V+74) && std::equal(V+31,V+37,V+37) && std::equal(V+31,V+34,V+34));
				MAHO_TEST_CHECK(Context,V[69]==(Id==1?0u:1u) && V[70]==Normals[Id] &&
					V[71]==Tangents[Id] && V[72]==Uvs[Id] && V[73]==Masks[Id]);
				if (Masks[Id]&1) MAHO_TEST_CHECK(Context,Near(V[43],-2*Q) && Near(V[44],Q) && Float(V[45])==0);
				if (!Id)
				{
					MAHO_TEST_CHECK(Context,Near(V[50],-2*Q) && Near(V[51],Q) && Float(V[56])==1 &&
						Float(V[57])==1 && Float(V[58])==float(10+K));
					MAHO_TEST_CHECK(Context,Float(V[48])==1 && Float(V[49])==1 &&
						Float(V[66])==-0.25f*2 && Float(V[67])==0.5f*-3);
				}
				else if (Masks[Id]&2)
					MAHO_TEST_CHECK(Context,Near(V[46],-Q) && Near(V[47],-2*Q) && Float(V[49])==-1);
			}
		}
	}
	// Normalizing the unscaled world direction would overflow its squared
	// length; the reciprocal normal and direct tangent must both stay valid.
	auto Extreme = Row();
	Extreme.Scale = {-0x1p-70f,0x1p70f,1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Extreme}}) && F.Read(F.Frame),F.Error);
	for (U32 N=0; N<R.Valid; ++N)
	{
		const U32* P = R.Products.data()+N*KVertexInspectionWords;
		const U32 Id = R.Tasks[N*KVertexTaskWords+8];
		MAHO_TEST_REQUIRE(Context,Id<Sections && P[6] && P[13]==Masks[Id]);
		if (Id==1)
		{
			const U32* V = P+KVertexBoundsWords+KVertexFaceHeaderWords;
			MAHO_TEST_CHECK(Context,Near(V[43],-1) && Near(V[44],0) && Near(V[46],0) && Near(V[47],-1));
		}
	}
	F.Stop(Context);
}

void Submission(Test::FCaseContext& Context)
{
	using Mode = FFixture::EMode;
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(Catalog(),2,0,F.Error) &&
		F.Factory->Initialize(Sections,true,F.Error),F.Error);
	auto A = Row();
	const FBatch Initial{Session,true,{A}};
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,Mode::WrongScene) && !F.Recorded);
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,Mode::Aliased) && !F.Recorded);
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,Mode::Reject) && F.Recorded);
	const auto Rejected = F.Frame;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Initial)==1,F.Error);
	const auto First = F.Frame;
	A.Position.X = 98;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{A}})==2 && F.Read(F.Frame),F.Error);
	const auto& R = F.Result;
	MAHO_TEST_REQUIRE(Context,R.SceneSnapshot==2 && R.GeometrySnapshot==2 && R.Valid==Sections);
	const auto* V = R.Products.data()+KVertexBoundsWords+KVertexFaceHeaderWords;
	MAHO_TEST_CHECK(Context,R.Products[6]==1 && Float(V[31])==98 && Float(V[34])==10 &&
		Float(V[37])==98 && Float(V[40])==10);
	auto Stale = First.Vertices;
	++Stale.SceneSnapshot;
	MAHO_TEST_CHECK(Context,!F.Factory->Ready(F.Frame.Vertices) && !F.Factory->Ready(Rejected.Vertices) &&
		!F.Factory->Ready(Stale));
	MAHO_TEST_REQUIRE_MSG(Context,F.Read(First) && R.SceneSnapshot==1 && !R.Products[6],F.Error);
	A.Visible = false;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{A}}) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,!R.Visible && !R.Valid && !R.Arguments[0] && R.Arguments[1]==1 && R.Arguments[2]==1);
	A.Visible = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{A}}) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,R.Valid==Sections && !R.Products[6]);
	A.Removed = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{A}}) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,!R.Valid && !R.Visible && !R.Attempted);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Row(1)}}) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,R.Valid==Sections && R.Tasks[0]==0 && R.Tasks[1]==2 &&
		R.Tasks[3]==1 && !R.Products[6] && R.Products[11]==42);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{}},Mode::Production) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,R.Valid==Sections && R.PositionFaces==Faces && R.FullFaces==Faces &&
		R.Tasks.empty() && R.Products.empty() && F.Frame.Vertices.ReadbackBytes==140 && !F.Frame.Scene.InstanceBytes);
	F.Stop(Context);
}

// One more instance than fits the Vulkan minimum X dimension. A padded
// second workgroup row must not wrap or count any of the first row twice.
void Dispatch(Test::FCaseContext& Context)
{
	using Mode = FFixture::EMode;
	constexpr U32 X = 65535, Count = X/Sections+1;
	static_assert((Count-1)*Sections==X);
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	auto C = Catalog();
	C.Instances.clear();
	FBatch B{Session,true,{}};
	for (U32 I=0; I<Count; ++I)
	{
		C.Instances.push_back({Session,I+1});
		B.Changes.push_back(Row(I));
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(C,Count,0,F.Error) &&
		F.Factory->Initialize(Count*Sections,false,F.Error),F.Error);
	const auto& R = F.Result;
	for (U32 Y : {2u,1u})
	{
		MAHO_TEST_REQUIRE_MSG(Context,F.Submit(B,Mode::Production) && F.Read(F.Frame),F.Error);
		const U32 Visible = Count-(2-Y);
		MAHO_TEST_CHECK(Context,R.Visible==Visible && R.Valid==Visible*Sections &&
			R.Arguments[0]==X && R.Arguments[1]==Y && R.Arguments[2]==1);
		MAHO_TEST_CHECK(Context,R.PositionClusters==R.Valid && R.FullClusters==R.Valid &&
			R.PositionFaces==Visible*Faces && R.FullFaces==Visible*Faces &&
			R.MaskedCorners==9*Visible && R.RejectedCorners==6*Visible);
		MAHO_TEST_CHECK(Context,R.Tasks.empty() && R.Products.empty() && F.Frame.Vertices.ReadbackBytes==140);
		auto Last = Row(Count-1);
		Last.Visible = false;
		B = {Session,false,{Last}};
	}
	F.Stop(Context);
}

void Reject(Test::FCaseContext& Context)
{
	using Mode = FFixture::EMode;
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	MAHO_TEST_CHECK(Context,!F.Factory->Initialize(0,false,F.Error) &&
		!F.Factory->Initialize(KVertexInspectionCapacity+1,true,F.Error) &&
		!F.Factory->Initialize(KVertexCapacity+1,false,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(Catalog(),2,0,F.Error) &&
		F.Factory->Initialize(Sections,true,F.Error),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,true,{Row(),Row(1)}}),F.Error);
	const auto& R = F.Result;
	MAHO_TEST_CHECK(Context,!F.Read(F.Frame) && R.Attempted==Sections*2 && R.Overflow==Sections &&
		!R.Valid && !R.Fault && !R.Arguments[0] && !R.PositionClusters && !R.FullClusters && R.Products.empty());
	auto B = Row(1);
	B.Visible = false;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{B}}) && F.Read(F.Frame),F.Error);
	MAHO_TEST_CHECK(Context,R.Valid==Sections && R.Arguments[0]==Sections && !R.Overflow);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{}},Mode::WrongGeometry),F.Error);
	MAHO_TEST_CHECK(Context,!F.Read(F.Frame) && R.Fault==1 && !R.Valid && !R.Arguments[0] && R.Products.empty());
	MAHO_TEST_REQUIRE(Context,F.Scene->Close());
	auto C = Catalog();
	++C.Geometries[0].Generation;
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(C,2,0,F.Error) && F.Submit({Session,true,{Row()}}),F.Error);
	MAHO_TEST_CHECK(Context,!F.Read(F.Frame) && R.Fault==3 && !R.Valid && !R.Arguments[0]);
	MAHO_TEST_REQUIRE(Context,F.Scene->Close());
	C = Catalog();
	C.Materials[0].TangentSlot = 2; // Explicitly requests a scalar as a tangent.
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(C,2,0,F.Error) && F.Submit({Session,true,{Row()}}),F.Error);
	MAHO_TEST_CHECK(Context,!F.Read(F.Frame) && R.Fault==18 && R.Tasks.empty() && R.Products.empty());
	MAHO_TEST_REQUIRE(Context,F.Scene->Close() && F.Factory->Close());
	MAHO_TEST_REQUIRE_MSG(Context,F.Scene->Initialize(Catalog(),2,0,F.Error) &&
		F.Factory->Initialize(Sections,false,F.Error),F.Error);
	MAHO_TEST_CHECK(Context,!F.Submit({Session,true,{Row()}}) && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,true,{Row(),Row(1)}},Mode::Production),F.Error);
	MAHO_TEST_CHECK(Context,!F.Read(F.Frame) && R.Overflow==Sections && !R.Arguments[0] &&
		!R.Valid && !R.PositionClusters && !R.FullClusters);
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("VertexFactory.Attributes",Attributes)
MAHO_TEST_CASE("VertexFactory.Submission",Submission)
MAHO_TEST_CASE("VertexFactory.Reject",Reject)
MAHO_TEST_CASE("VertexFactory.Dispatch",Dispatch)
