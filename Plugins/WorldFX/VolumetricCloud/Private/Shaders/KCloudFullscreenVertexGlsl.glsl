#version 450
layout(location = 0) out vec2 vUv;

void main()
{
  // One triangle that covers the whole target: (0,0) (2,0) (0,2) in uv -> (-1,-1) (3,-1) (-1,3).
  vec2 Uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
  vUv = Uv;
  gl_Position = vec4(Uv * 2.0 - 1.0, 0.0, 1.0);
}
