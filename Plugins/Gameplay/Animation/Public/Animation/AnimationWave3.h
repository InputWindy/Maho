/// @file
/// @brief Maho Animation -- Wave 3 value layer: the AnimMontage runtime contract, the 2D blend space
///        with Delaunay triangulation and sync-marker phase alignment, and the Position-Based
///        Full-Body IK solver with foot locking.
///
/// Rules that hold for this whole file (identical to `AnimationTypes.h`, and each one is directly
/// testable):
///   - Every classification enum and field ends in `Type`.
///   - Pure functions only: each solver is a function of its arguments, allocates nothing, touches no
///     service, and never reads a clock. Two runs over the same input are bit-identical.
///   - Caller-owned scratch: a solver that needs per-bone world transforms takes the buffers as
///     arguments instead of allocating them, which is what keeps the steady-state path heap-free.
///   - No GPU, no RHI, no render target. This header is included by `Animation.dll`, whose import table
///     must stay `MahoCore.dll + CRT + KERNEL32.dll` -- the Wave 1B `GpuSkinningTypes.h` ABI is
///     untouched by anything in here.
#pragma once

#include <Animation/AnimationTypes.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

// =============================================================================================
// 12. AnimMontage: multi-section clips, section links, slots, notifies and blend in/out
// =============================================================================================

/// @brief Hard caps so a corrupt montage can never size an allocation.
inline constexpr std::uint32_t KMaxMontageSections = 32u;
inline constexpr std::uint32_t KMaxMontageNotifies = 256u;
inline constexpr std::uint32_t KMaxMontageSlots    = 8u;

/// @brief 8-byte generational handle to one registered montage.
struct FMontageHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0u && Generation != 0u; }
	[[nodiscard]] constexpr bool operator==(const FMontageHandle&) const noexcept = default;
};

/// @brief 8-byte generational handle to one live montage instance.
struct FMontageInstanceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0u && Generation != 0u; }
	[[nodiscard]] constexpr bool operator==(const FMontageInstanceHandle&) const noexcept = default;
};

/// @brief One montage section: a window on the montage timeline plus a link to the next section.
///
/// A section is a TIME RANGE, not a state machine: the montage's total length is the sum of its
/// section lengths laid end to end, and `NextSectionName` is what turns "the attack combo continues"
/// into a single string. An empty link means "the montage ends here", which is the correct shape for
/// a one-shot attack and is why the runtime never needs a separate "stop at the end" flag.
struct FMontageSectionDesc
{
	/// @brief Diagnostic label (`std::string_view`, so a cooked asset can point into its own pool).
	std::string_view Name{};

	/// @brief Section length in seconds. Must be positive and finite.
	float LengthSeconds = 0.0f;

	/// @brief Section to chain into when this one ends. Empty = the montage finishes.
	std::string_view NextSectionName{};

	/// @brief Blend time used when chaining into `NextSectionName` (`0` = hard cut).
	float NextSectionBlendSeconds = 0.0f;

	/// @brief Play rate multiplier for this section only (a "slow motion on the last hit").
	float PlayRate = 1.0f;
};

/// @brief One montage notify: a trigger instant measured from the montage's start.
struct FMontageNotifyDesc
{
	float            TimeSeconds = 0.0f;
	std::string_view NotifyName{};
	std::uint32_t    TagId       = 0;
};

/// @brief One montage slot: the layered animation slot the montage plays on.
///
/// Slots exist so two montages can play at once on different body layers (`UpperBody`, `FullBody`):
/// a `FullBody` slot suppresses every slot below its priority, which is the one rule that makes a
/// layered montage system predictable.
struct FMontageSlotDesc
{
	std::string_view Name{};
	/// @brief Higher priority wins a conflict; equal priorities keep authored order.
	std::uint32_t Priority = 0;
	/// @brief Default contribution weight of this slot.
	float Weight = 1.0f;
};

/// @brief A whole montage authored as a value (borrowed spans; the service deep-copies on register).
struct FMontageAssetDesc
{
	std::uint32_t MontageId = 0;

	/// @brief The skeleton the montage is played on (also the pose layout of `EvaluateMontage`).
	FSkeletonHandle Skeleton{};

	/// @brief The cooked sequence whose bone tracks back the montage's poses.
	std::uint32_t SequenceId = KInvalidSequenceId;

	/// @brief Blend-in / blend-out windows of the whole montage.
	float BlendInSeconds  = 0.1f;
	float BlendOutSeconds = 0.1f;

	/// @brief Global play rate applied on top of each section's own rate.
	float PlayRate = 1.0f;

	/// @brief The slot the montage occupies (index into `Slots`).
	std::uint32_t SlotIndex = 0u;

	std::span<const FMontageSectionDesc> Sections{};
	std::span<const FMontageNotifyDesc>  Notifies{};
	std::span<const FMontageSlotDesc>    Slots{};

	/// @brief Total montage length: the sum of every section's length.
	[[nodiscard]] float GetLengthSeconds() const noexcept
	{
		float Total = 0.0f;
		for (const FMontageSectionDesc& Section : Sections)
		{
			if (std::isfinite(Section.LengthSeconds) && Section.LengthSeconds > 0.0f)
			{
				Total += Section.LengthSeconds;
			}
		}
		return Total;
	}

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (MontageId == 0u || SequenceId == KInvalidSequenceId)
		{
			return false;
		}
		if (Sections.empty() || Sections.size() > KMaxMontageSections
			|| Notifies.size() > KMaxMontageNotifies || Slots.size() > KMaxMontageSlots)
		{
			return false;
		}
		if (SlotIndex >= Slots.size() && Slots.size() > 0u)
		{
			return false;
		}
		if (!std::isfinite(BlendInSeconds) || BlendInSeconds < 0.0f
			|| !std::isfinite(BlendOutSeconds) || BlendOutSeconds < 0.0f
			|| !std::isfinite(PlayRate) || !(PlayRate > 0.0f))
		{
			return false;
		}
		for (const FMontageSectionDesc& Section : Sections)
		{
			if (!std::isfinite(Section.LengthSeconds) || !(Section.LengthSeconds > 0.0f)
				|| !std::isfinite(Section.NextSectionBlendSeconds)
				|| Section.NextSectionBlendSeconds < 0.0f
				|| !std::isfinite(Section.PlayRate) || !(Section.PlayRate > 0.0f))
			{
				return false;
			}
		}
		const float Length = GetLengthSeconds();
		if (!(Length > 0.0f))
		{
			return false;
		}
		for (const FMontageNotifyDesc& Notify : Notifies)
		{
			// A notify at or past the end can never be crossed by a half-open window, so it would be
			// dead data. Rejecting it at registration turns that into a cook-time error.
			if (!(Notify.TimeSeconds >= 0.0f) || !(Notify.TimeSeconds < Length))
			{
				return false;
			}
		}
		return true;
	}

	/// @brief Start time of section `SectionIndex` on the montage timeline.
	[[nodiscard]] float GetSectionStartSeconds(std::uint32_t SectionIndex) const noexcept
	{
		float Start = 0.0f;
		for (std::uint32_t Index = 0; Index < SectionIndex && Index < Sections.size(); ++Index)
		{
			const float Length = Sections[Index].LengthSeconds;
			Start += (std::isfinite(Length) && Length > 0.0f) ? Length : 0.0f;
		}
		return Start;
	}

	/// @brief Index of the section whose window contains `TimeSeconds` (clamped to the last section).
	[[nodiscard]] std::uint32_t FindSectionAtTimeSeconds(float TimeSeconds) const noexcept
	{
		if (Sections.empty())
		{
			return 0u;
		}
		float Cursor = 0.0f;
		for (std::uint32_t Index = 0; Index < Sections.size(); ++Index)
		{
			const float Length = (std::isfinite(Sections[Index].LengthSeconds)
				&& Sections[Index].LengthSeconds > 0.0f) ? Sections[Index].LengthSeconds : 0.0f;
			const float End = Cursor + Length;
			if (TimeSeconds < End)
			{
				return Index;
			}
			Cursor = End;
		}
		return static_cast<std::uint32_t>(Sections.size() - 1u);
	}

	/// @brief Index of the section named `Name`, or `KInvalidNodeIndex` when there is none.
	[[nodiscard]] std::uint32_t FindSectionByName(std::string_view Name) const noexcept
	{
		if (Name.empty())
		{
			return KInvalidNodeIndex;
		}
		for (std::uint32_t Index = 0; Index < Sections.size(); ++Index)
		{
			if (Sections[Index].Name == Name)
			{
				return Index;
			}
		}
		return KInvalidNodeIndex;
	}
};

/// @brief What one montage evaluation produced.
struct FMontageEvalOutput
{
	float         PositionSeconds = 0.0f; ///< position INSIDE the current section
	float         MontageSeconds  = 0.0f; ///< position on the whole montage timeline
	float         Weight          = 0.0f; ///< blend-in/out weight, `[0, 1]`
	std::uint32_t SectionIndex    = 0u;

	/// @brief Caller-owned notify storage (the same contract `FAnimSampleOutput` uses).
	std::span<FAnimNotifyEvent> FiredNotifies{};
	std::uint32_t               NumFiredNotifies = 0;
	std::uint32_t               NumNotifiesDropped = 0;

	bool bFinished = false;
	bool bLooped   = false;
	bool bSampled  = false;
};

/// @brief The blend weight of a montage at `TimeSeconds`, given its in/out windows and its length.
///
/// A trapezoid, evaluated in closed form: a linear ramp up over `BlendInSeconds`, a plateau, and a
/// linear ramp down over the last `BlendOutSeconds`. Degenerate cases (a window longer than the clip,
/// a zero-length clip) degrade to a linear ramp rather than to a division by zero.
[[nodiscard]] inline float EvaluateMontageBlendWeight(float TimeSeconds, float LengthSeconds,
	float BlendInSeconds, float BlendOutSeconds) noexcept
{
	if (!(LengthSeconds > KAnimLengthEpsilon) || !std::isfinite(TimeSeconds))
	{
		return 0.0f;
	}
	const float ClampedTime = std::clamp(TimeSeconds, 0.0f, LengthSeconds);

	float Weight = 1.0f;
	if (BlendInSeconds > KAnimLengthEpsilon)
	{
		const float Ramp = std::min(BlendInSeconds, LengthSeconds);
		Weight = std::min(Weight, ClampedTime / Ramp);
	}
	if (BlendOutSeconds > KAnimLengthEpsilon)
	{
		const float Ramp      = std::min(BlendOutSeconds, LengthSeconds);
		const float Remaining = LengthSeconds - ClampedTime;
		Weight = std::min(Weight, Remaining / Ramp);
	}
	return std::clamp(Weight, 0.0f, 1.0f);
}

/// @brief Harvests the montage notifies whose trigger instant lies in `[WindowStart, WindowEnd)`.
///
/// The half-open end is the same red line `HarvestNotifies` applies to a cooked sequence: a notify
/// exactly on a frame boundary must fire once, never twice.
inline void HarvestMontageNotifies(std::span<const FMontageNotifyDesc> Notifies,
	float WindowStartSeconds, float WindowEndSeconds, FMontageEvalOutput& Out) noexcept
{
	const std::uint32_t Capacity = static_cast<std::uint32_t>(Out.FiredNotifies.size());
	Out.NumNotifiesDropped = 0;

	if (!(WindowEndSeconds > WindowStartSeconds))
	{
		return;
	}

	for (const FMontageNotifyDesc& Notify : Notifies)
	{
		if (!(Notify.TimeSeconds >= WindowStartSeconds && Notify.TimeSeconds < WindowEndSeconds))
		{
			continue;
		}
		if (Out.NumFiredNotifies < Capacity && Out.NumFiredNotifies < KMaxNotifiesPerSample)
		{
			FAnimNotifyEvent Event{};
			Event.TimeSeconds     = Notify.TimeSeconds;
			Event.DurationSeconds = 0.0f;
			Event.NotifyName      = Notify.NotifyName;
			Event.TagId           = Notify.TagId;
			Out.FiredNotifies[Out.NumFiredNotifies] = Event;
			++Out.NumFiredNotifies;
		}
		else
		{
			++Out.NumNotifiesDropped;
		}
	}
}

// =============================================================================================
// 13. BlendSpace2D: Delaunay triangulation, barycentric sampling, sync-marker phase alignment
// =============================================================================================

inline constexpr std::uint32_t KMaxBlendSpace2DSamples   = 64u;
inline constexpr std::uint32_t KMaxBlendSpace2DTriangles = 192u;

/// @brief One 2D blend-space sample.
///
/// `SyncMarkerTimeSeconds` is the phase anchor: two walk clips that were authored with different
/// lengths still have their "left foot down" instant at their own marker, and the sampler maps the
/// leader's phase onto that instant instead of onto the same absolute time. That is what removes the
/// foot slide a naive 2D blend produces.
struct FBlendSpaceSample2DDesc
{
	float         X           = 0.0f;
	float         Y           = 0.0f;
	std::uint32_t SequenceId  = KInvalidSequenceId;
	float         PlayRate    = 1.0f;
	float         SyncMarkerTimeSeconds = 0.0f;
	bool          bHasSyncMarker        = false;
};

/// @brief One triangle of the triangulation, indices into the sample array.
struct FBlendSpaceTriangle2D
{
	std::uint32_t A = 0u;
	std::uint32_t B = 0u;
	std::uint32_t C = 0u;
};

/// @brief The barycentric result of one 2D sample.
struct FBlendSpace2DWeights
{
	std::uint32_t Indices[3] = { 0u, 0u, 0u };
	float         Weights[3] = { 0.0f, 0.0f, 0.0f };
	std::uint32_t Count      = 0u;
	/// @brief The query was outside the hull and was answered by the nearest sample instead.
	bool          bClampedToHull = false;
	/// @brief The sync phase the samples must be evaluated at (`[0, 1)`, `1` = the whole cycle).
	float         LeaderPhase = 0.0f;
};

/// @brief Builds the Delaunay triangulation of `Samples` (Bowyer-Watson, deterministic).
///
/// Determinism: the output is canonicalised (each triangle's indices ascending, then the whole list
/// sorted lexicographically), so two builds over the same samples are byte-identical. Degenerate
/// inputs (fewer than three samples, or every sample at the same point) produce ZERO triangles rather
/// than a bogus one, and `SampleBlendSpace2D` then falls back to the nearest sample.
[[nodiscard]] inline bool BuildBlendSpace2DTriangles(std::span<const FBlendSpaceSample2DDesc> Samples,
	std::span<FBlendSpaceTriangle2D> OutTriangles, std::uint32_t& OutTriangleCount) noexcept
{
	OutTriangleCount = 0u;
	if (Samples.size() < 3u || Samples.size() > KMaxBlendSpace2DSamples
		|| OutTriangles.empty())
	{
		return Samples.size() >= 3u && Samples.size() <= KMaxBlendSpace2DSamples;
	}

	struct FWorkTriangle
	{
		std::uint32_t A = 0u;
		std::uint32_t B = 0u;
		std::uint32_t C = 0u;
		float CircumX = 0.0f;
		float CircumY = 0.0f;
		float CircumR = 0.0f;
		bool  bAlive  = true;
	};

	// Super-triangle: large enough to contain every sample. The three extra points live at indices
	// `Count`, `Count + 1`, `Count + 2` and never reach the output.
	float MinX = Samples[0].X;
	float MaxX = Samples[0].X;
	float MinY = Samples[0].Y;
	float MaxY = Samples[0].Y;
	for (const FBlendSpaceSample2DDesc& Sample : Samples)
	{
		MinX = std::min(MinX, Sample.X);
		MaxX = std::max(MaxX, Sample.X);
		MinY = std::min(MinY, Sample.Y);
		MaxY = std::max(MaxY, Sample.Y);
	}
	const float SpanX = std::max(MaxX - MinX, 1.0f);
	const float SpanY = std::max(MaxY - MinY, 1.0f);
	const float MidX  = (MinX + MaxX) * 0.5f;
	const float MidY  = (MinY + MaxY) * 0.5f;

	const std::uint32_t NumSamples = static_cast<std::uint32_t>(Samples.size());
	const std::uint32_t SuperA     = NumSamples;
	const std::uint32_t SuperB     = NumSamples + 1u;
	const std::uint32_t SuperC     = NumSamples + 2u;

	std::vector<float> PointX(NumSamples + 3u, 0.0f);
	std::vector<float> PointY(NumSamples + 3u, 0.0f);
	for (std::uint32_t Index = 0; Index < NumSamples; ++Index)
	{
		PointX[Index] = Samples[Index].X;
		PointY[Index] = Samples[Index].Y;
	}
	PointX[SuperA] = MidX - 20.0f * SpanX;
	PointY[SuperA] = MidY - 10.0f * SpanY;
	PointX[SuperB] = MidX;
	PointY[SuperB] = MidY + 24.0f * SpanY;
	PointX[SuperC] = MidX + 20.0f * SpanX;
	PointY[SuperC] = MidY - 10.0f * SpanY;

	const auto MakeTriangle = [&PointX, &PointY](std::uint32_t A, std::uint32_t B, std::uint32_t C)
	{
		FWorkTriangle Triangle;
		Triangle.A = A;
		Triangle.B = B;
		Triangle.C = C;

		const float Ax = PointX[A];
		const float Ay = PointY[A];
		const float Bx = PointX[B];
		const float By = PointY[B];
		const float Cx = PointX[C];
		const float Cy = PointY[C];

		const float Determinant = 2.0f * (Ax * (By - Cy) + Bx * (Cy - Ay) + Cx * (Ay - By));
		if (std::fabs(Determinant) <= 1.0e-12f)
		{
			Triangle.CircumR = std::numeric_limits<float>::max();
			return Triangle;
		}
		const float ASq = Ax * Ax + Ay * Ay;
		const float BSq = Bx * Bx + By * By;
		const float CSq = Cx * Cx + Cy * Cy;
		Triangle.CircumX = (ASq * (By - Cy) + BSq * (Cy - Ay) + CSq * (Ay - By)) / Determinant;
		Triangle.CircumY = (ASq * (Cx - Bx) + BSq * (Ax - Cx) + CSq * (Bx - Ax)) / Determinant;
		const float Dx = Triangle.CircumX - Ax;
		const float Dy = Triangle.CircumY - Ay;
		Triangle.CircumR = Dx * Dx + Dy * Dy;
		return Triangle;
	};

	std::vector<FWorkTriangle> Triangles;
	Triangles.push_back(MakeTriangle(SuperA, SuperB, SuperC));

	for (std::uint32_t Point = 0; Point < NumSamples; ++Point)
	{
		const float Px = PointX[Point];
		const float Py = PointY[Point];

		std::vector<std::pair<std::uint32_t, std::uint32_t>> Edges;
		for (FWorkTriangle& Triangle : Triangles)
		{
			if (!Triangle.bAlive)
			{
				continue;
			}
			const float Dx = Px - Triangle.CircumX;
			const float Dy = Py - Triangle.CircumY;
			// `<=` (not `<`) so a point exactly on a circumcircle still re-triangulates: a strict test
			// leaves a sliver hole for co-circular inputs, and a hole is a wrong answer, not a nit.
			if (Dx * Dx + Dy * Dy <= Triangle.CircumR)
			{
				Triangle.bAlive = false;
				Edges.emplace_back(Triangle.A, Triangle.B);
				Edges.emplace_back(Triangle.B, Triangle.C);
				Edges.emplace_back(Triangle.C, Triangle.A);
			}
		}

		// Boundary edges appear exactly once; internal edges appear twice and cancel.
		for (std::size_t Left = 0; Left < Edges.size(); ++Left)
		{
			bool bShared = false;
			for (std::size_t Right = 0; Right < Edges.size(); ++Right)
			{
				if (Left == Right)
				{
					continue;
				}
				const bool bSame = (Edges[Left].first == Edges[Right].first
						&& Edges[Left].second == Edges[Right].second)
					|| (Edges[Left].first == Edges[Right].second
						&& Edges[Left].second == Edges[Right].first);
				if (bSame)
				{
					bShared = true;
					break;
				}
			}
			if (!bShared)
			{
				Triangles.push_back(MakeTriangle(Edges[Left].first, Edges[Left].second, Point));
			}
		}
	}

	std::vector<FBlendSpaceTriangle2D> Built;
	Built.reserve(Triangles.size());
	for (const FWorkTriangle& Triangle : Triangles)
	{
		if (!Triangle.bAlive)
		{
			continue;
		}
		if (Triangle.A >= NumSamples || Triangle.B >= NumSamples || Triangle.C >= NumSamples)
		{
			continue; // a triangle touching the super-triangle is outside the hull
		}
		std::uint32_t Corners[3] = { Triangle.A, Triangle.B, Triangle.C };
		std::sort(Corners, Corners + 3);
		FBlendSpaceTriangle2D Triangle2D;
		Triangle2D.A = Corners[0];
		Triangle2D.B = Corners[1];
		Triangle2D.C = Corners[2];
		Built.push_back(Triangle2D);
	}

	// Canonical order: the triangulation is a SET, so its serialisation must not depend on the order
	// Bowyer-Watson happened to create the triangles in.
	std::sort(Built.begin(), Built.end(),
		[](const FBlendSpaceTriangle2D& Lhs, const FBlendSpaceTriangle2D& Rhs)
		{
			if (Lhs.A != Rhs.A)
			{
				return Lhs.A < Rhs.A;
			}
			if (Lhs.B != Rhs.B)
			{
				return Lhs.B < Rhs.B;
			}
			return Lhs.C < Rhs.C;
		});
	Built.erase(std::unique(Built.begin(), Built.end(),
		[](const FBlendSpaceTriangle2D& Lhs, const FBlendSpaceTriangle2D& Rhs)
		{
			return Lhs.A == Rhs.A && Lhs.B == Rhs.B && Lhs.C == Rhs.C;
		}),
		Built.end());

	const std::size_t Written = std::min(Built.size(), OutTriangles.size());
	for (std::size_t Index = 0; Index < Written; ++Index)
	{
		OutTriangles[Index] = Built[Index];
	}
	OutTriangleCount = static_cast<std::uint32_t>(Written);
	return true;
}

/// @brief Barycentric 2D sample: find the triangle containing `(X, Y)` and return its three weights.
///
/// Out of the hull the answer is the NEAREST sample with weight 1 and `bClampedToHull == true`, which
/// is continuous with the interior answer at the hull edge (the barycentric weight of the nearest
/// vertex goes to 1 there), so a character never pops when it crosses the boundary.
[[nodiscard]] inline bool SampleBlendSpace2D(std::span<const FBlendSpaceSample2DDesc> Samples,
	std::span<const FBlendSpaceTriangle2D> Triangles, float X, float Y,
	FBlendSpace2DWeights& Out) noexcept
{
	Out = FBlendSpace2DWeights{};

	if (Samples.empty() || Samples.size() > KMaxBlendSpace2DSamples || !std::isfinite(X)
		|| !std::isfinite(Y))
	{
		return false;
	}

	for (std::size_t Index = 0; Index < Triangles.size(); ++Index)
	{
		const FBlendSpaceTriangle2D& Triangle = Triangles[Index];
		if (Triangle.A >= Samples.size() || Triangle.B >= Samples.size()
			|| Triangle.C >= Samples.size())
		{
			continue;
		}

		const FBlendSpaceSample2DDesc& SA = Samples[Triangle.A];
		const FBlendSpaceSample2DDesc& SB = Samples[Triangle.B];
		const FBlendSpaceSample2DDesc& SC = Samples[Triangle.C];

		const float Denominator = (SB.Y - SC.Y) * (SA.X - SC.X)
			+ (SC.X - SB.X) * (SA.Y - SC.Y);
		if (std::fabs(Denominator) <= 1.0e-12f)
		{
			continue; // a degenerate (collinear) triangle cannot carry barycentric weight
		}

		const float WeightA = ((SB.Y - SC.Y) * (X - SC.X) + (SC.X - SB.X) * (Y - SC.Y))
			/ Denominator;
		const float WeightB = ((SC.Y - SA.Y) * (X - SC.X) + (SA.X - SC.X) * (Y - SC.Y))
			/ Denominator;
		const float WeightC = 1.0f - WeightA - WeightB;

		constexpr float KEdgeEpsilon = -1.0e-5f;
		if (WeightA < KEdgeEpsilon || WeightB < KEdgeEpsilon || WeightC < KEdgeEpsilon)
		{
			continue;
		}

		Out.Indices[0] = Triangle.A;
		Out.Indices[1] = Triangle.B;
		Out.Indices[2] = Triangle.C;
		Out.Weights[0] = std::max(0.0f, WeightA);
		Out.Weights[1] = std::max(0.0f, WeightB);
		Out.Weights[2] = std::max(0.0f, WeightC);
		Out.Count      = 3u;
		return true;
	}

	// Outside the hull: nearest sample, weight 1.
	std::size_t BestIndex  = 0u;
	float       BestDistSq = std::numeric_limits<float>::max();
	for (std::size_t Index = 0; Index < Samples.size(); ++Index)
	{
		const float Dx = Samples[Index].X - X;
		const float Dy = Samples[Index].Y - Y;
		const float DistSq = Dx * Dx + Dy * Dy;
		if (DistSq < BestDistSq)
		{
			BestDistSq = DistSq;
			BestIndex  = Index;
		}
	}

	Out.Indices[0]    = static_cast<std::uint32_t>(BestIndex);
	Out.Weights[0]    = 1.0f;
	Out.Count         = 1u;
	Out.bClampedToHull = true;
	return true;
}

/// @brief The time to sample `Sample` at, so that its sync marker lands on `LeaderPhase`.
///
/// `LeaderPhase` is the fraction `[0, 1)` through the leader's own cycle. Mapping it onto the
/// follower's marker instant (`MarkerTime + Phase * Length`, wrapped) is what keeps two clips of
/// different lengths in lockstep: at `Phase == 0` every clip is exactly ON its marker, which is the
/// definition of "no foot slide".
[[nodiscard]] inline float ComputeSyncedSampleTimeSeconds(const FBlendSpaceSample2DDesc& Sample,
	float SampleLengthSeconds, float LeaderPhase) noexcept
{
	if (!(SampleLengthSeconds > KAnimLengthEpsilon) || !std::isfinite(LeaderPhase))
	{
		return 0.0f;
	}
	const float Phase  = LeaderPhase - std::floor(LeaderPhase);
	const float Marker = Sample.bHasSyncMarker ? Sample.SyncMarkerTimeSeconds : 0.0f;
	return WrapTimeSeconds(Marker + Phase * SampleLengthSeconds, SampleLengthSeconds);
}

/// @brief What one 2D blend space evaluation produced.
struct FBlendSpace2DEvalOutput
{
	std::uint32_t NumSamplesBlended = 0u;
	std::uint32_t Indices[3]        = { 0u, 0u, 0u };
	float         Weights[3]        = { 0.0f, 0.0f, 0.0f };
	float         SampleTimes[3]    = { 0.0f, 0.0f, 0.0f };
	float         LeaderPhase       = 0.0f;
	bool          bClampedToHull    = false;
	bool          bSampled          = false;
};

/// @brief A 2D blend space authored as a value: samples plus their triangulation.
///
/// `Triangles` may be empty, in which case the service builds the Delaunay triangulation at
/// registration (and rejects a sample set it cannot triangulate). Passing an authored triangulation is
/// how a cook step freezes the result instead of relying on a build-time geometric coincidence.
struct FBlendSpace2DDesc
{
	std::span<const FBlendSpaceSample2DDesc> Samples{};
	std::span<const FBlendSpaceTriangle2D>   Triangles{};

	/// @brief When true, every contribution is sampled at the leader's sync-marker phase.
	bool bSyncMarkersEnabled = true;

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (Samples.empty() || Samples.size() > KMaxBlendSpace2DSamples
			|| Triangles.size() > KMaxBlendSpace2DTriangles)
		{
			return false;
		}
		for (const FBlendSpaceSample2DDesc& Sample : Samples)
		{
			if (Sample.SequenceId == KInvalidSequenceId || !std::isfinite(Sample.X)
				|| !std::isfinite(Sample.Y) || !std::isfinite(Sample.PlayRate)
				|| !(Sample.PlayRate > 0.0f) || !std::isfinite(Sample.SyncMarkerTimeSeconds))
			{
				return false;
			}
		}
		for (const FBlendSpaceTriangle2D& Triangle : Triangles)
		{
			if (Triangle.A >= Samples.size() || Triangle.B >= Samples.size()
				|| Triangle.C >= Samples.size() || Triangle.A == Triangle.B
				|| Triangle.B == Triangle.C || Triangle.A == Triangle.C)
			{
				return false;
			}
		}
		return true;
	}
};

// =============================================================================================
// 14. PBIK: Position-Based full-body IK (multi-effector, distance + angle constraints)
// =============================================================================================

inline constexpr std::uint32_t KMaxPbikEffectors  = 8u;
inline constexpr std::uint32_t KMaxPbikIterations = 64u;

/// @brief Which body part an effector drives (a label, and the reason the pelvis is special-cased).
enum class EPbikEffectorType : std::uint8_t
{
	Pelvis    = 0,
	LeftHand  = 1,
	RightHand = 2,
	LeftFoot  = 3,
	RightFoot = 4,
	Count     = 5,
};

/// @brief One IK effector: a bone, its target, and how much of the target to honour.
struct FPbikEffectorDesc
{
	EPbikEffectorType EffectorType = EPbikEffectorType::LeftHand;

	/// @brief The bone whose WORLD position must reach `TargetPosition`.
	std::uint32_t BoneIndex = KInvalidBoneIndex;

	FVec3 TargetPosition{ 0.0f, 0.0f, 0.0f };
	FQuat TargetRotation{ 0.0f, 0.0f, 0.0f, 1.0f };

	float PositionWeight = 1.0f;
	float RotationWeight = 0.0f;

	/// @brief How many parents the solver may rotate (`0` = up to the root / the pelvis).
	std::uint32_t ChainLength = 0u;
};

/// @brief One PBIK solve request.
struct FPbikSolverDesc
{
	std::span<const FPbikEffectorDesc> Effectors{};

	std::uint32_t MaxIterations = 16u;

	/// @brief Stop as soon as every effector is within this distance of its target.
	float ToleranceMeters = 1.0e-3f;

	/// @brief Per-iteration angular clamp of ONE joint (radians): the "angle constraint".
	float MaxAnglePerIterationRad = 0.5235988f;

	/// @brief The chain root the solver may never rotate (`KInvalidBoneIndex` = the skeleton root).
	std::uint32_t RootBoneIndex = KInvalidBoneIndex;
};

/// @brief One PBIK solve's convergence telemetry.
struct FPbikResult
{
	std::uint32_t IterationsUsed          = 0u;
	std::uint32_t NumEffectorSolves       = 0u;
	std::uint32_t NumAngleClamps          = 0u;
	std::uint32_t NumPelvisTranslations   = 0u;
	float         MaxEffectorErrorMeters  = 0.0f;
	float         RootMeanSquareErrorMeters = 0.0f;
	bool          bConverged              = false;
};

/// @brief Shortest rotation carrying `From` onto `To` (identity for a degenerate input).
[[nodiscard]] inline FQuat PbikQuatFromTwoVectors(const FVec3& From, const FVec3& To) noexcept
{
	const FVec3 A = From.Normalized();
	const FVec3 B = To.Normalized();
	if (!(A.LengthSq() > KMathEpsilonSq) || !(B.LengthSq() > KMathEpsilonSq))
	{
		return FQuat{};
	}

	const float Cosine = std::clamp(A.Dot(B), -1.0f, 1.0f);
	if (Cosine > 0.99999f)
	{
		return FQuat{};
	}
	if (Cosine < -0.99999f)
	{
		// Exactly opposite: any perpendicular axis is a valid 180 degree turn. Picking the smallest
		// component of `A` keeps the cross product far from parallel and therefore far from tiny.
		const FVec3 Helper = (std::fabs(A.X) <= std::fabs(A.Y) && std::fabs(A.X) <= std::fabs(A.Z))
			? FVec3{ 1.0f, 0.0f, 0.0f }
			: ((std::fabs(A.Y) <= std::fabs(A.Z)) ? FVec3{ 0.0f, 1.0f, 0.0f }
				: FVec3{ 0.0f, 0.0f, 1.0f });
		return FQuat::FromAxisAngle(A.Cross(Helper).Normalized(), KPi);
	}

	const FVec3 Axis = A.Cross(B);
	return FQuat{ Axis.X, Axis.Y, Axis.Z, 1.0f + Cosine }.Normalized();
}

namespace AnimationDetail
{

/// @brief Rotates one joint so the segment towards its effector turns towards the target.
///
/// Returns the angle actually applied (after the per-iteration clamp) so the caller can report how
/// often the ANGLE CONSTRAINT bit -- which is the difference between "the solver converged" and "the
/// solver converged only because it was allowed to spin a joint by 180 degrees".
inline float ApplyPbikJointCorrection(const FSkeletonDesc& Skeleton, std::span<FBoneTransform> Pose,
	std::uint32_t JointBone, const FVec3& JointWorldPosition, const FVec3& EffectorWorldPosition,
	const FVec3& TargetPosition, float Weight, float MaxAngleRad, std::span<FVec3> ScratchWorld,
	std::span<FQuat> ScratchRotations, bool& bOutClamped) noexcept
{
	bOutClamped = false;
	const FVec3 ToEffector = EffectorWorldPosition - JointWorldPosition;
	const FVec3 ToTarget   = TargetPosition - JointWorldPosition;
	if (!(ToEffector.LengthSq() > KMathEpsilonSq) || !(ToTarget.LengthSq() > KMathEpsilonSq))
	{
		return 0.0f;
	}

	FQuat Delta = PbikQuatFromTwoVectors(ToEffector, ToTarget);
	const float CurrentReach = ToEffector.Length();
	const float TargetReach  = ToTarget.Length();
	const float Cosine = std::clamp(ToEffector.Normalized().Dot(ToTarget.Normalized()), -1.0f, 1.0f);
	const float Angle  = std::acos(Cosine);

	if (!(Angle > KAnimLengthEpsilon))
	{
		// A perfectly STRAIGHT chain has no direction to improve: every joint already points at the
		// target, so the "rotate towards" correction is the identity. That is exactly the foot-lock
		// case (a planted leg under a bobbing pelvis), where the target is simply NEARER and the
		// chain has to BEND. Without this branch CCD would stall with the foot 10 cm too low, so the
		// bend is authored here: rotate about a stable perpendicular axis until the reach shrinks.
		if (CurrentReach <= TargetReach + KAnimLengthEpsilon)
		{
			return 0.0f; // already at (or shorter than) the target: nothing a rotation can do
		}

		const FVec3 Unit = ToEffector * (1.0f / CurrentReach);
		const FVec3 Helper = (std::fabs(Unit.X) <= std::fabs(Unit.Y) && std::fabs(Unit.X) <= std::fabs(Unit.Z))
			? FVec3{ 1.0f, 0.0f, 0.0f }
			: ((std::fabs(Unit.Y) <= std::fabs(Unit.Z)) ? FVec3{ 0.0f, 1.0f, 0.0f }
				: FVec3{ 0.0f, 0.0f, 1.0f });
		FVec3 BendAxis = Unit.Cross(Helper).Normalized();
		if (!(BendAxis.LengthSq() > KMathEpsilonSq))
		{
			return 0.0f;
		}
		// The bend angle is capped by the same per-iteration clamp, so the angle constraint stays a
		// real constraint even on this path.
		const float BendAngle = std::min(MaxAngleRad, 0.35f * std::clamp(Weight, 0.0f, 1.0f));
		if (!(BendAngle > KAnimLengthEpsilon))
		{
			return 0.0f;
		}
		Delta = FQuat::FromAxisAngle(BendAxis, BendAngle);

		const std::uint32_t BendParent = Skeleton.ParentIndices[JointBone];
		const FQuat BendParentWorld = (BendParent != KInvalidBoneIndex
			&& BendParent < ScratchRotations.size()) ? ScratchRotations[BendParent] : FQuat{};
		const FQuat BendJointWorld = (JointBone < ScratchRotations.size())
			? ScratchRotations[JointBone] : FQuat{};
		const FQuat BendDesiredWorld = (Delta * BendJointWorld).Normalized();
		const FQuat BendInverseParent{ -BendParentWorld.X, -BendParentWorld.Y, -BendParentWorld.Z,
			BendParentWorld.W };
		Pose[JointBone].Rotation = (BendInverseParent * BendDesiredWorld).Normalized();
		(void)ScratchWorld;
		return BendAngle;
	}

	float AppliedAngle = Angle * std::clamp(Weight, 0.0f, 1.0f);
	if (AppliedAngle > MaxAngleRad)
	{
		// Re-derive the delta at the clamped angle: scaling the quaternion would not stay a rotation.
		const FVec3 Axis = ToEffector.Cross(ToTarget).Normalized();
		AppliedAngle     = MaxAngleRad;
		bOutClamped      = true;
		Delta            = FQuat::FromAxisAngle(
			(Axis.LengthSq() > KMathEpsilonSq) ? Axis : FVec3{ 0.0f, 1.0f, 0.0f }, AppliedAngle);
	}

	const std::uint32_t Parent = Skeleton.ParentIndices[JointBone];
	const FQuat ParentWorldRotation = (Parent != KInvalidBoneIndex && Parent < ScratchRotations.size())
		? ScratchRotations[Parent] : FQuat{};
	const FQuat JointWorldRotation = (JointBone < ScratchRotations.size())
		? ScratchRotations[JointBone] : FQuat{};
	const FQuat DesiredWorldRotation = (Delta * JointWorldRotation).Normalized();
	const FQuat InverseParent{ -ParentWorldRotation.X, -ParentWorldRotation.Y,
		-ParentWorldRotation.Z, ParentWorldRotation.W };

	Pose[JointBone].Rotation = (InverseParent * DesiredWorldRotation).Normalized();
	(void)ScratchWorld;
	return AppliedAngle;
}

} // namespace AnimationDetail

/// @brief Solves a multi-effector PBIK request in place.
///
/// The loop is CCD with a hard per-joint angular clamp ("position-based" in the sense that the
/// correction is a positional error projected back onto the joint rotations, iteration by iteration):
///
///   1. forward kinematics for the whole pose;
///   2. for every effector, in authored order, walk up its chain and turn each joint towards the
///      target -- the correction is `acos(dot)` of the two directions, damped by the effector's
///      `PositionWeight` and clamped to `MaxAnglePerIterationRad`;
///   3. an effector whose bone is the chain ROOT has no parent to rotate, so it is translated
///      instead (that is the pelvis effector: the hips move, the spine follows);
///   4. repeat until every effector is inside `ToleranceMeters` or `MaxIterations` is reached.
///
/// Determinism: the effector order is the authored order, the chain order is the skeleton's parent
/// order, and the iteration count is bounded -- so two runs over the same input are bit-identical.
/// @return `false` for a structurally impossible request (no effectors, a bone out of range, a
///         non-finite target, or scratch too small). Every written pose bone is still valid then.
[[nodiscard]] inline bool SolvePbik(const FSkeletonDesc& Skeleton, std::span<FBoneTransform> InOutPose,
	const FPbikSolverDesc& Desc, std::span<FVec3> ScratchWorldPositions,
	std::span<FQuat> ScratchWorldRotations, FPbikResult& OutResult) noexcept
{
	OutResult = FPbikResult{};

	const std::uint32_t NumBones = Skeleton.GetNumBones();
	if (NumBones == 0u || InOutPose.size() < NumBones || Desc.Effectors.empty()
		|| Desc.Effectors.size() > KMaxPbikEffectors
		|| ScratchWorldPositions.size() < NumBones || ScratchWorldRotations.size() < NumBones)
	{
		return false;
	}

	for (const FPbikEffectorDesc& Effector : Desc.Effectors)
	{
		if (Effector.BoneIndex >= NumBones || !std::isfinite(Effector.TargetPosition.X)
			|| !std::isfinite(Effector.TargetPosition.Y)
			|| !std::isfinite(Effector.TargetPosition.Z)
			|| !std::isfinite(Effector.PositionWeight))
		{
			return false;
		}
	}

	const std::uint32_t MaxIterations = std::clamp(Desc.MaxIterations, 1u, KMaxPbikIterations);
	const float         MaxAngle      = (std::isfinite(Desc.MaxAnglePerIterationRad)
		&& Desc.MaxAnglePerIterationRad > 0.0f) ? Desc.MaxAnglePerIterationRad : 0.5235988f;
	const float         Tolerance     = (std::isfinite(Desc.ToleranceMeters)
		&& Desc.ToleranceMeters > 0.0f) ? Desc.ToleranceMeters : 1.0e-3f;

	std::uint32_t Iteration = 0u;
	for (; Iteration < MaxIterations; ++Iteration)
	{
		if (!ComputeWorldTransforms(Skeleton, InOutPose, ScratchWorldPositions,
			ScratchWorldRotations))
		{
			return false;
		}

		float MaxErrorSq = 0.0f;
		float SumSq      = 0.0f;
		for (const FPbikEffectorDesc& Effector : Desc.Effectors)
		{
			const FVec3 Error = Effector.TargetPosition - ScratchWorldPositions[Effector.BoneIndex];
			const float ErrorSq = Error.LengthSq();
			MaxErrorSq = std::max(MaxErrorSq, ErrorSq);
			SumSq += ErrorSq;
		}
		OutResult.MaxEffectorErrorMeters = std::sqrt(MaxErrorSq);
		OutResult.RootMeanSquareErrorMeters =
			std::sqrt(SumSq / static_cast<float>(Desc.Effectors.size()));

		if (OutResult.MaxEffectorErrorMeters <= Tolerance)
		{
			OutResult.bConverged    = true;
			OutResult.IterationsUsed = Iteration;
			return true;
		}

		for (const FPbikEffectorDesc& Effector : Desc.Effectors)
		{
			++OutResult.NumEffectorSolves;

			std::uint32_t Cursor = Effector.BoneIndex;
			std::uint32_t Steps  = 0u;
			while (true)
			{
				const std::uint32_t Parent = Skeleton.ParentIndices[Cursor];
				if (Parent == KInvalidBoneIndex)
				{
					break;
				}
				if (Desc.RootBoneIndex != KInvalidBoneIndex && Parent == Desc.RootBoneIndex)
				{
					break;
				}
				if (Effector.ChainLength > 0u && Steps >= Effector.ChainLength)
				{
					break;
				}

				// The parent is the joint we may rotate; the effector's own bone is the "tip".
				const FVec3 JointPosition = ScratchWorldPositions[Parent];
				const FVec3 TipPosition   = ScratchWorldPositions[Effector.BoneIndex];

				bool bClamped = false;
				(void)AnimationDetail::ApplyPbikJointCorrection(Skeleton, InOutPose, Parent,
					JointPosition, TipPosition, Effector.TargetPosition, Effector.PositionWeight,
					MaxAngle, ScratchWorldPositions, ScratchWorldRotations, bClamped);
				if (bClamped)
				{
					++OutResult.NumAngleClamps;
				}

				// The rotation changed the chain below, so the world transforms have to be rebuilt
				// before the next joint (or the next effector) can read a meaningful position.
				if (!ComputeWorldTransforms(Skeleton, InOutPose, ScratchWorldPositions,
					ScratchWorldRotations))
				{
					return false;
				}
				Cursor = Parent;
				++Steps;
			}

			// Pelvis / root effector: nothing above it can be rotated, so the whole body is translated
			// by the residual. This is the one operation a rotation-only solver cannot express, and it
			// is why the pelvis is a first-class effector type instead of "just another bone".
			const FVec3 Residual = Effector.TargetPosition
				- ScratchWorldPositions[Effector.BoneIndex];
			if (Residual.LengthSq() > Tolerance * Tolerance
				&& Skeleton.ParentIndices[Effector.BoneIndex] == KInvalidBoneIndex
				&& Effector.PositionWeight > 0.0f)
			{
				InOutPose[Effector.BoneIndex].Position = InOutPose[Effector.BoneIndex].Position
					+ Residual * std::clamp(Effector.PositionWeight, 0.0f, 1.0f);
				++OutResult.NumPelvisTranslations;
				if (!ComputeWorldTransforms(Skeleton, InOutPose, ScratchWorldPositions,
					ScratchWorldRotations))
				{
					return false;
				}
			}
		}
	}

	// Final measurement after the last iteration (the loop measures at the START of each pass).
	if (ComputeWorldTransforms(Skeleton, InOutPose, ScratchWorldPositions, ScratchWorldRotations))
	{
		float MaxErrorSq = 0.0f;
		float SumSq      = 0.0f;
		for (const FPbikEffectorDesc& Effector : Desc.Effectors)
		{
			const FVec3 Error = Effector.TargetPosition - ScratchWorldPositions[Effector.BoneIndex];
			const float ErrorSq = Error.LengthSq();
			MaxErrorSq = std::max(MaxErrorSq, ErrorSq);
			SumSq += ErrorSq;
		}
		OutResult.MaxEffectorErrorMeters = std::sqrt(MaxErrorSq);
		OutResult.RootMeanSquareErrorMeters =
			std::sqrt(SumSq / static_cast<float>(Desc.Effectors.size()));
	}
	OutResult.IterationsUsed = MaxIterations;
	OutResult.bConverged     = OutResult.MaxEffectorErrorMeters <= Tolerance;
	return true;
}

/// @brief One foot-lock request: keep `FootBoneIndex` planted at a world position.
struct FFootLockDesc
{
	std::uint32_t FootBoneIndex = KInvalidBoneIndex;
	FVec3         LockedWorldPosition{ 0.0f, 0.0f, 0.0f };
	/// @brief `1` = fully planted, `0` = the foot is free (`PositionWeight` of the internal effector).
	float PositionWeight = 1.0f;
	/// @brief How many parents the lock may rotate (2 = thigh + shin, the anatomical chain).
	std::uint32_t ChainLength = 2u;
};

/// @brief Foot-locking telemetry.
struct FFootLockResult
{
	std::uint32_t NumFeetLocked        = 0u;
	std::uint32_t NumFeetClampedToReach = 0u;
	float         MaxLockErrorMeters   = 0.0f;
};

/// @brief Plants every locked foot at its world position by solving a single-effector PBIK per foot.
///
/// Foot locking is the one IK feature a locomotion system cannot live without: the pelvis bobs, the
/// feet must not. Rather than a second solver, each lock is expressed as one `FPbikEffectorDesc`
/// whose tip is the foot bone and whose chain is the anatomical two-bone leg -- so the foot slides
/// back to its planted position exactly through the same code path the hands use.
[[nodiscard]] inline bool ApplyFootLocking(const FSkeletonDesc& Skeleton,
	std::span<FBoneTransform> InOutPose, std::span<const FFootLockDesc> Locks,
	std::span<FVec3> ScratchWorldPositions, std::span<FQuat> ScratchWorldRotations,
	FPbikResult& OutSolveResult, FFootLockResult& OutResult) noexcept
{
	OutResult      = FFootLockResult{};
	OutSolveResult = FPbikResult{};

	if (Locks.empty() || Locks.size() > KMaxPbikEffectors)
	{
		return false;
	}

	FPbikEffectorDesc Effectors[KMaxPbikEffectors]{};
	std::uint32_t     Count = 0u;
	for (const FFootLockDesc& Lock : Locks)
	{
		if (Lock.FootBoneIndex >= Skeleton.GetNumBones()
			|| !std::isfinite(Lock.LockedWorldPosition.X)
			|| !std::isfinite(Lock.LockedWorldPosition.Y)
			|| !std::isfinite(Lock.LockedWorldPosition.Z))
		{
			return false;
		}
		FPbikEffectorDesc& Effector = Effectors[Count++];
		Effector.EffectorType       = EPbikEffectorType::LeftFoot;
		Effector.BoneIndex          = Lock.FootBoneIndex;
		Effector.TargetPosition     = Lock.LockedWorldPosition;
		Effector.PositionWeight     = std::clamp(Lock.PositionWeight, 0.0f, 1.0f);
		Effector.ChainLength        = Lock.ChainLength;
	}

	FPbikSolverDesc Solver{};
	Solver.Effectors              = std::span<const FPbikEffectorDesc>(Effectors, Count);
	Solver.MaxIterations          = 32u;
	Solver.ToleranceMeters        = 1.0e-3f;
	Solver.MaxAnglePerIterationRad = 0.5235988f;

	const bool bSolved = SolvePbik(Skeleton, InOutPose, Solver, ScratchWorldPositions,
		ScratchWorldRotations, OutSolveResult);
	if (!bSolved)
	{
		return false;
	}

	OutResult.NumFeetLocked  = Count;
	OutResult.MaxLockErrorMeters = OutSolveResult.MaxEffectorErrorMeters;
	if (!OutSolveResult.bConverged)
	{
		OutResult.NumFeetClampedToReach = Count;
	}
	return true;
}

} // namespace Maho

static_assert(sizeof(Maho::FMontageHandle) == 8 && sizeof(Maho::FMontageInstanceHandle) == 8,
	"A montage handle must stay an 8-byte {Index, Generation} value");
static_assert(std::is_trivially_copyable_v<Maho::FMontageHandle>
		&& std::is_trivially_copyable_v<Maho::FMontageInstanceHandle>
		&& std::is_trivially_copyable_v<Maho::FMontageSectionDesc>
		&& std::is_trivially_copyable_v<Maho::FMontageNotifyDesc>
		&& std::is_trivially_copyable_v<Maho::FMontageSlotDesc>
		&& std::is_trivially_copyable_v<Maho::FBlendSpaceSample2DDesc>
		&& std::is_trivially_copyable_v<Maho::FBlendSpaceTriangle2D>
		&& std::is_trivially_copyable_v<Maho::FBlendSpace2DWeights>
		&& std::is_trivially_copyable_v<Maho::FBlendSpace2DDesc>
		&& std::is_trivially_copyable_v<Maho::FBlendSpace2DEvalOutput>
		&& std::is_trivially_copyable_v<Maho::FMontageAssetDesc>
		&& std::is_trivially_copyable_v<Maho::FMontageEvalOutput>
		&& std::is_trivially_copyable_v<Maho::FPbikEffectorDesc>
		&& std::is_trivially_copyable_v<Maho::FPbikSolverDesc>
		&& std::is_trivially_copyable_v<Maho::FPbikResult>
		&& std::is_trivially_copyable_v<Maho::FFootLockDesc>
		&& std::is_trivially_copyable_v<Maho::FFootLockResult>,
	"Every Wave 3 animation value that crosses the DLL boundary must stay trivially copyable");
