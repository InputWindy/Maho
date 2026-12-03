/// @file
/// @brief The ONLY translation boundary of the whole UI stack: ImGui `ImDrawData` -> `IRHI` draws.
///
/// Design constraints (M3 architecture red lines):
///   - NO `imgui_impl_vulkan` and NO `vulkan.h`: the backend is `IRHICommandList`, so the SAME code path
///     renders on the Desktop 1.3 dynamic-rendering track and on the Mobile 1.1 render-pass track. The
///     UI pass binds ONE colour attachment and `DepthAttachment = nullptr`, which is why the pipeline's
///     `DepthFormat` is `ERHIFormat::Unknown` — it matches both tiers exactly, with zero validation
///     error about a render pass / dynamic-rendering depth mismatch.
///   - The ImGui context is never touched here from a worker thread: the caller snapshots the frame into
///     a `FUIDrawPacket` (plain vectors of PODs) and this file replays that packet.
///   - Per-ring-slot dynamic vertex / index buffers are `CpuToGpu` and grown on the SUBMIT thread; the
///     old buffers go through the RHI's two-frame deferred destroy, so a frame still in flight can never
///     read memory that was just freed.

#include "UIRenderer.h"

#include <Log/ILog.h>

#include <imgui.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::UIFeatureDetail
{
namespace
{

/// @brief Push-constant block: `vec2 uScale` + `vec2 uTranslate` == exactly 16 bytes.
struct FUIPushConstants
{
	float ScaleX     = 0.0f;
	float ScaleY     = 0.0f;
	float TranslateX = 0.0f;
	float TranslateY = 0.0f;
};

static_assert(sizeof(FUIPushConstants) == 16, "the UI push-constant block must stay 16 bytes");

/// @brief Initial dynamic-buffer size per ring slot (grown on demand, never shrunk).
inline constexpr std::uint64_t KInitialVertexBytes = 64ull * 1024ull;
inline constexpr std::uint64_t KInitialIndexBytes  = 32ull * 1024ull;

/// @brief Vertex stage: pixel coordinates -> clip space, packed colour unpacked by hand.
///
/// The `0xFFu` masks are deliberate: `ImDrawVert::col` is a packed `R | G << 8 | B << 16 | A << 24`
/// value, and unpacking it in GLSL keeps `ERHIVertexFormat` free of an extra `UNorm8x4` case (the RHI
/// deliberately exposes only `Float2/3/4` + `UInt32`).
constexpr const char* KVertexShader = R"GLSL(#version 450

layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in uint aColor;

layout(push_constant) uniform UIPushConstantBlock
{
    vec2 Scale;
    vec2 Translate;
} uPC;

layout(location = 0) out vec2 vUV;
layout(location = 1) out vec4 vColor;

void main()
{
    vUV    = aUV;
    vColor = vec4(float(aColor & 0xFFu),
                  float((aColor >> 8u) & 0xFFu),
                  float((aColor >> 16u) & 0xFFu),
                  float((aColor >> 24u) & 0xFFu)) / 255.0;
    gl_Position = vec4(aPos * uPC.Scale + uPC.Translate, 0.0, 1.0);
}
)GLSL";

/// @brief Fragment stage: the font atlas (or a UI image) modulated by the interpolated vertex colour.
///
/// `uFontTex` sits at `set = 0, binding = KMaxUniformBindings (4) + 0`, the one Set 0 convention shared
/// by every tier and driven by `SampledTextureBindingCount = 1`.
constexpr const char* KFragmentShader = R"GLSL(#version 450

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;

layout(set = 0, binding = 4) uniform sampler2D uFontTex;

layout(location = 0) out vec4 OutColor;

void main()
{
    OutColor = vColor * texture(uFontTex, vUV);
}
)GLSL";

/// @brief Set 0 sampled-texture slot the UI pipeline consumes (`0` -> GLSL `binding = 4`).
inline constexpr std::uint32_t KFontTextureSlot = 0;

/// @brief Encodes a module-boundary-safe GPU handle into an `ImTextureID` (zero pointer, 64 bits).
[[nodiscard]] constexpr std::uint64_t EncodeTextureId(FRHITextureHandle Handle) noexcept
{
	return (static_cast<std::uint64_t>(Handle.Generation) << 32)
		| static_cast<std::uint64_t>(Handle.Index);
}

/// @brief Rounds a byte count up to a 4 KB multiple, so a buffer never ends on a sub-texel boundary.
[[nodiscard]] constexpr std::uint64_t RoundUp4K(std::uint64_t Bytes) noexcept
{
	return ((Bytes + 4095ull) / 4096ull) * 4096ull;
}

} // namespace

bool FUIRenderer::Initialize(IRenderService& InRender, IRHI& InDevice, std::size_t FramesInFlight,
	ERHIFormat ColorFormat, ImGuiContext* Context)
{
	Release(InDevice);

	Render              = &InRender;
	RHI                 = &InDevice;
	PipelineColorFormat = ColorFormat;

	if (!CreatePipeline())
	{
		Release(InDevice);
		return false;
	}
	if (!CreateFontTexture(InDevice, Context))
	{
		Release(InDevice);
		return false;
	}

	RingSlotCount = (std::max)(std::size_t{ 1 }, (std::min)(FramesInFlight, KMaxUISlots));
	// One buffer pair per ring slot: a single-context game UI produces exactly one packet per frame.
	Slots.assign(RingSlotCount, FUISlotBuffers{});
	for (std::size_t Slot = 0; Slot < RingSlotCount; ++Slot)
	{
		if (!EnsureSlotCapacity(Slot, KInitialVertexBytes, KInitialIndexBytes))
		{
			MAHO_LOG_ERROR("UIFeature", "dynamic UI buffer creation failed (slot={})", Slot);
			Release(InDevice);
			return false;
		}
	}

	bReady = true;
	MAHO_LOG_INFO("UIFeature",
		"renderer ready ({} ring slots, font atlas {}x{}, push constants {} B)", RingSlotCount,
		FontTextureWidth, FontTextureHeight, static_cast<unsigned>(sizeof(FUIPushConstants)));
	return true;
}

void FUIRenderer::Release(IRHI& InDevice)
{
	for (FUISlotBuffers& Buffer : Slots)
	{
		if (Buffer.VertexBuffer.IsValid())
		{
			InDevice.DestroyBuffer(Buffer.VertexBuffer);
		}
		if (Buffer.IndexBuffer.IsValid())
		{
			InDevice.DestroyBuffer(Buffer.IndexBuffer);
		}
		Buffer = FUISlotBuffers{};
	}
	Slots.clear();
	RingSlotCount = 0;

	if (FontTexture.IsValid())
	{
		InDevice.DestroyTexture(FontTexture);
	}
	FontTexture       = {};
	FontTextureWidth  = 0;
	FontTextureHeight = 0;

	// The pipeline is CACHED BY THE RENDERER (`GetOrCreateGraphicsPipeline`): it survives a hot reload
	// and is released in `IRenderService::Shutdown`, so this feature never destroys it.
	Pipeline = {};

	bReady = false;
	Render = nullptr;
	RHI    = nullptr;
}

bool FUIRenderer::CreatePipeline()
{
	if (Render == nullptr)
	{
		return false;
	}

	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	if (!Render->CompileGlslToSpirv(KVertexShader, false, VertexSpirv))
	{
		MAHO_LOG_ERROR("UIFeature", "UI vertex shader compilation failed");
		return false;
	}
	if (!Render->CompileGlslToSpirv(KFragmentShader, true, FragmentSpirv))
	{
		MAHO_LOG_ERROR("UIFeature", "UI fragment shader compilation failed");
		return false;
	}

	const FRHIVertexBinding VertexBindings[] = {
		FRHIVertexBinding{ 0, static_cast<std::uint32_t>(sizeof(FUIDrawVertex)), false },
	};
	const FRHIVertexAttribute VertexAttributes[] = {
		FRHIVertexAttribute{ 0, 0, ERHIVertexFormat::Float2,
			static_cast<std::uint32_t>(offsetof(FUIDrawVertex, X)) },
		FRHIVertexAttribute{ 1, 0, ERHIVertexFormat::Float2,
			static_cast<std::uint32_t>(offsetof(FUIDrawVertex, U)) },
		FRHIVertexAttribute{ 2, 0, ERHIVertexFormat::UInt32,
			static_cast<std::uint32_t>(offsetof(FUIDrawVertex, Color)) },
	};

	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv                = VertexSpirv;
	Desc.FragmentSpirv              = FragmentSpirv;
	Desc.VertexBindings             = VertexBindings;
	Desc.VertexAttributes           = VertexAttributes;
	Desc.ColorFormat                = PipelineColorFormat;
	// The UI pass binds ONLY the colour attachment, so `Unknown` is the depth format the render pass /
	// dynamic-rendering info declares on BOTH tiers. `D32_SFloat` here would be a validation error.
	Desc.DepthFormat                = ERHIFormat::Unknown;
	Desc.PushConstantBytes          = static_cast<std::uint32_t>(sizeof(FUIPushConstants));
	Desc.UniformBindingCount        = 0;
	Desc.SampledTextureBindingCount = 1;
	Desc.bAlphaBlend                = true;
	Desc.bDepthTest                 = false;
	Desc.bDepthWrite                = false;
	Desc.DepthCompareOp             = ERHICompareOp::Always;
	Desc.CullMode                   = ERHICullMode::None;
	Desc.FrontFace                  = ERHIFrontFace::CounterClockwise;
	Desc.DebugName                  = "UIFeature.ImGui";

	Pipeline = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_ERROR("UIFeature", "UI graphics pipeline creation failed");
		Pipeline = {};
		return false;
	}
	return true;
}

bool FUIRenderer::CreateFontTexture(IRHI& InDevice, ImGuiContext* Context)
{
	FontTexture = {};
	if (Context == nullptr)
	{
		MAHO_LOG_ERROR("UIFeature", "no ImGui context to build a font atlas from");
		return false;
	}

	// The atlas belongs to the context, so the context must be current while it is built and while the
	// texture id is published back into it.
	ImGui::SetCurrentContext(Context);
	ImGuiIO& IO = ImGui::GetIO();
	if (IO.Fonts == nullptr)
	{
		MAHO_LOG_ERROR("UIFeature", "the ImGui context has no font atlas");
		return false;
	}

	constexpr const char* KDebugName = "UIFeature.FontAtlas";

	unsigned char* Pixels = nullptr;
	int            Width  = 0;
	int            Height = 0;
	IO.Fonts->GetTexDataAsRGBA32(&Pixels, &Width, &Height);
	if (Pixels == nullptr || Width <= 0 || Height <= 0)
	{
		MAHO_LOG_ERROR("UIFeature", "{}: the ImGui font atlas produced no pixels", KDebugName);
		return false;
	}

	FRHITextureDesc Desc{};
	Desc.Width     = static_cast<std::uint32_t>(Width);
	Desc.Height    = static_cast<std::uint32_t>(Height);
	Desc.MipLevels = 1;
	Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	Desc.DebugName = KDebugName;

	FontTexture = InDevice.CreateTexture(Desc);
	if (!FontTexture.IsValid())
	{
		MAHO_LOG_ERROR("UIFeature", "{}: font atlas texture creation failed ({}x{})", KDebugName, Width,
			Height);
		return false;
	}

	const auto ByteCount = static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height) * 4u;
	const std::span<const std::byte> PixelBytes(reinterpret_cast<const std::byte*>(Pixels), ByteCount);
	// The default copy region (`{0,0,0}`) means "the WHOLE mip" -- never `FRHIExtent3D`'s `{1,1,1}`
	// default, which would upload a single texel and leave every glyph invisible.
	if (!InDevice.UploadTexture(FontTexture, PixelBytes))
	{
		MAHO_LOG_ERROR("UIFeature", "{}: font atlas upload failed", KDebugName);
		return false;
	}

	// The translator and every `ImGui::Image` share this encoding: a 64-bit value handle, no pointer.
	IO.Fonts->SetTexID(static_cast<ImTextureID>(EncodeTextureId(FontTexture)));

	FontTextureWidth  = static_cast<std::uint32_t>(Width);
	FontTextureHeight = static_cast<std::uint32_t>(Height);
	return true;
}

bool FUIRenderer::EnsureSlotCapacity(std::size_t Slot, std::uint64_t VertexBytes,
	std::uint64_t IndexBytes)
{
	if (RHI == nullptr || Slot >= Slots.size())
	{
		return false;
	}

	FUISlotBuffers& Buffer = Slots[Slot];

	const auto Grow = [this, Slot](FRHIBufferHandle& Handle, std::uint64_t& Capacity,
		std::uint64_t Required, ERHIBufferUsage Usage, const char* DebugName) -> bool
	{
		if (Required <= Capacity && Handle.IsValid())
		{
			return true;
		}

		// 1.5x headroom (rounded to 4 KB) so a UI that grows by one line does not reallocate every frame.
		const std::uint64_t NewCapacity = RoundUp4K((std::max)(Required, Capacity + (Capacity / 2)));
		if (Handle.IsValid())
		{
			// Two-frame deferred destroy inside the RHI: a frame still in flight keeps reading the old
			// allocation until its own slot fence has been waited.
			RHI->DestroyBuffer(Handle);
			Handle = {};
		}

		FRHIBufferDesc Desc{};
		Desc.SizeBytes = NewCapacity;
		Desc.Usage     = Usage;
		// Persistently mapped: the execute body writes the packet straight into the ring buffer.
		Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
		Desc.DebugName = DebugName;

		Handle = RHI->CreateBuffer(Desc);
		if (!Handle.IsValid())
		{
			MAHO_LOG_ERROR("UIFeature", "{} buffer allocation failed ({} B, slot={})", DebugName,
				NewCapacity, Slot);
			Capacity = 0;
			return false;
		}
		Capacity = NewCapacity;
		return true;
	};

	if (!Grow(Buffer.VertexBuffer, Buffer.VertexCapacityBytes, VertexBytes, ERHIBufferUsage::Vertex,
			"UIFeature.Vertices"))
	{
		return false;
	}
	return Grow(Buffer.IndexBuffer, Buffer.IndexCapacityBytes, IndexBytes, ERHIBufferUsage::Index,
		"UIFeature.Indices");
}

void FUIRenderer::Draw(IRHI& InDevice, IRHICommandList& Commands, const FUIDrawPacket& Packet,
	FRHITextureHandle ColorTarget, FRHIExtent2D Extent, std::size_t Slot, ERHILoadOp LoadOp,
	FRHIClearColor ClearColor)
{
	if (!bReady || !ColorTarget.IsValid() || Extent.Width == 0 || Extent.Height == 0)
	{
		return;
	}

	// The clear below is the pass's whole job when there is nothing to draw, so these guards decide
	// whether GEOMETRY is emitted — not whether the target is initialized. A frame whose UI declared
	// nothing still leaves a cleared, well-defined composite target behind.
	const bool bSlotUsable = Slot < Slots.size();

	const FUISlotBuffers* Buffer = bSlotUsable ? &Slots[Slot] : nullptr;
	bool                  bDraw   = Buffer != nullptr && !Packet.IsEmpty() && Pipeline.IsValid()
		&& Buffer->VertexBuffer.IsValid() && Buffer->IndexBuffer.IsValid();

	if (bDraw)
	{
		const std::span<const FUIDrawVertex> VertexBytes(Packet.Vertices.data(), Packet.Vertices.size());
		const std::span<const std::uint32_t> IndexBytes(Packet.Indices.data(), Packet.Indices.size());
		if (VertexBytes.size_bytes() > Buffer->VertexCapacityBytes
			|| IndexBytes.size_bytes() > Buffer->IndexCapacityBytes)
		{
			// `EnsureSlotCapacity` runs on the submit thread; a mismatch here means the packet outgrew the
			// ring between snapshot and replay, which must never silently truncate geometry.
			bDraw = false;
		}
		else if (!InDevice.UploadBuffer(Buffer->VertexBuffer, std::as_bytes(VertexBytes))
			|| !InDevice.UploadBuffer(Buffer->IndexBuffer, std::as_bytes(IndexBytes)))
		{
			bDraw = false;
		}
	}

	FRHIRenderingColorAttachment ColorAttachment{};
	ColorAttachment.Texture    = ColorTarget;
	ColorAttachment.LoadOp     = LoadOp;
	ColorAttachment.StoreOp    = ERHIStoreOp::Store;
	ColorAttachment.ClearValue = ClearColor;

	FRHIRenderingInfo RenderingInfo{};
	RenderingInfo.RenderArea       = Extent;
	RenderingInfo.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
	RenderingInfo.DepthAttachment  = nullptr; // no depth attachment: the pipeline declares `Unknown`

	const FUIPushConstants PushConstants{ Packet.ScaleX, Packet.ScaleY, Packet.TranslateX,
		Packet.TranslateY };

	Commands.BeginRendering(RenderingInfo);
	if (!bDraw)
	{
		// Clear-only frame (no declared widgets, or a geometry allocation failure): the attachment still
		// has to be initialized, and this is the ONE place that happens.
		Commands.EndRendering();
		return;
	}

	Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
		static_cast<float>(Extent.Height));
	Commands.SetScissor(0, 0, Extent.Width, Extent.Height);
	Commands.BindPipeline(Pipeline);
	Commands.PushConstants(Pipeline, 0, static_cast<std::uint32_t>(sizeof(FUIPushConstants)),
		&PushConstants);
	Commands.BindVertexBuffer(0, Buffer->VertexBuffer);
	// The packet's index buffer is ALWAYS 32-bit (`FUIDrawPacket::Indices`): one index format, so no
	// `ImDrawIdx` width decision has to cross the module boundary.
	Commands.BindIndexBuffer(Buffer->IndexBuffer, 0, true);

	FRHITextureHandle BoundTexture{};
	for (const FUIDrawCommand& Command : Packet.Commands)
	{
		if (Command.IndexCount == 0 || Command.ScissorWidth == 0 || Command.ScissorHeight == 0)
		{
			continue; // an empty scissor is a clipped-out window, not a validation error to provoke
		}

		Commands.SetScissor(Command.ScissorX, Command.ScissorY, Command.ScissorWidth,
			Command.ScissorHeight);

		// An Image node with an invalid handle falls back to the font atlas, so the sampler slot is
		// always a REAL texture (a null bind is a validation error, and it would also sample garbage).
		const FRHITextureHandle Texture =
			Command.Texture.IsValid() ? Command.Texture : FontTexture;
		if (Texture != BoundTexture)
		{
			Commands.BindSampledTexture(KFontTextureSlot, Texture, ERHISamplerType::LinearClamp);
			BoundTexture = Texture;
		}

		Commands.DrawIndexed(Command.IndexCount, 1, Command.IndexOffset,
			static_cast<std::int32_t>(Command.VertexOffset));
	}

	Commands.EndRendering();
}

} // namespace Maho::UIFeatureDetail