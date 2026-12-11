
// ── Maho SurfaceCache: 6-face mesh cards + depth anti-leak gate + normal^4 blending ───────────────
const int KSC_DIRECTION_COUNT = 6;
const float KSC_NORMAL_POWER  = 4.0;

// ── SC-01: the record is SEVEN 16-byte rows (112 B) and carries the card's WORLD basis ────────────
// Direct light and the sky dome are world-space quantities, so an object rotated 90 degrees about Z
// must light its +X face with the world +X direction, not with whatever the object's local +X happens
// to be. The first half of the record stays object-local (that is the space a consumer already has and
// the space the capture was rasterized in); the world rows are the only addition.
struct SurfaceCacheCard
{
  vec4  CenterExtentZ;     // xyz = card centre in OBJECT-LOCAL space, w = Z half extent (thickness)
  vec4  WorldAxisXExtentX; // xyz = card +u axis in WORLD space (unit),  w = X half extent (local)
  vec4  WorldAxisYExtentY; // xyz = card +v axis in WORLD space (unit),  w = Y half extent (local)
  vec4  WorldAxisZ;        // xyz = card outward normal in WORLD space (unit), w unused
  vec4  WorldOrigin;       // xyz = card centre in WORLD space, w unused
  vec4  AtlasRect;         // xy  = atlas texel origin, z = rect edge in texels, w unused
  uvec4 Meta;              // x = resolution, y = direction, z = object id, w = flags
};

layout(std430, binding = 12) readonly buffer SurfaceCacheCards { SurfaceCacheCard uSurfaceCacheCards[]; };

// `ESurfaceCacheCardFlags`, verbatim.
const uint KSC_FLAG_VALID          = 1u;
const uint KSC_FLAG_UPLOADED       = 2u;
const uint KSC_FLAG_AXIS_X_FLIPPED = 4u;

bool SurfaceCacheCardValid(SurfaceCacheCard Card) { return (Card.Meta.w & KSC_FLAG_VALID) != 0u; }
bool SurfaceCacheCardUploaded(SurfaceCacheCard Card) { return (Card.Meta.w & KSC_FLAG_UPLOADED) != 0u; }
bool SurfaceCacheCardAxisXFlipped(SurfaceCacheCard Card)
{
  return (Card.Meta.w & KSC_FLAG_AXIS_X_FLIPPED) != 0u;
}

// The canonical OBJECT-LOCAL basis of one of the six directions -- the GLSL mirror of
// `GetCardDirectionBasis`. The object-local basis is NOT stored in the record (it is a pure function of
// the direction nibble): the world basis is what varies per instance, the local one cannot.
void SurfaceCacheCardLocalBasis(uint Direction, out vec3 AxisX, out vec3 AxisY, out vec3 AxisZ)
{
  if (Direction == 0u)      { AxisX = vec3( 0.0, 0.0, -1.0); AxisY = vec3(0.0, 1.0, 0.0); AxisZ = vec3( 1.0, 0.0, 0.0); }
  else if (Direction == 1u) { AxisX = vec3( 0.0, 0.0,  1.0); AxisY = vec3(0.0, 1.0, 0.0); AxisZ = vec3(-1.0, 0.0, 0.0); }
  else if (Direction == 2u) { AxisX = vec3( 1.0, 0.0,  0.0); AxisY = vec3(0.0, 0.0, -1.0); AxisZ = vec3( 0.0, 1.0, 0.0); }
  else if (Direction == 3u) { AxisX = vec3( 1.0, 0.0,  0.0); AxisY = vec3(0.0, 0.0,  1.0); AxisZ = vec3( 0.0,-1.0, 0.0); }
  else if (Direction == 4u) { AxisX = vec3( 1.0, 0.0,  0.0); AxisY = vec3(0.0, 1.0, 0.0); AxisZ = vec3( 0.0, 0.0, 1.0); }
  else                      { AxisX = vec3(-1.0, 0.0,  0.0); AxisY = vec3(0.0, 1.0, 0.0); AxisZ = vec3( 0.0, 0.0,-1.0); }
}

// Object-local vector -> WORLD vector, through the card's orthonormalized world basis.
// The local vector is first expressed in the canonical card basis, then rebuilt on the world basis; the
// X component is negated when the instance is mirrored (`bAxisXFlipped`), which is the exact
// compensation that keeps a mirrored object's lighting identical to the unmirrored one.
vec3 SurfaceCacheCardWorldVector(SurfaceCacheCard Card, vec3 LocalVector)
{
  vec3  AxisX, AxisY, AxisZ;
  SurfaceCacheCardLocalBasis(Card.Meta.y, AxisX, AxisY, AxisZ);
  float Flip      = SurfaceCacheCardAxisXFlipped(Card) ? -1.0 : 1.0;
  vec3  CardSpace = vec3(Flip * dot(LocalVector, AxisX), dot(LocalVector, AxisY),
                         dot(LocalVector, AxisZ));
  return CardSpace.x * Card.WorldAxisXExtentX.xyz + CardSpace.y * Card.WorldAxisYExtentY.xyz
       + CardSpace.z * Card.WorldAxisZ.xyz;
}

// The card's outward normal in WORLD space.
vec3 SurfaceCacheCardNormal(SurfaceCacheCard Card) { return normalize(Card.WorldAxisZ.xyz); }

// An object-local normal mapped to WORLD space (unit). This is the only normal a lighting term may use.
vec3 SurfaceCacheCardWorldNormal(SurfaceCacheCard Card, vec3 LocalNormal)
{
  vec3  World = SurfaceCacheCardWorldVector(Card, normalize(LocalNormal));
  float LenSq = dot(World, World);
  return (LenSq > 1.0e-12) ? World * inversesqrt(LenSq) : SurfaceCacheCardNormal(Card);
}

// The card-centre-relative object-local offset mapped to WORLD space (the card's world OBB frame).
vec3 SurfaceCacheCardWorldPosition(SurfaceCacheCard Card, vec3 LocalPos)
{
  return Card.WorldOrigin.xyz + SurfaceCacheCardWorldVector(Card, LocalPos - Card.CenterExtentZ.xyz);
}

// Object-local position -> card-local linear depth in [0, 1] (0 = innermost, 1 = front-most).
float SurfaceCacheCardLocalDepth(SurfaceCacheCard Card, vec3 LocalPos)
{
  vec3  AxisX, AxisY, AxisZ;
  SurfaceCacheCardLocalBasis(Card.Meta.y, AxisX, AxisY, AxisZ);
  vec3  Offset = LocalPos - Card.CenterExtentZ.xyz;
  float Along  = dot(Offset, AxisZ) / max(Card.CenterExtentZ.w, 1.0e-6);
  return clamp(Along * 0.5 + 0.5, 0.0, 1.0);
}

// Object-local position -> the atlas uv of the texel the card projection lands on.
// The +0.5 / +0.5 is NOT a fudge: it addresses the texel CENTRE, so a bilinear tap weighs exactly one
// texel and a card can never bleed into its atlas neighbour.
vec2 SurfaceCacheCardAtlasUv(SurfaceCacheCard Card, vec3 LocalPos, float AtlasSize)
{
  vec3  AxisX, AxisY, AxisZ;
  SurfaceCacheCardLocalBasis(Card.Meta.y, AxisX, AxisY, AxisZ);
  vec3  Offset = LocalPos - Card.CenterExtentZ.xyz;
  float U = dot(Offset, AxisX) / max(Card.WorldAxisXExtentX.w, 1.0e-6);
  float V = dot(Offset, AxisY) / max(Card.WorldAxisYExtentY.w, 1.0e-6);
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

// The six-face blend: weight each card by pow(dot(WorldN, CardWorldNormal), 4), reject a card whose
// depth disagrees, and return the normalized radiance (zero when nothing survives -- "no light, not a
// guess"). BOTH normals are mapped to world space through the card's own world basis, so a mirrored card
// and its unmirrored twin contribute the same weight.
vec3 SurfaceCacheBlendRadiance(sampler2D RadianceAtlas, sampler2D DepthAtlas, vec3 LocalPos,
  vec3 LocalNormal, int ObjectId, int CardCount, float AtlasSize, float DepthTolerance,
  out float OutWeight, out int OutCards)
{
  OutWeight = 0.0;
  OutCards  = 0;
  vec3 Accum = vec3(0.0);
  for (int Index = 0; Index < CardCount; ++Index)
  {
    SurfaceCacheCard Card = uSurfaceCacheCards[Index];
    if (!SurfaceCacheCardValid(Card) || !SurfaceCacheCardUploaded(Card)) { continue; }
    if (int(Card.Meta.z) != ObjectId) { continue; }
    vec3  WorldN = SurfaceCacheCardWorldNormal(Card, LocalNormal);
    float Weight = pow(max(dot(WorldN, SurfaceCacheCardNormal(Card)), 0.0), KSC_NORMAL_POWER);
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// SC-06: the per-object `CardLookup[6]` record + the O(6) sampler
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Ported from UE 5.6: `Engine/Shaders/Private/Lumen/LumenCardCommon.ush:199-248` (`FLumenMeshCardsData`).
// UE stores the record in its own SSBO and fetches it by `MeshCardsId`; Maho passes the record BY VALUE
// instead, so this snippet declares NO new descriptor binding. That is deliberate: a consumer that only
// uses `SurfaceCacheBlendRadiance` (every pre-SC-06 kernel) links against exactly the same Set 0 layout
// it always did, and a consumer that wants the O(6) path declares the buffer at whatever slot its own
// binding registry gave it.
//
// Layout is byte-identical to `FSurfaceCacheMeshCardsGpu` (five 16-byte rows, 80 bytes).

struct SurfaceCacheMeshCards
{
  vec4  WorldBoundsCenter; // xyz = object world AABB centre, w = bounding sphere radius
  vec4  WorldBoundsExtent; // xyz = object world AABB half extent, w unused
  uvec4 Meta;              // x = object id, y = card count, z = first card slot, w = flags
  uvec4 CardLookup0;       // directions 0..3, each (first | count << 16)
  uvec4 CardLookup1;       // directions 4..5 in xy, zw reserved
};

const uint KSC_MESH_CARDS_FLAG_VALID      = 1u;
const uint KSC_MESH_CARDS_FLAG_TWO_SIDED  = 2u;
const uint KSC_MESH_CARDS_DIRECTION_SHIFT = 8u;
const uint KSC_CARD_LOOKUP_FIRST_MASK     = 0xFFFFu;
const uint KSC_CARD_LOOKUP_COUNT_SHIFT    = 16u;
const uint KSC_CARD_LOOKUP_COUNT_MASK     = 0xFFu;

bool SurfaceCacheMeshCardsValid(SurfaceCacheMeshCards M)
{
  return (M.Meta.w & KSC_MESH_CARDS_FLAG_VALID) != 0u;
}

bool SurfaceCacheMeshCardsTwoSided(SurfaceCacheMeshCards M)
{
  return (M.Meta.w & KSC_MESH_CARDS_FLAG_TWO_SIDED) != 0u;
}

// The packed (first, count) run of one direction. `0` when that direction has no card at all.
uint SurfaceCacheCardLookup(SurfaceCacheMeshCards M, int Direction)
{
  if (Direction == 0) { return M.CardLookup0.x; }
  if (Direction == 1) { return M.CardLookup0.y; }
  if (Direction == 2) { return M.CardLookup0.z; }
  if (Direction == 3) { return M.CardLookup0.w; }
  if (Direction == 4) { return M.CardLookup1.x; }
  if (Direction == 5) { return M.CardLookup1.y; }
  return 0u;
}

uint SurfaceCacheCardLookupFirst(uint Lookup) { return Lookup & KSC_CARD_LOOKUP_FIRST_MASK; }
uint SurfaceCacheCardLookupCount(uint Lookup) { return (Lookup >> KSC_CARD_LOOKUP_COUNT_SHIFT) & KSC_CARD_LOOKUP_COUNT_MASK; }

bool SurfaceCacheMeshCardsHasDirection(SurfaceCacheMeshCards M, int Direction)
{
  if (Direction < 0 || Direction >= KSC_DIRECTION_COUNT) { return false; }
  return (M.Meta.w & (1u << (KSC_MESH_CARDS_DIRECTION_SHIFT + uint(Direction)))) != 0u;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// SC-09: the 127/128 page rule, the bilinear address, the cone mip and the 16-bit depth gate
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Ported from UE 5.6 `Engine/Source/Runtime/Renderer/Private/Lumen/Lumen.h:38-47`
// (`PhysicalPageSize = 128`, `VirtualPageSize = 127` // 0.5 texel border around page).
//
// `SurfaceCacheCardAtlasUv` (above) is the NEAREST address: `floor(local * edge) + rect.xy + 0.5`. It is
// still exactly right for a `texelFetch`/`NearestClamp` consumer, and it stays because every pre-SC-09
// kernel uses it. The BILINEAR address below maps the card's `[0,1]` coordinate onto the tile's VIRTUAL
// square (`[0.5, VirtualEdge - 0.5]` texel centres), which is what lets the sampler be `LinearClamp`
// without a filter footprint ever crossing into a neighbouring card.

const float KSC_PHYSICAL_PAGE_SIZE = 128.0;
const float KSC_VIRTUAL_PAGE_SIZE  = 127.0;
const float KSC_PAGE_BORDER_TEXELS = 0.5;

// The two tile edges of a card, from the record's `AtlasRect` row: `z` = X edge, `w` = Y edge. A record
// written before SC-09 left `w == 0`, so it degrades to a square tile instead of a zero-sized one.
float SurfaceCacheCardEdgeX(SurfaceCacheCard Card) { return max(Card.AtlasRect.z, 1.0); }
float SurfaceCacheCardEdgeY(SurfaceCacheCard Card)
{
  return (Card.AtlasRect.w > KSC_PAGE_BORDER_TEXELS) ? Card.AtlasRect.w : SurfaceCacheCardEdgeX(Card);
}

// The continuous atlas uv of a card's card-local (u, v) in [-1, 1], sampled with LinearClamp.
vec2 SurfaceCacheCardAtlasUvBilinear(SurfaceCacheCard Card, vec3 LocalPos, float AtlasSize)
{
  vec3  AxisX, AxisY, AxisZ;
  SurfaceCacheCardLocalBasis(Card.Meta.y, AxisX, AxisY, AxisZ);
  vec3  Offset = LocalPos - Card.CenterExtentZ.xyz;
  float U = dot(Offset, AxisX) / max(Card.WorldAxisXExtentX.w, 1.0e-6);
  float V = dot(Offset, AxisY) / max(Card.WorldAxisYExtentY.w, 1.0e-6);
  vec2  Local = clamp(vec2(U, V) * 0.5 + 0.5, vec2(0.0), vec2(1.0));

  float EdgeX = SurfaceCacheCardEdgeX(Card);
  float EdgeY = SurfaceCacheCardEdgeY(Card);
  // A tile that fills a whole physical page keeps the 0.5-texel border; a sub-allocated tile is
  // surrounded by real neighbour texels inside its own page and therefore uses its own full edge.
  float VirtualX = (EdgeX >= KSC_PHYSICAL_PAGE_SIZE - 0.5) ? KSC_VIRTUAL_PAGE_SIZE : EdgeX;
  float VirtualY = (EdgeY >= KSC_PHYSICAL_PAGE_SIZE - 0.5) ? KSC_VIRTUAL_PAGE_SIZE : EdgeY;

  vec2 Texel = Card.AtlasRect.xy + vec2(KSC_PAGE_BORDER_TEXELS)
             + Local * vec2(VirtualX - 1.0, VirtualY - 1.0);
  return Texel / max(AtlasSize, 1.0);
}

// SC-09: the mip a cone needs (UE `LumenRadianceCacheInterpolation.ush:386-387`).
float SurfaceCacheConeMipLevel(float CosHalfAngle, float Resolution, float MaxMip)
{
  float SolidSpan = sqrt(max(0.0, 1.0 - clamp(CosHalfAngle, -1.0, 1.0)));
  float NumTexels = SolidSpan * max(Resolution, 1.0);
  return clamp(log2(max(NumTexels, 1.0)), 0.0, max(MaxMip, 0.0));
}

// SC-08: the 16-bit depth gate. `1.0` is the FAR sentinel = "no surface covers this texel" (UE clears
// the depth atlas to `1.0`), so an empty texel is rejected BEFORE the tolerance test -- with the 8-bit
// encoding (`0` = empty = the NEAR end) an empty texel used to pass the gate and contribute a weight of
// zero brightness, which is the dark fringe this fixes.
bool SurfaceCacheDepthGate16(float LocalDepth, float StoredDepth, float Tolerance)
{
  if (StoredDepth >= 1.0) { return false; }
  return abs(LocalDepth - StoredDepth) < max(Tolerance, 0.0);
}

// SC-08: the `LumenCardBasePass.ush:148-152` decode side of the capture encoding.
vec3 SurfaceCacheDecodeSqrtAlbedo(vec3 Encoded) { return Encoded * Encoded; }

// Two stored channels -> a unit card-space normal; `Sign` is +1 for a front-facing card.
vec3 SurfaceCacheDecodeTwoChannelNormal(vec2 Encoded, float Sign)
{
  vec2  XY    = Encoded * 2.0 - 1.0;
  float LenSq = dot(XY, XY);
  XY          = (LenSq > 1.0) ? XY * inversesqrt(LenSq) : XY;
  return vec3(XY, Sign * sqrt(max(0.0, 1.0 - dot(XY, XY))));
}

// The O(6) six-face blend: ONE record read per shaded point instead of a scan of the whole card table.
// Identical output to `SurfaceCacheBlendRadiance` for the same inputs (same normal^4 weight, same depth
// gate, same normalization) -- only the ITERATION changed, which is what makes it a safe drop-in.
vec3 SurfaceCacheBlendRadianceForObject(SurfaceCacheMeshCards MeshCards, sampler2D RadianceAtlas,
  sampler2D DepthAtlas, vec3 LocalPos, vec3 LocalNormal, float AtlasSize, float DepthTolerance,
  out float OutWeight, out int OutCards)
{
  OutWeight = 0.0;
  OutCards  = 0;
  vec3 Accum = vec3(0.0);
  if (!SurfaceCacheMeshCardsValid(MeshCards)) { return vec3(0.0); }

  uint CardOffset = MeshCards.Meta.z;
  int  NumCards   = int(MeshCards.Meta.y);
  for (int Direction = 0; Direction < KSC_DIRECTION_COUNT; ++Direction)
  {
    uint Lookup = SurfaceCacheCardLookup(MeshCards, Direction);
    uint First  = SurfaceCacheCardLookupFirst(Lookup);
    uint Count  = SurfaceCacheCardLookupCount(Lookup);
    for (uint Entry = 0u; Entry < Count; ++Entry)
    {
      uint LocalIndex = First + Entry;
      if (int(LocalIndex) >= NumCards) { break; }
      SurfaceCacheCard Card = uSurfaceCacheCards[CardOffset + LocalIndex];
      if (!SurfaceCacheCardValid(Card) || !SurfaceCacheCardUploaded(Card)) { continue; }
      vec3  WorldN = SurfaceCacheCardWorldNormal(Card, LocalNormal);
      float Weight = pow(max(dot(WorldN, SurfaceCacheCardNormal(Card)), 0.0), KSC_NORMAL_POWER);
      if (Weight <= 0.0) { continue; }
      vec2  Uv         = SurfaceCacheCardAtlasUvBilinear(Card, LocalPos, AtlasSize);
      float LocalDepth = SurfaceCacheCardLocalDepth(Card, LocalPos);
      float Stored     = texture(DepthAtlas, Uv).r;
      if (!SurfaceCacheDepthGate16(LocalDepth, Stored, DepthTolerance)) { continue; }
      Accum     += Weight * texture(RadianceAtlas, Uv).rgb;
      OutWeight += Weight;
      ++OutCards;
    }
  }
  return (OutWeight > 0.0) ? (Accum / OutWeight) : vec3(0.0);
}
