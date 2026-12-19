/// Same-graph surface and light consumption. See docs/ue_distill/
/// {RenderDirectLighting,RenderShadowReception,RenderSubmission}.md.
#include "DirectPasses.h"
#include "VertexDeformPublication.h"

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace Detail::Direct;
using namespace PageStreaming;

struct FDirectPending
{
	FDirectFrame Frame;
	FRHIFrameReceipt Receipt;
	U64 TermOffset{}, PixelOffset{}, ShadowOffset{}, ReportOffset{}, VisibleTermOffset{}, VisiblePixelOffset{};
	U32 Casters{}, SceneSlots{};
	U64 MetaOffset{}, DepthOffset{}, PageMetaOffset{};
	// True for frames recorded through RecordWithMaterial. The material path
	// derives its shadow request bitmap, contribution counts and both reports
	// from the PBR response, and leaves foliage transmission on its documented
	// unshadowed contract boundary.
	bool Material{};
	U64 LocalMetaOffset{}, LocalDepthOffset{}, LocalPageMetaOffset{};
	// Upload lane owned by this frame's Vsm.Invalidations copy. Retired when
	// the accepted frame is consumed; a rejected frame never installs it.
	PageStreaming::FTransferTicket InvalidationTicket;
};

/// Identity of the page content a directional VSM cache entry may reuse.
/// Every member is a real content or projection input; nothing is derived
/// from the per-frame Snapshot numbers.
struct FVsmCacheKey
{
	U64 Scene{}, SceneContent{}, GeometryContent{}, TextureContent{}, LightRevision{};
	U32 Width{}, Height{}, FovBits{}, NearBits{}, FarBits{};
	FVsmBudget Budget{};
	[[nodiscard]] bool operator==(const FVsmCacheKey&) const noexcept = default;

	/// Same content and projection inputs except the scene content revision,
	/// which may advance by one for a per-bounds local invalidation.
	[[nodiscard]] bool SameExceptSceneContent(const FVsmCacheKey& O) const noexcept
	{
		return Scene==O.Scene && GeometryContent==O.GeometryContent && TextureContent==O.TextureContent &&
			LightRevision==O.LightRevision && Width==O.Width && Height==O.Height &&
			FovBits==O.FovBits && NearBits==O.NearBits && FarBits==O.FarBits && Budget==O.Budget;
	}
};

bool DecodeHeader(const FDirectFrame& F,FDirectResult& R,std::string& Error)
{
	const auto& H = R.Header;
	R.Version = H[0];
	R.View = H[1];
	R.Width = H[2];
	R.Height = H[3];
	R.SceneSnapshot = Pair(H[4],H[5]);
	R.GeometrySnapshot = Pair(H[6],H[7]);
	R.TextureSnapshot = Pair(H[8],H[9]);
	R.Revision = Pair(H[10],H[11]);	R.HighWater = H[12];
	R.Live = H[13];
	R.TileCapacity = H[14];
	R.Fault = H[15];
	R.Covered = H[16];
	R.WithNormal = H[17];
	R.BackFacing = H[18];
	R.Mirrored = H[19];
	R.Outside = H[20];
	R.Overflow = H[21];
	R.Unresolved = H[22];
	R.Coincident = H[23];
	R.Lit = H[24];
	R.Consumed = H[25];
	R.DirectionalTests = Pair(H[26],H[27]);
	R.LocalTests = Pair(H[28],H[29]);
	R.Contributions = Pair(H[30],H[31]);
	R.SceneContentRevision = F.SceneContentRevision;
	R.GeometryContentRevision = F.GeometryContentRevision;
	R.TextureContentRevision = F.TextureContentRevision;

	if (R.Fault) return Fail(Error,std::format("Direct lighting fault {} in view {}",R.Fault,F.View));
	if (R.Version!=KDirectVersion || R.View!=F.View || R.Width!=F.Width || R.Height!=F.Height ||
		R.SceneSnapshot!=F.SceneSnapshot || R.GeometrySnapshot!=F.GeometrySnapshot ||
		R.TextureSnapshot!=F.TextureSnapshot || R.Revision!=F.Revision ||
		R.HighWater!=F.HighWater || R.Live!=F.Live || R.TileCapacity!=F.TileCapacity)
		return Fail(Error,"Direct lighting publication mismatch");
	const U64 Maximum = U64(R.WithNormal)*R.Live;
	if (R.Covered>U64(F.Width)*F.Height || R.Consumed!=R.Covered || R.WithNormal>R.Covered ||
		R.BackFacing>R.Covered || R.Mirrored>R.Covered || U64(R.Outside)+R.Overflow>R.WithNormal ||
		R.Unresolved>R.WithNormal || R.Coincident>R.WithNormal || R.Lit>R.WithNormal ||
		R.DirectionalTests>Maximum || R.LocalTests>Maximum-R.DirectionalTests ||
		R.Contributions>R.DirectionalTests+R.LocalTests || R.Contributions<R.Lit ||
		R.Contributions>U64(R.Lit)*R.Live || R.Coincident>R.LocalTests ||
		R.Unresolved>R.DirectionalTests+R.LocalTests)
		return Fail(Error,"Direct lighting receiver or light counts invalid");
	return true;
}

// Inspection only. Verify both stages against one another, including
// unlit geometry and backgrounds. The owner separately matches the grid
// and surface details to their own readbacks from the same submission.
bool CheckPixels(const FDirectResult& R)
{
	U32 Covered{}, WithNormal{}, BackFacing{}, Mirrored{}, Outside{}, Overflow{}, Unresolved{}, Coincident{}, Lit{};
	U64 Contributions{};
	for (U64 I=0; I<U64(R.Width)*R.Height; ++I)
	{
		const auto* T = R.Terms.data()+I*KDirectTermWords;
		const auto* P = R.Pixels.data()+I*KDirectPixelWords;
		const U32 Flags = T[3];
		if (Flags!=P[3] || (Flags&~(47u|3840u)) || (Flags&768u)==768u ||
			(!(Flags&1u) && Flags) || (!(Flags&32u) && Flags>=256u) || T[7]>R.Live)
			return false;
		bool Positive = false;
		for (U32 Channel=0; Channel<3; ++Channel)
		{
			const float A = Float(T[Channel]), B = Float(T[Channel+4]), C = Float(P[Channel]);
			if (!std::isfinite(C) || A<0 || B<0 || C!=A+B || (!(Flags&32u) && C!=0)) return false;
			Positive = Positive || C>0;
		}
		if (Positive!=(T[7]!=0)) return false;
		Covered += Flags&1u;
		WithNormal += (Flags>>5)&1u;
		BackFacing += (Flags&3u)==1u;
		Mirrored += (Flags>>3)&1u;
		Outside += (Flags>>8)&1u;
		Overflow += (Flags>>9)&1u;
		Unresolved += (Flags>>10)&1u;
		Coincident += (Flags>>11)&1u;
		Lit += Positive;
		Contributions += T[7];
	}
	return Covered==R.Covered && WithNormal==R.WithNormal && BackFacing==R.BackFacing &&
		Mirrored==R.Mirrored && Outside==R.Outside && Overflow==R.Overflow &&
		Unresolved==R.Unresolved && Coincident==R.Coincident && Lit==R.Lit && Contributions==R.Contributions;
}

// Reconstruct the inverse map for every mapped physical page. Aliases are
// legal only when a strictly coarser level owns the same projection
// footprint. Persistent page metadata must agree with the rebuilt table.
bool CheckVsmTable(const FVsmReport& R)
{
	const auto& H = R.Header;
	if (!std::equal(H.begin(),H.end(),R.Meta.begin())) return false;
	const U32 Capacity = H[2];
	std::vector<U32> Owners(Capacity,KInvalid);
	U32 Mapped{};
	constexpr U32 Pages = KVsmPagesPerAxis*KVsmPagesPerAxis;
	for (U32 I=KVsmTableBase; I<KVsmTableEnd; ++I)
	{
		const U32 Entry = R.Meta[I];
		if (!Entry) continue;
		const U32 Page = Entry&0xfffffu;
		const U32 Offset = (Entry>>20)&63u;
		const U32 Level = (I-KVsmTableBase)/Pages;
		const U32 Dirty = Entry&(KVsmTableDirtyDynamic|KVsmTableDirtyStatic);
		if ((Entry&0x80000000u)==0u || (Entry&0x30000000u)!=0u || Page>=Capacity ||
			Offset>=KVsmLevels-Level ||
			(((Entry>>30)&1u)!=0)!=(Offset==0) ||
			((Dirty&KVsmTableDirtyStatic)!=0u && (Dirty&KVsmTableDirtyDynamic)==0u) ||
			(Dirty!=0u && (Entry&0x40000000u)==0u)) return false;
		if (!Offset)
		{
			if (Owners[Page]!=KInvalid) return false;
			Owners[Page] = I;
			++Mapped;
			continue;
		}
		// Signed page translations are independent of float sampling.
		std::int64_t X = (I-KVsmTableBase)%KVsmPagesPerAxis;
		std::int64_t Y = (I-KVsmTableBase)%Pages/KVsmPagesPerAxis;
		for (U32 K=Level; K<Level+Offset; ++K)
		{
			const auto* L = R.Meta.data()+KVsmHeaderWords+K*KVsmLevelWords;
			X = X/2+std::bit_cast<std::int32_t>(L[7]);
			Y = Y/2+std::bit_cast<std::int32_t>(L[8]);
			if (X<0 || Y<0 || X>=KVsmPagesPerAxis || Y>=KVsmPagesPerAxis) return false;
		}
		const U32 Coarse = KVsmTableBase+(Level+Offset)*Pages+U32(Y)*KVsmPagesPerAxis+U32(X);
		if ((R.Meta[Coarse]&~KVsmTableDirtyAny)!=(0xc0000000u|Page)) return false;
	}
	if (Mapped!=H[7]) return false;
	// Persistent physical page metadata. Every valid page owns exactly one
	// mapped virtual page in the rebuilt table, and its dirty flag matches.
	if (R.PageMeta.size()!=KVsmPageMetaWords(Capacity)) return false;
	U32 Valid{};
	for (U32 P=0; P<Capacity; ++P)
	{
		const U32* M = R.PageMeta.data()+KVsmPageMetaHeaderWords+KVsmPageMetaPageWords*P;
		if (!(M[0]&KVsmPageMetaValid))
		{
			if (Owners[P]!=KInvalid) return false;
			continue;
		}
		++Valid;
		const U32 Level = M[1], Page = M[2];
		const U32 X = Page&0xffu, Y = Page>>8u;
		if (Level>=KVsmLevels || X>=KVsmPagesPerAxis || Y>=KVsmPagesPerAxis) return false;
		const U32 Address = KVsmTableBase+Level*Pages+Y*KVsmPagesPerAxis+X;
		if (Owners[P]!=Address) return false;
		if (((R.Meta[Address]&KVsmTableDirtyDynamic)!=0u)!=((M[0]&KVsmPageMetaDirtyDynamic)!=0u)) return false;
		if (((R.Meta[Address]&KVsmTableDirtyStatic)!=0u)!=((M[0]&KVsmPageMetaDirtyStatic)!=0u)) return false;
		// Pending per-bounds invalidations always carry the dynamic bit; the
		// static bit is only set together with it.
		if ((M[0]&KVsmPageMetaInvStatic)!=0u && (M[0]&KVsmPageMetaInvDynamic)==0u) return false;
		if ((M[0]&KVsmPageMetaDirtyStatic)!=0u && (M[0]&KVsmPageMetaDirtyDynamic)==0u) return false;
	}
	if (Valid!=H[7]) return false;
	const U32 Cursor = R.PageMeta[KVsmPageListCursor], Count = R.PageMeta[KVsmPageListCount];
	if (!H[46])
	{
		if (Cursor || Count) return false;
	}
	else
	{
		if (Count!=Capacity-H[47] || Cursor!=H[52]) return false;
		const U32 Base = KVsmPageMetaHeaderWords+KVsmPageMetaPageWords*Capacity;
		U32 PreviousAge{}, PreviousPage{};
		for (U32 I=0; I<Count; ++I)
		{
			const U32 Age = R.PageMeta[Base+2u*I], Page = R.PageMeta[Base+2u*I+1u];
			if (Page>=Capacity) return false;
			if (I && (Age<PreviousAge || (Age==PreviousAge && Page<=PreviousPage))) return false;
			PreviousAge = Age;
			PreviousPage = Page;
		}
	}
	return true;
}

bool CheckVsmHeader(const FDirectPending& P,const FDirectResult& R,std::string& Error)
{
	const auto& B = P.Frame.Vsm.Budget;
	const auto& V = R.Vsm.Header;
	const auto& H = R.ShadowHeader;
	if (V[1] || V[17]) return Fail(Error,std::format(
		"VSM fault {} in view {} ({} pages requested, {} mapped, {} unserved, {} tasks)",
		V[1],R.View,V[6],V[7],V[17],V[9]));
	if (V[0]!=KVsmVersion || V[2]!=B.Pages || V[3]!=B.Clusters || V[4]>R.HighWater ||
		V[8]!=P.Casters || V[9]>B.Clusters || V[10]>128ull*V[9] || V[13]>V[12] ||
		V[16]>H[16] || Float(V[36])!=B.ResolutionLodBias ||
		Float(V[37])!=B.NormalBias || V[38]!=static_cast<U32>(B.FilterType) ||
		V[39]!=B.SmrtRayCount || V[40]!=B.SmrtSamplesPerRay ||
		Float(V[41])!=B.SmrtRayLengthScale || Float(V[42])!=B.SmrtExtrapolateMaxSlope ||
		Float(V[43])!=B.SmrtTexelDitherScale || Float(V[44])!=B.SmrtSourceAngleDegrees ||
		(V[45]&~(3u|(B.LocalLightShadows?4u:0u))) ||
		(((V[45]&4u)!=0u)!=B.LocalLightShadows) ||
		V[KVsmHeaderDepthDeltaW]==0x80000000u ||
		((V[45]&3u)!=1u && V[KVsmHeaderDepthDeltaW]) ||
		!std::isfinite(Float(V[KVsmHeaderDepthDeltaW])) ||
		V[7]>V[2] || V[48]>V[2] || V[52]>V[46] ||
		V[46]>V[6]+V[35] || V[47]>V[6]+V[35] || V[54]+V[55]!=V[46] ||
		V[7]!=V[47]+V[49]+V[52] ||
		V[52]>V[53] || V[53]>V[57] || V[57]>V[7] ||
		V[53]-V[52]>V[47] || V[57]-V[52]>V[47] ||
		V[58]!=V[47]-(V[53]-V[52]) || V[60]!=V[57] || V[59]>V[7] ||
		(V[5]==0)!=(V[57]==0) || V[61] || V[62] || V[63] ||
		bool(V[45]&1u)!=B.StaticCache ||
		(!(V[45]&1u) && (V[47] || V[49] || V[7]!=V[52])) ||
		Pair(V[50],V[51])!=P.Frame.Vsm.CacheSerial ||
		(!V[4] && V[6]) || (!V[7] && V[9]) ||
		!std::equal(V.begin()+12,V.begin()+16,H.begin()+18) ||
		!std::all_of(H.begin()+24,H.end(),[](U32 X){ return X==0; }))
		return Fail(Error,"VSM publication or page, task and coverage counts invalid");
	return true;
}

bool CheckVsmLocalHeader(const FDirectPending& P,const FDirectResult& R,std::string& Error)
{
	const auto& B = P.Frame.Vsm.Budget;
	const auto& L = R.Vsm.Local;
	const auto& H = L.Header;
	if (H[KVsmLocalHeaderFault]) return Fail(Error,std::format(
		"Local VSM fault {} in view {} ({} lights, {} faces, {} mapped, {} overflow)",
		H[KVsmLocalHeaderFault],R.View,H[KVsmLocalHeaderLights],H[KVsmLocalHeaderFaces],
		H[KVsmLocalHeaderMapped],H[KVsmLocalHeaderOverflow]));
	if (H[KVsmLocalHeaderVersion]!=KVsmLocalVersion ||
		H[KVsmLocalHeaderPages]!=B.LocalPages || H[KVsmLocalHeaderClusters]!=B.LocalClusters ||
		H[KVsmLocalHeaderLights]>KVsmLocalMaxLights || H[KVsmLocalHeaderFaces]>KVsmLocalMaxFaces ||
		H[KVsmLocalHeaderMapped]>H[KVsmLocalHeaderPages] ||
		H[KVsmLocalHeaderTasks]>H[KVsmLocalHeaderClusters] ||
		H[KVsmLocalHeaderStaticDirty]>H[KVsmLocalHeaderPages] ||
		H[KVsmLocalHeaderDynamicDirty]>H[KVsmLocalHeaderPages] ||
		H[KVsmLocalHeaderMergedPages]>H[KVsmLocalHeaderPages] ||
		Float(H[KVsmLocalHeaderNormalBias])!=B.LocalNormalBias ||
		H[KVsmLocalHeaderFilterType]!=static_cast<U32>(B.FilterType) ||
		H[KVsmLocalHeaderCacheFlags]&~3u ||
		bool(H[KVsmLocalHeaderCacheFlags]&1u)!=B.StaticCache ||
		Pair(H[KVsmLocalHeaderSerialLo],H[KVsmLocalHeaderSerialHi])!=P.Frame.Vsm.CacheSerial ||
		H[KVsmLocalHeaderNewRequests]!=H[KVsmLocalHeaderRequests] ||
		H[KVsmLocalHeaderStaticDirtyAlt]!=H[KVsmLocalHeaderStaticDirty] ||
		H[KVsmLocalHeaderDynamicDirtyAlt]!=H[KVsmLocalHeaderDynamicDirty])
		return Fail(Error,"Local VSM publication or page counts invalid");
	return true;
}

bool DecodeLocalMip(U32 Rem,U32& Mip,U32& PageX,U32& PageY)
{
	if (Rem<64u) { Mip=0; PageX=Rem%8u; PageY=Rem/8u; return true; }
	if (Rem<80u) { Mip=1; PageX=(Rem-64u)%4u; PageY=(Rem-64u)/4u; return true; }
	if (Rem<84u) { Mip=2; PageX=(Rem-80u)%2u; PageY=(Rem-80u)/2u; return true; }
	if (Rem<KVsmLocalFacePages) { Mip=3; PageX=0; PageY=0; return true; }
	return false;
}

bool CheckVsmLocalTable(const FDirectPending& P,const FDirectResult& R,std::string& Error)
{
	const auto& L = R.Vsm.Local;
	const auto& B = P.Frame.Vsm.Budget;
	const U32 Capacity = L.Header[KVsmLocalHeaderPages];
	const auto Detail = [&](const char* Reason)
	{
		Error = std::format("Local VSM inspection invalid: {}",Reason);
		return false;
	};
	if (L.Meta.size()!=B.LocalMetaWords() || L.Depth.size()!=B.LocalDepthWords() ||
		L.PageMeta.size()!=KVsmLocalPageMetaWords(B.LocalPages) ||
		!std::equal(L.Header.begin(),L.Header.end(),L.Meta.begin()))
		return Detail("sizes or header mirror");
	std::vector<U32> Owners(Capacity,KInvalid);
	U32 Mapped{};
	for (U32 I=KVsmLocalTableBase; I<KVsmLocalTableEnd; ++I)
	{
		const U32 Entry = L.Meta[I];
		if (!Entry) continue;
		if (!(Entry&KVsmLocalTableValid)) return Detail("entry without valid bit");
		const U32 Face = (I-KVsmLocalTableBase)/KVsmLocalFacePages;
		const U32 Rem = (I-KVsmLocalTableBase)%KVsmLocalFacePages;
		U32 Mip{},PX{},PY{};
		if (!DecodeLocalMip(Rem,Mip,PX,PY) || Face>=KVsmLocalMaxFaces)
			return Detail("face/mip index");
		const U32 Offset = (Entry>>20u)&63u;
		const U32 Page = Entry&KVsmLocalTableIndex;
		if (Offset>=KVsmLocalMipLevels-Mip || Page>=Capacity)
			return Detail("LOD offset or page index");
		const bool Write = (Entry&KVsmLocalTableWrite)!=0u;
		if (Write!=(Offset==0u)) return Detail("write alias flag");
		if (!Write)
		{
			const U32 ParentX = PX>>Offset;
			const U32 ParentY = PY>>Offset;
			const U32 Target = KVsmLocalTableBase+Face*KVsmLocalFacePages+
				VsmLocalMipOffset(Mip+Offset)+
				ParentY*VsmLocalMipDimPages(Mip+Offset)+ParentX;
			const U32 Source = L.Meta[Target];
			if ((Source&KVsmLocalTableResident)!=KVsmLocalTableResident ||
				(Source&KVsmLocalTableIndex)!=Page)
				return Detail("alias parent mapping");
		}
		else
		{
			if (Owners[Page]!=KInvalid) return Detail("duplicate page owner");
			Owners[Page]=I;
			++Mapped;
		}
	}
	if (Mapped!=L.Header[KVsmLocalHeaderMapped])
		return Detail(std::format("mapped count (table {} header {} req {} hits {} new {} anc {} tasks {} sd {} dd {})",
			Mapped,L.Header[KVsmLocalHeaderMapped],L.Header[KVsmLocalHeaderRequests],
			L.Header[KVsmLocalHeaderHits],L.Header[KVsmLocalHeaderNewPages],
			L.Header[KVsmLocalHeaderAncestors],L.Header[KVsmLocalHeaderTasks],
			L.Header[KVsmLocalHeaderStaticDirty],L.Header[KVsmLocalHeaderDynamicDirty]).c_str());
	U32 Valid{};
	for (U32 Pg=0; Pg<Capacity; ++Pg)
	{
		const U32* Meta = L.PageMeta.data()+KVsmLocalPageMetaHeaderWords+
			KVsmLocalPageMetaPageWords*Pg;
		if (!(Meta[0]&KVsmLocalPageMetaValid))
		{
			if (Owners[Pg]!=KInvalid) return Detail("unowned valid page");
			continue;
		}
		++Valid;
		const U32 Owner = Meta[1];
		if (Owner>=KVsmLocalTableEnd-KVsmLocalTableBase || Owners[Pg]==KInvalid)
			return Detail("page owner range");
		const U32 Address = KVsmLocalTableBase+Owner;
		if (Owners[Pg]!=Address) return Detail("page owner address");
		const U32 Entry = L.Meta[Address];
		if ((Entry&KVsmLocalTableResident)!=KVsmLocalTableResident ||
			(Entry&KVsmLocalTableIndex)!=Pg)
			return Detail("page entry identity");
		if (((Meta[0]&KVsmLocalPageMetaDirtyDynamic)!=0u)!=
			((Entry&KVsmLocalTableDirtyDynamic)!=0u))
			return Detail("dynamic dirty mirror");
		if (((Meta[0]&KVsmLocalPageMetaDirtyStatic)!=0u)!=
			((Entry&KVsmLocalTableDirtyStatic)!=0u))
			return Detail("static dirty mirror");
	}
	if (Valid!=Mapped) return Detail("valid page count");
	return true;
}

bool CheckShadowHeader(const FDirectPending& P,const FDirectResult& R,const FDirectResult& S,std::string& Error)
{
	const auto& H = R.ShadowHeader;
	if (!std::equal(H.begin(),H.begin()+15,R.Header.begin()) ||
		!std::all_of(H.begin()+28,H.end(),[](U32 V){ return V==0; }) ||
		H[22]!=P.Casters || H[23]!=U64(R.Width)*R.Height)
		return Fail(Error,"Shadow publication or caster count mismatch");
	// Each surviving ray must have inspected every block root. A blocked
	// ray may terminate in the first block. Both counters include only
	// ray work, never the once-per-view directory integrity check.
	const U64 Probes = Pair(H[24],H[25]), Visits = Pair(H[26],H[27]);
	const U64 Blocks = ViewBlockCount(P.SceneSlots);
	const U64 Rays = H[16], Blocked = H[17];
	const bool Vsm = P.Frame.Vsm.Budget.Pages!=0 ||
		(P.Frame.Vsm.Budget.LocalLightShadows && P.Frame.Vsm.Budget.LocalPages!=0);
	if (!Vsm && (Blocked>Rays || P.Casters>P.SceneSlots || Blocks>KMaxWords/KViewBlockWords ||
		Probes<(Rays-Blocked)*Blocks+Blocked || Probes>Rays*Blocks*KViewBlockNodes ||
		Visits<Blocked || Visits>Probes || Visits>Rays*P.Casters ||
		(!P.Casters && Probes!=Rays*Blocks)))
		return Fail(Error,"Shadow hierarchy traversal counts invalid");
	// Only the energy and its positive counts may change between evaluations.
	// An accepted masked hit terminates one ray. Transparent hits do not.
	// Material mode keeps foliage transmission outside the surface visibility,
	// so a fully blocked light may retain a positive contribution; the
	// material relation is R-Hits <= S <= R instead of the exact legacy
	// equality (the count still comes from the same PBR response).
	const bool MaterialCounts = P.Material
		? (S.Contributions>R.Contributions || S.Contributions+H[17]<R.Contributions)
		: (S.Contributions+H[17]!=R.Contributions);
	if (!std::equal(R.Header.begin(),R.Header.begin()+24,S.Header.begin()) ||
		R.DirectionalTests!=S.DirectionalTests || R.LocalTests!=S.LocalTests ||
		S.Lit>R.Lit || MaterialCounts || H[17]>H[16] ||
		H[16]>R.Contributions || H[19]>H[18] || (!Vsm && H[18]-H[19]>H[17]) ||
		(!H[16] && H[18]) || (!P.Casters && (H[17] || H[18])))
		return Fail(Error,"Shadow receiver or light counts invalid");
	if (H[20]>H[18] || (!R.TextureSnapshot && H[20]) ||
		H[21]<H[20] || H[21]>2ull*H[20])
		return Fail(Error,"Shadow texture feedback counts invalid");
	return true;
}

bool CheckMaskWitnesses(const FDirectPending& P,const FDirectResult& R,const U32* Rows,U32 Stride)
{
	const auto& H = R.ShadowHeader;
	const U32 Count = (std::min)(H[18],KShadowMaxWitnesses);
	const U32 W = ShadowMaskWords(R.HighWater);
	U32 Rejected{}, Samples{}, Requests{};
	for (U32 I=0; I<Count; ++I)
	{
		const auto* A = R.Shadow.data()+KShadowHeaderWords+I*KShadowWitnessWords;
		const U32 Pixel = A[0], Slot = A[1], Flags = A[7], Levels = A[31];
		if (Pixel>=H[23] || Slot>=R.HighWater || A[2]>=P.SceneSlots ||
			A[4]>=128 || !(Flags&3u) || (Flags&~127u) || Levels>2) return false;
		const U32 Bit = 1u<<(Slot%32);
		const auto* Row = Rows+Pixel*Stride+KShadowPixelWords;
		const U32 Occlusion = (Row[W+Slot/2]>>(16u*(Slot%2)))&0xffffu;
		const bool Sampled = (Flags&16u)!=0, Passed = (Flags&32u)!=0;
		if (!(Row[Slot/32]&Bit) || (Passed && Occlusion!=65535u) ||
			Sampled!=((Flags&12u)==12u) || Sampled!=(Levels!=0) || bool(Flags&8u)!=(A[17]!=KInvalid))
			return false;
		for (U32 J=8; J<=16; ++J) if (!std::isfinite(Float(A[J]))) return false;
		if (!(Float(A[30])>0) || !std::isfinite(Float(A[30]))) return false;
		for (U32 J=0; J<Levels; ++J)
		{
			const auto* L = A+18+6*J;
			if (!L[0] || !L[1] || !Pair(L[4],L[5])) return false;
		}
		if (!Passed) ++Rejected;
		if (Sampled) ++Samples;
		Requests += Levels;
	}
	const auto Unseen = H[18]-Count;
	return Rejected<=H[19] && H[19]-Rejected<=Unseen && Samples<=H[20] &&
		H[20]-Samples<=Unseen && Requests<=H[21] && H[21]-Requests<=2ull*(H[20]-Samples);
}

// Inspection validates every production bit and every visible sum even
// if the separate, bounded mask witness list filled up during traversal.
bool CheckShadowPixels(const FDirectPending& P,const FDirectResult& R,const FDirectResult& S)
{
	const U32 W = ShadowMaskWords(R.HighWater);
	const U32 F = ShadowFactorWords(R.HighWater);
	const U32 Stride = KShadowPixelWords+W+F;
	const auto* Lights = R.Shadow.data()+ShadowWords(0,0,true);
	const auto* Rows = Lights+KShadowLightWords*R.HighWater;
	const auto& H = R.ShadowHeader;
	FWords Eligible(W,0);
	for (U32 Slot=0; Slot<R.HighWater; ++Slot)
	{
		const auto* Light = Lights+Slot*KShadowLightWords;
		if ((Light[0]&11u)==11u && Light[1]<4u)
			Eligible[Slot/32] |= 1u<<(Slot%32);
	}
	U64 Rays{}, Blocked{};
	for (U32 I=0; I<H[23]; ++I)
	{
		const auto* A = Rows+I*Stride;
		const auto* Before = R.Terms.data()+I*KDirectTermWords;
		const auto* After = S.Terms.data()+I*KDirectTermWords;
		if (A[11]!=Before[3] || A[11]!=After[3]) return false;
		if (!A[11])
		{
			if (!std::all_of(A,A+Stride,[](U32 V){ return V==0; })) return false;
			continue;
		}
		if ((A[9]>>7)>=P.SceneSlots) return false;
		for (U32 J=0; J<9; ++J) if (!std::isfinite(Float(A[J]))) return false;
		U32 Requested{}, Hits{};
		const auto* Request = A+KShadowPixelWords;
		const auto* Factor = Request+W;
		for (U32 J=0; J<W; ++J)
		{
			if (Request[J]&~Eligible[J]) return false;
			Requested += U32(std::popcount(Request[J]));
		}
		for (U32 Slot=0; Slot<R.HighWater; ++Slot)
		{
			const U32 Occlusion = (Factor[Slot/2]>>(16u*(Slot%2)))&0xffffu;
			if (!(Request[Slot/32]&(1u<<(Slot%32))))
			{
				if (Occlusion) return false;
				continue;
			}
			Hits += U32(Occlusion==65535u);
		}
		if (R.HighWater&1u && Factor[F-1u]>>16u) return false;
		// Material transmission is deliberately not multiplied by surface
		// visibility, so the blocked count no longer removes exactly the
		// before-minus-after contributions. The request bitmap and both
		// contribution counts still come from the same PBR response.
		const bool MaterialCounts = P.Material
			? (After[7]>Before[7] || After[7]+Hits<Before[7])
			: (After[7]+Hits!=Before[7]);
		if (Requested>Before[7] || MaterialCounts) return false;
		Rays += Requested;
		Blocked += Hits;
	}
	if (Rays!=H[16] || Blocked!=H[17]) return false;
	const bool DirectionalVsm = P.Frame.Vsm.Budget.Pages!=0;
	const bool LocalVsm = P.Frame.Vsm.Budget.LocalLightShadows && P.Frame.Vsm.Budget.LocalPages!=0;
	if (!DirectionalVsm && !LocalVsm) return CheckMaskWitnesses(P,R,Rows,Stride);
	if (!std::all_of(R.Shadow.data()+KShadowHeaderWords,Lights,[](U32 X){ return X==0; })) return false;
	if (!DirectionalVsm) return true;
	const U32 Light = R.Vsm.Header[4];
	if (!Light) return !Rays;
	const auto* Source = Lights+(Light-1)*KShadowLightWords;
	return Source[1]==0 && (Source[0]&3u)==3u;
}

class FDirectLighting final : public IDirectLighting
{
	IRHI* Rhi{};
	U64 Device{};
	U32 Limit{}, ShadowSlots{};
	FVsmBudget Vsm;
	bool Inspection{}, Recording{};
	FDirectPasses Passes;
	FPageTransferRing Ring;
	std::vector<FDirectPending> Pending;
	FVirtualShadowMapCache Cache;
	FVsmCacheKey LastVsmKey;
	U64 LastVsmSceneContent{};
	bool VsmHistory{};
	U64 VsmSerial{};
	// Local Point/Spot VSM persistent cache and independent history.
	FVsmLocalCache LocalCache;
	FVsmCacheKey LastLocalKey;
	U64 LastLocalSceneContent{};
	bool LocalHistory{};
	// Per-bounds invalidation upload: a persistent GpuOnly record buffer fed
	// by a small Upload ring when the accepted scene publication carries
	// local caster invalidations. Both are destroyed in Close().
	FRHIBufferHandle VsmInvalidations;
	FRHIBufferDesc VsmInvalidationDesc;
	FPageTransferRing InvalidationUpload;

	void ReleaseVsmInvalidations(IRHI* Hardware)
	{
		if (Hardware && VsmInvalidations.IsValid()) Hardware->DestroyBuffer(VsmInvalidations);
		VsmInvalidations = {};
		VsmInvalidationDesc = {};
	}

	bool Current() const
	{
		return Limit && Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error,U32 ShadowLightSlots,FVsmBudget Budget) override
	{
		Error.clear();
		if (Rhi || !MaxPixels || MaxPixels>KMaxWords/KDirectTermWords)
			return Fail(Error,"Invalid direct lighting lifetime or pixel capacity");
		if (ShadowLightSlots && (ShadowLightSlots>KMaxWords/KLightWords ||
			ShadowWords(MaxPixels,ShadowLightSlots,AllowInspection)>KMaxWords))
			return Fail(Error,"Shadow light or visibility capacity exceeds storage buffer limit");
		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized()?Hardware->GetDeviceGeneration():0;
		if (!Generation || !Hardware->GetFramesInFlight() || Hardware->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Direct lighting requires device, renderer and shader library");
		if (!std::isfinite(Budget.ResolutionLodBias) || !std::isfinite(Budget.NormalBias) ||
			Budget.NormalBias<0 ||
			(Budget.FilterType!=EVsmFilterType::Point && Budget.FilterType!=EVsmFilterType::Smrt) ||
			Budget.SmrtRayCount<1 || Budget.SmrtRayCount>64 ||
			Budget.SmrtSamplesPerRay<1 || Budget.SmrtSamplesPerRay>64 ||
			!std::isfinite(Budget.SmrtRayLengthScale) || Budget.SmrtRayLengthScale<=0 ||
			!std::isfinite(Budget.SmrtExtrapolateMaxSlope) || Budget.SmrtExtrapolateMaxSlope<0 ||
			!std::isfinite(Budget.SmrtTexelDitherScale) || Budget.SmrtTexelDitherScale<0 ||
			!std::isfinite(Budget.SmrtSourceAngleDegrees) || Budget.SmrtSourceAngleDegrees<0 ||
			Budget.SmrtSourceAngleDegrees>60 ||
			(!Budget.Pages && (Budget.Clusters || Budget.ResolutionLodBias!=0)) ||
			(Budget.Pages && (!ShadowLightSlots || !Budget.Clusters || Budget.MetaWords()>KMaxWords ||
			 Budget.DepthWords()>KMaxWords || !Hardware->GetCapabilities().bShaderBufferInt64Atomics)))
			return Fail(Error,"Invalid VSM page or cluster budget, projection or 64-bit arithmetic support");
		const bool LocalVsm = Budget.LocalLightShadows && Budget.LocalPages!=0;
		if (Budget.LocalLightShadows && (!Budget.LocalPages || !Budget.LocalClusters || !ShadowLightSlots ||
			!std::isfinite(Budget.LocalNormalBias) || Budget.LocalNormalBias<0 ||
			Budget.LocalMetaWords()>KMaxWords || Budget.LocalDepthWords()>KMaxWords))
			return Fail(Error,"Invalid local VSM page, cluster, normal-bias or capacity budget");
		if (!Passes.Initialize(*Render,*Library,ShadowLightSlots!=0,Budget.Pages!=0,LocalVsm,Error))
			return false;
		if (Budget.Pages && !Cache.Initialize(*Hardware,Budget))
			return Fail(Error,"VSM page cache allocation failed");
		if (LocalVsm && !LocalCache.Initialize(*Hardware,Budget))
		{
			Cache.Release(Hardware);
			return Fail(Error,"Local VSM page cache allocation failed");
		}

		const U32 Frames = Lo(Hardware->GetFramesInFlight());
		Pending.resize(Frames);
		const U64 Bytes = FeedbackBytes(MaxPixels,ShadowLightSlots,AllowInspection)+Budget.CaptureBytes(AllowInspection);
		const U32 Copies = (Budget.Pages?10u:ShadowLightSlots?7u:3u)+(LocalVsm?3u:0u);
		if (!Ring.Initialize(*Hardware,ETransfer::Readback,{Frames,Copies,Bytes}))
		{
			Cache.Release(Hardware);
			LocalCache.Release(Hardware);
			return Fail(Error,"Direct readback allocation failed");
		}
		if (Budget.Pages)
		{
			using EUsage = ERHIBufferUsage;
			VsmInvalidationDesc = {4ull*KVsmInvalidationWords,EUsage::Storage|EUsage::TransferDst,
				ERHIMemoryUsage::GpuOnly,"Vsm.Invalidations"};
			VsmInvalidations = Hardware->CreateBuffer(VsmInvalidationDesc);
			if (!VsmInvalidations.IsValid() || !InvalidationUpload.Initialize(*Hardware,ETransfer::Upload,
				{Frames+1,1,4ull*KVsmInvalidationWords}))
			{
				(void)InvalidationUpload.Close();
				ReleaseVsmInvalidations(Hardware);
				(void)Ring.Close();
				Cache.Release(Hardware);
				LocalCache.Release(Hardware);
				return Fail(Error,"VSM invalidation upload allocation failed");
			}
		}
		Rhi = Hardware;
		Device = Generation;
		Limit = MaxPixels;
		ShadowSlots = ShadowLightSlots;
		Vsm = Budget;
		Inspection = AllowInspection;
		VsmHistory = false;
		VsmSerial = 0;
		LastVsmKey = {};
		LastVsmSceneContent = 0;
		LocalHistory = false;
		LastLocalKey = {};
		LastLocalSceneContent = 0;
		return true;
	}

	bool Close() override
	{
		if (Recording || !Ring.Close()) return false;
		if (!InvalidationUpload.Close()) return false;
		ReleaseVsmInvalidations(Current()?Rhi:nullptr);
		Cache.Release(Current()?Rhi:nullptr);
		LocalCache.Release(Current()?Rhi:nullptr);
		Pending.clear();
		Passes = {};
		Limit = ShadowSlots = 0;
		Vsm = {};
		VsmHistory = false;
		VsmSerial = 0;
		LastVsmKey = {};
		LastVsmSceneContent = 0;
		LocalHistory = false;
		LastLocalKey = {};
		LastLocalSceneContent = 0;
		Rhi = nullptr;
		return true;
	}

private:
	bool Capture(IRDGBuilder& G,FDirectPending& P)
	{
		auto& F = P.Frame;
		U64 Offset{};
		F.ReadbackBytes = ReportBytes;
		if (!Ring.Capture(F.Readback,G,{F.Report},F.ReadbackBytes,Offset)) return false;
		if (F.Inspect)
		{
			const U32 N = F.Width*F.Height;
			if (!Ring.Capture(F.Readback,G,{F.Terms},TermBytes(N),P.TermOffset) ||
				!Ring.Capture(F.Readback,G,{F.Pixels},PixelBytes(N),P.PixelOffset)) return false;
			F.ReadbackBytes += TermBytes(N)+PixelBytes(N);
		}
		if (ShadowSlots)
		{
			const U64 Bytes = F.Inspect?ShadowBytes(F):4*KShadowHeaderWords;
			if (!Ring.Capture(F.Readback,G,{F.Shadow},Bytes,P.ShadowOffset) ||
				!Ring.Capture(F.Readback,G,{F.ShadowReport},ReportBytes,P.ReportOffset)) return false;
			F.ReadbackBytes += Bytes+ReportBytes;
			if (F.Inspect)
			{
				const U32 N = F.Width*F.Height;
				if (!Ring.Capture(F.Readback,G,{F.ShadowTerms},TermBytes(N),P.VisibleTermOffset) ||
					!Ring.Capture(F.Readback,G,{F.ShadowPixels},PixelBytes(N),P.VisiblePixelOffset)) return false;
				F.ReadbackBytes += TermBytes(N)+PixelBytes(N);
			}
		}
		if (Vsm.Pages)
		{
			const U64 Bytes = 4ull*(F.Inspect?KVsmTableEnd:KVsmHeaderWords);
			if (!Ring.Capture(F.Readback,G,{F.Vsm.Meta},Bytes,P.MetaOffset) ||
				(F.Inspect && (!Ring.Capture(F.Readback,G,{F.Vsm.Depth},4*Vsm.DepthWords(),P.DepthOffset) ||
					!Ring.Capture(F.Readback,G,{F.Vsm.PageMeta},4*KVsmPageMetaWords(Vsm.Pages),P.PageMetaOffset))))
				return false;
			F.ReadbackBytes += 4ull*(F.Inspect?KVsmTableEnd+Vsm.DepthWords()+
				KVsmPageMetaWords(Vsm.Pages):KVsmHeaderWords);
		}
		const bool LocalVsm = Vsm.LocalLightShadows && Vsm.LocalPages!=0;
		if (LocalVsm)
		{
			const U64 Bytes = 4ull*(F.Inspect?Vsm.LocalMetaWords():KVsmLocalHeaderWords);
			if (!Ring.Capture(F.Readback,G,{F.Vsm.LocalMeta},Bytes,P.LocalMetaOffset)) return false;
			F.ReadbackBytes += Bytes;
			if (F.Inspect)
			{
				if (!Ring.Capture(F.Readback,G,{F.Vsm.LocalDepth},4ull*Vsm.LocalDepthWords(),P.LocalDepthOffset) ||
					!Ring.Capture(F.Readback,G,{F.Vsm.LocalPageMeta},
						4ull*KVsmLocalPageMetaWords(Vsm.LocalPages),P.LocalPageMetaOffset))
					return false;
				F.ReadbackBytes += 4ull*Vsm.LocalDepthWords()+
					4ull*KVsmLocalPageMetaWords(Vsm.LocalPages);
			}
		}
		return Ring.Record(F.Readback,G);
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Source,
		const FLightFrame& Table,const FLightGridFrame& Grid,const FSurfaceFrame& Receiver,
		bool Inspect,FDirectFrame& Out,std::string& Error) override
	{
		return RecordInternal(G,Slot,Camera,Source,Table,Grid,Receiver,nullptr,nullptr,Inspect,Out,Error);
	}

	bool RecordWithMaterial(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Source,
		const FLightFrame& Table,const FLightGridFrame& Grid,const FSurfaceFrame& Receiver,
		const FMaterialGBufferFrame* Material,const FPbrShadingDesc& Shading,
		bool Inspect,FDirectFrame& Out,std::string& Error) override
	{
		if (!Material || !Shading.Enabled)
			return Record(G,Slot,Camera,Source,Table,Grid,Receiver,Inspect,Out,Error);
		return RecordInternal(G,Slot,Camera,Source,Table,Grid,Receiver,nullptr,Material,Inspect,Out,Error);
	}

	bool RecordWithDeform(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Source,
		const FLightFrame& Table,const FLightGridFrame& Grid,const FSurfaceFrame& Receiver,
		const FVertexDeformFrame& Deform,bool Inspect,FDirectFrame& Out,std::string& Error) override
	{
		return RecordInternal(G,Slot,Camera,Source,Table,Grid,Receiver,&Deform,nullptr,Inspect,Out,Error);
	}

private:
	bool RecordInternal(IRDGBuilder& G,std::size_t Slot,const FView& Camera,const FDepthFrame& Source,
		const FLightFrame& Table,const FLightGridFrame& Grid,const FSurfaceFrame& Receiver,
		const FVertexDeformFrame* Deform,const FMaterialGBufferFrame* MaterialFrame,
		bool Inspect,FDirectFrame& Out,std::string& Error)
	{
		const bool DeformActive = Deform && Deform->ActiveInstances != 0u;
		Out = {};
		Error.clear();
		FDirectPending P;
		auto& F = P.Frame;
		PageStreaming::FTransferTicket UploadTicket;
		const auto Reject = [&](const char* Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			if (UploadTicket.Generation) (void)InvalidationUpload.Cancel(UploadTicket);
			return Fail(Error,Reason);
		};
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection) ||
			!Camera.Width || !Camera.Height || U64(Camera.Width)*Camera.Height>Limit)
			return Reject("Invalid direct lighting device, slot, inspection mode or extent");
		if (!Lights::MatchesGrid(G,Slot,Camera,Source,Table,Grid) ||
			!Surface::MatchesSurface(G,Slot,Camera,Source,Receiver))
			return Reject("Direct lighting requires matching depth, light table, grid and surface publications");
		if (MaterialFrame && (!MaterialFrame->Desc.Enabled ||
			!Detail::Material::MatchesMaterial(G,Slot,Camera,Source,Receiver,*MaterialFrame)))
			return Reject("Direct lighting requires a matching material GBuffer publication");

		if (ShadowSlots)
		{
			const auto& V = *Source.Recording->Inputs;
			if (!V.Budget.ShadowCasters || !Receiver.Differentials.IsValid() ||
				G.GetBufferSize(V.Culling)!=4*V.Budget.Words(V.Scene->HighWater))
				return Reject("Shadow visibility requires the full caster cut and receiver derivatives");
			if (V.Budget.VirtualShadowMap!=(Vsm.Pages!=0)) return Reject("Shadow producer disagrees with view budget");
			F.Vsm.Budget = Vsm;
			if (Grid.HighWater>ShadowSlots) return Reject("Shadow light slot capacity exceeded");
			P.Casters = V.Scene->Casters;
			P.SceneSlots = V.Scene->HighWater;
		}

		F.SceneSnapshot = Source.SceneSnapshot;
		F.GeometrySnapshot = Source.GeometrySnapshot;
		F.TextureSnapshot = Source.TextureSnapshot;
		F.SceneContentRevision = Source.SceneContentRevision;
		F.GeometryContentRevision = Source.GeometryContentRevision;
		F.TextureContentRevision = Source.TextureContentRevision;
		F.View = Source.View;
		F.Width = Source.Width;
		F.Height = Source.Height;
		F.Inspect = Inspect;
		P.Material = MaterialFrame != nullptr;
		F.HighWater = Grid.HighWater;
		F.Live = Grid.Live;
		F.Revision = Grid.Revision;
		F.TileCapacity = Grid.TileCapacity;
		if (DeformActive)
		{
			if (!Detail::VertexDeform::MatchesVertexDeform(G,*Deform) ||
				Deform->Recording->SceneSnapshot!=Source.SceneSnapshot ||
				Deform->Recording->GeometrySnapshot!=Source.GeometrySnapshot)
				return Reject("Direct lighting deformation does not belong to this depth publication");
			// The deformed VSM caster program occupies binding 18, which the
			// textured raster variant uses for its texture table.
			if (Vsm.Pages && Source.TextureSnapshot)
				return Reject("Deformed VSM does not support textured casters");
		}
		if (!Ring.Open(Slot,F.Readback)) return Reject("Direct readback ring full");
		const bool LocalVsm = Vsm.LocalLightShadows && Vsm.LocalPages!=0;
		FVsmCacheKey Key;
		FVsmInvalidations Invalidations;
		if (Vsm.Pages || LocalVsm)
		{
			Key.Scene = Source.Recording->Inputs->Scene->Session;
			Key.SceneContent = Source.SceneContentRevision;
			Key.GeometryContent = Source.GeometryContentRevision;
			Key.TextureContent = Source.TextureContentRevision;
			Key.LightRevision = Table.Revision;
			Key.Width = Camera.Width;
			Key.Height = Camera.Height;
			Key.FovBits = std::bit_cast<U32>(Camera.FovYRadians);
			Key.NearBits = std::bit_cast<U32>(Camera.NearZ);
			Key.FarBits = std::bit_cast<U32>(Camera.FarZ);
			Key.Budget = Vsm;
			F.Vsm.CacheSerial = ++VsmSerial;
			if (Vsm.Pages)
			{
			// Only a content or projection change invalidates. The per-frame
			// snapshots and the camera position are deliberately absent.
			const auto SceneRec = Source.Recording->Inputs->Scene;
			bool Full = !Vsm.StaticCache || !VsmHistory ||
				!Key.SameExceptSceneContent(LastVsmKey);
			U32 SceneCount = 0;
			if (!Full)
			{
				if (!SceneRec)
				{
					// Without the scene publication the local caveat cannot be
					// proven: keep the complete-pool fallback.
					Full = true;
				}
				else
				{
					SceneCount = static_cast<U32>(SceneRec->VsmInvalidations.size());
					if (Source.SceneContentRevision!=SceneRec->ContentRevision ||
						SceneRec->ForceFullInvalidation || SceneCount>KVsmMaxInvalidations)
						Full = true;
					else if (Source.SceneContentRevision==LastVsmSceneContent)
					{
						// The revision did not advance, so no scene record can
						// belong to this frame. Deformation records are still
						// valid because the rigid transforms did not change.
						if (SceneCount) Full = true;
					}
					else if (Source.SceneContentRevision!=LastVsmSceneContent+1)
					{
						// A skipped publication cannot be covered piecewise.
						Full = true;
					}
				}
			}
			const U32 DeformCount = DeformActive
				? static_cast<U32>(Deform->VsmInvalidations.size()) : 0u;
			const U64 TotalCount = U64(SceneCount)+DeformCount;
			if (!Full && TotalCount>KVsmMaxInvalidations) Full = true;
			const U32 Count = static_cast<U32>(TotalCount);
			F.Vsm.InvalidateCache = Full;
			Invalidations.Buffer = G.ImportExternalBuffer(VsmInvalidationDesc.DebugName,
				VsmInvalidations,VsmInvalidationDesc,ERHIBufferState::ShaderRead);
			if (!Invalidations.Buffer.IsValid())
				return Reject("VSM invalidation buffer import failed");
			if (!Full && Count)
			{
				std::vector<U32> Words(4u+KVsmInvalidationRecordWords*Count);
				Words[0] = Count;
				U32 RecordIndex = 0;
				if (SceneRec)
				{
					for (const auto& E : SceneRec->VsmInvalidations)
					{
						U32* R = Words.data()+4u+KVsmInvalidationRecordWords*RecordIndex++;
						R[0] = E.Geometry;
						R[1] = E.Flags;
						R[2] = 0;
						R[3] = 0;
						for (U32 J=0; J<12; ++J) R[4+J] = std::bit_cast<U32>(E.Row[J]);
					}
				}
				if (DeformActive)
				{
					for (const auto& E : Deform->VsmInvalidations)
					{
						U32* R = Words.data()+4u+KVsmInvalidationRecordWords*RecordIndex++;
						R[0] = E.Geometry;
						// Dynamic-only: a deformed caster must never dirty the
						// persistent static slice.
						R[1] = 2u;
						R[2] = std::bit_cast<U32>(E.BoundsPad);
						R[3] = 0;
						for (U32 J=0; J<12; ++J) R[4+J] = std::bit_cast<U32>(E.Row[J]);
					}
				}
				U64 Position{};
				if (!InvalidationUpload.Open(Slot,UploadTicket) ||
					!InvalidationUpload.Stage(UploadTicket,G,{Invalidations.Buffer},
						std::as_bytes(std::span(Words)),Position) ||
					!InvalidationUpload.Record(UploadTicket,G))
				{
					if (UploadTicket.Generation) (void)InvalidationUpload.Cancel(UploadTicket);
					return Reject("VSM invalidation upload failed");
				}
				Invalidations.Count = Count;
			}
			if (DeformActive && !Passes.Virtual.DeformedReady)
			{
				auto* Render = GetRenderService();
				auto* Library = GetShaderProgramLibrary();
				if (!Render || !Library || !Library->IsLibraryLoaded())
					return Reject("Deformed VSM requires renderer and shader library");
				const FComputePrograms Build{*Render,*Library,sizeof(Lights::FGridWork),Error};
				if (!Passes.Virtual.InitializeDeformed(Build))
					return Reject("Deformed VSM pipeline initialization failed");
			}
			P.InvalidationTicket = UploadTicket;
			}
			if (LocalVsm)
			{
				// The local cache has no per-bounds invalidation upload in Part A;
				// any scene-content or light/camera budget change rebuilds it.
				const bool Full = !Vsm.StaticCache || !LocalHistory ||
					!Key.SameExceptSceneContent(LastLocalKey) ||
					Source.SceneContentRevision!=LastLocalSceneContent;
				F.Vsm.LocalInvalidateCache = Full;
			}
		}
		if (!Passes.Add(G,Grid,Receiver,ShadowSlots!=0,F,Cache,Invalidations,LocalCache,
			DeformActive?Deform:nullptr,MaterialFrame!=nullptr,MaterialFrame) || !Capture(G,P))
			return Reject("Direct graph or readback recording failed");
		F.Recording = std::make_shared<const FDirectRecording>(FDirectRecording{
			Grid.Recording,Receiver.Recording,F});
		Pending[F.Readback.Index] = P;
		Out = F;
		Recording = true;
		const bool VsmEnabled = Vsm.Pages!=0;
		const bool LocalEnabled = LocalVsm;
		const U64 SceneContent = Source.SceneContentRevision;
		G.OnFrameSubmitted([this,Index=F.Readback.Index,Key,SceneContent,VsmEnabled,LocalEnabled,Inspect](
			const FRHIFrameReceipt& Receipt)
		{
			Recording = false;
			if (Receipt.Epoch)
			{
				Pending[Index].Receipt = Receipt;
				if (VsmEnabled)
				{
					// Only an accepted submission advances cache history.
					// A rejected graph never executed and never touched the pool.
					LastVsmKey = Key;
					LastVsmSceneContent = SceneContent;
					VsmHistory = true;
					Cache.Submitted(Inspect);
				}
				if (LocalEnabled)
				{
					LastLocalKey = Key;
					LastLocalSceneContent = SceneContent;
					LocalHistory = true;
					LocalCache.Submitted(Inspect);
				}
			}
			else
			{
				Pending[Index] = {};
				if (VsmEnabled) VsmHistory = false;
				if (LocalEnabled) LocalHistory = false;
			}
		});
		return true;
	}

public:
	bool Ready(const FDirectFrame& F) const override
	{
		return Current() && F.Readback.Index<Pending.size() && Ring.Ready(F.Readback) &&
			Pending[F.Readback.Index].Frame==F;
	}

	bool Matches(const FDirectFrame& F,const FRHIFrameReceipt& Receipt) const override
	{
		if (!Current() || Recording || F.Readback.Index>=Pending.size()) return false;
		const auto& P = Pending[F.Readback.Index];
		return Receipt.Epoch && P.Frame==F && P.Receipt.DeviceGeneration==Receipt.DeviceGeneration &&
			P.Receipt.Epoch==Receipt.Epoch && P.Receipt.Slot==Receipt.Slot;
	}

private:
	bool Decode(const FDirectPending& P,FDirectResult& R,std::string& Error) const
	{
		const auto& F = P.Frame;
		const auto Read = [&](auto& Data,U64 Offset)
		{
			return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Data)),Offset);
		};
		if (!Read(R.Header,0)) return Fail(Error,"Direct header readback failed");
		if (!DecodeHeader(F,R,Error)) return false;
		const auto ReadPixels = [&](FDirectResult& D,U64 TermOffset,U64 PixelOffset)
		{
			D.Terms.resize(U64(F.Width)*F.Height*KDirectTermWords);
			D.Pixels.resize(U64(F.Width)*F.Height*KDirectPixelWords);
			return Read(D.Terms,TermOffset) && Read(D.Pixels,PixelOffset) && CheckPixels(D);
		};
		if (F.Inspect && !ReadPixels(R,P.TermOffset,P.PixelOffset))
			return Fail(Error,"Direct lighting inspection readback or records invalid");
		if (!F.Shadow.IsValid()) return true;

		if (!Read(R.ShadowHeader,P.ShadowOffset) || !Read(R.ShadowReport,P.ReportOffset))
			return Fail(Error,"Shadow header readback failed");
		if (F.Vsm.Budget.Pages && (!Read(R.Vsm.Header,P.MetaOffset) || !CheckVsmHeader(P,R,Error)))
		{
			if (Error.empty()) Error = "VSM header readback failed";
			return false;
		}
		const bool LocalVsm = F.Vsm.Budget.LocalLightShadows && F.Vsm.Budget.LocalPages!=0;
		if (LocalVsm && (!Read(R.Vsm.Local.Header,P.LocalMetaOffset) || !CheckVsmLocalHeader(P,R,Error)))
		{
			if (Error.empty()) Error = "Local VSM header readback failed";
			return false;
		}
		if (R.ShadowHeader[15])
			return Fail(Error,std::format("Shadow trace fault {} in view {}",R.ShadowHeader[15],R.View));
		FDirectResult S;
		S.Header = R.ShadowReport;
		if (!DecodeHeader(F,S,Error) || !CheckShadowHeader(P,R,S,Error)) return false;
		if (!F.Inspect) return true;

		if (F.Vsm.Budget.Pages)
		{
			R.Vsm.Meta.resize(KVsmTableEnd);
			R.Vsm.Depth.resize(U64(KVsmPoolSlices)*R.Vsm.Header[2]*KVsmPageWords);
			R.Vsm.PageMeta.resize(KVsmPageMetaWords(R.Vsm.Header[2]));
			if (!Read(R.Vsm.Meta,P.MetaOffset) || !Read(R.Vsm.Depth,P.DepthOffset) ||
				!Read(R.Vsm.PageMeta,P.PageMetaOffset) || !CheckVsmTable(R.Vsm))
				return Fail(Error,"VSM inspection table, metadata or depth invalid");
		}
		if (LocalVsm)
		{
			R.Vsm.Local.Meta.resize(static_cast<std::size_t>(F.Vsm.Budget.LocalMetaWords()));
			R.Vsm.Local.Depth.resize(static_cast<std::size_t>(F.Vsm.Budget.LocalDepthWords()));
			R.Vsm.Local.PageMeta.resize(static_cast<std::size_t>(
				KVsmLocalPageMetaWords(F.Vsm.Budget.LocalPages)));
			if (!Read(R.Vsm.Local.Meta,P.LocalMetaOffset) ||
				!Read(R.Vsm.Local.Depth,P.LocalDepthOffset) ||
				!Read(R.Vsm.Local.PageMeta,P.LocalPageMetaOffset))
				return Fail(Error,"Local VSM inspection table, metadata or depth read failed");
			if (!CheckVsmLocalTable(P,R,Error))
				return !Error.empty()?false:Fail(Error,"Local VSM inspection table, metadata or depth invalid");
		}
		R.Shadow.resize(ShadowWords(F.Width*F.Height,F.HighWater,true));
		if (!Read(R.Shadow,P.ShadowOffset) ||
			!std::equal(R.ShadowHeader.begin(),R.ShadowHeader.end(),R.Shadow.begin()) ||
			!ReadPixels(S,P.VisibleTermOffset,P.VisiblePixelOffset) || !CheckShadowPixels(P,R,S))
			return Fail(Error,"Shadow visibility or lighting inspection invalid");
		R.ShadowTerms = std::move(S.Terms);
		R.ShadowPixels = std::move(S.Pixels);
		return true;
	}

public:
	bool Consume(const FDirectFrame& F,FDirectResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(F))
		{
			if (F.Vsm.Budget.Pages) VsmHistory = false;
			if (F.Vsm.Budget.LocalLightShadows && F.Vsm.Budget.LocalPages) LocalHistory = false;
			return Fail(Error,"Direct feedback stale or pending");
		}
		FDirectResult R;
		auto& P = Pending[F.Readback.Index];
		const bool Ok = Decode(P,R,Error);
		// The upload lane belongs to the same submission as the readback; both
		// are complete when Ready(F) holds. Reclaim it before dropping P.
		if (P.InvalidationTicket.Generation)
		{
			if (InvalidationUpload.Ready(P.InvalidationTicket))
				(void)InvalidationUpload.Retire(P.InvalidationTicket);
			else if (F.Vsm.Budget.Pages) VsmHistory = false;
		}
		if (!Ring.Retire(F.Readback)) return Fail(Error,"Direct feedback retirement failed");
		P = {};
		if (!Ok)
		{
			// A failed validation must never let the next frame trust the
			// cache history this frame committed on the GPU.
			if (F.Vsm.Budget.Pages) VsmHistory = false;
			if (F.Vsm.Budget.LocalLightShadows && F.Vsm.Budget.LocalPages) LocalHistory = false;
			R.Pixels.clear();
			R.Terms.clear();
			R.Shadow.clear();
			R.Vsm.Meta.clear();
			R.Vsm.Depth.clear();
			R.Vsm.PageMeta.clear();
			R.Vsm.Local.Meta.clear();
			R.Vsm.Local.Depth.clear();
			R.Vsm.Local.PageMeta.clear();
			R.ShadowTerms.clear();
			R.ShadowPixels.clear();
		}
		Out = std::move(R);
		return Ok;
	}
};
} // namespace

std::unique_ptr<IDirectLighting> MakeDirectLighting()
{
	return std::make_unique<FDirectLighting>();
}
} // namespace Maho::GpuScene
