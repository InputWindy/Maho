#version 450

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;

layout(set = 0, binding = 4) uniform sampler2D uFontTex;

// The per-draw push range is GENERATED: `Private/Shaders/Blocks/UIPushConstant.block` is its only
// source of truth -- the SAME `.block` the vertex and the classic coverage stage splice, because one
// pushed range serves all three (only this stage READS `PxRange`) -- and the marker below sits at the
// EXACT position the hand-written
// `layout(push_constant) uniform UIPushConstantBlock { ... } uPC;` used to occupy.
// `BuildUIStageSource` (`UIRenderer.cpp`) replaces it when the renderer assembles the stage.
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec4 OutColor;

float MsdfMedian(float R, float G, float B)
{
    return min(max(R, G), max(min(R, G), B));
}

void main()
{
    vec3  Msdf   = texture(uFontTex, vUV).rgb;
    float Dist   = MsdfMedian(Msdf.r, Msdf.g, Msdf.b);

    // Screen-space width of the distance field's own gradient: the anti-aliasing kernel.
    float Width  = max(fwidth(Dist) * max(uPC.PxRange, 1.0e-4), 1.0e-4);
    float Pixels = uPC.PxRange * (Dist - 0.5);
    float Cover  = clamp((Pixels / Width) + 0.5, 0.0, 1.0);

    OutColor = vec4(vColor.rgb, vColor.a * Cover);
}
