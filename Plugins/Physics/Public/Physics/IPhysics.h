/// @file
/// @brief Pure interface for the LIGHT PHYSICS mechanism (`IPhysicsService`): static axis-aligned
///        collision boxes, raycast, line of sight and capsule slide movement.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO third-party physics.** No Bullet / PhysX / Jolt header, no such DLL in any import table:
///     the whole service is one swept-AABB implementation behind a value ABI.
///   - **ZERO app assumption.** The header never mentions an entity, a scene, a renderer or a game
///     mode, so `Physics.dll` installs in a CLI / server / headless process exactly like it does
///     inside the game -- the game side (a project plugin) is what decides which boxes exist.
///   - **Every handle is an 8-byte generational value** (`Index` + `Generation`), so a handle whose box
///     was removed is REJECTED instead of dereferencing recycled storage -- the same rule every other
///     Maho cross-DLL handle obeys (`FEntity`, `FScriptHandle`, `FRHIBufferHandle`, ...).
///   - **Queries are `const` and thread safe.** The implementation guards its table with a
///     `std::shared_mutex`, so any number of threads may `Raycast` / `LineOfSight` / `MoveCapsule`
///     concurrently while a mutation waits for them to finish. No query ever allocates a lock-free
///     structure or hands out a pointer into internal storage.
///
/// @note The capsule is a vertical CYLINDER (flat caps) approximated against axis-aligned boxes: the
///       contract that matters for an FPS move controller is "never penetrate, slide along walls, climb
///       a step, stand on the floor", and a swept cylinder delivers exactly that at a fraction of a
///       rounded-capsule solver's cost.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace Maho
{

/// @brief 8-byte generational handle to one static collision box (0 / 0 is the invalid handle).
///
/// `Index` is 1-based (a slot index is never issued as 0) and `Generation` is bumped every time the
/// slot is released, so a stale handle can never address a box that reused the slot.
struct FPhysicsBoxHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FPhysicsBoxHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FPhysicsBoxHandle&) const noexcept = default;
};

/// @brief The material family of a surface: what a bullet impact, a footstep or a splash sounds like.
///
/// `Type` (not `Kind`) is the naming rule for "which type an identity belongs to". The values are a
/// FROZEN order because a script binding packs the ordinal into a number (`Physics.HitSurface()`).
enum class ESurfaceType : std::uint8_t
{
	Concrete = 0,
	Metal    = 1,
	Wood     = 2,
	Water    = 3,
	Glass    = 4,
	Dirt     = 5,
	Rubber   = 6,
};

/// @brief One static collision box, authored in world space.
///
/// `Min` / `Max` are the two opposite corners; a caller may pass them inverted (the service normalizes
/// per axis). `LayerMask` is a bitmask ANDed against the query mask, so a caller can ask "does the
/// bullet line of sight care about glass?" without a second table.
struct FPhysicsBoxDesc
{
	FVec3         Min{};
	FVec3         Max{};
	ESurfaceType  SurfaceType = ESurfaceType::Concrete;
	std::uint32_t LayerMask   = 0xFFFFFFFFu;
	std::uint32_t UserTag     = 0;
	bool          bBlockNav   = true;
};

/// @brief One raycast result (filled only when `Raycast` reports a hit).
struct FRaycastHit
{
	bool              bHit        = false;
	float             Distance    = 0.0f;
	FVec3             Point{};
	FVec3             Normal{};
	ESurfaceType      SurfaceType = ESurfaceType::Concrete;
	FPhysicsBoxHandle Box{};
	std::uint32_t     UserTag     = 0;
};

/// @brief The outcome of one `MoveCapsule` step (`Position` / `Velocity` are feet-space).
struct FCapsuleMoveResult
{
	FVec3        FinalPosition{};
	FVec3        Velocity{};
	bool         bOnGround     = false;
	bool         bHitWall      = false;
	bool         bHitCeiling   = false;
	ESurfaceType GroundSurface = ESurfaceType::Concrete;
};

/// @brief The light-physics service (implemented by the anonymous `Physics.dll` plugin).
///
/// Frame model: the service owns NO clock and NO gravity switch. `MoveCapsule` applies a single
/// internal gravity acceleration to the velocity it is handed and reports the resulting velocity back,
/// so a caller that wants a different gravity simply cancels it before the call (or re-supplies the
/// vertical velocity it wants) -- there is no hidden per-body state to keep in sync.
class IPhysicsService
{
public:
	virtual ~IPhysicsService() = default;

	// ── Static collision boxes ─────────────────────────────────────────────────────────────────

	/// @brief Adds one static box and indexes it into the XZ acceleration grid.
	/// @return A valid handle, or an invalid one for a non-finite `Min` / `Max`.
	virtual FPhysicsBoxHandle AddStaticBox(const FPhysicsBoxDesc& Desc) = 0;

	/// @brief Removes one box. A stale or foreign handle answers `false` and removes nothing.
	virtual bool RemoveStaticBox(FPhysicsBoxHandle Handle) = 0;

	/// @brief Removes every box (free slots and the acceleration grid are dropped with them).
	virtual void Clear() = 0;

	/// @brief Number of LIVE boxes (not slots, so it never counts a recycled generation).
	[[nodiscard]] virtual std::size_t GetBoxCount() const noexcept = 0;

	// ── Queries (all `const`, all thread safe) ─────────────────────────────────────────────────

	/// @brief Finds the CLOSEST box along a ray.
	/// @param Origin      Ray origin (world space).
	/// @param Direction   Ray direction of ANY length (normalized internally); a zero vector is a miss.
	/// @param MaxDistance How far the ray reaches (must be `> 0`).
	/// @param OutHit      Replaced with the hit; zeroed when the answer is `false`.
	/// @param LayerMask   Only boxes whose `LayerMask` shares a bit with it can be hit.
	/// @return `true` when a box was hit; `OutHit` then carries distance / point / normal / surface / box.
	virtual bool Raycast(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
		FRaycastHit& OutHit, std::uint32_t LayerMask = 0xFFFFFFFFu) const = 0;

	/// @brief Whether the straight segment between two points is FREE of blockers.
	/// @return `true` when nothing blocks; `false` when a box owning a matching layer bit stands
	///         strictly between the two points (a surface the segment merely ends on is not a blocker).
	virtual bool LineOfSight(const FVec3& From, const FVec3& To,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const = 0;

	/// @brief Advances a vertical capsule by `Dt` seconds and resolves every contact it makes.
	///
	/// The implemented behaviour (each one is asserted by the Sandbox suite):
	///   1. **Gravity**: `Velocity.Y` gains one internal gravity step, so a caller may pass a plain
	///      "walk" velocity and still get a falling body.
	///   2. **Horizontal slide, decoupled per axis**: a move blocked as a whole is retried along X and
	///      then along Z, so a diagonal into a wall keeps its tangential component instead of stopping.
	///   3. **Automatic step-up**: a blocked horizontal move is retried from `Position.Y + StepHeight`
	///      and snapped down onto the support it finds there, so a 0.25 m curb is climbed, not hit.
	///   4. **Ground / ceiling**: a downward move lands exactly on the highest support under the
	///      footprint (`bOnGround` + `GroundSurface`); an upward move that would enter a box stops and
	///      reports `bHitCeiling`.
	///   5. **Anti-penetration**: up to four minimum-translation push-outs resolve the remaining wedge
	///      / corner overlaps, so two boxes meeting at a right angle can never trap the capsule inside.
	///
	/// @param Position  Feet position (the capsule occupies `[Y, Y + Height]`).
	/// @param Velocity  Linear velocity in m/s (the vertical part gets the gravity step this call).
	/// @param Radius    Cylinder radius (`> 0`; clamped to 0.01 when smaller).
	/// @param Height    Cylinder height (`> 0`; clamped to at least the diameter).
	/// @param Dt        Time step in seconds; `<= 0` returns the input state unchanged.
	/// @param StepHeight Maximum ledge the capsule climbs automatically (0 disables step-up).
	/// @param LayerMask Only boxes whose `LayerMask` shares a bit with it can collide.
	virtual FCapsuleMoveResult MoveCapsule(const FVec3& Position, const FVec3& Velocity, float Radius,
		float Height, float Dt, float StepHeight = 0.35f,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const = 0;
};

/// @brief Anonymous cross-DLL lookup of the light physics service (`nullptr` when `Physics` is absent).
[[nodiscard]] inline IPhysicsService* GetPhysicsService() noexcept
{
	return GetService<IPhysicsService>();
}

static_assert(sizeof(FPhysicsBoxHandle) == 8,
	"FPhysicsBoxHandle must stay an 8-byte {Index, Generation} value (memcpy-safe across the ABI)");
static_assert(std::is_trivially_copyable_v<FPhysicsBoxHandle>
		&& std::is_trivially_copyable_v<FPhysicsBoxDesc> && std::is_trivially_copyable_v<FRaycastHit>
		&& std::is_trivially_copyable_v<FCapsuleMoveResult>,
	"Every physics value that crosses the DLL boundary must stay trivially copyable");

} // namespace Maho