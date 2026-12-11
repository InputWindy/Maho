
/// @brief One page to raster, decoded — the mirror of `FVsmPageToRaster` (field for field, in its order).
struct VsmPageToRaster
{
  uint VsmId;   // [17:31]
  uint Mip;     // [14:16]
  uint PageX;   // [ 0: 6]
  uint PageY;   // [ 7:13]
};

/// @brief The GLSL twin of `VsmEncodePageToRaster`: the same bit layout and the same saturation rule.
uint VsmEncodePageToRaster(uint VsmId, uint Mip, uint PageX, uint PageY)
{
  return (min(PageX, VSM_RASTER_PAGE_X_MASK) << VSM_RASTER_PAGE_X_SHIFT)
    | (min(PageY, VSM_RASTER_PAGE_Y_MASK) << VSM_RASTER_PAGE_Y_SHIFT)
    | (min(Mip, VSM_RASTER_MIP_MASK) << VSM_RASTER_MIP_SHIFT)
    | (min(VsmId, VSM_RASTER_VSM_ID_MASK) << VSM_RASTER_VSM_ID_SHIFT);
}

/// @brief The GLSL twin of `VsmDecodePageToRaster` (bit for bit).
VsmPageToRaster VsmDecodePageToRaster(uint Packed)
{
  VsmPageToRaster Page;
  Page.VsmId = (Packed >> VSM_RASTER_VSM_ID_SHIFT) & VSM_RASTER_VSM_ID_MASK;
  Page.Mip = (Packed >> VSM_RASTER_MIP_SHIFT) & VSM_RASTER_MIP_MASK;
  Page.PageX = (Packed >> VSM_RASTER_PAGE_X_SHIFT) & VSM_RASTER_PAGE_X_MASK;
  Page.PageY = (Packed >> VSM_RASTER_PAGE_Y_SHIFT) & VSM_RASTER_PAGE_Y_MASK;
  return Page;
}
