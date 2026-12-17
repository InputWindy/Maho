/// @file
/// @brief Pure interface for asynchronous logging (`ILog`) with C++20 `std::format` helpers.
///        Zero link dependency on Log.dll and zero third-party headers.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

enum class ELogLevel : std::uint8_t
{
	Trace = 0,
	Debug,
	Info,
	Warn,
	Error,
	Critical,
};

/// @brief Which console stream the synchronous copy of every log line goes to.
///
/// The rotating file sink, if enabled, is independent. Only the console mirror is
/// switchable, and the reason is a protocol one rather than a cosmetic one -- an MCP client that mounts
/// the engine as a CHILD PROCESS parses the child's `stdout` line by line, so a single `[INFO ] ...` line
/// written there breaks the JSON-RPC 2.0 stream. A stdio host therefore selects `Stderr` (or `None`) and
/// keeps `stdout` for protocol frames only.
enum class ELogConsoleStreamType : std::uint8_t
{
	Stdout = 0, ///< default: the process `stdout` (100% backwards compatible with every existing host)
	Stderr = 1, ///< `stderr`: the stream an MCP `stdio` client does NOT parse as protocol
	None   = 2, ///< no console mirror at all
};

/// Optional host policy for the installation batch. Register before startup, unregister when the
/// batch returns. Log copies the values and never retains the host pointer or changes the CVar.
struct FLogStartupOptions
{
	ELogConsoleStreamType ConsoleStream = ELogConsoleStreamType::Stdout;
	bool bLogToFile = true;
};

struct FLogEntry
{
	std::uint64_t Sequence = 0;
	ELogLevel     Level    = ELogLevel::Info;
	std::string   Timestamp;
	std::string   Category;
	std::string   Message;
};

class ILog
{
public:
	virtual ~ILog() = default;

	virtual void      SetLevel(ELogLevel MinLevel) noexcept       = 0;
	[[nodiscard]] virtual ELogLevel GetLevel() const noexcept     = 0;
	virtual void      LogRaw(ELogLevel Level, std::string_view Category, std::string_view Message) = 0;
	virtual void      Flush()                                     = 0;

	/// @brief Selects where the console copy goes (`stdout` by default).
	///
	/// Hosts reserving stdout for a protocol can register FLogStartupOptions before the batch.
	/// Without a policy the configuration variable and legacy environment seed apply as usual.
	///
	/// @note Thread safe: the log writer runs on its own thread, so the selection is one atomic.
	virtual void SetConsoleStream(ELogConsoleStreamType StreamType) noexcept = 0;

	/// @brief The console stream currently selected.
	[[nodiscard]] virtual ELogConsoleStreamType GetConsoleStream() const noexcept = 0;

	/// @brief Copies entries whose `Sequence > AfterSequence` from the thread-safe ring buffer
	///        (designed for Editor Console polling — no synchronous multicast delegate needed).
	virtual void      CopyRecentEntries(std::uint64_t AfterSequence, std::vector<FLogEntry>& OutEntries) const = 0;

	template <typename... TArgs>
	void Log(ELogLevel Level, std::string_view Category, std::format_string<TArgs...> Fmt, TArgs&&... Args)
	{
#if MAHO_WITH_LOGGING
		if (Level < GetLevel())
		{
			return;
		}
		LogRaw(Level, Category, std::format(Fmt, std::forward<TArgs>(Args)...));
#else
		(void)Level;
		(void)Category;
		(void)Fmt;
		((void)Args, ...);
#endif
	}

	template <typename... TArgs>
	void Trace(std::string_view Category, std::format_string<TArgs...> Fmt, TArgs&&... Args)
	{
		Log(ELogLevel::Trace, Category, Fmt, std::forward<TArgs>(Args)...);
	}

	template <typename... TArgs>
	void Debug(std::string_view Category, std::format_string<TArgs...> Fmt, TArgs&&... Args)
	{
		Log(ELogLevel::Debug, Category, Fmt, std::forward<TArgs>(Args)...);
	}

	template <typename... TArgs>
	void Info(std::string_view Category, std::format_string<TArgs...> Fmt, TArgs&&... Args)
	{
		Log(ELogLevel::Info, Category, Fmt, std::forward<TArgs>(Args)...);
	}

	template <typename... TArgs>
	void Warn(std::string_view Category, std::format_string<TArgs...> Fmt, TArgs&&... Args)
	{
		Log(ELogLevel::Warn, Category, Fmt, std::forward<TArgs>(Args)...);
	}

	template <typename... TArgs>
	void Error(std::string_view Category, std::format_string<TArgs...> Fmt, TArgs&&... Args)
	{
		Log(ELogLevel::Error, Category, Fmt, std::forward<TArgs>(Args)...);
	}

	template <typename... TArgs>
	void Critical(std::string_view Category, std::format_string<TArgs...> Fmt, TArgs&&... Args)
	{
		Log(ELogLevel::Critical, Category, Fmt, std::forward<TArgs>(Args)...);
	}
};

[[nodiscard]] inline ILog* GetLog() noexcept
{
	return GetService<ILog>();
}

} // namespace Maho

#if MAHO_WITH_LOGGING
#	define MAHO_LOG_INFO(Category, Fmt, ...)                                           \
		do {                                                                           \
			if (auto* MAHO_LogPtr = ::Maho::GetLog())                                  \
				MAHO_LogPtr->Info(Category, Fmt __VA_OPT__(,) __VA_ARGS__);            \
		} while (0)
#	define MAHO_LOG_WARN(Category, Fmt, ...)                                           \
		do {                                                                           \
			if (auto* MAHO_LogPtr = ::Maho::GetLog())                                  \
				MAHO_LogPtr->Warn(Category, Fmt __VA_OPT__(,) __VA_ARGS__);            \
		} while (0)
#	define MAHO_LOG_ERROR(Category, Fmt, ...)                                          \
		do {                                                                           \
			if (auto* MAHO_LogPtr = ::Maho::GetLog())                                  \
				MAHO_LogPtr->Error(Category, Fmt __VA_OPT__(,) __VA_ARGS__);           \
		} while (0)
#else
#	define MAHO_LOG_INFO(Category, Fmt, ...)  ((void)0)
#	define MAHO_LOG_WARN(Category, Fmt, ...)  ((void)0)
#	define MAHO_LOG_ERROR(Category, Fmt, ...) ((void)0)
#endif
