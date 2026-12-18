/// Real-device GPAG -> camera traversal -> indirect hardware depth -> HZB.
/// Reference projections use an exact 90 degree square frustum, near 1,
/// far 5. The depth oracle is 5/(4*d)-1/4 (RenderViewCulling.md).
#include "DepthRasterDevice.h"

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::RasterSheet;
using namespace Maho::Test::DepthDevice;

void Boundaries(Test::FCaseContext& Context)
{
	constexpr FDepthLayout Invalid(0,1), Long(UINT32_MAX,1), Odd(5,3);
	static_assert(!Invalid.Count && Long.Count==32 && Long.Words==UINT32_MAX);
	static_assert(Odd.Count==3 && Odd.Words==9 && Odd.Levels[1].Offset==6 && Odd.Levels[2].Offset==8);
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	const auto& D = F.Pixels;
	for (const U32 W : {1u,9u,17u})
		for (const U32 H : {1u,7u,13u})
		{
			auto V = Camera;
			V.Width = W;
			V.Height = H;
			auto A = Plane(0,Opaque,2);
			A.Scale.X *= float(W)/float(H);
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A}},V),F.Error);
			MAHO_TEST_CHECK(Context,D.Accepted==W*H && D.Fragments==W*H && D.Faces==2 && D.Clusters==1 &&
				D.Arguments[0]==KDepthClusterIndices && D.Arguments[1]==1 && D.Depth.size()==W*H &&
				Filled(D.Depth,NearDepth) && CorrectPyramid(D));
			// Leave precisely the last column uncovered. The final clipped
			// block must include it, even when there is no second column.
			if (W==1) continue;
			A.Position.X = -2.f/float(H);
			A.Scale.X = 2.f*float(W-1)/float(H);
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},V),F.Error);
			MAHO_TEST_CHECK(Context,D.Accepted==(W-1)*H && CorrectPyramid(D) && D.Pyramid.back()==0);
			MAHO_TEST_REQUIRE(Context,D.Depth.size()==W*H);
			for (U32 I=0; I<W*H; ++I) MAHO_TEST_CHECK(Context,D.Depth[I]==(I%W==W-1?0:NearDepth));
		}
	for (const U32 H : {1u,17u})
	{
		auto V = Camera;
		V.Width = 1;
		V.Height = H;
		auto A = Plane(0,Opaque,2);
		if (H>1)
		{
			A.Scale.Y = 2.f*float(H-1)/float(H);
			A.Position.Y = 2.f/float(H);
		}
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},V),F.Error);
		MAHO_TEST_CHECK(Context,CorrectPyramid(D) && D.Depth.back()==(H==1?NearDepth:0u) &&
			D.Accepted==(H==1?1u:H-1));
	}
	// The far plane is a covered pixel whose device depth is exactly
	// zero. The furthest pyramid is zero for either case.
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{Plane(0,Opaque,5)}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Accepted==64 && Filled(D.Depth,1) && Filled(D.Pyramid,0));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,!D.Fragments && !D.Arguments[1] && !D.Faces && !D.Clusters &&
		Filled(D.Depth,0) && Filled(D.BackDepth,0) && Filled(D.MaskDepth,0) && Filled(D.Pyramid,0));
	F.Stop(Context);
}

void Coverage(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,2,7),F.Error);
	const auto& D = F.Pixels;
	auto A = Plane(0,Below,2);
	const auto B = Plane(1,Opaque,4);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A,B}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Fragments==128 && D.Masked==64 && D.MaskRejected==64 && D.Accepted==64 &&
		D.Samples.size()==7*KDepthSampleWords && !D.TextureRequests && Filled(D.Depth,RearDepth) &&
		Filled(D.MaskDepth,NearDepth) && CorrectPyramid(D));
	A.BindingSet = Equal;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Masked==64 && !D.MaskRejected && D.Accepted==128 &&
		Filled(D.Depth,NearDepth) && Filled(D.MaskDepth,0));
	A.BindingSet = Translucent;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	// Translucent surfaces never reach the opaque/masked visibility raster.
	MAHO_TEST_CHECK(Context,!D.Transparent && !D.Masked && D.Accepted==64 && Filled(D.Depth,RearDepth));
	// Mirroring X changes the projected order. Mirroring Z leaves XY
	// intact and inverts the front side of this sheet.
	A.BindingSet = Opaque;
	A.Scale.X = -2;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Accepted==128 && !D.BackRejected && Filled(D.Depth,NearDepth));
	A.Scale = {2,2,-1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Accepted==64 && D.BackRejected==64 &&
		Filled(D.Depth,RearDepth) && Filled(D.BackDepth,NearDepth));
	A.BindingSet = TwoSided;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Accepted==128 && !D.BackRejected && Filled(D.Depth,NearDepth));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{Plane(1,Opaque,2)}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Accepted==128 && Filled(D.Depth,NearDepth) && CorrectPyramid(D));
	F.Stop(Context);
}

void Clip(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	auto A = Plane(0,Opaque,2);
	A.Scale = {8,8,1};
	A.RotationEuler.Y = std::atan(2.f);
	// The tilted plane intersects a pixel ray (u,v,-1)*d at
	// d=2/(1-2u). Its vertices straddle the eye and both clip planes.
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A}}),F.Error);
	const auto& D = F.Pixels;
	MAHO_TEST_REQUIRE(Context,D.Depth.size()==64 && F.Result.Culling.Header[19]==1);
	MAHO_TEST_CHECK(Context,D.Fragments==24 && D.Accepted==24 && CorrectPyramid(D));
	// Project each depth clip line and snap it to the rasterizer's
	// reported subpixel grid before interpolating window depth. The
	// continuous ray alone would place the far edge at X=5.2 pixels.
	const auto Bits = GetRHIRasterCapabilities(F.Rhi).SubPixelPrecisionBits;
	MAHO_TEST_REQUIRE(Context,Bits>=4);
	const auto Grid = std::ldexp(1.0,static_cast<int>(Bits));
	const auto Edge = [Grid](double Distance)
	{
		const double U = (1-2/Distance)*0.5;
		return std::round((1+U)*Camera.Width*0.5*Grid)/Grid;
	};
	const auto Left = Edge(Camera.NearZ), Right = Edge(Camera.FarZ);
	for (U32 I=0; I<64; ++I)
	{
		const double X = double(I%8)+0.5;
		const double Z = (Right-X)/(Right-Left);
		if (Z<0 || Z>1) MAHO_TEST_CHECK(Context,!D.Depth[I]);
		else
		{
			const auto Actual = std::bit_cast<float>(D.Depth[I]-1);
			MAHO_TEST_CHECK_MSG(Context,D.Depth[I] && std::abs(Actual-Z)<2.e-6,
				std::format("Pixel ({},{}), expected {}, actual {} (0x{:08x})",I%8,I/8,Z,Actual,D.Depth[I]-1));
		}
	}
	F.Stop(Context);
}

void Mask(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true),F.Error);
	const auto& D = F.Pixels;
	for (const bool Mirror : {false,true})
	{
		auto A = Plane(0,Leaf,2);
		if (Mirror) A.Scale.X = -2;
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A,Plane(1,Opaque,4)}}),F.Error);
		MAHO_TEST_REQUIRE(Context,D.Depth.size()==64 && D.MaskDepth.size()==64 &&
			D.Samples.size()==64*KDepthSampleWords && F.Feedback.Feedback.size()==1);
		const auto& T = F.Feedback.Feedback.front();
		MAHO_TEST_CHECK(Context,D.Fragments==128 && D.Accepted==96 && D.Masked==64 &&
			D.MaskRejected==32 && D.TextureSamples==64 && D.TextureRequests==64 && CorrectPyramid(D));
		MAHO_TEST_CHECK(Context,F.Result.TextureSamples==6 && T.Page==1 && T.Hits==64 && T.Requests==64 && !T.Misses);
		std::array<bool,64> Seen{};
		for (U32 I=0; I<64; ++I)
		{
			const auto* S = D.Samples.data()+I*KDepthSampleWords;
			const auto X = S[0], Y = S[1];
			MAHO_TEST_REQUIRE(Context,X<8 && Y<8 && S[2]<F.Result.Valid);
			const auto Index = Y*8+X;
			const U32 SourceX = Mirror?7-X:X;
			const bool Pass = SourceX>=4;
			const U32 Flags = 1|4|8|16|(Pass?32u:0u)|(Mirror?64u:0u);
			const auto Value = [S](U32 K){return std::bit_cast<float>(S[K]);};
			MAHO_TEST_CHECK(Context,!Seen[Index] && F.Result.Tasks[S[2]*KVertexTaskWords+3]==0 &&
				S[3]<2 && S[4]==Flags && S[5]==NearDepth-1 && !S[6] && S[7]==Leaf);
			Seen[Index] = true;
			MAHO_TEST_CHECK(Context,Value(8)==(float(SourceX)+0.5f)/8 && Value(9)==(float(Y)+0.5f)/8 &&
				Value(10)==(Mirror?-0.125f:0.125f) && Value(11)==0 && Value(12)==0 && Value(13)==0.125f);
			MAHO_TEST_CHECK(Context,Value(14)==(Pass?1.f:0.f) && Value(15)==0.5f && Value(16)==0 &&
				!S[17] && S[18]==1 && S[19]==1 && !S[20] && !S[21] && !S[22]);
			MAHO_TEST_CHECK(Context,D.Depth[Index]==(Pass?NearDepth:RearDepth) &&
				D.MaskDepth[Index]==(Pass?0:NearDepth));
		}
	}
	// Each 6x6 pixel spans 4/3 texels, so it reads two levels, including
	// the pixels rejected by the mask. Inspection still samples the vertex
	// prefetch level read-only; it does not feed the visible stream. The
	// production path counts the sealed tasks instead.
	auto Small = Camera;
	Small.Width = Small.Height = 6;
	const FBatch Pair{Session,true,{Plane(0,Leaf,2),Plane(1,Opaque,4)}};
	for (auto Mode : {FFixture::EMode::Inspect,FFixture::EMode::Production})
	{
		MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Pair,Small,Mode),F.Error);
		MAHO_TEST_REQUIRE(Context,D.TextureSamples==36 && D.TextureRequests==72 &&
			D.MaskRejected==18 && D.Accepted==54 && F.Feedback.Feedback.size()==2);
		for (const U32 Page : {1u,2u})
		{
			const auto& Rows = F.Feedback.Feedback;
			const auto It = std::ranges::find(Rows,Page,&TextureGpu::FFeedback::Page);
			MAHO_TEST_CHECK(Context,It!=Rows.end() && !It->Misses && It->Hits==It->Requests &&
				It->Requests==36u);
		}
		if (Mode==FFixture::EMode::Production)
		{
			MAHO_TEST_CHECK(Context,D.Samples.empty() && D.Depth.empty() && !D.SampleLimit);
			continue;
		}
		MAHO_TEST_REQUIRE(Context,D.Samples.size()==36*KDepthSampleWords && CorrectPyramid(D));
		const double Lod = std::log2(4.0/3);
		for (U32 I=0; I<36; ++I)
		{
			const auto* S = D.Samples.data()+I*KDepthSampleWords;
			const auto X = S[0];
			const double Alpha = X<2?0:X==2?Lod/6:X==3?1-Lod/6:1;
			MAHO_TEST_CHECK(Context,X<6 && S[1]<6 && std::abs(std::bit_cast<float>(S[14])-Alpha)<2.e-6 &&
				std::abs(std::bit_cast<float>(S[16])-Lod)<2.e-6 &&
				S[18]==1 && S[19]==1 && !S[20] && S[21]==2 && S[22]==2 && S[23]==1);
			MAHO_TEST_CHECK(Context,D.Depth[I]==(I%6>=3?NearDepth:RearDepth));
		}
	}
	F.Stop(Context);
}

void Submission(Test::FCaseContext& Context)
{
	using EMode = FFixture::EMode;
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1),F.Error);
	const FBatch Initial{Session,true,{Plane(0,Opaque,2)}}, Still{Session,false,{}};
	auto Large = Camera;
	Large.Width = 33;
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,Large) && !F.Recorded);
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,Camera,EMode::Stale) && !F.Recorded);
	MAHO_TEST_CHECK(Context,!F.Submit(Initial,Camera,EMode::Reject) && F.Recorded);
	const auto Rejected = F.Depth;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Initial)==1,F.Error);
	const auto First = F.Frame;
	const auto Ticket = F.Depth;
	const auto& D = F.Pixels;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{Plane(0,Opaque,4)}}),F.Error);
	MAHO_TEST_CHECK(Context,D.SceneSnapshot==2 && Filled(D.Depth,RearDepth) && !F.Raster->Ready(Rejected));
	auto Wrong = Ticket;
	++Wrong.SceneSnapshot;
	MAHO_TEST_CHECK(Context,!F.Raster->Ready(Wrong) && !F.Raster->Consume(Wrong,F.Pixels,F.Error));
	Wrong = Ticket;
	++Wrong.View;
	MAHO_TEST_CHECK(Context,!F.Raster->Ready(Wrong));
	MAHO_TEST_REQUIRE_MSG(Context,F.Finish(First,Ticket),F.Error);
	MAHO_TEST_CHECK(Context,D.SceneSnapshot==1 && Filled(D.Depth,NearDepth) && !F.Raster->Ready(Ticket));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Camera,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,D.Accepted==64 && F.Depth.ReadbackBytes==4*(KDepthHeaderWords+5) &&
		D.Depth.empty() && D.BackDepth.empty() && D.MaskDepth.empty() && D.Pyramid.empty() && D.Samples.empty());
	// Overflowing the upstream queue must produce a zero-instance draw
	// and retire both failed lanes, leaving no eligible partial feedback.
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{Plane(1,Opaque,2)}}),F.Error);
	MAHO_TEST_CHECK(Context,!F.Finish(F.Frame,F.Depth) && F.Result.Overflow==1 && D.Fault==1 &&
		!D.Arguments[1] && !D.Fragments && D.Depth.empty() && !F.Raster->Ready(F.Depth));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{}}),F.Error);
	MAHO_TEST_CHECK(Context,!D.Fault && !D.Fragments && Filled(D.Depth,0));
	MAHO_TEST_REQUIRE(Context,F.Raster->Close());
	MAHO_TEST_CHECK(Context,!F.Raster->Initialize(0,true,0,F.Error) &&
		!F.Raster->Initialize(64,false,1,F.Error) && !F.Raster->Initialize(UINT32_MAX,true,0,F.Error) &&
		!F.Raster->Initialize(64,true,UINT32_MAX,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.Raster->Initialize(64,false,0,F.Error),F.Error);
	MAHO_TEST_CHECK(Context,!F.Submit(Still) && !F.Recorded);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Camera,EMode::Production),F.Error);
	F.Stop(Context);
}

void Occlusion(Test::FCaseContext& Context)
{
	FFixture F;
	F.Sequence = Generation;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	const auto& D = F.Pixels;
	const FBatch Still{Session,false,{}};
	auto A = Plane(0,Opaque,2), B = Plane(1,Opaque,4);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A,B}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && !F.Depth.HistoryEpoch && D.HistoryPyramid.empty() &&
		D.MainTasks.size()==2 && !D.Matched && D.Accepted==128 && Filled(D.Depth,NearDepth));
	const auto First = F.Receipt;
	const auto Pyramid = D.Pyramid;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && F.Depth.HistoryEpoch==First.Epoch &&
		D.HistoryPyramid==Pyramid && D.Matched==2 && D.Culled==1 && D.Deferred==1 &&
		D.MainFaces==2 && D.CulledFaces==2 && !D.PostFaces && D.Accepted==64 && D.ReferenceHeader[22]==128);
	auto I = D.DeferredTasks[0];
	MAHO_TEST_CHECK(Context,F.Result.Tasks[I*KVertexTaskWords+3]==1 && D.Witnesses[I*16+1]==0 &&
		D.Witnesses[I*16+4]==3 && D.Witnesses[I*16+5]==3 &&
		D.Witnesses[I*16+6]>=RearDepth-1 && D.Witnesses[I*16+7]==NearDepth-1);
	// Move the occluder out of view. The only task was hidden in the
	// previous display, so only a genuine second draw can recover it.
	A.Position.X = 8;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && D.MainTasks.empty() && D.PostTasks.size()==1 &&
		D.PostFaces==2 && !D.Culled && !D.MainFaces && Filled(D.MainDepth,0) && Filled(D.MainPyramid,0) &&
		D.Accepted==64 && Filled(D.Depth,RearDepth));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && !D.Deferred && D.HistoryPyramid==D.Pyramid &&
		Filled(D.HistoryPyramid,RearDepth-1));
	// Moving an occluded instance to the same depth as its occluder
	// must use the old transform for prediction and retain equality.
	A.Position.X = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	B = Plane(1,Opaque,2);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{B}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && D.Matched==2 && D.Deferred==1 &&
		D.PostTasks.size()==1 && !D.Culled && D.Accepted==128);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && !D.Deferred && D.Accepted==128);
	// Restore the far instance then translate both eye and target.
	// The last two columns have no foreground in the new projection.
	B = Plane(1,Opaque,4);
	B.Scale.X = 8;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{B}}),F.Error);
	auto V = Camera;
	V.Position.X = V.Target.X = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,V),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.Deferred==1 && D.PostTasks.size()==1 && D.Accepted==112);
	for (I=0; I<64; ++I)
		MAHO_TEST_CHECK(Context,D.MainDepth[I]==(I%8>=6?0:NearDepth) &&
			D.Depth[I]==(I%8>=6?RearDepth:NearDepth));
	F.Stop(Context);
}

void OcclusionCoverage(Test::FCaseContext& Context)
{
	FFixture F;
	F.Sequence = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,true),F.Error);
	const auto& D = F.Pixels;
	const FBatch Still{Session,false,{}};
	// Keep a masked rear task behind an opaque front. The independent
	// all-task control evaluates 64 samples without feeding the VT stream.
	auto A = Plane(0,Opaque,2), B = Plane(1,Leaf,4);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A,B}}),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.Culled==1 && D.ReferenceHeader[23]==64 &&
		D.ReferenceHeader[24]==64 && !D.TextureSamples && !D.TextureRequests && F.Feedback.Feedback.empty());
	A.BindingSet = Leaf;
	A.Scale.X = -2;
	B.BindingSet = Opaque;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,B}}),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.Deferred==1 && D.PostTasks.size()==1 &&
		D.MaskRejected==32 && D.TextureSamples==64 && D.TextureRequests==64 && D.Accepted==96 &&
		F.Feedback.Feedback.size()==1 && F.Feedback.Feedback[0].Requests==64);
	for (U32 I=0; I<64; ++I)
		MAHO_TEST_CHECK(Context,D.MainDepth[I]==(I%8<4?NearDepth:0) && D.Depth[I]==(I%8<4?NearDepth:RearDepth));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && !D.Deferred && D.Accepted==96);
	A.BindingSet = Opaque;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	A.BindingSet = Translucent;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && !D.Transparent && D.PostTasks.size()==1 &&
		Filled(D.MainDepth,0) && Filled(D.Depth,RearDepth));
	F.Stop(Context);
}

void OcclusionEdges(Test::FCaseContext& Context)
{
	FFixture F;
	F.Sequence = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	const auto& D = F.Pixels;
	const FBatch Still{Session,false,{}};
	for (const U32 W : {1u,17u})
		for (const U32 H : {1u,13u})
		{
			auto V = Camera;
			V.Width = W;
			V.Height = H;
			auto A = Plane(0,Opaque,2), B = Plane(1,Opaque,4);
			A.Scale.X *= float(W)/float(H);
			B.Scale.X *= float(W)/float(H);
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A,B}},V),F.Error);
			MAHO_TEST_CHECK(Context,TemporalProducts(D) && !F.Depth.HistoryEpoch);
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,V),F.Error);
			MAHO_TEST_CHECK(Context,TemporalProducts(D) && D.Culled==1 && D.Accepted==W*H);
			// The odd end strip must participate in the post-pass query.
			if (W>1)
			{
				A.Scale.X = 2.f*float(W-1)/float(H);
				A.Position.X = -2.f/float(H);
			}
			else if (H>1)
			{
				A.Scale.Y = 2.f*float(H-1)/float(H);
				A.Position.Y = 2.f/float(H);
			}
			else A.Visible = false;
			MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}},V),F.Error);
			MAHO_TEST_CHECK(Context,TemporalProducts(D) && D.PostTasks.size()==1 && D.MainDepth.back()==0 &&
				D.MainPyramid.back()==0 && D.Depth.back()==RearDepth && D.Pyramid.back()==RearDepth-1);
		}
	auto A = Plane(0,Opaque,2), B = Plane(1,Opaque,4);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A,B}}),F.Error);
	B.Position.Z = 1;
	B.Scale.X = B.Scale.Y = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{B}}),F.Error);
	MAHO_TEST_REQUIRE(Context,TemporalProducts(D) && D.PostTasks.size()==1 &&
		Filled(D.Depth,std::bit_cast<U32>(1.f)+1));
	MAHO_TEST_CHECK(Context,D.Witnesses[D.PostTasks[0]*KDepthWitnessWords+8]==3);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && D.Matched==2 && D.Culled==1 && D.MainTasks.size()==1 &&
		D.Witnesses[D.MainTasks[0]*KDepthWitnessWords]==3);
	A.Visible = B.Visible = false;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,B}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && !D.Clusters && !D.Deferred && !D.Matched &&
		Filled(D.Pyramid,0) && Filled(D.Depth,0));
	F.Stop(Context);
}

void OcclusionHistory(Test::FCaseContext& Context)
{
	using EMode = FFixture::EMode;
	FFixture F;
	F.Sequence = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	const auto& D = F.Pixels;
	const FBatch Still{Session,false,{}};
	auto A = Plane(0,Opaque,2), B = Plane(1,Opaque,4);
	const FBatch Initial{Session,true,{A,B}};
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Initial),F.Error);
	const auto First = F.Receipt;
	const auto FirstSlot = F.Depth.OutputSlot;
	F.Sequence = 2;
	MAHO_TEST_REQUIRE(Context,!F.Submit(Still,Camera,EMode::Reject) && F.Recorded && !F.Depth.HistoryEpoch);
	const auto Rejected = F.Depth;
	F.Sequence = 1;
	// A failed cut cannot break a live sequence. Two outstanding
	// candidates may read the same published history, never each other.
	A.Position.X = 8;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{A}}),F.Error);
	const auto Earlier = F.Frame;
	const auto Ticket = F.Depth;
	const auto Receipt = F.Receipt;
	MAHO_TEST_CHECK(Context,Ticket.HistoryEpoch==First.Epoch && Ticket.HistorySlot==FirstSlot &&
		Ticket.OutputSlot!=FirstSlot && !F.Raster->Ready(Rejected) && !F.Raster->CanConfirm(Ticket,Receipt));
	A.Position.X = 0;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,F.Depth.HistorySlot==FirstSlot && F.Depth.OutputSlot!=Ticket.OutputSlot &&
		F.Depth.OutputSlot!=FirstSlot && F.Depth.HistoryEpoch==First.Epoch);
	// Later completion first. The unchanged rear can use the older
	// transform. The front moved since that history, so must draw now.
	MAHO_TEST_REQUIRE_MSG(Context,F.Finish(F.Frame,F.Depth),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && D.Matched==1 && D.Culled==1 && Filled(D.Depth,NearDepth));
	auto Bad = F.Receipt;
	++Bad.DeviceGeneration;
	MAHO_TEST_CHECK(Context,!F.Raster->Confirm(F.Depth,Bad,true) && !F.Raster->CanConfirm(F.Depth,Receipt));
	Bad = F.Receipt;
	++Bad.Slot;
	MAHO_TEST_CHECK(Context,!F.Raster->Confirm(F.Depth,Bad,true));
	auto Stale = F.Depth;
	++Stale.HistorySnapshot;
	MAHO_TEST_CHECK(Context,!F.Raster->Confirm(Stale,F.Receipt,true));
	const auto Later = F.Receipt;
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(F.Depth,Later,true) && !F.Raster->Confirm(F.Depth,Later,true));
	MAHO_TEST_REQUIRE_MSG(Context,F.Finish(Earlier,Ticket),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && D.PostTasks.size()==1 && Filled(D.Depth,RearDepth));
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(Ticket,Receipt,true));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Camera,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,F.Depth.HistoryEpoch==Later.Epoch && F.Depth.HistorySnapshot==3 && D.Culled==1 &&
		F.Depth.ReadbackBytes==4*(KDepthHeaderWords+15) && D.Depth.empty() && D.MainDepth.empty() &&
		D.MainPyramid.empty() && D.ReferenceDepth.empty() && D.HistoryPyramid.empty() && D.Witnesses.empty());
	const auto Good = F.Receipt;
	// Reject a valid individual result on behalf of another failed lane.
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Still) && F.Finish(F.Frame,F.Depth),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Raster->CanConfirm(F.Depth,F.Receipt) && F.Raster->Confirm(F.Depth,F.Receipt,false));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && F.Depth.HistoryEpoch==Good.Epoch && D.Culled==1);
	// A cut has to take effect at enqueue. A late confirmation from
	// the abandoned sequence may retire, but cannot resurrect it.
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Still),F.Error);
	const auto Abandoned = F.Frame;
	const auto Old = F.Depth;
	const auto OldReceipt = F.Receipt;
	++F.Sequence;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Still),F.Error);
	MAHO_TEST_CHECK(Context,!F.Depth.HistoryEpoch);
	MAHO_TEST_REQUIRE_MSG(Context,F.Finish(Abandoned,Old),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(Old,OldReceipt,true));
	MAHO_TEST_REQUIRE_MSG(Context,F.Finish(F.Frame,F.Depth),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(F.Depth,F.Receipt,false));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && !F.Depth.HistoryEpoch && !D.Matched);
	auto Other = Camera;
	++Other.View;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw(Still,Other),F.Error);
	MAHO_TEST_CHECK(Context,!F.Depth.HistoryEpoch && !D.Matched);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{}},Other),F.Error);
	MAHO_TEST_CHECK(Context,F.Depth.HistoryEpoch && !D.Clusters);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session+1,true,{A,B}},Other),F.Error);
	MAHO_TEST_CHECK(Context,!F.Depth.HistoryEpoch && !D.Matched);
	F.Stop(Context);
}

void OcclusionRetirement(Test::FCaseContext& Context)
{
	FFixture F;
	F.Sequence = 1;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context,false,1),F.Error);
	const auto& D = F.Pixels;
	auto A = Plane(0,Opaque,2);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,true,{A}}),F.Error);
	const auto Good = F.Receipt;
	auto B = Plane(1,Opaque,4);
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit({Session,false,{B}}),F.Error);
	MAHO_TEST_CHECK(Context,!F.Finish(F.Frame,F.Depth) && F.Result.Overflow==1 && D.Fault==1 &&
		!D.MainArguments[1] && !D.PostArguments[1] && !D.Fragments && !F.Raster->CanConfirm(F.Depth,F.Receipt) &&
		!F.Raster->Confirm(F.Depth,F.Receipt,true));
	MAHO_TEST_REQUIRE(Context,F.Raster->Confirm(F.Depth,F.Receipt,false));
	A.Removed = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && F.Depth.HistoryEpoch==Good.Epoch &&
		!D.Matched && !D.Deferred && Filled(D.Depth,RearDepth));
	A.Removed = false;
	A.EntityGeneration++;
	B.Removed = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{A,B}}),F.Error);
	MAHO_TEST_CHECK(Context,TemporalProducts(D) && F.Frame.Scene.Reused==1 && !D.Matched &&
		D.Witnesses.size()==KDepthWitnessWords && D.Witnesses[0]==2 && Filled(D.Depth,NearDepth));
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Matched==1);
	MAHO_TEST_REQUIRE(Context,F.Raster->Close());
	MAHO_TEST_CHECK(Context,!F.Raster->Initialize(64,true,0,F.Error,KVertexCapacity+1));
	MAHO_TEST_REQUIRE_MSG(Context,F.Raster->Initialize(64,false,0,F.Error,1),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Draw({Session,false,{}},Camera,FFixture::EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,!F.Depth.HistoryEpoch && !D.Matched && D.Accepted==64);
	F.Stop(Context);
}

bool Empty(const FRHIRasterCapabilities& C)
{
	return !C.bVertexPipelineStoresAndAtomics && !C.bFragmentStoresAndAtomics &&
		!C.bSingleSampleNoAttachments && !C.MaxRasterWidth && !C.MaxRasterHeight && !C.SubPixelPrecisionBits;
}

void Capabilities(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE_MSG(Context,F.Start(Context),F.Error);
	const auto C = GetRHIRasterCapabilities();
	MAHO_TEST_CHECK(Context,C.bVertexPipelineStoresAndAtomics && C.bFragmentStoresAndAtomics &&
		F.Rhi->GetCapabilities().bShaderBufferInt64Atomics &&
		C.bSingleSampleNoAttachments && C.MaxRasterWidth && C.MaxRasterHeight && C.SubPixelPrecisionBits>=4 &&
		Empty(GetRHIRasterCapabilities(nullptr)));
	std::vector<U32> VS, FS;
	FProgramKey Key;
	auto* Library = GetShaderProgramLibrary();
	MAHO_TEST_REQUIRE_MSG(Context,Library->AcquireProgramForDevice(FProgramId::FromName("GpuScene.Depth.Vertex"),
		EShaderStageType::Vertex,{},VS,&Key,&F.Error) &&
		Library->AcquireProgramForDevice(FProgramId::FromName("GpuScene.Depth.Fragment"),
		EShaderStageType::Fragment,{},FS,&Key,&F.Error),F.Error);
	FRHIGraphicsPipelineDesc Desc;
	Desc.VertexSpirv = VS;
	Desc.FragmentSpirv = FS;
	Desc.ColorFormat = Desc.DepthFormat = ERHIFormat::Unknown;
	Desc.bDepthTest = Desc.bDepthWrite = false;
	Desc.DepthCompareOp = ERHICompareOp::Always;
	Desc.CullMode = ERHICullMode::None;
	Desc.StorageBufferBindingCount = 6;
	Desc.PushConstantBytes = KDepthPushBytes;
	F.Rhi->BeginPSORecording();
	const auto Pipe = F.Rhi->CreateGraphicsPipeline(Desc);
	MAHO_TEST_REQUIRE(Context,Pipe.IsValid());
	F.Rhi->DestroyPipeline(Pipe);
	F.Rhi->EndPSORecording();
	std::vector<FPSOKey> Keys;
	MAHO_TEST_CHECK(Context,F.Rhi->GetPSOKeySet(Keys) && Keys.size()==1 && Keys[0]==MakeGraphicsPipelineStateKey(Desc));
	const auto Cached = F.Render->GetOrCreateGraphicsPipeline(Desc);
	MAHO_TEST_CHECK(Context,Cached.IsValid() && F.Render->GetOrCreateGraphicsPipeline(Desc)==Cached);
	const auto Reject = [&](const FRHIGraphicsPipelineDesc& Bad)
	{
		auto Handle = F.Rhi->CreateGraphicsPipeline(Bad);
		if (Handle.IsValid()) F.Rhi->DestroyPipeline(Handle);
		MAHO_TEST_CHECK(Context,!Handle.IsValid() && !F.Rhi->RegisterPrewarmGraphicsPipelines(std::span(&Bad,1)) &&
			!F.Render->GetOrCreateGraphicsPipeline(Bad).IsValid());
	};
	auto Bad = Desc;
	Bad.bDepthTest = true;
	Reject(Bad);
	Bad = Desc;
	Bad.bDepthWrite = true;
	Reject(Bad);
	Bad = Desc;
	Bad.bDepthBias = true;
	Reject(Bad);
	Bad = Desc;
	Bad.bAlphaBlend = true;
	Reject(Bad);
	Bad = Desc;
	Bad.BlendMode = ERHIBlendModeType::Additive;
	Reject(Bad);
	Bad = Desc;
	Bad.StorageBufferBindingCount = 0;
	Reject(Bad);
	Bad.StorageBufferBindingCount = KMaxStorageBufferBindings+1;
	Reject(Bad);
	Bad = Desc;
	Bad.FragmentSpirv = {};
	Reject(Bad);
	Bad = Desc;
	constexpr std::array Extra{ERHIFormat::R8G8B8A8_UNorm};
	Bad.ExtraColorFormats = Extra;
	Reject(Bad);
	MAHO_TEST_CHECK(Context,F.Rhi->RegisterPrewarmGraphicsPipelines(std::span(&Desc,1))==1 &&
		F.Rhi->EnablePipelinePrewarm({1}) && F.Rhi->RunPipelinePrewarmBatch()==1);
	FRHIPipelinePrewarmStats Stats;
	F.Rhi->GetPipelinePrewarmStats(Stats);
	MAHO_TEST_CHECK(Context,Stats.bComplete && Stats.BuiltCount==1 && !Stats.SkippedCount && !Stats.FailedCount);
	F.Rhi->ResetPipelinePrewarm();
	F.Stop(Context);
	MAHO_TEST_CHECK(Context,Empty(GetRHIRasterCapabilities(F.Rhi)));
}
} // namespace

MAHO_TEST_CASE("DepthRaster.Boundaries",Boundaries)
MAHO_TEST_CASE("DepthRaster.Coverage",Coverage)
MAHO_TEST_CASE("DepthRaster.Clip",Clip)
MAHO_TEST_CASE("DepthRaster.Mask",Mask)
MAHO_TEST_CASE("DepthRaster.Submission",Submission)
MAHO_TEST_CASE("DepthRaster.Capabilities",Capabilities)
MAHO_TEST_CASE("DepthRaster.Occlusion",Occlusion)
MAHO_TEST_CASE("DepthRaster.OcclusionCoverage",OcclusionCoverage)
MAHO_TEST_CASE("DepthRaster.OcclusionEdges",OcclusionEdges)
MAHO_TEST_CASE("DepthRaster.OcclusionHistory",OcclusionHistory)
MAHO_TEST_CASE("DepthRaster.OcclusionRetirement",OcclusionRetirement)
