/// @file
/// @brief Anonymous `Asset.dll`: the generic, pure-CPU asynchronous asset service (M3.5) and, since
///        M4 Step 4.4, the CENTRAL RESOURCE MANAGER of the engine (the Hub of Hub-and-Spoke).
///
/// Layering (the reason this file has no `RHI` / `Render` include at all):
///   - **This plugin is the BOTTOM of the asset chain.** It reads bytes, runs a caller-supplied codec
///     (`FAssetDecodeFn`, i.e. `TAssetCodec<T>::Decode`), owns the decoded object and answers catalog
///     queries. Its downstream consumers are project-side plugins: they ask for a payload, upload a GPU
///     mirror and call `ReleasePayload` to drop the CPU bulk. Because the dependency is one-way, `Asset.dll` can
///     be installed -- and fully exercised -- in a window-less, Vulkan-less CLI process
///     (`MahoSandbox`'s `TestGenericAssetPluginStandalone` and `TestAssetManagerHub` prove exactly that).
///   - **No cross-plugin `.lib`.** `dumpbin /DEPENDENTS Asset.dll` shows `MahoCore.dll`,
///     `KERNEL32.dll` and the CRT -- never `ole32.dll` / `windowscodecs`, never `stb_image` (formats live
///     in the project-side `StandardAssets` plugin), never `RHI.dll` / `Render.dll` / `vulkan-1.dll` / `Paths.dll` /
///     `Log.dll` / `Name.dll`. `Paths` / `Name` / `Log` are reached through `GetService<T>()` at call
///     time and are OPTIONAL: without `IPaths` a plain relative / absolute path still works.
///   - **IO never stalls a frame.** Reading and decoding run on this plugin's own
///     `FThreadedServer("AssetIO")` thread and publish through `TMailbox`; `PumpCompleted` is the
///     frame-safe point that turns a finished import / export into a catalog state. The layer is
///     self-closing: `Shutdown` drains (`WaitForAll`) before it joins the thread.
///   - **Payloads are `std::shared_ptr<const void>`.** The type erasure happens in the CALLER's module
///     (its codec lambda / `std::make_shared<TAsset>`), so the deleting destructor stays there; see the
///     unload-order `@warning` in `Asset/IAsset.h`.
///   - **The `.masset` registry is a header index.** `ScanContentRoot` reads only the container header
///     of every `*.masset` (magic + guid + type name + dependency edges), so a content root of a
///     thousand assets is indexed with a thousand small reads and zero decodes.
///   - **The Hub mechanisms (Step 4.4)** all live in this file and are all lock-disciplined:
///     1. `RegisteredTypes` (under `TypeMutex`) maps a container type NAME to `{TypeId, codec}`. The codec
///        is hosted in a `shared_ptr` so the SAME registration can be re-posted to the IO thread (both by
///        `RequestLoadAsync` and by `ReloadAssetAsync`); dropping the registration is what makes a
///        registering module safe to unload.
///     2. `RequestLoadAsync` walks the registry's dependency edges BREADTH-FIRST with a `visited` set, so
///        a cyclic `.masset` graph terminates instead of hanging the frame thread, then imports and pins
///        the closure and remembers the pin set per request (`Requests`).
///     3. `RefCount` per slot; `ReleaseRef` destroys the slot at zero and publishes `Unloading` first.
///     4. `ReloadAssetAsync` re-posts the slot's own file and swaps the payload IN PLACE (the handle and
///        the pins never move) under the `bIsReload` completion flag.
///     5. `EventRing` is a fixed-capacity sequence-numbered ring under `EventMutex`. Readers advance only
///        the cursor they are handed, which is what makes "many consumers, one event stream" work with no
///        `Delegate` and no stealing. Lock order is always `Mutex` -> `EventMutex`.
///   - **The `IoStore` path (W1A.4) is layered ON TOP of that machinery, never beside it.**
///     1. `MountPackContainer` reads a `.mpack` once, validates its header / guid-sorted TOC / block table
///        (`<Asset/AssetPackContainer.h>`) and keeps the image in a `shared_ptr<const std::vector<std::byte>>`
///        that is built once and never touched again. Each contained identity is published into the SAME
///        content-root registry with an `mpack://<container>/<guid>` source path, so `RequestLoadAsync`,
///        `ImportByGuidAsync<T>`, hot reload and the dependency closure all work for packed content with
///        no new code path in any of them.
///     2. The single `AssetIO` thread is now the IO SUBMITTER: it resolves a source (a container lookup is
///        an O(log N) binary search under `MountMutex`, a loose file is a normal read) and hands a
///        `FDecodeJob` to `FAssetDecodePool`, N decode/decompress workers that run the codec (and the
///        block decompression) off the IO thread. `N` is CONFIGURATION (`Asset.DecodeWorkers` CVar, or
///        `[Asset] DecodeWorkers` in the INI, resolved in `ResolveDecodeWorkerCount`); the engine itself
///        only derives the default (half of `hardware_concurrency()`) and enforces the optional ceiling.
///     3. **Determinism survives the pool.** Every job carries a monotonic `Sequence` taken at REQUEST
///        time, so `PumpCompleted` publishes the drained completions in request order (a stable sort),
///        never in "whichever worker won" order. Two runs of the same script therefore observe the exact
///        same lifecycle event sequence, which is what the `memcmp` determinism gate asserts.
///     4. A block that fails its stored FNV-1a 64 or its decoded CRC-32 is a `Failed` completion, never a
///        payload: a corrupt `.mpack` degrades to "this asset did not load", it cannot hand out garbage.

#include <Asset/IAsset.h>

#include <Asset/AssetPackContainer.h>
#include <Config/IConfig.h>
#include <Core/Module/Module.h>
#include <Core/Task/EventChannel.h>
#include <Core/Task/ThreadedServer.h>
#include <Log/ILog.h>
#include <Paths/IPaths.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{

/// @brief How many lifecycle events the ring retains (a consumer lagging further resumes at the oldest).
inline constexpr std::size_t KLifecycleRingCapacity = 1024;

/// @brief The scheme that names an asset living INSIDE a mounted `.mpack` container.
///
/// A packed asset cannot be named by a filesystem path (it has none -- that is the point of a pack), so
/// its "physical path" is this synthetic one: `mpack://<container path>/<guid hex>`. It is deliberately
/// NOT a real filesystem path, which is what makes `HasScheme` / `IsVirtualPath` classify it honestly and
/// keeps every pre-existing path-based branch from ever touching the disk with it.
inline constexpr std::string_view KPackPathScheme = "mpack://";

/// @brief The decode worker count is CONFIGURATION, not a per-shell environment variable.
///
/// There used to be a `MAHO_ASSET_DECODE_WORKERS` variable here. An environment variable is invisible
/// to the shipped configuration: two processes in one session could decode with different thread counts
/// and nothing recorded which, and a headless tool could never be reproduced from the project. So the
/// count is read from the two configuration services the engine already owns (`IConfig`'s INI and
/// `ICVarRegistry`'s console variables), and the engine itself contributes only a DEFAULT DERIVATION
/// plus an optional upper bound (see `ResolveDecodeWorkerCount`).

/// @brief The INI key (`[Asset] DecodeWorkers`) a project pins the decode worker count with.
inline constexpr std::string_view KDecodeWorkerConfigSection = "Asset";
inline constexpr std::string_view KDecodeWorkerConfigKey     = "DecodeWorkers";

/// @brief The console variable that overrides the INI key (a runtime / command-line override).
inline constexpr std::string_view KDecodeWorkerCVar = "Asset.DecodeWorkers";

/// @brief The OPTIONAL upper bound of the configured worker count (a "save the machine" ceiling).
///
/// Only the ceiling is the engine's: a VALUE is configuration, and a value below `1` is no value at all
/// (a pool needs one thread). `32` is the ceiling because a decode pool is CPU work that competes with
/// the game's own workers -- a 64-core build machine asking for 64 decoders starves the frame, and the
/// pool's benefit saturates long before that (the IO thread is one submitter).
inline constexpr std::uint32_t KMaxConfiguredWorkers = 32;

/// @brief `true` when `Path` names an asset inside a mounted `.mpack` (see `KPackPathScheme`).
[[nodiscard]] bool IsPackPath(std::string_view Path) noexcept
{
	return Path.size() > KPackPathScheme.size()
		&& Path.compare(0, KPackPathScheme.size(), KPackPathScheme) == 0;
}

/// @brief Builds the canonical source path of `Guid` inside the container at `ContainerPath`.
[[nodiscard]] std::string MakePackAssetPath(std::string_view ContainerPath, const Maho::FAssetGuid& Guid)
{
	std::string Path(KPackPathScheme);
	Path.append(ContainerPath);
	Path.push_back('/');
	Path.append(Maho::GuidToString(Guid));
	return Path;
}

/// @brief Splits a pack asset path back into its container path and its guid.
/// @return `false` when the path is not a pack path or its guid half is not 32 hex digits.
[[nodiscard]] bool ParsePackAssetPath(std::string_view Path, std::string& OutContainerPath,
	Maho::FAssetGuid& OutGuid)
{
	if (!IsPackPath(Path))
	{
		return false;
	}
	const std::string_view Body  = Path.substr(KPackPathScheme.size());
	const std::size_t      Split = Body.rfind('/');
	if (Split == std::string_view::npos || Split == 0 || Split + 1 >= Body.size())
	{
		return false;
	}
	OutContainerPath.assign(Body.substr(0, Split));
	return Maho::ParseGuid(Body.substr(Split + 1), OutGuid);
}

/// @brief The decode worker count this process should run.
///
/// Resolution order (the ONLY three sources, no environment variable):
///   1. the console variable `Asset.DecodeWorkers` (`ICVarRegistry`, which `Config/DefaultEngine.ini`
///      seeds through `[ConsoleVariables]`), when it holds a usable value;
///   2. the INI key `[Asset] DecodeWorkers` (`IConfig`), when the project authored one;
///   3. the DEFAULT DERIVATION: half of `std::thread::hardware_concurrency()`.
///
/// Why half: the decode pool exists to hide block decompression behind the ONE `AssetIO` submitter, so
/// it never needs more threads than there are cores left after the submitter, the frame thread and the
/// host's own workers took theirs. The old default clamped that derivation to `[2, 4]`, which is a
/// per-machine guess dressed up as a rule (a 4-core laptop and a 64-core workstation got the same
/// answer); the derivation is now reported as-is and the only ceiling left is
/// `KMaxConfiguredWorkers`, applied to CONFIGURED values and to the derivation alike.
///
/// A value below `1` is REJECTED (not clamped): `IConfig`/`ICVar` answers `0` for "not authored", and a
/// pool needs at least one thread -- so an unusable value falls through to the next source instead of
/// silently becoming "one thread on a 64-core machine".
[[nodiscard]] std::uint32_t ResolveDecodeWorkerCount() noexcept
{
	const auto Sanitize = [](long Value) -> std::uint32_t
	{
		if (Value < 1)
		{
			return 0u; // "not authored" / unusable: let the caller try the next source
		}
		return (Value > static_cast<long>(KMaxConfiguredWorkers))
			? KMaxConfiguredWorkers
			: static_cast<std::uint32_t>(Value);
	};

	if (Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry())
	{
		if (Maho::IConsoleVariable* Var = CVars->Find(KDecodeWorkerCVar))
		{
			if (const std::uint32_t Configured = Sanitize(static_cast<long>(Var->GetInt()));
				Configured > 0u)
			{
				return Configured;
			}
		}
	}

	if (Maho::IConfig* Config = Maho::GetConfig())
	{
		if (Config->HasKey(KDecodeWorkerConfigSection, KDecodeWorkerConfigKey))
		{
			if (const std::uint32_t Configured = Sanitize(static_cast<long>(Config->GetInt(
					KDecodeWorkerConfigSection, KDecodeWorkerConfigKey, 0)));
				Configured > 0u)
			{
				return Configured;
			}
		}
	}

	// Default derivation: half of this machine's cores, and never more than the ceiling above. A
	// machine that reports `0` cores (a container without `sched_getaffinity`) gets the pool's own
	// minimum of ONE thread, which is also what `FAssetDecodePool::Initialize` does with `0`.
	const unsigned Hardware = std::thread::hardware_concurrency();
	const unsigned Half     = (Hardware > 1u) ? (Hardware / 2u) : 1u;
	return (Half > KMaxConfiguredWorkers) ? KMaxConfiguredWorkers : Half;
}

/// @brief One mounted `.mpack`: the immutable image plus its validated reader.
struct FMountedContainer
{
	std::string                                   Path;   ///< canonical path it was mounted with
	std::shared_ptr<const std::vector<std::byte>> Image;  ///< the resident image (never moved after `Open`)
	Maho::FAssetPackReader                        Reader; ///< views `*Image`: never move THIS struct
	std::uint64_t                                 Id = 0;  ///< stable mount order (first mount wins a guid)
	std::vector<Maho::FAssetGuid>                 Guids;  ///< every identity this container publishes
};

/// @brief The value the decode pool runs for one submission.
struct FDecodeJob
{
	std::uint64_t Sequence  = 0;            ///< the request-order stamp `PumpCompleted` sorts on
	Maho::FAssetHandle Handle{};            ///< the slot this job fills
	bool          bIsReload = false;        ///< swap the payload in place instead of first-load publication

	/// @brief The codec closure (shared with the slot, so a hot reload can re-post it).
	std::shared_ptr<Maho::IAssetService::FAssetDecodeFn> Decode;

	/// @brief The container this job reads from (`nullptr` for a loose file / VFS source).
	///
	/// Holding the container by `shared_ptr` is what makes `UnmountPackContainer` safe while a decode is
	/// in flight: the worker keeps the image alive for exactly as long as it reads it.
	std::shared_ptr<const FMountedContainer> Container;
	std::uint32_t                           EntryIndex = 0; ///< the TOC position inside `Container`

	std::vector<std::byte> Bytes;           ///< the loose-file bytes (empty for a container job)
	std::string            SourceName;      ///< the canonical source path, for diagnostics only
};

/// @brief One row of the O(log N) guid -> (container, entry) index.
struct FMountIndexEntry
{
	Maho::FAssetGuid                         Guid{};
	std::uint32_t                            EntryIndex = 0;
	std::shared_ptr<const FMountedContainer> Container;
};

/// @brief The decode worker pool: `N` threads, one FIFO queue, a quiescence barrier for `WaitForAll`.
///
/// Why not `FWorkerPool`: this pool needs an exact "everything submitted so far has finished" barrier
/// (`Flush`) that `WaitForAll` and `Shutdown` depend on, and its work items are heavyweight (an asset's
/// bytes), not 16-byte POD. Everything here is deterministic w.r.t. the SUBMITTER: the pool never orders
/// results, it merely runs them; ordering is restored by the `Sequence` stamp in `PumpCompleted`.
class FAssetDecodePool
{
public:
	bool Initialize(std::uint32_t InWorkerCount)
	{
		{
			std::lock_guard Lock(Mutex);
			if (!Threads.empty())
			{
				return true; // idempotent
			}
			bStopping   = false;
			Outstanding = 0;
			ActiveCount = 0;
			PeakCount.store(0, std::memory_order_relaxed);
		}

		std::lock_guard Lock(Mutex);
		const std::uint32_t Wanted = (InWorkerCount == 0) ? 1u : InWorkerCount;
		Threads.reserve(Wanted);
		for (std::uint32_t Index = 0; Index < Wanted; ++Index)
		{
			try
			{
				Threads.emplace_back([this]() { WorkerLoop(); });
			}
			catch (const std::system_error&)
			{
				// A machine that refuses a thread still loads assets: the remaining workers (or the
				// inline fallback in `Submit`) keep the pipeline correct, only slower.
				break;
			}
		}
		return true;
	}

	void Shutdown()
	{
		{
			std::lock_guard Lock(Mutex);
			if (Threads.empty())
			{
				return;
			}
			bStopping = true;
		}
		WorkCv.notify_all();

		for (std::thread& Thread : Threads)
		{
			if (Thread.joinable())
			{
				Thread.join();
			}
		}

		std::lock_guard Lock(Mutex);
		Threads.clear();
		Queue.clear();
		Outstanding = 0;
		ActiveCount = 0;
		bStopping   = false;
	}

	/// @brief Enqueues one job. Runs it INLINE when no worker exists (a refused thread, or shutdown).
	void Submit(Maho::FTaskCallable Task)
	{
		bool bQueued = false;
		{
			std::lock_guard Lock(Mutex);
			if (!Threads.empty() && !bStopping)
			{
				++Outstanding;
				Queue.push_back(std::move(Task));
				bQueued = true;
			}
		}

		if (!bQueued)
		{
			// No worker to hand it to: run it HERE so the pipeline still produces a completion.
			if (Task)
			{
				Task();
			}
			return;
		}
		WorkCv.notify_one();
	}

	/// @brief Blocks until every job submitted so far has finished (the `WaitForAll` barrier).
	void Flush()
	{
		std::unique_lock Lock(Mutex);
		IdleCv.wait(Lock, [this]() { return Outstanding == 0; });
	}

	[[nodiscard]] std::uint32_t GetWorkerCount() const noexcept
	{
		std::lock_guard Lock(Mutex);
		return static_cast<std::uint32_t>(Threads.size());
	}

	[[nodiscard]] std::uint32_t GetPeakConcurrency() const noexcept
	{
		return PeakCount.load(std::memory_order_relaxed);
	}

private:
	void WorkerLoop()
	{
		for (;;)
		{
			Maho::FTaskCallable Task;
			{
				std::unique_lock Lock(Mutex);
				WorkCv.wait(Lock, [this]() { return bStopping || !Queue.empty(); });
				if (Queue.empty())
				{
					if (bStopping)
					{
						return;
					}
					continue;
				}
				Task = std::move(Queue.front());
				Queue.pop_front();

				const std::uint32_t Now  = ++ActiveCount;
				std::uint32_t       Peak = PeakCount.load(std::memory_order_relaxed);
				while (Now > Peak
					&& !PeakCount.compare_exchange_weak(Peak, Now, std::memory_order_relaxed))
				{
				}
			}

			Task();

			{
				std::lock_guard Lock(Mutex);
				if (ActiveCount > 0)
				{
					--ActiveCount;
				}
				if (Outstanding > 0)
				{
					--Outstanding;
				}
				if (Outstanding == 0)
				{
					IdleCv.notify_all();
				}
			}
		}
	}

	mutable std::mutex              Mutex;
	std::condition_variable         WorkCv;
	std::condition_variable         IdleCv;
	std::deque<Maho::FTaskCallable> Queue;
	std::vector<std::thread>        Threads;
	std::atomic<std::uint32_t>      PeakCount{ 0 };
	std::size_t                     Outstanding = 0;
	std::uint32_t                   ActiveCount = 0;
	bool                            bStopping   = false;
};

/// @brief The value the `AssetIO` thread (and now a decode worker) hands back for one import.
struct FCompletedImport
{
	Maho::FAssetHandle          Handle{};
	std::shared_ptr<const void> Payload; ///< `nullptr` == the file could not be read, or the codec failed
	std::uint64_t               SourceBytes = 0;

	/// @brief `true` when this completion belongs to a `ReloadAssetAsync` (swap in place, emit `Reloaded`).
	bool bIsReload = false;

	/// @brief The request-order stamp: `PumpCompleted` publishes by THIS, never by worker arrival order.
	std::uint64_t Sequence = 0;
};

/// @brief The value the `AssetIO` thread hands back for one export.
struct FCompletedExport
{
	std::uint64_t Id         = 0;
	bool          bSucceeded = false;
	std::uint64_t Sequence   = 0;
};

/// @brief One asset slot (the handle's `Index` selects it, its `Generation` proves freshness).
struct FAssetSlot
{
	std::string                 Key;      ///< canonical `(path, TypeId)` key, the idempotency identity
	std::string                 Path;     ///< human-readable path shown by `ListAssets`
	const void*                 TypeId   = nullptr;
	std::string                 TypeName;
	Maho::EAssetLoadState       State    = Maho::EAssetLoadState::Invalid;
	std::shared_ptr<const void> Payload;
	std::uint64_t               SourceBytes = 0;
	std::uint32_t               Generation  = 0;

	/// @brief The codec this slot was decoded with, kept for `ReloadAssetAsync`.
	///
	/// It is a `shared_ptr` (not the move-only `FAssetDecodeFn`) so a slot stays copyable -- every query
	/// in this file resolves a slot by value -- and so the very same closure can be re-posted to the
	/// `AssetIO` thread without being moved away from the slot.
	std::shared_ptr<Maho::IAssetService::FAssetDecodeFn> DecodeFn;

	Maho::FAssetGuid Guid{};          ///< the stable `.masset` identity, `{}` when the slot has none
	std::uint32_t    RefCount = 0;    ///< streaming pins (`FAssetRequestHandle`) currently holding it
};

/// @brief One registered runtime codec: the type identity plus a re-postable decoder.
struct FRegisteredAssetType
{
	const void*                                 TypeId = nullptr;
	std::shared_ptr<Maho::IAssetService::FAssetDecodeFn> Decode;
};

/// @brief One streaming dependency-closure request.
struct FAssetRequest
{
	std::vector<Maho::FAssetHandle> Handles;      ///< the pins this request owns (closure order)
	std::uint32_t                   PendingFailed = 0; ///< guids that were already unloadable when requested
};

/// @brief `true` when the string starts a URI-style scheme (`procedural://`, `memory://`, ...).
///
/// A scheme-named asset is NOT a filesystem path: it must never be handed to `IPaths::Resolve`.
[[nodiscard]] bool HasScheme(std::string_view Text) noexcept
{
	return Text.find("://") != std::string_view::npos;
}

/// @brief `true` when `Path` addresses the virtual file system instead of the OS.
///
/// A `'/'`-rooted path is the VFS's namespace (`/Bundle/Assets/Group.masset`); a scheme-named asset
/// (`procedural://Checker`) is NOT one, so it is excluded here and keeps its identity semantics.
[[nodiscard]] bool IsVirtualPath(std::string_view Path) noexcept
{
	return !Path.empty() && Path.front() == '/' && Path.find("://") == std::string_view::npos;
}

/// @brief `true` when `Text` ends with `Suffix` (the content-root registry's `.masset` filter).
[[nodiscard]] bool EndsWith(std::string_view Text, std::string_view Suffix) noexcept
{
	return Text.size() >= Suffix.size()
		&& Text.compare(Text.size() - Suffix.size(), Suffix.size(), Suffix) == 0;
}

/// @brief Reads one asset source: a VFS virtual path when `bViaVfs`, otherwise a physical file.
///
/// The VFS is an OPTIONAL capability resolved at call time. When it is absent the `'/'`-rooted path
/// falls through to the legacy physical resolution instead of failing, which is what keeps every
/// pre-VFS caller (and every Asset-only test) 100% compatible.
[[nodiscard]] bool ReadSourceBytes(const std::string& Source, bool bViaVfs,
	Maho::IVirtualFileSystem* Vfs, std::vector<std::byte>& OutBytes);

/// @brief Builds a filesystem path from a UTF-8 view (the engine's ONE path encoding on the wire).
///
/// `std::filesystem::path(std::string)` interprets its argument in the ANSI code page on Windows, so a
/// CJK path would be mangled; `IPaths` and this plugin speak UTF-8, so the conversion goes through the
/// `char8_t` range constructor instead.
[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view Utf8)
{
	if (Utf8.empty())
	{
		return {};
	}
	const auto* Begin = reinterpret_cast<const char8_t*>(Utf8.data());
	return std::filesystem::path(Begin, Begin + Utf8.size());
}

/// @brief The inverse of `PathFromUtf8`: the path as UTF-8 bytes (never the ANSI code page).
[[nodiscard]] std::string ToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief Normalizes a path so an import is idempotent per ASSET, not per spelling.
[[nodiscard]] std::string CanonicalKey(const std::filesystem::path& Path, bool bIsSchemeName)
{
	std::string Key;
	if (bIsSchemeName)
	{
		Key = ToUtf8(Path);
	}
	else
	{
		std::error_code             ErrorCode;
		const std::filesystem::path Absolute = std::filesystem::absolute(Path, ErrorCode);
		const std::filesystem::path Normalized =
			ErrorCode ? Path.lexically_normal() : Absolute.lexically_normal();
		Key = ToUtf8(Normalized);
	}
	for (char& Character : Key)
	{
		if (Character == '\\')
		{
			Character = '/';
		}
	}
	return Key;
}

/// @brief The type half of a slot key: the interned token's address, formatted (stable per process).
[[nodiscard]] std::string TypeKeyPart(const void* TypeId)
{
	return std::to_string(reinterpret_cast<std::uintptr_t>(TypeId));
}

/// @brief The full idempotency key of one `(path, TypeId)` pair.
[[nodiscard]] std::string MakeSlotKey(const std::string& CanonicalPath, const void* TypeId)
{
	std::string Key = CanonicalPath;
	Key += '\x1f'; // unit separator: cannot appear in a real path
	Key += TypeKeyPart(TypeId);
	return Key;
}

/// @brief Reads a whole file into memory (`false` when it cannot be opened).
[[nodiscard]] bool ReadFileBytes(const std::filesystem::path& PhysicalPath,
	std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();

	// `std::ifstream` opens the native wide form on Windows, so a CJK directory path just works.
	std::ifstream File(PhysicalPath, std::ios::binary | std::ios::ate);
	if (!File.is_open())
	{
		return false;
	}

	const std::streamoff Size = File.tellg();
	if (Size <= 0)
	{
		return false;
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

/// @brief Reads at most `MaxBytes` from the head of a file (`false` when it cannot be opened).
///
/// This is the registry's read pattern: a `.masset` header lives in the first few hundred bytes, so
/// indexing a content root never has to pull a 4 MB texture payload off the disk.
[[nodiscard]] bool ReadFilePrefix(const std::filesystem::path& PhysicalPath, std::size_t MaxBytes,
	std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();

	std::ifstream File(PhysicalPath, std::ios::binary | std::ios::ate);
	if (!File.is_open())
	{
		return false;
	}

	const std::streamoff Size = File.tellg();
	if (Size <= 0)
	{
		return false;
	}

	const std::size_t Wanted =
		(static_cast<std::uint64_t>(Size) < MaxBytes) ? static_cast<std::size_t>(Size) : MaxBytes;
	OutBytes.resize(Wanted);

	File.seekg(0, std::ios::beg);
	File.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Wanted));
	if (File.fail())
	{
		OutBytes.clear();
		return false;
	}
	return true;
}

/// @brief Reads one asset source: a VFS virtual path when `bViaVfs`, otherwise a physical file.
///
/// The VFS is an OPTIONAL capability resolved at call time. When it is absent a `'/'`-rooted path
/// falls through to the legacy physical resolution instead of failing, which keeps every pre-VFS
/// caller (and every Asset-only test) 100% compatible.
[[nodiscard]] bool ReadSourceBytes(const std::string& Source, bool bViaVfs,
	Maho::IVirtualFileSystem* Vfs, std::vector<std::byte>& OutBytes)
{
	if (bViaVfs)
	{
		return Vfs != nullptr && Vfs->ReadFile(Source, OutBytes);
	}
	return ReadFileBytes(PathFromUtf8(Source), OutBytes);
}

} // namespace

namespace Maho
{

/// @brief The anonymous `Asset` module: `IModule` (install/uninstall) + `IAssetService` (the service).
class FAssetModule final : public IModule, public IAssetService
{
public:
	FAssetModule()           = default;
	~FAssetModule() override = default;

	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& ModuleContext) override;
	void Shutdown(FModuleContext& ModuleContext) override;

	// ── IAssetService: lifetime ────────────────────────────────────────────────────────────

	bool Initialize() override;
	void Shutdown() override;

	// ── IAssetService: requests ────────────────────────────────────────────────────────────

	FAssetHandle ImportRawAsync(std::string_view VirtualOrPhysicalPath, const FAssetTypeDesc& TypeDesc,
		FAssetDecodeFn DecodeFn) override;
	FAssetExportHandle ExportBytesAsync(std::string_view DestinationPath,
		std::vector<std::byte> EncodedBytes) override;
	FAssetHandle RegisterAssetRaw(std::string_view VirtualName, const FAssetTypeDesc& TypeDesc,
		std::shared_ptr<const void> Payload) override;

	// ── IAssetService: runtime type-codec registry ────────────────────────────────────────

	bool        RegisterAssetTypeRaw(std::string_view TypeName, const FAssetTypeDesc& TypeDesc,
		       FAssetDecodeFn DecodeFn) override;
	bool        UnregisterAssetType(std::string_view TypeName) override;
	std::size_t GetRegisteredAssetTypeCount() const noexcept override;

	// ── IAssetService: reference counting ─────────────────────────────────────────────────

	std::uint32_t AddRef(FAssetHandle Handle) override;
	std::uint32_t ReleaseRef(FAssetHandle Handle) override;
	std::uint32_t GetRefCount(FAssetHandle Handle) const noexcept override;

	// ── IAssetService: streaming dependency-closure requests ──────────────────────────────

	FAssetRequestHandle      RequestLoadAsync(std::span<const FAssetGuid> RootGuids) override;
	FAssetRequestProgress    GetRequestProgress(FAssetRequestHandle Request) const noexcept override;
	bool                     GetRequestHandles(FAssetRequestHandle Request,
		std::vector<FAssetHandle>& OutHandles) const override;
	FAssetHandle             ResolveGuidHandle(FAssetGuid Guid) const noexcept override;
	bool                     ReleaseLoadRequest(FAssetRequestHandle Request) override;
	std::size_t              GetActiveRequestCount() const noexcept override;

	// ── IAssetService: hot reload / lifecycle events ──────────────────────────────────────

	bool ReloadAssetAsync(FAssetHandle Handle) override;
	void ReadLifecycleEvents(std::uint64_t& InOutCursor,
		std::vector<FAssetLifecycleEvent>& OutEvents) const override;

	// ── IAssetService: frame-safe point ────────────────────────────────────────────────────

	void PumpCompleted(std::vector<FAssetHandle>* OutNewlyReady) override;
	void WaitForAll() override;

	// ── IAssetService: payload lifetime / queries ──────────────────────────────────────────

	bool                              ReleasePayload(FAssetHandle Handle) override;
	bool                              ReleaseAsset(FAssetHandle Handle) override;
	EAssetLoadState                   GetState(FAssetHandle Handle) const noexcept override;
	EAssetExportState                 GetExportState(FAssetExportHandle Handle) const noexcept override;
	const void*                       GetTypeId(FAssetHandle Handle) const noexcept override;
	std::shared_ptr<const void>       GetPayloadRaw(FAssetHandle Handle,
		const void* ExpectedTypeId) const noexcept override;
	FAssetHandle                      FindByPath(std::string_view VirtualOrPhysicalPath,
		const void* TypeId) const override;
	std::vector<FAssetInfo>           ListAssets() const override;
	std::size_t                       GetAssetCount() const noexcept override;

	// ── IAssetService: content-root registry (`.masset` identity index) ────────────────────

	std::size_t ScanContentRoot(std::string_view VirtualOrPhysicalDir) override;
	bool        FindRegistryEntry(FAssetGuid Guid, FAssetRegistryEntry& OutEntry) const override;
	std::vector<FAssetRegistryEntry> ListRegistryEntries(
		std::string_view FilterTypeName = {}) const override;
	FAssetExportHandle ExportMassetRawAsync(std::string_view DestinationPath,
		const FMassetHeader& Header, std::vector<std::byte> PayloadBytes) override;

	// ── IAssetService: block-compressed pack containers (UE `IoStore` style) ──────────────

	bool MountPackContainer(std::string_view VirtualOrPhysicalPath) override;
	bool UnmountPackContainer(std::string_view VirtualOrPhysicalPath) override;
	FAssetRequestHandle RequestLoadBatchAsync(std::span<const FAssetGuid> Guids) override;
	[[nodiscard]] FAssetIoStats GetIoStats() const noexcept override;

private:
	/// @brief Resolves a virtual / physical / scheme-named path without ever throwing.
	[[nodiscard]] std::filesystem::path ResolvePath(std::string_view Requested) const;

	/// @brief Handle of the LIVE slot registered under `Key` (`{}` when there is none).
	[[nodiscard]] FAssetHandle FindByKey(const std::string& Key) const;

	/// @brief Creates a slot and returns its handle. Callers check `FindByKey` first.
	[[nodiscard]] FAssetHandle AllocateSlot(std::string Key, std::string DisplayPath,
		const FAssetTypeDesc& TypeDesc, EAssetLoadState State,
		std::shared_ptr<FAssetDecodeFn> DecodeFn = nullptr, FAssetGuid Guid = {});

	/// @brief Copies a slot out (handle validated). Returns false for a stale / invalid handle.
	[[nodiscard]] bool ResolveSlot(FAssetHandle Handle, FAssetSlot& Out) const;

	/// @brief Drops every payload and invalidates every slot (used by `Shutdown`).
	void ResetSlots();

	/// @brief Inserts / refreshes one registry entry (the write side of the content-root index).
	void UpsertRegistryEntry(const FMassetHeader& Header, const std::string& PhysicalPath,
		const std::string& VirtualPath);

	/// @brief `ScanContentRoot` for a `'/'`-rooted directory: enumerates the VFS and reads ONLY the
	///        `.masset` header of every hit through `ReadFileRange` (`false` on any failure).
	/// @note This is what makes a content root INSIDE a `.mpak` indexable with zero extraction: the
	///       archive seeks to `DataOffset` and the registry never pulls a payload off the disk.
	std::size_t ScanVirtualContentRoot(IVirtualFileSystem& Vfs, std::string_view Directory);

	/// @brief The guid indexed for a canonical physical path (`{}` when the path is not indexed).
	[[nodiscard]] FAssetGuid LookupGuidByCanonicalPath(const std::string& CanonicalPath) const;

	/// @brief Points `Slot.Guid` at `Guid` and refreshes the `Guid -> handle` index (no-op for `{}`).
	void BindSlotGuid(FAssetHandle Handle, FAssetGuid Guid);

	/// @brief Destroys a LIVE slot in place: drops the payload, bumps the generation, clears the guid index.
	void DestroySlotLocked(std::uint32_t Index);

	/// @brief Looks a registered codec up by name. Callers hold no lock (this takes the type mutex).
	/// @param OutTypeDesc Points `TypeName` at `TypeName` (the caller's view, valid for the call).
	[[nodiscard]] bool ResolveAssetType(std::string_view TypeName, FAssetTypeDesc& OutTypeDesc,
		std::shared_ptr<FAssetDecodeFn>& OutDecode) const;

	/// @brief Publishes one lifecycle event into the ring (its `Sequence` is assigned here).
	///
	/// @note Callers hold the slot `Mutex`. The lock order is ALWAYS `Mutex` -> `EventMutex`; the ring
	///       never takes the slot mutex, so a reader can never deadlock against an emitter.
	void EmitLifecycleEvent(FAssetHandle Handle, const FAssetSlot& Slot, EAssetLifecycleEventType Type);

	// ── The `IoStore` (`.mpack` + decode pool) internals ──────────────────────────────────

	/// @brief Canonicalizes a container path exactly like an asset path (VFS virtual, or physical).
	[[nodiscard]] bool CanonicalizeContainerPath(std::string_view VirtualOrPhysicalPath,
		std::string& OutCanonical, IVirtualFileSystem*& OutVfs) const;

	/// @brief Rebuilds the sorted `guid -> (container, entry)` index from `MountedContainers`.
	/// @note Callers hold `MountMutex`.
	void RebuildMountIndexLocked();

	/// @brief Publishes every identity of `Container` into the content-root registry.
	/// @note Callers hold `MountMutex`. The registry takes its own mutex inside.
	void UpsertPackRegistryEntriesLocked(const FMountedContainer& Container);

	/// @brief Repoints / withdraws the registry entries a container used to own (after an unmount).
	///
	/// An identity that ANOTHER mounted container still provides is repointed at that container; one that
	/// no container provides any more is erased -- but only when the registry still holds the pack path
	/// this container published, so a loose `.masset` that legitimately owns the same guid is never eaten.
	void RefreshPackRegistryEntries(const FMountedContainer& Removed);

	/// @brief Drops one registry entry IFF it is still the one `ExpectedPhysicalPath` published.
	void EraseRegistryEntryIfOwned(FAssetGuid Guid, const std::string& ExpectedPhysicalPath);

	/// @brief `O(log N)` lookup of a pack asset inside a SPECIFIC container.
	[[nodiscard]] bool ResolvePackEntry(const std::string& ContainerPath, const FAssetGuid& Guid,
		std::shared_ptr<const FMountedContainer>& OutContainer, std::uint32_t& OutEntryIndex) const;

	/// @brief `O(log N)` lookup of the FIRST mount that provides `Guid`.
	/// @note Callers hold `MountMutex`.
	[[nodiscard]] bool FindMountedEntryLocked(const FAssetGuid& Guid,
		std::shared_ptr<const FMountedContainer>& OutContainer, std::uint32_t& OutEntryIndex) const;

	/// @brief Hands one job to the decode pool (the pool runs it on a worker thread).
	void SubmitDecode(FDecodeJob Job);

	/// @brief Runs one job ON a worker: container block decompression + the caller's codec.
	void RunDecodeJob(FDecodeJob Job);

	/// @brief Imports + pins every guid of `Order` and opens the streaming request that owns the pins.
	///
	/// Shared by `RequestLoadAsync` (breadth-first dependency closure) and `RequestLoadBatchAsync`
	/// (an explicit working set): the pin bookkeeping, the codec resolution and the failure accounting
	/// are identical, only the way the guid list was produced differs.
	[[nodiscard]] FAssetRequestHandle OpenStreamingRequest(std::vector<FAssetGuid> Order);

	FThreadedServer            AssetIO{ "AssetIO" };
	TMailbox<FCompletedImport> CompletedImports;
	TMailbox<FCompletedExport> CompletedExports;

	/// @brief The NUM concurrent decode / decompress workers (the single-IO-thread upgrade, W1A.4).
	FAssetDecodePool DecodePool;

	/// @brief The monotonic request stamp every import / reload / export takes before it is queued.
	std::atomic<std::uint64_t> NextWorkSequence{ 1 };

	mutable std::mutex                            Mutex;
	std::vector<FAssetSlot>                       Slots;
	std::unordered_map<std::string, FAssetHandle> SlotByKey;
	std::unordered_map<std::uint64_t, EAssetExportState> Exports;
	std::uint64_t                                 NextExportId = 1;

	/// @brief `FAssetGuid -> FAssetHandle` for the assets currently resident in the slot table.
	std::unordered_map<FAssetGuid, FAssetHandle, FAssetGuidHasher> GuidToHandle;

	/// @brief Outstanding streaming requests by id.
	std::unordered_map<std::uint64_t, FAssetRequest> Requests;
	std::uint64_t                                    NextRequestId = 1;

	mutable std::mutex RegistryMutex;
	std::unordered_map<FAssetGuid, FAssetRegistryEntry, FAssetGuidHasher> Registry;

	/// @brief Reverse index `canonical physical path -> guid`, so a path import records its identity.
	std::unordered_map<std::string, FAssetGuid> GuidByCanonicalPath;

	/// @brief The runtime codec table: container `TypeName` -> (type identity, re-postable decoder).
	mutable std::mutex TypeMutex;
	std::unordered_map<std::string, FRegisteredAssetType> RegisteredTypes;

	/// @brief The fixed-capacity lifecycle event ring (see `ReadLifecycleEvents`).
	mutable std::mutex                     EventMutex;
	std::vector<FAssetLifecycleEvent>      EventRing{ KLifecycleRingCapacity };
	std::size_t                            EventHead  = 0; ///< next write slot
	std::size_t                            EventCount = 0; ///< how many slots currently hold an event
	std::uint64_t                          LastEventSequence = 0;

	// ── Mounted `.mpack` containers + their O(log N) index (guarded by `MountMutex`) ────────

	mutable std::mutex                                     MountMutex;
	std::vector<std::shared_ptr<const FMountedContainer>>  MountedContainers;
	std::vector<FMountIndexEntry>                          MountIndex; ///< ascending by guid, stable per mount order
	std::uint64_t                                          NextContainerId = 1;

	// ── `FAssetIoStats` counters (lock free: workers bump them, `GetIoStats` snapshots them) ──

	std::atomic<std::uint64_t> ContainerHitCount{ 0 };
	std::atomic<std::uint64_t> ContainerMissCount{ 0 };
	std::atomic<std::uint64_t> DecompressedChunkCount{ 0 };
	std::atomic<std::uint64_t> EncodedBytesRead{ 0 };
	std::atomic<std::uint64_t> RawBytesProduced{ 0 };
	std::atomic<std::uint64_t> BatchRequestCount{ 0 };
	std::atomic<std::uint64_t> BatchAssetCount{ 0 };

	std::atomic<bool> bInitialized{ false };
};

// ── Module lifecycle ─────────────────────────────────────────────────────────────────────

bool FAssetModule::Startup(FModuleContext& ModuleContext)
{
	if (!ModuleContext.Services.Register<IAssetService>(static_cast<IAssetService*>(this)))
	{
		MAHO_LOG_ERROR("Asset", "IAssetService registration failed");
		return false;
	}

	MAHO_LOG_INFO("Asset", "anonymous generic asset plugin ready (IAssetService registered; "
						   "Initialize() pending)");
	return true;
}

void FAssetModule::Shutdown(FModuleContext& ModuleContext)
{
	// Self-close FIRST: this layer's async work is invisible to the dependency graph, so Shutdown is
	// where it drains before any module it borrowed is unmapped.
	Shutdown();
	ModuleContext.Services.Unregister<IAssetService>(static_cast<IAssetService*>(this));
	MAHO_LOG_INFO("Asset", "anonymous generic asset plugin shut down");
}

// ── Service lifetime ────────────────────────────────────────────────────────────────────

bool FAssetModule::Initialize()
{
	if (bInitialized.load(std::memory_order_acquire))
	{
		return true;
	}

	if (!AssetIO.Initialize())
	{
		MAHO_LOG_ERROR("Asset", "FThreadedServer(\"AssetIO\") failed to start");
		return false;
	}

	// The IO thread is now a SUBMITTER; the codecs (and the `.mpack` block decompression) run on this
	// pool. `Initialize` is idempotent and falls back to inline execution if the OS refuses a thread,
	// so a constrained host still loads assets -- it simply loses the overlap.
	//
	// The CVar is REGISTERED here (default `0` = "not configured") before it is read, because
	// `Config.dll` only applies a `[ConsoleVariables]` INI override to an ALREADY-REGISTERED variable.
	// Registration is best-effort: a process without `Config.dll` simply resolves from the INI / the
	// hardware derivation instead.
	if (Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry())
	{
		(void)CVars->RegisterInt(KDecodeWorkerCVar, 0,
			"Decode worker threads (0 = derive from the machine's core count; ceiling 32)");
	}
	const std::uint32_t Workers = ResolveDecodeWorkerCount();
	(void)DecodePool.Initialize(Workers);

	bInitialized.store(true, std::memory_order_release);
	MAHO_LOG_INFO("Asset",
		"AssetIO submitter + {} decode worker(s) started (pure CPU: caller-supplied codecs, zero format dependency)",
		DecodePool.GetWorkerCount());
	return true;
}

void FAssetModule::Shutdown()
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return;
	}

	// Drain: every queued import / export must have published its result before the thread is joined,
	// otherwise those bytes would be dropped silently and the IO thread could outlive its captures.
	WaitForAll();

	if (AssetIO.IsRunning())
	{
		AssetIO.Shutdown();
	}

	// The pool is empty by now (`WaitForAll` flushed it): joining here is what guarantees no worker is
	// still touching `this` (its mailboxes, its counters) once the service is gone.
	DecodePool.Shutdown();

	std::size_t ReleasedPayloads = 0;
	{
		std::lock_guard Lock(Mutex);
		for (const FAssetSlot& Slot : Slots)
		{
			if (Slot.Payload != nullptr)
			{
				++ReleasedPayloads;
			}
		}
	}
	ResetSlots();
	{
		// The registry is an index, not a payload: it is cleared with the service so a reload cannot
		// answer with a path that belonged to a previous content root.
		std::lock_guard Lock(RegistryMutex);
		Registry.clear();
		GuidByCanonicalPath.clear();
	}
	{
		// Mounted containers describe THIS service instance too: the images are dropped with it, so a
		// restarted service can never answer a guid out of a container the host believed it unmounted.
		std::lock_guard Lock(MountMutex);
		MountedContainers.clear();
		MountIndex.clear();
	}
	{
		// The lifecycle ring describes THIS service instance: a restarted service must not replay the
		// previous run's unload events at a consumer that never saw the corresponding loads.
		std::lock_guard Lock(EventMutex);
		for (FAssetLifecycleEvent& Event : EventRing)
		{
			Event = FAssetLifecycleEvent{};
		}
		EventHead         = 0;
		EventCount        = 0;
		LastEventSequence = 0;
	}
	{
		// Every registered closure is code from the registering module. Dropping it HERE (rather than at
		// an unspecified later point) is what guarantees a module that forgot to unregister is still safe:
		// the service dies before the DLL that owns the lambda, so no destructor can run into an unmapped
		// image. A well-behaved module unregisters first; this is the belt to that suspender.
		std::lock_guard Lock(TypeMutex);
		RegisteredTypes.clear();
	}

	bInitialized.store(false, std::memory_order_release);
	MAHO_LOG_INFO("Asset", "asset service shut down (IO thread joined, {} payload(s) released)",
		ReleasedPayloads);
}

// ── Path resolution / slot bookkeeping ──────────────────────────────────────────────────

std::filesystem::path FAssetModule::ResolvePath(std::string_view Requested) const
{
	if (Requested.empty())
	{
		return {};
	}

	// A scheme-named asset (`procedural://Checker`) is an identity, not a filesystem path.
	if (HasScheme(Requested))
	{
		return PathFromUtf8(Requested);
	}

	// `IPaths` is OPTIONAL (an Asset-only CLI host has none): a plain relative / absolute path still
	// resolves, which is what makes this plugin testable without the Paths plugin installed.
	if (const IPaths* Paths = GetPaths())
	{
		return Paths->Resolve(Requested);
	}
	return PathFromUtf8(Requested);
}

FAssetHandle FAssetModule::FindByKey(const std::string& Key) const
{
	std::lock_guard Lock(Mutex);
	const auto      Existing = SlotByKey.find(Key);
	if (Existing == SlotByKey.end())
	{
		return {};
	}
	const FAssetHandle Handle = Existing->second;
	if (Handle.Index >= Slots.size() || Slots[Handle.Index].Generation != Handle.Generation)
	{
		return {};
	}
	return Handle;
}

FAssetHandle FAssetModule::AllocateSlot(std::string Key, std::string DisplayPath,
	const FAssetTypeDesc& TypeDesc, EAssetLoadState State, std::shared_ptr<FAssetDecodeFn> DecodeFn,
	FAssetGuid Guid)
{
	std::lock_guard Lock(Mutex);

	FAssetSlot Slot;
	Slot.Key        = Key;
	Slot.Path       = std::move(DisplayPath);
	Slot.TypeId     = TypeDesc.TypeId;
	Slot.TypeName   = std::string(TypeDesc.TypeName);
	Slot.State      = State;
	Slot.Generation = 1;
	Slot.DecodeFn   = std::move(DecodeFn);
	Slot.Guid       = Guid;

	const std::uint32_t Index = static_cast<std::uint32_t>(Slots.size());
	Slots.push_back(std::move(Slot));

	const FAssetHandle Handle{ Index, 1u };
	SlotByKey[Key] = Handle;
	if (Guid.IsValid())
	{
		GuidToHandle[Guid] = Handle;
	}
	return Handle;
}

void FAssetModule::BindSlotGuid(FAssetHandle Handle, FAssetGuid Guid)
{
	if (!Handle.IsValid() || !Guid.IsValid())
	{
		return;
	}

	std::lock_guard Lock(Mutex);
	if (Handle.Index >= Slots.size() || Slots[Handle.Index].Generation != Handle.Generation)
	{
		return;
	}
	Slots[Handle.Index].Guid = Guid;

	// The newest binding wins: an asset re-imported from a new physical path must be what
	// `ResolveGuidHandle` answers with, otherwise a downstream consumer would reuse a stale slot.
	GuidToHandle[Guid] = Handle;
}

void FAssetModule::DestroySlotLocked(std::uint32_t Index)
{
	if (Index >= Slots.size())
	{
		return;
	}

	FAssetSlot& Slot = Slots[Index];
	const auto  GuidEntry = GuidToHandle.find(Slot.Guid);
	if (GuidEntry != GuidToHandle.end() && GuidEntry->second.Index == Index
		&& GuidEntry->second.Generation == Slot.Generation)
	{
		GuidToHandle.erase(GuidEntry);
	}

	SlotByKey.erase(Slot.Key);
	Slot.Payload.reset();
	Slot.DecodeFn.reset();
	Slot.State   = EAssetLoadState::Invalid;
	Slot.RefCount = 0;
	Slot.Guid    = FAssetGuid{};
	Slot.Path.clear();
	Slot.TypeName.clear();
	Slot.TypeId = nullptr;
	++Slot.Generation;
	if (Slot.Generation == 0)
	{
		Slot.Generation = 1;
	}
}

bool FAssetModule::ResolveSlot(FAssetHandle Handle, FAssetSlot& Out) const
{
	if (!Handle.IsValid())
	{
		return false;
	}
	std::lock_guard Lock(Mutex);
	if (Handle.Index >= Slots.size())
	{
		return false;
	}
	const FAssetSlot& Slot = Slots[Handle.Index];
	if (Slot.Generation != Handle.Generation)
	{
		return false;
	}
	Out = Slot;
	return true;
}

void FAssetModule::ResetSlots()
{
	std::lock_guard Lock(Mutex);
	for (FAssetSlot& Slot : Slots)
	{
		Slot.Payload.reset();
		Slot.DecodeFn.reset();
		Slot.State    = EAssetLoadState::Invalid;
		Slot.RefCount = 0;
		Slot.Guid     = FAssetGuid{};
		Slot.Path.clear();
		Slot.TypeName.clear();
		Slot.TypeId = nullptr;
		++Slot.Generation;
		if (Slot.Generation == 0)
		{
			Slot.Generation = 1;
		}
	}
	Slots.clear();
	SlotByKey.clear();
	Exports.clear();

	// Every pin is dropped with the slot table: a request that survived it would hold handles that no
	// longer resolve, which is worse than reporting "no active request".
	GuidToHandle.clear();
	Requests.clear();
}

// ── Requests ────────────────────────────────────────────────────────────────────────────

FAssetHandle FAssetModule::ImportRawAsync(std::string_view VirtualOrPhysicalPath,
	const FAssetTypeDesc& TypeDesc, FAssetDecodeFn DecodeFn)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		MAHO_LOG_ERROR("Asset", "ImportRawAsync before Initialize()");
		return {};
	}
	if (!DecodeFn)
	{
		MAHO_LOG_ERROR("Asset", "ImportRawAsync rejected an empty decode closure");
		return {};
	}
	if (TypeDesc.TypeId == nullptr)
	{
		MAHO_LOG_ERROR("Asset", "ImportRawAsync rejected a null asset type");
		return {};
	}

	// A `'/'`-rooted path with a VFS installed is a VIRTUAL path: package content (`/Bundle/...`) is
	// read through the mount table and never extracts anything to the disk. Without a VFS the very same
	// string keeps the legacy physical resolution, so no pre-VFS caller changes behaviour.
	IVirtualFileSystem* const Vfs        = IsVirtualPath(VirtualOrPhysicalPath) ? GetVFS() : nullptr;
	const bool                bViaVfs    = (Vfs != nullptr);
	const bool                bIsSchemeName = !bViaVfs && HasScheme(VirtualOrPhysicalPath);

	// The identity of a virtual asset IS its canonical virtual path (the VFS already normalized it when
	// it indexed the content root), so a guid-addressed load and a path-addressed load agree.
	std::string Canonical;
	if (bViaVfs)
	{
		Canonical.assign(VirtualOrPhysicalPath);
	}
	else
	{
		const std::filesystem::path Physical = ResolvePath(VirtualOrPhysicalPath);
		if (Physical.empty())
		{
			return {};
		}
		Canonical = CanonicalKey(Physical, bIsSchemeName);
	}
	const std::string Key = MakeSlotKey(Canonical, TypeDesc.TypeId);

	// Idempotent per asset: an already queued / ready / failed asset is returned as-is, so a second
	// request never queues a second decode.
	if (const FAssetHandle Existing = FindByKey(Key); Existing.IsValid())
	{
		return Existing;
	}

	// The codec is hosted in a `shared_ptr` so the SAME registration can be re-posted by a hot reload.
	// Nothing on the frame thread outlives the request: the closure travels by value into the IO task and
	// one reference stays in the slot.
	auto HostedDecode = std::make_shared<FAssetDecodeFn>(std::move(DecodeFn));

	// A `.masset` imported by path still records its stable identity, so `ResolveGuidHandle` answers for
	// it and a later streaming request reuses the very same slot instead of decoding it a second time.
	const FAssetGuid Guid = LookupGuidByCanonicalPath(Canonical);

	const FAssetHandle Handle =
		AllocateSlot(Key, Canonical, TypeDesc, EAssetLoadState::Loading, HostedDecode, Guid);
	if (!Handle.IsValid())
	{
		return {};
	}

	// The request-order stamp is taken HERE, on the caller's thread: two runs of the same script submit in
	// the same order, so `PumpCompleted` publishes in the same order no matter which worker wins a race.
	const std::uint64_t Sequence = NextWorkSequence.fetch_add(1, std::memory_order_relaxed);

	AssetIO.Post([this, Handle, Canonical, bViaVfs, Vfs, HostedDecode, Sequence]() mutable
	{
		// The IO stage only RESOLVES the source: a mounted container is an O(log N) index lookup, a loose
		// file is a read. The codec (and any block decompression) happens on a decode worker, which is
		// what turns the single `AssetIO` thread into an IO submitter without touching its FIFO contract.
		FDecodeJob Job;
		Job.Sequence   = Sequence;
		Job.Handle     = Handle;
		Job.Decode     = std::move(HostedDecode);
		Job.SourceName = Canonical;

		if (IsPackPath(Canonical))
		{
			std::string  ContainerPath;
			FAssetGuid   Guid;
			if (ParsePackAssetPath(Canonical, ContainerPath, Guid))
			{
				std::shared_ptr<const FMountedContainer> Container;
				std::uint32_t                            EntryIndex = 0;
				if (ResolvePackEntry(ContainerPath, Guid, Container, EntryIndex))
				{
					Job.Container  = std::move(Container);
					Job.EntryIndex = EntryIndex;
				}
			}
			// An unresolvable pack path leaves both members empty and the worker reports the failure
			// through the SAME `Failed` completion a missing file produces.
		}
		else
		{
			std::vector<std::byte> Bytes;
			if (ReadSourceBytes(Canonical, bViaVfs, Vfs, Bytes))
			{
				Job.Bytes = std::move(Bytes);
			}
			else
			{
				MAHO_LOG_ERROR("Asset", "could not read asset file '{}'", Canonical);
			}
		}
		SubmitDecode(std::move(Job));
	});

	return Handle;
}

void FAssetModule::SubmitDecode(FDecodeJob Job)
{
	DecodePool.Submit([this, Moved = std::move(Job)]() mutable { RunDecodeJob(std::move(Moved)); });
}

void FAssetModule::RunDecodeJob(FDecodeJob Job)
{
	FCompletedImport Done;
	Done.Handle    = Job.Handle;
	Done.Sequence  = Job.Sequence;
	Done.bIsReload = Job.bIsReload;

	std::vector<std::byte> Bytes;
	bool                   bHaveBytes = false;

	if (Job.Container != nullptr)
	{
		// A packed asset: decompress + verify its blocks, then hand the raw payload to the codec. A block
		// whose FNV-1a 64 / CRC-32 disagrees makes `ReadAssetByIndex` fail, so tampered bytes can never
		// reach the codec -- that is the whole point of the per-block integrity fields.
		Maho::FAssetPackTocEntry Entry;
		if (Job.Container->Reader.GetEntry(Job.EntryIndex, Entry)
			&& Job.Container->Reader.ReadAssetByIndex(Job.EntryIndex, Bytes))
		{
			bHaveBytes = true;
			ContainerHitCount.fetch_add(1, std::memory_order_relaxed);
			DecompressedChunkCount.fetch_add(static_cast<std::uint64_t>(Entry.ChunkCount),
				std::memory_order_relaxed);
			EncodedBytesRead.fetch_add(Entry.EncodedBytes, std::memory_order_relaxed);
			RawBytesProduced.fetch_add(Entry.RawBytes, std::memory_order_relaxed);
		}
		else
		{
			ContainerMissCount.fetch_add(1, std::memory_order_relaxed);
			MAHO_LOG_ERROR("Asset", "container '{}' refused the blocks of '{}' (corrupt or unmounted)",
				Job.Container->Path, GuidToString(Entry.Guid));
		}
	}
	else if (!Job.Bytes.empty())
	{
		Bytes      = std::move(Job.Bytes);
		bHaveBytes = true;
	}

	if (bHaveBytes && Job.Decode != nullptr)
	{
		Done.SourceBytes = static_cast<std::uint64_t>(Bytes.size());
		Done.Payload     = (*Job.Decode)(std::span<const std::byte>(Bytes.data(), Bytes.size()));
		if (Done.Payload == nullptr)
		{
			MAHO_LOG_WARN("Asset", "the codec rejected '{}' ({} bytes)", Job.SourceName, Bytes.size());
		}
	}
	CompletedImports.Push(std::move(Done));
}

FAssetExportHandle FAssetModule::ExportBytesAsync(std::string_view DestinationPath,
	std::vector<std::byte> EncodedBytes)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		MAHO_LOG_ERROR("Asset", "ExportBytesAsync before Initialize()");
		return {};
	}
	if (EncodedBytes.empty())
	{
		MAHO_LOG_ERROR("Asset", "ExportBytesAsync rejected an empty byte stream");
		return {};
	}

	// A `'/'`-rooted destination with a VFS installed is written through the mount table (highest-priority
	// writable mount wins), so an export can land in a memory store or a loose physical patch directory
	// without the exporter knowing which.
	IVirtualFileSystem* const Vfs        = IsVirtualPath(DestinationPath) ? GetVFS() : nullptr;
	const bool                bViaVfs    = (Vfs != nullptr);
	const std::string         Virtual    = bViaVfs ? std::string(DestinationPath) : std::string{};
	const std::filesystem::path Physical = bViaVfs ? std::filesystem::path{}
												   : ResolvePath(DestinationPath);
	if (!bViaVfs && Physical.empty())
	{
		return {};
	}

	std::uint64_t Id = 0;
	{
		std::lock_guard Lock(Mutex);
		Id                  = NextExportId++;
		Exports[Id]         = EAssetExportState::Pending;
	}

	const std::uint64_t Sequence = NextWorkSequence.fetch_add(1, std::memory_order_relaxed);

	AssetIO.Post([this, Id, Physical, Virtual, bViaVfs, Vfs, Sequence,
					 Bytes = std::move(EncodedBytes)]() mutable
	{
		FCompletedExport Done;
		Done.Id       = Id;
		Done.Sequence = Sequence;

		if (bViaVfs)
		{
			Done.bSucceeded = (Vfs != nullptr)
				&& Vfs->WriteFile(Virtual, std::span<const std::byte>(Bytes.data(), Bytes.size()));
		}
		else
		{
			// The destination's parent directories are created HERE, on the IO thread, so a frame thread
			// never touches the filesystem.
			std::error_code             ErrorCode;
			const std::filesystem::path Parent = Physical.parent_path();
			if (!Parent.empty() && !std::filesystem::is_directory(Parent, ErrorCode))
			{
				(void)std::filesystem::create_directories(Parent, ErrorCode);
			}

			std::ofstream File(Physical, std::ios::binary | std::ios::trunc);
			if (File.is_open())
			{
				File.write(reinterpret_cast<const char*>(Bytes.data()),
					static_cast<std::streamsize>(Bytes.size()));
				Done.bSucceeded = !File.fail();
			}
		}

		if (!Done.bSucceeded)
		{
			MAHO_LOG_ERROR("Asset", "could not write '{}'",
				bViaVfs ? Virtual : ToUtf8(Physical));
		}
		CompletedExports.Push(Done);
	});

	return FAssetExportHandle{ Id };
}

FAssetHandle FAssetModule::RegisterAssetRaw(std::string_view VirtualName,
	const FAssetTypeDesc& TypeDesc, std::shared_ptr<const void> Payload)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		MAHO_LOG_ERROR("Asset", "RegisterAssetRaw before Initialize()");
		return {};
	}
	if (Payload == nullptr || VirtualName.empty() || TypeDesc.TypeId == nullptr)
	{
		MAHO_LOG_ERROR("Asset", "RegisterAssetRaw rejected an empty payload / name / type");
		return {};
	}

	IVirtualFileSystem* const Vfs     = IsVirtualPath(VirtualName) ? GetVFS() : nullptr;
	const bool                bViaVfs = (Vfs != nullptr);

	std::string Canonical;
	if (bViaVfs)
	{
		Canonical.assign(VirtualName);
	}
	else
	{
		const bool                  bIsSchemeName = HasScheme(VirtualName);
		const std::filesystem::path Physical      = ResolvePath(VirtualName);
		if (Physical.empty())
		{
			return {};
		}
		Canonical = CanonicalKey(Physical, bIsSchemeName);
	}
	const std::string Key = MakeSlotKey(Canonical, TypeDesc.TypeId);

	// Registering the same `(name, TypeId)` again REPLACES the payload in place: the handle stays valid
	// (no generation bump), which is what a hot-reloading editor panel wants from a procedural asset.
	// It is a payload swap on a stable handle, so it announces exactly what a hot reload announces.
	if (const FAssetHandle Existing = FindByKey(Key); Existing.IsValid())
	{
		std::lock_guard Lock(Mutex);
		FAssetSlot&     Slot = Slots[Existing.Index];
		Slot.Payload     = std::move(Payload);
		Slot.State       = EAssetLoadState::Ready;
		Slot.SourceBytes = 0;
		EmitLifecycleEvent(Existing, Slot, EAssetLifecycleEventType::Reloaded);
		return Existing;
	}

	const FAssetHandle Handle = AllocateSlot(Key, Canonical, TypeDesc, EAssetLoadState::Ready);
	if (!Handle.IsValid())
	{
		return {};
	}
	{
		std::lock_guard Lock(Mutex);
		FAssetSlot& Slot   = Slots[Handle.Index];
		Slot.Payload       = std::move(Payload);
		EmitLifecycleEvent(Handle, Slot, EAssetLifecycleEventType::Loaded);
	}
	return Handle;
}

// ── Frame-safe pump ─────────────────────────────────────────────────────────────────────

void FAssetModule::PumpCompleted(std::vector<FAssetHandle>* OutNewlyReady)
{
	std::vector<FCompletedImport> FinishedImports;
	CompletedImports.Drain(FinishedImports);

	// N workers finish in N nondeterministic orders; the OBSERVABLE order must not be one of them. The
	// sequence stamp was taken when the caller submitted the request, so a stable sort restores REQUEST
	// order here and the lifecycle event ring (and `OutNewlyReady`) becomes a deterministic function of
	// the script -- which is exactly what the `memcmp` determinism gate compares across runs.
	std::stable_sort(FinishedImports.begin(), FinishedImports.end(),
		[](const FCompletedImport& Left, const FCompletedImport& Right)
		{ return Left.Sequence < Right.Sequence; });

	if (!FinishedImports.empty())
	{
		std::lock_guard Lock(Mutex);
		for (FCompletedImport& Done : FinishedImports)
		{
			if (Done.Handle.Index >= Slots.size())
			{
				continue;
			}
			FAssetSlot& Slot = Slots[Done.Handle.Index];
			if (Slot.Generation != Done.Handle.Generation)
			{
				// Released while the decode was in flight: the payload dies here with the message
				// instead of resurrecting a stale slot.
				continue;
			}

			if (Done.bIsReload)
			{
				// Hot reload: swap the payload IN PLACE, keeping Index / Generation / RefCount stable so
				// every handle a caller already holds keeps pointing at this very asset.
				if (Done.Payload != nullptr)
				{
					Slot.Payload     = std::move(Done.Payload);
					Slot.SourceBytes = Done.SourceBytes;
					Slot.State       = EAssetLoadState::Ready;
					EmitLifecycleEvent(Done.Handle, Slot, EAssetLifecycleEventType::Reloaded);
				}
				else
				{
					// The new bytes did not decode: the OLD payload is still the slot's value, so the
					// slot stays Ready and only the failure is announced.
					EmitLifecycleEvent(Done.Handle, Slot, EAssetLifecycleEventType::Failed);
					MAHO_LOG_WARN("Asset", "hot reload of '{}' failed (the previous payload is kept)",
						Slot.Path);
				}
				continue;
			}

			if (Done.Payload != nullptr)
			{
				Slot.Payload     = std::move(Done.Payload);
				Slot.SourceBytes = Done.SourceBytes;
				Slot.State       = EAssetLoadState::Ready;
				EmitLifecycleEvent(Done.Handle, Slot, EAssetLifecycleEventType::Loaded);
				if (OutNewlyReady != nullptr)
				{
					OutNewlyReady->push_back(Done.Handle);
				}
			}
			else
			{
				Slot.State = EAssetLoadState::Failed;
				EmitLifecycleEvent(Done.Handle, Slot, EAssetLifecycleEventType::Failed);
			}
		}
		MAHO_LOG_INFO("Asset", "pumped {} completed import(s)", FinishedImports.size());
	}

	std::vector<FCompletedExport> FinishedExports;
	CompletedExports.Drain(FinishedExports);
	if (!FinishedExports.empty())
	{
		std::stable_sort(FinishedExports.begin(), FinishedExports.end(),
			[](const FCompletedExport& Left, const FCompletedExport& Right)
			{ return Left.Sequence < Right.Sequence; });

		std::lock_guard Lock(Mutex);
		for (const FCompletedExport& Done : FinishedExports)
		{
			const auto Existing = Exports.find(Done.Id);
			if (Existing != Exports.end())
			{
				Existing->second = Done.bSucceeded ? EAssetExportState::Succeeded
												  : EAssetExportState::Failed;
			}
		}
		MAHO_LOG_INFO("Asset", "pumped {} completed export(s)", FinishedExports.size());
	}
}

void FAssetModule::WaitForAll()
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return;
	}

	// Two-stage barrier, because the pipeline has two stages now:
	//   1. `AssetIO.Flush` means every posted job was RESOLVED and handed to the decode pool (a submission
	//      happens before the IO task returns), so nothing is still waiting to be submitted;
	//   2. `DecodePool.Flush` then blocks until the last worker finished, so every completion is in a
	//      mailbox and ONE pump afterwards sees all of them -- the exact pre-pool `WaitForAll` contract.
	if (AssetIO.IsRunning())
	{
		AssetIO.Flush();
	}
	DecodePool.Flush();
	PumpCompleted(nullptr);
}

// ── Payload lifetime / queries ──────────────────────────────────────────────────────────

bool FAssetModule::ReleasePayload(FAssetHandle Handle)
{
	if (!Handle.IsValid())
	{
		return false;
	}

	std::lock_guard Lock(Mutex);
	if (Handle.Index >= Slots.size())
	{
		return false;
	}
	FAssetSlot& Slot = Slots[Handle.Index];
	if (Slot.Generation != Handle.Generation || Slot.Payload == nullptr)
	{
		return false;
	}

	// The slot, its path, its type and its generation stay valid: only the (large) CPU payload goes.
	// That is what lets a catalog / inspector keep listing an asset the GPU already owns.
	Slot.Payload.reset();
	MAHO_LOG_INFO("Asset", "released CPU payload of '{}' ({} source bytes; the slot stays Ready)",
		Slot.Path, Slot.SourceBytes);
	return true;
}

bool FAssetModule::ReleaseAsset(FAssetHandle Handle)
{
	if (!Handle.IsValid())
	{
		return false;
	}

	std::lock_guard Lock(Mutex);
	if (Handle.Index >= Slots.size())
	{
		return false;
	}
	FAssetSlot& Slot = Slots[Handle.Index];
	if (Slot.Generation != Handle.Generation)
	{
		return false; // already released: the handle was stale
	}

	// FORCED unload: whatever the pin count says, the slot goes now -- and the event says so first, so a
	// downstream GPU mirror is told to free its object in the same frame (100% backwards compatible with
	// every caller that already used `ReleaseAsset` as "destroy this now").
	EmitLifecycleEvent(Handle, Slot, EAssetLifecycleEventType::Unloading);
	DestroySlotLocked(Handle.Index);
	return true;
}

EAssetLoadState FAssetModule::GetState(FAssetHandle Handle) const noexcept
{
	FAssetSlot Slot;
	return ResolveSlot(Handle, Slot) ? Slot.State : EAssetLoadState::Invalid;
}

EAssetExportState FAssetModule::GetExportState(FAssetExportHandle Handle) const noexcept
{
	if (!Handle.IsValid())
	{
		return EAssetExportState::Invalid;
	}
	std::lock_guard Lock(Mutex);
	const auto      Existing = Exports.find(Handle.Id);
	return (Existing == Exports.end()) ? EAssetExportState::Invalid : Existing->second;
}

const void* FAssetModule::GetTypeId(FAssetHandle Handle) const noexcept
{
	FAssetSlot Slot;
	return ResolveSlot(Handle, Slot) ? Slot.TypeId : nullptr;
}

std::shared_ptr<const void> FAssetModule::GetPayloadRaw(FAssetHandle Handle,
	const void* ExpectedTypeId) const noexcept
{
	if (!Handle.IsValid() || ExpectedTypeId == nullptr)
	{
		return nullptr;
	}
	std::lock_guard Lock(Mutex);
	if (Handle.Index >= Slots.size())
	{
		return nullptr;
	}
	const FAssetSlot& Slot = Slots[Handle.Index];
	if (Slot.Generation != Handle.Generation || Slot.State != EAssetLoadState::Ready
		|| Slot.TypeId != ExpectedTypeId)
	{
		return nullptr;
	}
	return Slot.Payload; // may be null after ReleasePayload: the caller sees "no CPU payload"
}

FAssetHandle FAssetModule::FindByPath(std::string_view VirtualOrPhysicalPath,
	const void* TypeId) const
{
	if (TypeId == nullptr || VirtualOrPhysicalPath.empty())
	{
		return {};
	}

	std::string Canonical;
	if (const IVirtualFileSystem* Vfs = IsVirtualPath(VirtualOrPhysicalPath) ? GetVFS() : nullptr;
		Vfs != nullptr)
	{
		Canonical.assign(VirtualOrPhysicalPath);
	}
	else
	{
		const bool                  bIsSchemeName = HasScheme(VirtualOrPhysicalPath);
		const std::filesystem::path Physical      = ResolvePath(VirtualOrPhysicalPath);
		if (Physical.empty())
		{
			return {};
		}
		Canonical = CanonicalKey(Physical, bIsSchemeName);
	}
	return FindByKey(MakeSlotKey(Canonical, TypeId));
}

std::vector<FAssetInfo> FAssetModule::ListAssets() const
{
	std::lock_guard Lock(Mutex);

	std::vector<FAssetInfo> Assets;
	Assets.reserve(Slots.size());
	for (std::size_t Index = 0; Index < Slots.size(); ++Index)
	{
		const FAssetSlot& Slot = Slots[Index];
		if (Slot.State == EAssetLoadState::Invalid)
		{
			continue; // released slot: the index is never reused, so it is not part of the catalog
		}
		FAssetInfo Info;
		Info.Handle       = FAssetHandle{ static_cast<std::uint32_t>(Index), Slot.Generation };
		Info.TypeId       = Slot.TypeId;
		Info.TypeName     = Slot.TypeName;
		Info.State        = Slot.State;
		Info.Path         = Slot.Path;
		Info.bHasPayload  = (Slot.Payload != nullptr);
		Info.SourceBytes  = Slot.SourceBytes;
		Info.Guid         = Slot.Guid;
		Info.RefCount     = Slot.RefCount;
		Assets.push_back(std::move(Info));
	}
	return Assets;
}

std::size_t FAssetModule::GetAssetCount() const noexcept
{
	std::lock_guard Lock(Mutex);
	std::size_t     Live = 0;
	for (const FAssetSlot& Slot : Slots)
	{
		if (Slot.State != EAssetLoadState::Invalid)
		{
			++Live;
		}
	}
	return Live;
}

// ── Content-root registry (`.masset` identity index) ─────────────────────────────────────

void FAssetModule::UpsertRegistryEntry(const FMassetHeader& Header, const std::string& PhysicalPath,
	const std::string& VirtualPath)
{
	FAssetRegistryEntry Entry;
	Entry.Guid         = Header.Guid;
	Entry.TypeName     = Header.TypeName;
	Entry.PhysicalPath = PhysicalPath;
	Entry.VirtualPath  = VirtualPath;
	Entry.Dependencies = Header.Dependencies;

	std::lock_guard Lock(RegistryMutex);

	// A `.masset` that MOVED keeps its identity: drop the reverse index of the path it used to live at,
	// otherwise a path-based import would still stamp the old identity onto a slot.
	if (const auto Existing = Registry.find(Entry.Guid); Existing != Registry.end())
	{
		const auto Reverse = GuidByCanonicalPath.find(Existing->second.PhysicalPath);
		if (Reverse != GuidByCanonicalPath.end() && Reverse->second == Entry.Guid)
		{
			GuidByCanonicalPath.erase(Reverse);
		}
	}

	GuidByCanonicalPath[Entry.PhysicalPath] = Entry.Guid;
	Registry[Entry.Guid]                    = std::move(Entry);
}

FAssetGuid FAssetModule::LookupGuidByCanonicalPath(const std::string& CanonicalPath) const
{
	if (CanonicalPath.empty())
	{
		return {};
	}
	std::lock_guard Lock(RegistryMutex);
	const auto      Existing = GuidByCanonicalPath.find(CanonicalPath);
	return (Existing == GuidByCanonicalPath.end()) ? FAssetGuid{} : Existing->second;
}

std::size_t FAssetModule::ScanContentRoot(std::string_view VirtualOrPhysicalDir)
{
	if (VirtualOrPhysicalDir.empty())
	{
		return 0;
	}

	// A `'/'`-rooted directory with a VFS installed is indexed STRAIGHT OUT OF the mount table: no
	// extraction, no temporary directory, no copy of a single payload byte.
	if (IVirtualFileSystem* Vfs = IsVirtualPath(VirtualOrPhysicalDir) ? GetVFS() : nullptr;
		Vfs != nullptr)
	{
		return ScanVirtualContentRoot(*Vfs, VirtualOrPhysicalDir);
	}

	const std::filesystem::path Root = ResolvePath(VirtualOrPhysicalDir);
	if (Root.empty())
	{
		return 0;
	}

	std::error_code ErrorCode;
	if (!std::filesystem::is_directory(Root, ErrorCode) || ErrorCode)
	{
		MAHO_LOG_WARN("Asset", "ScanContentRoot('{}') is not a directory", Root.string());
		return 0;
	}

	std::size_t Parsed  = 0;
	std::size_t Skipped = 0;

	std::error_code                     WalkError;
	std::filesystem::recursive_directory_iterator Iterator(Root, WalkError);
	const std::filesystem::recursive_directory_iterator End;
	while (Iterator != End && !WalkError)
	{
		const std::filesystem::directory_entry& Entry = *Iterator;

		std::error_code FileError;
		if (Entry.is_regular_file(FileError) && !FileError
			&& Entry.path().extension() == ".masset")
		{
			// Header-only read: the registry never needs the payload, so a big texture costs one
			// small read instead of a full buffered copy.
			std::vector<std::byte> Prefix;
			FMassetHeader          Header;
			std::size_t            PayloadOffset = 0;
			if (ReadFilePrefix(Entry.path(), 8192, Prefix)
				&& UnpackMassetHeader(std::span<const std::byte>(Prefix.data(), Prefix.size()), Header,
					PayloadOffset))
			{
				const std::filesystem::path Relative = Entry.path().lexically_relative(Root);
				UpsertRegistryEntry(Header, CanonicalKey(Entry.path(), false),
					Relative.generic_string());
				++Parsed;
			}
			else
			{
				++Skipped;
				MAHO_LOG_WARN("Asset", "ScanContentRoot skipped a malformed .masset: '{}'",
					Entry.path().string());
			}
		}

		Iterator.increment(WalkError);
	}

	MAHO_LOG_INFO("Asset", "ScanContentRoot('{}') indexed {} .masset asset(s) ({} skipped)",
		Root.string(), Parsed, Skipped);
	return Parsed;
}

std::size_t FAssetModule::ScanVirtualContentRoot(IVirtualFileSystem& Vfs, std::string_view Directory)
{
	// Recursive enumeration is the VFS's job: it merges every mount that overlaps the directory,
	// de-duplicates by canonical virtual path and reports the winning mount's metadata.
	std::vector<FVFSFileInfo> Files;
	Vfs.EnumerateFiles(Directory, true, Files);

	std::size_t Parsed  = 0;
	std::size_t Skipped = 0;

	for (const FVFSFileInfo& File : Files)
	{
		if (!EndsWith(File.VirtualPath, ".masset"))
		{
			continue;
		}

		// HEADER-ONLY read, exactly like the physical walk: a 4 MB texture inside an archive costs one
		// 8 KB range read (`fpak seek -> DataOffset`), never a full-payload copy.
		std::vector<std::byte> Prefix;
		FMassetHeader          Header;
		std::size_t            PayloadOffset = 0;
		if (Vfs.ReadFileRange(File.VirtualPath, 0, 8192, Prefix)
			&& UnpackMassetHeader(std::span<const std::byte>(Prefix.data(), Prefix.size()), Header,
				PayloadOffset))
		{
			// The registry stores the VIRTUAL path as the asset's source: `RequestLoadAsync` feeds it
			// straight back into `ImportRawAsync`, which resolves it through the VFS again -- so a guid
			// load reads out of the archive with zero extraction.
			std::string Relative = File.VirtualPath;
			if (Relative.size() > Directory.size() + 1
				&& Relative.compare(0, Directory.size(), Directory) == 0
				&& Relative[Directory.size()] == '/')
			{
				Relative = Relative.substr(Directory.size() + 1);
			}
			UpsertRegistryEntry(Header, File.VirtualPath, Relative);
			++Parsed;
		}
		else
		{
			++Skipped;
			MAHO_LOG_WARN("Asset", "ScanContentRoot skipped a malformed .masset in the VFS: '{}'",
				File.VirtualPath);
		}
	}

	MAHO_LOG_INFO("Asset",
		"ScanContentRoot('{}') indexed {} .masset asset(s) from the VFS ({} skipped)",
		std::string(Directory), Parsed, Skipped);
	return Parsed;
}

bool FAssetModule::FindRegistryEntry(FAssetGuid Guid, FAssetRegistryEntry& OutEntry) const
{
	if (!Guid.IsValid())
	{
		return false;
	}

	std::lock_guard Lock(RegistryMutex);
	const auto      Existing = Registry.find(Guid);
	if (Existing == Registry.end())
	{
		return false;
	}
	OutEntry = Existing->second;
	return true;
}

std::vector<FAssetRegistryEntry> FAssetModule::ListRegistryEntries(
	std::string_view FilterTypeName) const
{
	std::lock_guard Lock(RegistryMutex);

	std::vector<FAssetRegistryEntry> Entries;
	Entries.reserve(Registry.size());
	for (const auto& Pair : Registry)
	{
		if (!FilterTypeName.empty() && Pair.second.TypeName != FilterTypeName)
		{
			continue;
		}
		Entries.push_back(Pair.second);
	}

	// The hash map has no order of its own; sorting by identity makes every listing reproducible and
	// therefore assertable.
	std::sort(Entries.begin(), Entries.end(),
		[](const FAssetRegistryEntry& Lhs, const FAssetRegistryEntry& Rhs)
		{ return Lhs.Guid < Rhs.Guid; });
	return Entries;
}

FAssetExportHandle FAssetModule::ExportMassetRawAsync(std::string_view DestinationPath,
	const FMassetHeader& Header, std::vector<std::byte> PayloadBytes)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		MAHO_LOG_ERROR("Asset", "ExportMassetRawAsync before Initialize()");
		return {};
	}
	if (!Header.Guid.IsValid())
	{
		MAHO_LOG_ERROR("Asset", "ExportMassetRawAsync rejected an invalid asset guid");
		return {};
	}
	if (PayloadBytes.empty())
	{
		MAHO_LOG_ERROR("Asset", "ExportMassetRawAsync rejected an empty payload");
		return {};
	}

	std::vector<std::byte> Bytes;
	if (!PackMasset(Header, std::span<const std::byte>(PayloadBytes.data(), PayloadBytes.size()),
			Bytes))
	{
		MAHO_LOG_ERROR("Asset", "ExportMassetRawAsync could not pack the container header");
		return {};
	}

	const std::filesystem::path Physical = ResolvePath(DestinationPath);
	if (Physical.empty())
	{
		return {};
	}

	const FAssetExportHandle Handle = ExportBytesAsync(DestinationPath, std::move(Bytes));
	if (!Handle.IsValid())
	{
		return {};
	}

	// Index the identity IMMEDIATELY (not when the write completes): an importer that exports a graph
	// and then scans / loads by guid must never observe a half-published asset set.
	UpsertRegistryEntry(Header, CanonicalKey(Physical, false), ToUtf8(Physical.filename()));
	return Handle;
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Block-compressed pack containers (UE `IoStore` style): mount / unmount / index / stats
// ═════════════════════════════════════════════════════════════════════════════════════════════════
//
// Lock discipline of this section (the only new pair of locks in the module):
//   `MountMutex`  ->  `RegistryMutex`   (a mount publishes identities into the registry)
// Nothing takes them in the other order: `ResolvePackEntry` takes `MountMutex` alone, every registry
// query takes `RegistryMutex` alone, and a decode worker holds `MountMutex` for the duration of ONE
// binary search (it then keeps the image alive through its own `shared_ptr`).

bool FAssetModule::CanonicalizeContainerPath(std::string_view VirtualOrPhysicalPath,
	std::string& OutCanonical, IVirtualFileSystem*& OutVfs) const
{
	OutVfs = nullptr;
	OutCanonical.clear();
	if (VirtualOrPhysicalPath.empty())
	{
		return false;
	}
	if (IsPackPath(VirtualOrPhysicalPath))
	{
		return false; // an `mpack://` path names an ASSET inside a container, never the container itself
	}

	if (IVirtualFileSystem* const Vfs = IsVirtualPath(VirtualOrPhysicalPath) ? GetVFS() : nullptr;
		Vfs != nullptr)
	{
		OutVfs = Vfs;
		OutCanonical.assign(VirtualOrPhysicalPath);
		return true;
	}
	if (HasScheme(VirtualOrPhysicalPath))
	{
		return false;
	}

	const std::filesystem::path Physical = ResolvePath(VirtualOrPhysicalPath);
	if (Physical.empty())
	{
		return false;
	}
	OutCanonical = CanonicalKey(Physical, false);
	return true;
}

void FAssetModule::RebuildMountIndexLocked()
{
	std::vector<FMountIndexEntry> Index;
	for (const std::shared_ptr<const FMountedContainer>& Container : MountedContainers)
	{
		const std::size_t Count = Container->Reader.GetEntryCount();
		for (std::size_t EntryIndex = 0; EntryIndex < Count; ++EntryIndex)
		{
			Maho::FAssetPackTocEntry Entry;
			if (!Container->Reader.GetEntry(static_cast<std::uint32_t>(EntryIndex), Entry))
			{
				continue;
			}
			FMountIndexEntry Row;
			Row.Guid       = Entry.Guid;
			Row.EntryIndex = static_cast<std::uint32_t>(EntryIndex);
			Row.Container  = Container;
			Index.push_back(std::move(Row));
		}
	}

	// Sorted by guid for the O(log N) lookup; STABLE so that when two containers provide the same
	// identity the EARLIER mount (lower `Id`) stays first -- "first mount wins", deterministically.
	std::stable_sort(Index.begin(), Index.end(),
		[](const FMountIndexEntry& Left, const FMountIndexEntry& Right)
		{ return Left.Guid < Right.Guid; });
	MountIndex = std::move(Index);
}

void FAssetModule::UpsertPackRegistryEntriesLocked(const FMountedContainer& Container)
{
	const std::size_t Count = Container.Reader.GetEntryCount();
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		Maho::FAssetPackTocEntry Entry;
		if (!Container.Reader.GetEntry(static_cast<std::uint32_t>(Index), Entry))
		{
			continue;
		}

		FMassetHeader Header;
		Header.Guid         = Entry.Guid;
		Header.TypeName     = Entry.TypeName;
		Header.Dependencies = Entry.Dependencies;

		// The registry is the ONE identity index of this layer, so a packed asset is indexed exactly like
		// a loose `.masset`: from here on `RequestLoadAsync`, `ImportByGuidAsync<T>`, the dependency
		// closure and hot reload all reach the container through the ordinary `PhysicalPath` member.
		UpsertRegistryEntry(Header, MakePackAssetPath(Container.Path, Entry.Guid),
			Entry.TypeName + "/" + GuidToString(Entry.Guid));
	}
}

bool FAssetModule::FindMountedEntryLocked(const FAssetGuid& Guid,
	std::shared_ptr<const FMountedContainer>& OutContainer, std::uint32_t& OutEntryIndex) const
{
	if (!Guid.IsValid() || MountIndex.empty())
	{
		return false;
	}
	const auto Position = std::lower_bound(MountIndex.begin(), MountIndex.end(), Guid,
		[](const FMountIndexEntry& Entry, const FAssetGuid& Key) { return Entry.Guid < Key; });
	if (Position == MountIndex.end() || !(Position->Guid == Guid))
	{
		return false;
	}
	OutContainer  = Position->Container;
	OutEntryIndex = Position->EntryIndex;
	return true;
}

bool FAssetModule::ResolvePackEntry(const std::string& ContainerPath, const FAssetGuid& Guid,
	std::shared_ptr<const FMountedContainer>& OutContainer, std::uint32_t& OutEntryIndex) const
{
	if (ContainerPath.empty() || !Guid.IsValid())
	{
		return false;
	}

	std::lock_guard Lock(MountMutex);
	const auto      Position = std::lower_bound(MountIndex.begin(), MountIndex.end(), Guid,
        [](const FMountIndexEntry& Entry, const FAssetGuid& Key) { return Entry.Guid < Key; });

	// The identity is the PAIR (container, guid): a guid that another mount also provides must not be
	// answered out of the wrong container, otherwise two patches of the same asset would silently mix.
	for (auto Cursor = Position; Cursor != MountIndex.end() && Cursor->Guid == Guid; ++Cursor)
	{
		if (Cursor->Container->Path == ContainerPath)
		{
			OutContainer  = Cursor->Container;
			OutEntryIndex = Cursor->EntryIndex;
			return true;
		}
	}
	return false;
}

void FAssetModule::EraseRegistryEntryIfOwned(FAssetGuid Guid, const std::string& ExpectedPhysicalPath)
{
	if (!Guid.IsValid() || ExpectedPhysicalPath.empty())
	{
		return;
	}

	std::lock_guard Lock(RegistryMutex);
	const auto      Existing = Registry.find(Guid);
	if (Existing == Registry.end() || Existing->second.PhysicalPath != ExpectedPhysicalPath)
	{
		// The identity now belongs to somebody else (a loose `.masset` re-scan, a newer mount): leave it.
		return;
	}
	const auto Reverse = GuidByCanonicalPath.find(ExpectedPhysicalPath);
	if (Reverse != GuidByCanonicalPath.end() && Reverse->second == Guid)
	{
		GuidByCanonicalPath.erase(Reverse);
	}
	Registry.erase(Existing);
}

void FAssetModule::RefreshPackRegistryEntries(const FMountedContainer& Removed)
{
	std::lock_guard Lock(MountMutex);
	for (const FAssetGuid& Guid : Removed.Guids)
	{
		std::shared_ptr<const FMountedContainer> Fallback;
		std::uint32_t                            EntryIndex = 0;
		if (FindMountedEntryLocked(Guid, Fallback, EntryIndex) && Fallback != nullptr)
		{
			Maho::FAssetPackTocEntry Entry;
			if (Fallback->Reader.GetEntry(EntryIndex, Entry))
			{
				FMassetHeader Header;
				Header.Guid         = Entry.Guid;
				Header.TypeName     = Entry.TypeName;
				Header.Dependencies = Entry.Dependencies;
				UpsertRegistryEntry(Header, MakePackAssetPath(Fallback->Path, Entry.Guid),
					Entry.TypeName + "/" + GuidToString(Entry.Guid));
				continue;
			}
		}
		EraseRegistryEntryIfOwned(Guid, MakePackAssetPath(Removed.Path, Guid));
	}
}

bool FAssetModule::MountPackContainer(std::string_view VirtualOrPhysicalPath)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		MAHO_LOG_ERROR("Asset", "MountPackContainer before Initialize()");
		return false;
	}

	std::string         Canonical;
	IVirtualFileSystem* Vfs = nullptr;
	if (!CanonicalizeContainerPath(VirtualOrPhysicalPath, Canonical, Vfs))
	{
		MAHO_LOG_ERROR("Asset", "MountPackContainer rejected '{}'", std::string(VirtualOrPhysicalPath));
		return false;
	}

	// Mounting the same container twice is a no-op success: a loader that re-runs its install script must
	// not pay a second read, and must not be forced to track what it already mounted.
	{
		std::lock_guard Lock(MountMutex);
		for (const std::shared_ptr<const FMountedContainer>& Existing : MountedContainers)
		{
			if (Existing->Path == Canonical)
			{
				return true;
			}
		}
	}

	// ONE read per container. From here on every asset load is an index lookup inside `Image`, which is
	// the entire point of the pack: no per-asset open, no per-asset seek, no per-asset read syscall.
	std::vector<std::byte> Image;
	if (!ReadSourceBytes(Canonical, Vfs != nullptr, Vfs, Image))
	{
		MAHO_LOG_ERROR("Asset", "could not read the .mpack image '{}'", Canonical);
		return false;
	}
	if (!Maho::IsAssetPackImage(std::span<const std::byte>(Image.data(), Image.size())))
	{
		MAHO_LOG_ERROR("Asset", "'{}' is not an .mpack image (MPAK magic missing)", Canonical);
		return false;
	}

	auto Container   = std::make_shared<FMountedContainer>();
	Container->Path  = Canonical;
	Container->Image = std::make_shared<const std::vector<std::byte>>(std::move(Image));
	if (!Container->Reader.Open(
			std::span<const std::byte>(Container->Image->data(), Container->Image->size())))
	{
		MAHO_LOG_ERROR("Asset", "'.mpack' image '{}' failed validation (header / TOC / block table)",
			Canonical);
		return false;
	}

	Container->Guids.reserve(Container->Reader.GetEntryCount());
	for (std::size_t Index = 0; Index < Container->Reader.GetEntryCount(); ++Index)
	{
		Maho::FAssetPackTocEntry Entry;
		if (Container->Reader.GetEntry(static_cast<std::uint32_t>(Index), Entry))
		{
			Container->Guids.push_back(Entry.Guid);
		}
	}

	{
		std::lock_guard Lock(MountMutex);
		Container->Id = NextContainerId++;
		MountedContainers.push_back(Container);
		RebuildMountIndexLocked();
		UpsertPackRegistryEntriesLocked(*Container);
	}

	MAHO_LOG_INFO("Asset",
		"mounted .mpack '{}': {} asset(s), {} block(s) of {} bytes, {} raw / {} stored byte(s)",
		Canonical, Container->Reader.GetEntryCount(), Container->Reader.GetChunkCount(),
		Container->Reader.GetHeader().GetBlockSize(), Container->Reader.GetHeader().TotalRawBytes,
		Container->Reader.GetHeader().TotalEncodedBytes);
	return true;
}

bool FAssetModule::UnmountPackContainer(std::string_view VirtualOrPhysicalPath)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return false;
	}

	std::string         Canonical;
	IVirtualFileSystem* Vfs = nullptr;
	if (!CanonicalizeContainerPath(VirtualOrPhysicalPath, Canonical, Vfs))
	{
		return false;
	}

	std::shared_ptr<const FMountedContainer> Removed;
	{
		std::lock_guard Lock(MountMutex);
		const auto      Found = std::find_if(MountedContainers.begin(), MountedContainers.end(),
            [&Canonical](const std::shared_ptr<const FMountedContainer>& Candidate)
            { return Candidate->Path == Canonical; });
		if (Found == MountedContainers.end())
		{
			return false;
		}
		Removed = *Found;
		MountedContainers.erase(Found);
		RebuildMountIndexLocked();
	}

	// The identities it published are withdrawn (or repointed at another mount that still provides them).
	// An import already in flight keeps its own `shared_ptr` to the image, so an unmount never pulls bytes
	// out from under a decoding worker.
	RefreshPackRegistryEntries(*Removed);

	MAHO_LOG_INFO("Asset", "unmounted .mpack '{}' ({} identity/identities withdrawn)", Canonical,
		Removed->Guids.size());
	return true;
}

FAssetIoStats FAssetModule::GetIoStats() const noexcept
{
	FAssetIoStats Stats;
	{
		std::lock_guard Lock(MountMutex);
		Stats.MountedContainerCount = static_cast<std::uint64_t>(MountedContainers.size());
	}
	Stats.ContainerHitCount      = ContainerHitCount.load(std::memory_order_relaxed);
	Stats.ContainerMissCount     = ContainerMissCount.load(std::memory_order_relaxed);
	Stats.DecompressedChunkCount = DecompressedChunkCount.load(std::memory_order_relaxed);
	Stats.EncodedBytesRead       = EncodedBytesRead.load(std::memory_order_relaxed);
	Stats.RawBytesProduced       = RawBytesProduced.load(std::memory_order_relaxed);
	Stats.BatchRequestCount      = BatchRequestCount.load(std::memory_order_relaxed);
	Stats.BatchAssetCount        = BatchAssetCount.load(std::memory_order_relaxed);
	Stats.DecodeWorkerCount      = DecodePool.GetWorkerCount();
	Stats.PeakConcurrentDecodes  = DecodePool.GetPeakConcurrency();
	return Stats;
}

// ── Runtime type-codec registry ─────────────────────────────────────────────────────────

bool FAssetModule::RegisterAssetTypeRaw(std::string_view TypeName, const FAssetTypeDesc& TypeDesc,
	FAssetDecodeFn DecodeFn)
{
	if (TypeName.empty() || TypeDesc.TypeId == nullptr || !DecodeFn)
	{
		MAHO_LOG_ERROR("Asset", "RegisterAssetTypeRaw rejected an empty name / type / decode closure");
		return false;
	}

	auto Hosted = std::make_shared<FAssetDecodeFn>(std::move(DecodeFn));

	FRegisteredAssetType Entry;
	Entry.TypeId = TypeDesc.TypeId;
	Entry.Decode = std::move(Hosted);

	std::lock_guard Lock(TypeMutex);
	const std::string Key(TypeName);
	if (RegisteredTypes.find(Key) != RegisteredTypes.end())
	{
		// Not an error: a second module registering the same name is a legitimate collision to report,
		// and the FIRST registration stays authoritative (the plan's "same name -> false" contract).
		MAHO_LOG_WARN("Asset", "asset type '{}' is already registered (the first registration wins)", Key);
		return false;
	}
	RegisteredTypes.emplace(Key, std::move(Entry));
	MAHO_LOG_INFO("Asset", "runtime codec registered: '{}' ({} type(s) now registered)", Key,
		RegisteredTypes.size());
	return true;
}

bool FAssetModule::UnregisterAssetType(std::string_view TypeName)
{
	if (TypeName.empty())
	{
		return false;
	}

	std::lock_guard Lock(TypeMutex);
	const std::string Key(TypeName);
	const auto        Existing = RegisteredTypes.find(Key);
	if (Existing == RegisteredTypes.end())
	{
		return false;
	}
	RegisteredTypes.erase(Existing);
	return true;
}

std::size_t FAssetModule::GetRegisteredAssetTypeCount() const noexcept
{
	std::lock_guard Lock(TypeMutex);
	return RegisteredTypes.size();
}

bool FAssetModule::ResolveAssetType(std::string_view TypeName, FAssetTypeDesc& OutTypeDesc,
	std::shared_ptr<FAssetDecodeFn>& OutDecode) const
{
	if (TypeName.empty())
	{
		return false;
	}

	std::lock_guard Lock(TypeMutex);
	const std::string Key(TypeName);
	const auto        Existing = RegisteredTypes.find(Key);
	if (Existing == RegisteredTypes.end() || Existing->second.Decode == nullptr)
	{
		return false;
	}

	OutTypeDesc.TypeId   = Existing->second.TypeId;
	OutTypeDesc.TypeName = TypeName; // the caller's own storage: stable for the duration of the call
	OutDecode            = Existing->second.Decode;
	return true;
}

// ── Reference counting ──────────────────────────────────────────────────────────────────

std::uint32_t FAssetModule::AddRef(FAssetHandle Handle)
{
	if (!Handle.IsValid())
	{
		return 0;
	}

	std::lock_guard Lock(Mutex);
	if (Handle.Index >= Slots.size())
	{
		return 0;
	}
	FAssetSlot& Slot = Slots[Handle.Index];
	if (Slot.Generation != Handle.Generation)
	{
		return 0;
	}
	return ++Slot.RefCount;
}

std::uint32_t FAssetModule::ReleaseRef(FAssetHandle Handle)
{
	if (!Handle.IsValid())
	{
		return 0;
	}

	std::lock_guard Lock(Mutex);
	if (Handle.Index >= Slots.size())
	{
		return 0;
	}
	FAssetSlot& Slot = Slots[Handle.Index];
	if (Slot.Generation != Handle.Generation)
	{
		return 0;
	}

	if (Slot.RefCount > 0)
	{
		--Slot.RefCount;
	}
	if (Slot.RefCount > 0)
	{
		return Slot.RefCount;
	}

	// LAST pin dropped: the asset unloads itself. The event is published BEFORE the slot goes away so a
	// downstream mirror can still key its cache on the (index, generation) pair it knows.
	EmitLifecycleEvent(Handle, Slot, EAssetLifecycleEventType::Unloading);
	MAHO_LOG_INFO("Asset", "reference count reached 0: '{}' unloaded automatically", Slot.Path);
	DestroySlotLocked(Handle.Index);
	return 0;
}

std::uint32_t FAssetModule::GetRefCount(FAssetHandle Handle) const noexcept
{
	if (!Handle.IsValid())
	{
		return 0;
	}
	std::lock_guard Lock(Mutex);
	if (Handle.Index >= Slots.size())
	{
		return 0;
	}
	const FAssetSlot& Slot = Slots[Handle.Index];
	return (Slot.Generation == Handle.Generation) ? Slot.RefCount : 0u;
}

// ── Streaming dependency-closure requests ───────────────────────────────────────────────

FAssetRequestHandle FAssetModule::RequestLoadAsync(std::span<const FAssetGuid> RootGuids)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		MAHO_LOG_ERROR("Asset", "RequestLoadAsync before Initialize()");
		return {};
	}
	if (RootGuids.empty())
	{
		return {};
	}

	// 1) The transitive closure, breadth-first, with a `visited` set. The visited set is not an
	//    optimization: a `.masset` graph may legally contain a cycle (A depends on B, B depends on A),
	//    and without it this loop would never terminate -- the frame thread would hang, not crash, which
	//    is the worst possible failure mode for a loader.
	std::vector<FAssetGuid>                                    Order;
	std::unordered_set<FAssetGuid, FAssetGuidHasher>           Visited;
	std::deque<FAssetGuid>                                     Frontier;

	for (const FAssetGuid& Root : RootGuids)
	{
		if (Root.IsValid() && Visited.insert(Root).second)
		{
			Frontier.push_back(Root);
		}
	}

	while (!Frontier.empty())
	{
		const FAssetGuid Guid = Frontier.front();
		Frontier.pop_front();
		Order.push_back(Guid);

		FAssetRegistryEntry Entry;
		if (!FindRegistryEntry(Guid, Entry))
		{
			continue; // reported as a failure below, never fatal
		}
		for (const FAssetGuid& Dependency : Entry.Dependencies)
		{
			if (Dependency.IsValid() && Visited.insert(Dependency).second)
			{
				Frontier.push_back(Dependency);
			}
		}
	}

	if (Order.empty())
	{
		return {};
	}

	return OpenStreamingRequest(std::move(Order));
}

FAssetRequestHandle FAssetModule::OpenStreamingRequest(std::vector<FAssetGuid> Order)
{
	if (Order.empty())
	{
		return {};
	}

	// Import every asset of the list through the RUNTIME codec registry and pin it. The pins are what make
	// the package shareable: `GroupA` and `GroupB` both depending on `LeafShared` raise its count to 2,
	// so releasing one request leaves the leaf resident for the other.
	//
	// NOTE (W1A.4): `ImportRawAsync` is called in LIST ORDER, and each call takes its own request stamp
	// before it queues anything -- so a batch of N assets is decoded concurrently by the pool but
	// PUBLISHED in this exact order.
	FAssetRequest                    Request;
	std::unordered_set<std::uint64_t> PinnedKeys;

	for (const FAssetGuid& Guid : Order)
	{
		FAssetRegistryEntry Entry;
		if (!FindRegistryEntry(Guid, Entry) || Entry.PhysicalPath.empty())
		{
			++Request.PendingFailed;
			MAHO_LOG_WARN("Asset", "streaming request: guid {} is not in the content-root registry",
				GuidToString(Guid));
			continue;
		}

		FAssetTypeDesc                  TypeDesc;
		std::shared_ptr<FAssetDecodeFn> Decode;
		if (!ResolveAssetType(Entry.TypeName, TypeDesc, Decode) || Decode == nullptr)
		{
			++Request.PendingFailed;
			MAHO_LOG_WARN("Asset", "streaming request: no runtime codec is registered for type '{}'",
				Entry.TypeName);
			continue;
		}

		// A fresh move-only handle around the SHARED registration: the same codec stays registered and is
		// still re-usable by `ReloadAssetAsync`, which is exactly what a per-load copy would lose.
		FAssetDecodeFn LoadDecode = [Decode](std::span<const std::byte> Bytes)
		{
			return (*Decode)(Bytes);
		};

		const FAssetHandle Handle = ImportRawAsync(Entry.PhysicalPath, TypeDesc, std::move(LoadDecode));
		if (!Handle.IsValid())
		{
			++Request.PendingFailed;
			continue;
		}

		BindSlotGuid(Handle, Guid);

		const std::uint64_t PinKey = (static_cast<std::uint64_t>(Handle.Generation) << 32)
			| static_cast<std::uint64_t>(Handle.Index);
		if (!PinnedKeys.insert(PinKey).second)
		{
			continue; // two guids resolving to the SAME slot must not double-pin inside one request
		}
		if (AddRef(Handle) == 0)
		{
			++Request.PendingFailed;
			continue;
		}
		Request.Handles.push_back(Handle);
	}

	const std::uint32_t PendingFailed = Request.PendingFailed;
	const std::uint32_t TotalCount
		= static_cast<std::uint32_t>(Request.Handles.size()) + PendingFailed;

	std::uint64_t Id = 0;
	{
		std::lock_guard Lock(Mutex);
		Id           = NextRequestId++;
		Requests[Id] = std::move(Request);
	}

	MAHO_LOG_INFO("Asset",
		"streaming request {} opened: {} asset(s), {} already unloadable (cycle-safe closure)", Id,
		TotalCount, PendingFailed);
	(void)TotalCount; // the log is the only reader, and `MAHO_WITH_LOGGING == 0` compiles it out
	return FAssetRequestHandle{ Id };
}

FAssetRequestHandle FAssetModule::RequestLoadBatchAsync(std::span<const FAssetGuid> Guids)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		MAHO_LOG_ERROR("Asset", "RequestLoadBatchAsync before Initialize()");
		return {};
	}
	if (Guids.empty())
	{
		return {};
	}

	// A batch is the SAME pinning machinery as a closure request with one difference: the caller already
	// knows its working set, so this is a FLAT list -- no dependency walk, no registry round trip for the
	// ordering. Duplicates are dropped here (the caller's order is preserved, which is what makes the
	// publish order deterministic) and the counters record what was asked for before de-duplication.
	std::vector<FAssetGuid>                           Order;
	std::unordered_set<FAssetGuid, FAssetGuidHasher>  Visited;
	Order.reserve(Guids.size());
	for (const FAssetGuid& Guid : Guids)
	{
		if (Guid.IsValid() && Visited.insert(Guid).second)
		{
			Order.push_back(Guid);
		}
	}
	if (Order.empty())
	{
		return {};
	}

	BatchRequestCount.fetch_add(1, std::memory_order_relaxed);
	BatchAssetCount.fetch_add(static_cast<std::uint64_t>(Guids.size()), std::memory_order_relaxed);
	MAHO_LOG_INFO("Asset", "batch request: {} guid(s) offered, {} unique asset(s) to import",
		Guids.size(), Order.size());

	return OpenStreamingRequest(std::move(Order));
}

FAssetRequestProgress FAssetModule::GetRequestProgress(FAssetRequestHandle Handle) const noexcept
{
	FAssetRequestProgress Progress;
	if (!Handle.IsValid())
	{
		return Progress;
	}

	std::lock_guard Lock(Mutex);
	const auto      Existing = Requests.find(Handle.Id);
	if (Existing == Requests.end())
	{
		return Progress;
	}

	const FAssetRequest& Request = Existing->second;
	Progress.TotalCount          = static_cast<std::uint32_t>(Request.Handles.size())
		+ Request.PendingFailed;
	Progress.FailedCount = Request.PendingFailed;

	for (const FAssetHandle& AssetHandle : Request.Handles)
	{
		if (!AssetHandle.IsValid() || AssetHandle.Index >= Slots.size()
			|| Slots[AssetHandle.Index].Generation != AssetHandle.Generation)
		{
			++Progress.FailedCount; // released behind the request's back: it can never become Ready
			continue;
		}
		switch (Slots[AssetHandle.Index].State)
		{
		case EAssetLoadState::Ready:
			++Progress.ReadyCount;
			break;
		case EAssetLoadState::Failed:
			++Progress.FailedCount;
			break;
		case EAssetLoadState::Invalid:
		case EAssetLoadState::Loading:
		default:
			break;
		}
	}

	Progress.bComplete  = Progress.TotalCount > 0
		&& (Progress.ReadyCount + Progress.FailedCount == Progress.TotalCount);
	Progress.bSucceeded = Progress.bComplete && Progress.FailedCount == 0;
	return Progress;
}

bool FAssetModule::GetRequestHandles(FAssetRequestHandle Handle,
	std::vector<FAssetHandle>& OutHandles) const
{
	OutHandles.clear();
	if (!Handle.IsValid())
	{
		return false;
	}

	std::lock_guard Lock(Mutex);
	const auto      Existing = Requests.find(Handle.Id);
	if (Existing == Requests.end())
	{
		return false;
	}
	OutHandles = Existing->second.Handles;
	return true;
}

FAssetHandle FAssetModule::ResolveGuidHandle(FAssetGuid Guid) const noexcept
{
	if (!Guid.IsValid())
	{
		return {};
	}

	std::lock_guard Lock(Mutex);
	const auto      Existing = GuidToHandle.find(Guid);
	if (Existing == GuidToHandle.end())
	{
		return {};
	}
	const FAssetHandle Handle = Existing->second;
	if (Handle.Index >= Slots.size() || Slots[Handle.Index].Generation != Handle.Generation
		|| Slots[Handle.Index].State == EAssetLoadState::Invalid)
	{
		return {};
	}
	return Handle;
}

bool FAssetModule::ReleaseLoadRequest(FAssetRequestHandle Handle)
{
	if (!Handle.IsValid())
	{
		return false;
	}

	std::vector<FAssetHandle> Handles;
	{
		std::lock_guard Lock(Mutex);
		const auto      Existing = Requests.find(Handle.Id);
		if (Existing == Requests.end())
		{
			return false;
		}
		Handles = std::move(Existing->second.Handles);
		Requests.erase(Existing);
	}

	// One `ReleaseRef` per pinned handle, OUTSIDE the lock: an asset whose count reaches zero unloads
	// itself here, while an asset another live request still shares simply keeps its remaining pin.
	for (const FAssetHandle AssetHandle : Handles)
	{
		(void)ReleaseRef(AssetHandle);
	}
	return true;
}

std::size_t FAssetModule::GetActiveRequestCount() const noexcept
{
	std::lock_guard Lock(Mutex);
	return Requests.size();
}

// ── Hot reload ─────────────────────────────────────────────────────────────────────────

bool FAssetModule::ReloadAssetAsync(FAssetHandle Handle)
{
	if (!bInitialized.load(std::memory_order_acquire))
	{
		return false;
	}

	FAssetSlot                      Snapshot;
	std::shared_ptr<FAssetDecodeFn> Decode;
	{
		std::lock_guard Lock(Mutex);
		if (!Handle.IsValid() || Handle.Index >= Slots.size())
		{
			return false;
		}
		const FAssetSlot& Slot = Slots[Handle.Index];
		if (Slot.Generation != Handle.Generation)
		{
			return false;
		}
		const bool bPacked = IsPackPath(Slot.Path);
		if (Slot.Path.empty() || (!bPacked && !IsVirtualPath(Slot.Path) && HasScheme(Slot.Path)))
		{
			// A procedural / in-memory asset has no file behind it: "reload" would be a no-op that
			// silently reported success, which is worse than an honest refusal. A `'/'`-rooted path is
			// backed by the VFS (a packaged asset reloads like a loose one) and an `mpack://` path is
			// backed by a mounted container, which a re-mount (or a patched container) can change.
			return false;
		}
		Snapshot = Slot;
		Decode   = Slot.DecodeFn;
	}

	if (Decode == nullptr)
	{
		// A slot imported before the runtime codec registry existed (or registered by a caller that did
		// not keep a closure): fall back to the registered codec of its type name.
		FAssetTypeDesc Unused;
		(void)ResolveAssetType(Snapshot.TypeName, Unused, Decode);
	}
	if (Decode == nullptr)
	{
		return false;
	}

	// The slot remembers WHERE it came from: a virtual path is re-read through the VFS (so a patched
	// `.mpak` on a higher-priority mount is what the reload actually sees), a physical one through the OS,
	// and an `mpack://` path through the container it was mounted from.
	const bool                bPacked = IsPackPath(Snapshot.Path);
	IVirtualFileSystem* const Vfs     = (!bPacked && IsVirtualPath(Snapshot.Path)) ? GetVFS() : nullptr;
	const bool                bViaVfs = (Vfs != nullptr);
	const std::filesystem::path Physical = (bPacked || bViaVfs) ? std::filesystem::path{}
															   : PathFromUtf8(Snapshot.Path);
	const std::string Source     = Snapshot.Path;
	const std::uint64_t Sequence = NextWorkSequence.fetch_add(1, std::memory_order_relaxed);

	// Nothing is cleared here on purpose: the OLD payload keeps answering `Get<T>` until the new bytes
	// are decoded, so a hot reload never opens a frame in which the asset looks released.
	AssetIO.Post([this, Handle, Physical, Source, bViaVfs, Vfs, Decode, Sequence]() mutable
	{
		FDecodeJob Job;
		Job.Sequence    = Sequence;
		Job.Handle      = Handle;
		Job.bIsReload   = true;
		Job.Decode      = std::move(Decode);
		Job.SourceName  = Source;

		if (IsPackPath(Source))
		{
			// Re-RESOLVE instead of reusing the slot's entry: a reload after a re-mount must observe the
			// container that provides the identity NOW, and a missing container must be a `Failed`
			// completion (the old payload stays) rather than a stale read.
			std::string ContainerPath;
			FAssetGuid  Guid;
			if (ParsePackAssetPath(Source, ContainerPath, Guid))
			{
				std::shared_ptr<const FMountedContainer> Container;
				std::uint32_t                            EntryIndex = 0;
				if (ResolvePackEntry(ContainerPath, Guid, Container, EntryIndex))
				{
					Job.Container  = std::move(Container);
					Job.EntryIndex = EntryIndex;
				}
			}
		}
		else
		{
			std::vector<std::byte> Bytes;
			if (ReadSourceBytes(Source, bViaVfs, Vfs, Bytes))
			{
				Job.Bytes = std::move(Bytes);
			}
		}
		SubmitDecode(std::move(Job));
	});

	return true;
}

// ── Lifecycle event ring ────────────────────────────────────────────────────────────────

void FAssetModule::EmitLifecycleEvent(FAssetHandle Handle, const FAssetSlot& Slot,
	EAssetLifecycleEventType Type)
{
	FAssetLifecycleEvent Event;
	Event.Type     = Type;
	Event.Handle   = Handle;
	Event.Guid     = Slot.Guid;
	Event.TypeId   = Slot.TypeId;
	Event.TypeName = Slot.TypeName;

	// Lock order is `Mutex` -> `EventMutex`, and the reader takes `EventMutex` only, so this can never
	// deadlock against a consumer draining the ring from another thread.
	std::lock_guard Lock(EventMutex);
	Event.Sequence       = ++LastEventSequence;
	EventRing[EventHead] = std::move(Event);
	EventHead            = (EventHead + 1) % KLifecycleRingCapacity;
	if (EventCount < KLifecycleRingCapacity)
	{
		++EventCount;
	}
}

void FAssetModule::ReadLifecycleEvents(std::uint64_t& InOutCursor,
	std::vector<FAssetLifecycleEvent>& OutEvents) const
{
	OutEvents.clear();

	std::lock_guard Lock(EventMutex);
	if (LastEventSequence == 0 || EventCount == 0)
	{
		return;
	}

	// The oldest event still retained. A consumer whose cursor fell behind it resumes THERE: replaying
	// from the beginning would double-deliver loads it already acted on.
	const std::uint64_t Oldest = (EventCount < KLifecycleRingCapacity)
		? 1u
		: (LastEventSequence - static_cast<std::uint64_t>(EventCount) + 1u);

	const std::uint64_t Start = (InOutCursor >= Oldest) ? (InOutCursor + 1u) : Oldest;
	if (Start > LastEventSequence)
	{
		return;
	}

	OutEvents.reserve(static_cast<std::size_t>(LastEventSequence - Start) + 1u);
	for (std::uint64_t Sequence = Start; Sequence <= LastEventSequence; ++Sequence)
	{
		const std::size_t Index = static_cast<std::size_t>((Sequence - 1u) % KLifecycleRingCapacity);
		OutEvents.push_back(EventRing[Index]);
	}
	InOutCursor = LastEventSequence;
}

} // namespace Maho

static constexpr const char* KAssetDependencies[] = { "Paths", "Name", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::FAssetModule, "Asset", KAssetDependencies)