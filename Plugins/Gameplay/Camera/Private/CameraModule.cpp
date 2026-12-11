/// @file
/// @brief Anonymous `Camera.dll`: the pure-mechanism camera rig stack, blend, spring-arm, shake and
///        look-at solver behind `ICameraService`.
///
/// Structure (why it is shaped this way):
///   - **The pose is a value, the state is a value.** Every camera decision resolves to a
///     `FCameraPose`; a spring arm resolves to an `FSpringArmState` the CALLER owns. Nothing in this
///     file hides a pose in a global, so two cameras (the active one and a preview) can be evaluated
///     with the same code and a replay can diff the intermediate states.
///   - **Collision is a function pointer.** The spring arm calls `ProbeFn(UserData, ...)` and nothing
///     else: no physics header, no linked `.lib`, no scene pointer. That is what keeps `Camera.dll`'s
///     import table to `MahoCore + KERNEL32 + CRT` while still being able to avoid walls.
///   - **Asymmetric boom.** The arm shortens INSTANTLY on a hit (a camera that spends one frame
///     inside a wall is a visible bug) and re-extends at `RecoverySpeed` m/s (a camera that snaps
///     back out is a visible pop). That single asymmetry is the whole "spring" behaviour that matters.
///   - **Deterministic noise.** Shake noise is an integer hash of `(Seed, floor(T))` with a smoothstep
///     blend between adjacent samples -- the same `(Seed, T)` always yields the same offset, no RNG
///     state to serialize, no `rand()`.
///   - **Blend snapshot.** `BeginBlendToRig` captures the pose the service currently holds; each
///     `Tick` re-evaluates the live stack and blends the snapshot toward it, so a rig that keeps
///     moving during a transition never produces a stale endpoint.
#include <Camera/ICamera.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace
{

using Maho::ECameraBlendType;
using Maho::FCameraPose;
using Maho::FCameraRigDesc;
using Maho::FCameraShakeDesc;
using Maho::FSpringArmDesc;
using Maho::FSpringArmState;
using Maho::FVec3;
using Maho::ICameraService;

/// @brief Below this squared length a vector has no usable direction.
inline constexpr float KDirectionEpsilonSq = 1.0e-12f;

/// @brief Smallest lens separation a sanitized pose may report.
inline constexpr float KMinDepthRange = 1.0e-3f;

/// @brief Hard bound on the noise sample coordinate, so a hostile frequency cannot overflow `floor`.
inline constexpr float KMaxNoiseCoordinate = 1.0e6f;

/// @brief Peak of the exponential blend curve is normalized with this rate (larger = more front-loaded).
inline constexpr float KExpDecayRate = 6.0f;

/// @brief One live rig: its (sanitized) description and its registration order for the tie-break.
struct FRigRecord
{
	FCameraRigDesc Desc;
	std::uint64_t  InsertionOrder = 0;
};

/// @brief One live shake: its description plus how far into the envelope it is.
struct FShakeRuntime
{
	FCameraShakeDesc Desc;
	float            ElapsedSeconds = 0.0f;
};

[[nodiscard]] float Lerp(float Lhs, float Rhs, float Alpha) noexcept
{
	return Lhs + ((Rhs - Lhs) * Alpha);
}

[[nodiscard]] FVec3 Lerp(const FVec3& Lhs, const FVec3& Rhs, float Alpha) noexcept
{
	return FVec3{
		Lerp(Lhs.X, Rhs.X, Alpha), Lerp(Lhs.Y, Rhs.Y, Alpha), Lerp(Lhs.Z, Rhs.Z, Alpha) };
}

/// @brief A pose that always has a unit `Up`, a sane lens and a non-negative focus distance.
[[nodiscard]] FCameraPose SanitizePose(FCameraPose Pose) noexcept
{
	Pose.Up = (Pose.Up.LengthSq() > KDirectionEpsilonSq) ? Pose.Up.Normalized()
														: FVec3{ 0.0f, 1.0f, 0.0f };
	Pose.NearZ         = std::max(Pose.NearZ, 1.0e-4f);
	Pose.FarZ          = std::max(Pose.FarZ, Pose.NearZ + KMinDepthRange);
	Pose.FovYRadians   = std::clamp(Pose.FovYRadians, 1.0e-3f, Maho::KPi - 1.0e-3f);
	Pose.FocusDistance = std::max(Pose.FocusDistance, 0.0f);
	return Pose;
}

/// @brief Component-wise pose interpolation used by the rig stack AND by `BeginBlendToRig`.
[[nodiscard]] FCameraPose BlendPose(const FCameraPose& From, const FCameraPose& To, float Alpha) noexcept
{
	const float Clamped = std::clamp(Alpha, 0.0f, 1.0f);
	FCameraPose Result{};
	Result.Position      = Lerp(From.Position, To.Position, Clamped);
	Result.Target        = Lerp(From.Target, To.Target, Clamped);
	Result.Up            = Lerp(From.Up, To.Up, Clamped);
	Result.FovYRadians   = Lerp(From.FovYRadians, To.FovYRadians, Clamped);
	Result.NearZ         = Lerp(From.NearZ, To.NearZ, Clamped);
	Result.FarZ          = Lerp(From.FarZ, To.FarZ, Clamped);
	Result.FocusDistance = Lerp(From.FocusDistance, To.FocusDistance, Clamped);
	return SanitizePose(Result);
}

/// @brief Maps normalized time through the blend curve (always `f(0) == 0` and `f(1) == 1`).
[[nodiscard]] float EaseAlpha(ECameraBlendType BlendType, float NormalizedTime) noexcept
{
	const float Time = std::clamp(NormalizedTime, 0.0f, 1.0f);
	switch (BlendType)
	{
	case ECameraBlendType::Linear:
		return Time;

	case ECameraBlendType::CubicEaseInOut:
	{
		if (Time < 0.5f)
		{
			return 4.0f * Time * Time * Time;
		}
		const float Complement = (-2.0f * Time) + 2.0f;
		return 1.0f - (0.5f * Complement * Complement * Complement);
	}

	case ECameraBlendType::ExpDecay:
	{
		// Normalized so the curve still lands exactly on 1 at the end of the transition.
		const float Denominator = 1.0f - std::exp(-KExpDecayRate);
		return (1.0f - std::exp(-KExpDecayRate * Time)) / Denominator;
	}
	}
	return Time;
}

/// @brief A deterministic signed hash in `[-1, 1)` -- the noise source, never a global RNG.
[[nodiscard]] float HashSigned(std::uint32_t Seed, std::int32_t Index) noexcept
{
	std::uint32_t Hash = Seed + (static_cast<std::uint32_t>(Index) * 0x9E3779B1u);
	Hash ^= Hash >> 16;
	Hash *= 0x7FEB352Du;
	Hash ^= Hash >> 15;
	Hash *= 0x846CA68Bu;
	Hash ^= Hash >> 16;
	return (static_cast<float>(Hash) * (1.0f / 2147483648.0f)) - 1.0f;
}

/// @brief Smoothed 1D value noise: `HashSigned` at the integer neighbours, smoothstep in between.
[[nodiscard]] float ValueNoise(std::uint32_t Seed, float Coordinate) noexcept
{
	const float Safe      = std::clamp(Coordinate, -KMaxNoiseCoordinate, KMaxNoiseCoordinate);
	const float Floored   = std::floor(Safe);
	const auto  BaseIndex = static_cast<std::int32_t>(Floored);
	const float Fraction  = Safe - Floored;
	const float Smooth    = Fraction * Fraction * (3.0f - (2.0f * Fraction));
	const float Low       = HashSigned(Seed, BaseIndex);
	const float High      = HashSigned(Seed, BaseIndex + 1);
	return Low + ((High - Low) * Smooth);
}

/// @brief The trapezoid envelope of one shake: blend in, hold, blend out.
[[nodiscard]] float ShakeEnvelope(const FCameraShakeDesc& Desc, float ElapsedSeconds) noexcept
{
	const float Duration = std::max(Desc.DurationSeconds, KMinDepthRange);
	if (!(ElapsedSeconds >= 0.0f) || ElapsedSeconds >= Duration)
	{
		return 0.0f;
	}

	float Envelope   = 1.0f;
	const float In   = std::max(Desc.BlendInSeconds, 0.0f);
	const float Out  = std::max(Desc.BlendOutSeconds, 0.0f);
	if (In > 0.0f)
	{
		Envelope = std::min(Envelope, ElapsedSeconds / In);
	}
	if (Out > 0.0f)
	{
		Envelope = std::min(Envelope, (Duration - ElapsedSeconds) / Out);
	}
	return std::clamp(Envelope, 0.0f, 1.0f);
}

/// @brief Rodrigues rotation of `Value` around `Axis` by `Radians` (no matrix, no quaternion build-up).
[[nodiscard]] FVec3 RotateAroundAxis(const FVec3& Value, const FVec3& Axis, float Radians) noexcept
{
	const FVec3 Unit = (Axis.LengthSq() > KDirectionEpsilonSq) ? Axis.Normalized()
															  : FVec3{ 0.0f, 1.0f, 0.0f };
	const float Cosine = std::cos(Radians);
	const float Sine   = std::sin(Radians);
	return (Value * Cosine) + Unit.Cross(Value) * Sine + Unit * (Unit.Dot(Value) * (1.0f - Cosine));
}

/// @brief Moves `Current` toward `Target` by at most `MaxDelta` (never overshoots, never oscillates).
[[nodiscard]] float MoveTowards(float Current, float Target, float MaxDelta) noexcept
{
	const float Delta = Target - Current;
	if (std::fabs(Delta) <= MaxDelta)
	{
		return Target;
	}
	return Current + ((Delta > 0.0f) ? MaxDelta : -MaxDelta);
}

/// @brief The anonymous `Camera` module: `IModule` + `ICameraService`.
class FCameraModule final
	: public Maho::IModule
	, public ICameraService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── ICameraService ────────────────────────────────────────────────────────────────────────
	bool PushOrUpdateRig(const FCameraRigDesc& Desc) override;
	bool RemoveRig(std::uint64_t RigId) override;
	bool BeginBlendToRig(std::uint64_t RigId, float DurationSeconds,
		ECameraBlendType InBlendType) override;
	bool StartShake(const FCameraShakeDesc& Desc) override;

	void EvaluateSpringArm(const FSpringArmDesc& Desc, FSpringArmState& InOutState, float Dt,
		Maho::FCameraProbeRayFn ProbeFn, void* UserData) const override;

	FCameraPose EvaluateLookAtTarget(const FCameraPose& CurrentPose, const FVec3& TargetPosition,
		float Softness, float Dt) const override;

	void                    Tick(float Dt) override;
	[[nodiscard]] FCameraPose GetBlendedPose() const override;
	void                    Clear() override;

private:
	/// @brief Blends the whole rig stack into one pose (priority ascending, weight-lerped).
	[[nodiscard]] FCameraPose EvaluateRigStack();

	[[nodiscard]] std::size_t FindRigIndex(std::uint64_t RigId) const noexcept;

	std::vector<FRigRecord>    Rigs;
	std::vector<std::size_t>   RigOrder; ///< scratch, capacity retained across frames
	std::vector<FShakeRuntime> Shakes;

	FCameraPose BlendFromPose{};
	FCameraPose BlendedPose{};

	std::uint64_t     BlendTargetRigId = 0;
	ECameraBlendType  BlendType        = ECameraBlendType::Linear;
	float             BlendElapsedSeconds = 0.0f;
	float             BlendDurationSeconds = 0.0f;
	bool              bBlendActive     = false;

	std::uint64_t NextInsertionOrder = 1;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FCameraModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetCameraService() != nullptr)
	{
		MAHO_LOG_ERROR("Camera", "an ICameraService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<ICameraService>(this))
	{
		MAHO_LOG_ERROR("Camera", "the ICameraService slot was rejected by the service registry");
		return false;
	}

	BlendedPose = SanitizePose(FCameraPose{});
	BlendFromPose = BlendedPose;

	MAHO_LOG_INFO("Camera", "camera rig stack / blend / spring arm / shake service installed");
	return true;
}

void FCameraModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<ICameraService>(this);

	Clear();

	MAHO_LOG_INFO("Camera", "camera service shut down (every rig, blend and shake released)");
}

// ── rig stack ────────────────────────────────────────────────────────────────────────────────────

bool FCameraModule::PushOrUpdateRig(const FCameraRigDesc& Desc)
{
	if (Desc.RigId == 0)
	{
		return false;
	}

	FCameraRigDesc Normalized = Desc;
	Normalized.Weight         = std::clamp(Desc.Weight, 0.0f, 1.0f);
	Normalized.Pose           = SanitizePose(Desc.Pose);

	const std::size_t Index = FindRigIndex(Desc.RigId);
	if (Index < Rigs.size())
	{
		// In-place update keeps the registration order (and therefore the blend tie-break).
		Rigs[Index].Desc = Normalized;
		return true;
	}

	FRigRecord Record{};
	Record.Desc           = Normalized;
	Record.InsertionOrder = NextInsertionOrder++;
	Rigs.push_back(std::move(Record));
	return true;
}

bool FCameraModule::RemoveRig(std::uint64_t RigId)
{
	const std::size_t Index = FindRigIndex(RigId);
	if (Index >= Rigs.size())
	{
		return false;
	}

	Rigs.erase(Rigs.begin() + static_cast<std::ptrdiff_t>(Index));
	if (bBlendActive && BlendTargetRigId == RigId)
	{
		// The transition has nowhere to land: the live stack pose becomes the pose immediately.
		bBlendActive      = false;
		BlendTargetRigId  = 0;
		BlendElapsedSeconds = 0.0f;
		BlendDurationSeconds = 0.0f;
	}
	return true;
}

bool FCameraModule::BeginBlendToRig(std::uint64_t RigId, float DurationSeconds,
	ECameraBlendType InBlendType)
{
	if (FindRigIndex(RigId) >= Rigs.size())
	{
		return false;
	}

	BlendTargetRigId = RigId;
	BlendType        = InBlendType;
	BlendFromPose    = BlendedPose;

	if (!std::isfinite(DurationSeconds) || DurationSeconds <= 0.0f)
	{
		// A zero-length transition is a cut: no blend state survives to the next tick.
		bBlendActive         = false;
		BlendElapsedSeconds  = 0.0f;
		BlendDurationSeconds = 0.0f;
		return true;
	}

	bBlendActive          = true;
	BlendElapsedSeconds   = 0.0f;
	BlendDurationSeconds  = DurationSeconds;
	return true;
}

// ── shakes ──────────────────────────────────────────────────────────────────────────────────────

bool FCameraModule::StartShake(const FCameraShakeDesc& Desc)
{
	if (!std::isfinite(Desc.DurationSeconds) || Desc.DurationSeconds <= 0.0f)
	{
		return false;
	}

	FShakeRuntime Runtime{};
	Runtime.Desc           = Desc;
	Runtime.ElapsedSeconds = 0.0f;
	Shakes.push_back(Runtime);
	return true;
}

// ── pure helpers ────────────────────────────────────────────────────────────────────────────────

void FCameraModule::EvaluateSpringArm(const FSpringArmDesc& Desc, FSpringArmState& InOutState,
	float Dt, Maho::FCameraProbeRayFn ProbeFn, void* UserData) const
{
	const float SafeDt = (std::isfinite(Dt) && Dt > 0.0f) ? Dt : 0.0f;

	// ── 1) arm direction and length ─────────────────────────────────────────────────────────────
	const FVec3  Offset        = Desc.DesiredOffset;
	const float  OffsetLength  = Offset.Length();
	const FVec3  Direction     = (Offset.LengthSq() > KDirectionEpsilonSq) ? Offset.Normalized()
																		  : FVec3{ 0.0f, 0.0f, -1.0f };
	const float  ArmLength     = (Desc.ArmLength > 0.0f) ? Desc.ArmLength : OffsetLength;

	// ── 2) socket lag: the arm hangs from a smoothed pivot, never from the raw one ──────────────
	if (!InOutState.bInitialized)
	{
		InOutState.SocketWorld = Desc.PivotWorld;
	}
	else if (Desc.LagSpeed > 0.0f && SafeDt > 0.0f)
	{
		const float Rate = 1.0f - std::exp(-Desc.LagSpeed * SafeDt);
		InOutState.SocketWorld += (Desc.PivotWorld - InOutState.SocketWorld) * Rate;
	}
	else
	{
		InOutState.SocketWorld = Desc.PivotWorld;
	}

	// ── 3) probe from the socket toward the ideal eye ───────────────────────────────────────────
	float AllowedLength = ArmLength;
	InOutState.HitDistance = 0.0f;
	InOutState.bBlocked    = false;
	if (ProbeFn != nullptr && ArmLength > 0.0f)
	{
		float HitDistance = ArmLength;
		if (ProbeFn(UserData, InOutState.SocketWorld, Direction, ArmLength, HitDistance))
		{
			const float ClampedHit = std::clamp(HitDistance, 0.0f, ArmLength);
			AllowedLength          = std::max(ClampedHit - std::max(Desc.ProbeRadius, 0.0f), 0.0f);
			InOutState.HitDistance = ClampedHit;
			InOutState.bBlocked    = true;
		}
	}

	// ── 4) asymmetric boom: shorten at once, extend at the recovery rate ────────────────────────
	if (!InOutState.bInitialized || AllowedLength < InOutState.CurrentArmLength)
	{
		InOutState.CurrentArmLength = AllowedLength;
	}
	else
	{
		const float MaxDelta = std::max(Desc.RecoverySpeed, 0.0f) * SafeDt;
		InOutState.CurrentArmLength = std::min(
			MoveTowards(InOutState.CurrentArmLength, AllowedLength, MaxDelta), ArmLength);
	}

	// ── 5) result ───────────────────────────────────────────────────────────────────────────────
	InOutState.DesiredArmLength = ArmLength;
	InOutState.CameraPosition   = InOutState.SocketWorld + Direction * InOutState.CurrentArmLength;
	InOutState.bInitialized     = true;
}

FCameraPose FCameraModule::EvaluateLookAtTarget(const FCameraPose& CurrentPose,
	const FVec3& TargetPosition, float Softness, float Dt) const
{
	FCameraPose Result = CurrentPose;

	float Rate = 1.0f;
	if (std::isfinite(Softness) && Softness > 0.0f && std::isfinite(Dt) && Dt > 0.0f)
	{
		Rate = 1.0f - std::exp(-Softness * Dt);
	}
	Result.Target += (TargetPosition - CurrentPose.Target) * Rate;
	return SanitizePose(Result);
}

// ── frame evaluation ────────────────────────────────────────────────────────────────────────────

void FCameraModule::Tick(float DeltaSeconds)
{
	const float Dt = (std::isfinite(DeltaSeconds) && DeltaSeconds > 0.0f) ? DeltaSeconds : 0.0f;

	// ── 1) the live rig stack ───────────────────────────────────────────────────────────────────
	const FCameraPose StackPose = EvaluateRigStack();

	// ── 2) the active transition blends the captured pose toward that stack ─────────────────────
	FCameraPose Pose = StackPose;
	if (bBlendActive)
	{
		BlendElapsedSeconds += Dt;
		const float Normalized = (BlendDurationSeconds > 0.0f)
			? (BlendElapsedSeconds / BlendDurationSeconds)
			: 1.0f;
		Pose = BlendPose(BlendFromPose, StackPose, EaseAlpha(BlendType, Normalized));
		if (BlendElapsedSeconds >= BlendDurationSeconds)
		{
			bBlendActive        = false;
			BlendElapsedSeconds = BlendDurationSeconds;
		}
	}

	// ── 3) superpose every live shake, compacting the finished ones out of the list ─────────────
	FVec3 PositionalOffset{};
	float PitchRadians = 0.0f;
	float YawRadians   = 0.0f;

	std::size_t LiveShakes = 0;
	for (std::size_t Index = 0; Index < Shakes.size(); ++Index)
	{
		FShakeRuntime Shake = Shakes[Index];
		if (!(Shake.ElapsedSeconds < Shake.Desc.DurationSeconds))
		{
			continue; // finished: drop it instead of keeping a zero-amplitude entry for ever
		}

		const float Envelope = ShakeEnvelope(Shake.Desc, Shake.ElapsedSeconds);
		if (Envelope > 0.0f)
		{
			const float Frequency = std::max(Shake.Desc.FrequencyHz, 0.0f);
			const float SampleAt  = Shake.ElapsedSeconds * Frequency;
			const std::uint32_t Seed = Shake.Desc.Seed;

			PositionalOffset.X += ValueNoise(Seed + 0u, SampleAt) * Shake.Desc.AmplitudePos * Envelope;
			PositionalOffset.Y += ValueNoise(Seed + 1u, SampleAt) * Shake.Desc.AmplitudePos * Envelope;
			PositionalOffset.Z += ValueNoise(Seed + 2u, SampleAt) * Shake.Desc.AmplitudePos * Envelope;
			YawRadians += ValueNoise(Seed + 3u, SampleAt) * Shake.Desc.AmplitudePitchYaw * Envelope;
			PitchRadians += ValueNoise(Seed + 4u, SampleAt) * Shake.Desc.AmplitudePitchYaw * Envelope;
		}

		Shake.ElapsedSeconds += Dt;
		Shakes[LiveShakes] = Shake;
		++LiveShakes;
	}
	Shakes.resize(LiveShakes);

	// ── 4) apply the angular part around the eye, keeping the look distance ─────────────────────
	Pose.Position += PositionalOffset;
	if (PitchRadians != 0.0f || YawRadians != 0.0f)
	{
		const FVec3 ToTarget = Pose.Target - Pose.Position;
		const float Distance = ToTarget.Length();
		if (Distance > Maho::KMathEpsilon)
		{
			FVec3 Direction = ToTarget / Distance;
			const FVec3 Up  = Pose.Up;
			Direction       = RotateAroundAxis(Direction, Up, YawRadians);

			const FVec3 Right = Direction.Cross(Up);
			if (Right.LengthSq() > KDirectionEpsilonSq)
			{
				Direction = RotateAroundAxis(Direction, Right, PitchRadians);
			}
			Pose.Target = Pose.Position + Direction * Distance;
		}
	}

	BlendedPose = SanitizePose(Pose);
}

FCameraPose FCameraModule::GetBlendedPose() const
{
	return BlendedPose;
}

void FCameraModule::Clear()
{
	Rigs.clear();
	RigOrder.clear();
	Shakes.clear();

	BlendTargetRigId     = 0;
	BlendType            = ECameraBlendType::Linear;
	BlendElapsedSeconds  = 0.0f;
	BlendDurationSeconds = 0.0f;
	bBlendActive         = false;

	BlendFromPose = SanitizePose(FCameraPose{});
	BlendedPose   = BlendFromPose;
	NextInsertionOrder = 1;
}

// ── private helpers ─────────────────────────────────────────────────────────────────────────────

FCameraPose FCameraModule::EvaluateRigStack()
{
	RigOrder.clear();
	RigOrder.reserve(Rigs.size());
	for (std::size_t Index = 0; Index < Rigs.size(); ++Index)
	{
		RigOrder.push_back(Index);
	}
	std::stable_sort(RigOrder.begin(), RigOrder.end(),
		[this](std::size_t Lhs, std::size_t Rhs) noexcept
		{
			const std::int32_t LhsPriority = Rigs[Lhs].Desc.Priority;
			const std::int32_t RhsPriority = Rigs[Rhs].Desc.Priority;
			if (LhsPriority != RhsPriority)
			{
				return LhsPriority < RhsPriority;
			}
			return Rigs[Lhs].InsertionOrder < Rigs[Rhs].InsertionOrder;
		});

	FCameraPose Result = SanitizePose(FCameraPose{});
	bool        bSeeded = false;
	for (const std::size_t Index : RigOrder)
	{
		const FCameraRigDesc& Rig    = Rigs[Index].Desc;
		const float           Weight = std::clamp(Rig.Weight, 0.0f, 1.0f);
		if (!(Weight > 0.0f))
		{
			continue; // a zero-weight rig contributes nothing at all
		}

		if (!bSeeded)
		{
			Result  = Rig.Pose;
			bSeeded = true;
		}
		else
		{
			Result = BlendPose(Result, Rig.Pose, Weight);
		}
	}
	return SanitizePose(Result);
}

std::size_t FCameraModule::FindRigIndex(std::uint64_t RigId) const noexcept
{
	for (std::size_t Index = 0; Index < Rigs.size(); ++Index)
	{
		if (Rigs[Index].Desc.RigId == RigId)
		{
			return Index;
		}
	}
	return Rigs.size();
}

} // namespace

// No runtime dependency: the service is pose arithmetic plus a caller-supplied probe callback, so it
// installs FIRST in any batch and works in a process that never installed Log (the log macros are
// null-service safe).
static constexpr const char* KCameraDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FCameraModule, "Camera", KCameraDependencies)
