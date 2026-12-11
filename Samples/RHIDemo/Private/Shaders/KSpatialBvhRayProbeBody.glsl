
layout(local_size_x = 64) in;

//@MAHO_UBO_BLOCK@

// The output takes the FOURTH Set 0 storage slot (GLSL binding 15 == `BindStorageBuffer(3, ...)`); the
// snippets above already own 12 / 13 / 14, and a shader that re-declared 12 would clash with the nodes.
//@MAHO_UBO_BLOCK@

// x = the output word base of this dispatch block, so ONE pipeline grades all 1024 rays without the
// blocks overwriting each other.
//@MAHO_UBO_BLOCK@

void main()
{
  const uint Index = gl_GlobalInvocationID.x;
  if (Index >= uint(uRay.uParams.x)) { return; }
  const vec3  Origin    = uRay.uRays[Index * 2u].xyz;
  const float TMax      = uRay.uRays[Index * 2u].w;
  const vec3  Direction = uRay.uRays[Index * 2u + 1u].xyz;
  uint        Primitive = KSpatialBvhInvalid;
  float       Distance  = TMax;
  bool        bOverflow = false;
  const bool  bHit = SpatialBvhRayQueryExact(Origin, Direction, 0.0, TMax, Primitive, Distance, bOverflow);
  uOut[uRayPush.uPush.x + Index] = vec4(bHit ? float(Primitive + 1u) : 0.0, bHit ? Distance : -1.0,
    bOverflow ? 1.0 : 0.0, 0.0);
}
