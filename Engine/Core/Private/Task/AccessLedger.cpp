#include <Core/Task/AccessLedger.h>

#include <algorithm>
#include <array>
#include <unordered_map>

namespace Maho
{
namespace
{

[[nodiscard]] constexpr bool IntervalsOverlap(
	std::uintptr_t A0, std::uintptr_t A1,
	std::uintptr_t B0, std::uintptr_t B1) noexcept
{
	return A0 < B1 && B0 < A1;
}

[[nodiscard]] constexpr bool IntervalCovers(
	std::uintptr_t Outer0, std::uintptr_t Outer1,
	std::uintptr_t Inner0, std::uintptr_t Inner1) noexcept
{
	return Outer0 <= Inner0 && Inner1 <= Outer1;
}

struct FAccessor
{
	FTaskHandle   Handle{};
	std::uint64_t Frame = 0;
};

struct FReaderList
{
	static constexpr std::size_t KInlineCap = 4;

	std::array<FAccessor, KInlineCap> Inline{};
	std::uint32_t                     InlineCount = 0;
	std::vector<FAccessor>            Overflow;

	void PushUnique(FAccessor Entry)
	{
		for (std::uint32_t I = 0; I < InlineCount; ++I)
		{
			if (Inline[I].Handle == Entry.Handle)
			{
				return;
			}
		}
		for (const FAccessor& Existing : Overflow)
		{
			if (Existing.Handle == Entry.Handle)
			{
				return;
			}
		}
		if (InlineCount < KInlineCap)
		{
			Inline[InlineCount++] = Entry;
		}
		else
		{
			Overflow.push_back(Entry);
		}
	}

	void Clear() noexcept
	{
		InlineCount = 0;
		Overflow.clear();
	}

	[[nodiscard]] std::size_t Size() const noexcept { return InlineCount + Overflow.size(); }

	void PruneOlderThan(std::uint64_t CurrentFrame, std::size_t K) noexcept
	{
		const auto TooOld = [CurrentFrame, K](const FAccessor& Accessor) noexcept
		{
			return CurrentFrame >= Accessor.Frame && (CurrentFrame - Accessor.Frame) >= K;
		};

		std::uint32_t WritePos = 0;
		for (std::uint32_t I = 0; I < InlineCount; ++I)
		{
			if (!TooOld(Inline[I]))
			{
				Inline[WritePos++] = Inline[I];
			}
		}
		InlineCount = WritePos;

		if (!Overflow.empty())
		{
			Overflow.erase(std::remove_if(Overflow.begin(), Overflow.end(), TooOld), Overflow.end());
		}
	}

	template <typename TFn>
	void ForEach(TFn&& Fn) const
	{
		for (std::uint32_t I = 0; I < InlineCount; ++I)
		{
			Fn(Inline[I]);
		}
		for (const FAccessor& Entry : Overflow)
		{
			Fn(Entry);
		}
	}
};

struct FSlotState
{
	std::uintptr_t BeginAddr        = 0;
	std::uintptr_t EndAddr          = 0;
	std::uint64_t  LastTouchedFrame = 0;
	bool           bHasWriter       = false;
	FAccessor      Writer{};
	FReaderList    ReadersSince;
};

struct FRegionBucket
{
	// O(1) fast path for single-element accesses keyed by BeginAddr.
	std::unordered_map<std::uintptr_t, FSlotState> ExactSlots;

	// Contiguous span accesses `[BeginAddr, EndAddr)` (typically empty or a small handful).
	std::vector<FSlotState>                        RangeSlots;
};

} // namespace

struct FMemoryAccessLedger::FImpl
{
	explicit FImpl(std::size_t InK)
		: K(InK == 0 ? 1 : InK)
	{
	}

	std::size_t                                     K = 2;
	std::unordered_map<const void*, FRegionBucket>  Regions;

	void PruneSlot(FSlotState& State, std::uint64_t Frame) const noexcept
	{
		State.ReadersSince.PruneOlderThan(Frame, K);
		if (State.bHasWriter && Frame >= State.Writer.Frame && (Frame - State.Writer.Frame) >= K)
		{
			State.bHasWriter = false;
		}
	}

	static void AppendPredUnique(std::vector<FTaskHandle>& Out, FTaskHandle Candidate)
	{
		if (!Candidate.IsValid())
		{
			return;
		}
		if (std::find(Out.begin(), Out.end(), Candidate) == Out.end())
		{
			Out.push_back(Candidate);
		}
	}

	void CollectSlotConflicts(FSlotState& State, std::uint64_t Frame, const FAccessClaim& Claim,
		std::vector<FTaskHandle>& OutPreds) const
	{
		PruneSlot(State, Frame);
		const bool bWrite = (Claim.Mode == EAccessMode::Write);

		if (State.bHasWriter)
		{
			if (bWrite || Claim.Ordering == EAccessOrdering::Strict)
			{
				AppendPredUnique(OutPreds, State.Writer.Handle);
			}
		}

		if (bWrite)
		{
			State.ReadersSince.ForEach([&OutPreds](const FAccessor& Reader)
			{
				AppendPredUnique(OutPreds, Reader.Handle);
			});
		}
	}
};

FMemoryAccessLedger::FMemoryAccessLedger(std::size_t InFramesInFlight)
	: Impl(std::make_unique<FImpl>(InFramesInFlight))
{
}

FMemoryAccessLedger::~FMemoryAccessLedger() = default;

void FMemoryAccessLedger::DerivePredecessors(std::uint64_t Frame, std::span<const FAccessClaim> Claims,
	std::vector<FTaskHandle>& OutPredecessors)
{
	for (const FAccessClaim& Claim : Claims)
	{
		if (Claim.IsEmpty())
		{
			continue;
		}

		const auto RegIt = Impl->Regions.find(Claim.Region);
		if (RegIt == Impl->Regions.end())
		{
			continue;
		}
		FRegionBucket& Bucket = RegIt->second;

		if (!Claim.bIsRange)
		{
			// 1. O(1) exact point match
			if (const auto ExactIt = Bucket.ExactSlots.find(Claim.BeginAddr); ExactIt != Bucket.ExactSlots.end())
			{
				Impl->CollectSlotConflicts(ExactIt->second, Frame, Claim, OutPredecessors);
			}

			// 2. Check any active spans overlapping this point
			for (FSlotState& RangeSlot : Bucket.RangeSlots)
			{
				if (IntervalsOverlap(Claim.BeginAddr, Claim.EndAddr, RangeSlot.BeginAddr, RangeSlot.EndAddr))
				{
					Impl->CollectSlotConflicts(RangeSlot, Frame, Claim, OutPredecessors);
				}
			}
		}
		else
		{
			// 1. Check all overlapping spans
			for (FSlotState& RangeSlot : Bucket.RangeSlots)
			{
				if (IntervalsOverlap(Claim.BeginAddr, Claim.EndAddr, RangeSlot.BeginAddr, RangeSlot.EndAddr))
				{
					Impl->CollectSlotConflicts(RangeSlot, Frame, Claim, OutPredecessors);
				}
			}

			// 2. Check any point slots falling inside this span (catches Element <-> Span aliasing!)
			for (auto& [Addr, ExactSlot] : Bucket.ExactSlots)
			{
				if (IntervalsOverlap(Claim.BeginAddr, Claim.EndAddr, ExactSlot.BeginAddr, ExactSlot.EndAddr))
				{
					Impl->CollectSlotConflicts(ExactSlot, Frame, Claim, OutPredecessors);
				}
			}
		}
	}
}

void FMemoryAccessLedger::Commit(FTaskHandle Handle, std::uint64_t Frame,
	std::span<const FAccessClaim> Claims)
{
	if (!Handle.IsValid())
	{
		return;
	}

	for (const FAccessClaim& Claim : Claims)
	{
		if (Claim.IsEmpty())
		{
			continue;
		}

		FRegionBucket& Bucket = Impl->Regions[Claim.Region];
		const bool bWrite = (Claim.Mode == EAccessMode::Write);

		if (!Claim.bIsRange)
		{
			FSlotState& State = Bucket.ExactSlots[Claim.BeginAddr];
			Impl->PruneSlot(State, Frame);
			State.BeginAddr        = Claim.BeginAddr;
			State.EndAddr          = Claim.EndAddr;
			State.LastTouchedFrame = Frame;

			if (bWrite)
			{
				State.bHasWriter = true;
				State.Writer     = FAccessor{ Handle, Frame };
				State.ReadersSince.Clear();
			}
			else
			{
				State.ReadersSince.PushUnique(FAccessor{ Handle, Frame });
			}
		}
		else
		{
			// A Write span already waited for every overlapping point/range in DerivePredecessors,
			// so it completely supersedes any point OR range slots fully covered by [Begin, End).
			if (bWrite)
			{
				for (auto It = Bucket.ExactSlots.begin(); It != Bucket.ExactSlots.end(); )
				{
					if (IntervalCovers(Claim.BeginAddr, Claim.EndAddr,
							It->second.BeginAddr, It->second.EndAddr))
					{
						It = Bucket.ExactSlots.erase(It);
					}
					else
					{
						++It;
					}
				}

				Bucket.RangeSlots.erase(
					std::remove_if(Bucket.RangeSlots.begin(), Bucket.RangeSlots.end(),
						[&Claim](const FSlotState& Existing) noexcept
						{
							return IntervalCovers(Claim.BeginAddr, Claim.EndAddr,
								Existing.BeginAddr, Existing.EndAddr);
						}),
					Bucket.RangeSlots.end());
			}

			// Reuse an existing identical interval slot if present; otherwise append.
			FSlotState* Target = nullptr;
			for (FSlotState& Existing : Bucket.RangeSlots)
			{
				if (Existing.BeginAddr == Claim.BeginAddr && Existing.EndAddr == Claim.EndAddr)
				{
					Target = &Existing;
					break;
				}
			}
			if (Target == nullptr)
			{
				Bucket.RangeSlots.push_back(FSlotState{ Claim.BeginAddr, Claim.EndAddr, Frame, false, {}, {} });
				Target = &Bucket.RangeSlots.back();
			}

			Impl->PruneSlot(*Target, Frame);
			Target->LastTouchedFrame = Frame;

			if (bWrite)
			{
				Target->bHasWriter = true;
				Target->Writer     = FAccessor{ Handle, Frame };
				Target->ReadersSince.Clear();
			}
			else
			{
				Target->ReadersSince.PushUnique(FAccessor{ Handle, Frame });
			}
		}
	}
}

std::vector<FTaskHandle> FMemoryAccessLedger::Record(FTaskHandle Handle, std::uint64_t Frame,
	std::span<const FAccessClaim> Claims)
{
	std::vector<FTaskHandle> Preds;
	Preds.reserve(Claims.size());
	DerivePredecessors(Frame, Claims, Preds);
	Commit(Handle, Frame, Claims);
	return Preds;
}

std::size_t FMemoryAccessLedger::CollectExpiredSlots(std::uint64_t CurrentFrame)
{
	const auto IsExpired = [CurrentFrame, K = Impl->K](const FSlotState& S) noexcept
	{
		return CurrentFrame >= S.LastTouchedFrame && (CurrentFrame - S.LastTouchedFrame) >= K;
	};

	std::size_t Removed = 0;
	for (auto RegIt = Impl->Regions.begin(); RegIt != Impl->Regions.end(); )
	{
		FRegionBucket& Bucket = RegIt->second;

		for (auto It = Bucket.ExactSlots.begin(); It != Bucket.ExactSlots.end(); )
		{
			if (IsExpired(It->second))
			{
				It = Bucket.ExactSlots.erase(It);
				++Removed;
			}
			else
			{
				++It;
			}
		}

		const std::size_t BeforeRanges = Bucket.RangeSlots.size();
		Bucket.RangeSlots.erase(
			std::remove_if(Bucket.RangeSlots.begin(), Bucket.RangeSlots.end(), IsExpired),
			Bucket.RangeSlots.end());
		Removed += (BeforeRanges - Bucket.RangeSlots.size());

		if (Bucket.ExactSlots.empty() && Bucket.RangeSlots.empty())
		{
			RegIt = Impl->Regions.erase(RegIt);
		}
		else
		{
			++RegIt;
		}
	}
	return Removed;
}

std::size_t FMemoryAccessLedger::ActiveEntryCount() const noexcept
{
	std::size_t Total = 0;
	for (const auto& [Region, Bucket] : Impl->Regions)
	{
		for (const auto& [Addr, State] : Bucket.ExactSlots)
		{
			Total += (State.bHasWriter ? 1u : 0u) + State.ReadersSince.Size();
		}
		for (const FSlotState& State : Bucket.RangeSlots)
		{
			Total += (State.bHasWriter ? 1u : 0u) + State.ReadersSince.Size();
		}
	}
	return Total;
}

std::size_t FMemoryAccessLedger::TrackedSlotCount() const noexcept
{
	std::size_t Total = 0;
	for (const auto& [Region, Bucket] : Impl->Regions)
	{
		Total += Bucket.ExactSlots.size() + Bucket.RangeSlots.size();
	}
	return Total;
}

std::size_t FMemoryAccessLedger::FramesInFlight() const noexcept
{
	return Impl->K;
}

void FMemoryAccessLedger::Clear() noexcept
{
	Impl->Regions.clear();
}

} // namespace Maho
