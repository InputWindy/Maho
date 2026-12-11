#include <Core/Task/ThreadedServer.h>

#include <Core/Base/Fatal.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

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

void SetAffinityThreadName(const std::string& Name) noexcept
{
#if defined(_WIN32)
	std::wstring Wide;
	Wide.reserve(Name.size());
	for (unsigned char Ch : Name)
	{
		Wide.push_back(static_cast<wchar_t>(Ch));
	}
	(void)SetThreadDescription(GetCurrentThread(), Wide.c_str());
#elif defined(__linux__)
	pthread_setname_np(pthread_self(), Name.c_str());
#else
	(void)Name;
#endif
}

} // namespace

struct FThreadedServer::FImpl
{
	explicit FImpl(std::string InName)
		: Name(std::move(InName))
	{
	}

	std::string               Name;
	std::thread               Thread;
	std::thread::id           ThreadId{};
	mutable std::mutex        Mutex;
	std::condition_variable   WorkCv;
	std::condition_variable   DrainCv;
	std::deque<FTaskCallable> Queue;
	std::uint64_t             Pending   = 0;
	bool                      bStopping = false;
	std::atomic<bool>         bRunning{ false };

	void RunLoop()
	{
		SetAffinityThreadName(Name);
		{
			std::lock_guard Lock(Mutex);
			ThreadId = std::this_thread::get_id();
		}

		for (;;)
		{
			FTaskCallable Task;
			{
				std::unique_lock Lock(Mutex);
				WorkCv.wait(Lock, [this]() { return bStopping || !Queue.empty(); });
				if (Queue.empty())
				{
					if (bStopping)
					{
						ThreadId = std::thread::id{};
						return;
					}
					continue;
				}
				Task = std::move(Queue.front());
				Queue.pop_front();
			}

			try
			{
				if (Task)
				{
					Task();
				}
			}
			catch (const std::exception& Error)
			{
				ReportError(Error.what());
			}
			catch (...)
			{
				ReportError("FThreadedServer: unknown exception escaped task");
			}

			// Destroy captured objects BEFORE signalling Flush() waiters so resources can be freed safely.
			Task.Reset();

			{
				std::lock_guard Lock(Mutex);
				--Pending;
				if (Pending == 0)
				{
					DrainCv.notify_all();
				}
			}
		}
	}
};

FThreadedServer::FThreadedServer(std::string ThreadName)
	: Impl(std::make_unique<FImpl>(std::move(ThreadName)))
{
}

FThreadedServer::~FThreadedServer()
{
	Shutdown();
}

bool FThreadedServer::Initialize()
{
	if (Impl->bRunning.load(std::memory_order_acquire))
	{
		return true;
	}
	if (!OnInitialize())
	{
		return false;
	}
	{
		std::lock_guard Lock(Impl->Mutex);
		Impl->bStopping = false;
		Impl->Pending   = 0;
		Impl->Queue.clear();
		Impl->ThreadId  = std::thread::id{};
	}
	Impl->Thread = std::thread(&FImpl::RunLoop, Impl.get());
	Impl->bRunning.store(true, std::memory_order_release);
	return true;
}

void FThreadedServer::Shutdown()
{
	if (!Impl->bRunning.load(std::memory_order_acquire))
	{
		return;
	}

	Flush();

	{
		std::lock_guard Lock(Impl->Mutex);
		Impl->bStopping = true;
	}
	Impl->WorkCv.notify_all();

	if (Impl->Thread.joinable())
	{
		Impl->Thread.join();
	}

	Impl->bRunning.store(false, std::memory_order_release);
	OnShutdown();
}

bool FThreadedServer::IsRunning() const noexcept
{
	return Impl->bRunning.load(std::memory_order_acquire);
}

bool FThreadedServer::IsServerThread() const noexcept
{
	if (!Impl->bRunning.load(std::memory_order_acquire))
	{
		return false;
	}
	std::lock_guard Lock(Impl->Mutex);
	return Impl->ThreadId != std::thread::id{} && Impl->ThreadId == std::this_thread::get_id();
}

void FThreadedServer::Post(FTaskCallable Task)
{
	if (!Impl->bRunning.load(std::memory_order_acquire))
	{
		ReportError("FThreadedServer::Post called while server is not running; task dropped");
		return;
	}
	{
		std::lock_guard Lock(Impl->Mutex);
		if (Impl->bStopping)
		{
			ReportError("FThreadedServer::Post called during Shutdown; task dropped");
			return;
		}
		Impl->Queue.push_back(std::move(Task));
		++Impl->Pending;
	}
	Impl->WorkCv.notify_one();
}

void FThreadedServer::Flush()
{
	if (!Impl->bRunning.load(std::memory_order_acquire) || IsServerThread())
	{
		return;
	}
	std::unique_lock Lock(Impl->Mutex);
	Impl->DrainCv.wait(Lock, [this]() { return Impl->Pending == 0; });
}

bool FThreadedServer::OnInitialize()
{
	return true;
}

void FThreadedServer::OnShutdown()
{
}

} // namespace Maho
