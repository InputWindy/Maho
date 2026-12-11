/// @file
/// @brief Generic, type-erased asynchronous asset contract of the `Asset.dll` plugin: the value handles
///        (`FAssetHandle` / `FAssetExportHandle` / `FAssetRequestHandle`), the catalog snapshot
///        (`FAssetInfo`), the lifecycle event ring (`FAssetLifecycleEvent`), the `TAssetCodec<TAsset>`
///        extension point and the pure-CPU `IAssetService` ABI.
///
/// Design red lines:
///   - **Pure mechanism, zero GPU, zero format.** Nothing here names an RHI, Render or Math type, and
///     nothing here knows PNG / JPG / OBJ / a texture or a mesh: `Asset.dll` reads bytes, hands them to
///     a caller-supplied codec and owns the decoded object. Every CONCRETE asset type (and its byte
///     codecs) lives in a project-side plugin (`Plugins/Foundation/StandardAssets`), so this
///     layer is installable in any project -- or in a window-less, Vulkan-less CLI process -- without
///     dragging a single format dependency along. The layering (`Asset -> Core`, `StandardAssets ->
///     Asset + Math`) is one-way and verified with `dumpbin /DEPENDENTS`: no `RHI.dll` / `Render.dll` /
///     `vulkan-1.dll` / `Math` ever appears in `Asset.dll`'s import table.
///   - **A central manager, not a library.** `Asset.dll` is the Hub of a Hub-and-Spoke asset model
///     (M4 Step 4.4): it owns the RUNTIME codec registry (`RegisterAssetType<T>`), the dependency-closure
///     streaming request (`RequestLoadAsync`, breadth-first with a VISITED set so a cyclic `.masset`
///     graph terminates), reference counting with automatic unload (`AddRef` / `ReleaseRef`), hot reload
///     (`ReloadAssetAsync`), and a multi-consumer lifecycle event ring (`ReadLifecycleEvents`, each
///     consumer owns its cursor -- zero `Delegate`, zero event stealing). Downstream "spokes"
///     (`StandardAssets`, `RenderKit`, `GameWorld`) therefore REACT to it instead of driving it:
///     the kit frees a GPU texture on `Unloading` and rebuilds it on `Reloaded`, and the project world
///     instantiates a prefab straight out of a resident package (`SpawnPrefabByGuid`).
///   - **Open type set.** `TAssetCodec<TAsset>` is the extension point: a business or third-party
///     plugin specializes it for its OWN asset type and gets asynchronous import AND export for it
///     without editing a single line of `Asset.dll`. The standard texture / mesh / material / prefab
///     codecs ship in `<StandardAssets/StandardAssets.h>` (a separate, project-side DLL); a
///     project-defined type is proven end to end by `MahoSandbox`'s
///     `TestGenericAssetPluginStandalone` (async import / export) and `TestAssetManagerHub`
///     (runtime registration + streaming closure + hot reload).
///   - **Type erased at the ABI, typed at the call site.** The payload crosses this boundary as
///     `std::shared_ptr<const void>`: the caller's module builds it (`std::make_shared<TAsset>`), so
///     the control block -- and therefore the deleting destructor -- stays in the module that created
///     it. There is no `delete` on a foreign pointer anywhere, and no `MAHO_*_API` class contract.
///   - **The IO never blocks a frame.** File bytes are read and decoded on this plugin's own
///     `FThreadedServer("AssetIO")` thread; the result is published through a
///     `TMailbox<FCompletedImport>` and turned into a catalog state by `PumpCompleted` at a
///     frame-safe point. `WaitForAll` is the barrier for automation / teardown.
///   - **Zero third-party headers.** `stb_image.h` / `stb_image_write.h` and the `.obj` parser live in
///     the project-side `StandardAssets` plugin, so this header stays a pure interface:
///     `Asset.Interfaces` carries include paths only and no consumer ever links `Asset.dll`.
///   - **UE-style unified native container.** `<Asset/AssetContainer.h>` defines the `.masset`
///     header (`MAST` magic + `FAssetGuid` + type name + dependency edges). `ScanContentRoot` indexes
///     a content root by reading those headers only, and `ImportByGuidAsync<T>` loads an asset by its
///     STABLE identity rather than by a path -- so moving a `.masset` file (or re-importing a DCC
///     file into the same folder) keeps every existing reference valid.
///
/// @warning **Unload order is the payload's lifetime.** A payload is owned by a
///          `std::shared_ptr<const void>` whose deleter was instantiated in the module that called
///          `RegisterAsset<TAsset>` / whose `DecodeFn` produced it. A module that registers a custom
///          `TAsset` (or holds a `std::shared_ptr<const TAsset>` obtained from `Get<TAsset>`) MUST
///          `ReleaseAsset` / `ReleasePayload` (and drop its own `shared_ptr`s) BEFORE that module is
///          unloaded -- otherwise the control block's deleter points into an unmapped image and the
///          failure is a silent `0xC0000005` inside a destructor, not a compile error.
///          The same rule applies to a RUNTIME registration: the plugin that called
///          `RegisterAssetTypeRaw` owns the hosted closure's code and must `UnregisterAssetType` before
///          it unloads (`StandardAssets::Shutdown` is the reference implementation).
/// @note The `Unloading` event is published BEFORE the slot is destroyed, so a consumer can key its
///       cache on the `(Index, Generation)` pair it already knows.
#pragma once

#include <Asset/AssetContainer.h>

#include <Core/Base/TypeToken.h>
#include <Core/Base/UniqueFunction.h>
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

/// @brief Lifecycle of one asset slot.
enum class EAssetLoadState : std::uint8_t
{
	Invalid = 0, ///< released / never used (a stale handle is indistinguishable by design)
	Loading = 1, ///< queued on the `AssetIO` thread; no payload exists yet
	Ready   = 2, ///< the payload is published (it may still have to be uploaded, or already be released)
	Failed  = 3, ///< read / decode failed (the slot stays queryable for diagnostics)
};

/// @brief Lifecycle of one asynchronous export.
enum class EAssetExportState : std::uint8_t
{
	Invalid   = 0, ///< unknown id (or the service has been shut down)
	Pending   = 1, ///< queued on the `AssetIO` thread; the file may not exist yet
	Succeeded = 2, ///< the bytes were written to the destination path
	Failed    = 3, ///< the destination directory / file could not be created
};

/// @brief Generational asset handle (`Generation == 0` means invalid).
///
/// Releasing an asset bumps its slot generation, so a stale copy becomes inert instead of silently
/// pointing at whatever asset reuses that slot next.
struct FAssetHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FAssetHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FAssetHandle&) const noexcept = default;
};

/// @brief Identity of one asynchronous export (`Id == 0` means invalid).
struct FAssetExportHandle
{
	std::uint64_t Id = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }
	[[nodiscard]] constexpr bool operator==(const FAssetExportHandle&) const noexcept = default;
};

/// @brief Identity of one streaming DEPENDENCY-CLOSURE request (`Id == 0` means invalid).
///
/// A request is the UE `FStreamableHandle` / Unity Addressables handle of this layer: it owns one
/// reference-counted pin per asset in the transitive closure of its root guids, so the whole graph
/// stays resident exactly as long as the request does. Releasing it drops those pins one by one, and
/// any asset that no OTHER request still shares falls to `RefCount == 0` and unloads itself.
struct FAssetRequestHandle
{
	std::uint64_t Id = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }
	[[nodiscard]] constexpr bool operator==(const FAssetRequestHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FAssetRequestHandle&) const noexcept = default;
};

/// @brief Real-time progress snapshot of one streaming request (pure value, no pointers).
struct FAssetRequestProgress
{
	std::uint32_t TotalCount  = 0;     ///< assets in the dependency closure (roots + every transitive dependency)
	std::uint32_t ReadyCount  = 0;     ///< how many of them are `Ready` right now
	std::uint32_t FailedCount = 0;     ///< not indexable / no registered codec / the decode failed
	bool          bComplete   = false; ///< `ReadyCount + FailedCount == TotalCount`
	bool          bSucceeded  = false; ///< `bComplete && FailedCount == 0 && TotalCount > 0`
};

/// @brief The type identity of an asset: a process-unique token plus a readable spelling.
///
/// The token is `TypeToken<TAsset>()` (interned in `MahoCore.dll`), which is why two modules that name
/// the same C++ type agree on the exact same pointer without RTTI and across DLL boundaries.
struct FAssetTypeDesc
{
	const void*      TypeId = nullptr; ///< `Maho::TypeToken<TAsset>()`
	std::string_view TypeName;         ///< `Maho::TypeSpelling<TAsset>()`
};

/// @brief Builds the `FAssetTypeDesc` of `TAsset`.
template <typename TAsset>
[[nodiscard]] inline FAssetTypeDesc MakeAssetTypeDesc() noexcept
{
	return FAssetTypeDesc{ TypeToken<TAsset>(), TypeSpelling<TAsset>() };
}

/// @brief Generic codec: specialize it for ANY asset type to plug that type into the asynchronous
///        import / export pipeline -- no change to `Asset.dll` is ever needed.
///
/// Minimum contract (a type that is only ever imported / registered):
/// @code
/// template <> struct Maho::TAssetCodec<FMyAsset>
/// {
///     static bool Decode(std::span<const std::byte> Bytes, FMyAsset& Out);
/// };
/// @endcode
/// Optional export contract (a type that `ExportAsync<T>` may write):
/// @code
///     static bool Encode(const FMyAsset& Asset, std::vector<std::byte>& Out);
/// @endcode
/// `Decode` runs on the `AssetIO` thread (never on a frame thread) and must return `false` for
/// malformed bytes instead of throwing. `Encode` runs on the CALLING thread inside `ExportAsync<T>`,
/// because it serializes a value the caller still owns; the actual file write is asynchronous.
template <typename TAsset>
struct TAssetCodec;

/// @brief Immutable status snapshot of one asset slot (`ListAssets` returns these by value).
struct FAssetInfo
{
	FAssetHandle    Handle{};
	const void*     TypeId      = nullptr; ///< `TypeToken<TAsset>()` of the slot, `nullptr` if unknown
	std::string     TypeName;              ///< `TypeSpelling<TAsset>()` of the slot
	EAssetLoadState State       = EAssetLoadState::Invalid;
	std::string     Path;                  ///< the canonical key (resolved physical path / `procedural://<name>`)
	bool            bHasPayload = false;   ///< `false` once `ReleasePayload` dropped the CPU bulk
	std::uint64_t   SourceBytes = 0;       ///< size of the imported file (0 for a registered / procedural asset)
	FAssetGuid      Guid{};                ///< the stable `.masset` identity, `{}` when the slot has none
	std::uint32_t   RefCount    = 0;       ///< how many streaming pins (`FAssetRequestHandle`) hold it alive
};

/// @brief What happened to one asset slot, in the order it happened.
///
/// This is the Hub's ONLY downstream notification channel (zero `Delegate`, zero callback registration):
/// a consumer keeps its own cursor and reads the ring, so `RenderKit`, a future `Audio` mixer and the
/// editor can all observe the same lifetime without stealing events from each other.
enum class EAssetLifecycleEventType : std::uint8_t
{
	Loaded    = 0, ///< first entry into `Ready`
	Reloaded  = 1, ///< `ReloadAssetAsync` finished: the payload was replaced, the handle was NOT
	Unloading = 2, ///< the slot is about to be destroyed: a downstream mirror MUST free its hardware object
	Failed    = 3, ///< the file could not be read, or the codec rejected the bytes
};

/// @brief One entry of the lifecycle event ring.
///
/// The ring is fixed-capacity and every event carries a process-monotonic `Sequence` (`> 0`), so a
/// cursor is simply "the last sequence this consumer has consumed". A consumer that lags further than
/// the ring's capacity resumes at the OLDEST retained event instead of replaying garbage.
struct FAssetLifecycleEvent
{
	std::uint64_t            Sequence = 0; ///< global monotonically increasing sequence number (`> 0`)
	EAssetLifecycleEventType Type     = EAssetLifecycleEventType::Loaded;
	FAssetHandle             Handle{};    ///< the slot this event is about (already invalid for `Unloading`)
	FAssetGuid               Guid{};      ///< the `.masset` identity when the slot had one
	const void*              TypeId   = nullptr;
	std::string              TypeName;
};

/// @brief One entry of the content-root registry: the `.masset` header, indexed by identity.
///
/// The registry is a PATH -> IDENTITY index, not a payload cache: it is filled by
/// `ScanContentRoot` (header-only reads) and by every `.masset` export, and it is what makes
/// "load this asset by GUID" independent of where the file currently sits.
struct FAssetRegistryEntry
{
	FAssetGuid              Guid{};
	std::string             TypeName;     ///< `TAssetCodec<TAsset>::KTypeName` from the container header
	std::string             PhysicalPath; ///< absolute, canonical (`/` separators) path of the `.masset`
	std::string             VirtualPath;  ///< path relative to the scanned content root (`SM_Body.masset`)
	std::vector<FAssetGuid> Dependencies; ///< the container header's dependency edges
};

/// @brief Live counters of the block-compressed container path and the decode worker pool.
///
/// This is the observable that turns "the streaming loader is fast" into a number: how much content was
/// served out of a mounted `.mpack` instead of one `open/read/close` per asset, how many 64 KiB blocks
/// were decompressed (and integrity-checked), and what the block compression actually saved. It is a
/// pure value snapshot -- never a pointer -- so a consumer may format it, log it or hand it to a HUD
/// without a lifetime question.
struct FAssetIoStats
{
	std::uint64_t MountedContainerCount  = 0; ///< `.mpack` containers currently mounted
	std::uint64_t ContainerHitCount      = 0; ///< asset loads served entirely out of a mounted container
	std::uint64_t ContainerMissCount     = 0; ///< container reads a verified block check REFUSED (corrupt)
	std::uint64_t DecompressedChunkCount = 0; ///< blocks decompressed (and verified) so far
	std::uint64_t EncodedBytesRead       = 0; ///< STORED bytes those blocks occupied (the compression win)
	std::uint64_t RawBytesProduced       = 0; ///< DECODED bytes those blocks produced
	std::uint64_t BatchRequestCount      = 0; ///< `RequestLoadBatchAsync` calls accepted
	std::uint64_t BatchAssetCount        = 0; ///< assets those calls asked for (before de-duplication)
	std::uint32_t DecodeWorkerCount      = 0; ///< concurrent decode workers the pool runs
	std::uint32_t PeakConcurrentDecodes  = 0; ///< high-water mark of simultaneously decoding workers

	/// @brief `1 - EncodedBytesRead / RawBytesProduced` (`0.0` before anything was decompressed).
	[[nodiscard]] double GetCompressionSavingRatio() const noexcept
	{
		if (RawBytesProduced == 0)
		{
			return 0.0;
		}
		return 1.0 - static_cast<double>(EncodedBytesRead) / static_cast<double>(RawBytesProduced);
	}
};

/// @brief The asynchronous, pure-CPU asset service (implemented by the anonymous `Asset.dll` plugin).
///
/// Every non-template member is a plain virtual: no template, no GPU type, no third-party type crosses
/// the module boundary. The C++20 template sugar at the bottom is pure inline code compiled into the
/// CALLER, built on those virtuals.
class IAssetService
{
public:
	/// @brief A codec invocation queued for the `AssetIO` thread.
	///
	/// It receives the file's raw bytes and returns the finished payload, or `nullptr` when the bytes
	/// are not a valid asset of the requested type. The returned `shared_ptr<const void>` was built by
	/// the module that supplied the closure, so its deleter lives there too.
	using FAssetDecodeFn = TUniqueFunction<std::shared_ptr<const void>(std::span<const std::byte>)>;

	virtual ~IAssetService() = default;

	// ── Lifetime ──────────────────────────────────────────────────────────────────────────

	/// @brief Starts the `AssetIO` thread. Idempotent.
	virtual bool Initialize() = 0;

	/// @brief Drains every pending import / export, releases every payload and stops the IO thread.
	virtual void Shutdown() = 0;

	// ── Requests (never block; `Loading` / `Pending` until a pump turns them `Ready` / `Succeeded`) ──

	/// @brief Queues an asynchronous import: read the file on `AssetIO`, run `DecodeFn` on its bytes.
	/// @param VirtualOrPhysicalPath An `IPaths` virtual path (`"Project/Textures/A.png"`) or a physical
	///        path; resolution happens here, on the caller's thread.
	/// @param TypeDesc Which asset type the payload will be (part of the idempotency key).
	/// @param DecodeFn Runs on the `AssetIO` thread; `nullptr` result marks the slot `Failed`.
	/// @return A stable handle (also while `Loading`), or `{}` when the service is not initialized or
	///         the path is empty. Idempotent per `(NormalizedPath, TypeId)`: a second request for the
	///         same pair returns the LIVE handle and queues nothing.
	virtual FAssetHandle ImportRawAsync(std::string_view VirtualOrPhysicalPath,
		const FAssetTypeDesc& TypeDesc, FAssetDecodeFn DecodeFn) = 0;

	/// @brief Queues an asynchronous export: create the parent directory and write the bytes.
	/// @param DestinationPath Virtual or physical destination; the parent directories are created.
	/// @param EncodedBytes The finished file image (already encoded by the caller's codec).
	/// @return A polled export id (`GetExportState`), or `{}` when the service is not initialized.
	virtual FAssetExportHandle ExportBytesAsync(std::string_view DestinationPath,
		std::vector<std::byte> EncodedBytes) = 0;

	/// @brief Registers an in-memory / procedural asset synchronously: it is `Ready` on return.
	/// @param VirtualName Stored verbatim as the slot's path (`"procedural://Checker"` reads well).
	/// @param TypeDesc    Which asset type the payload is (part of the idempotency key).
	/// @param Payload     The type-erased value; a repeated registration of the same
	///                    `(name, TypeId)` REPLACES the payload in place and keeps the handle.
	/// @return A `Ready` handle, or `{}` for a null payload / an uninitialized service.
	virtual FAssetHandle RegisterAssetRaw(std::string_view VirtualName,
		const FAssetTypeDesc& TypeDesc, std::shared_ptr<const void> Payload) = 0;

	// ── Runtime type-codec registry (the Hub's open type set) ──────────────────────────────
	//
	// Before this registry existed, a `.masset` could only be loaded by a caller that named the C++ type
	// at the call site (`ImportByGuidAsync<T>`), which means a streaming request -- which only has a guid
	// and a type NAME from the container header -- could not load anything. Registering the codec makes
	// the byte-to-payload decision a RUNTIME value, which is what turns `Asset.dll` from a library into a
	// central manager: `RequestLoadAsync` looks the type name up here and drives the whole closure itself.

	/// @brief Registers (or refuses) a runtime byte codec under `TypeName`.
	/// @param TypeName The key a `.masset` header's `TypeName` must match (normally `KTypeName`).
	/// @param TypeDesc The type identity the decoded payload will carry (`MakeAssetTypeDesc<T>()`).
	/// @param DecodeFn Runs on the `AssetIO` thread; `nullptr` marks the slot `Failed`.
	/// @return `false` for an empty name / null type id / empty closure, or when the name is taken.
	/// @note The closure is hosted in a `shared_ptr` internally, so the SAME registration can be handed
	///       to any number of `AssetIO` tasks (and to `ReloadAssetAsync`) without being moved away.
	virtual bool RegisterAssetTypeRaw(std::string_view TypeName, const FAssetTypeDesc& TypeDesc,
		FAssetDecodeFn DecodeFn) = 0;

	/// @brief Removes a registered codec (`false` when no such name is registered).
	/// @warning The owning module MUST call this before it unloads: the hosted closure's code (and its
	///          destructor) lives in the registering module, so a leftover registration would be a
	///          dangling code pointer, not a leak.
	virtual bool UnregisterAssetType(std::string_view TypeName) = 0;

	/// @brief Number of currently registered codecs (a registration-regression observable).
	[[nodiscard]] virtual std::size_t GetRegisteredAssetTypeCount() const noexcept = 0;

	// ── Reference counting (the Hub's automatic unload) ────────────────────────────────────

	/// @brief Pins a live slot (`++RefCount`) and returns the new count (`0` for a stale handle).
	virtual std::uint32_t AddRef(FAssetHandle Handle) = 0;

	/// @brief Drops one pin (`--RefCount`) and returns the new count (`0` for a stale handle).
	///
	/// **When the count falls from `1` to `0` the slot destroys itself**: its payload is released, the
	/// handle's generation is bumped and an `Unloading` event is published, so every downstream mirror
	/// learns to free its GPU object in the same frame. This is what makes "the last consumer let go"
	/// equal "the asset is gone" without a single explicit unload call.
	virtual std::uint32_t ReleaseRef(FAssetHandle Handle) = 0;

	/// @brief Current pin count of a live slot (`0` for a stale handle or an unpinned asset).
	[[nodiscard]] virtual std::uint32_t GetRefCount(FAssetHandle Handle) const noexcept = 0;

	// ── Streaming dependency-closure requests ──────────────────────────────────────────────

	/// @brief Loads the transitive dependency closure of `RootGuids` as ONE reference-counted package.
	///
	/// The closure is discovered breadth-first from the content-root registry's dependency edges with a
	/// `visited` set, so a cyclic `.masset` graph (`A -> B -> A`) terminates instead of hanging the IO
	/// thread. Every asset in the closure is imported through the RUNTIME codec registry (no C++ type is
	/// named here) and pinned with `AddRef`.
	/// @return A live request handle; `{}` for an empty / uninitialized service or an empty root list.
	virtual FAssetRequestHandle RequestLoadAsync(std::span<const FAssetGuid> RootGuids) = 0;

	/// @brief Progress of one request (safe to poll every frame; `{}` for an unknown request).
	[[nodiscard]] virtual FAssetRequestProgress GetRequestProgress(
		FAssetRequestHandle Request) const noexcept = 0;

	/// @brief The handles the request currently pins, in closure order (`false` for an unknown request).
	[[nodiscard]] virtual bool GetRequestHandles(FAssetRequestHandle Request,
		std::vector<FAssetHandle>& OutHandles) const = 0;

	/// @brief The LIVE handle of a `.masset` identity, or `{}` when it is not currently resident.
	///
	/// This is the O(1) answer a downstream consumer asks BEFORE it falls back to a guid-addressed
	/// import: "is this asset already part of a streaming package I can reuse?".
	[[nodiscard]] virtual FAssetHandle ResolveGuidHandle(FAssetGuid Guid) const noexcept = 0;

	/// @brief Releases the request: drops one pin per closure asset (see `ReleaseRef`).
	/// @return `false` for an unknown request (never a double release of the same pins).
	virtual bool ReleaseLoadRequest(FAssetRequestHandle Request) = 0;

	/// @brief Number of requests that have not been released yet.
	[[nodiscard]] virtual std::size_t GetActiveRequestCount() const noexcept = 0;

	// ── Hot reload ────────────────────────────────────────────────────────────────────────

	/// @brief Re-reads and re-decodes a DISK-BACKED asset IN PLACE.
	///
	/// Only a slot with a real file behind it can be reloaded (a `procedural://` slot has none). The old
	/// payload stays readable until the new one is published, so a frame never observes an empty slot;
	/// on publication the payload is swapped, `Index`/`Generation`/`RefCount` are untouched and a
	/// `Reloaded` event tells every mirror to rebuild its GPU object.
	/// @return `false` for a stale handle, a scheme-named asset, or a slot with no codec at all.
	virtual bool ReloadAssetAsync(FAssetHandle Handle) = 0;

	// ── Lifecycle event ring (multi-consumer, zero `Delegate`) ────────────────────────────

	/// @brief Drains every event AFTER `InOutCursor` into `OutEvents` (cleared first) and advances it.
	///
	/// The ring is fixed capacity with a monotonically increasing sequence per event, and the CURSOR
	/// belongs to the caller: two consumers each keep their own `std::uint64_t` and both see the same
	/// events in the same order -- reading never consumes on anyone else's behalf. A consumer that
	/// outran the ring resumes at the oldest retained event.
	/// @param InOutCursor In: the last sequence this consumer saw (`0` == nothing yet).
	/// @param OutEvents   Cleared, then filled with every retained event whose sequence is newer.
	virtual void ReadLifecycleEvents(std::uint64_t& InOutCursor,
		std::vector<FAssetLifecycleEvent>& OutEvents) const = 0;

	// ── Frame-safe point ──────────────────────────────────────────────────────────────────

	/// @brief Drains the completion mailboxes and publishes the new states (call once per frame).
	/// @param OutNewlyReady Optional sink: every handle that turned `Ready` during THIS pump is
	///        appended to it, which is how a streaming consumer reacts exactly once per asset.
	virtual void PumpCompleted(std::vector<FAssetHandle>* OutNewlyReady = nullptr) = 0;

	/// @brief Blocks until every queued import AND export finished, then pumps once.
	virtual void WaitForAll() = 0;

	// ── Payload lifetime ──────────────────────────────────────────────────────────────────

	/// @brief Drops the CPU payload of a READY asset (the GPU-mirror consumer calls this).
	///
	/// The slot, its path, its type and its generation stay valid -- `bHasPayload` becomes `false` and
	/// `Get<TAsset>` returns `nullptr` afterwards -- so a catalog / inspector keeps showing the asset
	/// while the pixel or vertex bulk is gone. This is what makes a 4K texture cost GPU memory only.
	/// @return `false` for a stale handle or when this slot holds no payload any more.
	virtual bool ReleasePayload(FAssetHandle Handle) = 0;

	/// @brief Destroys the slot and bumps its generation, invalidating the handle (`false` if stale).
	virtual bool ReleaseAsset(FAssetHandle Handle) = 0;

	// ── Queries ───────────────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual EAssetLoadState   GetState(FAssetHandle Handle) const noexcept = 0;
	[[nodiscard]] virtual EAssetExportState GetExportState(FAssetExportHandle Handle) const noexcept = 0;

	/// @brief `TypeToken<T>()` of the slot, or `nullptr` for a stale handle.
	[[nodiscard]] virtual const void* GetTypeId(FAssetHandle Handle) const noexcept = 0;

	/// @brief The type-erased payload, but ONLY for a `Ready` slot of exactly `ExpectedTypeId`.
	///
	/// This is the one place a foreign `shared_ptr` is handed out. It stays valid even if the asset is
	/// released afterwards (the caller keeps a reference), which is why the holder's unload order -- see
	/// the file-level `@warning` -- is the caller's contract.
	/// @param Handle           The asset to resolve.
	/// @param ExpectedTypeId   `TypeToken<TAsset>()`; a mismatch returns `nullptr` (never a cast).
	[[nodiscard]] virtual std::shared_ptr<const void> GetPayloadRaw(FAssetHandle Handle,
		const void* ExpectedTypeId) const noexcept = 0;

	/// @brief The LIVE handle of `(resolved path, TypeId)`, or `{}` (`Find<TAsset>` is the sugar).
	[[nodiscard]] virtual FAssetHandle FindByPath(std::string_view VirtualOrPhysicalPath,
		const void* TypeId) const = 0;

	/// @brief A status snapshot of every LIVE slot, in creation order (diagnostics / UI).
	[[nodiscard]] virtual std::vector<FAssetInfo> ListAssets() const = 0;

	/// @brief Number of live slots (`ReleaseAsset` decrements it).
	[[nodiscard]] virtual std::size_t GetAssetCount() const noexcept = 0;

	// ── Content-root registry (`.masset` identity index) ───────────────────────────────────

	/// @brief Recursively scans `*.masset` under a directory, reading ONLY the container header.
	///
	/// Every file found is inserted into (or refreshed in) the registry, keyed by its `FAssetGuid`.
	/// Re-scanning after a move updates the physical path of the SAME identity, which is what keeps
	/// guid-addressed loads working across a content-root relocation.
	/// @param VirtualOrPhysicalDir An `IPaths` virtual path or a physical directory.
	/// @return The number of `.masset` files that were parsed successfully (0 for a missing dir).
	virtual std::size_t ScanContentRoot(std::string_view VirtualOrPhysicalDir) = 0;

	/// @brief Looks one identity up in the registry.
	/// @return `false` (leaving `OutEntry` untouched) when the guid is not indexed.
	[[nodiscard]] virtual bool FindRegistryEntry(FAssetGuid Guid, FAssetRegistryEntry& OutEntry) const = 0;

	/// @brief Every indexed entry, optionally filtered by an exact `TypeName` (`{}` == no filter).
	[[nodiscard]] virtual std::vector<FAssetRegistryEntry> ListRegistryEntries(
		std::string_view FilterTypeName = {}) const = 0;

	/// @brief Asynchronously writes a finished `.masset` image (header packed around `PayloadBytes`).
	///
	/// This is the ONE writer every importer uses, and it also refreshes the registry entry.
	/// @return The polled export id, or `{}` when the header is malformed / the service is not ready.
	virtual FAssetExportHandle ExportMassetRawAsync(std::string_view DestinationPath,
		const FMassetHeader& Header, std::vector<std::byte> PayloadBytes) = 0;

	// ── Block-compressed pack containers (UE `IoStore` style: one file, one index, many blocks) ──
	//
	// A `.masset` costs one open/read/close per asset and one full-file read per load. A `.mpack` is ONE
	// container: mounting it reads and validates the image once (header + guid-sorted TOC + block table),
	// after which every load is an O(log N) index lookup plus a verified block decompression out of the
	// resident bytes. Thousands of assets therefore cost one mount and zero per-asset file opens.
	//
	// Every method below is APPENDED, so the vtable of the pre-existing members is untouched.

	/// @brief Mounts one `.mpack` container (virtual path, physical path, or a VFS path).
	///
	/// The whole image is read and validated HERE: magic, version, header FNV-1a 64, the guid-sorted TOC,
	/// block ranges and block offsets. Mounting also publishes every contained identity into the
	/// content-root registry (with an `mpack://<container>/<guid>` source path), which is what makes
	/// `RequestLoadAsync` / `ImportByGuidAsync` work for packed content with no extra API.
	/// @return `false` when the file cannot be read, is not an `.mpack`, or fails validation. Mounting the
	///         same path twice is idempotent and returns `true`.
	virtual bool MountPackContainer(std::string_view VirtualOrPhysicalPath) = 0;

	/// @brief Unmounts a container (and withdraws the identities it published, unless another mount has them).
	/// @return `false` when no container is mounted under that path.
	virtual bool UnmountPackContainer(std::string_view VirtualOrPhysicalPath) = 0;

	/// @brief Imports and pins EVERY guid in ONE batch, decoded across the worker pool.
	///
	/// This is the batch request of a streaming consumer that already knows its whole working set: one
	/// call, N guids, the deduplicated set imported in CALLER ORDER and pinned by ONE request handle
	/// (`GetRequestProgress` polls it, `ReleaseLoadRequest` drops all the pins). Completion order is a
	/// deterministic function of this argument order, never of which worker finished first.
	/// @return A live request handle; `{}` for an empty list / an uninitialized service.
	virtual FAssetRequestHandle RequestLoadBatchAsync(std::span<const FAssetGuid> Guids) = 0;

	/// @brief A snapshot of the container + decode-pool counters (see `FAssetIoStats`).
	[[nodiscard]] virtual FAssetIoStats GetIoStats() const noexcept = 0;

	// ── C++20 template sugar (inline, compiled into the CALLER) ────────────────────────────

	/// @brief Registers `TAssetCodec<TAsset>` as the runtime codec of `TAsset` (its `KTypeName`).
	///
	/// The lambda is built HERE, in the CALLER's module, which is what makes `Asset.dll` generic: it only
	/// ever holds an opaque `shared_ptr<const void>` whose deleting destructor lives where the type lives.
	/// @param OverrideTypeName Registers under a different key (a versioned spelling, a legacy alias).
	template <typename TAsset>
	bool RegisterAssetType(std::string_view OverrideTypeName = {})
	{
		const std::string_view Name = OverrideTypeName.empty()
			? TAssetCodec<TAsset>::KTypeName
			: OverrideTypeName;
		FAssetDecodeFn DecodeFn = [](std::span<const std::byte> Bytes) -> std::shared_ptr<const void>
		{
			auto Object = std::make_shared<TAsset>();
			if (!TAssetCodec<TAsset>::Decode(Bytes, *Object))
			{
				return nullptr;
			}
			return std::shared_ptr<const void>(std::move(Object));
		};
		return RegisterAssetTypeRaw(Name, MakeAssetTypeDesc<TAsset>(), std::move(DecodeFn));
	}

	/// @brief Streaming request for ONE root guid (the common case, and the readable call site).
	FAssetRequestHandle RequestLoadAsync(FAssetGuid RootGuid)
	{
		return RequestLoadAsync(std::span<const FAssetGuid>(&RootGuid, 1));
	}

	/// @brief Asynchronously imports `Path` as a `TAsset` (uses `TAssetCodec<TAsset>::Decode`).
	template <typename TAsset>
	FAssetHandle ImportAsync(std::string_view Path)
	{
		FAssetDecodeFn DecodeFn = [](std::span<const std::byte> Bytes) -> std::shared_ptr<const void>
		{
			auto Object = std::make_shared<TAsset>();
			if (!TAssetCodec<TAsset>::Decode(Bytes, *Object))
			{
				return nullptr;
			}
			return std::shared_ptr<const void>(std::move(Object));
		};
		return ImportRawAsync(Path, MakeAssetTypeDesc<TAsset>(), std::move(DecodeFn));
	}

	/// @brief Asynchronously imports the asset IDENTIFIED BY `Guid` (registry lookup -> `ImportAsync<T>`).
	///
	/// The path is resolved through the registry at call time, so a `.masset` that moved since the
	/// last `ScanContentRoot` must be re-scanned first. The codec then decodes the container's native
	/// payload with ZERO text / PNG parsing.
	/// @return `{}` when the guid is not indexed (or the service is not initialized).
	template <typename TAsset>
	FAssetHandle ImportByGuidAsync(FAssetGuid Guid)
	{
		FAssetRegistryEntry Entry;
		if (!Guid.IsValid() || !FindRegistryEntry(Guid, Entry) || Entry.PhysicalPath.empty())
		{
			return FAssetHandle{};
		}
		return ImportAsync<TAsset>(Entry.PhysicalPath);
	}

	/// @brief Asynchronously exports `Asset` as a `.masset` container carrying `Guid` and `Dependencies`.
	///
	/// Uses the codec's NATIVE payload encoder (`EncodePayload`), not its legacy external-format
	/// encoder: a texture therefore stays raw RGBA8 texels and a `.masset` load is a `memcpy`.
	template <typename TAsset>
	FAssetExportHandle ExportMassetAsync(std::string_view DestinationPath, FAssetGuid Guid,
		std::vector<FAssetGuid> Dependencies, const TAsset& Asset)
	{
		std::vector<std::byte> Payload;
		if (!TAssetCodec<TAsset>::EncodePayload(Asset, Payload) || Payload.empty())
		{
			return FAssetExportHandle{};
		}

		FMassetHeader Header;
		Header.Guid         = Guid.IsValid() ? Guid : MakeDeterministicGuid(DestinationPath);
		Header.TypeName     = std::string(TAssetCodec<TAsset>::KTypeName);
		Header.Dependencies = std::move(Dependencies);
		return ExportMassetRawAsync(DestinationPath, Header, std::move(Payload));
	}

	/// @brief Asynchronously exports `Asset` to `DestinationPath` (uses `TAssetCodec<TAsset>::Encode`).
	/// @return `{}` when the codec rejected the value; the write itself is still asynchronous.
	template <typename TAsset>
	FAssetExportHandle ExportAsync(std::string_view DestinationPath, const TAsset& Asset)
	{
		std::vector<std::byte> Bytes;
		if (!TAssetCodec<TAsset>::Encode(Asset, Bytes) || Bytes.empty())
		{
			return FAssetExportHandle{};
		}
		return ExportBytesAsync(DestinationPath, std::move(Bytes));
	}

	/// @brief Asynchronously exports the payload of `Handle` (typed `TAsset`) to `DestinationPath`.
	template <typename TAsset>
	FAssetExportHandle ExportAsync(std::string_view DestinationPath, FAssetHandle Handle)
	{
		const std::shared_ptr<const TAsset> Payload = Get<TAsset>(Handle);
		if (Payload == nullptr)
		{
			return FAssetExportHandle{};
		}
		return ExportAsync<TAsset>(DestinationPath, *Payload);
	}

	/// @brief Registers an in-memory / procedural `TAsset` synchronously (immediately `Ready`).
	template <typename TAsset>
	FAssetHandle RegisterAsset(std::string_view Name, TAsset Value)
	{
		auto Owned = std::make_shared<TAsset>(std::move(Value));
		return RegisterAssetRaw(Name, MakeAssetTypeDesc<TAsset>(),
			std::shared_ptr<const void>(std::move(Owned)));
	}

	/// @brief The typed payload of `Handle`, or `nullptr` when it is not `Ready`, of another type, or
	///        already released. Never casts: the type token decides.
	template <typename TAsset>
	[[nodiscard]] std::shared_ptr<const TAsset> Get(FAssetHandle Handle) const noexcept
	{
		return std::static_pointer_cast<const TAsset>(GetPayloadRaw(Handle, TypeToken<TAsset>()));
	}

	/// @brief The live handle of `Path` typed `TAsset`, or `{}` (`FindByPath` with the type token).
	template <typename TAsset>
	[[nodiscard]] FAssetHandle Find(std::string_view Path) const
	{
		return FindByPath(Path, TypeToken<TAsset>());
	}
};

/// @brief Anonymous cross-DLL lookup of the asset service (`nullptr` when `Asset` is not installed).
[[nodiscard]] inline IAssetService* GetAssetService() noexcept
{
	return GetService<IAssetService>();
}

} // namespace Maho