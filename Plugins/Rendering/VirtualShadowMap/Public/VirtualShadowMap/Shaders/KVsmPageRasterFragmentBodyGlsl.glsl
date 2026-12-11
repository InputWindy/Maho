
layout(location = 0) out uint VsmDepthBitsOut;

void main()
{
  VsmDepthBitsOut = floatBitsToUint(gl_FragCoord.z);
}
