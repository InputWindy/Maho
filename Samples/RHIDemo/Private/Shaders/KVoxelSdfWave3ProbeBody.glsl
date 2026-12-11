
layout(local_size_x = 64) in;

layout(set = 0, binding = 4) uniform sampler3D uCascade0;
layout(set = 0, binding = 5) uniform sampler3D uCascade1;
layout(set = 0, binding = 6) uniform sampler3D uCascade2;
layout(set = 0, binding = 7) uniform sampler3D uCascade3;

//@MAHO_UBO_BLOCK@

//@MAHO_UBO_BLOCK@

void main()
{
  uint Index = gl_GlobalInvocationID.x;
  if (Index >= 1u) { return; }

  VoxelSdfTxCascade Cascades[4];
  for (int Slot = 0; Slot < 4; ++Slot)
  {
    Cascades[Slot].Center = pc.uCascadeCentre.xyz;
    Cascades[Slot].HalfExtent = pc.uCascadeCentre.w;
    Cascades[Slot].WrapAnchor = vec3(0.0);
    Cascades[Slot].VoxelSize = pc.uCascadeParams.x;
    Cascades[Slot].MaxDistance = pc.uCascadeParams.y;
    Cascades[Slot].Resolution = ivec3(int(pc.uCascadeParams.z));
    Cascades[Slot].Valid = (pc.uCascadeParams.w > 0.5) ? 1 : 0;
  }

  VoxelSdfTxTraceResult Hit = VoxelSdfTxTraceGlobalField(uCascade0, uCascade1, uCascade2, uCascade3,
    Cascades, pc.uStart.xyz, pc.uDir.xyz, pc.uStart.w, pc.uDir.w, 1.0, KVS_TX_NOT_COVERED_MIN_STEP,
    vec2(0.0), 0u);

  vec3 Bent = vec3(0.0, 1.0, 0.0);
  float AO = VoxelSdfTxCalculateApproxAO(uCascade0, uCascade1, uCascade2, uCascade3, Cascades,
    pc.uStart.xyz, vec3(0.0, 1.0, 0.0), 16.0, Bent);

  uOut[Index] = vec4(Hit.Hit ? Hit.Position : vec3(0.0), AO);
}
