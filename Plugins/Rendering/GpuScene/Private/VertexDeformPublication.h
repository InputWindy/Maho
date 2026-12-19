/// Graph-local lease for the deformation publication. The numeric handles of
/// a transient buffer are only meaningful within one graph, so every consumer
/// checks this proof before binding Deform.Data at storage slot 6.
#pragma once

#include <GpuScene/IGpuScene.h>
#include <GpuScene/IVertexDeform.h>
#include <Render/IRender.h>

namespace Maho::GpuScene::Detail::VertexDeform
{
struct FRecording
{
	IRDGBuilder* Graph{};
	FRDGBufferHandle Data;
	U64 SceneSnapshot{}, GeometrySnapshot{};
	U32 SlotCapacity{}, ActiveInstances{}, TotalVertices{};
};

/// True when the frame is this graph's deformation publication.
[[nodiscard]] inline bool MatchesVertexDeform(IRDGBuilder& Graph, const FVertexDeformFrame& Frame)
{
	return Frame.Recording && Frame.Recording->Graph == &Graph && Frame.Recording->Data == Frame.Data &&
		Frame.Data.IsValid() && Frame.SlotCapacity == Frame.Recording->SlotCapacity &&
		Frame.ActiveInstances == Frame.Recording->ActiveInstances &&
		Frame.TotalVertices == Frame.Recording->TotalVertices;
}

/// Additionally binds the publication to the scene and geometry snapshots of
/// the consuming pass.
[[nodiscard]] inline bool MatchesVertexDeformScope(IRDGBuilder& Graph, const FVertexDeformFrame& Frame,
	const FSceneFrame& Scene, const GeometryGpu::FGeometryFrame& Geometry)
{
	return MatchesVertexDeform(Graph, Frame) && Frame.Recording->SceneSnapshot == Scene.Snapshot &&
		Frame.Recording->GeometrySnapshot == Geometry.Snapshot;
}
} // namespace Maho::GpuScene::Detail::VertexDeform
