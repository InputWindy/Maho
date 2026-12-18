/// Real GPAG, graphics and compute draws. See RenderRasterDepthAgreement.md.
#include "DepthRasterDevice.h"

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::RasterSheet;
using namespace Maho::Test::DepthDevice;

constexpr auto View = []{ auto V = Camera; V.Width = V.Height = 128; return V; }();
constexpr auto Routes = std::array{ERasterType::Hardware,ERasterType::Hybrid,ERasterType::Software};

bool SelectRoute(FFixture& F,ERasterType Type,U32 Samples=0)
{
	if (F.RasterType==Type) return true;
	F.RasterType = Type;
	return F.Raster->Close() && F.Raster->Initialize(F.MaxPixels,true,Samples,F.Error,
		F.Sequence?F.TaskCapacity:0,Type,F.TaskCapacity);
}

void Measure(GH::FHierarchy& Mesh)
{
	auto& C = Mesh.Clusters[0];
	C.Bounds = GeometryBuilder::Detail::Measure(C);
	Mesh.Nodes[0].LodCenter = C.Bounds.Center;
	Mesh.Nodes[0].LodRadius = C.Bounds.Radius;
}

GH::FHierarchy FoldedSheet(U32 Front)
{
	// Top edge AB spans 32 pixel centres. The two third points are on
	// the same side. C is grid-aligned, D sits on a half-grid X and
	// makes a very thin triangle whose only covered samples lie on AB.
	const auto Point = [](float X,float Y,float Distance)
	{
		return FVec3{(X-64)*Distance/64,(64-Y)*Distance/64,2-Distance};
	};
	const FVec3 P[]{Point(48.5f,48.5f,2),Point(80.5f,48.5f,4),
		Point(60+3.f/256,72+27.f/256,19.f/16),Point(70+1.f/512,48.5f+23.f/256,1.25f)};
	constexpr U32 Order[2][3]{{1,0,2},{3,0,1}}; // BAC (front), DAB (back)
	auto Mesh = Quad();
	auto& C = Mesh.Clusters[0];
	C.Vertices.clear();
	C.Triangles.clear();
	auto& L = Mesh.Leaves;
	L.VertexCount = 6;
	L.Sections.resize(2);
	for (U32 Face=0; Face<2; ++Face)
	{
		auto& S = L.Sections[Face];
		S.PrimitiveIndex = Face;
		S.MaterialSlotIndex = 7+Face;
		S.VertexCount = 3;
		S.TriangleCount = 1;
		S.SourceFlags = S.StreamMask = 0;
		for (U32 I=0; I<3; ++I)
		{
			auto& V = C.Vertices.emplace_back();
			V.SectionIndex = Face;
			V.SourceVertex = I;
			V.PositionId = Order[Face^Front][I];
			V.Position = P[V.PositionId];
		}
		C.Triangles.push_back({Face,0,{3*Face,3*Face+1,3*Face+2}});
	}
	Measure(Mesh);
	return Mesh;
}

// Independent from the shader's edge determinants. Z(2)=3/8 and
// Z(4)=1/16. Every step along AB changes Z by exactly 5/512.
U32 EdgeZ(U32 X,bool Mirror)
{
	const auto Step = (Mirror?127-X:X)-48;
	return std::bit_cast<U32>(float(192-5*Step)/512);
}

// The hardware rasterizer now consumes interpolated SV_Position depth.
// It can differ from the exact software plane by a couple of ULP. The
// winning identity and every other field must still match exactly.
bool NearDepth(U32 A,U32 B,U32 Tolerance)
{
	return A==B || (A && B && (A>B?A-B:B-A)<=Tolerance);
}

bool SameVisibility(const std::vector<U32>& A,const std::vector<U32>& B,U32 Tolerance)
{
	if (A.size()!=B.size() || A.size()%2) return false;
	for (std::size_t I=0; I<A.size(); I+=2)
		if (A[I]!=B[I] || !NearDepth(A[I+1],B[I+1],Tolerance)) return false;
	return true;
}

bool SameDepth(const std::vector<U32>& A,const std::vector<U32>& B,U32 Tolerance)
{
	if (A.size()!=B.size()) return false;
	for (std::size_t I=0; I<A.size(); ++I)
		if (!NearDepth(A[I],B[I],Tolerance)) return false;
	return true;
}

bool SameSampleWords(const U32* A,const U32* B,U32 Tolerance)
{
	for (U32 I=0; I<KDepthSampleWords; ++I)
		if (I==5 ? !NearDepth(A[I],B[I],Tolerance) : A[I]!=B[I]) return false;
	return true;
}

void CheckFold(Test::FCaseContext& Context,U32 Front)
{
	auto C = Catalog(false);
	C.Geometries[0].SectionSlots = {7,8};
	C.Materials[Equal].TwoSided = C.Materials[Below].TwoSided = true;
	// Each face in isolation, then both. Keep even the rejected face's
	// actual device sample, to distinguish rejection from lack of coverage.
	C.BindingSets = {
		{0,{{7,Equal,{33,7}},{8,Below,{33,8}}}},
		{0,{{7,Below,{33,7}},{8,Equal,{33,8}}}},
		{0,{{7,Equal,{33,7}},{8,Equal,{33,8}}}}
	};
	FFixture F;
	F.MaxPixels = View.Width*View.Height;
	F.Sequence = 1;
	constexpr U32 Samples = 1024;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1,Samples,FoldedSheet(Front),&C),F.Error);
	const auto& D = F.Pixels;
	for (const bool Mirror : {false,true})
		for (U32 Set=0; Set<3; ++Set)
		{
			auto A = Plane(0,Equal,2);
			A.Scale = {Mirror?-1.f:1.f,1,1};
			A.BindingSet = Set;
			const U32 Left = Mirror?47u:48u;
			const U32 Winner = Set==0?0u:1u;
			std::vector<U32> Baseline, Rejected;
			for (auto Type : Routes)
			{
				MAHO_TEST_REQUIRE_MSG(Context,SelectRoute(F,Type,Samples),F.Error);
				MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,!F.Installed,{A}},View),F.Error);
				MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.MainVisibility==D.Visibility &&
					D.RasterType==Type && D.Clusters==1 && D.Faces==2 && D.Fragments==D.Masked &&
					D.Masked>64 && D.Masked==D.Accepted+D.MaskRejected && D.MaskDepth.size()==F.MaxPixels &&
					D.Samples.size()==KDepthSampleWords*D.Masked && D.Visibility.size()==2*F.MaxPixels);
				if (Type==ERasterType::Hardware)
				{
					Baseline = D.Visibility;
					Rejected = D.MaskDepth;
				}
				else
				{
					MAHO_TEST_CHECK(Context,SameVisibility(D.Visibility,Baseline,4) &&
						SameDepth(D.MaskDepth,Rejected,4));
					for (const auto I : {0,2})
					{
						const auto& B = D.Bins[I];
						// The conservative cluster AABB spans more than 64
						// pixels: its folded depth extremes combine at the
						// near plane. Both faces therefore take the hardware
						// extent route, with no software face or fallback.
						MAHO_TEST_REQUIRE_MSG(Context,B.Draw[1]==2 && B.Dispatch[0]==0 &&
							B.Header[0]==2 && B.Header[1]==0 && B.Header[3]==2 && B.Header[4]==0 &&
							B.Header[5]==0 && B.Header[16]==0 && B.Hardware.size()==2 &&
							B.Software.empty() && !B.Header[6] && !B.Header[8],
							std::format("type {} bin {} h0={} h1={} h2={} h3={} h4={} h5={} h6={} h8={} h16={} draw={} disp={}",
								U32(Type),I,B.Header[0],B.Header[1],B.Header[2],B.Header[3],B.Header[4],
								B.Header[5],B.Header[6],B.Header[8],B.Header[16],B.Draw[1],B.Dispatch[0]));
						MAHO_TEST_CHECK(Context,RasterReason(B.Hardware[0])==2 &&
							RasterReason(B.Hardware[1])==2 && !RasterTask(B.Hardware[0]) &&
							!RasterTask(B.Hardware[1]) && RasterFace(B.Hardware[0])!=RasterFace(B.Hardware[1]));
					}
				}
				// Every route now reaches the hardware fragment path, whose
				// interpolated SV_Position depth may differ by a few ULP.
				const U32 Tolerance = 4u;
				std::array<U32,32> Seen{};
				for (U32 I=0; I<D.Masked; ++I)
				{
					const auto* S = D.Samples.data()+I*KDepthSampleWords;
					const auto X = S[0], Face = S[3];
					MAHO_TEST_REQUIRE(Context,!S[2] && Face<2 && S[6]==Face);
					const bool Pass = Set==2 || Set==Face;
					const U32 Flags = U32(Face==Front)+2+32*U32(Pass)+64*U32(Mirror);
					MAHO_TEST_CHECK(Context,S[4]==Flags && S[7]==(Pass?Equal:Below));
					if (S[1]!=48) continue;
					MAHO_TEST_REQUIRE(Context,X-Left<32 && !(Seen[X-Left]&(1u<<Face)));
					Seen[X-Left] |= 1u<<Face;
					MAHO_TEST_CHECK_MSG(Context,NearDepth(S[5],EdgeZ(X,Mirror),Tolerance),
						std::format("Path {}, face {}, x {}, Z {:#x} expected {:#x}",
							U32(Type),Face,X,S[5],EdgeZ(X,Mirror)));
				}
				for (U32 X=Left; X<Left+32; ++X)
				{
					const U32 Pixel = View.Width*48+X;
					const U32 Z = EdgeZ(X,Mirror);
					const U32 V = D.Visibility[2*Pixel];
					// With both faces passing, hardware interpolation can
					// order their coincident depths by an ULP, so either
					// original face may hold the winning key.
					const U32 WinnerKey = 256+2*Winner+U32(Winner==Front);
					const U32 OtherKey = 256+2*(1-Winner)+U32((1-Winner)==Front);
					const bool Identity = Set==2 ? (V==WinnerKey || V==OtherKey) : V==WinnerKey;
					MAHO_TEST_CHECK_MSG(Context,Seen[X-Left]==3 && NearDepth(D.Depth[Pixel],Z+1,Tolerance) &&
						NearDepth(D.MaskDepth[Pixel],Set==2?0:Z+1,Tolerance) &&
						NearDepth(D.Visibility[2*Pixel+1],Z,Tolerance) && Identity,
						std::format("type {} set {} mirror {} x {} seen {} depth {:#x} mask {:#x} vis {:#x}/{:#x} expect {:#x}/{:#x}",
							U32(Type),Set,Mirror,X,Seen[X-Left],D.Depth[Pixel],D.MaskDepth[Pixel],
							V,D.Visibility[2*Pixel+1],WinnerKey,Z));
				}
			}
		}
	F.Stop(Context);
}

void Fold(Test::FCaseContext& Context) { CheckFold(Context,0); }
void FoldReversed(Test::FCaseContext& Context) { CheckFold(Context,1); }

void Domains(Test::FCaseContext& Context)
{
	// A continuous sheet, with a diagonal through pixel centres. Widths
	// straddle the allocation policy and the integer interpolation domain.
	auto Mesh = Quad();
	for (auto& V : Mesh.Clusters[0].Vertices)
	{
		const float Distance = V.Position.X<0?2.f:4.f;
		V.Position = {V.Position.X*Distance,V.Position.Y*Distance,2-Distance};
	}
	Measure(Mesh);
	FFixture F;
	F.MaxPixels = View.Width*View.Height;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1,0,Mesh),F.Error);
	const auto& D = F.Pixels;
	for (const U32 Extent : {32u,48u,64u,80u})
		for (const bool Clip : {false,true})
		{
			auto A = Plane(0,TwoSided,2);
			A.Scale = {float(Extent)/128,float(Extent)/128,1};
			if (Clip) A.Position.Z = 1.5f; // near plane cuts both original faces
			std::vector<U32> Baseline;
			for (auto Type : Routes)
			{
				MAHO_TEST_REQUIRE_MSG(Context,SelectRoute(F,Type),F.Error);
				MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,!F.Installed,{A}},View),F.Error);
				MAHO_TEST_REQUIRE(Context,D.RasterType==Type && D.Clusters==1 && D.Faces==2 &&
					D.Fragments && D.Accepted==D.Fragments && CorrectPyramid(D) &&
					D.Visibility.size()==2*F.MaxPixels && D.ReferenceVisibility.empty());
				if (Type==ERasterType::Hardware) Baseline = D.Visibility;
				else
				{
					const auto& B = D.Bins[0];
					// The depth extremes combine at the conservative AABB
					// corners: 32 pixels of actual sheet span 48 projected
					// AABB pixels, and larger extents reach the hardware
					// extent or clip routes. The 32-pixel policy boundary is
					// still exact for a flat sheet in HybridRaster.Boundaries.
					const U32 Reason = Clip || Extent>64?1u:Extent>32?2u:
						Type==ERasterType::Hybrid?4u:0u;
					MAHO_TEST_CHECK_MSG(Context,SameVisibility(D.Visibility,Baseline,4) &&
						B.Header[1+Reason]==2 && B.Draw[1]==(Reason?2u:0u) &&
						B.Dispatch[0]==(Reason?0u:1u) && B.Header[16]==(Reason?0u:1u) &&
						B.Header[9]==(Reason?0u:D.Fragments),
						std::format("type {} extent {} clip {} reason {} h0={} h1={} h2={} h3={} h5={} h16={} h9={} draw={} disp={}",
							U32(Type),Extent,Clip,Reason,B.Header[0],B.Header[1],B.Header[2],B.Header[3],
							B.Header[5],B.Header[16],B.Header[9],B.Draw[1],B.Dispatch[0]));
				}
				// The shared edge admits exactly one of the two faces.
				const auto Covered = std::ranges::count_if(D.Depth,[](U32 Z){ return Z!=0; });
				MAHO_TEST_CHECK(Context,U64(Covered)==D.Accepted);
				if (Clip) continue;
				MAHO_TEST_CHECK(Context,D.Accepted==Extent*Extent);
				const U32 Start = (128-Extent)/2;
				for (U32 Y=0; Y<Extent; ++Y)
					for (U32 X=0; X<Extent; ++X)
					{
						const U32 Pixel = (Start+Y)*View.Width+Start+X;
						const U32 Face = U32(X+Y+1<Extent);
						MAHO_TEST_CHECK(Context,D.Visibility[2*Pixel]==257+2*Face &&
							D.Visibility[2*Pixel+1]==D.Depth[Pixel]-1);
					}
			}
		}
	F.Stop(Context);
}

void Adjacent(Test::FCaseContext& Context)
{
	// The same true adjacent pair as VisibilityOrder.DepthPriority, here
	// split across the two rasterizers by footprint, with a back-facing
	// higher identity. Only the equal-depth run may give it the overlap.
	constexpr float Near = 19.f/16;
	const float Far = std::nextafter(Near,2.f);
	const auto Bits = [](double D){ return std::bit_cast<U32>(float((5-D)/(4*D))); };
	MAHO_TEST_REQUIRE(Context,Bits(Near)==Bits(Far)+1);
	FFixture F;
	F.MaxPixels = View.Width*View.Height;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,2,0),F.Error);
	const auto& D = F.Pixels;
	for (const float Distance : {Far,Near})
	{
		auto A = Plane(0,Opaque,Near), B = Plane(1,TwoSided,Distance);
		A.Scale = {Near/4,Near/4,1};
		B.Scale = {3*Distance/8,3*Distance/8,-1};
		std::vector<U32> Expected(2*F.MaxPixels);
		for (U32 Y=40; Y<88; ++Y)
			for (U32 X=40; X<88; ++X)
			{
				const bool Inner = X>=48 && Y>=48 && X<80 && Y<80 && Distance!=Near;
				const U32 Face = U32(X+Y<127);
				const U32 Index = 2*(View.Width*Y+X);
				Expected[Index] = (Inner?257u:512u)+2*Face;
				Expected[Index+1] = Bits(Inner?Near:Distance);
			}
		for (auto Type : Routes)
		{
			MAHO_TEST_REQUIRE_MSG(Context,SelectRoute(F,Type),F.Error);
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,!F.Installed,{B,A}},View),F.Error);
			MAHO_TEST_CHECK(Context,D.Faces==4 && D.Accepted==32*32+48*48 &&
				D.Visibility==Expected && CorrectPyramid(D));
			if (Type==ERasterType::Hardware) continue;
			const U32 Hard = Type==ERasterType::Hybrid?2u:0u;
			const auto& Bins = D.Bins[0];
			MAHO_TEST_CHECK(Context,Bins.Header[5]==Hard && Bins.Draw[1]==Hard &&
				Bins.Header[1]==4-Hard && Bins.Header[9]==(Hard?32*32:D.Accepted));
		}
	}
	F.Stop(Context);
}

void Oblique(Test::FCaseContext& Context)
{
	// All three view-axis terms contribute to the depth. The non-square
	// viewport and the skewed sheet also exercise both UV derivatives.
	const FView V{47,0,{1.3f,.8f,3.7f},{.1f,.16f,-.15f},1.17f,.27f,23.1f,117,91,0};
	auto Mesh = Quad();
	const FVec3 Points[]{{-.67f,-.56f,.13f},{.54f,-.37f,-.25f},{.66f,.58f,-.09f},{-.4f,.42f,.17f}};
	for (U32 I=0; I<4; ++I) Mesh.Clusters[0].Vertices[I].Position = Points[I];
	Measure(Mesh);
	auto C = Catalog(true);
	C.Materials[Leaf].TwoSided = true;
	C.Materials[Leaf].UvTiling = {1.15f,2.93f};
	FFixture F;
	F.MaxPixels = V.Width*V.Height;
	F.Sequence = 1;
	constexpr U32 Samples = 1024;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true,1,Samples,Mesh,&C),F.Error);
	using FSample = std::array<U32,KDepthSampleWords>;
	const auto& D = F.Pixels;
	for (bool Back : {false,true})
	{
		auto A = Plane(0,Leaf,2);
		A.Position = {.12f,-.05f,.07f};
		A.Scale = {1.11f,1.07f,Back?-1.1f:1.1f};
		std::vector<U32> Visible, Rejected, Pyramid;
		std::vector<FSample> Baseline;
		for (auto Type : Routes)
		{
			MAHO_TEST_REQUIRE_MSG(Context,SelectRoute(F,Type,Samples),F.Error);
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,!F.Installed,{A}},V),F.Error);
			MAHO_TEST_REQUIRE(Context,D.RasterType==Type && TemporalProducts(D) && D.MainVisibility==D.Visibility &&
				D.Faces==2 && D.Clusters==1 && D.Accepted && D.MaskRejected && D.Masked==D.Fragments &&
				D.Masked==D.Accepted+D.MaskRejected && D.TextureSamples==D.Masked && D.TextureRequests>D.Masked &&
				D.MaskDepth.size()==F.MaxPixels && D.Visibility.size()==2*F.MaxPixels &&
				D.Samples.size()==KDepthSampleWords*D.Masked && F.Result.TextureSamples==6);
			if (Type!=ERasterType::Hardware)
				MAHO_TEST_CHECK(Context,D.Bins[0].Hardware.empty() && D.Bins[0].Software.size()==1 &&
					D.Bins[0].Software[0]==0 && D.Bins[0].Header[16]==1 && D.Bins[0].Header[1]==2 &&
					D.Bins[0].Dispatch[0]==1 && D.Bins[0].Header[8]==D.Masked);

			std::vector<FSample> Ordered(D.Masked);
			std::vector<bool> Seen(F.MaxPixels);
			std::vector<U32> Requests(F.Pinned.size()+1);
			// The production feedback stream owns only pixel consumers; the
			// read-only vertex prefetch does not feed it.
			U32 Queries{};
			for (U32 I=0; I<D.Masked; ++I)
			{
				auto& S = Ordered[I];
				std::copy_n(D.Samples.data()+I*KDepthSampleWords,KDepthSampleWords,S.begin());
				MAHO_TEST_REQUIRE(Context,S[0]<V.Width && S[1]<V.Height && !S[2] && S[3]<2);
				const U32 Pixel = S[1]*V.Width+S[0];
				const bool Pass = std::bit_cast<float>(S[14])>=.5f;
				const U32 Flags = 30+U32(!Back)+32*U32(Pass)+64*U32(Back);
				MAHO_TEST_CHECK(Context,!Seen[Pixel] && S[4]==Flags && !S[6] && S[7]==Leaf &&
					S[15]==std::bit_cast<U32>(.5f) && !S[17] && S[18] &&
					D.Visibility[2*Pixel]==(Pass?256+2*S[3]+U32(!Back):0) &&
					D.Visibility[2*Pixel+1]==(Pass?S[5]:0) && D.MaskDepth[Pixel]==(Pass?0:S[5]+1));
				Seen[Pixel] = true;
				for (auto J : {18,21})
				{
					if (!S[J]) continue;
					MAHO_TEST_REQUIRE(Context,S[J]<Requests.size() && S[J]==S[J+1] && S[J]==S[J+2]+1);
					++Requests[S[J]];
					++Queries;
				}
			}
			MAHO_TEST_CHECK(Context,D.TextureRequests==Queries);
			for (const auto& Row : F.Feedback.Feedback)
			{
				MAHO_TEST_REQUIRE(Context,!Row.Resource && Row.Generation==Generation && Row.Page<Requests.size() &&
					Requests[Row.Page] && Row.Requests==Requests[Row.Page] && Row.Hits==Row.Requests && !Row.Misses);
				Requests[Row.Page] = 0;
			}
			MAHO_TEST_CHECK(Context,Filled(Requests,0));

			// The prefix x,y,task,face is unique. Compare all 24 words
			// including the rejected fragments and both physical page hits.
			std::ranges::sort(Ordered);
			if (Type==ERasterType::Hardware)
			{
				Baseline = Ordered;
				Visible = D.Visibility;
				Rejected = D.MaskDepth;
				Pyramid = D.Pyramid;
				continue;
			}
			MAHO_TEST_CHECK(Context,SameVisibility(Visible,D.Visibility,4) &&
				SameDepth(Rejected,D.MaskDepth,4) && SameDepth(Pyramid,D.Pyramid,4));
			MAHO_TEST_REQUIRE(Context,Baseline.size()==Ordered.size());
			bool SameSamples = true;
			for (std::size_t I=0; SameSamples && I<Ordered.size(); ++I)
				SameSamples = SameSampleWords(Baseline[I].data(),Ordered[I].data(),4);
			const auto Pair = std::ranges::mismatch(Baseline,Ordered);
			if (Pair.in1!=Baseline.end())
			{
				const auto& Ref = *Pair.in1;
				const auto& Other = *Pair.in2;
				U32 Word{};
				while (Word<KDepthSampleWords &&
					(Word==5?NearDepth(Ref[Word],Other[Word],4):Ref[Word]==Other[Word])) ++Word;
				MAHO_TEST_CHECK_MSG(Context,SameSamples,
					std::format("Path {} back {} at ({},{}) face {} word {} hardware {:#x} other {:#x}",
						U32(Type),Back,Ref[0],Ref[1],Ref[3],Word,Ref[Word],Other[Word]));
			}
		}
	}
	F.Stop(Context);
}
} // namespace

MAHO_TEST_CASE("RasterDepthAgreement.Fold",Fold)
MAHO_TEST_CASE("RasterDepthAgreement.FoldReversed",FoldReversed)
MAHO_TEST_CASE("RasterDepthAgreement.Domains",Domains)
MAHO_TEST_CASE("RasterDepthAgreement.Adjacent",Adjacent)
MAHO_TEST_CASE("RasterDepthAgreement.Oblique",Oblique)
