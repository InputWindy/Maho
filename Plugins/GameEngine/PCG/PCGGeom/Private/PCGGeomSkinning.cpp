/// @file
/// @brief The rig half of `IPCGGeomService`: `BuildSkinnedRig`, `SolveTwoBoneIK` and
///        `ComputeSkinMatrices`.
///
/// The three pieces are one story, and they are only correct together:
///   - **`BuildSkinnedRig`** flattens a bone hierarchy into world bind positions, rigs every part onto
///     its bone (translate to the bind pose, tint, vertical shade, one packed bone index, weight `1`)
///     and merges the whole thing into ONE skinnable mesh.
///   - **`SolveTwoBoneIK`** is the closed-form leg solver: the abduction plane first (the thigh must sit
///     `HipOffset` metres off the abduction bone, which fixes the plane), then the cosine rule for the
///     hip and knee. No iteration, no matrix inverse, and total under every input (the reach is clamped
///     to `0.995 * (Upper + Lower)`, the dead zone to `|Upper - Lower| + 0.03`, and the `max(..., 1e-6)`
///     guard keeps a target on the hip axis from dividing by zero).
///   - **`ComputeSkinMatrices`** composes `WorldPose * InverseBindPose` in bone order -- the exact table
///     a GPU skinning SSBO expects -- which is why zero rotations must produce the identity.
///
/// The bind pose is a TRANSLATION-ONLY hierarchy: a bone's bind pose is `Translation(WorldBindPos)`.
/// That is what makes the zero-rotation identity fall out for free, and it is a stated contract, not an
/// accident.
#include "PCGGeomInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::PCGGeom
{

using Maho::PCGGeom::Detail::InverseAffine;
using Maho::PCGGeom::Detail::IsFinite3;

namespace
{

/// @brief Packs one influence into the `4 x uint8` word (`-1` / an over-large index clamps to `255`).
[[nodiscard]] std::uint32_t PackBoneIndex(std::int32_t BoneIndex) noexcept
{
	const std::uint32_t Clamped = (BoneIndex > 0) ? static_cast<std::uint32_t>(
		std::min<std::int32_t>(BoneIndex, 255)) : 0u;
	return Clamped & 0xFFu;
}

/// @brief The reference rig's up-facing brightening: `0.74 .. 1.00` as the normal tilts up to `+Y`.
[[nodiscard]] float VerticalShadeFactor(const FVec3& Normal) noexcept
{
	const float Clamped = std::clamp(Normal.Y, -1.0f, 1.0f);
	return 0.74f + 0.26f * ((Clamped * 0.5f) + 0.5f);
}

} // namespace

// ── the rig ────────────────────────────────────────────────────────────────────────────────────

FPCGRigData FPCGGeomService::BuildSkinnedRig(std::span<const FPCGBoneDef> Bones,
	std::span<const FPCGSkinnedPart> Parts) const
{
	FPCGRigData Rig;
	Rig.Bones.assign(Bones.begin(), Bones.end());
	const auto BoneCount = static_cast<std::int32_t>(Rig.Bones.size());
	if (BoneCount <= 0)
	{
		return Rig;
	}

	// ── resolve the bind hierarchy in ARRAY order: a bone may only reference an earlier parent, so a
	//    forward reference (or a cycle) degrades to a root instead of recursing forever.
	for (std::int32_t Index = 0; Index < BoneCount; ++Index)
	{
		FPCGBoneDef& Bone = Rig.Bones[static_cast<std::size_t>(Index)];
		if (Bone.ParentIndex >= 0 && Bone.ParentIndex < Index)
		{
			const FPCGBoneDef& Parent = Rig.Bones[static_cast<std::size_t>(Bone.ParentIndex)];
			Bone.WorldBindPos = Parent.WorldBindPos + Bone.LocalOffset;
			continue;
		}

		// A root's local offset IS its bind position. Exception (documented): a caller that pre-filled
		// only `WorldBindPos` keeps it, so an already-resolved array survives a second pass.
		const bool bPreFilled = (Bone.LocalOffset.LengthSq() <= 1.0e-12f)
			&& (Bone.WorldBindPos.LengthSq() > 1.0e-12f);
		if (!bPreFilled)
		{
			Bone.WorldBindPos = Bone.LocalOffset;
		}
	}

	// ── rig every part onto its bone, then merge everything into one skinnable mesh.
	std::vector<FPCGMeshData> PartMeshes;
	PartMeshes.reserve(Parts.size());

	for (const FPCGSkinnedPart& Part : Parts)
	{
		if (Part.BoneIndex < 0 || Part.BoneIndex >= BoneCount || Part.Mesh.Positions.empty())
		{
			continue; // a part pointing at a bone that does not exist is skipped, never trusted
		}

		FPCGMeshData Mesh = Part.Mesh;
		const std::size_t VertexCount = Mesh.Positions.size();
		if (Mesh.Normals.size() != VertexCount)
		{
			Detail::RecomputeSmoothNormals(Mesh);
			Mesh.Normals.resize(VertexCount, FVec3{ 0.0f, 1.0f, 0.0f });
		}
		if (Mesh.UV0.size() != VertexCount)
		{
			Mesh.UV0.resize(VertexCount, FVec2{});
		}

		// 1) translate the part into the bind pose of its bone (the rig is rigid, so no rotation).
		const FVec3 BindOffset = Rig.Bones[static_cast<std::size_t>(Part.BoneIndex)].WorldBindPos;
		for (FVec3& Position : Mesh.Positions)
		{
			Position += BindOffset;
		}

		// 2) colour: tint * (optional up-facing shade) * whatever the part already carried.
		Mesh.Colors.resize(VertexCount, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f });
		for (std::size_t Vertex = 0; Vertex < VertexCount; ++Vertex)
		{
			const FVec3 Normal = Detail::SafeUnit(Mesh.Normals[Vertex]);
			const float Shade = Part.bVerticalShade ? VerticalShadeFactor(Normal) : 1.0f;
			const FVec4 Existing = Mesh.Colors[Vertex];
			Mesh.Colors[Vertex] = FVec4{ Existing.X * Part.ColorTint.X * Shade,
				Existing.Y * Part.ColorTint.Y * Shade, Existing.Z * Part.ColorTint.Z * Shade,
				Existing.W * Part.ColorTint.W };
		}

		// 3) rigid skinning: one influence, weight 1, in the low byte of the packed index word.
		const std::uint32_t Packed = PackBoneIndex(Part.BoneIndex);
		Mesh.BoneIndices.assign(VertexCount, Packed);
		Mesh.BoneWeights.assign(VertexCount, FVec4{ 1.0f, 0.0f, 0.0f, 0.0f });

		PartMeshes.push_back(std::move(Mesh));
	}

	Rig.MergedMesh = MergeMeshes(PartMeshes);
	return Rig;
}

// ── analytic two-bone IK ──────────────────────────────────────────────────────────────────────

FPCGTwoBoneIKResult FPCGGeomService::SolveTwoBoneIK(float LocalX, float LocalY, float LocalZ,
	float SideSign, float HipOffset, float UpperLen, float LowerLen) const noexcept
{
	FPCGTwoBoneIKResult Result;

	const float X = std::isfinite(LocalX) ? LocalX : 0.0f;
	const float Y = std::isfinite(LocalY) ? LocalY : 0.0f;
	const float Z = std::isfinite(LocalZ) ? LocalZ : 0.0f;
	const float Side = (SideSign >= 0.0f) ? 1.0f : -1.0f;
	const float Offset = std::fabs(std::isfinite(HipOffset) ? HipOffset : 0.0f);
	const float Upper = std::max(std::isfinite(UpperLen) ? UpperLen : 0.0f, 1.0e-4f);
	const float Lower = std::max(std::isfinite(LowerLen) ? LowerLen : 0.0f, 1.0e-4f);

	// ── 1) abduction: the thigh root sits `Offset` metres off the abduction bone, and that single
	//       constraint fixes the plane the whole leg lives in.
	const float PlanarRadiusSq = (X * X) + (Y * Y);
	const float TangentialComponent = std::sqrt(std::max(PlanarRadiusSq - (Offset * Offset), 1.0e-6f));

	Result.AbductionRad = std::atan2(Y, X) - std::atan2(-TangentialComponent, Side * Offset);
	if (Result.AbductionRad > KPi)
	{
		Result.AbductionRad -= KTwoPi;
	}
	else if (Result.AbductionRad < -KPi)
	{
		Result.AbductionRad += KTwoPi;
	}

	// ── 2) reach clamp: an over-extended target is pulled back, an under-extended one is pushed out.
	const float Reach = std::sqrt((TangentialComponent * TangentialComponent) + (Z * Z));
	const float FullExtension = Upper + Lower;
	const float MaximumReach = FullExtension * 0.995f;
	const float MinimumReach = std::fabs(Upper - Lower) + 0.03f;
	Result.ReachRatio = (FullExtension > 0.0f) ? (Reach / FullExtension) : 0.0f;

	float ClampedReach = std::min(std::max(Reach, MinimumReach), MaximumReach);
	if (!std::isfinite(ClampedReach))
	{
		ClampedReach = MinimumReach;
	}

	// ── 3) the cosine rule, twice.
	const float TargetAngle = std::atan2(Z, TangentialComponent);
	const float HipCosine = ((Upper * Upper) + (ClampedReach * ClampedReach) - (Lower * Lower))
		/ (2.0f * Upper * ClampedReach);
	const float KneeCosine = ((Upper * Upper) + (Lower * Lower) - (ClampedReach * ClampedReach))
		/ (2.0f * Upper * Lower);

	const float HipAngle = std::acos(std::clamp(HipCosine, -1.0f, 1.0f));
	const float KneeAngle = std::acos(std::clamp(KneeCosine, -1.0f, 1.0f));

	Result.HipRad = HipAngle - TargetAngle;
	Result.KneeRad = -(KPi - KneeAngle);
	return Result;
}

// ── GPU skin matrix table ────────────────────────────────────────────────────────────────────

void FPCGGeomService::ComputeSkinMatrices(std::span<const FPCGBoneDef> Bones,
	std::span<const FVec3> LocalRotationsEuler, std::vector<FMat4>& OutSkinMatrices) const
{
	const std::size_t BoneCount = Bones.size();
	OutSkinMatrices.assign(BoneCount, FMat4::Identity());
	if (BoneCount == 0)
	{
		return;
	}

	std::vector<FMat4> WorldPoses(BoneCount, FMat4::Identity());
	for (std::size_t Index = 0; Index < BoneCount; ++Index)
	{
		const FPCGBoneDef& Bone = Bones[Index];
		const FVec3 Rotation = (Index < LocalRotationsEuler.size()
				&& IsFinite3(LocalRotationsEuler[Index]))
			? LocalRotationsEuler[Index]
			: FVec3{};
		const FVec3 Offset = IsFinite3(Bone.LocalOffset) ? Bone.LocalOffset : FVec3{};

		const FMat4 LocalPose = FMat4::MakeTRS(Offset, Rotation, FVec3{ 1.0f, 1.0f, 1.0f });
		const std::size_t Parent = static_cast<std::size_t>(Bone.ParentIndex);
		const bool bHasResolvedParent = (Bone.ParentIndex >= 0) && (Parent < Index);
		WorldPoses[Index] = bHasResolvedParent ? (WorldPoses[Parent] * LocalPose) : LocalPose;

		const FVec3 BindPosition = IsFinite3(Bone.WorldBindPos) ? Bone.WorldBindPos : FVec3{};
		const FMat4 BindPose = FMat4::Translation(BindPosition);
		OutSkinMatrices[Index] = WorldPoses[Index] * InverseAffine(BindPose);
	}
}

} // namespace Maho::PCGGeom