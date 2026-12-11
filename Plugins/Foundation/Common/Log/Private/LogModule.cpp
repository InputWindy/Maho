#include <Core/Base/Fatal.h>
#include <Core/Module/Module.h>
#include <Core/Task/ThreadedServer.h>
#include <Config/IConfig.h>
#include <Log/ILog.h>
#include <Paths/IPaths.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <Windows.h>
#endif

namespace
{

inline constexpr std::size_t   KRingCapacity       = 2048;
#if MAHO_WITH_LOGGING
inline constexpr std::uint64_t KMaxLogFileBytes    = 5u * 1024u * 1024u; // 5 MiB
inline constexpr int           KMaxLogBackupCount  = 3;
#endif

class FLogModule;
std::atomic<FLogModule*> GActiveLogModule{ nullptr };

#if MAHO_WITH_LOGGING
[[nodiscard]] const char* LevelTag(Maho::ELogLevel Level) noexcept
{
	switch (Level)
	{
	case Maho::ELogLevel::Trace:    return "TRACE";
	case Maho::ELogLevel::Debug:    return "DEBUG";
	case Maho::ELogLevel::Info:     return "INFO ";
	case Maho::ELogLevel::Warn:     return "WARN ";
	case Maho::ELogLevel::Error:    return "ERROR";
	case Maho::ELogLevel::Critical: return "CRIT ";
	}
	return "INFO ";
}

[[nodiscard]] const char* LevelAnsiColor(Maho::ELogLevel Level) noexcept
{
	switch (Level)
	{
	case Maho::ELogLevel::Trace:    return "\x1b[90m";    // Bright black / gray
	case Maho::ELogLevel::Debug:    return "\x1b[36m";    // Cyan
	case Maho::ELogLevel::Info:     return "\x1b[32m";    // Green
	case Maho::ELogLevel::Warn:     return "\x1b[33m";    // Yellow
	case Maho::ELogLevel::Error:    return "\x1b[31m";    // Red
	case Maho::ELogLevel::Critical: return "\x1b[1;97;41m"; // Bold white on red
	}
	return "\x1b[0m";
}
#endif // MAHO_WITH_LOGGING

[[nodiscard]] std::string FormatTimestampNow()
{
	using FClock = std::chrono::system_clock;
	const auto Now = FClock::now();
	const auto Ms  = std::chrono::duration_cast<std::chrono::milliseconds>(Now.time_since_epoch()) % 1000;
	const std::time_t RawTime = FClock::to_time_t(Now);

	std::tm LocalTm{};
#if defined(_WIN32)
	(void)localtime_s(&LocalTm, &RawTime);
#else
	(void)localtime_r(&RawTime, &LocalTm);
#endif

	char Buffer[32] = {};
	const int Written = std::snprintf(
		Buffer,
		sizeof(Buffer),
		"%04d-%02d-%02d %02d:%02d:%02d.%03d",
		LocalTm.tm_year + 1900,
		LocalTm.tm_mon + 1,
		LocalTm.tm_mday,
		LocalTm.tm_hour,
		LocalTm.tm_min,
		LocalTm.tm_sec,
		static_cast<int>(Ms.count()));
	if (Written <= 0)
	{
		return {};
	}
	const std::size_t Length = static_cast<std::size_t>(Written) < sizeof(Buffer)
		? static_cast<std::size_t>(Written)
		: (sizeof(Buffer) - 1);
	return std::string(Buffer, Length);
}

/// @brief The console-variable name that owns the console stream selection.
inline constexpr std::string_view KConsoleStreamCVar = "Log.ConsoleStream";

/// @brief The accepted `Log.ConsoleStream` tokens (`stdout` / `stderr` / `none`).
[[nodiscard]] constexpr const char* ConsoleStreamName(Maho::ELogConsoleStreamType StreamType) noexcept
{
	switch (StreamType)
	{
	case Maho::ELogConsoleStreamType::Stdout: return "stdout";
	case Maho::ELogConsoleStreamType::Stderr: return "stderr";
	case Maho::ELogConsoleStreamType::None:   return "none";
	}
	return "stdout";
}

/// @brief Parses one `Log.ConsoleStream` token; `false` for anything that is not exactly one of the three.
///
/// A rejected value keeps the previous stream (and is reported as an error where a logger exists): the
/// engine never guesses which stream an unparsable string "probably" meant.
[[nodiscard]] bool ParseConsoleStreamName(std::string_view Name,
	Maho::ELogConsoleStreamType& OutStreamType) noexcept
{
	if (Name == "stdout")
	{
		OutStreamType = Maho::ELogConsoleStreamType::Stdout;
		return true;
	}
	if (Name == "stderr")
	{
		OutStreamType = Maho::ELogConsoleStreamType::Stderr;
		return true;
	}
	if (Name == "none")
	{
		OutStreamType = Maho::ELogConsoleStreamType::None;
		return true;
	}
	return false;
}

/// @brief The DEFAULT SEED of `Log.ConsoleStream` from `MAHO_LOG_STDERR=<non-empty, not "0">`.
///
/// Status: BOOTSTRAP ONLY — a deprecated default-value seed, not a switch. `Log.ConsoleStream` (declared in
/// `Startup`) is the one source that decides the console stream; this function only chooses the value that
/// variable is REGISTERED with, so a host that has always exported the environment variable keeps working
/// without an INI change. It cannot override a configured `Log.ConsoleStream`.
///
/// Removal condition (the only thing blocking deletion): the stdio MCP host must set
/// `Log.ConsoleStream=stderr` in its own `Config/*.ini` `[ConsoleVariables]` section instead of exporting
/// this variable. Concretely: `Samples/AgentHost/Config/AgentHost.ini` (its `--mcp-stdio` path) and
/// external headless launcher scripts must carry the INI key, and the client JSON
/// (`README.md` / `docs/MCP_CLIENT_GUIDE.md`) must drop the `env` block. The moment those four files carry
/// the INI key, this function and its two call sites are deleted and the CVar default becomes the literal
/// `stdout`. It is unconditional (not behind `MAHO_WITH_LOGGING`) because the console STREAM selection is a
/// host-facing contract in every configuration.
[[nodiscard]] bool ConsoleStreamFromEnvironment() noexcept
{
#if defined(_MSC_VER)
	// `getenv` is deprecated by the CRT (C4996); `_dupenv_s` is the documented replacement and this
	// module builds warning-clean, so the safe variant it is.
	char*  Value  = nullptr;
	size_t Length = 0;
	if (::_dupenv_s(&Value, &Length, "MAHO_LOG_STDERR") != 0 || Value == nullptr)
	{
		return false;
	}
	const bool bStderr = !(Value[0] == '\0' || (Value[0] == '0' && Value[1] == '\0'));
	std::free(Value);
	return bStderr;
#else
	const char* Value = std::getenv("MAHO_LOG_STDERR");
	if (Value == nullptr || Value[0] == '\0')
	{
		return false;
	}
	return !(Value[0] == '0' && Value[1] == '\0');
#endif
}

#if MAHO_WITH_LOGGING
[[nodiscard]] FILE* ConsoleStreamHandle(Maho::ELogConsoleStreamType StreamType) noexcept
{
	switch (StreamType)
	{
	case Maho::ELogConsoleStreamType::Stdout: return stdout;
	case Maho::ELogConsoleStreamType::Stderr: return stderr;
	case Maho::ELogConsoleStreamType::None:   return nullptr;
	}
	return stdout;
}

[[nodiscard]] bool EnableConsoleUtf8AndAnsi(Maho::ELogConsoleStreamType StreamType) noexcept
{
#if defined(_WIN32)
	(void)SetConsoleOutputCP(CP_UTF8);
	const DWORD StreamId = (StreamType == Maho::ELogConsoleStreamType::Stderr) ? STD_ERROR_HANDLE
																			 : STD_OUTPUT_HANDLE;
	HANDLE      Stream   = GetStdHandle(StreamId);
	if (Stream == nullptr || Stream == INVALID_HANDLE_VALUE)
	{
		return false;
	}
	DWORD Mode = 0;
	if (GetConsoleMode(Stream, &Mode) == 0)
	{
		return false;
	}
	Mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
	return SetConsoleMode(Stream, Mode) != 0;
#else
	(void)StreamType;
	return true;
#endif
}
#endif // MAHO_WITH_LOGGING

class FLogModule final
	: public Maho::IModule
	, public Maho::ILog
{
public:
	FLogModule()
		: LogServer("Log")
	{
		// The console stream is resolved in `Startup` — ONE place, after the service exists — from
		// `Log.ConsoleStream` (see `ResolveConsoleStream`). Nothing is read here: a constructor-time read
		// was the second place the stream could be decided, and it could not report a rejected value
		// because no logger exists yet.
	}

	bool Startup(Maho::FModuleContext& Context) override
	{
		NextSequence.store(1, std::memory_order_relaxed);
		MinLevel.store(static_cast<std::uint8_t>(Maho::ELogLevel::Info), std::memory_order_relaxed);

		{
			std::lock_guard Lock(RingMutex);
			RingBuffer.clear();
		}

		if (!LogServer.Initialize())
		{
			return false;
		}

#if MAHO_WITH_LOGGING
		// One per stream: switching streams at runtime must not depend on re-probing the console.
		bStdoutAnsi = EnableConsoleUtf8AndAnsi(Maho::ELogConsoleStreamType::Stdout);
		bStderrAnsi = EnableConsoleUtf8AndAnsi(Maho::ELogConsoleStreamType::Stderr);

		std::filesystem::path ResolvedLogPath;
		if (Maho::IPaths* Paths = Maho::GetPaths())
		{
			ResolvedLogPath = Paths->Resolve("Saved/Logs/Maho.log");
		}
		if (ResolvedLogPath.empty())
		{
			ResolvedLogPath = std::filesystem::path("Saved") / "Logs" / "Maho.log";
		}

		LogServer.Invoke([this, Path = std::move(ResolvedLogPath)]() mutable
		{
			LogFilePath = std::move(Path);
			OpenLogFileOnServer();
		});
#endif

		if (!Context.Services.Register<Maho::ILog>(this))
		{
			LogServer.Shutdown();
			return false;
		}

		// The console stream is decided HERE, once, after the service exists (so a rejected value can be
		// reported). It must happen before the first line anyone else writes, which is exactly why it runs
		// before `GActiveLogModule` is published.
		ResolveConsoleStream();

		GActiveLogModule.store(this, std::memory_order_release);
		Maho::SetErrorSink(&FLogModule::ErrorSinkCallback);
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Maho::SetErrorSink(nullptr);
		GActiveLogModule.store(nullptr, std::memory_order_release);

		Context.Services.Unregister<Maho::ILog>(this);

		if (LogServer.IsRunning())
		{
			LogServer.Flush();
#if MAHO_WITH_LOGGING
			LogServer.Invoke([this]()
			{
				CloseLogFileOnServer();
			});
#endif
			LogServer.Shutdown();
		}

		std::lock_guard Lock(RingMutex);
		RingBuffer.clear();
	}

	void SetLevel(Maho::ELogLevel InMinLevel) noexcept override
	{
		MinLevel.store(static_cast<std::uint8_t>(InMinLevel), std::memory_order_release);
	}

	Maho::ELogLevel GetLevel() const noexcept override
	{
		return static_cast<Maho::ELogLevel>(MinLevel.load(std::memory_order_acquire));
	}

	void SetConsoleStream(Maho::ELogConsoleStreamType StreamType) noexcept override
	{
		ConsoleStream.store(static_cast<std::uint8_t>(StreamType), std::memory_order_release);
	}

	Maho::ELogConsoleStreamType GetConsoleStream() const noexcept override
	{
		return static_cast<Maho::ELogConsoleStreamType>(ConsoleStream.load(std::memory_order_acquire));
	}

	void LogRaw(Maho::ELogLevel Level, std::string_view Category, std::string_view Message) override
	{
		if (Level < GetLevel())
		{
			return;
		}

		Maho::FLogEntry Entry;
		Entry.Sequence  = NextSequence.fetch_add(1, std::memory_order_relaxed);
		Entry.Level     = Level;
		Entry.Timestamp = FormatTimestampNow();
		Entry.Category.assign(Category.data(), Category.size());
		Entry.Message.assign(Message.data(), Message.size());

		{
			std::lock_guard Lock(RingMutex);
			if (RingBuffer.size() >= KRingCapacity)
			{
				RingBuffer.pop_front();
			}
			RingBuffer.push_back(Entry);
		}

#if MAHO_WITH_LOGGING
		if (LogServer.IsRunning())
		{
			LogServer.Post([this, Captured = std::move(Entry)]()
			{
				WriteEntryOnServer(Captured);
			});
		}
#else
		(void)Entry;
#endif
	}

	void Flush() override
	{
		if (!LogServer.IsRunning())
		{
			return;
		}
#if MAHO_WITH_LOGGING
		LogServer.Post([this]()
		{
			if (LogFile.is_open())
			{
				LogFile.flush();
			}
			// Both console streams, unconditionally: switching the stream must never leave a line behind
			// in the OTHER one (a `stdio` host flushes `stderr` right before it answers a request).
			std::fflush(stdout);
			std::fflush(stderr);
		});
#endif
		LogServer.Flush();
	}

	void CopyRecentEntries(std::uint64_t AfterSequence, std::vector<Maho::FLogEntry>& OutEntries) const override
	{
		OutEntries.clear();
		std::lock_guard Lock(RingMutex);
		for (const Maho::FLogEntry& Entry : RingBuffer)
		{
			if (Entry.Sequence > AfterSequence)
			{
				OutEntries.push_back(Entry);
			}
		}
	}

private:
	/// @brief Resolves the console stream from `Log.ConsoleStream` and stores it.
	///
	/// Precedence, and there is no third path:
	///   1. `Log.ConsoleStream` — registered here, so `Config/*.ini`'s `[ConsoleVariables]` section (or any
	///      later `IConsoleVariable::SetString`) decides it;
	///   2. the environment seed (see `ConsoleStreamFromEnvironment`) as the variable's DEFAULT only, kept
	///      so an existing stdio host that exports the variable keeps its `stdout`-clean startup;
	///   3. `stdout`, the documented default of `ELogConsoleStreamType` when neither says anything.
	/// `ILog::SetConsoleStream` overrides the live value for the rest of the process (an explicit runtime
	/// request beats a configuration default), and never writes back into the variable.
	void ResolveConsoleStream()
	{
		const Maho::ELogConsoleStreamType Seed = ConsoleStreamFromEnvironment()
			? Maho::ELogConsoleStreamType::Stderr
			: Maho::ELogConsoleStreamType::Stdout;
		Maho::ELogConsoleStreamType Resolved = Seed;

		if (Maho::ICVarRegistry* Registry = Maho::GetCVarRegistry())
		{
			const Maho::IConsoleVariable* Variable = Registry->RegisterString(KConsoleStreamCVar,
				ConsoleStreamName(Seed),
				"Console log stream: stdout | stderr | none. The rotating file log is unaffected.",
				Maho::ECVarFlags::None);
			if (Variable != nullptr && !ParseConsoleStreamName(Variable->GetString(), Resolved))
			{
				MAHO_LOG_ERROR("Log", "{}='{}' is not stdout | stderr | none: keeping '{}'",
					KConsoleStreamCVar, Variable->GetString(), ConsoleStreamName(Seed));
				Resolved = Seed;
			}
		}

		SetConsoleStream(Resolved);
		MAHO_LOG_INFO("Log", "console stream: {}", ConsoleStreamName(Resolved));
	}

	static void ErrorSinkCallback(bool bFatal, const char* Message)
	{
		FLogModule* Instance = GActiveLogModule.load(std::memory_order_acquire);
		if (Instance == nullptr)
		{
			return;
		}

		const Maho::ELogLevel Level = bFatal ? Maho::ELogLevel::Critical : Maho::ELogLevel::Error;
		const std::string_view Text = (Message != nullptr) ? std::string_view(Message) : std::string_view("(null)");
		Instance->LogRaw(Level, "Core", Text);
		if (bFatal)
		{
			Instance->Flush();
		}
	}

#if MAHO_WITH_LOGGING
	void OpenLogFileOnServer()
	{
		CloseLogFileOnServer();
		if (LogFilePath.empty())
		{
			return;
		}

		std::error_code ErrorCode;
		const std::filesystem::path ParentDir = LogFilePath.parent_path();
		if (!ParentDir.empty())
		{
			(void)std::filesystem::create_directories(ParentDir, ErrorCode);
		}

		ErrorCode.clear();
		if (std::filesystem::exists(LogFilePath, ErrorCode) && !ErrorCode)
		{
			const std::uint64_t ExistingSize = std::filesystem::file_size(LogFilePath, ErrorCode);
			if (!ErrorCode && ExistingSize >= KMaxLogFileBytes)
			{
				RotateLogFilesOnServer();
			}
		}

		LogFile.open(LogFilePath, std::ios::binary | std::ios::app);
		if (LogFile.is_open())
		{
			ErrorCode.clear();
			const std::uint64_t Size = std::filesystem::file_size(LogFilePath, ErrorCode);
			CurrentFileBytes = ErrorCode ? 0u : Size;
		}
		else
		{
			CurrentFileBytes = 0u;
		}
	}

	void CloseLogFileOnServer()
	{
		if (LogFile.is_open())
		{
			LogFile.flush();
			LogFile.close();
		}
		CurrentFileBytes = 0u;
	}

	[[nodiscard]] std::filesystem::path MakeBackupPath(int Index) const
	{
		std::filesystem::path Backup = LogFilePath;
		Backup += ".";
		Backup += std::to_string(Index);
		return Backup;
	}

	void RotateLogFilesOnServer()
	{
		CloseLogFileOnServer();
		if (LogFilePath.empty())
		{
			return;
		}

		std::error_code ErrorCode;
		const std::filesystem::path Oldest = MakeBackupPath(KMaxLogBackupCount);
		(void)std::filesystem::remove(Oldest, ErrorCode);

		for (int Index = KMaxLogBackupCount - 1; Index >= 1; --Index)
		{
			const std::filesystem::path Source = MakeBackupPath(Index);
			const std::filesystem::path Target = MakeBackupPath(Index + 1);
			ErrorCode.clear();
			if (std::filesystem::exists(Source, ErrorCode) && !ErrorCode)
			{
				ErrorCode.clear();
				std::filesystem::rename(Source, Target, ErrorCode);
			}
		}

		ErrorCode.clear();
		if (std::filesystem::exists(LogFilePath, ErrorCode) && !ErrorCode)
		{
			ErrorCode.clear();
			std::filesystem::rename(LogFilePath, MakeBackupPath(1), ErrorCode);
		}
	}

	void WriteEntryOnServer(const Maho::FLogEntry& Entry)
	{
		const char* Tag = LevelTag(Entry.Level);

		std::string PlainLine;
		PlainLine.reserve(Entry.Timestamp.size() + Entry.Category.size() + Entry.Message.size() + 18);
		PlainLine.push_back('[');
		PlainLine.append(Entry.Timestamp);
		PlainLine.append("] [");
		PlainLine.append(Tag);
		PlainLine.append("] [");
		PlainLine.append(Entry.Category);
		PlainLine.append("] ");
		PlainLine.append(Entry.Message);
		PlainLine.push_back('\n');

		// Console output (with ANSI color when that stream supports it). The stream is re-read per line:
		// the selection is one atomic, and a host flips it exactly once at start-up.
		const Maho::ELogConsoleStreamType StreamType = GetConsoleStream();
		if (FILE* Stream = ConsoleStreamHandle(StreamType))
		{
			const bool bUseAnsiColor = (StreamType == Maho::ELogConsoleStreamType::Stderr) ? bStderrAnsi
																						  : bStdoutAnsi;
			if (bUseAnsiColor)
			{
				const char* Color = LevelAnsiColor(Entry.Level);
				std::fprintf(Stream, "%s%s\x1b[0m", Color, PlainLine.c_str());
			}
			else
			{
				std::fwrite(PlainLine.data(), 1, PlainLine.size(), Stream);
			}
			if (Entry.Level >= Maho::ELogLevel::Warn)
			{
				std::fflush(Stream);
			}
		}

#if defined(_WIN32)
		if (IsDebuggerPresent() != 0)
		{
			OutputDebugStringA(PlainLine.c_str());
		}
#endif

		// Rotating file output.
		if (LogFile.is_open())
		{
			if (CurrentFileBytes + PlainLine.size() > KMaxLogFileBytes)
			{
				RotateLogFilesOnServer();
				LogFile.open(LogFilePath, std::ios::binary | std::ios::trunc);
				CurrentFileBytes = 0u;
			}
			if (LogFile.is_open())
			{
				LogFile.write(PlainLine.data(), static_cast<std::streamsize>(PlainLine.size()));
				CurrentFileBytes += static_cast<std::uint64_t>(PlainLine.size());
				if (Entry.Level >= Maho::ELogLevel::Error)
				{
					LogFile.flush();
				}
			}
		}
	}
#endif // MAHO_WITH_LOGGING

	Maho::FThreadedServer      LogServer;
	std::atomic<std::uint8_t>  MinLevel{ static_cast<std::uint8_t>(Maho::ELogLevel::Info) };
	std::atomic<std::uint64_t> NextSequence{ 1 };
	std::atomic<std::uint8_t>  ConsoleStream{ static_cast<std::uint8_t>(
		Maho::ELogConsoleStreamType::Stdout) };

	mutable std::mutex         RingMutex;
	std::deque<Maho::FLogEntry> RingBuffer;

#if MAHO_WITH_LOGGING
	bool                       bStdoutAnsi     = false;
	bool                       bStderrAnsi     = false;
	std::filesystem::path      LogFilePath;
	std::ofstream              LogFile;
	std::uint64_t              CurrentFileBytes = 0u;
#endif
};

const char* const KLogDependencies[] = { "Paths", "Config", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FLogModule, "Log", KLogDependencies)
