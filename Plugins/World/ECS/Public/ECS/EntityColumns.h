/// @file Reusable synchronous column plan for whole chunks or selected identities.
#pragma once

#include <ECS/EntityActiveSet.h>
#include <ECS/EntityQuery.h>

namespace Maho
{

struct FEntityColumnStats
{
	std::size_t InputRows = 0;   ///< Selected input only, before validation.
	std::size_t LocatedRows = 0; ///< Live input identities, including duplicates.
	std::size_t CandidateChunks = 0; ///< Before filtering for a selection, after filtering for a full query.
	std::size_t BoundChunks = 0;
	std::size_t Ranges = 0;
	std::size_t Rows = 0;
	std::size_t ReservedBytes = 0; ///< Plan-owned vector capacities, excluding the registry cache.
};

/// One owner per plan. Serialize collection and journal access, and keep the
/// structure stable through every callback. A slice expires on callback return.
/// Either own the phase exclusively or declare claims on the surrounding task.
/// The owner separately declares any external resources and structural barriers.
template <typename... TAccesses> requires Detail::CChunkAccesses<TAccesses...>
class TEntityColumns
{
	using FBuilder = FEntityQueryBuilder;

public:
	explicit TEntityColumns(const FBuilder& Query)
		: Registry(*Query.Registry)
		, All(Query.WithAllTypes)
		, None(Query.WithNoneTypes)
		, Any(Query.WithAnyTypes)
	{
		(FBuilder::AppendChunkAccess<TAccesses>(All, Written), ...);
		Changed.reserve(Query.ChangedTypes.size());
		for (std::size_t I = 0; I < Query.ChangedTypes.size(); ++I)
		{
			// Testing a write stamp requires both column presence and a read claim.
			Detail::PushUnique(All, Query.ChangedTypes[I]);
			Changed.push_back({ Query.ChangedTypes[I], Query.ChangedSince[I] });
		}
		Metrics.ReservedBytes = ReservedBytes();
	}

	TEntityColumns(const TEntityColumns&) = delete;
	TEntityColumns& operator=(const TEntityColumns&) = delete;

	/// Reserve sparse input rows and full-query views independently.
	void Reserve(std::size_t Rows, std::size_t Chunks)
	{
		if (!bBusy)
		{
			Locations.reserve(Rows);
			Views.reserve(Chunks);
			Metrics.ReservedBytes = ReservedBytes();
		}
	}

	void DeclareClaims(FTaskBuilder& Builder) const
	{
		Detail::DeclareComponentClaims(Builder, Registry, All, Written);
	}

	[[nodiscard]] const FEntityColumnStats& Stats() const noexcept { return Metrics; }

	/// Returns false only on reentry. Exceptions propagate, leaving existing write intents intact.
	template <typename Fn>
	[[nodiscard]] bool ForEachChunk(Fn&& Body)
	{
		if (bBusy)
		{
			return false;
		}
		const FRun Run(*this);
		Registry.QueryChunksRaw(Description(), Views);
		Metrics.CandidateChunks = Views.size();
		for (const auto& View : Views)
		{
			InvokeFull(View, Body);
		}
		return true;
	}

	/// Input identities must belong to this registry. Ignore any historical
	/// location and resolve the current occupant in the protected phase.
	template <typename Fn>
	[[nodiscard]] bool ForEachSelected(std::span<const FActiveEntity> Selection, Fn&& Body)
	{
		if (bBusy)
		{
			return false;
		}
		const FRun Run(*this);
		Locate(Selection);
		const auto Desc = Description();
		std::span<const FChangeLocation> Remaining = Locations;
		while (!Remaining.empty())
		{
			std::size_t Count = 1;
			while (Count < Remaining.size() && SameChunk(Remaining.front(), Remaining[Count]))
			{
				++Count;
			}
			++Metrics.CandidateChunks;
			const auto Rows = Remaining.first(Count);
			FEntityChunkView View{};
			if (FBuilder::QuerySelectedChunk(Registry, Desc, Rows, View))
			{
				if (Count == View.Count())
				{
					InvokeFull(View, Body);
				}
				else
				{
					InvokeRanges(View, Rows, Body);
				}
			}
			Remaining = Remaining.subspan(Count);
		}
		return true;
	}

private:
	struct FRun
	{
		TEntityColumns& Plan;
		explicit FRun(TEntityColumns& Owner) noexcept : Plan(Owner)
		{
			Plan.bBusy = true;
			Plan.Metrics = { .ReservedBytes = Plan.Metrics.ReservedBytes };
		}

		~FRun()
		{
			Plan.Views.clear();
			Plan.Locations.clear();
			Plan.Metrics.ReservedBytes = Plan.ReservedBytes();
			Plan.bBusy = false;
		}
	};

	[[nodiscard]] std::size_t ReservedBytes() const noexcept
	{
		return (All.capacity() + None.capacity() + Any.capacity() + Written.capacity()) * sizeof(const void*)
			+ Changed.capacity() * sizeof(FChangeFilterDesc)
			+ Locations.capacity() * sizeof(FChangeLocation) + Views.capacity() * sizeof(FEntityChunkView);
	}

	[[nodiscard]] FEntityQueryDesc Description() const noexcept
	{
		return { All, None, Any, Changed, Written };
	}

	static bool SameChunk(const FChangeLocation& A, const FChangeLocation& B) noexcept
	{
		return A.ArchetypeId == B.ArchetypeId && A.ChunkIndex == B.ChunkIndex;
	}

	static bool Before(const FChangeLocation& A, const FChangeLocation& B) noexcept
	{
		if (A.ArchetypeId != B.ArchetypeId)
		{
			return A.ArchetypeId < B.ArchetypeId;
		}
		return A.ChunkIndex != B.ChunkIndex ? A.ChunkIndex < B.ChunkIndex : A.RowIndex < B.RowIndex;
	}

	void Locate(std::span<const FActiveEntity> Selection)
	{
		Metrics.InputRows = Selection.size();
		Locations.reserve(Selection.size());
		bool bStrictlyOrdered = true;
		for (const auto& Input : Selection)
		{
			FChangeLocation Current;
			if (Registry.LocateEntity(Input.Entity, Current))
			{
				if (bStrictlyOrdered && !Locations.empty() && !Before(Locations.back(), Current))
				{
					bStrictlyOrdered = false;
				}
				Locations.push_back(Current);
			}
		}
		Metrics.LocatedRows = Locations.size();
		if (!bStrictlyOrdered)
		{
			if (!std::is_sorted(Locations.begin(), Locations.end(), Before))
			{
				std::sort(Locations.begin(), Locations.end(), Before);
			}
			// A stable physical row identifies exactly one live entity.
			const auto Last = std::unique(Locations.begin(), Locations.end(),
				[](const FChangeLocation& A, const FChangeLocation& B)
				{
					return SameChunk(A, B) && A.RowIndex == B.RowIndex;
				});
			Locations.erase(Last, Locations.end());
		}
	}

	template <typename Fn>
	void InvokeFull(const FEntityChunkView& View, Fn& Body)
	{
		++Metrics.BoundChunks;
		++Metrics.Ranges;
		Metrics.Rows += View.Count();
		FBuilder::InvokeChunkWithSpans<TAccesses...>(Body, View);
	}

	template <typename Fn>
	void InvokeRanges(const FEntityChunkView& View, std::span<const FChangeLocation> Rows, Fn& Body)
	{
		++Metrics.BoundChunks;
		const auto Slice = [&](FEntityChunkInfo Info, auto... Columns)
		{
			for (std::size_t I = 0; I < Rows.size();)
			{
				const auto Start = Rows[I].RowIndex;
				std::size_t End = I + 1;
				while (End < Rows.size() && Rows[End].RowIndex == Rows[End - 1].RowIndex + 1)
				{
					++End;
				}
				const auto Count = End - I;
				++Metrics.Ranges;
				Metrics.Rows += Count;
				Body(FEntityChunkInfo{ Info.Entities.subspan(Start, Count), Info.ArchetypeId },
					Columns.Subspan(Start, Count)...);
				I = End;
			}
		};
		FBuilder::InvokeChunkWithSpans<TAccesses...>(Slice, View);
	}

	IECSRegistry& Registry;
	std::vector<const void*> All, None, Any, Written;
	std::vector<FChangeFilterDesc> Changed;
	std::vector<FChangeLocation> Locations;
	std::vector<FEntityChunkView> Views;
	FEntityColumnStats Metrics;
	bool bBusy = false;
};

} // namespace Maho
