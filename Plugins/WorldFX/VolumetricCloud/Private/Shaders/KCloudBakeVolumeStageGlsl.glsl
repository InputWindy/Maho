
layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

layout(set = 0, binding = 20, rgba8) uniform writeonly image3D uVolume;

// GENERATED (`Private/Shaders/Blocks/CloudBakePush.block` -> `KCloudBakePushBlockGlsl`, spliced by
// `BuildBakeVolumeGlsl`): every member carries its own `layout(offset = N)`, and
// `KCloudBakePushBlockBytes` (16) is BOTH this declaration's size and the `VkPushConstantRange::size`
// the pipeline and the two push calls read. The marker sits exactly where the hand-written
// push-constant `CloudBakePush` declaration (instance `uPush`) used to be.
//@MAHO_UBO_BLOCK@

void main()
{
  ivec3 Texel = ivec3(gl_GlobalInvocationID);
  int   Res   = int(uPush.uResolution);
  if (Texel.x >= Res || Texel.y >= Res || Texel.z >= Res)
  {
    return;
  }

  vec3 Uv = (vec3(Texel) + vec3(0.5)) / float(Res);
  int  F0 = int(uPush.uFrequency);
  uint Seed = (uPush.uMode == 0u) ? 0x9e3779b9u : 0x68bc21ebu;

  float Octave0 = CloudWorleyBlob(Uv * float(F0), F0, Seed);
  float Octave1 = CloudWorleyBlob(Uv * float(F0 * 2), F0 * 2, Seed);
  float Octave2 = CloudWorleyBlob(Uv * float(F0 * 4), F0 * 4, Seed);
  float Fbm     = 0.625 * Octave0 + 0.25 * Octave1 + 0.125 * Octave2;

  float Shape = Fbm;
  if (uPush.uMode == 0u)
  {
    // The Schneider dilate: the Perlin field is remapped through the Worley FBM it must swell into a
    // cumulus silhouette. This is the ONE line that turns cellular noise into a cloud.
    float Perlin = clamp(0.5 + 0.5 * CloudPerlin(Uv * float(F0), F0, Seed), 0.0, 1.0);
    Shape        = CloudNoiseRemap(Perlin, Fbm - 1.0, 1.0, 0.0, 1.0);
  }

  imageStore(uVolume, Texel, vec4(Shape, Octave0, Octave1, Octave2));
}
