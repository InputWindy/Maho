
#ifdef GD_CLUSTERED_LIGHTS
#ifdef GD_FROXEL_LIGHT_GRID
// -- The froxel grid (`ClusteredLightGrid.h`, byte for byte) 
//
// Word layout of the ONE buffer the cull kernel owns:
//   * `[0, FroxelCount * 2)`            `(ListOffset, ListCount)` per froxel, written by the scatter;
//   * `[FroxelCount * 2, +FroxelCount * 32)`  `32` light indices per froxel, at `ListOffset`.
// `ListOffset` is a WORD index (the kernel publishes `(HeaderBytes >> 2) + Froxel * Stride`), never a byte
// address, so the consumer needs no `>> 2` and cannot disagree with the writer about units.
layout(set = 0, binding = 16) readonly buffer GDClusteredLightGrid { uint uGrid[]; };

// The compile-time grid shape (`KClusteredLightGridX/Y/Z`, `KClusteredLightMaxPerFroxel`).
const uint KGDGridX = 16u;
const uint KGDGridY = 9u;
const uint KGDGridZ = 24u;
const uint KGDGridStride = 32u;
const uint KGDGridHeaderWords = 2u;
const uint KGDGridFroxels = KGDGridX * KGDGridY * KGDGridZ;
const uint KGDGridListBase = KGDGridFroxels * KGDGridHeaderWords;
const uint KGDInvalidFroxel = 0xFFFFFFFFu;

// `ClusteredLightFroxelOfWorldPoint` on the GPU: the SAME clip.w / NDC / log-slice arithmetic, so the cell a
// pixel shades from is the cell the CPU twin reports for the same world point.
//
// `uEnv.uEnvMisc.zw` carry the grid's near / far (the CPU publishes exactly the pair
// `ClusteredLightSliceSpanOfSphere` was called with), and a non-positive near means "this frame published no
// range", which is the safe fallback trigger.
uint GDFroxelIndexFromWorld(vec3 WorldPos)
{
  const float Near = uEnv.uEnvMisc.z;
  const float Far  = uEnv.uEnvMisc.w;
  if (!(Near > 0.0) || !(Far > Near))
  {
    return KGDInvalidFroxel;
  }
  const vec4 Clip = pc.uViewProj * vec4(WorldPos, 1.0);
  const float ViewZ = Clip.w;
  if (!(ViewZ > 1.0e-5) || ViewZ > Far)
  {
    return KGDInvalidFroxel;
  }
  const vec2 Ndc = Clip.xy / ViewZ;
  const float U = clamp(Ndc.x * 0.5 + 0.5, 0.0, 0.99999994);
  const float V = clamp(Ndc.y * 0.5 + 0.5, 0.0, 0.99999994);
  const float T = log(clamp(ViewZ, Near, Far) / Near) / log(Far / Near);
  const uint Z = uint(clamp(floor(T * float(KGDGridZ)), 0.0, float(KGDGridZ - 1u)));
  const uint X = uint(U * float(KGDGridX));
  const uint Y = uint(V * float(KGDGridY));
  return (Z * KGDGridY + Y) * KGDGridX + X;
}

// The `(firstWord, count)` window of a froxel's compact list, or `false` when the cell is empty / unusable.
//
// The bounds test is what keeps a HALF-BUILT grid (the header table is filled with zeros at the start of the
// cull pass; the offsets are only published by the first assignment) from reading outside the list region:
// an empty cell has `Count == 0` and is simply skipped, exactly like the CPU's `ListCount == 0`.
bool GDFroxelLightRange(uint Froxel, out uint OutFirstWord, out uint OutCount)
{
  OutFirstWord = 0u;
  OutCount = 0u;
  if (Froxel >= KGDGridFroxels)
  {
    return false;
  }
  const uint HeaderBase = Froxel * KGDGridHeaderWords;
  const uint First = uGrid[HeaderBase + 0u];
  const uint Count = uGrid[HeaderBase + 1u];
  if (Count == 0u || Count > KGDGridStride)
  {
    return false;
  }
  if (First < KGDGridListBase || First + Count > KGDGridListBase + KGDGridFroxels * KGDGridStride)
  {
    return false;
  }
  OutFirstWord = First;
  OutCount = Count;
  return true;
}

// The light index one slot of the cell's compact list names. A separate accessor (instead of reading `uGrid`
// inline in the shading loop) is what lets the shading code be IDENTICAL on both variants: without
// `GD_FROXEL_LIGHT_GRID` the grid buffer is not declared at all, so the fallback below must not touch it.
uint GDFroxelLightIndex(uint FirstWord, uint Slot)
{
  return uGrid[FirstWord + Slot];
}
#else
// -- The NO-GRID variant (`GD_CLUSTERED_LIGHTS` without the wave-0 grid) 
bool GDFroxelLightRange(uint Froxel, out uint OutFirstWord, out uint OutCount)
{
  OutFirstWord = 0u;
  OutCount = 0u;
  return false;
}

uint GDFroxelIndexFromWorld(vec3 WorldPos)
{
  return 0xFFFFFFFFu;
}

uint GDFroxelLightIndex(uint FirstWord, uint Slot)
{
  return 0xFFFFFFFFu;
}
#endif
#endif

layout(location = 0) out vec4 oColor;

void main()
{
  // The material record is read FIRST because two pieces of the contract below depend on it before any
  // lighting arithmetic runs: the TWO-SIDED normal flip (immediately below) and the sRGB transfer the
  // hardware may already have applied (piece 3).
  const Material Mat = uMaterials[vMaterial];
  vec3 N = normalize(vNormal);
  // W2B.4b: THE REAL FRONT-FACE TEST. `gl_FrontFacing` answers "is this triangle wound CCW in screen
  // space", which a NEGATIVE-DETERMINANT instance transform flips: a mirrored object's genuine FRONT face
  // arrives as `!gl_FrontFacing`. Flipping `N` there -- the standard two-sided fix -- therefore inverted a
  // CORRECT normal for all 629 mirrored instances of the converted factory (control-room shells, mirrored
  // wall panels), which is why those surfaces read as black from the outside and shaded as if lit from
  // inside the wall. The vertex stage publishes the basis determinant's sign; inverting the test for a
  // mirrored instance is the whole fix, and it is a no-op for every unmirrored instance (the overwhelming
  // majority) because `vMirrorSign >= 0.0` selects `gl_FrontFacing` unchanged.
  const bool bRealFrontFacing = (vMirrorSign >= 0.0) ? gl_FrontFacing : !gl_FrontFacing;
#ifdef GD_LINEAR_OUTPUT
  // -- THE BACK-FACE NORMAL (Gap #1 / 1.2) --
  //
  // A fragment drawn from behind interpolates the FRONT face's normal, so `dot(N, L)` is negative, every
  // dependent term clamps to zero and a thin surface -- a leaf, a curtain, a chain-link fence -- renders as
  // an unlit silhouette against the sky. `N = -N` on `!gl_FrontFacing` is the standard answer (a thin
  // surface has two normals) and the linear-HDR path has ALWAYS applied it, so it stays unconditional
  // here: `FGPUDrivenMaterialDesc::bTwoSided` (flag bit 5) states the same intent explicitly, which is why
  // the pixels of every pre-existing material are byte-identical.
  if (!bRealFrontFacing)
  {
    N = -N;
  }
#else
  // The LEGACY `[0, 1]`-encoded path never flipped, which is exactly where a two-sided material went black
  // from behind. The flip is therefore GATED on the explicit flag here, so a single-sided material keeps
  // that path's historical pixel stream bit for bit.
  if (((Mat.Flags & 32u) != 0u) && !bRealFrontFacing)
  {
    N = -N;
  }
#endif
  const vec3 L = normalize(pc.uLightDir.xyz);
  const float NdotL = max(dot(N, L), 0.0);
  vec3 Albedo = vec3(1.0);
#ifdef GD_BINDLESS_MATERIALS
  if (Mat.AlbedoSlot != 0xFFFFFFFFu)
  {
    Albedo = texture(uAlbedo[nonuniformEXT(Mat.AlbedoSlot)], vUV).rgb;
  }
#endif
#ifdef GD_VERTEX_COLOR
  const vec3 VertexColor = clamp(vVertexColor.rgb, 0.0, 1.0);
#else
  const vec3 VertexColor = vec3(1.0);
#endif
  // ── THE SLOT-DRIVEN VERTEX TINT (Wave 2 / E3) ─────────────────────────────────────────────────
  //
  // `VertexColor` is whatever the mesh's `COLOR_0` stream holds, and before this gate the shading term
  // multiplied it into `BaseLinear` UNCONDITIONALLY. That is only correct when the slot's meaning really is
  // "an RGB vertex tint": a DCC pipeline that bakes `[Curvature, AO, UpMask, Ground]` into `COLOR_0` -- the
  // standard way to hand a shader its baked masks -- thereby dyed every surface with its own curvature, and
  // a crevice read as near-black albedo while a flat up-facing wall read as pure white.
  //
  // What a slot MEANS is the MATERIAL's declaration (`FGPUDrivenMaterialDesc::VertexTintSlot`), and the one
  // bit the shader can test is `KMaterialFlagIgnoreVertexColor` (bit 6), which the producer sets exactly
  // when the material binds NO tint slot. With it set the multiply is the identity, so the surface keeps
  // its authored albedo; with it clear the historical behaviour is preserved bit for bit, which is why every
  // pre-slot material (its default tint slot is `AuxSlot2`) renders exactly the pixels it always did.
  const vec3 EffectiveVertexColor = ((Mat.Flags & 64u) != 0u) ? vec3(1.0) : VertexColor;

#ifdef GD_LINEAR_OUTPUT
#ifdef GD_ENVIRONMENT
  // -- PHYSICAL LINEAR HDR: COOK-TORRANCE GGX + IBL + CSM + LOCAL LIGHTS + HEIGHT FOG (the 3A branch) 
  //
