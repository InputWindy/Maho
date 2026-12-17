/// GPAG stream-out. UE 5.6 NaniteStreamOut.cpp:449-504 and
/// docs/ue_distill/GeometryGpuFetch.md. No source mesh or CPU decoder.
#include <Core/Module/Module.h>
#include "GeometryResidency.h"
#include <GeometryGpu/IGeometryGpu.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <format>

namespace Maho::GeometryGpu
{
namespace
{
#include "GeometryDirectory.generated.h"
#include "GeometryTable.generated.h"
#include "GeometryPool.generated.h"
#include "GeometryStream.generated.h"
#include "GeometryArgs.generated.h"
#include "GeometryScan.generated.h"

static_assert(KGeometryScanBlockBytes == sizeof(FScan));
static_assert(KGeometryScanOffset_Resource == offsetof(FScan, Resource));
static_assert(KGeometryScanOffset_GenerationLo == offsetof(FScan, Generation));
static_assert(KGeometryScanOffset_GenerationHi == offsetof(FScan, Generation) + offsetof(FGeneration, Hi));
static_assert(KGeometryScanOffset_SnapshotLo == offsetof(FScan, Snapshot));
static_assert(KGeometryScanOffset_SnapshotHi == offsetof(FScan, Snapshot) + offsetof(FGeneration, Hi));
static_assert(KGeometryScanOffset_FirstPage == offsetof(FScan, FirstPage));
static_assert(KGeometryScanOffset_PageCount == offsetof(FScan, PageCount));
static_assert(KGeometryScanOffset_Capacity == offsetof(FScan, Capacity));

constexpr U32 KStream = KGeometryStreamBinding - KStorageBufferBindingBase;
constexpr U32 KDirectory = KGeometryDirectoryBinding - KStorageBufferBindingBase;
constexpr U32 KTable = KGeometryTableBinding - KStorageBufferBindingBase;
constexpr U32 KPool = KGeometryPoolBinding - KStorageBufferBindingBase;
constexpr U32 KArgs = KGeometryArgsBinding - KStorageBufferBindingBase;
static_assert(KStream == 0 && KDirectory == KStream+1 && KTable == KDirectory+1 &&
	KPool == KTable+1 && KArgs == KStream+1 && KPool < KMaxStorageBufferBindings);

using EUsage = ERHIBufferUsage;
using EMemory = ERHIMemoryUsage;
using EState = ERHIBufferState;

struct FComputePasses
{
	FRHIComputePipelineHandle Scan, Args, Decode;

	bool Acquire(IRenderService& Render, IShaderProgramLibrary& Library, FReadback& Out, std::string& Error)
	{
		const auto Get = [&](FRHIComputePipelineHandle& Handle, std::string_view Name, U32 Count, U32 Index)
		{
			FProgramKey Key;
			std::vector<U32> Code;
			if (!Library.AcquireProgramForDevice(FProgramId::FromName(Name), EShaderStageType::Compute,
				{}, Code, &Key, &Error) || Code.empty() || !Key.IsValid())
			{
				Error = std::format("Could not acquire {}: {}", Name, Error);
				return false;
			}
			Out.ProgramKeys[Index] = Key.ToHexString();
			FRHIComputePipelineDesc Desc;
			Desc.ComputeSpirv = Code;
			Desc.PushConstantBytes = KGeometryScanBlockBytes;
			Desc.StorageBufferBindingCount = Count;
			Desc.DebugName = Name;
			Handle = Render.GetOrCreateComputePipeline(Desc);
			if (!Handle.IsValid()) Error = std::format("Could not create {} pipeline", Name);
			return Handle.IsValid();
		};
		return Get(Scan,"Geometry.Scan",KPool+1,0) && Get(Args,"Geometry.Args",KArgs+1,1)
			&& Get(Decode,"Geometry.Decode",KPool+1,2);
	}
};

// The GPU stream and indirect arguments have different layouts and access
// scopes. No binding aliases the indirect command in the consuming pass.
struct FBatch
{
	IRHI& Rhi;
	FRHIBufferHandle Directory, Table, Pool, Stream, Args, Upload, Copy;
	std::size_t InputBytes{}, StreamBytes{};
	static constexpr std::size_t KArgsBytes = 3*sizeof(U32);

	explicit FBatch(IRHI& Device) : Rhi(Device) {}
	FBatch(const FBatch&) = delete;
	FBatch& operator=(const FBatch&) = delete;
	~FBatch()
	{
		for (auto H : { Directory, Table, Pool, Stream, Args, Upload, Copy })
			if (H.IsValid()) Rhi.DestroyBuffer(H);
	}

	bool Allocate(const FWindow& W)
	{
		const auto Storage = EUsage::TransferDst | EUsage::Storage | EUsage::TransferSrc;
		const auto Device = [&](std::size_t Bytes, std::string_view Name, EUsage Usage)
		{
			return Rhi.CreateBuffer({ Bytes, Usage, EMemory::GpuOnly, Name });
		};
		InputBytes = W.Directory.size() + W.Table.size() + W.Pool.size();
		StreamBytes = sizeof(U32) * (KHeaderWords + W.Scan.Capacity * KRecordWords);
		Directory = Device(W.Directory.size(), "Geometry.Directory", Storage);
		Table = Device(W.Table.size(), "Geometry.Table", Storage);
		Pool = Device(W.Pool.size(), "Geometry.Pool", Storage);
		Stream = Device(StreamBytes, "Geometry.Stream", Storage);
		Args = Device(KArgsBytes, "Geometry.Args", Storage | EUsage::Indirect);
		Upload = Rhi.CreateBuffer({ InputBytes, EUsage::TransferSrc, EMemory::CpuToGpu, "Geometry.Upload" });
		Copy = Rhi.CreateBuffer({ InputBytes+KArgsBytes+StreamBytes, EUsage::TransferDst, EMemory::GpuToCpu,
			"Geometry.Readback" });
		return Directory.IsValid() && Table.IsValid() && Pool.IsValid() && Stream.IsValid() &&
			Args.IsValid() && Upload.IsValid() && Copy.IsValid() &&
			Rhi.UploadBuffer(Upload,W.Directory) &&
			Rhi.UploadBuffer(Upload,W.Table,W.Directory.size()) &&
			Rhi.UploadBuffer(Upload,W.Pool,W.Directory.size()+W.Table.size());
	}

	void Record(IRHICommandList& L, const FWindow& W, const FComputePasses& Passes) const
	{
		const auto Load = [&](FRHIBufferHandle Target, std::size_t Size, std::size_t Offset)
		{
			L.CopyBuffer(Upload, Target, Size, Offset);
			L.BufferBarrier(Target, EState::TransferDst, EState::ShaderRead);
		};
		Load(Directory, W.Directory.size(), 0);
		Load(Table, W.Table.size(), W.Directory.size());
		Load(Pool, W.Pool.size(), W.Directory.size()+W.Table.size());
		L.FillBuffer(Stream, 0, StreamBytes, 0);
		L.FillBuffer(Args, 0, KArgsBytes, 0);
		L.BufferBarrier(Stream, EState::TransferDst, EState::StorageReadWrite);
		L.BufferBarrier(Args, EState::TransferDst, EState::StorageReadWrite);

		const auto Bind = [&](FRHIComputePipelineHandle Pass)
		{
			L.BindComputePipeline(Pass);
			L.PushComputeConstants(Pass, 0, KGeometryScanBlockBytes, &W.Scan);
			L.BindStorageBuffer(KStream, Stream);
			if (Pass == Passes.Args) L.BindStorageBuffer(KArgs, Args);
			else
			{
				L.BindStorageBuffer(KDirectory, Directory);
				L.BindStorageBuffer(KTable, Table);
				L.BindStorageBuffer(KPool, Pool);
			}
		};
		Bind(Passes.Scan);
		L.Dispatch(std::max(1u,W.Scan.PageCount));
		L.BufferBarrier(Stream, EState::StorageReadWrite, EState::StorageReadWrite);
		Bind(Passes.Args);
		L.Dispatch(1);
		L.BufferBarrier(Stream, EState::StorageReadWrite, EState::StorageReadWrite);
		L.BufferBarrier(Args, EState::StorageReadWrite, EState::IndirectRead);
		Bind(Passes.Decode);
		L.DispatchIndirect(Args);

		// Synchronize with the last writer, even when another pass also read
		// these bytes. The copy and shader are both readers of the inputs.
		const auto Save = [&](FRHIBufferHandle Source, EState Writer, std::size_t Size, std::size_t Offset)
		{
			L.BufferBarrier(Source, Writer, EState::TransferSrc);
			L.CopyBuffer(Source, Copy, Size, 0, Offset);
		};
		Save(Directory,EState::TransferDst,W.Directory.size(),0);
		Save(Table,EState::TransferDst,W.Table.size(),W.Directory.size());
		Save(Pool,EState::TransferDst,W.Pool.size(),W.Directory.size()+W.Table.size());
		Save(Args,EState::StorageReadWrite,KArgsBytes,InputBytes);
		Save(Stream,EState::StorageReadWrite,StreamBytes,InputBytes+KArgsBytes);
	}

	bool Collect(const FWindow& W, FReadback& Out, std::string& Error) const
	{
		Out.UploadedBytes = InputBytes;
		Out.CopiedBytes = InputBytes + KArgsBytes + StreamBytes;
		Out.Stream.resize(StreamBytes / sizeof(U32));
		std::vector<std::byte> Input;
		std::size_t Offset = 0;
		for (auto Expected : { W.Directory, W.Table, W.Pool })
		{
			Input.resize(Expected.size());
			if (!Rhi.ReadbackBuffer(Copy,Input,Offset) || !std::ranges::equal(Input,Expected))
			{
				Error = std::format("GPU input readback mismatch at range {}", Offset);
				return false;
			}
			Offset += Expected.size();
		}
		if (!Rhi.ReadbackBuffer(Copy,std::as_writable_bytes(std::span(Out.Arguments)),InputBytes)
			|| !Rhi.ReadbackBuffer(Copy,std::as_writable_bytes(std::span(Out.Stream)),InputBytes+KArgsBytes))
		{
			Error = "GPU result readback failed";
			return false;
		}
		const auto& S = Out.Stream;
		if (S[4])
			Error = std::format("GPU fault code={} task={} page={} cluster={} column={} faults={}",
				S[5],S[6],S[7],S[8],S[9],S[4]);
		else if (S[2]) Error = std::format("GPU stream capacity {} exceeded by {}",W.Scan.Capacity,S[2]);
		else if (S[0] != S[1] || S[3] != S[1] || S[1] > W.Scan.Capacity ||
			Out.Arguments != std::array<U32,3>{ S[1],1,1 } || (W.Scan.PageCount != 0) != (S[1] != 0))
			Error = "GPU dispatch/stream count mismatch";
		else return true;
		return false;
	}
};
} // namespace

class FGeometryGpuModule final : public IModule, public IGeometryGpu
{
public:
	bool Startup(FModuleContext& Context) override
	{
		return Context.Services.Register<IGeometryGpu>(this);
	}

	void Shutdown(FModuleContext& Context) override
	{
		Context.Services.Unregister<IGeometryGpu>(this);
	}

	std::unique_ptr<IGeometryResidency> CreateResidency() override { return MakeGeometryResidency(); }

	bool Inspect(const FWindow& W, FReadback& Out, std::string& Error) override
	{
		Out = {};
		Error.clear();
		auto* Rhi = GetRHI();
		auto* Render = GetRenderService();
		auto* Shaders = GetShaderProgramLibrary();
		const auto Fail = [&](const char* Message) { Error = Message; return false; };
		if (!Rhi || !Rhi->IsInitialized() || !Rhi->IsHeadless() || !Render || !Shaders || !Shaders->IsLibraryLoaded())
			return Fail("Geometry inspection requires an initialized offscreen renderer and shader library");
		for (auto Bytes : { W.Directory, W.Table, W.Pool })
			if (Bytes.empty() || Bytes.size() > KStorageLimit || Bytes.size()%sizeof(U32))
				return Fail("Geometry inspection SSBO size is invalid");
		if (W.Pool.size()%KPageBytes || W.Scan.PageCount > W.Pool.size()/KPageBytes ||
			W.Scan.FirstPage > UINT32_MAX - W.Scan.PageCount || W.Scan.Capacity > KMaxRecords)
			return Fail("Geometry inspection window exceeds pool or dispatch limits");

		FComputePasses Passes;
		if (!Passes.Acquire(*Render,*Shaders,Out,Error)) return false;
		if (!Rhi->BeginFrameSlot(0)) return Fail("Geometry inspection slot admission failed");
		FBatch Batch(*Rhi);
		if (!Batch.Allocate(W)) return Fail("Geometry inspection allocation or staging failed");
		auto* List = Rhi->AcquireCommandList(0,0);
		if (!List) return Fail("Geometry inspection command list unavailable");
		List->Begin();
		Batch.Record(*List,W,Passes);
		List->End();
		const auto Handle = List->GetHandle();
		FRHIFrameReceipt Receipt{};
		if (!List->IsRecordingValid() || !Handle.IsValid() ||
			!Rhi->SubmitFrameAndPresent(0,std::span(&Handle,1),{},&Receipt) || !Receipt.Epoch)
			return Fail("Geometry inspection submission failed");
		Out.Submitted = Receipt.Epoch;
		// Diagnostic only. Wait for the actual submission's slot fence.
		if (Receipt.Slot != 0 || !Rhi->BeginFrameSlot(Receipt.Slot) ||
			Receipt.DeviceGeneration != Rhi->GetDeviceGeneration())
			return Fail("Geometry inspection fence or device lifetime failed");
		Out.Completed = Rhi->GetCompletedFrameEpoch();
		if (Out.Completed < Out.Submitted)
			return Fail("Geometry inspection submission did not complete");
		return Batch.Collect(W,Out,Error);
	}
};

} // namespace Maho::GeometryGpu

static constexpr const char* KGeometryGpuDependencies[] = { "Render", "RHI", "ShaderProgram", nullptr };
MAHO_IMPLEMENT_MODULE(::Maho::GeometryGpu::FGeometryGpuModule, "GeometryGpu", KGeometryGpuDependencies)
