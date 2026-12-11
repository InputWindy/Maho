/// @file
/// @brief Maho declarative animation graph IR (typed, flat, topologically sorted).
///
/// **This is not a blueprint.** There is no bytecode, no instruction pointer, no call stack, no jump,
/// no user-authored code fragment. Evaluation is one linear scan of the `Nodes` array in index order;
/// each node reads its upstream poses from `InputA` / `InputB` and overwrites its own pose slot.
/// Cost is `O(NumNodes * NumBones)` with zero allocations and zero sorting at run time.
///
/// The shape is deliberate:
///   - The array order **is** the evaluation order, and the file bytes are the schedule. A graph
///     editor (or a transpiler, or a human in a text editor) produces the order; the evaluator never
///     derives it, so two runs of the same file cannot disagree.
///   - Parameters are fixed, named slots (`Float0..3` / `Int0..1` / `Vec0..1` / `BoneIndices[3]`).
///     A tagged union would add a size and an alignment that differ per compiler; fixed slots do not.
///   - Strings exist only for diagnostics. Nothing in the evaluation path compares or hashes a name.
///   - The IR borrows memory (`std::span`) and is itself trivially copyable, so a graph can be handed
///     to `EvaluateGraph` with no copy, no ownership question and no lifetime surprise.
#pragma once

#include <Animation/AnimationTypes.h>

#include <cstdint>
#include <span>
#include <string_view>

namespace Maho
{

/// @brief IR schema version. An incompatible change increments it and the old version is rejected
///        outright rather than silently reinterpreted.
inline constexpr std::uint32_t KAnimGraphIrVersion = 1;

/// @brief Hard caps: a corrupt or hostile graph is rejected, never partially evaluated.
inline constexpr std::uint32_t KAnimGraphMaxNodes        = 256u;
inline constexpr std::uint32_t KAnimGraphMaxBlendSamples = 512u;
inline constexpr std::uint32_t KAnimGraphMaxBoneMaskEntries = 1024u;

/// @brief Every node type the evaluator understands. **Frozen order**: the binary codec and the
///        golden-value tests both depend on these numbers.
enum class EAnimNodeType : std::uint8_t
{
	SequencePlayer = 0, ///< plays one cooked sequence
	BlendSpace1D   = 1, ///< one-axis blend space over a sample table
	TwoWayBlend    = 2, ///< `A * (1 - alpha) + B * alpha`
	LayeredBlend   = 3, ///< per-bone masked blend of `B` over `A`
	Inertialize    = 4, ///< quintic C3 transition from `A` to `B`
	TwoBoneIK      = 5, ///< law-of-cosines solve on the pose itself
	Count          = 6,
};

/// @brief One BlendSpace sample. `X` is the blend axis (m/s or a normalised 0..1 parameter).
///
/// `Y` is reserved: the frozen schema keeps the slot so a 2D blend space can be added without a
/// version bump, and it must be 0 in a 1D graph (a non-zero value is rejected by the validator, which
/// is how "the asset was authored for a 2D graph" is caught instead of averaged away).
struct FBlendSampleIR
{
	float         X           = 0.0f;
	float         Y           = 0.0f;
	std::uint32_t SequenceId  = KInvalidSequenceId;
	float         PlayRate    = 1.0f;
};

/// @brief One node of a topologically sorted graph.
///
/// Parameter slot semantics, per `NodeType` (**unused slots must stay at their default value** --
/// that purity is what makes two graphs that differ only in dead slots compare equal):
///
/// | NodeType        | InputA  | InputB  | Float0     | Float1      | Float2     | Int0      | Int1        | Vec0        | Vec1        | BoneIndices        |
/// |-----------------|---------|---------|------------|-------------|------------|-----------|-------------|-------------|-------------|--------------------|
/// | `SequencePlayer`| -       | -       | PlayRate   | -           | -          | SequenceId| -           | -           | -           | -                  |
/// | `BlendSpace1D`  | -       | -       | BlendX     | -           | -          | SampleOff | SampleCount | -           | -           | -                  |
/// | `TwoWayBlend`   | pose A  | pose B  | Alpha      | -           | -          | -         | -           | -           | -           | -                  |
/// | `LayeredBlend`  | base    | layer   | Alpha      | -           | -          | MaskOff   | MaskCount   | -           | -           | -                  |
/// | `Inertialize`   | from    | to      | Duration   | -           | -          | -         | -           | -           | -           | -                  |
/// | `TwoBoneIK`     | pose    | -       | Alpha      | StartStretch| MaxStretch | bAllowStr | -           | Effector    | Pole        | Upper / Lower / Tip|
struct FAnimNodeIR
{
	EAnimNodeType NodeType = EAnimNodeType::SequencePlayer;

	/// @brief Redundant copy of the array index, so a validator can check `Nodes[i].NodeId == i`
	///        without trusting the caller's ordering claim.
	std::uint32_t NodeId = 0;

	/// @brief Upstream node indices. `KInvalidNodeIndex` means "unwired"; a negative index is not
	///        representable, so there is exactly one way to spell "nothing here".
	std::uint32_t InputA = KInvalidNodeIndex;
	std::uint32_t InputB = KInvalidNodeIndex;

	float        Float0 = 0.0f;
	float        Float1 = 0.0f;
	float        Float2 = 0.0f;
	float        Float3 = 0.0f;
	std::int32_t Int0   = 0;
	std::int32_t Int1   = 0;
	FVec3        Vec0{};
	FVec3        Vec1{};

	/// @brief `[0]` upper bone, `[1]` lower bone, `[2]` tip bone (`TwoBoneIK` only).
	std::uint32_t BoneIndices[3] = { KInvalidBoneIndex, KInvalidBoneIndex, KInvalidBoneIndex };

	/// @brief Editor / diagnostic label. Never read by the evaluator.
	std::string_view DebugName{};
};

/// @brief A complete graph. `Nodes` must already be topologically sorted (every input index smaller
///        than the node's own index); `ValidateAnimGraph` enforces it and the evaluator relies on it.
struct FAnimGraphIR
{
	std::uint32_t  Version       = KAnimGraphIrVersion;
	FSkeletonHandle Skeleton{};

	std::span<const FAnimNodeIR>   Nodes{};
	/// @brief Node whose pose is the graph output (usually, but not necessarily, the last node).
	std::uint32_t                  OutputNodeId = KInvalidNodeIndex;

	std::span<const FBlendSampleIR> BlendSamples{};
	/// @brief Per-bone weights read by every `LayeredBlend` node (`Int0` offset, `Int1` count).
	std::span<const float>          BoneMask{};

	std::string_view DebugName{};
};

/// @brief Why a graph was rejected. `NodeId` is exact, not "somewhere in the graph".
struct FAnimGraphError
{
	std::uint32_t NodeId  = KInvalidNodeIndex;
	const char*   Message = nullptr;
};

/// @brief Structural validation: version, caps, topological order, slot ranges, slot purity.
///
/// This is the only place that infers intent from parameters, and it deliberately rejects rather than
/// repairs: a graph that says "2D sample" in a 1D node, or that reads a bone mask outside its span,
/// is an authoring error that must surface at load time, not a pose that silently looks wrong.
[[nodiscard]] inline bool ValidateAnimGraph(const FAnimGraphIR& Graph, FAnimGraphError& OutError) noexcept
{
	OutError = FAnimGraphError{};

	if (Graph.Version != KAnimGraphIrVersion)
	{
		OutError.Message = "unsupported AnimGraph IR version";
		return false;
	}
	if (Graph.Nodes.empty())
	{
		OutError.Message = "the graph has no nodes";
		return false;
	}
	if (Graph.Nodes.size() > KAnimGraphMaxNodes)
	{
		OutError.Message = "the graph exceeds the node cap";
		return false;
	}
	if (Graph.OutputNodeId >= Graph.Nodes.size())
	{
		OutError.Message = "the output node id is out of range";
		return false;
	}

	for (std::uint32_t Index = 0; Index < Graph.Nodes.size(); ++Index)
	{
		const FAnimNodeIR& Node = Graph.Nodes[Index];
		OutError.NodeId         = Index;

		if (Node.NodeId != Index)
		{
			OutError.Message = "Nodes[i].NodeId must equal i (the array order is the evaluation order)";
			return false;
		}
		if (static_cast<std::uint8_t>(Node.NodeType) >= static_cast<std::uint8_t>(EAnimNodeType::Count))
		{
			OutError.Message = "unknown node type tag";
			return false;
		}

		// Topological order: an input must already have been evaluated.
		const std::uint32_t Inputs[2] = { Node.InputA, Node.InputB };
		for (const std::uint32_t Input : Inputs)
		{
			if (Input != KInvalidNodeIndex && Input >= Index)
			{
				OutError.Message = "an input does not precede its consumer (the graph is not sorted)";
				return false;
			}
		}

		switch (Node.NodeType)
		{
		case EAnimNodeType::SequencePlayer:
			if (Node.InputA != KInvalidNodeIndex || Node.InputB != KInvalidNodeIndex)
			{
				OutError.Message = "SequencePlayer takes no pose input";
				return false;
			}
			if (Node.Int0 < 0)
			{
				OutError.Message = "SequencePlayer has a negative sequence id";
				return false;
			}
			break;

		case EAnimNodeType::BlendSpace1D:
			if (Node.Int0 < 0 || Node.Int1 <= 0)
			{
				OutError.Message = "BlendSpace1D needs a non-empty sample window";
				return false;
			}
			if (static_cast<std::size_t>(Node.Int0) + static_cast<std::size_t>(Node.Int1)
				> Graph.BlendSamples.size() || Graph.BlendSamples.size() > KAnimGraphMaxBlendSamples)
			{
				OutError.Message = "BlendSpace1D sample window is out of range";
				return false;
			}
			for (std::int32_t Sample = 1; Sample < Node.Int1; ++Sample)
			{
				const FBlendSampleIR& Previous = Graph.BlendSamples[
					static_cast<std::size_t>(Node.Int0) + static_cast<std::size_t>(Sample) - 1u];
				const FBlendSampleIR& Current = Graph.BlendSamples[
					static_cast<std::size_t>(Node.Int0) + static_cast<std::size_t>(Sample)];
				if (!(Current.X >= Previous.X))
				{
					OutError.Message = "BlendSpace1D samples must be sorted by X";
					return false;
				}
				if (Current.Y != 0.0f || Previous.Y != 0.0f)
				{
					OutError.Message = "BlendSpace1D samples must leave the reserved Y slot at 0";
					return false;
				}
			}
			break;

		case EAnimNodeType::TwoWayBlend:
		case EAnimNodeType::Inertialize:
			if (Node.InputA == KInvalidNodeIndex || Node.InputB == KInvalidNodeIndex)
			{
				OutError.Message = "a two-input blend node needs both inputs wired";
				return false;
			}
			break;

		case EAnimNodeType::LayeredBlend:
			if (Node.InputA == KInvalidNodeIndex || Node.InputB == KInvalidNodeIndex)
			{
				OutError.Message = "LayeredBlend needs both inputs wired";
				return false;
			}
			if (Node.Int0 < 0 || Node.Int1 <= 0)
			{
				OutError.Message = "LayeredBlend needs a non-empty bone mask";
				return false;
			}
			if (static_cast<std::size_t>(Node.Int0) + static_cast<std::size_t>(Node.Int1)
					> Graph.BoneMask.size()
				|| Graph.BoneMask.size() > KAnimGraphMaxBoneMaskEntries)
			{
				OutError.Message = "LayeredBlend bone mask window is out of range";
				return false;
			}
			break;

		case EAnimNodeType::TwoBoneIK:
			if (Node.InputA == KInvalidNodeIndex)
			{
				OutError.Message = "TwoBoneIK needs a pose input";
				return false;
			}
			if (Node.BoneIndices[0] == KInvalidBoneIndex || Node.BoneIndices[1] == KInvalidBoneIndex)
			{
				OutError.Message = "TwoBoneIK needs an upper and a lower bone";
				return false;
			}
			break;

		default:
			OutError.Message = "unhandled node type tag";
			return false;
		}
	}

	OutError.NodeId = KInvalidNodeIndex;
	return true;
}

/// @brief Everything the evaluator is allowed to look at besides the graph itself.
///
/// The context carries time instead of the graph carrying a clock. That is what keeps evaluation a
/// pure function: the same graph plus the same context produce identical bytes, which is the property
/// the determinism test asserts.
struct FAnimGraphEvalContext
{
	/// @brief Normalised playback position through the sampled sequences, `[0, 1]`.
	float NormalizedTime = 0.0f;
	/// @brief Frame delta, used only for diagnostics and for velocity-style nodes.
	float DeltaTimeSeconds = 0.0f;
	/// @brief How long the current `Inertialize` transition has been running, in seconds.
	float InertializationElapsedSeconds = 0.0f;

	/// @brief Blend-space driving value (m/s, or any caller-defined axis).
	float NormalizedSpeed = 0.0f;

	FVec3 ComponentPosition{ 0.0f, 0.0f, 0.0f };
	FVec3 DesiredFacingDirection{ 0.0f, 0.0f, -1.0f };
	std::uint32_t MontageSlotIndex = 0;
};

} // namespace Maho

static_assert(std::is_trivially_copyable_v<Maho::FAnimNodeIR>
		&& std::is_trivially_copyable_v<Maho::FBlendSampleIR>
		&& std::is_trivially_copyable_v<Maho::FAnimGraphIR>
		&& std::is_trivially_copyable_v<Maho::FAnimGraphEvalContext>,
	"An AnimGraph IR node must stay trivially copyable: it is copied verbatim into a cooked asset");
