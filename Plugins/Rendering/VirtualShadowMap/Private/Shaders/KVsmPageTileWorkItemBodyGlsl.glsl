
// ── The per-tile work-item mapping: ONE page is TILES_PER_PAGE_1D thread groups ────────────────────
struct VsmPageTileWorkItem
{
  uint  PageSlot;        // GroupIndex >> LOG2_TILES_PER_PAGE_1D  (VirtualShadowMapPhysicalPageManagement.usf:825)
  uint  LocalTileIndex;  // GroupIndex & TILES_PER_PAGE_1D_MASK    (:839)
  uvec2 LocalTile;       // (index & TILES_PER_PAGE_XY_MASK, index >> LOG2_TILES_PER_PAGE_XY) (:841)
  uvec2 TileOrigin;      // LocalTile << LOG2_TILE_SIZE_XY: texel origin INSIDE the page (:845, page term)
};

/// @brief Decomposes one thread group into (page slot, tile, page-relative texel origin).
VsmPageTileWorkItem VsmGetPageTileWorkItem(uint GroupIndex)
{
  VsmPageTileWorkItem Item;
  Item.PageSlot = GroupIndex >> VSM_LOG2_TILES_PER_PAGE_1D;
  Item.LocalTileIndex = GroupIndex & VSM_TILES_PER_PAGE_1D_MASK;
  Item.LocalTile = uvec2(Item.LocalTileIndex & VSM_TILES_PER_PAGE_XY_MASK,
    Item.LocalTileIndex >> VSM_LOG2_TILES_PER_PAGE_XY);
  Item.TileOrigin = Item.LocalTile << uvec2(VSM_LOG2_TILE_SIZE_XY, VSM_LOG2_TILE_SIZE_XY);
  return Item;
}

/// @brief The tile's texel origin in the PHYSICAL POOL: `(PhysPageAddress << 7) + (LocalTile << 5)`.
///
/// `VirtualShadowMapPhysicalPageManagement.usf:845` verbatim, with the physical page address taken as an
/// argument (this mechanism's pool is `ceil(sqrt(N))` pages per edge — `FVsmPhysicalPagePool::ComputeDim`,
/// `Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmMath.h:1440-1448` — so the 2D address is the caller's
/// page-table decode, never a shift of a linear page index).
uvec2 VsmGetPageTilePoolTexelOffset(uvec2 PhysPageAddress, uvec2 LocalTile)
{
  return (PhysPageAddress << uvec2(VSM_LOG2_PAGE_SIZE, VSM_LOG2_PAGE_SIZE))
    + (LocalTile << uvec2(VSM_LOG2_TILE_SIZE_XY, VSM_LOG2_TILE_SIZE_XY));
}

/// @brief The top-left texel THIS THREAD owns inside its tile: `TileOffset + (TileThreadId << 1)`.
///
/// `GetTileBasePos`, `VirtualShadowMapPhysicalPageManagement.usf:850-857`: every thread takes a `2 x 2` texel
/// block, which is why the tile is `2 x` its thread group in each axis.
uvec2 VsmGetPageTileThreadOrigin(uvec2 TileOffset, uvec2 TileThreadId)
{
  return TileOffset + (TileThreadId << uvec2(1u, 1u));
}
