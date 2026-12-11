
layout(set = 0, binding = 4) uniform sampler2D uHeightmap;

// The per-patch 64 B push constant (`TerrainPatchPush`, the std430 mirror of
// `Maho::FTerrainPatchInstance`) is GENERATED from `Private/Shaders/Blocks/TerrainPatchPush.block`
// (`maho_generate_ubo_layout`) and spliced at this marker by `Maho::BuildVertexGlsl`, so the component
// list, the std430 offsets and the range size live in ONE place.
//@MAHO_UBO_BLOCK@

layout(location = 0) in vec2 aLocalXZ;

layout(location = 0) out vec3 vWorldPosition;

void main()
{
  const float GridSize = max(uTerrain.uTerrainLayerParams.w, 1.0);

  // The UNMORPHED world position decides the morph factor: it is a pure function of the vertex's own
  // lattice point, so a shared edge yields the same factor on both sides.
  vec3 Unmorphed = vec3(uPatch.uPatchWorldOffset.x + aLocalXZ.x * uPatch.uPatchScaleXZ, 0.0,
                        uPatch.uPatchWorldOffset.y + aLocalXZ.y * uPatch.uPatchScaleXZ);
  float DeltaX = Unmorphed.x - uTerrain.uTerrainCameraPosition.x;
  float DeltaZ = Unmorphed.z - uTerrain.uTerrainCameraPosition.z;
  float Distance = sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);

  vec2 Grid = aLocalXZ * GridSize;
  vec2 Snapped = floor(Grid * 0.5 + 0.5) * 2.0;
  float Range = uPatch.uPatchMorphEnd - uPatch.uPatchMorphStart;
  float Factor = (Range > 1.0e-4) ? clamp((Distance - uPatch.uPatchMorphStart) / Range, 0.0, 1.0) : 0.0;
  vec2 Morphed = mix(Grid, Snapped, Factor) / GridSize;

  vec3 World;
  World.x = uPatch.uPatchWorldOffset.x + Morphed.x * uPatch.uPatchScaleXZ;
  World.z = uPatch.uPatchWorldOffset.y + Morphed.y * uPatch.uPatchScaleXZ;
  // Both sides of a seam compute the same XZ, so this fetch is the same number -> no crack, no T-junction.
  World.y = TerrainHeightAt(uHeightmap, World.xz);

  vWorldPosition = World;
  gl_Position = uTerrain.uTerrainViewProj * vec4(World, 1.0);
}
