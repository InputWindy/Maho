
layout(set = 0, binding = 4) uniform sampler2D uField;
#if FOLIAGE_GROUND_COLOR
layout(set = 0, binding = 5) uniform sampler2D uGroundColor;
#endif

// The compact blade list (Set 0 binding 12) is GENERATED from
// `Private/Shaders/Blocks/FoliageBladesReadOnly.block` (`maho_generate_ubo_layout`) and spliced at this marker
// by `Maho::BuildVertexGlsl`: eight `uint` words per blade, decoded by `FoliageDecodeBlade`. It is the
// `readonly` decl of the very buffer `Foliage.Generate` appends into (`FoliageBlades.block`) because a VERTEX
// stage may not declare a WRITABLE storage buffer: `VUID-RuntimeSpirv-NonWritable-06341`, with
// `vertexPipelineStoresAndAtomics` off. Instance (`uBladeBuffer`) and member (`uBlades`) are identical in both
// decls, so this body is the same text under either one.
//@MAHO_UBO_BLOCK@

layout(location = 0) in vec2 aBladeCorner;

layout(location = 0) out vec3  vWorldPosition;
layout(location = 1) out vec3  vNormal;
layout(location = 2) out vec3  vRootColor;
layout(location = 3) out float vHeight;

void main()
{
  uint Base = uint(gl_InstanceIndex) * 8u;
  FoliageBlade Blade = FoliageDecodeBlade(uBladeBuffer.uBlades[Base + 0u],
    uBladeBuffer.uBlades[Base + 1u], uBladeBuffer.uBlades[Base + 2u], uBladeBuffer.uBlades[Base + 3u],
    uBladeBuffer.uBlades[Base + 4u], uBladeBuffer.uBlades[Base + 5u], uBladeBuffer.uBlades[Base + 6u],
    uBladeBuffer.uBlades[Base + 7u]);

  float H    = clamp(aBladeCorner.y, 0.0, 1.0);
  float Side = aBladeCorner.x;
  float H2   = H * H;

  float Height = max(uFoliage.uBladeParams.x, 0.001) * Blade.Scale;
  float Width  = max(uFoliage.uBladeParams.y, 0.0005);

  // The blade's own frame: it grows along +Y and its width axis is rotated by the packed yaw, so a meadow
  // is not a wall of parallel cards.
  vec2 Right = vec2(cos(Blade.Yaw), sin(Blade.Yaw));
  float Taper = 1.0 - 0.7 * H;
  vec3 Local  = vec3(Right.x * Side * Width * 0.5 * Taper, Height * H,
    Right.y * Side * Width * 0.5 * Taper);

  // The rolling wind. `FoliageWindBend` already carries the `h * h` factor; the per-blade `BendFactor`
  // offsets the time so a field of blades is not one rigid sheet.
  vec3 Wind = FoliageWindBend(Blade.WorldPos.xz, H, uFoliage.uCameraPosition.w + Blade.BendFactor * 2.7);

  // The footprint field does NOT: the `h * h` is applied here (and the droop term makes the tip arc down
  // instead of shearing sideways).
  vec2 Field      = FoliageSampleBendField(uField, Blade.WorldPos.xz);
  vec3 FieldBend  = vec3(Field.x, -length(Field) * 0.25, Field.y) * (H2 * max(uFoliage.uBladeParams.w, 0.0));

  float BendScale = max(uFoliage.uTerrainParams.w, 0.0);
  vec3  World     = Blade.WorldPos + Local + (Wind + FieldBend) * BendScale;

  // The second half of the world-rectangle rule (the generator is the first): a blade already in the buffer
  // when the camera crosses the edge is collapsed to a clipped position this frame instead of standing in
  // mid-air. A vertex stage cannot `discard`, so the whole strip is pushed outside the guard band and the
  // clipper removes it before rasterisation.
  if (!FoliageInsideWorldExtent(World.xz))
  {
    gl_Position = vec4(2.0, 2.0, 2.0, 1.0); // x > w and y > w: clipped on both axes
    vNormal        = vec3(0.0, 1.0, 0.0);
    vWorldPosition = World;
    vHeight        = H;
    vRootColor     = uFoliage.uTintRoot.rgb;
    return;
  }

  // The face normal is perpendicular to the strip's own plane; the pixel stage flips it for back faces.
  vNormal = vec3(Right.y, 0.0, -Right.x);

  vWorldPosition = World;
  vHeight        = H;

  // The root -> ground seam: the blade's root colour mixes towards the sampled ground colour, which is what
  // stops a meadow reading as thousands of stickers standing on the soil.
  vec3 RootTint = uFoliage.uTintRoot.rgb * Blade.Tint;
  vec3 Ground   = RootTint;
#if FOLIAGE_GROUND_COLOR
  vec2 GroundUv = FoliageWorldToUv(Blade.WorldPos.xz * max(uFoliage.uGroundBlend.y, 0.001));
  Ground = texture(uGroundColor, GroundUv).rgb;
#endif
  vRootColor   = mix(Ground, RootTint, 1.0 - clamp(uFoliage.uGroundBlend.x, 0.0, 1.0));
  gl_Position = uFoliage.uViewProj * vec4(World, 1.0);
}
