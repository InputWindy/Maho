/// Readback-only evidence from the production scene, geometry and texture
/// registrations. All fixture edits are made to a private live ECS registry.
#include "GpuSceneInspection.h"
#include "SceneInspection.h"

#include <cmath>

namespace Maho::Inspection
{
namespace
{
using namespace Published;

template<std::size_t N>
void Floats(std::ostream& Out, const std::array<float,N>& Values)
{
	Array(Out,Values,[&](float Value)
	{
		if (!std::isfinite(Value)) Out.setstate(std::ios::failbit);
		else Out << std::format("{}",Value);
	});
}

void EmitInstance(std::ostream& Out, const GpuScene::FInstanceResult& I)
{
	Out << std::format(R"({{"slot":{},"generation":{},"instance":{},"bindingSet":{},"geometry":{},)"
		R"("geometryGeneration":{},"entityIndex":{},"entityGeneration":{},"instanceGuid":"{:016x}{:016x}",)",
		I.Slot,I.Generation,I.Instance,I.BindingSet,I.Geometry,I.GeometryGeneration,I.EntityIndex,
		I.EntityGeneration,I.InstanceGuid.High,I.InstanceGuid.Low);
	Out << std::format(R"("session":{},"updated":{},"visible":{},"castShadow":{},"mirrored":{},)"
		R"("historyValid":{},"rootSlot":{},"rootGeneration":{},"current":)",I.Session,I.Updated,I.Visible,
		I.CastShadow,I.Mirrored,I.HistoryValid,I.RootSlot,I.RootGeneration);
	Floats(Out,I.Current);
	Out << R"(,"previous":)";
	Floats(Out,I.Previous);
	Out << R"(,"normal":)";
	Floats(Out,I.Normal);
	Out << '}';
}

void EmitSection(std::ostream& Out, const GpuScene::FSectionResult& S)
{
	const auto& R = S.Raster;
	Out << std::format(R"({{"slot":{},"section":{},"materialSlotIndex":{},"material":{},"sourceFlags":{},)"
		R"("streamMask":{},"slotGuid":"{:016x}{:016x}",)",S.Slot,S.Section,S.MaterialSlotIndex,S.Material,
		S.SourceFlags,S.StreamMask,S.SlotGuid.High,S.SlotGuid.Low);
	Out << std::format(R"("blendModeType":{},"twoSided":{},"modulate":{},"alphaCutoff":{},"opacityLevel":{},)"
		R"("baseColor":[{},{},{},{}],"uvTiling":[{},{}],"uvSubRect":[{},{},{},{}],)",
		R.BlendModeType,R.TwoSided,R.Modulate,R.AlphaCutoff,R.OpacityLevel,R.BaseColor.X,R.BaseColor.Y,
		R.BaseColor.Z,R.BaseColor.W,R.UvTiling.X,R.UvTiling.Y,R.UvSubRect.X,R.UvSubRect.Y,R.UvSubRect.Z,R.UvSubRect.W);
	Out << std::format(R"("vertexTintSlot":{},"tangentSlot":{},"tangentSlotAuthored":{},"outlineNormalSlot":{},)"
		R"("textures":[)",R.VertexTintSlot,R.TangentSlot,R.TangentSlotAuthored,R.OutlineNormalSlot);
	constexpr std::string_view Roles[] = {"albedoTextureId","normalTextureId","ormTextureId","emissiveTextureId",
		"roughnessTextureId","metallicTextureId","ambientOcclusionTextureId","rampTextureId"};
	static_assert(std::size(Roles) == GpuScene::KTextureRoles);
	bool First = true;
	for (U32 Role=0; Role<GpuScene::KTextureRoles; ++Role)
	{
		const auto& T = S.Textures[Role];
		if (T.Ref.Resource == GpuScene::KInvalid) continue;
		if (!First) Out << ',';
		Out << std::format(R"({{"roleType":"{}","resource":{},"layer":{},"generation":{},"requested":{},)"
			R"("page":{},"mip":{},"slot":{},"slotGeneration":{},"rgba":)",Roles[Role],T.Ref.Resource,T.Ref.Layer,
			T.Ref.Generation,T.Requested,T.Page,T.Mip,T.Slot,T.SlotGeneration);
		Floats(Out,T.Rgba);
		Out << '}';
		First = false;
	}
	Out << "]}";
}

struct FReport : FSceneReport
{
	bool Emit(const FSceneAttempt& Frame, U64 Completed, const FSceneFeedback& Result)
	{
		const auto& B = Frame.Work;
		const auto& F = B.Scene;
		const auto& S = Result.Scene;
		const bool Inspected = B.Inspect && B.Receipt.Epoch;
		if (Inspected && (S.Snapshot!=F.Snapshot || S.GeometrySnapshot!=B.Geometry.Snapshot ||
			S.TextureSnapshot!=B.Texture.Snapshot || S.Version!=GpuScene::KSceneVersion || S.Capacity!=F.Capacity ||
			S.Instances.size()!=F.Live || S.Overflow || S.Fault)) return Fail("Scene readback mismatch");

		std::ostringstream Out;
		if (!Begin(Out,Frame,Completed,Result,Inspected)) return false;
		Out << std::format(R"(,"version":{},"fault":{},"overflow":{},"maxSections":{},"instances":)",
			S.Version,S.Fault,S.Overflow,S.MaxSections);
		Array(Out,S.Instances,[&](const auto& V){ EmitInstance(Out,V); });
		Out << R"(,"sections":)";
		Array(Out,S.Sections,[&](const auto& V){ EmitSection(Out,V); });
		return Finish(Out,B,Result);
	}
};

struct FMigrationTag {};

class FExercise final : public TScenePump<FSceneAttempt,FReport>
{
public:
	using TScenePump::TScenePump;

	bool Run()
	{
		auto& World = Pipeline.World();
		auto& Registry = World.GetRegistry();
		const auto E = World.GetEntity(0);
		if (!E.IsValid() || !Issue("bootstrapReject",true) || !Issue("initial") || !Issue("static")) return false;
		if (!ExerciseTransforms([this](std::string_view Stage, bool Reject=false)
			{ return Issue(Stage,Reject); })) return false;
		if (!Registry.AddTag<FMigrationTag>(E) || !Registry.PublishChanges() || !Issue("migrate")) return false;

		// Every chunk gets a column intent, one row changes, then that row
		// migrates before publication. Historical chunk positions are stale.
		Registry.Query().ForEachChunk<TWrite<FTransformComponent>>([&](FEntityChunkInfo Info,
			TWriteSpan<FTransformComponent> Values)
		{
			for (std::size_t I=0; I<Info.Count(); ++I)
				if (Info.Entities[I]==E) Values[I].Position.Y += 4;
		});
		if (!Registry.RemoveComponent<FMigrationTag>(E) || !Registry.PublishChanges() || !Issue("column") ||
			!World.Remove(0) || !Registry.PublishChanges() || !Issue("removed") || !Drain() ||
			!World.Spawn(0) || !Registry.PublishChanges() || !Issue("reused")) return false;

		const auto Replacement = World.GetEntity(0);
		if (!Replacement.IsValid() || Replacement==E) return false;
		for (U32 I=0; I<=KJournalCapacity; ++I)
		{
			auto* T = Registry.GetComponent<FTransformComponent>(Replacement);
			if (!T) return false;
			if (!I) T->Position.Z += 1;
			if (!Registry.PublishChanges()) return false;
		}
		return Issue("overwritten") && Registry.ConfigureChanges(KJournalCapacity) && Registry.PublishChanges() &&
			Issue("session") && Issue("production",false,false) && Issue("final") && Drain();
	}

private:
	bool Issue(std::string_view Stage, bool Reject=false, bool Inspect=true)
	{
		FSceneAttempt Frame;
		Frame.Stage = Stage;
		FSceneRequest Request;
		Request.Inspect = Inspect;
		Request.View = 1;
		return Submit(Frame,Request,Reject);
	}
};

bool Inspect(IRHI& Rhi, IRenderService& Render, FTaskSystem& Tasks, FReport& Report,
	const std::shared_ptr<const FLoadedRenderScene>& Scene)
{
	FScenePipelineBudget Budget;
	if (!Plan(*Scene,Report,Budget)) return false;
	Report.RingSize = Tasks.FramesInFlight();
	Report.DeviceGeneration = Rhi.GetDeviceGeneration();
	auto* World = GetGameWorld();
	if (!World) return Report.Fail("Scene world missing");
	const auto* Original = World->GetRegistry();
	FRenderScenePipeline Pipeline(Rhi,Render,Tasks);
	if (!Pipeline.Open(Scene,Budget,Report.Error,Report.Extra)) return false;
	Describe(*Scene,Pipeline.World().GetRegistrationGeneration(),Report);
	FExercise Check(Rhi,Render,Pipeline,Report);
	const bool OK = Check.Run();
	if (!OK) Rhi.WaitIdle();
	if (!Pipeline.Close() || World->GetRegistry()!=Original) return Report.Fail("Scene teardown failed");
	return (OK && Report.TotalReused && Report.Samples && Report.Rejected==2 &&
		Report.Submissions.good() && Report.Timings.good() && Report.Registry.good()) ||
		Report.Fail("Scene exercise incomplete");
}
} // namespace

int RunGpuSceneInspection(int Argc, char** Argv, const FCommandLine& Line, const std::filesystem::path& ProgramDirectory)
{
	FContentHash256 Revision;
	if (Argc!=4 || Line.OptionCount()!=3 || !Line.GetPositionals().empty() ||
		Line.Get("scene-dir").find_first_not_of(" \t\r\n")==std::string::npos ||
		!FContentHash256::FromHexString(Line.Get("scene-revision"),Revision) || !Revision.IsValid() ||
		!std::any_of(Argv+1,Argv+Argc,[](const char* Arg){ return Arg && std::string_view(Arg)=="--inspect-gpu-scene"; }))
		return Fail("InvalidGpuSceneArguments");
	FReport Report;
	return Published::RunSceneInspection(Argc,Argv,Line,ProgramDirectory,Revision,Report,Inspect);
}
} // namespace Maho::Inspection
