/// @file
/// @brief Declarative component-tree UI contract: `FUINode` / `FUIBuilder` / `FUIEvent` /
///        `IUIService` / `IUIFeatureService`.
/// @note This header is deliberately ZERO third-party: no `<imgui.h>`, no ImGui type, no `Delegate`
///       and no owning GPU pointer ever appears here. A UI is DECLARED as a value tree and never
///       drawn by the declaring layer; the single translation boundary lives in `UIFeature.dll`,
///       which is the only module that knows what ImGui is. `UI.dll` itself is a pure, window-less,
///       GPU-less registry, so it installs in a CLI / server / headless process.
/// @note The tree is a value (`std::vector<FUINode>`), so a producer on one thread can publish a whole
///       tree and a consumer on another can read a snapshot without sharing a single mutable object.
/// @note The contract describes a SINGLE-CONTEXT GAME UI: one GUI context, one render scope, one
///       `Scene3DColor -> GameCompositeColor` composite. There is no docking, no menu bar and no
///       editor host anywhere in this header -- an agent host draws a HUD, and that is the whole job.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Which thread is allowed to mutate a view's tree.
enum class EUIOwnership : std::uint8_t
{
	/// @brief One thread touches the view (default): no cross-thread contract to honour.
	SameThread = 0,

	/// @brief Mutated only inside the producer's `Edit()` (exclusive write) while the translator takes a
	///        shared read (`std::shared_mutex`); interaction events are queued and replayed by the owner.
	CrossThread = 1,
};

/// @brief The widget case of one tree node (`Type`: it names WHICH type of widget, never a resemblance).
enum class EUIWidgetType : std::uint8_t
{
	Text = 0,
	Button,
	Checkbox,
	SliderFloat,
	DragFloat,
	DragFloat3,
	ColorEdit4,
	Image,
	InputText,
	Selectable,
	Separator,
	SameLine,
	TreeNode,
	CollapsingHeader,
	ProgressBar,
	Spacing,
};

/// @brief Which built-in palette the renderer-side translator applies to its own style.
///
/// Named `Type` (the naming rule for "which type an identity belongs to"): it selects WHICH type of
/// theme. A palette this header cannot express (a third-party skin, a per-project style) is a new value
/// here, never a "custom" escape hatch that leaks a GUI type across the boundary.
enum class EUIThemeType : std::uint8_t
{
	/// @brief The library's stock dark style (its own `StyleColorsDark` baseline): the neutral default a
	///        game path keeps for its whole life.
	Default = 0,

	/// @brief The tuned night chrome of the legacy Maho editor (dark panels, 5 px padding, 0 px window
	///        rounding, 15 px scrollbar). Available to a game HUD that wants that exact look.
	MahoEditorDark = 1,
};

/// @brief The interaction case carried by `FUIEvent`.
enum class EUIEventType : std::uint8_t
{
	None = 0,
	Clicked,
	BoolChanged,
	FloatChanged,
	Vec3Changed,
	ColorChanged,
	TextSubmitted,
	Selected,
	/// @brief A `bFillAvailable` Image changed its available size; carries `Width` / `Height`.
	ViewportResized,
	WindowClosed,
};

/// @brief One interaction, queued by the translator and replayed on the view owner's thread.
struct FUIEvent
{
	EUIEventType Type      = EUIEventType::None;
	std::string  ViewId;
	std::string  NodeId;
	bool         BoolValue   = false;
	float        FloatValue  = 0.0f;
	FVec3        Vec3Value{};
	FVec4        Vec4Value{};
	std::string  StringValue;
	/// @brief Measured extent of the widget (`ViewportResized` carries the available region).
	float        Width  = 0.0f;
	float        Height = 0.0f;
	/// @brief Screen-space top-left of the widget, in the game display's coordinate space.
	///
	/// `ViewportResized` carries it so a panel can report the exact rectangle the image occupies -- a
	/// screen-space overlay that has to line up with a `bFillAvailable` Image needs the origin, not only
	/// the size.
	float        PosX  = 0.0f;
	float        PosY  = 0.0f;
	/// @brief `true` = the cursor is over the widget this frame (hover is part of the rectangle).
	bool         bHovered = false;
};

/// @brief One declared widget. Value type: copying a node copies its whole subtree.
struct FUINode
{
	EUIWidgetType     Type = EUIWidgetType::Text;
	std::string       Id;
	std::string       Label;
	std::string       TextValue;
	bool              BoolValue      = false;
	bool              bSelected      = false;
	bool              bDefaultOpen   = false;
	/// @brief `true` = the Image fills the panel's available content region and emits
	///        `EUIEventType::ViewportResized` whenever that region changes.
	bool              bFillAvailable = false;
	bool              bHasColorTint  = false;
	float             FloatValue     = 0.0f;
	float             MinValue       = 0.0f;
	float             MaxValue       = 1.0f;
	float             Speed          = 0.1f;
	FVec3             Vec3Value{};
	FVec4             Vec4Value{ 1.0f, 1.0f, 1.0f, 1.0f };
	FRHITextureHandle Texture{};
	float             Width  = 0.0f;
	float             Height = 0.0f;
	std::vector<FUINode> Children;
};

/// @brief Registration descriptor of one view (its own tree lives in `IUIService`).
struct FUIViewDesc
{
	std::string  Id;
	std::string  Title;
	/// @brief Render scope this view belongs to (`"Game"` by default); `""` = visible to every scope.
	std::string  RenderScope   = "Default";
	EUIOwnership Ownership     = EUIOwnership::SameThread;
	bool         bVisible      = true;
	/// @brief `true` = borderless translucent HUD overlay (no title bar, no background chrome).
	bool         bOverlay      = false;
	/// @brief `true` = zero padding (a full-viewport image panel).
	bool         bNoPadding    = false;
	bool         bClosable     = false;
	float        DefaultPosX   = 16.0f;
	float        DefaultPosY   = 16.0f;
	float        DefaultWidth  = 360.0f;
	float        DefaultHeight = 240.0f;
};

/// @brief Immutable copy of one view, handed to the translator by `SnapshotViewsForScope`.
struct FUIViewSnapshot
{
	FUIViewDesc          Desc;
	std::vector<FUINode> Children;
};

/// @brief Header-only value-tree builder: composes `FUINode`s, owns no state beyond the target vector.
///
/// Usage (root):
/// @code
/// std::vector<Maho::FUINode> Children;
/// Maho::FUIBuilder Builder(Children);
/// Builder.ColoredText("Frame 42", Maho::FVec4{ 1.0f, 0.9f, 0.4f, 1.0f });
/// Builder.Checkbox("VSync", "VSync", bVSync);
/// Maho::FUINode& Stats = Builder.AddCollapsingHeader("Stats", "Statistics");
/// Maho::FUIBuilder(Stats.Children).Text("entities: 200");
/// Service->UpdateViewTree("HUD", std::move(Children));
/// @endcode
/// @warning The `FUINode&` returned by a container helper stays valid only until the NEXT `Add*` call
///          (the vector may reallocate), so compose a subtree immediately.
class FUIBuilder
{
public:
	/// @brief Binds the builder to an EXISTING node list (the root's own vector, or `Node.Children`).
	explicit FUIBuilder(std::vector<FUINode>& InNodes) noexcept
		: Nodes(&InNodes)
	{
	}

	FUIBuilder(const FUIBuilder&)            = delete;
	FUIBuilder& operator=(const FUIBuilder&) = delete;

	/// @brief Nested builder over a container node's `Children` vector.
	[[nodiscard]] FUIBuilder Sub(std::vector<FUINode>& InNodes) const noexcept
	{
		return FUIBuilder(InNodes);
	}

	/// @brief Moves the root node list out (the target vector is left empty).
	[[nodiscard]] std::vector<FUINode> TakeNodes() noexcept
	{
		return std::move(*Nodes);
	}

	// ── Leaf widgets ───────────────────────────────────────────────────────────────────────

	FUINode& Text(std::string_view Label)
	{
		return Push(EUIWidgetType::Text, std::string{}, Label);
	}

	FUINode& ColoredText(std::string_view Label, const FVec4& Color)
	{
		FUINode& Node      = Push(EUIWidgetType::Text, std::string{}, Label);
		Node.Vec4Value     = Color;
		Node.bHasColorTint = true;
		return Node;
	}

	FUINode& Button(std::string_view Id, std::string_view Label)
	{
		return Push(EUIWidgetType::Button, Id, Label);
	}

	FUINode& Checkbox(std::string_view Id, std::string_view Label, bool bValue)
	{
		FUINode& Node = Push(EUIWidgetType::Checkbox, Id, Label);
		Node.BoolValue = bValue;
		return Node;
	}

	FUINode& SliderFloat(std::string_view Id, std::string_view Label, float Value, float Min, float Max)
	{
		FUINode& Node = Push(EUIWidgetType::SliderFloat, Id, Label);
		Node.FloatValue = Value;
		Node.MinValue   = Min;
		Node.MaxValue   = Max;
		return Node;
	}

	FUINode& DragFloat(std::string_view Id, std::string_view Label, float Value, float Speed,
		float Min = 0.0f, float Max = 0.0f)
	{
		FUINode& Node = Push(EUIWidgetType::DragFloat, Id, Label);
		Node.FloatValue = Value;
		Node.Speed      = Speed;
		Node.MinValue   = Min;
		Node.MaxValue   = Max;
		return Node;
	}

	FUINode& DragFloat3(std::string_view Id, std::string_view Label, const FVec3& Value, float Speed)
	{
		FUINode& Node = Push(EUIWidgetType::DragFloat3, Id, Label);
		Node.Vec3Value = Value;
		Node.Speed     = Speed;
		return Node;
	}

	FUINode& ColorEdit4(std::string_view Id, std::string_view Label, const FVec4& Value)
	{
		FUINode& Node = Push(EUIWidgetType::ColorEdit4, Id, Label);
		Node.Vec4Value = Value;
		return Node;
	}

	FUINode& Image(std::string_view Id, FRHITextureHandle Texture, float Width, float Height,
		bool bFillAvailable = false)
	{
		FUINode& Node = Push(EUIWidgetType::Image, Id, std::string{});
		Node.Texture        = Texture;
		Node.Width          = Width;
		Node.Height         = Height;
		Node.bFillAvailable = bFillAvailable;
		return Node;
	}

	FUINode& InputText(std::string_view Id, std::string_view Label, std::string_view InitialText)
	{
		FUINode& Node  = Push(EUIWidgetType::InputText, Id, Label);
		Node.TextValue = InitialText;
		return Node;
	}

	FUINode& Selectable(std::string_view Id, std::string_view Label, bool bSelected)
	{
		FUINode& Node = Push(EUIWidgetType::Selectable, Id, Label);
		Node.bSelected = bSelected;
		return Node;
	}

	FUINode& Separator()
	{
		return Push(EUIWidgetType::Separator, std::string{}, std::string{});
	}

	FUINode& SameLine()
	{
		return Push(EUIWidgetType::SameLine, std::string{}, std::string{});
	}

	FUINode& Spacing()
	{
		return Push(EUIWidgetType::Spacing, std::string{}, std::string{});
	}

	FUINode& ProgressBar(float Fraction, std::string_view OverlayText)
	{
		FUINode& Node  = Push(EUIWidgetType::ProgressBar, std::string{}, OverlayText);
		Node.FloatValue = Fraction;
		return Node;
	}

	// ── Containers ─────────────────────────────────────────────────────────────────────────

	FUINode& AddCollapsingHeader(std::string_view Id, std::string_view Label, bool bDefaultOpen = true)
	{
		FUINode& Node    = Push(EUIWidgetType::CollapsingHeader, Id, Label);
		Node.bDefaultOpen = bDefaultOpen;
		return Node;
	}

	FUINode& AddTreeNode(std::string_view Id, std::string_view Label, bool bDefaultOpen = false)
	{
		FUINode& Node    = Push(EUIWidgetType::TreeNode, Id, Label);
		Node.bDefaultOpen = bDefaultOpen;
		return Node;
	}

	// ── Raw escape hatch (a caller that needs a field no helper sets yet) ──────────────────

	FUINode& Add(const FUINode& Node)
	{
		Nodes->push_back(Node);
		return Nodes->back();
	}

private:
	FUINode& Push(EUIWidgetType Type, std::string_view Id, std::string_view Label)
	{
		FUINode Node;
		Node.Type  = Type;
		Node.Id    = std::string(Id);
		Node.Label = std::string(Label);
		Nodes->push_back(std::move(Node));
		return Nodes->back();
	}

	std::vector<FUINode>* Nodes = nullptr;
};

/// @brief The declarative UI registry (implemented by the anonymous `UI.dll` plugin).
///
/// Threading contract: every mutating call takes the registry's EXCLUSIVE lock and every snapshot takes
/// its SHARED lock, so a producer thread may rebuild a tree every frame while the translation thread is
/// reading a previous snapshot. Interaction events are queued per view id and drained by the owner.
class IUIService
{
public:
	virtual ~IUIService() = default;

	/// @brief Registers a view. Returns false when the id was already registered (the existing view,
	///        including its tree and its queued events, is left untouched).
	virtual bool RegisterView(const FUIViewDesc& Desc) = 0;

	/// @brief Drops a view and its pending events. Returns false when the id was unknown.
	virtual bool UnregisterView(std::string_view ViewId) = 0;

	virtual bool SetViewVisible(std::string_view ViewId, bool bVisible) = 0;

	/// @brief Replaces the view's tree under the exclusive lock. Returns false for an unknown view.
	virtual bool UpdateViewTree(std::string_view ViewId, std::vector<FUINode> Children) = 0;

	/// @brief Appends one interaction to the view's queue (materialised on demand, so a queue for a
	///        not-yet-registered id still delivers).
	virtual void PushEvent(FUIEvent Event) = 0;

	/// @brief Moves every queued event of `ViewId` into `OutEvents` (the owner thread replays them).
	virtual void DrainEvents(std::string_view ViewId, std::vector<FUIEvent>& OutEvents) = 0;

	/// @brief Copies every VISIBLE view whose `RenderScope` is empty or equal to `RenderScope`.
	/// @param RenderScope An empty scope selects every view, as does an empty view scope.
	virtual void SnapshotViewsForScope(std::string_view RenderScope,
		std::vector<FUIViewSnapshot>& OutViews) const = 0;

	[[nodiscard]] virtual std::size_t GetViewCount() const noexcept = 0;
};

/// @brief Renderer-side UI control (implemented by the anonymous `UIFeature.dll` plugin).
///
/// It lives in the SAME header as `IUIService` on purpose: the declaration layer and the translation
/// layer are two halves of one contract, and neither may leak a third-party type. This is the WHOLE
/// surface of the renderer half: one context, one scope, one palette, and the two input-capture queries
/// a game needs to decide whether its own camera should react to the mouse.
class IUIFeatureService
{
public:
	virtual ~IUIFeatureService() = default;

	/// @brief The `FUIViewDesc::RenderScope` this renderer translates (default `"Game"`).
	virtual void SetRenderScope(std::string_view Scope) = 0;
	[[nodiscard]] virtual std::string GetRenderScope() const = 0;

	/// @brief Requests a built-in palette for this renderer's own style.
	///
	/// Threading: the request is RECORDED here and APPLIED on the translator's frame thread, immediately
	/// before that frame's `NewFrame` — a consumer may therefore call this from any thread without ever
	/// touching the GUI context itself. The palette itself lives in `UIFeature.dll` (the single
	/// translation boundary), so a caller only ever names a value of `EUIThemeType`; it never sees a
	/// style struct.
	virtual void SetTheme(EUIThemeType Type) = 0;

	/// @brief The palette currently requested (`EUIThemeType::Default` until a caller asks for another).
	[[nodiscard]] virtual EUIThemeType GetTheme() const noexcept = 0;

	[[nodiscard]] virtual bool WantCaptureMouse() const noexcept = 0;
	[[nodiscard]] virtual bool WantCaptureKeyboard() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the UI registry (`nullptr` when `UI` is not installed).
[[nodiscard]] inline IUIService* GetUIService() noexcept
{
	return GetService<IUIService>();
}

/// @brief Anonymous cross-DLL lookup of the UI renderer controls (`nullptr` when `UIFeature` is absent).
[[nodiscard]] inline IUIFeatureService* GetUIFeatureService() noexcept
{
	return GetService<IUIFeatureService>();
}

} // namespace Maho