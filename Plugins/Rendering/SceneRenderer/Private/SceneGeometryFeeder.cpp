/// @file
/// GEOMETRY FEEDER translation unit of the `SceneRenderer` plugin.
///
/// It owns the ONE place that decides how a scene primitive becomes GPU-driven instances: the Cluster-LOD
/// nano mesh, the single-range WHOLE-MESH path and the built-in-cube fallback, the exact world-space cull
/// bound, the bindless material / surface resolution, and the incremental `PublishInstances` publisher.
///
/// Nothing here records a pass or touches the frame graph: it is the scene -> GPU table half of the
/// plugin, exactly as the module-lifecycle TU is the frame half.
#include "SceneRendererInternal.h"

using namespace Maho::SceneRendererInternal;

Maho::FGPUDrivenNanoMeshHandle FSceneRendererModule::ResolveNanoMesh(std::uint32_t MeshId)
{
	if (Driven == nullptr || MeshId == Maho::KInvalidMeshId)
	{
		return {};
	}
	if (const auto Existing = RegisteredNanoMeshes.find(MeshId); Existing != RegisteredNanoMeshes.end())
	{
		return Existing->second;
	}

	// The kit owns the cooked asset and answers `nullptr` for a mesh it never built (a `NanoMesh.dll`-less
	// process, or a `MeshId` whose upload has not happened yet). A miss is simply retried next frame: the
	// asset arrives with its upload, and caching the miss would pin the fallback cube forever.
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	if (Kit == nullptr)
	{
		return {};
	}
	const std::shared_ptr<const Maho::FNanoMeshAsset> Asset = Kit->GetMeshNanoAsset(MeshId);
	if (Asset == nullptr || !Asset->IsValid())
	{
		return {};
	}

	const Maho::FGPUDrivenNanoMeshHandle Handle = Driven->RegisterNanoMesh(*Asset);
	if (!Handle.IsValid())
	{
		// Cache the failed MeshId as an invalid sentinel so we don't retry and spam logs on EVERY frame
		// (which destroys FPS when an enormous scene saturates the range table).
		RegisteredNanoMeshes.emplace(MeshId, Maho::FGPUDrivenNanoMeshHandle{});
		return {};
	}
	RegisteredNanoMeshes.emplace(MeshId, Handle);
	return Handle;
}

bool FSceneRendererModule::IsWholeMesh(std::uint32_t MeshId) const
{
	return RegisteredWholeMeshes.find(MeshId) != RegisteredWholeMeshes.end();
}

void FSceneRendererModule::ForceWholeMesh(std::uint32_t MeshId)
{
	if (MeshId == Maho::KInvalidMeshId || IsWholeMesh(MeshId))
	{
		return;
	}
	// Registered NOW (with the "not registered yet" sentinel) and resolved by the caller: the sentinel is
	// what makes the decision STICKY, so the 1M-cluster alternative is never re-attempted for this mesh.
	RegisteredWholeMeshes.emplace(MeshId, Maho::KGPUDrivenInvalidMeshId);
	MAHO_LOG_INFO("SceneRenderer",
		"MeshId {} is drawn as ONE whole-mesh instance (1 range / 1 instance) instead of a cluster DAG: "
		"this is the path that keeps a large level's object count inside the GPU scene budget",
		MeshId);
}

std::uint32_t FSceneRendererModule::ResolveWholeMesh(std::uint32_t MeshId)
{
	if (Driven == nullptr || MeshId == Maho::KInvalidMeshId)
	{
		return Maho::KGPUDrivenInvalidMeshId;
	}
	if (const auto Existing = RegisteredWholeMeshes.find(MeshId);
		Existing != RegisteredWholeMeshes.end())
	{
		return Existing->second;
	}

	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const std::shared_ptr<const Maho::FStaticMeshAsset> Geometry =
		(Kit != nullptr) ? Kit->GetMeshCpuGeometry(MeshId) : nullptr;
	if (Geometry == nullptr || !Geometry->IsValid())
	{
		// No CPU geometry: nothing can be drawn for this id through this path. The decision is recorded so
		// the caller's last resort (the built-in cube) is used WITHOUT retrying this every frame.
		if (!IsWholeMesh(MeshId))
		{
			ForceWholeMesh(MeshId);
		}
		return Maho::KGPUDrivenInvalidMeshId;
	}

	Maho::FGPUDrivenMeshDesc Desc{};
	Desc.Positions = std::span<const Maho::FVec3>(Geometry->Positions);
	Desc.Normals   = std::span<const Maho::FVec3>(Geometry->Normals);
	Desc.UV0       = std::span<const Maho::FVec2>(Geometry->UV0);
	// The streams the kit retained are already NORMALISED (a stream the uploaded asset omitted is the very
	// same generated fallback the GPU upload used), so the descriptor can never be rejected for a length
	// mismatch. `RegisterMesh` accepts an empty tangent stream as "use the neutral default".
	if (Geometry->Tangents.size() == Geometry->Positions.size())
	{
		Desc.Tangents = std::span<const Maho::FVec4>(Geometry->Tangents);
	}
	else
	{
		// The generic `AuxSlot0` IS the tangent slot: `location = 3` is where `Tangent` has always lived, and
		// a mesh produced by a pipeline that declares its own slot bindings carries its authored tangent
		// there and nowhere else. Registering this path with "no tangent" would throw away the authored
		// direction AND its handedness (`w`), i.e. shade every normal-mapped surface with the wrong basis --
		// so the slot is promoted to the tangent stream here, exactly like `RenderKit` does on upload.
		const Maho::FStaticMeshAuxSlot& TangentSlot = Geometry->AuxSlots[0];
		if (TangentSlot.IsPopulated() && TangentSlot.Values.size() == Geometry->Positions.size()
			&& TangentSlot.TransformType == Maho::EStaticMeshAuxSlotTransformType::Tangent4)
		{
			Desc.Tangents = std::span<const Maho::FVec4>(TangentSlot.Values);
		}
	}
	// ── The generic auxiliary slots (`AuxSlot0..3`) ─────────────────────────────────────────────────
	//
	// `AuxSlot{i}` is bound at `location = 3 + i`, so `AuxSlots[0]` IS the historical tangent (location 3)
	// and `AuxSlots[2]` IS the historical colour (location 5) -- which is why forwarding the whole array
	// keeps every pre-slot shader and test working while the layer grows underneath them.
	//
	// A slot is forwarded only when it is POPULATED and exactly parallel to `Positions`: a truncated stream
	// is refused here rather than registered, because the pool would otherwise index past its end.
	//
	// The FORWARDING IS NOT A FALLBACK: a baked semantic mask (`[Curvature, AO, UpMask, Ground]`) in
	// `AuxSlot2` is NOT promoted into `Desc.Colors`, because `Colors` is the vertex TINT stream the shading
	// path multiplies into `BaseLinear` -- routing a mask through it is exactly the defect the slot layer
	// exists to end. A material declares `VertexTintSlot` for that, and its MahoStudio default is "none".
	for (std::uint32_t Slot = 0u; Slot < Maho::KGPUDrivenMaxAuxSlots; ++Slot)
	{
		const Maho::FStaticMeshAuxSlot& Source = Geometry->AuxSlots[Slot];
		if (Source.IsPopulated() && Source.Values.size() == Geometry->Positions.size())
		{
			Desc.AuxSlots[Slot] = std::span<const Maho::FVec4>(Source.Values);
		}
	}
	// The LEGACY views stay populated from the same data, so `Desc.Tangents` / `Desc.Colors` keep meaning
	// exactly what they meant before this wave and the promotion rule in
	// `Maho::ResolveGpuDrivenAuxSlots` never has to invent a slot.
	if (!Desc.AuxSlots[0].empty() && Desc.Tangents.empty())
	{
		Desc.Tangents = Desc.AuxSlots[0];
	}
	if (!Desc.AuxSlots[2].empty() && Desc.Colors.empty())
	{
		Desc.Colors = Desc.AuxSlots[2];
	}
	Desc.Indices   = std::span<const std::uint32_t>(Geometry->Indices);
	Desc.DebugName = "SceneRenderer.WholeMesh";

	const std::uint32_t RangeId = Driven->RegisterMesh(Desc);
	// `ForceWholeMesh` records the choice; this overwrites the sentinel with the real range id (or leaves
	// it invalid, which the caller reads as "no geometry, use the cube").
	ForceWholeMesh(MeshId);
	RegisteredWholeMeshes[MeshId] = RangeId;
	if (RangeId == Maho::KGPUDrivenInvalidMeshId)
	{
		MAHO_LOG_WARN("SceneRenderer",
			"MeshId {} could not be registered as a whole mesh ({} vertices / {} indices)",
			MeshId, Geometry->Positions.size(), Geometry->Indices.size());
	}
	return RangeId;
}

void FSceneRendererModule::MakeInstanceBounds(const Maho::FRenderPrimitive& Primitive,
	const Maho::FStaticMeshAsset& Geometry, Maho::FGPUDrivenInstanceDesc& Template) const
{
	Maho::FVec3 LocalMin = Geometry.BoundsMin;
	Maho::FVec3 LocalMax = Geometry.BoundsMax;
	// A `BoundsMin == BoundsMax` box is "the importer never filled this in" (and a single-point mesh is
	// degenerate anyway): measure it from the position stream, which is the ONLY description of the
	// geometry this function can trust. Getting this wrong is not a rounding error -- a zero-radius bound
	// sits at one point and the GPU frustum cull rejects the whole wall the moment that point leaves the
	// frustum.
	if (!(LocalMax.X > LocalMin.X) && !(LocalMax.Y > LocalMin.Y) && !(LocalMax.Z > LocalMin.Z))
	{
		if (!Geometry.Positions.empty())
		{
			LocalMin = Geometry.Positions.front();
			LocalMax = LocalMin;
			for (const Maho::FVec3& Position : Geometry.Positions)
			{
				LocalMin.X = (std::min)(LocalMin.X, Position.X);
				LocalMin.Y = (std::min)(LocalMin.Y, Position.Y);
				LocalMin.Z = (std::min)(LocalMin.Z, Position.Z);
				LocalMax.X = (std::max)(LocalMax.X, Position.X);
				LocalMax.Y = (std::max)(LocalMax.Y, Position.Y);
				LocalMax.Z = (std::max)(LocalMax.Z, Position.Z);
			}
		}
	}
	const Maho::FVec3 LocalCenter{ (LocalMin.X + LocalMax.X) * 0.5f, (LocalMin.Y + LocalMax.Y) * 0.5f,
		(LocalMin.Z + LocalMax.Z) * 0.5f };
	const Maho::FVec3 LocalExtent{ LocalMax.X - LocalMin.X, LocalMax.Y - LocalMin.Y,
		LocalMax.Z - LocalMin.Z };
	const float LocalRadius = 0.5f * LocalExtent.Length();

	// The object's own local origin is NOT its geometric centre: a converted UE wall / column routinely
	// has its pivot at a corner (or metres outside the geometry), so the centre has to travel through the
	// model matrix, and the radius has to be scaled by the transform.
	const Maho::FVec4 WorldCenter = Primitive.ObjectMatrix * Maho::FVec4{ LocalCenter.X, LocalCenter.Y,
		LocalCenter.Z, 1.0f };
	Template.BoundsCenter = Maho::FVec3{ WorldCenter.X, WorldCenter.Y, WorldCenter.Z };
	Template.BoundsRadius = (std::max)(LocalRadius * MaxBasisLength(Primitive.ObjectMatrix), 0.1f);
}

void FSceneRendererModule::AppendPrimitiveInstances(const Maho::FRenderPrimitive& Primitive,
	Maho::FGPUDrivenInstanceDesc Template, std::vector<Maho::FGPUDrivenInstanceDesc>& Out,
	std::size_t InstanceBudget, bool& bOutUsedWhole, bool& bOutUsedFallback, bool& bOutUsedSkeletal,
	std::size_t FrameSlot)
{
	bOutUsedWhole    = false;
	bOutUsedFallback = false;
	bOutUsedSkeletal = false;

	// ── 0) Wave B2b-2: the SKINNED branch, ahead of every geometry path ───────────────────────────────
	//
	// A skinned primitive names a runtime INSTANCE, not a `MeshId`, so none of the three paths below can
	// serve it: there is no Cluster-LOD asset to resolve, no whole-mesh CPU geometry and -- by contract --
	// no cube to fall back to. It is therefore decided FIRST and returns unconditionally, which also
	// makes "a character can never be drawn as a cube" a structural property rather than a promise.
	if (Primitive.SkinnedInstanceIndex != 0u)
	{
		AppendSkeletalInstance(Primitive, Template, Out, bOutUsedSkeletal, FrameSlot);
		return;
	}

	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const std::shared_ptr<const Maho::FStaticMeshAsset> Geometry =
		(Kit != nullptr) ? Kit->GetMeshCpuGeometry(Primitive.MeshId) : nullptr;

	// ── 1) The Cluster-LOD path (the historical one), unless this mesh is already decided otherwise ───
	if (!IsWholeMesh(Primitive.MeshId))
	{
		const Maho::FGPUDrivenNanoMeshHandle Handle = ResolveNanoMesh(Primitive.MeshId);

		// ── Plan B: 1 object = 1 instance ─────────────────────────────────────────────────────────
		//
		// This is the UE 5.6 Nanite data shape (`NANITE_UE56_DISTILL.md` §6.4): a NanoMesh object is
		// published as ONE 112 B instance carrying its exact world bound, and the GPU expands the
		// visible clusters through the bounded BFS. The old path expanded one CPU instance PER CLUSTER
		// (~130 per object here), which is what turned ~11k objects into >1.4M records and forced the
		// `KProjectGPUDrivenInstances` demotion cliff.
		//
		// The path is gated on BOTH sides on purpose: the caller's A/B switch
		// (`IsNanoObjectQueueEnabled`) AND a valid handle. With the switch off, the historical
		// `AppendNanoMeshInstances` expansion below runs unchanged, which is the regression contract.
		if (Handle.IsValid() && Driven->IsNanoObjectQueueEnabled())
		{
			Template.bNanoObject = true;
			Template.NanoHandle  = Handle;
			Template.MeshId      = Handle.FirstRangeId;
			// The object's exact world bound: the GPU's root-node frustum / HZB test uses it, and a
			// bound that only covers the pivot would cull a building whose origin is a corner.
			if (Geometry != nullptr)
			{
				MakeInstanceBounds(Primitive, *Geometry, Template);
			}
			else
			{
				Template.BoundsRadius = (std::max)(Template.BoundsRadius,
					0.5f * MaxBasisLength(Primitive.ObjectMatrix));
			}
			Out.push_back(Template);
			return;
		}

		// THE ZERO-TRUNCATION GUARD. A cluster DAG expands to ONE INSTANCE PER CLUSTER and a single
		// industrial mesh can own 10k of them, so publishing them all is exactly how 60% of a factory
		// level ended up past the end of the GPU scene table. A mesh whose expansion would not fit the
		// REMAINING budget is DEMOTED to the whole-mesh path (1 instance) instead of pushing the tail of
		// the level off the table: nothing is dropped, the mesh simply draws as one hardware-rasterised
		// range instead of a cluster DAG.
		const bool bFits = Handle.IsValid()
			&& static_cast<std::size_t>(Handle.ClusterCount) <= InstanceBudget;
		if (bFits)
		{
			Driven->AppendNanoMeshInstances(Handle, Template, Out);
			return;
		}
		if (Handle.IsValid())
		{
			ForceWholeMesh(Primitive.MeshId);
		}
	}

	// ── 2) The WHOLE-MESH path: the REAL mesh, one range, one instance ─────────────────────────────────
	const std::uint32_t RangeId = ResolveWholeMesh(Primitive.MeshId);
	if (RangeId != Maho::KGPUDrivenInvalidMeshId && Geometry != nullptr)
	{
		Template.MeshId = RangeId;
		MakeInstanceBounds(Primitive, *Geometry, Template);
		Out.push_back(Template);
		bOutUsedWhole = true;
		return;
	}

	// ── 3) The LAST resort: a `MeshId` NOTHING knows (no cluster DAG and no CPU geometry) ──────────────
	// Drawn as the neutral unit cube so the object is visible instead of vanishing. This is the only way
	// a cube can ever reach a frame, and it needs a `MeshId` the kit never uploaded at all.
	const std::uint32_t Fallback = ResolveFallbackMesh();
	if (Fallback == Maho::KGPUDrivenInvalidMeshId)
	{
		return;
	}
	Template.MeshId = Fallback;
	// The cube's half-DIAGONAL times the transform's own scale: a bound that ignores the scale culls a
	// 10x prop while it still covers the screen (and over-bounds a shrunk one).
	Template.BoundsRadius = 0.87f * MaxBasisLength(Primitive.ObjectMatrix);
	Out.push_back(Template);
	bOutUsedFallback = true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave B2b-2 / W4: the DYNAMIC SKINNED MESH producer (now a REAL GPU compute producer)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// §10.1's design decision is the whole reason this block exists and this shape: `GPUDriven`'s vertex
// pool is a per-mesh quantized window and its draw stage cannot tell where a vertex came from, so "a
// skinned mesh" IS "a mesh whose vertex window is rewritten every frame".
//
// WHO rewrites it (Wave B2b / W4 rewrote this half): the ENGINE's `FGpuSkinningContext`
// (`Render/GpuSkinning.h`) -- one compute dispatch that skins the static bind-pose stream with this
// frame's palette and the previous frame's -- followed by `GPUDriven.PackSkinnedPool`, which quantizes
// the 64 B `FGpuSkinnedVertex` output into this mesh's pool window on the GPU. The CPU never skins a
// vertex and never stages a vertex upload on the frame path, which is the R16 contract this replaces:
// the CPU producer (`ISkeletalRuntime::EvaluateSkinnedVertices` + `UpdateMeshVertices`) is still shipped
// as the reference implementation the sandbox grades the kernel against, but this frame path no longer
// calls either of them.
//
// The three CPU-side writes a steady-state character still costs are:
//   1. `UploadBones` -- a `memcpy` into a persistently mapped `CpuToGpu` palette (0 blocking uploads);
//   2. one entry in this frame's pending-skin list (a struct append);
//   3. one `EnqueueSkinnedPoolPack` (a validated push into a frame-local queue).
//
// The asset's STATIC half (UV0 / index buffer / bind AABB / the 80 B source vertices / the tangent basis)
// is read from `ISkeletalRuntime::GetMeshDrawData` -- the component that owns the asset -- and only on the
// frame the window is registered. There is no scene-environment table and no per-instance copy of it in
// this renderer.

void FSceneRendererModule::AppendSkeletalInstance(const Maho::FRenderPrimitive& Primitive,
	Maho::FGPUDrivenInstanceDesc& Template, std::vector<Maho::FGPUDrivenInstanceDesc>& Out,
	bool& bOutUsedSkeletal, std::size_t FrameSlot)
{
	bOutUsedSkeletal = true;

	const Maho::FSkeletalInstanceHandle Handle{ Primitive.SkinnedInstanceIndex,
		Primitive.SkinnedInstanceGeneration };
	Maho::ISkeletalRuntime* const Runtime = Maho::GetSkeletalRuntime();
	if (Runtime == nullptr || Driven == nullptr || RHI == nullptr || Render == nullptr || !Handle.IsValid())
	{
		// No producer / no consumer: the primitive is SKIPPED (never drawn as a cube -- an untextured
		// stand-in where a character should be reads as real geometry and hides the missing plugin).
		if (!bSkeletalNoRuntimeLogged)
		{
			bSkeletalNoRuntimeLogged = true;
			MAHO_LOG_WARN("SceneRenderer",
				"skinned primitive published (instance {}:{}) but no ISkeletalRuntime / IGPUDrivenService "
				"answered, or the renderer has no device: every skinned primitive is skipped this frame "
				"(no cube fallback)",
				Handle.Index, Handle.Generation);
		}
		return;
	}

	// ── 1) this frame's pose ─────────────────────────────────────────────────────────────────────────
	Maho::FSkeletalInstanceView View{};
	if (!Runtime->GetInstanceView(Handle, View) || !View.bPoseValid)
	{
		// "The instance is gone" and "the pose is not this frame's yet" are both a SKIP, not a fallback:
		// one frame of a missing character is honest, a T-pose (or last frame's pose at this frame's
		// camera) is a lie the picture cannot reveal.
		return;
	}

	const std::uint64_t Key      = SkeletalInstanceKey(Handle.Index, Handle.Generation);
	auto                EntryIt  = DynamicSkinnedMeshes.find(Key);
	if (EntryIt == DynamicSkinnedMeshes.end())
	{
		// ── 2a) FIRST frame of this instance: build the GPU skinner + register the dynamic window ────
		//
		// The mesh's STATIC topology comes from the runtime that owns the asset (its deep copy, its own
		// validation), not from the world's scene environment: a renderer has no business reading mesh
		// author data out of a snapshot it does not own (`ISkeletalRuntime::GetMeshDrawData`).
		Maho::ISkeletalRuntime::FSkeletalMeshDrawData DrawData{};
		if (!Runtime->GetMeshDrawData(Handle, DrawData))
		{
			if (!bSkeletalNoSourceLogged)
			{
				bSkeletalNoSourceLogged = true;
				MAHO_LOG_WARN("SceneRenderer",
					"skinned instance {}:{} has no mesh draw data in its skeletal runtime: the dynamic "
					"mesh cannot be registered without its index buffer / UV stream",
					Handle.Index, Handle.Generation);
			}
			return;
		}

		// The stream is exactly the asset's: `UV0.size()` IS the vertex count (one entry per vertex, no
		// padding -- a vertex nobody indexes would make the registered mesh disagree with the asset), and
		// the two GPU streams `GetMeshDrawData` publishes are parallel to it by construction.
		const std::size_t VertexCount = DrawData.UV0.size();
		const std::uint32_t BoneCount = static_cast<std::uint32_t>(View.SkinningMatrices.size());
		if (VertexCount == 0u || DrawData.Indices.empty()
			|| DrawData.GpuSourceVertices.size() != VertexCount
			|| DrawData.BindTangents.size() != VertexCount || BoneCount == 0u
			|| BoneCount > Maho::KGpuSkinMaxBones)
		{
			if (!bSkeletalNoSourceLogged)
			{
				bSkeletalNoSourceLogged = true;
				MAHO_LOG_WARN("SceneRenderer",
					"skinned instance {}:{} has an unusable draw stream ({} vertices / {} GPU source "
					"vertices / {} tangents / {} bones): every skinned primitive is skipped",
					Handle.Index, Handle.Generation, VertexCount, DrawData.GpuSourceVertices.size(),
					DrawData.BindTangents.size(), BoneCount);
			}
			return;
		}

		// The registration stream is the BIND POSE. It is a legal pose inside the declared volume (see
		// below), so bootstrapping the window needs NO CPU skinning: the very first frame's
		// `GPUDriven.PackSkinnedPool` overwrites the whole window with the real pose before any draw reads
		// it, and these two arrays are released as soon as `RegisterMesh` returns.
		std::vector<Maho::FVec3> BindPositions(VertexCount);
		std::vector<Maho::FVec3> BindNormals(VertexCount);
		for (std::size_t Index = 0; Index < VertexCount; ++Index)
		{
			BindPositions[Index] = DrawData.GpuSourceVertices[Index].Position;
			BindNormals[Index]   = DrawData.GpuSourceVertices[Index].Normal;
		}

		// The DECLARED quantization volume (§11.3): the BIND AABB, folded with the bind-pose stream so the
		// declaration is true for the bytes that accompany it, then grown per axis by
		// `max(0.5 m, 0.25 * extent)`.
		//
		// WHY it is grown: the 16-bit quantization volume is frozen at registration, so a limb that leaves
		// the box would be CLAMPED into it (a character visibly flattened mid-animation). A quarter of the
		// bind extent -- with a 0.5 m floor so a thin mesh (a flag, a wing) still has room to swing --
		// is the P0 approximation of the skeleton-reach box. `RegisterMesh` REFUSES a box that does not
		// contain the stream instead of clamping, so the declaration can never silently disagree.
		Maho::FVec3 Min = DrawData.BoundsMin;
		Maho::FVec3 Max = DrawData.BoundsMax;
		for (std::size_t Index = 0; Index < VertexCount; ++Index)
		{
			const Maho::FVec3& Position = BindPositions[Index];
			Min = Maho::FVec3{ (std::min)(Min.X, Position.X), (std::min)(Min.Y, Position.Y),
				(std::min)(Min.Z, Position.Z) };
			Max = Maho::FVec3{ (std::max)(Max.X, Position.X), (std::max)(Max.Y, Position.Y),
				(std::max)(Max.Z, Position.Z) };
		}
		const auto ExpandAxis = [](float Extent)
		{
			return (std::max)(0.5f, 0.25f * (std::max)(Extent, 0.0f));
		};
		const Maho::FVec3 Expand{ ExpandAxis(Max.X - Min.X), ExpandAxis(Max.Y - Min.Y),
			ExpandAxis(Max.Z - Min.Z) };
		const Maho::FVec3 BoxMin{ Min.X - Expand.X, Min.Y - Expand.Y, Min.Z - Expand.Z };
		const Maho::FVec3 BoxMax{ Max.X + Expand.X, Max.Y + Expand.Y, Max.Z + Expand.Z };

		// The GPU skinner: one context per character. `Initialize` acquires `Render.GpuSkinCompute` by
		// program id (never a `.lib`) and creates its four SSBOs and its pipeline; the source stream is the
		// ONE `GpuOnly` upload this character will ever perform, and the two palettes are `CpuToGpu` --
		// i.e. the per-frame `UploadBones` below is a memcpy and is NOT a blocking upload.
		std::unique_ptr<Maho::FGpuSkinningContext> Context = std::make_unique<Maho::FGpuSkinningContext>();
		Maho::FGpuSkinningContextDesc ContextDesc{};
		ContextDesc.MaxVertexCount = static_cast<std::uint32_t>(VertexCount);
		ContextDesc.MaxBoneCount   = BoneCount;
		ContextDesc.DebugName      = "SceneRenderer.GpuSkin";
		if (!Context->Initialize(*RHI, *Render, ContextDesc))
		{
			if (!bSkeletalRegisterFailedLogged)
			{
				bSkeletalRegisterFailedLogged = true;
				MAHO_LOG_WARN("SceneRenderer",
					"skinned instance {}:{} could not create its GPU skinning context ({} vertices / {} "
					"bones): every skinned primitive is skipped this frame",
					Handle.Index, Handle.Generation, VertexCount, BoneCount);
			}
			return;
		}
		if (!Context->UploadSourceVertices(DrawData.GpuSourceVertices))
		{
			if (!bSkeletalRegisterFailedLogged)
			{
				bSkeletalRegisterFailedLogged = true;
				MAHO_LOG_WARN("SceneRenderer",
					"skinned instance {}:{} could not upload its {} bind-pose source vertices; every "
					"skinned primitive is skipped this frame",
					Handle.Index, Handle.Generation, VertexCount);
			}
			// The handles this context created belong to the DEVICE, not to a failed entry: hand them back
			// now (the destructor would also, but this is the point where the failure is provable).
			Context->Release();
			return;
		}

		Maho::FGPUDrivenMeshDesc Desc{};
		Desc.Positions = std::span<const Maho::FVec3>(BindPositions);
		Desc.Normals   = std::span<const Maho::FVec3>(BindNormals);
		// The asset's own UV / index / tangent streams, straight out of the runtime's copy: no re-pack, no
		// padding. The tangent stream is what keeps the tangent basis of a deformed limb correct instead of
		// falling back to a screen-space derivative frame.
		Desc.UV0       = DrawData.UV0;
		Desc.Tangents  = DrawData.BindTangents;
		Desc.Indices   = DrawData.Indices;
		// The volume is DECLARED, not derived: `Positions` holds the bind pose, which is the wrong frame
		// for a box that has to survive every later pose (see `FGPUDrivenMeshDesc`).
		Desc.bHasExplicitBounds = true;
		Desc.BoundsMin          = BoxMin;
		Desc.BoundsMax          = BoxMax;
		Desc.DebugName          = "SceneRenderer.DynamicSkinned";
		const std::uint32_t MeshId = Driven->RegisterMesh(Desc);
		if (MeshId == Maho::KGPUDrivenInvalidMeshId)
		{
			if (!bSkeletalRegisterFailedLogged)
			{
				bSkeletalRegisterFailedLogged = true;
				MAHO_LOG_WARN("SceneRenderer",
					"skinned instance {}:{} could not register its dynamic mesh ({} vertices / {} "
					"indices): every skinned primitive is skipped this frame",
					Handle.Index, Handle.Generation, VertexCount, DrawData.Indices.size());
			}
			Context->Release();
			return;
		}

		FDynamicSkinnedMesh Fresh;
		Fresh.MeshId             = MeshId;
		Fresh.BoneMatrixRevision = View.BoneMatrixRevision;
		Fresh.BoxMin             = BoxMin;
		Fresh.BoxMax             = BoxMax;
		Fresh.VertexCount        = VertexCount;
		Fresh.BoneCount          = BoneCount;
		Fresh.SkinningContext    = std::move(Context);
		Fresh.bNeedsFirstSkin    = true;
		EntryIt = DynamicSkinnedMeshes.emplace(Key, std::move(Fresh)).first;

		if (!bSkeletalHandoffLogged)
		{
			[[maybe_unused]] const FDynamicSkinnedMesh& Registered = EntryIt->second;
			bSkeletalHandoffLogged = true;
			MAHO_LOG_WARN("SceneRenderer",
				"GPU-skinned dynamic mesh registered (instance {}:{}): {} vertices / {} bones, box "
				"({}, {}, {})..({}, {}, {}); source stream uploaded once, poses now cost one CpuToGpu "
				"palette memcpy + one compute dispatch",
				Handle.Index, Handle.Generation, Registered.VertexCount, Registered.BoneCount,
				static_cast<double>(Registered.BoxMin.X), static_cast<double>(Registered.BoxMin.Y),
				static_cast<double>(Registered.BoxMin.Z), static_cast<double>(Registered.BoxMax.X),
				static_cast<double>(Registered.BoxMax.Y), static_cast<double>(Registered.BoxMax.Z));
		}
	}

	// ── 2b) re-skin ONLY when the pose really moved (the first skin always runs) ──────────────────────
	FDynamicSkinnedMesh& Entry = EntryIt->second;
	const bool bNeedsSkin =
		Entry.bNeedsFirstSkin || (View.BoneMatrixRevision != Entry.BoneMatrixRevision);
	if (bNeedsSkin)
	{
		if (Entry.SkinningContext == nullptr)
		{
			return;
		}
		// ZERO blocking uploads: BOTH palettes are `CpuToGpu` (persistently mapped), so this is a memcpy
		// plus a flush. `View.PreviousSkinningMatrices` is EMPTY before the instance's second tick, which
		// the mechanism documents as "reuse current" (a zero motion vector instead of a fabricated one).
		//
		// The palette RING (`Render/GpuSkinning.h`): the write targets THIS frame's ring slot, i.e. the slot
		// whose fence `IRHI::BeginFrameSlot` just waited. With `FramesInFlight >= 2` that is what removes
		// the multi-frame race the pre-ring code had -- frame N+1 writes its OWN pair, so frame N's
		// still-in-flight dispatch keeps reading the palette it was recorded with.
		if (!Entry.SkinningContext->UploadBonesForSlot(View.SkinningMatrices,
				View.PreviousSkinningMatrices, static_cast<std::uint32_t>(View.FrameNumber), FrameSlot))
		{
			if (!bSkeletalUpdateFailedLogged)
			{
				bSkeletalUpdateFailedLogged = true;
				MAHO_LOG_WARN("SceneRenderer",
					"skinned instance {}:{} could not upload its bone palette ({} bones, context sized for "
					"{}): every skinned primitive is skipped from here on",
					Handle.Index, Handle.Generation, View.SkinningMatrices.size(), Entry.BoneCount);
			}
			return;
		}

		const Maho::FRHIBufferHandle SkinnedVertices = Entry.SkinningContext->GetSkinnedVertexBuffer();
		const std::uint32_t           VertexCount =
			static_cast<std::uint32_t>(Entry.VertexCount);
		// The GPUDriven half of the hand-off: the pack kernel quantizes `SkinnedVertices` into this mesh's
		// pool window inside a frame-graph compute pass that the plugin records AFTER its `Prepare` hooks
		// (i.e. after THIS frame's skinning dispatch) and BEFORE any view culls or draws.
		if (!Driven->EnqueueSkinnedPoolPack(Entry.MeshId, SkinnedVertices, VertexCount))
		{
			if (!bSkeletalUpdateFailedLogged)
			{
				bSkeletalUpdateFailedLogged = true;
				MAHO_LOG_WARN("SceneRenderer",
					"skinned instance {}:{} could not enqueue its pool pack (mesh {} / {} vertices): every "
					"skinned primitive is skipped from here on",
					Handle.Index, Handle.Generation, Entry.MeshId, VertexCount);
			}
			return;
		}

		// The skinning dispatch this frame's `Prepare` pass must record. Only queued once the pack really
		// accepted the entry, so a refused pack can never leave a skinned buffer nobody consumes.
		FPendingGpuSkinDispatch Pending{};
		Pending.Context             = Entry.SkinningContext.get();
		Pending.SkinnedVertexBuffer = SkinnedVertices;
		Pending.VertexCount         = VertexCount;
		// The SAME slot this frame's palette was uploaded into: the `Prepare` pass hands it to
		// `RecordDispatchForSlot`, so the dispatch reads the palette bytes this frame wrote.
		Pending.Slot                = FrameSlot;
		PendingGpuSkinDispatches.push_back(Pending);

		Entry.BoneMatrixRevision = View.BoneMatrixRevision;
		Entry.bNeedsFirstSkin    = false;
	}

	// ── 3) submit the instance ──────────────────────────────────────────────────────────────────────
	// `Template.Model` / `Tint` / `Bucket` / `MaterialId` / `UserData` were already set by the caller with
	// the same rules every other primitive follows; only the GEOMETRY and its cull bound are ours.
	Template.MeshId = Entry.MeshId;

	// The cull bound: the registration box is a conservative superset of any pose inside it, so a
	// character can never be culled while it is on screen (and its pivot does not matter).
	const Maho::FVec3 LocalCenter{ (Entry.BoxMin.X + Entry.BoxMax.X) * 0.5f,
		(Entry.BoxMin.Y + Entry.BoxMax.Y) * 0.5f, (Entry.BoxMin.Z + Entry.BoxMax.Z) * 0.5f };
	const Maho::FVec3 LocalExtent{ Entry.BoxMax.X - Entry.BoxMin.X,
		Entry.BoxMax.Y - Entry.BoxMin.Y, Entry.BoxMax.Z - Entry.BoxMin.Z };
	const Maho::FVec4 WorldCenter = Primitive.ObjectMatrix * Maho::FVec4{ LocalCenter.X,
		LocalCenter.Y, LocalCenter.Z, 1.0f };
	Template.BoundsCenter = Maho::FVec3{ WorldCenter.X, WorldCenter.Y, WorldCenter.Z };
	Template.BoundsRadius = (std::max)(0.5f * LocalExtent.Length() * MaxBasisLength(Primitive.ObjectMatrix),
		0.1f);
	Out.push_back(Template);
}

void FSceneRendererModule::PruneDynamicSkinnedMeshes(const std::unordered_set<std::uint64_t>& LiveKeys)
{
	for (auto It = DynamicSkinnedMeshes.begin(); It != DynamicSkinnedMeshes.end();)
	{
		if (LiveKeys.find(It->first) != LiveKeys.end())
		{
			++It;
			continue;
		}
		// The GPU skinning context's buffers and pipeline belong to the DEVICE: they are handed back FIRST
		// (R14: 0 leaked GPU handles), then the pool window goes back to the plugin. Releasing the window
		// first would still be correct, but the two orders differ in one observable: a context released
		// after its window could outlive the frame that drew it by one submission.
		if (It->second.SkinningContext != nullptr)
		{
			It->second.SkinningContext->Release();
		}
		// The window belongs to this feature and nothing else will ever free it: a hidden / destroyed
		// character must hand it back, or the pool grows by one window per character lifetime.
		if (Driven != nullptr && It->second.MeshId != Maho::KGPUDrivenInvalidMeshId)
		{
			(void)Driven->UnregisterMesh(It->second.MeshId);
		}
		It = DynamicSkinnedMeshes.erase(It);
	}
}

std::uint32_t FSceneRendererModule::ResolveFallbackMesh()
{
	if (bFallbackRegistered)
	{
		return FallbackMeshId;
	}
	if (Driven == nullptr)
	{
		return Maho::KGPUDrivenInvalidMeshId;
	}

	// The one remaining hand-written mesh: the neutral stand-in for a `MeshId` whose Cluster-LOD asset
	// does not exist. It is NOT the scene's geometry any more -- every real mesh goes through NanoMesh --
	// it only guarantees that an object the renderer knows about is never silently dropped.
	static const Maho::FVec3 CubePositions[8] = {
		{ -0.5f, -0.5f, -0.5f }, { 0.5f, -0.5f, -0.5f }, { 0.5f, 0.5f, -0.5f }, { -0.5f, 0.5f, -0.5f },
		{ -0.5f, -0.5f, 0.5f }, { 0.5f, -0.5f, 0.5f }, { 0.5f, 0.5f, 0.5f }, { -0.5f, 0.5f, 0.5f } };
	static const Maho::FVec3 CubeNormals[8] = {
		{ 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f, -1.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f },
		{ -1.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f } };
	static const Maho::FVec2 CubeUVs[8] = {
		{ 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f },
		{ 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f } };
	static const std::uint32_t CubeIndices[36] = {
		0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6, 0, 4, 5, 0, 5, 1,
		3, 2, 6, 3, 6, 7, 0, 3, 7, 0, 7, 4, 1, 5, 6, 1, 6, 2 };

	Maho::FGPUDrivenMeshDesc MeshDesc{};
	MeshDesc.Positions = std::span<const Maho::FVec3>(CubePositions, 8);
	MeshDesc.Normals   = std::span<const Maho::FVec3>(CubeNormals, 8);
	MeshDesc.UV0       = std::span<const Maho::FVec2>(CubeUVs, 8);
	MeshDesc.Indices   = std::span<const std::uint32_t>(CubeIndices, 36);
	MeshDesc.DebugName = "SceneRenderer.FallbackCube";
	FallbackMeshId     = Driven->RegisterMesh(MeshDesc);
	if (FallbackMeshId == Maho::KGPUDrivenInvalidMeshId)
	{
		return Maho::KGPUDrivenInvalidMeshId;
	}
	bFallbackRegistered = true;
	return FallbackMeshId;
}

std::uint32_t FSceneRendererModule::ResolveMaterial(Maho::FRHITextureHandle Albedo)
{
	// `0` is the plugin's built-in default material: a white, untextured surface. It is exactly what a
	// primitive without an albedo map needs, and it keeps the tint path (`Template.Tint`) intact.
	if (Materials == nullptr || !Albedo.IsValid())
	{
		return 0u;
	}

	const std::uint64_t Key = TextureCacheKey(Albedo);
	if (const auto Existing = TextureMaterialCache.find(Key); Existing != TextureMaterialCache.end())
	{
		return Existing->second;
	}

	Maho::FGPUDrivenMaterialDesc Desc{};
	// WHITE base colour on purpose: the texture IS the albedo, and the per-object `Tint` multiplies on
	// top of it. Baking a colour into the material would make every object sharing the texture share
	// that colour too.
	Desc.BaseColor = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	Desc.Albedo    = Albedo;
	Desc.Sampler   = Maho::ERHISamplerType::LinearRepeatAniso;
	Desc.DebugName = "SceneRenderer.Albedo";
	const std::uint32_t MaterialId = Materials->RegisterMaterial(Desc);
	if (MaterialId == Maho::KGPUDrivenInvalidMaterialId)
	{
		return 0u;
	}
	TextureMaterialCache.emplace(Key, MaterialId);
	return MaterialId;
}

std::uint32_t FSceneRendererModule::ResolveSurfaceMaterial(const Maho::FRenderPrimitive& Primitive)
{
	if (Materials == nullptr)
	{
		return 0u;
	}

	FMaterialSurfaceKey Key{};
	Key.Albedo    = TextureCacheKey(Primitive.AlbedoTexture);
	Key.Normal    = TextureCacheKey(Primitive.NormalTexture);
	Key.Orm       = TextureCacheKey(Primitive.OrmTexture);
	Key.EmissiveMap = TextureCacheKey(Primitive.EmissiveTexture);
	Key.Roughness = Primitive.Roughness;
	Key.Metalness = Primitive.Metallic;
	Key.Emissive  = Primitive.EmissiveColor;
	// 3A-2: the shading-model surface is part of the IDENTITY, so two surfaces that differ only in their
	// model / tint / tiling become two registry entries instead of one object silently wearing another's
	// shading. The ordinals are clamped to the ABI's closed set here, at the ONE boundary where a
	// game-side `uint32` becomes a `GPUDriven` enum.
	// Gap #1 / 1.1: the ordinals are `Maho::EShadingModelType` (the `Plugins/Rendering/Material` authority), which
	// `EGPUDrivenShadingModelType` mirrors 1:1 and `Plugins/Rendering/GPUDriven/Private/GPUDrivenMaterialBridge.h` pins
	// with a `static_assert` on both sides. This block is the GAME-SIDE half of the same contract: the
	// component and the primitive publish a plain `uint32`, so the numbers they carry have to be these.
	static_assert(static_cast<std::uint32_t>(Maho::EGPUDrivenShadingModelType::DefaultLit) == 0u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenShadingModelType::StylizedToon) == 1u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenShadingModelType::SubsurfaceFoliage) == 2u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenShadingModelType::WaterOptical) == 3u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenShadingModelType::TranslucentGlass) == 4u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenShadingModelType::Unlit) == 5u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenShadingModelType::CustomLighting) == 6u,
		"`FMeshRenderComponent` / `FRenderPrimitive` carry the shading model as a plain `uint32` ordinal "
		"(they must not include a render plugin's header): this is the ONE place that asserts the numbers "
		"still agree with `EGPUDrivenShadingModelType` / `Maho::EShadingModelType`");
	static_assert(static_cast<std::uint32_t>(Maho::EGPUDrivenBlendModeType::Opaque) == 0u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenBlendModeType::Masked) == 1u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenBlendModeType::Translucent) == 2u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenBlendModeType::Additive) == 3u
			&& static_cast<std::uint32_t>(Maho::EGPUDrivenBlendModeType::PremultipliedAlpha) == 4u,
		"the blend-mode ordinals `FRenderPrimitive::BlendModeType` publishes must stay `Opaque/Masked/"
		"Translucent/Additive/PremultipliedAlpha` == 0/1/2/3/4");
	Key.ShadingModel           = (std::min)(Primitive.ShadingModelType, Maho::KGPUDrivenShadingModelCount - 1u);
	Key.BlendMode              = (std::min)(Primitive.BlendModeType, Maho::KGPUDrivenBlendModeCount - 1u);
	Key.AlphaCutoff            = (std::min)((std::max)(Primitive.AlphaCutoff, 0.0f), 1.0f);
	Key.ShadowTint             = Primitive.ShadowTint;
	Key.DirectLightScale       = Primitive.DirectLightScale;
	Key.ShadowDirectLightScale = Primitive.ShadowDirectLightScale;
	Key.ToonRampHardness       = Primitive.ToonRampHardness;
	Key.UvTiling               = Primitive.UvTiling;
	Key.AlbedoSrgb             = Primitive.bAlbedoSrgb;
	Key.EmissiveSrgb           = Primitive.bEmissiveSrgb;
	Key.TwoSided               = Primitive.bTwoSided;
	// Gap #1 / 1.3: the packed engine-material instance identity travels with the surface.
	Key.MaterialInstanceId     = Primitive.PrimaryMaterialInstanceId;
	// ── Wave 2 / E3: the TOON RAMP LUT + the GENERIC VERTEX-SLOT bindings ───────────────────────────
	//
	// All five are part of the surface's IDENTITY, not decoration: the ramp LUT is a texture whose sampled
	// colour IS the stylised ramp (two LUTs must shade differently), and the three slot bindings decide
	// whether `COLOR_0` tints the albedo at all. Leaving them out of the key would merge a MahoStudio
	// material that refuses the tint (`VertexTintSlot == 0xFF`) with a legacy one that wants it, and the
	// ordered map would hand one of the two the other's record.
	Key.RampTextureKey         = TextureCacheKey(Primitive.RampTexture);
	Key.RampSrgb               = Primitive.bRampSrgb;
	Key.VertexTintSlot         = Primitive.VertexTintSlot;
	Key.TangentSlot            = Primitive.TangentSlot;
	Key.OutlineNormalSlot      = Primitive.OutlineNormalSlot;

	if (const auto Existing = SurfaceMaterialCache.find(Key); Existing != SurfaceMaterialCache.end())
	{
		return Existing->second;
	}

	Maho::FGPUDrivenMaterialDesc Desc{};
	// WHITE base colour: the albedo (texture or the 1x1 white fallback) IS the surface colour, and the
	// per-object `Tint` multiplies on top. Baking a colour in would make every object sharing the surface
	// share that colour too.
	Desc.BaseColor     = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	Desc.Albedo        = Primitive.AlbedoTexture;
	Desc.NormalTexture = Primitive.NormalTexture;
	Desc.OrmTexture    = Primitive.OrmTexture;
	// 3A-3 / F3: the FOURTH surface map. `Primitive.EmissiveColor.w` is the manifest's `emissiveIntensity`
	// (the importer resolves the default to `1.0`), and `rgb` is the tint a non-zero factor authored.
	Desc.EmissiveTexture = Primitive.EmissiveTexture;
	Desc.Roughness     = (std::max)(Primitive.Roughness, 0.04f);
	Desc.Metalness     = (std::min)((std::max)(Primitive.Metallic, 0.0f), 1.0f);
	Desc.Emissive      = Primitive.EmissiveColor;
	Desc.Sampler       = Maho::ERHISamplerType::LinearRepeatAniso;
	Desc.DebugName     = "SceneRenderer.Surface";
	// 3A-2: the shading-model surface, straight from the primitive's (already clamped) columns.
	Desc.ShadingModelType       = static_cast<Maho::EGPUDrivenShadingModelType>(Key.ShadingModel);
	Desc.BlendModeType          = static_cast<Maho::EGPUDrivenBlendModeType>(Key.BlendMode);
	Desc.AlphaCutoff            = Key.AlphaCutoff;
	Desc.ShadowTint             = Key.ShadowTint;
	Desc.DirectLightScale       = Key.DirectLightScale;
	Desc.ShadowDirectLightScale = Key.ShadowDirectLightScale;
	Desc.ToonRampHardness       = Key.ToonRampHardness;
	Desc.UvTiling               = Key.UvTiling;
	// Gap #1 / 1.2: the sRGB transfer flags + the two-sided bit reach the material record. The renderer's
	// fragment stage skips its own `pow(2.2)` where the SAMPLER already decoded, and flips the world normal on
	// a back face of a two-sided surface.
	Desc.bAlbedoSrgb            = Key.AlbedoSrgb;
	Desc.bEmissiveSrgb          = Key.EmissiveSrgb;
	Desc.bTwoSided              = Key.TwoSided;
	// ── Wave 2 / E3: the toon ramp LUT + the slot bindings reach the GPU material record ─────────────
	//
	// `Desc.VertexTintSlot` is the ONE field that ends the "every surface is dyed by its own COLOR_0
	// semantic mask" defect: `0xFF` makes `RegisterMaterial` set `KMaterialFlagIgnoreVertexColor`, and the
	// fragment stage then multiplies the identity instead of the interpolated vertex colour. The ramp's
	// bindless slot travels as `AuxExtra.x`; an unauthored (`0xFF`) binding keeps the analytic
	// `smoothstep(-0.08, 0.22, NdotL)` banding byte for byte.
	Desc.RampTexture            = Primitive.RampTexture;
	Desc.bRampSrgb              = Key.RampSrgb;
	Desc.VertexTintSlot         = Key.VertexTintSlot;
	Desc.TangentSlot            = Key.TangentSlot;
	Desc.OutlineNormalSlot      = Key.OutlineNormalSlot;
	// ── Gap #1 / 1.3: the REAL engine-material binding ────────────────────────────────────────────────
	//
	// `Key.MaterialInstanceId` is `PackMaterialInstanceId(Index, Generation)` of the `.mmatinst` the importer
	// registered with `IMaterialService` (`0` when the plugin is absent or the bundle shipped no instance).
	// Unpacking it here and asking the service for the SHADING BIN is what turns "the material plugin is
	// installed" into "the GPU record names the engine material that shades this surface".
	//
	// A stale / never-created handle answers `0xFFFFFFFF` from `GetInstanceIndex`, which is normalised to `0`
	// (`FGPUDrivenMaterialDesc` documents `0` as "unbound"): a sentinel that reached the GPU record would read
	// as a huge index, and a consumer would resolve a parameter block that does not exist.
	Maho::IMaterialService* const MaterialBinding = Maho::GetMaterialService();
	if (MaterialBinding != nullptr && Key.MaterialInstanceId != 0u)
	{
		Maho::FMaterialInstanceHandle InstanceHandle;
		InstanceHandle.Index      = Key.MaterialInstanceId & 0xFFFFu;
		InstanceHandle.Generation = Key.MaterialInstanceId >> 16u;
		if (InstanceHandle.IsValid())
		{
			const std::uint32_t BoundIndex = MaterialBinding->GetInstanceIndex(InstanceHandle);
			if (BoundIndex != 0xFFFFFFFFu)
			{
				Desc.MaterialInstanceIndex      = BoundIndex;
				Desc.MaterialInstanceGeneration = InstanceHandle.Generation;
				Desc.ShadingBinId               = MaterialBinding->GetShadingBinId(InstanceHandle);
			}
		}
	}
	const std::uint32_t MaterialId = Materials->RegisterMaterial(Desc);
	if (MaterialId == Maho::KGPUDrivenInvalidMaterialId)
	{
		return 0u;
	}
	SurfaceMaterialCache.emplace(Key, MaterialId);
	return MaterialId;
}

bool FSceneRendererModule::PublishInstances(const Maho::FRenderSceneSnapshot& Snapshot,
	std::size_t FrameSlot)
{
	if (Driven == nullptr)
	{
		return false;
	}

	// Wave B2b / W4: this call IS the frame's `Gather` body, so the list of characters the `Prepare` pass
	// will skin is reset HERE -- once per frame, before any primitive is walked. Without it a frame that
	// never reached `Prepare` (the plugin had no work to record) would leave its entries queued, and the
	// NEXT frame's pass would then dispatch a pose whose palette has already been overwritten.
	PendingGpuSkinDispatches.clear();

	// Stage 3: the PHYSICAL surface path is taken only while the 3A HDR pipeline is on. With it off the
	// material key stays the albedo alone and a textureless primitive keeps material `0`, which is what makes
	// the default frame byte-for-byte the pre-3A one.
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const bool bPhysicalSurface = (Kit != nullptr) && Kit->IsHdrPipelineEnabled();

	// ── FAST INCREMENTAL PATH (O(primitives) instead of O(1.1M clusters) per frame!) ────────────
	//
	// In an industrial level with ~11k primitives expanding to 1.1M NanoMesh cluster instances,
	// rebuilding and diffing 1.1M cluster structs on the CPU every frame takes ~50-100 ms/frame.
	// When the primitive list length and HDR mode match last frame, compare raw POD `FRenderPrimitive`
	// bytes first (`memcmp`): unchanged static buildings cost 0 allocations and 0 cluster expansions;
	// only the 1-2 moving objects (player / beacon / script actor) re-expand their clusters and push
	// delta updates!
	if (bPhysicalSurface == bLastPhysicalSurface
		&& !LastPublishedInstances.empty()
		&& Snapshot.Primitives.size() == LastPublishedPrimitives.size()
		&& Snapshot.Primitives.size() == LastPrimitiveSpans.size())
	{
		bool bTopologyChanged = false;
		std::vector<Maho::FGPUDrivenInstanceUpdate> Updates;
		std::vector<Maho::FGPUDrivenInstanceDesc>   Scratch;
		// Wave B2b-2: the instances this frame really published (the prune's live set).
		std::unordered_set<std::uint64_t> LiveSkinnedKeys;
		for (std::size_t PrimIdx = 0; PrimIdx < Snapshot.Primitives.size(); ++PrimIdx)
		{
			const Maho::FRenderPrimitive& Current  = Snapshot.Primitives[PrimIdx];
			const Maho::FRenderPrimitive& Previous = LastPublishedPrimitives[PrimIdx];
			// ── Wave B2b-2: a SKINNED primitive is NEVER skipped by the byte comparison ──────────────
			//
			// Its own bytes are identical every frame (the transform does not move and the instance
			// identity does not change), yet the geometry behind them is a NEW pose -- so skipping it
			// would freeze the character at its first frame. It therefore always takes the full expansion
			// path, which is what runs the pose evaluation and the dynamic-window upload. The instance
			// descriptor it produces is still compared with `SameInstance`, so a frame whose pose did not
			// move costs zero GPU updates.
			const bool bSkinned = (Current.SkinnedInstanceIndex != 0u);
			if (!bSkinned
				&& std::memcmp(&Current, &Previous, sizeof(Maho::FRenderPrimitive)) == 0)
			{
				continue;
			}
			if (Current.MeshId != Previous.MeshId)
			{
				bTopologyChanged = true;
				break;
			}
			Maho::FGPUDrivenInstanceDesc Template{};
			Template.Model        = Current.ObjectMatrix;
			Template.Tint         = Current.BaseColor;
			Template.Bucket       = BucketForBlendMode(Current.BlendModeType);
			// A per-object FADE (`BaseColor.W < 1`) has no material-level flag, so it is the one case that
			// overrides the blend-mode window. It always lands in the STRAIGHT-alpha window: a ghosted actor is
			// a transparency effect, never an additive one.
			if (Template.Bucket == 0u && IsTranslucentPrimitive(Current))
			{
				Template.Bucket = KTransparentBucket;
			}
			Template.UserData     = Current.EntityIndex;
			Template.MaterialId   = bPhysicalSurface ? ResolveSurfaceMaterial(Current)
													 : ResolveMaterial(Current.AlbedoTexture);
			Template.BoundsCenter = Maho::FVec3{ Current.ObjectMatrix.At(3, 0),
				Current.ObjectMatrix.At(3, 1), Current.ObjectMatrix.At(3, 2) };

			Scratch.clear();
			bool bUsedWhole    = false;
			bool bUsedFallback = false;
			bool bUsedSkeletal = false;
			AppendPrimitiveInstances(Current, Template, Scratch,
				static_cast<std::size_t>(KProjectGPUDrivenInstances), bUsedWhole, bUsedFallback,
				bUsedSkeletal, FrameSlot);
			if (bSkinned)
			{
				LiveSkinnedKeys.insert(SkeletalInstanceKey(Current.SkinnedInstanceIndex,
					Current.SkinnedInstanceGeneration));
			}
			const FPrimitiveClusterSpan Span = LastPrimitiveSpans[PrimIdx];
			if (Scratch.size() != Span.Count)
			{
				bTopologyChanged = true;
				break;
			}
			for (std::size_t Local = 0; Local < Scratch.size(); ++Local)
			{
				const std::size_t GlobalIndex = static_cast<std::size_t>(Span.Offset) + Local;
				if (!SameInstance(LastPublishedInstances[GlobalIndex], Scratch[Local]))
				{
					LastPublishedInstances[GlobalIndex] = Scratch[Local];
					Maho::FGPUDrivenInstanceUpdate Update{};
					Update.Index    = static_cast<std::uint32_t>(GlobalIndex);
					Update.Instance = Scratch[Local];
					Updates.push_back(Update);
				}
			}
			LastPublishedPrimitives[PrimIdx] = Current;
		}
		if (!bTopologyChanged)
		{
			if (!Updates.empty())
			{
				Driven->UpdateInstances(Updates);
			}
			// Wave B2b-2: every skinned instance the snapshot still publishes is live; a character that
			// went away (hidden / destroyed) releases its pool window here.
			PruneDynamicSkinnedMeshes(LiveSkinnedKeys);
			return true;
		}
	}

	std::vector<Maho::FGPUDrivenInstanceDesc> Instances;
	Instances.reserve(Snapshot.Primitives.size() * 4u);
	std::vector<FPrimitiveClusterSpan> PrimitiveSpans;
	PrimitiveSpans.reserve(Snapshot.Primitives.size());
	std::size_t NanoMeshObjects = 0;
	std::size_t WholeMeshObjects = 0;
	std::size_t FallbackObjects = 0;
	std::size_t SkinnedObjects = 0;
	// Wave B2b-2: the instances this frame really published (the prune's live set).
	std::unordered_set<std::uint64_t> LiveSkinnedKeys;

	for (const Maho::FRenderPrimitive& Primitive : Snapshot.Primitives)
	{
		const std::uint32_t SpanStart = static_cast<std::uint32_t>(Instances.size());
		Maho::FGPUDrivenInstanceDesc Template{};
		Template.Model        = Primitive.ObjectMatrix;
		Template.Tint         = Primitive.BaseColor;
		Template.Bucket       = BucketForBlendMode(Primitive.BlendModeType);
		// The per-object fade fallback (see the incremental path above): a primitive the material did not author
		// as blended but whose instance alpha was faded still belongs in the straight-alpha window.
		if (Template.Bucket == 0u && IsTranslucentPrimitive(Primitive))
		{
			Template.Bucket = KTransparentBucket;
		}
		Template.UserData     = Primitive.EntityIndex;
		Template.MaterialId   = bPhysicalSurface ? ResolveSurfaceMaterial(Primitive)
												: ResolveMaterial(Primitive.AlbedoTexture);
		// The bound of the object's REAL mesh, centred on the GEOMETRY (see `MakeInstanceBounds` for why
		// the model matrix's translation is not it). Every non-cluster path below keeps it; the cluster
		// path overrides it per cluster with the DAG's own exact sphere.
		Template.BoundsCenter = Maho::FVec3{ Primitive.ObjectMatrix.At(3, 0),
			Primitive.ObjectMatrix.At(3, 1), Primitive.ObjectMatrix.At(3, 2) };

		// THE REAL MESH: one instance per CLUSTER of the object's own Cluster-LOD asset (each carrying the
		// cluster's exact world-space bound), OR one instance of the whole mesh when this object's mesh is
		// on that path. `AppendPrimitiveInstances` is the ONE place that decides, so a mesh can never be
		// drawn two ways in two frames.
		bool bUsedWhole    = false;
		bool bUsedFallback = false;
		bool bUsedSkeletal = false;
		const std::size_t Remaining = static_cast<std::size_t>(KProjectGPUDrivenInstances)
			- (std::min)(Instances.size(), static_cast<std::size_t>(KProjectGPUDrivenInstances));
		AppendPrimitiveInstances(Primitive, Template, Instances, Remaining, bUsedWhole, bUsedFallback,
			bUsedSkeletal, FrameSlot);
		if (bUsedSkeletal)
		{
			++SkinnedObjects;
			LiveSkinnedKeys.insert(SkeletalInstanceKey(Primitive.SkinnedInstanceIndex,
				Primitive.SkinnedInstanceGeneration));
		}
		NanoMeshObjects += (bUsedWhole || bUsedFallback || bUsedSkeletal) ? 0u : 1u;
		WholeMeshObjects += bUsedWhole ? 1u : 0u;
		FallbackObjects += bUsedFallback ? 1u : 0u;
		PrimitiveSpans.push_back(FPrimitiveClusterSpan{ SpanStart,
			static_cast<std::uint32_t>(Instances.size() - SpanStart) });
	}

	// Full publish (first frame or topology change).
	Driven->SetInstances(Instances);
	LastPublishedInstances  = std::move(Instances);
	LastPublishedPrimitives = Snapshot.Primitives;
	LastPrimitiveSpans      = std::move(PrimitiveSpans);
	bLastPhysicalSurface    = bPhysicalSurface;
	// AFTER the new instance list is live: the windows of characters that are no longer published are
	// handed back here (a released range is dead, so no surviving instance can be drawn against it).
	PruneDynamicSkinnedMeshes(LiveSkinnedKeys);

	if (!bGPUDrivenHandoffLogged && !LastPublishedInstances.empty())
	{
		bGPUDrivenHandoffLogged = true;
		MAHO_LOG_WARN("SceneRenderer",
			"GPU-Driven took the frame: {} objects as {} instances ({} cluster-DAG meshes, {} whole-mesh "
			"meshes, {} fallbacks, {} skinned); instance ceiling {}",
			Snapshot.Primitives.size(), LastPublishedInstances.size(), NanoMeshObjects, WholeMeshObjects,
			FallbackObjects, SkinnedObjects, KProjectGPUDrivenInstances);
	}
	else if (FallbackObjects > 0 && !bFallbackLogged)
	{
		bFallbackLogged = true;
		MAHO_LOG_WARN("SceneRenderer",
			"{} object(s) had no Cluster-LOD asset and fell back to the built-in cube", FallbackObjects);
	}
	return !LastPublishedInstances.empty();
}
