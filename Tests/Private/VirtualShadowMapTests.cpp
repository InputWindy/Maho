/// Directional VSM from a real GPAG sheet through the shared irradiance
/// consumer. The projector lies behind the eye and is absent from camera
/// work. The vertical light admits an exact world-space depth oracle.
#include "DirectLightingDevice.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <string>
#include <vector>

namespace
{
using namespace Maho::Test::DirectDevice;

FLight Sun()
{
	auto L = Lamp(0);
	L.CastShadow = true;
	L.Color = {1,0,0};
	return L;
}

FVsmBudget PointBudget(U32 Pages=32,U32 Clusters=3,bool Cache=false)
{
	FVsmBudget B{Pages,Clusters,0.0f,0.0f,EVsmFilterType::Point};
	B.StaticCache = Cache;
	return B;
}

FVsmBudget SmrtBudget(float SourceAngle=0.5357f,float NormalBias=0.0f,
	U32 Pages=32,U32 Clusters=3,U32 Rays=7,U32 Samples=8,
	float RayLengthScale=1.5f,float ExtrapolateMaxSlope=5.0f,float TexelDitherScale=2.0f,
	bool Cache=false)
{
	FVsmBudget B{};
	B.Pages = Pages;
	B.Clusters = Clusters;
	B.ResolutionLodBias = 0.0f;
	B.NormalBias = NormalBias;
	B.FilterType = EVsmFilterType::Smrt;
	B.SmrtRayCount = Rays;
	B.SmrtSamplesPerRay = Samples;
	B.SmrtRayLengthScale = RayLengthScale;
	B.SmrtExtrapolateMaxSlope = ExtrapolateMaxSlope;
	B.SmrtTexelDitherScale = TexelDitherScale;
	B.SmrtSourceAngleDegrees = SourceAngle;
	B.StaticCache = Cache;
	return B;
}

const U32* PixelRecord(const FDirectResult& D,U32 Pixel)
{
	const U32 Stride=KShadowPixelWords+ShadowMaskWords(D.HighWater)+ShadowFactorWords(D.HighWater);
	return D.Shadow.data()+ShadowWords(0,D.HighWater,true)+U64(Pixel)*Stride;
}

bool Requested(const FDirectResult& D,U32 Pixel,U32 Slot)
{
	return (PixelRecord(D,Pixel)[KShadowPixelWords+Slot/32]&(1u<<(Slot%32)))!=0u;
}

U32 Occlusion(const FDirectResult& D,U32 Pixel,U32 Slot)
{
	const U32 W=ShadowMaskWords(D.HighWater);
	const U32* P=PixelRecord(D,Pixel);
	return (P[KShadowPixelWords+W+Slot/2]>>(16u*(Slot%2)))&0xffffu;
}

FChange Blocker(EBindingType Type=Opaque)
{
	auto C = Plane(1,Type,1);
	C.Position.Z = 3;
	C.Scale = {1,3,1};
	return C;
}

FBatch Setup(FChange C=Blocker()) { return {Session,true,{Plane(0,Opaque,2),C}}; }

// The analytic coverage cases compare exact world-space occluders, so they
// deliberately select the single-texel filter with the geometric receiver.
bool Enable(FDevice& F,Test::FCaseContext& Context,bool Textured=false,FVsmBudget Budget=PointBudget())
{
	F.ShadowCasters = true;
	F.Vsm = Budget;
	F.Sources = {Sun()};
	auto Catalog3 = Catalog(Textured);
	Catalog3.Instances.push_back({Session,3});
	return F.Enable(Context,4,Sheet(),Textured,3,&Catalog3);
}

bool CheckPages(const FVsmReport& V)
{
	// W=+Z, U=-Y, V=+X. At a texel centre the receiver square is
	// [-2,2)^2 and the blocker is [-3,3) x [-1,1) in this basis.
	// Both depths are exactly representable. The two faces per sheet
	// must write each covered texel once even along the shared edge.
	const auto& H = V.Header;
	if (H[0]!=KVsmVersion || H[1] || !H[5] || H[6]!=H[7] || H[7]<4 || H[8]!=2 || H[9]!=2 ||
		H[10]!=4 || H[16] || H[17] || V.Meta.size()!=KVsmTableEnd ||
		V.Depth.size()!=U64(KVsmPoolSlices)*H[2]*KVsmPageWords)
		return false;
	constexpr U32 Side = KVsmPageSize, Dim = KVsmPagesPerAxis;
	U32 Pages{}, Writes{}, Levels{};
	for (U32 I=KVsmTableBase; I<KVsmTableEnd; ++I)
	{
		const auto Entry = V.Meta[I];
		if ((Entry&0xc0000000u)!=0xc0000000u) continue;
		const auto Page = Entry&0xfffffu;
		if (Page>=H[2]) return false;
		const U32 Ordinal = I-KVsmTableBase, Level = Ordinal/(Dim*Dim);
		const U32 X = Ordinal%Dim*Side, Y = Ordinal/Dim%Dim*Side;
		const auto* L = V.Meta.data()+KVsmHeaderWords+Level*KVsmLevelWords;
		const double Scale = std::ldexp(2048.,-int(H[33])-int(Level));
		if (std::bit_cast<float>(L[0])!=Scale || !Near(L[1],8192) || !Near(L[2],8192)) return false;
		Levels |= 1u<<Level;
		++Pages;
		for (U32 K=0; K<KVsmPageWords; ++K)
		{
			const double U = (X+K%Side+.5-8192)/Scale, B = (Y+K/Side+.5-8192)/Scale;
			const bool Receiver = std::abs(U)<2 && std::abs(B)<2;
			const bool Blocked = std::abs(U)<3 && std::abs(B)<1;
			Writes += U32(Receiver)+U32(Blocked);
			const U32 Expected = Blocked?0xbf800000u:Receiver?0x3fffffffu:0u;
			if (V.Depth[Page*KVsmPageWords+K]!=Expected) return false;
		}
	}
	return Pages==H[7] && Levels==H[5] && Writes==H[11];
}

bool UseBudget(FDevice& F,FVsmBudget Budget)
{
	return F.Direct && F.Direct->Close() && F.Direct->Initialize(Area,true,F.Error,MaxLights,Budget);
}

U32 VsmMapped(const FVsmReport& V,U32 Level,U32 X,U32 Y)
{
	const U32 Entry=V.Meta[KVsmTableBase+Level*KVsmPagesPerAxis*KVsmPagesPerAxis+
		Y*KVsmPagesPerAxis+X];
	return (Entry&0xc0000000u)==0xc0000000u ? (Entry&0xfffffu) : KInvalid;
}

FVec3 VsmAxisW(const FVsmReport& V)
{
	const U32* W=V.Meta.data()+30u;
	return {std::bit_cast<float>(W[0]),std::bit_cast<float>(W[1]),std::bit_cast<float>(W[2])};
}

float VsmEyeW(const FVsmReport& V,const FView& View)
{
	const FVec3 W=VsmAxisW(V);
	return View.Position.X*W.X+View.Position.Y*W.Y+View.Position.Z*W.Z;
}

float VsmEyeDelta(const FVsmReport& V,const FView& From,const FView& To)
{
	const FVec3 W=VsmAxisW(V);
	return (To.Position.X-From.Position.X)*W.X+(To.Position.Y-From.Position.Y)*W.Y+
		(To.Position.Z-From.Position.Z)*W.Z;
}

// A smaller caster placed at one side of the screen. The 17x17 view spans
// both virtual page columns of the coarse level, so an object that stays
// inside one half leaves the other half's cached pages untouched.
FChange SideCaster(U32 Id,float X,float HalfX,float HalfY,bool Dynamic)
{
	auto C = Blocker();
	C.Instance = Id;
	C.EntityIndex = Id+1;
	C.Position.X = X;
	C.Scale = {HalfX,HalfY,1};
	C.Dynamic = Dynamic;
	return C;
}

FBatch SceneWithStatic(const FChange& Static)
{
	FBatch B{Session,true,{}};
	B.Changes = {Plane(0,Opaque,2),Static};
	B.Changes[0].Scale = {4096,4096,1};
	return B;
}

FBatch SceneWithBoth(const FChange& Static,const FChange& Dynamic)
{
	FBatch B{Session,true,{}};
	B.Changes = {Plane(0,Opaque,2),Static,Dynamic};
	B.Changes[0].Scale = {4096,4096,1};
	return B;
}

bool IsBlocked(const FDirectResult& D,U32 Pixel)
{
	return Requested(D,Pixel,0) && Occlusion(D,Pixel,0)==65535u;
}

bool AnyPendingInvalidation(const FVsmReport& V)
{
	for (U32 P=0; P<V.Header[2]; ++P)
	{
		const U32 Flags = V.PageMeta[KVsmPageMetaHeaderWords+KVsmPageMetaPageWords*P];
		if ((Flags&(KVsmPageMetaInvDynamic|KVsmPageMetaInvStatic))!=0u) return true;
	}
	return false;
}

/// Run the cache-off per-frame redraw at the same scene state and view and
/// require byte-identical shadow visibility and lighting.
bool MatchesRedraw(Test::FCaseContext& Context,FDevice& F,const FBatch& Batch,const FView& View,
	const FDirectResult& Cached)
{
	if (!UseBudget(F,PointBudget(64,3,false)) || !F.Run(Batch,View))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==Cached.ShadowPixels &&
		F.Value.Pixels==Cached.Pixels);
	return true;
}

bool CacheSteady(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	if (!F.Run(Setup()))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto First = F.Value;
	const auto FirstDepth = F.Depth;
	MAHO_TEST_CHECK(Context,First.Vsm.Header[46]>0 && First.Vsm.Header[47]==0 &&
		First.Vsm.Header[52]>0 && First.Vsm.Header[52]==First.Vsm.Header[46]);
	if (!F.Run())
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Second = F.Value;
	MAHO_TEST_CHECK(Context,Second.Vsm.Header[47]>0 && Second.Vsm.Header[52]==0);
	MAHO_TEST_CHECK(Context,Second.Vsm.Header[7]==Second.Vsm.Header[47]+Second.Vsm.Header[49]);
	// A steady frame redraws neither layer and merges nothing.
	MAHO_TEST_CHECK(Context,Second.Vsm.Header[53]==0 && Second.Vsm.Header[57]==0 &&
		Second.Vsm.Header[58]==Second.Vsm.Header[47] && Second.Vsm.Header[60]==0);
	MAHO_TEST_CHECK(Context,Second.ShadowPixels==First.ShadowPixels &&
		Second.Pixels==First.Pixels);
	MAHO_TEST_CHECK(Context,F.Depth.SceneContentRevision==FirstDepth.SceneContentRevision &&
		F.Depth.GeometryContentRevision==FirstDepth.GeometryContentRevision &&
		F.Depth.TextureContentRevision==FirstDepth.TextureContentRevision);
	// The exact per-frame redraw must produce the same visibility.
	if (!UseBudget(F,PointBudget(64,3,false)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	if (!F.Run())
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==Second.ShadowPixels &&
		F.Value.Pixels==Second.Pixels);
	return true;
}

bool CacheScroll(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	// A receiver plane much larger than the one clipmap anchor radius keeps
	// the same depth distribution after the camera translates sideways.
	auto Large = Setup();
	Large.Changes[0].Scale = {4096,4096,1};
	if (!F.Run(Large))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Base = F.Value;
	const auto BaseVsm = F.Value.Vsm;
	U32 Level = KVsmLevels;
	for (U32 L=0; L<KVsmLevels && Level==KVsmLevels; ++L)
		for (U32 Y=0; Y<KVsmPagesPerAxis && Level==KVsmLevels; ++Y)
			for (U32 X=0; X<KVsmPagesPerAxis; ++X)
				if (VsmMapped(BaseVsm,L,X,Y)!=KInvalid) { Level=L; break; }
	MAHO_TEST_CHECK_MSG(Context,Level<KVsmLevels,"no cached clipmap level");
	if (Level>=KVsmLevels) return false;
	const int First = int(BaseVsm.Header[33]);
	const double Radius = std::ldexp(1.0,First+int(Level)+1);
	// The light V axis is +X. One whole anchor shift is 32 pages.
	auto MovedView = Eye;
	MovedView.Position.X += static_cast<float>(Radius);
	MovedView.Target.X += static_cast<float>(Radius);
	if (!F.Run(FBatch{Session,false,{}},MovedView))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto& MovedHeader = F.Value.Vsm.Header;
	const auto MovedVsm = F.Value.Vsm;
	MAHO_TEST_CHECK(Context,MovedHeader[1]==0 && MovedHeader[7]<=64);
	const auto Position = [](const FVsmReport& V)
	{
		std::vector<U32> P(V.Header[2],KInvalid);
		for (U32 L=0; L<KVsmLevels; ++L)
			for (U32 Y=0; Y<KVsmPagesPerAxis; ++Y)
				for (U32 X=0; X<KVsmPagesPerAxis; ++X)
				{
					const U32 Physical = VsmMapped(V,L,X,Y);
					if (Physical!=KInvalid) P[Physical] = (L<<16)|(Y<<8)|X;
				}
		return P;
	};
	const auto Before = Position(BaseVsm), After = Position(MovedVsm);
	U32 Relocated{}, Retained{};
	for (U32 P=0; P<Before.size() && P<After.size(); ++P)
		if (Before[P]!=KInvalid && After[P]!=KInvalid && (Before[P]>>16)==(After[P]>>16))
		{
			if (Before[P]!=After[P]) ++Relocated;
			else ++Retained;
		}
	// Whole pages keep their physical owners while the visible window is
	// translated; the exposed band is the only work that must be redrawn.
	MAHO_TEST_CHECK(Context,Relocated>0 && (Retained>0 || MovedHeader[49]>0));
	MAHO_TEST_CHECK(Context,MovedHeader[47]>0 || MovedHeader[49]>0);
	const auto Out = F.Value;
	if (!UseBudget(F,PointBudget(64,3,false)) || !F.Run(FBatch{Session,false,{}},MovedView))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==Out.ShadowPixels &&
		F.Value.Pixels==Out.Pixels);
	return true;
}

bool CacheInvalidations(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	// 1) Light direction changes its Light Revision.
	if (!UseBudget(F,PointBudget(64,3,true)) || !F.Run(Setup()))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	F.Sources[0].Direction = {-3,0,-1};
	if (!F.Run())
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto LightOut = F.Value;
	MAHO_TEST_CHECK(Context,LightOut.Vsm.Header[47]==0 && LightOut.Vsm.Header[52]>0);
	if (!UseBudget(F,PointBudget(64,3,false)) || !F.Run())
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==LightOut.ShadowPixels &&
		F.Value.Pixels==LightOut.Pixels);
	// 2) A real static caster move is a per-bounds local invalidation. Only
	// the pages under the old and new bounds are redrawn; the revision still
	// advances by exactly one and the image matches the per-frame redraw.
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(64,3,true)) || !F.Run(Setup()))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const U64 BeforeScene = F.Value.SceneContentRevision;
	auto Moved = Setup();
	Moved.Rebuild = false;
	Moved.Changes[1].Position.X += 0.25f;
	if (!F.Run(Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto SceneOut = F.Value;
	const auto SceneHeader = SceneOut.Vsm.Header;
	MAHO_TEST_CHECK(Context,SceneOut.SceneContentRevision==BeforeScene+1 &&
		(SceneHeader[45]&2u)==0u && SceneHeader[47]>0 && SceneHeader[52]==0 &&
		SceneHeader[53]>0 && SceneHeader[57]>0 && SceneHeader[59]>0 &&
		SceneHeader[60]==SceneHeader[57]);
	MAHO_TEST_CHECK(Context,SceneHeader[58]==SceneHeader[47]-(SceneHeader[53]-SceneHeader[52]));
	// The local path must select the same caster state as a full redraw.
	if (!UseBudget(F,PointBudget(64,3,false)) || !F.Run(Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==SceneOut.ShadowPixels &&
		F.Value.Pixels==SceneOut.Pixels);
	// 2b) An externally bumped SceneContentRevision has no matching scene
	// publication and cannot be covered by local records: invalidate the pool.
	if (!UseBudget(F,PointBudget(64,3,true)) || !F.Run(Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	F.Alter = EAlter::SceneContent;
	const bool TamperRun = F.Run(Moved);
	if (!TamperRun)
	{
		F.Alter = EAlter::None;
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Tampered = F.Value;
	F.Alter = EAlter::None;
	MAHO_TEST_CHECK(Context,(Tampered.Vsm.Header[45]&2u)!=0u &&
		Tampered.Vsm.Header[47]==0 && Tampered.Vsm.Header[52]>0);
	if (!UseBudget(F,PointBudget(64,3,false)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	F.Alter = EAlter::SceneContent;
	const bool TamperBaseRun = F.Run(Moved);
	F.Alter = EAlter::None;
	if (!TamperBaseRun)
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==Tampered.ShadowPixels &&
		F.Value.Pixels==Tampered.Pixels);
	// 3) A geometry page change advances GeometryContentRevision.
	if (!UseBudget(F,PointBudget(64,3,true)) || !F.Run(Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const U64 BeforeGeometry = F.Value.GeometryContentRevision;
	F.Alter = EAlter::GeometryContent;
	if (!F.Run(Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto GeometryOut = F.Value;
	F.Alter = EAlter::None;
	MAHO_TEST_CHECK(Context,GeometryOut.GeometryContentRevision!=BeforeGeometry &&
		GeometryOut.Vsm.Header[47]==0 && GeometryOut.Vsm.Header[52]>0);
	if (!UseBudget(F,PointBudget(64,3,false)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	F.Alter = EAlter::GeometryContent;
	const bool GeometryRun = F.Run(Moved);
	F.Alter = EAlter::None;
	if (!GeometryRun)
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==GeometryOut.ShadowPixels &&
		F.Value.Pixels==GeometryOut.Pixels);
	// 4) Projection change invalidates without a scene or light edit.
	if (!UseBudget(F,PointBudget(64,3,true)) || !F.Run(Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	auto Narrow = Eye;
	Narrow.FovYRadians *= 1.1f;
	if (!F.Run(Moved,Narrow))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto ProjectionOut = F.Value;
	MAHO_TEST_CHECK(Context,ProjectionOut.Vsm.Header[47]==0 &&
		ProjectionOut.Vsm.Header[52]>0);
	if (!UseBudget(F,PointBudget(64,3,false)) || !F.Run(Moved,Narrow))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==ProjectionOut.ShadowPixels &&
		F.Value.Pixels==ProjectionOut.Pixels);
	return true;
}

bool CacheRejection(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(64,3,true)) || !F.Run(Setup()))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,!F.Submit(FBatch{Session,false,{}},Eye,EMode::Reject) && F.Recorded);
	if (!F.Run())
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Out = F.Value;
	// The rejected graph never executed and must not seed cache history.
	MAHO_TEST_CHECK(Context,Out.Vsm.Header[47]==0 && Out.Vsm.Header[52]>0);
	if (!UseBudget(F,PointBudget(64,3,false)) || !F.Run())
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==Out.ShadowPixels &&
		F.Value.Pixels==Out.Pixels);
	return true;
}

bool CacheEviction(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	auto Large = Setup();
	Large.Changes[0].Scale = {4096,4096,1};
	if (!F.Run(Large))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const U32 Need = F.Value.Vsm.Header[6];
	MAHO_TEST_CHECK(Context,Need>0 && Need<=64);
	if (!Need || Need>64) return false;
	// Fill the pool exactly with the primary request set.
	if (!UseBudget(F,PointBudget(Need,3,true)) || !F.Run(Large))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto& Full = F.Value.Vsm.Header;
	MAHO_TEST_CHECK(Context,Full[1]==0 && Full[7]==Need && Full[52]==Need);
	if (!F.Run(FBatch{Session,false,{}}))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto& Repeat = F.Value.Vsm.Header;
	MAHO_TEST_CHECK(Context,Repeat[7]<=Need && Repeat[52]==0 && Repeat[47]==Need);
	const U32 Serial = Repeat[50];
	bool Aged{};
	for (U32 P=0; P<Need; ++P)
	{
		const U32* M = F.Value.Vsm.PageMeta.data()+KVsmPageMetaHeaderWords+
			KVsmPageMetaPageWords*P;
		if ((M[0]&KVsmPageMetaValid) && M[3]==Serial) Aged = true;
	}
	MAHO_TEST_CHECK(Context,Aged);
	// Translate the huge receiver plane by half an anchor. Its grid does not
	// snap, so the exposed pages require new owners while the old full pool
	// still holds only retained (least recently requested) pages to recycle.
	U32 Level = KVsmLevels;
	for (U32 L=0; L<KVsmLevels && Level==KVsmLevels; ++L)
		for (U32 Y=0; Y<KVsmPagesPerAxis && Level==KVsmLevels; ++Y)
			for (U32 X=0; X<KVsmPagesPerAxis; ++X)
				if (VsmMapped(F.Value.Vsm,L,X,Y)!=KInvalid) { Level=L; break; }
	MAHO_TEST_CHECK_MSG(Context,Level<KVsmLevels,"no cached clipmap level");
	if (Level>=KVsmLevels) return false;
	const double Radius = std::ldexp(1.0,int(Repeat[33])+int(Level)+1);
	auto View = Eye;
	View.Position.X += static_cast<float>(Radius*0.5);
	View.Target.X += static_cast<float>(Radius*0.5);
	if (!F.Run(FBatch{Session,false,{}},View))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto& Moved = F.Value.Vsm.Header;
	MAHO_TEST_CHECK(Context,Moved[1]==0 && Moved[7]<=Need && Moved[52]<=Moved[46]);
	MAHO_TEST_CHECK(Context,Moved[48]>0 && Moved[52]>0);
	const auto Out = F.Value;
	if (!UseBudget(F,PointBudget(Need,3,false)) || !F.Run(FBatch{Session,false,{}},View))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.Pixels==Out.Pixels);
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==Out.ShadowPixels);
	return true;
}

bool CacheRoam(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	// A receiver much larger than the clipmap anchor radius keeps the same
	// world-anchored pages visible while the eye walks diagonally, so the
	// moved frame must reuse them instead of invalidating on the W change.
	auto Large = Setup();
	Large.Changes[0].Scale = {4096,4096,1};
	if (!F.Run(Large))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Base = F.Value;
	const U32 Origin = Base.Vsm.PageMeta[4];
	MAHO_TEST_CHECK(Context,Base.Vsm.Header[45]&2u);
	MAHO_TEST_CHECK(Context,Base.Vsm.Header[KVsmHeaderDepthDeltaW]==0u);
	MAHO_TEST_CHECK(Context,Origin==std::bit_cast<U32>(VsmEyeW(Base.Vsm,Eye)));
	// A stationary frame keeps both the anchor and the canonical +0 offset.
	if (!F.Run())
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.Vsm.Header[KVsmHeaderDepthDeltaW]==0u);
	MAHO_TEST_CHECK(Context,F.Value.Vsm.PageMeta[4]==Origin);
	// V, -U and W all move: the old W check would have rebuilt the pool.
	auto Moved = Eye;
	const FVec3 Walk{0.75f,0.5f,0.75f};
	Moved.Position += Walk;
	Moved.Target += Walk;
	if (!F.Run(FBatch{Session,false,{}},Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Cached = F.Value;
	const auto& H = Cached.Vsm.Header;
	MAHO_TEST_CHECK(Context,(H[45]&2u)==0u);
	MAHO_TEST_CHECK(Context,H[47]>0u);
	MAHO_TEST_CHECK(Context,Cached.Vsm.PageMeta[4]==Origin);
	MAHO_TEST_CHECK(Context,H[KVsmHeaderDepthDeltaW]==
		std::bit_cast<U32>(VsmEyeDelta(Cached.Vsm,Eye,Moved)));
	// The cached frame must match an exact per-frame redraw of the same view.
	if (!UseBudget(F,PointBudget(64,3,false)) ||
		!F.Run(FBatch{Session,false,{}},Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==Cached.ShadowPixels &&
		F.Value.Pixels==Cached.Pixels);
	return true;
}

bool CacheOriginGuard(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	// The guard test moves kilometres along W, so the receiver must stay
	// inside the camera far plane for every frame in this sequence.
	auto Roam = Eye;
	Roam.FarZ = 10000.0f;
	auto Large = Setup();
	Large.Changes[0].Scale = {4096,4096,1};
	if (!F.Run(Large,Roam))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Base = F.Value;
	const U32 BaseOrigin = Base.Vsm.PageMeta[4];
	auto Far = Roam;
	const FVec3 Jump{0.0f,0.0f,4097.0f};
	Far.Position += Jump;
	Far.Target += Jump;
	if (!F.Run(FBatch{Session,false,{}},Far))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto FarOut = F.Value;
	const auto& FarHeader = FarOut.Vsm.Header;
	MAHO_TEST_CHECK(Context,(FarHeader[45]&2u)!=0u);
	MAHO_TEST_CHECK(Context,FarHeader[47]==0u);
	MAHO_TEST_CHECK(Context,FarHeader[52]>0u);
	MAHO_TEST_CHECK(Context,FarHeader[KVsmHeaderDepthDeltaW]==0u);
	MAHO_TEST_CHECK(Context,FarOut.Vsm.PageMeta[4]==
		std::bit_cast<U32>(VsmEyeW(FarOut.Vsm,Far)));
	MAHO_TEST_CHECK(Context,FarOut.Vsm.PageMeta[4]!=BaseOrigin);
	// The guard must not change the image: compare to the per-frame redraw.
	if (!UseBudget(F,PointBudget(64,3,false)) || !F.Run(Large,Far))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==FarOut.ShadowPixels &&
		F.Value.Pixels==FarOut.Pixels);
	// Re-establish the cache at the new anchor, then make a small W move.
	if (!UseBudget(F,PointBudget(64,3,true)) || !F.Run(Large,Far))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Restored = F.Value;
	const U32 RestoredOrigin = Restored.Vsm.PageMeta[4];
	MAHO_TEST_CHECK(Context,(Restored.Vsm.Header[45]&2u)!=0u);
	MAHO_TEST_CHECK(Context,Restored.Vsm.Header[KVsmHeaderDepthDeltaW]==0u);
	MAHO_TEST_CHECK(Context,RestoredOrigin==
		std::bit_cast<U32>(VsmEyeW(Restored.Vsm,Far)));
	auto NearView = Far;
	const FVec3 Step{0.0f,0.0f,0.75f};
	NearView.Position += Step;
	NearView.Target += Step;
	if (!F.Run(FBatch{Session,false,{}},NearView))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto NearOut = F.Value;
	const auto& NearHeader = NearOut.Vsm.Header;
	MAHO_TEST_CHECK(Context,(NearHeader[45]&2u)==0u);
	MAHO_TEST_CHECK(Context,NearHeader[47]>0u);
	MAHO_TEST_CHECK(Context,NearOut.Vsm.PageMeta[4]==RestoredOrigin);
	MAHO_TEST_CHECK(Context,NearHeader[KVsmHeaderDepthDeltaW]==
		std::bit_cast<U32>(VsmEyeDelta(NearOut.Vsm,Far,NearView)));
	if (!UseBudget(F,PointBudget(64,3,false)) ||
		!F.Run(FBatch{Session,false,{}},NearView))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==NearOut.ShadowPixels &&
		F.Value.Pixels==NearOut.Pixels);
	return true;
}

bool CacheRoamSmrt(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,SmrtBudget(0.5357f,0.0f,64,3,7,8,1.5f,5.0f,2.0f,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	auto Large = Setup();
	Large.Changes[0].Scale = {4096,4096,1};
	if (!F.Run(Large))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Base = F.Value;
	const U32 Origin = Base.Vsm.PageMeta[4];
	MAHO_TEST_CHECK(Context,Base.Vsm.Header[KVsmHeaderDepthDeltaW]==0u);
	auto Moved = Eye;
	const FVec3 Walk{0.75f,0.5f,0.75f};
	Moved.Position += Walk;
	Moved.Target += Walk;
	if (!F.Run(FBatch{Session,false,{}},Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	const auto Cached = F.Value;
	const auto& H = Cached.Vsm.Header;
	MAHO_TEST_CHECK(Context,(H[45]&1u)!=0u && (H[45]&2u)==0u);
	MAHO_TEST_CHECK(Context,H[47]>0u);
	MAHO_TEST_CHECK(Context,Cached.Vsm.PageMeta[4]==Origin);
	MAHO_TEST_CHECK(Context,H[KVsmHeaderDepthDeltaW]==
		std::bit_cast<U32>(VsmEyeDelta(Cached.Vsm,Eye,Moved)));
	FVsmBudget Budget = SmrtBudget(0.5357f,0.0f,64,3,7,8,1.5f,5.0f,2.0f,true);
	Budget.StaticCache = false;
	if (!UseBudget(F,Budget) || !F.Run(FBatch{Session,false,{}},Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return false;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==Cached.ShadowPixels &&
		F.Value.Pixels==Cached.Pixels);
	return true;
}

void DynamicCacheIsolationBody(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	auto Base = SceneWithBoth(SideCaster(1,-1.2f,0.4f,1.5f,false),
		SideCaster(2,1.2f,0.4f,1.0f,true));
	if (!F.Run(Base))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto First = F.Value;
	MAHO_TEST_CHECK(Context,First.Vsm.Header[52]>0u &&
		First.Vsm.Header[53]==First.Vsm.Header[52] &&
		First.Vsm.Header[57]==First.Vsm.Header[52] && First.Vsm.Header[59]==0u &&
		First.Vsm.Header[60]==First.Vsm.Header[57]);
	// Only the dynamic caster moves. Its pages are dynamic dirty only: the
	// cached static pages are not cleared, culled or rasterized, and the
	// merge still runs once per dynamic dirty page.
	auto Moved = FBatch{Session,false,{}};
	Moved.Changes = {SideCaster(2,1.4f,0.4f,1.0f,true)};
	if (!F.Run(Moved))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto Cached = F.Value;
	const auto& H = Cached.Vsm.Header;
	MAHO_TEST_CHECK_MSG(Context,(H[45]&2u)==0u && H[52]==0u && H[47]>0u,
		std::format("h45={} h47={} h52={} scene={}",H[45],H[47],H[52],Cached.SceneContentRevision));
	MAHO_TEST_CHECK_MSG(Context,H[53]==0u && H[57]>0u && H[59]>0u &&
		H[60]==H[57] && H[58]==H[47],
		std::format("h53={} h57={} h58={} h59={} h60={} h47={} h49={} h45={} h46={} scene={}",
			H[53],H[57],H[58],H[59],H[60],H[47],H[49],H[45],H[46],Cached.SceneContentRevision));
	MatchesRedraw(Context,F,Moved,Eye,Cached);
}

void PerBoundsOldAndNewBody(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	// A) The dynamic caster jumps completely off its old footprint. Old
	// shadow pixels must recover light and the new footprint must block.
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	auto A = SceneWithBoth(SideCaster(1,-1.2f,0.4f,1.5f,false),
		SideCaster(2,0.8f,0.4f,1.0f,true));
	if (!F.Run(A))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto A1 = F.Value;
	auto Jump = FBatch{Session,false,{}};
	Jump.Changes = {SideCaster(2,1.8f,0.4f,1.0f,true)};
	if (!F.Run(Jump))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto A2 = F.Value;
	const auto& AH = A2.Vsm.Header;
	MAHO_TEST_CHECK(Context,(AH[45]&2u)==0u && AH[52]==0u && AH[53]==0u &&
		AH[57]>0u && AH[59]>0u && AH[58]>0u && AH[60]==AH[57]);
	U32 Gone{}, Fresh{};
	for (U32 I=0; I<Area; ++I)
	{
		const bool Before = IsBlocked(A1,I), After = IsBlocked(A2,I);
		if (Before && !After) ++Gone;
		if (!Before && After) ++Fresh;
	}
	MAHO_TEST_CHECK(Context,Gone>0u && Fresh>0u);
	MatchesRedraw(Context,F,Jump,Eye,A2);

	// B) Removing the dynamic caster removes its last shadow and keeps the
	// static layer untouched.
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	auto B = SceneWithBoth(SideCaster(1,-1.2f,0.4f,1.5f,false),
		SideCaster(2,1.2f,0.4f,1.0f,true));
	if (!F.Run(B))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto B1 = F.Value;
	auto Removed = SideCaster(2,1.2f,0.4f,1.0f,true);
	Removed.Removed = true;
	auto RemoveBatch = FBatch{Session,false,{Removed}};
	if (!F.Run(RemoveBatch))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto B2 = F.Value;
	const auto& BH = B2.Vsm.Header;
	MAHO_TEST_CHECK(Context,(BH[45]&2u)==0u && BH[52]==0u && BH[53]==0u &&
		BH[57]>0u && BH[59]>0u && BH[58]>0u && BH[60]==BH[57]);
	U32 RemovedShadow{};
	for (U32 I=0; I<Area; ++I)
		if (IsBlocked(B1,I) && !IsBlocked(B2,I)) ++RemovedShadow;
	MAHO_TEST_CHECK(Context,RemovedShadow>0u);
	MatchesRedraw(Context,F,RemoveBatch,Eye,B2);

	// C) A static<->dynamic switch invalidates both layers on both
	// footprints, so the old layer cannot keep a ghost.
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	if (!F.Run(SceneWithStatic(SideCaster(1,1.2f,0.4f,1.0f,false))))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto C0 = F.Value;
	auto ToDynamic = FBatch{Session,false,{SideCaster(1,1.2f,0.4f,1.0f,true)}};
	if (!F.Run(ToDynamic))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto C1 = F.Value;
	const auto& CH1 = C1.Vsm.Header;
	MAHO_TEST_CHECK(Context,(CH1[45]&2u)==0u && CH1[52]==0u && CH1[53]>0u &&
		CH1[57]>0u && CH1[59]>0u && CH1[60]==CH1[57]);
	MAHO_TEST_CHECK(Context,C1.ShadowPixels==C0.ShadowPixels && C1.Pixels==C0.Pixels);
	MatchesRedraw(Context,F,ToDynamic,Eye,C1);
	if (!UseBudget(F,PointBudget(64,3,true)) || !F.Run(ToDynamic))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto C2 = F.Value;
	auto ToStatic = FBatch{Session,false,{SideCaster(1,1.2f,0.4f,1.0f,false)}};
	if (!F.Run(ToStatic))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto C3 = F.Value;
	const auto& CH3 = C3.Vsm.Header;
	MAHO_TEST_CHECK(Context,(CH3[45]&2u)==0u && CH3[52]==0u && CH3[53]>0u &&
		CH3[57]>0u && CH3[59]>0u && CH3[60]==CH3[57]);
	MAHO_TEST_CHECK(Context,C3.ShadowPixels==C2.ShadowPixels && C3.Pixels==C2.Pixels);
	MatchesRedraw(Context,F,ToStatic,Eye,C3);

	// D) A local static caster move dirties only its old and new pages. The
	// opposite half of the screen keeps its static cache hit.
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	auto D = SceneWithBoth(SideCaster(1,-1.2f,0.4f,1.5f,false),
		SideCaster(2,1.2f,0.4f,1.0f,false));
	if (!F.Run(D))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	auto StaticMove = FBatch{Session,false,{SideCaster(1,-1.0f,0.4f,1.5f,false)}};
	if (!F.Run(StaticMove))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto D1 = F.Value;
	const auto& DH = D1.Vsm.Header;
	MAHO_TEST_CHECK(Context,(DH[45]&2u)==0u && DH[52]==0u && DH[53]>0u &&
		DH[57]>0u && DH[59]>0u && DH[58]>0u && DH[60]==DH[57] &&
		DH[53]<DH[47]);
	MAHO_TEST_CHECK(Context,DH[58]==DH[47]-(DH[53]-DH[52]));
	MatchesRedraw(Context,F,StaticMove,Eye,D1);

	// E) Deferred invalidation of a retained page. The caster moves while
	// the camera looks 64 m away (its old pages are retained, not requested),
	// then the camera returns: the old shadow must be gone, not a ghost.
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	auto E = SceneWithBoth(SideCaster(1,-1.2f,0.4f,1.5f,false),
		SideCaster(2,0.6f,0.4f,1.0f,true));
	if (!F.Run(E))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto E0 = F.Value;
	auto Far = Eye;
	Far.Position.X += 64.0f;
	Far.Target.X += 64.0f;
	auto Away = FBatch{Session,false,{SideCaster(2,1.4f,0.4f,1.0f,true)}};
	if (!F.Run(Away,Far))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto E1 = F.Value;
	MAHO_TEST_CHECK(Context,(E1.Vsm.Header[45]&2u)==0u && AnyPendingInvalidation(E1.Vsm));
	if (!F.Run(FBatch{Session,false,{}},Eye))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto E2 = F.Value;
	const auto& EH = E2.Vsm.Header;
	MAHO_TEST_CHECK(Context,(EH[45]&2u)==0u && EH[52]==0u && EH[53]==0u &&
		EH[57]>0u && EH[58]>0u && EH[59]==0u && !AnyPendingInvalidation(E2.Vsm));
	U32 Ghost{};
	for (U32 I=0; I<Area; ++I)
		if (IsBlocked(E0,I) && !IsBlocked(E2,I)) ++Ghost;
	MAHO_TEST_CHECK(Context,Ghost>0u);
	MatchesRedraw(Context,F,FBatch{Session,false,{}},Eye,E2);
}

void DynamicRoamCombinationBody(Test::FCaseContext& Context,FDevice& F)
{
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(64,3,true)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	auto Base = SceneWithBoth(SideCaster(1,-1.2f,0.4f,1.5f,false),
		SideCaster(2,1.2f,0.4f,1.0f,true));
	if (!F.Run(Base))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto First = F.Value;
	const U32 Origin = First.Vsm.PageMeta[4];
	MAHO_TEST_CHECK(Context,(First.Vsm.Header[45]&2u)!=0u);
	// Three-axis camera roam, including the light axis W, with a simultaneous
	// dynamic caster movement. The cache origin stays fixed and the static
	// layer is not redrawn; depthDeltaW carries the W translation.
	auto View = Eye;
	const FVec3 Walk{0.75f,0.5f,0.75f};
	View.Position += Walk;
	View.Target += Walk;
	auto Roam = FBatch{Session,false,{SideCaster(2,1.4f,0.4f,1.0f,true)}};
	if (!F.Run(Roam,View))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		return;
	}
	const auto Cached = F.Value;
	const auto& H = Cached.Vsm.Header;
	MAHO_TEST_CHECK(Context,(H[45]&2u)==0u && H[52]==0u && H[53]==0u &&
		H[57]>0u && H[59]>0u && H[58]>0u && H[60]==H[57]);
	MAHO_TEST_CHECK(Context,Cached.Vsm.PageMeta[4]==Origin);
	MAHO_TEST_CHECK(Context,H[KVsmHeaderDepthDeltaW]==
		std::bit_cast<U32>(VsmEyeDelta(Cached.Vsm,Eye,View)));
	MatchesRedraw(Context,F,Roam,View,Cached);
}


void DynamicCacheIsolation(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,false,PointBudget(64,3,true)),F.Error);
	DynamicCacheIsolationBody(Context,F);
	F.Close(Context);
}

void PerBoundsOldAndNew(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,false,PointBudget(64,3,true)),F.Error);
	PerBoundsOldAndNewBody(Context,F);
	F.Close(Context);
}

void DynamicRoamCombination(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,false,PointBudget(64,3,true)),F.Error);
	DynamicRoamCombinationBody(Context,F);
	F.Close(Context);
}
void Pages(Test::FCaseContext& Context)
{
	FDevice F;
	F.Sky = FSkySource{1,true,{.5f,.25f,1},{.5f,.25f,1},1};
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	auto Fill = Lamp(0,2);
	Fill.Color = {0,1,0};
	F.Sources.push_back(Fill);
	const auto& D = F.Value;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	MAHO_TEST_REQUIRE(Context,F.Result.Valid==1 && F.Pixels.Faces==2 && CheckPages(D.Vsm));
	MAHO_TEST_REQUIRE(Context,D.ShadowHeader[16]==Area && D.ShadowHeader[17]==9*17 && D.ShadowReport[24]==Area);
	const auto& E = F.Environment;
	const U32 W = ShadowMaskWords(D.HighWater), FactorWords = ShadowFactorWords(D.HighWater);
	const U32 Stride = KShadowPixelWords+W+FactorWords;
	for (U32 I=0; I<Area; ++I)
	{
		const bool Hit = std::abs(int(I%17)-8)<=4;
		const auto* P = D.Shadow.data()+ShadowWords(0,D.HighWater,true)+I*Stride;
		MAHO_TEST_CHECK(Context,P[KShadowPixelWords]==1 &&
			((P[KShadowPixelWords+W]>>(16u*(0u)))&0xffffu)==(Hit?65535u:0u) &&
			Near(D.Pixels[4*I],1) && Near(D.ShadowPixels[4*I],Hit?0:1) &&
			Near(D.ShadowPixels[4*I+1],1));
		for (U32 K=4*I; K<4*I+3; ++K)
			MAHO_TEST_CHECK(Context,E.Irradiance[K] && std::bit_cast<float>(E.Pixels[K])==
				std::bit_cast<float>(D.ShadowPixels[K])+std::bit_cast<float>(E.Irradiance[K]));
	}
	if (!(CacheSteady(Context,F) && CacheScroll(Context,F) && CacheInvalidations(Context,F) &&
		CacheRejection(Context,F) && CacheEviction(Context,F) && CacheRoam(Context,F) &&
		CacheRoamSmrt(Context,F) && CacheOriginGuard(Context,F)))
	{
		F.Close(Context);
		return;
	}
	// Dual-page static/dynamic cache and per-bounds invalidation in the same
	// device and case, so the registered CTest row exercises them.
	DynamicCacheIsolationBody(Context,F);
	PerBoundsOldAndNewBody(Context,F);
	DynamicRoamCombinationBody(Context,F);
	F.Close(Context);
}

void Coverage(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	const auto& D = F.Value;
	for (auto Type : {Opaque,TwoSided,Translucent,Equal,Below})
		for (float X : {1.f,-1.f})
			for (float Z : {1.f,-1.f})
			{
				auto C = Blocker(Type);
				C.Scale.X = X;
				C.Scale.Z = Z;
				MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(C)),F.Error);
				const bool Blocks = Type==TwoSided || ((Type==Opaque || Type==Equal) && Z>0);
				MAHO_TEST_CHECK(Context,D.ShadowHeader[17]==(Blocks?9u*17:0u) &&
					Near(D.ShadowPixels[4*Center],Blocks?0:1));
				const auto& H = D.Vsm.Header;
				if (Z>0 && (Type==Equal || Type==Below))
					MAHO_TEST_CHECK(Context,H[12] && H[13]==(Type==Below?H[12]:0u) && !H[14] && !H[15]);
			}
	// An oblique emitter exercises slope compensation on the receiver.
	F.Sources[0].Direction = {-3,0,-1};
	auto C = Plane(1,Opaque,1);
	C.Position.X = 3;
	C.Scale = {1,3,1};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(C)),F.Error);
	MAHO_TEST_CHECK(Context,D.ShadowHeader[17] && !D.ShadowPixels[4*Center] && F.Result.Valid==1);
	C.CastShadow = false;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{C}}),F.Error);
	MAHO_TEST_CHECK(Context,D.Vsm.Header[8]==1 && D.Pixels==D.ShadowPixels && !D.ShadowHeader[17]);
	F.Close(Context);
}

void Mask(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,true),F.Error);
	auto View = Eye;
	View.FovYRadians = 2*std::atan(.25f);
	auto C = Blocker(Leaf);
	const auto& D = F.Value;
	for (float X : {1.f,-1.f})
	{
		C.Scale.X = X;
		MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(C),View),F.Error);
		const auto& H = D.Vsm.Header;
		MAHO_TEST_REQUIRE(Context,H[12]>0 && H[12]==2*H[13] && H[14]==H[12] && H[15]==H[14]);
		MAHO_TEST_CHECK(Context,!F.Result.TextureSamples && !F.Pixels.TextureRequests && !F.Surface.TextureRequests &&
			F.Feedback.Feedback.size()==1 && F.Feedback.Feedback[0].Requests==H[15] &&
			F.Feedback.Feedback[0].Hits==H[15] && !F.Feedback.Feedback[0].Misses);
		for (U32 I=0; I<Area; ++I)
		{
			// At x=0 the half-open virtual page owns the positive
			// texel centre. Mirroring reverses only the UV gradient.
			MAHO_TEST_CHECK(Context,Near(D.ShadowPixels[4*I],((I%17>=8)==(X>0))?0:1));
		}
	}
	// A second, opaque layer on the light side of the eye projects
	// through every hole of the masked sheet.
	auto Back = Plane(2,Opaque,1);
	Back.Position.Z = 2.5f;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run({Session,false,{Back}},View),F.Error);
	MAHO_TEST_CHECK(Context,D.ShadowHeader[17]==Area && D.Vsm.Header[13] && !D.ShadowReport[24]);
	// A texture page arrival/eviction advances TextureContentRevision and
	// must invalidate the cached pages that sampled the alpha mask.
	F.Alter = EAlter::None;
	F.Sources = {Sun()};
	if (!UseBudget(F,PointBudget(32,3,true)) || !F.Run(Setup()))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		F.Close(Context);
		return;
	}
	const U64 BeforeTexture = F.Value.TextureContentRevision;
	F.Alter = EAlter::TextureContent;
	if (!F.Run(Setup()))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		F.Close(Context);
		return;
	}
	const auto TextureOut = F.Value;
	F.Alter = EAlter::None;
	MAHO_TEST_CHECK(Context,TextureOut.TextureContentRevision!=BeforeTexture &&
		TextureOut.Vsm.Header[47]==0 && TextureOut.Vsm.Header[52]>0);
	if (!UseBudget(F,PointBudget(32,3,false)))
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		F.Close(Context);
		return;
	}
	F.Alter = EAlter::TextureContent;
	const bool TextureRun = F.Run(Setup());
	F.Alter = EAlter::None;
	if (!TextureRun)
	{
		MAHO_TEST_CHECK_MSG(Context,false,F.Error);
		F.Close(Context);
		return;
	}
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels==TextureOut.ShadowPixels &&
		F.Value.Pixels==TextureOut.Pixels);
	F.Close(Context);
}

void Submission(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context),F.Error);
	const auto& D = F.Value;
	MAHO_TEST_CHECK(Context,!F.Submit(Setup(),Eye,EMode::Reject) && F.Recorded);
	const auto Rejected = F.Work.Direct;
	MAHO_TEST_REQUIRE_MSG(Context,F.Submit(Setup(),Eye),F.Error);
	const auto Old = F.Work;
	const auto Frame = F.Frame;
	const auto Ticket = F.Depth;
	const auto Receipt = F.Receipt;
	F.Sources.clear();
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(),F.Error);
	MAHO_TEST_CHECK(Context,!F.Direct->Ready(Rejected) && !F.Direct->Matches(Old.Direct,F.Receipt) &&
		!D.Vsm.Header[4] && !D.Vsm.Header[7] && !D.Vsm.Header[9] &&
		D.Vsm.Depth.size()==U64(KVsmPoolSlices)*D.Vsm.Header[2]*KVsmPageWords);
	auto Bad = Old.Direct;
	Bad.Vsm.Depth = Bad.Vsm.Meta;
	MAHO_TEST_CHECK(Context,!F.Direct->Ready(Bad) && !F.Direct->Matches(Bad,Receipt) &&
		!F.Direct->Consume(Bad,F.Value,F.Error));
	MAHO_TEST_REQUIRE_MSG(Context,F.ReadAll(Frame,Ticket,Old,Receipt),F.Error);
	MAHO_TEST_CHECK(Context,CheckPages(D.Vsm) && !F.Direct->Ready(Old.Direct));
	F.Sources = {Sun()};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup(),Eye,EMode::Production),F.Error);
	MAHO_TEST_CHECK(Context,F.Work.Direct.ReadbackBytes==384+F.Vsm.CaptureBytes(false) &&
		D.Vsm.Meta.empty() && D.Vsm.Depth.empty() && D.Vsm.Header[7] && D.ShadowHeader[17]==9*17);
	F.Close(Context);
}

void Budget(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,false,PointBudget(2,3)),F.Error);
	// Shift the receiver onto the junction of four fine pages sharing
	// a single parent. The second level receives the distant corners.
	auto B = Setup();
	auto View = Eye;
	for (auto& C : B.Changes) C.Position.X = C.Position.Y = 32;
	View.Position.X = View.Position.Y = View.Target.X = View.Target.Y = 32;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(B,View),F.Error);
	const auto& H = F.Value.Vsm.Header;
	MAHO_TEST_CHECK(Context,H[6]>H[7] && H[7]==2 && H[16]>0 && !H[17] &&
		F.Value.ShadowHeader[17]==9*17);
	// Four quadrants at the common grid origin remain disjoint all
	// the way up. Two pages cannot serve every quadrant.
	MAHO_TEST_CHECK(Context,!F.Run(Setup()) && !F.Error.empty());
	MAHO_TEST_REQUIRE(Context,F.Direct->Close());
	for (FVsmBudget Invalid : {FVsmBudget{0,1},FVsmBudget{1,0},FVsmBudget{2049,1},FVsmBudget{1,UINT32_MAX}})
		MAHO_TEST_CHECK(Context,!F.Direct->Initialize(Area,true,F.Error,MaxLights,Invalid));
	MAHO_TEST_REQUIRE_MSG(Context,F.Direct->Initialize(Area,true,F.Error,MaxLights,PointBudget(32,1)),F.Error);
	MAHO_TEST_CHECK(Context,!F.Run(Setup()) && !F.Error.empty());
	MAHO_TEST_REQUIRE(Context,F.Direct->Close());
	MAHO_TEST_REQUIRE_MSG(Context,F.Direct->Initialize(Area,true,F.Error,MaxLights,PointBudget(32,3)),F.Error);
	// Unsupported projecting lights must never silently become visible.
	auto Second = Lamp(0,2);
	Second.CastShadow = true;
	F.Sources = {Sun(),Second};
	MAHO_TEST_CHECK(Context,!F.Run(Setup()) && !F.Error.empty());
	auto Local = Lamp(1,3);
	Local.CastShadow = true;
	F.Sources = {Local};
	MAHO_TEST_CHECK(Context,!F.Run(Setup()) && !F.Error.empty());
	F.Sources = {Sun()};
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	MAHO_TEST_CHECK(Context,CheckPages(F.Value.Vsm));
	F.Close(Context);
}

void SmrtPenumbra(Test::FCaseContext& Context)
{
	FDevice F;
	// A 20-degree full sun makes the penumbra several pixels wide at this
	// resolution while the blocker still keeps a full-shadow core.
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,false,SmrtBudget(20.0f)),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	const auto& D = F.Value;
	U32 Partial{}, Blocked{}, Lit{}, Requests{};
	for (U32 I=0; I<Area; ++I)
	{
		const bool Request = Requested(D,I,0);
		const U32 Value = Occlusion(D,I,0);
		if (!Request)
		{
			MAHO_TEST_CHECK(Context,Value==0u);
			continue;
		}
		++Requests;
		const float Unoccluded = std::bit_cast<float>(D.Pixels[4*I]);
		const float Visible = std::bit_cast<float>(D.ShadowPixels[4*I]);
		if (Value==65535u)
		{
			++Blocked;
			MAHO_TEST_CHECK(Context,Visible==0.0f);
		}
		else if (Value!=0u)
		{
			++Partial;
			const float Expected = Unoccluded*(1.0f-float(Value)/65535.0f);
			MAHO_TEST_CHECK(Context,Visible>0.0f && Visible<Unoccluded &&
				std::abs(Visible-Expected)<=1.e-4f*(1.0f+Unoccluded));
		}
		else
		{
			++Lit;
			MAHO_TEST_CHECK(Context,Visible==Unoccluded);
		}
	}
	// All three SMRT visibility regimes exist, every request is accounted for,
	// and the fully blocked count is exact and conserved.
	MAHO_TEST_CHECK(Context,Partial>0 && Blocked>0 && Lit>0 &&
		D.ShadowHeader[16]==Requests && D.ShadowHeader[17]==Blocked);
	const U64 Before = D.Header[30]+(U64(D.Header[31])<<32);
	const U64 After = D.ShadowReport[30]+(U64(D.ShadowReport[31])<<32);
	MAHO_TEST_CHECK(Context,After+D.ShadowHeader[17]==Before);
	MAHO_TEST_CHECK(Context,D.Vsm.Header[1]==0 && D.Vsm.Header[17]==0 && !D.ShadowHeader[15]);
	F.Close(Context);
}

void SmrtBoundary(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,false,SmrtBudget(0.5357f,0.0f,1,3)),F.Error);
	// The receiver sits just left of the V page boundary at world x=0, so its
	// footprint reaches into a page requested only by dilation. One physical
	// page serves the receiver through its parent while that neighbour stays
	// invalid: GetMappedClipmapId starts in the coarse clipmap and every ray
	// sample must drop out instead of faulting or darkening.
	auto B = FBatch{Session,true,{Plane(0,Opaque,2)}};
	for (auto& C : B.Changes)
	{
		C.Position.X = -2;
		C.Position.Y = 16;
	}
	auto View = Eye;
	View.Position.X = View.Target.X = -2;
	View.Position.Y = View.Target.Y = 16;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(B,View),F.Error);
	const auto& D = F.Value;
	const auto& H = D.Vsm.Header;
	MAHO_TEST_CHECK(Context,!H[1] && !H[17] && H[7]==1 && H[16]>0 &&
		!D.ShadowHeader[15]);
	U32 Requests{};
	for (U32 I=0; I<Area; ++I)
	{
		if (!Requested(D,I,0)) continue;
		++Requests;
		MAHO_TEST_CHECK(Context,Occlusion(D,I,0)==0u);
	}
	MAHO_TEST_CHECK(Context,Requests>0 && D.ShadowHeader[16]==Requests && !D.ShadowHeader[17]);

	// The last column of the centre row is 0.47 texel left of the boundary.
	constexpr U32 Probe = 8*17+16;
	const auto* P = PixelRecord(D,Probe);
	const float Point[3] = {std::bit_cast<float>(P[0]),std::bit_cast<float>(P[1]),
		std::bit_cast<float>(P[2])};
	auto Axis = [&](U32 A,U32 K) { return std::bit_cast<float>(D.Vsm.Meta[24u+A*3u+K]); };
	auto Project = [&](U32 A) { return Point[0]*Axis(A,0)+Point[1]*Axis(A,1)+Point[2]*Axis(A,2); };
	const double Distance = std::sqrt(double(Point[0])*Point[0]+double(Point[1])*Point[1]+
		double(Point[2])*Point[2]);
	const U32 First = D.Vsm.Header[33];
	const float Bias = std::bit_cast<float>(D.Vsm.Meta[34]);
	const int Absolute = Distance>0.0?int(std::floor(std::log2(Distance)+double(Bias))):int(First);
	const U32 Level = U32((std::max)(Absolute-int(First),0));
	MAHO_TEST_REQUIRE(Context,Level<KVsmLevels);
	const U32* L = D.Vsm.Meta.data()+KVsmHeaderWords+Level*KVsmLevelWords;
	const float Scale = std::bit_cast<float>(L[0]);
	const float U = Project(0)*Scale+std::bit_cast<float>(L[1]);
	const float V = Project(1)*Scale+std::bit_cast<float>(L[2]);
	const U32 PageX = U32(U)/KVsmPagesPerAxis, PageY = U32(V)/KVsmPagesPerAxis;
	const U32 Base = KVsmTableBase+Level*KVsmPagesPerAxis*KVsmPagesPerAxis;
	const U32 CenterEntry = D.Vsm.Meta[Base+PageY*KVsmPagesPerAxis+PageX];
	const U32 NeighborEntry = D.Vsm.Meta[Base+(PageY+1u)*KVsmPagesPerAxis+PageX];
	MAHO_TEST_CHECK(Context,(CenterEntry&0x80000000u)!=0u && ((CenterEntry>>20u)&63u)>0u &&
		(NeighborEntry&0x80000000u)==0u);
	const float Texel = V-0.5f;
	MAHO_TEST_CHECK(Context,U32(std::floor(Texel))+2u>=(PageY+1u)*KVsmPageSize);
	F.Close(Context);
}

void SmrtParameters(Test::FCaseContext& Context)
{
	FDevice F;
	MAHO_TEST_REQUIRE_MSG(Context,Enable(F,Context,false,SmrtBudget()),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	const auto& D = F.Value;
	MAHO_TEST_CHECK(Context,D.Vsm.Meta.size()==KVsmTableEnd);
	MAHO_TEST_CHECK(Context,D.Vsm.Meta[38]==1u && D.Vsm.Meta[39]==7u && D.Vsm.Meta[40]==8u &&
		std::bit_cast<float>(D.Vsm.Meta[41])==1.5f &&
		std::bit_cast<float>(D.Vsm.Meta[42])==5.0f &&
		std::bit_cast<float>(D.Vsm.Meta[43])==2.0f &&
		std::bit_cast<float>(D.Vsm.Meta[44])==0.5357f);
	MAHO_TEST_CHECK(Context,D.Vsm.Meta[53]==D.Vsm.Meta[52] &&
		D.Vsm.Meta[57]==D.Vsm.Meta[52] && D.Vsm.Meta[52]>0u &&
		D.Vsm.Meta[58]==0u && D.Vsm.Meta[59]==0u &&
		D.Vsm.Meta[60]==D.Vsm.Meta[57] && D.Vsm.Meta[56]==0u &&
		D.Vsm.Meta[61]==0u && D.Vsm.Meta[62]==0u && D.Vsm.Meta[63]==0u);
	MAHO_TEST_REQUIRE(Context,F.Direct->Close());
	const auto Denied = [&](auto Mutate)
	{
		FVsmBudget B = SmrtBudget();
		Mutate(B);
		MAHO_TEST_CHECK(Context,!F.Direct->Initialize(Area,true,F.Error,MaxLights,B));
	};
	Denied([](FVsmBudget& B){ B.SmrtRayCount = 0; });
	Denied([](FVsmBudget& B){ B.SmrtRayCount = 65; });
	Denied([](FVsmBudget& B){ B.SmrtSamplesPerRay = 0; });
	Denied([](FVsmBudget& B){ B.SmrtSamplesPerRay = 65; });
	Denied([](FVsmBudget& B){ B.SmrtRayLengthScale = 0.0f; });
	Denied([](FVsmBudget& B){ B.SmrtRayLengthScale = -1.0f; });
	Denied([](FVsmBudget& B){ B.SmrtRayLengthScale = std::numeric_limits<float>::quiet_NaN(); });
	Denied([](FVsmBudget& B){ B.SmrtRayLengthScale = std::numeric_limits<float>::infinity(); });
	Denied([](FVsmBudget& B){ B.SmrtExtrapolateMaxSlope = -1.0f; });
	Denied([](FVsmBudget& B){ B.SmrtExtrapolateMaxSlope = std::numeric_limits<float>::quiet_NaN(); });
	Denied([](FVsmBudget& B){ B.SmrtExtrapolateMaxSlope = std::numeric_limits<float>::infinity(); });
	Denied([](FVsmBudget& B){ B.SmrtTexelDitherScale = -1.0f; });
	Denied([](FVsmBudget& B){ B.SmrtTexelDitherScale = std::numeric_limits<float>::quiet_NaN(); });
	Denied([](FVsmBudget& B){ B.SmrtTexelDitherScale = std::numeric_limits<float>::infinity(); });
	Denied([](FVsmBudget& B){ B.SmrtSourceAngleDegrees = -1.0f; });
	Denied([](FVsmBudget& B){ B.SmrtSourceAngleDegrees = 61.0f; });
	Denied([](FVsmBudget& B){ B.SmrtSourceAngleDegrees = std::numeric_limits<float>::quiet_NaN(); });
	Denied([](FVsmBudget& B){ B.FilterType = static_cast<EVsmFilterType>(2); });

	// Zero source angle, dither and slope extrapolation collapse SMRT to one
	// deterministic central ray. It must stay stable and agree with the
	// analytic Point visibility oracle on the same scene.
	const auto Degenerate = SmrtBudget(0.0f,0.0f,32,3,7,8,1.5f,0.0f,0.0f);
	MAHO_TEST_REQUIRE_MSG(Context,F.Direct->Initialize(Area,true,F.Error,MaxLights,Degenerate),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	const auto& E = F.Value;
	MAHO_TEST_CHECK(Context,E.Vsm.Meta[38]==1u && E.Vsm.Meta[39]==7u && E.Vsm.Meta[40]==8u &&
		std::bit_cast<float>(E.Vsm.Meta[41])==1.5f &&
		E.Vsm.Meta[42]==0u && E.Vsm.Meta[43]==0u && E.Vsm.Meta[44]==0u);
	std::vector<U32> DegenerateOcclusion(Area), DegenerateRequest(Area);
	for (U32 I=0; I<Area; ++I)
	{
		DegenerateRequest[I] = Requested(E,I,0)?1u:0u;
		DegenerateOcclusion[I] = Requested(E,I,0)?Occlusion(E,I,0):0u;
		if (!DegenerateRequest[I]) continue;
		MAHO_TEST_CHECK(Context,DegenerateOcclusion[I]==0u || DegenerateOcclusion[I]==65535u);
	}
	MAHO_TEST_REQUIRE(Context,F.Direct->Close());
	MAHO_TEST_REQUIRE_MSG(Context,F.Direct->Initialize(Area,true,F.Error,MaxLights,PointBudget()),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	const auto& P = F.Value;
	for (U32 I=0; I<Area; ++I)
	{
		const bool Request = Requested(P,I,0);
		MAHO_TEST_CHECK(Context,(Request?1u:0u)==DegenerateRequest[I]);
		if (!Request)
		{
			MAHO_TEST_CHECK(Context,Occlusion(P,I,0)==0u);
			continue;
		}
		const U32 Expected = Occlusion(P,I,0);
		MAHO_TEST_CHECK(Context,Expected==0u || Expected==65535u);
		MAHO_TEST_CHECK(Context,DegenerateOcclusion[I]==Expected);
	}
	F.Close(Context);
}

void NormalBias(Test::FCaseContext& Context)
{
	FDevice F;
	// Tilt the shading normal so a positive receiver-plane offset moves the
	// shadow lookup sideways, while N.L stays positive for the vertical sun.
	auto Mesh = Sheet();
	for (auto& V : Mesh.Clusters[0].Vertices) V.Normal = {0.6f,0,0.8f};
	F.ShadowCasters = true;
	F.Vsm = PointBudget();
	F.Sources = {Sun()};
	auto Catalog3 = Catalog(false);
	Catalog3.Instances.push_back({Session,3});
	MAHO_TEST_REQUIRE_MSG(Context,F.Enable(Context,4,Mesh,false,3,&Catalog3),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	const auto& D = F.Value;
	std::vector<U32> Base(Area);
	std::array<std::array<float,3>,Area> Points{}, Normals{};
	for (U32 I=0; I<Area; ++I)
	{
		const auto* P = PixelRecord(D,I);
		Base[I] = Occlusion(D,I,0);
		MAHO_TEST_CHECK(Context,Base[I]==0u || Base[I]==65535u);
		Points[I] = {std::bit_cast<float>(P[0]),std::bit_cast<float>(P[1]),
			std::bit_cast<float>(P[2])};
		Normals[I] = {std::bit_cast<float>(P[12]),std::bit_cast<float>(P[13]),
			std::bit_cast<float>(P[14])};
		const float ExpectedX = (0.6f/2.0f)/std::sqrt((0.6f/2.0f)*(0.6f/2.0f)+0.8f*0.8f);
		const float ExpectedZ = 0.8f/std::sqrt((0.6f/2.0f)*(0.6f/2.0f)+0.8f*0.8f);
		const bool NormalOK = (P[11]&2u)!=0u &&
			std::abs(Normals[I][0]-ExpectedX)<1.e-4f && std::abs(Normals[I][1])<1.e-4f &&
			std::abs(Normals[I][2]-ExpectedZ)<1.e-4f;
		MAHO_TEST_CHECK(Context,NormalOK);
	}
	MAHO_TEST_REQUIRE(Context,F.Direct->Close());
	for (FVsmBudget Invalid : {
		FVsmBudget{32,3,0.0f,-0.5f,EVsmFilterType::Smrt},
		FVsmBudget{32,3,0.0f,std::numeric_limits<float>::quiet_NaN(),EVsmFilterType::Smrt},
		FVsmBudget{32,3,0.0f,std::numeric_limits<float>::infinity(),EVsmFilterType::Smrt},
		FVsmBudget{32,3,0.0f,0.5f,static_cast<EVsmFilterType>(2)}})
		MAHO_TEST_CHECK(Context,!F.Direct->Initialize(Area,true,F.Error,MaxLights,Invalid));
	const float NormalBiasValue = 1000.0f;
	MAHO_TEST_REQUIRE_MSG(Context,F.Direct->Initialize(Area,true,F.Error,MaxLights,
		{32,3,0.0f,NormalBiasValue,EVsmFilterType::Point}),F.Error);
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Setup()),F.Error);
	const auto& B = F.Value;
	const float Aspect = float(Eye.Width)/float(Eye.Height);
	const float CotHalfFovX = 1.0f/(std::tan(0.5f*Eye.FovYRadians)*Aspect);
	U32 BecameBlocked{}, BecameVisible{}, Predicted{};
	for (U32 I=0; I<Area; ++I)
	{
		const float PX = Points[I][0], PY = Points[I][1], PZ = Points[I][2];
		const float NX = Normals[I][0], NY = Normals[I][1], NZ = Normals[I][2];
		const double Distance = std::sqrt(double(PX)*PX+double(PY)*PY+double(PZ)*PZ);
		const float Length = (std::max)(0.0002f,
			NormalBiasValue/1000.0f*float(Distance)/CotHalfFovX);
		const float X = PX+NX*Length, Y = PY+NY*Length, Z = PZ+NZ*Length;
		if (std::abs(std::abs(X)-1.0f)<0.35f || std::abs(std::abs(Y)-3.0f)<0.35f ||
			std::abs(Z-1.0f)<0.08f) continue;
		const bool Blocked = std::abs(X)<1.0f && std::abs(Y)<3.0f && Z<1.0f;
		const U32 Actual = Occlusion(B,I,0);
		if (!Requested(B,I,0))
		{
			MAHO_TEST_CHECK(Context,Actual==0u);
			continue;
		}
		++Predicted;
		MAHO_TEST_CHECK(Context,Actual==(Blocked?65535u:0u));
		if (Blocked && Base[I]==0u) ++BecameBlocked;
		if (!Blocked && Base[I]==65535u) ++BecameVisible;
	}
	MAHO_TEST_CHECK(Context,Predicted>0 && BecameBlocked>0 && BecameVisible>0);
	F.Close(Context);
}
} // namespace

MAHO_TEST_CASE("VirtualShadowMap.Pages",Pages)
MAHO_TEST_CASE("VirtualShadowMap.Coverage",Coverage)
MAHO_TEST_CASE("VirtualShadowMap.Mask",Mask)
MAHO_TEST_CASE("VirtualShadowMap.Submission",Submission)
MAHO_TEST_CASE("VirtualShadowMap.Budget",Budget)
MAHO_TEST_CASE("VirtualShadowMap.SmrtPenumbra",SmrtPenumbra)
MAHO_TEST_CASE("VirtualShadowMap.SmrtBoundary",SmrtBoundary)
MAHO_TEST_CASE("VirtualShadowMap.SmrtParameters",SmrtParameters)
MAHO_TEST_CASE("VirtualShadowMap.NormalBias",NormalBias)
MAHO_TEST_CASE("VirtualShadowMap.DynamicCacheIsolation",DynamicCacheIsolation)
MAHO_TEST_CASE("VirtualShadowMap.PerBoundsOldAndNew",PerBoundsOldAndNew)
MAHO_TEST_CASE("VirtualShadowMap.DynamicRoamCombination",DynamicRoamCombination)
