
layout(local_size_x = 4) in;

//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4) uniform samplerCube uSkyCube;
//@MAHO_UBO_BLOCK@

void main()
{
  uint Index = gl_GlobalInvocationID.x;
  if (Index >= uint(uSky.uParams.x)) { return; }
  uSkyOut[Index] = texture(uSkyCube, normalize(uSky.uDirections[Index].xyz));
}
