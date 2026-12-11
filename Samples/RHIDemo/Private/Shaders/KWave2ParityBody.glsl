
layout(local_size_x = 1) in;

//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4) uniform sampler2D uRadianceAtlas;
layout(set = 0, binding = 5) uniform sampler2D uDepthAtlas;
//@MAHO_UBO_BLOCK@

void main()
{
  float LegacyWeight = 0.0;
  int   LegacyCards  = 0;
  vec3  Legacy = SurfaceCacheBlendRadiance(uRadianceAtlas, uDepthAtlas, uBlock.uProbePos,
    uBlock.uProbeNormal, int(uBlock.uParams.w), int(uBlock.uParams.z), uBlock.uParams.x,
    uBlock.uParams.y, LegacyWeight, LegacyCards);

  float ObjectWeight = 0.0;
  int   ObjectCards  = 0;
  vec3  Object = SurfaceCacheBlendRadianceForObject(uBlock.uMeshCards, uRadianceAtlas, uDepthAtlas,
    uBlock.uProbePos, uBlock.uProbeNormal, uBlock.uParams.x, uBlock.uParams.y, ObjectWeight,
    ObjectCards);

  uOut[0] = vec4(Legacy, LegacyWeight);
  uOut[1] = vec4(float(LegacyCards), ObjectWeight, float(ObjectCards), 1.0);
  uOut[2] = vec4(Object, 0.0);
  // Diagnostics: the +Y card's raw depth sample, the local depth this point projects to, and the
  // record's flags / tile edge -- what a gate failure has to be diagnosed from.
  SurfaceCacheCard ProbeCard = uSurfaceCacheCards[uBlock.uMeshCards.Meta.z + 2u];
  uOut[3] = vec4(
    texture(uDepthAtlas, SurfaceCacheCardAtlasUv(ProbeCard, uBlock.uProbePos, uBlock.uParams.x)).r,
    SurfaceCacheCardLocalDepth(ProbeCard, uBlock.uProbePos), float(ProbeCard.Meta.w),
    ProbeCard.AtlasRect.z);
}
