
layout(local_size_x = 8, local_size_y = 8) in;

// The per-LEVEL weight is a push constant: it changes per dispatch, so it cannot live in the
// per-frame uniform block (one upload per frame, four upsample steps).
//
// GENERATED (`Private/Shaders/Blocks/UpsamplePush.block` -> `KUpsamplePushBlockGlsl`, spliced by
// `BuildBloomUpsampleSource`): the member carries its own `layout(offset = 0)`, and
// `KUpsamplePushBlockBytes` is BOTH this declaration's size and the `VkPushConstantRange::size` the
// pipeline and the push call read -- one number, three roles. The marker sits exactly where the
// hand-written push-constant `UpsamplePush` declaration used to be.
//@MAHO_UBO_BLOCK@

layout(binding = 4)  uniform sampler2D uCoarse;
layout(binding = 5)  uniform sampler2D uFine;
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
  // The tent filter is evaluated in the COARSE texture's space: one coarse texel per step, scaled by
  // `BloomRadius` so a host can widen the halo without another pyramid.
  vec2 TexelSize = 1.0 / vec2(textureSize(uCoarse, 0));
  vec3 Coarse = PostProcessUpsampleTent(uCoarse, Uv, TexelSize * clamp(uPost.uPostBloom.w, 0.0, 8.0));
  vec3 Fine   = texture(uFine, Uv).rgb;
  imageStore(uDestination, Texel, vec4(max(Coarse, vec3(0.0)) * uLevelWeight + Fine, 1.0));
}
