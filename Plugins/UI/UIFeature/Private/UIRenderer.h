/// @file
/// @brief Pure-`IRHI` renderer for an ImGui `ImDrawData` snapshot (`UIFeature.dll` private header).
/// @note ZERO `imgui_impl_vulkan`, ZERO `vulkan.h`: `UIFeature` replays the draw data through the
///       backend-agnostic `IRHICommandList`, which is exactly what makes ONE code path serve both the
///       Desktop 1.3 dynamic-rendering track and the Mobile 1.1 render-pass track with no branch here.
/// @note The ImGui context is NEVER touched by this file: the translation layer snapshots the draw data
///       into a `FUIDrawPacket` (plain vectors) on the submit thread, and this renderer replays that
///       packet on whatever worker records the pass.
/// @note ONE GUI context means ONE dynamic buffer pair per ring slot: there is no per-stream index any
///       more, because a single-context game UI produces exactly one packet per frame.
#pragma once

#include <RHI/IRHI.h>
#include <Render/IRender.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

/// @brief ImGui's context is a private implementation detail: this header stays `<imgui.h>`-free.
struct ImGuiContext;

namespace Maho::UIFeatureDetail
{

/// @brief Hard ceiling for the per-ring-slot dynamic vertex / index buffers.
inline constexpr std::size_t KMaxUISlots = 16;

/// @brief One UI vertex, byte-identical to `ImDrawVert` (`pos.xy` / `uv` / packed `ABGR`).
struct FUIDrawVertex
{
	float         X = 0.0f;
	float         Y = 0.0f;
	float         U = 0.0f;
	float         V = 0.0f;
	std::uint32_t Color = 0; ///< packed `R | G << 8 | B << 16 | A << 24`, unpacked in the vertex shader
};

static_assert(sizeof(FUIDrawVertex) == 20,
	"FUIDrawVertex must stay 20 bytes: it is the vertex layout the UI pipeline declares");

/// @brief One resolved draw command: everything the replay needs, with NO ImGui pointer in it.
struct FUIDrawCommand
{
	std::uint32_t    IndexCount   = 0;
	std::uint32_t    IndexOffset  = 0; ///< first index inside `FUIDrawPacket::Indices`
	std::uint32_t    VertexOffset = 0; ///< first vertex inside `FUIDrawPacket::Vertices`
	FRHITextureHandle Texture{};
	std::int32_t     ScissorX      = 0;
	std::int32_t     ScissorY      = 0;
	std::uint32_t    ScissorWidth  = 0;
	std::uint32_t    ScissorHeight = 0;

	// ── Wave 2C.1 (appended) ────────────────────────────────────────────────────────────────────────
	/// @brief `true` = the bound texture is the 3-channel MSDF atlas, so the replay binds the MSDF
	///        pipeline (`median(r, g, b)` + `fwidth`) instead of the classic coverage pipeline.
	bool             bMsdfGlyphs  = false;
};

/// @brief An ImGui frame flattened into value data (the ONLY thing that crosses to the worker thread).
struct FUIDrawPacket
{
	std::vector<FUIDrawVertex>  Vertices;
	std::vector<std::uint32_t>  Indices; ///< always 32-bit: one index format, no `ImDrawIdx` dependency
	std::vector<FUIDrawCommand> Commands;
	FRHIExtent2D                DisplaySize{};
	float                       ScaleX     = 0.0f;
	float                       ScaleY     = 0.0f;
	float                       TranslateX = 0.0f;
	float                       TranslateY = 0.0f;
	/// @brief Wave 2C.1: the screen-space distance range the MSDF fragment stage applies to this frame.
	float                       MsdfScreenPxRange = 1.0f;

	[[nodiscard]] bool IsEmpty() const noexcept
	{
		return Commands.empty() || Indices.empty() || Vertices.empty();
	}
};

/// @brief One ring slot's dynamic geometry buffers (grown on the SUBMIT thread, never on a worker).
struct FUISlotBuffers
{
	FRHIBufferHandle VertexBuffer{};
	FRHIBufferHandle IndexBuffer{};
	std::uint64_t    VertexCapacityBytes = 0;
	std::uint64_t    IndexCapacityBytes  = 0;
};

/// @brief The UI pass renderer: one pipeline, one font atlas, `K` dynamic buffer pairs.
class FUIRenderer
{
public:
	FUIRenderer()  = default;
	~FUIRenderer() = default;

	FUIRenderer(const FUIRenderer&)            = delete;
	FUIRenderer& operator=(const FUIRenderer&) = delete;

	/// @brief Compiles the two shaders, builds the pipeline, uploads the font atlas and sizes the ring.
	/// @param Context The one game UI context (`nullptr` is a bug, not a mode).
	/// @note Runs on the frame thread at `IRenderFeature::InitializeResources` time.
	[[nodiscard]] bool Initialize(IRenderService& InRender, IRHI& InDevice, std::size_t FramesInFlight,
		ERHIFormat ColorFormat, ImGuiContext* Context);

	/// @brief Releases every GPU object this feature owns (the cached pipeline belongs to the renderer).
	void Release(IRHI& Device);

	/// @brief Makes sure `Slot`'s buffers can hold one packet. Called on the SUBMIT thread.
	[[nodiscard]] bool EnsureSlotCapacity(std::size_t Slot, std::uint64_t VertexBytes,
		std::uint64_t IndexBytes);

	/// @brief Replays one packet into `ColorTarget` (no depth attachment, alpha blended, scissored).
	///
	/// The caller OWNS the load behaviour because the UI renders into its own composite target
	/// (`GameCompositeColor`) instead of on top of the 3D passes: `LoadOp::Clear` (the default) wipes the
	/// target with `ClearColor` first, so the previous frame's pixels can never bleed through a
	/// translucent panel. A `Clear` still runs when the packet is empty — an untouched target is not a
	/// legal "initialized" target.
	/// @param LoadOp     `Clear` (default) or `Load`.
	/// @param ClearColor The colour `LoadOp == Clear` writes (ignored otherwise).
	void Draw(IRHI& Device, IRHICommandList& Commands, const FUIDrawPacket& Packet,
		FRHITextureHandle ColorTarget, FRHIExtent2D Extent, std::size_t Slot,
		ERHILoadOp LoadOp = ERHILoadOp::Clear,
		FRHIClearColor ClearColor = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f });

	[[nodiscard]] bool              IsReady() const noexcept { return bReady; }
	/// @brief The number of RING slots (the caller's `Adv.Slot % GetSlotCount()` divisor).
	[[nodiscard]] std::size_t       GetSlotCount() const noexcept { return RingSlotCount; }

	/// @brief Decodes an `ImTextureID`-shaped value back into a module-boundary-safe GPU handle.
	[[nodiscard]] static FRHITextureHandle DecodeTextureId(std::uint64_t Encoded) noexcept
	{
		return FRHITextureHandle{ static_cast<std::uint32_t>(Encoded & 0xFFFFFFFFull),
			static_cast<std::uint32_t>(Encoded >> 32) };
	}

	// ── Wave 2C.1: the MSDF glyph texture and its pipeline ─────────────────────────────────────────

	/// @brief Uploads (or replaces) the 3-channel MSDF atlas this renderer's MSDF pipeline samples.
	///
	/// The pixels arrive as `R8G8B8` and are stored as `R8G8B8A8_UNorm` (alpha forced to 255) because the
	/// RHI's format set has no 24-bit case: the fragment stage reads `.rgb` and never touches alpha.
	/// @param Rgb8 `Width * Height * 3` bytes, row-major, top-down.
	/// @return `false` for a degenerate size / a short buffer / a failed texture creation.
	[[nodiscard]] bool SetMsdfAtlas(IRHI& Device, std::uint32_t Width, std::uint32_t Height,
		std::span<const std::uint8_t> Rgb8);

	/// @brief The MSDF atlas handle (`FUIDrawCommand::bMsdfGlyphs` commands bind it), invalid until set.
	[[nodiscard]] FRHITextureHandle GetMsdfTexture() const noexcept { return MsdfTexture; }
	[[nodiscard]] bool              IsMsdfReady() const noexcept { return bMsdfReady; }

	/// @brief Size of the classic coverage atlas (what `GetFontAtlasMetrics` reports in Alpha8 mode).
	[[nodiscard]] std::uint32_t GetCoverageAtlasWidth() const noexcept { return FontTextureWidth; }
	[[nodiscard]] std::uint32_t GetCoverageAtlasHeight() const noexcept { return FontTextureHeight; }

private:
	/// @brief Builds the context's font atlas and uploads it as the sampler texture.
	[[nodiscard]] bool CreateFontTexture(IRHI& Device, ImGuiContext* Context);
	[[nodiscard]] bool CreatePipeline();
	/// @brief Compiles the MSDF fragment stage and creates the second pipeline (same vertex layout).
	[[nodiscard]] bool CreateMsdfPipeline();

	IRHI*                         RHI = nullptr;
	IRenderService*               Render = nullptr;
	/// @brief The colour format the owning project's canvas uses (the UI pipeline must match it).
	ERHIFormat                    PipelineColorFormat = ERHIFormat::R8G8B8A8_UNorm;
	FRHIPipelineHandle            Pipeline{};
	/// @brief The font atlas of the ONE context: every `ImGui::Image` shares the same sampler slot.
	FRHITextureHandle             FontTexture{};
	std::uint32_t                 FontTextureWidth  = 0;
	std::uint32_t                 FontTextureHeight = 0;
	/// @brief Wave 2C.1: the MSDF pipeline and the 3-channel atlas it samples (`nullptr`-free handles).
	FRHIPipelineHandle            MsdfPipeline{};
	FRHITextureHandle             MsdfTexture{};
	std::uint32_t                 MsdfTextureWidth  = 0;
	std::uint32_t                 MsdfTextureHeight = 0;
	bool                          bMsdfReady = false;
	std::size_t                   RingSlotCount     = 0;
	std::vector<FUISlotBuffers>   Slots;
	bool                          bReady = false;
};

} // namespace Maho::UIFeatureDetail