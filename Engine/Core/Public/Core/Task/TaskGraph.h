/// @file
/// @brief Decentralized, lock-free-to-workers atomic DAG executor (`FTaskGraph`).
///
/// Key properties:
///   - Zero central scheduler thread; worker threads decrement successors and run the first ready
///     successor inline (tail-call continuation) while fanning out others to `FWorkerPool`.
///   - 8-byte `FTaskHandle { Index, Generation }` (O(1) chunked array, ABA-safe, zero hash table).
///   - Move-only 64-byte SBO `FTaskCallable` (zero heap allocation for typical tasks, supports `unique_ptr`).
///   - Captures are explicitly destroyed BEFORE `Generation` advances and `Outstanding` drops, so
///     `Wait()` guarantees zero in-flight destructors before DLL unload.
///   - Work-helping `Wait()` with a 3-second stall watchdog that dumps outstanding live tasks.
///   - Zero-cost-when-disabled `FTaskTrace` hooks for Chrome Trace JSON and Graphviz DOT export.
#pragma once

#include <Core/Base/Export.h>
#include <Core/Base/UniqueFunction.h>
#include <Core/Task/TaskHandle.h>
#include <Core/Task/WorkerPool.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace Maho
{

class MAHO_CORE_API FTaskGraph
{
public:
	explicit FTaskGraph(FWorkerPool& InPool);
	~FTaskGraph();

	FTaskGraph(const FTaskGraph&) = delete;
	FTaskGraph& operator=(const FTaskGraph&) = delete;

	/// @brief Submits one move-only executable node depending on `Predecessors` and returns its handle.
	/// @param Body Move-only task body (`FTaskCallable`, 64B inline SBO).
	/// @param Predecessors Predecessor handles (already-completed or invalid handles are skipped).
	/// @param DebugName Optional label copied into fixed inline buffer (zero heap allocation).
	/// @param TraceFrame Optional frame number recorded when `GetTaskTrace().IsEnabled()`.
	[[nodiscard]] FTaskHandle Submit(FTaskCallable Body,
		std::span<const FTaskHandle> Predecessors = {},
		std::string_view DebugName = {},
		std::uint64_t TraceFrame = 0);

	/// @brief Fast O(1) lock-free check whether `Handle` has finished executing and destroyed its body.
	[[nodiscard]] bool IsCompleted(FTaskHandle Handle) const noexcept;

	/// @brief Waits until a single handle completes, helping execute pool tasks while waiting.
	void Wait(FTaskHandle Handle);

	/// @brief Waits until all given handles complete (or, if empty, until EVERY submitted node finishes).
	void Wait(std::span<const FTaskHandle> Handles = {});

	[[nodiscard]] std::uint64_t GetOutstandingCount() const noexcept;

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
