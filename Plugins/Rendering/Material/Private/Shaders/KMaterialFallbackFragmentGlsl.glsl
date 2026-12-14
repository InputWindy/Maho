#version 460
// UBO 0 (`uFrame`) is GENERATED: `Private/Shaders/Blocks/MaterialFrameConstants.block` is its only
// source of truth (the SAME `.block` the vertex stage and the run-time emitter use), and the marker
// below sits at the EXACT position the hand-written
// `layout(std140, set = 0, binding = 0) uniform FMaterialFrameConstants { ... } uFrame;` used to occupy.
// `SpliceBlockMarkers` (`MaterialModule.cpp`) replaces it when the module assembles the stage.
//@MAHO_UBO_BLOCK@
layout(location = 0) in vec2 vUV0;
layout(location = 0) out vec4 oColor;
void main()
{
    // A 16 px checkerboard whose brightness depends on the instance, so the fallback is obviously NOT the
    // real material: a grey/white grid that still respects the linear HDR contract.
    vec2 Tile = floor(vUV0 * 16.0);
    float Checker = mod(Tile.x + Tile.y, 2.0);
    float Scale = 0.35 + 0.25 * fract(float(uFrame.Globals1.x) * 0.017);
    oColor = vec4(vec3(Checker * Scale + 0.2), 1.0);
}