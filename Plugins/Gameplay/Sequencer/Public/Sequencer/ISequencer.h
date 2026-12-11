/// @file
/// @brief Maho Sequencer: a declarative multi-track cut-scene timeline runtime behind the anonymous
///        `ISequencerService`.
///
/// **Not an editor and not a graph.** A sequence is a flat array of tracks, a track is a flat array of
/// time-stamped keys, and evaluation is one sweep per track at one time value. There is no evaluator
/// stack, no bytecode and no user script, which is what makes the frame window semantics below
/// provable rather than hopeful.
///
/// The two properties everything else is built on:
///   1. **Levels are sampled at the current time; events are fired over a window.**
///      A transform that sits at t = 1.25 s is simply read at the current time. An audio cue or a
///      gameplay event is not a "level" -- it happens once, somewhere between the previous frame and
///      this one, so it fires over the **half-open window `(Prev, Curr]`**: the open start is what
///      guarantees an event on a frame boundary fires exactly once and never twice, no matter how the
///      frame times land. Exactly one exception exists, and it is a narrow one: the first `Tick` after
///      `Play`, and the head window of every loop wrap, also admit a key whose time is **exactly** the
///      window start -- so a cue authored at t = 0 is delivered once per pass instead of never. No key
///      strictly before the window start is ever admitted, so the exception cannot double-fire.
///   2. **A loop wrap is unwrapped, never clamped.** When the clock crosses the end of the sequence,
///      the window is split into `(Prev, Duration]` and `(Start, Curr]`, so an event in the tail and
///      an event in the head both fire on the wrap frame -- in that order, exactly once each.
///
/// Every classification enum and field ends in `Type`.
///
/// **Wave 3 additions** (all appended to the interface):
///   - `CompileEvaluationTemplate` sorts every track's live interval into ONE boundary array and
///     records, per elementary interval, the exact tracks live there. A frame then costs
///     `O(active tracks)` instead of `O(total tracks)`, while producing byte-identical output to the
///     uncompiled path (the same per-track sampling functions run, only the visit set narrows);
///   - `ESequenceBlendType` + the per-player blend descriptor combine multiple players on ONE target:
///     `Absolute` overwrites, `Additive` layers a delta, `Weighted` cross-fades, all resolved in
///     `(Priority asc, player slot asc)` order;
///   - the weight-token stack (`PushBlendWeight` / `PopBlendWeight`) is LIFO and MULTIPLIES the
///     player's own weight, so a slow-motion pass or a focus-loss mute is pushed and popped without
///     anyone having to remember the previous value;
///   - `FSubSequenceDesc` nests a child sequence inside the parent timeline through
///     `ChildTime = offset + (parentTime - start) * timeScale`, clamped into the child's own range.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cmath>
#include <cstdint>
#include <span>
#include <type_traits>

namespace Maho
{

/// @brief Bounds: a sequence larger than this is rejected at registration, not on the first frame.
inline constexpr std::uint32_t KSequencerMaxTracks      = 256u;
inline constexpr std::uint32_t KSequencerMaxKeysPerTrack = 16384u;
inline constexpr std::uint32_t KSequencerMaxPlayers     = 128u;
/// @brief Cap on the per-frame exported lists; the excess is counted, never silently dropped.
inline constexpr std::uint32_t KSequencerMaxEventsPerTick = 1024u;
/// @brief Cap on the nested sub-sequences of one sequence.
inline constexpr std::uint32_t KSequencerMaxSubSequences = 16u;
/// @brief Cap on how deep sub-sequence nesting may go (a cycle is rejected at registration).
inline constexpr std::uint32_t KSequencerMaxSubSequenceDepth = 4u;

// =============================================================================================
// 1. Track and interpolation classification
// =============================================================================================

/// @brief What a track drives.
enum class ESequencerTrackType : std::uint8_t
{
	Transform     = 0, ///< position / rotation / scale on one target
	Animation     = 1, ///< activates an animation clip while the track's section covers the time
	CameraCut     = 2, ///< switches the active camera at a key time
	MaterialParam = 3, ///< a named scalar parameter on one target
	Audio         = 4, ///< fires a clip id at each key time
	Event         = 5, ///< fires a gameplay event at each key time
	Count         = 6,
};

/// @brief How a pair of keys is joined.
enum class ESequencerInterpType : std::uint8_t
{
	Step   = 0, ///< hold the left key's value until the right key's time
	Linear = 1, ///< straight lerp (slerp for rotation)
	Cubic  = 2, ///< Catmull-Rom through the four neighbouring keys
};

// =============================================================================================
// 1b. Blend classification (Wave 3: the weight-token stack and sub-sequence nesting)
// =============================================================================================

/// @brief How one player's (or one sub-sequence's) contribution combines with what came before.
///
/// The three modes are the three things a cut-scene actually needs, and nothing else:
///   - `Absolute` overwrites: `value = lerp(value, authored, weight)`. Weight 1 is "this wins",
///     which is the pre-Wave-3 last-writer-wins behaviour.
///   - `Additive` layers a DELTA on top: position adds, rotation post-multiplies a slerped identity,
///     scale multiplies around 1. This is what a procedural lean/shake/recoil layer uses.
///   - `Weighted` cross-fades: contributions form a weighted average, and the result is blended into
///     the absolute base by `min(1, totalWeight)`. This is what two locomotion sources use.
enum class ESequenceBlendType : std::uint8_t
{
	Absolute = 0,
	Additive = 1,
	Weighted = 2,
	Count    = 3,
};

/// @brief One player's blend contribution: mode, weight and priority.
struct FSequenceBlendDesc
{
	ESequenceBlendType BlendType = ESequenceBlendType::Absolute;

	/// @brief `[0, 1]`; a value outside the range is clamped when it is applied.
	float Weight = 1.0f;

	/// @brief Higher priority applies LATER (so it wins an `Absolute` conflict). Ties are resolved
	///        by player slot order, exactly like the pre-Wave-3 merge rule.
	std::uint32_t Priority = 0;

	/// @brief `false` makes the player contribute nothing at all (its clock still advances).
	bool bEnabled = true;
};

/// @brief One nested sub-sequence: a child sequence evaluated inside the parent's timeline.
///
/// The child is driven by its OWN clock, derived from the parent's:
///     `ChildTime = TimeOffsetSeconds + (ParentTime - StartTimeSeconds) * TimeScale`
/// clamped to the child's `[StartTimeSeconds, EndTimeSeconds]`. That one line is the whole nesting
/// feature: a slow-motion insert or a reversed-offset reaction shot is a pair of numbers, not a
/// second evaluator.
struct FSubSequenceDesc
{
	/// @brief The registered sequence this entry plays.
	std::uint32_t SequenceId = 0;

	/// @brief Parent-space time at which the child starts (before it, the child contributes nothing).
	float StartTimeSeconds = 0.0f;

	/// @brief Child seconds per parent second. Must be finite and positive.
	float TimeScale = 1.0f;

	/// @brief Offset into the child's own timeline.
	float TimeOffsetSeconds = 0.0f;

	/// @brief Blend contribution of the child's level channels.
	FSequenceBlendDesc Blend{};

	/// @brief `false` skips this entry without unregistering it.
	bool bEnabled = true;
};

/// @brief Compile-time telemetry of one sequence's evaluation template.
struct FSequenceTemplateStats
{
	/// @brief How many elementary time segments the boundary table holds.
	std::uint32_t NumTimeSegments = 0;
	/// @brief How many level tracks the sequence owns.
	std::uint32_t NumTracksTotal = 0;
	/// @brief How many tracks the LAST evaluation actually visited (`O(active)`, not `O(total)`).
	std::uint32_t NumTrackVisitsLastEval = 0;
	/// @brief How many tracks were live at the last evaluated time.
	std::uint32_t NumActiveTracksLastEval = 0;
	/// @brief How many sub-sequences the sequence nests.
	std::uint32_t NumSubSequences = 0;
};

// =============================================================================================
// 2. Keys
// =============================================================================================

/// @brief One transform key. `Interp` describes the segment that STARTS at this key.
struct FSequencerTransformKey
{
	float  TimeSeconds = 0.0f;
	FVec3  Position{ 0.0f, 0.0f, 0.0f };
	FQuat  Rotation{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3  Scale{ 1.0f, 1.0f, 1.0f };
	ESequencerInterpType InterpType = ESequencerInterpType::Linear;
};

/// @brief One scalar key (a material parameter, a light intensity, an FOV, ...).
struct FSequencerScalarKey
{
	float  TimeSeconds = 0.0f;
	float  Value       = 0.0f;
	ESequencerInterpType InterpType = ESequencerInterpType::Linear;
};

/// @brief One instantaneous event. Fired while the window covers `TimeSeconds`.
struct FSequencerEventKey
{
	float         TimeSeconds = 0.0f;
	std::uint32_t EventId     = 0;
	std::uint32_t PayloadTagId = 0;
};

/// @brief One camera cut. The active camera is the last key at or before the current time.
struct FSequencerCameraCutKey
{
	float         TimeSeconds     = 0.0f;
	std::uint64_t CameraEntityKey = 0;
};

// =============================================================================================
// 3. Track and sequence description
// =============================================================================================

/// @brief One track. Exactly one key array is used, chosen by `TrackType`:
///
/// | TrackType       | Keys read         | BindTargetKey          | ParamNameHash    |
/// |-----------------|-------------------|------------------------|------------------|
/// | `Transform`     | `TransformKeys`   | entity to drive        | -                |
/// | `Animation`     | none (section)    | animation clip id      | -                |
/// | `CameraCut`     | `CameraKeys`      | -                      | -                |
/// | `MaterialParam` | `ScalarKeys`      | entity to drive        | parameter name   |
/// | `Audio`         | `EventKeys`       | audio clip id fired    | -                |
/// | `Event`         | `EventKeys`       | gameplay target key    | -                |
///
/// `SectionStartSeconds` / `SectionEndSeconds` bound where the track is live; an empty (or inverted)
/// section means "the whole sequence". This is the only place a timeline section exists, and it is
/// what lets an `Animation` track be nothing but a window plus a clip id.
struct FSequencerTrackDesc
{
	std::uint32_t        TrackId   = 0;
	ESequencerTrackType  TrackType = ESequencerTrackType::Transform;
	std::uint64_t        BindTargetKey = 0;
	std::uint32_t        ParamNameHash = 0;
	bool                 bEnabled  = true;

	float SectionStartSeconds = 0.0f;
	float SectionEndSeconds   = 0.0f;

	std::span<const FSequencerTransformKey> TransformKeys{};
	std::span<const FSequencerScalarKey>    ScalarKeys{};
	std::span<const FSequencerEventKey>     EventKeys{};
	std::span<const FSequencerCameraCutKey> CameraKeys{};
};

/// @brief A whole sequence asset. Times are relative to `StartTimeSeconds` and every key time must lie
///        inside `[StartTimeSeconds, EndTimeSeconds]`; the runtime clocks in that same space.
struct FSequenceAssetDesc
{
	std::uint32_t SequenceId       = 0;
	float         StartTimeSeconds = 0.0f;
	float         EndTimeSeconds   = 10.0f;
	std::span<const FSequencerTrackDesc> Tracks{};

	/// @brief Nested child sequences, evaluated inside this one's timeline (level channels only).
	///
	/// A child contributes TRANSFORM and MATERIAL PARAMETER channels; it does not fire events and
	/// does not switch cameras. That restriction is deliberate: an event window is a half-open
	/// interval on ONE clock, and re-deriving it through a scaled child clock would make "fired
	/// exactly once" impossible to state, let alone prove.
	std::span<const FSubSequenceDesc> SubSequences{};

	[[nodiscard]] float GetDurationSeconds() const noexcept
	{
		return EndTimeSeconds - StartTimeSeconds;
	}

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (!(EndTimeSeconds > StartTimeSeconds) || !std::isfinite(StartTimeSeconds)
			|| !std::isfinite(EndTimeSeconds))
		{
			return false;
		}
		if (Tracks.empty() || Tracks.size() > KSequencerMaxTracks)
		{
			return false;
		}
		if (SubSequences.size() > KSequencerMaxSubSequences)
		{
			return false;
		}
		for (const FSubSequenceDesc& Sub : SubSequences)
		{
			if (Sub.SequenceId == 0u || !std::isfinite(Sub.StartTimeSeconds)
				|| !std::isfinite(Sub.TimeScale) || !(Sub.TimeScale > 0.0f)
				|| !std::isfinite(Sub.TimeOffsetSeconds) || !std::isfinite(Sub.Blend.Weight)
				|| static_cast<std::uint8_t>(Sub.Blend.BlendType)
					>= static_cast<std::uint8_t>(ESequenceBlendType::Count))
			{
				return false;
			}
		}
		for (const FSequencerTrackDesc& Track : Tracks)
		{
			if (static_cast<std::uint8_t>(Track.TrackType)
				>= static_cast<std::uint8_t>(ESequencerTrackType::Count))
			{
				return false;
			}
			const std::size_t KeyCount = Track.TransformKeys.size() + Track.ScalarKeys.size()
				+ Track.EventKeys.size() + Track.CameraKeys.size();
			if (KeyCount > KSequencerMaxKeysPerTrack)
			{
				return false;
			}
			// Keys must be time-sorted: sampling is a binary search and event firing a single sweep,
			// both of which silently mis-behave on an unsorted array.
			for (std::size_t Index = 1; Index < Track.TransformKeys.size(); ++Index)
			{
				if (Track.TransformKeys[Index].TimeSeconds
					< Track.TransformKeys[Index - 1u].TimeSeconds)
				{
					return false;
				}
			}
			for (std::size_t Index = 1; Index < Track.ScalarKeys.size(); ++Index)
			{
				if (Track.ScalarKeys[Index].TimeSeconds < Track.ScalarKeys[Index - 1u].TimeSeconds)
				{
					return false;
				}
			}
			for (std::size_t Index = 1; Index < Track.EventKeys.size(); ++Index)
			{
				if (Track.EventKeys[Index].TimeSeconds < Track.EventKeys[Index - 1u].TimeSeconds)
				{
					return false;
				}
			}
			for (std::size_t Index = 1; Index < Track.CameraKeys.size(); ++Index)
			{
				if (Track.CameraKeys[Index].TimeSeconds < Track.CameraKeys[Index - 1u].TimeSeconds)
				{
					return false;
				}
			}
		}
		return true;
	}
};

// =============================================================================================
// 4. Players and evaluation output
// =============================================================================================

/// @brief 8-byte generational handle to one sequence player.
struct FSequencePlayerHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0u && Generation != 0u; }
	[[nodiscard]] constexpr bool operator==(const FSequencePlayerHandle&) const noexcept = default;
};

/// @brief A transform a track wants written onto its target this frame.
struct FSequencerTransformOverride
{
	std::uint64_t TargetKey = 0;
	FVec3         Position{ 0.0f, 0.0f, 0.0f };
	FQuat         Rotation{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3         Scale{ 1.0f, 1.0f, 1.0f };
};

/// @brief A scalar a track wants written onto its target this frame.
struct FSequencerScalarOverride
{
	std::uint64_t TargetKey     = 0;
	std::uint32_t ParamNameHash = 0;
	float         Value         = 0.0f;
};

/// @brief One fired event, flattened with the track it came from.
struct FSequencerEventRecord
{
	std::uint32_t EventId      = 0;
	std::uint32_t PayloadTagId = 0;
	std::uint64_t TargetKey    = 0;
	float         TimeSeconds  = 0.0f;
};

/// @brief Everything one `Tick` produced.
///
/// Every list is borrowed storage owned by the service and stays valid until the next `Tick`. The
/// `Num*` fields are authoritative: a consumer that only needs counts never touches the spans.
struct FSequenceEvalResult
{
	bool  bValid     = false;
	bool  bLoopedThisTick = false;
	float PrevTimeSeconds = 0.0f;
	float CurrTimeSeconds = 0.0f;
	float DurationSeconds = 0.0f;

	/// @brief The camera the cut track selected, or 0 when the sequence does not switch cameras.
	std::uint64_t ActiveCameraEntityKey = 0;

	std::span<FSequencerTransformOverride> TransformOverrides{};
	std::uint32_t                          NumTransformOverrides = 0;

	std::span<FSequencerScalarOverride> ScalarOverrides{};
	std::uint32_t                       NumScalarOverrides = 0;

	std::span<FSequencerEventRecord> FiredEvents{};
	std::uint32_t                    NumFiredEvents = 0;

	/// @brief Audio clip ids fired this tick (the `BindTargetKey` of each triggered Audio track key).
	std::span<std::uint32_t> FiredAudioClips{};
	std::uint32_t            NumFiredAudioClips = 0;

	/// @brief Animation clip ids whose section covers the current time.
	std::span<std::uint32_t> ActiveAnimClips{};
	std::uint32_t            NumActiveAnimClips = 0;

	/// @brief Tracks that fired but did not fit in a list (bounded output, never silently truncated).
	std::uint32_t NumOutputDrops = 0;

	/// @brief How many targets the MERGED path combined this tick (`0` on the legacy append path).
	std::uint32_t NumMergedTargets = 0;

	/// @brief How many sub-sequences contributed this tick.
	std::uint32_t NumSubSequenceContributions = 0;
};

// =============================================================================================
// 5. The service
// =============================================================================================

/// @brief The sequencer service (implemented by the anonymous `Sequencer.dll`).
class ISequencerService
{
public:
	virtual ~ISequencerService() = default;

	// -- Lifecycle -------------------------------------------------------------------------------
	virtual bool Startup()  = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsStarted() const noexcept = 0;

	// -- Sequence registry -----------------------------------------------------------------------
	virtual bool RegisterSequence(const FSequenceAssetDesc& Desc) = 0;
	virtual bool UnregisterSequence(std::uint32_t SequenceId) = 0;
	[[nodiscard]] virtual bool HasSequence(std::uint32_t SequenceId) const = 0;
	[[nodiscard]] virtual std::uint32_t GetSequenceCount() const = 0;

	// -- Players ---------------------------------------------------------------------------------
	/// @brief Creates a player positioned at the sequence start, paused.
	virtual FSequencePlayerHandle CreatePlayer(std::uint32_t SequenceId) = 0;
	virtual bool DestroyPlayer(FSequencePlayerHandle Player) = 0;

	virtual bool Play(FSequencePlayerHandle Player) = 0;
	virtual bool Pause(FSequencePlayerHandle Player) = 0;
	/// @brief Stops and rewinds to the sequence start (the next `Play` restarts from there).
	virtual bool Stop(FSequencePlayerHandle Player) = 0;
	/// @brief Jumps to an absolute time. A scrub is a jump, so it fires no events.
	virtual bool ScrubTo(FSequencePlayerHandle Player, float TimeSeconds) = 0;
	virtual bool SetLooping(FSequencePlayerHandle Player, bool bLooping) = 0;
	/// @brief Sets the playback speed. Must be finite and non-negative (`0` freezes the clock).
	virtual bool SetPlaybackRate(FSequencePlayerHandle Player, float PlaybackRate) = 0;

	[[nodiscard]] virtual float GetPlayerTime(FSequencePlayerHandle Player) const = 0;
	[[nodiscard]] virtual bool IsPlayerPlaying(FSequencePlayerHandle Player) const = 0;
	[[nodiscard]] virtual bool IsPlayerLooping(FSequencePlayerHandle Player) const = 0;
	[[nodiscard]] virtual float GetPlaybackRate(FSequencePlayerHandle Player) const = 0;

	// -- Evaluation ------------------------------------------------------------------------------
	/// @brief Advances every playing player by `Dt` and writes the merged result.
	///
	/// Merging order is player slot order (ascending), so two players that drive the same target apply
	/// in a deterministic order and the last writer wins -- never hash order.
	///
	/// As soon as at least one live player has an authored blend (`SetPlayerBlend`) or a non-empty
	/// weight-token stack, the tick switches to the MERGED path: contributions are accumulated per
	/// target in `(Priority asc, player slot asc)` order and combined by `ESequenceBlendType`. With no
	/// authored blend anywhere the output is byte-identical to the historical append-only behaviour.
	virtual void Tick(float Dt, FSequenceEvalResult& OutResult) = 0;

	// -- Diagnostics -----------------------------------------------------------------------------
	[[nodiscard]] virtual std::uint32_t GetPlayerCount() const = 0;
	[[nodiscard]] virtual std::uint32_t GetTotalFiredEventCount() const = 0;
	virtual void Clear() = 0;

	// =============================================================================================
	// Wave 3 additions. Appended AFTER every pre-existing slot: the vtable prefix is frozen, so a
	// consumer compiled against the Wave 0 header keeps working against this module unchanged.
	// =============================================================================================

	// -- Precompiled evaluation template ---------------------------------------------------------
	/// @brief Compiles (or recompiles) `SequenceId`'s time-segment index.
	///
	/// The template sorts every track's live interval `[Lo, Hi)` into ONE boundary array and records,
	/// for each elementary interval between two consecutive boundaries, the exact list of tracks that
	/// are live there. Evaluation then binary-searches the interval containing the playhead and
	/// touches only that list -- `O(active tracks)`, not `O(total tracks)` -- and the event sweep only
	/// visits the intervals a window overlaps.
	///
	/// The answer is identical to the uncompiled path BY CONSTRUCTION (the same per-track sampling
	/// functions run, only the set of tracks visited is narrowed), which is what the acceptance suite
	/// asserts with a byte comparison.
	/// @return `false` for an unknown sequence or a sequence with no tracks.
	virtual bool CompileEvaluationTemplate(std::uint32_t SequenceId) = 0;

	/// @brief Whether `SequenceId` has a live compiled template.
	[[nodiscard]] virtual bool HasEvaluationTemplate(std::uint32_t SequenceId) const = 0;

	/// @brief Segment/track-visit telemetry of one compiled template.
	[[nodiscard]] virtual FSequenceTemplateStats GetEvaluationTemplateStats(
		std::uint32_t SequenceId) const = 0;

	// -- Blend weight tokens + per-player blend ---------------------------------------------------
	/// @brief Sets one player's blend mode, weight and priority.
	/// @return `false` for an invalid player, a non-finite/negative weight or an out-of-range mode.
	virtual bool SetPlayerBlend(FSequencePlayerHandle Player, const FSequenceBlendDesc& Blend) = 0;
	[[nodiscard]] virtual FSequenceBlendDesc GetPlayerBlend(FSequencePlayerHandle Player) const = 0;

	/// @brief Pushes one weight token onto the player's stack and returns its id (`0` = refused).
	///
	/// The stack is LIFO and multiplies: the player's effective weight is
	/// `ownWeight * product(every token weight)`, and the effective blend mode is the TOP token's
	/// mode (a token that only scales weight reuses the player's own mode). A token stack is the
	/// expressive primitive a layered cut-scene needs: a slow-motion pass pushes 0.5, a UI focus loss
	/// pushes 0, and both are popped in reverse order without the caller having to remember what the
	/// previous weight was.
	virtual std::uint32_t PushBlendWeight(FSequencePlayerHandle Player, float Weight,
		ESequenceBlendType BlendType) = 0;

	/// @brief Pops the token `TokenId` -- which MUST be the top of the stack.
	/// @return `false` when the id is not the current top (stack discipline is enforced, not implied).
	virtual bool PopBlendWeight(FSequencePlayerHandle Player, std::uint32_t TokenId) = 0;

	/// @brief `ownWeight * product(token weights)`, clamped to `[0, 1]` (`0` for an invalid player).
	[[nodiscard]] virtual float GetPlayerEffectiveWeight(FSequencePlayerHandle Player) const = 0;

	/// @brief How many tokens the player's stack currently holds.
	[[nodiscard]] virtual std::uint32_t GetBlendWeightStackDepth(FSequencePlayerHandle Player) const = 0;
};

/// @brief Anonymous cross-DLL lookup; `nullptr` when the plugin is not installed.
[[nodiscard]] inline ISequencerService* GetSequencerService() noexcept
{
	return GetService<ISequencerService>();
}

} // namespace Maho

static_assert(sizeof(Maho::FSequencePlayerHandle) == 8
		&& std::is_trivially_copyable_v<Maho::FSequencePlayerHandle>,
	"A player handle must stay an 8-byte {Index, Generation} value");
static_assert(std::is_trivially_copyable_v<Maho::FSequencerTransformKey>
		&& std::is_trivially_copyable_v<Maho::FSequencerScalarKey>
		&& std::is_trivially_copyable_v<Maho::FSequencerEventKey>
		&& std::is_trivially_copyable_v<Maho::FSequencerCameraCutKey>
		&& std::is_trivially_copyable_v<Maho::FSequencerTrackDesc>
		&& std::is_trivially_copyable_v<Maho::FSubSequenceDesc>
		&& std::is_trivially_copyable_v<Maho::FSequenceBlendDesc>
		&& std::is_trivially_copyable_v<Maho::FSequenceTemplateStats>
		&& std::is_trivially_copyable_v<Maho::FSequenceAssetDesc>
		&& std::is_trivially_copyable_v<Maho::FSequenceEvalResult>,
	"Every sequencer value that crosses the DLL boundary must stay trivially copyable");
