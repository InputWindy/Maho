/// @file
/// @brief Fatal/error reporting, pluggable 1-to-1 error sink, and contract assertion macros.
///
/// `MAHO_DO_CHECK` and `MAHO_DO_ENSURE` are injected exclusively by `cmake/MahoBuildConfig.cmake`.
/// There are deliberately no `#ifndef` fallbacks here so an unconfigured target fails loudly.
#pragma once

#include <Core/Base/Export.h>

#include <cstdio>

namespace Maho
{

using FErrorSinkFn = void (*)(bool bFatal, const char* Message);

/// @brief Installs an optional 1-to-1 sink (e.g. from the Log plugin) to receive error/fatal reports.
///        Pass `nullptr` on plugin shutdown to detach.
MAHO_CORE_API void SetErrorSink(FErrorSinkFn Sink) noexcept;

/// @brief Reports a fatal contract violation and terminates the process.
[[noreturn]] MAHO_CORE_API void ReportFatal(const char* Message);

/// @brief Reports a recoverable error and continues execution.
MAHO_CORE_API void ReportError(const char* Message);

/// @brief Reports an ensure failure and breaks into an attached debugger.
MAHO_CORE_API void ReportEnsureBreak(const char* Message);

/// @brief Installs process-wide terminate / crash / stacktrace handlers.
MAHO_CORE_API void InstallFatalHandlers();

} // namespace Maho

#if MAHO_DO_CHECK

#	define MAHO_CHECK(Expr)                                                           \
		do {                                                                          \
			if (!(Expr)) {                                                            \
				::Maho::ReportFatal("MAHO_CHECK failed: " #Expr " at " __FILE__);     \
			}                                                                         \
		} while (0)

#	define MAHO_CHECKF(Expr, Fmt, ...)                                               \
		do {                                                                          \
			if (!(Expr)) {                                                            \
				char MAHO_CheckMsg[512];                                              \
				std::snprintf(MAHO_CheckMsg, sizeof(MAHO_CheckMsg),                   \
					Fmt __VA_OPT__(,) __VA_ARGS__);                                   \
				::Maho::ReportFatal(MAHO_CheckMsg);                                   \
			}                                                                         \
		} while (0)

#else

#	define MAHO_CHECK(Expr) ((void)0)
#	define MAHO_CHECKF(Expr, Fmt, ...) ((void)0)

#endif

#define MAHO_VERIFY(Expr)                                                             \
	do {                                                                              \
		if (!(Expr)) {                                                                \
			::Maho::ReportFatal("MAHO_VERIFY failed: " #Expr " at " __FILE__);        \
		}                                                                             \
	} while (0)

#if MAHO_DO_ENSURE

#	define MAHO_ENSURE(Expr)                                                         \
		do {                                                                          \
			static bool MAHO_EnsureOnce = false;                                      \
			if (!(Expr) && !MAHO_EnsureOnce) {                                        \
				MAHO_EnsureOnce = true;                                               \
				::Maho::ReportError("MAHO_ENSURE failed: " #Expr " at " __FILE__);    \
			}                                                                         \
		} while (0)

#	define MAHO_ENSURE_BREAK(Expr, Fmt, ...)                                         \
		do {                                                                          \
			static bool MAHO_EnsureBreakOnce = false;                                 \
			if (!(Expr) && !MAHO_EnsureBreakOnce) {                                   \
				MAHO_EnsureBreakOnce = true;                                          \
				char MAHO_EnsureBreakMsg[512];                                        \
				std::snprintf(MAHO_EnsureBreakMsg, sizeof(MAHO_EnsureBreakMsg),       \
					Fmt __VA_OPT__(,) __VA_ARGS__);                                   \
				::Maho::ReportEnsureBreak(MAHO_EnsureBreakMsg);                       \
			}                                                                         \
		} while (0)

#else

#	define MAHO_ENSURE(Expr) ((void)0)
#	define MAHO_ENSURE_BREAK(Expr, Fmt, ...) ((void)0)

#endif
