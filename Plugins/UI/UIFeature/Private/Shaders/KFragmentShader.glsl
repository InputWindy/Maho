#version 450

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;

layout(set = 0, binding = 4) uniform sampler2D uFontTex;

// The per-draw push range is GENERATED: `Private/Shaders/Blocks/UIPushConstant.block` is its only
// source of truth -- the SAME `.block` the vertex and the MSDF stage splice, because one pushed range
// serves all three -- and the marker below sits at the EXACT position the hand-written
// `layout(push_constant) uniform UIPushConstantBlock { ... } uPC;` declaration used to occupy.
// `BuildUIStageSource` (`UIRenderer.cpp`) replaces it when the renderer assembles the stage. This
// stage reads only `Scale` / `Translate`; `PxRange` is declared and never read here.
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec4 OutColor;

void main()
{
    OutColor = vColor * texture(uFontTex, vUV);
}
