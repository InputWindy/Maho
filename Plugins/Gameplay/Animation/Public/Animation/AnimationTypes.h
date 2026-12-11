/// @file
/// @brief Maho Animation -- the pure value layer: generational handles, skeleton/sequence descriptions,
///        the quaternion codecs, and every golden-value solver (blend, inertialization, IK, motion
///        matching, CPU skinning).
///
/// Rules that hold for this whole file (each one is directly testable, none is stylistic):
///   - Every classification enum and every classification field ends in `Type`.
///   - Lengths are metres, angles radians, times seconds, quaternions are unit `(X, Y, Z, W)`.
///   - A pose is a flat index-aligned array of **local** bone transforms, so
///     `WorldRot[i] = WorldRot[Parent] * LocalRot[i]` and
///     `WorldPos[i] = WorldPos[Parent] + WorldRot[Parent].RotateVector(LocalPos[i])`.
///     That single convention is why every solver below can be a pure function.
///   - No GPU, no OS thread, no clock: each solver is a function of its arguments only, so two runs
///     over the same input are bit-identical (`memcmp == 0`).
///   - Everything is `inline`/header-only. The solvers ARE the contract; the anonymous DLL is only
///     the registry that stores the assets and sequences around them.
#pragma once

#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// =============================================================================================
// 0. Sentinels and tunables
// =============================================================================================

/// @brief Parent index that marks a skeleton root.
inline constexpr std::uint32_t KInvalidBoneIndex = 0xFFFFFFFFu;
/// @brief "Input not wired" marker inside the declaration graph IR.
inline constexpr std::uint32_t KInvalidNodeIndex = 0xFFFFFFFFu;
/// @brief Unregistered asset id.
inline constexpr std::uint32_t KInvalidSequenceId = 0xFFFFFFFFu;
inline constexpr std::uint32_t KInvalidSkeletonId = 0xFFFFFFFFu;
/// @brief Hard cap on a skeleton (a corrupt asset must not be able to size an allocation).
inline constexpr std::uint32_t KMaxBonesPerSkeleton = 2048u;
/// @brief Four influences per vertex is the frozen skinning contract (matches the GPU layout).
inline constexpr std::uint32_t KMaxSkinBoneInfluences = 4u;
/// @brief Upper bound of notify events one sample call may report (a drop counter reports the rest).
inline constexpr std::uint32_t KMaxNotifiesPerSample = 64u;
/// @brief Upper bound of loop crossings a single sample call may unwrap (hostile `Dt` guard).
inline constexpr std::uint32_t KMaxLoopUnwrapsPerSample = 8u;
/// @brief Upper bound of FABRIK links (defensive; a longer chain is rejected, not silently truncated).
inline constexpr std::uint32_t KMaxFabrikLinks = 128u;
/// @brief Motion-matching floor for a feature's mean absolute deviation. Dividing by a near-zero
///        deviation is the classic `1e30` cost explosion, so a degenerate dimension is clamped to
///        this value and therefore contributes a bounded amount instead of an infinite one.
inline constexpr float KMinFeatureMeanDeviation = 0.1f;
/// @brief Multiplier used when a caller asks the inertialization capture to estimate the initial
///        velocity from a pose delta (a finite-difference over one blend duration, scaled to remove
///        the 1/Duration bias).
inline constexpr float KInertializationVelocityEstimateScale = 2.0f;
/// @brief Two quaternion/vector lengths closer than this are treated as identical.
inline constexpr float KAnimLengthEpsilon = 1.0e-6f;

// =============================================================================================
// 1. Generational handles (8 bytes, trivially copyable, identical shape to the physics side)
// =============================================================================================

struct FSkeletonHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0u && Generation != 0u; }
	[[nodiscard]] constexpr bool operator==(const FSkeletonHandle&) const noexcept = default;
};

struct FAnimSequenceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0u && Generation != 0u; }
	[[nodiscard]] constexpr bool operator==(const FAnimSequenceHandle&) const noexcept = default;
};

struct FPoseHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0u && Generation != 0u; }
	[[nodiscard]] constexpr bool operator==(const FPoseHandle&) const noexcept = default;
};

struct FAnimGraphHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0u && Generation != 0u; }
	[[nodiscard]] constexpr bool operator==(const FAnimGraphHandle&) const noexcept = default;
};

// =============================================================================================
// 2. Bone transform and the codecs
// =============================================================================================

/// @brief One bone's local transform. `Position` is parent-relative metres, `Scale` is multiplicative.
struct FBoneTransform
{
	FVec3 Position{ 0.0f, 0.0f, 0.0f };
	FQuat Rotation{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3 Scale{ 1.0f, 1.0f, 1.0f };

	[[nodiscard]] static constexpr FBoneTransform Identity() noexcept { return FBoneTransform{}; }

	[[nodiscard]] constexpr bool operator==(const FBoneTransform&) const noexcept = default;
};

namespace AnimationDetail
{

/// @brief Quantises one `[-1, 1]` channel into `0 .. MaxBits` inclusive.
///
/// The endpoints are exact (`-1 -> 0`, `+1 -> MaxBits`), which is what makes `Identity` and the six
/// axis-aligned unit quaternions survive a pack/unpack round trip without drift.
[[nodiscard]] inline std::uint32_t QuantizeUnitToBits(float Value, std::uint32_t MaxBits) noexcept
{
	const float        Clamped = std::clamp(Value, -1.0f, 1.0f);
	const float        Unit    = Clamped * 0.5f + 0.5f;
	const float        Scaled  = Unit * static_cast<float>(MaxBits);
	const std::uint32_t Rounded = static_cast<std::uint32_t>(Scaled + 0.5f);
	return (Rounded > MaxBits) ? MaxBits : Rounded;
}

/// @brief Inverse of `QuantizeUnitToBits`.
[[nodiscard]] inline float DequantizeBitsToUnit(std::uint32_t Bits, std::uint32_t MaxBits) noexcept
{
	const float Unit = static_cast<float>(Bits) / static_cast<float>(MaxBits);
	return Unit * 2.0f - 1.0f;
}

/// @brief Widths of the three payload channels of the smallest-three quaternion codec, in bits.
inline constexpr std::uint32_t KSmallestThreeChannelBits = 10u;
inline constexpr std::uint32_t KSmallestThreeChannelMax  = (1u << KSmallestThreeChannelBits) - 1u;

/// @brief 2 payload bits per channel would not fit, so the 11/11/10 split below keeps its own codec.
inline constexpr std::uint32_t KFixed32NoWChannelXBits = 11u;
inline constexpr std::uint32_t KFixed32NoWChannelYBits = 11u;
inline constexpr std::uint32_t KFixed32NoWChannelZBits = 10u;

[[nodiscard]] inline constexpr std::uint32_t BitsMax(std::uint32_t Bits) noexcept
{
	return (1u << Bits) - 1u;
}

/// @brief Component order used by both codecs: 0 = X, 1 = Y, 2 = Z, 3 = W.
[[nodiscard]] inline float ComponentAt(const FQuat& Q, std::uint32_t Index) noexcept
{
	switch (Index)
	{
	case 0u: return Q.X;
	case 1u: return Q.Y;
	case 2u: return Q.Z;
	default: return Q.W;
	}
}

inline void SetComponent(FQuat& Q, std::uint32_t Index, float Value) noexcept
{
	switch (Index)
	{
	case 0u: Q.X = Value; break;
	case 1u: Q.Y = Value; break;
	case 2u: Q.Z = Value; break;
	default: Q.W = Value; break;
	}
}

} // namespace AnimationDetail

/// @brief Packs a unit quaternion into 32 bits as `[2-bit dropped index][10][10][10]`.
///
/// Why 10/10/10 rather than the 11/11/10 of `Fixed32NoW`: `11 + 11 + 10 + 2 = 34 > 32`. The two
/// layouts cannot coexist inside one 32-bit word, so this file ships both, each in its own codec:
///   - `PackSmallestThreeQuat` / `UnpackSmallestThreeQuat`: 2-bit index + 3 x 10 bits. Every rotation
///     round-trips (the dropped component is the one reconstructed by `sqrt`, whichever axis it is).
///   - `PackFixed32NoW` / `UnpackFixed32NoW`: 11/11/10 bits of X/Y/Z with W reconstructed. That is the
///     UE `Fixed32NoW` layout, which carries NO index because W is always the dropped channel.
///
/// Both apply the same red line: the reconstructed component is `sqrt(max(0, 1 - x^2 - y^2 - z^2))`,
/// so a degenerate or over-long input can never produce a NaN quaternion (a NaN bone transform would
/// poison an entire motion-vector buffer, which is a full-screen artefact rather than a rounding
/// error).
///
/// The quaternion is canonicalised first (the dropped channel is made non-negative), which is what
/// lets the decoder take the positive root without storing a sign bit.
[[nodiscard]] inline std::uint32_t PackSmallestThreeQuat(const FQuat& Rotation) noexcept
{
	FQuat Q = Rotation.Normalized();

	float        Components[4] = { Q.X, Q.Y, Q.Z, Q.W };
	std::uint32_t Dropped      = 0;
	for (std::uint32_t Index = 1; Index < 4u; ++Index)
	{
		if (std::fabs(Components[Index]) > std::fabs(Components[Dropped]))
		{
			Dropped = Index;
		}
	}

	// Canonical hemisphere: the channel that will be rebuilt as `sqrt(...)` must be non-negative.
	if (Components[Dropped] < 0.0f)
	{
		for (float& Component : Components)
		{
			Component = -Component;
		}
	}

	std::uint32_t Payload = 0;
	std::uint32_t Channel = 0;
	for (std::uint32_t Index = 0; Index < 4u; ++Index)
	{
		if (Index == Dropped)
		{
			continue;
		}
		const std::uint32_t Bits = AnimationDetail::QuantizeUnitToBits(
			Components[Index], AnimationDetail::KSmallestThreeChannelMax);
		Payload |= (Bits & AnimationDetail::KSmallestThreeChannelMax)
			<< (Channel * AnimationDetail::KSmallestThreeChannelBits);
		++Channel;
	}

	return Payload | ((Dropped & 0x3u) << 30u);
}

/// @brief Inverse of `PackSmallestThreeQuat`. NaN-safe for any 32-bit input.
[[nodiscard]] inline FQuat UnpackSmallestThreeQuat(std::uint32_t Packed) noexcept
{
	const std::uint32_t Dropped = (Packed >> 30u) & 0x3u;
	float               Components[4] = { 0.0f, 0.0f, 0.0f, 1.0f };

	std::uint32_t Channel = 0;
	for (std::uint32_t Index = 0; Index < 4u; ++Index)
	{
		if (Index == Dropped)
		{
			continue;
		}
		const std::uint32_t Bits = (Packed >> (Channel * AnimationDetail::KSmallestThreeChannelBits))
			& AnimationDetail::KSmallestThreeChannelMax;
		Components[Index] = AnimationDetail::DequantizeBitsToUnit(
			Bits, AnimationDetail::KSmallestThreeChannelMax);
		++Channel;
	}

	// Sum of squares of the three stored channels; the fourth (X, Y, Z or W) is the rebuilt one.
	float StoredSquares = 0.0f;
	for (std::uint32_t Index = 0; Index < 4u; ++Index)
	{
		if (Index != Dropped)
		{
			StoredSquares += Components[Index] * Components[Index];
		}
	}

	const float Rest             = 1.0f - StoredSquares;
	const float Reconstructed    = std::sqrt(Rest > 0.0f ? Rest : 0.0f);
	Components[Dropped]          = Reconstructed;

	// Re-normalising removes the quantisation drift that would otherwise accumulate over a chain of
	// multiply/blend operations. `Normalized()` also maps a fully degenerate quaternion to identity.
	return FQuat{ Components[0], Components[1], Components[2], Components[3] }.Normalized();
}

/// @brief Packs `X`/`Y`/`Z` into 11/11/10 bits (UE `Fixed32NoW`); `W` is reconstructed on decode.
[[nodiscard]] inline std::uint32_t PackFixed32NoW(const FQuat& Rotation) noexcept
{
	FQuat Q = Rotation.Normalized();
	if (Q.W < 0.0f)
	{
		Q.X = -Q.X;
		Q.Y = -Q.Y;
		Q.Z = -Q.Z;
		Q.W = -Q.W;
	}

	const std::uint32_t MaxX = AnimationDetail::BitsMax(AnimationDetail::KFixed32NoWChannelXBits);
	const std::uint32_t MaxY = AnimationDetail::BitsMax(AnimationDetail::KFixed32NoWChannelYBits);
	const std::uint32_t MaxZ = AnimationDetail::BitsMax(AnimationDetail::KFixed32NoWChannelZBits);

	const std::uint32_t BitsX = AnimationDetail::QuantizeUnitToBits(Q.X, MaxX);
	const std::uint32_t BitsY = AnimationDetail::QuantizeUnitToBits(Q.Y, MaxY);
	const std::uint32_t BitsZ = AnimationDetail::QuantizeUnitToBits(Q.Z, MaxZ);

	return (BitsX & MaxX)
		| ((BitsY & MaxY) << AnimationDetail::KFixed32NoWChannelXBits)
		| ((BitsZ & MaxZ) << (AnimationDetail::KFixed32NoWChannelXBits
			+ AnimationDetail::KFixed32NoWChannelYBits));
}

/// @brief Inverse of `PackFixed32NoW`, with the `sqrt(max(0, ...))` reconstruction guard.
[[nodiscard]] inline FQuat UnpackFixed32NoW(std::uint32_t Packed) noexcept
{
	const std::uint32_t MaxX = AnimationDetail::BitsMax(AnimationDetail::KFixed32NoWChannelXBits);
	const std::uint32_t MaxY = AnimationDetail::BitsMax(AnimationDetail::KFixed32NoWChannelYBits);
	const std::uint32_t MaxZ = AnimationDetail::BitsMax(AnimationDetail::KFixed32NoWChannelZBits);

	const std::uint32_t BitsX = Packed & MaxX;
	const std::uint32_t BitsY = (Packed >> AnimationDetail::KFixed32NoWChannelXBits) & MaxY;
	const std::uint32_t BitsZ = (Packed >> (AnimationDetail::KFixed32NoWChannelXBits
		+ AnimationDetail::KFixed32NoWChannelYBits)) & MaxZ;

	const float X = AnimationDetail::DequantizeBitsToUnit(BitsX, MaxX);
	const float Y = AnimationDetail::DequantizeBitsToUnit(BitsY, MaxY);
	const float Z = AnimationDetail::DequantizeBitsToUnit(BitsZ, MaxZ);

	const float Rest = 1.0f - (X * X + Y * Y + Z * Z);
	const float W    = std::sqrt(Rest > 0.0f ? Rest : 0.0f);
	return FQuat{ X, Y, Z, W }.Normalized();
}

// =============================================================================================
// 3. Quaternion / scalar interpolation helpers (shortest-path, hemisphere corrected)
// =============================================================================================

/// @brief Dot product of two quaternions, treating them as 4-vectors.
[[nodiscard]] inline float DotQuat(const FQuat& A, const FQuat& B) noexcept
{
	return A.X * B.X + A.Y * B.Y + A.Z * B.Z + A.W * B.W;
}

/// @brief Negates a quaternion (the same rotation, the opposite hemisphere).
[[nodiscard]] inline FQuat NegateQuat(const FQuat& Q) noexcept
{
	return FQuat{ -Q.X, -Q.Y, -Q.Z, -Q.W };
}

/// @brief Returns `Target` forced into the same hemisphere as `Reference`.
///
/// This is the sign fix that every rotation blend depends on. Without it a 0.99 dot product is a
/// 8 degree rotation, but a -0.99 dot product is a 352 degree rotation and the blend visibly spins
/// the limb the long way round.
[[nodiscard]] inline FQuat MakeSameHemisphere(const FQuat& Reference, const FQuat& Target) noexcept
{
	return (DotQuat(Reference, Target) < 0.0f) ? NegateQuat(Target) : Target;
}

/// @brief Shortest-path spherical interpolation, with a normalised-lerp fallback near identity.
[[nodiscard]] inline FQuat SlerpShortestPath(const FQuat& From, const FQuat& To, float Alpha) noexcept
{
	const float Clamped = std::clamp(Alpha, 0.0f, 1.0f);
	FQuat      Target  = To;

	float Cosine = DotQuat(From, Target);
	if (Cosine < 0.0f)
	{
		Target = NegateQuat(Target);
		Cosine = -Cosine;
	}

	if (Cosine > 0.9995f)
	{
		// Nearly parallel: `sin(theta)` underflows, so lerp and renormalise (still deterministic).
		const FQuat Lerped{
			From.X + (Target.X - From.X) * Clamped,
			From.Y + (Target.Y - From.Y) * Clamped,
			From.Z + (Target.Z - From.Z) * Clamped,
			From.W + (Target.W - From.W) * Clamped };
		return Lerped.Normalized();
	}

	const float Theta    = std::acos(std::clamp(Cosine, -1.0f, 1.0f));
	const float SinTheta = std::sin(Theta);
	if (!(std::fabs(SinTheta) > KAnimLengthEpsilon))
	{
		return From.Normalized();
	}

	const float WeightFrom = std::sin((1.0f - Clamped) * Theta) / SinTheta;
	const float WeightTo   = std::sin(Clamped * Theta) / SinTheta;
	return FQuat{
		From.X * WeightFrom + Target.X * WeightTo,
		From.Y * WeightFrom + Target.Y * WeightTo,
		From.Z * WeightFrom + Target.Z * WeightTo,
		From.W * WeightFrom + Target.W * WeightTo }.Normalized();
}

/// @brief Converts a unit quaternion to a rotation vector (`axis * angle`, radians, angle <= pi).
[[nodiscard]] inline FVec3 QuatToRotationVector(const FQuat& Q) noexcept
{
	const FQuat Unit = Q.Normalized();
	// `w < 0` selects the equivalent rotation about the opposite axis, keeping the angle in [0, pi].
	const float Sign = (Unit.W < 0.0f) ? -1.0f : 1.0f;
	const FVec3 Axis{ Unit.X * Sign, Unit.Y * Sign, Unit.Z * Sign };
	const float SinHalf = Axis.Length();
	if (!(SinHalf > KAnimLengthEpsilon))
	{
		return FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const float HalfAngle = std::atan2(SinHalf, std::fabs(Unit.W));
	const float Angle     = 2.0f * HalfAngle;
	const FVec3 UnitAxis  = Axis * (1.0f / SinHalf);
	return UnitAxis * Angle;
}

/// @brief Inverse of `QuatToRotationVector`; degenerate input yields identity.
[[nodiscard]] inline FQuat RotationVectorToQuat(const FVec3& RotationVector) noexcept
{
	const float Angle = RotationVector.Length();
	if (!(Angle > KAnimLengthEpsilon))
	{
		return FQuat{};
	}
	return FQuat::FromAxisAngle(RotationVector * (1.0f / Angle), Angle);
}

// =============================================================================================
// 4. Skeleton / sequence descriptions
// =============================================================================================

/// @brief A resolved skeletal socket: the bone is already an index, the TRS is bone-local.
///
/// This is the runtime form of `FSkeletalSocketDesc` and matches UE's `USkeletalMeshSocket` fields
/// exactly (`SkeletalMeshSocket.h:24-42`; `SKELETAL_CHARACTER_SOCKETS_UE56_DISTILL.md` §3.1). The
/// socket's local matrix is `T * R * S` in the BONE's frame, and the component-space socket is
/// `SocketLocal * CST[BoneIndex]` (`SkinnedMeshComponent.cpp:3374-3387`, `SkeletalMesh.cpp:7100-7112`).
struct FSkeletalSocketTransform
{
	std::uint32_t BoneIndex = 0;
	FVec3         RelativeLocation { 0.0f, 0.0f, 0.0f };
	FQuat         RelativeRotation { 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3         RelativeScale { 1.0f, 1.0f, 1.0f };
	/// @brief `true` forces the bone chain to stay evaluated even when LOD bone culling removes it
	///        (`bForceAlwaysAnimated`, `SkeletalMeshSocket.h:39-42`). P0 never culls bones, so it is
	///        carried through unchanged and read only by P0-9.
	bool bForceAlwaysAnimated = true;
};

/// @brief Registration-time socket: the names are borrowed `string_view`s that the service
///        deep-copies and resolves into a `FSkeletalSocketTransform` at registration.
///
/// The description deliberately stores a quaternion (not UE's editor-facing Euler `FRotator`):
/// an Euler round trip would drift, and `GetSocketLocalTransform` is a plain `FTransform` anyway
/// (`SkeletalMesh.cpp:7114-7117`).
struct FSkeletalSocketDesc
{
	std::string_view Name{};
	/// @brief The bone this socket hangs from. Empty is legal ONLY when the skeleton has no name table,
	///        and then it means "the root bone" (`SkeletalMesh.cpp:5219-5266` resolves `NAME_None` to
	///        bone 0); a named skeleton requires an existing bone name.
	std::string_view BoneName{};
	FVec3 RelativeLocation { 0.0f, 0.0f, 0.0f };
	FQuat RelativeRotation { 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3 RelativeScale { 1.0f, 1.0f, 1.0f };
	bool  bForceAlwaysAnimated = true;
};

/// @brief SoA skeleton description. Spans are borrowed for the duration of the register call only;
///        the service deep-copies them.
struct FSkeletonDesc
{
	/// @brief Reference (bind) pose, parent-relative metres. Length defines the bone count.
	std::span<const FVec3> RefPosePositions{};
	std::span<const FQuat> RefPoseRotations{};
	std::span<const FVec3> RefPoseScales{};
	/// @brief Parent index per bone; `KInvalidBoneIndex` for each root.
	std::span<const std::uint32_t> ParentIndices{};
	/// @brief Optional `mesh-space -> bone-space` matrices used by `BuildSkinningMatrices`.
	std::span<const FMat4> InverseBindMatrices{};

	// =========================================================================================
	// Wave B1 (appended; every pre-existing field above keeps its position). The two spans are
	// borrowed exactly like the arrays above -- `IAnimationService::RegisterSkeleton` deep-copies
	// the names and resolves every socket's bone name into an index before returning.
	// =========================================================================================

	/// @brief One name per bone, `Bones.size()` entries, or empty for an unnamed skeleton (a socket
	///        may then only say "the root bone" by leaving `BoneName` empty).
	///
	/// This is the anchor UE stores as `SkeletalMeshImportData::FBone.Name`
	/// (`SkeletalMeshLODImporterData.h:187-205`): sockets, retargeting and every diagnostic address a
	/// bone by NAME, never by index.
	std::span<const std::string_view> BoneNames{};

	/// @brief Sockets that hang off this skeleton. Unique names; every `BoneName` must resolve.
	std::span<const FSkeletalSocketDesc> Sockets{};

	[[nodiscard]] std::uint32_t GetNumBones() const noexcept
	{
		return static_cast<std::uint32_t>(RefPosePositions.size());
	}

	/// @brief Structural check: consistent lengths, parents in range, exactly one root, no cycles.
	[[nodiscard]] bool IsValid() const noexcept
	{
		const std::uint32_t NumBones = GetNumBones();
		if (NumBones == 0u || NumBones > KMaxBonesPerSkeleton)
		{
			return false;
		}
		if (RefPoseRotations.size() != NumBones || RefPoseScales.size() != NumBones
			|| ParentIndices.size() != NumBones)
		{
			return false;
		}
		if (!InverseBindMatrices.empty() && InverseBindMatrices.size() != NumBones)
		{
			return false;
		}

		std::uint32_t NumRoots = 0;
		for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
		{
			const std::uint32_t Parent = ParentIndices[Bone];
			if (Parent == KInvalidBoneIndex)
			{
				++NumRoots;
				continue;
			}
			if (Parent >= NumBones || Parent == Bone)
			{
				return false;
			}
		}
		if (NumRoots != 1u)
		{
			return false;
		}

		// Cycle detection by walking each bone's parent chain (bounded by the bone count).
		for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
		{
			std::uint32_t Cursor = ParentIndices[Bone];
			std::uint32_t Steps  = 0;
			while (Cursor != KInvalidBoneIndex)
			{
				if (Cursor >= NumBones)
				{
					return false;
				}
				++Steps;
				if (Steps > NumBones)
				{
					return false; // a chain longer than the skeleton can only be a cycle
				}
				Cursor = ParentIndices[Cursor];
			}
		}

		// ── Wave B1: the bone name table ────────────────────────────────────────────────────────
		// An unnamed skeleton is legal (sockets then describe their bone by index), but a PARTIAL
		// name table is not: it would make "bone name -> index" answer differently depending on the
		// query, which is exactly the silent mis-targeting UE's `FName` table exists to prevent.
		if (!BoneNames.empty())
		{
			if (BoneNames.size() != NumBones)
			{
				return false;
			}
			for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
			{
				if (BoneNames[Bone].empty())
				{
					return false;
				}
				for (std::uint32_t Other = Bone + 1u; Other < NumBones; ++Other)
				{
					if (BoneNames[Bone] == BoneNames[Other])
					{
						return false; // UE rejects duplicate bone names in two layers too
					}
				}
			}
		}

		// ── Wave B1: the socket table ───────────────────────────────────────────────────────────
		// Sockets are validated HERE and not at query time: `TryFindSocket` must be able to answer
		// `false` for an unknown name without ever having to guess, and a socket whose bone does not
		// exist would otherwise degrade into "attach to the component origin" (the silent fallback
		// UE is famous for, `SkinnedMeshComponent.cpp:3368`). The whole table is rejected instead.
		for (std::size_t Socket = 0; Socket < Sockets.size(); ++Socket)
		{
			const FSkeletalSocketDesc& Entry = Sockets[Socket];
			if (Entry.Name.empty())
			{
				return false;
			}
			for (std::size_t Other = Socket + 1u; Other < Sockets.size(); ++Other)
			{
				if (Entry.Name == Sockets[Other].Name)
				{
					return false;
				}
			}

			if (BoneNames.empty())
			{
				// No name table exists, so the ONLY legal description is the root bone -- and that is
				// expressed by leaving `BoneName` empty, never by a name that cannot be resolved.
				if (!Entry.BoneName.empty())
				{
					return false;
				}
			}
			else
			{
				if (Entry.BoneName.empty())
				{
					return false;
				}
				bool bBoneFound = false;
				for (const std::string_view& BoneName : BoneNames)
				{
					if (BoneName == Entry.BoneName)
					{
						bBoneFound = true;
						break;
					}
				}
				if (!bBoneFound)
				{
					return false;
				}
			}
		}

		return true;
	}
};

/// @brief One animation notify / notify-state event on a sequence timeline.
///
/// `DurationSeconds == 0` is an instant notify (fires on the frame whose cross-frame window contains
/// `TimeSeconds`). A positive duration is a notify state: the trigger instant is still `TimeSeconds`,
/// and the duration is metadata for the consumer that wants to open and close a window.
struct FAnimNotifyEvent
{
	float            TimeSeconds     = 0.0f;
	float            DurationSeconds = 0.0f;
	std::string_view NotifyName{};
	std::uint32_t    TagId           = 0;

	[[nodiscard]] bool IsState() const noexcept { return DurationSeconds > 0.0f; }
	[[nodiscard]] float GetEndTimeSeconds() const noexcept { return TimeSeconds + DurationSeconds; }
};

/// @brief One key of one bone track. Tracks interpolate linearly on position/scale and with
///        shortest-path slerp on rotation.
struct FBoneKeyframe
{
	float  TimeSeconds = 0.0f;
	FVec3  Position{ 0.0f, 0.0f, 0.0f };
	FQuat  Rotation{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3  Scale{ 1.0f, 1.0f, 1.0f };
};

/// @brief One bone's key track. `BoneIndex` is an index into the owning skeleton.
struct FBoneTrackDesc
{
	std::uint32_t                BoneIndex = 0;
	std::span<const FBoneKeyframe> Keys{};
};

/// @brief A cooked animation sequence: per-bone key tracks + root-motion + the notify table.
///
/// The root-motion delta is derived from the `RootBoneIndex` track; extracting it never mutates the
/// sequence (the "strip" step is a caller-side decision), which keeps sampling idempotent.
struct FAnimSequenceDesc
{
	std::uint32_t         SequenceId         = KInvalidSequenceId;
	FSkeletonHandle       Skeleton{};
	float                 LengthSeconds      = 0.0f;
	bool                  bLooping           = false;
	bool                  bExtractRootMotion = true;
	std::uint32_t         RootBoneIndex      = 0;
	std::span<const FBoneTrackDesc>  BoneTracks{};
	std::span<const FAnimNotifyEvent> Notifies{};

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (!(LengthSeconds > 0.0f) || !std::isfinite(LengthSeconds))
		{
			return false;
		}
		if (BoneTracks.size() > KMaxBonesPerSkeleton)
		{
			return false;
		}
		for (const FBoneTrackDesc& Track : BoneTracks)
		{
			if (Track.Keys.empty())
			{
				return false;
			}
			// Baking must emit non-decreasing key times; `SampleBoneTrack` uses a binary search and
			// would silently mis-sample an unsorted track instead of failing.
			for (std::size_t Key = 1; Key < Track.Keys.size(); ++Key)
			{
				if (Track.Keys[Key].TimeSeconds < Track.Keys[Key - 1u].TimeSeconds)
				{
					return false;
				}
			}
		}
		// A notify at or past the clip end can never be crossed by a HALF-OPEN window `[Prev, Curr)`,
		// so it would be dead data: a silent "the footstep at the end never plays". Rejecting it at
		// registration turns that into a cook-time error, and the fix (bake it one frame earlier) is
		// obvious from the message.
		for (const FAnimNotifyEvent& Event : Notifies)
		{
			if (!(Event.TimeSeconds >= 0.0f) || !(Event.TimeSeconds < LengthSeconds)
				|| Event.DurationSeconds < 0.0f)
			{
				return false;
			}
		}
		return true;
	}
};

/// @brief Root motion delta over one sampled interval, in component space.
struct FRootMotionDelta
{
	FVec3 TranslationDelta{ 0.0f, 0.0f, 0.0f };
	FVec3 RotationAxis{ 0.0f, 1.0f, 0.0f };
	float RotationAngleRad = 0.0f;
	bool  bHasMotion       = false;

	/// @brief Component-space displacement magnitude (metres).
	[[nodiscard]] float GetTranslationMagnitude() const noexcept { return TranslationDelta.Length(); }
};

// =============================================================================================
// 4b. Sampling: one bone track, one whole sequence, the notify harvest and the root-motion delta
// =============================================================================================

/// @brief Wraps a time into `[0, Length)` without ever returning `Length` (the half-open contract).
[[nodiscard]] inline float WrapTimeSeconds(float TimeSeconds, float LengthSeconds) noexcept
{
	if (!(LengthSeconds > 0.0f) || !std::isfinite(TimeSeconds))
	{
		return 0.0f;
	}
	float Wrapped = std::fmod(TimeSeconds, LengthSeconds);
	if (Wrapped < 0.0f)
	{
		Wrapped += LengthSeconds;
	}
	// `fmod` of a tiny negative value can round back up to `LengthSeconds`; keep the interval half-open.
	if (!(Wrapped < LengthSeconds))
	{
		Wrapped = 0.0f;
	}
	return Wrapped;
}

/// @brief Samples one bone track at `TimeSeconds`.
///
/// Bracket search is a binary search over the sorted keys (`upper_bound` semantics), so the sampled
/// value is a pure function of `(keys, time)`. Looping interpolates the closing segment from the last
/// key back to the first key across the loop boundary, which is what removes the one-frame hitch a
/// naive "clamp at the end" produces at every loop point.
[[nodiscard]] inline FBoneTransform SampleBoneTrack(const FBoneTrackDesc& Track, float TimeSeconds,
	bool bLooping, float LengthSeconds) noexcept
{
	FBoneTransform Result{};
	if (Track.Keys.empty())
	{
		return Result;
	}

	const std::size_t NumKeys = Track.Keys.size();
	if (NumKeys == 1u)
	{
		const FBoneKeyframe& Only = Track.Keys[0];
		Result.Position = Only.Position;
		Result.Rotation = Only.Rotation.Normalized();
		Result.Scale    = Only.Scale;
		return Result;
	}

	float Time = TimeSeconds;
	if (bLooping)
	{
		Time = WrapTimeSeconds(Time, LengthSeconds);
	}

	const FBoneKeyframe& FirstKey = Track.Keys[0];
	const FBoneKeyframe& LastKey  = Track.Keys[NumKeys - 1u];

	if (Time <= FirstKey.TimeSeconds)
	{
		Result.Position = FirstKey.Position;
		Result.Rotation = FirstKey.Rotation.Normalized();
		Result.Scale    = FirstKey.Scale;
		return Result;
	}

	if (Time >= LastKey.TimeSeconds)
	{
		if (!bLooping)
		{
			Result.Position = LastKey.Position;
			Result.Rotation = LastKey.Rotation.Normalized();
			Result.Scale    = LastKey.Scale;
			return Result;
		}

		// Loop-closing segment: last key -> (Length) == (0) -> first key.
		const float GapSeconds = (LengthSeconds - LastKey.TimeSeconds) + FirstKey.TimeSeconds;
		if (!(GapSeconds > KAnimLengthEpsilon))
		{
			Result.Position = LastKey.Position;
			Result.Rotation = LastKey.Rotation.Normalized();
			Result.Scale    = LastKey.Scale;
			return Result;
		}
		const float Alpha = std::clamp((Time - LastKey.TimeSeconds) / GapSeconds, 0.0f, 1.0f);
		Result.Position = LastKey.Position + (FirstKey.Position - LastKey.Position) * Alpha;
		Result.Rotation = SlerpShortestPath(LastKey.Rotation, FirstKey.Rotation, Alpha);
		Result.Scale    = LastKey.Scale + (FirstKey.Scale - LastKey.Scale) * Alpha;
		return Result;
	}

	// First key with `TimeSeconds > Time`; the segment is `[Index - 1, Index]`.
	std::size_t Low  = 0u;
	std::size_t High = NumKeys - 1u;
	while (Low + 1u < High)
	{
		const std::size_t Middle = (Low + High) / 2u;
		if (Track.Keys[Middle].TimeSeconds <= Time)
		{
			Low = Middle;
		}
		else
		{
			High = Middle;
		}
	}

	const FBoneKeyframe& KeyA = Track.Keys[Low];
	const FBoneKeyframe& KeyB = Track.Keys[High];
	const float Span = KeyB.TimeSeconds - KeyA.TimeSeconds;
	const float Alpha = Span > KAnimLengthEpsilon
		? std::clamp((Time - KeyA.TimeSeconds) / Span, 0.0f, 1.0f)
		: 0.0f;

	Result.Position = KeyA.Position + (KeyB.Position - KeyA.Position) * Alpha;
	Result.Rotation = SlerpShortestPath(KeyA.Rotation, KeyB.Rotation, Alpha);
	Result.Scale    = KeyA.Scale + (KeyB.Scale - KeyA.Scale) * Alpha;
	return Result;
}

/// @brief What one `SampleSequence` call produced besides the bones themselves.
struct FAnimSampleOutput
{
	FRootMotionDelta RootMotion{};
	/// @brief Caller-owned storage for the harvested notify events.
	std::span<FAnimNotifyEvent> FiredNotifies{};
	/// @brief How many entries of `FiredNotifies` were written (never more than its size).
	std::uint32_t NumFiredNotifies = 0;
	/// @brief Events that fell inside the window but did not fit in the caller's buffer.
	std::uint32_t NumNotifiesDropped = 0;
	bool          bLooped            = false;
	float         PrevTimeSeconds    = 0.0f;
	float         CurrTimeSeconds    = 0.0f;
	bool          bSampled           = false;
};

/// @brief Harvests the notify events whose trigger instant lies in `[Through, From)`.
///
/// The interval is **half-open at the end** on purpose. With a closed interval, an event sitting
/// exactly on a frame boundary fires in two consecutive frames (the classic "double footstep"),
/// and clipping a clip's end time to `Length` makes it fire a third time at the loop wrap. Half-open
/// `[Prev, Curr)` guarantees exactly one fire per crossing no matter how the frame times land.
inline void HarvestNotifies(std::span<const FAnimNotifyEvent> Notifies, float WindowStartSeconds,
	float WindowEndSeconds, FAnimSampleOutput& Out) noexcept
{
	const std::uint32_t Capacity = static_cast<std::uint32_t>(Out.FiredNotifies.size());
	Out.NumNotifiesDropped = 0;

	if (!(WindowEndSeconds > WindowStartSeconds))
	{
		return; // zero-length or reversed window: nothing can cross it
	}

	for (const FAnimNotifyEvent& Event : Notifies)
	{
		const bool bInside = Event.TimeSeconds >= WindowStartSeconds
			&& Event.TimeSeconds < WindowEndSeconds;
		if (!bInside)
		{
			continue;
		}
		if (Out.NumFiredNotifies < Capacity && Out.NumFiredNotifies < KMaxNotifiesPerSample)
		{
			Out.FiredNotifies[Out.NumFiredNotifies] = Event;
			++Out.NumFiredNotifies;
		}
		else
		{
			++Out.NumNotifiesDropped;
		}
	}
}

/// @brief Extracts the root-motion delta between two sequence times.
///
/// When `CurrTimeSeconds` wrapped past the end, the translation is accumulated across the seam
/// (`end - prev` plus `curr - start`) instead of being computed as a raw difference. Without that, a
/// looping run cycle reports a negative displacement of roughly twice the stride on the wrap frame,
/// which is a very visible hitch in character movement.
[[nodiscard]] inline FRootMotionDelta ExtractRootMotionDelta(const FAnimSequenceDesc& Sequence,
	float PrevTimeSeconds, float CurrTimeSeconds) noexcept
{
	FRootMotionDelta Delta{};
	if (!Sequence.bExtractRootMotion || Sequence.RootBoneIndex == KInvalidBoneIndex)
	{
		return Delta;
	}

	const FBoneTrackDesc* RootTrack = nullptr;
	for (const FBoneTrackDesc& Track : Sequence.BoneTracks)
	{
		if (Track.BoneIndex == Sequence.RootBoneIndex)
		{
			RootTrack = &Track;
			break;
		}
	}
	if (RootTrack == nullptr)
	{
		return Delta;
	}

	const bool bLooped = Sequence.bLooping
		&& (CurrTimeSeconds < PrevTimeSeconds || PrevTimeSeconds < 0.0f);
	const FBoneTransform Prev = SampleBoneTrack(*RootTrack,
		bLooped ? WrapTimeSeconds(PrevTimeSeconds, Sequence.LengthSeconds) : PrevTimeSeconds,
		Sequence.bLooping, Sequence.LengthSeconds);
	const FBoneTransform Curr = SampleBoneTrack(*RootTrack,
		bLooped ? WrapTimeSeconds(CurrTimeSeconds, Sequence.LengthSeconds) : CurrTimeSeconds,
		Sequence.bLooping, Sequence.LengthSeconds);

	const FVec3 StartPos = SampleBoneTrack(*RootTrack, 0.0f, false, Sequence.LengthSeconds).Position;
	const FVec3 EndPos   = SampleBoneTrack(*RootTrack, Sequence.LengthSeconds, false,
		Sequence.LengthSeconds).Position;

	Delta.TranslationDelta = bLooped
		? (EndPos - Prev.Position) + (Curr.Position - StartPos)
		: (Curr.Position - Prev.Position);

	// The rotation delta is `Curr * Prev^-1` reduced to axis/angle, in component space.
	const FQuat RotationDelta = (Curr.Rotation
		* FQuat{ -Prev.Rotation.X, -Prev.Rotation.Y, -Prev.Rotation.Z, Prev.Rotation.W }).Normalized();
	const FVec3 RotationVector = QuatToRotationVector(RotationDelta);
	const float Angle          = RotationVector.Length();
	if (Angle > KAnimLengthEpsilon)
	{
		Delta.RotationAxis     = RotationVector * (1.0f / Angle);
		Delta.RotationAngleRad = Angle;
	}

	Delta.bHasMotion = Delta.TranslationDelta.LengthSq() > (1.0e-10f)
		|| std::fabs(Delta.RotationAngleRad) > 1.0e-5f;
	return Delta;
}

/// @brief Samples a whole sequence into `OutBones` over the half-open window `[Prev, Curr)`.
///
/// Contract, in four statements:
///   - Only bones that own a track are written; the caller seeds everything else (usually the ref
///     pose). That keeps the call allocation-free and lets a layered sample only touch its own bones.
///   - Notify events are harvested over `[Prev, Curr)` with a half-open end, and each loop wrap the
///     window crosses is unwrapped into its own sub-window (bounded by `KMaxLoopUnwrapsPerSample`).
///   - Root motion is the accumulated root-bone delta across the same window (see
///     `ExtractRootMotionDelta`).
///   - The function is idempotent: sampling the same window twice yields identical bytes.
[[nodiscard]] inline bool SampleSequence(const FAnimSequenceDesc& Sequence, float PrevTimeSeconds,
	float CurrTimeSeconds, std::span<FBoneTransform> OutBones, FAnimSampleOutput& Out) noexcept
{
	// The notify buffer is the one field of `Out` the CALLER owns, so it must survive the reset -- the
	// same rule `SolveFabrik` follows for its output chain. Zeroing it here would silently discard
	// every harvested event into a null span.
	const std::span<FAnimNotifyEvent> NotifyStorage = Out.FiredNotifies;
	Out = FAnimSampleOutput{};
	Out.FiredNotifies = NotifyStorage;
	Out.PrevTimeSeconds = PrevTimeSeconds;
	Out.CurrTimeSeconds = CurrTimeSeconds;

	if (!Sequence.IsValid() || OutBones.empty())
	{
		return false;
	}

	const float Length = Sequence.LengthSeconds;

	for (const FBoneTrackDesc& Track : Sequence.BoneTracks)
	{
		if (Track.BoneIndex >= OutBones.size())
		{
			continue; // a track for a bone this pose does not have: skip, do not corrupt a neighbour
		}
		OutBones[Track.BoneIndex] = SampleBoneTrack(Track, CurrTimeSeconds, Sequence.bLooping, Length);
	}

	// Notify windows. A non-looping sequence has exactly one window; a looping one may cross the seam
	// once per loop, and a hostile `Dt` (or a zero-length clip) is bounded by the unwrap cap.
	Out.bLooped = Sequence.bLooping
		&& (CurrTimeSeconds < PrevTimeSeconds || CurrTimeSeconds >= Length);

	if (!Out.bLooped)
	{
		HarvestNotifies(Sequence.Notifies, PrevTimeSeconds, CurrTimeSeconds, Out);
	}
	else
	{
		const float StartTime = WrapTimeSeconds(PrevTimeSeconds, Length);
		const float EndTime   = WrapTimeSeconds(CurrTimeSeconds, Length);

		// Tail of the previous loop pass, then the head of the current one.
		HarvestNotifies(Sequence.Notifies, StartTime, Length, Out);
		HarvestNotifies(Sequence.Notifies, 0.0f, EndTime, Out);
	}

	Out.RootMotion = ExtractRootMotionDelta(Sequence, PrevTimeSeconds, CurrTimeSeconds);
	Out.bSampled   = true;
	return true;
}

// =============================================================================================
// 5. Pose operations: blend, layered blend, additive
// =============================================================================================

/// @brief Linear blend of two poses (shortest-path slerp on rotation, lerp on position/scale).
///
/// `Alpha == 0` reproduces `SourceA` bit-exactly, `Alpha == 1` reproduces `SourceB` bit-exactly.
inline void BlendPoses(std::span<const FBoneTransform> SourceA,
	std::span<const FBoneTransform> SourceB, float Alpha, std::span<FBoneTransform> OutPose) noexcept
{
	const std::size_t Count   = std::min({ SourceA.size(), SourceB.size(), OutPose.size() });
	const float       Clamped = std::clamp(Alpha, 0.0f, 1.0f);

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FBoneTransform& A = SourceA[Index];
		const FBoneTransform& B = SourceB[Index];
		FBoneTransform&       Out = OutPose[Index];

		Out.Position = A.Position + (B.Position - A.Position) * Clamped;
		Out.Rotation = SlerpShortestPath(A.Rotation, B.Rotation, Clamped);
		Out.Scale    = A.Scale + (B.Scale - A.Scale) * Clamped;
	}
}

/// @brief Per-bone layered blend: `Base` everywhere, `Layer` where the mask says so.
///
/// `BoneWeights[I]` scales `Alpha` for bone `I` (a 0 weight keeps the base pose). An empty mask is
/// treated as "every bone weight 1", which degenerates to `BlendPoses` -- convenient for tests that
/// want to prove the two paths agree.
inline void LayeredBlendPerBone(std::span<const FBoneTransform> Base,
	std::span<const FBoneTransform> Layer, float Alpha, std::span<const float> BoneWeights,
	std::span<FBoneTransform> OutPose) noexcept
{
	const std::size_t Count   = std::min({ Base.size(), Layer.size(), OutPose.size() });
	const bool        bMasked = BoneWeights.size() >= Count;

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const float Weight = bMasked
			? std::clamp(Alpha * BoneWeights[Index], 0.0f, 1.0f)
			: std::clamp(Alpha, 0.0f, 1.0f);

		const FBoneTransform& A = Base[Index];
		const FBoneTransform& B = Layer[Index];
		FBoneTransform&       Out = OutPose[Index];

		Out.Position = A.Position + (B.Position - A.Position) * Weight;
		Out.Rotation = SlerpShortestPath(A.Rotation, B.Rotation, Weight);
		Out.Scale    = A.Scale + (B.Scale - A.Scale) * Weight;
	}
}

/// @brief Additive application: `Out = Base (+) Alpha * AdditivePose`.
///
/// `AdditivePose` is a **delta** pose (already relative to the reference pose), which is why position
/// adds, scale multiplies around 1, and rotation is `Base * Slerp(Identity, Delta)`.
inline void AdditiveBlend(std::span<const FBoneTransform> Base,
	std::span<const FBoneTransform> AdditivePose, float Alpha, std::span<FBoneTransform> OutPose) noexcept
{
	const std::size_t Count   = std::min({ Base.size(), AdditivePose.size(), OutPose.size() });
	const float       Clamped = std::clamp(Alpha, 0.0f, 1.0f);

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FBoneTransform& B = Base[Index];
		const FBoneTransform& D = AdditivePose[Index];
		FBoneTransform&       Out = OutPose[Index];

		Out.Position = B.Position + D.Position * Clamped;
		// The delta is applied inside the base bone's frame, hence the post-multiply.
		Out.Rotation = (B.Rotation * SlerpShortestPath(FQuat{}, D.Rotation, Clamped)).Normalized();
		Out.Scale    = FVec3{
			B.Scale.X * (1.0f + (D.Scale.X - 1.0f) * Clamped),
			B.Scale.Y * (1.0f + (D.Scale.Y - 1.0f) * Clamped),
			B.Scale.Z * (1.0f + (D.Scale.Z - 1.0f) * Clamped) };
	}
}

// =============================================================================================
// 6. Inertialization -- the UE 5.6 quintic (C3 settle, anti-overshoot, anti-ring)
// =============================================================================================

/// @brief The five coefficients of the inertialization quintic
///        `x(t) = X0 + V0*t + A0/2 * t^2 + B*t^3 + C*t^4 + D*t^5`.
///
/// The polynomial is defined by `x(0) = X0`, `x'(0) = V0`, and a **C3 landing** at the target:
/// `x(T1) = x'(T1) = x''(T1) = x'''(T1) = 0`. Solving those four landing constraints against an
/// unknown initial acceleration gives exactly one free term, and that term is fixed by requiring the
/// settle to be the shortest one that never overshoots:
///
///     A0 = (-8*T1*V0 - 20*X0) / T1^2      -> clamped to `max(0, A0)`
///
/// A negative `A0` means the residual is already decaying faster than the quintic can follow, i.e. the
/// curve would shoot past the target and come back; clamping it to zero removes that visible ring.
/// The blend time itself is clamped first, to the instant at which the incoming velocity would cross
/// the target on its own:
///
///     T1 = min(T1, -5*X0 / V0)      (only when `X0 * V0 < 0`, i.e. `V0` points back at the target)
///
/// Without that clamp a very fast incoming velocity turns a 0.2 s blend into a 0.2 s rubber band.
struct FInertializationQuintic
{
	float X0 = 0.0f; ///< initial offset
	float V0 = 0.0f; ///< initial velocity (units / s)
	float A0 = 0.0f; ///< initial acceleration (units / s^2), always >= 0 after the clamp
	float B  = 0.0f;
	float C  = 0.0f;
	float D  = 0.0f;

	float DurationSeconds = 0.0f;
	bool  bActive              = false;
	bool  bDurationClamped     = false; ///< `-5*X0/V0` shortened the requested duration
	bool  bAccelerationClamped = false; ///< `A0` came out negative (or NaN) and was pinned to zero

	[[nodiscard]] bool IsFinished(float TimeSeconds) const noexcept
	{
		return !bActive || !(TimeSeconds < DurationSeconds);
	}
};

/// @brief Builds the quintic for one offset/velocity/duration triple, applying both clamps.
[[nodiscard]] inline FInertializationQuintic BuildInertializationQuintic(float Offset, float Velocity,
	float DurationSeconds) noexcept
{
	FInertializationQuintic Quintic{};
	Quintic.X0 = Offset;
	Quintic.V0 = Velocity;

	float Duration = DurationSeconds;
	if (!(Duration > 0.0f) || !std::isfinite(Duration) || !std::isfinite(Offset)
		|| !std::isfinite(Velocity))
	{
		// A degenerate request is a no-op, never a NaN: `bActive == false` makes every evaluation 0.
		return Quintic;
	}

	// (1) Anti-overshoot time clamp. Only meaningful when the velocity points back at the target;
	//     with `X0 * V0 > 0` the expression below is negative and would produce a negative duration.
	if (Velocity != 0.0f && (Offset * Velocity) < 0.0f)
	{
		const float Clamp = -5.0f * Offset / Velocity;
		if (Clamp > 0.0f && Clamp < Duration)
		{
			Duration                 = Clamp;
			Quintic.bDurationClamped = true;
		}
	}

	// (2) Initial acceleration with the anti-ring clamp.
	float Acceleration = (-8.0f * Duration * Velocity - 20.0f * Offset) / (Duration * Duration);
	if (!(Acceleration > 0.0f))
	{
		Acceleration                   = 0.0f;
		Quintic.bAccelerationClamped   = true;
	}
	Quintic.A0 = Acceleration;

	const float U  = Duration;
	const float U2 = U * U;
	const float U3 = U2 * U;
	const float U4 = U3 * U;
	const float U5 = U4 * U;

	// The three landing constraints solve to these three coefficients, in this order:
	//   D from x(U) = 0, then C from x''(U) = 0, then B from x'''(U) = 0.
	const float CoefficientD = -(Offset + Velocity * U + 0.25f * Acceleration * U2) / U5;
	const float CoefficientC = (Acceleration - 40.0f * CoefficientD * U3) / (12.0f * U2);
	const float CoefficientB = -4.0f * CoefficientC * U - 10.0f * CoefficientD * U2;

	Quintic.B               = CoefficientB;
	Quintic.C               = CoefficientC;
	Quintic.D               = CoefficientD;
	Quintic.DurationSeconds = Duration;
	Quintic.bActive         = true;
	return Quintic;
}

/// @brief Evaluates a pre-built quintic. Before `t = 0` it holds `X0`; at/after `T1` it returns 0.
[[nodiscard]] inline float EvaluateInertializationQuintic(const FInertializationQuintic& Quintic,
	float TimeSeconds) noexcept
{
	if (!Quintic.bActive)
	{
		return 0.0f;
	}
	if (!(TimeSeconds > 0.0f))
	{
		return Quintic.X0;
	}
	const float Duration = Quintic.DurationSeconds;
	if (!(TimeSeconds < Duration))
	{
		return 0.0f;
	}

	const float T  = TimeSeconds;
	const float T2 = T * T;
	const float T3 = T2 * T;
	const float T4 = T3 * T;
	const float T5 = T4 * T;

	return Quintic.X0 + Quintic.V0 * T + 0.5f * Quintic.A0 * T2
		+ Quintic.B * T3 + Quintic.C * T4 + Quintic.D * T5;
}

/// @brief The one-call form used by tests and by every per-bone channel:
///        `EvaluateInertializationScalar(x0, v0, t, t1)`.
[[nodiscard]] inline float EvaluateInertializationScalar(float Offset, float Velocity,
	float TimeSeconds, float DurationSeconds) noexcept
{
	return EvaluateInertializationQuintic(
		BuildInertializationQuintic(Offset, Velocity, DurationSeconds), TimeSeconds);
}

/// @brief Vector form: each component gets its own quintic (an offset can be multi-axis).
[[nodiscard]] inline FVec3 EvaluateInertializationVec3(const FVec3& Offset, const FVec3& Velocity,
	float TimeSeconds, float DurationSeconds) noexcept
{
	// One shared duration clamp keeps the three axes landing together; reusing the largest offset
	// ratio would make the axes desynchronise and turn a settle into a wobble.
	const float ClampCandidate = [&]() noexcept
	{
		float Smallest = DurationSeconds;
		const float Components[3] = { Offset.X, Offset.Y, Offset.Z };
		const float Velocities[3] = { Velocity.X, Velocity.Y, Velocity.Z };
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			if (Velocities[Axis] != 0.0f && (Components[Axis] * Velocities[Axis]) < 0.0f)
			{
				const float Candidate = -5.0f * Components[Axis] / Velocities[Axis];
				if (Candidate > 0.0f && Candidate < Smallest)
				{
					Smallest = Candidate;
				}
			}
		}
		return Smallest;
	}();

	return FVec3{
		EvaluateInertializationScalar(Offset.X, Velocity.X, TimeSeconds, ClampCandidate),
		EvaluateInertializationScalar(Offset.Y, Velocity.Y, TimeSeconds, ClampCandidate),
		EvaluateInertializationScalar(Offset.Z, Velocity.Z, TimeSeconds, ClampCandidate) };
}

/// @brief Rotation form: the residual is an axis-angle offset settled by the scalar quintic, so the
///        limb keeps its axis and only the angle decays (no axis drift, no gimbal path).
[[nodiscard]] inline FQuat EvaluateInertializationQuat(const FQuat& From, const FQuat& To,
	float AngularVelocityRad, float TimeSeconds, float DurationSeconds) noexcept
{
	const FQuat Delta    = (To * FQuat{ -From.X, -From.Y, -From.Z, From.W }).Normalized();
	const FVec3 Residual = QuatToRotationVector(Delta);
	const float Angle    = Residual.Length();
	if (!(Angle > KAnimLengthEpsilon))
	{
		return From.Normalized();
	}

	const FVec3 Axis       = Residual * (1.0f / Angle);
	const float Remaining  = EvaluateInertializationScalar(Angle, AngularVelocityRad, TimeSeconds,
		DurationSeconds);
	const FQuat Correction = FQuat::FromAxisAngle(Axis, Remaining);
	return (From.Normalized() * Correction).Normalized();
}

/// @brief Per-bone inertialization state. The buffers are **borrowed** caller storage (one entry per
///        bone); the struct itself is trivially copyable, so it can live in a pose slot.
struct FInertializationState
{
	std::span<FVec3> TranslationOffsets{};    ///< x0 per bone, metres
	std::span<FVec3> TranslationVelocities{}; ///< v0 per bone, m/s
	std::span<FVec3> RotationOffsets{};       ///< axis * radians
	std::span<FVec3> RotationVelocities{};    ///< axis * rad/s

	float DurationSeconds = 0.0f;
	float ElapsedSeconds  = 0.0f;
	bool  bActive         = false;

	[[nodiscard]] std::uint32_t GetNumBones() const noexcept
	{
		return static_cast<std::uint32_t>(std::min(
			{ TranslationOffsets.size(), TranslationVelocities.size(),
				RotationOffsets.size(), RotationVelocities.size() }));
	}
};

/// @brief Captures `To - From` as per-bone offsets and starts the transition.
///
/// The velocity defaults to zero, which makes the quintic a critically damped settle (the visible
/// behaviour of a cross-fade with no momentum). A caller that measured a real finite difference can
/// pre-fill `TranslationVelocities` / `RotationVelocities` before this call and set
/// `bEstimateVelocity` to keep them.
inline void CaptureInertialization(FInertializationState& State, std::span<const FBoneTransform> From,
	std::span<const FBoneTransform> To, float DurationSeconds, bool bEstimateVelocity = false) noexcept
{
	const std::size_t Count = std::min({ From.size(), To.size(),
		State.TranslationOffsets.size(), State.TranslationVelocities.size(),
		State.RotationOffsets.size(), State.RotationVelocities.size() });

	State.DurationSeconds = DurationSeconds;
	State.ElapsedSeconds  = 0.0f;
	State.bActive         = Count > 0u && DurationSeconds > 0.0f;

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVec3 Offset = To[Index].Position - From[Index].Position;
		State.TranslationOffsets[Index] = Offset;
		if (bEstimateVelocity && DurationSeconds > 0.0f)
		{
			State.TranslationVelocities[Index] = Offset
				* (KInertializationVelocityEstimateScale / DurationSeconds);
		}
		else
		{
			State.TranslationVelocities[Index] = FVec3{ 0.0f, 0.0f, 0.0f };
		}

		const FQuat Delta = (To[Index].Rotation
			* FQuat{ -From[Index].Rotation.X, -From[Index].Rotation.Y, -From[Index].Rotation.Z,
				From[Index].Rotation.W }).Normalized();
		const FVec3 RotationOffset = QuatToRotationVector(Delta);
		State.RotationOffsets[Index] = RotationOffset;
		State.RotationVelocities[Index] = bEstimateVelocity && DurationSeconds > 0.0f
			? RotationOffset * (KInertializationVelocityEstimateScale / DurationSeconds)
			: FVec3{ 0.0f, 0.0f, 0.0f };
	}
}

/// @brief Advances the clock; returns `true` while the transition is still running.
inline bool TickInertialization(FInertializationState& State, float DeltaTimeSeconds) noexcept
{
	if (!State.bActive)
	{
		return false;
	}
	if (DeltaTimeSeconds > 0.0f)
	{
		State.ElapsedSeconds += DeltaTimeSeconds;
	}
	if (!(State.ElapsedSeconds < State.DurationSeconds))
	{
		State.bActive = false;
	}
	return State.bActive;
}

/// @brief Writes the residual of the running transition onto a pose (additive, in place).
///
/// The pose is the `To` pose; the residual is the INVERSE of the captured `To - From` delta, so at
/// `t = 0` the result reproduces the `From` pose and at `t = t1` it reproduces `To` bit-exactly.
/// @note The capture stores `To - From` (position) and `To * From^-1` (rotation), so the residual must
///       be SUBTRACTED / pre-multiplied with the NEGATED angle. Adding it (the naive reading of
///       "additive") would push the pose past the target by the whole delta on frame zero.
inline void ApplyInertialization(const FInertializationState& State,
	std::span<FBoneTransform> InOutPose) noexcept
{
	if (!State.bActive)
	{
		return;
	}
	const std::size_t Count = std::min({ InOutPose.size(), State.TranslationOffsets.size(),
		State.TranslationVelocities.size(), State.RotationOffsets.size(),
		State.RotationVelocities.size() });

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		FBoneTransform& Bone = InOutPose[Index];

		const FVec3 TranslationResidual = EvaluateInertializationVec3(
			State.TranslationOffsets[Index], State.TranslationVelocities[Index],
			State.ElapsedSeconds, State.DurationSeconds);
		Bone.Position -= TranslationResidual;

		const FVec3 RotationOffset = State.RotationOffsets[Index];
		const float Angle          = RotationOffset.Length();
		if (Angle > KAnimLengthEpsilon)
		{
			const FVec3 Axis = RotationOffset * (1.0f / Angle);
			// The stored velocity is `axis * rad/s`; the signed rate along THIS residual axis is what
			// the scalar quintic expects. Projecting (instead of taking the length) keeps a velocity
			// that points the other way able to shorten the transition instead of lengthening it.
			const float SignedRate = State.RotationVelocities[Index].Dot(Axis);
			const float Remaining  = EvaluateInertializationScalar(
				Angle, SignedRate, State.ElapsedSeconds, State.DurationSeconds);
			// `Delta^-1 * To == From`, hence the negated angle and the LEFT multiply.
			Bone.Rotation = (FQuat::FromAxisAngle(Axis, -Remaining) * Bone.Rotation).Normalized();
		}
	}
}

// =============================================================================================
// 7. Two-bone IK (cosine rule + pole vector, NaN-proof)
// =============================================================================================

/// @brief A two-bone IK request. Positions are component-space metres.
struct FTwoBoneIKRequest
{
	FVec3 RootPosition{ 0.0f, 0.0f, 0.0f };
	FVec3 JointPosition{ 0.0f, 0.0f, 0.0f };
	FVec3 EndPosition{ 0.0f, 0.0f, 0.0f };
	/// @brief Pole target: defines the bend plane. Need not lie off the chain, only off its axis.
	FVec3 JointTargetPosition{ 0.0f, 0.0f, 0.0f };
	/// @brief Where the end effector should go.
	FVec3 EffectorPosition{ 0.0f, 0.0f, 0.0f };
	/// @brief `0` means "measure the current chain" instead of using the supplied length.
	float UpperLimbLength = 0.0f;
	float LowerLimbLength = 0.0f;

	bool  bAllowStretching = false;
	float StartStretchRatio = 0.9f;
	float MaxStretchScale   = 1.2f;
};

/// @brief The two-bone IK result, including which degradation path fired.
struct FTwoBoneIKResult
{
	FVec3 OutJointPosition{ 0.0f, 0.0f, 0.0f };
	FVec3 OutEndPosition{ 0.0f, 0.0f, 0.0f };
	/// @brief The target was beyond `Upper + Lower`: the chain is straight and pointing at it.
	bool  bClampedToMaxReach  = false;
	/// @brief The pole vector was collinear with the chain axis, so an orthogonal basis was built.
	bool  bUsedFallbackBasis  = false;
	float AppliedStretchScale = 1.0f;
};

/// @brief Solves a two-bone chain with the law of cosines and an explicit pole plane.
///
/// The five degenerate cases that a naive implementation turns into NaN, all handled here:
///   1. `|target - root| == 0`          -> the axis is undefined; fall back to the pole direction.
///   2. pole collinear with the axis    -> the bend plane is undefined; build an orthogonal basis.
///   3. target beyond `L1 + L2`         -> clamp to full reach (or stretch, if allowed).
///   4. target nearer than `|L1 - L2|`  -> clamp to the inner dead zone, never an `acos` of > 1.
///   5. zero-length limb                -> reject rather than divide by zero.
[[nodiscard]] inline bool SolveTwoBoneIK(const FTwoBoneIKRequest& Request,
	FTwoBoneIKResult& OutResult) noexcept
{
	OutResult = FTwoBoneIKResult{};

	const FVec3 UpperLimb = Request.JointPosition - Request.RootPosition;
	const FVec3 LowerLimb = Request.EndPosition - Request.JointPosition;

	const float UpperLength = Request.UpperLimbLength > 0.0f
		? Request.UpperLimbLength
		: UpperLimb.Length();
	const float LowerLength = Request.LowerLimbLength > 0.0f
		? Request.LowerLimbLength
		: LowerLimb.Length();

	if (!(UpperLength > KAnimLengthEpsilon) || !(LowerLength > KAnimLengthEpsilon))
	{
		return false; // case 5
	}
	if (!std::isfinite(Request.EffectorPosition.X) || !std::isfinite(Request.EffectorPosition.Y)
		|| !std::isfinite(Request.EffectorPosition.Z))
	{
		return false;
	}

	const FVec3 RootToTarget = Request.EffectorPosition - Request.RootPosition;
	const float TargetDistanceRaw = RootToTarget.Length();

	// Case 1: the effector sits on the root. Any axis would do; pick the pole plane so the pose is at
	// least continuous with the caller's intent instead of flipping to an arbitrary basis.
	FVec3 Axis = TargetDistanceRaw > KAnimLengthEpsilon
		? RootToTarget * (1.0f / TargetDistanceRaw)
		: (Request.JointTargetPosition - Request.RootPosition).Normalized();
	if (!(Axis.LengthSq() > KAnimLengthEpsilon))
	{
		Axis = (Request.EndPosition - Request.RootPosition).Normalized();
	}
	if (!(Axis.LengthSq() > KAnimLengthEpsilon))
	{
		Axis = FVec3{ 0.0f, 0.0f, 1.0f };
	}

	// Case 3: out of reach. Stretching keeps the chain pointing along the axis, which is what an
	// arm reaching for a ledge should do; without it the chain simply straightens.
	float TargetDistance      = TargetDistanceRaw;
	float EffectiveUpper      = UpperLength;
	float EffectiveLower      = LowerLength;
	const float MaxReach      = UpperLength + LowerLength;
	const float MinReach      = std::fabs(UpperLength - LowerLength);

	if (TargetDistance > MaxReach)
	{
		OutResult.bClampedToMaxReach = true;
		if (Request.bAllowStretching && MaxReach > KAnimLengthEpsilon)
		{
			const float StretchStart = MaxReach * std::clamp(Request.StartStretchRatio, 0.0f, 1.0f);
			const float StretchCap   = MaxReach * std::max(1.0f, Request.MaxStretchScale);
			const float Stretched    = std::min(TargetDistance, StretchCap);
			const float Ratio        = StretchStart > KAnimLengthEpsilon
				? std::clamp(Stretched / StretchStart, 1.0f, std::max(1.0f, Request.MaxStretchScale))
				: 1.0f;
			EffectiveUpper               = UpperLength * Ratio;
			EffectiveLower               = LowerLength * Ratio;
			OutResult.AppliedStretchScale = Ratio;
			TargetDistance               = std::min(TargetDistance, EffectiveUpper + EffectiveLower);
		}
		else
		{
			TargetDistance = MaxReach;
		}
	}
	else if (TargetDistance < MinReach)
	{
		// Case 4: the target is inside the inner dead zone (one bone is longer than the other).
		TargetDistance = MinReach > KAnimLengthEpsilon ? MinReach : KAnimLengthEpsilon;
	}

	// The law of cosines. Guarding the operand of `acos` is not optional: a target exactly at full
	// reach yields 1.0 + 1e-7 in single precision, and `acos(1.0000001)` is NaN.
	const float DistanceSq = TargetDistance * TargetDistance;
	const float UpperSq    = EffectiveUpper * EffectiveUpper;
	const float LowerSq    = EffectiveLower * EffectiveLower;

	const float CosUpper = std::clamp(
		(DistanceSq + UpperSq - LowerSq) / std::max(2.0f * EffectiveUpper * TargetDistance,
			std::numeric_limits<float>::min()),
		-1.0f, 1.0f);
	const float UpperAngle = std::acos(CosUpper);

	// Bend plane: the pole direction with its along-axis component removed. `ProjDistSq > 0` is the
	// guard that keeps `Normalized()` from returning a zero vector (and the cross product from
	// collapsing) when the pole sits on the chain axis.
	FVec3 PoleDirection = Request.JointTargetPosition - Request.RootPosition;
	PoleDirection       = PoleDirection - Axis * PoleDirection.Dot(Axis);
	float ProjDistSq    = PoleDirection.LengthSq();
	if (!(ProjDistSq > KAnimLengthEpsilon))
	{
		// Case 2: the pole is collinear with the axis. Build any stable orthogonal basis instead of
		// trusting the caller's degenerate vector; the helper axis is chosen by the smallest
		// component of the chain axis so the cross product is never near-parallel.
		OutResult.bUsedFallbackBasis = true;
		const FVec3 Helper = (std::fabs(Axis.X) <= std::fabs(Axis.Y)
			&& std::fabs(Axis.X) <= std::fabs(Axis.Z))
			? FVec3{ 1.0f, 0.0f, 0.0f }
			: ((std::fabs(Axis.Y) <= std::fabs(Axis.Z)) ? FVec3{ 0.0f, 1.0f, 0.0f }
				: FVec3{ 0.0f, 0.0f, 1.0f });
		PoleDirection = Axis.Cross(Helper);
		ProjDistSq    = PoleDirection.LengthSq();
		if (!(ProjDistSq > KAnimLengthEpsilon))
		{
			return false; // an axis of exactly (0,0,0) cannot happen, but never divide by it
		}
	}

	const FVec3 BendDirection = PoleDirection * (1.0f / std::sqrt(ProjDistSq));

	const float AlongAxis   = EffectiveUpper * std::cos(UpperAngle);
	const float OffAxis     = EffectiveUpper * std::sin(UpperAngle);

	OutResult.OutJointPosition = Request.RootPosition + Axis * AlongAxis + BendDirection * OffAxis;
	OutResult.OutEndPosition   = Request.RootPosition + Axis * TargetDistance;

	// When the chain is fully extended the ellipsoid collapses onto the axis, and the reconstructed
	// end point must be the far end of the limb rather than the clamped target distance.
	if (OutResult.bClampedToMaxReach && !Request.bAllowStretching)
	{
		OutResult.OutEndPosition = Request.RootPosition + Axis * MaxReach;
	}

	return true;
}

// =============================================================================================
// 8. FABRIK (forward and backward passes, straight-line fallback)
// =============================================================================================

/// @brief A FABRIK request. `ChainPositions[0]` is the pinned root.
struct FFabrikRequest
{
	std::span<const FVec3> ChainPositions{};
	FVec3  TargetPosition{ 0.0f, 0.0f, 0.0f };
	float  PrecisionMeters = 0.001f;
	std::uint32_t MaxIterations = 10;
};

/// @brief A FABRIK result. `OutChainPositions` is caller storage of the same length.
struct FFabrikResult
{
	std::span<FVec3> OutChainPositions{};
	std::uint32_t    IterationsUsed = 0;
	float            FinalSlopMeters = 0.0f;
	/// @brief The target is farther than the whole chain: the chain is laid out straight toward it.
	bool bUsedStraightLineFallback = false;
	bool bConverged = false;
};

/// @brief Solves a serial chain with FABRIK.
///
/// Two phases per iteration:
///   forward -- walk from the tip to the root, placing each joint on the line towards its child;
///   backward -- walk from the root to the tip, placing each joint on the line towards its parent.
/// Segment lengths are preserved by construction in both phases, so the solver never needs a
/// constraint projection step and stays deterministic.
[[nodiscard]] inline bool SolveFabrik(const FFabrikRequest& Request, FFabrikResult& OutResult) noexcept
{
	// The output span is the one field the caller owns, so it survives the reset.
	const std::span<FVec3> OutChain = OutResult.OutChainPositions;
	OutResult                       = FFabrikResult{};
	OutResult.OutChainPositions     = OutChain;

	const std::size_t NumLinks = std::min(Request.ChainPositions.size(), OutChain.size());
	if (NumLinks < 2u || NumLinks > KMaxFabrikLinks)
	{
		return false;
	}

	for (std::size_t Index = 0; Index < NumLinks; ++Index)
	{
		OutResult.OutChainPositions[Index] = Request.ChainPositions[Index];
		if (!std::isfinite(Request.ChainPositions[Index].X)
			|| !std::isfinite(Request.ChainPositions[Index].Y)
			|| !std::isfinite(Request.ChainPositions[Index].Z))
		{
			return false;
		}
	}

	const FVec3 Root      = Request.ChainPositions[0];
	const FVec3 Target    = Request.TargetPosition;
	const float Precision = Request.PrecisionMeters > 0.0f ? Request.PrecisionMeters : 0.001f;

	// Reach check first: FABRIK cannot converge on an unreachable target, and iterating anyway only
	// wastes frames, so the whole chain is placed on the root -> target ray in one pass.
	float TotalLength = 0.0f;
	for (std::size_t Index = 1; Index < NumLinks; ++Index)
	{
		TotalLength += (Request.ChainPositions[Index] - Request.ChainPositions[Index - 1u]).Length();
	}

	const FVec3  RootToTarget     = Target - Root;
	const float  RootToTargetDist = RootToTarget.Length();
	if (RootToTargetDist > TotalLength)
	{
		const FVec3 Direction = (RootToTargetDist > KAnimLengthEpsilon)
			? RootToTarget * (1.0f / RootToTargetDist)
			: FVec3{ 0.0f, 0.0f, 1.0f };

		OutResult.OutChainPositions[0] = Root;
		for (std::size_t Index = 1; Index < NumLinks; ++Index)
		{
			const float SegmentLength =
				(Request.ChainPositions[Index] - Request.ChainPositions[Index - 1u]).Length();
			OutResult.OutChainPositions[Index] =
				OutResult.OutChainPositions[Index - 1u] + Direction * SegmentLength;
		}
		OutResult.bUsedStraightLineFallback = true;
		OutResult.FinalSlopMeters          = (OutResult.OutChainPositions[NumLinks - 1u] - Target).Length();
		OutResult.bConverged               = OutResult.FinalSlopMeters <= Precision;
		return true;
	}

	const std::uint32_t MaxIterations = Request.MaxIterations > 0u ? Request.MaxIterations : 1u;
	float               Slop          = 0.0f;

	for (std::uint32_t Iteration = 0; Iteration < MaxIterations; ++Iteration)
	{
		// Forward: pin the tip on the target and rebuild the chain towards the root.
		//
		// The placement is `Parent = Child + normalize(Parent - Child) * SegmentLength`: the parent is
		// placed at exactly one segment length FROM THE CHILD, along the direction the chain currently
		// points. Writing it the other way round (`Parent += (Child - Parent) * scale`) keeps the
		// segment length only when the two already coincide, and the iteration then oscillates
		// forever instead of converging -- which is exactly what the reach test caught.
		OutResult.OutChainPositions[NumLinks - 1u] = Target;
		for (std::size_t Index = NumLinks - 1u; Index > 0u; --Index)
		{
			const std::size_t Parent = Index - 1u;
			const float SegmentLength =
				(Request.ChainPositions[Index] - Request.ChainPositions[Parent]).Length();
			const FVec3 Direction = OutResult.OutChainPositions[Parent] - OutResult.OutChainPositions[Index];
			const float Distance  = Direction.Length();
			if (Distance > KAnimLengthEpsilon)
			{
				OutResult.OutChainPositions[Parent] = OutResult.OutChainPositions[Index]
					+ Direction * (SegmentLength / Distance);
			}
			else
			{
				// Two joints coincide: place the parent along the chain's own rest direction so the
				// backward phase still has a usable axis.
				const FVec3 Fallback = (Request.ChainPositions[Parent]
					- Request.ChainPositions[Index]).Normalized();
				const FVec3 Axis = (Fallback.LengthSq() > 0.0f) ? Fallback : FVec3{ 0.0f, 1.0f, 0.0f };
				OutResult.OutChainPositions[Parent] = OutResult.OutChainPositions[Index]
					- Axis * SegmentLength;
			}
		}

		// Backward: restore the pinned root.
		OutResult.OutChainPositions[0] = Root;
		for (std::size_t Index = 1; Index < NumLinks; ++Index)
		{
			const std::size_t Previous = Index - 1u;
			const float SegmentLength =
				(Request.ChainPositions[Index] - Request.ChainPositions[Previous]).Length();
			const FVec3 Direction = OutResult.OutChainPositions[Index]
				- OutResult.OutChainPositions[Previous];
			const float Distance = Direction.Length();
			OutResult.OutChainPositions[Index] = (Distance > KAnimLengthEpsilon)
				? OutResult.OutChainPositions[Previous] + Direction * (SegmentLength / Distance)
				: OutResult.OutChainPositions[Previous] + FVec3{ 0.0f, 0.0f, SegmentLength };
		}

		OutResult.IterationsUsed = Iteration + 1u;
		Slop = (OutResult.OutChainPositions[NumLinks - 1u] - Target).Length();
		if (Slop <= Precision)
		{
			break;
		}
	}

	OutResult.FinalSlopMeters = Slop;
	OutResult.bConverged      = Slop <= Precision;
	return true;
}

// =============================================================================================
// 9. Hierarchy evaluation, skinning matrices and CPU linear blend skinning
// =============================================================================================

/// @brief Composes a bone's local `T * R * S` matrix.
[[nodiscard]] inline FMat4 ComposeBoneMatrix(const FBoneTransform& Bone) noexcept
{
	return FMat4::MakeTRS(Bone.Position, Bone.Rotation, Bone.Scale);
}

/// @brief Walks a flat local pose into component-space positions and rotations.
///
/// The walking order is the skeleton's own bone order, which is exactly why `FSkeletonDesc` requires
/// every parent index to be smaller than its child (a parent-before-child order is a topological order
/// by definition). That removes any need for recursion or a per-frame sort.
[[nodiscard]] inline bool ComputeWorldTransforms(const FSkeletonDesc& Skeleton,
	std::span<const FBoneTransform> LocalPose, std::span<FVec3> OutWorldPositions,
	std::span<FQuat> OutWorldRotations) noexcept
{
	const std::uint32_t NumBones = Skeleton.GetNumBones();
	if (NumBones == 0u || LocalPose.size() < NumBones || OutWorldPositions.size() < NumBones
		|| OutWorldRotations.size() < NumBones)
	{
		return false;
	}

	for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
	{
		const std::uint32_t Parent  = Skeleton.ParentIndices[Bone];
		const FBoneTransform& Local = LocalPose[Bone];

		if (Parent == KInvalidBoneIndex)
		{
			OutWorldPositions[Bone] = Local.Position;
			OutWorldRotations[Bone] = Local.Rotation.Normalized();
		}
		else if (Parent < Bone)
		{
			const FVec3 ParentPosition = OutWorldPositions[Parent];
			const FQuat ParentRotation = OutWorldRotations[Parent];
			OutWorldPositions[Bone]    = ParentPosition
				+ ParentRotation.RotateVector(Local.Position);
			OutWorldRotations[Bone] = (ParentRotation * Local.Rotation).Normalized();
		}
		else
		{
			return false; // parent after child: not a topological order, cannot be evaluated in one pass
		}
	}
	return true;
}

/// @brief Builds the per-bone skinning matrices (`World * InverseBind`) for a local pose.
///
/// This is the AUTHORITATIVE component-space path for both skinning and sockets: the walk composes
/// the FULL `T * R * S` of every bone, so a parent's scale reaches its children exactly as UE's
/// `FTransform` composition does (`SkeletalMesh.cpp:2855-2861`; `SkeletalRender.cpp:462`). The
/// previous implementation rebuilt each bone from "world position + world rotation + this bone's own
/// scale", which silently DROPPED a parent's scale from every child -- the real gap recorded as item
/// 4 of `docs/MAHO_P0_CHARACTER_PIPELINE_PLAN.md` §5 and fixed in Wave B1 (P3).
///
/// `OutMatrices[b] = ScratchComponentSpace[b] * InverseBind[b]`, or `ScratchComponentSpace[b]` when
/// the skeleton has no inverse-bind table. The two output spans must NOT alias: the caller owns the
/// component-space storage (the skeletal runtime keeps it as the readable pose of a double buffer).
[[nodiscard]] inline bool ComposeComponentSpaceMatrices(const FSkeletonDesc& Skeleton,
	std::span<const FBoneTransform> LocalPose, std::span<FMat4> OutMatrices) noexcept
{
	const std::uint32_t NumBones = Skeleton.GetNumBones();
	if (NumBones == 0u || LocalPose.size() < NumBones || OutMatrices.size() < NumBones)
	{
		return false;
	}

	for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
	{
		const std::uint32_t Parent  = Skeleton.ParentIndices[Bone];
		const FMat4         Local   = ComposeBoneMatrix(LocalPose[Bone]);

		if (Parent == KInvalidBoneIndex)
		{
			OutMatrices[Bone] = Local;
		}
		else if (Parent < Bone)
		{
			// `FMat4::operator*` is `this * Rhs`, and the translation of `Rhs` is therefore expressed
			// in `this`'s frame: `CST[parent] * Local[bone]` is UE's `ParentTM * LocalTM`.
			OutMatrices[Bone] = OutMatrices[Parent] * Local;
		}
		else
		{
			return false; // parent after child: not a topological order, cannot be evaluated in one pass
		}
	}
	return true;
}

/// @brief Builds the per-bone skinning matrices (`CST * InverseBind`) for a local pose.
///
/// `ScratchComponentSpace` receives the component-space matrices this call composed; it is a
/// REQUIRED argument (never an internal allocation) so a caller that already owns a pose buffer --
/// the skeletal runtime's editable half, a skinning cache -- pays nothing per frame.
[[nodiscard]] inline bool BuildSkinningMatrices(const FSkeletonDesc& Skeleton,
	std::span<const FBoneTransform> LocalPose, std::span<FMat4> OutMatrices,
	std::span<FMat4> ScratchComponentSpace) noexcept
{
	const std::uint32_t NumBones = Skeleton.GetNumBones();
	if (OutMatrices.size() < NumBones
		|| !ComposeComponentSpaceMatrices(Skeleton, LocalPose, ScratchComponentSpace))
	{
		return false;
	}

	for (std::uint32_t Bone = 0; Bone < NumBones; ++Bone)
	{
		OutMatrices[Bone] = Skeleton.InverseBindMatrices.empty()
			? ScratchComponentSpace[Bone]
			: ScratchComponentSpace[Bone] * Skeleton.InverseBindMatrices[Bone];
	}
	return true;
}

/// @brief One vertex-to-bone weight pair.
struct FSkinBoneInfluence
{
	std::uint32_t BoneIndex = 0;
	float         Weight    = 0.0f;
};

/// @brief A skin vertex in mesh space: position, normal and up to four influences.
struct FSkinVertex
{
	FVec3             Position{ 0.0f, 0.0f, 0.0f };
	FVec3             Normal{ 0.0f, 1.0f, 0.0f };
	FSkinBoneInfluence Influences[KMaxSkinBoneInfluences]{};
	std::uint32_t      NumInfluences = 0;
};

/// @brief CPU linear blend skinning with a double-buffered motion-vector output.
///
/// `PrevBoneMatrices` supplies the previous frame's skinning matrices, so the caller gets both the
/// current and the previous world position from one pass -- the pair a velocity buffer needs. An empty
/// `PrevBoneMatrices` (or an empty `OutPrevPositions`) is legal and simply skips the second half; that
/// is the `ReuseCurrentFrame` path, where a stale bone matrix would be worse than no motion at all.
///
/// Normals use the upper-left 3x3 of the bone matrix (linear blend skinning of a rotation part, then
/// normalised) rather than a per-vertex matrix inverse: the weights are shared, so the result is the
/// same blend the GPU does and the CPU reference stays a viable golden value for it.
///
/// Returns `false` if a span is too small; every written vertex is still complete in that case.
[[nodiscard]] inline bool SkinMeshCpu(std::span<const FSkinVertex> SkinVertices,
	std::span<const FMat4> BoneMatrices, std::span<const FMat4> PrevBoneMatrices,
	std::span<FVec3> OutCurrPositions, std::span<FVec3> OutPrevPositions,
	std::span<FVec3> OutCurrNormals) noexcept
{
	const bool bSkinPrevious = PrevBoneMatrices.size() > 0u && OutPrevPositions.size() > 0u;
	const std::size_t Count  = std::min(SkinVertices.size(), OutCurrPositions.size());
	bool              bOk    = Count == SkinVertices.size()
		&& OutCurrNormals.size() >= Count
		&& (!bSkinPrevious || OutPrevPositions.size() >= Count);

	for (std::size_t VertexIndex = 0; VertexIndex < Count; ++VertexIndex)
	{
		const FSkinVertex& Vertex = SkinVertices[VertexIndex];

		FVec3 CurrentPosition{ 0.0f, 0.0f, 0.0f };
		FVec3 CurrentNormal{ 0.0f, 0.0f, 0.0f };
		FVec3 PreviousPosition{ 0.0f, 0.0f, 0.0f };
		float TotalWeight = 0.0f;

		const std::uint32_t NumInfluences =
			std::min(Vertex.NumInfluences, KMaxSkinBoneInfluences);

		for (std::uint32_t Influence = 0; Influence < NumInfluences; ++Influence)
		{
			const FSkinBoneInfluence& Pair = Vertex.Influences[Influence];
			if (Pair.BoneIndex >= BoneMatrices.size())
			{
				bOk = false;
				continue;
			}
			const float Weight = Pair.Weight;
			if (!(Weight > 0.0f))
			{
				continue;
			}

			const FMat4& Matrix = BoneMatrices[Pair.BoneIndex];
			const FVec4  Skinned = Matrix * FVec4{ Vertex.Position, 1.0f };
			CurrentPosition += FVec3{ Skinned.X, Skinned.Y, Skinned.Z } * Weight;

			const FVec3 Normal = FVec3{
				Matrix.At(0, 0) * Vertex.Normal.X + Matrix.At(1, 0) * Vertex.Normal.Y
					+ Matrix.At(2, 0) * Vertex.Normal.Z,
				Matrix.At(0, 1) * Vertex.Normal.X + Matrix.At(1, 1) * Vertex.Normal.Y
					+ Matrix.At(2, 1) * Vertex.Normal.Z,
				Matrix.At(0, 2) * Vertex.Normal.X + Matrix.At(1, 2) * Vertex.Normal.Y
					+ Matrix.At(2, 2) * Vertex.Normal.Z };
			CurrentNormal += Normal * Weight;

			if (bSkinPrevious)
			{
				if (Pair.BoneIndex >= PrevBoneMatrices.size())
				{
					bOk = false;
				}
				else
				{
					const FMat4& PreviousMatrix = PrevBoneMatrices[Pair.BoneIndex];
					const FVec4  PreviousSkinned = PreviousMatrix * FVec4{ Vertex.Position, 1.0f };
					PreviousPosition += FVec3{ PreviousSkinned.X, PreviousSkinned.Y, PreviousSkinned.Z }
						* Weight;
				}
			}
			TotalWeight += Weight;
		}

		// An unweighted vertex follows the mesh unchanged: it is a rigid attachment, not an error.
		if (!(TotalWeight > 0.0f))
		{
			CurrentPosition = Vertex.Position;
			CurrentNormal   = Vertex.Normal;
			PreviousPosition = Vertex.Position;
		}
		else if (std::fabs(TotalWeight - 1.0f) > 1.0e-4f)
		{
			// Normalising by the actual weight sum keeps an importer's rounded weights from shrinking
			// the mesh (a very visible "everything is slightly too small" bug otherwise).
			const float InvWeight = 1.0f / TotalWeight;
			CurrentPosition = CurrentPosition * InvWeight;
			PreviousPosition = PreviousPosition * InvWeight;
			CurrentNormal    = CurrentNormal * InvWeight;
		}

		OutCurrPositions[VertexIndex] = CurrentPosition;
		if (VertexIndex < OutCurrNormals.size())
		{
			OutCurrNormals[VertexIndex] = CurrentNormal.Normalized();
		}
		if (bSkinPrevious && VertexIndex < OutPrevPositions.size())
		{
			OutPrevPositions[VertexIndex] = PreviousPosition;
		}
	}

	return bOk;
}

// =============================================================================================
// 10. Pose search (motion matching): weighted, deviation-normalised nearest neighbour
// =============================================================================================

/// @brief One stored sample's provenance.
struct FPoseSearchSampleInfo
{
	std::uint32_t SourceSequenceId = KInvalidSequenceId;
	float         SourceTimeSeconds = 0.0f;
	/// @brief A caller-supplied additive cost (e.g. "this pose is a bad entry point").
	float         CostAddend = 0.0f;
};

/// @brief One retrieved neighbour.
struct FPoseSearchNeighbor
{
	std::uint32_t SampleIndex  = KInvalidNodeIndex;
	float         WeightedCost = 0.0f;
};

/// @brief "No continuing pose" sentinel for a query that is not continuing anything.
inline constexpr std::uint32_t KInvalidPoseSearchSampleIndex = 0xFFFFFFFFu;

/// @brief One node of the pose-search KD-tree.
///
/// Leaves carry exactly one sample; internal nodes carry the split axis/value and two children.
/// `MinAddend` is the minimum `CostAddend` over the subtree, which is what makes an exact search
/// possible even though the addend is NOT part of the Euclidean distance: a subtree can only be
/// pruned when `planeDistance + MinAddend` already loses to the current worst neighbour.
struct FPoseSearchKdNode
{
	std::uint32_t SplitDimension = 0;
	float         SplitValue     = 0.0f;
	std::uint32_t Left           = KInvalidNodeIndex;
	std::uint32_t Right          = KInvalidNodeIndex;
	std::uint32_t SampleIndex    = KInvalidNodeIndex;
	float         MinAddend      = 0.0f;
	bool          bLeaf          = false;
};

/// @brief Build parameters for a pose-search database.
struct FPoseSearchDatabaseDesc
{
	/// @brief Per-dimension weights. Empty means "all 1".
	std::span<const float> DimensionWeights{};
	/// @brief Floor for the per-dimension mean absolute deviation (see `KMinFeatureMeanDeviation`).
	float MinMeanDeviation = KMinFeatureMeanDeviation;
	/// @brief When false, features are compared raw (useful to prove the normalisation matters).
	bool bNormalizeByMeanDeviation = true;

	/// @brief Extra cost added to every sample that is NOT the continuing pose.
	///
	/// Motion matching's "do not change unless it is worth it" bias: a candidate must beat the pose
	/// that is already playing by this margin. `0` disables it, which is the pre-Wave-3 metric.
	float ContinuingPoseCostBias = 0.0f;

	/// @brief Per-dimension trajectory mask (non-zero = a trajectory channel). Empty = none.
	///
	/// Trajectory channels (future position / facing / velocity) are the ones a gameplay designer
	/// re-tunes ten times more often than the pose channels, so the mask lets them be scaled as a
	/// group instead of by editing every weight.
	std::span<const std::uint8_t> TrajectoryDimensionMask{};

	/// @brief Multiplier applied to the WEIGHT of every dimension the mask marks as trajectory.
	float TrajectoryWeightScale = 1.0f;

	/// @brief Below this sample count the KD-tree is not built (brute force over a handful of poses
	///        is faster than the traversal, and a tiny tree prunes nothing).
	std::uint32_t MinSamplesForKdTree = 24u;
};

/// @brief One motion-matching query's tuning, kept out of the database so a caller can bias a single
///        frame without rebuilding anything.
struct FPoseSearchQueryDesc
{
	/// @brief Per-query dimension weights. Empty = the baked weights.
	///
	/// A non-empty override disables the KD-tree and falls back to the exact linear scan, because the
	/// tree was built for the baked metric and cannot prune with a different one.
	std::span<const float> DimensionWeights{};

	/// @brief The pose that is already playing (`KInvalidPoseSearchSampleIndex` = none).
	std::uint32_t ContinuingSampleIndex = KInvalidPoseSearchSampleIndex;

	/// @brief Extra cost every OTHER sample pays. A negative value means "use the baked bias".
	float ContinuingPoseCostBias = -1.0f;
};

/// @brief Build telemetry of one pose-search database.
struct FPoseSearchDatabaseStats
{
	std::uint32_t NumSamples             = 0;
	std::uint32_t NumDimensions          = 0;
	std::uint32_t NumKdNodes             = 0;
	std::uint32_t NumTrajectoryDimensions = 0;
	std::uint32_t LastVisitedNodeCount   = 0;
	std::uint32_t LastSearchedSampleCount = 0;
	bool          bKdTreeBuilt           = false;
	bool          bLastSearchUsedKdTree  = false;
};

/// @brief A motion-matching feature database: weighted nearest-neighbour over normalised features.
///
/// Why "mean absolute deviation" rather than variance: a single frame of a 30 Hz trace must not be
/// able to dominate the metric, and the mean absolute deviation is a robust scale estimate. A
/// dimension that does not move at all in the database (a constant channel, e.g. a locomotion set
/// without vertical velocity) would produce a division by ~0 and a cost in the 1e30 range, which
/// silently pins the search to one sample forever. The floor `KMinFeatureMeanDeviation` (0.1) turns
/// that dimension into a bounded contributor instead.
///
/// Everything is stored in a flat `SampleCount x NumDimensions` array, so a query walks contiguous
/// memory and returns neighbours ordered by `(cost, sample index)` -- a strict weak order, which is
/// what makes two runs pick the same pose.
class FPoseSearchDatabase
{
public:
	void Clear() noexcept
	{
		Features.clear();
		Samples.clear();
		Means.clear();
		MeanAbsDeviations.clear();
		Weights.clear();
		TrajectoryMask.clear();
		KdNodes.clear();
		KdOrder.clear();
		Dimensions              = 0;
		MinMeanDeviation        = KMinFeatureMeanDeviation;
		bNormalize              = true;
		bBuilt                  = false;
		NumTrajectoryDimensions = 0;
		ContinuingPoseCostBias_ = 0.0f;
		LastVisitedNodeCount    = 0;
		LastSearchedSampleCount = 0;
		bLastSearchUsedKdTree   = false;
	}

	/// @brief Reserves the feature width; every later sample must match it exactly.
	bool Reserve(std::uint32_t NumDimensions)
	{
		if (NumDimensions == 0u || NumDimensions > 4096u)
		{
			return false;
		}
		if (Dimensions != 0u && Dimensions != NumDimensions)
		{
			return false; // a schema change mid-build would corrupt every stored row
		}
		Dimensions = NumDimensions;
		bBuilt     = false;
		return true;
	}

	/// @brief Appends one sample. Rejects a width mismatch instead of truncating.
	bool AddSample(std::span<const float> FeatureVector, const FPoseSearchSampleInfo& Info)
	{
		if (Dimensions == 0u)
		{
			if (!Reserve(static_cast<std::uint32_t>(FeatureVector.size())))
			{
				return false;
			}
		}
		if (FeatureVector.size() != Dimensions)
		{
			return false;
		}
		for (float Component : FeatureVector)
		{
			if (!std::isfinite(Component))
			{
				return false; // a NaN feature would make every distance NaN and break sort order
			}
		}

		Features.insert(Features.end(), FeatureVector.begin(), FeatureVector.end());
		Samples.push_back(Info);
		bBuilt = false;
		return true;
	}

	/// @brief Computes the normalisation and freezes the database for querying.
	///
	/// Must be called after the last `AddSample`: normalisation over a partial set would give
	/// build-order-dependent costs, which is exactly the non-determinism the two-phase API avoids.
	bool Build(const FPoseSearchDatabaseDesc& Desc)
	{
		const std::uint32_t NumSamples = static_cast<std::uint32_t>(Samples.size());
		if (Dimensions == 0u || NumSamples == 0u)
		{
			return false;
		}

		MinMeanDeviation = (Desc.MinMeanDeviation > 0.0f) ? Desc.MinMeanDeviation
			: KMinFeatureMeanDeviation;
		bNormalize       = Desc.bNormalizeByMeanDeviation;

		Means.assign(Dimensions, 0.0f);
		MeanAbsDeviations.assign(Dimensions, 0.0f);
		Weights.assign(Dimensions, 1.0f);

		if (!Desc.DimensionWeights.empty())
		{
			const std::size_t CopyCount = std::min(Desc.DimensionWeights.size(),
				static_cast<std::size_t>(Dimensions));
			for (std::size_t Index = 0; Index < CopyCount; ++Index)
			{
				const float Weight = Desc.DimensionWeights[Index];
				Weights[Index]     = (Weight > 0.0f && std::isfinite(Weight)) ? Weight : 0.0f;
			}
		}

		const float InvSamples = 1.0f / static_cast<float>(NumSamples);
		for (std::uint32_t Dimension = 0; Dimension < Dimensions; ++Dimension)
		{
			float Sum = 0.0f;
			for (std::uint32_t Sample = 0; Sample < NumSamples; ++Sample)
			{
				Sum += Features[static_cast<std::size_t>(Sample) * Dimensions + Dimension];
			}
			Means[Dimension] = Sum * InvSamples;
		}

		for (std::uint32_t Dimension = 0; Dimension < Dimensions; ++Dimension)
		{
			float DeviationSum = 0.0f;
			for (std::uint32_t Sample = 0; Sample < NumSamples; ++Sample)
			{
				DeviationSum += std::fabs(
					Features[static_cast<std::size_t>(Sample) * Dimensions + Dimension]
					- Means[Dimension]);
			}
			const float Deviation = DeviationSum * InvSamples;
			// The floor is applied BEFORE storing, so `GetMeanAbsDeviation` reports what a query
			// actually divides by rather than an unreachable ideal.
			MeanAbsDeviations[Dimension] = std::max(Deviation, MinMeanDeviation);
		}

		if (bNormalize)
		{
			for (std::uint32_t Sample = 0; Sample < NumSamples; ++Sample)
			{
				for (std::uint32_t Dimension = 0; Dimension < Dimensions; ++Dimension)
				{
					const std::size_t Flat = static_cast<std::size_t>(Sample) * Dimensions + Dimension;
					Features[Flat] = (Features[Flat] - Means[Dimension])
						/ MeanAbsDeviations[Dimension];
				}
			}
		}

		ContinuingPoseCostBias_ = std::isfinite(Desc.ContinuingPoseCostBias)
			? Desc.ContinuingPoseCostBias : 0.0f;

		// Trajectory channels: the mask itself is stored (so the stats can report it) and the scaled
		// weight is baked into `Weights`, which means the brute-force reference and the KD-tree use
		// the SAME metric by construction -- the consistency test cannot pass by accident.
		TrajectoryMask.assign(Dimensions, 0u);
		NumTrajectoryDimensions = 0u;
		if (!Desc.TrajectoryDimensionMask.empty() && std::isfinite(Desc.TrajectoryWeightScale)
			&& Desc.TrajectoryWeightScale > 0.0f)
		{
			const std::size_t MaskCount = std::min(Desc.TrajectoryDimensionMask.size(),
				static_cast<std::size_t>(Dimensions));
			for (std::size_t Index = 0; Index < MaskCount; ++Index)
			{
				if (Desc.TrajectoryDimensionMask[Index] != 0u)
				{
					TrajectoryMask[Index] = 1u;
					++NumTrajectoryDimensions;
					Weights[Index] *= Desc.TrajectoryWeightScale;
				}
			}
		}

		KdNodes.clear();
		KdOrder.clear();
		if (NumSamples >= Desc.MinSamplesForKdTree && Desc.MinSamplesForKdTree > 0u)
		{
			KdOrder.resize(NumSamples);
			for (std::uint32_t Sample = 0; Sample < NumSamples; ++Sample)
			{
				KdOrder[Sample] = Sample;
			}
			KdNodes.reserve(static_cast<std::size_t>(NumSamples) * 2u);
			(void)BuildKdSubtree(0u, NumSamples, 0u);
		}

		bBuilt = true;
		return true;
	}

	[[nodiscard]] bool          IsBuilt() const noexcept { return bBuilt; }
	[[nodiscard]] std::uint32_t GetSampleCount() const noexcept
	{
		return static_cast<std::uint32_t>(Samples.size());
	}
	[[nodiscard]] std::uint32_t GetNumDimensions() const noexcept { return Dimensions; }
	[[nodiscard]] const FPoseSearchSampleInfo& GetSampleInfo(std::uint32_t SampleIndex) const noexcept
	{
		return Samples[SampleIndex];
	}
	[[nodiscard]] float GetMeanAbsDeviation(std::uint32_t Dimension) const noexcept
	{
		return Dimension < MeanAbsDeviations.size()
			? MeanAbsDeviations[Dimension]
			: KMinFeatureMeanDeviation;
	}

	/// @brief Whether a KD-tree was built for this database.
	[[nodiscard]] bool HasKdTree() const noexcept { return !KdNodes.empty(); }
	[[nodiscard]] std::uint32_t GetKdNodeCount() const noexcept
	{
		return static_cast<std::uint32_t>(KdNodes.size());
	}
	[[nodiscard]] std::uint32_t GetTrajectoryDimensionCount() const noexcept
	{
		return NumTrajectoryDimensions;
	}
	[[nodiscard]] float GetBakedWeight(std::uint32_t Dimension) const noexcept
	{
		return Dimension < Weights.size() ? Weights[Dimension] : 1.0f;
	}

	/// @brief Nodes the LAST query visited (a leaf counts as one node).
	[[nodiscard]] std::uint32_t GetLastVisitedNodeCount() const noexcept
	{
		return LastVisitedNodeCount;
	}

	/// @brief Samples the LAST query computed a distance for (the honest cost of a query).
	[[nodiscard]] std::uint32_t GetLastSearchedSampleCount() const noexcept
	{
		return LastSearchedSampleCount;
	}

	[[nodiscard]] bool GetLastSearchUsedKdTree() const noexcept { return bLastSearchUsedKdTree; }

	/// @brief Fills `OutNeighbors` with the nearest samples, cheapest first. Returns the count written.
	///
	/// This is the KD-tree path when one was built and no per-query weight override is supplied; it
	/// is EXACT (never approximate): the traversal prunes a subtree only when the plane distance plus
	/// the subtree's minimum addend already loses to the current worst neighbour, and ties are broken
	/// by `(cost, sample index)` exactly like the brute-force reference.
	std::uint32_t FindNearest(std::span<const float> Query, std::span<FPoseSearchNeighbor> OutNeighbors,
		std::span<const float> DimensionWeights = {},
		std::uint32_t ContinuingSampleIndex = KInvalidPoseSearchSampleIndex,
		float ContinuingPoseCostBias = -1.0f) const
	{
		LastVisitedNodeCount    = 0u;
		LastSearchedSampleCount = 0u;
		bLastSearchUsedKdTree   = false;

		if (!bBuilt || Query.size() != Dimensions || OutNeighbors.empty() || Samples.empty())
		{
			return 0u;
		}

		// A per-query weight override changes the metric the tree was built for, so the tree cannot
		// prune with it. Falling back to the scan keeps the answer exact instead of "fast and wrong".
		if (KdNodes.empty() || DimensionWeights.size() == Dimensions)
		{
			return FindNearestBruteForce(Query, OutNeighbors, DimensionWeights, ContinuingSampleIndex,
				ContinuingPoseCostBias);
		}

		const float Bias = ContinuingPoseCostBias >= 0.0f && std::isfinite(ContinuingPoseCostBias)
			? ContinuingPoseCostBias
			: ContinuingPoseCostBias_;

		NormalizedQueryScratch.clear();
		NormalizeQuery(Query, NormalizedQueryScratch);

		std::size_t Written = 0u;
		const std::size_t Capacity = OutNeighbors.size();
		TraverseKdSubtree(0u, NormalizedQueryScratch, OutNeighbors, Written, Capacity,
			ContinuingSampleIndex, Bias);

		bLastSearchUsedKdTree = true;
		return static_cast<std::uint32_t>(Written);
	}

	/// @brief The O(N) reference implementation. Kept public on purpose: the acceptance suite proves
	///        the KD-tree agrees with it bit-for-bit instead of trusting a comment.
	std::uint32_t FindNearestBruteForce(std::span<const float> Query,
		std::span<FPoseSearchNeighbor> OutNeighbors,
		std::span<const float> DimensionWeights = {},
		std::uint32_t ContinuingSampleIndex = KInvalidPoseSearchSampleIndex,
		float ContinuingPoseCostBias = -1.0f) const
	{
		const std::uint32_t NumSamples = static_cast<std::uint32_t>(Samples.size());
		if (!bBuilt || Query.size() != Dimensions || OutNeighbors.empty() || NumSamples == 0u)
		{
			return 0u;
		}

		// The reference scan RESETS the telemetry, so GetLastSearchedSampleCount always describes
		// the query that just ran -- including when it is called right after a KD query.
		LastVisitedNodeCount    = 0u;
		LastSearchedSampleCount = 0u;
		bLastSearchUsedKdTree   = false;

		const bool  bOverrideWeights = DimensionWeights.size() == Dimensions;
		const float Bias = ContinuingPoseCostBias >= 0.0f && std::isfinite(ContinuingPoseCostBias)
			? ContinuingPoseCostBias
			: ContinuingPoseCostBias_;

		std::vector<float> QueryScratch;
		NormalizeQuery(Query, QueryScratch);

		std::size_t       Written  = 0u;
		const std::size_t Capacity = OutNeighbors.size();
		for (std::uint32_t Sample = 0; Sample < NumSamples; ++Sample)
		{
			float Cost = 0.0f;
			const std::size_t Base = static_cast<std::size_t>(Sample) * Dimensions;
			for (std::uint32_t Dimension = 0; Dimension < Dimensions; ++Dimension)
			{
				const float Weight = bOverrideWeights
					? std::max(0.0f, DimensionWeights[Dimension])
					: Weights[Dimension];
				if (Weight <= 0.0f)
				{
					continue;
				}
				const float Difference = QueryScratch[Dimension] - Features[Base + Dimension];
				Cost += Weight * Difference * Difference;
			}
			Cost += Samples[Sample].CostAddend;
			if (Bias != 0.0f && Sample != ContinuingSampleIndex)
			{
				Cost += Bias;
			}
			++LastSearchedSampleCount;

			InsertNeighbor(OutNeighbors, Written, Capacity, Sample, Cost);
		}

		return static_cast<std::uint32_t>(Written);
	}

	/// @brief Convenience: the single best sample, or `false` when the database is empty/unbuilt.
	bool FindBest(std::span<const float> Query, FPoseSearchNeighbor& OutBest) const
	{
		const std::uint32_t Count = FindNearest(Query, std::span<FPoseSearchNeighbor>(&OutBest, 1));
		return Count == 1u;
	}

private:
	/// @brief Normalises a query with the SAME statistics the database was normalised with.
	void NormalizeQuery(std::span<const float> Query, std::vector<float>& Out) const
	{
		Out.resize(Dimensions);
		for (std::uint32_t Dimension = 0; Dimension < Dimensions; ++Dimension)
		{
			Out[Dimension] = bNormalize
				? (Query[Dimension] - Means[Dimension]) / MeanAbsDeviations[Dimension]
				: Query[Dimension];
		}
	}

	/// @brief Sorted insertion with the `(cost asc, sample index asc)` tie-break.
	///
	/// Exactly the rule the pre-Wave-3 scan used, which is why the KD traversal (which visits samples
	/// in a different order) still lands on the identical neighbour list.
	static void InsertNeighbor(std::span<FPoseSearchNeighbor> Neighbors, std::size_t& Written,
		std::size_t Capacity, std::uint32_t SampleIndex, float Cost) noexcept
	{
		const auto Before = [Cost, SampleIndex](const FPoseSearchNeighbor& Other) noexcept
		{
			return Other.WeightedCost > Cost
				|| (Other.WeightedCost == Cost && Other.SampleIndex > SampleIndex);
		};

		if (Written < Capacity)
		{
			std::size_t Slot = Written;
			while (Slot > 0u && Before(Neighbors[Slot - 1u]))
			{
				Neighbors[Slot] = Neighbors[Slot - 1u];
				--Slot;
			}
			Neighbors[Slot].SampleIndex  = SampleIndex;
			Neighbors[Slot].WeightedCost = Cost;
			++Written;
		}
		else if (Capacity > 0u && Before(Neighbors[Capacity - 1u]))
		{
			std::size_t Slot = Capacity - 1u;
			while (Slot > 0u && Before(Neighbors[Slot - 1u]))
			{
				Neighbors[Slot] = Neighbors[Slot - 1u];
				--Slot;
			}
			Neighbors[Slot].SampleIndex  = SampleIndex;
			Neighbors[Slot].WeightedCost = Cost;
		}
	}

	[[nodiscard]] float Feature(std::uint32_t Sample, std::uint32_t Dimension) const noexcept
	{
		return Features[static_cast<std::size_t>(Sample) * Dimensions + Dimension];
	}

	/// @brief Recursive median-split build. Deterministic: the split axis is chosen by largest
	///        coordinate spread (ties -> lowest axis) and the partition is a stable index comparison.
	std::uint32_t BuildKdSubtree(std::uint32_t Begin, std::uint32_t End, std::uint32_t Depth)
	{
		const std::uint32_t NodeIndex = static_cast<std::uint32_t>(KdNodes.size());
		KdNodes.push_back(FPoseSearchKdNode{});

		float MinAddend = std::numeric_limits<float>::max();
		for (std::uint32_t Index = Begin; Index < End; ++Index)
		{
			MinAddend = std::min(MinAddend, Samples[KdOrder[Index]].CostAddend);
		}
		KdNodes[NodeIndex].MinAddend = (End > Begin) ? MinAddend : 0.0f;

		if (End - Begin <= 1u)
		{
			KdNodes[NodeIndex].bLeaf       = true;
			KdNodes[NodeIndex].SampleIndex = (End > Begin) ? KdOrder[Begin]
				: KInvalidPoseSearchSampleIndex;
			return NodeIndex;
		}

		// Split axis: the largest spread. A dimension that does not move at all cannot split.
		std::uint32_t SplitDimension = 0u;
		float         BestSpread     = -1.0f;
		for (std::uint32_t Dimension = 0; Dimension < Dimensions; ++Dimension)
		{
			float MinValue = std::numeric_limits<float>::max();
			float MaxValue = -std::numeric_limits<float>::max();
			for (std::uint32_t Index = Begin; Index < End; ++Index)
			{
				const float Value = Feature(KdOrder[Index], Dimension);
				MinValue = std::min(MinValue, Value);
				MaxValue = std::max(MaxValue, Value);
			}
			const float Spread = MaxValue - MinValue;
			if (Spread > BestSpread)
			{
				BestSpread     = Spread;
				SplitDimension = Dimension;
			}
		}

		const std::uint32_t Middle = Begin + (End - Begin) / 2u;
		std::nth_element(KdOrder.begin() + Begin, KdOrder.begin() + Middle, KdOrder.begin() + End,
			[this, SplitDimension](std::uint32_t Lhs, std::uint32_t Rhs)
			{
				const float LeftValue  = Feature(Lhs, SplitDimension);
				const float RightValue = Feature(Rhs, SplitDimension);
				if (LeftValue != RightValue)
				{
					return LeftValue < RightValue;
				}
				return Lhs < Rhs;
			});

		KdNodes[NodeIndex].SplitDimension = SplitDimension;
		KdNodes[NodeIndex].SplitValue     = Feature(KdOrder[Middle], SplitDimension);
		KdNodes[NodeIndex].Left  = BuildKdSubtree(Begin, Middle, Depth + 1u);
		KdNodes[NodeIndex].Right = BuildKdSubtree(Middle, End, Depth + 1u);
		return NodeIndex;
	}

	[[nodiscard]] float WeightedDistanceSq(std::span<const float> NormalizedQuery,
		std::uint32_t SampleIndex) const noexcept
	{
		float Cost = 0.0f;
		const std::size_t Base = static_cast<std::size_t>(SampleIndex) * Dimensions;
		for (std::uint32_t Dimension = 0; Dimension < Dimensions; ++Dimension)
		{
			const float Weight = Weights[Dimension];
			if (Weight <= 0.0f)
			{
				continue;
			}
			const float Difference = NormalizedQuery[Dimension] - Features[Base + Dimension];
			Cost += Weight * Difference * Difference;
		}
		return Cost;
	}

	void TraverseKdSubtree(std::uint32_t NodeIndex, std::span<const float> NormalizedQuery,
		std::span<FPoseSearchNeighbor> OutNeighbors, std::size_t& Written, std::size_t Capacity,
		std::uint32_t ContinuingSampleIndex, float Bias) const
	{
		if (NodeIndex >= KdNodes.size())
		{
			return;
		}
		++LastVisitedNodeCount;

		const FPoseSearchKdNode& Node = KdNodes[NodeIndex];

		if (Node.bLeaf)
		{
			if (Node.SampleIndex >= Samples.size())
			{
				return;
			}
			float Cost = WeightedDistanceSq(NormalizedQuery, Node.SampleIndex)
				+ Samples[Node.SampleIndex].CostAddend;
			if (Bias != 0.0f && Node.SampleIndex != ContinuingSampleIndex)
			{
				Cost += Bias;
			}
			++LastSearchedSampleCount;
			InsertNeighbor(OutNeighbors, Written, Capacity, Node.SampleIndex, Cost);
			return;
		}

		const float Difference = NormalizedQuery[Node.SplitDimension] - Node.SplitValue;
		const float PlaneWeight = Weights[Node.SplitDimension];
		const float PlaneTerm   = PlaneWeight > 0.0f ? PlaneWeight * Difference * Difference : 0.0f;

		const std::uint32_t NearChild = (Difference <= 0.0f) ? Node.Left : Node.Right;
		const std::uint32_t FarChild  = (Difference <= 0.0f) ? Node.Right : Node.Left;

		TraverseKdSubtree(NearChild, NormalizedQuery, OutNeighbors, Written, Capacity,
			ContinuingSampleIndex, Bias);

		// Prune the far subtree only when its BEST conceivable cost already loses. `MinAddend` is a
		// real lower bound over the subtree, and a negative bias can only lower it, so the branch is
		// taken whenever it might still win -- which is what makes the search exact rather than
		// approximate. An unfilled neighbour list never prunes.
		if (FarChild == KInvalidNodeIndex || FarChild >= KdNodes.size())
		{
			return;
		}
		if (Written >= Capacity && Capacity > 0u)
		{
			const float WorstCost = OutNeighbors[Capacity - 1u].WeightedCost;
			const float LowerBound = PlaneTerm + KdNodes[FarChild].MinAddend
				+ (Bias < 0.0f ? Bias : 0.0f);
			if (LowerBound > WorstCost)
			{
				return;
			}
		}

		TraverseKdSubtree(FarChild, NormalizedQuery, OutNeighbors, Written, Capacity,
			ContinuingSampleIndex, Bias);
	}

	std::uint32_t                      Dimensions = 0;
	float                              MinMeanDeviation = KMinFeatureMeanDeviation;
	bool                               bNormalize = true;
	bool                               bBuilt     = false;
	float                              ContinuingPoseCostBias_ = 0.0f;
	std::uint32_t                      NumTrajectoryDimensions = 0;
	mutable std::uint32_t              LastVisitedNodeCount    = 0;
	mutable std::uint32_t              LastSearchedSampleCount = 0;
	mutable bool                       bLastSearchUsedKdTree   = false;
	std::vector<float>                 Features;
	std::vector<FPoseSearchSampleInfo> Samples;
	std::vector<float>                 Means;
	std::vector<float>                 MeanAbsDeviations;
	std::vector<float>                 Weights;
	std::vector<std::uint8_t>          TrajectoryMask;
	std::vector<FPoseSearchKdNode>     KdNodes;
	std::vector<std::uint32_t>         KdOrder;
	mutable std::vector<float>         NormalizedQueryScratch;
};

// =============================================================================================
// 11. Diagnostics
// =============================================================================================

/// @brief One graph evaluation's cost and quality telemetry.
struct FAnimEvalStats
{
	std::uint32_t NumNodesEvaluated       = 0;
	std::uint32_t NumPoseBlends           = 0;
	std::uint32_t NumBonesProcessed       = 0;
	std::uint32_t NumSequencesSampled     = 0;
	std::uint32_t NumIkChainsSolved       = 0;
	std::uint32_t NumIkDegradations       = 0;
	float         MaxInertializationDeltaMeters = 0.0f;
	FRootMotionDelta RootMotionDelta{};
	bool          bRootMotionExtracted    = false;
};

/// @brief Whole-service telemetry.
struct FAnimationStats
{
	std::uint32_t NumSkeletons      = 0;
	std::uint32_t NumSequences      = 0;
	std::uint32_t NumSamples        = 0;
	std::uint32_t NumSkins          = 0;
	std::uint32_t NumNotifyDrops    = 0;
	std::uint32_t NumRejectedAssets = 0;
};

} // namespace Maho

static_assert(sizeof(Maho::FSkeletonHandle) == 8
		&& std::is_trivially_copyable_v<Maho::FSkeletonHandle>,
	"A skeleton handle must stay an 8-byte {Index, Generation} value");
static_assert(std::is_trivially_copyable_v<Maho::FBoneTransform>
		&& std::is_trivially_copyable_v<Maho::FAnimNotifyEvent>
		&& std::is_trivially_copyable_v<Maho::FBoneKeyframe>
		&& std::is_trivially_copyable_v<Maho::FTwoBoneIKRequest>
		&& std::is_trivially_copyable_v<Maho::FTwoBoneIKResult>
		&& std::is_trivially_copyable_v<Maho::FFabrikRequest>
		&& std::is_trivially_copyable_v<Maho::FRootMotionDelta>
		&& std::is_trivially_copyable_v<Maho::FInertializationQuintic>
		&& std::is_trivially_copyable_v<Maho::FSkeletalSocketDesc>
		&& std::is_trivially_copyable_v<Maho::FSkeletalSocketTransform>
		&& std::is_trivially_copyable_v<Maho::FSkeletonDesc>,
	"Every animation value that crosses the DLL boundary must stay trivially copyable");
