
layout(local_size_x = 8, local_size_y = 8) in;

// The `AtmosphereIblBuffer` declaration is GENERATED from
// `Private/Shaders/Blocks/AtmosphereIbl.block` (`maho_generate_ubo_layout`) and spliced at this marker
// by `MahoOfflineShaderPack.py` (the same marker the Atmosphere LUT bodies use).
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uSkyViewLut;
layout(binding = 20, rgba16f) uniform image2DArray uCaptureCube;
layout(binding = 21, rgba16f) uniform image2DArray uPrefilterCube;

// Vulkan Spec 16.5.4 (cube map face selection) / the OpenGL `samplerCube` convention, INVERTED:
// given the face index and the scaled texel centre `u`, `v` in [-1, 1], this is the EXACT direction
// the hardware sampler would read that texel from. The six rows are the inverse of the sampler's
// `(sc, tc, ma)` table:
//   face 0 (+X): sc=-rz, tc=-ry, ma= rx  ->  ( 1, -v, -u)
//   face 1 (-X): sc= rz, tc=-ry, ma=-rx  ->  (-1, -v,  u)
//   face 2 (+Y): sc= rx, tc= rz, ma= ry  ->  ( u,  1,  v)   <-- the ZENITH is +Y = face 2
//   face 3 (-Y): sc= rx, tc=-rz, ma=-ry  ->  ( u, -1, -v)
//   face 4 (+Z): sc= rx, tc=-ry, ma= rz  ->  ( u, -v,  1)
//   face 5 (-Z): sc=-rx, tc=-ry, ma=-rz  ->  ( -u, -v, -1)
// Every producer in this plugin (capture, downsample, prefilter) uses this ONE mapping, so the
// `imageStore(uCube, ivec3(px, py, face), ...)` writes and the hardware `samplerCube` reads agree on
// all six faces and at every texel.
vec3 AtmosphereIblCubeDirection(int Face, vec2 ScaledUv)
{
  if (Face == 0)
  {
    return normalize(vec3( 1.0, -ScaledUv.y, -ScaledUv.x));
  }
  if (Face == 1)
  {
    return normalize(vec3(-1.0, -ScaledUv.y,  ScaledUv.x));
  }
  if (Face == 2)
  {
    return normalize(vec3( ScaledUv.x,  1.0,  ScaledUv.y));
  }
  if (Face == 3)
  {
    return normalize(vec3( ScaledUv.x, -1.0, -ScaledUv.y));
  }
  if (Face == 4)
  {
    return normalize(vec3( ScaledUv.x, -ScaledUv.y,  1.0));
  }
  return normalize(vec3(-ScaledUv.x, -ScaledUv.y, -1.0));
}

void main()
{
  ivec3 Coord = ivec3(gl_GlobalInvocationID);
  ivec3 Size  = imageSize(uCaptureCube);
  if (Coord.x >= Size.x || Coord.y >= Size.y || Coord.z >= 6)
  {
    return;
  }

  // Texel CENTRE -> scaled cube-face coordinate in [-1, 1].
  vec2 ScaledUv = ((vec2(Coord.xy) + 0.5) / vec2(Size.xy)) * 2.0 - 1.0;
  vec3 Direction = AtmosphereIblCubeDirection(Coord.z, ScaledUv);

  // The SkyViewLUT already carries the sun illuminance and the ground bounce (KSkyViewBody.glsl), so
  // `AtmosphereSkyViewUv` + one linear fetch is the whole sky radiance for this direction.
  vec3 Color = textureLod(uSkyViewLut, AtmosphereSkyViewUv(Direction), 0.0).rgb;

  // Optional lower-hemisphere override (UE `CopyCubemapToCubeFaceColorPS`,
  // `ReflectionEnvironmentShaders.usf:193-219`: `lerp(OutColor.rgb, LowerHemisphereColor.rgb, a)`).
  // Maho's config exposes a binary replacement instead of an alpha; the `dir.y < 0` test is the
  // same `CubeCoordinates.z < 0` test expressed in the engine's +Y-up world.
  if (uIbl.CaptureParams.y > 0.5 && Direction.y < 0.0)
  {
    Color = uIbl.LowerHemisphereColor.rgb;
  }

  // UE multiplies the captured colour by `ColorAlphaMultiplier` AFTER the hemisphere override; this is
  // Maho's `Intensity` (the single place the sky-to-IBL scale is applied).
  Color *= max(uIbl.CaptureParams.x, 0.0);

  if (any(isnan(Color)) || any(isinf(Color)))
  {
    Color = vec3(0.0);
  }
  Color = max(Color, vec3(0.0));

  // Mip 0 goes to BOTH cubes. The `DownsampleCube` pass then walks BOTH chains in lockstep, each step
  // reading one cube and writing the other, so no dispatch ever samples and stores the same image:
  // the RHI's `TransitionTexture` is a WHOLE-IMAGE transition
  // (`VulkanCommandList.cpp:167-186` -> `VK_REMAINING_MIP_LEVELS`), and one image cannot be in
  // `SHADER_READ_ONLY_OPTIMAL` and `GENERAL` at once. `PrefilterCube` is later overwritten by
  // `PrefilterSpecular` (reading the finished chain from `CaptureCube` only), so no third cube is
  // needed and the final prefiltered chain lives in `PrefilterCube`.
  imageStore(uCaptureCube,  Coord, vec4(Color, 1.0));
  imageStore(uPrefilterCube, Coord, vec4(Color, 1.0));
}
