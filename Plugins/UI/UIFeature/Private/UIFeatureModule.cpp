// @file
// @brief Anonymous `UIFeature.dll`: the ONE translation boundary of the declarative UI stack, plus the
//        anonymous `IRenderFeature` that draws the resulting `ImDrawData` through `IRHI`.
//
// Design constraints (M1 lean scope -- a SINGLE-CONTEXT GAME UI RENDERER):
//   - ImGui 1.91.9 is compiled PRIVATELY into this DLL and is included by exactly the translation units
//     of it that live in this directory. `UI.dll` never sees `imgui.h`, and neither does any other
//     plugin. Docking is NOT enabled: one context, one render scope, no dockspace.
//   - NO `imgui_impl_vulkan`: the renderer (`UIRenderer.cpp`) replays the draw data through
//     `IRHICommandList`, which is what makes ONE binary serve Desktop 1.3 and Mobile 1.1 unchanged.
//   - The context is touched ONLY on the submit thread: `SetupPasses` builds each frame and flattens it
//     into a `FUIDrawPacket`, and the worker that records the UI pass only ever sees that value packet.
//   - The input stream is consumed through `IPlatform::ReadInputFrames` with THIS plugin's own cursor,
//     so the demo application keeps its cursor and neither consumer steals the other's events.
//   - Interactions travel back as `FUIEvent`s (`IUIService::PushEvent`), never as a `Delegate` and never
//     as an `ImGui::` call from consumer code.
//   - The PALETTE is part of this boundary too: a consumer names `EUIThemeType` (`SetTheme`), and
//     `Private/UITheme.cpp` is the only place a colour or a metric is spelled. The request is applied
//     HERE, on the context's own thread, immediately before that frame's `NewFrame`.
//
// The TWO-RT pipeline (the whole reason the composite target exists):
//   1. every 3D feature draws into the PURE `"Scene3DColor"` (+ `"Scene3DDepth"`);
//   2. THIS feature samples `"Scene3DColor"` (as a fullscreen `##SceneBackground` quad) and alpha blends
//      every declared game widget on top of it, WRITING `"GameCompositeColor"`;
//   3. the RDG's present source becomes `"GameCompositeColor"`.
// No pass ever samples the image it writes, so there is no Vulkan read/write feedback loop anywhere in
// the chain -- and when this feature does not run, the present source simply stays the 3D image.

#include "UIRenderer.h"
#include "UITheme.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <UI/IUI.h>

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

// ── Win32 virtual-key codes (the Platform plugin publishes raw `VK_*` values) ─────────────────
constexpr std::uint32_t KVkBack      = 0x08u;
constexpr std::uint32_t KVkTab       = 0x09u;
constexpr std::uint32_t KVkReturn    = 0x0Du;
constexpr std::uint32_t KVkShift     = 0x10u;
constexpr std::uint32_t KVkControl   = 0x11u;
constexpr std::uint32_t KVkMenu      = 0x12u;
constexpr std::uint32_t KVkEscape    = 0x1Bu;
constexpr std::uint32_t KVkSpace     = 0x20u;
constexpr std::uint32_t KVkPrior     = 0x21u;
constexpr std::uint32_t KVkNext      = 0x22u;
constexpr std::uint32_t KVkEnd       = 0x23u;
constexpr std::uint32_t KVkHome      = 0x24u;
constexpr std::uint32_t KVkLeft      = 0x25u;
constexpr std::uint32_t KVkUp        = 0x26u;
constexpr std::uint32_t KVkRight     = 0x27u;
constexpr std::uint32_t KVkDown      = 0x28u;
constexpr std::uint32_t KVkInsert    = 0x2Du;
constexpr std::uint32_t KVkDelete    = 0x2Eu;
constexpr std::uint32_t KVkDigit0    = 0x30u;
constexpr std::uint32_t KVkDigit9    = 0x39u;
constexpr std::uint32_t KVkKeyA      = 0x41u;
constexpr std::uint32_t KVkKeyZ      = 0x5Au;
constexpr std::uint32_t KVkF1        = 0x70u;
constexpr std::uint32_t KVkF12       = 0x7Bu;
constexpr std::uint32_t KVkLeftShift = 0xA0u;
constexpr std::uint32_t KVkRightAlt  = 0xA5u;

/// @brief Nesting ceiling for the recursive tree translation (a malformed tree cannot blow the stack).
constexpr int KMaxUINodeDepth = 32;

/// @brief Fixed-capacity `InputText` edit buffer (a widget value, not a document).
constexpr std::size_t KMaxInputTextCharacters = 255;

/// @brief Ceiling for the translator-side per-node caches (`InputText` buffers / `Image` rects).
///
/// The caches are keyed by `(ViewId, NodeId)`, so a producer that declares a NEW id every frame would
/// otherwise grow them without bound. Clearing on overflow is the cheap, obviously-bounded policy: the
/// only cost is that an edit buffer re-syncs from its declaration once.
constexpr std::size_t KMaxNodeStateEntries = 4096;

/// @brief Longest frame delta ImGui is allowed to see, so a debugger pause cannot fling an animation.
constexpr float KMaxUIDeltaTime = 0.1f;

/// @brief Smallest frame delta: protects ImGui's `io.DeltaTime > 0` assertion on a zero-length frame.
constexpr float KMinUIDeltaTime = 1.0f / 1000.0f;

/// @brief Overlay background alpha for `bOverlay` views (the scene stays readable underneath).
constexpr float KOverlayBackgroundAlpha = 0.55f;

/// @brief The GAME composite target's clear colour: pure black, immediately covered by the fullscreen
///        3D background quad. It only ever shows through where that quad cannot reach (a zero-size
///        display), which is exactly the case where "black" is the honest answer.
constexpr Maho::FRHIClearColor KGameCompositeClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

/// @brief The default render scope: the views a game translates.
inline constexpr const char* KGameRenderScope = "Game";

/// @brief The em size the MSDF text path draws at when a node does not ask for another one.
///
/// It is deliberately tied to the context's own font size (see `FrameFontPixelSize`), so a theme that
/// scales the ImGui font scales the MSDF text with it instead of diverging by a pixel.
inline constexpr float KDefaultMsdfEmSize = 13.0f;

/// @brief Atlas resolution of the MSDF glyph cells (an em is baked at this many texels).
///
/// 32 texels per em with a 4-texel distance band is the sweet spot a UI actually needs: it stays sharp
/// up to roughly 4x the design size, which covers a 4K HUD rendered from a 1080p layout.
inline constexpr float KMsdfGlyphPixelSize = 32.0f;

/// @brief Half-width of the encoded MSDF band, in atlas texels.
inline constexpr float KMsdfPixelRange = 4.0f;

/// @brief Ceiling on baked MSDF glyphs (a cache, not a font file: the atlas is 512 x 512 for 256 cells).
inline constexpr std::uint32_t KMsdfMaxGlyphs = 256u;

/// @brief Maps one Win32 virtual-key code to its `ImGuiKey` (`ImGuiKey_None` when unmapped).
[[nodiscard]] ImGuiKey MapVirtualKey(std::uint32_t VirtualKey) noexcept
{
	if (VirtualKey >= KVkKeyA && VirtualKey <= KVkKeyZ)
	{
		return static_cast<ImGuiKey>(ImGuiKey_A + static_cast<int>(VirtualKey - KVkKeyA));
	}
	if (VirtualKey >= KVkDigit0 && VirtualKey <= KVkDigit9)
	{
		return static_cast<ImGuiKey>(ImGuiKey_0 + static_cast<int>(VirtualKey - KVkDigit0));
	}
	if (VirtualKey >= KVkF1 && VirtualKey <= KVkF12)
	{
		return static_cast<ImGuiKey>(ImGuiKey_F1 + static_cast<int>(VirtualKey - KVkF1));
	}

	switch (VirtualKey)
	{
	case KVkBack:      return ImGuiKey_Backspace;
	case KVkTab:       return ImGuiKey_Tab;
	case KVkReturn:    return ImGuiKey_Enter;
	case KVkEscape:    return ImGuiKey_Escape;
	case KVkSpace:     return ImGuiKey_Space;
	case KVkPrior:     return ImGuiKey_PageUp;
	case KVkNext:      return ImGuiKey_PageDown;
	case KVkEnd:       return ImGuiKey_End;
	case KVkHome:      return ImGuiKey_Home;
	case KVkLeft:      return ImGuiKey_LeftArrow;
	case KVkUp:        return ImGuiKey_UpArrow;
	case KVkRight:     return ImGuiKey_RightArrow;
	case KVkDown:      return ImGuiKey_DownArrow;
	case KVkInsert:    return ImGuiKey_Insert;
	case KVkDelete:    return ImGuiKey_Delete;
	case KVkLeftShift: return ImGuiKey_LeftShift;
	case KVkRightAlt:  return ImGuiKey_RightAlt;
	default:           break;
	}

	// Generic modifier keys are published as `VK_SHIFT` / `VK_CONTROL` / `VK_MENU` with no left/right
	// information; ImGui wants them as a MOD key so `ImGuiMod_Ctrl` shortcuts work.
	switch (VirtualKey)
	{
	case KVkShift:   return ImGuiMod_Shift;
	case KVkControl: return ImGuiMod_Ctrl;
	case KVkMenu:    return ImGuiMod_Alt;
	default:         break;
	}
	return ImGuiKey_None;
}

/// @brief Per-`(ViewId, NodeId)` `InputText` edit state.
///
/// The buffer is synced from the declared node value only while the widget is NOT focused, so the
/// character a user is typing is never overwritten by the producer's next frame's declaration.
struct FTextEditState
{
	std::string Buffer;
	bool        bActive = false;
};

/// @brief Per-`(ViewId, NodeId)` last measured `bFillAvailable` Image rectangle (drives `ViewportResized`).
struct FImageRectState
{
	float PosX     = -1.0f;
	float PosY     = -1.0f;
	float Width    = -1.0f;
	float Height   = -1.0f;
	bool  bHovered = false;
};

/// @brief Builds the `(ViewId, NodeId)` cache key without allocating a temporary concatenation per widget.
[[nodiscard]] std::string MakeNodeKey(std::string_view ViewId, std::string_view NodeId)
{
	std::string Key;
	Key.reserve(ViewId.size() + NodeId.size() + 1);
	Key.append(ViewId);
	Key.push_back('\x1F'); // unit separator: cannot appear in a declared id
	Key.append(NodeId);
	return Key;
}

/// @brief The anonymous `UIFeature` module: `IModule` + `IRenderFeature` + `IUIFeatureService`.
class FUIFeatureModule final : public Maho::IModule,
	public Maho::IRenderFeature,
	public Maho::IUIFeatureService
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IRenderFeature ─────────────────────────────────────────────────────────────────────

	[[nodiscard]] std::string_view GetName() const noexcept override { return "UIFeature"; }

	/// @brief UI composite passes are the LAST stage: they sample the 3D image and must therefore never
	///        be scheduled by module-install order (`InstallBatch` may register UIFeature before
	///        MeshFeature, which used to put this pass first and sample an undrawn 3D target).
	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::UI;
	}

	bool InitializeResources(Maho::IRenderService& InRender, Maho::IRHI& InRHI) override;
	void ReleaseResources(Maho::IRHI& InRHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

	// ── IUIFeatureService ──────────────────────────────────────────────────────────────────

	void SetRenderScope(std::string_view Scope) override;
	[[nodiscard]] std::string GetRenderScope() const override;
	void SetTheme(Maho::EUIThemeType Type) override;
	[[nodiscard]] Maho::EUIThemeType GetTheme() const noexcept override;
	[[nodiscard]] bool WantCaptureMouse() const noexcept override;
	[[nodiscard]] bool WantCaptureKeyboard() const noexcept override;

	// ── IUIFeatureService (Wave 2C.1, appended) ───────────────────────────────────────────
	void SetFontRasterType(Maho::EUIFontRasterType Type) override;
	[[nodiscard]] Maho::EUIFontRasterType GetFontRasterType() const noexcept override;
	bool SetFontFallbackFaces(const std::vector<Maho::FUIFontFaceDesc>& Faces) override;
	[[nodiscard]] std::vector<Maho::FUIFontFaceDesc> GetFontFallbackFaces() const override;
	[[nodiscard]] bool GetFontAtlasMetrics(Maho::FUIFontAtlasMetrics& OutMetrics) const override;
	[[nodiscard]] float MeasureTextWidth(std::string_view Utf8, float FontPixelSize) const override;

private:
	// ── Frame construction (submit thread only) ────────────────────────────────────────────

	/// @brief Feeds the context's `ImGuiIO` from the published platform ring, advancing `Cursor`.
	void ConsumePlatformInput(ImGuiIO& IO, std::uint64_t& Cursor);
	/// @brief Discards everything already published (a new raw consumer must never replay history).
	void PrimeCursor(std::uint64_t& Cursor);

	[[nodiscard]] float ComputeDeltaTime() noexcept;

	/// @brief Applies a palette `SetTheme` recorded, on THIS (context-owning) thread.
	/// @return The palette now in effect, or `std::nullopt` when nothing had to be applied.
	[[nodiscard]] std::optional<Maho::EUIThemeType> ApplyPendingTheme();

	void TranslateViews(Maho::IUIService& UI, std::string_view Scope);
	void TranslateView(const Maho::FUIViewSnapshot& View, Maho::IUIService& UI);
	void TranslateNodes(std::string_view ViewId, const std::vector<Maho::FUINode>& Nodes,
		Maho::IUIService& UI, int Depth);
	void TranslateNode(std::string_view ViewId, const Maho::FUINode& Node, Maho::IUIService& UI,
		int Depth);

	// ── Wave 2C.1: MSDF font plumbing + gamepad navigation ────────────────────────────────

	/// @brief Applies a `SetFontRasterType` / `SetFontFallbackFaces` request on the frame thread.
	///
	/// Building the atlas allocates and writes pixels, so it happens HERE (the frame thread), never in a
	/// consumer's `Set...` call: a producer may reconfigure typography from any thread while the
	/// translator keeps drawing the previous atlas for one more frame.
	void ApplyPendingFontSettings();

	/// @brief Bakes `LiveFaces` into a fresh `FUIFontAtlas` and uploads it to the MSDF pipeline.
	[[nodiscard]] bool RebuildMsdfAtlas();

	/// @brief Font size the MSDF text path uses this frame (derived from the context's own font).
	[[nodiscard]] float ResolveFrameEmSize() const;

	/// @brief Reserves a text row and draws it through the MSDF pipeline (`""` when MSDF is inactive).
	void DrawMsdfLabel(std::string_view Utf8, const Maho::FVec4& Color, bool bWrapToAvailable);

	/// @brief Draws one MSDF text run at an explicit screen origin (no layout cursor change).
	void DrawMsdfText(std::string_view Utf8, float FontPixelSize, const Maho::FVec4& Color,
		const ImVec2& Origin, float WrapWidth, float LineHeight);

	/// @brief Turns this frame's d-pad / Enter / Escape presses into `IUIService::NavigateFocus` calls.
	///
	/// Runs BEFORE the views are translated so the focus state a frame renders is the state that frame's
	/// input produced. It is also the only place the LAYOUT engine is driven from the render path: the
	/// call to `ComputeViewLayout` is a cache hit on every static frame (see its stats), which is exactly
	/// the "a static HUD costs one hash walk, not a re-layout" claim.
	void ConsumeNavigationInput(Maho::IUIService& UI);

	/// @brief Records the `bFillAvailable` Image's rectangle and emits `ViewportResized` on a change.
	void PublishViewportRect(std::string_view ViewId, std::string_view NodeId, const ImVec2& Min,
		const ImVec2& Size, bool bHovered);

	/// @brief Composites the PURE 3D image as a fixed, non-interactive fullscreen background window.
	///
	/// The `Scene3DColor` texture is sampled by the UI pass's own fragment shader and the declared
	/// widgets are drawn ON TOP of it inside the SAME target, so the 3D scene and the UI never share a
	/// render pass -- and the pass writes a DIFFERENT image from the one it reads.
	/// @param Scene3DTexture The 3D colour image; an invalid handle simply draws nothing.
	void DrawSceneBackground(Maho::FRHITextureHandle Scene3DTexture);

	[[nodiscard]] Maho::UIFeatureDetail::FUIDrawPacket BuildFrame(Maho::FRHIExtent2D Extent,
		Maho::FRHITextureHandle Scene3DTexture);
	/// @brief Flattens `ImGui::GetDrawData()` into the worker-safe value packet.
	/// @param MsdfTexture The MSDF atlas handle: a command that samples it is flagged `bMsdfGlyphs` so
	///                    the replay binds the median/`fwidth` pipeline instead of the coverage one.
	static void FlattenDrawData(const ImDrawData& Data, Maho::FRHIExtent2D Extent,
		Maho::FRHITextureHandle MsdfTexture, Maho::UIFeatureDetail::FUIDrawPacket& Packet);

	void PushEvent(std::string_view ViewId, std::string_view NodeId, Maho::EUIEventType Type) const;

	/// @brief Drops a per-node cache that a producer has grown past the ceiling.
	void TrimNodeCaches();

	// ── State ──────────────────────────────────────────────────────────────────────────────

	Maho::IRenderService* Render = nullptr;
	Maho::IRHI*           RHI    = nullptr;
	Maho::UIFeatureDetail::FUIRenderer Renderer;

	/// @brief The ONE game UI context of this process.
	ImGuiContext* GameContext = nullptr;

	/// @brief Guards the declarative controls (they may be set from any thread).
	mutable std::mutex        ControlMutex;
	std::string               RenderScope    = KGameRenderScope;
	Maho::EUIThemeType        RequestedTheme = Maho::EUIThemeType::Default;
	bool                      bThemePending  = true;
	/// @brief The context still owes its baseline palette (applied once, on its first frame).
	bool                      bBaselineThemePending = true;

	// ── Wave 2C.1: typography control (also guarded by `ControlMutex`) ─────────────────────
	Maho::EUIFontRasterType                RequestedFontRasterType = Maho::EUIFontRasterType::Alpha8;
	std::vector<Maho::FUIFontFaceDesc>     RequestedFontFaces;
	bool                                   bFontSettingsPending = true;

	// ── Wave 2C.1: submit-thread typography state ─────────────────────────────────────────
	/// @brief The chain the frame thread actually measures and bakes with (a copy: no borrowed pointer).
	std::vector<Maho::FUIFontFaceDesc>     LiveFaces;
	Maho::FUIFontAtlas                     MsdfAtlas;
	Maho::FRHITextureHandle                MsdfTextureHandle{};
	/// @brief `true` = the frame draws text through the MSDF pipeline this frame.
	bool                                   bMsdfActive = false;
	float                                  FrameEmSize = KDefaultMsdfEmSize;
	/// @brief The view gamepad input drives (remembered so the choice survives a frame with no view).
	std::string                            NavViewId;
	std::vector<Maho::FUIFontFaceDesc>     MeasureFaces;

	// ── Submit-thread-only state ───────────────────────────────────────────────────────────

	std::uint64_t                       GameInputCursor = 0;
	float                               FrameDeltaTime  = KMinUIDeltaTime;
	std::vector<Maho::FInputFrame>      InputScratch;
	std::vector<Maho::FUIViewSnapshot>  ViewScratch;
	std::unordered_map<std::string, FTextEditState>  TextEdits;
	std::unordered_map<std::string, FImageRectState> ImageRects;

	std::chrono::steady_clock::time_point LastFrameTime{};
	bool                                  bHasLastFrameTime = false;
	bool                                  bFeatureRegistered = false;
	/// @brief One-shot diagnostic: it proves the UI pass produced real geometry (never "the pass ran but
	///        had nothing to draw").
	bool                                  bLoggedPacket = false;
};

// ── Lifetime ───────────────────────────────────────────────────────────────────────────────

bool FUIFeatureModule::Startup(Maho::FModuleContext& ModuleContext)
{
	(void)ModuleContext;

	if (Maho::GetUIFeatureService() != nullptr)
	{
		MAHO_LOG_ERROR("UIFeature", "an IUIFeatureService is already registered; refusing a second one");
		return false;
	}

	// ONE context per module instance: a hot reload therefore gets a genuinely fresh one, and the
	// previous instance's state cannot leak into the new one.
	IMGUI_CHECKVERSION();
	GameContext = ImGui::CreateContext();
	if (GameContext == nullptr)
	{
		MAHO_LOG_ERROR("UIFeature", "ImGui::CreateContext failed");
		return false;
	}

	ImGui::SetCurrentContext(GameContext);
	ImGuiIO& IO            = ImGui::GetIO();
	IO.BackendPlatformName = "Maho.Platform.Game";
	IO.BackendRendererName = "Maho.RHI";
	// VtxOffset support: the replay honours `ImDrawCmd::VtxOffset`, so a 64K+ vertex frame is drawn from
	// ONE index buffer instead of being split by ImGui.
	IO.BackendFlags          |= ImGuiBackendFlags_RendererHasVtxOffset;
	// Never write a `.ini` (or a log) to disk: a hot-loaded plugin must not litter a temp directory.
	IO.IniFilename            = nullptr;
	IO.LogFilename            = nullptr;
	IO.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
	// Docking is a heavy EDITOR feature, not a game one: a single-context game UI never enables it.
	IO.ConfigFlags &= ~ImGuiConfigFlags_DockingEnable;
	ImGui::StyleColorsDark();

	// The typography baseline: the built-in Latin -> CJK -> symbol chain, applied in coverage mode until
	// a consumer asks for MSDF. `bFontSettingsPending` makes the first frame apply it on the right thread.
	RequestedFontFaces   = Maho::UIMakeDefaultFontFallbackChain();
	bFontSettingsPending = true;

	if (!ModuleContext.Services.Register<Maho::IUIFeatureService>(this))
	{
		MAHO_LOG_ERROR("UIFeature", "the IUIFeatureService slot was rejected by the service registry");
		ImGui::DestroyContext(GameContext);
		GameContext = nullptr;
		return false;
	}

	Maho::IRenderService* RenderService = Maho::GetRenderService();
	if (RenderService == nullptr)
	{
		MAHO_LOG_ERROR("UIFeature", "the IRenderService is absent (Render must be installed first)");
		(void)ModuleContext.Services.Unregister<Maho::IUIFeatureService>(this);
		ImGui::DestroyContext(GameContext);
		GameContext = nullptr;
		return false;
	}

	if (!RenderService->RegisterFeature(this))
	{
		MAHO_LOG_ERROR("UIFeature", "RegisterFeature was rejected by the renderer");
		(void)ModuleContext.Services.Unregister<Maho::IUIFeatureService>(this);
		ImGui::DestroyContext(GameContext);
		GameContext = nullptr;
		return false;
	}
	bFeatureRegistered = true;

	MAHO_LOG_INFO("UIFeature", "anonymous UI feature registered (ImGui {}, one game context, features={})",
		IMGUI_VERSION, RenderService->GetFeatureCount());
	return true;
}

void FUIFeatureModule::Shutdown(Maho::FModuleContext& ModuleContext)
{
	if (bFeatureRegistered)
	{
		// The module manager uninstalls dependents first, so Render is still alive here.
		if (Maho::IRenderService* RenderService = Maho::GetRenderService())
		{
			(void)RenderService->UnregisterFeature(this);
		}
		else if (RHI != nullptr)
		{
			ReleaseResources(*RHI);
		}
		bFeatureRegistered = false;
	}

	(void)ModuleContext.Services.Unregister<Maho::IUIFeatureService>(this);

	// All GPU objects are gone by now (the feature was unregistered above), so destroying the context
	// only frees CPU-side ImGui state.
	if (GameContext != nullptr)
	{
		ImGui::SetCurrentContext(GameContext);
		ImGui::DestroyContext(GameContext);
		GameContext = nullptr;
	}

	TextEdits.clear();
	ImageRects.clear();
	ViewScratch.clear();

	MAHO_LOG_INFO("UIFeature", "anonymous UI feature shut down");
}

bool FUIFeatureModule::InitializeResources(Maho::IRenderService& InRender, Maho::IRHI& InRHI)
{
	// Re-initialization after a hot re-plug: drop whatever a previous instance left behind.
	ReleaseResources(InRHI);

	Render = &InRender;
	RHI    = &InRHI;

	if (GameContext == nullptr)
	{
		MAHO_LOG_ERROR("UIFeature", "InitializeResources ran without an ImGui context");
		return false;
	}

	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const Maho::ERHIFormat ColorFormat =
		(Kit != nullptr) ? Kit->GetSceneColorFormat() : Maho::ERHIFormat::R8G8B8A8_UNorm;
	if (!Renderer.Initialize(InRender, InRHI, InRender.GetFramesInFlight(), ColorFormat, GameContext))
	{
		MAHO_LOG_ERROR("UIFeature", "UIRenderer initialization failed");
		Render = nullptr;
		RHI    = nullptr;
		return false;
	}
	ImGui::SetCurrentContext(GameContext);

	bHasLastFrameTime = false;
	GameInputCursor   = 0;

	// Prime the raw cursor by DISCARDING the frames that were published before this instance existed.
	// Starting from 0 would replay a stale `KeyDown` (e.g. the key that started the reload) into a
	// brand-new ImGui context, which reads as a stuck key; starting past the newest frame would lose
	// input for good. Draining history is the only correct starting point.
	PrimeCursor(GameInputCursor);

	MAHO_LOG_INFO("UIFeature", "resources ready ({} ring slots, alpha blended, no depth)",
		Renderer.GetSlotCount());
	return true;
}

void FUIFeatureModule::ReleaseResources(Maho::IRHI& InRHI)
{
	Renderer.Release(InRHI);

	TextEdits.clear();
	ImageRects.clear();
	ViewScratch.clear();
	InputScratch.clear();
	GameInputCursor   = 0;
	bHasLastFrameTime = false;
	Render            = nullptr;
	RHI               = nullptr;

	// Typography state belongs to the GPU objects that just went away.
	MsdfAtlas.Reset();
	LiveFaces.clear();
	MsdfTextureHandle = {};
	bMsdfActive       = false;
	NavViewId.clear();
}

// ── Frame construction ────────────────────────────────────────────────────────────────────

float FUIFeatureModule::ComputeDeltaTime() noexcept
{
	const auto Now = std::chrono::steady_clock::now();
	if (!bHasLastFrameTime)
	{
		LastFrameTime     = Now;
		bHasLastFrameTime = true;
		return KMinUIDeltaTime;
	}

	const std::chrono::duration<float> Delta = Now - LastFrameTime;
	LastFrameTime                            = Now;
	const float Seconds                      = Delta.count();
	if (!(Seconds > KMinUIDeltaTime)) // also rejects NaN
	{
		return KMinUIDeltaTime;
	}
	return (std::min)(Seconds, KMaxUIDeltaTime);
}

void FUIFeatureModule::PrimeCursor(std::uint64_t& Cursor)
{
	Maho::IPlatform* Platform = Maho::GetPlatform();
	if (Platform == nullptr)
	{
		return;
	}
	std::vector<Maho::FInputFrame> History;
	Platform->ReadInputFrames(Cursor, History);
}

void FUIFeatureModule::ConsumePlatformInput(ImGuiIO& IO, std::uint64_t& Cursor)
{
	Maho::IPlatform* Platform = Maho::GetPlatform();
	if (Platform == nullptr)
	{
		return; // CLI / headless: the UI still renders, it simply never receives an interaction
	}

	InputScratch.clear();
	// THIS plugin's own cursor: the demo application keeps its own, so neither consumer steals the
	// other's events (one published frame, one cursor per consumer).
	Platform->ReadInputFrames(Cursor, InputScratch);

	for (const Maho::FInputFrame& Frame : InputScratch)
	{
		IO.AddMousePosEvent(Frame.MouseX, Frame.MouseY);

		for (const Maho::FInputEvent& Event : Frame.Events)
		{
			switch (Event.Type)
			{
			case Maho::EInputEventType::KeyDown:
			case Maho::EInputEventType::KeyUp:
			{
				const ImGuiKey Key = MapVirtualKey(Event.KeyCode);
				if (Key != ImGuiKey_None)
				{
					IO.AddKeyEvent(Key, Event.Type == Maho::EInputEventType::KeyDown);
				}
				break;
			}
			case Maho::EInputEventType::CharInput:
				if (Event.Codepoint > 0 && Event.Codepoint <= 0x10FFFFu)
				{
					IO.AddInputCharacter(Event.Codepoint);
				}
				break;
			case Maho::EInputEventType::MouseMove:
				IO.AddMousePosEvent(Event.X, Event.Y);
				break;
			case Maho::EInputEventType::MouseButtonDown:
				IO.AddMouseButtonEvent(static_cast<int>(Event.Button), true);
				break;
			case Maho::EInputEventType::MouseButtonUp:
				IO.AddMouseButtonEvent(static_cast<int>(Event.Button), false);
				break;
			case Maho::EInputEventType::MouseWheel:
				IO.AddMouseWheelEvent(0.0f, Event.WheelDelta);
				break;
			case Maho::EInputEventType::WindowFocus:
				IO.AddFocusEvent(Event.bFocused);
				break;
			case Maho::EInputEventType::WindowResize:
			case Maho::EInputEventType::None:
			default:
				break; // the display size follows the RENDER extent, not the OS event
			}
		}
	}
}

std::optional<Maho::EUIThemeType> FUIFeatureModule::ApplyPendingTheme()
{
	Maho::EUIThemeType Pending = Maho::EUIThemeType::Default;
	bool               bApply  = false;
	{
		const std::lock_guard Lock(ControlMutex);
		if (bThemePending)
		{
			Pending       = RequestedTheme;
			bThemePending = false;
			bBaselineThemePending = false;
			bApply        = true;
		}
		else if (bBaselineThemePending)
		{
			// The context's own baseline: the neutral look, applied once on the very first frame.
			Pending               = Maho::EUIThemeType::Default;
			bBaselineThemePending = false;
			bApply                = true;
		}
	}

	if (!bApply)
	{
		return std::nullopt;
	}

	// The palette itself lives in `UITheme.cpp`; this call is where it reaches the context, on the one
	// thread allowed to touch it.
	Maho::UIFeatureDetail::ApplyUITheme(Pending);
	return Pending;
}

void FUIFeatureModule::TrimNodeCaches()
{
	if (TextEdits.size() > KMaxNodeStateEntries)
	{
		TextEdits.clear();
	}
	if (ImageRects.size() > KMaxNodeStateEntries)
	{
		ImageRects.clear();
	}
}

// ── Wave 2C.1: MSDF typography ───────────────────────────────────────────────────────────

void FUIFeatureModule::ApplyPendingFontSettings()
{
	Maho::EUIFontRasterType             Raster = Maho::EUIFontRasterType::Alpha8;
	std::vector<Maho::FUIFontFaceDesc>  Faces;
	bool                                bApply = false;
	{
		const std::lock_guard Lock(ControlMutex);
		if (bFontSettingsPending)
		{
			bFontSettingsPending = false;
			Raster               = RequestedFontRasterType;
			Faces                = RequestedFontFaces;
			bApply               = true;
			MeasureFaces         = Faces;
		}
	}
	if (!bApply)
	{
		return;
	}

	LiveFaces = Faces.empty() ? Maho::UIMakeDefaultFontFallbackChain() : Faces;
	if (Raster == Maho::EUIFontRasterType::Msdf)
	{
		bMsdfActive = RebuildMsdfAtlas();
		if (!bMsdfActive)
		{
			MAHO_LOG_ERROR("UIFeature", "the MSDF atlas could not be built: falling back to the "
										"coverage atlas for this frame");
		}
	}
	else
	{
		bMsdfActive       = false;
		MsdfTextureHandle = {};
	}
}

bool FUIFeatureModule::RebuildMsdfAtlas()
{
	if (RHI == nullptr || LiveFaces.empty())
	{
		return false;
	}

	Maho::FUIFontAtlasConfig Config;
	Config.GlyphPixelSize  = KMsdfGlyphPixelSize;
	Config.PixelRange      = KMsdfPixelRange;
	Config.AtlasWidthCells = 16u;
	Config.MaxGlyphs       = KMsdfMaxGlyphs;
	if (!MsdfAtlas.Build(Config, LiveFaces))
	{
		MAHO_LOG_ERROR("UIFeature", "the MSDF glyph atlas rejected its configuration");
		return false;
	}

	const Maho::FUIFontAtlasMetrics& Metrics = MsdfAtlas.GetMetrics();
	if (!Renderer.SetMsdfAtlas(*RHI, Metrics.Width, Metrics.Height, MsdfAtlas.GetMsdfPixels()))
	{
		return false;
	}
	MsdfTextureHandle = Renderer.GetMsdfTexture();

	MAHO_LOG_INFO("UIFeature",
		"MSDF atlas ready: {}x{}, {} glyphs, {} face(s), {} texels/em, band {} texels", Metrics.Width,
		Metrics.Height, Metrics.GlyphCount, Metrics.FaceCount, Metrics.CellPixelSize, Metrics.PixelRange);
	return true;
}

float FUIFeatureModule::ResolveFrameEmSize() const
{
	const float FontSize = ImGui::GetFontSize();
	if (!(FontSize > 0.0f))
	{
		return KDefaultMsdfEmSize;
	}
	return (std::max)(8.0f, (std::min)(96.0f, FontSize));
}

void FUIFeatureModule::DrawMsdfText(std::string_view Utf8, float FontPixelSize,
	const Maho::FVec4& Color, const ImVec2& Origin, float WrapWidth, float LineHeight)
{
	if (!bMsdfActive || Utf8.empty() || !(FontPixelSize > 0.0f) || !MsdfTextureHandle.IsValid())
	{
		return;
	}
	const Maho::FUIFontAtlasMetrics& Metrics = MsdfAtlas.GetMetrics();
	if (!Metrics.bBuilt || Metrics.Width == 0u || Metrics.Height == 0u)
	{
		return;
	}

	const float ViewportWidth = (ImGui::GetIO().DisplaySize.x > 0.0f) ? ImGui::GetIO().DisplaySize.x
																	 : 4096.0f;
	const float ClampedWrap   = (WrapWidth > 1.0f) ? (std::min)(WrapWidth, ViewportWidth) : ViewportWidth;

	const Maho::FUILineBreakResult Breaks =
		Maho::UIBreakTextLines(LiveFaces, Utf8, FontPixelSize, ClampedWrap);

	const ImU32 Tint = ImGui::ColorConvertFloat4ToU32(ImVec4(Color.X, Color.Y, Color.Z, Color.W));
	const ImTextureID TextureId = static_cast<ImTextureID>(
		(static_cast<std::uint64_t>(MsdfTextureHandle.Generation) << 32)
		| static_cast<std::uint64_t>(MsdfTextureHandle.Index));
	ImDrawList* const List = ImGui::GetWindowDrawList();
	if (List == nullptr)
	{
		return;
	}

	const float AdvanceScale = FontPixelSize / static_cast<float>(Maho::KUIFontEmUnits);
	const float AtlasWidth   = static_cast<float>(Metrics.Width);
	const float AtlasHeight  = static_cast<float>(Metrics.Height);

	float RowY = Origin.y;
	for (const Maho::FUIBreakLine& Line : Breaks.Lines)
	{
		const std::string_view LineText = Utf8.substr(Line.ByteOffset, Line.ByteLength);
		float PenX = Origin.x;
		std::size_t Cursor = 0u;
		while (Cursor < LineText.size())
		{
			const Maho::FUIUtf8Codepoint Decoded = Maho::UIDecodeUtf8(LineText, Cursor);
			if (Decoded.ByteLength == 0u)
			{
				break;
			}

			// Glyphs are baked ON DEMAND into a bounded cache: a HUD that suddenly prints a new kanji
			// pays for that one glyph, not for a re-bake of the atlas.
			const Maho::FUIGlyphMetrics* Glyph = MsdfAtlas.EnsureGlyph(Decoded.Codepoint);
			Maho::FVec4 Uv;
			if (Glyph != nullptr && Glyph->GetUvRect(AtlasWidth, AtlasHeight, Uv))
			{
				// The quad is the whole EM CELL, not the ink box: an MSDF cell is transparent outside the
				// glyph, so overlapping em cells composite exactly like overlapping glyph boxes do.
				List->AddImage(TextureId, ImVec2(PenX, RowY),
					ImVec2(PenX + FontPixelSize, RowY + FontPixelSize), ImVec2(Uv.X, Uv.Y),
					ImVec2(Uv.Z, Uv.W), Tint);
			}
			PenX += static_cast<float>(Maho::UIGetGlyphAdvanceUnits(LiveFaces, Decoded.Codepoint))
				* AdvanceScale;
			Cursor += Decoded.ByteLength;
		}
		RowY += LineHeight;
	}
}

void FUIFeatureModule::DrawMsdfLabel(std::string_view Utf8, const Maho::FVec4& Color,
	bool bWrapToAvailable)
{
	if (!bMsdfActive || Utf8.empty())
	{
		return;
	}

	const float FontPixelSize = FrameEmSize;
	const float LineHeight    = Maho::UIGetDefaultLineHeight(FontPixelSize);
	const float Available     = bWrapToAvailable ? ImGui::GetContentRegionAvail().x : 0.0f;
	const float WrapWidth     = (Available > 1.0f) ? Available : 1.0e9f;

	const Maho::FUILineBreakResult Breaks =
		Maho::UIBreakTextLines(LiveFaces, Utf8, FontPixelSize, WrapWidth);
	float Widest = 0.0f;
	for (const Maho::FUIBreakLine& Line : Breaks.Lines)
	{
		Widest = (std::max)(Widest, Line.Width);
	}
	const float TotalHeight = (std::max)(LineHeight,
		LineHeight * static_cast<float>((std::max)(static_cast<std::size_t>(1), Breaks.Lines.size())));

	// The DUMMY is the layout footprint: a text node must advance the ImGui cursor exactly like the
	// classic `TextUnformatted` would, or every widget after it would slide under the drawn glyphs.
	const ImVec2 Origin = ImGui::GetCursorScreenPos();
	ImGui::Dummy(ImVec2((std::max)(Widest, 1.0f), TotalHeight));

	DrawMsdfText(Utf8, FontPixelSize, Color, Origin, WrapWidth, LineHeight);
}

void FUIFeatureModule::ConsumeNavigationInput(Maho::IUIService& UI)
{
	if (ViewScratch.empty())
	{
		return;
	}

	// One direction per frame: a chord (Up + Right) resolves in this fixed order, so the behaviour is
	// repeatable rather than dependent on how the platform ordered two key events.
	Maho::EUINavDirectionType Direction = Maho::EUINavDirectionType::Up;
	bool                      bRequested = false;
	if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp))
	{
		Direction  = Maho::EUINavDirectionType::Up;
		bRequested = true;
	}
	else if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown))
	{
		Direction  = Maho::EUINavDirectionType::Down;
		bRequested = true;
	}
	else if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft))
	{
		Direction  = Maho::EUINavDirectionType::Left;
		bRequested = true;
	}
	else if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight))
	{
		Direction  = Maho::EUINavDirectionType::Right;
		bRequested = true;
	}
	else if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)
		|| ImGui::IsKeyPressed(ImGuiKey_Space))
	{
		Direction  = Maho::EUINavDirectionType::Confirm;
		bRequested = true;
	}
	else if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
	{
		Direction  = Maho::EUINavDirectionType::Back;
		bRequested = true;
	}

	if (!bRequested)
	{
		return;
	}

	// The target view: the one that already owns the focus, else the first view of this scope. The
	// choice is remembered so a frame that carries no input cannot silently retarget the d-pad.
	std::string Target = NavViewId;
	bool        bKnown = false;
	for (const Maho::FUIViewSnapshot& View : ViewScratch)
	{
		if (!Target.empty() && View.Desc.Id == Target)
		{
			bKnown = true;
			if (!UI.GetFocusedNodeId(View.Desc.Id).empty())
			{
				break;
			}
		}
	}
	if (!bKnown || Target.empty())
	{
		Target = ViewScratch.front().Desc.Id;
	}
	NavViewId = Target;

	// The layout the router navigates on. On a static view this is a pure cache hit: `ComputeViewLayout`
	// returns `false` and does no work at all, which is what makes gamepad navigation free per frame.
	Maho::FUILayoutContext Context;
	Context.ViewportWidth  = ImGui::GetIO().DisplaySize.x;
	Context.ViewportHeight = ImGui::GetIO().DisplaySize.y;
	Context.FontPixelSize  = FrameEmSize;
	Context.LineHeight     = Maho::UIGetDefaultLineHeight(FrameEmSize);
	Context.FontFaces      = &LiveFaces;
	(void)UI.ComputeViewLayout(Target, Context);
	(void)UI.NavigateFocus(Target, Direction);
}

void FUIFeatureModule::TranslateViews(Maho::IUIService& UI, std::string_view Scope)
{
	ViewScratch.clear();
	UI.SnapshotViewsForScope(Scope, ViewScratch);

	// Gamepad / keyboard navigation runs BEFORE any view is translated, so the focus a frame RENDERS is
	// the focus that frame's input produced (not last frame's, which is what a post-render poll gives).
	ConsumeNavigationInput(UI);

	for (const Maho::FUIViewSnapshot& View : ViewScratch)
	{
		TranslateView(View, UI);
	}
}

void FUIFeatureModule::TranslateView(const Maho::FUIViewSnapshot& View, Maho::IUIService& UI)
{
	const Maho::FUIViewDesc& Desc = View.Desc;
	const std::string&       Id   = Desc.Id;

	std::string Title = Desc.Title.empty() ? (Id.empty() ? std::string("UI.View") : Id) : Desc.Title;
	if (Title.empty())
	{
		Title = "UI.View";
	}

	ImGuiWindowFlags Flags = ImGuiWindowFlags_NoSavedSettings;
	if (Desc.bOverlay)
	{
		// A HUD overlay: no chrome at all, and it must not steal the front from the game's own windows.
		Flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
			| ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse
			| ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;
	}
	if (Desc.bNoPadding)
	{
		Flags |= ImGuiWindowFlags_NoScrollbar;
	}

	ImGui::PushID(Id.c_str());

	ImGui::SetNextWindowPos(ImVec2(Desc.DefaultPosX, Desc.DefaultPosY), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(
		ImVec2((std::max)(1.0f, Desc.DefaultWidth), (std::max)(1.0f, Desc.DefaultHeight)),
		ImGuiCond_FirstUseEver);
	if (Desc.bOverlay)
	{
		ImGui::SetNextWindowBgAlpha(KOverlayBackgroundAlpha);
	}
	if (Desc.bNoPadding)
	{
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
	}

	// The close button is OFFERED, but the WINDOW is never hidden locally: the producer owns visibility
	// (`IUIService::SetViewVisible`), so clicking the X emits `WindowClosed` and nothing else. Hiding it
	// here would silently diverge from the declaration on the very next re-declared frame.
	bool       bOpen     = true;
	const bool bClosable = Desc.bClosable;
	if (!ImGui::Begin(Title.c_str(), bClosable ? &bOpen : nullptr, Flags))
	{
		ImGui::End();
		if (Desc.bNoPadding)
		{
			ImGui::PopStyleVar();
		}
		ImGui::PopID();
		return;
	}

	if (bClosable && !bOpen)
	{
		PushEvent(Id, Id, Maho::EUIEventType::WindowClosed);
	}

	TranslateNodes(Id, View.Children, UI, 0);

	ImGui::End();
	if (Desc.bNoPadding)
	{
		ImGui::PopStyleVar();
	}
	ImGui::PopID();
}

void FUIFeatureModule::TranslateNodes(std::string_view ViewId, const std::vector<Maho::FUINode>& Nodes,
	Maho::IUIService& UI, int Depth)
{
	if (Depth > KMaxUINodeDepth)
	{
		return;
	}
	for (const Maho::FUINode& Node : Nodes)
	{
		TranslateNode(ViewId, Node, UI, Depth);
	}
}

void FUIFeatureModule::TranslateNode(std::string_view ViewId, const Maho::FUINode& Node,
	Maho::IUIService& UI, int Depth)
{
	if (!Node.Id.empty())
	{
		ImGui::PushID(Node.Id.c_str());
	}

	switch (Node.Type)
	{
	case Maho::EUIWidgetType::Text:
	{
		if (bMsdfActive)
		{
			// Wave 2C.1: the glyphs are drawn by OUR pipeline, so the classic atlas is bypassed for this
			// node. The tint (or the theme's text colour) is the same colour the coverage path uses.
			Maho::FVec4 Color{ 1.0f, 1.0f, 1.0f, 1.0f };
			if (Node.bHasColorTint)
			{
				Color = Node.Vec4Value;
			}
			else
			{
				const ImVec4 Style = ImGui::GetStyleColorVec4(ImGuiCol_Text);
				Color = Maho::FVec4{ Style.x, Style.y, Style.z, Style.w };
			}
			DrawMsdfLabel(Node.Label, Color, true);
			break;
		}
		if (Node.bHasColorTint)
		{
			ImGui::PushStyleColor(ImGuiCol_Text,
				ImVec4(Node.Vec4Value.X, Node.Vec4Value.Y, Node.Vec4Value.Z, Node.Vec4Value.W));
		}
		ImGui::TextUnformatted(Node.Label.c_str());
		if (Node.bHasColorTint)
		{
			ImGui::PopStyleColor();
		}
		break;
	}
	case Maho::EUIWidgetType::Button:
	{
		if (bMsdfActive)
		{
			// The BUTTON stays ImGui's (its hover / active / press state machine is what a click needs),
			// and only the label is ours: an empty label keeps the widget's own layout intact.
			Maho::FVec4 TextColor{ 1.0f, 1.0f, 1.0f, 1.0f };
			if (Node.bHasColorTint)
			{
				TextColor = Node.Vec4Value;
			}
			else
			{
				const ImVec4 Style = ImGui::GetStyleColorVec4(ImGuiCol_Text);
				TextColor = Maho::FVec4{ Style.x, Style.y, Style.z, Style.w };
			}

			const float LabelWidth = Maho::UIMeasureTextWidth(LiveFaces, Node.Label, FrameEmSize);
			const float FramePadX  = ImGui::GetStyle().FramePadding.x;
			const ImVec2 Size((LabelWidth > 0.0f) ? (LabelWidth + (FramePadX * 4.0f)) : 0.0f,
				ImGui::GetFrameHeight());
			if (ImGui::Button("##MsdfLabel", Size))
			{
				PushEvent(ViewId, Node.Id, Maho::EUIEventType::Clicked);
			}
			if (LabelWidth > 0.0f)
			{
				const ImVec2 Min        = ImGui::GetItemRectMin();
				const ImVec2 Rect       = ImGui::GetItemRectSize();
				const float  LineHeight = Maho::UIGetDefaultLineHeight(FrameEmSize);
				DrawMsdfText(Node.Label, FrameEmSize, TextColor,
					ImVec2(Min.x + ((Rect.x - LabelWidth) * 0.5f),
						Min.y + ((Rect.y - LineHeight) * 0.5f)),
					1.0e9f, LineHeight);
			}
			break;
		}
		if (ImGui::Button(Node.Label.c_str()))
		{
			PushEvent(ViewId, Node.Id, Maho::EUIEventType::Clicked);
		}
		break;
	}
	case Maho::EUIWidgetType::Checkbox:
	{
		bool bValue = Node.BoolValue;
		if (ImGui::Checkbox(Node.Label.c_str(), &bValue))
		{
			Maho::FUIEvent Event;
			Event.Type      = Maho::EUIEventType::BoolChanged;
			Event.ViewId    = std::string(ViewId);
			Event.NodeId    = Node.Id;
			Event.BoolValue = bValue;
			if (Maho::IUIService* Service = Maho::GetUIService())
			{
				Service->PushEvent(std::move(Event));
			}
		}
		break;
	}
	case Maho::EUIWidgetType::SliderFloat:
	{
		float Value = Node.FloatValue;
		if (ImGui::SliderFloat(Node.Label.c_str(), &Value, Node.MinValue, Node.MaxValue))
		{
			Maho::FUIEvent Event;
			Event.Type       = Maho::EUIEventType::FloatChanged;
			Event.ViewId     = std::string(ViewId);
			Event.NodeId     = Node.Id;
			Event.FloatValue = Value;
			if (Maho::IUIService* Service = Maho::GetUIService())
			{
				Service->PushEvent(std::move(Event));
			}
		}
		break;
	}
	case Maho::EUIWidgetType::DragFloat:
	{
		float Value = Node.FloatValue;
		if (ImGui::DragFloat(Node.Label.c_str(), &Value, Node.Speed, Node.MinValue, Node.MaxValue))
		{
			Maho::FUIEvent Event;
			Event.Type       = Maho::EUIEventType::FloatChanged;
			Event.ViewId     = std::string(ViewId);
			Event.NodeId     = Node.Id;
			Event.FloatValue = Value;
			if (Maho::IUIService* Service = Maho::GetUIService())
			{
				Service->PushEvent(std::move(Event));
			}
		}
		break;
	}
	case Maho::EUIWidgetType::DragFloat3:
	{
		float Values[3] = { Node.Vec3Value.X, Node.Vec3Value.Y, Node.Vec3Value.Z };
		if (ImGui::DragFloat3(Node.Label.c_str(), Values, Node.Speed))
		{
			Maho::FUIEvent Event;
			Event.Type      = Maho::EUIEventType::Vec3Changed;
			Event.ViewId    = std::string(ViewId);
			Event.NodeId    = Node.Id;
			Event.Vec3Value = Maho::FVec3{ Values[0], Values[1], Values[2] };
			if (Maho::IUIService* Service = Maho::GetUIService())
			{
				Service->PushEvent(std::move(Event));
			}
		}
		break;
	}
	case Maho::EUIWidgetType::ColorEdit4:
	{
		float Values[4] = { Node.Vec4Value.X, Node.Vec4Value.Y, Node.Vec4Value.Z, Node.Vec4Value.W };
		if (ImGui::ColorEdit4(Node.Label.c_str(), Values))
		{
			Maho::FUIEvent Event;
			Event.Type      = Maho::EUIEventType::ColorChanged;
			Event.ViewId    = std::string(ViewId);
			Event.NodeId    = Node.Id;
			Event.Vec4Value = Maho::FVec4{ Values[0], Values[1], Values[2], Values[3] };
			if (Maho::IUIService* Service = Maho::GetUIService())
			{
				Service->PushEvent(std::move(Event));
			}
		}
		break;
	}
	case Maho::EUIWidgetType::Image:
	{
		if (!Node.Texture.IsValid())
		{
			ImGui::TextDisabled("[image: invalid texture handle]");
			break;
		}

		ImVec2 Size = ImVec2(Node.Width, Node.Height);
		if (Node.bFillAvailable)
		{
			// The available region is a LAYOUT quantity: it is what the panel's render target must become.
			Size = ImGui::GetContentRegionAvail();
		}

		if (Size.x > 0.0f && Size.y > 0.0f)
		{
			const auto Encoded = (static_cast<std::uint64_t>(Node.Texture.Generation) << 32)
				| static_cast<std::uint64_t>(Node.Texture.Index);
			ImGui::Image(static_cast<ImTextureID>(Encoded), Size);

			if (Node.bFillAvailable)
			{
				// The MEASURED rectangle (post-layout, screen space) plus the item's hover state: that is
				// the whole contract a screen-space overlay needs to line up with the image.
				PublishViewportRect(ViewId, Node.Id, ImGui::GetItemRectMin(), ImGui::GetItemRectSize(),
					ImGui::IsItemHovered());
			}
		}
		break;
	}
	case Maho::EUIWidgetType::InputText:
	{
		FTextEditState& State = TextEdits[MakeNodeKey(ViewId, Node.Id)];
		if (!State.bActive && State.Buffer != Node.TextValue)
		{
			// Sync from the declaration ONLY while unfocused: a producer's next frame must never eat the
			// characters a user is currently typing.
			State.Buffer = Node.TextValue;
		}
		if (State.Buffer.size() >= KMaxInputTextCharacters)
		{
			State.Buffer.resize(KMaxInputTextCharacters - 1);
		}

		char Buffer[KMaxInputTextCharacters + 1] = {};
		std::memcpy(Buffer, State.Buffer.data(), State.Buffer.size());
		Buffer[State.Buffer.size()] = '\0';

		ImGui::SetNextItemWidth(-1.0f);
		const bool bSubmitted = ImGui::InputText(Node.Label.c_str(), Buffer, sizeof(Buffer),
			ImGuiInputTextFlags_EnterReturnsTrue);
		State.bActive = ImGui::IsItemActive();
		State.Buffer.assign(Buffer);

		if (bSubmitted)
		{
			Maho::FUIEvent Event;
			Event.Type        = Maho::EUIEventType::TextSubmitted;
			Event.ViewId      = std::string(ViewId);
			Event.NodeId      = Node.Id;
			Event.StringValue = State.Buffer;
			if (Maho::IUIService* Service = Maho::GetUIService())
			{
				Service->PushEvent(std::move(Event));
			}
		}
		break;
	}
	case Maho::EUIWidgetType::Selectable:
	{
		if (ImGui::Selectable(Node.Label.c_str(), Node.bSelected))
		{
			PushEvent(ViewId, Node.Id, Maho::EUIEventType::Selected);
		}
		break;
	}
	case Maho::EUIWidgetType::Separator:
		ImGui::Separator();
		break;
	case Maho::EUIWidgetType::SameLine:
		ImGui::SameLine();
		break;
	case Maho::EUIWidgetType::Spacing:
		ImGui::Spacing();
		break;
	case Maho::EUIWidgetType::ProgressBar:
	{
		const char* const Overlay = Node.Label.empty() ? nullptr : Node.Label.c_str();
		ImGui::ProgressBar(Node.FloatValue, ImVec2(-1.0f, 0.0f), Overlay);
		break;
	}
	case Maho::EUIWidgetType::TreeNode:
	{
		const ImGuiTreeNodeFlags Flags =
			Node.bDefaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None;
		if (ImGui::TreeNodeEx(Node.Label.c_str(), Flags))
		{
			TranslateNodes(ViewId, Node.Children, UI, Depth + 1);
			ImGui::TreePop();
		}
		break;
	}
	case Maho::EUIWidgetType::CollapsingHeader:
	{
		const ImGuiTreeNodeFlags Flags =
			Node.bDefaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None;
		if (ImGui::CollapsingHeader(Node.Label.c_str(), Flags))
		{
			TranslateNodes(ViewId, Node.Children, UI, Depth + 1);
		}
		break;
	}
	default:
		break;
	}

	if (!Node.Id.empty())
	{
		ImGui::PopID();
	}
}

void FUIFeatureModule::PublishViewportRect(std::string_view ViewId, std::string_view NodeId,
	const ImVec2& Min, const ImVec2& Size, bool bHovered)
{
	if (!(Size.x > 0.0f && Size.y > 0.0f))
	{
		return;
	}

	// Emit the layout event only when the rectangle or the hover state really changed: a producer gets
	// one event per change (not a per-frame storm), and the hover flag rides the same event so a panel
	// never has to poll the GUI context.
	FImageRectState& State = ImageRects[MakeNodeKey(ViewId, NodeId)];
	if (State.PosX == Min.x && State.PosY == Min.y && State.Width == Size.x
		&& State.Height == Size.y && State.bHovered == bHovered)
	{
		return;
	}
	State.PosX     = Min.x;
	State.PosY     = Min.y;
	State.Width    = Size.x;
	State.Height   = Size.y;
	State.bHovered = bHovered;

	Maho::FUIEvent Event;
	Event.Type     = Maho::EUIEventType::ViewportResized;
	Event.ViewId   = std::string(ViewId);
	Event.NodeId   = std::string(NodeId);
	Event.Width    = Size.x;
	Event.Height   = Size.y;
	Event.PosX     = Min.x;
	Event.PosY     = Min.y;
	Event.bHovered = bHovered;
	if (Maho::IUIService* Service = Maho::GetUIService())
	{
		Service->PushEvent(std::move(Event));
	}
}

void FUIFeatureModule::PushEvent(std::string_view ViewId, std::string_view NodeId,
	Maho::EUIEventType Type) const
{
	Maho::IUIService* Service = Maho::GetUIService();
	if (Service == nullptr)
	{
		return;
	}

	Maho::FUIEvent Event;
	Event.Type   = Type;
	Event.ViewId = std::string(ViewId);
	Event.NodeId = std::string(NodeId);
	Service->PushEvent(std::move(Event));
}

void FUIFeatureModule::FlattenDrawData(const ImDrawData& Data, Maho::FRHIExtent2D Extent,
	Maho::FRHITextureHandle MsdfTexture, Maho::UIFeatureDetail::FUIDrawPacket& Packet)
{
	if (Data.CmdListsCount == 0 || Data.TotalVtxCount == 0)
	{
		return;
	}

	// The canonical projection from imgui_impl_vulkan (16 bytes of push constants, no matrix in the VB):
	// pixel space -> clip space, with `DisplayPos` subtracted by the translate term.
	Packet.DisplaySize = Extent;
	Packet.ScaleX      = 2.0f / Data.DisplaySize.x;
	Packet.ScaleY      = 2.0f / Data.DisplaySize.y;
	Packet.TranslateX  = -1.0f - Data.DisplayPos.x * Packet.ScaleX;
	Packet.TranslateY  = -1.0f - Data.DisplayPos.y * Packet.ScaleY;

	Packet.Vertices.reserve(static_cast<std::size_t>(Data.TotalVtxCount));
	Packet.Indices.reserve(static_cast<std::size_t>(Data.TotalIdxCount));

	for (int ListIndex = 0; ListIndex < Data.CmdListsCount; ++ListIndex)
	{
		const ImDrawList* List = Data.CmdLists[ListIndex];
		if (List == nullptr)
		{
			continue;
		}

		const auto VertexBase = static_cast<std::uint32_t>(Packet.Vertices.size());
		const auto IndexBase  = static_cast<std::uint32_t>(Packet.Indices.size());

		for (int Vertex = 0; Vertex < List->VtxBuffer.Size; ++Vertex)
		{
			const ImDrawVert& Source = List->VtxBuffer.Data[Vertex];
			Maho::UIFeatureDetail::FUIDrawVertex Target;
			Target.X     = Source.pos.x;
			Target.Y     = Source.pos.y;
			Target.U     = Source.uv.x;
			Target.V     = Source.uv.y;
			Target.Color = Source.col;
			Packet.Vertices.push_back(Target);
		}
		for (int Index = 0; Index < List->IdxBuffer.Size; ++Index)
		{
			Packet.Indices.push_back(static_cast<std::uint32_t>(List->IdxBuffer.Data[Index]));
		}

		for (int CommandIndex = 0; CommandIndex < List->CmdBuffer.Size; ++CommandIndex)
		{
			const ImDrawCmd& Command = List->CmdBuffer.Data[CommandIndex];
			if (Command.UserCallback != nullptr)
			{
				continue; // a user callback has no meaning outside ImGui; skip rather than emplace garbage
			}

			// Clip rect -> viewport-local pixels, then to the framebuffer (scale is 1.0 here), then
			// clamped to the target. A clipped-out window degenerates to a zero scissor, which the
			// replay skips instead of provoking an invalid negative `VkRect2D`.
			const float MinX = (std::max)(0.0f, Command.ClipRect.x - Data.DisplayPos.x);
			const float MinY = (std::max)(0.0f, Command.ClipRect.y - Data.DisplayPos.y);
			const float MaxX = (std::min)(static_cast<float>(Extent.Width),
				Command.ClipRect.z - Data.DisplayPos.x);
			const float MaxY = (std::min)(static_cast<float>(Extent.Height),
				Command.ClipRect.w - Data.DisplayPos.y);

			Maho::UIFeatureDetail::FUIDrawCommand Target;
			Target.IndexCount   = Command.ElemCount;
			Target.IndexOffset  = IndexBase + Command.IdxOffset;
			Target.VertexOffset = VertexBase + Command.VtxOffset;
			Target.Texture      = Maho::UIFeatureDetail::FUIRenderer::DecodeTextureId(
				static_cast<std::uint64_t>(Command.TextureId));
			// Wave 2C.1: a draw command whose texture IS the MSDF atlas must be replayed by the pipeline
			// that takes `median(r, g, b)`, not by the coverage one. The decision is made HERE, on the
			// submit thread, so the replay never has to know what an MSDF atlas is.
			Target.bMsdfGlyphs = MsdfTexture.IsValid() && Target.Texture == MsdfTexture;

			if (MaxX > MinX && MaxY > MinY)
			{
				Target.ScissorX      = static_cast<std::int32_t>(MinX);
				Target.ScissorY      = static_cast<std::int32_t>(MinY);
				Target.ScissorWidth  = static_cast<std::uint32_t>(MaxX - MinX);
				Target.ScissorHeight = static_cast<std::uint32_t>(MaxY - MinY);
			}
			Packet.Commands.push_back(Target);
		}
	}
}

void FUIFeatureModule::DrawSceneBackground(Maho::FRHITextureHandle Scene3DTexture)
{
	if (!Scene3DTexture.IsValid())
	{
		return; // no 3D image this frame: the composite target keeps its clear colour
	}

	// A FULLSCREEN window (not a global background-list `AddImage`): a window carries its own clip rect
	// and coordinate space, so another window being dragged can never stretch or offset the scene.
	// Begin'd FIRST, which is what puts every game widget ON TOP of it.
	ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
	ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize, ImGuiCond_Always);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
	const ImGuiWindowFlags BackgroundFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
		| ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
		| ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs
		| ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoDocking
		| ImGuiWindowFlags_NoBackground;
	if (ImGui::Begin("##SceneBackground", nullptr, BackgroundFlags))
	{
		const ImVec2 P0 = ImGui::GetWindowPos();
		const ImVec2 P1 = ImVec2(P0.x + ImGui::GetWindowWidth(), P0.y + ImGui::GetWindowHeight());
		// The SAME encoding the translator publishes for every Image node: a 64-bit value handle, so no
		// pointer crosses the module boundary and `FUIRenderer::DecodeTextureId` reads it back.
		const auto Encoded = (static_cast<std::uint64_t>(Scene3DTexture.Generation) << 32)
			| static_cast<std::uint64_t>(Scene3DTexture.Index);
		ImGui::GetWindowDrawList()->AddImage(static_cast<ImTextureID>(Encoded), P0, P1,
			ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32(255, 255, 255, 255));
	}
	ImGui::End();
	ImGui::PopStyleVar(3);
}

Maho::UIFeatureDetail::FUIDrawPacket FUIFeatureModule::BuildFrame(Maho::FRHIExtent2D Extent,
	Maho::FRHITextureHandle Scene3DTexture)
{
	Maho::UIFeatureDetail::FUIDrawPacket Packet;

	if (GameContext == nullptr)
	{
		return Packet;
	}

	ImGui::SetCurrentContext(GameContext);
	ImGuiIO& IO = ImGui::GetIO();

	TrimNodeCaches();

	IO.DisplaySize             = ImVec2(static_cast<float>(Extent.Width), static_cast<float>(Extent.Height));
	IO.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
	IO.DeltaTime               = FrameDeltaTime;

	// The renderer owns the raw input stream: this is the only context of the process.
	ConsumePlatformInput(IO, GameInputCursor);

	// A palette requested since the last frame (`IUIFeatureService::SetTheme`, callable from any thread)
	// is applied HERE: the context, its style and its font atlas are touched on this thread only, and
	// before `NewFrame` so the whole frame is built from one style.
	if (const std::optional<Maho::EUIThemeType> Theme = ApplyPendingTheme())
	{
		MAHO_LOG_INFO("UIFeature", "UI theme applied: {}",
			Maho::UIFeatureDetail::GetUIThemeName(*Theme));
	}

	// Typography: an MSDF rebuild allocates and uploads, so it happens HERE, on the context's thread,
	// before the frame is built -- the same discipline the palette follows.
	ApplyPendingFontSettings();
	FrameEmSize = ResolveFrameEmSize();

	ImGui::NewFrame();

	// The COMPOSITE BASE, first thing after `NewFrame` and before ANY widget is declared: the pure 3D
	// image is drawn as a fixed fullscreen background, and everything the game UI declares lands on top
	// of it. This is the whole "3D RT -> Game UI RT" step of the pipeline — the 3D scene is never drawn
	// again here, it is SAMPLED.
	DrawSceneBackground(Scene3DTexture);

	if (Maho::IUIService* const UIService = Maho::GetUIService())
	{
		// The caller's `SetRenderScope` is honoured verbatim (`"Game"` by default), so an application
		// that names its own scope translates exactly as it declared.
		TranslateViews(*UIService, GetRenderScope());
	}

	ImGui::Render();

	if (ImDrawData* DrawData = ImGui::GetDrawData())
	{
		FlattenDrawData(*DrawData, Extent, MsdfTextureHandle, Packet);
	}
	// The MSDF fragment stage converts its encoded band into OUTPUT pixels with this range: it is a
	// per-frame constant because it depends on the em size the frame drew at, not on any single glyph.
	if (bMsdfActive)
	{
		Packet.MsdfScreenPxRange = MsdfAtlas.GetScreenPxRange(FrameEmSize);
	}
	return Packet;
}

void FUIFeatureModule::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	if (!Renderer.IsReady() || Render == nullptr)
	{
		return;
	}

	const Maho::FRHIExtent2D Extent = RDG.GetSwapchainExtent();
	if (Extent.Width == 0 || Extent.Height == 0)
	{
		return;
	}

	// The 2-RT topology is a PROJECT-side decision (`RenderKit` owns the names), never an engine preset:
	// the engine renderer only correlates a name with this ring slot's texture.
	Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	if (Kit == nullptr)
	{
		static bool bLoggedMissingKit = false;
		if (!bLoggedMissingKit)
		{
			bLoggedMissingKit = true;
			MAHO_LOG_ERROR("UIFeature", "RenderKit is absent: the UI composite stage is skipped");
		}
		return;
	}

	//   Scene3DColor       = the PURE 3D image (written by the 3D passes).
	//   GameCompositeColor = the composite target this pass WRITES while it samples the 3D image.
	//
	// One read, one write, two different resources: that is the whole reason no Vulkan read/write
	// feedback loop can exist in this pipeline.
	const Maho::FRDGTextureHandle Scene3DColorHandle   = RDG.ImportRenderTarget(Maho::KRTScene3DColor);
	const Maho::FRDGTextureHandle GameCompositeHandle = RDG.ImportRenderTarget(Maho::KRTGameComposite);
	if (!GameCompositeHandle.IsValid() || !Scene3DColorHandle.IsValid())
	{
		// Without its own composite target there is nothing legal for the game UI to render into. The RDG
		// already defaults the present source to the PURE 3D image, so the window still shows the scene
		// instead of going black; only the UI layer is missing.
		static bool bLoggedMissingComposite = false;
		if (!bLoggedMissingComposite)
		{
			bLoggedMissingComposite = true;
			MAHO_LOG_ERROR("UIFeature",
				"the RenderKit named targets could not be imported: the UI composite pass is skipped");
		}
		return;
	}

	// ONE delta time for the whole frame.
	FrameDeltaTime = ComputeDeltaTime();

	// The dynamic buffer ring is sized HERE, on the submit thread: a worker never allocates a GPU buffer.
	const std::size_t SlotCount = Renderer.GetSlotCount();
	if (SlotCount == 0)
	{
		return;
	}
	// The RDG clamps the ring to `min(FramesInFlight, 16)` -- the same formula this renderer used -- so
	// this setup-time index and `FRDGPassContext::Slot` are the same slot by construction.
	const std::size_t Slot = static_cast<std::size_t>(Adv.Slot % SlotCount);

	// The RHI mirror of `Scene3DColor`: the ImGui background quad has to embed a texture ID while the
	// frame is BUILT (setup phase), long before any execute body could resolve the RDG handle.
	const Maho::FRHITextureHandle Scene3DTexture = Kit->GetScene3DColorTexture(Slot);

	// One-shot diagnostic (per module instance) for the two separate images.
	{
		static bool bLoggedPipeline = false;
		if (!bLoggedPipeline)
		{
			bLoggedPipeline = true;
			MAHO_LOG_INFO("UIFeature", "2-RT pipeline: scene3D={}/{} composite={}/{}", Scene3DColorHandle.Index,
				Scene3DColorHandle.Generation, GameCompositeHandle.Index,
				GameCompositeHandle.Generation);
		}
	}

	Maho::UIFeatureDetail::FUIDrawPacket Packet = BuildFrame(Extent, Scene3DTexture);

	if (!Renderer.EnsureSlotCapacity(Slot,
			static_cast<std::uint64_t>(Packet.Vertices.size())
				* static_cast<std::uint64_t>(sizeof(Maho::UIFeatureDetail::FUIDrawVertex)),
			static_cast<std::uint64_t>(Packet.Indices.size())
				* static_cast<std::uint64_t>(sizeof(std::uint32_t))))
	{
		MAHO_LOG_ERROR("UIFeature", "the dynamic UI ring could not be resized (slot={})", Slot);
		return;
	}

	// A Shipping build compiles the logging macro out entirely, so the packet is only read by the trace.
	if (!bLoggedPacket && !Packet.IsEmpty())
	{
		bLoggedPacket = true;
		MAHO_LOG_INFO("UIFeature",
			"first UI frame flattened ({}x{}): {} vertices / {} indices / {} draw commands", Extent.Width,
			Extent.Height, Packet.Vertices.size(), Packet.Indices.size(), Packet.Commands.size());
	}

	(void)RDG.AddPass("UIFeature.DrawUI",
		[this, Scene3DColorHandle, GameCompositeHandle, Extent,
			Packet = std::move(Packet)](Maho::IRDGPassBuilder& Pass) mutable -> Maho::FRDGExecuteFn
		{
			// Reading the 3D image is what orders this pass AFTER every pass that drew it (the host
			// ledger serialises reader-against-writer); writing the composite target is what makes the
			// two layers provably distinct resources.
			Pass.ReadTexture(Scene3DColorHandle, Maho::ERHITextureState::ShaderRead);
			Pass.WriteTexture(GameCompositeHandle, Maho::ERHITextureState::ColorAttachment);

			return [this, GameCompositeHandle, Extent,
			   Packet = std::move(Packet)](const Maho::FRDGPassContext& Context)
			{
				Maho::IRHI* const Rhi = Maho::GetRHI();
				if (Rhi == nullptr)
				{
					return;
				}
				const Maho::FRHITextureHandle Target = Context.GetRHITexture(GameCompositeHandle);
				if (!Target.IsValid())
				{
					return;
				}
				Renderer.Draw(*Rhi, Context.CommandList, Packet, Target, Extent, Context.Slot,
					Maho::ERHILoadOp::Clear, KGameCompositeClearColor);
			};
		});

	// The game picture IS the composite: the present pass blits it instead of the raw 3D image.
	RDG.SetPresentSource(GameCompositeHandle);
}

// ── IUIFeatureService ────────────────────────────────────────────────────────────────────

void FUIFeatureModule::SetRenderScope(std::string_view Scope)
{
	const std::lock_guard Lock(ControlMutex);
	RenderScope.assign(Scope);
}

std::string FUIFeatureModule::GetRenderScope() const
{
	const std::lock_guard Lock(ControlMutex);
	return RenderScope;
}

void FUIFeatureModule::SetTheme(Maho::EUIThemeType Type)
{
	const std::lock_guard Lock(ControlMutex);
	RequestedTheme = Type;
	bThemePending  = true;
}

Maho::EUIThemeType FUIFeatureModule::GetTheme() const noexcept
{
	const std::lock_guard Lock(ControlMutex);
	return RequestedTheme;
}

bool FUIFeatureModule::WantCaptureMouse() const noexcept
{
	if (GameContext == nullptr)
	{
		return false;
	}
	// The owning thread calls this from the frame loop; a read of the context's own IO flag is the
	// cheapest correct answer, and it never mutates the context.
	ImGuiContext* const Previous = ImGui::GetCurrentContext();
	ImGui::SetCurrentContext(GameContext);
	const bool bWanted = ImGui::GetIO().WantCaptureMouse;
	ImGui::SetCurrentContext(Previous);
	return bWanted;
}

bool FUIFeatureModule::WantCaptureKeyboard() const noexcept
{
	if (GameContext == nullptr)
	{
		return false;
	}
	ImGuiContext* const Previous = ImGui::GetCurrentContext();
	ImGui::SetCurrentContext(GameContext);
	const bool bWanted = ImGui::GetIO().WantCaptureKeyboard;
	ImGui::SetCurrentContext(Previous);
	return bWanted;
}

// ── Wave 2C.1: MSDF font control ─────────────────────────────────────────────────────────

void FUIFeatureModule::SetFontRasterType(Maho::EUIFontRasterType Type)
{
	const std::lock_guard Lock(ControlMutex);
	RequestedFontRasterType = Type;
	bFontSettingsPending    = true;
}

Maho::EUIFontRasterType FUIFeatureModule::GetFontRasterType() const noexcept
{
	const std::lock_guard Lock(ControlMutex);
	return RequestedFontRasterType;
}

bool FUIFeatureModule::SetFontFallbackFaces(const std::vector<Maho::FUIFontFaceDesc>& Faces)
{
	if (Faces.empty())
	{
		return false; // an empty chain would make every measurement zero
	}
	const std::lock_guard Lock(ControlMutex);
	RequestedFontFaces   = Faces;
	bFontSettingsPending = true;
	return true;
}

std::vector<Maho::FUIFontFaceDesc> FUIFeatureModule::GetFontFallbackFaces() const
{
	const std::lock_guard Lock(ControlMutex);
	return RequestedFontFaces.empty() ? Maho::UIMakeDefaultFontFallbackChain() : RequestedFontFaces;
}

bool FUIFeatureModule::GetFontAtlasMetrics(Maho::FUIFontAtlasMetrics& OutMetrics) const
{
	if (MsdfAtlas.IsBuilt())
	{
		OutMetrics = MsdfAtlas.GetMetrics();
		return true;
	}

	OutMetrics = Maho::FUIFontAtlasMetrics{};
	const std::uint32_t Width  = Renderer.GetCoverageAtlasWidth();
	const std::uint32_t Height = Renderer.GetCoverageAtlasHeight();
	if (Width == 0u || Height == 0u)
	{
		return false;
	}
	// The classic coverage atlas: real, uploaded, but not a distance field (`bBuilt` stays false because
	// this struct describes an MSDF atlas; the size is what a caller needs to size a texture slot).
	OutMetrics.Width  = Width;
	OutMetrics.Height = Height;
	return true;
}

float FUIFeatureModule::MeasureTextWidth(std::string_view Utf8, float FontPixelSize) const
{
	const std::lock_guard Lock(ControlMutex);
	if (RequestedFontFaces.empty())
	{
		const std::vector<Maho::FUIFontFaceDesc> Fallback = Maho::UIMakeDefaultFontFallbackChain();
		return Maho::UIMeasureTextWidth(Fallback, Utf8, FontPixelSize);
	}
	return Maho::UIMeasureTextWidth(RequestedFontFaces, Utf8, FontPixelSize);
}

} // namespace

static constexpr const char* KUIFeatureDependencies[] = { "Render", "RenderKit", "UI", "Platform", "RHI",
	"Log", nullptr };

MAHO_IMPLEMENT_MODULE(FUIFeatureModule, "UIFeature", KUIFeatureDependencies)