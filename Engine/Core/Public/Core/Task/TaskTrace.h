/// @file
/// @brief Lightweight task execution profiler & DAG visualizer (`FTaskTrace`).
///
/// Captures node execution spans (start/end timestamps + thread id) and dependency edges when
/// enabled, exporting directly to:
///   - Chrome Trace JSON (`chrome://tracing` / Perfetto UI)
///   - Graphviz DOT (`dot -Tsvg trace.dot -o trace.svg`)
///
/// Zero overhead when disabled (single relaxed atomic bool check) and completely stripped in Shipping
/// builds (`MAHO_WITH_TRACE == 0`).
#pragma once

#include <Core/Base/Export.h>
#include <Core/Task/TaskHandle.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace Maho
{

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
	void RecordExecution(FTaskHandle Handle, std::string_view Name, std::uint32_t ThreadSlot,
		std::int64_t StartUs, std::int64_t DurationUs);

	/// @brief Exports recorded spans in Chrome Trace Event JSON format (loadable in Perfetto / chrome://tracing).
	[[nodiscard]] std::string ExportChromeTraceJson() const;

	/// @brief Exports recorded DAG nodes and edges in Graphviz DOT format.
	[[nodiscard]] std::string ExportGraphvizDot() const;

	/// @brief Writes Chrome Trace JSON directly to `FilePath`. Returns true on success.
	bool WriteChromeTraceFile(std::string_view FilePath) const;

	/// @brief Writes Graphviz DOT directly to `FilePath`. Returns true on success.
	bool WriteGraphvizDotFile(std::string_view FilePath) const;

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

} // namespace Maho
