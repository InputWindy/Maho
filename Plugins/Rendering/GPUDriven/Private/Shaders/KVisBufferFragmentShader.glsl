#version 450

layout(location = 0) flat in uint vInstanceId;
layout(location = 1) flat in uint vRangeId;
layout(location = 2) flat in uint vTriangleId;

// R32G32_UInt: `uvec2` is the ONLY legal fragment output for a two-channel unsigned-integer attachment.
layout(location = 0) out uvec2 oVis;

void main()
{
  oVis = uvec2(vInstanceId + 1u, ((vRangeId & 0xFFFFu) << 16u) | (vTriangleId & 0xFFFFu));
}
