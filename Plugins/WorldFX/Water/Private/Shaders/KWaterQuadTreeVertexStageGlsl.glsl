
// The node table. `binding = 12` is the FIRST Set 0 storage-buffer slot (`KStorageBufferBindingBase`);
// the `64 B` std430 record is `Maho::FWaterQuadTreeNode`, field for field. The record AND the block are
// GENERATED from `Private/Shaders/Blocks/WaterQuadTreeNodeTable.block` (`maho_generate_ubo_layout`) and
// spliced at this marker by `Maho::BuildQuadTreeVertexGlsl` -- a struct definition here would be a
// redefinition, so the `.block` owns it.
//@MAHO_UBO_BLOCK@

// The 16 B pass push constant (`WaterPassPush`) is the SAME `.block` the constant-patch stage splices.
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec3  vWorldPosition;
layout(location = 1) out vec3  vWorldNormal;
layout(location = 2) out vec2  vBaseXZ;
layout(location = 3) out float vJacobian;

// The exact mirror of `Maho::WaterQuadTreeMorphCoordinate`.
float WaterNodeMorphCoordinate(float Local, float Factor)
{
  float Snapped = floor(Local * 0.5 + 0.5) * 2.0;
  return mix(Local, Snapped, Factor);
}

void main()
{
  WaterQuadTreeNodeGlsl Node = uNodeTable.uNodes[gl_InstanceIndex];

  uint Grid   = max(Node.PatchGrid, 1u);
  uint Index  = uint(gl_VertexIndex);
  uint Quad   = Index / 6u;
  uint Corner = Index % 6u;

  // The six corners of a quad, as two counter-clockwise triangles.
  const vec2 Corners[6] = vec2[6](vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(1.0, 1.0),
                                  vec2(0.0, 0.0), vec2(1.0, 1.0), vec2(0.0, 1.0));

  float Edge      = max(Node.Morph.w, 1.0e-3);
  float Skirt     = max(Node.Morph.z, 0.0);
  uint  GridQuads = Grid * Grid;

  vec2  Local     = vec2(0.0);
  float SkirtDrop = 0.0;

  if (Quad < GridQuads)
  {
    vec2 Cell = vec2(float(Quad % Grid), float(Quad / Grid));
    Local     = (Cell + Corners[Corner]) / float(Grid);
  }
  else
  {
    // The four skirt strips (one per edge, `Grid` quads each). `Corners[Corner].x` walks the edge and
    // `.y` is the drop parameter: 0 == the surface border (i.e. the interior's own vertices), 1 == one
    // `SkirtHeight` below it.
    uint  SkirtQuad = Quad - GridQuads;
    uint  Side      = SkirtQuad / Grid;
    uint  Segment   = SkirtQuad % Grid;
    vec2  C         = Corners[Corner];
    float Along     = (float(Segment) + C.x) / float(Grid);
    if (Side == 0u)      { Local = vec2(Along, 0.0); }
    else if (Side == 1u) { Local = vec2(Along, 1.0); }
    else if (Side == 2u) { Local = vec2(0.0, Along); }
    else                 { Local = vec2(1.0, Along); }
    SkirtDrop = C.y;
  }

  // The continuous morph, evaluated from the vertex's own UNMORPHED world position -- the standard CDLOD
  // parameterisation, and the reason two nodes sharing an edge can never disagree about the factor.
  vec2  UnmorphedXZ = Node.Rect.xy + Local * Edge;
  float Distance    = length(UnmorphedXZ - uWater.uCameraPosition.xz);
  float Range       = max(Node.Morph.y - Node.Morph.x, 1.0e-4);
  float Factor      = clamp((Distance - Node.Morph.x) / Range, 0.0, 1.0);
  vec2  GridCoord   = Local * float(Grid);
  vec2  Morphed     = vec2(WaterNodeMorphCoordinate(GridCoord.x, Factor),
                           WaterNodeMorphCoordinate(GridCoord.y, Factor)) / float(Grid);
  vec2  BaseXZ      = Node.Rect.xy + Morphed * Edge;

  vec3  Displacement;
  vec3  Tangent;
  vec3  Bitangent;
  float Jacobian;
  WaterGerstnerSum(BaseXZ, uWater.uCameraPosition.w, Displacement, Tangent, Bitangent, Jacobian);

  // The skirt drops a border vertex straight down; the surface height itself stays the one the Gerstner
  // sum reports for this world XZ, so the skirt's TOP edge is exactly the interior's border.
  vec3 World = vec3(BaseXZ.x + Displacement.x,
                    uWater.uSurfaceParams.x + Displacement.y - SkirtDrop * Skirt,
                    BaseXZ.y + Displacement.z);

  vWorldPosition = World;
  vWorldNormal   = WaterGerstnerNormal(Tangent, Bitangent);
  vBaseXZ        = BaseXZ;
  vJacobian      = Jacobian;
  gl_Position    = uWater.uViewProj * vec4(World, 1.0);
}
