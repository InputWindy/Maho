/// TEX8 physical atlas, exact per-level table and sparse feedback.
/// See docs/ue_distill/{VirtualTextureGpu,RenderResidency,RenderSubmission}.md.
#include <Core/Module/Module.h>
#include <TextureGpu/TexturePrefetch.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <set>

namespace Maho::TextureGpu
{
namespace
{
#include "TextureTable.generated.h"
#include "TexturePatch.generated.h"
#include "TextureInput.generated.h"
#include "TextureFeedback.generated.h"
#include "TextureArguments.generated.h"
#include "TextureWork.generated.h"
#include "TexturePrefetch.generated.h"

using FPrefetchPush = FTexturePrefetch::FPush;
static_assert(KTexturePrefetchBlockBytes==sizeof(FPrefetchPush) &&
	KTexturePrefetchOffset_SnapshotLo==offsetof(FPrefetchPush,SnapshotLo) &&
	KTexturePrefetchOffset_SnapshotHi==offsetof(FPrefetchPush,SnapshotHi) &&
	KTexturePrefetchOffset_FirstProbe==offsetof(FPrefetchPush,FirstProbe) &&
	KTexturePrefetchOffset_Count==offsetof(FPrefetchPush,Count));

using namespace PageStreaming;
using FWords = std::vector<U32>;
using EState = ERHIBufferState;
using EImage = ERHITextureState;
using EUsage = ERHIBufferUsage;
/// Every residency session owns a disjoint revision range. A restarted
/// stream can never alias the content revision of its predecessor.
std::atomic<U64> TextureSessionRevision{1ull<<32};
enum EBuffer : U32 { Table, Feedback, Input, Args, BufferCount };
enum EKernel : U32 { Map, Probe, Count, Compact, KernelCount };
constexpr std::array<std::string_view,KernelCount> KPrograms = {
	"Texture.Map","Texture.Probe","Texture.Count","Texture.Compact"
};
constexpr std::array<std::string_view,BufferCount> KNames = {
	"Texture.Table","Texture.Feedback","Texture.Input","Texture.Arguments"
};
constexpr U32 KMaxInvocations = 65535u*64;
constexpr U32 KMaxWords = (128u<<20)/4;
constexpr U32 KHeader = 16, KFeedbackWords = 10, KSampleWords = 40;
constexpr U32 KTableSlot = KTextureTableBinding-KStorageBufferBindingBase;
constexpr U32 KFeedbackSlot = KTextureFeedbackBinding-KStorageBufferBindingBase;
static_assert(KTexturePatchBinding==KTextureTableBinding && KTableSlot==6 && KFeedbackSlot==7 &&
	KTextureInputBinding==KStorageBufferBindingBase && KTextureArgumentsBinding==KStorageBufferBindingBase+1 &&
	KFeedbackSlot<KMaxStorageBufferBindings);

constexpr U32 Lo(U64 V) { return static_cast<U32>(V); }
constexpr U32 Hi(U64 V) { return static_cast<U32>(V>>32); }
constexpr U64 Pair(U32 L,U32 H) { return (U64(H)<<32)|L; }
template<class T> U32 Num(const T& Items) { return static_cast<U32>(Items.size()); }

struct FWork
{
	U32 SnapshotLo{}, SnapshotHi{}, View{}, Changes{}, Probes{}, PageLimit{}, SampleOffset{}, Reserved{};
};
static_assert(KTextureWorkBlockBytes==sizeof(FWork) && KTextureWorkOffset_SnapshotLo==offsetof(FWork,SnapshotLo) &&
	KTextureWorkOffset_SnapshotHi==offsetof(FWork,SnapshotHi) && KTextureWorkOffset_View==offsetof(FWork,View) &&
	KTextureWorkOffset_Changes==offsetof(FWork,Changes) && KTextureWorkOffset_Probes==offsetof(FWork,Probes) &&
	KTextureWorkOffset_PageLimit==offsetof(FWork,PageLimit) && KTextureWorkOffset_SampleOffset==offsetof(FWork,SampleOffset));
static_assert(std::endian::native==std::endian::little && sizeof(FProbe)==14*4 &&
	offsetof(FProbe,Generation)==8 && offsetof(FProbe,Gradients)==48 &&
	sizeof(FLevelSample)==16*4 && sizeof(FTextureSample)==KSampleWords*4 &&
	offsetof(FTextureSample,Fine)==8*4 && offsetof(FLevelSample,SlotGeneration)==4*4);

struct FEntry
{
	U64 Generation{};
	std::shared_ptr<const FVirtualResourceReader> Reader;
	std::shared_ptr<const TextureBuilder::FDirectory> Directory;
	U32 Base{}, FirstPinned{};
	FWords HostSlots;
};

struct FLayout
{
	std::vector<FEntry> Entries;
	FWords Initial;
	U32 Pages{}, Pinned{}, OwnersOffset{}, MappingsOffset{};
	U32 Columns{}, PitchX{}, PitchY{}, Width{}, Height{};
	U64 AtlasBytes() const { return 4ull*Width*Height; }

	// Only registration scans all logical pages. Direct indexing is dense in
	// valid tile order; Morton holes and image padding do not enter the table.
	bool Build(std::span<const FStreamResource> Resources,U32 Slots,U32 DeviceLimit)
	{
		if (Resources.empty() || Resources.size()>Slots) return false;
		std::set<FContentHash256> Keys;
		for (const auto& R : Resources)
		{
			if (!ValidResource(R) || !Keys.insert(R.Directory->Identity.BuildKey).second ||
				R.Directory->Pages.size()>KMaxInvocations-Pages ||
				R.Pinned.size()>Slots-Pinned) return false;
			const auto& D = *R.Directory;
			auto& E = Entries.emplace_back();
			E.Generation = R.Generation;
			E.Reader = R.Reader;
			E.Directory = R.Directory;
			E.Base = Pages;
			E.FirstPinned = Num(D.Pages)-Num(R.Pinned)+1;
			E.HostSlots.resize(D.Pages.size(),UINT32_MAX);
			Pages += Num(D.Pages);
			Pinned += Num(R.Pinned);
			for (const auto& Page : D.Pages)
			{
				PitchX = (std::max)(PitchX,Page.PhysicalWidth);
				PitchY = (std::max)(PitchY,Page.PhysicalHeight);
			}
		}
		if (Slots>Pages) return false;
		// Use a compact rectangular grid, minimizing unused rows/columns.
		// Different page sizes may coexist. Only valid footprints are read.
		const U32 Limit = (std::min)(DeviceLimit,U32(INT32_MAX));
		std::pair<U64,U64> Best{UINT64_MAX,UINT64_MAX};
		for (U32 X=1; X<=Slots && X<=Limit/PitchX; ++X)
		{
			const U32 Y = (Slots+X-1)/X;
			if (Y>Limit/PitchY) continue;
			const U64 W = X*PitchX, H = Y*PitchY;
			const std::pair<U64,U64> Cost{W*H,(std::max)(W,H)};
			if (Cost<Best)
			{
				Best = Cost;
				Columns = X;
				Width = Lo(W);
				Height = Lo(H);
			}
		}
		if (!Columns) return false;
		OwnersOffset = KHeader+12*Num(Resources);
		MappingsOffset = OwnersOffset+6*Slots;
		const U32 Base = MappingsOffset+3*Pages;
		if (Base>KMaxWords) return false;
		Initial = {Num(Resources),Pages,OwnersOffset,MappingsOffset,Slots,PitchX,PitchY,Columns};
		Initial.resize(Base);
		for (U32 R=0; R<Entries.size(); ++R)
		{
			const auto& E = Entries[R];
			const auto& D = *E.Directory;
			const U32 B = KHeader+12*R;
			const U32 Layers = Num(Initial), Mips = Layers+Num(D.Layers);
			if (Mips+4ull*D.Mips.size()>KMaxWords) return false;
			const std::array<U32,12> Record{Lo(E.Generation),Hi(E.Generation),Layers,Mips,
				Num(D.Layers),Num(D.Mips),D.TileSize,D.BorderSize,static_cast<U32>(D.AddressU),
				static_cast<U32>(D.AddressV),E.Base,Num(D.Pages)};
			std::copy(Record.begin(),Record.end(),Initial.begin()+B);
			for (const auto& L : D.Layers) Initial.push_back(static_cast<U32>(L.SemanticType));
			Initial.resize(Mips+4*D.Mips.size());
			for (U32 J=0; J<D.Mips.size(); ++J)
			{
				const auto& M = D.Mips[J];
				if (M.TileOffsets.size()>KMaxWords-Initial.size()) return false;
				const U32 T = Mips+4*J;
				Initial[T] = M.Width;
				Initial[T+1] = M.Height;
				Initial[T+2] = M.TilesX;
				Initial[T+3] = Num(Initial);
				Initial.insert(Initial.end(),M.TileOffsets.begin(),M.TileOffsets.end());
			}
		}
		return true;
	}
};

struct FOwner
{
	U32 Resource{}, Page{};
	U64 Generation{}, Retirement{};
};
struct FChange
{
	U32 Slot{};
	FOwner Owner;
	bool Remove{};
};
struct FDeviceBuffer
{
	FRHIBufferHandle Handle;
	FRHIBufferDesc Desc;
	EState State = EState::Undefined;
};
struct FPending
{
	FTextureFrame Frame;
	FTransferTicket Bootstrap;
	U32 Probes{};
	bool Inspect{};
	U64 ArgsOffset{}, TableOffset{}, PoolOffset{};
};
struct FBindings
{
	std::array<FRDGBufferHandle,BufferCount> B;
	FRDGTextureHandle Atlas;
};

bool Fail(std::string& Error,std::string Reason)
{
	Error = std::move(Reason);
	return false;
}

class FSession final : public ITextureResidency
{
	IRHI* Rhi{};
	U64 Device{}, Snapshot{}, ContentRevision{}, LastEpoch{};
	bool Initialized{}, Recording{};
	U32 MaxChanges{}, MaxProbes{}, PageLimit{}, SampleOffset{};
	FLayout Layout;
	std::vector<FOwner> Owners;
	std::vector<FPending> Pending;
	std::array<FDeviceBuffer,BufferCount> Buffers{};
	std::array<FRHIComputePipelineHandle,KernelCount> Pipes{};
	FRHITextureHandle Atlas;
	FRHITextureDesc Image;
	EImage ImageState = EImage::Undefined;
	FPageTransferRing Bootstrap, Upload, Readback;

	bool Current() const
	{
		return Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

public:
	bool Initialize(std::span<const FStreamResource> Resources,U32 Slots,U32 ChangeLimit,
		U32 ProbeLimit,std::string& Error,U32 FeedbackLimit) override
	{
		Error.clear();
		if (Rhi || !Slots || Slots>KMaxInvocations || !ChangeLimit || ChangeLimit>Slots ||
			!FeedbackLimit || ProbeLimit>KMaxInvocations)
			return Fail(Error,"Invalid texture pool or batch limits");
		auto* Library = GetShaderProgramLibrary();
		auto* Render = GetRenderService();
		Rhi = GetRHI();
		if (!Rhi || !Rhi->IsInitialized() || !(Device=Rhi->GetDeviceGeneration()) ||
			!Render || !Library || !Library->IsLibraryLoaded() || !Rhi->GetFramesInFlight() ||
			Rhi->GetFramesInFlight()>UINT32_MAX)
			return Fail(Error,"Texture residency requires a live renderer and shader library");
		if (!Layout.Build(Resources,Slots,Rhi->GetCapabilities().MaxTextureDimension2D) || Layout.Pinned>ChangeLimit)
			return Fail(Error,"Invalid TEX8 registration, table or atlas limits, or insufficient pinned capacity");
		MaxChanges = ChangeLimit;
		MaxProbes = ProbeLimit;
		PageLimit = (std::min)(FeedbackLimit,Layout.Pages);
		SampleOffset = KHeader+KFeedbackWords*PageLimit;
		Layout.Initial[10] = SampleOffset+KSampleWords*MaxProbes;
		Layout.Initial[11] = Layout.Initial[10]+3*Layout.Pages;
		const std::array<U32,BufferCount> Words = {Num(Layout.Initial),Layout.Initial[11]+2*Layout.Pages,
			6*MaxChanges+14*MaxProbes,3};
		if (*std::max_element(Words.begin(),Words.end())>KMaxWords)
			return Fail(Error,"Texture SSBO capacity exceeded");
		for (U32 I=0; I<KernelCount; ++I)
		{
			if (!MaxProbes && I==Probe) continue;
			const auto Name = KPrograms[I];
			FProgramKey Key;
			FWords Code;
			if (!Library->AcquireProgramForDevice(FProgramId::FromName(Name),EShaderStageType::Compute,
				{},Code,&Key,&Error) || Code.empty() || !Key.IsValid())
				return Fail(Error,std::format("Could not acquire {}: {}",Name,Error));
			FRHIComputePipelineDesc Desc;
			Desc.ComputeSpirv = Code;
			Desc.PushConstantBytes = KTextureWorkBlockBytes;
			Desc.SampledTextureBindingCount = I==Probe ? 1u : 0u;
			Desc.StorageBufferBindingCount = KFeedbackSlot+1;
			Desc.DebugName = Name;
			Pipes[I] = Render->GetOrCreateComputePipeline(Desc);
			if (!Pipes[I].IsValid()) return Fail(Error,std::format("Could not create {}",Name));
		}
		Owners.resize(Slots);
		Pending.resize(Rhi->GetFramesInFlight());
		Image = {Layout.Width,Layout.Height,1,ERHIFormat::R8G8B8A8_UNorm,
			ERHITextureUsage::Sampled|ERHITextureUsage::TransferSrc|ERHITextureUsage::TransferDst,
			"Texture.Pool"};
		Atlas = Rhi->CreateTexture(Image);
		if (!Atlas.IsValid()) return Fail(Error,"Texture atlas allocation failed");
		for (U32 I=0; I<BufferCount; ++I)
		{
			auto Usage = EUsage::Storage|EUsage::TransferSrc|EUsage::TransferDst;
			if (I==Args) Usage = Usage|EUsage::Indirect;
			auto& B = Buffers[I];
			B.Desc = {4ull*Words[I],Usage,ERHIMemoryUsage::GpuOnly,KNames[I]};
			B.Handle = Rhi->CreateBuffer(B.Desc);
			if (!B.Handle.IsValid()) return Fail(Error,std::format("Allocation failed for {}",KNames[I]));
		}
		const U64 UploadBytes = 4ull*(Words[Input]+U64(MaxChanges)*Layout.PitchX*Layout.PitchY);
		const U64 ReadBytes = 4ull*(Layout.Initial[10]+3) +
			(MaxProbes ? Layout.AtlasBytes()+Buffers[Table].Desc.SizeBytes : 0);
		if (!Bootstrap.Initialize(*Rhi,ETransfer::Upload,{1,1,Buffers[Table].Desc.SizeBytes}) ||
			!Upload.Initialize(*Rhi,ETransfer::Upload,{Num(Pending),1+MaxChanges,UploadBytes}) ||
			!Readback.Initialize(*Rhi,ETransfer::Readback,{Num(Pending),4,ReadBytes}))
			return Fail(Error,"Could not reserve texture staging rings");
		Initialized = true;
		return true;
	}

	bool Close() override
	{
		if (Recording || (Current() && !Rhi->IsFrameEpochComplete(LastEpoch))) return false;
		if (!Bootstrap.Close() || !Upload.Close() || !Readback.Close()) return false;
		if (Current())
		{
			if (Atlas.IsValid()) Rhi->DestroyTexture(Atlas);
			for (auto& B : Buffers) if (B.Handle.IsValid()) Rhi->DestroyBuffer(B.Handle);
		}
		Buffers = {};
		Atlas = {};
		ImageState = EImage::Undefined;
		Layout = {};
		Owners.clear();
		Pending.clear();
		Snapshot = LastEpoch = 0;
		ContentRevision = TextureSessionRevision.fetch_add(1ull<<32);
		Initialized = false;
		Rhi = nullptr;
		return true;
	}

private:
	bool Prepare(std::span<const FPageChange> Changes,std::span<const FProbe> Probes,
		std::vector<FChange>& Updates,FWords& Words,std::string& Error) const
	{
		std::set<U32> Slots, Pages;
		for (const auto& C : Changes)
		{
			if (C.Resource>=Layout.Entries.size() || !C.Page || C.Slot>=Owners.size() ||
				!C.SlotGeneration || !Slots.insert(C.Slot).second)
				return Fail(Error,"Invalid or duplicated texture slot update");
			const auto& E = Layout.Entries[C.Resource];
			const U32 I = C.Page-1;
			if (I>=E.HostSlots.size() || !Pages.insert(E.Base+I).second ||
				(C.Page>=E.FirstPinned)!=(Snapshot==0))
				return Fail(Error,"Invalid texture page or pinned set change");
			const auto& Old = Owners[C.Slot];
			const bool Remove = C.Data.empty();
			if (Remove)
			{
				if (!Snapshot || Old.Resource!=C.Resource || Old.Page!=C.Page ||
					Old.Generation!=C.SlotGeneration || E.HostSlots[I]!=C.Slot)
					return Fail(Error,"Stale texture unmap");
			}
			else
			{
				if (Old.Page || E.HostSlots[I]!=UINT32_MAX || Old.Generation>=C.SlotGeneration ||
					!Rhi->IsFrameEpochComplete(Old.Retirement))
					return Fail(Error,"Stale texture upload or slot still in use");
				const auto& Page = E.Reader->GetDirectory()->Pages[I];
				if (C.Data.size()!=Page.LogicalBytes || ComputeSha256(C.Data)!=Page.LogicalHash)
					return Fail(Error,"Texture payload does not match the registered page");
			}
			Updates.push_back({C.Slot,{C.Resource,C.Page,C.SlotGeneration},Remove});
			Words.insert(Words.end(),{C.Resource,C.Page,C.Slot,Lo(C.SlotGeneration),Hi(C.SlotGeneration),
				Remove ? 0u : 1u});
		}
		if (!Snapshot && Changes.size()!=Layout.Pinned) return Fail(Error,"Incomplete texture bootstrap");
		for (const auto& P : Probes)
		{
			if (P.Resource>=Layout.Entries.size() || P.Generation!=Layout.Entries[P.Resource].Generation ||
				P.Layer>=Layout.Entries[P.Resource].Directory->Layers.size() || P.Gradients>1 ||
				!P.Anisotropy || P.Anisotropy>16 || P.Threshold<0 || P.Threshold>1)
				return Fail(Error,"Invalid texture probe or registration generation");
			for (float Value : {P.U,P.V,P.Lod,P.Threshold,P.DuDx,P.DvDx,P.DuDy,P.DvDy})
				if (!std::isfinite(Value)) return Fail(Error,"Non-finite texture probe");
			const auto Row = std::bit_cast<std::array<U32,14>>(P);
			Words.insert(Words.end(),Row.begin(),Row.end());
		}
		if (Words.empty()) Words.push_back(0); // submit an empty input lane
		return true;
	}

	bool Stage(IRDGBuilder& Graph,std::size_t Slot,const FBindings& H,FPending& Batch,
		const FWords& Words,std::span<const FPageChange> Changes)
	{
		auto& F = Batch.Frame;
		U64 Pos{};
		if (!Snapshot)
		{
			auto& Ticket = Batch.Bootstrap;
			auto Data = std::as_bytes(std::span(Layout.Initial));
			if (!Bootstrap.Open(Slot,Ticket) || !Bootstrap.Stage(Ticket,Graph,{H.B[Table]},Data,Pos) ||
				!Bootstrap.Record(Ticket,Graph)) return false;
			F.UploadedBytes += Data.size();
		}
		auto InputData = std::as_bytes(std::span(Words));
		if (!Upload.Open(Slot,F.Upload) || !Upload.Stage(F.Upload,Graph,{H.B[Input]},InputData,Pos)) return false;
		F.UploadedBytes += InputData.size();
		for (const auto& C : Changes)
		{
			if (C.Data.empty()) continue;
			const auto& P = Layout.Entries[C.Resource].Directory->Pages[C.Page-1];
			FPageTarget T{};
			T.Texture = H.Atlas;
			T.Region.DstOffset = {static_cast<std::int32_t>(C.Slot%Layout.Columns*Layout.PitchX),
				static_cast<std::int32_t>(C.Slot/Layout.Columns*Layout.PitchY),0};
			T.Region.Extent = {P.PhysicalWidth,P.PhysicalHeight,1};
			if (!Upload.Stage(F.Upload,Graph,T,C.Data,Pos)) return false;
			F.UploadedBytes += C.Data.size();
		}
		return Upload.Record(F.Upload,Graph);
	}

	bool Reset(IRDGBuilder& Graph,const FBindings& H) const
	{
		// Subsequent frames reuse the dense counters zeroed by Compact.
		const U64 Bytes = Snapshot ? KHeader*4 : Buffers[Feedback].Desc.SizeBytes;
		return Graph.AddPass("Texture.Reset",[H,Bytes](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			P.WriteBuffer(H.B[Feedback],EState::TransferDst);
			return [H,Bytes](const FRDGPassContext& C)
			{
				C.CommandList.FillBuffer(C.GetRHIBuffer(H.B[Feedback]),0,Bytes,0);
			};
		}).IsValid();
	}

	bool Dispatch(IRDGBuilder& Graph,FBindings H,FWork Work,EKernel Kernel) const
	{
		return Graph.AddPass(KPrograms[Kernel],[this,H,Work,Kernel](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			P.WriteBuffer(H.B[Feedback],EState::StorageReadWrite);
			if (Kernel==Map) P.WriteBuffer(H.B[Table],EState::StorageReadWrite);
			else P.ReadBuffer(H.B[Table],EState::ShaderRead);
			if (Kernel==Map || Kernel==Probe) P.ReadBuffer(H.B[Input],EState::ShaderRead);
			if (Kernel==Probe || Kernel==Count) P.ReadTexture(H.Atlas,EImage::ShaderRead);
			if (Kernel==Count) P.WriteBuffer(H.B[Args],EState::StorageReadWrite);
			if (Kernel==Compact) P.ReadBuffer(H.B[Args],EState::IndirectRead);
			return [this,H,Work,Kernel](const FRDGPassContext& C)
			{
				auto& L = C.CommandList;
				const auto Pipe = Pipes[Kernel];
				L.BindComputePipeline(Pipe);
				L.PushComputeConstants(Pipe,0,KTextureWorkBlockBytes,&Work);
				if (Kernel==Probe) L.BindSampledTexture(0,C.GetRHITexture(H.Atlas),ERHISamplerType::NearestClamp);
				// RHI descriptors form a dense prefix. The unused slots in
				// these standalone kernels alias the already bound table.
				for (U32 I=0; I<=KFeedbackSlot; ++I)
				{
					auto B = Table;
					if (!I && (Kernel==Map || Kernel==Probe)) B = Input;
					if (I==1 && Kernel==Count) B = Args;
					if (I==KFeedbackSlot) B = Feedback;
					L.BindStorageBuffer(I,C.GetRHIBuffer(H.B[B]));
				}
				if (Kernel==Compact) L.DispatchIndirect(C.GetRHIBuffer(H.B[Args]));
				else if (Kernel==Count) L.Dispatch(1);
				else L.Dispatch(((Kernel==Probe ? Work.Probes : (std::max)(Work.Changes,1u))+63)/64);
			};
		}).IsValid();
	}

	bool Capture(IRDGBuilder& Graph,std::size_t Slot,const FBindings& H,FPending& Batch,bool Sampling)
	{
		auto& F = Batch.Frame;
		if (!Readback.Open(Slot,F.Readback)) return false;
		const auto Copy = [&](FPageTarget T,U64 Bytes,U64& At)
		{
			F.ReadbackBytes += Bytes;
			return Readback.Capture(F.Readback,Graph,T,Bytes,At);
		};
		U64 Start{};
		const U64 Words = Sampling ? SampleOffset+KSampleWords*Batch.Probes : KHeader;
		if (!Copy({H.B[Feedback]},4*Words,Start) ||
			!Copy({H.B[Args]},12,Batch.ArgsOffset)) return false;
		if (Batch.Inspect)
		{
			FPageTarget T{};
			T.Texture = H.Atlas;
			T.Region.Extent = {Layout.Width,Layout.Height,1};
			if (!Copy({H.B[Table]},Buffers[Table].Desc.SizeBytes,Batch.TableOffset) ||
				!Copy(T,Layout.AtlasBytes(),Batch.PoolOffset)) return false;
		}
		return Readback.Record(F.Readback,Graph);
	}

	void Publish(const FRHIFrameReceipt& Receipt,const std::vector<FChange>& Updates,bool Inspect)
	{
		Recording = false;
		if (!Receipt.Epoch) return;
		LastEpoch = Receipt.Epoch;
		const bool First = !Snapshot;
		if (!Snapshot) FWords{}.swap(Layout.Initial);
		++Snapshot;
		// Page publication and eviction change texture content. Frames
		// that only sample keep the revision strictly stable.
		if (First || !Updates.empty()) ++ContentRevision;
		for (const auto& U : Updates)
		{
			const auto& New = U.Owner;
			Owners[U.Slot] = U.Remove ? FOwner{0,0,New.Generation,LastEpoch} : New;
			Layout.Entries[New.Resource].HostSlots[New.Page-1] = U.Remove ? UINT32_MAX : U.Slot;
		}
		ImageState = Inspect ? EImage::TransferSrc : EImage::ShaderRead;
		Buffers[Table].State = Inspect ? EState::TransferSrc : EState::ShaderRead;
		Buffers[Feedback].State = Buffers[Args].State = EState::TransferSrc;
		Buffers[Input].State = EState::ShaderRead;
	}

public:
	bool Record(IRDGBuilder& Graph,std::size_t FrameSlot,std::span<const FPageChange> Changes,
		std::span<const FProbe> Probes,bool Inspect,FTextureFrame& Out,std::string& Error,U32 View,
		const FTexturePasses& Consumers) override
	{
		Out = {};
		Error.clear();
		FPending Batch;
		auto& Frame = Batch.Frame;
		const auto Reject = [&](const char* Reason)
		{
			Graph.FailFrame();
			(void)Bootstrap.Cancel(Batch.Bootstrap);
			(void)Upload.Cancel(Frame.Upload);
			(void)Readback.Cancel(Frame.Readback);
			if (Error.empty()) Error = Reason;
			return false;
		};
		if (!Initialized || Recording || !Current() || FrameSlot>=Pending.size() || Snapshot==UINT64_MAX ||
			Changes.size()>MaxChanges || Probes.size()>MaxProbes || (Inspect && !MaxProbes))
			return Reject("Invalid texture batch or frame capacity");
		std::vector<FChange> Updates;
		FWords Words;
		if (!Prepare(Changes,Probes,Updates,Words,Error)) return Reject("Invalid texture update");
		FBindings H;
		for (U32 I=0; I<BufferCount; ++I)
		{
			const auto& B = Buffers[I];
			H.B[I] = Graph.ImportExternalBuffer(KNames[I],B.Handle,B.Desc,B.State);
			if (!H.B[I].IsValid()) return Reject("Texture buffer import failed");
		}
		H.Atlas = Graph.ImportExternalTexture(Image.DebugName,Atlas,Image,ImageState);
		if (!H.Atlas.IsValid()) return Reject("Texture atlas import failed");

		Frame.Snapshot = Snapshot+1;
		Frame.ContentRevision = ContentRevision+U64(Snapshot==0 || !Changes.empty());
		Frame.View = View;
		Frame.Table = H.B[Table];
		Frame.Feedback = H.B[Feedback];
		Frame.Pool = H.Atlas;
		Batch.Inspect = Inspect;
		Batch.Probes = Num(Probes);
		const FWork Work{Lo(Frame.Snapshot),Hi(Frame.Snapshot),View,Num(Changes),Num(Probes),PageLimit,SampleOffset};
		if (!Stage(Graph,FrameSlot,H,Batch,Words,Changes)) return Reject("Texture upload staging failed");
		if (!Reset(Graph,H) || !Dispatch(Graph,H,Work,Map)) return Reject("Texture publication failed");
		Recording = true;
		if ((Consumers && !Consumers(Graph,Frame)) || (!Probes.empty() && !Dispatch(Graph,H,Work,Probe)) ||
			!Dispatch(Graph,H,Work,Count) || !Dispatch(Graph,H,Work,Compact) ||
			!Capture(Graph,FrameSlot,H,Batch,!Probes.empty() || Consumers))
		{
			Recording = false;
			return Reject("Texture sampling or feedback recording failed");
		}
		Out = Frame;
		Pending[Frame.Readback.Index] = std::move(Batch);
		Graph.OnFrameSubmitted([this,Updates=std::move(Updates),Inspect](const FRHIFrameReceipt& Receipt)
		{
			Publish(Receipt,Updates,Inspect);
		});
		return true;
	}

	bool Ready(const FTextureFrame& F) const override
	{
		if (!Initialized || F.Readback.Index>=Pending.size() ||
			!Readback.Ready(F.Readback) || !Upload.Ready(F.Upload)) return false;
		const auto& P = Pending[F.Readback.Index];
		return P.Frame.Snapshot==F.Snapshot && P.Frame.View==F.View && P.Frame.Upload==F.Upload &&
			P.Frame.Readback==F.Readback && (F.Snapshot!=1 || Bootstrap.Ready(P.Bootstrap));
	}

private:
	bool Inspect(const FPending& P,FTextureResult& R) const
	{
		const auto& Ticket = P.Frame.Readback;
		FWords Words(Buffers[Table].Desc.SizeBytes/4);
		if (!Readback.Read(Ticket,std::as_writable_bytes(std::span(Words)),P.TableOffset) ||
			Pair(Words[8],Words[9])!=P.Frame.Snapshot || Words[0]!=Num(Layout.Entries) ||
			Words[1]!=Layout.Pages || Words[2]!=Layout.OwnersOffset || Words[3]!=Layout.MappingsOffset ||
			Words[4]!=Owners.size() || Words[5]!=Layout.PitchX || Words[6]!=Layout.PitchY ||
			Words[7]!=Layout.Columns) return false;
		std::vector<std::byte> AtlasBytes(Layout.AtlasBytes());
		if (!Readback.Read(Ticket,AtlasBytes,P.PoolOffset)) return false;
		R.Pool.resize(AtlasBytes.size());
		std::vector<bool> Seen(Owners.size());
		for (U32 I=0; I<Layout.Entries.size(); ++I)
		{
			const auto& E = Layout.Entries[I];
			for (U32 J=0; J<E.HostSlots.size(); ++J)
			{
				const U32 At = Layout.MappingsOffset+(E.Base+J)*3;
				const U64 Gen = Pair(Words[At+1],Words[At+2]);
				if (!Words[At])
				{
					if (Gen || J+1>=E.FirstPinned) return false;
					continue;
				}
				const U32 S = Words[At]-1;
				if (S>=Seen.size() || Seen[S] || !Gen) return false;
				Seen[S] = true;
				const U32 O = Layout.OwnersOffset+S*6;
				if (Words[O]!=I || Pair(Words[O+1],Words[O+2])!=E.Generation ||
					Words[O+3]!=J+1 || Pair(Words[O+4],Words[O+5])!=Gen) return false;
				R.Mappings.push_back({I,J+1,S,Gen});
				// Expose only initialized bytes belonging to this snapshot.
				const auto& Page = E.Directory->Pages[J];
				const U32 X = S%R.Columns*R.SlotWidth;
				const U32 Y = S/R.Columns*R.SlotHeight;
				for (U32 Row=0; Row<Page.PhysicalHeight; ++Row)
				{
					const U64 Offset = 4ull*(U64(Y+Row)*R.Width+X);
					std::memcpy(R.Pool.data()+Offset,AtlasBytes.data()+Offset,4ull*Page.PhysicalWidth);
				}
			}
		}
		for (U32 S=0; S<Seen.size(); ++S)
			if (Seen[S]!=(Words[Layout.OwnersOffset+S*6+3]!=0)) return false;
		return true;
	}

	bool Decode(const FPending& P,FTextureResult& R,std::string& Error) const
	{
		const auto Copy = [&](auto& Values,U64 Offset)
		{
			return Values.empty() || Readback.Read(P.Frame.Readback,std::as_writable_bytes(std::span(Values)),Offset);
		};
		std::array<U32,KHeader> Head{};
		if (!Copy(Head,0) || !Copy(R.Arguments,P.ArgsOffset))
			return Fail(Error,"Texture feedback header read failed");
		R.Width = Layout.Width;
		R.Height = Layout.Height;
		R.Columns = Layout.Columns;
		R.SlotWidth = Layout.PitchX;
		R.SlotHeight = Layout.PitchY;
		R.Snapshot = Pair(Head[4],Head[5]);
		R.View = Head[3];
		R.Attempted = Head[0];
		R.Consumed = Head[7];
		R.Overflow = Head[8];
		R.Fault = Head[1];
		R.PageLimit = Head[6];
		if (R.Fault) return Fail(Error,std::format("GPU texture fault code={}",R.Fault));
		if (R.Snapshot!=P.Frame.Snapshot || R.View!=P.Frame.View || R.PageLimit!=PageLimit ||
			Head[2]!=P.Probes || R.Attempted>Layout.Pages || R.Consumed!=(std::min)(R.Attempted,PageLimit) ||
			R.Overflow!=R.Attempted-R.Consumed || R.Arguments!=std::array<U32,3>{(R.Attempted+63)/64,1,1})
			return Fail(Error,"Texture feedback generation or counter mismatch");
		if (R.Overflow)
			return Fail(Error,std::format("Texture feedback requires {} pages, capacity {}",R.Attempted,PageLimit));
		FWords Rows(KFeedbackWords*R.Consumed);
		if (!Copy(Rows,4*KHeader)) return Fail(Error,"Texture feedback read failed");
		R.Feedback.reserve(R.Consumed);
		U64 Requests{}, Hits{};
		std::set<U32> Unique;
		for (U32 I=0; I<Rows.size(); I+=KFeedbackWords)
		{
			const U32* W = Rows.data()+I;
			const FFeedback F{W[0],W[1],W[2],Pair(W[3],W[4]),Pair(W[5],W[6]),W[7],W[8],W[9]};
			if (F.Resource>=Layout.Entries.size()) return Fail(Error,"Invalid texture feedback resource");
			const auto& E = Layout.Entries[F.Resource];
			if (F.Generation!=E.Generation || !F.Page || F.Page>E.HostSlots.size() ||
				!Unique.insert(E.Base+F.Page-1).second || (!F.Hits && !F.Requests) ||
				(F.Hits ? (F.Slot>=Owners.size() || !F.SlotGeneration || F.Misses || F.Hits<F.Requests) :
				(F.Slot!=UINT32_MAX || F.SlotGeneration || F.Misses!=F.Requests || F.Page>=E.FirstPinned)))
				return Fail(Error,"Invalid texture feedback page, slot or heat");
			Requests += F.Requests;
			Hits += F.Hits;
			R.Feedback.push_back(F);
		}
		if (Requests!=Hits || Requests<P.Probes) return Fail(Error,"Unbalanced texture feedback");
		R.Samples.resize(P.Probes);
		if (!Copy(R.Samples,4ull*SampleOffset)) return Fail(Error,"Texture probe read failed");
		if (P.Inspect && !Inspect(P,R)) return Fail(Error,"Invalid GPU texture table or pool readback");
		return true;
	}

public:
	bool Consume(const FTextureFrame& F,FTextureResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(F)) return Fail(Error,"Texture feedback pending or stale");
		const auto& P = Pending[F.Readback.Index];
		FTextureResult Result;
		const bool Valid = Decode(P,Result,Error);
		if (!Readback.Retire(F.Readback) || !Upload.Retire(F.Upload) ||
			(F.Snapshot==1 && (!Bootstrap.Retire(P.Bootstrap) || !Bootstrap.Close())))
			return Fail(Error,"Texture staging retirement failed");
		if (!Valid)
		{
			Result.Feedback.clear();
			Result.Samples.clear();
			Result.Mappings.clear();
			Result.Pool.clear();
		}
		Out = std::move(Result);
		return Valid;
	}
};
} // namespace

class FTextureGpuModule final : public IModule, public ITextureGpu
{
public:
	bool Startup(FModuleContext& Context) override { return Context.Services.Register<ITextureGpu>(this); }
	void Shutdown(FModuleContext& Context) override { Context.Services.Unregister<ITextureGpu>(this); }
	std::unique_ptr<ITextureResidency> CreateResidency() override { return std::make_unique<FSession>(); }
};
} // namespace Maho::TextureGpu

static constexpr const char* KTextureGpuDependencies[] = { "Render", "RHI", "ShaderProgram", nullptr };
MAHO_IMPLEMENT_MODULE(::Maho::TextureGpu::FTextureGpuModule, "TextureGpu", KTextureGpuDependencies)
