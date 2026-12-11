/// @file
/// @brief `Diag.dll` module: the anonymous `IDiagService` implementation (atomic counter table +
///        throttled warning channel + deterministic CSV export).
///
/// Design invariants enforced here:
///   - The service NEVER requires another plugin: `Log` is optional, so a process that installs `Diag`
///     alone still accumulates counters (the warnings simply go nowhere).
///   - The counter table is a mutex-guarded map of per-subsystem ATOMIC rows: a hot `AddCounter` from a
///     worker thread costs one relaxed `fetch_add` and one lock (never a frame lock, never an allocation
///     per call after the row exists).
///   - `ExportCsv` / `CopySnapshots` iterate in `std::string` lexicographic order, never hash order, so two
///     runs of the same workload produce byte-identical text (the determinism red line).
///   - `SetEnabled(false)` short-circuits on a single relaxed load, before any lock.

#include <Core/Module/Module.h>
#include <Diag/IDiag.h>
#include <Log/ILog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

constexpr const char* KLogCategory = "Diag";

// ── Transparent string-view lookup (no per-call std::string allocation on the read path) ────

struct FTransparentStringViewHash
{
	using is_transparent = void;

	[[nodiscard]] std::size_t operator()(std::string_view Value) const noexcept
	{
		return std::hash<std::string_view>{}(Value);
	}
};

struct FTransparentStringViewEqual
{
	using is_transparent = void;

	[[nodiscard]] bool operator()(std::string_view Left, std::string_view Right) const noexcept
	{
		return Left == Right;
	}
};

/// @brief One subsystem's counter row: a fixed array of atomics, so a concurrent `AddCounter` from a
///        worker never invalidates another reader's reference (the map is node-based).
struct FSubsystemCounters
{
	FSubsystemCounters()
	{
		for (std::size_t Index = 0; Index < Maho::KDiagCounterTypeCount; ++Index)
		{
			Values[Index].store(0, std::memory_order_relaxed);
		}
	}

	std::array<std::atomic<std::uint64_t>, Maho::KDiagCounterTypeCount> Values{};
};

/// @brief Throttle key: one independent rate limit per `(Subsystem, EventId)` pair.
struct FWarnKey
{
	std::string   Subsystem;
	std::uint32_t EventId = 0;

	[[nodiscard]] bool operator==(const FWarnKey&) const noexcept = default;
};

struct FWarnKeyHash
{
	[[nodiscard]] std::size_t operator()(const FWarnKey& Key) const noexcept
	{
		const std::size_t NameHash = std::hash<std::string>{}(Key.Subsystem);
		const std::size_t IdHash   = static_cast<std::size_t>(Key.EventId) * 0x9E3779B97F4A7C15ull;
		return NameHash ^ (IdHash + 0x9E3779B97F4A7C15ull + (NameHash << 6) + (NameHash >> 2));
	}
};

/// @brief Throttle state of one `(Subsystem, EventId)` pair.
struct FWarnState
{
	std::uint64_t LastFrame  = 0;
	std::uint64_t Count      = 0; ///< how many warnings were actually EMITTED
	bool          bHasWarned = false;
};

class FDiagModule final
	: public Maho::IModule
	, public Maho::IDiagService
{
public:
	// ── IModule ──────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override
	{
		{
			const std::lock_guard Lock(Mutex);
			Rows.clear();
			Warnings.clear();
			CurrentFrame.store(0, std::memory_order_relaxed);
		}
		bEnabled.store(true, std::memory_order_release);
		return Context.Services.Register<Maho::IDiagService>(this);
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::IDiagService>(this);

		const std::lock_guard Lock(Mutex);
		Rows.clear();
		Warnings.clear();
	}

	// ── Counters ─────────────────────────────────────────────────────────────────────────

	void AddCounter(std::string_view Subsystem, Maho::EDiagCounterType Counter,
		std::uint64_t Delta) override
	{
		// One relaxed load is the entire cost of a disabled telemetry layer.
		if (!bEnabled.load(std::memory_order_relaxed))
		{
			return;
		}
		const std::size_t Index = static_cast<std::size_t>(Counter);
		if (Index >= Maho::KDiagCounterTypeCount || Subsystem.empty())
		{
			return;
		}
		AcquireRow(Subsystem).Values[Index].fetch_add(Delta, std::memory_order_relaxed);
	}

	void SetGauge(std::string_view Subsystem, Maho::EDiagCounterType Counter,
		std::uint64_t Value) override
	{
		if (!bEnabled.load(std::memory_order_relaxed))
		{
			return;
		}
		const std::size_t Index = static_cast<std::size_t>(Counter);
		if (Index >= Maho::KDiagCounterTypeCount || Subsystem.empty())
		{
			return;
		}
		AcquireRow(Subsystem).Values[Index].store(Value, std::memory_order_relaxed);
	}

	[[nodiscard]] std::uint64_t GetCounter(std::string_view Subsystem,
		Maho::EDiagCounterType Counter) const noexcept override
	{
		const std::size_t Index = static_cast<std::size_t>(Counter);
		if (Index >= Maho::KDiagCounterTypeCount)
		{
			return 0;
		}

		const std::lock_guard Lock(Mutex);
		const auto It = Rows.find(Subsystem);
		if (It == Rows.end() || !It->second)
		{
			return 0;
		}
		return It->second->Values[Index].load(std::memory_order_relaxed);
	}

	// ── Throttled warnings ───────────────────────────────────────────────────────────────

	void WarnOnceOrThrottled(std::string_view Subsystem, std::uint32_t EventId,
		std::uint64_t MinIntervalFrames, std::string_view Message) override
	{
		if (!bEnabled.load(std::memory_order_relaxed))
		{
			return;
		}

		const std::uint64_t Frame = CurrentFrame.load(std::memory_order_relaxed);
		bool                bEmit = false;
		{
			const std::lock_guard Lock(Mutex);
			FWarnState& State = Warnings[FWarnKey{ std::string(Subsystem), EventId }];

			// The frame guard (`Frame >= State.LastFrame`) keeps a rewound frame counter from making the
			// subtraction wrap: a reset re-enables the warning instead of suppressing it for 2^64 frames.
			const bool bIntervalElapsed = MinIntervalFrames == 0
				|| (Frame >= State.LastFrame && (Frame - State.LastFrame) >= MinIntervalFrames);
			if (!State.bHasWarned || bIntervalElapsed)
			{
				State.bHasWarned = true;
				State.LastFrame   = Frame;
				++State.Count;
				bEmit = true;
			}
		}

		if (bEmit)
		{
			MAHO_LOG_WARN(KLogCategory, "[{}] event {}: {}", Subsystem, EventId, Message);
		}
#if !MAHO_WITH_LOGGING
		// Shipping compiles the log macros out entirely, so the message is otherwise unreferenced.
		(void)Message;
#endif
	}

	[[nodiscard]] std::uint64_t GetWarningCount(std::string_view Subsystem,
		std::uint32_t EventId) const noexcept override
	{
		const std::lock_guard Lock(Mutex);
		const auto It = Warnings.find(FWarnKey{ std::string(Subsystem), EventId });
		return (It == Warnings.end()) ? 0 : It->second.Count;
	}

	// ── Frame / lifetime ─────────────────────────────────────────────────────────────────

	void BeginFrame(std::uint64_t FrameIndex) override
	{
		CurrentFrame.store(FrameIndex, std::memory_order_relaxed);
	}

	void ResetCounters(std::string_view Subsystem) override
	{
		const std::lock_guard Lock(Mutex);

		if (Subsystem.empty())
		{
			for (auto& Pair : Rows)
			{
				if (!Pair.second)
				{
					continue;
				}
				for (std::size_t Index = 0; Index < Maho::KDiagCounterTypeCount; ++Index)
				{
					Pair.second->Values[Index].store(0, std::memory_order_relaxed);
				}
			}
			Warnings.clear();
			return;
		}

		const auto It = Rows.find(Subsystem);
		if (It != Rows.end() && It->second)
		{
			for (std::size_t Index = 0; Index < Maho::KDiagCounterTypeCount; ++Index)
			{
				It->second->Values[Index].store(0, std::memory_order_relaxed);
			}
		}

		for (auto WarnIt = Warnings.begin(); WarnIt != Warnings.end();)
		{
			if (WarnIt->first.Subsystem == Subsystem)
			{
				WarnIt = Warnings.erase(WarnIt);
			}
			else
			{
				++WarnIt;
			}
		}
	}

	void ExportCsv(std::string& OutCsv) const override
	{
		std::vector<std::string> Names;
		{
			const std::lock_guard Lock(Mutex);
			Names.reserve(Rows.size());
			for (const auto& Pair : Rows)
			{
				Names.push_back(Pair.first);
			}
		}

		// Lexicographic, NOT hash order: two runs of the same workload must be byte-identical.
		std::sort(Names.begin(), Names.end());

		OutCsv.clear();
		OutCsv += Maho::KDiagCsvHeader;
		OutCsv += '\n';

		const std::lock_guard Lock(Mutex);
		for (const std::string& Name : Names)
		{
			const auto It = Rows.find(std::string_view(Name));
			if (It == Rows.end() || !It->second)
			{
				continue;
			}
			OutCsv += Name;
			for (std::size_t Index = 0; Index < Maho::KDiagCounterTypeCount; ++Index)
			{
				OutCsv += ',';
				OutCsv += std::to_string(It->second->Values[Index].load(std::memory_order_relaxed));
			}
			OutCsv += '\n';
		}
	}

	void CopySnapshots(std::vector<Maho::FDiagSubsystemSnapshot>& OutSnapshots) const override
	{
		OutSnapshots.clear();

		std::vector<std::string> Names;
		{
			const std::lock_guard Lock(Mutex);
			Names.reserve(Rows.size());
			for (const auto& Pair : Rows)
			{
				Names.push_back(Pair.first);
			}
		}

		std::sort(Names.begin(), Names.end());

		const std::lock_guard Lock(Mutex);
		OutSnapshots.reserve(Names.size());
		for (const std::string& Name : Names)
		{
			const auto It = Rows.find(std::string_view(Name));
			if (It == Rows.end() || !It->second)
			{
				continue;
			}

			Maho::FDiagSubsystemSnapshot Snapshot{};
			Snapshot.Name = Name;
			for (std::size_t Index = 0; Index < Maho::KDiagCounterTypeCount; ++Index)
			{
				Snapshot.Values[Index] = It->second->Values[Index].load(std::memory_order_relaxed);
			}
			OutSnapshots.push_back(std::move(Snapshot));
		}
	}

	// ── Enable / disable ─────────────────────────────────────────────────────────────────

	[[nodiscard]] bool IsEnabled() const noexcept override
	{
		return bEnabled.load(std::memory_order_acquire);
	}

	void SetEnabled(bool bEnable) override
	{
		bEnabled.store(bEnable, std::memory_order_release);
	}

private:
	/// @brief Finds (or creates) the atomic row of `Subsystem` and returns it LOCK-FREE for the caller.
	///
	/// The reference stays valid for the process lifetime: the map is node-based and a row is only ever
	/// zeroed in place, never erased, so a worker may keep the pointer across a concurrent insert.
	[[nodiscard]] FSubsystemCounters& AcquireRow(std::string_view Subsystem)
	{
		const std::lock_guard Lock(Mutex);

		const auto It = Rows.find(Subsystem);
		if (It != Rows.end() && It->second)
		{
			return *It->second;
		}

		auto Row = std::make_unique<FSubsystemCounters>();
		FSubsystemCounters* Raw = Row.get();
		Rows.insert_or_assign(std::string(Subsystem), std::move(Row));
		return *Raw;
	}

	mutable std::mutex Mutex;

	using FRowMap = std::unordered_map<std::string, std::unique_ptr<FSubsystemCounters>,
		FTransparentStringViewHash, FTransparentStringViewEqual>;
	FRowMap Rows;

	std::unordered_map<FWarnKey, FWarnState, FWarnKeyHash> Warnings;

	std::atomic<std::uint64_t> CurrentFrame{ 0 };
	std::atomic<bool>          bEnabled{ true };
};

} // namespace

// No hard runtime dependency: `Log` is optional, so `Diag.dll` installs on its own (a headless cook /
// a CPU-only unit test) and simply records counters nobody mirrors to a log file.
MAHO_IMPLEMENT_MODULE(FDiagModule, "Diag", nullptr)
