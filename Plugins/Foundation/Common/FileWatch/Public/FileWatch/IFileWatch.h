/// @file
/// @brief The cross-platform directory-watch contract (`IFileWatchService`): value handles, value events
///        and a multi-consumer cursor ring -- with ZERO platform header leakage.
///
/// The Windows implementation (`FileWatch.dll`) is an asynchronous `ReadDirectoryChangesW` + `OVERLAPPED`
/// loop on its own thread, so a watched directory costs no polling CPU at all, and `Unwatch` / `Shutdown`
/// return immediately (`SetEvent` + `CancelIoEx`, never a blocking join on an in-flight read).
///
/// What a consumer may rely on:
///   - **Events are values, never callbacks.** There is no `Delegate` and no registration step: every
///     consumer keeps its OWN `std::uint64_t` cursor and calls `ReadEvents`, so two subsystems (a script
///     hot-reloader and an asset hot-reloader, say) both observe every change instead of stealing it.
///   - **Paths are UTF-8 with `/` separators and are absolute.** A directory whose name is Chinese
///     (`.../中文目录/...`) survives the round trip: the implementation builds every `std::filesystem::path`
///     from `char8_t` (the wide `CreateFileW` path underneath), never from the ANSI code page.
///   - **Writes are debounced.** A file saved by an editor in several `write()` calls inside `DebounceMs`
///     produces ONE event for that file (a create followed by its first write reports `Added`, not
///     `Added` + `Modified`).
///   - **The ring is bounded and the cursor is the consumer's.** A consumer that lags further than the
///     ring's capacity resumes at the OLDEST retained event rather than replaying garbage or losing the
///     sequence ordering.
///
/// Purity: this header includes NO `<Windows.h>`, no third-party header and no other plugin's header --
/// only `MahoCore`'s service-registry lookup plus the standard library -- so it compiles anywhere and
/// `FileWatch.Interfaces` is include-paths-only.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief What happened to ONE path inside a watched directory.
enum class EFileWatchEventType : std::uint8_t
{
	Added    = 0, ///< the path did not exist and now does
	Modified = 1, ///< the contents / size / timestamp of an existing path changed
	Removed  = 2, ///< the path no longer exists
	Renamed  = 3, ///< the path moved: `Path` is the new name, `OldPath` the old one
};

/// @brief Identity of one watched directory (`Id == 0` means invalid; a never-reused monotonically
///        increasing id, so a stale handle can never address a directory that was watched later).
struct FFileWatchHandle
{
	std::uint64_t Id = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }
	[[nodiscard]] constexpr bool operator==(const FFileWatchHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FFileWatchHandle&) const noexcept = default;
};

/// @brief One change report (a pure value: it owns its strings, so it is safe to keep after the watch).
struct FFileWatchEvent
{
	std::uint64_t       Sequence    = 0;                       ///< process-monotonic; `> 0`, strictly increasing
	FFileWatchHandle    WatchHandle{};                         ///< which watch produced it
	EFileWatchEventType Type        = EFileWatchEventType::Modified; ///< what happened
	std::string         Path;                                  ///< UTF-8 absolute path, `/` separators
	std::string         OldPath;                               ///< only meaningful for `Renamed`
};

/// @brief The directory-watch service implemented by the anonymous `FileWatch.dll` plugin.
class IFileWatchService
{
public:
	virtual ~IFileWatchService() = default;

	/// @brief Starts watching a directory.
	/// @param VirtualOrPhysicalDir An `IPaths` virtual path (`"Saved/HotReload"`) or a physical path. It is
	///        resolved through `GetPaths()` when that plugin is installed, then made absolute.
	/// @param bRecursive           Whether sub-directories are watched too.
	/// @param DebounceMs           How long writes to the SAME path are merged (0 disables debouncing).
	/// @return A live handle, or `{}` when the directory does not exist / could not be opened.
	virtual FFileWatchHandle WatchDirectory(std::string_view VirtualOrPhysicalDir,
		bool bRecursive = true, std::uint32_t DebounceMs = 30) = 0;

	/// @brief Stops one watch. Returns `false` for an unknown handle (never a double stop).
	/// @note The watcher thread is woken through its stop event and the pending read is canceled with
	///       `CancelIoEx`, so this returns in milliseconds -- it never blocks on the file system.
	virtual bool Unwatch(FFileWatchHandle Handle) = 0;

	/// @brief Stops every watch (the module's `Shutdown` calls this first).
	virtual void UnwatchAll() = 0;

	/// @brief How many directories are being watched right now.
	[[nodiscard]] virtual std::size_t GetWatchCount() const noexcept = 0;

	/// @brief Drains every event NEWER than `InOutCursor` into `OutEvents` (cleared first) and advances it.
	///
	/// The cursor belongs to the caller: two consumers each keep their own `std::uint64_t` (starting at
	/// 0) and both see the same events in the same order. Reading never consumes on anyone else's behalf.
	/// @param InOutCursor In: the last sequence this consumer saw (`0` == nothing yet).
	/// @param OutEvents   Cleared, then filled with every retained event whose sequence is newer.
	virtual void ReadEvents(std::uint64_t& InOutCursor,
		std::vector<FFileWatchEvent>& OutEvents) const = 0;
};

/// @brief The file-watch service, or `nullptr` when `FileWatch.dll` is not installed.
[[nodiscard]] inline IFileWatchService* GetFileWatchService() noexcept
{
	return GetService<IFileWatchService>();
}

} // namespace Maho
