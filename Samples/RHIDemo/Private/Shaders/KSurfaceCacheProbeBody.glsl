
layout(local_size_x = 4) in;

//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4) uniform sampler2D uRadianceAtlas;
layout(set = 0, binding = 5) uniform sampler2D uDepthAtlas;
//@MAHO_UBO_BLOCK@

void main()
{
  uint Index = gl_GlobalInvocationID.x;
  if (Index >= uint(uProbe.uProbeParams.x)) { return; }
  vec3  Position = uProbe.uProbes[Index * 2u].xyz;
  int   ObjectId = int(uProbe.uProbes[Index * 2u].w);
  vec3  Normal   = uProbe.uProbes[Index * 2u + 1u].xyz;
  float Weight   = 0.0;
  int   Cards    = 0;
  vec3  Color    = SurfaceCacheBlendRadiance(uRadianceAtlas, uDepthAtlas, Position, Normal, ObjectId,
    int(uProbe.uProbeParams.y), uProbe.uProbeParams.z, uProbe.uProbeParams.w, Weight, Cards);
  uProbeOut[Index * 2u]      = vec4(Color, Weight);
  uProbeOut[Index * 2u + 1u] = vec4(float(Cards), 0.0, 0.0, 0.0);
}
