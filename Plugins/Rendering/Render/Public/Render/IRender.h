/// @file
/// @brief Flat RDG render facade (`IRDGPassBuilder` / `IRDGBuilder` / `IRenderFeature` / `IRenderService`)
///        built directly on the HOST's single flat `FTaskSystem` — no nested task graph, no private
///        worker pool, no direct third-party dependency for feature plugins.
///
/// This header is PURE MECHANISM. It knows:
///   - the flat frame graph (passes, transient textures, barriers derived from declarations);
///   - **named persistent render targets** — a name -> per-ring-slot texture registry the OWNER drives
///     (`CreateOrResizeRenderTarget` / `ImportRenderTarget`), so the engine preset has no idea what
///     "SceneColor", "GameCompositeColor" or "EditorCanvasColor" mean (or that they exist at all);
///   - the multi-stream geometry pool, the extensible `IVertexFactory` registry and the PSO cache.
///
/// Shader compilation does NOT live here (M1): `IRenderService` owns no compiler entry point at all. The
/// ONE GLSL -> SPIR-V funnel is `IShaderProgramLibrary` -> `ShaderProgramCompiler`, reached through
/// `Maho::GetShaderProgramLibrary()` (`<Shader/IShaderProgramLibrary.h>`), so this facade never names a
/// compiler, a platform target or a GLSL string.
/// It knows NOTHING about assets, concrete meshes, concrete vertex layouts, a viewport / composite
/// topology or a clear colour: every one of those is a project-side concern
/// (`Plugins/Rendering/RenderKit`).
///
/// @note A feature plugin declares RDG resource reads/writes; the RDG builder converts each one into a
///       `TRead`/`TWrite` claim on the underlying resource, so the host's memory access ledger derives
///       the exact per-pass ordering and every pass records its own command list in parallel.
/// @note The RDG ALSO derives every image barrier from those same declarations: a feature states the
///       state it wants (e.g. `ColorAttachment`) instead of hand-recording
///       `IRHICommandList::TransitionTexture` calls, which is what makes multi-core pass recording free
///       of state races — the exact `OldState -> NewState` list is fixed in the SERIAL setup phase.
#pragma once

#include <Core/Base/UniqueFunction.h>
#include <Core/Task/TaskSystem.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Render/ShaderProgramDesc.h>
#include <Render/VertexFactory.h>
#include <Shader/ShaderPlatform.h>

// `std::array` is the storage of the flattened order table (`KFrameOrder`), which is DERIVED from
// `KFrameOrderGroups` below rather than written twice.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief Sentinel `MeshId` returned by `IRenderService::UploadMeshGeometry` when the upload failed.
///
/// A failed upload MUST NOT return `0`: a project-side built-in table may own slot `0`, so "0 means
/// failure" would silently hand out that first mesh to every caller whose upload broke.
inline constexpr std::uint32_t KInvalidMeshId = 0xFFFFFFFFu;

/// @brief Which shader stage a GLSL string compiles as.
///
/// MOVED to `Plugins/Rendering/ShaderProgram/Public/Shader/ShaderPlatform.h` (F3-F7 / M0) -- together with
/// `EShaderPlatformType` and `GetDeviceShaderPlatform` below. The shader LIBRARY owns the key, the catalog
/// and the binary container, so it has to be able to name a stage / platform without including `Render`
/// (which would invert the layering); `Render` depends on `ShaderProgram`, never the other way round.
/// This header and `Render/ShaderProgramDesc.h` both `#include <Shader/ShaderPlatform.h>`, so every
/// existing consumer sees the SAME enumerators, the SAME `ToString` overloads and the SAME
/// `GetDeviceShaderPlatform` signature it always did.

/// @brief One RDG pass's REAL GPU duration, as measured by `VkQueryPool(TIMESTAMP)`.
///
/// The pair of queries is written by `RDGBuilder` around the pass's command list (start before the
/// derived barriers, end after the pass body). TOP to BOTTOM intervals can include pipeline waits
/// and overlap other passes. They must not be summed to infer a frame time.
struct FRDGPassGpuTiming
{
	/// @brief The pass name as it was submitted (`"MeshFeature.DrawMeshes"`, ...).
	std::string PassName;

	/// @brief GPU milliseconds between the pass's start and end timestamps (`>= 0.0`).
	double      DurationMs = 0.0;

	/// @brief The FRAME this pass belonged to (the number the slot was submitted with).
	///
	/// The timestamps are read back one ring cycle late, so without this field a consumer can only guess
	/// which frame it is looking at -- and a profiler that correlates CPU spans with GPU passes needs the
	/// exact frame, not "the newest one". Defaulted to `0` so existing aggregate initialisation, existing
	/// callers and a device without timestamps all keep working unchanged.
	std::uint64_t FrameNumber = 0;
};

/// @brief Generation-checked RDG texture handle owned by the renderer's frame graph.
struct FRDGTextureHandle
{
	std::uint32_t Index      = 0;
	std::uint64_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Generation != 0;
	}

	[[nodiscard]] constexpr bool operator==(const FRDGTextureHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRDGTextureHandle&) const noexcept = default;
};

/// @brief Generation-checked RDG buffer handle owned/tracked by the renderer's frame graph.
struct FRDGBufferHandle
{
	std::uint32_t Index      = 0;
	std::uint64_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Generation != 0;
	}

	[[nodiscard]] constexpr bool operator==(const FRDGBufferHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FRDGBufferHandle&) const noexcept = default;
};

/// @brief Everything a pass needs at execution time.
struct FRDGPassContext
{
	IRHICommandList& CommandList;
	FRHIExtent2D     ViewportExtent{};
	std::size_t      Slot        = 0;
	std::uint64_t    FrameNumber = 0;

	/// @brief Resolves an RDG texture handle to its underlying RHI texture handle.
	FRHITextureHandle (*ResolveTexture)(const void* UserData, FRDGTextureHandle Handle) = nullptr;
	const void* ResolveUserData = nullptr;
	/// @brief Resolves an RDG buffer handle to its underlying RHI buffer handle.
	FRHIBufferHandle (*ResolveBuffer)(const void* UserData, FRDGBufferHandle Handle) = nullptr;

	[[nodiscard]] FRHITextureHandle GetRHITexture(FRDGTextureHandle Handle) const noexcept
	{
		const auto Result = ResolveTexture ? ResolveTexture(ResolveUserData, Handle) : FRHITextureHandle{};
		if (!Result.IsValid()) CommandList.FailRecording();
		return Result;
	}

	[[nodiscard]] FRHIBufferHandle GetRHIBuffer(FRDGBufferHandle Handle) const noexcept
	{
		const auto Result = ResolveBuffer ? ResolveBuffer(ResolveUserData, Handle) : FRHIBufferHandle{};
		if (!Result.IsValid()) CommandList.FailRecording();
		return Result;
	}
};

/// @brief The body produced by a pass `SetupFn`; executed on a worker thread.
using FRDGExecuteFn = TUniqueFunction<void(const FRDGPassContext&)>;

// ══════════════════════════════════════════════════════════════════════════════════════════════
// THE FRAME ORDER CONTRACT
// ══════════════════════════════════════════════════════════════════════════════════════════════
//
// Before this existed, the order of the frame's passes was a MERE CONVENTION in `BuildFrame`'s call
// sequence plus every feature's `SetupPasses` body: nothing declared it, nothing asserted it. A single
// rollback that moved the virtual-shadow-map recording out of GPUDriven's `Draw` stage hook back into
// `SetupPasses` silently deleted `DepthPrepass -> VirtualShadowMap -> ColourDraw` -- the page marker then
// reprojected the PREVIOUS frame's `Scene3DDepth`, i.e. the sun shadow trailed the view by one frame,
// and NOTHING failed. This section is the CONTRACT that turns that convention into a checkable statement:
//
//   1. `ERenderPassId` -- the IDENTITY of a pass in the frame, one enumerator per pass ROLE the
//      renderer's frame records (the mapping from the recorded pass-NAME to its role is documented on
//      every enumerator, so "which roles exist" and "which names feed them" are the same list);
//   2. `KFrameOrder` -- the DECLARATIVE ORDER TABLE: every ranked id exactly once, in canonical order;
//   3. `KFrameOrderGroups` -- the same table as ORDER GROUPS, which is the machine form the validator
//      reads. A group is a set of roles whose RELATIVE order is NOT part of the contract;
//   4. `IsFrameOrderLegal` -- the PURE (device-free, allocation-free, `constexpr`) validator plus the
//      explicit pass rules it enforces (`CheckFrameOrder`).
//
// WHY GROUPS AND NOT A STRICT TOTAL ORDER: the frame's real sequence is NOT a total order over roles.
// `GPUDriven::SetupPassesForFrame` records its per-view loop as `Cull -> [DepthPrepass] -> [VSM] ->
// Draw -> [Hzb -> Phase2Cull -> Draw2]` for EVERY view (depth-only caster views first, the colour view
// last), so the same role legitimately reappears throughout the loop; and two features in the SAME
// `ERenderFeatureStage` run in REGISTRATION order, which `IRenderFeature::GetStage`'s own documentation
// says must never become the pass order. A strict total order over roles would therefore be a claim the
// engine does not make -- and a contract that lies is worse than no contract. What IS contractual is
// stated below and nothing else: the four render stages in `KRenderStageOrder` order plus the frame-end
// group, and the explicit pass rules (`DepthPrepass -> VirtualShadowMap -> ColourDraw`, and VSM/CSM
// exclusivity).
//
// @note The RANKED set covers every pass the engine's frame records (each enumerator lists what feeds
//       it). A host that records a pass of its own -- a sample's probe pass -- passes `Unknown` and is
//       transparent to the check until it declares a role here.
// @note This block is PURE: no device, no RHI, no allocation, no logging. That is what lets
//       `Samples/Sandbox` grade the contract with no window and no plugin loaded.

/// @brief The IDENTITY of one pass inside the frame's rendering pipeline (the frame-order contract).
///
/// One enumerator per pass ROLE. The comment on each enumerator names the `IRDGBuilder::AddPass` call
/// sites that record it, which is the audit trail from "a name in a plugin" to "a place in the contract".
/// @note `Unknown` (the `AddPass` default) means "this pass is NOT part of the order contract": it is
///       skipped by the validator, so a feature that has not adopted the contract yet keeps recording
///       exactly what it recorded before.
enum class ERenderPassId : std::uint8_t
{
	/// @brief The pass did not declare a role; it is transparent to the order check.
	Unknown = 0,

	// ── Group 0: FRAME PREPARATION (`ERenderFeatureStage::Setup`) ─────────────────────────────
	//
	// Every pass the `Setup` stage records runs before every `Scene3D` pass BY STAGE, which is the one
	// ordering statement `BuildFrame` makes (`KRenderStageOrder`). Their order AMONG THEMSELVES is
	// registration order -- deliberately not part of the contract -- so they share one group.

	/// @brief The frame's colour / depth clear: `Render.SceneClearPass`, `RenderKit.HdrSceneClear`.
	SceneClear,
	/// @brief The whole CSM atlas clear (one clear for the 2x2 atlas): `RenderKit.CsmAtlasClear`.
	ShadowAtlasClear,
	/// @brief The optional transient-pool probe: `RenderKit.TransientProbe`.
	TransientProbe,
	/// @brief The surface-cache bake chain: `SurfaceCache.{HistoryCopy,Relight,Publish}`.
	SurfaceCacheBake,
	/// @brief The virtual-texture frame pump: `VirtualTexture.{Update,PageTableRaster,Publish}`.
	VirtualTextureUpdate,
	/// @brief The voxel / SDF clipmap update: `VoxelSDF.{ClipmapReset,CullObjectsToClipmap,
	///        CompositeObjects,CompositePublish}`.
	VoxelSdfUpdate,
	/// @brief The sky-view / transmittance / multi-scattering LUT bakes:
	///        `Atmosphere.{TransmittanceLUT,MultiScatteringLUT,SkyViewLUT,LutPublish}`.
	AtmosphereLut,
	/// @brief The Froxel volume scatter / temporal / spatial / integrate chain:
	///        `Atmosphere.{FroxelScatter,FroxelTemporal,FroxelSpatial,FroxelIntegrated,FroxelPublish}`.
	FroxelScatter,
	/// @brief `Atmosphere.SkyPass` recorded from the atmosphere's OWN `Setup` feature, i.e. the arm a host
	///        selects by publishing `SkyColorTargetName` / `SkyDepthTargetName` in its atmosphere config.
	/// @note The `PostProcess` recording of the same NAME is `AtmosphereSky` below: one name, two stages,
	///       two roles -- the role is the PLACE in the frame, which is what the contract ranks.
	AtmosphereSkyEarly,

	// ── Group 1: SCENE 3D (`ERenderFeatureStage::Scene3D`) ────────────────────────────────────
	//
	// THE per-view record loop lives here (see the block comment above): the roles below legitimately
	// repeat per view, so their relative order is carried by the explicit rules in `CheckFrameOrder`,
	// never by position in this group.

	/// @brief The per-frame scene-table upload + instance scatter: `GPUDriven.Upload`,
	///        `GPUDriven.Scatter`.
	SceneUpload,
	/// @brief The clustered-light grid build: `GPUDriven.ClusteredLightCull`.
	LightGridCull,
	/// @brief The virtual-texture streaming feedback: `GPUDriven.StreamingFeedback`.
	StreamingFeedback,
	/// @brief The surface-cache GI cards / screen-probe gather:
	///        `MeshFeature.{SurfaceCacheCards,SurfaceCacheUpload,SurfaceCacheSkyBake,ScreenProbeGather}`.
	SurfaceCacheGi,
	/// @brief The virtual-geometry hierarchy / cluster cull: `GPUDriven.{HierarchyCull,NanoInstanceCull,
	///        NanoNodeBfs,NanoClusterCull}`.
	VirtualGeometryCull,
	/// @brief A view's visibility cull: `GPUDriven.Cull.<view>`, `GPUDriven.BvhCull`,
	///        `GPUDriven.Phase2Cull`.
	VisibilityCull,
	/// @brief The occlusion pyramid build: `GPUDriven.HzbBuild`.
	OcclusionPyramid,
	/// @brief A DEPTH-ONLY (CSM cascade) view's geometry draw: `GPUDriven.Draw.<view>` where the view is
	///        `bDepthOnly` (the four sun cascades). Replaced by `VirtualShadowMap` once VSM is armed.
	CascadeShadowDraw,
	/// @brief The colour view's position-only depth prepass: `GPUDriven.DepthPrepass`.
	DepthPrepass,
	/// @brief The virtual-shadow-map page chain + physical page raster: `MeshFeature.VirtualShadowMap`.
	VirtualShadowMap,
	/// @brief The visibility-buffer raster: `GPUDriven.VisBuffer.<view>`.
	VisBuffer,
	/// @brief The software rasteriser: `GPUDriven.SwRaster`.
	SoftwareRaster,
	/// @brief The depth bridge that merges the software raster: `GPUDriven.EmitDepthTargets`.
	DepthBridge,
	/// @brief The material tile classifier: `GPUDriven.MaterialClassify`.
	MaterialClassify,
	/// @brief The COLOUR draw that shades the image: `GPUDriven.Draw.<view>` for a colour view,
	///        `GPUDriven.VisResolve.<view>`, `MeshFeature.DrawMeshes`.
	ColourDraw,
	/// @brief The second (occlusion-recovered) colour draw: `GPUDriven.Draw2.<view>`.
	ColourDrawPhase2,
	/// @brief The thin-normal / roughness G-buffer producer: `GPUDriven.EmitThinNormalRoughness`,
	///        `MeshFeature.ThinNormalRoughness`.
	ThinNormalRoughness,
	/// @brief The deferred decal composite: `GPUDriven.DeferredDecals` (+ its `.Csm` / `.Lights`
	///        variants).
	Decals,

	// ── Group 2: POST PROCESS (`ERenderFeatureStage::PostProcess`) ────────────────────────────

	/// @brief `Atmosphere.SkyPass` recorded from the `PostProcess` HDR resolve -- the DefaultGame arm,
	///        where the ONE sky enters `Scene3DColorHdr` after the geometry wrote it.
	AtmosphereSky,
	/// @brief The volumetric-fog / aerial-perspective composite: `Atmosphere.VolumetricFog`,
	///        `Atmosphere.ApplyFog`.
	VolumetricFog,
	/// @brief The HDR post-process chain: `RenderKit.HdrPostProcess`, `PostProcess.Chain`.
	HdrPostProcess,
	/// @brief The HDR resolve to the LDR target: `RenderKit.HdrResolve`.
	HdrResolve,
	/// @brief The virtual-texture bake arm: `VirtualTexture.Bake`.
	VirtualTextureBake,

	// ── Group 3: UI (`ERenderFeatureStage::UI`) ───────────────────────────────────────────────

	/// @brief The UI composite: `UIFeature.DrawUI` (`UIFeature.DrawGameUI` in a host that renamed it).
	UiComposite,

	// ── Group 4: FRAME END ────────────────────────────────────────────────────────────────────

	/// @brief The present barrier pass, recorded by the renderer itself AFTER every feature:
	///        `Render.PresentPass`.
	Present,

	/// @brief ONE PAST the last pass id (`Unknown` included): the compile-time iterable bound.
	/// @note Never a pass; it exists so the Sandbox can walk every id and so the order table's coverage
	///       is a `static_assert` instead of a habit.
	Count,
};

/// @brief Number of distinct `ERenderPassId` values, `Unknown` and the `Count` sentinel included.
inline constexpr std::size_t KRenderedPassIdCount = static_cast<std::size_t>(ERenderPassId::Count);

/// @brief Number of ids the frame-order table RANKS (`Unknown` is the one unranked id).
inline constexpr std::size_t KRankedPassIdCount = KRenderedPassIdCount - 1u;

/// @brief Human-readable role name (`"DepthPrepass"`, ...), or `"Unknown"` for the unranked id.
[[nodiscard]] constexpr const char* ToString(ERenderPassId Id) noexcept
{
	switch (Id)
	{
	case ERenderPassId::Unknown:               return "Unknown";
	case ERenderPassId::SceneClear:            return "SceneClear";
	case ERenderPassId::ShadowAtlasClear:      return "ShadowAtlasClear";
	case ERenderPassId::TransientProbe:        return "TransientProbe";
	case ERenderPassId::SurfaceCacheBake:      return "SurfaceCacheBake";
	case ERenderPassId::VirtualTextureUpdate:  return "VirtualTextureUpdate";
	case ERenderPassId::VoxelSdfUpdate:        return "VoxelSdfUpdate";
	case ERenderPassId::AtmosphereLut:         return "AtmosphereLut";
	case ERenderPassId::FroxelScatter:         return "FroxelScatter";
	case ERenderPassId::AtmosphereSkyEarly:    return "AtmosphereSkyEarly";
	case ERenderPassId::SceneUpload:           return "SceneUpload";
	case ERenderPassId::LightGridCull:         return "LightGridCull";
	case ERenderPassId::StreamingFeedback:     return "StreamingFeedback";
	case ERenderPassId::SurfaceCacheGi:        return "SurfaceCacheGi";
	case ERenderPassId::VirtualGeometryCull:   return "VirtualGeometryCull";
	case ERenderPassId::VisibilityCull:        return "VisibilityCull";
	case ERenderPassId::OcclusionPyramid:      return "OcclusionPyramid";
	case ERenderPassId::CascadeShadowDraw:     return "CascadeShadowDraw";
	case ERenderPassId::DepthPrepass:          return "DepthPrepass";
	case ERenderPassId::VirtualShadowMap:      return "VirtualShadowMap";
	case ERenderPassId::VisBuffer:             return "VisBuffer";
	case ERenderPassId::SoftwareRaster:        return "SoftwareRaster";
	case ERenderPassId::DepthBridge:           return "DepthBridge";
	case ERenderPassId::MaterialClassify:      return "MaterialClassify";
	case ERenderPassId::ColourDraw:            return "ColourDraw";
	case ERenderPassId::ColourDrawPhase2:      return "ColourDrawPhase2";
	case ERenderPassId::ThinNormalRoughness:   return "ThinNormalRoughness";
	case ERenderPassId::Decals:                return "Decals";
	case ERenderPassId::AtmosphereSky:         return "AtmosphereSky";
	case ERenderPassId::VolumetricFog:         return "VolumetricFog";
	case ERenderPassId::HdrPostProcess:        return "HdrPostProcess";
	case ERenderPassId::HdrResolve:            return "HdrResolve";
	case ERenderPassId::VirtualTextureBake:    return "VirtualTextureBake";
	case ERenderPassId::UiComposite:           return "UiComposite";
	case ERenderPassId::Present:               return "Present";
	case ERenderPassId::Count:                 return "Count";
	}
	return "Unknown";
}

// ── The declarative order table ─────────────────────────────────────────────────────────────

/// @brief One ORDER GROUP: roles whose relative order is NOT part of the contract.
///
/// Groups are ordered; members are not. The validator requires the executed sequence's GROUP index to be
/// non-decreasing, which is exactly "no pass of a later stage ran before a pass of an earlier stage".
struct FFrameOrderGroup
{
	std::span<const ERenderPassId> Passes;
};

/// @brief Group 0 -- frame preparation (the `Setup` stage). See the block comment on why members are
///        unordered: registration order inside one stage must never become the pass order.
inline constexpr ERenderPassId KFrameOrderSetupStage[] = {
	ERenderPassId::SceneClear,
	ERenderPassId::ShadowAtlasClear,
	ERenderPassId::TransientProbe,
	ERenderPassId::SurfaceCacheBake,
	ERenderPassId::VirtualTextureUpdate,
	ERenderPassId::VoxelSdfUpdate,
	ERenderPassId::AtmosphereLut,
	ERenderPassId::FroxelScatter,
	ERenderPassId::AtmosphereSkyEarly,
};

/// @brief Group 1 -- `Scene3D`. Unordered INSIDE the group on purpose: the per-view record loop repeats
///        these roles, and `MeshFeature`'s shaded-scene readers (`SurfaceCacheGi`, `ThinNormalRoughness`)
///        may legitimately land either side of GPUDriven's passes depending on which feature registered
///        first. The orders that ARE contractual inside this group are the explicit rules in
///        `CheckFrameOrder` (`DepthPrepass` -> `VirtualShadowMap` -> `ColourDraw`), not positions here.
inline constexpr ERenderPassId KFrameOrderScene3DStage[] = {
	ERenderPassId::SceneUpload,
	ERenderPassId::LightGridCull,
	ERenderPassId::StreamingFeedback,
	ERenderPassId::SurfaceCacheGi,
	ERenderPassId::VirtualGeometryCull,
	ERenderPassId::VisibilityCull,
	ERenderPassId::OcclusionPyramid,
	ERenderPassId::CascadeShadowDraw,
	ERenderPassId::DepthPrepass,
	ERenderPassId::VirtualShadowMap,
	ERenderPassId::VisBuffer,
	ERenderPassId::SoftwareRaster,
	ERenderPassId::DepthBridge,
	ERenderPassId::MaterialClassify,
	ERenderPassId::ColourDraw,
	ERenderPassId::ColourDrawPhase2,
	ERenderPassId::ThinNormalRoughness,
	ERenderPassId::Decals,
};

/// @brief Group 2 -- `PostProcess`.
inline constexpr ERenderPassId KFrameOrderPostProcessStage[] = {
	ERenderPassId::AtmosphereSky,
	ERenderPassId::VolumetricFog,
	ERenderPassId::HdrPostProcess,
	ERenderPassId::HdrResolve,
	ERenderPassId::VirtualTextureBake,
};

/// @brief Group 3 -- `UI`.
inline constexpr ERenderPassId KFrameOrderUiStage[] = {
	ERenderPassId::UiComposite,
};

/// @brief Group 4 -- frame end. The present pass is recorded by the renderer AFTER every feature, which
///        is why it is the one role with a group of its own.
inline constexpr ERenderPassId KFrameOrderFrameEnd[] = {
	ERenderPassId::Present,
};

/// @brief THE ORDER GROUPS, in frame order (the machine form of the contract).
inline constexpr FFrameOrderGroup KFrameOrderGroups[] = {
	{ KFrameOrderSetupStage },
	{ KFrameOrderScene3DStage },
	{ KFrameOrderPostProcessStage },
	{ KFrameOrderUiStage },
	{ KFrameOrderFrameEnd },
};

/// @brief How many role ids the order table ranks.
[[nodiscard]] constexpr std::size_t FrameOrderRankedCount() noexcept
{
	std::size_t Total = 0;
	for (const FFrameOrderGroup& Group : KFrameOrderGroups)
	{
		Total += Group.Passes.size();
	}
	return Total;
}

/// @brief How many order groups the table declares (the frame's contract stages).
inline constexpr std::size_t KFrameOrderGroupCount =
	sizeof(KFrameOrderGroups) / sizeof(KFrameOrderGroups[0]);

/// @brief The group index of `Id`, or `KFrameOrderGroupCount` when `Id` is `Unknown` / unranked.
[[nodiscard]] constexpr std::size_t FrameOrderGroupIndex(ERenderPassId Id) noexcept
{
	for (std::size_t GroupIndex = 0; GroupIndex < KFrameOrderGroupCount; ++GroupIndex)
	{
		for (const ERenderPassId Candidate : KFrameOrderGroups[GroupIndex].Passes)
		{
			if (Candidate == Id)
			{
				return GroupIndex;
			}
		}
	}
	return KFrameOrderGroupCount;
}

/// @brief The flattened canonical order (the table as ONE array: group 0 first, then group 1, ...).
///
/// Derived from `KFrameOrderGroups` -- never written twice -- so the human-readable list and the machine
/// form cannot drift (R0: "no silent drift"; the consistency check below is a `static_assert`).
[[nodiscard]] constexpr auto MakeFrameOrder() noexcept
{
	std::array<ERenderPassId, FrameOrderRankedCount()> Order{};
	std::size_t                                       Index = 0;
	for (const FFrameOrderGroup& Group : KFrameOrderGroups)
	{
		for (const ERenderPassId Id : Group.Passes)
		{
			Order[Index] = Id;
			++Index;
		}
	}
	return Order;
}

/// @brief THE DECLARATIVE FRAME ORDER: every ranked role id exactly once, in canonical order.
///
/// This is the human-readable form ("the frame records SceneClear, ..., DepthPrepass, VirtualShadowMap,
/// ColourDraw, ..."). It is DERIVED from `KFrameOrderGroups`, so it costs nothing to keep exact.
inline constexpr auto KFrameOrder = MakeFrameOrder();

/// @brief `Id`'s position in `KFrameOrder`, or `KFrameOrder.size()` when it is not ranked.
///
/// A role's RANK is monotone with its group index, so `FrameOrderRank(A) < FrameOrderRank(B)` implies
/// `FrameOrderGroupIndex(A) <= FrameOrderGroupIndex(B)`: the flattened table never contradicts the
/// groups. Within one group the rank is only the canonical listing order -- informational, and exactly
/// what makes `FrameOrderRank(DepthPrepass) < FrameOrderRank(VirtualShadowMap) < FrameOrderRank
/// (ColourDraw)` a true statement about the CONTRACT'S declared intent.
[[nodiscard]] constexpr std::size_t FrameOrderRank(ERenderPassId Id) noexcept
{
	for (std::size_t Index = 0; Index < KFrameOrder.size(); ++Index)
	{
		if (KFrameOrder[Index] == Id)
		{
			return Index;
		}
	}
	return KFrameOrder.size();
}

/// @brief `true` when `Id` carries a place in the contract (`Unknown` does not).
[[nodiscard]] constexpr bool IsFramePassRanked(ERenderPassId Id) noexcept
{
	return FrameOrderRank(Id) < KFrameOrder.size();
}

/// @brief `true` when the order table itself is well formed -- the table's own invariant, `static_assert`ed.
///
/// Checks, in this order: (1) the ranked count is `KRankedPassIdCount`, (2) no group is empty,
/// (3) `Unknown` / `Count` never appear (they are not roles), (4) no id appears twice.
/// A table that failed any of them would make the runtime validator meaningless, so it does not compile.
[[nodiscard]] constexpr bool IsFrameOrderTableConsistent() noexcept
{
	if (FrameOrderRankedCount() != KRankedPassIdCount)
	{
		return false;
	}
	for (const FFrameOrderGroup& Group : KFrameOrderGroups)
	{
		if (Group.Passes.empty())
		{
			return false;
		}
		for (const ERenderPassId Id : Group.Passes)
		{
			if (Id == ERenderPassId::Unknown || Id == ERenderPassId::Count)
			{
				return false;
			}
			std::size_t Occurrences = 0;
			for (const ERenderPassId Other : KFrameOrder)
			{
				Occurrences += (Other == Id) ? 1u : 0u;
			}
			if (Occurrences != 1u)
			{
				return false;
			}
		}
	}
	return true;
}

static_assert(IsFrameOrderTableConsistent(),
	"KFrameOrderGroups must rank every ERenderPassId exactly once, with `Unknown`/`Count` excluded");

// ── The pass-order rules (pure; no device, no allocation) ────────────────────────────────────

/// @brief Why a recorded pass sequence is NOT legal (the diagnostic half of `IsFrameOrderLegal`).
enum class EFrameOrderViolation : std::uint8_t
{
	/// @brief The sequence satisfies the contract.
	None = 0,
	/// @brief A non-`Unknown` id is missing from `KFrameOrder` (a table bug, caught by the Sandbox).
	UnrankedPass,
	/// @brief A pass ran in an EARLIER stage group than a pass before it (`PostProcess` before `Scene3D`).
	StageRegression,
	/// @brief A colour draw ran before the frame's depth prepass (it then shades a depth nobody wrote).
	ColourDrawBeforeDepthPrepass,
	/// @brief A colour draw ran before the frame's virtual-shadow-map pages were rendered.
	ColourDrawBeforeVirtualShadowMap,
	/// @brief A VSM pass ran before the depth prepass whose image its page marker reprojects.
	VirtualShadowMapBeforeDepthPrepass,
	/// @brief A VSM pass ran before the view cull that produced its visible set.
	VirtualShadowMapBeforeVisibilityCull,
	/// @brief A VSM-armed frame recorded MORE THAN ONE colour draw, i.e. the four CSM cascade views are
	///        still recording colour draws next to the virtual shadow map (the double-shadow regression).
	CsmColourDrawWhileVsmArmed,
};

/// @brief Human-readable violation name (diagnostics / test labels).
[[nodiscard]] constexpr const char* ToString(EFrameOrderViolation Violation) noexcept
{
	switch (Violation)
	{
	case EFrameOrderViolation::None:                              return "None";
	case EFrameOrderViolation::UnrankedPass:                      return "UnrankedPass";
	case EFrameOrderViolation::StageRegression:                   return "StageRegression";
	case EFrameOrderViolation::ColourDrawBeforeDepthPrepass:      return "ColourDrawBeforeDepthPrepass";
	case EFrameOrderViolation::ColourDrawBeforeVirtualShadowMap:  return "ColourDrawBeforeVirtualShadowMap";
	case EFrameOrderViolation::VirtualShadowMapBeforeDepthPrepass: return "VirtualShadowMapBeforeDepthPrepass";
	case EFrameOrderViolation::VirtualShadowMapBeforeVisibilityCull: return "VirtualShadowMapBeforeVisibilityCull";
	case EFrameOrderViolation::CsmColourDrawWhileVsmArmed:        return "CsmColourDrawWhileVsmArmed";
	}
	return "None";
}

/// @brief The result of `CheckFrameOrder`: what went wrong, and which two entries of the sequence prove it.
struct FFrameOrderCheck
{
	EFrameOrderViolation Violation = EFrameOrderViolation::None;
	/// @brief Index of the offending entry (the one that ran too late / too early).
	std::size_t Offender = 0;
	/// @brief Index of the entry it contradicts (equal to `Offender` when the rule is about absence).
	std::size_t Peer = 0;

	[[nodiscard]] constexpr bool IsLegal() const noexcept
	{
		return Violation == EFrameOrderViolation::None;
	}
};

/// @brief THE PURE ORDER VALIDATOR: checks one frame's recorded pass sequence against the contract.
///
/// Rules, evaluated in this order (the first failure wins, so the diagnostic is deterministic):
///
///   A. **Every id is ranked.** A non-`Unknown` id that `KFrameOrder` does not contain is a bug in the
///      TABLE, and it is reported instead of silently ignored.
///   B. **Stage groups never regress.** The group index of the sequence is non-decreasing, i.e. no
///      `PostProcess`/`UI`/frame-end pass ran before a `Scene3D` pass, and no `Scene3D` pass before a
///      frame-preparation pass. This is `BuildFrame`'s one ordering statement (`KRenderStageOrder`),
///      now asserted instead of assumed. `Unknown` entries are skipped entirely.
///   C. **A VSM pass needs the depth it reprojects.** When the frame records ANY `DepthPrepass`, every
///      `VirtualShadowMap` must follow one: the page marker walks THIS frame's `Scene3DDepth` back to
///      world (`VirtualShadowMapPageMarking.usf:403-473`), so a VSM recorded before the prepass marks
///      the PREVIOUS frame's depth (the one-frame-lag bug). Compared as "the frame's FIRST prepass must
///      precede its FIRST VSM", which is exactly "every VSM follows a prepass". Vacuous in a frame that
///      records no prepass at all -- that is the documented, warned-about degradation of a vertex factory
///      without a `PositionOnly` pipeline, not a contract violation.
///   D. **A VSM pass needs the cull that produced its set.** Same conditional form, against the frame's
///      first `VisibilityCull`: the visible range a page raster draws is this frame's cull output.
///   E. **A VSM-armed frame records AT MOST ONE colour draw.** The four CSM cascade views are what VSM
///      replaces; `ColourDraw` appearing twice (`.0` and `.1..4`) means both shadow paths ran. "At most"
///      and not "exactly", because a VSM pass can be recorded by a frame that then draws nothing (a
///      headless frame whose view produced no work) -- that is not a violation of anything.
///   F. **A colour draw follows the prepass** (when the frame records one) **and follows the virtual
///      shadow map** (when the frame records one): those are the two producers whose output it shades.
///
/// @param Sequence The recorded pass ids, in submission order (`Unknown` entries allowed anywhere).
/// @return `{None, ...}` when the sequence is legal.
[[nodiscard]] constexpr FFrameOrderCheck CheckFrameOrder(std::span<const ERenderPassId> Sequence) noexcept
{
	constexpr std::size_t KAbsent = static_cast<std::size_t>(-1);

	std::size_t DepthPrepassIndex   = KAbsent;
	std::size_t VisibilityCullIndex = KAbsent;
	std::size_t VsmIndex            = KAbsent;
	std::size_t ColourDrawFirst     = KAbsent;
	std::size_t ColourDrawSecond    = KAbsent;
	std::size_t ColourDrawCount     = 0;
	std::size_t PreviousGroup       = 0;
	std::size_t PreviousIndex       = 0;
	bool        bHavePrevious       = false;

	for (std::size_t Index = 0; Index < Sequence.size(); ++Index)
	{
		const ERenderPassId Id = Sequence[Index];
		if (Id == ERenderPassId::Unknown)
		{
			continue; // untagged pass: transparent to the contract, exactly like the default parameter
		}
		const std::size_t Group = FrameOrderGroupIndex(Id);
		if (Group >= KFrameOrderGroupCount)
		{
			return { EFrameOrderViolation::UnrankedPass, Index, Index };
		}
		if (bHavePrevious && Group < PreviousGroup)
		{
			return { EFrameOrderViolation::StageRegression, Index, PreviousIndex };
		}
		PreviousGroup = Group;
		PreviousIndex = Index;
		bHavePrevious = true;

		switch (Id)
		{
		case ERenderPassId::DepthPrepass:
			if (DepthPrepassIndex == KAbsent)
			{
				DepthPrepassIndex = Index;
			}
			break;
		case ERenderPassId::VisibilityCull:
			if (VisibilityCullIndex == KAbsent)
			{
				VisibilityCullIndex = Index;
			}
			break;
		case ERenderPassId::VirtualShadowMap:
			if (VsmIndex == KAbsent)
			{
				VsmIndex = Index;
			}
			break;
		case ERenderPassId::ColourDraw:
			if (ColourDrawFirst == KAbsent)
			{
				ColourDrawFirst = Index;
			}
			else if (ColourDrawSecond == KAbsent)
			{
				ColourDrawSecond = Index;
			}
			++ColourDrawCount;
			break;
		default:
			break;
		}
	}

	// C / D: the producers the page marker reads are the frame's OWN, so they must have run.
	if (VsmIndex != KAbsent && DepthPrepassIndex != KAbsent && DepthPrepassIndex > VsmIndex)
	{
		return { EFrameOrderViolation::VirtualShadowMapBeforeDepthPrepass, VsmIndex, DepthPrepassIndex };
	}
	if (VsmIndex != KAbsent && VisibilityCullIndex != KAbsent && VisibilityCullIndex > VsmIndex)
	{
		return { EFrameOrderViolation::VirtualShadowMapBeforeVisibilityCull, VsmIndex, VisibilityCullIndex };
	}
	// E: an armed VSM means the CSM views stood down -- at most one colour draw, never five.
	if (VsmIndex != KAbsent && ColourDrawCount > 1u)
	{
		return { EFrameOrderViolation::CsmColourDrawWhileVsmArmed, ColourDrawSecond, VsmIndex };
	}
	// F: the two producers of the image the colour draw shades.
	if (ColourDrawFirst != KAbsent && DepthPrepassIndex != KAbsent && DepthPrepassIndex > ColourDrawFirst)
	{
		return { EFrameOrderViolation::ColourDrawBeforeDepthPrepass, ColourDrawFirst, DepthPrepassIndex };
	}
	if (ColourDrawFirst != KAbsent && VsmIndex != KAbsent && VsmIndex > ColourDrawFirst)
	{
		return { EFrameOrderViolation::ColourDrawBeforeVirtualShadowMap, ColourDrawFirst, VsmIndex };
	}
	return {};
}

/// @brief `true` when `Sequence` satisfies the frame-order contract.
///
/// The DoD's signature, and the function the acceptance gate calls: it depends on NOTHING but its input
/// -- no device, no RHI, no plugin, no allocation -- so `Samples/Sandbox` can grade the contract in a
/// process that never created a `VkDevice`.
[[nodiscard]] constexpr bool IsFrameOrderLegal(std::span<const ERenderPassId> Sequence) noexcept
{
	return CheckFrameOrder(Sequence).IsLegal();
}

/// @brief Setup-time view of one pass: declares RDG reads/writes and exposes the task builder.
class IRDGPassBuilder
{
public:
	virtual ~IRDGPassBuilder() = default;

	/// @brief Declares that this pass READS the RDG texture at `DesiredState`.
	///
	/// The RDG converts the declaration into a `TRead` claim on the resource's ledger token AND, when the
	/// resource's tracked state differs, into one exact `TrackedState -> DesiredState` image barrier that
	/// this pass records first — the feature never writes a `TransitionTexture` call of its own.
	/// @param DesiredState The image layout this pass needs on entry (default `ShaderRead`).
	virtual void ReadTexture(FRDGTextureHandle Handle,
		ERHITextureState DesiredState = ERHITextureState::ShaderRead) = 0;

	/// @brief Declares that this pass WRITES the RDG texture at `DesiredState`.
	///
	/// When `DesiredState == ERHITextureState::Undefined` the RDG derives it from the texture format:
	/// a depth format becomes `DepthStencilAttachment`, anything else `ColorAttachment`.
	/// @param DesiredState The image layout this pass needs on entry (default: derived from the format).
	virtual void WriteTexture(FRDGTextureHandle Handle,
		ERHITextureState DesiredState = ERHITextureState::Undefined) = 0;

	/// @brief Declares that this pass READS the RDG buffer in `DesiredState` (`TRead` + derived barrier).
	virtual void ReadBuffer(FRDGBufferHandle Handle,
		ERHIBufferState DesiredState = ERHIBufferState::ShaderRead) = 0;

	/// @brief Declares that this pass WRITES the RDG buffer in `DesiredState` (`TWrite` + derived barrier).
	virtual void WriteBuffer(FRDGBufferHandle Handle,
		ERHIBufferState DesiredState = ERHIBufferState::StorageReadWrite) = 0;

	/// @brief Exposes the underlying `FTaskBuilder` so a feature can also declare CPU data dependencies.
	///
	/// Valid only inside the setup callback: any claim added here lives on the same task as the pass, so
	/// a pass that reads a game-side structure (a scene snapshot pointer, a counter) is ordered against
	/// the task that publishes it with zero extra machinery.
	[[nodiscard]] virtual FTaskBuilder& GetTaskBuilder() noexcept = 0;
};

/// @brief The frame's flat RDG builder (one instance per `IRenderService::BuildFrame`).
class IRDGBuilder
{
public:
	virtual ~IRDGBuilder() = default;

	/// @brief Setup thread. Reject this graph, including any passes already recorded.
	/// A recording callback instead calls CommandList.FailRecording(). An omitted execute
	/// body is an error. For a barrier-only pass, supply an explicit empty callable.
	virtual void FailFrame() noexcept = 0;

	/// @brief Setup thread. Resolve speculative producer state once all recording tasks
	/// are joined, before the host can finish waiting for the submit task. Epoch zero
	/// undoes the batch in reverse registration order. Nonzero publishes it in order.
	/// The callback may run on the submit worker. Never record, wait or edit the graph
	/// from the callback, and keep the captured owners alive through that CPU join.
	/// Submission is not GPU completion. External layouts advance only on acceptance.
	virtual void OnFrameSubmitted(TUniqueFunction<void(const FRHIFrameReceipt&)> Callback) = 0;

	/// @brief Adds one render pass task to the host's single flat `FTaskSystem`.
	/// @param Name    Pass name (trace / debug label).
	/// @param SetupFn Called immediately with an `IRDGPassBuilder`; returns the execute body that runs on
	///                a worker thread with an EXCLUSIVELY owned command list.
	/// @param PassId  The pass's ROLE in the frame-order contract (`ERenderPassId` above).
	///
	///                Defaulted to `Unknown` ON PURPOSE: every existing call site keeps compiling and
	///                behaving EXACTLY as before, and a pass that has not adopted the contract is
	///                transparent to the validator instead of being a silent hole in it. A feature
	///                adopts the contract by naming its role, one call site at a time.
	///
	///                The role is recorded (in `MAHO_DO_CHECK` builds) in submission order and is the
	///                ONLY thing the contract validator reads; it changes no pass, no binding, no order
	///                and no pipeline state.
	/// @return The task handle (usable as an explicit predecessor / for `Wait`).
	virtual FTaskHandle AddPass(std::string_view Name,
		TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn,
		ERenderPassId PassId = ERenderPassId::Unknown) = 0;

	/// @brief Declares a frame-local texture in the RDG transient pool.
	///
	/// A transient texture is reused ACROSS FRAMES by descriptor, so a steady-state frame allocates no
	/// `VkImage` at all; its `Generation` is bumped at every frame start so a handle captured from a
	/// previous frame can never alias the recycled texture.
	/// @return An invalid handle when the per-slot transient budget is exhausted.
	virtual FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) = 0;

	/// @brief Imports a NAMED PERSISTENT render target into this frame's graph.
	///
	/// The target must have been registered through `IRenderService::CreateOrResizeRenderTarget` with
	/// exactly this `Name`; the RDG binds this ring slot's texture and hands back a handle whose
	/// generation is stable for the whole frame. Calling it twice in one frame is idempotent and returns
	/// the SAME handle (the shared ledger token and tracked state are never reset mid-frame).
	/// @return An invalid handle when no target with that name is registered this frame.
	[[nodiscard]] virtual FRDGTextureHandle ImportRenderTarget(std::string_view Name) = 0;

	/// @brief Imports an EXTERNALLY owned RHI texture (a baked PCG texture, a cross-frame history
	///        buffer, an auto-exposure ping-pong target, ...) into this frame's graph.
	///
	/// Unlike `ImportRenderTarget`, nothing is registered with the renderer: the caller keeps ownership
	/// and lifetime, the RDG only tracks the texture for this frame so its automatic barriers and the
	/// host's `FMemoryAccessLedger` ordering apply to it exactly like to a transient or a named target.
	///
	/// @param Name         Diagnostics / pass-order label only (never a lookup key).
	/// @param Texture      The live RHI texture (must have been created by the same device).
	/// @param Desc         Its descriptor (extent / format / mips) so `GetTextureExtent`/`GetTextureFormat`
	///                     answer for it; `DebugName` is ignored.
	/// @param InitialState The layout the texture is in on entry. Unlike a named target, this is NOT reset
	///                     to `Undefined`: a history buffer really is in `ShaderRead` when the frame starts.
	/// @return A frame-local RDG handle. Importing the SAME texture twice in one frame is idempotent and
	///         returns the same handle. Conflicting descriptors or entry states, invalid input or exhausted
	///         capacity reject the entire graph and return an invalid handle.
	/// @note Setup-phase only; the RDG never destroys an external texture.
	[[nodiscard]] virtual FRDGTextureHandle ImportExternalTexture(std::string_view Name,
		FRHITextureHandle Texture, const FRHITextureDesc& Desc,
		ERHITextureState InitialState = ERHITextureState::ShaderRead) = 0;

	/// @brief The size of an imported / transient texture this frame (`{}` for a stale handle).
	[[nodiscard]] virtual FRHIExtent2D GetTextureExtent(FRDGTextureHandle Handle) const noexcept = 0;

	/// @brief The format of an imported / transient texture this frame (`Unknown` for a stale handle).
	[[nodiscard]] virtual ERHIFormat GetTextureFormat(FRDGTextureHandle Handle) const noexcept = 0;

	/// @brief Declares a frame-local buffer in the RDG transient pool (reused across frames by descriptor).
	virtual FRDGBufferHandle CreateTransientBuffer(const FRHIBufferDesc& Desc) = 0;

	/// @brief Imports an externally owned RHI buffer (a persistent GPU buffer an upper layer owns, an
	///        indirect argument list, a readback target, ...) into this frame's graph so its barriers
	///        and ledger dependencies are derived automatically.
	[[nodiscard]] virtual FRDGBufferHandle ImportExternalBuffer(std::string_view Name,
		FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc,
		ERHIBufferState InitialState = ERHIBufferState::ShaderRead) = 0;

	/// @brief Byte size of an imported / transient RDG buffer (`0` for a stale handle).
	[[nodiscard]] virtual std::uint64_t GetBufferSize(FRDGBufferHandle Handle) const noexcept = 0;

	/// @brief Names the RDG texture THIS frame's present pass has to blit to the swapchain.
	///
	/// The source starts INVALID every frame: a feature that owns the final picture names it (the game
	/// composite pass names its output, the editor shell pass names its canvas). When no feature names
	/// one, no present is issued at all — the frame is still submitted, so a headless / off-screen
	/// renderer keeps running instead of presenting an arbitrary image.
	/// @note Setup-phase only (it mutates this frame's builder state on the submitting thread).
	virtual void SetPresentSource(FRDGTextureHandle Handle) noexcept = 0;

	/// @brief The RDG texture this frame's present pass will blit (`{}` when nobody named one).
	[[nodiscard]] virtual FRDGTextureHandle GetPresentSource() const noexcept = 0;

	/// @brief The current window / swapchain size (the headless fallback when there is none).
	[[nodiscard]] virtual FRHIExtent2D GetSwapchainExtent() const noexcept = 0;
};

class IRenderService;

/// @brief The RENDER PHASE a feature's passes belong to (the renderer's analogue of a system phase).
///
/// Why this exists: a feature is registered while the module manager installs the plugin batch, and that
/// install order is a topological sort — it says nothing about who must DRAW first. The renderer used to
/// iterate `Features` in registration order, so a UI feature that happened to register before the mesh
/// feature contributed its composite pass BEFORE the 3D pass and sampled an undrawn (clear-only) target.
/// The stage makes the order a DECLARED property of the feature instead of a side effect of module
/// installation / hot-reload order.
///
/// Ordering contract (`IRenderService::BuildFrame`): every `Setup` feature runs first (target sizing,
/// clears, frame preparation), then every `Scene3D` feature, then every `PostProcess` feature, then
/// every `UI` feature. Within one stage, registration order is preserved.
///
/// @note `Stage` specifies scheduling. `GetName()` identifies the feature.
enum class ERenderFeatureStage : std::uint8_t
{
	Setup       = 0, ///< project-side RT sizing / clears / frame preparation (runs first)
	Scene3D     = 1, ///< 3D geometry / lighting into the 3D target
	PostProcess = 2, ///< post-processing over the 3D target
	UI          = 3, ///< UI composite passes (always runs AFTER every 3D/post pass)
};

/// @brief A renderer extension (e.g. `MeshFeature.dll`) pluggable at runtime.
class IRenderFeature
{
public:
	virtual ~IRenderFeature() = default;

	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief The render stage this feature contributes passes to; drives `BuildFrame`'s pass order.
	///
	/// Defaults to `Scene3D` so a plain geometry writer changes nothing. A setup / UI / composite feature
	/// MUST override it, otherwise its pass can be scheduled before the content it prepares or samples —
	/// the very regression this stage exists to prevent.
	[[nodiscard]] virtual ERenderFeatureStage GetStage() const noexcept
	{
		return ERenderFeatureStage::Scene3D;
	}

	/// @brief Called when the feature is registered (or after the renderer initialized): create GPU objects.
	virtual bool InitializeResources(IRenderService& Render, IRHI& RHI) = 0;

	/// @brief Called when the feature is unregistered (or before the renderer shuts down): release GPU objects.
	virtual void ReleaseResources(IRHI& RHI) = 0;

	/// @brief Contributes this frame's passes to the flat RDG.
	virtual void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) = 0;
};

/// @brief The renderer service (implemented by the anonymous `Render.dll` plugin).
///
/// Exactly TWO capabilities, both pure mechanism:
///   1. the flat frame graph (`BuildFrame` + the feature registry);
///   2. the GPU resource machinery a feature composes with (multi-stream meshes, vertex factories, the
///      PSO cache) plus the NAMED PERSISTENT RENDER TARGET registry.
///
/// GLSL -> SPIR-V is deliberately NOT one of them (M1): a feature compiles through
/// `IShaderProgramLibrary`, which owns the content key, the `ShaderDDC` and the compiler boundary.
///
/// The named-target registry is what replaced every hard-coded topology: the engine does not know that
/// "Scene3DColor" exists. A project-side feature (`RenderKit`) creates / resizes the names it needs and
/// the RDG imports them per frame. A name owns ONE texture per ring slot; re-creating an identical
/// descriptor is an O(1) no-op, and a size / format change goes through the RHI's two-cycle deferred
/// destroy so a frame in flight can never sample a freed image.
class IRenderService
{
public:
	virtual ~IRenderService() = default;

	/// @brief Initializes the frame graph machinery.
	/// @param Pool          The HOST's worker pool (never a private pool).
	/// @param FramesInFlight The process's single `K`. It must equal `IRHI::GetFramesInFlight()` — the value
	///        the device was created with — and is not a hint: a disagreement is REFUSED (`false`, one error
	///        line) rather than clamped to a smaller ring, because a render ring shallower than the device's
	///        silently re-records into a frame that is still in flight.
	/// @return `false` when the RHI is not initialized, the device reports `0`, the caller's `K` disagrees
	///         with it, or the RDG could not size its ring.
	virtual bool Initialize(FWorkerPool& Pool, std::size_t FramesInFlight) = 0;
	virtual void Shutdown() = 0;

	virtual bool RegisterFeature(IRenderFeature* Feature) = 0;
	virtual bool UnregisterFeature(IRenderFeature* Feature) = 0;

	/// @brief Schedules every registered feature's passes (in `ERenderFeatureStage` order) + the present.
	///
	/// The feature passes run in stage order (`Setup` -> `Scene3D` -> `PostProcess` -> `UI`), and within
	/// one stage in registration order. The order is therefore a property of the features, NOT of the
	/// module install / hot-reload order.
	///
	/// @warning The host contract is the same frame boundary the RHI's per-slot command pools need:
	///          `FTaskSystem::Wait(Render->GetLastSubmitTaskHandle())` before the NEXT `BuildFrame`.
	///          The RDG advances its per-slot resource ledger during the serial setup phase, so the
	///          previous frame's pass tasks must have completed for the same ring position.
	virtual void BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv) = 0;

	/// @brief Uploads one multi-stream mesh (any number of vertex streams + indices) and returns its
	///        `MeshId`.
	///
	/// This is the ONLY geometry entry point: a caller that already owns SoA CPU arrays wraps them in
	/// `FVertexStreamUploadDesc` with `std::as_bytes` and pays zero repacking. Each stream becomes its own
	/// `Vertex | TransferDst` `GpuOnly` buffer; the index buffer is always 32-bit.
	///
	/// @param Desc Streams + elements + indices + counts. `Desc.Streams[i].Data.size()` must be exactly
	///             `Desc.VertexCount * Stride`, and every element's `StreamIndex` must index a stream.
	/// @return A dense id `>= 0` (a project-side table may own the first slots), or `KInvalidMeshId` on
	///         failure (nothing is leaked: partially created buffers are destroyed before returning).
	/// @note Call from the frame thread: it creates GPU objects. Meshes live until the renderer shuts down
	///       OR until their owner releases them through `DestroyMeshGeometry`.
	virtual std::uint32_t UploadMeshGeometry(const FMeshGeometryUploadDesc& Desc) = 0;

	/// @brief Frees every GPU buffer of `MeshId` (all vertex streams + the index buffer) and recycles
	///        the slot.
	///
	/// This is the geometry pool's only release path, and it is what turns "a mesh mirror can be
	/// dropped" into "its VRAM is actually reclaimed": the buffers go through the RHI's two-cycle
	/// deferred destroy, so a frame in flight can never draw a mesh that was released this frame.
	///
	/// Slot recycling contract: the id is pushed onto a free list and the NEXT `UploadMeshGeometry`
	/// reuses it, so a long-running streamer does not grow the pool monotonically. A recycled id is
	/// still a plain `uint32_t` value, so an ECS `FMeshRenderComponent` that kept the old id observes an
	/// EMPTY geometry (`GetMeshGeometry` returns `{}`) instead of a stale buffer — the same "invalid, not
	/// aliased" property the value handles give every other GPU resource.
	///
	/// @param MeshId The id `UploadMeshGeometry` handed out.
	/// @return `false` for an out-of-range / already-released id (nothing is destroyed twice).
	/// @note Frame thread. Releasing a mesh a recorded-but-unsubmitted frame still references is a caller
	///       bug; the RHI's deferred destroy keeps it from becoming a GPU fault.
	virtual bool DestroyMeshGeometry(std::uint32_t MeshId) = 0;

	/// @brief The GPU geometry of an uploaded mesh (`{}` when `MeshId` is out of range or RELEASED).
	[[nodiscard]] virtual FMeshGeometry GetMeshGeometry(std::uint32_t MeshId) const noexcept = 0;

	/// @brief How many mesh slots hold live GPU buffers right now (`DestroyMeshGeometry` decrements it).
	///
	/// The observable that proves a release actually reclaimed VRAM rather than only dropping a mapping:
	/// a renderer that leaks geometry answers the same number forever.
	[[nodiscard]] virtual std::size_t GetLiveMeshGeometryCount() const noexcept = 0;

	// ── Vertex factories (the extensible vertex-binding policy) ─────────────────────────────
	//
	// A factory is a POLICY object, not a GPU resource. The renderer registers NO factory of its own:
	// a project-side plugin owns its factories and registers them, so the engine preset never assumes a
	// particular vertex layout. Registration stores the raw pointer and never owns it, so the
	// registering module MUST unregister before it unloads.

	/// @brief Registers a factory. `false` when it is null or already registered.
	virtual bool RegisterVertexFactory(IVertexFactory* Factory) = 0;

	/// @brief Unregisters a factory (it is never destroyed here). `false` when it was not registered.
	virtual bool UnregisterVertexFactory(IVertexFactory* Factory) = 0;

	/// @brief Finds a registered factory by its `TypeId` (`TypeToken<Tag>()`), or `nullptr`.
	[[nodiscard]] virtual const IVertexFactory* FindVertexFactory(const void* TypeId) const noexcept = 0;

	/// @brief Number of registered vertex factories (0 on a renderer with no project-side policy).
	[[nodiscard]] virtual std::size_t GetVertexFactoryCount() const noexcept = 0;

	// ── Named persistent render targets (the generic replacement for a hard-coded topology) ──

	/// @brief Creates or re-sizes the named target so every ring slot owns a matching texture.
	///
	/// @param Name  Stable project-side name (`"Scene3DColor"`, `"GameCompositeColor"`, ...).
	/// @param Desc  Descriptor every ring slot is created with. `DebugName` is read ONLY while creating.
	/// @return `true` when the target exists with exactly this descriptor on return. An identical
	///         descriptor is an O(1) no-op; a changed one creates the new per-slot set FIRST and only then
	///         destroys the previous one (RHI two-cycle deferred destroy), so a failure never leaves the
	///         renderer without a target.
	/// @note Frame thread (it creates GPU objects). Empty name / zero extent is rejected.
	virtual bool CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc) = 0;

	/// @brief Destroys every per-slot texture of `Name` (safe while frames are in flight).
	/// @return `false` when no target of that name existed.
	virtual bool DestroyRenderTarget(std::string_view Name) = 0;

	[[nodiscard]] virtual bool HasRenderTarget(std::string_view Name) const noexcept = 0;

	[[nodiscard]] virtual FRHIExtent2D GetRenderTargetExtent(std::string_view Name) const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat   GetRenderTargetFormat(std::string_view Name) const noexcept = 0;

	/// @brief This ring slot's texture for `Name` (an INVALID handle when the target does not exist).
	[[nodiscard]] virtual FRHITextureHandle GetRenderTargetTexture(std::string_view Name,
		std::size_t Slot) const noexcept = 0;

	/// @brief Number of registered named targets (diagnostics / hot-reload assertions).
	[[nodiscard]] virtual std::size_t GetRenderTargetCount() const noexcept = 0;

	/// @brief Creates or reuses a graphics pipeline by content hash.
	///
	/// The key covers the SPIR-V bytecode of both stages, the vertex layout, the colour/depth formats,
	/// the push-constant size and the depth/cull/winding state — everything that changes the created
	/// `VkPipeline`. The cached handle is owned by the renderer and released in `Shutdown()`, so a
	/// feature must NOT destroy it (a feature that needs exclusive ownership calls
	/// `IRHI::CreateGraphicsPipeline` directly instead).
	[[nodiscard]] virtual FRHIPipelineHandle GetOrCreateGraphicsPipeline(
		const FRHIGraphicsPipelineDesc& Desc) = 0;

	/// @brief Creates or reuses a COMPUTE pipeline by content hash.
	///
	/// Same ownership contract as the graphics cache: the handle belongs to the renderer and is released
	/// in `Shutdown()`, so a feature must NOT destroy it. The key covers the SPIR-V bytecode, the push
	/// constant size and the four Set 0 binding counts — everything that changes the created
	/// `VkComputePipeline`.
	[[nodiscard]] virtual FRHIComputePipelineHandle GetOrCreateComputePipeline(
		const FRHIComputePipelineDesc& Desc) = 0;

	/// @brief Number of cached COMPUTE pipelines (regression assertions for the compute PSO cache).
	[[nodiscard]] virtual std::size_t GetCachedComputePipelineCount() const noexcept = 0;

	/// @brief Copies the GPU timings of the most recently completed profiled frame.
	///
	/// At slot reuse the admission task converts the retired receipt's timestamps. For exact
	/// per-submission reads (including the last round of slots) use IRenderTimingsV1.
	///
	/// @param OutTimings Cleared, then filled with the measured passes in submission order.
	///        Empty when that round has no usable measurements.
	/// @return `true` when at least one pass timing is available.
	/// @note Thread safe: the published list is swapped under a lock, and the vector is copied out.
	virtual bool GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const = 0;

	/// @brief Copies the pass-role sequence the most recently COMPLETED frame recorded, in submission order.
	///
	/// This is the READ-ONLY VIEW of the frame-order contract's runtime half: the RDG appends each pass's
	/// `ERenderPassId` as it is added, one record per ring slot (so the buffer is a ring of depth
	/// `GetFramesInFlight()`), and the completed sequence of a slot is published when that slot is reused.
	/// @param OutOrder Cleared, then filled with one entry per recorded pass (untagged passes appear as
	///        `ERenderPassId::Unknown`, in the order they were added). Empty when nothing was recorded.
	/// @return `false` when the recording is compiled OUT (`MAHO_DO_CHECK == 0`, i.e. a Shipping build) or
	///         when no frame has completed yet. Recording is a CHECK-BUILD observable on purpose: a
	///         Shipping build pays nothing for it -- no vector, no ring, not even the append.
	/// @note Thread safe: the published copy is taken under a lock.
	/// @note This is the diagnostic half. The CONTRACT gate is `IsFrameOrderLegal` above, which is a pure
	///       function and therefore runs in `Samples/Sandbox` with no device and no plugin.
	[[nodiscard]] virtual bool GetExecutedPassOrder(std::vector<ERenderPassId>& OutOrder) const = 0;

	/// @brief The submit task of the last `BuildFrame`, invalid if no submit was scheduled.
	///
	/// The host waits it at the end of its own frame: the next `BeginFrameSlot` for the same ring
	/// position recycles that slot's command pools, which is only legal once this frame's submit (and
	/// therefore every recorded list) has been issued. If frame construction fails, drain
	/// any tasks it scheduled before releasing the CPU scene or its resources.
	[[nodiscard]] virtual FTaskHandle GetLastSubmitTaskHandle() const noexcept = 0;

	/// @brief Read after waiting the last submit task and before the next BuildFrame.
	/// A zero epoch means no GPU work was accepted, even when a join task exists.
	/// A nonzero epoch stays valid on presentation failure. Check the device generation
	/// and actual GPU completion before recycling storage. On an invalid task handle
	/// BuildFrame itself has already joined any recording work it started.
	[[nodiscard]] virtual FRHIFrameReceipt GetLastFrameReceipt() const noexcept = 0;

	/// @brief Whether `Initialize` has completed.
	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief The single-sourced `K`, so a feature can size its own per-slot ring identically.
	///
	/// It IS `IRHI::GetFramesInFlight()` (`0` before `Initialize`): this service keeps no ring depth of its
	/// own to drift from the device. A feature derives every per-slot array from this value and REFUSES an
	/// out-of-range slot; it must never clamp its own depth to a constant of its own.
	[[nodiscard]] virtual std::size_t GetFramesInFlight() const noexcept = 0;

	/// @brief Number of registered render features (hot-reload verification).
	[[nodiscard]] virtual std::size_t GetFeatureCount() const noexcept = 0;

	/// @brief Number of cached graphics pipelines (regression assertions for the PSO cache).
	[[nodiscard]] virtual std::size_t GetCachedPipelineCount() const noexcept = 0;

	/// @brief The window / swapchain size used by the CURRENT frame (the headless fallback otherwise).
	[[nodiscard]] virtual FRHIExtent2D GetSwapchainExtent() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the renderer service (`nullptr` when `Render` is not installed).
[[nodiscard]] inline IRenderService* GetRenderService() noexcept
{
	return GetService<IRenderService>();
}

/// @brief Upper bounds on graph declarations across all features in one frame.
/// Count distinct buffers and textures (including external imports) and all feature passes.
/// Render adds existing named targets and a possible present pass. Include names created during
/// setup in Textures. The plan reserves CPU records and sizes optional timestamp storage.
/// Actual render targets and buffers are still allocated from their declarations.
struct FRDGPlan
{
	std::uint64_t Buffers{};
	std::uint64_t Textures{};
	std::uint64_t Passes{};
};

/// @brief Optional companion to IRenderService. Keeps the original service vtable intact.
class IRenderGraphPlanV1
{
public:
	virtual ~IRenderGraphPlanV1() = default;

	/// Same frame, wait and receipt contract as IRenderService::BuildFrame. An unrepresentable
	/// plan is rejected before feature setup with no submit task and a zero receipt. Underestimates
	/// still use available capacity and follow the usual fail-frame path on exhaustion.
	virtual void BuildPlannedFrame(FTaskSystem& System, const FFrameAdvance& Adv, FRDGPlan Plan) = 0;
};

[[nodiscard]] inline IRenderGraphPlanV1* GetRenderGraphPlan() noexcept
{
	return GetService<IRenderGraphPlanV1>();
}

/// Two query indices per pass. Test before multiplying even for 64-bit forecasts.
[[nodiscard]] constexpr bool TimestampQueryCount(std::uint64_t Passes, std::uint32_t& Count) noexcept
{
	Count = 0;
	if (Passes > UINT32_MAX / 2u) return false;
	Count = static_cast<std::uint32_t>(Passes * 2u);
	return true;
}

/// Both endpoints must be available. The interval must be shorter than one counter period.
/// Equal timestamps are valid, and unsigned subtraction handles the 64-bit wrap directly.
[[nodiscard]] constexpr bool TimestampDelta(std::uint64_t Start, std::uint64_t End,
	std::uint32_t ValidBits, std::uint64_t& Delta) noexcept
{
	Delta = 0;
	if (!ValidBits || ValidBits > 64u) return false;
	Delta = (End - Start) & (UINT64_MAX >> (64u - ValidBits));
	return true;
}

struct FRDGTimedPass
{
	std::string PassName;
	std::uint32_t View{}; // 0 for work shared across views.
};

struct FRDGTimingSnapshot
{
	std::uint64_t FrameNumber{};
	FRHITimestampSnapshot Queries;
	// Pass i owns endpoints 2*i and 2*i+1. Check both availability bytes before conversion.
	std::vector<FRDGTimedPass> Passes;
};

/// Optional companion to IRenderService. See docs/ue_distill/RenderTimestampQueries.md.
class IRenderTimingsV1
{
public:
	virtual ~IRenderTimingsV1() = default;

	/// Serial setup only. Tags subsequent AddPass calls on this open graph, until changed.
	/// The owner restores 0 for shared work. Each graph opens with view 0.
	virtual bool SetTimingView(IRDGBuilder& Graph, std::uint32_t View) = 0;

	/// Frame owner only, after joining the submit task and before admitting this slot again.
	/// Never waits for the GPU. Returns a copy for the exact completed receipt, including any
	/// unavailable endpoints. False clears Out (unsupported, pending, stale or failed).
	virtual bool ReadGpuTimings(const FRHIFrameReceipt& Receipt, FRDGTimingSnapshot& Out) = 0;
};

[[nodiscard]] inline IRenderTimingsV1* GetRenderTimings() noexcept
{
	return GetService<IRenderTimingsV1>();
}

} // namespace Maho
