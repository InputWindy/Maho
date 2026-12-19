/// Same-graph directional virtual shadow maps. See docs/RENDER_VIRTUAL_SHADOW_MAP.md.
#pragma once

#include <GpuScene/IGpuScene.h>

#include <bit>

namespace Maho::GpuScene
{
inline constexpr U32 KVsmVersion = 2;
inline constexpr U32 KVsmHeaderWords = 64;
// Header word holding float bits of depthDeltaW = currentEyeW - cacheOriginW.
inline constexpr U32 KVsmHeaderDepthDeltaW = 56;
// Static/dynamic page separation report. Slice 0 is the merged dynamic depth
// consumed by Project; slice 1 is the persistent static depth cache
// (UE StaticCachedArrayIndex). See docs/RENDER_VIRTUAL_SHADOW_MAP.md.
inline constexpr U32 KVsmPoolSlices = 2;
inline constexpr U32 KVsmHeaderStaticDirtyPages = 53;
inline constexpr U32 KVsmHeaderDynamicDirtyPages = 57;
inline constexpr U32 KVsmHeaderStaticHitPages = 58;
inline constexpr U32 KVsmHeaderLocalInvalidations = 59;
inline constexpr U32 KVsmHeaderMergedPages = 60;
// Per-bounds invalidation upload: a four-word header followed by records of
// Geometry, Flags, two reserved words and the 3x4 row-major transform.
inline constexpr U32 KVsmInvalidationHeaderWords = 4;
inline constexpr U32 KVsmInvalidationRecordWords = 16;
inline constexpr U32 KVsmMaxInvalidations = 4096;
inline constexpr U32 KVsmInvalidationWords =
	KVsmInvalidationHeaderWords+KVsmInvalidationRecordWords*KVsmMaxInvalidations;
inline constexpr U32 KVsmLevels = 32;
inline constexpr U32 KVsmLevelWords = 16;
inline constexpr U32 KVsmPageSize = 128;
inline constexpr U32 KVsmPagesPerAxis = 128;
inline constexpr U32 KVsmPageWords = KVsmPageSize*KVsmPageSize;
inline constexpr U32 KVsmTableBase = KVsmHeaderWords+KVsmLevels*KVsmLevelWords;
inline constexpr U32 KVsmTableEnd = KVsmTableBase+KVsmLevels*KVsmPagesPerAxis*KVsmPagesPerAxis;
inline constexpr U32 KVsmTaskWords = 5;

/// Persistent physical page metadata (UE FPhysicalPageMetaData). Four words
/// per page: flags, owner level, owner page (x | y<<8), LastRequestedFrame.
/// The header holds committed level anchors, transient per-level request
/// counters and the eviction-candidate list control words.
inline constexpr U32 KVsmPageMetaHeaderWords = 256;
inline constexpr U32 KVsmPageMetaPageWords = 4;
inline constexpr U32 KVsmPageMetaValid = 1;
inline constexpr U32 KVsmPageMetaDirtyDynamic = 2;
inline constexpr U32 KVsmPageMetaDirty = KVsmPageMetaDirtyDynamic;
inline constexpr U32 KVsmPageMetaPinned = 4;
inline constexpr U32 KVsmPageMetaDirtyStatic = 8;
inline constexpr U32 KVsmPageMetaInvDynamic = 16;
inline constexpr U32 KVsmPageMetaInvStatic = 32;
// Page-table entry dirty bits (VS_DIRTY_DYNAMIC / VS_DIRTY_STATIC).
inline constexpr U32 KVsmTableDirtyDynamic = 1u<<26u;
inline constexpr U32 KVsmTableDirtyStatic = 1u<<27u;
inline constexpr U32 KVsmTableDirtyAny = KVsmTableDirtyDynamic|KVsmTableDirtyStatic;
inline constexpr U32 KVsmPageAnchorBase = 32;
inline constexpr U32 KVsmPageAnchorWords = 4;
inline constexpr U32 KVsmPageCountBase = 160;
inline constexpr U32 KVsmPageListCursor = 224;
inline constexpr U32 KVsmPageListCount = 225;
inline constexpr U32 KVsmPageListCandidates = 226;

// ---------------------------------------------------------------------------
// Local-light (Point / Spot) virtual shadow maps. Independent buffers and
// page tables; the directional constants and layouts above stay untouched.
// UE 5.6.1 VirtualShadowMapArray.h / VirtualShadowMapDefinitions.h and
// RadiusLightComponent LocalLightSceneProxy semantics.
// ---------------------------------------------------------------------------
inline constexpr U32 KVsmLocalVersion = 1;
inline constexpr U32 KVsmLocalHeaderWords = 64;
inline constexpr U32 KVsmLocalMaxLights = 16;
inline constexpr U32 KVsmLocalMaxFaces = 64;
inline constexpr U32 KVsmLocalPageSize = 128;
inline constexpr U32 KVsmLocalPageWords = KVsmLocalPageSize*KVsmLocalPageSize;
inline constexpr U32 KVsmLocalMipLevels = 4;
// Page table per face: 8x8 + 4x4 + 2x2 + 1x1 = 85 entries.
inline constexpr U32 KVsmLocalFacePages = 64+16+4+1;
inline constexpr U32 KVsmLocalLightWords = 16;
inline constexpr U32 KVsmLocalFaceWords = 24;
inline constexpr U32 KVsmLocalLightBase = KVsmLocalHeaderWords;
inline constexpr U32 KVsmLocalFaceBase = KVsmLocalLightBase+KVsmLocalMaxLights*KVsmLocalLightWords;
inline constexpr U32 KVsmLocalTableBase = KVsmLocalFaceBase+KVsmLocalMaxFaces*KVsmLocalFaceWords;
inline constexpr U32 KVsmLocalTableEnd = KVsmLocalTableBase+KVsmLocalMaxFaces*KVsmLocalFacePages;
inline constexpr U32 KVsmLocalTaskWords = 5;
inline constexpr U32 KVsmLocalPoolSlices = 2;
inline constexpr U32 KVsmLocalPageMetaHeaderWords = 256;
inline constexpr U32 KVsmLocalPageMetaPageWords = 4;
// Local table entry bits mirror the directional table contract:
// bit31 valid mapping, bit30 this-level physical page (not an LOD alias),
// bit29 request, bit28 coarse ancestor request, bit27 static dirty,
// bit26 dynamic dirty, bits20..25 LODOffset, bits0..19 physical page index.
inline constexpr U32 KVsmLocalTableValid = 0x80000000u;
inline constexpr U32 KVsmLocalTableWrite = 0x40000000u;
inline constexpr U32 KVsmLocalTableResident = KVsmLocalTableValid|KVsmLocalTableWrite;
inline constexpr U32 KVsmLocalTableIndex = (1u<<20u)-1u;
inline constexpr U32 KVsmLocalTableRequest = 1u<<29u;
inline constexpr U32 KVsmLocalTableAncestor = 1u<<28u;
inline constexpr U32 KVsmLocalTableDirtyStatic = 1u<<27u;
inline constexpr U32 KVsmLocalTableDirtyDynamic = 1u<<26u;
inline constexpr U32 KVsmLocalTableDirtyAny = KVsmLocalTableDirtyDynamic|KVsmLocalTableDirtyStatic;
inline constexpr U32 KVsmLocalPageMetaValid = 1;
inline constexpr U32 KVsmLocalPageMetaDirtyDynamic = 2;
inline constexpr U32 KVsmLocalPageMetaDirtyStatic = 8;
// Header word indices of the local meta buffer.
inline constexpr U32 KVsmLocalHeaderVersion = 0;
inline constexpr U32 KVsmLocalHeaderFault = 1;
inline constexpr U32 KVsmLocalHeaderPages = 2;
inline constexpr U32 KVsmLocalHeaderClusters = 3;
inline constexpr U32 KVsmLocalHeaderLights = 4;
inline constexpr U32 KVsmLocalHeaderFaces = 5;
inline constexpr U32 KVsmLocalHeaderRequests = 6;
inline constexpr U32 KVsmLocalHeaderMapped = 7;
inline constexpr U32 KVsmLocalHeaderStaticDirty = 8;
inline constexpr U32 KVsmLocalHeaderDynamicDirty = 9;
inline constexpr U32 KVsmLocalHeaderStaticHits = 10;
inline constexpr U32 KVsmLocalHeaderOverflow = 11;
inline constexpr U32 KVsmLocalHeaderTasks = 12;
inline constexpr U32 KVsmLocalHeaderAncestors = 13;
inline constexpr U32 KVsmLocalHeaderSkippedLights = 14;
inline constexpr U32 KVsmLocalHeaderRasterWrites = 16;
inline constexpr U32 KVsmLocalHeaderRasterRejects = 17;
inline constexpr U32 KVsmLocalHeaderNormalBias = 37;
inline constexpr U32 KVsmLocalHeaderFilterType = 38;
inline constexpr U32 KVsmLocalHeaderFinalize = 44;
inline constexpr U32 KVsmLocalHeaderCacheFlags = 45;
inline constexpr U32 KVsmLocalHeaderNewRequests = 46;
inline constexpr U32 KVsmLocalHeaderHits = 47;
inline constexpr U32 KVsmLocalHeaderInvalidated = 48;
inline constexpr U32 KVsmLocalHeaderRetained = 49;
inline constexpr U32 KVsmLocalHeaderSerialLo = 50;
inline constexpr U32 KVsmLocalHeaderSerialHi = 51;
inline constexpr U32 KVsmLocalHeaderNewPages = 52;
inline constexpr U32 KVsmLocalHeaderStaticDirtyAlt = 53;
inline constexpr U32 KVsmLocalHeaderDynamicDirtyAlt = 57;
inline constexpr U32 KVsmLocalHeaderStaticHitAlt = 58;
inline constexpr U32 KVsmLocalHeaderMergedPages = 60;
// Light snapshot in the persistent local PageMeta header, used to detect
// position/direction/radius/type changes exactly across frames.
inline constexpr U32 KVsmLocalPageMetaLightSnapshot = 0;
inline constexpr U32 KVsmLocalPageMetaLightSnapshotWords = 12;
inline constexpr U32 KVsmLocalPageMetaLightCount = 192;
inline constexpr U32 KVsmLocalPageMetaFaceCount = 193;
// One local light snapshot: type, source slot, world position xyz,
// direction xyz, radius, tanHalf, cosOuter, face count.
inline constexpr U32 KVsmLocalSnapshotWords = 12;

[[nodiscard]] inline constexpr U32 VsmNextPowerOfTwo(U32 Value)
{
	U32 Power = 1;
	while (Power<Value) Power <<= 1;
	return Power;
}

/// Words of the persistent PageMeta buffer for one physical page budget.
[[nodiscard]] inline constexpr U64 KVsmPageMetaWords(U32 Pages)
{
	return KVsmPageMetaHeaderWords+U64(KVsmPageMetaPageWords)*Pages+2ull*VsmNextPowerOfTwo(Pages);
}

/// Local page-table mip geometry (level 0: 8x8 pages, level 3: 1x1).
[[nodiscard]] inline constexpr U32 VsmLocalMipPageCount(U32 Mip)
{
	return Mip==0u?64u:Mip==1u?16u:Mip==2u?4u:Mip==3u?1u:0u;
}

/// First entry of a mip inside one face's 85-entry page table.
[[nodiscard]] inline constexpr U32 VsmLocalMipOffset(U32 Mip)
{
	return Mip==0u?0u:Mip==1u?64u:Mip==2u?80u:Mip==3u?84u:KVsmLocalFacePages;
}

/// Pages per axis at one local mip (8, 4, 2, 1).
[[nodiscard]] inline constexpr U32 VsmLocalMipDimPages(U32 Mip)
{
	return Mip<KVsmLocalMipLevels?(8u>>Mip):0u;
}

/// Virtual texels per axis at one local mip (1024, 512, 256, 128).
[[nodiscard]] inline constexpr U32 VsmLocalMipResolution(U32 Mip)
{
	return VsmLocalMipDimPages(Mip)*KVsmLocalPageSize;
}

[[nodiscard]] inline constexpr U64 KVsmLocalPageMetaWords(U32 Pages)
{
	return KVsmLocalPageMetaHeaderWords+U64(KVsmLocalPageMetaPageWords)*Pages;
}

/// UE 5.6 VirtualShadowMapPageMarking / ProjectionCommon cube face selection.
/// Maho world handedness (+X right, +Y up, -Z forward) is irrelevant here:
/// only the absolute dominant axis and its sign choose the face.
[[nodiscard]] inline U32 VsmLocalCubeFaceIndex(const FVec3& Dir)
{
	const float X = Dir.X<0?-Dir.X:Dir.X, Y = Dir.Y<0?-Dir.Y:Dir.Y, Z = Dir.Z<0?-Dir.Z:Dir.Z;
	if (X>=Y && X>=Z) return Dir.X>=0?0u:1u;
	if (Y>=Z) return Dir.Y>=0?2u:3u;
	return Dir.Z>=0?4u:5u;
}

/// Right-handed cube face basis: OutU x OutV == OutW, with OutW pointing
/// from the light to the receiver. Faces +X/-X/+Y/-Y/+Z/-Z are 0..5.
inline void VsmLocalCubeFaceBasis(U32 Face,FVec3& OutU,FVec3& OutV,FVec3& OutW)
{
	switch (Face)
	{
	case 0: OutW = {1,0,0}; OutU = {0,0,-1}; OutV = {0,1,0}; break;
	case 1: OutW = {-1,0,0}; OutU = {0,0,1}; OutV = {0,1,0}; break;
	case 2: OutW = {0,1,0}; OutU = {1,0,0}; OutV = {0,0,-1}; break;
	case 3: OutW = {0,-1,0}; OutU = {1,0,0}; OutV = {0,0,1}; break;
	case 4: OutW = {0,0,1}; OutU = {1,0,0}; OutV = {0,1,0}; break;
	default: OutW = {0,0,-1}; OutU = {-1,0,0}; OutV = {0,1,0}; break;
	}
}

/// Monotonic local depth key shared with the shaders: positive inverse
/// depth Near/z in (0,1]; zero stays reserved for an empty texel.
[[nodiscard]] inline U32 VsmLocalDepthKey(float Near,float Z)
{
	if (!(Z>0.0f) || !(Near>0.0f)) return 0u;
	return std::bit_cast<U32>(Near/Z);
}

enum class EVsmFilterType : U32
{
	Point = 0, // UE SampleVirtualShadowMapDirectional (RayCount == 0 single-tap fallback)
	Smrt = 1, // UE TraceDirectional + SMRTRayCast (default)
};

/// Zero-initialization leaves the original geometry visibility producer
/// selected. Clusters bounds the complete caster cut, including offscreen work.
/// The SMRT defaults mirror UE 5.6 r.Shadow.Virtual.SMRT.*Directional and
/// UDirectionalLightComponent::LightSourceAngle.
struct FVsmBudget
{
	U32 Pages{}, Clusters{};
	float ResolutionLodBias{}; // additive to the projection scale, lower requests finer pages
	float NormalBias = 0.5f; // UE r.Shadow.Virtual.NormalBias; 0 disables the receiver offset
	EVsmFilterType FilterType = EVsmFilterType::Smrt;
	U32 SmrtRayCount = 7; // RayCountDirectional, [1,64]
	U32 SmrtSamplesPerRay = 8; // SamplesPerRayDirectional, [1,64]
	float SmrtRayLengthScale = 1.5f; // RayLengthScaleDirectional, finite and > 0
	float SmrtExtrapolateMaxSlope = 5.0f; // ExtrapolateMaxSlopeDirectional in centimetres per t, finite and >= 0
	float SmrtTexelDitherScale = 2.0f; // TexelDitherScaleDirectional, finite and >= 0
	float SmrtSourceAngleDegrees = 0.5357f; // full sun angle, [0,60]; SourceRadius = sin(half angle)
	/// Persistent static page cache (directional only). Disabling it is the
	/// exact per-frame redraw baseline used for equivalence tests/diagnostics.
	bool StaticCache = true;

	/// Local Point/Spot VSM is entirely opt-in. All local buffers, passes and
	/// the VS_FLAG_LOCAL_VSM cache-flag bit stay untouched while this is false.
	bool LocalLightShadows = false;
	U32 LocalPages = 0;
	U32 LocalClusters = 0;
	float LocalNormalBias = 0.5f;

	[[nodiscard]] constexpr U64 MetaWords() const { return KVsmTableEnd+U64(KVsmTaskWords)*Clusters; }
	[[nodiscard]] constexpr U64 DepthWords() const { return U64(KVsmPoolSlices)*KVsmPageWords*Pages; }
	[[nodiscard]] constexpr U64 LocalMetaWords() const
	{
		return KVsmLocalTableEnd+U64(KVsmLocalTaskWords)*LocalClusters;
	}
	[[nodiscard]] constexpr U64 LocalDepthWords() const
	{
		return U64(KVsmLocalPoolSlices)*KVsmLocalPageWords*LocalPages;
	}
	[[nodiscard]] constexpr U64 LocalCaptureBytes(bool Inspect) const
	{
		if (!LocalLightShadows || !LocalPages) return 0;
		return 4*(Inspect ? LocalMetaWords()+LocalDepthWords()+KVsmLocalPageMetaWords(LocalPages)
			: KVsmLocalHeaderWords);
	}
	[[nodiscard]] constexpr U64 CaptureBytes(bool Inspect) const
	{
		const U64 Directional = Pages ? 4*(Inspect ? KVsmTableEnd+DepthWords()+KVsmPageMetaWords(Pages)
			: KVsmHeaderWords) : 0;
		return Directional+LocalCaptureBytes(Inspect);
	}
	[[nodiscard]] bool operator==(const FVsmBudget&) const noexcept = default;
};

/// Owned by FDirectFrame. Access within this graph and this view only.
/// Meta is the report, projection levels, page table and compacted tasks.
/// Depth is a contiguous array of physical pages, Arguments a dispatch command.
struct FVsmFrame
{
	FVsmBudget Budget;
	FRDGBufferHandle Meta, Depth, Arguments, PageMeta;
	/// Monotonic per-record frame serial used as the page age. Rejected
	/// frames advance it but never commit cache history.
	U64 CacheSerial{};
	/// True when the host invalidated the persistent cache for this frame.
	bool InvalidateCache{};
	// Local-light VSM graph handles. All default-invalid when local shadows
	// are disabled, so no local buffer is allocated for pre-existing frames.
	FRDGBufferHandle LocalMeta, LocalDepth, LocalArguments, LocalPageMeta;
	/// True when the host invalidated the persistent local static cache.
	bool LocalInvalidateCache{};
	[[nodiscard]] bool operator==(const FVsmFrame&) const noexcept = default;
};

struct FVsmLocalReport
{
	/// Header word meanings are documented by KVsmLocalHeader* constants:
	/// 0 version, 1 fault, 2 physical pages, 3 task clusters, 4 active
	/// shadow-casting local lights, 5 active faces, 6 primary requests,
	/// 7 mapped pages, 8/53 static dirty, 9/57 dynamic dirty, 10/58 static
	/// hits, 11 overflow pages, 12 tasks, 13 ancestor requests, 14 skipped
	/// lights, 16 raster writes, 17 raster rejections, 37 normal bias,
	/// 38 filter type, 44 completion finalization, 45 cache flags, 46 new
	/// requests, 47 cache hits, 48 invalidated pages, 49 retained pages,
	/// 50..51 frame serial, 52 newly allocated pages, 60 merged pages.
	std::array<U32,KVsmLocalHeaderWords> Header{};
	/// Inspection only. Meta includes header, light/face records, the complete
	/// local page table and compacted tasks. Depth is both persistent slices.
	std::vector<U32> Meta, Depth, PageMeta;
	U32 Fault{};
	U32 LocalLights{};
	U32 LocalFaces{};
	U32 MappedPages{};
	U32 OverflowPages{};
	U32 RequestedPages{};
	U32 CacheHits{};
	U32 StaticDirtyPages{};
	U32 DynamicDirtyPages{};
	U32 MergedPages{};
	U32 SkippedLights{};
	U32 Tasks{};
};

struct FVsmReport
{
	// Version, fault, physical and cluster capacities, light slot + 1,
	// active levels, requested/mapped pages, casters, tasks, faces,
	// writes, masks/rejections, VT samples/requests, coarse/unserved.
	// 45 cache flags (bit0 enabled, bit1 full invalidate; Setup also sets
	// bit1 when the depth anchor guard overflows), 46 new requests,
	// 47 cache hits, 48 invalidated pages, 49 retained cached pages,
	// 50..51 frame serial low/high, 52 newly allocated (dirty) pages,
	// 53 static-layer dirty pages, 54 new ancestor requests, 55 new exact
	// requests, 56 float bits of depthDeltaW = currentEyeW - cacheOriginW
	// (canonical +0 on a fully invalidated frame), 57 dynamic-layer dirty
	// pages, 58 static-layer hit pages with no redraw, 59 pages hit by a
	// per-bounds local invalidation, 60 pages merged by Vsm.Merge (equal to
	// 57), 61..63 are zero.
	std::array<U32,KVsmHeaderWords> Header{};
	// Inspection only. Meta includes the header through the last table
	// entry. Physical pages are the complete persistent pool. PageMeta is
	// header, physical page metadata and the eviction list.
	std::vector<U32> Meta, Depth, PageMeta;
	/// Local Point/Spot VSM report. Empty when LocalLightShadows is disabled.
	FVsmLocalReport Local;
};
} // namespace Maho::GpuScene
