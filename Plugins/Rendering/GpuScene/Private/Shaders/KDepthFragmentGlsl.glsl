#version 450
// UE 5.6 NaniteRasterizer.usf:1932-1936,2657-2671. The visibility raster
// consumes the hardware depth directly; no software plane reconstruction
// or trusted-corner recomputation runs per fragment.
layout(location=0) flat in uvec2 drTriangle;
layout(location=1) flat in uvec3 drBinding;

void main() {
    if (gl_HelperInvocation) return;
    drCover(drTriangle,GsSection(drBinding.x,drBinding.y,drBinding.z),gl_FrontFacing,
            gl_FragCoord.xy,gl_FragCoord.z);
}
