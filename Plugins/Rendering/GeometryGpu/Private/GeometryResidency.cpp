/// GPU-driven GPAG installation. See docs/ue_distill/GeometryGpuInstall.md
/// for source locations and the direction of the three DAG traversals.
#include "GeometryResidency.h"

#include <GeometryBuilder/GeometryPagesFormat.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <format>
#include <set>

namespace Maho::GeometryGpu
{
namespace
{
#include "GeometryDirectory.generated.h"
#include "GeometryPool.generated.h"
#include "GeometryStream.generated.h"
#include "GeometryPatch.generated.h"
#include "GeometryLinks.generated.h"
#include "GeometryState.generated.h"
#include "GeometrySeeds.generated.h"
#include "GeometryIndirect.generated.h"
#include "GeometryWork.generated.h"

namespace GP = GeometryBuilder::Pages;
using namespace PageStreaming;
using FWords = std::vector<U32>;
using EState = ERHIBufferState;
using EUsage = ERHIBufferUsage;

/// Every registration session owns a disjoint revision range so a rebuilt
/// residency can never alias the content revision of its predecessor.
std::atomic<U64> GeometrySessionRevision{1ull<<32};

enum EBuffer : U32
{
	Stream, Directory, Table, Pool, Links, State, Seeds, Args, BufferCount
};
enum EKernel : U32
{
	Map, Pages, Install, Demand, Request, Compact, Seal, CutScan, Witness, Count, KernelCount
};
constexpr std::array<std::string_view,KernelCount> KPrograms = {
	"Geometry.Map","Geometry.Pages","Geometry.Install","Geometry.Demand","Geometry.Request",
	"Geometry.Compact","Geometry.Seal","Geometry.CutScan","Geometry.Witness","Geometry.Count"
};
constexpr std::array<std::string_view,BufferCount> KNames = {
	"Geometry.Feedback","Geometry.Directory","Geometry.Table","Geometry.Pool",
	"Geometry.Links","Geometry.State","Geometry.Seeds","Geometry.Indirect"
};
static_assert(KGeometryStreamBinding == KStorageBufferBindingBase + Stream &&
	KGeometryDirectoryBinding == KStorageBufferBindingBase + Directory &&
	KGeometryPatchBinding == KStorageBufferBindingBase + Table &&
	KGeometryPoolBinding == KStorageBufferBindingBase + Pool &&
	KGeometryLinksBinding == KStorageBufferBindingBase + Links &&
	KGeometryStateBinding == KStorageBufferBindingBase + State &&
	KGeometrySeedsBinding == KStorageBufferBindingBase + Seeds &&
	KGeometryIndirectBinding == KStorageBufferBindingBase + Args &&
	BufferCount <= KMaxStorageBufferBindings);

struct FWork
{
	U32 Queue{};
	FGeneration Snapshot;
	U32 Resource{}, SampleBase{}, SampleLimit{}, Roots{}, Changes{}, Demands{}, PageLimit{}, Tasks{}, Reserved{};
};
static_assert(KGeometryWorkBlockBytes == sizeof(FWork));
static_assert(KGeometryWorkOffset_Queue == offsetof(FWork,Queue));
static_assert(KGeometryWorkOffset_SnapshotLo == offsetof(FWork,Snapshot));
static_assert(KGeometryWorkOffset_SnapshotHi == offsetof(FWork,Snapshot)+4);
static_assert(KGeometryWorkOffset_Resource == offsetof(FWork,Resource));
static_assert(KGeometryWorkOffset_SampleBase == offsetof(FWork,SampleBase));
static_assert(KGeometryWorkOffset_SampleLimit == offsetof(FWork,SampleLimit));
static_assert(KGeometryWorkOffset_Roots == offsetof(FWork,Roots));
static_assert(KGeometryWorkOffset_Changes == offsetof(FWork,Changes));
static_assert(KGeometryWorkOffset_Demands == offsetof(FWork,Demands));
static_assert(KGeometryWorkOffset_PageLimit == offsetof(FWork,PageLimit));
static_assert(KGeometryWorkOffset_Tasks == offsetof(FWork,Tasks));
static_assert(sizeof(FGeometryAddress) == 16 && sizeof(FGeometrySample) == 51*4);

constexpr U32 KInvocations = 65535u*64;
constexpr U32 KFeedbackHeader = 16;
using FBindings = std::array<FRDGBufferHandle,BufferCount>;

template<class T>
U32 Num(const T& List) { return static_cast<U32>(List.size()); }

template<class T>
void Put(FWords& Words, U32 At, const T& Value)
{
	static_assert(std::is_trivially_copyable_v<T>);
	std::memcpy(Words.data()+At,&Value,sizeof(Value));
}

struct FEntry
{
	U64 Generation{};
	FResource Info;
	U32 Ready{}, Expanded{}, Leaf{}, Addresses{};
	std::shared_ptr<const GP::FDirectory> Desc;
	FWords HostSlots;
};

/// Queue numbers follow dependency depth for pages and parent level for
/// groups. Registration builds only static adjacency and capacities, never
/// an expanded closure, loaded group, page availability or cut.
struct FLayout
{
	std::vector<FEntry> Entries;
	FWords PageQueues, GroupQueues;
	FWords Metadata, InitialTable, StaticLinks, InitialState;
	U32 FeedbackQueue{}, TotalRoots{}, TotalPages{}, TotalClusters{};

	U32 Queue(U32 N)
	{
		const U32 Start = Num(InitialState);
		InitialState.resize(Start+3+2*N);
		InitialState[Start+2] = N;
		return Start;
	}

	void Range(U32 At, const FWords& Values)
	{
		StaticLinks[At] = Num(StaticLinks);
		StaticLinks[At+1] = Num(Values);
		StaticLinks.insert(StaticLinks.end(),Values.begin(),Values.end());
	}

	bool Build(std::span<const FStreamResource> Resources, U32 Slots)
	{
		if (Resources.empty() || Resources.size() > Slots) return false;
		const U32 Owners = 8 + Num(Resources)*8;
		InitialTable.resize(Owners+8*Slots);
		Put(InitialTable,0,FTableHeader{1,{},Num(Resources),Owners,Slots});
		for (U32 I=0; I<Slots; ++I) Put(InitialTable,Owners+I*8,FOwner{});
		StaticLinks.resize(Num(Resources)*8);
		InitialState.resize(4);
		std::vector<FWords> ByPageDepth, ByGroupLevel;
		for (U32 R=0; R<Resources.size(); ++R)
		{
			const auto& Source = Resources[R];
			const auto* Reader = Source.Reader ? Source.Reader->GetDirectory() : nullptr;
			if (!Reader || !Source.Generation || !Source.Directory ||
				Reader->Metadata.empty() || Reader->Metadata.size()%4 ||
				Reader->Metadata.size() > KStorageLimit-Metadata.size()*4) return false;
			// Only the supplied authenticated reader determines the raw indices
			// seen by the shaders, including all derived reverse edges.
			auto Verified = std::make_shared<GP::FDirectory>();
			if (!GP::DecodeDirectory(*Reader,*Verified) || Source.Directory->DagId != Verified->DagId) return false;
			const auto& D = *Verified;
			const U32 P = Num(D.Pages), G = Num(D.Groups), C = Num(D.Clusters);
			if (P > KInvocations-TotalPages || C > KInvocations-TotalClusters ||
				D.RootPageCount > Slots-TotalRoots) return false;
			TotalPages += P;
			TotalRoots += D.RootPageCount;
			TotalClusters += C;
			auto& E = Entries.emplace_back();
			E.Desc = Verified;
			E.Generation = Source.Generation;
			E.HostSlots.resize(P,UINT32_MAX);
			E.Info = { E.Generation, Num(Metadata), Num(Reader->Metadata)/4, Num(InitialTable), P };
			Metadata.resize(Metadata.size()+E.Info.DirectoryWords);
			std::memcpy(Metadata.data()+E.Info.DirectoryOffset,Reader->Metadata.data(),Reader->Metadata.size());
			Put(InitialTable,8+R*8,E.Info);
			InitialTable.resize(InitialTable.size()+P*6);
			for (U32 I=0; I<P; ++I) Put(InitialTable,E.Info.MappingsOffset+I*6,FMapping{});

			const auto Reserve = [&](U32 N,U32 Value=0)
			{
				const auto Start = Num(InitialState);
				InitialState.resize(Start+N,Value);
				return Start;
			};
			E.Ready = Reserve(P);
			E.Expanded = Reserve(G);
			E.Leaf = Reserve(C,1);
			E.Addresses = Reserve(Num(D.Nodes)*16);
			for (U32 I=0; I<D.Nodes.size()*4; ++I) Put(InitialState,E.Addresses+4*I,FGeometryAddress{});
			const U32 PageBase = Num(StaticLinks), GroupBase = PageBase+7*P;
			StaticLinks.resize(GroupBase+3*G);
			Put(StaticLinks,8*R,std::array<U32,8>{PageBase,GroupBase,E.Ready,E.Expanded,
				E.Leaf,E.Addresses,Reserve(P),Reserve(G)});

			FWords Depth(P);
			std::vector<FWords> PageUsers(P), GroupUsers(G);
			for (U32 I=0; I<P; ++I)
			{
				for (U32 Parent : D.Pages[I].Dependencies)
				{
					Depth[I] = (std::max)(Depth[I],Depth[Parent]+1);
					PageUsers[Parent].push_back(I);
				}
				if (Depth[I]>=ByPageDepth.size()) ByPageDepth.resize(Depth[I]+1);
				ByPageDepth[Depth[I]].push_back(PageBase+7*I);
			}
			for (U32 I=0; I<P; ++I)
			{
				const U32 Row = PageBase+7*I;
				Range(Row+1,D.Pages[I].Dependencies);
				Range(Row+3,PageUsers[I]);
				Range(Row+5,D.Pages[I].Parts);
				if (StaticLinks.size() > KStorageLimit/4) return false;
			}
			for (U32 I=0; I<G; ++I)
			{
				const auto& Group = D.Groups[I];
				const U32 Level = D.Clusters[Group.FirstParent].Level;
				if (Level>ByGroupLevel.size()) ByGroupLevel.resize(Level);
				ByGroupLevel[Level-1].push_back(GroupBase+3*I);
				for (U32 J=0; J<Group.ParentCount; ++J)
				{
					const U32 Parent = D.Clusters[Group.FirstParent+J].ConsumingGroup;
					if (Parent == GP::KNone) continue;
					auto& Users = GroupUsers[Parent];
					if (Users.empty() || Users.back()!=I) Users.push_back(I);
				}
			}
			for (U32 I=0; I<G; ++I) Range(GroupBase+3*I+1,GroupUsers[I]);
		}
		const auto Layers = [&](const std::vector<FWords>& Buckets,FWords& Queues)
		{
			for (const auto& Bucket : Buckets)
			{
				Queues.push_back(Queue(Num(Bucket)));
				for (U32 Row : Bucket) StaticLinks[Row] = Queues.back();
			}
		};
		Layers(ByPageDepth,PageQueues);
		Layers(ByGroupLevel,GroupQueues);
		FeedbackQueue = Queue(TotalPages);
		return StaticLinks.size()<=KStorageLimit/4 && InitialTable.size()<=KStorageLimit/4 &&
			InitialState.size()<=KStorageLimit/4;
	}

	void ReleaseStaging()
	{
		for (auto* Words : {&Metadata,&InitialTable,&StaticLinks,&InitialState}) FWords{}.swap(*Words);
	}
};

struct FSlot
{
	U32 Resource = UINT32_MAX, Page = UINT32_MAX;
	U64 Generation{}, RetiredEpoch{};
};
struct FUpdate
{
	U32 Slot{};
	FSlot Owner;
	bool Remove{};
};
struct FPending
{
	FGeometryFrame Frame;
	FTransferTicket Bootstrap;
	std::vector<FDemand> Demands;
	bool Inspect{};
	U64 StateOffset{},TableOffset{},ArgsOffset{};
};

struct FDeviceBuffer
{
	FRHIBufferDesc Desc;
	FRHIBufferHandle Handle;
	EState Initial = EState::Undefined;
};

class FResidency final : public IGeometryResidency
{
	IRHI* Rhi{};
	U64 Device{}, Snapshot{}, ContentRevision{}, LastEpoch{};
	U32 MaxChanges{}, SampleLimit{}, SampleBase{}, PageLimit{};
	bool Initialized{}, Recording{};
	FLayout Layout;
	std::vector<FSlot> Owners;
	std::vector<FPending> Pending;
	FPageTransferRing Bootstrap, Upload, Readback;
	std::array<FDeviceBuffer,BufferCount> Buffers{};
	std::array<FRHIComputePipelineHandle,KernelCount> Pipes{};

	bool Current() const
	{
		return Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}
	static bool Fail(std::string& Error, std::string Message)
	{
		Error = std::move(Message);
		return false;
	}

public:
	bool Initialize(std::span<const FStreamResource> Resources,U32 Slots,U32 ChangeLimit,
		bool EnableInspection,std::string& Error,U32 MaxFeedbackPages) override
	{
		Error.clear();
		if (Rhi || !Slots || Slots>KPoolSlotLimit || !ChangeLimit || ChangeLimit>Slots || !MaxFeedbackPages)
			return Fail(Error,"Invalid geometry pool or change capacity");
		Rhi = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		if (!Rhi || !Rhi->IsInitialized() || !(Device=Rhi->GetDeviceGeneration()) ||
			!Render || !Library || !Library->IsLibraryLoaded() || !Rhi->GetFramesInFlight() ||
			Rhi->GetFramesInFlight()>UINT32_MAX)
			return Fail(Error,"Geometry residency requires a live renderer and shader library");
		const FGeometryPoolLimits Limits(GetRHIBufferLimits(Rhi));
		if (Slots>Limits.MaxSlots)
			return Fail(Error,std::format("Geometry pool requires {} slots, device permits {}",Slots,Limits.MaxSlots));
		const auto Lanes = static_cast<U32>(Rhi->GetFramesInFlight());
		if (!Limits.FitsUpload(ChangeLimit,Lanes))
			return Fail(Error,std::format("Geometry upload requires {} bytes per lane, device permits {}",
				GeometryUploadLaneBytes(ChangeLimit),Limits.BufferBytes));
		if (!Layout.Build(Resources,Slots) || ChangeLimit<Layout.TotalRoots)
			return Fail(Error,"Invalid GPAG registration, SSBO limits or insufficient root capacity");

		MaxChanges = ChangeLimit;
		PageLimit = (std::min)(MaxFeedbackPages,Layout.TotalPages);
		const U64 Prefix = KFeedbackHeader+3ull*PageLimit;
		const U64 Samples = EnableInspection ? (std::min<U64>)(Layout.TotalClusters,U64(Slots)*GP::KMaxClusters) : 0;
		const std::array<U64,BufferCount> Words = {
			Prefix+Samples*51,Layout.Metadata.size(),Layout.InitialTable.size(),U64(Slots)*(KPageBytes/4),
			Layout.StaticLinks.size(),Layout.InitialState.size(),GeometrySeedWords(MaxChanges),3
		};
		for (U32 I=0; I<BufferCount; ++I)
		{
			const U64 Limit = I==Pool ? Limits.StorageBytes : (std::min<U64>)(Limits.StorageBytes,KStorageLimit);
			if (!Words[I] || Words[I]>Limit/4)
				return Fail(Error,std::format("{} requires {} words, capacity {}",KNames[I],Words[I],Limit/4));
		}
		SampleBase = static_cast<U32>(Prefix);
		SampleLimit = static_cast<U32>(Samples);
		const auto InitBytes = 4*(Words[Directory]+Words[Table]+Words[Links]+Words[State]);
		const auto UploadBytes = GeometryUploadLaneBytes(MaxChanges);
		const auto CopyBytes = 4*(Words[Stream]+(EnableInspection ? Words[State]+Words[Table]+3 : 0));
		if (InitBytes>Limits.BufferBytes || CopyBytes>Limits.BufferBytes || CopyBytes>UINT64_MAX/Lanes)
			return Fail(Error,std::format("Geometry staging requires {} bootstrap and {} readback bytes, limit {}",
				InitBytes,CopyBytes,Limits.BufferBytes));
		for (U32 I=0; I<KernelCount; ++I)
		{
			if (!EnableInspection && (I==CutScan || I==Witness)) continue;
			const auto Name = KPrograms[I];
			FProgramKey Key;
			FWords Code;
			if (!Library->AcquireProgramForDevice(FProgramId::FromName(Name),EShaderStageType::Compute,
				{},Code,&Key,&Error) || Code.empty() || !Key.IsValid())
				return Fail(Error,std::format("Could not acquire {}: {}",Name,Error));
			FRHIComputePipelineDesc Desc;
			Desc.ComputeSpirv = Code;
			Desc.PushConstantBytes = KGeometryWorkBlockBytes;
			Desc.StorageBufferBindingCount = I==Count ? U32(BufferCount) : U32(Args);
			Desc.DebugName = Name;
			Pipes[I] = Render->GetOrCreateComputePipeline(Desc);
			if (!Pipes[I].IsValid()) return Fail(Error,std::format("Could not create {}",Name));
		}
		Owners.resize(Slots);
		Pending.resize(Lanes);
		for (U32 I=0; I<BufferCount; ++I)
		{
			auto Usage = EUsage::Storage | EUsage::TransferSrc | EUsage::TransferDst;
			if (I==Args) Usage = Usage | EUsage::Indirect;
			auto& B = Buffers[I];
			B.Desc = {4ull*Words[I],Usage,ERHIMemoryUsage::GpuOnly,KNames[I]};
			B.Handle = Rhi->CreateBuffer(B.Desc);
			if (!B.Handle.IsValid()) return Fail(Error,std::format("Allocation failed for {}",KNames[I]));
		}
		if (!Bootstrap.Initialize(*Rhi,ETransfer::Upload,{1,4,InitBytes}) ||
			!Upload.Initialize(*Rhi,ETransfer::Upload,{Lanes,1+MaxChanges,UploadBytes}) ||
			!Readback.Initialize(*Rhi,ETransfer::Readback,{Lanes,4,CopyBytes}))
			return Fail(Error,"Could not reserve the geometry staging rings");
		Initialized = true;
		return true;
	}

	bool Close() override
	{
		if (Recording || (Current() && !Rhi->IsFrameEpochComplete(LastEpoch))) return false;
		if (!Bootstrap.Close() || !Upload.Close() || !Readback.Close()) return false;
		if (Current())
		{
			for (auto& B : Buffers)
				if (B.Handle.IsValid()) Rhi->DestroyBuffer(B.Handle);
		}
		Buffers = {};
		LastEpoch = Snapshot = 0;
		ContentRevision = GeometrySessionRevision.fetch_add(1ull<<32);
		Initialized = false;
		Rhi = nullptr;
		Layout = {};
		Owners.clear();
		Pending.clear();
		return true;
	}

private:
	/// Prove that the scatter writes are disjoint and match the previously
	/// submitted state. Do not simulate dependency readiness here.
	bool Prepare(std::span<const FPageChange> Changes,std::span<const FDemand> Demands,
		std::vector<FUpdate>& Updates,FWords& Input,std::string& Error) const
	{
		std::set<U32> UsedSlots;
		std::set<U64> UsedPages;
		U32 Roots{};
		for (const auto& C : Changes)
		{
			const U32 R = C.Resource, P = C.Page;
			if (R>=Layout.Entries.size() || P>=Layout.Entries[R].Info.Pages ||
				C.Slot>=Owners.size() || !C.SlotGeneration ||
				!UsedSlots.insert(C.Slot).second || !UsedPages.insert((U64(R)<<32)|P).second)
				return Fail(Error,"Invalid or aliased geometry mapping");
			const auto& E = Layout.Entries[R];
			const auto& D = *E.Desc;
			const auto& Previous = Owners[C.Slot];
			const bool Remove = C.Data.empty();
			if (P<D.RootPageCount)
			{
				if (Snapshot || Remove) return Fail(Error,"Cannot replace or release a geometry root");
				++Roots;
			}
			const auto& Page = D.Pages[P];
			if (Remove)
			{
				if (Previous.Resource!=R || Previous.Page!=P || Previous.Generation!=C.SlotGeneration ||
					E.HostSlots[P]!=C.Slot) return Fail(Error,"Stale geometry unmap");
			}
			else
			{
				if (Previous.Resource!=UINT32_MAX || E.HostSlots[P]!=UINT32_MAX ||
					C.SlotGeneration<=Previous.Generation || !Rhi->IsFrameEpochComplete(Previous.RetiredEpoch))
					return Fail(Error,"Stale geometry upload or slot still referenced");
				if (C.Data.size()!=Page.GpuBytes || ComputeSha256(C.Data)!=Page.LogicalHash)
					return Fail(Error,"Geometry page payload does not match the registered revision");
			}
			Updates.push_back({C.Slot,{R,P,C.SlotGeneration},Remove});
			const FGeneration Gen(C.SlotGeneration);
			Input.insert(Input.end(),{R,P,C.Slot,Gen.Lo,Gen.Hi,
				Remove?0u:Page.GpuBytes,Remove?0u:Num(Page.Clusters),0u});
		}
		if (!Snapshot && Roots!=Layout.TotalRoots) return Fail(Error,"Missing geometry root mapping");
		for (const auto& D : Demands)
		{
			if (D.Resource>=Layout.Entries.size() || Layout.Entries[D.Resource].Generation!=D.Generation ||
				D.Group>=Layout.Entries[D.Resource].Desc->Groups.size())
				return Fail(Error,"Stale or invalid geometry demand");
			const FGeneration Gen(D.Generation);
			Input.insert(Input.end(),{D.Resource,D.Group,Gen.Lo,Gen.Hi});
		}
		// Empty frames still submit their feedback header and snapshot.
		if (Input.empty()) Input.push_back(0);
		return true;
	}

	/// A single RDG pass owns the internal transitions. Only gState and
	/// gStream are writable between layers. Count writes a separate indirect
	/// buffer that is never bound by the dispatch that consumes it.
	void Run(const FRDGPassContext& Context,const FBindings& Handles,FWork Work,bool Inspect) const
	{
		auto& L = Context.CommandList;
		std::array<FRHIBufferHandle,BufferCount> H;
		for (U32 I=0; I<BufferCount; ++I) H[I] = Context.GetRHIBuffer(Handles[I]);
		const auto Bind = [&](U32 Kernel)
		{
			const auto Pipeline = Pipes[Kernel];
			L.BindComputePipeline(Pipeline);
			L.PushComputeConstants(Pipeline,0,KGeometryWorkBlockBytes,&Work);
			for (U32 I=0; I<(Kernel==Count ? U32(BufferCount) : U32(Args)); ++I)
				L.BindStorageBuffer(I,H[I]);
		};
		constexpr auto RW = EState::StorageReadWrite;
		const auto Barrier = [&]
		{
			L.BufferBarrier(H[State],RW,RW);
			L.BufferBarrier(H[Stream],RW,RW);
		};
		const auto Direct = [&](U32 Kernel,U32 Items)
		{
			Bind(Kernel);
			L.Dispatch((Items+63)/64);
			Barrier();
		};
		const auto Indirect = [&](U32 Kernel,U32 Queue)
		{
			Work.Queue = Queue;
			Direct(Count,1);
			L.BufferBarrier(H[Args],RW,EState::IndirectRead);
			Bind(Kernel);
			L.DispatchIndirect(H[Args]);
			L.BufferBarrier(H[Args],EState::IndirectRead,RW);
			Barrier();
		};

		Direct(Map,(std::max)(1u,Work.Changes));
		L.BufferBarrier(H[Table],RW,RW);
		if (Work.Changes)
		{
			for (U32 Q : Layout.PageQueues) Indirect(Pages,Q);
			for (auto I=Layout.GroupQueues.rbegin(); I!=Layout.GroupQueues.rend(); ++I)
				Indirect(Install,*I);
		}
		if (Work.Demands)
		{
			Direct(Demand,Work.Demands);
			for (U32 Q : Layout.GroupQueues) Indirect(Request,Q);
			Indirect(Compact,Layout.FeedbackQueue);
		}
		Direct(Seal,1);
		if (Inspect)
		{
			for (U32 R=0; R<Layout.Entries.size(); ++R)
			{
				Work.Resource = R;
				Direct(CutScan,Num(Layout.Entries[R].Desc->Parts));
			}
			Indirect(Witness,UINT32_MAX);
			Direct(Seal,1);
		}
	}

	bool Schedule(IRDGBuilder& Graph,const FBindings& H,FWork Work,bool Inspect) const
	{
		const auto Clear = Graph.AddPass("Geometry.Reset",[H](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			P.WriteBuffer(H[Stream],EState::TransferDst);
			return [H](const FRDGPassContext& C)
			{
				C.CommandList.FillBuffer(C.GetRHIBuffer(H[Stream]),0,4*KFeedbackHeader,0);
			};
		});
		const auto Compute = Graph.AddPass("Geometry.Residency",[this,H,Work,Inspect](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			for (auto I : {Stream,State,Table,Args}) P.WriteBuffer(H[I],EState::StorageReadWrite);
			for (auto I : {Directory,Links,Pool,Seeds}) P.ReadBuffer(H[I],EState::ShaderRead);
			return [this,H,Work,Inspect](const FRDGPassContext& C){ Run(C,H,Work,Inspect); };
		});
		return Clear.IsValid() && Compute.IsValid();
	}

	bool Stage(IRDGBuilder& Graph,std::size_t FrameSlot,const FBindings& H,FPending& Batch,
		const FWords& Input,std::span<const FPageChange> Changes)
	{
		U64 Position{};
		auto& Frame = Batch.Frame;
		const auto Send = [&](FPageTransferRing& Ring,FTransferTicket Ticket,
			U32 Index,U64 Offset,std::span<const std::byte> Data)
		{
			Frame.UploadedBytes += Data.size();
			return Ring.Stage(Ticket,Graph,{H[Index],Offset},Data,Position);
		};
		if (!Snapshot)
		{
			auto& Boot = Batch.Bootstrap;
			if (!Bootstrap.Open(FrameSlot,Boot)) return false;
			if (!Send(Bootstrap,Boot,Directory,0,std::as_bytes(std::span(Layout.Metadata))) ||
				!Send(Bootstrap,Boot,Table,0,std::as_bytes(std::span(Layout.InitialTable))) ||
				!Send(Bootstrap,Boot,Links,0,std::as_bytes(std::span(Layout.StaticLinks))) ||
				!Send(Bootstrap,Boot,State,0,std::as_bytes(std::span(Layout.InitialState))) ||
				!Bootstrap.Record(Boot,Graph)) return false;
		}
		if (!Upload.Open(FrameSlot,Frame.Upload) ||
			!Send(Upload,Frame.Upload,Seeds,0,std::as_bytes(std::span(Input)))) return false;
		for (const auto& C : Changes)
			if (!C.Data.empty() && !Send(Upload,Frame.Upload,Pool,U64(C.Slot)*KPageBytes,C.Data)) return false;
		return Upload.Record(Frame.Upload,Graph);
	}

	bool Capture(IRDGBuilder& Graph,std::size_t FrameSlot,const FBindings& H,FPending& Batch)
	{
		auto& Frame = Batch.Frame;
		auto& Ticket = Frame.Readback;
		if (!Readback.Open(FrameSlot,Ticket)) return false;
		const auto Copy = [&](U32 Index,U64 Bytes,U64& At)
		{
			Frame.ReadbackBytes += Bytes;
			return Readback.Capture(Ticket,Graph,{H[Index]},Bytes,At);
		};
		U64 Offset{};
		const U64 Prefix = Batch.Demands.empty() ? KFeedbackHeader : SampleBase;
		if (!Copy(Stream,Batch.Inspect ? Buffers[Stream].Desc.SizeBytes : 4*Prefix,Offset)) return false;
		if (Batch.Inspect &&
			(!Copy(State,Buffers[State].Desc.SizeBytes,Batch.StateOffset) ||
			 !Copy(Table,Buffers[Table].Desc.SizeBytes,Batch.TableOffset) ||
			 !Copy(Args,Buffers[Args].Desc.SizeBytes,Batch.ArgsOffset))) return false;
		if (!Readback.Record(Ticket,Graph)) return false;
		// These are the only writable buffers exposed to additional consumers.
		// Re-establish one read-only state on both inspection and regular paths.
		return Graph.AddPass("Geometry.Publish",[H](IRDGPassBuilder& P)->FRDGExecuteFn
		{
			P.ReadBuffer(H[Table],EState::ShaderRead);
			P.ReadBuffer(H[State],EState::ShaderRead);
			return [](const FRDGPassContext&){};
		}).IsValid();
	}

	void Publish(const FRHIFrameReceipt& Receipt,const std::vector<FUpdate>& Changes,bool Inspect)
	{
		Recording = false;
		if (!Receipt.Epoch) return;
		LastEpoch = Receipt.Epoch;
		++Snapshot;
		// Page installation and eviction are the only geometry content
		// changes. Feedback-only frames keep this revision strictly stable.
		if (Snapshot==1 || !Changes.empty()) ++ContentRevision;
		if (Snapshot==1) Layout.ReleaseStaging();
		for (const auto& Change : Changes)
		{
			const auto& Next = Change.Owner;
			Owners[Change.Slot] = Change.Remove ?
				FSlot{UINT32_MAX,UINT32_MAX,Next.Generation,LastEpoch} : Next;
			Layout.Entries[Next.Resource].HostSlots[Next.Page] = Change.Remove ? UINT32_MAX : Change.Slot;
		}
		for (auto& B : Buffers) B.Initial = EState::ShaderRead;
		Buffers[Stream].Initial = EState::TransferSrc;
		Buffers[Args].Initial = Inspect ? EState::TransferSrc : EState::StorageReadWrite;
	}

public:
	bool Record(IRDGBuilder& Graph,std::size_t FrameSlot,std::span<const FPageChange> Changes,
		std::span<const FDemand> Demands,bool Inspect,FGeometryFrame& Out,std::string& Error) override
	{
		Out = {};
		Error.clear();
		FPending Batch;
		const auto Reject = [&](const char* Reason)
		{
			Graph.FailFrame();
			(void)Bootstrap.Cancel(Batch.Bootstrap);
			(void)Upload.Cancel(Batch.Frame.Upload);
			(void)Readback.Cancel(Batch.Frame.Readback);
			if (Error.empty()) Error = Reason;
			return false;
		};
		if (!Initialized || Recording || !Current() || FrameSlot>=Pending.size() || Snapshot==UINT64_MAX ||
			Changes.size()>MaxChanges || Demands.size()>KMaxDemands || (Inspect && !SampleLimit))
			return Reject("Invalid geometry batch or frame capacity");
		std::vector<FUpdate> Updates;
		FWords Input;
		if (!Prepare(Changes,Demands,Updates,Input,Error)) return Reject("Invalid geometry update");
		FBindings H;
		for (U32 I=0; I<BufferCount; ++I)
		{
			const auto& B = Buffers[I];
			H[I] = Graph.ImportExternalBuffer(KNames[I],B.Handle,B.Desc,B.Initial);
			if (!H[I].IsValid()) return Reject("Geometry buffer import failed");
		}
		auto& Frame = Batch.Frame;
		Frame.Snapshot = Snapshot+1;
		Frame.ContentRevision = ContentRevision+U64(Snapshot==0 || !Changes.empty());
		Frame.Directory = H[Directory];
		Frame.Table = H[Table];
		Frame.Pool = H[Pool];
		Frame.Links = H[Links];
		Frame.State = H[State];
		Batch.Demands.assign(Demands.begin(),Demands.end());
		Batch.Inspect = Inspect;
		const FWork Work{0,Frame.Snapshot,0,SampleBase,SampleLimit,Layout.TotalRoots,Num(Changes),
			Num(Demands),PageLimit,Layout.FeedbackQueue};
		if (!Stage(Graph,FrameSlot,H,Batch,Input,Changes)) return Reject("Geometry upload staging failed");
		if (!Schedule(Graph,H,Work,Inspect)) return Reject("Geometry pass setup failed");
		if (!Capture(Graph,FrameSlot,H,Batch)) return Reject("Geometry readback staging failed");
		Out = Frame;
		Pending[Out.Readback.Index] = std::move(Batch);
		Graph.OnFrameSubmitted([this,Updates=std::move(Updates),Inspect](const FRHIFrameReceipt& Receipt)
		{
			Publish(Receipt,Updates,Inspect);
		});
		Recording = true;
		return true;
	}

	bool Ready(const FGeometryFrame& Frame) const override
	{
		if (!Initialized || !Readback.Ready(Frame.Readback) || !Upload.Ready(Frame.Upload) ||
			Frame.Readback.Index>=Pending.size()) return false;
		const auto& P = Pending[Frame.Readback.Index];
		return P.Frame.Snapshot==Frame.Snapshot && P.Frame.Upload==Frame.Upload &&
			P.Frame.Readback==Frame.Readback && (Frame.Snapshot!=1 || Bootstrap.Ready(P.Bootstrap));
	}

private:
	bool Decode(const FPending& P,FGeometryResult& Result,std::string& Error) const
	{
		const auto& Ticket = P.Frame.Readback;
		const auto Copy = [&](auto& Data,U64 Offset)
		{
			return Data.empty() || Readback.Read(Ticket,std::as_writable_bytes(std::span(Data)),Offset);
		};
		std::array<U32,KFeedbackHeader> Header{};
		if (!Copy(Header,0)) return Fail(Error,"Geometry feedback header read failed");
		Result.Snapshot = U64(Header[9])<<32 | Header[8];
		Result.VisitedPages = Header[0];
		Result.VisitedGroups = Header[1];
		Result.RequestedGroups = Header[2];
		Result.RequestedPages = Header[3];
		Result.Attempted = Header[6];
		Result.Consumed = Header[7];
		Result.Overflow = Header[11];
		Result.Fault = Header[5];
		Result.Valid = Header[10];
		Result.SampleLimit = SampleLimit;
		Result.PageLimit = PageLimit;
		if (Header[3]>PageLimit && !Header[4])
			return Fail(Error,std::format("Geometry feedback requires {} pages, capacity {}",Header[3],PageLimit));
		if (Header[4] || Header[11] || !Header[10])
			return Fail(Error,std::format("GPU geometry fault code={} count={} overflow={} valid={}",
				Header[5],Header[4],Header[11],Header[10]));
		if (Result.Snapshot!=P.Frame.Snapshot || Header[6]!=Header[7] || Header[6]>SampleLimit ||
			Header[3]>PageLimit || (Header[3]==0)!=P.Demands.empty() || (!P.Inspect && Header[6]))
			return Fail(Error,"Geometry feedback generation or count mismatch");
		FWords Feedback(3*Header[3]);
		if (!Copy(Feedback,4*KFeedbackHeader)) return Fail(Error,"Geometry feedback read failed");
		for (const auto& D : P.Demands) Result.Closures.push_back({D,{}});
		for (U32 I=0; I<Header[3]; ++I)
		{
			const U32 R = Feedback[I*3], Page = Feedback[I*3+1];
			U32 Mask = Feedback[I*3+2];
			if (!Mask || R>=Layout.Entries.size() || Page>=Layout.Entries[R].Info.Pages)
				return Fail(Error,"Geometry feedback out of bounds");
			for (; Mask; Mask &= Mask-1)
			{
				const U32 Index = static_cast<U32>(std::countr_zero(Mask));
				if (Index>=P.Demands.size() || R!=P.Demands[Index].Resource)
					return Fail(Error,"Geometry feedback source mismatch");
				Result.Closures[Index].Pages.push_back(Page);
			}
		}
		for (auto& C : Result.Closures)
		{
			std::sort(C.Pages.begin(),C.Pages.end());
			const auto Roots = Layout.Entries[C.Demand.Resource].Desc->RootPageCount;
			if (C.Pages.size()<Roots || C.Pages[Roots-1]!=Roots-1 ||
				std::adjacent_find(C.Pages.begin(),C.Pages.end())!=C.Pages.end())
				return Fail(Error,"Geometry feedback lacks a root or contains duplicate pages");
		}
		if (!P.Inspect) return true;
		Result.Samples.resize(Header[6]);
		if (!Copy(Result.Arguments,P.ArgsOffset) || !Copy(Result.Samples,4ull*SampleBase) ||
			Result.Arguments!=std::array<U32,3>{(Header[6]+63)/64,1,1} || !Header[6])
			return Fail(Error,"Indirect geometry dispatch or witness mismatch");
		for (const auto& E : Layout.Entries)
		{
			const auto& D = *E.Desc;
			auto& C = Result.Cuts.emplace_back();
			C.PageReady.resize(D.Pages.size());
			C.Expanded.resize(D.Groups.size());
			C.StreamingLeaf.resize(D.Clusters.size());
			C.Addresses.resize(D.Nodes.size()*4);
			C.Mappings.resize(D.Pages.size());
			if (!Copy(C.PageReady,P.StateOffset+4ull*E.Ready) ||
				!Copy(C.Expanded,P.StateOffset+4ull*E.Expanded) ||
				!Copy(C.StreamingLeaf,P.StateOffset+4ull*E.Leaf) ||
				!Copy(C.Addresses,P.StateOffset+4ull*E.Addresses) ||
				!Copy(C.Mappings,P.TableOffset+4ull*E.Info.MappingsOffset))
				return Fail(Error,"Geometry cut read failed");
		}
		return true;
	}

public:
	bool Consume(const FGeometryFrame& Frame,FGeometryResult& Out,std::string& Error) override
	{
		Error.clear();
		if (!Ready(Frame)) return Fail(Error,"Geometry feedback pending or stale");
		const auto& P = Pending[Frame.Readback.Index];
		FGeometryResult Result;
		const bool Valid = Decode(P,Result,Error);
		if (!Readback.Retire(Frame.Readback) || !Upload.Retire(Frame.Upload) ||
			(Frame.Snapshot==1 && (!Bootstrap.Retire(P.Bootstrap) || !Bootstrap.Close())))
			return Fail(Error,"Geometry staging retirement failed");
		if (!Valid)
		{
			Result.Valid = 0;
			Result.Closures.clear();
			Result.Samples.clear();
			Result.Cuts.clear();
		}
		Out = std::move(Result);
		return Valid;
	}
};
} // namespace

std::unique_ptr<IGeometryResidency> MakeGeometryResidency()
{
	return std::make_unique<FResidency>();
}
} // namespace Maho::GeometryGpu
