
// ── Maho SurfaceCache W3-2: the relight / shadow-mask uniform block ────────────────────────────────
// -- The `SurfaceCacheLighting` block: GENERATED, not hand-written --------------------------------
//
// The field list, the std140 offsets and the byte size live in ONE place,
// `Shaders/Blocks/SurfaceCacheLighting.block`; `maho_generate_ubo_layout`
// (cmake/MahoUboLayout.cmake) turns that into the GLSL declaration below AND the C++ constants
// `SurfaceCacheShaders.h` pins `FSurfaceCacheRelightUniforms` against with `offsetof`. There is no
// hand-written copy of this block left anywhere.
//
// The marker is exactly where the hand-written declaration used to be, and the position a block is
// declared at is load-bearing: `SubstituteUboBlockMarker` (SurfaceCacheShaders.h) substitutes the
// generated text HERE instead of letting an assembler append it somewhere convenient.
//
// `uLight` is a FROZEN instance name: both W3-2 kernels (`Relight`, `ShadowMask`) are written
// against `uLight.uSunDirection` etc., and the generator reproduces every GLSL member name verbatim
// (`glslprefix u` in the `.block`).
//@MAHO_UBO_BLOCK@

float SurfaceCacheCardHalfExtentU(SurfaceCacheCard Card) { return max(Card.WorldAxisXExtentX.w, 1.0e-5); }
float SurfaceCacheCardHalfExtentV(SurfaceCacheCard Card) { return max(Card.WorldAxisYExtentY.w, 1.0e-5); }

// The atlas uv of a card-plane (u, v) in [-1, 1]: the SAME address `SurfaceCacheCardAtlasUvBilinear`
// produces, but WITHOUT needing an object-local position. That is what makes a WORLD reprojection (a
// bounce tap) able to address a card directly, which is the whole point of the 1-bounce gather.
vec2 SurfaceCacheCardPlaneUv(SurfaceCacheCard Card, float U, float V, float AtlasSize)
{
  vec2  Local = clamp(vec2(U, V) * 0.5 + 0.5, vec2(0.0), vec2(1.0));
  float EdgeX = SurfaceCacheCardEdgeX(Card);
  float EdgeY = SurfaceCacheCardEdgeY(Card);
  float VirtualX = (EdgeX >= KSC_PHYSICAL_PAGE_SIZE - 0.5) ? KSC_VIRTUAL_PAGE_SIZE : EdgeX;
  float VirtualY = (EdgeY >= KSC_PHYSICAL_PAGE_SIZE - 0.5) ? KSC_VIRTUAL_PAGE_SIZE : EdgeY;
  vec2  Texel = Card.AtlasRect.xy + vec2(KSC_PAGE_BORDER_TEXELS)
              + Local * vec2(VirtualX - 1.0, VirtualY - 1.0);
  return Texel / max(AtlasSize, 1.0);
}

// The card-local depth of a WORLD offset from the card's world origin, in CARD UNITS.
//
// A rigid transform is exact; a non-uniformly scaled instance is the orthogonalized approximation
// `TLumenCardOBB::Transform` itself produces, i.e. the same error the projection already carries.
//
// The result is deliberately NOT clamped to `[0, 1]`. `0` / `1` are the card's back / front planes, so a
// point BEYOND the front plane has to read `> 1` for the depth gate (`|Depth - Stored| <= tolerance`) to
// reject it. Clamping it (the W3-2 first cut) made every point in FRONT of the surface compare equal to a
// front-plane texel, so the 1-bounce gather tapped the card's OWN previous radiance and lit every face with
// itself -- `P3.9`'s "the rotated sun produced exactly the analytic target" then failed by the whole bounce
// term, which is also exactly what a light leak through a card looks like.
float SurfaceCacheCardPlaneDepth(SurfaceCacheCard Card, vec3 WorldOffset)
{
  return dot(WorldOffset, Card.WorldAxisZ.xyz) / max(Card.CenterExtentZ.w, 1.0e-5) * 0.5 + 0.5;
}

// Reconstructs the WORLD position of one of a card tile's texels from its atlas address + stored depth.
vec3 SurfaceCacheCardTexelWorldPosition(SurfaceCacheCard Card, ivec2 Local, int EdgeX, int EdgeY,
  float StoredDepth)
{
  vec3  AxisX, AxisY, AxisZ;
  SurfaceCacheCardLocalBasis(Card.Meta.y, AxisX, AxisY, AxisZ);
  vec2  Uv01  = (vec2(Local) + vec2(0.5)) / vec2(float(max(EdgeX, 1)), float(max(EdgeY, 1)));
  vec2  Plane = Uv01 * 2.0 - 1.0;
  float LocalZ = (clamp(StoredDepth, 0.0, 1.0) * 2.0 - 1.0) * max(Card.CenterExtentZ.w, 1.0e-5);
  vec3  LocalPos = Card.CenterExtentZ.xyz
                 + AxisX * (Plane.x * SurfaceCacheCardHalfExtentU(Card))
                 + AxisY * (Plane.y * SurfaceCacheCardHalfExtentV(Card))
                 + AxisZ * LocalZ;
  return SurfaceCacheCardWorldPosition(Card, LocalPos);
}

// A deterministic cosine-weighted hemisphere direction. The radial strata are a fixed table (a closed form,
// never a random number), and the azimuth is rotated by the golden angle plus the per-texel rotation, so
// `N` taps with a per-frame rotation converge to the same integral with `1/N` the variance.
vec3 SurfaceCacheCosineHemisphereDirection(int Index, vec3 Normal, float Rotation)
{
  const float KRadial[9] = { 0.2357, 0.4082, 0.5270, 0.6236, 0.7071, 0.7817, 0.8500, 0.9129, 0.9718 };
  int   ClampedIndex = clamp(Index, 0, 8);
  float Angle = Rotation + float(ClampedIndex) * 2.39996323; // the golden angle
  float R     = KRadial[ClampedIndex];
  float Z     = sqrt(max(0.0, 1.0 - R * R));
  vec3  Helper = (abs(Normal.z) < 0.9) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
  vec3  Tangent = normalize(cross(Helper, Normal));
  vec3  Bitangent = cross(Normal, Tangent);
  return normalize(Tangent * (R * cos(Angle)) + Bitangent * (R * sin(Angle)) + Normal * Z);
}

// A deterministic per-texel rotation in [0, 2pi) (an interleaved-gradient hash of the texel + frame).
float SurfaceCacheTapRotation(ivec2 Texel, float Frame)
{
  float Noise = fract(52.9829189 * fract(0.06711056 * float(Texel.x) + 0.00583715 * float(Texel.y)
    + Frame * 0.6180339887));
  return Noise * 6.28318530718;
}

// ── The SDF clipmap sample (a wrap-aware trilinear fetch) ─────────────────────────────────────────
//
// Ported from UE 5.6 `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush:193-200`
// (`ComputeGlobalUV`): the torus is addressed modulo its resolution against the WRAP ANCHOR of the last
// whole-ring capture, and `fract` is applied TWICE because `fract(-1e-9)` can round to exactly `1.0` and
// would then read the FAR end of the torus instead of the near one (the VX-02 seam).
//
// It is the same arithmetic as `KVoxelSdfGlsl`'s `VoxelSdfSampleClipmapTrilinear`, deliberately INLINED
// here rather than concatenated: that snippet is not self-contained (it calls `saturate`, which it never
// defines, so a consumer that includes it without a shim fails to compile) and pulling in its whole
// ~12 KB would drag an undefined symbol into every surface-cache kernel for eight taps.
vec3 SurfaceCacheClipmapUv(vec3 WorldPos, vec3 WrapAnchor, float VoxelSize, ivec3 Resolution)
{
  vec3 Uv = (WorldPos - WrapAnchor) / max(VoxelSize, 1.0e-6) / vec3(Resolution);
  Uv = fract(Uv);
  Uv = fract(Uv);                                  // kills the `fract(-1e-9) == 1.0` case
  return clamp(Uv, vec3(0.0), vec3(0.99999994));   // never floor() up to Resolution
}

float SurfaceCacheSdfSampleClipmap(vec3 WorldPos, vec3 WrapAnchor, float VoxelSize, float MaxDistance,
  ivec3 Resolution)
{
  vec3  Local = SurfaceCacheClipmapUv(WorldPos, WrapAnchor, VoxelSize, Resolution) * vec3(Resolution);
  vec3  Base  = floor(Local);
  vec3  Frac  = Local - Base;
  ivec3 B     = ivec3(Base);
  float Accum = 0.0;
  for (int Z = 0; Z < 2; ++Z)
  for (int Y = 0; Y < 2; ++Y)
  for (int X = 0; X < 2; ++X)
  {
    ivec3 Offset  = ivec3(X, Y, Z);
    ivec3 Wrapped = (((B + Offset) % Resolution) + Resolution) % Resolution;
    float Weight  = ((X == 0) ? (1.0 - Frac.x) : Frac.x)
                  * ((Y == 0) ? (1.0 - Frac.y) : Frac.y)
                  * ((Z == 0) ? (1.0 - Frac.z) : Frac.z);
    Accum += Weight * texelFetch(uSdfClipmap, Wrapped, 0).r;
  }
  // The `R8_UNorm` field decodes as `(2n - 1) * MaxDistance`, exactly like VoxelSDF's own decode.
  return (Accum * 2.0 - 1.0) * MaxDistance;
}

// The SDF shadow test: a conservative sphere trace against the clipmap. A trace that runs out of steps or
// of distance is UNOCCLUDED -- a missing / stale clipmap degrades to "no shadow", never to "all shadow".
float SurfaceCacheSdfShadowFactor(vec3 Origin, vec3 Direction)
{
  float Travel = 0.0;
  float MaxDistance = max(uLight.uShadowParams.y, 1.0);
  int   Steps = int(max(uLight.uShadowParams.w, 1.0));
  float Scale = max(uLight.uShadowParams.z, 0.05);
  float Voxel = max(uLight.uSdf.w, 1.0e-3);
  ivec3 Res   = ivec3(max(int(uLight.uSdfParams.y), 1.0));
  for (int Step = 0; Step < Steps; ++Step)
  {
    if (Travel > MaxDistance) { break; }
    vec3  Position = Origin + Direction * Travel;
    float Distance = SurfaceCacheSdfSampleClipmap(Position, uLight.uSdf.xyz, uLight.uSdf.w,
      uLight.uSdfParams.x, Res);
    if (Distance < Voxel * 0.05) { return 0.0; }
    Travel += max(abs(Distance) * Scale, Voxel * 0.5);
  }
  return 1.0;
}

// The optional shadow map: one depth compare with the UE-style heightfield bias folded into the ray start.
float SurfaceCacheShadowMapFactor(vec3 Origin, vec3 Direction)
{
  if (uLight.uExtra.z <= 0.0) { return 1.0; }
  // `uWorldToShadow` is a MEMBER of the `SurfaceCacheLighting` block (which is declared with the instance
  // name `uLight`), so it has to be reached through that instance. A bare `uWorldToShadow` is not in global
  // scope and fails to compile -- it did, which is how this comment came to exist.
  vec4 Clip = uLight.uWorldToShadow * vec4(Origin, 1.0);
  if (abs(Clip.w) < 1.0e-6) { return 1.0; }
  vec3 Uv = Clip.xyz / Clip.w;
  if (Uv.x < 0.0 || Uv.y < 0.0 || Uv.x > 1.0 || Uv.y > 1.0) { return 1.0; }
  float Stored = texture(uShadowMap, Uv.xy).r;
  return (Uv.z <= Stored) ? 1.0 : 0.0;
}

float SurfaceCacheTraceShadow(vec3 Origin, vec3 Direction)
{
  if (uLight.uShadowParams.x <= 0.0) { return 1.0; }
  return (uLight.uSdfParams.z > 0.0) ? SurfaceCacheSdfShadowFactor(Origin, Direction)
                                     : SurfaceCacheShadowMapFactor(Origin, Direction);
}
