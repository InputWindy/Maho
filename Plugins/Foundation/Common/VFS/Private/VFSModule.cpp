/// @file
/// @brief `VFS.dll` — the pure-mechanism virtual file system: one priority-ordered mount table over
///        `Physical` directories, `Memory` stores, `.mpak` archives and externally supplied backends.
///
/// Design points that are load-bearing:
///   - **Zero third-party, zero cross-plugin `.lib`.** The only includes are `MahoCore`, the two
///     header-only interface targets (`Paths.Interfaces`, `Log.Interfaces`) reached exclusively through
///     `GetService<T>()`, and the standard library. `dumpbin /DEPENDENTS VFS.dll` therefore shows
///     exactly `MahoCore.dll`, `KERNEL32.dll` and the CRT.
///   - **UTF-8 everywhere.** Every physical path is built with the `char8_t` range constructor and read
///     back with `u8string()`. `std::filesystem::path(std::string)` would decode a CJK directory name in
///     the ANSI code page, so a workspace under `...\中文目录\...` would silently stop resolving; it does not.
///   - **The traversal guard runs BEFORE any backend sees a path.** `VFSDetail::TryNormalizeVirtualPath`
///     refuses `..`, `.`, `:`, NUL and empty paths, and the resulting RELATIVE path is what a backend
///     receives -- so even a custom backend that naively joins is safe. The physical backend additionally
///     proves the resolved path still sits under its root (defense in depth, not the primary check).
///   - **Priority layering is the product.** Highest `Priority` wins; at equal priority the LATER mount
///     wins. A patch `.mpak` at priority 10 over the base content at priority 0 overrides files, and
///     `Unmount` of the patch makes the base visible again with no reload -- which is what a shipped
///     game's Patch / Mod flow needs.
///   - **Thread safety is internal.** `std::shared_mutex` guards the mount table; a backend is copied out
///     of it as a `shared_ptr` before any IO, so `Unmount` from another thread can never invalidate an
///     in-flight read, and each backend owns the lock its own mutable state needs.
///   - **`.mpak` is integrity-checked, not trusted.** Every full read hashes the payload with FNV-1a 64
///     and refuses a mismatch, so a single flipped byte turns a read into `false` instead of into a
///     silently corrupt asset.
#include <VFS/IVFS.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include "PakFormat.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{

// ── UTF-8 path conversion (the ONE place the engine's path encoding is decided) ─────────────────

/// @brief Builds a filesystem path from UTF-8 bytes (never from the ANSI code page).
[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view Utf8)
{
	if (Utf8.empty())
	{
		return {};
	}
	const auto* Begin = reinterpret_cast<const char8_t*>(Utf8.data());
	return std::filesystem::path(Begin, Begin + Utf8.size());
}

/// @brief The inverse of `PathFromUtf8`: the path as UTF-8 bytes (`u8string`, never `string`).
[[nodiscard]] std::string ToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief `ToUtf8` with `\\` folded to `/`, so a stored prefix compares against a canonical path.
[[nodiscard]] std::string ToGenericUtf8(const std::filesystem::path& Path)
{
	std::string Text = ToUtf8(Path);
	for (char& Character : Text)
	{
		if (Character == '\\')
		{
			Character = '/';
		}
	}
	return Text;
}

// ── Physical backend ─────────────────────────────────────────────────────────────────────────

/// @brief A real directory: the only backend that reaches the OS file system.
///
/// The root is stored ABSOLUTE and normalized, and every access proves the resolved candidate still
/// begins with that root prefix -- the relative path is already `..`-free (the module normalized it),
/// so this is the second lock on the same door.
class FPhysicalBackend final : public Maho::IVFSBackend
{
public:
	FPhysicalBackend(std::filesystem::path InRoot, bool bInReadOnly)
		: Root(std::move(InRoot))
		, bReadOnly(bInReadOnly)
	{
		RootPrefix = ToGenericUtf8(Root);
		if (!RootPrefix.empty() && RootPrefix.back() != '/')
		{
			RootPrefix.push_back('/');
		}
	}

	[[nodiscard]] Maho::EVFSMountType GetBackendType() const noexcept override
	{
		return Maho::EVFSMountType::Physical;
	}

	[[nodiscard]] bool IsReadOnly() const noexcept override { return bReadOnly; }

	[[nodiscard]] bool Exists(std::string_view RelativePath) const override
	{
		const std::filesystem::path Target = ResolveInside(RelativePath);
		if (Target.empty())
		{
			return false;
		}
		std::error_code ErrorCode;
		return std::filesystem::is_regular_file(Target, ErrorCode) && !ErrorCode;
	}

	bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		const std::filesystem::path Target = ResolveInside(RelativePath);
		if (Target.empty())
		{
			return false;
		}

		std::ifstream File(Target, std::ios::binary | std::ios::ate);
		if (!File.is_open())
		{
			return false;
		}
		const std::streamoff Size = File.tellg();
		if (Size < 0)
		{
			return false;
		}
		if (Size == 0)
		{
			return true; // a zero-byte file is a legitimate read, not a failure
		}

		OutBytes.resize(static_cast<std::size_t>(Size));
		File.seekg(0, std::ios::beg);
		File.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Size));
		if (File.fail())
		{
			OutBytes.clear();
			return false;
		}
		return true;
	}

	bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
		std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		const std::filesystem::path Target = ResolveInside(RelativePath);
		if (Target.empty())
		{
			return false;
		}

		std::ifstream File(Target, std::ios::binary | std::ios::ate);
		if (!File.is_open())
		{
			return false;
		}
		const std::streamoff Size = File.tellg();
		if (Size < 0)
		{
			return false;
		}

		const std::uint64_t Total = static_cast<std::uint64_t>(Size);
		if (Offset > Total)
		{
			return false;
		}
		const std::uint64_t Available = Total - Offset;
		const std::uint64_t Wanted    = (static_cast<std::uint64_t>(MaxBytes) < Available)
			? static_cast<std::uint64_t>(MaxBytes)
			: Available;
		if (Wanted == 0)
		{
			return true;
		}

		OutBytes.resize(static_cast<std::size_t>(Wanted));
		File.seekg(static_cast<std::streamoff>(Offset), std::ios::beg);
		if (!File)
		{
			OutBytes.clear();
			return false;
		}
		File.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Wanted));
		if (File.fail())
		{
			OutBytes.clear();
			return false;
		}
		return true;
	}

	bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) override
	{
		if (bReadOnly)
		{
			return false;
		}
		const std::filesystem::path Target = ResolveInside(RelativePath);
		if (Target.empty())
		{
			return false;
		}

		// The parent directories are created HERE (in the backend), so no caller has to know that a
		// packaged write may need to materialize a directory tree first.
		std::error_code             ErrorCode;
		const std::filesystem::path Parent = Target.parent_path();
		if (!Parent.empty() && !std::filesystem::is_directory(Parent, ErrorCode))
		{
			ErrorCode.clear();
			(void)std::filesystem::create_directories(Parent, ErrorCode);
		}

		std::ofstream File(Target, std::ios::binary | std::ios::trunc);
		if (!File.is_open())
		{
			return false;
		}
		if (!Bytes.empty())
		{
			File.write(reinterpret_cast<const char*>(Bytes.data()),
				static_cast<std::streamsize>(Bytes.size()));
		}
		return !File.fail();
	}

	bool DeleteFile(std::string_view RelativePath) override
	{
		if (bReadOnly)
		{
			return false;
		}
		const std::filesystem::path Target = ResolveInside(RelativePath);
		if (Target.empty())
		{
			return false;
		}
		std::error_code ErrorCode;
		const bool      bRemoved = std::filesystem::remove(Target, ErrorCode);
		return bRemoved && !ErrorCode;
	}

	[[nodiscard]] bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const override
	{
		const std::filesystem::path Target = ResolveInside(RelativePath);
		if (Target.empty())
		{
			return false;
		}
		std::error_code ErrorCode;
		if (!std::filesystem::is_regular_file(Target, ErrorCode) || ErrorCode)
		{
			return false;
		}
		ErrorCode.clear();
		const std::uintmax_t Size = std::filesystem::file_size(Target, ErrorCode);
		if (ErrorCode)
		{
			return false;
		}
		OutSize = static_cast<std::uint64_t>(Size);
		return true;
	}

	void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
		std::vector<std::string>& OutRelativePaths) const override
	{
		std::filesystem::path Base = Root;
		if (!RelativeDir.empty())
		{
			std::string Normalized;
			if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativeDir, Normalized))
			{
				return;
			}
			Base /= PathFromUtf8(Normalized);
		}

		std::error_code ErrorCode;
		if (!std::filesystem::is_directory(Base, ErrorCode) || ErrorCode)
		{
			return;
		}

		std::error_code WalkError;
		if (bRecursive)
		{
			std::filesystem::recursive_directory_iterator Iterator(Base, WalkError);
			const std::filesystem::recursive_directory_iterator End;
			while (Iterator != End && !WalkError)
			{
				std::error_code EntryError;
				if (Iterator->is_regular_file(EntryError) && !EntryError)
				{
					AppendRelative(Iterator->path(), OutRelativePaths);
				}
				Iterator.increment(WalkError);
			}
		}
		else
		{
			std::filesystem::directory_iterator Iterator(Base, WalkError);
			const std::filesystem::directory_iterator End;
			while (Iterator != End && !WalkError)
			{
				std::error_code EntryError;
				if (Iterator->is_regular_file(EntryError) && !EntryError)
				{
					AppendRelative(Iterator->path(), OutRelativePaths);
				}
				Iterator.increment(WalkError);
			}
		}
	}

private:
	/// @brief Resolves a mount-relative path inside the root, or returns an empty path.
	[[nodiscard]] std::filesystem::path ResolveInside(std::string_view RelativePath) const
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
		{
			return {};
		}

		const std::filesystem::path Candidate = (Root / PathFromUtf8(Normalized)).lexically_normal();
		const std::string           CandidateText = ToGenericUtf8(Candidate);
		if (CandidateText.size() <= RootPrefix.size()
			|| CandidateText.compare(0, RootPrefix.size(), RootPrefix) != 0)
		{
			return {};
		}
		// A lexical prefix alone cannot prevent junction or symlink escapes. Read-only
		// packages can be supplied by the user, so resolve every access, including
		// delayed page reads. A writer may still mount a not-yet-created root.
		if (bReadOnly)
		{
			std::error_code Error;
			const auto Physical = std::filesystem::canonical(Candidate, Error);
			if (Error) return {};
			const auto Within = Physical.lexically_relative(Root);
			if (Within.empty() || *Within.begin() == "..") return {};
			return Physical;
		}
		return Candidate;
	}

	void AppendRelative(const std::filesystem::path& Path, std::vector<std::string>& OutRelativePaths) const
	{
		const std::filesystem::path Relative = Path.lexically_relative(Root);
		if (Relative.empty())
		{
			return;
		}
		OutRelativePaths.push_back(ToGenericUtf8(Relative));
	}

	std::filesystem::path Root;
	std::string           RootPrefix; ///< `Root` as UTF-8 with a trailing `'/'`, for containment
	bool                  bReadOnly = false;
};

// ── Memory backend ──────────────────────────────────────────────────────────────────────────

/// @brief A process-local byte store: the Patch / Mod scratch layer that never touches the disk.
class FMemoryBackend final : public Maho::IVFSBackend
{
public:
	[[nodiscard]] Maho::EVFSMountType GetBackendType() const noexcept override
	{
		return Maho::EVFSMountType::Memory;
	}

	[[nodiscard]] bool IsReadOnly() const noexcept override { return false; }

	[[nodiscard]] bool Exists(std::string_view RelativePath) const override
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
		{
			return false;
		}
		std::shared_lock Lock(Mutex);
		return Files.find(Normalized) != Files.end();
	}

	bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
		{
			return false;
		}
		std::shared_lock Lock(Mutex);
		const auto       Existing = Files.find(Normalized);
		if (Existing == Files.end())
		{
			return false;
		}
		OutBytes = Existing->second;
		return true;
	}

	bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
		std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
		{
			return false;
		}
		std::shared_lock Lock(Mutex);
		const auto       Existing = Files.find(Normalized);
		if (Existing == Files.end())
		{
			return false;
		}

		const std::vector<std::byte>& Stored = Existing->second;
		const std::uint64_t           Total  = static_cast<std::uint64_t>(Stored.size());
		if (Offset > Total)
		{
			return false;
		}
		const std::uint64_t Available = Total - Offset;
		const std::uint64_t Wanted    = (static_cast<std::uint64_t>(MaxBytes) < Available)
			? static_cast<std::uint64_t>(MaxBytes)
			: Available;
		const auto Begin = Stored.begin() + static_cast<std::ptrdiff_t>(Offset);
		OutBytes.assign(Begin, Begin + static_cast<std::ptrdiff_t>(Wanted));
		return true;
	}

	bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) override
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
		{
			return false;
		}
		std::vector<std::byte> Copy(Bytes.begin(), Bytes.end());
		std::unique_lock       Lock(Mutex);
		Files.insert_or_assign(std::move(Normalized), std::move(Copy));
		return true;
	}

	bool DeleteFile(std::string_view RelativePath) override
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
		{
			return false;
		}
		std::unique_lock Lock(Mutex);
		return Files.erase(Normalized) != 0;
	}

	[[nodiscard]] bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const override
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
		{
			return false;
		}
		std::shared_lock Lock(Mutex);
		const auto       Existing = Files.find(Normalized);
		if (Existing == Files.end())
		{
			return false;
		}
		OutSize = static_cast<std::uint64_t>(Existing->second.size());
		return true;
	}

	void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
		std::vector<std::string>& OutRelativePaths) const override
	{
		std::string Prefix;
		if (!RelativeDir.empty() && !Maho::VFSDetail::TryNormalizeRelativePath(RelativeDir, Prefix))
		{
			return;
		}
		if (!Prefix.empty())
		{
			Prefix.push_back('/');
		}

		std::shared_lock  Lock(Mutex);
		for (const auto& Pair : Files)
		{
			const std::string& Path = Pair.first;
			if (!Prefix.empty() && Path.compare(0, Prefix.size(), Prefix) != 0)
			{
				continue;
			}
			if (!bRecursive)
			{
				const std::string_view Remainder(Path.data() + Prefix.size(),
					Path.size() - Prefix.size());
				if (Remainder.find('/') != std::string_view::npos)
				{
					continue;
				}
			}
			OutRelativePaths.push_back(Path);
		}
	}

private:
	mutable std::shared_mutex                                 Mutex;
	std::unordered_map<std::string, std::vector<std::byte>>   Files;
};

// ── Pak backend ─────────────────────────────────────────────────────────────────────────────

/// @brief A read-only `.mpak` archive: from a physical FILE (payload stays on disk) or from an
///        in-memory IMAGE (mounted directly out of a caller's byte buffer).
///
/// The header and the table of contents are parsed once at mount and stay resident; every read seeks
/// straight to `DataOffset` and validates the payload's FNV-1a 64 checksum, so tampering with one byte
/// turns a read into an honest `false`.
class FPakBackend final : public Maho::IVFSBackend
{
public:
	/// @brief Opens and indexes an archive that lives on disk.
	/// @return `nullptr` when the file is missing, truncated, or its header / TOC is malformed.
	[[nodiscard]] static std::shared_ptr<FPakBackend> OpenFile(std::string_view PakPhysicalPath)
	{
		const std::filesystem::path Source = PathFromUtf8(PakPhysicalPath);
		if (Source.empty())
		{
			return nullptr;
		}

		std::ifstream File(Source, std::ios::binary | std::ios::ate);
		if (!File.is_open())
		{
			return nullptr;
		}
		const std::streamoff Size = File.tellg();
		if (Size < static_cast<std::streamoff>(Maho::VFSDetail::KPakHeaderBytes))
		{
			return nullptr;
		}
		const std::uint64_t TotalBytes = static_cast<std::uint64_t>(Size);

		std::vector<std::byte> HeaderBytes(Maho::VFSDetail::KPakHeaderBytes);
		File.seekg(0, std::ios::beg);
		File.read(reinterpret_cast<char*>(HeaderBytes.data()),
			static_cast<std::streamsize>(HeaderBytes.size()));
		if (File.fail())
		{
			return nullptr;
		}

		Maho::VFSDetail::FPakHeader Header;
		if (!Maho::VFSDetail::ParsePakHeader(
				std::span<const std::byte>(HeaderBytes.data(), HeaderBytes.size()), Header, TotalBytes))
		{
			return nullptr;
		}

		std::vector<std::byte> TocBytes(static_cast<std::size_t>(Header.TocBytes));
		File.seekg(static_cast<std::streamoff>(Header.TocOffset), std::ios::beg);
		if (!File)
		{
			return nullptr;
		}
		if (!TocBytes.empty())
		{
			File.read(reinterpret_cast<char*>(TocBytes.data()), static_cast<std::streamsize>(TocBytes.size()));
			if (File.fail())
			{
				return nullptr;
			}
		}

		auto Backend = std::make_shared<FPakBackend>();
		Backend->PakPathUtf8 = std::string(PakPhysicalPath);
		Backend->PakFileBytes = TotalBytes;
		if (!Maho::VFSDetail::ParsePakToc(std::span<const std::byte>(TocBytes.data(), TocBytes.size()),
				TotalBytes, Header.EntryCount, Backend->Entries))
		{
			return nullptr;
		}
		Backend->bFromBytes = false;
		return Backend;
	}

	/// @brief Indexes an archive image the caller already holds (`Bytes` is consumed by the mount).
	[[nodiscard]] static std::shared_ptr<FPakBackend> OpenBytes(std::vector<std::byte> Bytes)
	{
		Maho::VFSDetail::FPakHeader Header;
		auto                        Backend = std::make_shared<FPakBackend>();
		if (!Maho::VFSDetail::ParsePakImage(std::span<const std::byte>(Bytes.data(), Bytes.size()), Header,
				Backend->Entries))
		{
			return nullptr;
		}
		Backend->PakFileBytes = static_cast<std::uint64_t>(Bytes.size());
		Backend->PakBytes     = std::move(Bytes);
		Backend->bFromBytes   = true;
		return Backend;
	}

	[[nodiscard]] Maho::EVFSMountType GetBackendType() const noexcept override
	{
		return Maho::EVFSMountType::Pak;
	}

	[[nodiscard]] bool IsReadOnly() const noexcept override { return true; }

	[[nodiscard]] bool Exists(std::string_view RelativePath) const override
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
		{
			return false;
		}
		return Entries.find(Normalized) != Entries.end();
	}

	bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		const Maho::VFSDetail::FPakEntry* Entry = FindEntry(RelativePath);
		if (Entry == nullptr)
		{
			return false;
		}

		std::vector<std::byte> Payload;
		if (!ReadEntryBytes(*Entry, 0, Entry->DataSize, Payload))
		{
			return false;
		}

		// Integrity: one flipped byte anywhere in the payload makes this read refuse instead of handing
		// a silently corrupt asset to a codec that would then "decode" garbage.
		const std::uint64_t Actual = Maho::VFSDetail::Fnv1a64(
			std::span<const std::byte>(Payload.data(), Payload.size()));
		if (Actual != Entry->Checksum)
		{
			MAHO_LOG_WARN("VFS", "'.mpak' entry '{}' failed its FNV-1a64 integrity check ({} != {})",
				Entry->Path, Actual, Entry->Checksum);
			return false;
		}

		OutBytes = std::move(Payload);
		return true;
	}

	bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
		std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		const Maho::VFSDetail::FPakEntry* Entry = FindEntry(RelativePath);
		if (Entry == nullptr || Offset > Entry->DataSize)
		{
			return false;
		}

		const std::uint64_t Available = Entry->DataSize - Offset;
		const std::uint64_t Wanted    = (static_cast<std::uint64_t>(MaxBytes) < Available)
			? static_cast<std::uint64_t>(MaxBytes)
			: Available;
		if (!ReadEntryBytes(*Entry, Offset, Wanted, OutBytes))
		{
			return false;
		}

		// A range that happens to cover the WHOLE entry can be verified for free, so it is: the header
		// scans `Asset::ScanContentRoot` does stay cheap, and a caller that asks for everything still
		// gets the tamper check.
		if (Wanted == Entry->DataSize)
		{
			const std::uint64_t Actual = Maho::VFSDetail::Fnv1a64(
				std::span<const std::byte>(OutBytes.data(), OutBytes.size()));
			if (Actual != Entry->Checksum)
			{
				OutBytes.clear();
				return false;
			}
		}
		return true;
	}

	bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) override
	{
		(void)RelativePath;
		(void)Bytes;
		return false; // an archive is immutable by contract; a Patch is a higher-priority mount
	}

	bool DeleteFile(std::string_view RelativePath) override
	{
		(void)RelativePath;
		return false;
	}

	[[nodiscard]] bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const override
	{
		const Maho::VFSDetail::FPakEntry* Entry = FindEntry(RelativePath);
		if (Entry == nullptr)
		{
			return false;
		}
		OutSize = Entry->DataSize;
		return true;
	}

	void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
		std::vector<std::string>& OutRelativePaths) const override
	{
		std::string Prefix;
		if (!RelativeDir.empty() && !Maho::VFSDetail::TryNormalizeRelativePath(RelativeDir, Prefix))
		{
			return;
		}
		if (!Prefix.empty())
		{
			Prefix.push_back('/');
		}

		for (const auto& Pair : Entries)
		{
			const std::string& Path = Pair.first;
			if (!Prefix.empty() && Path.compare(0, Prefix.size(), Prefix) != 0)
			{
				continue;
			}
			if (!bRecursive)
			{
				const std::string_view Remainder(Path.data() + Prefix.size(),
					Path.size() - Prefix.size());
				if (Remainder.find('/') != std::string_view::npos)
				{
					continue;
				}
			}
			OutRelativePaths.push_back(Path);
		}
	}

private:
	[[nodiscard]] const Maho::VFSDetail::FPakEntry* FindEntry(std::string_view RelativePath) const
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeRelativePath(RelativePath, Normalized))
		{
			return nullptr;
		}
		const auto Existing = Entries.find(Normalized);
		return (Existing == Entries.end()) ? nullptr : &Existing->second;
	}

	/// @brief Copies `[OffsetWithin, OffsetWithin + Count)` of one entry's payload into `OutBytes`.
	bool ReadEntryBytes(const Maho::VFSDetail::FPakEntry& Entry, std::uint64_t OffsetWithin,
		std::uint64_t Count, std::vector<std::byte>& OutBytes) const
	{
		OutBytes.clear();
		if (Count == 0)
		{
			return true;
		}
		if (Count > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()))
		{
			return false;
		}
		const std::uint64_t Begin = Entry.DataOffset + OffsetWithin;
		if (Begin > PakFileBytes || Count > PakFileBytes - Begin)
		{
			return false;
		}

		if (bFromBytes)
		{
			const auto First = PakBytes.begin() + static_cast<std::ptrdiff_t>(Begin);
			OutBytes.assign(First, First + static_cast<std::ptrdiff_t>(Count));
			return true;
		}

		std::ifstream File(PathFromUtf8(PakPathUtf8), std::ios::binary);
		if (!File.is_open())
		{
			return false;
		}
		File.seekg(static_cast<std::streamoff>(Begin), std::ios::beg);
		if (!File)
		{
			return false;
		}
		OutBytes.resize(static_cast<std::size_t>(Count));
		File.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Count));
		if (File.fail())
		{
			OutBytes.clear();
			return false;
		}
		return true;
	}

	mutable std::unordered_map<std::string, Maho::VFSDetail::FPakEntry> Entries;
	std::string           PakPathUtf8;  ///< empty for an in-memory archive
	std::vector<std::byte> PakBytes;    ///< the image, when the archive was mounted from bytes
	std::uint64_t         PakFileBytes = 0; ///< the archive's total size (both storage forms)
	bool                  bFromBytes   = false;
};

// ── The module ──────────────────────────────────────────────────────────────────────────────

/// @brief One mount point in the table (priority + creation order decide who wins).
struct FMountRecord
{
	std::uint64_t                      Id = 0;
	std::string                        MountPoint; ///< canonical: "/" or "/a/b"
	std::shared_ptr<Maho::IVFSBackend> Backend;
	std::int32_t                       Priority = 0;
	std::uint64_t                      Sequence = 0; ///< mount order, so "later wins" is reproducible
};

class FVFSModule final
	: public Maho::IModule
	, public Maho::IVirtualFileSystem
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::IVirtualFileSystem>(static_cast<Maho::IVirtualFileSystem*>(this)))
		{
			MAHO_LOG_ERROR("VFS", "IVirtualFileSystem registration failed");
			return false;
		}
		MAHO_LOG_INFO("VFS", "virtual file system ready (Physical / Memory / .mpak / Custom mounts)");
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		UnmountAll();
		Context.Services.Unregister<Maho::IVirtualFileSystem>(
			static_cast<Maho::IVirtualFileSystem*>(this));
		MAHO_LOG_INFO("VFS", "virtual file system shut down (mount table cleared)");
	}

	// ── IVirtualFileSystem: mount table ───────────────────────────────────────────────────
	Maho::FVFSMountHandle MountPhysical(std::string_view MountPoint, std::string_view PhysicalDir,
		std::int32_t Priority, bool bReadOnly) override
	{
		if (PhysicalDir.empty())
		{
			return {};
		}

		std::error_code             ErrorCode;
		std::filesystem::path       Root = PathFromUtf8(PhysicalDir);
		if (Root.is_relative())
		{
			const std::filesystem::path Absolute = std::filesystem::absolute(Root, ErrorCode);
			if (!ErrorCode)
			{
				Root = Absolute;
			}
		}
		if (bReadOnly)
		{
			// Pin the physical directory behind an alias, including an existing
			// parent when the last component has not been created yet.
			Root = std::filesystem::weakly_canonical(Root, ErrorCode);
			if (ErrorCode || !Root.is_absolute()) return {};
		}
		Root = Root.lexically_normal();

		return AddMount(MountPoint, std::make_shared<FPhysicalBackend>(std::move(Root), bReadOnly), Priority);
	}

	Maho::FVFSMountHandle MountMemory(std::string_view MountPoint, std::int32_t Priority) override
	{
		return AddMount(MountPoint, std::make_shared<FMemoryBackend>(), Priority);
	}

	Maho::FVFSMountHandle MountPak(std::string_view MountPoint, std::string_view PakPhysicalPath,
		std::int32_t Priority) override
	{
		std::shared_ptr<FPakBackend> Backend = FPakBackend::OpenFile(PakPhysicalPath);
		if (Backend == nullptr)
		{
			MAHO_LOG_ERROR("VFS", "MountPak('{}') could not open the archive", PakPhysicalPath);
			return {};
		}
		return AddMount(MountPoint, std::move(Backend), Priority);
	}

	Maho::FVFSMountHandle MountPakFromBytes(std::string_view MountPoint, std::vector<std::byte> PakBytes,
		std::int32_t Priority) override
	{
		std::shared_ptr<FPakBackend> Backend = FPakBackend::OpenBytes(std::move(PakBytes));
		if (Backend == nullptr)
		{
			MAHO_LOG_ERROR("VFS", "MountPakFromBytes('{}') rejected a corrupt archive image", MountPoint);
			return {};
		}
		return AddMount(MountPoint, std::move(Backend), Priority);
	}

	Maho::FVFSMountHandle MountBackend(std::string_view MountPoint,
		std::shared_ptr<Maho::IVFSBackend> Backend, std::int32_t Priority) override
	{
		if (Backend == nullptr)
		{
			return {};
		}
		return AddMount(MountPoint, std::move(Backend), Priority);
	}

	bool Unmount(Maho::FVFSMountHandle Handle) override
	{
		if (!Handle.IsValid())
		{
			return false;
		}
		std::unique_lock Lock(Mutex);
		const auto       Existing = std::find_if(Mounts.begin(), Mounts.end(),
			[Handle](const FMountRecord& Record) { return Record.Id == Handle.Id; });
		if (Existing == Mounts.end())
		{
			return false;
		}
		Mounts.erase(Existing);
		return true;
	}

	void UnmountAll() override
	{
		std::unique_lock Lock(Mutex);
		Mounts.clear();
	}

	[[nodiscard]] std::size_t GetMountCount() const noexcept override
	{
		std::shared_lock Lock(Mutex);
		return Mounts.size();
	}

	// ── IVirtualFileSystem: unified virtual path IO ───────────────────────────────────────
	[[nodiscard]] bool Exists(std::string_view VirtualPath) const override
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
		{
			return false;
		}
		for (const FMountRecord& Mount : SnapshotMounts())
		{
			const std::string Relative = RelativeToMount(Mount, Normalized);
			if (!Relative.empty() && Mount.Backend->Exists(Relative))
			{
				return true;
			}
		}
		return false;
	}

	bool ReadFile(std::string_view VirtualPath, std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
		{
			return false;
		}
		for (const FMountRecord& Mount : SnapshotMounts())
		{
			const std::string Relative = RelativeToMount(Mount, Normalized);
			if (!Relative.empty() && Mount.Backend->Exists(Relative))
			{
				if (Mount.Backend->ReadFile(Relative, OutBytes))
				{
					return true;
				}
				OutBytes.clear();
				return false;
			}
		}
		return false;
	}

	bool ReadFileRange(std::string_view VirtualPath, std::uint64_t Offset, std::size_t MaxBytes,
		std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
		{
			return false;
		}
		for (const FMountRecord& Mount : SnapshotMounts())
		{
			const std::string Relative = RelativeToMount(Mount, Normalized);
			if (!Relative.empty() && Mount.Backend->Exists(Relative))
			{
				if (Mount.Backend->ReadFileRange(Relative, Offset, MaxBytes, OutBytes))
				{
					return true;
				}
				OutBytes.clear();
				return false;
			}
		}
		return false;
	}

	bool ReadTextFile(std::string_view VirtualPath, std::string& OutText) const override
	{
		OutText.clear();
		std::vector<std::byte> Bytes;
		if (!ReadFile(VirtualPath, Bytes))
		{
			return false;
		}
		OutText.assign(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
		return true;
	}

	bool WriteFile(std::string_view VirtualPath, std::span<const std::byte> Bytes) override
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
		{
			return false;
		}

		// The FIRST writable mount that matches wins -- whether or not the file already exists there.
		// That is the Patch semantics: a write lands in the topmost writable layer, not in whichever
		// layer happens to contain the old copy.
		for (const FMountRecord& Mount : SnapshotMounts())
		{
			const std::string Relative = RelativeToMount(Mount, Normalized);
			if (Relative.empty() || Mount.Backend->IsReadOnly())
			{
				continue;
			}
			if (Mount.Backend->WriteFile(Relative, Bytes))
			{
				return true;
			}
		}
		return false;
	}

	bool DeleteFile(std::string_view VirtualPath) override
	{
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
		{
			return false;
		}
		for (const FMountRecord& Mount : SnapshotMounts())
		{
			const std::string Relative = RelativeToMount(Mount, Normalized);
			if (Relative.empty() || Mount.Backend->IsReadOnly() || !Mount.Backend->Exists(Relative))
			{
				continue;
			}
			if (Mount.Backend->DeleteFile(Relative))
			{
				return true;
			}
		}
		return false;
	}

	[[nodiscard]] bool OpenRangeSource(std::string_view VirtualPath, Maho::FVFSRangeSource& Out) const override
	{
		Out = {};
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
		{
			return false;
		}
		for (const FMountRecord& Mount : SnapshotMounts())
		{
			std::string Relative = RelativeToMount(Mount, Normalized);
			if (Relative.empty() || !Mount.Backend->Exists(Relative))
			{
				continue;
			}
			std::uint64_t Size = 0;
			if (!Mount.Backend->GetFileSize(Relative, Size))
			{
				return false;
			}
			Out = Maho::FVFSRangeSource(Mount.Backend, std::move(Relative), Size);
			return true;
		}
		return false;
	}

	[[nodiscard]] bool GetFileInfo(std::string_view VirtualPath,
		Maho::FVFSFileInfo& OutInfo) const override
	{
		OutInfo = Maho::FVFSFileInfo{};
		std::string Normalized;
		if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualPath, Normalized))
		{
			return false;
		}
		for (const FMountRecord& Mount : SnapshotMounts())
		{
			const std::string Relative = RelativeToMount(Mount, Normalized);
			std::uint64_t     Size     = 0;
			if (Relative.empty() || !Mount.Backend->Exists(Relative))
			{
				continue;
			}
			if (!Mount.Backend->GetFileSize(Relative, Size))
			{
				return false;
			}
			OutInfo.VirtualPath = Normalized;
			OutInfo.SizeBytes   = Size;
			OutInfo.bReadOnly   = Mount.Backend->IsReadOnly();
			OutInfo.SourceType  = Mount.Backend->GetBackendType();
			OutInfo.Priority    = Mount.Priority;
			return true;
		}
		return false;
	}

	void EnumerateFiles(std::string_view VirtualDir, bool bRecursive,
		std::vector<Maho::FVFSFileInfo>& OutFiles) const override
	{
		OutFiles.clear();
		std::string Dir;
		if (!Maho::VFSDetail::TryNormalizeVirtualPath(VirtualDir, Dir))
		{
			return;
		}

		// Highest priority first, so the FIRST provider of a path is also the one whose metadata the
		// listing reports; `Seen` is what turns "N mounts may have this file" into one entry.
		std::unordered_set<std::string> Seen;
		for (const FMountRecord& Mount : SnapshotMounts())
		{
			if (!Maho::VFSDetail::IsSameOrUnder(Dir, Mount.MountPoint)
				&& !Maho::VFSDetail::IsSameOrUnder(Mount.MountPoint, Dir))
			{
				continue; // no overlap at all between this mount and the requested directory
			}

			std::string RelativeDir;
			if (Dir.size() > Mount.MountPoint.size())
			{
				RelativeDir = (Mount.MountPoint == "/") ? Dir.substr(1) : Dir.substr(Mount.MountPoint.size() + 1);
			}

			std::vector<std::string> RelativePaths;
			Mount.Backend->EnumerateFiles(RelativeDir, bRecursive, RelativePaths);
			for (const std::string& RelativePath : RelativePaths)
			{
				const std::string VirtualPath = Maho::VFSDetail::JoinVirtualPath(Mount.MountPoint, RelativePath);
				if (VirtualPath.empty() || !Maho::VFSDetail::IsSameOrUnder(Dir, VirtualPath))
				{
					continue;
				}
				if (!Seen.insert(VirtualPath).second)
				{
					continue; // a higher-priority mount already listed it
				}

				std::uint64_t Size = 0;
				(void)Mount.Backend->GetFileSize(RelativePath, Size);

				Maho::FVFSFileInfo Info;
				Info.VirtualPath = VirtualPath;
				Info.SizeBytes   = Size;
				Info.bReadOnly   = Mount.Backend->IsReadOnly();
				Info.SourceType  = Mount.Backend->GetBackendType();
				Info.Priority    = Mount.Priority;
				OutFiles.push_back(std::move(Info));
			}
		}

		std::sort(OutFiles.begin(), OutFiles.end(),
			[](const Maho::FVFSFileInfo& Left, const Maho::FVFSFileInfo& Right)
			{ return Left.VirtualPath < Right.VirtualPath; });
	}

	// ── IVirtualFileSystem: `.mpak` builder ───────────────────────────────────────────────
	bool BuildPakFile(std::string_view DestinationPhysicalPath,
		std::span<const Maho::FVFSPakEntryInput> Entries) const override
	{
		std::vector<std::byte> Image;
		if (!BuildPakBytes(Entries, Image))
		{
			return false;
		}

		const std::filesystem::path Destination = PathFromUtf8(DestinationPhysicalPath);
		if (Destination.empty())
		{
			return false;
		}

		std::error_code             ErrorCode;
		const std::filesystem::path Parent = Destination.parent_path();
		if (!Parent.empty() && !std::filesystem::is_directory(Parent, ErrorCode))
		{
			ErrorCode.clear();
			(void)std::filesystem::create_directories(Parent, ErrorCode);
		}

		std::ofstream File(Destination, std::ios::binary | std::ios::trunc);
		if (!File.is_open())
		{
			MAHO_LOG_ERROR("VFS", "BuildPakFile('{}') could not be created", DestinationPhysicalPath);
			return false;
		}
		File.write(reinterpret_cast<const char*>(Image.data()), static_cast<std::streamsize>(Image.size()));
		if (File.fail())
		{
			return false;
		}
		MAHO_LOG_INFO("VFS", "'.mpak' written: '{}' ({} entries, {} bytes)", DestinationPhysicalPath,
			Entries.size(), Image.size());
		return true;
	}

	[[nodiscard]] bool BuildPakBytes(std::span<const Maho::FVFSPakEntryInput> Entries,
		std::vector<std::byte>& OutPakBytes) const override
	{
		if (!Maho::VFSDetail::BuildPakImage(Entries, OutPakBytes))
		{
			OutPakBytes.clear();
			MAHO_LOG_ERROR("VFS", "BuildPakBytes rejected the entry set (empty, duplicate or unsafe path)");
			return false;
		}
		return true;
	}

private:
	/// @brief Copies the mount table (each entry pins its backend), leaving the lock immediately.
	[[nodiscard]] std::vector<FMountRecord> SnapshotMounts() const
	{
		std::shared_lock Lock(Mutex);
		return Mounts;
	}

	/// @brief Appends one mount and re-sorts (high priority first, later mount first at equal priority).
	[[nodiscard]] Maho::FVFSMountHandle AddMount(std::string_view MountPoint,
		std::shared_ptr<Maho::IVFSBackend> Backend, std::int32_t Priority)
	{
		std::string NormalizedPoint;
		if (Backend == nullptr || !Maho::VFSDetail::TryNormalizeMountPoint(MountPoint, NormalizedPoint))
		{
			MAHO_LOG_ERROR("VFS", "mount rejected: '{}' is not a canonical mount point", MountPoint);
			return {};
		}

		std::unique_lock Lock(Mutex);
		FMountRecord     Record;
		Record.Id         = NextMountId++;
		Record.MountPoint = std::move(NormalizedPoint);
		Record.Backend    = std::move(Backend);
		Record.Priority   = Priority;
		Record.Sequence   = NextMountSequence++;
		const std::uint64_t Id = Record.Id;
		Mounts.push_back(std::move(Record));

		std::stable_sort(Mounts.begin(), Mounts.end(),
			[](const FMountRecord& Left, const FMountRecord& Right)
			{
				if (Left.Priority != Right.Priority)
				{
					return Left.Priority > Right.Priority;
				}
				return Left.Sequence > Right.Sequence;
			});
		return Maho::FVFSMountHandle{ Id };
	}

	/// @brief The mount-relative form of `VirtualPath` under `Mount`, or `""` when it does not apply.
	[[nodiscard]] static std::string RelativeToMount(const FMountRecord& Mount,
		std::string_view VirtualPath)
	{
		const std::string& Point = Mount.MountPoint;
		if (Point == "/")
		{
			return std::string(VirtualPath.substr(1));
		}
		if (VirtualPath.size() <= Point.size() || VirtualPath.compare(0, Point.size(), Point) != 0
			|| VirtualPath[Point.size()] != '/')
		{
			return {};
		}
		return std::string(VirtualPath.substr(Point.size() + 1));
	}

	mutable std::shared_mutex   Mutex;
	std::vector<FMountRecord>   Mounts; ///< kept sorted: [0] is the highest-priority provider
	std::uint64_t               NextMountId       = 1;
	std::uint64_t               NextMountSequence = 1;
};

const char* const KVFSDependencies[] = { nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FVFSModule, "VFS", KVFSDependencies)
