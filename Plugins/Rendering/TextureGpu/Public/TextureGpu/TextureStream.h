/// TEX8 scheduling on one graphics queue. See docs/ue_distill/VirtualTextureGpu.md
/// and RenderResidency.md. Virtual addresses and sampled pages originate on
/// the device. The owner arbitrates physical capacity, I/O and retirement.
#pragma once

#include <PageStreaming/PageReadQueue.h>
#include <PageStreaming/PageTransfer.h>
#include <TextureGpu/TextureResidencyTypes.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Maho::TextureGpu
{
struct FStreamStats
{
	// Last complete selection. Requests counts desired levels and Hits counts
	// actual mappings, including fallback. One page may have both roles.
	U64 Requests{}, Misses{}, Hits{}, UniqueDemands{}, Duplicates{}, Accepted{}, Deferred{};
	// All capacities include pinned pages. RequiredSlots covers all requests.
	// MinRequiredSlots covers the priority prefix through the first deferral.
	U64 PinnedPages{}, SelectedPages{}, RequiredSlots{}, MinRequiredSlots{};
	// Lifetime counters. Mapped includes pinned and retained cache entries.
	U64 PeakReserved{}, PeakMapped{}, Mapped{}, Installed{}, Evicted{}, Reused{}, UploadedBytes{};
	U64 Cancelled{}, Stale{}, StaleHits{}, Rejected{};
};

/// One serialized owner per immutable registration and device. Only pass
/// complete feedback from successful Consume calls, after GPU completion.
/// Every frame using this pool goes through Prepare and Submit, even when
/// there are no changes. New frames cannot independently reuse old snapshots.
class FTextureStream final
{
	// Keys are local to this registry. Reads additionally carry the full
	// resource identity, directory hash and registration generation.
	static constexpr U64 Key(U32 Resource, U32 Page) { return U64(Resource) << 32 | Page; }
	static constexpr U32 ResourceOf(U64 K) { return static_cast<U32>(K >> 32); }
	static constexpr U32 PageOf(U64 K) { return static_cast<U32>(K); }

	struct FSlot
	{
		U64 Generation{};
		PageStreaming::FSlotUse LastUse;
		U64 RetiredAt{};
	};
	struct FLive
	{
		U32 Slot{}, Children{};
		U64 LastHit{}, Hits{};
	};
	struct FDemand
	{
		U64 Address{}, Requests{}, Previous{};
	};
	using FCounts = std::unordered_map<U64,U64>;
	using FSet = std::unordered_set<U64>;
	using FAge = std::tuple<U64,U64,U64>;

public:
	FTextureStream() = default;
	FTextureStream(const FTextureStream&) = delete;
	FTextureStream& operator=(const FTextureStream&) = delete;

	[[nodiscard]] bool Start(std::span<const FStreamResource> Registry, U32 SlotCount,
		PageStreaming::FReadBudget Budget, U64 DeviceGeneration, std::string& Error)
	{
		Error.clear();
		if (Device || !DeviceGeneration || Registry.empty() || Registry.size() > UINT32_MAX ||
			!Budget.Workers || Budget.Workers > Budget.Requests)
			return Fail(Error,"invalid texture registry, budget or device");

		U64 Total{}, Pinned{};
		std::set<FContentHash256> Keys;
		for (const auto& R : Registry)
		{
			if (!ValidResource(R) || !Keys.insert(R.Directory->Identity.BuildKey).second)
				return Fail(Error,"invalid or duplicate TEX8 registration");
			Total += R.Directory->Pages.size();
			Pinned += R.Pinned.size();
			if (Total > UINT32_MAX) return Fail(Error,"TEX8 registry exceeds device page address space");
		}
		if (Pinned > SlotCount)
			return Fail(Error,"TEX8 pinned set requires " + std::to_string(Pinned) + " physical slots");

		// A live address needs at most one slot and one active request. Each
		// worker can also hold one cancelled request pending a late return.
		SlotCount = (std::min)(SlotCount,static_cast<U32>(Total));
		Budget.Workers = (std::min)(Budget.Workers,static_cast<U32>(Total));
		Budget.Requests = static_cast<U32>((std::min<U64>)(Budget.Requests,Total+Budget.Workers));
		if (!Queue.Start(Budget)) return Fail(Error,"texture I/O initialization failed");
		Resources.assign(Registry.begin(),Registry.end());
		Slots.resize(SlotCount);
		Free.reserve(SlotCount);
		for (U32 I=SlotCount; I>Pinned; --I) Free.push_back(I-1);
		Counters.PeakReserved = Counters.SelectedPages = Counters.RequiredSlots = Counters.PinnedPages = Pinned;
		Device = DeviceGeneration;
		Running = true;
		return true;
	}

	/// End reads before the revision owner unloads its VFS. The device owner
	/// separately drains submitted work before destroying the physical image.
	void Shutdown()
	{
		Running = false;
		Queue.Shutdown();
		Batch.clear();
		Resources.clear();
	}

	[[nodiscard]] FStreamStats Stats() const { return Counters; }
	[[nodiscard]] PageStreaming::FReadStats IO() const { return Queue.GetStats(); }

	/// Merge all completed views for one increasing demand generation. A later
	/// generation replaces the desired set, not the cache. Trim explicitly
	/// removes every unselected fine page. Empty input withdraws all demands.
	[[nodiscard]] bool Select(U64 DemandGeneration, std::span<const FFeedback> Feedback,
		std::string& Error, bool Trim=false)
	{
		Error.clear();
		if (!Running || Prepared || !Published) return Fail(Error,"texture stream not ready for feedback");
		if (DemandGeneration <= LastDemand) return Stale(Error);
		if (Feedback.size() > UINT32_MAX) return Fail(Error,"TEX8 feedback exceeds address space");

		FCounts Requests, Heat;
		U64 Total{}, Misses{}, Hits{}, OldHits{}, Records{};
		for (const auto& F : Feedback)
		{
			if (F.Resource >= Resources.size() || F.Generation != Resources[F.Resource].Generation)
				return Stale(Error);
			if (!F.Page || F.Page > Resources[F.Resource].Directory->Pages.size() ||
				(!F.Requests && !F.Hits) || F.Misses > F.Requests || F.Requests-F.Misses > F.Hits)
				return Fail(Error,"invalid TEX8 feedback");
			const U64 K = Key(F.Resource,F.Page);
			if (F.Hits)
			{
				if (F.Misses || F.Slot >= Slots.size() || !F.SlotGeneration)
					return Fail(Error,"invalid TEX8 hit");
				const auto It = Live.find(K);
				if (It == Live.end() || It->second.Slot != F.Slot || Slots[F.Slot].Generation != F.SlotGeneration)
					OldHits += F.Hits;
				else Heat[K] += F.Hits;
			}
			else if (F.Slot != UINT32_MAX || F.SlotGeneration || IsPinned(K))
				return Fail(Error,"invalid TEX8 miss");

			// A delayed request still names a virtual address. A delayed hit
			// cannot heat a different occupant or a newer copy of the same page.
			if (F.Requests)
			{
				Requests[K] += F.Requests;
				++Records;
			}
			Total += F.Requests;
			Misses += F.Misses;
			Hits += F.Hits;
		}

		// Every level evaluation produces exactly one request and one hit,
		// possibly on different pages. Never schedule a truncated selection.
		if (Total != Hits) return Fail(Error,"unbalanced TEX8 feedback");

		std::vector<FDemand> Order;
		Order.reserve(Requests.size());
		for (const auto& [K,Count] : Requests)
		{
			const auto It = Previous.find(K);
			Order.push_back({K,Count,It == Previous.end() ? 0 : It->second});
		}
		std::sort(Order.begin(),Order.end(),[this](const auto& A,const auto& B)
		{
			if (A.Requests != B.Requests) return A.Requests > B.Requests;
			if (A.Previous != B.Previous) return A.Previous > B.Previous;
			const auto X = ResourceOf(A.Address), Y = ResourceOf(B.Address);
			if (X == Y) return PageOf(A.Address) < PageOf(B.Address);
			return Resources[X].Directory->Identity.BuildKey < Resources[Y].Directory->Identity.BuildKey;
		});
		Previous.swap(Requests);
		LastDemand = DemandGeneration;
		Counters.Requests = Total;
		Counters.Misses = Misses;
		Counters.Hits = Hits;
		Counters.StaleHits += OldHits;
		Counters.UniqueDemands = Order.size();
		Counters.Duplicates = Records-Order.size();
		Counters.MinRequiredSlots = Counters.Deferred = Counters.Accepted = 0;

		// Visit the union of real directory edges once. TEX8 IDs increase
		// strictly from child to parent. Each prefix of the order is closed
		// under dependencies, even when a tile straddles four parent tiles.
		// Pressure reserves a useful coarser prefix without cycling siblings.
		FSet Seen, Selected;
		std::vector<U64> Added, Pending;
		for (const auto& D : Order)
		{
			const auto K = D.Address;
			if (!IsPinned(K) && Seen.insert(K).second)
			{
				Added.clear();
				Added.push_back(K);
				for (std::size_t I=0; I<Added.size(); ++I)
					ForParents(Added[I],[&](U64 Parent)
					{
						if (!IsPinned(Parent) && Seen.insert(Parent).second) Added.push_back(Parent);
					});
				std::sort(Added.begin(),Added.end(),std::greater<>{});
				for (const auto Page : Added)
				{
					if (Counters.PinnedPages + Selected.size() == Slots.size()) break;
					Selected.insert(Page);
					if (!Live.contains(Page)) Pending.push_back(Page);
				}
			}
			if (IsPinned(K) || Selected.contains(K)) ++Counters.Accepted;
			else
			{
				if (!Counters.Deferred) Counters.MinRequiredSlots = Counters.PinnedPages + Seen.size();
				++Counters.Deferred;
			}
		}
		Counters.RequiredSlots = Counters.PinnedPages + Seen.size();
		Counters.SelectedPages = Counters.PinnedPages + Selected.size();
		Counters.PeakReserved = (std::max)(Counters.PeakReserved,Counters.SelectedPages);

		// Maintain only unprotected leaves in the eviction index. Neither
		// feedback processing nor empty frames scan the resident population.
		Wanted.swap(Selected);
		for (const auto K : Selected)
			if (!Wanted.contains(K))
				if (const auto It = Live.find(K); It != Live.end()) Offer(K,It->second);
		for (const auto K : Wanted)
			if (!Selected.contains(K))
				if (const auto It = Live.find(K); It != Live.end()) Leaves.erase(Age(K,It->second));
		for (const auto& [K,Count] : Heat)
		{
			auto& L = Live.at(K);
			Leaves.erase(Age(K,L));
			L.LastHit = LastDemand;
			L.Hits = Count;
			Offer(K,L);
		}

		const U64 Limit = Trim ? Counters.SelectedPages : Slots.size();
		const U64 Working = Counters.Mapped + Pending.size();
		ToEvict = Working > Limit ? Working-Limit : 0;
		for (auto It=Reads.begin(); It!=Reads.end();)
		{
			if (Wanted.contains(It->first)) ++It;
			else
			{
				if (!Queue.Cancel(It->second)) return Fail(Error,"lost TEX8 read ticket");
				++Counters.Cancelled;
				It = Reads.erase(It);
			}
		}
		Waiting.clear();
		for (const auto K : Pending) if (!Reads.contains(K)) Waiting.push_back(K);
		return true;
	}

	/// Settled only means the planned mappings have been submitted.
	[[nodiscard]] bool Settled() const
	{
		return Running && Published && !ToEvict && Waiting.empty() && Reads.empty();
	}

	/// The first frame publishes all pinned pages together independently
	/// of the regular change budget. Poll completion before Prepare. If the
	/// frame is abandoned call Submit({}) to reject its entire transaction.
	[[nodiscard]] bool Prepare(U64 CurrentDevice, U64 CompletedEpoch, U32 MaxChanges, std::string& Error)
	{
		Error.clear();
		if (!Running || Prepared || !MaxChanges || CurrentDevice != Device || CompletedEpoch < Completed)
			return Fail(Error,"invalid texture frame or completion bound");
		Completed = CompletedEpoch;
		Batch.clear();
		if (!Published)
		{
			for (U32 R=0; R<Resources.size(); ++R)
				for (const auto& P : Resources[R].Pinned)
					Batch.push_back({R,P.Page,static_cast<U32>(Batch.size()),1,P.Data});
		}
		else
		{
			while (!Retiring.empty())
			{
				const auto I = Retiring.front();
				if (!Slots[I].LastUse.Complete(Device,Completed)) break;
				Slots[I].RetiredAt = Completed;
				Free.push_back(I);
				Retiring.pop_front();
			}
			if (ToEvict && Leaves.empty()) return Fail(Error,"missing TEX8 eviction leaf");
			for (const auto& Entry : Leaves)
			{
				if (Batch.size() == MaxChanges || Batch.size() == ToEvict) break;
				const auto K = std::get<2>(Entry);
				const auto I = Live.at(K).Slot;
				Batch.push_back({ResourceOf(K),PageOf(K),I,Slots[I].Generation,{}});
			}
			if (!Pump(Error) || !Append(MaxChanges,Error))
			{
				Batch.clear();
				return false;
			}
		}
		Prepared = true;
		return true;
	}

	[[nodiscard]] std::span<const FPageChange> Changes() const { return Batch; }

	/// A rejected frame preserves the preceding mappings, ticket ownership
	/// and physical slot generations. A present failure after a successful
	/// queue submission still commits the transaction.
	[[nodiscard]] bool Submit(const FRHIFrameReceipt& Receipt)
	{
		if (!Running || !Prepared) return false;
		if (Receipt.Epoch)
		{
			if (Receipt.DeviceGeneration != Device || Receipt.Epoch <= Completed ||
				Receipt.Epoch <= Submitted.LastEpoch || !Submitted.Extend(Receipt)) return false;
			for (const auto& Change : Batch)
			{
				const auto K = Key(Change.Resource,Change.Page);
				auto& S = Slots[Change.Slot];
				if (Change.Data.empty())
				{
					Leaves.erase(Age(K,Live.at(K)));
					Live.erase(K);
					ForParents(K,[&](U64 Parent)
					{
						auto& L = Live.at(Parent);
						--L.Children;
						Offer(Parent,L);
					});
					// The withdrawal follows all old users on this graphics
					// queue. Completion of the withdrawal covers every reader.
					S.LastUse = Submitted;
					Retiring.push_back(Change.Slot);
					--ToEvict;
					++Counters.Evicted;
					--Counters.Mapped;
				}
				else
				{
					if (Published)
					{
						if (!Queue.Release(Reads.at(K))) return false;
						Reads.erase(K);
						Free.pop_back();
						ForParents(K,[&](U64 Parent)
						{
							auto& L = Live.at(Parent);
							Leaves.erase(Age(Parent,L));
							++L.Children;
						});
					}
					Live.emplace(K,FLive{Change.Slot});
					if (S.Generation) ++Counters.Reused;
					S.Generation = Change.SlotGeneration;
					++Counters.Installed;
					++Counters.Mapped;
					Counters.UploadedBytes += Change.Data.size();
				}
			}
			if (!Published)
			{
				Published = true;
				for (auto& R : Resources) R.Pinned.clear();
			}
			Counters.PeakMapped = (std::max)(Counters.PeakMapped,Counters.Mapped);
		}
		else if (!Batch.empty()) ++Counters.Rejected;
		Batch.clear();
		Prepared = false;
		return true;
	}

private:
	static bool Fail(std::string& Error, std::string Message)
	{
		Error = std::move(Message);
		return false;
	}
	bool Stale(std::string& Error)
	{
		++Counters.Stale;
		return Fail(Error,"stale TEX8 demand or resource generation");
	}

	const FVirtualPage& PageEntry(U64 K) const
	{
		return Resources[ResourceOf(K)].Reader->GetDirectory()->Pages[PageOf(K)-1];
	}
	bool IsPinned(U64 K) const { return PageEntry(K).Dependencies.empty(); }

	template<class Fn>
	void ForParents(U64 K, Fn Visit) const
	{
		for (const auto P : PageEntry(K).Dependencies)
			Visit(Key(ResourceOf(K),static_cast<U32>(P)));
	}
	static FAge Age(U64 K, const FLive& L) { return {L.LastHit,L.Hits,K}; }
	void Offer(U64 K, const FLive& L)
	{
		if (!L.Children && !IsPinned(K) && !Wanted.contains(K)) Leaves.insert(Age(K,L));
	}

	std::string PageName(U64 K) const
	{
		return Resources[ResourceOf(K)].Directory->Identity.BuildKey.ToHexString() +
			" MVRS page " + std::to_string(PageOf(K));
	}

	// Request order is dependency-closed. If a selection changes while
	// reads are outstanding, retaining a ticket also retains all of its
	// nonresident parents. A one-entry queue can always make progress.
	bool Pump(std::string& Error)
	{
		while (!Waiting.empty())
		{
			const auto K = Waiting.front();
			const auto& R = Resources[ResourceOf(K)];
			PageStreaming::FReadTicket Ticket;
			const auto Status = Queue.Request(R.Reader,R.Generation,PageOf(K),Ticket);
			if (Status == PageStreaming::ERequest::Full) break;
			if (Status != PageStreaming::ERequest::Started)
				return Fail(Error,"cannot queue TEX8 read " + PageName(K));
			Reads.emplace(K,Ticket);
			Waiting.pop_front();
		}
		return true;
	}

	// A later child may finish first. Its bytes remain charged to the
	// read queue until every parent has been submitted or precedes it in
	// this same atomic batch. Different resources can progress independently.
	bool Append(U32 MaxChanges, std::string& Error)
	{
		auto Available = Free.size();
		FSet Staged;
		for (const auto& [K,Ticket] : Reads)
		{
			if (Batch.size() == MaxChanges || !Available) break;
			const auto* Result = Queue.Inspect(Ticket);
			if (!Result) continue;
			const auto R = ResourceOf(K), P = PageOf(K);
			const auto& Resource = Resources[R];
			const auto& D = *Resource.Reader->GetDirectory();
			const PageStreaming::FPageKey Expected{D.Identity,D.DirectoryHash,Resource.Generation,P};
			if (Result->Key != Expected || !Result->Valid || Result->Bytes.size() != D.Pages[P-1].LogicalBytes)
				return Fail(Error,"failed TEX8 read " + PageName(K));
			bool Ready = true;
			ForParents(K,[&](U64 Parent){ Ready &= Live.contains(Parent) || Staged.contains(Parent); });
			if (!Ready) continue;
			const auto I = Free[--Available];
			const auto& S = Slots[I];
			if (S.Generation == UINT64_MAX) return Fail(Error,"texture slot generation exhausted");
			Batch.push_back({R,P,I,S.Generation+1,Result->Bytes,Result->Range,S.LastUse.LastEpoch,S.RetiredAt});
			Staged.insert(K);
		}
		return true;
	}

	U64 Device{}, LastDemand{}, Completed{}, ToEvict{};
	bool Running{}, Published{}, Prepared{};
	PageStreaming::FSlotUse Submitted;
	FStreamStats Counters;
	std::vector<FStreamResource> Resources;
	std::vector<FSlot> Slots;
	std::vector<U32> Free;
	std::deque<U32> Retiring;
	FCounts Previous;
	FSet Wanted;
	std::unordered_map<U64,FLive> Live;
	std::set<FAge> Leaves;
	std::deque<U64> Waiting;
	std::map<U64,PageStreaming::FReadTicket,std::greater<>> Reads;
	std::vector<FPageChange> Batch;
	PageStreaming::FPageReadQueue Queue;
};
} // namespace Maho::TextureGpu
