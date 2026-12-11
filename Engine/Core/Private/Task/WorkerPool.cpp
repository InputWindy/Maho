#include <Core/Task/WorkerPool.h>

#include <Core/Base/Fatal.h>

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <Windows.h>
#elif defined(__linux__)
#	include <pthread.h>
#endif

namespace Maho
{
namespace
{

thread_local const FWorkerPool* GCurrentPool        = nullptr;
thread_local std::int32_t       GCurrentWorkerIndex = -1;
thread_local std::uint32_t      GStealRngState      = 0;

[[nodiscard]] std::uint32_t NextStealRandom() noexcept
{
	std::uint32_t X = GStealRngState;
	if (X == 0)
	{
		const std::size_t Seed = std::hash<std::thread::id>{}(std::this_thread::get_id());
		X = static_cast<std::uint32_t>(Seed ^ (Seed >> 32)) | 1u;
	}
	X ^= X << 13;
	X ^= X >> 17;
	X ^= X << 5;
	GStealRngState = X;
	return X;
}

void SetCurrentOsThreadName(const char* Name) noexcept
{
#if defined(_WIN32)
	if (Name == nullptr)
	{
		return;
	}
	std::wstring Wide;
	for (const char* P = Name; *P != '\0'; ++P)
	{
		Wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*P)));
	}
	(void)SetThreadDescription(GetCurrentThread(), Wide.c_str());
#elif defined(__linux__)
	if (Name != nullptr)
	{
		pthread_setname_np(pthread_self(), Name);
	}
#else
	(void)Name;
#endif
}

void ExecuteWorkSafely(const FWorkItem& Item)
{
	try
	{
		Item.Execute(Item.Context);
	}
	catch (const std::exception& Error)
	{
		ReportError(Error.what());
	}
	catch (...)
	{
		ReportError("FWorkerPool: unknown exception escaped work item");
	}
}

} // namespace

struct FWorkerPool::FImpl
{
	struct alignas(64) FWorkerDeque
	{
		std::mutex            Mutex;
		std::deque<FWorkItem> Items;
	};

	std::uint32_t                               NumWorkers = 0;
	std::vector<std::unique_ptr<FWorkerDeque>>  LocalQueues;
	std::vector<std::thread>                    Workers;

	alignas(64) std::mutex                      GlobalMutex;
	std::deque<FWorkItem>                       GlobalQueue;

	alignas(64) std::atomic<std::int64_t>       QueuedCount{ 0 };
	alignas(64) std::atomic<std::uint32_t>      SleepingCount{ 0 };
	alignas(64) std::atomic<bool>               bStopping{ false };

	std::mutex                                  SleepMutex;
	std::condition_variable                     SleepCv;

	void WakeOneIfSleeping()
	{
		if (SleepingCount.load(std::memory_order_seq_cst) > 0)
		{
			std::lock_guard Lock(SleepMutex);
			SleepCv.notify_one();
		}
	}

	bool PopLocal(std::uint32_t WorkerIdx, FWorkItem& OutItem)
	{
		FWorkerDeque& Q = *LocalQueues[WorkerIdx];
		std::lock_guard Lock(Q.Mutex);
		if (Q.Items.empty())
		{
			return false;
		}
		OutItem = Q.Items.back(); // LIFO for owner (warmest L1/L2 cache)
		Q.Items.pop_back();
		QueuedCount.fetch_sub(1, std::memory_order_acq_rel);
		return true;
	}

	bool PopGlobal(FWorkItem& OutItem)
	{
		std::lock_guard Lock(GlobalMutex);
		if (GlobalQueue.empty())
		{
			return false;
		}
		OutItem = GlobalQueue.front(); // FIFO for fairness on external submissions
		GlobalQueue.pop_front();
		QueuedCount.fetch_sub(1, std::memory_order_acq_rel);
		return true;
	}

	bool StealFromOther(std::int32_t SelfIdx, FWorkItem& OutItem)
	{
		if (NumWorkers == 0)
		{
			return false;
		}
		const std::uint32_t Start = NextStealRandom() % NumWorkers;
		for (std::uint32_t Step = 0; Step < NumWorkers; ++Step)
		{
			const std::uint32_t Victim = (Start + Step) % NumWorkers;
			if (static_cast<std::int32_t>(Victim) == SelfIdx)
			{
				continue;
			}
			FWorkerDeque& Q = *LocalQueues[Victim];
			std::unique_lock Lock(Q.Mutex, std::try_to_lock);
			if (!Lock.owns_lock() || Q.Items.empty())
			{
				continue;
			}
			OutItem = Q.Items.front(); // FIFO steal from opposite end of victim deque
			Q.Items.pop_front();
			QueuedCount.fetch_sub(1, std::memory_order_acq_rel);
			return true;
		}
		return false;
	}

	bool TryAcquireWork(std::int32_t SelfIdx, FWorkItem& OutItem)
	{
		if (SelfIdx >= 0 && PopLocal(static_cast<std::uint32_t>(SelfIdx), OutItem))
		{
			return true;
		}
		if (PopGlobal(OutItem))
		{
			return true;
		}
		return StealFromOther(SelfIdx, OutItem);
	}

	void WorkerLoop(const FWorkerPool* Owner, std::uint32_t WorkerIdx)
	{
		const std::string ThreadName = "MahoWorker-" + std::to_string(WorkerIdx);
		SetCurrentOsThreadName(ThreadName.c_str());

		GCurrentPool        = Owner;
		GCurrentWorkerIndex = static_cast<std::int32_t>(WorkerIdx);

		for (;;)
		{
			FWorkItem Item{};
			if (TryAcquireWork(static_cast<std::int32_t>(WorkerIdx), Item))
			{
				ExecuteWorkSafely(Item);
				continue;
			}

			// Brief yield spin before parking to absorb rapid dependency handoffs.
			bool bFoundDuringSpin = false;
			for (int Spin = 0; Spin < 16; ++Spin)
			{
				if (bStopping.load(std::memory_order_acquire))
				{
					break;
				}
				std::this_thread::yield();
				if (TryAcquireWork(static_cast<std::int32_t>(WorkerIdx), Item))
				{
					bFoundDuringSpin = true;
					break;
				}
			}
			if (bFoundDuringSpin)
			{
				ExecuteWorkSafely(Item);
				continue;
			}

			// Dekker-paired sleep check: guarantees zero lost wakeups without a global hot-path lock.
			std::unique_lock Lock(SleepMutex);
			SleepingCount.fetch_add(1, std::memory_order_seq_cst);
			if (QueuedCount.load(std::memory_order_seq_cst) == 0
				&& !bStopping.load(std::memory_order_seq_cst))
			{
				SleepCv.wait(Lock, [this]()
				{
					return bStopping.load(std::memory_order_seq_cst)
						|| QueuedCount.load(std::memory_order_seq_cst) > 0;
				});
			}
			SleepingCount.fetch_sub(1, std::memory_order_seq_cst);

			if (bStopping.load(std::memory_order_acquire)
				&& QueuedCount.load(std::memory_order_acquire) == 0)
			{
				break;
			}
		}

		GCurrentPool        = nullptr;
		GCurrentWorkerIndex = -1;
	}
};

FWorkerPool::FWorkerPool(std::uint32_t InNumWorkers)
	: Impl(std::make_unique<FImpl>())
{
	std::uint32_t Count = (InNumWorkers == 0) ? std::thread::hardware_concurrency() : InNumWorkers;
	if (Count == 0)
	{
		Count = 1;
	}
	if (InNumWorkers == 0)
	{
#if defined(_MSC_VER)
		char* Override = nullptr;
		std::size_t OverrideLen = 0;
		if (_dupenv_s(&Override, &OverrideLen, "MAHO_PARALLELISM") == 0 && Override != nullptr)
		{
			const long Requested = std::strtol(Override, nullptr, 10);
			if (Requested > 0)
			{
				Count = static_cast<std::uint32_t>(Requested);
			}
			std::free(Override);
		}
#else
		if (const char* Override = std::getenv("MAHO_PARALLELISM"))
		{
			const long Requested = std::strtol(Override, nullptr, 10);
			if (Requested > 0)
			{
				Count = static_cast<std::uint32_t>(Requested);
			}
		}
#endif
	}

	Impl->NumWorkers = Count;
	Impl->LocalQueues.reserve(Count);
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		Impl->LocalQueues.push_back(std::make_unique<FImpl::FWorkerDeque>());
	}

	Impl->Workers.reserve(Count);
	for (std::uint32_t I = 0; I < Count; ++I)
	{
		Impl->Workers.emplace_back(&FImpl::WorkerLoop, Impl.get(), this, I);
	}
}

FWorkerPool::~FWorkerPool()
{
	{
		std::lock_guard Lock(Impl->SleepMutex);
		Impl->bStopping.store(true, std::memory_order_seq_cst);
	}
	Impl->SleepCv.notify_all();

	for (std::thread& Worker : Impl->Workers)
	{
		if (Worker.joinable())
		{
			Worker.join();
		}
	}
}

void FWorkerPool::Enqueue(FWorkItem Item)
{
	if (!Item.IsValid())
	{
		return;
	}

	if (GCurrentPool == this && GCurrentWorkerIndex >= 0)
	{
		FImpl::FWorkerDeque& Q = *Impl->LocalQueues[static_cast<std::size_t>(GCurrentWorkerIndex)];
		{
			std::lock_guard Lock(Q.Mutex);
			Q.Items.push_back(Item);
			Impl->QueuedCount.fetch_add(1, std::memory_order_seq_cst);
		}
		Impl->WakeOneIfSleeping();
		return;
	}

	{
		std::lock_guard Lock(Impl->GlobalMutex);
		Impl->GlobalQueue.push_back(Item);
		Impl->QueuedCount.fetch_add(1, std::memory_order_seq_cst);
	}
	Impl->WakeOneIfSleeping();
}

bool FWorkerPool::TryHelpOne()
{
	const std::int32_t SelfIdx = GetCurrentWorkerIndex();
	FWorkItem Item{};
	if (!Impl->TryAcquireWork(SelfIdx, Item))
	{
		return false;
	}
	ExecuteWorkSafely(Item);
	return true;
}

std::uint32_t FWorkerPool::GetWorkerCount() const noexcept
{
	return Impl->NumWorkers;
}

std::int32_t FWorkerPool::GetCurrentWorkerIndex() const noexcept
{
	return (GCurrentPool == this) ? GCurrentWorkerIndex : -1;
}

std::int64_t FWorkerPool::GetApproxQueuedCount() const noexcept
{
	return Impl->QueuedCount.load(std::memory_order_relaxed);
}

} // namespace Maho
