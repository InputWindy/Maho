/// @file
/// @brief Anonymous `UI.dll`: the THREAD-SAFE declarative UI registry behind `IUIService`.
///
/// Design constraints (M3 architecture red lines):
///   - ZERO `<imgui.h>` and ZERO `Delegate`: this module never draws and never multicasts. A producer
///     declares a value tree (`std::vector<FUINode>`), the translation layer (`UIFeature.dll`) takes a
///     snapshot and queues `FUIEvent`s back, and the owner drains them.
///   - No window, no GPU, no device: `UI.dll` installs happily in a CLI / server / headless process.
///     The only GPU-shaped value it touches is the 8-byte `FRHITextureHandle`, which it merely carries.
///   - Lock discipline: ONE `std::shared_mutex` guards the view table; mutation takes the exclusive
///     lock, `SnapshotViewsForScope` / `GetViewCount` take the shared lock. The event queues live in a
///     separate table (also under that mutex) so a producer may push to a view id before the application
///     has ever registered that view.

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <UI/IUI.h>

#include <cstddef>
#include <cstdint>
#include <deque>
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

/// @brief One registered view: its descriptor plus the tree the producer last published.
struct FViewEntry
{
	Maho::FUIViewDesc    Desc;
	std::vector<Maho::FUINode> Children;
};

/// @brief The anonymous `UI` module: `IModule` + `IUIService`.
class FUIModule final : public Maho::IModule, public Maho::IUIService
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IUIService ─────────────────────────────────────────────────────────────────────────

	bool RegisterView(const Maho::FUIViewDesc& Desc) override;
	bool UnregisterView(std::string_view ViewId) override;
	bool SetViewVisible(std::string_view ViewId, bool bVisible) override;
	bool UpdateViewTree(std::string_view ViewId, std::vector<Maho::FUINode> Children) override;

	void PushEvent(Maho::FUIEvent Event) override;
	void DrainEvents(std::string_view ViewId, std::vector<Maho::FUIEvent>& OutEvents) override;

	void SnapshotViewsForScope(std::string_view RenderScope,
		std::vector<Maho::FUIViewSnapshot>& OutViews) const override;

	[[nodiscard]] std::size_t GetViewCount() const noexcept override;

private:
	[[nodiscard]] bool IsScopeCompatible(std::string_view ViewScope, std::string_view RenderScope) const noexcept;

	mutable std::shared_mutex                                 Mutex;
	std::unordered_map<std::string, FViewEntry>               Views;
	std::unordered_map<std::string, std::deque<Maho::FUIEvent>> Queues;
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

	MAHO_LOG_INFO("UI", "declarative UI registry installed (zero ImGui, zero Delegate)");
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
	return true;
}

void FUIModule::PushEvent(Maho::FUIEvent Event)
{
	if (Event.ViewId.empty())
	{
		return;
	}

	const std::unique_lock Lock(Mutex);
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

} // namespace

// No dependency at all: the registry is pure value plumbing, so it installs FIRST in any batch (and in
// a batch that contains nothing else -- that is what makes it usable from a headless test).
static constexpr const char* KUIModuleDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FUIModule, "UI", KUIModuleDependencies)