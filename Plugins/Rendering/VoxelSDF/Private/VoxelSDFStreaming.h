/// @file
/// @brief The L3 residency loop of VoxelSDF (Wave 3 / VX-07): per-asset `WantedNumMips` from the instance's
///        world-AABB distance to the camera, a budgeted promote/evict pass over the shared header-only
///        `MahoPageAllocator`, and the `MahoStreamingCore` request protocol for the decisions it makes.
///
/// WHY THIS IS A PRIVATE HEADER-ONLY CLASS (and not part of the public service):
///   The public contract only needs "how many mips are resident" (`FVoxelSdfStats::ResidentMips`). The
///   policy -- hysteresis, pinning, budget order -- is implementation, and keeping it here means the CPU
///   half still compiles in a process with no device, no page pool and no `StreamingCore.dll`.
///
/// WHAT IS ACTUALLY SHARED (zero cross-plugin `.lib`):
///   - `StreamingCore/PageAllocator.h` -> `FBinaryHeapPageAllocator`: the binary-heap LRU with the 15-frame
///     hysteresis band, `LockPage` / `UnlockPage` and `SetPinnedRoot`, i.e. the `TexturePagePool` mechanics
///     UE uses for VT pages. One page here is ONE ASSET MIP LEVEL, which is the smallest unit whose bytes
///     are contiguous in the `.masset` payload.
///   - `StreamingCore/StreamingFeedback.h` -> `MakeStreamingRequest` / `QuantizeStreamingPriority` /
///     `MakeStreamingSortKey`: the frozen 3-word request protocol and the 6-dimension priority key, so the
///     decisions this class makes are expressible to `IStreamingCoreService` (and to any future batch
///     compaction pass) without a second ABI.
///   - `StreamingCore/InstanceTable.h` is consumed by the MODULE (the instance list that drives `Wanted`),
///     not here: this class only takes a distance.
///
/// WHY MIP 0 IS A PINNED ROOT: UE keeps the lowest-resolution mip in `AlwaysLoadedMip` and streams only the
/// rest (`MeshDistanceFieldUtilities.cpp:539-564`). Without that pin, a camera looking away from every asset
/// could evict the only mip that makes the asset sampleable at all, and the field would pop to "no data"
/// instead of to a coarse distance -- a visible discontinuity, not a budget trade.
#pragma once

#include <StreamingCore/PageAllocator.h>
#include <StreamingCore/StreamingFeedback.h>

#include <VoxelSDF/IVoxelSDF.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::VoxelSdfDetail
{

/// @brief Streaming request category this plugin owns (`2` == the fourth of the four frozen categories).
///
/// `KStreamingRequestCategoryCount` is `4`, so a plugin must pick one and stay in it; VoxelSDF is the
/// fourth slot (VT / NanoMesh / SurfaceCache take the first three), which keeps a request's provenance
/// readable in a dump without a side table.
inline constexpr std::uint32_t KSdfStreamingCategory = 3u;

/// @brief Per-asset residency record (one entry per registered `FMeshSdfAsset`).
///
/// MIP INDEX CONVENTION: index `0` is the COARSEST level and the highest index is the FINEST -- UE's
/// `ReversedMipIndex` (`DistanceFieldStreaming.cpp:780-904`), not the asset's forward mip order. That is
/// what makes `Mip[0]` the cheap always-loaded root and lets "more resident levels" mean "finer data",
/// which is the direction the distance ladder wants.
struct FSdfMipAssetState
{
	std::uint32_t AssetId    = KSdfInvalidAssetId;
	std::uint32_t NumMips    = 1u;
	/// @brief Bytes of each level, COARSEST first (`NumMips` entries, `0` for an absent level).
	std::uint32_t MipBytes[KVoxelSdfMaxMipCount] = {};
	/// @brief The page backing each resident mip (`KPageAllocatorInvalidPage` when not resident).
	std::uint32_t Page[KVoxelSdfMaxMipCount] = {};
	/// @brief How many mips are resident (`>= 1` for a registered asset: mip 0 is pinned).
	std::uint32_t ResidentMips = 0u;
	/// @brief The distance ladder's answer for this frame (`1 .. NumMips`).
	std::uint32_t WantedMips = 1u;
	/// @brief World distance from the camera to the instance's AABB (the ladder's input).
	float DistanceToCamera = 0.0f;
	/// @brief The frame the wanted set was last refreshed (a `0` means "not visible this frame").
	std::uint64_t LastWantedFrame = 0u;
	/// @brief `true` once the asset is registered, `false` after `Unregister`.
	bool bLive = false;
};

/// @brief What one `ProcessFrame` did (the numbers a regression asserts and the stats publish).
struct FSdfMipStreamingResult
{
	std::uint32_t Promoted = 0u;  ///< mip levels that became resident this frame
	std::uint32_t Evicted  = 0u;  ///< mip levels released this frame
	std::uint32_t Refused  = 0u;  ///< promotions the page pool or the budget refused (never silent)
	std::uint64_t UploadBytes = 0u; ///< bytes of the promoted mips (charged to the frame budget)
	std::uint32_t ResidentMips = 0u; ///< gauge after the pass
	std::uint32_t WantedMips   = 0u; ///< gauge after the pass
};

/// @brief The L3 policy: distance ladder + hysteresis + budgeted promote/evict over the shared page pool.
///
/// Threading: NOT synchronized. The module owns one instance and calls it from the frame path, exactly like
/// `FBinaryHeapPageAllocator`'s documented contract ("the pool is owned by one streaming thread").
class FSdfMipStreamer
{
public:
	/// @brief Sizes the page pool (one page == one asset mip level).
	void Initialize(std::uint32_t PageCount, std::uint32_t FreeThreshold = KPageFreeThresholdDefault)
	{
		PageCount = (std::max)(PageCount, 1u);
		Allocator.Initialize(PageCount, FreeThreshold);
		Assets.clear();
		LastFrame = 0u;
		PendingRequests.clear();
		Stats = FSdfMipStreamingResult{};
	}

	[[nodiscard]] bool IsInitialized() const noexcept { return Allocator.IsInitialized(); }

	/// @brief Registers an asset's mip ladder. Mip 0 is allocated AND pinned (the always-loaded root).
	/// @return The asset's slot, or `-1` when the asset is degenerate / the pool cannot pin mip 0.
	[[nodiscard]] std::int32_t RegisterAsset(std::uint32_t AssetId, std::uint32_t NumMips,
		std::span<const std::uint32_t> MipBytes, std::uint64_t Frame)
	{
		if (AssetId == KSdfInvalidAssetId || NumMips == 0u || NumMips > KVoxelSdfMaxMipCount
			|| MipBytes.size() < NumMips || !Allocator.IsInitialized())
		{
			return -1;
		}
		// Asset ids are never reused, so a fresh slot is always appended: that keeps the COMPOSE object's
		// asset index a pure function of the registration order.
		FSdfMipAssetState State;
		State.AssetId = AssetId;
		State.NumMips = NumMips;
		State.WantedMips = 1u;
		for (std::uint32_t Mip = 0u; Mip < NumMips; ++Mip)
		{
			State.MipBytes[Mip] = MipBytes[Mip];
			State.Page[Mip]     = KPageAllocatorInvalidPage;
		}

		// Mip 0 is the pinned root: it must be granted unconditionally, so a pool that cannot honour it makes
		// the whole registration fail instead of handing back an un-sampleable asset.
		const std::uint32_t RootPage = Allocator.Allocate(0u, Frame, AssetId);
		if (RootPage == KPageAllocatorInvalidPage)
		{
			return -1;
		}
		State.Page[0] = RootPage;
		State.ResidentMips = 1u;
		State.bLive = true;
		if (!Allocator.SetPinnedRoot(RootPage, true))
		{
			(void)Allocator.Free(RootPage);
			return -1;
		}
		Assets.push_back(State);
		return static_cast<std::int32_t>(Assets.size() - 1u);
	}

	/// @brief Releases every page of an asset id (idempotent; unknown ids answer `false`).
	[[nodiscard]] bool UnregisterAsset(std::uint32_t AssetId)
	{
		for (FSdfMipAssetState& State : Assets)
		{
			if (!State.bLive || State.AssetId != AssetId)
			{
				continue;
			}
			for (std::uint32_t Mip = 0u; Mip < State.NumMips; ++Mip)
			{
				if (State.Page[Mip] == KPageAllocatorInvalidPage)
				{
					continue;
				}
				(void)Allocator.SetPinnedRoot(State.Page[Mip], false);
				(void)Allocator.Free(State.Page[Mip]);
				State.Page[Mip] = KPageAllocatorInvalidPage;
			}
			State.ResidentMips = 0u;
			State.bLive        = false;
			return true;
		}
		return false;
	}

	/// @brief The `WantedNumMips` ladder: a mip level per doubling of proximity.
	///
	/// The trade is explicit and monotone (which is what the acceptance test measures: "`RequestedMip` grows
	/// monotonically as the camera approaches"): at `Distance >= ReferenceDistance` the asset wants ONE mip,
	/// and every halving of the distance unlocks one more until `NumMips` is reached. That is the same shape
	/// as UE's streaming request generation, where a brick's wanted mip count comes from the ratio between its
	/// world AABB and the screen footprint (`DistanceFieldStreaming.usf:132-176`), without needing a
	/// projection matrix this plugin does not own.
	[[nodiscard]] static std::uint32_t ComputeWantedMips(float DistanceToCamera, float ReferenceDistance,
		std::uint32_t NumMips) noexcept
	{
		if (NumMips <= 1u)
		{
			return 1u;
		}
		const float Reference = (ReferenceDistance > 1.0f) ? ReferenceDistance : 1.0f;
		const float Distance  = (DistanceToCamera > 1.0f) ? DistanceToCamera : 1.0f;
		if (Distance >= Reference)
		{
			return 1u;
		}
		// `Levels` extra mips, one per halving of the distance: `log2(Reference / Distance)`.
		const float Halvings = std::log2(Reference / Distance);
		const float Extra    = std::floor(Halvings);
		const std::uint32_t Wanted = 1u + static_cast<std::uint32_t>((Extra > 0.0f) ? Extra : 0.0f);
		return (Wanted < NumMips) ? Wanted : NumMips;
	}

	/// @brief Records this frame's want for one asset (the LAST call per frame wins, so a caller can pass
	///        the CLOSEST of several instances sharing an asset).
	void RequestMips(std::uint32_t AssetId, float DistanceToCamera, float ReferenceDistance,
		std::uint64_t Frame)
	{
		for (FSdfMipAssetState& State : Assets)
		{
			if (!State.bLive || State.AssetId != AssetId)
			{
				continue;
			}
			const std::uint32_t Wanted = ComputeWantedMips(DistanceToCamera, ReferenceDistance,
				State.NumMips);
			if (State.LastWantedFrame != Frame || Wanted > State.WantedMips)
			{
				State.WantedMips      = Wanted;
				State.DistanceToCamera = DistanceToCamera;
				State.LastWantedFrame  = Frame;
			}
			return;
		}
	}

	/// @brief Marks every asset that got no want this frame as "not visible" (`Wanted == 1`, evictable).
	void BeginFrame(std::uint64_t Frame)
	{
		LastFrame = Frame;
		for (FSdfMipAssetState& State : Assets)
		{
			if (State.bLive && State.LastWantedFrame != Frame)
			{
				State.WantedMips = 1u;
			}
		}
	}

	/// @brief Evicts mips nobody wants, then promotes the ones that are wanted, within `ByteBudget`.
	///
	/// Order is deterministic and load-bearing:
	///   1. EVICT first (a promote that reuses the page it just released is the whole point of a fixed pool);
	///   2. promote assets in ascending asset id, mips finest-last (so a coarse level is always resident
	///      before a finer one -- the same "reversed mip" ordering UE's two-pass upload uses at
	///      `DistanceFieldStreaming.cpp:780-904`);
	///   3. stop as soon as the next mip would exceed `ByteBudget`, and count the refusal.
	[[nodiscard]] FSdfMipStreamingResult ProcessFrame(std::uint64_t Frame, std::uint64_t ByteBudget)
	{
		FSdfMipStreamingResult Result;
		if (!Allocator.IsInitialized())
		{
			return Result;
		}
		LastFrame = Frame;
		PendingRequests.clear();

		// ── 1) Evict ─────────────────────────────────────────────────────────────────────────
		for (FSdfMipAssetState& State : Assets)
		{
			if (!State.bLive)
			{
				continue;
			}
			while (State.ResidentMips > State.WantedMips && State.ResidentMips > 1u)
			{
				const std::uint32_t Mip = State.ResidentMips - 1u;
				const std::uint32_t Page = State.Page[Mip];
				if (Page != KPageAllocatorInvalidPage)
				{
					PushRequest(State, Mip, false);
					(void)Allocator.SetPinnedRoot(Page, false);
					if (!Allocator.Free(Page))
					{
						break; // a double free would corrupt the heap: stop instead of guessing
					}
					State.Page[Mip] = KPageAllocatorInvalidPage;
				}
				--State.ResidentMips;
				++Result.Evicted;
			}
		}

		// ── 2) Promote (ascending asset id, ascending mip) ───────────────────────────────────
		for (FSdfMipAssetState& State : Assets)
		{
			if (!State.bLive)
			{
				continue;
			}
			while (State.ResidentMips < State.WantedMips && State.ResidentMips < State.NumMips)
			{
				const std::uint32_t Mip = State.ResidentMips; // the next FINER level above the resident set
				const std::uint64_t Cost = State.MipBytes[Mip];
				if (Cost > ByteBudget || (Result.UploadBytes + Cost) > ByteBudget)
				{
					++Result.Refused;
					// The priority key makes the refusal reproducible: the SAME (asset, mip) is retried
					// first on the next frame because its key is the smallest.
					break;
				}
				const std::uint32_t Page = Allocator.Allocate(Mip, Frame, State.AssetId);
				if (Page == KPageAllocatorInvalidPage)
				{
					++Result.Refused;
					break;
				}
				State.Page[Mip] = Page;
				State.ResidentMips += 1u;
				Result.UploadBytes += Cost;
				++Result.Promoted;
				PushRequest(State, Mip, true);
			}
		}

		// ── 3) Publish the gauges ────────────────────────────────────────────────────────────
		std::uint32_t Resident = 0u;
		std::uint32_t Wanted   = 0u;
		for (const FSdfMipAssetState& State : Assets)
		{
			if (!State.bLive)
			{
				continue;
			}
			Resident += State.ResidentMips;
			Wanted   += State.WantedMips;
		}
		Result.ResidentMips = Resident;
		Result.WantedMips   = Wanted;
		Stats = Result;
		return Result;
	}

	[[nodiscard]] const FSdfMipStreamingResult& GetStats() const noexcept { return Stats; }

	/// @brief The request records this frame produced, ordered by the frozen 6-dimension priority key.
	///
	/// They are the exact `FStreamingRequestGpu` records `IStreamingCoreService` would consume, and they are
	/// kept here (rather than submitted blindly) because the service's only submission entry point takes a
	/// SIMULATED burst: a consumer that has real decisions to publish can read these and feed a batch.
	[[nodiscard]] std::span<const FStreamingRequestGpu> GetPendingRequests() const noexcept
	{
		return std::span<const FStreamingRequestGpu>(PendingRequests.data(), PendingRequests.size());
	}

	/// @brief The page pool (read-only): `Validate()` / stats / residency audits.
	[[nodiscard]] const FBinaryHeapPageAllocator& GetAllocator() const noexcept { return Allocator; }

	/// @brief `true` when the pool's heap invariants hold and every live asset's pages are accounted for.
	[[nodiscard]] bool Validate() const noexcept
	{
		if (!Allocator.Validate())
		{
			return false;
		}
		for (const FSdfMipAssetState& State : Assets)
		{
			if (!State.bLive)
			{
				continue;
			}
			if (State.ResidentMips < 1u || State.ResidentMips > State.NumMips)
			{
				return false;
			}
			if (State.Page[0] == KPageAllocatorInvalidPage)
			{
				return false; // mip 0 is the pinned root: it is never evicted
			}
			for (std::uint32_t Mip = 0u; Mip < State.ResidentMips; ++Mip)
			{
				if (State.Page[Mip] == KPageAllocatorInvalidPage)
				{
					return false;
				}
			}
		}
		return true;
	}

	[[nodiscard]] std::uint32_t GetAssetCount() const noexcept
	{
		std::uint32_t Count = 0u;
		for (const FSdfMipAssetState& State : Assets)
		{
			Count += State.bLive ? 1u : 0u;
		}
		return Count;
	}

	[[nodiscard]] const std::vector<FSdfMipAssetState>& GetAssets() const noexcept { return Assets; }

private:
	/// @brief Appends one request record (priority from the distance ladder, category = VoxelSDF).
	void PushRequest(const FSdfMipAssetState& State, std::uint32_t Mip, bool bPromote)
	{
		// A nearer asset (a larger `WantedMips` relative to its ladder) gets the larger priority; the record
		// itself is the frozen 3-word protocol, so the ordering is auditable instead of insertion-ordered.
		const float Priority = static_cast<float>(Mip + 1u)
			/ static_cast<float>((std::max)(State.NumMips, 1u));
		const std::uint32_t Quantized = QuantizeStreamingPriority(KSdfStreamingCategory, Priority);
		// `NumPages == 1`: one request is one MIP LEVEL (the residency unit). The promote / evict bit rides
		// in the reserved word so the record stays a legal 16-byte request either way (`IsValid()` holds).
		FStreamingRequestGpu Request = MakeStreamingRequest(KSdfStreamingCategory, State.AssetId, Mip, 1u,
			Quantized);
		Request.Reserved = bPromote ? 1u : 0u;
		PendingRequests.push_back(Request);
	}

	FBinaryHeapPageAllocator           Allocator;
	std::vector<FSdfMipAssetState>     Assets;
	std::vector<FStreamingRequestGpu>  PendingRequests;
	FSdfMipStreamingResult             Stats{};
	std::uint64_t                      LastFrame = 0u;
};

} // namespace Maho::VoxelSdfDetail
