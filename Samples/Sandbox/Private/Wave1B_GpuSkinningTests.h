/// @file
/// @brief ACCEPTANCE SUITE for Task W1B.2 -- the GPU compute skinning pipeline, the previous-frame skin
///        cache and `FSkinnedMeshVertexFactory` (audit item M46).
///
/// Contract of this header (identical to `Wave1A_TerrainCollisionTests.h`, i.e. the reason it is
/// INCLUDED and not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave1BGpuSkinningTests()` once, near the end of `main()`.
///   2. The CPU blocks are pure header-only assertions: they run with NO plugin, NO device and NO
///      window, because the cross-DLL skinning ABI and the CPU reference are exactly that.
///   3. The GPU block installs the real `.dll`s (`Platform`, `RHI`, `Render`), creates a REAL headless
///      Vulkan device, compiles the GLSL 450 compute shader through `Render.dll`'s shaderc bridge,
///      dispatches it over a 1280-vertex / 24-bone mesh and compares the readback with
///      `Animation::SkinMeshCpu` vertex by vertex. Nothing is stubbed and nothing is linked: every
///      plugin is resolved anonymously through `Maho::GetService<T>()`.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the ABI: `sizeof` / `alignof` / `offsetof` of the three POD records, the bone-index packing, and
///      the ACTIVATED vertex-factory semantics (`BoneIndices = 6`, `BoneWeights = 7`,
///      `PreviousPosition = 9`, `EVertexFactoryPassType::Velocity`);
///   B. weight normalisation boundaries (sum != 1, sum == 0/rigid, negative, NaN) and the dispatch
///      descriptor's validation + group-count arithmetic;
///   C. the CPU reference against `Animation::SkinMeshCpu` (two independent implementations of the same
///      contract must agree to 1e-6 before either is used to grade a GPU), plus byte-identical
///      determinism;
///   D. `FSkinnedMeshVertexFactory` layouts: `Default` / `PositionOnly` / `Velocity` on both geometry
///      shapes, the two reserved attributes bound, and every malformed cache layout REJECTED;
///   E. the motion-vector contract: a static draw is exactly zero pixels, a translated draw is the
///      analytic pixel delta, and "no previous frame" is zero;
///   F. the REAL device: headless Vulkan init, GLSL compile, one compute dispatch, GPU readback vs
///      `SkinMeshCpu` -- `CurrPosition` / `PrevPosition` < 1e-4 m, `CurrNormal` dot > 0.9999,
///      `CurrTangent` dot > 0.9999, the reuse-current contract exact, 0 blocking per-frame uploads,
///      byte-identical re-dispatch, and 0 Vulkan Validation Error / Warning.
#pragma once

#include <Animation/AnimationTypes.h>
#include <Animation/GpuSkinningTypes.h>
#include <Core/MahoCore.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/GpuSkinning.h>
#include <Render/IRender.h>
#include <Render/SkinnedMeshVertexFactory.h>
#include <Render/VertexFactory.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MahoSandboxWave1BGpu
{

using Maho::ESkinnedMeshVertexSourceType;
using Maho::EVertexAttributeType;
using Maho::EVertexFactoryPassType;
using Maho::FBoneTransform;
using Maho::FGpuSkinDispatchDesc;
using Maho::FGpuSkinSourceVertex;
using Maho::FGpuSkinnedVertex;
using Maho::FGpuSkinningContext;
using Maho::FGpuSkinningContextDesc;
using Maho::FMat4;
using Maho::FMeshGeometry;
using Maho::FSkeletonDesc;
using Maho::FSkinVertex;
using Maho::FSkinnedMeshVertexFactory;
using Maho::FVec2;
using Maho::FVec3;
using Maho::FVec4;
using Maho::FVertexStreamElement;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A deterministic LCG (`<random>`'s distributions are implementation-defined, this is not).
struct FW1BGpuRng
{
	std::uint32_t State = 0x2545F491u;

	[[nodiscard]] std::uint32_t NextU32() noexcept
	{
		State = (State * 1664525u) + 1013904223u;
		return State;
	}

	[[nodiscard]] float NextFloat(float Min, float Max) noexcept
	{
		const std::uint32_t Bits = NextU32() >> 8u;
		const float         Unit = static_cast<float>(Bits) / 16777216.0f;
		return Min + ((Max - Min) * Unit);
	}
};

[[nodiscard]] inline bool W1BNear(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool W1BNear(const FVec3& Left, const FVec3& Right, float Tolerance) noexcept
{
	return W1BNear(Left.X, Right.X, Tolerance) && W1BNear(Left.Y, Right.Y, Tolerance)
		&& W1BNear(Left.Z, Right.Z, Tolerance);
}

[[nodiscard]] inline bool W1BFinite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] inline float W1BMaxAbsDelta(const FVec3& Left, const FVec3& Right) noexcept
{
	return (std::max)({ std::fabs(Left.X - Right.X), std::fabs(Left.Y - Right.Y),
		std::fabs(Left.Z - Right.Z) });
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A. The cross-DLL ABI and the activated vertex-factory semantics
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BGpuSkinAbi()
{
	// ── A.1: the three POD records ────────────────────────────────────────────────────────────
	Expect(sizeof(FGpuSkinSourceVertex) == 80u,
		"W1B.2: FGpuSkinSourceVertex is 80 bytes (the std430 stride of the source SSBO)");
	Expect(alignof(FGpuSkinSourceVertex) == 16u,
		"W1B.2: FGpuSkinSourceVertex is 16-byte aligned (a vec4 member forces the same in GLSL)");
	Expect(offsetof(FGpuSkinSourceVertex, Position) == 0u
			&& offsetof(FGpuSkinSourceVertex, Normal) == 16u
			&& offsetof(FGpuSkinSourceVertex, Tangent) == 32u
			&& offsetof(FGpuSkinSourceVertex, PackedBoneIndices) == 48u
			&& offsetof(FGpuSkinSourceVertex, BoneWeights) == 64u,
		"W1B.2: every source-vertex member lands on the GLSL std430 offsets 0/16/32/48/64");

	Expect(sizeof(FGpuSkinnedVertex) == 64u,
		"W1B.2: FGpuSkinnedVertex is 64 bytes (the std430 stride AND the drawn vertex stride)");
	Expect(alignof(FGpuSkinnedVertex) == 16u, "W1B.2: FGpuSkinnedVertex is 16-byte aligned");
	Expect(offsetof(FGpuSkinnedVertex, CurrPosition) == 0u
			&& offsetof(FGpuSkinnedVertex, PrevPosition) == 16u
			&& offsetof(FGpuSkinnedVertex, CurrNormal) == 32u
			&& offsetof(FGpuSkinnedVertex, CurrTangent) == 48u,
		"W1B.2: the skinned record is {CurrPosition, PrevPosition, CurrNormal, CurrTangent} @ 0/16/32/48");

	Expect(sizeof(FGpuSkinDispatchDesc) == 32u && alignof(FGpuSkinDispatchDesc) == 16u,
		"W1B.2: FGpuSkinDispatchDesc is one 32-byte aligned 16-byte block");
	Expect(offsetof(FGpuSkinDispatchDesc, VertexCount) == 0u
			&& offsetof(FGpuSkinDispatchDesc, BoneCount) == 4u
			&& offsetof(FGpuSkinDispatchDesc, ThreadGroupSize) == 8u
			&& offsetof(FGpuSkinDispatchDesc, bHasPreviousFrame) == 12u
			&& offsetof(FGpuSkinDispatchDesc, WeightSumEpsilon) == 16u
			&& offsetof(FGpuSkinDispatchDesc, FrameNumber) == 20u,
		"W1B.2: the dispatch descriptor's scalars are packed 4 bytes apart (0..20)");

	Expect(std::is_trivially_copyable_v<FGpuSkinSourceVertex>
			&& std::is_trivially_copyable_v<FGpuSkinnedVertex>
			&& std::is_trivially_copyable_v<FGpuSkinDispatchDesc>,
		"W1B.2: all three records are trivially copyable (they cross the DLL boundary by memcpy)");
	Expect(std::is_standard_layout_v<FGpuSkinSourceVertex>
			&& std::is_standard_layout_v<FGpuSkinnedVertex>
			&& std::is_standard_layout_v<FGpuSkinDispatchDesc>,
		"W1B.2: all three records are standard layout (every offset above is well defined)");

	// ── A.2: the bone-index packing (4 x uint8, byte 0 = influence 0) ─────────────────────────
	{
		const std::uint32_t Indices[4] = { 1u, 2u, 3u, 200u };
		const std::uint32_t Packed     = Maho::PackGpuSkinBoneIndices(Indices);
		Expect(Packed == 0xC8030201u,
			"W1B.2: PackGpuSkinBoneIndices is little-endian (1,2,3,200 -> 0xC8030201)");

		std::uint32_t Unpacked[4] = { 0u, 0u, 0u, 0u };
		Maho::UnpackGpuSkinBoneIndices(Packed, Unpacked);
		Expect(Unpacked[0] == 1u && Unpacked[1] == 2u && Unpacked[2] == 3u && Unpacked[3] == 200u,
			"W1B.2: the unpack is the exact inverse of the pack");

		const std::uint32_t OutOfRange[4] = { 256u, 999u, 0u, 0u };
		const std::uint32_t Clamped       = Maho::PackGpuSkinBoneIndices(OutOfRange);
		std::uint32_t       Recovered[4]  = { 0u, 0u, 0u, 0u };
		Maho::UnpackGpuSkinBoneIndices(Clamped, Recovered);
		Expect(Recovered[0] == 255u && Recovered[1] == 255u,
			"W1B.2: an index above the 8-bit range saturates to 255 (never wraps to a wrong bone)");
	}

	// ── A.3: the ACTIVATED factory semantics ────────────────────────────────────────────────
	Expect(static_cast<std::uint8_t>(EVertexAttributeType::BoneIndices) == 6u
			&& static_cast<std::uint8_t>(EVertexAttributeType::BoneWeights) == 7u,
		"W1B.2: the reserved slots are active (BoneIndices == 6, BoneWeights == 7)");
	Expect(static_cast<std::uint8_t>(EVertexAttributeType::PreviousPosition) == 9u,
		"W1B.2: PreviousPosition was APPENDED at 9 (every pre-existing attribute keeps its value)");
	Expect(Maho::GetVertexAttributeLocation(EVertexAttributeType::BoneIndices) == 6u
			&& Maho::GetVertexAttributeLocation(EVertexAttributeType::BoneWeights) == 7u
			&& Maho::GetVertexAttributeLocation(EVertexAttributeType::PreviousPosition) == 9u,
		"W1B.2: they feed shader locations 6 / 7 / 9");
	Expect(Maho::GetVertexAttributeFormat(EVertexAttributeType::BoneIndices)
				== Maho::ERHIVertexFormat::UInt32
			&& Maho::GetVertexAttributeFormat(EVertexAttributeType::BoneWeights)
				== Maho::ERHIVertexFormat::Float4
			&& Maho::GetVertexAttributeFormat(EVertexAttributeType::PreviousPosition)
				== Maho::ERHIVertexFormat::Float3,
		"W1B.2: BoneIndices is UInt32 (4 x uint8), BoneWeights Float4, PreviousPosition Float3");
	Expect(Maho::GetVertexAttributeByteSize(EVertexAttributeType::BoneIndices) == 4u
			&& Maho::GetVertexAttributeByteSize(EVertexAttributeType::BoneWeights) == 16u
			&& Maho::GetVertexAttributeByteSize(EVertexAttributeType::PreviousPosition) == 12u,
		"W1B.2: their byte sizes are 4 / 16 / 12 (the stream strides a factory binds)");
	Expect(static_cast<std::uint8_t>(EVertexFactoryPassType::Default) == 0u
			&& static_cast<std::uint8_t>(EVertexFactoryPassType::PositionOnly) == 1u
			&& static_cast<std::uint8_t>(EVertexFactoryPassType::Velocity) == 2u,
		"W1B.2: EVertexFactoryPassType gained Velocity = 2 (Default / PositionOnly unchanged)");

	// ── A.4: the emitted GLSL is the shader the CPU group-count is derived from ──────────────
	Expect(Maho::KGpuSkinComputeGlsl.rfind("#version 450", 0) == 0u,
		"W1B.2: the embedded compute shader is GLSL 450");
	Expect(Maho::KGpuSkinComputeGlsl.find("local_size_x = 64") != std::string_view::npos
			&& Maho::KGpuSkinThreadGroupSize == 64u,
		"W1B.2: the shader's workgroup width is the CPU's KGpuSkinThreadGroupSize (64)");
	Expect(Maho::KGpuSkinComputeGlsl.find("binding = 12") != std::string_view::npos
			&& Maho::KGpuSkinComputeGlsl.find("binding = 13") != std::string_view::npos
			&& Maho::KGpuSkinComputeGlsl.find("binding = 14") != std::string_view::npos
			&& Maho::KGpuSkinComputeGlsl.find("binding = 15") != std::string_view::npos,
		"W1B.2: the four SSBOs sit on Set 0 bindings 12..15 (the 12..16 band of Wave 0's table)");
	Expect(Maho::KGpuSkinComputeGlsl.find("layout(push_constant)") != std::string_view::npos
			&& Maho::KGpuSkinPushConstantBytes == 32u,
		"W1B.2: the per-dispatch descriptor travels as a 32-byte push constant (no fifth SSBO)");
	Expect(Maho::KStorageBufferBindingBase == 12u && Maho::KMaxStorageBufferBindings == 8u
			&& Maho::KStorageImageBindingBase == 20u,
		"W1B.2: the Set 0 table really is storage 12..19 / images 20..23 (no slot is stolen)");
	Expect(Maho::KGpuSkinStorageBufferBindingCount == 4u
			&& Maho::KGpuSkinSourceVertexSlot == 0u && Maho::KGpuSkinCurrentBoneSlot == 1u
			&& Maho::KGpuSkinPreviousBoneSlot == 2u && Maho::KGpuSkinOutputVertexSlot == 3u,
		"W1B.2: the four slots are contiguous (source / current / previous / output)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// B. Weight boundaries + dispatch descriptor arithmetic
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BGpuSkinWeightsAndDispatch()
{
	// ── B.1: a rounded weight sum is rescaled to exactly 1 ────────────────────────────────────
	{
		FGpuSkinSourceVertex Vertex{};
		Vertex.BoneWeights = FVec4{ 0.5f, 0.25f, 0.20f, 0.0f };
		Expect(W1BNear(Maho::GetGpuSkinWeightSum(Vertex), 0.95f, 1.0e-6f),
			"W1B.2: the weight sum is 0.95 before normalisation");
		const float Sum = Maho::NormalizeGpuSkinWeights(Vertex);
		Expect(W1BNear(Sum, 0.95f, 1.0e-6f),
			"W1B.2: NormalizeGpuSkinWeights reports the PRE-normalisation sum");
		Expect(W1BNear(Maho::GetGpuSkinWeightSum(Vertex), 1.0f, 1.0e-6f),
			"W1B.2: after normalisation the weights sum to exactly 1");
		Expect(Vertex.BoneWeights.W == 0.0f,
			"W1B.2: a zero influence STAYS zero (normalisation never invents an influence)");
	}

	// ── B.2: the degenerate cases (all-zero, negative, NaN) ──────────────────────────────────
	{
		FGpuSkinSourceVertex Rigid{};
		Rigid.BoneWeights = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
		Expect(Maho::GetGpuSkinWeightSum(Rigid) == 0.0f,
			"W1B.2: an unweighted vertex has a zero weight sum (a rigid attachment)");
		Expect(Maho::NormalizeGpuSkinWeights(Rigid) == 0.0f && Rigid.BoneWeights.Y == 0.0f,
			"W1B.2: normalising an unweighted vertex is a no-op (no division by zero)");

		FGpuSkinSourceVertex Negative{};
		Negative.BoneWeights = FVec4{ 1.0f, -0.5f, 0.0f, 0.0f };
		Expect(Maho::GetGpuSkinWeightSum(Negative) == 1.0f,
			"W1B.2: a negative weight is NOT counted (the shader skips it too)");

		FGpuSkinSourceVertex Poisoned{};
		Poisoned.BoneWeights = FVec4{ 1.0f, std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f };
		Expect(!Maho::IsGpuSkinSourceVertexFinite(Poisoned),
			"W1B.2: a NaN weight is rejected by IsGpuSkinSourceVertexFinite");
	}

	// ── B.3: the CPU <-> GPU vertex conversion round trip ────────────────────────────────────
	{
		FSkinVertex Cpu{};
		Cpu.Position       = FVec3{ 1.0f, 2.0f, 3.0f };
		Cpu.Normal         = FVec3{ 0.0f, 1.0f, 0.0f };
		Cpu.NumInfluences  = 3u;
		Cpu.Influences[0]  = Maho::FSkinBoneInfluence{ 0u, 0.5f };
		Cpu.Influences[1]  = Maho::FSkinBoneInfluence{ 7u, 0.25f };
		Cpu.Influences[2]  = Maho::FSkinBoneInfluence{ 200u, 0.25f };

		Expect(Maho::IsGpuSkinSourceVertexRepresentable(Cpu),
			"W1B.2: a 200-bone index IS representable (the packed 8-bit limit is 255)");
		const FGpuSkinSourceVertex Gpu = Maho::MakeGpuSkinSourceVertex(Cpu);
		Expect(Gpu.Position.X == 1.0f && Gpu.Normal.Y == 1.0f,
			"W1B.2: MakeGpuSkinSourceVertex copies position / normal verbatim");
		Expect(W1BNear(Maho::GetGpuSkinWeightSum(Gpu), 1.0f, 1.0e-6f),
			"W1B.2: the conversion preserves the weight sum");

		const FSkinVertex Back = Maho::MakeCpuSkinVertex(Gpu);
		Expect(Back.NumInfluences == 3u && Back.Influences[0].BoneIndex == 0u
				&& Back.Influences[2].BoneIndex == 200u
				&& W1BNear(Back.Influences[1].Weight, 0.25f, 1.0e-7f),
			"W1B.2: the round trip keeps all three influences and their order");

		FSkinVertex TooManyBones{};
		TooManyBones.NumInfluences  = 1u;
		TooManyBones.Influences[0]  = Maho::FSkinBoneInfluence{ 300u, 1.0f };
		Expect(!Maho::IsGpuSkinSourceVertexRepresentable(TooManyBones),
			"W1B.2: a bone index above 255 is REJECTED (never silently clamped)");
	}

	// ── B.4: the dispatch descriptor and its group-count arithmetic ───────────────────────────
	{
		const FGpuSkinDispatchDesc Desc = Maho::BuildGpuSkinDispatchDesc(1280u, 24u, true, 7u, 6u);
		Expect(Desc.VertexCount == 1280u && Desc.BoneCount == 24u
				&& Desc.bHasPreviousFrame == 1u && Desc.FrameNumber == 7u
				&& Desc.PreviousFrameNumber == 6u && Desc.ThreadGroupSize == 64u,
			"W1B.2: BuildGpuSkinDispatchDesc stamps every field (and the 64-wide group)");
		Expect(Maho::IsGpuSkinDispatchDescValid(Desc),
			"W1B.2: the 1280-vertex / 24-bone descriptor is valid");

		Expect(Maho::GetGpuSkinDispatchGroupCount(1280u) == 20u
				&& Maho::GetGpuSkinDispatchGroupCount(1024u) == 16u
				&& Maho::GetGpuSkinDispatchGroupCount(1u) == 1u
				&& Maho::GetGpuSkinDispatchGroupCount(65u) == 2u
				&& Maho::GetGpuSkinDispatchGroupCount(0u) == 0u,
			"W1B.2: ceil(n/64) for 1280 / 1024 / 1 / 65 / 0 vertices");

		FGpuSkinDispatchDesc Bad = Desc;
		Bad.VertexCount = 0u;
		Expect(!Maho::IsGpuSkinDispatchDescValid(Bad),
			"W1B.2: a zero-vertex dispatch is invalid (nothing may be dispatched)");
		Bad = Desc;
		Bad.BoneCount = 0u;
		Expect(!Maho::IsGpuSkinDispatchDescValid(Bad), "W1B.2: a zero-bone dispatch is invalid");
		Bad = Desc;
		Bad.BoneCount = Maho::KGpuSkinMaxBones + 1u;
		Expect(!Maho::IsGpuSkinDispatchDescValid(Bad),
			"W1B.2: a palette above the 8-bit index limit is invalid");
		Bad = Desc;
		Bad.ThreadGroupSize = 32u;
		Expect(!Maho::IsGpuSkinDispatchDescValid(Bad),
			"W1B.2: a workgroup width that disagrees with the shader is invalid");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The shared mesh fixture: a deterministic multi-bone skinned mesh + BOTH CPU oracles
// ════════════════════════════════════════════════════════════════════════════════════════════════
struct FW1BGpuMeshFixture
{
	std::uint32_t                          VertexCount = 0;
	std::uint32_t                          BoneCount   = 0;
	/// @brief What the GPU uploads (the static bind pose + 4 influences).
	std::vector<FGpuSkinSourceVertex>      SourceVertices;
	/// @brief The current / previous frame's skinning matrices (`Animation::BuildSkinningMatrices`).
	std::vector<FMat4>                     CurrentBoneMatrices;
	std::vector<FMat4>                     PreviousBoneMatrices;
	/// @brief Oracle 1: `Animation::BuildGpuSkinnedVerticesCpu` on the GPU ABI directly.
	std::vector<FGpuSkinnedVertex>         CpuAbiGolden;
	/// @brief Oracle 2: `Animation::SkinMeshCpu` on the equivalent `FSkinVertex` mesh.
	std::vector<FVec3>                     CpuCurrPositions;
	std::vector<FVec3>                     CpuPrevPositions;
	std::vector<FVec3>                     CpuCurrNormals;
	std::vector<FSkinVertex>               CpuSkinVertices;
};

/// @brief Builds the fixture: a 24-bone chain, two poses, and a mesh that exercises every weight case.
///
/// The weight schedule is deliberate, not random:
///   - `vertex % 61 == 0` -> NO influence (a rigid attachment: the passthrough branch);
///   - `vertex % 67 == 0` -> only TWO influences (the packed layout must still work);
///   - `vertex % 5  == 1` -> weights that sum to EXACTLY 1 (the no-rescale branch);
///   - everything else    -> weights that sum to something else (the `1/sum` rescale branch).
inline void BuildW1BGpuMeshFixture(FW1BGpuMeshFixture& Out, std::uint32_t VertexCount,
	std::uint32_t BoneCount)
{
	Out = FW1BGpuMeshFixture{};
	Out.VertexCount = VertexCount;
	Out.BoneCount   = BoneCount;

	// ── the skeleton: one root plus a chain, so every bone matrix differs from its neighbour ──
	std::vector<FVec3>         RefPositions(BoneCount);
	std::vector<Maho::FQuat>   RefRotations(BoneCount, Maho::FQuat{ 0.0f, 0.0f, 0.0f, 1.0f });
	std::vector<FVec3>         RefScales(BoneCount, FVec3{ 1.0f, 1.0f, 1.0f });
	std::vector<std::uint32_t> Parents(BoneCount);
	for (std::uint32_t Bone = 0; Bone < BoneCount; ++Bone)
	{
		Parents[Bone]      = (Bone == 0u) ? Maho::KInvalidBoneIndex : (Bone - 1u);
		RefPositions[Bone] = FVec3{ 0.0f, 0.08f * static_cast<float>(Bone), 0.0f };
	}

	FSkeletonDesc Skeleton;
	Skeleton.RefPosePositions = RefPositions;
	Skeleton.RefPoseRotations = RefRotations;
	Skeleton.RefPoseScales    = RefScales;
	Skeleton.ParentIndices    = Parents;

	// Two DIFFERENT poses: a rotation per bone plus a per-bone translation, so the previous frame is
	// visibly elsewhere and a wrong previous palette cannot pass by accident.
	std::vector<FBoneTransform> CurrentPose(BoneCount);
	std::vector<FBoneTransform> PreviousPose(BoneCount);
	for (std::uint32_t Bone = 0; Bone < BoneCount; ++Bone)
	{
		const float Index = static_cast<float>(Bone) + 1.0f;

		CurrentPose[Bone].Position = FVec3{ 0.010f * Index, 0.08f * static_cast<float>(Bone),
			0.005f * Index };
		CurrentPose[Bone].Rotation = Maho::FQuat::FromAxisAngle(FVec3{ 0.0f, 1.0f, 0.0f },
			0.06f * Index);
		CurrentPose[Bone].Scale = FVec3{ 1.0f, 1.0f + (0.004f * Index), 1.0f };

		PreviousPose[Bone].Position = FVec3{ -0.012f * Index, 0.08f * static_cast<float>(Bone),
			0.007f * Index };
		PreviousPose[Bone].Rotation = Maho::FQuat::FromAxisAngle(FVec3{ 0.3f, 1.0f, 0.0f },
			-0.045f * Index);
		PreviousPose[Bone].Scale = FVec3{ 1.0f, 1.0f - (0.003f * Index), 1.0f };
	}

	// `BuildSkinningMatrices` (Wave B1 / P3) composes the FULL TRS chain into a caller-owned
	// component-space scratch and multiplies by the inverse bind -- one authoritative path shared by
	// skinning, sockets and any future render submission. The palette values below therefore differ
	// from the pre-B1 ones wherever a pose scale is non-unit (a parent's scale now reaches its
	// children, `SkeletalMesh.cpp:2855-2861`); every oracle in this suite derives from the SAME
	// matrices, so the CPU-vs-GPU comparison is unaffected.
	std::vector<FMat4> ScratchComponentSpace(BoneCount);
	Out.CurrentBoneMatrices.resize(BoneCount);
	Out.PreviousBoneMatrices.resize(BoneCount);
	Expect(Maho::BuildSkinningMatrices(Skeleton, CurrentPose, Out.CurrentBoneMatrices,
			   ScratchComponentSpace),
		"W1B.2: BuildSkinningMatrices built the CURRENT palette");
	Expect(Maho::BuildSkinningMatrices(Skeleton, PreviousPose, Out.PreviousBoneMatrices,
			   ScratchComponentSpace),
		"W1B.2: BuildSkinningMatrices built the PREVIOUS palette");

	// ── the mesh ──────────────────────────────────────────────────────────────────────────────
	FW1BGpuRng Rng;
	Out.SourceVertices.resize(VertexCount);
	Out.CpuSkinVertices.resize(VertexCount);

	for (std::uint32_t Vertex = 0; Vertex < VertexCount; ++Vertex)
	{
		FGpuSkinSourceVertex Source{};
		Source.Position = FVec3{ Rng.NextFloat(-2.5f, 2.5f), Rng.NextFloat(-0.5f, 3.0f),
			Rng.NextFloat(-2.5f, 2.5f) };

		FVec3 Normal{ Rng.NextFloat(-1.0f, 1.0f), Rng.NextFloat(-1.0f, 1.0f),
			Rng.NextFloat(-1.0f, 1.0f) };
		if (!(Normal.LengthSq() > 1.0e-6f))
		{
			Normal = FVec3{ 0.0f, 1.0f, 0.0f };
		}
		Source.Normal = Normal.Normalized();

		FVec3 Tangent = Source.Normal.Cross(FVec3{ 0.0f, 1.0f, 0.0f });
		if (!(Tangent.LengthSq() > 1.0e-6f))
		{
			Tangent = Source.Normal.Cross(FVec3{ 1.0f, 0.0f, 0.0f });
		}
		Tangent     = Tangent.Normalized();
		Source.Tangent = FVec4{ Tangent.X, Tangent.Y, Tangent.Z, (Vertex % 2u == 0u) ? 1.0f : -1.0f };

		const std::uint32_t Bone0 = Vertex % BoneCount;
		const std::uint32_t Bone1 = ((Vertex * 7u) + 3u) % BoneCount;
		const std::uint32_t Bone2 = ((Vertex * 13u) + 5u) % BoneCount;
		const std::uint32_t Bone3 = ((Vertex * 29u) + 11u) % BoneCount;
		const std::uint32_t Indices[4] = { Bone0, Bone1, Bone2, Bone3 };
		Source.PackedBoneIndices = Maho::PackGpuSkinBoneIndices(Indices);

		if ((Vertex % 61u) == 0u)
		{
			Source.BoneWeights = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f }; // rigid attachment
		}
		else if ((Vertex % 67u) == 0u)
		{
			const float Weight = Rng.NextFloat(0.2f, 0.9f);
			Source.BoneWeights = FVec4{ Weight, 1.0f - Weight, 0.0f, 0.0f }; // exactly 2 influences
		}
		else if ((Vertex % 5u) == 1u)
		{
			Source.BoneWeights = FVec4{ 0.5f, 0.25f, 0.25f, 0.0f }; // sums to EXACTLY 1
		}
		else
		{
			// A sum that is NOT 1: the shader and `SkinMeshCpu` must both rescale by 1/sum.
			const float Scale = ((Vertex % 7u) == 0u) ? 0.97f : 1.0f;
			Source.BoneWeights = FVec4{ Scale * Rng.NextFloat(0.05f, 0.6f),
				Scale * Rng.NextFloat(0.05f, 0.6f), Scale * Rng.NextFloat(0.0f, 0.4f), 0.0f };
		}

		Out.SourceVertices[Vertex]   = Source;
		Out.CpuSkinVertices[Vertex]  = Maho::MakeCpuSkinVertex(Source);
	}

	// ── oracle 1: the ABI-level CPU reference (positions + normals + tangents) ────────────────
	Out.CpuAbiGolden.resize(VertexCount);
	Expect(Maho::BuildGpuSkinnedVerticesCpu(Out.SourceVertices, Out.CurrentBoneMatrices,
			   Out.PreviousBoneMatrices, Out.CpuAbiGolden),
		"W1B.2: BuildGpuSkinnedVerticesCpu accepted the fixture");

	// ── oracle 2: the production CPU skinner ``Animation::SkinMeshCpu`` ──────────────────────
	Out.CpuCurrPositions.resize(VertexCount);
	Out.CpuPrevPositions.resize(VertexCount);
	Out.CpuCurrNormals.resize(VertexCount);
	Expect(Maho::SkinMeshCpu(Out.CpuSkinVertices, Out.CurrentBoneMatrices, Out.PreviousBoneMatrices,
			   Out.CpuCurrPositions, Out.CpuPrevPositions, Out.CpuCurrNormals),
		"W1B.2: Animation::SkinMeshCpu accepted the fixture");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// C. The two CPU oracles agree (before either grades a GPU)
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BGpuSkinCpuReference()
{
	FW1BGpuMeshFixture Fixture;
	BuildW1BGpuMeshFixture(Fixture, 320u, 12u);

	Expect(Fixture.SourceVertices.size() == 320u && Fixture.CurrentBoneMatrices.size() == 12u,
		"W1B.2: the 320-vertex / 12-bone fixture was built");

	// C.1 -- the ABI reference and `SkinMeshCpu` are the SAME contract in two implementations.
	float WorstPosition = 0.0f;
	float WorstNormal   = 0.0f;
	for (std::size_t Vertex = 0; Vertex < Fixture.SourceVertices.size(); ++Vertex)
	{
		WorstPosition = (std::max)(WorstPosition,
			W1BMaxAbsDelta(Fixture.CpuAbiGolden[Vertex].CurrPosition,
				Fixture.CpuCurrPositions[Vertex]));
		WorstPosition = (std::max)(WorstPosition,
			W1BMaxAbsDelta(Fixture.CpuAbiGolden[Vertex].PrevPosition,
				Fixture.CpuPrevPositions[Vertex]));
		WorstNormal = (std::max)(WorstNormal,
			(std::fabs(Fixture.CpuAbiGolden[Vertex].CurrNormal.X - Fixture.CpuCurrNormals[Vertex].X)
				+ std::fabs(Fixture.CpuAbiGolden[Vertex].CurrNormal.Y - Fixture.CpuCurrNormals[Vertex].Y)
				+ std::fabs(Fixture.CpuAbiGolden[Vertex].CurrNormal.Z - Fixture.CpuCurrNormals[Vertex].Z)));
	}
	Expect(WorstPosition < 1.0e-5f,
		"W1B.2: BuildGpuSkinnedVerticesCpu and SkinMeshCpu agree on positions within 1e-5 m");
	Expect(WorstNormal < 1.0e-5f,
		"W1B.2: they agree on the normal component-wise within 1e-5 (the ABI does not distort the math)");

	// C.2 -- every written vertex is finite and every normal is unit length.
	bool bAllFinite = true;
	bool bAllUnit   = true;
	float WorstUnitError = 0.0f;
	for (const FGpuSkinnedVertex& Vertex : Fixture.CpuAbiGolden)
	{
		bAllFinite = bAllFinite && W1BFinite(Vertex.CurrPosition) && W1BFinite(Vertex.PrevPosition)
			&& W1BFinite(Vertex.CurrNormal);
		const float NormalLength = Vertex.CurrNormal.Length();
		WorstUnitError = (std::max)(WorstUnitError, std::fabs(NormalLength - 1.0f));
		bAllUnit       = bAllUnit && (NormalLength > 0.999f) && (NormalLength < 1.001f);
	}
	Expect(bAllFinite, "W1B.2: every CPU-skinned position / normal is finite");
	Expect(bAllUnit && WorstUnitError < 1.0e-3f,
		"W1B.2: every CPU-skinned normal is unit length (the end-of-kernel normalise)");

	// C.3 -- the "no previous palette" contract: the previous position EQUALS the current one.
	{
		std::vector<FGpuSkinnedVertex> Reused(Fixture.SourceVertices.size());
		Expect(Maho::BuildGpuSkinnedVerticesCpu(Fixture.SourceVertices, Fixture.CurrentBoneMatrices, {},
				   Reused),
			"W1B.2: the reuse-current path skinned without a previous palette");
		bool bAllZeroMotion = true;
		for (std::size_t Vertex = 0; Vertex < Reused.size(); ++Vertex)
		{
			bAllZeroMotion = bAllZeroMotion
				&& (Reused[Vertex].PrevPosition.X == Reused[Vertex].CurrPosition.X)
				&& (Reused[Vertex].PrevPosition.Y == Reused[Vertex].CurrPosition.Y)
				&& (Reused[Vertex].PrevPosition.Z == Reused[Vertex].CurrPosition.Z);
		}
		Expect(bAllZeroMotion,
			"W1B.2: with no previous palette PrevPosition == CurrPosition EXACTLY (a zero motion vector)");
	}

	// C.4 -- byte-identical determinism: the same input twice is the same bytes.
	{
		std::vector<FGpuSkinnedVertex> Again(Fixture.SourceVertices.size());
		Expect(Maho::BuildGpuSkinnedVerticesCpu(Fixture.SourceVertices, Fixture.CurrentBoneMatrices,
				   Fixture.PreviousBoneMatrices, Again),
			"W1B.2: the second determinism run skinned");
		Expect(std::memcmp(Again.data(), Fixture.CpuAbiGolden.data(),
				   Again.size() * sizeof(FGpuSkinnedVertex)) == 0,
			"W1B.2: two CPU skinning runs over the same input are BYTE-IDENTICAL (memcmp == 0)");
	}

	// C.5 -- a bone index past the palette is reported, never read out of bounds.
	{
		FW1BGpuMeshFixture Truncated = Fixture;
		std::vector<FMat4>  ShortPalette(4);
		std::copy_n(Truncated.CurrentBoneMatrices.begin(), 4, ShortPalette.begin());
		Expect(!Maho::BuildGpuSkinnedVerticesCpu(Truncated.SourceVertices, ShortPalette, {}, 
				   Truncated.CpuAbiGolden),
			"W1B.2: a bone index beyond the palette answers false (no out-of-bounds read)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// D. `FSkinnedMeshVertexFactory` layouts (pure CPU: fabricated 8-byte handles, no device)
// ════════════════════════════════════════════════════════════════════════════════════════════════
[[nodiscard]] inline Maho::FRHIBufferHandle W1BMakeFakeBuffer(std::uint32_t Index) noexcept
{
	Maho::FRHIBufferHandle Handle;
	Handle.Index      = Index;
	Handle.Generation = 1u;
	return Handle;
}

/// @brief A conformant `SkinnedCache` geometry (one interleaved stream + the four ABI elements).
[[nodiscard]] inline FMeshGeometry W1BMakeCacheGeometry(std::uint32_t VertexCount)
{
	FMeshGeometry Geometry{};
	Geometry.Streams[0].Buffer       = W1BMakeFakeBuffer(1u);
	Geometry.Streams[0].Offset       = 0u;
	Geometry.Streams[0].Stride       = Maho::KGpuSkinnedVertexStride;
	Geometry.Streams[0].bPerInstance = false;
	Geometry.StreamCount             = 1u;

	std::array<FVertexStreamElement, 4> Elements{};
	const std::uint32_t Count = FSkinnedMeshVertexFactory::MakeSkinnedCacheElements(0u, Elements);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		Geometry.Elements[Index] = Elements[Index];
	}
	Geometry.ElementCount = Count;
	Geometry.IndexBuffer  = W1BMakeFakeBuffer(2u);
	Geometry.IndexCount   = VertexCount;
	Geometry.VertexCount  = VertexCount;
	Geometry.bIndex32     = true;
	return Geometry;
}

inline void TestW1BGpuSkinVertexFactoryLayout()
{
	const FSkinnedMeshVertexFactory CacheFactory(ESkinnedMeshVertexSourceType::SkinnedCache);
	const FMeshGeometry             Cache = W1BMakeCacheGeometry(1280u);

	Expect(CacheFactory.GetTypeId() != nullptr
			&& CacheFactory.GetName() == std::string_view("SkinnedMeshVertexFactory"),
		"W1B.2: the factory answers a stable type token and name");

	// ── D.1: `Default` reads the deformed geometry (Position/Normal/Tangent + the optional UV0) ──
	{
		Maho::FVertexInputLayout Layout;
		Expect(CacheFactory.BuildInputLayout(Cache, EVertexFactoryPassType::Default, Layout),
			"W1B.2: SkinnedCache + Default produced a layout");
		Expect(Layout.Bindings.size() == 1u
				&& Layout.Bindings[0].Stride == Maho::KGpuSkinnedVertexStride,
			"W1B.2: Default binds ONE interleaved 64-byte stream");
		Expect(Layout.Attributes.size() == 3u,
			"W1B.2: Default binds 3 attributes (UV0 is absent from this geometry and is OPTIONAL)");
		Expect(Layout.Attributes[0].Location == 0u
				&& Layout.Attributes[0].Format == Maho::ERHIVertexFormat::Float3
				&& Layout.Attributes[0].Offset == 0u,
			"W1B.2: Position @ location 0 / Float3 / offset 0");
		Expect(Layout.Attributes[1].Location == 1u && Layout.Attributes[1].Offset == 32u,
			"W1B.2: Normal @ location 1 / offset 32 (it is the THIRD vec4 of the record)");
		Expect(Layout.Attributes[2].Location == 3u
				&& Layout.Attributes[2].Format == Maho::ERHIVertexFormat::Float4
				&& Layout.Attributes[2].Offset == 48u,
			"W1B.2: Tangent @ location 3 / Float4 / offset 48");
	}

	// ── D.2: `PositionOnly` is the 12 B depth subset ─────────────────────────────────────────
	{
		Maho::FVertexInputLayout Layout;
		Expect(CacheFactory.BuildInputLayout(Cache, EVertexFactoryPassType::PositionOnly, Layout),
			"W1B.2: SkinnedCache + PositionOnly produced a layout");
		Expect(Layout.Attributes.size() == 1u && Layout.Attributes[0].Location == 0u
				&& Layout.Bindings.size() == 1u,
			"W1B.2: PositionOnly binds EXACTLY one attribute / one stream (the depth prepass shape)");
	}

	// ── D.3: `Velocity` reads BOTH frames of the same vertex ─────────────────────────────────
	{
		Maho::FVertexInputLayout Layout;
		Expect(CacheFactory.BuildInputLayout(Cache, EVertexFactoryPassType::Velocity, Layout),
			"W1B.2: SkinnedCache + Velocity produced a layout");
		Expect(Layout.Attributes.size() == 2u
				&& Layout.Attributes[0].Location == 0u && Layout.Attributes[0].Offset == 0u
				&& Layout.Attributes[1].Location == 9u
				&& Layout.Attributes[1].Format == Maho::ERHIVertexFormat::Float3
				&& Layout.Attributes[1].Offset == 16u,
			"W1B.2: Velocity binds Position @ loc 0 / off 0 and PreviousPosition @ loc 9 / off 16");
	}

	// ── D.4: every malformed cache layout is REJECTED ────────────────────────────────────────
	{
		FMeshGeometry WrongStride = Cache;
		WrongStride.Streams[0].Stride = 80u; // a source-vertex stride, not a skinned one
		Expect(!CacheFactory.SupportsGeometry(WrongStride, EVertexFactoryPassType::Default)
				&& !CacheFactory.SupportsGeometry(WrongStride, EVertexFactoryPassType::Velocity),
			"W1B.2: a 80-byte stride is NOT a skinned cache (the previous position would be garbage)");

		FMeshGeometry WrongOffset = Cache;
		WrongOffset.Elements[1].Offset = 12u; // PreviousPosition not where the ABI puts it
		Expect(!CacheFactory.SupportsGeometry(WrongOffset, EVertexFactoryPassType::Velocity),
			"W1B.2: a moved PreviousPosition element is rejected");

		// The element order is [Position, PreviousPosition, Normal, Tangent], so dropping the PREVIOUS
		// element means compacting the list, not truncating its tail (`Tangent` lives last).
		FMeshGeometry MissingPrevious = Cache;
		MissingPrevious.Elements[1]   = Cache.Elements[2]; // Normal
		MissingPrevious.Elements[2]   = Cache.Elements[3]; // Tangent
		MissingPrevious.ElementCount  = 3u;
		Expect(CacheFactory.SupportsGeometry(MissingPrevious, EVertexFactoryPassType::Default),
			"W1B.2: a cache without the previous element STILL serves the Default pass");
		Expect(!CacheFactory.SupportsGeometry(MissingPrevious, EVertexFactoryPassType::Velocity),
			"W1B.2: ... but a Velocity pass without PreviousPosition is rejected");

		FMeshGeometry NoIndex = Cache;
		NoIndex.IndexBuffer   = {};
		Expect(!CacheFactory.SupportsGeometry(NoIndex, EVertexFactoryPassType::Default),
			"W1B.2: a geometry without an index buffer is rejected (no drawable mesh)");
	}

	// ── D.5: the `SourceStreams` shape REALLY binds the two reserved attributes ──────────────
	{
		const FSkinnedMeshVertexFactory SourceFactory(ESkinnedMeshVertexSourceType::SourceStreams);

		FMeshGeometry Geometry{};
		const std::array<std::uint32_t, 5> Strides{ 12u, 12u, 16u, 4u, 16u };
		const std::array<EVertexAttributeType, 5> Types{ EVertexAttributeType::Position,
			EVertexAttributeType::Normal, EVertexAttributeType::Tangent,
			EVertexAttributeType::BoneIndices, EVertexAttributeType::BoneWeights };
		for (std::uint32_t Index = 0; Index < 5u; ++Index)
		{
			Geometry.Streams[Index].Buffer = W1BMakeFakeBuffer(10u + Index);
			Geometry.Streams[Index].Stride = Strides[Index];
			Geometry.Elements[Index].AttributeType = Types[Index];
			Geometry.Elements[Index].StreamIndex   = Index;
			Geometry.Elements[Index].Format        = Maho::GetVertexAttributeFormat(Types[Index]);
			Geometry.Elements[Index].Offset        = 0u;
		}
		Geometry.StreamCount  = 5u;
		Geometry.ElementCount = 5u;
		Geometry.IndexBuffer  = W1BMakeFakeBuffer(2u);
		Geometry.IndexCount   = 96u;
		Geometry.VertexCount  = 64u;

		Maho::FVertexInputLayout Layout;
		Expect(SourceFactory.BuildInputLayout(Geometry, EVertexFactoryPassType::Default, Layout),
			"W1B.2: SourceStreams + Default produced a layout");
		bool bHasBoneIndices = false;
		bool bHasBoneWeights = false;
		for (const Maho::FRHIVertexAttribute& Attribute : Layout.Attributes)
		{
			bHasBoneIndices = bHasBoneIndices || (Attribute.Location == 6u);
			bHasBoneWeights = bHasBoneWeights || (Attribute.Location == 7u);
		}
		Expect(Layout.Attributes.size() == 5u && Layout.Bindings.size() == 5u,
			"W1B.2: the bind-pose Default pass binds 5 attributes over 5 streams");
		Expect(bHasBoneIndices && bHasBoneWeights,
			"W1B.2: the two reserved attributes are REALLY bound (locations 6 and 7)");

		FMeshGeometry NoSkinning = Geometry;
		NoSkinning.ElementCount  = 3u; // drop the two skinning attributes
		Expect(!SourceFactory.SupportsGeometry(NoSkinning, EVertexFactoryPassType::Default),
			"W1B.2: a bind-pose geometry without bone indices/weights cannot serve Default");
		Expect(SourceFactory.SupportsGeometry(NoSkinning, EVertexFactoryPassType::PositionOnly),
			"W1B.2: ... but the depth pass still can (it reads only the position)");
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// E. The motion-vector contract (the CPU half of "expose both frames to TAA")
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestW1BGpuSkinMotionVector()
{
	Maho::FSkinnedMotionVectorContract Contract{};
	Contract.Viewport = Maho::FRHIExtent2D{ 1920u, 1080u };
	Contract.CurrentLocalToWorld  = FMat4::Identity();
	Contract.PreviousLocalToWorld = FMat4::Identity();
	Contract.CurrentViewProj      = FMat4::Identity();
	Contract.PreviousViewProj     = FMat4::Identity();

	const FVec3 Local{ 0.1f, 0.2f, 0.5f };

	// E.1 -- no previous frame reports "no velocity" instead of garbage.
	FVec2 UnusedVelocity{ 1.0f, 1.0f };
	Expect(!FSkinnedMeshVertexFactory::BuildSkinnedScreenMotionVector(Contract, Local, Local,
			   UnusedVelocity),
		"W1B.2: without bHasPreviousFrame the motion-vector query answers false");
	Expect(UnusedVelocity.X == 1.0f && UnusedVelocity.Y == 1.0f,
		"W1B.2: a rejected motion-vector query writes NOTHING (the output keeps its sentinel)");

	Contract.bHasPreviousFrame = true;

	// E.2 -- a static draw is EXACTLY zero pixels.
	{
		FVec2 Velocity{ 123.0f, 456.0f };
		Expect(FSkinnedMeshVertexFactory::BuildSkinnedScreenMotionVector(Contract, Local, Local, Velocity),
			"W1B.2: a static draw answered a motion vector");
		Expect(Velocity.X == 0.0f && Velocity.Y == 0.0f,
			"W1B.2: a static draw is EXACTLY zero pixels (no drift, no epsilon)");
	}

	// E.3 -- a 0.1 m translation along X at an identity projection is the analytic pixel delta.
	{
		Contract.PreviousLocalToWorld = FMat4::Translation(FVec3{ -0.1f, 0.0f, 0.0f });
		FVec2 Velocity{};
		Expect(FSkinnedMeshVertexFactory::BuildSkinnedScreenMotionVector(Contract, Local, Local, Velocity),
			"W1B.2: a translated draw answered a motion vector");
		// With the identity projection clip.w == 1, so the NDC delta is exactly the 0.1 m translation and
		// the pixel delta is 0.1 * 0.5 * 1920 = 96.
		Expect(W1BNear(Velocity.X, 96.0f, 1.0e-3f),
			"W1B.2: a 0.1 m translation reports the analytic 96-pixel X velocity");
		Expect(Velocity.Y == 0.0f, "W1B.2: ... and exactly zero Y velocity");
		Contract.PreviousLocalToWorld = FMat4::Identity();
	}

	// E.4 -- a camera jitter of (+2, -3) pixels is removed from the scene velocity.
	{
		Contract.CurrentJitterPixels = FVec2{ 2.0f, -3.0f };
		FVec2 Velocity{};
		Expect(FSkinnedMeshVertexFactory::BuildSkinnedScreenMotionVector(Contract, Local, Local, Velocity),
			"W1B.2: the jittered draw answered a motion vector");
		Expect(W1BNear(Velocity.X, -2.0f, 1.0e-4f) && W1BNear(Velocity.Y, 3.0f, 1.0e-4f),
			"W1B.2: the jitter delta is subtracted (the scene velocity stays zero)");
		Contract.CurrentJitterPixels = FVec2{};
	}

	// E.5 -- a degenerate projection is rejected instead of producing an infinity.
	{
		FMat4 Singular = FMat4::Identity();
		for (int Index = 0; Index < 4; ++Index)
		{
			Singular.At(3, Index) = 0.0f; // w == 0 for every point on the plane
		}
		Contract.CurrentViewProj = Singular;
		FVec2 Velocity{};
		Expect(!FSkinnedMeshVertexFactory::BuildSkinnedScreenMotionVector(Contract, Local, Local, Velocity),
			"W1B.2: a singular projection is rejected (never an infinite velocity)");
		Contract.CurrentViewProj = FMat4::Identity();
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// F. The REAL device: headless Vulkan + compute dispatch + readback vs `SkinMeshCpu`
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The device fixture: every GPU handle the suite owns, so a failure path leaks nothing.
struct FW1BGpuDeviceHandles
{
	Maho::FRHIBufferHandle Readback  = {};
	Maho::FRHIBufferHandle Readback2 = {};
	Maho::FRHIBufferHandle Readback3 = {};
	Maho::FRHIBufferHandle Indices   = {};
};

/// @brief Releases every handle of the fixture (idempotent; a `{}` handle is skipped).
inline void W1BReleaseDeviceHandles(Maho::IRHI& RHI, FW1BGpuDeviceHandles& Handles)
{
	if (Handles.Readback.IsValid())
	{
		RHI.DestroyBuffer(Handles.Readback);
	}
	if (Handles.Readback2.IsValid())
	{
		RHI.DestroyBuffer(Handles.Readback2);
	}
	if (Handles.Readback3.IsValid())
	{
		RHI.DestroyBuffer(Handles.Readback3);
	}
	if (Handles.Indices.IsValid())
	{
		RHI.DestroyBuffer(Handles.Indices);
	}
	Handles = FW1BGpuDeviceHandles{};
}

/// @brief Copies the skinned cache into `Target` on its own command list and waits for the device.
[[nodiscard]] inline bool W1BReadbackSkinnedVertices(Maho::IRHI& RHI, FGpuSkinningContext& Skin,
	Maho::FRHIBufferHandle Target, std::span<FGpuSkinnedVertex> OutVertices, bool bCheckFactoryBinding,
	const FMeshGeometry& Geometry, const FSkinnedMeshVertexFactory& Factory)
{
	RHI.BeginFrameSlot(0);
	Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
	if (List == nullptr)
	{
		return false;
	}

	const std::uint64_t Bytes = static_cast<std::uint64_t>(OutVertices.size())
		* Maho::KGpuSkinnedVertexStride;

	List->Begin();
	if (!Skin.RecordDispatch(*List))
	{
		List->End();
		return false;
	}
	(void)Skin.RecordOutputBarrier(*List, Maho::ERHIBufferState::TransferSrc);
	List->BufferBarrier(Target, Maho::ERHIBufferState::Undefined,
		Maho::ERHIBufferState::TransferDst);
	List->CopyBuffer(Skin.GetSkinnedVertexBuffer(), Target, Bytes);
	if (bCheckFactoryBinding)
	{
		// Binding is state only (no draw): it proves the derived geometry is what the factory accepts.
		(void)Factory.BindStreams(*List, Geometry, EVertexFactoryPassType::Default);
	}
	List->End();

	const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
	if (!RHI.SubmitFrameAndPresent(0, std::span<const Maho::FRHICommandListHandle>(Handles, 1),
			Maho::FRHITextureHandle{}))
	{
		return false;
	}
	RHI.WaitIdle();
	return RHI.ReadbackBuffer(Target, std::as_writable_bytes(OutVertices));
}

/// @brief The headless-device end-to-end block. Skips (with a printed notice) when no device exists.
inline void TestW1BGpuSkinDevice()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// `Render` declares `RHI` / `Platform` / `Log`, and `RHI` declares `Config` (which resolves through
	// `Paths`), so the batch names the whole chain: `InstallBatch` refuses a module whose dependency is
	// absent instead of installing it half-wired.
	const std::array<std::string_view, 8> Batch{ "Render", "RHI", "Platform", "Log", "Config", "Paths",
		"ShaderProgram", "ShaderProgramCompiler" };
	const bool bInstalled = Modules.InstallBatch(Batch) && Modules.IsInstalled("RHI")
		&& Modules.IsInstalled("Render") && Modules.IsInstalled("Platform");
	Maho::IRHI*           RHI      = Maho::GetRHI();
	Maho::IRenderService* Render   = Maho::GetRenderService();
	Maho::IPlatform*      Platform = Maho::GetPlatform();

	if (!bInstalled || RHI == nullptr || Render == nullptr || Platform == nullptr)
	{
		// The plan allows this branch explicitly ("若无头 RHI 可用"): a machine with no Vulkan loader has
		// no compute device, and the GPU half is then skipped LOUDLY instead of pretending to pass.
		std::printf("[W1B.2] SKIP: no headless Vulkan device on this machine (RHI=%p Render=%p Platform=%p)\n",
			static_cast<void*>(RHI), static_cast<void*>(Render), static_cast<void*>(Platform));
		std::fflush(stdout);
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W1B.2 GPU skinning headless probe";
	WindowDesc.Width     = 320u;
	WindowDesc.Height    = 200u;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc) && Platform->IsHeadless(),
		"W1B.2: a headless Platform window was created (no OS window, no pump thread)");

	Expect(RHI->InitializeForPlatform(2u, 2u),
		"W1B.2: IRHI::InitializeForPlatform(2 slots, 2 workers) created a REAL Vulkan device");
	if (!RHI->IsInitialized())
	{
		std::printf("[W1B.2] SKIP: the Vulkan device could not be initialized on this machine\n");
		std::fflush(stdout);
		Platform->DestroyWindow();
		Modules.UninstallAll();
		return;
	}

	const Maho::FRHINativeVulkanHandles Native = RHI->GetNativeVulkanHandles();
	Expect(Native.Instance != nullptr && Native.PhysicalDevice != nullptr && Native.Device != nullptr,
		"W1B.2: the device published its native Vulkan handles (this is not a stub)");

	const std::uint64_t ValidationErrorsBefore   = RHI->GetValidationErrorCount();
	const std::uint64_t ValidationWarningsBefore = RHI->GetValidationWarningCount();

	FW1BGpuDeviceHandles Handles;
	FGpuSkinningContext  Skin;
	bool                 bContextValid = false;

	// ── F.1: the context (GLSL 450 -> SPIR-V through Render.dll, then five SSBOs + one pipeline) ──
	{
		FGpuSkinningContextDesc ContextDesc;
		ContextDesc.MaxVertexCount = 1280u;
		ContextDesc.MaxBoneCount   = 24u;
		ContextDesc.DebugName      = "Maho.Sandbox.Wave1B.GpuSkinning";

		std::string CompileError;
		const bool  bInitialized = Skin.Initialize(*RHI, *Render, ContextDesc, &CompileError);
		Expect(bInitialized,
			"W1B.2: the GLSL 450 compute shader compiled and the 5-SSBO pipeline was created");
		if (!bInitialized || !Skin.IsValid())
		{
			std::printf("[W1B.2] the GPU skinning context failed to initialize: %s\n",
				CompileError.c_str());
			std::fflush(stderr);
			Skin.Release();
			Platform->DestroyWindow();
			Modules.UninstallAll();
			return;
		}
		bContextValid = true;
		Expect(Skin.GetDispatchGroupCount() == 0u,
			"W1B.2: a fresh context dispatches nothing (the descriptor starts zeroed)");
	}

	// ── F.2: the mesh, the palettes and the CPU golden ──────────────────────────────────────
	FW1BGpuMeshFixture Fixture;
	BuildW1BGpuMeshFixture(Fixture, 1280u, 24u);
	Expect(Fixture.VertexCount == 1280u && Fixture.BoneCount == 24u,
		"W1B.2: the GPU mesh is 1280 vertices over 24 bones (the plan's 1024+ multi-bone mesh)");
	Expect(Skin.GetDispatchGroupCount() == 0u,
		"W1B.2: the group count is still 0 before the vertex upload");

	const std::uint64_t BlockingBeforeMeshUpload = RHI->GetBlockingUploadCount();
	Expect(Skin.UploadSourceVertices(Fixture.SourceVertices),
		"W1B.2: the 1280 bind-pose vertices were uploaded into the source SSBO");
	Expect(RHI->GetBlockingUploadCount() == BlockingBeforeMeshUpload + 1u,
		"W1B.2: the ONE-TIME mesh upload is staged (exactly one blocking upload, at load time)");
	Expect(Skin.GetDispatchGroupCount() == 20u,
		"W1B.2: 1280 vertices resolve to 20 workgroups of 64");
	Expect(Skin.GetDispatchDesc().VertexCount == 1280u,
		"W1B.2: the dispatch descriptor picked up the uploaded vertex count");

	// ── F.3: the per-frame palette upload is ZERO-BLOCKING (CpuToGpu persistent map) ─────────
	{
		const std::uint64_t BlockingBefore = RHI->GetBlockingUploadCount();
		Expect(Skin.UploadBones(Fixture.CurrentBoneMatrices, Fixture.PreviousBoneMatrices, 12u),
			"W1B.2: the current + previous bone palettes were uploaded (both CpuToGpu)");
		Expect(RHI->GetBlockingUploadCount() == BlockingBefore,
			"W1B.2: a per-frame bone upload performs ZERO blocking uploads (persistently mapped)");
		const FGpuSkinDispatchDesc& Desc = Skin.GetDispatchDesc();
		Expect(Desc.BoneCount == 24u && Desc.bHasPreviousFrame == 1u
				&& Desc.FrameNumber == 12u && Desc.PreviousFrameNumber == 0u,
			"W1B.2: the descriptor records 24 bones, a live previous frame and both frame numbers");
	}

	// ── F.4: the readback buffers + the index buffer a draw would use ───────────────────────
	{
		const std::uint64_t Bytes = static_cast<std::uint64_t>(Fixture.VertexCount)
			* Maho::KGpuSkinnedVertexStride;

		Maho::FRHIBufferDesc ReadbackDesc{};
		ReadbackDesc.SizeBytes = Bytes;
		ReadbackDesc.Usage     = Maho::ERHIBufferUsage::TransferDst;
		ReadbackDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
		ReadbackDesc.DebugName = "W1B2.SkinReadback";
		Handles.Readback       = RHI->CreateBuffer(ReadbackDesc);
		Handles.Readback2      = RHI->CreateBuffer(ReadbackDesc);
		Handles.Readback3      = RHI->CreateBuffer(ReadbackDesc);

		std::vector<std::uint32_t> IndexData(Fixture.VertexCount);
		for (std::uint32_t Index = 0; Index < Fixture.VertexCount; ++Index)
		{
			IndexData[Index] = Index;
		}
		Maho::FRHIBufferDesc IndexDesc{};
		IndexDesc.SizeBytes = static_cast<std::uint64_t>(IndexData.size()) * sizeof(std::uint32_t);
		IndexDesc.Usage     = Maho::ERHIBufferUsage::Index | Maho::ERHIBufferUsage::TransferDst;
		IndexDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
		IndexDesc.DebugName = "W1B2.SkinIndices";
		Handles.Indices     = RHI->CreateBuffer(IndexDesc);

		Expect(Handles.Readback.IsValid() && Handles.Readback2.IsValid()
				&& Handles.Readback3.IsValid() && Handles.Indices.IsValid(),
			"W1B.2: the three readback buffers and the index buffer were created");
		Expect(RHI->UploadBuffer(Handles.Indices,
				   std::as_bytes(std::span<const std::uint32_t>(IndexData.data(), IndexData.size()))),
			"W1B.2: the index buffer was uploaded");
	}

	// ── F.5: the geometry the factory draws, derived from the context (NOT hand-written) ────
	const FMeshGeometry          Geometry = Skin.BuildSkinnedGeometry(Fixture.VertexCount,
		Handles.Indices, true);
	const FSkinnedMeshVertexFactory Factory(ESkinnedMeshVertexSourceType::SkinnedCache);
	Expect(Geometry.IsValid() && Geometry.VertexCount == 1280u
			&& Geometry.Streams[0].Stride == Maho::KGpuSkinnedVertexStride,
		"W1B.2: BuildSkinnedGeometry produced one valid 64-byte interleaved stream");
	Expect(Factory.SupportsGeometry(Geometry, EVertexFactoryPassType::Default)
			&& Factory.SupportsGeometry(Geometry, EVertexFactoryPassType::PositionOnly)
			&& Factory.SupportsGeometry(Geometry, EVertexFactoryPassType::Velocity),
		"W1B.2: the REAL skinned geometry serves Default / PositionOnly / Velocity");

	// ── F.6: dispatch #1 -> readback -> compare with `Animation::SkinMeshCpu` ───────────────
	std::vector<FGpuSkinnedVertex> GpuVertices(Fixture.VertexCount);
	{
		Expect(W1BReadbackSkinnedVertices(*RHI, Skin, Handles.Readback,
				   std::span<FGpuSkinnedVertex>(GpuVertices.data(), GpuVertices.size()), true, Geometry,
				   Factory),
			"W1B.2: the compute dispatch ran and its output SSBO came back to the CPU");
	}

	float WorstCurrPosition = 0.0f;
	float WorstPrevPosition = 0.0f;
	float WorstNormalDot    = 1.0f;
	float WorstTangentDot   = 1.0f;
	float WorstAbiPosition  = 0.0f;
	bool  bAllFinite        = true;
	bool  bAllHandedness    = true;

	for (std::size_t Vertex = 0; Vertex < GpuVertices.size(); ++Vertex)
	{
		const FGpuSkinnedVertex& Gpu = GpuVertices[Vertex];

		WorstCurrPosition = (std::max)(WorstCurrPosition,
			W1BMaxAbsDelta(Gpu.CurrPosition, Fixture.CpuCurrPositions[Vertex]));
		WorstPrevPosition = (std::max)(WorstPrevPosition,
			W1BMaxAbsDelta(Gpu.PrevPosition, Fixture.CpuPrevPositions[Vertex]));
		WorstAbiPosition = (std::max)(WorstAbiPosition,
			(std::max)(W1BMaxAbsDelta(Gpu.CurrPosition, Fixture.CpuAbiGolden[Vertex].CurrPosition),
				W1BMaxAbsDelta(Gpu.PrevPosition, Fixture.CpuAbiGolden[Vertex].PrevPosition)));

		const float NormalDot = Gpu.CurrNormal.Dot(Fixture.CpuCurrNormals[Vertex]);
		WorstNormalDot        = (std::min)(WorstNormalDot, NormalDot);

		const FVec3 CpuTangent = Fixture.CpuAbiGolden[Vertex].CurrTangent.XYZ();
		const float TangentDot = Gpu.CurrTangent.XYZ().Dot(CpuTangent);
		WorstTangentDot        = (std::min)(WorstTangentDot, TangentDot);

		bAllFinite = bAllFinite && W1BFinite(Gpu.CurrPosition) && W1BFinite(Gpu.PrevPosition)
			&& W1BFinite(Gpu.CurrNormal) && W1BFinite(Gpu.CurrTangent.XYZ());
		bAllHandedness = bAllHandedness
			&& (Gpu.CurrTangent.W == Fixture.SourceVertices[Vertex].Tangent.W);
	}

	Expect(bAllFinite, "W1B.2: every GPU-skinned output is finite (no NaN left the dispatch)");
	Expect(WorstCurrPosition < 1.0e-4f,
		"W1B.2: GPU CurrPosition matches SkinMeshCpu within 1e-4 m (the plan's tolerance)");
	Expect(WorstPrevPosition < 1.0e-4f,
		"W1B.2: GPU PrevPosition matches SkinMeshCpu within 1e-4 m (the previous skinned cache is real)");
	Expect(WorstAbiPosition < 1.0e-4f,
		"W1B.2: the GPU output also matches the ABI CPU reference within 1e-4 m");
	Expect(WorstNormalDot > 0.9999f,
		"W1B.2: the GPU normal dot against SkinMeshCpu is > 0.9999 for every vertex");
	Expect(WorstTangentDot > 0.9999f,
		"W1B.2: the GPU tangent dot against the CPU reference is > 0.9999 for every vertex");
	Expect(bAllHandedness,
		"W1B.2: the tangent handedness (w) survived the dispatch on every vertex");

	if (WorstCurrPosition >= 1.0e-4f || WorstPrevPosition >= 1.0e-4f)
	{
		std::fprintf(stderr, "[W1B.2] worst CPU/GPU deltas: curr=%g prev=%g normaldot=%g\ntangentdot=%g\n",
			static_cast<double>(WorstCurrPosition), static_cast<double>(WorstPrevPosition),
			static_cast<double>(WorstNormalDot), static_cast<double>(WorstTangentDot));
	}
	else
	{
		// The measured maxima, printed on the PASS path too: they are the numbers the DoD is about, and a
		// silent "0 failures" would hide a comparison that had stopped comparing anything.
		std::printf("[W1B.2] GPU vs CPU over %u vertices: maxCurr=%.3e m maxPrev=%.3e m "
					"minNormalDot=%.6f minTangentDot=%.6f\n",
			Fixture.VertexCount, static_cast<double>(WorstCurrPosition),
			static_cast<double>(WorstPrevPosition), static_cast<double>(WorstNormalDot),
			static_cast<double>(WorstTangentDot));
		std::fflush(stdout);
	}

	// ── F.7: the reuse-current contract on the REAL device (no previous palette) ────────────
	std::vector<FGpuSkinnedVertex> ReusedVertices(Fixture.VertexCount);
	{
		Expect(Skin.UploadBones(Fixture.CurrentBoneMatrices, {}, 13u),
			"W1B.2: the reuse-current palette (no previous frame) was uploaded");
		Expect(Skin.GetDispatchDesc().bHasPreviousFrame == 0u
				&& Skin.GetDispatchDesc().PreviousFrameNumber == Maho::KGpuSkinNoPreviousFrameNumber,
			"W1B.2: the descriptor reports 'no previous frame' for that upload");
		Expect(W1BReadbackSkinnedVertices(*RHI, Skin, Handles.Readback2,
				   std::span<FGpuSkinnedVertex>(ReusedVertices.data(), ReusedVertices.size()), false,
				   Geometry, Factory),
			"W1B.2: the reuse-current dispatch ran");
	}
	{
		bool  bAllZeroMotion = true;
		float WorstReuseDelta = 0.0f;
		for (std::size_t Vertex = 0; Vertex < ReusedVertices.size(); ++Vertex)
		{
			bAllZeroMotion = bAllZeroMotion && (ReusedVertices[Vertex].PrevPosition.X
												   == ReusedVertices[Vertex].CurrPosition.X)
				&& (ReusedVertices[Vertex].PrevPosition.Y == ReusedVertices[Vertex].CurrPosition.Y)
				&& (ReusedVertices[Vertex].PrevPosition.Z == ReusedVertices[Vertex].CurrPosition.Z);
			WorstReuseDelta = (std::max)(WorstReuseDelta,
				W1BMaxAbsDelta(ReusedVertices[Vertex].PrevPosition, Fixture.CpuPrevPositions[Vertex]));
		}
		Expect(bAllZeroMotion,
			"W1B.2: with no previous palette the GPU writes PrevPosition == CurrPosition EXACTLY");
		// The negative control that keeps block F honest: the two-palette result (F.6) must be MEASURABLY
		// different from this reuse-current one, otherwise the previous palette never reached the shader and
		// F.6's "PrevPosition matches SkinMeshCpu" would be comparing two copies of the same frame.
		Expect(WorstReuseDelta > 1.0e-3f,
			"W1B.2: the reuse-current result differs from the two-palette one (the previous palette is "
			"really skinned, not ignored)");
	}

	// ── F.8: re-dispatching the SAME frame is byte-identical (determinism on the device) ────
	std::vector<FGpuSkinnedVertex> RepeatVertices(Fixture.VertexCount);
	{
		Expect(Skin.UploadBones(Fixture.CurrentBoneMatrices, Fixture.PreviousBoneMatrices, 12u),
			"W1B.2: the original palettes were restored for the determinism run");
		Expect(W1BReadbackSkinnedVertices(*RHI, Skin, Handles.Readback3,
				   std::span<FGpuSkinnedVertex>(RepeatVertices.data(), RepeatVertices.size()), false,
				   Geometry, Factory),
			"W1B.2: the determinism dispatch ran");
		Expect(std::memcmp(RepeatVertices.data(), GpuVertices.data(),
				   GpuVertices.size() * sizeof(FGpuSkinnedVertex)) == 0,
			"W1B.2: two dispatches over identical input are BYTE-IDENTICAL (memcmp == 0)");
	}

	// ── F.9: 0 Vulkan Validation Error / Warning across the whole GPU block ─────────────────
	Expect(RHI->GetValidationErrorCount() == ValidationErrorsBefore,
		"W1B.2: the skinning dispatch added ZERO Vulkan Validation Errors");
	Expect(RHI->GetValidationWarningCount() == ValidationWarningsBefore,
		"W1B.2: the skinning dispatch added ZERO Vulkan Validation Warnings");
	Expect(RHI->GetValidationErrorCount() == 0u && RHI->GetValidationWarningCount() == 0u,
		"W1B.2: the whole compute skinning path is Vulkan validation clean (0 errors / 0 warnings)");

	// ── F.10: teardown (the device is left exactly as it was found) ─────────────────────────
	if (bContextValid)
	{
		Skin.Release();
	}
	W1BReleaseDeviceHandles(*RHI, Handles);
	RHI->WaitIdle();
	Expect(!Skin.IsValid(), "W1B.2: the context released every GPU object");
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetPlatform() == nullptr,
		"W1B.2: UninstallAll withdrew every service (no dangling device across the next suite)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// ════════════════════════════════════════════════════════════════════════════════════════════════
inline void RunWave1BGpuSkinningTests()
{
	std::printf("[W1B.2] GPU skinning suite starting (previous checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);

	// CPU-only blocks: the cross-DLL ABI, the weight boundaries, both CPU oracles, the factory layouts
	// and the motion-vector contract. None of them needs a plugin, a device or a window.
	TestW1BGpuSkinAbi();
	TestW1BGpuSkinWeightsAndDispatch();
	TestW1BGpuSkinCpuReference();
	TestW1BGpuSkinVertexFactoryLayout();
	TestW1BGpuSkinMotionVector();

	std::printf("[W1B.2] CPU ABI / reference kernel done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	// The real device: headless Vulkan + one compute dispatch + readback vs `SkinMeshCpu`.
	TestW1BGpuSkinDevice();

	std::printf("[W1B.2] GPU skinning suite finished (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave1BGpu
