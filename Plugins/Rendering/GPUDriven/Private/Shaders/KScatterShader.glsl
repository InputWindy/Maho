#version 450

layout(local_size_x = 64) in;
// Mirrors `FGPUDrivenInstanceGpu` (112 B) and `FGPUDrivenScatterEntry` (128 B), byte for byte.
struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

struct Entry
{
  uvec4 IndexPad;   // x = target row, yzw = reserved
  mat4  Model;
  vec4  Tint;
  vec4  Bounds;
  uvec4 Meta;       // x = mesh range, y = UserData
};

layout(set = 0, binding = 12) readonly buffer DeltaTable { Entry uEntries[]; };
layout(set = 0, binding = 13) writeonly buffer SceneTable { Instance uInstances[]; };

// GENERATED: `Shaders/Blocks/ScatterPush.block` (16 B, one `vec4` -- FLOAT, because the CPU uploads
// `FGPUDrivenScatterPush::Params` as an `FVec4` and a `uvec4` here would reinterpret the bits).
//@MAHO_UBO_BLOCK@

void main()
{
  const uint Id = gl_GlobalInvocationID.x;
  if (Id >= uint(pc.uParams.x))
  {
    return;
  }

  const Entry Source = uEntries[Id];
  const uint Target = Source.IndexPad.x;
  if (Target >= uint(pc.uParams.y))
  {
    return; // a stale row index is dropped, never folded onto another object
  }

  Instance Folded;
  Folded.Model  = Source.Model;
  Folded.Tint   = Source.Tint;
  Folded.Bounds = Source.Bounds;
  Folded.Meta   = Source.Meta;
  uInstances[Target] = Folded;
}
