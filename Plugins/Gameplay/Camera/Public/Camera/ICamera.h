/// @file
/// @brief Pure interface for the CAMERA mechanism (`ICameraService`): a rig stack with priority /
///        weight blending, `ECameraBlendType` transitions, a collision-aware spring arm, a
///        deterministic shake superposition and a soft look-at tracker.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO physics coupling.** The spring arm never includes a physics header and never links a
///     physics `.lib`: collision is a caller-supplied C function pointer
///     (`FCameraProbeRayFn` + `void* UserData`), so the same camera DLL works against the engine's
///     light physics plugin, a project-side collider set, a height field or a test stub. Unlinking
///     the physics plugin cannot break the camera, and installing it does not change the ABI.
///   - **ZERO renderer coupling.** A `FCameraPose` is a value; nothing here names an RHI view, a
///     render target or a swap chain. The render side turns the pose into a view matrix.
///   - **Deterministic by construction.** The rig stack is an ordered `std::vector` blended in
///     `(Priority ascending, registration order ascending)`; shakes are summed in start order; the
///     noise is an integer hash of `(Seed, sample index)` with smooth interpolation, never a global
///     RNG and never `rand()`. The same call sequence produces byte-identical poses.
///   - **Every classification is spelled `...Type`** (`ECameraBlendType`, ...), matching the rest of
///     the engine (`ESurfaceType`, `EInputValueType`, `EGamePhaseType`).
///
/// Frame model: `Tick(Dt)` recomputes the rig stack, resolves the active blend, advances every shake,
/// superposes the shake offset on the blended pose and stores the result for `GetBlendedPose()`.
/// `EvaluateSpringArm` and `EvaluateLookAtTarget` are pure helpers the caller drives, so a game can
/// evaluate a spring arm for a NON-active camera (a second player, a preview) without touching the
/// service's own state.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief How `BeginBlendToRig` eases from the pose it captured to the rig's pose.
enum class ECameraBlendType : std::uint8_t
{
	Linear          = 0, ///< Constant rate: the honest choice for a hard cut with a fixed duration.
	CubicEaseInOut  = 1, ///< Smooth in and out: the default for a gameplay camera transition.
	ExpDecay        = 2, ///< Front-loaded and asymptotic: reads as "focus pulled to the new subject".
};

/// @brief One camera pose: where the eye is, what it looks at, and the lens around it.
///
/// The pose is a LOOK-AT pose (`Position` + `Target` + `Up`), not a quaternion: a camera controller
/// that reasons about "look at the player's chest while orbiting" authors a target directly, and the
/// view matrix is derived by the consumer. `Up` is normalized on output but may be supplied at any
/// length (`{0, 0, 0}` falls back to world `+Y`).
struct FCameraPose
{
	FVec3 Position{};
	FVec3 Target{ 0.0f, 0.0f, -1.0f }; ///< The point the camera looks at (never a direction).
	FVec3 Up{ 0.0f, 1.0f, 0.0f };

	float FovYRadians   = 1.0471976f; ///< 60 degrees, the engine-wide default field of view.
	float NearZ         = 0.05f;
	float FarZ          = 10000.0f;
	float FocusDistance = 10.0f; ///< Distance the depth-of-field focus sits at (metres).
};

/// @brief One entry of the camera rig stack: a pose plus the priority / weight it competes with.
///
/// The stack is blended in `(Priority ascending, registration order ascending)`: the first rig with a
/// non-zero weight seeds the result, and every following rig lerps the running result toward itself by
/// its clamped `Weight`. A weight of `1` therefore means "this rig wins over everything below it", and
/// `0.5` means "halfway between this rig and the stack below".
struct FCameraRigDesc
{
	std::uint64_t RigId    = 0;     ///< Stable caller-chosen key (`0` is rejected).
	std::int32_t  Priority = 0;     ///< Higher wins. Ties keep registration order.
	float         Weight   = 1.0f;  ///< Clamped to `[0, 1]`; `0` removes the rig from the blend.
	FCameraPose   Pose{};
};

/// @brief One additive camera shake (trauma-style envelope + smooth noise).
///
/// The envelope is a trapezoid over `DurationSeconds`: it ramps up over `BlendInSeconds`, holds at
/// `1`, and ramps down over the trailing `BlendOutSeconds`; the two ramps are clamped so they can
/// never overlap beyond the duration.
struct FCameraShakeDesc
{
	float    DurationSeconds   = 0.5f;
	float    BlendInSeconds    = 0.05f;
	float    BlendOutSeconds   = 0.2f;
	float    AmplitudePos      = 0.05f; ///< Peak positional displacement, in metres.
	float    AmplitudePitchYaw = 0.02f; ///< Peak angular displacement, in radians.
	float    FrequencyHz       = 12.0f; ///< Noise sampling rate: how "shaky" the shake reads.
	std::uint32_t Seed         = 1u;    ///< Decorrelates simultaneous shakes (never a global RNG).
};

/// @brief A caller-supplied ray probe: `true` when something blocks the segment, `OutHitDist` then
///        holds the distance from `Origin` to the blocker along `Dir` (clamped to `MaxDist`).
///
/// A plain C function pointer plus an opaque `UserData` is deliberate: it is the narrowest possible
/// contract that any physics back end (the engine's `IPhysicsService`, a project collider set, a
/// height field, a unit-test stub) can satisfy WITHOUT the camera DLL linking anything of theirs.
using FCameraProbeRayFn = bool (*)(void* UserData, const FVec3& Origin, const FVec3& Dir,
	float MaxDist, float& OutHitDist);

/// @brief Tuning of one spring arm (a third-person "boom" that must never enter a wall).
struct FSpringArmDesc
{
	FVec3  PivotWorld{};                     ///< The anchor the arm hangs from (a head socket).
	FVec3  DesiredOffset{ 0.0f, 1.6f, -3.5f }; ///< Ideal eye offset from the pivot (defines the arm direction).
	float  ArmLength       = 0.0f; ///< Boom length; `<= 0` means "use the length of `DesiredOffset`".
	float  ProbeRadius     = 0.2f; ///< Safety margin subtracted from a hit distance (the boom's "thickness").
	float  LagSpeed        = 12.0f; ///< How fast the socket follows the pivot (1/s; `<= 0` snaps).
	float  RecoverySpeed   = 6.0f;  ///< How fast the boom re-extends after a blocker clears (m/s).
};

/// @brief The per-arm state a caller owns and hands back on every `EvaluateSpringArm` call.
///
/// The state is a plain value: it can be copied, saved in a replay trace and diffed, which is what
/// makes a camera behaviour regression-testable without a renderer.
struct FSpringArmState
{
	FVec3 SocketWorld{};      ///< The (lagged) arm origin this frame.
	FVec3 CameraPosition{};   ///< `SocketWorld + Direction * CurrentArmLength`.
	float CurrentArmLength = 0.0f;
	float DesiredArmLength = 0.0f;
	float HitDistance      = 0.0f; ///< Raw probe result of this frame (`0` when nothing blocked).
	bool  bBlocked         = false;
	bool  bInitialized     = false; ///< `false` snaps instead of lagging on the very first evaluation.
};

/// @brief The camera service (implemented by the anonymous `Camera.dll` plugin).
///
/// Threading: SINGLE-THREADED by contract -- rig authoring, `Tick` and the pure helpers all run on the
/// game thread. The service owns no lock and no clock.
class ICameraService
{
public:
	virtual ~ICameraService() = default;

	// ── Rig stack ─────────────────────────────────────────────────────────────────────────────

	/// @brief Adds a rig, or updates the one with the same `RigId` in place (keeping its order).
	/// @return `false` for `RigId == 0`.
	virtual bool PushOrUpdateRig(const FCameraRigDesc& Desc) = 0;

	/// @brief Removes one rig. A stale / unknown id answers `false` and changes nothing; a blend that
	///        targeted the removed rig is cancelled (the stack pose becomes the live pose).
	virtual bool RemoveRig(std::uint64_t RigId) = 0;

	/// @brief Starts a timed transition from the pose the service currently holds to whatever the rig
	///        stack produces.
	/// @param DurationSeconds `<= 0` (or non-finite) snaps immediately.
	/// @return `false` for an unknown `RigId` (the blend keeps running toward its previous target).
	virtual bool BeginBlendToRig(std::uint64_t RigId, float DurationSeconds,
		ECameraBlendType BlendType) = 0;

	// ── Shakes ────────────────────────────────────────────────────────────────────────────────

	/// @brief Adds one shake to the superposition (shakes run concurrently, in start order).
	/// @return `false` for a non-positive / non-finite `DurationSeconds` (nothing is added).
	virtual bool StartShake(const FCameraShakeDesc& Desc) = 0;

	// ── Pure helpers (drive them for any camera, not only the active one) ─────────────────────

	/// @brief Advances one spring arm: socket lag -> ray probe -> instant shorten / rate-limited
	///        recovery -> final eye position.
	///
	/// The exact steps (`ProbeFn == nullptr` skips the probe and the boom stays fully extended):
	///   1. **Direction**: `DesiredOffset` normalized; a zero offset means "no boom" (eye at socket).
	///   2. **Socket lag**: `SocketWorld` moves toward `PivotWorld` with an exponential rate of
	///      `LagSpeed` per second, so a sprinting pivot does not teleport the eye.
	///   3. **Probe**: from `SocketWorld` along the arm direction, `MaxDist = ArmLength`; a hit at
	///      distance `d` allows `max(d - ProbeRadius, 0)` of boom.
	///   4. **Asymmetric length**: the boom SHORTENS instantly (a wall is never entered, not even for
	///      one frame) and re-EXTENDS at `RecoverySpeed` metres per second (no whip on the way out).
	///   5. **Result**: `CameraPosition = SocketWorld + Direction * CurrentArmLength`.
	///
	/// @param InOutState Caller-owned state; `bInitialized == false` snaps the socket and the length
	///                   on this call, so a first frame never starts from a stale default.
	virtual void EvaluateSpringArm(const FSpringArmDesc& Desc, FSpringArmState& InOutState, float Dt,
		FCameraProbeRayFn ProbeFn, void* UserData) const = 0;

	/// @brief Softly turns `CurrentPose` toward `TargetPosition` and returns the new pose.
	///
	/// The target moves with an exponential rate (`1 - exp(-Softness * Dt)`), so the tracking is
	/// frame-rate independent. `Softness <= 0` (or a zero `Dt`) snaps straight to the target; the
	/// returned pose is always a valid `FCameraPose` (`Up` re-normalized, `{0, 0, 0}` -> `+Y`).
	virtual FCameraPose EvaluateLookAtTarget(const FCameraPose& CurrentPose,
		const FVec3& TargetPosition, float Softness, float Dt) const = 0;

	// ── Frame evaluation ──────────────────────────────────────────────────────────────────────

	/// @brief Advances the rig stack, the active blend and every shake, then stores the result.
	/// @param Dt Frame seconds; `<= 0` (or non-finite) still recomputes the stack but advances no time.
	virtual void Tick(float Dt) = 0;

	/// @brief The pose the service currently holds (the stack, the blend and the shakes applied).
	[[nodiscard]] virtual FCameraPose GetBlendedPose() const = 0;

	/// @brief Drops every rig, blend and shake and returns to the default pose.
	virtual void Clear() = 0;
};

/// @brief Anonymous cross-DLL lookup of the camera service (`nullptr` when `Camera` is absent).
[[nodiscard]] inline ICameraService* GetCameraService() noexcept
{
	return GetService<ICameraService>();
}

static_assert(std::is_trivially_copyable_v<FCameraPose> && std::is_trivially_copyable_v<FCameraRigDesc>
		&& std::is_trivially_copyable_v<FCameraShakeDesc>
		&& std::is_trivially_copyable_v<FSpringArmDesc>
		&& std::is_trivially_copyable_v<FSpringArmState>,
	"Every camera value must stay trivially copyable: poses and spring-arm states are traced and diffed");
static_assert(std::is_same_v<FCameraProbeRayFn, bool (*)(void*, const FVec3&, const FVec3&, float, float&)>,
	"FCameraProbeRayFn must stay a plain C function pointer (a member pointer would break every caller)");

} // namespace Maho
