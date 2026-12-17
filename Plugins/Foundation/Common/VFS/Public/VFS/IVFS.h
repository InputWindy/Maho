/// @file
/// @brief Pure interfaces for the virtual file system (`IVirtualFileSystem`, `IVFSBackend`).
///
/// This header is the WHOLE contract of the `VFS` plugin and it is deliberately tiny:
///   - it includes `Core/Module/ServiceRegistry.h` (for `GetService<T>()`) plus standard headers, and
///     NOTHING else -- no `<Windows.h>`, no third-party header, no `Delegate`, no `Kind`;
///   - it declares no implementation, so a consumer links the header-only `VFS.Interfaces` target and
///     resolves the service at run time through `GetVFS()`. `dumpbin /DEPENDENTS` of the consumer never
///     gains `VFS.dll`, and the loader refcount stays clean for a live uninstall.
///
/// Path rules (the contract every backend and every caller shares):
///   - A VIRTUAL path is canonical: it starts with `/`, uses `/` separators, has no trailing `/`, no
///     empty segment, no `.` or `..` segment and no `:`. Anything else is rejected with `false` --
///     the traversal guard lives in the implementation, and the interface states it as the contract so
///     a custom backend can rely on `RelativePath` already being clean.
///   - A RELATIVE path (what a backend sees) is the virtual path minus its mount point: `"a/b.txt"`,
///     never `"/a/b.txt"`. An empty relative path means "the mount root" and is only meaningful for
///     `EnumerateFiles`.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Which mechanism backs one mount point (and, for an enumerated file, which one served it).
///
/// The value travels with every `FVFSFileInfo`, so a caller can tell a packaged file from a loose one
/// without asking the plugin. `Custom` is the escape hatch for an externally supplied `IVFSBackend`.
enum class EVFSMountType : std::uint8_t
{
	Physical = 0, ///< a real directory on disk (read/write unless mounted read-only)
	Memory   = 1, ///< a process-local byte store, never touches the disk
	Pak      = 2, ///< a read-only `.mpak` archive (from a file or from an in-memory image)
	Custom   = 3, ///< an `IVFSBackend` supplied by another module
};

/// @brief Opaque, copyable identity of one mount point.
///
/// `Id == 0` is the invalid handle: every `Mount*` call returns it on failure, and `Unmount` rejects it
/// instead of touching an unrelated mount. Ids are never reused, so a stale handle can never unmount a
/// mount that was created after it.
struct FVFSMountHandle
{
	std::uint64_t Id = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }
	[[nodiscard]] constexpr bool operator==(const FVFSMountHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FVFSMountHandle&) const noexcept = default;
};

/// @brief One file as the virtual file system sees it (the highest-priority provider wins).
struct FVFSFileInfo
{
	std::string   VirtualPath; ///< canonical virtual path, always `'/'`-rooted and `'/'`-separated
	std::uint64_t SizeBytes  = 0;
	bool          bReadOnly  = false;
	EVFSMountType SourceType = EVFSMountType::Physical;
	std::int32_t  Priority   = 0; ///< the priority of the mount that served this file
};

/// @brief One file to place into a `.mpak` image.
struct FVFSPakEntryInput
{
	std::string            RelativePath; ///< in-package path without a leading `'/'`, e.g. "Meshes/SM_Cube.masset"
	std::vector<std::byte> Bytes;        ///< the raw payload, stored verbatim in v1 (flags == 0)
};

/// @brief One pluggable storage mechanism a mount point can delegate to.
///
/// Implement this in ANY module to expose a content source the engine does not know about (a network
/// cache, a database, a procedurally generated tree) and hand it to
/// `IVirtualFileSystem::MountBackend`. The interface is pure and header-only: no implementation, no
/// exported symbol, no `.lib`.
///
/// @warning The implementation object is owned by a `shared_ptr` inside the mount table and may be
///          called from any thread, so every method must be thread-safe on its own. A backend that
///          lives in another module must not be unmounted after that module unloads: call
///          `IVirtualFileSystem::Unmount` (or `UnmountAll`) first.
class IVFSBackend
{
public:
	virtual ~IVFSBackend() = default;

	/// @brief Which mechanism this backend is (reported through `FVFSFileInfo::SourceType`).
	[[nodiscard]] virtual EVFSMountType GetBackendType() const noexcept = 0;

	/// @brief `true` when `WriteFile` / `DeleteFile` are guaranteed to be refused.
	[[nodiscard]] virtual bool IsReadOnly() const noexcept = 0;

	/// @brief `true` when `RelativePath` names a readable file in this backend.
	[[nodiscard]] virtual bool Exists(std::string_view RelativePath) const = 0;

	/// @brief Reads the whole file into `OutBytes` (`false` when it is absent or unreadable).
	virtual bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const = 0;

	/// @brief Reads at most `MaxBytes` starting at `Offset` (the registry's header-only read pattern).
	/// @param OutBytes Replaced with `[Offset, min(Offset + MaxBytes, Size))`. Cleared on failure.
	/// @return `false` when the file is absent, `Offset` is past the end, or the read fails.
	virtual bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
		std::vector<std::byte>& OutBytes) const = 0;

	/// @brief Writes (creates or truncates) one file. Parent directories are the backend's business.
	virtual bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) = 0;

	/// @brief Deletes one file (`false` when it does not exist or the backend refuses).
	virtual bool DeleteFile(std::string_view RelativePath) = 0;

	/// @brief Writes the file's size into `OutSize` (`false` when it does not exist).
	[[nodiscard]] virtual bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const = 0;

	/// @brief Appends every file under `RelativeDir` to `OutRelativePaths`, as mount-relative paths.
	/// @param RelativeDir Canonical relative directory; EMPTY means "the mount root".
	/// @param bRecursive Descend into sub-directories (the walk never follows a reparse point).
	/// @param OutRelativePaths Appended to, not cleared: the caller owns the buffer.
	virtual void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
		std::vector<std::string>& OutRelativePaths) const = 0;
};

/// @brief One resolved backend and file. Mount changes never redirect later reads.
/// The backend is kept alive across unmount, so release this value before unloading its DLL.
/// This pins resolution, not the contents of a mutable file. Consumers verify their own digests.
class FVFSRangeSource
{
public:
	FVFSRangeSource() = default;
	FVFSRangeSource(std::shared_ptr<const IVFSBackend> InBackend, std::string InPath, std::uint64_t InSize)
		: Backend(std::move(InBackend)), Path(std::move(InPath)), Size(InSize) {}

	[[nodiscard]] std::uint64_t GetSize() const noexcept { return Size; }

	[[nodiscard]] bool ReadExact(std::uint64_t Offset, std::size_t Count, std::vector<std::byte>& Out) const
	{
		Out.clear();
		std::uint64_t Current = 0;
		if (!Backend || Offset > Size || Count > Size - Offset
			|| !Backend->GetFileSize(Path, Current) || Current != Size
			|| !Backend->ReadFileRange(Path, Offset, Count, Out) || Out.size() != Count)
		{
			Out.clear();
			return false;
		}
		return true;
	}

private:
	std::shared_ptr<const IVFSBackend> Backend;
	std::string Path;
	std::uint64_t Size = 0;
};

/// @brief The virtual file system service: a priority-ordered mount table over N storage mechanisms.
///
/// Mount resolution is "highest `Priority` wins; at equal priority the LATER mount wins", which is
/// exactly the Patch / Mod layering a shipped game needs: mount the base content at priority 0, mount a
/// patch archive at priority 10 over the same mount point, and every virtual path a consumer asks for
/// resolves to the patch. Unmounting the patch makes the base content visible again with no reload.
///
/// All query methods are `const` and thread-safe (internally `std::shared_mutex`); a backend is kept
/// alive by a `shared_ptr` for the duration of a call, so `Unmount` from another thread never
/// invalidates an in-flight read.
class IVirtualFileSystem
{
public:
	virtual ~IVirtualFileSystem() = default;

	// ── Mount table ────────────────────────────────────────────────────────────────────────

	/// @brief Mounts a real directory. The directory does not have to exist yet (a writer may create
	///        it), but reads resolve only once it does.
	/// @param MountPoint Virtual path the directory appears at (`"/"` or `"/Game"`).
	/// @param PhysicalDir UTF-8 physical directory (a CJK path such as `...\中文目录\...` works).
	/// @param bReadOnly Refuse writes through this mount.
	virtual FVFSMountHandle MountPhysical(std::string_view MountPoint, std::string_view PhysicalDir,
		std::int32_t Priority = 0, bool bReadOnly = false) = 0;

	/// @brief Mounts an empty in-memory store: reads and writes never touch the disk.
	virtual FVFSMountHandle MountMemory(std::string_view MountPoint, std::int32_t Priority = 0) = 0;

	/// @brief Mounts a read-only `.mpak` archive from a physical file (payload stays on disk).
	/// @return An invalid handle when the file is missing, or its header / table of contents is corrupt.
	virtual FVFSMountHandle MountPak(std::string_view MountPoint, std::string_view PakPhysicalPath,
		std::int32_t Priority = 0) = 0;

	/// @brief Mounts a read-only `.mpak` archive that is ALREADY in memory (`bytes` is consumed).
	virtual FVFSMountHandle MountPakFromBytes(std::string_view MountPoint, std::vector<std::byte> PakBytes,
		std::int32_t Priority = 0) = 0;

	/// @brief Mounts an externally supplied backend (see `IVFSBackend`).
	virtual FVFSMountHandle MountBackend(std::string_view MountPoint,
		std::shared_ptr<IVFSBackend> Backend, std::int32_t Priority = 0) = 0;

	/// @brief Removes one mount (`false` for an invalid / already removed handle).
	virtual bool Unmount(FVFSMountHandle Handle) = 0;

	/// @brief Removes every mount (the table is empty afterwards).
	virtual void UnmountAll() = 0;

	/// @brief How many mount points are currently registered.
	[[nodiscard]] virtual std::size_t GetMountCount() const noexcept = 0;

	// ── Unified virtual path IO (all virtual paths are canonicalized; `..` is always refused) ──

	/// @brief `true` when the highest-priority provider has this file.
	[[nodiscard]] virtual bool Exists(std::string_view VirtualPath) const = 0;

	/// @brief Reads one whole file from the highest-priority provider that has it.
	virtual bool ReadFile(std::string_view VirtualPath, std::vector<std::byte>& OutBytes) const = 0;

	/// @brief Reads a byte range from the highest-priority provider that has the file.
	virtual bool ReadFileRange(std::string_view VirtualPath, std::uint64_t Offset, std::size_t MaxBytes,
		std::vector<std::byte>& OutBytes) const = 0;

	/// @brief Reads one file as UTF-8 / ASCII text (`false` when absent or unreadable).
	virtual bool ReadTextFile(std::string_view VirtualPath, std::string& OutText) const = 0;

	/// @brief Writes through the highest-priority WRITABLE provider.
	/// @return `false` when no writable mount matches (or the write itself fails).
	virtual bool WriteFile(std::string_view VirtualPath, std::span<const std::byte> Bytes) = 0;

	/// @brief Deletes through the highest-priority writable provider that actually has the file.
	virtual bool DeleteFile(std::string_view VirtualPath) = 0;

	/// @brief Fills `OutInfo` from the highest-priority provider that has the file.
	[[nodiscard]] virtual bool GetFileInfo(std::string_view VirtualPath, FVFSFileInfo& OutInfo) const = 0;

	/// @brief Merged, de-duplicated listing of every matching mount (high priority overwrites low).
	///
	/// A path that several mounts provide appears ONCE, carrying the metadata of the winning mount, and
	/// the result is sorted by `VirtualPath` so a listing is reproducible and therefore assertable.
	virtual void EnumerateFiles(std::string_view VirtualDir, bool bRecursive,
		std::vector<FVFSFileInfo>& OutFiles) const = 0;

	// ── `.mpak` builder (the writer half of the Pak backend) ──────────────────────────────

	/// @brief Packs `Entries` and writes the archive to a physical destination (parents are created).
	/// @return `false` for an empty entry list, a duplicate / malformed path, or a write failure.
	virtual bool BuildPakFile(std::string_view DestinationPhysicalPath,
		std::span<const FVFSPakEntryInput> Entries) const = 0;

	/// @brief Packs `Entries` into an in-memory `.mpak` image (`false` for the same reasons).
	virtual bool BuildPakBytes(std::span<const FVFSPakEntryInput> Entries,
		std::vector<std::byte>& OutPakBytes) const = 0;

	/// Resolve once. An unreadable file at high priority shadows all lower copies.
	[[nodiscard]] virtual bool OpenRangeSource(std::string_view VirtualPath, FVFSRangeSource& Out) const = 0;
};

/// @brief Anonymous cross-DLL lookup of the virtual file system (`nullptr` when `VFS` is not installed).
///
/// Consumers treat this as an OPTIONAL capability: when it returns `nullptr` (a process that never
/// installed `VFS.dll`) they fall back to their own physical-path behaviour, which is what keeps every
/// pre-VFS test 100% compatible.
[[nodiscard]] inline IVirtualFileSystem* GetVFS() noexcept
{
	return GetService<IVirtualFileSystem>();
}

} // namespace Maho
