#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : enable

struct Instance
{
  mat4 Model;
  vec4 Tint;
  vec4 Bounds;
  uvec4 Meta;
};

// GENERATED: `Shaders/Blocks/VisBuffer64ReadOnly.block` (`std430` READ-ONLY buffer, literal `binding 12`:
// this stage's slot 0 is the visibility read, which is also why the instance table below sits at 13 and
// not at the 12 every other kernel binds it at). A `.block` bakes BOTH its slot and its access qualifier,
// so the read-only variant is a second file next to the writers' `VisBuffer64.block`.
//@MAHO_UBO_BLOCK@
// The range id is NOT in the 32-bit visibility word (`instance` + `triangle` already fill it), and the
// hardware `R32G32_UInt` record needs it: `g = (rangeId << 16) | triangleId`. It comes from the instance
// table with one extra read, which is why this pass declares TWO storage buffers and not three.
// NOT MIGRATED TO A `.block`, and the reason is a SLOT, not a size: this stage binds the instance
// table at Set 0 storage slot 1 (`binding = 13`) because slot 0 is the visibility buffer above, while
// every other kernel in the plugin binds it at slot 0 (`binding = 12`, `Shaders/Blocks/
// InstanceTable.block`). A `.block` bakes its `binding`, so the shared block's text would declare this
// table at 12 -- aliasing the visibility buffer and reading 64-bit vis records as 112 B instances.
// It stays hand-written until the depth bridge publishes its two buffers in the canonical order.
layout(set = 0, binding = 13) readonly buffer InstanceTable { Instance uInstances[]; };

// GENERATED: `Shaders/Blocks/EmitDepthPush.block` (16 B, one `vec4`). FLOATS on both sides on purpose:
// a `uvec4` here would reinterpret the float bit patterns as integers (see the `.block`).
//@MAHO_UBO_BLOCK@

layout(location = 0) out uvec2 oVis;

void main()
{
  const int Width  = int(pc.uParams.x);
  const int Height = int(pc.uParams.y);
  if (Width <= 0 || Height <= 0)
  {
    discard;
    return;
  }
  const ivec2 Pixel = ivec2(gl_FragCoord.xy);
  if (Pixel.x < 0 || Pixel.y < 0 || Pixel.x >= Width || Pixel.y >= Height)
  {
    discard;
    return;
  }
  const uint64_t Packed = uVis64[uint(Pixel.y) * uint(Width) + uint(Pixel.x)];
  if (Packed == uint64_t(0))
  {
    discard; // no software fragment reached this pixel: the hardware depth / id stay untouched
    return;
  }
  const uint VisId = uint(Packed & uint64_t(0xFFFFFFFFu));
  const uint InstanceId = VisId >> 20u;
  const uint TriangleId = VisId & 0xFFFFFu;
  const float Depth = uintBitsToFloat(uint(Packed >> uint64_t(32)));
  if (InstanceId == 0u || InstanceId > uint(pc.uParams.z) || !(Depth > 0.0))
  {
    discard;
    return;
  }
  const uint RangeId = uInstances[InstanceId - 1u].Meta.x;
  if (RangeId == 0xFFFFFFFFu)
  {
    discard;
    return;
  }
  gl_FragDepth = clamp(Depth, 0.0, 1.0);
  oVis = uvec2(InstanceId, ((RangeId & 0xFFFFu) << 16u) | (TriangleId & 0xFFFFu));
}
