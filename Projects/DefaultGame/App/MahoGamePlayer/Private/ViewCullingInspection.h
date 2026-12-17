/// Project camera selection and inspection schema. See
/// docs/ue_distill/RenderViewCulling.md and GpuScene/IVertexFactory.h.
#pragma once

#include "SceneInspection.h"

#include <GpuScene/IVertexFactory.h>
#include <set>

namespace Maho::Inspection::Published
{
struct FCamera
{
	std::string_view Id;
	GpuScene::FView View;
	FMat4 Rotation, Projection;

	void Describe(std::ostream& Out) const
	{
		const auto& V = View;
		Out << std::format(
			R"({{"cameraId":{},"view":{},"position":[{},{},{}],"target":[{},{},{}],"fovYRadians":{},)"
			R"("nearZ":{},"farZ":{},"width":{},"height":{},"pixelError":{},"rotation":)",
			JsonQuoted(Id),V.View,V.Position.X,V.Position.Y,V.Position.Z,V.Target.X,V.Target.Y,
			V.Target.Z,V.FovYRadians,V.NearZ,V.FarZ,V.Width,V.Height,V.PixelError);
		// Column-major inputs. Subtract the camera position before Rotation.
		const auto Element = [&](float Value){ Out << std::format("{}",Value); };
		Array(Out,Rotation.M,Element);
		Out << R"(,"projection":)";
		Array(Out,Projection.M,Element);
		Out << '}';
	}
};

struct FViewSweep
{
	bool Enabled{}, SweepOnly{}, ExplicitDemandLimit{};
	std::string Selection;
	U32 Width = 640, Height = 360, PerFrame = 1;
	float PixelError{};
	GpuScene::FViewBudget Limits;
	std::vector<FCamera> Cameras;

	/// Deployment-owned strings remain valid through the last receipt.
	/// View identity is stable across reordering and independent of the
	/// index of a factory within a submission. Allow repeats across frames.
	bool Select(const FRenderSceneIndex& Index,FSceneReport& Report)
	{
		const auto& Source = Index.Environment.BenchmarkCameras;
		if (Source.empty() || Source.size()>UINT32_MAX || PerFrame>Source.size())
			return Report.Fail("Insufficient or unsupported benchmark cameras");
		std::set<U32> Frame;
		const auto Add = [&](const FProjectBenchmarkCameraDesc& C)
		{
			if (Frame.size()==PerFrame) Frame.clear();
			const U32 View = 1+static_cast<U32>(&C-Source.data());
			if (!Frame.insert(View).second) return Report.Fail("Duplicate view in one frame");
			auto& Camera = Cameras.emplace_back();
			Camera.Id = C.CameraId;
			Camera.View = {View,0,C.Position,C.Target,C.FovYRadians,C.NearZ,C.FarZ,Width,Height,PixelError};
			if (!Camera.View.Matrices(Camera.Rotation,Camera.Projection))
				return Report.Fail(std::format("Unsupported benchmark camera '{}'",C.CameraId));
			return true;
		};
		if (Selection.empty())
		{
			if (!Add(Source.front())) return false;
		}
		else if (Selection=="all")
		{
			for (const auto& C : Source)
				if (!Add(C)) return false;
		}
		else
		{
			std::string_view List = Selection;
			for (;;)
			{
				const auto End = List.find(',');
				const auto Id = List.substr(0,End);
				const auto It = std::ranges::find(Source,Id,&FProjectBenchmarkCameraDesc::CameraId);
				if (It==Source.end()) return Report.Fail(std::format("Unknown benchmark camera '{}'",Id));
				if (!Add(*It)) return false;
				if (End==List.npos) break;
				List.remove_prefix(End+1);
			}
		}
		return Cameras.size()>=PerFrame || Report.Fail("Fewer cameras than views per frame");
	}

	// The slot map in a shadow view ends at this submission's high-water
	// mark. Capacity, initial catalog size and occupied slots may differ.
	U64 WorkBytes(U32 HighWater) const { return 4*Limits.Words(HighWater); }

	void Describe(std::ostream& Out,std::string_view Control,U32 CatalogSize,U32 SlotCapacity) const
	{
		Out << std::format(R"("viewVersion":{},"geometryControl":"{}","viewsPerFrame":{},"instanceCapacity":{},)"
			R"("partCapacity":{},"demandCapacity":{},"scratchWords":{},"viewWorkBytes":{},)"
			R"("viewWorkCapacityBytes":{},"cameras":)",
			GpuScene::KViewVersion,Control,PerFrame,Limits.Instances,Limits.Parts,Limits.Demands,
			Limits.ScratchWords,WorkBytes(CatalogSize),WorkBytes(SlotCapacity));
		Array(Out,Cameras,[&](const FCamera& Camera){ Camera.Describe(Out); });
		Out << ',';
	}
};

template<class T>
void Words(std::ostream& Out,const T& Values)
{
	Array(Out,Values,[&](U32 Word){ Out << Word; });
}

inline void EmitCulling(std::ostream& Out,const GpuScene::FViewResult& C)
{
	Out << R"(,"culling":{"header":)";
	Words(Out,C.Header);
	Out << R"(,"treeArguments":)";
	Words(Out,C.TreeArguments);
	Out << R"(,"partArguments":)";
	Words(Out,C.PartArguments);
	// The raw header also carries the dispatch copies, version, view and
	// limits. Keep the actual argument buffers above for independent checks.
	static_assert(GpuScene::KViewVersion==1 && GpuScene::KViewHeaderWords==32);
	constexpr std::string_view Fields[]{
		"instancesTested","instanceAttempts","instanceOverflow","scratchAttempts","scratchOverflow",
		"nodesVisited","slotsTested","slotsCulled","partAttempts","partOverflow","demandAttempts",
		"demandOverflow","expanded","direct","selectedParts","clustersTested","clustersCulled",
		"crossNear","crossFar","crossEye","contributingInstances"};
	for (std::size_t I=0; I<std::size(Fields); ++I)
		Out << ",\"" << Fields[I] << "\":" << C.Header[I];
	Out << R"(,"demands":)";
	Array(Out,C.Demands,[&](const auto& V)
	{
		const auto& D = V.Demand;
		Out << std::format(
			R"({{"slot":{},"slotGeneration":{},"instance":{},"resource":{},"generation":{},)"
			R"("group":{},"priority":{},"expanded":{},"directPriority":{},"level":{}}})",
			V.Slot,V.Generation,V.Instance,D.Resource,D.Generation,D.Group,D.Priority,V.Expanded,V.DirectPriority,V.Level);
	});
	Out << '}';
}
} // namespace Maho::Inspection::Published
