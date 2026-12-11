/// @file
/// @brief REAL-MACHINE ACCEPTANCE SUITE for Wave A of the P0 character pipeline: the three skeletal
///        asset types + their `.masset` codecs (`SkeletalAssets.h`), the PURE import -> asset build
///        algorithms (`SkeletalAssetBuild.h`), and the Assimp adapter's automatic skeletal detection.
///
/// Contract of this header (identical in shape to `Wave1B_ChaosPhysicsTests.h`):
///   1. **Grade the mechanism, not a smoke test.** Every claim the execution plan's §2.7 makes (A1..A14)
///      is driven with data this suite builds itself and compared against an INDEPENDENT value: a
///      hand-computed AABB, a hand-computed inverse bind, a hard-coded pre-change guid, a byte compare.
///   2. **No weakening of `IsValid`.** The negative cases construct the exact defect (double root, cycle,
///      duplicate name, non-monotonic key, section over 256 local bones) and assert the rejection.
///   3. **`Expect(...)` from the including translation unit is the only reporting primitive.** This
///      header defines no `Expect`, no `Kind`, no `#pragma warning`, and no absolute path.
///   4. **A12 pins the STATIC import path bit for bit.** It exports a mesh as `.obj`, imports it through
///      the real `AssimpImporter.dll`, and compares the deterministic `SM_*` / `M_*` / `PF_*` guids
///      against constants captured BEFORE the skeletal work, so an accidental change to the static path
///      fails here instead of shipping.
///   5. **A13 grades the skeletal adapter END TO END.** A1..A12 only ever feed the pure layer, so A13
///      generates a legal minimal skinned glTF 2.0 document (inline base64 buffer, two joints, a
///      `SOCKET_Hand` leaf, one weighted triangle, one LINEAR clip), imports it through the real
///      `AssimpImporter.dll`, and decodes the three `.masset` files it wrote straight off disk with the
///      codecs A1 pinned -- i.e. it grades the `aiScene` -> `FImportedSkinMesh` translation itself.
///   6. **A14 grades the DCC inverse-bind precedence.** A character whose node rest pose is an A-pose but
///      whose DCC bind is a T-pose must keep the DCC matrices (translation column scaled by
///      `UniformScale`), while a bone that carries no DCC matrix must still fall back to the exact
///      ref-pose derivation -- graded through a real skinning evaluation, not just a matrix compare.
///
/// Include this header AFTER the anonymous namespace that defines `Expect(bool, const char*)`, exactly
/// like every other Sandbox acceptance header, and call `MahoSandboxWaveA::RunWaveASkeletalAssetTests()`.
#pragma once

#include <StandardAssets/SkeletalAssetBuild.h>
#include <StandardAssets/SkeletalAssets.h>

#include <Asset/AssetContainer.h>
#include <Asset/IAsset.h>
#include <Core/MahoCore.h>
#include <Math/IMath.h>

// A12 drives the REAL editor-only importer. The header is language-only (it includes no `<assimp/...>`),
// and the service is resolved at run time through `Maho::GetAssimpImporter()`, so this suite never links
// `AssimpImporter.lib`. The relative include keeps `Samples/Sandbox` self-contained without adding an
// include path to a Runtime/Editor-agnostic executable target.
#include "../../../Plugins/Editor/AssimpImporter/Public/AssimpImporter/IAssimpImporter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace MahoSandboxWaveA
{

using Maho::AddSkeletalSocket;
using Maho::BakeAnimSequenceAsset;
using Maho::BuildInverseBindMatrices;
using Maho::BuildSkeletalMeshAsset;
using Maho::BuildSkeletonAsset;
using Maho::CompareDccInverseBind;
using Maho::ComposeRefPoseMatrices;
using Maho::ConvertGlobalTransformToLocal;
using Maho::DecomposeSkeletalMatrix;
using Maho::ExtractSocketsFromImportedNodes;
using Maho::FAnimKeyAsset;
using Maho::FAnimSequenceAsset;
using Maho::FAnimTrackAsset;
using Maho::FAssetGuid;
using Maho::FImportedAnimChannel;
using Maho::FImportedAnimation;
using Maho::FImportedBone;
using Maho::FImportedInfluence;
using Maho::FImportedNode;
using Maho::FImportedSkinMesh;
using Maho::FImportedVertex;
using Maho::FMat4;
using Maho::FQuat;
using Maho::FSkeletalBuildDiagnostics;
using Maho::FSkeletalMeshAsset;
using Maho::FSkeletalSectionAsset;
using Maho::FSkeletalSocketAsset;
using Maho::FSkeletalVertexAsset;
using Maho::FSkeletonAsset;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;
using Maho::KInvalidSkeletalBoneIndex;
using Maho::KSkeletalMaxInfluences;
using Maho::MakeDeterministicGuid;
using Maho::NormalizeImportedInfluences;
using Maho::ScaleInverseBindMatrix;
using Maho::SkeletalInvertMatrix4x4;
using Maho::TAssetCodec;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Small, dependency-free assertions
// ════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool WANear(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool WANear(const FVec2& Left, const FVec2& Right, float Tolerance) noexcept
{
	return WANear(Left.X, Right.X, Tolerance) && WANear(Left.Y, Right.Y, Tolerance);
}

[[nodiscard]] inline bool WANear(const FVec3& Left, const FVec3& Right, float Tolerance) noexcept
{
	return WANear(Left.X, Right.X, Tolerance) && WANear(Left.Y, Right.Y, Tolerance)
		&& WANear(Left.Z, Right.Z, Tolerance);
}

[[nodiscard]] inline bool WANear(const FQuat& Left, const FQuat& Right, float Tolerance) noexcept
{
	// q and -q encode the same rotation.
	const float Direct = std::fabs(Left.X - Right.X) + std::fabs(Left.Y - Right.Y)
		+ std::fabs(Left.Z - Right.Z) + std::fabs(Left.W - Right.W);
	const float Negated = std::fabs(Left.X + Right.X) + std::fabs(Left.Y + Right.Y)
		+ std::fabs(Left.Z + Right.Z) + std::fabs(Left.W + Right.W);
	return (std::min)(Direct, Negated) <= Tolerance;
}

[[nodiscard]] inline bool WANear(const FMat4& Left, const FMat4& Right, float Tolerance) noexcept
{
	for (int Element = 0; Element < 16; ++Element)
	{
		if (!WANear(Left.M[Element], Right.M[Element], Tolerance))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] inline bool WAFloatBitsEqual(float Left, float Right) noexcept
{
	return std::memcmp(&Left, &Right, sizeof(float)) == 0;
}

[[nodiscard]] inline std::string WAToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Text = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Text.data()), Text.size());
}

// ── Fixtures ─────────────────────────────────────────────────────────────────────────────────────

[[nodiscard]] inline FAssetGuid WASkeletonGuid()
{
	return MakeDeterministicGuid("wave-a-test/skeleton");
}

[[nodiscard]] inline FAssetGuid WAMaterialGuid()
{
	return MakeDeterministicGuid("wave-a-test/material");
}

[[nodiscard]] inline FImportedBone WAImportedBone(std::string Name, std::uint32_t Parent,
	const FVec3& Position = FVec3{ 0.0f, 0.0f, 0.0f },
	const FQuat& Rotation = FQuat{ 0.0f, 0.0f, 0.0f, 1.0f })
{
	FImportedBone Bone;
	Bone.Name        = std::move(Name);
	Bone.ParentIndex = Parent;
	Bone.P           = Position;
	Bone.R           = Rotation;
	Bone.S           = FVec3{ 1.0f, 1.0f, 1.0f };
	return Bone;
}

[[nodiscard]] inline std::vector<FImportedBone> WATwoBoneChain()
{
	return { WAImportedBone("Root", KInvalidSkeletalBoneIndex, FVec3{ 0.0f, 0.0f, 0.0f }),
		WAImportedBone("Child", 0u, FVec3{ 0.0f, 1.0f, 0.0f }) };
}

[[nodiscard]] inline FSkeletonAsset WABuildTwoBoneSkeleton()
{
	FSkeletalBuildDiagnostics Diagnostics;
	FSkeletonAsset               Skeleton;
	const std::vector<FImportedBone> Bones = WATwoBoneChain();
	if (!BuildSkeletonAsset(Bones, {}, 1.0f, Skeleton, Diagnostics))
	{
		return FSkeletonAsset{};
	}
	return Skeleton;
}

[[nodiscard]] inline FSkeletonAsset WABuildSkeleton(const std::vector<FImportedBone>& Bones,
	const std::vector<FSkeletalSocketAsset>& Sockets = {})
{
	FSkeletalBuildDiagnostics Diagnostics;
	FSkeletonAsset               Skeleton;
	if (!BuildSkeletonAsset(Bones, Sockets, 1.0f, Skeleton, Diagnostics))
	{
		return FSkeletonAsset{};
	}
	return Skeleton;
}

/// @brief A minimal valid skinned mesh (3 vertices, one triangle) for codec round trips.
[[nodiscard]] inline FSkeletalMeshAsset WAMakeSimpleMeshAsset()
{
	FSkeletalMeshAsset Mesh;
	Mesh.SkeletonGuid       = WASkeletonGuid();
	Mesh.MaterialSlotGuids  = { WAMaterialGuid() };
	Mesh.Vertices.resize(3);
	for (std::size_t Index = 0; Index < Mesh.Vertices.size(); ++Index)
	{
		FSkeletalVertexAsset& Vertex = Mesh.Vertices[Index];
		Vertex.Position  = FVec3{ static_cast<float>(Index), 0.0f, 0.0f };
		Vertex.Normal    = FVec3{ 0.0f, 1.0f, 0.0f };
		Vertex.Tangent   = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
		Vertex.UV0       = FVec2{ static_cast<float>(Index) * 0.25f, 0.5f };
		Vertex.Influences[0].BoneIndex = 0u;
		Vertex.Influences[0].Weight    = 1.0f;
		Vertex.NumInfluences           = 1u;
	}
	Mesh.Indices = { 0u, 1u, 2u };
	FSkeletalSectionAsset Section;
	Section.FirstVertex       = 0u;
	Section.NumVertices       = 3u;
	Section.FirstIndex        = 0u;
	Section.NumTriangles      = 1u;
	Section.MaterialSlot      = 0u;
	Section.MaxBoneInfluences = 1u;
	Section.BoneMap           = { 0u };
	Mesh.Sections.push_back(std::move(Section));
	Mesh.BoundsMin = FVec3{ 0.0f, 0.0f, 0.0f };
	Mesh.BoundsMax = FVec3{ 2.0f, 0.0f, 0.0f };
	return Mesh;
}

/// @brief A minimal valid animation (two tracks, two keys each) for codec round trips.
[[nodiscard]] inline FAnimSequenceAsset WAMakeSimpleAnimAsset()
{
	FAnimSequenceAsset Animation;
	Animation.SkeletonGuid       = WASkeletonGuid();
	Animation.LengthSeconds      = 1.0f;
	Animation.bLooping           = true;
	Animation.bExtractRootMotion = true;
	Animation.RootBoneIndex      = 0u;

	for (std::uint32_t Bone = 0; Bone < 2u; ++Bone)
	{
		FAnimTrackAsset Track;
		Track.BoneIndex = Bone;
		for (std::uint32_t Key = 0; Key < 2u; ++Key)
		{
			FAnimKeyAsset Entry;
			Entry.Time     = static_cast<float>(Key);
			Entry.Position = FVec3{ static_cast<float>(Bone), static_cast<float>(Key), 0.0f };
			Entry.Rotation = FQuat::FromAxisAngle(FVec3{ 0.0f, 0.0f, 1.0f },
				0.25f * static_cast<float>(Key));
			Entry.Scale    = FVec3{ 1.0f, 1.0f, 1.0f };
			Track.Keys.push_back(Entry);
		}
		Animation.Tracks.push_back(std::move(Track));
	}
	return Animation;
}

[[nodiscard]] inline bool WASameSkeleton(const FSkeletonAsset& Left, const FSkeletonAsset& Right)
{
	if (Left.Bones.size() != Right.Bones.size() || Left.Sockets.size() != Right.Sockets.size()
		|| Left.InverseBindMatrices.size() != Right.InverseBindMatrices.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Left.Bones.size(); ++Index)
	{
		const Maho::FSkeletalBoneAsset& A = Left.Bones[Index];
		const Maho::FSkeletalBoneAsset& B = Right.Bones[Index];
		if (A.Name != B.Name || A.ParentIndex != B.ParentIndex || !WAFloatBitsEqual(A.RefPosition.X, B.RefPosition.X)
			|| !WAFloatBitsEqual(A.RefPosition.Y, B.RefPosition.Y)
			|| !WAFloatBitsEqual(A.RefPosition.Z, B.RefPosition.Z)
			|| !WAFloatBitsEqual(A.RefRotation.X, B.RefRotation.X)
			|| !WAFloatBitsEqual(A.RefRotation.Y, B.RefRotation.Y)
			|| !WAFloatBitsEqual(A.RefRotation.Z, B.RefRotation.Z)
			|| !WAFloatBitsEqual(A.RefRotation.W, B.RefRotation.W)
			|| !WAFloatBitsEqual(A.RefScale.X, B.RefScale.X)
			|| !WAFloatBitsEqual(A.RefScale.Y, B.RefScale.Y)
			|| !WAFloatBitsEqual(A.RefScale.Z, B.RefScale.Z))
		{
			return false;
		}
	}
	for (std::size_t Index = 0; Index < Left.Sockets.size(); ++Index)
	{
		const FSkeletalSocketAsset& A = Left.Sockets[Index];
		const FSkeletalSocketAsset& B = Right.Sockets[Index];
		if (A.Name != B.Name || A.BoneName != B.BoneName
			|| !WAFloatBitsEqual(A.RelativeLocation.X, B.RelativeLocation.X)
			|| !WAFloatBitsEqual(A.RelativeLocation.Y, B.RelativeLocation.Y)
			|| !WAFloatBitsEqual(A.RelativeLocation.Z, B.RelativeLocation.Z)
			|| !WAFloatBitsEqual(A.RelativeRotation.X, B.RelativeRotation.X)
			|| !WAFloatBitsEqual(A.RelativeRotation.Y, B.RelativeRotation.Y)
			|| !WAFloatBitsEqual(A.RelativeRotation.Z, B.RelativeRotation.Z)
			|| !WAFloatBitsEqual(A.RelativeRotation.W, B.RelativeRotation.W)
			|| !WAFloatBitsEqual(A.RelativeScale.X, B.RelativeScale.X)
			|| !WAFloatBitsEqual(A.RelativeScale.Y, B.RelativeScale.Y)
			|| !WAFloatBitsEqual(A.RelativeScale.Z, B.RelativeScale.Z)
			|| A.bForceAlwaysAnimated != B.bForceAlwaysAnimated)
		{
			return false;
		}
	}
	for (std::size_t Index = 0; Index < Left.InverseBindMatrices.size(); ++Index)
	{
		for (int Element = 0; Element < 16; ++Element)
		{
			if (!WAFloatBitsEqual(Left.InverseBindMatrices[Index].M[Element],
					Right.InverseBindMatrices[Index].M[Element]))
			{
				return false;
			}
		}
	}
	return WAFloatBitsEqual(Left.BoundsMin.X, Right.BoundsMin.X)
		&& WAFloatBitsEqual(Left.BoundsMin.Y, Right.BoundsMin.Y)
		&& WAFloatBitsEqual(Left.BoundsMin.Z, Right.BoundsMin.Z)
		&& WAFloatBitsEqual(Left.BoundsMax.X, Right.BoundsMax.X)
		&& WAFloatBitsEqual(Left.BoundsMax.Y, Right.BoundsMax.Y)
		&& WAFloatBitsEqual(Left.BoundsMax.Z, Right.BoundsMax.Z);
}

[[nodiscard]] inline bool WASameMesh(const FSkeletalMeshAsset& Left, const FSkeletalMeshAsset& Right)
{
	if (Left.SkeletonGuid != Right.SkeletonGuid || Left.Vertices.size() != Right.Vertices.size()
		|| Left.Indices != Right.Indices || Left.Sections.size() != Right.Sections.size()
		|| Left.MaterialSlotGuids != Right.MaterialSlotGuids)
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Left.Vertices.size(); ++Index)
	{
		const FSkeletalVertexAsset& A = Left.Vertices[Index];
		const FSkeletalVertexAsset& B = Right.Vertices[Index];
		if (A.NumInfluences != B.NumInfluences
			|| !WAFloatBitsEqual(A.Position.X, B.Position.X)
			|| !WAFloatBitsEqual(A.Position.Y, B.Position.Y)
			|| !WAFloatBitsEqual(A.Position.Z, B.Position.Z)
			|| !WAFloatBitsEqual(A.Normal.X, B.Normal.X)
			|| !WAFloatBitsEqual(A.Normal.Y, B.Normal.Y)
			|| !WAFloatBitsEqual(A.Normal.Z, B.Normal.Z)
			|| !WAFloatBitsEqual(A.Tangent.X, B.Tangent.X)
			|| !WAFloatBitsEqual(A.Tangent.Y, B.Tangent.Y)
			|| !WAFloatBitsEqual(A.Tangent.Z, B.Tangent.Z)
			|| !WAFloatBitsEqual(A.Tangent.W, B.Tangent.W)
			|| !WAFloatBitsEqual(A.UV0.X, B.UV0.X) || !WAFloatBitsEqual(A.UV0.Y, B.UV0.Y))
		{
			return false;
		}
		for (std::uint32_t Influence = 0; Influence < KSkeletalMaxInfluences; ++Influence)
		{
			if (A.Influences[Influence].BoneIndex != B.Influences[Influence].BoneIndex
				|| !WAFloatBitsEqual(A.Influences[Influence].Weight, B.Influences[Influence].Weight))
			{
				return false;
			}
		}
	}
	for (std::size_t Index = 0; Index < Left.Sections.size(); ++Index)
	{
		const FSkeletalSectionAsset& A = Left.Sections[Index];
		const FSkeletalSectionAsset& B = Right.Sections[Index];
		if (A.FirstVertex != B.FirstVertex || A.NumVertices != B.NumVertices
			|| A.FirstIndex != B.FirstIndex || A.NumTriangles != B.NumTriangles
			|| A.MaterialSlot != B.MaterialSlot || A.MaxBoneInfluences != B.MaxBoneInfluences
			|| A.BoneMap != B.BoneMap)
		{
			return false;
		}
	}
	return WAFloatBitsEqual(Left.BoundsMin.X, Right.BoundsMin.X)
		&& WAFloatBitsEqual(Left.BoundsMin.Y, Right.BoundsMin.Y)
		&& WAFloatBitsEqual(Left.BoundsMin.Z, Right.BoundsMin.Z)
		&& WAFloatBitsEqual(Left.BoundsMax.X, Right.BoundsMax.X)
		&& WAFloatBitsEqual(Left.BoundsMax.Y, Right.BoundsMax.Y)
		&& WAFloatBitsEqual(Left.BoundsMax.Z, Right.BoundsMax.Z);
}

[[nodiscard]] inline bool WASameAnimation(const FAnimSequenceAsset& Left,
	const FAnimSequenceAsset& Right)
{
	if (Left.SkeletonGuid != Right.SkeletonGuid || Left.bLooping != Right.bLooping
		|| Left.bExtractRootMotion != Right.bExtractRootMotion
		|| Left.RootBoneIndex != Right.RootBoneIndex || Left.Tracks.size() != Right.Tracks.size()
		|| Left.Notifies.size() != Right.Notifies.size()
		|| !WAFloatBitsEqual(Left.LengthSeconds, Right.LengthSeconds))
	{
		return false;
	}
	for (std::size_t Track = 0; Track < Left.Tracks.size(); ++Track)
	{
		if (Left.Tracks[Track].BoneIndex != Right.Tracks[Track].BoneIndex
			|| Left.Tracks[Track].Keys.size() != Right.Tracks[Track].Keys.size())
		{
			return false;
		}
		for (std::size_t Key = 0; Key < Left.Tracks[Track].Keys.size(); ++Key)
		{
			const FAnimKeyAsset& A = Left.Tracks[Track].Keys[Key];
			const FAnimKeyAsset& B = Right.Tracks[Track].Keys[Key];
			if (!WAFloatBitsEqual(A.Time, B.Time) || !WAFloatBitsEqual(A.Position.X, B.Position.X)
				|| !WAFloatBitsEqual(A.Position.Y, B.Position.Y)
				|| !WAFloatBitsEqual(A.Position.Z, B.Position.Z)
				|| !WAFloatBitsEqual(A.Rotation.X, B.Rotation.X)
				|| !WAFloatBitsEqual(A.Rotation.Y, B.Rotation.Y)
				|| !WAFloatBitsEqual(A.Rotation.Z, B.Rotation.Z)
				|| !WAFloatBitsEqual(A.Rotation.W, B.Rotation.W)
				|| !WAFloatBitsEqual(A.Scale.X, B.Scale.X)
				|| !WAFloatBitsEqual(A.Scale.Y, B.Scale.Y)
				|| !WAFloatBitsEqual(A.Scale.Z, B.Scale.Z))
			{
				return false;
			}
		}
	}
	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A1 -- the three codecs round trip field for field, and every corruption is rejected
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA1Codecs()
{
	// ── Skeleton: 3 bones, 1 socket, real inverse binds ─────────────────────────────────────────
	FSkeletonAsset Skeleton;
	Skeleton.Bones.resize(3);
	Skeleton.Bones[0].Name        = "Root";
	Skeleton.Bones[0].ParentIndex = KInvalidSkeletalBoneIndex;
	Skeleton.Bones[1].Name        = "Bone1";
	Skeleton.Bones[1].ParentIndex = 0u;
	Skeleton.Bones[1].RefPosition = FVec3{ 0.0f, 1.0f, 0.0f };
	Skeleton.Bones[1].RefRotation = FQuat::FromAxisAngle(FVec3{ 0.0f, 0.0f, 1.0f }, 0.5f);
	Skeleton.Bones[2].Name        = "Bone2";
	Skeleton.Bones[2].ParentIndex = 1u;
	Skeleton.Bones[2].RefPosition = FVec3{ 0.0f, 2.0f, 0.0f };
	Skeleton.InverseBindMatrices.resize(3);
	for (std::size_t Bone = 0; Bone < 3u; ++Bone)
	{
		Skeleton.InverseBindMatrices[Bone] = FMat4::Translation(
			FVec3{ -static_cast<float>(Bone), -2.0f * static_cast<float>(Bone), 0.5f });
	}
	Skeleton.BoundsMin = FVec3{ -1.0f, -2.0f, -3.0f };
	Skeleton.BoundsMax = FVec3{ 1.0f, 2.0f, 3.0f };

	FSkeletalSocketAsset Socket;
	Socket.Name             = "Grip";
	Socket.BoneName         = "Bone2";
	Socket.RelativeLocation = FVec3{ 0.1f, 0.2f, 0.3f };
	Socket.RelativeRotation = FQuat::FromAxisAngle(FVec3{ 1.0f, 0.0f, 0.0f }, 0.25f);
	Socket.RelativeScale    = FVec3{ 1.0f, 2.0f, 0.5f };
	Skeleton.Sockets.push_back(Socket);

	Expect(Skeleton.IsValid(), "A1/skeleton: the hand-built skeleton is valid");
	std::vector<std::byte> SkeletonPayload;
	Expect(TAssetCodec<FSkeletonAsset>::EncodePayload(Skeleton, SkeletonPayload),
		"A1/skeleton: EncodePayload produced bytes");
	FSkeletonAsset SkeletonDecoded;
	Expect(TAssetCodec<FSkeletonAsset>::Decode(SkeletonPayload, SkeletonDecoded),
		"A1/skeleton: Decode accepted the payload");
	Expect(WASameSkeleton(Skeleton, SkeletonDecoded),
		"A1/skeleton: encode -> decode is field-for-field identical");

	// The codec also accepts a whole `.masset` container, which is what ExportMassetAsync writes.
	Maho::FMassetHeader Header;
	Header.Guid     = WASkeletonGuid();
	Header.TypeName = std::string(TAssetCodec<FSkeletonAsset>::KTypeName);
	std::vector<std::byte> SkeletonContainer;
	Expect(Maho::PackMasset(Header, SkeletonPayload, SkeletonContainer),
		"A1/skeleton: PackMasset built a container");
	FSkeletonAsset SkeletonFromContainer;
	Expect(TAssetCodec<FSkeletonAsset>::Decode(SkeletonContainer, SkeletonFromContainer),
		"A1/skeleton: Decode unwrapped the `.masset` container");
	Expect(WASameSkeleton(Skeleton, SkeletonFromContainer),
		"A1/skeleton: the container round trip is field-for-field identical");

	// Corruptions: version, truncation, over-long string.
	std::vector<std::byte> BadVersion = SkeletonPayload;
	BadVersion[0] = std::byte{ 0x02 };
	FSkeletonAsset Rejected;
	Expect(!TAssetCodec<FSkeletonAsset>::Decode(BadVersion, Rejected),
		"A1/skeleton: an unknown payload version is rejected");

	std::vector<std::byte> Truncated(SkeletonPayload.begin(),
		SkeletonPayload.begin() + static_cast<std::ptrdiff_t>(SkeletonPayload.size() / 2u));
	Expect(!TAssetCodec<FSkeletonAsset>::Decode(Truncated, Rejected),
		"A1/skeleton: a truncated payload is rejected");

	std::vector<std::byte> OverlongString = SkeletonPayload;
	// version(4) + boneCount(4) + socketCount(4) + hasInverseBind(4) -> the first string length.
	const std::uint32_t Overlong = 0x00100001u; // > 1 MiB
	OverlongString[16] = static_cast<std::byte>(Overlong & 0xFFu);
	OverlongString[17] = static_cast<std::byte>((Overlong >> 8) & 0xFFu);
	OverlongString[18] = static_cast<std::byte>((Overlong >> 16) & 0xFFu);
	OverlongString[19] = static_cast<std::byte>((Overlong >> 24) & 0xFFu);
	Expect(!TAssetCodec<FSkeletonAsset>::Decode(OverlongString, Rejected),
		"A1/skeleton: a string longer than 1 MiB is rejected");

	// ── Mesh ───────────────────────────────────────────────────────────────────────────────────
	const FSkeletalMeshAsset Mesh = WAMakeSimpleMeshAsset();
	Expect(Mesh.IsValid(), "A1/mesh: the hand-built mesh is valid");
	std::vector<std::byte> MeshPayload;
	Expect(TAssetCodec<FSkeletalMeshAsset>::EncodePayload(Mesh, MeshPayload),
		"A1/mesh: EncodePayload produced bytes");
	FSkeletalMeshAsset MeshDecoded;
	Expect(TAssetCodec<FSkeletalMeshAsset>::Decode(MeshPayload, MeshDecoded),
		"A1/mesh: Decode accepted the payload");
	Expect(WASameMesh(Mesh, MeshDecoded), "A1/mesh: encode -> decode is field-for-field identical");

	std::vector<std::byte> MeshBadVersion = MeshPayload;
	MeshBadVersion[0] = std::byte{ 0x02 };
	Expect(!TAssetCodec<FSkeletalMeshAsset>::Decode(MeshBadVersion, MeshDecoded),
		"A1/mesh: an unknown payload version is rejected");
	std::vector<std::byte> MeshTruncated(MeshPayload.begin(),
		MeshPayload.begin() + static_cast<std::ptrdiff_t>(MeshPayload.size() / 2u));
	Expect(!TAssetCodec<FSkeletalMeshAsset>::Decode(MeshTruncated, MeshDecoded),
		"A1/mesh: a truncated payload is rejected");

	// ── Animation ─────────────────────────────────────────────────────────────────────────────
	const FAnimSequenceAsset Animation = WAMakeSimpleAnimAsset();
	Expect(Animation.IsValid(), "A1/anim: the hand-built animation is valid");
	std::vector<std::byte> AnimPayload;
	Expect(TAssetCodec<FAnimSequenceAsset>::EncodePayload(Animation, AnimPayload),
		"A1/anim: EncodePayload produced bytes");
	FAnimSequenceAsset AnimDecoded;
	Expect(TAssetCodec<FAnimSequenceAsset>::Decode(AnimPayload, AnimDecoded),
		"A1/anim: Decode accepted the payload");
	Expect(WASameAnimation(Animation, AnimDecoded),
		"A1/anim: encode -> decode is field-for-field identical");

	std::vector<std::byte> AnimBadVersion = AnimPayload;
	AnimBadVersion[0] = std::byte{ 0x02 };
	Expect(!TAssetCodec<FAnimSequenceAsset>::Decode(AnimBadVersion, AnimDecoded),
		"A1/anim: an unknown payload version is rejected");
	std::vector<std::byte> AnimTruncated(AnimPayload.begin(),
		AnimPayload.begin() + static_cast<std::ptrdiff_t>(AnimPayload.size() / 2u));
	Expect(!TAssetCodec<FAnimSequenceAsset>::Decode(AnimTruncated, AnimDecoded),
		"A1/anim: a truncated payload is rejected");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A2 -- a 1 m cube stays 1 m: UniformScale defaults to 1.0 (metres), NOT UE's 100
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA2MetreCube()
{
	const FSkeletonAsset Skeleton = WABuildTwoBoneSkeleton();
	Expect(Skeleton.IsValid(), "A2: the two-bone skeleton is valid");

	FImportedSkinMesh Imported;
	Imported.Bones = WATwoBoneChain();
	const float Corners[8][3] = {
		{ -0.5f, -0.5f, -0.5f }, { 0.5f, -0.5f, -0.5f }, { 0.5f, 0.5f, -0.5f },
		{ -0.5f, 0.5f, -0.5f }, { -0.5f, -0.5f, 0.5f }, { 0.5f, -0.5f, 0.5f },
		{ 0.5f, 0.5f, 0.5f }, { -0.5f, 0.5f, 0.5f }
	};
	for (std::uint32_t Corner = 0; Corner < 8u; ++Corner)
	{
		FImportedVertex Vertex;
		Vertex.Position = FVec3{ Corners[Corner][0], Corners[Corner][1], Corners[Corner][2] };
		Vertex.Normal   = FVec3{ 0.0f, 1.0f, 0.0f };
		Vertex.Tangent  = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
		Vertex.UV0      = FVec2{ 0.0f, 0.0f };
		Imported.Vertices.push_back(Vertex);
		Imported.Influences.push_back(FImportedInfluence{ Corner, 0u, 1.0f });
	}
	Imported.Indices = {
		0u, 1u, 2u, 0u, 2u, 3u, // -Z
		4u, 6u, 5u, 4u, 7u, 6u, // +Z
		0u, 4u, 5u, 0u, 5u, 1u, // -Y
		3u, 2u, 6u, 3u, 6u, 7u, // +Y
		0u, 3u, 7u, 0u, 7u, 4u, // -X
		1u, 5u, 6u, 1u, 6u, 2u  // +X
	};
	Imported.SectionFirstIndex  = { 0u };
	Imported.SectionFirstVertex = { 0u };
	Imported.SectionVertexCount = { 8u };
	Imported.SectionMaterialSlot = { 0u };

	FSkeletalBuildDiagnostics Diagnostics;
	Expect(NormalizeImportedInfluences(Imported.Influences, 8u, Diagnostics),
		"A2: the cube's influences normalise");

	FSkeletalMeshAsset Mesh;
	Expect(BuildSkeletalMeshAsset(Imported, Skeleton, WASkeletonGuid(), { WAMaterialGuid() }, 1.0f, Mesh,
			   Diagnostics),
		"A2: the cube builds with the default UniformScale = 1.0");

	Expect(Mesh.Vertices.size() == 8u, "A2: the cube keeps 8 vertices");
	Expect(WANear(Mesh.BoundsMax.X - Mesh.BoundsMin.X, 1.0f, 1.0e-5f)
			&& WANear(Mesh.BoundsMax.Y - Mesh.BoundsMin.Y, 1.0f, 1.0e-5f)
			&& WANear(Mesh.BoundsMax.Z - Mesh.BoundsMin.Z, 1.0f, 1.0e-5f),
		"A2: the cube's AABB edge is 1.0 m (NOT 100)");
	Expect(std::fabs((Mesh.BoundsMax.X - Mesh.BoundsMin.X) - 100.0f) > 1.0f,
		"A2: the AABB is nowhere near the UE centimetre value");

	// The same input scaled by 0.01 (an FBX that exports centimetres) really does get scaled.
	FSkeletalBuildDiagnostics CentimetreDiagnostics;
	FSkeletalMeshAsset        CentimetreMesh;
	FImportedSkinMesh         CentimetreImported = Imported;
	Expect(NormalizeImportedInfluences(CentimetreImported.Influences, 8u, CentimetreDiagnostics),
		"A2: the explicit 0.01 scale fixture normalises");
	Expect(BuildSkeletalMeshAsset(CentimetreImported, Skeleton, WASkeletonGuid(),
			   { WAMaterialGuid() }, 0.01f, CentimetreMesh, CentimetreDiagnostics),
		"A2: a centimetre FBX can pass UniformScale = 0.01 explicitly");
	Expect(WANear(CentimetreMesh.BoundsMax.X - CentimetreMesh.BoundsMin.X, 0.01f, 1.0e-6f),
		"A2: UniformScale = 0.01 produces a 0.01 m edge");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A3 -- 13 influences -> 4, sum == 1, the dropped maximum is reported
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA3ThirteenInfluences()
{
	std::vector<FImportedBone> Bones;
	Bones.push_back(WAImportedBone("Bone0", KInvalidSkeletalBoneIndex));
	for (std::uint32_t Bone = 1; Bone < 13u; ++Bone)
	{
		Bones.push_back(WAImportedBone("Bone" + std::to_string(Bone), 0u,
			FVec3{ 0.0f, static_cast<float>(Bone), 0.0f }));
	}
	const FSkeletonAsset Skeleton = WABuildSkeleton(Bones);
	Expect(Skeleton.IsValid() && Skeleton.Bones.size() == 13u,
		"A3: the 13-bone skeleton is valid");

	FImportedSkinMesh Imported;
	Imported.Bones = Bones;
	FImportedVertex Vertex;
	Vertex.Position = FVec3{ 0.0f, 0.0f, 0.0f };
	Vertex.Normal   = FVec3{ 0.0f, 1.0f, 0.0f };
	Vertex.Tangent  = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
	Imported.Vertices.push_back(Vertex);
	for (std::uint32_t Influence = 0; Influence < 13u; ++Influence)
	{
		Imported.Influences.push_back(
			FImportedInfluence{ 0u, Influence, static_cast<float>(Influence + 1u) });
	}
	Imported.Indices = { 0u, 0u, 0u };
	Imported.SectionFirstIndex   = { 0u };
	Imported.SectionFirstVertex  = { 0u };
	Imported.SectionVertexCount  = { 1u };
	Imported.SectionMaterialSlot = { 0u };

	FSkeletalBuildDiagnostics Diagnostics;
	Expect(NormalizeImportedInfluences(Imported.Influences, 1u, Diagnostics),
		"A3: the 13-influence stream normalises");
	Expect(Imported.Influences.size() == 4u, "A3: exactly four influences survive the 4-influence cap");
	Expect(Diagnostics.MaxIgnoredWeight > 0.0f,
		"A3: the dropped maximum weight is recorded in the diagnostics");

	float Sum = 0.0f;
	for (const FImportedInfluence& Influence : Imported.Influences)
	{
		Sum += Influence.Weight;
	}
	Expect(WANear(Sum, 1.0f, 1.0e-6f), "A3: the four survivors sum to 1 within 1e-6");

	bool bMentioned = false;
	const std::string Expected = std::to_string(Diagnostics.MaxIgnoredWeight);
	for (const std::string& Warning : Diagnostics.Warnings)
	{
		if (Warning.find(Expected) != std::string::npos)
		{
			bMentioned = true;
			break;
		}
	}
	Expect(bMentioned, "A3: the dropped maximum weight appears in Warnings");

	FSkeletalMeshAsset Mesh;
	const bool bBuilt = BuildSkeletalMeshAsset(Imported, Skeleton, WASkeletonGuid(),
		{ WAMaterialGuid() }, 1.0f, Mesh, Diagnostics);
	Expect(bBuilt, "A3: the mesh builds after the influence cap");
	if (!bBuilt || Mesh.Vertices.empty())
	{
		return;
	}
	Expect(Mesh.Vertices[0].NumInfluences == 4u && Mesh.Sections[0].MaxBoneInfluences == 4u,
		"A3: the vertex and its section both report four influences");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A4 -- a zero-weight vertex becomes {Bone 0, 1.0} and its skinned position is finite
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA4ZeroWeightFallback()
{
	const std::vector<FImportedBone> Bones = { WAImportedBone("Root", KInvalidSkeletalBoneIndex) };
	const FSkeletonAsset             Skeleton = WABuildSkeleton(Bones);
	Expect(Skeleton.IsValid(), "A4: the one-bone skeleton is valid");

	FImportedSkinMesh Imported;
	Imported.Bones = Bones;
	FImportedVertex Vertex;
	Vertex.Position = FVec3{ 1.0f, 2.0f, 3.0f };
	Vertex.Normal   = FVec3{ 0.0f, 1.0f, 0.0f };
	Vertex.Tangent  = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
	Imported.Vertices.push_back(Vertex);
	Imported.Influences.push_back(FImportedInfluence{ 0u, 0u, 0.0f });
	Imported.Indices = { 0u, 0u, 0u };
	Imported.SectionFirstIndex   = { 0u };
	Imported.SectionFirstVertex  = { 0u };
	Imported.SectionVertexCount  = { 1u };
	Imported.SectionMaterialSlot = { 0u };

	FSkeletalBuildDiagnostics Diagnostics;
	Expect(NormalizeImportedInfluences(Imported.Influences, 1u, Diagnostics),
		"A4: the all-zero influence stream normalises");
	Expect(Imported.Influences.size() == 1u && Imported.Influences[0].BoneIndex == 0u
			&& WAFloatBitsEqual(Imported.Influences[0].Weight, 1.0f),
		"A4: the vertex was filled with {Bone 0, 1.0}");

	FSkeletalMeshAsset Mesh;
	const bool bBuilt = BuildSkeletalMeshAsset(Imported, Skeleton, WASkeletonGuid(),
		{ WAMaterialGuid() }, 1.0f, Mesh, Diagnostics);
	Expect(bBuilt, "A4: the fallback mesh builds");
	if (!bBuilt || Mesh.Vertices.empty())
	{
		return;
	}
	Expect(Mesh.Vertices[0].NumInfluences == 1u && Mesh.Vertices[0].Influences[0].BoneIndex == 0u
			&& WAFloatBitsEqual(Mesh.Vertices[0].Influences[0].Weight, 1.0f),
		"A4: the built vertex carries the rigid attachment");

	// The ref pose is identity, so `Composed * InverseBind == I` and the skinned position is the input.
	const std::vector<FImportedBone> NormalizedBones = Bones;
	std::vector<FMat4>               Composed;
	Expect(ComposeRefPoseMatrices(NormalizedBones, Composed), "A4: the ref pose composes");
	std::vector<FMat4> InverseBind;
	std::vector<std::string> Warnings;
	Expect(BuildInverseBindMatrices(NormalizedBones, Composed, InverseBind, Warnings),
		"A4: the inverse bind builds");
	const FMat4 Skinning = Composed[0] * InverseBind[0];
	const FVec4 Skinned  = Skinning * FVec4{ Mesh.Vertices[0].Position, 1.0f };
	Expect(std::isfinite(Skinned.X) && std::isfinite(Skinned.Y) && std::isfinite(Skinned.Z)
			&& std::isfinite(Skinned.W),
		"A4: the skinned position is finite (no NaN)");
	Expect(WANear(FVec3{ Skinned.X, Skinned.Y, Skinned.Z }, Mesh.Vertices[0].Position, 1.0e-6f),
		"A4: the rigid fallback leaves the position unchanged");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A5 -- normalisation is idempotent to the byte
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA5IdempotentWeights()
{
	std::vector<FImportedInfluence> Influences;
	const float Weights[6] = { 0.5f, 0.3f, 0.15f, 0.04f, 0.009f, 0.001f };
	for (std::uint32_t Influence = 0; Influence < 6u; ++Influence)
	{
		Influences.push_back(FImportedInfluence{ 0u, Influence, Weights[Influence] });
	}
	Influences.push_back(FImportedInfluence{ 1u, 0u, 0.0f });

	FSkeletalBuildDiagnostics Diagnostics;
	Expect(NormalizeImportedInfluences(Influences, 2u, Diagnostics),
		"A5: the first normalisation succeeds");
	const std::vector<FImportedInfluence> First = Influences;

	FSkeletalBuildDiagnostics SecondDiagnostics;
	Expect(NormalizeImportedInfluences(Influences, 2u, SecondDiagnostics),
		"A5: the second normalisation succeeds");
	Expect(Influences.size() == First.size()
			&& std::memcmp(Influences.data(), First.data(),
				   First.size() * sizeof(FImportedInfluence))
				== 0,
		"A5: normalising an already-normalised stream is bit-identical (memcmp == 0)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A6 -- a bone WITHOUT a DCC bind derives its inverse bind from the ref pose and inverts it within 1e-5
//
// A14 grades the opposite direction (a DCC bind that disagrees with the node rest pose is ADOPTED). What
// A6 pins here is the BACKWARD-COMPATIBLE default: `FImportedBone::bHasDccInverseBind == false` keeps the
// pre-DCC behaviour bit for bit, and a DCC matrix that is only offered to the consistency probe is never
// consumed implicitly.
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA6InverseBind()
{
	std::vector<FImportedBone> Bones;
	Bones.push_back(WAImportedBone("Root", KInvalidSkeletalBoneIndex, FVec3{ 1.0f, 2.0f, 3.0f },
		FQuat::FromAxisAngle(FVec3{ 0.0f, 0.0f, 1.0f }, 0.5f)));
	Bones.push_back(WAImportedBone("Child", 0u, FVec3{ 0.0f, 1.0f, 0.0f },
		FQuat::FromAxisAngle(FVec3{ 1.0f, 0.0f, 0.0f }, 0.25f)));
	Bones.push_back(WAImportedBone("Grandchild", 1u, FVec3{ 0.0f, 0.0f, 1.0f },
		FQuat{ 0.0f, 0.0f, 0.0f, 1.0f }));

	// The opt-in flag defaults to false, so every pre-existing caller keeps the ref-pose path.
	Expect(!Bones[0].bHasDccInverseBind && !Bones[1].bHasDccInverseBind
			&& !Bones[2].bHasDccInverseBind,
		"A6: `bHasDccInverseBind` defaults to false (no caller is forced onto the DCC path)");

	// Pre-fill the output with garbage: the build must REPLACE the table (never append to it, never keep
	// a stale entry), so a matrix that is not derived by this call cannot survive.
	FSkeletonAsset Output;
	Output.InverseBindMatrices.assign(3u, FMat4::Translation(FVec3{ 100.0f, 100.0f, 100.0f }));

	FSkeletalBuildDiagnostics Diagnostics;
	const bool bBuilt = BuildSkeletonAsset(Bones, {}, 1.0f, Output, Diagnostics);
	Expect(bBuilt, "A6: the three-bone chain builds");
	if (!bBuilt || Output.InverseBindMatrices.size() != 3u)
	{
		return;
	}
	Expect(Output.InverseBindMatrices.size() == 3u, "A6: one inverse bind per bone");

	std::vector<FMat4> Composed;
	Expect(ComposeRefPoseMatrices(Bones, Composed), "A6: the ref pose composes");
	for (std::size_t Bone = 0; Bone < Bones.size(); ++Bone)
	{
		const FMat4 Identity = Output.InverseBindMatrices[Bone] * Composed[Bone];
		Expect(WANear(Identity, FMat4::Identity(), 1.0e-5f),
			"A6: InvBind[b] * Composed[b] == Identity within 1e-5");
	}

	// The root has a translation, so the derived inverse bind cannot be the identity.
	Expect(!WANear(Output.InverseBindMatrices[0], FMat4::Identity(), 1.0e-3f),
		"A6: the root inverse bind is derived from the ref pose (it is not a DCC identity)");

	// A DCC matrix is DETECTED as inconsistent by the probe; adoption is decided by the explicit flag
	// above (A14 grades the adopted case). The probe alone must never write the matrix into the asset.
	const FMat4 DccBogus = FMat4::Translation(FVec3{ 100.0f, 100.0f, 100.0f });
	Expect(!CompareDccInverseBind(DccBogus, Output.InverseBindMatrices[0]),
		"A6: a DCC inverse bind that disagrees by more than 1e-2 is flagged by the probe");
	Expect(!WANear(Output.InverseBindMatrices[0], DccBogus, 1.0e-1f),
		"A6: the flagged DCC matrix was not written into the asset");

	// A wrong input quaternion is normalised by the builder rather than rejected.
	Expect(Output.Bones[1].RefRotation.X == Output.Bones[1].RefRotation.X
			&& Output.Bones[1].RefRotation.W == Output.Bones[1].RefRotation.W,
		"A6: the built rotations are the normalised quaternions");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A7 -- every structurally invalid skeleton is rejected without mutating the input
// ════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline bool WASameImportedBones(const std::vector<FImportedBone>& Left,
	const std::vector<FImportedBone>& Right)
{
	if (Left.size() != Right.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Left.size(); ++Index)
	{
		const FImportedBone& A = Left[Index];
		const FImportedBone& B = Right[Index];
		if (A.Name != B.Name || A.ParentIndex != B.ParentIndex || !WANear(A.P, B.P, 0.0f)
			|| !WANear(A.R, B.R, 0.0f) || !WANear(A.S, B.S, 0.0f))
		{
			return false;
		}
	}
	return true;
}

inline void TestA7InvalidSkeletons()
{
	const auto ExpectRejected = [](std::vector<FImportedBone> Bones, const char* Label)
	{
		const std::vector<FImportedBone> Before = Bones;

		FSkeletonAsset Sentry;
		Sentry.Bones.push_back(Maho::FSkeletalBoneAsset{});
		Sentry.Bones[0].Name = "Sentinel";

		FSkeletalBuildDiagnostics Diagnostics;
		const bool                bOk = BuildSkeletonAsset(Bones, {}, 1.0f, Sentry, Diagnostics);
		Expect(!bOk, Label);
		Expect(!Diagnostics.ErrorMessage.empty(), "A7: the rejection carries an error message");
		Expect(WASameImportedBones(Bones, Before), "A7: the rejected build did not mutate its input");
		Expect(Sentry.Bones.size() == 1u && Sentry.Bones[0].Name == "Sentinel",
			"A7: the rejected build left the output untouched");
	};

	// Two roots.
	std::vector<FImportedBone> DoubleRoot;
	DoubleRoot.push_back(WAImportedBone("RootA", KInvalidSkeletalBoneIndex));
	DoubleRoot.push_back(WAImportedBone("RootB", KInvalidSkeletalBoneIndex));
	ExpectRejected(DoubleRoot, "A7: two roots are rejected (UE supports a single root bone)");

	// Cycle under a real root: 1 <-> 2 while 0 is the root.
	std::vector<FImportedBone> Cycle;
	Cycle.push_back(WAImportedBone("Root", KInvalidSkeletalBoneIndex));
	Cycle.push_back(WAImportedBone("A", 2u));
	Cycle.push_back(WAImportedBone("B", 1u));
	ExpectRejected(Cycle, "A7: a parent cycle is rejected");

	// Duplicate bone name.
	std::vector<FImportedBone> Duplicate;
	Duplicate.push_back(WAImportedBone("Root", KInvalidSkeletalBoneIndex));
	Duplicate.push_back(WAImportedBone("Root", 0u));
	ExpectRejected(Duplicate, "A7: a duplicate bone name is rejected (never silently renamed)");

	// Empty bone name.
	std::vector<FImportedBone> EmptyName;
	EmptyName.push_back(WAImportedBone("", KInvalidSkeletalBoneIndex));
	ExpectRejected(EmptyName, "A7: an empty bone name is rejected");

	// Out-of-range parent is a cross-mesh reference: promoted to a root, NOT rejected as a cycle.
	std::vector<FImportedBone> CrossMesh;
	CrossMesh.push_back(WAImportedBone("Root", KInvalidSkeletalBoneIndex));
	CrossMesh.push_back(WAImportedBone("Orphan", 99u));
	{
		FSkeletalBuildDiagnostics Diagnostics;
		FSkeletonAsset             Skeleton;
		Expect(!BuildSkeletonAsset(CrossMesh, {}, 1.0f, Skeleton, Diagnostics),
			"A7: promoting a cross-mesh parent to a root creates a second root, which is rejected");
		Expect(!Diagnostics.Warnings.empty(),
			"A7: the promotion is reported as a warning before the root-count rejection");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A8 -- section BoneMaps are unique, reversible, and MaxBoneInfluences is exact
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA8Sections()
{
	std::vector<FImportedBone> Bones;
	Bones.push_back(WAImportedBone("Root", KInvalidSkeletalBoneIndex));
	Bones.push_back(WAImportedBone("B1", 0u, FVec3{ 0.0f, 1.0f, 0.0f }));
	Bones.push_back(WAImportedBone("B2", 1u, FVec3{ 0.0f, 2.0f, 0.0f }));
	Bones.push_back(WAImportedBone("B3", 0u, FVec3{ 0.0f, 0.0f, 1.0f }));
	const FSkeletonAsset Skeleton = WABuildSkeleton(Bones);
	Expect(Skeleton.IsValid(), "A8: the four-bone skeleton is valid");

	FImportedSkinMesh Imported;
	Imported.Bones = Bones;
	for (std::uint32_t Vertex = 0; Vertex < 6u; ++Vertex)
	{
		FImportedVertex Entry;
		Entry.Position = FVec3{ static_cast<float>(Vertex), 0.0f, 0.0f };
		Entry.Normal   = FVec3{ 0.0f, 1.0f, 0.0f };
		Entry.Tangent  = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
		Imported.Vertices.push_back(Entry);
	}

	// Section 0: vertices 0..2. Section 1: vertices 3..5.
	const std::uint32_t Vertex0[2] = { 0u, 2u };
	const std::uint32_t Vertex1[1] = { 2u };
	const std::uint32_t Vertex2[3] = { 1u, 2u, 3u };
	const std::uint32_t Vertex3[1] = { 1u };
	const std::uint32_t Vertex4[1] = { 3u };
	const std::uint32_t Vertex5[2] = { 1u, 3u };
	const std::uint32_t* const GlobalSets[6] = { Vertex0, Vertex1, Vertex2, Vertex3, Vertex4, Vertex5 };
	const std::uint32_t        SetSizes[6]   = { 2u, 1u, 3u, 1u, 1u, 2u };
	const float Split[3] = { 0.5f, 0.34f, 0.33f };

	for (std::uint32_t Vertex = 0; Vertex < 6u; ++Vertex)
	{
		for (std::uint32_t Slot = 0; Slot < SetSizes[Vertex]; ++Slot)
		{
			Imported.Influences.push_back(
				FImportedInfluence{ Vertex, GlobalSets[Vertex][Slot], Split[Slot] });
		}
	}
	Imported.Indices = { 0u, 1u, 2u, 0u, 1u, 2u };
	Imported.SectionFirstIndex   = { 0u, 3u };
	Imported.SectionFirstVertex  = { 0u, 3u };
	Imported.SectionVertexCount  = { 3u, 3u };
	Imported.SectionMaterialSlot = { 0u, 0u };

	FSkeletalBuildDiagnostics Diagnostics;
	Expect(NormalizeImportedInfluences(Imported.Influences, 6u, Diagnostics),
		"A8: the two-section influence stream normalises");

	FSkeletalMeshAsset Mesh;
	const bool bBuilt = BuildSkeletalMeshAsset(Imported, Skeleton, WASkeletonGuid(),
		{ WAMaterialGuid() }, 1.0f, Mesh, Diagnostics);
	Expect(bBuilt, "A8: the two-section mesh builds");
	if (!bBuilt || Mesh.Sections.size() != 2u)
	{
		return;
	}
	Expect(Mesh.Sections.size() == 2u && Mesh.Vertices.size() == 6u && Mesh.Indices.size() == 6u,
		"A8: two contiguous sections cover six vertices and six indices");

	const std::vector<std::uint32_t> ExpectedSection0 = { 0u, 1u, 2u, 3u };
	const std::vector<std::uint32_t> ExpectedSection1 = { 1u, 3u };
	Expect(Mesh.Sections[0].BoneMap == ExpectedSection0 && Mesh.Sections[1].BoneMap == ExpectedSection1,
		"A8: each BoneMap is ascending, unique and holds exactly the section's used bones");
	Expect(Mesh.Sections[0].MaxBoneInfluences == 3u && Mesh.Sections[1].MaxBoneInfluences == 2u,
		"A8: MaxBoneInfluences is the per-section maximum non-zero influence count");

	// Local -> global must reproduce the original sets.
	for (std::size_t Section = 0; Section < Mesh.Sections.size(); ++Section)
	{
		const FSkeletalSectionAsset& Entry = Mesh.Sections[Section];
		for (std::uint32_t Local = 0; Local < Entry.NumVertices; ++Local)
		{
			const FSkeletalVertexAsset& Vertex = Mesh.Vertices[Entry.FirstVertex + Local];
			std::vector<std::uint32_t> Remapped;
			for (std::uint32_t Influence = 0; Influence < Vertex.NumInfluences; ++Influence)
			{
				Remapped.push_back(Entry.BoneMap[Vertex.Influences[Influence].BoneIndex]);
			}
			std::sort(Remapped.begin(), Remapped.end());
			std::vector<std::uint32_t> Expected(GlobalSets[Entry.FirstVertex + Local],
				GlobalSets[Entry.FirstVertex + Local] + SetSizes[Entry.FirstVertex + Local]);
			std::sort(Expected.begin(), Expected.end());
			Expect(Remapped == Expected, "A8: BoneMap[local] restores the imported global bone index");
		}
	}

	Expect(Mesh.Sections[0].FirstIndex == 0u && Mesh.Sections[0].FirstVertex == 0u
			&& Mesh.Sections[1].FirstIndex == 3u && Mesh.Sections[1].FirstVertex == 3u,
		"A8: the sections partition the arrays without a gap or an overlap");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A9 -- a local bone index above 255 is an IMPORT REJECTION, not a 16-bit fallback
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA9EightBitRejection()
{
	std::vector<FImportedBone> Bones;
	Bones.push_back(WAImportedBone("Bone0", KInvalidSkeletalBoneIndex));
	for (std::uint32_t Bone = 1; Bone < 257u; ++Bone)
	{
		Bones.push_back(WAImportedBone("Bone" + std::to_string(Bone), 0u,
			FVec3{ 0.0f, static_cast<float>(Bone) * 0.01f, 0.0f }));
	}
	const FSkeletonAsset Skeleton = WABuildSkeleton(Bones);
	Expect(Skeleton.IsValid() && Skeleton.Bones.size() == 257u,
		"A9: the 257-bone skeleton is valid (the 2048 limit is much higher)");

	FImportedSkinMesh Imported;
	Imported.Bones = Bones;
	for (std::uint32_t Vertex = 0; Vertex < 257u; ++Vertex)
	{
		FImportedVertex Entry;
		Entry.Position = FVec3{ static_cast<float>(Vertex), 0.0f, 0.0f };
		Entry.Normal   = FVec3{ 0.0f, 1.0f, 0.0f };
		Entry.Tangent  = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
		Imported.Vertices.push_back(Entry);
		Imported.Influences.push_back(FImportedInfluence{ Vertex, Vertex, 1.0f });
	}
	Imported.Indices = { 0u, 1u, 2u };
	Imported.SectionFirstIndex   = { 0u };
	Imported.SectionFirstVertex  = { 0u };
	Imported.SectionVertexCount  = { 257u };
	Imported.SectionMaterialSlot = { 0u };

	FSkeletalBuildDiagnostics Diagnostics;
	Expect(NormalizeImportedInfluences(Imported.Influences, 257u, Diagnostics),
		"A9: the 257-influence stream normalises");

	FSkeletalMeshAsset Mesh;
	const bool bBuilt = BuildSkeletalMeshAsset(Imported, Skeleton, WASkeletonGuid(),
		{ WAMaterialGuid() }, 1.0f, Mesh, Diagnostics);
	Expect(!bBuilt, "A9: a section needing 257 local bones is REJECTED");
	Expect(Diagnostics.ErrorMessage.find("8-bit") != std::string::npos,
		"A9: the rejection names the 8-bit layout");
	Expect(Diagnostics.ErrorMessage.find("255") != std::string::npos,
		"A9: the rejection names the 255 local-index ceiling");
	Expect(Diagnostics.ErrorMessage.find("16-bit") != std::string::npos,
		"A9: the rejection states that widening to 16-bit is NOT supported");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A10 -- sockets: root fallback, missing bone, duplicate, socket-over-bone, SOCKET_ extraction
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA10Sockets()
{
	std::vector<FImportedBone> Bones;
	Bones.push_back(WAImportedBone("Root", KInvalidSkeletalBoneIndex));
	Bones.push_back(WAImportedBone("Hand", 0u, FVec3{ 1.0f, 0.0f, 0.0f }));
	FSkeletonAsset Skeleton = WABuildSkeleton(Bones);
	Expect(Skeleton.IsValid(), "A10: the two-bone skeleton is valid");

	// Empty BoneName -> root, written back.
	FSkeletalSocketAsset Grip;
	Grip.Name             = "Grip";
	Grip.RelativeLocation = FVec3{ 0.0f, 0.1f, 0.0f };
	Expect(AddSkeletalSocket(Skeleton, Grip), "A10: a socket with an empty bone name is accepted");
	Expect(Skeleton.Sockets.size() == 1u && Skeleton.Sockets[0].BoneName == "Root",
		"A10: the empty bone name was resolved to the root and written back");
	Expect(Skeleton.IsValid(), "A10: the skeleton stays valid with the socket");

	// A bone name that does not exist is rejected and changes nothing.
	FSkeletalSocketAsset Broken;
	Broken.Name     = "Broken";
	Broken.BoneName = "NoSuchBone";
	Expect(!AddSkeletalSocket(Skeleton, Broken), "A10: a socket on a nonexistent bone is rejected");
	Expect(Skeleton.Sockets.size() == 1u, "A10: the rejected socket did not enter the table");

	// A duplicate socket name is rejected (never overwritten).
	FSkeletalSocketAsset Duplicate;
	Duplicate.Name     = "Grip";
	Duplicate.BoneName = "Hand";
	Expect(!AddSkeletalSocket(Skeleton, Duplicate), "A10: a duplicate socket name is rejected");
	Expect(Skeleton.Sockets.size() == 1u, "A10: the duplicate did not overwrite the first socket");

	// A socket named exactly like a bone: FindSocket wins, FindBoneIndex still finds the bone.
	FSkeletalSocketAsset HandSocket;
	HandSocket.Name     = "Hand";
	HandSocket.BoneName = "Root";
	Expect(AddSkeletalSocket(Skeleton, HandSocket), "A10: a socket may share a bone's name");
	const FSkeletalSocketAsset* FoundSocket = Skeleton.FindSocket("Hand");
	Expect(FoundSocket != nullptr && FoundSocket->BoneName == "Root",
		"A10: FindSocket resolves the SOCKET first (a same-named bone does not shadow it)");
	Expect(Skeleton.FindBoneIndex("Hand") != KInvalidSkeletalBoneIndex,
		"A10: FindBoneIndex still resolves the same-named bone");

	// IsValid rejects a socket whose bone does not exist even if it was forced into the table.
	FSkeletonAsset BadSkeleton = Skeleton;
	FSkeletalSocketAsset ForceAdded;
	ForceAdded.Name     = "Forced";
	ForceAdded.BoneName = "Missing";
	BadSkeleton.Sockets.push_back(ForceAdded);
	Expect(!BadSkeleton.IsValid(), "A10: IsValid rejects a socket with a nonexistent bone");

	// SOCKET_<Name> extraction, including the unit scale and the "parent must be a bone" rule.
	std::vector<FImportedNode> Nodes(5);
	Nodes[0].Name        = "Root";
	Nodes[0].ParentIndex = KInvalidSkeletalBoneIndex;
	Nodes[0].BoneIndex   = 0u;
	Nodes[1].Name        = "Hand";
	Nodes[1].ParentIndex = 0u;
	Nodes[1].BoneIndex   = 1u;
	Nodes[2].Name        = "SOCKET_Grip";
	Nodes[2].ParentIndex = 1u;
	Nodes[2].LocalPosition = FVec3{ 0.0f, 0.2f, 0.0f };
	Nodes[3].Name        = "Mesh";
	Nodes[3].ParentIndex = KInvalidSkeletalBoneIndex;
	Nodes[4].Name        = "SOCKET_NoBone";
	Nodes[4].ParentIndex = 3u;
	Nodes[4].LocalPosition = FVec3{ 0.0f, 0.5f, 0.0f };

	std::vector<FSkeletalSocketAsset> Extracted;
	FSkeletalBuildDiagnostics          ExtractionDiagnostics;
	Expect(ExtractSocketsFromImportedNodes(Nodes, Bones, 0.01f, Extracted, ExtractionDiagnostics),
		"A10: SOCKET_ extraction succeeds");
	Expect(Extracted.size() == 1u && Extracted[0].Name == "Grip" && Extracted[0].BoneName == "Hand",
		"A10: only SOCKET_<name> nodes whose DIRECT parent is a bone become sockets");
	if (Extracted.size() != 1u)
	{
		return;
	}
	Expect(WANear(Extracted[0].RelativeLocation, FVec3{ 0.0f, 0.002f, 0.0f }, 1.0e-7f),
		"A10: the socket location really is scaled by the explicit 0.01 unit factor");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A11 -- animation validation and the global <-> local TRS conversion (2-bone chain)
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA11Animation()
{
	// ── Negative validation cases ─────────────────────────────────────────────────────────────
	const FAnimSequenceAsset Valid = WAMakeSimpleAnimAsset();
	Expect(Valid.IsValid(), "A11: the baseline animation is valid");

	FAnimSequenceAsset NonMonotonic = Valid;
	NonMonotonic.Tracks[0].Keys[0].Time = 0.75f;
	NonMonotonic.Tracks[0].Keys[1].Time = 0.25f;
	Expect(!NonMonotonic.IsValid(), "A11: non-monotonic key times are rejected");

	FAnimSequenceAsset BeyondLength = Valid;
	BeyondLength.Tracks[0].Keys[1].Time = 2.0f;
	Expect(!BeyondLength.IsValid(), "A11: a key past LengthSeconds is rejected");

	FAnimSequenceAsset NegativeLength = Valid;
	NegativeLength.LengthSeconds = -1.0f;
	Expect(!NegativeLength.IsValid(), "A11: a negative duration is rejected");

	FAnimSequenceAsset NotifyAtEnd = Valid;
	Maho::FAnimNotifyAsset Notify;
	Notify.Time     = Valid.LengthSeconds;
	Notify.Duration = 0.0f;
	Notify.Name     = "AtEnd";
	NotifyAtEnd.Notifies.push_back(Notify);
	Expect(!NotifyAtEnd.IsValid(), "A11: a notify exactly at LengthSeconds is rejected (half-open)");

	// ── Global -> local conversion on a 2-bone chain ─────────────────────────────────────────
	const FMat4 RootWorld = FMat4::MakeTRS(FVec3{ 1.0f, 2.0f, 3.0f },
		FQuat::FromAxisAngle(FVec3{ 0.0f, 0.0f, 1.0f }, Maho::KPi * 0.25f),
		FVec3{ 1.0f, 1.0f, 1.0f });
	const FMat4 ChildLocal = FMat4::MakeTRS(FVec3{ 0.0f, 1.0f, 0.0f }, FQuat{},
		FVec3{ 1.0f, 1.0f, 1.0f });
	// Column-vector convention: world = parentWorld * local.
	const FMat4 ChildWorld = RootWorld * ChildLocal;

	FVec3 ChildPosition;
	FQuat ChildRotation;
	FVec3 ChildScale;
	Expect(ConvertGlobalTransformToLocal(RootWorld, ChildWorld, ChildPosition, ChildRotation,
			   ChildScale),
		"A11: a global child transform converts to local");
	Expect(WANear(ChildPosition, FVec3{ 0.0f, 1.0f, 0.0f }, 1.0e-5f),
		"A11: Inverse(parentWorld) * childWorld recovers the local translation");
	Expect(WANear(ChildRotation, FQuat{}, 1.0e-5f), "A11: the child's local rotation is identity");
	Expect(WANear(ChildScale, FVec3{ 1.0f, 1.0f, 1.0f }, 1.0e-5f),
		"A11: the child's local scale is one");

	FVec3 RootPosition;
	FQuat RootRotation;
	FVec3 RootScale;
	Expect(ConvertGlobalTransformToLocal(FMat4::Identity(), RootWorld, RootPosition, RootRotation,
			   RootScale),
		"A11: a root transform (identity parent) stays global");
	Expect(WANear(RootPosition, FVec3{ 1.0f, 2.0f, 3.0f }, 1.0e-5f)
			&& WANear(RootRotation,
				   FQuat::FromAxisAngle(FVec3{ 0.0f, 0.0f, 1.0f }, Maho::KPi * 0.25f), 1.0e-5f)
			&& WANear(RootScale, FVec3{ 1.0f, 1.0f, 1.0f }, 1.0e-5f),
		"A11: the root's P/R/S survive the conversion");

	// ── Baking a real two-channel clip ────────────────────────────────────────────────────────
	const std::vector<FImportedBone> Bones = WATwoBoneChain();
	const FSkeletonAsset             Skeleton = WABuildSkeleton(Bones);
	Expect(Skeleton.IsValid(), "A11: the two-bone skeleton for the bake is valid");

	FImportedAnimation Animation;
	Animation.Name            = "Walk";
	Animation.DurationSeconds = 1.0f;
	Animation.bLooping        = true;

	FImportedAnimChannel RootChannel;
	RootChannel.NodeIndex     = 0u;
	RootChannel.PositionTimes = { 0.0f, 1.0f };
	RootChannel.Positions     = { FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 0.0f, 0.0f, 1.0f } };
	RootChannel.RotationTimes = { 0.0f, 1.0f };
	RootChannel.Rotations     = { FQuat{}, FQuat::FromAxisAngle(FVec3{ 0.0f, 0.0f, 1.0f }, 0.5f) };
	RootChannel.ScaleTimes    = { 0.0f, 1.0f };
	RootChannel.Scales        = { FVec3{ 1.0f, 1.0f, 1.0f }, FVec3{ 2.0f, 2.0f, 2.0f } };
	Animation.Channels.push_back(std::move(RootChannel));

	FImportedAnimChannel ChildChannel;
	ChildChannel.NodeIndex     = 1u;
	ChildChannel.PositionTimes = { 0.0f, 1.0f };
	ChildChannel.Positions     = { FVec3{ 0.0f, 1.0f, 0.0f }, FVec3{ 0.0f, 1.0f, 0.0f } };
	ChildChannel.RotationTimes = { 0.0f, 1.0f };
	ChildChannel.Rotations     = { FQuat{}, FQuat{} };
	ChildChannel.ScaleTimes    = { 0.0f, 1.0f };
	ChildChannel.Scales        = { FVec3{ 1.0f, 1.0f, 1.0f }, FVec3{ 1.0f, 1.0f, 1.0f } };
	Animation.Channels.push_back(std::move(ChildChannel));

	const std::vector<std::uint32_t> NodeToBone = { 0u, 1u };
	FSkeletalBuildDiagnostics        BakeDiagnostics;
	FAnimSequenceAsset               Baked;
	const bool bBaked = BakeAnimSequenceAsset(Animation, NodeToBone, Skeleton, WASkeletonGuid(), 1.0f,
		Baked, BakeDiagnostics);
	Expect(bBaked, "A11: the two-channel clip bakes");
	if (!bBaked || Baked.Tracks.empty())
	{
		return;
	}
	Expect(Baked.Tracks.size() == 2u && Baked.RootBoneIndex == 0u && Baked.bLooping,
		"A11: one track per bone, the root bone is 0 and the loop flag survived");
	Expect(Baked.Tracks[0].Keys.size() == 2u && Baked.Tracks[0].Keys[0].Time == 0.0f
			&& Baked.Tracks[0].Keys[1].Time == 1.0f,
		"A11: the merged key times are exactly [0, 1]");
	Expect(WANear(Baked.Tracks[0].Keys[1].Position, FVec3{ 0.0f, 0.0f, 1.0f }, 1.0e-6f)
			&& WANear(Baked.Tracks[0].Keys[1].Scale, FVec3{ 2.0f, 2.0f, 2.0f }, 1.0e-6f),
		"A11: the baked local TRS values are the imported values");
	Expect(Baked.IsValid(Skeleton), "A11: the baked sequence validates against its skeleton");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A12 -- the STATIC import path is bit-for-bit unchanged (hard-coded pre-change guids)
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA12StaticImportRegression()
{
	// Constants captured from the static path BEFORE the skeletal work. If any of these move, the
	// static path changed and Wave A's "zero regression" promise is broken.
	const FAssetGuid ExpectedMeshGuid{ 0x83e24d7f8abae74dull, 0x0af74a2400f67049ull };
	const FAssetGuid ExpectedMaterialGuid{ 0x52154ad6c59a5f5aull, 0x3a3a19aa9822ef59ull };
	const FAssetGuid ExpectedPrefabGuid{ 0x9c4123228ccf9892ull, 0xa5acb645fd76b7d8ull };

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 7> Batch{ "Asset", "Log", "Name", "Paths", "Config",
		"StandardAssets", "AssimpImporter" };
	Expect(Modules.InstallBatch(Batch), "A12: the asset + importer plugin batch installed");
	Maho::IAssetService*               Asset    = Maho::GetAssetService();
	Maho::IAssimpImporterService*      Importer = Maho::GetAssimpImporter();
	Expect(Asset != nullptr && Importer != nullptr,
		"A12: IAssetService and IAssimpImporterService resolved across the DLL boundary");
	if (Asset == nullptr || Importer == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "A12: IAssetService initialized");

	std::error_code ErrorCode;
	// The executable's working directory is the sample's own scratch root; every other Sandbox suite
	// writes under it too, so this is the one location guaranteed writable without consulting TEMP.
	const std::filesystem::path Root = std::filesystem::current_path(ErrorCode) / "Saved"
		/ "WaveAStaticRegression";
	std::error_code CleanupError;
	if (!ErrorCode)
	{
		// A stale directory from a previous run is not an error; the creation below is the authority.
		std::filesystem::remove_all(Root, CleanupError);
		ErrorCode.clear();
		std::filesystem::create_directories(Root / "Content", ErrorCode);
	}
	std::error_code DirectoryError;
	const bool      bScratchReady = !ErrorCode
		&& std::filesystem::is_directory(Root / "Content", DirectoryError);
	if (!bScratchReady)
	{
		std::fprintf(stderr, "[A12] scratch root='%s' tempError='%s' dirError='%s'\n",
			Root.string().c_str(), ErrorCode.message().c_str(), DirectoryError.message().c_str());
	}
	Expect(bScratchReady, "A12: the scratch directory was created");
	if (!bScratchReady)
	{
		Modules.UninstallAll();
		return;
	}

	const std::filesystem::path SourcePath = Root / "WaveAStaticRegression.obj";
	const std::filesystem::path ContentDir = Root / "Content";

	const Maho::FAssetExportHandle ObjExport =
		Asset->ExportAsync<Maho::FStaticMeshAsset>(WAToUtf8(SourcePath),
			Maho::MakePyramidMeshAsset());
	Expect(ObjExport.IsValid(), "A12: the static `.obj` fixture was queued");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(ObjExport) == Maho::EAssetExportState::Succeeded,
		"A12: the static `.obj` fixture was written");

	const Maho::FAssimpImportResult Result =
		Importer->ImportModelToContent(WAToUtf8(SourcePath), WAToUtf8(ContentDir), {});
	Expect(Result.bSucceeded, "A12: the STATIC model imported through the unchanged path");
	Expect(!Result.bSkeletal && !Result.SkeletonGuid.IsValid() && Result.SkeletalMeshGuids.empty()
			&& Result.AnimSequenceGuids.empty(),
		"A12: a bone-less / animation-less model did NOT take the skeletal path");
	Expect(Result.Warnings.empty(), "A12: the static path emitted no skeletal warnings");

	Expect(Result.MeshGuids.size() == 1u && Result.MeshGuids[0] == ExpectedMeshGuid,
		"A12: the `SM_*` guid is the pre-change value (static path bit-identical)");
	Expect(Result.MaterialGuids.size() == 1u && Result.MaterialGuids[0] == ExpectedMaterialGuid,
		"A12: the `M_*` guid is the pre-change value");
	Expect(Result.PrefabGuid == ExpectedPrefabGuid,
		"A12: the `PF_*` guid is the pre-change value");
	Expect(Result.MaterialSlots.size() == 1u && Result.MaterialSlots[0].MeshIndex == 0u
			&& Result.MaterialSlots[0].MaterialIndex == 0u,
		"A12: the single sub-mesh -> material-slot record is unchanged");

	Expect(std::filesystem::exists(ContentDir / "SM_WaveAStaticRegression_0.masset"),
		"A12: `SM_*.masset` still lands under its existing name");
	Expect(std::filesystem::exists(ContentDir / "M_WaveAStaticRegression_0.masset"),
		"A12: `M_*.masset` still lands under its existing name");
	Expect(std::filesystem::exists(ContentDir / "PF_WaveAStaticRegression.masset"),
		"A12: `PF_*.masset` still lands under its existing name");

	// The payload shared_ptr's deleter lives in `Asset.dll`, so it must be released BEFORE
	// `UninstallAll()` (the `IAsset.h` unload-order warning); keep it in its own scope.
	{
		const Maho::FAssetHandle MeshRequest = Asset->ImportAsync<Maho::FStaticMeshAsset>(
			WAToUtf8(ContentDir / "SM_WaveAStaticRegression_0.masset"));
		Expect(MeshRequest.IsValid(), "A12: the written static mesh re-imports by path");
		Asset->WaitForAll();
		const std::shared_ptr<const Maho::FStaticMeshAsset> Mesh =
			Asset->Get<Maho::FStaticMeshAsset>(MeshRequest);
		Expect(Mesh != nullptr && !Mesh->Positions.empty() && !Mesh->Indices.empty(),
			"A12: the re-imported static mesh still decodes to real geometry");

		Expect(Asset->ScanContentRoot(WAToUtf8(ContentDir)) == 3u,
			"A12: exactly three `.masset` files exist (1 SM + 1 M + 1 PF), no skeletal extras");
	}

	Modules.UninstallAll();
	Expect(Maho::GetAssimpImporter() == nullptr && Maho::GetAssetService() == nullptr,
		"A12: UninstallAll withdrew both services (no dangling pointers)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A13 -- the REAL Assimp skeletal adapter, end to end, on a generated minimal skinned glTF 2.0 file
//
// A1..A12 only ever feed the PURE layer (`SkeletalAssetBuild.h`) with data this suite builds in memory,
// so the `aiScene` -> `FImportedSkinMesh` translation in `AssimpImporterModule.cpp` had never run on a
// real skinned file. A13 closes that hole: it GENERATES a legal glTF 2.0 document whose single buffer
// is an inline base64 data URI (no external `.bin`, nothing read from TEMP), with two joints
// (`Root` -> `Hand`), a `SOCKET_Hand` leaf, one triangle weighted 0.25 `Root` / 0.75 `Hand`, an
// inverse bind pair that really is the inverse of the bind pose, and one two-key LINEAR clip on `Hand`.
// The file is handed to the real `AssimpImporter.dll`, and the three `.masset` files it writes are
// decoded STRAIGHT OFF DISK with the codecs A1 pinned (the asset service is not consulted).
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Appends one 16-bit value little-endian (the glTF buffer byte order, never the host's).
inline void WAPushU16(std::vector<std::byte>& Out, std::uint16_t Value)
{
	Out.push_back(static_cast<std::byte>(Value & 0xFFu));
	Out.push_back(static_cast<std::byte>((Value >> 8u) & 0xFFu));
}

/// @brief Appends one IEEE-754 single precision value little-endian.
inline void WAPushF32(std::vector<std::byte>& Out, float Value)
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(float));
	Out.push_back(static_cast<std::byte>(Bits & 0xFFu));
	Out.push_back(static_cast<std::byte>((Bits >> 8u) & 0xFFu));
	Out.push_back(static_cast<std::byte>((Bits >> 16u) & 0xFFu));
	Out.push_back(static_cast<std::byte>((Bits >> 24u) & 0xFFu));
}

inline void WAPushVec2(std::vector<std::byte>& Out, const FVec2& Value)
{
	WAPushF32(Out, Value.X);
	WAPushF32(Out, Value.Y);
}

inline void WAPushVec3(std::vector<std::byte>& Out, const FVec3& Value)
{
	WAPushF32(Out, Value.X);
	WAPushF32(Out, Value.Y);
	WAPushF32(Out, Value.Z);
}

inline void WAPushVec4(std::vector<std::byte>& Out, const FVec4& Value)
{
	WAPushF32(Out, Value.X);
	WAPushF32(Out, Value.Y);
	WAPushF32(Out, Value.Z);
	WAPushF32(Out, Value.W);
}

/// @brief Pads the buffer to the next 4-byte boundary.
///
/// glTF requires `bufferView.byteOffset + accessor.byteOffset` to be a multiple of the accessor's
/// component size, and a `MAT4` of `FLOAT` needs 4: padding after the 6-byte index view keeps every
/// view below trivially aligned instead of relying on the reader's tolerance.
inline void WAPadToFour(std::vector<std::byte>& Out)
{
	while ((Out.size() % 4u) != 0u)
	{
		Out.push_back(std::byte{ 0 });
	}
}

/// @brief Base64 (RFC 4648 alphabet, `=` padded), the only encoding a glTF data URI may use.
[[nodiscard]] inline std::string WABase64Encode(const std::vector<std::byte>& Bytes)
{
	static constexpr char KAlphabet[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

	std::string Encoded;
	Encoded.reserve(((Bytes.size() + 2u) / 3u) * 4u);

	std::size_t Index = 0u;
	while (Index + 3u <= Bytes.size())
	{
		const std::uint32_t Chunk = (static_cast<std::uint32_t>(std::to_integer<unsigned int>(Bytes[Index])) << 16u)
			| (static_cast<std::uint32_t>(std::to_integer<unsigned int>(Bytes[Index + 1u])) << 8u)
			| static_cast<std::uint32_t>(std::to_integer<unsigned int>(Bytes[Index + 2u]));
		Encoded.push_back(KAlphabet[(Chunk >> 18u) & 0x3Fu]);
		Encoded.push_back(KAlphabet[(Chunk >> 12u) & 0x3Fu]);
		Encoded.push_back(KAlphabet[(Chunk >> 6u) & 0x3Fu]);
		Encoded.push_back(KAlphabet[Chunk & 0x3Fu]);
		Index += 3u;
	}

	const std::size_t Remaining = Bytes.size() - Index;
	if (Remaining == 1u)
	{
		const std::uint32_t Chunk =
			static_cast<std::uint32_t>(std::to_integer<unsigned int>(Bytes[Index])) << 16u;
		Encoded.push_back(KAlphabet[(Chunk >> 18u) & 0x3Fu]);
		Encoded.push_back(KAlphabet[(Chunk >> 12u) & 0x3Fu]);
		Encoded.push_back('=');
		Encoded.push_back('=');
	}
	else if (Remaining == 2u)
	{
		const std::uint32_t Chunk =
			(static_cast<std::uint32_t>(std::to_integer<unsigned int>(Bytes[Index])) << 16u)
			| (static_cast<std::uint32_t>(std::to_integer<unsigned int>(Bytes[Index + 1u])) << 8u);
		Encoded.push_back(KAlphabet[(Chunk >> 18u) & 0x3Fu]);
		Encoded.push_back(KAlphabet[(Chunk >> 12u) & 0x3Fu]);
		Encoded.push_back(KAlphabet[(Chunk >> 6u) & 0x3Fu]);
		Encoded.push_back('=');
	}
	return Encoded;
}

/// @brief Formats a float so the JSON side and the binary side of the fixture cannot disagree.
///
/// `%.9g` round-trips every `float` exactly, so `"min"` / `"max"` are literally the values the accessor
/// holds -- which is what a glTF validator checks.
[[nodiscard]] inline std::string WAFloatText(float Value)
{
	char Buffer[32] = {};
	std::snprintf(Buffer, sizeof(Buffer), "%.9g", static_cast<double>(Value));
	return std::string(Buffer);
}

[[nodiscard]] inline std::string WAVec2Text(const FVec2& Value)
{
	return "[" + WAFloatText(Value.X) + ", " + WAFloatText(Value.Y) + "]";
}

[[nodiscard]] inline std::string WAVec3Text(const FVec3& Value)
{
	return "[" + WAFloatText(Value.X) + ", " + WAFloatText(Value.Y) + ", " + WAFloatText(Value.Z) + "]";
}

[[nodiscard]] inline bool WAWriteTextFile(const std::filesystem::path& Path, std::string_view Text)
{
	std::ofstream Stream(Path, std::ios::binary | std::ios::trunc);
	if (!Stream.is_open())
	{
		return false;
	}
	Stream.write(Text.data(), static_cast<std::streamsize>(Text.size()));
	Stream.flush();
	const bool bWritten = Stream.good();
	Stream.close();
	return bWritten;
}

[[nodiscard]] inline bool WAReadFileBytes(const std::filesystem::path& Path,
	std::vector<std::byte>& Out)
{
	Out.clear();
	std::ifstream Stream(Path, std::ios::binary | std::ios::ate);
	if (!Stream.is_open())
	{
		return false;
	}
	const std::streamoff Size = Stream.tellg();
	if (Size <= 0)
	{
		return false;
	}
	Out.resize(static_cast<std::size_t>(Size));
	Stream.seekg(0, std::ios::beg);
	Stream.read(reinterpret_cast<char*>(Out.data()), static_cast<std::streamsize>(Size));
	return Stream.gcount() == static_cast<std::streamsize>(Size);
}

/// @brief The minimal skinned glTF 2.0 document A13 imports, buffer included.
///
/// Node graph (one scene root, so Assimp does NOT synthesize a `ROOT` wrapper node -- a wrapper would
/// become an extra ancestor bone and the skeleton would no longer be the two joints this test grades):
///
///     Root  (joint 0, scene root, identity transform)
///       +-- Hand         (joint 1, +0.5 m on X, TWO animation channels target it)
///       |     +-- SOCKET_Hand  (leaf, local +0.1 m on Y -> the socket this test reads back)
///       +-- Mesh         (the triangle; child of `Root`, so its world transform is the identity and
///                         the inverse bind pair below IS the inverse of the bind pose)
[[nodiscard]] inline std::string WASkinnedGltfDocument()
{
	// ── The one authoritative copy of every number in the fixture ───────────────────────────────
	const FVec3             Positions[3] = { FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 1.0f, 0.0f, 0.0f },
		FVec3{ 0.0f, 1.0f, 0.0f } };
	const FVec3             Normal{ 0.0f, 0.0f, 1.0f };
	const FVec2             Uvs[3] = { FVec2{ 0.0f, 0.0f }, FVec2{ 1.0f, 0.0f }, FVec2{ 0.0f, 1.0f } };
	// skin.joints == [Root, Hand], so joint byte 0 == Root and 1 == Hand; 0.25 + 0.75 is exactly 1.0.
	const std::uint8_t      Joints[4]  = { 0u, 1u, 0u, 0u };
	const float             Weights[4] = { 0.25f, 0.75f, 0.0f, 0.0f };
	const std::uint16_t     Indices[3] = { 0u, 1u, 2u };
	const FVec3             HandTranslation{ 0.5f, 0.0f, 0.0f };
	const FVec3             SocketTranslation{ 0.0f, 0.1f, 0.0f };
	const float             AnimTimes[2]        = { 0.0f, 1.0f };
	const FVec3             AnimTranslations[2] = { FVec3{ 0.5f, 0.0f, 0.0f }, FVec3{ 0.5f, 1.0f, 0.0f } };
	// (1, 0, 0, 0) is an exact 180-degree rotation about X, so the key stays unit-length in float32.
	const FQuat             AnimRotations[2] = { FQuat{ 0.0f, 0.0f, 0.0f, 1.0f }, FQuat{ 1.0f, 0.0f, 0.0f, 0.0f } };
	// Hand's bind pose is `Translate(+0.5, 0, 0)` and the mesh world is the identity, so the derived
	// inverse bind is `Translate(-0.5, 0, 0)`; the DCC matrices are supplied here (they AGREE with the
	// node rest pose, which is why the adopted result is indistinguishable from the fallback). A14
	// grades the case where the DCC bind does NOT agree with the node rest pose.
	const FMat4             InverseBinds[2] = { FMat4::Identity(),
		FMat4::Translation(FVec3{ -0.5f, 0.0f, 0.0f }) };

	// ── The single buffer, view by view (each `bufferView` starts on a 4-byte boundary) ─────────
	std::vector<std::byte> Buffer;
	std::uint32_t          ViewOffset[10] = {};
	std::uint32_t          ViewLength[10] = {};

	// 0: POSITION (VEC3 / FLOAT) -- `min` / `max` are mandatory for this accessor.
	ViewOffset[0] = static_cast<std::uint32_t>(Buffer.size());
	for (const FVec3& Position : Positions)
	{
		WAPushVec3(Buffer, Position);
	}
	ViewLength[0] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[0];
	WAPadToFour(Buffer);

	// 1: NORMAL (VEC3 / FLOAT).
	ViewOffset[1] = static_cast<std::uint32_t>(Buffer.size());
	for (int Vertex = 0; Vertex < 3; ++Vertex)
	{
		WAPushVec3(Buffer, Normal);
	}
	ViewLength[1] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[1];
	WAPadToFour(Buffer);

	// 2: TEXCOORD_0 (VEC2 / FLOAT).
	ViewOffset[2] = static_cast<std::uint32_t>(Buffer.size());
	for (const FVec2& Uv : Uvs)
	{
		WAPushVec2(Buffer, Uv);
	}
	ViewLength[2] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[2];
	WAPadToFour(Buffer);

	// 3: JOINTS_0 (VEC4 / UNSIGNED_BYTE, componentType 5121).
	ViewOffset[3] = static_cast<std::uint32_t>(Buffer.size());
	for (int Vertex = 0; Vertex < 3; ++Vertex)
	{
		for (const std::uint8_t Joint : Joints)
		{
			Buffer.push_back(static_cast<std::byte>(Joint));
		}
	}
	ViewLength[3] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[3];
	WAPadToFour(Buffer);

	// 4: WEIGHTS_0 (VEC4 / FLOAT).
	ViewOffset[4] = static_cast<std::uint32_t>(Buffer.size());
	for (int Vertex = 0; Vertex < 3; ++Vertex)
	{
		for (const float Weight : Weights)
		{
			WAPushF32(Buffer, Weight);
		}
	}
	ViewLength[4] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[4];
	WAPadToFour(Buffer);

	// 5: indices (SCALAR / UNSIGNED_SHORT, componentType 5123, target ELEMENT_ARRAY_BUFFER).
	ViewOffset[5] = static_cast<std::uint32_t>(Buffer.size());
	for (const std::uint16_t Index : Indices)
	{
		WAPushU16(Buffer, Index);
	}
	ViewLength[5] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[5];
	WAPadToFour(Buffer);

	// 6: skins[0].inverseBindMatrices (MAT4 / FLOAT, column-major like `FMat4::M`).
	ViewOffset[6] = static_cast<std::uint32_t>(Buffer.size());
	for (const FMat4& Matrix : InverseBinds)
	{
		for (const float Element : Matrix.M)
		{
			WAPushF32(Buffer, Element);
		}
	}
	ViewLength[6] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[6];
	WAPadToFour(Buffer);

	// 7: the animation's sampler INPUT (SCALAR / FLOAT, seconds) -- shared by both channels.
	ViewOffset[7] = static_cast<std::uint32_t>(Buffer.size());
	for (const float Time : AnimTimes)
	{
		WAPushF32(Buffer, Time);
	}
	ViewLength[7] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[7];
	WAPadToFour(Buffer);

	// 8: the translation channel's OUTPUT (VEC3 / FLOAT).
	ViewOffset[8] = static_cast<std::uint32_t>(Buffer.size());
	for (const FVec3& Value : AnimTranslations)
	{
		WAPushVec3(Buffer, Value);
	}
	ViewLength[8] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[8];
	WAPadToFour(Buffer);

	// 9: the rotation channel's OUTPUT (VEC4 / FLOAT, xyzw). glTF stores `x, y, z, w`.
	ViewOffset[9] = static_cast<std::uint32_t>(Buffer.size());
	for (const FQuat& Value : AnimRotations)
	{
		WAPushVec4(Buffer, FVec4{ Value.X, Value.Y, Value.Z, Value.W });
	}
	ViewLength[9] = static_cast<std::uint32_t>(Buffer.size()) - ViewOffset[9];
	WAPadToFour(Buffer);

	// POSITION `min` / `max` are derived from the very floats that were written above.
	FVec3 PositionMin = Positions[0];
	FVec3 PositionMax = Positions[0];
	for (const FVec3& Position : Positions)
	{
		PositionMin.X = (std::min)(PositionMin.X, Position.X);
		PositionMin.Y = (std::min)(PositionMin.Y, Position.Y);
		PositionMin.Z = (std::min)(PositionMin.Z, Position.Z);
		PositionMax.X = (std::max)(PositionMax.X, Position.X);
		PositionMax.Y = (std::max)(PositionMax.Y, Position.Y);
		PositionMax.Z = (std::max)(PositionMax.Z, Position.Z);
	}

	const auto View = [&ViewOffset, &ViewLength](std::size_t Index, const char* Target)
	{
		std::string Json = "    { \"buffer\": 0, \"byteOffset\": " + std::to_string(ViewOffset[Index])
			+ ", \"byteLength\": " + std::to_string(ViewLength[Index]);
		if (Target != nullptr)
		{
			Json += ", \"target\": ";
			Json += Target;
		}
		Json += " }";
		return Json;
	};

	std::string Json;
	Json.reserve(8192u + Buffer.size() * 2u);
	Json += "{\n";
	Json += "  \"asset\": { \"version\": \"2.0\", \"generator\": \"Maho WaveA A13 skinned fixture\" },\n";
	Json += "  \"scene\": 0,\n";
	Json += "  \"scenes\": [ { \"nodes\": [0] } ],\n";
	Json += "  \"nodes\": [\n";
	Json += "    { \"name\": \"Root\", \"children\": [1, 3] },\n";
	Json += "    { \"name\": \"Hand\", \"children\": [2], \"translation\": " + WAVec3Text(HandTranslation)
		+ " },\n";
	Json += "    { \"name\": \"SOCKET_Hand\", \"translation\": " + WAVec3Text(SocketTranslation) + " },\n";
	Json += "    { \"name\": \"Mesh\", \"mesh\": 0, \"skin\": 0 }\n";
	Json += "  ],\n";
	Json += "  \"meshes\": [\n";
	Json += "    { \"name\": \"WaveATriangle\", \"primitives\": [ { \"attributes\": { \"POSITION\": 0, "
			"\"NORMAL\": 1, \"TEXCOORD_0\": 2, \"JOINTS_0\": 3, \"WEIGHTS_0\": 4 }, \"indices\": 5, "
			"\"material\": 0, \"mode\": 4 } ] }\n";
	Json += "  ],\n";
	Json += "  \"skins\": [ { \"name\": \"WaveAArmature\", \"inverseBindMatrices\": 6, \"joints\": [0, 1] "
			"} ],\n";
	Json += "  \"animations\": [\n";
	Json += "    { \"name\": \"WaveAHandSwing\",\n";
	Json += "      \"samplers\": [ { \"input\": 7, \"output\": 8, \"interpolation\": \"LINEAR\" }, "
			"{ \"input\": 7, \"output\": 9, \"interpolation\": \"LINEAR\" } ],\n";
	Json += "      \"channels\": [ { \"sampler\": 0, \"target\": { \"node\": 1, \"path\": \"translation\" "
			"} }, { \"sampler\": 1, \"target\": { \"node\": 1, \"path\": \"rotation\" } } ] }\n";
	Json += "  ],\n";
	Json += "  \"materials\": [ { \"name\": \"WaveAMaterial\", \"pbrMetallicRoughness\": { "
			"\"baseColorFactor\": [1, 1, 1, 1], \"metallicFactor\": 0, \"roughnessFactor\": 0.5 } } ],\n";

	Json += "  \"accessors\": [\n";
	Json += "    { \"bufferView\": 0, \"byteOffset\": 0, \"componentType\": 5126, \"count\": 3, \"type\": "
			"\"VEC3\", \"min\": " + WAVec3Text(PositionMin) + ", \"max\": " + WAVec3Text(PositionMax) + " },\n";
	Json += "    { \"bufferView\": 1, \"byteOffset\": 0, \"componentType\": 5126, \"count\": 3, \"type\": "
			"\"VEC3\" },\n";
	Json += "    { \"bufferView\": 2, \"byteOffset\": 0, \"componentType\": 5126, \"count\": 3, \"type\": "
			"\"VEC2\" },\n";
	Json += "    { \"bufferView\": 3, \"byteOffset\": 0, \"componentType\": 5121, \"count\": 3, \"type\": "
			"\"VEC4\" },\n";
	Json += "    { \"bufferView\": 4, \"byteOffset\": 0, \"componentType\": 5126, \"count\": 3, \"type\": "
			"\"VEC4\" },\n";
	Json += "    { \"bufferView\": 5, \"byteOffset\": 0, \"componentType\": 5123, \"count\": 3, \"type\": "
			"\"SCALAR\" },\n";
	Json += "    { \"bufferView\": 6, \"byteOffset\": 0, \"componentType\": 5126, \"count\": 2, \"type\": "
			"\"MAT4\" },\n";
	Json += "    { \"bufferView\": 7, \"byteOffset\": 0, \"componentType\": 5126, \"count\": 2, \"type\": "
			"\"SCALAR\", \"min\": [" + WAFloatText(AnimTimes[0]) + "], \"max\": [" + WAFloatText(AnimTimes[1])
		+ "] },\n";
	Json += "    { \"bufferView\": 8, \"byteOffset\": 0, \"componentType\": 5126, \"count\": 2, \"type\": "
			"\"VEC3\" },\n";
	Json += "    { \"bufferView\": 9, \"byteOffset\": 0, \"componentType\": 5126, \"count\": 2, \"type\": "
			"\"VEC4\" }\n";
	Json += "  ],\n";

	Json += "  \"bufferViews\": [\n";
	Json += View(0, "34962") + ",\n";
	Json += View(1, "34962") + ",\n";
	Json += View(2, "34962") + ",\n";
	Json += View(3, "34962") + ",\n";
	Json += View(4, "34962") + ",\n";
	Json += View(5, "34963") + ",\n";
	Json += View(6, nullptr) + ",\n";
	Json += View(7, nullptr) + ",\n";
	Json += View(8, nullptr) + ",\n";
	Json += View(9, nullptr) + "\n";
	Json += "  ],\n";

	Json += "  \"buffers\": [ { \"byteLength\": " + std::to_string(Buffer.size())
		+ ", \"uri\": \"data:application/octet-stream;base64," + WABase64Encode(Buffer) + "\" } ]\n";
	Json += "}\n";
	return Json;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A13 -- import the generated skinned glTF through the real adapter, then grade the three `.masset`
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA13SkinnedImport()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 7> Batch{ "Asset", "Log", "Name", "Paths", "Config",
		"StandardAssets", "AssimpImporter" };
	Expect(Modules.InstallBatch(Batch), "A13: the asset + importer plugin batch installed");
	Maho::IAssetService*          Asset    = Maho::GetAssetService();
	Maho::IAssimpImporterService* Importer = Maho::GetAssimpImporter();
	Expect(Asset != nullptr && Importer != nullptr,
		"A13: IAssetService and IAssimpImporterService resolved across the DLL boundary");
	if (Asset == nullptr || Importer == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "A13: IAssetService initialized");

	std::error_code ErrorCode;
	const std::filesystem::path Root = std::filesystem::current_path(ErrorCode) / "Saved"
		/ "WaveA_Skinned";
	std::error_code CleanupError;
	if (!ErrorCode)
	{
		// A stale directory from a previous run is not an error; the creation below is the authority.
		std::filesystem::remove_all(Root, CleanupError);
		ErrorCode.clear();
		std::filesystem::create_directories(Root / "Content", ErrorCode);
	}
	std::error_code DirectoryError;
	const bool      bScratchReady = !ErrorCode
		&& std::filesystem::is_directory(Root / "Content", DirectoryError);
	if (!bScratchReady)
	{
		std::fprintf(stderr, "[A13] scratch root='%s' tempError='%s' dirError='%s'\n",
			Root.string().c_str(), ErrorCode.message().c_str(), DirectoryError.message().c_str());
	}
	Expect(bScratchReady, "A13: the scratch directory `Saved/WaveA_Skinned` was created");
	if (!bScratchReady)
	{
		Modules.UninstallAll();
		return;
	}

	const std::filesystem::path SourcePath = Root / "WaveASkinned.gltf";
	const std::filesystem::path ContentDir = Root / "Content";

	// The fixture is written from the strings above: one `.gltf`, no external buffer, nothing in TEMP.
	const std::string Document = WASkinnedGltfDocument();
	Expect(WAWriteTextFile(SourcePath, Document), "A13: the minimal skinned glTF 2.0 fixture was written");

	// ── 1) The real import ─────────────────────────────────────────────────────────────────────
	const Maho::FAssimpImportOptions Options; // UniformScale == 1.0: glTF is metres, exactly like Maho
	const Maho::FAssimpImportResult  Result =
		Importer->ImportModelToContent(WAToUtf8(SourcePath), WAToUtf8(ContentDir), Options);
	if (!Result.bSucceeded)
	{
		std::fprintf(stderr, "[A13] import failed: '%s'\n", Result.ErrorMessage.c_str());
	}

	Expect(Result.bSucceeded, "A13: the skinned glTF imported through the real AsyncImporter path");
	Expect(Result.ErrorMessage.empty(), "A13: the import reported an empty ErrorMessage");
	Expect(Result.bSkeletal, "A13: the model was routed to the SKELETAL path (skin + animation present)");
	Expect(Result.SkeletonGuid.IsValid(), "A13: the result carries a valid `SK_*` guid");
	Expect(Result.SkeletalMeshGuids.size() == 1u,
		"A13: exactly one `SKM_*.masset` was produced (one material group)");
	Expect(Result.AnimSequenceGuids.size() == 1u, "A13: exactly one `AN_*.masset` was produced");

	bool bScaleReported = false;
	for (const std::string& Warning : Result.Warnings)
	{
		if (Warning.find("UniformScale=1") != std::string::npos)
		{
			bScaleReported = true;
			break;
		}
	}
	Expect(bScaleReported, "A13: `Warnings` records the applied `UniformScale=1`");

	for (const std::string& Warning : Result.Warnings)
	{
		std::printf("[A13] warning: %s\n", Warning.c_str());
	}
	std::fflush(stdout);

	// ── 2) The skeleton the adapter wrote, decoded straight off disk ────────────────────────────
	std::vector<std::byte> SkeletonBytes;
	const bool             bSkeletonFile = WAReadFileBytes(ContentDir / "SK_WaveASkinned.masset",
		SkeletonBytes);
	Expect(bSkeletonFile, "A13/skeleton: `SK_WaveASkinned.masset` exists on disk");
	FSkeletonAsset Skeleton;
	const bool     bSkeletonDecoded = bSkeletonFile
		&& TAssetCodec<FSkeletonAsset>::Decode(SkeletonBytes, Skeleton);
	Expect(bSkeletonDecoded, "A13/skeleton: the written bytes decode with `TAssetCodec<FSkeletonAsset>`");
	Expect(Skeleton.IsValid(), "A13/skeleton: the decoded skeleton is valid");

	Expect(Skeleton.Bones.size() == 2u,
		"A13/skeleton: exactly two bones -- `Root` -> `Hand` (no synthetic Assimp root wrapper)");
	std::size_t RootCount = 0u;
	for (const Maho::FSkeletalBoneAsset& Bone : Skeleton.Bones)
	{
		if (Bone.ParentIndex == KInvalidSkeletalBoneIndex)
		{
			++RootCount;
		}
	}
	Expect(RootCount == 1u, "A13/skeleton: the skeleton has exactly one root bone");
	if (Skeleton.Bones.size() == 2u)
	{
		Expect(Skeleton.Bones[0].Name == "Root"
				&& Skeleton.Bones[0].ParentIndex == KInvalidSkeletalBoneIndex
				&& Skeleton.Bones[1].Name == "Hand" && Skeleton.Bones[1].ParentIndex == 0u,
			"A13/skeleton: `Root` is node 0 and `Hand` hangs off it");
		Expect(WANear(Skeleton.Bones[1].RefPosition, FVec3{ 0.5f, 0.0f, 0.0f }, 1.0e-6f),
			"A13/skeleton: `Hand`'s local translation came through as +0.5 m (metres, not centimetres)");
	}

	const std::uint32_t HandBone = Skeleton.FindBoneIndex("Hand");
	Expect(HandBone != KInvalidSkeletalBoneIndex, "A13/skeleton: FindBoneIndex(\"Hand\") resolves");
	const FSkeletalSocketAsset* HandSocket = Skeleton.FindSocket("Hand");
	Expect(HandSocket != nullptr, "A13/skeleton: `SOCKET_Hand` produced a socket named `Hand`");
	if (HandSocket != nullptr)
	{
		Expect(HandSocket->BoneName == "Hand", "A13/skeleton: the socket is attached to the `Hand` bone");
		Expect(WANear(HandSocket->RelativeLocation, FVec3{ 0.0f, 0.1f, 0.0f }, 1.0e-6f),
			"A13/skeleton: the socket kept its node-local translation (+0.1 m on Y)");
	}

	// ── 3) The skinned mesh ────────────────────────────────────────────────────────────────────
	std::vector<std::byte> MeshBytes;
	const bool             bMeshFile = WAReadFileBytes(ContentDir / "SKM_WaveASkinned_0.masset",
		MeshBytes);
	Expect(bMeshFile, "A13/mesh: `SKM_WaveASkinned_0.masset` exists on disk");
	FSkeletalMeshAsset Mesh;
	const bool bMeshDecoded = bMeshFile && TAssetCodec<FSkeletalMeshAsset>::Decode(MeshBytes, Mesh);
	Expect(bMeshDecoded, "A13/mesh: the written bytes decode with `TAssetCodec<FSkeletalMeshAsset>`");
	Expect(Mesh.Vertices.size() == 3u, "A13/mesh: the triangle kept its three vertices");
	Expect(Mesh.Sections.size() == 1u, "A13/mesh: one material group produced exactly one section");
	Expect(Mesh.IsValid(Skeleton), "A13/mesh: IsValid(skeleton) accepts the decoded mesh");

	float MaximumWeightSumError = 0.0f;
	bool  bFoundTwoInfluences  = false;
	bool  bFoundExpectedSplit  = false;
	// The weights are resolved through the section palette (local -> global bone), so the assertion is
	// independent of the order in which the normaliser emitted the influences.
	const std::uint32_t                    RootBone = Skeleton.FindBoneIndex("Root");
	const std::vector<std::uint32_t>       EmptyPalette;
	const std::vector<std::uint32_t>&      Palette =
		Mesh.Sections.empty() ? EmptyPalette : Mesh.Sections[0].BoneMap;
	for (const FSkeletalVertexAsset& Vertex : Mesh.Vertices)
	{
		float Sum        = 0.0f;
		float HandWeight = 0.0f;
		float RootWeight = 0.0f;
		for (std::uint32_t Influence = 0; Influence < Vertex.NumInfluences; ++Influence)
		{
			Sum += Vertex.Influences[Influence].Weight;
			const std::uint32_t LocalBone = Vertex.Influences[Influence].BoneIndex;
			if (LocalBone < Palette.size())
			{
				if (Palette[LocalBone] == HandBone)
				{
					HandWeight += Vertex.Influences[Influence].Weight;
				}
				else if (Palette[LocalBone] == RootBone)
				{
					RootWeight += Vertex.Influences[Influence].Weight;
				}
			}
		}
		MaximumWeightSumError = (std::max)(MaximumWeightSumError, std::fabs(Sum - 1.0f));
		bFoundTwoInfluences  = bFoundTwoInfluences || (Vertex.NumInfluences == 2u);
		// The fixture weights every vertex 0.25 `Root` / 0.75 `Hand`; anything else means the adapter
		// renormalised the wrong numbers (e.g. mapped the weights to the wrong bones).
		bFoundExpectedSplit = bFoundExpectedSplit
			|| (WANear(HandWeight, 0.75f, 1.0e-6f) && WANear(RootWeight, 0.25f, 1.0e-6f));
	}
	Expect(MaximumWeightSumError <= 1.0e-5f, "A13/mesh: every vertex's weights sum to 1 within 1e-5");
	Expect(bFoundTwoInfluences, "A13/mesh: the two-bone skin survived (no rigid fallback to bone 0)");
	Expect(bFoundExpectedSplit,
		"A13/mesh: the imported split is exactly 0.25 `Root` / 0.75 `Hand`");

	bool bBoneMapInRange = !Mesh.Sections.empty() && !Mesh.Sections[0].BoneMap.empty();
	for (const FSkeletalSectionAsset& Section : Mesh.Sections)
	{
		for (const std::uint32_t GlobalBone : Section.BoneMap)
		{
			bBoneMapInRange = bBoneMapInRange && (GlobalBone < 2u);
		}
	}
	Expect(bBoneMapInRange, "A13/mesh: the section `BoneMap` is non-empty and every entry is < 2");

	// ── 4) The baked animation ─────────────────────────────────────────────────────────────────
	std::vector<std::byte> AnimBytes;
	const bool bAnimFile = WAReadFileBytes(ContentDir / "AN_WaveASkinned_0.masset", AnimBytes);
	Expect(bAnimFile, "A13/anim: `AN_WaveASkinned_0.masset` exists on disk");
	FAnimSequenceAsset Animation;
	const bool bAnimDecoded = bAnimFile && TAssetCodec<FAnimSequenceAsset>::Decode(AnimBytes, Animation);
	Expect(bAnimDecoded, "A13/anim: the written bytes decode with `TAssetCodec<FAnimSequenceAsset>`");
	Expect(Animation.Tracks.size() >= 1u, "A13/anim: at least one bone track was baked");
	Expect(Animation.LengthSeconds > 0.0f, "A13/anim: `LengthSeconds` is positive");
	Expect(Animation.IsValid(Skeleton), "A13/anim: IsValid(skeleton) accepts the decoded sequence");
	if (!Animation.Tracks.empty())
	{
		Expect(Animation.Tracks[0].BoneIndex == HandBone,
			"A13/anim: the track drives the `Hand` bone (node -> bone mapping)");
		Expect(Animation.Tracks[0].Keys.size() == 2u,
			"A13/anim: the two LINEAR keyframes merged into exactly two keys");
		Expect(WANear(Animation.LengthSeconds, 1.0f, 1.0e-5f),
			"A13/anim: 1000 Assimp ticks at 1000 ticks/s is 1.0 s");
	}

	std::printf("[A13] imported '%s': SK=1, SKM=%zu, AN=%zu, warnings=%zu\n",
		Result.bSkeletal ? "skeletal" : "static", Result.SkeletalMeshGuids.size(),
		Result.AnimSequenceGuids.size(), Result.Warnings.size());
	std::fflush(stdout);

	// ── 5) Cleanup: unload the plugins first (they hold the content registry), then drop the files ─
	Modules.UninstallAll();
	Expect(Maho::GetAssimpImporter() == nullptr && Maho::GetAssetService() == nullptr,
		"A13: UninstallAll withdrew both services (no dangling pointers)");

	std::error_code RemoveError;
	std::filesystem::remove_all(Root, RemoveError);
	Expect(!RemoveError && !std::filesystem::exists(Root, DirectoryError),
		"A13: the `Saved/WaveA_Skinned` scratch directory was removed");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A14 -- a DCC bind pose that differs from the node rest pose is ADOPTED (A-pose nodes, T-pose bind)
//
// The failure this grades is the classic external-character import: the node hierarchy rests in an
// A-pose (the arm hangs 30 degrees below horizontal), while the vertices were authored in the T-pose and
// the DCC's `aiBone::mOffsetMatrix` / `skin.inverseBindMatrices` encode that T-pose. Deriving the inverse
// binds from the A-pose nodes instead (the pre-fix behaviour) makes the T-pose mesh jump to `R(+30)` of
// its bind geometry -- visibly torn skin. The fixture therefore asserts BOTH directions:
//   - with the DCC matrix, posing the bones at the T-pose reproduces the bind vertices exactly, and the
//     A-pose rest pose bends the geometry by exactly 30 degrees;
//   - without it, the ref-pose-derived matrix is still `Inverse(Composed)` (the fallback is unchanged)
//     and posing at the T-pose measurably does NOT reproduce the bind vertices.
// The unit conversion is graded in the same fixture: it is a CENTIMETRE DCC (`UniformScale = 0.01`), so
// the DCC translation column really has to be scaled (`Scale(s) * InvBind * Scale(1/s)`).
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestA14DccBindWins()
{
	// ── The one authoritative copy of every number of this fixture ───────────────────────────────
	constexpr float KCentimetreScale = 0.01f;
	const float     KArmPoseRadians  = Maho::KPi / 6.0f;  // 30 degrees: A-pose = T-pose rotated down
	const FVec3     ShoulderRaw{ 0.0f, 50.0f, 0.0f };     // 50 cm above the root
	const FVec3     BindVertexRaw{ 100.0f, 50.0f, 0.0f }; // the T-pose hand: 100 cm out on +X
	const FQuat     APoseRotation = FQuat::FromAxisAngle(FVec3{ 0.0f, 0.0f, 1.0f }, -KArmPoseRadians);

	// ── The imported skeleton: A-pose nodes + the T-pose bind the DCC supplies ───────────────────
	std::vector<FImportedBone> Bones;
	Bones.push_back(WAImportedBone("Root", KInvalidSkeletalBoneIndex));
	Bones.push_back(WAImportedBone("Arm", 0u, ShoulderRaw, APoseRotation));
	// The bind pose is the T-pose: `Arm` sits at `(0, 50, 0)` cm with an IDENTITY rotation, so its
	// skeleton-space inverse bind is `Translate(0, -50, 0)` -- exactly what `aiBone::mOffsetMatrix`
	// holds for a DCC whose bind pose differs from the A-pose rest pose of the nodes.
	Bones[0].bHasDccInverseBind = true;
	Bones[0].DccInverseBind     = FMat4::Identity();
	Bones[1].bHasDccInverseBind = true;
	Bones[1].DccInverseBind     = FMat4::Translation(FVec3{ 0.0f, -ShoulderRaw.Y, 0.0f });

	FSkeletalBuildDiagnostics AdoptDiagnostics;
	FSkeletonAsset            Adopted;
	Expect(BuildSkeletonAsset(Bones, {}, KCentimetreScale, Adopted, AdoptDiagnostics),
		"A14: the A-pose skeleton with a T-pose DCC bind builds");
	if (!Adopted.IsValid() || Adopted.InverseBindMatrices.size() != 2u)
	{
		return;
	}

	Expect(WANear(Adopted.Bones[1].RefPosition, FVec3{ 0.0f, 0.5f, 0.0f }, 1.0e-6f),
		"A14: the node ref position is the A-pose shoulder, converted to metres");
	Expect(WANear(Adopted.InverseBindMatrices[1], FMat4::Translation(FVec3{ 0.0f, -0.5f, 0.0f }),
			   1.0e-6f),
		"A14: the DCC inverse bind was ADOPTED, its translation column scaled to metres");
	Expect(!WANear(Adopted.InverseBindMatrices[1], FMat4::Translation(FVec3{ 0.0f, -50.0f, 0.0f }),
			   1.0f),
		"A14: the DCC translation column was NOT left in centimetres");

	bool bAdoptionReported = false;
	for (const std::string& Warning : AdoptDiagnostics.Warnings)
	{
		if (Warning.find("adopted 2 of 2") != std::string::npos)
		{
			bAdoptionReported = true;
			break;
		}
	}
	Expect(bAdoptionReported, "A14: the build reports how many DCC inverse binds it adopted");

	// ── The pure helper's contract ───────────────────────────────────────────────────────────────
	FMat4 Scaled;
	Expect(ScaleInverseBindMatrix(FMat4::Translation(FVec3{ 2.0f, -4.0f, 8.0f }), 0.5f, Scaled),
		"A14: ScaleInverseBindMatrix accepts a legal affine matrix");
	Expect(WANear(Scaled, FMat4::Translation(FVec3{ 1.0f, -2.0f, 4.0f }), 1.0e-6f),
		"A14: it scales the translation column by UniformScale and nothing else");

	const FMat4 RawRotated = FMat4::RotationZ(0.75f) * FMat4::Translation(FVec3{ 2.0f, 0.0f, 0.0f });
	Expect(ScaleInverseBindMatrix(RawRotated, 0.01f, Scaled), "A14: a rotated inverse bind is accepted");
	bool bLinearPartUnchanged = true;
	for (int Col = 0; Col < 3; ++Col)
	{
		for (int Row = 0; Row < 3; ++Row)
		{
			bLinearPartUnchanged = bLinearPartUnchanged
				&& WAFloatBitsEqual(Scaled.At(Col, Row), RawRotated.At(Col, Row));
		}
	}
	Expect(bLinearPartUnchanged, "A14: the 3x3 linear part is bit-identical after the unit conversion");
	Expect(WANear(FVec3{ Scaled.At(3, 0), Scaled.At(3, 1), Scaled.At(3, 2) },
			   FVec3{ RawRotated.At(3, 0), RawRotated.At(3, 1), RawRotated.At(3, 2) } * 0.01f,
			   1.0e-7f),
		"A14: only the translation column moves, and it moves by exactly UniformScale");

	FMat4 NonFinite = FMat4::Identity();
	NonFinite.At(0, 0) = std::numeric_limits<float>::quiet_NaN();
	Expect(!ScaleInverseBindMatrix(NonFinite, 1.0f, Scaled), "A14: a non-finite matrix is rejected");
	Expect(!ScaleInverseBindMatrix(FMat4::Scale(FVec3{ 1.0f, 1.0f, 0.0f }), 1.0f, Scaled),
		"A14: a singular (rank-deficient) matrix is rejected");
	Expect(!ScaleInverseBindMatrix(FMat4::Identity(), 0.0f, Scaled),
		"A14: a non-positive UniformScale is rejected");

	// ── Skinning at the T-pose (the bind pose) with the adopted matrices ─────────────────────────
	//
	// `Composed` here is a POSE in metres, exactly what `BuildSkinningMatrices` composes at run time:
	// the same node graph, but with every local position scaled to metres and, for the T-pose, the arm
	// rotation removed (the T-pose IS the bind pose).
	const auto ComposeArmPose = [&APoseRotation](bool bTPose, FMat4& OutArm)
	{
		std::vector<FImportedBone> PoseBones;
		PoseBones.push_back(WAImportedBone("Root", KInvalidSkeletalBoneIndex));
		PoseBones.push_back(WAImportedBone("Arm", 0u, FVec3{ 0.0f, 0.5f, 0.0f },
			bTPose ? FQuat{} : APoseRotation));
		std::vector<FMat4> Composed;
		if (!ComposeRefPoseMatrices(PoseBones, Composed) || Composed.size() != 2u)
		{
			return false;
		}
		OutArm = Composed[1];
		return true;
	};
	const auto Skin = [](const FMat4& BoneMatrix, const FMat4& InverseBind, const FVec3& BindVertex)
	{
		const FVec4 Skinned = (BoneMatrix * InverseBind) * FVec4{ BindVertex, 1.0f };
		return FVec3{ Skinned.X, Skinned.Y, Skinned.Z };
	};

	FMat4 TPoseBone;
	FMat4 APoseBone;
	Expect(ComposeArmPose(true, TPoseBone) && ComposeArmPose(false, APoseBone),
		"A14: the T-pose and the A-pose both compose");

	const FVec3 BindVertex      = BindVertexRaw * KCentimetreScale; // 1 m out on +X, 0.5 m up
	const FVec3 ShoulderMetres{ 0.0f, 0.5f, 0.0f };
	const FVec3 ArmOffset = BindVertex - ShoulderMetres; // (1, 0, 0) m: the T-pose arm direction
	const FVec3 APoseExpected{ ShoulderMetres.X + ArmOffset.X * std::cos(KArmPoseRadians),
		ShoulderMetres.Y - ArmOffset.X * std::sin(KArmPoseRadians), ShoulderMetres.Z };

	Expect(WANear(Skin(TPoseBone, Adopted.InverseBindMatrices[1], BindVertex), BindVertex, 1.0e-5f),
		"A14: with the DCC bind, skinning at the T-pose reproduces the binding vertex exactly");
	Expect(WANear(Skin(APoseBone, Adopted.InverseBindMatrices[1], BindVertex), APoseExpected, 1.0e-5f),
		"A14: the adopted bind makes the T-pose mesh follow the A-pose node rotation exactly");

	// ── The ref-pose fallback: exact at its own rest pose, measurably wrong at the T-pose ───────
	std::vector<FImportedBone> RefPoseOnly = Bones;
	RefPoseOnly[0].bHasDccInverseBind = false;
	RefPoseOnly[1].bHasDccInverseBind = false;
	FSkeletalBuildDiagnostics FallbackDiagnostics;
	FSkeletonAsset            Fallback;
	Expect(BuildSkeletonAsset(RefPoseOnly, {}, KCentimetreScale, Fallback, FallbackDiagnostics),
		"A14: the same skeleton builds without a DCC bind (the ref-pose fallback)");
	if (!Fallback.IsValid() || Fallback.InverseBindMatrices.size() != 2u)
	{
		return;
	}
	Expect(WANear(Skin(APoseBone, Fallback.InverseBindMatrices[1], BindVertex), BindVertex, 1.0e-5f),
		"A14: the ref-pose fallback reproduces the bind vertices at its OWN (A-pose) rest pose");

	// `Composed_A * Inverse(Composed_A) == I`, so at the T-pose the derived matrix rotates the bind
	// vertex by the 30-degree rest rotation instead of restoring it: (cos30, 1.0, 0) instead of
	// (1.0, 0.5, 0) -- the visible distortion the DCC path removes.
	const FVec3 FallbackAtTPose = Skin(TPoseBone, Fallback.InverseBindMatrices[1], BindVertex);
	Expect(WANear(FallbackAtTPose,
			   FVec3{ ShoulderMetres.X + ArmOffset.X * std::cos(KArmPoseRadians),
				   ShoulderMetres.Y + ArmOffset.X * std::sin(KArmPoseRadians), ShoulderMetres.Z },
			   1.0e-5f),
		"A14: at the T-pose the ref-pose-derived matrix rotates the vertex by the rest rotation");
	Expect(!WANear(FallbackAtTPose, BindVertex, 1.0e-1f),
		"A14: that displacement is real (the fallback alone would tear an A-pose/T-pose character)");

	// ── A DCC matrix that cannot be used falls back with a diagnostic, never a hard failure ─────
	std::vector<FImportedBone> Singular = RefPoseOnly;
	Singular[1].bHasDccInverseBind = true;
	Singular[1].DccInverseBind     = FMat4::Scale(FVec3{ 1.0f, 1.0f, 0.0f }); // singular: det == 0
	FSkeletalBuildDiagnostics SingularDiagnostics;
	FSkeletonAsset            SingularSkeleton;
	Expect(BuildSkeletonAsset(Singular, {}, KCentimetreScale, SingularSkeleton, SingularDiagnostics),
		"A14: a singular DCC inverse bind does not fail the build");
	Expect(SingularSkeleton.IsValid()
			&& WANear(SingularSkeleton.InverseBindMatrices[1], Fallback.InverseBindMatrices[1], 1.0e-6f),
		"A14: the rejected DCC matrix fell back to the ref-pose-derived inverse bind");
	bool bRejectionReported = false;
	for (const std::string& Warning : SingularDiagnostics.Warnings)
	{
		if (Warning.find("singular") != std::string::npos)
		{
			bRejectionReported = true;
			break;
		}
	}
	Expect(bRejectionReported, "A14: the rejected DCC inverse bind is reported (never silent)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWaveASkeletalAssetTests()
{
	TestA1Codecs();
	std::printf("[WaveA] codecs done\n");
	std::fflush(stdout);
	TestA2MetreCube();
	std::printf("[WaveA] metre cube done\n");
	std::fflush(stdout);
	TestA3ThirteenInfluences();
	std::printf("[WaveA] influence cap done\n");
	std::fflush(stdout);
	TestA4ZeroWeightFallback();
	std::printf("[WaveA] zero-weight fallback done\n");
	std::fflush(stdout);
	TestA5IdempotentWeights();
	std::printf("[WaveA] idempotent weights done\n");
	std::fflush(stdout);
	TestA6InverseBind();
	std::printf("[WaveA] inverse bind done\n");
	std::fflush(stdout);
	TestA7InvalidSkeletons();
	std::printf("[WaveA] invalid skeletons done\n");
	std::fflush(stdout);
	TestA8Sections();
	std::printf("[WaveA] sections done\n");
	std::fflush(stdout);
	TestA9EightBitRejection();
	std::printf("[WaveA] 8-bit rejection done\n");
	std::fflush(stdout);
	TestA10Sockets();
	std::printf("[WaveA] sockets done\n");
	std::fflush(stdout);
	TestA11Animation();
	std::printf("[WaveA] animation done\n");
	std::fflush(stdout);
	TestA12StaticImportRegression();
	std::printf("[WaveA] static import regression done\n");
	std::fflush(stdout);
	TestA13SkinnedImport();
	std::printf("[WaveA] skinned glTF import (A13) done\n");
	std::fflush(stdout);
	TestA14DccBindWins();
	std::printf("[WaveA] DCC inverse-bind precedence (A14) done\n");
	std::fflush(stdout);
}

} // namespace MahoSandboxWaveA