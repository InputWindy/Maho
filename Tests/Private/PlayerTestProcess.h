/// @file
/// @brief Isolated Windows player processes for CLI contract tests.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	include <Windows.h>
#else
#	error "The player child-process contracts require Windows."
#endif

namespace Maho::Test::PlayerProcess
{

/// @brief A unique scratch directory under the OS temp root, removed on scope exit.
class FScopedTempDirectory
{
public:
	FScopedTempDirectory()
	{
		std::error_code ErrorCode;
		const std::filesystem::path Root = std::filesystem::temp_directory_path(ErrorCode);
		if (ErrorCode)
		{
			return;
		}
		const auto Tick = static_cast<unsigned long long>(
			std::chrono::steady_clock::now().time_since_epoch().count());
		Path = Root / ("maho_me01_player_" + std::to_string(::GetCurrentProcessId()) + "_" + std::to_string(Tick));
		if (!std::filesystem::create_directory(Path, ErrorCode))
		{
			Path.clear();
		}
	}

	FScopedTempDirectory(const FScopedTempDirectory&)            = delete;
	FScopedTempDirectory& operator=(const FScopedTempDirectory&) = delete;

	~FScopedTempDirectory()
	{
		if (Path.empty())
		{
			return;
		}
		std::error_code ErrorCode;
		std::filesystem::remove_all(Path, ErrorCode);
	}

	[[nodiscard]] const std::filesystem::path& Get() const noexcept { return Path; }

private:
	std::filesystem::path Path;
};

[[nodiscard]] inline std::vector<std::byte> ReadFileBytes(const std::filesystem::path& Path)
{
	std::vector<std::byte> Bytes;
	std::ifstream          Stream(Path, std::ios::binary);
	if (!Stream)
	{
		return Bytes;
	}
	// `istreambuf_iterator<char>` yields `char`, and a `std::byte` is an ENUM CLASS in C++17+: there is no
	// implicit `char` -> `std::byte` conversion, so the bytes are copied through an explicit cast rather
	// than through `assign(first, last)` (which would try to store a `char` into a `std::byte`).
	std::vector<char> Raw;
	Raw.assign(std::istreambuf_iterator<char>(Stream), std::istreambuf_iterator<char>());
	Bytes.resize(Raw.size());
	std::transform(Raw.begin(), Raw.end(), Bytes.begin(),
		[](char Value) { return static_cast<std::byte>(Value); });
	return Bytes;
}

[[nodiscard]] inline std::string ReadFileText(const std::filesystem::path& Path)
{
	const std::vector<std::byte> Bytes = ReadFileBytes(Path);
	return std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
}

#if defined(_WIN32)

[[nodiscard]] inline std::wstring Utf8ToWide(std::string_view Text)
{
	if (Text.empty())
	{
		return {};
	}
	const int Length = ::MultiByteToWideChar(CP_UTF8, 0, Text.data(), static_cast<int>(Text.size()),
		nullptr, 0);
	if (Length <= 0)
	{
		return {};
	}
	std::wstring Wide(static_cast<std::size_t>(Length), L'\0');
	(void)::MultiByteToWideChar(CP_UTF8, 0, Text.data(), static_cast<int>(Text.size()), Wide.data(), Length);
	return Wide;
}

[[nodiscard]] inline std::string WideToUtf8(std::wstring_view Text)
{
	if (Text.empty())
	{
		return {};
	}
	const int Length = ::WideCharToMultiByte(CP_UTF8, 0, Text.data(), static_cast<int>(Text.size()),
		nullptr, 0, nullptr, nullptr);
	if (Length <= 0)
	{
		return {};
	}
	std::string Narrow(static_cast<std::size_t>(Length), '\0');
	(void)::WideCharToMultiByte(CP_UTF8, 0, Text.data(), static_cast<int>(Text.size()), Narrow.data(),
		Length, nullptr, nullptr);
	return Narrow;
}

/// @brief The directory this test binary lives in -- the ONE anchor every path below derives from (R11).
[[nodiscard]] inline std::filesystem::path GetExecutableDirectory()
{
	std::wstring Buffer(32768u, L'\0');
	const DWORD  Length = ::GetModuleFileNameW(nullptr, Buffer.data(),
		static_cast<DWORD>(Buffer.size()));
	if (Length == 0 || static_cast<std::size_t>(Length) >= Buffer.size())
	{
		return {};
	}
	Buffer.resize(static_cast<std::size_t>(Length));
	return std::filesystem::path(Buffer).parent_path();
}

/// @brief What one child process produced.
struct FChildResult
{
	bool          bStarted  = false;
	bool          bTimedOut = false;
	std::uint32_t ExitCode  = 0;
	std::string   StdOut;
	std::string   StdErr;

	/// @brief Both streams concatenated: a host may print a diagnostic on either one.
	[[nodiscard]] std::string Combined() const { return StdOut + "\n" + StdErr; }
	[[nodiscard]] bool        Succeeded() const noexcept { return bStarted && !bTimedOut && ExitCode == 0u; }
};

/// @brief Runs `Exe` with `Arguments`, capturing both streams into files under `WorkDirectory`.
///
/// Files (not pipes) on purpose: a child that writes a megabyte of log and blocks on a full pipe while the
/// parent is still waiting would deadlock a test harness, and this case spawns the same executable a dozen
/// times. The child's own working directory is `WorkDirectory`, so anything it writes lands in the fixture
/// and is deleted with it.
[[nodiscard]] inline FChildResult RunChildProcess(const std::filesystem::path& Exe,
	const std::vector<std::string>& Arguments, const std::filesystem::path& WorkDirectory,
	std::string_view Tag, std::uint32_t TimeoutMilliseconds)
{
	FChildResult Result;

	// ── the command line: every argument quoted, so a path with a space cannot become two arguments ──
	std::wstring CommandLine = L"\"" + Exe.wstring() + L"\"";
	for (const std::string& Argument : Arguments)
	{
		CommandLine += L" \"";
		CommandLine += Utf8ToWide(Argument);
		CommandLine += L"\"";
	}

	const std::filesystem::path OutPath = WorkDirectory / (std::string(Tag) + ".stdout.txt");
	const std::filesystem::path ErrPath = WorkDirectory / (std::string(Tag) + ".stderr.txt");

	SECURITY_ATTRIBUTES Security{};
	Security.nLength        = sizeof(Security);
	Security.bInheritHandle = TRUE;

	const HANDLE OutFile = ::CreateFileW(OutPath.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ,
		&Security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	const HANDLE ErrFile = ::CreateFileW(ErrPath.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ,
		&Security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (OutFile == INVALID_HANDLE_VALUE || ErrFile == INVALID_HANDLE_VALUE)
	{
		if (OutFile != INVALID_HANDLE_VALUE)
		{
			(void)::CloseHandle(OutFile);
		}
		if (ErrFile != INVALID_HANDLE_VALUE)
		{
			(void)::CloseHandle(ErrFile);
		}
		return Result;
	}

	STARTUPINFOW Startup{};
	Startup.cb         = sizeof(Startup);
	Startup.dwFlags    = STARTF_USESTDHANDLES;
	Startup.hStdOutput = OutFile;
	Startup.hStdError  = ErrFile;

	// The child gets a real, inheritable NUL device as stdin: `STARTF_USESTDHANDLES` with a null hand-me-down
	// stdout handle is the classic way to make `CreateProcess` fail with `ERROR_INVALID_HANDLE` in a test
	// harness that has no console.
	const HANDLE NulDevice = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
		&Security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	Startup.hStdInput = (NulDevice != INVALID_HANDLE_VALUE) ? NulDevice
															: ::GetStdHandle(STD_INPUT_HANDLE);

	PROCESS_INFORMATION Process{};
	const BOOL bCreated = ::CreateProcessW(Exe.wstring().c_str(), CommandLine.data(), nullptr, nullptr,
		TRUE, CREATE_NO_WINDOW, nullptr, WorkDirectory.wstring().c_str(), &Startup, &Process);

	// The child holds its own duplicates now; the parent's copies must be closed before reading.
	(void)::CloseHandle(OutFile);
	(void)::CloseHandle(ErrFile);
	if (NulDevice != INVALID_HANDLE_VALUE)
	{
		(void)::CloseHandle(NulDevice);
	}

	if (!bCreated)
	{
		return Result;
	}
	Result.bStarted = true;

	const DWORD WaitResult = ::WaitForSingleObject(Process.hProcess, TimeoutMilliseconds);
	if (WaitResult == WAIT_TIMEOUT)
	{
		Result.bTimedOut = true;
		(void)::TerminateProcess(Process.hProcess, 1u);
		(void)::WaitForSingleObject(Process.hProcess, 30000u);
	}

	DWORD ExitCode = 1u;
	(void)::GetExitCodeProcess(Process.hProcess, &ExitCode);
	Result.ExitCode = ExitCode;

	(void)::CloseHandle(Process.hThread);
	(void)::CloseHandle(Process.hProcess);

	Result.StdOut = ReadFileText(OutPath);
	Result.StdErr = ReadFileText(ErrPath);
	return Result;
}

#endif // _WIN32

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Reading the JSON report without a JSON dependency
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Finds `"Key"` (case-insensitive) and returns the offset just past its colon, or `npos`.
[[nodiscard]] inline std::size_t FindJsonValueOffset(std::string_view Text, std::string_view Key)
{
	const auto Lower = [](char Character) noexcept
	{
		return (Character >= 'A' && Character <= 'Z') ? static_cast<char>(Character - 'A' + 'a') : Character;
	};

	for (std::size_t Start = 0; Start + Key.size() + 2u <= Text.size(); ++Start)
	{
		if (Text[Start] != '"')
		{
			continue;
		}
		bool bMatched = true;
		for (std::size_t Index = 0; Index < Key.size(); ++Index)
		{
			if (Lower(Text[Start + 1u + Index]) != Lower(Key[Index]))
			{
				bMatched = false;
				break;
			}
		}
		if (!bMatched || Text[Start + 1u + Key.size()] != '"')
		{
			continue;
		}
		std::size_t Cursor = Start + 2u + Key.size();
		while (Cursor < Text.size() && (Text[Cursor] == ' ' || Text[Cursor] == '\t' || Text[Cursor] == '\r'
										  || Text[Cursor] == '\n'))
		{
			++Cursor;
		}
		if (Cursor < Text.size() && Text[Cursor] == ':')
		{
			++Cursor;
			while (Cursor < Text.size() && (Text[Cursor] == ' ' || Text[Cursor] == '\t'
											  || Text[Cursor] == '\r' || Text[Cursor] == '\n'))
			{
				++Cursor;
			}
			return Cursor;
		}
	}
	return std::string_view::npos;
}

/// @brief Reads a boolean member; `false` when the member is absent or is not a boolean.
[[nodiscard]] inline bool TryReadJsonBool(std::string_view Text, std::string_view Key, bool& OutValue)
{
	const std::size_t At = FindJsonValueOffset(Text, Key);
	if (At == std::string_view::npos)
	{
		return false;
	}
	if (Text.compare(At, 4u, "true") == 0)
	{
		OutValue = true;
		return true;
	}
	if (Text.compare(At, 5u, "false") == 0)
	{
		OutValue = false;
		return true;
	}
	return false;
}

/// @brief Reads an integer member; `false` when the member is absent or is not a number.
[[nodiscard]] inline bool TryReadJsonNumber(std::string_view Text, std::string_view Key, std::int64_t& OutValue)
{
	const std::size_t At = FindJsonValueOffset(Text, Key);
	if (At == std::string_view::npos || At >= Text.size())
	{
		return false;
	}
	std::size_t Cursor = At;
	const bool  bNegative = Text[Cursor] == '-';
	if (bNegative)
	{
		++Cursor;
	}
	if (Cursor >= Text.size() || Text[Cursor] < '0' || Text[Cursor] > '9')
	{
		return false;
	}
	std::int64_t Value = 0;
	while (Cursor < Text.size() && Text[Cursor] >= '0' && Text[Cursor] <= '9')
	{
		Value = (Value * 10) + static_cast<std::int64_t>(Text[Cursor] - '0');
		++Cursor;
	}
	OutValue = bNegative ? -Value : Value;
	return true;
}

/// @brief Reads a string member into `OutValue` (`false` when absent, or when it is not a JSON string).
[[nodiscard]] inline bool TryReadJsonString(std::string_view Text, std::string_view Key, std::string& OutValue)
{
	const std::size_t At = FindJsonValueOffset(Text, Key);
	if (At == std::string_view::npos || At >= Text.size() || Text[At] != '"')
	{
		return false;
	}
	std::string Value;
	for (std::size_t Cursor = At + 1u; Cursor < Text.size(); ++Cursor)
	{
		if (Text[Cursor] == '\\' && Cursor + 1u < Text.size())
		{
			Value.push_back(Text[Cursor + 1u]);
			++Cursor;
			continue;
		}
		if (Text[Cursor] == '"')
		{
			OutValue = std::move(Value);
			return true;
		}
		Value.push_back(Text[Cursor]);
	}
	return false;
}

} // namespace Maho::Test::PlayerProcess
