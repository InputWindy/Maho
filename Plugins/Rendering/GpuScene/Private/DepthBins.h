/// Bounded two-ended face lists. NaniteClusterCulling.usf:627-658,
/// 899-952 and NaniteRasterBinning.usf:165-218. The same target owns
/// coverage and its routing lists until the last graph consumer finishes.
/// See docs/ue_distill/RenderHybridRaster.md.
#pragma once

#include <GpuScene/IDepthRaster.h>
#include "VertexDispatch.h"

namespace Maho::GpuScene::Detail::Depth
{
using namespace Vertex;

// Match KDepthRouteGlsl. A 2^15-pixel endpoint times 256 fits in
// 24 binary32 significant bits. Wider axes require a new route proof.
inline constexpr U32 KSubpixelBits = 8;
inline constexpr U32 KBinAxisLimit = 1u<<(23-KSubpixelBits);
inline constexpr U64 KCommandBytes = sizeof(FRHIDrawIndexedIndirectCommand);
inline constexpr U32 KMain = 1, KPost = 2, KReference = 3;
inline constexpr U64 KStatusBytes = 4*KDepthHeaderWords;
inline constexpr U64 KBinHeaderBytes = 4*KDepthBinWords;
inline constexpr U64 KBinCommandBytes = 4*KDepthBinCommands;
static_assert(KBinCommandBytes==KCommandBytes+KArgsBytes && KDepthBinCount==KReference);

inline constexpr U64 VisibilityBytes(U32 Pixels) { return 4ull*Pixels*KVisibilityWords; }
inline constexpr U64 OrderBytes(U32 Capacity) { return 8ull*Capacity; }

// Both targets share the same header, winner plane and two permutations.
// Temporal lists and witnesses are only allocated on the production target.
inline constexpr U64 TargetBytes(U32 Pixels,U32 Capacity,bool Inspect,U32 Samples,bool Temporal=false)
{
	const U64 Tasks = Temporal?Capacity:0;
	return KStatusBytes+VisibilityBytes(Pixels)+OrderBytes(Capacity)+
		4*(U64(Pixels)*(Inspect?2u:0u)+U64(Samples)*KDepthSampleWords+
			Tasks*(3u+(Inspect?KDepthWitnessWords:0u)));
}

inline constexpr U64 BinBytes(U32 Capacity)
{
	return Capacity?2*KBinHeaderBytes+4ull*128*Capacity:0;
}

inline constexpr U32 BinCount(bool Temporal,bool Inspect)
{
	return Temporal?(Inspect?3u:2u):1u;
}

inline constexpr U64 BinCommandOffset(U32 Phase)
{
	// Full: 5 words of cluster arguments. Temporal: 15 words before
	// the main, post, and (inspection only) reference argument pairs.
	return Phase?3*KCommandBytes+(Phase-1)*KBinCommandBytes:KCommandBytes;
}

inline constexpr U64 ArgumentBytes(bool Binned,bool Temporal,bool Inspect)
{
	return BinCommandOffset(Temporal?KMain:0)+(Binned?BinCount(Temporal,Inspect)*KBinCommandBytes:0);
}

struct FBinCapture
{
	U64 HeaderOffset{}, ControlOffset{};

	// Read the real commands even when rejected, for overflow diagnosis.
	template<class T>
	bool ReadStatus(const T& Read,const FDepthFrame& F,U64 Commands,FDepthResult& R) const
	{
		for (U32 I=0; I<BinCount(F.Sequence!=0,F.Inspect); ++I)
		{
			auto& Bin = R.Bins[I];
			const U64 Header = I==2?ControlOffset:HeaderOffset+I*KBinHeaderBytes;
			const U64 Draw = Commands+BinCommandOffset(F.Sequence?I+1:0);
			if (!Read(Bin.Header,Header) || !Read(Bin.Draw,Draw) ||
				!Read(Bin.Dispatch,Draw+KCommandBytes)) return false;
		}
		return true;
	}

	// The two production passes share the same storage ends. The full
	// control list uses its own cleared target and starts at offset zero.
	template<class T>
	bool ReadLists(const T& Read,const FDepthFrame& F,FDepthResult& R) const
	{
		U64 Front{}, Back{};
		for (U32 I=0; I<BinCount(F.Sequence!=0,true); ++I)
		{
			if (I!=1)
			{
				Front = (I==2?ControlOffset:HeaderOffset)+2*KBinHeaderBytes;
				Back = Front+4ull*128*F.Capacity;
			}
			auto& Bin = R.Bins[I];
			const U64 Hw = Bin.Header[0], Sw = Bin.Header[16];
			if (4*(Hw+Sw)>Back-Front) return false;
			Bin.Hardware.resize(Hw);
			Bin.Software.resize(Sw);
			Back -= 4*Sw;
			if ((Hw && !Read(Bin.Hardware,Front)) || (Sw && !Read(Bin.Software,Back))) return false;
			Front += 4*Hw;
			std::reverse(Bin.Software.begin(),Bin.Software.end());
		}
		return true;
	}
};

/// Bounded completion checks. No access to per-face storage on normal frames.
inline bool CheckBins(const FDepthFrame& F,const FDepthResult& R,std::string& Error)
{
	const bool Temporal = F.Sequence!=0;
	// Per-route software counters in the same order as depth header 17..24.
	constexpr std::array Sw{8u,12u,13u,10u,11u,9u,14u,15u};
	std::array<U64,Sw.size()> Total{};
	for (U32 I=0; I<BinCount(Temporal,F.Inspect); ++I)
	{
		const auto& B = R.Bins[I];
		const auto& H = B.Header;
		const U32 Faces = !Temporal || I==2?R.Faces:(I?R.PostFaces:R.MainFaces);
		if (U64(H[0])+H[1]+H[4]!=Faces || U64(H[2])+H[3]+H[5]!=H[0] ||
			(F.RasterType==ERasterType::Software && H[5]) || H[6]!=H[1] || H[7]>H[6] ||
			(H[6]==H[7] && H[8]) || U64(H[9])+H[11]+H[12]+H[13]!=H[8] ||
			H[11]>H[10] || H[10]-H[11]>H[9] || H[14]>H[10] || H[15]<H[14] || H[15]>2ull*H[14] ||
			H[13]!=0u || H[17]!=0u || H[16]>H[1] || ((H[1]==0u)!=(H[16]==0u)) ||
			B.Draw!=std::array{3u,H[0],0u,0u,0u} || B.Dispatch!=DispatchSize(H[16]))
			return Fail(Error,std::format("Invalid raster bin {} command, route or software totals",I));
		for (U32 J=0; J<Sw.size(); ++J)
		{
			const U32 Count = H[Sw[J]];
			if (I<2)
			{
				Total[J] += Count;
				if (Total[J]>R.Header[17+J]) return Fail(Error,"Software totals exceed depth totals");
			}
			else
			{
				// Both paths are subsets of their own full-draw counts.
				const U32 Full = R.ReferenceHeader[17+J];
				if (Count<Total[J] || (!R.Culled && Count!=Total[J]) || Count>Full ||
					Full-Count<R.Header[17+J]-Total[J] || (!H[0] && Full!=Count))
					return Fail(Error,"Raster reference route totals mismatch");
			}
		}
	}
	if (!R.Bins[0].Header[0] && !R.Bins[1].Header[0] &&
		!std::equal(Total.begin(),Total.end(),R.Header.begin()+17))
		return Fail(Error,"Unexpected hardware fragments with no hardware faces");
	return true;
}

/// Called only after the occlusion inspection verified its per-task lists.
/// Hardware entries carry the exact original face identity. Software entries
/// are one task index per cluster, because a software dispatch is grouped
/// per cluster. Translucent faces are deliberately in neither list, so the
/// face partition is checked by the bin header conservation identities.
inline bool CheckBinLists(const FDepthFrame& F,const FDepthResult& R,std::string& Error)
{
	const bool Temporal = F.Sequence!=0;
	std::vector<U32> Phase(R.Clusters,Temporal?KInvalid:0u);
	for (const U32 Task : R.MainTasks)
	{
		if (Task>=R.Clusters) return Fail(Error,"Invalid raster task phase");
		Phase[Task] = 0;
	}
	for (const U32 Task : R.PostTasks)
	{
		if (Task>=R.Clusters) return Fail(Error,"Invalid raster task phase");
		Phase[Task] = 1;
	}
	// Low nibble per hardware face: production reason+1. High nibble:
	// reference/control reason+1. Kind bit 0/1: hardware in production/
	// control. Bit 2/3: software cluster in production/control.
	std::vector<std::uint8_t> Seen(128ull*R.Clusters);
	std::vector<std::uint8_t> Kind(R.Clusters);
	for (U32 I=0; I<BinCount(Temporal,true); ++I)
	{
		const auto& B = R.Bins[I];
		const U32 Shift = I==2?4u:0u;
		const U32 KindShift = I==2?2u:0u;
		std::array<U32,5> Reasons{};
		if (B.Hardware.size()!=B.Header[0] || B.Software.size()!=B.Header[16])
			return Fail(Error,std::format("Invalid raster bin list extent in phase {}",I));
		for (const U32 Key : B.Hardware)
		{
			const U32 Task = RasterTask(Key), Reason = RasterReason(Key), Face = RasterFace(Key);
			if (Task>=R.Clusters || (I!=2 && Phase[Task]!=I) || Face>=128u ||
				!(Reason==1u || Reason==2u || Reason==4u))
				return Fail(Error,std::format("Invalid or duplicate raster bin key in phase {}",I));
			auto& Mark = Seen[Task*128ull+Face];
			if (Mark&(0xfu<<Shift))
				return Fail(Error,std::format("Duplicate raster bin face in phase {}",I));
			Mark |= static_cast<std::uint8_t>((Reason+1u)<<Shift);
			if (Kind[Task]&(1u<<(KindShift+1u)))
				return Fail(Error,std::format("Raster task appears in hardware and software in phase {}",I));
			Kind[Task] |= static_cast<std::uint8_t>(1u<<KindShift);
			++Reasons[Reason];
		}
		for (const U32 Task : B.Software)
		{
			if (Task>=R.Clusters || (I!=2 && Phase[Task]!=I))
				return Fail(Error,std::format("Invalid raster software cluster in phase {}",I));
			if (Kind[Task]&((1u<<KindShift)|(1u<<(KindShift+1u))))
				return Fail(Error,std::format("Invalid or duplicate raster software cluster in phase {}",I));
			Kind[Task] |= static_cast<std::uint8_t>(1u<<(KindShift+1u));
		}
		if (Reasons[1]!=B.Header[2] || Reasons[2]!=B.Header[3] || Reasons[4]!=B.Header[5])
			return Fail(Error,std::format("Raster bin hardware reason totals mismatch in phase {}",I));
	}
	if (!Temporal) return true;
	for (U32 Task=0; Task<R.Clusters; ++Task)
	{
		const U32 Production = Kind[Task]&3u, Control = (Kind[Task]>>2)&3u;
		if ((Production&1u) && !(Control&1u))
			return Fail(Error,std::format("Hardware face missing from raster control at task {}",Task));
		if ((Production&2u) && !(Control&2u))
			return Fail(Error,std::format("Software cluster missing from raster control at task {}",Task));
		if (Phase[Task]!=KInvalid && Production!=Control)
			return Fail(Error,std::format("Raster control routing differs at task {}",Task));
		if (Phase[Task]==KInvalid && Production)
			return Fail(Error,std::format("Culled raster task appears in production at task {}",Task));
		for (U32 Face=0; Face<128u; ++Face)
		{
			const U32 Mark = Seen[Task*128ull+Face];
			const U32 Product = Mark&15u, Reference = Mark>>4;
			if (Phase[Task]!=KInvalid && Product!=Reference)
				return Fail(Error,std::format("Raster control face reason differs at task {}, face {}",Task,Face));
		}
	}
	return true;
}
} // namespace Maho::GpuScene::Detail::Depth
