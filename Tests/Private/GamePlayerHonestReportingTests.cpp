/// @file
/// @brief `GamePlayer.HonestReporting` -- `MahoGamePlayer.exe` driven as a CHILD PROCESS: the honest-failure
///        and input-protection matrix of ME-01 §1.4, end to end, against the shipped command line.
///
/// WHY A CHILD PROCESS, AND WHY THIS CASE IS DIFFERENT FROM EVERY OTHER ONE.
/// The other cases grade a MECHANISM through a service pointer. This one grades a PROGRAM: its exit code,
/// the files it did or did not write, and the report it published. Those are exactly the properties a
/// shipped game host has and an in-process test cannot observe:
///
///   * **A non-zero exit code is the only honest signal.** A player that renders nothing, reports
///     `captured: true` and exits 0 is worse than one that crashes, because a pipeline believes it. Every
///     negative below therefore asserts the EXIT CODE, not a log line.
///   * **An input is never written, whatever the arguments were.** The player protects every declared input
///     (`--content-dir`, `--pak`) BEFORE it resolves a conflict, so even a nonsense command line must leave
///     the input byte-identical. This case hashes the input tree before and after EVERY negative run.
///   * **A stale screenshot must never be reported as this run's capture.** The failure path writes to an
///     attempt-unique temp file and only renames it after the bytes and their SHA-256 check out, so a PNG
///     left over from an earlier run can never be mistaken for a fresh frame. The case seeds exactly that
///     leftover and proves it is neither overwritten nor claimed.
///   * **The success claim must be checkable.** The demo capture is verified BOTH ways: the PNG's own IHDR
///     (640x360) and the SHA-256 of the bytes the player says it wrote are recomputed here from the file.
///
/// NO MACHINE PATH EVER ENTERS THIS FILE (R11): the executable is located NEXT TO THIS TEST BINARY
/// (`GetModuleFileNameW`), every fixture is created under the OS temp root at run time, and everything the
/// child process reads or writes is named by an absolute path derived from those two. The child's working
/// directory is the scratch directory, so a stray log it writes lands inside the fixture and is removed
/// with it.
///
/// THE CLI CONTRACT THIS CASE ASSUMES is the one in the ME-01 §1.4 / U5 plan: `--version`, `--demo`,
/// `--headless`, `--width=`, `--height=`, `--frames=`, `--content-dir=`, `--pak=`, `--capture=`,
/// `--runtime-report=`, `--shader-library=`, `--script=`, `--require-script`, `--no-scripts`, `--fixed-dt=`,
/// `--input-events=`, `--save-file=`.
#include "TestFramework.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#	define NOMINMAX
#	define WIN32_LEAN_AND_MEAN
#	include <Windows.h>
#else
#	error "GamePlayer.HonestReporting spawns a child process and is a Windows acceptance case."
#endif

namespace
{

using namespace ::Maho::Test;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) SHA-256 -- the case has to recompute the digest the player publishes, so it owns one
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A self-contained SHA-256 (FIPS 180-4), streaming, hex output.
///
/// Deliberately an in-file implementation: the suite may link `MahoRuntime` + header-only `*.Interfaces` +
/// `Math` and nothing else (R3), and a `bcrypt.lib` link edge added for one test would be a link edge in a
/// shipped build's dependency audit. The digest is verified by construction: the two published anchors at
/// the bottom of this file (`""` and `"abc"`) are the FIPS 180-4 vectors, so a broken implementation fails
/// the case before it can judge the player.
class FSha256
{
public:
	void Update(std::span<const std::byte> Bytes)
	{
		TotalBytes += static_cast<std::uint64_t>(Bytes.size());
		std::size_t Offset = 0;
		while (Offset < Bytes.size())
		{
			const std::size_t Take = (std::min)(Buffer.size() - BufferSize, Bytes.size() - Offset);
			std::copy_n(Bytes.data() + Offset, Take, Buffer.data() + BufferSize);
			BufferSize += Take;
			Offset += Take;
			if (BufferSize == Buffer.size())
			{
				Compress(Buffer.data());
				BufferSize = 0;
			}
		}
	}

	/// @brief 64 lowercase hexadecimal characters (the spelling every manifest / report uses).
	[[nodiscard]] std::string HexDigest()
	{
		// Padding: 0x80, then zeros until the block is 56 bytes long, then the bit length as a
		// big-endian 64-bit value. `Tail` is at most 1 + 63 + 8 bytes, so it always covers the worst case
		// (a 56-byte buffer, which needs a whole extra block).
		const std::uint64_t       BitLength = TotalBytes * 8u;
		std::array<std::byte, 72> Tail{};
		Tail[0] = std::byte{ 0x80 };
		const std::size_t ZeroCount =
			(BufferSize + 9u <= 64u) ? (64u - BufferSize - 9u) : (128u - BufferSize - 9u);
		std::size_t TailBytes = 1u + ZeroCount;
		for (int Shift = 56; Shift >= 0; Shift -= 8)
		{
			Tail[TailBytes++] = static_cast<std::byte>((BitLength >> static_cast<unsigned>(Shift)) & 0xFFu);
		}
		Update(std::span<const std::byte>(Tail.data(), TailBytes));

		static constexpr char KDigits[] = "0123456789abcdef";
		std::string           Hex;
		Hex.reserve(64u);
		for (const std::uint32_t Word : State)
		{
			for (int Shift = 28; Shift >= 0; Shift -= 4)
			{
				Hex.push_back(KDigits[(Word >> static_cast<unsigned>(Shift)) & 0x0Fu]);
			}
		}
		return Hex;
	}

private:
	static constexpr std::uint32_t RotateRight(std::uint32_t Value, unsigned Bits) noexcept
	{
		return (Value >> Bits) | (Value << (32u - Bits));
	}

	void Compress(const std::byte* Block)
	{
		static constexpr std::array<std::uint32_t, 64> KConstants = {
			0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
			0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
			0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
			0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
			0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
			0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
			0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
			0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
			0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
			0xc67178f2u };

		std::array<std::uint32_t, 64> Words{};
		for (std::size_t Index = 0; Index < 16u; ++Index)
		{
			const std::size_t At = Index * 4u;
			Words[Index] = (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Block[At])) << 24u)
				| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Block[At + 1u])) << 16u)
				| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Block[At + 2u])) << 8u)
				| static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Block[At + 3u]));
		}
		for (std::size_t Index = 16u; Index < 64u; ++Index)
		{
			const std::uint32_t S0 = RotateRight(Words[Index - 15u], 7u) ^ RotateRight(Words[Index - 15u], 18u)
				^ (Words[Index - 15u] >> 3u);
			const std::uint32_t S1 = RotateRight(Words[Index - 2u], 17u) ^ RotateRight(Words[Index - 2u], 19u)
				^ (Words[Index - 2u] >> 10u);
			Words[Index] = Words[Index - 16u] + S0 + Words[Index - 7u] + S1;
		}

		std::uint32_t A = State[0];
		std::uint32_t B = State[1];
		std::uint32_t C = State[2];
		std::uint32_t D = State[3];
		std::uint32_t E = State[4];
		std::uint32_t F = State[5];
		std::uint32_t G = State[6];
		std::uint32_t H = State[7];

		for (std::size_t Index = 0; Index < 64u; ++Index)
		{
			const std::uint32_t S1  = RotateRight(E, 6u) ^ RotateRight(E, 11u) ^ RotateRight(E, 25u);
			const std::uint32_t Ch  = (E & F) ^ (~E & G);
			const std::uint32_t T1  = H + S1 + Ch + KConstants[Index] + Words[Index];
			const std::uint32_t S0  = RotateRight(A, 2u) ^ RotateRight(A, 13u) ^ RotateRight(A, 22u);
			const std::uint32_t Maj = (A & B) ^ (A & C) ^ (B & C);
			const std::uint32_t T2  = S0 + Maj;

			H = G;
			G = F;
			F = E;
			E = D + T1;
			D = C;
			C = B;
			B = A;
			A = T1 + T2;
		}

		State[0] += A;
		State[1] += B;
		State[2] += C;
		State[3] += D;
		State[4] += E;
		State[5] += F;
		State[6] += G;
		State[7] += H;
	}

	std::array<std::uint32_t, 8> State = { 0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
		0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u };
	std::array<std::byte, 64>    Buffer{};
	std::size_t                  BufferSize = 0;
	std::uint64_t                TotalBytes = 0;
};

/// @brief The hexadecimal SHA-256 of a byte range.
[[nodiscard]] std::string Sha256Hex(std::span<const std::byte> Bytes)
{
	FSha256 Hasher;
	Hasher.Update(Bytes);
	return Hasher.HexDigest();
}

/// @brief The hexadecimal SHA-256 of a string (used for the digest's own FIPS self-check).
[[nodiscard]] std::string Sha256Hex(std::string_view Text)
{
	return Sha256Hex(std::as_bytes(std::span<const char>(Text.data(), Text.size())));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Files, directories and the child process
// ══════════════════════════════════════════════════════════════════════════════════════════════════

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
		Path = Root / ("maho_me01_player_" + std::to_string(Tick));
		std::filesystem::remove_all(Path, ErrorCode);
		std::filesystem::create_directories(Path, ErrorCode);
		if (ErrorCode)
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

[[nodiscard]] std::vector<std::byte> ReadFileBytes(const std::filesystem::path& Path)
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

[[nodiscard]] std::string ReadFileText(const std::filesystem::path& Path)
{
	const std::vector<std::byte> Bytes = ReadFileBytes(Path);
	return std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
}

[[nodiscard]] bool WriteFileBytes(const std::filesystem::path& Path, std::span<const std::byte> Bytes)
{
	std::error_code ErrorCode;
	std::filesystem::create_directories(Path.parent_path(), ErrorCode);
	if (ErrorCode)
	{
		return false;
	}
	std::ofstream Stream(Path, std::ios::binary | std::ios::trunc);
	if (!Stream)
	{
		return false;
	}
	Stream.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
	return static_cast<bool>(Stream);
}

[[nodiscard]] bool WriteFileText(const std::filesystem::path& Path, std::string_view Text)
{
	return WriteFileBytes(Path, std::as_bytes(std::span<const char>(Text.data(), Text.size())));
}

/// @brief One file of a fixture tree: its relative path and the SHA-256 of its bytes.
struct FFileDigest
{
	std::string RelativePath;
	std::string Sha256;
	std::size_t Size = 0;
};

/// @brief Every regular file under `Root`, digest-sorted by relative path (the "was the input touched" oracle).
[[nodiscard]] std::vector<FFileDigest> DigestTree(const std::filesystem::path& Root)
{
	std::vector<FFileDigest> Files;
	if (Root.empty())
	{
		return Files;
	}
	std::error_code ErrorCode;
	for (const std::filesystem::directory_entry& Entry :
		std::filesystem::recursive_directory_iterator(Root, ErrorCode))
	{
		if (ErrorCode || !Entry.is_regular_file(ErrorCode) || ErrorCode)
		{
			continue;
		}
		const std::u8string Relative = Entry.path().lexically_relative(Root).u8string();
		const std::vector<std::byte> Bytes = ReadFileBytes(Entry.path());
		Files.push_back(FFileDigest{ std::string(reinterpret_cast<const char*>(Relative.data()), Relative.size()),
			Sha256Hex(Bytes), Bytes.size() });
	}
	std::sort(Files.begin(), Files.end(), [](const FFileDigest& Left, const FFileDigest& Right)
	{
		return Left.RelativePath < Right.RelativePath;
	});
	return Files;
}

/// @brief Asserts every file under `Root` still has the digest it had in `Before`.
void CheckTreeUnchanged(FCaseContext& Context, const std::filesystem::path& Root,
	const std::vector<FFileDigest>& Before, std::string_view What)
{
	const std::vector<FFileDigest> After = DigestTree(Root);
	MAHO_TEST_CHECK_MSG(Context, After.size() == Before.size(),
		std::string(What) + ": the input tree gained or lost a file ("
			+ std::to_string(Before.size()) + " -> " + std::to_string(After.size())
			+ ") -- a declared input is READ-ONLY, whatever the command line said");
	for (std::size_t Index = 0; Index < Before.size() && Index < After.size(); ++Index)
	{
		MAHO_TEST_CHECK_MSG(Context, After[Index].RelativePath == Before[Index].RelativePath,
			std::string(What) + ": an input file was renamed: '" + Before[Index].RelativePath + "' -> '"
				+ After[Index].RelativePath + "'");
		MAHO_TEST_CHECK_MSG(Context, After[Index].Sha256 == Before[Index].Sha256,
			std::string(What) + ": input file '" + Before[Index].RelativePath
				+ "' was MODIFIED (sha256 " + Before[Index].Sha256 + " -> " + After[Index].Sha256 + ")");
	}
}

#if defined(_WIN32)

[[nodiscard]] std::wstring Utf8ToWide(std::string_view Text)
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

[[nodiscard]] std::string WideToUtf8(std::wstring_view Text)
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
[[nodiscard]] std::filesystem::path GetExecutableDirectory()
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
[[nodiscard]] FChildResult RunChildProcess(const std::filesystem::path& Exe,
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
[[nodiscard]] std::size_t FindJsonValueOffset(std::string_view Text, std::string_view Key)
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
[[nodiscard]] bool TryReadJsonBool(std::string_view Text, std::string_view Key, bool& OutValue)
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
[[nodiscard]] bool TryReadJsonNumber(std::string_view Text, std::string_view Key, std::int64_t& OutValue)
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
[[nodiscard]] bool TryReadJsonString(std::string_view Text, std::string_view Key, std::string& OutValue)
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

/// @brief `true` when this text contains `Needle` as a substring, case-insensitively.
[[nodiscard]] bool ContainsFold(std::string_view Text, std::string_view Needle)
{
	if (Needle.empty() || Needle.size() > Text.size())
	{
		return false;
	}
	const auto Lower = [](char Character) noexcept
	{
		return (Character >= 'A' && Character <= 'Z') ? static_cast<char>(Character - 'A' + 'a') : Character;
	};
	for (std::size_t Start = 0; Start + Needle.size() <= Text.size(); ++Start)
	{
		bool bMatched = true;
		for (std::size_t Index = 0; Index < Needle.size(); ++Index)
		{
			if (Lower(Text[Start + Index]) != Lower(Needle[Index]))
			{
				bMatched = false;
				break;
			}
		}
		if (bMatched)
		{
			return true;
		}
	}
	return false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) PNG inspection -- "the bytes really are a 640x360 image", without a decoder
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Reads the width / height out of a PNG's IHDR, or `false` when this is not a PNG at all.
[[nodiscard]] bool TryReadPngSize(std::span<const std::byte> Bytes, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight)
{
	static constexpr std::array<std::uint8_t, 8> KSignature = { 0x89u, 0x50u, 0x4Eu, 0x47u,
		0x0Du, 0x0Au, 0x1Au, 0x0Au };
	if (Bytes.size() < 33u)
	{
		return false;
	}
	for (std::size_t Index = 0; Index < 8u; ++Index)
	{
		if (std::to_integer<std::uint8_t>(Bytes[Index]) != KSignature[Index])
		{
			return false;
		}
	}
	// The first chunk is IHDR: 4-byte length, 4-byte type, then width and height, big-endian.
	if (std::to_integer<std::uint8_t>(Bytes[12]) != 'I' || std::to_integer<std::uint8_t>(Bytes[13]) != 'H'
		|| std::to_integer<std::uint8_t>(Bytes[14]) != 'D' || std::to_integer<std::uint8_t>(Bytes[15]) != 'R')
	{
		return false;
	}
	const auto Read = [&Bytes](std::size_t Offset)
	{
		return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset])) << 24u)
			| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 1u])) << 16u)
			| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 2u])) << 8u)
			| static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 3u]));
	};
	OutWidth  = Read(16u);
	OutHeight = Read(20u);
	return OutWidth != 0u && OutHeight != 0u;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The fixtures this case writes at run time
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The smallest document the player's content path will parse: a NAMED, content-free world.
///
/// It is only ever the `--content-dir` of a run that must be REFUSED, so what matters is that the
/// directory is a plausible input (and therefore one the player must protect), not that it renders.
constexpr std::string_view KInputManifest = R"JSON({
	"worldName": "HonestReportingInput",
	"meshes": [],
	"instances": []
})JSON";

/// @brief A script whose tick callback throws on the second frame.
constexpr std::string_view KThrowingScript = R"LUA(
local Ticks = 0

function OnStart()
	Log.Info("honest-reporting fixture started")
end

function OnTick()
	Ticks = Ticks + 1
	if Ticks >= 2 then
		error("maho-contract-player-tick-boom")
	end
end
)LUA";

/// @brief A script with nothing wrong with it (used where a run must fail for a DIFFERENT reason).
constexpr std::string_view KQuietScript = R"LUA(
function OnStart()
	Log.Info("honest-reporting quiet fixture")
end

function OnTick()
end
)LUA";

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The case
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void CopyCpuPlayer(FCaseContext& Context, const std::filesystem::path& BinaryDirectory,
	const std::filesystem::path& Cpu)
{
	MAHO_TEST_REQUIRE(Context, std::filesystem::create_directory(Cpu));
	for (const char* File : { "MahoGamePlayer.exe", "MahoCore.dll", "MahoRuntime.dll", "Paths.dll",
		"Name.dll", "Config.dll", "Log.dll", "VFS.dll", "Reflect.dll", "Archive.dll", "Asset.dll",
		"StandardAssets.dll", "ECS.dll", "WorldPartition.dll", "GameWorld.dll", "ProjectImporter.dll" })
	{
		MAHO_TEST_REQUIRE(Context, std::filesystem::copy_file(BinaryDirectory / File, Cpu / File));
	}
}

void CopyCpuScripting(FCaseContext& Context, const std::filesystem::path& BinaryDirectory,
	const std::filesystem::path& Cpu)
{
	for (const char* File : { "Script.dll", "LuaScript.dll", "ScriptBindings.dll" })
	{
		MAHO_TEST_REQUIRE(Context, std::filesystem::copy_file(BinaryDirectory / File, Cpu / File));
	}
}

// Record with the CPU player. The simulation-only case supplies no renderer,
// while the full acceptance case checks the same trajectory against offscreen rendering.
void CheckThirdPerson(FCaseContext& Context, const std::filesystem::path& PlayerPath,
	const std::filesystem::path& Root, const std::string* RenderShaders)
{
	const auto ScriptPath = Root / (RenderShaders ? L"third_person.lua" : L"角色.lua");
	const auto Path = Root / (RenderShaders ? L"third_person.world" : L"记录.world");
	const auto ReportPath = Root / (RenderShaders ? L"third_person.json" : L"报告.json");
	MAHO_TEST_REQUIRE(Context, WriteFileText(ScriptPath, R"LUA(
local actor, lens
function OnStart()
	actor = assert(World.FindEntityByName("Cube_0"))
	lens = assert(World.FindEntityByName("Camera"))
	assert(World.SetPosition(actor, 0, 0.75, 0))
	assert(Simulation.Box("ground", -100,-1,-100, 100,0,100))
	assert(Simulation.Box("wall", 1.65,0,-1, 1.75,5,1, 1))
	assert(Simulation.Box("camera-stop", -10,0,2, 10,5,2.2, 2))
	assert(Simulation.Trigger("sensor", 0.4,0,-1, 0.5,2,1))
	assert(Simulation.Character("Cube_0", 0.25,0.5,5,5,9.81,0.3,0.785398))
	assert(Simulation.Follow("Camera", 4,0.2,0,0.2,0.002,2))
end
function OnTick(dt)
	local n = Time.GetFrame()
	if n == 2 then
		assert(Simulation.Grounded())
		assert(World.GetPosition(lens, 2) > 0 and World.GetPosition(lens, 2) < 2)
	elseif n == 6 then
		assert(Simulation.InTrigger("sensor"))
	elseif n == 13 then
		assert(not Simulation.InTrigger("sensor"))
	elseif n == 19 then
		assert(math.abs(World.GetPosition(actor, 0) - 1.4) < 0.001)
	elseif n == 22 then
		assert(not Simulation.Grounded() and World.GetPosition(actor, 1) > 0.8)
	elseif n == 24 then
		-- Step 21 rotated the lens. The unfocused step 22 must leave it there.
		assert(math.abs(World.GetRotation(lens, 1) + 0.25) < 0.00001)
		assert(math.abs(World.GetRotation(lens, 0) + 0.1) < 0.00001)
	end
end
)LUA"));
	const auto Run = [&](bool bCompare, std::string_view Tag)
	{
		const bool bRender = bCompare && RenderShaders != nullptr;
		std::vector<std::string> Args{ "--demo", bRender ? "--headless" : "--simulate",
			"--frames=24", "--width=128", "--height=72",
			"--script=" + WideToUtf8((RenderShaders ? ScriptPath.filename() : ScriptPath).wstring()),
			"--input-events=1:D:down,19:D:up,19:Space:down,20:Space:up,"
				"21:mouse:125:-50,22:focus:lost,22:mouse:500:500,23:focus:gained",
			"--save-file=" + WideToUtf8((Root / "third_person.mscene").wstring()),
			"--runtime-report=" + WideToUtf8(ReportPath.wstring()),
			(bCompare ? "--world-compare=" : "--world-record=") + WideToUtf8(Path.wstring()) };
		if (bRender)
		{
			Args.push_back("--shader-library=" + *RenderShaders);
		}
		if (!RenderShaders)
		{
			Args.emplace_back("--perf-mode=steps");
			Args.push_back("--perf-report=" + std::string(Tag) + ".json");
		}
		return RunChildProcess(PlayerPath, Args, Root, Tag, 300000u);
	};
	const auto CPU = Run(false, "third_person_cpu");
	MAHO_TEST_REQUIRE_MSG(Context, CPU.Succeeded(), CPU.Combined());
	const auto Data = ReadFileText(Path);
	for (const auto* Field : { "u entered 1", "u exited 1", "u grounded 1", "u grounded 0",
		"u probeHit 1", "u nearIntrusion 0", "u inView 1", "u s1.clear 1", "f contact.x " })
	{
		MAHO_TEST_CHECK_MSG(Context, Data.find(Field) != std::string::npos, Field);
	}
	const auto Report = ReadFileText(ReportPath);
	MAHO_TEST_CHECK(Context, ContainsFold(Report, "\"sweeps\"") && ContainsFold(Report, "\"visibilityRays\"")
		&& Data.find("u sweeps ") == std::string::npos);
	const auto Replay = Run(true, RenderShaders ? "third_person_render" : "third_person_cpu_replay");
	MAHO_TEST_CHECK_MSG(Context, Replay.Succeeded(), Replay.Combined());
	if (!RenderShaders)
	{
		const auto CheckScope = [&](const char* File, std::string_view Expected)
		{
			const auto Perf = ReadFileText(Root / File);
			std::string Scope;
			std::int64_t Count = 0;
			bool Complete = false;
			MAHO_TEST_CHECK(Context, TryReadJsonBool(Perf, "complete", Complete) && Complete);
			MAHO_TEST_CHECK(Context, TryReadJsonNumber(Perf, "sampleCount", Count) && Count == 24);
			MAHO_TEST_CHECK(Context, TryReadJsonString(Perf, "simulationScope", Scope)
				&& Scope.find(Expected) != std::string::npos);
		};
		CheckScope("third_person_cpu.json", "observation and recording (including buffered write I/O)");
		CheckScope("third_person_cpu_replay.json", "observation and comparison (including buffered read I/O)");
		const auto ReplayReport = ReadFileText(ReportPath);
		for (const auto* Json : { &Report, &ReplayReport })
		{
			bool Flag = false;
			std::int64_t Number = 0;
			std::string Mode;
			MAHO_TEST_CHECK(Context, TryReadJsonBool(*Json, "simulationOnly", Flag) && Flag);
			MAHO_TEST_CHECK(Context, TryReadJsonBool(*Json, "vulkanLoadedAtFinalization", Flag) && !Flag);
			MAHO_TEST_CHECK(Context, TryReadJsonNumber(*Json, "modulesAfterShutdown", Number) && Number == 0);
			MAHO_TEST_CHECK(Context, TryReadJsonNumber(*Json, "simulationSteps", Number) && Number == 24);
			MAHO_TEST_CHECK(Context, TryReadJsonString(*Json, "shaderMode", Mode) && Mode == "none");
			MAHO_TEST_CHECK(Context, !ContainsFold(*Json, "\"RHI\"") && !ContainsFold(*Json, "\"Platform\"")
				&& !ContainsFold(*Json, "\"Render\""));
		}
		MAHO_TEST_CHECK(Context, ContainsFold(ReplayReport, "\"modeType\":\"compare\""));

		// Change just one camera angle. The comparison must fail on this
		// field before digest verification or any later frame can mask it.
		const auto Angle = Data.find("f yaw ", Data.find("\nstep 21\n"));
		MAHO_TEST_REQUIRE(Context, Angle != std::string::npos);
		auto Corrupt = Data;
		Corrupt.replace(Angle, Data.find('\n', Angle) - Angle, "f yaw 1.75");
		MAHO_TEST_REQUIRE(Context, WriteFileText(Path, Corrupt));
		const auto Drift = Run(true, "third_person_cpu_drift");
		MAHO_TEST_CHECK_MSG(Context, Drift.bStarted && !Drift.Succeeded()
			&& ContainsFold(Drift.Combined(), "step=21 object=")
			&& ContainsFold(Drift.Combined(), "expected=f yaw 1.75 actual=f yaw"), Drift.Combined());
		MAHO_TEST_REQUIRE(Context, WriteFileText(Path, Data));
	}

	// An incomplete declaration fails before the first step and cannot
	// replace the last complete run.
	MAHO_TEST_REQUIRE(Context, WriteFileText(ScriptPath, "Simulation.Character('Cube_0',0.25,0.5,5,5,9.81,0.3,0.78)\n"));
	const auto Invalid = Run(false, "missing_geometry");
	MAHO_TEST_CHECK(Context, Invalid.bStarted && !Invalid.Succeeded()
		&& ContainsFold(Invalid.Combined(), "GameplayConfigurationFailed") && ReadFileText(Path) == Data);
}

void RunSimulationPlayer(FCaseContext& Context)
{
	const auto BinaryDirectory = GetExecutableDirectory();
	MAHO_TEST_REQUIRE(Context, !BinaryDirectory.empty());
	FScopedTempDirectory Scratch;
	MAHO_TEST_REQUIRE(Context, !Scratch.Get().empty());
	// Run the isolated player from a directory containing spaces and non-ASCII
	// characters, with absolute script, report and record/replay arguments.
	const auto Cpu = Scratch.Get() / L"回归 测试";
	CopyCpuPlayer(Context, BinaryDirectory, Cpu);
	if (Context.IsAborted())
	{
		return;
	}
	CopyCpuScripting(Context, BinaryDirectory, Cpu);
	if (Context.IsAborted())
	{
		return;
	}
	const auto Plain = RunChildProcess(Cpu / "MahoGamePlayer.exe",
		{ "--simulate", "--demo", "--frames=1", "--perf-mode=steps", "--perf-report=plain.json" },
		Cpu, "plain_cpu", 120000u);
	MAHO_TEST_REQUIRE_MSG(Context, Plain.Succeeded(), Plain.Combined());
	std::string Scope;
	MAHO_TEST_CHECK(Context, TryReadJsonString(ReadFileText(Cpu / "plain.json"), "simulationScope", Scope)
		&& Scope == "input + script + world through post-simulation barrier");
	CheckThirdPerson(Context, Cpu / "MahoGamePlayer.exe", Cpu, nullptr);
}

void RunGamePlayerHonestReporting(::Maho::Test::FCaseContext& Context)
{
#if !defined(_WIN32)
	MAHO_TEST_REQUIRE_MSG(Context, false, "this acceptance case spawns a Windows child process");
#else
	// ── 0) the digest implementation is verified BEFORE it judges anything ───────────────────────
	MAHO_TEST_CHECK_MSG(Context, Sha256Hex(std::string_view()) ==
			"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
		"the SHA-256 of the empty string must be the FIPS 180-4 anchor");
	MAHO_TEST_CHECK_MSG(Context, Sha256Hex(std::string_view("abc")) ==
			"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
		"the SHA-256 of 'abc' must be the FIPS 180-4 anchor");

	// ── 1) the executable is THIS binary's sibling: no machine path is ever written down (R11) ────
	const std::filesystem::path BinaryDirectory = GetExecutableDirectory();
	MAHO_TEST_REQUIRE_MSG(Context, !BinaryDirectory.empty(),
		"GetModuleFileNameW failed, so the player cannot be located");
	const std::filesystem::path PlayerPath = BinaryDirectory / std::filesystem::path("MahoGamePlayer.exe");
	MAHO_TEST_REQUIRE_MSG(Context, std::filesystem::exists(PlayerPath),
		"MahoGamePlayer.exe is not next to the test binary (" + WideToUtf8(BinaryDirectory.wstring())
			+ "); the suite is EXCLUDE_FROM_ALL and must be built with the host it grades");

	// The shader library the player must refuse to run without, and the real one it uses otherwise.
	const std::filesystem::path RealShaderLibrary = BinaryDirectory / std::filesystem::path("ShaderLibrary.bin");

	FScopedTempDirectory Scratch;
	MAHO_TEST_REQUIRE_MSG(Context, !Scratch.Get().empty(), "the OS temp directory is not usable");
	const std::filesystem::path Root = Scratch.Get();

	// ── the input tree every negative run must leave byte-identical ───────────────────────────────
	const std::filesystem::path InputDirectory = Root / std::filesystem::path("input");
	MAHO_TEST_REQUIRE(Context, WriteFileText(InputDirectory / "world_scene_manifest.json", KInputManifest));
	MAHO_TEST_REQUIRE(Context, WriteFileText(InputDirectory / "notes.txt", "read me, never rewrite me\n"));
	const std::vector<FFileDigest> InputBefore = DigestTree(InputDirectory);
	MAHO_TEST_REQUIRE_MSG(Context, InputBefore.size() == 2u, "the input fixture tree must hold two files");

	// ── the script fixtures ─────────────────────────────────────────────────────────────────────
	const std::filesystem::path ScriptsDirectory = Root / std::filesystem::path("scripts");
	MAHO_TEST_REQUIRE(Context, WriteFileText(ScriptsDirectory / "boom.lua", KThrowingScript));
	MAHO_TEST_REQUIRE(Context, WriteFileText(ScriptsDirectory / "quiet.lua", KQuietScript));

	// Start the real player from an isolated CPU distribution. A transitive graphics
	// dependency or a shader requirement would make even the first invocation fail.
	{
		const auto Cpu = Root / "cpu";
		CopyCpuPlayer(Context, BinaryDirectory, Cpu);
		if (Context.IsAborted())
		{
			return;
		}
		const auto Exe = Cpu / "MahoGamePlayer.exe";
		const auto Demo = RunChildProcess(Exe,
			{ "--simulate", "--demo", "--frames=30", "--runtime-report=demo.json",
				"--perf-report=perf.json", "--perf-warmup=2" }, Cpu, "cpu_demo", 120000u);
		MAHO_TEST_REQUIRE_MSG(Context, Demo.Succeeded(), Demo.Combined());
		const auto Report = ReadFileText(Cpu / "demo.json");
		bool Flag = false;
		std::int64_t Number = 0;
		std::string Mode;
		MAHO_TEST_CHECK(Context, TryReadJsonBool(Report, "simulationOnly", Flag) && Flag);
		MAHO_TEST_CHECK(Context, TryReadJsonBool(Report, "vulkanLoadedAtFinalization", Flag) && !Flag);
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Report, "modulesAfterShutdown", Number) && Number == 0);
		MAHO_TEST_CHECK(Context, TryReadJsonString(Report, "shaderMode", Mode) && Mode == "none");
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Report, "entityCount", Number) && Number == 49);
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Report, "instanceCount", Number) && Number == 48);
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Report, "framesCompleted", Number) && Number == 30);
		MAHO_TEST_CHECK(Context, !ContainsFold(Report, "\"RHI\"") && !ContainsFold(Report, "\"Platform\""));
		const auto Perf = ReadFileText(Cpu / "perf.json");
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Perf, "sampleCount", Number) && Number == 28);
		MAHO_TEST_CHECK(Context, ContainsFold(Perf, "\"requested\":false"));
		const auto Native = RunChildProcess(Exe,
			{ "--simulate", "--content-dir=" + WideToUtf8(InputDirectory.wstring()),
				"--frames=3", "--runtime-report=native.json" }, Cpu, "cpu_native", 120000u);
		MAHO_TEST_REQUIRE_MSG(Context, Native.Succeeded(), Native.Combined());
		MAHO_TEST_CHECK(Context, TryReadJsonString(ReadFileText(Cpu / "native.json"), "worldModeType", Mode)
			&& Mode == "EmptyWorld");
		CheckTreeUnchanged(Context, InputDirectory, InputBefore, "CPU world import");

		CopyCpuScripting(Context, BinaryDirectory, Cpu);
		if (Context.IsAborted())
		{
			return;
		}
		const auto Game = RunChildProcess(Exe,
			{ "--simulate", "--demo", "--script=" + WideToUtf8((ScriptsDirectory / "quiet.lua").wstring()),
				"--frames=3", "--save-file=cpu.mscene", "--runtime-report=script.json" },
			Cpu, "cpu_script", 120000u);
		MAHO_TEST_REQUIRE_MSG(Context, Game.Succeeded(), Game.Combined());
		MAHO_TEST_CHECK(Context, TryReadJsonBool(ReadFileText(Cpu / "script.json"), "saveLoadRoundTrip", Flag)
			&& Flag);

		for (const char* Option : { "--headless", "--capture=forbidden.png", "--shader-library=missing.bin",
			"--pipeline-cache=forbidden.cache", "--hdr" })
		{
			const auto Invalid = RunChildProcess(Exe, { "--simulate", "--demo", Option, "--frames=1" },
				Cpu, "cpu_invalid", 120000u);
			MAHO_TEST_CHECK(Context, Invalid.bStarted && !Invalid.Succeeded()
				&& ContainsFold(Invalid.Combined(), "CliConflictingSources"));
		}
		MAHO_TEST_CHECK(Context, !std::filesystem::exists(Cpu / "forbidden.png"));
		MAHO_TEST_CHECK(Context, !std::filesystem::exists(Cpu / "forbidden.cache"));
	}

	const std::string InputArgument = WideToUtf8(InputDirectory.wstring());
	const std::string ShaderArgument = WideToUtf8(RealShaderLibrary.wstring());
	const std::string ThrowingScriptPath = WideToUtf8((ScriptsDirectory / "boom.lua").wstring());

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (1) `--version`: the build fact a pipeline asserts on, and it must not need a device
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FChildResult Version = RunChildProcess(PlayerPath, { "--version" }, Root, "version", 120000u);
		MAHO_TEST_REQUIRE_MSG(Context, Version.bStarted, "`--version` could not be started");
		MAHO_TEST_CHECK_MSG(Context, !Version.bTimedOut, "`--version` must not hang (it touches no device)");
		MAHO_TEST_CHECK_MSG(Context, Version.ExitCode == 0u,
			"`--version` must exit 0, got " + std::to_string(Version.ExitCode));

		const std::string Banner = Version.Combined();
		MAHO_TEST_CHECK_MSG(Context, ContainsFold(Banner, "mahogameplayer") || ContainsFold(Banner, "maho"),
			"`--version` must name the program: " + Banner);
		// `MahoBuildConfig` documents this exact spelling as the machine-readable build fact.
		MAHO_TEST_CHECK_MSG(Context, ContainsFold(Banner, "shaderMode=spirv-only"),
			"`--version` must state the shipped shader shape (`shaderMode=spirv-only`): " + Banner);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (2) `--demo`: 640x360 for 30 frames, and an HONEST capture (PNG bytes + SHA-256 verified here)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::filesystem::path CapturePath = Root / std::filesystem::path("captures") / "demo.png";
		const std::filesystem::path ReportPath  = Root / std::filesystem::path("reports") / "demo.json";

		const FChildResult Demo = RunChildProcess(PlayerPath,
			{ "--demo", "--headless", "--width=640", "--height=360", "--frames=30",
				"--shader-library=" + ShaderArgument,
				"--perf-report=" + WideToUtf8((Root / "demo-perf.json").wstring()),
				"--perf-warmup=2", "--perf-steps=25",
				"--capture=" + WideToUtf8(CapturePath.wstring()),
				"--runtime-report=" + WideToUtf8(ReportPath.wstring()) },
			Root, "demo", 600000u);

		MAHO_TEST_REQUIRE_MSG(Context, Demo.bStarted, "the demo run could not be started");
		MAHO_TEST_CHECK_MSG(Context, !Demo.bTimedOut, "the demo run timed out");
		MAHO_TEST_CHECK_MSG(Context, Demo.ExitCode == 0u,
			"the 48-cube demo must exit 0 (the player reflects validation errors, warnings, GPU leaks and "
			"cleanup failures into its exit code), got " + std::to_string(Demo.ExitCode) + "\n"
				+ Demo.Combined());

		MAHO_TEST_REQUIRE_MSG(Context, std::filesystem::exists(CapturePath),
			"the demo must write the capture it was asked for: " + WideToUtf8(CapturePath.wstring()));

		const std::vector<std::byte> Png = ReadFileBytes(CapturePath);
		std::uint32_t                Width  = 0;
		std::uint32_t                Height = 0;
		MAHO_TEST_REQUIRE_MSG(Context, TryReadPngSize(Png, Width, Height),
			"the capture must be a real PNG (signature + IHDR)");
		MAHO_TEST_CHECK_MSG(Context, Width == 640u && Height == 360u,
			"the demo capture must be 640x360, got " + std::to_string(Width) + "x" + std::to_string(Height));
		MAHO_TEST_CHECK_MSG(Context, Png.size() > 1024u,
			"a 640x360 frame is never a few hundred bytes, got " + std::to_string(Png.size()));

		const std::string PngDigest = Sha256Hex(Png);

		MAHO_TEST_REQUIRE_MSG(Context, std::filesystem::exists(ReportPath),
			"the demo must write the runtime report it was asked for");
		const std::string Report = ReadFileText(ReportPath);
		MAHO_TEST_CHECK_MSG(Context, !Report.empty(), "the runtime report must not be empty");

		bool bCaptured = false;
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonBool(Report, "captured", bCaptured),
			"the runtime report must state whether a frame was captured: " + Report);
		MAHO_TEST_CHECK_MSG(Context, bCaptured,
			"a successful demo run must report `captured: true`");

		MAHO_TEST_CHECK_MSG(Context, ContainsFold(Report, PngDigest),
			"the report must state the SHA-256 of the bytes it really wrote (" + PngDigest + "): " + Report);

		// The report's own numbers, asserted by NAME: this is the half of the acceptance that a picture
		// cannot carry -- the 48-cube scene really ran, and the device really came back with nothing live
		// and nothing reclaimed.
		std::int64_t Number = 0;
		const auto Perf = ReadFileText(Root / "demo-perf.json");
		bool Complete = false;
		MAHO_TEST_CHECK(Context, TryReadJsonBool(Perf, "complete", Complete) && Complete);
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Perf, "sampleCount", Number) && Number == 25);
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Perf, "step", Number) && Number == 3);
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Perf, "entityCount", Number) && Number == 49);
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Perf, "taskSpanCount", Number) && Number > 0);
		MAHO_TEST_CHECK(Context, ContainsFold(Perf, "Simulation.World"));
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonNumber(Report, "framesCompleted", Number) && Number == 30,
			"the demo must have completed all 30 requested frames, got " + std::to_string(Number));
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonNumber(Report, "demoCubeCount", Number) && Number == 48,
			"the demo scene must be the 48-cube benchmark, got " + std::to_string(Number) + " cube(s)");
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonNumber(Report, "entityCount", Number) && Number == 49,
			"48 cubes + 1 camera is 49 entities, got " + std::to_string(Number));
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonNumber(Report, "validationErrors", Number) && Number == 0,
			"0 Vulkan validation errors (R13), got " + std::to_string(Number));
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonNumber(Report, "validationWarnings", Number) && Number == 0,
			"0 Vulkan validation warnings (R13), got " + std::to_string(Number));
		MAHO_TEST_CHECK_MSG(Context,
			TryReadJsonNumber(Report, "liveGpuResourcesBeforeShutdown", Number) && Number == 0,
			"0 GPU handles may be live before ShutdownDevice (R14), got " + std::to_string(Number));
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonNumber(Report, "reclaimedGpuLeaks", Number) && Number == 0,
			"ShutdownDevice must have had to reclaim nothing (R14), got " + std::to_string(Number));
		MAHO_TEST_CHECK_MSG(Context,
			TryReadJsonNumber(Report, "captureBytes", Number)
				&& Number == static_cast<std::int64_t>(Png.size()),
			"the report's capture byte count must be the file's real size ("
				+ std::to_string(Png.size()) + "), got " + std::to_string(Number));

		std::string WorldMode;
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonString(Report, "worldModeType", WorldMode),
			"the report must classify the world it ran: " + Report);
		MAHO_TEST_CHECK_MSG(Context, WorldMode == "Demo48Cube",
			"`--demo` is the explicit 48-cube benchmark, so worldModeType must be Demo48Cube, got '"
				+ WorldMode + "'");

		// NO text scan for "validation error" / "leak" here, on purpose: the player's EXIT CODE is the
		// honest-reporting contract (`IRHI::GetValidationErrorCount` / `GetValidationWarningCount` / the live
		// GPU count read after world release and after `ShutdownDevice`), and a log line that happens to read
		// "validation errors: 0" is not a defect. The exit code above is the assertion; the bytes and the
		// digest below are its evidence.
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (3) explicit EMPTY arguments are rejected, never read as "not specified"
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FChildResult EmptyContent =
			RunChildProcess(PlayerPath, { "--content-dir=", "--headless" }, Root, "empty_content", 120000u);
		MAHO_TEST_REQUIRE(Context, EmptyContent.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !EmptyContent.Succeeded(),
			"`--content-dir=` is an explicit EMPTY value: it must be refused with a non-zero exit, got "
				+ std::to_string(EmptyContent.ExitCode));

		const FChildResult EmptyPak =
			RunChildProcess(PlayerPath, { "--pak=", "--headless" }, Root, "empty_pak", 120000u);
		MAHO_TEST_REQUIRE(Context, EmptyPak.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !EmptyPak.Succeeded(),
			"`--pak=` is an explicit EMPTY value: it must be refused with a non-zero exit, got "
				+ std::to_string(EmptyPak.ExitCode));

		CheckTreeUnchanged(Context, InputDirectory, InputBefore, "explicit empty arguments");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (4) CONFLICTING source arguments -- and the input stays byte-identical through both
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FChildResult BothSources = RunChildProcess(PlayerPath,
			{ "--content-dir=" + InputArgument, "--pak=" + InputArgument, "--headless" },
			Root, "conflict_sources", 120000u);
		MAHO_TEST_REQUIRE(Context, BothSources.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !BothSources.Succeeded(),
			"`--pak` + `--content-dir` name two different sources and must be refused, got "
				+ std::to_string(BothSources.ExitCode));

		const FChildResult DemoAndContent = RunChildProcess(PlayerPath,
			{ "--demo", "--content-dir=" + InputArgument, "--headless" }, Root, "conflict_demo", 120000u);
		MAHO_TEST_REQUIRE(Context, DemoAndContent.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !DemoAndContent.Succeeded(),
			"`--demo` + `--content-dir` is a conflict (the demo IS content) and must be refused, got "
				+ std::to_string(DemoAndContent.ExitCode));

		// The whole point of resolving conflicts AFTER protecting the inputs: neither run may have written
		// one byte of the directory it was told about.
		CheckTreeUnchanged(Context, InputDirectory, InputBefore, "conflicting source arguments");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (5) an OUTPUT inside the input directory is refused, and nothing is created there
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::filesystem::path ReportInsideInput = InputDirectory / "runtime-report.json";
		const FChildResult Inside = RunChildProcess(PlayerPath,
			{ "--content-dir=" + InputArgument,
				"--runtime-report=" + WideToUtf8(ReportInsideInput.wstring()), "--headless" },
			Root, "output_inside_input", 120000u);

		MAHO_TEST_REQUIRE(Context, Inside.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !Inside.Succeeded(),
			"a report path INSIDE the declared input directory must be refused, got "
				+ std::to_string(Inside.ExitCode));
		MAHO_TEST_CHECK_MSG(Context, !std::filesystem::exists(ReportInsideInput),
			"and it must not have created the file it refused");
		const FChildResult PerfInside = RunChildProcess(PlayerPath,
			{ "--content-dir=" + InputArgument,
				"--perf-report=" + WideToUtf8(ReportInsideInput.wstring()), "--headless" },
			Root, "perf_inside_input", 120000u);
		MAHO_TEST_CHECK(Context, PerfInside.bStarted && !PerfInside.Succeeded()
			&& ContainsFold(PerfInside.Combined(), "OutputInsideInput"));
		CheckTreeUnchanged(Context, InputDirectory, InputBefore, "report inside the input");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (6) OUTPUT ALIASING: `--capture` and `--runtime-report` naming one path is refused
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::filesystem::path Aliased = Root / std::filesystem::path("aliased.out");
		const std::string           AliasedArgument = WideToUtf8(Aliased.wstring());
		const FChildResult Aliasing = RunChildProcess(PlayerPath,
			{ "--demo", "--headless", "--frames=2", "--shader-library=" + ShaderArgument,
				"--capture=" + AliasedArgument, "--runtime-report=" + AliasedArgument },
			Root, "output_aliasing", 300000u);

		MAHO_TEST_REQUIRE(Context, Aliasing.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !Aliasing.Succeeded(),
			"`--capture` == `--runtime-report` is an alias and must be refused, got "
				+ std::to_string(Aliasing.ExitCode));
		const FChildResult PerfAlias = RunChildProcess(PlayerPath,
			{ "--demo", "--headless", "--frames=2", "--perf-report=" + AliasedArgument,
				"--runtime-report=" + AliasedArgument }, Root, "perf_alias", 120000u);
		MAHO_TEST_CHECK(Context, PerfAlias.bStarted && !PerfAlias.Succeeded()
			&& ContainsFold(PerfAlias.Combined(), "OutputAliases"));
		const FChildResult TooLong = RunChildProcess(PlayerPath,
			{ "--demo", "--headless", "--frames=2", "--perf-report=" + AliasedArgument,
				"--perf-warmup=1", "--perf-steps=2" }, Root, "perf_window", 120000u);
		MAHO_TEST_CHECK(Context, TooLong.bStarted && !TooLong.Succeeded()
			&& ContainsFold(TooLong.Combined(), "CliInvalidValue"));
		for (const auto& Extra : { "--perf-mode=trace", "--perf-steps=8193" })
		{
			const auto Boundaries = RunChildProcess(PlayerPath, { "--demo", "--simulate", "--frames=8193",
				"--perf-report=" + AliasedArgument, Extra }, Root, "perf_boundaries", 120000u);
			MAHO_TEST_CHECK(Context, Boundaries.bStarted && !Boundaries.Succeeded()
				&& ContainsFold(Boundaries.Combined(), "--perf-mode=steps"));
		}
		const auto RecordAlias = RunChildProcess(PlayerPath, { "--demo", "--simulate", "--frames=1",
			"--world-record=" + AliasedArgument, "--runtime-report=" + AliasedArgument }, Root, "record_alias", 120000u);
		MAHO_TEST_CHECK(Context, RecordAlias.bStarted && !RecordAlias.Succeeded()
			&& ContainsFold(RecordAlias.Combined(), "OutputAliases"));
		MAHO_TEST_CHECK_MSG(Context, !std::filesystem::exists(Aliased),
			"and the refused alias must not have created the file");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (7) an output that names an EXISTING DIRECTORY is refused
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::filesystem::path DirectoryTarget = Root / std::filesystem::path("capture_directory");
		MAHO_TEST_REQUIRE(Context, std::filesystem::create_directories(DirectoryTarget));
		const FChildResult AsDirectory = RunChildProcess(PlayerPath,
			{ "--demo", "--headless", "--frames=2", "--shader-library=" + ShaderArgument,
				"--capture=" + WideToUtf8(DirectoryTarget.wstring()) },
			Root, "output_directory", 300000u);

		MAHO_TEST_REQUIRE(Context, AsDirectory.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !AsDirectory.Succeeded(),
			"`--capture` naming an existing DIRECTORY must be refused, got "
				+ std::to_string(AsDirectory.ExitCode));
		MAHO_TEST_CHECK_MSG(Context, std::filesystem::is_directory(DirectoryTarget),
			"and the directory must still be a directory");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (8) a WELL-FORMED script does not halt the run -- the contrast that makes (9) mean something
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::filesystem::path CapturePath = Root / std::filesystem::path("quiet") / "frame.png";
		const std::string           QuietPath   = WideToUtf8((ScriptsDirectory / "quiet.lua").wstring());

		const FChildResult Quiet = RunChildProcess(PlayerPath,
			{ "--demo", "--headless", "--width=64", "--height=64", "--frames=3",
				"--fixed-dt=0.0166667", "--shader-library=" + ShaderArgument,
				"--perf-mode=steps", "--perf-report=" + WideToUtf8((Root / "quiet-perf.json").wstring()),
				"--script=" + QuietPath, "--require-script",
				"--capture=" + WideToUtf8(CapturePath.wstring()) },
			Root, "quiet_script", 300000u);

		MAHO_TEST_REQUIRE(Context, Quiet.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !Quiet.bTimedOut, "a fixed-step scripted run must not hang");
		MAHO_TEST_CHECK_MSG(Context, Quiet.ExitCode == 0u,
			"a well-formed script must NOT halt the run, got " + std::to_string(Quiet.ExitCode) + "\n"
				+ Quiet.Combined());
		const auto Perf = ReadFileText(Root / "quiet-perf.json");
		std::int64_t Samples = 0;
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Perf, "sampleCount", Samples) && Samples == 3);
		MAHO_TEST_CHECK(Context, ContainsFold(Perf, "\"trace\":null"));
		MAHO_TEST_CHECK_MSG(Context, std::filesystem::exists(CapturePath),
			"and the run must still produce the frame it was asked for");
	}

	// Compare all committed simulation states against the real rendered path.
	{
		const auto ScriptPath = ScriptsDirectory / "hierarchy.lua";
		const auto Path = Root / "observations.world";
		MAHO_TEST_REQUIRE(Context, WriteFileText(ScriptPath, R"LUA(
local root, child, temporary
function OnStart()
	root = assert(World.FindEntityByName("Cube_0"))
	child = assert(World.FindEntityByName("Cube_1"))
	assert(World.FindObjectByGuid(World.GetObjectGuid(root)) == root)
	assert(World.SetScale(root, 1, 1, 1))
	assert(World.AttachLocal(child, root, 1, 0, 0))
	assert(not World.AttachLocal(root, child, 0, 0, 0))
end
function OnTick(dt)
	local step = Time.GetFrame()
	if step == 1 then temporary = assert(World.SpawnEntity("temporary")) end
	if step == 2 then assert(World.DestroyEntity(temporary)) end
	assert(World.SetPosition(root, step, 0.75, 0))
	assert(World.GetPosition(child, 0) == step + 1)
end
)LUA"));
		const auto Run = [&](bool bRender, bool bRecord, std::string_view Tag)
		{
			std::vector<std::string> Args{ "--demo", bRender ? "--headless" : "--simulate", "--frames=3",
				"--width=64", "--height=64", "--script=" + WideToUtf8(ScriptPath.wstring()),
				"--input-events=1:D:down,3:D:up", "--save-file=" + WideToUtf8((Root / "group.mscene").wstring()),
				(bRecord ? "--world-record=" : "--world-compare=") + WideToUtf8(Path.wstring()) };
			if (bRender)
			{
				Args.push_back("--shader-library=" + ShaderArgument);
			}
			return RunChildProcess(PlayerPath, Args, Root, Tag, 300000u);
		};
		const auto Recorded = Run(false, true, "record");
		MAHO_TEST_REQUIRE_MSG(Context, Recorded.Succeeded(), Recorded.Combined());
		const auto Compared = Run(true, false, "compare");
		MAHO_TEST_REQUIRE_MSG(Context, Compared.Succeeded(), Compared.Combined());
		const auto Data = ReadFileText(Path);
		MAHO_TEST_REQUIRE(Context, Data.find(" destroyed\n") != std::string::npos);
		const auto Position = Data.find("f position.x ", Data.find("\nstep 2\n"));
		MAHO_TEST_REQUIRE(Context, Position != std::string::npos);
		auto Corrupt = Data;
		Corrupt.replace(Position, Data.find('\n', Position) - Position, "f position.x 1234567");
		MAHO_TEST_REQUIRE(Context, WriteFileText(Path, Corrupt));
		const auto Drift = Run(false, false, "drift");
		MAHO_TEST_CHECK_MSG(Context, Drift.bStarted && !Drift.Succeeded()
			&& ContainsFold(Drift.Combined(), "step=2 object=")
			&& ContainsFold(Drift.Combined(), "expected=f position.x 1234567 actual=f position.x"), Drift.Combined());
		MAHO_TEST_REQUIRE(Context, WriteFileText(Path, Data.substr(0, Position)));
		const auto Short = Run(false, false, "short_trace");
		MAHO_TEST_CHECK(Context, !Short.Succeeded() && ContainsFold(Short.Combined(), "truncated"));
		MAHO_TEST_REQUIRE(Context, WriteFileText(Path, Data + "unexpected\n"));
		const auto Long = Run(false, false, "long_trace");
		MAHO_TEST_CHECK(Context, !Long.Succeeded() && ContainsFold(Long.Combined(), "trailing data"));
	}

	CheckThirdPerson(Context, PlayerPath, Root, &ShaderArgument);
	if (Context.IsAborted())
	{
		return;
	}

	// Verify the production parser, sorted replay cursor and Lua snapshots together.
	{
		const auto ScriptPath = ScriptsDirectory / "replay.lua";
		const auto ReportPath = Root / "replay.json";
		MAHO_TEST_REQUIRE(Context, WriteFileText(ScriptPath, R"LUA(
local n = 0
function OnTick(dt)
	n = n + 1
	assert(Time.GetFrame() == n and Time.GetElapsed() == (n - 1) * 0.125)
	assert(dt == 0.125 and Time.GetFixedDelta() == dt and Time.GetDelta() == dt)
	assert(Input.IsKeyDown(68) == (n == 2 or n == 3))
	assert(Input.WasKeyPressed(68) == (n == 1 or n == 2))
	assert(Input.GetMoveAxis(0) == ((n == 2 or n == 3) and 1 or 0))
end
)LUA"));
		const FChildResult Replay = RunChildProcess(PlayerPath,
			{ "--demo", "--headless", "--width=64", "--height=64", "--frames=4", "--fixed-dt=0.125",
				"--input-events=4:D:up,1:D:down,1:D:up,2:D:down,3:D:hold",
				"--script=" + WideToUtf8(ScriptPath.wstring()), "--require-script",
				"--save-file=" + WideToUtf8((Root / "replay.mscene").wstring()),
				"--shader-library=" + ShaderArgument, "--runtime-report=" + WideToUtf8(ReportPath.wstring()) },
			Root, "command_replay", 300000u);
		MAHO_TEST_REQUIRE_MSG(Context, Replay.Succeeded(), Replay.Combined());
		const auto Report = ReadFileText(ReportPath);
		std::int64_t Steps = 0;
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Report, "simulationSteps", Steps) && Steps == 4);
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Report, "pendingSimulationSteps", Steps) && Steps == 0);
	}

	// Relative motion and focus edges share one ordered stream, including on frames
	// that lose and regain focus. Verify the simulation and performance descriptors agree.
	{
		const auto ScriptPath = ScriptsDirectory / "mouse.lua";
		MAHO_TEST_REQUIRE(Context, WriteFileText(ScriptPath, R"LUA(
function OnTick(dt)
	local n = Time.GetFrame()
	assert(Input.IsKeyDown(68) == (n == 1 or n == 3))
	assert(Input.WasKeyPressed(68) == (n == 1 or n == 3))
	assert(Input.GetMouseDelta(0) == ({4, 0, 1, 4})[n])
	assert(Input.GetMouseDelta(1) == ({-3, 0, 2, 6})[n])
end
)LUA"));
		const auto Path = Root / "motion.trace";
		const auto Perf = Root / "motion.json";
		const std::string Spec =
			"3:mouse:5:5,3:focus:gained,3:mouse:1.5:-2,3:mouse:-0.5:4,3:D,"
			"1:mouse:4:-3,1:D,2:mouse:7:0,2:focus:lost,2:focus:lost,2:mouse:10:11,2:D,"
			"4:mouse:300:300,4:focus:lost,4:focus:gained,4:mouse:4:6";
		const auto Replay = RunChildProcess(PlayerPath, { "--demo", "--simulate", "--frames=4",
			"--input-events=" + Spec, "--require-script", "--script=" + WideToUtf8(ScriptPath.wstring()),
			"--save-file=" + WideToUtf8((Root / "motion.mscene").wstring()),
			"--world-record=" + WideToUtf8(Path.wstring()), "--perf-mode=steps",
			"--perf-report=" + WideToUtf8(Perf.wstring()) }, Root, "mouse_replay", 120000u);
		MAHO_TEST_REQUIRE_MSG(Context, Replay.Succeeded(), Replay.Combined());
		std::string Digest;
		MAHO_TEST_REQUIRE(Context, TryReadJsonString(ReadFileText(Perf), "scheduledInputSha256", Digest));
		MAHO_TEST_CHECK(Context, Digest.size() == 64 && ContainsFold(ReadFileText(Path), "input=" + Digest));

		const auto File = Root / "motion.txt";
		for (const bool ChangeFocus : { false, true })
		{
			auto Changed = Spec;
			if (ChangeFocus)
			{
				Changed.replace(Changed.find("focus:lost"), 10, "focus:gained");
			}
			else
			{
				Changed.replace(Changed.find("10:11"), 5, "10:12");
			}
			MAHO_TEST_REQUIRE(Context, WriteFileText(File, Changed));
			const auto Other = RunChildProcess(PlayerPath, { "--demo", "--simulate", "--frames=4",
				"--input-script=" + WideToUtf8(File.wstring()), "--perf-mode=steps",
				"--perf-report=" + WideToUtf8(Perf.wstring()) }, Root, "mouse_digest", 120000u);
			MAHO_TEST_REQUIRE_MSG(Context, Other.Succeeded(), Other.Combined());
			std::string OtherDigest;
			MAHO_TEST_CHECK(Context, TryReadJsonString(ReadFileText(Perf), "scheduledInputSha256", OtherDigest)
				&& OtherDigest != Digest);
		}
		for (const auto* Bad : { "1:focus:blur", "1:focus:lost:", "1:mouse:1", "1:mouse::2",
			"1:mouse:1:nan", "1:mouse:1:1e99", "1:mouse:1:2:3", "1:D:up:extra" })
		{
			const auto Invalid = RunChildProcess(PlayerPath, { "--demo", "--simulate", "--frames=1",
				std::string("--input-events=") + Bad }, Root, "bad_input", 120000u);
			MAHO_TEST_CHECK_MSG(Context, !Invalid.Succeeded() && ContainsFold(Invalid.Combined(), "CliInvalidValue"), Bad);
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (9) a Lua TICK ERROR halts the run, and a STALE screenshot is never claimed as this run's capture
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::filesystem::path StalePath  = Root / std::filesystem::path("stale") / "frame.png";
		const std::filesystem::path ReportPath = Root / std::filesystem::path("stale") / "report.json";
		// Bytes that are NOT a PNG: a previous run's leftover, exactly what must never be claimed.
		MAHO_TEST_REQUIRE(Context, WriteFileText(StalePath, "NOT-A-FRESH-FRAME\n"));
		const std::vector<std::byte> StaleBefore = ReadFileBytes(StalePath);
		MAHO_TEST_REQUIRE(Context, !StaleBefore.empty());
		const std::string StaleDigest = Sha256Hex(StaleBefore);

		const FChildResult LuaError = RunChildProcess(PlayerPath,
			{ "--demo", "--headless", "--width=640", "--height=360", "--frames=10",
				"--shader-library=" + ShaderArgument, "--script=" + ThrowingScriptPath, "--require-script",
				"--perf-report=" + WideToUtf8((Root / "failed-perf.json").wstring()),
				"--capture=" + WideToUtf8(StalePath.wstring()),
				"--runtime-report=" + WideToUtf8(ReportPath.wstring()) },
			Root, "lua_tick_error", 600000u);

		MAHO_TEST_REQUIRE(Context, LuaError.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !LuaError.bTimedOut, "a script error must STOP the run, not hang it");
		MAHO_TEST_CHECK_MSG(Context, !LuaError.Succeeded(),
			"a Lua tick error must exit non-zero, got " + std::to_string(LuaError.ExitCode));
		MAHO_TEST_CHECK_MSG(Context, ContainsFold(LuaError.Combined(), "maho-contract-player-tick-boom"),
			"the failure must carry the script's own error text: " + LuaError.Combined());

		const auto Perf = ReadFileText(Root / "failed-perf.json");
		bool PerfComplete = true;
		std::int64_t Samples = 0;
		MAHO_TEST_CHECK(Context, TryReadJsonBool(Perf, "complete", PerfComplete) && !PerfComplete);
		MAHO_TEST_CHECK(Context, TryReadJsonNumber(Perf, "sampleCount", Samples) && Samples == 1);
		MAHO_TEST_CHECK(Context, ContainsFold(Perf, "Simulation.ScriptTick"));

		// The stale file may not survive as "the frame this run captured": the player either removes it
		// (its documented stale-screenshot rule) or leaves it untouched -- it may never REPLACE it with a
		// picture while reporting that the run succeeded.
		const bool bStaleStillPresent = std::filesystem::exists(StalePath);
		if (bStaleStillPresent)
		{
			const std::vector<std::byte> StaleAfter = ReadFileBytes(StalePath);
			MAHO_TEST_CHECK_MSG(Context, Sha256Hex(StaleAfter) == StaleDigest,
				"a failed run must not overwrite the stale screenshot (sha256 changed)");
			std::uint32_t StaleWidth  = 0;
			std::uint32_t StaleHeight = 0;
			MAHO_TEST_CHECK_MSG(Context, !TryReadPngSize(StaleAfter, StaleWidth, StaleHeight),
				"and it must still be the stale bytes, not a fresh frame");
		}
		else
		{
			Context.Report("the failed run removed the stale capture at the destination (its documented "
						   "stale-screenshot rule), so nothing can describe it as this run's frame");
		}

		// The runtime report survives the failure on purpose: it is how a pipeline learns WHY. What it must
		// never say is that this run produced a frame.
		MAHO_TEST_REQUIRE_MSG(Context, std::filesystem::exists(ReportPath),
			"a FAILED run must still write its runtime report (it is how a pipeline learns WHY)");
		{
			const std::string Report = ReadFileText(ReportPath);

			bool bCaptured = false;
			MAHO_TEST_CHECK_MSG(Context, TryReadJsonBool(Report, "captured", bCaptured),
				"the failure report must state `captured`: " + Report);
			MAHO_TEST_CHECK_MSG(Context, !bCaptured,
				"a failed run must NOT report `captured: true`: " + Report);

			std::string Stage;
			MAHO_TEST_CHECK_MSG(Context, TryReadJsonString(Report, "scriptErrorStage", Stage),
				"the report must name the stage the script failed at: " + Report);
			MAHO_TEST_CHECK_MSG(Context, Stage == "Tick",
				"the throwing callback is the tick, so scriptErrorStage must be 'Tick', got '" + Stage + "'");

			std::string ScriptError;
			MAHO_TEST_CHECK(Context, TryReadJsonString(Report, "scriptError", ScriptError));
			MAHO_TEST_CHECK_MSG(Context, ContainsFold(ScriptError, "maho-contract-player-tick-boom"),
				"the report must carry the script's own message verbatim: " + ScriptError);

			std::int64_t Frames = -1;
			MAHO_TEST_CHECK(Context, TryReadJsonNumber(Report, "framesCompleted", Frames));
			MAHO_TEST_CHECK_MSG(Context, Frames >= 0 && Frames < 10,
				"the run must have STOPPED before the 10 requested frames, got "
					+ std::to_string(Frames));

			// A failing run has no capture to promote, so the byte/sha members must stay empty.
			std::string Sha;
			if (TryReadJsonString(Report, "captureSha256", Sha))
			{
				MAHO_TEST_CHECK_MSG(Context, Sha.empty(),
					"a failed run must not publish a capture digest, got '" + Sha + "'");
			}
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (10) a MISSING ShaderLibrary.bin is refused -- an offline-packed spv library is not optional
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::filesystem::path MissingLibrary =
			Root / std::filesystem::path("no_such_library") / "ShaderLibrary.bin";
		const std::filesystem::path CapturePath = Root / std::filesystem::path("noshader") / "frame.png";

		const FChildResult NoLibrary = RunChildProcess(PlayerPath,
			{ "--demo", "--headless", "--width=64", "--height=64", "--frames=2",
				"--shader-library=" + WideToUtf8(MissingLibrary.wstring()),
				"--capture=" + WideToUtf8(CapturePath.wstring()) },
			Root, "missing_shader_library", 300000u);

		MAHO_TEST_REQUIRE(Context, NoLibrary.bStarted);
		MAHO_TEST_CHECK_MSG(Context, !NoLibrary.bTimedOut, "a missing shader library must fail fast");
		MAHO_TEST_CHECK_MSG(Context, !NoLibrary.Succeeded(),
			"a missing ShaderLibrary.bin must be REFUSED with a non-zero exit (this build has no runtime "
			"shader compiler), got " + std::to_string(NoLibrary.ExitCode));
		MAHO_TEST_CHECK_MSG(Context, !std::filesystem::exists(CapturePath),
			"and it must not have produced a frame");
		MAHO_TEST_CHECK_MSG(Context, ContainsFold(NoLibrary.Combined(), "shaderlibrary")
				|| ContainsFold(NoLibrary.Combined(), "shader library"),
			"the refusal must name the missing library: " + NoLibrary.Combined());
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// (11) the input tree survived every single run above
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	CheckTreeUnchanged(Context, InputDirectory, InputBefore, "the whole negative matrix");
#endif
}

} // namespace

MAHO_TEST_CASE("Simulation.Player", RunSimulationPlayer)
MAHO_TEST_CASE("GamePlayer.HonestReporting", RunGamePlayerHonestReporting)
