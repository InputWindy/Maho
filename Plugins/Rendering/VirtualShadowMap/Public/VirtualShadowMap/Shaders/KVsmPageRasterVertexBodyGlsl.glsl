
// GENERATED: `Shaders/Blocks/VsmRasterPush.block` (`push_constant`, std430, 64 B). For a push constant
// the generated `KVsmRasterPushBlockBytes` IS the `VkPushConstantRange::size`, which is why
// `VirtualShadowMapModule.cpp` creates this pipeline with that constant instead of
// `sizeof(FVsmRasterPushConstants)` -- one number, not two that happen to agree.
//@MAHO_UBO_BLOCK@

layout(location = 0) in vec3 InPosition;

void main()
{
  gl_Position = PC.VsmWorldToPageClip * vec4(InPosition, 1.0);
}
