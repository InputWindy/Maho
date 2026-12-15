/// @file Confirm prepared control inputs with the scheduled world's publication.
#pragma once

#include <GameWorld/ControlCommands.h>
#include <GameWorld/ControlValues.h>
#include <GameWorld/ScheduledSceneStep3d.h>

#include <array>
#include <tuple>
#include <utility>

namespace Maho::Simulation
{

/// Exclusive submit-thread borrow. The scheduled driver and all distinct tables
/// outlive this object. No independent advancement or table completion, including
/// inside callbacks. Join readers before transitions. Never retain callback views.
/// BeginStep, submit and Prepare each table before Advance. Waiting and pre-write
/// rejections preserve the snapshot. Abort allows structural edits and another
/// preparation of that same step. After writes, only RetryPublication may repair
/// a failed publication. Halted requires discarding the unpublished world.
template<class... TTables>
class TControlStep final
{
	static_assert(sizeof...(TTables) > 0);
	using E = EScheduledSceneType;
	using FResult = FScheduledSceneResult3d;

public:
	TControlStep(FScheduledSceneStep3d& InDriver, TTables&... Inputs)
		: Driver(InDriver), Tables(Inputs...), Unique(Distinct(Inputs...)) {}
	TControlStep(const TControlStep&) = delete;
	TControlStep& operator=(const TControlStep&) = delete;

	/// Write(Due, Tickets, const Tables&...) follows structural acceptance.
	/// Resolve current ECS handles here. Deliver(Events) runs at the boundary.
	template<class FCurrent, class FWrite, class FDeliver>
	[[nodiscard]] FResult Advance(const FFrameAdvance& Host, std::uint64_t Step,
		FCurrent&& Current, FWrite&& Write, FDeliver&& Deliver, const FSceneInput3d& Input = {})
	{
		if (Busy) { return { E::Busy }; }
		if (Halted) { return { E::Halted }; }
		if (RepairStep) { return { E::Repair }; }
		if (!Ready(Step)) { return { E::PreparationRejected }; }
		return Attempt(Step, [&]
		{
			return Driver.Advance(Host, Step, Current, [&](auto Due, auto Tickets)
			{
				return Ready(Step) && std::apply([&](const auto&... Inputs)
				{
					return Write(Due, Tickets, Inputs...);
				}, Tables) && Ready(Step);
			}, [&](auto Events) { return Deliver(Events) && Ready(Step); }, Input);
		});
	}

	[[nodiscard]] FResult RetryPublication(std::uint64_t Step)
	{
		if (Halted) { return { E::Halted }; }
		if (Busy || !RepairStep) { return { E::Busy }; }
		if (Step != RepairStep) { return { E::WrongStep }; }
		if (!Ready(Step)) { return { E::Busy }; }
		return Attempt(Step, [&] { return Driver.RetryPublication(Step); });
	}

	[[nodiscard]] bool Abort(std::uint64_t Step)
	{
		if (Busy || Halted || RepairStep || !Ready(Step)) { return false; }
		Halted = !std::apply([](auto&... Inputs) { return (Inputs.Abort() && ...); }, Tables);
		return !Halted;
	}

private:
	static bool Distinct(const TTables&... Inputs)
	{
		const std::array Owners{ &Inputs.Authority()... };
		for (std::size_t I = 1; I < Owners.size(); ++I)
		{
			for (std::size_t J = 0; J < I; ++J)
			{
				if (Owners[I] == Owners[J]) { return false; }
			}
		}
		return true;
	}

	[[nodiscard]] bool Ready(std::uint64_t Step) const
	{
		return Unique && std::apply([Step](const auto&... Inputs)
		{
			return ((Inputs.IsPrepared() && Inputs.Authority().Step() == Step
				&& Inputs.Authority().CanFinish()) && ...);
		}, Tables);
	}

	template<class FRun>
	FResult Attempt(std::uint64_t Step, FRun&& Run)
	{
		Busy = true;
		struct FGuard
		{
			bool& Flag;
			~FGuard() { Flag = false; }
		} Guard{ Busy };

		try
		{
			auto Result = Run();
			if (Result.Status == E::Repair) { RepairStep = Step; }
			if (Result.Status == E::Committed)
			{
				// With exclusive access, preflight makes every completion non-failing.
				if (!Ready(Step) || !std::apply([](auto&... Inputs) { return (Inputs.Commit() && ...); }, Tables))
				{
					Result.Status = E::Halted;
				}
				RepairStep = 0;
			}
			Halted = Result.Status == E::Halted;
			return Result;
		}
		catch (...)
		{
			Halted = true;
			return { E::Halted };
		}
	}

	FScheduledSceneStep3d& Driver;
	std::tuple<TTables&...> Tables;
	const bool Unique;
	std::uint64_t RepairStep{};
	bool Busy{}, Halted{};
};

} // namespace Maho::Simulation
