/// @file Shared discovery for consumers with one mutually exclusive classifier.
#pragma once

#include <ECS/EntityActiveSet.h>

namespace Maho
{

struct FEntityRoute
{
	std::uint32_t Consumer = 0;
	EEntityActivityType Activity = EEntityActivityType::Excluded;
};

struct FActiveGroupStats
{
	std::size_t RebuiltConsumers = 0;
	std::size_t BaselineRows = 0;
	std::size_t BaselineChunks = 0;
	std::size_t Records = 0;
	std::size_t FilteredRecords = 0;
	std::size_t ColumnRows = 0;
	std::size_t Retained = 0;
	std::size_t WakeInputs = 0;
	std::size_t Classifications = 0;
	std::size_t Selected = 0;
	std::size_t ReservedBytes = 0;
};

/// A single driver prepares the group before any consumer writes. The classifier
/// must be pure. Watched types include routing dependencies. As for an individual
/// active set, changes to external state require a wake or a new baseline.
class FEntityActiveGroup
{
	using EInput = FEntityActiveSet::EInput;
	using EStatus = EActiveSetStatusType;

	struct FConsumer
	{
		FEntityActiveSet Set;
		bool bEnabled = true;
		bool bRebuild = false;
		bool bFull = false;
	};

public:
	explicit FEntityActiveGroup(std::span<const std::uint32_t> Capacities, std::initializer_list<const void*> Watched)
		: Consumers(Capacities.size())
		, Types(Watched)
	{
		Metrics.ReservedBytes = Consumers.capacity() * sizeof(FConsumer) + Types.capacity() * sizeof(const void*);
		for (std::size_t I = 0; I < Consumers.size(); ++I)
		{
			Consumers[I].Set.Reserve(Capacities[I]);
			Metrics.ReservedBytes += Consumers[I].Set.Stats().ReservedBytes;
		}
	}

	FEntityActiveGroup(const FEntityActiveGroup&) = delete;
	FEntityActiveGroup& operator=(const FEntityActiveGroup&) = delete;

	/// An overflow affects only its consumer. Other consumers may acknowledge
	/// or cancel independently. A malformed route or exception discards the pass.
	template<class Fn>
	[[nodiscard]] EActiveSetStatusType Prepare(IECSRegistry& Registry, Fn&& Classify,
		std::span<const std::span<const FEntity>> Wakes = {})
	{
		if (Outstanding || bPreparing)
		{
			return EStatus::Busy;
		}
		Metrics = { .ReservedBytes = Metrics.ReservedBytes };
		if (!Wakes.empty() && Wakes.size() != Consumers.size())
		{
			return EStatus::InvalidRoute;
		}

		// All readable windows end at the same publication. Their union is
		// exactly the longest readable window, including both ring segments.
		FChangeWindow Longest;
		FChangeCursor Upper;
		for (auto& Consumer : Consumers)
		{
			if (!Consumer.bEnabled)
			{
				continue;
			}
			const auto Window = Registry.ReadChanges(Consumer.Set.Cursor());
			if (const auto Status = FEntityActiveSet::CheckWindow(Window); Status != EStatus::Ready)
			{
				return Status;
			}
			Upper = Window.Upper;
			Consumer.bFull = false;
			Consumer.bRebuild = Window.Status == EChangeStatusType::Rebuild;
			if (Consumer.bRebuild)
			{
				++Metrics.RebuiltConsumers;
			}
			else if (Window.First.size() + Window.Second.size() > Longest.First.size() + Longest.Second.size())
			{
				Longest = Window;
			}
		}

		struct FAttempt
		{
			FEntityActiveGroup& Group;
			~FAttempt()
			{
				Group.bPreparing = false;
				if (!Group.Outstanding)
				{
					for (auto& Consumer : Group.Consumers)
					{
						Consumer.Set.Cancel();
					}
				}
			}
		} Attempt{ *this };
		bPreparing = true;

		const auto Visit = [&](FEntity Entity, EInput Input, std::uint64_t Revision = 0,
			const FConsumer* Owner = nullptr)
		{
			FChangeLocation Location;
			if (!Registry.LocateEntity(Entity, Location))
			{
				return true;
			}
			++Metrics.Classifications;
			const FEntityRoute Route = Classify(static_cast<const IECSRegistry&>(Registry), Entity);
			if (Route.Activity == EEntityActivityType::Excluded)
			{
				return true;
			}
			if (Route.Consumer >= Consumers.size() || Route.Activity > EEntityActivityType::OnChange)
			{
				return false;
			}

			// Filter before deduplication. A stale record in a slow consumer's
			// window cannot claim a row on behalf of a faster consumer.
			auto& Target = Consumers[Route.Consumer];
			if (!Target.bEnabled || Target.bFull || (Owner && Owner != &Target)
				|| (Input == EInput::Baseline && !Target.bRebuild)
				|| (Input == EInput::Changed && (Target.bRebuild || Revision <= Target.Set.Cursor().Revision)))
			{
				return true;
			}
			if (!Target.Set.Select(Entity, Location, Input, Route.Activity))
			{
				Target.bFull = true;
			}
			return true;
		};

		if ((Metrics.RebuiltConsumers && !FEntityActiveSet::Rebuild(Registry, Metrics, Visit))
			|| !FEntityActiveSet::ScanChanges(Registry, Longest, Types, Metrics, Visit))
		{
			return EStatus::InvalidRoute;
		}
		for (std::size_t I = 0; I < Consumers.size(); ++I)
		{
			const auto& Consumer = Consumers[I];
			if (!Consumer.bEnabled)
			{
				continue;
			}
			if (!Consumer.bRebuild)
			{
				for (const auto Entity : Consumer.Set.Continuous)
				{
					++Metrics.Retained;
					if (!Visit(Entity, EInput::Retained, 0, &Consumer))
					{
						return EStatus::InvalidRoute;
					}
				}
			}
			if (!Wakes.empty())
			{
				for (const auto Entity : Wakes[I])
				{
					++Metrics.WakeInputs;
					if (!Visit(Entity, EInput::Wake, 0, &Consumer))
					{
						return EStatus::InvalidRoute;
					}
				}
			}
		}

		auto Result = EStatus::Ready;
		for (auto& Consumer : Consumers)
		{
			if (!Consumer.bEnabled)
			{
				continue;
			}
			if (Consumer.bFull)
			{
				Consumer.Set.Cancel();
				Result = EStatus::CapacityExceeded;
				continue;
			}
			Consumer.Set.Finish(Upper);
			Metrics.Selected += Consumer.Set.Stats().Selected;
			++Outstanding;
		}
		return Result;
	}

	[[nodiscard]] bool IsPrepared(std::size_t I) const noexcept
	{
		return I < Consumers.size() && Consumers[I].Set.bPrepared;
	}

	/// Only valid in the structure-stable phase up to this consumer's Ack/Cancel.
	[[nodiscard]] std::span<const FActiveEntity> Selection(std::size_t I) const noexcept
	{
		return I < Consumers.size() ? Consumers[I].Set.Selection() : std::span<const FActiveEntity>{};
	}

	[[nodiscard]] FChangeCursor Cursor(std::size_t I) const noexcept
	{
		return I < Consumers.size() ? Consumers[I].Set.Cursor() : FChangeCursor{};
	}

	[[nodiscard]] bool Acknowledge(std::size_t I) noexcept
	{
		if (!IsPrepared(I))
		{
			return false;
		}
		--Outstanding;
		return Consumers[I].Set.Acknowledge();
	}

	[[nodiscard]] bool Cancel(std::size_t I) noexcept
	{
		if (!IsPrepared(I))
		{
			return false;
		}
		Consumers[I].Set.Cancel();
		--Outstanding;
		return true;
	}

	[[nodiscard]] bool SetEnabled(std::size_t I, bool Enabled) noexcept
	{
		if (I >= Consumers.size() || Outstanding || bPreparing)
		{
			return false;
		}
		Consumers[I].bEnabled = Enabled;
		return true;
	}

	[[nodiscard]] const FActiveGroupStats& Stats() const noexcept { return Metrics; }

private:
	std::vector<FConsumer> Consumers;
	std::vector<const void*> Types;
	FActiveGroupStats Metrics;
	std::size_t Outstanding = 0;
	bool bPreparing = false;
};

} // namespace Maho
