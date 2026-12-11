
layout(local_size_x = 8, local_size_y = 8) in;

layout(binding = 4)  uniform sampler2D uSource;
layout(binding = 20, rgba16f) uniform image2D uDestination;

void main()
{
  ivec2 Size  = imageSize(uDestination);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }
  vec2 Uv = (vec2(Texel) + 0.5) / vec2(Size);
  vec2 TexelSize = 1.0 / vec2(textureSize(uSource, 0));
  imageStore(uDestination, Texel, vec4(PostProcessDownsample13(uSource, Uv, TexelSize), 1.0));
}
