/// GPAG residency on a single graphics queue. See docs/ue_distill/RenderResidency.md
/// and GeometryGpuInstall.md. The GPU expands group dependencies and computes
/// reachability. This owner only arbitrates complete feedback sets and manages
/// authenticated I/O, physical slots and submission lifetime.
#pragma once

#include <GeometryGpu/GeometryResidencyTypes.h>
#include <GeometryGpu/GeometryPoolCapacity.h>
#include <GeometryBuilder/GeometryPagesFormat.h>
#include <PageStreaming/PageReadQueue.h>
#include <PageStreaming/PageTransfer.h>

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho::GeometryGpu
{
struct FStreamStats
{
	// Latest complete demand set. Selected pages and required capacity include
	// every registered root. MinRequiredSlots includes higher-ranked winners.
	U64 RootPages{}, SelectedPages{}, UniqueDemands{}, Accepted{}, Deferred{}, MinRequiredSlots{}, Duplicates{};
	// PeakReserved counts logical reservations. Mapped counts submitted slots
	// (including roots), independent of GPU reachability and completion.
	U64 PeakReserved{}, PeakMapped{}, Mapped{}, Installed{}, Evicted{}, Reused{};
	U64 Cancelled{}, Stale{}, UploadedBytes{}, Held{};
};

/// Serialized frame owner. One stream per immutable registry and device.
/// Select only after all batches belonging to that feedback generation have
/// completed. Process every reader of the pool through Prepare and Submit,
/// including frames with no uploads. No outstanding old snapshot may be
/// submitted independently after a later Prepare.
class FGeometryStream final
{
	// Composite indices are scoped to this immutable registration. I/O carries
	// both full hashes and the resource generation in addition to page ID.
	static constexpr U64 Key(U32 Resource, U32 Local) { return U64(Resource) << 32 | Local; }
	static constexpr U32 ResourceOf(U64 K) { return static_cast<U32>(K >> 32); }
	static constexpr U32 IndexOf(U64 K) { return static_cast<U32>(K); }

	struct FSlot
	{
		U64 Generation{};
		PageStreaming::FSlotUse LastUse;
		U64 RetiredAt{};
	};
	struct FLive
	{
		U32 Slot;
		std::list<U64>::iterator Age;
	};
	struct FCandidate
	{
		const FClosure* Closure;
		U32 Priority;
		U64 Hits;
	};

public:
	FGeometryStream() = default;
	FGeometryStream(const FGeometryStream&) = delete;
	FGeometryStream& operator=(const FGeometryStream&) = delete;

	[[nodiscard]] bool Start(std::span<const FStreamResource> Registry, U32 SlotCount,
		PageStreaming::FReadBudget Budget, U64 DeviceGeneration, std::string& Error)
	{
		Error.clear();
		// This CPU owner checks addressability and I/O only. The device
		// registration validates the live storage and allocation limits.
		if (Device || !DeviceGeneration || !SlotCount || SlotCount > KPoolSlotLimit ||
			Budget.Requests > KPortableSlots || Registry.empty() || Registry.size() > KPoolSlotLimit)
			return Fail(Error,"invalid geometry registry or device");

		U64 RootCount{};
		std::set<FContentHash256> Keys;
		for (const auto& R : Registry)
		{
			const auto* D = R.Reader ? R.Reader->GetDirectory() : nullptr;
			if (!D || !R.Generation || !R.Directory || !Matches(*D,*R.Directory) ||
				!Keys.insert(D->Identity.BuildKey).second)
				return Fail(Error,"duplicate or inconsistent GPAG registration");
			if (!R.Directory->RootPageCount || R.Roots.size() != R.Directory->RootPageCount ||
				R.Roots.size() > D->Pages.size()) return Fail(Error,"missing GPAG roots");
			RootCount += R.Roots.size();
			for (U32 P=0; P<R.Roots.size(); ++P)
				if (!PageHeader(*R.Directory,P,R.Roots[P]) || ComputeSha256(R.Roots[P]) != D->Pages[P].LogicalHash)
					return Fail(Error,"invalid GPAG root page " + std::to_string(P));
		}
		if (RootCount > SlotCount)
			return Fail(Error,"root set requires " + std::to_string(RootCount) + " physical slots");
		if (!Queue.Start(Budget)) return Fail(Error,"geometry I/O initialization failed");

		Device = DeviceGeneration;
		Resources.assign(Registry.begin(), Registry.end());
		Slots.resize(SlotCount);
		Free.reserve(SlotCount);
		for (U32 I=SlotCount; I>RootCount; --I) Free.push_back(I-1);
		Counters.PeakReserved = Counters.SelectedPages = Counters.RootPages = RootCount;
		Running = true;
		return true;
	}

	/// End reads before the registry owner drops the revision or VFS module.
	/// The device owner separately drains submitted work before pool destruction.
	void Shutdown()
	{
		Running = false;
		Queue.Shutdown();
		Batch.clear();
		Resources.clear();
	}

	[[nodiscard]] FStreamStats Stats() const
	{
		auto Result = Counters;
		Result.Held = IsHeld() ? 1 : 0;
		return Result;
	}
	[[nodiscard]] PageStreaming::FReadStats IO() const { return Queue.GetStats(); }

	/// A feedback owner can only register work from this stream's most
	/// recent submission. Completion and delivery may follow out of order.
	[[nodiscard]] bool IsSubmission(const FRHIFrameReceipt& Receipt) const
	{
		return Running && Rooted && !Prepared && Receipt.DeviceGeneration==Device &&
			Receipt.Epoch==Submitted.LastEpoch && Receipt.Slot==LastSlot;
	}

	/// Constant-time identity check against the immutable registration.
	/// Only the GPU walks dependencies and produces closure membership.
	[[nodiscard]] bool MatchesGroup(const FDemand& D, U32 Level) const
	{
		if (!Registered(D)) return false;
		const auto& Dir = *Resources[D.Resource].Directory;
		return D.Group<Dir.Groups.size() && Dir.Clusters[Dir.Groups[D.Group].FirstParent].Level==Level;
	}

	[[nodiscard]] bool ValidClosure(const FClosure& C) const
	{
		if (!Registered(C.Demand)) return false;
		const auto& Dir = *Resources[C.Demand.Resource].Directory;
		if (C.Demand.Group>=Dir.Groups.size() || C.Pages.size()<Dir.RootPageCount ||
			C.Pages.size()>Dir.Pages.size()) return false;
		for (std::size_t I=0; I<C.Pages.size(); ++I)
		{
			const auto P = C.Pages[I];
			if (P>=Dir.Pages.size() || (I<Dir.RootPageCount && I!=P) || (I && C.Pages[I-1]>=P))
				return false;
		}
		return true;
	}

	/// The device feedback is already expanded. Greedy admission reserves a
	/// complete union or none of the additional pages of that group. Every
	/// admitted group retains its reservation until the next demand generation.
	/// Trim drops unselected mappings. Otherwise retain a bounded LRU.
	[[nodiscard]] bool Select(U64 DemandGeneration, std::span<const FClosure> Feedback,
		std::string& Error, bool Trim=false)
	{
		return Select(DemandGeneration,Feedback,{},Error,Trim);
	}

	/// Weights preserve the exact multiplicity of requests reduced before
	/// closure expansion. Empty means one per row. Admitted, when supplied,
	/// is parallel to Feedback and reports admission of each complete group.
	[[nodiscard]] bool Select(U64 DemandGeneration, std::span<const FClosure> Feedback,
		std::span<const U64> Weights, std::string& Error, bool Trim=false, std::span<U32> Admitted={})
	{
		Error.clear();
		if (!Running || Prepared || !Rooted) return Fail(Error,"geometry stream not ready for feedback");
		if (DemandGeneration <= LastDemand) return Stale(Error);
		if ((!Weights.empty() && Weights.size()!=Feedback.size()) ||
			(!Admitted.empty() && Admitted.size()!=Feedback.size()))
			return Fail(Error,"inconsistent GPAG feedback lengths");

		U64 Raw{};
		std::unordered_map<U64,FCandidate> Unique;
		for (std::size_t I=0; I<Feedback.size(); ++I)
		{
			const auto& C = Feedback[I];
			const auto& D = C.Demand;
			if (!Registered(D)) return Stale(Error);
			if (!ValidClosure(C)) return Fail(Error,"invalid GPAG group or page feedback");
			const U64 Weight = Weights.empty()?1:Weights[I];
			if (!Weight || Weight>UINT64_MAX-Raw) return Fail(Error,"invalid GPAG request weight");
			Raw += Weight;
			auto [It,Inserted] = Unique.try_emplace(Key(D.Resource,D.Group),FCandidate{&C,D.Priority,Weight});
			if (!Inserted)
			{
				auto& Existing = It->second;
				if (C.Pages != Existing.Closure->Pages) return Fail(Error,"conflicting GPAG group feedback");
				Existing.Priority = (std::max)(Existing.Priority,D.Priority);
				Existing.Hits += Weight;
			}
		}

		// Retain hit counts for exactly one previous feedback interval. Ties
		// resolve by full build key and group, never by read completion order.
		std::unordered_map<U64,U64> Hits;
		std::vector<FCandidate> Order;
		for (const auto& [K,C] : Unique)
		{
			Hits.emplace(K,C.Hits);
			auto& Item = Order.emplace_back(C);
			if (const auto It = Previous.find(K); It != Previous.end())
			{
				if (It->second>UINT64_MAX-Item.Hits) return Fail(Error,"GPAG heat overflow");
				Item.Hits += It->second;
			}
		}
		std::sort(Order.begin(),Order.end(),[this](const auto& A,const auto& B)
		{
			if (A.Priority != B.Priority) return A.Priority > B.Priority;
			if (A.Hits != B.Hits) return A.Hits > B.Hits;
			const auto& X = A.Closure->Demand;
			const auto& Y = B.Closure->Demand;
			if (X.Resource == Y.Resource) return X.Group < Y.Group;
			return Resources[X.Resource].Reader->GetDirectory()->Identity.BuildKey <
				Resources[Y.Resource].Reader->GetDirectory()->Identity.BuildKey;
		});

		Previous.swap(Hits);
		LastDemand = DemandGeneration;
		Counters.UniqueDemands = Order.size();
		Counters.Duplicates = Raw-Order.size();
		Counters.MinRequiredSlots = Counters.Deferred = Counters.Accepted = 0;
		std::fill(Admitted.begin(),Admitted.end(),0u);
		Wanted.clear();
		std::vector<U64> Pending;
		for (const auto& Item : Order)
		{
			const auto R = Item.Closure->Demand.Resource;
			const auto Fine = std::span(Item.Closure->Pages).subspan(Resources[R].Directory->RootPageCount);
			const auto Extra = std::count_if(Fine.begin(),Fine.end(),[&](U32 P){ return !Wanted.contains(Key(R,P)); });
			const U64 Need = Counters.RootPages + Wanted.size() + static_cast<U64>(Extra);
			if (Need > Slots.size())
			{
				if (!Counters.Deferred || Need < Counters.MinRequiredSlots) Counters.MinRequiredSlots = Need;
				++Counters.Deferred;
				continue;
			}
			++Counters.Accepted;
			if (!Admitted.empty())
				Admitted[static_cast<std::size_t>(Item.Closure-Feedback.data())] = 1;
			for (auto P : Fine)
			{
				const auto K = Key(R,P);
				if (!Wanted.insert(K).second) continue;
				if (const auto It = Live.find(K); It != Live.end())
					Lru.splice(Lru.end(),Lru,It->second.Age);
				else Pending.push_back(K);
			}
		}
		if (!Admitted.empty() && Unique.size()!=Feedback.size())
		{
			for (std::size_t I=0; I<Feedback.size(); ++I)
			{
				const auto& D = Feedback[I].Demand;
				const auto* First = Unique.at(Key(D.Resource,D.Group)).Closure;
				Admitted[I] = Admitted[static_cast<std::size_t>(First-Feedback.data())];
			}
		}
		Counters.SelectedPages = Counters.RootPages + Wanted.size();
		Counters.PeakReserved = (std::max)(Counters.PeakReserved,Counters.SelectedPages);

		// A slot is reserved logically across the eviction/retirement interval.
		// A read can overlap that interval, but its bytes stay in the I/O budget.
		// Selected residents have all moved behind all unselected residents.
		Victims.clear();
		const U64 Limit = Trim ? Counters.SelectedPages : Slots.size();
		const U64 Working = Counters.Mapped + Pending.size();
		if (Working > Limit)
		{
			auto It = Lru.begin();
			for (U64 N=Working-Limit; N; --N) Victims.push_back(*It++);
			// Withdraw finer pages first within this victim set.
			std::sort(Victims.begin(),Victims.end(),std::greater<>{});
		}
		for (auto It=Reads.begin(); It!=Reads.end();)
		{
			if (Wanted.contains(It->first)) ++It;
			else
			{
				if (!Queue.Cancel(It->second)) return Fail(Error,"lost GPAG read ticket");
				++Counters.Cancelled;
				It = Reads.erase(It);
			}
		}
		Waiting.clear();
		for (auto K : Pending) if (!Reads.contains(K)) Waiting.push_back(K);
		return true;
	}

	/// Delay one fine read without releasing its reservation. This also permits
	/// deterministic last-member probes without altering the demand closure.
	void Hold(U32 Resource=UINT32_MAX, U32 Page=UINT32_MAX)
	{
		if (!Prepared) Delayed = Key(Resource,Page);
	}

	/// All requested changes except a deliberately delayed read have been
	/// submitted. This says nothing about completion or GPU visibility.
	[[nodiscard]] bool Settled() const
	{
		return Running && Rooted && Victims.empty() && Waiting.size()+Reads.size() == (IsHeld() ? 1u : 0u);
	}

	/// The first batch publishes every root together, irrespective of the
	/// steady-state change budget. Stage only Changes(), then submit its exact
	/// receipt before the next Select or Prepare. Even an empty batch can read
	/// every mapped slot. With no graph submission, call Submit({}).
	[[nodiscard]] bool Prepare(U64 CurrentDevice, U64 CompletedEpoch, U32 MaxChanges, std::string& Error)
	{
		Error.clear();
		if (!Running || Prepared || !MaxChanges || CurrentDevice != Device || CompletedEpoch < Completed)
			return Fail(Error,"invalid geometry frame or completion bound");
		Completed = CompletedEpoch;
		Batch.clear();
		if (!Rooted)
		{
			for (U32 R=0; R<Resources.size(); ++R)
			{
				const auto& Roots = Resources[R].Roots;
				for (U32 P=0; P<Roots.size(); ++P)
					Batch.push_back({R,P,static_cast<U32>(Batch.size()),1,Roots[P]});
			}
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
			for (auto K : Victims)
			{
				if (Batch.size() == MaxChanges) break;
				const auto I = Live.at(K).Slot;
				Batch.push_back({ResourceOf(K),IndexOf(K),I,Slots[I].Generation,{}});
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

	/// A rejected frame leaves the existing mappings, pending reads and slot
	/// generations untouched. Only accepted uploads release their read tickets.
	/// Presentation failure does not erase a successful graphics submission.
	[[nodiscard]] bool Submit(const FRHIFrameReceipt& Receipt)
	{
		if (!Running || !Prepared) return false;
		if (Receipt.Epoch)
		{
			if (Receipt.DeviceGeneration != Device || Receipt.Epoch <= Completed ||
				Receipt.Epoch <= Submitted.LastEpoch || !Submitted.Extend(Receipt)) return false;
			LastSlot = Receipt.Slot;
			for (const auto& Change : Batch)
			{
				const auto K = Key(Change.Resource,Change.Page);
				auto& Slot = Slots[Change.Slot];
				if (Change.Data.empty())
				{
					Lru.erase(Live.at(K).Age);
					Live.erase(K);
					Victims.pop_front();
					// Include the removal in the retirement bound. All prior
					// readers are ordered before it on this graphics queue.
					Slot.LastUse = Submitted;
					Retiring.push_back(Change.Slot);
					++Counters.Evicted;
					--Counters.Mapped;
				}
				else
				{
					if (Rooted)
					{
						if (!Queue.Release(Reads.at(K))) return false;
						Reads.erase(K);
						Live.emplace(K,FLive{Change.Slot,Lru.insert(Lru.end(),K)});
						Free.pop_back();
					}
					if (Slot.Generation) ++Counters.Reused;
					Slot.Generation = Change.SlotGeneration;
					++Counters.Installed;
					++Counters.Mapped;
					Counters.UploadedBytes += Change.Data.size();
				}
			}
			if (!Rooted)
			{
				Rooted = true;
				for (auto& R : Resources) R.Roots.clear();
			}
			Counters.PeakMapped = (std::max)(Counters.PeakMapped,Counters.Mapped);
		}
		Batch.clear();
		Prepared = false;
		return true;
	}

private:
	bool Registered(const FDemand& D) const
	{
		return Running && D.Resource<Resources.size() && D.Generation==Resources[D.Resource].Generation;
	}

	static bool Fail(std::string& Error, std::string Message)
	{
		Error = std::move(Message);
		return false;
	}
	bool Stale(std::string& Error)
	{
		++Counters.Stale;
		return Fail(Error,"stale GPAG demand or resource generation");
	}
	bool IsHeld() const { return Wanted.contains(Delayed) && !Live.contains(Delayed); }

	// Bind the already-validated typed directory to the registered reader.
	// This is cold registration work. No directories are scanned per frame.
	static bool Matches(const FVirtualResourceDirectory& Source, const GeometryBuilder::Pages::FDirectory& D)
	{
		namespace GP = GeometryBuilder::Pages;
		FVirtualResourceId Expected;
		if (!GP::Identity(D.DagId,Expected) || Expected != Source.Identity ||
			Source.Pages.size() != D.Pages.size() || Source.Metadata != GP::Wire::Metadata(D)) return false;
		for (std::size_t I=0; I<D.Pages.size(); ++I)
		{
			const auto& P = D.Pages[I];
			const auto& S = Source.Pages[I];
			if (S.Id != I+1 || S.LogicalBytes != P.GpuBytes || S.GpuBytes != P.GpuBytes ||
				S.LogicalHash != P.LogicalHash || S.Dependencies.size() != P.Dependencies.size()) return false;
			for (std::size_t J=0; J<P.Dependencies.size(); ++J)
				if (S.Dependencies[J] != P.Dependencies[J]+1ull) return false;
		}
		return true;
	}

	// A8 verifies both hashes. Check only the GPAG carrier before staging;
	// column decoding, mapping readiness and visibility belong to the GPU.
	static bool PageHeader(const GeometryBuilder::Pages::FDirectory& D, U32 P, std::span<const std::byte> Data)
	{
		const auto& Entry = D.Pages[P];
		BinaryData::FByteReader R(Data);
		U32 Magic{}, Page{}, Count{}, Bytes{};
		return Data.size() == Entry.GpuBytes && R.ReadU32(Magic) && R.ReadU32(Page) &&
			R.ReadU32(Count) && R.ReadU32(Bytes) && Magic == GeometryBuilder::Pages::Wire::KMagic &&
			Page == P && Count == Entry.Clusters.size() && Bytes == Data.size();
	}

	bool Pump(std::string& Error)
	{
		// Do not let a delayed ticket monopolize a one-request queue.
		if (const auto It=Reads.find(Delayed); It!=Reads.end())
		{
			if (!Queue.Cancel(It->second)) return Fail(Error,"lost delayed GPAG read");
			++Counters.Cancelled;
			Waiting.push_back(Delayed);
			Reads.erase(It);
		}
		while (!Waiting.empty())
		{
			const auto K = Waiting.front();
			if (K == Delayed)
			{
				if (Waiting.size() == 1) break;
				Waiting.pop_front();
				Waiting.push_back(K);
				continue;
			}
			const auto& R = Resources[ResourceOf(K)];
			PageStreaming::FReadTicket Ticket;
			const auto Status = Queue.Request(R.Reader,R.Generation,IndexOf(K)+1ull,Ticket);
			if (Status == PageStreaming::ERequest::Full) break;
			if (Status != PageStreaming::ERequest::Started)
				return Fail(Error,"cannot queue GPAG read " + PageName(K));
			Reads.emplace(K,Ticket);
			Waiting.pop_front();
		}
		return true;
	}

	std::string PageName(U64 K) const
	{
		return Resources[ResourceOf(K)].Reader->GetDirectory()->Identity.BuildKey.ToHexString() +
			" logical page " + std::to_string(IndexOf(K));
	}

	bool Append(U32 MaxChanges, std::string& Error)
	{
		auto Available = Free.size();
		for (const auto& [K,Ticket] : Reads)
		{
			if (Batch.size() == MaxChanges || !Available) break;
			const auto* Result = Queue.Inspect(Ticket);
			if (!Result) continue;
			const auto R = ResourceOf(K), P = IndexOf(K);
			const auto& Resource = Resources[R];
			const auto& D = *Resource.Reader->GetDirectory();
			const PageStreaming::FPageKey Expected{D.Identity,D.DirectoryHash,Resource.Generation,P+1ull};
			if (Result->Key != Expected || !Result->Valid || !PageHeader(*Resource.Directory,P,Result->Bytes))
				return Fail(Error,"failed GPAG read " + PageName(K));
			const auto I = Free[--Available];
			const auto& S = Slots[I];
			if (S.Generation == UINT64_MAX) return Fail(Error,"geometry slot generation exhausted");
			Batch.push_back({R,P,I,S.Generation+1,Result->Bytes,Result->Range,S.LastUse.LastEpoch,S.RetiredAt});
		}
		return true;
	}

	U64 Device{}, LastDemand{}, Completed{}, Delayed = UINT64_MAX;
	std::size_t LastSlot{};
	bool Running{}, Rooted{}, Prepared{};
	PageStreaming::FSlotUse Submitted;
	FStreamStats Counters;
	std::vector<FStreamResource> Resources;
	std::vector<FSlot> Slots;
	std::vector<U32> Free;
	std::deque<U32> Retiring;
	std::unordered_map<U64,U64> Previous;
	std::unordered_set<U64> Wanted;
	std::list<U64> Lru;
	std::unordered_map<U64,FLive> Live;
	std::deque<U64> Victims, Waiting;
	std::map<U64,PageStreaming::FReadTicket> Reads;
	std::vector<FPageChange> Batch;
	PageStreaming::FPageReadQueue Queue;
};
} // namespace Maho::GeometryGpu
