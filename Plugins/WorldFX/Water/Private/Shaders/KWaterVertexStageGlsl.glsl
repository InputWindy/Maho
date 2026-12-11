
// The 16 B pass push constant (`WaterPassPush`, one std430 `vec4`) is GENERATED from
// `Private/Shaders/Blocks/WaterPassPush.block` (`maho_generate_ubo_layout`) and spliced at this marker by
// `Maho::BuildVertexGlsl`: the SAME `.block` feeds the adaptive quad-tree stage, so the two passes cannot
// disagree about the mesh parameters.
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec3  vWorldPosition;
layout(location = 1) out vec3  vWorldNormal;
layout(location = 2) out vec2  vBaseXZ;
layout(location = 3) out float vJacobian;

void main()
{
  // The six corners of a quad, as two counter-clockwise triangles.
  const vec2 Corners[6] = vec2[6](vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(1.0, 1.0),
                                 vec2(0.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0));
  uint Grid   = uint(max(uPush.uMeshParams.x, 1.0));
  uint Index  = uint(gl_VertexIndex);
  uint Quad   = Index / 6u;
  uint Corner = Index % 6u;
  vec2 Cell   = vec2(float(Quad % Grid), float(Quad / Grid));
  vec2 Local  = (Cell + Corners[Corner]) / float(Grid);

  // The patch centre arrives in the push constant: an anchored lake is pinned to its own world XZ (the
  // module writes `MeshCenterXZ`), an open ocean gets the eye snapped to a whole cell. Either way this
  // line never reads the raw camera position, so no vertex can drift with the eye.
  vec2 BaseXZ = uPush.uMeshParams.zw + (Local - vec2(0.5)) * max(uPush.uMeshParams.y, 1.0);

  vec3  Displacement;
  vec3  Tangent;
  vec3  Bitangent;
  float Jacobian;
  WaterGerstnerSum(BaseXZ, uWater.uCameraPosition.w, Displacement, Tangent, Bitangent, Jacobian);

  vec3 World = vec3(BaseXZ.x + Displacement.x, uWater.uSurfaceParams.x + Displacement.y,
                    BaseXZ.y + Displacement.z);

  vWorldPosition = World;
  vWorldNormal   = WaterGerstnerNormal(Tangent, Bitangent);
  vBaseXZ        = BaseXZ;
  vJacobian      = Jacobian;
  gl_Position    = uWater.uViewProj * vec4(World, 1.0);
}
