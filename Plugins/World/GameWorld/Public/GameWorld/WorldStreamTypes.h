/// @file Fixed-step XYZ residency contracts. See docs/ME03_STREAMING.md.
#pragma once

#include <WorldPartition/WorldSpace.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace Maho
{

struct FStreamTicket3d
{
	FEntityGuid World{};
	FWorldCell3d Key{};
	std::uint64_t Registration{};
	std::uint64_t Request{};
	std::uint64_t Version{};

	[[nodiscard]] constexpr bool operator==(const FStreamTicket3d&) const noexcept = default;
};

struct FStreamChange3d
{
	FWorldCell3d Key{};
	FStreamTicket3d Before{}; // Request == 0 denotes absence on this side.
	FStreamTicket3d After{};
};

struct FStreamReceipt3d
{
	FStreamTicket3d Ticket{};
	std::size_t BytesRead{};
};

/// @brief Concurrent reads must be independent. No references may escape this call.
/// Read from an immutable version. Return {} on failure. Use Scratch for temporary decode storage.
class IStreamSource3d
{
public:
	virtual ~IStreamSource3d() = default;
	virtual FStreamReceipt3d Read(FStreamTicket3d Ticket, std::span<std::byte> Output,
		std::span<std::byte> Scratch, const std::atomic<bool>& Cancelled) const = 0;
};

/// @brief Exact-size raw bytes from an immutable, version-specific file selected by the owner.
class FStreamFile3d final : public IStreamSource3d
{
public:
	explicit FStreamFile3d(std::filesystem::path InPath) : Path(std::move(InPath)) {}

	FStreamReceipt3d Read(FStreamTicket3d Ticket, std::span<std::byte> Output,
		std::span<std::byte>, const std::atomic<bool>& Cancelled) const override
	{
		if (Cancelled.load() || Output.size() > static_cast<std::size_t>((std::numeric_limits<std::streamsize>::max)()))
		{
			return {};
		}
		std::ifstream File(Path, std::ios::binary);
		if (!File.read(reinterpret_cast<char*>(Output.data()), static_cast<std::streamsize>(Output.size()))
			|| File.peek() != std::char_traits<char>::eof() || File.bad())
		{
			return {};
		}
		return { Ticket, Output.size() };
	}

private:
	std::filesystem::path Path;
};

struct FStreamContent3d
{
	std::uint64_t Version{};
	std::size_t Bytes{};
	std::size_t ScratchBytes{};
	std::shared_ptr<const IStreamSource3d> Source;
	std::vector<FWorldCell3d> Dependencies;
};

struct FStreamCell3d
{
	FWorldCell3d Key{};
	FBox3d Bounds{};
	std::int32_t Priority{}; // Lower first.
	FStreamContent3d Content;
};

struct FStreamRegion3d
{
	FBox3d Bounds{};
	FVec3d Focus{}; // Metric origin, independent of the query box.
	std::int32_t Priority{};
};

struct FStreamBudget3d
{
	std::size_t MaxBytes{}; // Output + scratch reservations, prepared, resident and reader-held.
	std::size_t MaxEntries{};
	std::size_t MaxInFlightBytes{};
	std::size_t MaxInFlight{};
	std::uint64_t RetainSteps{};
};

struct FStreamUsage3d
{
	std::size_t Bytes{};
	std::size_t Entries{};

	void Add(std::size_t Size) noexcept { Bytes += Size; ++Entries; }
	void Remove(std::size_t Size) noexcept { Bytes -= Size; --Entries; }
};

struct FStreamStats3d
{
	FStreamUsage3d InFlight{}; // Includes cancelled work and results not yet collected.
	std::size_t ScratchBytes{}; // Subset of InFlight.Bytes.
	FStreamUsage3d Prepared{};
	FStreamUsage3d Resident{};
	FStreamUsage3d Readers{}; // Unpublished, still owned by readers.
	std::size_t PeakBytes{};
	std::size_t PeakEntries{};
	std::size_t PeakInFlight{};
	std::size_t PeakInFlightBytes{};
	std::size_t Backlog{};
	std::size_t PeakBacklog{};
	std::uint64_t Loads{};
	std::uint64_t Reloads{};
	std::uint64_t Unloads{};
	std::uint64_t Cancelled{};
	std::uint64_t Stale{};
	std::uint64_t Failures{};
	std::uint64_t Rejected{};
	std::uint64_t MaxUnloadDelay{};

	[[nodiscard]] std::size_t Bytes() const noexcept
	{
		return InFlight.Bytes + Prepared.Bytes + Resident.Bytes + Readers.Bytes;
	}

	[[nodiscard]] std::size_t Entries() const noexcept
	{
		return InFlight.Entries + Prepared.Entries + Resident.Entries + Readers.Entries;
	}
};

enum class EStreamSelectionType : std::uint8_t
{
	RequireAll, ByPriority
};

enum class EStreamDeferralType : std::uint8_t
{
	OversizedClosure, RemainingBudget
};

struct FStreamDeferral3d
{
	FWorldCell3d Key{};
	EStreamDeferralType Reason{};
};

struct FStreamPlanStats3d
{
	std::size_t NodesVisited{};
	std::size_t LeavesTested{};
	std::size_t Hits{};
	std::size_t Roots{};
	std::size_t EdgesVisited{};
	std::size_t Selected{};
};

enum class EStreamResultType : std::uint8_t
{
	Idle, Accepted, Pending, Ready, Committed,
	Invalid, WrongStep, MissingDependency, Exhausted, SourceFailed,
	TooLarge, NeedsUnload, BlockedByReaders
};

/// @brief One immutable cell. Acquire every needed dependency in the same read phase.
class FStreamPayload3d
{
	friend class FWorldStreaming3d;

	struct FReaders
	{
		std::mutex Mutex;
		FStreamUsage3d Usage{};
	};

public:
	const FStreamTicket3d Ticket;

	[[nodiscard]] std::span<const std::byte> Bytes() const noexcept { return { Data.get(), Size }; }

	~FStreamPayload3d()
	{
		if (Readers)
		{
			Data.reset(); // Credit only after freeing the actual buffer.
			std::lock_guard Lock(Readers->Mutex);
			Readers->Usage.Remove(Size);
		}
	}

private:
	FStreamPayload3d(FStreamTicket3d InTicket, std::size_t InSize)
		: Ticket(InTicket), Size(InSize), Data(std::make_unique_for_overwrite<std::byte[]>(Size)) {}

	void Retire(const std::shared_ptr<FReaders>& Ledger)
	{
		Readers = Ledger;
		std::lock_guard Lock(Readers->Mutex);
		Readers->Usage.Add(Size);
	}

	std::size_t Size;
	std::unique_ptr<std::byte[]> Data;
	std::shared_ptr<FReaders> Readers;
};

} // namespace Maho
