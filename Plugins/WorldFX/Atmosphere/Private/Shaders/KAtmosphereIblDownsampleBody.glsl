
layout(local_size_x = 8, local_size_y = 8) in;

// The `AtmosphereIblBuffer` declaration is GENERATED from
// `Private/Shaders/Blocks/AtmosphereIbl.block` (`maho_generate_ubo_layout`) and spliced at this marker
// by `MahoOfflineShaderPack.py`.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform samplerCube uSourceCube;
layout(binding = 20, rgba16f) uniform image2DArray uDstCubeMip;

// The Vulkan / OpenGL `samplerCube` inverse face mapping -- see KAtmosphereIblCaptureBody.glsl for the
// full derivation. Kept byte-identical in every generator so all three producers agree with the
// hardware reader on the face order and the UV handedness.
vec3 AtmosphereIblCubeDirection(int Face, vec2 ScaledUv)
{
  if (Face == 0)
  {
    return normalize(vec3( 1.0, -ScaledUv.y, -ScaledUv.x));
  }
  if (Face == 1)
  {
    return normalize(vec3(-1.0, -ScaledUv.y,  ScaledUv.x));
  }
  if (Face == 2)
  {
    return normalize(vec3( ScaledUv.x,  1.0,  ScaledUv.y));
  }
  if (Face == 3)
  {
    return normalize(vec3( ScaledUv.x, -1.0, -ScaledUv.y));
  }
  if (Face == 4)
  {
    return normalize(vec3( ScaledUv.x, -ScaledUv.y,  1.0));
  }
  return normalize(vec3(-ScaledUv.x, -ScaledUv.y, -1.0));
}

int AtmosphereIblMipFromSize(int BaseSize, int MipSize)
{
  return int(log2(float(BaseSize)) + 0.5) - int(log2(float(MipSize)) + 0.5);
}

void main()
{
  ivec3 Coord = ivec3(gl_GlobalInvocationID);
  ivec3 DstSize = imageSize(uDstCubeMip);
  if (Coord.x >= DstSize.x || Coord.y >= DstSize.y || Coord.z >= 6)
  {
    return;
  }

  int BaseWidth = textureSize(uSourceCube, 0).x;
  int Mip = AtmosphereIblMipFromSize(BaseWidth, DstSize.x);
  int SrcMip = max(Mip - 1, 0);

  vec2 ScaledUv = ((vec2(Coord.xy) + 0.5) / vec2(DstSize.xy)) * 2.0 - 1.0;
  vec3 CubeCoordinates = AtmosphereIblCubeDirection(Coord.z, ScaledUv);

  // UE `DownsampleCS` (`ReflectionEnvironmentShaders.usf:256-317`): one centre tap plus eight taps at
  // the four diagonal (x0.7) and four axial offsets, each weighted 0.375, then divided by
  // 1 + 1 + 2 = 4. `SampleOffset` is `2 * 2 / MipSize` in the face's scaled-UV units. The tangent
  // frame is built from the face's own local derivative, exactly as UE does.
  vec3 TangentZ = CubeCoordinates;
  vec3 TangentX = normalize(cross(
    AtmosphereIblCubeDirection(Coord.z, ScaledUv + vec2(0.0, 1.0)), TangentZ));
  vec3 TangentY = cross(TangentZ, TangentX);
  float SampleOffset = 2.0 * 2.0 / float(DstSize.x);

  const vec2 Offsets[8] = vec2[8](
    vec2(-1.0, -1.0) * 0.7,
    vec2( 1.0, -1.0) * 0.7,
    vec2(-1.0,  1.0) * 0.7,
    vec2( 1.0,  1.0) * 0.7,
    vec2( 0.0, -1.0),
    vec2(-1.0,  0.0),
    vec2( 1.0,  0.0),
    vec2( 0.0,  1.0));

  vec3 OutColor = textureLod(uSourceCube, CubeCoordinates, float(SrcMip)).rgb;
  for (int Index = 0; Index < 8; ++Index)
  {
    vec3 SampleDirection = CubeCoordinates
      + TangentX * (Offsets[Index].x * SampleOffset)
      + TangentY * (Offsets[Index].y * SampleOffset);
    OutColor += textureLod(uSourceCube, SampleDirection, float(SrcMip)).rgb * 0.375;
  }
  OutColor *= 0.25;

  if (any(isnan(OutColor)) || any(isinf(OutColor)))
  {
    OutColor = vec3(0.0);
  }
  OutColor = max(OutColor, vec3(0.0));
  imageStore(uDstCubeMip, ivec3(Coord.xy, Coord.z), vec4(OutColor, 1.0));
}
