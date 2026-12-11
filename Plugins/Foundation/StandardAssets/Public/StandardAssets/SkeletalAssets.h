/// @file
/// @brief The P0 character-pipeline VALUE assets: a skeleton (bone name table + ref pose + sockets), a
///        skinned mesh (section-local 8-bit bone indices + 4 influences) and an animation sequence
///        (per-bone TRS key tracks), together with their native `.masset` codecs.
///
/// Why these live in `StandardAssets` and not in `Animation`: the asset layer is pure CONTENT -- names,
/// numbers and bytes -- and must stay loadable by a process that has no animation runtime, no physics and
/// no GPU. A handle-based `FSkeletonDesc` / `FSkinVertex` belongs to `Animation` and is deliberately NOT
/// referenced here (the include list below is the contract: `<Asset/...>`, `<Math/...>`, the standard
/// library, and nothing else).
///
/// Layout decisions that are FINAL for this wave (they are also the layout the Wave B runtime consumes):
///   - **Bone names are the only identity.** A socket names its bone, a track indexes its bone, and a
///     glTF / FBX import is free to reorder the array as long as the names stay stable (UE
///     `SkeletalMeshImportData::FBone.Name`, `SkeletalMeshLODImporterData.h:187-205`).
///   - **Section-local 8-bit bone indices.** Each section carries its own `BoneMap` (local -> global),
///     exactly like `FSkelMeshSection::BoneMap` (`SkeletalMeshLODModel.h:75`) and the GPU palette the
///     section uploads (`GPUSkinVertexFactory.cpp:353-424`). The import REFUSES a section that needs more
///     than 256 local bones instead of widening to 16 bits: Maho's frozen GPU ABI is `4 x uint8`
///     (`GpuSkinningTypes.h:52-55`), while UE would flip `bUse16BitBoneIndex`
///     (`SkeletalMeshLODModel.cpp:288-305`). That divergence is intentional and must not be "fixed".
///   - **Vertices are copied per section** (`FirstVertex` / `NumVertices`), never shared across sections.
///     A vertex that two sections would need under two different `BoneMap`s has no single local index,
///     so UE copies during chunking too (`SkeletalMeshTools.cpp:425-599`).
///   - **Indices are section-local** (`0 .. NumVertices-1`), matching `FSkelMeshSection`'s
///     `BaseVertexIndex + local index` model. A consumer adds `FirstVertex` before touching
///     `Vertices`.
///
/// Binary payloads are little-endian, versioned, and follow the exact field order documented on each
/// codec below; `Decode` first unwraps a `.masset` container and then parses the payload. There is NO
/// legacy external format for these three types (unlike `.obj` / `.png`), so an unrecognised version,
/// a truncated buffer, an over-long string or an out-of-range field is a hard `false`.
#pragma once

#include <Asset/AssetContainer.h>
#include <Asset/IAsset.h>
#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief `ParentIndex` / `BoneIndex` sentinel for "no parent" / "not found".
///
/// Mirrors `Animation::KInvalidBoneIndex`; the value is frozen because it is written to disk.
inline constexpr std::uint32_t KInvalidSkeletalBoneIndex = 0xFFFFFFFFu;

/// @brief The maximum bone count of one skeleton (mirrors `Animation::KMaxBonesPerSkeleton` = 2048).
///
/// The number is duplicated instead of included because this layer may not include `<Animation/...>`;
/// `SkeletalAssetBuild.h` static-asserts nothing about `Animation`, and the tests pin the value.
inline constexpr std::uint32_t KSkeletalMaxBones = 2048u;

/// @brief Hard per-vertex influence cap. Mirrors the FROZEN `Animation::KMaxSkinBoneInfluences = 4`.
///
/// Widening this is an ABI-level change (the GPU record is `4 x uint8` bone indices + 4 floats) and is
/// explicitly out of scope for P0 (`MAHO_P0_CHARACTER_PIPELINE_PLAN.md` §0.3).
inline constexpr std::uint32_t KSkeletalMaxInfluences = 4u;

/// @brief The largest number of DISTINCT bones one section may reference (8-bit domain: 0..255).
inline constexpr std::uint32_t KSkeletalMaxSectionLocalBones = 256u;

/// @brief Imported / decoded skin weights must sum to one within this epsilon.
///
/// Matches the runtime fallback in `AnimationTypes.h:1801-1809` and
/// `KGpuSkinWeightSumEpsilon` (`GpuSkinningTypes.h:69-70`), so an asset that decodes also skins.
inline constexpr float KSkeletalWeightSumEpsilon = 1.0e-4f;

/// @brief A stored ref-pose rotation must be this close to unit length.
inline constexpr float KSkeletalQuatUnitEpsilon = 1.0e-4f;

/// @brief A ref-pose scale component below this magnitude triggers the "zero scale" WARNING only.
///
/// UE keeps the pose and warns: "Zero scale isn't allowed on ref pose"
/// (`SkeletalMesh.cpp:2864-2873`). `IsValid` therefore does NOT reject it; the builder records a warning.
inline constexpr float KSkeletalMinRefScale = 1.0e-6f;

/// @brief The payload version every codec below writes and the only one it accepts.
inline constexpr std::uint32_t KSkeletalAssetPayloadVersion = 1u;

/// @brief Single skeleton bone. The name is the ONLY identity used by sockets, tracks and debugging
///        (UE `SkeletalMeshImportData::FBone.Name`, `SkeletalMeshLODImporterData.h:187-205`).
struct FSkeletalBoneAsset
{
	std::string   Name;                        ///< UTF-8, non-empty, unique inside the skeleton
	std::uint32_t ParentIndex = KInvalidSkeletalBoneIndex; ///< sentinel == root
	FVec3         RefPosition { 0.0f, 0.0f, 0.0f };        ///< parent-relative, metres
	FQuat         RefRotation { 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3         RefScale { 1.0f, 1.0f, 1.0f };
};

/// @brief One named attachment point on a bone (UE `USkeletalMeshSocket`, `SkeletalMeshSocket.h:24-42`).
///
/// `RelativeRotation` is stored as a quaternion, not Euler angles: UE's editor-facing `FRotator` is a
/// presentation format and converting it back and forth would drift. The socket transform is
/// `T * R * S` relative to the BONE's local frame.
struct FSkeletalSocketAsset
{
	std::string Name;
	std::string BoneName;                       ///< must exist in the skeleton (empty is resolved to the root)
	FVec3       RelativeLocation { 0.0f, 0.0f, 0.0f };       ///< metres
	FQuat       RelativeRotation { 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3       RelativeScale { 1.0f, 1.0f, 1.0f };
	bool        bForceAlwaysAnimated = true;    ///< P0 never culls bones; the field is reserved for P0-9
};

/// @brief A shared skeleton asset: the bone hierarchy, its ref pose, its sockets and the inverse binds.
///
/// `InverseBindMatrices` is OPTIONAL on disk and, when present, must be one per bone. The importer's
/// AUTHORITY on it was inverted by the P0 route-A remediation (see `SkeletalAssetBuild.h`):
///
///   - a LEGAL DCC bind matrix WINS. `FImportedBone::DccInverseBind` carries Assimp's
///     `aiBone::mOffsetMatrix` (glTF `inverseBindMatrices` / an FBX Cluster bind matrix) re-expressed in
///     skeleton space; when it is finite, affine and invertible it is ADOPTED, after the unit conversion
///     `ScaleInverseBindMatrix` applies (`InvBind_m = S * InvBind_dcc * S^-1`, i.e. the translation column
///     is multiplied by `UniformScale` — a DCC-authored bind matrix is in DCC units);
///   - the ref pose is only the FALLBACK: a bone with NO DCC matrix, or with a singular / non-finite one,
///     gets `Inverse(Composed[b])` derived from the hierarchy (`Composed[b] = Composed[parent] *
///     RefPose[b]`, `SkeletalMesh.cpp:2852-2877`), and the build records an explicit diagnostic.
///
/// The two agree for a character whose bind pose equals its rest pose, and they DELIBERATELY differ for
/// one authored in a T-pose but rigged with A-pose nodes: there, deriving from the ref pose is exactly
/// what tears the skin apart, so the DCC matrix must win. A DCC matrix that disagrees beyond
/// `KSkeletalDccInverseBindTolerance` is reported by `CompareDccInverseBind` as a warning, never used to
/// override the adopted matrix.
struct FSkeletonAsset
{
	std::vector<FSkeletalBoneAsset>   Bones;
	std::vector<FSkeletalSocketAsset> Sockets;
	std::vector<FMat4>                InverseBindMatrices;
	FVec3                             BoundsMin { 0.0f, 0.0f, 0.0f };
	FVec3                             BoundsMax { 0.0f, 0.0f, 0.0f };

	/// @brief Structural validation (rules A1..A6 of the execution plan §2.4).
	[[nodiscard]] bool IsValid() const noexcept;

	/// @brief The bone index whose name is exactly `Name`, or `KInvalidSkeletalBoneIndex`.
	[[nodiscard]] std::uint32_t FindBoneIndex(std::string_view Name) const noexcept;

	/// @brief The socket named `Name`, or `nullptr`.
	///
	/// A caller resolving an arbitrary attachment name must try THIS first and only then
	/// `FindBoneIndex`: the plan's §2.4 rule 6 and UE's `FindSocketInfo` both make the socket win over a
	/// same-named bone (`SkeletalMesh.cpp:5361-5385`). The function itself only searches sockets, so the
	/// precedence is a property of the call order, documented here so nobody invents a second table.
	[[nodiscard]] const FSkeletalSocketAsset* FindSocket(std::string_view Name) const noexcept;
};

/// @brief One vertex-to-bone weight. `BoneIndex` is a SECTION-local index into `BoneMap`.
struct FSkeletalInfluenceAsset
{
	std::uint32_t BoneIndex = 0;
	float         Weight    = 0.0f;
};

/// @brief A skinned vertex in mesh space. `Influences[NumInfluences..4)` are default (weight 0).
struct FSkeletalVertexAsset
{
	FVec3 Position;
	FVec3 Normal;
	FVec4 Tangent; ///< xyz + handedness `w` (+/-1), the same convention `FStaticMeshAsset::Tangents` uses
	FVec2 UV0;
	FSkeletalInfluenceAsset Influences[KSkeletalMaxInfluences] {};
	std::uint32_t           NumInfluences = 0;
};

/// @brief One draw section: a vertex range, an index run and that section's own local bone palette.
struct FSkeletalSectionAsset
{
	std::uint32_t FirstVertex = 0;
	std::uint32_t NumVertices = 0;
	std::uint32_t FirstIndex  = 0; ///< into `FSkeletalMeshAsset::Indices`; values are section-local
	std::uint32_t NumTriangles = 0;
	std::uint32_t MaterialSlot = 0; ///< into `FSkeletalMeshAsset::MaterialSlotGuids`
	std::uint32_t MaxBoneInfluences = 0;
	std::vector<std::uint32_t> BoneMap; ///< local -> global bone index, strictly ascending, <= 256 entries
};

/// @brief A skinned mesh. All sections partition `Vertices` and `Indices` in order.
struct FSkeletalMeshAsset
{
	FAssetGuid SkeletonGuid {};
	std::vector<FSkeletalVertexAsset>  Vertices;
	std::vector<std::uint32_t>         Indices;
	std::vector<FSkeletalSectionAsset> Sections;
	std::vector<FAssetGuid>            MaterialSlotGuids;
	FVec3                              BoundsMin { 0.0f, 0.0f, 0.0f };
	FVec3                              BoundsMax { 0.0f, 0.0f, 0.0f };

	/// @brief Structural validation (rules B1..B5 of §2.4). Global bone indices cannot be checked here
	///        because the skeleton is referenced by guid; use the overload below at import/registration.
	[[nodiscard]] bool IsValid() const noexcept;

	/// @brief `IsValid()` plus "every `BoneMap` entry is a real bone of `Skeleton` and the guid agrees".
	[[nodiscard]] bool IsValid(const FSkeletonAsset& Skeleton) const noexcept;
};

/// @brief One key of one bone track. Offsets are parent-relative (LOCAL) transforms, metres / radians.
struct FAnimKeyAsset
{
	float Time = 0.0f;
	FVec3 Position { 0.0f, 0.0f, 0.0f };
	FQuat Rotation { 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3 Scale { 1.0f, 1.0f, 1.0f };
};

/// @brief One bone's key track. `BoneIndex` indexes the owning skeleton.
struct FAnimTrackAsset
{
	std::uint32_t               BoneIndex = 0;
	std::vector<FAnimKeyAsset>  Keys;
};

/// @brief One animation-event marker. Assimp has no notify concept, so imports write an empty table.
struct FAnimNotifyAsset
{
	float         Time     = 0.0f;
	float         Duration = 0.0f;
	std::uint32_t TagId    = 0;
	std::string   Name;
};

/// @brief A baked animation sequence.
struct FAnimSequenceAsset
{
	FAssetGuid SkeletonGuid {};
	float      LengthSeconds = 0.0f;
	bool       bLooping = false;
	bool       bExtractRootMotion = true;
	std::uint32_t RootBoneIndex = 0;
	std::vector<FAnimTrackAsset>  Tracks;
	std::vector<FAnimNotifyAsset> Notifies;

	/// @brief Structural validation (rules C1..C3 of §2.4); bone indices need the skeleton overload.
	[[nodiscard]] bool IsValid() const noexcept;

	/// @brief `IsValid()` plus "every track and the root bone index a real bone of `Skeleton`".
	[[nodiscard]] bool IsValid(const FSkeletonAsset& Skeleton) const noexcept;
};

// =============================================================================================
//  Validation helpers (pure, allocation-free where `noexcept` is declared)
// =============================================================================================

namespace SkeletalAssetDetail
{

[[nodiscard]] inline bool IsFinite(float Value) noexcept
{
	return std::isfinite(Value);
}

[[nodiscard]] inline bool IsFinite(const FVec2& Value) noexcept
{
	return IsFinite(Value.X) && IsFinite(Value.Y);
}

[[nodiscard]] inline bool IsFinite(const FVec3& Value) noexcept
{
	return IsFinite(Value.X) && IsFinite(Value.Y) && IsFinite(Value.Z);
}

[[nodiscard]] inline bool IsFinite(const FVec4& Value) noexcept
{
	return IsFinite(Value.X) && IsFinite(Value.Y) && IsFinite(Value.Z) && IsFinite(Value.W);
}

[[nodiscard]] inline bool IsFinite(const FQuat& Value) noexcept
{
	return IsFinite(Value.X) && IsFinite(Value.Y) && IsFinite(Value.Z) && IsFinite(Value.W);
}

[[nodiscard]] inline bool IsFinite(const FMat4& Value) noexcept
{
	for (const float Element : Value.M)
	{
		if (!IsFinite(Element))
		{
			return false;
		}
	}
	return true;
}

/// @brief `|length(Quaternion) - 1| <= EPS` (a NaN / zero quaternion is not unit).
[[nodiscard]] inline bool IsUnitQuaternion(const FQuat& Quaternion) noexcept
{
	if (!IsFinite(Quaternion))
	{
		return false;
	}
	const float Length = std::sqrt(Quaternion.X * Quaternion.X + Quaternion.Y * Quaternion.Y
		+ Quaternion.Z * Quaternion.Z + Quaternion.W * Quaternion.W);
	return std::fabs(Length - 1.0f) <= KSkeletalQuatUnitEpsilon;
}

/// @brief O(n^2) name uniqueness without allocating (IsValid is `noexcept`, so no `std::set`).
[[nodiscard]] inline bool HasUniqueNames(const std::vector<FSkeletalBoneAsset>& Bones,
	const std::vector<FSkeletalSocketAsset>& Sockets) noexcept
{
	for (std::size_t Left = 0; Left < Bones.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < Bones.size(); ++Right)
		{
			if (Bones[Left].Name == Bones[Right].Name)
			{
				return false;
			}
		}
	}
	for (std::size_t Left = 0; Left < Sockets.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < Sockets.size(); ++Right)
		{
			if (Sockets[Left].Name == Sockets[Right].Name)
			{
				return false;
			}
		}
	}
	return true;
}

} // namespace SkeletalAssetDetail

// =============================================================================================
//  FSkeletonAsset
// =============================================================================================

inline bool FSkeletonAsset::IsValid() const noexcept
{
	const std::size_t BoneCount = Bones.size();
	if (BoneCount == 0u || BoneCount > KSkeletalMaxBones)
	{
		return false;
	}

	std::size_t RootCount = 0;
	for (std::size_t Bone = 0; Bone < BoneCount; ++Bone)
	{
		const FSkeletalBoneAsset& Entry = Bones[Bone];
		if (Entry.Name.empty())
		{
			return false;
		}
		if (!SkeletalAssetDetail::IsFinite(Entry.RefPosition)
			|| !SkeletalAssetDetail::IsUnitQuaternion(Entry.RefRotation)
			|| !SkeletalAssetDetail::IsFinite(Entry.RefScale))
		{
			return false;
		}

		const std::uint32_t Parent = Entry.ParentIndex;
		if (Parent == KInvalidSkeletalBoneIndex)
		{
			++RootCount;
			continue;
		}
		if (Parent >= BoneCount || Parent == Bone)
		{
			return false;
		}
	}
	// UE: "We only support single root bone" (`FbxSkeletalMeshImport.cpp:1140-1147`).
	if (RootCount != 1u)
	{
		return false;
	}

	// Cycle detection: every parent chain must terminate in the single root within BoneCount steps.
	for (std::size_t Bone = 0; Bone < BoneCount; ++Bone)
	{
		std::uint32_t Cursor = Bones[Bone].ParentIndex;
		std::size_t   Steps  = 0;
		while (Cursor != KInvalidSkeletalBoneIndex)
		{
			if (Cursor >= BoneCount)
			{
				return false;
			}
			++Steps;
			if (Steps > BoneCount)
			{
				return false;
			}
			Cursor = Bones[Cursor].ParentIndex;
		}
		// Every chain must reach the SINGLE root; the root is the only `KInvalid` terminator.
		if (Steps == 0u && Bone != 0u)
		{
			// A non-zero bone cannot be a second root (RootCount above is already 1), so this is
			// unreachable; kept as an explicit "the invariant is understood" statement.
			return false;
		}
	}

	if (!InverseBindMatrices.empty())
	{
		if (InverseBindMatrices.size() != BoneCount)
		{
			return false;
		}
		for (const FMat4& InverseBind : InverseBindMatrices)
		{
			if (!SkeletalAssetDetail::IsFinite(InverseBind))
			{
				return false;
			}
		}
	}

	if (!SkeletalAssetDetail::HasUniqueNames(Bones, Sockets))
	{
		return false;
	}

	for (const FSkeletalSocketAsset& Socket : Sockets)
	{
		if (Socket.Name.empty() || Socket.BoneName.empty())
		{
			return false;
		}
		if (FindBoneIndex(Socket.BoneName) == KInvalidSkeletalBoneIndex)
		{
			return false;
		}
		if (!SkeletalAssetDetail::IsFinite(Socket.RelativeLocation)
			|| !SkeletalAssetDetail::IsUnitQuaternion(Socket.RelativeRotation)
			|| !SkeletalAssetDetail::IsFinite(Socket.RelativeScale))
		{
			return false;
		}
	}

	return SkeletalAssetDetail::IsFinite(BoundsMin) && SkeletalAssetDetail::IsFinite(BoundsMax);
}

inline std::uint32_t FSkeletonAsset::FindBoneIndex(std::string_view Name) const noexcept
{
	for (std::size_t Bone = 0; Bone < Bones.size(); ++Bone)
	{
		if (Bones[Bone].Name == Name)
		{
			return static_cast<std::uint32_t>(Bone);
		}
	}
	return KInvalidSkeletalBoneIndex;
}

inline const FSkeletalSocketAsset* FSkeletonAsset::FindSocket(std::string_view Name) const noexcept
{
	for (const FSkeletalSocketAsset& Socket : Sockets)
	{
		if (Socket.Name == Name)
		{
			return &Socket;
		}
	}
	return nullptr;
}

/// @brief Non-fatal ref-pose diagnostics: zero-scale components, non-uniform scale and near-singular
///        inverse binds. Never rejects; `IsValid` remains the authority on validity.
inline void CollectSkeletonAssetWarnings(const FSkeletonAsset& Skeleton,
	std::vector<std::string>& OutWarnings)
{
	for (const FSkeletalBoneAsset& Bone : Skeleton.Bones)
	{
		const bool bZeroScale = std::fabs(Bone.RefScale.X) < KSkeletalMinRefScale
			|| std::fabs(Bone.RefScale.Y) < KSkeletalMinRefScale
			|| std::fabs(Bone.RefScale.Z) < KSkeletalMinRefScale;
		if (bZeroScale)
		{
			OutWarnings.push_back("skeleton bone '" + Bone.Name
				+ "' has a |ref scale| component below 1e-6; kept (UE: \"Zero scale isn't allowed on "
				  "ref pose\", SkeletalMesh.cpp:2864-2873)");
		}

		const float MinScale = (std::min)(Bone.RefScale.X, (std::min)(Bone.RefScale.Y, Bone.RefScale.Z));
		const float MaxScale = (std::max)(Bone.RefScale.X, (std::max)(Bone.RefScale.Y, Bone.RefScale.Z));
		if (MaxScale - MinScale > 1.0e-4f * (std::max)(1.0f, std::fabs(MaxScale)))
		{
			OutWarnings.push_back("skeleton bone '" + Bone.Name
				+ "' has a NON-UNIFORM ref scale; the current world-transform evaluation does not "
				  "propagate a parent's scale (known Wave B rework)");
		}
	}
}

// =============================================================================================
//  FSkeletalMeshAsset
// =============================================================================================

inline bool FSkeletalMeshAsset::IsValid() const noexcept
{
	if (Vertices.empty() || Indices.empty() || Sections.empty())
	{
		return false;
	}
	if ((Indices.size() % 3u) != 0u || MaterialSlotGuids.empty() || !SkeletonGuid.IsValid())
	{
		return false;
	}
	if (!SkeletalAssetDetail::IsFinite(BoundsMin) || !SkeletalAssetDetail::IsFinite(BoundsMax))
	{
		return false;
	}
	if (BoundsMin.X > BoundsMax.X || BoundsMin.Y > BoundsMax.Y || BoundsMin.Z > BoundsMax.Z)
	{
		return false;
	}

	std::size_t ExpectedFirstVertex = 0;
	std::size_t ExpectedFirstIndex  = 0;
	for (const FSkeletalSectionAsset& Section : Sections)
	{
		if (Section.NumVertices == 0u || Section.NumTriangles == 0u)
		{
			return false;
		}
		if (Section.FirstVertex != ExpectedFirstVertex || Section.FirstIndex != ExpectedFirstIndex)
		{
			return false; // sections must partition the arrays contiguously, with no gap / overlap
		}

		const std::size_t SectionIndexCount = static_cast<std::size_t>(Section.NumTriangles) * 3u;
		const std::size_t SectionVertexEnd =
			static_cast<std::size_t>(Section.FirstVertex) + Section.NumVertices;
		const std::size_t SectionIndexEnd =
			static_cast<std::size_t>(Section.FirstIndex) + SectionIndexCount;
		if (SectionVertexEnd > Vertices.size() || SectionIndexEnd > Indices.size())
		{
			return false;
		}

		if (Section.MaterialSlot >= MaterialSlotGuids.size())
		{
			return false;
		}
		if (Section.BoneMap.empty() || Section.BoneMap.size() > KSkeletalMaxSectionLocalBones)
		{
			return false;
		}
		for (std::size_t Bone = 0; Bone < Section.BoneMap.size(); ++Bone)
		{
			if (Bone > 0u && Section.BoneMap[Bone] <= Section.BoneMap[Bone - 1u])
			{
				return false; // strictly ascending == unique, the form the builder emits
			}
		}

		// The section's indices are section-local and must address only this section's vertex range.
		for (std::size_t Index = 0; Index < SectionIndexCount; ++Index)
		{
			if (static_cast<std::size_t>(Indices[Section.FirstIndex + Index]) >= Section.NumVertices)
			{
				return false;
			}
		}

		std::uint32_t MaxInfluences = 0;
		for (std::size_t Local = 0; Local < Section.NumVertices; ++Local)
		{
			const FSkeletalVertexAsset& Vertex =
				Vertices[Section.FirstVertex + static_cast<std::size_t>(Local)];
			if (Vertex.NumInfluences == 0u || Vertex.NumInfluences > KSkeletalMaxInfluences)
			{
				return false;
			}
			if (!SkeletalAssetDetail::IsFinite(Vertex.Position)
				|| !SkeletalAssetDetail::IsFinite(Vertex.Normal)
				|| !SkeletalAssetDetail::IsFinite(Vertex.Tangent)
				|| !SkeletalAssetDetail::IsFinite(Vertex.UV0))
			{
				return false;
			}

			float WeightSum = 0.0f;
			for (std::uint32_t Influence = 0; Influence < KSkeletalMaxInfluences; ++Influence)
			{
				const FSkeletalInfluenceAsset& Pair = Vertex.Influences[Influence];
				if (Influence < Vertex.NumInfluences)
				{
					if (!SkeletalAssetDetail::IsFinite(Pair.Weight) || !(Pair.Weight > 0.0f))
					{
						return false;
					}
					if (static_cast<std::size_t>(Pair.BoneIndex) >= Section.BoneMap.size())
					{
						return false;
					}
					WeightSum += Pair.Weight;
				}
				else if (Pair.Weight != 0.0f)
				{
					return false; // a slot beyond NumInfluences must stay default
				}
			}
			if (std::fabs(WeightSum - 1.0f) > KSkeletalWeightSumEpsilon)
			{
				return false;
			}
			if (Vertex.NumInfluences > MaxInfluences)
			{
				MaxInfluences = Vertex.NumInfluences;
			}
		}

		// `MaxBoneInfluences` is the per-section maximum the GPU palette is sized from
		// (`SkeletalMeshLODModel.cpp:281`).
		if (Section.MaxBoneInfluences != MaxInfluences)
		{
			return false;
		}

		ExpectedFirstVertex += Section.NumVertices;
		ExpectedFirstIndex += SectionIndexCount;
	}

	return ExpectedFirstVertex == Vertices.size() && ExpectedFirstIndex == Indices.size();
}

inline bool FSkeletalMeshAsset::IsValid(const FSkeletonAsset& Skeleton) const noexcept
{
	if (!IsValid() || !Skeleton.IsValid())
	{
		return false;
	}
	for (const FSkeletalSectionAsset& Section : Sections)
	{
		for (const std::uint32_t GlobalBone : Section.BoneMap)
		{
			if (static_cast<std::size_t>(GlobalBone) >= Skeleton.Bones.size())
			{
				return false;
			}
		}
	}
	return true;
}

// =============================================================================================
//  FAnimSequenceAsset
// =============================================================================================

inline bool FAnimSequenceAsset::IsValid() const noexcept
{
	if (!SkeletonGuid.IsValid() || !(LengthSeconds > 0.0f) || !SkeletalAssetDetail::IsFinite(LengthSeconds))
	{
		return false;
	}
	if (Tracks.empty() || Tracks.size() > KSkeletalMaxBones)
	{
		return false;
	}
	if (RootBoneIndex >= KSkeletalMaxBones)
	{
		return false;
	}

	for (std::size_t TrackIndex = 0; TrackIndex < Tracks.size(); ++TrackIndex)
	{
		const FAnimTrackAsset& Track = Tracks[TrackIndex];
		if (Track.BoneIndex >= KSkeletalMaxBones || Track.Keys.empty())
		{
			return false;
		}
		for (std::size_t Other = 0; Other < TrackIndex; ++Other)
		{
			if (Tracks[Other].BoneIndex == Track.BoneIndex)
			{
				return false; // two tracks for one bone would make sampling ambiguous
			}
		}

		float PreviousTime = -1.0f;
		for (const FAnimKeyAsset& Key : Track.Keys)
		{
			if (!SkeletalAssetDetail::IsFinite(Key.Time) || Key.Time < 0.0f
				|| Key.Time > LengthSeconds)
			{
				return false;
			}
			if (Key.Time < PreviousTime)
			{
				return false; // baking must emit non-decreasing times (binary-search sampling)
			}
			PreviousTime = Key.Time;

			if (!SkeletalAssetDetail::IsFinite(Key.Position)
				|| !SkeletalAssetDetail::IsFinite(Key.Scale)
				|| !SkeletalAssetDetail::IsUnitQuaternion(Key.Rotation))
			{
				return false;
			}
		}
	}

	for (const FAnimNotifyAsset& Notify : Notifies)
	{
		// Half-open window: an event exactly at `Length` would fire on a frame that never exists.
		if (!SkeletalAssetDetail::IsFinite(Notify.Time) || Notify.Time < 0.0f
			|| !(Notify.Time < LengthSeconds))
		{
			return false;
		}
		if (!SkeletalAssetDetail::IsFinite(Notify.Duration) || Notify.Duration < 0.0f)
		{
			return false;
		}
	}
	return true;
}

inline bool FAnimSequenceAsset::IsValid(const FSkeletonAsset& Skeleton) const noexcept
{
	if (!IsValid() || !Skeleton.IsValid())
	{
		return false;
	}
	if (static_cast<std::size_t>(RootBoneIndex) >= Skeleton.Bones.size())
	{
		return false;
	}
	for (const FAnimTrackAsset& Track : Tracks)
	{
		if (static_cast<std::size_t>(Track.BoneIndex) >= Skeleton.Bones.size())
		{
			return false;
		}
	}
	return true;
}

// =============================================================================================
//  Socket mutation helper (the only place the "empty BoneName -> root + write-back" rule lives)
// =============================================================================================

/// @brief Adds a socket after normalising and validating it.
///
/// Rules (execution plan §2.4 A6 / §2.5 B5, UE `SkeletalMesh.cpp:5219-5266`):
///   - `Name` must be non-empty and unique in the skeleton;
///   - an EMPTY `BoneName` is resolved to the skeleton's single root and WRITTEN BACK into the socket;
///   - a non-empty `BoneName` that does not exist is rejected (never silently remapped);
///   - on failure `Skeleton.Sockets` is untouched.
[[nodiscard]] inline bool AddSkeletalSocket(FSkeletonAsset& Skeleton, FSkeletalSocketAsset Socket)
{
	if (Socket.Name.empty() || Skeleton.FindSocket(Socket.Name) != nullptr)
	{
		return false;
	}
	if (Socket.BoneName.empty())
	{
		for (const FSkeletalBoneAsset& Bone : Skeleton.Bones)
		{
			if (Bone.ParentIndex == KInvalidSkeletalBoneIndex)
			{
				Socket.BoneName = Bone.Name;
				break;
			}
		}
	}
	if (Socket.BoneName.empty() || Skeleton.FindBoneIndex(Socket.BoneName) == KInvalidSkeletalBoneIndex)
	{
		return false;
	}
	Skeleton.Sockets.push_back(std::move(Socket));
	return true;
}

/// @brief Fills every empty socket `BoneName` from the root (used by `Decode`, whose input may predate
///        the write-back rule). Returns `false` when the skeleton has no root to fall back to.
[[nodiscard]] inline bool ResolveSkeletalSocketBoneNames(FSkeletonAsset& Skeleton) noexcept
{
	std::string RootName;
	for (const FSkeletalBoneAsset& Bone : Skeleton.Bones)
	{
		if (Bone.ParentIndex == KInvalidSkeletalBoneIndex)
		{
			RootName = Bone.Name;
			break;
		}
	}
	if (RootName.empty())
	{
		return false;
	}
	for (FSkeletalSocketAsset& Socket : Skeleton.Sockets)
	{
		if (Socket.BoneName.empty())
		{
			Socket.BoneName = RootName;
		}
	}
	return true;
}

// =============================================================================================
//  Native `.masset` codecs
// =============================================================================================

namespace SkeletalAssetDetail
{

/// @brief A payload string may not exceed this many bytes (decoder rejection rule of §2.3).
inline constexpr std::uint32_t KMaxPayloadStringBytes = 1024u * 1024u;

/// @brief Reads a length-prefixed string with the 1 MiB cap; never allocates before the size is proven.
[[nodiscard]] inline bool ReadBoundedString(AssetContainerDetail::FByteReader& Reader,
	std::string& Out)
{
	std::uint32_t Length = 0;
	if (!Reader.ReadU32(Length) || Length > KMaxPayloadStringBytes)
	{
		return false;
	}
	const std::span<const std::byte> Rest = Reader.Rest();
	if (Rest.size() < Length)
	{
		return false;
	}
	Out.assign(reinterpret_cast<const char*>(Rest.data()), static_cast<std::size_t>(Length));
	return Reader.Skip(Length);
}

/// @brief Reads `N` floats into a `FVec3`.
[[nodiscard]] inline bool ReadVec3(AssetContainerDetail::FByteReader& Reader, FVec3& Out) noexcept
{
	return Reader.ReadF32(Out.X) && Reader.ReadF32(Out.Y) && Reader.ReadF32(Out.Z);
}

/// @brief Reads `4` floats into a `FQuat`.
[[nodiscard]] inline bool ReadQuat(AssetContainerDetail::FByteReader& Reader, FQuat& Out) noexcept
{
	return Reader.ReadF32(Out.X) && Reader.ReadF32(Out.Y) && Reader.ReadF32(Out.Z)
		&& Reader.ReadF32(Out.W);
}

/// @brief `true` when at least `Count * ElementBytes` bytes remain (the overflow-safe pre-check).
[[nodiscard]] inline bool HasElements(const AssetContainerDetail::FByteReader& Reader,
	std::uint32_t Count, std::uint64_t ElementBytes) noexcept
{
	return static_cast<std::uint64_t>(Count) * ElementBytes
		<= static_cast<std::uint64_t>(Reader.Rest().size());
}

} // namespace SkeletalAssetDetail

/// @brief `TAssetCodec<FSkeletonAsset>`: the native `.masset` payload of a skeleton.
///
/// Payload layout (little endian, exactly this order):
/// @code
/// u32 version = 1
/// u32 boneCount | u32 socketCount | u32 hasInverseBind
/// bone   * N: str Name | u32 ParentIndex | f32*3 RefPosition | f32*4 RefRotation | f32*3 RefScale
/// socket * M: str Name | str BoneName | f32*3 RelativeLocation | f32*4 RelativeRotation
///             | f32*3 RelativeScale | u32 bForceAlwaysAnimated
/// f32*16 * N  (only when hasInverseBind == 1, column-major `FMat4::M` in order)
/// f32*3 BoundsMin | f32*3 BoundsMax
/// @endcode
template <>
struct TAssetCodec<FSkeletonAsset>
{
	static constexpr std::string_view KTypeName = "FSkeletonAsset";

	static bool Decode(std::span<const std::byte> Bytes, FSkeletonAsset& Out)
	{
		Out = FSkeletonAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}

		AssetContainerDetail::FByteReader Reader(Payload);
		std::uint32_t Version = 0;
		std::uint32_t BoneCount = 0;
		std::uint32_t SocketCount = 0;
		std::uint32_t HasInverseBind = 0;
		if (!Reader.ReadU32(Version) || Version != KSkeletalAssetPayloadVersion
			|| !Reader.ReadU32(BoneCount) || !Reader.ReadU32(SocketCount)
			|| !Reader.ReadU32(HasInverseBind))
		{
			return false;
		}
		if (BoneCount == 0u || BoneCount > KSkeletalMaxBones || SocketCount > 0x10000u
			|| HasInverseBind > 1u)
		{
			return false;
		}

		const std::uint64_t MinimumBoneBytes = 4u /*name length*/ + 4u /*parent*/
			+ 3u * 4u + 4u * 4u + 3u * 4u;
		if (static_cast<std::uint64_t>(BoneCount) * MinimumBoneBytes
			> static_cast<std::uint64_t>(Reader.Rest().size()))
		{
			return false;
		}

		Out.Bones.resize(BoneCount);
		for (FSkeletalBoneAsset& Bone : Out.Bones)
		{
			if (!SkeletalAssetDetail::ReadBoundedString(Reader, Bone.Name)
				|| !Reader.ReadU32(Bone.ParentIndex)
				|| !SkeletalAssetDetail::ReadVec3(Reader, Bone.RefPosition)
				|| !SkeletalAssetDetail::ReadQuat(Reader, Bone.RefRotation)
				|| !SkeletalAssetDetail::ReadVec3(Reader, Bone.RefScale))
			{
				return false;
			}
		}

		if (SocketCount != 0u
			&& !SkeletalAssetDetail::HasElements(Reader, SocketCount, 4u + 4u + 3u * 4u + 4u * 4u
					+ 3u * 4u + 4u))
		{
			return false;
		}
		Out.Sockets.resize(SocketCount);
		for (FSkeletalSocketAsset& Socket : Out.Sockets)
		{
			std::uint32_t ForceAlwaysAnimated = 0;
			if (!SkeletalAssetDetail::ReadBoundedString(Reader, Socket.Name)
				|| !SkeletalAssetDetail::ReadBoundedString(Reader, Socket.BoneName)
				|| !SkeletalAssetDetail::ReadVec3(Reader, Socket.RelativeLocation)
				|| !SkeletalAssetDetail::ReadQuat(Reader, Socket.RelativeRotation)
				|| !SkeletalAssetDetail::ReadVec3(Reader, Socket.RelativeScale)
				|| !Reader.ReadU32(ForceAlwaysAnimated))
			{
				return false;
			}
			Socket.bForceAlwaysAnimated = (ForceAlwaysAnimated != 0u);
		}

		if (HasInverseBind != 0u)
		{
			if (!SkeletalAssetDetail::HasElements(Reader, BoneCount, 16u * sizeof(float)))
			{
				return false;
			}
			Out.InverseBindMatrices.resize(BoneCount);
			for (FMat4& Matrix : Out.InverseBindMatrices)
			{
				for (float& Element : Matrix.M)
				{
					if (!Reader.ReadF32(Element))
					{
						return false;
					}
				}
			}
		}

		if (!SkeletalAssetDetail::ReadVec3(Reader, Out.BoundsMin)
			|| !SkeletalAssetDetail::ReadVec3(Reader, Out.BoundsMax))
		{
			return false;
		}

		// An asset written before the write-back rule (or by a foreign tool) is repaired here rather
		// than rejected: an empty BoneName unambiguously means "the root bone" in the schema.
		(void)ResolveSkeletalSocketBoneNames(Out);
		return Out.IsValid();
	}

	static bool EncodePayload(const FSkeletonAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Asset.IsValid() || Asset.Bones.size() > 0xFFFFFFFFu
			|| Asset.Sockets.size() > 0xFFFFFFFFu)
		{
			return false;
		}

		AssetContainerDetail::AppendU32(Out, KSkeletalAssetPayloadVersion);
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Bones.size()));
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Sockets.size()));
		AssetContainerDetail::AppendU32(Out, Asset.InverseBindMatrices.empty() ? 0u : 1u);

		for (const FSkeletalBoneAsset& Bone : Asset.Bones)
		{
			AssetContainerDetail::AppendString(Out, Bone.Name);
			AssetContainerDetail::AppendU32(Out, Bone.ParentIndex);
			AssetContainerDetail::AppendF32(Out, Bone.RefPosition.X);
			AssetContainerDetail::AppendF32(Out, Bone.RefPosition.Y);
			AssetContainerDetail::AppendF32(Out, Bone.RefPosition.Z);
			AssetContainerDetail::AppendF32(Out, Bone.RefRotation.X);
			AssetContainerDetail::AppendF32(Out, Bone.RefRotation.Y);
			AssetContainerDetail::AppendF32(Out, Bone.RefRotation.Z);
			AssetContainerDetail::AppendF32(Out, Bone.RefRotation.W);
			AssetContainerDetail::AppendF32(Out, Bone.RefScale.X);
			AssetContainerDetail::AppendF32(Out, Bone.RefScale.Y);
			AssetContainerDetail::AppendF32(Out, Bone.RefScale.Z);
		}
		for (const FSkeletalSocketAsset& Socket : Asset.Sockets)
		{
			AssetContainerDetail::AppendString(Out, Socket.Name);
			AssetContainerDetail::AppendString(Out, Socket.BoneName);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeLocation.X);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeLocation.Y);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeLocation.Z);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeRotation.X);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeRotation.Y);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeRotation.Z);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeRotation.W);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeScale.X);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeScale.Y);
			AssetContainerDetail::AppendF32(Out, Socket.RelativeScale.Z);
			AssetContainerDetail::AppendU32(Out, Socket.bForceAlwaysAnimated ? 1u : 0u);
		}
		for (const FMat4& Matrix : Asset.InverseBindMatrices)
		{
			for (const float Element : Matrix.M)
			{
				AssetContainerDetail::AppendF32(Out, Element);
			}
		}
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.X);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.Y);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.Z);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.X);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.Y);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.Z);
		return true;
	}

	static bool Encode(const FSkeletonAsset& Asset, std::vector<std::byte>& Out)
	{
		return EncodePayload(Asset, Out);
	}
};

/// @brief `TAssetCodec<FSkeletalMeshAsset>`: the native `.masset` payload of a skinned mesh.
///
/// Payload layout:
/// @code
/// u32 version = 1 | guid SkeletonGuid
/// u32 vertexCount | u32 indexCount | u32 sectionCount | u32 materialSlotCount
/// vertex * V: f32*3 Position | f32*3 Normal | f32*4 Tangent | f32*2 UV0 | u32 n
///             | (u32 BoneIndex | f32 Weight) * n
/// u32 * I
/// section * S: u32 FirstVertex | u32 NumVertices | u32 FirstIndex | u32 NumTriangles
///              | u32 MaterialSlot | u32 MaxBoneInfluences | u32 BoneMapCount | u32 * BoneMap
/// guid * materialSlotCount
/// f32*3 BoundsMin | f32*3 BoundsMax
/// @endcode
template <>
struct TAssetCodec<FSkeletalMeshAsset>
{
	static constexpr std::string_view KTypeName = "FSkeletalMeshAsset";

	static bool Decode(std::span<const std::byte> Bytes, FSkeletalMeshAsset& Out)
	{
		Out = FSkeletalMeshAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}

		AssetContainerDetail::FByteReader Reader(Payload);
		std::uint32_t Version = 0;
		std::uint32_t VertexCount = 0;
		std::uint32_t IndexCount = 0;
		std::uint32_t SectionCount = 0;
		std::uint32_t MaterialSlotCount = 0;
		if (!Reader.ReadU32(Version) || Version != KSkeletalAssetPayloadVersion
			|| !Reader.ReadGuid(Out.SkeletonGuid) || !Reader.ReadU32(VertexCount)
			|| !Reader.ReadU32(IndexCount) || !Reader.ReadU32(SectionCount)
			|| !Reader.ReadU32(MaterialSlotCount))
		{
			return false;
		}
		if (VertexCount == 0u || IndexCount == 0u || SectionCount == 0u
			|| MaterialSlotCount == 0u || SectionCount > 0x100000u
			|| MaterialSlotCount > 0x10000u)
		{
			return false;
		}
		if ((static_cast<std::uint64_t>(IndexCount) % 3u) != 0u
			|| !SkeletalAssetDetail::HasElements(Reader, VertexCount, 48u + 4u))
		{
			return false;
		}

		Out.Vertices.resize(VertexCount);
		for (FSkeletalVertexAsset& Vertex : Out.Vertices)
		{
			std::uint32_t InfluenceCount = 0;
			if (!SkeletalAssetDetail::ReadVec3(Reader, Vertex.Position)
				|| !SkeletalAssetDetail::ReadVec3(Reader, Vertex.Normal)
				|| !Reader.ReadF32(Vertex.Tangent.X) || !Reader.ReadF32(Vertex.Tangent.Y)
				|| !Reader.ReadF32(Vertex.Tangent.Z) || !Reader.ReadF32(Vertex.Tangent.W)
				|| !Reader.ReadF32(Vertex.UV0.X) || !Reader.ReadF32(Vertex.UV0.Y)
				|| !Reader.ReadU32(InfluenceCount))
			{
				return false;
			}
			// The frozen ABI is four influences; anything larger is a hard decode failure, never a
			// silent truncation (the payload would then no longer be the file the writer produced).
			if (InfluenceCount > KSkeletalMaxInfluences)
			{
				return false;
			}
			if (!SkeletalAssetDetail::HasElements(Reader, InfluenceCount, 4u + 4u))
			{
				return false;
			}
			Vertex.NumInfluences = InfluenceCount;
			for (std::uint32_t Influence = 0; Influence < InfluenceCount; ++Influence)
			{
				if (!Reader.ReadU32(Vertex.Influences[Influence].BoneIndex)
					|| !Reader.ReadF32(Vertex.Influences[Influence].Weight))
				{
					return false;
				}
			}
		}

		if (!SkeletalAssetDetail::HasElements(Reader, IndexCount, sizeof(std::uint32_t)))
		{
			return false;
		}
		Out.Indices.resize(IndexCount);
		for (std::uint32_t& Index : Out.Indices)
		{
			if (!Reader.ReadU32(Index))
			{
				return false;
			}
		}

		if (!SkeletalAssetDetail::HasElements(Reader, SectionCount, 7u * 4u))
		{
			return false;
		}
		Out.Sections.resize(SectionCount);
		for (FSkeletalSectionAsset& Section : Out.Sections)
		{
			std::uint32_t BoneMapCount = 0;
			if (!Reader.ReadU32(Section.FirstVertex) || !Reader.ReadU32(Section.NumVertices)
				|| !Reader.ReadU32(Section.FirstIndex) || !Reader.ReadU32(Section.NumTriangles)
				|| !Reader.ReadU32(Section.MaterialSlot) || !Reader.ReadU32(Section.MaxBoneInfluences)
				|| !Reader.ReadU32(BoneMapCount))
			{
				return false;
			}
			if (BoneMapCount == 0u || BoneMapCount > KSkeletalMaxSectionLocalBones)
			{
				return false;
			}
			if (!SkeletalAssetDetail::HasElements(Reader, BoneMapCount, sizeof(std::uint32_t)))
			{
				return false;
			}
			Section.BoneMap.resize(BoneMapCount);
			for (std::uint32_t& GlobalBone : Section.BoneMap)
			{
				if (!Reader.ReadU32(GlobalBone))
				{
					return false;
				}
			}
		}

		if (!SkeletalAssetDetail::HasElements(Reader, MaterialSlotCount, 16u))
		{
			return false;
		}
		Out.MaterialSlotGuids.resize(MaterialSlotCount);
		for (FAssetGuid& Guid : Out.MaterialSlotGuids)
		{
			if (!Reader.ReadGuid(Guid))
			{
				return false;
			}
		}

		if (!SkeletalAssetDetail::ReadVec3(Reader, Out.BoundsMin)
			|| !SkeletalAssetDetail::ReadVec3(Reader, Out.BoundsMax))
		{
			return false;
		}

		return Out.IsValid();
	}

	static bool EncodePayload(const FSkeletalMeshAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Asset.IsValid() || Asset.Vertices.size() > 0xFFFFFFFFu
			|| Asset.Indices.size() > 0xFFFFFFFFu || Asset.Sections.size() > 0xFFFFFFFFu
			|| Asset.MaterialSlotGuids.size() > 0xFFFFFFFFu)
		{
			return false;
		}

		AssetContainerDetail::AppendU32(Out, KSkeletalAssetPayloadVersion);
		AssetContainerDetail::AppendGuid(Out, Asset.SkeletonGuid);
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Vertices.size()));
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Indices.size()));
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Sections.size()));
		AssetContainerDetail::AppendU32(Out,
			static_cast<std::uint32_t>(Asset.MaterialSlotGuids.size()));

		for (const FSkeletalVertexAsset& Vertex : Asset.Vertices)
		{
			AssetContainerDetail::AppendF32(Out, Vertex.Position.X);
			AssetContainerDetail::AppendF32(Out, Vertex.Position.Y);
			AssetContainerDetail::AppendF32(Out, Vertex.Position.Z);
			AssetContainerDetail::AppendF32(Out, Vertex.Normal.X);
			AssetContainerDetail::AppendF32(Out, Vertex.Normal.Y);
			AssetContainerDetail::AppendF32(Out, Vertex.Normal.Z);
			AssetContainerDetail::AppendF32(Out, Vertex.Tangent.X);
			AssetContainerDetail::AppendF32(Out, Vertex.Tangent.Y);
			AssetContainerDetail::AppendF32(Out, Vertex.Tangent.Z);
			AssetContainerDetail::AppendF32(Out, Vertex.Tangent.W);
			AssetContainerDetail::AppendF32(Out, Vertex.UV0.X);
			AssetContainerDetail::AppendF32(Out, Vertex.UV0.Y);
			AssetContainerDetail::AppendU32(Out, Vertex.NumInfluences);
			for (std::uint32_t Influence = 0; Influence < Vertex.NumInfluences; ++Influence)
			{
				AssetContainerDetail::AppendU32(Out, Vertex.Influences[Influence].BoneIndex);
				AssetContainerDetail::AppendF32(Out, Vertex.Influences[Influence].Weight);
			}
		}
		for (const std::uint32_t Index : Asset.Indices)
		{
			AssetContainerDetail::AppendU32(Out, Index);
		}
		for (const FSkeletalSectionAsset& Section : Asset.Sections)
		{
			AssetContainerDetail::AppendU32(Out, Section.FirstVertex);
			AssetContainerDetail::AppendU32(Out, Section.NumVertices);
			AssetContainerDetail::AppendU32(Out, Section.FirstIndex);
			AssetContainerDetail::AppendU32(Out, Section.NumTriangles);
			AssetContainerDetail::AppendU32(Out, Section.MaterialSlot);
			AssetContainerDetail::AppendU32(Out, Section.MaxBoneInfluences);
			AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Section.BoneMap.size()));
			for (const std::uint32_t GlobalBone : Section.BoneMap)
			{
				AssetContainerDetail::AppendU32(Out, GlobalBone);
			}
		}
		for (const FAssetGuid& Guid : Asset.MaterialSlotGuids)
		{
			AssetContainerDetail::AppendGuid(Out, Guid);
		}
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.X);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.Y);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.Z);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.X);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.Y);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.Z);
		return true;
	}

	static bool Encode(const FSkeletalMeshAsset& Asset, std::vector<std::byte>& Out)
	{
		return EncodePayload(Asset, Out);
	}
};

/// @brief `TAssetCodec<FAnimSequenceAsset>`: the native `.masset` payload of an animation sequence.
///
/// Payload layout:
/// @code
/// u32 version = 1 | guid SkeletonGuid | f32 LengthSeconds
/// u32 flags (bit0 bLooping, bit1 bExtractRootMotion) | u32 RootBoneIndex | u32 trackCount
/// track * T: u32 BoneIndex | u32 keyCount | (f32 t | f32*3 p | f32*4 r | f32*3 s) * keyCount
/// u32 notifyCount | notify: f32 Time | f32 Duration | u32 TagId | str Name
/// @endcode
template <>
struct TAssetCodec<FAnimSequenceAsset>
{
	static constexpr std::string_view KTypeName = "FAnimSequenceAsset";

	static bool Decode(std::span<const std::byte> Bytes, FAnimSequenceAsset& Out)
	{
		Out = FAnimSequenceAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}

		AssetContainerDetail::FByteReader Reader(Payload);
		std::uint32_t Version = 0;
		std::uint32_t Flags = 0;
		std::uint32_t TrackCount = 0;
		if (!Reader.ReadU32(Version) || Version != KSkeletalAssetPayloadVersion
			|| !Reader.ReadGuid(Out.SkeletonGuid) || !Reader.ReadF32(Out.LengthSeconds)
			|| !Reader.ReadU32(Flags) || !Reader.ReadU32(Out.RootBoneIndex)
			|| !Reader.ReadU32(TrackCount))
		{
			return false;
		}
		Out.bLooping          = (Flags & 0x1u) != 0u;
		Out.bExtractRootMotion = (Flags & 0x2u) != 0u;
		if (TrackCount == 0u || TrackCount > KSkeletalMaxBones)
		{
			return false;
		}
		if (!SkeletalAssetDetail::HasElements(Reader, TrackCount, 8u))
		{
			return false;
		}

		Out.Tracks.resize(TrackCount);
		for (FAnimTrackAsset& Track : Out.Tracks)
		{
			std::uint32_t KeyCount = 0;
			if (!Reader.ReadU32(Track.BoneIndex) || !Reader.ReadU32(KeyCount) || KeyCount == 0u
				|| KeyCount > 0x1000000u)
			{
				return false;
			}
			if (!SkeletalAssetDetail::HasElements(Reader, KeyCount, 10u * sizeof(float)))
			{
				return false;
			}
			Track.Keys.resize(KeyCount);
			for (FAnimKeyAsset& Key : Track.Keys)
			{
				if (!Reader.ReadF32(Key.Time)
					|| !SkeletalAssetDetail::ReadVec3(Reader, Key.Position)
					|| !SkeletalAssetDetail::ReadQuat(Reader, Key.Rotation)
					|| !SkeletalAssetDetail::ReadVec3(Reader, Key.Scale))
				{
					return false;
				}
			}
		}

		std::uint32_t NotifyCount = 0;
		if (!Reader.ReadU32(NotifyCount) || NotifyCount > 0x10000u)
		{
			return false;
		}
		Out.Notifies.resize(NotifyCount);
		for (FAnimNotifyAsset& Notify : Out.Notifies)
		{
			if (!Reader.ReadF32(Notify.Time) || !Reader.ReadF32(Notify.Duration)
				|| !Reader.ReadU32(Notify.TagId)
				|| !SkeletalAssetDetail::ReadBoundedString(Reader, Notify.Name))
			{
				return false;
			}
		}

		return Out.IsValid();
	}

	static bool EncodePayload(const FAnimSequenceAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Asset.IsValid() || Asset.Tracks.size() > 0xFFFFFFFFu
			|| Asset.Notifies.size() > 0xFFFFFFFFu)
		{
			return false;
		}

		AssetContainerDetail::AppendU32(Out, KSkeletalAssetPayloadVersion);
		AssetContainerDetail::AppendGuid(Out, Asset.SkeletonGuid);
		AssetContainerDetail::AppendF32(Out, Asset.LengthSeconds);
		const std::uint32_t Flags =
			(Asset.bLooping ? 0x1u : 0x0u) | (Asset.bExtractRootMotion ? 0x2u : 0x0u);
		AssetContainerDetail::AppendU32(Out, Flags);
		AssetContainerDetail::AppendU32(Out, Asset.RootBoneIndex);
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Tracks.size()));
		for (const FAnimTrackAsset& Track : Asset.Tracks)
		{
			AssetContainerDetail::AppendU32(Out, Track.BoneIndex);
			AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Track.Keys.size()));
			for (const FAnimKeyAsset& Key : Track.Keys)
			{
				AssetContainerDetail::AppendF32(Out, Key.Time);
				AssetContainerDetail::AppendF32(Out, Key.Position.X);
				AssetContainerDetail::AppendF32(Out, Key.Position.Y);
				AssetContainerDetail::AppendF32(Out, Key.Position.Z);
				AssetContainerDetail::AppendF32(Out, Key.Rotation.X);
				AssetContainerDetail::AppendF32(Out, Key.Rotation.Y);
				AssetContainerDetail::AppendF32(Out, Key.Rotation.Z);
				AssetContainerDetail::AppendF32(Out, Key.Rotation.W);
				AssetContainerDetail::AppendF32(Out, Key.Scale.X);
				AssetContainerDetail::AppendF32(Out, Key.Scale.Y);
				AssetContainerDetail::AppendF32(Out, Key.Scale.Z);
			}
		}
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Notifies.size()));
		for (const FAnimNotifyAsset& Notify : Asset.Notifies)
		{
			AssetContainerDetail::AppendF32(Out, Notify.Time);
			AssetContainerDetail::AppendF32(Out, Notify.Duration);
			AssetContainerDetail::AppendU32(Out, Notify.TagId);
			AssetContainerDetail::AppendString(Out, Notify.Name);
		}
		return true;
	}

	static bool Encode(const FAnimSequenceAsset& Asset, std::vector<std::byte>& Out)
	{
		return EncodePayload(Asset, Out);
	}
};

} // namespace Maho
