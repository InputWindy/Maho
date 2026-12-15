/// @file Incremental group importance and scheduled ECS columns. See docs/ME05_LOD.md.
#pragma once

#include <ECS/EntityColumns.h>
#include <GameWorld/SimulationDynamicTree.h>
#include <GameWorld/SimulationSchedule.h>

#include <optional>
#include <tuple>

namespace Maho::Simulation
{

struct FSimulationBand
{
	double Enter{};
	double Exit{};
	std::uint32_t Period{};
};

struct FSimulationLODStats
{
	std::size_t ReservedBytes{};
	std::size_t NodeVisits{}; // Includes subtree roots tested and rejected.
	std::size_t Candidates{};
	std::size_t Reevaluated{};
	std::size_t RateChanges{};
};

/// Single writer. Give the wheel exclusive control over time and this controller
/// exclusive control over lifetime and rate of the handles it registers.
class FSimulationLOD
{
	using FIndex = std::uint32_t;
	static constexpr auto None = ScheduleDetail::None;
	using FInterest = std::optional<FVec3d>;

	struct FGroup
	{
		FBox3d Bounds;
		FScheduleHandle Handle;
		FIndex Leaf{};
		FIndex Spatial = None;
		FIndex Promotion = None;

		[[nodiscard]] FIndex Effective() const noexcept { return (std::min)(Spatial, Promotion); }
	};
	struct FEdit
	{
		FIndex Index;
		FIndex Spatial;
	};

public:
	FSimulationLOD(FSimulationSchedule& Schedule, FIndex MaxGroups, std::span<const FSimulationBand> Levels)
		: Wheel(Schedule), Bands(Levels.begin(), Levels.end())
	{
		if (!Wheel.IsValid() || MaxGroups != Wheel.GroupCapacity() || Bands.empty() || Bands.size() >= None)
		{
			return;
		}
		for (std::size_t I = 0; I < Bands.size(); ++I)
		{
			const auto& B = Bands[I];
			if (!std::isfinite(B.Enter) || !std::isfinite(B.Exit) || B.Enter < 0 || B.Exit < B.Enter
				|| !B.Period || B.Period > Wheel.WheelSteps()) { return; }
			if (I && (Bands[I - 1].Enter >= B.Enter || Bands[I - 1].Exit >= B.Exit
				|| Bands[I - 1].Period > B.Period)) { return; }
		}
		if (!Tree.Reserve(MaxGroups)) { return; }
		Groups.resize(MaxGroups);
		Changes.reserve(MaxGroups);
		Metrics.ReservedBytes = Tree.ReservedBytes() + Bands.capacity() * sizeof(FSimulationBand)
			+ Groups.capacity() * sizeof(FGroup) + Changes.capacity() * sizeof(FEdit);
		bValid = true;
	}
	FSimulationLOD(const FSimulationLOD&) = delete;
	FSimulationLOD& operator=(const FSimulationLOD&) = delete;

	[[nodiscard]] bool IsValid() const noexcept { return bValid; }
	[[nodiscard]] const FSimulationLODStats& Stats() const noexcept { return Metrics; }
	[[nodiscard]] bool Contains(FScheduleHandle H) const noexcept
	{
		return H.Index < Groups.size() && Groups[H.Index].Handle == H && Wheel.Contains(H);
	}

	/// nullopt is stale or foreign. Bands.size() denotes a sleeping group.
	[[nodiscard]] std::optional<FIndex> Band(FScheduleHandle H) const noexcept
	{
		if (!Contains(H)) { return {}; }
		const auto Level = Groups[H.Index].Effective();
		return Level == None ? static_cast<FIndex>(Bands.size()) : Level;
	}

	[[nodiscard]] FScheduleHandle Register(FScheduleKey Key, FBox3d Bounds, FAdvancePolicy Policy = {})
	{
		ResetStats();
		if (!bValid || Wheel.IsPrepared() || !Bounds.IsValid() || Policy.Type == EAdvanceType::EventDriven)
		{
			return {};
		}
		const auto Spatial = Classify(Nearest(Bounds, Interest), None);
		const auto H = Wheel.Register(Key, { Period(Spatial) }, Policy);
		if (!H.IsValid()) { return {}; }
		// Direct wheel cancellation may leave a retired leaf. A reused
		// slot must never have two spatial references to its new owner.
		const auto& Retired = Groups[H.Index];
		if (Retired.Handle.IsValid()) { Tree.Remove(Retired.Leaf); }
		const auto Leaf = Tree.Insert(H.Index, Bounds);
		Groups[H.Index] = { Bounds, H, static_cast<FIndex>(Leaf), Spatial };
		return H;
	}

	[[nodiscard]] bool Cancel(FScheduleHandle H)
	{
		ResetStats();
		if (!Contains(H) || !Wheel.Cancel(H)) { return false; }
		Tree.Remove(Groups[H.Index].Leaf);
		Groups[H.Index] = {};
		return true;
	}

	[[nodiscard]] bool SetInterest(FVec3d Point) { return Move(Point); }
	[[nodiscard]] bool ClearInterest() { return Move(std::nullopt); }
	[[nodiscard]] bool Wake(FScheduleHandle H)
	{
		ResetStats();
		return Contains(H) && Wheel.Wake(H);
	}
	[[nodiscard]] bool Promote(FScheduleHandle H, FIndex Level)
	{
		ResetStats();
		return Level < Bands.size() && SetPromotion(H, Level);
	}
	[[nodiscard]] bool ClearPromotion(FScheduleHandle H)
	{
		ResetStats();
		return SetPromotion(H, None);
	}

	[[nodiscard]] bool SetBounds(FScheduleHandle H, FBox3d Bounds)
	{
		ResetStats();
		if (Wheel.IsPrepared() || !Contains(H) || !Bounds.IsValid()) { return false; }
		auto& G = Groups[H.Index];
		if (G.Bounds.Min == Bounds.Min && G.Bounds.Max == Bounds.Max) { return true; }
		const auto Spatial = Classify(Nearest(Bounds, Interest), G.Spatial);
		if (!Apply(G, Spatial, G.Promotion)) { return false; }
		Tree.Refit(G.Leaf, Bounds);
		G.Bounds = Bounds;
		return true;
	}

private:
	void ResetStats() noexcept { Metrics = { Metrics.ReservedBytes }; }

	[[nodiscard]] FIndex Period(FIndex Index) const noexcept { return Index == None ? 0 : Bands[Index].Period; }

	// Min/max Euclidean distance to a closed XYZ box. Scaled hypot avoids
	// squaring large absolute-coordinate deltas and tiny nonzero radii.
	[[nodiscard]] static double Nearest(const FBox3d& B, const FInterest& P) noexcept
	{
		if (!P) { return std::numeric_limits<double>::infinity(); }
		const auto Gap = [](double X, double Lo, double Hi) { return X - std::clamp(X, Lo, Hi); };
		return std::hypot(std::hypot(Gap(P->X, B.Min.X, B.Max.X), Gap(P->Y, B.Min.Y, B.Max.Y)),
			Gap(P->Z, B.Min.Z, B.Max.Z));
	}
	[[nodiscard]] static double Farthest(const FBox3d& B, const FInterest& P) noexcept
	{
		if (!P) { return std::numeric_limits<double>::infinity(); }
		const auto Gap = [](double X, double Lo, double Hi)
		{
			return (std::max)(std::abs(X - Lo), std::abs(X - Hi));
		};
		return std::hypot(std::hypot(Gap(P->X, B.Min.X, B.Max.X), Gap(P->Y, B.Min.Y, B.Max.Y)),
			Gap(P->Z, B.Min.Z, B.Max.Z));
	}

	[[nodiscard]] FIndex Classify(double Distance, FIndex Previous) noexcept
	{
		++Metrics.Reevaluated;
		for (FIndex I = 0; I < Bands.size(); ++I)
		{
			if (Distance <= (I < Previous ? Bands[I].Enter : Bands[I].Exit)) { return I; }
		}
		return None;
	}

	// Every threshold comparison is unchanged if the union of both endpoint
	// distance intervals lies wholly on one side of that threshold.
	[[nodiscard]] bool MayChange(const FBox3d& Box, const FInterest& Next) const noexcept
	{
		const auto Low = (std::min)(Nearest(Box, Interest), Nearest(Box, Next));
		if (Low > Bands.back().Exit) { return false; }
		const auto High = (std::max)(Farthest(Box, Interest), Farthest(Box, Next));
		for (const auto& B : Bands)
		{
			if ((Low <= B.Enter && B.Enter < High) || (Low <= B.Exit && B.Exit < High)) { return true; }
		}
		return false;
	}

	bool Move(const FInterest& Next)
	{
		ResetStats();
		if (!bValid || Wheel.IsPrepared() || (Next && !Next->IsFinite())) { return false; }
		if (Interest == Next) { return true; }
		Changes.clear();
		const auto Entry = [&](const FBox3d& Box)
		{
			++Metrics.NodeVisits;
			return MayChange(Box, Next) ? 0.0 : 1.0;
		};
		const auto Refused = [&](std::size_t I)
		{
			++Metrics.Candidates;
			const auto& G = Groups[I];
			const auto Before = Nearest(G.Bounds, Interest);
			const auto After = Nearest(G.Bounds, Next);
			for (FIndex J = 0; J < Bands.size(); ++J)
			{
				const auto Threshold = J < G.Spatial ? Bands[J].Enter : Bands[J].Exit;
				if ((Before <= Threshold) == (After <= Threshold)) { continue; }
				const auto Spatial = Classify(After, G.Spatial);
				if (Spatial != G.Spatial)
				{
					const auto Level = (std::min)(Spatial, G.Promotion);
					if (!Wheel.CanSetRate(G.Handle, { Period(Level) })) { return true; }
					Changes.push_back({ static_cast<FIndex>(I), Spatial });
				}
				break;
			}
			return false;
		};
		if (Tree.Visit(0.0, nullptr, Entry, Refused)) { return false; }
		// The whole set was checked before the first rate edit. There is no
		// user code, allocation, change of owner or step between these passes.
		for (const auto& Edit : Changes)
		{
			auto& G = Groups[Edit.Index];
			if (!Apply(G, Edit.Spatial, G.Promotion)) { return false; }
		}
		Interest = Next;
		return true;
	}

	bool SetPromotion(FScheduleHandle H, FIndex Level)
	{
		if (Wheel.IsPrepared() || !Contains(H)) { return false; }
		auto& G = Groups[H.Index];
		return Apply(G, G.Spatial, Level);
	}

	bool Apply(FGroup& G, FIndex Spatial, FIndex Promotion)
	{
		const auto Old = Period(G.Effective());
		const auto New = Period((std::min)(Spatial, Promotion));
		if (Old != New)
		{
			FScheduleKey Key{};
			std::uint64_t Last{};
			if (!Wheel.Describe(G.Handle, Key, Last) || !Wheel.SetRate(G.Handle, { New })) { return false; }
			// Oscillating periods must not continually push overdue work away.
			// A genuine return from sleep keeps its staggered first deadline.
			if (Old && New && Wheel.CompletedStep() - Last >= New - 1 && !Wheel.Wake(G.Handle)) { return false; }
			++Metrics.RateChanges;
		}
		G.Spatial = Spatial;
		G.Promotion = Promotion;
		return true;
	}

	FSimulationSchedule& Wheel;
	std::vector<FSimulationBand> Bands;
	SpatialDetail::FDynamicSpatialTree Tree;
	std::vector<FGroup> Groups;
	std::vector<FEdit> Changes;
	FInterest Interest;
	FSimulationLODStats Metrics;
	bool bValid{};
};

/// Common timing contract of one batch. Use Resolve and the schedule's
/// logical Due() list for group-specific reasons or conflict ordering.
struct FScheduleWindow
{
	std::uint64_t LastStep{};
	std::uint64_t TargetStep{};
	FAdvancePolicy Policy{};

	[[nodiscard]] std::uint64_t IntervalCount() const noexcept { return Interval().IntervalCount(); }
	template<class TVisit>
	[[nodiscard]] bool ForEachInterval(TVisit&& Visit) const { return Interval().ForEachInterval(Visit); }

private:
	[[nodiscard]] FScheduleDue Interval() const noexcept { return { {}, {}, LastStep, TargetStep, Policy }; }
};

struct FScheduledEntityStats : FEntityColumnStats
{
	std::size_t DueGroups{};
	std::size_t Windows{};
};

/// A group owns a chain of full entity identities. A second index enforces
/// single membership per system. Neither structure contains an ECS location.
class FScheduledEntities
{
	using FIndex = std::uint32_t;
	static constexpr auto None = ScheduleDetail::None;

	struct FGroup
	{
		FScheduleHandle Handle{};
		std::uint64_t System{};
		FIndex Head = None;
		FIndex Count{};
	};
	struct FMember
	{
		FEntity Entity;
		FIndex Group{};
		FIndex Prev = None;
		FIndex Next = None;
		FIndex Collision = None;
	};

public:
	FScheduledEntities(FSimulationSchedule& Schedule, IECSRegistry& InRegistry, FIndex MaxGroups,
		FIndex MaxMembers, FIndex MaxSelected)
		: Wheel(Schedule), Registry(InRegistry), Limit(MaxSelected), Groups(MaxGroups),
		  Members(MaxMembers), Heads(MaxMembers, None)
	{
		for (auto I = MaxMembers; I > 0; --I)
		{
			Members[I - 1].Next = Free;
			Free = I - 1;
		}
		Batch.reserve((std::min)(MaxGroups, Limit));
		Selection.reserve(Limit);
		Metrics.ReservedBytes = Groups.capacity() * sizeof(FGroup) + Members.capacity() * sizeof(FMember)
			+ Heads.capacity() * sizeof(FIndex) + Batch.capacity() * sizeof(const FScheduleDue*)
			+ Selection.capacity() * sizeof(FActiveEntity);
	}
	FScheduledEntities(const FScheduledEntities&) = delete;
	FScheduledEntities& operator=(const FScheduledEntities&) = delete;

	[[nodiscard]] bool IsValid() const noexcept { return Wheel.IsValid() && Groups.size() == Wheel.GroupCapacity(); }
	[[nodiscard]] const FScheduledEntityStats& Stats() const noexcept { return Metrics; }

	[[nodiscard]] bool Add(FScheduleHandle H, FEntity Entity)
	{
		FScheduleKey Key{};
		std::uint64_t Last{};
		if (bBusy || !IsValid() || Free == None || Wheel.IsPrepared() || !Wheel.Describe(H, Key, Last)
			|| !Registry.IsAlive(Entity) || Find(Key.System, Entity) != None) { return false; }
		auto& G = Groups[H.Index];
		if (G.Count && G.Handle != H) { return false; }
		const auto I = Free;
		Free = Members[I].Next;
		auto& Head = Heads[Hash(Key.System, Entity)];
		Members[I] = { Entity, H.Index, None, G.Head, Head };
		if (G.Head != None) { Members[G.Head].Prev = I; }
		G.Handle = H;
		G.System = Key.System;
		G.Head = Head = I;
		++G.Count;
		return true;
	}

	/// Removal accepts a retired handle only for its own remaining identities.
	[[nodiscard]] bool Remove(FScheduleHandle H, FEntity Entity)
	{
		if (!Editable(H)) { return false; }
		const auto I = Find(Groups[H.Index].System, Entity);
		if (I == None || Members[I].Group != H.Index) { return false; }
		Erase(I);
		return true;
	}
	[[nodiscard]] bool RemoveGroup(FScheduleHandle H)
	{
		if (!Editable(H)) { return false; }
		auto& G = Groups[H.Index];
		while (G.Head != None) { Erase(G.Head); }
		return true;
	}
	[[nodiscard]] FScheduleHandle Resolve(std::uint64_t System, FEntity Entity) const noexcept
	{
		const auto I = Find(System, Entity);
		if (I == None || !Registry.IsAlive(Entity)) { return {}; }
		const auto H = Groups[Members[I].Group].Handle;
		return Wheel.Contains(H) ? H : FScheduleHandle{};
	}

	/// Preflight each system before starting any writes in a multi-plan step.
	[[nodiscard]] bool CanSelect(std::uint64_t System) const
	{
		if (!IsValid() || bBusy || !Wheel.IsPrepared()) { return false; }
		auto Remaining = Limit;
		for (const auto& Row : DueFor(System))
		{
			const auto& G = Groups[Row.Handle.Index];
			if (G.Count > Remaining || (G.Count && G.Handle != Row.Handle)) { return false; }
			Remaining -= G.Count;
		}
		return true;
	}

	/// Plan must belong to Registry. Reserve its sparse capacity before use.
	/// Keep schedule, membership and ECS structure frozen until return. The
	/// callback receives physically contiguous rows for order-independent work.
	template<class... TAccess, class TBody>
	[[nodiscard]] bool ForEachSelected(std::uint64_t System, TEntityColumns<TAccess...>& Plan, TBody&& Body)
	{
		if (bBusy) { return false; }
		const auto Bytes = Metrics.ReservedBytes;
		Metrics = {};
		Metrics.ReservedBytes = Bytes;
		if (!Plan.BelongsTo(Registry) || !CanSelect(System)) { return false; }
		struct FRun
		{
			FScheduledEntities& Owner;
			~FRun() { Owner.Batch.clear(); Owner.Selection.clear(); Owner.bBusy = false; }
		} Run{ *this };
		bBusy = true;
		for (const auto& Row : DueFor(System))
		{
			++Metrics.DueGroups;
			if (Groups[Row.Handle.Index].Count) { Batch.push_back(&Row); }
		}
		const auto Window = [](const FScheduleDue* Row)
		{
			return std::tie(Row->LastStep, Row->TargetStep, Row->Policy.Type, Row->Policy.MaxSubstep);
		};
		const auto Before = [&](const auto* A, const auto* B) { return Window(A) < Window(B); };
		if (!std::is_sorted(Batch.begin(), Batch.end(), Before)) { std::sort(Batch.begin(), Batch.end(), Before); }
		for (std::size_t I = 0; I < Batch.size();)
		{
			const auto* First = Batch[I];
			Selection.clear();
			do
			{
				const auto& G = Groups[Batch[I++]->Handle.Index];
				for (auto J = G.Head; J != None; J = Members[J].Next)
				{
					Selection.push_back({ Members[J].Entity, {} });
				}
			}
			while (I < Batch.size() && Window(Batch[I]) == Window(First));
			const FScheduleWindow Interval{ First->LastStep, First->TargetStep, First->Policy };
			if (!Plan.ForEachSelected(Selection, [&](FEntityChunkInfo Info, auto... Columns)
			{
				Body(Interval, Info, Columns...);
			})) { return false; }
			++Metrics.Windows;
			const auto& Stats = Plan.Stats();
			Metrics.InputRows += Stats.InputRows;
			Metrics.LocatedRows += Stats.LocatedRows;
			Metrics.CandidateChunks += Stats.CandidateChunks;
			Metrics.BoundChunks += Stats.BoundChunks;
			Metrics.Ranges += Stats.Ranges;
			Metrics.Rows += Stats.Rows;
		}
		return true;
	}

private:
	[[nodiscard]] bool Editable(FScheduleHandle H) const noexcept
	{
		return !bBusy && !Wheel.IsPrepared() && H.Index < Groups.size() && H.IsValid()
			&& Groups[H.Index].Handle == H;
	}

	[[nodiscard]] std::span<const FScheduleDue> DueFor(std::uint64_t System) const
	{
		const auto Rows = Wheel.Due();
		const auto First = std::lower_bound(Rows.begin(), Rows.end(), System,
			[](const auto& Row, auto Id) { return Row.Key.System < Id; });
		const auto End = std::upper_bound(First, Rows.end(), System,
			[](auto Id, const auto& Row) { return Id < Row.Key.System; });
		return { First, End };
	}

	[[nodiscard]] std::size_t Hash(std::uint64_t System, FEntity Entity) const noexcept
	{
		return ScheduleDetail::Mix(System ^ Maho::Detail::MixEntityIdentity(Entity)) % Heads.size();
	}
	[[nodiscard]] FIndex Find(std::uint64_t System, FEntity Entity) const noexcept
	{
		if (Heads.empty()) { return None; }
		for (auto I = Heads[Hash(System, Entity)]; I != None; I = Members[I].Collision)
		{
			const auto& M = Members[I];
			if (M.Entity == Entity && Groups[M.Group].System == System) { return I; }
		}
		return None;
	}

	void Erase(FIndex I)
	{
		auto& M = Members[I];
		auto& G = Groups[M.Group];
		auto* Link = &Heads[Hash(G.System, M.Entity)];
		while (*Link != I) { Link = &Members[*Link].Collision; }
		*Link = M.Collision;
		if (M.Prev == None) { G.Head = M.Next; }
		else { Members[M.Prev].Next = M.Next; }
		if (M.Next != None) { Members[M.Next].Prev = M.Prev; }
		--G.Count;
		M.Next = Free;
		Free = I;
	}

	FSimulationSchedule& Wheel;
	IECSRegistry& Registry;
	const FIndex Limit;
	std::vector<FGroup> Groups;
	std::vector<FMember> Members;
	std::vector<FIndex> Heads;
	std::vector<const FScheduleDue*> Batch;
	std::vector<FActiveEntity> Selection;
	FIndex Free = None;
	FScheduledEntityStats Metrics;
	bool bBusy{};
};

} // namespace Maho::Simulation
