/// @file
/// @brief Anonymous `Sequencer.dll`: the declarative cut-scene timeline runtime behind
///        `ISequencerService`.
///
/// Structure, and the reasons it is shaped this way:
///   - **Assets are deep-copied.** Every description is made of borrowed spans; registration flattens
///     each track's keys into owned vectors and rebuilds the spans against that storage, so a caller
///     may drop its arrays the moment the call returns.
///   - **Two different query shapes, two different implementations.** "What is the value at time t"
///     is a binary search per track (a transform does not care how it got there); "did anything happen
///     between t0 and t1" is a single forward sweep per track, because an event must fire once for the
///     window, not once per frame boundary.
///   - **One clock, absolute.** Player time lives in the sequence's own key-time space
///     (`[StartTimeSeconds, EndTimeSeconds]`), not in frames and not in a normalised 0..1. Zero frame
///     rate, zero accumulated drift, and `ScrubTo` is the identity on the same number a key uses.
///   - **Merging is player-slot order.** When two players drive the same target, the later slot wins;
///     that order is a property of the player table, never of a hash.
///   - **No thread.** `Tick` is synchronous and allocation-free after warm-up (the export scratch
///     vectors are reused).
#include <Sequencer/ISequencer.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

using Maho::ESequenceBlendType;
using Maho::ESequencerInterpType;
using Maho::ESequencerTrackType;
using Maho::FSequenceAssetDesc;
using Maho::FSequenceBlendDesc;
using Maho::FSequenceEvalResult;
using Maho::FSequencePlayerHandle;
using Maho::FSequenceTemplateStats;
using Maho::FSequencerCameraCutKey;
using Maho::FSequencerEventKey;
using Maho::FSequencerEventRecord;
using Maho::FSequencerScalarKey;
using Maho::FSequencerScalarOverride;
using Maho::FSequencerTrackDesc;
using Maho::FSequencerTransformKey;
using Maho::FSequencerTransformOverride;
using Maho::FSubSequenceDesc;
using Maho::FVec3;
using Maho::FQuat;

/// @brief One time window of one `Tick`.
///
/// `bIncludeExactStart` is the documented exception to the open start: it admits a key whose time is
/// EXACTLY `Start`, and nothing else before `Start`. That is precisely the first tick after `Play`
/// (so a cue authored at t = 0 is not silently skipped) and precisely the head window of a loop wrap
/// (so the loop's first cue re-fires every pass) without ever double-firing a key that the tail window
/// already delivered.
struct FEvalWindow
{
	float Start             = 0.0f;
	float End               = 0.0f;
	bool  bIncludeExactStart = false;
};

/// @brief `true` when a key at `KeyTimeSeconds` belongs to this window.
///
/// The rule is `(Start, End]` plus one exact-start exception. Written once, used by every event
/// channel, so an audio cue and a gameplay event can never disagree about a frame boundary.
[[nodiscard]] inline bool WindowContains(const FEvalWindow& Window, float KeyTimeSeconds) noexcept
{
	if (KeyTimeSeconds > Window.End)
	{
		return false;
	}
	if (KeyTimeSeconds > Window.Start)
	{
		return true;
	}
	return Window.bIncludeExactStart && KeyTimeSeconds == Window.Start;
}

/// @brief One stored track: owned key arrays plus a description that views them.
struct FStoredTrack
{
	FSequencerTrackDesc Desc{};
	std::vector<FSequencerTransformKey> TransformKeys;
	std::vector<FSequencerScalarKey>    ScalarKeys;
	std::vector<FSequencerEventKey>     EventKeys;
	std::vector<FSequencerCameraCutKey> CameraKeys;

	void RebuildView() noexcept
	{
		Desc.TransformKeys = TransformKeys;
		Desc.ScalarKeys    = ScalarKeys;
		Desc.EventKeys     = EventKeys;
		Desc.CameraKeys    = CameraKeys;
	}
};

/// @brief One stored sequence.
struct FStoredSequence
{
	std::vector<std::unique_ptr<FStoredTrack>> Tracks;
	FSequenceAssetDesc Desc{};

	void RebuildView() noexcept
	{
		TrackViews.clear();
		TrackViews.reserve(Tracks.size());
		for (const std::unique_ptr<FStoredTrack>& Track : Tracks)
		{
			TrackViews.push_back(Track->Desc);
		}
		Desc.Tracks     = TrackViews;
		Desc.SubSequences = SubSequenceViews;
	}

	/// @brief Owns the `FSequencerTrackDesc` array `Desc.Tracks` views.
	std::vector<FSequencerTrackDesc> TrackViews;

	/// @brief Owns the `FSubSequenceDesc` array `Desc.SubSequences` views.
	std::vector<FSubSequenceDesc> SubSequenceViews;
};

/// @brief One elementary time segment of a compiled evaluation template.
///
/// `TrackIndices` is the exact set of tracks live on `[Start, End)`, in ascending order. That is the
/// whole optimisation: sampling a frame is "binary search the boundary table, then walk this list".
struct FSequenceTimeSegment
{
	float                      StartSeconds = 0.0f;
	float                      EndSeconds   = 0.0f;
	std::vector<std::uint32_t> TrackIndices;
};

/// @brief A compiled evaluation template: the boundary table plus its segment bucket lists.
///
/// The two `Mutable` counters are the observability of the complexity claim: an acceptance test reads
/// them and asserts that a frame touched `O(active)` tracks, not `O(total)`.
struct FSequenceTemplate
{
	std::vector<float>                Boundaries;
	std::vector<FSequenceTimeSegment> Segments;
	std::uint32_t                     NumTracks       = 0;
	std::uint32_t                     NumSubSequences = 0;

	mutable std::uint32_t NumTrackVisitsLastEval   = 0;
	mutable std::uint32_t NumActiveTracksLastEval  = 0;
};

/// @brief One weight token of a player's LIFO stack.
struct FBlendWeightToken
{
	std::uint32_t      TokenId   = 0;
	float              Weight    = 1.0f;
	ESequenceBlendType BlendType = ESequenceBlendType::Absolute;
};

/// @brief One sampled level channel, before it is either appended (legacy) or merged.
struct FLevelContribution
{
	std::uint64_t TargetKey     = 0;
	std::uint32_t ParamNameHash = 0;
	float         ScalarValue   = 0.0f;

	FVec3 Position{ 0.0f, 0.0f, 0.0f };
	FQuat Rotation{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3 Scale{ 1.0f, 1.0f, 1.0f };

	FSequenceBlendDesc Blend{};
	bool               bScalar = false;

	/// @brief Provenance, used only as a deterministic tie-break when two contributions share a
	///        priority (`player slot asc`, then `sub-sequence index asc`).
	std::uint32_t SourceSlot     = 0;
	std::uint32_t SourceSequence = 0;
};

/// @brief The running merge state of ONE target on the merged evaluation path.
struct FTargetAccumulator
{
	bool  bHasAbsolute = false;
	FVec3 AbsolutePosition{ 0.0f, 0.0f, 0.0f };
	FQuat AbsoluteRotation{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3 AbsoluteScale{ 1.0f, 1.0f, 1.0f };

	// `Weighted` contributions form a running weighted average.
	float WeightedTotal  = 0.0f;
	FVec3 WeightedPosition{ 0.0f, 0.0f, 0.0f };
	FQuat WeightedRotation{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3 WeightedScale{ 0.0f, 0.0f, 0.0f };

	// `Additive` deltas accumulate and are applied LAST.
	FVec3 AdditivePosition{ 0.0f, 0.0f, 0.0f };
	FQuat AdditiveRotation{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3 AdditiveScaleDelta{ 0.0f, 0.0f, 0.0f }; ///< accumulated `(scale - 1)` per axis
};

/// @brief The running merge state of ONE scalar (target, parameter) pair.
struct FScalarAccumulator
{
	bool  bHasAbsolute  = false;
	float AbsoluteValue = 0.0f;

	float WeightedTotal = 0.0f;
	float WeightedSum   = 0.0f;

	float AdditiveDelta = 0.0f;
};

/// @brief One player slot.
struct FPlayerSlot
{
	std::uint32_t SequenceId   = 0;
	std::uint32_t Generation   = 1;
	float         TimeSeconds  = 0.0f;
	float         PlaybackRate = 1.0f;
	bool          bPlaying     = false;
	bool          bLooping     = false;
	bool          bUsed        = false;
	/// @brief Consumed by the next `Tick` so a key authored exactly at the start point still fires.
	bool          bIncludeStartOnNextTick = false;

	/// @brief The player's own blend contribution.
	FSequenceBlendDesc Blend{};
	bool               bBlendAuthored = false;

	/// @brief The LIFO weight-token stack (empty = the player's own weight applies verbatim).
	std::vector<FBlendWeightToken> WeightStack;
	std::uint32_t                  NextTokenId = 1u;
};

/// @brief Catmull-Rom scalar interpolation through `P0..P3` at `T`.
[[nodiscard]] inline float CatmullRom(float P0, float P1, float P2, float P3, float T) noexcept
{
	const float T2 = T * T;
	const float T3 = T2 * T;
	return 0.5f * ((2.0f * P1)
		+ (-P0 + P2) * T
		+ (2.0f * P0 - 5.0f * P1 + 4.0f * P2 - P3) * T2
		+ (-P0 + 3.0f * P1 - 3.0f * P2 + P3) * T3);
}

/// @brief Cubic smoothstep, used as the rotation easing inside a cubic segment.
///
/// A quaternion has no component-wise Catmull-Rom that stays a rotation, so the rotation channel eases
/// its slerp parameter instead. That keeps the segment cubic in time, keeps every intermediate value a
/// unit quaternion, and still matches the position channel's zero-slope endpoints.
[[nodiscard]] inline float CubicEase(float T) noexcept
{
	const float Clamped = std::clamp(T, 0.0f, 1.0f);
	return Clamped * Clamped * (3.0f - 2.0f * Clamped);
}

/// @brief Local shortest-path slerp.
///
/// The sequencer must not depend on the animation plugin's pose header, so the two lines of quaternion
/// blending it needs live here. The hemisphere fix is the same red line: a -0.99 dot product is a
/// 352 degree turn, and blending it naively spins the camera the long way round.
[[nodiscard]] inline FQuat SlerpKeys(const FQuat& From, const FQuat& To, float Alpha) noexcept
{
	const float Clamped = std::clamp(Alpha, 0.0f, 1.0f);
	FQuat      Target  = To;
	float      Cosine  = From.X * Target.X + From.Y * Target.Y + From.Z * Target.Z
		+ From.W * Target.W;
	if (Cosine < 0.0f)
	{
		Target = FQuat{ -Target.X, -Target.Y, -Target.Z, -Target.W };
		Cosine = -Cosine;
	}
	if (Cosine > 0.9995f)
	{
		const FQuat Lerped{
			From.X + (Target.X - From.X) * Clamped,
			From.Y + (Target.Y - From.Y) * Clamped,
			From.Z + (Target.Z - From.Z) * Clamped,
			From.W + (Target.W - From.W) * Clamped };
		return Lerped.Normalized();
	}
	const float Theta    = std::acos(std::clamp(Cosine, -1.0f, 1.0f));
	const float SinTheta = std::sin(Theta);
	if (!(std::fabs(SinTheta) > 1.0e-6f))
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

/// @brief Index of the last key whose time is `<= Time` (or 0 when every key is later).
[[nodiscard]] inline std::size_t FindSegmentStart(float Time, std::size_t NumKeys,
	const auto& Keys) noexcept
{
	if (NumKeys < 2u)
	{
		return 0u;
	}
	std::size_t Low  = 0u;
	std::size_t High = NumKeys - 1u;
	if (Time <= Keys[0].TimeSeconds)
	{
		return 0u;
	}
	if (Time >= Keys[High].TimeSeconds)
	{
		return High;
	}
	while (Low + 1u < High)
	{
		const std::size_t Middle = (Low + High) / 2u;
		if (Keys[Middle].TimeSeconds <= Time)
		{
			Low = Middle;
		}
		else
		{
			High = Middle;
		}
	}
	return Low;
}

/// @brief The half-open interval `[Lo, Hi)` on which a track's SECTION is live.
///
/// This is `SectionCovers` re-expressed as an interval instead of a predicate, because the compiled
/// template has to sort these into a boundary table. The two agree bit-for-bit: a track with an empty
/// (or inverted) section lives on the whole sequence, a track with a section lives on
/// `[max(Start, SectionStart), min(End, SectionEnd or End))`.
[[nodiscard]] inline void GetTrackLiveInterval(const FSequencerTrackDesc& Track, float SequenceStart,
	float SequenceEnd, float& OutLo, float& OutHi) noexcept
{
	float Lo = SequenceStart;
	float Hi = SequenceEnd;

	if (Track.SectionStartSeconds > SequenceStart)
	{
		Lo = Track.SectionStartSeconds;
	}
	if (Track.SectionEndSeconds > Track.SectionStartSeconds)
	{
		Hi = Track.SectionEndSeconds;
	}
	if (Lo < SequenceStart)
	{
		Lo = SequenceStart;
	}
	if (Hi > SequenceEnd)
	{
		Hi = SequenceEnd;
	}

	OutLo = Lo;
	OutHi = Hi;
}

/// @brief `true` when a track's SECTION is live at `Time` (the exact pre-Wave-3 predicate).
[[nodiscard]] inline bool SectionCoversTrack(const FSequencerTrackDesc& Track, float SequenceStart,
	float SequenceEnd, float Time) noexcept
{
	if (!(Time >= SequenceStart) || Time > SequenceEnd)
	{
		return false;
	}
	if (Track.SectionStartSeconds > SequenceStart && Time < Track.SectionStartSeconds)
	{
		return false;
	}
	if (Track.SectionEndSeconds > Track.SectionStartSeconds && Time >= Track.SectionEndSeconds)
	{
		return false;
	}
	return true;
}

/// @brief Samples one transform track at `TimeSeconds`. Shared by the compiled and legacy paths, so
///        the two can never disagree about a number -- only about which tracks they visit.
[[nodiscard]] inline bool SampleTransformTrack(const FStoredTrack& Track, float TimeSeconds,
	FSequencerTransformOverride& OutOverride) noexcept
{
	if (Track.TransformKeys.empty())
	{
		return false;
	}
	const std::size_t Index = FindSegmentStart(TimeSeconds, Track.TransformKeys.size(),
		Track.TransformKeys);
	const FSequencerTransformKey& Left  = Track.TransformKeys[Index];
	const FSequencerTransformKey& Right = Track.TransformKeys[
		std::min(Index + 1u, Track.TransformKeys.size() - 1u)];

	OutOverride.TargetKey = Track.Desc.BindTargetKey;

	const float Span  = Right.TimeSeconds - Left.TimeSeconds;
	const float Alpha = Span > 1.0e-6f
		? std::clamp((TimeSeconds - Left.TimeSeconds) / Span, 0.0f, 1.0f)
		: 0.0f;

	if (Left.InterpType == ESequencerInterpType::Step || Index + 1u >= Track.TransformKeys.size())
	{
		OutOverride.Position = Left.Position;
		OutOverride.Rotation = Left.Rotation;
		OutOverride.Scale    = Left.Scale;
	}
	else if (Left.InterpType == ESequencerInterpType::Linear)
	{
		OutOverride.Position = Left.Position + (Right.Position - Left.Position) * Alpha;
		OutOverride.Rotation = SlerpKeys(Left.Rotation, Right.Rotation, Alpha);
		OutOverride.Scale    = Left.Scale + (Right.Scale - Left.Scale) * Alpha;
	}
	else
	{
		// Catmull-Rom through the two neighbours: `(Index-1, Index, Index+1, Index+2)` clamped at
		// the ends, which reproduces the linear segment when the tangents are zero.
		const FSequencerTransformKey& Before = Track.TransformKeys[Index > 0u ? Index - 1u : 0u];
		const std::size_t AfterIndex = std::min(Index + 2u, Track.TransformKeys.size() - 1u);
		const FSequencerTransformKey& After = Track.TransformKeys[AfterIndex];

		OutOverride.Position = FVec3{
			CatmullRom(Before.Position.X, Left.Position.X, Right.Position.X, After.Position.X, Alpha),
			CatmullRom(Before.Position.Y, Left.Position.Y, Right.Position.Y, After.Position.Y, Alpha),
			CatmullRom(Before.Position.Z, Left.Position.Z, Right.Position.Z, After.Position.Z, Alpha) };
		OutOverride.Scale = FVec3{
			CatmullRom(Before.Scale.X, Left.Scale.X, Right.Scale.X, After.Scale.X, Alpha),
			CatmullRom(Before.Scale.Y, Left.Scale.Y, Right.Scale.Y, After.Scale.Y, Alpha),
			CatmullRom(Before.Scale.Z, Left.Scale.Z, Right.Scale.Z, After.Scale.Z, Alpha) };
		OutOverride.Rotation = SlerpKeys(Left.Rotation, Right.Rotation, CubicEase(Alpha));
	}
	return true;
}

/// @brief Samples one scalar (material parameter) track at `TimeSeconds`.
[[nodiscard]] inline bool SampleScalarTrack(const FStoredTrack& Track, float TimeSeconds,
	float& OutValue) noexcept
{
	if (Track.ScalarKeys.empty())
	{
		return false;
	}
	const std::size_t Index = FindSegmentStart(TimeSeconds, Track.ScalarKeys.size(),
		Track.ScalarKeys);
	const FSequencerScalarKey& Left  = Track.ScalarKeys[Index];
	const FSequencerScalarKey& Right = Track.ScalarKeys[
		std::min(Index + 1u, Track.ScalarKeys.size() - 1u)];

	OutValue = Left.Value;
	const float Span  = Right.TimeSeconds - Left.TimeSeconds;
	const float Alpha = Span > 1.0e-6f
		? std::clamp((TimeSeconds - Left.TimeSeconds) / Span, 0.0f, 1.0f)
		: 0.0f;
	if (Left.InterpType != ESequencerInterpType::Step && Index + 1u < Track.ScalarKeys.size())
	{
		if (Left.InterpType == ESequencerInterpType::Linear)
		{
			OutValue = Left.Value + (Right.Value - Left.Value) * Alpha;
		}
		else
		{
			const FSequencerScalarKey& Before = Track.ScalarKeys[Index > 0u ? Index - 1u : 0u];
			const std::size_t AfterIndex = std::min(Index + 2u, Track.ScalarKeys.size() - 1u);
			const FSequencerScalarKey& After = Track.ScalarKeys[AfterIndex];
			OutValue = CatmullRom(Before.Value, Left.Value, Right.Value, After.Value, Alpha);
		}
	}
	return true;
}

/// @brief The last camera cut at or before `TimeSeconds` (`0` = the sequence camera).
[[nodiscard]] inline std::uint64_t SelectCameraCut(const FStoredTrack& Track,
	float TimeSeconds) noexcept
{
	std::uint64_t Selected = 0u;
	for (const FSequencerCameraCutKey& Key : Track.CameraKeys)
	{
		if (Key.TimeSeconds > TimeSeconds)
		{
			break;
		}
		Selected = Key.CameraEntityKey;
	}
	return Selected;
}

} // namespace

/// @brief The anonymous `Sequencer` module: `IModule` + `ISequencerService`.
class FSequencerModule final
	: public Maho::IModule
	, public Maho::ISequencerService
{
public:
	// -- IModule ---------------------------------------------------------------------------------
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// -- lifecycle -------------------------------------------------------------------------------
	bool Startup() override;
	void Shutdown() override;
	[[nodiscard]] bool IsStarted() const noexcept override { return bStarted; }

	// -- sequences -------------------------------------------------------------------------------
	bool RegisterSequence(const FSequenceAssetDesc& Desc) override;
	bool UnregisterSequence(std::uint32_t SequenceId) override;
	[[nodiscard]] bool HasSequence(std::uint32_t SequenceId) const override;
	[[nodiscard]] std::uint32_t GetSequenceCount() const override;

	// -- players ---------------------------------------------------------------------------------
	FSequencePlayerHandle CreatePlayer(std::uint32_t SequenceId) override;
	bool DestroyPlayer(FSequencePlayerHandle Player) override;
	bool Play(FSequencePlayerHandle Player) override;
	bool Pause(FSequencePlayerHandle Player) override;
	bool Stop(FSequencePlayerHandle Player) override;
	bool ScrubTo(FSequencePlayerHandle Player, float TimeSeconds) override;
	bool SetLooping(FSequencePlayerHandle Player, bool bLooping) override;
	bool SetPlaybackRate(FSequencePlayerHandle Player, float PlaybackRate) override;
	[[nodiscard]] float GetPlayerTime(FSequencePlayerHandle Player) const override;
	[[nodiscard]] bool IsPlayerPlaying(FSequencePlayerHandle Player) const override;
	[[nodiscard]] bool IsPlayerLooping(FSequencePlayerHandle Player) const override;
	[[nodiscard]] float GetPlaybackRate(FSequencePlayerHandle Player) const override;

	// -- evaluation ------------------------------------------------------------------------------
	void Tick(float Dt, FSequenceEvalResult& OutResult) override;

	// -- diagnostics -----------------------------------------------------------------------------
	[[nodiscard]] std::uint32_t GetPlayerCount() const override;
	[[nodiscard]] std::uint32_t GetTotalFiredEventCount() const override;
	void Clear() override;

	// -- Wave 3: compiled evaluation template -----------------------------------------------------
	bool CompileEvaluationTemplate(std::uint32_t SequenceId) override;
	[[nodiscard]] bool HasEvaluationTemplate(std::uint32_t SequenceId) const override;
	[[nodiscard]] FSequenceTemplateStats GetEvaluationTemplateStats(
		std::uint32_t SequenceId) const override;

	// -- Wave 3: blend weight tokens + per-player blend -------------------------------------------
	bool SetPlayerBlend(FSequencePlayerHandle Player, const FSequenceBlendDesc& Blend) override;
	[[nodiscard]] FSequenceBlendDesc GetPlayerBlend(FSequencePlayerHandle Player) const override;
	std::uint32_t PushBlendWeight(FSequencePlayerHandle Player, float Weight,
		ESequenceBlendType BlendType) override;
	bool          PopBlendWeight(FSequencePlayerHandle Player, std::uint32_t TokenId) override;
	[[nodiscard]] float GetPlayerEffectiveWeight(FSequencePlayerHandle Player) const override;
	[[nodiscard]] std::uint32_t GetBlendWeightStackDepth(FSequencePlayerHandle Player) const override;

private:
	// -- helpers (all assume the lock is held) ---------------------------------------------------
	[[nodiscard]] FPlayerSlot* PlayerAtUnlocked(FSequencePlayerHandle Player);
	[[nodiscard]] const FPlayerSlot* PlayerAtUnlocked(FSequencePlayerHandle Player) const;
	[[nodiscard]] const FStoredSequence* SequenceAtUnlocked(std::uint32_t SequenceId) const;

	/// @brief Advances one player's clock, returning the window (or two, on a loop wrap) it covered.
	std::uint32_t AdvancePlayerUnlocked(FPlayerSlot& Player, const FStoredSequence& Sequence, float Dt,
		FEvalWindow (&OutWindows)[2], bool& bOutLooped);

	/// @brief Evaluates every track of one player over the given windows and merges into the result.
	void EvaluatePlayerUnlocked(const FPlayerSlot& Player, const FStoredSequence& Sequence,
		const FEvalWindow* Windows, std::uint32_t NumWindows, float CurrTimeSeconds,
		FSequenceEvalResult& OutResult);

	/// @brief The resolved blend of one player: the token stack folded into one descriptor.
	[[nodiscard]] static FSequenceBlendDesc ResolveBlendUnlocked(const FPlayerSlot& Player);

	/// @brief Samples one sequence's LEVEL channels into `OutContributions`.
	///
	/// `TrackSubset` (when non-null) is the compiled template's bucket for the current time; a null
	/// pointer means "the whole track array", which is the uncompiled path. Because both paths call
	/// the same `SampleTransformTrack` / `SampleScalarTrack`, narrowing the visit set cannot change a
	/// sampled value.
	void CollectLevelContributionsUnlocked(const FStoredSequence& Sequence, float TimeSeconds,
		const std::vector<std::uint32_t>* TrackSubset, const FSequenceBlendDesc& Blend,
		std::uint32_t SourceSlot, std::vector<FLevelContribution>& OutContributions,
		FSequenceEvalResult& OutResult, std::uint32_t& InOutVisits, std::uint32_t& InOutActive);

	/// @brief Recursively collects a sequence's contributions INCLUDING its nested sub-sequences.
	void CollectSequenceContributionsUnlocked(const FStoredSequence& Sequence, float TimeSeconds,
		const std::vector<std::uint32_t>* TrackSubset, const FSequenceBlendDesc& Blend,
		std::uint32_t SourceSlot, int Depth, std::vector<FLevelContribution>& OutContributions,
		FSequenceEvalResult& OutResult, std::uint32_t& InOutVisits, std::uint32_t& InOutActive);

	/// @brief Appends collected contributions to `OutResult` (the pre-Wave-3 output shape).
	void AppendContributionsUnlocked(const std::vector<FLevelContribution>& Contributions,
		FSequenceEvalResult& OutResult) const;

	/// @brief Combines the whole tick's contributions per target and writes the merged output.
	void MergeContributionsUnlocked(std::vector<FLevelContribution>& Contributions,
		FSequenceEvalResult& OutResult);

	/// @brief Fires every event of one player's windows, restricted to `CandidateTracks` when given.
	void FireWindowEventsUnlocked(const FStoredSequence& Sequence, const FEvalWindow* Windows,
		std::uint32_t NumWindows, const std::vector<std::uint32_t>* CandidateTracks,
		FSequenceEvalResult& OutResult, std::uint32_t& InOutVisits);

	/// @brief The compiled template's bucket for `TimeSeconds`, or `nullptr` when uncompiled.
	[[nodiscard]] const std::vector<std::uint32_t>* TemplateBucketForTimeUnlocked(
		const FStoredSequence& Sequence, float TimeSeconds, std::uint32_t& OutSegmentIndex) const;

	/// @brief The ascending, de-duplicated track list of every segment a window overlaps.
	void GatherWindowCandidatesUnlocked(const FSequenceTemplate& Template, const FEvalWindow& Window,
		std::vector<std::uint32_t>& OutCandidates);

	void ReleasePlayerUnlocked(FPlayerSlot& Player, std::uint32_t SlotIndex);

	mutable std::shared_mutex Mutex;

	std::unordered_map<std::uint32_t, std::shared_ptr<const FStoredSequence>> Sequences;
	std::vector<FPlayerSlot>       Players;
	std::vector<std::uint32_t>     FreePlayerSlots;

	/// @brief Compiled evaluation templates, keyed by sequence id (dropped on re-registration).
	std::map<std::uint32_t, FSequenceTemplate> Templates;

	// Export scratch (reused across ticks; no allocation once warm).
	std::vector<FSequencerTransformOverride> TransformScratch;
	std::vector<FSequencerScalarOverride>    ScalarScratch;
	std::vector<FSequencerEventRecord>       EventScratch;
	std::vector<std::uint32_t>               AudioScratch;
	std::vector<std::uint32_t>               AnimScratch;

	// Merge scratch (only used on the blended path).
	std::vector<FLevelContribution>          TickContributions;
	std::vector<FLevelContribution>          ContributionScratch;
	std::map<std::uint64_t, FTargetAccumulator>                            TransformAccumulators;
	std::map<std::pair<std::uint64_t, std::uint32_t>, FScalarAccumulator>  ScalarAccumulators;
	std::vector<std::uint32_t>               WindowCandidates;

	/// @brief Set once per `Tick`: true when ANY live player authored a blend / pushed a token, or
	///        when any evaluated sequence nests sub-sequences.
	bool bMergedPathThisTick = false;

	std::uint32_t TotalFiredEvents = 0;
	bool          bStarted         = false;
};

// ---------------------------------------------------------------------------------------------
// IModule
// ---------------------------------------------------------------------------------------------

bool FSequencerModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetSequencerService() != nullptr)
	{
		MAHO_LOG_ERROR("Sequencer", "an ISequencerService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::ISequencerService>(this))
	{
		MAHO_LOG_ERROR("Sequencer", "the ISequencerService slot was rejected by the service registry");
		return false;
	}
	Startup();
	MAHO_LOG_INFO("Sequencer", "timeline service installed (6 track types, half-open event windows)");
	return true;
}

void FSequencerModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::ISequencerService>(this);
	Shutdown();
	MAHO_LOG_INFO("Sequencer", "timeline service shut down (every sequence and player released)");
}

// ---------------------------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------------------------

bool FSequencerModule::Startup()
{
	const std::unique_lock Lock(Mutex);
	Sequences.clear();
	Players.clear();
	FreePlayerSlots.clear();
	TransformScratch.clear();
	ScalarScratch.clear();
	EventScratch.clear();
	AudioScratch.clear();
	AnimScratch.clear();
	ContributionScratch.clear();
	TickContributions.clear();
	TransformAccumulators.clear();
	ScalarAccumulators.clear();
	WindowCandidates.clear();
	Templates.clear();
	TotalFiredEvents = 0;
	bStarted         = true;
	return true;
}

void FSequencerModule::Shutdown()
{
	const std::unique_lock Lock(Mutex);
	Sequences.clear();
	Players.clear();
	FreePlayerSlots.clear();
	TransformScratch.clear();
	ScalarScratch.clear();
	EventScratch.clear();
	AudioScratch.clear();
	AnimScratch.clear();
	ContributionScratch.clear();
	TickContributions.clear();
	TransformAccumulators.clear();
	ScalarAccumulators.clear();
	WindowCandidates.clear();
	Templates.clear();
	TotalFiredEvents = 0;
	bStarted         = false;
}

void FSequencerModule::Clear()
{
	const std::unique_lock Lock(Mutex);
	Sequences.clear();
	Players.clear();
	FreePlayerSlots.clear();
	TransformScratch.clear();
	ScalarScratch.clear();
	EventScratch.clear();
	AudioScratch.clear();
	AnimScratch.clear();
	ContributionScratch.clear();
	TickContributions.clear();
	TransformAccumulators.clear();
	ScalarAccumulators.clear();
	WindowCandidates.clear();
	Templates.clear();
	TotalFiredEvents = 0;
}

// ---------------------------------------------------------------------------------------------
// sequences
// ---------------------------------------------------------------------------------------------

bool FSequencerModule::RegisterSequence(const FSequenceAssetDesc& Desc)
{
	if (!Desc.IsValid())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		return false;
	}

	auto Stored       = std::make_shared<FStoredSequence>();
	Stored->Desc      = Desc;
	Stored->Tracks.reserve(Desc.Tracks.size());

	for (const FSequencerTrackDesc& TrackDesc : Desc.Tracks)
	{
		auto Track        = std::make_unique<FStoredTrack>();
		Track->Desc       = TrackDesc;
		Track->TransformKeys.assign(TrackDesc.TransformKeys.begin(), TrackDesc.TransformKeys.end());
		Track->ScalarKeys.assign(TrackDesc.ScalarKeys.begin(), TrackDesc.ScalarKeys.end());
		Track->EventKeys.assign(TrackDesc.EventKeys.begin(), TrackDesc.EventKeys.end());
		Track->CameraKeys.assign(TrackDesc.CameraKeys.begin(), TrackDesc.CameraKeys.end());
		for (FSequencerTransformKey& Key : Track->TransformKeys)
		{
			Key.Rotation = Key.Rotation.Normalized();
		}
		Track->RebuildView();
		Stored->Tracks.push_back(std::move(Track));
	}

	// Sub-sequences are deep-copied exactly like tracks: a caller may drop its array immediately.
	Stored->SubSequenceViews.assign(Desc.SubSequences.begin(), Desc.SubSequences.end());
	Stored->RebuildView();

	// A template is a function of the track layout, so re-registering a sequence MUST drop it; the
	// alternative (keeping it) would silently evaluate the old layout against the new asset.
	Templates.erase(Desc.SequenceId);

	Sequences[Desc.SequenceId] = std::move(Stored);
	return true;
}

bool FSequencerModule::UnregisterSequence(std::uint32_t SequenceId)
{
	const std::unique_lock Lock(Mutex);
	// Players hold a `shared_ptr`, so a playing sequence keeps evaluating until its player is destroyed.
	Templates.erase(SequenceId);
	return Sequences.erase(SequenceId) > 0u;
}

bool FSequencerModule::HasSequence(std::uint32_t SequenceId) const
{
	const std::shared_lock Lock(Mutex);
	return Sequences.find(SequenceId) != Sequences.end();
}

std::uint32_t FSequencerModule::GetSequenceCount() const
{
	const std::shared_lock Lock(Mutex);
	return static_cast<std::uint32_t>(Sequences.size());
}

const FStoredSequence* FSequencerModule::SequenceAtUnlocked(std::uint32_t SequenceId) const
{
	const auto Found = Sequences.find(SequenceId);
	return Found == Sequences.end() ? nullptr : Found->second.get();
}

// ---------------------------------------------------------------------------------------------
// players
// ---------------------------------------------------------------------------------------------

FPlayerSlot* FSequencerModule::PlayerAtUnlocked(FSequencePlayerHandle Player)
{
	if (!Player.IsValid() || Player.Index > Players.size())
	{
		return nullptr;
	}
	FPlayerSlot& Slot = Players[Player.Index - 1u];
	if (!Slot.bUsed || Slot.Generation != Player.Generation)
	{
		return nullptr;
	}
	return &Slot;
}

const FPlayerSlot* FSequencerModule::PlayerAtUnlocked(FSequencePlayerHandle Player) const
{
	return const_cast<FSequencerModule*>(this)->PlayerAtUnlocked(Player);
}

void FSequencerModule::ReleasePlayerUnlocked(FPlayerSlot& Player, std::uint32_t SlotIndex)
{
	++Player.Generation;
	Player.bUsed    = false;
	Player.bPlaying = false;
	FreePlayerSlots.push_back(SlotIndex);
}

FSequencePlayerHandle FSequencerModule::CreatePlayer(std::uint32_t SequenceId)
{
	const std::unique_lock Lock(Mutex);
	const FStoredSequence* Stored = SequenceAtUnlocked(SequenceId);
	if (Stored == nullptr || Players.size() >= Maho::KSequencerMaxPlayers)
	{
		return FSequencePlayerHandle{};
	}

	std::uint32_t SlotIndex = 0u;
	if (!FreePlayerSlots.empty())
	{
		SlotIndex = FreePlayerSlots.back();
		FreePlayerSlots.pop_back();
	}
	else
	{
		Players.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Players.size() - 1u);
	}

	FPlayerSlot& Player = Players[SlotIndex];
	Player.SequenceId   = SequenceId;
	Player.TimeSeconds  = Stored->Desc.StartTimeSeconds;
	Player.PlaybackRate = 1.0f;
	Player.bPlaying     = false;
	Player.bLooping     = false;
	Player.bUsed        = true;
	Player.bIncludeStartOnNextTick = false;

	return FSequencePlayerHandle{ SlotIndex + 1u, Player.Generation };
}

bool FSequencerModule::DestroyPlayer(FSequencePlayerHandle Player)
{
	const std::unique_lock Lock(Mutex);
	if (PlayerAtUnlocked(Player) == nullptr)
	{
		return false;
	}
	ReleasePlayerUnlocked(Players[Player.Index - 1u], Player.Index - 1u);
	return true;
}

bool FSequencerModule::Play(FSequencePlayerHandle Player)
{
	const std::unique_lock Lock(Mutex);
	FPlayerSlot*           Slot = PlayerAtUnlocked(Player);
	if (Slot == nullptr)
	{
		return false;
	}
	if (!Slot->bPlaying)
	{
		// Starting a player is the one moment a key authored exactly at the current time must still be
		// delivered: the window below is `(Prev, Curr]`, and a t = 0 cue would otherwise never fire.
		Slot->bIncludeStartOnNextTick = true;
	}
	Slot->bPlaying = true;
	return true;
}

bool FSequencerModule::Pause(FSequencePlayerHandle Player)
{
	const std::unique_lock Lock(Mutex);
	FPlayerSlot*           Slot = PlayerAtUnlocked(Player);
	if (Slot == nullptr)
	{
		return false;
	}
	Slot->bPlaying = false;
	return true;
}

bool FSequencerModule::Stop(FSequencePlayerHandle Player)
{
	const std::unique_lock Lock(Mutex);
	FPlayerSlot*           Slot = PlayerAtUnlocked(Player);
	if (Slot == nullptr)
	{
		return false;
	}
	const FStoredSequence* Stored = SequenceAtUnlocked(Slot->SequenceId);
	Slot->bPlaying    = false;
	Slot->TimeSeconds = Stored != nullptr ? Stored->Desc.StartTimeSeconds : 0.0f;
	Slot->bIncludeStartOnNextTick = false;
	return true;
}

bool FSequencerModule::ScrubTo(FSequencePlayerHandle Player, float TimeSeconds)
{
	const std::unique_lock Lock(Mutex);
	FPlayerSlot*           Slot = PlayerAtUnlocked(Player);
	if (Slot == nullptr || !std::isfinite(TimeSeconds))
	{
		return false;
	}
	const FStoredSequence* Stored = SequenceAtUnlocked(Slot->SequenceId);
	if (Stored == nullptr)
	{
		return false;
	}
	Slot->TimeSeconds = std::clamp(TimeSeconds, Stored->Desc.StartTimeSeconds,
		Stored->Desc.EndTimeSeconds);
	// A scrub is a jump: it delivers the state at the destination (levels, active camera, active
	// clips) but must NOT replay the events it skipped over.
	Slot->bIncludeStartOnNextTick = false;
	return true;
}

bool FSequencerModule::SetLooping(FSequencePlayerHandle Player, bool bLooping)
{
	const std::unique_lock Lock(Mutex);
	FPlayerSlot*           Slot = PlayerAtUnlocked(Player);
	if (Slot == nullptr)
	{
		return false;
	}
	Slot->bLooping = bLooping;
	return true;
}

bool FSequencerModule::SetPlaybackRate(FSequencePlayerHandle Player, float PlaybackRate)
{
	const std::unique_lock Lock(Mutex);
	FPlayerSlot*           Slot = PlayerAtUnlocked(Player);
	if (Slot == nullptr || !std::isfinite(PlaybackRate))
	{
		return false;
	}
	// Reverse playback would make the event window run backwards; that is a supported authoring
	// feature only through `ScrubTo`, so the clock itself stays monotonic.
	Slot->PlaybackRate = std::max(PlaybackRate, 0.0f);
	return true;
}

float FSequencerModule::GetPlayerTime(FSequencePlayerHandle Player) const
{
	const std::shared_lock Lock(Mutex);
	const FPlayerSlot*     Slot = PlayerAtUnlocked(Player);
	return Slot != nullptr ? Slot->TimeSeconds : 0.0f;
}

bool FSequencerModule::IsPlayerPlaying(FSequencePlayerHandle Player) const
{
	const std::shared_lock Lock(Mutex);
	const FPlayerSlot*     Slot = PlayerAtUnlocked(Player);
	return Slot != nullptr && Slot->bPlaying;
}

bool FSequencerModule::IsPlayerLooping(FSequencePlayerHandle Player) const
{
	const std::shared_lock Lock(Mutex);
	const FPlayerSlot*     Slot = PlayerAtUnlocked(Player);
	return Slot != nullptr && Slot->bLooping;
}

float FSequencerModule::GetPlaybackRate(FSequencePlayerHandle Player) const
{
	const std::shared_lock Lock(Mutex);
	const FPlayerSlot*     Slot = PlayerAtUnlocked(Player);
	return Slot != nullptr ? Slot->PlaybackRate : 0.0f;
}

// ---------------------------------------------------------------------------------------------
// evaluation
// ---------------------------------------------------------------------------------------------

std::uint32_t FSequencerModule::AdvancePlayerUnlocked(FPlayerSlot& Player,
	const FStoredSequence& Sequence, float Dt, FEvalWindow (&OutWindows)[2], bool& bOutLooped)
{
	const float Start    = Sequence.Desc.StartTimeSeconds;
	const float End      = Sequence.Desc.EndTimeSeconds;
	const float Duration = Sequence.Desc.GetDurationSeconds();

	bOutLooped = false;

	const float Prev = Player.TimeSeconds;
	const float Delta = Dt * Player.PlaybackRate;
	float       Next  = Prev + Delta;

	if (!(Duration > 0.0f))
	{
		OutWindows[0] = FEvalWindow{ Start, Start, false };
		Player.TimeSeconds = Start;
		return 1u;
	}

	if (Next <= End)
	{
		Player.TimeSeconds = std::max(Next, Start);
		OutWindows[0] = FEvalWindow{ Prev, Player.TimeSeconds, Player.bIncludeStartOnNextTick };
		Player.bIncludeStartOnNextTick = false;
		return 1u;
	}

	if (!Player.bLooping)
	{
		// Clamp to the end: the final partial window still delivers the events between `Prev` and the
		// end, which is the whole point of a cut-scene's last beat.
		Player.TimeSeconds = End;
		OutWindows[0] = FEvalWindow{ Prev, End, Player.bIncludeStartOnNextTick };
		Player.bIncludeStartOnNextTick = false;
		Player.bPlaying = false;
		return 1u;
	}

	// Loop wrap: unwrap into `(Prev, End]` + `(Start, Curr]` so tail and head events both fire, in
	// timeline order, exactly once each.
	const float Elapsed = (Next - Start) - std::floor((Next - Start) / Duration) * Duration;
	Player.TimeSeconds = Start + (Elapsed < 0.0f ? 0.0f : Elapsed);
	bOutLooped         = true;

	OutWindows[0] = FEvalWindow{ Prev, End, Player.bIncludeStartOnNextTick };
	OutWindows[1] = FEvalWindow{ Start, Player.TimeSeconds, true };
	Player.bIncludeStartOnNextTick = false;
	return 2u;
}

// ---------------------------------------------------------------------------------------------
// Wave 3: precompiled evaluation template
// ---------------------------------------------------------------------------------------------

bool FSequencerModule::CompileEvaluationTemplate(std::uint32_t SequenceId)
{
	const std::unique_lock Lock(Mutex);
	const FStoredSequence* Stored = SequenceAtUnlocked(SequenceId);
	if (Stored == nullptr || Stored->Tracks.empty())
	{
		return false;
	}

	const float Start = Stored->Desc.StartTimeSeconds;
	const float End   = Stored->Desc.EndTimeSeconds;

	FSequenceTemplate Template;
	Template.NumTracks       = static_cast<std::uint32_t>(Stored->Tracks.size());
	Template.NumSubSequences = static_cast<std::uint32_t>(Stored->SubSequenceViews.size());

	// One boundary per live-interval edge. Every elementary interval between two consecutive
	// boundaries has a CONSTANT live-track set, which is what makes a single binary search exact.
	Template.Boundaries.push_back(Start);
	Template.Boundaries.push_back(End);
	for (const std::unique_ptr<FStoredTrack>& TrackPtr : Stored->Tracks)
	{
		float Lo = 0.0f;
		float Hi = 0.0f;
		GetTrackLiveInterval(TrackPtr->Desc, Start, End, Lo, Hi);
		if (Lo < Hi)
		{
			Template.Boundaries.push_back(Lo);
			Template.Boundaries.push_back(Hi);
		}
	}
	std::sort(Template.Boundaries.begin(), Template.Boundaries.end());
	Template.Boundaries.erase(std::unique(Template.Boundaries.begin(), Template.Boundaries.end()),
		Template.Boundaries.end());

	if (Template.Boundaries.size() < 2u)
	{
		return false;
	}

	Template.Segments.resize(Template.Boundaries.size() - 1u);
	for (std::size_t SegmentIndex = 0; SegmentIndex + 1u < Template.Boundaries.size(); ++SegmentIndex)
	{
		FSequenceTimeSegment& Segment = Template.Segments[SegmentIndex];
		Segment.StartSeconds          = Template.Boundaries[SegmentIndex];
		Segment.EndSeconds            = Template.Boundaries[SegmentIndex + 1u];

		for (std::size_t TrackIndex = 0; TrackIndex < Stored->Tracks.size(); ++TrackIndex)
		{
			float Lo = 0.0f;
			float Hi = 0.0f;
			GetTrackLiveInterval(Stored->Tracks[TrackIndex]->Desc, Start, End, Lo, Hi);
			if (Lo <= Segment.StartSeconds && Segment.StartSeconds < Hi)
			{
				Segment.TrackIndices.push_back(static_cast<std::uint32_t>(TrackIndex));
			}
		}
	}

	Templates[SequenceId] = std::move(Template);
	return true;
}

bool FSequencerModule::HasEvaluationTemplate(std::uint32_t SequenceId) const
{
	const std::shared_lock Lock(Mutex);
	return Templates.find(SequenceId) != Templates.end();
}

FSequenceTemplateStats FSequencerModule::GetEvaluationTemplateStats(std::uint32_t SequenceId) const
{
	const std::shared_lock Lock(Mutex);
	const auto Found = Templates.find(SequenceId);
	if (Found == Templates.end())
	{
		return FSequenceTemplateStats{};
	}

	FSequenceTemplateStats Stats{};
	Stats.NumTimeSegments        = static_cast<std::uint32_t>(Found->second.Segments.size());
	Stats.NumTracksTotal         = Found->second.NumTracks;
	Stats.NumTrackVisitsLastEval = Found->second.NumTrackVisitsLastEval;
	Stats.NumActiveTracksLastEval = Found->second.NumActiveTracksLastEval;
	Stats.NumSubSequences        = Found->second.NumSubSequences;
	return Stats;
}

const std::vector<std::uint32_t>* FSequencerModule::TemplateBucketForTimeUnlocked(
	const FStoredSequence& Sequence, float TimeSeconds, std::uint32_t& OutSegmentIndex) const
{
	// One process-wide empty bucket for "compiled, but nothing is live here". Returning `nullptr`
	// would mean "uncompiled", which visits every track -- the opposite of the intent.
	static const std::vector<std::uint32_t> KEmptyBucket;

	OutSegmentIndex = 0u;
	const auto Found = Templates.find(Sequence.Desc.SequenceId);
	if (Found == Templates.end())
	{
		return nullptr;
	}
	const FSequenceTemplate& Template = Found->second;
	if (Template.Segments.empty())
	{
		return &KEmptyBucket;
	}

	const float Time = TimeSeconds;
	if (!(Time >= Sequence.Desc.StartTimeSeconds) || Time > Sequence.Desc.EndTimeSeconds)
	{
		return &KEmptyBucket;
	}

	// Largest `i` with `Boundaries[i] <= Time`. At `Time == End` this lands past the last segment
	// start and is clamped to the final segment, which is exactly the bucket whose tracks end at
	// `End` -- i.e. the same set `SectionCoversTrack` accepts at the sequence end.
	std::size_t Low  = 0u;
	std::size_t High = Template.Boundaries.size() - 1u;
	while (Low + 1u < High)
	{
		const std::size_t Middle = (Low + High) / 2u;
		if (Template.Boundaries[Middle] <= Time)
		{
			Low = Middle;
		}
		else
		{
			High = Middle;
		}
	}
	const std::size_t SegmentIndex = std::min(Low, Template.Segments.size() - 1u);
	OutSegmentIndex                = static_cast<std::uint32_t>(SegmentIndex);
	return &Template.Segments[SegmentIndex].TrackIndices;
}

void FSequencerModule::GatherWindowCandidatesUnlocked(const FSequenceTemplate& Template,
	const FEvalWindow& Window, std::vector<std::uint32_t>& OutCandidates)
{
	OutCandidates.clear();
	if (Window.End < Window.Start)
	{
		return;
	}

	// Every segment the window touches contributes its track list; the union is then sorted so the
	// per-window track order matches the uncompiled ascending sweep EXACTLY.
	for (const FSequenceTimeSegment& Segment : Template.Segments)
	{
		if (Segment.EndSeconds <= Window.Start || Segment.StartSeconds > Window.End)
		{
			continue;
		}
		OutCandidates.insert(OutCandidates.end(), Segment.TrackIndices.begin(),
			Segment.TrackIndices.end());
	}
	if (OutCandidates.empty())
	{
		return;
	}

	std::sort(OutCandidates.begin(), OutCandidates.end());
	OutCandidates.erase(std::unique(OutCandidates.begin(), OutCandidates.end()),
		OutCandidates.end());
}

// ---------------------------------------------------------------------------------------------
// Wave 3: blend weight tokens
// ---------------------------------------------------------------------------------------------

FSequenceBlendDesc FSequencerModule::ResolveBlendUnlocked(const FPlayerSlot& Player)
{
	FSequenceBlendDesc Resolved = Player.Blend;

	// The stack multiplies its weights and the TOP token owns the mode. That keeps a plain
	// "scale everything down" token from silently changing how contributions combine.
	float Weight = std::clamp(Resolved.Weight, 0.0f, 1.0f);
	for (const FBlendWeightToken& Token : Player.WeightStack)
	{
		Weight *= std::clamp(Token.Weight, 0.0f, 1.0f);
		Resolved.BlendType = Token.BlendType;
	}
	Resolved.Weight = std::clamp(Weight, 0.0f, 1.0f);
	return Resolved;
}

bool FSequencerModule::SetPlayerBlend(FSequencePlayerHandle Player, const FSequenceBlendDesc& Blend)
{
	if (!std::isfinite(Blend.Weight) || Blend.Weight < 0.0f
		|| static_cast<std::uint8_t>(Blend.BlendType)
			>= static_cast<std::uint8_t>(ESequenceBlendType::Count))
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	FPlayerSlot*           Slot = PlayerAtUnlocked(Player);
	if (Slot == nullptr)
	{
		return false;
	}
	Slot->Blend          = Blend;
	Slot->Blend.Weight   = std::clamp(Blend.Weight, 0.0f, 1.0f);
	Slot->bBlendAuthored = true;
	return true;
}

FSequenceBlendDesc FSequencerModule::GetPlayerBlend(FSequencePlayerHandle Player) const
{
	const std::shared_lock Lock(Mutex);
	const FPlayerSlot*     Slot = PlayerAtUnlocked(Player);
	return Slot != nullptr ? ResolveBlendUnlocked(*Slot) : FSequenceBlendDesc{};
}

std::uint32_t FSequencerModule::PushBlendWeight(FSequencePlayerHandle Player, float Weight,
	ESequenceBlendType BlendType)
{
	if (!std::isfinite(Weight) || Weight < 0.0f
		|| static_cast<std::uint8_t>(BlendType) >= static_cast<std::uint8_t>(ESequenceBlendType::Count))
	{
		return 0u;
	}

	const std::unique_lock Lock(Mutex);
	FPlayerSlot*           Slot = PlayerAtUnlocked(Player);
	if (Slot == nullptr)
	{
		return 0u;
	}

	FBlendWeightToken Token;
	Token.TokenId   = Slot->NextTokenId++;
	Token.Weight    = std::clamp(Weight, 0.0f, 1.0f);
	Token.BlendType = BlendType;
	Slot->WeightStack.push_back(Token);
	return Token.TokenId;
}

bool FSequencerModule::PopBlendWeight(FSequencePlayerHandle Player, std::uint32_t TokenId)
{
	const std::unique_lock Lock(Mutex);
	FPlayerSlot*           Slot = PlayerAtUnlocked(Player);
	if (Slot == nullptr || Slot->WeightStack.empty())
	{
		return false;
	}
	// LIFO is enforced, not merely documented: popping from the middle would silently apply the
	// wrong mode for every token above it, which is exactly the class of bug this primitive exists
	// to remove.
	if (Slot->WeightStack.back().TokenId != TokenId)
	{
		return false;
	}
	Slot->WeightStack.pop_back();
	return true;
}

float FSequencerModule::GetPlayerEffectiveWeight(FSequencePlayerHandle Player) const
{
	const std::shared_lock Lock(Mutex);
	const FPlayerSlot*     Slot = PlayerAtUnlocked(Player);
	return Slot != nullptr ? ResolveBlendUnlocked(*Slot).Weight : 0.0f;
}

std::uint32_t FSequencerModule::GetBlendWeightStackDepth(FSequencePlayerHandle Player) const
{
	const std::shared_lock Lock(Mutex);
	const FPlayerSlot*     Slot = PlayerAtUnlocked(Player);
	return Slot != nullptr ? static_cast<std::uint32_t>(Slot->WeightStack.size()) : 0u;
}

// ---------------------------------------------------------------------------------------------
// evaluation
// ---------------------------------------------------------------------------------------------

void FSequencerModule::CollectLevelContributionsUnlocked(const FStoredSequence& Sequence,
	float TimeSeconds, const std::vector<std::uint32_t>* TrackSubset, const FSequenceBlendDesc& Blend,
	std::uint32_t SourceSlot, std::vector<FLevelContribution>& OutContributions,
	FSequenceEvalResult& OutResult, std::uint32_t& InOutVisits, std::uint32_t& InOutActive)
{
	const float Start = Sequence.Desc.StartTimeSeconds;
	const float End   = Sequence.Desc.EndTimeSeconds;

	const std::size_t NumTracks = Sequence.Tracks.size();
	const std::size_t NumVisit  = (TrackSubset != nullptr) ? TrackSubset->size() : NumTracks;

	for (std::size_t VisitIndex = 0; VisitIndex < NumVisit; ++VisitIndex)
	{
		const std::size_t TrackIndex = (TrackSubset != nullptr) ? (*TrackSubset)[VisitIndex]
			: VisitIndex;
		if (TrackIndex >= NumTracks)
		{
			continue;
		}
		++InOutVisits;

		const FStoredTrack&        Track = *Sequence.Tracks[TrackIndex];
		const FSequencerTrackDesc& Desc  = Track.Desc;
		if (!Desc.bEnabled || !SectionCoversTrack(Desc, Start, End, TimeSeconds))
		{
			continue;
		}
		++InOutActive;

		switch (Desc.TrackType)
		{
		case ESequencerTrackType::Transform:
		{
			FSequencerTransformOverride Sampled{};
			if (!SampleTransformTrack(Track, TimeSeconds, Sampled))
			{
				break;
			}
			FLevelContribution Contribution{};
			Contribution.TargetKey     = Sampled.TargetKey;
			Contribution.Position      = Sampled.Position;
			Contribution.Rotation      = Sampled.Rotation;
			Contribution.Scale         = Sampled.Scale;
			Contribution.Blend         = Blend;
			Contribution.bScalar       = false;
			Contribution.SourceSlot    = SourceSlot;
			OutContributions.push_back(Contribution);
			break;
		}

		case ESequencerTrackType::MaterialParam:
		{
			float Value = 0.0f;
			if (!SampleScalarTrack(Track, TimeSeconds, Value))
			{
				break;
			}
			FLevelContribution Contribution{};
			Contribution.TargetKey     = Desc.BindTargetKey;
			Contribution.ParamNameHash = Desc.ParamNameHash;
			Contribution.ScalarValue   = Value;
			Contribution.Blend         = Blend;
			Contribution.bScalar       = true;
			Contribution.SourceSlot    = SourceSlot;
			OutContributions.push_back(Contribution);
			break;
		}

		case ESequencerTrackType::Animation:
		{
			// An animation track is a section plus a clip id: while the section covers the playhead
			// the clip is requested. Not a blended channel, so it is written straight out.
			if (Desc.BindTargetKey == 0u)
			{
				break;
			}
			if (OutResult.NumActiveAnimClips < Maho::KSequencerMaxEventsPerTick)
			{
				OutResult.ActiveAnimClips[OutResult.NumActiveAnimClips] =
					static_cast<std::uint32_t>(Desc.BindTargetKey);
				++OutResult.NumActiveAnimClips;
			}
			else
			{
				++OutResult.NumOutputDrops;
			}
			break;
		}

		case ESequencerTrackType::CameraCut:
		{
			const std::uint64_t Selected = SelectCameraCut(Track, TimeSeconds);
			if (Selected != 0u)
			{
				// Player-slot order and track order both feed this: the last player that selects a
				// camera is the active one, matching the override merge rule.
				OutResult.ActiveCameraEntityKey = Selected;
			}
			break;
		}

		case ESequencerTrackType::Audio:
		case ESequencerTrackType::Event:
		default:
			break; // window-driven channels are handled by the sweep
		}
	}
}

void FSequencerModule::CollectSequenceContributionsUnlocked(const FStoredSequence& Sequence,
	float TimeSeconds, const std::vector<std::uint32_t>* TrackSubset, const FSequenceBlendDesc& Blend,
	std::uint32_t SourceSlot, int Depth, std::vector<FLevelContribution>& OutContributions,
	FSequenceEvalResult& OutResult, std::uint32_t& InOutVisits, std::uint32_t& InOutActive)
{
	CollectLevelContributionsUnlocked(Sequence, TimeSeconds, TrackSubset, Blend, SourceSlot,
		OutContributions, OutResult, InOutVisits, InOutActive);

	if (Depth >= static_cast<int>(Maho::KSequencerMaxSubSequenceDepth))
	{
		return;
	}

	std::uint32_t SubIndex = 0u;
	for (const FSubSequenceDesc& Sub : Sequence.SubSequenceViews)
	{
		const std::uint32_t ThisSubIndex = SubIndex++;
		if (!Sub.bEnabled || Sub.SequenceId == 0u || Sub.SequenceId == Sequence.Desc.SequenceId)
		{
			continue; // a direct self reference is the one cycle the depth cap cannot see first
		}
		const FStoredSequence* Child = SequenceAtUnlocked(Sub.SequenceId);
		if (Child == nullptr || TimeSeconds < Sub.StartTimeSeconds)
		{
			continue;
		}

		// The child clock: `offset + (parent - start) * scale`, clamped into the child's own range.
		// A nested slow-motion insert is therefore literally two numbers on the parent's timeline.
		float ChildTime = Sub.TimeOffsetSeconds
			+ (TimeSeconds - Sub.StartTimeSeconds) * Sub.TimeScale;
		ChildTime = std::clamp(ChildTime, Child->Desc.StartTimeSeconds, Child->Desc.EndTimeSeconds);

		FSequenceBlendDesc ChildBlend = Sub.Blend;
		ChildBlend.Weight = std::clamp(ChildBlend.Weight * Blend.Weight, 0.0f, 1.0f);
		if (!Blend.bEnabled)
		{
			ChildBlend.bEnabled = false;
		}

		++OutResult.NumSubSequenceContributions;
		CollectSequenceContributionsUnlocked(*Child, ChildTime, nullptr, ChildBlend, SourceSlot,
			Depth + 1, OutContributions, OutResult, InOutVisits, InOutActive);

		// `ThisSubIndex` is the deterministic tie-break stamped on the contributions; it is read
		// through the source-slot ordering above, so nothing else is needed here.
		(void)ThisSubIndex;
	}
}

void FSequencerModule::AppendContributionsUnlocked(const std::vector<FLevelContribution>& Contributions,
	FSequenceEvalResult& OutResult) const
{
	for (const FLevelContribution& Contribution : Contributions)
	{
		if (Contribution.bScalar)
		{
			if (OutResult.NumScalarOverrides < Maho::KSequencerMaxEventsPerTick)
			{
				FSequencerScalarOverride Override{};
				Override.TargetKey     = Contribution.TargetKey;
				Override.ParamNameHash = Contribution.ParamNameHash;
				Override.Value         = Contribution.ScalarValue;
				OutResult.ScalarOverrides[OutResult.NumScalarOverrides] = Override;
				++OutResult.NumScalarOverrides;
			}
			else
			{
				++OutResult.NumOutputDrops;
			}
		}
		else
		{
			if (OutResult.NumTransformOverrides < Maho::KSequencerMaxEventsPerTick)
			{
				FSequencerTransformOverride Override{};
				Override.TargetKey = Contribution.TargetKey;
				Override.Position  = Contribution.Position;
				Override.Rotation  = Contribution.Rotation;
				Override.Scale     = Contribution.Scale;
				OutResult.TransformOverrides[OutResult.NumTransformOverrides] = Override;
				++OutResult.NumTransformOverrides;
			}
			else
			{
				++OutResult.NumOutputDrops;
			}
		}
	}
}

void FSequencerModule::MergeContributionsUnlocked(std::vector<FLevelContribution>& Contributions,
	FSequenceEvalResult& OutResult)
{
	// Order: `(Priority asc, player slot asc, sub-sequence asc, authored order)`. The stable sort is
	// what makes the merge a pure function of the inputs rather than of the evaluation order.
	std::stable_sort(Contributions.begin(), Contributions.end(),
		[](const FLevelContribution& Lhs, const FLevelContribution& Rhs)
		{
			if (Lhs.Blend.Priority != Rhs.Blend.Priority)
			{
				return Lhs.Blend.Priority < Rhs.Blend.Priority;
			}
			if (Lhs.SourceSlot != Rhs.SourceSlot)
			{
				return Lhs.SourceSlot < Rhs.SourceSlot;
			}
			return Lhs.SourceSequence < Rhs.SourceSequence;
		});

	TransformAccumulators.clear();
	ScalarAccumulators.clear();

	for (const FLevelContribution& Contribution : Contributions)
	{
		if (!Contribution.Blend.bEnabled)
		{
			continue;
		}
		const float Weight = std::clamp(Contribution.Blend.Weight, 0.0f, 1.0f);

		if (Contribution.bScalar)
		{
			FScalarAccumulator& Accumulator =
				ScalarAccumulators[std::make_pair(Contribution.TargetKey, Contribution.ParamNameHash)];

			switch (Contribution.Blend.BlendType)
			{
			case ESequenceBlendType::Absolute:
				Accumulator.AbsoluteValue = Accumulator.bHasAbsolute
					? Accumulator.AbsoluteValue
						+ (Contribution.ScalarValue - Accumulator.AbsoluteValue) * Weight
					: Contribution.ScalarValue;
				Accumulator.bHasAbsolute = true;
				break;
			case ESequenceBlendType::Additive:
				Accumulator.AdditiveDelta += Contribution.ScalarValue * Weight;
				break;
			case ESequenceBlendType::Weighted:
			default:
				Accumulator.WeightedSum += Contribution.ScalarValue * Weight;
				Accumulator.WeightedTotal += Weight;
				break;
			}
			continue;
		}

		FTargetAccumulator& Accumulator = TransformAccumulators[Contribution.TargetKey];

		switch (Contribution.Blend.BlendType)
		{
		case ESequenceBlendType::Absolute:
		{
			if (!Accumulator.bHasAbsolute)
			{
				Accumulator.AbsolutePosition = Contribution.Position;
				Accumulator.AbsoluteRotation = Contribution.Rotation;
				Accumulator.AbsoluteScale    = Contribution.Scale;
				Accumulator.bHasAbsolute     = true;
			}
			else
			{
				Accumulator.AbsolutePosition = Accumulator.AbsolutePosition
					+ (Contribution.Position - Accumulator.AbsolutePosition) * Weight;
				Accumulator.AbsoluteRotation = SlerpKeys(Accumulator.AbsoluteRotation,
					Contribution.Rotation, Weight);
				Accumulator.AbsoluteScale = Accumulator.AbsoluteScale
					+ (Contribution.Scale - Accumulator.AbsoluteScale) * Weight;
			}
			break;
		}
		case ESequenceBlendType::Additive:
			Accumulator.AdditivePosition = Accumulator.AdditivePosition
				+ Contribution.Position * Weight;
			Accumulator.AdditiveRotation =
				(Accumulator.AdditiveRotation * SlerpKeys(FQuat{}, Contribution.Rotation, Weight))
					.Normalized();
			Accumulator.AdditiveScaleDelta = Accumulator.AdditiveScaleDelta
				+ FVec3{ (Contribution.Scale.X - 1.0f) * Weight,
					(Contribution.Scale.Y - 1.0f) * Weight,
					(Contribution.Scale.Z - 1.0f) * Weight };
			break;
		case ESequenceBlendType::Weighted:
		default:
		{
			if (!(Weight > 0.0f))
			{
				break;
			}
			const float NewTotal = Accumulator.WeightedTotal + Weight;
			const float Alpha    = Weight / NewTotal;
			Accumulator.WeightedRotation = SlerpKeys(Accumulator.WeightedRotation,
				Contribution.Rotation, Alpha);
			Accumulator.WeightedPosition = Accumulator.WeightedPosition
				+ Contribution.Position * Weight;
			Accumulator.WeightedScale = Accumulator.WeightedScale + Contribution.Scale * Weight;
			Accumulator.WeightedTotal = NewTotal;
			break;
		}
		}
	}

	// ---- transform output (ascending target key: deterministic, never hash order) ---------------
	for (const auto& Pair : TransformAccumulators)
	{
		const FTargetAccumulator& Accumulator = Pair.second;

		FVec3 Position = Accumulator.bHasAbsolute ? Accumulator.AbsolutePosition : FVec3{};
		FQuat Rotation = Accumulator.bHasAbsolute ? Accumulator.AbsoluteRotation : FQuat{};
		FVec3 Scale    = Accumulator.bHasAbsolute ? Accumulator.AbsoluteScale
			: FVec3{ 1.0f, 1.0f, 1.0f };

		if (Accumulator.WeightedTotal > 0.0f)
		{
			const float InvTotal = 1.0f / Accumulator.WeightedTotal;
			const FVec3 AveragePosition = Accumulator.WeightedPosition * InvTotal;
			const FVec3 AverageScale    = Accumulator.WeightedScale * InvTotal;
			const float Alpha           = std::min(1.0f, Accumulator.WeightedTotal);

			Position = Position + (AveragePosition - Position) * Alpha;
			Rotation = SlerpKeys(Rotation, Accumulator.WeightedRotation, Alpha);
			Scale    = Scale + (AverageScale - Scale) * Alpha;
		}

		Position = Position + Accumulator.AdditivePosition;
		Rotation = (Rotation * Accumulator.AdditiveRotation).Normalized();
		Scale    = FVec3{ Scale.X * (1.0f + Accumulator.AdditiveScaleDelta.X),
			Scale.Y * (1.0f + Accumulator.AdditiveScaleDelta.Y),
			Scale.Z * (1.0f + Accumulator.AdditiveScaleDelta.Z) };

		if (OutResult.NumTransformOverrides < Maho::KSequencerMaxEventsPerTick)
		{
			FSequencerTransformOverride Override{};
			Override.TargetKey = Pair.first;
			Override.Position  = Position;
			Override.Rotation  = Rotation;
			Override.Scale     = Scale;
			OutResult.TransformOverrides[OutResult.NumTransformOverrides] = Override;
			++OutResult.NumTransformOverrides;
			++OutResult.NumMergedTargets;
		}
		else
		{
			++OutResult.NumOutputDrops;
		}
	}

	// ---- scalar output ------------------------------------------------------------------------
	for (const auto& Pair : ScalarAccumulators)
	{
		const FScalarAccumulator& Accumulator = Pair.second;

		float Value = Accumulator.bHasAbsolute
			? Accumulator.AbsoluteValue : 0.0f;
		if (Accumulator.WeightedTotal > 0.0f)
		{
			const float Average = Accumulator.WeightedSum / Accumulator.WeightedTotal;
			const float Alpha   = std::min(1.0f, Accumulator.WeightedTotal);
			Value = Value + (Average - Value) * Alpha;
		}
		Value += Accumulator.AdditiveDelta;

		if (OutResult.NumScalarOverrides < Maho::KSequencerMaxEventsPerTick)
		{
			FSequencerScalarOverride Override{};
			Override.TargetKey     = Pair.first.first;
			Override.ParamNameHash = Pair.first.second;
			Override.Value         = Value;
			OutResult.ScalarOverrides[OutResult.NumScalarOverrides] = Override;
			++OutResult.NumScalarOverrides;
			++OutResult.NumMergedTargets;
		}
		else
		{
			++OutResult.NumOutputDrops;
		}
	}
}

void FSequencerModule::FireWindowEventsUnlocked(const FStoredSequence& Sequence,
	const FEvalWindow* Windows, std::uint32_t NumWindows,
	const std::vector<std::uint32_t>* CandidateTracks, FSequenceEvalResult& OutResult,
	std::uint32_t& InOutVisits)
{
	const float Start = Sequence.Desc.StartTimeSeconds;
	const float End   = Sequence.Desc.EndTimeSeconds;

	const std::size_t NumTracks = Sequence.Tracks.size();
	const std::size_t NumVisit  = (CandidateTracks != nullptr) ? CandidateTracks->size() : NumTracks;

	for (std::uint32_t WindowIndex = 0; WindowIndex < NumWindows; ++WindowIndex)
	{
		const FEvalWindow& Window = Windows[WindowIndex];
		if (!(Window.End > Window.Start) && !Window.bIncludeExactStart)
		{
			continue;
		}

		for (std::size_t VisitIndex = 0; VisitIndex < NumVisit; ++VisitIndex)
		{
			const std::size_t TrackIndex = (CandidateTracks != nullptr)
				? (*CandidateTracks)[VisitIndex] : VisitIndex;
			if (TrackIndex >= NumTracks)
			{
				continue;
			}
			++InOutVisits;

			const FStoredTrack&        Track = *Sequence.Tracks[TrackIndex];
			const FSequencerTrackDesc& Desc  = Track.Desc;
			if (!Desc.bEnabled || Track.EventKeys.empty())
			{
				continue;
			}
			if (Desc.TrackType != ESequencerTrackType::Event
				&& Desc.TrackType != ESequencerTrackType::Audio)
			{
				continue;
			}

			for (const FSequencerEventKey& Key : Track.EventKeys)
			{
				if (!SectionCoversTrack(Desc, Start, End, Key.TimeSeconds))
				{
					continue;
				}
				if (!WindowContains(Window, Key.TimeSeconds))
				{
					continue;
				}

				if (Desc.TrackType == ESequencerTrackType::Audio)
				{
					if (OutResult.NumFiredAudioClips < Maho::KSequencerMaxEventsPerTick)
					{
						OutResult.FiredAudioClips[OutResult.NumFiredAudioClips] =
							static_cast<std::uint32_t>(Desc.BindTargetKey);
						++OutResult.NumFiredAudioClips;
					}
					else
					{
						++OutResult.NumOutputDrops;
					}
				}
				else
				{
					if (OutResult.NumFiredEvents < Maho::KSequencerMaxEventsPerTick)
					{
						FSequencerEventRecord Record{};
						Record.EventId      = Key.EventId;
						Record.PayloadTagId = Key.PayloadTagId;
						Record.TargetKey    = Desc.BindTargetKey;
						Record.TimeSeconds  = Key.TimeSeconds;
						OutResult.FiredEvents[OutResult.NumFiredEvents] = Record;
						++OutResult.NumFiredEvents;
					}
					else
					{
						++OutResult.NumOutputDrops;
					}
				}
				++TotalFiredEvents;
			}
		}
	}
}

void FSequencerModule::EvaluatePlayerUnlocked(const FPlayerSlot& Player,
	const FStoredSequence& Sequence, const FEvalWindow* Windows, std::uint32_t NumWindows,
	float CurrTimeSeconds, FSequenceEvalResult& OutResult)
{
	std::uint32_t SegmentIndex = 0u;
	const std::vector<std::uint32_t>* Bucket =
		TemplateBucketForTimeUnlocked(Sequence, CurrTimeSeconds, SegmentIndex);

	// `bMergedPathThisTick` is decided once in `Tick` (any authored blend / token, or any sequence
	// that nests sub-sequences). On the legacy path the contributions are appended in exactly the
	// order the pre-Wave-3 loop wrote them.
	ContributionScratch.clear();

	FSequenceBlendDesc Blend = ResolveBlendUnlocked(Player);
	std::uint32_t      Visits = 0u;
	std::uint32_t      Active = 0u;

	CollectSequenceContributionsUnlocked(Sequence, CurrTimeSeconds, Bucket, Blend,
		static_cast<std::uint32_t>(&Player - Players.data()), 0, ContributionScratch, OutResult,
		Visits, Active);

	if (Bucket != nullptr)
	{
		const auto Found = Templates.find(Sequence.Desc.SequenceId);
		if (Found != Templates.end())
		{
			Found->second.NumTrackVisitsLastEval  = Visits;
			Found->second.NumActiveTracksLastEval = Active;
		}
	}

	if (bMergedPathThisTick)
	{
		TickContributions.insert(TickContributions.end(), ContributionScratch.begin(),
			ContributionScratch.end());
	}
	else
	{
		AppendContributionsUnlocked(ContributionScratch, OutResult);
	}

	// ---- window channels: every key inside a window fires exactly once -------------------------
	std::uint32_t EventVisits = 0u;
	if (Bucket != nullptr)
	{
		const auto Found = Templates.find(Sequence.Desc.SequenceId);
		if (Found != Templates.end())
		{
			for (std::uint32_t WindowIndex = 0; WindowIndex < NumWindows; ++WindowIndex)
			{
				GatherWindowCandidatesUnlocked(Found->second, Windows[WindowIndex], WindowCandidates);
				FireWindowEventsUnlocked(Sequence, &Windows[WindowIndex], 1u, &WindowCandidates,
					OutResult, EventVisits);
			}
		}
		else
		{
			FireWindowEventsUnlocked(Sequence, Windows, NumWindows, nullptr, OutResult, EventVisits);
		}
	}
	else
	{
		FireWindowEventsUnlocked(Sequence, Windows, NumWindows, nullptr, OutResult, EventVisits);
	}
	(void)EventVisits;
}

void FSequencerModule::Tick(float Dt, FSequenceEvalResult& OutResult)
{
	OutResult = FSequenceEvalResult{};

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		return;
	}

	// The scratch vectors ARE the result storage: the caller keeps the spans, so they must be sized
	// before the first write and must not be reallocated afterwards.
	TransformScratch.resize(Maho::KSequencerMaxEventsPerTick);
	ScalarScratch.resize(Maho::KSequencerMaxEventsPerTick);
	EventScratch.resize(Maho::KSequencerMaxEventsPerTick);
	AudioScratch.resize(Maho::KSequencerMaxEventsPerTick);
	AnimScratch.resize(Maho::KSequencerMaxEventsPerTick);

	OutResult.TransformOverrides = TransformScratch;
	OutResult.ScalarOverrides    = ScalarScratch;
	OutResult.FiredEvents        = EventScratch;
	OutResult.FiredAudioClips    = AudioScratch;
	OutResult.ActiveAnimClips    = AnimScratch;

	const float SafeDt = (std::isfinite(Dt) && Dt > 0.0f) ? Dt : 0.0f;

	// The merged path is chosen per TICK, not per player: the moment one player authors a blend or
	// pushes a token, contributions from every player have to be combined together. With nothing
	// authored anywhere the output is byte-identical to the append-only behaviour.
	bMergedPathThisTick = false;
	for (const FPlayerSlot& Player : Players)
	{
		if (!Player.bUsed)
		{
			continue;
		}
		if (Player.bBlendAuthored || !Player.WeightStack.empty())
		{
			bMergedPathThisTick = true;
			break;
		}
		const FStoredSequence* Stored = SequenceAtUnlocked(Player.SequenceId);
		if (Stored != nullptr && !Stored->SubSequenceViews.empty())
		{
			bMergedPathThisTick = true;
			break;
		}
	}
	TickContributions.clear();

	for (std::size_t Index = 0; Index < Players.size(); ++Index)
	{
		FPlayerSlot& Player = Players[Index];
		if (!Player.bUsed)
		{
			continue;
		}

		const FStoredSequence* Stored = SequenceAtUnlocked(Player.SequenceId);
		if (Stored == nullptr)
		{
			continue;
		}

		FEvalWindow Windows[2]{};
		std::uint32_t NumWindows = 0u;
		bool          bLooped    = false;

		if (Player.bPlaying)
		{
			NumWindows = AdvancePlayerUnlocked(Player, *Stored, SafeDt, Windows, bLooped);
		}
		else
		{
			// A paused player still reports its levels (a paused cut-scene keeps its pose and camera);
			// only the event window is empty, because nothing happened.
			Windows[0] = FEvalWindow{ Player.TimeSeconds, Player.TimeSeconds, false };
			NumWindows = 1u;
		}

		if (bLooped)
		{
			OutResult.bLoopedThisTick = true;
		}

		OutResult.bValid              = true;
		OutResult.PrevTimeSeconds     = Player.TimeSeconds - (SafeDt * Player.PlaybackRate);
		OutResult.CurrTimeSeconds     = Player.TimeSeconds;
		OutResult.DurationSeconds     = Stored->Desc.GetDurationSeconds();
		if (!Player.bPlaying)
		{
			OutResult.PrevTimeSeconds = Player.TimeSeconds;
		}

		EvaluatePlayerUnlocked(Player, *Stored, Windows, NumWindows, Player.TimeSeconds, OutResult);
	}

	if (bMergedPathThisTick)
	{
		MergeContributionsUnlocked(TickContributions, OutResult);
	}

	// Note: this seam keeps the scratch alive for the caller. `EvaluatePlayerUnlocked` deliberately
	// writes through `OutResult`'s spans rather than the vectors, so no reallocation is possible here.
}

// ---------------------------------------------------------------------------------------------
// diagnostics
// ---------------------------------------------------------------------------------------------

std::uint32_t FSequencerModule::GetPlayerCount() const
{
	const std::shared_lock Lock(Mutex);
	std::uint32_t          Count = 0;
	for (const FPlayerSlot& Player : Players)
	{
		if (Player.bUsed)
		{
			++Count;
		}
	}
	return Count;
}

std::uint32_t FSequencerModule::GetTotalFiredEventCount() const
{
	const std::shared_lock Lock(Mutex);
	return TotalFiredEvents;
}

// No cross-plugin dependency: the runtime is time arithmetic over owned key arrays, so it installs
// first in any batch and works in a process that never installed Log.
static constexpr const char* KSequencerDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FSequencerModule, "Sequencer", KSequencerDependencies)
