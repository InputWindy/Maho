/// @file
/// @brief The INDEPENDENT surface-cache mechanism (`ISurfaceCacheService`): six-face axis-aligned mesh
///        cards, a variable-size 2D binary-buddy atlas, the STATIC G-Buffer capture / temporal Compute
///        relighting split (Albedo / Normal / Depth / HDR Radiance atlases), an octahedral probe codec
///        with a mirrored 1-texel guard border, a native `TextureCube` sky bake plus its 9-coefficient
///        L2 spherical-harmonic ambient term, and the standard GLSL snippet a consumer includes
///        (`KSurfaceCacheGlsl`: texel-exact card projection, depth anti-leak gate, normal^4 six-face
///        blend).
///
/// Why the pipeline is SPLIT into "capture once" and "relight every frame":
///   - A card's **Albedo / Normal / Depth** is a property of the GEOMETRY. It is captured once, when the
///     object registers, and it never changes again — that is what makes a static G-Buffer cheap.
///   - A card's **radiance** is a property of the LIGHTING. It is recomputed by a pure compute pass that
///     reads the three static atlases and writes one HDR atlas. Rotating the sun therefore costs a few
///     microseconds of compute per card instead of a full geometry re-render, which is exactly the
///     UE5-Lumen mechanism this plugin mirrors.
///   - The four atlases share ONE 2D coordinate space (the buddy atlas), so `atlasUv` computed once
///     addresses albedo, normal, depth and radiance identically — one address, four images.
///
/// The **depth gate** is what makes a card projection usable at all. A card is an orthographic
/// projection, so a second surface behind the first one lands on the SAME texel. Storing the card-local
/// linear depth per texel and rejecting a sample whose interpolated depth disagrees with it is what
/// keeps light from bleeding through a thin wall into the room behind it.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` only. It names no
///       `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel` / `VoxelSDF` symbol, so
///       `SurfaceCache.dll` imports nothing but `MahoCore.dll + CRT + KERNEL32.dll` and installs in a
///       CLI / cook process with no device at all (the CPU half — card build, buddy atlas, octahedral
///       codec, SH evaluation — needs no `IRHI`).
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The card geometry contract (a card is a rectangle in the object's own space)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Directions a mesh card can face, in the fixed order the plugin enumerates them.
///
/// The order is load-bearing: the card builder walks `0..5`, so a card's `DirectionIndex` is also its
/// position in a full six-face set, and a regression can assert "a closed box produced all six".
enum class ESurfaceCardDirection : std::uint32_t
{
	PositiveX = 0,
	NegativeX = 1,
	PositiveY = 2,
	NegativeY = 3,
	PositiveZ = 4,
	NegativeZ = 5,
};

/// @brief Number of axis-aligned faces a mesh card set can cover (`6`).
inline constexpr std::uint32_t KSurfaceCardDirectionCount = 6;

/// @brief Smallest card edge the atlas allocator and the resolution ladder support (`16` texels).
inline constexpr std::uint32_t KSurfaceCardMinResolution = 16;

/// @brief Largest card edge (`128` texels): the buddy atlas leaf ladder is `16/32/64/128`.
inline constexpr std::uint32_t KSurfaceCardMaxResolution = 128;

/// @brief How many texels per world unit a card wants at resolution-selection time (`64 / m`).
///
/// A `2 m x 2 m` face therefore asks for `128 x 128`, a `1 m x 1 m` one for `64 x 64`, and a `0.25 m`
/// decal for the `16` floor. The rule is deterministic because it only depends on the projected area.
inline constexpr float KSurfaceCardTexelsPerUnit = 64.0f;

/// @brief Sentinel returned where an index / object / rect is not valid.
inline constexpr std::uint32_t KSurfaceCacheInvalidIndex = 0xFFFFFFFFu;

/// @brief Largest number of cards one `SurfaceCache` instance will track (SSBO budget).
inline constexpr std::uint32_t KSurfaceCacheMaxCards = 64;

/// @brief The outward normal of `Direction` (`+X / -X / +Y / -Y / +Z / -Z`).
[[nodiscard]] constexpr FVec3 GetCardDirectionNormal(ESurfaceCardDirection Direction) noexcept
{
	switch (Direction)
	{
	case ESurfaceCardDirection::PositiveX: return FVec3{ 1.0f, 0.0f, 0.0f };
	case ESurfaceCardDirection::NegativeX: return FVec3{ -1.0f, 0.0f, 0.0f };
	case ESurfaceCardDirection::PositiveY: return FVec3{ 0.0f, 1.0f, 0.0f };
	case ESurfaceCardDirection::NegativeY: return FVec3{ 0.0f, -1.0f, 0.0f };
	case ESurfaceCardDirection::PositiveZ: return FVec3{ 0.0f, 0.0f, 1.0f };
	case ESurfaceCardDirection::NegativeZ: return FVec3{ 0.0f, 0.0f, -1.0f };
	}
	return FVec3{ 0.0f, 0.0f, 1.0f };
}

/// @brief The orthonormal basis of a card: `AxisX x AxisY == AxisZ == Direction's normal`.
///
/// A right-handed basis is what lets the shader project with two dots and one cross product, and it is
/// what makes `u` increase to the "right" when the card is looked at from OUTSIDE the object.
constexpr void GetCardDirectionBasis(ESurfaceCardDirection Direction, FVec3& OutAxisX,
	FVec3& OutAxisY, FVec3& OutAxisZ) noexcept
{
	switch (Direction)
	{
	case ESurfaceCardDirection::PositiveX:
		OutAxisX = FVec3{ 0.0f, 0.0f, -1.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ 1.0f, 0.0f, 0.0f };
		return;
	case ESurfaceCardDirection::NegativeX:
		OutAxisX = FVec3{ 0.0f, 0.0f, 1.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ -1.0f, 0.0f, 0.0f };
		return;
	case ESurfaceCardDirection::PositiveY:
		OutAxisX = FVec3{ 1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 0.0f, -1.0f };
		OutAxisZ = FVec3{ 0.0f, 1.0f, 0.0f };
		return;
	case ESurfaceCardDirection::NegativeY:
		OutAxisX = FVec3{ 1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 0.0f, 1.0f };
		OutAxisZ = FVec3{ 0.0f, -1.0f, 0.0f };
		return;
	case ESurfaceCardDirection::PositiveZ:
		OutAxisX = FVec3{ 1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ 0.0f, 0.0f, 1.0f };
		return;
	case ESurfaceCardDirection::NegativeZ:
		OutAxisX = FVec3{ -1.0f, 0.0f, 0.0f };
		OutAxisY = FVec3{ 0.0f, 1.0f, 0.0f };
		OutAxisZ = FVec3{ 0.0f, 0.0f, -1.0f };
		return;
	}
}

/// @brief One axis-aligned orthographic mesh card (a plain value: it crosses the DLL boundary).
///
/// Space contract: everything is in the OBJECT's local space (the plan's `LocalCenter` / `LocalExtent`),
/// so a caller that authored a card set for a mesh keeps using it under any rigid transform. A
/// world-space query transforms its position / normal with the object's inverse matrix first.
///
/// Depth contract: `localDepth = dot(P - LocalCenter, AxisZ) / LocalExtent.Z * 0.5 + 0.5`, i.e. `0` is
/// the innermost surface along the card normal and `1` the outermost (front-most). The captured depth
/// atlas stores the FRONT-MOST surface, which is exactly what the shader compares against.
struct FMeshCardDesc
{
	FVec3         LocalCenter{ 0.0f, 0.0f, 0.0f };      ///< centre of the projected rectangle
	FVec3         LocalExtent{ 1.0f, 1.0f, 1.0f };      ///< half extents along AxisX / AxisY / AxisZ
	FVec3         AxisX{ 1.0f, 0.0f, 0.0f };            ///< card +u axis (unit)
	FVec3         AxisY{ 0.0f, 1.0f, 0.0f };            ///< card +v axis (unit)
	FVec3         AxisZ{ 0.0f, 0.0f, 1.0f };            ///< outward normal (unit)
	ESurfaceCardDirection Direction = ESurfaceCardDirection::PositiveZ; ///< which of the six faces
	std::uint32_t ResolutionX = KSurfaceCardMinResolution; ///< atlas rect edge along u (`16..128`, 2^n)
	std::uint32_t ResolutionY = KSurfaceCardMinResolution; ///< atlas rect edge along v (`16..128`, 2^n)
	float         ProjectedArea  = 0.0f; ///< `4 * Extent.X * Extent.Y` (world units^2)
	float         FacingWeight   = 0.0f; ///< `sum(|dot(n, AxisZ)| * triangleArea)` over facing triangles
	std::uint32_t TriangleCount  = 0;    ///< facing triangles that contributed to this card

	/// @brief The outward normal (`AxisZ`, normalized).
	[[nodiscard]] FVec3 GetNormal() const noexcept
	{
		const FVec3 Normal = AxisZ.Normalized();
		return (Normal.LengthSq() > 0.0f) ? Normal : FVec3{ 0.0f, 0.0f, 1.0f };
	}

	/// @brief `true` when the rect / extent / resolution are self-consistent.
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (!(LocalExtent.X > 0.0f) || !(LocalExtent.Y > 0.0f) || !(LocalExtent.Z > 0.0f))
		{
			return false;
		}
		if (ResolutionX < KSurfaceCardMinResolution || ResolutionY < KSurfaceCardMinResolution
			|| ResolutionX > KSurfaceCardMaxResolution || ResolutionY > KSurfaceCardMaxResolution)
		{
			return false;
		}
		return ((ResolutionX & (ResolutionX - 1u)) == 0u) && ((ResolutionY & (ResolutionY - 1u)) == 0u);
	}

	/// @brief Projects a LOCAL position into the card: `u/v` in `[-1, 1]`, `Depth01` in `[0, 1]`.
	[[nodiscard]] bool ProjectLocalPosition(const FVec3& LocalPos, float& OutU, float& OutV,
		float& OutDepth01) const noexcept
	{
		if (!IsValid())
		{
			OutU = 0.0f;
			OutV = 0.0f;
			OutDepth01 = 0.0f;
			return false;
		}
		const FVec3 Offset = LocalPos - LocalCenter;
		const FVec3 NX     = AxisX.Normalized();
		const FVec3 NY     = AxisY.Normalized();
		const FVec3 NZ     = AxisZ.Normalized();
		OutU = Offset.Dot(NX) / LocalExtent.X;
		OutV = Offset.Dot(NY) / LocalExtent.Y;
		const float Along = Offset.Dot(NZ) / LocalExtent.Z;
		OutDepth01 = (std::max)(0.0f, (std::min)(Along * 0.5f + 0.5f, 1.0f));
		return true;
	}
};

static_assert(std::is_trivially_copyable_v<FMeshCardDesc>,
	"a mesh card crosses the DLL boundary as a plain value");

/// @brief What `BuildMeshCards` projects: a triangle soup (or a bare AABB) plus the resolution ceiling.
///
/// `Positions` / `Indices` are BORROWED spans, so a caller projects straight out of an imported mesh
/// with zero copies. `Indices` empty means "no triangles": every one of the six directions is then
/// generated from the AABB (the closed-box fallback), which is exactly what a capture-less primitive
/// wants. `Normals` optional: when it is supplied the facing test uses the smooth normals, otherwise
/// the geometric (winding-derived) normal is used.
struct FMeshCardBuildDesc
{
	std::span<const FVec3>         Positions;
	std::span<const FVec3>         Normals;
	std::span<const std::uint32_t> Indices;
	FVec3                          LocalBoundsMin{ -1.0f, -1.0f, -1.0f };
	FVec3                          LocalBoundsMax{ 1.0f, 1.0f, 1.0f };
	std::uint32_t                  MaxResolution = KSurfaceCardMaxResolution;
	/// @brief A direction whose facing weight (area) is at or below this is DROPPED (`0` = any facing).
	float                          MinFacingArea = 1.0e-4f;
	const char*                    DebugName     = nullptr;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The 2D binary-buddy atlas (CPU value type: allocate / free / coalesce / LRU)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A square sub-rectangle of the physical atlas, in TEXELS.
struct FAtlasRect
{
	std::uint32_t X    = 0;
	std::uint32_t Y    = 0;
	std::uint32_t Size = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Size != 0u;
	}

	[[nodiscard]] constexpr std::uint32_t MaxX() const noexcept
	{
		return X + Size;
	}

	[[nodiscard]] constexpr std::uint32_t MaxY() const noexcept
	{
		return Y + Size;
	}

	[[nodiscard]] constexpr bool Contains(std::uint32_t PointX, std::uint32_t PointY) const noexcept
	{
		return PointX >= X && PointX < MaxX() && PointY >= Y && PointY < MaxY();
	}

	/// @brief `true` when the two rects share at least one texel (edge contact is NOT an overlap).
	[[nodiscard]] constexpr bool Overlaps(const FAtlasRect& Rhs) const noexcept
	{
		if (!IsValid() || !Rhs.IsValid())
		{
			return false;
		}
		return X < Rhs.MaxX() && Rhs.X < MaxX() && Y < Rhs.MaxY() && Rhs.Y < MaxY();
	}

	[[nodiscard]] constexpr bool operator==(const FAtlasRect&) const noexcept = default;
};

/// @brief One live allocation (the buddy allocator's LRU ledger).
struct FAtlasAllocation
{
	FAtlasRect    Rect{};
	std::uint64_t Age = 0; ///< LRU stamp: the SMALLEST age is the least recently used block
};

/// @brief What the buddy atlas reports after any sequence of allocate / free operations.
struct FBinaryBuddyAtlasStats
{
	std::uint32_t RootSize      = 0; ///< the physical atlas edge in texels
	std::uint32_t MinBlockSize  = 0; ///< the smallest allocatable edge
	std::uint32_t LevelCount    = 0; ///< `log2(Root / MinBlock) + 1`
	std::uint32_t TotalPixels   = 0;
	std::uint32_t AllocatedPixels = 0;
	std::uint32_t FreePixels    = 0;
	std::uint32_t AllocatedBlocks = 0;
	/// @brief Number of MAXIMAL free blocks (a merged pair counts once: that is the point).
	std::uint32_t FreeBlocks    = 0;
	std::uint32_t LargestFreeBlock  = 0;
	std::uint32_t SmallestFreeBlock = 0;
	/// @brief `100 * (1 - LargestFree / FreePixels)`: `0` means "no fragmentation at all".
	float         FragmentationPercent = 0.0f;
	/// @brief `FreeBlocks == 1` and that block is the whole atlas: every byte merged back.
	bool          bMergedToRoot = false;
};

/// @brief A variable-size 2D binary-buddy / quadtree allocator over ONE fixed square atlas.
///
/// The buddy invariant is what makes "free everything, get the root back" true rather than hopeful: a
/// block is a node of the quadtree, and freeing coalesces a node the moment ALL FOUR of its quadrants
/// are free, recursively. Repeated allocate / free cycles therefore cannot leave a scar behind — the
/// fragmentation statistic reaches exactly `0` when the last block is returned.
///
/// It is a plain value type with inline methods (like `FSparseVoxelVolume`), so a caller can drive it
/// with no device and no plugin at all; the plugin simply owns one instance per initialized cache.
class FBinaryBuddyAtlas
{
public:
	/// @brief `Root` and `MinBlock` are both rounded UP to powers of two; `Root` is clamped to `[16, 4096]`.
	void Initialize(std::uint32_t Root, std::uint32_t MinBlock)
	{
		RootSize     = NextPowerOfTwo((std::max)(16u, (std::min)(Root, 4096u)));
		MinBlockSize = NextPowerOfTwo((std::max)(16u, (std::min)(MinBlock, RootSize)));
		LevelCount   = 1u;
		for (std::uint32_t Size = RootSize; Size > MinBlockSize; Size >>= 1u)
		{
			++LevelCount;
		}
		FreeFlags.assign(LevelCount, {});
		for (std::uint32_t Level = 0; Level < LevelCount; ++Level)
		{
			const std::uint32_t PerAxis = 1u << Level;
			FreeFlags[Level].assign(static_cast<std::size_t>(PerAxis) * PerAxis, std::uint8_t{ 0 });
		}
		FreeFlags[0][0] = 1u;
		Allocations.clear();
	}

	/// @brief Returns every block to the root (an `Initialize` with the same shape, no realloc storm).
	void Reset()
	{
		for (std::vector<std::uint8_t>& Level : FreeFlags)
		{
			std::fill(Level.begin(), Level.end(), std::uint8_t{ 0 });
		}
		if (!FreeFlags.empty() && !FreeFlags[0].empty())
		{
			FreeFlags[0][0] = 1u;
		}
		Allocations.clear();
	}

	[[nodiscard]] bool IsInitialized() const noexcept
	{
		return RootSize != 0u && !FreeFlags.empty();
	}

	[[nodiscard]] std::uint32_t GetRootSize() const noexcept
	{
		return RootSize;
	}

	[[nodiscard]] std::uint32_t GetMinBlockSize() const noexcept
	{
		return MinBlockSize;
	}

	/// @brief Allocates one square block of `Size` texels (rounded UP to the next buddy level).
	///
	/// The search is a deterministic lowest-index scan: the same sequence of requests always produces
	/// the same layout, which is what lets a regression assert on geometry instead of on a hash.
	[[nodiscard]] bool Allocate(std::uint32_t Size, FAtlasRect& OutRect, std::uint64_t Age = 0)
	{
		OutRect = FAtlasRect{};
		if (!IsInitialized())
		{
			return false;
		}
		const std::uint32_t Wanted = NextPowerOfTwo((std::max)(MinBlockSize,
			(std::min)(Size, RootSize)));
		const std::uint32_t Target = LevelOf(Wanted);

		std::uint32_t FoundLevel = 0xFFFFFFFFu;
		std::uint32_t FoundIndex = 0u;
		for (std::uint32_t Level = Target + 1u; Level > 0u; --Level)
		{
			const std::uint32_t Candidate = Level - 1u;
			const std::uint32_t Index     = FindFreeBlock(Candidate);
			if (Index != KSurfaceCacheInvalidIndex)
			{
				FoundLevel = Candidate;
				FoundIndex = Index;
				break;
			}
		}
		if (FoundLevel == 0xFFFFFFFFu)
		{
			return false;
		}

		// Split down to the target level, always descending into the node's first quadrant and freeing the
		// other three. The child indices are the QUADTREE mapping `(bx, by) -> (2bx + dx, 2by + dy)`: a
		// linear `Index * 2` heap mapping would address a strip instead of a square, which silently makes
		// three quarters of the atlas unreachable.
		std::uint32_t Level = FoundLevel;
		std::uint32_t Index = FoundIndex;
		while (Level < Target)
		{
			FreeFlags[Level][Index] = 0u;
			std::uint32_t Children[4] = { 0u, 0u, 0u, 0u };
			ChildIndices(Level, Index, Children);
			for (const std::uint32_t Child : Children)
			{
				FreeFlags[Level + 1u][Child] = 1u;
			}
			Index = Children[0];
			++Level;
		}
		FreeFlags[Level][Index] = 0u;

		OutRect = RectOf(Level, Index);
		FAtlasAllocation Allocation;
		Allocation.Rect = OutRect;
		Allocation.Age  = Age;
		Allocations.push_back(Allocation);
		return true;
	}

	/// @brief Frees the block at `Rect` and coalesces every buddy pair it completes.
	///
	/// A rect that was never allocated (or was already freed) is refused instead of corrupting the tree:
	/// the ledger is the authority, so a double free is a `false`, never a silently free block.
	[[nodiscard]] bool Free(const FAtlasRect& Rect)
	{
		if (!IsInitialized() || !Rect.IsValid() || Rect.Size > RootSize)
		{
			return false;
		}
		const std::uint32_t Level = LevelOf(Rect.Size);
		if (Level >= LevelCount || (RootSize >> Level) != Rect.Size)
		{
			return false; // not a power-of-two buddy block: refuse rather than truncate
		}
		const std::uint32_t PerAxis = 1u << Level;
		const std::uint32_t BlockX  = Rect.X / Rect.Size;
		const std::uint32_t BlockY  = Rect.Y / Rect.Size;
		if (BlockX >= PerAxis || BlockY >= PerAxis || Rect.X % Rect.Size != 0u
			|| Rect.Y % Rect.Size != 0u)
		{
			return false;
		}
		const std::uint32_t Index = BlockY * PerAxis + BlockX;
		if (FreeFlags[Level][Index] != 0u)
		{
			return false; // already free
		}
		bool bLive = false;
		for (std::size_t Cursor = 0; Cursor < Allocations.size(); ++Cursor)
		{
			if (Allocations[Cursor].Rect == Rect)
			{
				Allocations.erase(Allocations.begin() + static_cast<std::ptrdiff_t>(Cursor));
				bLive = true;
				break;
			}
		}
		if (!bLive)
		{
			return false; // never allocated here (kept the ledger the single source of truth)
		}

		std::uint32_t MergeLevel = Level;
		std::uint32_t MergeIndex = Index;
		FreeFlags[MergeLevel][MergeIndex] = 1u;
		while (MergeLevel > 0u)
		{
			// A node is dissolved only when ALL FOUR of its quadrants are free: a 2D buddy pair alone
			// cannot form a larger square, so coalescing has to be the quadtree rule.
			std::uint32_t Quadrants[4] = { 0u, 0u, 0u, 0u };
			SiblingQuadrants(MergeLevel, MergeIndex, Quadrants);
			bool bAllFree = true;
			for (const std::uint32_t Quadrant : Quadrants)
			{
				bAllFree = bAllFree && (FreeFlags[MergeLevel][Quadrant] != 0u);
			}
			if (!bAllFree)
			{
				break;
			}
			for (const std::uint32_t Quadrant : Quadrants)
			{
				FreeFlags[MergeLevel][Quadrant] = 0u;
			}
			const std::uint32_t ParentLevel = MergeLevel - 1u;
			const std::uint32_t Parent      = ParentIndex(MergeLevel, MergeIndex);
			FreeFlags[ParentLevel][Parent] = 1u;
			MergeIndex = Parent;
			MergeLevel = ParentLevel;
		}
		return true;
	}

	/// @brief Stamps a live block with a new LRU age (`true` when the block is live).
	[[nodiscard]] bool Touch(const FAtlasRect& Rect, std::uint64_t Age)
	{
		for (FAtlasAllocation& Allocation : Allocations)
		{
			if (Allocation.Rect == Rect)
			{
				Allocation.Age = Age;
				return true;
			}
		}
		return false;
	}

	/// @brief Frees the LEAST recently used block and hands it back (`false` when nothing is live).
	///
	/// The tie-break is the lowest allocation index, so an eviction sweep is deterministic too.
	[[nodiscard]] bool EvictLeastRecentlyUsed(FAtlasRect& OutRect, std::uint64_t& OutAge)
	{
		OutRect = FAtlasRect{};
		OutAge  = 0;
		if (Allocations.empty())
		{
			return false;
		}
		std::size_t Victim = 0;
		for (std::size_t Index = 1; Index < Allocations.size(); ++Index)
		{
			if (Allocations[Index].Age < Allocations[Victim].Age)
			{
				Victim = Index;
			}
		}
		const FAtlasAllocation Chosen = Allocations[Victim];
		OutRect = Chosen.Rect;
		OutAge  = Chosen.Age;
		return Free(Chosen.Rect);
	}

	/// @brief The live allocations, oldest-first in insertion order.
	[[nodiscard]] const std::vector<FAtlasAllocation>& GetLiveAllocations() const noexcept
	{
		return Allocations;
	}

	/// @brief Recomputes every statistic from the tree (never from a running counter).
	[[nodiscard]] FBinaryBuddyAtlasStats GetStats() const noexcept
	{
		FBinaryBuddyAtlasStats Stats;
		Stats.RootSize     = RootSize;
		Stats.MinBlockSize = MinBlockSize;
		Stats.LevelCount   = LevelCount;
		Stats.TotalPixels  = RootSize * RootSize;

		for (const FAtlasAllocation& Allocation : Allocations)
		{
			Stats.AllocatedPixels += Allocation.Rect.Size * Allocation.Rect.Size;
			++Stats.AllocatedBlocks;
		}

		std::uint32_t Largest  = 0u;
		std::uint32_t Smallest = 0xFFFFFFFFu;
		for (std::uint32_t Level = 0; Level < LevelCount; ++Level)
		{
			const std::uint32_t BlockEdge = RootSize >> Level;
			const std::uint32_t PerAxis   = 1u << Level;
			for (std::uint32_t Index = 0; Index < PerAxis * PerAxis; ++Index)
			{
				if (FreeFlags[Level][Index] == 0u)
				{
					continue;
				}
				// Only a MAXIMAL free block counts: a free quadrant of a free parent is part of it.
				if (Level > 0u && FreeFlags[Level - 1u][ParentIndex(Level, Index)] != 0u)
				{
					continue;
				}
				++Stats.FreeBlocks;
				Stats.FreePixels += BlockEdge * BlockEdge;
				Largest  = (std::max)(Largest, BlockEdge);
				Smallest = (std::min)(Smallest, BlockEdge);
			}
		}
		Stats.LargestFreeBlock  = Largest;
		Stats.SmallestFreeBlock = (Smallest == 0xFFFFFFFFu) ? 0u : Smallest;
		Stats.FragmentationPercent = (Stats.FreePixels > 0u)
			? 100.0f * (1.0f - static_cast<float>(Largest) * static_cast<float>(Largest)
						  / static_cast<float>(Stats.FreePixels))
			: 0.0f;
		Stats.bMergedToRoot = (Stats.FreeBlocks == 1u && Largest == RootSize);
		return Stats;
	}

	/// @brief `true` when no two live blocks overlap and every one lies inside the atlas.
	[[nodiscard]] bool IsLayoutSound() const noexcept
	{
		for (std::size_t Left = 0; Left < Allocations.size(); ++Left)
		{
			const FAtlasRect& A = Allocations[Left].Rect;
			if (!A.IsValid() || A.MaxX() > RootSize || A.MaxY() > RootSize)
			{
				return false;
			}
			for (std::size_t Right = Left + 1u; Right < Allocations.size(); ++Right)
			{
				if (A.Overlaps(Allocations[Right].Rect))
				{
					return false;
				}
			}
		}
		return true;
	}

private:
	/// @brief The four quadrant children of node `(Level, Index)`, in `(dx, dy)` row-major order.
	static void ChildIndices(std::uint32_t Level, std::uint32_t Index,
		std::uint32_t (&Out)[4]) noexcept
	{
		const std::uint32_t PerAxis      = 1u << Level;
		const std::uint32_t BlockX       = Index % PerAxis;
		const std::uint32_t BlockY       = Index / PerAxis;
		const std::uint32_t ChildPerAxis = PerAxis * 2u;
		Out[0] = (BlockY * 2u + 0u) * ChildPerAxis + (BlockX * 2u + 0u);
		Out[1] = (BlockY * 2u + 0u) * ChildPerAxis + (BlockX * 2u + 1u);
		Out[2] = (BlockY * 2u + 1u) * ChildPerAxis + (BlockX * 2u + 0u);
		Out[3] = (BlockY * 2u + 1u) * ChildPerAxis + (BlockX * 2u + 1u);
	}

	/// @brief The four quadrants that share `Index`'s parent at `Level` (the node itself included).
	static void SiblingQuadrants(std::uint32_t Level, std::uint32_t Index,
		std::uint32_t (&Out)[4]) noexcept
	{
		const std::uint32_t PerAxis = 1u << Level;
		const std::uint32_t ParentX = (Index % PerAxis) / 2u;
		const std::uint32_t ParentY = (Index / PerAxis) / 2u;
		Out[0] = (ParentY * 2u + 0u) * PerAxis + (ParentX * 2u + 0u);
		Out[1] = (ParentY * 2u + 0u) * PerAxis + (ParentX * 2u + 1u);
		Out[2] = (ParentY * 2u + 1u) * PerAxis + (ParentX * 2u + 0u);
		Out[3] = (ParentY * 2u + 1u) * PerAxis + (ParentX * 2u + 1u);
	}

	/// @brief The parent node of `(Level, Index)` (`Level` must be `> 0`).
	[[nodiscard]] static std::uint32_t ParentIndex(std::uint32_t Level, std::uint32_t Index) noexcept
	{
		const std::uint32_t PerAxis       = 1u << Level;
		const std::uint32_t ParentPerAxis = 1u << (Level - 1u);
		return ((Index / PerAxis) / 2u) * ParentPerAxis + ((Index % PerAxis) / 2u);
	}

	/// @brief Rounds `Value` UP to the next power of two (`1` -> `1`).
	[[nodiscard]] static std::uint32_t NextPowerOfTwo(std::uint32_t Value) noexcept
	{
		std::uint32_t Result = 1u;
		while (Result < Value && Result < (1u << 30))
		{
			Result <<= 1u;
		}
		return Result;
	}

	/// @brief Buddy level whose block edge equals `Size` (`Size` must be a power of two <= Root).
	[[nodiscard]] std::uint32_t LevelOf(std::uint32_t Size) const noexcept
	{
		std::uint32_t Level = 0u;
		std::uint32_t Edge  = RootSize;
		while (Edge > Size && Level + 1u < LevelCount)
		{
			Edge >>= 1u;
			++Level;
		}
		return Level;
	}

	/// @brief Lowest free block index at `Level`, or `KSurfaceCacheInvalidIndex`.
	[[nodiscard]] std::uint32_t FindFreeBlock(std::uint32_t Level) const noexcept
	{
		if (Level >= LevelCount)
		{
			return KSurfaceCacheInvalidIndex;
		}
		const std::vector<std::uint8_t>& Flags = FreeFlags[Level];
		for (std::size_t Index = 0; Index < Flags.size(); ++Index)
		{
			if (Flags[Index] != 0u)
			{
				return static_cast<std::uint32_t>(Index);
			}
		}
		return KSurfaceCacheInvalidIndex;
	}

	/// @brief The rect of block `Index` at `Level`.
	[[nodiscard]] FAtlasRect RectOf(std::uint32_t Level, std::uint32_t Index) const noexcept
	{
		const std::uint32_t Edge    = RootSize >> Level;
		const std::uint32_t PerAxis = 1u << Level;
		FAtlasRect          Rect;
		Rect.Size = Edge;
		Rect.X    = (Index % PerAxis) * Edge;
		Rect.Y    = (Index / PerAxis) * Edge;
		return Rect;
	}

	std::uint32_t                      RootSize     = 0;
	std::uint32_t                      MinBlockSize = 0;
	std::uint32_t                      LevelCount   = 0;
	std::vector<std::vector<std::uint8_t>> FreeFlags;
	std::vector<FAtlasAllocation>          Allocations;
};

static_assert(std::is_trivially_copyable_v<FAtlasRect> && std::is_trivially_copyable_v<FBinaryBuddyAtlasStats>,
	"the atlas value types cross the DLL boundary as plain values");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Octahedral probe codec (DDGI base) with a mirrored 1-texel guard border
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Usable probe edge in texels (`8`: the octahedral map of one probe).
inline constexpr std::uint32_t KProbeOctahedralSize = 8;

/// @brief Guard border on EACH side of a probe (`1` texel: what a bilinear tap across the seam needs).
inline constexpr std::uint32_t KProbeGuardBorder = 1;

/// @brief Physical probe edge in texels (`8 + 2 * 1 == 10`).
inline constexpr std::uint32_t KProbePhysicalSize = KProbeOctahedralSize + 2u * KProbeGuardBorder;

static_assert(KProbePhysicalSize == 10u, "a probe is 8x8 usable texels plus a 1-texel mirrored border");

/// @brief Encodes a unit direction into the octahedral square (`X/Y` in `[-1, 1]`, `Z` is implied).
[[nodiscard]] inline FVec2 OctEncodeDirection(const FVec3& Direction) noexcept
{
	FVec3 Unit = Direction.Normalized();
	if (!(Unit.LengthSq() > 0.0f))
	{
		Unit = FVec3{ 0.0f, 0.0f, 1.0f };
	}
	const float AbsSum = std::fabs(Unit.X) + std::fabs(Unit.Y) + std::fabs(Unit.Z);
	const float Inv    = (AbsSum > 1.0e-8f) ? (1.0f / AbsSum) : 0.0f;
	float       X      = Unit.X * Inv;
	float       Y      = Unit.Y * Inv;
	if (Unit.Z < 0.0f)
	{
		// The four corner triangles are the lower hemisphere folded up: swap and mirror.
		const float SignX = (X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Y >= 0.0f) ? 1.0f : -1.0f;
		const float FixedX = (1.0f - std::fabs(Y)) * SignX;
		const float FixedY = (1.0f - std::fabs(X)) * SignY;
		X = FixedX;
		Y = FixedY;
	}
	return FVec2{ X, Y };
}

/// @brief Decodes an octahedral square point (`X/Y` in `[-1, 1]`) back to a unit direction.
[[nodiscard]] inline FVec3 OctDecodeDirection(const FVec2& Oct) noexcept
{
	float X = Oct.X;
	float Y = Oct.Y;
	float Z = 1.0f - std::fabs(X) - std::fabs(Y);
	if (Z < 0.0f)
	{
		const float SignX = (X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Y >= 0.0f) ? 1.0f : -1.0f;
		const float FixedX = (1.0f - std::fabs(Y)) * SignX;
		const float FixedY = (1.0f - std::fabs(X)) * SignY;
		X = FixedX;
		Y = FixedY;
	}
	const FVec3 Unit = FVec3{ X, Y, Z }.Normalized();
	return (Unit.LengthSq() > 0.0f) ? Unit : FVec3{ 0.0f, 0.0f, 1.0f };
}

/// @brief Continuous texel coordinate of a direction inside a `Size x Size` octahedral map.
///
/// `X/Y` land in `[0, Size]`; the texel that owns the direction is `floor()` of them, exactly like a
/// hardware `texture()` fetch. A direction on a seam therefore lands on an integer coordinate, which is
/// what makes the guard border the only thing a bilinear tap can read outside the usable square.
[[nodiscard]] inline FVec2 OctDirectionToTexel(const FVec3& Direction, std::uint32_t Size) noexcept
{
	const FVec2 Oct = OctEncodeDirection(Direction);
	const float Edge = static_cast<float>((Size == 0u) ? 1u : Size);
	return FVec2{ (Oct.X * 0.5f + 0.5f) * Edge, (Oct.Y * 0.5f + 0.5f) * Edge };
}

/// @brief The direction of the CENTRE of texel `(X, Y)` of a `Size x Size` octahedral map.
[[nodiscard]] inline FVec3 OctTexelToDirection(std::uint32_t X, std::uint32_t Y,
	std::uint32_t Size) noexcept
{
	const float Edge = static_cast<float>((Size == 0u) ? 1u : Size);
	const float U    = (static_cast<float>(X) + 0.5f) / Edge;
	const float V    = (static_cast<float>(Y) + 0.5f) / Edge;
	return OctDecodeDirection(FVec2{ U * 2.0f - 1.0f, V * 2.0f - 1.0f });
}

/// @brief A texel of the usable octahedral square.
struct FOctTexel
{
	std::uint32_t X = 0;
	std::uint32_t Y = 0;
};

/// @brief Folds an out-of-range octahedral texel back onto the usable square (the mirror guard).
///
/// The octahedral map's outer edge is a FOLD of the lower hemisphere, so the texel one step outside an
/// edge holds the value of the neighbouring column/row **flipped** (a diagonal mirror), which is what
/// makes a bilinear tap across the seam interpolate the adjacent face instead of clamping it. The
/// identities (all `Size`-flipped, all verified by `MahoSandbox`) are:
///
///   `Fold(-1, y)   == (0,        Size-1-y)`
///   `Fold(Size, y) == (Size-1,   Size-1-y)`
///   `Fold(x, -1)   == (Size-1-x, 0)`
///   `Fold(x, Size) == (Size-1-x, Size-1)`
///
/// @note The input range this is defined for is exactly the guard border plus the square
///       (`[-1, Size]` on both axes); anything further outside is clamped, never wrapped.
[[nodiscard]] inline FOctTexel OctFoldTexel(std::int32_t X, std::int32_t Y, std::uint32_t Size) noexcept
{
	const std::int32_t Edge = static_cast<std::int32_t>((Size == 0u) ? 1u : Size);
	if (X < 0)
	{
		X = -X - 1;
		Y = Edge - 1 - Y;
	}
	else if (X >= Edge)
	{
		X = 2 * Edge - 1 - X;
		Y = Edge - 1 - Y;
	}
	if (Y < 0)
	{
		Y = -Y - 1;
		X = Edge - 1 - X;
	}
	else if (Y >= Edge)
	{
		Y = 2 * Edge - 1 - Y;
		X = Edge - 1 - X;
	}
	FOctTexel Out;
	Out.X = static_cast<std::uint32_t>((X < 0) ? 0 : ((X >= Edge) ? Edge - 1 : X));
	Out.Y = static_cast<std::uint32_t>((Y < 0) ? 0 : ((Y >= Edge) ? Edge - 1 : Y));
	return Out;
}

/// @brief Fills a physical `(Size + 2)^2` probe from its `Size^2` usable interior, mirroring the border.
///
/// @param Interior `Size * Size` directions, X fastest (the usable texels).
/// @param OutPhysical `(Size + 2)^2` slots, X fastest (the guard border is written here too).
/// @return `false` on a size mismatch (nothing is written).
[[nodiscard]] inline bool OctFillProbeBorder(std::span<const FVec3> Interior, std::uint32_t Size,
	std::span<FVec3> OutPhysical) noexcept
{
	if (Size == 0u || Interior.size() != static_cast<std::size_t>(Size) * Size)
	{
		return false;
	}
	const std::uint32_t Physical = Size + 2u * KProbeGuardBorder;
	if (OutPhysical.size() != static_cast<std::size_t>(Physical) * Physical)
	{
		return false;
	}
	for (std::uint32_t Y = 0; Y < Physical; ++Y)
	{
		for (std::uint32_t X = 0; X < Physical; ++X)
		{
			const std::int32_t SourceX = static_cast<std::int32_t>(X) - static_cast<std::int32_t>(KProbeGuardBorder);
			const std::int32_t SourceY = static_cast<std::int32_t>(Y) - static_cast<std::int32_t>(KProbeGuardBorder);
			if (SourceX >= 0 && SourceY >= 0 && SourceX < static_cast<std::int32_t>(Size)
				&& SourceY < static_cast<std::int32_t>(Size))
			{
				OutPhysical[static_cast<std::size_t>(Y) * Physical + X] =
					Interior[static_cast<std::size_t>(SourceY) * Size + static_cast<std::uint32_t>(SourceX)];
				continue;
			}
			const FOctTexel Folded = OctFoldTexel(SourceX, SourceY, Size);
			OutPhysical[static_cast<std::size_t>(Y) * Physical + X] =
				Interior[static_cast<std::size_t>(Folded.Y) * Size + Folded.X];
		}
	}
	return true;
}

/// @brief The shape of one octahedral probe atlas (`ProbesX * Physical x ProbesY * Physical`).
///
/// Radiance and Mean/Variance depth live in the SAME probe layout (two atlases, one address), which is
/// what lets a Chebyshev depth test weight the radiance tap that produced it.
struct FProbeAtlasDesc
{
	std::uint32_t ProbesX = 4;  ///< probes along X
	std::uint32_t ProbesY = 2;  ///< probes along Y
	float         ProbeSpacing   = 1.0f; ///< world distance between two probes
	float         MaxRayDistance = 8.0f; ///< how far a probe traced its rays
	float         DepthSharpness = 50.0f; ///< Chebyshev exponent (higher = stricter leak rejection)
	bool          bChebyshevDepthTest = true;

	[[nodiscard]] std::uint32_t GetAtlasWidth() const noexcept
	{
		return (std::max)(1u, ProbesX) * KProbePhysicalSize;
	}

	[[nodiscard]] std::uint32_t GetAtlasHeight() const noexcept
	{
		return (std::max)(1u, ProbesY) * KProbePhysicalSize;
	}

	[[nodiscard]] FAtlasRect GetProbeRect(std::uint32_t ProbeX, std::uint32_t ProbeY) const noexcept
	{
		FAtlasRect Rect;
		Rect.X    = ProbeX * KProbePhysicalSize;
		Rect.Y    = ProbeY * KProbePhysicalSize;
		Rect.Size = KProbePhysicalSize;
		return Rect;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Sky dome: the analytic radiance AND the 9-coefficient L2 spherical harmonic ambient term
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The analytic sky the cube bake and the SH bake are both generated from.
///
/// The dome is a QUADRATIC in `y` through the three colours the plan names (zenith / horizon / ground):
///
///   `Gradient(y) = Horizon + B*y + C*y^2`,  `B = (Zenith - Ground) / 2`,
///                                           `C = (Zenith + Ground) / 2 - Horizon`
///
/// which satisfies `Gradient(+1) == Zenith`, `Gradient(0) == Horizon`, `Gradient(-1) == Ground`. The
/// quadratic matters: `1`, `y` and `y^2` all live inside the L2 band, so the nine SH coefficients
/// reproduce the dome EXACTLY (up to quadrature error) — which turns the SH bake into a measurable
/// claim instead of a plausible-looking number.
struct FSkyDomeParams
{
	FVec3 ZenithColor{ 0.32f, 0.52f, 0.95f };
	FVec3 HorizonColor{ 0.78f, 0.84f, 0.92f };
	FVec3 GroundColor{ 0.16f, 0.14f, 0.12f };
	FVec3 SunDirection{ 0.6f, 0.35f, 0.72f };
	FVec3 SunDiskColor{ 1.0f, 0.94f, 0.82f };
	float SunDiskIntensity = 6.0f;
	float SunDiskSharpness = 64.0f;
};

/// @brief The smooth dome WITHOUT the sun (`1`, `y`, `y^2` only: exactly the L2 band).
[[nodiscard]] inline FVec3 SkyDomeGradient(const FSkyDomeParams& Params, const FVec3& Direction) noexcept
{
	const FVec3 Unit = Direction.Normalized();
	const float Y    = (std::max)(-1.0f, (std::min)(Unit.Y, 1.0f));
	const float Y2   = Y * Y;

	FVec3 Color;
	const float Horizon[3] = { Params.HorizonColor.X, Params.HorizonColor.Y, Params.HorizonColor.Z };
	const float Zenith[3]  = { Params.ZenithColor.X, Params.ZenithColor.Y, Params.ZenithColor.Z };
	const float Ground[3]  = { Params.GroundColor.X, Params.GroundColor.Y, Params.GroundColor.Z };
	float       Out[3]     = { 0.0f, 0.0f, 0.0f };
	for (int Channel = 0; Channel < 3; ++Channel)
	{
		const float B = (Zenith[Channel] - Ground[Channel]) * 0.5f;
		const float C = (Zenith[Channel] + Ground[Channel]) * 0.5f - Horizon[Channel];
		Out[Channel]  = (std::max)(0.0f, Horizon[Channel] + B * Y + C * Y2);
	}
	Color.X = Out[0];
	Color.Y = Out[1];
	Color.Z = Out[2];
	return Color;
}

/// @brief The FULL sky radiance the `TextureCube` is baked with: the dome plus the soft sun disk.
[[nodiscard]] inline FVec3 SkyDomeRadiance(const FSkyDomeParams& Params, const FVec3& Direction) noexcept
{
	const FVec3 Unit   = Direction.Normalized();
	const FVec3 Base   = SkyDomeGradient(Params, Unit);
	const FVec3 SunDir = Params.SunDirection.Normalized();
	if (!(SunDir.LengthSq() > 0.0f) || !(Params.SunDiskIntensity > 0.0f))
	{
		return Base;
	}
	const float CosAngle = (std::max)(0.0f, Unit.Dot(SunDir));
	const float Lobe     = std::pow(CosAngle, (std::max)(1.0f, Params.SunDiskSharpness));
	const float Scale    = Lobe * Params.SunDiskIntensity;
	return FVec3{ Base.X + Params.SunDiskColor.X * Scale, Base.Y + Params.SunDiskColor.Y * Scale,
		Base.Z + Params.SunDiskColor.Z * Scale };
}

/// @brief Nine L2 spherical-harmonic coefficients, RGB (the standard Ramamoorthi ordering).
///
/// `[0] = Y(0,0)`, `[1] = Y(1,-1) ~ y`, `[2] = Y(1,0) ~ z`, `[3] = Y(1,1) ~ x`,
/// `[4] = Y(2,-2) ~ xy`, `[5] = Y(2,-1) ~ yz`, `[6] = Y(2,0) ~ 3z^2-1`, `[7] = Y(2,1) ~ xz`,
/// `[8] = Y(2,2) ~ x^2-y^2`.
struct FSkySh9
{
	float Coefficient[9][3] = {};

	/// @brief `true` when every coefficient is finite and the DC term is positive (a real ambient term).
	[[nodiscard]] bool IsSane() const noexcept
	{
		bool bFinite = true;
		for (int Index = 0; Index < 9; ++Index)
		{
			for (int Channel = 0; Channel < 3; ++Channel)
			{
				const float Value = Coefficient[Index][Channel];
				bFinite = bFinite && (Value == Value) && (Value > -1.0e9f) && (Value < 1.0e9f);
			}
		}
		return bFinite && Coefficient[0][0] > 0.0f && Coefficient[0][1] > 0.0f
			&& Coefficient[0][2] > 0.0f;
	}
};

/// @brief The nine real L2 basis values at a unit direction (the ordering `FSkySh9` documents).
inline void Sh9EvaluateBasis(const FVec3& Direction, float (&OutBasis)[9]) noexcept
{
	const FVec3 Unit = Direction.Normalized();
	const float X = Unit.X;
	const float Y = Unit.Y;
	const float Z = Unit.Z;
	OutBasis[0] = 0.282095f;
	OutBasis[1] = 0.488603f * Y;
	OutBasis[2] = 0.488603f * Z;
	OutBasis[3] = 0.488603f * X;
	OutBasis[4] = 1.092548f * X * Y;
	OutBasis[5] = 1.092548f * Y * Z;
	OutBasis[6] = 0.315392f * (3.0f * Z * Z - 1.0f);
	OutBasis[7] = 1.092548f * X * Z;
	OutBasis[8] = 0.546274f * (X * X - Y * Y);
}

/// @brief Reconstructs the SH RADIANCE in a direction (`sum(C_lm * Y_lm)`).
[[nodiscard]] inline FVec3 EvaluateSkyShRadiance(const FSkySh9& Sh, const FVec3& Direction) noexcept
{
	float Basis[9];
	Sh9EvaluateBasis(Direction, Basis);
	FVec3 Result{};
	for (int Index = 0; Index < 9; ++Index)
	{
		Result.X += Sh.Coefficient[Index][0] * Basis[Index];
		Result.Y += Sh.Coefficient[Index][1] * Basis[Index];
		Result.Z += Sh.Coefficient[Index][2] * Basis[Index];
	}
	return Result;
}

/// @brief The diffuse sky IRRADIANCE divided by pi for a surface normal (`A_l / pi` convolution).
///
/// `A_0 = pi`, `A_1 = 2pi/3`, `A_2 = pi/4`: this is the Lambertian convolution of the SH radiance, i.e.
/// the exact quantity a lambertian BRDF multiplies by its albedo. It is what a shader uses as the
/// ambient term, and it is what makes the SH coefficients directly usable as whole-scene lighting.
[[nodiscard]] inline FVec3 EvaluateSkyShIrradiance(const FSkySh9& Sh, const FVec3& Normal) noexcept
{
	static constexpr float KBandScale[9] = { 1.0f, 2.0f / 3.0f, 2.0f / 3.0f, 2.0f / 3.0f, 0.25f, 0.25f,
		0.25f, 0.25f, 0.25f };
	float Basis[9];
	Sh9EvaluateBasis(Normal, Basis);
	FVec3 Result{};
	for (int Index = 0; Index < 9; ++Index)
	{
		const float Scale = KBandScale[Index] * Basis[Index];
		Result.X += Sh.Coefficient[Index][0] * Scale;
		Result.Y += Sh.Coefficient[Index][1] * Scale;
		Result.Z += Sh.Coefficient[Index][2] * Scale;
	}
	return Result;
}

/// @brief The direction a `TextureCube` face texel looks at (Vulkan's face / uv convention).
///
/// Face order is `+X, -X, +Y, -Y, +Z, -Z` (the `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT` order) and `U/V`
/// are the NORMALIZED texel centres (`U` right, `V` DOWN, i.e. row 0 is the top of the face). This is
/// deliberately the same table the hardware `samplerCube` uses, so a GPU sample of a baked cube at a
/// known texel is a real test of the upload + face mapping, not a tautology.
[[nodiscard]] inline FVec3 SkyCubeFaceDirection(std::uint32_t Face, float U, float V) noexcept
{
	const float S = U * 2.0f - 1.0f;
	const float T = V * 2.0f - 1.0f;
	switch (Face % 6u)
	{
	case 0u: return FVec3{ 1.0f, -T, -S }.Normalized(); // +X
	case 1u: return FVec3{ -1.0f, -T, S }.Normalized(); // -X
	case 2u: return FVec3{ S, 1.0f, T }.Normalized();  // +Y
	case 3u: return FVec3{ S, -1.0f, -T }.Normalized(); // -Y
	case 4u: return FVec3{ S, -T, 1.0f }.Normalized(); // +Z
	default: return FVec3{ -S, -T, -1.0f }.Normalized(); // -Z
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The GPU ABI (one 96-byte record per card; the GLSL struct below matches it byte for byte)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Flag bits of `FSurfaceCacheCardGpu::Meta[3]`.
enum class ESurfaceCacheCardFlags : std::uint32_t
{
	None   = 0,
	Valid  = 1u << 0, ///< the record addresses a live card (a removed card simply clears the bit)
	Uploaded = 1u << 1, ///< the static G-Buffer of this card has been captured
};

/// @brief One card as the GPU sees it: a 96-byte, 16-byte-aligned record (std430-compatible).
///
/// Every row is a `vec4`/`uvec4` on purpose: a `vec3` in std430 would be padded to 16 anyway, and
/// spelling the padding explicitly is what keeps `offsetof` assertions possible on the CPU side.
struct alignas(16) FSurfaceCacheCardGpu
{
	float         CenterExtentZ[4] = { 0.0f, 0.0f, 0.0f, 1.0f }; ///< xyz centre, w = Z half extent
	float         AxisXExtentX[4]  = { 1.0f, 0.0f, 0.0f, 1.0f }; ///< xyz +u axis, w = X half extent
	float         AxisYExtentY[4]  = { 0.0f, 1.0f, 0.0f, 1.0f }; ///< xyz +v axis, w = Y half extent
	float         AxisZ[4]         = { 0.0f, 0.0f, 1.0f, 0.0f }; ///< xyz outward normal
	float         AtlasRect[4]     = { 0.0f, 0.0f, 0.0f, 0.0f }; ///< xy texel origin, z rect edge, w unused
	std::uint32_t Meta[4]          = { 0u, 0u, 0u, 0u }; ///< x res, y direction, z object, w flags
};

static_assert(sizeof(FSurfaceCacheCardGpu) == 96,
	"a card record is six 16-byte rows: the std430 layout the GLSL struct declares");
static_assert(offsetof(FSurfaceCacheCardGpu, Meta) == 80,
	"the Meta row must sit at byte 80 or the shader reads the wrong field");
static_assert(std::is_trivially_copyable_v<FSurfaceCacheCardGpu>);

/// @brief Builds the GPU record of one CPU card + its atlas rect.
[[nodiscard]] inline FSurfaceCacheCardGpu MakeSurfaceCacheCardGpu(const FMeshCardDesc& Card,
	const FAtlasRect& Rect, std::uint32_t ObjectId, std::uint32_t Flags) noexcept
{
	FSurfaceCacheCardGpu Record;
	const FVec3 Normal = Card.GetNormal();
	const FVec3 AxisX  = Card.AxisX.Normalized();
	const FVec3 AxisY  = Card.AxisY.Normalized();
	Record.CenterExtentZ[0] = Card.LocalCenter.X;
	Record.CenterExtentZ[1] = Card.LocalCenter.Y;
	Record.CenterExtentZ[2] = Card.LocalCenter.Z;
	Record.CenterExtentZ[3] = (std::max)(Card.LocalExtent.Z, 1.0e-5f);
	Record.AxisXExtentX[0]  = AxisX.X;
	Record.AxisXExtentX[1]  = AxisX.Y;
	Record.AxisXExtentX[2]  = AxisX.Z;
	Record.AxisXExtentX[3]  = (std::max)(Card.LocalExtent.X, 1.0e-5f);
	Record.AxisYExtentY[0]  = AxisY.X;
	Record.AxisYExtentY[1]  = AxisY.Y;
	Record.AxisYExtentY[2]  = AxisY.Z;
	Record.AxisYExtentY[3]  = (std::max)(Card.LocalExtent.Y, 1.0e-5f);
	Record.AxisZ[0]         = Normal.X;
	Record.AxisZ[1]         = Normal.Y;
	Record.AxisZ[2]         = Normal.Z;
	Record.AxisZ[3]         = 0.0f;
	Record.AtlasRect[0]     = static_cast<float>(Rect.X);
	Record.AtlasRect[1]     = static_cast<float>(Rect.Y);
	Record.AtlasRect[2]     = static_cast<float>(Rect.Size);
	Record.AtlasRect[3]     = 0.0f;
	Record.Meta[0]          = Card.ResolutionX;
	Record.Meta[1]          = static_cast<std::uint32_t>(Card.Direction);
	Record.Meta[2]          = ObjectId;
	Record.Meta[3]          = Flags;
	return Record;
}

/// @brief The per-frame lighting the compute relight consumes (the plan's `FSurfaceCacheLightingParams`).
///
/// `SunColorHdr` already carries the intensity (a caller multiplies the radiance of the sun by its
/// brightness before handing it over), which keeps the shader's lighting arithmetic to one multiply.
struct FSurfaceCacheLightingParams
{
	FVec3 SunDirection{ 0.3f, 0.8f, 0.5f };   ///< unit vector TOWARDS the sun
	FVec3 SunColorHdr{ 3.0f, 2.9f, 2.7f };    ///< HDR sun radiance (intensity folded in)
	FVec3 SkyAmbientColor{ 0.25f, 0.30f, 0.42f }; ///< hemispheric ambient (N.y = 1 gets the full term)
	float BounceFactor = 0.15f;               ///< multi-bounce gain (1 + BounceFactor multiplies the sum)
	float TemporalHysteresis = 1.0f;          ///< 1 = snap to target, 0 = never move (an EMA weight)
};

static_assert(std::is_trivially_copyable_v<FSurfaceCacheLightingParams>,
	"the lighting block crosses the DLL boundary as a plain value");

/// @brief What `Initialize` creates: the physical atlas budget, the relight slice, the sky cube.
struct FSurfaceCacheConfig
{
	std::uint32_t AtlasSize = 512;              ///< physical atlas edge (power of two)
	std::uint32_t MinBlockSize = KSurfaceCardMinResolution; ///< smallest buddy leaf
	std::uint32_t MaxCards = KSurfaceCacheMaxCards; ///< SSBO card budget
	std::uint32_t MaxCardResolution = KSurfaceCardMaxResolution; ///< resolution ceiling
	/// @brief How many cards ONE frame's relight pass may refresh (the temporal budget).
	std::uint32_t MaxRelightCardsPerFrame = 8;
	float         DepthTolerance = 0.02f;       ///< the anti-leak gate width, in card-local depth units
	std::uint32_t SkyCubeSize = 32;             ///< cube face edge (power of two)
	bool          bEnableSkyCube = true;
};

/// @brief The service's cumulative counters (what a regression asserts against).
struct FSurfaceCacheStats
{
	std::uint32_t ObjectCount = 0;
	std::uint32_t LiveCards   = 0;
	std::uint64_t UploadedCards = 0;   ///< cards whose static G-Buffer was captured
	std::uint64_t UploadBytes   = 0;   ///< bytes of static G-Buffer copied into the atlases
	std::uint64_t UploadBatches = 0;   ///< how many `UploadCardGBuffer` calls were recorded
	std::uint64_t RelightPasses = 0;   ///< how many compute relight passes were recorded
	std::uint64_t RelitCards    = 0;   ///< cumulative cards re-lit (the budget's observable)
	std::uint64_t SkyBakes      = 0;   ///< how many `BakeSkyCubeAndSH` calls landed
	std::uint32_t RelightCursor = 0;   ///< where the next relight slice starts
	std::uint32_t MaxRelightCardsPerFrame = 0;
	std::uint32_t AtlasAllocatedBlocks = 0;
	std::uint32_t AtlasFreeBlocks      = 0;
	std::uint32_t AtlasLargestFreeBlock = 0;
	float         AtlasFragmentationPercent = 0.0f;
};

/// @brief One registered object: its cards plus the atlas rect each of them owns.
struct FSurfaceCacheObject
{
	std::uint32_t              ObjectId = KSurfaceCacheInvalidIndex;
	std::vector<FMeshCardDesc> Cards;
	std::vector<FAtlasRect>    CardRects;
	FVec3                      BaseColor{ 0.8f, 0.8f, 0.8f };
};

/// @brief What `RegisterObject` needs (the card set a `BuildMeshCards` call produced).
struct FSurfaceCacheObjectDesc
{
	std::vector<FMeshCardDesc> Cards;
	FVec3                      BaseColor{ 0.8f, 0.8f, 0.8f };
	/// @brief Evict the least recently used card of ANOTHER object when the atlas is full.
	bool                       bAllowEviction = true;
	const char*                DebugName      = nullptr;
};

/// @brief The captured static G-Buffer of ONE card: tightly packed rows, the card's own resolution.
///
/// Formats (they mirror the atlases exactly):
///   - `Albedo`: `Width * Height * 4` bytes, `R8G8B8A8_UNorm`;
///   - `Normal`: `Width * Height * 4` bytes, `R8G8B8A8_UNorm`, `xyz` = normal * 0.5 + 0.5, `w` = coverage;
///   - `Depth` : `Width * Height * 1` byte,  `R8_UNorm`, the FRONT-MOST card-local depth.
struct FMeshCardGBuffer
{
	std::uint32_t             Width  = 0;
	std::uint32_t             Height = 0;
	std::vector<std::uint8_t> Albedo;
	std::vector<std::uint8_t> Normal;
	std::vector<std::uint8_t> Depth;

	[[nodiscard]] bool IsValid() const noexcept
	{
		if (Width == 0u || Height == 0u)
		{
			return false;
		}
		const std::size_t Pixels = static_cast<std::size_t>(Width) * Height;
		return Albedo.size() == Pixels * 4u && Normal.size() == Pixels * 4u && Depth.size() == Pixels;
	}

	[[nodiscard]] std::size_t GetAlbedoBytes() const noexcept
	{
		return Albedo.size();
	}
};

/// @brief What `CaptureCardGBuffer` needs: the mesh plus the card to rasterize.
struct FMeshCardGBufferDesc
{
	std::span<const FVec3>         Positions;
	std::span<const FVec3>         Normals;
	std::span<const std::uint32_t> Indices;
	FMeshCardDesc                  Card;
	FVec3                          BaseColor{ 0.8f, 0.8f, 0.8f };
};

/// @brief What `BakeSkyCubeAndSH` needs (the analytic dome plus the two outputs it produces).
struct FSurfaceCacheSkyDesc
{
	FSkyDomeParams Params{};
	/// @brief Multiply the L2 ambient term by this (a caller-side ambient scale, `1` = physical).
	float AmbientScale = 1.0f;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The surface-cache service (implemented by the anonymous `SurfaceCache.dll` plugin).
///
/// Two halves, and the split is load-bearing:
///   - the CPU half (`BuildMeshCards` / `CaptureCardGBuffer` + the value types above) needs NO device,
///     so a cook / CLI process can pre-project every mesh card set it will ever need;
///   - the GPU half (`Initialize` / `RegisterObject` / `UploadCardGBuffer` / `RelightCards` /
///     `BakeSkyCubeAndSH`) needs an `IRHI`, and BOTH writers record their work into the CALLER's
///     command list — never a `WaitIdle`, never a `GetBlockingUploadCount()` increment.
class ISurfaceCacheService
{
public:
	virtual ~ISurfaceCacheService() = default;

	// ── CPU surface (works with no RHI installed at all) ──────────────────────────────────────

	/// @brief Projects a mesh (or its AABB) into up to six axis-aligned cards.
	///
	/// A closed box yields all six; an up-facing plane yields exactly ONE (`+Y`), because a direction
	/// with no facing triangle is dropped instead of being paid for as an empty card. Each card's
	/// resolution is chosen from its projected area (`16/32/64/128`, a power of two). Deterministic.
	[[nodiscard]] virtual bool BuildMeshCards(const FMeshCardBuildDesc& Desc,
		std::vector<FMeshCardDesc>& OutCards) = 0;

	/// @brief Rasterizes the mesh's facing triangles into one card's static G-Buffer (deterministic).
	[[nodiscard]] virtual bool CaptureCardGBuffer(const FMeshCardGBufferDesc& Desc,
		FMeshCardGBuffer& OutGBuffer) = 0;

	// ── GPU lifetime ─────────────────────────────────────────────────────────────────────────

	/// @brief Creates the four atlases, the card SSBO, the relight pipeline and the staging ring.
	[[nodiscard]] virtual bool Initialize(const FSurfaceCacheConfig& Config) = 0;

	/// @brief Idempotent teardown: destroys every atlas, cube and buffer this service owns.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	// ── Object registration + static G-Buffer capture ────────────────────────────────────────

	/// @brief Allocates one atlas rect per card and publishes the object (returns a stable id).
	[[nodiscard]] virtual bool RegisterObject(const FSurfaceCacheObjectDesc& Desc,
		FSurfaceCacheObject& OutObject) = 0;

	/// @brief Releases an object's atlas rects (the blocks coalesce immediately) and its id.
	[[nodiscard]] virtual bool UnregisterObject(std::uint32_t ObjectId) = 0;

	/// @brief Records ONE non-blocking static G-Buffer upload into the card's atlas rect.
	///
	/// The four copies (`Albedo` / `Normal` / `Depth` / the zero-clear of the card's HDR radiance rect)
	/// are `UploadBuffer` (a mapped memcpy, never counted) + `CopyBufferToTexture` into `List`, so the
	/// caller never sees a `WaitIdle` and `GetBlockingUploadCount()` never moves.
	[[nodiscard]] virtual bool UploadCardGBuffer(IRHI& RHI, const FSurfaceCacheObject& Object,
		std::uint32_t CardIndex, const FMeshCardGBuffer& GBuffer, IRHICommandList& List) = 0;

	/// @brief Uploads the whole object's captured cards in one call (cube = one card set, one loop).
	[[nodiscard]] virtual bool UploadObjectGBuffers(IRHI& RHI, const FSurfaceCacheObject& Object,
		std::span<const FMeshCardGBuffer> GBuffers, IRHICommandList& List) = 0;

	// ── Lighting + the time-sliced compute relight ───────────────────────────────────────────

	virtual void SetLightingParams(const FSurfaceCacheLightingParams& Params) = 0;
	[[nodiscard]] virtual FSurfaceCacheLightingParams GetLightingParams() const noexcept = 0;

	/// @brief Records the `SurfaceCache.Relight` compute pass into `List` and returns the cards covered.
	///
	/// The pass reads the three static atlases + the card SSBO and writes the HDR radiance atlas. It
	/// refreshes a ROTATING WINDOW of at most `MaxRelightCardsPerFrame` cards (or `MaxCards` when that is
	/// non-zero), which is what makes a scene with thousands of cards affordable: every card is refreshed
	/// every `ceil(N / budget)` frames and nothing is ever re-rendered.
	[[nodiscard]] virtual std::uint32_t RelightCards(IRHI& RHI, IRHICommandList& List,
		std::uint32_t MaxCards = 0) = 0;

	// ── Sky cube + L2 SH ─────────────────────────────────────────────────────────────────────

	/// @brief Bakes the analytic sky into a native `TextureCube` AND its 9-coefficient L2 ambient term.
	///
	/// The cube (six `BaseArrayLayer` copies, one per face, recorded into `List`) is the RADIANCE
	/// including the soft sun disk; the SH is the SUNLESS dome, because the sun is the analytic DIRECT
	/// term of the relight — folding a delta light into the ambient integral would double-count it.
	[[nodiscard]] virtual bool BakeSkyCubeAndSH(const FSurfaceCacheSkyDesc& Desc, IRHI& RHI,
		IRHICommandList& List, FSkySh9& OutSh) = 0;

	// ── GPU accessors ────────────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual FRHITextureHandle GetAlbedoAtlas() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetNormalAtlas() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetDepthAtlas() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetRadianceAtlas() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetSkyCube() const noexcept = 0;
	/// @brief The card SSBO (`FSurfaceCacheCardGpu` records) a consumer kernel binds at slot 0.
	[[nodiscard]] virtual FRHIBufferHandle GetCardBuffer() const noexcept = 0;
	/// @brief The card records as the CPU mirror holds them (`GetStats().LiveCards` of them are valid).
	[[nodiscard]] virtual const std::vector<FSurfaceCacheCardGpu>& GetCardRecords() const noexcept = 0;

	[[nodiscard]] virtual FSurfaceCacheStats GetStats() const noexcept = 0;
	[[nodiscard]] virtual FSurfaceCacheConfig GetConfig() const noexcept = 0;
	[[nodiscard]] virtual FSkySh9 GetSkySh() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the surface-cache service (`nullptr` when not installed).
[[nodiscard]] inline ISurfaceCacheService* GetSurfaceCache() noexcept
{
	return GetService<ISurfaceCacheService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The standard GLSL snippet every consumer of the card set includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The canonical GLSL a compute / fragment pass prepends to SAMPLE the surface cache.
///
/// It is a pure TEXT constant (no shader compiler, no SPIR-V): the renderer's
/// `CompileGlslStageToSpirv` turns it into bytecode at run time, exactly like `KVoxelSdfGlsl`.
///
/// What it encodes (every rule of the CPU capture, so GPU and CPU cannot disagree):
///   - the `FSurfaceCacheCardGpu` record layout (five `vec4` rows + one `uvec4`, 96 B, std430);
///   - the card projection `u/v` from the object-local position, and the texel-exact atlas address
///     (`floor(local * rect) + rect.xy + 0.5`, so a bilinear tap lands on a texel CENTRE and can never
///     sample a neighbouring card through the atlas seam);
///   - the **anti-leak depth gate** (`abs(localDepth - cardDepth) < DepthTolerance`): the one test that
///     keeps light from bleeding through a thin wall into the surface behind it;
///   - the **normal^4 six-face blend** (`w = pow(max(dot(N, CardNormal), 0), 4)`), normalized so the
///     result is an energy-correct average of the faces a point can see;
///   - `SurfaceCacheCardChebyshevWeight`, the probe-side depth weight (DDGI's variance test).
inline constexpr const char* KSurfaceCacheGlsl = R"glsl(
// ── Maho SurfaceCache: 6-face mesh cards + depth anti-leak gate + normal^4 blending ───────────────
const int KSC_DIRECTION_COUNT = 6;
const float KSC_NORMAL_POWER  = 4.0;

struct SurfaceCacheCard
{
  vec4  CenterExtentZ; // xyz = local centre,        w = Z half extent (the card's thickness)
  vec4  AxisXExtentX;  // xyz = +u axis,             w = X half extent
  vec4  AxisYExtentY;  // xyz = +v axis,             w = Y half extent
  vec4  AxisZ;         // xyz = outward normal
  vec4  AtlasRect;     // xy  = atlas texel origin,  z = rect edge in texels
  uvec4 Meta;          // x = resolution, y = direction, z = object id, w = flags
};

layout(std430, binding = 12) readonly buffer SurfaceCacheCards { SurfaceCacheCard uSurfaceCacheCards[]; };

bool SurfaceCacheCardValid(SurfaceCacheCard Card) { return (Card.Meta.w & 1u) != 0u; }
bool SurfaceCacheCardUploaded(SurfaceCacheCard Card) { return (Card.Meta.w & 2u) != 0u; }

vec3 SurfaceCacheCardNormal(SurfaceCacheCard Card) { return normalize(Card.AxisZ.xyz); }

// Object-local position -> card-local linear depth in [0, 1] (0 = innermost, 1 = front-most).
float SurfaceCacheCardLocalDepth(SurfaceCacheCard Card, vec3 LocalPos)
{
  vec3  Offset = LocalPos - Card.CenterExtentZ.xyz;
  float Along  = dot(Offset, normalize(Card.AxisZ.xyz)) / max(Card.CenterExtentZ.w, 1.0e-6);
  return clamp(Along * 0.5 + 0.5, 0.0, 1.0);
}

// Object-local position -> the atlas uv of the texel the card projection lands on.
// The +0.5 / +0.5 is NOT a fudge: it addresses the texel CENTRE, so a bilinear tap weighs exactly one
// texel and a card can never bleed into its atlas neighbour.
vec2 SurfaceCacheCardAtlasUv(SurfaceCacheCard Card, vec3 LocalPos, float AtlasSize)
{
  vec3 Offset = LocalPos - Card.CenterExtentZ.xyz;
  float U = dot(Offset, normalize(Card.AxisXExtentX.xyz)) / max(Card.AxisXExtentX.w, 1.0e-6);
  float V = dot(Offset, normalize(Card.AxisYExtentY.xyz)) / max(Card.AxisYExtentY.w, 1.0e-6);
  vec2  Local = clamp(vec2(U, V) * 0.5 + 0.5, vec2(0.0), vec2(1.0));
  float Edge  = max(Card.AtlasRect.z, 1.0);
  vec2  Texel = clamp(floor(Local * Edge), vec2(0.0), vec2(Edge - 1.0));
  return (Card.AtlasRect.xy + Texel + vec2(0.5)) / max(AtlasSize, 1.0);
}

// The anti-leak gate: does the sampled card actually carry THIS surface at THIS texel?
bool SurfaceCacheDepthGate(float LocalDepth, float StoredDepth, float Tolerance)
{
  return abs(LocalDepth - StoredDepth) < max(Tolerance, 0.0);
}

// DDGI's Chebyshev visibility weight: mean / mean^2 + variance pulled towards [0, 1].
float SurfaceCacheCardChebyshevWeight(float LocalDepth, float MeanDepth, float Variance)
{
  float Distance = max(LocalDepth - MeanDepth, 0.0);
  float VarianceSafe = max(Variance, 1.0e-5);
  return clamp(VarianceSafe / (VarianceSafe + Distance * Distance), 0.0, 1.0);
}

// The six-face blend: weight each card by pow(dot(N, CardNormal), 4), reject a card whose depth
// disagrees, and return the normalized radiance (zero when nothing survives -- "no light, not a guess").
vec3 SurfaceCacheBlendRadiance(sampler2D RadianceAtlas, sampler2D DepthAtlas, vec3 LocalPos,
  vec3 LocalNormal, int ObjectId, int CardCount, float AtlasSize, float DepthTolerance,
  out float OutWeight, out int OutCards)
{
  OutWeight = 0.0;
  OutCards  = 0;
  vec3 Accum = vec3(0.0);
  vec3 N     = normalize(LocalNormal);
  for (int Index = 0; Index < CardCount; ++Index)
  {
    SurfaceCacheCard Card = uSurfaceCacheCards[Index];
    if (!SurfaceCacheCardValid(Card) || !SurfaceCacheCardUploaded(Card)) { continue; }
    if (int(Card.Meta.z) != ObjectId) { continue; }
    float Weight = pow(max(dot(N, SurfaceCacheCardNormal(Card)), 0.0), KSC_NORMAL_POWER);
    if (Weight <= 0.0) { continue; }
    vec2  Uv         = SurfaceCacheCardAtlasUv(Card, LocalPos, AtlasSize);
    float LocalDepth = SurfaceCacheCardLocalDepth(Card, LocalPos);
    float Stored     = texture(DepthAtlas, Uv).r;
    if (!SurfaceCacheDepthGate(LocalDepth, Stored, DepthTolerance)) { continue; }
    Accum     += Weight * texture(RadianceAtlas, Uv).rgb;
    OutWeight += Weight;
    ++OutCards;
  }
  return (OutWeight > 0.0) ? (Accum / OutWeight) : vec3(0.0);
}
)glsl";

} // namespace Maho
