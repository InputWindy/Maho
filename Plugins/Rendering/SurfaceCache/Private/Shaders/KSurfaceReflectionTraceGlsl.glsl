
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uSceneDepth;
layout(set = 0, binding = 5) uniform sampler2D uNormalRoughness;
layout(set = 0, binding = 6) uniform sampler2D uSceneColor;

// The per-tile classification SSBO (Set 0 binding 12, `writeonly`) is GENERATED:
// `Private/Shaders/Blocks/SurfaceReflectionTiles.block` is its only source of truth, and the marker
// below sits at the EXACT position its hand-written
// `layout(std430, binding = 12) writeonly buffer SurfaceReflectionTiles { uint uTileData[]; };` used to
// occupy. `SubstituteStorageBlockMarker` (`SurfaceCacheShaders.h`) splices it before the source is
// assembled.
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 20, rgba16f) uniform writeonly image2D uReflectionColor;
layout(set = 0, binding = 21, rgba16f) uniform writeonly image2D uReflectionHit;

shared float SharedRoughness[64];
shared float SharedTileType;
shared float SharedTileAverage;

// The screen-space march (`TraceScreenSpaceReflection`'s GLSL twin). Returns `.rgb` = the hit colour,
// `.a` = the confidence (`0` = no hit).
vec4 ReflectionTrace(vec3 WorldPosition, vec3 Direction, float Roughness, out float OutDistance)
{
  OutDistance = 0.0;
  vec2  Extent      = max(uReflect.uViewport.xy, vec2(1.0));
  int   Steps       = int(max(uReflect.uCameraForward.w, 1.0));
  float StrideScale = max(uReflect.uCameraUp.w, 1.01);
  float Thickness   = max(uReflect.uCameraRight.w, 0.01);
  float MaxDistance = max(uReflect.uCameraPosition.w, 0.1);

  float Travel = 0.05;
  float Stride = 0.05;
  bool  bPreviousInFront = false; // a reflection ray always LEAVES the surface (the crossing rule)
  for (int Step = 0; Step < Steps; ++Step)
  {
    if (!(Travel < MaxDistance)) { break; }
    vec3  Sample = WorldPosition + Direction * Travel;
    vec2  Uv;
    float RayDepth;
    if (!ReflectionWorldToUv(Sample, Uv, RayDepth)) { break; }
    if (Uv.x < 0.0 || Uv.y < 0.0 || Uv.x >= 1.0 || Uv.y >= 1.0) { break; }
    ivec2 Pixel   = ivec2(min(Uv * Extent, Extent - vec2(1.0)));
    float Surface = ReflectionDeviceZToLinearDepth(texelFetch(uSceneDepth, Pixel, 0).r);
    float Thick   = max(0.02, Stride * Thickness);
    bool  bBehind = (Surface > 0.0) && (RayDepth > Surface + Thick);
    if (bBehind && bPreviousInFront)
    {
      float StepFade = 1.0 - float(Step) / float(max(Steps, 1));
      OutDistance    = Travel;
      return vec4(texelFetch(uSceneColor, Pixel, 0).rgb,
        clamp(StepFade * ReflectionTraceWeight(Roughness), 0.0, 1.0));
    }
    bPreviousInFront = !bBehind;
    Travel += Stride;
    Stride *= StrideScale;
  }
  return vec4(0.0);
}

void main()
{
  uvec2 Pixel  = gl_WorkGroupID.xy * uvec2(8u) + gl_LocalInvocationID.xy;
  uint  Slot   = gl_LocalInvocationID.y * 8u + gl_LocalInvocationID.x;
  vec2  Extent = max(uReflect.uViewport.xy, vec2(1.0));
  bool  bInside = (float(Pixel.x) < Extent.x && float(Pixel.y) < Extent.y);
  vec4  Material = bInside ? texelFetch(uNormalRoughness, ivec2(Pixel), 0)
                           : vec4(0.0, 1.0, 0.0, 1.0);

  // `-1` marks "outside the view", so an edge tile's average is over its REAL pixels only.
  SharedRoughness[Slot] = bInside ? Material.a : -1.0;
  barrier();

  if (Slot == 0u)
  {
    float Sum   = 0.0;
    float Count = 0.0;
    for (uint Index = 0u; Index < 64u; ++Index)
    {
      float Value = SharedRoughness[Index];
      if (Value >= 0.0) { Sum += Value; Count += 1.0; }
    }
    float Average = (Count > 0.0) ? (Sum / Count) : 0.0;
    float Type    = (Average <= uReflect.uTiles.x) ? 0.0
                  : ((Average > uReflect.uTiles.y) ? 2.0 : 1.0);
    SharedTileAverage = Average;
    SharedTileType    = Type;
    uint TileIndex = gl_WorkGroupID.y * uint(max(uReflect.uViewport.z, 1.0)) + gl_WorkGroupID.x;
    // type (b0..1) | smooth pixels (b8..15) | rough pixels (b16..23): the readback's packed word.
    uTileData[TileIndex] = uint(Type);
  }
  barrier();

  if (!bInside) { return; }

  vec3  N          = normalize(Material.xyz);
  float Roughness  = Material.a;
  float Depth      = ReflectionDeviceZToLinearDepth(texelFetch(uSceneDepth, ivec2(Pixel), 0).r);
  // A SKY pixel has no surface at all: `World - eye` would be the zero vector and every `normalize` below
  // would produce a NaN that the temporal filter then smears over the whole frame. Write the sky radiance
  // in the view direction and stop, exactly like the CPU reference's early-out.
  if (!(Depth > 0.0))
  {
    vec3 Sky = ReflectionSkyRadiance(ReflectionPixelDirection(vec2(Pixel)));
    imageStore(uReflectionColor, ivec2(Pixel), vec4(Sky, 0.0));
    imageStore(uReflectionHit, ivec2(Pixel), vec4(0.0, 0.0, Roughness, SharedTileType));
    return;
  }
  vec3  World      = ReflectionPixelWorld(vec2(Pixel), Depth);
  vec3  ViewDir    = normalize(World - uReflect.uCameraPosition.xyz);
  vec2  Xi         = ReflectionHammersley(Pixel.x + Pixel.y * uint(max(uReflect.uViewport.x, 1.0)),
                       uint(max(uReflect.uCameraForward.w, 1.0)));
  vec3  ReflectDir = ReflectionGgxDirection(N, ViewDir, Roughness, uReflect.uSunDirection.w, Xi);
  float TraceWeight = ReflectionTraceWeight(Roughness);

  vec3  Color       = ReflectionFallback(Pixel, N, ReflectDir, Roughness);
  float HitDistance = 0.0;
  float Confidence  = 0.0;
  // `SharedTileType < 1.5` == not `Rough`: the whole-tile skip is the classification's payoff.
  if (Depth > 0.0 && SharedTileType < 1.5 && TraceWeight > 0.0)
  {
    float TracedDistance = 0.0;
    vec4  Traced = ReflectionTrace(World + N * 0.01, ReflectDir, Roughness, TracedDistance);
    if (Traced.a > 0.0)
    {
      float TracedWeight = TraceWeight * Traced.a;
      Color       = Traced.rgb * TracedWeight + Color * (1.0 - TracedWeight);
      Confidence  = TracedWeight;
      HitDistance = TracedDistance;
    }
  }
  imageStore(uReflectionColor, ivec2(Pixel), vec4(Color, TraceWeight));
  imageStore(uReflectionHit, ivec2(Pixel), vec4(HitDistance, Confidence, Roughness, SharedTileType));
}
