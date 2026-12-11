#version 450

layout(location = 0) out vec2 vUV;

void main()
{
	// Fullscreen triangle straight out of gl_VertexIndex: no vertex stream at all.
	const vec2 Positions[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
	const vec2 Position = Positions[gl_VertexIndex];
	vUV = (Position + vec2(1.0)) * 0.5;
	gl_Position = vec4(Position, 0.0, 1.0);
}
