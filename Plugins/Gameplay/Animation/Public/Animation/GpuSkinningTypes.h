/// @file
/// @brief Maho Animation -- the CROSS-DLL **GPU skinning ABI**: the pure POD record layouts the compute
///        skinning pass (`Plugins/Rendering/Render/Public/Render/GpuSkinning.h`) reads and writes, the dispatch
///        descriptor, and the CPU reference that reproduces the shader's arithmetic vertex for vertex.
///
/// Why this header lives in `Animation` and not in `Render`:
///   - `Animation.dll` owns the meaning of a skin vertex (`FSkinVertex`), the skinning matrices
///     (`BuildSkinningMatrices`) and the CPU golden (`SkinMeshCpu`). The GPU path consumes exactly those
///     definitions, so the LAYOUT must be owned by the module that owns the MATH.
///   - `Render` owns the mechanism that EXECUTES it (SSBOs, the GLSL 450 compute pipeline, the vertex
///     factory). `Render` includes THIS header; this header includes nothing from `Render`, `RHI` or any
///     other plugin but `Math` (through `AnimationTypes.h`).
///
/// The red line this file keeps (it is what "Animation.dll stays zero RHI / zero Render" means):
///   - this translation-unit-visible surface is **pure POD + pure functions**: no handle, no device, no
///     shader, no `ERHI*` enumerator, no allocation, and not one symbol imported from another plugin;
///   - every struct is `alignas(16)` with an exact, `offsetof`-frozen layout that mirrors the GLSL
///     `std430` blocks in `GpuSkinComputeGlsl` (§2 of the Render header) byte for byte;
///   - the CPU reference (`BuildGpuSkinnedVerticesCpu`) is the SAME arithmetic in the SAME order as the
///     shader, so a GPU/CPU comparison is a test of the pipeline, not of two different formulas.
///
/// Naming: every type and field ends in `Type` where it names a classification, per the project red
/// line. `Kind` never appears.
#pragma once

#include <Animation/AnimationTypes.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace Maho
{

// =============================================================================================
// 1. Frozen tunables of the GPU skinning layout
// =============================================================================================

/// @brief Threads per workgroup of the compute skinning shader (`local_size_x` in the GLSL).
///
/// It is a PROCESS-WIDE constant shared by the shader and `FGpuSkinDispatchDesc::ThreadGroupSize`, so
/// the CPU's group-count arithmetic and the shader's `gl_GlobalInvocationID` can never disagree.
inline constexpr std::uint32_t KGpuSkinThreadGroupSize = 64u;

/// @brief Four influences per vertex, packed into ONE `uint32` as `4 x uint8` (little-endian bytes).
///
/// Matches `KMaxSkinBoneInfluences` and the `EVertexAttributeType::BoneIndices` contract
/// (`ERHIVertexFormat::UInt32`). FOUR 8-bit indices cap a single skinned mesh at 256 bones; a skeleton
/// that needs more is REJECTED (`IsGpuSkinSourceVertexRepresentable`) instead of silently truncated.
inline constexpr std::uint32_t KGpuSkinBoneInfluencesPerVertex = 4u;

/// @brief Largest bone index the packed 8-bit index can name (`0 .. 255`).
inline constexpr std::uint32_t KGpuSkinMaxBones = 256u;

/// @brief Bytes of one source vertex SSBO element (`FGpuSkinSourceVertex`).
inline constexpr std::uint32_t KGpuSkinSourceVertexStride = 80u;

/// @brief Bytes of one skinned output vertex (`FGpuSkinnedVertex`).
inline constexpr std::uint32_t KGpuSkinnedVertexStride = 64u;

/// @brief Bytes of the dispatch descriptor (`FGpuSkinDispatchDesc`) -- one push-constant block.
inline constexpr std::uint32_t KGpuSkinDispatchDescStride = 32u;

/// @brief Bytes of ONE bone of the current / previous matrix palette (`4 x float4`).
inline constexpr std::uint32_t KGpuSkinBoneMatrixStride = 64u;

/// @brief The `|sum(weights) - 1|` above which the shader rescales, mirroring `SkinMeshCpu`'s `1.0e-4f`.
inline constexpr float KGpuSkinWeightSumEpsilon = 1.0e-4f;

/// @brief `PreviousFrameNumber` value meaning "this dispatch has no previous frame".
inline constexpr std::uint32_t KGpuSkinNoPreviousFrameNumber = 0xFFFFFFFFu;

// =============================================================================================
// 2. The three cross-DLL records (each mirrors one GLSL std430 block)
// =============================================================================================

/// @brief ONE static (bind-pose) skin vertex, in the exact form the compute shader consumes.
///
/// Layout (std430, 80 bytes, 16-byte aligned — the GLSL `GpuSkinSourceVertex`):
/// @code
///   offset  0 : vec4  Position     (xyz; w unused)
///   offset 16 : vec4  Normal       (xyz; w unused)
///   offset 32 : vec4  Tangent      (xyz = tangent, w = handedness +/-1)
///   offset 48 : uvec4 PackedBoneIndices (x = 4 x u8; yzw unused)
///   offset 64 : vec4  BoneWeights  (x/y/z/w = weight of influence 0..3)
/// @endcode
///
/// `vec4` members (not `vec3`) are deliberate: `std430` gives a `vec3` a 16-byte size but a 4-byte
/// alignment, so a `vec3` member would silently shift every following member. Padding is explicit, the
/// stride is 80, and no compiler is allowed to reorder anything.
/// @note This is a POD: every field is a scalar or a 3/4-vector, there is no handle and no pointer, so it
///       crosses a DLL boundary by `memcpy` and is uploaded to an SSBO with `std::as_bytes` (zero repack).
struct alignas(16) FGpuSkinSourceVertex
{
	FVec3         Position{ 0.0f, 0.0f, 0.0f };
	float         PositionPad = 0.0f;
	FVec3         Normal{ 0.0f, 1.0f, 0.0f };
	float         NormalPad = 0.0f;

	/// @brief Tangent basis `x`: xyz = unit tangent, w = handedness (`+1` / `-1`), as in `FSkinVertex`.
	FVec4         Tangent{ 1.0f, 0.0f, 0.0f, 1.0f };

	/// @brief Four `uint8` bone indices packed little-endian: byte 0 = influence 0.
	std::uint32_t PackedBoneIndices = 0u;
	std::uint32_t BoneIndexPad0     = 0u;
	std::uint32_t BoneIndexPad1     = 0u;
	std::uint32_t BoneIndexPad2     = 0u;

	/// @brief Per-influence weight; the shader normalises by the positive sum (see `SkinMeshCpu`).
	FVec4         BoneWeights{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FGpuSkinSourceVertex) == KGpuSkinSourceVertexStride,
	"FGpuSkinSourceVertex must be exactly 80 bytes: it is the std430 stride of the source SSBO");
static_assert(alignof(FGpuSkinSourceVertex) == 16,
	"FGpuSkinSourceVertex must be 16-byte aligned (a vec4 member forces the same alignment in GLSL)");
static_assert(offsetof(FGpuSkinSourceVertex, Position) == 0, "source.Position @ 0");
static_assert(offsetof(FGpuSkinSourceVertex, PositionPad) == 12, "source.PositionPad @ 12");
static_assert(offsetof(FGpuSkinSourceVertex, Normal) == 16, "source.Normal @ 16");
static_assert(offsetof(FGpuSkinSourceVertex, NormalPad) == 28, "source.NormalPad @ 28");
static_assert(offsetof(FGpuSkinSourceVertex, Tangent) == 32, "source.Tangent @ 32");
static_assert(offsetof(FGpuSkinSourceVertex, PackedBoneIndices) == 48, "source.PackedBoneIndices @ 48");
static_assert(offsetof(FGpuSkinSourceVertex, BoneIndexPad2) == 60, "source pad ends @ 64");
static_assert(offsetof(FGpuSkinSourceVertex, BoneWeights) == 64, "source.BoneWeights @ 64");
static_assert(std::is_trivially_copyable_v<FGpuSkinSourceVertex>,
	"the GPU skinning ABI crosses a DLL boundary, so it must be trivially copyable");
static_assert(std::is_standard_layout_v<FGpuSkinSourceVertex>,
	"the layout is addressed with offsetof, so it must be standard layout");

/// @brief ONE skinned vertex: current + previous world-space position, normal and tangent.
///
/// Layout (std430, 64 bytes, 16-byte aligned — the GLSL `GpuSkinnedVertex`):
/// @code
///   offset  0 : vec4 CurrPosition (xyz; w unused)
///   offset 16 : vec4 PrevPosition (xyz; w unused)
///   offset 32 : vec4 CurrNormal   (xyz; w unused)
///   offset 48 : vec4 CurrTangent  (xyz = unit tangent, w = handedness)
/// @endcode
///
/// This ONE record is also the DRAWN vertex stream: `FSkinnedMeshVertexFactory` binds it as one
/// interleaved buffer of stride 64 and exposes `Position` (location 0), `PreviousPosition` (location 9),
/// `Normal` (location 1) and `Tangent` (location 3) at the offsets below — which is why the current and
/// the previous frame's positions are in the SAME buffer (a velocity / TAA pass reads both without a
/// second buffer and without a second draw).
struct alignas(16) FGpuSkinnedVertex
{
	FVec3 CurrPosition{ 0.0f, 0.0f, 0.0f };
	float CurrPositionPad = 0.0f;
	FVec3 PrevPosition{ 0.0f, 0.0f, 0.0f };
	float PrevPositionPad = 0.0f;
	FVec3 CurrNormal{ 0.0f, 1.0f, 0.0f };
	float CurrNormalPad = 0.0f;
	FVec4 CurrTangent{ 1.0f, 0.0f, 0.0f, 1.0f };
};

static_assert(sizeof(FGpuSkinnedVertex) == KGpuSkinnedVertexStride,
	"FGpuSkinnedVertex must be exactly 64 bytes: it is the std430 stride AND the drawn vertex stride");
static_assert(alignof(FGpuSkinnedVertex) == 16, "FGpuSkinnedVertex must be 16-byte aligned");
static_assert(offsetof(FGpuSkinnedVertex, CurrPosition) == 0, "skinned.CurrPosition @ 0");
static_assert(offsetof(FGpuSkinnedVertex, PrevPosition) == 16, "skinned.PrevPosition @ 16");
static_assert(offsetof(FGpuSkinnedVertex, CurrNormal) == 32, "skinned.CurrNormal @ 32");
static_assert(offsetof(FGpuSkinnedVertex, CurrTangent) == 48, "skinned.CurrTangent @ 48");
static_assert(std::is_trivially_copyable_v<FGpuSkinnedVertex>, "the skinned vertex is a POD");
static_assert(std::is_standard_layout_v<FGpuSkinnedVertex>, "the skinned vertex layout is offsetof-frozen");

/// @brief What one compute skinning dispatch has to know, delivered as the pass's 32-byte push constant.
///
/// Layout (std430-compatible, 32 bytes — the GLSL `GpuSkinDispatchDesc`): eight 4-byte scalars in this
/// exact order. The descriptor travels as DATA (not as a per-draw C++ call), so the dispatch can be
/// recorded with zero uploads and the `FrameNumber` / `PreviousFrameNumber` pair survives to a later
/// reader (the UE `BoneUpdatedFrameNumber` contract: a consumer compares the two to know whether the
/// bones were actually re-sampled, and a paused world then reports a zero motion vector instead of a
/// stale one).
struct alignas(16) FGpuSkinDispatchDesc
{
	/// @brief How many vertices of the source SSBO this dispatch skins (`0` = nothing to dispatch).
	std::uint32_t VertexCount = 0u;

	/// @brief How many bone matrices the current / previous palettes hold (`1 .. KGpuSkinMaxBones`).
	std::uint32_t BoneCount = 0u;

	/// @brief Must equal `KGpuSkinThreadGroupSize`; the shader rejects a mismatch by returning early.
	std::uint32_t ThreadGroupSize = KGpuSkinThreadGroupSize;

	/// @brief `1` when `PreviousBoneMatrices` carries a real previous frame, `0` for the reuse path.
	std::uint32_t bHasPreviousFrame = 0u;

	/// @brief `|sum(weights) - 1|` above which the shader rescales (must mirror `SkinMeshCpu`).
	float WeightSumEpsilon = KGpuSkinWeightSumEpsilon;

	/// @brief The frame the CURRENT palette was sampled at (diagnostics / the pause contract).
	std::uint32_t FrameNumber = 0u;

	/// @brief The frame the PREVIOUS palette was sampled at (`KGpuSkinNoPreviousFrameNumber` = none).
	std::uint32_t PreviousFrameNumber = KGpuSkinNoPreviousFrameNumber;

	/// @brief Reserved for a future flag (kept 0 so the layout stays frozen).
	std::uint32_t Reserved = 0u;
};

static_assert(sizeof(FGpuSkinDispatchDesc) == KGpuSkinDispatchDescStride,
	"FGpuSkinDispatchDesc must be exactly 32 bytes: it is the push-constant block the shader declares");
static_assert(alignof(FGpuSkinDispatchDesc) == 16, "FGpuSkinDispatchDesc is uploaded as one 16-byte-aligned block");
static_assert(offsetof(FGpuSkinDispatchDesc, VertexCount) == 0, "desc.VertexCount @ 0");
static_assert(offsetof(FGpuSkinDispatchDesc, BoneCount) == 4, "desc.BoneCount @ 4");
static_assert(offsetof(FGpuSkinDispatchDesc, ThreadGroupSize) == 8, "desc.ThreadGroupSize @ 8");
static_assert(offsetof(FGpuSkinDispatchDesc, bHasPreviousFrame) == 12, "desc.bHasPreviousFrame @ 12");
static_assert(offsetof(FGpuSkinDispatchDesc, WeightSumEpsilon) == 16, "desc.WeightSumEpsilon @ 16");
static_assert(offsetof(FGpuSkinDispatchDesc, FrameNumber) == 20, "desc.FrameNumber @ 20");
static_assert(offsetof(FGpuSkinDispatchDesc, PreviousFrameNumber) == 24, "desc.PreviousFrameNumber @ 24");
static_assert(offsetof(FGpuSkinDispatchDesc, Reserved) == 28, "desc.Reserved @ 28");
static_assert(std::is_trivially_copyable_v<FGpuSkinDispatchDesc>, "the dispatch descriptor is a POD");

// =============================================================================================
// 3. Bone-index packing (the SAME 4 x uint8 convention as the vertex attribute)
// =============================================================================================

/// @brief Packs four bone indices into the little-endian `4 x uint8` word the shader unpacks.
/// @param Indices Influence order `0..3`; a value `> 255` is a caller bug and is clamped here (use
///        `IsGpuSkinSourceVertexRepresentable` to REJECT such a mesh instead of clamping it silently).
[[nodiscard]] inline std::uint32_t PackGpuSkinBoneIndices(const std::uint32_t (&Indices)[4]) noexcept
{
	const auto Pack = [](std::uint32_t Value) -> std::uint32_t
	{
		return (Value > KGpuSkinMaxBones - 1u) ? (KGpuSkinMaxBones - 1u) : Value;
	};
	return Pack(Indices[0]) | (Pack(Indices[1]) << 8u) | (Pack(Indices[2]) << 16u)
		| (Pack(Indices[3]) << 24u);
}

/// @brief Unpacks the word `PackGpuSkinBoneIndices` produced (`0xFF` masks, never sign-extended).
inline void UnpackGpuSkinBoneIndices(std::uint32_t Packed, std::uint32_t (&OutIndices)[4]) noexcept
{
	OutIndices[0] = (Packed >> 0u) & 0xFFu;
	OutIndices[1] = (Packed >> 8u) & 0xFFu;
	OutIndices[2] = (Packed >> 16u) & 0xFFu;
	OutIndices[3] = (Packed >> 24u) & 0xFFu;
}

// =============================================================================================
// 4. Conversions / validation between the CPU skin vertex and the GPU record
// =============================================================================================

/// @brief Whether every influence of `Vertex` fits the packed 8-bit index of the GPU layout.
///
/// A skeleton with more than `KGpuSkinMaxBones` bones cannot be skinned by this layout. The check is
/// explicit and reports `false`; it never truncates. `BoneIndex` values are only checked when the
/// influence is actually weighted, because an unweighted influence is never read by the shader.
[[nodiscard]] inline bool IsGpuSkinSourceVertexRepresentable(const FSkinVertex& Vertex) noexcept
{
	const std::uint32_t NumInfluences =
		(Vertex.NumInfluences < KGpuSkinBoneInfluencesPerVertex) ? Vertex.NumInfluences
															   : KGpuSkinBoneInfluencesPerVertex;
	for (std::uint32_t Influence = 0; Influence < NumInfluences; ++Influence)
	{
		const FSkinBoneInfluence& Pair = Vertex.Influences[Influence];
		if (Pair.Weight > 0.0f && Pair.BoneIndex >= KGpuSkinMaxBones)
		{
			return false;
		}
	}
	return true;
}

/// @brief Converts one CPU `FSkinVertex` into the GPU record (indices packed, weights copied verbatim).
///
/// `Tangent` is not part of `FSkinVertex` (the CPU golden never skins a tangent), so the caller supplies
/// the static tangent basis explicitly; the default `(1, 0, 0, +1)` is the identity basis a test uses.
/// The weights are copied WITHOUT normalisation on purpose: the shader applies exactly the same
/// normalisation `SkinMeshCpu` applies, so normalising here would change the arithmetic under test.
[[nodiscard]] inline FGpuSkinSourceVertex MakeGpuSkinSourceVertex(const FSkinVertex& Vertex,
	const FVec4& Tangent = FVec4{ 1.0f, 0.0f, 0.0f, 1.0f }) noexcept
{
	FGpuSkinSourceVertex Out{};
	Out.Position = Vertex.Position;
	Out.Normal   = Vertex.Normal;
	Out.Tangent  = Tangent;

	std::uint32_t Indices[KGpuSkinBoneInfluencesPerVertex] = { 0u, 0u, 0u, 0u };
	float         Weights[KGpuSkinBoneInfluencesPerVertex] = { 0.0f, 0.0f, 0.0f, 0.0f };

	const std::uint32_t NumInfluences =
		(Vertex.NumInfluences < KGpuSkinBoneInfluencesPerVertex) ? Vertex.NumInfluences
															   : KGpuSkinBoneInfluencesPerVertex;
	for (std::uint32_t Influence = 0; Influence < NumInfluences; ++Influence)
	{
		Indices[Influence] = Vertex.Influences[Influence].BoneIndex;
		Weights[Influence] = Vertex.Influences[Influence].Weight;
	}

	Out.PackedBoneIndices = PackGpuSkinBoneIndices(Indices);
	Out.BoneWeights = FVec4{ Weights[0], Weights[1], Weights[2], Weights[3] };
	return Out;
}

/// @brief The inverse of `MakeGpuSkinSourceVertex` (used to hand a mesh to `SkinMeshCpu` verbatim).
[[nodiscard]] inline FSkinVertex MakeCpuSkinVertex(const FGpuSkinSourceVertex& Vertex) noexcept
{
	FSkinVertex Out{};
	Out.Position = Vertex.Position;
	Out.Normal   = Vertex.Normal;

	std::uint32_t Indices[KGpuSkinBoneInfluencesPerVertex] = { 0u, 0u, 0u, 0u };
	UnpackGpuSkinBoneIndices(Vertex.PackedBoneIndices, Indices);
	const float Weights[KGpuSkinBoneInfluencesPerVertex] = { Vertex.BoneWeights.X, Vertex.BoneWeights.Y,
		Vertex.BoneWeights.Z, Vertex.BoneWeights.W };

	std::uint32_t Written = 0u;
	for (std::uint32_t Influence = 0; Influence < KGpuSkinBoneInfluencesPerVertex; ++Influence)
	{
		if (Weights[Influence] == 0.0f)
		{
			continue; // a zero weight is "no influence", exactly what the shader skips
		}
		Out.Influences[Written].BoneIndex = Indices[Influence];
		Out.Influences[Written].Weight    = Weights[Influence];
		++Written;
	}
	Out.NumInfluences = Written;
	return Out;
}

/// @brief Sum of the influence weights that are actually used (positive and finite).
[[nodiscard]] inline float GetGpuSkinWeightSum(const FGpuSkinSourceVertex& Vertex) noexcept
{
	const float Weights[KGpuSkinBoneInfluencesPerVertex] = { Vertex.BoneWeights.X, Vertex.BoneWeights.Y,
		Vertex.BoneWeights.Z, Vertex.BoneWeights.W };
	float Sum = 0.0f;
	for (const float Weight : Weights)
	{
		if (Weight > 0.0f && std::isfinite(Weight))
		{
			Sum += Weight;
		}
	}
	return Sum;
}

/// @brief Rescales the weights so they sum to exactly 1 (authoring-time helper; no-op when degenerate).
/// @return The weight sum BEFORE the rescale (`0` means "unweighted: a rigid attachment", untouched).
[[nodiscard]] inline float NormalizeGpuSkinWeights(FGpuSkinSourceVertex& Vertex) noexcept
{
	const float Sum = GetGpuSkinWeightSum(Vertex);
	if (!(Sum > 0.0f) || !std::isfinite(Sum))
	{
		return Sum;
	}
	const float InvScale = 1.0f / Sum;
	Vertex.BoneWeights = FVec4{ Vertex.BoneWeights.X * InvScale, Vertex.BoneWeights.Y * InvScale,
		Vertex.BoneWeights.Z * InvScale, Vertex.BoneWeights.W * InvScale };
	return Sum;
}

/// @brief Every component the shader reads is finite, and no weight is negative or NaN.
[[nodiscard]] inline bool IsGpuSkinSourceVertexFinite(const FGpuSkinSourceVertex& Vertex) noexcept
{
	const auto Finite3 = [](const FVec3& Value) noexcept
	{
		return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
	};
	const auto Finite4 = [](const FVec4& Value) noexcept
	{
		return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z)
			&& std::isfinite(Value.W);
	};
	const float Weights[KGpuSkinBoneInfluencesPerVertex] = { Vertex.BoneWeights.X, Vertex.BoneWeights.Y,
		Vertex.BoneWeights.Z, Vertex.BoneWeights.W };
	for (const float Weight : Weights)
	{
		if (!std::isfinite(Weight) || Weight < 0.0f)
		{
			return false;
		}
	}
	// The padding is deliberately NOT inspected: the shader never reads it, so a caller is free to leave
	// it uninitialised (a NaN in padding would otherwise reject a perfectly skinnable vertex).
	return Finite3(Vertex.Position) && Finite3(Vertex.Normal) && Finite4(Vertex.Tangent);
}

// =============================================================================================
// 5. Dispatch descriptor construction / validation
// =============================================================================================

/// @brief Builds a dispatch descriptor; `bHasPreviousFrame` selects the previous-palette path.
[[nodiscard]] inline FGpuSkinDispatchDesc BuildGpuSkinDispatchDesc(std::uint32_t VertexCount,
	std::uint32_t BoneCount, bool bHasPreviousFrame, std::uint32_t FrameNumber,
	std::uint32_t PreviousFrameNumber = KGpuSkinNoPreviousFrameNumber) noexcept
{
	FGpuSkinDispatchDesc Desc{};
	Desc.VertexCount          = VertexCount;
	Desc.BoneCount            = BoneCount;
	Desc.ThreadGroupSize      = KGpuSkinThreadGroupSize;
	Desc.bHasPreviousFrame    = bHasPreviousFrame ? 1u : 0u;
	Desc.WeightSumEpsilon     = KGpuSkinWeightSumEpsilon;
	Desc.FrameNumber          = FrameNumber;
	Desc.PreviousFrameNumber  = bHasPreviousFrame ? PreviousFrameNumber : KGpuSkinNoPreviousFrameNumber;
	Desc.Reserved             = 0u;
	return Desc;
}

/// @brief Whether the shader would accept this descriptor (a rejected one dispatches nothing).
[[nodiscard]] inline bool IsGpuSkinDispatchDescValid(const FGpuSkinDispatchDesc& Desc) noexcept
{
	return Desc.VertexCount > 0u && Desc.BoneCount > 0u && Desc.BoneCount <= KGpuSkinMaxBones
		&& Desc.ThreadGroupSize == KGpuSkinThreadGroupSize && Desc.bHasPreviousFrame <= 1u
		&& std::isfinite(Desc.WeightSumEpsilon) && Desc.WeightSumEpsilon >= 0.0f;
}

/// @brief `ceil(VertexCount / KGpuSkinThreadGroupSize)`: the X group count of the one dispatch.
[[nodiscard]] inline std::uint32_t GetGpuSkinDispatchGroupCount(std::uint32_t VertexCount) noexcept
{
	return (VertexCount + (KGpuSkinThreadGroupSize - 1u)) / KGpuSkinThreadGroupSize;
}

// =============================================================================================
// 6. The CPU reference the shader is graded against
// =============================================================================================

/// @brief Linear-blend skins `FGpuSkinSourceVertex` records EXACTLY as `GpuSkinComputeGlsl` does.
///
/// The arithmetic order is the contract, so it is spelled out:
///   1. influences are visited `0..3`; a weight `<= 0` and a `BoneIndex >= BoneMatrices.size()` are
///      skipped (the same two `continue`s the shader performs);
///   2. `CurrPosition`, `CurrNormal`, `CurrTangent` accumulate `weight * (matrix * vector)`, and
///      `PrevPosition` does the same with `PrevBoneMatrices` when a previous frame exists;
///   3. a vertex whose weight sum is `<= 0` keeps its mesh-space position / normal / tangent (a rigid
///      attachment — the `SkinMeshCpu` contract), and one whose sum is off by more than
///      `KGpuSkinWeightSumEpsilon` is rescaled by `1 / sum`;
///   4. the normal and the tangent are normalised at the END (a zero vector stays zero, never a NaN);
///   5. with no previous palette the previous position is the CURRENT one — the documented "a stale
///      bone matrix is worse than no motion at all" rule.
///
/// @return `false` when a span is too small or an influence named a bone the palette does not hold;
///         every written vertex is complete in that case.
[[nodiscard]] inline bool BuildGpuSkinnedVerticesCpu(std::span<const FGpuSkinSourceVertex> SourceVertices,
	std::span<const FMat4> BoneMatrices, std::span<const FMat4> PrevBoneMatrices,
	std::span<FGpuSkinnedVertex> OutVertices) noexcept
{
	const bool        bSkinPrevious = PrevBoneMatrices.size() > 0u;
	const std::size_t Count         = (SourceVertices.size() < OutVertices.size())
		? SourceVertices.size()
		: OutVertices.size();
	bool              bOk           = (Count == SourceVertices.size());

	for (std::size_t VertexIndex = 0; VertexIndex < Count; ++VertexIndex)
	{
		const FGpuSkinSourceVertex& Source = SourceVertices[VertexIndex];

		std::uint32_t Indices[KGpuSkinBoneInfluencesPerVertex] = { 0u, 0u, 0u, 0u };
		UnpackGpuSkinBoneIndices(Source.PackedBoneIndices, Indices);
		const float Weights[KGpuSkinBoneInfluencesPerVertex] = { Source.BoneWeights.X, Source.BoneWeights.Y,
			Source.BoneWeights.Z, Source.BoneWeights.W };

		const FVec4 LocalPosition{ Source.Position, 1.0f };
		const FVec4 LocalNormal{ Source.Normal, 0.0f };
		const FVec4 LocalTangent{ Source.Tangent.X, Source.Tangent.Y, Source.Tangent.Z, 0.0f };

		FVec3 CurrPosition{};
		FVec3 PrevPosition{};
		FVec3 CurrNormal{};
		FVec3 CurrTangent{};
		float TotalWeight = 0.0f;

		for (std::uint32_t Influence = 0; Influence < KGpuSkinBoneInfluencesPerVertex; ++Influence)
		{
			const float Weight = Weights[Influence];
			if (!(Weight > 0.0f))
			{
				continue;
			}
			if (Indices[Influence] >= BoneMatrices.size())
			{
				bOk = false;
				continue;
			}

			const FMat4& Matrix = BoneMatrices[Indices[Influence]];
			const FVec4  SkinnedPosition = Matrix * LocalPosition;
			const FVec4  SkinnedNormal   = Matrix * LocalNormal;
			const FVec4  SkinnedTangent  = Matrix * LocalTangent;
			CurrPosition += FVec3{ SkinnedPosition.X, SkinnedPosition.Y, SkinnedPosition.Z } * Weight;
			CurrNormal += FVec3{ SkinnedNormal.X, SkinnedNormal.Y, SkinnedNormal.Z } * Weight;
			CurrTangent += FVec3{ SkinnedTangent.X, SkinnedTangent.Y, SkinnedTangent.Z } * Weight;

			if (bSkinPrevious)
			{
				if (Indices[Influence] >= PrevBoneMatrices.size())
				{
					bOk = false;
				}
				else
				{
					const FVec4 Previous = PrevBoneMatrices[Indices[Influence]] * LocalPosition;
					PrevPosition += FVec3{ Previous.X, Previous.Y, Previous.Z } * Weight;
				}
			}

			TotalWeight += Weight;
		}

		if (!(TotalWeight > 0.0f))
		{
			// An unweighted vertex follows the mesh unchanged: a rigid attachment, not an error.
			CurrPosition = Source.Position;
			CurrNormal   = Source.Normal;
			CurrTangent  = FVec3{ Source.Tangent.X, Source.Tangent.Y, Source.Tangent.Z };
			PrevPosition = Source.Position;
		}
		else if (std::fabs(TotalWeight - 1.0f) > KGpuSkinWeightSumEpsilon)
		{
			const float InvWeight = 1.0f / TotalWeight;
			CurrPosition = CurrPosition * InvWeight;
			PrevPosition = PrevPosition * InvWeight;
			CurrNormal   = CurrNormal * InvWeight;
			CurrTangent  = CurrTangent * InvWeight;
		}

		if (!bSkinPrevious)
		{
			PrevPosition = CurrPosition;
		}

		FGpuSkinnedVertex& Out = OutVertices[VertexIndex];
		Out.CurrPosition = CurrPosition;
		Out.PrevPosition = PrevPosition;
		Out.CurrNormal   = CurrNormal.Normalized();
		const FVec3 UnitTangent = CurrTangent.Normalized();
		Out.CurrTangent  = FVec4{ UnitTangent.X, UnitTangent.Y, UnitTangent.Z, Source.Tangent.W };
	}

	return bOk;
}

/// @brief The `PositionOnly` projection of a skinned vertex (a depth / shadow pass reads only this).
[[nodiscard]] inline FVec3 GetGpuSkinnedPosition(const FGpuSkinnedVertex& Vertex) noexcept
{
	return Vertex.CurrPosition;
}

/// @brief The previous-frame position a `Velocity` / motion-vector pass reads.
[[nodiscard]] inline FVec3 GetGpuSkinnedPreviousPosition(const FGpuSkinnedVertex& Vertex) noexcept
{
	return Vertex.PrevPosition;
}

} // namespace Maho
