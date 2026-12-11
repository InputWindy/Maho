
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

// GENERATED: `Shaders/Blocks/VsmMarkingParams.block` (std140, `binding 0`, 112 B). The block's field
// list, its offsets and its byte size live in that one file; `maho_generate_ubo_layout` emits both the
// C++ constants (`VirtualShadowMapModule.cpp` pins `FVsmMarkingUniforms` against them) and this
// declaration, and `VsmSpliceBlockMarkers` substitutes it HERE -- exactly where the hand-written
// `layout(set = 0, binding = 0, std140) uniform VsmMarkingParams { ... } U;` used to sit. A block's
// position is load-bearing, so it is a marker and not an appended string.
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4)  uniform usampler2D VsmSceneDepth;
// GENERATED, in this order: `Shaders/Blocks/VsmPageFlags.block` (`writeonly`, `binding 12`),
// `Shaders/Blocks/VsmReceiverMasks.block` (read-write, `binding 13`: the mask is `atomicOr`-ed) and
// `Shaders/Blocks/VsmProjectionBuffer.block` (`readonly`, `binding 14`, the 176 B `VsmProjection`
// record the shared core defines). The `.block`s own the three declarations; the record stays the
// core's, marked `external` in both projection files.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

/// @brief Marks ONE virtual page: the request flags, the receiver-mask bit and the dilation candidates.
///
/// The dilation ring is a **direct port of `VirtualShadowMapPageMarking.usf:117-141`**: the border is added to
/// the **float page address** along ONE diagonal (`PageDilationDither`), both signs are tried, and each
/// candidate is dropped when it truncates back to the page that was already marked. `0` disables it because
/// both candidates then truncate onto the main page.
void VsmMarkOnePage(VsmProjection Projection, uvec2 Page, vec2 AddressFloat, uvec2 VirtualTexel,
  bool bUseDilation, float DilationBorderSize, vec2 DilationDither)
{
  uint LevelTexels = uint(Projection.Meta.z);
  uint PageDim = (LevelTexels >> VSM_LOG2_PAGE_SIZE);
  if (PageDim == 0u)
  {
    PageDim = 1u;
  }
  uvec2 MaxPage = uvec2(PageDim - 1u);
  uvec2 ClampedPage = min(Page, MaxPage);
  uint PageIndex = Projection.Meta.x + ClampedPage.y * PageDim + ClampedPage.x;
  uint Flags = VSM_PAGE_FLAG_ALLOCATED | VSM_PAGE_FLAG_DETAIL_GEOMETRY;
  VsmPageFlags[PageIndex] = Flags;

  if ((U.VsmMarkingMeta.y & 1u) != 0u)
  {
    // S5: the `2x2 quadrant x 8x8 cell` receiver mask. A page is 8 cells of 16 texels per axis; the word is
    // the quadrant (2x2 = 4 words) and the bit is the quadrant-local cell, with UE's exact `y * 4 + x`
    // expression. Every shift is bounded by 16, so no bit is ever written past a word.
    uvec2 Local = VirtualTexel & VSM_PAGE_SIZE_MASK;
    uint QuadrantX = Local.x >> 6u;              // 0..1 (64 texels per quadrant)
    uint QuadrantY = Local.y >> 6u;
    uint CellX = (Local.x & 63u) >> 4u;          // 0..3 (16 texels per cell)
    uint CellY = (Local.y & 63u) >> 4u;
    uint Word = QuadrantY * 2u + QuadrantX;
    atomicOr(VsmReceiverMasks[PageIndex * VSM_RECEIVER_MASK_WORDS + Word],
      1u << (CellY * 4u + CellX));
  }

  // PageDilationBorderSize == 0 implies PageDilationOffset.xy == 0 (`PageMarking.usf:381-382`).
  if (!bUseDilation || !(DilationBorderSize > 0.0))
  {
    return;
  }
  vec2 PageAddressFloat = AddressFloat / float(VSM_PAGE_SIZE);
  vec2 DilationOffset = DilationBorderSize * DilationDither;
  vec2 MaxPageFloat = vec2(float(PageDim - 1u));
  uvec2 CandidateLow = uvec2(clamp(PageAddressFloat + DilationOffset, vec2(0.0), MaxPageFloat));
  uvec2 CandidateHigh = uvec2(clamp(PageAddressFloat - DilationOffset, vec2(0.0), MaxPageFloat));
  if (CandidateLow != ClampedPage)
  {
    VsmPageFlags[Projection.Meta.x + CandidateLow.y * PageDim + CandidateLow.x] = Flags;
  }
  if (CandidateHigh != ClampedPage && CandidateHigh != CandidateLow)
  {
    VsmPageFlags[Projection.Meta.x + CandidateHigh.y * PageDim + CandidateHigh.x] = Flags;
  }
}

void main()
{
  ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);
  ivec2 Extent = ivec2(uvec2(U.VsmScreenParams.xy));
  if (Pixel.x >= Extent.x || Pixel.y >= Extent.y)
  {
    return;
  }

  // The primary view's Reverse-Z depth, transported as float bits. Zero is the far plane / background.
  float Depth = uintBitsToFloat(texelFetch(VsmSceneDepth, Pixel, 0).r);
  if (!(Depth > 0.0))
  {
    return;
  }

  vec2 ScreenUv = (vec2(Pixel) + vec2(0.5)) / U.VsmScreenParams.xy;
  vec4 WorldHomogeneous = U.VsmInvViewProj * vec4(vec2(ScreenUv.x * 2.0 - 1.0, ScreenUv.y * 2.0 - 1.0),
    Depth, 1.0);
  if (abs(WorldHomogeneous.w) < 1.0e-9)
  {
    return;
  }
  vec3 WorldPosition = WorldHomogeneous.xyz / WorldHomogeneous.w;

  // `PageDilationDither` (`PageMarking.usf:606-612`): ONE diagonal per 2x2 PIXEL GROUP, so neighbouring
  // groups cover different corners and the four diagonals are covered collectively without testing all 8
  // neighbours. Using the thread's own 2x2 group is exactly UE's `GroupIndex & 1 / & 2`.
  ivec2 Group = Pixel >> 1;
  vec2 DilationDither = vec2(((Group.x & 1) == 0) ? -1.0 : 1.0, ((Group.y & 1) == 0) ? -1.0 : 1.0);

  uint ProjectionCount = min(U.VsmMarkingMeta.x, uint(VsmProjections.length()));

  for (uint Index = 0u; Index < ProjectionCount; ++Index)
  {
    VsmProjection Projection = VsmProjections[Index];
    uint Flags = Projection.Meta.w;
    bool bUseDilation = true;
    float DilationBorderSize = 0.0;

    if ((Flags & VSM_PROJ_FLAG_CLIPMAP) != 0u)
    {
      // S2: the level comes from `log2(distance)` to the clipmap origin, never from a cascade plane. This
      // record only answers when the receiver's biased level IS its own level.
      float Base = max(Projection.LightParams.w, 1.0e-3);
      float Distance = length(WorldPosition - Projection.LightParams.xyz);
      float AbsoluteLevel = floor(log2(max(Distance, Base) / Base));
      float Wanted = floor(AbsoluteLevel + Projection.Params.x + Projection.Params.y
        + U.VsmDilationParams.w);
      if (Wanted != Projection.Params.z)
      {
        continue;
      }
      DilationBorderSize = U.VsmDilationParams.x;
    }
    else
    {
      // S5: a local light only marks pages inside its own radius; the uv test below then narrows a cube
      // face / a spot cone.
      vec3 ToReceiver = WorldPosition - Projection.LightParams.xyz;
      float Radius = max(Projection.LightParams.w, 1.0e-4);
      if (dot(ToReceiver, ToReceiver) > Radius * Radius)
      {
        continue;
      }
      DilationBorderSize = U.VsmDilationParams.y;
    }

    vec4 ShadowClip = Projection.WorldToShadowUV * vec4(WorldPosition, 1.0);
    if (ShadowClip.w <= 0.0)
    {
      continue;
    }
    vec3 ShadowUvz = ShadowClip.xyz / ShadowClip.w;
    if (any(lessThan(ShadowUvz, vec3(0.0))) || any(greaterThan(ShadowUvz, vec3(1.0))))
    {
      continue;
    }

    uint LevelTexels = uint(Projection.Meta.z);
    vec2 AddressFloat = ShadowUvz.xy * float(LevelTexels);
    uvec2 VirtualTexel = uvec2(clamp(AddressFloat, vec2(0.0), vec2(float(LevelTexels - 1u))));
    uvec2 Page = VirtualTexel >> VSM_LOG2_PAGE_SIZE;
    VsmMarkOnePage(Projection, Page, AddressFloat, VirtualTexel, bUseDilation, DilationBorderSize,
      DilationDither);
  }
}
