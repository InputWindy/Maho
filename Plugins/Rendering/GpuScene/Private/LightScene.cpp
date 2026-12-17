/// Ordered light publication, persistent storage and completion-gated reuse.
/// UE 5.6 RendererScene.cpp:4774-4865, GPUScene.cpp:742-857.
/// See docs/ue_distill/RenderLightScene.md for the native unit contract.
#include "LightPublication.h"
#include "SceneScatter.h"

#include <limits>
#include <numbers>

namespace Maho::GpuScene
{
namespace
{
#include "SceneDestination.generated.h"
#include "SceneChanges.generated.h"
#include "SceneWork.generated.h"

using namespace Detail;
using namespace PageStreaming;
using EState = ERHIBufferState;
constexpr U32 KLightChange = 1+KLightWords;
constexpr double KDegrees = std::numbers::pi/180.0;
using FRow = std::array<U32,KLightWords>;
static_assert(KLightWords==36 && KSceneDestinationBinding==KStorageBufferBindingBase &&
	KSceneChangesBinding==KStorageBufferBindingBase+1 && KSceneWorkBlockBytes==8*sizeof(U32) &&
	KSceneWorkOffset_Count==6*sizeof(U32) && KSceneWorkOffset_SectionLimit==7*sizeof(U32));
static_assert((KMaxWords/KLightChange+63)/64<=65535); // Vulkan guaranteed dispatch width

// No implicit energy cutoff. All finite native EV values, including
// negative and zero, are source data even if the conversion overflows.
bool Valid(const FLight& L)
{
	for (float V : {L.Position.X,L.Position.Y,L.Position.Z,L.Direction.X,L.Direction.Y,L.Direction.Z,
		L.Color.X,L.Color.Y,L.Color.Z,L.Intensity,L.Radius,L.SourceRadiusMeters,L.InnerConeDegrees,
		L.OuterConeDegrees,L.VolumetricScatteringIntensity})
		if (!std::isfinite(V)) return false;
	return L.Id && L.LightType<=4 && L.IntensityUnit<=4 && (L.IntensityUnitAuthored || !L.IntensityUnit) &&
		(L.IntensityUnit==3 || L.Intensity>=0) && L.Color.X>=0 && L.Color.Y>=0 && L.Color.Z>=0 &&
		L.SourceRadiusMeters>=0 && L.VolumetricScatteringIntensity>=0 &&
		(L.LightType==0 || L.LightType==4 || L.Radius>0) &&
		(L.LightType!=2 || (L.InnerConeDegrees>=0 && L.InnerConeDegrees<=L.OuterConeDegrees &&
			L.OuterConeDegrees>0 && L.OuterConeDegrees<90)) &&
		(L.LightType==1 || L.LightType==4 || L.Direction.X!=0 || L.Direction.Y!=0 || L.Direction.Z!=0);
}

// PointLightComponent.cpp:199-229, SpotLightComponent.cpp:237-267,
// RenderUtils.h:664-673. The native length unit is metres. Unitless is
// the native artist scale. Punctual lux has no reference distance.
bool ResolveIntensity(const FLight& L,float& Out)
{
	double Value = L.Intensity;
	if (L.LightType==4) return false;
	if (L.LightType==0)
	{
		if (Value<0) return false;
	}
	else if (L.IntensityUnit==4) return false;
	else if (L.IntensityUnit==3) Value = std::exp2(Value);
	else if (!L.IntensityUnit)
	{
		// 2*pi*(1-cos(theta)) without cancellation for narrow cones.
		const double SinHalf = L.LightType==2 ? std::sin(0.5*KDegrees*L.OuterConeDegrees) : 1.0;
		Value /= 4.0*std::numbers::pi*SinHalf*SinHalf;
	}
	if (!std::isfinite(Value) || Value>(std::numeric_limits<float>::max)()) return false;
	Out = static_cast<float>(Value);
	return Out!=0 || (L.Intensity==0 && (L.LightType==0 || L.IntensityUnit!=3));
}

FRow Encode(const FLight& L,U32 Slot,U64 Generation,U64 Revision)
{
	float Intensity{};
	const bool Resolved = ResolveIntensity(L,Intensity);
	const U32 Flags = 1u|(L.CastShadow?2u:0u)|(L.IntensityUnitAuthored?4u:0u)|(Resolved?8u:0u);
	FRow W{Flags,L.LightType,L.IntensityUnit,L.LightType==0?4u:L.IntensityUnit,Lo(L.Id),Hi(L.Id),
		Lo(Generation),Hi(Generation),Lo(Revision),Hi(Revision),KLightVersion,Slot,
		Bits(L.Position.X),Bits(L.Position.Y),Bits(L.Position.Z),Bits(L.Radius),
		Bits(L.Direction.X),Bits(L.Direction.Y),Bits(L.Direction.Z),Bits(L.SourceRadiusMeters),
		Bits(L.Color.X),Bits(L.Color.Y),Bits(L.Color.Z),Bits(L.Intensity),
		Bits(L.InnerConeDegrees),Bits(L.OuterConeDegrees),Bits(L.VolumetricScatteringIntensity)};
	if (L.LightType!=1 && L.LightType!=4)
	{
		const double X = L.Direction.X, Y = L.Direction.Y, Z = L.Direction.Z;
		const double Length = std::sqrt(X*X+Y*Y+Z*Z);
		W[28] = Bits(static_cast<float>(X/Length));
		W[29] = Bits(static_cast<float>(Y/Length));
		W[30] = Bits(static_cast<float>(Z/Length));
	}
	if (L.LightType==2)
	{
		W[27] = Bits(static_cast<float>(std::cos(KDegrees*L.OuterConeDegrees)));
		W[31] = Bits(static_cast<float>(std::cos(KDegrees*L.InnerConeDegrees)));
		W[33] = Bits(static_cast<float>(std::sin(KDegrees*L.OuterConeDegrees)));
		W[34] = Bits(static_cast<float>(std::sin(KDegrees*L.InnerConeDegrees)));
	}
	if (Resolved) W[32] = Bits(Intensity);
	return W;
}

bool Unchanged(const FLight& A,const FLight& B)
{
	const auto SameVector = [](FVec3 V,FVec3 W)
	{
		return Bits(V.X)==Bits(W.X) && Bits(V.Y)==Bits(W.Y) && Bits(V.Z)==Bits(W.Z);
	};
	return A.Id==B.Id && A.LightType==B.LightType && A.IntensityUnit==B.IntensityUnit &&
		A.CastShadow==B.CastShadow && A.IntensityUnitAuthored==B.IntensityUnitAuthored &&
		SameVector(A.Position,B.Position) && SameVector(A.Direction,B.Direction) && SameVector(A.Color,B.Color) &&
		Bits(A.Intensity)==Bits(B.Intensity) && Bits(A.Radius)==Bits(B.Radius) &&
		Bits(A.SourceRadiusMeters)==Bits(B.SourceRadiusMeters) &&
		Bits(A.InnerConeDegrees)==Bits(B.InnerConeDegrees) && Bits(A.OuterConeDegrees)==Bits(B.OuterConeDegrees) &&
		Bits(A.VolumetricScatteringIntensity)==Bits(B.VolumetricScatteringIntensity);
}

struct FLightOwner
{
	FLight Source;
	U64 Generation{}, Retirement{};
};

struct FLightDraft
{
	U64 Session{}, Revision{};
	U32 HighWater{}, Taken{};
	std::map<U64,U32> Added;
	std::vector<std::pair<U32,FLightOwner>> Updates;
};

struct FLightPublication
{
	std::map<U64,U32> ById;
	std::vector<FLightOwner> Owners;
	FWords Free, Retiring;
	U64 Session{}, Revision{};
	U32 HighWater{}, First{}, Waiting{};

	void Initialize(U32 Capacity)
	{
		Owners.resize(Capacity);
		Free.reserve(Capacity);
		Retiring.resize(Capacity);
	}

	bool Prepare(U64 World,std::span<const FLight> Lights,U64 Completed,FLightDraft& D,
		FWords& W,FLightFrame& Out,std::string& Error)
	{
		if (Lights.size()>Owners.size())
			return Fail(Error,std::format("Light scene requires {} live slots, capacity {}",Lights.size(),Owners.size()));
		while (Waiting && Owners[Retiring[First]].Retirement<=Completed)
		{
			Free.push_back(Retiring[First]);
			First = (First+1)%Num(Owners);
			--Waiting;
		}
		std::map<U64,const FLight*> Live;
		for (const auto& L : Lights)
			if (!Valid(L) || !Live.emplace(L.Id,&L).second)
				return Fail(Error,std::format("Invalid or duplicate light {}",L.Id));

		D.Session = World;
		D.HighWater = HighWater;
		const bool Reset = World!=Session;
		for (const auto& [Id,Slot] : ById)
		{
			if (!Reset && Live.contains(Id)) continue;
			const auto Generation = Owners[Slot].Generation;
			Out.Writes.push_back({Slot,Generation,0,0,true});
			D.Updates.emplace_back(Slot,FLightOwner{{},Generation});
		}
		Out.Retiring = Waiting+Num(D.Updates);
		if (Lights.size()+Out.Retiring>Owners.size())
			return Fail(Error,std::format("Light scene requires {} slots including {} retiring, capacity {}",
				Lights.size()+Out.Retiring,Out.Retiring,Owners.size()));

		for (const auto& [Id,Source] : Live)
		{
			const auto It = ById.find(Id);
			const bool New = Reset || It==ById.end();
			U32 Slot{};
			if (New)
			{
				if (D.Taken<Free.size()) Slot = Free[Num(Free)-1-D.Taken++];
				else Slot = D.HighWater++;
				D.Added.emplace(Id,Slot);
			}
			else Slot = It->second;
			const auto& Old = Owners[Slot];
			if (!New && Unchanged(*Source,Old.Source)) continue;
			if (New && Old.Generation==UINT64_MAX) return Fail(Error,"Light slot generation exhausted");
			const U64 Generation = Old.Generation+U64(New);
			const bool Reused = New && Old.Generation;
			if (Reused) ++Out.Reused;
			Out.Writes.push_back({Slot,Generation,Reused?Old.Retirement:0,Reused?Completed:0,false});
			D.Updates.emplace_back(Slot,FLightOwner{*Source,Generation});
		}
		const bool Changed = Reset || !D.Updates.empty();
		if (Changed && Revision==UINT64_MAX) return Fail(Error,"Light revision exhausted");
		D.Revision = Revision+U64(Changed);
		W.reserve(D.Updates.size()*KLightChange);
		for (const auto& [Slot,Next] : D.Updates)
		{
			const auto Row = Next.Source.Id ? Encode(Next.Source,Slot,Next.Generation,D.Revision) : FRow{};
			W.push_back(Slot);
			W.insert(W.end(),Row.begin(),Row.end());
		}
		Out.Revision = D.Revision;
		Out.Capacity = Num(Owners);
		Out.HighWater = D.HighWater;
		Out.Live = Num(Live);
		Out.UploadedBytes = W.size()*sizeof(U32);
		return true;
	}

	void Publish(FLightDraft& D,U64 Epoch)
	{
		Revision = D.Revision;
		Session = D.Session;
		HighWater = D.HighWater;
		Free.resize(Free.size()-D.Taken);
		for (const auto& [Slot,Next] : D.Updates)
		{
			auto& Old = Owners[Slot];
			if (!Next.Source.Id)
			{
				ById.erase(Old.Source.Id);
				Retiring[(First+Waiting)%Num(Owners)] = Slot;
				++Waiting;
			}
			Old = Next;
			if (!Next.Source.Id) Old.Retirement = Epoch;
		}
		ById.merge(D.Added);
	}
};

class FLightScene final : public ILightScene
{
	IRHI* Rhi{};
	U64 Device{}, LastEpoch{};
	bool Started{};
	FLightPublication Publication;
	FSceneStorage Table, Changes;
	FRHIComputePipelineHandle Pipe;
	FPageTransferRing Upload;
	std::vector<FTransferTicket> Tickets;
	std::shared_ptr<FLightRecording> Recording;

	bool Current() const
	{
		return Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration()==Device;
	}

	bool Reclaim()
	{
		for (auto& T : Tickets)
		{
			if (!T.Generation || !Upload.Ready(T)) continue;
			if (!Upload.Retire(T)) return false;
			T = {};
		}
		return true;
	}

public:
	bool Initialize(U32 Capacity,std::string& Error) override
	{
		Error.clear();
		if (Rhi) return Fail(Error,"Light scene already open");
		if (!Capacity || Capacity>KMaxWords/KLightChange)
			return Fail(Error,"Light scene slot count outside storage limits");
		Rhi = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		Device = Rhi && Rhi->IsInitialized()?Rhi->GetDeviceGeneration():0;
		if (!Device || !Rhi->GetFramesInFlight() || Rhi->GetFramesInFlight()>=UINT32_MAX ||
			!Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error,"Light scene requires a device, renderer and shader library");
		const FComputePrograms Pipeline{*Render,*Library,KSceneWorkBlockBytes,Error};
		if (!Pipeline("GpuScene.LightScatter",2,false,Pipe)) return false;
		Publication.Initialize(Capacity);
		// Graph setup can start before the current frame slot is admitted.
		const U32 Lanes = static_cast<U32>(Rhi->GetFramesInFlight())+1;
		Tickets.resize(Lanes);
		if (!Table.Create(*Rhi,U64(Capacity)*KLightWords,"Light.Table") ||
			!Changes.Create(*Rhi,U64(Capacity)*KLightChange,"Light.Changes") ||
			!Upload.Initialize(*Rhi,ETransfer::Upload,{Lanes,1,Changes.Desc.SizeBytes}))
			return Fail(Error,"Light scene allocation or staging failed");
		Started = true;
		return true;
	}

	bool Close() override
	{
		if (Recording || (Current() && !Rhi->IsFrameEpochComplete(LastEpoch)) || !Upload.Close()) return false;
		for (auto* B : {&Table,&Changes})
		{
			if (Current() && B->Handle.IsValid()) Rhi->DestroyBuffer(B->Handle);
			*B = {};
		}
		Tickets.clear();
		Publication = {};
		Started = false;
		LastEpoch = Device = 0;
		Rhi = nullptr;
		return true;
	}

	bool Record(IRDGBuilder& G,std::size_t Slot,const FSceneFrame& Scene,std::span<const FLight> Lights,
		FLightFrame& Out,std::string& Error) override
	{
		Out = {};
		Error.clear();
		FTransferTicket Ticket;
		const auto Reject = [&](const char* Message)
		{
			G.FailFrame();
			(void)Upload.Cancel(Ticket);
			if (Error.empty()) Error = Message;
			return false;
		};
		const auto& S = Scene.Recording;
		if (!Started || !Current() || Recording || Slot>=Rhi->GetFramesInFlight() || !Reclaim() ||
			!S || S->Graph!=&G || S->FrameSlot!=Slot || S->Table!=Scene.Table ||
			S->Session!=Scene.Session || S->Snapshot!=Scene.Snapshot || S->HighWater!=Scene.HighWater)
			return Reject("Light scene requires matching scene graph, frame slot and snapshot");
		FLightDraft D;
		FWords W;
		FLightFrame Frame;
		Frame.Session = S->Session;
		Frame.Snapshot = S->Snapshot;
		if (!Publication.Prepare(Frame.Session,Lights,Rhi->GetCompletedFrameEpoch(),D,W,Frame,Error))
			return Reject("Light scene publication rejected");
		const auto Target = Table.Import(G);
		if (!Target.IsValid()) return Reject("Light scene import failed");
		// Clear the entire publication on first use, including empty scenes.
		const auto Bytes = Table.Desc.SizeBytes;
		if (!Publication.Revision && !G.AddPass("Light.Initialize",[Target,Bytes](IRDGPassBuilder& P)->FRDGExecuteFn
			{
				P.WriteBuffer(Target,EState::TransferDst);
				return [=](const FRDGPassContext& C){ C.CommandList.FillBuffer(C.GetRHIBuffer(Target),0,Bytes,0); };
			}).IsValid()) return Reject("Light scene initialization failed");
		if (!W.empty() && !ScatterRows(G,Slot,Target,Changes,Upload,W,Ticket,Pipe,KLightWords,"Light.Scatter"))
			return Reject("Light scatter failed or upload lanes busy");
		if (!G.AddPass("Light.Publish",[Target](IRDGPassBuilder& P)->FRDGExecuteFn
			{
				P.ReadBuffer(Target);
				return [](const FRDGPassContext&){};
			}).IsValid()) return Reject("Light publication pass failed");
		Frame.Table = Target;
		Recording = std::make_shared<FLightRecording>(FLightRecording{
			S,Target,Frame.Revision,Frame.Capacity,Frame.HighWater,Frame.Live});
		Frame.Recording = Recording;
		Out = std::move(Frame);
		G.OnFrameSubmitted([this,D=std::move(D),Ticket](const FRHIFrameReceipt& Receipt) mutable
		{
			Recording->Scene.reset();
			Recording.reset();
			if (!Receipt.Epoch) return;
			LastEpoch = Receipt.Epoch;
			Publication.Publish(D,LastEpoch);
			Table.State = EState::ShaderRead;
			if (Ticket.Generation)
			{
				Tickets[Ticket.Index] = Ticket;
				Changes.State = EState::ShaderRead;
			}
		});
		return true;
	}
};
} // namespace

std::unique_ptr<ILightScene> MakeLightScene()
{
	return std::make_unique<FLightScene>();
}
} // namespace Maho::GpuScene
