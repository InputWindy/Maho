/// Cross-frame, bounded MVRS reads. See docs/ue_distill/RenderResidency.md.
/// A single owner requests, inspects and releases results. Workers only
/// deliver verified bytes. They never dereference physical pool slots.
#pragma once

#include <VirtualResource/VirtualResource.h>

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace Maho::PageStreaming
{
using U64 = std::uint64_t;
using U32 = std::uint32_t;

struct FReadBudget
{
	U32 Workers{}, Requests{};
	U64 StoredBytes{}, DecodedBytes{};
};

struct FPageKey
{
	FVirtualResourceId Resource;
	FContentHash256 DirectoryHash;
	U64 ResourceGeneration{}, PageId{};
	[[nodiscard]] bool operator==(const FPageKey&) const noexcept = default;
};

/// Idempotent Request returns the existing ticket. Coordinating multiple
/// consumers (and deciding when the last consumer cancels) belongs to the owner.
struct FReadTicket
{
	U32 Index{};
	U64 Serial{};
	std::shared_ptr<const void> Owner;
	[[nodiscard]] bool operator==(const FReadTicket&) const noexcept = default;
};

enum class ERequest : std::uint8_t { Invalid, TooLarge, Full, Duplicate, Started };

struct FReadStats
{
	U64 PeakRequests{}, PeakStored{}, PeakDecoded{}, Requests{}, Duplicates{}, Deferred{};
	U64 Cancelled{}, Discarded{}, Failed{}, ReadRanges{}, ReadBytes{}, DecodedBytes{};
};

struct FReadResult
{
	FPageKey Key;
	FVirtualReadRange Range{};
	bool Valid{};
	std::vector<std::byte> Bytes;
};

/// Both the ready and pending queues count against all three limits.
/// Cancelled workers keep their original reservation until they return.
/// Destructor joins active calls. Release the queue before unloading VFS.
class FPageReadQueue final
{
	struct FHash
	{
		[[nodiscard]] std::size_t operator()(const FPageKey& Key) const noexcept
		{
			// Hash only indexes buckets. Equality always checks both full digests.
			return static_cast<std::size_t>(Key.Resource.BuildKey.Words[0] ^ Key.DirectoryHash.Words[0]
				^ (Key.ResourceGeneration << 32) ^ Key.PageId);
		}
	};
	enum class EState : std::uint8_t { Free, Queued, Reading, Cancelled, Ready };
	struct FEntry
	{
		EState State{};
		U64 Serial{}, Stored{}, Decoded{};
		std::shared_ptr<const FVirtualResourceReader> Reader;
		FReadResult Result;
	};

public:
	FPageReadQueue() = default;
	FPageReadQueue(const FPageReadQueue&) = delete;
	FPageReadQueue& operator=(const FPageReadQueue&) = delete;
	~FPageReadQueue() { Shutdown(); }

	[[nodiscard]] bool Start(FReadBudget Limits)
	{
		if (Stopping || Budget.Requests || !Limits.Workers || Limits.Workers > Limits.Requests ||
			!Limits.StoredBytes || !Limits.DecodedBytes) return false;
		Budget = Limits;
		try
		{
			Entries.resize(Budget.Requests);
			Free.reserve(Budget.Requests);
			for (U32 I=0; I<Budget.Requests; ++I) Free.push_back(Budget.Requests-1-I);
			for (U32 I=0; I<Budget.Workers; ++I) Workers.emplace_back([this] { Run(); });
		}
		catch (...)
		{
			Shutdown();
			return false;
		}
		return true;
	}

	void Shutdown()
	{
		{
			std::lock_guard Guard(Mutex);
			Stopping = true;
		}
		Wake.notify_all();
		Workers.clear();
		Pending.clear();
		Lookup.clear();
		Entries.clear();
	}

	[[nodiscard]] ERequest Request(std::shared_ptr<const FVirtualResourceReader> Reader,
		U64 ResourceGeneration, U64 PageId, FReadTicket& Ticket)
	{
		Ticket = {};
		const auto* D = Reader ? Reader->GetDirectory() : nullptr;
		const auto* P = D ? D->FindPage(PageId) : nullptr;
		if (!P || !ResourceGeneration || Stopping || !Budget.Requests) return ERequest::Invalid;
		if (P->LogicalBytes > Budget.DecodedBytes || P->StoredBytes > Budget.StoredBytes)
			return ERequest::TooLarge;
		const FPageKey Key{D->Identity,D->DirectoryHash,ResourceGeneration,PageId};
		std::lock_guard Guard(Mutex);
		if (const auto It = Lookup.find(Key); It != Lookup.end())
		{
			++Stats.Duplicates;
			Ticket = It->second;
			return ERequest::Duplicate;
		}
		if (Serial == UINT64_MAX) return ERequest::Invalid;
		if (Free.empty() || P->StoredBytes > Budget.StoredBytes-Stored ||
			P->LogicalBytes > Budget.DecodedBytes-Decoded)
		{
			++Stats.Deferred;
			return ERequest::Full;
		}
		const auto Index = Free.back();
		Free.pop_back();
		auto& E = Entries[Index];
		E.State = EState::Queued;
		E.Serial = ++Serial;
		E.Reader = std::move(Reader);
		E.Result.Key = Key;
		E.Stored = P->StoredBytes;
		E.Decoded = P->LogicalBytes;
		Stored += E.Stored;
		Decoded += E.Decoded;
		Ticket = {Index,Serial,Owner};
		Lookup.emplace(Key,Ticket);
		Pending.push_back(Index);
		++Stats.Requests;
		Stats.PeakRequests = (std::max<U64>)(Stats.PeakRequests,Budget.Requests-Free.size());
		Stats.PeakStored = (std::max)(Stats.PeakStored,Stored);
		Stats.PeakDecoded = (std::max)(Stats.PeakDecoded,Decoded);
		Wake.notify_one();
		return ERequest::Started;
	}

	/// Stable until Release, Cancel or Shutdown on the owner. No implicit wait.
	[[nodiscard]] const FReadResult* Inspect(FReadTicket Ticket) const
	{
		std::lock_guard Guard(Mutex);
		if (Ticket.Owner != Owner || Ticket.Index >= Entries.size()) return nullptr;
		const auto& E = Entries[Ticket.Index];
		return E.State == EState::Ready && E.Serial == Ticket.Serial ? &E.Result : nullptr;
	}

	[[nodiscard]] bool Release(FReadTicket Ticket)
	{
		std::lock_guard Guard(Mutex);
		if (Ticket.Owner != Owner || Ticket.Index >= Entries.size()) return false;
		auto& E = Entries[Ticket.Index];
		if (E.State != EState::Ready || E.Serial != Ticket.Serial) return false;
		Lookup.erase(E.Result.Key);
		Retire(Ticket.Index);
		return true;
	}

	[[nodiscard]] bool Cancel(FReadTicket Ticket)
	{
		std::lock_guard Guard(Mutex);
		if (Ticket.Owner != Owner || Ticket.Index >= Entries.size()) return false;
		auto& E = Entries[Ticket.Index];
		if (E.State == EState::Free || E.State == EState::Cancelled || E.Serial != Ticket.Serial) return false;
		Lookup.erase(E.Result.Key);
		++Stats.Cancelled;
		if (E.State == EState::Reading) E.State = EState::Cancelled;
		else
		{
			if (E.State == EState::Queued) std::erase(Pending,Ticket.Index);
			Retire(Ticket.Index);
		}
		return true;
	}

	[[nodiscard]] FReadStats GetStats() const
	{
		std::lock_guard Guard(Mutex);
		return Stats;
	}

private:
	void Retire(U32 Index)
	{
		auto& E = Entries[Index];
		Stored -= E.Stored;
		Decoded -= E.Decoded;
		E = {};
		Free.push_back(Index);
	}

	void Run()
	{
		for (;;)
		{
			std::unique_lock Lock(Mutex);
			Wake.wait(Lock,[this] { return Stopping || !Pending.empty(); });
			if (Stopping) return;
			const U32 Index = Pending.front();
			Pending.pop_front();
			auto& E = Entries[Index];
			E.State = EState::Reading;
			Lock.unlock();

			// A reading reservation is immutable except for cancellation
			// under the mutex. No queue lock across storage or decoding.
			auto& Result = E.Result;
			FVirtualReadTrace Trace;
			try
			{
				Result.Valid = E.Reader->ReadPage(Result.Key.PageId,Result.Bytes,&Trace);
			}
			catch (...)
			{
				Result.Valid = false;
				Result.Bytes.clear();
			}
			if (!Trace.empty()) Result.Range = Trace.front();

			Lock.lock();
			Stats.ReadRanges += Trace.size();
			Stats.ReadBytes += Result.Range.Bytes;
			Stats.DecodedBytes += Result.Bytes.size();
			if (!Result.Valid) ++Stats.Failed;
			if (E.State == EState::Cancelled)
			{
				// The key may already refer to a newer request. Never erase it here.
				++Stats.Discarded;
				Retire(Index);
			}
			else E.State = EState::Ready;
		}
	}

	const std::shared_ptr<const void> Owner = std::make_shared<std::byte>();
	FReadBudget Budget;
	mutable std::mutex Mutex;
	std::condition_variable Wake;
	bool Stopping{};
	U64 Serial{}, Stored{}, Decoded{};
	FReadStats Stats;
	std::vector<FEntry> Entries;
	std::vector<U32> Free;
	std::deque<U32> Pending;
	std::unordered_map<FPageKey,FReadTicket,FHash> Lookup;
	std::vector<std::jthread> Workers;
};
} // namespace Maho::PageStreaming
