/// Graphics queue only. Each completion ticket owns its immutable
/// dimensions, raster commands and optionally all levels of the real HZB.
#include "DepthHistory.h"
#include "DepthPublication.h"
#include "VertexDeformPublication.h"

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace Detail::Depth;
using namespace PageStreaming;

struct FDepthPending
{
	FDepthFrame Frame;
	FHistoryDraft History;
	FBinCapture Bins;
	U64 CommandOffset{}, PyramidOffset{};
	U64 MainOffset{}, FirstPyramidOffset{}, ReferenceOffset{}, HistoryOffset{};
	U32 Samples{};
};

struct FInspection
{
	FRDGBufferHandle Main, Pyramid, Reference, History;
};

bool CompleteCommands(const FDepthFrame& F,const FDepthResult& R)
{
	const U32 Main = R.MainArguments[1], Post = R.PostArguments[1];
	const auto Count = [](U32 Tasks,U32 Faces){ return Tasks<=Faces && Faces<=128ull*Tasks; };
	return R.MainArguments==std::array{KDepthClusterIndices,Main,0u,0u,0u} &&
		R.PostArguments==std::array{KDepthClusterIndices,Post,0u,0u,0u} &&
		U64(Main)+R.Deferred==R.Clusters && R.Deferred==R.Retested && U64(Post)+R.Culled==R.Retested &&
		R.Deferred<=R.Matched && R.Matched<=R.Clusters && (F.HistorySnapshot || !R.Matched) &&
		Count(Main,R.MainFaces) && Count(Post,R.PostFaces) && Count(R.Culled,R.CulledFaces) &&
		U64(R.MainFaces)+R.PostFaces+R.CulledFaces==R.Faces && (Main || Post || !R.Fragments);
}

// Decode the inspection depth plane from the winning pair. No separate
// depth competition is allowed, including at the finite far plane.
bool DecodeVisibility(const FWords& Visibility,U32 Clusters,U32 Accepted,FWords& Depth,bool FirstPass=false)
{
	Depth.resize(Visibility.size()/KVisibilityWords);
	U32 Covered = 0;
	for (U32 I=0; I<Depth.size(); ++I)
	{
		const U32 Low = Visibility[2*I], Z = Visibility[2*I+1];
		if (!Low)
		{
			if (Z) return false;
			continue;
		}
		if (VisibilityRank(Low)>=Clusters || Z>Bits(1.0f)) return false;
		Depth[I] = Z+1;
		++Covered;
	}
	// The production acceptance counter covers both draws. A camera
	// motion can leave the first plane empty and reveal post winners.
	return Covered<=Accepted && (FirstPass || Covered || !Accepted);
}

// Diagnostic only. Verify recorded work against the actual draw lists.
// Production does not read or reconstruct the per-task partition.
bool CheckInspection(const FDepthFrame& F,const FDepthResult& R,std::string& Error)
{
	const auto& H = R.ReferenceHeader;
	if (!std::equal(H.begin(),H.begin()+12,R.Header.begin()) || H[12] || H[13] ||
		H[17]!=U64(H[18])+H[19]+H[21]+H[22] || H[21]>H[20] || H[20]-H[21]>H[22] ||
		H[23]>H[20] || H[23]>H[24] || H[24]>2ull*H[23] || (!F.TextureSnapshot && H[23]))
		return Fail(Error,std::format("Unculled reference invalid, fault {} at task {}, face {}, {} {}",
			H[13],H[14],H[15],H[13]==35u?"pixel":"corner",H[16]));
	for (U32 I=17; I<=24; ++I)
		if (H[I]<R.Header[I] || (!R.Culled && H[I]!=R.Header[I]))
			return Fail(Error,std::format("Unculled fragment counter {} mismatch: {} vs {}",I,H[I],R.Header[I]));
	std::vector<U32> Membership(R.Clusters);
	const auto Mark = [&](const FWords& List,U32 Mask)
	{
		for (U32 Task : List)
		{
			if (Task>=R.Clusters || (Membership[Task]&Mask)) return false;
			Membership[Task] |= Mask;
		}
		return true;
	};
	if (!Mark(R.MainTasks,1) || !Mark(R.DeferredTasks,2) || !Mark(R.PostTasks,4))
		return Fail(Error,"Invalid or duplicated occlusion task");
	// The first winner must have been submitted in the first draw. Any
	// change, including a tie resolved by identity, requires a post task.
	const auto From = [&](U32 Low,U32 Mask)
	{
		return (Membership[R.RankToTask[VisibilityRank(Low)]]&Mask)!=0;
	};
	for (U32 I=0; I<R.Depth.size(); ++I)
	{
		const auto Key = [I](const FWords& V){ return Pair(V[2*I],V[2*I+1]); };
		const U64 Main = Key(R.MainVisibility), Final = Key(R.Visibility), Full = Key(R.ReferenceVisibility);
		if (Final!=Full || Main>Final || (Main && !From(Lo(Main),1)) ||
			(Main!=Final && !From(Lo(Final),4)))
			return Fail(Error,std::format("View {} snapshot {} visibility mismatch at ({},{}): first {}, final {}, reference {}",
				F.View,F.SceneSnapshot,I%F.Width,I/F.Width,Main,Final,Full));
	}
	U32 Matched{};
	for (U32 I=0; I<R.Clusters; ++I)
	{
		const U32 A = R.Witnesses[I*KDepthWitnessWords], B = R.Witnesses[I*KDepthWitnessWords+8];
		const bool Deferred = A==5;
		const U32 Expected = Deferred?(B==5?2u:6u):1u;
		if ((!F.HistorySnapshot?A!=1:A<2 || A>5) ||
			(Deferred?B<3 || B>5:B!=0) || Membership[I]!=Expected)
			return Fail(Error,std::format("Occlusion task {} partition mismatch, states {}/{}",I,A,B));
		Matched += A>=3?1u:0u;
	}
	return Matched==R.Matched || Fail(Error,"Occlusion instance match count mismatch");
}

class FDepthRaster final : public IDepthRaster
{
	IRHI* Rhi{};
	U64 Device{};
	U32 Limit{}, SampleLimit{}, RasterLimit{};
	ERasterType Mode{};
	bool Inspection{}, Recording{}, Temporal{};
	FRHIRasterCapabilities Caps;
	FDepthPasses Passes;
	FDepthHistory History;
	FPageTransferRing Ring;
	std::vector<FDepthPending> Pending;

	bool Current() const
	{
		return Limit && Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(U32 MaxPixels,bool EnableInspection,U32 MaxSamples,std::string& Error,
		U32 OcclusionCapacity,ERasterType RasterType,U32 RasterCapacity) override
	{
		Error.clear();
		const bool Binned = RasterType!=ERasterType::Hardware;
		if (RasterType>ERasterType::Software || (Binned && !RasterCapacity) ||
			RasterCapacity>KVertexCapacity || OcclusionCapacity>KVertexCapacity)
			return Fail(Error,"Invalid raster type or task capacity");
		// Both limits apply to the same sealed vertex queue. A direct
		// hardware draw also needs the two visibility permutations.
		const bool TwoPass = OcclusionCapacity!=0;
		const U32 Capacity = (std::min)(RasterCapacity?RasterCapacity:KVertexCapacity,
			TwoPass?OcclusionCapacity:KVertexCapacity);
		const U64 Extra = BinBytes(Binned?Capacity:0);
		const U64 Bytes = TargetBytes(MaxPixels,Capacity,EnableInspection,MaxSamples,TwoPass)+Extra;
		// For area p, ceil(w/2)*ceil(h/2) <= ceil(p/2). The 1xN
		// pyramid realizes this bound, including all odd final children.
		const U64 Words = FDepthLayout(MaxPixels,1).Words;
		if (Rhi || !MaxPixels || (!EnableInspection && MaxSamples) ||
			Bytes>4ull*KMaxWords || Words>KMaxWords)
			return Fail(Error,"Invalid raster lifetime, pixel capacity or sample budget");
		Rhi = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		Device = Rhi && Rhi->IsInitialized()?Rhi->GetDeviceGeneration():0;
		if (!Device || !Rhi->GetFramesInFlight() || Rhi->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Raster requires device, renderer and shader library");
		Caps = GetRHIRasterCapabilities(Rhi);
		if (!Rhi->GetCapabilities().bShaderBufferInt64Atomics)
			return Fail(Error,"Visibility requires enabled shaderInt64 and 64-bit storage buffer atomics");
		if (!Caps.bVertexPipelineStoresAndAtomics || !Caps.bFragmentStoresAndAtomics ||
			!Caps.bSingleSampleNoAttachments || !Caps.MaxRasterWidth || !Caps.MaxRasterHeight)
			return Fail(Error,"Storage-only raster features unavailable");
		if (Binned && Caps.SubPixelPrecisionBits!=KSubpixelBits)
			return Fail(Error,"Binned raster requires an eight-bit device subpixel grid");
		if (!Passes.Initialize(*Render,*Library,TwoPass,Binned,Error)) return false;
		const U32 Frames = Lo(Rhi->GetFramesInFlight());
		Pending.resize(Frames);
		U64 DataBytes = (EnableInspection?Bytes+4*Words:KStatusBytes)+
			ArgumentBytes(Binned,TwoPass,EnableInspection);
		// Inspection already captures the entire target. Otherwise copy
		// only the used bin headers from the appended range.
		if (Binned && !EnableInspection) DataBytes += BinCount(TwoPass,false)*KBinHeaderBytes;
		if (TwoPass)
		{
			// First winners and pyramid, unculled control, optional old pyramid.
			if (EnableInspection) DataBytes += 8*Words+VisibilityBytes(MaxPixels)+
				TargetBytes(MaxPixels,Capacity,false,0)+Extra;
			if (!History.Initialize(*Rhi,Frames,4*Words))
			{
				History.Release(Rhi);
				return Fail(Error,"Depth history allocation failed");
			}
		}
		const U32 Copies = EnableInspection?(TwoPass?7u:3u):(Binned?3u:2u);
		if (!Ring.Initialize(*Rhi,ETransfer::Readback,{Frames,Copies,DataBytes}))
		{
			History.Release(Rhi);
			return Fail(Error,"Depth feedback allocation failed");
		}
		Inspection = EnableInspection;
		Limit = MaxPixels;
		SampleLimit = MaxSamples;
		Temporal = TwoPass;
		Mode = RasterType;
		RasterLimit = Capacity;
		return true;
	}

	bool Close() override
	{
		if (Recording || !Ring.Close()) return false;
		History.Release(Current()?Rhi:nullptr);
		Pending.clear();
		Passes = {};
		Limit = 0;
		Rhi = nullptr;
		return true;
	}

private:
	bool RenderView(IRDGBuilder& G,const FSceneFrame& S,const GeometryGpu::FGeometryFrame& Geo,
		const TextureGpu::FTextureFrame& Tex,const FVertexFrame& V,FDepthWork Work,FDepthPending& P)
	{
		auto& F = P.Frame;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		const U32 Pixels = F.Width*F.Height;
		const bool Binned = F.RasterType!=ERasterType::Hardware;
		const U64 PixelBytes = VisibilityBytes(Pixels);
		const U64 Prefix = TargetBytes(Pixels,F.Capacity,F.Inspect,P.Samples,Temporal);
		const U64 ControlPrefix = TargetBytes(Pixels,F.Capacity,false,0);
		const U64 Extra = BinBytes(Binned?F.Capacity:0);
		const U64 Bytes = Prefix+Extra;
		const U64 PyramidBytes = 4*FDepthLayout(F.Width,F.Height).Words;
		const U64 CommandBytes = ArgumentBytes(Binned,Temporal,F.Inspect);
		F.Depth = G.CreateTransientBuffer({Bytes,Usage|EUsage::TransferDst,Memory,"Depth.Target"});
		F.Arguments = G.CreateTransientBuffer({CommandBytes,Usage|EUsage::Indirect,Memory,"Depth.Command"});
		F.Pyramid = G.CreateTransientBuffer({PyramidBytes,Usage,Memory,"Depth.Furthest"});
		const auto Indices = G.CreateTransientBuffer({KDepthClusterIndices*4,EUsage::Storage|EUsage::Index,
			Memory,"Depth.Corners"});
		if (!F.Depth.IsValid() || !F.Arguments.IsValid() || !F.Pyramid.IsValid() || !Indices.IsValid() ||
			!Passes.Reset(G,F.Depth,Bytes) || !Passes.Prepare(G,Work,V,Indices,F.Arguments,F.Depth) ||
			!Passes.Rank(G,S,V,F)) return false;

		const auto Draw = [&](FRDGBufferHandle Target)
		{
			return Passes.Draw(G,Work,S,Geo,Tex,V,Indices,F.Arguments,Target,Caps.SubPixelPrecisionBits);
		};
		FInspection InspectionData;
		if (F.Sequence)
		{
			// No old pyramid on the first display. A valid read-only binding
			// is still required by Vulkan. A zero history snapshot disables
			// every access in the classifier.
			auto Previous = V.Products;
			if (F.HistorySlot!=KInvalid)
				Previous = InspectionData.History = History.Import(G,F.HistorySlot);
			if (!Previous.IsValid() ||
				!Passes.Classify(G,History.Predict(F,Work),S,Geo,V,F,Previous) || !Draw(F.Depth)) return false;

			// Retest is the last consumer of the first pyramid unless the
			// inspection host also wants its exact bytes after both draws.
			auto First = F.Pyramid;
			if (F.Inspect)
			{
				const auto Copy = EUsage::TransferSrc|EUsage::TransferDst;
				First = InspectionData.Pyramid = G.CreateTransientBuffer({PyramidBytes,Usage,Memory,"Depth.First"});
				InspectionData.Main = G.CreateTransientBuffer({PixelBytes,Copy,Memory,"Depth.Main"});
				const U64 ControlBytes = ControlPrefix+Extra;
				InspectionData.Reference = G.CreateTransientBuffer({ControlBytes,Copy|EUsage::Storage,
					Memory,"Depth.Reference"});
				if (!First.IsValid() || !InspectionData.Main.IsValid() || !InspectionData.Reference.IsValid() ||
					!Passes.Reset(G,InspectionData.Reference,ControlBytes) ||
					!Passes.Snapshot(G,F.Depth,InspectionData.Main,InspectionData.Reference,PixelBytes,F.Capacity)) return false;
			}
			Work.Phase = KPost;
			if (!Passes.BuildPyramid(G,F.Depth,First,F.Width,F.Height) ||
				!Passes.Classify(G,Work,S,Geo,V,F,First)) return false;
		}
		if (!Draw(F.Depth) || !Passes.BuildPyramid(G,F.Depth,F.Pyramid,F.Width,F.Height)) return false;
		if (F.Sequence)
		{
			const auto Output = History.Import(G,F.OutputSlot);
			if (!Output.IsValid() || !Passes.Save(G,F.Pyramid,Output,PyramidBytes)) return false;
			if (F.Inspect)
			{
				Work.Phase = KReference;
				Work.Base.Inspect = 0;
				Work.Samples = 0;
				if (!Draw(InspectionData.Reference)) return false;
			}
		}

		U64 Offset{};
		const auto Capture = [&](FRDGBufferHandle Buffer,U64 Size,U64& At)
		{
			return Ring.Capture(F.Readback,G,{Buffer},Size,At);
		};
		if (!Capture(F.Depth,F.Inspect?Bytes:KStatusBytes,Offset) ||
			(F.Inspect && !Capture(F.Pyramid,PyramidBytes,P.PyramidOffset))) return false;
		if (Binned)
		{
			P.Bins.HeaderOffset = Prefix;
			if (!F.Inspect && !Ring.Capture(F.Readback,G,{F.Depth,Prefix},
				BinCount(F.Sequence!=0,false)*KBinHeaderBytes,P.Bins.HeaderOffset)) return false;
		}
		if (F.Sequence && F.Inspect &&
			(!Capture(InspectionData.Main,PixelBytes,P.MainOffset) ||
			 !Capture(InspectionData.Pyramid,PyramidBytes,P.FirstPyramidOffset) ||
			 !Capture(InspectionData.Reference,ControlPrefix+Extra,P.ReferenceOffset) ||
			 (InspectionData.History.IsValid() && !Capture(InspectionData.History,PyramidBytes,P.HistoryOffset))))
			return false;
		P.Bins.ControlOffset = P.ReferenceOffset+ControlPrefix;
		if (!Capture(F.Arguments,CommandBytes,P.CommandOffset) || !Ring.Record(F.Readback,G)) return false;
		F.ReadbackBytes = P.CommandOffset+CommandBytes;
		return true;
	}

	// Same graph ordering as RenderView; only the two draw sites switch to
	// the deformed pipelines that read the deformation publication at slot 6.
	bool RenderViewDeformed(IRDGBuilder& G,const FSceneFrame& S,const GeometryGpu::FGeometryFrame& Geo,
		const FVertexFrame& V,FDepthWork Work,FDepthPending& P,const FVertexDeformFrame& Deform)
	{
		auto& F = P.Frame;
		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto Usage = EUsage::Storage|EUsage::TransferSrc;
		const U32 Pixels = F.Width*F.Height;
		const bool Binned = F.RasterType!=ERasterType::Hardware;
		const U64 PixelBytes = VisibilityBytes(Pixels);
		const U64 Prefix = TargetBytes(Pixels,F.Capacity,F.Inspect,P.Samples,Temporal);
		const U64 ControlPrefix = TargetBytes(Pixels,F.Capacity,false,0);
		const U64 Extra = BinBytes(Binned?F.Capacity:0);
		const U64 Bytes = Prefix+Extra;
		const U64 PyramidBytes = 4*FDepthLayout(F.Width,F.Height).Words;
		const U64 CommandBytes = ArgumentBytes(Binned,Temporal,F.Inspect);
		F.Depth = G.CreateTransientBuffer({Bytes,Usage|EUsage::TransferDst,Memory,"Depth.Target"});
		F.Arguments = G.CreateTransientBuffer({CommandBytes,Usage|EUsage::Indirect,Memory,"Depth.Command"});
		F.Pyramid = G.CreateTransientBuffer({PyramidBytes,Usage,Memory,"Depth.Furthest"});
		const auto Indices = G.CreateTransientBuffer({KDepthClusterIndices*4,EUsage::Storage|EUsage::Index,
			Memory,"Depth.Corners"});
		if (!F.Depth.IsValid() || !F.Arguments.IsValid() || !F.Pyramid.IsValid() || !Indices.IsValid() ||
			!Passes.Reset(G,F.Depth,Bytes) || !Passes.Prepare(G,Work,V,Indices,F.Arguments,F.Depth) ||
			!Passes.Rank(G,S,V,F)) return false;

		const auto Draw = [&](FRDGBufferHandle Target)
		{
			return Passes.DrawDeformed(G,Work,S,Geo,V,Indices,F.Arguments,Target,Deform.Data,
				Caps.SubPixelPrecisionBits);
		};
		FInspection InspectionData;
		if (F.Sequence)
		{
			auto Previous = V.Products;
			if (F.HistorySlot!=KInvalid)
				Previous = InspectionData.History = History.Import(G,F.HistorySlot);
			if (!Previous.IsValid() ||
				!Passes.Classify(G,History.Predict(F,Work),S,Geo,V,F,Previous) || !Draw(F.Depth)) return false;

			auto First = F.Pyramid;
			if (F.Inspect)
			{
				const auto Copy = EUsage::TransferSrc|EUsage::TransferDst;
				First = InspectionData.Pyramid = G.CreateTransientBuffer({PyramidBytes,Usage,Memory,"Depth.First"});
				InspectionData.Main = G.CreateTransientBuffer({PixelBytes,Copy,Memory,"Depth.Main"});
				const U64 ControlBytes = ControlPrefix+Extra;
				InspectionData.Reference = G.CreateTransientBuffer({ControlBytes,Copy|EUsage::Storage,
					Memory,"Depth.Reference"});
				if (!First.IsValid() || !InspectionData.Main.IsValid() || !InspectionData.Reference.IsValid() ||
					!Passes.Reset(G,InspectionData.Reference,ControlBytes) ||
					!Passes.Snapshot(G,F.Depth,InspectionData.Main,InspectionData.Reference,PixelBytes,F.Capacity)) return false;
			}
			Work.Phase = KPost;
			if (!Passes.BuildPyramid(G,F.Depth,First,F.Width,F.Height) ||
				!Passes.Classify(G,Work,S,Geo,V,F,First)) return false;
		}
		if (!Draw(F.Depth) || !Passes.BuildPyramid(G,F.Depth,F.Pyramid,F.Width,F.Height)) return false;
		if (F.Sequence)
		{
			const auto Output = History.Import(G,F.OutputSlot);
			if (!Output.IsValid() || !Passes.Save(G,F.Pyramid,Output,PyramidBytes)) return false;
			if (F.Inspect)
			{
				Work.Phase = KReference;
				Work.Base.Inspect = 0;
				Work.Samples = 0;
				if (!Draw(InspectionData.Reference)) return false;
			}
		}

		U64 Offset{};
		const auto Capture = [&](FRDGBufferHandle Buffer,U64 Size,U64& At)
		{
			return Ring.Capture(F.Readback,G,{Buffer},Size,At);
		};
		if (!Capture(F.Depth,F.Inspect?Bytes:KStatusBytes,Offset) ||
			(F.Inspect && !Capture(F.Pyramid,PyramidBytes,P.PyramidOffset))) return false;
		if (Binned)
		{
			P.Bins.HeaderOffset = Prefix;
			if (!F.Inspect && !Ring.Capture(F.Readback,G,{F.Depth,Prefix},
				BinCount(F.Sequence!=0,false)*KBinHeaderBytes,P.Bins.HeaderOffset)) return false;
		}
		if (F.Sequence && F.Inspect &&
			(!Capture(InspectionData.Main,PixelBytes,P.MainOffset) ||
			 !Capture(InspectionData.Pyramid,PyramidBytes,P.FirstPyramidOffset) ||
			 !Capture(InspectionData.Reference,ControlPrefix+Extra,P.ReferenceOffset) ||
			 (InspectionData.History.IsValid() && !Capture(InspectionData.History,PyramidBytes,P.HistoryOffset))))
			return false;
		P.Bins.ControlOffset = P.ReferenceOffset+ControlPrefix;
		if (!Capture(F.Arguments,CommandBytes,P.CommandOffset) || !Ring.Record(F.Readback,G)) return false;
		F.ReadbackBytes = P.CommandOffset+CommandBytes;
		return true;
	}

public:
	bool Record(IRDGBuilder& G,std::size_t Slot,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geometry,const TextureGpu::FTextureFrame& Texture,
		const FView& Camera,const FVertexFrame& Vertices,bool Inspect,FDepthFrame& Out,std::string& Error,
		U64 Sequence) override
	{
		Out = {};
		Error.clear();
		FDepthPending P;
		auto& F = P.Frame;
		const auto Reject = [&](const char* Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			return Fail(Error,Reason);
		};
		FMat4 R, Projection;
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection) ||
			!Camera.Matrices(R,Projection) || Camera.Width>Caps.MaxRasterWidth || Camera.Height>Caps.MaxRasterHeight ||
			Camera.Width>0xffffu || Camera.Height>0xffffu ||
			U64(Camera.Width)*Camera.Height>Limit)
			return Reject("Invalid raster camera, device, slot or extent");
		// Keep the viewport fixed-point endpoints within the proved
		// representable domain before allocating or dispatching either bin.
		if (Mode!=ERasterType::Hardware && (Camera.Width>KBinAxisLimit || Camera.Height>KBinAxisLimit))
			return Reject("Raster subpixel viewport exceeded");
		if (!MatchView(G,Slot,Scene,Geometry,Texture,Camera,Vertices))
			return Reject("Raster requires the original view and matching graph publications");
		if (Temporal!=(Sequence!=0) || !Vertices.Capacity || Vertices.Capacity>RasterLimit)
			return Reject("Depth sequence or raster task capacity mismatch");
		for (const auto& Lane : Pending)
			if (Lane.History.Consumed) return Reject("Depth confirmation outstanding");
		if (!Ring.Open(Slot,F.Readback)) return Reject("Depth feedback ring full");
		F.SceneSnapshot = Scene.Snapshot;
		F.GeometrySnapshot = Geometry.Snapshot;
		F.TextureSnapshot = Texture.Snapshot;
		F.SceneContentRevision = Scene.ContentRevision;
		F.GeometryContentRevision = Geometry.ContentRevision;
		F.TextureContentRevision = Texture.ContentRevision;
		F.View = Camera.View;
		F.Width = Camera.Width;
		F.Height = Camera.Height;
		F.Inspect = Inspect;
		F.RasterType = Mode;
		F.Capacity = Vertices.Capacity;
		F.Sequence = Sequence;
		P.Samples = Inspect?SampleLimit:0;
		FDepthWork Work{
			{Lo(Scene.Snapshot),Hi(Scene.Snapshot),Lo(Geometry.Snapshot),Hi(Geometry.Snapshot),
			 Lo(Texture.Snapshot),Hi(Texture.Snapshot),static_cast<U32>(Mode),F.Capacity,F.View,Inspect?1u:0u},
			Camera.Position,{R.At(0,0),R.At(1,0),R.At(2,0)},{R.At(0,1),R.At(1,1),R.At(2,1)},
			{-R.At(0,2),-R.At(1,2),-R.At(2,2)},Projection.At(0,0),Projection.At(1,1),
			Projection.At(2,2),Projection.At(3,2),
			(F.Width&0xffffu)|(F.Height<<16u),P.Samples};
		Work.PackedJitter = PackJitterPixels(Camera.JitterPixels);
		if (Sequence)
		{
			Work.Phase = KMain;
			F.TaskOffset = TargetBytes(F.Width*F.Height,F.Capacity,F.Inspect,P.Samples)/4;
			if (!History.Select(*Rhi,Scene,Work,P.History,F))
				return Reject("Depth history slots busy");
		}
		if (!RenderView(G,Scene,Geometry,Texture,Vertices,Work,P))
			return Reject("Depth graph or status transfer failed");
		F.Recording = std::make_shared<const FDepthRecording>(FDepthRecording{Vertices.Recording,F,Work});
		Pending[F.Readback.Index] = P;
		Out = F;
		Recording = true;
		G.OnFrameSubmitted([this,Index=F.Readback.Index](const FRHIFrameReceipt& Receipt)
		{
			Recording = false;
			auto& Lane = Pending[Index];
			if (!Receipt.Epoch) Lane = {};
			else if (Lane.Frame.Sequence) History.Submit(Lane.Frame,Lane.History,Receipt);
		});
		return true;
	}

	bool RecordDeformed(IRDGBuilder& G,std::size_t Slot,const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geometry,const TextureGpu::FTextureFrame& Texture,
		const FView& Camera,const FVertexFrame& Vertices,const FVertexDeformFrame& Deform,bool Inspect,
		FDepthFrame& Out,std::string& Error,U64 Sequence) override
	{
		if (Deform.ActiveInstances==0u)
			return Record(G,Slot,Scene,Geometry,Texture,Camera,Vertices,Inspect,Out,Error,Sequence);
		Out = {};
		Error.clear();
		FDepthPending P;
		auto& F = P.Frame;
		const auto Reject = [&](const char* Reason)
		{
			G.FailFrame();
			(void)Ring.Cancel(F.Readback);
			return Fail(Error,Reason);
		};
		FMat4 R, Projection;
		if (!Current() || Recording || Slot>=Pending.size() || (Inspect && !Inspection) ||
			!Camera.Matrices(R,Projection) || Camera.Width>Caps.MaxRasterWidth || Camera.Height>Caps.MaxRasterHeight ||
			Camera.Width>0xffffu || Camera.Height>0xffffu ||
			U64(Camera.Width)*Camera.Height>Limit)
			return Reject("Invalid raster camera, device, slot or extent");
		if (Mode!=ERasterType::Hardware && (Camera.Width>KBinAxisLimit || Camera.Height>KBinAxisLimit))
			return Reject("Raster subpixel viewport exceeded");
		if (!Detail::VertexDeform::MatchesVertexDeformScope(G,Deform,Scene,Geometry))
			return Reject("Deformed raster requires this graph's deformation publication");
		// The deformed visibility path uses the non-textured graphics program
		// and the full (untemporal) depth route: the occlusion classifier and
		// the texture variant still work on the rest bounds and the 8-slot
		// layout, so they are not mixed with deformation here.
		if (Texture.Snapshot)
			return Reject("Deformed raster does not support textured visibility");
		if (Sequence!=0)
			return Reject("Deformed raster requires the untemporal full visibility path");
		if (!MatchView(G,Slot,Scene,Geometry,Texture,Camera,Vertices))
			return Reject("Raster requires the original view and matching graph publications");
		if (Temporal!=(Sequence!=0) || !Vertices.Capacity || Vertices.Capacity>RasterLimit)
			return Reject("Depth sequence or raster task capacity mismatch");
		for (const auto& Lane : Pending)
			if (Lane.History.Consumed) return Reject("Depth confirmation outstanding");
		if (!Ring.Open(Slot,F.Readback)) return Reject("Depth feedback ring full");
		if (!Passes.DeformedReady)
		{
			auto* Render = GetRenderService();
			auto* Library = GetShaderProgramLibrary();
			if (!Render || !Library || !Library->IsLibraryLoaded())
				return Reject("Deformed raster requires renderer and shader library");
			if (!Passes.InitializeDeformed(*Render,*Library,Mode!=ERasterType::Hardware,Error))
				return Reject("Deformed raster pipeline initialization failed");
		}
		F.SceneSnapshot = Scene.Snapshot;
		F.GeometrySnapshot = Geometry.Snapshot;
		F.TextureSnapshot = Texture.Snapshot;
		F.SceneContentRevision = Scene.ContentRevision;
		F.GeometryContentRevision = Geometry.ContentRevision;
		F.TextureContentRevision = Texture.ContentRevision;
		F.View = Camera.View;
		F.Width = Camera.Width;
		F.Height = Camera.Height;
		F.Inspect = Inspect;
		F.RasterType = Mode;
		F.Capacity = Vertices.Capacity;
		F.Sequence = Sequence;
		P.Samples = Inspect?SampleLimit:0;
		FDepthWork Work{
			{Lo(Scene.Snapshot),Hi(Scene.Snapshot),Lo(Geometry.Snapshot),Hi(Geometry.Snapshot),
			 Lo(Texture.Snapshot),Hi(Texture.Snapshot),static_cast<U32>(Mode),F.Capacity,F.View,Inspect?1u:0u},
			Camera.Position,{R.At(0,0),R.At(1,0),R.At(2,0)},{R.At(0,1),R.At(1,1),R.At(2,1)},
			{-R.At(0,2),-R.At(1,2),-R.At(2,2)},Projection.At(0,0),Projection.At(1,1),
			Projection.At(2,2),Projection.At(3,2),
			(F.Width&0xffffu)|(F.Height<<16u),P.Samples};
		Work.PackedJitter = PackJitterPixels(Camera.JitterPixels);
		if (!RenderViewDeformed(G,Scene,Geometry,Vertices,Work,P,Deform))
			return Reject("Depth graph or status transfer failed");
		F.Recording = std::make_shared<const FDepthRecording>(FDepthRecording{Vertices.Recording,F,Work});
		Pending[F.Readback.Index] = P;
		Out = F;
		Recording = true;
		G.OnFrameSubmitted([this,Index=F.Readback.Index](const FRHIFrameReceipt& Receipt)
		{
			Recording = false;
			auto& Lane = Pending[Index];
			if (!Receipt.Epoch) Lane = {};
			else if (Lane.Frame.Sequence) History.Submit(Lane.Frame,Lane.History,Receipt);
		});
		return true;
	}

	bool Ready(const FDepthFrame& F) const override
	{
		if (!Current() || F.Readback.Index>=Pending.size() || !Ring.Ready(F.Readback)) return false;
		return F==Pending[F.Readback.Index].Frame;
	}

private:
	bool Decode(const FDepthPending& P,FDepthResult& R,std::string& Error) const
	{
		const auto& F = P.Frame;
		const auto Read = [&](auto& Data,U64 Offset)
		{
			return Ring.Read(F.Readback,std::as_writable_bytes(std::span(Data)),Offset);
		};
		auto& H = R.Header;
		if (!Read(H,0) || !Read(R.Arguments,P.CommandOffset)) return Fail(Error,"Depth status readback failed");
		R.RasterType = F.RasterType;
		R.Version = H[0];
		R.View = H[1];
		R.Width = H[2];
		R.Height = H[3];
		R.SceneSnapshot = Pair(H[4],H[5]);
		R.GeometrySnapshot = Pair(H[6],H[7]);
		R.TextureSnapshot = Pair(H[8],H[9]);
		R.Clusters = H[10];
		R.Faces = H[11];
		R.SampleLimit = H[12];
		R.Fault = H[13];
		R.Fragments = H[17];
		R.BackRejected = H[18];
		R.Transparent = H[19];
		R.Masked = H[20];
		R.MaskRejected = H[21];
		R.Accepted = H[22];
		R.TextureSamples = H[23];
		R.TextureRequests = H[24];
		if (F.Sequence)
		{
			R.Deferred = H[25];
			R.Retested = H[26];
			R.Culled = H[27];
			R.Matched = H[28];
			R.MainFaces = H[29];
			R.PostFaces = H[30];
			R.CulledFaces = H[31];
			if (!Read(R.MainArguments,P.CommandOffset+KCommandBytes) ||
				!Read(R.PostArguments,P.CommandOffset+2*KCommandBytes))
				return Fail(Error,"Occlusion command readback failed");
		}
		const bool Binned = F.RasterType!=ERasterType::Hardware;
		if (Binned && !P.Bins.ReadStatus(Read,F,P.CommandOffset,R))
			return Fail(Error,"Raster bin command or header readback failed");
		if (R.Version!=KDepthVersion || R.View!=F.View || R.Width!=F.Width || R.Height!=F.Height ||
			R.SceneSnapshot!=F.SceneSnapshot || R.GeometrySnapshot!=F.GeometrySnapshot ||
			R.TextureSnapshot!=F.TextureSnapshot || R.SampleLimit!=P.Samples || R.Clusters>F.Capacity ||
			R.Arguments!=std::array{KDepthClusterIndices,R.Clusters,0u,0u,0u})
			return Fail(Error,"Depth snapshot or draw command mismatch");
		if (R.Fault)
			return Fail(Error,std::format("Depth fault {} at task {}, face {}, {} {}",
				R.Fault,H[14],H[15],R.Fault==35u?"pixel":"corner",H[16]));
		if (F.Sequence && !CompleteCommands(F,R)) return Fail(Error,"Occlusion commands or partition incomplete");
		if (R.Faces<R.Clusters || R.Faces>128*R.Clusters || (!R.Faces && R.Fragments) ||
			R.Fragments!=U64(R.BackRejected)+R.Transparent+R.Accepted+R.MaskRejected ||
			R.MaskRejected>R.Masked || R.Masked-R.MaskRejected>R.Accepted ||
			R.TextureSamples>R.Masked || R.TextureSamples>R.TextureRequests ||
			R.TextureRequests>2ull*R.TextureSamples || (!F.TextureSnapshot && R.TextureSamples))
			return Fail(Error,"Depth coverage totals mismatch");
		if (!F.Inspect) return !Binned || CheckBins(F,R,Error);

		const auto Words = [&](FWords& Data,U64 Size,U64 Offset)
		{
			Data.resize(Size);
			return !Size || Read(Data,Offset);
		};
		const U32 Pixels = F.Width*F.Height;
		const U64 Pairs = U64(Pixels)*KVisibilityWords;
		const U64 Tables = 4*VisibilityOrderOffset(Pixels), Stride = 4ull*F.Capacity;
		const U64 Rejected = Tables+OrderBytes(F.Capacity);
		const U64 Samples = (std::min)(R.Masked,P.Samples);
		if (!Words(R.Visibility,Pairs,KStatusBytes) ||
			!Words(R.RankToTask,R.Clusters,Tables) || !Words(R.TaskToRank,R.Clusters,Tables+Stride) ||
			!Words(R.BackDepth,Pixels,Rejected) || !Words(R.MaskDepth,Pixels,Rejected+4ull*Pixels) ||
			!Words(R.Pyramid,FDepthLayout(F.Width,F.Height).Words,P.PyramidOffset) ||
			!Words(R.Samples,Samples*KDepthSampleWords,Rejected+8ull*Pixels))
			return Fail(Error,"Depth inspection readback failed");
		for (U32 I=0; I<R.Clusters; ++I)
			if (R.RankToTask[I]>=R.Clusters || R.TaskToRank[R.RankToTask[I]]!=I)
				return Fail(Error,"Invalid visibility task permutation");
		if (!DecodeVisibility(R.Visibility,R.Clusters,R.Accepted,R.Depth))
			return Fail(Error,"Invalid final visibility record");
		const auto VerifyBins = [&]
		{
			if (!Binned) return true;
			if (!CheckBins(F,R,Error)) return false;
			if (!P.Bins.ReadLists(Read,F,R)) return Fail(Error,"Raster list extent or readback invalid");
			return CheckBinLists(F,R,Error);
		};
		if (!F.Sequence) return VerifyBins();
		const U64 Lists = 4*F.TaskOffset;
		if (!Read(R.ReferenceHeader,P.ReferenceOffset) ||
			!Words(R.ReferenceVisibility,Pairs,P.ReferenceOffset+KStatusBytes) ||
			!Words(R.MainVisibility,Pairs,P.MainOffset) ||
			!Words(R.MainPyramid,R.Pyramid.size(),P.FirstPyramidOffset) ||
			(F.HistorySnapshot && !Words(R.HistoryPyramid,R.Pyramid.size(),P.HistoryOffset)) ||
			!Words(R.MainTasks,R.MainArguments[1],Lists) ||
			!Words(R.DeferredTasks,R.Deferred,Lists+Stride) ||
			!Words(R.PostTasks,R.PostArguments[1],Lists+2*Stride) ||
			!Words(R.Witnesses,U64(R.Clusters)*KDepthWitnessWords,Lists+3*Stride))
			return Fail(Error,"Occlusion inspection readback failed");
		FWords Control;
		if (!Words(Control,R.Clusters,P.ReferenceOffset+Tables) || Control!=R.RankToTask ||
			!Words(Control,R.Clusters,P.ReferenceOffset+Tables+Stride) || Control!=R.TaskToRank)
			return Fail(Error,"Unculled reference visibility mapping mismatch");
		if (!DecodeVisibility(R.ReferenceVisibility,R.Clusters,R.ReferenceHeader[22],R.ReferenceDepth) ||
			!DecodeVisibility(R.MainVisibility,R.Clusters,R.Accepted,R.MainDepth,true))
			return Fail(Error,"Invalid unculled or first visibility record");
		return CheckInspection(F,R,Error) && VerifyBins();
	}

public:
	bool Consume(const FDepthFrame& Frame,FDepthResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(Frame)) return Fail(Error,"Depth feedback stale or pending");
		FDepthResult R;
		auto& P = Pending[Frame.Readback.Index];
		const bool Ok = Decode(P,R,Error);
		if (!Ring.Retire(Frame.Readback)) return Fail(Error,"Depth feedback retirement failed");
		if (Frame.Sequence)
		{
			P.History.Consumed = true;
			P.History.Valid = Ok;
		}
		if (!Ok)
		{
			R.Visibility.clear();
			R.MainVisibility.clear();
			R.ReferenceVisibility.clear();
			R.RankToTask.clear();
			R.TaskToRank.clear();
			R.Depth.clear();
			R.BackDepth.clear();
			R.MaskDepth.clear();
			R.Pyramid.clear();
			R.Samples.clear();
			R.MainDepth.clear();
			R.MainPyramid.clear();
			R.ReferenceDepth.clear();
			R.HistoryPyramid.clear();
			R.MainTasks.clear();
			R.DeferredTasks.clear();
			R.PostTasks.clear();
			R.Witnesses.clear();
			for (auto& B : R.Bins)
			{
				B.Hardware.clear();
				B.Software.clear();
			}
		}
		Out = std::move(R);
		return Ok;
	}

	bool CanConfirm(const FDepthFrame& Frame,const FRHIFrameReceipt& Receipt) const override
	{
		if (!Current() || !Frame.Sequence || Recording || Frame.Readback.Index>=Pending.size()) return false;
		const auto& P = Pending[Frame.Readback.Index];
		return P.History.Valid && P.Frame==Frame && History.Matches(Frame,P.History,Receipt);
	}

	bool Confirm(const FDepthFrame& Frame,const FRHIFrameReceipt& Receipt,bool Accepted) override
	{
		if (!Current() || !Frame.Sequence || Recording || Frame.Readback.Index>=Pending.size()) return false;
		auto& P = Pending[Frame.Readback.Index];
		if (P.Frame!=Frame || !History.Matches(Frame,P.History,Receipt) || (Accepted && !P.History.Valid))
			return false;
		History.Resolve(Frame,Accepted);
		P = {};
		return true;
	}
};
} // namespace

std::unique_ptr<IDepthRaster> MakeDepthRaster()
{
	return std::make_unique<FDepthRaster>();
}
} // namespace Maho::GpuScene
