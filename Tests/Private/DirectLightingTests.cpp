/// Exercise the actual depth, surface, light publication, grid, irradiance
/// and consumer kernels on the same frame. No material evaluation required.
#include "DirectLightingDevice.h"

#include <numbers>

namespace
{
using namespace Maho::Test::DirectDevice;

void Units(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context),F.Error);
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	MAHO_TEST_CHECK(Context,!D.Live && D.Covered==Area && D.WithNormal==Area && !D.Lit && !D.Contributions);
	auto Sun = Lamp(0);
	Sun.Direction = {0,3,-4};
	Sun.Intensity = 5;
	Sun.Color = {1,.125f,0};
	auto Sky = Lamp(4,2);
	Sky.Intensity = 300;
	F.Sources = {Sky};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!D.Lit && !D.DirectionalTests && !D.LocalTests && !D.Unresolved && F.Candidates.Sky==1);
	auto L = Lamp(1,3);
	L.Color = {0,.25f,2};
	for (U32 Unit=0; Unit<=3; ++Unit)
	{
		L.IntensityUnit = Unit;
		L.Intensity = Unit==3?-2.f:4.f;
		L.LightType = Unit==2?3u:1u;
		const double Power = Unit==0?1/std::numbers::pi:(Unit==3?.25:4.);
		F.Sources = {Sun,L,Sky};
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
		MAHO_TEST_CHECK(Context,D.Lit==Area && D.DirectionalTests==Area && !D.Unresolved && !D.Coincident);
		U32 Hits = 0;
		for (U32 I=0; I<Area; ++I)
		{
			// The view spans four world metres. Reconstruct independently
			// from the plane, without reading back the surface positions.
			const double X = 4.*(int(I%17)-8)/17, Y = 4.*(8-int(I/17))/17;
			const double R2 = 1+X*X+Y*Y;
			const double E = R2<4?Power*Square(1-Square(R2/4))/(R2*std::sqrt(R2)):0.;
			const auto* T = D.Terms.data()+I*8;
			const auto* P = D.Pixels.data()+I*4;
			MAHO_TEST_CHECK(Context,Near(T[0],4) && Near(T[1],.5) && !T[2] && !T[4] &&
				Near(T[5],E*.25) && Near(T[6],E*2) && T[7]==1u+unsigned(E>0) &&
				Near(P[0],4) && Near(P[1],.5+E*.25) && Near(P[2],E*2) && P[3]==T[3] && (P[3]&47)==35);
			Hits += E>0;
		}
		MAHO_TEST_CHECK(Context,D.Contributions==Area+Hits && Hits>0 && Hits<Area);
	}
	const auto Reference = D.Pixels;
	F.Sources[1].CastShadow = true;
	F.Sources[1].VolumetricScatteringIntensity = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,D.Pixels==Reference && F.Candidates.ShadowHits>0);
	F.Close(Context);
}

void Cones(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context),F.Error);
	F.Sources = {Lamp(2)};
	auto& L = F.Sources.front();
	const auto& D = F.Value;
	L.IntensityUnit = 0;
	L.Intensity = 3;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	constexpr double Window = 225./256.;
	MAHO_TEST_CHECK(Context,Near(D.Pixels[4*Center],3*Window/std::numbers::pi));
	L.IntensityUnit = 1;
	L.Intensity = 1;
	L.Position.X = 1;
	const double Outer = Square(1-Square(.5))/(2*std::sqrt(2.));
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,Near(D.Terms[8*Center+4],Outer*Square(std::sqrt(2.)-1)));
	L.InnerConeDegrees = L.OuterConeDegrees = 45;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,Near(D.Pixels[4*Center],Outer) && D.Terms[8*Center+7]==1);
	L.Position.X = 1.001f;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!D.Pixels[4*Center] && !D.Terms[8*Center+7]);
	L.InnerConeDegrees = 0;
	L.OuterConeDegrees = .001f;
	L.Position.X = static_cast<float>(std::tan(.0005*std::numbers::pi/180));
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	// Both stored cosines round to one. The small-angle cosine ratio at
	// half the outer angle differs from 3/4 by less than 1e-10.
	MAHO_TEST_CHECK(Context,D.Lit==1 && D.Contributions==1 && Near(D.Pixels[4*Center],Window*Square(.75)));
	L.Direction.Z = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!D.Lit && !D.Contributions);
	F.Close(Context);
}

void Radius(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context),F.Error);
	F.Sources = {Lamp(1)};
	auto& L = F.Sources.front();
	const auto& D = F.Value;
	L.Radius = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	MAHO_TEST_CHECK(Context,F.Candidates.Hits==1 && !D.Lit && !D.Contributions);
	L.Radius = 2;
	L.SourceRadiusMeters = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	constexpr double Window = 225./256.;
	MAHO_TEST_CHECK(Context,Near(D.Pixels[4*Center],Window/2));
	L.Position = {1,0,0};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,Near(D.Pixels[4*Center],Window/(8*std::sqrt(2.))));
	L.SourceRadiusMeters = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!D.Lit && !D.Coincident && !D.Unresolved);
	L.Position = {};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!D.Lit && D.Coincident==1 && (D.Pixels[4*Center+3]&2048));
	L.Position.Z = 1;
	L.IntensityUnit = 4;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!D.Lit && !D.Coincident && D.Unresolved>0 && D.Unresolved<Area &&
		(D.Pixels[4*Center+3]&1024) && !(D.Pixels[3]&1024));
	L.IntensityUnit = 3;
	L.Intensity = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,D.Lit && !D.Unresolved && Near(D.Pixels[4*Center],Window));
	L.Intensity = 200;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!D.Lit && D.Unresolved && (D.Terms[8*Center+3]&1024));
	// A millimetre light offset is small compared with either translation.
	// Neither (Q-Eye)-P nor Q-(Eye+P) in binary32 preserves all components.
	// Compute the oracle from the actual camera-relative surface in double.
	auto Shifted = Eye;
	Shifted.Position.X = Shifted.Target.X = 8;
	auto A = Plane(0,Opaque,2);
	A.Position.X = 8;
	L.IntensityUnit = 1;
	L.Intensity = 1.e-6f;
	L.Radius = .002f;
	L.Position = {8.f+4.f/17+.001f,0,.001f};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{A}},Shifted),F.Error);
	constexpr U32 I = Center+1;
	const auto* S = F.Surface.Pixels.data()+8*I;
	const double X = double(L.Position.X)-Shifted.Position.X-std::bit_cast<float>(S[0]);
	const double Y = double(L.Position.Y)-Shifted.Position.Y-std::bit_cast<float>(S[1]);
	const double Z = double(L.Position.Z)-Shifted.Position.Z-std::bit_cast<float>(S[2]);
	const double R2 = X*X+Y*Y+Z*Z;
	const double E = L.Intensity*Z*Square(1-Square(R2/Square(L.Radius)))/(R2*std::sqrt(R2));
	MAHO_TEST_CHECK(Context,D.Lit==1 && D.Contributions==1 && E>0 &&
		Near(D.Terms[8*I+4],E) && Near(D.Pixels[4*I],E));
	F.Close(Context);
}

void Facing(Test::FCaseContext& Context)
{
	FDevice F;
	F.Sequence = 27;
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,1,Sheet(),true,2),F.Error);
	F.Sources = {Lamp(1)};
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Plane(0,Leaf,2),Plane(1,Opaque,4)}},Camera),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(F.Pixels) && F.Surface.Masked==32 && F.Pixels.MaskRejected==32 &&
		D.Covered==64 && D.Lit>0 && D.Lit<32);
	for (U32 I=0; I<64; ++I)
	{
		const bool Front = I%8>=4;
		const double R2 = 1+Square(.5*(int(I%8)-3.5))+Square(.5*(int(I/8)-3.5));
		const double E = Front && R2<4?Square(1-Square(R2/4))/(R2*std::sqrt(R2)):0.;
		MAHO_TEST_CHECK(Context,bool(D.Pixels[4*I+3]&4)==Front && Near(D.Pixels[4*I],E));
	}
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(F.Depth,F.Receipt,true));
	auto A = Plane(0,TwoSided,2);
	A.Scale.Z = -1;
	F.Sources = {Lamp(0)};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{A}},Camera),F.Error);
	MAHO_TEST_CHECK(Context,D.BackFacing==64 && D.Mirrored==64 && D.Lit==64 &&
		(D.Pixels[3]&47)==41 && Near(D.Pixels[0],1) && std::bit_cast<float>(F.Surface.Pixels[5])==-1);
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(F.Depth,F.Receipt,true));
	A.Scale = {-2,2,1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{A}},Camera),F.Error);
	MAHO_TEST_CHECK(Context,!D.BackFacing && D.Mirrored==64 && D.Lit==64 &&
		(D.Pixels[3]&47)==43 && Near(D.Pixels[0],1));
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(F.Depth,F.Receipt,true));
	F.Close(Context);
}

void MissingNormal(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,0,Quad()),F.Error);
	F.Sources = {Lamp(0),Lamp(1,2)};
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	MAHO_TEST_CHECK(Context,F.Candidates.Hits>Area && D.Consumed==Area && !D.WithNormal && !D.Lit &&
		!D.DirectionalTests && !D.LocalTests && !D.Outside && !D.Overflow);
	for (U32 I=0; I<Area; ++I)
		MAHO_TEST_CHECK(Context,!D.Pixels[4*I] && !D.Pixels[4*I+1] && !D.Pixels[4*I+2] &&
			D.Pixels[4*I+3]==3 && D.Terms[8*I+3]==3 && !D.Terms[8*I+7]);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,!D.Covered && Filled(D.Terms,0) && Filled(D.Pixels,0));
	F.Close(Context);
}

void Domain(Test::FCaseContext& Context)
{
	// The center is two metres away. On the 1/256 raster the two
	// projected x endpoints round to -102 and +47 relative to the
	// center. The depth receiver is ~5 mm nearer and misses a 3 mm light.
	auto Mesh = Sheet();
	auto& C = Mesh.Clusters.front();
	for (auto& V : C.Vertices) V.Position.Z = -.75f*V.Position.X;
	C.Bounds = GeometryBuilder::Detail::Measure(C);
	Mesh.Nodes[0].LodCenter = C.Bounds.Center;
	Mesh.Nodes[0].LodRadius = C.Bounds.Radius;
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,1,Mesh),F.Error);
	auto A = Plane(0,Opaque,2);
	A.Scale = {1,1,1};
	auto V = Eye;
	V.Width = V.Height = 1;
	auto L = Lamp(1);
	L.Position.Z = 1.f/512;
	L.Radius = 3.f/1024;
	L.Intensity = L.Position.Z*L.Position.Z;
	F.Sources = {L,Lamp(1,2)};
	F.Sources.back().Position.X = 100;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{A}},V),F.Error);
	const auto& D = F.Value;
	MAHO_TEST_CHECK(Context,F.Candidates.Local==1 && F.Candidates.Rejected==1 &&
		!F.Candidates.TileCandidates && !F.Candidates.Hits && D.Outside==1 && !D.Overflow &&
		D.LocalTests==2 && D.Contributions==1 && D.Lit==1 && (D.Pixels[3]&256) &&
		Near(D.Pixels[0],Square(1-Square(4./9.))));
	F.Close(Context);
}

void Overflow(Test::FCaseContext& Context)
{
	FDevice F;
	constexpr U32 CountLocal = 65;
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,CountLocal),F.Error);
	F.Sources = {Lamp(0),Lamp(4,2)};
	for (U32 I=0; I<CountLocal; ++I)
	{
		auto& L = F.Sources.emplace_back(Lamp(1,I+3));
		L.Radius = 4;
		L.Intensity = I?1.f/1024:65536.f;
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE(Context,!D.Overflow && D.LocalTests==Area*CountLocal && D.Contributions==Area*(1+CountLocal) &&
		Near(D.Terms[8*Center+4],(65536+64./1024)*Square(1-Square(1./16))));
	const auto Reference = D.Terms;
	for (U32 Limit : {CountLocal-1,0u})
	{
		MAHO_TEST_REQUIRE(Context,F.Grid->Close());
		MAHO_TEST_REQUIRE_MSG(Context,F.Grid->Initialize(Area,MaxLights,Limit,true,F.Error),F.Error);
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
		MAHO_TEST_CHECK(Context,F.Candidates.OverflowTiles==4 && D.Overflow>0 && D.Overflow+D.Outside==Area &&
			D.LocalTests==CountLocal*Area && D.Contributions==(1+CountLocal)*Area && !F.Work.Lights.UploadedBytes);
		for (U32 I=0; I<Area; ++I)
		{
			const auto* T = D.Terms.data()+I*8;
			const auto* P = D.Pixels.data()+I*4;
			MAHO_TEST_CHECK(Context,T[7]==1+CountLocal && (T[3]&768) && T[3]==P[3] &&
				Near(T[4],std::bit_cast<float>(Reference[I*8+4])) && Near(P[0],1.+std::bit_cast<float>(T[4])));
		}
	}
	F.Close(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context),F.Error);
	F.Sources = {Lamp(0)};
	const FBatch Still{Session,false,{}};
	for (auto A : {EAlter::Depth,EAlter::Grid,EAlter::Surface,EAlter::Light,EAlter::Camera})
	{
		F.Alter = A;
		MAHO_TEST_CHECK(Context,!F.Submit(Initial(),Eye) && !F.Recorded);
	}
	F.Alter = EAlter::None;
	MAHO_TEST_CHECK(Context,!F.Submit(Initial(),Eye,EMode::Reject) && F.Recorded);
	const auto Rejected = F.Work.Direct;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Initial(),Eye)==1,F.Error);
	const auto Old = F.Work;
	const auto First = F.Frame;
	const auto Ticket = F.Depth;
	const auto Receipt = F.Receipt;
	const auto& D = F.Value;
	F.Sources[0].Intensity = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!F.Direct->Ready(Rejected) && !F.Direct->Matches(Old.Direct,F.Receipt) &&
		!D.Lit && D.Revision==Old.Direct.Revision+1);
	auto Stale = Old.Direct;
	++Stale.Revision;
	MAHO_TEST_CHECK(Context,!F.Direct->Ready(Stale) && !F.Direct->Consume(Stale,F.Value,F.Error));
	Stale = Old.Direct;
	Stale.Pixels = Stale.Terms;
	MAHO_TEST_CHECK(Context,!F.Direct->Ready(Stale) && !F.Direct->Matches(Stale,Receipt));
	MAHO_TEST_REQUIRE_MSG(Context,F.ReadAll(First,Ticket,Old,Receipt),F.Error);
	MAHO_TEST_CHECK(Context,D.Lit==Area && D.Revision==Rejected.Revision && !F.Direct->Ready(Old.Direct) &&
		!F.Direct->Consume(Old.Direct,F.Value,F.Error));
	// An unrepresentable product invalidates the entire result. Never
	// clamp it to a plausible illumination or publish stale terms.
	F.Sources[0].Intensity = (std::numeric_limits<float>::max)();
	F.Sources[0].Color = {2,1,0};
	MAHO_TEST_CHECK(Context,!F.Run() && (D.Fault&64) && !F.Direct->Ready(F.Work.Direct));
	F.Sources[0] = Lamp(0);
	MAHO_TEST_CHECK(Context,!F.Run({Session,false,{Plane(1,Opaque,3)}}) && F.Result.Overflow &&
		F.Pixels.Fault && F.Surface.Fault && F.Candidates.Fault && (D.Fault&1));
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	MAHO_TEST_CHECK(Context,D.Lit==Area && !D.Fault && F.Work.Direct.ReadbackBytes==128+48*Area);
	MAHO_TEST_REQUIRE(Context,F.Direct->Close());
	MAHO_TEST_CHECK(Context,!F.Direct->Initialize(0,true,F.Error) &&
		!F.Direct->Initialize(4194305,true,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Direct->Initialize(Area,false,F.Error),F.Error);
	MAHO_TEST_CHECK(Context,!F.Submit(Still,Eye) && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Still,Eye,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,F.Work.Direct.ReadbackBytes==128 && D.Lit==Area && D.Pixels.empty() && D.Terms.empty());
	F.Close(Context);
}
} // namespace

MAHO_TEST_CASE("DirectLighting.Units",Units)
MAHO_TEST_CASE("DirectLighting.Cones",Cones)
MAHO_TEST_CASE("DirectLighting.Radius",Radius)
MAHO_TEST_CASE("DirectLighting.Facing",Facing)
MAHO_TEST_CASE("DirectLighting.MissingNormal",MissingNormal)
MAHO_TEST_CASE("DirectLighting.Domain",Domain)
MAHO_TEST_CASE("DirectLighting.Overflow",Overflow)
MAHO_TEST_CASE("DirectLighting.Submission",Submission)
