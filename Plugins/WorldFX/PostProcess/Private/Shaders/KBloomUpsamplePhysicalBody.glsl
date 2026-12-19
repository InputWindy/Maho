layout(local_size_x = 8, local_size_y = 8) in;

// WAVE 2C: the energy-conserving physical Bloom upsample (`PostProcess.BloomUpsamplePhysical`).
//
// The legacy upsample is `Fine + Coarse * Weight`: it ADDS the coarse level to the fine one on every
// step, so a uniform image's energy grows by the sum of the per-level weights (the reason the legacy
// composite has to multiply the final bloom by a tiny artistic intensity). This pass replaces the
// additive chain with a CONVEX combination:
//
//     Out = mix(Fine, max(Coarse, 0), Scatter)
//
// Both inputs are normalized (the 13-tap downsample has weights summing to 1; every lower upsample is
// again a convex combination), so `Out` keeps unit energy at every level. `Scatter` comes from
// `BloomAdvancedBlock.Control.x` (`BloomScatter`, 0 = fine only, 1 = coarse only) instead of a per-level
// push constant.
//
// BINDINGS: 0 = uPost (radius, from the snippet), 1 = uBloomAdv, 4 = uCoarse, 5 = uFine,
//           20 = uDestination.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uCoarse;
layout(binding = 5) uniform sampler2D uFine;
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
  vec2 TexelSize = 1.0 / vec2(textureSize(uCoarse, 0));
  vec3 Coarse = PostProcessUpsampleTent(uCoarse, Uv, TexelSize * clamp(uPost.uPostBloom.w, 0.0, 8.0));
  vec3 Fine = texture(uFine, Uv).rgb;
  float Scatter = clamp(uBloomAdv.uBloomAdvControl.x, 0.0, 1.0);
  imageStore(uDestination, Texel, vec4(mix(Fine, max(Coarse, vec3(0.0)), Scatter), 1.0));
}
