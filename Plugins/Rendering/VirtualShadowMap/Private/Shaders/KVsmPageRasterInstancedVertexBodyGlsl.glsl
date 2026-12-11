 readonly buffer VsmPageClipBuffer
{
  mat4 VsmPageClip[];
};

// WORLD-space position: see this file's header comment for why the instanced path cannot fold a per-caster
// `LocalToWorld` in (the per-instance axis is the PAGE, not the caster).
layout(location = 0) in vec3 InPosition;

void main()
{
  // The page's clip, taken straight out of the SSBO: `gl_InstanceIndex` IS `FirstInstance`, which the build
  // kernel wrote as the page slot. No push constant, no per-page viewport, no page-table lookup in the stage.
  mat4 WorldToPageClip = VsmPageClip[gl_InstanceIndex];
  gl_Position = WorldToPageClip * vec4(InPosition, 1.0);
}
