/// @file Single-writer logical state and independently acknowledged save images.
#pragma once

#include <GameWorld/SpatialSaveFormat.h>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

namespace Maho
{

class FSpatialSaveDirectory
{
public:
	using FValue = std::shared_ptr<const FSpatialObjectState>;
	using FTicket = std::shared_ptr<const FSpatialSave>;
	using FValidator = bool (*)(const FSpatialObjectState&);
	using FRows = std::map<FEntityGuid, FValue>;

private:
	struct FEpoch {};
	using FCapture = std::vector<std::pair<FEntityGuid, FValue>>;
	using FEdges = std::set<std::pair<FEntityGuid, FEntityGuid>>;

public:
	/// All nodes required at commit are staged here. A failed Prepare invalidates Out.
	class FBatch
	{
		friend class FSpatialSaveDirectory;
	public:
		FBatch() = default;
		FBatch(const FBatch&) = delete;
		FBatch& operator=(const FBatch&) = delete;
		[[nodiscard]] std::size_t ChangeCount() const noexcept { return Before.size(); }

	private:
		std::shared_ptr<const FEpoch> Epoch;
		std::uint64_t Revision{};
		FRows After, Before;
		FEdges Children, Referrers;
	};

	explicit FSpatialSaveDirectory(FEntityGuid Id, FWorldGrid3d InGrid = {}, FValidator InValidator = nullptr)
		: World(Id), Layout(InGrid), ValidateState(InValidator) {}

	FSpatialSaveDirectory(const FSpatialSaveDirectory&) = delete;
	FSpatialSaveDirectory& operator=(const FSpatialSaveDirectory&) = delete;

	[[nodiscard]] FEntityGuid WorldId() const noexcept { return World; }
	[[nodiscard]] const FWorldGrid3d& Grid() const noexcept { return Layout; }
	[[nodiscard]] std::uint64_t Revision() const noexcept { return Current; }
	[[nodiscard]] std::uint64_t SavedRevision() const noexcept { return Saved; }
	[[nodiscard]] std::size_t DirtyCount() const noexcept { return Dirty.size(); }
	[[nodiscard]] FValue Find(FEntityGuid Id) const noexcept { return Lookup(Rows, Id); }

	/// Borrowed until the next write. Retain Find() results for readers outliving that boundary.
	[[nodiscard]] const FRows& Ordered() const noexcept { return Rows; }

	template<class F>
	void ForEachChild(FEntityGuid Parent, F&& Visit) const
	{
		VisitEdges(Children, Parent, Visit);
	}

	template<class F>
	void ForEachReferrer(FEntityGuid Target, F&& Visit) const
	{
		VisitEdges(Referrers, Target, Visit);
	}

	/// Exclusive simulation boundary. Validation is against the final graph, in any input order.
	[[nodiscard]] bool Prepare(std::span<const FSpatialObjectState> Upserts,
		std::span<const FEntityGuid> Deletes, FBatch& Out) const
	{
		Out.Epoch.reset();
		Out.Before.clear();
		Out.After.clear();
		Out.Children.clear();
		Out.Referrers.clear();
		if (!ValidWorld())
		{
			return false;
		}
		for (const auto Id : Deletes)
		{
			if (!Rows.contains(Id) || !Out.After.emplace(Id, nullptr).second)
			{
				return false;
			}
		}
		for (const auto& Row : Upserts)
		{
			if (!SpatialSaveDetail::Valid(Row, Layout) || (ValidateState && !ValidateState(Row))
				|| !Out.After.emplace(Row.Id, std::make_shared<const FSpatialObjectState>(Row)).second)
			{
				return false;
			}
		}

		// An incoming edge to a deleted target must itself be changed or deleted.
		// Check replacement edges below, including new sources absent in the old indexes.
		for (const auto Id : Deletes)
		{
			bool Covered = true;
			const auto Check = [&](FEntityGuid Source) { Covered &= Out.After.contains(Source); };
			ForEachChild(Id, Check);
			ForEachReferrer(Id, Check);
			if (!Covered)
			{
				return false;
			}
		}
		const auto Final = [&](FEntityGuid Id) -> const FSpatialObjectState*
		{
			const auto It = Out.After.find(Id);
			return It == Out.After.end() ? Find(Id).get() : It->second.get();
		};
		std::map<FEntityGuid, FEntityGuid> Walked;
		for (auto It = Out.After.begin(); It != Out.After.end(); )
		{
			const auto& [Id, Next] = *It;
			const auto Old = Find(Id);
			if (Next)
			{
				if (Next->Parent.IsValid() && !Final(Next->Parent)) { return false; }
				if (Next->Parent.IsValid() && (!Old || Old->Parent != Next->Parent))
				{
					// An unchanged chain is already valid. Each traversed node is
					// labelled once, by the first walk that reached it.
					for (auto At = Id; At.IsValid(); )
					{
						const auto [Mark, Added] = Walked.emplace(At, Id);
						if (!Added)
						{
							if (Mark->second == Id) { return false; }
							break;
						}
						const auto* Node = Final(At);
						if (!Node) { return false; }
						At = Node->Parent;
					}
					Out.Children.emplace(Next->Parent, Id);
				}
				const bool ChangedReferences = !Old || Old->References != Next->References;
				for (const auto Ref : Next->References)
				{
					if (!Final(Ref)) { return false; }
					if (ChangedReferences)
					{
						Out.Referrers.emplace(Ref, Id);
					}
				}
				if (Old && *Old == *Next)
				{
					It = Out.After.erase(It);
					continue;
				}
			}
			Out.Before.emplace(Id, Old);
			++It;
		}
		if (!Out.Before.empty() && Current == (std::numeric_limits<std::uint64_t>::max)())
		{
			return false;
		}
		Out.Revision = Current;
		Out.Epoch = Epoch;
		return true;
	}

	/// Transfer preallocated nodes under exclusive access. No callbacks, allocation or I/O.
	/// A joint publication may skip revisions consumed by independent systems.
	/// Ordinary changes still advance once and an empty batch never advances.
	[[nodiscard]] bool Commit(FBatch& Batch, std::optional<std::uint64_t> WorldRevision = {}) noexcept
	{
		if (Batch.Epoch != Epoch || Batch.Revision != Current || (WorldRevision && *WorldRevision <= Current))
		{
			return false;
		}
		Batch.Epoch.reset();
		if (Batch.Before.empty())
		{
			return true;
		}
		for (auto It = Batch.After.begin(); It != Batch.After.end(); )
		{
			const auto& [Id, Next] = *It;
			const auto Old = Find(Id);
			if (Old)
			{
				if (Old->Parent.IsValid() && (!Next || Next->Parent != Old->Parent))
				{
					Children.erase({ Old->Parent, Id });
				}
				if (!Next || Next->References != Old->References)
				{
					for (const auto Ref : Old->References) { Referrers.erase({ Ref, Id }); }
				}
				Rows.erase(Id);
			}
			// Preserve the value before the first change since acknowledgement.
			const auto Existing = Dirty.find(Id);
			if (Existing != Dirty.end() && Same(Existing->second, Next) && !CapturedAtSave(Id))
			{
				Dirty.erase(Existing);
				Batch.Before.erase(Id);
			}
			if (!Next) { It = Batch.After.erase(It); }
			else { ++It; }
		}
		Rows.merge(Batch.After);
		Dirty.merge(Batch.Before);
		Children.merge(Batch.Children);
		Referrers.merge(Batch.Referrers);
		Current = WorldRevision.value_or(Current + 1);
		return true;
	}

	[[nodiscard]] bool Apply(std::span<const FSpatialObjectState> Upserts,
		std::span<const FEntityGuid> Deletes = {})
	{
		FBatch Batch;
		return Prepare(Upserts, Deletes, Batch) && Commit(Batch);
	}

	/// Begin one immutable write. A failed storage operation may retry the same
	/// ticket. New mutations accumulate independently until Acknowledge or Cancel.
	[[nodiscard]] FTicket BeginSave(ESpatialSaveType Type)
	{
		using namespace SpatialSaveDetail;
		const bool Full = Type == ESpatialSaveType::Baseline;
		if (Pending || !ValidWorld() || (!Full && (Type != ESpatialSaveType::Delta || !HasBase || Current == Saved)))
		{
			return {};
		}
		auto Ticket = std::make_shared<FSpatialSave>();
		Ticket->Revision = Current;
		Ticket->RecordCount = Full ? Rows.size() : Dirty.size();
		auto& Bytes = Ticket->Bytes;
		// The dirty map is already sorted. Freeze into contiguous storage so an
		// outstanding save needs no second tree or per-key allocations.
		FCapture Captured;
		Captured.reserve(Dirty.size());
		std::size_t Reserve = KHeaderBytes + KTrailerBytes + (Full ? Rows.size() * KObjectBytes : 0);
		for (const auto& Entry : Dirty)
		{
			const auto& Value = Captured.emplace_back(Entry.first, Find(Entry.first)).second;
			if (!Full)
			{
				Reserve += Value ? KObjectBytes + (Value->References.size() + Value->WeakReferences.size()) * 16
					+ Value->ExtraParts.size() * KPoseBytes + Value->State.size() : KDeleteBytes;
			}
		}
		Bytes.reserve(Reserve);
		AppendU32(Bytes, KMagic);
		AppendU32(Bytes, KVersion);
		AppendU32(Bytes, static_cast<std::uint32_t>(Type));
		Write(Bytes, World);
		Write(Bytes, Layout.Origin);
		AppendU64(Bytes, std::bit_cast<std::uint64_t>(Layout.CellSize));
		AppendU64(Bytes, Full ? 0 : Saved);
		AppendU64(Bytes, Full ? 0 : PreviousHash);
		AppendU64(Bytes, Current);
		AppendU64(Bytes, Ticket->RecordCount);
		const auto Emit = [&](const auto& Source)
		{
			for (const auto& [Id, Value] : Source) { WriteRecord(Bytes, Id, Value.get()); }
		};
		if (Full) { Emit(Rows); }
		else { Emit(Captured); }
		Ticket->Checksum = Hash(Bytes);
		AppendU64(Bytes, Ticket->Checksum);
		AtSave.swap(Captured);
		Pending = Ticket;
		return Ticket;
	}

	[[nodiscard]] bool Acknowledge(const FTicket& Ticket) noexcept { return Finish(Ticket, true); }
	[[nodiscard]] bool Cancel(const FTicket& Ticket) noexcept { return Finish(Ticket, false); }

	/// Restore exactly one complete image. Unsaved work must be settled first.
	/// Baselines build in isolation. Deltas preflight against the current clean graph.
	[[nodiscard]] bool Restore(std::span<const std::byte> Bytes)
	{
		using namespace SpatialSaveDetail;
		if (!ValidWorld() || Pending || !Dirty.empty() || Current != Saved
			|| Bytes.size() < KHeaderBytes + KTrailerBytes)
		{
			return false;
		}
		const auto Payload = Bytes.first(Bytes.size() - KTrailerBytes);
		FByteReader Tail(Bytes.last(KTrailerBytes));
		std::uint64_t Checksum;
		if (!Tail.ReadU64(Checksum) || Checksum != Hash(Payload))
		{
			return false;
		}
		FByteReader In(Payload);
		std::uint32_t Magic, Version, Type;
		std::uint64_t Base, BaseHash, RevisionValue, Count;
		FEntityGuid Id;
		FWorldGrid3d SavedGrid;
		if (!In.ReadU32(Magic) || Magic != KMagic || !In.ReadU32(Version) || Version != KVersion
			|| !In.ReadU32(Type) || !Read(In, Id) || Id != World || !Read(In, SavedGrid.Origin)
			|| !ReadBits(In, SavedGrid.CellSize) || SavedGrid.Origin != Layout.Origin || SavedGrid.CellSize != Layout.CellSize
			|| !In.ReadU64(Base) || !In.ReadU64(BaseHash) || !In.ReadU64(RevisionValue) || !In.ReadU64(Count))
		{
			return false;
		}
		const bool Full = Type == static_cast<std::uint32_t>(ESpatialSaveType::Baseline);
		if (Full)
		{
			if (Base || BaseHash || (RevisionValue == 0 && Count != 0) || Count > In.Rest().size() / KObjectBytes)
			{
				return false;
			}
		}
		else if (Type != static_cast<std::uint32_t>(ESpatialSaveType::Delta) || !HasBase
			|| Base != Current || BaseHash != PreviousHash || RevisionValue <= Base
			|| Count > In.Rest().size() / KDeleteBytes)
		{
			return false;
		}

		std::vector<FSpatialObjectState> Upserts;
		std::vector<FEntityGuid> Deletes;
		Upserts.reserve((std::min)(Count, In.Rest().size() / KObjectBytes));
		FEntityGuid Last{};
		for (std::uint64_t I = 0; I < Count; ++I)
		{
			std::uint32_t Op;
			if (!Read(In, Id) || !(Last < Id) || !In.ReadU32(Op) || Op > 1 || (Full && !Op))
			{
				return false;
			}
			Last = Id;
			if (!Op)
			{
				Deletes.push_back(Id);
				continue;
			}
			auto& Row = Upserts.emplace_back();
			Row.Id = Id;
			if (!ReadObject(In, Row)) { return false; }
		}
		if (!In.Rest().empty()) { return false; }

		if (Full)
		{
			FSpatialSaveDirectory Fresh(World, Layout, ValidateState);
			if (!Fresh.Apply(Upserts)) { return false; }
			Epoch.swap(Fresh.Epoch);
			Rows.swap(Fresh.Rows);
			Children.swap(Fresh.Children);
			Referrers.swap(Fresh.Referrers);
		}
		else
		{
			FBatch Batch;
			if (!Prepare(Upserts, Deletes, Batch) || Batch.ChangeCount() != Count || !Commit(Batch)) { return false; }
			Dirty.clear();
		}
		Current = Saved = RevisionValue;
		PreviousHash = Checksum;
		HasBase = true;
		return true;
	}

private:
	[[nodiscard]] bool ValidWorld() const noexcept
	{
		return World.IsValid() && WorldSpaceDetail::ValidGrid(Layout);
	}

	static FValue Lookup(const FRows& Table, FEntityGuid Id) noexcept
	{
		const auto It = Table.find(Id);
		return It == Table.end() ? nullptr : It->second;
	}

	static bool Same(const FValue& A, const FValue& B) noexcept
	{
		return A == B || (A && B && *A == *B);
	}

	template<class F>
	static void VisitEdges(const FEdges& Edges, FEntityGuid Id, F& Visit)
	{
		for (auto It = Edges.lower_bound({ Id, {} }); It != Edges.end() && It->first == Id; ++It)
		{
			Visit(It->second);
		}
	}

	bool CapturedAtSave(FEntityGuid Id) const noexcept
	{
		const auto It = std::lower_bound(AtSave.begin(), AtSave.end(), Id,
			[](const auto& Entry, FEntityGuid Key) { return Entry.first < Key; });
		return It != AtSave.end() && It->first == Id;
	}

	bool Finish(const FTicket& Ticket, bool Success) noexcept
	{
		if (!Ticket || Ticket != Pending) { return false; }
		if (Success)
		{
			Saved = Ticket->Revision;
			PreviousHash = Ticket->Checksum;
			HasBase = true;
		}
		for (const auto& [Id, Captured] : AtSave)
		{
			const auto It = Dirty.find(Id);
			if (Success) { It->second = Captured; }
			if (Same(It->second, Find(Id))) { Dirty.erase(It); }
		}
		FCapture{}.swap(AtSave);
		Pending.reset();
		return true;
	}

	const FEntityGuid World;
	const FWorldGrid3d Layout;
	const FValidator ValidateState;
	std::shared_ptr<const FEpoch> Epoch = std::make_shared<FEpoch>();
	FRows Rows, Dirty;
	FCapture AtSave;
	FEdges Children, Referrers;
	FTicket Pending;
	std::uint64_t Current{}, Saved{}, PreviousHash{};
	bool HasBase{};
};
} // namespace Maho
