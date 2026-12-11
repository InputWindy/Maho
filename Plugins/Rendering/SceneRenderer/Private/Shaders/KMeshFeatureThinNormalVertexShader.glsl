#version 450

void main()
{
    // (-1,-1), (3,-1), (-1,3): the standard oversized triangle, so no index buffer and no vertex input is
    // declared -- which is exactly what `Draw(3)` requires, and what keeps the validation layer silent.
    const vec2 Corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(Corner * 2.0 - 1.0, 0.0, 1.0);
}
