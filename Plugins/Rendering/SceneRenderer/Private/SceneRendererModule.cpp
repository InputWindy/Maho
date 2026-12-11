/// @file
/// @brief Anonymous `SceneRenderer.dll`: the DEFAULT GAME's 3D mesh pipeline, in two interchangeable forms
///        that share ONE set of shaders, uniforms and targets:
///
///          1. **`NanoMesh + GPUDriven` (the shipping default).** This feature registers an
///             `EGPUDrivenStageType::Gather` hook and, from inside `GPUDriven::SetupPassesForFrame`,
///             publishes the frame's REAL geometry as NanoMesh Cluster-LOD assets, its REAL albedo
///             textures as bindless materials, and its instances / view. `GPUDriven` then culls and draws
///             the whole scene with ONE multi-draw-indirect call. This feature records TWO passes of its
///             own besides that hand-off: the frame's REAL GPU compute skinning (`Prepare` hook, Wave
///             B2b / W4) and the virtual-shadow-map page chain + page raster (`Draw` hook, i.e. after the
///             plugin's depth prepass and before the colour pass that samples the page pool).
///          2. **The classic per-object path (`SceneRenderer.DrawMeshes`).** One `DrawIndexed` per primitive
///             with a directional Lambert + hemisphere ambient + Blinn-Phong shader. It is the fallback
///             whenever `GPUDriven.dll` is absent, `NanoMesh.dll` produced nothing, or the switch is
///             turned off (`r.GPUDriven.Instances = 0` / `MAHO_GPU_DRIVEN=0`).
///
/// Why the GATHER hook (and not `SetupPasses`) publishes the scene: within `ERenderFeatureStage::Scene3D`
/// the renderer walks features in REGISTRATION order, which the module manager's topological sort decides
/// and which a hot reload reverses. Publishing from `SetupPasses` therefore has a one-frame (or worse,
/// whole-frame) latency whenever `GPUDriven` happens to be registered first. `GPUDriven` runs the `Gather`
/// hook at the TOP of its own `SetupPassesForFrame` -- before its `HasWork()` gate -- so the data a hook
/// publishes is drawn in the SAME frame, whatever the install order, and even from an empty scene.
///
/// Design constraints (architecture red lines):
///   - An INDEPENDENT anonymous plugin: it links NO plugin `.lib` (only the header-only `*.Interfaces`
///     targets), so `Render.dll` / `SceneMirror.dll` / `RHI.dll` / `GPUDriven.dll` / `NanoMesh.dll` appear
///     in no PE import table of it.
///   - It owns no task graph and no worker pool: it contributes ONE pass (or none) to the host's flat RDG.
///   - Per-slot uniform buffer (`ViewProj + CameraPos + LightDirectionAndAmbient`, 96 B) + 80 B push
///     constants (`Model + BaseColor`) stay inside the 128-byte Mobile push-constant floor.
///   - `FrontFace = Clockwise` because `IMath::Perspective` flips Y for Vulkan's Y-down NDC, which
///     mirrors screen-space winding of the outward-CCW built-in geometry; `CullMode = Back`.
///   - Full runtime hot-unplug/hot-plug: the `Gather` hook is UNREGISTERED and the plugin's instance table
///     CLEARED before this DLL unloads, so `GPUDriven` never calls into an unmapped image and never keeps
///     drawing ghost geometry.

///
/// ── TU split ─────────────────────────────────────────────────────────────────────────────────────
/// This is the MODULE-LIFECYCLE translation unit of the plugin: `Startup` / `Shutdown`,
/// `InitializeResources` / `CreatePipelines` / `ReleaseResources`, the `GPUDriven` binding, the engine
/// material-service pump, and `SetupPasses` (the frame orchestration plus the classic per-object
/// fallback draw). It also carries the FOUR assembled-byte `static_assert`s, because this is the TU that
/// hands the stage bytes to `IShaderProgramLibrary::AcquireGlslStage` -- the guarantee belongs where the
/// pipeline is created, not only where the desc is defined.

#include "SceneRendererInternal.h"

// ── The BUILD-time proof of the four stage descriptions, asserted HERE as well ─────────────────────
//
// `SceneRendererShaders.h` (which no other translation unit can include: this plugin has no `Public/`, so
// there is no `SceneRenderer.Interfaces` to export its build-side include directories through) pins these
// facts next to each desc. They are repeated in the ONE TU that actually hands the bytes to
// `IShaderProgramLibrary::AcquireGlslStage`, so the guarantee does not depend on a reader trusting the
// header: a desc that could not be assembled -- or one whose part list is not exactly the pre-F2 splice's
// size -- breaks the build of THIS file, before any frame exists.
//
// The length is checked as a CLOSED FORM rather than against a literal number: `ReproducesPreF2Splice`
// compares the sum of the part list the assembler will append (no `#undef` / `#define` bytes: every block
// part carries an empty `Binding`) against the size the pre-F2 splice produced from the `.glsl` literal and
// its block table (text minus every marker, plus every declaration, plus ONE pushed line feed each).
static_assert(Maho::SceneRendererShaders::ReproducesPreF2Splice(
		Maho::SceneRendererShaders::KVertexProgramDesc, Maho::SceneRendererShaders::KVertexShaderLiteral,
		Maho::SceneRendererShaders::KVertexShaderBlocks),
	"SceneRenderer.Vertex: a legal desc whose assembled length IS the pre-F2 splice's (literal minus TWO "
	"markers, plus TWO declarations, plus TWO pushed line feeds)");
static_assert(Maho::SceneRendererShaders::ReproducesPreF2Splice(
		Maho::SceneRendererShaders::KFragmentProgramDesc, Maho::SceneRendererShaders::KFragmentShaderLiteral,
		Maho::SceneRendererShaders::KFragmentShaderBlocks),
	"SceneRenderer.Fragment: a legal desc whose assembled length IS the pre-F2 splice's");
static_assert(Maho::SceneRendererShaders::ReproducesPreF2Splice(
		Maho::SceneRendererShaders::KThinNormalVertexProgramDesc,
		Maho::SceneRendererShaders::KThinNormalVertexShaderLiteral,
		Maho::SceneRendererShaders::KThinNormalVertexShaderBlocks),
	"SceneRenderer.ThinNormalVertex: ONE `Preamble` part, so the assembled stage IS the `.glsl` byte for byte "
	"(no marker, no declaration, and therefore no pushed line feed)");
static_assert(Maho::SceneRendererShaders::ReproducesPreF2Splice(
		Maho::SceneRendererShaders::KThinNormalFragmentProgramDesc,
		Maho::SceneRendererShaders::KThinNormalFragmentShaderLiteral,
		Maho::SceneRendererShaders::KThinNormalFragmentShaderBlocks),
	"SceneRenderer.ThinNormalFragment: a legal desc whose assembled length IS the pre-F2 splice's");

using namespace Maho::SceneRendererInternal;

bool FSceneRendererModule::Startup(Maho::FModuleContext& Context)
{
	(void)Context;

	Maho::IRenderService* RenderService = Maho::GetRenderService();
	if (RenderService == nullptr)
	{
		MAHO_LOG_ERROR("SceneRenderer", "the IRenderService is absent (Render must be installed first)");
		return false;
	}

	// The shipping switch is registered HERE so it exists before the first frame and before any tool
	// reads it: ONE variable decides between the Cluster-LOD multi-draw and the classic per-object path.
	if (Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry())
	{
		(void)CVars->RegisterBool("r.GPUDriven.Instances", true,
			"Render static meshes through NanoMesh cluster LOD + GPUDriven's multi-draw instead of "
			"SceneRenderer's per-object pass");
	}

	if (!RenderService->RegisterFeature(this))
	{
		MAHO_LOG_ERROR("SceneRenderer", "RegisterFeature was rejected by the renderer");
		return false;
	}

	MAHO_LOG_INFO("SceneRenderer", "anonymous mesh feature registered (features={})",
		RenderService->GetFeatureCount());
	return true;
}

void FSceneRendererModule::Shutdown(Maho::FModuleContext& ModuleContext)
{
	(void)ModuleContext;

	// The module manager uninstalls dependents first, so Render is still alive here. Both paths release
	// the GPU objects before this DLL is unloaded.
	if (Maho::IRenderService* RenderService = Maho::GetRenderService())
	{
		(void)RenderService->UnregisterFeature(this);
	}
	else if (RHI != nullptr)
	{
		ReleaseResources(*RHI);
	}

	MAHO_LOG_INFO("SceneRenderer", "anonymous mesh feature shut down");
}

bool FSceneRendererModule::IsGPUDrivenRequested() const
{
	// The environment override is a CI / A/B hook, checked FIRST so a headless run can force either
	// renderer without editing a project ini (`_dupenv_s` because MSVC deprecates `getenv`).
	char*  Value  = nullptr;
	size_t Length = 0;
	if (_dupenv_s(&Value, &Length, "MAHO_GPU_DRIVEN") == 0 && Value != nullptr)
	{
		const bool bDisabled = (Value[0] == '0' && Value[1] == '\0');
		free(Value);
		return !bDisabled;
	}

	const Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry();
	const Maho::IConsoleVariable* Var =
		(CVars != nullptr) ? CVars->Find("r.GPUDriven.Instances") : nullptr;
	return (Var != nullptr) && Var->GetBool();
}

bool FSceneRendererModule::IsGPUDrivenAlive() const
{
	return Driven != nullptr && Maho::GetGPUDriven() == Driven;
}

bool FSceneRendererModule::EnsureGPUDriven()
{
	if (!bResourcesReady || Render == nullptr)
	{
		return false;
	}
	if (Driven != nullptr && !IsGPUDrivenAlive())
	{
		// The plugin was unloaded while this module stayed installed. Its `Shutdown` already wiped the
		// hook table (so `Gather` can never fire again), which means nothing here may be dereferenced:
		// the bookkeeping is dropped WITHOUT touching the dead service.
		MAHO_LOG_WARN("SceneRenderer",
			"GPUDriven.dll was unloaded under the mesh feature: dropping the hand-off state");
		bHookRegistered = false;
		bVsmHookRegistered = false;
		bSkinnedHookRegistered = false;
		bVsmPassPending = false;
		VsmFrameSnapshot.reset();
		VsmStateFrame = ~std::uint64_t{ 0 };
		RegisteredNanoMeshes.clear();
		RegisteredWholeMeshes.clear();
		TextureMaterialCache.clear();
		LastPublishedInstances.clear();
		// Wave B2b / W4: the skinning contexts own GPU handles, and the mesh windows they feed belonged to
		// a plugin that no longer exists. Both go now -- the handles released here and the windows simply
		// forgotten -- because a stale `MeshId` would address whatever range the NEXT plugin instance hands
		// out first, and a leaked context would outlive the device that created it.
		for (auto& Entry : DynamicSkinnedMeshes)
		{
			if (Entry.second.SkinningContext != nullptr)
			{
				Entry.second.SkinningContext->Release();
			}
		}
		DynamicSkinnedMeshes.clear();
		PendingGpuSkinDispatches.clear();
		FallbackMeshId      = Maho::KGPUDrivenInvalidMeshId;
		bFallbackRegistered = false;
		Driven    = nullptr;
		Stages    = nullptr;
		Materials = nullptr;
	}
	if (Driven != nullptr && bHookRegistered)
	{
		return true;
	}

	// A missing plugin / a switched-off CVar is NOT an error: the classic pass below owns the frame and
	// the picture is identical apart from the number of draw calls.
	if (!IsGPUDrivenRequested())
	{
		return false;
	}

	Maho::IGPUDrivenService* const Service = Maho::GetGPUDriven();
	Maho::IGPUDrivenStageRegistry* const Registry = Maho::GetGPUDrivenStageRegistry();
	if (Service == nullptr || Registry == nullptr)
	{
		return false;
	}

	// The project owns the capacity decision (it knows its scene), so the first frame that asks for the
	// plugin is what brings it up. `Initialize` is idempotent and survives a hot reload of THIS DLL.
	if (!Service->IsInitialized()
		&& !Service->Initialize(KProjectGPUDrivenInstances, KProjectGPUDrivenRanges))
	{
		MAHO_LOG_WARN("SceneRenderer", "GPUDriven::Initialize failed; keeping the classic draw path");
		return false;
	}
	Service->SetLodErrorThreshold(KDefaultLodErrorThreshold);

	if (!bHookRegistered)
	{
		const Maho::EGPUDrivenHookResult Result = Registry->RegisterHook(GatherHook);
		if (Result != Maho::EGPUDrivenHookResult::Accepted)
		{
			MAHO_LOG_WARN("SceneRenderer",
				"the Gather hook was rejected (result={}); keeping the classic draw path",
				static_cast<int>(Result));
			return false;
		}
		bHookRegistered = true;
	}

	// Round 5 / U2: the `Draw` hook that records `SceneRenderer.VirtualShadowMap`, registered at the SAME
	// point and for the same reason as the `Gather` hook -- the plugin's table is frame-static, and the
	// vtable lives in this DLL. It is NOT fatal when the slot is refused: the classic draw path still
	// runs, and `UpdateVirtualShadowMapState` withdraws the channel (`bVsmHookRegistered` stays false), so
	// the sun keeps its CSM instead of being handed to a mechanism that would never rasterise a page.
	if (!bVsmHookRegistered)
	{
		const Maho::EGPUDrivenHookResult Result = Registry->RegisterHook(VirtualShadowMapHook);
		if (Result != Maho::EGPUDrivenHookResult::Accepted)
		{
			if (!bVsmHookWarned)
			{
				bVsmHookWarned = true;
				MAHO_LOG_WARN("SceneRenderer",
					"the VirtualShadowMap Draw hook was rejected (result={}); the CSM keeps the sun shadow",
					static_cast<int>(Result));
			}
		}
		else
		{
			bVsmHookRegistered = true;
		}
	}

	Driven    = Service;
	Stages    = Registry;
	Materials = Maho::GetGPUDrivenMaterialRegistry();

	// ── Wave B2b / W4: the `Prepare` hook that records `SceneRenderer.GpuSkinning` ────────────────────
	//
	// Registered HERE (with the other two, at the same point and for the same reason: the plugin's table
	// is frame-static and the vtable lives in this DLL) and NOT fatal when the slot is refused: the
	// skinned instances still register their pool windows, they simply keep whatever pose the window
	// already holds, and `PendingGpuSkinDispatches` is drained by the next successful frame. Nothing else
	// in the frame depends on the slot, so a scene of static meshes is byte-identical either way.
	if (!bSkinnedHookRegistered)
	{
		const Maho::EGPUDrivenHookResult Result = Registry->RegisterHook(SkinnedComputeHook);
		if (Result == Maho::EGPUDrivenHookResult::Accepted)
		{
			bSkinnedHookRegistered = true;
		}
		else if (!bSkinnedHookWarned)
		{
			bSkinnedHookWarned = true;
			MAHO_LOG_WARN("SceneRenderer",
				"the GpuSkinning Prepare hook was rejected (result={}); character poses stay at the pose "
				"their pool window already holds",
				static_cast<int>(Result));
		}
	}
	return true;
}

void FSceneRendererModule::ReleaseGPUDriven()
{
	// A plugin that was already unloaded owns none of these pointers any more: releasing through them
	// would be a use-after-unload, and its own `Shutdown` has already wiped the hook table and the
	// resident scene. Only the CPU-side bookkeeping is cleared in that case.
	const bool bAlive = IsGPUDrivenAlive();

	// 1) The HOOK first: its vtable lives in this DLL, and `GPUDriven` must never call into an image the
	//    module manager is about to unmap. `UnregisterHook` also makes the frame-static table safe.
	if (bHookRegistered && bAlive && Stages != nullptr)
	{
		(void)Stages->UnregisterHook(GatherHook);
	}
	bHookRegistered = false;

	// Round 5 / U2: the `Draw` hook is unregistered in the SAME block and for the same reason (its vtable
	// dies with this DLL). It goes even when `Gather` was never registered, because a partial registration
	// is exactly the state a refused `Gather` leaves behind.
	if (bVsmHookRegistered && bAlive && Stages != nullptr)
	{
		(void)Stages->UnregisterHook(VirtualShadowMapHook);
	}
	bVsmHookRegistered = false;
	bVsmPassPending   = false;
	VsmFrameSnapshot.reset();

	// Wave B2b / W4: the `GpuSkinning` `Prepare` hook is unregistered in the SAME block and for the same
	// reason -- its vtable dies with this DLL and `GPUDriven` would call into an unmapped image.
	if (bSkinnedHookRegistered && bAlive && Stages != nullptr)
	{
		(void)Stages->UnregisterHook(SkinnedComputeHook);
	}
	bSkinnedHookRegistered = false;
	PendingGpuSkinDispatches.clear();

	if (bAlive && Driven != nullptr)
	{
		// 2) No ghost geometry: the plugin keeps drawing whatever its resident table holds, so an
		//    unplugged publisher must clear it explicitly instead of leaving the last frame's scene up.
		Driven->SetInstances({});

		// 3) Every cluster run and the fallback window go back to the pool, so a hot re-plug starts from
		//    the same footprint as a cold start (the sub-allocators merge the released windows).
		for (const auto& Entry : RegisteredNanoMeshes)
		{
			(void)Driven->UnregisterNanoMesh(Entry.second);
		}
		if (bFallbackRegistered && FallbackMeshId != Maho::KGPUDrivenInvalidMeshId)
		{
			(void)Driven->UnregisterMesh(FallbackMeshId);
		}
		// 3b) The WHOLE-MESH windows go back too. They are ordinary 1-range registrations, but they were
		//     sub-allocated from the same pool: leaving them behind would keep a whole level's geometry
		//     resident across a hot re-plug (and the re-registration would then double it).
		for (const auto& Entry : RegisteredWholeMeshes)
		{
			if (Entry.second != Maho::KGPUDrivenInvalidMeshId)
			{
				(void)Driven->UnregisterMesh(Entry.second);
			}
		}

		// 3c) Wave B2b-2 / W4: the DYNAMIC SKINNED windows. A character's mesh is an ordinary `RegisterMesh`
		//     window sub-allocated from this very pool, and unlike every other mesh this feature owns it is
		//     rewritten every frame -- so leaving it resident across a hot unplug would leak one window per
		//     character for the lifetime of the plugin (and keep re-uploading a window nothing draws).
		for (const auto& Entry : DynamicSkinnedMeshes)
		{
			if (Entry.second.MeshId != Maho::KGPUDrivenInvalidMeshId)
			{
				(void)Driven->UnregisterMesh(Entry.second.MeshId);
			}
		}
	}
	// Wave B2b / W4: the GPU skinning CONTEXTS are released UNCONDITIONALLY, outside the `bAlive` block:
	// their buffers and pipeline belong to the RHI DEVICE, not to the plugin, and this is the last window
	// before `IRHI::ShutdownDevice` in which they can be handed back (R14: 0 leaked handles). Skipping
	// them because `GPUDriven` happened to unload first would leak four GPU objects per character.
	for (auto& Entry : DynamicSkinnedMeshes)
	{
		if (Entry.second.SkinningContext != nullptr)
		{
			Entry.second.SkinningContext->Release();
		}
	}
	RegisteredNanoMeshes.clear();
	RegisteredWholeMeshes.clear();
	// Wave B2b-2: the CPU half of the skinned cache goes with the windows it describes.
	DynamicSkinnedMeshes.clear();
	// ... and so does any dispatch still queued for a frame that will now never record it.
	PendingGpuSkinDispatches.clear();

	if (bAlive && Materials != nullptr)
	{
		// 4) The bindless albedo slots belong to the materials, so releasing the ids releases them. BOTH
		//    caches are drained: the legacy albedo-keyed one AND the 3A surface-keyed one, or a hot unplug
		//    would leak one material id (and up to three bindless slots) per distinct physical surface.
		for (const auto& Entry : TextureMaterialCache)
		{
			Materials->UnregisterMaterial(Entry.second);
		}
		for (const auto& Entry : SurfaceMaterialCache)
		{
			Materials->UnregisterMaterial(Entry.second);
		}
	}
	TextureMaterialCache.clear();
	SurfaceMaterialCache.clear();
	LastPublishedLights.clear();

	FallbackMeshId       = Maho::KGPUDrivenInvalidMeshId;
	bFallbackRegistered  = false;
	LastPublishedInstances.clear();
	Driven    = nullptr;
	Stages    = nullptr;
	Materials = nullptr;
}

bool FSceneRendererModule::InitializeResources(Maho::IRenderService& InRender, Maho::IRHI& InRHI)
{
	// Re-initialization after a hot re-plug: drop whatever a previous instance left behind.
	ReleaseResources(InRHI);

	Render = &InRender;
	RHI    = &InRHI;

	// The two blocks the vertex stage declares sit at their marker positions (scene block first, then the
	// per-draw push range) and the fragment stage re-declares the scene block -- both are now DATA:
	// `BuildSceneRenderer*Source()` is ONE `AssembleShaderProgram` call over a `constexpr` desc
	// (`SceneRendererShaders.h`), so the stage's bytes are a traversal of the part list rather than a
	// `find("//@MAHO_UBO_BLOCK@")` per declaration. The marker count, the `#version 450` position and the
	// assembled length of each stage are pinned there by `static_assert`s, i.e. at BUILD time.
	const std::string VertexSource = Maho::SceneRendererShaders::BuildSceneRendererVertexSource();
	std::string VertexDiagnostic;
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr
		|| !ShaderLib->AcquireGlslStage(VertexSource, Maho::EShaderStageType::Vertex,
			"SceneRenderer.Mesh.Vertex", VertexSpirv, &VertexDiagnostic))
	{
		MAHO_LOG_ERROR("SceneRenderer", "vertex shader compilation failed: {}",
			VertexDiagnostic.empty() ? std::string("the ShaderProgram service is not installed")
									 : VertexDiagnostic);
		return false;
	}
	const std::string FragmentSource = Maho::SceneRendererShaders::BuildSceneRendererFragmentSource();
	std::string FragmentDiagnostic;
	if (!ShaderLib->AcquireGlslStage(FragmentSource, Maho::EShaderStageType::Fragment,
			"SceneRenderer.Mesh.Fragment", FragmentSpirv, &FragmentDiagnostic))
	{
		MAHO_LOG_ERROR("SceneRenderer", "fragment shader compilation failed: {}",
			FragmentDiagnostic.empty() ? std::string("the ShaderProgram service is not installed")
									   : FragmentDiagnostic);
		return false;
	}

	// 1x1 white fallback albedo: `UploadTexture` with the default region (Extent == {0,0,0}) uploads the
	// WHOLE mip, which for a 1x1 texture is exactly the one texel below.
	Maho::FRHITextureDesc WhiteDesc{};
	WhiteDesc.Width     = 1;
	WhiteDesc.Height    = 1;
	WhiteDesc.MipLevels = 1;
	WhiteDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	WhiteDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	WhiteDesc.DebugName = "SceneRenderer.White";
	WhiteTexture        = RHI->CreateTexture(WhiteDesc);
	if (!WhiteTexture.IsValid())
	{
		MAHO_LOG_ERROR("SceneRenderer", "1x1 white fallback texture creation failed");
		ReleaseResources(InRHI);
		return false;
	}
	const std::byte WhiteTexel[4] = { std::byte{ 0xFF }, std::byte{ 0xFF }, std::byte{ 0xFF },
		std::byte{ 0xFF } };
	if (!RHI->UploadTexture(WhiteTexture, std::span<const std::byte>(WhiteTexel, 4)))
	{
		MAHO_LOG_ERROR("SceneRenderer", "1x1 white fallback texture upload failed");
		ReleaseResources(InRHI);
		return false;
	}

	const std::size_t FramesInFlight = Render->GetFramesInFlight();
	SlotCount = (std::max)(std::size_t{ 1 }, (std::min)(FramesInFlight, KMaxFeatureSlots));

	for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
	{
		Maho::FRHIBufferDesc UniformDesc{};
		UniformDesc.SizeBytes = KSceneUniformBytes;
		UniformDesc.Usage     = Maho::ERHIBufferUsage::Uniform;
		// Persistently mapped: the execute body writes the uniform block directly, with no staging copy
		// and no lock. `Render::BuildFrame` already waited this slot's fence, so no GPU read is in flight.
		UniformDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		UniformDesc.DebugName = "SceneRenderer.SceneUniform";
		SceneUniformBuffers[Slot] = RHI->CreateBuffer(UniformDesc);
		if (!SceneUniformBuffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR("SceneRenderer", "per-slot scene uniform buffer creation failed (slot={})", Slot);
			ReleaseResources(InRHI);
			return false;
		}

		// Gap #4 / 4.3: the thin G-buffer pass's own block. A SEPARATE per-slot buffer on purpose: the
		// classic draw path writes `SceneUniformBuffers[Slot]` from ITS execute body, and sharing one block
		// between two passes that record on two different workers would be a data race on the mapping.
		Maho::FRHIBufferDesc ThinDesc{};
		ThinDesc.SizeBytes = sizeof(FThinNormalUniforms);
		ThinDesc.Usage     = Maho::ERHIBufferUsage::Uniform;
		ThinDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		ThinDesc.DebugName = "SceneRenderer.ThinNormalUniform";
		ThinNormalUniformBuffers[Slot] = RHI->CreateBuffer(ThinDesc);
		if (!ThinNormalUniformBuffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR("SceneRenderer", "per-slot thin normal uniform buffer creation failed (slot={})",
				Slot);
			ReleaseResources(InRHI);
			return false;
		}
	}

	bResourcesReady = true;

	// Install the `Gather` hook NOW (not on the first frame): from the very first `BuildFrame` the plugin
	// sees this feature's data inside its own setup, so there is no first-frame delay to explain away.
	if (EnsureGPUDriven())
	{
		MAHO_LOG_INFO("SceneRenderer",
			"GPU-Driven pipeline armed: NanoMesh cluster LOD + one multi-draw (lodError={})",
			KDefaultLodErrorThreshold);
	}
	else
	{
		MAHO_LOG_INFO("SceneRenderer", "classic per-object draw path armed (GPUDriven unavailable or off)");
	}

	// A pipeline needs the standard factory AND at least one uploaded geometry. When the render kit has
	// not initialized yet (the normal order: `Render->Initialize` runs feature init, then
	// `RenderKit->Initialize` registers the factory / uploads the meshes) this defers to the first frame.
	if (!CreatePipelines())
	{
		MAHO_LOG_INFO("SceneRenderer",
			"pipelines deferred until RenderKit is initialized ({} ring slots, push constants {} B)",
			SlotCount, KObjectPushConstantBytes);
	}
	return true;
}

bool FSceneRendererModule::CreatePipelines()
{
	if (Render == nullptr || RHI == nullptr || !bResourcesReady)
	{
		return false;
	}
	if (Pipeline.IsValid() && BlendPipeline.IsValid())
	{
		return true;
	}

	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const Maho::IVertexFactory* const VertexFactory = (Kit != nullptr) ? Kit->GetLocalVertexFactory()
		: Render->FindVertexFactory(Maho::TypeToken<Maho::FLocalVertexFactoryTag>());
	if (VertexFactory == nullptr)
	{
		return false;
	}
	VertexFactoryPtr = VertexFactory;

	const Maho::FMeshGeometry SampleGeometry = Render->GetMeshGeometry(0);
	if (!SampleGeometry.IsValid())
	{
		return false;
	}

	Maho::FVertexInputLayout InputLayout;
	if (!VertexFactory->BuildInputLayout(SampleGeometry, Maho::EVertexFactoryPassType::Default,
			InputLayout)
		|| InputLayout.Bindings.empty() || InputLayout.Attributes.empty())
	{
		MAHO_LOG_ERROR("SceneRenderer", "vertex factory '{}' produced an empty Default layout",
			VertexFactory->GetName());
		return false;
	}

	Maho::FRHIGraphicsPipelineDesc PipelineDesc{};
	PipelineDesc.VertexSpirv         = VertexSpirv;
	PipelineDesc.FragmentSpirv       = FragmentSpirv;
	PipelineDesc.VertexBindings      = InputLayout.Bindings;
	PipelineDesc.VertexAttributes    = InputLayout.Attributes;
	PipelineDesc.ColorFormat         = (Kit != nullptr) ? Kit->GetSceneColorFormat()
		: Maho::ERHIFormat::R8G8B8A8_UNorm;
	PipelineDesc.DepthFormat         = (Kit != nullptr) ? Kit->GetSceneDepthFormat()
		: Maho::ERHIFormat::D32_SFloat;
	PipelineDesc.PushConstantBytes   = KObjectPushConstantBytes;
	// The UBO count is derived from the generated binding: `MeshSceneUniform.block` declares binding 0,
	// so the descriptor-set layout is `0 .. KMeshSceneBinding` -- the same number `BindUniformBuffer`
	// below receives. Neither site holds a copy of it.
	PipelineDesc.UniformBindingCount =
		static_cast<std::uint32_t>(Maho::SceneRendererDetail::KMeshSceneBinding) + 1u;
	// One sampled texture (the albedo map) => Set 0 = { binding 0: UBO, binding 4: sampler }.
	PipelineDesc.SampledTextureBindingCount = 1;
	PipelineDesc.bDepthTest          = true;
	PipelineDesc.bDepthWrite         = true;
	// Reverse-Z: the near plane is 1.0 and the far plane is 0.0, so "closer" means GREATER.
	PipelineDesc.DepthCompareOp      = Maho::ERHICompareOp::Greater;
	PipelineDesc.CullMode            = Maho::ERHICullMode::Back;
	// `IMath::Perspective` flips Y for Vulkan, which mirrors screen-space winding: the outward-CCW
	// geometry therefore appears CLOCKWISE in NDC.
	PipelineDesc.FrontFace           = Maho::ERHIFrontFace::Clockwise;
	PipelineDesc.bAlphaBlend         = false;
	PipelineDesc.DebugName           = "SceneRenderer.Lambert";

	Pipeline = Render->GetOrCreateGraphicsPipeline(PipelineDesc);
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_ERROR("SceneRenderer", "3D graphics pipeline creation failed");
		Pipeline = {};
		return false;
	}

	// The alpha-blended twin: same shader / layout, standard `SrcAlpha / OneMinusSrcAlpha` blending and
	// no depth write, so translucent surfaces never occlude what is behind them. It is a SECOND cache
	// entry on purpose -- that is what proves `SampledTextureBindingCount` / `bAlphaBlend` are part of
	// the PSO key instead of collapsing onto the opaque pipeline.
	PipelineDesc.bDepthWrite = false;
	PipelineDesc.bAlphaBlend = true;
	PipelineDesc.DebugName   = "SceneRenderer.LambertTransparent";
	BlendPipeline            = Render->GetOrCreateGraphicsPipeline(PipelineDesc);
	if (!BlendPipeline.IsValid())
	{
		MAHO_LOG_ERROR("SceneRenderer", "alpha-blended 3D pipeline creation failed");
		BlendPipeline = {};
		return false;
	}

	MAHO_LOG_INFO("SceneRenderer", "pipelines ready (factory '{}', {} ring slots)", VertexFactory->GetName(),
		SlotCount);
	return true;
}

void FSceneRendererModule::ReleaseResources(Maho::IRHI& InRHI)
{
	// ── WITHDRAW the two optional channels BEFORE their producers die ─────────────────────────────────
	//
	// `GPUDriven` caches the published `FGPUDrivenSurfaceCacheGiDesc` / `FGPUDrivenVirtualShadowMapDesc`
	// BY VALUE, and the renderer runs `Scene3D` features in REGISTRATION order. After a hot re-plug this
	// module is appended, so `GPUDriven::SetupPasses` (which records the draw) runs BEFORE this feature
	// republishes -- and the frame in between would arm the `GD_VIRTUAL_SHADOW_MAP` variant from a page
	// table / pool that `VirtualShadowMap->Shutdown()` (below) just destroyed. That is a descriptor bound
	// to a dead handle: a Vulkan validation error, not merely one wrong frame.
	//
	// An explicit withdraw makes the next frame's draw select the plain / CSM variant, which is exactly
	// the "producer absent" contract both descriptors document.
	if (Driven != nullptr)
	{
		Driven->SetSurfaceCacheGi({});
		Driven->SetSurfaceCacheGiEnabled(false);
		Driven->SetVirtualShadowMap({});
		Driven->SetVirtualShadowMapEnabled(false);
	}

	// The SurfaceCache objects this feature registered are ITS OWN: the service outlives this DLL (only
	// `SceneRenderer` is unplugged), so an object left registered would keep its atlas rects and cards
	// forever. On the next plug the same primitives would then be registered AGAIN -- doubling the card
	// table and forcing the cache to evict live cards to make room, which is what turned a hot reload into
	// a card-table churn.
	if (Maho::ISurfaceCacheService* const Cache = Maho::GetSurfaceCache())
	{
		if (Cache->IsInitialized())
		{
			for (const FGiObject& Object : GiObjects)
			{
				if (Object.ObjectId != Maho::KSurfaceCacheInvalidIndex)
				{
					(void)Cache->UnregisterObject(Object.ObjectId);
				}
			}
		}
	}
	GiObjects.clear();
	GiPendingUploads.clear();
	GiPendingBuffers.clear();
	SurfaceCache             = nullptr;
	bGiLastPublishedUsable   = false;
	bSurfaceCacheGiLogged    = false;
	bSurfaceCacheGiWarned    = false;
	bGiSkyShDirty            = true;
	bGiSkyCubeBakePending    = true;

	// Gap #2 / 2.1: the `VoxelSDF` clipmap is shut down HERE, while the device is still alive.
	//
	// It is the same ownership rule as the virtual-shadow-map block below (`ReleaseResources` is the last
	// window before `IRHI::ShutdownDevice`), and it must run BEFORE the GD hand-off release below, because
	// the `SurfaceCache` relight can sample the clipmap on the frame between the two.
	//
	// `ReleaseOwnedVoxelSdf` is a no-op when somebody else initialized the service, so a host that brought
	// its own up keeps it -- exactly like `RenderKit`'s `bOwnedAtmosphereInit`.
	ReleaseOwnedVoxelSdf();
	VoxelSdf = nullptr;

	// The GPU-Driven hand-off goes FIRST and in its documented order (hook -> instances -> meshes ->
	// materials), because the plugin is a SEPARATE DLL that outlives this one.
	ReleaseGPUDriven();

	// Wave 2A: the virtual-shadow-map mechanism is torn down HERE, while the device is still alive.
	//
	// It owns the physical pool, its four SSBOs and its three pipelines, and it is a pure mechanism with no
	// `IRenderFeature` of its own -- so nothing else would ever release them before `IRHI::ShutdownDevice`.
	// Leaving that to the module manager's shutdown would be too late by construction: the RHI reclaims its
	// handles first, and the mechanism's own teardown would then destroy dead handles.
	//
	// The service is re-PROBED instead of read from the cached pointer: `VirtualShadowMap.dll` is installed
	// after this plugin, so a hot-uninstall reaches it first and a cached pointer would already dangle.
	if (Maho::IVirtualShadowMapService* const VsmService = Maho::GetVirtualShadowMap();
		VsmService != nullptr && VsmService->IsInitialized())
	{
		VsmService->Shutdown();
	}
	VirtualShadowMap = nullptr;
	if (VsmCasterBuffer.IsValid())
	{
		InRHI.DestroyBuffer(VsmCasterBuffer);
	}
	VsmCasterBuffer    = {};
	VsmCasterCapacity  = 0u;
	VsmCasterVertexCount = 0u;
	VsmCasterPositions.clear();
	VsmMeshCasters.clear();
	VsmMeshCasterTriangles  = 0u;
	VsmMeshCasterCandidates = 0u;
	VsmReceivers.clear();
	// The published view DIES with the list it mirrors: keeping it would let a reloaded mechanism receive
	// a frame's worth of receiver samples from a scene this module no longer has.
	VsmReceiverView.reset();
	bVsmCastersDirty     = false;
	bVsmSceneBuilt       = false;
	bVsmPoolInShaderRead = false;
	// Round 5 / U2: the state/pass split's bookkeeping dies with the mechanism. A stale `VsmFrameSnapshot`
	// would keep a scene alive past the module that produced it, and a stale `VsmStateFrame` would make the
	// next frame's update a no-op against state nobody refreshed.
	bVsmPassPending      = false;
	VsmFrameSnapshot.reset();
	VsmStateFrame        = ~std::uint64_t{ 0 };
	bVirtualShadowMapLogged = false;
	VsmArmedFrameCount      = 0u;

	// ── Gap #4 / 4.3: the thin G-buffer producer's own GPU objects ────────────────────────────────────
	//
	// The PIPELINE is the renderer's (`GetOrCreateGraphicsPipeline` caches it and `IRenderService::Shutdown`
	// releases it), so only the per-slot uniform ring is ours to free -- and the published handle is
	// WITHDRAWN unconditionally, or the next frame would hand the reflection tracer a target whose pass no
	// longer exists.
	GiNormalRoughnessTarget = {};
	for (Maho::FRHIBufferHandle& Buffer : ThinNormalUniformBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	ThinNormalPipeline = {};
	ThinNormalVertexSpirv.clear();
	ThinNormalFragmentSpirv.clear();
	bThinNormalLogged = false;

	for (Maho::FRHIBufferHandle& Buffer : SceneUniformBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}

	if (WhiteTexture.IsValid())
	{
		InRHI.DestroyTexture(WhiteTexture);
	}
	WhiteTexture = {};

	// The pipelines are CACHED BY THE RENDERER (`GetOrCreateGraphicsPipeline`): they survive a hot reload
	// and are released in `IRenderService::Shutdown`, so this feature never destroys them.
	Pipeline         = {};
	BlendPipeline    = {};
	VertexSpirv.clear();
	FragmentSpirv.clear();
	SlotCount        = 0;
	bResourcesReady  = false;
	Render           = nullptr;
	RHI              = nullptr;
	VertexFactoryPtr = nullptr;
	LastPublishedInstances.clear();
	LastPublishedPrimitives.clear();
	LastPrimitiveSpans.clear();
	bLastPhysicalSurface    = false;
	bGPUDrivenHandoffLogged = false;
	bFallbackLogged         = false;
	bHdrHandoffLogged       = false;
}

void FSceneRendererModule::DriveMaterialService(std::size_t FrameSlot)
{
	// Re-resolved EVERY frame on purpose (the same rule `SurfaceCache` and `VirtualShadowMap` follow): a
	// hot-plugged / hot-unplugged `Material.dll` must be picked up on the very next frame, and the probe is a
	// header-only null check so it costs nothing when the plugin is not installed.
	MaterialProvider = Maho::GetMaterialService();
	if (MaterialProvider == nullptr || !MaterialProvider->IsGpuReady())
	{
		// No engine material service, or it has no device. Nothing below may run: pumping is harmless but the
		// FLUSH targets a `MaterialParamSSBO` that does not exist, and this is a per-frame path.
		return;
	}

	// 1) Advance the permutation jobs. This is what moves a material from `Pending` (drawn with the shipped
	//    checkerboard proxy) to `Ready` (its own pipeline), bounded by the service's own
	//    `MaxCompilesPerPump` so a 453-material level spreads its compiles over a handful of frames instead of
	//    stalling one. Doing it BEFORE the flush matters: a job that is still compiling has no pipeline, and
	//    a parameter upload for it would have nowhere to land.
	MaterialProvider->PumpAsyncCompilations(FrameSlot);

	// 2) Upload only the DIRTY parameter ranges of THIS ring slot. The slot is what the frame's draws sample,
	//    so flushing into another one would present a one-frame-late (or torn) parameter edit.
	MaterialProvider->FlushDirtyParameters(FrameSlot);

	// 3) One structured line, printed once, naming what the bridge really attached to. A picture cannot show
	//    "the material plugin is installed but nothing was ever registered", so the numbers are published.
	const Maho::FMaterialServiceStats Stats = MaterialProvider->GetStats();
	if (!bMaterialBridgeLogged && (Stats.MaterialCount > 0u || Stats.InstanceCount > 0u))
	{
		bMaterialBridgeLogged = true;
		MaterialBridgeLastMaterials = Stats.MaterialCount;
		MaterialBridgeLastInstances = Stats.InstanceCount;
		MAHO_LOG_INFO("SceneRenderer",
			"MaterialService bridge: pumping {} masters / {} instances every frame (frame slot {}, {} "
			"permutation(s) pending, {} compiled, GPU-ready {})",
			Stats.MaterialCount, Stats.InstanceCount, FrameSlot, Stats.PendingCompiles,
			Stats.ShaderCompileCount, Stats.bGpuReady ? 1 : 0);
	}
}

void FSceneRendererModule::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{	(void)Adv;

	if (!bResourcesReady || Render == nullptr)
	{
		return;
	}

	// ── Gap #1 / 1.3: the ENGINE material service runs FIRST, once per frame ───────────────────────────
	//
	// Before anything else, and for the same reason `DriveSurfaceCacheGi` runs before the draw: what this step
	// publishes (the compiled permutations and the flushed parameters of the current ring slot) is what the
	// frame CONSUMES. A pump that ran after the draw would arm a permutation one frame late, and a parameter
	// flush that ran after it would upload into the slot the frame has already finished reading.
	DriveMaterialService(Adv.Slot);

	// W0.2 / M10-G1: the SurfaceCache GI channel is driven BEFORE the draw path branches, because it is
	// what the draw path CONSUMES: the `GD_SURFACE_CACHE_GI` variant is armed from the state published
	// here, so a publication that happened after the draw would arm the variant one frame late.
	DriveSurfaceCacheGi(RDG);

	// Wave 2A / S1..S7 + Round 5 / U2: the virtual-shadow-map channel contributes its STATE here and
	// NOTHING else. The pass itself is recorded from this feature's `Draw` stage hook
	// (`FVirtualShadowMapHook::OnStageRecord`), which `GPUDriven` fires after the frame's depth prepass and
	// before the colour pass that samples the page pool -- recording it from `SetupPasses` was both one
	// frame early for the depth it reprojects and unordered against the draw it feeds.
	//
	// The state update must be finished before the main view is built (`PublishViews`), because that build
	// reads `bVsmEffectiveEnabled` to decide between the VSM and the four CSM cascades. The `Gather` hook
	// performs the same idempotent update immediately before the build, so the order holds whichever way
	// the renderer's topological sort put this feature and `GPUDriven`.
	(void)EnsureGPUDriven();
	UpdateVirtualShadowMapState(Adv.Frame);

	// Gap #2 / 2.2: Lumen SPG + the roughness-adaptive hybrid reflections, recorded LAST.
	//
	// They are the only two passes in this feature that read the SHADED SCENE (depth + HDR colour), so
	// they belong after everything that writes it -- the opaque draw above, and (by insertion order)
	// before the `Atmosphere.SkyPass` / the post chain that `RenderKit` records later. Their results are
	// published on the NEXT frame's GI descriptor, which is the documented one-frame latency of the
	// screen-probe / reflection history.
	{
		Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
		if (Kit != nullptr)
		{
			// Gap #4 / 4.3: the PRODUCER runs first and in the same breath as the consumer, so the tracer
			// can never be handed a target this frame did not write. It is a full-screen depth-reconstruct
			// pass, so it costs one triangle and no geometry; when the kit has no HDR pipeline (its only
			// owner) the call publishes nothing and the trace below is skipped exactly as before.
			if (Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror())
			{
				const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
					Mirror->AcquireLatestSnapshot();
				if (Snapshot)
				{
					RecordThinNormalRoughness(RDG, Kit->GetRenderExtent(), *Snapshot);
				}
			}
			DriveSurfaceCacheIndirect(RDG, Kit->GetRenderExtent());
		}
	}

	// Resolve the plugin / the switch on EVERY frame: a hot-unplugged `GPUDriven` (or a CVar flipped at
	// run time) must fall back to the classic pass on the very next frame instead of leaving the target
	// cleared and empty.
	if (EnsureGPUDriven())
	{
		// The scene was published from inside `GPUDriven::SetupPassesForFrame` (the `Gather` hook), which
		// runs BEFORE the plugin's `HasWork()` gate -- same frame, whatever the registration order. Adding
		// our own pass here would draw the scene a second time, so this feature contributes NOTHING and the
		// plugin's `GPUDriven.Draw.*` nodes are the 3D pass of the frame.
		return;
	}

	// The first frame after `RenderKit::Initialize`: the factory / geometry exist now, so the deferred
	// pipeline is created here (once; later frames take the `IsValid()` fast path).
	if (!CreatePipelines())
	{
		return;
	}

	const Maho::FRDGTextureHandle ColorHandle = RDG.ImportRenderTarget(Maho::KRTScene3DColor);
	const Maho::FRDGTextureHandle DepthHandle = RDG.ImportRenderTarget(Maho::KRTScene3DDepth);
	// The extent belongs to the IMPORTED target: in a game it is the window size, in an editor it is the
	// viewport panel's own size, so the aspect ratio / render area / scissor follow the target instead of
	// the window.
	const Maho::FRHIExtent2D      TargetExtent = RDG.GetTextureExtent(ColorHandle);
	Maho::IRenderService* const   RenderService = Render;
	const Maho::FRHIPipelineHandle PipelineHandle = Pipeline;
	const Maho::FRHIPipelineHandle BlendPipelineHandle = BlendPipeline;
	const Maho::FRHITextureHandle  WhiteTextureHandle = WhiteTexture;
	// Captured by VALUE into the execute body: the binding policy is the renderer's object, so a raw
	// pointer is only read here (a hot-unloaded SceneRenderer.dll must not leave a dangling capture, and a
	// captured pointer to a renderer-owned factory cannot dangle while the renderer is running).
	const Maho::IVertexFactory* const Factory = VertexFactoryPtr;

	(void)RDG.AddPass("SceneRenderer.DrawMeshes",
		[this, ColorHandle, DepthHandle, TargetExtent, RenderService, PipelineHandle, BlendPipelineHandle,
			WhiteTextureHandle, Factory](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			// Both targets are ALREADY in their attachment layouts because the clear pass wrote them
			// first: the RDG inserts no redundant barrier here, it only derives the load-op ordering.
			Pass.WriteTexture(ColorHandle, Maho::ERHITextureState::ColorAttachment);
			Pass.WriteTexture(DepthHandle, Maho::ERHITextureState::DepthStencilAttachment);

			return [this, ColorHandle, DepthHandle, TargetExtent, RenderService, PipelineHandle,
					   BlendPipelineHandle, WhiteTextureHandle,
					   Factory](const Maho::FRDGPassContext& Context)
			{
				Maho::ISceneMirror* Mirror = Maho::GetSceneMirror();
				if (Mirror == nullptr)
				{
					return;
				}

				// Immutable snapshot handoff: the renderer therefore always reads the NEWEST published
				// scene, never a frame-old copy.
				const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
					Mirror->AcquireLatestSnapshot();
				if (!Snapshot || Snapshot->Primitives.empty())
				{
					return;
				}
				if (TargetExtent.Width == 0 || TargetExtent.Height == 0)
				{
					return;
				}
				if (Context.Slot >= SlotCount)
				{
					return;
				}

				Maho::IRHICommandList& Commands = Context.CommandList;
				Maho::IRHI* const      Rhi      = Maho::GetRHI();
				if (Rhi == nullptr)
				{
					return;
				}

				// Aspect ratio belongs to the RENDER TARGET: derived every frame from the live extent.
				const float Aspect = static_cast<float>(TargetExtent.Width)
					/ static_cast<float>(TargetExtent.Height);
				const Maho::FRenderCamera& Camera = Snapshot->Camera;

				FSceneUniform Uniform{};
				Uniform.ViewProj = Maho::FMat4::Perspective(Camera.FovYRadians, Aspect, Camera.NearZ,
					Camera.FarZ)
					* Camera.ViewMatrix;
				Uniform.CameraPos = Maho::FVec4{ Camera.Position, 1.0f };

				const Maho::FVec3 ToLight = Maho::FVec3{ 0.35f, 0.85f, 0.40f }.Normalized();
				Uniform.LightDirectionAndAmbient = Maho::FVec4{ ToLight, 0.22f };

				// This slot's persistently mapped uniform buffer. `Render::BuildFrame` already waited the
				// slot's fence, so the previous frame that could read it has provably finished.
				const Maho::FRHIBufferHandle UniformBuffer = SceneUniformBuffers[Context.Slot];
				if (!UniformBuffer.IsValid())
				{
					return;
				}
				(void)Rhi->UploadBuffer(UniformBuffer,
					std::as_bytes(std::span<const FSceneUniform>(&Uniform, 1)));

				Maho::FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture = Context.GetRHITexture(ColorHandle);
				ColorAttachment.LoadOp  = Maho::ERHILoadOp::Load; // the clear pass already cleared it
				ColorAttachment.StoreOp = Maho::ERHIStoreOp::Store;

				Maho::FRHIRenderingDepthAttachment DepthAttachment{};
				DepthAttachment.Texture = Context.GetRHITexture(DepthHandle);
				DepthAttachment.LoadOp  = Maho::ERHILoadOp::Load;
				DepthAttachment.StoreOp = Maho::ERHIStoreOp::Store;

				Maho::FRHIRenderingInfo RenderingInfo{};
				RenderingInfo.RenderArea = TargetExtent;
				RenderingInfo.ColorAttachments =
					std::span<const Maho::FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				RenderingInfo.DepthAttachment = &DepthAttachment;

				Commands.BeginRendering(RenderingInfo);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(TargetExtent.Width),
					static_cast<float>(TargetExtent.Height));
				Commands.SetScissor(0, 0, TargetExtent.Width, TargetExtent.Height);

				// TWO passes over the same list: opaque first, alpha-blended second. Blending is
				// order-dependent, so drawing translucent primitives in snapshot order would let a near
				// one be composited over a far one; splitting is the cheapest correct policy and it needs
				// no sort (each pass keeps the snapshot's stable order).
				for (int AlphaPass = 0; AlphaPass < 2; ++AlphaPass)
				{
					const bool bTransparent = (AlphaPass == 1);

					Maho::FRHIPipelineHandle PassPipeline = PipelineHandle;
					if (bTransparent)
					{
						if (!BlendPipelineHandle.IsValid())
						{
							continue;
						}
						PassPipeline = BlendPipelineHandle;
					}

					bool                      bPipelineBound = false;
					std::uint32_t             BoundMeshId    = Maho::KInvalidMeshId;
					Maho::FMeshGeometry       BoundMesh{};
					Maho::FRHITextureHandle   BoundTexture{};

					for (const Maho::FRenderPrimitive& Primitive : Snapshot->Primitives)
					{
						const bool bPrimitiveTransparent =
							Primitive.BaseColor.W < KAlphaBlendThreshold;
						if (bPrimitiveTransparent != bTransparent)
						{
							continue;
						}

						if (!bPipelineBound)
						{
							Commands.BindPipeline(PassPipeline);
							Commands.BindUniformBuffer(Maho::SceneRendererDetail::KMeshSceneBinding, UniformBuffer);
							bPipelineBound = true;
						}

						if (Primitive.MeshId != BoundMeshId)
						{
							const Maho::FMeshGeometry Mesh =
								RenderService->GetMeshGeometry(Primitive.MeshId);
							if (!Mesh.IsValid())
							{
								BoundMeshId = Maho::KInvalidMeshId;
								continue;
							}
							// The FACTORY binds the streams and the index buffer, in the same compact
							// slots it laid the pipeline out with: this file never names a binding slot,
							// a stride or an offset any more.
							if (Factory == nullptr
								|| !Factory->BindStreams(Commands, Mesh,
									Maho::EVertexFactoryPassType::Default))
							{
								BoundMeshId = Maho::KInvalidMeshId;
								continue;
							}
							BoundMesh    = Mesh;
							BoundMeshId  = Primitive.MeshId;
						}
						if (!BoundMesh.IsValid())
						{
							continue;
						}

						// An INVALID albedo means "no texture": the 1x1 white fallback makes the sample
						// a multiply-by-one, so a pre-Step-3.1 scene is unchanged. Re-binding the same
						// handle is skipped -- the descriptor set is rebuilt per draw, so this is the only
						// place that decides whether the texture slot even needs to be dirty.
						const Maho::FRHITextureHandle EffectiveTexture =
							Primitive.AlbedoTexture.IsValid() ? Primitive.AlbedoTexture
															  : WhiteTextureHandle;
						if (EffectiveTexture != BoundTexture)
						{
							Commands.BindSampledTexture(KAlbedoTextureSlot, EffectiveTexture,
								Maho::ERHISamplerType::LinearRepeatAniso);
							BoundTexture = EffectiveTexture;
						}

						FObjectPushConstants PushConstants{};
						PushConstants.Model     = Primitive.ObjectMatrix;
						PushConstants.BaseColor = Primitive.BaseColor;
						Commands.PushConstants(PassPipeline, 0, KObjectPushConstantBytes, &PushConstants);
						Commands.DrawIndexed(BoundMesh.IndexCount);
					}
				}

				Commands.EndRendering();
			};
		});
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave B2b / W4: `SceneRenderer.GpuSkinning` -- the frame's REAL GPU compute skinning
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Recorded from the `Prepare` stage hook (`FSkinnedComputeHook::OnStageRecord`), i.e. after this frame's
// pose uploads and before `GPUDriven.PackSkinnedPool` and every view's `Cull` / `DepthPrepass` / `Draw`.
//
// TWO properties make this pass correct without either module knowing the other's internals:
//   1. it declares each character's skinned output buffer as a WRITER of this pass, and `GPUDriven`'s pack
//      pass imports the SAME handle as a READER -- so the RDG derives the
//      `StorageReadWrite -> ShaderRead` barrier and the pass order from the two claims, never from a
//      hand-kept pass name list;
//   2. `GPUDriven` chains its `GPUDriven.PackSkinnedPool` task in front of its cull, so the pool window
//      cannot be drawn before it was rewritten.
//
// Nothing here allocates a GPU object: the contexts own their buffers and pipelines, this function only
// records. A frame where no pose moved records NOTHING (the `PendingGpuSkinDispatches` gate below), which
// is what makes a paused character cost zero dispatches and zero barriers.
void FSceneRendererModule::RecordGpuSkinningPass(Maho::IRDGBuilder& RDG)
{
	// Nothing to skin this frame: ZERO passes recorded. That early-out is the observable a "a static frame
	// records no skinning work" gate reads, and it also keeps the graph free of an empty pass.
	if (PendingGpuSkinDispatches.empty())
	{
		return;
	}

	// The list is MOVED into the pass: the execute body runs on a WORKER thread after this call returns,
	// so it must own its copy (the same "capture an immutable snapshot" rule the VSM receiver list
	// follows). The member is emptied here, so one enqueue can never be recorded twice.
	std::vector<FPendingGpuSkinDispatch> Pending = std::move(PendingGpuSkinDispatches);
	PendingGpuSkinDispatches.clear();

	// An entry that cannot be recorded (a null context, a dead handle) is dropped BEFORE the graph sees the
	// pass: an empty pass would still take a task and a buffer-pool slot out of the frame.
	std::size_t Candidates = 0;
	for (const FPendingGpuSkinDispatch& Dispatch : Pending)
	{
		if (Dispatch.Context != nullptr && Dispatch.VertexCount != 0u
			&& Dispatch.SkinnedVertexBuffer.IsValid())
		{
			++Candidates;
		}
	}
	if (Candidates == 0u)
	{
		return;
	}

	Maho::IRDGBuilder* const Builder = &RDG;
	// `mutable`, so the `Items` the setup callback built can be MOVED into the execute body instead of
	// copied: a by-value capture is `const` inside a non-mutable lambda, which would silently select the
	// copy constructor.
	(void)RDG.AddPass("SceneRenderer.GpuSkinning",
		[Builder, Pending = std::move(Pending)](Maho::IRDGPassBuilder& Pass) mutable -> Maho::FRDGExecuteFn
		{
			// One graph resource per character's skinned output buffer plus the context that records its
			// dispatch. `ImportExternalBuffer` is idempotent for the SAME handle, so a character that is
			// skinned once per frame costs exactly one entry.
			struct FSkinItem
			{
				Maho::FRDGBufferHandle     Graph{};
				Maho::FGpuSkinningContext* Context = nullptr;
				/// @brief The palette ring slot this dispatch must read (the one `Gather` uploaded into).
				std::size_t                Slot = 0;
			};
			std::vector<FSkinItem> Items;
			Items.reserve(Pending.size());
			for (const FPendingGpuSkinDispatch& Dispatch : Pending)
			{
				if (Dispatch.Context == nullptr || Dispatch.VertexCount == 0u
					|| !Dispatch.SkinnedVertexBuffer.IsValid())
				{
					continue;
				}
				Maho::FRHIBufferDesc Desc{};
				Desc.SizeBytes = static_cast<std::uint64_t>(Dispatch.VertexCount)
					* Maho::KGpuSkinnedVertexStride;
				// The context's REAL usage (`Storage | TransferSrc | Vertex`); the graph only reads the
				// size, but stating the usage keeps the declaration honest instead of "whatever works".
				Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferSrc
					| Maho::ERHIBufferUsage::Vertex;
				Desc.DebugName = "SceneRenderer.SkinnedVertices";
				const Maho::FRDGBufferHandle Graph = Builder->ImportExternalBuffer(
					"SceneRenderer.SkinnedVertices", Dispatch.SkinnedVertexBuffer, Desc,
					Maho::ERHIBufferState::StorageReadWrite);
				if (!Graph.IsValid())
				{
					continue;
				}
				Pass.WriteBuffer(Graph, Maho::ERHIBufferState::StorageReadWrite);
				Items.push_back(FSkinItem{ Graph, Dispatch.Context, Dispatch.Slot });
			}

			return [Items = std::move(Items)](const Maho::FRDGPassContext& PassContext)
			{
				for (const FSkinItem& Item : Items)
				{
					if (Item.Context == nullptr
						|| !PassContext.GetRHIBuffer(Item.Graph).IsValid())
					{
						continue;
					}
					// The context records its WHOLE dispatch (pipeline, the four SSBOs, the 32 B push
					// constant, the write-after-write barrier and the dispatch) and then the hand-off to
					// its consumer. `ShaderRead` -- not `VertexInput` -- because nothing DRAWs the cache
					// any more: this frame's consumer is `GPUDriven.PackSkinnedPool`, which reads it as a
					// storage buffer.
					//
					// `RecordDispatchForSlot(.., Item.Slot)` -- the ring slot `Gather` uploaded this frame's
					// palette into, so the dispatch reads the palette bytes that belong to it and no other
					// in-flight frame's palette is touched (`Render/GpuSkinning.h`).
					(void)Item.Context->RecordDispatchForSlot(PassContext.CommandList, Item.Slot);
					(void)Item.Context->RecordOutputBarrier(PassContext.CommandList,
						Maho::ERHIBufferState::ShaderRead);
				}
			};
		});
}

static constexpr const char* KSceneRendererDependencies[] = { "Render", "RenderKit", "SceneMirror", nullptr };

MAHO_IMPLEMENT_MODULE(FSceneRendererModule, "SceneRenderer", KSceneRendererDependencies)
