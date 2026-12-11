/// @file
/// @brief Pure-mechanism diagnostic telemetry (`IDiagService`): one atomic counter table, one throttled
///        warning channel and a deterministic CSV export, shared by every subsystem.
/// @note Zero link dependency on `Diag.dll` and zero third-party header: a consumer includes this header,
///       resolves the service through `Maho::GetDiagService()` (an anonymous registry probe) and degrades
///       to a silent no-op when `Diag` is not installed -- which is why the five subsystem plugins can be
///       unit-tested in a process that never loads `Diag.dll`.
/// @note Naming: the classification enum is `EDiagCounterType` and no field is called `Kind` -- the
///       codebase's classification fields are always `Type`.
/// @note Zero-silent-failure contract (task plan §0.6): every `return false` / `discard` / `overflow` /
///       `drop` / `stale` / `evict` branch of a subsystem must bump the matching counter here and, for a
///       condition that could repeat every frame, emit ONE throttled warning instead of a log flood.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief The closed set of engine-wide telemetry counters (`Count` is the array extent, not a counter).
///
/// The order is FROZEN: the CSV column order below is derived from it, and a serialized snapshot is
/// indexed by it, so a new counter is APPENDED (and `Count` bumped) rather than inserted.
enum class EDiagCounterType : std::uint8_t
{
	/// @brief Bytes pushed to the GPU this frame/window (`IRHI::UploadBuffer` / staging copies).
	UploadedBytes = 0,
	/// @brief CPU (and GPU-timestamp-derived) microseconds spent in the subsystem's own work.
	Micros = 1,
	/// @brief A gauge, not a counter: current residency / occupancy ratio (`SetGauge`).
	Occupancy = 2,
	/// @brief How many items were marked dirty since the last flush.
	DirtyCount = 3,
	/// @brief A fixed-capacity queue / bucket / hash table ran out of room (Wave 0.5 feedback ring, ...).
	Overflow = 4,
	/// @brief A page / tile / request was lost because it could not be made resident in time.
	LostPages = 5,
	/// @brief A readback / staging reuse was correctly REFUSED because its epoch was not complete yet.
	DeferredDrains = 6,
	/// @brief A feedback word referenced a generation that no longer exists (VT-04 style staleness).
	StaleFeedback = 7,
	/// @brief A traversal stack (CPU or GLSL) hit its depth limit.
	StackOverflow = 8,
	/// @brief A page / tile was evicted from a pool (the churn observable of the LRU policy).
	EvictedPages = 9,

	/// @brief Number of real counters (`Values` array extent). Never a counter itself.
	Count = 10,
};

/// @brief Array extent of `FDiagSubsystemSnapshot::Values` and of one subsystem's counter row.
inline constexpr std::size_t KDiagCounterTypeCount = static_cast<std::size_t>(EDiagCounterType::Count);

/// @brief Stable CSV column order, in `EDiagCounterType` order (the export MUST match this verbatim).
inline constexpr const char* KDiagCsvColumns[KDiagCounterTypeCount] = {
	"UploadedBytes", "Micros", "Occupancy", "DirtyCount", "Overflow",
	"LostPages", "DeferredDrains", "StaleFeedback", "StackOverflow", "EvictedPages",
};

/// @brief The first line `IDiagService::ExportCsv` always writes.
inline constexpr const char* KDiagCsvHeader =
	"Subsystem,UploadedBytes,Micros,Occupancy,DirtyCount,Overflow,LostPages,DeferredDrains,"
	"StaleFeedback,StackOverflow,EvictedPages";

/// @brief Human-readable counter name (`"UploadedBytes"` ...), for logs and diagnostics.
[[nodiscard]] constexpr const char* ToDiagCounterTypeName(EDiagCounterType Counter) noexcept
{
	const auto Index = static_cast<std::size_t>(Counter);
	return (Index < KDiagCounterTypeCount) ? KDiagCsvColumns[Index] : "Unknown";
}

/// @brief One subsystem's counter row, as handed out by the service (a value snapshot, never a view).
struct FDiagSubsystemSnapshot
{
	std::string                                      Name;
	std::array<std::uint64_t, KDiagCounterTypeCount> Values{};

	[[nodiscard]] std::uint64_t operator[](EDiagCounterType Counter) const noexcept
	{
		const auto Index = static_cast<std::size_t>(Counter);
		return (Index < KDiagCounterTypeCount) ? Values[Index] : 0;
	}
};

/// @brief The anonymous diagnostic service (`Diag.dll`).
///
/// Threading contract: every method is safe to call from any thread (the counter table is a mutex-guarded
/// map of atomic rows, and a fast path short-circuits when the service is disabled). Nothing here ever
/// blocks on the GPU, allocates per frame or takes a frame lock -- a telemetry call is expected to be
/// cheaper than the work it measures.
class IDiagService
{
public:
	virtual ~IDiagService() = default;

	// ── Counters ──────────────────────────────────────────────────────────────────────────

	/// @brief Atomically adds `Delta` to `Counter` of `Subsystem` (creates the row on first use).
	/// @note A no-op while `IsEnabled() == false`, so a shipping run can switch the whole layer off and
	///       pay a single relaxed load per call.
	virtual void AddCounter(std::string_view Subsystem, EDiagCounterType Counter,
		std::uint64_t Delta = 1) = 0;

	/// @brief Sets `Counter` of `Subsystem` to `Value` (a GAUGE: `Occupancy`, current residency, ...).
	virtual void SetGauge(std::string_view Subsystem, EDiagCounterType Counter,
		std::uint64_t Value) = 0;

	/// @brief Current value of `Counter` (`0` for an unknown subsystem or an out-of-range counter).
	[[nodiscard]] virtual std::uint64_t GetCounter(std::string_view Subsystem,
		EDiagCounterType Counter) const noexcept = 0;

	// ── Throttled warnings ────────────────────────────────────────────────────────────────

	/// @brief Emits `Message` through `MAHO_LOG_WARN` at most once per `MinIntervalFrames` frames.
	///
	/// The throttle key is `(Subsystem, EventId)`, and the frame number is the one last passed to
	/// `BeginFrame`. `MinIntervalFrames == 0` means "every call"; a huge value (e.g. `UINT64_MAX`) means
	/// "once, ever". This is the ONLY sanctioned way to report a per-frame condition: the alternative,
	/// logging every frame, is what makes a real error unfindable in a log.
	virtual void WarnOnceOrThrottled(std::string_view Subsystem, std::uint32_t EventId,
		std::uint64_t MinIntervalFrames, std::string_view Message) = 0;

	/// @brief How many warnings `(Subsystem, EventId)` has actually EMITTED (not suppressed).
	///
	/// The observable an automated regression asserts against ("the flood is gone": 10 000 calls over
	/// 10 frames with a 10-frame interval emit exactly 1 warning).
	[[nodiscard]] virtual std::uint64_t GetWarningCount(std::string_view Subsystem,
		std::uint32_t EventId) const noexcept = 0;

	// ── Frame / lifetime ──────────────────────────────────────────────────────────────────

	/// @brief Publishes the frame number the throttle compares against (call once per frame).
	virtual void BeginFrame(std::uint64_t FrameIndex) = 0;

	/// @brief Zeroes the counters of `Subsystem`, or of EVERY subsystem when `Subsystem` is empty.
	/// @note The throttle state of the same scope is cleared as well, so a reset really is a fresh start.
	virtual void ResetCounters(std::string_view Subsystem = {}) = 0;

	/// @brief Deterministic CSV: `KDiagCsvHeader` followed by one row per subsystem, sorted by name.
	///
	/// "Deterministic" is a CI requirement, not a nicety: two runs of the same workload must produce
	/// byte-identical text, so rows are emitted in `std::string` lexicographic order (never hash order),
	/// numbers are plain decimal and every row ends with `'\n'`.
	virtual void ExportCsv(std::string& OutCsv) const = 0;

	/// @brief Value snapshot of every subsystem, in the same lexicographic order as `ExportCsv`.
	virtual void CopySnapshots(std::vector<FDiagSubsystemSnapshot>& OutSnapshots) const = 0;

	// ── Enable / disable ─────────────────────────────────────────────────────────────────

	/// @brief `false` disables accumulation, gauges and warnings (near-zero overhead, no allocation).
	[[nodiscard]] virtual bool IsEnabled() const noexcept = 0;
	virtual void SetEnabled(bool bEnabled) = 0;
};

/// @brief Anonymous cross-DLL lookup of the diagnostic service (`nullptr` when `Diag` is not installed).
[[nodiscard]] inline IDiagService* GetDiagService() noexcept
{
	return GetService<IDiagService>();
}

// ── Convenience wrappers ───────────────────────────────────────────────────────────────────
//
// Every subsystem calls THESE, not the service directly: they are `inline`, they null-check the registry
// probe and they therefore make the "no `Diag.dll` installed" configuration a supported one -- a unit test
// that loads only `VoxelSDF.dll` still links, still runs and simply records nothing.

/// @brief `IDiagService::AddCounter`, safe when `Diag` is absent.
inline void MahoDiagAdd(std::string_view Subsystem, EDiagCounterType Counter, std::uint64_t Delta = 1)
{
	if (IDiagService* Diag = GetDiagService())
	{
		Diag->AddCounter(Subsystem, Counter, Delta);
	}
}

/// @brief `IDiagService::SetGauge`, safe when `Diag` is absent.
inline void MahoDiagSet(std::string_view Subsystem, EDiagCounterType Counter, std::uint64_t Value)
{
	if (IDiagService* Diag = GetDiagService())
	{
		Diag->SetGauge(Subsystem, Counter, Value);
	}
}

/// @brief `IDiagService::WarnOnceOrThrottled`, safe when `Diag` is absent.
inline void MahoDiagWarnThrottled(std::string_view Subsystem, std::uint32_t EventId,
	std::uint64_t MinIntervalFrames, std::string_view Message)
{
	if (IDiagService* Diag = GetDiagService())
	{
		Diag->WarnOnceOrThrottled(Subsystem, EventId, MinIntervalFrames, Message);
	}
}

/// @brief `IDiagService::BeginFrame`, safe when `Diag` is absent.
inline void MahoDiagBeginFrame(std::uint64_t FrameIndex)
{
	if (IDiagService* Diag = GetDiagService())
	{
		Diag->BeginFrame(FrameIndex);
	}
}

} // namespace Maho
