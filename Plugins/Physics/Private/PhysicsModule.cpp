/// @file
/// @brief Anonymous `Physics.dll`: the pure-mechanism light physics service behind `IPhysicsService`.
///
/// Structure (why it is shaped this way):
///   - **Two storage layers.** A generational slot table (`Slots` + `FreeSlots`) owns the boxes, and a
///     uniform 2D XZ grid (`KCellSize` metre cells) maps a cell key to the slot indices whose AABB
///     overlaps it. A box is registered in EVERY cell its XZ extent touches, so a vertical ray (a
///     footprint probe, a dropped shot) only has to look at the single cell column it stands in.
///   - **One lock, one granularity.** `std::shared_mutex`: mutations take the exclusive lock, every
///     query takes the shared lock ONCE and then calls the `...Unlocked` helpers. No helper ever
///     re-acquires the lock (a recursive `shared_lock` can deadlock against a queued writer).
///   - **No allocation on the query path.** `Raycast` / `LineOfSight` / `MoveCapsule` only walk the
///     grid and fill a value; nothing is copied out of a vector that a writer could reallocate.
///   - **Deterministic closest hit.** A ray visits grid cells in traversal order (Amanatides-Woo DDA)
///     and keeps the FIRST box at the smallest distance, so a tie between two coplanar boxes does not
///     flicker between frames.
///   - **Bounded work per query.** The grid walk is capped by `KMaxRayCells`: a degenerate or absurdly
///     long ray answers "no hit beyond that point" instead of spinning, which is the only defensible
///     behaviour for a service a script can call with arbitrary numbers.
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <Physics/IPhysics.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

using Maho::ESurfaceType;
using Maho::FCapsuleMoveResult;
using Maho::FPhysicsBoxDesc;
using Maho::FPhysicsBoxHandle;
using Maho::FRaycastHit;
using Maho::FVec3;

/// @brief Edge length of one XZ acceleration-grid cell, in metres.
inline constexpr float KCellSize = 4.0f;

/// @brief The service's internal gravity (`m/s^2`): a caller that wants another value cancels it.
inline constexpr float KGravity = -20.0f;

/// @brief Contact skin: two surfaces closer than this are "touching", never "overlapping".
inline constexpr float KSkin = 1.0e-4f;

/// @brief Anti-penetration solver passes (a right-angle wedge resolves inside four pushes).
inline constexpr int KMaxResolveIterations = 4;

/// @brief Hard bound on the number of grid cells one ray may walk (see the file header).
inline constexpr int KMaxRayCells = 4096;

/// @brief A direction whose largest component is below this has no usable axis (degenerate ray).
inline constexpr float KMinDirectionComponent = 1.0e-8f;

/// @brief One slot of the generational box table (the storage behind `FPhysicsBoxHandle`).
struct FPhysicsBoxSlot
{
	FPhysicsBoxDesc Desc;
	std::uint32_t   Generation = 1;
	bool            bUsed      = false;
};

[[nodiscard]] bool IsFinite3(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

/// @brief Packs one grid coordinate pair into a single hash key (sign-preserving, order-preserving).
[[nodiscard]] std::uint64_t MakeCellKey(std::int32_t CellX, std::int32_t CellZ) noexcept
{
	return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(CellX)) << 32)
		| static_cast<std::uint64_t>(static_cast<std::uint32_t>(CellZ));
}

/// @brief Grid coordinate of one world coordinate (clamped so a hostile number cannot overflow).
[[nodiscard]] std::int32_t CellOf(float Coordinate) noexcept
{
	const float Clamped = std::clamp(Coordinate, -1.0e7f, 1.0e7f);
	return static_cast<std::int32_t>(std::floor(Clamped / KCellSize));
}

/// @brief Squared XZ distance from a point to a box's footprint (0 when the point is inside it).
[[nodiscard]] float SquaredDistanceToBoxXZ(float PointX, float PointZ, const FPhysicsBoxDesc& Box) noexcept
{
	const float ClampedX = std::clamp(PointX, Box.Min.X, Box.Max.X);
	const float ClampedZ = std::clamp(PointZ, Box.Min.Z, Box.Max.Z);
	const float DeltaX   = PointX - ClampedX;
	const float DeltaZ   = PointZ - ClampedZ;
	return (DeltaX * DeltaX) + (DeltaZ * DeltaZ);
}

/// @brief Slab-method ray/AABB intersection: hit distance plus the OUTWARD face normal.
///
/// @param Direction A unit-length direction (the caller normalizes once per query).
/// @return `false` when the ray misses, when the box is behind the origin, or when the hit is farther
///         than `MaxDistance`. A ray whose origin is already INSIDE the box reports distance 0 and a
///         normal opposite the direction.
[[nodiscard]] bool RayHitsBox(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
	const FPhysicsBoxDesc& Box, float& OutDistance, FVec3& OutNormal) noexcept
{
	const float Origins[3]    = { Origin.X, Origin.Y, Origin.Z };
	const float Directions[3] = { Direction.X, Direction.Y, Direction.Z };
	const float Minimums[3]   = { Box.Min.X, Box.Min.Y, Box.Min.Z };
	const float Maximums[3]   = { Box.Max.X, Box.Max.Y, Box.Max.Z };

	float Near      = 0.0f;
	float Far       = MaxDistance;
	int   FaceAxis  = -1;
	float FaceSign  = 0.0f;

	for (int Axis = 0; Axis < 3; ++Axis)
	{
		const float AxisOrigin    = Origins[Axis];
		const float AxisDirection = Directions[Axis];

		if (std::fabs(AxisDirection) <= KMinDirectionComponent)
		{
			// Parallel to this slab: the origin must already lie inside it, else the ray can never hit.
			if (AxisOrigin < Minimums[Axis] || AxisOrigin > Maximums[Axis])
			{
				return false;
			}
			continue;
		}

		float Entry = (Minimums[Axis] - AxisOrigin) / AxisDirection;
		float Exit  = (Maximums[Axis] - AxisOrigin) / AxisDirection;
		float EntryNormalSign = -1.0f; // entering through the MIN face: the normal points back down it
		if (Entry > Exit)
		{
			std::swap(Entry, Exit);
			EntryNormalSign = 1.0f; // entering through the MAX face
		}

		if (Entry > Near)
		{
			Near     = Entry;
			FaceAxis = Axis;
			FaceSign = EntryNormalSign;
		}
		if (Exit < Far)
		{
			Far = Exit;
		}
		if (Near > Far)
		{
			return false;
		}
	}

	OutDistance = Near;
	switch (FaceAxis)
	{
	case 0:  OutNormal = FVec3{ FaceSign, 0.0f, 0.0f }; break;
	case 1:  OutNormal = FVec3{ 0.0f, FaceSign, 0.0f }; break;
	case 2:  OutNormal = FVec3{ 0.0f, 0.0f, FaceSign }; break;
	default: OutNormal = (-Direction).Normalized(); break; // origin already inside the box
	}
	return true;
}

/// @brief The anonymous `Physics` module: `IModule` + `IPhysicsService`.
class FPhysicsModule final
	: public Maho::IModule
	, public Maho::IPhysicsService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IPhysicsService ───────────────────────────────────────────────────────────────────────
	FPhysicsBoxHandle AddStaticBox(const FPhysicsBoxDesc& Desc) override;
	bool              RemoveStaticBox(FPhysicsBoxHandle Handle) override;
	void              Clear() override;
	[[nodiscard]] std::size_t GetBoxCount() const noexcept override;

	bool Raycast(const FVec3& Origin, const FVec3& Direction, float MaxDistance, FRaycastHit& OutHit,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const override;

	bool LineOfSight(const FVec3& From, const FVec3& To,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const override;

	FCapsuleMoveResult MoveCapsule(const FVec3& Position, const FVec3& Velocity, float Radius,
		float Height, float Dt, float StepHeight = 0.35f,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const override;

private:
	// ── grid bookkeeping (exclusive lock held) ────────────────────────────────────────────────
	void InsertIntoGrid(std::uint32_t SlotIndex, const FPhysicsBoxDesc& Desc);
	void RemoveFromGrid(std::uint32_t SlotIndex, const FPhysicsBoxDesc& Desc);

	// ── candidate walks (shared lock held) ────────────────────────────────────────────────────
	template <typename TVisitor>
	void ForEachBoxInRange(float MinX, float MinZ, float MaxX, float MaxZ, TVisitor&& Visit) const;

	template <typename TVisitor>
	void ForEachBoxAlongRay(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
		TVisitor&& Visit) const;

	// ── query helpers (shared lock held, never re-acquire it) ─────────────────────────────────
	[[nodiscard]] bool RaycastUnlocked(const FVec3& Origin, const FVec3& UnitDirection,
		float MaxDistance, FRaycastHit& OutHit, std::uint32_t LayerMask) const;

	[[nodiscard]] bool OverlapsCylinder(const FVec3& Feet, float Radius, float Height,
		std::uint32_t LayerMask) const;

	[[nodiscard]] bool FindGround(const FVec3& Feet, float Radius, float MaxDrop,
		std::uint32_t LayerMask, float& OutGroundY, ESurfaceType& OutSurface) const;

	[[nodiscard]] bool FindBestPushOut(const FVec3& Feet, float Radius, float Height,
		std::uint32_t LayerMask, FVec3& OutPush) const;

	[[nodiscard]] static bool ComputePushOut(const FPhysicsBoxDesc& Box, const FVec3& Feet,
		float Radius, float Height, FVec3& OutPush);

	[[nodiscard]] const FPhysicsBoxSlot& SlotAt(std::uint32_t SlotIndex) const noexcept
	{
		return Boxes[static_cast<std::size_t>(SlotIndex - 1u)];
	}

	mutable std::shared_mutex Mutex;
	std::vector<FPhysicsBoxSlot> Boxes;
	std::vector<std::uint32_t>   FreeSlots;
	std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> Grid;
	std::size_t                  LiveBoxCount = 0;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FPhysicsModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetPhysicsService() != nullptr)
	{
		MAHO_LOG_ERROR("Physics", "an IPhysicsService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IPhysicsService>(this))
	{
		MAHO_LOG_ERROR("Physics", "the IPhysicsService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("Physics", "light physics service installed (static AABBs + raycast + LOS + capsule)");
	return true;
}

void FPhysicsModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IPhysicsService>(this);

	const std::unique_lock Lock(Mutex);
	Boxes.clear();
	FreeSlots.clear();
	Grid.clear();
	LiveBoxCount = 0;

	MAHO_LOG_INFO("Physics", "light physics service shut down (every box and grid cell released)");
}

// ── static box table ─────────────────────────────────────────────────────────────────────────────

FPhysicsBoxHandle FPhysicsModule::AddStaticBox(const FPhysicsBoxDesc& Desc)
{
	if (!IsFinite3(Desc.Min) || !IsFinite3(Desc.Max))
	{
		return FPhysicsBoxHandle{};
	}

	// Per-axis normalization: an inverted corner pair is a caller convenience, never an empty box.
	FPhysicsBoxDesc Normalized = Desc;
	Normalized.Min = FVec3{ std::min(Desc.Min.X, Desc.Max.X), std::min(Desc.Min.Y, Desc.Max.Y),
		std::min(Desc.Min.Z, Desc.Max.Z) };
	Normalized.Max = FVec3{ std::max(Desc.Min.X, Desc.Max.X), std::max(Desc.Min.Y, Desc.Max.Y),
		std::max(Desc.Min.Z, Desc.Max.Z) };

	const std::unique_lock Lock(Mutex);

	std::uint32_t SlotIndex = 0;
	if (!FreeSlots.empty())
	{
		SlotIndex = FreeSlots.back();
		FreeSlots.pop_back();
	}
	else
	{
		Boxes.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Boxes.size());
	}

	FPhysicsBoxSlot& Target = Boxes[static_cast<std::size_t>(SlotIndex - 1u)];
	Target.Desc = Normalized;
	Target.bUsed = true;

	InsertIntoGrid(SlotIndex, Target.Desc);
	++LiveBoxCount;

	FPhysicsBoxHandle Handle;
	Handle.Index      = SlotIndex;
	Handle.Generation = Target.Generation;
	return Handle;
}

bool FPhysicsModule::RemoveStaticBox(FPhysicsBoxHandle Handle)
{
	const std::unique_lock Lock(Mutex);

	if (Handle.Index == 0 || static_cast<std::size_t>(Handle.Index) > Boxes.size())
	{
		return false;
	}

	FPhysicsBoxSlot& Target = Boxes[static_cast<std::size_t>(Handle.Index - 1u)];
	if (!Target.bUsed || Target.Generation != Handle.Generation)
	{
		return false; // stale / foreign handle: nothing is removed, nothing is dereferenced
	}

	RemoveFromGrid(Handle.Index, Target.Desc);

	Target.bUsed = false;
	Target.Generation += 1u;
	if (Target.Generation == 0)
	{
		Target.Generation = 1; // a generation is never 0: 0 already means "not a handle"
	}
	FreeSlots.push_back(Handle.Index);
	--LiveBoxCount;
	return true;
}

void FPhysicsModule::Clear()
{
	const std::unique_lock Lock(Mutex);
	Boxes.clear();
	FreeSlots.clear();
	Grid.clear();
	LiveBoxCount = 0;
}

std::size_t FPhysicsModule::GetBoxCount() const noexcept
{
	const std::shared_lock Lock(Mutex);
	return LiveBoxCount;
}

// ── grid bookkeeping ─────────────────────────────────────────────────────────────────────────────

void FPhysicsModule::InsertIntoGrid(std::uint32_t SlotIndex, const FPhysicsBoxDesc& Desc)
{
	const std::int32_t MinCellX = CellOf(Desc.Min.X);
	const std::int32_t MaxCellX = CellOf(Desc.Max.X);
	const std::int32_t MinCellZ = CellOf(Desc.Min.Z);
	const std::int32_t MaxCellZ = CellOf(Desc.Max.Z);

	for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
	{
		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			Grid[MakeCellKey(CellX, CellZ)].push_back(SlotIndex);
		}
	}
}

void FPhysicsModule::RemoveFromGrid(std::uint32_t SlotIndex, const FPhysicsBoxDesc& Desc)
{
	const std::int32_t MinCellX = CellOf(Desc.Min.X);
	const std::int32_t MaxCellX = CellOf(Desc.Max.X);
	const std::int32_t MinCellZ = CellOf(Desc.Min.Z);
	const std::int32_t MaxCellZ = CellOf(Desc.Max.Z);

	for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
	{
		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			const auto It = Grid.find(MakeCellKey(CellX, CellZ));
			if (It == Grid.end())
			{
				continue;
			}
			std::vector<std::uint32_t>& Entries = It->second;
			Entries.erase(std::remove(Entries.begin(), Entries.end(), SlotIndex), Entries.end());
			if (Entries.empty())
			{
				Grid.erase(It);
			}
		}
	}
}

// ── candidate walks ──────────────────────────────────────────────────────────────────────────────

template <typename TVisitor>
void FPhysicsModule::ForEachBoxInRange(float MinX, float MinZ, float MaxX, float MaxZ,
	TVisitor&& Visit) const
{
	const std::int32_t MinCellX = CellOf(MinX);
	const std::int32_t MaxCellX = CellOf(MaxX);
	const std::int32_t MinCellZ = CellOf(MinZ);
	const std::int32_t MaxCellZ = CellOf(MaxZ);

	for (std::int32_t CellX = MinCellX; CellX <= MaxCellX; ++CellX)
	{
		for (std::int32_t CellZ = MinCellZ; CellZ <= MaxCellZ; ++CellZ)
		{
			const auto It = Grid.find(MakeCellKey(CellX, CellZ));
			if (It == Grid.end())
			{
				continue;
			}
			for (const std::uint32_t SlotIndex : It->second)
			{
				Visit(SlotIndex);
			}
		}
	}
}

template <typename TVisitor>
void FPhysicsModule::ForEachBoxAlongRay(const FVec3& Origin, const FVec3& Direction,
	float MaxDistance, TVisitor&& Visit) const
{
	std::int32_t CellX = CellOf(Origin.X);
	std::int32_t CellZ = CellOf(Origin.Z);

	const int StepX = (Direction.X > 0.0f) ? 1 : ((Direction.X < 0.0f) ? -1 : 0);
	const int StepZ = (Direction.Z > 0.0f) ? 1 : ((Direction.Z < 0.0f) ? -1 : 0);

	constexpr float KInfinity = std::numeric_limits<float>::infinity();

	const float DeltaX = (StepX != 0) ? (KCellSize / std::fabs(Direction.X)) : KInfinity;
	const float DeltaZ = (StepZ != 0) ? (KCellSize / std::fabs(Direction.Z)) : KInfinity;

	// Distance along the ray to the FIRST cell boundary of each axis.
	float NextX = KInfinity;
	float NextZ = KInfinity;
	if (StepX != 0)
	{
		const float BoundaryX = static_cast<float>(CellX + ((StepX > 0) ? 1 : 0)) * KCellSize;
		NextX = (BoundaryX - Origin.X) / Direction.X;
	}
	if (StepZ != 0)
	{
		const float BoundaryZ = static_cast<float>(CellZ + ((StepZ > 0) ? 1 : 0)) * KCellSize;
		NextZ = (BoundaryZ - Origin.Z) / Direction.Z;
	}

	float Travelled = 0.0f;
	int   Visited   = 0;
	while (Travelled <= MaxDistance && Visited < KMaxRayCells)
	{
		++Visited;
		const auto It = Grid.find(MakeCellKey(CellX, CellZ));
		if (It != Grid.end())
		{
			for (const std::uint32_t SlotIndex : It->second)
			{
				Visit(SlotIndex);
			}
		}

		// A ray with no XZ component (a straight-down probe) only ever touches the cell it stands in.
		if (!std::isfinite(NextX) && !std::isfinite(NextZ))
		{
			break;
		}
		if (NextX <= NextZ)
		{
			Travelled = NextX;
			NextX += DeltaX;
			CellX += StepX;
		}
		else
		{
			Travelled = NextZ;
			NextZ += DeltaZ;
			CellZ += StepZ;
		}
	}
}

// ── queries ──────────────────────────────────────────────────────────────────────────────────────

bool FPhysicsModule::Raycast(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
	FRaycastHit& OutHit, std::uint32_t LayerMask) const
{
	OutHit = FRaycastHit{};

	if (!IsFinite3(Origin) || !IsFinite3(Direction) || !(MaxDistance > 0.0f))
	{
		return false;
	}

	const float Length = Direction.Length();
	if (!(Length > KMinDirectionComponent))
	{
		return false; // a zero-length direction has no ray to walk
	}

	const std::shared_lock Lock(Mutex);
	return RaycastUnlocked(Origin, Direction / Length, MaxDistance, OutHit, LayerMask);
}

bool FPhysicsModule::RaycastUnlocked(const FVec3& Origin, const FVec3& UnitDirection,
	float MaxDistance, FRaycastHit& OutHit, std::uint32_t LayerMask) const
{
	float             BestDistance = MaxDistance;
	FRaycastHit       Best;
	bool              bHitFound    = false;

	ForEachBoxAlongRay(Origin, UnitDirection, MaxDistance, [&](std::uint32_t SlotIndex)
	{
		const FPhysicsBoxSlot& Candidate = SlotAt(SlotIndex);
		if (!Candidate.bUsed || (Candidate.Desc.LayerMask & LayerMask) == 0u)
		{
			return;
		}

		float Distance = 0.0f;
		FVec3 Normal{};
		if (!RayHitsBox(Origin, UnitDirection, MaxDistance, Candidate.Desc, Distance, Normal))
		{
			return;
		}
		// Strict improvement only: a distance tie keeps the box found first, so the answer is stable.
		if (bHitFound && !(Distance < BestDistance))
		{
			return;
		}

		bHitFound           = true;
		BestDistance        = Distance;
		Best.bHit           = true;
		Best.Distance       = Distance;
		Best.Point          = Origin + UnitDirection * Distance;
		Best.Normal         = Normal;
		Best.SurfaceType    = Candidate.Desc.SurfaceType;
		Best.Box.Index      = SlotIndex;
		Best.Box.Generation = Candidate.Generation;
		Best.UserTag        = Candidate.Desc.UserTag;
	});

	if (!bHitFound)
	{
		return false;
	}
	OutHit = Best;
	return true;
}

bool FPhysicsModule::LineOfSight(const FVec3& From, const FVec3& To, std::uint32_t LayerMask) const
{
	if (!IsFinite3(From) || !IsFinite3(To))
	{
		return false; // an unanswerable question is a blocked line of sight, never an open one
	}

	const FVec3 Delta    = To - From;
	const float Distance = Delta.Length();
	if (!(Distance > KSkin))
	{
		return true; // the two points coincide: nothing can stand between them
	}

	FRaycastHit Hit;
	// A blocker strictly BETWEEN the two points: a surface the segment merely ends on does not count.
	return !Raycast(From, Delta / Distance, Distance - KSkin, Hit, LayerMask);
}

// ── capsule collision helpers ────────────────────────────────────────────────────────────────────

bool FPhysicsModule::OverlapsCylinder(const FVec3& Feet, float Radius, float Height,
	std::uint32_t LayerMask) const
{
	const float Top = Feet.Y + Height;
	const float RadiusSq = Radius * Radius;

	bool bOverlap = false;
	ForEachBoxInRange(Feet.X - Radius, Feet.Z - Radius, Feet.X + Radius, Feet.Z + Radius,
		[&](std::uint32_t SlotIndex)
		{
			if (bOverlap)
			{
				return;
			}
			const FPhysicsBoxSlot& Box = SlotAt(SlotIndex);
			if (!Box.bUsed || (Box.Desc.LayerMask & LayerMask) == 0u)
			{
				return;
			}
			if (!(Top > Box.Desc.Min.Y) || !(Feet.Y < Box.Desc.Max.Y))
			{
				return;
			}
			if (SquaredDistanceToBoxXZ(Feet.X, Feet.Z, Box.Desc) >= RadiusSq)
			{
				return;
			}
			bOverlap = true;
		});
	return bOverlap;
}

bool FPhysicsModule::FindGround(const FVec3& Feet, float Radius, float MaxDrop,
	std::uint32_t LayerMask, float& OutGroundY, ESurfaceType& OutSurface) const
{
	const float Highest    = Feet.Y + KSkin;
	const float Lowest     = Feet.Y - std::max(MaxDrop, 0.0f);
	const float RadiusSq   = Radius * Radius;

	bool         bFound      = false;
	float        BestTop     = Lowest;
	ESurfaceType BestSurface = ESurfaceType::Concrete;

	ForEachBoxInRange(Feet.X - Radius, Feet.Z - Radius, Feet.X + Radius, Feet.Z + Radius,
		[&](std::uint32_t SlotIndex)
		{
			const FPhysicsBoxSlot& Box = SlotAt(SlotIndex);
			if (!Box.bUsed || (Box.Desc.LayerMask & LayerMask) == 0u)
			{
				return;
			}

			const float Top = Box.Desc.Max.Y;
			if (Top > Highest || Top < Lowest)
			{
				return; // strictly above the feet (a ceiling) or out of reach below them
			}
			if (SquaredDistanceToBoxXZ(Feet.X, Feet.Z, Box.Desc) > RadiusSq)
			{
				return; // the footprint does not stand on this box
			}
			if (!bFound || Top > BestTop)
			{
				bFound      = true;
				BestTop     = Top;
				BestSurface = Box.Desc.SurfaceType;
			}
		});

	if (!bFound)
	{
		return false;
	}
	OutGroundY = BestTop;
	OutSurface = BestSurface;
	return true;
}

bool FPhysicsModule::ComputePushOut(const FPhysicsBoxDesc& Box, const FVec3& Feet, float Radius,
	float Height, FVec3& OutPush)
{
	const float Top = Feet.Y + Height;
	if (!(Top > Box.Min.Y) || !(Feet.Y < Box.Max.Y))
	{
		return false; // no vertical overlap: this box is a floor or a ceiling, not a penetration
	}
	if (SquaredDistanceToBoxXZ(Feet.X, Feet.Z, Box) >= Radius * Radius)
	{
		return false;
	}

	// The six minimum-translation candidates; the cheapest one is the direction that costs the least.
	float BestAmount = std::numeric_limits<float>::max();
	FVec3 BestPush{};
	bool  bFound = false;

	const auto Consider = [&](float Amount, const FVec3& Push)
	{
		if (!(Amount > 0.0f) || Amount >= BestAmount)
		{
			return;
		}
		BestAmount = Amount;
		BestPush   = Push;
		bFound     = true;
	};

	const float PushPlusX  = Box.Max.X + Radius - Feet.X;
	const float PushMinusX = Feet.X - (Box.Min.X - Radius);
	const float PushPlusZ  = Box.Max.Z + Radius - Feet.Z;
	const float PushMinusZ = Feet.Z - (Box.Min.Z - Radius);
	const float PushUp     = Box.Max.Y - Feet.Y;
	const float PushDown   = Top - Box.Min.Y;

	Consider(PushPlusX, FVec3{ PushPlusX, 0.0f, 0.0f });
	Consider(PushMinusX, FVec3{ -PushMinusX, 0.0f, 0.0f });
	Consider(PushPlusZ, FVec3{ 0.0f, 0.0f, PushPlusZ });
	Consider(PushMinusZ, FVec3{ 0.0f, 0.0f, -PushMinusZ });
	Consider(PushUp, FVec3{ 0.0f, PushUp, 0.0f });
	Consider(PushDown, FVec3{ 0.0f, -PushDown, 0.0f });

	if (!bFound)
	{
		return false;
	}

	// A hair of extra separation, so the very next overlap test is clean instead of marginal.
	OutPush = BestPush + BestPush.Normalized() * KSkin;
	return true;
}

bool FPhysicsModule::FindBestPushOut(const FVec3& Feet, float Radius, float Height,
	std::uint32_t LayerMask, FVec3& OutPush) const
{
	float BestAmountSq = std::numeric_limits<float>::max();
	FVec3 BestPush{};
	bool  bFound = false;

	ForEachBoxInRange(Feet.X - Radius, Feet.Z - Radius, Feet.X + Radius, Feet.Z + Radius,
		[&](std::uint32_t SlotIndex)
		{
			const FPhysicsBoxSlot& Box = SlotAt(SlotIndex);
			if (!Box.bUsed || (Box.Desc.LayerMask & LayerMask) == 0u)
			{
				return;
			}

			FVec3 Push{};
			if (!ComputePushOut(Box.Desc, Feet, Radius, Height, Push))
			{
				return;
			}

			const float AmountSq = Push.LengthSq();
			if (bFound && !(AmountSq < BestAmountSq))
			{
				return;
			}
			bFound       = true;
			BestAmountSq = AmountSq;
			BestPush     = Push;
		});

	OutPush = BestPush;
	return bFound;
}

FCapsuleMoveResult FPhysicsModule::MoveCapsule(const FVec3& Position, const FVec3& Velocity,
	float Radius, float Height, float Dt, float StepHeight, std::uint32_t LayerMask) const
{
	FCapsuleMoveResult Result;
	Result.FinalPosition = Position;
	Result.Velocity      = Velocity;

	if (!IsFinite3(Position) || !IsFinite3(Velocity) || !std::isfinite(Dt) || !(Dt > 0.0f))
	{
		return Result; // an unanswerable step leaves the body exactly where (and how fast) it was
	}

	const float SafeRadius = std::max(Radius, 0.01f);
	const float SafeHeight = std::max(Height, 2.0f * SafeRadius);
	const float SafeStep   = std::max(StepHeight, 0.0f);

	const std::shared_lock Lock(Mutex);

	FVec3 Feet  = Position;
	FVec3 Speed = Velocity;
	Speed.Y += KGravity * Dt;

	// ── 1) horizontal: direct, else step-up, else axis-separated slide ────────────────────────
	const FVec3 Horizontal{ Speed.X * Dt, 0.0f, Speed.Z * Dt };
	if (Horizontal.LengthSq() > 0.0f)
	{
		if (!OverlapsCylinder(Feet + Horizontal, SafeRadius, SafeHeight, LayerMask))
		{
			Feet += Horizontal;
		}
		else
		{
			bool bClimbed = false;
			if (SafeStep > 0.0f)
			{
				FVec3 Raised = Feet;
				Raised.Y += SafeStep;
				if (!OverlapsCylinder(Raised, SafeRadius, SafeHeight, LayerMask))
				{
					const FVec3 Target = Raised + Horizontal;
					if (!OverlapsCylinder(Target, SafeRadius, SafeHeight, LayerMask))
					{
						float        GroundY = 0.0f;
						ESurfaceType Surface = ESurfaceType::Concrete;
						if (FindGround(Target, SafeRadius, SafeStep, LayerMask, GroundY, Surface))
						{
							Feet     = FVec3{ Target.X, GroundY, Target.Z };
							bClimbed = true;
							Result.bOnGround     = true;
							Result.GroundSurface = Surface;
						}
					}
				}
			}

			if (!bClimbed)
			{
				// Decoupled per axis: a diagonal into a wall keeps its tangential component.
				Result.bHitWall = true;

				const FVec3 StepX{ Horizontal.X, 0.0f, 0.0f };
				if (!OverlapsCylinder(Feet + StepX, SafeRadius, SafeHeight, LayerMask))
				{
					Feet += StepX;
				}
				else
				{
					Speed.X = 0.0f;
				}

				const FVec3 StepZ{ 0.0f, 0.0f, Horizontal.Z };
				if (!OverlapsCylinder(Feet + StepZ, SafeRadius, SafeHeight, LayerMask))
				{
					Feet += StepZ;
				}
				else
				{
					Speed.Z = 0.0f;
				}
			}
		}
	}

	// ── 2) vertical: land on the highest support, or stop under a ceiling ────────────────────
	const float DeltaY = Speed.Y * Dt;
	if (DeltaY < 0.0f)
	{
		float        GroundY = 0.0f;
		ESurfaceType Surface = ESurfaceType::Concrete;
		if (FindGround(Feet, SafeRadius, -DeltaY + KSkin, LayerMask, GroundY, Surface))
		{
			Feet.Y               = GroundY;
			Speed.Y              = 0.0f;
			Result.bOnGround     = true;
			Result.GroundSurface = Surface;
		}
		else
		{
			Feet.Y += DeltaY;
		}
	}
	else if (DeltaY > 0.0f)
	{
		FVec3 Probe = Feet;
		Probe.Y += DeltaY;
		if (OverlapsCylinder(Probe, SafeRadius, SafeHeight, LayerMask))
		{
			Result.bHitCeiling = true;
			Speed.Y            = 0.0f;
		}
		else
		{
			Feet = Probe;
		}
	}

	// ── 3) support probe: a caller that cancels gravity still gets a truthful bOnGround ───────
	if (!Result.bOnGround)
	{
		float        GroundY = 0.0f;
		ESurfaceType Surface = ESurfaceType::Concrete;
		if (FindGround(Feet, SafeRadius, KSkin, LayerMask, GroundY, Surface))
		{
			Feet.Y               = GroundY;
			Result.bOnGround     = true;
			Result.GroundSurface = Surface;
			if (Speed.Y < 0.0f)
			{
				Speed.Y = 0.0f;
			}
		}
	}

	// ── 4) anti-penetration: up to four minimum-translation push-outs (wedges, tight corners) ──
	for (int Iteration = 0; Iteration < KMaxResolveIterations; ++Iteration)
	{
		FVec3 Push{};
		if (!FindBestPushOut(Feet, SafeRadius, SafeHeight, LayerMask, Push))
		{
			break;
		}

		Feet += Push;
		if (Push.Y > 0.0f)
		{
			Result.bOnGround = true;
			if (Speed.Y < 0.0f)
			{
				Speed.Y = 0.0f;
			}
		}
	}

	Result.FinalPosition = Feet;
	Result.Velocity      = Speed;
	return Result;
}

} // namespace

// No runtime dependency: the service is pure value plumbing plus a grid, so it installs FIRST in any
// batch and works in a process that never installed Log (the log macros are null-service safe).
static constexpr const char* KPhysicsDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FPhysicsModule, "Physics", KPhysicsDependencies)