/// Consumption of completed, per-view GPAG feedback on one graphics queue.
/// See docs/ue_distill/RenderViewStreaming.md and GeometryGpuInstall.md.
#pragma once

#include <GpuScene/IVertexFactory.h>
#include <GeometryGpu/GeometryStream.h>

#include <algorithm>
#include <bit>
#include <functional>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace Maho::GpuScene
{
/// One serialized owner for the entire life of a geometry registration.
/// The view, instance and group decisions come from RecordView. The page
/// sets come exclusively from IGeometryResidency. A closure depends on the
/// resource revision, not the resident cut, instance, priority or camera.
class FViewStreaming final
{
	using FDemand = GeometryGpu::FDemand;
	using FClosure = GeometryGpu::FClosure;
	using FResult = GeometryGpu::FGeometryResult;
	static constexpr std::size_t BatchSize = std::numeric_limits<U32>::digits; // GPU membership mask

public:
	/// Owned through graph submission and later completion. An empty batch
	/// still allows new view feedback, uploads, removals and slot retirement.
	struct FBatch
	{
		U64 Source{}, Index{};
		std::vector<FDemand> Demands;
		bool operator==(const FBatch&) const = default;
	};

	struct FStats
	{
		U64 Latest{}, Selected{}; // newest valid view epoch, last published view epoch
		U64 Coalesced{}, Stale{}, Rejected{}, Decisions{}, Batches{}, PeakCachedPages{};
	};

	/// Borrowed during the synchronous observer only. Hits are this source's
	/// counts, before the stream adds one previous interval to break ties.
	/// Cached counts groups. PeakCachedPages counts page references.
	struct FDecision
	{
		U64 Source{}, Raw{}, Cached{}, Batches{};
		bool Trim{};
		GeometryGpu::FStreamStats Stats;
		std::span<const FClosure> Closures;
		std::span<const U64> Hits;
		std::span<const U32> Admitted;
	};
	using FObserver = std::function<void(const FDecision&)>;

	explicit FViewStreaming(GeometryGpu::FGeometryStream& Owner) : Stream(Owner) {}
	FViewStreaming(const FViewStreaming&) = delete;
	FViewStreaming& operator=(const FViewStreaming&) = delete;

	[[nodiscard]] FStats Stats() const { return Counters; }

	/// No outstanding closure work. Frames not yet consumed can still
	/// introduce new sources. Track their receipts independently.
	[[nodiscard]] bool Idle() const { return !Active.Source; }

	/// Serialize Next to Submit. Do not insert a Consume between them.
	[[nodiscard]] FBatch Next() const
	{
		FBatch Batch;
		if (Active.Sent==Active.BatchCount()) return Batch;
		Batch.Source = Active.Source;
		Batch.Index = Active.Sent;
		const auto Begin = Active.Sent*BatchSize;
		const auto End = (std::min)(Begin+BatchSize,Active.Missing.size());
		Batch.Demands.reserve(End-Begin);
		for (auto I=Begin; I<End; ++I)
			Batch.Demands.push_back(Active.Closures[Active.Missing[I]].Demand);
		return Batch;
	}

	/// Pair with the stream's Submit, including rejected graphs. An empty
	/// receipt leaves the slice available for the next graph. Seal all three
	/// snapshots and the ordered list of views here, before any readback.
	[[nodiscard]] bool Submit(const FBatch& Batch, const FRHIFrameReceipt& Receipt,
		U64 GeometrySnapshot, U64 SceneSnapshot, U64 TextureSnapshot,
		std::span<const U32> Expected, std::string& Error)
	{
		Error.clear();
		if (Batch!=Next()) return Fail(Error,"unexpected view streaming batch");
		if (!Receipt.Epoch)
		{
			++Counters.Rejected;
			return true;
		}
		if (!Stream.IsSubmission(Receipt) || Receipt.Epoch<=LastEpoch || GeometrySnapshot<=LastSnapshot ||
			(!SceneSnapshot && !Expected.empty()) ||
			std::unordered_set<U32>(Expected.begin(),Expected.end()).size()!=Expected.size())
			return Fail(Error,"invalid view streaming submission");
		Outstanding.emplace(Receipt.Epoch,FTicket{Receipt,GeometrySnapshot,SceneSnapshot,TextureSnapshot,
			std::vector<U32>(Expected.begin(),Expected.end()),Batch});
		LastEpoch = Receipt.Epoch;
		LastSnapshot = GeometrySnapshot;
		if (Batch.Source)
		{
			++Active.Sent;
			++Counters.Batches;
		}
		return true;
	}

	/// Pass the original ordered view list and snapshots from the submitted
	/// graph after successful consumption by all its producers. Results can
	/// be returned in any order. No views means no new source. A real view
	/// with zero requests is a complete source.
	/// Completed is the polled epoch on the same device. No wait or replay.
	[[nodiscard]] bool Consume(const FBatch& Batch, const FRHIFrameReceipt& Receipt, U64 Completed,
		const FResult& Geometry, U64 SceneSnapshot, U64 TextureSnapshot,
		std::span<const U32> Expected, std::span<const FVertexResult> Results,
		bool Trim, std::string& Error, const FObserver& Observer={})
	{
		Error.clear();
		const auto It = Outstanding.find(Receipt.Epoch);
		if (It==Outstanding.end() || Completed<Receipt.Epoch ||
			It->second.Receipt.DeviceGeneration!=Receipt.DeviceGeneration ||
			It->second.Receipt.Slot!=Receipt.Slot || It->second.Geometry!=Geometry.Snapshot ||
			It->second.Scene!=SceneSnapshot || It->second.Texture!=TextureSnapshot ||
			!std::ranges::equal(It->second.Views,Expected) ||
			It->second.Batch!=Batch)
			return Fail(Error,"view streaming receipt pending, unknown or mismatched");

		FSource Incoming;
		if (!Validate(Batch,Geometry,Error) ||
			!Gather(Expected,Results,SceneSnapshot,Geometry.Snapshot,TextureSnapshot,Incoming,Error))
			return false;

		// A late source can still be carrying an indispensable earlier
		// slice. Retire that slice exactly once before checking source age.
		Outstanding.erase(It);
		if (Batch.Source)
		{
			const auto Begin = Batch.Index*BatchSize;
			for (std::size_t I=0; I<Geometry.Closures.size(); ++I)
				Active.Closures[Active.Missing[Begin+I]].Pages = Geometry.Closures[I].Pages;
			++Active.Completed;
			if (!Publish(Error,Observer)) return false;
		}
		if (Expected.empty()) return true;
		if (Receipt.Epoch<=Counters.Latest)
		{
			++Counters.Stale;
			return true;
		}
		Counters.Latest = Incoming.Source = Receipt.Epoch;
		Incoming.Trim = Trim;
		if (Active.Sent)
		{
			// Never preempt a started walk. Keep only the most recent
			// complete successor while its predecessor makes progress.
			if (Pending.Source) ++Counters.Coalesced;
			Pending = std::move(Incoming);
			return true;
		}
		if (Active.Source) ++Counters.Coalesced;
		Activate(std::move(Incoming));
		return Publish(Error,Observer);
	}

private:
	struct FTicket
	{
		FRHIFrameReceipt Receipt;
		U64 Geometry, Scene, Texture;
		std::vector<U32> Views;
		FBatch Batch;
	};

	struct FSource
	{
		U64 Source{}, Raw{};
		bool Trim{};
		std::vector<FClosure> Closures;
		std::vector<U64> Hits;
		std::vector<std::size_t> Missing;
		std::size_t Sent{}, Completed{};
		std::size_t BatchCount() const
		{
			return Missing.size()/BatchSize + (Missing.size()%BatchSize!=0);
		}
	};

	static bool Fail(std::string& Error, const char* Message)
	{
		Error = Message;
		return false;
	}

	// A registration fixes one generation per resource. Every demand has
	// its full 64-bit generation checked before indexing by this pair.
	static U64 Key(U32 A, U32 B) { return U64(A)<<32 | B; }
	static U64 Group(const FDemand& D) { return Key(D.Resource,D.Group); }

	bool Validate(const FBatch& Batch, const FResult& G, std::string& Error) const
	{
		// GPU propagation visits each distinct seed plus any ancestors.
		if (G.Valid!=1 || G.Fault || G.Overflow || G.RequestedPages>G.PageLimit ||
			G.RequestedGroups<Batch.Demands.size() || (!Batch.Source && G.RequestedGroups) ||
			G.Closures.size()!=Batch.Demands.size() || G.Attempted!=G.Consumed || G.Attempted>G.SampleLimit ||
			(Batch.Source && (Active.Source!=Batch.Source || Batch.Index>=Active.Sent)))
			return Fail(Error,"incomplete view streaming closure result");
		std::unordered_set<U64> Pages;
		for (std::size_t I=0; I<G.Closures.size(); ++I)
		{
			const auto& C = G.Closures[I];
			if (C.Demand!=Batch.Demands[I] || !Stream.ValidClosure(C))
				return Fail(Error,"wrong view streaming closure membership");
			for (auto P : C.Pages) Pages.insert(Key(C.Demand.Resource,P));
		}
		return Pages.size()==G.RequestedPages || Fail(Error,"truncated view streaming page set");
	}

	bool Gather(std::span<const U32> Expected, std::span<const FVertexResult> Results,
		U64 Scene, U64 Geometry, U64 Texture, FSource& Out, std::string& Error) const
	{
		if (Expected.size()!=Results.size() || (!Scene && !Expected.empty()))
			return Fail(Error,"missing view streaming results");
		std::unordered_set<U32> Views(Expected.begin(),Expected.end());
		struct FOwner
		{
			U64 Generation;
			U32 Instance, Resource;
			bool operator==(const FOwner&) const = default;
		};
		struct FGroup
		{
			FDemand Demand;
			U32 Expanded;
			U64 Hits;
		};
		std::unordered_map<U32,FOwner> Slots;
		std::unordered_map<U32,U32> Instances;
		std::map<U64,FGroup> Groups;
		for (const auto& V : Results)
		{
			const auto& H = V.Culling.Header;
			if (!Views.erase(V.View) || V.SceneSnapshot!=Scene || V.GeometrySnapshot!=Geometry ||
				V.TextureSnapshot!=Texture || V.Version!=KVertexVersion || V.Fault || V.Overflow ||
				V.Valid!=V.Attempted || V.Valid>V.Capacity || H[27]!=KViewVersion || H[28]!=V.View ||
				H[2] || H[4] || H[9] || H[11] || H[10]>H[31] || H[10]!=V.Culling.Demands.size())
				return Fail(Error,"invalid or incomplete view streaming source");

			// Verify identities across the entire snapshot but count each
			// instance/group once per view, including fully resident groups.
			std::unordered_set<U64> Seen;
			U32 Expanded{}, Direct{};
			for (const auto& Row : V.Culling.Demands)
			{
				const auto& D = Row.Demand;
				constexpr U32 Highest = std::bit_cast<U32>((std::numeric_limits<float>::max)());
				if (!Row.Generation || Row.Slot==KInvalid || Row.Instance==KInvalid ||
					!D.Priority || D.Priority>Highest || Row.DirectPriority>D.Priority ||
					Row.Expanded>1 || !Stream.MatchesGroup(D,Row.Level))
					return Fail(Error,"invalid view streaming group or generation");
				const FOwner Owner{Row.Generation,Row.Instance,D.Resource};
				if (Slots.try_emplace(Row.Slot,Owner).first->second!=Owner ||
					Instances.try_emplace(Row.Instance,Row.Slot).first->second!=Row.Slot ||
					!Seen.insert(Key(Row.Slot,D.Group)).second)
					return Fail(Error,"duplicate or conflicting view streaming instance");
				auto& G = Groups.try_emplace(Group(D),FGroup{D,Row.Expanded,0}).first->second;
				if (G.Expanded!=Row.Expanded || Out.Raw==UINT64_MAX)
					return Fail(Error,"inconsistent view streaming group state");
				G.Demand.Priority = (std::max)(G.Demand.Priority,D.Priority);
				++G.Hits;
				++Out.Raw;
				Expanded += Row.Expanded;
				Direct += Row.DirectPriority?1u:0u;
			}
			if (H[12]!=Expanded || H[13]!=Direct)
				return Fail(Error,"inconsistent view streaming totals");
		}

		Out.Closures.reserve(Groups.size());
		Out.Hits.reserve(Groups.size());
		for (const auto& Entry : Groups)
		{
			Out.Closures.push_back({Entry.second.Demand,{}});
			Out.Hits.push_back(Entry.second.Hits);
		}
		return true;
	}

	// Both arrays are in increasing resource/group order. Probe without
	// detaching pages: a newer source may replace an unstarted generation.
	void Activate(FSource&& Source)
	{
		Active = std::move(Source);
		auto Prev = Cache.begin();
		for (std::size_t I=0; I<Active.Closures.size(); ++I)
		{
			const auto K = Group(Active.Closures[I].Demand);
			while (Prev!=Cache.end() && Group(Prev->Demand)<K) ++Prev;
			if (Prev==Cache.end() || Group(Prev->Demand)!=K) Active.Missing.push_back(I);
		}
	}

	bool Publish(std::string& Error, const FObserver& Observer)
	{
		while (Active.Source && Active.Completed==Active.BatchCount())
		{
			auto Prev = Cache.begin();
			U64 PageCount{};
			for (auto& C : Active.Closures)
			{
				if (C.Pages.empty())
				{
					// Empty here can only denote a cache hit: every GPU
					// closure includes the nonempty pinned prefix.
					while (Prev!=Cache.end() && Group(Prev->Demand)<Group(C.Demand)) ++Prev;
					if (Prev==Cache.end() || Group(Prev->Demand)!=Group(C.Demand) ||
						Prev->Demand.Generation!=C.Demand.Generation)
						return Fail(Error,"missing cached view streaming group");
					C.Pages = std::move(Prev->Pages);
				}
				PageCount += C.Pages.size();
			}
			std::vector<U32> Admitted(Observer?Active.Closures.size():0);
			if (!Stream.Select(Active.Source,Active.Closures,Active.Hits,Error,Active.Trim,Admitted))
				return false;
			Counters.Selected = Active.Source;
			++Counters.Decisions;
			Counters.PeakCachedPages = (std::max)(Counters.PeakCachedPages,PageCount);
			if (Observer)
				Observer({Active.Source,Active.Raw,Active.Closures.size()-Active.Missing.size(),
					Active.Sent,Active.Trim,Stream.Stats(),Active.Closures,Active.Hits,Admitted});
			Cache = std::move(Active.Closures);
			Activate(std::exchange(Pending,FSource{}));
		}
		return true;
	}

	GeometryGpu::FGeometryStream& Stream;
	FStats Counters;
	U64 LastEpoch{}, LastSnapshot{};
	std::unordered_map<U64,FTicket> Outstanding;
	std::vector<FClosure> Cache;
	FSource Active, Pending;
};
} // namespace Maho::GpuScene
