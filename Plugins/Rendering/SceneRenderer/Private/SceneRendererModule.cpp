/// @file
/// @brief Anonymous `SceneRenderer.dll`: the DEFAULT GAME's classic FORWARD 3D renderer.
///
/// It draws the immutable `FRenderSceneSnapshot` the world publishes into exactly ONE colour target, chosen
/// by the kit's pipeline switch:
///
///   * HDR ON  -> `RenderKit::KRTScene3DColorHdr` (`R16G16B16A16_SFloat`, LINEAR), drawn with a pipeline
///                whose colour format IS `KHdrSceneColorFormat`. `RenderKit` then records the physical sky,
///                the volumetric fog, the `PostProcess` chain and the HDR resolve into
///                `RenderKit::KRTScene3DColor`, so the geometry is lit in linear HDR and the DISPLAY
///                transfer happens once, at the end, on the whole image;
///   * HDR OFF -> `RenderKit::KRTScene3DColor` (`R8G8B8A8_UNorm`) with a pipeline whose colour format is
///                the kit's `GetSceneColorFormat()`. That is the plain 2-RT path: one draw, one image.
///
/// Both variants share ONE shader pair, ONE scene uniform block and ONE push range, so the LDR and HDR
/// images cannot drift apart by shading differently -- only by where the transfer function runs.
///
/// ## The pipeline is created per FORMAT, not once
///
/// `FRHIGraphicsPipelineDesc::ColorFormat` is part of the PSO key and of the render pass the pipeline is
/// compatible with, so an HDR frame drawn through an LDR pipeline (or the reverse) is a validation error,
/// not a tint. `FPipelineFamily` therefore exists twice (`[0]` LDR, `[1]` HDR) and each family owns an
/// opaque and an alpha-blended twin -- the blend twin has depth-write off, which is what stops a
/// translucent surface from occluding what is behind it.
///
/// ## What this plugin does NOT own (and must not grow a second copy of)
///
///   * the targets, their clear, the physical sky, the volumetric fog and the HDR resolve: `RenderKit`;
///   * the post-process chain, the exposure policy, the tone curve and TAA: `RenderKit` + `PostProcess`;
///   * the scene itself: the world, through `ISceneMirror`'s immutable snapshot + environment.
///
/// ## The lighting lanes, and what the frozen kernel can carry
///
/// The shader pair is compiled OFFLINE (`cmake/MahoOfflineShaderPack.py`) from `Private/Shaders/*.glsl`,
/// and its scene block (`Shaders/Blocks/MeshSceneUniform.block`, 96 B, generated) carries exactly three
/// values: `ViewProj`, `CameraPos` and `LightDirectionAndAmbient`. The kernel evaluates
///
///     Color = Base * Ambient * (0.35 + 0.65 * N.y) + Base * max(dot(N, ToLight), 0)
///
/// i.e. a hemisphere ambient plus a Lambert sun of UNIT radiance, which is why this module publishes
/// `ToLight` from `FRenderSceneEnvironment::SunDirection` and the ambient lane from the authored sky
/// radiance (`ResolveAmbientStrength`). The environment's `SunColor` / `SunIntensity` are the SKY's and the
/// FOG's inputs (`RenderKit::BuildAtmosphereFrameDesc` / `SyncAtmosphereEnvironment` own them end to end);
/// folding them into this kernel needs a radiance lane the 96-byte block does not have, and adding one is a
/// `.block` + `.glsl` change that belongs to the shader authoring unit -- not to this file, which would
/// otherwise have to invent an algebraic re-parameterisation of the frozen ABI.
///
/// ## What the frozen kernel does not express (and where each of them belongs)
///
///   * `FRenderPrimitive::bTwoSided` -- a back-face normal flip is a `.glsl` branch, so a two-sided
///     primitive is currently rasterised like a single-sided one (the pipeline culls back faces);
///   * `NormalTexture` / `OrmTexture` / `Roughness` / `Metallic` / `EmissiveColor` -- the kernel samples ONE
///     albedo map, so a physical surface needs the PBR fragment stage (textures, GGX, the ORM packing);
///   * the `Masked` blend mode's alpha test -- `discard` is the same shape of `.glsl` branch, which is why
///     a masked primitive is drawn in the opaque pass and writes depth like an opaque one;
///   * the sun's RADIANCE lane (see the paragraph above).
///
/// Every one of those is a SHADER-ABI change (`Shaders/Blocks/*.block` + the two `.glsl` stages), which is
/// the shader authoring unit's write set. This renderer does NOT fake any of them on the CPU side: a
/// re-parameterised tint or a per-scene constant would be exactly the "look right today, delete tomorrow"
/// patch R0 forbids.
///
/// ## Zero cross-plugin `.lib`
///
/// Every service (`IRenderService`, `IRHI`, `ISceneMirror`, `IRenderKitService`, `IShaderProgramLibrary`) is
/// reached through an inline registry probe, so this DLL's import table is `MahoCore.dll + CRT +
/// KERNEL32.dll` (R3).

#include "SceneRendererInternal.h"

using namespace Maho::SceneRendererInternal;

namespace
{

/// @brief One-shot diagnostic strings (never per frame: a 60 fps log flood is not a diagnosis).
constexpr const char* KLogCategory = "SceneRenderer";

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Module lifecycle
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FSceneRendererModule::Startup(Maho::FModuleContext& Context)
{
	(void)Context;

	Maho::IRenderService* const RenderService = Maho::GetRenderService();
	if (RenderService == nullptr)
	{
		MAHO_LOG_ERROR(KLogCategory, "the IRenderService is absent (Render must be installed first)");
		return false;
	}

	if (!RenderService->RegisterFeature(this))
	{
		MAHO_LOG_ERROR(KLogCategory, "RegisterFeature was rejected by the renderer");
		return false;
	}

	MAHO_LOG_INFO(KLogCategory,
		"classic forward scene renderer registered (HDR target '{}' / LDR target '{}', features={})",
		std::string(Maho::KRTScene3DColorHdr), std::string(Maho::KRTScene3DColor),
		RenderService->GetFeatureCount());
	return true;
}

void FSceneRendererModule::Shutdown(Maho::FModuleContext& ModuleContext)
{
	(void)ModuleContext;

	// The module manager uninstalls dependents first, so `Render` is still alive here; the GPU objects are
	// released before this DLL is unloaded either way.
	if (Maho::IRenderService* const RenderService = Maho::GetRenderService())
	{
		(void)RenderService->UnregisterFeature(this);
	}
	else if (RHI != nullptr)
	{
		ReleaseResources(*RHI);
	}

	MAHO_LOG_INFO(KLogCategory, "classic forward scene renderer shut down");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU resources
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FSceneRendererModule::CreateWhiteTexture()
{
	if (RHI == nullptr)
	{
		return false;
	}

	Maho::FRHITextureDesc Desc{};
	Desc.Width     = 1;
	Desc.Height    = 1;
	Desc.MipLevels = 1;
	Desc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName = "SceneRenderer.White";
	WhiteTexture   = RHI->CreateTexture(Desc);
	if (!WhiteTexture.IsValid())
	{
		MAHO_LOG_ERROR(KLogCategory, "the 1x1 white fallback texture could not be created");
		return false;
	}

	// `UploadTexture` with the default region (`Extent == {0,0,0}`) uploads the WHOLE mip, which for a 1x1
	// texture is exactly the one opaque white texel below. Every draw binds SOMETHING at the albedo slot, so
	// a primitive without a texture multiplies by one instead of sampling an unbound image.
	const std::byte WhiteTexel[4] = { std::byte{ 0xFF }, std::byte{ 0xFF }, std::byte{ 0xFF },
		std::byte{ 0xFF } };
	if (!RHI->UploadTexture(WhiteTexture, std::span<const std::byte>(WhiteTexel, 4)))
	{
		MAHO_LOG_ERROR(KLogCategory, "the 1x1 white fallback texture could not be uploaded");
		RHI->DestroyTexture(WhiteTexture);
		WhiteTexture = {};
		return false;
	}
	return true;
}

bool FSceneRendererModule::InitializeResources(Maho::IRenderService& InRender, Maho::IRHI& InRHI)
{
	// Re-initialization after a hot re-plug: drop whatever a previous instance left behind.
	ReleaseResources(InRHI);

	Render = &InRender;
	RHI    = &InRHI;

	// The two stages are ACQUIRED BY ID from the precompiled `ShaderLibrary.bin`
	// (`cmake/MahoOfflineShaderPack.py` is the only writer of that catalog). Nothing here compiles, splices
	// or types a `#version`: a library that does not carry one of these ids is a REFUSAL with the library's
	// own diagnostic, which is the honest failure for a shipped build that has no compiler at all.
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		MAHO_LOG_ERROR(KLogCategory, "the ShaderProgram service is absent (no precompiled shader library)");
		ReleaseResources(InRHI);
		return false;
	}

	std::string VertexDiagnostic;
	if (!ShaderLib->AcquireProgramForDevice(
			Maho::FProgramId::FromLiteral(Maho::SceneRendererShaders::KMeshVertexProgramId),
			Maho::EShaderStageType::Vertex, {}, VertexSpirv, nullptr, &VertexDiagnostic))
	{
		MAHO_LOG_ERROR(KLogCategory, "the forward vertex program '{}' could not be acquired: {}",
			Maho::SceneRendererShaders::KMeshVertexProgramId, VertexDiagnostic);
		ReleaseResources(InRHI);
		return false;
	}

	std::string FragmentDiagnostic;
	if (!ShaderLib->AcquireProgramForDevice(
			Maho::FProgramId::FromLiteral(Maho::SceneRendererShaders::KMeshFragmentProgramId),
			Maho::EShaderStageType::Fragment, {}, FragmentSpirv, nullptr, &FragmentDiagnostic))
	{
		MAHO_LOG_ERROR(KLogCategory, "the forward fragment program '{}' could not be acquired: {}",
			Maho::SceneRendererShaders::KMeshFragmentProgramId, FragmentDiagnostic);
		ReleaseResources(InRHI);
		return false;
	}

	if (!CreateWhiteTexture())
	{
		ReleaseResources(InRHI);
		return false;
	}

	// The ring depth is the DEVICE's own `K` (never a private constant that could drift from it).
	const std::size_t FramesInFlight = InRender.GetFramesInFlight();
	SlotCount = (std::max)(std::size_t{ 1 }, (std::min)(FramesInFlight, KMaxFeatureSlots));

	for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
	{
		Maho::FRHIBufferDesc UniformDesc{};
		UniformDesc.SizeBytes = KSceneUniformBytes;
		UniformDesc.Usage     = Maho::ERHIBufferUsage::Uniform;
		// Persistently mapped: the execute body writes the block directly, with no staging copy and no lock.
		// `Render::BuildFrame` already waited this slot's fence, so no GPU read is in flight.
		UniformDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		UniformDesc.DebugName = "SceneRenderer.SceneUniform";
		SceneUniformBuffers[Slot] = InRHI.CreateBuffer(UniformDesc);
		if (!SceneUniformBuffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR(KLogCategory, "per-slot scene uniform creation failed (slot={})", Slot);
			ReleaseResources(InRHI);
			return false;
		}
	}

	bResourcesReady = true;

	// A pipeline needs the kit's vertex factory AND at least one uploaded geometry. When `RenderKit` has not
	// initialized yet (the normal order: `Render->Initialize` runs feature init, then `RenderKit->Initialize`
	// registers the factory / uploads the meshes) this DEFERS to the first frame instead of failing.
	if (!CreatePipelines(/*bHdr=*/false) || !CreatePipelines(/*bHdr=*/true))
	{
		MAHO_LOG_INFO(KLogCategory,
			"pipelines deferred until RenderKit is initialized ({} ring slots, push constants {} B)",
			SlotCount, KObjectPushConstantBytes);
	}
	return true;
}

bool FSceneRendererModule::CreatePipelines(bool bHdr)
{
	if (Render == nullptr || RHI == nullptr || !bResourcesReady)
	{
		return false;
	}

	FPipelineFamily& Family = Pipelines[bHdr ? 1u : 0u];
	if (Family.Opaque.IsValid() && Family.Blended.IsValid())
	{
		return true;
	}

	// `RenderKit` is this module's declared dependency, and it owns the standard factory. Without it there
	// is no vertex-binding policy to derive the pipeline's input state from, so this defers.
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	if (Kit == nullptr)
	{
		if (!bMissingRenderKitLogged)
		{
			bMissingRenderKitLogged = true;
			MAHO_LOG_WARN(KLogCategory,
				"RenderKit is absent: the forward pipeline cannot be created (no vertex factory, no target "
				"formats)");
		}
		return false;
	}

	const Maho::IVertexFactory* const Factory = Kit->GetLocalVertexFactory();
	if (Factory == nullptr)
	{
		if (!bMissingFactoryLogged)
		{
			bMissingFactoryLogged = true;
			MAHO_LOG_WARN(KLogCategory, "RenderKit has not registered its vertex factory yet");
		}
		return false;
	}
	VertexFactoryPtr = Factory;

	// `MeshId 0` is the kit's built-in cube: EVERY uploaded geometry carries the same four-stream
	// `Default` layout, so any valid id derives the same bindings and attributes.
	const Maho::FMeshGeometry SampleGeometry = Render->GetMeshGeometry(0);
	if (!SampleGeometry.IsValid())
	{
		return false;
	}

	Maho::FVertexInputLayout InputLayout;
	if (!Factory->BuildInputLayout(SampleGeometry, Maho::EVertexFactoryPassType::Default, InputLayout)
		|| InputLayout.Bindings.empty() || InputLayout.Attributes.empty())
	{
		MAHO_LOG_ERROR(KLogCategory, "vertex factory '{}' produced an empty Default layout",
			Factory->GetName());
		return false;
	}

	Maho::FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv      = VertexSpirv;
	Desc.FragmentSpirv    = FragmentSpirv;
	Desc.VertexBindings   = InputLayout.Bindings;
	Desc.VertexAttributes = InputLayout.Attributes;
	// THE format decision of this whole module: the pipeline is created for the target the draw will really
	// bind, so an HDR frame is compatible with the `R16G16B16A16_SFloat` image and an LDR frame with the
	// `R8G8B8A8_UNorm` one.
	Desc.ColorFormat      = bHdr ? Maho::KHdrSceneColorFormat : Kit->GetSceneColorFormat();
	Desc.DepthFormat      = Kit->GetSceneDepthFormat();
	Desc.PushConstantBytes = KObjectPushConstantBytes;
	// The UBO count is derived from the generated binding: `MeshSceneUniform.block` declares binding 0, so
	// the descriptor-set layout is `0 .. KMeshSceneBinding` -- the same number the bind call receives.
	Desc.UniformBindingCount = Maho::SceneRendererDetail::KMeshSceneBinding + 1u;
	// One sampled texture (the albedo map) => Set 0 = { binding 0: UBO, binding 4: sampler }.
	Desc.SampledTextureBindingCount = 1u;
	Desc.bDepthTest       = true;
	Desc.bDepthWrite      = true;
	// Reverse-Z: the near plane is 1.0 and the far plane is 0.0, so "closer" means GREATER.
	Desc.DepthCompareOp   = Maho::ERHICompareOp::Greater;
	Desc.CullMode         = Maho::ERHICullMode::Back;
	// `IMath::Perspective` flips Y for Vulkan, which mirrors screen-space winding: the outward-CCW geometry
	// therefore appears CLOCKWISE in NDC.
	Desc.FrontFace        = Maho::ERHIFrontFace::Clockwise;
	Desc.bAlphaBlend      = false;
	Desc.DebugName        = bHdr ? "SceneRenderer.MeshHdr" : "SceneRenderer.MeshLdr";

	Family.Opaque = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Family.Opaque.IsValid())
	{
		MAHO_LOG_ERROR(KLogCategory, "the {} forward pipeline could not be created",
			bHdr ? "HDR" : "LDR");
		Family.Opaque = {};
		return false;
	}

	// The alpha-blended twin: same shader / layout, standard `SrcAlpha / OneMinusSrcAlpha` blending and NO
	// depth write, so translucent surfaces never occlude what is behind them. It is a SECOND PSO on purpose
	// -- that is what proves the blend state and the depth-write state are part of the cache key instead of
	// collapsing onto the opaque pipeline.
	Desc.bDepthWrite = false;
	Desc.bAlphaBlend = true;
	Desc.DebugName   = bHdr ? "SceneRenderer.MeshHdrBlend" : "SceneRenderer.MeshLdrBlend";
	Family.Blended   = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Family.Blended.IsValid())
	{
		MAHO_LOG_ERROR(KLogCategory, "the {} alpha-blended pipeline could not be created",
			bHdr ? "HDR" : "LDR");
		Family.Blended = {};
		Family.Opaque  = {};
		return false;
	}

	MAHO_LOG_INFO(KLogCategory,
		"{} forward pipelines ready (factory '{}', colour format {}, depth format {}, {} ring slots)",
		bHdr ? "HDR" : "LDR", Factory->GetName(),
		static_cast<std::uint32_t>(Desc.ColorFormat), static_cast<std::uint32_t>(Desc.DepthFormat),
		SlotCount);
	return true;
}

void FSceneRendererModule::ReleaseResources(Maho::IRHI& InRHI)
{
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
	for (FPipelineFamily& Family : Pipelines)
	{
		Family.Opaque  = {};
		Family.Blended = {};
	}
	VertexSpirv.clear();
	FragmentSpirv.clear();
	SlotCount           = 0;
	bResourcesReady     = false;
	Render              = nullptr;
	RHI                 = nullptr;
	VertexFactoryPtr    = nullptr;
	bMissingRenderKitLogged = false;
	bMissingFactoryLogged   = false;
	bDeferredPipelineLogged = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame: ONE forward pass into the kit's 3D target
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FSceneRendererModule::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	(void)Adv;

	if (!bResourcesReady || Render == nullptr || VertexSpirv.empty() || FragmentSpirv.empty())
	{
		return;
	}

	// The kit owns the target names AND the pipeline switch, so the draw asks it every frame: a host may
	// flip `SetHdrPipelineEnabled` at run time, and a stale decision would draw the HDR image through an
	// LDR pipeline.
	Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	if (Kit == nullptr)
	{
		return;
	}

	const bool bHdr = Kit->IsHdrPipelineEnabled();
	if (!CreatePipelines(bHdr))
	{
		if (!bDeferredPipelineLogged)
		{
			bDeferredPipelineLogged = true;
			MAHO_LOG_INFO(KLogCategory, "this frame has no forward pipeline yet (waiting on RenderKit geometry)");
		}
		return;
	}
	bDeferredPipelineLogged = false;

	const std::string_view ColorTargetName = bHdr ? Maho::KRTScene3DColorHdr : Maho::KRTScene3DColor;
	const Maho::FRDGTextureHandle ColorHandle = RDG.ImportRenderTarget(ColorTargetName);
	const Maho::FRDGTextureHandle DepthHandle = RDG.ImportRenderTarget(Maho::KRTScene3DDepth);
	if (!ColorHandle.IsValid() || !DepthHandle.IsValid())
	{
		// `RenderKit`'s `Setup` stage creates them first; a frame that reaches here without them is a
		// missing `Setup` feature, and drawing into an invalid handle would be a validation error.
		return;
	}

	// The extent belongs to the IMPORTED target: in a game it is the window, in an editor it is the viewport
	// panel's own size, so the aspect ratio / render area / scissor follow the target instead of the window.
	const Maho::FRHIExtent2D Extent = RDG.GetTextureExtent(ColorHandle);
	if (Extent.Width == 0u || Extent.Height == 0u)
	{
		return;
	}

	// The snapshot is read at EXECUTE time (it is the newest published scene, never a frame-old copy), but
	// the environment-derived light lanes are resolved HERE on the frame thread: the execute body then
	// performs one registry probe and no environment read of its own.
	Maho::FRenderSceneEnvironment Environment{};
	if (Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror())
	{
		Environment = Mirror->GetEnvironment();
	}
	const Maho::FVec4 LightLanes{ ResolveToLight(Environment), ResolveAmbientStrength(Environment) };

	// The temporal phase is decided by `RenderKit`'s `Setup` stage (before any `Scene3D` feature), so baking
	// it in here is what makes the geometry and the resolve agree about the sample point. A measurement
	// frame never jitters (an instrument does not move its sample point) and an LDR frame has no temporal
	// resolve to agree with.
	const bool bJitter = bHdr && Kit->IsTaaEnabled() && !Kit->IsMeasurementResolveEnabled();

	const Maho::IRenderService* const RenderService = Render;
	const Maho::IVertexFactory* const Factory       = VertexFactoryPtr;
	const FPipelineFamily             Family        = Pipelines[bHdr ? 1u : 0u];
	const Maho::FRHITextureHandle     White         = WhiteTexture;
	const std::size_t                 Slots         = SlotCount;
	const std::array<Maho::FRHIBufferHandle, KMaxFeatureSlots> Uniforms = SceneUniformBuffers;

	(void)RDG.AddPass("SceneRenderer.DrawMeshes",
		[ColorHandle, DepthHandle, Extent, LightLanes, bJitter, Kit, RenderService, Factory, Family, White,
			Slots, Uniforms](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
		{
			// Both targets are ALREADY in their attachment layouts because `RenderKit`'s clear pass wrote
			// them first: the RDG inserts no redundant barrier here, it only derives the load-op ordering.
			Pass.WriteTexture(ColorHandle, Maho::ERHITextureState::ColorAttachment);
			Pass.WriteTexture(DepthHandle, Maho::ERHITextureState::DepthStencilAttachment);

			return [ColorHandle, DepthHandle, Extent, LightLanes, bJitter, Kit, RenderService, Factory,
					   Family, White, Slots, Uniforms](const Maho::FRDGPassContext& Context)
			{
				if (Context.Slot >= Slots || !Family.Opaque.IsValid() || !Family.Blended.IsValid())
				{
					return;
				}
				const Maho::FRHIBufferHandle UniformBuffer = Uniforms[Context.Slot];
				if (!UniformBuffer.IsValid())
				{
					return;
				}
				Maho::IRHI* const Rhi = Maho::GetRHI();
				if (Rhi == nullptr || RenderService == nullptr)
				{
					return;
				}

				// Immutable snapshot handoff: the renderer therefore always reads the NEWEST published scene.
				Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror();
				if (Mirror == nullptr)
				{
					return;
				}
				const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
					Mirror->AcquireLatestSnapshot();
				if (!Snapshot || Snapshot->Primitives.empty())
				{
					return;
				}

				FSceneUniform Uniform{};
				Uniform.ViewProj = ResolveViewProj(Snapshot->Camera, Extent, bJitter, Kit);
				Uniform.CameraPos = Maho::FVec4{ Snapshot->Camera.Position, 1.0f };
				Uniform.LightDirectionAndAmbient = LightLanes;

				// This slot's persistently mapped uniform buffer. `Render::BuildFrame` already waited the
				// slot's fence, so the previous frame that could read it has provably finished.
				(void)Rhi->UploadBuffer(UniformBuffer,
					std::as_bytes(std::span<const FSceneUniform>(&Uniform, 1)));

				Maho::FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture = Context.GetRHITexture(ColorHandle);
				// LOAD, never CLEAR: the linear HDR image starts at the black `RenderKit.HdrSceneClear` wrote
				// and the LDR image at the window backplate, and a measure frame's picture is the geometry on
				// top of exactly that.
				ColorAttachment.LoadOp  = Maho::ERHILoadOp::Load;
				ColorAttachment.StoreOp = Maho::ERHIStoreOp::Store;

				Maho::FRHIRenderingDepthAttachment DepthAttachment{};
				DepthAttachment.Texture = Context.GetRHITexture(DepthHandle);
				DepthAttachment.LoadOp  = Maho::ERHILoadOp::Load;
				DepthAttachment.StoreOp = Maho::ERHIStoreOp::Store;

				Maho::FRHIRenderingInfo Info{};
				Info.RenderArea = Extent;
				Info.ColorAttachments =
					std::span<const Maho::FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				Info.DepthAttachment = &DepthAttachment;

				Maho::IRHICommandList& Commands = Context.CommandList;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				Commands.SetScissor(0, 0, Extent.Width, Extent.Height);

				// TWO passes over the same list: opaque first, alpha-blended second. Blending is
				// order-dependent, so drawing a translucent primitive in snapshot order would let a NEAR one
				// be composited over a FAR one; splitting is the cheapest correct policy and it needs no sort
				// (each pass keeps the snapshot's stable order).
				for (std::uint32_t PassIndex = 0u; PassIndex < 2u; ++PassIndex)
				{
					const bool bBlended = (PassIndex == 1u);
					const Maho::FRHIPipelineHandle Pipeline = bBlended ? Family.Blended : Family.Opaque;

					bool                        bPipelineBound = false;
					std::uint32_t               BoundMeshId    = Maho::KInvalidMeshId;
					Maho::FMeshGeometry         BoundMesh{};
					Maho::FRHITextureHandle     BoundTexture{};

					for (const Maho::FRenderPrimitive& Primitive : Snapshot->Primitives)
					{
						if (IsBlendedPrimitive(Primitive) != bBlended)
						{
							continue;
						}

						if (!bPipelineBound)
						{
							Commands.BindPipeline(Pipeline);
							Commands.BindUniformBuffer(
								Maho::SceneRendererDetail::KMeshSceneBinding, UniformBuffer);
							bPipelineBound = true;
						}

						if (Primitive.MeshId != BoundMeshId)
						{
							const Maho::FMeshGeometry Mesh =
								RenderService->GetMeshGeometry(Primitive.MeshId);
							if (!Mesh.IsValid())
							{
								BoundMeshId = Maho::KInvalidMeshId;
								BoundMesh   = {};
								continue;
							}
							// The FACTORY binds the streams and the index buffer, in the same compact slots it
							// laid the pipeline out with: this file never names a binding slot or a stride.
							if (Factory == nullptr
								|| !Factory->BindStreams(Commands, Mesh,
									Maho::EVertexFactoryPassType::Default))
							{
								BoundMeshId = Maho::KInvalidMeshId;
								BoundMesh   = {};
								continue;
							}
							BoundMesh   = Mesh;
							BoundMeshId = Primitive.MeshId;
						}
						if (!BoundMesh.IsValid())
						{
							continue;
						}

						// An INVALID albedo means "no texture": the 1x1 white fallback makes the sample a
						// multiply-by-one. Re-binding the same handle is skipped -- the descriptor set is
						// rebuilt per draw, so this is the only place that decides whether the texture slot
						// even needs to be dirty.
						const Maho::FRHITextureHandle EffectiveTexture =
							Primitive.AlbedoTexture.IsValid() ? Primitive.AlbedoTexture : White;
						if (EffectiveTexture != BoundTexture)
						{
							Commands.BindSampledTexture(KAlbedoTextureSlot, EffectiveTexture,
								Maho::ERHISamplerType::LinearRepeatAniso);
							BoundTexture = EffectiveTexture;
						}

						FObjectPushConstants PushConstants{};
						PushConstants.Model     = Primitive.ObjectMatrix;
						PushConstants.BaseColor = Primitive.BaseColor;
						Commands.PushConstants(Pipeline, 0, KObjectPushConstantBytes, &PushConstants);
						Commands.DrawIndexed(BoundMesh.IndexCount);
					}
				}

				Commands.EndRendering();
			};
		},
		Maho::ERenderPassId::ColourDraw);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The module entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════

static constexpr const char* KSceneRendererDependencies[] = { "Render", "RenderKit", "SceneMirror", nullptr };

MAHO_IMPLEMENT_MODULE(FSceneRendererModule, "SceneRenderer", KSceneRendererDependencies)
