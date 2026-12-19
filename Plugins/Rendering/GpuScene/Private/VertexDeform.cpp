/// GPU skinning + foliage wind WPO deformation store.
/// One compute pass evaluates the current and previous pose of every mesh
/// vertex from the rest pose and publishes a double-buffered vertex store.
/// See docs/ue_distill/RenderGpuSkinningWpo_UE56_DISTILL.md and
/// GpuScene/IVertexDeform.h for the public layout contract.
#include "VertexDeformPublication.h"
#include "ScenePublication.h"

#include <GpuScene/IVertexDeform.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <format>
#include <span>
#include <utility>
#include <vector>

namespace Maho::GpuScene
{
namespace
{
using namespace Detail;
using namespace PageStreaming;
using EState = ERHIBufferState;
using EUsage = ERHIBufferUsage;

#include "VertexDeformSource.generated.h"
#include "VertexDeformInstances.generated.h"
#include "VertexDeformBones.generated.h"
#include "VertexDeformOutput.generated.h"
#include "VertexDeformWork.generated.h"

struct FVertexDeformWork
{
	U32 ActiveInstances{}, TotalVertices{}, SlotCapacity{}, Reserved{};
};

static_assert(KVertexDeformSourceBinding == KStorageBufferBindingBase &&
	KVertexDeformInstancesBinding == KStorageBufferBindingBase + 1 &&
	KVertexDeformBonesBinding == KStorageBufferBindingBase + 2 &&
	KVertexDeformOutputBinding == KStorageBufferBindingBase + 3 &&
	KMaxStorageBufferBindings >= 4,
	"the deformation kernel binds source, instances, bones and output at 12..15");
static_assert(KVertexDeformWorkBlockBytes == sizeof(FVertexDeformWork) &&
	KVertexDeformWorkOffset_ActiveInstances == offsetof(FVertexDeformWork, ActiveInstances) &&
	KVertexDeformWorkOffset_TotalVertices == offsetof(FVertexDeformWork, TotalVertices) &&
	KVertexDeformWorkOffset_SlotCapacity == offsetof(FVertexDeformWork, SlotCapacity) &&
	KVertexDeformWorkOffset_Reserved == offsetof(FVertexDeformWork, Reserved),
	"the CPU push block must match the generated std430 layout byte for byte");

/// The readback lane is only allocated when inspection is requested. The
/// largest data store this service can ever publish must fit the lane.
[[nodiscard]] U64 DeformDataBytes(U32 SlotCapacity, U32 MaxInstances, U32 MaxVertices)
{
	const U64 Words = U64(KVertexDeformHeaderWords) + SlotCapacity +
		U64(MaxInstances) * KVertexDeformInstanceWords +
		U64(MaxVertices) * KVertexDeformVertexWords;
	return Words * 4u;
}

[[nodiscard]] bool FiniteMatrix(const std::array<float, 12>& Rows)
{
	for (const float Value : Rows)
	{
		if (!std::isfinite(Value)) return false;
	}
	return true;
}

void AppendFloat(std::vector<U32>& Words, float Value)
{
	Words.push_back(std::bit_cast<U32>(Value));
}

void AppendVector3(std::vector<U32>& Words, const FVec3& Value)
{
	AppendFloat(Words, Value.X);
	AppendFloat(Words, Value.Y);
	AppendFloat(Words, Value.Z);
}

void AppendVector4(std::vector<U32>& Words, const FVec4& Value)
{
	AppendFloat(Words, Value.X);
	AppendFloat(Words, Value.Y);
	AppendFloat(Words, Value.Z);
	AppendFloat(Words, Value.W);
}

void AppendWind(std::vector<U32>& Words, const FFoliageWindParams& Wind)
{
	AppendVector3(Words, Wind.Direction);
	AppendFloat(Words, Wind.Strength);
	AppendFloat(Words, Wind.Time);
	AppendFloat(Words, Wind.GustStrength);
	AppendFloat(Words, Wind.Frequency);
	AppendFloat(Words, Wind.Turbulence);
	AppendFloat(Words, Wind.HeightScale);
	AppendFloat(Words, Wind.BendExponent);
	AppendFloat(Words, Wind.MaxWpoExtent);
	AppendFloat(Words, Wind.NormalPerturbScale);
}

class FVertexDeform final : public IVertexDeform
{
	IRHI* Rhi{};
	U64 Device{};
	U32 SlotCapacity{}, MaxInstances{}, MaxVertices{}, MaxInspectVertices{};
	FRHIComputePipelineHandle Pipeline;
	FPageTransferRing Readback;
	IRDGBuilder* ActiveGraph{};
	bool Recording{};
	std::vector<FDeformSourceVertex> SourceVertices;
	std::vector<U64> LastRevision;
	std::vector<std::uint8_t> RevisionSeen;
	std::vector<U32> SlotStamp;
	U32 StampSerial{};
	U64 MaxReadbackBytes{};

	[[nodiscard]] bool Current() const
	{
		return Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration() == Device;
	}

public:
	bool Initialize(U32 InSlotCapacity, U32 InMaxInstances, U32 InMaxVertices,
		U32 InMaxInspectVertices, std::string& Error) override
	{
		Error.clear();
		if (Rhi) return Fail(Error, "Vertex deform service already open");
		if (!InSlotCapacity || !InMaxInstances || !InMaxVertices || InMaxInstances > KMaxWords / KVertexDeformInstanceWords ||
			InMaxVertices > KMaxWords / KVertexDeformVertexWords || InSlotCapacity > KMaxWords)
			return Fail(Error, "Invalid vertex deform slot, instance or vertex budget");
		if (InMaxInspectVertices && InMaxInspectVertices > InMaxVertices)
			return Fail(Error, "Vertex deform inspection budget exceeds the vertex budget");
		const U64 StoreBytes = DeformDataBytes(InSlotCapacity, InMaxInstances, InMaxVertices);
		const U64 ReadbackBytes = InMaxInspectVertices
			? DeformDataBytes(InSlotCapacity, InMaxInstances, InMaxInspectVertices) : 0u;
		if (StoreBytes > U64(KMaxWords) * 4u || ReadbackBytes > U64(KMaxWords) * 4u)
			return Fail(Error, "Vertex deform store exceeds the 128 MiB storage-buffer limit");

		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized() ? Hardware->GetDeviceGeneration() : 0;
		if (!Generation || !Hardware->GetFramesInFlight() || Hardware->GetFramesInFlight() >= UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error, "Vertex deform requires device, renderer and shader library");
		FProgramKey Key;
		FWords Spirv;
		if (!Library->AcquireProgramForDevice(FProgramId::FromName("GpuScene.VertexDeform.SkinWpo"),
				EShaderStageType::Compute, {}, Spirv, &Key, &Error) || Spirv.empty() || !Key.IsValid())
			return Fail(Error, std::format("Could not acquire GpuScene.VertexDeform.SkinWpo: {}", Error));
		FRHIComputePipelineDesc Desc;
		Desc.ComputeSpirv = Spirv;
		Desc.PushConstantBytes = KVertexDeformWorkBlockBytes;
		Desc.UniformBindingCount = 0;
		Desc.SampledTextureBindingCount = 0;
		Desc.StorageBufferBindingCount = 4;
		Desc.StorageImageBindingCount = 0;
		Desc.DebugName = "GpuScene.VertexDeform.SkinWpo";
		Pipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!Pipeline.IsValid()) return Fail(Error, "Could not create GpuScene.VertexDeform.SkinWpo pipeline");
		if (InMaxInspectVertices)
		{
			const auto Frames = Lo(Hardware->GetFramesInFlight());
			if (!Readback.Initialize(*Hardware, ETransfer::Readback, {Frames, 1u, ReadbackBytes}))
			{
				Pipeline = {};
				Desc = {};
				return Fail(Error, "Vertex deform readback allocation failed");
			}
		}
		Rhi = Hardware;
		Device = Generation;
		SlotCapacity = InSlotCapacity;
		MaxInstances = InMaxInstances;
		MaxVertices = InMaxVertices;
		MaxInspectVertices = InMaxInspectVertices;
		MaxReadbackBytes = ReadbackBytes;
		LastRevision.assign(SlotCapacity, 0);
		RevisionSeen.assign(SlotCapacity, 0);
		SlotStamp.assign(SlotCapacity, 0);
		StampSerial = 0;
		SourceVertices.clear();
		return true;
	}

	bool Close() override
	{
		if (Recording || !Readback.Close()) return false;
		Pipeline = {};
		SourceVertices.clear();
		LastRevision.clear();
		RevisionSeen.clear();
		SlotStamp.clear();
		SlotCapacity = MaxInstances = MaxVertices = MaxInspectVertices = 0;
		MaxReadbackBytes = 0;
		Device = 0;
		ActiveGraph = nullptr;
		Rhi = nullptr;
		return true;
	}

	bool SetSourceVertices(std::span<const FDeformSourceVertex> Vertices, std::string& Error) override
	{
		Error.clear();
		if (!Current()) return Fail(Error, "Vertex deform service is not initialized");
		if (Vertices.size() > KMaxWords / KVertexDeformSourceWords)
			return Fail(Error, "Source vertex count exceeds the storage-buffer limit");
		SourceVertices.assign(Vertices.begin(), Vertices.end());
		return true;
	}

	bool Record(IRDGBuilder& Graph, const FSceneFrame& Scene, const GeometryGpu::FGeometryFrame& Geometry,
		const FVertexDeformBatch& Batch, bool Inspect, FVertexDeformFrame& Out, std::string& Error) override
	{
		Out = {};
		Error.clear();
		FTransferTicket Ticket;
		const auto Reject = [&](const char* Reason)
		{
			Graph.FailFrame();
			if (Ticket.Generation) (void)Readback.Cancel(Ticket);
			return Fail(Error, Reason);
		};
		if (!Current() || Recording || ActiveGraph || (Inspect && !MaxInspectVertices))
			return Reject("Invalid vertex deform device, recording state or inspection budget");
		if (!Scene.Recording || Scene.Recording->Graph != &Graph || Scene.Recording->Table != Scene.Table ||
			Scene.Recording->Snapshot != Scene.Snapshot || !Scene.Table.IsValid())
			return Reject("Vertex deform requires this graph's scene publication");
		if (!Geometry.Snapshot || !Geometry.Directory.IsValid() || !Geometry.Table.IsValid() ||
			!Geometry.Pool.IsValid())
			return Reject("Vertex deform requires a published geometry frame");

		// The caller may rely on the persisted rest pose from SetSourceVertices
		// (or the previous non-empty submission).
		const std::span<const FDeformSourceVertex> Provided = Batch.SourceVertices;
		const std::span<const FDeformSourceVertex> SourceSpan = Provided.empty()
			? std::span<const FDeformSourceVertex>(SourceVertices) : Provided;

		if (++StampSerial == 0)
		{
			std::fill(SlotStamp.begin(), SlotStamp.end(), 0u);
			StampSerial = 1;
		}
		struct FActive
		{
			const FVertexDeformInstance* Instance;
			U32 OutOffset;
			U32 CurrBoneOffset;
			U32 PrevBoneOffset;
			bool ResetHistory;
		};
		std::vector<FActive> Active;
		Active.reserve(Batch.Instances.size());
		U32 TotalVertices = 0;
		const U32 CurrBoneTotal = static_cast<U32>(Batch.CurrBones.size());
		const bool SeparatePrev = !Batch.PrevBones.empty();
		const U32 PrevBoneTotal = SeparatePrev ? static_cast<U32>(Batch.PrevBones.size()) : CurrBoneTotal;
		if (U64(Batch.CurrBones.size()) + U64(Batch.PrevBones.size()) >
			KMaxWords / KVertexDeformBoneWords)
			return Reject("Vertex deform bone palette exceeds the storage-buffer limit");
		for (const auto& Instance : Batch.Instances)
		{
			const U32 Type = static_cast<U32>(Instance.DeformType);
			if (Type == static_cast<U32>(EVertexDeformType::None)) continue;
			if (Type > static_cast<U32>(EVertexDeformType::SkinningAndWpo))
				return Reject("Vertex deform instance has an unknown deform type");
			if (Instance.SceneSlot >= SlotCapacity)
				return Reject("Vertex deform instance slot exceeds the service capacity");
			if (Instance.VertexCount == 0u) continue;
			if (SlotStamp[Instance.SceneSlot] == StampSerial)
				return Reject("Vertex deform instance slot appears more than once");
			SlotStamp[Instance.SceneSlot] = StampSerial;
			if (Instance.VertexCount > MaxVertices - TotalVertices)
				return Reject("Vertex deform vertex budget exceeded");
			if (Instance.BoneCount > KVertexDeformMaxBones)
				return Reject("Vertex deform bone influence palette exceeds the per-instance limit");
			const bool Skin = Type == static_cast<U32>(EVertexDeformType::Skinning) ||
				Type == static_cast<U32>(EVertexDeformType::SkinningAndWpo);
			U32 CurrBoneOffset = 0;
			U32 PrevBoneOffset = 0;
			if (Skin && Instance.BoneCount)
			{
				if (Instance.CurrBoneOffset > CurrBoneTotal ||
					Instance.BoneCount > CurrBoneTotal - Instance.CurrBoneOffset)
					return Reject("Vertex deform current bone range is out of bounds");
				CurrBoneOffset = Instance.CurrBoneOffset;
				if (SeparatePrev)
				{
					if (Instance.PrevBoneOffset > PrevBoneTotal ||
						Instance.BoneCount > PrevBoneTotal - Instance.PrevBoneOffset)
						return Reject("Vertex deform previous bone range is out of bounds");
					PrevBoneOffset = CurrBoneTotal + Instance.PrevBoneOffset;
				}
				else
				{
					PrevBoneOffset = CurrBoneOffset;
				}
			}
			const U64 Last = LastRevision[Instance.SceneSlot];
			bool Reset = Instance.bFirstFrame || Instance.bPaused || RevisionSeen[Instance.SceneSlot] == 0u;
			if (!Reset && (Instance.PoseRevision < Last || Instance.PoseRevision - Last > 1u)) Reset = true;
			Active.push_back({&Instance, TotalVertices, CurrBoneOffset, PrevBoneOffset, Reset});
			TotalVertices += Instance.VertexCount;
		}
		if (Inspect && TotalVertices > MaxInspectVertices)
			return Reject("Vertex deform inspection vertex budget exceeded");
		if (!Active.empty())
		{
			if (SourceSpan.empty()) return Reject("Vertex deform has active instances but no source vertices");
			for (const auto& Item : Active)
			{
				const U64 Offset = Item.Instance->VertexOffset;
				const U64 Count = Item.Instance->VertexCount;
				if (Offset > SourceSpan.size() || Count > SourceSpan.size() - Offset)
					return Reject("Vertex deform source vertex range is out of bounds");
			}
		}

		// Persist a newly supplied rest pose only after every range is proven.
		if (!Provided.empty())
		{
			SourceVertices.assign(Provided.begin(), Provided.end());
		}
		const std::span<const FDeformSourceVertex> SourceValid = Provided.empty()
			? std::span<const FDeformSourceVertex>(SourceVertices) : Provided;

		// Pack the source vertex stream (24 words per vertex, one zero word when
		// empty so the binding is always alive).
		auto SourceWords = std::make_shared<std::vector<U32>>();
		SourceWords->reserve((std::max)(std::size_t(1), SourceValid.size()) * KVertexDeformSourceWords);
		for (const auto& Vertex : SourceValid)
		{
			AppendVector3(*SourceWords, Vertex.Position);
			AppendVector3(*SourceWords, Vertex.Normal);
			AppendVector4(*SourceWords, Vertex.Tangent);
			for (const U32 Index : Vertex.BoneIndices) SourceWords->push_back(Index);
			for (const float Weight : Vertex.BoneWeights) AppendFloat(*SourceWords, Weight);
			AppendFloat(*SourceWords, Vertex.WindWeight);
			AppendFloat(*SourceWords, Vertex.WindPhase);
			AppendVector3(*SourceWords, Vertex.WindAnchor);
			SourceWords->push_back(0u);
		}
		if (SourceWords->empty()) SourceWords->push_back(0u);
		if (SourceWords->size() > KMaxWords)
			return Reject("Vertex deform source stream exceeds the storage-buffer limit");

		// Pack the instance stream (48 words per active instance).
		auto InstanceWords = std::make_shared<std::vector<U32>>();
		InstanceWords->reserve((std::max)(std::size_t(1), Active.size()) * KVertexDeformInputInstanceWords);
		std::vector<FVertexDeformInvalidation> Invalidations;
		Invalidations.reserve(Active.size());
		for (const auto& Item : Active)
		{
			const auto& I = *Item.Instance;
			InstanceWords->push_back(I.SceneSlot);
			InstanceWords->push_back(static_cast<U32>(I.DeformType));
			InstanceWords->push_back(I.VertexOffset);
			InstanceWords->push_back(I.VertexCount);
			InstanceWords->push_back(Item.OutOffset);
			InstanceWords->push_back(Item.CurrBoneOffset);
			InstanceWords->push_back(Item.PrevBoneOffset);
			InstanceWords->push_back(I.BoneCount);
			InstanceWords->push_back(1u | (Item.ResetHistory ? 2u : 0u));
			AppendVector3(*InstanceWords, I.InstanceOrigin);
			AppendFloat(*InstanceWords, (std::isfinite(I.BoundsPad) && I.BoundsPad > 0.0f) ? I.BoundsPad : 0.0f);
			AppendWind(*InstanceWords, I.CurrWind);
			AppendWind(*InstanceWords, I.PrevWind);
			while (InstanceWords->size() % KVertexDeformInputInstanceWords != 0)
				InstanceWords->push_back(0u);
			if (I.bCastShadow)
			{
				if (I.Geometry == KInvalid)
					return Reject("Vertex deform shadow caster has no geometry identity");
				if (!FiniteMatrix(I.WorldRow))
					return Reject("Vertex deform shadow caster has a non-finite world transform");
				FVertexDeformInvalidation Invalidation;
				Invalidation.Geometry = I.Geometry;
				Invalidation.Flags = 2u; // dynamic-only: never dirties the static slice
				Invalidation.BoundsPad = (std::isfinite(I.BoundsPad) && I.BoundsPad > 0.0f) ? I.BoundsPad : 0.0f;
				Invalidation.Row = I.WorldRow;
				Invalidations.push_back(Invalidation);
			}
		}
		if (InstanceWords->empty()) InstanceWords->push_back(0u);

		// Pack the bone palette: current matrices first, then previous matrices
		// when they are a distinct palette.
		auto BoneWords = std::make_shared<std::vector<U32>>();
		BoneWords->reserve((Batch.CurrBones.size() + Batch.PrevBones.size()) * KVertexDeformBoneWords);
		for (const auto& Bone : Batch.CurrBones)
		{
			for (const float Value : Bone.Rows) AppendFloat(*BoneWords, Value);
		}
		if (SeparatePrev)
		{
			for (const auto& Bone : Batch.PrevBones)
			{
				for (const float Value : Bone.Rows) AppendFloat(*BoneWords, Value);
			}
		}
		if (BoneWords->empty()) BoneWords->push_back(0u);
		if (InstanceWords->size() > KMaxWords || BoneWords->size() > KMaxWords)
			return Reject("Vertex deform instance or bone stream exceeds the storage-buffer limit");

		const U32 ActiveCount = static_cast<U32>(Active.size());
		const U64 DataWords = U64(KVertexDeformHeaderWords) + SlotCapacity +
			U64(ActiveCount) * KVertexDeformInstanceWords +
			U64(TotalVertices) * KVertexDeformVertexWords;
		if (DataWords > KMaxWords) return Reject("Vertex deform store exceeds the storage-buffer limit");
		const U64 DataBytes = DataWords * 4u;
		const U64 SourceBytes = SourceWords->size() * 4u;
		const U64 InstanceBytes = InstanceWords->size() * 4u;
		const U64 BoneBytes = BoneWords->size() * 4u;

		const auto Memory = ERHIMemoryUsage::GpuOnly;
		const auto SourceBuffer = Graph.CreateTransientBuffer({SourceBytes, EUsage::Storage,
			ERHIMemoryUsage::CpuToGpu, "VertexDeform.Source"});
		const auto Instances = Graph.CreateTransientBuffer({InstanceBytes, EUsage::Storage,
			ERHIMemoryUsage::CpuToGpu, "VertexDeform.Instances"});
		const auto Bones = Graph.CreateTransientBuffer({BoneBytes, EUsage::Storage,
			ERHIMemoryUsage::CpuToGpu, "VertexDeform.Bones"});
		const auto Data = Graph.CreateTransientBuffer({DataBytes,
			EUsage::Storage | EUsage::TransferSrc | EUsage::TransferDst, Memory, "VertexDeform.Data"});
		if (!SourceBuffer.IsValid() || !Instances.IsValid() || !Bones.IsValid() || !Data.IsValid())
			return Reject("Vertex deform transient buffer budget exhausted");

		const U64 PrefixBytes = 4ull * (KVertexDeformHeaderWords + SlotCapacity +
			U64(ActiveCount) * KVertexDeformInstanceWords);
		if (!Graph.AddPass("VertexDeform.Reset", [Data, PrefixBytes](IRDGPassBuilder& B) -> FRDGExecuteFn
			{
				B.WriteBuffer(Data, EState::TransferDst);
				return [Data, PrefixBytes](const FRDGPassContext& C)
				{
					C.CommandList.FillBuffer(C.GetRHIBuffer(Data), 0, PrefixBytes, 0);
				};
			}).IsValid())
			return Reject("Vertex deform reset pass recording failed");

		FVertexDeformWork Work{ActiveCount, TotalVertices, SlotCapacity, 0u};
		const U32 Groups = (std::max)(1u, ActiveCount);
		IRHI* const DevicePtr = Rhi;
		const FRHIComputePipelineHandle PipelineValue = Pipeline;
		if (!Graph.AddPass("VertexDeform.SkinWpo", [=](IRDGPassBuilder& B) -> FRDGExecuteFn
			{
				B.ReadBuffer(SourceBuffer, EState::ShaderRead);
				B.ReadBuffer(Instances, EState::ShaderRead);
				B.ReadBuffer(Bones, EState::ShaderRead);
				B.WriteBuffer(Data);
				return [=](const FRDGPassContext& C)
				{
					auto& L = C.CommandList;
					const auto SourceHandle = C.GetRHIBuffer(SourceBuffer);
					const auto InstanceHandle = C.GetRHIBuffer(Instances);
					const auto BoneHandle = C.GetRHIBuffer(Bones);
					const auto Upload = [&](FRHIBufferHandle Handle, const std::shared_ptr<std::vector<U32>>& Words)
					{
						return DevicePtr->UploadBuffer(Handle,
							std::as_bytes(std::span(Words->data(), Words->size())));
					};
					if (!Upload(SourceHandle, SourceWords) || !Upload(InstanceHandle, InstanceWords) ||
						!Upload(BoneHandle, BoneWords))
					{
						L.FailRecording();
						return;
					}
					L.BindComputePipeline(PipelineValue);
					L.PushComputeConstants(PipelineValue, 0, sizeof(Work), &Work);
					L.BindStorageBuffer(0u, SourceHandle);
					L.BindStorageBuffer(1u, InstanceHandle);
					L.BindStorageBuffer(2u, BoneHandle);
					L.BindStorageBuffer(3u, C.GetRHIBuffer(Data));
					L.Dispatch(Groups, 1u, 1u);
				};
			}).IsValid())
			return Reject("Vertex deform compute pass recording failed");

		U64 ReadbackOffset{};
		if (Inspect)
		{
			if (!Readback.Open(Scene.Recording->FrameSlot, Ticket) ||
				!Readback.Capture(Ticket, Graph, {Data}, DataBytes, ReadbackOffset) ||
				!Readback.Record(Ticket, Graph))
			{
				if (Ticket.Generation) (void)Readback.Cancel(Ticket);
				return Reject("Vertex deform inspection capture failed");
			}
		}

		Out.Data = Data;
		Out.ActiveInstances = ActiveCount;
		Out.TotalVertices = TotalVertices;
		Out.SlotCapacity = SlotCapacity;
		Out.VsmInvalidations = std::move(Invalidations);
		Out.Readback = Ticket;
		Out.ReadbackBytes = Inspect ? DataBytes : 0u;
		Out.Recording = std::make_shared<const Detail::VertexDeform::FRecording>(
			Detail::VertexDeform::FRecording{&Graph, Data, Scene.Snapshot, Geometry.Snapshot,
				SlotCapacity, ActiveCount, TotalVertices});
		Recording = true;
		ActiveGraph = &Graph;

		std::vector<std::pair<U32, U64>> Revisions;
		Revisions.reserve(Active.size());
		for (const auto& Item : Active)
			Revisions.push_back({Item.Instance->SceneSlot, Item.Instance->PoseRevision});
		Graph.OnFrameSubmitted([this, Revisions = std::move(Revisions)](const FRHIFrameReceipt& Receipt)
		{
			Recording = false;
			ActiveGraph = nullptr;
			if (!Receipt.Epoch) return;
			for (const auto& Entry : Revisions)
			{
				LastRevision[Entry.first] = Entry.second;
				RevisionSeen[Entry.first] = 1u;
			}
		});
		return true;
	}

	bool Ready(const FVertexDeformFrame& Frame) const override
	{
		return Current() && Frame.Readback.Generation && Readback.Ready(Frame.Readback);
	}

	bool Consume(const FVertexDeformFrame& Frame, FVertexDeformResult& Out, std::string& Error) override
	{
		Error.clear();
		if (!Ready(Frame)) return Fail(Error, "Vertex deform readback stale or pending");
		FVertexDeformResult Result;
		bool Ok = true;
		std::vector<U32> Words;
		const auto ReadBytes = [&](std::span<std::byte> Bytes, U64 Offset)
		{
			return Readback.Read(Frame.Readback, Bytes, Offset);
		};
		std::array<U32, KVertexDeformHeaderWords> Header{};
		if (!ReadBytes(std::as_writable_bytes(std::span(Header)), 0))
		{
			Ok = false;
		}
		else if (Header[0] != KVertexDeformVersion || Header[1] != SlotCapacity ||
			Header[2] > MaxInstances || Header[3] > MaxInspectVertices ||
			Header[4] != KVertexDeformHeaderWords || Header[5] != KVertexDeformHeaderWords + Header[1])
		{
			Ok = false;
		}
		else
		{
			const U64 TotalWords = U64(KVertexDeformHeaderWords) + Header[1] +
				U64(Header[2]) * KVertexDeformInstanceWords +
				U64(Header[3]) * KVertexDeformVertexWords;
			const U64 VertexOffset = U64(Header[5]) + U64(Header[2]) * KVertexDeformInstanceWords;
			if (TotalWords * 4u > MaxReadbackBytes || Header[6] > UINT32_MAX ||
				U64(Header[6]) != VertexOffset || TotalWords > KMaxWords)
			{
				Ok = false;
			}
			else
			{
				Words.resize(static_cast<std::size_t>(TotalWords));
				std::copy(Header.begin(), Header.end(), Words.begin());
				if (TotalWords > KVertexDeformHeaderWords &&
					!ReadBytes(std::as_writable_bytes(std::span(Words).subspan(KVertexDeformHeaderWords)),
						U64(KVertexDeformHeaderWords) * 4u))
				{
					Ok = false;
				}
				else
				{
					Result.Version = Header[0];
					Result.SlotCapacity = Header[1];
					Result.ActiveInstances = Header[2];
					Result.TotalVertices = Header[3];
					Result.Fault = Header[7];
					Result.Header = Header;
					Result.ReadbackBytes = TotalWords * 4u;
					Result.Instances.reserve(Header[2]);
					for (U32 I = 0; I < Header[2]; ++I)
					{
						const U32* Entry = Words.data() + Header[5] + I * KVertexDeformInstanceWords;
						FVertexDeformInstanceResult Instance;
						Instance.SceneSlot = Entry[0];
						Instance.DeformType = Entry[1];
						Instance.OutVertexOffset = Entry[2];
						Instance.VertexCount = Entry[3];
						Instance.BoundsPad = std::bit_cast<float>(Entry[4]);
						Instance.Flags = Entry[5];
						Result.Instances.push_back(Instance);
					}
					Result.Vertices.reserve(Header[3]);
					for (U32 I = 0; I < Header[3]; ++I)
					{
						const U32* Entry = Words.data() + Header[6] + I * KVertexDeformVertexWords;
						FVertexDeformVertexResult Vertex;
						for (U32 K = 0; K < 3; ++K)
						{
							Vertex.CurrentPosition[K] = std::bit_cast<float>(Entry[K]);
							Vertex.PreviousPosition[K] = std::bit_cast<float>(Entry[4 + K]);
							Vertex.CurrentNormal[K] = std::bit_cast<float>(Entry[8 + K]);
						}
						for (U32 K = 0; K < 4; ++K) Vertex.CurrentTangent[K] = std::bit_cast<float>(Entry[12 + K]);
						Vertex.Flags = Entry[3];
						Result.Vertices.push_back(Vertex);
					}
				}
			}
		}
		if (!Readback.Retire(Frame.Readback)) return Fail(Error, "Vertex deform readback retirement failed");
		if (!Ok)
		{
			Result.Instances.clear();
			Result.Vertices.clear();
		}
		Out = std::move(Result);
		return Ok;
	}
};
} // namespace

std::unique_ptr<IVertexDeform> MakeVertexDeform()
{
	return std::make_unique<FVertexDeform>();
}
} // namespace Maho::GpuScene
