/// @file
/// @brief The INDEPENDENT voxel / signed-distance-field mechanism (`IVoxelSDFService`): a two-level
///        sparse brick volume (L1 `R32_UInt` indirection + L2 `R8_UNorm` physical brick pool), a pure-CPU
///        exact mesh-to-SDF baker with a `.masset` payload, a FOUR-cascade toroidal 3D clipmap and the
///        standard GLSL snippet a compute pass includes (`KVoxelSdfGlsl`: empty-brick short-circuit,
///        1-texel-border trilinear brick sampling, wrap-aware clipmap sampling, global sphere trace).
///
/// Why the storage is TWO-LEVEL (UE Volumetric Lightmap / UE5 Global SDF shape):
///   - **Level 1 is one `R32_UInt` texel per brick.** It packs `BrickX(10b) | BrickY(10b) | BrickZ(10b)
///     | State(2b)`, so a `texelFetch` answers "is there anything here at all?" for an entire
///     `6x6x6`-voxel cell. `Empty` (pure air) and `Solid` (deep interior) cost ZERO level-2 storage and
///     a sphere trace skips the whole brick AABB / returns `-MaxDistance` after ONE fetch.
///   - **Level 2 is a fixed-budget `R8_UNorm` pool.** A physical brick is `8x8x8` texels: `6` usable
///     voxels plus a `1`-texel protective border on BOTH sides. The border is what makes a hardware
///     trilinear `sampler3D` fetch seamless across a brick edge (the last usable voxel of brick N and
///     the first usable voxel of brick N+1 are the SAME world sample, duplicated into both borders), and
///     it is what makes a central-difference gradient read a neighbouring brick instead of clamping.
///   - The `6 + 2 = 8` arithmetic is deliberate: `8` is a cache line, a GPU workgroup, and a power of
///     two, so a brick's pool address is `(Brick.xyz * 8)` with no multiply/shift chain at all.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` only. It names no
///       `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel` / `SurfaceCache` symbol, and it
///       does not include `<Asset/...>` (the optional `.masset` codec lives in `VoxelSDFCodec.h`).
///       `VoxelSDF.dll` therefore installs in a CLI / server process with no device and no asset hub.
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Brick geometry constants (the whole format is derived from these three numbers)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Voxels a brick really covers per axis (`6`).
inline constexpr std::uint32_t KVoxelBrickUsable = 6;

/// @brief Protective border texels per side (`1` each -> the usable range is `[1, 6]` in the physical).
inline constexpr std::uint32_t KVoxelBrickBorder = 1;

/// @brief Physical brick edge in texels (`6 + 2 == 8`, a power of two / cache line / workgroup).
inline constexpr std::uint32_t KVoxelBrickPhysical = KVoxelBrickUsable + 2u * KVoxelBrickBorder;

/// @brief Texels in ONE physical brick (`8 * 8 * 8 == 512`).
inline constexpr std::uint32_t KVoxelBrickTexels =
	KVoxelBrickPhysical * KVoxelBrickPhysical * KVoxelBrickPhysical;

/// @brief Largest brick coordinate the 10-bit L1 field can carry (`0 .. 1023`).
inline constexpr std::uint32_t KVoxelBrickCoordMax = 1023u;

/// @brief Number of nested toroidal 3D clipmap cascades (`16 m / 64 m / 256 m / 1024 m`).
inline constexpr std::uint32_t KVoxelSdfClipmapCascades = 4u;

/// @brief Largest number of SDF instances the service will track at once.
inline constexpr std::uint32_t KVoxelSdfMaxInstances = 256u;

/// @brief The state a level-1 indirection texel carries in bits 30..31.
///
/// The three values are the whole point of the two-level scheme: only `Allocated` consumes a level-2
/// brick, so a scene that is 80 % air and 10 % interior spine pays for 10 % of the bricks.
enum class EVoxelBrickState : std::uint32_t
{
	Empty     = 0, ///< pure air: every sample is `+MaxDistance` (0 physical brick, trace skips the AABB)
	Solid     = 1, ///< deep interior: every sample is `-MaxDistance` (0 physical brick, trace stops)
	Allocated = 2, ///< a real `8x8x8` physical brick lives at `(BrickX, BrickY, BrickZ)` in the pool
};

/// @brief Packs one level-1 indirection entry (`BrickX(10) | BrickY(10) | BrickZ(10) | State(2)`).
[[nodiscard]] constexpr std::uint32_t EncodeVoxelBrickEntry(std::uint32_t BrickX, std::uint32_t BrickY,
	std::uint32_t BrickZ, EVoxelBrickState State) noexcept
{
	return ((BrickX & KVoxelBrickCoordMax))
		| ((BrickY & KVoxelBrickCoordMax) << 10u)
		| ((BrickZ & KVoxelBrickCoordMax) << 20u)
		| ((static_cast<std::uint32_t>(State) & 3u) << 30u);
}

/// @brief Brick X of a level-1 entry (`bits 0..9`).
[[nodiscard]] constexpr std::uint32_t GetVoxelBrickX(std::uint32_t Entry) noexcept
{
	return Entry & KVoxelBrickCoordMax;
}

/// @brief Brick Y of a level-1 entry (`bits 10..19`).
[[nodiscard]] constexpr std::uint32_t GetVoxelBrickY(std::uint32_t Entry) noexcept
{
	return (Entry >> 10u) & KVoxelBrickCoordMax;
}

/// @brief Brick Z of a level-1 entry (`bits 20..29`).
[[nodiscard]] constexpr std::uint32_t GetVoxelBrickZ(std::uint32_t Entry) noexcept
{
	return (Entry >> 20u) & KVoxelBrickCoordMax;
}

/// @brief State of a level-1 entry (`bits 30..31`).
[[nodiscard]] constexpr EVoxelBrickState GetVoxelBrickState(std::uint32_t Entry) noexcept
{
	return static_cast<EVoxelBrickState>(Entry >> 30u);
}

/// @brief Encodes one signed distance into the `R8_UNorm` brick-pool convention.
///
/// `norm = clamp(d / MaxDistance * 0.5 + 0.5, 0, 1)`: `0` is `-MaxDistance` (deep interior), `128/255`
/// is the surface, `255` is `+MaxDistance` (far air). Clamping is CONSERVATIVE on purpose: a decoded
/// value is always `<=` the true distance, which is exactly the invariant sphere tracing needs to never
/// step through a surface.
[[nodiscard]] inline float EncodeVoxelSdfDistance(float Distance, float MaxDistance) noexcept
{
	const float Range = (MaxDistance > 0.0f) ? MaxDistance : 1.0f;
	const float Norm  = Distance / Range * 0.5f + 0.5f;
	return (Norm < 0.0f) ? 0.0f : ((Norm > 1.0f) ? 1.0f : Norm);
}

/// @brief Decodes an `R8_UNorm` brick-pool texel back to a signed distance.
[[nodiscard]] inline float DecodeVoxelSdfDistance(float Norm, float MaxDistance) noexcept
{
	return (Norm * 2.0f - 1.0f) * MaxDistance;
}

/// @brief Quantizes `Distance` to the exact byte a `R8_UNorm` brick pool stores.
[[nodiscard]] inline std::uint8_t QuantizeVoxelSdfDistance(float Distance, float MaxDistance) noexcept
{
	const float      Norm  = EncodeVoxelSdfDistance(Distance, MaxDistance);
	constexpr float  KScale = 255.0f;
	float            Byte  = Norm * KScale + 0.5f;
	if (!(Byte > 0.0f))
	{
		Byte = 0.0f;
	}
	else if (Byte > KScale)
	{
		Byte = KScale;
	}
	return static_cast<std::uint8_t>(Byte);
}

/// @brief Decodes a stored pool byte back to its signed distance (the GPU's view of the same texel).
[[nodiscard]] inline float DecodeVoxelSdfByte(std::uint8_t Byte, float MaxDistance) noexcept
{
	return DecodeVoxelSdfDistance(static_cast<float>(Byte) / 255.0f, MaxDistance);
}

static_assert(KVoxelBrickPhysical == 8u && KVoxelBrickTexels == 512u,
	"the physical brick is 8^3 texels: a cache line, a compute workgroup and a power of two");
static_assert(KVoxelBrickUsable + 2u * KVoxelBrickBorder == KVoxelBrickPhysical,
	"a brick is its usable voxels plus one protective border on each side");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The CPU sparse two-level volume (the AUTHORITATIVE content; the GPU is a mirror of it)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What `ComputeStats` reports: the proof that sparsity really removed storage.
struct FSparseVoxelVolumeStats
{
	std::uint64_t TotalIndirectionCells = 0; ///< `BricksX * BricksY * BricksZ`
	std::uint64_t EmptyCells            = 0; ///< air bricks: 0 physical bricks each
	std::uint64_t SolidCells            = 0; ///< interior bricks: 0 physical bricks each
	std::uint64_t AllocatedBricks       = 0; ///< bricks that really own a `8x8x8` pool block
	std::uint64_t PhysicalVoxels        = 0; ///< `AllocatedBricks * 512`
	std::uint64_t DenseVoxels           = 0; ///< what a DENSE volume of the same grid would need
	std::uint64_t UsedBytes             = 0; ///< the CPU pool's real byte count
	std::uint64_t DenseBytes            = 0; ///< `DenseVoxels` bytes (one byte per voxel)
	float         CompressionRatio      = 1.0f; ///< `DenseBytes / max(UsedBytes, 1)`
	float         MinDistance           = 0.0f; ///< smallest decoded distance in the VOLUME
	float         MaxDistance           = 0.0f; ///< largest decoded distance in the VOLUME
};

/// @brief Two-level sparse SDF volume: an indirection grid of bricks plus a compact physical pool.
///
/// Storage contract (this is what makes the compression real):
///   - `Indirection` is always `BricksX * BricksY * BricksZ` words (the level-1 table, 4 B per brick);
///   - `BrickPool` holds `AllocatedBricks * 512` bytes ONLY — an `Empty` / `Solid` brick contributes
///     nothing at all, and `BrickPoolIndex` maps a brick to its pool slot (or `KInvalidPoolSlot`);
///   - `BrickPool` is therefore COMPACT (allocation order), while a GPU upload expands it into the
///     fixed-budget dense pool texture whose brick address is `(Brick.xyz * 8)` — the same brick
///     coordinate, so the shader needs no second indirection level.
struct FSparseVoxelVolume
{
	/// @brief Sentinel stored in `BrickPoolIndex` for a brick that owns no physical block.
	static constexpr std::uint32_t KInvalidPoolSlot = 0xFFFFFFFFu;

	FVec3         WorldOrigin{ -6.0f, -6.0f, -6.0f }; ///< world position of usable voxel `(0,0,0)`
	float         VoxelSize = 0.25f;                 ///< world size of one usable voxel
	float         MaxDistance = 2.0f;                ///< the `R8_UNorm` decode range
	std::uint32_t GridDimX = 0;                      ///< usable voxels along X
	std::uint32_t GridDimY = 0;                      ///< usable voxels along Y
	std::uint32_t GridDimZ = 0;                      ///< usable voxels along Z
	std::uint32_t BricksX = 0;                       ///< `ceil(GridDimX / 6)`
	std::uint32_t BricksY = 0;                       ///< `ceil(GridDimY / 6)`
	std::uint32_t BricksZ = 0;                       ///< `ceil(GridDimZ / 6)`

	/// @brief The level-1 table (`BricksX * BricksY * BricksZ` packed entries).
	std::vector<std::uint32_t> Indirection;

	/// @brief The compact physical pool (`AllocatedBricks * 512` `R8_UNorm` bytes).
	std::vector<std::uint8_t> BrickPool;

	/// @brief Per-brick pool slot (`KInvalidPoolSlot` for `Empty` / `Solid`).
	std::vector<std::uint32_t> BrickPoolIndex;

	/// @brief `true` when every dimension / count is self-consistent (a decodable volume).
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (GridDimX == 0u || GridDimY == 0u || GridDimZ == 0u || !(VoxelSize > 0.0f)
			|| !(MaxDistance > 0.0f))
		{
			return false;
		}
		if (BricksX == 0u || BricksY == 0u || BricksZ == 0u)
		{
			return false;
		}
		const std::size_t BrickCount =
			static_cast<std::size_t>(BricksX) * BricksY * BricksZ;
		return Indirection.size() == BrickCount && BrickPoolIndex.size() == BrickCount
			&& (BrickPool.size() % KVoxelBrickTexels) == 0u;
	}

	/// @brief Number of level-1 cells (`BricksX * BricksY * BricksZ`).
	[[nodiscard]] std::uint64_t GetBrickCount() const noexcept
	{
		return static_cast<std::uint64_t>(BricksX) * BricksY * BricksZ;
	}

	/// @brief Linear level-1 index of `(BrickX, BrickY, BrickZ)`, or `0xFFFFFFFF` when out of range.
	[[nodiscard]] std::uint32_t BrickIndex(std::uint32_t BrickX, std::uint32_t BrickY,
		std::uint32_t BrickZ) const noexcept
	{
		if (BrickX >= BricksX || BrickY >= BricksY || BrickZ >= BricksZ)
		{
			return 0xFFFFFFFFu;
		}
		return (BrickZ * BricksY + BrickY) * BricksX + BrickX;
	}

	/// @brief The pool slot of a brick, or `KInvalidPoolSlot` (out of range / not allocated).
	[[nodiscard]] std::uint32_t GetBrickPoolSlot(std::uint32_t BrickX, std::uint32_t BrickY,
		std::uint32_t BrickZ) const noexcept
	{
		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		return (Index == 0xFFFFFFFFu) ? KInvalidPoolSlot : BrickPoolIndex[Index];
	}

	/// @brief The state of a brick (out-of-range answers `Empty`: nothing to trace there).
	[[nodiscard]] EVoxelBrickState GetBrickState(std::uint32_t BrickX, std::uint32_t BrickY,
		std::uint32_t BrickZ) const noexcept
	{
		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		return (Index == 0xFFFFFFFFu) ? EVoxelBrickState::Empty : GetVoxelBrickState(Indirection[Index]);
	}

	/// @brief Resets every brick to `Empty` and drops the whole physical pool (idempotent).
	void Reset() noexcept
	{
		Indirection.assign(static_cast<std::size_t>(GetBrickCount()), 0u);
		BrickPoolIndex.assign(static_cast<std::size_t>(GetBrickCount()), KInvalidPoolSlot);
		BrickPool.clear();
	}

	/// @brief Allocates a physical brick (idempotent: a second call on an allocated brick is a no-op).
	///
	/// The pool block is zero-filled, i.e. it decodes to `-MaxDistance` until something writes it; an
	/// allocated-but-unwritten brick is therefore "solid", never a hole in the field.
	[[nodiscard]] bool AllocateBrick(std::uint32_t BrickX, std::uint32_t BrickY, std::uint32_t BrickZ)
	{
		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		if (Index == 0xFFFFFFFFu)
		{
			return false;
		}
		if (BrickPoolIndex[Index] != KInvalidPoolSlot)
		{
			return true;
		}
		// The lowest pool slot no brick references: a freed hole is reused, which keeps the compact pool
		// from growing monotonically across a build / rebuild cycle.
		std::uint32_t Slot = 0u;
		for (;;)
		{
			bool bReferenced = false;
			for (const std::uint32_t Referenced : BrickPoolIndex)
			{
				if (Referenced == Slot)
				{
					bReferenced = true;
					break;
				}
			}
			if (!bReferenced)
			{
				break;
			}
			++Slot;
		}
		const std::size_t RequiredBytes =
			(static_cast<std::size_t>(Slot) + 1u) * KVoxelBrickTexels;
		if (BrickPool.size() < RequiredBytes)
		{
			BrickPool.resize(RequiredBytes, std::uint8_t{ 0 });
		}
		BrickPoolIndex[Index] = Slot;
		Indirection[Index] = EncodeVoxelBrickEntry(BrickX, BrickY, BrickZ, EVoxelBrickState::Allocated);
		return true;
	}

	/// @brief Frees a physical brick and marks the cell `State` (`Empty` by default).
	///
	/// The pool is COMPACT, so freeing the LAST block shrinks the pool; freeing a middle block leaves a
	/// hole that the next `AllocateBrick` reuses (the free list is implicit in `BrickPoolIndex`).
	[[nodiscard]] bool FreeBrick(std::uint32_t BrickX, std::uint32_t BrickY, std::uint32_t BrickZ,
		EVoxelBrickState State = EVoxelBrickState::Empty)
	{
		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		if (Index == 0xFFFFFFFFu || State == EVoxelBrickState::Allocated)
		{
			return false;
		}
		const std::uint32_t Slot = BrickPoolIndex[Index];
		Indirection[Index] = EncodeVoxelBrickEntry(BrickX, BrickY, BrickZ, State);
		BrickPoolIndex[Index] = KInvalidPoolSlot;
		if (Slot == KInvalidPoolSlot)
		{
			return true;
		}
		// Shrink the pool from the END only while the highest block is unreferenced: a middle hole is
		// kept (and reused by `AllocateBrick`), so freeing never invalidates a live slot.
		bool          bAnyReferenced = false;
		std::uint32_t HighestSlot    = 0u;
		for (const std::uint32_t Referenced : BrickPoolIndex)
		{
			if (Referenced != KInvalidPoolSlot)
			{
				bAnyReferenced = true;
				HighestSlot    = (std::max)(HighestSlot, Referenced);
			}
		}
		const std::size_t RequiredBytes =
			bAnyReferenced ? (static_cast<std::size_t>(HighestSlot) + 1u) * KVoxelBrickTexels : 0u;
		if (BrickPool.size() > RequiredBytes)
		{
			BrickPool.resize(RequiredBytes);
		}
		return true;
	}

	/// @brief Writes one physical texel of one brick (`PhysX/Y/Z` in `0 .. 7`).
	[[nodiscard]] bool SetBrickTexel(std::uint32_t BrickX, std::uint32_t BrickY, std::uint32_t BrickZ,
		std::uint32_t PhysX, std::uint32_t PhysY, std::uint32_t PhysZ, std::uint8_t Value) noexcept
	{
		const std::uint32_t Slot = GetBrickPoolSlot(BrickX, BrickY, BrickZ);
		if (Slot == KInvalidPoolSlot || PhysX >= KVoxelBrickPhysical || PhysY >= KVoxelBrickPhysical
			|| PhysZ >= KVoxelBrickPhysical)
		{
			return false;
		}
		const std::uint32_t Texel = (PhysZ * KVoxelBrickPhysical + PhysY) * KVoxelBrickPhysical + PhysX;
		BrickPool[static_cast<std::size_t>(Slot) * KVoxelBrickTexels + Texel] = Value;
		return true;
	}

	/// @brief Reads one physical texel of one brick (`0` when the brick owns no block).
	[[nodiscard]] std::uint8_t GetBrickTexel(std::uint32_t BrickX, std::uint32_t BrickY,
		std::uint32_t BrickZ, std::uint32_t PhysX, std::uint32_t PhysY, std::uint32_t PhysZ) const noexcept
	{
		const std::uint32_t Slot = GetBrickPoolSlot(BrickX, BrickY, BrickZ);
		if (Slot == KInvalidPoolSlot || PhysX >= KVoxelBrickPhysical || PhysY >= KVoxelBrickPhysical
			|| PhysZ >= KVoxelBrickPhysical)
		{
			return 0u;
		}
		const std::uint32_t Texel = (PhysZ * KVoxelBrickPhysical + PhysY) * KVoxelBrickPhysical + PhysX;
		return BrickPool[static_cast<std::size_t>(Slot) * KVoxelBrickTexels + Texel];
	}

	/// @brief Writes one USABLE voxel of the global grid, keeping every shared border coherent.
	///
	/// A voxel on a brick face is the SAME world sample as the neighbouring brick's border texel, so this
	/// writes up to eight places (a corner voxel belongs to eight bricks). That is what makes a
	/// trilinear fetch continuous across a brick edge with zero seam.
	[[nodiscard]] bool SetVoxel(std::uint32_t VoxelX, std::uint32_t VoxelY, std::uint32_t VoxelZ,
		float Distance)
	{
		if (VoxelX >= GridDimX || VoxelY >= GridDimY || VoxelZ >= GridDimZ)
		{
			return false;
		}
		const std::uint8_t Byte = QuantizeVoxelSdfDistance(Distance, MaxDistance);

		// Per axis: the owning brick's usable texel, plus (only on a face) the neighbour's border texel.
		struct FAxisPlacement
		{
			std::uint32_t Brick = 0;
			std::uint32_t Texel = 0;
		};
		FAxisPlacement XPlacements[2];
		FAxisPlacement YPlacements[2];
		FAxisPlacement ZPlacements[2];
		auto            BuildPlacements = [](std::uint32_t Voxel, std::uint32_t BrickCount,
						   FAxisPlacement (&Out)[2]) -> std::uint32_t
		{
			const std::uint32_t Brick = Voxel / KVoxelBrickUsable;
			const std::uint32_t Local = Voxel % KVoxelBrickUsable;
			std::uint32_t       Count = 0;
			Out[Count].Brick = Brick;
			Out[Count].Texel = Local + KVoxelBrickBorder;
			++Count;
			if (Local == 0u && Brick > 0u)
			{
				Out[Count].Brick = Brick - 1u;
				Out[Count].Texel = KVoxelBrickPhysical - 1u;
				++Count;
			}
			else if (Local + 1u == KVoxelBrickUsable && Brick + 1u < BrickCount)
			{
				Out[Count].Brick = Brick + 1u;
				Out[Count].Texel = 0u;
				++Count;
			}
			return Count;
		};

		const std::uint32_t XCount = BuildPlacements(VoxelX, BricksX, XPlacements);
		const std::uint32_t YCount = BuildPlacements(VoxelY, BricksY, YPlacements);
		const std::uint32_t ZCount = BuildPlacements(VoxelZ, BricksZ, ZPlacements);
		for (std::uint32_t SlotZ = 0; SlotZ < ZCount; ++SlotZ)
		{
			for (std::uint32_t SlotY = 0; SlotY < YCount; ++SlotY)
			{
				for (std::uint32_t SlotX = 0; SlotX < XCount; ++SlotX)
				{
					(void)SetBrickTexel(XPlacements[SlotX].Brick, YPlacements[SlotY].Brick,
						ZPlacements[SlotZ].Brick, XPlacements[SlotX].Texel,
						YPlacements[SlotY].Texel, ZPlacements[SlotZ].Texel, Byte);
				}
			}
		}
		return true;
	}

	/// @brief Reads one USABLE voxel of the global grid (through whichever brick owns it).
	[[nodiscard]] float GetVoxel(std::uint32_t VoxelX, std::uint32_t VoxelY, std::uint32_t VoxelZ) const
		noexcept
	{
		if (VoxelX >= GridDimX || VoxelY >= GridDimY || VoxelZ >= GridDimZ)
		{
			return MaxDistance;
		}
		const std::uint32_t BrickX = VoxelX / KVoxelBrickUsable;
		const std::uint32_t BrickY = VoxelY / KVoxelBrickUsable;
		const std::uint32_t BrickZ = VoxelZ / KVoxelBrickUsable;
		const std::uint32_t Index  = BrickIndex(BrickX, BrickY, BrickZ);
		if (Index == 0xFFFFFFFFu)
		{
			return MaxDistance;
		}
		const EVoxelBrickState State = GetVoxelBrickState(Indirection[Index]);
		if (State == EVoxelBrickState::Empty)
		{
			return MaxDistance;
		}
		if (State == EVoxelBrickState::Solid)
		{
			return -MaxDistance;
		}
		const std::uint8_t Byte = GetBrickTexel(BrickX, BrickY, BrickZ,
			VoxelX % KVoxelBrickUsable + KVoxelBrickBorder,
			VoxelY % KVoxelBrickUsable + KVoxelBrickBorder,
			VoxelZ % KVoxelBrickUsable + KVoxelBrickBorder);
		return DecodeVoxelSdfByte(Byte, MaxDistance);
	}

	/// @brief Trilinear sample of the volume at a WORLD position (bit-matches the GLSL brick fetch).
	///
	/// The mapping is the one the GPU uses, exactly:
	///   `Local = (P - Origin) / VoxelSize` -> clamp to the usable grid -> brick `floor(Local / 6)` ->
	///   in-brick continuous texel `Local - Brick * 6 + 0.5` -> pool UV `(Brick * 8 + texel + 0.5) / Pool`.
	///
	/// The `+0.5` is NOT a fudge: usable voxel `j` is STORED at integer texel `j + 1`, and its world
	/// centre sits at continuous voxel coordinate `Brick * 6 + j + 0.5`, so the texel-lattice coordinate
	/// of that centre is `j + 1`. In-brick coordinates therefore land in `[0.5, 6.5]`, i.e. the fetch
	/// taps BOTH protective borders (`0` and `7`) and a brick edge interpolates instead of clamping.
	[[nodiscard]] float SampleTrilinear(const FVec3& WorldPos) const noexcept
	{
		if (!IsValid())
		{
			return MaxDistance;
		}
		const float LocalX = (WorldPos.X - WorldOrigin.X) / VoxelSize;
		const float LocalY = (WorldPos.Y - WorldOrigin.Y) / VoxelSize;
		const float LocalZ = (WorldPos.Z - WorldOrigin.Z) / VoxelSize;

		auto ClampLocal = [](float Value, std::uint32_t Dim) -> float
		{
			const float MaxValue = static_cast<float>(Dim) - 1.0e-3f;
			if (!(Value > 0.0f))
			{
				return 0.0f;
			}
			return (Value < MaxValue) ? Value : ((MaxValue > 0.0f) ? MaxValue : 0.0f);
		};
		const float ClampedX = ClampLocal(LocalX, GridDimX);
		const float ClampedY = ClampLocal(LocalY, GridDimY);
		const float ClampedZ = ClampLocal(LocalZ, GridDimZ);

		const std::uint32_t BrickX = (std::min)(static_cast<std::uint32_t>(ClampedX / KVoxelBrickUsable),
			BricksX - 1u);
		const std::uint32_t BrickY = (std::min)(static_cast<std::uint32_t>(ClampedY / KVoxelBrickUsable),
			BricksY - 1u);
		const std::uint32_t BrickZ = (std::min)(static_cast<std::uint32_t>(ClampedZ / KVoxelBrickUsable),
			BricksZ - 1u);

		const std::uint32_t Index = BrickIndex(BrickX, BrickY, BrickZ);
		if (Index == 0xFFFFFFFFu)
		{
			return MaxDistance;
		}
		const std::uint32_t Entry = Indirection[Index];
		const EVoxelBrickState State = GetVoxelBrickState(Entry);
		if (State == EVoxelBrickState::Empty)
		{
			return MaxDistance;
		}
		if (State == EVoxelBrickState::Solid)
		{
			return -MaxDistance;
		}

		// The brick the ENTRY points at (equal to the brick coordinate by construction, and read back so
		// a hand-built volume that relocates a brick still samples correctly).
		const std::uint32_t PoolBrickX = GetVoxelBrickX(Entry);
		const std::uint32_t PoolBrickY = GetVoxelBrickY(Entry);
		const std::uint32_t PoolBrickZ = GetVoxelBrickZ(Entry);
		const std::uint32_t Slot       = GetBrickPoolSlot(PoolBrickX, PoolBrickY, PoolBrickZ);
		if (Slot == KInvalidPoolSlot)
		{
			return MaxDistance;
		}

		const float TexelX = ClampedX - static_cast<float>(BrickX * KVoxelBrickUsable) + 0.5f;
		const float TexelY = ClampedY - static_cast<float>(BrickY * KVoxelBrickUsable) + 0.5f;
		const float TexelZ = ClampedZ - static_cast<float>(BrickZ * KVoxelBrickUsable) + 0.5f;

		const std::int32_t BaseX = static_cast<std::int32_t>(TexelX);
		const std::int32_t BaseY = static_cast<std::int32_t>(TexelY);
		const std::int32_t BaseZ = static_cast<std::int32_t>(TexelZ);
		const float        FracX = TexelX - static_cast<float>(BaseX);
		const float        FracY = TexelY - static_cast<float>(BaseY);
		const float        FracZ = TexelZ - static_cast<float>(BaseZ);

		const std::uint8_t* Block = BrickPool.data() + static_cast<std::size_t>(Slot) * KVoxelBrickTexels;
		float               Accum = 0.0f;
		for (std::int32_t Corner = 0; Corner < 8; ++Corner)
		{
			const std::int32_t OffsetX = Corner & 1;
			const std::int32_t OffsetY = (Corner >> 1) & 1;
			const std::int32_t OffsetZ = (Corner >> 2) & 1;
			const std::int32_t TexelIndex = ((BaseZ + OffsetZ) * static_cast<std::int32_t>(KVoxelBrickPhysical)
												+ (BaseY + OffsetY))
					* static_cast<std::int32_t>(KVoxelBrickPhysical)
				+ (BaseX + OffsetX);
			const float Weight = ((OffsetX != 0) ? FracX : (1.0f - FracX))
				* ((OffsetY != 0) ? FracY : (1.0f - FracY))
				* ((OffsetZ != 0) ? FracZ : (1.0f - FracZ));
			const std::size_t ClampedIndex = static_cast<std::size_t>(
				(TexelIndex < 0) ? 0 : ((TexelIndex >= static_cast<std::int32_t>(KVoxelBrickTexels))
										   ? static_cast<std::int32_t>(KVoxelBrickTexels) - 1
										   : TexelIndex));
			Accum += Weight * (static_cast<float>(Block[ClampedIndex]) / 255.0f);
		}
		return DecodeVoxelSdfDistance(Accum, MaxDistance);
	}

	/// @brief Recomputes the sparsity / compression statistics (a `nullptr`-free pure CPU pass).
	[[nodiscard]] FSparseVoxelVolumeStats ComputeStats() const noexcept
	{
		FSparseVoxelVolumeStats Stats;
		Stats.TotalIndirectionCells = GetBrickCount();
		Stats.DenseVoxels = static_cast<std::uint64_t>(GridDimX) * GridDimY * GridDimZ;
		Stats.DenseBytes  = Stats.DenseVoxels;

		bool  bAny    = false;
		float MinDistance = 0.0f;
		float MaxDistanceSeen = 0.0f;
		for (std::uint64_t Index = 0; Index < Stats.TotalIndirectionCells; ++Index)
		{
			switch (GetVoxelBrickState(Indirection[static_cast<std::size_t>(Index)]))
			{
			case EVoxelBrickState::Empty: ++Stats.EmptyCells; break;
			case EVoxelBrickState::Solid: ++Stats.SolidCells; break;
			case EVoxelBrickState::Allocated: ++Stats.AllocatedBricks; break;
			}
		}
		Stats.PhysicalVoxels =
			Stats.AllocatedBricks * static_cast<std::uint64_t>(KVoxelBrickTexels);
		Stats.UsedBytes = static_cast<std::uint64_t>(Indirection.size()) * sizeof(std::uint32_t)
			+ static_cast<std::uint64_t>(BrickPool.size())
			+ static_cast<std::uint64_t>(BrickPoolIndex.size()) * sizeof(std::uint32_t);

		for (const std::uint8_t Byte : BrickPool)
		{
			const float Distance = DecodeVoxelSdfByte(Byte, MaxDistance);
			if (!bAny)
			{
				MinDistance     = Distance;
				MaxDistanceSeen = Distance;
				bAny            = true;
			}
			else
			{
				MinDistance     = (std::min)(MinDistance, Distance);
				MaxDistanceSeen = (std::max)(MaxDistanceSeen, Distance);
			}
		}
		if (Stats.EmptyCells > 0u && (!bAny || MaxDistanceSeen < MaxDistance))
		{
			MaxDistanceSeen = MaxDistance;
			bAny            = true;
		}
		if (Stats.SolidCells > 0u && (!bAny || MinDistance > -MaxDistance))
		{
			MinDistance = -MaxDistance;
		}
		Stats.MinDistance = MinDistance;
		Stats.MaxDistance = MaxDistanceSeen;
		Stats.CompressionRatio = static_cast<float>(Stats.DenseBytes)
			/ static_cast<float>((std::max)(Stats.UsedBytes, std::uint64_t{ 1 }));
		return Stats;
	}
};

static_assert(std::is_trivially_copyable_v<FSparseVoxelVolumeStats>,
	"the stats struct crosses the DLL boundary as a plain value");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The pure-CPU mesh SDF value asset (zero RHI dependency; `.masset` payload of the optional codec)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What to bake: a triangle soup plus the voxel resolution and the AABB margin.
///
/// `Positions` / `Indices` are borrowed spans (`Indices` is a triangle list, `Indices.size() % 3 == 0`),
/// so a caller can bake straight out of an imported mesh with zero copies.
struct FMeshSdfInput
{
	std::span<const FVec3>        Positions;
	std::span<const std::uint32_t> Indices;
	std::uint32_t                 Resolution   = 16;   ///< voxels per axis of the baked block
	float                         BoundsMargin = 0.25f; ///< AABB expansion, as a fraction of its max extent
	const char*                   DebugName    = nullptr;
};

/// @brief A baked, purely CPU signed-distance block: the value type the `.masset` codec persists.
///
/// Encoding contract (shared with the brick pool so one decoder serves both): `0 = -MaxDistance`,
/// `127/128 ~= 0` (the surface), `255 = +MaxDistance`. Reading is trilinear (so a shader and the CPU
/// agree), and every read is CLAMPED, which is the conservativeness sphere tracing depends on.
struct FMeshSdfAsset
{
	FVec3         BoundsMin{ 0.0f, 0.0f, 0.0f };
	FVec3         BoundsMax{ 0.0f, 0.0f, 0.0f };
	float         MaxDistance = 1.0f;
	std::uint32_t ResolutionX = 0;
	std::uint32_t ResolutionY = 0;
	std::uint32_t ResolutionZ = 0;
	/// @brief `ResolutionX * ResolutionY * ResolutionZ` `R8_UNorm` voxels, X fastest.
	std::vector<std::uint8_t> Voxels;

	/// @brief `true` when the block is decodable (dims / ranges / byte count all consistent).
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (ResolutionX == 0u || ResolutionY == 0u || ResolutionZ == 0u || !(MaxDistance > 0.0f))
		{
			return false;
		}
		const std::uint64_t Expected =
			static_cast<std::uint64_t>(ResolutionX) * ResolutionY * ResolutionZ;
		if (Expected != Voxels.size())
		{
			return false;
		}
		return BoundsMax.X > BoundsMin.X && BoundsMax.Y > BoundsMin.Y && BoundsMax.Z > BoundsMin.Z;
	}

	/// @brief Total voxel count.
	[[nodiscard]] std::uint64_t GetVoxelCount() const noexcept
	{
		return static_cast<std::uint64_t>(ResolutionX) * ResolutionY * ResolutionZ;
	}

	/// @brief The LOCAL-space trilinear sample at `LocalPos` (clamped to the block).
	[[nodiscard]] float SampleLocalDistance(const FVec3& LocalPos) const noexcept
	{
		if (!IsValid())
		{
			return MaxDistance;
		}
		const float CellX = (BoundsMax.X - BoundsMin.X) / static_cast<float>(ResolutionX);
		const float CellY = (BoundsMax.Y - BoundsMin.Y) / static_cast<float>(ResolutionY);
		const float CellZ = (BoundsMax.Z - BoundsMin.Z) / static_cast<float>(ResolutionZ);

		auto ToVoxel = [](float Position, float Min, float Cell, std::uint32_t Resolution) -> float
		{
			const float Continuous = (Position - Min) / Cell - 0.5f;
			const float MaxIndex   = static_cast<float>(Resolution) - 1.0f;
			if (!(Continuous > 0.0f))
			{
				return 0.0f;
			}
			return (Continuous < MaxIndex) ? Continuous : MaxIndex;
		};

		const float VoxelX = ToVoxel(LocalPos.X, BoundsMin.X, CellX, ResolutionX);
		const float VoxelY = ToVoxel(LocalPos.Y, BoundsMin.Y, CellY, ResolutionY);
		const float VoxelZ = ToVoxel(LocalPos.Z, BoundsMin.Z, CellZ, ResolutionZ);

		const std::int32_t BaseX = static_cast<std::int32_t>(VoxelX);
		const std::int32_t BaseY = static_cast<std::int32_t>(VoxelY);
		const std::int32_t BaseZ = static_cast<std::int32_t>(VoxelZ);
		const float        FracX = VoxelX - static_cast<float>(BaseX);
		const float        FracY = VoxelY - static_cast<float>(BaseY);
		const float        FracZ = VoxelZ - static_cast<float>(BaseZ);

		const std::int32_t SizeX = static_cast<std::int32_t>(ResolutionX);
		const std::int32_t SizeY = static_cast<std::int32_t>(ResolutionY);
		const std::int32_t SizeZ = static_cast<std::int32_t>(ResolutionZ);

		float Accum = 0.0f;
		for (std::int32_t Corner = 0; Corner < 8; ++Corner)
		{
			const std::int32_t OffsetX = Corner & 1;
			const std::int32_t OffsetY = (Corner >> 1) & 1;
			const std::int32_t OffsetZ = (Corner >> 2) & 1;
			const std::int32_t SampleX = (std::min)((std::max)(BaseX + OffsetX, 0), SizeX - 1);
			const std::int32_t SampleY = (std::min)((std::max)(BaseY + OffsetY, 0), SizeY - 1);
			const std::int32_t SampleZ = (std::min)((std::max)(BaseZ + OffsetZ, 0), SizeZ - 1);
			const std::size_t  Index   = (static_cast<std::size_t>(SampleZ) * ResolutionY
										 + static_cast<std::uint32_t>(SampleY))
					* ResolutionX
				+ static_cast<std::uint32_t>(SampleX);
			const float Weight = ((OffsetX != 0) ? FracX : (1.0f - FracX))
				* ((OffsetY != 0) ? FracY : (1.0f - FracY))
				* ((OffsetZ != 0) ? FracZ : (1.0f - FracZ));
			Accum += Weight * (static_cast<float>(Voxels[Index]) / 255.0f);
		}
		return DecodeVoxelSdfDistance(Accum, MaxDistance);
	}

	/// @brief The WORLD-space sample of a NON-UNIFORMLY scaled instance (conservative by construction).
	///
	/// `InvModel` brings the world position into the block's local space; the local signed distance is
	/// then multiplied by `MinScale = min(scaleX, scaleY, scaleZ)`. That product is a strict LOWER BOUND
	/// on the true world distance (a local offset of length `d` becomes at least `d * MinScale` in world
	/// space), so a sphere trace driven by it can never step through the surface — the conservative
	/// property is the whole reason this is a separate entry point and not a matrix in the caller.
	[[nodiscard]] float SampleWorldDistance(const FVec3& WorldPos, const FMat4& InvModel,
		float MinScale) const noexcept
	{
		const FVec4 Local = InvModel * FVec4{ WorldPos.X, WorldPos.Y, WorldPos.Z, 1.0f };
		const float LocalDistance = SampleLocalDistance(FVec3{ Local.X, Local.Y, Local.Z });
		const float SafeScale = (MinScale > 0.0f) ? MinScale : 0.0f;
		return LocalDistance * SafeScale;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) GPU-side configuration / statistics (the value ABI of the service)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What `Initialize` creates: the level-1 / level-2 budget and the four clipmap cascades.
struct FVoxelSdfConfig
{
	/// @brief Level-1 (and, by the `(Brick.xyz * 8)` address rule, level-2) bricks per axis.
	std::uint32_t BricksX = 8;
	std::uint32_t BricksY = 8;
	std::uint32_t BricksZ = 8;

	/// @brief World size of one usable voxel (`0.25 m` by default).
	float VoxelSize = 0.25f;

	/// @brief The `R8_UNorm` decode range of the brick pool.
	float MaxDistance = 2.0f;

	/// @brief Texels per axis of EVERY clipmap cascade (a power of two keeps the torus modulo cheap).
	std::uint32_t ClipmapResolution = 32;

	/// @brief How many nested cascades to create (`<= KVoxelSdfClipmapCascades`).
	std::uint32_t ClipmapCascadeCount = KVoxelSdfClipmapCascades;

	/// @brief World half-extent of each cascade (`16 / 64 / 256 / 1024 m`).
	float ClipmapRadius[KVoxelSdfClipmapCascades] = { 16.0f, 64.0f, 256.0f, 1024.0f };
};

/// @brief One cascade's live state (radius, derived voxel size, camera-aligned ring origin).
struct FVoxelClipmapCascade
{
	float  Radius        = 0.0f;  ///< world half-extent this cascade covers
	float  VoxelSize     = 0.0f;  ///< `2 * Radius / Resolution`
	FVec3  Origin{};              ///< the ring's world origin, snapped to whole voxels
	std::int32_t OriginVoxels[3] = { 0, 0, 0 }; ///< the ring position in VOXELS (the wrap base)
};

/// @brief The service's cumulative counters (the observables a regression asserts against).
struct FVoxelSdfStats
{
	std::uint64_t AllocatedBricks    = 0;
	std::uint64_t EmptyCells         = 0;
	std::uint64_t SolidCells         = 0;
	std::uint64_t TotalIndirectionCells = 0;
	std::uint64_t ClipmapUpdates     = 0; ///< how many `UpdateClipmapCenter` calls really moved the ring
	std::uint64_t TotalDirtySlices   = 0; ///< cumulative boundary slices re-marked since `Initialize`
	std::uint64_t InstanceCount      = 0;
	std::uint64_t UploadCount        = 0; ///< successful non-blocking sparse-volume uploads
	std::uint64_t GpuIndirectionTexels = 0;
	std::uint64_t GpuPoolTexels      = 0;
	std::uint64_t GpuClipmapTexels   = 0;
	std::uint32_t ClipmapCascadeCount = 0;
	std::int32_t  ClipmapOriginVoxels[3] = { 0, 0, 0 };
};

/// @brief One registered SDF instance (a mesh whose baked block rides this global field).
struct FSdfInstanceDesc
{
	FMat4       LocalToWorld{};
	FVec3       LocalBoundsMin{};
	FVec3       LocalBoundsMax{};
	float       MaxDrawDistance = 0.0f;
	const char* DebugName       = nullptr;
};

/// @brief Builds a level-1 / level-2 sparse volume from a caller-supplied distance field.
///
/// `Sampler` is a PLAIN function pointer (not `std::function`): the build runs inside the plugin, so a
/// heap-allocated closure would have to be destroyed in the caller's module. `UserData` is passed back
/// verbatim, which is enough for every field a bake produces (an analytic primitive, a mesh block, a
/// collision query) without a single ABI allocation.
using FSdfVolumeSamplerFn = float (*)(const FVec3& WorldPos, void* UserData);

/// @brief Everything `BuildSparseVolume` needs (the "grid + sampler" bundle of the plan).
struct FSparseVolumeBuildDesc
{
	FVec3               WorldOrigin{ -6.0f, -6.0f, -6.0f };
	float               VoxelSize = 0.25f;
	std::uint32_t       GridDimX  = 48;
	std::uint32_t       GridDimY  = 48;
	std::uint32_t       GridDimZ  = 48;
	float               MaxDistance = 2.0f;
	FSdfVolumeSamplerFn Sampler     = nullptr;
	void*               UserData    = nullptr;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The voxel / SDF service (implemented by the anonymous `VoxelSDF.dll` plugin).
///
/// Two halves, and the split is load-bearing:
///   - the CPU half (`BakeMeshSdf` / `BuildSparseVolume` / `SampleSparseVolume`) needs NO device, so a
///     CLI / server / cook process gets the whole surface from the DLL alone;
///   - the GPU half (`Initialize` / `UploadSparseVolumeToGpu` / `UpdateClipmapCenter` / the getters)
///     requires an `IRHI`, and the upload is recorded into the CALLER's command list — never a
///     `WaitIdle`, never a `GetBlockingUploadCount()` increment.
class IVoxelSDFService
{
public:
	virtual ~IVoxelSDFService() = default;

	// ── CPU surface (works with no RHI installed at all) ───────────────────────────────────────

	/// @brief Bakes `Input` into an exact signed-distance block (deterministic, byte for byte).
	[[nodiscard]] virtual bool BakeMeshSdf(const FMeshSdfInput& Input, FMeshSdfAsset& OutAsset) = 0;

	/// @brief Builds a two-level sparse volume by sampling `Desc.Sampler` over the grid.
	[[nodiscard]] virtual bool BuildSparseVolume(const FSparseVolumeBuildDesc& Desc,
		FSparseVoxelVolume& OutVolume) = 0;

	/// @brief Trilinear sample of an already-built volume at a world position.
	[[nodiscard]] virtual float SampleSparseVolume(const FSparseVoxelVolume& Volume,
		const FVec3& WorldPos) const = 0;

	// ── GPU lifetime ──────────────────────────────────────────────────────────────────────────

	/// @brief Creates the level-1 / level-2 / clipmap textures from `Config` (needs an `IRHI`).
	[[nodiscard]] virtual bool Initialize(const FVoxelSdfConfig& Config) = 0;

	/// @brief Idempotent teardown: destroys every 3D texture and staging buffer this service owns.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	// ── GPU sparse volume ─────────────────────────────────────────────────────────────────────

	/// @brief Records a NON-BLOCKING upload of `Volume` into the 3D textures through `List`.
	///
	/// Staging is a persistently mapped `CpuToGpu` buffer (`UploadBuffer` == a memcpy, never counted), and
	/// the transfer is one `CopyBufferToTexture` per texture into the caller's command list, so
	/// `IRHI::GetBlockingUploadCount()` never moves and the caller never sees a `WaitIdle`.
	/// @return `false` when the service is not initialized or `Volume` does not fit the configured budget.
	[[nodiscard]] virtual bool UploadSparseVolumeToGpu(IRHI& RHI, const FSparseVoxelVolume& Volume,
		IRHICommandList& List) = 0;

	/// @brief Registers an SDF instance (`false` when the budget is exhausted or the desc is degenerate).
	[[nodiscard]] virtual bool RegisterSdfInstance(const FSdfInstanceDesc& Desc) = 0;

	/// @brief Advances the four-cascade toroidal ring so cascade 0 is centred on `CameraWorldPos`.
	///
	/// The ring only re-marks the BOUNDARY slices the movement exposes (`|delta|` slices per axis per
	/// cascade); a camera that moves one voxel touches `3 * Resolution^2` slices per cascade instead of
	/// the whole volume, which is the entire point of a clipmap. Returns the number of slices marked by
	/// THIS call (also accumulated into `GetStats().TotalDirtySlices`).
	[[nodiscard]] virtual std::uint32_t UpdateClipmapCenter(const FVec3& CameraWorldPos) = 0;

	// ── GPU accessors ─────────────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual FRHITextureHandle GetIndirectionTexture() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetBrickPoolTexture() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetClipmapTexture(std::uint32_t CascadeIndex) const noexcept = 0;
	[[nodiscard]] virtual bool GetClipmapCascade(std::uint32_t CascadeIndex,
		FVoxelClipmapCascade& OutCascade) const noexcept = 0;

	[[nodiscard]] virtual FVoxelSdfStats GetStats() const noexcept = 0;
	[[nodiscard]] virtual FVoxelSdfConfig GetConfig() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the voxel / SDF service (`nullptr` when not installed).
[[nodiscard]] inline IVoxelSDFService* GetVoxelSDF() noexcept
{
	return GetService<IVoxelSDFService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The standard GLSL snippet every consumer of the sparse volume / clipmap includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The canonical GLSL declarations + samplers + trace a compute / fragment pass prepends.
///
/// It is a pure TEXT constant (no shader compiler, no SPIR-V, no third-party header): the renderer's
/// `CompileGlslStageToSpirv` turns it into bytecode at run time, exactly like `KSpatialBvhGlsl`.
///
/// What it encodes (every rule of the CPU format, so GPU and CPU can never disagree):
///   - the level-1 entry unpack (`BrickX(10) | BrickY(10) | BrickZ(10) | State(2)`);
///   - the `Empty` / `Solid` short-circuit (return `+/-MaxDistance` after ONE `texelFetch`);
///   - the 1-texel-border pool mapping `(Brick * 8 + Local + 0.5 + 0.5) / PoolDim`, which is what makes
///     a hardware trilinear `sampler3D` fetch continuous across a brick edge;
///   - the wrap-aware toroidal clipmap sample (the ring is addressed modulo its resolution, so a camera
///     crossing the ring's far edge reads the freshly re-baked slice with no second texture);
///   - `VoxelSdfTraceSparse`: a conservative sphere trace that SKIPS a whole empty brick AABB per step
///     and reports how many skips it took (the counter a regression asserts is `> 0`).
inline constexpr const char* KVoxelSdfGlsl = R"glsl(
// ── Maho VoxelSDF: sparse 2-level brick volume + toroidal clipmap + global sphere trace ────────────
const int  KVS_BRICK_USABLE   = 6;
const int  KVS_BRICK_BORDER   = 1;
const int  KVS_BRICK_PHYSICAL = 8;

struct VoxelSdfVolume
{
  ivec3 IndirectionDim; // bricks per axis (the L1 3D texture's extent)
  ivec3 PoolDim;        // texels per axis of the L2 pool (IndirectionDim * 8)
  vec3  WorldOrigin;    // world position of usable voxel (0,0,0)
  vec3  GridDim;        // usable voxels per axis
  float VoxelSize;      // world size of one usable voxel
  float MaxDistance;    // the R8 decode range
};

uint  VoxelSdfBrickState(uint Entry) { return (Entry >> 30u) & 3u; }
ivec3 VoxelSdfBrickCoord(uint Entry)
{
  return ivec3(int(Entry & 1023u), int((Entry >> 10u) & 1023u), int((Entry >> 20u) & 1023u));
}
uint  VoxelSdfEncodeBrick(ivec3 Brick, uint State)
{
  return (uint(Brick.x) & 1023u) | ((uint(Brick.y) & 1023u) << 10u)
    | ((uint(Brick.z) & 1023u) << 20u) | ((State & 3u) << 30u);
}
float VoxelSdfDecodeDistance(float Norm, float MaxDistance) { return (Norm * 2.0 - 1.0) * MaxDistance; }

// The brick a world position lands in + its continuous IN-BRICK texel coordinate (border included).
// Usable voxel `j` is stored at integer texel `j + 1`, and its world centre is at continuous voxel
// coordinate `Brick * 6 + j + 0.5`, so the texel-lattice coordinate of that centre is exactly `j + 1`.
// In-brick coordinates therefore span `[0.5, 6.5]`: the fetch taps BOTH protective borders (0 and 7).
void VoxelSdfBrickOf(VoxelSdfVolume V, vec3 WorldPos, out ivec3 OutBrick, out vec3 OutTexel)
{
  vec3 Local   = (WorldPos - V.WorldOrigin) / V.VoxelSize;
  vec3 MaxLocal = max(V.GridDim - vec3(1.0e-3), vec3(0.0));
  vec3 Clamped = clamp(Local, vec3(0.0), MaxLocal);
  vec3 BrickF  = floor(Clamped / float(KVS_BRICK_USABLE));
  ivec3 Brick  = ivec3(clamp(BrickF, vec3(0.0), vec3(V.IndirectionDim - ivec3(1))));
  OutBrick = Brick;
  OutTexel = (Clamped - vec3(Brick) * float(KVS_BRICK_USABLE)) + vec3(0.5);
}

uint VoxelSdfBrickEntry(usampler3D Indirection, ivec3 Brick)
{
  return texelFetch(Indirection, Brick, 0).r;
}

// One sparse sample. OutState: 0 = Empty (air), 1 = Solid (interior), 2 = Allocated.
// Empty / Solid short-circuit BEFORE any pool fetch: that is the 80%-air win.
float VoxelSdfSampleSparse(usampler3D Indirection, sampler3D BrickPool, VoxelSdfVolume V,
  vec3 WorldPos, out uint OutState)
{
  ivec3 Brick; vec3 Texel;
  VoxelSdfBrickOf(V, WorldPos, Brick, Texel);
  uint Entry = VoxelSdfBrickEntry(Indirection, Brick);
  OutState   = VoxelSdfBrickState(Entry);
  if (OutState == 0u) { return V.MaxDistance; }
  if (OutState == 1u) { return -V.MaxDistance; }
  ivec3 PoolBase = VoxelSdfBrickCoord(Entry) * KVS_BRICK_PHYSICAL;
  vec3  TexelPos = vec3(PoolBase) + Texel;
  vec3  Uv       = (TexelPos + vec3(0.5)) / vec3(V.PoolDim);
  return VoxelSdfDecodeDistance(texture(BrickPool, Uv).r, V.MaxDistance);
}

// ── Toroidal 3D clipmap: the ring is addressed modulo its resolution ──────────────────────────────
// Nearest (one fetch) — used by a coarse pass that only needs the sign / a large step.
float VoxelSdfSampleClipmap(sampler3D Cascade, vec3 WorldPos, vec3 ClipOrigin, float VoxelSize,
  float MaxDistance, ivec3 Resolution)
{
  ivec3 Texel   = ivec3(floor((WorldPos - ClipOrigin) / VoxelSize));
  ivec3 Wrapped = ((Texel % Resolution) + Resolution) % Resolution;
  return VoxelSdfDecodeDistance(texelFetch(Cascade, Wrapped, 0).r, MaxDistance);
}

// Trilinear, wrap-aware: 8 taps whose coordinates wrap INDEPENDENTLY, which is what makes the seam
// between the two ends of the ring interpolate instead of clamping.
float VoxelSdfSampleClipmapTrilinear(sampler3D Cascade, vec3 WorldPos, vec3 ClipOrigin,
  float VoxelSize, float MaxDistance, ivec3 Resolution)
{
  vec3  Local = (WorldPos - ClipOrigin) / VoxelSize;
  vec3  Base  = floor(Local);
  vec3  Frac  = Local - Base;
  ivec3 B     = ivec3(Base);
  float Accum = 0.0;
  for (int Z = 0; Z < 2; ++Z)
  for (int Y = 0; Y < 2; ++Y)
  for (int X = 0; X < 2; ++X)
  {
    ivec3 Offset  = ivec3(X, Y, Z);
    ivec3 Wrapped = (((B + Offset) % Resolution) + Resolution) % Resolution;
    float Weight  = ((X == 0) ? (1.0 - Frac.x) : Frac.x)
                  * ((Y == 0) ? (1.0 - Frac.y) : Frac.y)
                  * ((Z == 0) ? (1.0 - Frac.z) : Frac.z);
    Accum += Weight * texelFetch(Cascade, Wrapped, 0).r;
  }
  return VoxelSdfDecodeDistance(Accum, MaxDistance);
}

// ── Global sphere trace ───────────────────────────────────────────────────────────────────────────
struct VoxelSdfTraceHit
{
  bool  Hit;
  float T;
  uint  Steps;
  uint  EmptySkips;
  vec3  Position;
};

// A ray component that keeps its SIGN when it is too small to divide by (a slab test must not flip).
float VoxelSdfSafeComponent(float Value)
{
  if (abs(Value) >= 1.0e-6) { return Value; }
  return (Value < 0.0) ? -1.0e-6 : 1.0e-6;
}

// Distance along the ray at which it leaves `Brick`'s world AABB (the empty-brick skip length).
float VoxelSdfBrickExitT(VoxelSdfVolume V, ivec3 Brick, vec3 Ro, vec3 Rd)
{
  vec3 BrickMin = V.WorldOrigin + vec3(Brick) * float(KVS_BRICK_USABLE) * V.VoxelSize;
  vec3 BrickMax = BrickMin + vec3(float(KVS_BRICK_USABLE)) * V.VoxelSize;
  vec3 SafeDir  = vec3(VoxelSdfSafeComponent(Rd.x), VoxelSdfSafeComponent(Rd.y),
                       VoxelSdfSafeComponent(Rd.z));
  vec3 Inv  = 1.0 / SafeDir;
  vec3 T0   = (BrickMin - Ro) * Inv;
  vec3 T1   = (BrickMax - Ro) * Inv;
  vec3 TMax = max(T0, T1);
  return min(min(TMax.x, TMax.y), TMax.z);
}

VoxelSdfTraceHit VoxelSdfTraceSparse(usampler3D Indirection, sampler3D BrickPool, VoxelSdfVolume V,
  vec3 Ro, vec3 Rd, float TMax, uint MaxSteps)
{
  VoxelSdfTraceHit Result;
  Result.Hit = false; Result.T = TMax; Result.Steps = 0u; Result.EmptySkips = 0u;
  Result.Position = Ro;

  vec3  Dir     = normalize(Rd);
  float MinStep = max(V.VoxelSize * 0.25, 1.0e-4);
  float HitEps  = V.VoxelSize * 0.5;
  float T       = 0.0;

  for (uint Step = 0u; Step < MaxSteps; ++Step)
  {
    if (T > TMax) { break; }
    Result.Steps = Step + 1u;
    vec3 P = Ro + Dir * T;
    uint State = 0u;
    float D    = VoxelSdfSampleSparse(Indirection, BrickPool, V, P, State);
    if (D < HitEps)
    {
      Result.Hit = true; Result.T = T; Result.Position = P;
      return Result;
    }
    if (State == 0u)
    {
      // Air brick: one fetch decided it, and the whole brick AABB is crossed in one step.
      ivec3 Brick; vec3 Texel;
      VoxelSdfBrickOf(V, P, Brick, Texel);
      float TExit = VoxelSdfBrickExitT(V, Brick, Ro, Dir);
      T += max(TExit - T, MinStep);
      Result.EmptySkips += 1u;
    }
    else
    {
      T += max(D, MinStep);
    }
  }
  return Result;
}
)glsl";

} // namespace Maho
