
layout(local_size_x = 8, local_size_y = 8) in;

// `rg16f` is a storage-image format only with `shaderStorageImageExtendedFormats`; the module checks the
// capability before it builds this pipeline, so the qualifier is always matched by the device here.
layout(set = 0, binding = 20, rg16f) uniform image2D uField;

// The indirect arguments (`FoliageArgs`, this pass's ONLY storage buffer, i.e. Set 0 slot 0) and the 64 B
// interaction push constant are GENERATED from `Private/Shaders/Blocks/*.block`
// (`maho_generate_ubo_layout`) and spliced at these two markers by `Maho::BuildInteractionGlsl`, in
// source order. The generated declaration spells `binding = FOLIAGE_ARGS_BINDING`, which the assembler
// defines from `KStorageBufferBindingBase + 0` -- so ONE `.block` serves both kernels that declare it,
// each at its own slot, with no hand-written binding number anywhere.
//@MAHO_UBO_BLOCK@

// The 64 B interaction push constant (`FoliageInteractionPush`, four std430 rows).
//@MAHO_UBO_BLOCK@

const uint KFoliageBladeIndexCountGLSL = 24u;

void main()
{
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  int   Resolution = max(uInteract.uState.x, 1);

  // The frame's first dispatch owns the reset: a reset inside the appending dispatch would race the
  // `atomicAdd`s it is supposed to precede.
  if (uInteract.uState.z != 0 && Texel.x == 0 && Texel.y == 0)
  {
    uArgs.uIndexCount    = KFoliageBladeIndexCountGLSL;
    uArgs.uInstanceCount = 0u;
    uArgs.uFirstIndex    = 0u;
    uArgs.uVertexOffset  = 0;
    uArgs.uFirstInstance = 0u;
  }

  if (Texel.x >= Resolution || Texel.y >= Resolution)
  {
    return;
  }

  // The re-projection: the previous field is read at the texel PLUS the frame's integer scroll, so a
  // footprint keeps its WORLD position while the square follows the camera (a fixed world point sits at a
  // SMALLER local index once the square has moved towards it).
  ivec2 Source = Texel + ivec2(int(uInteract.uGrid.z), int(uInteract.uGrid.w));
  vec2  Bend   = vec2(0.0);
  if (Source.x >= 0 && Source.y >= 0 && Source.x < Resolution && Source.y < Resolution)
  {
    vec2 Previous = imageLoad(uField, Source).rg;
    Bend = Previous * exp(-max(uInteract.uStep.x, 0.0) * max(uInteract.uStep.y, 0.0));
  }

  float TexelSize = max(uInteract.uStep.z, 1.0e-3) / float(Resolution);
  vec2  WorldXZ = uInteract.uGrid.xy
    + (vec2(Texel) + vec2(0.5) - vec2(float(Resolution) * 0.5)) * TexelSize;

  int Interactors = clamp(uInteract.uState.y, 0, int(KFoliageMaxInteractorsGLSL));
  for (int Index = 0; Index < Interactors; ++Index)
  {
    vec4  Position = uFoliage.uInteractorPositions[Index];
    float Radius   = Position.w;
    float Strength = uFoliage.uInteractorStrengths[Index].x;
    if (Radius <= 1.0e-4 || Strength <= 0.0)
    {
      continue;
    }
    vec2  Delta    = WorldXZ - Position.xz;
    float Distance = length(Delta);
    if (Distance >= Radius)
    {
      continue;
    }
    float T      = Distance / Radius;
    float Weight = (1.0 - T * T * (3.0 - 2.0 * T)) * Strength;
    float Inv    = (Distance > 1.0e-4) ? (1.0 / Distance) : 0.0;
    vec2  Dir    = (Distance > 1.0e-4) ? (Delta * Inv) : vec2(1.0, 0.0);
    Bend += Dir * Weight;
  }

  Bend *= max(uInteract.uMisc.x, 0.0);
  float Length  = length(Bend);
  float MaxBend = max(uInteract.uStep.w, 0.0);
  if (Length > MaxBend && Length > 1.0e-6)
  {
    Bend *= MaxBend / Length;
  }
  imageStore(uField, Texel, vec4(Bend, 0.0, 1.0));
}
