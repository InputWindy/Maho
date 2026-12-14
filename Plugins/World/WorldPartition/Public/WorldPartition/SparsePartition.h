/// @file Sparse XYZ registration and occupancy. See docs/ME03_SPARSE_PARTITION.md.
#pragma once

#include <WorldPartition/WorldSpace.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace Maho
{

enum class ESparseCellStateType : std::uint8_t
{
	Invalid,
	Unregistered,
	Unloaded,
	Loaded
};

struct FSparseCell3d
{
	FWorldCell3d Key{};
	FBox3d Bounds{};
	bool bLoaded{};
};

struct FSparseQueryStats
{
	std::size_t NodesVisited{};
	std::size_t LeavesTested{};
	std::size_t Hits{};
};

/// @brief A compressed Morton trie. The owner serializes mutations against queries.
class FSparsePartition3d
{
public:
	explicit FSparsePartition3d(FWorldGrid3d InGrid = {}) noexcept : Grid(InGrid) {}
	FSparsePartition3d(const FSparsePartition3d&) = default;
	FSparsePartition3d(FSparsePartition3d&& Other) noexcept { Swap(Other); }
	FSparsePartition3d& operator=(FSparsePartition3d Other) noexcept
	{
		Swap(Other);
		return *this;
	}

	[[nodiscard]] FWorldGrid3d GetGrid() const noexcept { return Grid; }
	[[nodiscard]] std::uint64_t GetRevision() const noexcept { return Revision; }
	[[nodiscard]] std::size_t GetCount() const noexcept { return Leaves.size(); }
	[[nodiscard]] std::size_t GetAllocatedBytes() const noexcept
	{
		return Leaves.capacity() * sizeof(FLeaf) + Branches.capacity() * sizeof(FBranch);
	}

	[[nodiscard]] bool Reserve(std::size_t Capacity)
	{
		if (Capacity > KMaxCells)
		{
			return false;
		}
		if (Capacity)
		{
			Branches.reserve(Capacity - 1);
			Leaves.reserve(Capacity);
		}
		return true;
	}

	[[nodiscard]] bool Reset() noexcept
	{
		if (Leaves.empty())
		{
			return true;
		}
		if (!CanChange())
		{
			return false;
		}
		Leaves.clear();
		Branches.clear();
		Root = KNone;
		++Revision;
		return true;
	}

	/// @brief Borrowed until the next mutation or Reserve.
	[[nodiscard]] const FSparseCell3d* Find(FWorldCell3d Key) const noexcept
	{
		const auto Index = Locate(Key);
		return Index == KNone ? nullptr : &Leaf(Index).Cell;
	}

	[[nodiscard]] ESparseCellStateType State(FWorldCell3d Key) const noexcept
	{
		return ValidKey(Key) ? KnownState(Key) : ESparseCellStateType::Invalid;
	}

	/// @brief Half-open home cell, independent of any content extending across cell boundaries.
	[[nodiscard]] ESparseCellStateType StateAt(FVec3d Point) const noexcept
	{
		FWorldCell3d Key;
		return TryWorldCell(Grid, Point, Key) ? KnownState(Key) : ESparseCellStateType::Invalid;
	}

	[[nodiscard]] bool Register(FSparseCell3d Cell)
	{
		if (!ValidKey(Cell.Key) || !Cell.Bounds.IsValid() || !CanChange() || Leaves.size() >= KMaxCells)
		{
			return false;
		}
		const auto Anchor = Descend(Cell.Key);
		if (Anchor != KNone && Leaf(Anchor).Cell.Key == Cell.Key)
		{
			return false;
		}
		// Allocate both arrays before publishing either side of the splice.
		if (Leaves.size() == Leaves.capacity() || (Anchor != KNone && Branches.size() == Branches.capacity()))
		{
			const auto Growth = Leaves.size() + Leaves.size() / 2 + 1;
			if (!Reserve((std::min)(Growth, KMaxCells)))
			{
				return false;
			}
		}
		Insert(Cell, Anchor);
		++Revision;
		return true;
	}

	[[nodiscard]] bool Unregister(FWorldCell3d Key) noexcept
	{
		const auto Index = Locate(Key);
		if (Index == KNone || !CanChange())
		{
			return false;
		}
		Erase(Index);
		++Revision;
		return true;
	}

	[[nodiscard]] bool SetLoaded(FWorldCell3d Key, bool bLoaded) noexcept
	{
		const auto Index = Locate(Key);
		if (Index == KNone)
		{
			return false;
		}
		auto& Cell = Leaves[Index & KSlotMask].Cell;
		if (Cell.bLoaded != bLoaded)
		{
			if (!CanChange())
			{
				return false;
			}
			Cell.bLoaded = bLoaded;
			++Revision;
		}
		return true;
	}

	/// @brief A move to another key reuses the same capacity and publishes one revision.
	[[nodiscard]] bool Update(FWorldCell3d OldKey, FSparseCell3d Cell) noexcept
	{
		const auto Index = Locate(OldKey);
		if (Index == KNone || !Cell.Bounds.IsValid())
		{
			return false;
		}
		if (OldKey == Cell.Key)
		{
			auto& Existing = Leaves[Index & KSlotMask];
			const bool BoundsChanged = !Equal(Existing.Cell.Bounds, Cell.Bounds);
			if (!BoundsChanged && Existing.Cell.bLoaded == Cell.bLoaded)
			{
				return true;
			}
			if (!CanChange())
			{
				return false;
			}
			Existing.Cell = Cell;
			if (BoundsChanged)
			{
				Refit(Existing.Parent);
			}
		}
		else
		{
			if (!CanChange() || !ValidKey(Cell.Key) || Locate(Cell.Key) != KNone)
			{
				return false;
			}
			Erase(Index);
			Insert(Cell, Descend(Cell.Key));
		}
		++Revision;
		return true;
	}

	/// @brief Returns copies of all intersecting registrations, including unloaded cells.
	[[nodiscard]] bool Query(const FBox3d& Region, std::vector<FSparseCell3d>& Out,
		FSparseQueryStats* Stats = nullptr) const
	{
		return Traverse(WorldSpaceDetail::ValidGrid(Grid) && Region.IsValid(), Region, Out, Stats, [](const FBox3d&) { return true; });
	}

	[[nodiscard]] bool Sweep(FBox3d Start, FBox3d End, std::vector<FSparseCell3d>& Out,
		FSparseQueryStats* Stats = nullptr) const
	{
		FBox3d Envelope;
		const bool Valid = WorldSpaceDetail::ValidGrid(Grid) && TrySweptBounds(Start, End, Envelope);
		return Traverse(Valid, Envelope, Out, Stats, [&](const FBox3d& Box)
		{
			return WorldSpaceDetail::SweptIntersects(Start, End, Box);
		});
	}

private:
	using FIndex = std::uint32_t;
	static constexpr FIndex KLeafBit = FIndex{ 1 } << 31;
	static constexpr FIndex KSlotMask = KLeafBit - 1;
	static constexpr FIndex KNone = (std::numeric_limits<FIndex>::max)();
	static constexpr std::size_t KMaxCells = KSlotMask;
	static constexpr int KAxisBits = std::bit_width(static_cast<std::uint64_t>(WorldSpaceDetail::KCellLimit));

	struct FLeaf
	{
		FSparseCell3d Cell;
		FIndex Parent;
	};

	struct FBranch
	{
		FBox3d Bounds;
		FIndex Children[2];
		FIndex Parent;
		int Bit;
	};

	FWorldGrid3d Grid{};
	std::vector<FLeaf> Leaves;
	std::vector<FBranch> Branches;
	FIndex Root = KNone;
	std::uint64_t Revision{};

	void Swap(FSparsePartition3d& Other) noexcept
	{
		std::swap(Grid, Other.Grid);
		Leaves.swap(Other.Leaves);
		Branches.swap(Other.Branches);
		std::swap(Root, Other.Root);
		std::swap(Revision, Other.Revision);
	}

	[[nodiscard]] bool CanChange() const noexcept
	{
		return Revision != (std::numeric_limits<std::uint64_t>::max)();
	}

	[[nodiscard]] bool ValidKey(FWorldCell3d Key) const noexcept
	{
		FBox3d Box;
		return TryWorldCellBounds(Grid, Key, Box);
	}

	[[nodiscard]] ESparseCellStateType KnownState(FWorldCell3d Key) const noexcept
	{
		const auto* Cell = Find(Key);
		if (!Cell)
		{
			return ESparseCellStateType::Unregistered;
		}
		return Cell->bLoaded ? ESparseCellStateType::Loaded : ESparseCellStateType::Unloaded;
	}

	[[nodiscard]] static bool Equal(const FBox3d& A, const FBox3d& B) noexcept
	{
		return A.Min == B.Min && A.Max == B.Max;
	}

	// The Morton order in UE 5.6 TNodeSorterMorton::MortonEncode, without narrowing
	// the key. Unsigned addition also makes probing an out-of-domain key well defined.
	[[nodiscard]] static std::uint64_t Biased(std::int64_t Axis) noexcept
	{
		return static_cast<std::uint64_t>(Axis) + WorldSpaceDetail::KCellLimit;
	}

	[[nodiscard]] static int Select(FWorldCell3d Key, int Bit) noexcept
	{
		const auto Axis = Bit % 3;
		const auto Value = Axis == 0 ? Key.X : (Axis == 1 ? Key.Y : Key.Z);
		return static_cast<int>((Biased(Value) >> (Bit / 3)) & 1);
	}

	[[nodiscard]] static int HighestDifference(FWorldCell3d A, FWorldCell3d B) noexcept
	{
		const auto Rank = [](std::int64_t U, std::int64_t V, int Axis)
		{
			return 3 * (static_cast<int>(std::bit_width(Biased(U) ^ Biased(V))) - 1) + Axis;
		};
		return (std::max)({ Rank(A.X, B.X, 0), Rank(A.Y, B.Y, 1), Rank(A.Z, B.Z, 2) });
	}

	[[nodiscard]] const FLeaf& Leaf(FIndex Index) const noexcept { return Leaves[Index & KSlotMask]; }

	[[nodiscard]] FIndex& Parent(FIndex Index) noexcept
	{
		return (Index & KLeafBit) ? Leaves[Index & KSlotMask].Parent : Branches[Index].Parent;
	}

	[[nodiscard]] const FBox3d& Box(FIndex Index) const noexcept
	{
		return (Index & KLeafBit) ? Leaf(Index).Cell.Bounds : Branches[Index].Bounds;
	}

	[[nodiscard]] FIndex Descend(FWorldCell3d Key) const noexcept
	{
		FIndex Node = Root;
		while (!(Node & KLeafBit))
		{
			const auto& Branch = Branches[Node];
			Node = Branch.Children[Select(Key, Branch.Bit)];
		}
		return Node;
	}

	[[nodiscard]] FIndex Locate(FWorldCell3d Key) const noexcept
	{
		const auto Index = Descend(Key);
		return Index != KNone && Leaf(Index).Cell.Key == Key ? Index : KNone;
	}

	void Replace(FIndex Up, FIndex Old, FIndex Next) noexcept
	{
		if (Up == KNone)
		{
			Root = Next;
		}
		else
		{
			auto& Pair = Branches[Up].Children;
			Pair[Pair[0] == Old ? 0 : 1] = Next;
		}
	}

	void Refit(FIndex Up) noexcept
	{
		while (Up != KNone)
		{
			auto& Node = Branches[Up];
			auto Bounds = Box(Node.Children[0]);
			Bounds.Encapsulate(Box(Node.Children[1]));
			if (Equal(Bounds, Node.Bounds))
			{
				break;
			}
			Node.Bounds = Bounds;
			Up = Node.Parent;
		}
	}

	// Caller guarantees a unique key, free slots and an anchor from the current tree.
	void Insert(const FSparseCell3d& Cell, FIndex Anchor) noexcept
	{
		const auto NewLeaf = static_cast<FIndex>(Leaves.size()) | KLeafBit;
		if (Anchor == KNone)
		{
			Leaves.push_back({ Cell, KNone });
			Root = NewLeaf;
			return;
		}

		const int Bit = HighestDifference(Cell.Key, Leaf(Anchor).Cell.Key);
		auto Up = Parent(Anchor);
		while (Up != KNone && Branches[Up].Bit < Bit)
		{
			Anchor = Up;
			Up = Parent(Anchor);
		}

		const auto Fork = static_cast<FIndex>(Branches.size());
		auto Bounds = Box(Anchor);
		Bounds.Encapsulate(Cell.Bounds);
		const bool Right = Select(Cell.Key, Bit) != 0;
		Branches.push_back({ Bounds, { Right ? Anchor : NewLeaf, Right ? NewLeaf : Anchor }, Up, Bit });
		Leaves.push_back({ Cell, Fork });
		Parent(Anchor) = Fork;
		Replace(Up, Anchor, Fork);
		Refit(Up);
	}

	void Erase(FIndex Index) noexcept
	{
		const auto Fork = Parent(Index);
		if (Fork == KNone)
		{
			Leaves.pop_back();
			Root = KNone;
			return;
		}

		const auto Up = Parent(Fork);
		const auto& Pair = Branches[Fork].Children;
		const auto Sibling = Pair[Pair[0] == Index ? 1 : 0];
		Replace(Up, Fork, Sibling);
		Parent(Sibling) = Up;
		Refit(Up);

		// Compact only after detaching: either tail may be the sibling or an ancestor.
		const auto Last = static_cast<FIndex>(Branches.size() - 1);
		if (Fork != Last)
		{
			Branches[Fork] = Branches.back();
			const auto& Moved = Branches[Fork];
			Replace(Moved.Parent, Last, Fork);
			Parent(Moved.Children[0]) = Fork;
			Parent(Moved.Children[1]) = Fork;
		}
		Branches.pop_back();

		const auto Tail = static_cast<FIndex>(Leaves.size() - 1) | KLeafBit;
		if (Index != Tail)
		{
			Leaves[Index & KSlotMask] = Leaves.back();
			Replace(Parent(Index), Tail, Index);
		}
		Leaves.pop_back();
	}

	template<typename FAccept>
	bool Traverse(bool Valid, FBox3d Region, std::vector<FSparseCell3d>& Out,
		FSparseQueryStats* Stats, FAccept Accept) const
	{
		Out.clear();
		FSparseQueryStats Work{};
		if (Valid && Root != KNone)
		{
			// Split bits strictly decrease, so at most one pending sibling per bit.
			std::array<FIndex, 3 * KAxisBits> Stack;
			std::size_t Pending = 0;
			auto Index = Root;
			for (;;)
			{
				++Work.NodesVisited;
				if (Index & KLeafBit)
				{
					++Work.LeavesTested;
					const auto& Cell = Leaf(Index).Cell;
					if (Cell.Bounds.Intersects(Region) && Accept(Cell.Bounds))
					{
						Out.push_back(Cell);
					}
				}
				else
				{
					const auto& Node = Branches[Index];
					if (Node.Bounds.Intersects(Region))
					{
						Stack[Pending++] = Node.Children[1];
						Index = Node.Children[0];
						continue;
					}
				}
				if (Pending == 0)
				{
					break;
				}
				Index = Stack[--Pending];
			}
		}
		if (Stats)
		{
			Work.Hits = Out.size();
			*Stats = Work;
		}
		return Valid;
	}
};

} // namespace Maho
