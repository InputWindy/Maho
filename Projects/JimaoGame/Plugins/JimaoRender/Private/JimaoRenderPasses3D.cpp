/// @file
/// @brief The `Setup` pass group and the six `Scene3D` passes of 《几猫》.
///
/// Pass topology (all on the host's flat RDG; every image barrier is DERIVED from the declarations):
///   Setup      `Jimao.SetupPass`      clears Hdr/Depth/Shadow and uploads the ring slot's UBO / SSBOs
///              `Jimao.EnvBakePass`     one 256x128 equirect sky probe (compute), first frame only
///   Scene3D    `Jimao.ShadowPass`     depth-only sun map (statics + skinned enemies), STANDARD `[0,1]`
///                                     orthographic depth: cleared to `1.0`, compared with `Less`
///              `Jimao.OpaquePass`     PBR statics, skinned enemies, the wet apron and the Gerstner sea
///              `Jimao.SkyPass`        full-screen dawn cloud deck, `GreaterOrEqual`, no depth write
///              `Jimao.VfxWeatherPass` soft particles / sparks / tracers / decals, three blend states
///              `Jimao.ViewModelPass`  PAC-9 + gloves in a CLEARED `[0.95, 1.0]` Reverse-Z depth window,
///                                     then the parallax holosight and the cross-star muzzle flash
///
/// The setup task is an EXPLICIT predecessor of every later pass (`GetTaskBuilder().DependsOn`): the
/// uniform upload happens in its body, so the edge makes "this ring slot's buffers are written before
/// anything reads them" independent of the resource-claim ordering.

#include "JimaoRenderModule.h"
#include "JimaoRenderShaders.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho::JimaoRender
{

namespace
{

/// @brief A colour attachment that preserves what earlier passes wrote.
[[nodiscard]] FRHIRenderingColorAttachment MakeLoadColor(const FRDGPassContext& Context,
	FRDGTextureHandle Handle)
{
	FRHIRenderingColorAttachment Attachment{};
	Attachment.Texture = Context.GetRHITexture(Handle);
	Attachment.LoadOp  = ERHILoadOp::Load;
	Attachment.StoreOp = ERHIStoreOp::Store;
	return Attachment;
}

/// @brief A colour attachment that clears first.
[[nodiscard]] FRHIRenderingColorAttachment MakeClearColor(const FRDGPassContext& Context,
	FRDGTextureHandle Handle, const FRHIClearColor& Clear)
{
	FRHIRenderingColorAttachment Attachment{};
	Attachment.Texture    = Context.GetRHITexture(Handle);
	Attachment.LoadOp     = ERHILoadOp::Clear;
	Attachment.StoreOp    = ERHIStoreOp::Store;
	Attachment.ClearValue = Clear;
	return Attachment;
}

/// @brief A depth attachment with an explicit load op.
///
/// `ClearDepth` defaults to `0.0` — the engine-wide Reverse-Z FAR plane. The one pass that renders with a
/// STANDARD `[0, 1]` projection (the `MakeOrtho` sun map) passes `1.0f` explicitly.
[[nodiscard]] FRHIRenderingDepthAttachment MakeDepth(const FRDGPassContext& Context,
	FRDGTextureHandle Handle, ERHILoadOp LoadOp, float ClearDepth = 0.0f)
{
	FRHIRenderingDepthAttachment Attachment{};
	Attachment.Texture    = Context.GetRHITexture(Handle);
	Attachment.LoadOp     = LoadOp;
	Attachment.StoreOp    = ERHIStoreOp::Store;
	Attachment.ClearDepth = ClearDepth;
	return Attachment;
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Shared binding helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::BindSceneTextures(IRHICommandList& Commands, std::uint32_t Count,
	const FRHITextureHandle* Sources) const
{
	// EVERY slot the pipeline declares is bound, even when a caller has nothing to put there: an
	// unbound descriptor behind a draw is a validation error, and a stale one is worse.
	for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
	{
		FRHITextureHandle Texture = Sources[Slot];
		if (!Texture.IsValid())
		{
			Texture = WhiteTexture;
		}
		Commands.BindSampledTexture(Slot, Texture, ERHISamplerType::LinearRepeatAniso);
	}
}

void FJimaoRenderModule::BindSceneStorage(IRHICommandList& Commands, std::size_t Slot) const
{
	if (Slot >= SlotCount)
	{
		return;
	}
	if (SkinBuffers[Slot].IsValid())
	{
		Commands.BindStorageBuffer(0, SkinBuffers[Slot]);
	}
	if (MaterialBuffers[Slot].IsValid())
	{
		Commands.BindStorageBuffer(1, MaterialBuffers[Slot]);
	}
	if (ParticleBuffers[Slot].IsValid())
	{
		Commands.BindStorageBuffer(2, ParticleBuffers[Slot]);
	}
	if (HudBuffers[Slot].IsValid())
	{
		Commands.BindStorageBuffer(3, HudBuffers[Slot]);
	}
}

void FJimaoRenderModule::UploadFrameStaging(std::size_t Slot)
{
	if (RHI == nullptr || Slot >= SlotCount)
	{
		return;
	}

	if (SceneUniformBuffers[Slot].IsValid())
	{
		(void)RHI->UploadBuffer(SceneUniformBuffers[Slot],
			std::as_bytes(std::span<const FSceneUniform>(&FrameUniform, 1)));
	}
	if (SkinBuffers[Slot].IsValid() && !FrameSkinMatrices.empty())
	{
		(void)RHI->UploadBuffer(SkinBuffers[Slot],
			std::as_bytes(std::span<const FMat4>(FrameSkinMatrices)));
	}
	if (MaterialBuffers[Slot].IsValid() && !FrameMaterials.empty())
	{
		(void)RHI->UploadBuffer(MaterialBuffers[Slot],
			std::as_bytes(std::span<const FMaterialGpu>(FrameMaterials)));
	}
	if (ParticleBuffers[Slot].IsValid() && !FrameParticles.empty())
	{
		(void)RHI->UploadBuffer(ParticleBuffers[Slot],
			std::as_bytes(std::span<const FParticleGpu>(FrameParticles)));
	}
	if (HudBuffers[Slot].IsValid() && !FrameHudInstances.empty())
	{
		(void)RHI->UploadBuffer(HudBuffers[Slot],
			std::as_bytes(std::span<const FHudInstanceGpu>(FrameHudInstances)));
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Jimao.SetupPass — clear + per-slot upload
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddSetupPass(IRDGBuilder& RDG, FTaskHandle& OutSetupTask)
{
	const FRDGTextureHandle Hdr          = FrameHdrHandle;
	const FRDGTextureHandle Depth        = FrameDepthHandle;
	const FRDGTextureHandle Shadow       = FrameShadowHandle;
	const FRHIExtent2D      Extent       = RDG.GetTextureExtent(Hdr);
	const FRHIExtent2D      ShadowExtent = RDG.GetTextureExtent(Shadow);

	const FTaskHandle Handle = RDG.AddPass("Jimao.SetupPass",
		[this, Hdr, Depth, Shadow, Extent, ShadowExtent](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.WriteTexture(Hdr, ERHITextureState::ColorAttachment);
			Pass.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);
			Pass.WriteTexture(Shadow, ERHITextureState::DepthStencilAttachment);

			return [this, Hdr, Depth, Shadow, Extent,
					   ShadowExtent](const FRDGPassContext& Context)
			{
				// The slot's fence was waited by the admission task this pass depends on, so a direct
				// mapped write is safe here (and it is the ONLY place this frame uploads).
				UploadFrameStaging(Context.Slot);

				IRHICommandList& Commands = Context.CommandList;

				// 1) HDR colour + main depth: the frame's cold blue-black base.
				{
					const FRHIRenderingColorAttachment Color = MakeClearColor(Context, Hdr,
						FRHIClearColor{ 0.012f, 0.016f, 0.024f, 1.0f });
					const FRHIRenderingDepthAttachment DepthAttachment =
						MakeDepth(Context, Depth, ERHILoadOp::Clear);
					FRHIRenderingInfo Info{};
					Info.RenderArea = Extent;
					Info.ColorAttachments =
						std::span<const FRHIRenderingColorAttachment>(&Color, 1);
					Info.DepthAttachment = &DepthAttachment;
					Commands.BeginRendering(Info);
					Commands.EndRendering();
				}

				// 2) The 2048x2048 sun map (a different render area from the frame's). It uses a STANDARD
				//    `MakeOrtho` projection (`z in [0,1]`, near == 0), so it keeps the standard clear (1.0)
				//    and the standard `Less` compare -- Reverse-Z is deliberately NOT applied to it.
				{
					const FRHIRenderingDepthAttachment DepthAttachment =
						MakeDepth(Context, Shadow, ERHILoadOp::Clear, 1.0f);
					FRHIRenderingInfo Info{};
					Info.RenderArea       = ShadowExtent;
					Info.DepthAttachment  = &DepthAttachment;
					Commands.BeginRendering(Info);
					Commands.EndRendering();
				}
			};
		});

	OutSetupTask  = Handle;
	LastSetupTask = Handle;
	++LastFramePassCount;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Jimao.EnvBakePass — the procedural sky IBL probe
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddEnvBakePass(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	const FRDGTextureHandle Env       = FrameEnvHandle;
	constexpr std::uint32_t KEnvWidth  = 256;
	constexpr std::uint32_t KEnvHeight = 128;
	constexpr std::uint32_t KEnvGroupsX = KEnvWidth / 8u;
	constexpr std::uint32_t KEnvGroupsY = KEnvHeight / 8u;

	(void)RDG.AddPass("Jimao.EnvBakePass",
		[this, SetupTask, Env, KEnvGroupsX, KEnvGroupsY](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			// `StorageWrite` is `VK_IMAGE_LAYOUT_GENERAL`: the only layout a storage image may be
			// dispatched against, and the RDG derives the exact barrier from this declaration.
			Pass.WriteTexture(Env, ERHITextureState::StorageWrite);

			return [this, KEnvGroupsX, KEnvGroupsY](const FRDGPassContext& Context)
			{
				if (!EnvBakePipeline.IsValid() || Context.Slot >= SlotCount)
				{
					return;
				}
				IRHICommandList& Commands = Context.CommandList;
				Commands.BindComputePipeline(EnvBakePipeline);
				Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
				Commands.BindSampledTexture(0, NoiseTexture, ERHISamplerType::LinearRepeat);
				Commands.BindStorageTexture(0, EnvTexture);
				Commands.Dispatch(KEnvGroupsX, KEnvGroupsY, 1);
			};
		});

	// Marked in the SETUP phase on purpose: the probe is baked exactly once, and the next frame's
	// `ImportExternalTexture` already declares `ShaderRead` (this frame's opaque pass transitions it).
	bEnvBakeDone = true;
	++LastFramePassCount;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Jimao.ShadowPass
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddShadowPass(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	const FRDGTextureHandle Shadow       = FrameShadowHandle;
	const FRHIExtent2D      ShadowExtent = RDG.GetTextureExtent(Shadow);

	(void)RDG.AddPass("Jimao.ShadowPass",
		[this, SetupTask, Shadow, ShadowExtent](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			Pass.WriteTexture(Shadow, ERHITextureState::DepthStencilAttachment);

			return [this, Shadow, ShadowExtent](const FRDGPassContext& Context)
			{
				IRHICommandList& Commands = Context.CommandList;
				// The sun map is a STANDARD-depth orthographic target: its clear value is 1.0, never the
				// Reverse-Z 0.0 the main camera depth uses.
				const FRHIRenderingDepthAttachment DepthAttachment =
					MakeDepth(Context, Shadow, ERHILoadOp::Load, 1.0f);
				FRHIRenderingInfo Info{};
				Info.RenderArea      = ShadowExtent;
				Info.DepthAttachment = &DepthAttachment;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(ShadowExtent.Width),
					static_cast<float>(ShadowExtent.Height));
				Commands.SetScissor(0, 0, ShadowExtent.Width, ShadowExtent.Height);

				const FRHIPipelineHandle Pipeline =
					Pipelines[static_cast<std::size_t>(EPipelineType::Shadow)];
				if (Pipeline.IsValid() && Render != nullptr)
				{
					Commands.BindPipeline(Pipeline);
					Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
					BindSceneStorage(Commands, Context.Slot);

					const auto DrawItem = [&](std::uint32_t MeshId, const FMat4& Model,
						std::uint32_t MaterialIndex, std::uint32_t BoneOffset, std::uint32_t Flags)
					{
						const FMeshGeometry Mesh = Render->GetMeshGeometry(MeshId);
						if (!Mesh.IsValid()
							|| !VertexFactory.BindStreams(Commands, Mesh,
								EVertexFactoryPassType::Default))
						{
							return;
						}
						FScenePushConstants Push{};
						Push.Model                 = Model;
						Push.Tint                  = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
						Push.ObjectParams[0]       = MaterialIndex;
						Push.ObjectParams[1]       = BoneOffset;
						Push.ObjectParams[2]       = Flags;
						Commands.PushConstants(Pipeline, 0, KScenePushConstantBytes, &Push);
						Commands.DrawIndexed(Mesh.IndexCount);
					};

					for (const FJimaoDrawItem& Item : Scene.DrawItems)
					{
						if (!Item.bCastShadow || Item.bAlphaBlend)
						{
							continue;
						}
						DrawItem(Item.MeshId, Item.Model, Item.MaterialId, 0u, 0u);
					}
					for (const FJimaoSkinnedDrawItem& Item : Scene.SkinnedDrawItems)
					{
						if (!Item.bCastShadow || Item.BoneCount == 0)
						{
							continue;
						}
						DrawItem(Item.MeshId, Item.Model, Item.MaterialId, 1u + Item.BoneMatrixOffset,
							FObjectFlags::Skinned);
					}
				}

				Commands.EndRendering();
			};
		});
	++LastFramePassCount;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Jimao.OpaquePass — PBR statics + skinned enemies + the wet apron + the sea
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddOpaquePass(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	const FRDGTextureHandle Hdr    = FrameHdrHandle;
	const FRDGTextureHandle Depth  = FrameDepthHandle;
	const FRDGTextureHandle Shadow = FrameShadowHandle;
	const FRDGTextureHandle Env    = FrameEnvHandle;
	const FRHIExtent2D      Extent = RDG.GetTextureExtent(Hdr);
	const std::uint32_t     GroundMesh = GroundMeshId;
	const std::uint32_t     SeaMesh    = SeaMeshId;

	(void)RDG.AddPass("Jimao.OpaquePass",
		[this, SetupTask, Hdr, Depth, Shadow, Env, Extent, GroundMesh,
			SeaMesh](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			Pass.WriteTexture(Hdr, ERHITextureState::ColorAttachment);
			Pass.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);
			// The shadow map and the sky probe are SAMPLED here, so they are named `ShaderRead` and the
			// RDG inserts the `DepthStencilAttachment -> ShaderRead` (and `StorageWrite -> ShaderRead`)
			// barrier itself: never a hand-written transition, and never a layout conflict.
			Pass.ReadTexture(Shadow, ERHITextureState::ShaderRead);
			Pass.ReadTexture(Env, ERHITextureState::ShaderRead);

			return [this, Hdr, Depth, Shadow, Env, Extent, GroundMesh,
					   SeaMesh](const FRDGPassContext& Context)
			{
				if (Render == nullptr || Materials.empty() || Context.Slot >= SlotCount)
				{
					return;
				}
				IRHICommandList& Commands = Context.CommandList;
				const FRHIRenderingColorAttachment Color = MakeLoadColor(Context, Hdr);
				const FRHIRenderingDepthAttachment DepthAttachment =
					MakeDepth(Context, Depth, ERHILoadOp::Load);
				FRHIRenderingInfo Info{};
				Info.RenderArea      = Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment  = &DepthAttachment;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				Commands.SetScissor(0, 0, Extent.Width, Extent.Height);


				const FRHITextureHandle ShadowRhi = Context.GetRHITexture(Shadow);
				const FRHITextureHandle EnvRhi    = Context.GetRHITexture(Env);

				const auto BindMeshAndPush = [&](const FRHIPipelineHandle Pipeline, std::uint32_t MeshId,
					const FMat4& Model, const FVec4& Tint, std::uint32_t MaterialIndex,
					std::uint32_t BoneOffset, std::uint32_t Flags)
				{
					const FMeshGeometry Mesh = Render->GetMeshGeometry(MeshId);
					if (!Mesh.IsValid()
						|| !VertexFactory.BindStreams(Commands, Mesh, EVertexFactoryPassType::Default))
					{
						return;
					}
					FScenePushConstants Push{};
					Push.Model           = Model;
					Push.Tint            = Tint;
					Push.ObjectParams[0] = MaterialIndex;
					Push.ObjectParams[1] = BoneOffset;
					Push.ObjectParams[2] = Flags;
					Commands.PushConstants(Pipeline, 0, KScenePushConstantBytes, &Push);
					Commands.DrawIndexed(Mesh.IndexCount);
				};

				// 1) Static / dynamic PBR geometry (opaque only: the blend split happens in the VFX pass).
				const FRHIPipelineHandle Opaque = Pipelines[static_cast<std::size_t>(EPipelineType::Opaque)];
				if (Opaque.IsValid() && Render != nullptr && !Scene.DrawItems.empty())
				{
					const FRHITextureHandle Textures[5] = { WhiteTexture, WhiteTexture, WhiteTexture,
						ShadowRhi, EnvRhi };
					Commands.BindPipeline(Opaque);
					Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
					BindSceneStorage(Commands, Context.Slot);
					BindSceneTextures(Commands, 5, Textures);

					for (const FJimaoDrawItem& Item : Scene.DrawItems)
					{
						if (Item.bAlphaBlend)
						{
							continue;
						}
						const FMeshGeometry Mesh = Render->GetMeshGeometry(Item.MeshId);
						// Bind this draw's own material triple; the set is rebuilt per draw, so the
						// albedo/orm/normal slot always matches the material the push constant names.
						const FMaterialEntry& Material = Materials[(std::min)(
							static_cast<std::size_t>(Item.MaterialId), Materials.size() - 1u)];
						const FRHITextureHandle MaterialTextures[5] = { Material.Albedo, Material.Orm,
							Material.Normal, ShadowRhi, EnvRhi };
						BindSceneTextures(Commands, 5, MaterialTextures);
						if (!Mesh.IsValid()
							|| !VertexFactory.BindStreams(Commands, Mesh,
								EVertexFactoryPassType::Default))
						{
							continue;
						}
						FScenePushConstants Push{};
						Push.Model           = Item.Model;
						Push.Tint            = Item.ColorTint;
						Push.ObjectParams[0] = Item.MaterialId;
						Push.ObjectParams[1] = 0u;
						Push.ObjectParams[2] = 0u;
						Commands.PushConstants(Opaque, 0, KScenePushConstantBytes, &Push);
						Commands.DrawIndexed(Mesh.IndexCount);
					}

					// 2) Skinned enemies: the SAME pipeline, the skinning flag turns on the SSBO path.
					for (const FJimaoSkinnedDrawItem& Item : Scene.SkinnedDrawItems)
					{
						if (Item.BoneCount == 0)
						{
							continue;
						}
						const FMaterialEntry& Material = Materials[(std::min)(
							static_cast<std::size_t>(Item.MaterialId), Materials.size() - 1u)];
						const FRHITextureHandle MaterialTextures[5] = { Material.Albedo, Material.Orm,
							Material.Normal, ShadowRhi, EnvRhi };
						BindSceneTextures(Commands, 5, MaterialTextures);
						BindMeshAndPush(Opaque, Item.MeshId, Item.Model, Item.ColorTint, Item.MaterialId,
							1u + Item.BoneMatrixOffset, FObjectFlags::Skinned);
					}
				}

				// 3) The wet rainy-night apron: its own shader, the same seven-attribute contract.
				const FRHIPipelineHandle Ground = Pipelines[static_cast<std::size_t>(EPipelineType::Ground)];
				if (Ground.IsValid() && Render != nullptr && GroundMesh != KInvalidMeshId)
				{
					const FRHITextureHandle Textures[6] = { GroundMask, GroundMarks, GroundDetail,
						GroundDetailN, ShadowRhi, EnvRhi };
					Commands.BindPipeline(Ground);
					Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
					BindSceneStorage(Commands, Context.Slot);
					BindSceneTextures(Commands, 6, Textures);
					const FMeshGeometry Mesh = Render->GetMeshGeometry(GroundMesh);
					if (Mesh.IsValid()
						&& VertexFactory.BindStreams(Commands, Mesh, EVertexFactoryPassType::Default))
					{
						FScenePushConstants Push{};
						Push.Model           = FMat4::Identity();
						Push.Tint            = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
						Push.ObjectParams[0] = 0u;
						Push.ObjectParams[1] = 0u;
						Push.ObjectParams[2] = 0u;
						Commands.PushConstants(Ground, 0, KScenePushConstantBytes, &Push);
						Commands.DrawIndexed(Mesh.IndexCount);
					}
				}

				// 4) The Gerstner sea: double-sided (the yaw sweep can put us behind a crest).
				const FRHIPipelineHandle Sea = Pipelines[static_cast<std::size_t>(EPipelineType::Sea)];
				if (Sea.IsValid() && Render != nullptr && SeaMesh != KInvalidMeshId)
				{
					const FRHITextureHandle Textures[3] = { GroundDetail, GroundDetailN, EnvRhi };
					Commands.BindPipeline(Sea);
					Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
					BindSceneStorage(Commands, Context.Slot);
					BindSceneTextures(Commands, 3, Textures);
					const FMeshGeometry Mesh = Render->GetMeshGeometry(SeaMesh);
					if (Mesh.IsValid()
						&& VertexFactory.BindStreams(Commands, Mesh, EVertexFactoryPassType::Default))
					{
						FScenePushConstants Push{};
						Push.Model           = FMat4::Identity();
						Push.Tint            = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
						Push.ObjectParams[0] = 0u;
						Push.ObjectParams[2] = 0u;
						Commands.PushConstants(Sea, 0, KScenePushConstantBytes, &Push);
						Commands.DrawIndexed(Mesh.IndexCount);
					}
				}

				Commands.EndRendering();
			};
		});
	++LastFramePassCount;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Jimao.SkyPass
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddSkyPass(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	const FRDGTextureHandle Hdr    = FrameHdrHandle;
	const FRDGTextureHandle Depth  = FrameDepthHandle;
	const FRHIExtent2D      Extent = RDG.GetTextureExtent(Hdr);

	(void)RDG.AddPass("Jimao.SkyPass",
		[this, SetupTask, Hdr, Depth, Extent](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			Pass.WriteTexture(Hdr, ERHITextureState::ColorAttachment);
			// Depth is only TESTED here (`GreaterOrEqual`, no write), so it stays an attachment.
			Pass.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);

			return [this, Hdr, Depth, Extent](const FRDGPassContext& Context)
			{
				const FRHIPipelineHandle Sky = Pipelines[static_cast<std::size_t>(EPipelineType::Sky)];
				if (!Sky.IsValid())
				{
					return;
				}
				IRHICommandList& Commands = Context.CommandList;
				const FRHIRenderingColorAttachment Color = MakeLoadColor(Context, Hdr);
				const FRHIRenderingDepthAttachment DepthAttachment =
					MakeDepth(Context, Depth, ERHILoadOp::Load);
				FRHIRenderingInfo Info{};
				Info.RenderArea       = Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment   = &DepthAttachment;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				Commands.SetScissor(0, 0, Extent.Width, Extent.Height);
				Commands.BindPipeline(Sky);
				Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
				const FRHITextureHandle Textures[1] = { NoiseTexture };
				BindSceneTextures(Commands, 1, Textures);
				Commands.Draw(3);
				Commands.EndRendering();
			};
		});
	++LastFramePassCount;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Jimao.VfxWeatherPass
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddVfxPass(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	const FRDGTextureHandle Hdr    = FrameHdrHandle;
	const FRDGTextureHandle Depth  = FrameDepthHandle;
	const FRHIExtent2D      Extent = RDG.GetTextureExtent(Hdr);
	const std::array<std::uint32_t, 4> Ranges = ParticleRanges;
	const std::array<std::uint32_t, 2> Decals = DecalRange;

	(void)RDG.AddPass("Jimao.VfxWeatherPass",
		[this, SetupTask, Hdr, Depth, Extent, Ranges,
			Decals](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			Pass.WriteTexture(Hdr, ERHITextureState::ColorAttachment);
			// The depth is SAMPLED (soft-particle fade + manual occlusion), never attached: attaching it
			// while sampling it in the same render pass would be a feedback loop.
			Pass.ReadTexture(Depth, ERHITextureState::ShaderRead);

			return [this, Hdr, Depth, Extent, Ranges, Decals](const FRDGPassContext& Context)
			{
				IRHICommandList& Commands = Context.CommandList;
				const FRHIRenderingColorAttachment Color = MakeLoadColor(Context, Hdr);
				FRHIRenderingInfo Info{};
				Info.RenderArea       = Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment  = nullptr;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				Commands.SetScissor(0, 0, Extent.Width, Extent.Height);

				const FRHITextureHandle Textures[1] = { Context.GetRHITexture(Depth) };
				const auto DrawBatch = [&](EPipelineType Type, std::uint32_t First, std::uint32_t Count,
					std::uint32_t Mode)
				{
					if (Count == 0)
					{
						return;
					}
					const FRHIPipelineHandle Pipeline = Pipelines[static_cast<std::size_t>(Type)];
					if (!Pipeline.IsValid())
					{
						return;
					}
					Commands.BindPipeline(Pipeline);
					Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
					BindSceneStorage(Commands, Context.Slot);
					BindSceneTextures(Commands, 1, Textures);
					FBatchPushConstants Push{};
					Push.Params[0] = First;
					Push.Params[1] = Count;
					Push.Params[2] = Mode;
					Commands.PushConstants(Pipeline, 0, KBatchPushConstantBytes, &Push);
					// Six generated vertices per instance; `FirstInstance` is the SSBO base.
					Commands.Draw(6, Count, 0, First);
				};

				DrawBatch(EPipelineType::VfxAlpha, Ranges[0], Ranges[1], 0u);
				DrawBatch(EPipelineType::VfxAdditive, Ranges[2], Ranges[3], 0u);
				DrawBatch(EPipelineType::VfxDecal, Decals[0], Decals[1], 0u);
				// 4096 procedural rain streaks + 512 ground splashes: zero CPU vertex work, and the
				// vertex stage culls a streak the moment it falls inside an interior volume.
				if (Scene.RainLevel > 0.01f)
				{
					DrawBatch(EPipelineType::VfxAlpha, 0u, 4096u, 1u);
					DrawBatch(EPipelineType::VfxAlpha, 0u, 512u, 2u);
				}

				Commands.EndRendering();
			};
		});
	++LastFramePassCount;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Jimao.ViewModelPass
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddViewModelPass(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	const FRDGTextureHandle Hdr    = FrameHdrHandle;
	const FRDGTextureHandle Depth  = FrameDepthHandle;
	const FRHIExtent2D      Extent = RDG.GetTextureExtent(Hdr);
	const std::uint32_t     QuadMesh = QuadMeshId;

	(void)RDG.AddPass("Jimao.ViewModelPass",
		[this, SetupTask, Hdr, Depth, Extent, QuadMesh](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			Pass.WriteTexture(Hdr, ERHITextureState::ColorAttachment);
			Pass.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);

			return [this, Hdr, Depth, Extent, QuadMesh](const FRDGPassContext& Context)
			{
				if (Render == nullptr || Materials.empty() || Context.Slot >= SlotCount)
				{
					return;
				}
				IRHICommandList& Commands = Context.CommandList;
				const FRHIRenderingColorAttachment Color = MakeLoadColor(Context, Hdr);
				// The weapon lives in its OWN Reverse-Z depth window: the previous depth is CLEARED to the
				// FAR plane (0.0) here, so the PAC-9 can never clip into a container wall, and the
				// viewport's `[0.95, 1.0]` range keeps every weapon fragment packed into the NEAR 5% of
				// the depth buffer (Reverse-Z: 1.0 is the near plane).
				const FRHIRenderingDepthAttachment DepthAttachment =
					MakeDepth(Context, Depth, ERHILoadOp::Clear);
				FRHIRenderingInfo Info{};
				Info.RenderArea       = Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment  = &DepthAttachment;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height), 0.95f, 1.0f);
				Commands.SetScissor(0, 0, Extent.Width, Extent.Height);

				const FRHIPipelineHandle ViewModel =
					Pipelines[static_cast<std::size_t>(EPipelineType::ViewModel)];
				if (ViewModel.IsValid() && Render != nullptr)
				{
					for (const FJimaoDrawItem& Item : Scene.ViewModelItems)
					{
						const FMaterialEntry& Material = Materials[(std::min)(
							static_cast<std::size_t>(Item.MaterialId), Materials.size() - 1u)];
						const FRHITextureHandle Textures[5] = { Material.Albedo, Material.Orm,
							Material.Normal, WhiteTexture, EnvTexture };
						Commands.BindPipeline(ViewModel);
						Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
						BindSceneStorage(Commands, Context.Slot);
						BindSceneTextures(Commands, 5, Textures);
						const FMeshGeometry Mesh = Render->GetMeshGeometry(Item.MeshId);
						if (!Mesh.IsValid()
							|| !VertexFactory.BindStreams(Commands, Mesh,
								EVertexFactoryPassType::Default))
						{
							continue;
						}
						FScenePushConstants Push{};
						Push.Model           = Item.Model;
						Push.Tint            = Item.ColorTint;
						Push.ObjectParams[0] = Item.MaterialId;
						Push.ObjectParams[2] = FObjectFlags::ViewModel;
						Commands.PushConstants(ViewModel, 0, KScenePushConstantBytes, &Push);
						Commands.DrawIndexed(Mesh.IndexCount);
					}
				}

				// The parallax holosight: a PREMULTIPLIED card, so its reticle blooms without a cut-out.
				const FRHIPipelineHandle Holo = Pipelines[static_cast<std::size_t>(EPipelineType::Holosight)];
				const FMeshGeometry     Quad = (Render != nullptr)
					? Render->GetMeshGeometry(QuadMesh)
					: FMeshGeometry{};
				if (Holo.IsValid() && Scene.bShowHolosight && Quad.IsValid())
				{
					Commands.BindPipeline(Holo);
					Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
					BindSceneStorage(Commands, Context.Slot);
					const FRHITextureHandle Textures[1] = { NoiseTexture };
					BindSceneTextures(Commands, 1, Textures);
					if (VertexFactory.BindStreams(Commands, Quad, EVertexFactoryPassType::Default))
					{
						FScenePushConstants Push{};
						Push.Model           = Scene.HolosightModel;
						Push.Tint            = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
						Push.ObjectParams[0] = 0u;
						Push.ObjectParams[2] = FObjectFlags::ViewModel;
						Commands.PushConstants(Holo, 0, KScenePushConstantBytes, &Push);
						Commands.DrawIndexed(Quad.IndexCount);
					}
				}

				// The cross-star muzzle flash (additive, seeded per shot).
				const FRHIPipelineHandle Flash =
					Pipelines[static_cast<std::size_t>(EPipelineType::MuzzleFlash)];
				if (Flash.IsValid() && Scene.bShowMuzzleFlash && Quad.IsValid())
				{
					Commands.BindPipeline(Flash);
					Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
					BindSceneStorage(Commands, Context.Slot);
					const FRHITextureHandle Textures[1] = { NoiseTexture };
					BindSceneTextures(Commands, 1, Textures);
					if (VertexFactory.BindStreams(Commands, Quad, EVertexFactoryPassType::Default))
					{
						FScenePushConstants Push{};
						Push.Model           = Scene.MuzzleFlashModel;
						Push.Tint            = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
						Push.ObjectParams[0] = 0u;
						Push.ObjectParams[2] = FObjectFlags::ViewModel;
						Commands.PushConstants(Flash, 0, KScenePushConstantBytes, &Push);
						Commands.DrawIndexed(Quad.IndexCount);
					}
				}

				Commands.EndRendering();
			};
		});
	++LastFramePassCount;
}

} // namespace Maho::JimaoRender