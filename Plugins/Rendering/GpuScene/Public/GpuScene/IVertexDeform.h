/// Unified double-buffered deformed vertex store for GPU skinning and foliage
/// wind world-position offset. One compute pass evaluates both the current and
/// the previous pose from the rest pose, emitting current / previous local
/// positions plus the current normal and tangent for every mesh vertex.
/// Consumers (depth / visibility, motion vectors, VSM casters) read the same
/// publication through GpuScene.VertexDeform.SkinWpo. See
/// docs/ue_distill/RenderGpuSkinningWpo_UE56_DISTILL.md for the UE 5.6 source
/// mapping.
#pragma once

#include <GpuScene/IGpuScene.h>

#include <array>
#include <memory>
#include <span>
#include <vector>

namespace Maho::GpuScene
{
inline constexpr U32 KVertexDeformVersion = 1;
/// Header words in the deformation SSBO: version, slot capacity, active
/// instance count, total vertices, slot map offset, instance table offset,
/// vertex output offset, fault mask, then eight counters.
inline constexpr U32 KVertexDeformHeaderWords = 16;
/// Slot map word count is SlotCapacity. Each instance table entry is 16 words:
/// scene slot, deform type, output vertex base, vertex count, bounds pad bits,
/// flags, then ten reserved words.
inline constexpr U32 KVertexDeformInstanceWords = 16;
/// Packed deformed vertex, 64 bytes:
/// 0..2 current local position, 3 flags (bit0 valid, bit1 normal valid,
/// bit2 tangent valid), 4..6 previous local position, 7 reserved,
/// 8..10 current local normal, 11 reserved, 12..15 current tangent (w is the
/// handedness sign).
inline constexpr U32 KVertexDeformVertexWords = 16;
/// Uploaded per-vertex rest pose input: position(3), normal(3), tangent(4),
/// bone indices(4), bone weights(4), wind weight(1), wind phase(1),
/// wind anchor(3) and one reserved word.
inline constexpr U32 KVertexDeformSourceWords = 24;
/// One uploaded per-instance record: offsets, flags, origin, bounds pad and
/// both current and previous wind parameter sets. Layout is fixed and pinned
/// by static_assert in VertexDeform.cpp.
inline constexpr U32 KVertexDeformInputInstanceWords = 48;
/// A 3x4 row-major affine bone matrix occupies 12 words (48 bytes).
inline constexpr U32 KVertexDeformBoneWords = 12;

inline constexpr U32 KVertexDeformMaxBones = 256;
inline constexpr U32 KVertexDeformMaxInfluences = 4;

/// Deformation type. Unlisted instances are not present in the store.
enum class EVertexDeformType : U32
{
	None = 0,
	Skinning = 1,
	FoliageWindWpo = 2,
	SkinningAndWpo = 3,
};

/// 3x4 row-major affine bone matrix (48 B). The shader evaluates
/// `p' = M * [p, 1]^T` where each output row is dot(Row[k], vec4(p, 1)).
struct FBoneMatrix3x4
{
	std::array<float, 12> Rows{};
};

/// Per-vertex rest-pose input for GPU skinning / WPO. Matches UE 4-influence
/// skinning plus foliage wind weight / phase / anchor.
struct FDeformSourceVertex
{
	FVec3 Position{};
	FVec3 Normal{0.0f, 1.0f, 0.0f};
	FVec4 Tangent{1.0f, 0.0f, 0.0f, 1.0f};
	std::array<U32, 4> BoneIndices{0, 0, 0, 0};
	std::array<float, 4> BoneWeights{1.0f, 0.0f, 0.0f, 0.0f};
	/// Wind weight in [0, 1]. Zero keeps a branch / leaf pivot anchored.
	float WindWeight = 0.0f;
	/// Per-vertex phase offset in [0, 1] (leaf flutter phase).
	float WindPhase = 0.0f;
	/// Local anchor for branch / leaf sway.
	FVec3 WindAnchor{};
};

/// Analytic foliage wind state for one frame (current or previous). Ported
/// from UE SpeedTreeCommon.ush:143-164, 263-435, 661-728.
struct FFoliageWindParams
{
	FVec3 Direction{1.0f, 0.0f, 0.0f}; // normalized wind axis
	float Strength = 0.0f;             // wind intensity (0 = calm)
	float Time = 0.0f;                 // accumulated wind time in seconds
	float GustStrength = 0.0f;         // low-frequency gust multiplier
	float Frequency = 1.5f;            // primary oscillation frequency (Hz)
	float Turbulence = 0.25f;          // high-frequency leaf flutter [0, 1]
	float HeightScale = 1.0f;          // 1 / H inverse height normalization (>0)
	float BendExponent = 1.5f;         // height bend power exponent (>0)
	float MaxWpoExtent = 0.0f;         // <=0 disables the clamp
	float NormalPerturbScale = 0.25f;  // tangent / normal tilt response
};

/// Per-instance deformation submission for one frame.
struct FVertexDeformInstance
{
	U32 SceneSlot = KInvalid;
	U32 Geometry = 0;
	EVertexDeformType DeformType = EVertexDeformType::None;
	U32 VertexOffset = 0; // first vertex in the source vertex array
	U32 VertexCount = 0;  // number of vertices for this instance
	U32 CurrBoneOffset = 0;
	U32 PrevBoneOffset = 0;
	U32 BoneCount = 0; // [0..KVertexDeformMaxBones]
	U64 PoseRevision = 0; // monotonic pose revision; a skip > 1 resets history
	bool bFirstFrame = false; // forces previous = current (zero frame-0 motion)
	bool bPaused = false;     // forces previous = current (UE WorldIsPaused)
	bool bCastShadow = true;  // emits a VSM dynamic-only invalidation record
	FVec3 InstanceOrigin{};   // world origin, folded by /1024 for wind phase
	float BoundsPad = 0.0f;   // local AABB expansion margin
	std::array<float, 12> WorldRow{}; // current 3x4 world transform
	FFoliageWindParams CurrWind{};
	FFoliageWindParams PrevWind{};
};

/// One frame's deformation inputs. SourceVertices may be empty to reuse the
/// persistent vertices registered with SetSourceVertices (or the previous
/// non-empty submission).
struct FVertexDeformBatch
{
	std::vector<FVertexDeformInstance> Instances;
	std::vector<FBoneMatrix3x4> CurrBones;
	std::vector<FBoneMatrix3x4> PrevBones;
	std::span<const FDeformSourceVertex> SourceVertices;
};

/// CPU-side per-caster invalidation record generated from FVertexDeformInstance.
/// Flags is always bit1 (dynamic-only) so a deformed caster can never dirty
/// the static shadow slice. BoundsPad expands the GPAG root bounds.
struct FVertexDeformInvalidation
{
	U32 Geometry{};
	U32 Flags{};
	float BoundsPad{};
	std::array<float, 12> Row{};
};

namespace Detail::VertexDeform { struct FRecording; }

/// Published deformation store. Data is bound at SSBO slot 6 (binding 18).
struct FVertexDeformFrame
{
	FRDGBufferHandle Data;
	U32 ActiveInstances{}, TotalVertices{}, SlotCapacity{};
	std::vector<FVertexDeformInvalidation> VsmInvalidations;
	std::shared_ptr<const Detail::VertexDeform::FRecording> Recording;
	PageStreaming::FTransferTicket Readback;
	U64 ReadbackBytes{};
};

/// Decoded instance table row (the O(1) lookup entry of a deformed instance).
struct FVertexDeformInstanceResult
{
	U32 SceneSlot{}, DeformType{}, OutVertexOffset{}, VertexCount{}, Flags{};
	float BoundsPad{};
};

/// Decoded 64-byte deformed vertex record.
struct FVertexDeformVertexResult
{
	std::array<float, 3> CurrentPosition{};
	std::array<float, 3> PreviousPosition{};
	std::array<float, 3> CurrentNormal{};
	std::array<float, 4> CurrentTangent{};
	U32 Flags{};
};

/// Inspection readback of the complete deformation store. Only populated when
/// Record was called with Inspect=true.
struct FVertexDeformResult
{
	U64 ReadbackBytes{};
	U32 Version{}, SlotCapacity{}, ActiveInstances{}, TotalVertices{}, Fault{};
	std::array<U32, KVertexDeformHeaderWords> Header{};
	std::vector<FVertexDeformInstanceResult> Instances;
	std::vector<FVertexDeformVertexResult> Vertices;
};

/// Two passes (reset plus compute) and four transient buffers (source,
/// instances, bones, data). An inspection capture adds one copy pass.
[[nodiscard]] inline constexpr FRDGPlan VertexDeformPlan(bool Inspect = false)
{
	return {4u, 0u, 2u + (Inspect ? 1u : 0u)};
}

/// One deformation service per view-independent instance set.
class IVertexDeform
{
public:
	virtual ~IVertexDeform() = default;

	/// SlotCapacity is the scene instance slot count. MaxInstances and
	/// MaxVertices bound the transient store. MaxInspectVertices bounds the
	/// optional inspection readback lane; zero disables inspection so a
	/// production caller does not pay for a readback allocation it never uses.
	[[nodiscard]] virtual bool Initialize(U32 SlotCapacity, U32 MaxInstances, U32 MaxVertices,
		U32 MaxInspectVertices, std::string& Error) = 0;

	/// Optional persistent rest-pose registration. A later Record with an empty
	/// SourceVertices span reuses this copy.
	[[nodiscard]] virtual bool SetSourceVertices(std::span<const FDeformSourceVertex> Vertices,
		std::string& Error) = 0;

	/// Record one graph's deformation pass. Scene identifies the publication
	/// lease and frame slot; Geometry is validated for identity but the kernel
	/// only consumes the uploaded rest pose. Inspect adds a readback lane.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph, const FSceneFrame& Scene,
		const GeometryGpu::FGeometryFrame& Geometry, const FVertexDeformBatch& Batch, bool Inspect,
		FVertexDeformFrame& Out, std::string& Error) = 0;

	[[nodiscard]] virtual bool Ready(const FVertexDeformFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Consume(const FVertexDeformFrame& Frame, FVertexDeformResult& Out,
		std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
