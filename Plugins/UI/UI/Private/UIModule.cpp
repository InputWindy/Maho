/// @file
/// @brief Anonymous `UI.dll`: the THREAD-SAFE declarative UI registry behind `IUIService`, now including
///        the Wave 2C.1 retained-layout cache, the geometric focus router with its activatable layer
///        stack, and the dirty-marked property binding table.
///
/// Design constraints (M3 architecture red lines, unchanged by Wave 2C.1):
///   - ZERO `<imgui.h>` and ZERO `Delegate`: this module never draws and never multicasts. A producer
///     declares a value tree (`std::vector<FUINode>`), the translation layer (`UIFeature.dll`) takes a
///     snapshot and queues `FUIEvent`s back, and the owner drains them.
///   - No window, no GPU, no device: `UI.dll` installs happily in a CLI / server / headless process.
///     The only GPU-shaped value it touches is the 8-byte `FRHITextureHandle`, which it merely carries.
///   - Lock discipline: ONE `std::shared_mutex` guards the view table; mutation takes the exclusive
///     lock, `SnapshotViewsForScope` / `GetViewCount` take the shared lock. Every mutating reader (a
///     layout pass, a focus move, a binding flush) runs under that same exclusive lock, so a snapshot
///     can never observe a half-flushed tree.
///   - The new mechanisms are the HEADER-ONLY value classes from `UI/IUI.h`
///     (`FUIInvalidationCache` / `FUIFocusRouter` / `UIApplyBoundProperty`): this file only owns them,
///     which is what keeps the algorithms testable with no plugin loaded at all.

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <UI/IUI.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

/// @brief Per-view backlog ceiling: a producer that never drains cannot grow the registry forever.
inline constexpr std::size_t KMaxQueuedEventsPerView = 4096;

/// @brief One staged (or already applied) property binding of one view.
///
/// `Staged` is what `UpdateBoundValue` last accepted; `Applied` is what the tree currently holds. They
/// differ only while the entry is DIRTY, which is precisely the "flush touches only what changed"
/// contract: a staged value that equals the applied one never becomes dirty at all.
struct FBindingEntry
{
	Maho::FUIPropertyBinding Binding;
	Maho::FUIPropertyValue   Staged;
	Maho::FUIPropertyValue   Applied;
	bool                     bDirty = false;
};

/// @brief One activatable layer (a pause menu pushed over a HUD): the focus it interrupted.
struct FLayerEntry
{
	std::string LayerId;
	std::string FocusWhenPushed;
};

/// @brief One registered view: its descriptor, its tree and everything Wave 2C.1 retains for it.
struct FViewEntry
{
	Maho::FUIViewDesc    Desc;
	std::vector<Maho::FUINode> Children;

	// ── Wave 2C.1 retention state ─────────────────────────────────────────────────────────────────
	Maho::FUIInvalidationCache           LayoutCache;
	Maho::FUILayoutContext               LayoutContext;
	/// @brief The RUN-owned copy of the face chain the layout measures with (no borrowed pointer).
	std::vector<Maho::FUIFontFaceDesc>   LayoutFaces;
	Maho::FUIFocusRouter                 Router;
	std::vector<FLayerEntry>             Layers;
	/// @brief Bindings, keyed by `NodeId\x1FProperty`: a `std::map` keeps the flush order canonical.
	std::map<std::string, FBindingEntry> Bindings;
	std::uint64_t                        FlushCount   = 0u;
	std::uint64_t                        NodesTouched = 0u;
};

/// @brief Builds the `(NodeId, PropertyName)` binding key (unit separator: never inside a declared id).
[[nodiscard]] std::string MakeBindingKey(std::string_view NodeId, std::string_view PropertyName)
{
	std::string Key;
	Key.reserve(NodeId.size() + PropertyName.size() + 1u);
	Key.append(NodeId);
	Key.push_back('\x1F');
	Key.append(PropertyName);
	return Key;
}

/// @brief Equality of two staged values of the same type (a same-value update is NOT dirty).
[[nodiscard]] bool ArePropertyValuesEqual(const Maho::FUIPropertyValue& Left,
	const Maho::FUIPropertyValue& Right) noexcept
{
	if (Left.Type != Right.Type)
	{
		return false;
	}
	switch (Left.Type)
	{
	case Maho::EUIBoundPropertyType::Label:
	case Maho::EUIBoundPropertyType::TextValue:
		return Left.StringValue == Right.StringValue;
	case Maho::EUIBoundPropertyType::FloatValue:
		return Left.FloatValue == Right.FloatValue;
	case Maho::EUIBoundPropertyType::BoolValue:
		return Left.BoolValue == Right.BoolValue;
	case Maho::EUIBoundPropertyType::Vec3Value:
		return Left.Vec3Value.X == Right.Vec3Value.X && Left.Vec3Value.Y == Right.Vec3Value.Y
			&& Left.Vec3Value.Z == Right.Vec3Value.Z;
	case Maho::EUIBoundPropertyType::Vec4Value:
		return Left.Vec4Value.X == Right.Vec4Value.X && Left.Vec4Value.Y == Right.Vec4Value.Y
			&& Left.Vec4Value.Z == Right.Vec4Value.Z && Left.Vec4Value.W == Right.Vec4Value.W;
	default:
		return false;
	}
}

/// @brief The anonymous `UI` module: `IModule` + `IUIService`.
class FUIModule final : public Maho::IModule, public Maho::IUIService
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IUIService (the original, frozen surface) ─────────────────────────────────────────

	bool RegisterView(const Maho::FUIViewDesc& Desc) override;
	bool UnregisterView(std::string_view ViewId) override;
	bool SetViewVisible(std::string_view ViewId, bool bVisible) override;
	bool UpdateViewTree(std::string_view ViewId, std::vector<Maho::FUINode> Children) override;

	void PushEvent(Maho::FUIEvent Event) override;
	void DrainEvents(std::string_view ViewId, std::vector<Maho::FUIEvent>& OutEvents) override;

	void SnapshotViewsForScope(std::string_view RenderScope,
		std::vector<Maho::FUIViewSnapshot>& OutViews) const override;

	[[nodiscard]] std::size_t GetViewCount() const noexcept override;

	// ── IUIService (Wave 2C.1, appended) ──────────────────────────────────────────────────

	bool ComputeViewLayout(std::string_view ViewId, const Maho::FUILayoutContext& Context) override;
	[[nodiscard]] bool CopyViewLayout(std::string_view ViewId,
		Maho::FUILayoutDocument& OutLayout) const override;
	[[nodiscard]] bool GetViewLayoutStats(std::string_view ViewId,
		Maho::FUIInvalidationCacheStats& OutStats) const override;
	bool InvalidateViewLayout(std::string_view ViewId) override;

	bool PushActivatableLayer(std::string_view ViewId, std::string_view LayerId) override;
	bool PopActivatableLayer(std::string_view ViewId, std::string& OutLayerId) override;
	[[nodiscard]] std::size_t GetActivatableLayerDepth(std::string_view ViewId) const override;
	bool NavigateFocus(std::string_view ViewId, Maho::EUINavDirectionType Direction) override;
	[[nodiscard]] std::string GetFocusedNodeId(std::string_view ViewId) const override;
	bool SetFocusedNodeId(std::string_view ViewId, std::string_view NodeId) override;

	bool BindProperty(std::string_view ViewId, const Maho::FUIPropertyBinding& Binding) override;
	bool UnbindProperty(std::string_view ViewId, std::string_view NodeId,
		std::string_view PropertyName) override;
	bool UpdateBoundValue(std::string_view ViewId, std::string_view NodeId,
		std::string_view PropertyName, const Maho::FUIPropertyValue& Value) override;
	std::size_t FlushDirtyBindings(std::string_view ViewId) override;
	[[nodiscard]] bool GetBindingStats(std::string_view ViewId,
		Maho::FUIBindingStats& OutStats) const override;

	void SetFontFallbackFaces(const std::vector<Maho::FUIFontFaceDesc>& Faces) override;
	[[nodiscard]] std::vector<Maho::FUIFontFaceDesc> GetFontFallbackFaces() const override;

private:
	[[nodiscard]] bool IsScopeCompatible(std::string_view ViewScope, std::string_view RenderScope) const noexcept;

	/// @brief Queues an event while the CALLER already holds the exclusive lock.
	void PushEventLocked(Maho::FUIEvent&& Event);

	/// @brief Ensures `Entry` has a usable layout, evaluating the cache when it has none yet.
	[[nodiscard]] bool EnsureLayout(FViewEntry& Entry);

	/// @brief Rebuilds the focus router from the entry's current document (preserving the focus id).
	void RebuildRouter(FViewEntry& Entry);

	mutable std::shared_mutex                                 Mutex;
	std::unordered_map<std::string, FViewEntry>               Views;
	std::unordered_map<std::string, std::deque<Maho::FUIEvent>> Queues;
	/// @brief The registry-wide typography chain (immutable between `SetFontFallbackFaces` calls).
	std::vector<Maho::FUIFontFaceDesc>                        FontFaces;
};

bool FUIModule::Startup(Maho::FModuleContext& Context)
{
	(void)Context;

	// A second instance in one process would give the translator two registries with one key; refuse
	// instead of silently shadowing the first (the module manager never installs a name twice, but a
	// hot-plug failure mode must not leave a half-registered service behind).
	if (Maho::GetUIService() != nullptr)
	{
		MAHO_LOG_ERROR("UI", "an IUIService is already registered; refusing a second registry");
		return false;
	}

	if (!Context.Services.Register<Maho::IUIService>(this))
	{
		MAHO_LOG_ERROR("UI", "the IUIService slot was rejected by the service registry");
		return false;
	}

	FontFaces = Maho::UIMakeDefaultFontFallbackChain();

	MAHO_LOG_INFO("UI",
		"declarative UI registry installed (zero ImGui, zero Delegate, {} font fallback level(s))",
		FontFaces.size());
	return true;
}

void FUIModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context;

	(void)Context.Services.Unregister<Maho::IUIService>(this);

	{
		const std::unique_lock Lock(Mutex);
		Views.clear();
		Queues.clear();
		FontFaces.clear();
	}

	MAHO_LOG_INFO("UI", "declarative UI registry shut down");
}

bool FUIModule::RegisterView(const Maho::FUIViewDesc& Desc)
{
	if (Desc.Id.empty())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	const auto [It, bInserted] = Views.try_emplace(Desc.Id);
	if (!bInserted)
	{
		return false; // already registered: keep the live tree AND the queued events untouched
	}

	It->second.Desc = Desc;
	It->second.Desc.Id = It->first; // the key is the identity, whatever the caller spelled
	It->second.LayoutContext.FontFaces = nullptr;
	return true;
}

bool FUIModule::UnregisterView(std::string_view ViewId)
{
	const std::string Key(ViewId);
	const std::unique_lock Lock(Mutex);

	Queues.erase(Key);
	return Views.erase(Key) != 0;
}

bool FUIModule::SetViewVisible(std::string_view ViewId, bool bVisible)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	It->second.Desc.bVisible = bVisible;
	return true;
}

bool FUIModule::UpdateViewTree(std::string_view ViewId, std::vector<Maho::FUINode> Children)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	// Exclusive write: the whole tree is replaced under the lock, so a concurrent
	// `SnapshotViewsForScope` either sees the previous tree in full or this one in full.
	It->second.Children = std::move(Children);
	// A new tree is a new invalidation domain: the retained document and the focusable set are stale.
	// The cache would detect it by hash anyway; invalidating here keeps the FOCUS set from holding ids
	// that the new tree no longer declares.
	It->second.LayoutCache.Invalidate();
	It->second.Router.Reset();
	return true;
}

void FUIModule::PushEvent(Maho::FUIEvent Event)
{
	if (Event.ViewId.empty())
	{
		return;
	}

	const std::unique_lock Lock(Mutex);
	PushEventLocked(std::move(Event));
}

void FUIModule::PushEventLocked(Maho::FUIEvent&& Event)
{
	std::deque<Maho::FUIEvent>& Queue = Queues[Event.ViewId];
	if (Queue.size() >= KMaxQueuedEventsPerView)
	{
		Queue.pop_front(); // bounded backlog: the OLDEST interaction is the one worth losing
	}
	Queue.push_back(std::move(Event));
}

void FUIModule::DrainEvents(std::string_view ViewId, std::vector<Maho::FUIEvent>& OutEvents)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Queues.find(std::string(ViewId));
	if (It == Queues.end())
	{
		return;
	}

	OutEvents.reserve(OutEvents.size() + It->second.size());
	for (Maho::FUIEvent& Event : It->second)
	{
		OutEvents.push_back(std::move(Event));
	}

	Queues.erase(It);
}

void FUIModule::SnapshotViewsForScope(std::string_view RenderScope,
	std::vector<Maho::FUIViewSnapshot>& OutViews) const
{
	const std::shared_lock Lock(Mutex);

	for (const auto& [Id, Entry] : Views)
	{
		(void)Id;
		if (!Entry.Desc.bVisible)
		{
			continue;
		}
		if (!IsScopeCompatible(Entry.Desc.RenderScope, RenderScope))
		{
			continue;
		}

		Maho::FUIViewSnapshot Snapshot;
		Snapshot.Desc     = Entry.Desc;
		Snapshot.Children = Entry.Children; // shared read: one full copy, no torn tree
		OutViews.push_back(std::move(Snapshot));
	}
}

std::size_t FUIModule::GetViewCount() const noexcept
{
	// `noexcept` is part of the contract (a counter read must never fail); a `shared_mutex` acquire can
	// only throw `std::system_error` on a platform-level failure, which would be fatal anyway.
	const std::shared_lock Lock(Mutex);
	return Views.size();
}

bool FUIModule::IsScopeCompatible(std::string_view ViewScope, std::string_view RenderScope) const noexcept
{
	// An empty request selects every view; an empty view scope is visible everywhere.
	return RenderScope.empty() || ViewScope.empty() || ViewScope == RenderScope;
}

// ── Wave 2C.1: retained layout ───────────────────────────────────────────────────────────────

bool FUIModule::ComputeViewLayout(std::string_view ViewId, const Maho::FUILayoutContext& Context)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry& Entry = It->second;
	Entry.LayoutContext = Context;
	// The registry owns the effective chain: a caller may name its own, but the STORAGE is here, so the
	// layout never measures through a pointer that a caller could free.
	Entry.LayoutFaces = (Context.FontFaces != nullptr) ? *Context.FontFaces : FontFaces;
	Entry.LayoutContext.FontFaces = &Entry.LayoutFaces;

	const bool bRecomputed = Entry.LayoutCache.Evaluate(Entry.Children, Entry.LayoutContext);
	if (bRecomputed)
	{
		RebuildRouter(Entry);
	}
	return bRecomputed;
}

bool FUIModule::CopyViewLayout(std::string_view ViewId, Maho::FUILayoutDocument& OutLayout) const
{
	const std::shared_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end() || !It->second.LayoutCache.HasDocument())
	{
		return false;
	}
	OutLayout = It->second.LayoutCache.GetDocument();
	return true;
}

bool FUIModule::GetViewLayoutStats(std::string_view ViewId,
	Maho::FUIInvalidationCacheStats& OutStats) const
{
	const std::shared_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	OutStats = It->second.LayoutCache.GetStats();
	return true;
}

bool FUIModule::InvalidateViewLayout(std::string_view ViewId)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	It->second.LayoutCache.Invalidate();
	return true;
}

bool FUIModule::EnsureLayout(FViewEntry& Entry)
{
	if (Entry.LayoutCache.HasDocument())
	{
		return true;
	}
	Entry.LayoutFaces = FontFaces;
	Entry.LayoutContext.FontFaces = &Entry.LayoutFaces;
	const bool bRecomputed = Entry.LayoutCache.Evaluate(Entry.Children, Entry.LayoutContext);
	if (bRecomputed)
	{
		RebuildRouter(Entry);
	}
	return Entry.LayoutCache.HasDocument();
}

void FUIModule::RebuildRouter(FViewEntry& Entry)
{
	// `false` means "no focusable node in this document": the router is simply empty, which is a legal
	// state for a view that declares only images and labels.
	const bool bHasFocusable = Entry.Router.Rebuild(Entry.LayoutCache.GetDocument());
	(void)bHasFocusable;
}

// ── Wave 2C.1: focus routing / activatable layers ────────────────────────────────────────────

bool FUIModule::PushActivatableLayer(std::string_view ViewId, std::string_view LayerId)
{
	if (LayerId.empty())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry& Entry = It->second;
	FLayerEntry Layer;
	Layer.LayerId          = std::string(LayerId);
	Layer.FocusWhenPushed  = Entry.Router.GetFocusedNodeId();
	Entry.Layers.push_back(std::move(Layer));

	// The new layer starts with NOTHING focused: the first d-pad press picks its first focusable node.
	Entry.Router.ClearFocus();
	return true;
}

bool FUIModule::PopActivatableLayer(std::string_view ViewId, std::string& OutLayerId)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end() || It->second.Layers.empty())
	{
		return false;
	}

	FViewEntry& Entry = It->second;
	FLayerEntry Popped = std::move(Entry.Layers.back());
	Entry.Layers.pop_back();

	OutLayerId = Popped.LayerId;
	if (!Popped.FocusWhenPushed.empty())
	{
		(void)Entry.Router.SetFocusedNodeId(Popped.FocusWhenPushed);
	}
	return true;
}

std::size_t FUIModule::GetActivatableLayerDepth(std::string_view ViewId) const
{
	const std::shared_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return 0u;
	}
	return It->second.Layers.size();
}

bool FUIModule::NavigateFocus(std::string_view ViewId, Maho::EUINavDirectionType Direction)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry& Entry = It->second;
	if (!EnsureLayout(Entry) || Entry.Router.IsEmpty())
	{
		return false;
	}

	if (Direction == Maho::EUINavDirectionType::Back)
	{
		if (Entry.Layers.empty())
		{
			return false; // `Back` at the root: the CALLER decides (pause menu / quit prompt)
		}
		FLayerEntry Popped = std::move(Entry.Layers.back());
		Entry.Layers.pop_back();
		if (!Popped.FocusWhenPushed.empty())
		{
			(void)Entry.Router.SetFocusedNodeId(Popped.FocusWhenPushed);
		}
		return true;
	}

	if (Direction == Maho::EUINavDirectionType::Confirm)
	{
		const std::string& Focused = Entry.Router.GetFocusedNodeId();
		if (Focused.empty())
		{
			return false;
		}
		// The SAME event a pointer click on that widget emits: a consumer needs no second code path.
		Maho::FUIEvent Event;
		Event.Type   = Maho::EUIEventType::Clicked;
		Event.ViewId = It->first;
		Event.NodeId = Focused;
		PushEventLocked(std::move(Event));
		return true;
	}

	std::string MovedTo;
	if (!Entry.Router.Navigate(Direction, MovedTo))
	{
		return false;
	}
	return true;
}

std::string FUIModule::GetFocusedNodeId(std::string_view ViewId) const
{
	const std::shared_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return std::string{};
	}
	return It->second.Router.GetFocusedNodeId();
}

bool FUIModule::SetFocusedNodeId(std::string_view ViewId, std::string_view NodeId)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end() || !EnsureLayout(It->second))
	{
		return false;
	}
	return It->second.Router.SetFocusedNodeId(NodeId);
}

// ── Wave 2C.1: dirty-marked property bindings ────────────────────────────────────────────────

bool FUIModule::BindProperty(std::string_view ViewId, const Maho::FUIPropertyBinding& Binding)
{
	if (Binding.NodeId.empty())
	{
		return false;
	}
	Maho::EUIBoundPropertyType Property = Maho::EUIBoundPropertyType::Label;
	if (!Maho::UIParseBoundPropertyName(Binding.PropertyName, Property))
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry& Entry = It->second;
	const std::string Key = MakeBindingKey(Binding.NodeId, Binding.PropertyName);
	FBindingEntry& Slot = Entry.Bindings[Key];
	Slot.Binding        = Binding;
	Slot.Binding.Type   = Property;
	// The current node value is the baseline: a flush that stages the same value stays clean.
	if (Maho::FUINode* Node = Maho::UIFindNodeById(Entry.Children, Binding.NodeId))
	{
		switch (Property)
		{
		case Maho::EUIBoundPropertyType::Label:
			Slot.Applied = Maho::FUIPropertyValue::MakeLabel(Node->Label);
			break;
		case Maho::EUIBoundPropertyType::TextValue:
			Slot.Applied = Maho::FUIPropertyValue::MakeText(Node->TextValue);
			break;
		case Maho::EUIBoundPropertyType::FloatValue:
			Slot.Applied = Maho::FUIPropertyValue::MakeFloat(Node->FloatValue);
			break;
		case Maho::EUIBoundPropertyType::BoolValue:
			Slot.Applied = Maho::FUIPropertyValue::MakeBool(Node->BoolValue);
			break;
		case Maho::EUIBoundPropertyType::Vec4Value:
			Slot.Applied = Maho::FUIPropertyValue::MakeVec4(Node->Vec4Value);
			break;
		case Maho::EUIBoundPropertyType::Vec3Value:
		default:
		{
			Maho::FUIPropertyValue Value;
			Value.Type      = Maho::EUIBoundPropertyType::Vec3Value;
			Value.Vec3Value = Node->Vec3Value;
			Slot.Applied    = Value;
			break;
		}
		}
		Slot.Staged = Slot.Applied;
	}
	Slot.bDirty = false;
	return true;
}

bool FUIModule::UnbindProperty(std::string_view ViewId, std::string_view NodeId,
	std::string_view PropertyName)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}
	return It->second.Bindings.erase(MakeBindingKey(NodeId, PropertyName)) != 0u;
}

bool FUIModule::UpdateBoundValue(std::string_view ViewId, std::string_view NodeId,
	std::string_view PropertyName, const Maho::FUIPropertyValue& Value)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	FViewEntry& Entry = It->second;
	const auto BindingIt = Entry.Bindings.find(MakeBindingKey(NodeId, PropertyName));
	if (BindingIt == Entry.Bindings.end())
	{
		return false; // an update to an unbound property is a producer bug, not a silent write
	}

	FBindingEntry& Slot = BindingIt->second;
	Maho::FUIPropertyValue Normalized = Value;
	Normalized.Type = Slot.Binding.Type;
	if (ArePropertyValuesEqual(Slot.Staged, Normalized))
	{
		return false; // nothing changed: do NOT dirty the node (this is the steady-state fast path)
	}
	Slot.Staged = std::move(Normalized);
	Slot.bDirty = true;
	return true;
}

std::size_t FUIModule::FlushDirtyBindings(std::string_view ViewId)
{
	const std::unique_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return 0u;
	}

	FViewEntry& Entry = It->second;
	if (Entry.Bindings.empty())
	{
		return 0u;
	}

	std::vector<Maho::FUINode*> TouchedNodes;
	for (auto& [Key, Slot] : Entry.Bindings)
	{
		(void)Key;
		if (!Slot.bDirty)
		{
			continue;
		}
		Slot.bDirty = false;

		Maho::FUINode* Node = Maho::UIFindNodeById(Entry.Children, Slot.Binding.NodeId);
		if (Node == nullptr)
		{
			continue; // the node left the tree: the binding survives, the write does not happen
		}
		if (!Maho::UIApplyBoundProperty(*Node, Slot.Binding.Type, Slot.Staged))
		{
			continue; // the tree already held that value: not a touch, so not a dirty node
		}
		Slot.Applied = Slot.Staged;

		// ONE node counts once, even when three of its properties changed in the same flush.
		bool bAlreadyCounted = false;
		for (const Maho::FUINode* Counted : TouchedNodes)
		{
			if (Counted == Node)
			{
				bAlreadyCounted = true;
				break;
			}
		}
		if (!bAlreadyCounted)
		{
			TouchedNodes.push_back(Node);
		}
	}

	++Entry.FlushCount;
	Entry.NodesTouched += TouchedNodes.size();

	// A changed tree invalidates the retained layout through its own hash, so nothing has to be poked
	// here: the next `ComputeViewLayout` sees a different subtree hash and re-arranges exactly once.
	return TouchedNodes.size();
}

bool FUIModule::GetBindingStats(std::string_view ViewId, Maho::FUIBindingStats& OutStats) const
{
	const std::shared_lock Lock(Mutex);
	const auto It = Views.find(std::string(ViewId));
	if (It == Views.end())
	{
		return false;
	}

	std::size_t Dirty = 0u;
	for (const auto& [Key, Slot] : It->second.Bindings)
	{
		(void)Key;
		Dirty += Slot.bDirty ? 1u : 0u;
	}

	OutStats.BoundProperties = It->second.Bindings.size();
	OutStats.DirtyProperties = Dirty;
	OutStats.FlushCount      = It->second.FlushCount;
	OutStats.NodesTouched    = It->second.NodesTouched;
	return true;
}

void FUIModule::SetFontFallbackFaces(const std::vector<Maho::FUIFontFaceDesc>& Faces)
{
	if (Faces.empty())
	{
		return; // an empty chain would make every measurement zero: keep the previous typography
	}

	const std::unique_lock Lock(Mutex);
	FontFaces = Faces;
	// Every retained document measured with the OLD chain is stale by construction.
	for (auto& [Id, Entry] : Views)
	{
		(void)Id;
		Entry.LayoutCache.Invalidate();
	}
}

std::vector<Maho::FUIFontFaceDesc> FUIModule::GetFontFallbackFaces() const
{
	const std::shared_lock Lock(Mutex);
	return FontFaces;
}

} // namespace

// No dependency at all: the registry is pure value plumbing, so it installs FIRST in any batch (and in
// a batch that contains nothing else -- that is what makes it usable from a headless test).
static constexpr const char* KUIModuleDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FUIModule, "UI", KUIModuleDependencies)
