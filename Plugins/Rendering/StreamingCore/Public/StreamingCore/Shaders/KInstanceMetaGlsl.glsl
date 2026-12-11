
// Row-major 3x4 with row = output axis (see FUnifiedInstanceMetaGpu):
//   WorldPos = vec3(dot(Row0.xyz, L), dot(Row1.xyz, L), dot(Row2.xyz, L)) + vec3(Row0.w, Row1.w, Row2.w)
vec3 InstanceLocalToWorld(vec4 Row0, vec4 Row1, vec4 Row2, vec3 Local)
{
  return vec3(dot(Row0.xyz, Local), dot(Row1.xyz, Local), dot(Row2.xyz, Local))
    + vec3(Row0.w, Row1.w, Row2.w);
}

// The largest row length: the world-space scale factor of a bounding radius (cull passes need it).
float InstanceMaxRowLength(vec4 Row0, vec4 Row1, vec4 Row2)
{
  return max(length(Row0.xyz), max(length(Row1.xyz), length(Row2.xyz)));
}

uint InstanceMetaFlags(vec4 Packed0)          { return floatBitsToUint(Packed0.x); }
uint InstanceMetaMaterialId(vec4 Packed1)     { return floatBitsToUint(Packed1.x) & 0xFFFFFu; }
uint InstanceMetaVertexFactory(vec4 Packed1)  { return (floatBitsToUint(Packed1.x) >> 20u) & 0xFFu; }
uint InstanceMetaSdfAssetId(vec4 Packed2)     { return floatBitsToUint(Packed2.x) & 0xFFFFFu; }
uint InstanceMetaCardOffset(vec4 Packed2)     { return (floatBitsToUint(Packed2.x) >> 20u) & 0xFFFu; }
uint InstanceMetaNanoMeshAssetId(vec4 Packed3) { return floatBitsToUint(Packed3.x) & 0xFFFFFu; }
