/// Same registered GPAG, with independent expected winners from the
/// source geometry and instance identities. See RenderVisibilityOrder.md.
#include "DepthRasterDevice.h"

#include <numeric>
#include <tuple>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::RasterSheet;
using namespace Maho::Test::DepthDevice;

// A full 8x8 quad. Original face zero owns the lower triangle, including
// the descending diagonal. Mirroring X gives the other face the diagonal.
// The expected device bits and source ranks are supplied by each case.
bool Sheet(const std::vector<U32>& Words,U32 Rank,U32 Bits,bool Front=true,bool MirrorX=false)
{
	if (Words.size()!=128) return false;
	for (U32 Y=0; Y<8; ++Y)
		for (U32 X=0; X<8; ++X)
		{
			const U32 Index = 2*(8*Y+X);
			const U32 Face = MirrorX ? U32(X>=Y) : U32(X+Y<7);
			if (Words[Index]!=(Rank+1)*256+Face*2+U32(Front) || Words[Index+1]!=Bits) return false;
		}
	return true;
}

bool NoInspection(const FDepthResult& D)
{
	return D.Visibility.empty() && D.ReferenceVisibility.empty() && D.MainVisibility.empty() &&
		D.TaskToRank.empty() && D.RankToTask.empty() && D.Depth.empty();
}

void Ties(Test::FCaseContext& Context)
{
	// An earlier hardware fragment wins the tie even if the software
	// candidate faces the camera. Exchange both tasks' routes next.
	FFixture F;
	F.RasterType = ERasterType::Hybrid;
	auto C = Catalog(false);
	C.Instances = {{1ull<<32,1},{0xffffffffu,UINT64_MAX}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,2,0,Quad(),&C),F.Error);
	const auto& D = F.Pixels;
	for (const bool HardwareWins : {true,false})
	{
		auto A = Plane(0,TwoSided,2), B = Plane(1,Opaque,2);
		A.Scale.Z = -1;
		(HardwareWins?A:B).Scale.X = 4;
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,!F.Installed,{B,A}}),F.Error);
		MAHO_TEST_REQUIRE(Context,D.Bins[0].Draw[1]==2 && D.Bins[0].Header[9]==64 &&
			D.Accepted==128 && Filled(D.Depth,NearDepth) && D.RankToTask.size()==2 &&
			D.TaskToRank.size()==2 && F.Result.Tasks.size()==2*KVertexTaskWords);
		const auto W = D.RankToTask[1];
		MAHO_TEST_REQUIRE(Context,W<2 && D.TaskToRank[W]==1 && F.Result.Tasks[W*KVertexTaskWords+3]==0);
		for (U32 I=0; I<64; ++I)
		{
			const auto Low = D.Visibility.at(2*I);
			MAHO_TEST_CHECK(Context,VisibilityRank(Low)==1 && !VisibilityFront(Low) &&
				VisibilityFace(Low)<2 && D.Visibility.at(2*I+1)==NearDepth-1);
		}
		A.Scale = {-2,2,1};
		B.Scale = {2,2,1};
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,B}}),F.Error);
		MAHO_TEST_CHECK(Context,D.Bins[0].Header[9]==128 && Sheet(D.Visibility,1,NearDepth-1,true,true));
		A.BindingSet = Below;
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
		MAHO_TEST_CHECK(Context,D.MaskRejected==64 && D.Accepted==64 && Sheet(D.Visibility,0,NearDepth-1));
		A.BindingSet = Translucent;
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
		MAHO_TEST_CHECK(Context,D.Transparent==64 && D.Accepted==64 && Sheet(D.Visibility,0,NearDepth-1));
	}
	F.Stop(Context);
}

void Merge(Test::FCaseContext& Context)
{
	// Scramble physical order independently of catalog order. The 513th
	// element creates a one-element tail in all three binary merge rounds.
	constexpr U32 N = 513;
	auto C = Catalog(false);
	C.Instances.clear();
	FBatch Batch{Session,true,{}};
	for (U32 I=0; I<N; ++I)
	{
		const U64 J = (197*I+79)%N;
		C.Instances.push_back({((1+J%3)<<32)|((J/3)%5),(((J/15)%7)<<32)|(J/105)});
		auto A = Plane(I,Opaque,2);
		A.EntityIndex = N-I;
		Batch.Changes.push_back(A);
	}
	FFixture F;
	F.RasterType = ERasterType::Hybrid;
	F.Sequence = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,N,0,Quad(),&C),F.Error);
	const auto& D = F.Pixels;
	for (const U32 Count : {N,512u,257u,256u,129u,128u,127u,1u,0u})
	{
		Batch.Changes.resize(Count);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Batch),F.Error);
		MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.Accepted==64*Count && D.Clusters==Count &&
			D.Deferred==0 && F.Result.Tasks.size()==Count*KVertexTaskWords);
		std::vector<U32> Expected(Count);
		std::iota(Expected.begin(),Expected.end(),0u);
		std::ranges::sort(Expected,[&](U32 A,U32 B)
		{
			const auto& X = C.Instances[A];
			const auto& Y = C.Instances[B];
			return std::tie(X.High,X.Low)<std::tie(Y.High,Y.Low);
		});
		for (U32 Rank=0; Rank<Count; ++Rank)
		{
			const U32 Task = D.RankToTask[Rank];
			MAHO_TEST_REQUIRE(Context,Task<Count && D.TaskToRank[Task]==Rank &&
				F.Result.Tasks[Task*KVertexTaskWords+3]==Expected[Rank]);
		}
		MAHO_TEST_CHECK(Context,Count?Sheet(D.Visibility,Count-1,NearDepth-1):Filled(D.Visibility,0));
	}
	F.Stop(Context);
}

void DepthPriority(Test::FCaseContext& Context)
{
	FFixture F;
	F.RasterType = ERasterType::Software;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	const auto& D = F.Pixels;
	// Analytic reference: Z(d) = (5-d)/(4*d). For 19/16 the
	// adjacent distances produce adjacent binary32 depths under
	// direct division and reciprocal-multiply. For 5/4 the same
	// spacing can round differently in the two arithmetic orders.
	// Keep the two isolated device records as the comparison oracle.
	const auto Bits = [](double Distance){ return std::bit_cast<U32>(float((5-Distance)/(4*Distance))); };
	for (const auto Distance : {19.f/16,5.f/4})
	{
		const float Next = std::nextafter(Distance,2.f);
		const U32 Z = Bits(Distance), ZNext = Bits(Next);
		MAHO_TEST_REQUIRE(Context,Z-ZNext==(Distance==19.f/16?1u:2u));
		auto A = Plane(0,Opaque,Distance);
		auto B = Plane(1,Opaque,Next);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A}}),F.Error);
		MAHO_TEST_REQUIRE(Context,D.Bins[0].Header[9]==64 && Sheet(D.Visibility,0,Z));
		const auto Front = D.Visibility;
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{B}}),F.Error);
		const float Numerator = 1.25f-0.25f*Next;
		const auto Divide = std::bit_cast<U32>(1.f-(Next-Numerator)/Next);
		const auto Multiply = std::bit_cast<U32>(1.f-(Next-Numerator)*(1.f/Next));
		MAHO_TEST_REQUIRE(Context,(ZNext==Divide || ZNext==Multiply) && D.Visibility.size()==128);
		const auto Observed = D.Visibility[1];
		MAHO_TEST_REQUIRE_MSG(Context,D.Bins[0].Header[9]==64 && Sheet(D.Visibility,0,Observed) &&
			(Observed==Divide || Observed==Multiply) && Observed<Z && (Distance!=19.f/16 || Observed==Z-1),
			std::format("Adjacent distance, accepted {} software {}, depth {:#x}, divide {:#x}, multiply {:#x}",
				D.Accepted,D.Bins[0].Header[9],Observed,Divide,Multiply));
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
		MAHO_TEST_CHECK(Context,D.Bins[0].Header[9]==128 && D.Visibility==Front);
		B = Plane(1,Opaque,Distance);
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{B}}),F.Error);
		MAHO_TEST_CHECK(Context,D.Bins[0].Header[9]==128 && Sheet(D.Visibility,1,Z));
	}
	auto A = Plane(0,Opaque,5);
	auto B = Plane(1,TwoSided,5);
	B.Scale.Z = -1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,B}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Accepted==128 && Filled(D.Depth,1) && Filled(D.Pyramid,0) &&
		Sheet(D.Visibility,1,0,false));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,Filled(D.Visibility,0) && Filled(D.Depth,0) && Filled(D.Pyramid,0));
	F.Stop(Context);
}

void Temporal(Test::FCaseContext& Context)
{
	FFixture F;
	F.Sequence = 1;
	F.RasterType = ERasterType::Hybrid;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	const auto& D = F.Pixels;
	const FBatch Still{Session,false,{}};
	auto A = Plane(0,Opaque,2), B = Plane(1,Opaque,4);
	A.Scale.X = 4; // hardware due to clip
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A,B}}),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_CHECK(Context,D.Culled==1 && D.Visibility==D.ReferenceVisibility);
	// Deferred sheet reappears *at* the hardware plane. HZB must not
	// remove it, and the post pass must replace exactly the low words.
	B = Plane(1,TwoSided,2);
	B.Scale.Z = -1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{B}}),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.Deferred==1 && D.PostTasks.size()==1 &&
		D.Bins[0].Draw[1]==2 && D.Bins[1].Header[9]==64 && D.Accepted==128 &&
		D.Depth==D.MainDepth && D.MainVisibility!=D.Visibility && Sheet(D.Visibility,1,NearDepth-1,false));
	for (U32 I=0; I<64; ++I)
		MAHO_TEST_CHECK(Context,VisibilityRank(D.MainVisibility[2*I])==0 &&
			VisibilityFront(D.MainVisibility[2*I]) && D.MainVisibility[2*I+1]==NearDepth-1);
	const auto First = D.Visibility;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Camera,FFixture::EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,D.Accepted==128 && !D.Deferred && NoInspection(D) && F.Depth.ReadbackBytes==380);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && !D.Deferred && D.MainVisibility==First &&
		D.Visibility==First && F.Depth.HistoryEpoch>0);
	B.Removed = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{B}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Clusters==1 && D.Visibility!=First);
	B.Removed = false;
	++B.EntityGeneration;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{B}}),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Frame.Scene.Reused==1 && TemporalProducts(D) && D.Visibility==First);
	const auto Task = D.RankToTask[1];
	MAHO_TEST_REQUIRE(Context,Task<2 && F.Result.Tasks.size()==2*KVertexTaskWords);
	MAHO_TEST_CHECK(Context,F.Result.Tasks[Task*KVertexTaskWords+1]==2 &&
		F.Result.Tasks[Task*KVertexTaskWords+3]==1 && D.Witnesses[Task*KDepthWitnessWords]==2);
	F.Stop(Context);
}

void Capacity(Test::FCaseContext& Context)
{
	static_assert(KDepthVersion==2 && VisibilityRank(0)==KInvalid && !VisibilityRank(0x100));
	static_assert(VisibilityFace(UINT32_MAX)==127 && VisibilityFront(UINT32_MAX));
	static_assert(VisibilityRank(UINT32_MAX)==0xfffffe && VisibilityOrderOffset(UINT32_MAX)==8589934622ull);
	static_assert(DepthMergeCount(128)==0 && DepthMergeCount(129)==1 && DepthMergeCount(256)==1 &&
		DepthMergeCount(257)==2 && DepthMergeCount(513)==3 && DepthMergeCount(UINT32_MAX)==25);
	static_assert(DepthPlan(8,8,false,true,ERasterType::Hardware,128).Passes==10);
	static_assert(DepthPlan(8,8,true,true,ERasterType::Hybrid,513).Passes==32);
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,2),F.Error);
	const FBatch Initial{Session,true,{Plane(0,Opaque,2),Plane(1,Opaque,2)}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Initial),F.Error);
	const auto& D = F.Pixels;
	MAHO_TEST_CHECK(Context,Sheet(D.Visibility,1,NearDepth-1) && D.MainVisibility.empty() &&
		D.ReferenceVisibility.empty() && D.RankToTask.size()==2);
	MAHO_TEST_REQUIRE(Context,F.Raster->Close());
	MAHO_TEST_CHECK(Context,!F.Raster->Initialize(64,true,0,F.Error,0,ERasterType::Hardware,KVertexCapacity+1) &&
		!F.Raster->Initialize(1u<<23,true,0,F.Error,0,ERasterType::Hardware,1));
	MAHO_TEST_REQUIRE_MSG(Context,F.Raster->Initialize(64,true,0,F.Error,0,ERasterType::Hardware,1),F.Error);
	MAHO_TEST_CHECK(Context,!F.Submit(Initial) && !F.Recorded);
	MAHO_TEST_REQUIRE(Context,F.Raster->Close());
	// The hardware default must still support the original call shape.
	MAHO_TEST_REQUIRE_MSG(Context,F.Raster->Initialize(64,false,0,F.Error),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Initial,Camera,FFixture::EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,F.Depth.ReadbackBytes==148 && D.Accepted==128 && NoInspection(D));
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("VisibilityOrder.Ties",Ties)
MAHO_TEST_CASE("VisibilityOrder.Merge",Merge)
MAHO_TEST_CASE("VisibilityOrder.DepthPriority",DepthPriority)
MAHO_TEST_CASE("VisibilityOrder.Temporal",Temporal)
MAHO_TEST_CASE("VisibilityOrder.Capacity",Capacity)
