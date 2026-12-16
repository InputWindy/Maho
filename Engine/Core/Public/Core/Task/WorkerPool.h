/// @file
/// @brief High-throughput work-stealing CPU worker pool (`FWorkerPool`).
///
/// Key design choices:
///   - Zero-allocation 16-byte POD `FWorkItem` (`{ Execute, Context }`) on the hot path.
///   - Sharded per-worker LIFO/FIFO deques (no global mutex contention between workers).
///   - `TryHelpOne()` allows waiting threads (`FTaskGraph::Wait`) to execute ready work instead of
///     blocking idly, preventing pool starvation on nested waits.
///   - Exposes `GetCurrentWorkerIndex()` / `GetWorkerCount()` for lock-free per-worker data
///     structures such as `TEventChannel<T>::PushParallel()`.
///   - Completely decoupled from OS thread-affine servers (see `ThreadedServer.h`).
#pragma once

#include <Core/Base/Export.h>

#include <cstddef>
#include <cstdint>
#include <memory>

namespace Maho
{

/// @brief 16-byte POD work unit dispatched through `FWorkerPool` with zero heap allocation.
struct FWorkItem
{
	void (*Execute)(void*) = nullptr;
	void*  Context         = nullptr;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Execute != nullptr; }
};

class MAHO_CORE_API FWorkerPool
{
public:
	/// @param NumWorkers Worker thread count (0 = hardware_concurrency, overridable via MAHO_PARALLELISM).
	explicit FWorkerPool(std::uint32_t NumWorkers = 0);
	~FWorkerPool();

	FWorkerPool(const FWorkerPool&) = delete;
	FWorkerPool& operator=(const FWorkerPool&) = delete;

	/// @brief Enqueues a 16-byte POD work item. Pushes to local LIFO deque when called from a worker
	///        of this pool, or to the external injection queue from outside threads.
	void Enqueue(FWorkItem Item);

	/// @brief Attempts to pop (or steal) and execute ONE ready work item on the calling thread.
	/// @return True if an item was executed, false if no work was immediately available.
	bool TryHelpOne();

	/// @brief Number of worker threads owned by this pool.
	[[nodiscard]] std::uint32_t GetWorkerCount() const noexcept;

	/// @brief Zero-based index of the calling worker within THIS pool, or `-1` if called from an
	///        external thread or a different pool.
	[[nodiscard]] std::int32_t GetCurrentWorkerIndex() const noexcept;

	/// @brief Maximum concurrent slots (`GetWorkerCount() + 1`, where the last slot is reserved for
	///        non-worker threads). Useful for sizing per-worker thread-local buckets.
	[[nodiscard]] std::size_t GetParallelSlotCount() const noexcept
	{
		return static_cast<std::size_t>(GetWorkerCount()) + 1u;
	}

	/// @brief Returns `[0, GetWorkerCount())` for a worker of this pool, or `GetWorkerCount()` for
	///        any external thread.
	[[nodiscard]] std::size_t GetCurrentParallelSlot() const noexcept
	{
		const std::int32_t Idx = GetCurrentWorkerIndex();
		return (Idx >= 0) ? static_cast<std::size_t>(Idx) : static_cast<std::size_t>(GetWorkerCount());
	}

	/// @brief Approximate number of queued (not yet popped) work items.
	[[nodiscard]] std::int64_t GetApproxQueuedCount() const noexcept;

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
