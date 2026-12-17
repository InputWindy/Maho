/// Exercise the real graph from GPAG through the shadowed light and sky.
/// The closed-form oracle in RenderSkyIrradiance.md is evaluated in double.
#include "DirectLightingDevice.h"

#include <numbers>

namespace
{
using namespace Maho::Test::DirectDevice;
constexpr double Pi = std::numbers::pi;
constexpr FSkySource Sky{(13ull<<32)+7,true,{.75f,0,.5f},{0,.25f,1},2};

bool Enable(FDevice& F,Test::FCaseContext& Context,const GH::FHierarchy& Mesh=Sheet(),
	bool Textured=false,U32 Capacity=1)
{
	F.ShadowCasters = true;
	F.Sky = Sky;
	return F.Enable(Context,2,Mesh,Textured,Capacity);
}

GH::FHierarchy NormalSheet(FVec3 Normal)
{
	auto Mesh = Sheet();
	for (auto& V : Mesh.Clusters[0].Vertices) V.Normal = Normal;
	return Mesh;
}

bool CheckPixels(const FDevice& F,U32 Covered)
{
	const auto& E = F.Environment;
	const auto& S = E.Sky;
	const auto& D = F.Value;
	const auto P = S.Parameters();
	if (E.Covered!=Covered || E.Version!=1 || E.Header[12]!=U32(S.Revision) ||
		E.Header[13]!=U32(S.Revision>>32) || E.Header[14]!=U32(S.Present) ||
		!std::equal(P.begin(),P.end(),E.Header.begin()+16) ||
		E.Irradiance.size()!=4ull*E.Width*E.Height ||
		F.Work.Indirect.ReadbackBytes!=128+32ull*E.Width*E.Height) return false;
	const double Upper[]{double(S.Color.X)*S.Intensity,double(S.Color.Y)*S.Intensity,double(S.Color.Z)*S.Intensity};
	const double Lower[]{S.Lower.X,S.Lower.Y,S.Lower.Z};
	U32 Lit{}, Both{};
	for (U32 I=0; I<E.Width*E.Height; ++I)
	{
		const auto* Surface = F.Surface.Pixels.data()+8*I;
		const auto* Direct = D.ShadowPixels.data()+4*I;
		const auto* Incident = E.Irradiance.data()+4*I;
		const auto* Result = E.Pixels.data()+4*I;
		const auto Flags = Surface[6]&47u;
		if (Incident[3]!=Flags || Result[3]!=Direct[3]) return false;
		const bool Evaluate = S.Present && (Flags&32);
		double Y{};
		if (Evaluate)
		{
			const double Nx = std::bit_cast<float>(Surface[3]);
			const double Ny = std::bit_cast<float>(Surface[4]);
			const double Nz = std::bit_cast<float>(Surface[5]);
			Y = (Flags&2?Ny:-Ny)/std::hypot(Nx,Ny,Nz);
		}
		bool Any{}, Sum{};
		for (U32 C=0; C<3; ++C)
		{
			const double Expected = Evaluate ? Pi*.5*((1+Y)*Upper[C]+(1-Y)*Lower[C]) : 0;
			const float DirectValue = std::bit_cast<float>(Direct[C]);
			const float SkyValue = std::bit_cast<float>(Incident[C]);
			if (!Near(Incident[C],Expected) || (!Expected && SkyValue!=0) ||
				std::bit_cast<float>(Result[C])!=DirectValue+SkyValue ||
				(!Flags && (Incident[C] || Result[C]))) return false;
			Any |= Expected>0;
			Sum |= Expected>0 || DirectValue>0;
		}
		Lit += Any;
		Both += Sum;
	}
	return Lit==E.IndirectLit && Both==E.CombinedLit;
}

void Hemisphere(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	const auto& E = F.Environment;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && E.IndirectLit==Area && !E.DirectLit &&
		E.Irradiance==E.Pixels && Near(E.Pixels[0],.75*Pi) && Near(E.Pixels[1],.125*Pi) && Near(E.Pixels[2],Pi));
	const auto Revision = E.Revision;
	auto& S = *F.Sky;
	S.Intensity = 0;
	++S.Revision;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && E.Revision==Revision && !E.Pixels[0] && Near(E.Pixels[2],.5*Pi));
	S.Lower = {};
	++S.Revision;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && E.Sky.Present && !E.IndirectLit && !E.CombinedLit);
	const auto Black = E.Pixels;
	S = {S.Revision+1};
	F.Sources = {Lamp(4)};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && !E.Sky.Present && E.Pixels==Black && F.Candidates.Sky==1);
	F.Close(Context);
}

void Facing(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,NormalSheet({0,1,0})),F.Error);
	auto A = Plane(0,TwoSided,2);
	const auto& E = F.Environment;
	for (float Z : {1.f,-1.f})
		for (float Y : {2.f,-2.f})
		{
			A.Scale = {3,Y,Z};
			MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{A}}),F.Error);
			const bool Upper = Y*Z>0;
			MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && F.Surface.BackFacing==(Z<0?Area:0) &&
				F.Surface.Mirrored==(Upper?0:Area) && Near(E.Pixels[0],Upper?1.5*Pi:0) &&
				Near(E.Pixels[1],Upper?0:.25*Pi) && Near(E.Pixels[2],Pi));
		}
	F.Close(Context);
}

void Pole(Test::FCaseContext& Context)
{
	// 1 - N.y rounds to zero in binary32. An intense opposite
	// hemisphere still contributes pi to the red channel at this angle.
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,NormalSheet({0,1,1.f/65536})),F.Error);
	*F.Sky = {1,true,{0,1,0},{0x1p34f,0,0},1};
	// The default sheet doubles only X and Y. Its inverse transpose
	// doubles the Z/Y normal ratio and quadruples the weak contribution.
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && Near(F.Environment.Pixels[0],4*Pi) &&
		Near(F.Environment.Pixels[1],Pi) && F.Surface.Pixels[5]==std::bit_cast<U32>(1.f/32768));
	auto A = Plane(0,Opaque,2);
	A.Scale.Z = 2;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && Near(F.Environment.Pixels[0],Pi) &&
		Near(F.Environment.Pixels[1],Pi) && F.Surface.Pixels[4]==std::bit_cast<U32>(1.f));
	A.Scale.Y *= -1;
	*F.Sky = {2,true,{0x1p34f,0,0},{0,1,0},1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && Near(F.Environment.Pixels[0],Pi) &&
		Near(F.Environment.Pixels[1],Pi));
	F.Close(Context);
}

void Mask(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,NormalSheet({0,1,0}),true,2),F.Error);
	auto A = Plane(0,Leaf,2), B = Plane(1,Opaque,4);
	B.Scale.Y *= -1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{A,B}},Camera),F.Error);
	const auto& E = F.Environment;
	MAHO_TEST_CHECK(Context,CheckPixels(F,64) && F.Surface.Masked==32 && F.Pixels.MaskRejected==32 &&
		F.Surface.Mirrored==32 && E.IndirectLit==64);
	for (U32 I=0; I<64; ++I)
	{
		const auto* P = E.Irradiance.data()+4*I;
		const bool LeafVisible = I%8>=4;
		MAHO_TEST_CHECK(Context,bool(P[3]&4)==LeafVisible && bool(P[3]&8)!=LeafVisible &&
			Near(P[0],LeafVisible?1.5*Pi:0) && Near(P[1],LeafVisible?0:.25*Pi));
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{A}},Camera),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,32) && E.IndirectLit==32 && E.ComposedPixels==64);
	F.Close(Context);
}

void MissingNormal(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,Quad()),F.Error);
	F.Sources = {Lamp(0)};
	const auto& E = F.Environment;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && !E.WithNormal && E.Consumed==Area &&
		!E.CombinedLit && !E.IndirectLit && E.Pixels[3]==3);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,0) && !E.Consumed && Filled(E.Pixels,0) && Filled(E.Irradiance,0));
	F.Close(Context);
}

void Composition(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,Sheet(),false,2),F.Error);
	auto L = Lamp(0);
	L.CastShadow = true;
	L.Direction = {-3,0,-1};
	L.Intensity = std::sqrt(10.f);
	L.Color = {1,0,0};
	F.Sources = {L};
	auto C = Plane(1,Opaque,1);
	C.Position.X = 3;
	const auto& E = F.Environment;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,true,{Plane(0,Opaque,2),C}}),F.Error);
	MAHO_TEST_REQUIRE(Context,CheckPixels(F,Area) && E.DirectLit && E.DirectLit<Area &&
		E.CombinedLit==Area && F.Value.ShadowHeader[17]==Area-E.DirectLit);
	const auto Before = E.Irradiance;
	for (U32 I=0; I<Area; ++I)
	{
		const bool Hit = std::abs(int(I%17)-8)<=4 && std::abs(int(I/17)-8)<=4;
		MAHO_TEST_CHECK(Context,Near(E.Pixels[4*I],(Hit?0.:1.)+.75*Pi));
	}
	C.Position.X += 4;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{C}}),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && E.DirectLit==Area && E.Irradiance==Before &&
		Near(E.Pixels[4*Center],1+.75*Pi));
	F.Sources.clear();
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && !E.DirectLit && E.Irradiance==Before && E.Pixels==Before);
	F.Close(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	for (auto Alter : {EAlter::Direct,EAlter::Receiver,EAlter::EyePosition})
	{
		F.Alter = Alter;
		MAHO_TEST_CHECK(Context,!F.Submit(Initial(),Eye) && !F.Recorded);
	}
	F.Alter = EAlter::None;
	MAHO_TEST_CHECK(Context,!F.Submit(Initial(),Eye,EMode::Reject) && F.Recorded);
	const auto Rejected = F.Work.Indirect;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Initial(),Eye),F.Error);
	const auto Old = F.Work;
	const auto Base = F.Frame;
	const auto Depth = F.Depth;
	const auto Receipt = F.Receipt;
	*F.Sky = {Sky.Revision+1};
	const auto& E = F.Environment;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && !E.Sky.Present && !E.IndirectLit &&
		E.Revision==Old.Indirect.Revision && !F.Indirect->Ready(Rejected) &&
		!F.Indirect->Matches(Old.Indirect,F.Receipt));
	for (unsigned Change=0; Change<3; ++Change)
	{
		auto Wrong = Old.Indirect;
		if (Change==0) ++Wrong.Sky.Revision;
		if (Change==1) Wrong.Sky.Lower.Y = 0;
		if (Change==2) Wrong.Pixels = Wrong.Irradiance;
		MAHO_TEST_CHECK(Context,!F.Indirect->Ready(Wrong) && !F.Indirect->Matches(Wrong,Receipt) &&
			!F.Indirect->Consume(Wrong,F.Environment,F.Error));
	}
	MAHO_TEST_REQUIRE_MSG(Context,F.ReadAll(Base,Depth,Old,Receipt),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && E.Sky==Sky && E.IndirectLit==Area &&
		!F.Indirect->Ready(Old.Indirect) && !F.Indirect->Consume(Old.Indirect,F.Environment,F.Error));
	MAHO_TEST_REQUIRE(Context,F.Indirect->Close());
	MAHO_TEST_CHECK(Context,!F.Indirect->Initialize(0,true,F.Error) &&
		!F.Indirect->Initialize(4194305,true,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Indirect->Initialize(Area,false,F.Error),F.Error);
	MAHO_TEST_CHECK(Context,!F.Submit(Initial(),Eye) && !F.Recorded);
	F.Close(Context);
}

void Production(Test::FCaseContext& Context)
{
	// Capture a downstream copy from the production graph. No inspection
	// data is requested from the lighting pass itself.
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	F.Sources = {Lamp(0)};
	PageStreaming::FPageTransferRing Ring;
	PageStreaming::FTransferTicket Ticket;
	constexpr U64 PlaneBytes = 16*Area;
	MAHO_TEST_REQUIRE(Context,Ring.Initialize(*F.Rhi,PageStreaming::ETransfer::Readback,{2,2,2*PlaneBytes}));
	++F.ConsumerPlan.Buffers;
	++F.ConsumerPlan.Passes;
	F.AfterLighting = [&](IRDGBuilder& G,std::size_t Slot,const FIndirectFrame& E)
	{
		U64 Offset{};
		return Ring.Open(Slot,Ticket) && Ring.Capture(Ticket,G,{E.Irradiance},PlaneBytes,Offset) && !Offset &&
			Ring.Capture(Ticket,G,{E.Pixels},PlaneBytes,Offset) && Offset==PlaneBytes && Ring.Record(Ticket,G);
	};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial(),Eye,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,F.Work.Indirect.ReadbackBytes==128 && F.Environment.Irradiance.empty() &&
		F.Environment.Pixels.empty() && F.Environment.CombinedLit==Area);
	std::array<U32,8*Area> Data{};
	MAHO_TEST_REQUIRE(Context,Ring.Ready(Ticket) && Ring.Read(Ticket,std::as_writable_bytes(std::span(Data))) &&
		Ring.Retire(Ticket) && Ring.Close());
	for (U32 I=0; I<Area; ++I)
	{
		const auto* A = Data.data()+4*I;
		const auto* B = A+4*Area;
		MAHO_TEST_CHECK(Context,Near(A[0],.75*Pi) && Near(A[1],.125*Pi) && Near(A[2],Pi) && A[3]==35 &&
			Near(B[0],1+.75*Pi) && Near(B[1],1+.125*Pi) && Near(B[2],1+Pi) && B[3]==35);
	}
	F.Close(Context);
}

void Fault(Test::FCaseContext& Context)
{
	FDevice F;
	F.Sequence = 43;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	for (const auto Bad : {FSkySource{},FSkySource{1,false,{1,0,0}},FSkySource{1,true,{}, {},-1},
		FSkySource{1,true,{std::numeric_limits<float>::infinity(),0,0}},
		FSkySource{1,true,{},{0,std::numeric_limits<float>::quiet_NaN(),0}}})
	{
		*F.Sky = Bad;
		MAHO_TEST_CHECK(Context,!F.Submit(Initial(),Eye) && !F.Recorded);
	}
	*F.Sky = Sky;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()) && F.Raster->Confirm(F.Depth,F.Receipt,true),F.Error);
	const auto Reject = [&](U32 Fault)
	{
		return !F.Run() && (F.Environment.Header[15]&Fault) && !F.Indirect->Ready(F.Work.Indirect) &&
			F.Raster->Confirm(F.Depth,F.Receipt,false);
	};
	constexpr float Max = (std::numeric_limits<float>::max)();
	*F.Sky = {Sky.Revision+1,true,{Max,0,0},{},2};
	MAHO_TEST_REQUIRE_MSG(Context,Reject(1),F.Error);
	*F.Sky = {Sky.Revision+2,true,{Max,0,0},{},1};
	MAHO_TEST_REQUIRE_MSG(Context,Reject(4),F.Error);
	*F.Sky = {Sky.Revision+3,true,{1.e38f,0,0},{1.e38f,0,0},1};
	F.Sources = {Lamp(0)};
	F.Sources[0].Intensity = 1.e38f;
	MAHO_TEST_REQUIRE_MSG(Context,Reject(32),F.Error);
	*F.Sky = Sky;
	F.Sky->Revision += 4;
	F.Sources.clear();
	MAHO_TEST_REQUIRE_MSG(Context,F.Run() && F.Raster->Confirm(F.Depth,F.Receipt,true),F.Error);
	MAHO_TEST_CHECK(Context,CheckPixels(F,Area) && F.Environment.IndirectLit==Area && !F.Environment.Fault);
	F.Close(Context);
}
} // namespace

MAHO_TEST_CASE("IndirectLighting.Hemisphere",Hemisphere)
MAHO_TEST_CASE("IndirectLighting.Facing",Facing)
MAHO_TEST_CASE("IndirectLighting.Pole",Pole)
MAHO_TEST_CASE("IndirectLighting.Mask",Mask)
MAHO_TEST_CASE("IndirectLighting.MissingNormal",MissingNormal)
MAHO_TEST_CASE("IndirectLighting.Composition",Composition)
MAHO_TEST_CASE("IndirectLighting.Submission",Submission)
MAHO_TEST_CASE("IndirectLighting.Production",Production)
MAHO_TEST_CASE("IndirectLighting.Fault",Fault)
