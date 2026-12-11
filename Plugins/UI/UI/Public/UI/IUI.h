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
#include <UI/UIFontAtlas.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
///
/// The first SIXTEEN values are frozen (`Wave 2C.1` appends, it never renumbers): a producer binary built
/// against the original contract keeps working against this header, and the translator's `switch` keeps
/// its exact behaviour for every pre-existing widget.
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

	// ── Wave 2C.1: the six RETENTION containers (appended after `Spacing`, indexes 16..21) ──────────
	/// @brief Absolutely positioned children: each child places itself by its own `FUILayoutAnchor`.
	Canvas,
	/// @brief Children stacked top-to-bottom, each stretched to the container's content width.
	VerticalBox,
	/// @brief Children laid left-to-right, each at its desired width.
	HorizontalBox,
	/// @brief Children placed on a row-major grid of `FUINode::GridColumnCount` columns.
	Grid,
	/// @brief Children stacked at the SAME origin (a HUD overlay: a label over an icon).
	Overlay,
	/// @brief A `VerticalBox` whose content is taller than the box, offset by `FUINode::ScrollOffsetY`.
	ScrollBox,
};

/// @brief The layout rule a container node applies to its children (`None` for a leaf widget).
enum class EUILayoutContainerType : std::uint8_t
{
	None = 0,
	Canvas,
	VerticalBox,
	HorizontalBox,
	Grid,
	Overlay,
	ScrollBox,
};

/// @brief `true` = `WidgetType` is one of the six Wave 2C retention containers.
[[nodiscard]] constexpr bool UIIsLayoutContainer(EUIWidgetType WidgetType) noexcept
{
	return WidgetType == EUIWidgetType::Canvas || WidgetType == EUIWidgetType::VerticalBox
		|| WidgetType == EUIWidgetType::HorizontalBox || WidgetType == EUIWidgetType::Grid
		|| WidgetType == EUIWidgetType::Overlay || WidgetType == EUIWidgetType::ScrollBox;
}

/// @brief Maps a widget type onto the child-stacking rule it implies (`None` for a leaf widget).
[[nodiscard]] constexpr EUILayoutContainerType UIGetLayoutContainerType(EUIWidgetType WidgetType) noexcept
{
	switch (WidgetType)
	{
	case EUIWidgetType::Canvas:        return EUILayoutContainerType::Canvas;
	case EUIWidgetType::VerticalBox:   return EUILayoutContainerType::VerticalBox;
	case EUIWidgetType::HorizontalBox: return EUILayoutContainerType::HorizontalBox;
	case EUIWidgetType::Grid:          return EUILayoutContainerType::Grid;
	case EUIWidgetType::Overlay:       return EUILayoutContainerType::Overlay;
	case EUIWidgetType::ScrollBox:     return EUILayoutContainerType::ScrollBox;
	default:                           return EUILayoutContainerType::None;
	}
}

/// @brief Which direction a focus request travels (`Confirm` / `Back` are NOT geometry, they are verbs).
///
/// `Type` suffix per the Maho naming rule. The six values map one-to-one onto a gamepad's d-pad / face
/// buttons and onto the keyboard's arrows / Enter / Escape, so the SAME call drives a controller and a
/// desk-bound agent host.
enum class EUINavDirectionType : std::uint8_t
{
	Up = 0,
	Down,
	Left,
	Right,
	/// @brief Activates the focused node (the same `FUIEvent` a pointer click would emit).
	Confirm,
	/// @brief Unwinds one activatable layer (a pause menu over a HUD), restoring the previous focus.
	Back,
};

/// @brief Sentinel for "no node" in a layout document's parent / child / sibling links.
inline constexpr std::uint32_t KUILayoutNoNode = 0xFFFFFFFFu;

/// @brief A resolved, PIXEL-space rectangle in the view's own coordinate space.
///
/// `bValid == false` is the "not arranged this frame" state, which is distinguishable from a legitimate
/// empty rect at the origin: a caller must never mistake one for the other.
struct FUICachedLayoutRect
{
	float X      = 0.0f;
	float Y      = 0.0f;
	float Width  = 0.0f;
	float Height = 0.0f;
	bool  bValid = false;

	[[nodiscard]] constexpr float GetLeft() const noexcept { return X; }
	[[nodiscard]] constexpr float GetTop() const noexcept { return Y; }
	[[nodiscard]] constexpr float GetRight() const noexcept { return X + Width; }
	[[nodiscard]] constexpr float GetBottom() const noexcept { return Y + Height; }
	[[nodiscard]] constexpr float GetCenterX() const noexcept { return X + (Width * 0.5f); }
	[[nodiscard]] constexpr float GetCenterY() const noexcept { return Y + (Height * 0.5f); }

	[[nodiscard]] constexpr bool IsEmpty() const noexcept
	{
		return !(Width > 0.0f) || !(Height > 0.0f);
	}

	[[nodiscard]] constexpr bool Contains(const FUICachedLayoutRect& Other) const noexcept
	{
		return Other.GetLeft() >= GetLeft() && Other.GetTop() >= GetTop()
			&& Other.GetRight() <= GetRight() && Other.GetBottom() <= GetBottom();
	}

	[[nodiscard]] constexpr bool ContainsPoint(float PointX, float PointY) const noexcept
	{
		return PointX >= GetLeft() && PointX <= GetRight() && PointY >= GetTop()
			&& PointY <= GetBottom();
	}

	[[nodiscard]] constexpr bool Intersects(const FUICachedLayoutRect& Other) const noexcept
	{
		return GetLeft() < Other.GetRight() && Other.GetLeft() < GetRight() && GetTop() < Other.GetBottom()
			&& Other.GetTop() < GetBottom();
	}
};

/// @brief Inset applied to a container's content box (and to a leaf's own desired size).
struct FUILayoutPadding
{
	float Left   = 0.0f;
	float Top    = 0.0f;
	float Right  = 0.0f;
	float Bottom = 0.0f;
};

/// @brief Which edge of its allotted span a non-stretched node aligns to.
enum class EUILayoutAlignType : std::uint8_t
{
	Begin = 0,
	Center,
	End,
	Stretch,
};

/// @brief Anchors a node inside its parent's content box (the `FAnchors` model, with safe defaults).
///
/// Semantics, exactly:
///   - `MaxX > MinX` (or `MaxY > MinY`) = a STRETCH axis: the node's span on that axis is
///     `[Parent.Min + Min * Parent.Size + OffsetLeft, Parent.Min + Max * Parent.Size - OffsetRight]`;
///   - otherwise a POINT axis: the node is placed at `Parent.Min + Min * Parent.Size + OffsetLeft` and
///     keeps its DESIRED size there (aligned per `AlignX` / `AlignY` when the span is bigger);
///   - the DEFAULT (all zero) is a point anchor at the parent's top-left, which is what makes the added
///     fields a no-op for every tree that does not opt in.
struct FUILayoutAnchor
{
	float MinX        = 0.0f;
	float MinY        = 0.0f;
	float MaxX        = 0.0f;
	float MaxY        = 0.0f;
	float OffsetLeft  = 0.0f;
	float OffsetTop   = 0.0f;
	float OffsetRight = 0.0f;
	float OffsetBottom = 0.0f;
	EUILayoutAlignType AlignX = EUILayoutAlignType::Begin;
	EUILayoutAlignType AlignY = EUILayoutAlignType::Begin;

	/// @brief `true` = the axis spans more than a point (a stretch anchor).
	[[nodiscard]] constexpr bool IsStretchedX() const noexcept { return MaxX > MinX + 1.0e-6f; }
	[[nodiscard]] constexpr bool IsStretchedY() const noexcept { return MaxY > MinY + 1.0e-6f; }

	/// @brief The full-viewport stretch anchor (`Min = 0`, `Max = 1`, both axes fill).
	[[nodiscard]] static constexpr FUILayoutAnchor Stretch() noexcept
	{
		FUILayoutAnchor Anchor;
		Anchor.MaxX   = 1.0f;
		Anchor.MaxY   = 1.0f;
		Anchor.AlignX = EUILayoutAlignType::Stretch;
		Anchor.AlignY = EUILayoutAlignType::Stretch;
		return Anchor;
	}

	/// @brief A point anchor at a normalized position (offsets default to zero).
	[[nodiscard]] static constexpr FUILayoutAnchor Point(float NormalizedX, float NormalizedY) noexcept
	{
		FUILayoutAnchor Anchor;
		Anchor.MinX = NormalizedX;
		Anchor.MinY = NormalizedY;
		Anchor.MaxX = NormalizedX;
		Anchor.MaxY = NormalizedY;
		return Anchor;
	}
};

/// @brief Resolves an anchor against a parent box, given the node's desired size.
///
/// A stretch axis ignores the desired size on that axis; a point axis takes the desired size and aligns
/// it inside whatever span the offsets describe (so `AlignX == Stretch` on a point axis degenerates to
/// "fill the offset span", which is what a HUD wants when it pins both edges of a label).
[[nodiscard]] inline FUICachedLayoutRect UIResolveLayoutAnchor(const FUILayoutAnchor& Anchor,
	const FUICachedLayoutRect& Parent, float DesiredWidth, float DesiredHeight) noexcept
{
	FUICachedLayoutRect Rect;
	Rect.bValid = true;

	if (Anchor.IsStretchedX())
	{
		const float Left  = Parent.GetLeft() + (Anchor.MinX * Parent.Width) + Anchor.OffsetLeft;
		const float Right = Parent.GetLeft() + (Anchor.MaxX * Parent.Width) - Anchor.OffsetRight;
		const float Span  = (Right > Left) ? (Right - Left) : 0.0f;
		const float Sized = (std::max)(0.0f, DesiredWidth);
		if (Anchor.AlignX == EUILayoutAlignType::Stretch || Sized >= Span)
		{
			Rect.X     = Left;
			Rect.Width = Span;
		}
		else
		{
			// A pinned-but-sized node (a label anchored to both edges) aligns its own width inside the
			// span instead of filling it -- that is what `AlignX` is FOR.
			const float Offset = (Anchor.AlignX == EUILayoutAlignType::Center) ? ((Span - Sized) * 0.5f)
				: (Anchor.AlignX == EUILayoutAlignType::End)                  ? (Span - Sized)
																			  : 0.0f;
			Rect.X     = Left + Offset;
			Rect.Width = Sized;
		}
	}
	else
	{
		Rect.X     = Parent.GetLeft() + (Anchor.MinX * Parent.Width) + Anchor.OffsetLeft;
		Rect.Width = (std::max)(0.0f, DesiredWidth);
	}

	if (Anchor.IsStretchedY())
	{
		const float Top    = Parent.GetTop() + (Anchor.MinY * Parent.Height) + Anchor.OffsetTop;
		const float Bottom = Parent.GetTop() + (Anchor.MaxY * Parent.Height) - Anchor.OffsetBottom;
		const float Span   = (Bottom > Top) ? (Bottom - Top) : 0.0f;
		const float Sized  = (std::max)(0.0f, DesiredHeight);
		if (Anchor.AlignY == EUILayoutAlignType::Stretch || Sized >= Span)
		{
			Rect.Y      = Top;
			Rect.Height = Span;
		}
		else
		{
			const float Offset = (Anchor.AlignY == EUILayoutAlignType::Center) ? ((Span - Sized) * 0.5f)
				: (Anchor.AlignY == EUILayoutAlignType::End)                  ? (Span - Sized)
																			  : 0.0f;
			Rect.Y      = Top + Offset;
			Rect.Height = Sized;
		}
	}
	else
	{
		Rect.Y      = Parent.GetTop() + (Anchor.MinY * Parent.Height) + Anchor.OffsetTop;
		Rect.Height = (std::max)(0.0f, DesiredHeight);
	}

	return Rect;
}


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

	// ── Wave 2C.1 (APPENDED: every field below has a safe default that reproduces the old behaviour) ──
	/// @brief Where this node sits inside its parent's content box (default = the parent's top-left).
	FUILayoutAnchor   Anchor{};
	/// @brief Inset subtracted from this node's own content box (a container pads its children).
	FUILayoutPadding  Padding{};
	/// @brief Space inserted BETWEEN children of a box / grid container (`<= 0` falls back to the context).
	float             LayoutSpacing = 0.0f;
	/// @brief `> 0` = this child shares a box's leftover main-axis space in proportion to its weight.
	float             LayoutWeight  = 0.0f;
	/// @brief `Grid` containers only: how many columns the children wrap at (`< 1` is treated as 1).
	std::uint32_t     GridColumnCount = 1u;
	/// @brief ScrollBox only: the vertical content offset applied to the children.
	float             ScrollOffsetY = 0.0f;
	/// @brief `true` = the node is a STATIC panel that a retained compositor may cache by its dirty flag.
	bool              bRetainToTarget = false;
	/// @brief `true` = gamepad / keyboard focus may land here.
	bool              bFocusable      = false;
	/// @brief Tie-break for two equally near focus candidates (`lower` wins, then declaration order).
	std::int32_t      NavOrder        = 0;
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

	// ── Wave 2C.1 retention containers ────────────────────────────────────────────────────────────────

	FUINode& AddCanvas(std::string_view Id, const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::Canvas, Id, std::string{});
		Node.Anchor  = Anchor;
		return Node;
	}

	FUINode& AddVerticalBox(std::string_view Id,
		const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::VerticalBox, Id, std::string{});
		Node.Anchor  = Anchor;
		return Node;
	}

	FUINode& AddHorizontalBox(std::string_view Id,
		const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::HorizontalBox, Id, std::string{});
		Node.Anchor  = Anchor;
		return Node;
	}

	FUINode& AddGrid(std::string_view Id, std::uint32_t Columns,
		const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node        = Push(EUIWidgetType::Grid, Id, std::string{});
		Node.Anchor          = Anchor;
		Node.GridColumnCount = (Columns == 0u) ? 1u : Columns;
		return Node;
	}

	FUINode& AddOverlay(std::string_view Id, const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::Overlay, Id, std::string{});
		Node.Anchor  = Anchor;
		return Node;
	}

	FUINode& AddScrollBox(std::string_view Id,
		const FUILayoutAnchor& Anchor = FUILayoutAnchor::Stretch())
	{
		FUINode& Node = Push(EUIWidgetType::ScrollBox, Id, std::string{});
		Node.Anchor  = Anchor;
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

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2C.1 -- RETAINED TWO-PASS LAYOUT (DesiredSize -> ArrangeChildren) WITH SUBTREE-HASH INVALIDATION
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// The model is Slate's, reduced to what a game HUD needs and written as PURE VALUES so it can run in a
// headless test with no device and no plugin:
//   1. `ComputeDesiredSizes` walks the flattened tree BOTTOM-UP and gives every node the size it wants;
//   2. `ArrangeChildren` walks it TOP-DOWN and gives every node the rectangle it got, resolving anchors
//      and box/grid/overlay stacking against the parent's content box;
//   3. `FUIInvalidationCache` re-runs both passes ONLY when the node tree's rollup hash or the viewport
//      changed, and reports per-node DIRTY flags against the previous document so a static panel can be
//      retained (a `bRetainToTarget` node that is not dirty is a cache hit, not a repaint).
// Every float operation is order-fixed (declaration order, no hashing, no set iteration), so the same
// tree at the same viewport always produces bit-identical rectangles.

/// @brief Depth ceiling of the layout walk (a malformed declaration cannot blow the stack).
inline constexpr std::uint32_t KUILayoutMaxDepth = 64u;

/// @brief Everything the two passes need that is NOT part of the node tree.
struct FUILayoutContext
{
	float ViewportWidth        = 0.0f;
	float ViewportHeight       = 0.0f;
	/// @brief Em size every text measurement uses.
	float FontPixelSize        = 14.0f;
	/// @brief `> 0` overrides the line height (`0` derives `1.25 * FontPixelSize`).
	float LineHeight           = 0.0f;
	/// @brief Gap between box children when a node does not declare `LayoutSpacing`.
	float DefaultSpacing       = 4.0f;
	/// @brief Height of one standard control row (button / checkbox / slider).
	float DefaultControlHeight = 22.0f;
	/// @brief Width of a standard control that has no intrinsic width (slider / input / progress bar).
	float DefaultControlWidth  = 120.0f;
	/// @brief Horizontal inset a button adds on each side of its label.
	float DefaultPadding       = 6.0f;
	/// @brief The fallback chain text is measured with (`nullptr` = a fixed average advance per byte).
	const std::vector<FUIFontFaceDesc>* FontFaces = nullptr;

	[[nodiscard]] float GetLineHeight() const noexcept
	{
		return (LineHeight > 0.0f) ? LineHeight : UIGetDefaultLineHeight(FontPixelSize);
	}

	[[nodiscard]] float GetSpacing(float NodeSpacing) const noexcept
	{
		return (NodeSpacing > 0.0f) ? NodeSpacing : DefaultSpacing;
	}

	/// @brief Width of a UTF-8 label at this context's em size (the SAME measurement arrangement used).
	[[nodiscard]] float MeasureLabel(std::string_view Utf8) const noexcept
	{
		if (FontFaces != nullptr)
		{
			return UIMeasureTextWidth(*FontFaces, Utf8, FontPixelSize);
		}
		// No chain supplied: a fixed half-em average keeps layout deterministic (and never zero).
		return static_cast<float>(Utf8.size()) * (FontPixelSize * 0.5f);
	}

	[[nodiscard]] FUICachedLayoutRect GetViewportRect() const noexcept
	{
		FUICachedLayoutRect Rect;
		Rect.bValid = true;
		Rect.Width  = ViewportWidth;
		Rect.Height = ViewportHeight;
		return Rect;
	}
};

/// @brief One arranged node: its final rectangle, its content box and its own invalidation state.
struct FUILayoutRecord
{
	std::string       NodeId;
	EUIWidgetType     Type  = EUIWidgetType::Text;
	FUICachedLayoutRect Rect{};
	FUICachedLayoutRect ContentRect{};
	float             DesiredWidth  = 0.0f;
	float             DesiredHeight = 0.0f;
	/// @brief Height of a `ScrollBox`'s content (a scrollbar's range); `0` for every other node.
	float             ScrollContentHeight = 0.0f;
	std::uint64_t     SubtreeHash   = 0u;
	std::uint32_t     Parent        = KUILayoutNoNode;
	std::uint32_t     FirstChild    = KUILayoutNoNode;
	std::uint32_t     NextSibling   = KUILayoutNoNode;
	std::uint32_t     Depth         = 0u;
	std::int32_t      NavOrder      = 0;
	bool              bRetainToTarget = false;
	bool              bFocusable      = false;
	/// @brief `true` = this node's rectangle or subtree hash changed since the previous document.
	bool              bDirty           = false;
};

/// @brief The immutable result of one evaluation: one record per node, in pre-order.
struct FUILayoutDocument
{
	std::vector<FUILayoutRecord> Records;
	FUICachedLayoutRect          ViewportRect{};
	/// @brief Rollup hash of the whole declared tree (the invalidation key).
	std::uint64_t                TreeHash     = 0u;
	/// @brief Hash of the viewport + the metric fields that can move every rectangle.
	std::uint64_t                ViewportHash = 0u;
	std::uint32_t                NodeCount    = 0u;
	std::uint32_t                MaxDepth     = 0u;
	std::uint32_t                FocusableCount = 0u;
	std::uint32_t                RetainedCount  = 0u;
	/// @brief `true` = a full evaluation produced this document (never a default-constructed one).
	bool                         bEvaluated  = false;

	[[nodiscard]] const FUILayoutRecord* FindRecord(std::string_view InNodeId) const noexcept
	{
		for (const FUILayoutRecord& Record : Records)
		{
			if (Record.NodeId == InNodeId)
			{
				return &Record;
			}
		}
		return nullptr;
	}
};

namespace UILayoutDetail
{

inline constexpr std::uint64_t KUILayoutHashOffset = 0xCBF29CE484222325ull;
inline constexpr std::uint64_t KUILayoutHashPrime  = 0x100000001B3ull;

[[nodiscard]] inline std::uint64_t HashMix(std::uint64_t Hash, std::uint64_t Value) noexcept
{
	Hash ^= Value;
	Hash *= KUILayoutHashPrime;
	return Hash;
}

[[nodiscard]] inline std::uint64_t HashBytes(std::uint64_t Hash, std::string_view Text) noexcept
{
	Hash = HashMix(Hash, static_cast<std::uint64_t>(Text.size()));
	for (const char Character : Text)
	{
		Hash = HashMix(Hash, static_cast<std::uint64_t>(static_cast<std::uint8_t>(Character)));
	}
	return Hash;
}

[[nodiscard]] inline std::uint64_t HashFloat(std::uint64_t Hash, float Value) noexcept
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	return HashMix(Hash, static_cast<std::uint64_t>(Bits));
}

/// @brief One flat pre-order node (the array both passes walk, in declaration order).
struct FFlatNode
{
	const FUINode* Node        = nullptr;
	std::uint32_t  Parent      = KUILayoutNoNode;
	std::uint32_t  FirstChild  = KUILayoutNoNode;
	std::uint32_t  LastChild   = KUILayoutNoNode;
	std::uint32_t  NextSibling = KUILayoutNoNode;
	std::uint32_t  Depth       = 0u;
	std::uint64_t  SubtreeHash = 0u;
};

/// @brief Hash of one node's OWN fields (its subtree hash folds in its children's).
[[nodiscard]] inline std::uint64_t HashNodeFields(const FUINode& Node) noexcept
{
	std::uint64_t Hash = KUILayoutHashOffset;
	Hash = HashMix(Hash, static_cast<std::uint64_t>(Node.Type));
	Hash = HashBytes(Hash, Node.Id);
	Hash = HashBytes(Hash, Node.Label);
	Hash = HashBytes(Hash, Node.TextValue);
	Hash = HashMix(Hash, Node.BoolValue ? 1u : 0u);
	Hash = HashMix(Hash, Node.bSelected ? 1u : 0u);
	Hash = HashMix(Hash, Node.bDefaultOpen ? 1u : 0u);
	Hash = HashMix(Hash, Node.bFillAvailable ? 1u : 0u);
	Hash = HashMix(Hash, Node.bHasColorTint ? 1u : 0u);
	Hash = HashFloat(Hash, Node.FloatValue);
	Hash = HashFloat(Hash, Node.MinValue);
	Hash = HashFloat(Hash, Node.MaxValue);
	Hash = HashFloat(Hash, Node.Speed);
	Hash = HashFloat(Hash, Node.Vec3Value.X);
	Hash = HashFloat(Hash, Node.Vec3Value.Y);
	Hash = HashFloat(Hash, Node.Vec3Value.Z);
	Hash = HashFloat(Hash, Node.Vec4Value.X);
	Hash = HashFloat(Hash, Node.Vec4Value.Y);
	Hash = HashFloat(Hash, Node.Vec4Value.Z);
	Hash = HashFloat(Hash, Node.Vec4Value.W);
	Hash = HashMix(Hash, Node.Texture.Index);
	Hash = HashMix(Hash, Node.Texture.Generation);
	Hash = HashFloat(Hash, Node.Width);
	Hash = HashFloat(Hash, Node.Height);

	// Wave 2C fields: a layout-relevant change must invalidate the cache, or a panel would render stale.
	Hash = HashFloat(Hash, Node.Anchor.MinX);
	Hash = HashFloat(Hash, Node.Anchor.MinY);
	Hash = HashFloat(Hash, Node.Anchor.MaxX);
	Hash = HashFloat(Hash, Node.Anchor.MaxY);
	Hash = HashFloat(Hash, Node.Anchor.OffsetLeft);
	Hash = HashFloat(Hash, Node.Anchor.OffsetTop);
	Hash = HashFloat(Hash, Node.Anchor.OffsetRight);
	Hash = HashFloat(Hash, Node.Anchor.OffsetBottom);
	Hash = HashMix(Hash, static_cast<std::uint64_t>(Node.Anchor.AlignX));
	Hash = HashMix(Hash, static_cast<std::uint64_t>(Node.Anchor.AlignY));
	Hash = HashFloat(Hash, Node.Padding.Left);
	Hash = HashFloat(Hash, Node.Padding.Top);
	Hash = HashFloat(Hash, Node.Padding.Right);
	Hash = HashFloat(Hash, Node.Padding.Bottom);
	Hash = HashFloat(Hash, Node.LayoutSpacing);
	Hash = HashFloat(Hash, Node.LayoutWeight);
	Hash = HashMix(Hash, Node.GridColumnCount);
	Hash = HashFloat(Hash, Node.ScrollOffsetY);
	Hash = HashMix(Hash, Node.bRetainToTarget ? 1u : 0u);
	Hash = HashMix(Hash, Node.bFocusable ? 1u : 0u);
	Hash = HashMix(Hash, static_cast<std::uint64_t>(static_cast<std::uint32_t>(Node.NavOrder)));
	return Hash;
}

/// @brief Flattens the tree in PRE-ORDER and computes every node's subtree hash.
///
/// Pre-order is the whole trick: it guarantees `child index > parent index`, so the desired-size pass is
/// a reverse `for` and the arrange pass is a forward `for` -- two linear passes, no recursion at arrange
/// time, and no allocation beyond the one array.
[[nodiscard]] inline bool BuildFlatTree(const std::vector<FUINode>& Root, std::vector<FFlatNode>& OutFlat)
{
	OutFlat.clear();
	if (Root.empty())
	{
		return true;
	}

	struct FPending
	{
		const std::vector<FUINode>* List   = nullptr;
		std::size_t                 Index  = 0u;
		std::uint32_t               Parent = KUILayoutNoNode;
		std::uint32_t               Depth  = 0u;
	};

	std::vector<FPending> Stack;
	Stack.push_back(FPending{ &Root, 0u, KUILayoutNoNode, 0u });

	while (!Stack.empty())
	{
		const FPending Current = Stack.back();
		Stack.pop_back();

		if (Current.List == nullptr || Current.Index >= Current.List->size())
		{
			continue;
		}

		const FUINode& Node = (*Current.List)[Current.Index];
		if (Current.Depth > KUILayoutMaxDepth)
		{
			continue; // a declaration nested deeper than the ceiling is dropped, not a stack overflow
		}

		const auto Index = static_cast<std::uint32_t>(OutFlat.size());
		FFlatNode Flat;
		Flat.Node   = &Node;
		Flat.Parent = Current.Parent;
		Flat.Depth  = Current.Depth;
		OutFlat.push_back(Flat);

		if (Current.Parent != KUILayoutNoNode)
		{
			FFlatNode& Parent = OutFlat[Current.Parent];
			if (Parent.FirstChild == KUILayoutNoNode)
			{
				Parent.FirstChild = Index;
			}
			else
			{
				OutFlat[Parent.LastChild].NextSibling = Index;
			}
			Parent.LastChild = Index;
		}

		// Children are pushed in REVERSE so they pop in declaration order, which keeps pre-order exact.
		for (std::size_t Child = Node.Children.size(); Child-- > 0;)
		{
			Stack.push_back(FPending{ &Node.Children, Child, Index, Current.Depth + 1u });
		}
	}

	// Subtree hashes, bottom-up (reverse pre-order is a valid child-before-parent order).
	for (std::size_t Reverse = OutFlat.size(); Reverse-- > 0;)
	{
		std::uint64_t Hash = HashNodeFields(*OutFlat[Reverse].Node);
		for (std::uint32_t Child = OutFlat[Reverse].FirstChild; Child != KUILayoutNoNode;
			 Child = OutFlat[Child].NextSibling)
		{
			Hash = HashMix(Hash, OutFlat[Child].SubtreeHash);
		}
		OutFlat[Reverse].SubtreeHash = Hash;
	}

	return true;
}

} // namespace UILayoutDetail

/// @brief Rollup hash of one declared tree (the layout cache's invalidation key).
[[nodiscard]] inline std::uint64_t UIHashLayoutTree(const std::vector<FUINode>& Root) noexcept
{
	std::vector<UILayoutDetail::FFlatNode> Flat;
	const bool bBuilt = UILayoutDetail::BuildFlatTree(Root, Flat);
	(void)bBuilt; // a malformed tree flattens to whatever fit inside the depth ceiling, never throws

	std::uint64_t Hash = UILayoutDetail::KUILayoutHashOffset;
	for (const UILayoutDetail::FFlatNode& Node : Flat)
	{
		// Only TOP-LEVEL nodes contribute here: every descendant's hash is already folded into its
		// ancestor's subtree hash, so folding all of them would double-count (and cheaply diverge).
		if (Node.Parent == KUILayoutNoNode)
		{
			Hash = UILayoutDetail::HashMix(Hash, Node.SubtreeHash);
		}
	}
	return Hash;
}

/// @brief Hash of every context field that can move a rectangle (the second invalidation key).
[[nodiscard]] inline std::uint64_t UIHashLayoutContext(const FUILayoutContext& Context) noexcept
{
	std::uint64_t Hash = UILayoutDetail::KUILayoutHashOffset;
	Hash = UILayoutDetail::HashFloat(Hash, Context.ViewportWidth);
	Hash = UILayoutDetail::HashFloat(Hash, Context.ViewportHeight);
	Hash = UILayoutDetail::HashFloat(Hash, Context.FontPixelSize);
	Hash = UILayoutDetail::HashFloat(Hash, Context.GetLineHeight());
	Hash = UILayoutDetail::HashFloat(Hash, Context.DefaultSpacing);
	Hash = UILayoutDetail::HashFloat(Hash, Context.DefaultControlHeight);
	Hash = UILayoutDetail::HashFloat(Hash, Context.DefaultControlWidth);
	Hash = UILayoutDetail::HashFloat(Hash, Context.DefaultPadding);
	// The fallback chain's IDENTITY matters too: swapping the CJK face must not keep a stale document.
	if (Context.FontFaces != nullptr)
	{
		for (const FUIFontFaceDesc& Face : *Context.FontFaces)
		{
			Hash = UILayoutDetail::HashBytes(Hash, Face.Name);
			Hash = UILayoutDetail::HashMix(Hash, static_cast<std::uint64_t>(Face.FaceType));
			Hash = UILayoutDetail::HashMix(Hash, Face.FullWidthUnits);
			for (const FUIUnicodeRange& Range : Face.Coverage)
			{
				Hash = UILayoutDetail::HashMix(Hash, Range.First);
				Hash = UILayoutDetail::HashMix(Hash, Range.Last);
			}
		}
	}
	return Hash;
}

/// @brief Runs BOTH passes over `Root` and fills `OutDocument`.
///
/// This is the deterministic core: the same tree at the same context always yields the same document,
/// down to the bit pattern of every float. `OutDocument.Records.size() == OutDocument.NodeCount` and is
/// in pre-order, with parent / child / sibling links into the same array.
[[nodiscard]] inline bool UIEvaluateLayout(const std::vector<FUINode>& Root,
	const FUILayoutContext& Context, FUILayoutDocument& OutDocument)
{
	using namespace UILayoutDetail;

	OutDocument = FUILayoutDocument{};
	OutDocument.ViewportRect = Context.GetViewportRect();
	OutDocument.TreeHash     = UIHashLayoutTree(Root);
	OutDocument.ViewportHash = UIHashLayoutContext(Context);
	OutDocument.bEvaluated   = true;

	std::vector<FFlatNode> Flat;
	if (!BuildFlatTree(Root, Flat))
	{
		return false;
	}

	OutDocument.NodeCount = static_cast<std::uint32_t>(Flat.size());
	OutDocument.Records.resize(Flat.size());
	for (std::size_t Index = 0; Index < Flat.size(); ++Index)
	{
		FUILayoutRecord& Record = OutDocument.Records[Index];
		const FUINode&   Node   = *Flat[Index].Node;
		Record.NodeId         = Node.Id;
		Record.Type           = Node.Type;
		Record.Parent         = Flat[Index].Parent;
		Record.FirstChild     = Flat[Index].FirstChild;
		Record.NextSibling    = Flat[Index].NextSibling;
		Record.Depth          = Flat[Index].Depth;
		Record.SubtreeHash    = Flat[Index].SubtreeHash;
		Record.NavOrder       = Node.NavOrder;
		Record.bRetainToTarget = Node.bRetainToTarget;
		Record.bFocusable     = Node.bFocusable;
		OutDocument.MaxDepth  = (std::max)(OutDocument.MaxDepth, Flat[Index].Depth);
		OutDocument.FocusableCount += Node.bFocusable ? 1u : 0u;
		OutDocument.RetainedCount  += Node.bRetainToTarget ? 1u : 0u;
	}

	// ── Pass 1: ComputeDesiredSizes (bottom-up) ───────────────────────────────────────────────────
	for (std::size_t Reverse = Flat.size(); Reverse-- > 0;)
	{
		const FUINode&   Node   = *Flat[Reverse].Node;
		FUILayoutRecord& Record = OutDocument.Records[Reverse];
		const EUILayoutContainerType Container = UIGetLayoutContainerType(Node.Type);

		const float HPad = Node.Padding.Left + Node.Padding.Right;
		const float VPad = Node.Padding.Top + Node.Padding.Bottom;

		float ContentWidth  = 0.0f;
		float ContentHeight = 0.0f;

		const bool bHasChildren = Flat[Reverse].FirstChild != KUILayoutNoNode;
		if (Container == EUILayoutContainerType::None && !bHasChildren)
		{
			// A leaf: its desired size is its own intrinsic size.
			const float LineHeight = Context.GetLineHeight();
			switch (Node.Type)
			{
			case EUIWidgetType::Text:
				ContentWidth  = Context.MeasureLabel(Node.Label);
				ContentHeight = LineHeight;
				break;
			case EUIWidgetType::Button:
				ContentWidth  = Context.MeasureLabel(Node.Label) + (Context.DefaultPadding * 2.0f);
				ContentHeight = Context.DefaultControlHeight;
				break;
			case EUIWidgetType::Checkbox:
			case EUIWidgetType::Selectable:
				ContentWidth  = Context.MeasureLabel(Node.Label) + Context.DefaultControlHeight;
				ContentHeight = Context.DefaultControlHeight;
				break;
			case EUIWidgetType::SliderFloat:
			case EUIWidgetType::DragFloat:
			case EUIWidgetType::DragFloat3:
			case EUIWidgetType::ColorEdit4:
			case EUIWidgetType::InputText:
			case EUIWidgetType::ProgressBar:
				ContentWidth  = Context.DefaultControlWidth;
				ContentHeight = Context.DefaultControlHeight;
				break;
			case EUIWidgetType::Image:
				ContentWidth  = Node.bFillAvailable ? Context.ViewportWidth : Node.Width;
				ContentHeight = Node.bFillAvailable ? Context.ViewportHeight : Node.Height;
				break;
			case EUIWidgetType::Separator:
				ContentWidth  = 0.0f;
				ContentHeight = 1.0f;
				break;
			case EUIWidgetType::Spacing:
				ContentWidth  = 0.0f;
				ContentHeight = Context.DefaultSpacing;
				break;
			case EUIWidgetType::SameLine:
			default:
				ContentWidth  = 0.0f;
				ContentHeight = 0.0f;
				break;
			}
		}
		else
		{
			// A container (or a tree node that holds rows): aggregate the children's desired sizes.
			const float Spacing = Context.GetSpacing(Node.LayoutSpacing);

			switch (Container)
			{
			case EUILayoutContainerType::VerticalBox:
			case EUILayoutContainerType::ScrollBox:
			case EUILayoutContainerType::None: // a TreeNode / CollapsingHeader stacks its rows
			{
				std::uint32_t Count = 0u;
				for (std::uint32_t Child = Flat[Reverse].FirstChild; Child != KUILayoutNoNode;
					 Child = Flat[Child].NextSibling)
				{
					ContentWidth = (std::max)(ContentWidth, OutDocument.Records[Child].DesiredWidth);
					ContentHeight += OutDocument.Records[Child].DesiredHeight;
					++Count;
				}
				if (Count > 1u)
				{
					ContentHeight += Spacing * static_cast<float>(Count - 1u);
				}
				break;
			}
			case EUILayoutContainerType::HorizontalBox:
			{
				std::uint32_t Count = 0u;
				for (std::uint32_t Child = Flat[Reverse].FirstChild; Child != KUILayoutNoNode;
					 Child = Flat[Child].NextSibling)
				{
					ContentWidth += OutDocument.Records[Child].DesiredWidth;
					ContentHeight = (std::max)(ContentHeight, OutDocument.Records[Child].DesiredHeight);
					++Count;
				}
				if (Count > 1u)
				{
					ContentWidth += Spacing * static_cast<float>(Count - 1u);
				}
				break;
			}
			case EUILayoutContainerType::Grid:
			{
				const std::uint32_t Columns = (std::max)(1u, Node.GridColumnCount);
				std::vector<float> ColumnWidths(Columns, 0.0f);
				std::vector<float> RowHeights;
				std::uint32_t      Slot = 0u;
				for (std::uint32_t Child = Flat[Reverse].FirstChild; Child != KUILayoutNoNode;
					 Child = OutDocument.Records[Child].NextSibling)
				{
					const std::uint32_t Column = Slot % Columns;
					const std::uint32_t Row    = Slot / Columns;
					ColumnWidths[Column] = (std::max)(ColumnWidths[Column],
						OutDocument.Records[Child].DesiredWidth);
					if (Row >= RowHeights.size())
					{
						RowHeights.push_back(0.0f);
					}
					RowHeights[Row] = (std::max)(RowHeights[Row],
						OutDocument.Records[Child].DesiredHeight);
					++Slot;
				}
				for (const float ColumnWidth : ColumnWidths)
				{
					ContentWidth += ColumnWidth;
				}
				for (const float RowHeight : RowHeights)
				{
					ContentHeight += RowHeight;
				}
				if (ColumnWidths.size() > 1u)
				{
					ContentWidth += Spacing * static_cast<float>(ColumnWidths.size() - 1u);
				}
				if (RowHeights.size() > 1u)
				{
					ContentHeight += Spacing * static_cast<float>(RowHeights.size() - 1u);
				}
				break;
			}
			case EUILayoutContainerType::Overlay:
			case EUILayoutContainerType::Canvas:
			default:
			{
				for (std::uint32_t Child = Flat[Reverse].FirstChild; Child != KUILayoutNoNode;
					 Child = Flat[Child].NextSibling)
				{
					ContentWidth  = (std::max)(ContentWidth,
						OutDocument.Records[Child].DesiredWidth);
					ContentHeight = (std::max)(ContentHeight,
						OutDocument.Records[Child].DesiredHeight);
				}
				break;
			}
			}

			// A container may declare its own size, which then wins over the aggregate (a fixed-height
			// scroll box is the common case: its content is taller than the box on purpose).
			if (Node.Width > 0.0f)
			{
				ContentWidth = Node.Width;
			}
			if (Node.Height > 0.0f)
			{
				ContentHeight = Node.Height;
			}
		}

		Record.DesiredWidth  = (std::max)(0.0f, ContentWidth + HPad);
		Record.DesiredHeight = (std::max)(0.0f, ContentHeight + VPad);
	}

	// ── Pass 2: ArrangeChildren (top-down) ────────────────────────────────────────────────────────
	for (std::size_t Index = 0; Index < Flat.size(); ++Index)
	{
		const FUINode&   Node   = *Flat[Index].Node;
		FUILayoutRecord& Record = OutDocument.Records[Index];

		if (Flat[Index].Parent == KUILayoutNoNode)
		{
			// A top-level node positions ITSELF inside the viewport (the view IS a canvas).
			Record.Rect = UIResolveLayoutAnchor(Node.Anchor, OutDocument.ViewportRect,
				Record.DesiredWidth, Record.DesiredHeight);
		}

		Record.ContentRect = FUICachedLayoutRect{ Record.Rect.X + Node.Padding.Left,
			Record.Rect.Y + Node.Padding.Top,
			(std::max)(0.0f, Record.Rect.Width - Node.Padding.Left - Node.Padding.Right),
			(std::max)(0.0f, Record.Rect.Height - Node.Padding.Top - Node.Padding.Bottom), true };

		if (Flat[Index].FirstChild == KUILayoutNoNode)
		{
			continue;
		}

		const EUILayoutContainerType Container = UIGetLayoutContainerType(Node.Type);
		const float Spacing = Context.GetSpacing(Node.LayoutSpacing);
		const FUICachedLayoutRect& Content = Record.ContentRect;

		switch (Container)
		{
		case EUILayoutContainerType::VerticalBox:
		case EUILayoutContainerType::ScrollBox:
		case EUILayoutContainerType::None:
		{
			float TotalHeight = 0.0f;
			float TotalWeight = 0.0f;
			std::uint32_t Count = 0u;
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				TotalHeight += OutDocument.Records[Child].DesiredHeight;
				const float Weight = Flat[Child].Node->LayoutWeight;
				TotalWeight += (Weight > 0.0f) ? Weight : 0.0f;
				++Count;
			}
			if (Count > 1u)
			{
				TotalHeight += Spacing * static_cast<float>(Count - 1u);
			}

			const float Leftover = (std::max)(0.0f, Content.Height - TotalHeight);
			const bool  bScroll  = (Container == EUILayoutContainerType::ScrollBox);
			float       CursorY  = Content.GetTop() - (bScroll ? Node.ScrollOffsetY : 0.0f);
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				FUILayoutRecord& ChildRecord = OutDocument.Records[Child];
				const float Weight = Flat[Child].Node->LayoutWeight;
				float Height = ChildRecord.DesiredHeight;
				if (Weight > 0.0f && TotalWeight > 0.0f && Leftover > 0.0f)
				{
					Height += Leftover * (Weight / TotalWeight);
				}
				ChildRecord.Rect = FUICachedLayoutRect{ Content.GetLeft(), CursorY, Content.Width,
					(std::max)(0.0f, Height), true };
				CursorY += Height + Spacing;
			}
			if (bScroll)
			{
				Record.ScrollContentHeight = (std::max)(0.0f, TotalHeight);
			}
			break;
		}
		case EUILayoutContainerType::HorizontalBox:
		{
			float TotalWidth  = 0.0f;
			float TotalWeight = 0.0f;
			std::uint32_t Count = 0u;
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				TotalWidth += OutDocument.Records[Child].DesiredWidth;
				const float Weight = Flat[Child].Node->LayoutWeight;
				TotalWeight += (Weight > 0.0f) ? Weight : 0.0f;
				++Count;
			}
			if (Count > 1u)
			{
				TotalWidth += Spacing * static_cast<float>(Count - 1u);
			}

			const float Leftover = (std::max)(0.0f, Content.Width - TotalWidth);
			float       CursorX  = Content.GetLeft();
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				FUILayoutRecord& ChildRecord = OutDocument.Records[Child];
				const float Weight = Flat[Child].Node->LayoutWeight;
				float Width = ChildRecord.DesiredWidth;
				if (Weight > 0.0f && TotalWeight > 0.0f && Leftover > 0.0f)
				{
					Width += Leftover * (Weight / TotalWeight);
				}
				ChildRecord.Rect = FUICachedLayoutRect{ CursorX, Content.GetTop(), (std::max)(0.0f, Width),
					Content.Height, true };
				CursorX += Width + Spacing;
			}
			break;
		}
		case EUILayoutContainerType::Grid:
		{
			const std::uint32_t Columns = (std::max)(1u, Node.GridColumnCount);
			std::vector<float> ColumnWidths(Columns, 0.0f);
			std::vector<float> RowHeights;
			std::uint32_t Slot = 0u;
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				const std::uint32_t Column = Slot % Columns;
				const std::uint32_t Row    = Slot / Columns;
				ColumnWidths[Column] = (std::max)(ColumnWidths[Column],
					OutDocument.Records[Child].DesiredWidth);
				if (Row >= RowHeights.size())
				{
					RowHeights.push_back(0.0f);
				}
				RowHeights[Row] = (std::max)(RowHeights[Row], OutDocument.Records[Child].DesiredHeight);
				++Slot;
			}

			std::vector<float> ColumnOffsets(Columns, 0.0f);
			float Running = Content.GetLeft();
			for (std::uint32_t Column = 0u; Column < Columns; ++Column)
			{
				ColumnOffsets[Column] = Running;
				Running += ColumnWidths[Column] + Spacing;
			}
			std::vector<float> RowOffsets(RowHeights.size(), 0.0f);
			Running = Content.GetTop();
			for (std::size_t Row = 0; Row < RowHeights.size(); ++Row)
			{
				RowOffsets[Row] = Running;
				Running += RowHeights[Row] + Spacing;
			}

			Slot = 0u;
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				const std::uint32_t Column = Slot % Columns;
				const std::uint32_t Row    = Slot / Columns;
				FUILayoutRecord& ChildRecord = OutDocument.Records[Child];
				ChildRecord.Rect = FUICachedLayoutRect{ ColumnOffsets[Column], RowOffsets[Row],
					ChildRecord.DesiredWidth, ChildRecord.DesiredHeight, true };
				++Slot;
			}
			break;
		}
		case EUILayoutContainerType::Overlay:
		{
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				// Every overlay child gets the WHOLE content box: a HUD stacks a label on an icon and
				// relies on them sharing one origin, not on the label's intrinsic width.
				OutDocument.Records[Child].Rect = FUICachedLayoutRect{ Content.GetLeft(),
					Content.GetTop(), Content.Width, Content.Height, true };
			}
			break;
		}
		case EUILayoutContainerType::Canvas:
		default:
		{
			for (std::uint32_t Child = Flat[Index].FirstChild; Child != KUILayoutNoNode;
				 Child = Flat[Child].NextSibling)
			{
				FUILayoutRecord& ChildRecord = OutDocument.Records[Child];
				ChildRecord.Rect = UIResolveLayoutAnchor(Flat[Child].Node->Anchor, Content,
					ChildRecord.DesiredWidth, ChildRecord.DesiredHeight);
			}
			break;
		}
		}
	}

	return true;
}

/// @brief Cumulative counters of ONE `FUIInvalidationCache`.
struct FUIInvalidationCacheStats
{
	/// @brief `Evaluate` calls (one per frame a caller asks for a layout).
	std::uint64_t Evaluations          = 0u;
	/// @brief Full two-pass evaluations that actually ran.
	std::uint64_t Recomputes           = 0u;
	/// @brief Evaluations served straight from the cached document.
	std::uint64_t Hits                 = 0u;
	/// @brief Nodes arranged by the last recompute.
	std::uint64_t ArrangedNodes        = 0u;
	/// @brief `bRetainToTarget` nodes in the current document.
	std::uint64_t RetainedPanels       = 0u;
	/// @brief ... of which the last recompute marked dirty (the number a retained compositor redraws).
	std::uint64_t DirtyRetainedPanels  = 0u;

	/// @brief Cache hit rate over every evaluation (`1.0` = not one redundant recompute).
	[[nodiscard]] double GetHitRate() const noexcept
	{
		return (Evaluations == 0u) ? 0.0 : (static_cast<double>(Hits) / static_cast<double>(Evaluations));
	}
};

/// @brief The retained layout cache of one view: tree hash + viewport hash, else a cached document.
///
/// This is the whole "close M61" mechanism: a static HUD at a fixed viewport performs ONE evaluation and
/// then answers every subsequent frame from the retained document, and a single changed label invalidates
/// only the path from that node to the root (the dirty set), never the whole tree.
class FUIInvalidationCache
{
public:
	FUIInvalidationCache()  = default;
	~FUIInvalidationCache() = default;

	FUIInvalidationCache(const FUIInvalidationCache&)            = default;
	FUIInvalidationCache& operator=(const FUIInvalidationCache&) = default;

	/// @brief Re-evaluates the layout ONLY when something that can move a rectangle changed.
	/// @return `true` = a recompute ran, `false` = the call was served from the retained document.
	[[nodiscard]] bool Evaluate(const std::vector<FUINode>& Root, const FUILayoutContext& Context)
	{
		++Stats.Evaluations;

		const std::uint64_t TreeHash     = UIHashLayoutTree(Root);
		const std::uint64_t ViewportHash = UIHashLayoutContext(Context);
		if (bHasDocument && TreeHash == CachedTreeHash && ViewportHash == CachedViewportHash)
		{
			++Stats.Hits;
			return false;
		}

		++Stats.Recomputes;
		FUILayoutDocument Fresh;
		if (!UIEvaluateLayout(Root, Context, Fresh))
		{
			return false;
		}

		// Dirty diff against the PREVIOUS document: a node is dirty when its rectangle or its subtree
		// hash moved. That is exactly what a retained (`bRetainToTarget`) panel redraws this frame.
		std::uint64_t DirtyRetained = 0u;
		for (std::size_t Index = 0; Index < Fresh.Records.size(); ++Index)
		{
			FUILayoutRecord& Record = Fresh.Records[Index];
			if (!bHasDocument || Index >= Document.Records.size())
			{
				Record.bDirty = true;
			}
			else
			{
				const FUILayoutRecord& Previous = Document.Records[Index];
				Record.bDirty = Previous.SubtreeHash != Record.SubtreeHash
					|| Previous.Rect.X != Record.Rect.X || Previous.Rect.Y != Record.Rect.Y
					|| Previous.Rect.Width != Record.Rect.Width
					|| Previous.Rect.Height != Record.Rect.Height;
			}
			if (Record.bRetainToTarget && Record.bDirty)
			{
				++DirtyRetained;
			}
		}

		Document            = std::move(Fresh);
		CachedTreeHash      = TreeHash;
		CachedViewportHash  = ViewportHash;
		bHasDocument        = true;
		Stats.ArrangedNodes       = Document.NodeCount;
		Stats.RetainedPanels      = Document.RetainedCount;
		Stats.DirtyRetainedPanels = DirtyRetained;
		return true;
	}

	/// @brief Forces the next `Evaluate` to recompute (a producer changed something a hash cannot see).
	void Invalidate() noexcept
	{
		bHasDocument      = false;
		CachedTreeHash    = 0u;
		CachedViewportHash = 0u;
	}

	[[nodiscard]] bool HasDocument() const noexcept { return bHasDocument; }
	[[nodiscard]] const FUILayoutDocument& GetDocument() const noexcept { return Document; }
	[[nodiscard]] const FUIInvalidationCacheStats& GetStats() const noexcept { return Stats; }
	[[nodiscard]] std::uint64_t GetCachedTreeHash() const noexcept { return CachedTreeHash; }

private:
	FUILayoutDocument            Document;
	FUIInvalidationCacheStats    Stats;
	std::uint64_t                CachedTreeHash     = 0u;
	std::uint64_t                CachedViewportHash = 0u;
	bool                         bHasDocument       = false;
};

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2C.1 -- FOCUS ROUTING (gamepad / keyboard nearest-neighbour navigation + activatable layers)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The nearest-neighbour focus router of ONE view, driven by the arranged rectangles.
///
/// Geometry, not declaration order: a d-pad press moves to the CLOSEST focusable node inside a cone in
/// that direction, which is what makes a 3 x 3 inventory grid and a ragged 4-row menu behave the same way
/// with no per-widget wiring. Every tie is broken by `NavOrder` and then by declaration order, so the
/// answer is deterministic.
class FUIFocusRouter
{
public:
	static constexpr std::size_t KNoFocus = static_cast<std::size_t>(-1);

	FUIFocusRouter()  = default;
	~FUIFocusRouter() = default;

	/// @brief Drops every entry and the current focus.
	void Reset()
	{
		Entries.clear();
		FocusedIndex = KNoFocus;
	}

	/// @brief Rebuilds the focusable set from a layout document, PRESERVING the focused node id.
	/// @return `true` when at least one focusable node exists.
	[[nodiscard]] bool Rebuild(const FUILayoutDocument& Layout)
	{
		std::string Previous;
		if (FocusedIndex != KNoFocus && FocusedIndex < Entries.size())
		{
			Previous = Entries[FocusedIndex].NodeId;
		}

		Entries.clear();
		FocusedIndex = KNoFocus;
		for (const FUILayoutRecord& Record : Layout.Records)
		{
			if (!Record.bFocusable || Record.NodeId.empty() || !Record.Rect.bValid)
			{
				continue;
			}
			FEntry Entry;
			Entry.NodeId   = Record.NodeId;
			Entry.Rect     = Record.Rect;
			Entry.NavOrder = Record.NavOrder;
			Entries.push_back(std::move(Entry));
		}

		if (!Previous.empty())
		{
			(void)SetFocusedNodeId(Previous);
		}
		return !Entries.empty();
	}

	[[nodiscard]] bool              IsEmpty() const noexcept { return Entries.empty(); }
	[[nodiscard]] std::size_t       GetFocusableCount() const noexcept { return Entries.size(); }
	[[nodiscard]] bool              HasFocus() const noexcept { return FocusedIndex != KNoFocus; }

	/// @brief Forgets WHICH node is focused but keeps the focusable set (an activatable layer opening).
	void ClearFocus() noexcept { FocusedIndex = KNoFocus; }

	/// @brief The focused node id (`""` when nothing is focused -- never a dangling reference).
	[[nodiscard]] const std::string& GetFocusedNodeId() const noexcept
	{
		if (FocusedIndex != KNoFocus && FocusedIndex < Entries.size())
		{
			return Entries[FocusedIndex].NodeId;
		}
		return EmptyId;
	}

	/// @brief Focuses `NodeId` explicitly (`false` = it is not a focusable node of this view).
	[[nodiscard]] bool SetFocusedNodeId(std::string_view NodeId)
	{
		for (std::size_t Index = 0; Index < Entries.size(); ++Index)
		{
			if (Entries[Index].NodeId == NodeId)
			{
				FocusedIndex = Index;
				return true;
			}
		}
		return false;
	}

	/// @brief Moves the focus in `Direction` and reports the node it landed on.
	///
	/// `Up` / `Down` / `Left` / `Right` perform the geometric move. `Confirm` / `Back` do NOT move focus:
	/// they report the currently focused node so the caller can activate it (or unwind a layer), which is
	/// why a `Confirm` on a menu item and a pointer click produce the SAME `FUIEvent` downstream.
	/// @return `true` when the focus CHANGED (or was established from "nothing focused").
	[[nodiscard]] bool Navigate(EUINavDirectionType Direction, std::string& OutFocusedNodeId)
	{
		OutFocusedNodeId.clear();
		if (Entries.empty())
		{
			return false;
		}

		if (Direction == EUINavDirectionType::Confirm || Direction == EUINavDirectionType::Back)
		{
			// These are VERBS, not directions: they report the focused node so the caller can activate
			// it (or unwind a layer). Focus itself does not move, so the return value is `false`.
			OutFocusedNodeId = GetFocusedNodeId();
			return false;
		}

		if (FocusedIndex == KNoFocus)
		{
			// Nothing focused yet: the FIRST focusable node in declaration order takes the focus, which
			// is what makes "the player pressed a d-pad on a fresh menu" predictable.
			FocusedIndex     = 0u;
			OutFocusedNodeId = Entries[0].NodeId;
			return true;
		}

		const FEntry& Current = Entries[FocusedIndex];
		const float   CenterX = Current.Rect.GetCenterX();
		const float   CenterY = Current.Rect.GetCenterY();
		const float   ConeScale = (Current.Rect.Width + Current.Rect.Height) * 0.5f;

		std::size_t  BestIndex = KNoFocus;
		double       BestScore = 1.0e30;
		std::int32_t BestOrder = 0;

		for (std::size_t Index = 0; Index < Entries.size(); ++Index)
		{
			if (Index == FocusedIndex)
			{
				continue;
			}
			const FEntry& Candidate = Entries[Index];
			const float DeltaX = Candidate.Rect.GetCenterX() - CenterX;
			const float DeltaY = Candidate.Rect.GetCenterY() - CenterY;

			float Primary   = 0.0f;
			float Secondary = 0.0f;
			switch (Direction)
			{
			case EUINavDirectionType::Up:    Primary = -DeltaY; Secondary = std::fabs(DeltaX); break;
			case EUINavDirectionType::Down:  Primary = DeltaY;  Secondary = std::fabs(DeltaX); break;
			case EUINavDirectionType::Left:  Primary = -DeltaX; Secondary = std::fabs(DeltaY); break;
			default:                         Primary = DeltaX;  Secondary = std::fabs(DeltaY); break;
			}

			if (!(Primary > 0.5f))
			{
				continue; // not genuinely in that direction: a candidate BESIDE us never wins
			}
			if (Secondary > (Primary * 4.0f) + ConeScale)
			{
				continue; // outside the cone: a node two rows up and far right is not "up"
			}

			const double Score = static_cast<double>(Primary)
				+ (static_cast<double>(Secondary) * 2.0);
			const bool bBetter = Score < BestScore - 1.0e-4
				|| (std::fabs(Score - BestScore) <= 1.0e-4
					&& (BestIndex == KNoFocus || Candidate.NavOrder < BestOrder));
			if (bBetter)
			{
				BestIndex = Index;
				BestScore = Score;
				BestOrder = Candidate.NavOrder;
			}
		}

		if (BestIndex == KNoFocus)
		{
			return false; // the edge of the menu: focus stays put (a caller may play a "bump" cue)
		}
		FocusedIndex     = BestIndex;
		OutFocusedNodeId = Entries[BestIndex].NodeId;
		return true;
	}

private:
	struct FEntry
	{
		std::string        NodeId;
		FUICachedLayoutRect Rect{};
		std::int32_t       NavOrder = 0;
	};

	std::vector<FEntry> Entries;
	std::size_t         FocusedIndex = KNoFocus;
	std::string         EmptyId;
};

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 2C.1 -- DIRTY-MARKED PROPERTY BINDINGS (MVVM's one-way binding, without rebuilding the tree)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which `FUINode` field a binding writes (`Type` names WHICH field, never a widget class).
enum class EUIBoundPropertyType : std::uint8_t
{
	Label = 0,
	TextValue,
	FloatValue,
	BoolValue,
	Vec3Value,
	Vec4Value,
};

/// @brief The canonical name of a bound property (`"Label"`, `"TextValue"`, ...).
[[nodiscard]] constexpr const char* UIGetBoundPropertyName(EUIBoundPropertyType Property) noexcept
{
	switch (Property)
	{
	case EUIBoundPropertyType::Label:      return "Label";
	case EUIBoundPropertyType::TextValue:  return "TextValue";
	case EUIBoundPropertyType::FloatValue: return "FloatValue";
	case EUIBoundPropertyType::BoolValue:  return "BoolValue";
	case EUIBoundPropertyType::Vec3Value:  return "Vec3Value";
	case EUIBoundPropertyType::Vec4Value:  return "Vec4Value";
	default:                               return "";
	}
}

/// @brief Parses a bound property name (`false` = it is not a bindable field).
[[nodiscard]] inline bool UIParseBoundPropertyName(std::string_view Name,
	EUIBoundPropertyType& OutProperty) noexcept
{
	if (Name == "Label")      { OutProperty = EUIBoundPropertyType::Label;      return true; }
	if (Name == "TextValue")  { OutProperty = EUIBoundPropertyType::TextValue;  return true; }
	if (Name == "FloatValue") { OutProperty = EUIBoundPropertyType::FloatValue; return true; }
	if (Name == "BoolValue")  { OutProperty = EUIBoundPropertyType::BoolValue;  return true; }
	if (Name == "Vec3Value")  { OutProperty = EUIBoundPropertyType::Vec3Value;  return true; }
	if (Name == "Vec4Value")  { OutProperty = EUIBoundPropertyType::Vec4Value;  return true; }
	return false;
}

/// @brief One property value a binding can carry.
struct FUIPropertyValue
{
	EUIBoundPropertyType Type        = EUIBoundPropertyType::FloatValue;
	bool                 BoolValue   = false;
	float                FloatValue  = 0.0f;
	FVec3                Vec3Value{};
	FVec4                Vec4Value{};
	std::string          StringValue;

	[[nodiscard]] static FUIPropertyValue MakeFloat(float InValue)
	{
		FUIPropertyValue Value;
		Value.Type       = EUIBoundPropertyType::FloatValue;
		Value.FloatValue = InValue;
		return Value;
	}

	[[nodiscard]] static FUIPropertyValue MakeBool(bool bInValue)
	{
		FUIPropertyValue Value;
		Value.Type      = EUIBoundPropertyType::BoolValue;
		Value.BoolValue = bInValue;
		return Value;
	}

	[[nodiscard]] static FUIPropertyValue MakeText(std::string_view InValue)
	{
		FUIPropertyValue Value;
		Value.Type        = EUIBoundPropertyType::TextValue;
		Value.StringValue = std::string(InValue);
		return Value;
	}

	[[nodiscard]] static FUIPropertyValue MakeLabel(std::string_view InValue)
	{
		FUIPropertyValue Value;
		Value.Type        = EUIBoundPropertyType::Label;
		Value.StringValue = std::string(InValue);
		return Value;
	}

	[[nodiscard]] static FUIPropertyValue MakeVec4(const FVec4& InValue)
	{
		FUIPropertyValue Value;
		Value.Type      = EUIBoundPropertyType::Vec4Value;
		Value.Vec4Value = InValue;
		return Value;
	}
};

/// @brief Declaration of one bound `(NodeId, Property)` pair.
struct FUIPropertyBinding
{
	std::string          NodeId;
	std::string          PropertyName;
	EUIBoundPropertyType Type = EUIBoundPropertyType::FloatValue;
};

/// @brief Applies one bound value to a node.
/// @return `true` when the node's value ACTUALLY changed (the dirty set only ever contains changes).
[[nodiscard]] inline bool UIApplyBoundProperty(FUINode& Node, EUIBoundPropertyType Property,
	const FUIPropertyValue& Value) noexcept
{
	switch (Property)
	{
	case EUIBoundPropertyType::Label:
	{
		if (Node.Label == Value.StringValue)
		{
			return false;
		}
		Node.Label = Value.StringValue;
		return true;
	}
	case EUIBoundPropertyType::TextValue:
	{
		if (Node.TextValue == Value.StringValue)
		{
			return false;
		}
		Node.TextValue = Value.StringValue;
		return true;
	}
	case EUIBoundPropertyType::FloatValue:
	{
		if (Node.FloatValue == Value.FloatValue)
		{
			return false;
		}
		Node.FloatValue = Value.FloatValue;
		return true;
	}
	case EUIBoundPropertyType::BoolValue:
	{
		if (Node.BoolValue == Value.BoolValue)
		{
			return false;
		}
		Node.BoolValue = Value.BoolValue;
		return true;
	}
	case EUIBoundPropertyType::Vec3Value:
	{
		if (Node.Vec3Value.X == Value.Vec3Value.X && Node.Vec3Value.Y == Value.Vec3Value.Y
			&& Node.Vec3Value.Z == Value.Vec3Value.Z)
		{
			return false;
		}
		Node.Vec3Value = Value.Vec3Value;
		return true;
	}
	case EUIBoundPropertyType::Vec4Value:
	{
		if (Node.Vec4Value.X == Value.Vec4Value.X && Node.Vec4Value.Y == Value.Vec4Value.Y
			&& Node.Vec4Value.Z == Value.Vec4Value.Z && Node.Vec4Value.W == Value.Vec4Value.W)
		{
			return false;
		}
		Node.Vec4Value = Value.Vec4Value;
		return true;
	}
	default:
		return false;
	}
}

/// @brief Live counters of one view's binding table.
struct FUIBindingStats
{
	std::size_t BoundProperties = 0u;
	std::size_t DirtyProperties = 0u;
	std::uint64_t FlushCount    = 0u;
	std::uint64_t NodesTouched  = 0u;
};

/// @brief Finds a node by id inside a tree (`nullptr` = not there), descending only the matching branch.
[[nodiscard]] inline FUINode* UIFindNodeById(std::vector<FUINode>& Nodes, std::string_view NodeId)
{
	for (FUINode& Node : Nodes)
	{
		if (Node.Id == NodeId)
		{
			return &Node;
		}
		if (!Node.Children.empty())
		{
			if (FUINode* Found = UIFindNodeById(Node.Children, NodeId))
			{
				return Found;
			}
		}
	}
	return nullptr;
}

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

	// ════════════════════════════════════════════════════════════════════════════════════════════════
	// WAVE 2C.1 -- APPENDED SLOTS (every slot ABOVE is byte-for-byte frozen: this is a pure append, so a
	// component compiled against the original contract keeps its exact vtable positions).
	// Layout / retainer
	// ════════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief Runs the two layout passes for `ViewId`, honouring the subtree-hash invalidation cache.
	/// @return `true` when the layout was RECOMPUTED, `false` when the cached document was reused (or the
	///         view is unknown). A static view at a static viewport returns `false` forever after the
	///         first call -- which is exactly what "the static HUD costs nothing" means.
	virtual bool ComputeViewLayout(std::string_view ViewId, const FUILayoutContext& Context) = 0;

	/// @brief Copies the cached layout document of `ViewId` (`false` = no document has been computed yet).
	[[nodiscard]] virtual bool CopyViewLayout(std::string_view ViewId,
		FUILayoutDocument& OutLayout) const = 0;

	/// @brief Copies the invalidation counters of `ViewId` (`false` = unknown view).
	[[nodiscard]] virtual bool GetViewLayoutStats(std::string_view ViewId,
		FUIInvalidationCacheStats& OutStats) const = 0;

	/// @brief Forces the next `ComputeViewLayout` to recompute (bounds changed outside the hash).
	virtual bool InvalidateViewLayout(std::string_view ViewId) = 0;

	// ── Focus routing / gamepad navigation / activatable layer stack ───────────────────────────────

	/// @brief Pushes an ACTIVATABLE layer (a pause menu over the HUD) and remembers the current focus.
	///
	/// The new layer starts with NOTHING focused, so the first d-pad press selects its first focusable
	/// node; `PopActivatableLayer` restores the focus the layer interrupted.
	/// @return `false` for an unknown view or an empty `LayerId`.
	virtual bool PushActivatableLayer(std::string_view ViewId, std::string_view LayerId) = 0;

	/// @brief Pops the top activatable layer, restoring the focus it interrupted.
	/// @param OutLayerId Receives the popped layer id (left untouched when the stack is empty).
	/// @return `false` when the stack is already empty (`Back` at the root: the caller decides what to do).
	virtual bool PopActivatableLayer(std::string_view ViewId, std::string& OutLayerId) = 0;

	[[nodiscard]] virtual std::size_t GetActivatableLayerDepth(std::string_view ViewId) const = 0;

	/// @brief Moves the focus of `ViewId` one step in `Direction`.
	///
	/// `Up` / `Down` / `Left` / `Right` move along the ARRANGED geometry (nearest neighbour in a cone).
	/// `Confirm` activates the focused node by pushing the same `EUIEventType::Clicked` a pointer click
	/// produces (so a consumer needs no second event path); `Back` pops one activatable layer.
	/// @return `true` when the request was HANDLED (focus moved, activation pushed, or a layer popped).
	virtual bool NavigateFocus(std::string_view ViewId, EUINavDirectionType Direction) = 0;

	/// @brief The node id currently focused in `ViewId` (`""` when nothing is focused).
	[[nodiscard]] virtual std::string GetFocusedNodeId(std::string_view ViewId) const = 0;

	/// @brief Focuses `NodeId` in `ViewId` explicitly (`false` = it is not a focusable node there).
	virtual bool SetFocusedNodeId(std::string_view ViewId, std::string_view NodeId) = 0;

	// ── Dirty-marked property bindings ─────────────────────────────────────────────────────────────

	/// @brief Registers a `(NodeId, PropertyName)` binding. The initial value is the node's current one.
	virtual bool BindProperty(std::string_view ViewId, const FUIPropertyBinding& Binding) = 0;

	/// @brief Removes a binding (`false` = it was not bound).
	virtual bool UnbindProperty(std::string_view ViewId, std::string_view NodeId,
		std::string_view PropertyName) = 0;

	/// @brief Queues a new value for one bound property.
	///
	/// The value is NOT written here: it is staged as DIRTY and applied by `FlushDirtyBindings`, so a
	/// producer may publish ten values from ten threads and the tree is mutated exactly once per flush.
	/// @return `false` when `(NodeId, PropertyName)` is not bound, or the value is identical to the last
	///         one staged (a no-op update never dirties anything).
	virtual bool UpdateBoundValue(std::string_view ViewId, std::string_view NodeId,
		std::string_view PropertyName, const FUIPropertyValue& Value) = 0;

	/// @brief Applies every staged value to the view's tree, touching ONLY the nodes that changed.
	/// @return The number of NODES whose value actually changed (0 = nothing to do, which is the steady
	///         state of a bound panel that nobody edited).
	virtual std::size_t FlushDirtyBindings(std::string_view ViewId) = 0;

	[[nodiscard]] virtual bool GetBindingStats(std::string_view ViewId,
		FUIBindingStats& OutStats) const = 0;

	/// @brief The font fallback chain a consumer wants this registry's text measured with.
	///
	/// Stored per registry (not per view) because a project has ONE typography: a HUD, a menu and a
	/// tooltip all resolve `世` through the same chain. The default is
	/// `UIMakeDefaultFontFallbackChain()` (Latin -> CJK -> symbol).
	virtual void SetFontFallbackFaces(const std::vector<FUIFontFaceDesc>& Faces) = 0;

	[[nodiscard]] virtual std::vector<FUIFontFaceDesc> GetFontFallbackFaces() const = 0;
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

	// ════════════════════════════════════════════════════════════════════════════════════════════════
	// WAVE 2C.1 -- APPENDED SLOTS (the six above are frozen; MSDF font control lives here)
	// ════════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief Requests which pixel encoding this renderer's glyph texture carries.
	///
	/// Recorded here and APPLIED on the translator's frame thread immediately before `NewFrame`, exactly
	/// like `SetTheme`: a caller may switch from the classic coverage atlas to the 3-channel MSDF atlas
	/// from any thread without touching the GUI context.
	virtual void SetFontRasterType(EUIFontRasterType Type) = 0;

	[[nodiscard]] virtual EUIFontRasterType GetFontRasterType() const noexcept = 0;

	/// @brief Replaces the fallback chain the MSDF atlas bakes from (Latin -> CJK -> symbol by default).
	/// @return `false` when the chain is empty (the previous chain is then kept untouched).
	virtual bool SetFontFallbackFaces(const std::vector<FUIFontFaceDesc>& Faces) = 0;

	[[nodiscard]] virtual std::vector<FUIFontFaceDesc> GetFontFallbackFaces() const = 0;

	/// @brief Metrics of the glyph atlas currently uploaded (`false` = the renderer has none yet).
	[[nodiscard]] virtual bool GetFontAtlasMetrics(FUIFontAtlasMetrics& OutMetrics) const = 0;

	/// @brief Width in pixels of a UTF-8 run at `FontPixelSize`, measured with the live chain.
	///
	/// A game HUD needs this to size a panel around text WITHOUT duplicating a font-metrics table: the
	/// answer must be the same one the renderer will draw with.
	[[nodiscard]] virtual float MeasureTextWidth(std::string_view Utf8, float FontPixelSize) const = 0;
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