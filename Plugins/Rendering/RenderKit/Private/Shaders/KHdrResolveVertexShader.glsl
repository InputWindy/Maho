#version 450

layout(location = 0) out vec2 vUV;

void main()
{
    const vec2 Corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    vUV = Corner;
    // Vulkan clip space has Y pointing DOWN (`y = -1` = top row `v = 0`, `y = +1` = bottom row `v = 1`).
    // Mapping `Corner.y = 0 -> y = -1` keeps `vUV.y = 0` at the TOP of the screen so the resolve pass
    // does NOT flip the entire 3D scene upside-down relative to `Scene3DColorHdr` / `Scene3DDepth`!
    gl_Position = vec4(Corner.x * 2.0 - 1.0, Corner.y * 2.0 - 1.0, 0.0, 1.0);
}
