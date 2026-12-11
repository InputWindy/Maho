/// @file
/// @brief The PURE import -> asset build algorithms for the P0 character pipeline (Wave A): weight
///        normalisation / truncation / hole filling, skeleton + inverse-bind construction, section
///        splitting with a per-section local bone palette, socket extraction and animation baking.
///
/// This header is header-only and includes `<StandardAssets/SkeletalAssets.h>` plus the standard library.
/// It deliberately does NOT include `<Animation/...>` (the runtime pose/descriptor types), `<Physics/...>`
/// or `<assimp/...>`: the importer adapts a third-party scene into the plain `FImported*` structs below,
/// and everything here can be graded by `MahoSandbox` with no device, no plugin and no DCC file.
///
/// The ordering below is a CONTRACT, not an implementation detail:
///   1. sort `(VertexIndex, -Weight, BoneIndex)`   -- `LODUtilities.cpp:65-79`
///   2. normalise every vertex first               -- `LODUtilities.cpp:103-110`
///   3. drop `< 1/65535` and everything past 4     -- `BoneWeights.h:41-45`, `LODUtilities.cpp:122-176`
///   4. normalise the survivors again              -- `LODUtilities.cpp:140-147`
///   5. a vertex with nothing left becomes {Bone 0, 1.0} -- `LODUtilities.cpp:150-161`, `:183-212`
/// Running the pipeline twice must be a bit-identical no-op, which is why step 2 is skipped when the
/// input is already unit-sum: re-dividing by a sum of `0.99999994` would perturb every weight.
///
/// Inverse binds: a LEGAL DCC bind matrix WINS, the ref pose is the fallback. `FImportedBone` carries an
/// optional `DccInverseBind` (the adapter hands over Assimp's `aiBone::mOffsetMatrix`, already re-expressed
/// in skeleton space); when it is present and `ScaleInverseBindMatrix` accepts it (finite, affine,
/// invertible) it is adopted after the unit conversion. Only a bone WITHOUT one -- or with a singular /
/// non-finite one -- falls back to `Inverse(Composed[b])` derived from the ref pose (UE's row-vector
/// composition `Composed[b] = RefPose[b] * Composed[parent]` is `Composed[parent] * RefPose[b]` in
/// Maho's column-vector `FMat4`; `SkeletalMesh.cpp:2852-2877`). The two agree for a DCC whose bind pose
/// equals its rest pose and deliberately differ for a character authored in a T-pose but rigged with
/// A-pose nodes -- deriving from the ref pose there is exactly what tears the skin apart.
#pragma once

#include "SkeletalAssets.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief The smallest weight that still survives 16-bit quantisation (`BoneWeights.h:41-45`).
///
/// This is a SEMANTIC constant, not a magic epsilon: `1/65535` is the smallest representable non-zero
/// 16-bit bone weight. Do not "simplify" it to `1e-6`.
inline constexpr float KSkeletalWeightThreshold = 1.0f / 65535.0f;

/// @brief Per-element tolerance for a DCC inverse-bind CONSISTENCY comparison (plan §2.5 B2).
///
/// This is a matrix-element tolerance, not a distance, so the UE centimetre -> metre `x0.01` rule does
/// not apply. The value is the execution plan's decision (`> 1e-2` disagrees). A disagreement is never a
/// rejection: it is reported as a diagnostic (the DCC bind pose may legitimately differ from the node
/// ref pose, and it is the DCC matrix that gets adopted).
inline constexpr float KSkeletalDccInverseBindTolerance = 1.0e-2f;

/// @brief `true` when two ref-pose weights already sum to one closely enough to skip renormalising.
///
/// A four-term normalisation lands within a few ULPs of 1, so 1e-6 is comfortably inside the float noise
/// while still rejecting any input that genuinely needs normalising.
inline constexpr float KSkeletalIdempotentWeightSumEpsilon = 1.0e-6f;

// =============================================================================================
//  The import intermediate layer (the Maho counterpart of `FSkeletalMeshImportData`)
// =============================================================================================

/// @brief One flat (vertex, bone, weight) triple -- the UNSORTED import form.
///
/// UE's `FRawBoneInfluence` additionally carries the vertex index because its influence stream is flat
/// (`SkeletalMeshLODImporterData.h:209-222`); Maho keeps the same shape so the sort order is expressible.
struct FImportedInfluence
{
	std::uint32_t VertexIndex = 0;
	std::uint32_t BoneIndex   = 0;
	float         Weight      = 0.0f;
};

/// @brief One skeleton bone as read from the DCC (parent-relative local TRS, raw DCC units).
struct FImportedBone
{
	std::string   Name;
	std::uint32_t ParentIndex = KInvalidSkeletalBoneIndex;
	FVec3         P { 0.0f, 0.0f, 0.0f };
	FQuat         R { 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3         S { 1.0f, 1.0f, 1.0f };

	/// @brief `true` when the DCC supplied a bind matrix for this bone (`aiBone::mOffsetMatrix` /
	///        glTF `skins[].inverseBindMatrices`), already re-expressed in SKELETON space.
	///
	/// Defaults to `false`, which keeps every existing caller on the ref-pose-derived path unchanged.
	bool bHasDccInverseBind = false;

	/// @brief The DCC inverse bind in skeleton space and RAW DCC units; only read when
	///        `bHasDccInverseBind` is set. `BuildSkeletonAsset` converts it with
	///        `ScaleInverseBindMatrix(DccInverseBind, UniformScale)` and rejects it (warning + ref-pose
	///        fallback) when it is non-finite, non-affine or singular.
	FMat4 DccInverseBind = FMat4::Identity();
};

/// @brief One imported vertex (raw DCC units; `UniformScale` is applied by the build functions).
struct FImportedVertex
{
	FVec3 Position;
	FVec3 Normal { 0.0f, 1.0f, 0.0f };
	FVec4 Tangent { 0.0f, 0.0f, 0.0f, 1.0f };
	FVec2 UV0;
};

/// @brief A single imported skin mesh, already copied per section.
///
/// `SectionFirstIndex[s] .. SectionFirstIndex[s+1]` selects the section's index run and the values in that
/// run are SECTION-LOCAL (`0 .. SectionVertexCount[s]-1`), exactly the contract
/// `FSkeletalSectionAsset::FirstIndex` documents. `SectionFirstVertex` partitions `Vertices`.
struct FImportedSkinMesh
{
	std::vector<FImportedVertex>    Vertices;
	std::vector<std::uint32_t>      Indices;
	std::vector<FImportedInfluence> Influences; ///< flattened, unsorted (the pre-normalisation form)
	std::vector<FImportedBone>      Bones;
	std::vector<std::uint32_t>      SectionFirstIndex;
	std::vector<std::uint32_t>      SectionFirstVertex;
	std::vector<std::uint32_t>      SectionVertexCount;
	std::vector<std::uint32_t>      SectionMaterialSlot;
	std::vector<FSkeletalSocketAsset> Sockets;
};

/// @brief One imported node of the DCC scene graph, used for socket extraction.
struct FImportedNode
{
	std::string   Name;
	std::uint32_t ParentIndex = KInvalidSkeletalBoneIndex;
	FVec3         LocalPosition { 0.0f, 0.0f, 0.0f };
	FQuat         LocalRotation { 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3         LocalScale { 1.0f, 1.0f, 1.0f };
	std::uint32_t BoneIndex = KInvalidSkeletalBoneIndex; ///< index into `FImportedSkinMesh::Bones`, or invalid
};

/// @brief One channel of an imported animation, kept SPLIT per component so the baker does the merging.
///
/// Assimp splits position / rotation / scaling into three key arrays with independent time bases
/// (`aiNodeAnim::mPositionKeys` / `mRotationKeys` / `mScalingKeys`). The bake function merges their time
/// union and samples every component at every merged time, which is what makes one `FAnimKeyAsset` per
/// time possible.
struct FImportedAnimChannel
{
	std::uint32_t             NodeIndex = KInvalidSkeletalBoneIndex;
	std::vector<float>        PositionTimes;
	std::vector<FVec3>        Positions;
	std::vector<float>        RotationTimes;
	std::vector<FQuat>        Rotations;
	std::vector<float>        ScaleTimes;
	std::vector<FVec3>        Scales;
};

/// @brief One imported animation clip. Times are already seconds (the adapter divides by ticks/second).
struct FImportedAnimation
{
	std::string                     Name;
	float                           DurationSeconds = 0.0f;
	bool                            bLooping        = false;
	std::vector<FImportedAnimChannel> Channels;
};

/// @brief Diagnostics of ONE build step: the error (fatal) plus every non-fatal warning.
struct FSkeletalBuildDiagnostics
{
	bool                     bSucceeded = true;
	std::string              ErrorMessage;
	std::vector<std::string> Warnings;
	/// @brief The largest influence weight the build threw away (UE's `MaxIgnoredWeight` semantics,
	///        `LODUtilities.cpp:122-132`). Zero when nothing was dropped.
	float                    MaxIgnoredWeight = 0.0f;
};

// =============================================================================================
//  Weight normalisation / truncation / hole filling
// =============================================================================================

/// @brief The deterministic influence order: vertex ASC, then weight DESC, then bone ASC.
[[nodiscard]] inline bool SkeletalInfluenceLess(const FImportedInfluence& Left,
	const FImportedInfluence& Right) noexcept
{
	if (Left.VertexIndex != Right.VertexIndex)
	{
		return Left.VertexIndex < Right.VertexIndex;
	}
	if (Left.Weight != Right.Weight)
	{
		return Left.Weight > Right.Weight; // descending: the strongest influences survive the 4-cap
	}
	return Left.BoneIndex < Right.BoneIndex; // tie-break makes `std::sort` deterministic
}

/// @brief Normalises / truncates / fills `InOut` IN PLACE, following the five-step order above.
///
/// @param InOut        Flat influences; on return sorted and normalised.
/// @param VertexCount  Number of vertices the stream must cover (including vertices with no influence).
/// @param Diagnostics  Receives the dropped-weight warnings and `MaxIgnoredWeight`.
/// @return `false` only for an invalid INPUT (vertex index out of range / degenerate count); the
///         "nothing left" case is a legitimate result ({Bone 0, 1.0}) and returns `true`.
[[nodiscard]] inline bool NormalizeImportedInfluences(std::vector<FImportedInfluence>& InOut,
	std::uint32_t VertexCount, FSkeletalBuildDiagnostics& Diagnostics)
{
	if (VertexCount == 0u)
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "skeletal weight build: the vertex count must not be zero";
		return false;
	}

	bool bSanitized = false;
	for (FImportedInfluence& Influence : InOut)
	{
		if (static_cast<std::size_t>(Influence.VertexIndex) >= VertexCount)
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage =
				"skeletal weight build: an influence references vertex " + std::to_string(Influence.VertexIndex)
				+ " but the mesh has only " + std::to_string(VertexCount) + " vertices";
			return false;
		}
		// A non-finite or negative weight cannot participate in a convex combination. Treating it as 0
		// keeps the pipeline deterministic; the discard is reported so it is never silent.
		if (!std::isfinite(Influence.Weight) || Influence.Weight < 0.0f)
		{
			Influence.Weight = 0.0f;
			bSanitized       = true;
		}
	}
	if (bSanitized)
	{
		Diagnostics.Warnings.push_back(
			"skeletal weight build: non-finite or negative weights were treated as 0");
	}

	std::sort(InOut.begin(), InOut.end(), SkeletalInfluenceLess);

	std::vector<FImportedInfluence> Result;
	Result.reserve(InOut.size() + static_cast<std::size_t>(VertexCount));
	std::vector<float> NormalizedWeights;
	float              GlobalMaxIgnored = 0.0f;

	std::size_t Cursor = 0;
	for (std::uint32_t Vertex = 0; Vertex < VertexCount; ++Vertex)
	{
		const std::size_t Begin = Cursor;
		while (Cursor < InOut.size() && InOut[Cursor].VertexIndex == Vertex)
		{
			++Cursor;
		}
		const std::size_t End = Cursor;

		float TotalWeight = 0.0f;
		for (std::size_t Index = Begin; Index < End; ++Index)
		{
			TotalWeight += InOut[Index].Weight;
		}

		// Step 5: a vertex with no usable influence is rigidly attached to bone 0, never left empty
		// (UE: "known to happen with certain MAX skeletal setups", `LODUtilities.cpp:150-161`).
		if (!(TotalWeight > 0.0f))
		{
			FImportedInfluence Fallback;
			Fallback.VertexIndex = Vertex;
			Fallback.BoneIndex   = 0;
			Fallback.Weight      = 1.0f;
			Result.push_back(Fallback);
			continue;
		}

		// Idempotence: an already-normalised vertex is copied bit for bit. Re-dividing by `TotalWeight`
		// (which is 0.99999994, not 1.0) would change the low bits and break the `memcmp` guarantee.
		bool bAlreadyNormalized =
			std::fabs(TotalWeight - 1.0f) <= KSkeletalIdempotentWeightSumEpsilon
			&& (End - Begin) <= KSkeletalMaxInfluences;
		if (bAlreadyNormalized)
		{
			for (std::size_t Index = Begin; Index < End; ++Index)
			{
				if (!(InOut[Index].Weight >= KSkeletalWeightThreshold))
				{
					bAlreadyNormalized = false;
					break;
				}
			}
		}
		if (bAlreadyNormalized)
		{
			for (std::size_t Index = Begin; Index < End; ++Index)
			{
				Result.push_back(InOut[Index]);
			}
			continue;
		}

		// Step 2: normalise every weight first, because step 3's threshold is applied to NORMALISED
		// values (`LODUtilities.cpp:103-110`).
		NormalizedWeights.clear();
		NormalizedWeights.reserve(End - Begin);
		const float InverseTotal = 1.0f / TotalWeight;
		for (std::size_t Index = Begin; Index < End; ++Index)
		{
			NormalizedWeights.push_back(InOut[Index].Weight * InverseTotal);
		}

		// Step 3: keep at most four, discard below the 16-bit-representable threshold.
		float         KeptWeightSum = 0.0f;
		std::uint32_t KeptCount     = 0;
		float         MaxIgnored    = 0.0f;
		for (const float Weight : NormalizedWeights)
		{
			if (Weight >= KSkeletalWeightThreshold && KeptCount < KSkeletalMaxInfluences)
			{
				KeptWeightSum += Weight;
				++KeptCount;
			}
			else if (Weight > MaxIgnored)
			{
				MaxIgnored = Weight;
			}
		}

		if (KeptCount == 0u)
		{
			// Every influence was below the threshold: the same rigid attachment as "no influence".
			FImportedInfluence Fallback;
			Fallback.VertexIndex = Vertex;
			Fallback.BoneIndex   = 0;
			Fallback.Weight      = 1.0f;
			Result.push_back(Fallback);
			if (MaxIgnored > GlobalMaxIgnored)
			{
				GlobalMaxIgnored = MaxIgnored;
			}
			continue;
		}

		// Step 4: normalise the survivors. `KeptCount` is a prefix because the list is weight-sorted.
		const float InverseKept = 1.0f / KeptWeightSum;
		for (std::uint32_t Kept = 0; Kept < KeptCount; ++Kept)
		{
			FImportedInfluence Influence;
			Influence.VertexIndex = Vertex;
			Influence.BoneIndex   = InOut[Begin + Kept].BoneIndex;
			Influence.Weight      = NormalizedWeights[Kept] * InverseKept;
			Result.push_back(Influence);
		}

		if (MaxIgnored > 0.0f)
		{
			Diagnostics.Warnings.push_back("skeletal weight build: vertex " + std::to_string(Vertex)
				+ " dropped influence(s) below 1/65535 or past the 4-influence cap; MaxIgnoredWeight="
				+ std::to_string(MaxIgnored));
			if (MaxIgnored > GlobalMaxIgnored)
			{
				GlobalMaxIgnored = MaxIgnored;
			}
		}
	}

	if (GlobalMaxIgnored > 0.0f)
	{
		Diagnostics.MaxIgnoredWeight = (std::max)(Diagnostics.MaxIgnoredWeight, GlobalMaxIgnored);
		Diagnostics.Warnings.push_back("skeletal weight build: MaxIgnoredWeight="
			+ std::to_string(Diagnostics.MaxIgnoredWeight));
	}

	InOut = std::move(Result);
	return true;
}

// =============================================================================================
//  4x4 inverse (the exact fallback scalar algorithm UE uses when SSE is unavailable)
// =============================================================================================

/// @brief Inverts a 4x4 matrix; on a singular / non-finite determinant writes the identity and returns
///        `false` (UE `FMath::MatrixInverse`, `Engine/Source/Runtime/Core/Private/Math/UnrealMath.cpp:928-1032`).
///
/// This is a direct port of UE's scalar `FMatrix44f` inverse -- the same routine
/// `FMatrix::Inverse()` / `VectorMatrixInverse` fall back to -- adapted from UE's row-major
/// `M[row][col]` layout to `FMat4`'s column-major `At(col, row)` layout. It is duplicated instead of
/// included because `IMath.h` exposes no inverse and the asset layer may not include Render/PostProcess.
[[nodiscard]] inline bool SkeletalInvertMatrix4x4(const FMat4& In, FMat4& Out) noexcept
{
	float M[4][4];
	for (int Row = 0; Row < 4; ++Row)
	{
		for (int Col = 0; Col < 4; ++Col)
		{
			M[Row][Col] = In.At(Col, Row);
		}
	}

	float Tmp[4][4];
	Tmp[0][0] = M[2][2] * M[3][3] - M[2][3] * M[3][2];
	Tmp[0][1] = M[1][2] * M[3][3] - M[1][3] * M[3][2];
	Tmp[0][2] = M[1][2] * M[2][3] - M[1][3] * M[2][2];
	Tmp[1][0] = M[2][2] * M[3][3] - M[2][3] * M[3][2];
	Tmp[1][1] = M[0][2] * M[3][3] - M[0][3] * M[3][2];
	Tmp[1][2] = M[0][2] * M[2][3] - M[0][3] * M[2][2];
	Tmp[2][0] = M[1][2] * M[3][3] - M[1][3] * M[3][2];
	Tmp[2][1] = M[0][2] * M[3][3] - M[0][3] * M[3][2];
	Tmp[2][2] = M[0][2] * M[1][3] - M[0][3] * M[1][2];
	Tmp[3][0] = M[1][2] * M[2][3] - M[1][3] * M[2][2];
	Tmp[3][1] = M[0][2] * M[2][3] - M[0][3] * M[2][2];
	Tmp[3][2] = M[0][2] * M[1][3] - M[0][3] * M[1][2];

	float Det[4];
	Det[0] = M[1][1] * Tmp[0][0] - M[2][1] * Tmp[0][1] + M[3][1] * Tmp[0][2];
	Det[1] = M[0][1] * Tmp[1][0] - M[2][1] * Tmp[1][1] + M[3][1] * Tmp[1][2];
	Det[2] = M[0][1] * Tmp[2][0] - M[1][1] * Tmp[2][1] + M[3][1] * Tmp[2][2];
	Det[3] = M[0][1] * Tmp[3][0] - M[1][1] * Tmp[3][1] + M[2][1] * Tmp[3][2];

	const float Determinant = M[0][0] * Det[0] - M[1][0] * Det[1] + M[2][0] * Det[2]
		- M[3][0] * Det[3];
	if (Determinant == 0.0f || !std::isfinite(Determinant))
	{
		Out = FMat4::Identity();
		return false;
	}

	const float RDet = 1.0f / Determinant;
	float       Result[4][4];
	Result[0][0] = RDet * Det[0];
	Result[0][1] = -RDet * Det[1];
	Result[0][2] = RDet * Det[2];
	Result[0][3] = -RDet * Det[3];
	Result[1][0] = -RDet * (M[1][0] * Tmp[0][0] - M[2][0] * Tmp[0][1] + M[3][0] * Tmp[0][2]);
	Result[1][1] = RDet * (M[0][0] * Tmp[1][0] - M[2][0] * Tmp[1][1] + M[3][0] * Tmp[1][2]);
	Result[1][2] = -RDet * (M[0][0] * Tmp[2][0] - M[1][0] * Tmp[2][1] + M[3][0] * Tmp[2][2]);
	Result[1][3] = RDet * (M[0][0] * Tmp[3][0] - M[1][0] * Tmp[3][1] + M[2][0] * Tmp[3][2]);
	Result[2][0] = RDet
		* (M[1][0] * (M[2][1] * M[3][3] - M[2][3] * M[3][1])
			- M[2][0] * (M[1][1] * M[3][3] - M[1][3] * M[3][1])
			+ M[3][0] * (M[1][1] * M[2][3] - M[1][3] * M[2][1]));
	Result[2][1] = -RDet
		* (M[0][0] * (M[2][1] * M[3][3] - M[2][3] * M[3][1])
			- M[2][0] * (M[0][1] * M[3][3] - M[0][3] * M[3][1])
			+ M[3][0] * (M[0][1] * M[2][3] - M[0][3] * M[2][1]));
	Result[2][2] = RDet
		* (M[0][0] * (M[1][1] * M[3][3] - M[1][3] * M[3][1])
			- M[1][0] * (M[0][1] * M[3][3] - M[0][3] * M[3][1])
			+ M[3][0] * (M[0][1] * M[1][3] - M[0][3] * M[1][1]));
	Result[2][3] = -RDet
		* (M[0][0] * (M[1][1] * M[2][3] - M[1][3] * M[2][1])
			- M[1][0] * (M[0][1] * M[2][3] - M[0][3] * M[2][1])
			+ M[2][0] * (M[0][1] * M[1][3] - M[0][3] * M[1][1]));
	Result[3][0] = -RDet
		* (M[1][0] * (M[2][1] * M[3][2] - M[2][2] * M[3][1])
			- M[2][0] * (M[1][1] * M[3][2] - M[1][2] * M[3][1])
			+ M[3][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1]));
	Result[3][1] = RDet
		* (M[0][0] * (M[2][1] * M[3][2] - M[2][2] * M[3][1])
			- M[2][0] * (M[0][1] * M[3][2] - M[0][2] * M[3][1])
			+ M[3][0] * (M[0][1] * M[2][2] - M[0][2] * M[2][1]));
	Result[3][2] = -RDet
		* (M[0][0] * (M[1][1] * M[3][2] - M[1][2] * M[3][1])
			- M[1][0] * (M[0][1] * M[3][2] - M[0][2] * M[3][1])
			+ M[3][0] * (M[0][1] * M[1][2] - M[0][2] * M[1][1]));
	Result[3][3] = RDet
		* (M[0][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1])
			- M[1][0] * (M[0][1] * M[2][2] - M[0][2] * M[2][1])
			+ M[2][0] * (M[0][1] * M[1][2] - M[0][2] * M[1][1]));

	Out = FMat4{};
	for (int Row = 0; Row < 4; ++Row)
	{
		for (int Col = 0; Col < 4; ++Col)
		{
			Out.At(Col, Row) = Result[Row][Col];
		}
	}
	return true;
}

// =============================================================================================
//  DCC inverse bind -> metres (the unit half of "adopt the DCC bind pose")
// =============================================================================================

/// @brief Scales a DCC inverse-bind matrix from RAW DCC units to Maho metres.
///
/// A vertex stream multiplied by `S = UniformScale` needs `InvBind_s = S * InvBind_raw * S^-1`: the map
/// `p_bone = InvBind * p_model` must be unchanged by a pure unit change. For a scalar `S = c * I` that
/// similarity transform is the identity on the 3x3 linear part and multiplies the translation column by
/// `c` (`S * (L v + t)` is `L v + c t` because `S` also divides the input point by `c`), so ONLY
/// `At(3, 0..2)` changes and the rotation / shear half stays bit-identical. This is the
/// `Scale(c) * InvBind_dcc * Scale(1/c)` rule of the P0 plan; it matches the derived path, where
/// `Inverse(Composed_metres)` scales the translation by the same factor.
///
/// Rejection (returns `false`, never clamps) so the caller can fall back with a diagnostic:
///   - a non-positive / non-finite `UniformScale`;
///   - a non-finite matrix element;
///   - a non-affine matrix (`At(0..2, 3) != 0` or `At(3, 3) != 1`), where the translation column is not
///     the translation and the simple column scaling above is no longer the same transform;
///   - a singular / numerically degenerate 3x3 linear part, measured RELATIVE to the column lengths
///     (`|det| <= 1e-6 * |c0||c1||c2|`) so a millimetre-scale matrix is never mistaken for singular.
[[nodiscard]] inline bool ScaleInverseBindMatrix(const FMat4& RawDccInvBind, float UniformScale,
	FMat4& OutScaled) noexcept
{
	if (!(UniformScale > 0.0f) || !std::isfinite(UniformScale))
	{
		return false;
	}
	if (!SkeletalAssetDetail::IsFinite(RawDccInvBind))
	{
		return false;
	}

	// Affine form: the perspective row must be the homogeneous `(0, 0, 0, 1)`.
	constexpr float KAffineEpsilon = 1.0e-4f;
	if (std::fabs(RawDccInvBind.At(0, 3)) > KAffineEpsilon
		|| std::fabs(RawDccInvBind.At(1, 3)) > KAffineEpsilon
		|| std::fabs(RawDccInvBind.At(2, 3)) > KAffineEpsilon
		|| std::fabs(RawDccInvBind.At(3, 3) - 1.0f) > KAffineEpsilon)
	{
		return false;
	}

	const FVec3 Column0{ RawDccInvBind.At(0, 0), RawDccInvBind.At(0, 1), RawDccInvBind.At(0, 2) };
	const FVec3 Column1{ RawDccInvBind.At(1, 0), RawDccInvBind.At(1, 1), RawDccInvBind.At(1, 2) };
	const FVec3 Column2{ RawDccInvBind.At(2, 0), RawDccInvBind.At(2, 1), RawDccInvBind.At(2, 2) };
	const float Determinant = Column0.Cross(Column1).Dot(Column2);
	const float ColumnScale = Column0.Length() * Column1.Length() * Column2.Length();
	if (!std::isfinite(Determinant) || !std::isfinite(ColumnScale) || !(ColumnScale > 0.0f)
		|| std::fabs(Determinant) <= 1.0e-6f * ColumnScale)
	{
		return false;
	}

	OutScaled = RawDccInvBind;
	OutScaled.At(3, 0) *= UniformScale;
	OutScaled.At(3, 1) *= UniformScale;
	OutScaled.At(3, 2) *= UniformScale;
	return true;
}

// =============================================================================================
//  Ref-pose composition + inverse binds
// =============================================================================================

/// @brief Composes every bone's root-space matrix from the parent-relative ref pose.
///
/// UE's `SkeletalMesh.cpp:2852-2877` writes `Composed[b] = RefPose[b] * Composed[parent]` in its
/// ROW-vector `FMatrix` convention. Maho's `FMat4` is COLUMN-vector, so the same composition is
/// `Composed[b] = Composed[parent] * RefPose[b]`; writing UE's order here would apply the parent
/// transform BEFORE the local one and mirror the whole skeleton.
///
/// @return `false` for a parent index out of range, a self-parent or a cycle. The array order in
///         `Bones` does not matter (the chain walk is explicit), which lets an importer feed a DFS order
///         without depending on it.
[[nodiscard]] inline bool ComposeRefPoseMatrices(const std::vector<FImportedBone>& Bones,
	std::vector<FMat4>& OutComposed)
{
	OutComposed.assign(Bones.size(), FMat4::Identity());
	if (Bones.empty() || Bones.size() > KSkeletalMaxBones)
	{
		return false;
	}

	// 0 = unvisited, 1 = on the current chain, 2 = composed. The explicit chain stack detects a cycle in
	// O(N) without recursion: a chain is at most `Bones.size()` deep (2048), and a recursive walk of a
	// 2048-bone chain would be a stack-overflow hazard on the default Windows stack.
	std::vector<std::uint8_t>            State(Bones.size(), 0u);
	std::vector<std::uint32_t>           Chain;
	Chain.reserve(Bones.size());
	for (std::uint32_t Start = 0; Start < Bones.size(); ++Start)
	{
		if (State[Start] == 2u)
		{
			continue;
		}

		Chain.clear();
		std::uint32_t Cursor       = Start;
		bool          bReachedRoot = false;
		while (Cursor != KInvalidSkeletalBoneIndex && State[Cursor] == 0u)
		{
			State[Cursor] = 1u;
			Chain.push_back(Cursor);

			const std::uint32_t Parent = Bones[Cursor].ParentIndex;
			if (Parent == KInvalidSkeletalBoneIndex)
			{
				bReachedRoot = true;
				break;
			}
			if (Parent == Cursor || Parent >= Bones.size())
			{
				return false;
			}
			Cursor = Parent;
		}
		// `State[Cursor] == 1` can only be a bone still on THIS chain, because every earlier chain is
		// fully unwound to 2 before the next start. A chain that legitimately ended at its root is not a
		// cycle, hence the explicit flag.
		if (!bReachedRoot && Cursor != KInvalidSkeletalBoneIndex && State[Cursor] == 1u)
		{
			return false;
		}

		for (std::size_t Index = Chain.size(); Index-- > 0u;)
		{
			const std::uint32_t Bone  = Chain[Index];
			const FImportedBone& Entry = Bones[Bone];
			const FMat4 Local = FMat4::MakeTRS(Entry.P, Entry.R, Entry.S);
			// Maho's `FMat4` is COLUMN-vector (`p' = M * p`), while UE's `FMatrix` is ROW-vector
			// (`p' = p * M`). UE's `Local * Composed[parent]` is therefore `Composed[parent] * Local`
			// here: the parent transform is applied to the already-local point, never the reverse.
			OutComposed[Bone] = (Entry.ParentIndex == KInvalidSkeletalBoneIndex)
				? Local
				: OutComposed[Entry.ParentIndex] * Local;
			State[Bone] = 2u;
		}
	}
	return true;
}

/// @brief Builds `InverseBindMatrices[b] = Inverse(Composed[b])` from the already-composed ref pose.
///
/// A singular ref pose (a zero scale component) cannot be inverted; UE warns "Zero scale isn't allowed
/// on ref pose" (`SkeletalMesh.cpp:2864-2873`) and keeps going. This function writes the identity for
/// that bone and records the warning, so the asset stays loadable and the defect is visible.
[[nodiscard]] inline bool BuildInverseBindMatrices(const std::vector<FImportedBone>& Bones,
	const std::vector<FMat4>& Composed, std::vector<FMat4>& OutInverseBind,
	std::vector<std::string>& OutWarnings)
{
	if (Composed.size() != Bones.size() || Bones.empty())
	{
		return false;
	}
	OutInverseBind.assign(Bones.size(), FMat4::Identity());
	for (std::size_t Bone = 0; Bone < Bones.size(); ++Bone)
	{
		if (!SkeletalInvertMatrix4x4(Composed[Bone], OutInverseBind[Bone]))
		{
			OutInverseBind[Bone] = FMat4::Identity();
			OutWarnings.push_back("skeleton bone '" + Bones[Bone].Name
				+ "': the ref-pose matrix is singular (zero scale?); inverse bind fell back to identity "
				  "(UE SkeletalMesh.cpp:2864-2873)");
		}
	}
	return true;
}

/// @brief Largest absolute element difference between two matrices (for the DCC consistency warning).
[[nodiscard]] inline float MaxSkeletalMatrixDifference(const FMat4& Left, const FMat4& Right) noexcept
{
	float Difference = 0.0f;
	for (int Element = 0; Element < 16; ++Element)
	{
		Difference = (std::max)(Difference, std::fabs(Left.M[Element] - Right.M[Element]));
	}
	return Difference;
}

/// @brief `true` when a DCC inverse-bind matrix agrees with the ref-pose-derived one within `Tolerance`.
///
/// A consistency PROBE only (a bone that several meshes share must be compared before it is reused, and a
/// bind pose that differs from the rest pose is worth one diagnostic line). It never decides adoption:
/// that is `FImportedBone::bHasDccInverseBind` + `ScaleInverseBindMatrix`.
[[nodiscard]] inline bool CompareDccInverseBind(const FMat4& DccMatrix, const FMat4& DerivedMatrix,
	float Tolerance = KSkeletalDccInverseBindTolerance) noexcept
{
	return MaxSkeletalMatrixDifference(DccMatrix, DerivedMatrix) <= Tolerance;
}

// =============================================================================================
//  Skeleton build
// =============================================================================================

/// @brief Builds a validated `FSkeletonAsset` from the imported bones + sockets.
///
/// Inverse-bind precedence (the fix for "A-pose nodes + T-pose bind" characters):
///   1. `Entry.bHasDccInverseBind && ScaleInverseBindMatrix(...)` -> the DCC matrix is ADOPTED
///      (converted to metres; the 3x3 half is kept verbatim and the translation column is scaled);
///   2. otherwise `Inverse(Composed[b])` from the ref pose, with a warning when a DCC matrix was present
///      but rejected (non-finite, non-affine or singular).
///
/// @param ImportedBones    Parent-relative local TRS in raw DCC units, optionally carrying a DCC bind.
/// @param ImportedSockets  Sockets to add; an empty `BoneName` is resolved to the root and written back.
/// @param UniformScale     DCC unit -> metre factor. Default 1.0 because glTF is metres; an FBX exported
///                         in centimetres must pass 0.01 explicitly (NEVER UE's 100).
/// @param OutSkeleton      Untouched unless the build succeeds.
/// @return `false` with `Diagnostics.ErrorMessage` on: empty/duplicate bone name, no root, multiple
///         roots, a cycle, a non-finite transform, or a rejected socket.
[[nodiscard]] inline bool BuildSkeletonAsset(const std::vector<FImportedBone>& ImportedBones,
	const std::vector<FSkeletalSocketAsset>& ImportedSockets, float UniformScale,
	FSkeletonAsset& OutSkeleton, FSkeletalBuildDiagnostics& Diagnostics)
{
	if (!(UniformScale > 0.0f) || !std::isfinite(UniformScale))
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage =
			"skeletal import: UniformScale must be a positive finite number (got "
			+ std::to_string(UniformScale) + "); glTF is metres, so the default is 1.0";
		return false;
	}
	if (ImportedBones.empty() || ImportedBones.size() > KSkeletalMaxBones)
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "skeletal import: the skeleton must have between 1 and 2048 bones";
		return false;
	}

	std::vector<FImportedBone> Bones = ImportedBones;
	for (std::size_t Bone = 0; Bone < Bones.size(); ++Bone)
	{
		FImportedBone& Entry = Bones[Bone];
		if (Entry.Name.empty())
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal import: bone " + std::to_string(Bone)
				+ " has an empty name (bone names are the only identity; a name is never invented)";
			return false;
		}
		for (std::size_t Other = 0; Other < Bone; ++Other)
		{
			if (Bones[Other].Name == Entry.Name)
			{
				Diagnostics.bSucceeded = false;
				Diagnostics.ErrorMessage = "skeletal import: duplicate bone name '" + Entry.Name
					+ "' (UE rejects duplicates in two layers, FbxSkeletalMeshImport.cpp:1080-1099)";
				return false;
			}
		}

		if (!std::isfinite(Entry.P.X) || !std::isfinite(Entry.P.Y) || !std::isfinite(Entry.P.Z)
			|| !std::isfinite(Entry.R.X) || !std::isfinite(Entry.R.Y) || !std::isfinite(Entry.R.Z)
			|| !std::isfinite(Entry.R.W) || !std::isfinite(Entry.S.X) || !std::isfinite(Entry.S.Y)
			|| !std::isfinite(Entry.S.Z))
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal import: bone '" + Entry.Name
				+ "' has a non-finite ref transform";
			return false;
		}

		// A parent outside this skeleton is a cross-mesh reference: promote it to a root. A self-parent
		// is a cycle and is rejected (never "repaired").
		if (Entry.ParentIndex == static_cast<std::uint32_t>(Bone))
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal import: bone '" + Entry.Name + "' is its own parent";
			return false;
		}
		if (Entry.ParentIndex != KInvalidSkeletalBoneIndex && Entry.ParentIndex >= Bones.size())
		{
			Diagnostics.Warnings.push_back("skeletal import: bone '" + Entry.Name
				+ "' referenced a parent outside the skeleton; promoted to root");
			Entry.ParentIndex = KInvalidSkeletalBoneIndex;
		}

		const float Length = std::sqrt(Entry.R.X * Entry.R.X + Entry.R.Y * Entry.R.Y
			+ Entry.R.Z * Entry.R.Z + Entry.R.W * Entry.R.W);
		if (!(Length > 1.0e-6f))
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal import: bone '" + Entry.Name
				+ "' has a zero-length ref rotation quaternion";
			return false;
		}
		Entry.R = Entry.R.Normalized();
		Entry.P = Entry.P * UniformScale;
	}

	std::size_t RootCount = 0;
	for (const FImportedBone& Entry : Bones)
	{
		if (Entry.ParentIndex == KInvalidSkeletalBoneIndex)
		{
			++RootCount;
		}
	}
	if (RootCount != 1u)
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "skeletal import: exactly one root bone is required (got "
			+ std::to_string(RootCount) + "); UE: \"We only support single root bone\"";
		return false;
	}

	std::vector<FMat4> Composed;
	if (!ComposeRefPoseMatrices(Bones, Composed))
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage =
			"skeletal import: the bone hierarchy contains a cycle (no topologically valid ref pose)";
		return false;
	}

	FSkeletonAsset Built;
	Built.Bones.resize(Bones.size());
	for (std::size_t Bone = 0; Bone < Bones.size(); ++Bone)
	{
		Built.Bones[Bone].Name        = Bones[Bone].Name;
		Built.Bones[Bone].ParentIndex = Bones[Bone].ParentIndex;
		Built.Bones[Bone].RefPosition = Bones[Bone].P;
		Built.Bones[Bone].RefRotation = Bones[Bone].R;
		Built.Bones[Bone].RefScale    = Bones[Bone].S;
	}

	for (const FSkeletalSocketAsset& ImportedSocket : ImportedSockets)
	{
		FSkeletalSocketAsset Socket = ImportedSocket;
		if (!std::isfinite(Socket.RelativeLocation.X) || !std::isfinite(Socket.RelativeLocation.Y)
			|| !std::isfinite(Socket.RelativeLocation.Z) || !std::isfinite(Socket.RelativeScale.X)
			|| !std::isfinite(Socket.RelativeScale.Y) || !std::isfinite(Socket.RelativeScale.Z))
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal import: socket '" + Socket.Name
				+ "' has a non-finite relative transform";
			return false;
		}
		Socket.RelativeLocation = Socket.RelativeLocation * UniformScale;
		Socket.RelativeRotation = Socket.RelativeRotation.Normalized();
		if (!AddSkeletalSocket(Built, std::move(Socket)))
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal import: socket '" + ImportedSocket.Name
				+ "' was rejected (duplicate name or a bone name that does not exist)";
			return false;
		}
	}

	// ── Inverse binds: the DCC bind pose wins when it is legal, the ref pose is the fallback ──
	//
	// The ref-pose table is ALWAYS built first: it is both the fallback and the consistency reference a
	// caller can compare against. A DCC matrix is then adopted bone by bone, which is what keeps a
	// character whose node rest pose (A-pose) differs from its bind pose (T-pose) from being torn apart:
	// deriving the inverse bind from the A-pose nodes would make the T-pose mesh follow the wrong space.
	std::vector<FMat4> DerivedInverseBind;
	if (!BuildInverseBindMatrices(Bones, Composed, DerivedInverseBind, Diagnostics.Warnings))
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "skeletal import: the inverse-bind table could not be built";
		return false;
	}

	Built.InverseBindMatrices.assign(Bones.size(), FMat4::Identity());
	std::size_t AdoptedDccInverseBinds = 0;
	for (std::size_t Bone = 0; Bone < Bones.size(); ++Bone)
	{
		Built.InverseBindMatrices[Bone] = DerivedInverseBind[Bone];
		if (!Bones[Bone].bHasDccInverseBind)
		{
			continue;
		}
		FMat4 ScaledDccInverseBind;
		if (!ScaleInverseBindMatrix(Bones[Bone].DccInverseBind, UniformScale, ScaledDccInverseBind))
		{
			Diagnostics.Warnings.push_back("skeletal import: bone '" + Bones[Bone].Name
				+ "' carries a DCC inverse bind that is non-finite, non-affine or singular; the ref-pose "
				  "derived matrix was used instead");
			continue;
		}
		Built.InverseBindMatrices[Bone] = ScaledDccInverseBind;
		++AdoptedDccInverseBinds;
	}
	if (AdoptedDccInverseBinds > 0u)
	{
		Diagnostics.Warnings.push_back("skeletal import: adopted " + std::to_string(AdoptedDccInverseBinds)
			+ " of " + std::to_string(Bones.size())
			+ " DCC inverse-bind matrices (the DCC bind pose takes precedence over the node ref pose; "
			  "the remaining bones use the ref-pose-derived matrix)");
	}

	// Skeleton bounds are the AABB of the composed bone ORIGINS. The mesh's own bounds are the ones a
	// renderer culls with; these exist so an empty preview still has a meaningful box.
	Built.BoundsMin = FVec3{ Composed.front().At(3, 0), Composed.front().At(3, 1),
		Composed.front().At(3, 2) };
	Built.BoundsMax = Built.BoundsMin;
	for (const FMat4& Matrix : Composed)
	{
		const FVec3 Origin{ Matrix.At(3, 0), Matrix.At(3, 1), Matrix.At(3, 2) };
		Built.BoundsMin.X = (std::min)(Built.BoundsMin.X, Origin.X);
		Built.BoundsMin.Y = (std::min)(Built.BoundsMin.Y, Origin.Y);
		Built.BoundsMin.Z = (std::min)(Built.BoundsMin.Z, Origin.Z);
		Built.BoundsMax.X = (std::max)(Built.BoundsMax.X, Origin.X);
		Built.BoundsMax.Y = (std::max)(Built.BoundsMax.Y, Origin.Y);
		Built.BoundsMax.Z = (std::max)(Built.BoundsMax.Z, Origin.Z);
	}

	CollectSkeletonAssetWarnings(Built, Diagnostics.Warnings);
	if (!Built.IsValid())
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage =
			"skeletal import: the built skeleton failed FSkeletonAsset::IsValid()";
		return false;
	}

	OutSkeleton = std::move(Built);
	return true;
}

// =============================================================================================
//  Section split + per-section BoneMap
// =============================================================================================

/// @brief A unit tangent perpendicular to `Normal`, used when the DCC supplies no tangent frame.
[[nodiscard]] inline FVec4 MakeSkeletalFallbackTangent(const FVec3& Normal) noexcept
{
	const FVec3 Unit = (Normal.LengthSq() > 1.0e-12f) ? Normal.Normalized() : FVec3{ 0.0f, 1.0f, 0.0f };
	const FVec3 Axis = (std::fabs(Unit.Y) > 0.9f) ? FVec3{ 1.0f, 0.0f, 0.0f } : FVec3{ 0.0f, 1.0f, 0.0f };
	const FVec3 Tangent = Axis.Cross(Unit).Normalized();
	return FVec4{ Tangent.X, Tangent.Y, Tangent.Z, 1.0f };
}

/// @brief Builds a `FSkeletalMeshAsset` from one imported skin mesh.
///
/// Section splitting (execution plan §2.5 B3):
///   1. the imported sections already group geometry by material (same-material meshes were merged by
///      the adapter);
///   2. each section's vertices are copied (never shared with another section);
///   3. `BoneMap` = the section's used global bones, ascending and unique (`AddUnique` semantics of
///      `SkeletalMeshTools.cpp:552-560`);
///   4. each vertex's influence bone index is rewritten to the section-local index;
///   5. `MaxBoneInfluences` = the section's maximum non-zero influence count
///      (`SkeletalMeshLODModel.cpp:281`).
///
/// A section that needs more than 256 local bones is a HARD ERROR: Maho's GPU ABI is `4 x uint8`
/// (`GpuSkinningTypes.h:52-55`) and this is the deliberate divergence from UE's 16-bit fallback.
///
/// @param Imported           Already normalised (`NormalizeImportedInfluences`) and section-copied.
/// @param Skeleton           Must be valid.
/// @param SkeletonGuid       The guid the skeleton asset is stored under (the struct carries no guid).
/// @param MaterialSlotGuids  One guid per entry of `Imported.SectionMaterialSlot`.
/// @param UniformScale       DCC unit -> metre factor.
[[nodiscard]] inline bool BuildSkeletalMeshAsset(const FImportedSkinMesh& Imported,
	const FSkeletonAsset& Skeleton, const FAssetGuid& SkeletonGuid,
	const std::vector<FAssetGuid>& MaterialSlotGuids, float UniformScale,
	FSkeletalMeshAsset& OutMesh, FSkeletalBuildDiagnostics& Diagnostics)
{
	if (!Skeleton.IsValid())
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "skeletal mesh build: the skeleton is invalid";
		return false;
	}
	if (!SkeletonGuid.IsValid())
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "skeletal mesh build: SkeletonGuid must be valid";
		return false;
	}
	if (!(UniformScale > 0.0f) || !std::isfinite(UniformScale))
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "skeletal mesh build: UniformScale must be positive and finite";
		return false;
	}
	if (MaterialSlotGuids.empty())
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "skeletal mesh build: at least one material slot is required";
		return false;
	}

	const std::size_t SectionCount = Imported.SectionFirstVertex.size();
	if (SectionCount == 0u || Imported.SectionFirstIndex.size() != SectionCount
		|| Imported.SectionVertexCount.size() != SectionCount
		|| Imported.SectionMaterialSlot.size() != SectionCount)
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage =
			"skeletal mesh build: the four imported section arrays must have the same non-zero length";
		return false;
	}
	if (Imported.Vertices.empty() || Imported.Indices.empty() || (Imported.Indices.size() % 3u) != 0u)
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage =
			"skeletal mesh build: the mesh needs vertices and a triangle-multiple index buffer";
		return false;
	}

	// The sections must be an exact, ordered partition of both arrays (no gap, no overlap).
	std::size_t ExpectedVertex = 0;
	std::size_t ExpectedIndex  = 0;
	for (std::size_t Section = 0; Section < SectionCount; ++Section)
	{
		if (Imported.SectionFirstVertex[Section] != ExpectedVertex
			|| Imported.SectionFirstIndex[Section] != ExpectedIndex
			|| Imported.SectionVertexCount[Section] == 0u)
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage =
				"skeletal mesh build: section " + std::to_string(Section)
				+ " does not start where the previous one ended";
			return false;
		}
		ExpectedVertex += Imported.SectionVertexCount[Section];
		const std::size_t NextIndex = (Section + 1u < SectionCount)
			? static_cast<std::size_t>(Imported.SectionFirstIndex[Section + 1u])
			: Imported.Indices.size();
		if (NextIndex <= ExpectedIndex || ((NextIndex - ExpectedIndex) % 3u) != 0u)
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal mesh build: section " + std::to_string(Section)
				+ " has an index run that is not a non-zero multiple of three";
			return false;
		}
		ExpectedIndex = NextIndex;
	}
	if (ExpectedVertex != Imported.Vertices.size() || ExpectedIndex != Imported.Indices.size())
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage =
			"skeletal mesh build: the sections do not cover every vertex / index exactly once";
		return false;
	}

	// Flatten the influence stream into per-vertex ranges. The input is already sorted, so a prefix sum
	// over vertex counts is enough (and it is O(N) instead of a hash per vertex).
	std::vector<std::uint32_t> InfluenceStarts(Imported.Vertices.size() + 1u, 0u);
	std::uint32_t              PreviousVertex = 0u;
	bool                       bHasPrevious   = false;
	for (const FImportedInfluence& Influence : Imported.Influences)
	{
		if (static_cast<std::size_t>(Influence.VertexIndex) >= Imported.Vertices.size())
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal mesh build: an influence references an out-of-range vertex";
			return false;
		}
		// The prefix-sum below slices one contiguous run per vertex, so the stream MUST already have been
		// sorted by NormalizeImportedInfluences. A silently unsorted stream would mis-assign weights.
		if (bHasPrevious && Influence.VertexIndex < PreviousVertex)
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage =
				"skeletal mesh build: the influence stream is not vertex-sorted; run "
				"NormalizeImportedInfluences first";
			return false;
		}
		PreviousVertex = Influence.VertexIndex;
		bHasPrevious   = true;
		if (static_cast<std::size_t>(Influence.BoneIndex) >= Skeleton.Bones.size())
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal mesh build: an influence references global bone "
				+ std::to_string(Influence.BoneIndex) + " but the skeleton has only "
				+ std::to_string(Skeleton.Bones.size()) + " bones";
			return false;
		}
		if (!(Influence.Weight > 0.0f) || !std::isfinite(Influence.Weight))
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage =
				"skeletal mesh build: an influence has a non-positive / non-finite weight (the stream "
				"must be normalised by NormalizeImportedInfluences first)";
			return false;
		}
		++InfluenceStarts[static_cast<std::size_t>(Influence.VertexIndex) + 1u];
	}
	for (std::size_t Vertex = 1; Vertex < InfluenceStarts.size(); ++Vertex)
	{
		InfluenceStarts[Vertex] += InfluenceStarts[Vertex - 1u];
	}

	FSkeletalMeshAsset Built;
	Built.SkeletonGuid        = SkeletonGuid;
	Built.MaterialSlotGuids   = MaterialSlotGuids;
	Built.Vertices.resize(Imported.Vertices.size());

	std::size_t VertexCursor = 0;
	std::size_t IndexCursor  = 0;
	for (std::size_t SectionIndex = 0; SectionIndex < SectionCount; ++SectionIndex)
	{
		const std::uint32_t FirstVertex = Imported.SectionFirstVertex[SectionIndex];
		const std::uint32_t VertexCount = Imported.SectionVertexCount[SectionIndex];
		const std::uint32_t FirstIndex  = Imported.SectionFirstIndex[SectionIndex];
		const std::size_t NextIndex = (SectionIndex + 1u < SectionCount)
			? static_cast<std::size_t>(Imported.SectionFirstIndex[SectionIndex + 1u])
			: Imported.Indices.size();
		const std::uint32_t TriangleCount = static_cast<std::uint32_t>((NextIndex - FirstIndex) / 3u);

		if (Imported.SectionMaterialSlot[SectionIndex] >= MaterialSlotGuids.size())
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal mesh build: section " + std::to_string(SectionIndex)
				+ " references material slot "
				+ std::to_string(Imported.SectionMaterialSlot[SectionIndex]);
			return false;
		}

		// Step 3: the section's local palette, ascending and unique.
		std::vector<std::uint32_t> BoneMap;
		BoneMap.reserve(16);
		for (std::uint32_t Local = 0; Local < VertexCount; ++Local)
		{
			const std::size_t Vertex = static_cast<std::size_t>(FirstVertex) + Local;
			const std::uint32_t Begin = InfluenceStarts[Vertex];
			const std::uint32_t End   = InfluenceStarts[Vertex + 1u];
			if (Begin == End)
			{
				BoneMap.push_back(0u); // the rigid fallback used below also needs bone 0 in the palette
				continue;
			}
			for (std::uint32_t Slot = Begin; Slot < End; ++Slot)
			{
				BoneMap.push_back(Imported.Influences[Slot].BoneIndex);
			}
		}
		std::sort(BoneMap.begin(), BoneMap.end());
		BoneMap.erase(std::unique(BoneMap.begin(), BoneMap.end()), BoneMap.end());

		if (BoneMap.size() > KSkeletalMaxSectionLocalBones)
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "skeletal mesh build: section " + std::to_string(SectionIndex)
				+ " needs " + std::to_string(BoneMap.size())
				+ " distinct bones but Maho's GPU skinning stores a section-local bone index in 8-bit, "
				  "so the maximum local bone index is 255 (256 entries). Widening to 16-bit is NOT "
				  "supported; this is the deliberate divergence from UE SkeletalMeshLODModel.cpp:288-305";
			return false;
		}

		FSkeletalSectionAsset Section;
		Section.FirstVertex      = static_cast<std::uint32_t>(VertexCursor);
		Section.NumVertices      = VertexCount;
		Section.FirstIndex       = static_cast<std::uint32_t>(IndexCursor);
		Section.NumTriangles     = TriangleCount;
		Section.MaterialSlot     = Imported.SectionMaterialSlot[SectionIndex];
		Section.MaxBoneInfluences = 0;
		Section.BoneMap          = BoneMap;

		for (std::uint32_t LocalVertex = 0; LocalVertex < VertexCount; ++LocalVertex)
		{
			const std::size_t SourceVertex = static_cast<std::size_t>(FirstVertex) + LocalVertex;
			const FImportedVertex& Source = Imported.Vertices[SourceVertex];
			FSkeletalVertexAsset& Target = Built.Vertices[VertexCursor + LocalVertex];

			Target.Position = Source.Position * UniformScale;
			Target.Normal   = (Source.Normal.LengthSq() > 1.0e-12f) ? Source.Normal.Normalized()
																	 : FVec3{ 0.0f, 1.0f, 0.0f };
			Target.UV0      = Source.UV0;

			const FVec3 Tangent{ Source.Tangent.X, Source.Tangent.Y, Source.Tangent.Z };
			Target.Tangent = (Tangent.LengthSq() > 1.0e-12f)
				? FVec4{ Tangent.Normalized().X, Tangent.Normalized().Y, Tangent.Normalized().Z,
					  (Source.Tangent.W < 0.0f) ? -1.0f : 1.0f }
				: MakeSkeletalFallbackTangent(Target.Normal);

			const std::uint32_t Begin = InfluenceStarts[SourceVertex];
			const std::uint32_t End   = InfluenceStarts[SourceVertex + 1u];
			if (Begin == End)
			{
				Target.Influences[0].BoneIndex = 0u;
				Target.Influences[0].Weight    = 1.0f;
				Target.NumInfluences           = 1u;
			}
			else
			{
				if (End - Begin > KSkeletalMaxInfluences)
				{
					Diagnostics.bSucceeded = false;
					Diagnostics.ErrorMessage = "skeletal mesh build: vertex "
						+ std::to_string(SourceVertex) + " kept " + std::to_string(End - Begin)
						+ " influences (the normaliser must cap at 4)";
					return false;
				}
				float WeightSum = 0.0f;
				for (std::uint32_t Slot = Begin; Slot < End; ++Slot)
				{
					const FImportedInfluence& Influence = Imported.Influences[Slot];
					const auto Found = std::lower_bound(BoneMap.begin(), BoneMap.end(),
						Influence.BoneIndex);
					if (Found == BoneMap.end() || *Found != Influence.BoneIndex)
					{
						Diagnostics.bSucceeded = false;
						Diagnostics.ErrorMessage =
							"skeletal mesh build: an influence bone is missing from its section palette";
						return false;
					}
					const std::uint32_t LocalBone = static_cast<std::uint32_t>(
						std::distance(BoneMap.begin(), Found));
					const std::uint32_t Index = Slot - Begin;
					Target.Influences[Index].BoneIndex = LocalBone;
					Target.Influences[Index].Weight    = Influence.Weight;
					WeightSum += Influence.Weight;
				}
				if (std::fabs(WeightSum - 1.0f) > KSkeletalWeightSumEpsilon)
				{
					Diagnostics.bSucceeded = false;
					Diagnostics.ErrorMessage =
						"skeletal mesh build: a vertex has weights that do not sum to 1; run "
						"NormalizeImportedInfluences first";
					return false;
				}
				Target.NumInfluences = End - Begin;
			}

			if (Target.NumInfluences > Section.MaxBoneInfluences)
			{
				Section.MaxBoneInfluences = Target.NumInfluences;
			}
		}

		// Section-local indices are appended unchanged; `FirstVertex` is the base vertex a consumer adds.
		for (std::size_t Offset = 0; Offset < static_cast<std::size_t>(TriangleCount) * 3u; ++Offset)
		{
			const std::uint32_t Index = Imported.Indices[FirstIndex + Offset];
			if (Index >= VertexCount)
			{
				Diagnostics.bSucceeded = false;
				Diagnostics.ErrorMessage = "skeletal mesh build: section " + std::to_string(SectionIndex)
					+ " has a section-local index " + std::to_string(Index) + " outside "
					+ std::to_string(VertexCount) + " vertices";
				return false;
			}
		}

		Built.Indices.insert(Built.Indices.end(),
			Imported.Indices.begin() + static_cast<std::ptrdiff_t>(FirstIndex),
			Imported.Indices.begin() + static_cast<std::ptrdiff_t>(NextIndex));
		VertexCursor += VertexCount;
		IndexCursor += static_cast<std::size_t>(TriangleCount) * 3u;
		Built.Sections.push_back(std::move(Section));
	}

	// AABB from the final (scaled) vertex positions.
	Built.BoundsMin = FVec3{ Built.Vertices.front().Position.X, Built.Vertices.front().Position.Y,
		Built.Vertices.front().Position.Z };
	Built.BoundsMax = Built.BoundsMin;
	for (const FSkeletalVertexAsset& Vertex : Built.Vertices)
	{
		Built.BoundsMin.X = (std::min)(Built.BoundsMin.X, Vertex.Position.X);
		Built.BoundsMin.Y = (std::min)(Built.BoundsMin.Y, Vertex.Position.Y);
		Built.BoundsMin.Z = (std::min)(Built.BoundsMin.Z, Vertex.Position.Z);
		Built.BoundsMax.X = (std::max)(Built.BoundsMax.X, Vertex.Position.X);
		Built.BoundsMax.Y = (std::max)(Built.BoundsMax.Y, Vertex.Position.Y);
		Built.BoundsMax.Z = (std::max)(Built.BoundsMax.Z, Vertex.Position.Z);
	}

	if (!Built.IsValid(Skeleton))
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage =
			"skeletal mesh build: the built mesh failed FSkeletalMeshAsset::IsValid(skeleton)";
		return false;
	}

	OutMesh = std::move(Built);
	return true;
}

// =============================================================================================
//  Socket extraction (`SOCKET_<Name>` convention)
// =============================================================================================

/// @brief Extracts `SOCKET_<Name>` nodes whose DIRECT parent is a bone (UE Interchange convention,
///        `InterchangeSkeletalMeshFactory.cpp:1864-1914`). Every other node is ignored.
///
/// A node whose parent is not a bone is deliberately ignored (the convention is "socket on a bone"),
/// and a duplicate socket name is skipped with a warning rather than silently overriding an earlier one.
[[nodiscard]] inline bool ExtractSocketsFromImportedNodes(const std::vector<FImportedNode>& Nodes,
	const std::vector<FImportedBone>& Bones, float UniformScale,
	std::vector<FSkeletalSocketAsset>& OutSockets, FSkeletalBuildDiagnostics& Diagnostics)
{
	if (!(UniformScale > 0.0f) || !std::isfinite(UniformScale))
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "socket extraction: UniformScale must be positive and finite";
		return false;
	}

	constexpr std::string_view KSocketPrefix = "SOCKET_";
	OutSockets.clear();

	for (const FImportedNode& Node : Nodes)
	{
		if (Node.Name.size() <= KSocketPrefix.size()
			|| Node.Name.compare(0u, KSocketPrefix.size(), KSocketPrefix) != 0)
		{
			continue;
		}
		if (Node.ParentIndex == KInvalidSkeletalBoneIndex
			|| static_cast<std::size_t>(Node.ParentIndex) >= Nodes.size())
		{
			continue;
		}
		const FImportedNode& Parent = Nodes[Node.ParentIndex];
		if (Parent.BoneIndex == KInvalidSkeletalBoneIndex
			|| static_cast<std::size_t>(Parent.BoneIndex) >= Bones.size())
		{
			continue; // the DIRECT parent is not a bone -> not a socket by this convention
		}

		FSkeletalSocketAsset Socket;
		Socket.Name              = Node.Name.substr(KSocketPrefix.size());
		Socket.BoneName          = Bones[Parent.BoneIndex].Name;
		Socket.RelativeLocation  = Node.LocalPosition * UniformScale;
		Socket.RelativeRotation  = Node.LocalRotation.Normalized();
		Socket.RelativeScale     = Node.LocalScale;
		Socket.bForceAlwaysAnimated = true;

		if (Socket.Name.empty() || !std::isfinite(Socket.RelativeLocation.X)
			|| !std::isfinite(Socket.RelativeLocation.Y) || !std::isfinite(Socket.RelativeLocation.Z))
		{
			Diagnostics.Warnings.push_back("socket extraction: a SOCKET_ node has an empty/invalid name "
				"or a non-finite transform; skipped");
			continue;
		}

		bool bDuplicate = false;
		for (const FSkeletalSocketAsset& Existing : OutSockets)
		{
			if (Existing.Name == Socket.Name)
			{
				bDuplicate = true;
				break;
			}
		}
		if (bDuplicate)
		{
			Diagnostics.Warnings.push_back("socket extraction: duplicate socket '" + Socket.Name
				+ "' was skipped (a socket never silently overrides another)");
			continue;
		}
		OutSockets.push_back(std::move(Socket));
	}
	return true;
}

// =============================================================================================
//  Animation baking
// =============================================================================================

/// @brief Shortest-path spherical interpolation (UE `FQuat::Slerp`).
[[nodiscard]] inline FQuat SkeletalSlerp(FQuat From, FQuat To, float Alpha) noexcept
{
	float Dot = From.X * To.X + From.Y * To.Y + From.Z * To.Z + From.W * To.W;
	if (Dot < 0.0f)
	{
		To = FQuat{ -To.X, -To.Y, -To.Z, -To.W };
		Dot = -Dot;
	}
	if (Dot > 0.9995f)
	{
		// Nearly parallel: normalised lerp is numerically stable and visually identical.
		FQuat Lerped{ From.X + (To.X - From.X) * Alpha, From.Y + (To.Y - From.Y) * Alpha,
			From.Z + (To.Z - From.Z) * Alpha, From.W + (To.W - From.W) * Alpha };
		return Lerped.Normalized();
	}
	const float Theta = std::acos((std::min)(Dot, 1.0f));
	const float SinTheta = std::sin(Theta);
	if (!(std::fabs(SinTheta) > 1.0e-6f))
	{
		return From.Normalized();
	}
	const float FromWeight = std::sin((1.0f - Alpha) * Theta) / SinTheta;
	const float ToWeight   = std::sin(Alpha * Theta) / SinTheta;
	return FQuat{ From.X * FromWeight + To.X * ToWeight, From.Y * FromWeight + To.Y * ToWeight,
		From.Z * FromWeight + To.Z * ToWeight, From.W * FromWeight + To.W * ToWeight }
		.Normalized();
}

namespace SkeletalAssetBuildDetail
{

/// @brief Linearly samples a sorted time/value track and clamps outside the first/last key.
[[nodiscard]] inline FVec3 SampleVec3Track(const std::vector<float>& Times,
	const std::vector<FVec3>& Values, float Time, const FVec3& DefaultValue) noexcept
{
	if (Times.empty() || Values.size() != Times.size())
	{
		return DefaultValue;
	}
	if (Time <= Times.front())
	{
		return Values.front();
	}
	if (Time >= Times.back())
	{
		return Values.back();
	}
	std::size_t High = static_cast<std::size_t>(
		std::lower_bound(Times.begin(), Times.end(), Time) - Times.begin());
	if (High == 0u)
	{
		return Values.front();
	}
	const std::size_t Low = High - 1u;
	const float Span = Times[High] - Times[Low];
	const float Alpha = (Span > 1.0e-9f) ? ((Time - Times[Low]) / Span) : 0.0f;
	return Values[Low] + (Values[High] - Values[Low]) * Alpha;
}

/// @brief Shortest-path slerp sampling of a sorted rotation track.
[[nodiscard]] inline FQuat SampleQuatTrack(const std::vector<float>& Times,
	const std::vector<FQuat>& Values, float Time) noexcept
{
	if (Times.empty() || Values.size() != Times.size())
	{
		return FQuat{};
	}
	if (Time <= Times.front())
	{
		return Values.front();
	}
	if (Time >= Times.back())
	{
		return Values.back();
	}
	std::size_t High = static_cast<std::size_t>(
		std::lower_bound(Times.begin(), Times.end(), Time) - Times.begin());
	if (High == 0u)
	{
		return Values.front();
	}
	const std::size_t Low = High - 1u;
	const float Span = Times[High] - Times[Low];
	const float Alpha = (Span > 1.0e-9f) ? ((Time - Times[Low]) / Span) : 0.0f;
	return SkeletalSlerp(Values[Low], Values[High], Alpha);
}

} // namespace SkeletalAssetBuildDetail

/// @brief Bakes one `FImportedAnimation` into an `FAnimSequenceAsset`.
///
/// Every channel is matched to a bone through `NodeToBone` (the adapter's node -> bone table). A node
/// that is not a bone contributes NO track -- the runtime contract is "sampling only covers bones that
/// have a track" (`FAnimSequenceDesc`). Positions are multiplied by `UniformScale`; rotations are
/// normalised; scale is preserved. Notifies stay empty because Assimp has no equivalent concept.
[[nodiscard]] inline bool BakeAnimSequenceAsset(const FImportedAnimation& Animation,
	const std::vector<std::uint32_t>& NodeToBone, const FSkeletonAsset& Skeleton,
	const FAssetGuid& SkeletonGuid, float UniformScale, FAnimSequenceAsset& OutSequence,
	FSkeletalBuildDiagnostics& Diagnostics)
{
	if (!Skeleton.IsValid() || !SkeletonGuid.IsValid())
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "animation bake: the skeleton or its guid is invalid";
		return false;
	}
	if (!(UniformScale > 0.0f) || !std::isfinite(UniformScale))
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "animation bake: UniformScale must be positive and finite";
		return false;
	}
	if (!(Animation.DurationSeconds > 0.0f) || !std::isfinite(Animation.DurationSeconds))
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "animation bake: '" + Animation.Name
			+ "' has a non-positive / non-finite duration";
		return false;
	}

	FAnimSequenceAsset Built;
	Built.SkeletonGuid       = SkeletonGuid;
	Built.bLooping           = Animation.bLooping;
	Built.bExtractRootMotion = true;
	Built.LengthSeconds      = Animation.DurationSeconds;

	for (const FImportedAnimChannel& Channel : Animation.Channels)
	{
		if (static_cast<std::size_t>(Channel.NodeIndex) >= NodeToBone.size())
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "animation bake: a channel references a node outside NodeToBone";
			return false;
		}
		const std::uint32_t BoneIndex = NodeToBone[Channel.NodeIndex];
		if (BoneIndex == KInvalidSkeletalBoneIndex)
		{
			continue; // not a bone -> no track, per the sampling contract
		}
		if (static_cast<std::size_t>(BoneIndex) >= Skeleton.Bones.size())
		{
			Diagnostics.bSucceeded = false;
			Diagnostics.ErrorMessage = "animation bake: a channel maps to a bone outside the skeleton";
			return false;
		}

		// Validate each component's time base: sorted, non-negative, finite, and one value per time.
		const auto ValidateTrack = [&Diagnostics, &Animation](const std::vector<float>& Times,
									  std::size_t ValueCount, std::string_view Component) -> bool
		{
			if (Times.size() != ValueCount)
			{
				Diagnostics.bSucceeded = false;
				Diagnostics.ErrorMessage = "animation bake: '" + Animation.Name + "' channel '"
					+ std::string(Component) + "' has a time/value count mismatch";
				return false;
			}
			float Previous = -1.0f;
			for (const float Time : Times)
			{
				if (!std::isfinite(Time) || Time < 0.0f || Time < Previous)
				{
					Diagnostics.bSucceeded = false;
					Diagnostics.ErrorMessage = "animation bake: '" + Animation.Name + "' channel '"
						+ std::string(Component) + "' has a non-monotonic / negative / non-finite time";
					return false;
				}
				Previous = Time;
			}
			return true;
		};
		if (!ValidateTrack(Channel.PositionTimes, Channel.Positions.size(), "position")
			|| !ValidateTrack(Channel.RotationTimes, Channel.Rotations.size(), "rotation")
			|| !ValidateTrack(Channel.ScaleTimes, Channel.Scales.size(), "scale"))
		{
			return false;
		}

		// Merge the three components' time bases into one sorted, de-duplicated union.
		std::vector<float> Times;
		Times.reserve(Channel.PositionTimes.size() + Channel.RotationTimes.size()
			+ Channel.ScaleTimes.size());
		Times.insert(Times.end(), Channel.PositionTimes.begin(), Channel.PositionTimes.end());
		Times.insert(Times.end(), Channel.RotationTimes.begin(), Channel.RotationTimes.end());
		Times.insert(Times.end(), Channel.ScaleTimes.begin(), Channel.ScaleTimes.end());
		if (Times.empty())
		{
			continue; // an entirely empty channel contributes no track
		}
		std::sort(Times.begin(), Times.end());
		Times.erase(std::unique(Times.begin(), Times.end()), Times.end());

		FAnimTrackAsset Track;
		Track.BoneIndex = BoneIndex;
		Track.Keys.reserve(Times.size());
		for (const float Time : Times)
		{
			FAnimKeyAsset Key;
			Key.Time = Time;
			Key.Position = SkeletalAssetBuildDetail::SampleVec3Track(Channel.PositionTimes,
							   Channel.Positions, Time, FVec3{ 0.0f, 0.0f, 0.0f })
				* UniformScale;
			Key.Rotation = SkeletalAssetBuildDetail::SampleQuatTrack(Channel.RotationTimes,
				Channel.Rotations, Time);
			Key.Rotation = Key.Rotation.Normalized();
			Key.Scale = SkeletalAssetBuildDetail::SampleVec3Track(Channel.ScaleTimes, Channel.Scales,
				Time, FVec3{ 1.0f, 1.0f, 1.0f });
			Track.Keys.push_back(Key);

			if (Time > Built.LengthSeconds)
			{
				Built.LengthSeconds = Time; // a declared duration shorter than a key is extended, never clipped
			}
		}
		Built.Tracks.push_back(std::move(Track));
	}

	if (Built.Tracks.empty())
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "animation bake: '" + Animation.Name
			+ "' has no channel that maps to a bone";
		return false;
	}

	// One root bone (the skeleton is valid, so there is exactly one); UE's root-motion track is that bone.
	Built.RootBoneIndex = KInvalidSkeletalBoneIndex;
	for (std::size_t Bone = 0; Bone < Skeleton.Bones.size(); ++Bone)
	{
		if (Skeleton.Bones[Bone].ParentIndex == KInvalidSkeletalBoneIndex)
		{
			Built.RootBoneIndex = static_cast<std::uint32_t>(Bone);
			break;
		}
	}
	if (Built.RootBoneIndex == KInvalidSkeletalBoneIndex)
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage = "animation bake: the skeleton has no root bone";
		return false;
	}

	std::sort(Built.Tracks.begin(), Built.Tracks.end(),
		[](const FAnimTrackAsset& Left, const FAnimTrackAsset& Right)
		{
			return Left.BoneIndex < Right.BoneIndex;
		});

	if (!Built.IsValid(Skeleton))
	{
		Diagnostics.bSucceeded = false;
		Diagnostics.ErrorMessage =
			"animation bake: the built sequence failed FAnimSequenceAsset::IsValid(skeleton)";
		return false;
	}

	OutSequence = std::move(Built);
	return true;
}

// =============================================================================================
//  DCC global TRS -> local TRS (FBX quirk)
// =============================================================================================

/// @brief Decomposes an affine `T * R * S` matrix into position / rotation / scale.
///
/// The rotation is recovered with the standard Shepperd branch (UE `FQuat(const FMatrix&)`); a negative
/// determinant is folded into the X scale so the rotation part stays proper (mirroring is preserved).
[[nodiscard]] inline bool DecomposeSkeletalMatrix(const FMat4& Matrix, FVec3& OutPosition,
	FQuat& OutRotation, FVec3& OutScale) noexcept
{
	OutPosition = FVec3{ Matrix.At(3, 0), Matrix.At(3, 1), Matrix.At(3, 2) };
	const FVec3 Column0{ Matrix.At(0, 0), Matrix.At(0, 1), Matrix.At(0, 2) };
	const FVec3 Column1{ Matrix.At(1, 0), Matrix.At(1, 1), Matrix.At(1, 2) };
	const FVec3 Column2{ Matrix.At(2, 0), Matrix.At(2, 1), Matrix.At(2, 2) };

	const float Length0 = Column0.Length();
	const float Length1 = Column1.Length();
	const float Length2 = Column2.Length();
	if (!(Length0 > 1.0e-8f) || !(Length1 > 1.0e-8f) || !(Length2 > 1.0e-8f))
	{
		OutRotation = FQuat{};
		OutScale    = FVec3{ 0.0f, 0.0f, 0.0f };
		return false;
	}

	const float Determinant = Column0.Cross(Column1).Dot(Column2);
	const float XSign = (Determinant < 0.0f) ? -1.0f : 1.0f;
	OutScale = FVec3{ Length0 * XSign, Length1, Length2 };

	const FVec3 Axis0 = (Column0 * XSign) / Length0;
	const FVec3 Axis1 = Column1 / Length1;
	const FVec3 Axis2 = Column2 / Length2;

	// Column-major rotation: `R.At(col, row)`.
	const float M00 = Axis0.X;
	const float M10 = Axis0.Y;
	const float M20 = Axis0.Z;
	const float M01 = Axis1.X;
	const float M11 = Axis1.Y;
	const float M21 = Axis1.Z;
	const float M02 = Axis2.X;
	const float M12 = Axis2.Y;
	const float M22 = Axis2.Z;

	const float Trace = M00 + M11 + M22;
	if (Trace > 0.0f)
	{
		const float S = std::sqrt(Trace + 1.0f) * 2.0f;
		OutRotation = FQuat{ (M21 - M12) / S, (M02 - M20) / S, (M10 - M01) / S, 0.25f * S };
	}
	else if (M00 > M11 && M00 > M22)
	{
		const float S = std::sqrt(1.0f + M00 - M11 - M22) * 2.0f;
		OutRotation = FQuat{ 0.25f * S, (M01 + M10) / S, (M02 + M20) / S, (M21 - M12) / S };
	}
	else if (M11 > M22)
	{
		const float S = std::sqrt(1.0f + M11 - M00 - M22) * 2.0f;
		OutRotation = FQuat{ (M01 + M10) / S, 0.25f * S, (M12 + M21) / S, (M02 - M20) / S };
	}
	else
	{
		const float S = std::sqrt(1.0f + M22 - M00 - M11) * 2.0f;
		OutRotation = FQuat{ (M02 + M20) / S, (M12 + M21) / S, 0.25f * S, (M10 - M01) / S };
	}
	OutRotation = OutRotation.Normalized();
	return std::isfinite(OutPosition.X) && std::isfinite(OutPosition.Y) && std::isfinite(OutPosition.Z)
		&& std::isfinite(OutScale.X) && std::isfinite(OutScale.Y) && std::isfinite(OutScale.Z);
}

/// @brief Converts a GLOBAL child transform into the parent-relative LOCAL transform.
///
/// `Local = Inverse(ParentWorld) * ChildWorld` -- the exact step an FBX exporter that hands back global
/// node transforms requires (`Inv(parentWorld) * world`). glTF is already local, so the adapter simply
/// does not call this for it.
[[nodiscard]] inline bool ConvertGlobalTransformToLocal(const FMat4& ParentWorld,
	const FMat4& ChildWorld, FVec3& OutPosition, FQuat& OutRotation, FVec3& OutScale) noexcept
{
	FMat4 ParentInverse;
	if (!SkeletalInvertMatrix4x4(ParentWorld, ParentInverse))
	{
		return false;
	}
	return DecomposeSkeletalMatrix(ParentInverse * ChildWorld, OutPosition, OutRotation, OutScale);
}

} // namespace Maho