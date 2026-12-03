/// @file
/// @brief The `PostProcess` chain and the `UI` HUD pass of 《几猫》.
///
/// Chain (every target is an RDG TRANSIENT, so a steady-state frame allocates no `VkImage` at all):
///   1. `Jimao.SsaoVolumePass`  half-res SSAO + ray-marched sun shafts  -> HDR transient (ao, rgb)
///   2. `Jimao.BloomDown0..3`   13-tap Karis downsample (+ prefilter on level 0)
///   3. `Jimao.BloomUp2..0`     9-tap tent upsample, ADDITIVE into the next-larger level
///   4. `Jimao.ToneMapPass`     ACES/AgX composite (+ glare, vignette, damage, grain) -> RGBA8 transient
///   5. `Jimao.FxaaPass`        FXAA 3.11 luma edge blend -> `JimaoLdrOut` (the present source)
///   6. `Jimao.HudPass`         (UI stage) the 2D vector HUD, drawn straight onto `JimaoLdrOut`

#include "JimaoRenderModule.h"
#include "JimaoRenderShaders.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho::JimaoRender
{

namespace
{

[[nodiscard]] FRHIRenderingColorAttachment PostLoadColor(const FRDGPassContext& Context,
	FRDGTextureHandle Handle)
{
	FRHIRenderingColorAttachment Attachment{};
	Attachment.Texture = Context.GetRHITexture(Handle);
	Attachment.LoadOp  = ERHILoadOp::Load;
	Attachment.StoreOp = ERHIStoreOp::Store;
	return Attachment;
}

[[nodiscard]] FRHIRenderingColorAttachment PostClearColor(const FRDGPassContext& Context,
	FRDGTextureHandle Handle)
{
	FRHIRenderingColorAttachment Attachment{};
	Attachment.Texture    = Context.GetRHITexture(Handle);
	Attachment.LoadOp     = ERHILoadOp::Clear;
	Attachment.StoreOp    = ERHIStoreOp::Store;
	Attachment.ClearValue = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };
	return Attachment;
}

/// @brief Half-resolution (or quarter, ...) extent of a bloom level.
[[nodiscard]] FRHIExtent2D BloomExtent(FRHIExtent2D Full, std::uint32_t Level) noexcept
{
	const std::uint32_t Shift = Level + 1u;
	return FRHIExtent2D{ (std::max)(1u, Full.Width >> Shift), (std::max)(1u, Full.Height >> Shift) };
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Jimao.SsaoVolumePass
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddSsaoVolumePass(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	const FRHIExtent2D Full    = LastExtent;
	const FRHIExtent2D Half{ (std::max)(1u, Full.Width / 2u), (std::max)(1u, Full.Height / 2u) };

	FRHITextureDesc Desc{};
	Desc.Width     = Half.Width;
	Desc.Height    = Half.Height;
	Desc.MipLevels = 1;
	Desc.Format    = ERHIFormat::R16G16B16A16_SFloat;
	Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled;
	Desc.DebugName = "JimaoAoVolume";
	FrameAoVolHandle = RDG.CreateTransientTexture(Desc);
	if (!FrameAoVolHandle.IsValid())
	{
		return;
	}

	const FRDGTextureHandle AoVol  = FrameAoVolHandle;
	const FRDGTextureHandle Depth  = FrameDepthHandle;
	const FRDGTextureHandle Shadow = FrameShadowHandle;

	(void)RDG.AddPass("Jimao.SsaoVolumePass",
		[this, SetupTask, AoVol, Depth, Shadow, Half](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			Pass.WriteTexture(AoVol, ERHITextureState::ColorAttachment);
			// Both are sampled: the RDG derives the depth `DepthStencilAttachment -> ShaderRead`
			// transition here, which is exactly the layout conflict the plan warns about.
			Pass.ReadTexture(Depth, ERHITextureState::ShaderRead);
			Pass.ReadTexture(Shadow, ERHITextureState::ShaderRead);

			return [this, AoVol, Depth, Shadow, Half](const FRDGPassContext& Context)
			{
				const FRHIPipelineHandle Pipeline =
					Pipelines[static_cast<std::size_t>(EPipelineType::SsaoVolume)];
				if (!Pipeline.IsValid())
				{
					return;
				}
				IRHICommandList& Commands = Context.CommandList;
				const FRHIRenderingColorAttachment Color = PostClearColor(Context, AoVol);
				FRHIRenderingInfo Info{};
				Info.RenderArea       = Half;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment  = nullptr;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Half.Width),
					static_cast<float>(Half.Height));
				Commands.SetScissor(0, 0, Half.Width, Half.Height);
				Commands.BindPipeline(Pipeline);
				Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
				BindSceneStorage(Commands, Context.Slot);
				const FRHITextureHandle Textures[3] = { Context.GetRHITexture(Depth), NoiseTexture,
					Context.GetRHITexture(Shadow) };
				BindSceneTextures(Commands, 3, Textures);
				FPostPushConstants Push{};
				Push.Params0 = FVec4{ 0.0f, 0.0f, 1.0f / static_cast<float>(Half.Width),
					1.0f / static_cast<float>(Half.Height) };
				Commands.PushConstants(Pipeline, 0, KPostPushConstantBytes, &Push);
				Commands.Draw(3);
				Commands.EndRendering();
			};
		});
	++LastFramePassCount;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Bloom: 4 Karis downsamples + 3 additive tent upsamples
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddBloomPasses(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	constexpr std::uint32_t KLevels = 4;
	const FRHIExtent2D      Full    = LastExtent;

	std::array<FRDGTextureHandle, KLevels> Level{};
	std::array<FRHIExtent2D, KLevels>      LevelExtent{};
	for (std::uint32_t Index = 0; Index < KLevels; ++Index)
	{
		const FRHIExtent2D Extent = BloomExtent(Full, Index);
		FRHITextureDesc Desc{};
		Desc.Width     = Extent.Width;
		Desc.Height    = Extent.Height;
		Desc.MipLevels = 1;
		Desc.Format    = ERHIFormat::R16G16B16A16_SFloat;
		Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled;
		Desc.DebugName = "JimaoBloom";
		Level[Index]       = RDG.CreateTransientTexture(Desc);
		LevelExtent[Index] = Extent;
		if (!Level[Index].IsValid())
		{
			return;
		}
	}
	FrameBloomHandle = Level[0];

	const FRDGTextureHandle Hdr = FrameHdrHandle;
	const FRHIPipelineHandle Down =
		Pipelines[static_cast<std::size_t>(EPipelineType::BloomDown)];
	const FRHIPipelineHandle Up   = Pipelines[static_cast<std::size_t>(EPipelineType::BloomUp)];
	if (!Down.IsValid() || !Up.IsValid())
	{
		return;
	}

	for (std::uint32_t Index = 0; Index < KLevels; ++Index)
	{
		const FRDGTextureHandle Source  = (Index == 0) ? Hdr : Level[Index - 1];
		const FRHIExtent2D      SrcSize = (Index == 0) ? Full : LevelExtent[Index - 1];
		const FRDGTextureHandle Target  = Level[Index];
		const FRHIExtent2D      DstSize = LevelExtent[Index];
		const float             Threshold = (Index == 0) ? 0.82f : 0.0f;

		(void)RDG.AddPass("Jimao.BloomDown", 
			[this, SetupTask, Source, Target, SrcSize, DstSize, Threshold, Down](IRDGPassBuilder& Pass)
				-> FRDGExecuteFn
			{
				Pass.GetTaskBuilder().DependsOn(SetupTask);
				Pass.ReadTexture(Source, ERHITextureState::ShaderRead);
				Pass.WriteTexture(Target, ERHITextureState::ColorAttachment);

				return [this, Source, Target, SrcSize, DstSize, Threshold,
						   Down](const FRDGPassContext& Context)
				{
					IRHICommandList& Commands = Context.CommandList;
					const FRHIRenderingColorAttachment Color = PostClearColor(Context, Target);
					FRHIRenderingInfo Info{};
					Info.RenderArea       = DstSize;
					Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
					Info.DepthAttachment  = nullptr;
					Commands.BeginRendering(Info);
					Commands.SetViewport(0.0f, 0.0f, static_cast<float>(DstSize.Width),
						static_cast<float>(DstSize.Height));
					Commands.SetScissor(0, 0, DstSize.Width, DstSize.Height);
					Commands.BindPipeline(Down);
					Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
					const FRHITextureHandle Textures[1] = { Context.GetRHITexture(Source) };
					BindSceneTextures(Commands, 1, Textures);
					FPostPushConstants Push{};
					Push.Params0 = FVec4{ Threshold, 0.0f, 1.0f / static_cast<float>(SrcSize.Width),
						1.0f / static_cast<float>(SrcSize.Height) };
					Commands.PushConstants(Down, 0, KPostPushConstantBytes, &Push);
					Commands.Draw(3);
					Commands.EndRendering();
				};
			});
		++LastFramePassCount;
	}

	// Upsample from the smallest level back toward level 0, ADDITIVE into the larger target.
	for (std::uint32_t Index = KLevels - 1; Index > 0; --Index)
	{
		const FRDGTextureHandle Source  = Level[Index];
		const FRHIExtent2D      SrcSize = LevelExtent[Index];
		const FRDGTextureHandle Target  = Level[Index - 1];
		const FRHIExtent2D      DstSize = LevelExtent[Index - 1];

		(void)RDG.AddPass("Jimao.BloomUp",
			[this, SetupTask, Source, Target, SrcSize, DstSize, Up](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				Pass.GetTaskBuilder().DependsOn(SetupTask);
				Pass.ReadTexture(Source, ERHITextureState::ShaderRead);
				// `Load` + the Additive blend state accumulate onto the level's own downsample.
				Pass.WriteTexture(Target, ERHITextureState::ColorAttachment);

				return [this, Source, Target, SrcSize, DstSize,
						   Up](const FRDGPassContext& Context)
				{
					IRHICommandList& Commands = Context.CommandList;
					const FRHIRenderingColorAttachment Color = PostLoadColor(Context, Target);
					FRHIRenderingInfo Info{};
					Info.RenderArea       = DstSize;
					Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
					Info.DepthAttachment  = nullptr;
					Commands.BeginRendering(Info);
					Commands.SetViewport(0.0f, 0.0f, static_cast<float>(DstSize.Width),
						static_cast<float>(DstSize.Height));
					Commands.SetScissor(0, 0, DstSize.Width, DstSize.Height);
					Commands.BindPipeline(Up);
					Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
					const FRHITextureHandle Textures[1] = { Context.GetRHITexture(Source) };
					BindSceneTextures(Commands, 1, Textures);
					FPostPushConstants Push{};
					Push.Params0 = FVec4{ 1.0f, 0.0f, 1.0f / static_cast<float>(SrcSize.Width),
						1.0f / static_cast<float>(SrcSize.Height) };
					Commands.PushConstants(Up, 0, KPostPushConstantBytes, &Push);
					Commands.Draw(3);
					Commands.EndRendering();
				};
			});
		++LastFramePassCount;
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Tone map + FXAA
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddToneMapPass(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	const FRHIExtent2D Full = LastExtent;

	FRHITextureDesc Desc{};
	Desc.Width     = Full.Width;
	Desc.Height    = Full.Height;
	Desc.MipLevels = 1;
	// The tone mapper writes LINEAR colour, so the 8-bit intermediate is an sRGB target as well: the
	// hardware does the linear -> sRGB encode on write, which puts the limited 8 bits where the eye
	// needs them instead of crushing the whole night scene into a handful of linear codes.
	Desc.Format    = ERHIFormat::R8G8B8A8_SRGB;
	Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled;
	Desc.DebugName = "JimaoPostColor";
	FramePostColorHandle = RDG.CreateTransientTexture(Desc);
	if (!FramePostColorHandle.IsValid())
	{
		return;
	}

	const FRDGTextureHandle PostColor = FramePostColorHandle;
	const FRDGTextureHandle Hdr       = FrameHdrHandle;
	const FRDGTextureHandle AoVol     = FrameAoVolHandle;
	const FRDGTextureHandle Bloom     = FrameBloomHandle;
	const FRDGTextureHandle Ldr       = FrameLdrHandle;

	// 1) Composite + tone map into the 8-bit intermediate.
	(void)RDG.AddPass("Jimao.ToneMapPass",
		[this, SetupTask, PostColor, Hdr, AoVol, Bloom, Full](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			Pass.ReadTexture(Hdr, ERHITextureState::ShaderRead);
			Pass.ReadTexture(AoVol, ERHITextureState::ShaderRead);
			Pass.ReadTexture(Bloom, ERHITextureState::ShaderRead);
			Pass.WriteTexture(PostColor, ERHITextureState::ColorAttachment);

			return [this, PostColor, Hdr, AoVol, Bloom, Full](const FRDGPassContext& Context)
			{
				const FRHIPipelineHandle Pipeline =
					Pipelines[static_cast<std::size_t>(EPipelineType::ToneMap)];
				if (!Pipeline.IsValid())
				{
					return;
				}
				IRHICommandList& Commands = Context.CommandList;
				const FRHIRenderingColorAttachment Color = PostClearColor(Context, PostColor);
				FRHIRenderingInfo Info{};
				Info.RenderArea       = Full;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment  = nullptr;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Full.Width),
					static_cast<float>(Full.Height));
				Commands.SetScissor(0, 0, Full.Width, Full.Height);
				Commands.BindPipeline(Pipeline);
				Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
				const FRHITextureHandle Textures[3] = { Context.GetRHITexture(Hdr),
					Context.GetRHITexture(AoVol), Context.GetRHITexture(Bloom) };
				BindSceneTextures(Commands, 3, Textures);
				FPostPushConstants Push{};
				Push.Params0 = FVec4{ 1.0f / static_cast<float>(Full.Width),
					1.0f / static_cast<float>(Full.Height), 0.0f, 0.0f };
				Commands.PushConstants(Pipeline, 0, KPostPushConstantBytes, &Push);
				Commands.Draw(3);
				Commands.EndRendering();
			};
		});
	++LastFramePassCount;

	// 2) FXAA into the present source (the LDR target the readback / PNG capture also reads).
	(void)RDG.AddPass("Jimao.FxaaPass",
		[this, SetupTask, PostColor, Ldr, Full](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			Pass.ReadTexture(PostColor, ERHITextureState::ShaderRead);
			Pass.WriteTexture(Ldr, ERHITextureState::ColorAttachment);

			return [this, PostColor, Ldr, Full](const FRDGPassContext& Context)
			{
				const FRHIPipelineHandle Pipeline =
					Pipelines[static_cast<std::size_t>(EPipelineType::Fxaa)];
				if (!Pipeline.IsValid())
				{
					return;
				}
				IRHICommandList& Commands = Context.CommandList;
				const FRHIRenderingColorAttachment Color = PostClearColor(Context, Ldr);
				FRHIRenderingInfo Info{};
				Info.RenderArea       = Full;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment  = nullptr;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Full.Width),
					static_cast<float>(Full.Height));
				Commands.SetScissor(0, 0, Full.Width, Full.Height);
				Commands.BindPipeline(Pipeline);
				Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
				const FRHITextureHandle Textures[1] = { Context.GetRHITexture(PostColor) };
				BindSceneTextures(Commands, 1, Textures);
				FPostPushConstants Push{};
				Push.Params0 = FVec4{ 0.0f, 0.0f, 1.0f / static_cast<float>(Full.Width),
					1.0f / static_cast<float>(Full.Height) };
				Commands.PushConstants(Pipeline, 0, KPostPushConstantBytes, &Push);
				Commands.Draw(3);
				Commands.EndRendering();
			};
		});
	++LastFramePassCount;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Jimao.HudPass
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoRenderModule::AddHudPass(IRDGBuilder& RDG, FTaskHandle SetupTask)
{
	if (FrameHudInstances.empty())
	{
		return;
	}

	const FRDGTextureHandle Ldr    = FrameLdrHandle;
	const FRHIExtent2D      Extent = LastExtent;
	const std::uint32_t     Count  = static_cast<std::uint32_t>(
		(std::min)(FrameHudInstances.size(), static_cast<std::size_t>(KMaxHudSlots)));

	(void)RDG.AddPass("Jimao.HudPass",
		[this, SetupTask, Ldr, Extent, Count](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(SetupTask);
			Pass.WriteTexture(Ldr, ERHITextureState::ColorAttachment);

			return [this, Ldr, Extent, Count](const FRDGPassContext& Context)
			{
				const FRHIPipelineHandle Pipeline =
					Pipelines[static_cast<std::size_t>(EPipelineType::Hud)];
				if (!Pipeline.IsValid())
				{
					return;
				}
				IRHICommandList& Commands = Context.CommandList;
				const FRHIRenderingColorAttachment Color = PostLoadColor(Context, Ldr);
				FRHIRenderingInfo Info{};
				Info.RenderArea       = Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment  = nullptr;
				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				Commands.SetScissor(0, 0, Extent.Width, Extent.Height);
				Commands.BindPipeline(Pipeline);
				Commands.BindUniformBuffer(0, SceneUniformBuffers[Context.Slot]);
				BindSceneStorage(Commands, Context.Slot);
				const FRHITextureHandle Textures[1] = { FontAtlas };
				BindSceneTextures(Commands, 1, Textures);
				// The glyph atlas is a 128x128 texel grid addressed by EXACT cell rectangles, so it is
				// sampled point-wise with clamp-to-edge: a linear filter would blend the ink into the
				// empty margin (soft, smeared letters) and a `Repeat` wrap would let the right-hand cell
				// bleed into the left-hand one. Re-binding after `BindSceneTextures` is what overrides
				// the scene sampler for this one slot.
				Commands.BindSampledTexture(0, FontAtlas, ERHISamplerType::NearestClamp);
				FBatchPushConstants Push{};
				Push.Params[0] = 0u;
				Push.Params[1] = Count;
				Commands.PushConstants(Pipeline, 0, KBatchPushConstantBytes, &Push);
				// Six generated vertices per HUD instance, one instance per primitive / glyph quad.
				Commands.Draw(6, Count, 0, 0);
				Commands.EndRendering();
			};
		});
	++LastFramePassCount;
}

} // namespace Maho::JimaoRender