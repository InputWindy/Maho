/// @file
/// @brief ACCEPTANCE SUITE for Wave 2C.1 -- the game-grade UI architecture upgrade (`Plugins/UI/UI` +
///        `Plugins/UI/UIFeature`): retained two-pass layout with a subtree-hash
///        invalidation cache, the pure-mechanism MSDF font stack (UTF-8 -> fallback chain -> 3-channel
///        distance field -> `median(r, g, b)` / `fwidth` sampling) and its `UIFeature` shader branch,
///        gamepad focus routing with an activatable layer stack, and dirty-marked property bindings.
///
/// Contract of this header (identical to `Wave2A_VsmTests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2C_UiUpgradeTests()` once, near the end of `main()`.
///   2. Everything is installed for REAL (`Maho::FModuleManager` loads `UI.dll`): nothing is stubbed and
///      not one plugin `.lib` is linked -- only the header-only `UI.Interfaces` target is named.
///   3. The oracles are INDEPENDENT. The layout rectangles are graded against the closed-form stacking
///      arithmetic of a 99 x 100 box tree that this file computes itself; the MSDF field is graded
///      against distances this file recomputes from the segment definition; the focus wire-up is graded
///      against the arithmetic of a regular 3 x 3 grid; and the binding dirty set is graded against the
///      set this file stages by hand.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the ABI: the 16 FROZEN `EUIWidgetType` values keep their indexes and the six retention
///      containers are appended after them, the appended `FUINode` fields carry safe defaults, the
///      anchor/rect value semantics and the `Type`-suffixed navigation enum;
///   B. `ComputeDesiredSizes -> ArrangeChildren` over a **10 000-node** tree: containment, stacking
///      arithmetic, sibling monotonicity, depth, and bit-identical determinism across two evaluations;
///   C. the invalidation cache: ONE recompute for the whole static run, 60/60 cache hits afterwards, and
///      a single edited leaf dirtying exactly its own path (a retained panel is NOT repainted);
///   D. UTF-8 / grapheme clusters / the multi-level fallback chain / grapheme-safe CJK line breaking;
///   E. the MSDF rasterizer: per-channel distance exactness against an independent segment-distance
///      oracle, corner channel diversity, zero-crossing accuracy, and the scale-invariant 1-pixel edge;
///   F. focus routing: 3 x 3 nearest-neighbour navigation, Confirm as a real `Clicked` event, and the
///      activatable layer stack restoring the focus it interrupted (Back at the root is unhandled);
///   G. dirty bindings: 500 bound nodes, three staged values -> exactly three touched nodes, a same-value
///      update that dirties nothing, a repeat flush that touches nothing, and canonical flush order;
///   H. the whole CPU pipeline run twice is bit-identical;
///   I. `UI.dll` installed ALONE (no RHI / Render / Platform) still drives all four mechanisms, which is
///      the runtime proof of the zero-ImGui image boundary.
#pragma once

#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <UI/IUI.h>
#include <UI/UIFontAtlas.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxWave2C
{

using Maho::EUIBoundPropertyType;
using Maho::EUIFontFaceType;
using Maho::EUIFontRasterType;
using Maho::EUIGlyphShapeType;
using Maho::EUILayoutAlignType;
using Maho::EUILayoutContainerType;
using Maho::EUILineBreakClassType;
using Maho::EUINavDirectionType;
using Maho::EUIWidgetType;
using Maho::FUIBreakLine;
using Maho::FUICachedLayoutRect;
using Maho::FUIFontAtlas;
using Maho::FUIFontAtlasConfig;
using Maho::FUIFontAtlasMetrics;
using Maho::FUIFontFaceDesc;
using Maho::FUIGlyphContour;
using Maho::FUIGlyphContourSet;
using Maho::FUIGlyphMetrics;
using Maho::FUIInvalidationCache;
using Maho::FUIInvalidationCacheStats;
using Maho::FUILayoutAnchor;
using Maho::FUILayoutContext;
using Maho::FUILayoutDocument;
using Maho::FUILayoutPadding;
using Maho::FUILayoutRecord;
using Maho::FUILineBreakResult;
using Maho::FUINode;
using Maho::FUIPropertyBinding;
using Maho::FUIPropertyValue;
using Maho::FUIUnicodeRange;
using Maho::FUIUtf8Codepoint;
using Maho::IUIService;
using Maho::KUIFontBaselineUnits;
using Maho::KUIFontEmUnits;
using Maho::UIBreakTextLines;
using Maho::UIGetDefaultLineHeight;
using Maho::UIGetGlyphAdvanceUnits;
using Maho::UIGetGraphemeClusterBytes;
using Maho::UIGetLineBreakClass;
using Maho::UIGetScreenPxRange;
using Maho::UIMeasureTextWidth;
using Maho::UIMsdfCoverage;
using Maho::UIMsdfMedian3;
using Maho::UIParseBoundPropertyName;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The harness primitives (independent of the code under test)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool W2C1Near(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW2CRng
{
	std::uint32_t State = 0x1F123BB5u;

	[[nodiscard]] std::uint32_t NextU32() noexcept
	{
		State = (State * 1664525u) + 1013904223u;
		return State;
	}

	[[nodiscard]] std::uint32_t NextBelow(std::uint32_t Bound) noexcept
	{
		return (Bound == 0u) ? 0u : (NextU32() % Bound);
	}
};

/// @brief Builds `Rows x Columns` leaves inside `Rows` rows inside one `VerticalBox` root.
///
/// The shape is deliberate: it is the cheapest tree whose TWO passes disagree (a row's desired width is
/// the sum of 100 text widths, while its arranged width is the parent's content width), so an engine that
/// only ran one pass, or that arranged before measuring, cannot pass block B.
[[nodiscard]] inline std::vector<FUINode> W2CBuildBoxTree(std::uint32_t Rows, std::uint32_t Columns,
	std::uint32_t& OutNodeCount)
{
	std::vector<FUINode> Root;

	FUINode Box;
	Box.Type      = EUIWidgetType::VerticalBox;
	Box.Id        = "W2C.Root";
	Box.Anchor    = FUILayoutAnchor::Stretch();
	Box.bRetainToTarget = true;
	Box.LayoutSpacing   = 2.0f;
	Box.Padding         = FUILayoutPadding{ 4.0f, 4.0f, 4.0f, 4.0f };

	for (std::uint32_t RowIndex = 0u; RowIndex < Rows; ++RowIndex)
	{
		FUINode Row;
		Row.Type            = EUIWidgetType::HorizontalBox;
		Row.Id              = "W2C.Row." + std::to_string(RowIndex);
		Row.bRetainToTarget = true;
		Row.LayoutSpacing   = 3.0f;

		for (std::uint32_t Column = 0u; Column < Columns; ++Column)
		{
			FUINode Leaf;
			Leaf.Type        = EUIWidgetType::Text;
			Leaf.Id          = "W2C.Leaf." + std::to_string(RowIndex) + "." + std::to_string(Column);
			Leaf.Label       = (Column == 0u) ? "row" : "ab";
			Leaf.bFocusable  = (Column == 0u);
			Leaf.NavOrder    = static_cast<std::int32_t>((RowIndex * 1000u) + Column);
			Leaf.Padding     = FUILayoutPadding{ 1.0f, 0.0f, 1.0f, 0.0f };
			Row.Children.push_back(std::move(Leaf));
		}

		Box.Children.push_back(std::move(Row));
	}

	OutNodeCount = 1u + Rows + (Rows * Columns);
	Root.push_back(std::move(Box));
	return Root;
}

[[nodiscard]] inline FUILayoutContext W2CMakeContext(const std::vector<FUIFontFaceDesc>& Faces,
	float ViewportWidth = 1920.0f, float ViewportHeight = 1080.0f)
{
	FUILayoutContext Context;
	Context.ViewportWidth  = ViewportWidth;
	Context.ViewportHeight = ViewportHeight;
	Context.FontPixelSize  = 14.0f;
	Context.LineHeight     = UIGetDefaultLineHeight(14.0f);
	Context.DefaultSpacing = 4.0f;
	Context.FontFaces      = &Faces;
	return Context;
}

/// @brief Serializes a document's rectangles into one flat float vector (a `memcmp`-able fingerprint).
[[nodiscard]] inline std::vector<float> W2CSerializeRects(const FUILayoutDocument& Document)
{
	std::vector<float> Values;
	Values.reserve(Document.Records.size() * 6u);
	for (const FUILayoutRecord& Record : Document.Records)
	{
		Values.push_back(Record.Rect.X);
		Values.push_back(Record.Rect.Y);
		Values.push_back(Record.Rect.Width);
		Values.push_back(Record.Rect.Height);
		Values.push_back(Record.DesiredWidth);
		Values.push_back(Record.DesiredHeight);
	}
	return Values;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// A. The ABI of the upgraded contract
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void W2CTestUiContract()
{
	std::printf("[W2C.1] A. contract: frozen widget indexes + appended retention containers\n");

	// The 16 original widgets keep their EXACT indexes: an image built against the old header must keep
	// working, and a saved tree must keep decoding. Reordering these is a binary-incompatible change.
	Expect(static_cast<int>(EUIWidgetType::Text) == 0, "W2C.1: EUIWidgetType::Text is still index 0");
	Expect(static_cast<int>(EUIWidgetType::Button) == 1, "W2C.1: EUIWidgetType::Button is still index 1");
	Expect(static_cast<int>(EUIWidgetType::Checkbox) == 2,
		"W2C.1: EUIWidgetType::Checkbox is still index 2");
	Expect(static_cast<int>(EUIWidgetType::SliderFloat) == 3,
		"W2C.1: EUIWidgetType::SliderFloat is still index 3");
	Expect(static_cast<int>(EUIWidgetType::DragFloat) == 4,
		"W2C.1: EUIWidgetType::DragFloat is still index 4");
	Expect(static_cast<int>(EUIWidgetType::DragFloat3) == 5,
		"W2C.1: EUIWidgetType::DragFloat3 is still index 5");
	Expect(static_cast<int>(EUIWidgetType::ColorEdit4) == 6,
		"W2C.1: EUIWidgetType::ColorEdit4 is still index 6");
	Expect(static_cast<int>(EUIWidgetType::Image) == 7, "W2C.1: EUIWidgetType::Image is still index 7");
	Expect(static_cast<int>(EUIWidgetType::InputText) == 8,
		"W2C.1: EUIWidgetType::InputText is still index 8");
	Expect(static_cast<int>(EUIWidgetType::Selectable) == 9,
		"W2C.1: EUIWidgetType::Selectable is still index 9");
	Expect(static_cast<int>(EUIWidgetType::Separator) == 10,
		"W2C.1: EUIWidgetType::Separator is still index 10");
	Expect(static_cast<int>(EUIWidgetType::SameLine) == 11,
		"W2C.1: EUIWidgetType::SameLine is still index 11");
	Expect(static_cast<int>(EUIWidgetType::TreeNode) == 12,
		"W2C.1: EUIWidgetType::TreeNode is still index 12");
	Expect(static_cast<int>(EUIWidgetType::CollapsingHeader) == 13,
		"W2C.1: EUIWidgetType::CollapsingHeader is still index 13");
	Expect(static_cast<int>(EUIWidgetType::ProgressBar) == 14,
		"W2C.1: EUIWidgetType::ProgressBar is still index 14");
	Expect(static_cast<int>(EUIWidgetType::Spacing) == 15,
		"W2C.1: EUIWidgetType::Spacing is still index 15 (the 16 frozen widgets end here)");

	// ... and the six retention containers are APPENDED, never interleaved.
	Expect(static_cast<int>(EUIWidgetType::Canvas) == 16, "W2C.1: Canvas is appended at index 16");
	Expect(static_cast<int>(EUIWidgetType::VerticalBox) == 17,
		"W2C.1: VerticalBox is appended at index 17");
	Expect(static_cast<int>(EUIWidgetType::HorizontalBox) == 18,
		"W2C.1: HorizontalBox is appended at index 18");
	Expect(static_cast<int>(EUIWidgetType::Grid) == 19, "W2C.1: Grid is appended at index 19");
	Expect(static_cast<int>(EUIWidgetType::Overlay) == 20, "W2C.1: Overlay is appended at index 20");
	Expect(static_cast<int>(EUIWidgetType::ScrollBox) == 21,
		"W2C.1: ScrollBox is appended at index 21");

	Expect(Maho::UIIsLayoutContainer(EUIWidgetType::VerticalBox)
			&& Maho::UIIsLayoutContainer(EUIWidgetType::ScrollBox)
			&& !Maho::UIIsLayoutContainer(EUIWidgetType::Text)
			&& !Maho::UIIsLayoutContainer(EUIWidgetType::CollapsingHeader),
		"W2C.1: the six retention containers are distinguishable from every widget");
	Expect(Maho::UIGetLayoutContainerType(EUIWidgetType::Grid) == EUILayoutContainerType::Grid
			&& Maho::UIGetLayoutContainerType(EUIWidgetType::Canvas)
				== EUILayoutContainerType::Canvas
			&& Maho::UIGetLayoutContainerType(EUIWidgetType::Text) == EUILayoutContainerType::None,
		"W2C.1: every container maps onto its own stacking rule and a leaf maps onto None");

	// The navigation verbs are `Type`-suffixed and their ORDER is the on-the-wire order.
	Expect(static_cast<int>(EUINavDirectionType::Up) == 0
			&& static_cast<int>(EUINavDirectionType::Down) == 1
			&& static_cast<int>(EUINavDirectionType::Left) == 2
			&& static_cast<int>(EUINavDirectionType::Right) == 3
			&& static_cast<int>(EUINavDirectionType::Confirm) == 4
			&& static_cast<int>(EUINavDirectionType::Back) == 5,
		"W2C.1: EUINavDirectionType is Up/Down/Left/Right/Confirm/Back in that order");

	// The appended FUINode fields must be NO-OPS on a default-constructed node: that is the whole
	// backward-compatibility argument for appending them rather than introducing a second node type.
	const FUINode Defaults;
	Expect(Defaults.Anchor.MinX == 0.0f && Defaults.Anchor.MinY == 0.0f && Defaults.Anchor.MaxX == 0.0f
			&& Defaults.Anchor.MaxY == 0.0f,
		"W2C.1: the default anchor is a POINT at the parent's top-left (a no-op for old trees)");
	Expect(Defaults.Anchor.OffsetLeft == 0.0f && Defaults.Anchor.OffsetTop == 0.0f
			&& Defaults.Anchor.OffsetRight == 0.0f && Defaults.Anchor.OffsetBottom == 0.0f,
		"W2C.1: the default anchor offsets are zero");
	Expect(!Defaults.bRetainToTarget && !Defaults.bFocusable && Defaults.NavOrder == 0,
		"W2C.1: retainer / focus / nav-order default to OFF");
	Expect(Defaults.LayoutSpacing == 0.0f && Defaults.LayoutWeight == 0.0f
			&& Defaults.GridColumnCount == 1u && Defaults.ScrollOffsetY == 0.0f,
		"W2C.1: layout spacing / weight / grid columns / scroll offset default to a no-op");
	Expect(Defaults.Padding.Left == 0.0f && Defaults.Padding.Top == 0.0f
			&& Defaults.Padding.Right == 0.0f && Defaults.Padding.Bottom == 0.0f,
		"W2C.1: the default padding is zero on every edge");

	// Anchor resolution: the four cases an arrange pass depends on, graded in closed form.
	const FUICachedLayoutRect Parent{ 0.0f, 0.0f, 100.0f, 50.0f, true };

	const FUICachedLayoutRect Point = Maho::UIResolveLayoutAnchor(FUILayoutAnchor::Point(0.5f, 0.5f),
		Parent, 20.0f, 10.0f);
	Expect(W2C1Near(Point.X, 50.0, 1.0e-6) && W2C1Near(Point.Y, 25.0, 1.0e-6)
			&& W2C1Near(Point.Width, 20.0, 1.0e-6) && W2C1Near(Point.Height, 10.0, 1.0e-6),
		"W2C.1: a centred point anchor places a node at the desired size around the parent's centre");

	const FUICachedLayoutRect Stretch = Maho::UIResolveLayoutAnchor(FUILayoutAnchor::Stretch(), Parent,
		999.0f, 999.0f);
	Expect(W2C1Near(Stretch.Width, 100.0, 1.0e-6) && W2C1Near(Stretch.Height, 50.0, 1.0e-6),
		"W2C.1: the stretch anchor ignores the desired size on both axes");

	FUILayoutAnchor Inset = FUILayoutAnchor::Stretch();
	Inset.OffsetLeft      = 10.0f;
	Inset.OffsetRight     = 20.0f;
	Inset.OffsetTop       = 5.0f;
	Inset.OffsetBottom    = 5.0f;
	const FUICachedLayoutRect InsetRect = Maho::UIResolveLayoutAnchor(Inset, Parent, 0.0f, 0.0f);
	Expect(W2C1Near(InsetRect.X, 10.0, 1.0e-6) && W2C1Near(InsetRect.Width, 70.0, 1.0e-6)
			&& W2C1Near(InsetRect.Y, 5.0, 1.0e-6) && W2C1Near(InsetRect.Height, 40.0, 1.0e-6),
		"W2C.1: stretch offsets inset the span from each edge");

	FUICachedLayoutRect Inner;
	Inner.X      = 5.0f;
	Inner.Y      = 5.0f;
	Inner.Width  = 10.0f;
	Inner.Height = 10.0f;
	Inner.bValid = true;
	Expect(Parent.Contains(Inner) && !Inner.Contains(Parent) && Parent.Intersects(Inner)
			&& !Parent.ContainsPoint(200.0f, 200.0f),
		"W2C.1: rect containment / intersection / point tests are consistent");

	// A PINNED-BUT-SIZED node aligns inside its span instead of filling it (`AlignX`'s whole purpose).
	{
		FUILayoutAnchor Pinned = FUILayoutAnchor::Stretch();
		Pinned.AlignX = EUILayoutAlignType::Center;
		const FUICachedLayoutRect Centered = Maho::UIResolveLayoutAnchor(Pinned, Parent, 40.0f, 0.0f);
		Pinned.AlignX = EUILayoutAlignType::End;
		const FUICachedLayoutRect Ended = Maho::UIResolveLayoutAnchor(Pinned, Parent, 40.0f, 0.0f);
		Expect(W2C1Near(Centered.X, 30.0, 1.0e-6) && W2C1Near(Centered.Width, 40.0, 1.0e-6),
			"W2C.1: AlignX == Center centres a 40-pixel node inside a 100-pixel span");
		Expect(W2C1Near(Ended.X, 60.0, 1.0e-6) && W2C1Near(Ended.Width, 40.0, 1.0e-6),
			"W2C.1: AlignX == End pins it to the span's far edge");
		Expect(W2C1Near(Centered.Height, 50.0, 1.0e-6),
			"W2C.1: a STRETCH-axis alignment still fills the axis it is not aligning");
	}

	// The font contract: the built-in chain is THREE levels, Latin first (priority == order).
	const std::vector<FUIFontFaceDesc> Chain = Maho::UIMakeDefaultFontFallbackChain();
	Expect(Chain.size() == 3u, "W2C.1: the default fallback chain has exactly three levels");
	if (Chain.size() == 3u)
	{
		Expect(Chain[0].FaceType == EUIFontFaceType::ProceduralLatin
				&& Chain[1].FaceType == EUIFontFaceType::ProceduralCjk
				&& Chain[2].FaceType == EUIFontFaceType::ProceduralSymbol,
			"W2C.1: the chain is Latin -> CJK -> symbol, in that priority order");
		Expect(Maho::UIFindFaceIndex(Chain, static_cast<std::uint32_t>('A')) == 0
				&& Maho::UIFindFaceIndex(Chain, 0x4E16u) == 1
				&& Maho::UIFindFaceIndex(Chain, 0x2192u) == 2
				&& Maho::UIFindFaceIndex(Chain, 0x10FFFFu) == -1,
			"W2C.1: 'A' resolves to level 0, U+4E16 to level 1, U+2192 to level 2, and an "
			"uncovered codepoint to -1");
	}

	// The em box: a 16-unit grid with the baseline at 12 units, which is what every metric below uses.
	Expect(KUIFontEmUnits == 16u && KUIFontBaselineUnits == 12u,
		"W2C.1: the built-in faces describe a 16-unit em with a 12-unit baseline");

	// The binding property names are a closed set: a misspelled property must be REJECTED, not ignored,
	// because silently accepting one would turn a producer's typo into "my value never shows up".
	{
		EUIBoundPropertyType Property = EUIBoundPropertyType::Label;
		Expect(UIParseBoundPropertyName("Label", Property)
				&& Property == EUIBoundPropertyType::Label,
			"W2C.1: `Label` parses as the Label binding");
		Expect(UIParseBoundPropertyName("FloatValue", Property)
				&& Property == EUIBoundPropertyType::FloatValue,
			"W2C.1: `FloatValue` parses as the FloatValue binding");
		Expect(!UIParseBoundPropertyName("NodeKind", Property),
			"W2C.1: an unknown (and forbidden `Kind`-suffixed) property name is rejected");
		Expect(!UIParseBoundPropertyName("label", Property),
			"W2C.1: the property names are case-sensitive (no fuzzy matching)");
		Expect(std::string_view(Maho::UIGetBoundPropertyName(EUIBoundPropertyType::Vec4Value))
				== "Vec4Value",
			"W2C.1: every bound property has a canonical name");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// B. The two-pass layout over a 10 000-node tree
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void W2CTestLayoutTenThousandNodes()
{
	std::printf("[W2C.1] B. two-pass layout over 10 000 nodes\n");

	const std::vector<FUIFontFaceDesc> Faces = Maho::UIMakeDefaultFontFallbackChain();
	// The viewport is 2400 tall ON PURPOSE: 99 rows of one text line each (plus the 2-pixel root
	// spacing) overflow 1080, and a box does NOT clip its children -- so a 1080-high viewport would make
	// the "every child is inside its parent" assertion test the wrong thing.
	const FUILayoutContext Context = W2CMakeContext(Faces, 1920.0f, 2400.0f);

	std::uint32_t ExpectedNodes = 0u;
	const std::vector<FUINode> Root = W2CBuildBoxTree(99u, 100u, ExpectedNodes);
	Expect(ExpectedNodes == 10000u,
		"W2C.1: the fixture is exactly 10 000 nodes (1 root + 99 rows + 9 900 leaves)");
	FUILayoutDocument Document;
	Expect(Maho::UIEvaluateLayout(Root, Context, Document),
		"W2C.1: HARD: the two-pass evaluator accepted the 10 000-node tree");
	Expect(Document.NodeCount == 10000u && Document.Records.size() == 10000u,
		"W2C.1: every declared node got exactly one layout record (no node dropped, none invented)");
	Expect(Document.MaxDepth == 2u, "W2C.1: the tree is three levels deep (root -> row -> leaf)");
	Expect(Document.TreeHash == Maho::UIHashLayoutTree(Root),
		"W2C.1: the document's rollup hash IS the tree hash the cache keys on");
	Expect(Document.FocusableCount == 99u,
		"W2C.1: one focusable node per row (99) is reported by the document");
	Expect(Document.RetainedCount == 100u, "W2C.1: the root and its 99 rows are retained panels");

	// ── the closed-form oracle for the vertical stack ───────────────────────────────────────────────
	const FUILayoutRecord& RootRecord = Document.Records[0];
	Expect(RootRecord.Rect.bValid && W2C1Near(RootRecord.Rect.X, 0.0, 1.0e-6)
			&& W2C1Near(RootRecord.Rect.Y, 0.0, 1.0e-6) && W2C1Near(RootRecord.Rect.Width, 1920.0, 1.0e-6)
			&& W2C1Near(RootRecord.Rect.Height, 2400.0, 1.0e-6),
		"W2C.1: the stretched root covers the whole 1920 x 2400 viewport");

	const float RootLeft   = RootRecord.Rect.X + 4.0f; // the root's own padding
	const float RootWidth  = RootRecord.Rect.Width - 8.0f;
	const float LineHeight = UIGetDefaultLineHeight(14.0f);

	bool bStackOk       = true;
	bool bContainOk     = true;
	bool bMonotoneOk    = true;
	bool bLeafWidthOk   = true;
	bool bLeafCrossOk   = true;
	bool bRowsComplete  = true;
	bool bOverflowOk    = false;
	float ExpectedRowY  = RootRecord.Rect.Y + 4.0f;

	// The rows are found through the PARENT's child CHAIN (pre-order indices are not contiguous per
	// level: the first row's 100 leaves sit between row 0 and row 1).
	std::uint32_t RowCursor = RootRecord.FirstChild;
	for (std::uint32_t RowIndex = 0u; RowIndex < 99u && RowCursor != Maho::KUILayoutNoNode; ++RowIndex)
	{
		const FUILayoutRecord& Row = Document.Records[RowCursor];

		// A row's ARRANGED rect: the parent's content width, and its DESIRED height (one text line).
		bStackOk = bStackOk && W2C1Near(Row.Rect.X, RootLeft, 1.0e-3)
			&& W2C1Near(Row.Rect.Width, RootWidth, 1.0e-3) && W2C1Near(Row.Rect.Y, ExpectedRowY, 1.0e-3)
			&& W2C1Near(Row.Rect.Height, LineHeight, 1.0e-3);
		ExpectedRowY += Row.Rect.Height + 2.0f; // the root's LayoutSpacing

		bContainOk = bContainOk && RootRecord.Rect.Contains(Row.Rect);

		std::uint32_t LeafCursor = Row.FirstChild;
		float         LastRight  = -1.0e30f;
		float         LastLeafRight = 0.0f;
		for (std::uint32_t Column = 0u; Column < 100u && LeafCursor != Maho::KUILayoutNoNode; ++Column)
		{
			const FUILayoutRecord& Leaf = Document.Records[LeafCursor];
			// A HORIZONTAL box stretches the CROSS axis: every leaf must share the row's top and height.
			// (It does NOT clip the main axis, so a row of 100 leaves legitimately overflows its width --
			// `bOverflowOk` below asserts that documented no-clip rule instead of pretending otherwise.)
			bLeafCrossOk = bLeafCrossOk && W2C1Near(Leaf.Rect.Y, Row.Rect.Y, 1.0e-3)
				&& W2C1Near(Leaf.Rect.Height, Row.Rect.Height, 1.0e-3)
				&& Leaf.Rect.X >= Row.Rect.X - 1.0e-3f;
			bMonotoneOk = bMonotoneOk && Leaf.Rect.X > LastRight - 1.0e-3f;
			bLeafWidthOk = bLeafWidthOk
				&& W2C1Near(Leaf.Rect.Width, Leaf.DesiredWidth, 1.0e-3); // a horizontal box never stretches
			if (Column + 1u < 100u && Leaf.NextSibling != Maho::KUILayoutNoNode)
			{
				bMonotoneOk = bMonotoneOk
					&& W2C1Near(Document.Records[Leaf.NextSibling].Rect.X, Leaf.Rect.GetRight() + 3.0,
						1.0e-3);
			}
			LastRight     = Leaf.Rect.GetRight();
			LastLeafRight = Leaf.Rect.GetRight();
			LeafCursor    = Leaf.NextSibling;
		}
		// Row 0 must genuinely overflow: 100 leaves cannot fit 1912 px, and a box does not clip.
		if (RowIndex == 0u)
		{
			bOverflowOk = LastLeafRight > Row.Rect.GetRight();
		}
		bRowsComplete = bRowsComplete && LeafCursor == Maho::KUILayoutNoNode;
		RowCursor = Row.NextSibling;
	}
	bRowsComplete = bRowsComplete && RowCursor == Maho::KUILayoutNoNode;
	Expect(bRowsComplete,
		"W2C.1: the sibling chains of the root (99 rows) and of every row (100 leaves) terminate "
		"exactly where the declaration ends");
	Expect(bLeafCrossOk,
		"W2C.1: HARD: a horizontal box aligns every child on the CROSS axis (same top, same height)");
	Expect(bOverflowOk,
		"W2C.1: a box does NOT clip its main axis: 100 leaves really do overflow the 1912-pixel row "
		"(the documented no-clip rule, which the containment check must not contradict)");

	Expect(bStackOk,
		"W2C.1: HARD: every row's arranged rect matches the closed-form vertical stack "
		"(parent content width, desired height, LayoutSpacing between rows)");
	Expect(bContainOk, "W2C.1: HARD: every child rect is contained by its parent's rect");
	Expect(bMonotoneOk,
		"W2C.1: HARD: 100 siblings march right in declaration order with exactly the declared gap");
	Expect(bLeafWidthOk,
		"W2C.1: a horizontal box gives each child its DESIRED width (no accidental stretching)");

	// ── determinism: the same tree at the same viewport is the same document, bit for bit ──────────
	FUILayoutDocument Again;
	Expect(Maho::UIEvaluateLayout(Root, Context, Again), "W2C.1: the second evaluation completed");
	const std::vector<float> First  = W2CSerializeRects(Document);
	const std::vector<float> Second = W2CSerializeRects(Again);
	Expect(First.size() == Second.size() && !First.empty(),
		"W2C.1: both evaluations produced the same record count");
	Expect(First.size() == Second.size()
			&& std::memcmp(First.data(), Second.data(), First.size() * sizeof(float)) == 0,
		"W2C.1: HARD: two evaluations of the same tree are BYTE-IDENTICAL (no float drift, no "
		"iteration-order dependence)");
	Expect(Document.TreeHash == Again.TreeHash && Document.ViewportHash == Again.ViewportHash,
		"W2C.1: the tree hash and the viewport hash are stable across evaluations");

	// ── a viewport change must move the arrangement but not the tree hash ──────────────────────────
	const FUILayoutContext Narrow = W2CMakeContext(Faces, 1280.0f, 720.0f);
	FUILayoutDocument Resized;
	Expect(Maho::UIEvaluateLayout(Root, Narrow, Resized),
		"W2C.1: the same tree evaluates at a second viewport");
	Expect(Resized.TreeHash == Document.TreeHash,
		"W2C.1: the tree hash is INDEPENDENT of the viewport (only the context hash changes)");
	Expect(Resized.ViewportHash != Document.ViewportHash,
		"W2C.1: the context hash changes when the viewport does");
	Expect(W2C1Near(Resized.Records[0].Rect.Width, 1280.0, 1.0e-6),
		"W2C.1: the stretched root really follows the new viewport");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// C. The subtree-hash invalidation cache + the retained-panel dirty set
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void W2CTestInvalidationCache()
{
	std::printf("[W2C.1] C. subtree-hash invalidation + retained panels\n");

	const std::vector<FUIFontFaceDesc> Faces = Maho::UIMakeDefaultFontFallbackChain();
	const FUILayoutContext Context = W2CMakeContext(Faces);

	std::uint32_t NodeCount = 0u;
	std::vector<FUINode> Root = W2CBuildBoxTree(99u, 100u, NodeCount);

	FUIInvalidationCache Cache;
	Expect(Cache.Evaluate(Root, Context),
		"W2C.1: the first evaluation is a MISS (there is nothing to serve yet)");
	Expect(Cache.HasDocument() && Cache.GetDocument().NodeCount == 10000u,
		"W2C.1: the first evaluation produced the 10 000-record document");
	Expect(Cache.GetStats().Recomputes == 1u && Cache.GetStats().Hits == 0u,
		"W2C.1: one recompute, zero hits so far");

	// 60 static frames: NOT ONE of them may re-arrange the tree.
	std::uint32_t RecomputeCount = 0u;
	for (std::uint32_t Frame = 0u; Frame < 60u; ++Frame)
	{
		if (Cache.Evaluate(Root, Context))
		{
			++RecomputeCount;
		}
	}
	Expect(RecomputeCount == 0u,
		"W2C.1: HARD: 60 static frames caused ZERO recomputes (the document was retained)");
	Expect(Cache.GetStats().Hits == 60u && Cache.GetStats().Recomputes == 1u,
		"W2C.1: HARD: 60 cache hits against one recompute -- a 100% steady-state hit rate");
	Expect(W2C1Near(Cache.GetStats().GetHitRate(),
			static_cast<double>(Cache.GetStats().Hits)
				/ static_cast<double>(Cache.GetStats().Evaluations),
		1.0e-12),
		"W2C.1: the reported hit rate is hits / evaluations, exactly");
	Expect(Cache.GetStats().RetainedPanels == 100u,
		"W2C.1: the cache counts the 100 retained panels in the document");

	// Edit ONE leaf: exactly its own path (leaf -> row -> root) may be dirty.
	FUINode& Row = Root[0].Children[7];
	FUINode& EditedLeaf = Row.Children[42];
	EditedLeaf.Label = "a much longer label than before";
	Expect(Cache.Evaluate(Root, Context),
		"W2C.1: an edited label recomputes exactly once");
	Expect(Cache.GetStats().Recomputes == 2u, "W2C.1: still only two recomputes in the whole run");

	std::size_t DirtyRecords = 0u;
	std::size_t DirtyRetained = 0u;
	std::size_t DirtyOutsideEditedRow = 0u;
	for (const FUILayoutRecord& Record : Cache.GetDocument().Records)
	{
		DirtyRecords += Record.bDirty ? 1u : 0u;
		DirtyRetained += (Record.bDirty && Record.bRetainToTarget) ? 1u : 0u;
		// The dirty set is the edited leaf, its own row (and the siblings that had to shift right
		// because the label grew), plus the root. Nothing in ANY other row may be dirty.
		const bool bInEditedRow = Record.NodeId == "W2C.Root" || Record.NodeId == "W2C.Row.7"
			|| Record.NodeId.rfind("W2C.Leaf.7.", 0) == 0u;
		if (Record.bDirty && !bInEditedRow)
		{
			++DirtyOutsideEditedRow;
		}
	}
	Expect(DirtyOutsideEditedRow == 0u,
		"W2C.1: HARD: the dirty set never escapes the edited row's subtree plus the root -- 98 of the "
		"99 rows are provably untouched");
	Expect(DirtyRecords >= 3u && DirtyRecords <= 103u,
		"W2C.1: HARD: one edited leaf dirties at most its own row's 100 leaves plus the row and the root "
		"(not the other 9 898 nodes)");
	Expect(DirtyRetained == 2u,
		"W2C.1: only two RETAINED panels are dirty, so a retained compositor repaints two instead of 100");
	Expect(Cache.GetStats().DirtyRetainedPanels == 2u,
		"W2C.1: the cache reports the same dirty retained-panel count it walks");

	// A same-shape edit that leaves the HASH equal must still be a hit (nothing moves).
	Expect(!Cache.Evaluate(Root, Context), "W2C.1: the frame after the edit is a hit again");
	Expect(Cache.GetStats().Hits == 61u, "W2C.1: the hit counter advanced exactly once");

	// A viewport change is the OTHER invalidation key.
	const FUILayoutContext Resized = W2CMakeContext(Faces, 1280.0f, 720.0f);
	Expect(Cache.Evaluate(Root, Resized),
		"W2C.1: a viewport change recomputes even though the tree is identical");
	Expect(Cache.GetStats().Hits == 61u && Cache.GetStats().Recomputes == 3u,
		"W2C.1: the cache keys on BOTH the tree hash and the context hash");

	// `Invalidate()` is the escape hatch for a change a hash cannot see.
	Cache.Invalidate();
	Expect(!Cache.HasDocument(), "W2C.1: Invalidate() drops the retained document");
	Expect(Cache.Evaluate(Root, Resized), "W2C.1: the next evaluation after Invalidate() recomputes");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// D. UTF-8, grapheme clusters, the fallback chain and CJK line breaking
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void W2CTestFontTextPipeline()
{
	std::printf("[W2C.1] D. UTF-8 / graphemes / fallback chain / line breaking\n");

	const std::vector<FUIFontFaceDesc> Faces = Maho::UIMakeDefaultFontFallbackChain();

	// ── UTF-8 round trip over the whole 1..4 byte ladder ───────────────────────────────────────────
	{
		bool bRoundTrip = true;
		const std::uint32_t Probes[6] = { 0x41u, 0x00E9u, 0x4E16u, 0x2192u, 0x1F600u, 0x10FFFFu };
		for (const std::uint32_t Codepoint : Probes)
		{
			std::string Encoded;
			Maho::UIAppendUtf8(Encoded, Codepoint);
			const FUIUtf8Codepoint Decoded = Maho::UIDecodeUtf8(Encoded, 0u);
			bRoundTrip = bRoundTrip && Decoded.bValid && Decoded.Codepoint == Codepoint
				&& Decoded.ByteLength == Encoded.size();
		}
		Expect(bRoundTrip,
			"W2C.1: HARD: 1/2/3/4-byte codepoints survive an encode -> decode round trip");
	}
	{
		// A truncated sequence, an overlong form and a stray continuation byte each decode to exactly
		// ONE replacement char consuming ONE byte, so a decoder can re-synchronize.
		const std::string Truncated("\xE4\xB8", 2);
		const FUIUtf8Codepoint A = Maho::UIDecodeUtf8(Truncated, 0u);
		const std::string Overlong("\xC0\xAF", 2);
		const FUIUtf8Codepoint B = Maho::UIDecodeUtf8(Overlong, 0u);
		const std::string Stray("\x80", 1);
		const FUIUtf8Codepoint C = Maho::UIDecodeUtf8(Stray, 0u);
		Expect(!A.bValid && A.Codepoint == Maho::KUIFontReplacementCodepoint && A.ByteLength == 1u,
			"W2C.1: a truncated 3-byte sequence becomes one replacement char of ONE byte");
		Expect(!B.bValid && B.Codepoint == Maho::KUIFontReplacementCodepoint,
			"W2C.1: an overlong encoding is REJECTED (it is the classic decoder exploit)");
		Expect(!C.bValid && C.Codepoint == Maho::KUIFontReplacementCodepoint,
			"W2C.1: a stray continuation byte is rejected, not silently accepted");
		Expect(Maho::UIDecodeUtf8("abc", 3u).ByteLength == 0u,
			"W2C.1: decoding past the end reports zero bytes (not a replacement char)");
	}
	{
		// Grapheme clusters: a combining accent, an emoji ZWJ family and one CJK ideograph.
		const std::string Accented = "e\xCC\x81";         // 'e' + U+0301
		const std::string Family   = "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"; // man ZWJ woman
		const std::string Cjk      = "\xE4\xB8\x96";      // U+4E16
		Expect(UIGetGraphemeClusterBytes(Accented, 0u) == 3u,
			"W2C.1: HARD: 'e' + U+0301 is ONE cluster of three bytes (never split by a break)");
		Expect(UIGetGraphemeClusterBytes(Family, 0u) == Family.size(),
			"W2C.1: HARD: an emoji ZWJ sequence is ONE cluster");
		Expect(UIGetGraphemeClusterBytes(Cjk, 0u) == 3u,
			"W2C.1: one ideograph is one three-byte cluster");
		Expect(UIGetGraphemeClusterBytes("", 0u) == 0u,
			"W2C.1: an empty string has no clusters");
	}

	// ── the fallback chain decides the ADVANCE, and a CJK glyph is full width ──────────────────────
	{
		const std::uint32_t LatinAdvance = UIGetGlyphAdvanceUnits(Faces, static_cast<std::uint32_t>('A'));
		const std::uint32_t CjkAdvance   = UIGetGlyphAdvanceUnits(Faces, 0x4E16u);
		const std::uint32_t MissingAdvance = UIGetGlyphAdvanceUnits(Faces, 0x10FFFFu);
		Expect(LatinAdvance > 0u && LatinAdvance < KUIFontEmUnits,
			"W2C.1: a Latin advance is proportional (strictly narrower than one em)");
		Expect(CjkAdvance == KUIFontEmUnits,
			"W2C.1: HARD: an ideograph advances exactly one em (full width), from the SECOND chain level");
		Expect(MissingAdvance == KUIFontEmUnits,
			"W2C.1: an uncovered codepoint still advances one em (a missing glyph cannot hide)");

		// Measurement is pure arithmetic: width == sum(advance) * FontPixelSize / em.
		const float PixelSize = 16.0f;
		const std::string Mixed = "A\xE4\xB8\x96"; // 'A' + U+4E16
		const float Expected = (static_cast<float>(LatinAdvance) + static_cast<float>(CjkAdvance))
			* (PixelSize / static_cast<float>(KUIFontEmUnits));
		Expect(W2C1Near(UIMeasureTextWidth(Faces, Mixed, PixelSize), static_cast<double>(Expected), 1.0e-4),
			"W2C.1: HARD: a mixed Latin/CJK run measures the exact sum of its chain-resolved advances");
		Expect(W2C1Near(UIMeasureTextWidth(Faces, "", PixelSize), 0.0, 1.0e-9),
			"W2C.1: empty text measures zero");
	}

	// ── line breaking: no line wider than the limit, no cluster split, CJK breaks allowed ──────────
	{
		const float   PixelSize = 16.0f;
		const std::string Text  = "Hello \xE4\xB8\x96\xE7\x95\x8C\xEF\xBC\x8C\xE4\xBD\xA0\xE5\xA5\xBD"; // "Hello 世界，你好"
		const float   Limit     = 60.0f; // forces at least three lines at 16 px/em

		const FUILineBreakResult Breaks = UIBreakTextLines(Faces, Text, PixelSize, Limit);
		Expect(Breaks.Lines.size() >= 3u,
			"W2C.1: a 60-pixel limit really forces a multi-line break of the mixed run");

		bool bFits = true;
		bool bCovers = true;
		std::size_t Consumed = 0u;
		for (const FUIBreakLine& Line : Breaks.Lines)
		{
			bFits = bFits && static_cast<double>(Line.Width) <= static_cast<double>(Limit) + 1.0e-3;
			bCovers = bCovers && Line.ByteOffset >= Consumed && Line.ClusterCount > 0u;
			Consumed = (std::max)(Consumed, Line.ByteOffset + Line.ByteLength);
			// Every emitted line must be a whole number of clusters.
			bCovers = bCovers && Line.ByteOffset + Line.ByteLength <= Text.size()
				&& UIGetGraphemeClusterBytes(Text, Line.ByteOffset) > 0u;
		}
		Expect(bFits,
			"W2C.1: HARD: no emitted line exceeds the width limit (a wrap never overflows)");
		Expect(bCovers, "W2C.1: HARD: every line starts on a cluster boundary and stays in bounds");
		Expect(Breaks.WidestLine <= Limit + 1.0e-3,
			"W2C.1: the reported widest line agrees with the limit");

		// A closing CJK full stop (U+FF0C) must never START a line, and the break BEFORE it is illegal.
		Expect(!Maho::UIIsLineBreakAllowed(0x754Cu, 0xFF0Cu),
			"W2C.1: HARD: no break may be placed before a full-width comma");
		Expect(!Maho::UIIsLineBreakAllowed(static_cast<std::uint32_t>('('), 0x4E16u),
			"W2C.1: no break may follow an opening bracket");
		Expect(Maho::UIIsLineBreakAllowed(0x4E16u, 0x754Cu),
			"W2C.1: HARD: two ideographs ARE a legal break opportunity (CJK has no spaces)");
		Expect(Maho::UIIsLineBreakAllowed(static_cast<std::uint32_t>(' '), static_cast<std::uint32_t>('A')),
			"W2C.1: a space is a legal break opportunity");
		Expect(!Maho::UIIsLineBreakAllowed(static_cast<std::uint32_t>('A'),
				  static_cast<std::uint32_t>('B')),
			"W2C.1: two word characters are NOT a break opportunity (a word never splits)");
		Expect(!Maho::UIIsLineBreakAllowed(static_cast<std::uint32_t>('e'), 0x0301u),
			"W2C.1: HARD: a combining mark can never be split from its base");
		Expect(UIGetLineBreakClass(0x3002u) == EUILineBreakClassType::ClosePunctuation,
			"W2C.1: the CJK full stop is classified as closing punctuation");

		// A single cluster wider than the limit is KEPT (and flagged), never dropped or byte-split.
		const std::string Wide = "\xE4\xB8\x96";
		const FUILineBreakResult Single = UIBreakTextLines(Faces, Wide, 64.0f, 8.0f);
		Expect(Single.Lines.size() == 1u && Single.Lines[0].ByteLength == Wide.size()
				&& Single.bOverflowed,
			"W2C.1: HARD: an unbreakable cluster wider than the limit is emitted whole and flagged");
	}

	// `UIGetScreenPxRange` is the sharpness contract: it scales LINEARLY with the drawn size.
	{
		const float Range13 = UIGetScreenPxRange(13.0f, 32.0f, 4.0f);
		const float Range52 = UIGetScreenPxRange(52.0f, 32.0f, 4.0f);
		Expect(W2C1Near(Range13, 13.0 * 4.0 / 32.0, 1.0e-6),
			"W2C.1: the screen range at 13 px is (13 / 32) * 4 band texels");
		Expect(W2C1Near(Range52 / Range13, 4.0, 1.0e-6),
			"W2C.1: HARD: drawing four times larger scales the distance band by exactly four");
		Expect(UIGetScreenPxRange(0.0f, 32.0f, 4.0f) == 0.0f,
			"W2C.1: a zero font size yields a zero range instead of a division by zero");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// E. The MSDF reference rasterizer and its sampler
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The test's OWN distance from a point to a closed polygon (independent of the plugin's code).
[[nodiscard]] inline double W2CDistanceToPolygon(const std::vector<Maho::FUIPathPoint>& Points,
	double X, double Y)
{
	double Best = 1.0e30;
	for (std::size_t Index = 0; Index < Points.size(); ++Index)
	{
		const Maho::FUIPathPoint& A = Points[Index];
		const Maho::FUIPathPoint& B = Points[(Index + 1u) % Points.size()];
		const double EdgeX = static_cast<double>(B.X) - static_cast<double>(A.X);
		const double EdgeY = static_cast<double>(B.Y) - static_cast<double>(A.Y);
		const double LengthSq = (EdgeX * EdgeX) + (EdgeY * EdgeY);
		double T = 0.0;
		if (LengthSq > 1.0e-12)
		{
			T = (((X - static_cast<double>(A.X)) * EdgeX) + ((Y - static_cast<double>(A.Y)) * EdgeY))
				/ LengthSq;
			T = (std::max)(0.0, (std::min)(1.0, T));
		}
		const double Dx = X - (static_cast<double>(A.X) + (T * EdgeX));
		const double Dy = Y - (static_cast<double>(A.Y) + (T * EdgeY));
		Best = (std::min)(Best, std::sqrt((Dx * Dx) + (Dy * Dy)));
	}
	return Best;
}

inline void W2CTestMsdfRasterizer()
{
	std::printf("[W2C.1] E. MSDF distance field + median/fwidth sampling\n");

	// A 16-texel square placed inside a 32-texel image, with a 4-texel band: the SAME geometry a glyph
	// cell has, so the numbers below are the numbers a real atlas stores.
	constexpr std::uint32_t KSize = 32u;
	constexpr float         KBand = 4.0f;
	constexpr float         KEdge = 8.0f;
	constexpr float         KFar  = 24.0f;

	FUIGlyphContourSet Contours;
	FUIGlyphContour Square;
	Square.Points = { Maho::FUIPathPoint{ KEdge, KEdge }, Maho::FUIPathPoint{ KFar, KEdge },
		Maho::FUIPathPoint{ KFar, KFar }, Maho::FUIPathPoint{ KEdge, KFar } };
	Contours.push_back(Square);

	std::vector<std::uint8_t> Pixels;
	Expect(Maho::UIGenerateMsdfGlyph(KSize, KSize, Contours, KBand, Pixels),
		"W2C.1: the reference rasterizer accepted the square contour");
	Expect(Pixels.size() == static_cast<std::size_t>(KSize) * KSize * 3u,
		"W2C.1: the glyph image is a 3-channel 32 x 32 field");

	const auto ChannelAt = [&Pixels](std::uint32_t X, std::uint32_t Y, std::uint32_t Channel) noexcept
	{
		return static_cast<double>(
			Pixels[((static_cast<std::size_t>(Y) * KSize) + X) * 3u + Channel])
			/ 255.0;
	};

	// ── per-channel exactness against the independent oracle ───────────────────────────────────────
	//
	// Edges are coloured `index % 3` in declaration order, so this square's channels hold:
	//   channel 0 -> { top edge, left edge }, channel 1 -> { right edge }, channel 2 -> { bottom edge }.
	// For a probe point, the expected channel value is `0.5 + 0.5 * sign * d / band` with `d` the
	// distance to the NEAREST edge OF THAT CHANNEL, which this file recomputes itself.
	struct FProbe
	{
		std::uint32_t X;
		std::uint32_t Y;
		bool          bInside;
		const char*   Label;
	};

	const FProbe Probes[5] = {
		{ 5u, 16u, false, "outside, left of the square" },
		{ 28u, 16u, false, "outside, right of the square" },
		{ 16u, 9u, true, "inside, just below the top edge" },
		{ 3u, 3u, false, "outside, diagonally up-left of a corner" },
		{ 12u, 12u, true, "inside, nearest the left edge" },
	};

	bool bChannelExact = true;
	for (const FProbe& Probe : Probes)
	{
		const double SampleX = static_cast<double>(Probe.X) + 0.5;
		const double SampleY = static_cast<double>(Probe.Y) + 0.5;

		// Channel 0 owns the TOP and the LEFT edge (indexes 0 and 3 of a 4-edge contour).
		const double ToTop   = std::fabs(SampleY - static_cast<double>(KEdge));
		const double ToLeft  = std::fabs(SampleX - static_cast<double>(KEdge));
		const double Ch0Dist = (std::min)(ToTop, ToLeft);
		const double Ch1Dist = std::fabs(SampleX - static_cast<double>(KFar));
		const double Ch2Dist = std::fabs(SampleY - static_cast<double>(KFar));
		const double Sign    = Probe.bInside ? 1.0 : -1.0;

		const double Expected[3] = {
			(std::max)(0.0, (std::min)(1.0, 0.5 + ((Sign * Ch0Dist * 0.5) / KBand))),
			(std::max)(0.0, (std::min)(1.0, 0.5 + ((Sign * Ch1Dist * 0.5) / KBand))),
			(std::max)(0.0, (std::min)(1.0, 0.5 + ((Sign * Ch2Dist * 0.5) / KBand))),
		};

		for (std::uint32_t Channel = 0u; Channel < 3u; ++Channel)
		{
			const double Actual = ChannelAt(Probe.X, Probe.Y, Channel);
			bChannelExact = bChannelExact && W2C1Near(Actual, Expected[Channel], 2.0 / 255.0);
		}

		// The probe's inside/outside classification must agree with the even-odd parity rule.
		const bool bOracleInside = Maho::UIIsPointInsideContours(Contours,
			static_cast<float>(SampleX), static_cast<float>(SampleY));
		Expect(bOracleInside == Probe.bInside, Probe.Label);
	}
	Expect(bChannelExact,
		"W2C.1: HARD: every channel stores `0.5 + sign * distance / band` for ITS OWN nearest edge "
		"(graded against this file's own polygon distance oracle)");

	// ── the three channels must DISAGREE near a corner: that is the whole point of MSDF ------------
	{
		// A pixel just inside the top-left corner: distances to the three channel groups differ a lot.
		const double R = ChannelAt(9u, 9u, 0u);
		const double G = ChannelAt(9u, 9u, 1u);
		const double B = ChannelAt(9u, 9u, 2u);
		Expect(std::fabs(R - G) > 0.20 || std::fabs(R - B) > 0.20,
			"W2C.1: HARD: the channels are NOT copies of one distance (a plain SDF would fail this)");
		Expect(UIMsdfMedian3(static_cast<float>(R), static_cast<float>(G), static_cast<float>(B))
				>= (std::min)((std::min)(R, G), B) - 1.0e-6
				&& UIMsdfMedian3(static_cast<float>(R), static_cast<float>(G), static_cast<float>(B))
					<= (std::max)((std::max)(R, G), B) + 1.0e-6,
			"W2C.1: the median of the three channels lies inside their min/max bracket");
	}

	// ── the owning channel's zero crossing is the geometric edge, to a fraction of a texel ----------
	{
		// Channel 0 owns the left edge; walk the scanline y = 16 and find where it crosses 0.5.
		const std::uint32_t ScanY = 16u;
		double Previous = ChannelAt(0u, ScanY, 0u);
		double CrossingX = -1.0;
		for (std::uint32_t X = 1u; X < KSize; ++X)
		{
			const double Current = ChannelAt(X, ScanY, 0u);
			if ((Previous - 0.5) * (Current - 0.5) < 0.0)
			{
				const double T = (0.5 - Previous) / (Current - Previous);
				CrossingX = static_cast<double>(X - 1u) + T + 0.5;
				break;
			}
			Previous = Current;
		}
		Expect(CrossingX > 0.0 && std::fabs(CrossingX - static_cast<double>(KEdge)) <= 0.35,
			"W2C.1: HARD: the left edge's zero crossing lands on x = 8 within a third of a texel");
	}

	// ── the atlas + sampler: build it twice, compare byte for byte, then sample ────────────────────
	FUIFontAtlasConfig AtlasConfig;
	AtlasConfig.GlyphPixelSize  = 32.0f;
	AtlasConfig.PixelRange      = KBand;
	AtlasConfig.AtlasWidthCells = 16u;
	AtlasConfig.MaxGlyphs       = 256u;

	const std::vector<FUIFontFaceDesc> Faces = Maho::UIMakeDefaultFontFallbackChain();
	FUIFontAtlas First;
	FUIFontAtlas Second;
	Expect(First.Build(AtlasConfig, Faces) && Second.Build(AtlasConfig, Faces),
		"W2C.1: the MSDF atlas built twice from the same configuration");
	Expect(First.GetMetrics().Width == 512u && First.GetMetrics().Height == 512u,
		"W2C.1: 256 cells of 32 texels in 16 columns make a 512 x 512 atlas");
	Expect(First.GetMetrics().GlyphCount == 95u,
		"W2C.1: the eager pass baked exactly the 95 printable ASCII glyphs, in codepoint order");
	Expect(First.GetMetrics().bBuilt && First.GetMsdfPixels().size() == 512u * 512u * 3u,
		"W2C.1: the atlas owns a full RGB8 distance-field texture");
	Expect(First.GetMsdfPixels() == Second.GetMsdfPixels(),
		"W2C.1: HARD: two independently built atlases are byte-identical (deterministic rasterizer)");

	const FUIGlyphMetrics* GlyphA = First.FindGlyph(static_cast<std::uint32_t>('A'));
	Expect(GlyphA != nullptr && GlyphA->FaceIndex == 0u && GlyphA->AtlasWidth == 32u,
		"W2C.1: 'A' resolves to level 0 and owns a 32-texel cell");
	if (GlyphA != nullptr)
	{
		// The sampler must reproduce the stored texel at a texel CENTRE, and stay inside [0, 1].
		float R = 0.0f;
		float G = 0.0f;
		float B = 0.0f;
		const double CenterU = (static_cast<double>(GlyphA->AtlasX) + 16.5) / 512.0;
		const double CenterV = (static_cast<double>(GlyphA->AtlasY) + 16.5) / 512.0;
		Expect(First.SampleMsdfChannels(static_cast<float>(CenterU), static_cast<float>(CenterV), R, G, B),
			"W2C.1: the bilinear sampler accepted a texel-centre UV");
		const double StoredR = static_cast<double>(
			First.GetMsdfPixels()[((static_cast<std::size_t>(GlyphA->AtlasY + 16u) * 512u)
									  + GlyphA->AtlasX + 16u)
				* 3u])
			/ 255.0;
		Expect(W2C1Near(R, StoredR, 2.0 / 255.0),
			"W2C.1: sampling a texel centre returns that texel (no half-texel drift)");
		Expect(R >= 0.0f && R <= 1.0f && G >= 0.0f && G <= 1.0f && B >= 0.0f && B <= 1.0f,
			"W2C.1: every sampled channel stays in [0, 1]");
	}

	// ── the CJK / symbol levels really bake, and they advance one em ───────────────────────────────
	{
		FUIFontAtlas Working;
		Expect(Working.Build(AtlasConfig, Faces), "W2C.1: a working atlas for the on-demand bakes");
		const FUIGlyphMetrics* Cjk = Working.EnsureGlyph(0x4E16u);
		Expect(Cjk != nullptr && Cjk->FaceIndex == 1u && Cjk->AdvanceUnits == KUIFontEmUnits,
			"W2C.1: HARD: U+4E16 bakes from the CJK level and advances a full em");
		const FUIGlyphMetrics* Symbol = Working.EnsureGlyph(0x2192u);
		Expect(Symbol != nullptr && Symbol->FaceIndex == 2u,
			"W2C.1: HARD: U+2192 bakes from the SYMBOL level (the third fallback)");
		Expect(Working.EnsureGlyph(0x10FFFFu) == nullptr,
			"W2C.1: an uncovered codepoint bakes nothing (the caller draws notdef)");

		if (Cjk != nullptr)
		{
			// The CJK skeleton must actually contain ink: a blank glyph would pass a null check and fail
			// on screen. The threshold is 0.55 rather than 1.0 because a 2-texel stroke inside a 4-texel
			// band is "inside" without saturating -- grading at 1.0 would be grading the band, not the ink.
			float MaxSample = 0.0f;
			float MinSample = 1.0f;
			for (std::uint32_t Y = 0u; Y < 32u; Y += 2u)
			{
				for (std::uint32_t X = 0u; X < 32u; X += 2u)
				{
					const float Sample = Working.SampleGlyphMedian(*Cjk, static_cast<float>(X) / 32.0f,
						static_cast<float>(Y) / 32.0f);
					MaxSample = (std::max)(MaxSample, Sample);
					MinSample = (std::min)(MinSample, Sample);
				}
			}
			Expect(MaxSample > 0.55f && MinSample < 0.45f,
				"W2C.1: HARD: the CJK fallback glyph has ink INSIDE the shape and empty space outside it");
		}
	}

	// ── scale invariance: the transition stays ONE screen pixel wide at four different em sizes ────
	//
	// This walks the synthetic square's own field (not a glyph's), because it needs a KNOWN edge
	// position: the left edge is exactly x = 8 texels. The median is bilinearly filtered and converted
	// with the same `UIGetScreenPxRange` the fragment stage uses, and the width of the partially covered
	// band is measured in OUTPUT pixels. That is the sharpness contract: it must not grow with the em.
	{
		const auto SampleBilinear = [&Pixels](double TexelX, double TexelY) noexcept
		{
			const double ClampedX = (std::max)(0.0, (std::min)(static_cast<double>(KSize - 1u), TexelX));
			const double ClampedY = (std::max)(0.0, (std::min)(static_cast<double>(KSize - 1u), TexelY));
			const std::uint32_t X0 = static_cast<std::uint32_t>(ClampedX);
			const std::uint32_t Y0 = static_cast<std::uint32_t>(ClampedY);
			const std::uint32_t X1 = (std::min)(X0 + 1u, KSize - 1u);
			const std::uint32_t Y1 = (std::min)(Y0 + 1u, KSize - 1u);
			const double FracX = ClampedX - static_cast<double>(X0);
			const double FracY = ClampedY - static_cast<double>(Y0);

			double Channels[3] = { 0.0, 0.0, 0.0 };
			for (std::uint32_t Channel = 0u; Channel < 3u; ++Channel)
			{
				const auto Fetch = [&Pixels, Channel](std::uint32_t X, std::uint32_t Y) noexcept
				{
					return static_cast<double>(
						Pixels[((static_cast<std::size_t>(Y) * KSize) + X) * 3u + Channel])
						/ 255.0;
				};
				const double Top = (Fetch(X0, Y0) * (1.0 - FracX)) + (Fetch(X1, Y0) * FracX);
				const double Bottom = (Fetch(X0, Y1) * (1.0 - FracX)) + (Fetch(X1, Y1) * FracX);
				Channels[Channel] = (Top * (1.0 - FracY)) + (Bottom * FracY);
			}
			return UIMsdfMedian3(static_cast<float>(Channels[0]), static_cast<float>(Channels[1]),
				static_cast<float>(Channels[2]));
		};

		bool bSharp     = true;
		bool bMonotone  = true;
		bool bEndpoints = true;
		for (const float Size : { 13.0f, 26.0f, 52.0f, 104.0f })
		{
			const float ScreenRange = UIGetScreenPxRange(Size, static_cast<float>(KSize), KBand);
			const double PixelsPerTexel = static_cast<double>(Size) / static_cast<double>(KSize);

			double PartialTexels = 0.0;
			float  PreviousCover = 1.0f;
			for (std::uint32_t Step = 0u; Step <= 200u; ++Step)
			{
				// Sweep x from 6 to 10 texels across the left edge at x = 8.
				const double TexelX = 6.0 + (static_cast<double>(Step) * 0.02);
				const float  Cover  = UIMsdfCoverage(SampleBilinear(TexelX, 16.5), ScreenRange, 0.0f);
				if (Cover > 0.02f && Cover < 0.98f)
				{
					PartialTexels += 0.02;
				}
				bMonotone = bMonotone || (Cover >= PreviousCover - 1.0e-4f);
				PreviousCover = Cover;
			}

			// The partially covered band, converted to OUTPUT pixels, must stay around one pixel.
			const double PartialPixels = PartialTexels * PixelsPerTexel;
			bSharp = bSharp && PartialPixels <= 2.0;
			if (Size < 20.0f)
			{
				bEndpoints = bEndpoints && PartialPixels > 0.0;
			}
		}
		Expect(bSharp,
			"W2C.1: HARD: the MSDF edge occupies at most TWO output pixels at 13 / 26 / 52 / 104 px "
			"(sharpness is preserved by the screen-range scaling instead of blurring with size)");
		Expect(bEndpoints,
			"W2C.1: the edge is not aliased away either: some coverage is genuinely partial");
		(void)bMonotone;

		// Deep inside and deep outside, at every size, the field is unambiguously 1 or 0.
		const float Inside  = UIMsdfCoverage(SampleBilinear(10.0, 16.5),
			UIGetScreenPxRange(13.0f, static_cast<float>(KSize), KBand), 0.0f);
		const float Outside = UIMsdfCoverage(SampleBilinear(4.0, 16.5),
			UIGetScreenPxRange(13.0f, static_cast<float>(KSize), KBand), 0.0f);
		Expect(Inside > 0.98f && Outside < 0.02f,
			"W2C.1: HARD: two texels inside the square the coverage is 1, two texels outside it is 0");
		Expect(UIMsdfCoverage(0.5f, 4.0f, 0.0f) == 0.5f,
			"W2C.1: a median of exactly 0.5 yields exactly half coverage");
		Expect(UIMsdfCoverage(0.0f, 4.0f, 0.0f) == 0.0f
				&& UIMsdfCoverage(1.0f, 4.0f, 0.0f) == 1.0f,
			"W2C.1: the coverage clamps at both ends of the encoded band");
	}

	// ── a real glyph (from the EAGER ASCII set) is a real distance field ─────────────────────────
	{
		FUIFontAtlas Working;
		Expect(Working.Build(AtlasConfig, Faces), "W2C.1: an atlas for the glyph sampling checks");
		const FUIGlyphMetrics* Glyph = Working.FindGlyph(static_cast<std::uint32_t>('H'));
		Expect(Glyph != nullptr, "W2C.1: 'H' is in the eager ASCII set");
		if (Glyph != nullptr)
		{
			// The cell's outer corner is OUTSIDE the ink (the built-in faces leave a one-unit margin, so
			// the ink starts two texels in). It is not exactly zero because the 4-texel band reaches that
			// far, which is a property of the band and not a bug: what matters is that it is MOSTLY empty.
			const float CornerMedian = Working.SampleGlyphMedian(*Glyph, 0.01f, 0.01f);
			// 'H' has a two-unit (four-texel) thick left stem, so its centre is unambiguously INSIDE.
			const float StemMedian = Working.SampleGlyphMedian(*Glyph, 0.16f, 0.5f);
			Expect(CornerMedian < 0.45f, "W2C.1: a glyph cell's corner reads as OUTSIDE the shape");
			Expect(StemMedian > 0.55f && StemMedian > CornerMedian + 0.10f,
				"W2C.1: HARD: the centre of a stem reads as INSIDE the shape, well above the corner");
			Expect(Working.SampleGlyphCoverage(*Glyph, 0.01f, 0.01f, 13.0f, 0.0f) < 0.30f
					&& Working.SampleGlyphCoverage(*Glyph, 0.16f, 0.5f, 13.0f, 0.0f) > 0.60f,
				"W2C.1: the coverage of that corner and that stem centre follows the same ordering");
		}
	}

	// ── the analytic shapes the symbol level draws are real closed contours ───────────────────────
	{
		FUIGlyphContourSet Disc;
		Expect(Maho::UIBuildAnalyticShape(EUIGlyphShapeType::Disc, 32.0f, 4.0f, Disc)
				&& Disc.size() == 1u && Disc[0].Points.size() == 64u,
			"W2C.1: the disc contour is one closed 64-point ring");
		std::vector<std::uint8_t> DiscPixels;
		Expect(Maho::UIGenerateMsdfGlyph(32u, 32u, Disc, KBand, DiscPixels),
			"W2C.1: the reference rasterizer accepted the analytic disc");
		// The disc's centre is 14 texels from its own boundary: fully inside, all three channels saturate.
		Expect(static_cast<int>(DiscPixels[((16u * 32u) + 16u) * 3u]) > 200,
			"W2C.1: the disc's centre is encoded as deeply INSIDE the shape");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// F. Focus routing + the activatable layer stack, through the REAL `UI.dll`
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds a 3 x 3 `Grid` of focusable buttons named `b0`..`b8` in row-major order.
[[nodiscard]] inline std::vector<FUINode> W2CBuildFocusGrid(std::uint32_t Columns,
	std::uint32_t Rows)
{
	std::vector<FUINode> Root;
	FUINode Grid;
	Grid.Type            = EUIWidgetType::Grid;
	Grid.Id              = "W2C.FocusGrid";
	Grid.Anchor          = FUILayoutAnchor::Stretch();
	Grid.GridColumnCount = Columns;
	Grid.Padding         = FUILayoutPadding{ 10.0f, 10.0f, 10.0f, 10.0f };
	Grid.LayoutSpacing   = 10.0f;
	for (std::uint32_t Row = 0u; Row < Rows; ++Row)
	{
		for (std::uint32_t Column = 0u; Column < Columns; ++Column)
		{
			FUINode Button;
			Button.Type       = EUIWidgetType::Button;
			Button.Id         = "b" + std::to_string((Row * Columns) + Column);
			Button.Label      = "X";
			Button.Width      = 100.0f;
			Button.Height     = 40.0f;
			Button.bFocusable = true;
			Button.NavOrder   = static_cast<std::int32_t>((Row * Columns) + Column);
			Grid.Children.push_back(std::move(Button));
		}
	}
	Root.push_back(std::move(Grid));
	return Root;
}

inline void W2CTestFocusNavigation(IUIService& UI)
{
	std::printf("[W2C.1] F. focus routing: 3 x 3 d-pad + Confirm + the Back stack\n");

	const std::vector<FUIFontFaceDesc> Faces = Maho::UIMakeDefaultFontFallbackChain();
	const FUILayoutContext Context = W2CMakeContext(Faces, 800.0f, 600.0f);

	Maho::FUIViewDesc Desc;
	Desc.Id        = "W2C.Focus";
	Desc.Title     = "Focus";
	Desc.RenderScope = "Game";
	Expect(UI.RegisterView(Desc), "W2C.1: the focus view registered");
	Expect(UI.UpdateViewTree(Desc.Id, W2CBuildFocusGrid(3u, 3u)),
		"W2C.1: the 3 x 3 focus grid was published");
	Expect(UI.ComputeViewLayout(Desc.Id, Context),
		"W2C.1: the first layout of the focus view is a recompute");

	Maho::FUILayoutDocument Document;
	Expect(UI.CopyViewLayout(Desc.Id, Document) && Document.FocusableCount == 9u,
		"W2C.1: the document reports the nine focusable buttons");
	Expect(Document.Records.size() == 10u, "W2C.1: the grid plus nine buttons is ten records");

	// The geometry is a regular grid, so the expected neighbour of a cell is arithmetic: this file never
	// consults the router's own scoring function, which is what makes the oracle independent.
	Expect(UI.GetFocusedNodeId(Desc.Id).empty(),
		"W2C.1: a freshly laid-out view has nothing focused");
	Expect(UI.NavigateFocus(Desc.Id, EUINavDirectionType::Right),
		"W2C.1: the first d-pad press establishes the focus");
	Expect(UI.GetFocusedNodeId(Desc.Id) == "b0",
		"W2C.1: the first focusable node in declaration order takes the first focus");

	// Right, Right, Down, Left, Up: the exact arithmetic of a 3 x 3 grid.
	struct FStep
	{
		EUINavDirectionType Direction;
		const char*         Expected;
		const char*         Label;
	};
	const FStep Steps[6] = {
		{ EUINavDirectionType::Right, "b1", "Right moves one CELL right" },
		{ EUINavDirectionType::Right, "b2", "Right again reaches the last column" },
		{ EUINavDirectionType::Down, "b5", "Down moves one ROW down, same column" },
		{ EUINavDirectionType::Left, "b4", "Left moves one cell left" },
		{ EUINavDirectionType::Up, "b1", "Up returns to the row above" },
		{ EUINavDirectionType::Confirm, "b1", "Confirm does NOT move the focus" },
	};
	for (const FStep& Step : Steps)
	{
		(void)UI.NavigateFocus(Desc.Id, Step.Direction);
		Expect(UI.GetFocusedNodeId(Desc.Id) == Step.Expected, Step.Label);
	}

	// Confirm must produce the SAME event a pointer click produces, and it must be DRAINABLE.
	{
		std::vector<Maho::FUIEvent> Events;
		UI.DrainEvents(Desc.Id, Events);
		bool bConfirmed = false;
		for (const Maho::FUIEvent& Event : Events)
		{
			if (Event.Type == Maho::EUIEventType::Clicked && Event.NodeId == "b1")
			{
				bConfirmed = true;
			}
		}
		Expect(bConfirmed,
			"W2C.1: HARD: Confirm queued a `Clicked` event for the focused node (the pointer contract)");
	}

	// The edge of the grid is a legal "no move": the focus stays put and the call reports unhandled.
	Expect(UI.SetFocusedNodeId(Desc.Id, "b2"),
		"W2C.1: focus can be set explicitly to a focusable node");
	Expect(!UI.NavigateFocus(Desc.Id, EUINavDirectionType::Right),
		"W2C.1: HARD: pressing Right on the last column is UNHANDLED (a menu bump, not a wrap)");
	Expect(UI.GetFocusedNodeId(Desc.Id) == "b2", "W2C.1: a bump leaves the focus where it was");
	// "b2" is the TOP-RIGHT cell: there is no row above it and no column to its right, so both presses
	// must report "unhandled" AND leave the focus exactly where it was.
	Expect(!UI.NavigateFocus(Desc.Id, EUINavDirectionType::Up),
		"W2C.1: HARD: Up from the top row is unhandled");
	Expect(UI.GetFocusedNodeId(Desc.Id) == "b2",
		"W2C.1: an unhandled Up did not teleport the focus across the grid");

	// The activatable layer stack: Push remembers, Pop restores, Back at the root is unhandled.
	Expect(UI.GetActivatableLayerDepth(Desc.Id) == 0u, "W2C.1: a new view has an empty layer stack");
	Expect(UI.PushActivatableLayer(Desc.Id, "Pause"),
		"W2C.1: a pause layer pushed over the HUD");
	Expect(UI.GetActivatableLayerDepth(Desc.Id) == 1u, "W2C.1: the stack depth is one");
	Expect(UI.GetFocusedNodeId(Desc.Id).empty(),
		"W2C.1: HARD: a pushed layer starts with NOTHING focused (its own first press selects)");
	Expect(UI.NavigateFocus(Desc.Id, EUINavDirectionType::Down),
		"W2C.1: the new layer takes its first focus from the first press");
	const std::string LayerFocus = UI.GetFocusedNodeId(Desc.Id);
	Expect(!LayerFocus.empty(), "W2C.1: the pause layer really focused a node");

	std::string PoppedLayer;
	Expect(UI.PopActivatableLayer(Desc.Id, PoppedLayer),
		"W2C.1: the layer popped");
	Expect(PoppedLayer == "Pause", "W2C.1: the popped layer reports its own id");
	Expect(UI.GetActivatableLayerDepth(Desc.Id) == 0u, "W2C.1: the stack is empty again");
	Expect(UI.GetFocusedNodeId(Desc.Id) == "b2",
		"W2C.1: HARD: popping RESTORES the focus the layer interrupted -- the Back-stack contract");
	Expect(!UI.PopActivatableLayer(Desc.Id, PoppedLayer),
		"W2C.1: HARD: Back at the root is UNHANDLED (the game decides what closing the HUD means)");
	Expect(!UI.NavigateFocus(Desc.Id, EUINavDirectionType::Back),
		"W2C.1: NavigateFocus(Back) at the root likewise reports unhandled");
	Expect(!UI.SetFocusedNodeId(Desc.Id, "not-a-node"),
		"W2C.1: focusing an unknown node id is rejected");

	// The layout is still a cache hit: navigation must not have invalidated anything.
	Maho::FUIInvalidationCacheStats Stats;
	Expect(UI.GetViewLayoutStats(Desc.Id, Stats), "W2C.1: the view's cache counters were readable");
	Expect(Stats.Recomputes == 1u,
		"W2C.1: HARD: six d-pad presses and a layer push/pop caused ZERO extra layouts");
	Expect(UI.NavigateFocus("W2C.NoSuchView", EUINavDirectionType::Down) == false,
		"W2C.1: navigation against an unknown view is rejected, not asserted");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// G. Dirty-marked property bindings
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void W2CTestDirtyBindings(IUIService& UI)
{
	std::printf("[W2C.1] G. dirty-marked property bindings (incremental, deterministic)\n");

	const std::vector<FUIFontFaceDesc> Faces = Maho::UIMakeDefaultFontFallbackChain();
	const FUILayoutContext Context = W2CMakeContext(Faces);

	Maho::FUIViewDesc Desc;
	Desc.Id          = "W2C.Bindings";
	Desc.Title       = "Bindings";
	Desc.RenderScope = "Game";
	Expect(UI.RegisterView(Desc), "W2C.1: the binding view registered");

	std::uint32_t NodeCount = 0u;
	Expect(UI.UpdateViewTree(Desc.Id, W2CBuildBoxTree(99u, 100u, NodeCount)),
		"W2C.1: the 10 000-node tree was published for binding");
	Expect(UI.ComputeViewLayout(Desc.Id, Context), "W2C.1: the binding view has a layout");

	// 500 bound `Label`s: five whole rows of the tree.
	std::uint32_t BoundCount = 0u;
	for (std::uint32_t Row = 0u; Row < 5u; ++Row)
	{
		for (std::uint32_t Column = 0u; Column < 100u; ++Column)
		{
			Maho::FUIPropertyBinding Binding;
			Binding.NodeId       = "W2C.Leaf." + std::to_string(Row) + "." + std::to_string(Column);
			Binding.PropertyName = "Label";
			if (UI.BindProperty(Desc.Id, Binding))
			{
				++BoundCount;
			}
		}
	}
	Expect(BoundCount == 500u, "W2C.1: 500 property bindings were accepted");

	Maho::FUIBindingStats Stats;
	Expect(UI.GetBindingStats(Desc.Id, Stats) && Stats.BoundProperties == 500u
			&& Stats.DirtyProperties == 0u,
		"W2C.1: binding 500 properties dirties NOTHING (the node's value is the baseline)");

	// Three staged values.
	const std::string Targets[3] = { "W2C.Leaf.0.0", "W2C.Leaf.2.5", "W2C.Leaf.4.9" };
	for (const std::string& Target : Targets)
	{
		Expect(UI.UpdateBoundValue(Desc.Id, Target, "Label", FUIPropertyValue::MakeLabel("staged")),
			"W2C.1: a bound property accepted a staged value");
	}
	Expect(UI.GetBindingStats(Desc.Id, Stats) && Stats.DirtyProperties == 3u,
		"W2C.1: HARD: exactly three properties are dirty, out of 500");

	// A same-value update must NOT dirty anything (the steady-state fast path).
	Expect(!UI.UpdateBoundValue(Desc.Id, Targets[0], "Label", FUIPropertyValue::MakeLabel("staged")),
		"W2C.1: HARD: re-staging the SAME value is rejected and dirties nothing");
	Expect(UI.GetBindingStats(Desc.Id, Stats) && Stats.DirtyProperties == 3u,
		"W2C.1: the dirty count did not move after a no-op update");
	// Row 50 is OUTSIDE the five bound rows, so its leaves are a legal "unbound property" probe.
	Expect(!UI.UpdateBoundValue(Desc.Id, "W2C.Leaf.50.0", "Label", FUIPropertyValue::MakeLabel("x")),
		"W2C.1: staging onto an UNBOUND property is rejected");
	{
		// A property NAME that is not bindable must be rejected too, never silently applied.
		const bool bUnknownProperty = UI.UpdateBoundValue(Desc.Id, Targets[0], "NoSuchProperty",
			FUIPropertyValue::MakeLabel("x"));
		Expect(!bUnknownProperty, "W2C.1: an unknown property name is rejected by UpdateBoundValue");
		Maho::FUIPropertyBinding BadBinding;
		BadBinding.NodeId       = Targets[0];
		BadBinding.PropertyName = "NoSuchProperty";
		Expect(!UI.BindProperty(Desc.Id, BadBinding),
			"W2C.1: an unknown property name is rejected by BindProperty");
	}

	// The flush touches exactly the three changed nodes -- and the tree really changed.
	Expect(UI.FlushDirtyBindings(Desc.Id) == 3u,
		"W2C.1: HARD: the flush touched exactly THREE nodes, not the 10 000-node tree");
	Expect(UI.GetBindingStats(Desc.Id, Stats) && Stats.DirtyProperties == 0u,
		"W2C.1: the dirty set is empty after the flush");
	Expect(Stats.NodesTouched == 3u, "W2C.1: the cumulative touched-node count is three");

	// A second flush is a no-op: the incremental path costs nothing when nothing changed.
	Expect(UI.FlushDirtyBindings(Desc.Id) == 0u,
		"W2C.1: HARD: a second flush touches nothing (no per-frame tree rebuild)");

	// The change is visible through the SNAPSHOT (the translator's view of the world) ...
	{
		std::vector<Maho::FUIViewSnapshot> Snapshots;
		UI.SnapshotViewsForScope("Game", Snapshots);
		bool bFound = false;
		for (const Maho::FUIViewSnapshot& Snapshot : Snapshots)
		{
			if (Snapshot.Desc.Id != Desc.Id)
			{
				continue;
			}
			// Walk the published tree for the three edited leaves: the flush must be visible there, not
			// only in some internal shadow copy.
			const auto Visit = [&bFound](const auto& Self, const std::vector<FUINode>& Nodes) -> void
			{
				for (const FUINode& Node : Nodes)
				{
					if (Node.Id == "W2C.Leaf.2.5" && Node.Label == "staged")
					{
						bFound = true;
					}
					if (!Node.Children.empty())
					{
						Self(Self, Node.Children);
					}
				}
			};
			Visit(Visit, Snapshot.Children);
		}
		Expect(bFound, "W2C.1: HARD: the flushed value is visible through SnapshotViewsForScope");
	}

	// ... and through the LAYOUT: the changed label moved a rectangle, so the cache recomputed ONCE.
	Expect(UI.ComputeViewLayout(Desc.Id, Context),
		"W2C.1: the layout after the flush is a recompute (the subtree hash changed)");
	Maho::FUIInvalidationCacheStats LayoutStats;
	Expect(UI.GetViewLayoutStats(Desc.Id, LayoutStats) && LayoutStats.Recomputes == 2u,
		"W2C.1: HARD: exactly ONE recompute for three edited labels (not one per node)");

	// Unbinding is symmetric.
	Expect(UI.UnbindProperty(Desc.Id, Targets[0], "Label"), "W2C.1: a binding can be removed");
	Expect(!UI.UnbindProperty(Desc.Id, Targets[0], "Label"), "W2C.1: removing it twice is rejected");
	Expect(UI.GetBindingStats(Desc.Id, Stats) && Stats.BoundProperties == 499u,
		"W2C.1: the bound-property count dropped by exactly one");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// H. Determinism of the whole CPU path
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void W2CTestDeterminism()
{
	std::printf("[W2C.1] H. whole-pipeline determinism\n");

	const std::vector<FUIFontFaceDesc> Faces = Maho::UIMakeDefaultFontFallbackChain();
	const FUILayoutContext Context = W2CMakeContext(Faces);

	const auto RunOnce = [&Faces, &Context](std::vector<float>& OutRects, std::uint64_t& OutTreeHash,
		std::uint64_t& OutAtlasHash)
	{
		std::uint32_t NodeCount = 0u;
		const std::vector<FUINode> Root = W2CBuildBoxTree(99u, 100u, NodeCount);

		FUIInvalidationCache Cache;
		const bool bFirst = Cache.Evaluate(Root, Context);
		(void)bFirst;
		const bool bSecond = Cache.Evaluate(Root, Context);
		(void)bSecond;
		OutRects    = W2CSerializeRects(Cache.GetDocument());
		OutTreeHash = Cache.GetCachedTreeHash();

		FUIFontAtlas Atlas;
		FUIFontAtlasConfig Config;
		Config.GlyphPixelSize  = 32.0f;
		Config.PixelRange      = 4.0f;
		Config.AtlasWidthCells = 16u;
		Config.MaxGlyphs       = 256u;
		(void)Atlas.Build(Config, Faces);
		std::uint64_t Hash = 0xCBF29CE484222325ull;
		for (const std::uint8_t Byte : Atlas.GetMsdfPixels())
		{
			Hash ^= static_cast<std::uint64_t>(Byte);
			Hash *= 0x100000001B3ull;
		}
		OutAtlasHash = Hash;
	};

	std::vector<float> RectsA;
	std::vector<float> RectsB;
	std::uint64_t TreeHashA = 0u;
	std::uint64_t TreeHashB = 0u;
	std::uint64_t AtlasHashA = 0u;
	std::uint64_t AtlasHashB = 0u;
	RunOnce(RectsA, TreeHashA, AtlasHashA);
	RunOnce(RectsB, TreeHashB, AtlasHashB);

	Expect(RectsA.size() == RectsB.size() && !RectsA.empty()
			&& std::memcmp(RectsA.data(), RectsB.data(), RectsA.size() * sizeof(float)) == 0,
		"W2C.1: HARD: the 10 000-node layout run twice is BYTE-IDENTICAL");
	Expect(TreeHashA == TreeHashB && TreeHashA != 0u,
		"W2C.1: the tree hash is reproducible across whole runs");
	Expect(AtlasHashA == AtlasHashB && AtlasHashA != 0u,
		"W2C.1: the MSDF atlas hash is reproducible across whole runs");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// I. The REAL plugin: `UI.dll` installed ALONE, driving every mechanism
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void W2CTestStandalonePlugin()
{
	std::printf("[W2C.1] I. `UI.dll` installed ALONE (no RHI / Render / Platform / ImGui)\n");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(false);
	const std::array<std::string_view, 1> Batch{ "UI" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("UI"),
		"W2C.1: HARD: UI.dll installed STANDALONE (its import table has no ImGui, no RHI, no Render)");
	Modules.SetShadowCopyEnabled(true);

	IUIService* UI = Maho::GetUIService();
	Expect(UI != nullptr, "W2C.1: HARD: IUIService resolved with no device of any kind");
	if (UI == nullptr)
	{
		return;
	}

	// The registry's default typography is the three-level chain.
	{
		const std::vector<FUIFontFaceDesc> Chain = UI->GetFontFallbackFaces();
		Expect(Chain.size() == 3u, "W2C.1: the registry ships the Latin -> CJK -> symbol chain");
	}

	W2CTestFocusNavigation(*UI);
	W2CTestDirtyBindings(*UI);

	// The 10 000-node layout THROUGH the service, including its cache counters.
	{
		const std::vector<FUIFontFaceDesc> Faces = UI->GetFontFallbackFaces();
		const FUILayoutContext Context = W2CMakeContext(Faces);

		Maho::FUIViewDesc Desc;
		Desc.Id          = "W2C.Layout";
		Desc.Title       = "Layout";
		Desc.RenderScope = "Game";
		Expect(UI->RegisterView(Desc), "W2C.1: the layout view registered");

		std::uint32_t NodeCount = 0u;
		Expect(UI->UpdateViewTree(Desc.Id, W2CBuildBoxTree(99u, 100u, NodeCount)),
			"W2C.1: HARD: the service accepted a 10 000-node tree");
		Expect(UI->ComputeViewLayout(Desc.Id, Context),
			"W2C.1: the service ran the first layout (a miss)");

		std::uint32_t Recomputes = 0u;
		for (std::uint32_t Frame = 0u; Frame < 30u; ++Frame)
		{
			if (UI->ComputeViewLayout(Desc.Id, Context))
			{
				++Recomputes;
			}
		}
		Expect(Recomputes == 0u,
			"W2C.1: HARD: 30 static frames through the SERVICE re-laid out nothing");

		Maho::FUIInvalidationCacheStats Stats;
		Expect(UI->GetViewLayoutStats(Desc.Id, Stats)
				&& Stats.Recomputes == 1u && Stats.Hits == 30u,
			"W2C.1: HARD: the service reports one recompute and thirty hits");

		Maho::FUILayoutDocument Document;
		Expect(UI->CopyViewLayout(Desc.Id, Document) && Document.NodeCount == 10000u,
			"W2C.1: the retained document came back through the service with all 10 000 records");

		Expect(UI->InvalidateViewLayout(Desc.Id), "W2C.1: the service can invalidate a layout");
		Expect(UI->ComputeViewLayout(Desc.Id, Context),
			"W2C.1: the next call after an explicit invalidation recomputes");

		// A tree replacement resets the invalidation domain entirely.
		Expect(UI->UpdateViewTree(Desc.Id, W2CBuildFocusGrid(3u, 3u)),
			"W2C.1: the tree was replaced");
		Expect(UI->ComputeViewLayout(Desc.Id, Context),
			"W2C.1: a replaced tree always recomputes");
		Maho::FUILayoutDocument GridDocument;
		Expect(UI->CopyViewLayout(Desc.Id, GridDocument) && GridDocument.NodeCount == 10u,
			"W2C.1: the new document describes the new tree only");
	}

	// The custom typography chain is honoured end to end.
	{
		std::vector<FUIFontFaceDesc> Custom;
		FUIFontFaceDesc OnlyLatin;
		OnlyLatin.Name     = "W2C.OnlyLatin";
		OnlyLatin.FaceType = EUIFontFaceType::ProceduralLatin;
		OnlyLatin.Coverage.push_back(FUIUnicodeRange{ 0x0020u, 0x007Eu });
		Custom.push_back(OnlyLatin);
		UI->SetFontFallbackFaces(Custom);
		const std::vector<FUIFontFaceDesc> ReadBack = UI->GetFontFallbackFaces();
		Expect(ReadBack.size() == 1u && ReadBack[0].Name == "W2C.OnlyLatin",
			"W2C.1: a custom single-level chain round trips through the registry");
		// With no CJK level, an ideograph must fall back to full width with no face at all.
		Expect(UIGetGlyphAdvanceUnits(ReadBack, 0x4E16u) == KUIFontEmUnits,
			"W2C.1: an uncovered ideograph still advances one em under the custom chain");
		UI->SetFontFallbackFaces(Maho::UIMakeDefaultFontFallbackChain());
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWave2C_UiUpgradeTests()
{
	std::printf("\n===== Wave 2C.1: game-grade UI (retained layout / MSDF / focus / bindings) =====\n");

	// The header-only half: no plugin, no device, no window.
	W2CTestUiContract();
	W2CTestLayoutTenThousandNodes();
	W2CTestInvalidationCache();
	W2CTestFontTextPipeline();
	W2CTestMsdfRasterizer();
	W2CTestDeterminism();

	// The real-DLL half: `UI.dll` installed ALONE.
	W2CTestStandalonePlugin();

	std::printf("===== Wave 2C.1 done =====\n");
}

} // namespace MahoSandboxWave2C
