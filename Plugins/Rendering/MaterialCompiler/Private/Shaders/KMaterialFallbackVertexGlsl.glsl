#version 460
// UBO 0 (`uFrame`) and the per-draw push range (`uPush`) are GENERATED:
// `Private/Shaders/Blocks/MaterialFrameConstants.block` and `.../MaterialPushConstants.block` are their
// only source of truth, and each marker below sits at the EXACT position its hand-written
// `layout(...) uniform ... { ... }` declaration used to occupy. `SpliceBlockMarkers`
// (`MaterialModule.cpp`) replaces them IN THIS ORDER (frame, push) when the module assembles the stage,
// and the marker count is pinned at BUILD time.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoord0;
layout(location = 3) in vec4 aTangent;
layout(location = 4) in vec4 aColor;
layout(location = 0) out vec2 vUV0;
void main()
{
    vUV0 = aTexCoord0;
    // Every attribute the material vertex contract declares is READ here, so the pipeline's vertex-input
    // state consumes all five locations (the Validation Layer warns about an unconsumed attribute).
    vec3 Consume = (aNormal + aTangent.xyz + aColor.rgb) * 0.0;
    gl_Position = uFrame.ViewProj * (uPush.Model * vec4(aPosition + Consume, 1.0));
}