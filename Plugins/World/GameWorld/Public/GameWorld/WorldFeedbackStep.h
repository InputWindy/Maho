/// @file Bounded, acknowledged feedback from a committed control step.
/// See docs/WORLD_SIMULATION_LOOP.md for dispatch and reclamation boundaries.
#pragma once

#include <GameWorld/ControlStep.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <ranges>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho::Simulation
{

/// Exclusive submit-thread borrow of a control driver between steps. Advance,
/// repair and abort only here. Keep the committed world unchanged until all
/// fixed readers finish. No callback may retain a sink, span or world borrow.
/// Facts must be self-contained values, including all nested fields.
template<class TFact, class... TTables>
class TWorldFeedbackStep final
{
	static_assert(std::is_trivially_copyable_v<TFact> && std::is_trivially_copy_assignable_v<TFact>
		&& !std::is_pointer_v<TFact> && !std::ranges::view<TFact>);
	using E = EScheduledSceneType;
	using FResult = FScheduledSceneResult3d;

public:
	class FSink final
	{
		friend class TWorldFeedbackStep;
		explicit FSink(TWorldFeedbackStep& Owner) : Rows(Owner.Rows.get(), Owner.Limit), Count(Owner.Count) {}
		std::span<TFact> Rows;
		std::size_t& Count;
		bool Overflow{};

	public:
		FSink(const FSink&) = delete;
		FSink& operator=(const FSink&) = delete;

		[[nodiscard]] std::size_t Remaining() const noexcept { return Rows.size() - Count; }
		[[nodiscard]] bool Append(const TFact& Fact) noexcept
		{
			if (!Remaining()) { Overflow = true; return false; }
			Rows[Count++] = Fact;
			return true;
		}
	};

	TWorldFeedbackStep(TControlStep<TTables...>& InDriver, std::size_t Readers, std::size_t MaxFacts)
		: Driver(InDriver), Acknowledged(Readers), Limit(MaxFacts),
		  Rows(std::make_unique_for_overwrite<TFact[]>(MaxFacts)) {}
	TWorldFeedbackStep(const TWorldFeedbackStep&) = delete;
	TWorldFeedbackStep& operator=(const TWorldFeedbackStep&) = delete;

	[[nodiscard]] std::size_t Capacity() const noexcept { return Limit; }
	[[nodiscard]] std::size_t PendingReaders() const noexcept { return Pending; }
	[[nodiscard]] std::uint64_t PendingStep() const noexcept { return Pending ? Published : 0; }

	[[nodiscard]] bool IsPending(std::size_t Reader, std::uint64_t Step) const noexcept
	{
		return Pending && Published == Step && Reader < Acknowledged.size() && Acknowledged[Reader] != Step;
	}

	/// Check the bound against Capacity before Advance. Even an ignored overflow
	/// inside Write or Deliver fails the writer and halts the world.
	template<class FCurrent, class FWrite, class FDeliver>
	[[nodiscard]] FResult Advance(const FFrameAdvance& Host, std::uint64_t Step,
		FCurrent&& Current, FWrite&& Write, FDeliver&& Deliver, const FSceneInput3d& Input = {})
	{
		if (Busy || Pending) { return { E::Busy }; }
		if (Acknowledged.empty()) { return { E::PreparationRejected }; }
		FGuard Guard(Busy);
		return Finish(Step, Driver.Advance(Host, Step, Current, [&](auto Due, auto Tickets, const TTables&... Tables)
		{
			// Rejected advances during repair must preserve the previous candidate.
			Count = 0;
			FSink Sink(*this);
			return Write(Sink, Due, Tickets, Tables...) && !Sink.Overflow;
		}, [&](auto Events)
		{
			FSink Sink(*this);
			return Deliver(Sink, Events) && !Sink.Overflow;
		}, Input));
	}

	[[nodiscard]] FResult RetryPublication(std::uint64_t Step)
	{
		if (Busy || Pending) { return { E::Busy }; }
		FGuard Guard(Busy);
		return Finish(Step, Driver.RetryPublication(Step));
	}

	[[nodiscard]] bool Abort(std::uint64_t Step)
	{
		return !Busy && !Pending && Driver.Abort(Step);
	}

	/// Success acknowledges this reader only. False or an exception keeps the
	/// entire batch pending for that reader. Consumers must stage or deduplicate
	/// their own side effects. Empty batches also require acknowledgment.
	template<class FRead>
	[[nodiscard]] bool Consume(std::size_t Reader, const std::uint64_t Step, FRead&& Read)
	{
		if (Busy || !IsPending(Reader, Step)) { return false; }
		FGuard Guard(Busy);
		if (!Read(Step, std::span<const TFact>{ Rows.get(), Count })) { return false; }
		Acknowledged[Reader] = Step;
		--Pending;
		return true;
	}

private:
	struct FGuard
	{
		bool& Flag;
		explicit FGuard(bool& InFlag) : Flag(InFlag) { Flag = true; }
		~FGuard() { Flag = false; }
	};

	FResult Finish(std::uint64_t Step, FResult Result) noexcept
	{
		if (Result.Status == E::Committed)
		{
			Published = Step;
			Pending = Acknowledged.size();
		}
		return Result;
	}

	TControlStep<TTables...>& Driver;
	std::vector<std::uint64_t> Acknowledged;
	const std::size_t Limit;
	std::unique_ptr<TFact[]> Rows;
	std::size_t Count{}, Pending{};
	std::uint64_t Published{};
	bool Busy{};
};

} // namespace Maho::Simulation
