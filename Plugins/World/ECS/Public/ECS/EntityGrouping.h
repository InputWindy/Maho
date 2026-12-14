/// @file Group validated live locations without indexing the entire registry.
#pragma once

#include <ECS/EntityPublication.h>

#include <algorithm>
#include <array>
#include <bit>
#include <memory>
#include <vector>

namespace Maho
{

/// Select the scratch and work tradeoff when physical rows arrive out of order.
enum class EColumnGroupingType : std::uint8_t { Comparison, Radix, Bitmap };

namespace Detail
{

/// Scratch belongs to one plan. See docs/ue_distill/ME03_COLUMN_KERNELS.md
/// for the ordering, stable digit scatter and set-bit iteration references.
class FColumnGrouping
{
	using FRows = std::vector<FChangeLocation>;

public:
	explicit FColumnGrouping(EColumnGroupingType InType) noexcept : Type(InType) {}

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

	/// Only locations freshly resolved during a structure-stable phase are valid.
	void Order(FRows& Rows)
	{
		if (!std::is_sorted(Rows.begin(), Rows.end(), Before))
		{
			switch (Type)
			{
			case EColumnGroupingType::Bitmap:
				if (!Bitmaps)
				{
					Bitmaps = std::make_unique<FBitmaps>();
				}
				Bitmaps->Order(Rows);
				return; // Each physical row owns a single bit.
			case EColumnGroupingType::Radix:
				RadixSort(Rows);
				break;
			default:
				std::sort(Rows.begin(), Rows.end(), Before);
				break;
			}
		}
		const auto Last = std::unique(Rows.begin(), Rows.end(), [](const auto& A, const auto& B)
		{
			return SameChunk(A, B) && A.RowIndex == B.RowIndex;
		});
		Rows.erase(Last, Rows.end());
	}

	[[nodiscard]] std::size_t ReservedBytes() const noexcept
	{
		return Scratch.capacity() * sizeof(FChangeLocation)
			+ (Bitmaps ? sizeof(FBitmaps) + Bitmaps->ReservedBytes() : 0);
	}

private:
	// One histogram on the stack, independent of the most significant varying
	// byte. Stable passes make the last field processed the primary key.
	template <auto Field>
	static void Scatter(FChangeLocation*& Input, FChangeLocation*& Output, std::size_t Count,
		std::uint32_t Varying) noexcept
	{
		for (unsigned Shift = 0; Varying; Varying >>= 8, Shift += 8)
		{
			if (!(Varying & 255u))
			{
				continue;
			}
			const auto Digit = [Shift](const FChangeLocation& Row) { return (Row.*Field >> Shift) & 255u; };
			std::array<std::size_t, 256> Offsets{};
			for (std::size_t I = 0; I < Count; ++I)
			{
				++Offsets[Digit(Input[I])];
			}
			std::size_t End = 0;
			for (auto& Offset : Offsets)
			{
				const auto Size = Offset;
				Offset = End;
				End += Size;
			}
			for (std::size_t I = 0; I < Count; ++I)
			{
				Output[Offsets[Digit(Input[I])]++] = Input[I];
			}
			std::swap(Input, Output);
		}
	}

	void RadixSort(FRows& Rows)
	{
		const auto First = Rows.front();
		FChangeLocation Varying{ 0, 0, 0 };
		for (const auto& Row : Rows)
		{
			Varying.RowIndex |= Row.RowIndex ^ First.RowIndex;
			Varying.ChunkIndex |= Row.ChunkIndex ^ First.ChunkIndex;
			Varying.ArchetypeId |= Row.ArchetypeId ^ First.ArchetypeId;
		}

		if (Scratch.size() < Rows.size())
		{
			Scratch.resize(Rows.size());
		}
		auto* Input = Rows.data();
		auto* Output = Scratch.data();
		Scatter<&FChangeLocation::RowIndex>(Input, Output, Rows.size(), Varying.RowIndex);
		Scatter<&FChangeLocation::ChunkIndex>(Input, Output, Rows.size(), Varying.ChunkIndex);
		Scatter<&FChangeLocation::ArchetypeId>(Input, Output, Rows.size(), Varying.ArchetypeId);
		if (Input != Rows.data())
		{
			std::copy_n(Input, Rows.size(), Rows.data());
		}
	}

	struct FBitmaps
	{
		// Each live row stores at least its entity in this same chunk.
		static constexpr std::size_t KMaxRows = KChunkBytes / sizeof(FEntity);
		static constexpr std::size_t KWords = (KMaxRows + 63) / 64;

		struct FPage
		{
			std::array<std::uint64_t, KWords> Bits{};
			std::size_t Slot = 0;
		};

		struct FKey
		{
			std::uint32_t ArchetypeId;
			std::uint32_t ChunkIndex;
			std::size_t Page;
		};

		std::vector<FPage> Pages;
		std::vector<FKey> Keys;
		std::vector<std::size_t> Slots;

		[[nodiscard]] std::size_t ReservedBytes() const noexcept
		{
			return Pages.capacity() * sizeof(FPage) + Keys.capacity() * sizeof(FKey)
				+ Slots.capacity() * sizeof(std::size_t);
		}

		// Reuse the two-field mixer and compare both full fields on collisions.
		std::size_t Find(std::uint32_t ArchetypeId, std::uint32_t ChunkIndex) const noexcept
		{
			const auto Mask = Slots.size() - 1;
			auto Slot = static_cast<std::size_t>(MixEntityIdentity({ ArchetypeId, ChunkIndex })) & Mask;
			while (Slots[Slot])
			{
				const auto& Key = Keys[Slots[Slot] - 1];
				if (Key.ArchetypeId == ArchetypeId && Key.ChunkIndex == ChunkIndex)
				{
					break;
				}
				Slot = (Slot + 1) & Mask;
			}
			return Slot;
		}

		FPage& Touch(const FChangeLocation& Row)
		{
			auto Slot = Find(Row.ArchetypeId, Row.ChunkIndex);
			if (Slots[Slot])
			{
				return Pages[Slots[Slot] - 1];
			}
			// Grow on a new key only. Never clear the historical high-water mark
			// on a subsequent small query.
			if (Keys.size() == Slots.size() / 2)
			{
				Slots.resize(Slots.size() * 2);
				std::fill(Slots.begin(), Slots.end(), 0);
				for (const auto& Key : Keys)
				{
					const auto NewSlot = Find(Key.ArchetypeId, Key.ChunkIndex);
					Pages[Key.Page].Slot = NewSlot;
					Slots[NewSlot] = Key.Page + 1;
				}
				Slot = Find(Row.ArchetypeId, Row.ChunkIndex);
			}
			auto& Page = Pages.emplace_back();
			Keys.push_back({ Row.ArchetypeId, Row.ChunkIndex, Keys.size() });
			Page.Slot = Slot;
			Slots[Slot] = Keys.size();
			return Page;
		}

		void Order(FRows& Rows)
		{
			struct FReset
			{
				FBitmaps& Owner;
				~FReset()
				{
					for (const auto& Key : Owner.Keys)
					{
						Owner.Slots[Owner.Pages[Key.Page].Slot] = 0;
					}
					Owner.Keys.clear();
					Owner.Pages.clear();
				}
			} Reset{ *this };

			if (Slots.empty())
			{
				Slots.resize(2);
			}
			for (const auto& Row : Rows)
			{
				Touch(Row).Bits[Row.RowIndex / 64] |= std::uint64_t{ 1 } << (Row.RowIndex % 64);
			}

			// Sort compact references only. Slots are no longer queried from here on.
			std::sort(Keys.begin(), Keys.end(), [](const FKey& A, const FKey& B)
			{
				return A.ArchetypeId != B.ArchetypeId ? A.ArchetypeId < B.ArchetypeId : A.ChunkIndex < B.ChunkIndex;
			});
			std::size_t Count = 0;
			for (const auto& Key : Keys)
			{
				std::uint32_t Base = 0;
				for (auto Word : Pages[Key.Page].Bits)
				{
					while (Word)
					{
						const auto Row = Base + static_cast<std::uint32_t>(std::countr_zero(Word));
						Rows[Count++] = { Key.ArchetypeId, Key.ChunkIndex, Row };
						Word &= Word - 1;
					}
					Base += 64;
				}
			}
			Rows.resize(Count);
		}
	};

	EColumnGroupingType Type;
	FRows Scratch;
	std::unique_ptr<FBitmaps> Bitmaps;
};

} // namespace Detail
} // namespace Maho
