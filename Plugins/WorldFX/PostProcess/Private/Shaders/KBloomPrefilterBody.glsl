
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

  // Four bilinear taps: each one already averages a 2x2 block of the full-resolution image, which is
  // exactly the half-resolution footprint this level needs.
  vec3 C0 = texture(uSource, Uv + vec2(-0.5, -0.5) * TexelSize).rgb;
  vec3 C1 = texture(uSource, Uv + vec2( 0.5, -0.5) * TexelSize).rgb;
  vec3 C2 = texture(uSource, Uv + vec2(-0.5,  0.5) * TexelSize).rgb;
  vec3 C3 = texture(uSource, Uv + vec2( 0.5,  0.5) * TexelSize).rgb;

  // Karis average: inverse-luminance weighting, so one very bright pixel cannot dominate the average.
  float W0 = 1.0 / (1.0 + PostProcessLuminance(C0));
  float W1 = 1.0 / (1.0 + PostProcessLuminance(C1));
  float W2 = 1.0 / (1.0 + PostProcessLuminance(C2));
  float W3 = 1.0 / (1.0 + PostProcessLuminance(C3));
  vec3  Color = (C0 * W0 + C1 * W1 + C2 * W2 + C3 * W3) / max(W0 + W1 + W2 + W3, 1.0e-6);

  Color = PostProcessBloomSoftKnee(Color, uPost.uPostBloom.x, uPost.uPostBloom.y);
  imageStore(uDestination, Texel, vec4(Color, 1.0));
}
