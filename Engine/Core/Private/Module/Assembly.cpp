#include <Core/Module/Assembly.h>

#include <atomic>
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
#else
#	include <dlfcn.h>
#	include <unistd.h>
#	if defined(__APPLE__)
#		include <climits>
#		include <cstdint>
#		include <mach-o/dyld.h>
#	endif
#endif

namespace Maho
{
namespace
{

std::atomic<std::uint64_t> GShadowSequence{ 1 };

[[nodiscard]] std::uint64_t CurrentProcessId() noexcept
{
#if defined(_WIN32)
	return static_cast<std::uint64_t>(GetCurrentProcessId());
#else
	return static_cast<std::uint64_t>(getpid());
#endif
}

#if defined(_WIN32)

[[nodiscard]] std::wstring Utf8ToWide(std::string_view Utf8)
{
	if (Utf8.empty())
	{
		return {};
	}
	const int Required = MultiByteToWideChar(
		CP_UTF8, 0, Utf8.data(), static_cast<int>(Utf8.size()), nullptr, 0);
	if (Required <= 0)
	{
		return {};
	}
	std::wstring Wide(static_cast<std::size_t>(Required), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, Utf8.data(), static_cast<int>(Utf8.size()), Wide.data(), Required);
	return Wide;
}

[[nodiscard]] std::string WideToUtf8(std::wstring_view Wide)
{
	if (Wide.empty())
	{
		return {};
	}
	const int Required = WideCharToMultiByte(
		CP_UTF8, 0, Wide.data(), static_cast<int>(Wide.size()), nullptr, 0, nullptr, nullptr);
	if (Required <= 0)
	{
		return {};
	}
	std::string Utf8(static_cast<std::size_t>(Required), '\0');
	WideCharToMultiByte(
		CP_UTF8, 0, Wide.data(), static_cast<int>(Wide.size()), Utf8.data(), Required, nullptr, nullptr);
	return Utf8;
}

[[nodiscard]] std::string FormatWin32Error(DWORD Code)
{
	if (Code == 0)
	{
		return {};
	}
	wchar_t* Buffer = nullptr;
	const DWORD Flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
		| FORMAT_MESSAGE_IGNORE_INSERTS;
	const DWORD Length = FormatMessageW(
		Flags, nullptr, Code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
		reinterpret_cast<LPWSTR>(&Buffer), 0, nullptr);
	std::string Result;
	if (Length > 0 && Buffer != nullptr)
	{
		std::wstring_view Text(Buffer, Length);
		while (!Text.empty() && (Text.back() == L'\r' || Text.back() == L'\n' || Text.back() == L' '))
		{
			Text.remove_suffix(1);
		}
		Result = WideToUtf8(Text);
		LocalFree(Buffer);
	}
	else
	{
		Result = "Win32 error " + std::to_string(Code);
	}
	return Result;
}

#endif // defined(_WIN32)

[[nodiscard]] bool HasModuleExtension(std::string_view Path) noexcept
{
#if defined(_WIN32)
	return Path.size() >= 4 && Path.substr(Path.size() - 4) == ".dll";
#elif defined(__APPLE__)
	return Path.size() >= 6 && Path.substr(Path.size() - 6) == ".dylib";
#else
	return Path.size() >= 3 && Path.substr(Path.size() - 3) == ".so";
#endif
}

[[nodiscard]] std::filesystem::path CreateShadowCopy(const std::filesystem::path& Source, std::string& OutError)
{
	std::error_code Ec;
	if (!std::filesystem::is_regular_file(Source, Ec))
	{
		return {};
	}

	const std::filesystem::path ShadowDir = Source.parent_path() / ".maho_shadow";
	std::filesystem::create_directories(ShadowDir, Ec);
	if (Ec)
	{
		OutError = "failed to create shadow dir: " + Ec.message();
		return {};
	}

	const std::uint64_t Seq = GShadowSequence.fetch_add(1, std::memory_order_relaxed);
	const std::string Suffix = "_" + std::to_string(CurrentProcessId()) + "_" + std::to_string(Seq);

#if defined(_WIN32)
	std::filesystem::path ShadowPath = ShadowDir
		/ (Source.stem().wstring() + Utf8ToWide(Suffix) + Source.extension().wstring());
#else
	std::filesystem::path ShadowPath = ShadowDir
		/ (Source.stem().string() + Suffix + Source.extension().string());
#endif

	std::filesystem::copy_file(Source, ShadowPath, std::filesystem::copy_options::overwrite_existing, Ec);
	if (Ec)
	{
		OutError = "failed to create shadow copy: " + Ec.message();
		return {};
	}
	return ShadowPath;
}

} // namespace

std::string ApplyModuleExtension(std::string_view BaseName)
{
	if (HasModuleExtension(BaseName))
	{
		return std::string(BaseName);
	}
#if defined(_WIN32)
	return std::string(BaseName) + ".dll";
#elif defined(__APPLE__)
	return std::string(BaseName) + ".dylib";
#else
	return std::string(BaseName) + ".so";
#endif
}

struct FAssembly::FImpl
{
	void*                 Handle = nullptr;
	std::string           LoadedPath;
	std::string           ShadowPathUtf8;
	std::filesystem::path ShadowFile;
	std::string           LastError;
};

FAssembly::FAssembly()
	: Impl(std::make_unique<FImpl>())
{
}

FAssembly::FAssembly(std::string_view Path, FAssemblyLoadOptions Options)
	: Impl(std::make_unique<FImpl>())
{
	Load(Path, Options);
}

FAssembly::~FAssembly()
{
	if (Impl)
	{
		Unload();
	}
}

FAssembly::FAssembly(FAssembly&& Other) noexcept = default;
FAssembly& FAssembly::operator=(FAssembly&& Other) noexcept = default;

bool FAssembly::Load(std::string_view Path, FAssemblyLoadOptions Options)
{
	Unload();
	Impl->LastError.clear();
	Impl->LoadedPath.clear();
	Impl->ShadowPathUtf8.clear();
	Impl->ShadowFile.clear();

	if (Path.empty())
	{
		Impl->LastError = "empty module path";
		return false;
	}

	const std::string Completed = ApplyModuleExtension(Path);

	std::vector<std::filesystem::path> Candidates;
#if defined(_WIN32)
	Candidates.emplace_back(Utf8ToWide(Completed));
#else
	Candidates.emplace_back(Completed);
#endif

	const std::filesystem::path ExeDir = ExecutableDir();
	if (!ExeDir.empty() && !Candidates.front().is_absolute())
	{
		Candidates.push_back(ExeDir / Candidates.front());
	}

	for (const std::filesystem::path& Candidate : Candidates)
	{
		std::filesystem::path ImageToLoad = Candidate;
		std::filesystem::path ShadowCreated;

		if (Options.bShadowCopy)
		{
			std::string CopyErr;
			ShadowCreated = CreateShadowCopy(Candidate, CopyErr);
			if (ShadowCreated.empty())
			{
				if (!CopyErr.empty())
				{
					Impl->LastError = CopyErr;
				}
				continue;
			}
			ImageToLoad = ShadowCreated;
		}

#if defined(_WIN32)
		HMODULE Module = LoadLibraryW(ImageToLoad.c_str());
		if (Module != nullptr)
		{
			Impl->Handle     = static_cast<void*>(Module);
			Impl->LoadedPath = WideToUtf8(Candidate.wstring());
			if (!ShadowCreated.empty())
			{
				Impl->ShadowFile     = ShadowCreated;
				Impl->ShadowPathUtf8 = WideToUtf8(ShadowCreated.wstring());
			}
			Impl->LastError.clear();
			return true;
		}
		Impl->LastError = FormatWin32Error(::GetLastError());
#else
		void* Module = dlopen(ImageToLoad.c_str(), RTLD_NOW | RTLD_LOCAL);
		if (Module != nullptr)
		{
			Impl->Handle     = Module;
			Impl->LoadedPath = Candidate.string();
			if (!ShadowCreated.empty())
			{
				Impl->ShadowFile     = ShadowCreated;
				Impl->ShadowPathUtf8 = ShadowCreated.string();
			}
			Impl->LastError.clear();
			return true;
		}
		const char* Err = dlerror();
		Impl->LastError = (Err != nullptr) ? Err : "dlopen failed";
#endif

		if (!ShadowCreated.empty())
		{
			std::error_code Ignore;
			std::filesystem::remove(ShadowCreated, Ignore);
		}
	}

	return false;
}

bool FAssembly::Unload()
{
	if (Impl == nullptr || Impl->Handle == nullptr)
	{
		return false;
	}
#if defined(_WIN32)
	FreeLibrary(static_cast<HMODULE>(Impl->Handle));
#else
	dlclose(Impl->Handle);
#endif
	Impl->Handle = nullptr;
	Impl->LoadedPath.clear();

	if (!Impl->ShadowFile.empty())
	{
		std::error_code Ignore;
		std::filesystem::remove(Impl->ShadowFile, Ignore);
		Impl->ShadowFile.clear();
		Impl->ShadowPathUtf8.clear();
	}
	return true;
}

bool FAssembly::IsLoaded() const noexcept
{
	return Impl != nullptr && Impl->Handle != nullptr;
}

void* FAssembly::GetSymbol(const char* SymbolName) const noexcept
{
	if (Impl == nullptr || Impl->Handle == nullptr || SymbolName == nullptr)
	{
		return nullptr;
	}
#if defined(_WIN32)
	return reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(Impl->Handle), SymbolName));
#else
	return dlsym(Impl->Handle, SymbolName);
#endif
}

const std::string& FAssembly::GetLoadedPath() const noexcept
{
	static const std::string Empty;
	return Impl ? Impl->LoadedPath : Empty;
}

const std::string& FAssembly::GetShadowPath() const noexcept
{
	static const std::string Empty;
	return Impl ? Impl->ShadowPathUtf8 : Empty;
}

const std::string& FAssembly::GetLastError() const noexcept
{
	static const std::string Empty;
	return Impl ? Impl->LastError : Empty;
}

std::filesystem::path FAssembly::ExecutableDir()
{
#if defined(_WIN32)
	std::wstring Buffer(MAX_PATH, L'\0');
	for (;;)
	{
		const DWORD Written = GetModuleFileNameW(
			nullptr, Buffer.data(), static_cast<DWORD>(Buffer.size()));
		if (Written == 0)
		{
			return {};
		}
		if (Written < Buffer.size())
		{
			Buffer.resize(Written);
			return std::filesystem::path(Buffer).parent_path();
		}
		Buffer.resize(Buffer.size() * 2);
	}
#elif defined(__APPLE__)
	std::uint32_t Size = PATH_MAX;
	std::string Buffer(Size, '\0');
	if (_NSGetExecutablePath(Buffer.data(), &Size) == 0)
	{
		return std::filesystem::path(Buffer.c_str()).parent_path();
	}
	return {};
#elif defined(__linux__)
	std::error_code Ec;
	const std::filesystem::path Path = std::filesystem::read_symlink("/proc/self/exe", Ec);
	return Ec ? std::filesystem::path{} : Path.parent_path();
#else
	return {};
#endif
}

} // namespace Maho
