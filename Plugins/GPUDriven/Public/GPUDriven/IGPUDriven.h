/// @file
/// @brief Pure interface for the GPU-DRIVEN geometry mechanism (`IGPUDrivenService`): one SoA
///        "mega" geometry pool, a per-frame GPU scene of instances, a compute cull pass and ONE
///        multi-draw-indirect call, instead of one CPU draw call per object.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO app assumption.** Nothing here names an entity, a level, a material, a camera component
///     or a game mode: it speaks about mesh ranges, instances, a view and a draw count. The game side
///     decides what those mean, so `GPUDriven.dll` installs in a CLI / headless process exactly like it
///     does inside the game.
///   - **ZERO GPU type in the ABI.** No `vulkan.h`, no `IRHI` handle, no `IRender` handle: every value
///     below is plain data (`FMat4`, `FVec4`, `uint32`, spans). The plugin owns its own GPU buffers and
///     exposes only counters, so a consumer links the header-only `GPUDriven.Interfaces` target and
///     resolves the service through `Maho::GetService<IGPUDrivenService>()` at run time.
///   - **One pool, N ranges.** All meshes share ONE position / normal / uv0 vertex stream and ONE 32-bit
///     index stream; a mesh is a `(FirstIndex, IndexCount, VertexBase)` window, which is exactly what
///     `VkDrawIndexedIndirectCommand::FirstIndex` / `VertexOffset` address.
///   - **The CPU submits ONE draw.** The cull compute pass decides what is visible and writes the
///     indirect command list + the draw count; the graphics pass issues one
///     `DrawIndexedIndirectCount`. `GetLastFrameStats()` reports what the GPU actually chose.
///   - **Every category enum / field is called `Type`**, never `Kind`.
///
/// @note Mobile (Vulkan 1.1) contract: the RHI's indirect entry points are SAFE no-ops there, so this
///       plugin initializes, accepts meshes and instances, and simply draws nothing. A caller detects it
///       through `IsIndirectSupported()` instead of probing the device itself.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

#include <cmath>

namespace Maho
{

/// @brief The `MeshId` sentinel `RegisterMesh` answers on failure (`0 .. N-1` are dense and valid).
inline constexpr std::uint32_t KGPUDrivenInvalidMeshId = 0xFFFFFFFFu;

/// @brief A cap on registered mesh ranges (one range per mesh; the pool grows, the range table doesn't).
inline constexpr std::size_t KGPUDrivenMaxMeshRanges = 4096;

/// @brief A cap on instances per frame (the cull pass dispatches one thread per instance).
/// @brief Hard ceiling on instances (262144). The 10^5 benchmark in `RHIDemo` is what sets this: the pipeline
///        has to be representable at that scale before "O(1) submission" means anything.
inline constexpr std::size_t KGPUDrivenMaxInstances = 1u << 18;

/// @brief How many frustum planes a view declares (left / right / bottom / top / near / far).
inline constexpr std::uint32_t KGPUDrivenFrustumPlaneCount = 6;

/// @brief One quantized object-space position: `UNORM16` xyz inside the mesh's own AABB (+ pad).
///
/// 8 bytes instead of a `Float3`'s 12, at SUB-MILLIMETRE precision for a 20 m mesh: 65535 steps over 20 m is
/// 0.3 mm, so the worst-case error is ~0.15 mm. FP16 was rejected on purpose — its 10-bit mantissa loses
/// centimetres at that scale, which opens visible seams on large geometry.
struct FGPUDrivenQuantizedPosition
{
	std::uint16_t X = 0;
	std::uint16_t Y = 0;
	std::uint16_t Z = 0;
	std::uint16_t Pad = 0;
};

/// @brief Octahedral unit-normal encoding (`SNORM16` x2, 4 bytes).
struct FGPUDrivenQuantizedNormal
{
	std::int16_t X = 0;
	std::int16_t Y = 0;
};

/// @brief The CANONICAL position codec — the vertex stage mirrors this arithmetic exactly.
[[nodiscard]] inline FGPUDrivenQuantizedPosition QuantizePosition(const FVec3& Local, const FVec3& Min,
	const FVec3& Extent) noexcept
{
	const auto Unit = [](float Value)
	{
		const float Clamped = (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
		return static_cast<std::uint16_t>(Clamped * 65535.0f + 0.5f);
	};
	FGPUDrivenQuantizedPosition Result;
	Result.X = Unit(Extent.X > 0.0f ? (Local.X - Min.X) / Extent.X : 0.0f);
	Result.Y = Unit(Extent.Y > 0.0f ? (Local.Y - Min.Y) / Extent.Y : 0.0f);
	Result.Z = Unit(Extent.Z > 0.0f ? (Local.Z - Min.Z) / Extent.Z : 0.0f);
	return Result;
}

/// @brief Inverse of `QuantizePosition` (the exact expression the vertex stage evaluates).
[[nodiscard]] inline FVec3 DequantizePosition(const FGPUDrivenQuantizedPosition& Quantized,
	const FVec3& Min, const FVec3& Extent) noexcept
{
	constexpr float KInv = 1.0f / 65535.0f;
	return FVec3{ Min.X + static_cast<float>(Quantized.X) * KInv * Extent.X,
		Min.Y + static_cast<float>(Quantized.Y) * KInv * Extent.Y,
		Min.Z + static_cast<float>(Quantized.Z) * KInv * Extent.Z };
}

/// @brief Octahedral encode of a unit normal (the canonical form both sides share).
[[nodiscard]] inline FGPUDrivenQuantizedNormal EncodeOctahedralNormal(const FVec3& Normal) noexcept
{
	FVec3 Unit = Normal.Normalized();
	float Length = std::fabs(Unit.X) + std::fabs(Unit.Y) + std::fabs(Unit.Z);
	if (!(Length > 1.0e-8f))
	{
		return FGPUDrivenQuantizedNormal{};
	}
	Unit = Unit / Length;
	if (Unit.Z < 0.0f)
	{
		const float SignX = (Unit.X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Unit.Y >= 0.0f) ? 1.0f : -1.0f;
		const float FoldX = (1.0f - std::fabs(Unit.Y)) * SignX;
		const float FoldY = (1.0f - std::fabs(Unit.X)) * SignY;
		Unit = FVec3{ FoldX, FoldY, Unit.Z };
	}
	const auto Snap = [](float Value)
	{
		const float Clamped = (Value < -1.0f) ? -1.0f : ((Value > 1.0f) ? 1.0f : Value);
		return static_cast<std::int16_t>(Clamped * 32767.0f + (Clamped >= 0.0f ? 0.5f : -0.5f));
	};
	return FGPUDrivenQuantizedNormal{ Snap(Unit.X), Snap(Unit.Y) };
}

/// @brief Inverse of `EncodeOctahedralNormal` (the vertex stage's exact expression).
[[nodiscard]] inline FVec3 DecodeOctahedralNormal(const FGPUDrivenQuantizedNormal& Quantized) noexcept
{
	constexpr float KInv = 1.0f / 32767.0f;
	float X = static_cast<float>(Quantized.X) * KInv;
	float Y = static_cast<float>(Quantized.Y) * KInv;
	const float Z = 1.0f - std::fabs(X) - std::fabs(Y);
	if (Z < 0.0f)
	{
		const float SignX = (X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Y >= 0.0f) ? 1.0f : -1.0f;
		const float FoldX = (1.0f - std::fabs(Y)) * SignX;
		const float FoldY = (1.0f - std::fabs(X)) * SignY;
		X = FoldX;
		Y = FoldY;
	}
	return FVec3{ X, Y, Z }.Normalized();
}

/// @brief Packs a UV pair into two `UNORM16` channels (4 bytes instead of a `Float2`'s 8).
[[nodiscard]] inline std::uint32_t PackUV(const FVec2& UV) noexcept
{
	const auto Unit = [](float Value)
	{
		const float Clamped = (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
		return static_cast<std::uint16_t>(Clamped * 65535.0f + 0.5f);
	};
	return (static_cast<std::uint32_t>(Unit(UV.X)) | (static_cast<std::uint32_t>(Unit(UV.Y)) << 16u));
}

/// @brief One mesh to append to the shared pool: SoA vertex streams plus 32-bit indices.
///
/// Every span must agree with `Positions.size()` (except `Indices`, which is 3 per triangle). A mesh
/// whose streams disagree is rejected with `KGPUDrivenInvalidMeshId` instead of being uploaded.
/// @note Register meshes at a frame boundary (level load): it appends to the pool and may re-upload it.
struct FGPUDrivenMeshDesc
{
	/// @brief Object-space positions (one per vertex).
	std::span<const FVec3> Positions;

	/// @brief Unit normals, parallel to `Positions`.
	std::span<const FVec3> Normals;

	/// @brief Texture coordinates, parallel to `Positions`.
	std::span<const FVec2> UV0;

	/// @brief 32-bit index list (three per triangle), indexing this mesh's OWN vertices (0-based).
	std::span<const std::uint32_t> Indices;

	/// @brief Diagnostic name (`"Crate"`); never a lookup key.
	std::string_view DebugName;
};

/// @brief How many render-state buckets the visible set is partitioned into.
///
/// A bucket is a RENDER STATE, not a material: `Opaque`, `AlphaTest`, `TwoSided`, `Custom`. The cull pass
/// compacts each one into its own run of draw commands and its own counter, so the draw stage issues ONE
/// `DrawIndexedIndirectCount` per bucket instead of sorting the whole list on the GPU (an O(N log N) sort
/// for something a 4-way bucket partition does in O(N)).
inline constexpr std::uint32_t KGPUDrivenBucketCount = 4;

/// @brief One instance the GPU scene renders this frame.
///
/// `BoundsCenter` / `BoundsRadius` are in WORLD space and are what the cull pass tests, so a caller must
/// publish a bound that really encloses the transformed mesh — a bound of radius 0 disables culling for
/// that instance (it is always drawn, which is the safe default).
struct FGPUDrivenInstanceDesc
{
	/// @brief Object-to-world transform (the shader multiplies positions by it).
	FMat4 Model = FMat4::Identity();

	/// @brief Linear RGBA multiplied into the fragment colour (alpha < 1 is returned as-is).
	FVec4 Tint{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief World-space centre of the culling bound.
	FVec3 BoundsCenter{};

	/// @brief World-space radius of the culling bound (`<= 0` means "always visible").
	float BoundsRadius = 0.0f;

	/// @brief Which registered mesh range this instance draws.
	std::uint32_t MeshId = KGPUDrivenInvalidMeshId;

	/// @brief Opaque per-instance payload the game may use to map a GPU draw back to its own object.
	std::uint32_t UserData = 0;

	/// @brief Which render-state bucket this instance belongs to (`0 .. KGPUDrivenBucketCount-1`).
	///
	/// Clamped by the plugin (an out-of-range value falls into the last bucket rather than being dropped),
	/// so a caller that never sets it lands in bucket 0 — one bucket, one draw, exactly the old behaviour.
	std::uint32_t Bucket = 0;

	/// @brief Which registered material shades this instance (`GetGPUDrivenMaterialRegistry()`).
	///
	/// `0` is the built-in default, so a caller that never sets it renders unchanged; an out-of-range id
	/// falls back to it instead of reading another material's record.
	std::uint32_t MaterialId = 0;
};

/// @brief How many views one frame may declare (main / shadow cascades / reflection probes).
inline constexpr std::uint32_t KGPUDrivenMaxViews = 4;

/// @brief One view: the camera matrix, the frustum, the lighting and the targets it draws into.
///
/// A view is a (camera, target pair) tuple, so the SAME resident GPU scene can be culled and drawn for the
/// main camera, a shadow cascade and a planar reflection in one frame — each with its own visible list and
/// its own draw arguments, never sharing a count.
///
/// Plane convention (the same one `Frustum` tests use everywhere): `dot(Point, xyz) + w >= 0` is inside.
/// A plane array of all zeros culls nothing (every instance passes), which keeps a caller that only
/// wants the MDI path from having to author planes.
struct FGPUDrivenViewDesc
{
	/// @brief View * Projection of the camera this frame draws from.
	FMat4 ViewProj = FMat4::Identity();

	/// @brief Six inward planes: `{xyz = unit normal, w = d}`.
	FVec4 FrustumPlanes[KGPUDrivenFrustumPlaneCount]{};

	/// @brief Unit vector TOWARDS the light (the fragment shading term).
	FVec3 LightDir{ 0.35f, 0.86f, 0.36f };

	/// @brief Camera world position (used for the specular / fog term).
	FVec3 CameraPos{};

	/// @brief Persistent colour target this view draws into (must exist via `CreateOrResizeRenderTarget`).
	std::string_view ColorTargetName;

	/// @brief Persistent depth target this view draws into.
	std::string_view DepthTargetName;
};

/// @brief One in-place instance update: the slot to overwrite plus the new value.
///
/// The delta form of `SetInstances`. A world that moves a handful of objects per frame must not re-upload a
/// 100k-entry table: it publishes only the entries that actually changed, and the plugin scatters them into
/// the resident GPU scene. `Index` is the position in the table published by `SetInstances` (or by an
/// earlier update), so the caller owns that mapping.
struct FGPUDrivenInstanceUpdate
{
	/// @brief Target row in the GPU scene (`>= InstanceCount` is ignored, never clamped onto another row).
	std::uint32_t Index = 0;

	/// @brief The new value for that row.
	FGPUDrivenInstanceDesc Instance{};
};

/// @brief What the GPU actually did last frame (the observable that proves culling ran).
struct FGPUDrivenFrameStats
{
	/// @brief Instances published by `SetInstances`.
	std::uint32_t Instances = 0;

	/// @brief Mesh ranges registered in the pool.
	std::uint32_t MeshRanges = 0;

	/// @brief Draw commands the cull pass wrote (== `Visible` when the count buffer was read back).
	std::uint32_t DrawCalls = 0;

	/// @brief Instances the cull pass kept (`0` until `GetGpuVisibleCount` read the counter back).
	std::uint32_t Visible = 0;

	/// @brief How many rows the GPU scene had scattered into it last frame (`0` when nothing changed).
	///
	/// The observable behind the "delta, not full re-upload" claim: a steady-state frame that only moves ten
	/// objects must report `10`, and a frame with no change must report `0` (and record no scatter pass).
	std::uint32_t Scattered = 0;
};

/// @brief The GPU-driven geometry mechanism (implemented by the anonymous `GPUDriven.dll` plugin).
///
/// Threading contract: `Initialize` / `Shutdown` / `RegisterMesh` / `ClearMeshes` / `SetInstances` /
/// `SetView` / `SetRenderTargets` are FRAME-THREAD calls (they create GPU objects or publish state);
/// the pure queries are safe from any thread. `GetGpuVisibleCount` BLOCKS on a device readback, so it
/// belongs at a frame boundary (a test, a stats overlay), never inside a pass.
class IGPUDrivenService
{
public:
	virtual ~IGPUDrivenService() = default;

	/// @brief Creates the per-slot instance buffers and the range table, and registers the draw feature.
	///
	/// @param MaxInstances  Upper bound on instances per frame (clamped into `[1, KGPUDrivenMaxInstances]`).
	/// @param MaxMeshRanges Upper bound on registered meshes (clamped into `[1, KGPUDrivenMaxMeshRanges]`).
	/// @return `false` when `IRHI` / `IRenderService` are absent or not initialized. Nothing is left
	///         half-initialized: a failure releases everything this call created.
	/// @note The renderer must be up FIRST: the pipeline cache and the RDG belong to it, and the feature
	///       this registers is walked by the renderer's own per-stage loop.
	virtual bool Initialize(std::uint32_t MaxInstances = 65536,
		std::uint32_t MaxMeshRanges = 4096) = 0;

	/// @brief Releases every GPU object this plugin owns. Idempotent, safe after a failed `Initialize`.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the device really executes indirect draws (Desktop / HighEnd).
	///
	/// `false` on Mobile (Vulkan 1.1), where the RHI's indirect entry points are safe no-ops: this plugin
	/// then uploads and culls normally but issues no visible geometry.
	[[nodiscard]] virtual bool IsIndirectSupported() const noexcept = 0;

	// ── The mega geometry pool ─────────────────────────────────────────────────────────────

	/// @brief Appends one mesh to the shared pool and returns its dense `MeshId`.
	///
	/// The vertex streams are concatenated and the index list is stored pool-relative, so the mesh draws
	/// with `FirstIndex = Range.FirstIndex`, `VertexOffset = Range.VertexBase` and `IndexCount` exactly
	/// as the descriptor declared. A degenerate descriptor (empty / mismatched streams) is rejected.
	/// @return `MeshId`, or `KGPUDrivenInvalidMeshId` when the range table is full or a stream is invalid.
	virtual std::uint32_t RegisterMesh(const FGPUDrivenMeshDesc& Desc) = 0;

	/// @brief Drops every registered range and rewinds the pool (the GPU buffers are kept for reuse).
	virtual void ClearMeshes() = 0;

	/// @brief Releases one mesh's pool window so a later `RegisterMesh` can reuse it.
	///
	/// The window goes back to the sub-allocator and is MERGED with its neighbours, so a load/unload cycle
	/// returns the pool to its initial fragmentation instead of growing. Instances still naming this
	/// `MeshId` become invisible (the range is dead), never drawn against a recycled window.
	/// @return `false` when `MeshId` is not a live range.
	virtual bool UnregisterMesh(std::uint32_t MeshId) = 0;

	/// @brief How many mesh ranges are registered right now.
	[[nodiscard]] virtual std::size_t GetMeshRangeCount() const noexcept = 0;

	/// @brief Total vertices currently resident in the pool (diagnostics / capacity assertions).
	[[nodiscard]] virtual std::size_t GetPoolVertexCount() const noexcept = 0;

	/// @brief Total bytes this pool has ever pushed to the GPU (the "append is a delta" observable).
	///
	/// Appending N meshes must add only their own bytes: a whole-pool re-upload would make this counter jump
	/// by hundreds of times that. It is the machine-checkable form of "the pool never re-uploads itself".
	[[nodiscard]] virtual std::uint64_t GetUploadedBytesTotal() const noexcept = 0;

	// ── The GPU scene ──────────────────────────────────────────────────────────────────────

	/// @brief Publishes this frame's instances (copied, so the caller keeps ownership of its array).
	///
	/// Instances whose `MeshId` is not a live range are skipped by the cull pass, never drawn with a stale
	/// range. A count above `MaxInstances` is truncated at the cap rather than rejected.
	virtual void SetInstances(std::span<const FGPUDrivenInstanceDesc> Instances) = 0;

	/// @brief How many instances are published (the count `SetInstances` truncated to the cap).
	[[nodiscard]] virtual std::size_t GetInstanceCount() const noexcept = 0;

	/// @brief Overwrites specific rows of the GPU scene, re-uploading ONLY those rows.
	///
	/// This is the steady-state path: a moving object publishes one update, the plugin writes one 128 B
	/// scatter record and lets a compute pass fold it into the resident scene. Batching many updates in one
	/// call is the intended usage (one dispatch for the whole batch), and an empty span is a no-op that
	/// records nothing at all.
	///
	/// @note The CPU mirror is updated too, so a later `GetLastFrameStats()` / re-publish sees the same data.
	///       An `Index` beyond the published count is SKIPPED (never folded onto row 0), which keeps a stale
	///       index from silently teleporting an unrelated object.
	virtual void UpdateInstances(std::span<const FGPUDrivenInstanceUpdate> Updates) = 0;

	/// @brief Publishes this frame's view (camera matrix + frustum planes + light).
	///
	/// Single-view convenience: it overwrites view 0 and keeps any target names already set. A frame that
	/// needs several views (shadow cascades, reflections) calls `SetViews` instead.
	virtual void SetView(const FGPUDrivenViewDesc& View) = 0;

	/// @brief Publishes EVERY view this frame renders, replacing the previous set.
	///
	/// Each view owns its frustum, its camera and (optionally) its own target pair; the plugin culls the
	/// shared GPU scene once per view and issues one `DrawIndexedIndirectCount` per view. Views beyond
	/// `KGPUDrivenMaxViews` are ignored.
	/// @return How many views were accepted (the count `GetViewCount()` will report).
	virtual std::uint32_t SetViews(std::span<const FGPUDrivenViewDesc> Views) = 0;

	/// @brief How many views are published right now.
	[[nodiscard]] virtual std::uint32_t GetViewCount() const noexcept = 0;

	/// @brief Names the persistent render targets view 0 draws into.
	///
	/// Both must already exist through `IRenderService::CreateOrResizeRenderTarget`; the feature imports
	/// them per frame and resizes with them. Until both are named, no pass is recorded for that view.
	virtual void SetRenderTargets(std::string_view ColorTargetName,
		std::string_view DepthTargetName) = 0;

	// ── Observability ──────────────────────────────────────────────────────────────────────

	/// @brief Counters from the last built frame (never blocks).
	[[nodiscard]] virtual FGPUDrivenFrameStats GetLastFrameStats() const noexcept = 0;

	/// @brief Reads one view's GPU draw counter back and reports how many instances survived culling.
	///
	/// This is the verification hook: it proves the cull pass ran on the device (per view) and did not keep
	/// everything unconditionally. BLOCKING (one device readback), so call it at a frame boundary.
	/// @param ViewIndex Which published view to read (`>= GetViewCount()` answers `false`).
	/// @return `false` when the plugin is not initialized / indirect draws are unsupported.
	virtual bool GetGpuVisibleCount(std::uint32_t ViewIndex, std::uint32_t& OutVisible) = 0;

	/// @brief How many instances the previous-frame pyramid DEFERRED for this view (Phase-2 candidates).
	///
	/// A deferred instance is not culled yet: it is queued for a re-test against the pyramid built from the
	/// CURRENT frame. This accessor exists so a regression can prove the queue is populated -- without a
	/// populated queue the two-phase loop is untested.
	virtual bool GetGpuDeferredCount(std::uint32_t ViewIndex, std::uint32_t& OutDeferred) = 0;

	/// @brief Reads one view's PER-BUCKET counters back (the proof that bucketing really partitioned).
	///
	/// Same blocking contract as `GetGpuVisibleCount`. A caller that never sets `Bucket` sees every visible
	/// instance in `OutCounts[0]` and zeros elsewhere, which is exactly the single-bucket behaviour.
	virtual bool GetGpuBucketCounts(std::uint32_t ViewIndex,
		std::uint32_t (&OutCounts)[KGPUDrivenBucketCount]) = 0;
};

/// @brief Anonymous cross-DLL lookup of the GPU-driven service (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenService* GetGPUDriven() noexcept
{
	return GetService<IGPUDrivenService>();
}

static_assert(std::is_trivially_copyable_v<FGPUDrivenInstanceDesc>
		&& std::is_trivially_copyable_v<FGPUDrivenViewDesc>
		&& std::is_trivially_copyable_v<FGPUDrivenFrameStats>,
	"Every value that crosses the DLL boundary must stay trivially copyable");

static_assert(!std::is_polymorphic_v<FGPUDrivenInstanceDesc>
		&& !std::is_polymorphic_v<FGPUDrivenViewDesc>,
	"The instance / view values must stay vtable-free: a consumer memcpys them into its own batch");

static_assert(std::extent_v<decltype(FGPUDrivenViewDesc::FrustumPlanes)> == KGPUDrivenFrustumPlaneCount,
	"the frustum plane array is the contract the cull shader indexes");

} // namespace Maho
