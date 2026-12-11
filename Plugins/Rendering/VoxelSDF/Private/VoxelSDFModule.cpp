/// @file
/// @brief Anonymous `VoxelSDF.dll`: the pure-CPU mesh SDF baker, the two-level sparse brick volume and
///        the four-cascade toroidal 3D clipmap with its non-blocking GPU upload.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** `BakeMeshSdf` / `BuildSparseVolume` /
///     `SampleSparseVolume` run in a CLI / server / cook process that has no `RHI` and no asset hub; the
///     module's `Startup` therefore refuses nothing that does not exist, and `Initialize` (the GPU half)
///     is a separate, explicit step the host performs once its device is up.
///   - **The GPU half is one `IRenderFeature` at `Setup`.** The clipmap scrolling bookkeeping happens
///     before every `Scene3D` pass, so a consumer that samples the ring this frame already sees the
///     slices this frame marked. `ReleaseResources` is the renderer's own "the device is about to go
///     away" window, and it is the SAME idempotent teardown `Shutdown` performs -- that is what makes
///     "0 leaked GPU handles" true no matter which of the two runs first.
///   - **Uploads never synchronize.** A sparse volume travels into a persistently mapped `CpuToGpu`
///     staging buffer (a `memcpy`, which `IRHI` does not count) and then into the two 3D textures through
///     the caller's command list (`CopyBufferToTexture`). There is no `WaitIdle`, no transient staging
///     allocation and therefore no `GetBlockingUploadCount()` movement anywhere on this path.
///   - **Persistence is an OPTIONAL downstream, never a dependency.** `<VoxelSDF/VoxelSDFCodec.h>` gives
///     `FMeshSdfAsset` a native `.masset` codec and `Startup` publishes it into the asset Hub when -- and
///     only when -- `Asset.dll` happens to be installed (`GetAssetService()` is a null-safe registry
///     lookup, not a module dependency). `Shutdown` withdraws it in the same run so the hosted closure
///     never outlives this image.
///
/// Wave 0 / W0-2 (the P0 stop-bleed this file implements):
///   - **VX-01 -- the clipmap is INITIALISED, not merely allocated.** Every cascade is filled with `255`
///     (`+MaxDistance`, the empty field) before its handle is ever handed out, and `GetClipmapTexture`
///     is gated on `ClipmapValid[]`. The initial fill is an INIT-time blocking upload (the one place this
///     module is allowed to synchronize, exactly like the terrain / foliage fallback textures); a
///     RUNTIME reset (teleport / voxel-size change) is recorded as a NON-BLOCKING copy pass into the
///     frame's own command list, because a respawn must not stall the device.
///   - **VX-02 -- the torus is anchored, not "whatever the camera was last frame".** The CPU keeps
///     `FullBakeOriginVoxels` + `ScrollOffsetVoxels` and re-anchors (with `bFullRecapture`) whenever one
///     step exceeds half the ring or the voxel size changes; the GLSL in `IVoxelSDF.h` addresses the ring
///     against that anchor with a double `fract`.
///   - **VX-08 -- the staging ring is bound to `(FrameEpoch, Slot)`.** A slot whose recorded copy has not
///     completed on the GPU is never overwritten (`DeferredDrains` is counted and the upload is refused
///     for this frame); the dense-expansion scratch is per-slot; and `FVoxelSdfStats` is accumulated
///     through atomics, so `GetStats()` can be called from any thread.
///   - **Resource teardown goes through `FRHIDeferredDestroyQueue`.** A handle whose last use may still
///     be in flight is retired with the epoch it was submitted in, and only released once
///     `IRHI::IsFrameEpochComplete` says the GPU is done with it.
///
/// Wave 2 / Task W2-1 (VX-04a / VX-05 / VX-06 / VX-09), and what each one changed in THIS file:
///   - **VX-04a / VX-05 -- the brick allocator is O(1).** `FSparseVoxelVolume::AllocateBrick` /
///     `FreeBrick` are now an explicit `FreeSlots` stack plus a high-water mark and an occupancy bitmap
///     (ported from UE 5.6 `DistanceFieldStreaming.cpp:460-489`), so `BuildSparseVolume`'s per-brick
///     allocate / free pair no longer scans the whole `BrickPoolIndex` table. The build therefore stops
///     being `O(Bricks^2)` (`~3.4e10` comparisons at the 64^3 ceiling) and the volume it produces is
///     byte-identical to the old implementation's, because a monotone build assigns slots `0, 1, 2, ...`
///     in both. `BuildSparseVolume` additionally refuses a volume whose allocator shape disagrees with
///     its own brick census (`IsBrickAllocatorConsistent`), which is the assertion that keeps the fast
///     path honest.
///   - **VX-06 -- the bake is BVH-accelerated and parallel.** `MeshSdfBaker.h` is now built on Maho's own
///     `SpatialAccel` (probed anonymously through `GetSpatialAccel()`, zero Embree, zero `.lib`), does a
///     monotone-shrinking-radius nearest-triangle query, votes the sign with UE's 98-direction stratified
///     hemisphere set (the exact winding number stays available as the offline oracle) and fans the tiles
///     out through the HOST's `FTaskSystem` when the caller lends one -- this plugin still owns no thread
///     pool. `BakeMeshSdf` publishes the encoder / sign / mip provenance in its log line and raises ONE
///     throttled diagnostic when a requested `Hemisphere98` vote had to fall back (no `SpatialAccel`
///     installed), so the degradation is never silent.
///   - **VX-09 -- narrow band + mip chain + payload v2.** The band (`MaxDistance = voxelDiag * band`) and
///     the conservative `2x2x2` box-min mip chain live in `IVoxelSDF.h` / `MeshSdfBaker.h`, and this file
///     persists them: `VoxelSDFCodec.h` now writes `.masset` payload version 2 and still reads version 1,
///     so an already-baked asset keeps loading through the same `TAssetCodec` registration below.
#include "MeshSdfBaker.h"
#include "VoxelSDFShaders.h"
#include "VoxelSDFStreaming.h"

#include <Asset/IAsset.h>

#include <Core/Module/Module.h>
#include <Diag/IDiag.h>
#include <Log/ILog.h>
#include <RHI/RHIDeferredDestroy.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <StreamingCore/IStreamingCore.h>
#include <VoxelSDF/IVoxelSDF.h>
#include <VoxelSDF/VoxelSDFCodec.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{

/// @brief How many `CpuToGpu` staging buffers the upload ring owns.
///
/// A ring (not one buffer) because two uploads may be recorded into the same frame's command list: the
/// GPU reads the staging bytes at submit time, so a second upload that reused the same buffer would
/// overwrite the first one's payload before it was ever copied. Four slots cover the deepest recording
/// burst this service can produce (`FramesInFlight` is 2..4 in practice).
constexpr std::size_t KVoxelSdfStagingSlots = 4;

/// @brief The `FMahoDiag` subsystem key every counter / throttled warning of this plugin uses.
constexpr std::string_view KVoxelSdfDiagSubsystem = "VoxelSDF";

/// @brief Diagnostic event ids (the throttle key is `(Subsystem, EventId)`, so they must be unique).
enum : std::uint32_t
{
	KVoxelSdfEventResourceLost   = 1, ///< a 3D texture / staging buffer / clear buffer could not be made
	KVoxelSdfEventClipmapGate    = 2, ///< a consumer asked for a cascade that is not (yet) sampleable
	KVoxelSdfEventStagingBusy    = 3, ///< every staging slot still had a copy in flight
	KVoxelSdfEventFullRecapture  = 4, ///< a cascade had to be reset instead of scrolled
	KVoxelSdfEventSignFallback   = 5, ///< VX-06: the 98-direction sign vote had no BLAS and fell back
	KVoxelSdfEventDirtyBudget    = 6, ///< VX-03: the per-frame upload budget cut the dirty set short
	KVoxelSdfEventComposeUnsupported = 7, ///< VX-04bc: the device cannot write an R8 3D storage image
	KVoxelSdfEventAssetArenaFull = 8, ///< VX-04bc: the compose asset arena could not take the block
	KVoxelSdfEventMipRefused     = 9, ///< VX-07: a mip promotion was refused by the page pool / budget
};

/// @brief The byte a `R8_UNorm` texel holds for `+MaxDistance` (`Decode(255/255) == +MaxDistance`).
constexpr std::uint8_t KVoxelSdfEmptyTexel = static_cast<std::uint8_t>(255u);

/// @brief Rounds `Value` UP to the next power of two (`1` -> `1`).
[[nodiscard]] std::uint32_t NextPowerOfTwo(std::uint32_t Value) noexcept
{
	std::uint32_t Result = 1u;
	while (Result < Value && Result < (1u << 30))
	{
		Result <<= 1u;
	}
	return Result;
}

class FVoxelSdfModule;

/// @brief The render-feature adapter: the clipmap ring's GPU work lives in the `Setup` stage.
///
/// The stage is load-bearing rather than cosmetic: `Setup` runs before every `Scene3D` feature, so the
/// reset copies this frame records are already ordered before any pass that samples the ring, and the
/// boundary slices this frame marked are already part of the ring when a pass reads it.
class FVoxelSdfFeature final : public Maho::IRenderFeature
{
public:
	explicit FVoxelSdfFeature(FVoxelSdfModule& InOwner) noexcept;

	[[nodiscard]] std::string_view GetName() const noexcept override { return "VoxelSDF.Clipmap"; }

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::Setup;
	}

	bool InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI) override;
	void ReleaseResources(Maho::IRHI& RHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FVoxelSdfModule& Owner;
};

/// @brief The anonymous `VoxelSDF` module: `IModule` lifecycle plus the whole service.
class FVoxelSdfModule final
	: public Maho::IModule
	, public Maho::IVoxelSDFService
{
public:
	FVoxelSdfModule();
	~FVoxelSdfModule() override;

	FVoxelSdfModule(const FVoxelSdfModule&)            = delete;
	FVoxelSdfModule& operator=(const FVoxelSdfModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IVoxelSDFService: the CPU half ────────────────────────────────────────────────────────
	[[nodiscard]] bool BakeMeshSdf(const Maho::FMeshSdfInput& Input,
		Maho::FMeshSdfAsset& OutAsset) override;
	[[nodiscard]] bool BuildSparseVolume(const Maho::FSparseVolumeBuildDesc& Desc,
		Maho::FSparseVoxelVolume& OutVolume) override;
	[[nodiscard]] float SampleSparseVolume(const Maho::FSparseVoxelVolume& Volume,
		const Maho::FVec3& WorldPos) const override;

	// ── IVoxelSDFService: the GPU half ────────────────────────────────────────────────────────
	[[nodiscard]] bool Initialize(const Maho::FVoxelSdfConfig& Config) override;
	void               Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	[[nodiscard]] bool UploadSparseVolumeToGpu(Maho::IRHI& RHI,
		const Maho::FSparseVoxelVolume& Volume, Maho::IRHICommandList& List) override;
	[[nodiscard]] bool UploadDirtyBricksToGpu(Maho::IRHI& RHI, Maho::FSparseVoxelVolume& Volume,
		Maho::IRHICommandList& List) override;
	[[nodiscard]] std::uint32_t RegisterSdfAsset(const Maho::FMeshSdfAsset& Asset) override;
	void                        ReleaseSdfAsset(std::uint32_t AssetId) override;
	[[nodiscard]] bool RegisterSdfInstance(const Maho::FSdfInstanceDesc& Desc) override;
	[[nodiscard]] std::uint32_t UpdateClipmapCenter(const Maho::FVec3& CameraWorldPos) override;

	[[nodiscard]] Maho::FRHITextureHandle GetIndirectionTexture() const noexcept override
	{
		return IndirectionTexture;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetBrickPoolTexture() const noexcept override
	{
		return BrickPoolTexture;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetClipmapTexture(std::uint32_t CascadeIndex) const noexcept override;
	[[nodiscard]] bool GetClipmapCascade(std::uint32_t CascadeIndex,
		Maho::FVoxelClipmapCascade& OutCascade) const noexcept override;

	[[nodiscard]] Maho::FVoxelSdfStats GetStats() const noexcept override { return Stats.Load(); }
	[[nodiscard]] Maho::FVoxelSdfConfig GetConfig() const noexcept override { return Config; }

	/// @brief The SAME teardown the feature performs; idempotent and safe to call at any time.
	void ReleaseGpuResources(Maho::IRHI& InRHI);

	/// @brief Everything the `Setup` stage does before the scene passes: validity, drain, ring resets.
	void OnFrameSetup(Maho::IRDGBuilder& RDG);

private:
	/// @brief Clamps `Config` into every documented hardware / format bound.
	void NormalizeConfig(const Maho::FVoxelSdfConfig& InConfig);

	/// @brief Creates (or re-creates) every 3D texture + staging buffer the current `Config` needs.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief Re-probes `GetRHI()` / `GetRenderService()` and registers the feature when one appears.
	///
	/// Called from BOTH `Startup` and `Initialize` on purpose: `FModuleManager::InstallBatch`
	/// topologically sorts by each module's DECLARED dependencies, and this module declares none (it must
	/// install in a process with no device at all). Its install position relative to `RHI` / `Render` is
	/// therefore not something it may assume -- and in every real host the DEVICE is created after the
	/// module batch anyway. Resolving lazily makes the service correct in both cases instead of silently
	/// starting with two null pointers.
	void RebindOptionalServices();

	/// @brief Expands the compact CPU pool into the dense, `(Brick.xyz * 8)`-addressable GPU image.
	void BuildDenseUploadImages(const Maho::FSparseVoxelVolume& Volume,
		std::vector<std::uint32_t>& OutIndirection, std::vector<std::uint8_t>& OutPool) const;

	/// @brief The bytes one staging slot must hold (`L1 u32 table` + `L2 R8 pool`).
	[[nodiscard]] std::uint64_t GetStagingBytes() const noexcept;

	// ── VX-01 / VX-02: the clipmap ring ───────────────────────────────────────────────────────

	/// @brief The `FRHITextureDesc` of one cascade (one place, so creation and the RDG import agree).
	[[nodiscard]] Maho::FRHITextureDesc MakeClipmapTextureDesc(std::uint32_t Cascade) const noexcept;

	/// @brief Fills ONE freshly created cascade with `255` (`+MaxDistance`) and marks it valid.
	///
	/// This is the INIT-time path: a blocking `UploadTexture` is allowed exactly here (a device that has
	/// not drawn a frame yet cannot be stalled) and it is what guarantees the very first
	/// `GetClipmapTexture()` a host performs already points at a DEFINED empty field instead of whatever
	/// the driver left in the allocation (VX-01).
	[[nodiscard]] bool UploadEmptyClipmap(Maho::IRHI& InRHI, std::uint32_t Cascade,
		std::span<const std::byte> EmptyBytes);

	/// @brief Creates the `255`-filled source buffer a runtime reset copies from (a `memcpy`, no submit).
	[[nodiscard]] bool EnsureClipmapResetBuffer(Maho::IRHI& InRHI);

	/// @brief Records one non-blocking "fill this cascade with 255" copy per pending cascade.
	void RecordPendingClipmapClears(Maho::IRDGBuilder& RDG);

	/// @brief Re-evaluates `ClipmapValid[]` against the completed frame epoch (VX-01 gate).
	void RefreshClipmapValidity();

	/// @brief The LIVE answer to "may a consumer sample this cascade right now?".
	///
	/// The caller must hold `ClipmapMutex`. Pure observation: it never mutates the gate, so the two
	/// public getters can ask it without the per-frame refresh having run in between (a teleport followed
	/// by `WaitIdle` must open the gate immediately, not "on the next Setup frame").
	[[nodiscard]] bool IsClipmapSampleable(std::uint32_t CascadeIndex) const noexcept;

	/// @brief Records the GPU-side consequences of a ring the CPU just re-anchored (VX-01 gating).
	///
	/// The scroll-vs-recapture DECISION itself is `Maho::AdvanceVoxelClipmapCascade` (public header), so
	/// this only owns what a device needs: the pending clear, the epoch that gates the handle and the
	/// telemetry. Ported from UE 5.6 `GlobalDistanceField.cpp:1137` / `:1205-1246`.
	void BeginClipmapRecapture(std::uint32_t Cascade);

	/// @brief True when a staging slot's recorded copy has not completed on the GPU yet.
	[[nodiscard]] bool IsStagingSlotBusy(std::size_t SlotIndex, const Maho::IRHI& InRHI) const noexcept;

	// ── Wave 3 / VX-04bc: the L1 compose pipeline ─────────────────────────────────────────────

	/// @brief Creates the two compute pipelines + the persistent compose buffers (idempotent).
	///
	/// Degrades EXPLICITLY: a device whose `bExtendedStorageImageFormats` is false cannot write an
	/// `R8_UNorm` storage image, so the compose is refused (counted + one throttled warning) and the ring
	/// keeps the `+MaxDistance` field `Initialize` wrote -- a defined, conservative behaviour instead of a
	/// validation error per frame.
	[[nodiscard]] bool EnsureComposeResources();

	/// @brief Repacks the compose-object array from the instance list + the asset registry (frame path).
	///
	/// Called when the instance set / an asset changed OR when the camera moved far enough that the
	/// translated-space `.w` lanes are stale. Everything it emits is CAMERA-RELATIVE, so a 200 km world is
	/// composed out of small floats. The caller MUST hold `ComposeMutex`, then `InstancesMutex`.
	void PackComposeObjectsLocked(const Maho::FVec3& TranslatedWorldOrigin);

	/// @brief Records one cull + N compose passes per cascade for this frame's pending boxes.
	void RecordComposePasses(Maho::IRDGBuilder& RDG);

	/// @brief Appends the boxes `Advance` reported to a cascade's pending compose queue.
	void AccumulateComposeBoxes(std::uint32_t Cascade, const Maho::FVoxelClipmapAdvance& Advance);

	/// @brief Records `Count` culled faces of the L3 loop: refresh wants, promote/evict, publish gauges.
	void UpdateSdfStreaming(const Maho::FVec3& CameraWorldPos);

	/// @brief Rebuilds the residency ladder from the current asset registry (cheap; on registration).
	void RebuildStreamingTable();

	/// @brief Forward declaration of the registered-asset record (defined with the state below).
	///
	/// It must be NAMED here: `FindAssetLocked` returns `const FSdfAssetRecord*`, and a member function's
	/// return type is parsed while the class is still INCOMPLETE, so a definition that appears later in the
	/// same class body is not visible yet. The body of `FindAssetLocked` may (and does) use the complete
	/// type, because a member function body is parsed in the class's complete scope.
	struct FSdfAssetRecord;

	/// @brief Finds an asset record by id. The caller MUST hold `AssetsMutex`.
	[[nodiscard]] const FSdfAssetRecord* FindAssetLocked(std::uint32_t AssetId) const noexcept
	{
		for (const FSdfAssetRecord& Record : Assets)
		{
			if (Record.bLive && Record.AssetId == AssetId)
			{
				return &Record;
			}
		}
		return nullptr;
	}

	/// @brief Grows the asset arena to hold `RequiredBytes` and re-uploads the whole mirror (idempotent).
	[[nodiscard]] bool EnsureAssetArena(std::uint64_t RequiredBytes);

	/// @brief Creates the per-cascade culled-list buffer on first use.
	[[nodiscard]] bool EnsureCullBuffer(std::uint32_t Cascade);

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	Maho::IRHI*                  RHI    = nullptr;
	Maho::IRenderService*        Render = nullptr;
	Maho::FVoxelSdfConfig        Config{};
	/// @brief Atomic: `IsInitialized()` / the upload path / the Setup feature read it from other threads.
	std::atomic<bool>            bInitialized{ false };
	bool                         bFeatureRegistered = false;
	bool                         bCodecRegistered   = false;

	Maho::FRHITextureHandle IndirectionTexture{};
	Maho::FRHITextureHandle BrickPoolTexture{};

	/// @brief `true` once the L1 / L2 textures hold a full upload (`ShaderRead` is then the real layout).
	///
	/// The dirty path MUST NOT transition from `Undefined`: in Vulkan `oldLayout == UNDEFINED` means the
	/// previous contents may be DISCARDED, so a one-brick upload that transitioned from `Undefined` would
	/// destroy every brick it did not rewrite. Tracking the layout is what makes the incremental path safe.
	bool bIndirectionShaderRead = false;
	bool bBrickPoolShaderRead   = false;

	/// @brief The camera position `UpdateClipmapCenter` was last called with (the LWC translated origin).
	Maho::FVec3 LastCameraWorldPos{};

	/// @brief `true` when a cascade's reset copy was recorded in THIS frame (the compose may follow it).
	std::array<bool, Maho::KVoxelSdfClipmapMaxCascades> bClearRecordedThisFrame{};
	std::array<Maho::FRHITextureHandle, Maho::KVoxelSdfClipmapMaxCascades> ClipmapTextures{};

	/// @brief One staging-ring entry: the buffer plus the frame epoch whose copy still reads it (VX-08).
	struct FStagingSlot
	{
		Maho::FRHIBufferHandle Buffer{};
		/// @brief Epoch of the submission that copies FROM this slot (`0` == nothing in flight).
		std::uint64_t InFlightEpoch = 0;
	};
	std::array<FStagingSlot, KVoxelSdfStagingSlots> StagingSlots{};
	std::size_t                                     StagingCursor = 0;

	/// @brief Source of a runtime clipmap reset (every byte `255`), created lazily.
	Maho::FRHIBufferHandle ClipmapResetBuffer{};

	// VX-04bc: the per-cascade arrays are sized by the CAPACITY (`6`), while `Config.ClipmapCascadeCount`
	// stays the default `4` -- so "configurable 4..6 levels" needs no resize and no recompile.
	std::array<Maho::FVoxelClipmapCascade, Maho::KVoxelSdfClipmapMaxCascades> Cascades{};
	std::array<bool, Maho::KVoxelSdfClipmapMaxCascades>                       CascadePlaced{};

	/// @brief `true` while a cascade's texture must still be (re)filled with `255`.
	std::array<bool, Maho::KVoxelSdfClipmapMaxCascades> bPendingClear{};

	/// @brief The frame epoch the recorded reset copy will carry (`0` == no reset in flight).
	std::array<std::uint64_t, Maho::KVoxelSdfClipmapMaxCascades> ClearEpoch{};

	/// @brief The VX-01 gate: a handle is only exposed once its cascade is a DEFINED empty field.
	std::array<bool, Maho::KVoxelSdfClipmapMaxCascades> ClipmapValid{};

	/// @brief Guards `Cascades` / `CascadePlaced` / the three clipmap arrays against a concurrent read.
	mutable std::mutex ClipmapMutex;

	/// @brief The `ClipmapRejectedReads` value already published to `FMahoDiag` (delta bookkeeping).
	std::uint64_t LastReportedRejectedReads = 0;

	/// @brief Serializes uploads: a staging slot + its scratch are handed out under this lock (VX-08).
	std::mutex UploadMutex;

	std::vector<Maho::FSdfInstanceDesc> Instances;
	mutable std::mutex                  InstancesMutex;

	/// @brief Every counter `GetStats()` publishes, in its atomic form (VX-08: no torn reads).
	///
	/// `mutable` because the observation API is `const noexcept` while the counters are inherently
	/// accumulated state: a `const` `GetClipmapTexture()` still has to count the reads it REJECTS.
	struct FAtomicStats
	{
		std::atomic<std::uint64_t> AllocatedBricks{ 0 };
		std::atomic<std::uint64_t> EmptyCells{ 0 };
		std::atomic<std::uint64_t> SolidCells{ 0 };
		std::atomic<std::uint64_t> TotalIndirectionCells{ 0 };
		std::atomic<std::uint64_t> ClipmapUpdates{ 0 };
		std::atomic<std::uint64_t> TotalDirtySlices{ 0 };
		std::atomic<std::uint64_t> InstanceCount{ 0 };
		std::atomic<std::uint64_t> UploadCount{ 0 };
		std::atomic<std::uint64_t> GpuIndirectionTexels{ 0 };
		std::atomic<std::uint64_t> GpuPoolTexels{ 0 };
		std::atomic<std::uint64_t> GpuClipmapTexels{ 0 };
		std::atomic<std::uint32_t> ClipmapCascadeCount{ 0 };
		std::atomic<std::int32_t>  ClipmapOriginVoxels[3]{};
		std::atomic<std::uint64_t> ClipmapFullRecaptures{ 0 };
		std::atomic<std::uint64_t> ClipmapRejectedReads{ 0 };

		// ── Wave 3 (VX-03 / VX-04bc / VX-07) ────────────────────────────────────────────────
		std::atomic<std::uint64_t> DirtyBrickUploads{ 0 };
		std::atomic<std::uint64_t> DirtyBrickUploadBytes{ 0 };
		std::atomic<std::uint64_t> PendingDirtyBricks{ 0 };
		std::atomic<std::uint64_t> DeferredDirtyUploads{ 0 };
		std::atomic<std::uint64_t> ComposePasses{ 0 };
		std::atomic<std::uint64_t> CullPasses{ 0 };
		std::atomic<std::uint64_t> CulledObjects{ 0 };
		std::atomic<std::uint64_t> ComposedVoxels{ 0 };
		std::atomic<std::uint64_t> SdfAssetCount{ 0 };
		std::atomic<std::uint64_t> SdfAssetArenaBytesUsed{ 0 };
		std::atomic<std::uint64_t> ResidentMips{ 0 };
		std::atomic<std::uint64_t> WantedMips{ 0 };
		std::atomic<std::uint64_t> EvictedSdfBricks{ 0 };
		std::atomic<std::uint64_t> RefusedMipPromotions{ 0 };

		void Reset() noexcept;
		void StoreFrom(const Maho::FSparseVoxelVolumeStats& Built) noexcept;
		[[nodiscard]] Maho::FVoxelSdfStats Load() const noexcept;
	};
	mutable FAtomicStats Stats;

	/// @brief Retires GPU handles whose last submit may still be in flight (VX-08 / W0-1 queue).
	Maho::FRHIDeferredDestroyQueue DeferredDestroy;

	/// @brief Reused dense upload scratch, ONE PAIR PER STAGING SLOT (VX-08: no shared mutable write).
	std::array<std::vector<std::uint32_t>, KVoxelSdfStagingSlots> IndirectionScratch;
	std::array<std::vector<std::uint8_t>, KVoxelSdfStagingSlots>  PoolScratch;

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Wave 3a / VX-03: the dirty-brick scatter (its own small staging buffer + the cross-frame queue)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	//
	// A SEPARATE buffer from the dense staging ring, for a reason that IS the acceptance criterion: the
	// dense ring is sized for the whole volume (`128 MiB` at the ceiling), while the dirty path must write
	// `< 1 KiB` of staging for a one-brick edit. Sharing the big buffer would still write only 516 bytes,
	// but a reviewer reading `UploadBuffer(Staging)` could not tell which budget a call is charged to --
	// and the two paths have DIFFERENT lifetimes (the dense path owns a per-slot dense image scratch, the
	// dirty path owns a per-frame packed list). Two buffers make the accounting structural.

	/// @brief Staging for the dirty-brick path: at most `PerFrameUploadBytes` of packed `[512 B][4 B]` pairs.
	Maho::FRHIBufferHandle DirtyStagingBuffer{};

	/// @brief The epoch the last dirty staging copy was recorded in (the VX-08 gate for THIS buffer).
	std::uint64_t DirtyStagingEpoch = 0u;

	/// @brief Bytes the dirty staging buffer is sized for (`max(PerFrameUploadBytes, 4 KiB)`).
	std::uint64_t DirtyStagingCapacity = 0u;

	/// @brief Packed `[block 512 B][entry 4 B]` pairs, rebuilt per call (owned, never shared).
	std::vector<std::uint8_t> DirtyUploadScratch;

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Wave 3b / VX-04bc: the L1 compose (asset arena + packed object array + two pipelines)
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief One registered baked block: the module OWNS the bytes (no borrow of the caller's asset).
	struct FSdfAssetRecord
	{
		Maho::FMeshSdfAsset Asset{};
		std::uint32_t       AssetId      = Maho::KSdfInvalidAssetId;
		/// @brief First BYTE of the block in the arena (4-byte aligned, so `WordOffset == ByteOffset / 4`).
		std::uint64_t       ArenaByteOffset = 0u;
		bool                bLive        = true;
		std::size_t         Slot         = 0u; ///< index in `Assets`, for the compose object record
	};

	std::vector<FSdfAssetRecord> Assets;
	mutable std::mutex           AssetsMutex;
	std::uint64_t                NextAssetId = 1u; ///< `0` is never handed out (it reads as "none")

	/// @brief The GPU arena the compose kernel reads as `Buffer<uint>` (persistently mapped, `Storage`).
	Maho::FRHIBufferHandle AssetArenaBuffer{};

	/// @brief The CPU mirror of the arena (capacity-sized) and the append cursor inside it.
	std::vector<std::uint8_t> AssetArenaBytes;

	/// @brief Bytes of `AssetArenaBytes` / `AssetArenaBuffer` actually allocated (a power-of-two grow).
	std::uint64_t AssetArenaCapacity = 0u;

	/// @brief Append cursor: bytes already handed out to a registered asset (4-byte aligned).
	std::uint64_t AssetArenaUsed = 0u;

	/// @brief The packed compose-object array (camera-relative, 160 B per object).
	std::vector<Maho::FSdfComposeObjectGpu> ComposeObjects;

	/// @brief The GPU mirror of `ComposeObjects` (`CpuToGpu | Storage`: a memcpy, never a staged upload).
	Maho::FRHIBufferHandle ComposeObjectBuffer{};

	/// @brief One culled-index list per cascade (`[count | indices]`, `GpuOnly | Storage`).
	std::array<Maho::FRHIBufferHandle, Maho::KVoxelSdfClipmapMaxCascades> CullBuffers{};

	Maho::FRHIComputePipelineHandle CullPipeline{};
	Maho::FRHIComputePipelineHandle CompositePipeline{};

	/// @brief `true` when the device can write an `R8_UNorm` 3D storage image AND both kernels compiled.
	bool bComposeSupported = false;

	/// @brief `true` once a compose setup was attempted and refused (no point recompiling every frame).
	bool bComposeAttempted = false;

	/// @brief Set when an instance / asset changed, or when the camera moved far enough to stale the LWC.
	///
	/// Atomic on purpose: a registration can arrive from a streaming thread while the frame path holds
	/// `ComposeMutex`, and taking that mutex there would invert the lock order (`Compose -> Instances` in
	/// the frame path vs `Instances -> Compose` in `RegisterSdfInstance`) and deadlock the frame.
	std::atomic<bool> bComposeObjectsDirty{ true };

	/// @brief The camera position the compose objects were packed against (`0,0,0` before the first pack).
	Maho::FVec3 ComposePackedCameraPos{};

	/// @brief Per-cascade pending compose boxes (a scroll contributes up to 3, a recapture 1 full box).
	struct FPendingCompose
	{
		std::array<Maho::FVoxelClipmapTexelBox, 3> Boxes{};
		std::uint32_t                              Count = 0u;
		/// @brief `true` while the ring must be recomposed in full once its reset copy is recorded.
		bool bNeedsFull = false;
	};
	std::array<FPendingCompose, Maho::KVoxelSdfClipmapMaxCascades> PendingCompose{};

	/// @brief Serializes the compose-object repack against a concurrent registration.
	std::mutex ComposeMutex;

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Wave 3c / VX-07: the L3 residency loop (header-only page pool + streaming request protocol)
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	Maho::VoxelSdfDetail::FSdfMipStreamer Streamer;

	/// @brief The camera the want set was last built from (a stationary camera skips the whole pass).
	Maho::FVec3 StreamedCameraPos{};
	bool        bStreamingCameraValid = false;

	/// @brief Monotone frame counter for the page pool's hysteresis band and the L3 telemetry.
	std::uint64_t StreamingFrame = 0u;

	/// @brief The unified instance table this plugin publishes through `MahoStreamingCore` (L1 input).
	Maho::FStreamingCoreAccess StreamingAccess;

	/// @brief Instance handle the local table handed out for each `Instances` entry (index-parallel).
	std::vector<Maho::FUnifiedInstanceHandle> InstanceHandles;

	/// @brief `GPUDriven.VoxelSdfCull` passes this frame really recorded (`GetStats` folds it in).
	///
	/// A plain counter, never an atomic: `RecordComposePasses` runs on the frame thread under
	/// `ComposeMutex`, and the only reader (`GetStats`) happens at a frame boundary. The ATOMIC stats block
	/// below is what crosses a thread; this is the per-frame staging value it is folded from.
	std::uint32_t CullPassesThisFrame = 0u;

	FVoxelSdfFeature Feature;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The feature adapter
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FVoxelSdfFeature::FVoxelSdfFeature(FVoxelSdfModule& InOwner) noexcept
	: Owner(InOwner)
{
}

bool FVoxelSdfFeature::InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI)
{
	// The module owns every GPU object and creates them in `Initialize` (the caller decides the brick
	// budget and the cascade count), so the feature itself has nothing to allocate here.
	(void)Render;
	(void)RHI;
	return true;
}

void FVoxelSdfFeature::ReleaseResources(Maho::IRHI& RHI)
{
	// Idempotent: the renderer calls this BEFORE the device goes away, which is the only window in which
	// the 3D textures and the staging ring can be destroyed without leaking a GPU handle.
	Owner.ReleaseGpuResources(RHI);
}

void FVoxelSdfFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	// The clipmap's OWN GPU work is the "reset a ring to +MaxDistance" copy a teleport / voxel-size
	// change queues (VX-01 + VX-02). It is recorded here -- never as a blocking upload -- because the
	// device is mid-frame and a respawn must not stall it. Anything that samples `GetClipmapTexture()`
	// sits in `Scene3D` and is therefore ordered AFTER this `Setup` feature (and, for the reset, after
	// the pass's own ledger write on that texture).
	(void)Adv;
	Owner.OnFrameSetup(RDG);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The atomic counter table behind `GetStats()` (VX-08)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FVoxelSdfModule::FAtomicStats::Reset() noexcept
{
	AllocatedBricks.store(0, std::memory_order_relaxed);
	EmptyCells.store(0, std::memory_order_relaxed);
	SolidCells.store(0, std::memory_order_relaxed);
	TotalIndirectionCells.store(0, std::memory_order_relaxed);
	ClipmapUpdates.store(0, std::memory_order_relaxed);
	TotalDirtySlices.store(0, std::memory_order_relaxed);
	InstanceCount.store(0, std::memory_order_relaxed);
	UploadCount.store(0, std::memory_order_relaxed);
	GpuIndirectionTexels.store(0, std::memory_order_relaxed);
	GpuPoolTexels.store(0, std::memory_order_relaxed);
	GpuClipmapTexels.store(0, std::memory_order_relaxed);
	ClipmapCascadeCount.store(0, std::memory_order_relaxed);
	for (std::atomic<std::int32_t>& Origin : ClipmapOriginVoxels)
	{
		Origin.store(0, std::memory_order_relaxed);
	}
	ClipmapFullRecaptures.store(0, std::memory_order_relaxed);
	ClipmapRejectedReads.store(0, std::memory_order_relaxed);
	DirtyBrickUploads.store(0, std::memory_order_relaxed);
	DirtyBrickUploadBytes.store(0, std::memory_order_relaxed);
	PendingDirtyBricks.store(0, std::memory_order_relaxed);
	DeferredDirtyUploads.store(0, std::memory_order_relaxed);
	ComposePasses.store(0, std::memory_order_relaxed);
	CullPasses.store(0, std::memory_order_relaxed);
	CulledObjects.store(0, std::memory_order_relaxed);
	ComposedVoxels.store(0, std::memory_order_relaxed);
	SdfAssetCount.store(0, std::memory_order_relaxed);
	SdfAssetArenaBytesUsed.store(0, std::memory_order_relaxed);
	ResidentMips.store(0, std::memory_order_relaxed);
	WantedMips.store(0, std::memory_order_relaxed);
	EvictedSdfBricks.store(0, std::memory_order_relaxed);
	RefusedMipPromotions.store(0, std::memory_order_relaxed);
}

void FVoxelSdfModule::FAtomicStats::StoreFrom(const Maho::FSparseVoxelVolumeStats& Built) noexcept
{
	// These four are GAUGES (the current volume's shape), not counters: a second upload REPLACES them.
	AllocatedBricks.store(Built.AllocatedBricks, std::memory_order_relaxed);
	EmptyCells.store(Built.EmptyCells, std::memory_order_relaxed);
	SolidCells.store(Built.SolidCells, std::memory_order_relaxed);
	TotalIndirectionCells.store(Built.TotalIndirectionCells, std::memory_order_relaxed);
}

Maho::FVoxelSdfStats FVoxelSdfModule::FAtomicStats::Load() const noexcept
{
	Maho::FVoxelSdfStats Snapshot;
	Snapshot.AllocatedBricks       = AllocatedBricks.load(std::memory_order_relaxed);
	Snapshot.EmptyCells            = EmptyCells.load(std::memory_order_relaxed);
	Snapshot.SolidCells            = SolidCells.load(std::memory_order_relaxed);
	Snapshot.TotalIndirectionCells = TotalIndirectionCells.load(std::memory_order_relaxed);
	Snapshot.ClipmapUpdates        = ClipmapUpdates.load(std::memory_order_relaxed);
	Snapshot.TotalDirtySlices      = TotalDirtySlices.load(std::memory_order_relaxed);
	Snapshot.InstanceCount         = InstanceCount.load(std::memory_order_relaxed);
	Snapshot.UploadCount           = UploadCount.load(std::memory_order_relaxed);
	Snapshot.GpuIndirectionTexels  = GpuIndirectionTexels.load(std::memory_order_relaxed);
	Snapshot.GpuPoolTexels         = GpuPoolTexels.load(std::memory_order_relaxed);
	Snapshot.GpuClipmapTexels      = GpuClipmapTexels.load(std::memory_order_relaxed);
	Snapshot.ClipmapCascadeCount   = ClipmapCascadeCount.load(std::memory_order_relaxed);
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		Snapshot.ClipmapOriginVoxels[Axis] = ClipmapOriginVoxels[Axis].load(std::memory_order_relaxed);
	}
	Snapshot.ClipmapFullRecaptures = ClipmapFullRecaptures.load(std::memory_order_relaxed);
	Snapshot.ClipmapRejectedReads  = ClipmapRejectedReads.load(std::memory_order_relaxed);
	Snapshot.DirtyBrickUploads     = DirtyBrickUploads.load(std::memory_order_relaxed);
	Snapshot.DirtyBrickUploadBytes = DirtyBrickUploadBytes.load(std::memory_order_relaxed);
	Snapshot.PendingDirtyBricks    = PendingDirtyBricks.load(std::memory_order_relaxed);
	Snapshot.DeferredDirtyUploads  = DeferredDirtyUploads.load(std::memory_order_relaxed);
	Snapshot.ComposePasses         = ComposePasses.load(std::memory_order_relaxed);
	Snapshot.CullPasses            = CullPasses.load(std::memory_order_relaxed);
	Snapshot.CulledObjects         = CulledObjects.load(std::memory_order_relaxed);
	Snapshot.ComposedVoxels        = ComposedVoxels.load(std::memory_order_relaxed);
	Snapshot.SdfAssetCount         = SdfAssetCount.load(std::memory_order_relaxed);
	Snapshot.SdfAssetArenaBytesUsed = SdfAssetArenaBytesUsed.load(std::memory_order_relaxed);
	Snapshot.ResidentMips          = ResidentMips.load(std::memory_order_relaxed);
	Snapshot.WantedMips            = WantedMips.load(std::memory_order_relaxed);
	Snapshot.EvictedSdfBricks      = EvictedSdfBricks.load(std::memory_order_relaxed);
	Snapshot.RefusedMipPromotions  = RefusedMipPromotions.load(std::memory_order_relaxed);
	return Snapshot;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FVoxelSdfModule::FVoxelSdfModule()
	: Feature(*this)
{
	Instances.reserve(Maho::KVoxelSdfMaxInstances);
}

FVoxelSdfModule::~FVoxelSdfModule() = default;

bool FVoxelSdfModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetVoxelSDF() != nullptr)
	{
		MAHO_LOG_ERROR("VoxelSDF", "an IVoxelSDFService is already registered; refusing a second instance");
		return false;
	}

	// The device / renderer are OPTIONAL: a CLI or server process installs this DLL and drives the whole
	// CPU surface (`BakeMeshSdf` / `BuildSparseVolume` / `SampleSparseVolume`) with no GPU at all.
	RebindOptionalServices();

	if (!Context.Services.Register<Maho::IVoxelSDFService>(static_cast<Maho::IVoxelSDFService*>(this)))
	{
		MAHO_LOG_ERROR("VoxelSDF", "the IVoxelSDFService slot was rejected by the service registry");
		return false;
	}

	// ── The OPTIONAL Hub registration ─────────────────────────────────────────────────────────
	//
	// `GetAssetService()` answers `nullptr` in a process that installed no `Asset.dll`, and this module
	// deliberately does not declare `"Asset"` as a dependency. When the Hub IS there, publishing the
	// codec is what makes a `.masset` loadable BY TYPE NAME -- the only thing a dependency-closure
	// `RequestLoadAsync` has -- so a guid-addressed streaming load can materialize an `FMeshSdfAsset`
	// without any call site naming the C++ type. The lambda `RegisterAssetType<T>` builds lives in THIS
	// image, which is exactly why `Shutdown` must withdraw it before the module unloads.
	bCodecRegistered = false;
	if (Maho::IAssetService* Asset = Maho::GetAssetService())
	{
		bCodecRegistered = Asset->RegisterAssetType<Maho::FMeshSdfAsset>();
	}

	MAHO_LOG_INFO("VoxelSDF",
		"installed (2-level sparse bricks: {}^3 usable + 1-texel border = 8^3 physical; exact CPU mesh SDF; "
		"4-cascade toroidal clipmap); '{}' codec {}; clipmap feature {}",
		Maho::KVoxelBrickUsable, Maho::TAssetCodec<Maho::FMeshSdfAsset>::KTypeName,
		bCodecRegistered ? "registered with the asset hub" : "not registered (no asset hub installed)",
		bFeatureRegistered ? "registered (Setup stage)" : "not registered (no renderer installed)");
	return true;
}

void FVoxelSdfModule::RebindOptionalServices()
{
	if (RHI == nullptr)
	{
		RHI = Maho::GetRHI();
	}
	if (Render == nullptr)
	{
		Render = Maho::GetRenderService();
	}
	// The clipmap feature is only registered when a renderer really exists (its `Setup` stage ordering is
	// meaningless without one, and a CLI process must stay install-clean).
	if (!bFeatureRegistered && Render != nullptr)
	{
		bFeatureRegistered = Render->RegisterFeature(&Feature);
		if (!bFeatureRegistered)
		{
			MAHO_LOG_ERROR("VoxelSDF", "RegisterFeature('{}') was rejected", Feature.GetName());
		}
	}
}

void FVoxelSdfModule::Shutdown(Maho::FModuleContext& Context)
{
	// ORDER: the GPU objects, then the two hosted registrations (the feature reaches back into this
	// module, the codec into this image), then the service slot itself.
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}

	if (bFeatureRegistered)
	{
		if (Maho::IRenderService* RenderService = Maho::GetRenderService())
		{
			(void)RenderService->UnregisterFeature(&Feature);
		}
		bFeatureRegistered = false;
	}

	if (bCodecRegistered)
	{
		if (Maho::IAssetService* Asset = Maho::GetAssetService())
		{
			(void)Asset->UnregisterAssetType(Maho::TAssetCodec<Maho::FMeshSdfAsset>::KTypeName);
		}
		bCodecRegistered = false;
	}

	(void)Context.Services.Unregister<Maho::IVoxelSDFService>(static_cast<Maho::IVoxelSDFService*>(this));
	MAHO_LOG_INFO("VoxelSDF",
		"shut down (every 3D texture and staging buffer retired through the epoch-gated destroy queue)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVoxelSdfModule::BakeMeshSdf(const Maho::FMeshSdfInput& Input, Maho::FMeshSdfAsset& OutAsset)
{
	const bool bBaked = Maho::VoxelSdfDetail::FMeshSdfBaker::Bake(Input, OutAsset);
	if (!bBaked)
	{
		MAHO_LOG_ERROR("VoxelSDF", "the mesh SDF bake was refused ({} positions / {} indices)",
			Input.Positions.size(), Input.Indices.size());
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		return false;
	}

	// VX-06: the sign vote needs a triangle BLAS. When `SpatialAccel` is not installed the baker degrades
	// to the exact winding number and RECORDS that on the asset, so the degradation is observable here
	// instead of being a silent "this mesh baked a different field today".
	if (OutAsset.SignMethod != Input.SignMethod)
	{
		// `StaleFeedback` is the closest existing `EDiagCounterType`: the requested CAPABILITY was not
		// available (no BLAS in this process), so the exact oracle answered instead. It stays at zero on
		// any healthy install, which is the property the monitoring actually needs; adding a
		// `FellBackToOracle` slot would be a `Diag` change, and `Diag` is out of this task's scope.
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::StaleFeedback);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventSignFallback, 600,
			"the 98-direction sign vote needs the SpatialAccel service; the bake fell back to the exact "
			"generalised winding number");
		MAHO_LOG_WARN("VoxelSDF",
			"GetSpatialAccel() is not installed: '{}' was signed by the winding-number oracle instead of "
			"the Hemisphere98 vote (the asset records the method it actually used)",
			(Input.DebugName != nullptr) ? Input.DebugName : "mesh");
	}

	MAHO_LOG_INFO("VoxelSDF",
		"baked '{}': {}^3 voxels, range +/-{:.4f} m ({}), sign {}, {} mip level(s), AABB [{:.3f},{:.3f}]",
		(Input.DebugName != nullptr) ? Input.DebugName : "mesh", OutAsset.ResolutionX,
		OutAsset.MaxDistance,
		(OutAsset.EncoderType == Maho::EVoxelSdfEncoderType::NarrowBand) ? "narrow band" : "full range",
		(OutAsset.SignMethod == Maho::EVoxelSdfSignMethodType::Hemisphere98) ? "Hemisphere98" : "winding",
		OutAsset.GetMipLevelCount(), OutAsset.BoundsMin.X, OutAsset.BoundsMax.X);
	return true;
}

bool FVoxelSdfModule::BuildSparseVolume(const Maho::FSparseVolumeBuildDesc& Desc,
	Maho::FSparseVoxelVolume& OutVolume)
{
	OutVolume = Maho::FSparseVoxelVolume{};
	if (Desc.Sampler == nullptr)
	{
		MAHO_LOG_ERROR("VoxelSDF", "BuildSparseVolume needs a sampler (a plain function pointer)");
		return false;
	}
	if (Desc.GridDimX == 0u || Desc.GridDimY == 0u || Desc.GridDimZ == 0u || !(Desc.VoxelSize > 0.0f)
		|| !(Desc.MaxDistance > 0.0f))
	{
		MAHO_LOG_ERROR("VoxelSDF", "BuildSparseVolume refused a degenerate grid / range");
		return false;
	}

	OutVolume.WorldOrigin = Desc.WorldOrigin;
	OutVolume.VoxelSize   = Desc.VoxelSize;
	OutVolume.MaxDistance = Desc.MaxDistance;
	OutVolume.GridDimX    = Desc.GridDimX;
	OutVolume.GridDimY    = Desc.GridDimY;
	OutVolume.GridDimZ    = Desc.GridDimZ;

	const std::uint32_t Usable = Maho::KVoxelBrickUsable;
	OutVolume.BricksX = (Desc.GridDimX + Usable - 1u) / Usable;
	OutVolume.BricksY = (Desc.GridDimY + Usable - 1u) / Usable;
	OutVolume.BricksZ = (Desc.GridDimZ + Usable - 1u) / Usable;
	if (OutVolume.BricksX > Maho::KVoxelBrickCoordMax || OutVolume.BricksY > Maho::KVoxelBrickCoordMax
		|| OutVolume.BricksZ > Maho::KVoxelBrickCoordMax)
	{
		MAHO_LOG_ERROR("VoxelSDF", "BuildSparseVolume refused a grid that exceeds the 10-bit brick field");
		OutVolume = Maho::FSparseVoxelVolume{};
		return false;
	}
	OutVolume.Reset();

	// One reusable 8^3 block per brick: sampled ONCE, classified from the SAME bytes that are stored, so
	// classification and content can never disagree.
	constexpr std::uint32_t KPhysical = Maho::KVoxelBrickPhysical;
	std::array<std::uint8_t, Maho::KVoxelBrickTexels> Block{};

	for (std::uint32_t BrickZ = 0; BrickZ < OutVolume.BricksZ; ++BrickZ)
	{
		for (std::uint32_t BrickY = 0; BrickY < OutVolume.BricksY; ++BrickY)
		{
			for (std::uint32_t BrickX = 0; BrickX < OutVolume.BricksX; ++BrickX)
			{
				bool bAllEmpty = true;
				bool bAllSolid = true;
				for (std::uint32_t PhysicalZ = 0; PhysicalZ < KPhysical; ++PhysicalZ)
				{
					// Physical texel `t` is the CENTRE of world voxel `Brick * 6 + t - 1`: texels 1..6 are
					// the six usable voxels and the two borders duplicate the ADJACENT brick's edge
					// voxel (texel 0 == the previous brick's last usable voxel, texel 7 == the next
					// brick's first), which is what makes a trilinear fetch seamless across the seam.
					const std::int32_t VoxelZ = static_cast<std::int32_t>(BrickZ * Usable)
						+ static_cast<std::int32_t>(PhysicalZ) - static_cast<std::int32_t>(
							Maho::KVoxelBrickBorder);
					for (std::uint32_t PhysicalY = 0; PhysicalY < KPhysical; ++PhysicalY)
					{
						const std::int32_t VoxelY = static_cast<std::int32_t>(BrickY * Usable)
							+ static_cast<std::int32_t>(PhysicalY) - static_cast<std::int32_t>(
								Maho::KVoxelBrickBorder);
						for (std::uint32_t PhysicalX = 0; PhysicalX < KPhysical; ++PhysicalX)
						{
							const std::int32_t VoxelX = static_cast<std::int32_t>(BrickX * Usable)
								+ static_cast<std::int32_t>(PhysicalX) - static_cast<std::int32_t>(
									Maho::KVoxelBrickBorder);
							const Maho::FVec3 WorldPos{
								Desc.WorldOrigin.X + (static_cast<float>(VoxelX) + 0.5f) * Desc.VoxelSize,
								Desc.WorldOrigin.Y + (static_cast<float>(VoxelY) + 0.5f) * Desc.VoxelSize,
								Desc.WorldOrigin.Z + (static_cast<float>(VoxelZ) + 0.5f) * Desc.VoxelSize };
							const float Distance = Desc.Sampler(WorldPos, Desc.UserData);
							const std::uint8_t Byte =
								Maho::QuantizeVoxelSdfDistance(Distance, Desc.MaxDistance);
							const std::uint32_t Texel =
								(PhysicalZ * KPhysical + PhysicalY) * KPhysical + PhysicalX;
							Block[Texel] = Byte;
							// `255` is exactly `+MaxDistance` and `0` is exactly `-MaxDistance`, so an
							// extreme block provably needs no level-2 storage: a trilinear interpolation
							// of values that are ALL >= MaxDistance is still >= MaxDistance, which is what
							// makes the short-circuit CONSERVATIVE (a trace can never step past a surface).
							bAllEmpty = bAllEmpty && (Byte == 255u);
							bAllSolid = bAllSolid && (Byte == 0u);
						}
					}
				}

				if (bAllEmpty)
				{
					(void)OutVolume.FreeBrick(BrickX, BrickY, BrickZ, Maho::EVoxelBrickState::Empty);
					continue;
				}
				if (bAllSolid)
				{
					(void)OutVolume.FreeBrick(BrickX, BrickY, BrickZ, Maho::EVoxelBrickState::Solid);
					continue;
				}
				if (!OutVolume.AllocateBrick(BrickX, BrickY, BrickZ))
				{
					OutVolume = Maho::FSparseVoxelVolume{};
					return false;
				}
				for (std::uint32_t PhysicalZ = 0; PhysicalZ < KPhysical; ++PhysicalZ)
				{
					for (std::uint32_t PhysicalY = 0; PhysicalY < KPhysical; ++PhysicalY)
					{
						for (std::uint32_t PhysicalX = 0; PhysicalX < KPhysical; ++PhysicalX)
						{
							const std::uint32_t Texel =
								(PhysicalZ * KPhysical + PhysicalY) * KPhysical + PhysicalX;
							(void)OutVolume.SetBrickTexel(BrickX, BrickY, BrickZ, PhysicalX, PhysicalY,
								PhysicalZ, Block[Texel]);
						}
					}
				}
			}
		}
	}

	if (!OutVolume.IsValid())
	{
		OutVolume = Maho::FSparseVoxelVolume{};
		return false;
	}

	// VX-04a: the O(1) allocator's whole claim is the SHAPE it leaves behind -- after a monotone build the
	// high-water mark must equal the number of `Allocated` bricks (no hole left, no slot leaked) and every
	// brick must point at a block the allocator believes is live. A failure here is a structural bug, so it
	// is refused loudly instead of being handed out as a subtly-wrong volume.
	const Maho::FSparseVoxelVolumeStats Built = OutVolume.ComputeStats();
	if (!OutVolume.IsBrickAllocatorConsistent() || Built.PoolSlots != Built.AllocatedBricks
		|| Built.FreePoolSlots != 0u)
	{
		MAHO_LOG_ERROR("VoxelSDF",
			"the brick allocator is inconsistent after the build ({} pool slots vs {} allocated bricks, "
			"{} free)",
			Built.PoolSlots, Built.AllocatedBricks, Built.FreePoolSlots);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventResourceLost, 60,
			"the sparse volume's brick allocator was inconsistent; the volume was refused");
		OutVolume = Maho::FSparseVoxelVolume{};
		return false;
	}

	MAHO_LOG_INFO("VoxelSDF",
		"sparse volume {}x{}x{} voxels: {} bricks ({} empty / {} solid / {} allocated), {} pool slots, "
		"{:.1f}x compression",
		Desc.GridDimX, Desc.GridDimY, Desc.GridDimZ, Built.TotalIndirectionCells, Built.EmptyCells,
		Built.SolidCells, Built.AllocatedBricks, Built.PoolSlots,
		static_cast<double>(Built.CompressionRatio));
	return true;
}

float FVoxelSdfModule::SampleSparseVolume(const Maho::FSparseVoxelVolume& Volume,
	const Maho::FVec3& WorldPos) const
{
	return Volume.SampleTrilinear(WorldPos);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FVoxelSdfModule::NormalizeConfig(const Maho::FVoxelSdfConfig& InConfig)
{
	Config = InConfig;
	// The level-1 field is 10-bit per axis, and the level-2 address is `Brick * 8`, so a 64-brick axis is
	// a 512-texel pool axis -- the largest 3D texture a Mobile-tier device is guaranteed to accept.
	Config.BricksX = (std::max)(1u, (std::min)(InConfig.BricksX, 64u));
	Config.BricksY = (std::max)(1u, (std::min)(InConfig.BricksY, 64u));
	Config.BricksZ = (std::max)(1u, (std::min)(InConfig.BricksZ, 64u));
	Config.VoxelSize   = (InConfig.VoxelSize > 0.0f) ? InConfig.VoxelSize : 0.25f;
	Config.MaxDistance = (InConfig.MaxDistance > 0.0f) ? InConfig.MaxDistance : 1.0f;
	Config.ClipmapCascadeCount = (std::max)(1u,
		(std::min)(InConfig.ClipmapCascadeCount, Maho::KVoxelSdfClipmapMaxCascades));
	// A toroidal ring is addressed modulo its resolution, so the resolution must be a power of two: that
	// is what keeps the wrap a mask instead of a division AND what keeps the seam texel-aligned.
	Config.ClipmapResolution = NextPowerOfTwo((std::max)(8u, (std::min)(InConfig.ClipmapResolution, 128u)));

	// ── Wave 3 budgets ─────────────────────────────────────────────────────────────────────────
	// A zero / absurd budget is clamped instead of being honoured: `0` would make every dirty upload a
	// no-op that never reports progress, and an unbounded one would let a single call record thousands of
	// copies. 1 MiB is the floor (a full re-bake of a 64^3 ring still drains in bounded time) and 256 MiB
	// the ceiling (the largest staging this service will ever allocate).
	Config.PerFrameUploadBytes = (std::min)(
		(std::max)(InConfig.PerFrameUploadBytes, std::uint64_t{ 1u } << 20u),
		std::uint64_t{ 256u } << 20u);
	Config.MaxDirtyBricksPerUpload = (std::max)(1u,
		(std::min)(InConfig.MaxDirtyBricksPerUpload, 1u << 16));
	Config.SdfAssetArenaBytes = (std::min)(
		(std::max)(InConfig.SdfAssetArenaBytes, std::uint64_t{ 1u } << 20u),
		std::uint64_t{ 64u } << 20u);
	Config.SdfMipPageCount = (std::max)(1u, (std::min)(InConfig.SdfMipPageCount, 1u << 16));
	Config.SdfMipUploadBytesPerFrame = (std::min)(
		(std::max)(InConfig.SdfMipUploadBytesPerFrame, std::uint64_t{ 256u } << 10u),
		std::uint64_t{ 256u } << 20u);
	Config.bEnableGpuCompose    = InConfig.bEnableGpuCompose;
	Config.bEnableSdfMipStreaming = InConfig.bEnableSdfMipStreaming;

	float PreviousRadius = 0.0f;
	for (std::uint32_t Cascade = 0; Cascade < Maho::KVoxelSdfClipmapMaxCascades; ++Cascade)
	{
		float Radius = (InConfig.ClipmapRadius[Cascade] > 0.0f) ? InConfig.ClipmapRadius[Cascade]
															   : (16.0f * static_cast<float>(
																	 1u << (2u * Cascade)));
		// Strictly increasing: a nested clipmap whose outer ring were not larger would cover nothing new.
		Radius = (std::max)(Radius, PreviousRadius * 1.5f + 1.0f);
		Config.ClipmapRadius[Cascade] = Radius;
		PreviousRadius                = Radius;
	}
}

std::uint64_t FVoxelSdfModule::GetStagingBytes() const noexcept
{
	const std::uint64_t IndirectionBytes = static_cast<std::uint64_t>(Config.BricksX) * Config.BricksY
		* Config.BricksZ * sizeof(std::uint32_t);
	const std::uint64_t PoolBytes = static_cast<std::uint64_t>(Config.BricksX * Maho::KVoxelBrickPhysical)
		* (Config.BricksY * Maho::KVoxelBrickPhysical) * (Config.BricksZ * Maho::KVoxelBrickPhysical);
	return IndirectionBytes + PoolBytes;
}

Maho::FRHITextureDesc FVoxelSdfModule::MakeClipmapTextureDesc(std::uint32_t Cascade) const noexcept
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width     = Config.ClipmapResolution;
	Desc.Height    = Config.ClipmapResolution;
	Desc.Depth     = Config.ClipmapResolution;
	Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
	Desc.Format    = Maho::ERHIFormat::R8_UNorm;
	// `Storage` is what a future GPU compose pass needs (a test can already write a sentinel pattern with
	// it); `TransferDst` what the initial fill and the runtime reset copy need; `Sampled` what every
	// consumer needs. One texture, three mechanisms.
	Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst;
	// The descriptor is ALSO what `IRDGBuilder::ImportExternalTexture` records for the reset pass, so the
	// name is per-cascade instead of a single opaque label.
	Desc.DebugName = (Cascade == 0u) ? "VoxelSDF.Clipmap.0"
		: (Cascade == 1u)             ? "VoxelSDF.Clipmap.1"
		: (Cascade == 2u)             ? "VoxelSDF.Clipmap.2"
									  : "VoxelSDF.Clipmap.3";
	return Desc;
}

bool FVoxelSdfModule::UploadEmptyClipmap(Maho::IRHI& InRHI, std::uint32_t Cascade,
	std::span<const std::byte> EmptyBytes)
{
	if (Cascade >= Maho::KVoxelSdfClipmapMaxCascades || !ClipmapTextures[Cascade].IsValid())
	{
		return false;
	}
	// A BLOCKING one-shot upload is allowed exactly here, at INIT time: the device has not drawn a frame
	// yet, so there is nothing to stall. The alternative -- leaving the image undefined until the first
	// frame -- is precisely VX-01: a consumer that sampled before that frame read driver garbage.
	if (!InRHI.UploadTexture(ClipmapTextures[Cascade], EmptyBytes))
	{
		MAHO_LOG_ERROR("VoxelSDF", "clipmap cascade {} could not be initialised to +MaxDistance", Cascade);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventResourceLost, 600,
			"a clipmap cascade could not be cleared to +MaxDistance; its handle stays invalid");
		return false;
	}
	Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::UploadedBytes,
		static_cast<std::uint64_t>(EmptyBytes.size()));
	return true;
}

bool FVoxelSdfModule::EnsureClipmapResetBuffer(Maho::IRHI& InRHI)
{
	if (ClipmapResetBuffer.IsValid())
	{
		return true;
	}
	const std::uint64_t Texels = static_cast<std::uint64_t>(Config.ClipmapResolution)
		* Config.ClipmapResolution * Config.ClipmapResolution;
	if (Texels == 0u)
	{
		return false;
	}

	Maho::FRHIBufferDesc Desc{};
	Desc.SizeBytes = Texels;
	Desc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
	// PERSISTENTLY MAPPED: filling it is a `memcpy` + flush, so even the reset does not touch
	// `GetBlockingUploadCount()`. All four cascades share it: its content is constant `255`, so it is
	// written once and only ever READ by the recorded copy.
	Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	Desc.DebugName = "VoxelSDF.ClipmapReset";
	ClipmapResetBuffer = InRHI.CreateBuffer(Desc);
	if (!ClipmapResetBuffer.IsValid())
	{
		MAHO_LOG_ERROR("VoxelSDF", "the clipmap reset source buffer creation failed");
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		return false;
	}

	const std::vector<std::byte> Empty(static_cast<std::size_t>(Texels),
		std::byte{ KVoxelSdfEmptyTexel });
	if (!InRHI.UploadBuffer(ClipmapResetBuffer, std::as_bytes(std::span<const std::byte>(Empty))))
	{
		MAHO_LOG_ERROR("VoxelSDF", "the clipmap reset source buffer could not be filled");
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		return false;
	}
	return true;
}

bool FVoxelSdfModule::EnsureGpuResources()
{
	if (RHI == nullptr)
	{
		return false;
	}

	if (!IndirectionTexture.IsValid())
	{
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = Config.BricksX;
		Desc.Height    = Config.BricksY;
		Desc.Depth     = Config.BricksZ;
		Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
		Desc.Format    = Maho::ERHIFormat::R32_UInt;
		Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
		Desc.DebugName = "VoxelSDF.Indirection";
		IndirectionTexture = RHI->CreateTexture(Desc);
		if (!IndirectionTexture.IsValid())
		{
			MAHO_LOG_ERROR("VoxelSDF", "the L1 indirection 3D texture creation failed");
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
			return false;
		}
	}

	if (!BrickPoolTexture.IsValid())
	{
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = Config.BricksX * Maho::KVoxelBrickPhysical;
		Desc.Height    = Config.BricksY * Maho::KVoxelBrickPhysical;
		Desc.Depth     = Config.BricksZ * Maho::KVoxelBrickPhysical;
		Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
		Desc.Format    = Maho::ERHIFormat::R8_UNorm;
		// `Storage` is the usage a future GPU bake / edit pass needs; `TransferDst` what the non-blocking
		// upload needs; `Sampled` what every consumer needs. One texture, three mechanisms.
		Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
			| Maho::ERHITextureUsage::TransferDst;
		Desc.DebugName = "VoxelSDF.BrickPool";
		BrickPoolTexture = RHI->CreateTexture(Desc);
		if (!BrickPoolTexture.IsValid())
		{
			MAHO_LOG_ERROR("VoxelSDF", "the L2 brick-pool 3D texture creation failed");
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
			return false;
		}
	}

	// ── VX-01: create EVERY cascade and immediately make it a DEFINED empty field ────────────────
	const std::uint64_t ClipmapTexels = static_cast<std::uint64_t>(Config.ClipmapResolution)
		* Config.ClipmapResolution * Config.ClipmapResolution;
	if (ClipmapTexels == 0u)
	{
		return false;
	}
	const std::vector<std::byte> Empty(static_cast<std::size_t>(ClipmapTexels),
		std::byte{ KVoxelSdfEmptyTexel });
	{
		const std::lock_guard Lock(ClipmapMutex);
		for (std::uint32_t Cascade = 0; Cascade < Maho::KVoxelSdfClipmapMaxCascades; ++Cascade)
		{
			if (Cascade >= Config.ClipmapCascadeCount)
			{
				ClipmapValid[Cascade]  = false;
				bPendingClear[Cascade] = false;
				ClearEpoch[Cascade]    = 0;
				continue;
			}
			if (!ClipmapTextures[Cascade].IsValid())
			{
				ClipmapTextures[Cascade] = RHI->CreateTexture(MakeClipmapTextureDesc(Cascade));
				if (!ClipmapTextures[Cascade].IsValid())
				{
					MAHO_LOG_ERROR("VoxelSDF", "clipmap cascade {} creation failed", Cascade);
					Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
					Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventResourceLost, 60,
						"a clipmap cascade texture could not be created; its handle stays invalid");
					ClipmapValid[Cascade]  = false;
					bPendingClear[Cascade] = false;
					ClearEpoch[Cascade]    = 0;
					return false;
				}
				// The gate stays CLOSED until the fill below succeeded: an allocation is not a field.
				ClipmapValid[Cascade]  = false;
				bPendingClear[Cascade] = true;
				ClearEpoch[Cascade]    = 0;
			}
			if (bPendingClear[Cascade] || !ClipmapValid[Cascade])
			{
				if (!UploadEmptyClipmap(*RHI, Cascade,
						std::as_bytes(std::span<const std::byte>(Empty))))
				{
					ClipmapValid[Cascade]  = false;
					bPendingClear[Cascade] = true;
					return false;
				}
				bPendingClear[Cascade] = false;
				ClearEpoch[Cascade]    = 0;
				ClipmapValid[Cascade]  = true;
			}
		}
	}

	bool bAllStagingReady = true;
	for (const FStagingSlot& Slot : StagingSlots)
	{
		bAllStagingReady = bAllStagingReady && Slot.Buffer.IsValid();
	}
	if (!bAllStagingReady)
	{
		const std::uint64_t StagingBytes = GetStagingBytes();
		for (std::size_t SlotIndex = 0; SlotIndex < KVoxelSdfStagingSlots; ++SlotIndex)
		{
			if (StagingSlots[SlotIndex].Buffer.IsValid())
			{
				continue;
			}
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = StagingBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
			// PERSISTENTLY MAPPED: writing a volume into staging is a `memcpy` + flush, never a staged
			// upload, so a streaming frame never increments `GetBlockingUploadCount()`.
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "VoxelSDF.Staging";
			StagingSlots[SlotIndex].Buffer        = RHI->CreateBuffer(Desc);
			StagingSlots[SlotIndex].InFlightEpoch = 0;
			if (!StagingSlots[SlotIndex].Buffer.IsValid())
			{
				MAHO_LOG_ERROR("VoxelSDF", "staging buffer {} creation failed", SlotIndex);
				Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
				return false;
			}
		}
	}

	// The runtime reset source is created eagerly: a teleport must never have to allocate inside a frame.
	if (!EnsureClipmapResetBuffer(*RHI))
	{
		return false;
	}
	return true;
}

bool FVoxelSdfModule::Initialize(const Maho::FVoxelSdfConfig& InConfig)
{
	if (bInitialized)
	{
		return true;
	}
	// The host creates its DEVICE after the module batch is installed, so this is where an `IRHI` /
	// `IRenderService` that appeared in the meantime is picked up.
	RebindOptionalServices();
	if (RHI == nullptr)
	{
		MAHO_LOG_ERROR("VoxelSDF", "Initialize needs an IRHI (the CPU surface is available without one)");
		return false;
	}

	NormalizeConfig(InConfig);
	{
		const std::lock_guard Lock(InstancesMutex);
		Instances.clear();
	}
	Stats.Reset();
	StagingCursor = 0;
	for (FStagingSlot& Slot : StagingSlots)
	{
		Slot.InFlightEpoch = 0;
	}
	{
		const std::lock_guard Lock(UploadMutex);
		for (std::vector<std::uint32_t>& Scratch : IndirectionScratch)
		{
			Scratch.clear();
		}
		for (std::vector<std::uint8_t>& Scratch : PoolScratch)
		{
			Scratch.clear();
		}
	}

	const std::uint32_t Resolution = Config.ClipmapResolution;
	{
		const std::lock_guard Lock(ClipmapMutex);
		for (std::uint32_t Cascade = 0; Cascade < Maho::KVoxelSdfClipmapMaxCascades; ++Cascade)
		{
			Maho::FVoxelClipmapCascade& Info = Cascades[Cascade];
			Info = Maho::FVoxelClipmapCascade{};
			Info.Radius         = Config.ClipmapRadius[Cascade];
			Info.VoxelSize      = (2.0f * Info.Radius) / static_cast<float>(Resolution);
			Info.Origin         = Maho::FVec3{};
			Info.OriginVoxels[0] = 0;
			Info.OriginVoxels[1] = 0;
			Info.OriginVoxels[2] = 0;
			Info.FullBakeOriginVoxels[0] = 0;
			Info.FullBakeOriginVoxels[1] = 0;
			Info.FullBakeOriginVoxels[2] = 0;
			Info.ScrollOffsetVoxels[0]   = 0;
			Info.ScrollOffsetVoxels[1]   = 0;
			Info.ScrollOffsetVoxels[2]   = 0;
			Info.bFullRecapture          = false;
			Info.RecaptureReason         = Maho::EVoxelClipmapRecaptureReason::None;
			Info.bClipmapValid           = false;
			CascadePlaced[Cascade]       = false;
			ClipmapValid[Cascade]        = false;
			bPendingClear[Cascade]       = false;
			ClearEpoch[Cascade]          = 0;
		}
	}

	if (!EnsureGpuResources())
	{
		ReleaseGpuResources(*RHI);
		return false;
	}

	// ── Wave 3: the L1 compose + the L3 ladder start from a clean slate ──────────────────────────
	{
		const std::lock_guard Lock(ComposeMutex);
		ComposeObjects.clear();
		ComposePackedCameraPos = Maho::FVec3{};
		bComposeObjectsDirty   = true;
		for (FPendingCompose& Pending : PendingCompose)
		{
			Pending = FPendingCompose{};
		}
	}
	{
		const std::lock_guard Lock(AssetsMutex);
		Assets.clear();
		AssetArenaBytes.clear();
		AssetArenaBytes.shrink_to_fit();
		AssetArenaCapacity = 0u;
		AssetArenaUsed     = 0u;
		NextAssetId = 1u;
	}
	StreamingFrame = 0u;
	bStreamingCameraValid = false;
	StreamedCameraPos     = Maho::FVec3{};
	if (Config.bEnableSdfMipStreaming)
	{
		Streamer.Initialize(Config.SdfMipPageCount);
	}
	// The unified instance table (the L1 INPUT) is reset with the instance list: a pre-Wave-3 caller that
	// never registers an asset still lands here, which is what makes `InstanceCount` and the table agree.
	StreamingAccess.Bind();
	StreamingAccess.Instances().Reserve(Maho::KVoxelSdfMaxInstances);
	{
		const std::lock_guard Lock(InstancesMutex);
		InstanceHandles.clear();
	}
	// The compose pipelines are built LAZILY (a device that cannot write an R8 3D storage image must not
	// fail `Initialize`, it must degrade), and `EnsureComposeResources` needs `bInitialized` -- it is
	// called at the very end of this function, after the flag is raised.

	Stats.ClipmapCascadeCount.store(Config.ClipmapCascadeCount, std::memory_order_relaxed);
	Stats.GpuIndirectionTexels.store(
		static_cast<std::uint64_t>(Config.BricksX) * Config.BricksY * Config.BricksZ,
		std::memory_order_relaxed);
	Stats.GpuPoolTexels.store(static_cast<std::uint64_t>(Config.BricksX * Maho::KVoxelBrickPhysical)
			* (Config.BricksY * Maho::KVoxelBrickPhysical)
			* (Config.BricksZ * Maho::KVoxelBrickPhysical),
		std::memory_order_relaxed);
	Stats.GpuClipmapTexels.store(static_cast<std::uint64_t>(Config.ClipmapCascadeCount) * Resolution
			* Resolution * Resolution,
		std::memory_order_relaxed);

	bInitialized = true;
	// NOW the compose can be attempted: `EnsureComposeResources` refuses to run before `Initialize` has
	// finished (it needs the textures' descriptors and the arena).
	(void)EnsureComposeResources();
	MAHO_LOG_INFO("VoxelSDF",
		"GPU initialized: L1 {}x{}x{} R32_UInt, L2 {}^3 R8_UNorm, {} clipmap cascade(s) of {}^3 R8_UNorm "
		"(each cleared to +MaxDistance = 255 before its handle is exposed)",
		Config.BricksX, Config.BricksY, Config.BricksZ, Config.BricksX * Maho::KVoxelBrickPhysical,
		Config.ClipmapCascadeCount, Resolution);
	return true;
}

void FVoxelSdfModule::Shutdown()
{
	// A SECOND `Shutdown` (the service's own, then the module manager's at exit) must not touch the
	// device: `ReleaseGpuResources` asks it for its frame epoch, and by then the `RHI` plugin may already
	// be gone. `ReleaseGpuResources` clears the optional service pointers, so this guard is what turns a
	// double teardown into a no-op instead of a use-after-free.
	if (RHI != nullptr && bInitialized)
	{
		ReleaseGpuResources(*RHI);
	}
	bInitialized = false;
}

bool FVoxelSdfModule::IsInitialized() const noexcept
{
	return bInitialized;
}

void FVoxelSdfModule::ReleaseGpuResources(Maho::IRHI& InRHI)
{
	// IDEMPOTENT: every handle is retired exactly once and cleared, so the renderer's `ReleaseResources`
	// and this module's `Shutdown` can both call it in either order.
	//
	// VX-08: a handle whose last submit may still be in flight is NOT destroyed immediately -- it is
	// handed to the epoch-gated queue with the epoch it was submitted in, and released only once
	// `IRHI::IsFrameEpochComplete` confirms the GPU is done. An idle device is released on the spot so the
	// "0 leaked GPU handles" gate is exact rather than "eventually".
	const std::uint64_t SubmitEpoch = InRHI.GetCurrentFrameEpoch();
	{
		const std::lock_guard Lock(ClipmapMutex);
		if (IndirectionTexture.IsValid())
		{
			DeferredDestroy.EnqueueTexture(IndirectionTexture, SubmitEpoch, InRHI);
		}
		IndirectionTexture = {};
		if (BrickPoolTexture.IsValid())
		{
			DeferredDestroy.EnqueueTexture(BrickPoolTexture, SubmitEpoch, InRHI);
		}
		BrickPoolTexture = {};
		for (std::uint32_t Cascade = 0; Cascade < Maho::KVoxelSdfClipmapMaxCascades; ++Cascade)
		{
			if (ClipmapTextures[Cascade].IsValid())
			{
				DeferredDestroy.EnqueueTexture(ClipmapTextures[Cascade], SubmitEpoch, InRHI);
			}
			ClipmapTextures[Cascade] = {};
			ClipmapValid[Cascade]    = false;
			bPendingClear[Cascade]   = false;
			ClearEpoch[Cascade]      = 0;
			CascadePlaced[Cascade]   = false;
			Cascades[Cascade].bClipmapValid  = false;
			Cascades[Cascade].bFullRecapture = false;
			Cascades[Cascade].RecaptureReason = Maho::EVoxelClipmapRecaptureReason::None;
		}
		if (ClipmapResetBuffer.IsValid())
		{
			DeferredDestroy.EnqueueBuffer(ClipmapResetBuffer, SubmitEpoch, InRHI);
		}
		ClipmapResetBuffer = {};
	}
	{
		const std::lock_guard Lock(UploadMutex);
		for (FStagingSlot& Slot : StagingSlots)
		{
			if (Slot.Buffer.IsValid())
			{
				DeferredDestroy.EnqueueBuffer(Slot.Buffer, SubmitEpoch, InRHI);
			}
			Slot.Buffer        = {};
			Slot.InFlightEpoch = 0;
		}
		StagingCursor = 0;
		for (std::vector<std::uint32_t>& Scratch : IndirectionScratch)
		{
			Scratch.clear();
			Scratch.shrink_to_fit();
		}
		for (std::vector<std::uint8_t>& Scratch : PoolScratch)
		{
			Scratch.clear();
			Scratch.shrink_to_fit();
		}
	}
	{
		const std::lock_guard Lock(InstancesMutex);
		Instances.clear();
		InstanceHandles.clear();
	}

	// ── Wave 3 teardown: the compose pipelines, their buffers, the L3 pool and the asset arena ─────
	// Every handle goes through the SAME epoch-gated queue as the 3D textures above, so "0 leaked GPU
	// handles" stays exact for the Wave 3 resources too.
	{
		const std::lock_guard Lock(UploadMutex);
		if (DirtyStagingBuffer.IsValid())
		{
			DeferredDestroy.EnqueueBuffer(DirtyStagingBuffer, SubmitEpoch, InRHI);
		}
		DirtyStagingBuffer   = {};
		DirtyStagingEpoch    = 0u;
		DirtyStagingCapacity = 0u;
		DirtyUploadScratch.clear();
		DirtyUploadScratch.shrink_to_fit();
	}
	{
		const std::lock_guard Lock(ComposeMutex);
		if (ComposeObjectBuffer.IsValid())
		{
			DeferredDestroy.EnqueueBuffer(ComposeObjectBuffer, SubmitEpoch, InRHI);
		}
		ComposeObjectBuffer = {};
		for (Maho::FRHIBufferHandle& Cull : CullBuffers)
		{
			if (Cull.IsValid())
			{
				DeferredDestroy.EnqueueBuffer(Cull, SubmitEpoch, InRHI);
			}
			Cull = {};
		}
		ComposeObjects.clear();
		ComposeObjects.shrink_to_fit();
		bComposeObjectsDirty = true;
		for (FPendingCompose& Pending : PendingCompose)
		{
			Pending = FPendingCompose{};
		}
	}
	{
		const std::lock_guard Lock(AssetsMutex);
		if (AssetArenaBuffer.IsValid())
		{
			DeferredDestroy.EnqueueBuffer(AssetArenaBuffer, SubmitEpoch, InRHI);
		}
		AssetArenaBuffer = {};
		AssetArenaBytes.clear();
		AssetArenaBytes.shrink_to_fit();
		AssetArenaCapacity = 0u;
		AssetArenaUsed     = 0u;
		Assets.clear();
		NextAssetId = 1u;
	}
	// The pipelines are destroyed directly: a compute pipeline carries no in-flight image, and
	// `DestroyComputePipeline` is what every other Wave-3 feature does at release time.
	if (CullPipeline.IsValid())
	{
		InRHI.DestroyComputePipeline(CullPipeline);
		CullPipeline = {};
	}
	if (CompositePipeline.IsValid())
	{
		InRHI.DestroyComputePipeline(CompositePipeline);
		CompositePipeline = {};
	}
	bComposeSupported   = false;
	bComposeAttempted   = false;
	bIndirectionShaderRead = false;
	bBrickPoolShaderRead   = false;
	LastCameraWorldPos  = Maho::FVec3{};
	for (bool& Recorded : bClearRecordedThisFrame)
	{
		Recorded = false;
	}
	StreamingFrame      = 0u;
	bStreamingCameraValid = false;
	Streamer = Maho::VoxelSdfDetail::FSdfMipStreamer{};

	Stats.Reset();
	bInitialized = false;

	(void)DeferredDestroy.Flush(InRHI);
	if (!DeferredDestroy.IsEmpty() && InRHI.IsFrameEpochComplete(InRHI.GetCurrentFrameEpoch()))
	{
		// The device is provably idle (every submitted epoch is complete), which is exactly the
		// precondition `FlushAllAfterWaitIdle` documents -- without issuing a stall of our own.
		(void)DeferredDestroy.FlushAllAfterWaitIdle(InRHI);
	}
	if (!DeferredDestroy.IsEmpty())
	{
		const std::size_t Pending = DeferredDestroy.GetPendingCount();
		MAHO_LOG_WARN("VoxelSDF",
			"{} GPU handle(s) retired while the device was still busy; they will be released by the next "
			"epoch-complete flush instead of being destroyed under a live submit",
			Pending);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::DeferredDrains, Pending);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventResourceLost, 600,
			"VoxelSDF retired GPU handles while the device was busy (epoch-gated release pending)");
	}

	// DROP the optional services. `VoxelSDF` declares NO module dependency (that is what lets it install in
	// a process with no device at all), so the `RHI` / `Render` it probed at run time can be unloaded
	// BEFORE this plugin is torn down. Keeping the pointer would then make the module-level `Shutdown`
	// hand a DEAD device to `ReleaseGpuResources`, which asks it for its frame epoch -- a use-after-free
	// that only shows up at process exit. Clearing them here makes a second release a structural no-op;
	// `Initialize` re-probes through `RebindOptionalServices()`.
	RHI    = nullptr;
	Render = nullptr;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU sparse volume upload (non-blocking)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FVoxelSdfModule::BuildDenseUploadImages(const Maho::FSparseVoxelVolume& Volume,
	std::vector<std::uint32_t>& OutIndirection, std::vector<std::uint8_t>& OutPool) const
{
	const std::uint32_t BricksX = Config.BricksX;
	const std::uint32_t BricksY = Config.BricksY;
	const std::uint32_t BricksZ = Config.BricksZ;
	constexpr std::uint32_t KPhysical = Maho::KVoxelBrickPhysical;
	const std::uint32_t PoolX = BricksX * KPhysical;
	const std::uint32_t PoolY = BricksY * KPhysical;

	OutIndirection.assign(static_cast<std::size_t>(BricksX) * BricksY * BricksZ, 0u);
	OutPool.assign(static_cast<std::size_t>(PoolX) * PoolY * (BricksZ * KPhysical), std::uint8_t{ 0 });

	for (std::uint32_t BrickZ = 0; BrickZ < BricksZ; ++BrickZ)
	{
		for (std::uint32_t BrickY = 0; BrickY < BricksY; ++BrickY)
		{
			for (std::uint32_t BrickX = 0; BrickX < BricksX; ++BrickX)
			{
				const std::uint32_t Index = (BrickZ * BricksY + BrickY) * BricksX + BrickX;
				const bool          bInside = BrickX < Volume.BricksX && BrickY < Volume.BricksY
					&& BrickZ < Volume.BricksZ;
				if (!bInside)
				{
					// A cell outside the source volume stays `Empty` (0): it decodes to `+MaxDistance`,
					// i.e. "no surface here", never to a garbage byte from an uninitialised pool.
					OutIndirection[Index] = 0u;
					continue;
				}
				const std::uint32_t SourceIndex =
					(BrickZ * Volume.BricksY + BrickY) * Volume.BricksX + BrickX;
				const std::uint32_t Entry = Volume.Indirection[SourceIndex];
				OutIndirection[Index]     = Entry;
				if (Maho::GetVoxelBrickState(Entry) != Maho::EVoxelBrickState::Allocated)
				{
					continue;
				}
				const std::uint32_t Slot = Volume.BrickPoolIndex[SourceIndex];
				if (Slot == Maho::FSparseVoxelVolume::KInvalidPoolSlot)
				{
					continue;
				}
				const std::uint8_t* BlockBytes = Volume.BrickPool.data()
					+ static_cast<std::size_t>(Slot) * Maho::KVoxelBrickTexels;
				for (std::uint32_t PhysicalZ = 0; PhysicalZ < KPhysical; ++PhysicalZ)
				{
					for (std::uint32_t PhysicalY = 0; PhysicalY < KPhysical; ++PhysicalY)
					{
						// The dense pool address is `(Brick.xyz * 8)`: the SAME coordinate the level-1
						// entry carries, which is why the shader needs no second indirection level.
						const std::size_t DestinationRow =
							(static_cast<std::size_t>(BrickZ * KPhysical + PhysicalZ) * PoolY
								+ (BrickY * KPhysical + PhysicalY))
							* PoolX
							+ BrickX * KPhysical;
						const std::size_t SourceRow =
							(static_cast<std::size_t>(PhysicalZ) * KPhysical + PhysicalY) * KPhysical;
						for (std::uint32_t PhysicalX = 0; PhysicalX < KPhysical; ++PhysicalX)
						{
							OutPool[DestinationRow + PhysicalX] = BlockBytes[SourceRow + PhysicalX];
						}
					}
				}
			}
		}
	}
}

bool FVoxelSdfModule::IsStagingSlotBusy(std::size_t SlotIndex, const Maho::IRHI& InRHI) const noexcept
{
	if (SlotIndex >= KVoxelSdfStagingSlots)
	{
		return false;
	}
	const std::uint64_t InFlight = StagingSlots[SlotIndex].InFlightEpoch;
	if (InFlight == 0u)
	{
		return false; // never recorded: the slot owns no GPU work at all
	}
	// VX-08: the gate is a MONOTONIC epoch compare, not "I believe the host waited the fence".
	return !InRHI.IsFrameEpochComplete(InFlight);
}

bool FVoxelSdfModule::UploadSparseVolumeToGpu(Maho::IRHI& Rhi, const Maho::FSparseVoxelVolume& Volume,
	Maho::IRHICommandList& List)
{
	if (!bInitialized || !IndirectionTexture.IsValid() || !BrickPoolTexture.IsValid())
	{
		MAHO_LOG_ERROR("VoxelSDF", "UploadSparseVolumeToGpu before Initialize");
		return false;
	}
	if (!Volume.IsValid() || Volume.BricksX > Config.BricksX || Volume.BricksY > Config.BricksY
		|| Volume.BricksZ > Config.BricksZ)
	{
		MAHO_LOG_ERROR("VoxelSDF",
			"the volume's {}x{}x{} bricks do not fit the configured {}x{}x{} budget", Volume.BricksX,
			Volume.BricksY, Volume.BricksZ, Config.BricksX, Config.BricksY, Config.BricksZ);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		return false;
	}

	// ONE upload at a time. This is what makes the staging slot AND its per-slot scratch genuinely
	// non-shared (VX-08): the slot is handed out, filled and stamped with its epoch before the lock is
	// released, so a second recording thread can never observe / overwrite a half-built image. The dense
	// expansion below is O(pool) already, so the serialization costs nothing measurable and buys the
	// simplest provably race-free design until VX-03 replaces this path with a dirty-brick scatter.
	const std::lock_guard UploadLock(UploadMutex);

	std::size_t SlotIndex = KVoxelSdfStagingSlots;
	for (std::size_t Attempt = 0; Attempt < KVoxelSdfStagingSlots; ++Attempt)
	{
		const std::size_t Candidate = (StagingCursor + Attempt) % KVoxelSdfStagingSlots;
		if (!StagingSlots[Candidate].Buffer.IsValid() || IsStagingSlotBusy(Candidate, Rhi))
		{
			continue;
		}
		SlotIndex = Candidate;
		break;
	}
	if (SlotIndex == KVoxelSdfStagingSlots)
	{
		// Every slot still has a copy the GPU has not finished reading. Refusing is the CORRECT answer:
		// overwriting one would corrupt the previous frame's upload (the classic "random bricks" bug).
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::DeferredDrains);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventStagingBusy, 600,
			"every VoxelSDF staging slot was still in flight; the upload was deferred to a later frame");
		MAHO_LOG_WARN("VoxelSDF",
			"all {} staging slots are still in flight; this upload was refused instead of overwriting one",
			KVoxelSdfStagingSlots);
		return false;
	}
	StagingCursor = (SlotIndex + 1) % KVoxelSdfStagingSlots;

	std::vector<std::uint32_t>& IndirectionImage = IndirectionScratch[SlotIndex];
	std::vector<std::uint8_t>&  PoolImage        = PoolScratch[SlotIndex];
	BuildDenseUploadImages(Volume, IndirectionImage, PoolImage);
	const std::uint64_t IndirectionBytes =
		static_cast<std::uint64_t>(IndirectionImage.size()) * sizeof(std::uint32_t);
	const std::uint64_t PoolBytes = static_cast<std::uint64_t>(PoolImage.size());

	const Maho::FRHIBufferHandle Staging = StagingSlots[SlotIndex].Buffer;
	if (!Staging.IsValid())
	{
		return false;
	}

	// A persistently mapped memcpy -- NOT a blocking upload, and never counted as one.
	if (!Rhi.UploadBuffer(Staging,
			std::as_bytes(std::span<const std::uint32_t>(IndirectionImage.data(),
				IndirectionImage.size())),
			0u))
	{
		MAHO_LOG_ERROR("VoxelSDF", "the L1 staging write failed");
		return false;
	}
	if (!PoolImage.empty()
		&& !Rhi.UploadBuffer(Staging,
			std::as_bytes(std::span<const std::uint8_t>(PoolImage.data(), PoolImage.size())),
			IndirectionBytes))
	{
		MAHO_LOG_ERROR("VoxelSDF", "the L2 staging write failed");
		return false;
	}

	const Maho::FRHITextureCopyRegion WholeMip{}; // `{0,0,0}` == the FULL mip of a 3D texture

	List.TransitionTexture(IndirectionTexture, Maho::ERHITextureState::Undefined,
		Maho::ERHITextureState::TransferDst);
	List.CopyBufferToTexture(Staging, IndirectionTexture, WholeMip, 0u);
	List.TransitionTexture(IndirectionTexture, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);

	List.TransitionTexture(BrickPoolTexture, Maho::ERHITextureState::Undefined,
		Maho::ERHITextureState::TransferDst);
	List.CopyBufferToTexture(Staging, BrickPoolTexture, WholeMip, IndirectionBytes);
	List.TransitionTexture(BrickPoolTexture, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);

	// The slot is bound to the submission this recording will JOIN: `GetCurrentFrameEpoch()` is the last
	// ACCEPTED frame, and the next `SubmitFrameAndPresent` stamps exactly that + 1 on the list we are
	// recording into. Being one epoch conservative is harmless; being one epoch optimistic would let a
	// later upload overwrite staging while the GPU still reads it.
	StagingSlots[SlotIndex].InFlightEpoch = Rhi.GetCurrentFrameEpoch() + 1u;

	Stats.UploadCount.fetch_add(1u, std::memory_order_relaxed);
	Stats.StoreFrom(Volume.ComputeStats());
	Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::UploadedBytes,
		IndirectionBytes + PoolBytes);

	// VX-03: a FULL upload is a superset of the dirty set, so the incremental path may take over from now
	// on. The flags are written under the lock this function ALREADY holds (`UploadLock` above) -- taking
	// it twice would deadlock, and the layout tracking has to be updated while the copies are being
	// recorded anyway.
	bIndirectionShaderRead = true;
	bBrickPoolShaderRead   = true;
	Stats.PendingDirtyBricks.store(0u, std::memory_order_relaxed);
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 3 / VX-03: the dirty-brick scatter (one `CopyBufferToTexture` region per changed brick)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVoxelSdfModule::UploadDirtyBricksToGpu(Maho::IRHI& Rhi, Maho::FSparseVoxelVolume& Volume,
	Maho::IRHICommandList& List)
{
	if (!bInitialized || !IndirectionTexture.IsValid() || !BrickPoolTexture.IsValid())
	{
		MAHO_LOG_ERROR("VoxelSDF", "UploadDirtyBricksToGpu before Initialize");
		return false;
	}
	if (!Volume.IsValid() || Volume.BricksX > Config.BricksX || Volume.BricksY > Config.BricksY
		|| Volume.BricksZ > Config.BricksZ)
	{
		MAHO_LOG_ERROR("VoxelSDF",
			"the dirty upload's {}x{}x{} bricks do not fit the configured {}x{}x{} budget", Volume.BricksX,
			Volume.BricksY, Volume.BricksZ, Config.BricksX, Config.BricksY, Config.BricksZ);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		return false;
	}
	if (!Volume.HasDirtyBricks())
	{
		Stats.PendingDirtyBricks.store(0u, std::memory_order_relaxed);
		return true; // nothing changed: a legal no-op, not a failure
	}

	// A dirty-ONLY upload is correct only when the two textures already hold this volume's baseline: an
	// incremental write into an uninitialised pool would leave every untouched brick undefined.
	{
		const std::lock_guard Lock(UploadMutex);
		if (!bIndirectionShaderRead || !bBrickPoolShaderRead)
		{
			MAHO_LOG_WARN("VoxelSDF",
				"UploadDirtyBricksToGpu needs the FULL UploadSparseVolumeToGpu first (the textures have no "
				"baseline yet); {} dirty brick(s) stay queued",
				Volume.GetDirtyBrickCount());
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::StaleFeedback);
			return false;
		}
	}

	const std::lock_guard Lock(UploadMutex);

	// ── VX-08 gate for THIS buffer: a slot whose copy has not completed is never overwritten ──────
	if (DirtyStagingEpoch != 0u && !Rhi.IsFrameEpochComplete(DirtyStagingEpoch))
	{
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::DeferredDrains);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventStagingBusy, 600,
			"the VoxelSDF dirty staging buffer is still in flight; the upload was deferred");
		return false;
	}

	// ── The staging buffer: sized by the TIGHTER of the two budgets, created once ─────────────────
	// `PerFrameUploadBytes` bounds the bytes and `MaxDirtyBricksPerUpload` bounds the recorded copies, so
	// the buffer only ever has to hold `min(bytes, bricks * 516)`. The `516` is the PUBLIC
	// `GetDirtyBrickUploadBytes()` (512 B block + 4 B level-1 word) -- a freed brick costs only its entry,
	// so this is the worst case, which is what a capacity needs.
	constexpr std::uint64_t KMaxPerBrick = Maho::FSparseVoxelVolume::GetDirtyBrickUploadBytes();
	const std::uint64_t BrickBudget = (std::min)(Config.PerFrameUploadBytes,
		static_cast<std::uint64_t>(Config.MaxDirtyBricksPerUpload) * KMaxPerBrick);
	if (!DirtyStagingBuffer.IsValid() || DirtyStagingCapacity < BrickBudget)
	{
		if (DirtyStagingBuffer.IsValid())
		{
			// A re-size retires the old buffer through the epoch-gated queue: its last copy may still read it.
			DeferredDestroy.EnqueueBuffer(DirtyStagingBuffer, Rhi.GetCurrentFrameEpoch(), Rhi);
			DirtyStagingBuffer = {};
		}
		Maho::FRHIBufferDesc Desc{};
		Desc.SizeBytes = BrickBudget;
		Desc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
		// Persistently mapped: packing the dirty set is a memcpy + flush, never a staged upload, so this
		// path never moves `IRHI::GetBlockingUploadCount()` either.
		Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		Desc.DebugName = "VoxelSDF.DirtyStaging";
		DirtyStagingBuffer   = Rhi.CreateBuffer(Desc);
		DirtyStagingCapacity = BrickBudget;
		if (!DirtyStagingBuffer.IsValid())
		{
			MAHO_LOG_ERROR("VoxelSDF", "the dirty-brick staging buffer creation failed");
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
			return false;
		}
	}

	// ── Pack ONLY the changed bricks: `[u32 L1 entry][512 B pool block]` for an ALLOCATED brick, and a
	//    bare `[u32 L1 entry]` for one that became Empty / Solid (its pool block is never read again) ──
	struct FDirtyCopy
	{
		std::uint32_t BrickX = 0u;
		std::uint32_t BrickY = 0u;
		std::uint32_t BrickZ = 0u;
		std::uint32_t EntryByteOffset = 0u;
		/// @brief `0xFFFFFFFF` when the brick owns no block (nothing to copy into the pool).
		std::uint32_t BlockByteOffset = 0xFFFFFFFFu;
	};
	std::vector<FDirtyCopy> Copies;
	Copies.reserve((std::min)(Volume.DirtyBrickIndices.size(),
		static_cast<std::size_t>(Config.MaxDirtyBricksPerUpload)));

	DirtyUploadScratch.clear();
	DirtyUploadScratch.reserve(static_cast<std::size_t>(BrickBudget));
	std::uint64_t Packed = 0u;
	for (const std::uint32_t Index : Volume.DirtyBrickIndices)
	{
		if (Copies.size() >= Config.MaxDirtyBricksPerUpload)
		{
			break;
		}
		std::uint32_t BrickX = 0u;
		std::uint32_t BrickY = 0u;
		std::uint32_t BrickZ = 0u;
		if (!Volume.DecodeBrickIndex(Index, BrickX, BrickY, BrickZ))
		{
			continue; // a stale index can only come from a hand-built volume: skip it, never crash
		}
		const std::uint32_t Slot = Volume.BrickPoolIndex[Index];
		const bool          bHasBlock = Slot != Maho::FSparseVoxelVolume::KInvalidPoolSlot;
		const std::uint64_t Cost      = sizeof(std::uint32_t)
			+ (bHasBlock ? static_cast<std::uint64_t>(Maho::KVoxelBrickTexels) : 0u);
		if ((Packed + Cost) > BrickBudget)
		{
			break; // the budget cut the set short: the rest stays queued for the next call
		}

		FDirtyCopy Copy;
		Copy.BrickX = BrickX;
		Copy.BrickY = BrickY;
		Copy.BrickZ = BrickZ;
		Copy.EntryByteOffset = static_cast<std::uint32_t>(Packed);

		const std::uint32_t Entry = Volume.Indirection[Index];
		DirtyUploadScratch.resize(static_cast<std::size_t>(Packed) + sizeof(std::uint32_t));
		std::memcpy(DirtyUploadScratch.data() + Packed, &Entry, sizeof(std::uint32_t));
		Packed += sizeof(std::uint32_t);

		if (bHasBlock)
		{
			Copy.BlockByteOffset = static_cast<std::uint32_t>(Packed);
			const std::uint8_t* Block = Volume.BrickPool.data()
				+ static_cast<std::size_t>(Slot) * Maho::KVoxelBrickTexels;
			DirtyUploadScratch.resize(static_cast<std::size_t>(Packed) + Maho::KVoxelBrickTexels);
			std::memcpy(DirtyUploadScratch.data() + Packed, Block, Maho::KVoxelBrickTexels);
			Packed += Maho::KVoxelBrickTexels;
		}
		Copies.push_back(Copy);
	}

	if (Copies.empty())
	{
		// Either nothing was uploaded because the budget cannot fit a single pair (impossible with the
		// 1 MiB floor) or the dirty list only held stale indices: both are refusals, never a silent no-op.
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventDirtyBudget, 600,
			"the dirty-brick upload packed nothing (budget or stale indices); the set stays queued");
		return false;
	}

	// ONE memcpy into the mapped staging buffer (never a blocking upload).
	if (!Rhi.UploadBuffer(DirtyStagingBuffer,
			std::as_bytes(std::span<const std::uint8_t>(DirtyUploadScratch.data(),
				DirtyUploadScratch.size())),
			0u))
	{
		MAHO_LOG_ERROR("VoxelSDF", "the dirty-brick staging write failed");
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		return false;
	}

	// ── Record the transfers: ONE region per brick (its `8^3` pool block) + ONE 1-texel region for its
	//    level-1 word. The textures hold a real baseline, so the entry layout is `ShaderRead`, NOT
	//    `Undefined` (see `bIndirectionShaderRead`'s comment). ─────────────────────────────────────
	List.TransitionTexture(IndirectionTexture, Maho::ERHITextureState::ShaderRead,
		Maho::ERHITextureState::TransferDst);
	List.TransitionTexture(BrickPoolTexture, Maho::ERHITextureState::ShaderRead,
		Maho::ERHITextureState::TransferDst);

	for (const FDirtyCopy& Copy : Copies)
	{
		Maho::FRHITextureCopyRegion EntryRegion{};
		EntryRegion.DstOffset = Maho::FRHIOffset3D{ static_cast<std::int32_t>(Copy.BrickX),
			static_cast<std::int32_t>(Copy.BrickY), static_cast<std::int32_t>(Copy.BrickZ) };
		EntryRegion.Extent    = Maho::FRHIExtent3D{ 1u, 1u, 1u };
		List.CopyBufferToTexture(DirtyStagingBuffer, IndirectionTexture, EntryRegion,
			Copy.EntryByteOffset);

		if (Copy.BlockByteOffset == 0xFFFFFFFFu)
		{
			continue;
		}
		Maho::FRHITextureCopyRegion BlockRegion{};
		BlockRegion.DstOffset = Maho::FRHIOffset3D{
			static_cast<std::int32_t>(Copy.BrickX * Maho::KVoxelBrickPhysical),
			static_cast<std::int32_t>(Copy.BrickY * Maho::KVoxelBrickPhysical),
			static_cast<std::int32_t>(Copy.BrickZ * Maho::KVoxelBrickPhysical) };
		BlockRegion.Extent = Maho::FRHIExtent3D{ Maho::KVoxelBrickPhysical, Maho::KVoxelBrickPhysical,
			Maho::KVoxelBrickPhysical };
		List.CopyBufferToTexture(DirtyStagingBuffer, BrickPoolTexture, BlockRegion,
			Copy.BlockByteOffset);
	}

	List.TransitionTexture(IndirectionTexture, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);
	List.TransitionTexture(BrickPoolTexture, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);

	// One epoch conservative, exactly like the dense path: being optimistic would let the next call
	// overwrite staging while the GPU still reads this frame's copies.
	DirtyStagingEpoch = Rhi.GetCurrentFrameEpoch() + 1u;

	// ── Drain the queue: only the bricks that really went on the wire leave the set ──────────────
	const std::size_t Uploaded = Copies.size();
	for (std::size_t Index = 0; Index < Uploaded; ++Index)
	{
		const std::uint32_t BrickIndex = Volume.DirtyBrickIndices[Index];
		const std::size_t Word = static_cast<std::size_t>(BrickIndex) >> 6u;
		if (Word < Volume.DirtyBrickBits.size())
		{
			Volume.DirtyBrickBits[Word] &= ~(1ull << (BrickIndex & 63u));
		}
	}
	Volume.DirtyBrickIndices.erase(Volume.DirtyBrickIndices.begin(),
		Volume.DirtyBrickIndices.begin() + static_cast<std::ptrdiff_t>(Uploaded));

	const std::uint64_t Remaining = Volume.DirtyBrickIndices.size();
	Stats.DirtyBrickUploads.fetch_add(Uploaded, std::memory_order_relaxed);
	Stats.DirtyBrickUploadBytes.fetch_add(Packed, std::memory_order_relaxed);
	Stats.PendingDirtyBricks.store(Remaining, std::memory_order_relaxed);
	Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::UploadedBytes, Packed);
	Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::DirtyCount, Uploaded);
	if (Remaining > 0u)
	{
		// NOT a silent truncation: the deferral is counted and warned, and the queue is the proof that the
		// next call will continue exactly where this one stopped.
		Stats.DeferredDirtyUploads.fetch_add(1u, std::memory_order_relaxed);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::DeferredDrains);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventDirtyBudget, 600,
			"the per-frame dirty-brick budget was reached; the remaining bricks stay queued");
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 3 / VX-04bc: the L1 loop (asset arena + packed objects + cull / compose compute passes)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The world AABB of an instance: its local bounds through `LocalToWorld` (8 corners, exact).
///
/// A single transformed "centre + half extent" would be wrong for a rotated instance (the AABB of a rotated
/// box is larger than the rotated box's extent vector), and an undersized cull box would silently drop an
/// object that DOES reach the ring -- a hole in the field, not a perf trade. Eight corners is 8 dot products.
void ComputeSdfInstanceWorldBounds(const Maho::FSdfInstanceDesc& Desc, Maho::FVec3& OutCenter,
	Maho::FVec3& OutExtent, float& OutRadius) noexcept
{
	Maho::FVec3 Min{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 Max{ 0.0f, 0.0f, 0.0f };
	for (int Corner = 0; Corner < 8; ++Corner)
	{
		const Maho::FVec3 Local{
			((Corner & 1) != 0) ? Desc.LocalBoundsMax.X : Desc.LocalBoundsMin.X,
			((Corner & 2) != 0) ? Desc.LocalBoundsMax.Y : Desc.LocalBoundsMin.Y,
			((Corner & 4) != 0) ? Desc.LocalBoundsMax.Z : Desc.LocalBoundsMin.Z };
		const Maho::FVec4 World = Desc.LocalToWorld * Maho::FVec4{ Local.X, Local.Y, Local.Z, 1.0f };
		if (Corner == 0)
		{
			Min = Maho::FVec3{ World.X, World.Y, World.Z };
			Max = Min;
			continue;
		}
		Min = Maho::FVec3{ (std::min)(Min.X, World.X), (std::min)(Min.Y, World.Y), (std::min)(Min.Z, World.Z) };
		Max = Maho::FVec3{ (std::max)(Max.X, World.X), (std::max)(Max.Y, World.Y), (std::max)(Max.Z, World.Z) };
	}
	OutCenter = Maho::FVec3{ (Min.X + Max.X) * 0.5f, (Min.Y + Max.Y) * 0.5f, (Min.Z + Max.Z) * 0.5f };
	OutExtent = Maho::FVec3{ (Max.X - Min.X) * 0.5f, (Max.Y - Min.Y) * 0.5f, (Max.Z - Min.Z) * 0.5f };
	OutRadius = OutExtent.Length();
}

/// @brief Squared distance from a point to an AABB (`0` inside): the L3 want-set input.
[[nodiscard]] float DistanceSqToSdfAabb(const Maho::FVec3& Point, const Maho::FVec3& Center,
	const Maho::FVec3& Extent) noexcept
{
	const float DX = (std::max)(std::fabs(Point.X - Center.X) - Extent.X, 0.0f);
	const float DY = (std::max)(std::fabs(Point.Y - Center.Y) - Extent.Y, 0.0f);
	const float DZ = (std::max)(std::fabs(Point.Z - Center.Z) - Extent.Z, 0.0f);
	return DX * DX + DY * DY + DZ * DZ;
}

bool FVoxelSdfModule::EnsureAssetArena(std::uint64_t RequiredBytes)
{
	if (RHI == nullptr)
	{
		return false;
	}
	const std::uint64_t Cap = Config.SdfAssetArenaBytes;
	const std::uint64_t Target = (std::max)(RequiredBytes, std::uint64_t{ 4096u });
	if (Target > Cap)
	{
		return false;
	}
	if (AssetArenaBuffer.IsValid() && AssetArenaCapacity >= Target)
	{
		return true;
	}

	// Grow in powers of two so a registration burst does not recreate the buffer every time.
	std::uint64_t NewBytes = (std::max)(AssetArenaCapacity, std::uint64_t{ 4096u });
	while (NewBytes < Target)
	{
		NewBytes <<= 1u;
	}
	NewBytes = (std::min)(NewBytes, Cap);

	if (AssetArenaBuffer.IsValid())
	{
		DeferredDestroy.EnqueueBuffer(AssetArenaBuffer, RHI->GetCurrentFrameEpoch(), *RHI);
		AssetArenaBuffer = {};
	}
	Maho::FRHIBufferDesc Desc{};
	Desc.SizeBytes = NewBytes;
	// `Storage` is what the compose kernel declares, and `CpuToGpu` is what makes registration a memcpy
	// instead of a staged upload (`GetBlockingUploadCount()` never moves).
	Desc.Usage     = Maho::ERHIBufferUsage::Storage;
	Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	Desc.DebugName = "VoxelSDF.AssetArena";
	AssetArenaBuffer = RHI->CreateBuffer(Desc);
	if (!AssetArenaBuffer.IsValid())
	{
		MAHO_LOG_ERROR("VoxelSDF", "the SDF asset arena ({} bytes) creation failed", NewBytes);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventAssetArenaFull, 600,
			"the SDF asset arena could not be created; instances compose as box proxies only");
		return false;
	}
	AssetArenaCapacity = NewBytes;
	// The mirror grows with the buffer and keeps every byte already handed out (append-only arena).
	AssetArenaBytes.resize(static_cast<std::size_t>(NewBytes), std::uint8_t{ 0 });
	return true;
}

std::uint32_t FVoxelSdfModule::RegisterSdfAsset(const Maho::FMeshSdfAsset& Asset)
{
	if (!Asset.IsValid())
	{
		MAHO_LOG_ERROR("VoxelSDF", "RegisterSdfAsset refused an invalid block");
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		return Maho::KSdfInvalidAssetId;
	}
	const std::uint64_t BlockBytes = static_cast<std::uint64_t>(Asset.Voxels.size());

	std::uint32_t NewId = Maho::KSdfInvalidAssetId;
	{
		const std::lock_guard Lock(AssetsMutex);
		// 4-byte aligned so a record's `AssetWordOffset == ArenaByteOffset / 4` is exact.
		const std::uint64_t Offset = (AssetArenaUsed + 3ull) & ~3ull;
		if (Offset + BlockBytes > Config.SdfAssetArenaBytes)
		{
			MAHO_LOG_ERROR("VoxelSDF",
				"the SDF asset arena is full ({} + {} > {} bytes); the block was refused", Offset, BlockBytes,
				Config.SdfAssetArenaBytes);
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
			Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventAssetArenaFull, 600,
				"the SDF asset arena is full; a block was refused instead of being truncated");
			return Maho::KSdfInvalidAssetId;
		}
		if (bInitialized && RHI != nullptr && !EnsureAssetArena(Offset + BlockBytes))
		{
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
			return Maho::KSdfInvalidAssetId;
		}
		if (AssetArenaBytes.size() < static_cast<std::size_t>(Offset + BlockBytes))
		{
			AssetArenaBytes.resize(static_cast<std::size_t>(Offset + BlockBytes), std::uint8_t{ 0 });
			AssetArenaCapacity = (std::max)(AssetArenaCapacity,
				static_cast<std::uint64_t>(AssetArenaBytes.size()));
		}
		std::memcpy(AssetArenaBytes.data() + Offset, Asset.Voxels.data(),
			static_cast<std::size_t>(BlockBytes));
		AssetArenaUsed = Offset + BlockBytes;

		FSdfAssetRecord Record;
		Record.Asset            = Asset;
		// `NextAssetId` is `std::uint64_t` (so a long-running cook cannot wrap it), while the record's id is
		// the 32-bit value the public ABI hands out. The cast is EXPLICIT and clamped-at-nothing on purpose:
		// wrapping at 2^32 registrations is not reachable (an asset costs at least a 1^3 block plus its
		// record), and an explicit narrowing keeps `/W4` clean without a `#pragma`.
		Record.AssetId          = static_cast<std::uint32_t>(NextAssetId++);
		Record.ArenaByteOffset  = Offset;
		Record.bLive            = true;
		Record.Slot             = Assets.size();
		Assets.push_back(Record);
		NewId = Record.AssetId;

		Stats.SdfAssetCount.store(Assets.size(), std::memory_order_relaxed);
		Stats.SdfAssetArenaBytesUsed.store(AssetArenaUsed, std::memory_order_relaxed);
	}

	// The GPU side: push the whole mirror. A `CpuToGpu` buffer is a memcpy, so this never touches
	// `GetBlockingUploadCount()`.
	if (bInitialized && RHI != nullptr)
	{
		const std::lock_guard Lock(AssetsMutex);
		if (AssetArenaBuffer.IsValid() && AssetArenaBytes.size() <= AssetArenaCapacity)
		{
			(void)RHI->UploadBuffer(AssetArenaBuffer, std::as_bytes(
				std::span<const std::uint8_t>(AssetArenaBytes.data(), AssetArenaBytes.size())), 0u);
		}
	}
	// Atomic, not mutex-guarded: see `bComposeObjectsDirty`'s declaration (lock-order discipline).
	bComposeObjectsDirty.store(true, std::memory_order_relaxed);
	RebuildStreamingTable();

	MAHO_LOG_INFO("VoxelSDF",
		"registered SDF asset {}: {}^3 block, range +/-{:.4f} m, {} mip level(s), arena bytes {}",
		NewId, Asset.ResolutionX, Asset.MaxDistance, Asset.GetMipLevelCount(),
		static_cast<std::uint64_t>(Asset.GetVoxelCount()));
	return NewId;
}

void FVoxelSdfModule::ReleaseSdfAsset(std::uint32_t AssetId)
{
	bool bFound = false;
	{
		const std::lock_guard Lock(AssetsMutex);
		for (FSdfAssetRecord& Record : Assets)
		{
			if (Record.bLive && Record.AssetId == AssetId)
			{
				Record.bLive = false;
				// The ARENA bytes stay: an already-packed compose object may still name them, and moving
				// bytes would corrupt it. A released asset simply never gets a new object record.
				Record.Asset.Voxels.clear();
				Record.Asset.Voxels.shrink_to_fit();
				bFound = true;
				break;
			}
		}
	}
	if (!bFound)
	{
		return;
	}
	// Atomic, not mutex-guarded: see `bComposeObjectsDirty`'s declaration (lock-order discipline).
	bComposeObjectsDirty.store(true, std::memory_order_relaxed);
	RebuildStreamingTable();
}

void FVoxelSdfModule::RebuildStreamingTable()
{
	if (!Config.bEnableSdfMipStreaming)
	{
		return;
	}
	Streamer.Initialize(Config.SdfMipPageCount);
	const std::lock_guard Lock(AssetsMutex);
	for (const FSdfAssetRecord& Record : Assets)
	{
		if (!Record.bLive || !Record.Asset.IsValid())
		{
			continue;
		}
		std::array<std::uint32_t, Maho::KVoxelSdfMaxMipCount> MipBytes{};
		const std::uint32_t Levels = (std::min)(Record.Asset.GetMipLevelCount(),
			Maho::KVoxelSdfMaxMipCount);
		for (std::uint32_t Reversed = 0u; Reversed < Levels; ++Reversed)
		{
			// The residency ladder is indexed COARSEST-first (UE's `ReversedMipIndex`), so `Reversed == 0`
			// is the smallest level -- the one that stays pinned, exactly like UE's `AlwaysLoadedMip`.
			const std::uint32_t Level = Levels - 1u - Reversed;
			const std::size_t Bytes = (Level == 0u) ? Record.Asset.Voxels.size()
												   : Record.Asset.MipLevels[Level - 1u].Voxels.size();
			MipBytes[Reversed] = static_cast<std::uint32_t>(Bytes);
		}
		if (Streamer.RegisterAsset(Record.AssetId, Levels,
				std::span<const std::uint32_t>(MipBytes.data(), Levels),
				StreamingFrame) < 0)
		{
			// A pool that cannot even pin mip 0 is a budget refusal, not a crash: count it and move on.
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::LostPages);
			Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventMipRefused, 600,
				"an SDF asset could not pin its root mip (the page pool is too small)");
		}
	}
}

void FVoxelSdfModule::UpdateSdfStreaming(const Maho::FVec3& CameraWorldPos)
{
	if (!Config.bEnableSdfMipStreaming || !bInitialized)
	{
		return;
	}
	if (!Streamer.IsInitialized())
	{
		Streamer.Initialize(Config.SdfMipPageCount);
	}
	++StreamingFrame;
	Streamer.BeginFrame(StreamingFrame);

	{
		const std::lock_guard LockInstances(InstancesMutex);
		const std::lock_guard LockAssets(AssetsMutex);
		for (const Maho::FSdfInstanceDesc& Desc : Instances)
		{
			if (Desc.SdfAssetId == Maho::KSdfInvalidAssetId)
			{
				continue;
			}
			if (FindAssetLocked(Desc.SdfAssetId) == nullptr)
			{
				continue;
			}
			Maho::FVec3 Center;
			Maho::FVec3 Extent;
			float       Radius = 0.0f;
			ComputeSdfInstanceWorldBounds(Desc, Center, Extent, Radius);
			const float Distance = std::sqrt(DistanceSqToSdfAabb(CameraWorldPos, Center, Extent));
			const float Reference = (Desc.MaxDrawDistance > 1.0f) ? Desc.MaxDrawDistance : 4096.0f;
			Streamer.RequestMips(Desc.SdfAssetId, Distance, Reference, StreamingFrame);
		}
	}

	const Maho::VoxelSdfDetail::FSdfMipStreamingResult Result =
		Streamer.ProcessFrame(StreamingFrame, Config.SdfMipUploadBytesPerFrame);
	Stats.ResidentMips.store(Result.ResidentMips, std::memory_order_relaxed);
	Stats.WantedMips.store(Result.WantedMips, std::memory_order_relaxed);
	if (Result.Evicted > 0u)
	{
		Stats.EvictedSdfBricks.fetch_add(Result.Evicted, std::memory_order_relaxed);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::LostPages, Result.Evicted);
	}
	if (Result.Refused > 0u)
	{
		Stats.RefusedMipPromotions.fetch_add(Result.Refused, std::memory_order_relaxed);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::DeferredDrains, Result.Refused);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventMipRefused, 600,
			"an SDF mip promotion was refused by the page pool / the per-frame byte budget");
	}
	if (Result.UploadBytes > 0u)
	{
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::UploadedBytes,
			Result.UploadBytes);
	}
}

bool FVoxelSdfModule::EnsureCullBuffer(std::uint32_t Cascade)
{
	if (RHI == nullptr || Cascade >= Maho::KVoxelSdfClipmapMaxCascades)
	{
		return false;
	}
	if (CullBuffers[Cascade].IsValid())
	{
		return true;
	}
	Maho::FRHIBufferDesc Desc{};
	// `[0]` is the count, `[1..]` the compacted indices: one `uint` per tracked instance plus headroom.
	Desc.SizeBytes = static_cast<std::uint64_t>(Maho::KVoxelSdfMaxInstances + 1u) * sizeof(std::uint32_t);
	Desc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	Desc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	Desc.DebugName = "VoxelSDF.CulledObjects";
	CullBuffers[Cascade] = RHI->CreateBuffer(Desc);
	if (!CullBuffers[Cascade].IsValid())
	{
		MAHO_LOG_ERROR("VoxelSDF", "the cascade {} culled-object buffer creation failed", Cascade);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		return false;
	}
	return true;
}

bool FVoxelSdfModule::EnsureComposeResources()
{
	if (bComposeSupported)
	{
		return true;
	}
	if (!bInitialized || RHI == nullptr || Render == nullptr || !Config.bEnableGpuCompose)
	{
		return false;
	}
	// A REFUSAL is terminal for this device: re-compiling two kernels per frame would be a stutter with no
	// chance of succeeding, and the warning was already emitted once (throttled).
	if (bComposeAttempted)
	{
		return false;
	}
	bComposeAttempted = true;

	// ── The capability gate: `R8_UNorm` is NOT a mandatory storage-image format ──────────────────
	if (!RHI->GetCapabilities().bExtendedStorageImageFormats)
	{
		MAHO_LOG_WARN("VoxelSDF",
			"the device lacks shaderStorageImageExtendedFormats: the L1 compose passes are disabled and "
			"every cascade keeps its +MaxDistance field (a defined ring, never a validation error)");
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::StaleFeedback);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventComposeUnsupported, 600,
			"R8_UNorm cannot be written as a 3D storage image on this device");
		return false;
	}

	// ── The binding table: the four Set 0 slots the two kernels declare ──────────────────────────
	StreamingAccess.Bind();
	Maho::FShaderBindingRegistry& Registry = StreamingAccess.Bindings();
	const Maho::EShaderPassScopeType Scope  = Maho::EShaderPassScopeType::VoxelSDF;
	struct FSlotDesc
	{
		std::uint32_t                      Binding;
		Maho::ERHIBindingDescriptorType    Type;
		std::string_view                   Name;
	};
	const FSlotDesc Slots[4] = {
		{ Maho::KStorageBufferBindingBase + 0u, Maho::ERHIBindingDescriptorType::StorageBuffer,
			"VoxelSDF.ComposeObjects" },
		{ Maho::KStorageBufferBindingBase + 1u, Maho::ERHIBindingDescriptorType::StorageBuffer,
			"VoxelSDF.CulledObjects" },
		{ Maho::KStorageBufferBindingBase + 2u, Maho::ERHIBindingDescriptorType::StorageBuffer,
			"VoxelSDF.AssetArena" },
		{ Maho::KStorageImageBindingBase + 0u, Maho::ERHIBindingDescriptorType::StorageImage,
			"VoxelSDF.ClipmapRing" },
	};
	std::array<Maho::FShaderBindingExpectation, 4> Expectations{};
	for (std::size_t Index = 0; Index < 4u; ++Index)
	{
		Maho::FShaderBindingDesc Desc{};
		Desc.PassScope      = Scope;
		Desc.Set            = 0u;
		Desc.Binding        = Slots[Index].Binding;
		Desc.DescriptorType = Slots[Index].Type;
		Desc.OwnerName      = Slots[Index].Name;
		Desc.AbiVersion     = 0u;
		Desc.StructByteSize = 0u;
		// A second `Ensure` (a re-Initialize) re-registers the SAME slots: the registry identifies a row by
		// `(scope, set, binding)` and refuses a DIFFERENT owner, so re-registering our own row is a no-op
		// that we tolerate by checking `FindBinding` first.
		if (Registry.FindBinding(Scope, 0u, Slots[Index].Binding) == nullptr)
		{
			std::string Error;
			if (!Registry.RegisterBinding(Desc, &Error))
			{
				MAHO_LOG_ERROR("VoxelSDF", "Set 0 binding registration failed: {}", Error);
				Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
				return false;
			}
		}
		Expectations[Index].Set            = 0u;
		Expectations[Index].Binding        = Slots[Index].Binding;
		Expectations[Index].DescriptorType = Slots[Index].Type;
		Expectations[Index].OwnerName      = Slots[Index].Name;
	}
	{
		std::string Error;
		if (!Registry.ValidatePassBindings(Scope,
				std::span<const Maho::FShaderBindingExpectation>(Expectations.data(), Expectations.size()),
				Error))
		{
			MAHO_LOG_ERROR("VoxelSDF", "the VoxelSDF Set 0 contract is inconsistent: {}", Error);
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
			return false;
		}
	}

	// ── The two persistent buffers ──────────────────────────────────────────────────────────────
	if (!ComposeObjectBuffer.IsValid())
	{
		Maho::FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(Maho::KVoxelSdfMaxInstances)
			* sizeof(Maho::FSdfComposeObjectGpu);
		Desc.Usage     = Maho::ERHIBufferUsage::Storage;
		Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		Desc.DebugName = "VoxelSDF.ComposeObjects";
		ComposeObjectBuffer = RHI->CreateBuffer(Desc);
		if (!ComposeObjectBuffer.IsValid())
		{
			MAHO_LOG_ERROR("VoxelSDF", "the compose-object buffer creation failed");
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
			return false;
		}
	}
	{
		const std::lock_guard Lock(AssetsMutex);
		(void)EnsureAssetArena(AssetArenaUsed);
	}

	// ── The two kernels ─────────────────────────────────────────────────────────────────────────
	//
	// Acquired BY ID from the build's ShaderCatalog: `Private/VoxelSDFShaderCatalog.cpp` registers
	// `"VoxelSDF.CullObjectsToClipmap"` and `"VoxelSDF.CompositeObjects"`, each bound to this module's ONE
	// assembler (`BuildSdfCullKernelSource` / `BuildSdfCompositeKernelSource` in `VoxelSDFShaders.h`) over
	// the ONE desc. This file therefore holds NO GLSL text and NO assembly sequence: the embedded `.glsl`
	// bytes with their GENERATED block declarations are produced inside the catalog, keyed by the very
	// same content hash, and cached in `/Saved/ShaderDDC` like every other program.
	const auto CompileKernel = [this](std::uint32_t StorageBuffers,
		std::uint32_t StorageImages, std::uint32_t PushBytes,
		std::string_view Name) -> Maho::FRHIComputePipelineHandle
	{
		std::vector<std::uint32_t> Spirv;
		Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
		if (ShaderLib == nullptr
			|| !ShaderLib->AcquireProgramForDevice(Maho::FProgramId::FromName(Name),
				Maho::EShaderStageType::Compute, {}, Spirv)
			|| Spirv.empty())
		{
			MAHO_LOG_ERROR("VoxelSDF", "the '{}' kernel failed to compile", std::string(Name));
			return Maho::FRHIComputePipelineHandle{};
		}
		Maho::FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv               = Spirv;
		Desc.PushConstantBytes          = PushBytes;
		Desc.UniformBindingCount        = 0u;
		Desc.SampledTextureBindingCount = 0u;
		Desc.StorageBufferBindingCount  = StorageBuffers;
		Desc.StorageImageBindingCount   = StorageImages;
		Desc.bUseBindlessSet1           = false;
		Desc.DebugName                  = Name;
		return RHI->CreateComputePipeline(Desc);
	};

	// The push-constant sizes are the GENERATED ones: `K<Prefix>BlockBytes` of a `pushconstant` block IS
	// the `VkPushConstantRange::size` (48 B / 80 B here), computed by the same std430 pass that emitted the
	// GLSL `layout(offset = N)`s -- never a `sizeof` of a struct that a `.block` edit could outgrow. The
	// `Name` handed to `CompileKernel` IS the catalog id, so the pipeline label, the log line and the
	// program key cannot name different kernels.
	CullPipeline = CompileKernel(2u, 0u, Maho::VoxelSdfDetail::KSdfCullPushBlockBytes,
		"VoxelSDF.CullObjectsToClipmap");
	CompositePipeline = CompileKernel(3u, 1u, Maho::VoxelSdfDetail::KSdfCompositePushBlockBytes,
		"VoxelSDF.CompositeObjects");
	if (!CullPipeline.IsValid() || !CompositePipeline.IsValid())
	{
		if (CullPipeline.IsValid())
		{
			RHI->DestroyComputePipeline(CullPipeline);
			CullPipeline = {};
		}
		if (CompositePipeline.IsValid())
		{
			RHI->DestroyComputePipeline(CompositePipeline);
			CompositePipeline = {};
		}
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventComposeUnsupported, 600,
			"the VoxelSDF compose kernels could not be created; the ring stays the empty field");
		return false;
	}
	bComposeSupported = true;
	MAHO_LOG_INFO("VoxelSDF",
		"L1 compose ready: 'VoxelSDF.CullObjectsToClipmap' ({} threads/group) + "
		"'VoxelSDF.CompositeObjects' ({}^3 threads/group, image3D storage write)",
		Maho::VoxelSdfDetail::KSdfCullThreads, Maho::VoxelSdfDetail::KSdfComposeGroupEdge);
	(void)Scope;
	return true;
}

void FVoxelSdfModule::PackComposeObjectsLocked(const Maho::FVec3& TranslatedWorldOrigin)
{
	ComposeObjects.clear();
	for (const Maho::FSdfInstanceDesc& Desc : Instances)
	{
		// An instance with NO registered block composes NOTHING: fabricating a box field from a bound
		// would put geometry in the global SDF that no mesh ever produced, and it is also what keeps a
		// pre-Wave-3 caller (which never registers an asset) observing the untouched empty ring.
		if (Desc.SdfAssetId == Maho::KSdfInvalidAssetId)
		{
			continue;
		}
		const FSdfAssetRecord* Record = FindAssetLocked(Desc.SdfAssetId);
		if (Record == nullptr || !Record->Asset.IsValid())
		{
			continue;
		}
		Maho::FVec3 Center;
		Maho::FVec3 Extent;
		float       Radius = 0.0f;
		ComputeSdfInstanceWorldBounds(Desc, Center, Extent, Radius);

		Maho::FSdfComposeObjectDesc ObjectDesc{};
		ObjectDesc.LocalToWorld      = Desc.LocalToWorld;
		// The BLOCK's own bounds -- not the instance's -- define the local box the R8 block was baked over
		// (`FMeshSdfAsset::BoundsMin/Max`). Using the instance's bounds here would misplace the sample
		// whenever a caller's bounds are looser than the bake, which is the common case for a padded asset.
		ObjectDesc.LocalBoundsMin    = Record->Asset.BoundsMin;
		ObjectDesc.LocalBoundsMax    = Record->Asset.BoundsMax;
		ObjectDesc.WorldBoundsCenter = Center;
		ObjectDesc.WorldBoundsExtent = Extent;
		ObjectDesc.WorldBoundsRadius = Radius;
		ObjectDesc.MaxDistance       = Record->Asset.MaxDistance;
		ObjectDesc.MaxDrawDistance   = Desc.MaxDrawDistance;
		ObjectDesc.AssetIndex        = static_cast<std::uint32_t>(Record->Slot);
		ObjectDesc.AssetWordOffset   = static_cast<std::uint32_t>(Record->ArenaByteOffset / 4u);
		ObjectDesc.AssetResolutionX  = Record->Asset.ResolutionX;
		ObjectDesc.AssetResolutionY  = Record->Asset.ResolutionY;
		ObjectDesc.AssetResolutionZ  = Record->Asset.ResolutionZ;
		ObjectDesc.bHasBlock         = true;
		ObjectDesc.bTwoSided         = Desc.bTwoSided;
		ObjectDesc.bEnabled          = true;
		ComposeObjects.push_back(Maho::MakeSdfComposeObjectGpu(ObjectDesc, TranslatedWorldOrigin));
	}
	ComposePackedCameraPos = TranslatedWorldOrigin;
	bComposeObjectsDirty   = false;

	if (ComposeObjectBuffer.IsValid() && !ComposeObjects.empty())
	{
		(void)RHI->UploadBuffer(ComposeObjectBuffer,
			std::as_bytes(std::span<const Maho::FSdfComposeObjectGpu>(ComposeObjects.data(),
				ComposeObjects.size())),
			0u);
	}
}

void FVoxelSdfModule::AccumulateComposeBoxes(std::uint32_t Cascade,
	const Maho::FVoxelClipmapAdvance& Advance)
{
	if (Cascade >= Maho::KVoxelSdfClipmapMaxCascades)
	{
		return;
	}
	FPendingCompose& Pending = PendingCompose[Cascade];
	if (Advance.bRecapture || Advance.bFirstPlacement)
	{
		// A recapture invalidates the WHOLE ring: the boxes it reports are the full ring anyway, but the
		// flag makes the intent explicit and survives a lost box (a reset copy recorded this frame).
		Pending.Count    = 0u;
		Pending.bNeedsFull = true;
		return;
	}
	if (Pending.bNeedsFull)
	{
		return; // already the whole ring: adding slabs would be redundant dispatches
	}
	for (std::uint32_t Index = 0u; Index < Advance.UpdateBoxCount
			&& Pending.Count < Pending.Boxes.size();
		 ++Index)
	{
		Pending.Boxes[Pending.Count++] = Advance.UpdateBoxes[Index];
	}
}

void FVoxelSdfModule::RecordComposePasses(Maho::IRDGBuilder& RDG)
{
	if (!bInitialized || RHI == nullptr || !Config.bEnableGpuCompose)
	{
		return;
	}
	if (!bComposeSupported && !EnsureComposeResources())
	{
		return;
	}
	if (!ComposeObjectBuffer.IsValid() || !AssetArenaBuffer.IsValid())
	{
		return;
	}

	// Repack when an instance / asset changed, or when the camera moved far enough that the packed `.w`
	// lanes (which absorbed `A * CameraWorldPos`) would lose precision. 8 m is well below the smallest
	// cascade's voxel size at the default resolution (1 m) times a safe factor: a repack is a 160 B copy
	// per instance, so this is a precision guard, not a budget.
	{
		const std::lock_guard Lock(ComposeMutex);
		const Maho::FVec3 Delta = LastCameraWorldPos - ComposePackedCameraPos;
		if (bComposeObjectsDirty || Delta.LengthSq() > 64.0f)
		{
			const std::lock_guard LockInstances(InstancesMutex);
			const std::lock_guard LockAssets(AssetsMutex);
			PackComposeObjectsLocked(LastCameraWorldPos);
		}
	}
	if (ComposeObjects.empty())
	{
		return;
	}

	const std::uint32_t ObjectCount = static_cast<std::uint32_t>(
		(std::min)(ComposeObjects.size(), static_cast<std::size_t>(Maho::KVoxelSdfMaxInstances)));
	const std::uint32_t Resolution = Config.ClipmapResolution;
	if (Resolution == 0u)
	{
		return;
	}

	std::uint64_t CulledTotal = 0u;
	std::uint32_t ComposePassesThisFrame = 0u;
	std::uint64_t ComposedVoxels = 0u;

	for (std::uint32_t Cascade = 0; Cascade < Config.ClipmapCascadeCount; ++Cascade)
	{
		FPendingCompose& Pending = PendingCompose[Cascade];
		if (Pending.Count == 0u && !Pending.bNeedsFull)
		{
			continue;
		}
		if (!ClipmapTextures[Cascade].IsValid() || !EnsureCullBuffer(Cascade))
		{
			continue;
		}
		// The ring is only writable once its texels describe SOMETHING defined: either the initial fill
		// completed, or this very frame recorded the reset copy that will run before us.
		if (!ClipmapValid[Cascade] && !bClearRecordedThisFrame[Cascade])
		{
			continue; // keep the pending boxes: the next frame will compose them
		}

		Maho::FVoxelClipmapCascade Info;
		{
			const std::lock_guard Lock(ClipmapMutex);
			Info = Cascades[Cascade];
		}
		const Maho::FVec3 RingCenterLocal = Info.Origin - LastCameraWorldPos;
		const Maho::FVec3 AnchorLocal     = Info.GetWrapAnchor() - LastCameraWorldPos;
		const float       Influence       = Config.MaxDistance;

		const Maho::FRHITextureHandle RingTexture = ClipmapTextures[Cascade];
		const Maho::FRHIBufferHandle  CullBuffer  = CullBuffers[Cascade];
		const Maho::FRHIBufferHandle  ObjectBuffer = ComposeObjectBuffer;
		const Maho::FRHIBufferHandle  ArenaBuffer  = AssetArenaBuffer;

		const Maho::FRDGTextureHandle RingGraph = RDG.ImportExternalTexture("VoxelSDF.ComposeRing",
			RingTexture, MakeClipmapTextureDesc(Cascade),
			ClipmapValid[Cascade] ? Maho::ERHITextureState::ShaderRead
								  : Maho::ERHITextureState::Undefined);
		if (!RingGraph.IsValid())
		{
			continue;
		}
		Maho::FRHIBufferDesc CullDesc{};
		CullDesc.SizeBytes = static_cast<std::uint64_t>(Maho::KVoxelSdfMaxInstances + 1u)
			* sizeof(std::uint32_t);
		CullDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
		CullDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
		const Maho::FRDGBufferHandle CullGraph = RDG.ImportExternalBuffer("VoxelSDF.CulledObjects",
			CullBuffer, CullDesc, Maho::ERHIBufferState::ShaderRead);

		Maho::FRHIBufferDesc ObjectDesc{};
		ObjectDesc.SizeBytes = static_cast<std::uint64_t>(Maho::KVoxelSdfMaxInstances)
			* sizeof(Maho::FSdfComposeObjectGpu);
		ObjectDesc.Usage     = Maho::ERHIBufferUsage::Storage;
		ObjectDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		const Maho::FRDGBufferHandle ObjectGraph = RDG.ImportExternalBuffer("VoxelSDF.ComposeObjects",
			ObjectBuffer, ObjectDesc, Maho::ERHIBufferState::ShaderRead);

		Maho::FRHIBufferDesc ArenaDesc{};
		ArenaDesc.SizeBytes = (AssetArenaCapacity > 0u) ? AssetArenaCapacity : 4096u;
		ArenaDesc.Usage     = Maho::ERHIBufferUsage::Storage;
		ArenaDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		const Maho::FRDGBufferHandle ArenaGraph = RDG.ImportExternalBuffer("VoxelSDF.AssetArena",
			ArenaBuffer, ArenaDesc, Maho::ERHIBufferState::ShaderRead);

		if (!CullGraph.IsValid() || !ObjectGraph.IsValid() || !ArenaGraph.IsValid())
		{
			continue;
		}

		// ── 1) Cull ───────────────────────────────────────────────────────────────────────────
		Maho::VoxelSdfDetail::FSdfCullPushConstants CullPush{};
		CullPush.RingCenterRadius[0] = RingCenterLocal.X;
		CullPush.RingCenterRadius[1] = RingCenterLocal.Y;
		CullPush.RingCenterRadius[2] = RingCenterLocal.Z;
		CullPush.RingCenterRadius[3] = Influence;
		const float HalfExtent = Info.Radius;
		CullPush.RingExtent[0] = HalfExtent;
		CullPush.RingExtent[1] = HalfExtent;
		CullPush.RingExtent[2] = HalfExtent;
		CullPush.RingExtent[3] = 0.0f;
		CullPush.Counts[0] = ObjectCount;
		CullPush.Counts[1] = Maho::KVoxelSdfMaxInstances;
		CullPush.Counts[2] = Cascade;
		CullPush.Counts[3] = 0u;

		const std::uint32_t CullGroups =
			(ObjectCount + Maho::VoxelSdfDetail::KSdfCullThreads - 1u)
			/ Maho::VoxelSdfDetail::KSdfCullThreads;
		const Maho::FRHIComputePipelineHandle CullKernel = CullPipeline;
		(void)RDG.AddPass("VoxelSDF.CullObjectsToClipmap",
			[CullGraph, ObjectGraph, CullPush, CullGroups, CullKernel](
				Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
			{
				Pass.ReadBuffer(ObjectGraph, Maho::ERHIBufferState::ShaderRead);
				Pass.WriteBuffer(CullGraph, Maho::ERHIBufferState::StorageReadWrite);
				return [CullGraph, ObjectGraph, CullPush, CullGroups, CullKernel](
					const Maho::FRDGPassContext& Context)
				{
					Maho::IRHICommandList& List = Context.CommandList;
					if (!CullKernel.IsValid())
					{
						return;
					}
					const Maho::FRHIBufferHandle Objects = Context.GetRHIBuffer(ObjectGraph);
					const Maho::FRHIBufferHandle Culled  = Context.GetRHIBuffer(CullGraph);
					if (!Objects.IsValid() || !Culled.IsValid())
					{
						return;
					}
					List.BindComputePipeline(CullKernel);
					List.BindStorageBuffer(Maho::VoxelSdfDetail::KSdfObjectBinding, Objects);
					List.BindStorageBuffer(Maho::VoxelSdfDetail::KSdfCulledBinding, Culled);
					// The count word is the compaction target: a stale value would let the list grow past
					// the previous frame's entries, so it is cleared with a fill first. The number of bytes
					// is the GENERATED fixed header of `SdfCulledObjects.block` (the count word, 4 B), so a
					// second header word added there is cleared too instead of surviving a frame.
					List.FillBuffer(Culled, 0u, Maho::VoxelSdfDetail::KSdfCulledObjectsBlockBytes, 0u);
					List.BufferBarrier(Culled, Maho::ERHIBufferState::TransferDst,
						Maho::ERHIBufferState::StorageReadWrite);
					List.PushComputeConstants(CullKernel, 0u,
						Maho::VoxelSdfDetail::KSdfCullPushBlockBytes, &CullPush);
					List.Dispatch(CullGroups, 1u, 1u);
				};
			});
		++CullPassesThisFrame;

		// ── 2) Compose (one dispatch per pending box) ─────────────────────────────────────────
		std::array<Maho::FVoxelClipmapTexelBox, 4> Boxes{};
		std::uint32_t BoxCount = 0u;
		if (Pending.bNeedsFull)
		{
			Maho::FVoxelClipmapTexelBox Full{};
			Full.Count[0] = Resolution;
			Full.Count[1] = Resolution;
			Full.Count[2] = Resolution;
			Boxes[BoxCount++] = Full;
		}
		for (std::uint32_t Index = 0u; Index < Pending.Count && BoxCount < Boxes.size(); ++Index)
		{
			Boxes[BoxCount++] = Pending.Boxes[Index];
		}

		for (std::uint32_t BoxIndex = 0u; BoxIndex < BoxCount; ++BoxIndex)
		{
			const Maho::FVoxelClipmapTexelBox& Box = Boxes[BoxIndex];
			if (!Box.IsValid())
			{
				continue;
			}
			Maho::VoxelSdfDetail::FSdfCompositePushConstants Push{};
			Push.RingCenterVoxelSize[0] = RingCenterLocal.X;
			Push.RingCenterVoxelSize[1] = RingCenterLocal.Y;
			Push.RingCenterVoxelSize[2] = RingCenterLocal.Z;
			Push.RingCenterVoxelSize[3] = Info.VoxelSize;
			Push.WrapAnchorMaxDistance[0] = AnchorLocal.X;
			Push.WrapAnchorMaxDistance[1] = AnchorLocal.Y;
			Push.WrapAnchorMaxDistance[2] = AnchorLocal.Z;
			Push.WrapAnchorMaxDistance[3] = Config.MaxDistance;
			Push.BoxBeginInfluence[0] = static_cast<float>(Box.Begin[0]);
			Push.BoxBeginInfluence[1] = static_cast<float>(Box.Begin[1]);
			Push.BoxBeginInfluence[2] = static_cast<float>(Box.Begin[2]);
			Push.BoxBeginInfluence[3] = Influence;
			Push.BoxCountResolution[0] = (std::min)(Box.Count[0], Resolution);
			Push.BoxCountResolution[1] = (std::min)(Box.Count[1], Resolution);
			Push.BoxCountResolution[2] = (std::min)(Box.Count[2], Resolution);
			Push.BoxCountResolution[3] = Resolution;
			Push.Culled[0] = (std::min)(ObjectCount, Maho::VoxelSdfDetail::KSdfMaxCulledObjects);
			Push.Culled[1] = 0u;
			Push.Culled[2] = 0u;
			Push.Culled[3] = 0u;
			if (Push.BoxCountResolution[0] == 0u || Push.BoxCountResolution[1] == 0u
				|| Push.BoxCountResolution[2] == 0u)
			{
				continue;
			}

			const std::uint32_t Edge = Maho::VoxelSdfDetail::KSdfComposeGroupEdge;
			const std::uint32_t GroupsX = (Push.BoxCountResolution[0] + Edge - 1u) / Edge;
			const std::uint32_t GroupsY = (Push.BoxCountResolution[1] + Edge - 1u) / Edge;
			const std::uint32_t GroupsZ = (Push.BoxCountResolution[2] + Edge - 1u) / Edge;
			const std::uint64_t Voxels = static_cast<std::uint64_t>(Push.BoxCountResolution[0])
				* Push.BoxCountResolution[1] * Push.BoxCountResolution[2];
			ComposedVoxels += Voxels;

			const Maho::FRHIComputePipelineHandle CompositeKernel = CompositePipeline;
			(void)RDG.AddPass("VoxelSDF.CompositeObjects",
				[RingGraph, CullGraph, ObjectGraph, ArenaGraph, Push, GroupsX, GroupsY, GroupsZ,
					CompositeKernel](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
				{
					Pass.ReadBuffer(ObjectGraph, Maho::ERHIBufferState::ShaderRead);
					Pass.ReadBuffer(CullGraph, Maho::ERHIBufferState::ShaderRead);
					Pass.ReadBuffer(ArenaGraph, Maho::ERHIBufferState::ShaderRead);
					// `StorageWrite` is the ONLY layout a storage image may be bound in
					// (`VK_IMAGE_LAYOUT_GENERAL`), and it is what the RDG derives the barrier from.
					Pass.WriteTexture(RingGraph, Maho::ERHITextureState::StorageWrite);
					return [RingGraph, CullGraph, ObjectGraph, ArenaGraph, Push, GroupsX, GroupsY, GroupsZ,
							   CompositeKernel](const Maho::FRDGPassContext& Context)
					{
						Maho::IRHICommandList& List = Context.CommandList;
						if (!CompositeKernel.IsValid())
						{
							return;
						}
						const Maho::FRHITextureHandle Ring   = Context.GetRHITexture(RingGraph);
						const Maho::FRHIBufferHandle  Culled = Context.GetRHIBuffer(CullGraph);
						const Maho::FRHIBufferHandle  Objects = Context.GetRHIBuffer(ObjectGraph);
						const Maho::FRHIBufferHandle  Arena  = Context.GetRHIBuffer(ArenaGraph);
						if (!Ring.IsValid() || !Culled.IsValid() || !Objects.IsValid() || !Arena.IsValid())
						{
							return;
						}
						List.BindComputePipeline(CompositeKernel);
						List.BindStorageBuffer(Maho::VoxelSdfDetail::KSdfObjectBinding, Objects);
						List.BindStorageBuffer(Maho::VoxelSdfDetail::KSdfCulledBinding, Culled);
						List.BindStorageBuffer(Maho::VoxelSdfDetail::KSdfAssetBinding, Arena);
						List.BindStorageTexture(Maho::VoxelSdfDetail::KSdfClipmapImageBinding, Ring);
						List.PushComputeConstants(CompositeKernel, 0u,
							Maho::VoxelSdfDetail::KSdfCompositePushBlockBytes, &Push);
						List.Dispatch(GroupsX, GroupsY, GroupsZ);
					};
				});
			++ComposePassesThisFrame;
		}

		// ── 3) Publish: leave the ring in `ShaderRead` so the NEXT frame's import is honest ─────
		(void)RDG.AddPass("VoxelSDF.CompositePublish",
			[RingGraph](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
			{
				Pass.WriteTexture(RingGraph, Maho::ERHITextureState::ShaderRead);
				return [](const Maho::FRDGPassContext&) {};
			});

		Pending.Count      = 0u;
		Pending.bNeedsFull = false;
		CulledTotal += ObjectCount;
	}

	Stats.CullPasses.fetch_add(CullPassesThisFrame, std::memory_order_relaxed);
	Stats.ComposePasses.fetch_add(ComposePassesThisFrame, std::memory_order_relaxed);
	Stats.ComposedVoxels.fetch_add(ComposedVoxels, std::memory_order_relaxed);
	// The number the CULL KERNEL compacted lives on the GPU (reading it back would be a blocking readback,
	// which this plugin never performs), so the published gauge is the number OFFERED to the cull -- an
	// upper bound that is exact whenever the ring covers every instance, and it is documented as such.
	Stats.CulledObjects.store(CulledTotal, std::memory_order_relaxed);
}

// Instances + the toroidal clipmap ring
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVoxelSdfModule::RegisterSdfInstance(const Maho::FSdfInstanceDesc& Desc)
{
	// A registration can arrive from a streaming / game thread, so the budget check and the push are ONE
	// critical section: two threads racing `size()` would otherwise both pass and overrun the budget.
	const std::lock_guard Lock(InstancesMutex);
	if (Instances.size() >= Maho::KVoxelSdfMaxInstances)
	{
		MAHO_LOG_ERROR("VoxelSDF", "the SDF instance budget ({} entries) is exhausted",
			Maho::KVoxelSdfMaxInstances);
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
		return false;
	}
	if (!(Desc.LocalBoundsMax.X > Desc.LocalBoundsMin.X) || !(Desc.LocalBoundsMax.Y > Desc.LocalBoundsMin.Y)
		|| !(Desc.LocalBoundsMax.Z > Desc.LocalBoundsMin.Z) || Desc.MaxDrawDistance < 0.0f)
	{
		return false;
	}
	Instances.push_back(Desc);
	Stats.InstanceCount.store(Instances.size(), std::memory_order_relaxed);

	// ── Wave 3 / L1: mirror the instance into the unified table (the shared SoA the engine's GPU-driven
	//    passes read). `HasSdfAsset` is set only when a block is registered, which is what makes the table
	//    an honest answer to "who contributes to the global field". ────────────────────────────────────
	{
		Maho::FUnifiedInstanceDesc Unified{};
		Maho::FVec3                Center;
		Maho::FVec3                Extent;
		float                      Radius = 0.0f;
		ComputeSdfInstanceWorldBounds(Desc, Center, Extent, Radius);
		Unified.Center[0] = Center.X;
		Unified.Center[1] = Center.Y;
		Unified.Center[2] = Center.Z;
		Unified.Radius    = (Radius > 1.0e-4f) ? Radius : 1.0e-4f;
		Unified.Extent[0] = Extent.X;
		Unified.Extent[1] = Extent.Y;
		Unified.Extent[2] = Extent.Z;
		// Row-major, row == output axis: `Rows[Row][Col] = LocalToWorld.At(Col, Row)`.
		for (int Row = 0; Row < 3; ++Row)
		{
			for (int Col = 0; Col < 4; ++Col)
			{
				Unified.LocalToWorld[Row][Col] = Desc.LocalToWorld.At(Col, Row);
			}
		}
		std::uint32_t Flags = static_cast<std::uint32_t>(Maho::EUnifiedInstanceFlags::Visible)
			| static_cast<std::uint32_t>(Maho::EUnifiedInstanceFlags::CastsShadow);
		if (Desc.SdfAssetId != Maho::KSdfInvalidAssetId)
		{
			Flags |= static_cast<std::uint32_t>(Maho::EUnifiedInstanceFlags::HasSdfAsset);
		}
		if (Desc.bTwoSided)
		{
			Flags |= static_cast<std::uint32_t>(Maho::EUnifiedInstanceFlags::TwoSided);
		}
		Unified.Flags        = Flags;
		Unified.SdfAssetId   = (Desc.SdfAssetId == Maho::KSdfInvalidAssetId) ? 0u : Desc.SdfAssetId;
		// `MaxDrawDistance` has no field of its own in the unified record (it is not a render-state value),
		// so it rides in the free custom-data lane where a consumer can still read it back.
		Unified.CustomData[0] = Desc.MaxDrawDistance;
		const Maho::FUnifiedInstanceHandle Handle = StreamingAccess.Instances().AddInstance(Unified);
		InstanceHandles.push_back(Handle);
		if (!Handle.IsValid())
		{
			// The table refused the description (an out-of-range extent / flag): the plugin's own list still
			// holds it, so this is a degradation of the SHARED view, and it must be visible.
			MAHO_LOG_WARN("VoxelSDF",
				"the unified instance table refused instance {} ('{}'); the plugin's own list still holds it",
				Instances.size() - 1u, (Desc.DebugName != nullptr) ? Desc.DebugName : "unnamed");
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::StaleFeedback);
		}
	}

	// The compose object array is packed from `Instances`, so a new instance makes it stale. This function
	// already holds `InstancesMutex`, and taking `ComposeMutex` here would invert the frame path's lock
	// order -- hence the atomic flag.
	bComposeObjectsDirty.store(true, std::memory_order_relaxed);
	return true;
}

void FVoxelSdfModule::BeginClipmapRecapture(std::uint32_t Cascade)
{
	// The whole ring is rebuilt: reset it to `+MaxDistance` and keep the handle GATED until that reset has
	// actually completed on the GPU. That is what makes "a teleport leaves no sentinel behind" structural
	// rather than a promise: nothing can sample the previous position's texels.
	bPendingClear[Cascade] = true;
	ClearEpoch[Cascade]    = 0;
	ClipmapValid[Cascade]  = false;

	const std::uint64_t Cells = static_cast<std::uint64_t>(Config.ClipmapResolution)
		* Config.ClipmapResolution * Config.ClipmapResolution;
	Stats.ClipmapFullRecaptures.fetch_add(1u, std::memory_order_relaxed);
	Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::DirtyCount, Cells);
	Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventFullRecapture, 600,
		"a VoxelSDF clipmap cascade was reset instead of scrolled (teleport / voxel-size change)");
}

std::uint32_t FVoxelSdfModule::UpdateClipmapCenter(const Maho::FVec3& CameraWorldPos)
{
	if (!bInitialized || RHI == nullptr)
	{
		return 0u;
	}
	// Pick up resets that completed since the previous frame BEFORE computing anything new.
	RefreshClipmapValidity();

	const std::uint32_t Resolution = Config.ClipmapResolution;
	if (Resolution == 0u)
	{
		return 0u;
	}

	std::uint32_t DirtySlices = 0u;
	{
		const std::lock_guard Lock(ClipmapMutex);
		for (std::uint32_t Cascade = 0; Cascade < Config.ClipmapCascadeCount; ++Cascade)
		{
			Maho::FVoxelClipmapCascade& Info = Cascades[Cascade];

			// The scroll-vs-recapture DECISION (VX-02) lives in ONE place the CPU half can also call:
			// `Maho::AdvanceVoxelClipmapCascade` in the public header. This loop owns only the device side.
			const Maho::FVoxelClipmapAdvance Advance = Maho::AdvanceVoxelClipmapCascade(Info, Resolution,
				Config.ClipmapRadius[Cascade], CameraWorldPos, CascadePlaced[Cascade]);
			DirtySlices += Advance.DirtySlices;

			// VX-04bc: remember WHICH texels entered the ring. The compose pass consumes this next Setup;
			// keeping it here (outside the mutex would be a race) is why the accumulate call is inside.
			AccumulateComposeBoxes(Cascade, Advance);

			if (Advance.bFirstPlacement)
			{
				// The initial bake: `Initialize` already wrote `+MaxDistance` into every texel, so no reset
				// copy is owed and the handle may stay exposed.
				Stats.ClipmapFullRecaptures.fetch_add(1u, std::memory_order_relaxed);
				Stats.ClipmapUpdates.fetch_add(1u, std::memory_order_relaxed);
				continue;
			}
			if (Advance.bRecapture)
			{
				BeginClipmapRecapture(Cascade);
				Stats.ClipmapUpdates.fetch_add(1u, std::memory_order_relaxed);
				continue;
			}
			if (Advance.bMoved)
			{
				Stats.ClipmapUpdates.fetch_add(1u, std::memory_order_relaxed);
			}
		}

		if (Config.ClipmapCascadeCount > 0u)
		{
			for (int Axis = 0; Axis < 3; ++Axis)
			{
				Stats.ClipmapOriginVoxels[Axis].store(Cascades[0].OriginVoxels[Axis],
					std::memory_order_relaxed);
			}
		}
	}

	Stats.TotalDirtySlices.fetch_add(DirtySlices, std::memory_order_relaxed);

	// ── Wave 3: the camera this ring (and the LWC compose / the L3 want set) is relative to ─────
	LastCameraWorldPos = CameraWorldPos;
	// The L3 loop only re-derives the want set when the camera really moved: a stationary camera must not
	// pay for a page-pool pass every frame (and must not churn pages, which the hysteresis would mask).
	if (!bStreamingCameraValid
		|| (CameraWorldPos - StreamedCameraPos).LengthSq() > 1.0e-4f)
	{
		StreamedCameraPos     = CameraWorldPos;
		bStreamingCameraValid = true;
		UpdateSdfStreaming(CameraWorldPos);
	}
	return DirtySlices;
}

bool FVoxelSdfModule::IsClipmapSampleable(std::uint32_t CascadeIndex) const noexcept
{
	if (CascadeIndex >= Maho::KVoxelSdfClipmapMaxCascades
		|| CascadeIndex >= Config.ClipmapCascadeCount || !ClipmapTextures[CascadeIndex].IsValid())
	{
		return false;
	}
	if (bPendingClear[CascadeIndex])
	{
		return false; // the reset has not even been RECORDED yet: the image still holds the old ring
	}
	if (ClipmapValid[CascadeIndex])
	{
		return true; // initially filled, no reset in flight
	}
	// A reset was recorded into frame `ClearEpoch`; the field is sampleable exactly when THAT submission
	// is known to be finished. Asking the live epoch (instead of a cached flag) is what lets a cable-pull
	// `WaitIdle` open the gate immediately instead of one Setup frame later.
	return (ClearEpoch[CascadeIndex] != 0u) && RHI != nullptr
		&& RHI->IsFrameEpochComplete(ClearEpoch[CascadeIndex]);
}

void FVoxelSdfModule::RefreshClipmapValidity()
{
	if (RHI == nullptr)
	{
		return;
	}
	std::uint64_t RejectedDelta = 0u;
	{
		const std::lock_guard Lock(ClipmapMutex);
		for (std::uint32_t Cascade = 0; Cascade < Maho::KVoxelSdfClipmapMaxCascades; ++Cascade)
		{
			const bool bSampleable = IsClipmapSampleable(Cascade);
			if (bSampleable && !ClipmapValid[Cascade])
			{
				// The reset just completed: retire its epoch so the steady-state gate is a plain flag.
				ClearEpoch[Cascade]             = 0;
				ClipmapValid[Cascade]           = true;
				Cascades[Cascade].bClipmapValid = true;
			}
			else if (!bSampleable)
			{
				ClipmapValid[Cascade]           = false;
				Cascades[Cascade].bClipmapValid = false;
			}
		}
		const std::uint64_t Rejected = Stats.ClipmapRejectedReads.load(std::memory_order_relaxed);
		RejectedDelta                = (Rejected > LastReportedRejectedReads)
			? (Rejected - LastReportedRejectedReads)
			: 0u;
		LastReportedRejectedReads    = Rejected;
	}
	// Publish the gate-rejection delta to the unified telemetry ONCE per frame: the getter stays a pure
	// relaxed increment, and a consumer that cannot see the field is still never a silent failure.
	if (RejectedDelta > 0u)
	{
		Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::LostPages, RejectedDelta);
		Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventClipmapGate, 600,
			"a consumer asked for a clipmap cascade whose clear-to-+MaxDistance has not completed yet");
	}
}

void FVoxelSdfModule::RecordPendingClipmapClears(Maho::IRDGBuilder& RDG)
{
	Maho::IRHI* const Device = RHI;
	if (Device == nullptr || !bInitialized)
	{
		return;
	}

	// The buffer is persistent and read-only for this pass, so creating it under the lock is safe and
	// happens at most once per device lifetime.
	bool bNeedsResetBuffer = false;
	{
		const std::lock_guard Lock(ClipmapMutex);
		for (std::uint32_t Cascade = 0; Cascade < Config.ClipmapCascadeCount; ++Cascade)
		{
			bNeedsResetBuffer = bNeedsResetBuffer || bPendingClear[Cascade];
		}
	}
	if (!bNeedsResetBuffer)
	{
		return;
	}
	if (!EnsureClipmapResetBuffer(*Device))
	{
		return; // already counted; the pending flags stay set so a later frame retries
	}

	const std::uint64_t NextEpoch = Device->GetCurrentFrameEpoch() + 1u;
	const std::lock_guard Lock(ClipmapMutex);
	for (std::uint32_t Cascade = 0; Cascade < Config.ClipmapCascadeCount; ++Cascade)
	{
		if (!bPendingClear[Cascade])
		{
			continue;
		}
		if (!ClipmapTextures[Cascade].IsValid())
		{
			bPendingClear[Cascade] = false; // nothing to clear any more (shutdown raced us)
			continue;
		}
		const Maho::FRDGTextureHandle Graph = RDG.ImportExternalTexture("VoxelSDF.ClipmapReset",
			ClipmapTextures[Cascade], MakeClipmapTextureDesc(Cascade),
			Maho::ERHITextureState::ShaderRead);
		if (!Graph.IsValid())
		{
			Maho::MahoDiagAdd(KVoxelSdfDiagSubsystem, Maho::EDiagCounterType::Overflow);
			Maho::MahoDiagWarnThrottled(KVoxelSdfDiagSubsystem, KVoxelSdfEventResourceLost, 60,
				"the clipmap reset pass could not be added to the frame graph; the cascade stays invalid");
			continue; // keep `bPendingClear` set: retry on the next frame
		}

		const Maho::FRHITextureHandle Texture = ClipmapTextures[Cascade];
		const Maho::FRHIBufferHandle  Source  = ClipmapResetBuffer;
		(void)RDG.AddPass("VoxelSDF.ClipmapReset",
			[Graph, Texture, Source](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
			{
				// Declaring the write at the layout the image ENDS the pass in gives the graph the ledger
				// edge that orders every `Scene3D` consumer after us, while the explicit transitions below
				// keep the ACTUAL layout honest (`Undefined` is a legal "discard" layout for a reset).
				Pass.WriteTexture(Graph, Maho::ERHITextureState::ShaderRead);
				return [Texture, Source](const Maho::FRDGPassContext& Context)
				{
					Maho::IRHICommandList& Commands = Context.CommandList;
					Commands.TransitionTexture(Texture, Maho::ERHITextureState::Undefined,
						Maho::ERHITextureState::TransferDst);
					Commands.CopyBufferToTexture(Source, Texture,
						Maho::FRHITextureCopyRegion{}, 0u);
					Commands.TransitionTexture(Texture, Maho::ERHITextureState::TransferDst,
						Maho::ERHITextureState::ShaderRead);
				};
			});
		bPendingClear[Cascade] = false;
		ClearEpoch[Cascade]    = NextEpoch;
		ClipmapValid[Cascade]  = false; // reopened by `RefreshClipmapValidity` once the epoch completes
		// The reset runs BEFORE this frame's compose passes, so the compose may legitimately target the
		// freshly cleared ring in the SAME frame (and must, or a teleport would show an empty field for a
		// frame). Without this flag the `bClipmapValid` gate would defer the compose by one frame.
		bClearRecordedThisFrame[Cascade] = true;
	}
}

void FVoxelSdfModule::OnFrameSetup(Maho::IRDGBuilder& RDG)
{
	// 0) Every cascade starts this frame with "no reset recorded yet"; `RecordPendingClipmapClears`
	//    raises the flag for the cascades it actually records a copy for.
	for (bool& Recorded : bClearRecordedThisFrame)
	{
		Recorded = false;
	}
	// 1) The epoch gate first: a reset recorded last frame may already be finished.
	RefreshClipmapValidity();
	// 2) Drain handles retired while the GPU was busy (the normal, non-shutdown drain point).
	if (RHI != nullptr)
	{
		(void)DeferredDestroy.Flush(*RHI);
	}
	// 3) Record this frame's clipmap resets (VX-01 / VX-02). Never a blocking upload.
	RecordPendingClipmapClears(RDG);
	// 4) VX-04bc: the L1 loop. Runs AFTER the resets so a recapture's compose lands in the same frame,
	//    and BEFORE every `Scene3D` consumer (this is the `Setup` stage), so a pass that samples the ring
	//    this frame already sees the objects this frame added.
	RecordComposePasses(RDG);
}

Maho::FRHITextureHandle FVoxelSdfModule::GetClipmapTexture(std::uint32_t CascadeIndex) const noexcept
{
	if (CascadeIndex >= Maho::KVoxelSdfClipmapMaxCascades)
	{
		return Maho::FRHITextureHandle{};
	}
	const std::lock_guard Lock(ClipmapMutex);
	if (!IsClipmapSampleable(CascadeIndex))
	{
		// VX-01's gate: an allocated-but-not-initialised (or reset-pending) cascade is NOT a field.
		// The rejection is counted here and published to `FMahoDiag` once per frame by
		// `RefreshClipmapValidity`, so this getter stays a lock + a relaxed increment.
		Stats.ClipmapRejectedReads.fetch_add(1u, std::memory_order_relaxed);
		return Maho::FRHITextureHandle{};
	}
	return ClipmapTextures[CascadeIndex];
}

bool FVoxelSdfModule::GetClipmapCascade(std::uint32_t CascadeIndex,
	Maho::FVoxelClipmapCascade& OutCascade) const noexcept
{
	if (CascadeIndex >= Config.ClipmapCascadeCount || CascadeIndex >= Maho::KVoxelSdfClipmapMaxCascades)
	{
		OutCascade = Maho::FVoxelClipmapCascade{};
		return false;
	}
	const std::lock_guard Lock(ClipmapMutex);
	OutCascade               = Cascades[CascadeIndex];
	OutCascade.bClipmapValid = IsClipmapSampleable(CascadeIndex);
	return true;
}

} // namespace

// No runtime dependency: the CPU surface is pure value plumbing and the GPU objects are created only
// when the host calls `Initialize`, so nothing here needs `RHI` / `Render` / `Asset` to be installed.
static constexpr const char* KVoxelSdfDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FVoxelSdfModule, "VoxelSDF", KVoxelSdfDependencies)
