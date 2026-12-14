/// @file Per-world reverse ownership. Only logical map nodes are borrowed, never ECS rows.
#pragma once

#include <ECS/IECS.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <vector>

namespace Maho
{

struct FLogicalObject;

namespace WorldDetail
{

/// One primary binding per local ECS slot. Other registries may use the same
/// slot concurrently, with distinct generations from the shared ECS service.
class FPartDirectory
{
public:
	[[nodiscard]] const FLogicalObject* Find(FEntity Part) const noexcept
	{
		const auto* Leaf = Locate(Part.Index);
		if (!Leaf || !Part.IsValid())
		{
			return nullptr;
		}
		const auto Current = Leaf->Get(Part.Index);
		if (Current.Generation == Part.Generation)
		{
			return Current.Owner;
		}
		if (!Current.Generation || Overflow.empty())
		{
			return nullptr;
		}
		const auto It = Overflow.find(Key(Part));
		return It != Overflow.end() ? It->second : nullptr;
	}

	[[nodiscard]] bool Add(FEntity Part, const FLogicalObject& Owner)
	{
		if (!Part.IsValid())
		{
			return false;
		}
		const auto Top = Part.Index / KBranchSize;
		const auto Middle = Part.Index / KSlots % KPages;
		if (Top >= Branches.size())
		{
			Branches.resize(Top + 1);
		}
		if (!Branches[Top])
		{
			Branches[Top] = std::make_unique<FBranch>();
		}
		auto& Branch = *Branches[Top];
		if (Middle >= Branch.Pages.size())
		{
			Branch.Pages.resize(Middle + 1);
		}
		auto& Leaf = Branch.Pages[Middle];
		const auto Current = Leaf.Get(Part.Index);
		if (Current.Generation == Part.Generation)
		{
			return false;
		}
		if (Current.Generation != 0)
		{
			return Overflow.emplace(Key(Part), &Owner).second;
		}
		Leaf.Insert(Part, Owner);
		++Branch.Count;
		return true;
	}

	void Remove(FEntity Part)
	{
		const auto* Found = Locate(Part.Index);
		if (!Found || !Part.IsValid())
		{
			return;
		}
		if (Found->Get(Part.Index).Generation != Part.Generation)
		{
			Overflow.erase(Key(Part));
			return;
		}
		const auto Top = Part.Index / KBranchSize;
		auto& Branch = *Branches[Top];
		auto& Leaf = Branch.Pages[Part.Index / KSlots % KPages];
		if (!Overflow.empty())
		{
			const auto It = Overflow.lower_bound(Key({ Part.Index, 0 }));
			if (It != Overflow.end() && (It->first >> 32) == Part.Index)
			{
				Leaf.Set(Part.Index, { It->second, static_cast<std::uint32_t>(It->first) });
				Overflow.erase(It);
				return;
			}
		}
		Leaf.Set(Part.Index, {});
		// Keep expanded storage across occupancy changes. Reclaim it at zero.
		if (Leaf.Dense && --Leaf.Dense->Count == 0)
		{
			Leaf.Dense.reset();
		}
		if (--Branch.Count == 0)
		{
			Branches[Top].reset();
		}
	}

	void Clear()
	{
		Overflow.clear();
		Branches.clear();
	}

private:
	// Split the 32-bit slot into 12 : 12 : 8. One distant binding
	// addresses at most 4096 entries in each of two directories.
	static constexpr std::uint32_t KSlots = 256;
	static constexpr std::uint32_t KPages = 4096;
	static constexpr std::uint32_t KBranchSize = KSlots * KPages;

	struct FBinding
	{
		const FLogicalObject* Owner{};
		std::uint32_t Generation{};
	};

	struct FPage
	{
		std::array<std::uint32_t, KSlots> Generation{};
		std::array<const FLogicalObject*, KSlots> Owner{};
		std::uint32_t Count{};
	};

	struct FLeaf
	{
		// A full page first costs <= 48 payload bytes per occupied slot at
		// quarter occupancy. Until then keep compact rows sorted by slot.
		static constexpr std::size_t KExpand = KSlots / 4;
		struct FItem
		{
			FEntity Part;
			const FLogicalObject* Owner;
		};
		std::unique_ptr<FPage> Dense;
		std::vector<FItem> Sparse;

		[[nodiscard]] static bool Less(const FItem& Item, std::uint32_t Index) noexcept
		{
			return Item.Part.Index < Index;
		}

		[[nodiscard]] FBinding Get(std::uint32_t Index) const noexcept
		{
			if (Dense)
			{
				return { Dense->Owner[Index % KSlots], Dense->Generation[Index % KSlots] };
			}
			const auto It = std::lower_bound(Sparse.begin(), Sparse.end(), Index, Less);
			if (It == Sparse.end() || It->Part.Index != Index)
			{
				return {};
			}
			return { It->Owner, It->Part.Generation };
		}

		void Set(std::uint32_t Index, FBinding Value)
		{
			if (Dense)
			{
				Dense->Generation[Index % KSlots] = Value.Generation;
				Dense->Owner[Index % KSlots] = Value.Owner;
				return;
			}
			const auto It = std::lower_bound(Sparse.begin(), Sparse.end(), Index, Less);
			if (Value.Owner)
			{
				*It = { { Index, Value.Generation }, Value.Owner };
			}
			else
			{
				Sparse.erase(It);
				if (Sparse.empty())
				{
					std::vector<FItem>().swap(Sparse);
				}
			}
		}

		void Insert(FEntity Part, const FLogicalObject& Owner)
		{
			if (!Dense)
			{
				if (Sparse.size() + 1 < KExpand)
				{
					const auto It = std::lower_bound(Sparse.begin(), Sparse.end(), Part.Index, Less);
					Sparse.insert(It, { Part, &Owner });
					return;
				}
				Dense = std::make_unique<FPage>();
				for (const auto& Entry : Sparse)
				{
					Set(Entry.Part.Index, { Entry.Owner, Entry.Part.Generation });
				}
				Dense->Count = static_cast<std::uint32_t>(Sparse.size());
				std::vector<FItem>().swap(Sparse);
			}
			Set(Part.Index, { &Owner, Part.Generation });
			++Dense->Count;
		}
	};

	struct FBranch
	{
		std::vector<FLeaf> Pages;
		std::uint32_t Count{};
	};

	[[nodiscard]] const FLeaf* Locate(std::uint32_t Index) const noexcept
	{
		const auto Top = Index / KBranchSize;
		if (Top >= Branches.size() || !Branches[Top])
		{
			return nullptr;
		}
		const auto& Pages = Branches[Top]->Pages;
		const auto Middle = Index / KSlots % KPages;
		return Middle < Pages.size() ? &Pages[Middle] : nullptr;
	}

	[[nodiscard]] static constexpr std::uint64_t Key(FEntity Part) noexcept
	{
		return (std::uint64_t{ Part.Index } << 32u) | Part.Generation;
	}

	std::vector<std::unique_ptr<FBranch>> Branches;
	std::map<std::uint64_t, const FLogicalObject*> Overflow;
};

} // namespace WorldDetail

} // namespace Maho
