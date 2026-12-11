/// @file
/// @brief Lightweight task execution profiler & DAG visualizer (`FTaskTrace`).
///
/// Captures node execution spans (start/end timestamps + thread id + frame + category) and dependency
/// edges when enabled, exporting directly to:
///   - Chrome Trace JSON (`chrome://tracing` / Perfetto UI)
///   - Graphviz DOT (`dot -Tsvg trace.dot -o trace.svg`)
///   - the unified `perf_bundle.json` an automated hotspot analyzer consumes (frames / nodes / edges /
///     spans, one document, `schemaVersion: 1`)
///
/// Three properties make this the engine's profiling FLOOR rather than a debugging aid:
///   1. **Zero overhead when disabled** -- one relaxed atomic load per recording call, and every hook is
///      completely stripped in Shipping builds (`MAHO_WITH_TRACE == 0`, where `MAHO_TRACE_SCOPE` expands
///      to `((void)0)` and the exported methods keep their signatures but never touch a buffer).
///   2. **Sharded, lock-light capture** -- spans are appended to one of 64 cacheline-aligned per-thread
///      shards (each with its OWN mutex), so 16 workers recording a frame never contend on one global
///      lock. Nodes / edges stay on the submit thread under the submit lock.
///   3. **Bounded burst capture** -- `BeginCaptureWindow` records a fixed window (optional warmup, a frame
///      budget and hard span / node / edge caps) and then STOPS ITSELF, so "profile 30 frames of a live
///      game" is a bounded memory promise instead of an unbounded leak.
///
/// Backward compatibility: every pre-existing method (`SetEnabled` / `IsEnabled` / `Clear` /
/// `RecordSubmit` / `RecordExecution` / `ExportChromeTraceJson` / `ExportGraphvizDot` /
/// `WriteChromeTraceFile` / `WriteGraphvizDotFile` / `RecordedEventCount` / `RecordedEdgeCount` /
/// `NowMicros`) keeps its exact signature and semantics, so `MahoSandbox` and `MahoAgentHost --trace=...`
/// keep working unchanged.
#pragma once

#include <Core/Base/Export.h>
#include <Core/Task/TaskHandle.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief What one recorded span represents (the `Type` suffix is the house style: never `Kind`).
enum class ETraceSpanCategoryType : std::uint8_t
{
	Task       = 0, ///< FTaskGraph worker-executed task
	Wait       = 1, ///< FTaskGraph::Wait / FTaskSystem::Advance retirement wait
	RhiSync    = 2, ///< RHI fence wait / queue submit / present sync
	FrameScope = 3, ///< Main-thread / frame-loop scoped work (PumpFrame, BuildFrame, ...)
	GpuPass    = 4, ///< GPU hardware-timestamped RDG pass duration
};

/// @brief The Chrome Trace `cat` string of one category (`"task"` / `"wait"` / `"rhi_sync"` / ...).
[[nodiscard]] constexpr const char* ToTraceSpanCategoryName(ETraceSpanCategoryType Category) noexcept
{
	switch (Category)
	{
	case ETraceSpanCategoryType::Task:       return "task";
	case ETraceSpanCategoryType::Wait:       return "wait";
	case ETraceSpanCategoryType::RhiSync:    return "rhi_sync";
	case ETraceSpanCategoryType::FrameScope: return "frame";
	case ETraceSpanCategoryType::GpuPass:    return "gpu";
	}
	return "task";
}

/// @brief The bounded-capture parameters of one `BeginCaptureWindow` call.
///
/// `MaxFrames == 0` means "unbounded": that is the legacy `SetEnabled(true)` shape (recording continues
/// until somebody clears it), which is exactly what keeps the old export tests byte-compatible.
struct FTaskTraceCaptureConfig
{
	std::uint32_t MaxFrames    = 0;      ///< 0 == unbounded (legacy SetEnabled(true) mode)
	std::uint32_t WarmupFrames = 0;      ///< frames to skip before recording starts
	std::size_t   MaxSpans     = 262144; ///< hard safety cap to prevent OOM
	std::size_t   MaxNodes     = 131072;
	std::size_t   MaxEdges     = 262144;
};

/// @brief Snapshot of the capture window: what was asked for, what was actually recorded.
struct FTaskTraceCaptureStatus
{
	bool          bActive         = false;
	bool          bCompleted      = false;
	bool          bTruncated      = false;
	std::uint32_t WarmupRemaining = 0;
	std::uint32_t TargetFrames    = 0;
	std::uint32_t CapturedFrames  = 0;
	std::uint64_t StartFrame      = 0;
	std::uint64_t EndFrame        = 0;
	std::size_t   SpanCount       = 0;
	std::size_t   NodeCount       = 0;
	std::size_t   EdgeCount       = 0;
};

/// @brief One recorded span, as a VALUE (the structured form of the `spans` array in `perf_bundle.json`).
///
/// The JSON export and these records are two views of the SAME buffer: a consumer that wants to analyze
/// (a DAG critical path, a Top-K table) reads records instead of re-parsing a document it just produced.
struct FTaskTraceSpanRecord
{
	std::uint64_t          Id         = 0; ///< packed node handle (`0` for a `RecordScope` span)
	std::uint64_t          Frame      = 0;
	std::string            Name;
	ETraceSpanCategoryType Category   = ETraceSpanCategoryType::Task;
	std::uint32_t          ThreadSlot = 0;
	std::int64_t           StartUs    = 0;
	std::int64_t           DurationUs = 0;
};

/// @brief One submitted DAG node.
struct FTaskTraceNodeRecord
{
	std::uint64_t Id    = 0;
	std::uint64_t Frame = 0;
	std::string   Name;
};

/// @brief One dependency edge (`FromId` -> `ToId`).
struct FTaskTraceEdgeRecord
{
	std::uint64_t FromId = 0;
	std::uint64_t ToId   = 0;
};

/// @brief One frame boundary (`EndUs == StartUs` when the host never published a frame end).
struct FTaskTraceFrameRecord
{
	std::uint64_t Frame   = 0;
	std::int64_t  StartUs = 0;
	std::int64_t  EndUs   = 0;
};

class MAHO_CORE_API FTaskTrace
{
public:
	FTaskTrace();
	~FTaskTrace();

	FTaskTrace(const FTaskTrace&) = delete;
	FTaskTrace& operator=(const FTaskTrace&) = delete;

	void               SetEnabled(bool bInEnabled) noexcept;
	[[nodiscard]] bool IsEnabled() const noexcept;

	void Clear();

	/// @brief Records a submitted node and its predecessor handles (called on submission thread).
	void RecordSubmit(FTaskHandle Handle, std::uint64_t Frame, std::string_view Name,
		const FTaskHandle* Predecessors, std::size_t PredCount);

	/// @brief Records one node's execution span in microseconds relative to trace epoch.
	///
	/// The 5-argument form is the frozen legacy signature: it records the span with category `Task` and
	/// associates it with the CURRENT capture frame (`GetCurrentFrame()`), which is what keeps a caller
	/// that never passes a frame number exactly as correct as it was before the window existed.
	void RecordExecution(FTaskHandle Handle, std::string_view Name, std::uint32_t ThreadSlot,
		std::int64_t StartUs, std::int64_t DurationUs);

	/// @brief `RecordExecution` with an EXPLICIT frame number (the precise one `TaskGraph` stored at submit).
	void RecordExecutionEx(FTaskHandle Handle, std::string_view Name, std::uint32_t ThreadSlot,
		std::int64_t StartUs, std::int64_t DurationUs, std::uint64_t Frame = 0);

	/// @brief Records one arbitrary named scope span (main-thread work, RHI sync, a GPU pass, ...).
	/// @param Frame The frame this span belongs to; `0` == "the frame the capture window is on right now".
	void RecordScope(std::string_view Name, ETraceSpanCategoryType Category, std::uint32_t ThreadSlot,
		std::int64_t StartUs, std::int64_t DurationUs, std::uint64_t Frame = 0);

	// ── Bounded capture window ────────────────────────────────────────────────────────────────

	/// @brief Clears every buffer, installs the window parameters and starts recording.
	///
	/// When `Config.WarmupFrames > 0` the first that many frames are SKIPPED entirely (their spans are
	/// never recorded), so a JIT / first-frame shader-compile stall cannot pollute the profile.
	void BeginCaptureWindow(const FTaskTraceCaptureConfig& Config);

	/// @brief Stops recording immediately and marks the window completed.
	void StopCaptureWindow();

	/// @brief Publishes a new frame (idempotent for the same frame number) and advances the window.
	///
	/// Idempotence matters because both `FEngineRuntime::Run` and `FTaskSystem::Advance` call this: a host
	/// that uses the runtime must not count every frame twice because the task system advanced as well.
	void NotifyFrameBegin(std::uint64_t Frame, std::int64_t StartUs = 0);

	/// @brief Publishes the end timestamp of `Frame` (and closes the window on the last budgeted frame).
	void NotifyFrameEnd(std::uint64_t Frame, std::int64_t EndUs = 0);

	[[nodiscard]] FTaskTraceCaptureStatus GetCaptureStatus() const noexcept;

	/// @brief Copies every recorded span, ordered by start time (the export order, as values).
	void CopySpanRecords(std::vector<FTaskTraceSpanRecord>& OutSpans) const;

	/// @brief Copies every submitted DAG node, in submission order.
	void CopyNodeRecords(std::vector<FTaskTraceNodeRecord>& OutNodes) const;

	/// @brief Copies every dependency edge, in submission order.
	void CopyEdgeRecords(std::vector<FTaskTraceEdgeRecord>& OutEdges) const;

	/// @brief Copies every frame boundary, in frame order.
	void CopyFrameRecords(std::vector<FTaskTraceFrameRecord>& OutFrames) const;

	/// @brief The frame the capture window is currently recording (`0` before the first `NotifyFrameBegin`).
	[[nodiscard]] std::uint64_t GetCurrentFrame() const noexcept;

	/// @brief A lightweight per-thread slot index for spans recorded OUTSIDE the worker pool.
	[[nodiscard]] static std::uint32_t GetCurrentThreadSlot() noexcept;

	// ── Exports ──────────────────────────────────────────────────────────────────────────────

	/// @brief Exports recorded spans in Chrome Trace Event JSON format (loadable in Perfetto / chrome://tracing).
	[[nodiscard]] std::string ExportChromeTraceJson() const;

	/// @brief Exports recorded DAG nodes and edges in Graphviz DOT format.
	[[nodiscard]] std::string ExportGraphvizDot() const;

	/// @brief The unified `perf_bundle.json` (schemaVersion 1) an automated hotspot analyzer consumes.
	[[nodiscard]] std::string ExportPerfBundleJson() const;

	/// @brief Writes Chrome Trace JSON directly to `FilePath`. Returns true on success.
	bool WriteChromeTraceFile(std::string_view FilePath) const;

	/// @brief Writes Graphviz DOT directly to `FilePath`. Returns true on success.
	bool WriteGraphvizDotFile(std::string_view FilePath) const;

	/// @brief Writes `ExportPerfBundleJson()` directly to `FilePath`. Returns true on success.
	bool WritePerfBundleFile(std::string_view FilePath) const;

	[[nodiscard]] std::size_t RecordedEventCount() const noexcept;
	[[nodiscard]] std::size_t RecordedEdgeCount() const noexcept;

	/// @brief Monotonic timestamp in microseconds relative to process trace epoch.
	[[nodiscard]] static std::int64_t NowMicros() noexcept;

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

/// @brief Process-wide task trace collector hosted in MahoCore.dll (disabled by default).
[[nodiscard]] MAHO_CORE_API FTaskTrace& GetTaskTrace() noexcept;

/// @brief RAII span for `MAHO_TRACE_SCOPE`: records one named scope on construction / destruction.
///
/// The constructor is a single relaxed `IsEnabled()` check, so a disabled trace costs one atomic load and
/// an empty object; nothing is allocated and the name pointer is never copied.
class MAHO_CORE_API FScopedTaskTrace
{
public:
	FScopedTaskTrace(std::string_view InName, ETraceSpanCategoryType InCategory,
		std::uint32_t InThreadSlot = 0xFFFFFFFFu) noexcept;
	~FScopedTaskTrace() noexcept;

	FScopedTaskTrace(const FScopedTaskTrace&)            = delete;
	FScopedTaskTrace& operator=(const FScopedTaskTrace&) = delete;

private:
	const char*             NamePtr    = nullptr;
	std::size_t             NameLen    = 0;
	ETraceSpanCategoryType  Category   = ETraceSpanCategoryType::FrameScope;
	std::uint32_t           ThreadSlot = 0;
	std::int64_t            StartUs    = 0;
	bool                    bActive    = false;
};

} // namespace Maho

/// @brief The unique local name of one `MAHO_TRACE_SCOPE` expansion (line-based, so two scopes in one
///        function never collide).
#define MAHO_TRACE_CONCAT_IMPL(Left, Right) Left##Right
#define MAHO_TRACE_CONCAT(Left, Right)      MAHO_TRACE_CONCAT_IMPL(Left, Right)

/// @brief Records one named scope for the lifetime of the enclosing block.
///
/// With `MAHO_WITH_TRACE == 1` it expands to a `::Maho::FScopedTaskTrace` (RAII, zero allocation, one
/// relaxed atomic check when the trace is off). In Shipping (`MAHO_WITH_TRACE == 0`) it expands to
/// `((void)0)`, so neither the name nor the category is ever evaluated and no unused variable exists.
#if MAHO_WITH_TRACE
#	define MAHO_TRACE_SCOPE(Name, Category) \
		::Maho::FScopedTaskTrace MAHO_TRACE_CONCAT(MahoTraceScope_, __LINE__)((Name), (Category))
#else
#	define MAHO_TRACE_SCOPE(Name, Category) ((void)0)
#endif
