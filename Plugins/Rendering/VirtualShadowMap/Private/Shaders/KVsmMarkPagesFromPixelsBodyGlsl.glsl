
// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Set 0 — the Wave 0 slot table, never a literal group base written out by hand:
//
//   binding  0 : `VsmPageMarkParams`          (uniform, 192 B — `mat4 + mat4 + vec4 + vec4 + vec4 + uvec4`)
//   binding  4 : `VsmSceneDepth`              (sampled slot 0: the primary view's Reverse-Z depth, carried
//                                              as `floatBitsToUint` bits — the mechanism's texture
//                                              contract, `IVirtualShadowMap.h:26` / `VsmShaders.h:14-18`)
//   binding 12 : `VsmMarkProjections`         (storage slot 0: the 176 B `FVsmLightProjectionGpu` records)
//   binding 13 : `VsmMarkPageRequestFlags`    (storage slot 1: the OUTPUT — one uint per page-table entry)
//   binding 14 : storage slot 2 — RESERVED for the page-FLAGS table the M4-B allocator owns. It is NOT
//                declared here, so it is statically unused and the descriptor stays unbound (the RHI's
//                deferred writer skips an unbound slot); the slot exists only so the M4 kernels share one
//                Set 0 shape. A kernel that wrote page flags from the marking pass would claim the
//                allocator's job, which is the one thing this pass must not do.
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// GENERATED, in this order: `Shaders/Blocks/VsmPageMarkParams.block` (std140, `binding 0`),
// `Shaders/Blocks/VsmMarkProjectionTable.block` (`readonly`, `binding 12`) and
// `Shaders/Blocks/VsmMarkRequestFlags.block` (`writeonly`, `binding 13`). `VsmGpuPageMarkerShaders.h`
// splices them at these three markers, exactly where the hand-written declarations used to sit, so the
// surface offsets the footprint arithmetic reads are the ones the CPU uploads by construction.
//@MAHO_UBO_BLOCK@

// The depth carrier has TWO legal formats and the host picks the VARIANT at run time from the live
// `IRenderKitService::GetSceneDepthFormat()` (`VsmGpuPageMarkerDesc::DepthFormat`), never from a build flag:
//   - `R32_UInt` holding `floatBitsToUint(ReverseZDepth)` -> `usampler2D` + `uintBitsToFloat` (the frozen
//     mechanism contract, `VsmShaders.h:14-18`);
//   - `D32_SFloat` (the engine's own `"Scene3DDepth"`, `RenderKitModule.cpp:132`) -> `sampler2D` and the
//     fetched `r` IS the device depth. A `D32_SFloat` view cannot be bound to a `usampler2D` (a descriptor
//     type mismatch, i.e. a validation error, not a wrong picture), and copying the depth into an
//     `R32_UInt` mirror every frame would be a whole extra pass for one bit-cast — so the sampler TYPE is
//     what has to differ, which is why the two variants exist at all.
#if VSM_MARK_DEPTH_SAMPLER_FLOAT
layout(set = 0, binding = 4) uniform sampler2D VsmSceneDepth;
#else
layout(set = 0, binding = 4) uniform usampler2D VsmSceneDepth;
#endif
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

/// @brief `VirtualShadowMapGetCubeFace` — a DIRECT port of
///        `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:324-333`.
///
/// The ordering (`>=` on the first axis, `>` on the second) is UE's, so the six faces of a point light are
/// numbered exactly as UE numbers them. It is used from BOTH sides of the face decision: the receiver's
/// face is `GetCubeFace(WorldPosition - LightPosition)` (UE passes `-ToLight` with `ToLight` pointing from
/// the receiver to the light, `VirtualShadowMapPageMarking.usf:703, 738` — the same direction), and a
/// record's own face is `GetCubeFace` of the record's light-view `z` axis (see `VsmMarkFaceOfRecord`).
int VsmMarkGetCubeFace(vec3 Dir)
{
  if (abs(Dir.x) >= abs(Dir.y) && abs(Dir.x) >= abs(Dir.z))
  {
    return Dir.x > 0.0 ? 0 : 1;
  }
  else if (abs(Dir.y) > abs(Dir.z))
  {
    return Dir.y > 0.0 ? 2 : 3;
  }
  return Dir.z > 0.0 ? 4 : 5;
}

/// @brief The cube face a projection record IS, read back out of its own matrix.
///
/// UE never needs this number: it addresses a face by offsetting the light's base id
/// (`VirtualShadowMapId += VirtualShadowMapGetCubeFace(-ToLight)`,
/// `VirtualShadowMapPageMarking.usf:736-739`), so the id alone answers "which face". Maho addresses every
/// view as its OWN record in a flat table (there is no `Id + Face`), so the face has to be read back from
/// the record, and the one place it is written down is its matrix: `WorldToShadowUV`'s `w` row is the
/// light-view `z` axis (a perspective face's `clip.w` is exactly the depth along the face axis —
/// `VsmMakeReverseZPerspective` sets `M(2,3) = 1`, `VirtualShadowMapModule.cpp:129-153`), and
/// `VsmMakeLightViewMatrix` puts that axis on the face direction.
///
/// Why the `w` row and not the `z` row: under Reverse-Z the `z` row's sign is NEGATIVE along the face axis
/// (`A = -Near / (Far - Near)`), so reading it would name the OPPOSITE face.
///
/// A record whose `w` row is degenerate (an orthographic clipmap level, whose `w` row is `(0,0,0,1)`) has
/// no face and never reaches this function: only `VSM_PROJ_FLAG_CUBE_FACE` records call it.
int VsmMarkFaceOfRecord(mat4 WorldToShadowUV)
{
  // GLSL `M[c][r]` is matrix element (column c, row r); the `w` ROW is therefore one component of each
  // column, exactly like `FMat4::At(c, 3)` in the C++ half.
  vec3 FaceAxis = vec3(WorldToShadowUV[0][3], WorldToShadowUV[1][3], WorldToShadowUV[2][3]);
  if (!(dot(FaceAxis, FaceAxis) > 0.0))
  {
    return -1;
  }
  return VsmMarkGetCubeFace(FaceAxis);
}

/// @brief `CalcLevelDimsTexels(MipLevel)` — the virtual texels along one edge of `MipLevel`.
///
/// `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:111-112` calls it twice per
/// marked page, and it is `VSM_VIRTUAL_MAX_RESOLUTION_XY >> MipLevel` (Maho's `VsmGetLevelDimsTexels`,
/// `VsmTypes.h`). It is read out of the record's `Meta.z` (the level dimension the module stored, which is
/// `KVsmVirtualMaxResolutionXY`) instead of restating the constant, so a record that ever carries a
/// different mip-0 dimension is honoured rather than silently overridden.
uint VsmMarkLevelDimsTexels(VsmProjection Projection, uint MipLevel)
{
  return max(Projection.Meta.z >> min(MipLevel, 31u), 1u);
}

/// @brief The REQUEST-FLAG index of one virtual page — `CalcPageOffset(Id, Mip, Page).GetResourceAddress()`.
///
/// `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:181-199` (the level
/// offset plus the in-level `y * PageDim + x`). The arithmetic is deliberately IDENTICAL to
/// `VsmLookupPage` in `KVsmSamplingGlsl` (`VsmShaders.h`), which is what makes "the page this kernel marks"
/// and "the entry the sampler reads" the same entry by construction rather than by agreement.
uint VsmMarkPageIndex(VsmProjection Projection, uint MipLevel, uvec2 Page)
{
  uint PageDim = max(VSM_LEVEL0_DIM_PAGES_XY >> MipLevel, 1u);
  uvec2 Clamped = min(Page, uvec2(PageDim - 1u));
  return Projection.Meta.x + VsmLevelPageTableOffset(MipLevel) + Clamped.y * PageDim + Clamped.x;
}

/// @brief `MarkPageAddress` — the ONLY write of this kernel
///        (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:70-74`).
///
/// UE relies on `checkStructuredBufferAccessSlow` (a debug-only guard, `:72`). A compute store past the end
/// of an SSBO is undefined behaviour, so the same check is kept as a REAL bound here, driven by the page
/// table size the caller declared (`VsmMarkMeta.x`): a stale projection record can then lose a page instead
/// of corrupting another resource's memory.
void VsmMarkPageAddress(uint PageIndex, uint Flags)
{
  if (PageIndex >= U.VsmMarkMeta.x)
  {
    return;
  }
  VsmMarkPageRequestFlags[PageIndex] = Flags;
}

/// @brief `VirtualShadowMapCalcPixelFootprintLocal`
///        (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:33-55`), the tail
///        of UE's footprint chain.
///
/// UE's sequence, term for term: the world radius of one primary-view pixel is carried through the LIGHT's
/// own projection together with the receiver's shadow clip `w` (`mul(float4(RadiusWorld, 0, ShadowUVz.w,
/// 1), ShadowViewToClipMatrix)`), and the resulting CLIP-space radius is converted to level-0 virtual
/// texels by `2 * VSM_VIRTUAL_MAX_RESOLUTION_XY` (`:50-52`).
///
/// It is the GLSL twin of `VsmCalcPixelFootprintLocal` (`VsmMath.h`) and the body of the sampler's helper
/// of the same name (`KVsmSamplingGlsl`). The sampler's copy cannot be included here: that snippet also
/// declares the page table at Set 0 storage slot 7 (binding 19), and this kernel's Set 0 has no such slot.
/// The two bodies are therefore kept textually identical so a reviewer can diff them line by line.
float VsmMarkPixelFootprintLocal(float RadiusWorld, mat4 ShadowViewToClip, float ShadowClipW)
{
  float ClipX = ShadowViewToClip[0][0] * RadiusWorld + ShadowViewToClip[2][0] * ShadowClipW
    + ShadowViewToClip[3][0];
  float ClipW = ShadowViewToClip[0][3] * RadiusWorld + ShadowViewToClip[2][3] * ShadowClipW
    + ShadowViewToClip[3][3];
  float SafeW = (abs(ClipW) > 1.0e-9) ? ClipW : 1.0e-9;
  return abs(ClipX / SafeW) * float(2u * VSM_VIRTUAL_MAX_RESOLUTION_XY);
}

/// @brief `MarkPage` (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:87-142`):
///        ONE world position -> the page it lands in at `MipLevel`, plus its two dilation candidates.
///
/// @param Projection The record of the ONE view this call marks (UE resolves it from the id by
///                   `GetVirtualShadowMapProjectionData`, `:89`).
/// @param MipLevel   `0` for a clipmap level (`:156`), the footprint mip for a local light (`:741`).
/// @param Border     The page-dilation border as a FRACTION OF ONE PAGE (`VsmDilation.x/.y`); `<= 0`
///                   disables dilation, which is UE's own gate (`:124-125`, "PageDilationBorderSize == 0
///                   implies PageDilationOffset.xy == 0").
/// @param Dither     One of the four diagonals, chosen per thread (`:606-612`).
void VsmMarkPage(VsmProjection Projection, uint MipLevel, vec3 WorldPosition, float Border, vec2 Dither)
{
  mat4 WorldToShadowUV = Projection.WorldToShadowUV;

  vec4 ShadowClip = WorldToShadowUV * vec4(WorldPosition, 1.0);
  if (!(ShadowClip.w > 0.0))
  {
    return;
  }
  vec3 ShadowUvz = ShadowClip.xyz / ShadowClip.w;

  // The Reverse-Z clip test, EXACTLY UE's asymmetry (`:101-107`): `xyz <= w` on the upper side but
  // `xyz >= (-w, -w, 0)` on the lower one — z is tested against 0, not against `-w`. Under Reverse-Z the
  // near plane is 1 and the far plane 0, so `z >= 0` is "not behind the shadow map's near plane", and a
  // symmetric `|z| <= w` would mark a page for a receiver that sits in front of the light's own near plane.
  // For an orthographic level `w` is 1, so the same expression is the uv box; for a perspective face `w`
  // is the view depth, where the box is already implicit in the face's own pyramid (UE's comment at
  // `:100`: the xy test is kept "for the moment", the caller's cone test is what actually bounds it).
  //
  // UNIT NOTE, recorded rather than "fixed": because the `xy <= w` half compares a [0,1] uv against the
  // view depth, it is scale dependent — UE's world is CENTIMETRIC, so it only drops receivers closer than
  // ~1 cm to a local light, while Maho's world is metric and the same test drops receivers within ~1 m
  // whose uv exceeds their own depth. It is kept VERBATIM (N15) because relaxing it changes UE's clip
  // predicate, which is a decision for the mechanism's owner, not a licence this kernel may take alone.
  bool bInClip = all(lessThanEqual(ShadowUvz, vec3(ShadowClip.w)))
    && all(greaterThanEqual(ShadowUvz, vec3(-ShadowClip.w, -ShadowClip.w, 0.0)));
  if (!bInClip)
  {
    return;
  }

  // `:108-109`: a page reached through PIXEL processing is not coarse, so it asks for the full geometry.
  // The same word for the main page and both dilation pages, which is what lets the stores be non-atomic.
  const uint Flags = VSM_PAGE_FLAG_ALLOCATED | VSM_PAGE_FLAG_DETAIL_GEOMETRY;

  uint LevelTexels = VsmMarkLevelDimsTexels(Projection, MipLevel);
  float MaxAddress = float(LevelTexels - 1u);
  vec2 AddressFloat = ShadowUvz.xy * float(LevelTexels);
  uvec2 VirtualTexel = uvec2(clamp(AddressFloat, vec2(0.0), vec2(MaxAddress)));
  uvec2 PageAddress = VirtualTexel >> VSM_LOG2_PAGE_SIZE;
  VsmMarkPageAddress(VsmMarkPageIndex(Projection, MipLevel, PageAddress), Flags);

  // ── Page dilation (`:124-141`) ────────────────────────────────────────────────────────────────
  //
  // Three properties of the expression below are load-bearing and each one has already been misread once:
  //   1. the border is added to the FLOAT PAGE address, never to a texel address and never rounded to
  //      whole pages — `0.05` means "the receiver sits in the outer 5 % of the page" (~6.4 texels of a
  //      128-texel page), so an interior receiver marks NOTHING extra;
  //   2. it is ONE diagonal (`PageDilationDither`, `:606-612`), not an 8-neighbour ring: "as long as
  //      there's at least a single pixel near the edge the adjacent one will get mapped";
  //   3. both signs are evaluated and each candidate is dropped when it truncates back onto the page that
  //      was already marked (`PageOffset2/3.GetPacked() != PageOffset.GetPacked()`, `:131, :137`) — which
  //      is also what makes a zero border a no-op.
  if (!(Border > 0.0))
  {
    return;
  }
  uint PageDim = max(VSM_LEVEL0_DIM_PAGES_XY >> MipLevel, 1u);
  float MaxPageAddress = float(PageDim - 1u);
  vec2 PageAddressFloat = AddressFloat / float(VSM_PAGE_SIZE);
  vec2 DilationOffset = Border * Dither;

  uvec2 PageAddress2 = uvec2(clamp(PageAddressFloat + DilationOffset, vec2(0.0), vec2(MaxPageAddress)));
  uvec2 PageAddress3 = uvec2(clamp(PageAddressFloat - DilationOffset, vec2(0.0), vec2(MaxPageAddress)));
  if (any(notEqual(PageAddress2, PageAddress)))
  {
    VsmMarkPageAddress(VsmMarkPageIndex(Projection, MipLevel, PageAddress2), Flags);
  }
  if (any(notEqual(PageAddress3, PageAddress)))
  {
    VsmMarkPageAddress(VsmMarkPageIndex(Projection, MipLevel, PageAddress3), Flags);
  }
}

/// @brief The body of `GeneratePageFlagsFromPixels`
///        (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:444-745`), minus the
///        optional depth carriers UE folds in as permutations.
///
/// What is NOT here, and why (each is a documented stage boundary, not an oversight):
///   - **the receiver mask** (`MarkPageReceiverMask`, `:76-85`, `:118-122`): the 8x8/4x4 bit mask is O1 in
///     the distillation and needs a `2 x pageTable` table; `FVsmGpuPageMarkerDesc` carries no such buffer.
///     Without it a marked page renders in full, which is UE's own behaviour with
///     `VirtualShadowMap.bEnableReceiverMasks == false`.
///   - **the DOF / first-person resolution bias** (`CalculateResolutionBiasFromDepthOfField`, `:425-438`;
///     `FirstPersonPixelRequestBias`, `:441-442`): both are additive level biases whose strength has no
///     carrier in the frozen config, and `DOFBiasStrength == 0` makes UE's own function return `0`
///     (`:427-437`). Their contribution is therefore exactly zero rather than approximated.
///   - **the water / translucency secondary depths** (`PERMUTATION_WATER_DEPTH` /
///     `PERMUTATION_TRANSLUCENCY_DEPTH`, `:510-587`): one world position per pixel in this stage; each extra
///     carrier is a separate depth texture the desc does not have.
///   - **the pruned light grid** (N9, `PruneLightGridCS`, `:328-384`): the projection table IS this stage's
///     light list, so the loop below walks every record. N9 turns "every record" into "the records this
///     pixel's grid cell saw"; it changes the iteration source, never the maths.
void main()
{
  // ── The sampling domain (N1): a FULL-SCREEN grid at 1/PixelStride density ─────────────────────
  //
  // `const uint2 PixelLocalPos = DispatchThreadId.xy * PixelStride;` plus the viewport rejection
  // (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:467-473`). Note it is the
  // GLOBAL thread id times the stride, never the id inside the group: a group covers
  // `8 * PixelStride` screen pixels, and with the default stride of 2 that is a 16x16 block.
  uvec2 Extent = uvec2(U.VsmScreenParams.xy);
  uvec2 Stride = max(U.VsmMarkMeta.zw, uvec2(1u));
  uvec2 Pixel = gl_GlobalInvocationID.xy * Stride;
  if (any(greaterThanEqual(Pixel, Extent)))
  {
    return;
  }

  // ── Depth -> world (N2), the three-stage inverse projection ──────────────────────────────────
  //
  // UE: `DeviceZ = LookupDeviceZ(PixelPos)` (`:492`), then `InitPositionData` (`:403-422`) builds
  // `SceneDepth = ConvertFromDeviceZ(DeviceZ)` (`Common.ush:1427-1443`),
  // `SvPosition = float4(PixelPos + 0.5, DeviceZ, 1)`, and
  // `TranslatedWorldPosition = SvPositionToTranslatedWorld(SvPosition)` (`Common.ush:1578-1583`), whose
  // last act is the homogeneous division. Maho's frozen desc carries `InvViewProj` instead of UE's
  // `View.SVPositionToTranslatedWorld`, so stages (b) and (c) are one matrix product with the pixel-centre
  // mapping folded in — `SvPosition`'s `+ 0.5` is the `+ 0.5` below, and a zero `w` is rejected exactly
  // where UE's divide would produce an infinity. The `y` sign is NOT flipped here: Maho's clip space
  // already is Vulkan's y-down NDC (`Math/IMath.h:504-548` mirrors `M(1,1)`), and the flip may happen
  // exactly ONCE, in the host's matrix — flipping again mirrors every shadow.
  //
  // The depth carrier is `R32_UInt` holding `floatBitsToUint(ReverseZDepth)` OR the engine's own
  // `D32_SFloat` (see the declaration at the head of this file): the two branches differ ONLY in how the
  // texel becomes a float. `0` is the far plane / a cleared texel in both formats, so the rejection below
  // is format independent.
#if VSM_MARK_DEPTH_SAMPLER_FLOAT
  float DeviceZ = texelFetch(VsmSceneDepth, ivec2(Pixel), 0).r;
#else
  float DeviceZ = uintBitsToFloat(texelFetch(VsmSceneDepth, ivec2(Pixel), 0).r);
#endif
  if (!(DeviceZ > 0.0))
  {
    return;
  }

  vec2 Ndc = ((vec2(Pixel) + 0.5) * U.VsmScreenParams.zw) * 2.0 - 1.0;
  vec4 WorldHomogeneous = U.VsmInvViewProj * vec4(Ndc, DeviceZ, 1.0);
  if (!(abs(WorldHomogeneous.w) > 1.0e-9))
  {
    return;
  }
  vec3 WorldPosition = WorldHomogeneous.xyz / WorldHomogeneous.w;

  // ── The world radius of ONE primary-view pixel at this receiver ───────────────────────────────
  //
  // UE's `RadiusWorld` (`VirtualShadowMapCalcPixelFootprintLocal`,
  // `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:38-46`), verbatim:
  //
  //   // Compute footprint by projecting the approximate size of a camera pixel at the given depth
  //   float2 RadiusXY = 1.0f / (View.ViewSizeAndInvSize.xy * View.ViewToClip._m00_m11);
  //   float RadiusScreen = min(RadiusXY.x, RadiusXY.y);
  //   float DepthScale = SceneDepth * View.ViewToClip[2][3] + View.ViewToClip[3][3];
  //
  //   float RadiusWorld = DepthScale * RadiusScreen;
  //
  // INDEX MAPPING. UE's `View.ViewToClip[i][j]` is HLSL row/column, and in UE's row-vector convention
  // `M[i][j]` means "coefficient of view component i in clip component j" — which is exactly what GLSL
  // `M[i][j]` means for a column-major `M` (`M[c][r]`, `Math/IMath.h:349-373`). The two notations are
  // therefore index-for-index identical, and `_m00_m11` is the `(m00, m11)` diagonal.
  //
  // Y SIGN — the one place Maho's projection differs from UE's. UE's `_m11` is `+1/tan(FovY/2)` in its
  // Y-up NDC, while `FMat4::Perspective` NEGATES it to reach Vulkan's Y-down NDC (`At(1, 1) = -Focal`,
  // `Math/IMath.h:542`). The reciprocal is taken of the diagonal's MAGNITUDE: feeding the signed value
  // through `min()` would make it pick the negative axis, which drives the footprint negative and then
  // `log2()` of a negative number — "local shadows vanish", not a sign to be absorbed downstream.
  vec2 ProjectionScale = abs(vec2(U.VsmViewToClip[0][0], U.VsmViewToClip[1][1]));
  vec2 RadiusXY = 1.0 / (U.VsmViewSizeAndInvSize.xy * ProjectionScale);
  float RadiusScreen = min(RadiusXY.x, RadiusXY.y);

  // `DepthScale` (`:44`) is this receiver's clip-space `w`. UE's view space is `+Z` FORWARD, so
  // `SceneDepth * ViewToClip[2][3] + ViewToClip[3][3]` is `clip.w` term for term — and `clip.w` IS the
  // positive view depth UE calls `SceneDepth`. The desc carries no `SceneDepth`, so the same `clip.w` is
  // solved out of the device depth and that very column, with `A = ViewToClip[2][2]`, `B = ViewToClip[3][2]`,
  // `C = ViewToClip[2][3]`, `D = ViewToClip[3][3]`:
  //
  //     DeviceZ = clip.z / clip.w = (A*z + B) / (C*z + D)   =>   clip.w = (C*B - A*D) / (DeviceZ*C - A)
  //
  // It is an algebraic identity, not an approximation: it holds for an ORTHOGRAPHIC projection too
  // (`C == 0` => `clip.w == D == 1`), so it needs no near / far planes and no projection-type branch. UE
  // solves the same equation with the pre-baked `InvDeviceZToWorldZTransform`
  // (`Engine/Shaders/Private/Common.ush:1427-1443`); Maho has no such uniform and derives it from the
  // matrix instead, which is where `ViewToClip` earns the second half of its keep.
  float DepthZCoefficient = U.VsmViewToClip[2][2];
  float DepthZConstant    = U.VsmViewToClip[3][2];
  float DepthWCoefficient = U.VsmViewToClip[2][3];
  float DepthWConstant    = U.VsmViewToClip[3][3];
  float DepthDenominator = DeviceZ * DepthWCoefficient - DepthZCoefficient;
  if (!(abs(DepthDenominator) > 1.0e-9))
  {
    // `clip.w` is unbounded exactly at the projection's vanishing depth: no finite world radius exists
    // there, and inventing one is the fallback this kernel must not have. `Record` already rejected a
    // singular depth column, so this is one pathological depth value, not a broken matrix.
    return;
  }
  float DepthScale = (DepthWCoefficient * DepthZConstant - DepthZCoefficient * DepthWConstant)
    / DepthDenominator;
  float RadiusWorld = DepthScale * RadiusScreen;

  // ── The dilation diagonal (`:606-612`) ───────────────────────────────────────────────────────
  //
  // `GroupIndex` is UE's `SV_GroupIndex`, i.e. the thread's index inside the 8x8 group, which GLSL spells
  // `gl_LocalInvocationIndex`. The 2x2 PIXEL group's parity (a `DispatchThreadId >> 1`) is a different
  // dither: neighbouring threads of ONE group must cover different corners, and only the group-local index
  // guarantees that.
  uint GroupIndex = gl_LocalInvocationIndex;
  vec2 DilationDither = vec2(((GroupIndex & 1u) != 0u) ? 1.0 : -1.0,
    ((GroupIndex & 2u) != 0u) ? 1.0 : -1.0);

  uint ProjectionCount = min(U.VsmMarkMeta.y, uint(VsmMarkProjections.length()));
  for (uint Index = 0u; Index < ProjectionCount; ++Index)
  {
    VsmProjection Projection = VsmMarkProjections[Index];
    uint MipLevel = 0u;
    float Border = U.VsmDilation.x;

    if ((Projection.Meta.w & VSM_PROJ_FLAG_CLIPMAP) != 0u)
    {
      // ── A directional clipmap level (`MarkPageClipmap`, `:144-158`) ────────────────────────────
      //
      // The level is chosen from the DISTANCE to the clipmap origin, never from a cascade plane:
      // `CalcAbsoluteClipmapLevel = log2(length(TranslatedWorldPosition - ClipmapWorldOriginOffset))`
      // (`VirtualShadowMapProjectionCommon.ush:15-21`), then
      // `floor(level + ResolutionLodBias + GlobalResolutionLodBias + ExtraBias)` — ONE floor over the
      // SUM (`:49-53`), so a `-0.6` and a `+0.6` bias cannot cancel into a different integer level.
      //
      // Maho rebases the ladder on the first level (`Radius(Level) = NearLevelRadius * 2^(Level -
      // FirstLevel)`, `VsmTypes.h` / `VsmCalcAbsoluteClipmapLevel`), which turns UE's `log2(distance)`
      // into `log2(distance / NearLevelRadius)`; the single floor is preserved because the rebasing is a
      // constant integer offset, not a second rounding. (The CPU reference `VsmGetBiasedClipmapLevel`
      // floors `log2` first and the sum afterwards; at the default biases of 0 the two forms agree
      // exactly, and this kernel follows UE's single-floor form because `:49-53` is the authority.)
      //
      // `MarkPageClipmap` then marks MIP 0 of `VirtualShadowMapId + ClipmapIndex` and drops the level when
      // `ClipmapIndex >= ClipmapLevelCountRemaining` (`:152-157`). Maho stores every clipmap level as its
      // own record (`Meta.x` = its own page-table base, `Params.z` = the RELATIVE level index the module
      // computed, `VirtualShadowMapModule.cpp:789-792`), so "this record is the level the receiver asked
      // for" is the whole of that resolution — and a level outside the ladder simply matches no record,
      // which is UE's rejection.
      float BaseRadius = Projection.LightParams.w;
      if (!(BaseRadius > 0.0))
      {
        continue;
      }
      float Distance = length(WorldPosition - Projection.LightParams.xyz);
      float BiasedLevel = log2(max(Distance, BaseRadius) / BaseRadius)
        + Projection.Params.x + Projection.Params.y;
      int Level = int(floor(BiasedLevel));
      if (float(Level) != Projection.Params.z)
      {
        continue;
      }
      MipLevel = 0u;
    }
    else
    {
      // ── A local light (`:673-743`) ─────────────────────────────────────────────────────────────
      //
      // `LengthSquared > Square(1 / InvRadius)` (`:696-701`): a receiver outside the lamp's reach is not
      // this lamp's business at all.
      vec3 ToReceiver = WorldPosition - Projection.LightParams.xyz;
      float LightRadius = Projection.LightParams.w;
      if (!(LightRadius > 0.0))
      {
        continue;
      }
      if (dot(ToReceiver, ToReceiver) > LightRadius * LightRadius)
      {
        continue;
      }
      Border = U.VsmDilation.y;

      // `VirtualShadowMapGetCubeFace(-ToLight)` (`:703, :736-739`): a point light owns six views and the
      // receiver belongs to exactly one of them. The second half of the comparison is what UE gets for
      // free from the id — see `VsmMarkFaceOfRecord`.
      if ((Projection.Meta.w & VSM_PROJ_FLAG_CUBE_FACE) != 0u)
      {
        float ToReceiverLength = length(ToReceiver);
        if (!(ToReceiverLength > 0.0))
        {
          continue;
        }
        int ReceiverFace = VsmMarkGetCubeFace(ToReceiver / ToReceiverLength);
        if (ReceiverFace != VsmMarkFaceOfRecord(Projection.WorldToShadowUV))
        {
          continue;
        }
      }

      // The footprint -> mip rule (`:55-63`, `VirtualShadowMapProjectionCommon.ush:33-55`, and
      // `GetMipLevelLocal` in `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:137-155`):
      // `floor(log2(Footprint) + ShadowMapResolutionLodBias + GlobalResolutionLodBias + ExtraBias)`,
      // clamped into `[0, VSM_MAX_MIP_LEVELS - 1]`. The floor is over the SUM (`:139-141`), and the clamp
      // is `max(floor(...), 0)` then `min(..., MAX-1)` — not a `clamp()` of a possibly negative value into
      // a uint, which would wrap for a footprint below one texel.
      //
      // `MipModeLocal` is 0 in Maho (no even/odd forcing): the frozen config has no mode field, and mode 0
      // is the unforced path through the same function.
      mat4 LocalWorldToShadowUV = Projection.WorldToShadowUV;
      float ShadowClipW = (LocalWorldToShadowUV * vec4(WorldPosition, 1.0)).w;
      float Footprint = VsmMarkPixelFootprintLocal(RadiusWorld, Projection.ShadowViewToClip, ShadowClipW);
      float MipLevelFloat = log2(Footprint) + Projection.Params.x + Projection.Params.y;
      uint BiasedMip = uint(max(floor(MipLevelFloat), 0.0));
      MipLevel = min(BiasedMip, VSM_MAX_MIP_LEVELS - 1u);
    }

    VsmMarkPage(Projection, MipLevel, WorldPosition, Border, DilationDither);
  }
}
