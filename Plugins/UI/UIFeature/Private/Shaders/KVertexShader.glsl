#version 450

layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUV;
layout(location = 2) in uint aColor;

// The per-draw push range (`vec2 Scale` + `vec2 Translate` + `float PxRange`) is GENERATED:
// `Private/Shaders/Blocks/UIPushConstant.block` is its only source of truth -- the SAME `.block` the
// two fragment stages splice -- and the marker below sits at the EXACT position the hand-written
// `layout(push_constant) uniform UIPushConstantBlock { ... } uPC;` declaration used to occupy.
// `BuildUIStageSource` (`UIRenderer.cpp`) replaces it when the renderer assembles the stage, through
// the ONE splice helper every stage of this plugin uses.
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec2 vUV;
layout(location = 1) out vec4 vColor;

void main()
{
    vUV    = aUV;
    vColor = vec4(float(aColor & 0xFFu),
                  float((aColor >> 8u) & 0xFFu),
                  float((aColor >> 16u) & 0xFFu),
                  float((aColor >> 24u) & 0xFFu)) / 255.0;
    gl_Position = vec4(aPos * uPC.Scale + uPC.Translate, 0.0, 1.0);
}
