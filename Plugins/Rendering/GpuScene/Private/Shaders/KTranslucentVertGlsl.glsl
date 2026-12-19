#version 450
// Sorted forward translucency / Single Layer Water vertex stage.
// Vertex pulling: the shared FTranslucentVertex array is a read-only storage
// buffer, and the index buffer supplies gl_VertexIndex. No vertex attributes are
// declared, so arbitrary meshes need no fixed input layout.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(location = 0) out vec3 vWorldPos;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vUv;
layout(location = 3) out vec4 vColor;

void main()
{
    TTranslucentVertex Vertex = tlVertices.Vertices[gl_VertexIndex];
    vWorldPos = Vertex.Position.xyz;
    vNormal = Vertex.Normal.xyz;
    vUv = Vertex.Uv.xy;
    vColor = Vertex.Color;
    vec4 Clip = tlFrame.ViewProj * vec4(Vertex.Position.xyz, 1.0);
    // Same clip-space TAA jitter as the opaque raster path
    // (Private/Shaders/KDepthCommonGlsl.glsl:45-62): +2*JitterPixels/ViewSize
    // in NDC. The zero case is bit-identical.
    vec2 JitterNdc = 2.0 * tlFrame.JitterPixels.xy * tlFrame.Viewport.zw;
    Clip.xy = fma(vec2(Clip.w), JitterNdc, Clip.xy);
    gl_Position = Clip;
}
