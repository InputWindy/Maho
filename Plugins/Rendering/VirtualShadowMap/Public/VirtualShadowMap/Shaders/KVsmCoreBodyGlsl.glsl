
// ── Maho VirtualShadowMap: the S1 address space and the page-table entry ABI ──────────────────────
const uint  VSM_PAGE_SIZE                 = 128u;
const uint  VSM_LOG2_PAGE_SIZE            = 7u;
const uint  VSM_PAGE_SIZE_MASK            = 127u;
const uint  VSM_LEVEL0_DIM_PAGES_XY       = 128u;
const uint  VSM_MAX_MIP_LEVELS            = 8u;
const uint  VSM_VIRTUAL_MAX_RESOLUTION_XY = 16384u;
const uint  VSM_RECEIVER_MASK_WORDS       = 4u;

// The 32-bit `R32_UInt` page-table entry, field for field with `FVsmPageTableEntry`.
const uint  VSM_PT_PHYS_MASK             = 0x3FFu;
const uint  VSM_PT_PHYS_Y_SHIFT          = 10u;
const uint  VSM_PT_LOD_SHIFT             = 20u;
const uint  VSM_PT_LOD_MASK              = 0x3Fu;
const uint  VSM_PT_FLAG_STATIC_CACHED    = (1u << 26u);
const uint  VSM_PT_FLAG_ALLOCATED        = (1u << 27u);
const uint  VSM_PT_FLAG_VALID_FOR_RENDER = 0x40000000u;
const uint  VSM_PT_FLAG_ANY_MIP_VALID    = 0x80000000u;

// The page-marking request flags (`KVsmPageFlag*`).
const uint  VSM_PAGE_FLAG_ALLOCATED        = (1u << 0u);
const uint  VSM_PAGE_FLAG_DYNAMIC_UNCACHED = (1u << 1u);
const uint  VSM_PAGE_FLAG_STATIC_UNCACHED  = (1u << 2u);
const uint  VSM_PAGE_FLAG_DETAIL_GEOMETRY  = (1u << 3u);

// The projection record's `Meta.w` flag bits.
const uint  VSM_PROJ_FLAG_RECEIVER_MASK = (1u << 0u);
const uint  VSM_PROJ_FLAG_CLIPMAP       = (1u << 1u);
const uint  VSM_PROJ_FLAG_CUBE_FACE     = (1u << 2u);
const uint  VSM_PROJ_FLAG_SPOT          = (1u << 3u);

/// @brief The 176 B projection record: `mat4 + mat4 + uvec4 + vec4 + vec4`, std430.
///        (The mirror of `FVsmLightProjectionGpu`, whose `static_assert(sizeof == 176)` writes this down.)
struct VsmProjection
{
  mat4  WorldToShadowUV;  // world -> shadow uv (`xy` in [0,1], `z` = Reverse-Z depth)
  mat4  ShadowViewToClip; // shadow view -> clip (the footprint arithmetic)
  uvec4 Meta;             // x = pageTableBase, y = mip, z = levelTexels, w = flags
  vec4  Params;           // x = resLodBias, y = globalLodBias, z = clipmapLevel / minMip,
                          // w = the local light's `SourceRadius` in metres (`0` for a clipmap record):
                          //     the angular size of the lamp the S7 cone is drawn inside
  vec4  LightParams;      // clipmap: xyz = clipmap origin, w = near level radius
                          // local  : xyz = light position,  w = light radius
};

/// @brief A decoded page-table entry (the mirror of `FVsmPageTableEntry`).
struct VsmPageEntry
{
  uvec2 PhysPage;        // physical page address inside the pool grid
  uint  LodOffset;       // 0 = resident at this mip; > 0 = a coarser resident page
  bool  bAnyMipValid;
  bool  bValidForRendering;
  bool  bStaticCached;
  bool  bAllocated;
};

VsmPageEntry VsmDecodePageTable(uint Packed)
{
  VsmPageEntry Result;
  Result.PhysPage = uvec2(Packed & VSM_PT_PHYS_MASK,
    (Packed >> VSM_PT_PHYS_Y_SHIFT) & VSM_PT_PHYS_MASK);
  Result.LodOffset = (Packed >> VSM_PT_LOD_SHIFT) & VSM_PT_LOD_MASK;
  Result.bAnyMipValid = (Packed & VSM_PT_FLAG_ANY_MIP_VALID) != 0u;
  Result.bValidForRendering = (Packed & VSM_PT_FLAG_VALID_FOR_RENDER) != 0u;
  Result.bStaticCached = (Packed & VSM_PT_FLAG_STATIC_CACHED) != 0u;
  Result.bAllocated = (Packed & VSM_PT_FLAG_ALLOCATED) != 0u;
  return Result;
}

/// @brief Page-table entry offset of the first page of `MipLevel` inside ONE virtual shadow map.
uint VsmLevelPageTableOffset(uint MipLevel)
{
  uint Offset = 0u;
  for (uint Mip = 0u; Mip < MipLevel && Mip < VSM_MAX_MIP_LEVELS; ++Mip)
  {
    uint PageDim = VSM_LEVEL0_DIM_PAGES_XY >> Mip;
    Offset += PageDim * PageDim;
  }
  return Offset;
}

// ── The page raster's per-page clip matrix: the GLSL twin of the ONE CPU definition ────────────────
//
// SINGLE SOURCE: this is the element-for-element GLSL mirror of `Maho::VsmMakePageClipFromUvForMip`
// (`Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmMath.h`), which is the same source -- 改一处必改另一处.
// Every operation below appears in the CPU body in the same order; nothing is re-derived, so a diff between
// the two is a real difference and not two independent re-readings of the same algebra.
//
// The mip is an EXPLICIT argument because GLSL has no default arguments: the CPU's two-argument
// `VsmMakePageClipFromUv(PageX, PageY)` is this function called with `Mip == 0u`.
//
// The shape `2 * uv - 1` is UE's `UVToClip`
// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:200-204`), applied to the PAGE's
// own uv; the grid the origin divides by and the scale measures is UE's `CalcLevelDimsPages`
// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:69-77`). BOTH must use the
// page grid at THAT mip: one page is `1 / PageDim` of the level's uv, so `Scale = 2 / (1 / PageDim)` =
// `2 * PageDim`. A `/128` origin would rasterise only a coarse page's bottom-right corner, and a `2 * 128`
// scale would rasterise only its bottom-right `PageDim / 128` strip -- the scale is 256 ONLY at mip 0, where
// `PageDim == 128`. (Verified against the CPU body in `VsmMath.h` statement by statement.)
mat4 VsmMakePageClipFromUv(uint PageX, uint PageY, uint Mip)
{
  // The CPU's `VsmGetLevelPageDim` pre-shift guard (`VsmTypes.h:253-256`), expressed as a shift clamp: a
  // GLSL shift by 32 or more is undefined, so the shift amount is clamped and the result guarded instead.
  uint  PageDim = VSM_LEVEL0_DIM_PAGES_XY >> min(Mip, 31u);
  float Dim = float((PageDim > 0u) ? PageDim : 1u);
  float U0 = float(PageX) / Dim;
  float V0 = float(PageY) / Dim;
  float Scale = 2.0 * Dim;   // `2 * PageDim`, NOT `2 * VSM_PAGE_SIZE`: the two agree only at mip 0.

  mat4 Result = mat4(1.0);
  Result[0][0] = Scale;
  Result[1][1] = Scale;
  Result[3][0] = -(Scale * U0) - 1.0;
  Result[3][1] = -(Scale * V0) - 1.0;
  return Result;
}
