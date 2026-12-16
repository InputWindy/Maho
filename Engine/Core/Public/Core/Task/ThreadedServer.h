/// @file
/// @brief Standalone dedicated-thread affinity server (`FThreadedServer`) with private FIFO mailbox,
///        move-only `FTaskCallable`, re-entrant `Invoke<R>()`, and quiescence `Flush()`.
#pragma once

#include <Core/Base/Export.h>
#include <Core/Base/UniqueFunction.h>

#include <future>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

namespace Maho
{

class MAHO_CORE_API FThreadedServer
{
public:
	explicit FThreadedServer(std::string ThreadName = "ThreadedServer");
	virtual ~FThreadedServer();

	FThreadedServer(const FThreadedServer&) = delete;
	FThreadedServer& operator=(const FThreadedServer&) = delete;

	bool               Initialize();
	virtual void       Shutdown();
	[[nodiscard]] bool IsRunning() const noexcept;
	[[nodiscard]] bool IsServerThread() const noexcept;

	/// @brief Enqueues a move-only task (zero heap alloc for <= 64B captures) for FIFO execution.
	void Post(FTaskCallable Task);

	/// @brief Blocks until all tasks posted so far have completed. Re-entrant safe on server thread.
	void Flush();

	/// @brief Re-entrant synchronous marshalling: runs inline if already on server thread,
	///        otherwise posts and waits for the return value. Supports move-only lambdas.
	template <typename TFn>
	auto Invoke(TFn&& Fn) -> std::invoke_result_t<TFn>
	{
		using FResult = std::invoke_result_t<TFn>;
		if (IsServerThread())
		{
			return std::forward<TFn>(Fn)();
		}

		std::promise<FResult> Promise;
		std::future<FResult>  Future = Promise.get_future();

		Post([Callable = std::forward<TFn>(Fn), P = &Promise]() mutable
		{
			try
			{
				if constexpr (std::is_void_v<FResult>)
				{
					Callable();
					P->set_value();
				}
				else
				{
					P->set_value(Callable());
				}
			}
			catch (...)
			{
				P->set_exception(std::current_exception());
			}
		});

		return Future.get();
	}

protected:
	[[nodiscard]] virtual bool OnInitialize();
	virtual void               OnShutdown();

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
