/// @file
/// @brief Pure interface for the LIGHT PHYSICS mechanism (`IPhysicsService`): static axis-aligned
///        collision boxes, static triangle meshes with an internal BVH, static height fields (terrain),
///        raycast, line of sight, capsule slide movement, the Wave B character movement controller and
///        the Wave 1B Chaos-grade half (8 collision channels + response matrix, overlap queries, trigger
///        volumes, a physics-material registry, GJK/EPA convex contacts with multi-point manifolds, TOI
///        swept CCD and a deterministic rigid-body solver).
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO third-party physics.** No Bullet / PhysX / Jolt header, no such DLL in any import table:
///     the whole service is one hand-written narrow phase (AABB slabs + Möller-Trumbore + the
///     Ericson closest-point routines + a scalar GJK/EPA kernel) behind a value ABI.
///   - **ZERO app assumption.** The header never mentions an entity, a scene, a renderer or a game
///     mode, so `Physics.dll` installs in a CLI / server / headless process exactly like it does
///     inside the game -- the game side (a project plugin) is what decides which boxes exist.
///   - **Every handle is an 8-byte generational value** (`Index` + `Generation`), so a handle whose
///     box / mesh was removed is REJECTED instead of dereferencing recycled storage -- the same rule
///     every other Maho cross-DLL handle obeys (`FEntity`, `FScriptHandle`, `FRHIBufferHandle`, ...).
///   - **Queries are `const` and thread safe.** The implementation guards its tables with a
///     `std::shared_mutex`, so any number of threads may `Raycast` / `LineOfSight` / `MoveCapsule` /
///     `StepCharacterMovement` / `OverlapSphere` / `SweepShape` concurrently while a mutation waits for
///     them to finish. No query ever hands out a pointer into internal storage, and every result is a
///     value the caller owns.
///   - **Append-only ABI.** The existing virtual slots (`AddStaticBox` ... `MoveCapsule`) keep their
///     exact order and signatures; every Wave B capability is a NEW slot appended at the end of the
///     class, so a caller compiled against the old contract keeps working bit for bit. Wave 1A appends
///     the height-field slots (terrain collision) after the Wave B controller, and Wave 1B appends the
///     Chaos-grade slots after the Wave 1A height-field slots, for exactly the same reason.
///   - **Byte-comparable results.** Every Wave 1B out-parameter is zero-filled (padding included) before
///     it is written, so two identical calls can be compared with `std::memcmp` -- which is what the
///     determinism gate does.
///
/// @note `MoveCapsule` stays the legacy axis-aligned-box mover (a vertical CYLINDER with flat caps).
///       `StepCharacterMovement` is the Wave B controller: an exact rounded capsule against boxes AND
///       triangle meshes, with walkable-slope classification, step-up, wall slide, floor snap, jump and
///       deterministic sub-stepping. Wave 1A feeds the static height fields into BOTH movers (a slope is
///       climbed along its own triangle normal, a cliff is a wall, a hole is walked off and fallen into).
///       Wave 1B keeps every one of those behaviours untouched and adds a SEPARATE dynamic layer on top:
///       the rigid bodies never write into the static tables, and the static world never moves.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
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

/// @brief 8-byte generational handle to one static triangle mesh (0 / 0 is the invalid handle).
///
/// Structurally identical to `FPhysicsBoxHandle`: `Index` is 1-based and `Generation` is bumped on
/// every release, so a mesh handle that outlived its mesh can never address a recycled slot.
struct FPhysicsMeshHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FPhysicsMeshHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FPhysicsMeshHandle&) const noexcept = default;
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

// ════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 1B: collision channels, the 8 x 8 response matrix and the physics-material registry
// ════════════════════════════════════════════════════════════════════════════════════════════════
//
// WHY A CHANNEL *AND* A LAYER MASK
//   `LayerMask` (Wave 0) is a bitmask a QUERY carries: it answers "may this probe see that body?". It
//   cannot express the pair question "may a bullet pass through glass but not through metal", because
//   the answer depends on BOTH sides. A channel pair + a tri-state response matrix is exactly the UE
//   `ECollisionChannel` / `ECollisionResponse` model, and it is what makes an Overlap (trigger) / Block
//   (solid) / Ignore (invisible) policy data instead of `if` statements in callers.

/// @brief The eight collision channels a Maho world routes its objects and queries through.
///
/// The ORDINAL IS FROZEN (a script binding packs it into a number, exactly like `ESurfaceType`), and
/// `KCollisionChannelCount` is the exact width of the matrix below. These are the eight channels a game
/// actually configures -- not UE's full 32 -- because a table a human cannot read is a table that drifts.
enum class ECollisionChannelType : std::uint8_t
{
	WorldStatic  = 0, ///< Immovable level geometry.
	WorldDynamic = 1, ///< Movable world objects (doors, crates); solid by default.
	Pawn         = 2, ///< Characters / AI bodies.
	Visibility   = 3, ///< The line-of-SIGHT probe channel: it reports, it never blocks.
	Projectile   = 4, ///< Bullets, arrows, thrown objects (the CCD channel).
	Trigger      = 5, ///< Trigger volumes: Overlap against everything, by construction.
	Debris       = 6, ///< Short-lived fragments; a bullet passes THROUGH them by default.
	Custom0      = 7, ///< The project's own slot (glass, foliage, water, ...).
};

/// @brief Number of collision channels (`ECollisionChannelType` has exactly this many values).
inline constexpr std::uint32_t KCollisionChannelCount = 8;

/// @brief The three-state answer of one channel pair.
enum class ECollisionResponseType : std::uint8_t
{
	Ignore  = 0, ///< Invisible to the query: no hit, no contact, no event.
	Overlap = 1, ///< Reported by an overlap query / a trigger, but never blocks a sweep or a contact.
	Block   = 2, ///< Fully solid: stops a sweep and generates a contact manifold.
};

/// @brief The 8 x 8 SYMMETRIC tri-state table deciding how two channels answer each other.
///
/// `Response[A * 8 + B] == Response[B * 8 + A]` by construction (`Set` writes both cells), because a
/// non-symmetric collision table has no defensible semantics: "the bullet hits the glass but the glass
/// does not hit the bullet" is a bug, not a feature.
///
/// The default preset (`MakeDefault`, also the default-constructed value) is:
///   - `Visibility` vs anything  -> `Overlap` (a sight probe must never stop a bullet);
///   - `Trigger` vs anything     -> `Overlap` (a trigger volume is not an obstacle);
///   - every other pair          -> `Block`   (the conservative, gameplay-safe answer).
struct FCollisionResponseMatrix
{
	/// @brief Row-major `[A * KCollisionChannelCount + B]`, one `ECollisionResponseType` ordinal each.
	std::uint8_t Response[KCollisionChannelCount * KCollisionChannelCount];

	/// @brief Whether `Channel` is one of the eight (a hostile cast cannot index out of the table).
	[[nodiscard]] static constexpr bool IsValidChannel(ECollisionChannelType Channel) noexcept
	{
		return static_cast<std::uint32_t>(Channel) < KCollisionChannelCount;
	}

	/// @brief The row-major index of one ordered pair (callers must validate the channels first).
	[[nodiscard]] static constexpr std::size_t IndexOf(ECollisionChannelType ChannelA,
		ECollisionChannelType ChannelB) noexcept
	{
		return (static_cast<std::size_t>(ChannelA) * KCollisionChannelCount)
			+ static_cast<std::size_t>(ChannelB);
	}

	/// @brief The default answer of one pair (the preset `MakeDefault` freezes).
	[[nodiscard]] static constexpr ECollisionResponseType DefaultResponseOf(std::uint32_t ChannelA,
		std::uint32_t ChannelB) noexcept
	{
		if (ChannelA == static_cast<std::uint32_t>(ECollisionChannelType::Visibility)
			|| ChannelB == static_cast<std::uint32_t>(ECollisionChannelType::Visibility)
			|| ChannelA == static_cast<std::uint32_t>(ECollisionChannelType::Trigger)
			|| ChannelB == static_cast<std::uint32_t>(ECollisionChannelType::Trigger))
		{
			return ECollisionResponseType::Overlap;
		}
		return ECollisionResponseType::Block;
	}

	/// @brief Builds the default preset (see the struct comment for the three rules).
	[[nodiscard]] static constexpr FCollisionResponseMatrix MakeDefault() noexcept
	{
		FCollisionResponseMatrix Result;
		for (std::uint32_t Row = 0; Row < KCollisionChannelCount; ++Row)
		{
			for (std::uint32_t Column = 0; Column < KCollisionChannelCount; ++Column)
			{
				Result.Response[(Row * KCollisionChannelCount) + Column] =
					static_cast<std::uint8_t>(DefaultResponseOf(Row, Column));
			}
		}
		return Result;
	}

	/// @brief Default-constructs the DEFAULT PRESET (never an all-`Ignore` table).
	constexpr FCollisionResponseMatrix() noexcept
		: Response{}
	{
		for (std::uint32_t Row = 0; Row < KCollisionChannelCount; ++Row)
		{
			for (std::uint32_t Column = 0; Column < KCollisionChannelCount; ++Column)
			{
				Response[(Row * KCollisionChannelCount) + Column] =
					static_cast<std::uint8_t>(DefaultResponseOf(Row, Column));
			}
		}
	}

	/// @brief The answer of one pair; an out-of-range channel answers `Block` (fail closed, never `Ignore`).
	[[nodiscard]] constexpr ECollisionResponseType Get(ECollisionChannelType ChannelA,
		ECollisionChannelType ChannelB) const noexcept
	{
		if (!IsValidChannel(ChannelA) || !IsValidChannel(ChannelB))
		{
			return ECollisionResponseType::Block;
		}
		return static_cast<ECollisionResponseType>(Response[IndexOf(ChannelA, ChannelB)]);
	}

	/// @brief Symmetrically overwrites one pair (an out-of-range channel writes nothing).
	constexpr void Set(ECollisionChannelType ChannelA, ECollisionChannelType ChannelB,
		ECollisionResponseType ResponseType) noexcept
	{
		if (!IsValidChannel(ChannelA) || !IsValidChannel(ChannelB))
		{
			return;
		}
		const std::uint8_t Ordinal = static_cast<std::uint8_t>(ResponseType);
		Response[IndexOf(ChannelA, ChannelB)] = Ordinal;
		Response[IndexOf(ChannelB, ChannelA)] = Ordinal;
	}

	/// @brief Overwrites the whole table with one uniform answer.
	constexpr void SetAll(ECollisionResponseType ResponseType) noexcept
	{
		const std::uint8_t Ordinal = static_cast<std::uint8_t>(ResponseType);
		for (std::uint32_t Index = 0; Index < (KCollisionChannelCount * KCollisionChannelCount);
			 ++Index)
		{
			Response[Index] = Ordinal;
		}
	}

	/// @brief Restores the default preset in place.
	constexpr void ResetToDefault() noexcept
	{
		*this = MakeDefault();
	}
};

/// @brief How two materials fold their friction / restitution scalar into ONE contact value.
enum class EPhysicsCombineType : std::uint8_t
{
	Average  = 0, ///< `(a + b) * 0.5` -- the Chaos / UE default.
	Min      = 1, ///< The slipperier (smaller) of the two: ice wins.
	Max      = 2, ///< The grippier (larger) of the two: rubber wins.
	Multiply = 3, ///< `a * b`: two slick surfaces get even slicker.
};

/// @brief One physics material: exactly what the contact solver consumes from a surface.
///
/// A material is a REGISTRY ENTRY, not a field on a shape, so two hundred crates share one entry and a
/// designer retunes all of them with one call. Every value is validated on registration (a NaN / a
/// negative friction is rejected), so the solver never has to sanitize what it reads.
struct FPhysicsMaterialDesc
{
	float              StaticFriction  = 0.6f;   ///< Coefficient used while the contact is not sliding.
	float              DynamicFriction = 0.4f;   ///< Coefficient used once the contact slides.
	float              Restitution     = 0.0f;   ///< Bounciness in `[0, 1]` (`0` == perfectly inelastic).
	float              Density         = 1000.0f; ///< kg/m^3, used to derive a mass from a shape volume.
	EPhysicsCombineType FrictionCombineType = EPhysicsCombineType::Average;
	EPhysicsCombineType RestitutionCombineType = EPhysicsCombineType::Average;
};

/// @brief 8-byte generational handle to one registered physics material.
///
/// An INVALID handle is not an error: it means "the built-in default material" (average friction 0.6 /
/// dynamic 0.4 / restitution 0 / density 1000), which is what every pre-1B descriptor now resolves to.
struct FPhysicsMaterialHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FPhysicsMaterialHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FPhysicsMaterialHandle&) const noexcept = default;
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

	// ── Wave 1B: APPENDED fields (safe defaults, so a pre-1B caller is byte-compatible) ──────────
	// A legacy caller that never looks at these gets exactly the pre-1B behaviour: `WorldStatic`
	// answers every legacy ray / capsule query the way the implicit channel always did, and an
	// invalid material handle resolves to the built-in default material.
	ECollisionChannelType ChannelType = ECollisionChannelType::WorldStatic;
	FPhysicsMaterialHandle Material{};
};

/// @brief 8-byte generational handle to one static height field (0 / 0 is the invalid handle).
///
/// Structurally identical to `FPhysicsBoxHandle` / `FPhysicsMeshHandle` and obeying the same rule:
/// `Index` is 1-based and `Generation` is bumped on every release, so a handle that outlived its height
/// field can never address a recycled slot.
struct FPhysicsHeightfieldHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FPhysicsHeightfieldHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FPhysicsHeightfieldHandle&) const noexcept = default;
};

/// @brief One static height field: a regular XZ sample lattice whose quads each split into two triangles.
///
/// This is the UE `ULandscapeHeightfieldCollisionComponent` model expressed as a value: the service does
/// NOT expand the lattice into a triangle soup. It keeps the samples, builds a per-tile min/max pyramid and
/// intersects the two triangles of a quad on demand, so a 2049 x 2049 landscape costs 16 MB of floats
/// instead of 8 M triangles.
///
/// **Sample layout** (`ResolutionX * ResolutionZ` values, row-major `Z * ResolutionX + X`):
///   - sample `(X, Z)` sits at `World = { Origin.X + X * CellSizeX,
///                                        Origin.Y + Heights[Z * ResolutionX + X] * HeightScale,
///                                        Origin.Z + Z * CellSizeZ }`;
///   - cell `(X, Z)` is the quad spanning samples `(X, Z)` .. `(X + 1, Z + 1)`, split along the
///     `(X, Z) -> (X + 1, Z + 1)` diagonal into `{P00, P10, P11}` and `{P00, P11, P01}`.
///
/// The service deep-copies `Heights` (scaled by `HeightScale`) the moment `AddStaticHeightfield` returns, so
/// the caller may free / edit its array immediately -- `UpdateStaticHeightfieldRegion` is the ONLY way to
/// change a live field.
struct FPhysicsHeightfieldDesc
{
	/// @brief `ResolutionX * ResolutionZ` heights, row-major (`Z * ResolutionX + X`).
	std::span<const float> Heights;

	/// @brief Samples along X (`>= 2`; at most 4097 so a hostile size cannot exhaust memory).
	std::uint32_t ResolutionX = 0;

	/// @brief Samples along Z (`>= 2`; at most 4097).
	std::uint32_t ResolutionZ = 0;

	/// @brief World `X` / `Z` of sample `(0, 0)` and the base `Y` every sample height is added onto.
	FVec3 Origin{};

	/// @brief World distance between two neighbouring samples along X (`> 0`, metres).
	float CellSizeX = 1.0f;

	/// @brief World distance between two neighbouring samples along Z (`> 0`, metres).
	float CellSizeZ = 1.0f;

	/// @brief Multiplier applied to every sample on the way in (`1.0` == the array is already in metres).
	float HeightScale = 1.0f;

	/// @brief Only queries whose mask shares a bit with it can hit this field.
	std::uint32_t LayerMask = 0xFFFFFFFFu;

	/// @brief The material family reported by a hit / a character contact.
	ESurfaceType SurfaceType = ESurfaceType::Concrete;

	/// @brief Opaque caller tag echoed back on a hit / a character contact.
	std::uint32_t UserTag = 0;

	// ── Wave 1B: APPENDED fields (safe defaults) ─────────────────────────────────────────────────
	ECollisionChannelType  ChannelType = ECollisionChannelType::WorldStatic;
	FPhysicsMaterialHandle Material{};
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
	/// @brief The static triangle mesh that was hit (invalid when a box was hit instead).
	FPhysicsMeshHandle Mesh{};
	/// @brief The static height field that was hit (WAVE 1A: an APPENDED field, invalid unless a terrain
	///        surface won the query).
	///
	/// Exactly one of `Box` / `Mesh` / `Heightfield` is valid on a hit. The whole struct is value-
	/// initialised on entry, so a caller that never looks at this field sees exactly the pre-1A answer.
	FPhysicsHeightfieldHandle Heightfield{};
};

/// @brief One static triangle mesh, authored directly in WORLD space (metres, right-handed, +Y up).
///
/// The spans are only read during `AddStaticTriangleMesh`: the service deep-copies every vertex and
/// index into its own storage and builds an internal Triangle BVH2, so the caller may free its arrays
/// the moment the call returns.
///
/// `Indices` must be a multiple of three and every index must be `< WorldPositions.size()`; a
/// degenerate request is rejected with an INVALID handle instead of throwing. Winding is
/// counter-clockwise-front (the engine's convention); the raycast is double sided, so a back face is
/// still a hit -- only the reported normal is flipped to face the ray.
struct FPhysicsTriangleMeshDesc
{
	std::span<const FVec3>         WorldPositions;
	std::span<const std::uint32_t> Indices;
	ESurfaceType                   SurfaceType = ESurfaceType::Concrete;
	std::uint32_t                  LayerMask   = 0xFFFFFFFFu;
	std::uint32_t                  UserTag     = 0;

	// ── Wave 1B: APPENDED fields (safe defaults) ─────────────────────────────────────────────────
	ECollisionChannelType  ChannelType = ECollisionChannelType::WorldStatic;
	FPhysicsMaterialHandle Material{};
};

/// @brief The locomotion classification of a character (`Flying` keeps its own velocity, no gravity).
enum class ECharacterMoveModeType : std::uint8_t
{
	Walking = 0,
	Falling = 1,
	Flying  = 2,
};

/// @brief The tunables of one character capsule (all metres / seconds / m·s⁻², all deterministic).
///
/// The capsule is `A = Feet + (0, R, 0)`, `B = Feet + (0, 2 * CapsuleHalfHeight - R, 0)` with radius R,
/// so the total standing height is `2 * CapsuleHalfHeight` (1.80 m by default) and the feet sit exactly
/// on `FeetPosition`.
struct FCharacterMovementConfig
{
	float CapsuleRadius       = 0.38f;       ///< Capsule radius R (m).
	float CapsuleHalfHeight   = 0.90f;       ///< Half of the total height; feet-to-head = 2 * this.
	float Gravity             = -19.6f;      ///< Vertical acceleration (m/s²); a positive value pushes up.
	float MaxWalkableSlopeCos = 0.70710678f; ///< cos(max walkable slope) = cos(45°) by default.
	float MaxStepHeight       = 0.45f;       ///< Tallest ledge the controller climbs automatically (m).
	float SkinWidth           = 0.01f;       ///< Contact tolerance / separation margin (m).
	float GroundSnapDistance  = 0.25f;       ///< Downward floor-snap reach while walking downhill (m).
	float JumpSpeed           = 7.5f;        ///< Upward velocity applied on a grounded jump (m/s).
	float MaxWalkSpeed        = 6.5f;        ///< The caller's reference walk speed (m/s); informational.
	float SprintMultiplier    = 1.6f;        ///< The caller's sprint scale; informational.
};

/// @brief The complete state of one character (POD; the controller is a pure function of it).
struct FCharacterMovementState
{
	FVec3                  FeetPosition{};
	FVec3                  Velocity{};
	FVec3                  GroundNormal{ 0.0f, 1.0f, 0.0f };
	ECharacterMoveModeType MoveModeType       = ECharacterMoveModeType::Falling;
	ESurfaceType           GroundSurfaceType  = ESurfaceType::Concrete;
	bool                   bOnGround          = false;
	bool                   bHitWall           = false;
	bool                   bHitCeiling        = false;
	std::uint32_t          GroundUserTag      = 0;
};

/// @brief One frame of character intent (POD; XZ wish velocity in m/s, `Dt` in seconds).
struct FCharacterMoveInput
{
	FVec3         WishHorizontalVelocity{};
	bool          bJumpPressed = false;
	float         Dt           = 1.0f / 60.0f;
	std::uint32_t LayerMask    = 0xFFFFFFFFu;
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

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A5: the character-config contract -- REJECT, never rewrite
// ════════════════════════════════════════════════════════════════════════════════════════════════
//
// `FCharacterMovementConfig` is CALLER data. A controller that silently replaces a hostile value with a
// built-in character preset (the old `Sanitize(Value, Fallback, Min, Max)`) does two illegitimate things
// at once: it invents a second source of truth for every default -- one in this header, one hidden in the
// `.cpp` -- and it makes a caller's bug invisible (the character simply walks at 6.5 m/s instead of the
// speed that was asked for). The opposite of silent repair is a REFUSED step plus an error code the
// caller can branch on, which is what the types below define.
//
// The DOMAIN each field is checked against is the one UE itself authorises at the editor boundary, i.e.
// a value UE could not have serialised is not something this controller is willing to reinterpret:
//   * `MaxStepHeight`, `JumpZVelocity`, `MaxWalkSpeed` all carry `ClampMin = "0", UIMin = "0"` in
//     `Engine/Source/Runtime/Engine/Classes/GameFramework/CharacterMovementComponent.h:158-159, 162-163,
//     262-264`, i.e. a negative authoring value cannot exist;
//   * `GravityScale` (this engine's `Gravity`) has NO clamp there (`:153-155`) because gravity itself is
//     signed, so the only rule is "it must be a real number";
//   * a capsule is a radius plus a half height (`UCapsuleComponent::GetScaledCapsuleRadius/Height`), so
//     both must be positive and the half height must cover the radius -- otherwise the capsule's inner
//     segment would be inverted and every contact would be computed against a degenerate shape.
//
// Every check below is therefore `finite` (the numeric guard) plus, where UE has one, `>= 0` / `> 0`.

/// @brief Which tunable a refused character step blamed (exact, for a log line and a test assert).
enum class ECharacterConfigFieldType : std::uint8_t
{
	None               = 0,
	CapsuleRadius      = 1,
	CapsuleHalfHeight  = 2,
	Gravity            = 3,
	MaxWalkableSlopeCos = 4,
	MaxStepHeight      = 5,
	SkinWidth          = 6,
	GroundSnapDistance = 7,
	JumpSpeed          = 8,
	MaxWalkSpeed       = 9,
	SprintMultiplier   = 10,
};

/// @brief Why a validated character step did or did not run.
enum class ECharacterStepResultType : std::uint8_t
{
	Stepped             = 0, ///< the step ran; the out-state is the new state
	RejectedNonFinite   = 1, ///< some field was NaN / infin: the step advanced NOTHING
	RejectedOutOfDomain = 2, ///< some field was outside UE's authoring domain: the step advanced NOTHING
};

/// @brief One refusal (or success) report of a character step.
struct FCharacterStepOutcome
{
	ECharacterStepResultType  ResultType = ECharacterStepResultType::Stepped;
	/// @brief The field the refusal blamed (`None` when `ResultType == Stepped`).
	ECharacterConfigFieldType FieldType = ECharacterConfigFieldType::None;

	[[nodiscard]] bool IsStepped() const noexcept
	{
		return ResultType == ECharacterStepResultType::Stepped;
	}
};

/// @brief Validates EVERY `FCharacterMovementConfig` field, in declaration order, with no rewriting.
///
/// This is the ONE authority on what a character config may contain (a `.cpp` may not restate a default or
/// a bound), and it is `inline` so a caller, the module and a test all evaluate the same expression.
/// @param Config    The caller's tunables.
/// @param OutResult `Stepped` when valid, else the refusal reason.
/// @param OutField  The offending field (`None` when valid).
/// @return `true` when the config is usable AS AUTHORED.
[[nodiscard]] inline bool ValidateCharacterMovementConfig(const FCharacterMovementConfig& Config,
	ECharacterStepResultType& OutResult, ECharacterConfigFieldType& OutField) noexcept
{
	OutResult = ECharacterStepResultType::Stepped;
	OutField  = ECharacterConfigFieldType::None;
	const auto Check = [&OutResult, &OutField](bool bFinite, bool bInDomain,
		ECharacterConfigFieldType Field)
	{
		if (!bFinite)
		{
			OutResult = ECharacterStepResultType::RejectedNonFinite;
			OutField  = Field;
			return false;
		}
		if (!bInDomain)
		{
			OutResult = ECharacterStepResultType::RejectedOutOfDomain;
			OutField  = Field;
			return false;
		}
		return true;
	};

	if (!Check(std::isfinite(Config.CapsuleRadius), Config.CapsuleRadius > 0.0f,
			ECharacterConfigFieldType::CapsuleRadius))
	{
		return false;
	}
	if (!Check(std::isfinite(Config.CapsuleHalfHeight),
			Config.CapsuleHalfHeight > 0.0f && Config.CapsuleHalfHeight >= Config.CapsuleRadius,
			ECharacterConfigFieldType::CapsuleHalfHeight))
	{
		return false;
	}
	if (!Check(std::isfinite(Config.Gravity), true, ECharacterConfigFieldType::Gravity))
	{
		return false;
	}
	if (!Check(std::isfinite(Config.MaxWalkableSlopeCos),
			Config.MaxWalkableSlopeCos >= -1.0f && Config.MaxWalkableSlopeCos <= 1.0f,
			ECharacterConfigFieldType::MaxWalkableSlopeCos))
	{
		return false;
	}
	if (!Check(std::isfinite(Config.MaxStepHeight), Config.MaxStepHeight >= 0.0f,
			ECharacterConfigFieldType::MaxStepHeight))
	{
		return false;
	}
	if (!Check(std::isfinite(Config.SkinWidth), Config.SkinWidth >= 0.0f,
			ECharacterConfigFieldType::SkinWidth))
	{
		return false;
	}
	if (!Check(std::isfinite(Config.GroundSnapDistance), Config.GroundSnapDistance >= 0.0f,
			ECharacterConfigFieldType::GroundSnapDistance))
	{
		return false;
	}
	if (!Check(std::isfinite(Config.JumpSpeed), Config.JumpSpeed >= 0.0f,
			ECharacterConfigFieldType::JumpSpeed))
	{
		return false;
	}
	if (!Check(std::isfinite(Config.MaxWalkSpeed), Config.MaxWalkSpeed >= 0.0f,
			ECharacterConfigFieldType::MaxWalkSpeed))
	{
		return false;
	}
	if (!Check(std::isfinite(Config.SprintMultiplier), Config.SprintMultiplier >= 0.0f,
			ECharacterConfigFieldType::SprintMultiplier))
	{
		return false;
	}
	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// WAVE 1B: the convex shape family, GJK / EPA contact data, overlap / trigger / sweep results and the
// deterministic rigid-body contract. Every type below is a pure VALUE: trivially copyable, no pointer,
// no `std::function`, no inheritance -- so it crosses the DLL boundary by memcpy and a test can compare
// two runs with `std::memcmp`.
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The four convex primitives the narrow phase supports (each has an exact support function).
enum class EPhysicsShapeType : std::uint8_t
{
	Box        = 0, ///< Axis-aligned in LOCAL space: half extents, 8 corners.
	Sphere     = 1, ///< Radius only.
	Capsule    = 2, ///< A segment along local `Y` plus a radius (see `HalfHeight` below).
	ConvexHull = 3, ///< An arbitrary convex vertex cloud (support function only, no face list needed).
};

/// @brief The hard cap on a `ConvexHull` vertex cloud (`128 * 12 B == 1.5 KB` per shape, documented).
inline constexpr std::uint32_t KMaxConvexHullVertices = 128;

/// @brief Hard cap on the contact points one `FContactManifold` may carry (the Chaos / UE limit).
inline constexpr std::uint32_t KMaxManifoldPoints = 4;

/// @brief One convex shape, in LOCAL space, as the narrow phase consumes it.
///
/// All four families are expressed through ONE support function (`SupportLocal(Direction)`), which is
/// the entire reason GJK / EPA never branch on the shape type after this struct is built:
///   - `Box`        -> the corner whose sign vector matches `Direction`;
///   - `Sphere`     -> `normalize(Direction) * Radius`;
///   - `Capsule`    -> the segment endpoint further along `Direction`, `+ normalize(Direction) * Radius`;
///   - `ConvexHull` -> the vertex with the largest dot product (deterministic: the FIRST maximum wins).
///
/// @note `HalfHeight` is the half-length of the capsule's INNER SEGMENT (the caps are NOT included): the
///       total standing height of a capsule is `2 * HalfHeight + 2 * Radius`. This is the Chaos
///       (`FCapsule` = segment + margin) convention, and it is the one the GJK kernel assumes.
///
/// @note **Margin / thickness** is carried by each family's own analytic support rather than by a
///       separate inflation pass: a sphere's `Radius` IS its margin, a capsule's `Radius` is its
///       segment margin, and a box's half extents are exact. The kernel therefore never has to shrink a
///       core shape and re-inflate afterwards (the Chaos "core + margin" split exists to keep the
///       Minkowski difference convex for SIMD; the scalar kernel here gets that for free), and the depth
///       EPA reports is the FINAL penetration, margins included.
struct FPhysicsShapeDesc
{
	EPhysicsShapeType     ShapeType = EPhysicsShapeType::Box;
	FVec3                 HalfExtents{ 0.5f, 0.5f, 0.5f }; ///< Box only (local half sizes, metres).
	float                 Radius      = 0.5f;              ///< Sphere / Capsule radius (metres).
	float                 HalfHeight  = 0.5f;              ///< Capsule inner segment half-length (metres).
	std::span<const FVec3> ConvexVertices;                 ///< ConvexHull only (`<= 128` points).
};

/// @brief The diagnostic classification of one EPA expansion (the plan's `EEpaResultType`).
///
/// This mirrors Chaos' `EEPAResult` and is a RESULT, not an error: every value is a legal answer, and
/// the caller decides what precision it needs. `Ok` and `MaxIterations` are both usable contacts.
enum class EEpaResultType : std::uint8_t
{
	Ok             = 0, ///< Converged inside the relative tolerance.
	MaxIterations  = 1, ///< Still expanding when the iteration cap was hit: usable, precision unknown.
	Degenerate     = 2, ///< The polytope collapsed to zero area: the GJK witness was kept instead.
	NoValidContact = 3, ///< Not touching at all (the GJK answer was separated): zero contact points.
};

/// @brief One contact point of a manifold: where it is, how deep, and the two witnesses it came from.
struct FPhysicsContactPoint
{
	FVec3         Position{};                            ///< Midpoint of the two witnesses (world space).
	FVec3         Normal{ 0.0f, 1.0f, 0.0f };            ///< Unit contact normal, A -> B.
	float         Depth         = 0.0f;                  ///< Penetration along `Normal` (metres, `>= 0`).
	FVec3         PointA{};                              ///< The same contact on shape A (world space).
	FVec3         PointB{};                              ///< The same contact on shape B (world space).
	std::uint32_t FeatureId     = 0;                     ///< Deterministic feature tag (sort key / cache key).
};

/// @brief Up to four contact points sharing ONE normal -- the anti-jitter unit of the solver.
///
/// A single-point manifold makes a resting box rock: each frame the deepest corner changes, the normal
/// flips by a fraction of a degree, and the box jitters forever. Clipping a face-face pair into `<= 4`
/// points gives the solver the whole support polygon, which is why a 3-box stack can come to rest and
/// then SLEEP. `ContactCount == 0` means "not touching": `Separation` then carries the distance, and
/// `EpaResultType` explains how far the narrow phase got.
struct FContactManifold
{
	FVec3                 Normal{ 0.0f, 1.0f, 0.0f };    ///< Shared unit normal, A -> B.
	float                 Separation     = 0.0f;         ///< `> 0` when apart (then `ContactCount == 0`).
	std::uint32_t         ContactCount   = 0;            ///< Number of valid `Points` entries (`<= 4`).
	EEpaResultType        EpaResultType  = EEpaResultType::NoValidContact;
	std::uint32_t         GjkIterations  = 0;            ///< How many GJK iterations the answer cost.
	std::uint32_t         EpaIterations  = 0;            ///< How many EPA expansions the answer cost.
	FPhysicsContactPoint  Points[KMaxManifoldPoints];
};

/// @brief Which entity family an overlap hit / a trigger event belongs to.
enum class EPhysicsOverlapEntityType : std::uint8_t
{
	StaticBox          = 0,
	StaticTriangleMesh = 1,
	StaticHeightfield  = 2,
	TriggerVolume      = 3,
	RigidBody          = 4,
};

/// @brief 8-byte generational handle to one trigger volume (`0 / 0` is the invalid handle).
struct FPhysicsTriggerHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FPhysicsTriggerHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FPhysicsTriggerHandle&) const noexcept = default;
};

/// @brief 8-byte generational handle to one dynamic rigid body (`0 / 0` is the invalid handle).
struct FPhysicsRigidBodyHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FPhysicsRigidBodyHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FPhysicsRigidBodyHandle&) const noexcept = default;
};

/// @brief One entity an overlap query touched (a plain value: type tag + ONLY the matching handle).
struct FPhysicsOverlapHit
{
	EPhysicsOverlapEntityType EntityType = EPhysicsOverlapEntityType::StaticBox;
	FPhysicsBoxHandle         Box{};
	FPhysicsMeshHandle Mesh{};
	FPhysicsHeightfieldHandle Heightfield{};
	FPhysicsTriggerHandle     Trigger{};
	FPhysicsRigidBodyHandle   Body{};
	ECollisionChannelType     ChannelType = ECollisionChannelType::WorldStatic;
	ESurfaceType              SurfaceType = ESurfaceType::Concrete;
	std::uint32_t             UserTag     = 0;
	float                     Depth       = 0.0f;                        ///< Penetration estimate (metres).
	FVec3                     Point{};                                    ///< A point inside the overlap.
	FVec3                     Normal{ 0.0f, 1.0f, 0.0f };                 ///< Push-out direction.
};

/// @brief One trigger volume: a convex shape plus the policy of who may fire it.
struct FTriggerVolumeDesc
{
	FPhysicsShapeDesc     Shape;                                          ///< Local-space convex shape.
	FVec3                 Position{};                                     ///< World position of its centre.
	FQuat                 Rotation{};                                     ///< World rotation (identity default).
	ECollisionChannelType ChannelType = ECollisionChannelType::Trigger;
	std::uint32_t         LayerMask   = 0xFFFFFFFFu;
	std::uint32_t         UserTag     = 0;
	bool                  bTestRigidBodies = true;                        ///< Watch dynamic bodies.
	bool                  bTestStaticBoxes  = false;                      ///< Watch static boxes too.
};

/// @brief Which edge of a trigger overlap an event describes.
enum class EPhysicsTriggerEventType : std::uint8_t
{
	Enter = 0, ///< The entity was NOT overlapping the last time the events were queried.
	Stay  = 1, ///< It was already overlapping (emitted once per query, in a stable order).
	Exit  = 2, ///< It was overlapping and is not any more (the trigger may be gone by then).
};

/// @brief One deterministic trigger transition.
struct FPhysicsTriggerEvent
{
	FPhysicsTriggerHandle    Trigger{};
	std::uint32_t            TriggerUserTag = 0;
	EPhysicsTriggerEventType EventType      = EPhysicsTriggerEventType::Enter;
	EPhysicsOverlapEntityType EntityType    = EPhysicsOverlapEntityType::RigidBody;
	FPhysicsRigidBodyHandle  Body{};
	FPhysicsBoxHandle        Box{};
	ECollisionChannelType    ChannelType    = ECollisionChannelType::WorldDynamic;
	std::uint32_t            UserTag        = 0;
};

/// @brief One swept-shape (TOI / CCD) hit.
///
/// `HitToi` is the fraction of the sweep in `[0, 1]` at which the shape FIRST touches: `0` means it
/// started in contact, `1` means the sweep ended flush against the surface. Exactly one of
/// `Box` / `Mesh` / `Heightfield` / `Body` is valid on a hit.
struct FPhysicsSweepHit
{
	bool                      bHit        = false;
	float                     HitToi      = 1.0f;
	float                     Distance    = 0.0f;
	FVec3                     Point{};
	FVec3                     Normal{ 0.0f, 1.0f, 0.0f };
	ESurfaceType              SurfaceType = ESurfaceType::Concrete;
	std::uint32_t             UserTag     = 0;
	ECollisionChannelType     ChannelType = ECollisionChannelType::WorldStatic;
	EPhysicsOverlapEntityType EntityType  = EPhysicsOverlapEntityType::StaticBox;
	FPhysicsBoxHandle         Box{};
	FPhysicsMeshHandle        Mesh{};
	FPhysicsHeightfieldHandle Heightfield{};
	FPhysicsRigidBodyHandle   Body{};
	std::uint32_t             AdvanceSteps = 0; ///< Conservative-advancement steps the sweep needed.
};

/// @brief One dynamic rigid body, as the caller authored it.
///
/// `Mass <= 0` means "derive the mass from the material density and the shape volume"; an explicit
/// positive mass wins over the density (a designer's override). The inertia tensor is ALWAYS derived
/// from the shape and that final mass, so a body can never carry a mass inconsistent with its geometry.
struct FRigidBodyDesc
{
	FPhysicsShapeDesc        Shape;                                      ///< Local-space convex shape.
	FVec3                    Position{};
	FQuat                    Rotation{};
	FVec3                    LinearVelocity{};
	FVec3                    AngularVelocity{};                          ///< World space (rad/s).
	float                    Mass = 1.0f;                                ///< kg; `<= 0` -> density * volume.
	FPhysicsMaterialHandle   Material{};
	ECollisionChannelType    ChannelType  = ECollisionChannelType::WorldDynamic;
	std::uint32_t            LayerMask    = 0xFFFFFFFFu;
	std::uint32_t            UserTag      = 0;
	ESurfaceType             SurfaceType  = ESurfaceType::Concrete;
	float                    GravityScale = 1.0f;
	float                    LinearDamping  = 0.02f;                     ///< 1/s, applied per second.
	float                    AngularDamping = 0.05f;                     ///< 1/s, applied per second.
	bool                     bEnableCcd     = false;                     ///< Swept CCD against the world.
	bool                     bAllowSleep    = true;
};

/// @brief The readable state of one rigid body (a value: `memcmp`-comparable across two runs).
struct FRigidBodyState
{
	FVec3         Position{};
	FQuat         Rotation{};
	FVec3         LinearVelocity{};
	FVec3         AngularVelocity{};
	float         Mass              = 0.0f;
	FVec3         InertiaDiagonal{};                                     ///< Local principal inertia (kg·m²).
	float         KineticEnergy    = 0.0f;                               ///< `0.5 m v² + 0.5 wᵀ I w`.
	bool          bSleeping        = false;
	bool          bOnGround        = false;
	float         SleepTimer       = 0.0f;                               ///< Seconds below the thresholds.
	FVec3         GroundNormal{ 0.0f, 1.0f, 0.0f };
	ESurfaceType  GroundSurfaceType = ESurfaceType::Concrete;
	std::uint32_t GroundUserTag     = 0;
	std::uint32_t ContactCount      = 0;                                 ///< Manifold points last step.
	std::uint32_t CcdSweepCount     = 0;                                 ///< CCD clamps applied last step.
};

/// @brief The light-physics service (implemented by the anonymous `Physics.dll` plugin).
///
/// Frame model: the service owns NO clock and NO gravity switch. `MoveCapsule` applies a single
/// internal gravity acceleration to the velocity it is handed and reports the resulting velocity back,
/// so a caller that wants a different gravity simply cancels it before the call (or re-supplies the
/// vertical velocity it wants) -- there is no hidden per-body state to keep in sync.
///
/// `StepCharacterMovement` (Wave B) is the same shape of contract: a value in, a value out, no hidden
/// body table. What it adds is the exact rounded-capsule narrow phase against triangle meshes and the
/// full locomotion state machine (walkable slope, step-up, wall slide, floor snap, jump).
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
	///
	/// @note WAVE 1B extends the meaning of "the world": `Clear` also releases every triangle mesh,
	///       height field, rigid body and trigger volume, and restores the DEFAULT response matrix (a
	///       stale "bullet ignores metal" rule surviving a level clear is exactly the bug that costs a
	///       day). The MATERIAL registry survives on purpose -- a material is content, like
	///       `ESurfaceType`, not world geometry, so a caller registers its materials once.
	virtual void Clear() = 0;

	/// @brief Number of LIVE boxes (not slots, so it never counts a recycled generation).
	[[nodiscard]] virtual std::size_t GetBoxCount() const noexcept = 0;

	// ── Queries (all `const`, all thread safe) ─────────────────────────────────────────────────

	/// @brief Finds the CLOSEST surface along a ray: static boxes AND static triangle meshes.
	/// @param Origin      Ray origin (world space).
	/// @param Direction   Ray direction of ANY length (normalized internally); a zero vector is a miss.
	/// @param MaxDistance How far the ray reaches (must be `> 0`).
	/// @param OutHit      Replaced with the hit; zeroed when the answer is `false`.
	/// @param LayerMask   Only boxes / meshes whose `LayerMask` shares a bit with it can be hit.
	/// @return `true` when a surface was hit; `OutHit` then carries distance / point / normal / surface,
	///         `OutHit.Box` for a box hit or `OutHit.Mesh` for a triangle-mesh hit (exactly one valid).
	virtual bool Raycast(const FVec3& Origin, const FVec3& Direction, float MaxDistance,
		FRaycastHit& OutHit, std::uint32_t LayerMask = 0xFFFFFFFFu) const = 0;

	/// @brief Whether the straight segment between two points is FREE of blockers.
	/// @return `true` when nothing blocks; `false` when a box / triangle mesh owning a matching layer bit
	///         stands strictly between the two points (a surface the segment merely ends on is not a
	///         blocker).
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
	/// @note This is the LEGACY box-only mover; its behaviour is frozen for backward compatibility.
	///       New code that needs triangle meshes, slopes, real step-up or a jump uses
	///       `StepCharacterMovement` below.
	///
	/// @param Position  Feet position (the capsule occupies `[Y, Y + Height]`).
	/// @param Velocity  Linear velocity in m/s (the vertical part gets the gravity step this call).
	/// @param Radius    Cylinder radius (`> 0`). A non-finite / zero radius, a height below the diameter or
	///                  a negative step height makes the call a REFUSED no-op (A5: the geometry is used as
	///                  authored or not at all -- it is no longer silently clamped) and increments
	///                  `GetRejectedCharacterConfigCount`.
	/// @param Height    Cylinder height (`>= 2 * Radius`).
	/// @param Dt        Time step in seconds; `<= 0` returns the input state unchanged.
	/// @param StepHeight Maximum ledge the capsule climbs automatically (`>= 0`; 0 disables step-up).
	/// @param LayerMask Only boxes whose `LayerMask` shares a bit with it can collide.
	virtual FCapsuleMoveResult MoveCapsule(const FVec3& Position, const FVec3& Velocity, float Radius,
		float Height, float Dt, float StepHeight = 0.35f,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const = 0;

	// ── Wave B: static triangle meshes ─────────────────────────────────────────────────────────
	// Every function below is an APPENDED slot: the seven slots above keep their exact order and
	// signatures, so a caller built against the pre-Wave-B contract is byte-compatible with this one.

	/// @brief Registers one static triangle mesh and builds its own compact Triangle BVH2.
	///
	/// The service copies `Desc.WorldPositions` / `Desc.Indices` into its own storage, builds a
	/// deterministic median-split BVH (rebuilt nowhere else, so queries are pure reads) and indexes the
	/// mesh into a coarse world-space XZ grid.
	///
	/// @return A valid handle, or an invalid one when the arrays are degenerate (fewer than one whole
	///         triangle, an index count that is not a multiple of three, an out-of-range index or a
	///         non-finite vertex). Nothing is registered for an invalid request.
	virtual FPhysicsMeshHandle AddStaticTriangleMesh(const FPhysicsTriangleMeshDesc& Desc) = 0;

	/// @brief Removes one mesh (BVH, vertices, grid cells and triangle count released).
	/// @return `false` for a stale / foreign handle, which removes nothing.
	virtual bool RemoveStaticTriangleMesh(FPhysicsMeshHandle Handle) = 0;

	/// @brief Number of LIVE meshes (not slots, so a recycled generation is never counted).
	[[nodiscard]] virtual std::size_t GetTriangleMeshCount() const noexcept = 0;

	/// @brief Total number of live triangles across every live mesh.
	[[nodiscard]] virtual std::size_t GetTotalTriangleCount() const noexcept = 0;

	// ── Wave B: character movement controller ─────────────────────────────────────────────────

	/// @brief Advances one character capsule by `Input.Dt` seconds against boxes AND triangle meshes.
	///
	/// The controller is a PURE function of `(CurrentState, Input, Config)` plus the registered static
	/// world: the same three inputs on the same world produce bit-identical output, which is what the
	/// Sandbox determinism gate (two independent 120-step runs, `memcmp == 0`) asserts.
	///
	/// The implemented behaviour, in order, per sub-step (a sub-step never travels more than
	/// `0.5 * CapsuleRadius`, so a thin wall or floor can never be tunnelled):
	///   1. **Jump**: `bJumpPressed && bOnGround` assigns `Velocity.Y = Config.JumpSpeed` and switches
	///      to `Falling`; a mid-air press is ignored (no double jump).
	///   2. **Gravity**: an airborne body integrates `Config.Gravity`; a grounded one keeps `Y` at 0.
	///   3. **Horizontal move** against the world, with the exact rounded-capsule narrow phase:
	///      a walkable contact (`normal.Y >= MaxWalkableSlopeCos`) is climbed along its own normal, a
	///      steep / vertical one is treated as a WALL and the capsule slides along its horizontal
	///      normal (it is never lifted by a non-walkable surface).
	///   4. **Automatic step-up**: a horizontal move blocked by a non-walkable face is retried from
	///      `+MaxStepHeight`, advanced by at least one capsule radius (a rounded capsule is blocked a
	///      whole radius short of the ledge, so the footprint has to travel onto it), and dropped back
	///      onto the support it finds; the result is only accepted when it actually climbs, never
	///      enters geometry and lands on a walkable surface. A rejected attempt leaves the body exactly
	///      where it was, so a real wall always degrades to the slide below.
	///   5. **Vertical move**: penetration is resolved along the true contact normal; a walkable contact
	///      met while moving down lands the body exactly on the surface (`bOnGround`, `GroundNormal`,
	///      `GroundSurfaceType`, `GroundUserTag`); an upward move into a surface reports `bHitCeiling`.
	///   6. **Floor snap**: a grounded body probes `Config.GroundSnapDistance` downwards and re-seats
	///      itself VERTICALLY on the slope it just walked onto (never horizontally, or the snap would
	///      undo the climb), so walking downhill neither bounces nor floats. The probe also clears
	///      `bOnGround` when the ledge is gone (the body becomes `Falling`).
	///
	/// @param CurrentState The previous state (feet position, velocity, ground classification).
	/// @param Input        This frame's intent; `Dt <= 0` or a non-finite field returns the state as is.
	/// @param Config       The capsule tunables, used EXACTLY AS AUTHORED. A config that
	///                     `ValidateCharacterMovementConfig` refuses makes this call a no-op: the state is
	///                     returned unchanged and the refusal is counted (A5 -- a caller's hostile value is
	///                     never replaced by a built-in character preset, and the module's `.cpp` keeps no
	///                     second copy of any default). Use `StepCharacterMovementValidated` when the caller
	///                     needs the reason.
	/// @return The new state. `bHitWall` / `bHitCeiling` describe THIS call only.
	virtual FCharacterMovementState StepCharacterMovement(const FCharacterMovementState& CurrentState,
		const FCharacterMoveInput& Input, const FCharacterMovementConfig& Config) const = 0;

	// ── Wave 1A: static height fields (terrain collision) ─────────────────────────────────────────
	//
	// Every slot below is APPENDED after `StepCharacterMovement`, so the eight Wave B slots and the seven
	// legacy ones keep their exact order and signatures: a caller compiled against the pre-1A contract is
	// byte-compatible with this class and simply never dispatches into the new slots.
	//
	// WHY A LATTICE AND NOT A TRIANGLE MESH
	//   A landscape is a regular grid. Expanding it into a `FPhysicsTriangleMeshDesc` would burn 8 M
	//   triangles and a BVH on a 2049 x 2049 field, and an edit would have to rebuild the BVH. The
	//   height-field object instead keeps the samples plus a per-tile min/max pyramid: a query walks the
	//   tiles in 2D DDA order, prunes every tile whose height range the ray cannot reach, and only then
	//   intersects the two triangles of a 1 m quad. A local edit recomputes the tiles it touches and is
	//   visible to the very next query -- which is what makes a sculpt brush safe to use at run time.

	/// @brief Registers one static height field (the terrain collision surface).
	///
	/// The service deep-copies and pre-scales every sample, then builds the tile min/max pyramid. Nothing
	/// else is allocated per sample, so a 2049 x 2049 field is ~16 MB and one `Add` call.
	///
	/// @return A valid handle, or an invalid one when the description is degenerate: fewer than 2 samples
	///         per axis, more than 4097 per axis, a `Heights` span shorter than `ResolutionX * ResolutionZ`,
	///         a non-finite sample / origin / cell size, or a non-positive cell size.
	virtual FPhysicsHeightfieldHandle AddStaticHeightfield(const FPhysicsHeightfieldDesc& Desc) = 0;

	/// @brief Removes one height field (samples, tiles and counters released).
	/// @return `false` for a stale / foreign handle, which removes nothing.
	virtual bool RemoveStaticHeightfield(FPhysicsHeightfieldHandle Handle) = 0;

	/// @brief Overwrites one rectangle of a live height field and rebuilds exactly the tiles it touches.
	///
	/// `MinX` / `MinZ` / `Width` / `Height` are in SAMPLE coordinates (`[MinX, MinX + Width)`), i.e. the
	/// same rectangle a terrain edit is authored in, and `SubHeights` is `Width * Height` row-major values
	/// in the field's ORIGINAL (unscaled) sample space -- `HeightScale` is applied here exactly as it was
	/// in `AddStaticHeightfield`, so a caller can hand back raw brush output.
	///
	/// The update is synchronous: the next `Raycast` / `SampleHeightfield` / `StepCharacterMovement` sees
	/// the new surface, and only the tiles the rectangle overlaps are recomputed (no full rebuild).
	///
	/// @return `false` when the handle is stale, the rectangle is empty / out of bounds, or `SubHeights`
	///         does not hold `Width * Height` finite values (then nothing is written).
	virtual bool UpdateStaticHeightfieldRegion(FPhysicsHeightfieldHandle Handle, std::uint32_t MinX,
		std::uint32_t MinZ, std::uint32_t Width, std::uint32_t Height,
		std::span<const float> SubHeights) = 0;

	/// @brief Exact surface height + triangle normal at one world XZ, using the SAME two triangles the
	///        raycast and the capsule narrow phase intersect.
	///
	/// The interpolation is the piecewise-linear one of the split quad (NOT bilinear): a query that agrees
	/// with the collision geometry is what a footstep, a decal or a vegetation instance needs, and the
	/// Sandbox gate asserts this against an independent two-triangle oracle to < 1e-4 m.
	///
	/// Outside the field's XZ rectangle the nearest edge cell is used (the same clamp the terrain's own
	/// `SampleHeight` applies), so a query never reads out of bounds.
	///
	/// @param OutHeight Receives `Origin.Y + interpolated(sample) * HeightScale`.
	/// @param OutNormal Receives the unit triangle normal with `Y >= 0`.
	/// @return `false` for a stale / foreign handle (the outputs are then untouched).
	virtual bool SampleHeightfield(FPhysicsHeightfieldHandle Handle, float WorldX, float WorldZ,
		float& OutHeight, FVec3& OutNormal) const = 0;

	/// @brief Number of LIVE height fields (not slots, so a recycled generation is never counted).
	[[nodiscard]] virtual std::size_t GetHeightfieldCount() const noexcept = 0;

	// ── Wave 1B: collision channels & the 8 x 8 response matrix ───────────────────────────────
	//
	// Every slot below is APPENDED after `GetHeightfieldCount`, so the fifteen legacy / Wave B / Wave 1A
	// slots keep their exact order and signatures: a caller compiled against any earlier contract is
	// byte-compatible with this class and simply never dispatches into the new slots.
	//
	// The matrix is SYMMETRIC by construction. `SetCollisionResponse` writes both cells, so a pair can
	// never disagree with itself; a caller that wants "the bullet sees glass but glass does not see the
	// bullet" is asking for something the model deliberately does not offer.

	/// @brief Overwrites one channel pair (both symmetry directions) with `ResponseType`.
	///
	/// An out-of-range channel is ignored (nothing is written), so a hostile ordinal cannot corrupt the
	/// table.
	virtual void SetCollisionResponse(ECollisionChannelType ChannelA, ECollisionChannelType ChannelB,
		ECollisionResponseType ResponseType) = 0;

	/// @brief The answer of one pair. An out-of-range channel answers `Block` (fail closed, never `Ignore`).
	[[nodiscard]] virtual ECollisionResponseType GetCollisionResponse(ECollisionChannelType ChannelA,
		ECollisionChannelType ChannelB) const noexcept = 0;

	/// @brief Restores the documented default preset (Visibility / Trigger overlap, everything else blocks).
	virtual void ResetCollisionResponseMatrix() = 0;

	/// @brief A COPY of the live matrix (a value, so a caller cannot alias the service's table).
	[[nodiscard]] virtual FCollisionResponseMatrix GetCollisionResponseMatrix() const noexcept = 0;

	// ── Wave 1B: overlap queries ─────────────────────────────────────────────────────────────
	//
	// An overlap query answers "what is inside this volume?" for STATIC boxes, static triangle meshes,
	// static height fields, trigger volumes AND dynamic rigid bodies, filtered by the channel matrix
	// (`Ignore` == not reported, `Overlap` / `Block` == reported) and by the layer mask.
	//
	// The hit list is DETERMINISTIC: hits are ordered by `EntityType`, then by ascending entity index, so
	// two identical queries return byte-identical arrays. A query that hands a buffer too small for the
	// answer fills what fits and still returns the TOTAL count, so a caller can size the buffer exactly
	// by calling once with an empty span.

	/// @brief Everything inside a sphere.
	/// @return The TOTAL number of hits (`>= OutHits.size()` means the answer was truncated).
	virtual std::size_t OverlapSphere(const FVec3& Center, float Radius,
		std::span<FPhysicsOverlapHit> OutHits, ECollisionChannelType Channel,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const = 0;

	/// @brief Everything inside a rotated box (`Rotation` is the box's world orientation).
	virtual std::size_t OverlapBox(const FVec3& Center, const FVec3& HalfExtents, const FQuat& Rotation,
		std::span<FPhysicsOverlapHit> OutHits, ECollisionChannelType Channel,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const = 0;

	/// @brief Everything inside a capsule (`SegmentA` .. `SegmentB` swept by `Radius`).
	virtual std::size_t OverlapCapsule(const FVec3& SegmentA, const FVec3& SegmentB, float Radius,
		std::span<FPhysicsOverlapHit> OutHits, ECollisionChannelType Channel,
		std::uint32_t LayerMask = 0xFFFFFFFFu) const = 0;

	// ── Wave 1B: trigger volumes ─────────────────────────────────────────────────────────────

	/// @brief Registers one trigger volume.
	/// @return A valid handle, or an invalid one when the shape / transform is degenerate.
	virtual FPhysicsTriggerHandle AddTriggerVolume(const FTriggerVolumeDesc& Desc) = 0;

	/// @brief Removes one trigger volume. A stale handle answers `false` and removes nothing.
	virtual bool RemoveTriggerVolume(FPhysicsTriggerHandle Handle) = 0;

	/// @brief Number of LIVE trigger volumes (not slots).
	[[nodiscard]] virtual std::size_t GetTriggerVolumeCount() const noexcept = 0;

	/// @brief Drains this frame's trigger transitions into `OutEvents` (Enter / Stay / Exit).
	///
	/// The service keeps, per trigger, the exact set of entities that were inside it at the last query:
	/// a newcomer yields `Enter`, a survivor yields `Stay`, and a body that left (or was removed, or whose
	/// trigger was removed) yields `Exit`. Events are emitted in ascending `(Trigger, entity)` order, so
	/// two identical runs produce byte-identical event arrays.
	///
	/// @return The TOTAL number of events this frame; `>= OutEvents.size()` means the answer was
	///         truncated (the truncated events are NOT re-delivered -- query with a large enough span).
	///         Call once per frame, AFTER `StepRigidBodies`.
	virtual std::size_t QueryTriggerEvents(std::span<FPhysicsTriggerEvent> OutEvents) = 0;

	// ── Wave 1B: physics materials ───────────────────────────────────────────────────────────

	/// @brief Registers one material.
	/// @return A valid handle, or an invalid one when a value is non-finite / negative.
	virtual FPhysicsMaterialHandle RegisterPhysicsMaterial(const FPhysicsMaterialDesc& Desc) = 0;

	/// @brief Releases one material. Bodies still pointing at it fall back to the default material.
	virtual bool UnregisterPhysicsMaterial(FPhysicsMaterialHandle Handle) = 0;

	/// @brief Copies one material's description.
	/// @return `false` for a stale / invalid handle (the output is then untouched).
	[[nodiscard]] virtual bool GetPhysicsMaterial(FPhysicsMaterialHandle Handle,
		FPhysicsMaterialDesc& OutDesc) const noexcept = 0;

	/// @brief The description behind a handle, or the built-in default for an invalid / stale one.
	[[nodiscard]] virtual FPhysicsMaterialDesc GetPhysicsMaterialOrDefault(
		FPhysicsMaterialHandle Handle) const noexcept = 0;

	/// @brief Number of LIVE registered materials (the built-in default is not counted).
	[[nodiscard]] virtual std::size_t GetPhysicsMaterialCount() const noexcept = 0;

	// ── Wave 1B: convex narrow phase (GJK + EPA + multi-point manifold) ──────────────────────

	/// @brief Full contact manifold between two convex shapes, in any channel (a pure geometry query).
	///
	/// The kernel is a deterministic SCALAR GJK (<= 32 iterations) followed, when the shapes actually
	/// interpenetrate, by an EPA expansion (<= 128 iterations) that recovers the true minimum-translation
	/// direction. The manifold is then built by CLIPPING the incident feature against the reference face,
	/// so a face-face pair yields up to four points with ONE shared normal instead of a single point that
	/// flips from corner to corner every frame.
	///
	/// @param OutManifold Receives the answer. `ContactCount == 0` means "not touching"; `Separation` is
	///                    then the (positive) distance and `EpaResultType` says how far the kernel got.
	/// @return `true` when at least one contact point was produced (i.e. the shapes touch / overlap).
	virtual bool ComputeShapeContact(const FPhysicsShapeDesc& ShapeA, const FVec3& PositionA,
		const FQuat& RotationA, const FPhysicsShapeDesc& ShapeB, const FVec3& PositionB,
		const FQuat& RotationB, FContactManifold& OutManifold) const = 0;

	/// @brief Distance between two convex shapes plus both witness points (a pure geometry query).
	///
	/// @return `true` when the shapes are SEPARATED (`OutDistance > 0`); `false` when they touch or
	///         overlap (`OutDistance == 0`), in which case the witness points are still filled with the
	///         closest pair the GJK simplex converged to.
	virtual bool ComputeShapeDistance(const FPhysicsShapeDesc& ShapeA, const FVec3& PositionA,
		const FQuat& RotationA, const FPhysicsShapeDesc& ShapeB, const FVec3& PositionB,
		const FQuat& RotationB, float& OutDistance, FVec3& OutWitnessA, FVec3& OutWitnessB,
		FVec3& OutNormal) const = 0;

	// ── Wave 1B: TOI swept collision (CCD) ───────────────────────────────────────────────────

	/// @brief Sweeps one convex shape from `StartPos` to `EndPos` and returns the FIRST blocking contact.
	///
	/// The sweep is a rotation-free translation (`StartRot` is constant for the whole move) solved by
	/// CONSERVATIVE ADVANCEMENT on the exact GJK distance, then refined by bisection, which is what makes
	/// tunnelling impossible rather than merely unlikely: a step never advances further than the measured
	/// distance to the nearest surface, so a 5 cm wall cannot be jumped over at any speed (the Sandbox
	/// gate fires a 300 m/s projectile at one).
	///
	/// Only a `Block` pair stops a sweep: `Overlap` and `Ignore` pairs let it pass straight through, which
	/// is exactly the "bullet through glass, stopped by metal" policy -- register the glass on a channel
	/// whose response to the bullet's channel is `Overlap`.
	///
	/// @param OutHit Receives the first hit; on a miss it is zeroed with `bHit == false` and `HitToi == 1`.
	/// @return `true` when something blocked the sweep before `EndPos`.
	virtual bool SweepShape(const FPhysicsShapeDesc& Shape, const FVec3& StartPos,
		const FQuat& StartRot, const FVec3& EndPos, ECollisionChannelType Channel,
		FPhysicsSweepHit& OutHit, std::uint32_t LayerMask = 0xFFFFFFFFu) const = 0;

	// ── Wave 1B: deterministic rigid-body dynamics ───────────────────────────────────────────

	/// @brief Adds one dynamic rigid body.
	/// @return A valid handle, or an invalid one for a degenerate shape / transform / mass.
	virtual FPhysicsRigidBodyHandle AddRigidBody(const FRigidBodyDesc& Desc) = 0;

	/// @brief Removes one rigid body (and any trigger membership it had).
	virtual bool RemoveRigidBody(FPhysicsRigidBodyHandle Handle) = 0;

	/// @brief Overwrites the whole velocity of one body and WAKES it (a sleeping body must be kicked).
	virtual bool SetRigidBodyVelocity(FPhysicsRigidBodyHandle Handle, const FVec3& LinearVelocity,
		const FVec3& AngularVelocity) = 0;

	/// @brief Applies one world-space impulse at one world-space point (linear + angular response).
	///
	/// `Impulse` is in N·s: the linear velocity gains `Impulse * InvMass` and the angular velocity gains
	/// `InvInertiaWorld * (Arm x Impulse)`. Applying the impulse at the centre of mass is the pure
	/// linear case, which is what a jump pad / explosion does.
	virtual bool ApplyRigidBodyImpulse(FPhysicsRigidBodyHandle Handle, const FVec3& Impulse,
		const FVec3& AtWorldPoint) = 0;

	/// @brief Copies the current state of one body.
	/// @return `false` for a stale / foreign handle (the output is then untouched).
	[[nodiscard]] virtual bool GetRigidBodyState(FPhysicsRigidBodyHandle Handle,
		FRigidBodyState& OutState) const noexcept = 0;

	/// @brief Advances every rigid body by `Dt` seconds in `SubSteps` equal sub-steps.
	///
	/// The solver, in order, per sub-step:
	///   1. **Semi-implicit Euler**: gravity (`GravityScale`) and damping are integrated into the
	///      velocities BEFORE they move the bodies, which is what keeps a stack from gaining energy.
	///   2. **Contact generation**: every awake body against the static world (boxes, triangle meshes and
	///      height fields -- the same three families the character controller uses) and against every
	///      other body, each pair through the GJK/EPA manifold above. Pairs are visited in ascending
	///      `(BodyA, BodyB)` order and every manifold point carries a deterministic `FeatureId`, so the
	///      solve order cannot depend on a hash map's bucket layout or on insertion history.
	///   3. **Sequential impulse** with accumulated normal / friction impulses: the normal impulse is
	///      clamped to be non-negative, the friction impulse is clamped to `mu * normalImpulse` against
	///      the contact ANCHOR (the point the contact was created at, not the point it drifted to), and
	///      the penetration is removed by a Baumgarte velocity bias with a slop.
	///   4. **Sleep**: a body whose linear and angular speeds stay under the thresholds for
	///      `KSleepTimeThreshold` seconds parks itself (zero velocity, no integration, treated as a
	///      static shape by its neighbours) until an impulse, a velocity set, or a moving contact wakes it.
	///   5. **CCD** (`bEnableCcd`): a body whose travel exceeds half its bounding radius is swept against
	///      the static world and clamped to the time of impact.
	///
	/// @note 100% deterministic: identical inputs on identical bodies produce byte-identical states for
	///       two independent 120-step runs (`memcmp == 0`), which is what the Sandbox gate asserts.
	/// @param Dt        Seconds for the WHOLE call (each sub-step gets `Dt / SubSteps`).
	/// @param SubSteps  Sub-step count (`1 .. 8`; `0` is treated as `1`). A non-finite / non-positive
	///                  `Dt` advances nothing.
	virtual void StepRigidBodies(float Dt, std::uint32_t SubSteps) = 0;

	/// @brief Number of LIVE rigid bodies (not slots).
	[[nodiscard]] virtual std::size_t GetRigidBodyCount() const noexcept = 0;

	// ── A5: the validated character step + its refusal counter (APPENDED, per the append-only ABI) ────
	//
	// `StepCharacterMovement` keeps its exact signature (a caller compiled against the pre-A5 contract is
	// byte-compatible and now gets a REFUSED no-op instead of a silently rewritten config), and these two
	// slots are what a new caller uses to SEE that refusal. There is exactly ONE implementation behind both
	// doors: the legacy slot delegates to this one and drops the report, so the two can never disagree
	// about what a config means.

	/// @brief Steps the character and REPORTS why a step was refused.
	///
	/// @param CurrentState The previous state.
	/// @param Input        This frame's intent (`Dt <= 0` / a non-finite wish is a no-op, as documented on
	///                     `StepCharacterMovement` -- that is INPUT, not config, and never advances).
	/// @param Config       The capsule tunables, validated by `ValidateCharacterMovementConfig` and used
	///                     EXACTLY AS AUTHORED.
	/// @param OutState     Receives the new state; on a refusal it receives `CurrentState` unchanged.
	/// @return `Stepped` plus the field that refused (or `None`). A refusal also increments
	///         `GetRejectedCharacterConfigCount`.
	[[nodiscard]] virtual FCharacterStepOutcome StepCharacterMovementValidated(
		const FCharacterMovementState& CurrentState, const FCharacterMoveInput& Input,
		const FCharacterMovementConfig& Config, FCharacterMovementState& OutState) const = 0;

	/// @brief How many character moves this process has REFUSED for a hostile config (never resets).
	///
	/// Covers both character doors (`StepCharacterMovement` / `StepCharacterMovementValidated`) and the
	/// legacy `MoveCapsule`'s capsule-scale rejection, i.e. every place a caller's geometry or tunable is
	/// refused instead of silently rewritten (A5). The counter is the observable a screenshot cannot fake:
	/// "the controller ignored my config" and "the config was fine and the character really walked there"
	/// are otherwise the same picture.
	[[nodiscard]] virtual std::uint64_t GetRejectedCharacterConfigCount() const noexcept = 0;

	/// @brief How many rigid-body creations this process has REFUSED for a hostile descriptor (never resets).
	///
	/// `FRigidBodyDesc` is CALLER data, and the A5 rule that governs `FCharacterMovementConfig` governs it
	/// too: a field that is not a real number is REFUSED (`AddRigidBody` returns an invalid handle and
	/// inserts nothing) and COUNTED here, never repaired. A refusal is the only honest answer because the
	/// alternative -- a silent clamp -- is a second source of truth the caller cannot see.
	///
	/// `GravityScale` is the field this counter was added for. Its DOMAIN is "any real number": `Gravity`
	/// carries NO clamp in `Engine/Source/Runtime/Engine/Classes/GameFramework/CharacterMovementComponent.h
	/// :153-155` because gravity is signed, which is the rule this header already states for the character
	/// path (`:499`). The rigid-body path nevertheless clamped it to `[-4, 4]`, so an authored inverted
	/// gravity of `-9` silently became `-4`, and the character and rigid-body paths disagreed about what
	/// the same field means. The clamp is gone; the finiteness refusal is what remains.
	[[nodiscard]] virtual std::uint64_t GetRejectedRigidBodyDescCount() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the light physics service (`nullptr` when `Physics` is absent).
[[nodiscard]] inline IPhysicsService* GetPhysicsService() noexcept
{
	return GetService<IPhysicsService>();
}

static_assert(sizeof(FPhysicsBoxHandle) == 8,
	"FPhysicsBoxHandle must stay an 8-byte {Index, Generation} value (memcpy-safe across the ABI)");
static_assert(sizeof(FPhysicsMeshHandle) == 8,
	"FPhysicsMeshHandle must stay an 8-byte {Index, Generation} value (memcpy-safe across the ABI)");
static_assert(std::is_trivially_copyable_v<FPhysicsBoxHandle>
		&& std::is_trivially_copyable_v<FPhysicsBoxDesc> && std::is_trivially_copyable_v<FRaycastHit>
		&& std::is_trivially_copyable_v<FCapsuleMoveResult>,
	"Every physics value that crosses the DLL boundary must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FPhysicsMeshHandle>
		&& std::is_trivially_copyable_v<FPhysicsTriangleMeshDesc>
		&& std::is_trivially_copyable_v<FCharacterMovementConfig>
		&& std::is_trivially_copyable_v<FCharacterMovementState>
		&& std::is_trivially_copyable_v<FCharacterMoveInput>,
	"Every Wave B physics value that crosses the DLL boundary must stay trivially copyable");
static_assert(sizeof(FPhysicsHeightfieldHandle) == 8,
	"FPhysicsHeightfieldHandle must stay an 8-byte {Index, Generation} value (memcpy-safe across the ABI)");
static_assert(std::is_trivially_copyable_v<FPhysicsHeightfieldHandle>
		&& std::is_trivially_copyable_v<FPhysicsHeightfieldDesc>
		&& std::is_trivially_copyable_v<FRaycastHit>,
	"Every Wave 1A height-field value that crosses the DLL boundary must stay trivially copyable");
static_assert(offsetof(FRaycastHit, Heightfield) > offsetof(FRaycastHit, Mesh),
	"the height-field handle is an APPENDED field: it must never shift a pre-1A member's offset");

// ── Wave 1B ABI guards ──────────────────────────────────────────────────────────────────────────
//
// Three promises are encoded here, all of them build errors rather than review conventions:
//   1. every Wave 1B handle is still an 8-byte `{Index, Generation}` value;
//   2. every Wave 1B result that crosses the DLL boundary (and is `memcmp`-compared by the determinism
//      gate) stays trivially copyable;
//   3. the Wave 1B fields appended to the Wave 0 / Wave B descriptors sit AFTER every pre-existing
//      member, so no earlier caller's offset moved.
static_assert(sizeof(FPhysicsMaterialHandle) == 8 && sizeof(FPhysicsTriggerHandle) == 8
		&& sizeof(FPhysicsRigidBodyHandle) == 8,
	"Every Wave 1B handle must stay an 8-byte {Index, Generation} value");
static_assert(std::is_trivially_copyable_v<FPhysicsMaterialHandle>
		&& std::is_trivially_copyable_v<FPhysicsMaterialDesc>
		&& std::is_trivially_copyable_v<FCollisionResponseMatrix>
		&& std::is_trivially_copyable_v<FPhysicsTriggerHandle>
		&& std::is_trivially_copyable_v<FPhysicsShapeDesc>,
	"Every Wave 1B value that crosses the DLL boundary must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FPhysicsContactPoint>
		&& std::is_trivially_copyable_v<FContactManifold>
		&& std::is_trivially_copyable_v<FPhysicsOverlapHit>
		&& std::is_trivially_copyable_v<FTriggerVolumeDesc>
		&& std::is_trivially_copyable_v<FPhysicsTriggerEvent>
		&& std::is_trivially_copyable_v<FPhysicsSweepHit>,
	"Every Wave 1B result the determinism gate memcmp's must stay trivially copyable");
static_assert(std::is_trivially_copyable_v<FRigidBodyDesc>
		&& std::is_trivially_copyable_v<FRigidBodyState>
		&& std::is_trivially_copyable_v<FPhysicsRigidBodyHandle>,
	"the rigid-body contract crosses the DLL boundary by value and must stay trivially copyable");
static_assert(offsetof(FPhysicsBoxDesc, ChannelType) > offsetof(FPhysicsBoxDesc, bBlockNav),
	"the channel is an APPENDED field: it must never shift a pre-1B member's offset");
static_assert(offsetof(FPhysicsBoxDesc, Material) > offsetof(FPhysicsBoxDesc, ChannelType),
	"the material handle is the LAST appended field of the box descriptor");
static_assert(offsetof(FPhysicsTriangleMeshDesc, ChannelType) > offsetof(FPhysicsTriangleMeshDesc, UserTag),
	"the mesh channel is an APPENDED field: `UserTag` must keep its pre-1B offset");
static_assert(offsetof(FPhysicsHeightfieldDesc, ChannelType)
		> offsetof(FPhysicsHeightfieldDesc, UserTag),
	"the height-field channel is an APPENDED field: `UserTag` must keep its pre-1A offset");
static_assert(offsetof(FContactManifold, Points) > offsetof(FContactManifold, EpaIterations),
	"the contact points are the LAST member of the manifold (a fixed `<= 4` array)");
static_assert(KMaxManifoldPoints == 4,
	"the manifold is a <= 4 point contract (the Chaos / UE limit); the solver sizes its arrays on it");

} // namespace Maho
