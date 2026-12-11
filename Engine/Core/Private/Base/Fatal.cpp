#include <Core/Base/Fatal.h>

// Single-TU compile-time build-matrix guard: guarantees every build goes through
// MahoBuildConfig.cmake and forbids Shipping x Editor.
#ifndef MAHO_BUILD_TYPE
#	error "MAHO_BUILD_TYPE is undefined: configure this target via MahoBuildConfig.cmake."
#endif
#ifndef MAHO_BUILD_TARGET
#	error "MAHO_BUILD_TARGET is undefined: configure this target via MahoBuildConfig.cmake."
#endif
#if defined(MAHO_EDITOR_BUILD) && defined(MAHO_BUILD_SHIPPING)
#	error "Shipping x Editor is forbidden. Ship an editor with Release x Editor."
#endif

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>

#if defined(_WIN32)
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <Windows.h>
#endif

namespace Maho
{
namespace
{

std::mutex                 GFatalMutex;
std::atomic<FErrorSinkFn>  GErrorSink{ nullptr };
bool                       bHandlersInstalled = false;
bool                       bInsideReportFatal = false;

[[noreturn]] void TerminateHandler()
{
	const char* Message = "std::terminate called (no active exception)";
	std::string Owned;
	try
	{
		if (std::current_exception())
		{
			try
			{
				std::rethrow_exception(std::current_exception());
			}
			catch (const std::exception& Exception)
			{
				Owned   = std::string("std::terminate: ") + Exception.what();
				Message = Owned.c_str();
			}
			catch (...)
			{
				Message = "std::terminate: unknown exception";
			}
		}
	}
	catch (...)
	{
		Message = "std::terminate: failed to inspect exception";
	}
	ReportFatal(Message);
}

#if defined(_WIN32)

[[noreturn]] void PrintAddressStack(const char* Why)
{
	void* Frames[40] = {};
	const USHORT Count = RtlCaptureStackBackTrace(1, 40, Frames, nullptr);
	std::fprintf(stderr, "Maho CRASH (%s): %u frames\n", Why, static_cast<unsigned>(Count));

	for (USHORT I = 0; I < Count; ++I)
	{
		char Where[MAX_PATH + 32] = "?";
		char ModulePath[MAX_PATH] = {};
		HMODULE Module = nullptr;
		if (GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(Frames[I]), &Module) != 0
			&& Module != nullptr
			&& GetModuleFileNameA(Module, ModulePath, MAX_PATH) != 0)
		{
			const char* Name = std::strrchr(ModulePath, '\\');
			Name = (Name != nullptr) ? (Name + 1) : ModulePath;
			const unsigned long long Offset = static_cast<unsigned long long>(
				reinterpret_cast<std::uintptr_t>(Frames[I]) - reinterpret_cast<std::uintptr_t>(Module));
			std::snprintf(Where, sizeof(Where), "%s+0x%llX", Name, Offset);
		}
		std::fprintf(stderr, "  #%02u %p  %s\n", static_cast<unsigned>(I), Frames[I], Where);
	}
	std::fflush(stderr);
	std::abort();
}

void OnInvalidParameter(const wchar_t* Expression, const wchar_t* Function, const wchar_t* File,
	unsigned int Line, std::uintptr_t)
{
	std::fprintf(stderr, "Maho CRASH (invalid parameter): %ls\n  at %ls:%u\n  expr: %ls\n",
		Function != nullptr ? Function : L"(unknown)",
		File != nullptr ? File : L"(unknown)", Line,
		Expression != nullptr ? Expression : L"(unknown)");
	std::fflush(stderr);
	PrintAddressStack("invalid parameter");
}

void OnAbort(int)
{
	std::fprintf(stderr, "Maho CRASH (SIGABRT)\n");
	std::fflush(stderr);
	PrintAddressStack("SIGABRT");
}

LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* Info)
{
	std::fprintf(stderr, "Maho CRASH (exception %08lx) at %p\n",
		Info != nullptr ? Info->ExceptionRecord->ExceptionCode : 0ul,
		Info != nullptr ? Info->ExceptionRecord->ExceptionAddress : nullptr);
	std::fflush(stderr);
	PrintAddressStack("exception");
}

#endif // defined(_WIN32)

} // namespace

void SetErrorSink(FErrorSinkFn Sink) noexcept
{
	GErrorSink.store(Sink, std::memory_order_release);
}

void InstallFatalHandlers()
{
	std::lock_guard Lock(GFatalMutex);
	if (bHandlersInstalled)
	{
		return;
	}
	std::set_terminate(TerminateHandler);
#if defined(_WIN32)
	_set_invalid_parameter_handler(OnInvalidParameter);
	std::signal(SIGABRT, OnAbort);
	SetUnhandledExceptionFilter(OnUnhandledException);
#endif
	bHandlersInstalled = true;
}

[[noreturn]] void ReportFatal(const char* Message)
{
#if defined(_WIN32)
	SetConsoleOutputCP(CP_UTF8);
#endif
	const char* Text = Message ? Message : "(null)";
	{
		std::lock_guard Lock(GFatalMutex);
		if (bInsideReportFatal)
		{
			std::fprintf(stderr, "Maho: recursive ReportFatal: %s\n", Text);
			std::abort();
		}
		bInsideReportFatal = true;
	}

	if (FErrorSinkFn Sink = GErrorSink.load(std::memory_order_acquire))
	{
		Sink(true, Text);
	}
	std::fprintf(stderr, "Maho FATAL: %s\n", Text);
	std::fflush(stderr);
	std::abort();
}

void ReportError(const char* Message)
{
	const char* Text = Message ? Message : "(null)";
	if (FErrorSinkFn Sink = GErrorSink.load(std::memory_order_acquire))
	{
		Sink(false, Text);
	}
	std::lock_guard Lock(GFatalMutex);
	std::fprintf(stderr, "Maho ERROR: %s\n", Text);
	std::fflush(stderr);
}

void ReportEnsureBreak(const char* Message)
{
	ReportError(Message);
#if defined(_WIN32) && defined(_MSC_VER)
	if (IsDebuggerPresent())
	{
		__debugbreak();
	}
#endif
}

} // namespace Maho
